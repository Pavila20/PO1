/*
 * System Control
 * This file contains the main control loop for the system, including:
 * - Reading sensors (weight, temperature, flow)
 * - Updating system state based on sensor readings
 * - Controlling actuators (motor, pump, solenoid, heater relay) based on state
 * Actuators:
 * - Motor: Controls mixing mechanism, ON/OFF control via GPIO
 * - Pump: Controls water flow, ON/OFF control via GPIO
 * - Solenoid: Controls valve, ON/OFF control via GPIO
 * - Heater Relay: Controls AC 120V heater via relay module, ON/OFF control via GPIO
 *   - SAFETY: Ensure proper relay module with optical isolation recommended
 *   - Add appropriate fusing on 120V AC side for fire safety
 *   - Do not connect 120V AC directly to ESP32 GPIO pins
 *
 * ONE firmware for both:
 * - My Perfect Cup brew: the app sends the user's recipe (SET_RECIPE with the
 *   temp / bean weight / water amount from the taste slider and the Q&A
 *   learning), then START_GRIND / START_DISPENSE.
 * - The app's Hardware Testing page (TEST_GRINDER, TEST_GRIND_WEIGHT,
 *   TEST_PUMP, TEST_SOLENOID, TEST_HEATER, TARE, STOP_TEST). Tests only run
 *   while the machine is IDLE; starting a brew stops any running test.
 */

/* TO DO:
    - Pin Config
    - State Machines
    - Update Logic
    - Actuator Control
    - Wifi/App Communication
    - Timing & Safety
    - Sensor Reading Loop
*/

//======================================================================================
// LIBRARY INCLUDES
//======================================================================================
#include <Arduino.h> // Arduino Framework
#include "HX711.h" // HX711 ADC Signal Amplifier for Load Cells
#include <OneWire.h> // Dallas OneWire Communication Protocol
#include <DallasTemperature.h> // Dallas DS18B20 Temperature Sensor Interfacing Protocol

// App communication over Bluetooth - same approach as PO1_Hardware_BLE_Test
// (standalone BLE proof-of-concept) in the MobileApp repo.
#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <ArduinoJson.h>
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"

// Unused Wi-Fi/WebSocket option (the machine uses BLE)
// Libraries it would need:
// #include <WebServer.h>
// #include <WebSocketsServer.h>

//======================================================================================
// GPIO PIN CONFIGURATION
//======================================================================================

// CONTROL PINS
#define MOTOR_PWM_PIN   16
#define MOTOR_DIR_PIN    15
#define PUMP_1_PIN       36
#define PUMP_2_PIN       37
#define HEATER_PIN       17 // SSR
#define SOLENOID_PIN     35

// SENSOR PINS
#define TEMP_SENSOR_PIN 21
#define FLOW_SENSOR_PIN_1 6
#define FLOW_SENSOR_PIN_2 7
#define DOUT_1          18
#define CLK_1           8
#define DOUT_2          19
#define CLK_2           20

// Where the brew stops, for testing one step at a time. The machine goes back
// to IDLE and the app shows DONE.
//   1 = after GRIND (tapping Continue ends the brew - no pumps, no heater)
//   2 = after the boiler fill (Pump 1 + Flow 1) - no heater
//   0 = full brew
#define TEST_STOP_AFTER 0

// TEMPORARY - caps the heater target (°C) for testing, whatever the recipe
// asks for. Set to 0 to use the recipe's temperature.
#define TEST_MAX_WATER_TEMP_C 93

// CONFIGURE UNUSED PINS TO INTEGRATED RESISTORS

//======================================================================================
// GLOBAL VARIABLES
//======================================================================================

// STATE VARIABLES
unsigned long int StateChangeTime = 0;    // Initialize Time Tracking for States

// TARGET VALUES
unsigned int bean_weight_diff     = 0; // Target weight for grinding (current weight - target weight)
unsigned int water_temp           = 0; // Target temperature for heating water
unsigned int water_weight         = 0; // Target water weight, staged from the app's SET_RECIPE command
unsigned int flow_rate            = 0; // Target flow rate for pumping water (mL/sec)

// CYCLE TRACKING
//Duration
unsigned long StateStartTime      = 0; // Time when the current state started
unsigned long StateDuration       = 0; // Time spent in the current state, updated continuously
unsigned int BootStep             = 0; // Track which boot step we're on
unsigned int BootRetries          = 0; // Track retries for current boot step
const unsigned int MAX_BOOT_RETRIES = 3; // Max retries per component

//Flags
struct STATE_FLAGS {
    //GENERAL
    bool GENERAL_Initialized         = false;    // State is being run for first time since power up
    //IDLE
    bool IDLE_SystemReady            = false;       // System has completed initialization and is ready for user input
    //GRIND
    bool GRIND_MotorStalled          = false;     // Motor stall detected during grinding (no weight change for certain time)
    bool GRIND_WeightMeasured        = false;    // Initial weight measured, container confirmed, motor started
    bool GRIND_WeightReached         = false;    // Target weight reached during grinding (weight change >= bean_weight_diff)
    bool GRIND_TimeoutOccurred       = false;  // Grinding has exceeded expected time without reaching target weight (potential stall or error)
    //USER_PROMPT
    bool USER_PromptAcknowledged     = false;
    bool USER_TimeoutOccurred        = false;
    //PUMP
    bool PUMP_FlowDetected           = false;
    bool PUMP_TimeoutOccurred        = false;
    //HEAT
    bool HEAT_TargetTempReached      = false;
    bool HEAT_OverheatTriggered      = false;
    bool HEAT_TimeoutOccurred        = false;
    //DISPENSE
    bool DISPENSE_DispensingComplete = false;
    bool DISPENSE_TimeoutOccurred    = false;
    //ERROR
    bool ERROR_ErrorAcknowledged     = false;
    bool ERROR_Shutdown              = false;
};

STATE_FLAGS StateFlags;

// SAFETY
float MaxTemp = 100.0; // Max Temp in C
float MaxBeanWeight = 75.0; // in grams
float MaxWaterWeight = 1000.0; // in mL
unsigned long GlobalTimeout = 300000;

// SENSOR OBJECTS
// HX711/LoadCells
HX711 LoadCellBeans_1; // 4541 Load Cell
HX711 LoadCellBeans_2; // 4541 Load Cell
float GrindWeightBeans         = 0.0;
float weightGround             = 0.0;
float InitialWeightBeans       = 0.0;
float CurrentWeightWater       = 0.0;
float Offset_1                 = 0.0;
float Offset_2                 = 0.0;
float CalibrationFactor_1      = 164.6 / 69800;
float CalibrationFactor_2      = 164.6 / 71600;

//DS18B20
OneWire OneWireInstance(TEMP_SENSOR_PIN);
DallasTemperature TempSensor(&OneWireInstance);
float CurrentTemperature     = 0.0;

//YF201 Flow Sensor
volatile unsigned long FlowPulseCount = 0;  // Interrupt-safe counter
float         CurrentFlowRate         = 0.0;        // mL/sec
unsigned long LastFlowMeasureTime     = 0;      // Last time flow was measured
unsigned long LastFlowPulseCount      = 0;       // Pulse count at last measurement
unsigned long LastFlowSampleTime      = 0;      // Last flow-rate sample
unsigned long LastObservedFlowPulseCount = 0;   // Last pulse count seen by watchdog
unsigned long LastObservedFlowPulseTime = 0;    // Time a pulse was last observed
const float FLOW_SENSOR_CALIBRATION   = 0.272;    // Pulses per mL; shared by both flow sensors
// A 100 ms window frequently contains no pulse at normal pump flow, then one
// pulse in the next window. Average for one second so reported mL/s is stable.
const unsigned long FLOW_SAMPLE_INTERVAL_MS = 1000;

// DISPENSE / SHOWERHEAD LIMITS
const float SHOWERHEAD_CAPACITY_ML = 45.0;
const unsigned long SHOWERHEAD_DRAIN_TIME_MS = 10000;
const unsigned long BLOOM_SOAK_TIME_MS = 45000;
const unsigned long PAUSE_BETWEEN_POURS_MS = 15000;
const unsigned long FILL_FLOW_TIMEOUT_MS = 60000;
const unsigned long FLOW_START_TIMEOUT_MS = 5000;
const unsigned long FLOW_STOP_TIMEOUT_MS = 3000;  // Allowed time with no new flow pulses

// APP COMMUNICATION
struct RecipeData {
    unsigned int TargetBeanWeight  =  25;  // grams
    unsigned int TargetWaterTemp   =  24;   // °C
    unsigned int TargetWaterWeight = 150; // mL
    unsigned int TargetFlowRate;    // mL/sec
};

RecipeData CurrentRecipe;
bool RecipeReceived = false;
bool StartCommandReceived = false;
bool UserAcknowledgmentReceived = false;
bool EmergencyStopReceived = false;
bool ClearErrorReceived = false;

// Status to send back to app
struct SystemStatus {
    String CurrentState;
    float BeanWeight;
    float WaterWeight;
    float BoilerTemp;
    String ErrorMessage;
    bool IsRunning;
};

SystemStatus StatusToSend;

// WiFi Configuration
const char* WIFI_SSID     = "";
const char* WIFI_PASSWORD = "";
const int SERVER_PORT     = 80;

// Unused Wi-Fi/WebSocket option (the machine uses BLE)
// Libraries it would need:
// #include <WebServer.h>
// #include <WebSocketsServer.h>
// #include <ArduinoJson.h>

// WebSocket server instance (declare globally after RecipeData)
// WebSocketsServer webSocket = WebSocketsServer(WEBSOCKET_PORT);

//======================================================================================
// INTERRUPT SERVICE ROUTINES
//======================================================================================

// YF201 Flow Sensor ISR - counts pulses from turbine
void IRAM_ATTR FlowSensorISR() {
    FlowPulseCount = FlowPulseCount + 1;
}

// Take a coherent snapshot before using the counter outside the ISR.
unsigned long ReadFlowPulseCount() {
    noInterrupts();
    const unsigned long pulseCount = FlowPulseCount;
    interrupts();
    return pulseCount;
}

// Both fill paths use the same reset and interrupt setup. Reset before
// attaching so a pulse cannot be lost while the counter is being cleared.
void StartFlowSensor(uint8_t pin) {
    detachInterrupt(digitalPinToInterrupt(pin));
    pinMode(pin, INPUT_PULLUP);

    noInterrupts();
    FlowPulseCount = 0;
    LastFlowPulseCount = 0;
    interrupts();

    CurrentFlowRate = 0.0;
    LastFlowMeasureTime = millis();
    LastFlowSampleTime = LastFlowMeasureTime;
    LastObservedFlowPulseCount = 0;
    LastObservedFlowPulseTime = LastFlowMeasureTime;
    attachInterrupt(digitalPinToInterrupt(pin), FlowSensorISR, RISING);
}

// Start a new rate window without clearing the accumulated volume. This is
// used whenever either pump starts a new fill cycle.
void StartFlowRateWindow() {
    const unsigned long now = millis();
    LastFlowPulseCount = ReadFlowPulseCount();
    LastObservedFlowPulseCount = LastFlowPulseCount;
    LastObservedFlowPulseTime = now;
    LastFlowMeasureTime = now;
    LastFlowSampleTime = now;
    CurrentFlowRate = 0.0;
}

bool FlowSampleDue() {
    if (millis() - LastFlowSampleTime < FLOW_SAMPLE_INTERVAL_MS) return false;
    LastFlowSampleTime = millis();
    return true;
}

// Call while a pump is running. Unlike the rate calculation, this observes
// every new pulse and is safe to use for a no-flow timeout.
void UpdateFlowPulseWatchdog() {
    const unsigned long pulseCount = ReadFlowPulseCount();
    if (pulseCount != LastObservedFlowPulseCount) {
        LastObservedFlowPulseCount = pulseCount;
        LastObservedFlowPulseTime = millis();
    }
}

// Calculate flow rate from pulse count
// Returns flow rate in mL/sec
float CalculateFlowRate() {
    unsigned long currentTime = millis();
    unsigned long timeDelta = currentTime - LastFlowMeasureTime;
    unsigned long pulseCount = ReadFlowPulseCount();
    unsigned long pulseDelta = pulseCount - LastFlowPulseCount;

    if (timeDelta == 0) return 0.0;

    // Convert pulses to mL using calibration factor
    // Flow (mL/sec) = (pulses / calibration_factor) / (time_in_ms / 1000)
    float volumeML = (float)pulseDelta / FLOW_SENSOR_CALIBRATION;
    float flowRate = volumeML / (timeDelta / 1000.0);

    LastFlowMeasureTime = currentTime;
    LastFlowPulseCount = pulseCount;

    return flowRate;
}

//======================================================================================
// FAULT REPORT - one readable block for every fault, so the Serial Monitor
// says which part, what went wrong, whether it is most likely a HARDWARE or
// SOFTWARE/SETTINGS problem, and what to check first.
//======================================================================================
void PrintFault(const char *part, const String &problem, const char *likely, const char *check) {
    Serial.println("[FAULT] ==================================================");
    Serial.println("[FAULT] At:      " + String(millis() / 1000.0, 1) + " s since boot");
    Serial.println("[FAULT] Part:    " + String(part));
    Serial.println("[FAULT] Problem: " + problem);
    Serial.println("[FAULT] Likely:  " + String(likely));
    Serial.println("[FAULT] Check:   " + String(check));
    Serial.println("[FAULT] ==================================================");
}

//======================================================================================
// STATE MACHINE LOGIC
//======================================================================================

enum MachineStates{
    IDLE,           // Initialization State, machine will start and finish here.
    GRIND,          // Grind beans to target weight, monitor for motor stall and weight reached
    USER_PROMPT,    // Prompt user to move container, monitor for acknowledgment and timeout
    PUMP,           // Pump water for target time, monitor for flow and weight reached
    HEAT,           // Heat water to target temperature, monitor for overheat and sensor errors
    DISPENSE,       // Dispense coffee, monitor for completion and timeout
    ERROR           // Handle errors, monitor for acknowledgment and shutdown
};

MachineStates CurrentState = IDLE; // Initialize in IDLE

// The dispenser fills the showerhead in 45 mL-or-smaller batches, then lets it drain.
enum DispensePhase {
    DISPENSE_BLOOM,
    DISPENSE_FILL_SHOWERHEAD,
    DISPENSE_DRAIN_SHOWERHEAD,
    DISPENSE_BLOOM_SOAK,
    DISPENSE_PAUSE_BETWEEN_POURS,
    DISPENSE_COMPLETE
};

DispensePhase CurrentDispensePhase = DISPENSE_BLOOM;
unsigned int CurrentPour = 0;  // 0 = bloom, 1-4 = regular pours
float TotalDispenseTargetML = 0.0;
float BloomTargetML = 37.5;
float PourTargetML = 0.0;
float CurrentPourTargetML = 0.0;
float CurrentPourDispensedML = 0.0;
float CurrentFillTargetML = 0.0;
unsigned long FillStartPulseCount = 0;
unsigned long DispensePhaseStartTime = 0;

//======================================================================================
// HARDWARE TEST MODE - state (functions are further down, after BleSetup)
//======================================================================================
enum HwTestMode { HW_NONE, HW_GRINDER, HW_GRIND_WEIGHT, HW_PUMP, HW_SOLENOID, HW_HEATER };
HwTestMode HwTest = HW_NONE;

const unsigned long HW_GRINDER_MAX_MS     = 60000;
const unsigned long HW_DIRECTION_SWITCH_MS = 10000;
const unsigned long HW_PUMP_MAX_MS        = 60000;
const unsigned long HW_SOLENOID_MAX_MS    = 30000;
const unsigned long HW_HEATER_MAX_MS      = 600000;
const float HW_HEATER_MAX_TARGET_C        = 95.0;

int HwTestPump                 = 1;
unsigned long HwTestDurationMs = 0;    // time-based tests
float HwTestTargetMl           = 0.0;  // pump by volume (0 = time-based)
float HwTestTargetGrams        = 0.0;
float HwTestTargetTempC        = 0.0;
float HwInitialWeight          = 0.0;
float HwGroundWeight           = 0.0;
float HwFlowMl[3]              = {0.0, 0.0, 0.0}; // [1] = flow 1, [2] = flow 2
unsigned long HwTestStartTime  = 0;
unsigned long HwLastDirectionSwitch = 0;
bool HwMotorDirHigh            = false;
unsigned long HwReversePauseStart = 0;  // 0 = not pausing

// Reversing the grinder while it spins at full power pulls a big current
// spike that browned out the ESP32 (BROWNOUT_RST right at "Direction HIGH").
// So: motor OFF, let it coast this long, flip DIR, motor back ON.
const unsigned long MOTOR_REVERSE_PAUSE_MS = 500;

// 0 = grinder always runs one direction (DIR LOW), never reverses.
// 1 = reverse every 10 s (with the pause above).
#define GRINDER_REVERSE_ENABLED 1
String HwStatusMessage         = "Ready";

// Live scale + temperature while IDLE / testing (the brew states read their own)
float CurrentWeight               = 0.0;
unsigned long LastIdleWeightRead  = 0;
unsigned long LastIdleTempRead    = 0;
unsigned long LastIdleTempPrint   = 0;

// "learn" (Brew My Perfect Cup) or "setpoints" (recipe card) - log only
char BrewModeName[16] = "setpoints";

// Brew summary (printed when the brew finishes) - log only
unsigned long BrewStartMs = 0;
int RequestedTempC        = 0;   // setpoint from the app, before the test cap
float HeatReachedC        = 0.0; // temperature when the heater hit target

// Learning results from the app's Q&A (LEARN_RESULT) - printed in loop()
volatile bool LearnLogPending = false;
char PendingLearnLog[200];

// Test commands are queued by the BLE callback and run in loop()
volatile bool HwCommandPending = false;
char PendingHwCommand[160];

//======================================================================================
// BLE COMMUNICATION (app <-> machine)
//======================================================================================
// Same device name + UUIDs as the BLE test rig in the MobileApp repo
// (PO1_Hardware_BLE_Test/src/main.cpp), so the app connects with no changes
// on its side.
#define BLE_SERVICE_UUID      "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
#define BLE_STATUS_CHAR_UUID  "6e400003-b5a3-f393-e0a9-e50e24dcca9e" // NOTIFY: machine -> app
#define BLE_COMMAND_CHAR_UUID "6e400002-b5a3-f393-e0a9-e50e24dcca9e" // WRITE:  app -> machine

BLEServer *pBleServer = nullptr;
BLECharacteristic *pBleStatusChar = nullptr;
BLECharacteristic *pBleCommandChar = nullptr;

// IMPORTANT: BLE callbacks (onWrite/onConnect/onDisconnect) run on the
// Bluetooth stack's own task, which has a small fixed stack. Calling
// notify()/startAdvertising() directly from inside a callback can overflow
// that stack and crash the board (confirmed on the BLE test rig). These
// flags let the callbacks just record "something happened" - the real BLE
// work happens in loop(), which runs on the main task with a much bigger
// stack.
volatile bool BleStatusUpdatePending = false;
volatile bool BleAdvertisingRestartPending = false;
volatile bool BleDisconnectPending = false;  // loop() prints what was happening

class BleServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer *server) override {
    Serial.println("[BLE] App connected");
  }
  void onDisconnect(BLEServer *server) override {
    Serial.println("[BLE] App disconnected");
    BleAdvertisingRestartPending = true; // so the app/dashboard can reconnect
    BleDisconnectPending = true;
  }
};

class BleCommandCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *characteristic) override {
    String value = String(characteristic->getValue().c_str());
    Serial.print("[BLE] Command received: ");
    Serial.println(value);

    if (value.startsWith("{")) {
      // SET_RECIPE payload from sendRecipeToMachine() in the app's
      // machine.ts, e.g. {"cmd":"SET_RECIPE","tempC":92,"beanWeight":25,"waterWeight":150}
      StaticJsonDocument<192> doc;
      if (deserializeJson(doc, value) == DeserializationError::Ok) {
        String cmd = doc["cmd"] | "";
        if (cmd == "SET_RECIPE") {
          water_temp = doc["tempC"] | water_temp;
          bean_weight_diff = doc["beanWeight"] | bean_weight_diff;
          water_weight = doc["waterWeight"] | water_weight;
          // Which home-screen button started it - just for the Serial log
          strncpy(BrewModeName, doc["mode"] | "setpoints", sizeof(BrewModeName) - 1);
          BrewModeName[sizeof(BrewModeName) - 1] = '\0';
          RecipeReceived = true;
        } else if (cmd == "LEARN_RESULT") {
          // Q&A finished in the app - loop() prints what the algorithm changed
          strncpy(PendingLearnLog, value.c_str(), sizeof(PendingLearnLog) - 1);
          PendingLearnLog[sizeof(PendingLearnLog) - 1] = '\0';
          LearnLogPending = true;
        } else if (cmd.startsWith("TEST_")) {
          // Hardware Testing page - handled in loop()
          strncpy(PendingHwCommand, value.c_str(), sizeof(PendingHwCommand) - 1);
          PendingHwCommand[sizeof(PendingHwCommand) - 1] = '\0';
          HwCommandPending = true;
        }
      }
    } else if (value == "STOP_TEST" || value == "TARE") {
      // Hardware Testing page - handled in loop()
      strncpy(PendingHwCommand, value.c_str(), sizeof(PendingHwCommand) - 1);
      PendingHwCommand[sizeof(PendingHwCommand) - 1] = '\0';
      HwCommandPending = true;
    } else if (value == "START_GRIND") {
      // Sent when the app's "Continue to Brew" is tapped on the grinder
      // screen. Satisfies the gate in HandleGRIND() below.
      StartCommandReceived = true;
    } else if (value == "START_DISPENSE") {
      // Sent when the app's "Continue to Brew" is tapped on the "Move
      // Filtered Cup" screen - that tap IS the cup-moved-to-dispenser
      // confirmation, so this satisfies the gate in HandleUSER_PROMPT()
      // below (not a separate "cup moved" command - the app only ever
      // sends this one at that point in the flow).
      UserAcknowledgmentReceived = true;
    } else if (value == "EMERGENCY_STOP") {
      // loop() turns every actuator OFF and moves to ERROR.
      EmergencyStopReceived = true;
    } else if (value == "CLEAR_ERROR" || value == "RESET") {
      // Sent by the app's "Machine Error" screen - HandleERROR() goes back
      // to IDLE so a new brew can start.
      ClearErrorReceived = true;
    } else if (value == "SKIP_TO_WATER") {
      // Test-only: jumps straight to USER_PROMPT (boiler fill -> heat ->
      // dispense), bypassing GRIND entirely. For testing the water side
      // on its own while the grinder/scale aren't working. Uses whatever
      // recipe values were last staged by SET_RECIPE, or RecipeData's own
      // defaults (see struct above) if none was ever sent.
      if (bean_weight_diff > 0) CurrentRecipe.TargetBeanWeight = bean_weight_diff;
      if (water_temp > 0) CurrentRecipe.TargetWaterTemp = water_temp;
      if (water_weight > 0) CurrentRecipe.TargetWaterWeight = water_weight;
      if (flow_rate > 0) CurrentRecipe.TargetFlowRate = flow_rate;
      RecipeReceived = false;
      Serial.println("[SKIP_TO_WATER] Bypassing GRIND, moving to USER_PROMPT");
      CurrentState = USER_PROMPT;
      StateStartTime = millis();
      memset(&StateFlags, 0, sizeof(StateFlags));
    }

    BleStatusUpdatePending = true;
  }
};

// Turns the current MachineStates enum value into the string the app
// expects in its "status" field.
const char *BleStateName(MachineStates state) {
  switch (state) {
    case IDLE: return "IDLE";
    case GRIND: return "GRIND";
    case USER_PROMPT: return "USER_PROMPT";
    case PUMP: return "PUMP";
    case HEAT: return "HEAT";
    case DISPENSE: return "DISPENSE";
    case ERROR: return "ERROR";
  }
  return "UNKNOWN";
}

const char *HwTestName() {
  switch (HwTest) {
    case HW_NONE: return "";
    case HW_GRINDER: return "GRINDER";
    case HW_GRIND_WEIGHT: return "GRIND_WEIGHT";
    case HW_PUMP: return HwTestPump == 1 ? "PUMP1" : "PUMP2";
    case HW_SOLENOID: return "SOLENOID";
    case HW_HEATER: return "HEATER";
  }
  return "";
}

// What the app is showing right now (follows the same status the app gets)
const char *AppScreenName() {
  if (HwTest != HW_NONE) return "Hardware Testing (test running)";
  switch (CurrentState) {
    case IDLE: return "Home / Done - waiting for a brew";
    case GRIND: return "Grinding";
    case USER_PROMPT:
      return StateFlags.USER_PromptAcknowledged ? "Filling Water... (Pump 1)"
                                                : "Move Filtered Cup - tap Continue";
    case PUMP: return "Filling Water...";
    case HEAT: return "Heating Water...";
    case DISPENSE: return "Extracting Coffee... (Pump 2)";
    case ERROR: return "Machine Error - test parts, then tap Machine Fixed";
  }
  return "Unknown";
}

bool TempReadingValid() {
  return CurrentTemperature > -100.0; // DEVICE_DISCONNECTED_C is -127
}

void BleSendStatusUpdate() {
  StaticJsonDocument<384> doc;
  // Once the cup is confirmed, USER_PROMPT is filling the boiler - report
  // PUMP so the app stays on its dispensing screen instead of jumping back
  // to "Move Filtered Cup".
  if (HwTest != HW_NONE) {
    doc["status"] = "TEST";
  } else if (CurrentState == USER_PROMPT && StateFlags.USER_PromptAcknowledged) {
    doc["status"] = "PUMP";
  } else {
    doc["status"] = BleStateName(CurrentState);
  }
  // DS18B20 reads Celsius; the app's screens are labelled "°F".
  if (TempReadingValid()) {
    doc["boilerTemp"] = (int)round(CurrentTemperature * 9.0 / 5.0 + 32.0);
  }
  // No cup/tank sensors on this build yet - intentionally omitted rather
  // than faked. The app treats a missing cupPresent as "cup present".

  // Extra values for the Hardware Testing page (while IDLE or in ERROR).
  // act is a bitmask of what's ON: 1 motor, 2 pump 1, 4 pump 2, 8 solenoid, 16 heater.
  if (CurrentState == IDLE || CurrentState == ERROR) {
    doc["test"] = HwTestName();
    doc["msg"] = HwStatusMessage.substring(0, 32);
    doc["ready"] = true;
    doc["w"] = serialized(String(CurrentWeight, 1));
    doc["gw"] = serialized(String(HwGroundWeight, 1));
    doc["f1"] = serialized(String(HwFlowMl[1], 1));
    doc["f2"] = serialized(String(HwFlowMl[2], 1));
    if (TempReadingValid()) {
      doc["t"] = serialized(String(CurrentTemperature, 1));
    }
    int act = 0;
    if (digitalRead(MOTOR_PWM_PIN)) act |= 1;
    if (digitalRead(PUMP_1_PIN)) act |= 2;
    if (digitalRead(PUMP_2_PIN)) act |= 4;
    if (digitalRead(SOLENOID_PIN)) act |= 8;
    if (digitalRead(HEATER_PIN)) act |= 16;
    doc["act"] = act;
    doc["el"] = HwTest == HW_NONE ? 0 : (millis() - HwTestStartTime) / 1000;
  }

  String json;
  serializeJson(doc, json);

  pBleStatusChar->setValue(json.c_str());
  pBleStatusChar->notify();
}

void BleSetup() {
  BLEDevice::init("PourOver1-BLE-Test"); // must match exactly - the app scans for this name
  pBleServer = BLEDevice::createServer();
  pBleServer->setCallbacks(new BleServerCallbacks());

  BLEService *pService = pBleServer->createService(BLE_SERVICE_UUID);

  pBleStatusChar = pService->createCharacteristic(
      BLE_STATUS_CHAR_UUID,
      BLECharacteristic::PROPERTY_READ | BLECharacteristic::PROPERTY_NOTIFY);
  pBleStatusChar->addDescriptor(new BLE2902());

  pBleCommandChar = pService->createCharacteristic(
      BLE_COMMAND_CHAR_UUID, BLECharacteristic::PROPERTY_WRITE);
  pBleCommandChar->setCallbacks(new BleCommandCallbacks());

  pService->start();

  BLEAdvertising *pAdvertising = BLEDevice::getAdvertising();
  pAdvertising->addServiceUUID(BLE_SERVICE_UUID);
  pAdvertising->setScanResponse(true);
  BLEDevice::startAdvertising();

  Serial.println("[BLE] Advertising as 'PourOver1-BLE-Test'");
}

//======================================================================================
// HARDWARE TEST MODE - functions
//======================================================================================
void AllOutputsOff() {
  digitalWrite(MOTOR_PWM_PIN, LOW);
  digitalWrite(PUMP_1_PIN, LOW);
  digitalWrite(PUMP_2_PIN, LOW);
  digitalWrite(SOLENOID_PIN, LOW);
  digitalWrite(HEATER_PIN, LOW);
}

void StopHwTest(const String &message) {
  AllOutputsOff();
  if (HwTest == HW_PUMP) {
    // Only the pump test turns a flow sensor on
    detachInterrupt(digitalPinToInterrupt(HwTestPump == 1 ? FLOW_SENSOR_PIN_1 : FLOW_SENSOR_PIN_2));
  }
  if (HwTest != HW_NONE) {
    Serial.print("[TEST] ");
    Serial.print(HwTestName());
    Serial.print(" stopped: ");
    Serial.println(message);
  }
  HwTest = HW_NONE;
  HwStatusMessage = message;
  BleStatusUpdatePending = true;
}

void BeginHwTest(HwTestMode mode, const String &message) {
  StopHwTest("Switching test");
  HwTest = mode;
  HwTestStartTime = millis();
  HwStatusMessage = message;
  BleStatusUpdatePending = true;
  Serial.print("[TEST] Starting ");
  Serial.print(HwTestName());
  Serial.print(" - ");
  Serial.println(message);
}

void StartHwMotor() {
  digitalWrite(MOTOR_DIR_PIN, LOW);
  HwMotorDirHigh = false;
  HwLastDirectionSwitch = millis();
  HwReversePauseStart = 0;
  digitalWrite(MOTOR_PWM_PIN, HIGH);
}

// Blocking (~2.5 s) - only called while no test is running.
void HwTareScale() {
  Serial.println("[SCALE] Taring - keep the scale empty...");
  unsigned long start = millis();
  while ((!LoadCellBeans_1.is_ready() || !LoadCellBeans_2.is_ready()) &&
         (millis() - start < 5000)) {
    delay(50);
  }
  if (!LoadCellBeans_1.is_ready() || !LoadCellBeans_2.is_ready()) {
    Serial.println("[SCALE] One or both HX711s not ready - tare skipped.");
    HwStatusMessage = "Scale not ready";
    return;
  }
  long sum_1 = 0;
  long sum_2 = 0;
  for (int i = 0; i < 25; i++) {
    sum_1 += LoadCellBeans_1.read();
    sum_2 += LoadCellBeans_2.read();
    delay(100);
  }
  Offset_1 = sum_1 / 25.0;
  Offset_2 = sum_2 / 25.0;
  CurrentWeight = 0.0;
  Serial.print("[SCALE] Offset_1: ");
  Serial.print(Offset_1);
  Serial.print(" | Offset_2: ");
  Serial.println(Offset_2);
  HwStatusMessage = "Scale zeroed";
}

// Live scale + temperature while IDLE (non-blocking), so the Hardware Testing
// page and the home screen's water temp stay up to date.
void UpdateIdleSensors() {
  if (millis() - LastIdleWeightRead >= 100 &&
      LoadCellBeans_1.is_ready() && LoadCellBeans_2.is_ready()) {
    LastIdleWeightRead = millis();
    float raw = (LoadCellBeans_1.read() - Offset_1) * CalibrationFactor_1 +
                (LoadCellBeans_2.read() - Offset_2) * CalibrationFactor_2;
    CurrentWeight = 0.5 * CurrentWeight + 0.5 * raw;
  }

  // Collect the last conversion, start the next one. HandleHEAT switches
  // back to blocking reads for the brew.
  if (millis() - LastIdleTempRead >= 1000) {
    LastIdleTempRead = millis();
    TempSensor.setWaitForConversion(false);
    CurrentTemperature = TempSensor.getTempCByIndex(0);
    TempSensor.requestTemperatures();
  }

  // Temperature in the Serial Monitor every 2 s when nothing is running
  // (the heater test prints its own line every second).
  if (HwTest == HW_NONE && millis() - LastIdleTempPrint >= 2000) {
    LastIdleTempPrint = millis();
    if (TempReadingValid()) {
      Serial.println("[TEMP] " + String(CurrentTemperature, 1) + " C");
    } else {
      Serial.println("[TEMP] No sensor reading (disconnected)");
    }
  }

  if (HwTest == HW_PUMP) {
    HwFlowMl[HwTestPump] = (float)ReadFlowPulseCount() / FLOW_SENSOR_CALIBRATION;
  }
}

void HandleHwCommand(const String &value) {
  if (value == "STOP_TEST") {
    // Only stops a hardware test - never touches a running brew
    // (the brew has EMERGENCY_STOP for that).
    if (HwTest != HW_NONE) StopHwTest("Stopped");
    return;
  }

  // Tests work while IDLE, and also in ERROR so the broken part can be
  // checked before tapping "Machine Fixed" in the app.
  if (CurrentState != IDLE && CurrentState != ERROR) {
    Serial.println("[TEST] Ignored - a brew is running. Finish or stop it first.");
    return;
  }

  if (value == "TARE") {
    if (HwTest != HW_NONE) {
      HwStatusMessage = "Stop the test before taring";
    } else {
      HwTareScale();
    }
    BleStatusUpdatePending = true;
    return;
  }

  StaticJsonDocument<192> doc;
  if (deserializeJson(doc, value) != DeserializationError::Ok) {
    Serial.println("[TEST] Bad JSON - ignored");
    return;
  }
  String cmd = doc["cmd"] | "";

  if (cmd == "TEST_GRINDER") {
    unsigned long seconds = doc["seconds"] | 10;
    HwTestDurationMs = min(seconds * 1000UL, HW_GRINDER_MAX_MS);
    HwGroundWeight = 0.0;
    BeginHwTest(HW_GRINDER, "Grinder running");
    StartHwMotor();
  } else if (cmd == "TEST_GRIND_WEIGHT") {
    HwTestTargetGrams = doc["grams"] | 20.0f;
    if (HwTestTargetGrams > MaxBeanWeight) HwTestTargetGrams = MaxBeanWeight;
    HwInitialWeight = CurrentWeight;
    HwGroundWeight = 0.0;
    BeginHwTest(HW_GRIND_WEIGHT, "Grinding to " + String(HwTestTargetGrams, 0) + " g");
    StartHwMotor();
  } else if (cmd == "TEST_PUMP") {
    int pump = (doc["pump"] | 1) == 2 ? 2 : 1;
    float targetMl = doc["ml"] | 0.0f;
    unsigned long seconds = doc["seconds"] | 0;
    unsigned long durationMs = seconds > 0 ? min(seconds * 1000UL, HW_PUMP_MAX_MS) : HW_PUMP_MAX_MS;
    // Stop whatever was running first (while HwTestPump still names the old
    // pump, so the right flow sensor gets turned off).
    StopHwTest("Switching test");
    HwTestPump = pump;
    HwTestTargetMl = targetMl;
    HwTestDurationMs = durationMs;
    HwFlowMl[HwTestPump] = 0.0;
    BeginHwTest(HW_PUMP, HwTestTargetMl > 0
                             ? "Pumping " + String(HwTestTargetMl, 0) + " mL"
                             : "Pumping " + String(HwTestDurationMs / 1000) + " s");
    StartFlowSensor(HwTestPump == 1 ? FLOW_SENSOR_PIN_1 : FLOW_SENSOR_PIN_2);
    if (HwTestPump == 2) {
      digitalWrite(SOLENOID_PIN, HIGH); // same as the real dispense
      digitalWrite(PUMP_2_PIN, HIGH);
    } else {
      digitalWrite(PUMP_1_PIN, HIGH);
    }
  } else if (cmd == "TEST_SOLENOID") {
    unsigned long seconds = doc["seconds"] | 5;
    HwTestDurationMs = min(seconds * 1000UL, HW_SOLENOID_MAX_MS);
    BeginHwTest(HW_SOLENOID, "Solenoid open");
    digitalWrite(SOLENOID_PIN, HIGH);
  } else if (cmd == "TEST_HEATER") {
    if (!TempReadingValid()) {
      Serial.println("[HEATER] Not started - temp sensor not found");
      StopHwTest("Temp sensor not found");
      return;
    }
    HwTestTargetTempC = doc["tempC"] | 40.0f;
    if (HwTestTargetTempC > HW_HEATER_MAX_TARGET_C) HwTestTargetTempC = HW_HEATER_MAX_TARGET_C;
    BeginHwTest(HW_HEATER, "Heating to " + String(HwTestTargetTempC, 0) + " C");
    digitalWrite(HEATER_PIN, HIGH);
  } else {
    Serial.println("[TEST] Unknown test - ignored");
  }
}

void RunHwTest() {
  unsigned long elapsed = millis() - HwTestStartTime;

  switch (HwTest) {
    case HW_NONE:
      return;

    case HW_GRINDER:
    case HW_GRIND_WEIGHT:
      if (HwTest == HW_GRIND_WEIGHT) {
        HwGroundWeight = CurrentWeight - HwInitialWeight;
        if (HwGroundWeight >= HwTestTargetGrams) {
          StopHwTest("Target reached: " + String(HwGroundWeight, 1) + " g");
          return;
        }
        if (HwGroundWeight > MaxBeanWeight) {
          StopHwTest("Over max bean weight");
          return;
        }
        if (elapsed > HW_GRINDER_MAX_MS) {
          StopHwTest("Timeout - target not reached");
          return;
        }
      } else if (elapsed > HwTestDurationMs) {
        StopHwTest("Grinder done");
        return;
      }
      if (!GRINDER_REVERSE_ENABLED) {
        // one direction only - nothing to do
      } else if (HwReversePauseStart == 0 &&
          millis() - HwLastDirectionSwitch > HW_DIRECTION_SWITCH_MS) {
        digitalWrite(MOTOR_PWM_PIN, LOW);
        HwReversePauseStart = millis();
        Serial.println("[GRIND] Motor OFF - pausing before reverse");
      } else if (HwReversePauseStart != 0 &&
                 millis() - HwReversePauseStart >= MOTOR_REVERSE_PAUSE_MS) {
        HwMotorDirHigh = !HwMotorDirHigh;
        digitalWrite(MOTOR_DIR_PIN, HwMotorDirHigh ? HIGH : LOW);
        digitalWrite(MOTOR_PWM_PIN, HIGH);
        HwReversePauseStart = 0;
        HwLastDirectionSwitch = millis();
        Serial.println(HwMotorDirHigh ? "[GRIND] Direction HIGH - motor ON"
                                      : "[GRIND] Direction LOW - motor ON");
      }
      return;

    case HW_PUMP: {
      float pumped = HwFlowMl[HwTestPump];
      if (HwTestTargetMl > 0) {
        if (pumped >= HwTestTargetMl) {
          StopHwTest("Pumped " + String(pumped, 0) + " mL");
          return;
        }
        if (elapsed > FLOW_START_TIMEOUT_MS && ReadFlowPulseCount() == 0) {
          StopHwTest("No flow on sensor " + String(HwTestPump));
          return;
        }
      }
      if (elapsed > HwTestDurationMs) {
        StopHwTest(HwTestTargetMl > 0 ? "Timeout at " + String(pumped, 0) + " mL"
                                      : "Done, " + String(pumped, 0) + " mL");
        return;
      }
      return;
    }

    case HW_SOLENOID:
      if (elapsed > HwTestDurationMs) {
        StopHwTest("Solenoid closed");
      }
      return;

    case HW_HEATER: {
      if (!TempReadingValid()) {
        StopHwTest("Temp sensor lost - heater OFF");
        return;
      }
      if (CurrentTemperature > MaxTemp) {
        StopHwTest("Overheat - heater OFF");
        return;
      }
      if (CurrentTemperature >= HwTestTargetTempC) {
        StopHwTest("Reached " + String(CurrentTemperature, 1) + " C");
        return;
      }
      if (elapsed > HW_HEATER_MAX_MS) {
        StopHwTest("Heater timeout");
        return;
      }
      static unsigned long lastHeaterPrint = 0;
      if (millis() - lastHeaterPrint >= 1000) {
        lastHeaterPrint = millis();
        Serial.println("[HEATER] ON | " + String(CurrentTemperature, 1) + " C / target " +
                       String(HwTestTargetTempC, 0) + " C | " + String(elapsed / 1000) + " s");
      }
      return;
    }
  }
}

// Replaces the boot-self-test HandleIDLE() that used to live here
// (commented out) - it referenced hardware that isn't in this version of
// the file any more (MOTOR_DRIVER_PIN), a single LoadCellBeans/
// CalibrationFactorBeans, and a LoadCellWater/CalibrationFactorWater -
// water is measured by the flow sensor now, not a load cell). Rebuilding a
// boot self-test is worth doing once the water-sensing hardware is
// settled; this just waits for the app's recipe, same as the old one did
// in its "already initialized" branch.
void HandleIDLE(){
    // Safe state while we wait for the app to send a recipe.
    pinMode(MOTOR_PWM_PIN, OUTPUT);
    pinMode(PUMP_1_PIN, OUTPUT);
    pinMode(PUMP_2_PIN, OUTPUT);
    pinMode(SOLENOID_PIN, OUTPUT);

    digitalWrite(MOTOR_PWM_PIN, LOW);
    digitalWrite(PUMP_1_PIN, LOW);
    digitalWrite(PUMP_2_PIN, LOW);
    digitalWrite(HEATER_PIN, LOW);
    digitalWrite(SOLENOID_PIN, LOW);

    if (RecipeReceived) {
        CurrentRecipe.TargetBeanWeight = bean_weight_diff;
        CurrentRecipe.TargetWaterTemp = water_temp;
        CurrentRecipe.TargetWaterWeight = water_weight;
        CurrentRecipe.TargetFlowRate = flow_rate;
        RecipeReceived = false;
        BrewStartMs = millis();
        RequestedTempC = water_temp;
        HeatReachedC = 0.0;

#if TEST_MAX_WATER_TEMP_C > 0
        if (CurrentRecipe.TargetWaterTemp > TEST_MAX_WATER_TEMP_C) {
            CurrentRecipe.TargetWaterTemp = TEST_MAX_WATER_TEMP_C;
            Serial.println("[IDLE] TEST: heater target capped at " +
                           String(TEST_MAX_WATER_TEMP_C) + " C");
        }
#endif

        Serial.println("[IDLE] ===== NEW BREW =====");
        Serial.println(String("[IDLE] Brew type: ") +
                       (strcmp(BrewModeName, "learn") == 0
                            ? "Brew My Perfect Cup (learning - Q&A after)"
                            : "My Perfect Cup (saved setpoints)"));
        Serial.println("[IDLE] Recipe: beans " + String(CurrentRecipe.TargetBeanWeight) +
                       " g | water " + String(CurrentRecipe.TargetWaterWeight) +
                       " mL | water temp " + String(water_temp) + " C (heating to " +
                       String(CurrentRecipe.TargetWaterTemp) + " C)");
        Serial.println("[IDLE] Recipe received, moving to GRIND");
        CurrentState = GRIND;
        StateStartTime = millis();
        memset(&StateFlags, 0, sizeof(StateFlags));
    }
}

void HandleTARE(){
    delay(5000);
    LoadCellBeans_1.begin(DOUT_1, CLK_1);
    LoadCellBeans_2.begin(DOUT_2, CLK_2);

    // Confirm both sensors visible before running, if not ready delay start
    unsigned long start = millis();
    while ((!LoadCellBeans_1.is_ready() || !LoadCellBeans_2.is_ready()) &&
           (millis() - start < 5000)) {
        delay(50);
    }

    long sum_1 = 0;
    long sum_2 = 0;


    if (LoadCellBeans_1.is_ready() && LoadCellBeans_2.is_ready()) {

        // Take 25 readings to estimate offset
        for (int i = 1; i < 26; i++){
            long reading_1 = LoadCellBeans_1.read();
            long reading_2 = LoadCellBeans_2.read();
            sum_1 += reading_1;
            sum_2 += reading_2;
            delay(200);
        }
    }
    else{
        Serial.println("One or both HX711s not ready.");
        String which = String(LoadCellBeans_1.is_ready() ? "" : "HX711 #1 (DOUT 18 / CLK 8) ") +
                       String(LoadCellBeans_2.is_ready() ? "" : "HX711 #2 (DOUT 19 / CLK 20)");
        PrintFault("Scale", "Not answering at startup: " + which + " - tare skipped, weights will be wrong",
                   "HARDWARE - HX711 not powered or wired wrong",
                   "VCC/GND on the HX711 (not swapped), DOUT/CLK on the right pins, load cell plugged in. "
                   "Restart the machine after fixing - the tare only runs at boot.");
    }

    // Calculate Average Offset
    Offset_1 = sum_1 / 25.0;
    Offset_2 = sum_2 / 25.0;

    Serial.print("HX711_1 CF: ");
    Serial.println(Offset_1);
    Serial.print("HX711_2 CF: ");
    Serial.println(Offset_2);
}

void HandleGRIND(){
    // PHASE 1: Wait for container to be placed on scale
    if (StateFlags.GENERAL_Initialized == false){ // First run this state
        pinMode(MOTOR_PWM_PIN, OUTPUT);
        pinMode(MOTOR_DIR_PIN, OUTPUT);

        Serial.println("[GRIND] Place container on scale and press 'Continue' to start");
        StateStartTime = millis();
        StateFlags.GENERAL_Initialized = true;
        return;  // Exit early, wait for input
    }

    // PHASE 2: Wait for user confirmation, then measure initial weight and start motor
    if (StateFlags.GRIND_WeightMeasured == false) {
        bool confirmed = false;

        if (StartCommandReceived) {   // set by onWrite() for the app's "START_GRIND"
            StartCommandReceived = false;
            confirmed = true;
        }
        if (confirmed) {
                Serial.println("[GRIND] Container confirmed. Measuring initial weight...");

                StateStartTime = millis();
                InitialWeightBeans = (LoadCellBeans_1.read() - Offset_1) * abs(CalibrationFactor_1) +
                                     (LoadCellBeans_2.read() - Offset_2) * abs(CalibrationFactor_2);
                GrindWeightBeans = InitialWeightBeans;

                Serial.println("[GRIND TEST] Initial weight recorded: " + String(InitialWeightBeans)); //TEST
                Serial.println("[GRIND TEST] Target weight to grind: " + String(CurrentRecipe.TargetBeanWeight));

                // Turn motor ON
                digitalWrite(MOTOR_DIR_PIN, LOW);   // set direction before power
                digitalWrite(MOTOR_PWM_PIN, HIGH);
                Serial.println("[GRIND TEST] Motor turned ON"); //TEST
                StateFlags.GRIND_WeightMeasured = true;
                return;
        }

        // Check timeout while waiting for container confirmation (5 minutes)
        if (millis() - StateStartTime > 300000) {
            Serial.println("[GRIND] TIMEOUT waiting for container confirmation");
            PrintFault("App / user", "No 'Continue' from the app within 5 minutes (container on scale)",
                       "USER or BLUETOOTH - the tap never reached the machine",
                       "Is the app still connected? Look above for '[BLE] App disconnected'.");
            CurrentState = ERROR;
            StateStartTime = millis();
            memset(&StateFlags, 0, sizeof(StateFlags));
            return;
        }
        return;  // Keep waiting for input
    }

    // PHASE 3: Normal grinding operation (motor running, monitoring weight)

    // Check timeout for safety
    if (millis() - StateStartTime > 60000){ // 60 second timeout
        StateFlags.GRIND_TimeoutOccurred = true;
        digitalWrite(MOTOR_PWM_PIN, LOW);  // Turn motor OFF
        Serial.println("[GRIND TEST] TIMEOUT - Motor turned OFF"); //TEST
        PrintFault("Grinder (PWM 16 / DIR 15) + scale (HX711 18/8, 19/20)",
                   "Bean weight not reached in 60 s - ground " + String(weightGround, 1) + " g",
                   "HARDWARE - grinder not grinding, or the scale not reading",
                   "Beans in the hopper? Motor spinning? In Hardware Testing, does the scale "
                   "weight change when you press on it? If it grinds but the weight stays 0, "
                   "check the HX711 wiring.");
        CurrentState = ERROR;
        StateStartTime = millis();
        memset(&StateFlags, 0, sizeof(StateFlags));
        return;
    }

    // Switch motor direction every 5 seconds. Non-blocking - the old
    // delay(2000) here froze the scale reads (overshooting the target) and
    // the app updates for 2 s on every switch.
    // Motor goes OFF for MOTOR_REVERSE_PAUSE_MS before each reverse (see
    // the constant for why).
    static unsigned long lastDirectionSwitch = 0;
    static unsigned long reversePauseStart = 0;  // 0 = not pausing
    static bool motorDirHigh = false;
    if (lastDirectionSwitch == 0) {
        lastDirectionSwitch = millis();
        reversePauseStart = 0;
    }

    if (!GRINDER_REVERSE_ENABLED) {
        // one direction only - nothing to do
    } else if (reversePauseStart == 0 && millis() - lastDirectionSwitch > HW_DIRECTION_SWITCH_MS){
        digitalWrite(MOTOR_PWM_PIN, LOW);
        reversePauseStart = millis();
        Serial.println("[GRIND] Motor OFF - pausing before reverse");
    } else if (reversePauseStart != 0 && millis() - reversePauseStart >= MOTOR_REVERSE_PAUSE_MS){
        motorDirHigh = !motorDirHigh;
        digitalWrite(MOTOR_DIR_PIN, motorDirHigh ? HIGH : LOW);
        digitalWrite(MOTOR_PWM_PIN, HIGH);
        reversePauseStart = 0;
        lastDirectionSwitch = millis();
        Serial.println(motorDirHigh ? "[GRIND] Motor direction HIGH - motor ON"
                                    : "[GRIND] Motor direction LOW - motor ON");
    }

    // Measure weight periodically (every 100ms)
    static unsigned long lastMeasureTime = 0;
    if (millis() - lastMeasureTime > 100){
        GrindWeightBeans = (LoadCellBeans_1.read() - Offset_1) * CalibrationFactor_1 +
                           (LoadCellBeans_2.read() - Offset_2) * CalibrationFactor_2;
        lastMeasureTime = millis();

        // Check if target weight reached
        weightGround = GrindWeightBeans - InitialWeightBeans;
        // Progress every 0.5 s (the weight check itself still runs every 0.1 s)
        static unsigned long lastGrindPrint = 0;
        if (millis() - lastGrindPrint >= 500) {
            lastGrindPrint = millis();
            Serial.println("[GRIND] Motor " + String(digitalRead(MOTOR_PWM_PIN) ? "ON" : "OFF") +
                           " | ground " + String(weightGround, 1) + " / " +
                           String(CurrentRecipe.TargetBeanWeight) + " g | " +
                           String((millis() - StateStartTime) / 1000) + " s");
        }
        if (weightGround >= CurrentRecipe.TargetBeanWeight){
            Serial.println("[GRIND TEST] TARGET REACHED!");
            Serial.println("[GRIND TEST] GRIND_WeightReached flag: TRUE");
            Serial.println("[GRIND TEST] Motor turned OFF");
            Serial.println("[GRIND TEST] State transitioning to USER_PROMPT");
            StateFlags.GRIND_WeightReached = true;
            digitalWrite(MOTOR_PWM_PIN, LOW);  // Turn motor OFF
            CurrentState = USER_PROMPT;
            StateStartTime = millis();
            memset(&StateFlags, 0, sizeof(StateFlags));
            lastMeasureTime = 0; // Reset for next state
            lastDirectionSwitch = 0; // Reset for next state
            motorDirHigh = false;
            return;
        }
    }
}

void HandleUSER_PROMPT(){
#if TEST_STOP_AFTER == 1
    // Grind is done - wait for the app's Continue, then go back to IDLE
    // (the app shows DONE). No pumps, no heater.
    if (StateFlags.GENERAL_Initialized == false){
        Serial.println("[TEST_STOP_AFTER] Grind done. Tap Continue in the app to finish.");
        StateStartTime = millis();
        StateFlags.GENERAL_Initialized = true;
    }
    if (UserAcknowledgmentReceived) {
        UserAcknowledgmentReceived = false;
        Serial.println("[TEST_STOP_AFTER] Finished - back to IDLE, water side skipped.");
        CurrentState = IDLE;
        StateStartTime = millis();
        memset(&StateFlags, 0, sizeof(StateFlags));
    } else if (millis() - StateStartTime > 120000) {
        Serial.println("[TEST_STOP_AFTER] TIMEOUT waiting for Continue");
        PrintFault("App / user", "No 'Continue' from the app within 2 minutes",
                   "USER or BLUETOOTH - the tap never reached the machine",
                   "Is the app still connected? Look above for '[BLE] App disconnected'.");
        CurrentState = ERROR;
        StateStartTime = millis();
        memset(&StateFlags, 0, sizeof(StateFlags));
    }
    return;
#endif

    if (StateFlags.GENERAL_Initialized == false){ // First run this state
        pinMode(PUMP_1_PIN, OUTPUT);

        Serial.println("[USER_PROMPT] Move container to dispenser and press 'c' to confirm");
        StateStartTime = millis();
        StateDuration = 120000;  // 2 minute max wait for user confirmation

        StartFlowSensor(FLOW_SENSOR_PIN_1);

        StateFlags.GENERAL_Initialized = true;
    }

    // PHASE 1: Wait for user confirmation
    if (StateFlags.USER_PromptAcknowledged == false) {
        bool cupConfirmed = false;
        // Check for serial input
        if (Serial.available()) {
            char input = Serial.read();
            if (input == 'c' || input == 'C') cupConfirmed = true;
        }
        if (UserAcknowledgmentReceived) {   // set by onWrite() for the app's "START_DISPENSE"
            UserAcknowledgmentReceived = false;
            cupConfirmed = true;
        }
        if (cupConfirmed) {
            StateFlags.USER_PromptAcknowledged = true;

            // Start PUMP_1 (fill boiler)
            digitalWrite(PUMP_1_PIN, HIGH);
            StartFlowRateWindow();
            Serial.println("[USER_PROMPT] Container confirmed. Pump started - filling boiler...");
            Serial.println("[USER_PROMPT] Target water weight: " + String(CurrentRecipe.TargetWaterWeight) + " mL");

            // Reset pump timer
            StateStartTime = millis();
            CurrentWeightWater = 0.0;
            return;
        }

        // Check for timeout waiting for confirmation
        if (millis() - StateStartTime > StateDuration){
            StateFlags.USER_TimeoutOccurred = true;
            Serial.println("[USER_PROMPT] TIMEOUT waiting for user confirmation");
            PrintFault("App / user", "No confirmation (container moved to dispenser) within 2 minutes",
                       "USER or BLUETOOTH - the tap never reached the machine",
                       "Is the app still connected? Look above for '[BLE] App disconnected'.");
            detachInterrupt(digitalPinToInterrupt(FLOW_SENSOR_PIN_1));
            CurrentState = ERROR;
            StateStartTime = millis();
            memset(&StateFlags, 0, sizeof(StateFlags));
            return;
        }
        return;  // Keep waiting for confirmation
    }

    // PHASE 2: Pump until target water weight reached
    UpdateFlowPulseWatchdog();

    // Water accumulated since pump started - updated every loop so the
    // target check below stops the pump right away (at ~60 mL/s, checking
    // once a second overshot by up to 60 mL).
    CurrentWeightWater = (float)ReadFlowPulseCount() / FLOW_SENSOR_CALIBRATION;

    // Measure flow rate (one-second average).
    if (FlowSampleDue()) {
        CurrentFlowRate = CalculateFlowRate();

        Serial.print("[USER_PROMPT] Flow Rate: ");
        Serial.print(CurrentFlowRate);
        Serial.print(" mL/sec | Water accumulated: ");
        Serial.print(CurrentWeightWater);
        Serial.println(" mL");

        // Detect if flow is present (threshold: > 0.1 mL/sec)
        if (CurrentFlowRate > 0.1 && StateFlags.PUMP_FlowDetected == false) {
            StateFlags.PUMP_FlowDetected = true;
            Serial.println("[USER_PROMPT] Flow detected!");
        }

    }

    // A zero rate sample between turbine pulses is normal. Declare a fault
    // only after no physical pulse arrives for the configured timeout.
    if (StateFlags.PUMP_FlowDetected &&
        millis() - LastObservedFlowPulseTime > FLOW_STOP_TIMEOUT_MS) {
        StateFlags.PUMP_TimeoutOccurred = true;
        Serial.println("[USER_PROMPT] Flow stopped unexpectedly!");
        PrintFault("Pump 1 (GPIO 36) / Flow sensor 1 (GPIO 6)",
                   "Water was flowing into the boiler, then the flow sensor stopped counting",
                   "HARDWARE - water ran out, air in the line, pump lost power, or sensor wire loose",
                   "Reservoir has water? Pump still making noise? 12 V supply on? "
                   "Flow sensor signal wire on GPIO 6 seated?");
        digitalWrite(PUMP_1_PIN, LOW);
        detachInterrupt(digitalPinToInterrupt(FLOW_SENSOR_PIN_1));
        CurrentState = ERROR;
        StateStartTime = millis();
        memset(&StateFlags, 0, sizeof(StateFlags));
        return;
    }

    // Check if target water weight reached
    if (CurrentWeightWater >= CurrentRecipe.TargetWaterWeight){
        Serial.println("[USER_PROMPT] Target water weight reached!");
        // Pulse total for calibrating: measure the real mL in the container,
        // then FLOW_SENSOR_CALIBRATION = pulses / real mL.
        Serial.println("[USER_PROMPT] Flow pulses: " + String(ReadFlowPulseCount()) +
                       " (" + String(CurrentWeightWater, 1) + " mL at the current calibration)");
        Serial.println("[USER_PROMPT] Pump turned OFF");
        Serial.println("[USER_PROMPT] State transitioning to HEAT");

        digitalWrite(PUMP_1_PIN, LOW);  // Turn pump OFF
        detachInterrupt(digitalPinToInterrupt(FLOW_SENSOR_PIN_1));  // Disable flow sensor interrupt
        noInterrupts();
        FlowPulseCount = 0;
        interrupts();

#if TEST_STOP_AFTER == 2
        Serial.println("[TEST_STOP_AFTER] Boiler fill done - back to IDLE, heater skipped.");
        CurrentState = IDLE;
        StateStartTime = millis();
        memset(&StateFlags, 0, sizeof(StateFlags));
        return;
#endif

        CurrentState = HEAT;
        StateStartTime = millis();
        memset(&StateFlags, 0, sizeof(StateFlags));
        return;
    }

    // Check for timeout during pumping (5 minutes)
    if (millis() - StateStartTime > 300000){
        StateFlags.PUMP_TimeoutOccurred = true;
        Serial.println("[USER_PROMPT] TIMEOUT during pumping");
        PrintFault("Pump 1 (GPIO 36) / Flow sensor 1 (GPIO 6)",
                   "Boiler fill did not reach its target in 5 minutes",
                   "HARDWARE (no/slow flow) or SOFTWARE (FLOW_SENSOR_CALIBRATION wrong)",
                   "If water clearly reached the boiler, the calibration is off (pulses per mL). "
                   "If little water moved, check the pump, tubing and priming.");
        digitalWrite(PUMP_1_PIN, LOW);  // Turn PUMP_1 OFF
        detachInterrupt(digitalPinToInterrupt(FLOW_SENSOR_PIN_1));
        CurrentState = ERROR;
        StateStartTime = millis();
        memset(&StateFlags, 0, sizeof(StateFlags));
        return;
    }
}

// The temperature has to stay at/above the target this long before DISPENSE.
const unsigned long HEAT_HOLD_MS = 5000;
unsigned long HeatHoldStart = 0;

void HandleHEAT(){
    if (StateFlags.GENERAL_Initialized == false){ // First run this state
        digitalWrite(HEATER_PIN, HIGH);  // Turn heater ON
        StateStartTime = millis();
        StateDuration  = 600000;  // 10 minute max heating time
        StateFlags.GENERAL_Initialized = true;
        HeatHoldStart = 0;
        Serial.println("[HEAT] Heater turned ON (GPIO " + String(HEATER_PIN) + ") - heating to " +
                       String(CurrentRecipe.TargetWaterTemp) + " C");
    }

    // Read current water temperature (blocking read - IDLE uses non-blocking)
    TempSensor.setWaitForConversion(true);
    TempSensor.requestTemperatures();
    CurrentTemperature = TempSensor.getTempCByIndex(0);

    // Progress line about once a second (each blocking read takes ~0.75 s)
    static unsigned long lastHeatPrint = 0;
    if (millis() - lastHeatPrint >= 1000) {
        lastHeatPrint = millis();
        Serial.println("[HEAT] Heater " + String(digitalRead(HEATER_PIN) ? "ON" : "OFF") +
                       " | " + String(CurrentTemperature, 1) + " C / target " +
                       String(CurrentRecipe.TargetWaterTemp) + " C | " +
                       String((millis() - StateStartTime) / 1000) + " s");
    }

    // Sensor unplugged/failed reads -127 C - without this the heater would
    // stay on until the 10 minute timeout.
    if (CurrentTemperature == DEVICE_DISCONNECTED_C){
        digitalWrite(HEATER_PIN, LOW);  // Turn heater OFF
        Serial.println("[HEAT] Temperature sensor not found - heater OFF");
        PrintFault("Temperature sensor DS18B20 (GPIO 21)",
                   "Sensor stopped answering during heating (read -127 C)",
                   "HARDWARE - sensor wire loose or disconnected",
                   "Data wire on GPIO 21, 4.7k pull-up between data and 3.3 V, 3.3 V and GND seated.");
        CurrentState = ERROR;
        StateStartTime = millis();
        memset(&StateFlags, 0, sizeof(StateFlags));
        return;
    }

    // Target must HOLD for HEAT_HOLD_MS before dispensing, so one high
    // reading (noise, or leftover heat from the last brew) can't start
    // Pump 2 early. While holding, the heater works like a thermostat:
    // OFF at/above target, back ON if it drops below.
    if (CurrentTemperature >= CurrentRecipe.TargetWaterTemp){
        digitalWrite(HEATER_PIN, LOW);  // Turn heater OFF while holding
        if (HeatHoldStart == 0) {
            HeatHoldStart = millis();
            Serial.println("[HEAT] Reached " + String(CurrentTemperature, 1) + " C - heater OFF, "
                           "holding " + String(HEAT_HOLD_MS / 1000) + " s to confirm");
        } else if (millis() - HeatHoldStart >= HEAT_HOLD_MS) {
            StateFlags.HEAT_TargetTempReached = true;
            HeatReachedC = CurrentTemperature;
            Serial.println("[HEAT] Target held for " + String(HEAT_HOLD_MS / 1000) + " s at " +
                           String(CurrentTemperature, 1) + " C (" +
                           String((millis() - StateStartTime) / 1000) +
                           " s heating). Moving to DISPENSE (Pump 2)");
            CurrentState   = DISPENSE;
            StateStartTime = millis();
            memset(&StateFlags, 0, sizeof(StateFlags));
            return;
        }
    } else {
        if (HeatHoldStart != 0) {
            Serial.println("[HEAT] Dropped to " + String(CurrentTemperature, 1) +
                           " C during the hold - heater back ON, hold restarts");
            HeatHoldStart = 0;
        }
        digitalWrite(HEATER_PIN, HIGH);  // below target - keep heating
    }

    // Check for overheat (safety limit)
    if (CurrentTemperature > MaxTemp){
        StateFlags.HEAT_OverheatTriggered = true;
        digitalWrite(HEATER_PIN, LOW);  // Turn heater OFF
        Serial.println("[HEAT] OVERHEAT - " + String(CurrentTemperature, 1) + " C is above the " +
                       String(MaxTemp, 0) + " C limit - heater OFF");
        PrintFault("Heater SSR (GPIO 17) / boiler",
                   "Water hotter than the " + String(MaxTemp, 0) + " C safety limit",
                   "HARDWARE - SSR stuck on, boiler low on water, or the sensor touching the element",
                   "Does the heater stay hot with GPIO 17 OFF? (stuck SSR) Is the boiler full? "
                   "Is the sensor in the water, away from the element?");
        CurrentState   = ERROR;
        StateStartTime = millis();
        memset(&StateFlags, 0, sizeof(StateFlags));
        return;
    }

    // Check for timeout
    if (millis() - StateStartTime > StateDuration){
        StateFlags.HEAT_TimeoutOccurred = true;
        digitalWrite(HEATER_PIN, LOW);  // Turn heater OFF
        Serial.println("[HEAT] TIMEOUT - still " + String(CurrentTemperature, 1) +
                       " C after 10 minutes - heater OFF");
        PrintFault("Heater SSR (GPIO 17) / temperature sensor (GPIO 21)",
                   "Target " + String(CurrentRecipe.TargetWaterTemp) + " C not reached in 10 minutes",
                   "HARDWARE - heater not getting power, or the sensor not in the water",
                   "SSR LED on when the heater is ON? Heater power plugged in? "
                   "If the [HEAT] lines never rose at all, the sensor is not in the water.");
        CurrentState = ERROR;
        StateStartTime = millis();
        memset(&StateFlags, 0, sizeof(StateFlags));
        return;
    }
}

// Water already poured in this brew (finished showerhead fills)
float DispensedSoFarML = 0.0;

String DispensePourName() {
  return CurrentPour == 0 ? String("Bloom") : "Pour " + String(CurrentPour) + "/4";
}

void StartShowerheadFill(float requestedVolumeML) {
    CurrentFillTargetML = requestedVolumeML > SHOWERHEAD_CAPACITY_ML
                              ? SHOWERHEAD_CAPACITY_ML
                              : requestedVolumeML;
    FillStartPulseCount = ReadFlowPulseCount();
    DispensePhaseStartTime = millis();
    CurrentDispensePhase = DISPENSE_FILL_SHOWERHEAD;

    // Keep the valve open while pumping. It stays open during the subsequent drain.
    digitalWrite(SOLENOID_PIN, HIGH);
    digitalWrite(PUMP_2_PIN, HIGH);
    StartFlowRateWindow();
    Serial.println("[DISPENSE] " + DispensePourName() + ": Pump 2 ON + valve OPEN - filling showerhead with " +
                   String(CurrentFillTargetML, 1) + " mL");
}
void StopDispenseWithError(const char *message) {
    digitalWrite(PUMP_2_PIN, LOW);
    digitalWrite(SOLENOID_PIN, LOW);
    detachInterrupt(digitalPinToInterrupt(FLOW_SENSOR_PIN_2));

    StateFlags.DISPENSE_TimeoutOccurred = true;
    StateFlags.GENERAL_Initialized = false;
    CurrentState = ERROR;
    StateStartTime = millis();
    Serial.println(message);
    PrintFault("Pump 2 (GPIO 37) / valve (GPIO 35) / Flow sensor 2 (GPIO 7)",
               String(message) + " | " + DispensePourName() + ", " +
                   String(DispensedSoFarML, 1) + " mL poured so far",
               "HARDWARE most of the time - boiler empty, pump/valve not powered, or sensor wire",
               "Boiler has water? Pump 2 makes noise? Valve clicks open? Flow sensor wire on GPIO 7? "
               "Run Pump 2 in Hardware Testing to separate pump from sensor.");
}
void HandleDISPENSE(){
    if (StateFlags.GENERAL_Initialized == false) { // First run in this state
        pinMode(SOLENOID_PIN, OUTPUT);
        pinMode(PUMP_2_PIN, OUTPUT);
        StartFlowSensor(FLOW_SENSOR_PIN_2);

        // Prefer the requested recipe volume. The measured boiler volume is a fallback
        // for the current standalone test configuration.
        TotalDispenseTargetML = CurrentRecipe.TargetWaterWeight > 0
                                    ? CurrentRecipe.TargetWaterWeight
                                    : CurrentWeightWater;
        if (TotalDispenseTargetML <= 0.0) {
            StopDispenseWithError("[DISPENSE] ERROR: No target water volume available");
            return;
        }

        BloomTargetML = weightGround * 2.0;
        if (BloomTargetML > TotalDispenseTargetML) {
            BloomTargetML = TotalDispenseTargetML;
        }
        PourTargetML = (TotalDispenseTargetML - BloomTargetML) / 4.0;
        CurrentPour = 0;
        CurrentPourTargetML = BloomTargetML;
        CurrentPourDispensedML = 0.0;
        DispensedSoFarML = 0.0;

        // Timeout includes a full allowed fill time and drain time for every 45 mL fill,
        // the bloom soak, and the three rests between the four regular pours.
        unsigned int fillCount = (unsigned int)((TotalDispenseTargetML + SHOWERHEAD_CAPACITY_ML - 0.001) /
                                                 SHOWERHEAD_CAPACITY_ML);
        StateDuration = (unsigned long)fillCount *
                            (FILL_FLOW_TIMEOUT_MS + SHOWERHEAD_DRAIN_TIME_MS) +
                        BLOOM_SOAK_TIME_MS + (3 * PAUSE_BETWEEN_POURS_MS);
        StateStartTime = millis();

        StateFlags.DISPENSE_DispensingComplete = false;
        StateFlags.DISPENSE_TimeoutOccurred = false;
        StateFlags.GENERAL_Initialized = true;

        Serial.println("[DISPENSE] Starting volume-controlled bloom...");
        Serial.print("[DISPENSE] Total target: ");
        Serial.print(TotalDispenseTargetML);
        Serial.println(" mL");
        Serial.print("[DISPENSE] Bloom target: ");
        Serial.print(BloomTargetML);
        Serial.println(" mL");
        Serial.print("[DISPENSE] Each regular pour: ");
        Serial.print(PourTargetML);
        Serial.println(" mL");

        if (CurrentPourTargetML > 0.0) {
            StartShowerheadFill(CurrentPourTargetML);
        } else {
            CurrentDispensePhase = DISPENSE_BLOOM_SOAK;
            DispensePhaseStartTime = millis();
        }
        return;
    }

    if (millis() - StateStartTime > StateDuration) {
        StopDispenseWithError("[DISPENSE] TIMEOUT - Stopping dispense");
        return;
    }

    if (CurrentDispensePhase == DISPENSE_FILL_SHOWERHEAD) {
        const unsigned long pulseCount = ReadFlowPulseCount();
        unsigned long fillPulseCount = pulseCount - FillStartPulseCount;
        float fillVolumeML = (float)fillPulseCount / FLOW_SENSOR_CALIBRATION;

        // A real pulse resets the stop timeout. A single zero-flow sample is
        // therefore harmless; flow must remain absent for the full timeout.
        UpdateFlowPulseWatchdog();

        // Match USER_PROMPT's one-second flow-rate averaging window.
        if (FlowSampleDue()) {
            CurrentFlowRate = CalculateFlowRate();

            if (CurrentFlowRate > 0.1 && !StateFlags.PUMP_FlowDetected) {
                StateFlags.PUMP_FlowDetected = true;
                Serial.println("[DISPENSE] Flow detected!");
            }

        }

        if (StateFlags.PUMP_FlowDetected &&
            millis() - LastObservedFlowPulseTime > FLOW_STOP_TIMEOUT_MS) {
            StopDispenseWithError("[DISPENSE] ERROR: No flow pulses within stop timeout");
            return;
        }

        // Progress once a second while Pump 2 runs
        static unsigned long lastFillPrint = 0;
        if (millis() - lastFillPrint >= 1000) {
            lastFillPrint = millis();
            Serial.println("[DISPENSE] " + DispensePourName() +
                           " | Pump 2 " + String(digitalRead(PUMP_2_PIN) ? "ON" : "OFF") +
                           ", valve " + String(digitalRead(SOLENOID_PIN) ? "OPEN" : "CLOSED") +
                           " | Flow 2: " + String(fillPulseCount) + " pulses, " +
                           String(CurrentFlowRate, 1) + " mL/s" +
                           " | this fill " + String(fillVolumeML, 1) + "/" + String(CurrentFillTargetML, 1) +
                           " mL | total " + String(DispensedSoFarML + fillVolumeML, 0) + "/" +
                           String(TotalDispenseTargetML, 0) + " mL");
        }

        if (fillVolumeML >= CurrentFillTargetML) {
            // Stop adding water at the showerhead capacity; leave the valve open to drain.
            digitalWrite(PUMP_2_PIN, LOW);
            CurrentPourDispensedML += CurrentFillTargetML;
            DispensedSoFarML += CurrentFillTargetML;
            CurrentDispensePhase = DISPENSE_DRAIN_SHOWERHEAD;
            DispensePhaseStartTime = millis();

            unsigned long totalFillPulses = ReadFlowPulseCount() - FillStartPulseCount;
            Serial.println("[DISPENSE] " + DispensePourName() + ": fill done (" +
                           String(totalFillPulses) + " pulses = " + String(fillVolumeML, 1) +
                           " mL) - Pump 2 OFF, valve OPEN, draining " +
                           String(SHOWERHEAD_DRAIN_TIME_MS / 1000) + " s | total " +
                           String(DispensedSoFarML, 0) + "/" + String(TotalDispenseTargetML, 0) + " mL");
            return;
        }

        if (millis() - DispensePhaseStartTime > FLOW_START_TIMEOUT_MS &&
            ReadFlowPulseCount() == FillStartPulseCount) {
            StopDispenseWithError("[DISPENSE] ERROR: No flow detected while filling showerhead");
            return;
        }

        if (millis() - DispensePhaseStartTime > FILL_FLOW_TIMEOUT_MS) {
            StopDispenseWithError("[DISPENSE] ERROR: Showerhead fill timed out");
            return;
        }
        return;
    }

    // Countdown every 5 s while waiting (drain / bloom soak / rest)
    static unsigned long lastWaitPrint = 0;
    unsigned long waitTotalMs = CurrentDispensePhase == DISPENSE_DRAIN_SHOWERHEAD ? SHOWERHEAD_DRAIN_TIME_MS
                              : CurrentDispensePhase == DISPENSE_BLOOM_SOAK       ? BLOOM_SOAK_TIME_MS
                              : CurrentDispensePhase == DISPENSE_PAUSE_BETWEEN_POURS ? PAUSE_BETWEEN_POURS_MS
                              : 0;
    if (waitTotalMs > 0 && millis() - lastWaitPrint >= 5000) {
        lastWaitPrint = millis();
        unsigned long waited = millis() - DispensePhaseStartTime;
        unsigned long left = waited < waitTotalMs ? (waitTotalMs - waited) / 1000 : 0;
        const char *what = CurrentDispensePhase == DISPENSE_DRAIN_SHOWERHEAD ? "Draining showerhead"
                         : CurrentDispensePhase == DISPENSE_BLOOM_SOAK       ? "Bloom soak"
                                                                              : "Resting between pours";
        Serial.println("[DISPENSE] " + String(what) + " - " + String(left) + " s left | total " +
                       String(DispensedSoFarML, 0) + "/" + String(TotalDispenseTargetML, 0) + " mL");
    }

    if (CurrentDispensePhase == DISPENSE_DRAIN_SHOWERHEAD) {
        if (millis() - DispensePhaseStartTime < SHOWERHEAD_DRAIN_TIME_MS) {
            return;
        }

        digitalWrite(SOLENOID_PIN, LOW);
        if (CurrentPourDispensedML + 0.01 < CurrentPourTargetML) {
            StartShowerheadFill(CurrentPourTargetML - CurrentPourDispensedML);
            return;
        }

        if (CurrentPour == 0) {
            CurrentDispensePhase = DISPENSE_BLOOM_SOAK;
            DispensePhaseStartTime = millis();
            Serial.println("[DISPENSE] Bloom complete. Starting bloom soak...");
            return;
        }

        if (CurrentPour >= 4) {
            CurrentDispensePhase = DISPENSE_COMPLETE;
        } else {
            CurrentDispensePhase = DISPENSE_PAUSE_BETWEEN_POURS;
            DispensePhaseStartTime = millis();
            Serial.println("[DISPENSE] Pour complete. Starting 30 second rest...");
        }
    }

    if (CurrentDispensePhase == DISPENSE_BLOOM_SOAK) {
        if (millis() - DispensePhaseStartTime < BLOOM_SOAK_TIME_MS) {
            return;
        }

        if (PourTargetML <= 0.0) {
            CurrentDispensePhase = DISPENSE_COMPLETE;
            return;
        }

        CurrentPour = 1;
        CurrentPourTargetML = PourTargetML;
        CurrentPourDispensedML = 0.0;
        Serial.println("[DISPENSE] Starting regular pour 1 of 4");
        StartShowerheadFill(CurrentPourTargetML);
        return;
    }

    if (CurrentDispensePhase == DISPENSE_PAUSE_BETWEEN_POURS) {
        if (millis() - DispensePhaseStartTime < PAUSE_BETWEEN_POURS_MS) {
            return;
        }

        CurrentPour++;
        CurrentPourTargetML = PourTargetML;
        CurrentPourDispensedML = 0.0;
        Serial.print("[DISPENSE] Starting regular pour ");
        Serial.print(CurrentPour);
        Serial.println(" of 4");
        StartShowerheadFill(CurrentPourTargetML);
        return;
    }

    if (CurrentDispensePhase == DISPENSE_COMPLETE) {
        digitalWrite(PUMP_2_PIN, LOW);
        digitalWrite(SOLENOID_PIN, LOW);
        detachInterrupt(digitalPinToInterrupt(FLOW_SENSOR_PIN_2));

        StateFlags.DISPENSE_DispensingComplete = true;
        StateFlags.GENERAL_Initialized = false;
        // Back to IDLE (was GRIND) so a finished brew reports "IDLE" over
        // BLE - the app's active-brew screen specifically watches for
        // status flipping to IDLE right after DISPENSE to show the "Enjoy
        // your Coffee!" screen. Leaving this as GRIND made the app jump
        // back to the grinding screen the instant the real coffee finished.
        CurrentState = IDLE;
        StateStartTime = millis();

        Serial.println("[DISPENSE] ========== DISPENSE COMPLETE ==========");
        Serial.print("[DISPENSE] Target water dispensed: ");
        Serial.print(TotalDispenseTargetML);
        Serial.println(" mL");
        // Debug: report overall pulse counts and computed volumes for the whole dispense
        Serial.print("[DISPENSE] Overall FlowPulseCount: ");
        const unsigned long totalPulseCount = ReadFlowPulseCount();
        Serial.println(totalPulseCount);
        float totalVolumeML = (float)totalPulseCount / FLOW_SENSOR_CALIBRATION;
        Serial.print("[DISPENSE] Overall Volume: ");
        Serial.print(totalVolumeML, 2);
        Serial.println(" mL");

        // One block with the setpoints next to what actually happened
        bool learning = strcmp(BrewModeName, "learn") == 0;
        unsigned long brewSec = BrewStartMs > 0 ? (millis() - BrewStartMs) / 1000 : 0;
        Serial.println("[DONE] ============ BREW SUMMARY ============");
        Serial.println(String("[DONE] Type:  ") +
                       (learning ? "Brew My Perfect Cup (learning - Q&A next)"
                                 : "My Perfect Cup (saved setpoints)"));
        Serial.println("[DONE] Beans: setpoint " + String(CurrentRecipe.TargetBeanWeight) +
                       " g | ground " + String(weightGround, 1) + " g");
        Serial.println("[DONE] Water: setpoint " + String(TotalDispenseTargetML, 0) +
                       " mL | dispensed " + String(DispensedSoFarML, 0) + " mL (flow sensor " +
                       String(totalVolumeML, 0) + " mL)");
        String tempLine = "[DONE] Temp:  setpoint " + String(RequestedTempC) + " C";
        if ((int)CurrentRecipe.TargetWaterTemp != RequestedTempC) {
            tempLine += " (test cap " + String(CurrentRecipe.TargetWaterTemp) + " C)";
        }
        tempLine += " | reached " + String(HeatReachedC, 1) + " C";
        Serial.println(tempLine);
        Serial.println("[DONE] Total brew time: " + String(brewSec / 60) + " min " +
                       String(brewSec % 60) + " s");
        Serial.println("[DONE] ======================================");
    }
}

void HandleERROR(){
    // Turn ALL actuators OFF (safety shutdown)
    digitalWrite(MOTOR_PWM_PIN, LOW);
    digitalWrite(PUMP_1_PIN, LOW);
    digitalWrite(PUMP_2_PIN, LOW);
    digitalWrite(HEATER_PIN, LOW);
    digitalWrite(SOLENOID_PIN, LOW);

    // Send error message to app (placeholder)
    // SendErrorToApp(StateFlags);

    // Leave ERROR when the app clears it (CLEAR_ERROR/RESET) or starts a new
    // brew - RecipeReceived is left set so HandleIDLE() picks the recipe up
    // and moves straight to GRIND.
    if (ClearErrorReceived || RecipeReceived){
        ClearErrorReceived = false;
        HwStatusMessage = "Ready";
        Serial.println("[ERROR] Cleared (Machine Fixed) - back to IDLE, ready to brew");
        CurrentState = IDLE;
        StateStartTime = millis();
        memset(&StateFlags, 0, sizeof(StateFlags));
        return;
    }

    // Check for user acknowledgment
    if (UserAcknowledgmentReceived == true){
        StateFlags.ERROR_ErrorAcknowledged = true;
        CurrentState = IDLE;
        StateStartTime = millis();
        memset(&StateFlags, 0, sizeof(StateFlags));
        UserAcknowledgmentReceived = false;  // Reset flag
        BootStep = 0;  // Reset boot sequence
        BootRetries = 0;
        return;
    }

    // Check for timeout (10 minutes)
    if (millis() - StateStartTime > 600000){
        StateFlags.ERROR_Shutdown = true;
        // System halt or deep sleep
    }
}

//======================================================================================
// IMPLEMENTATION LOGIC
//======================================================================================

// One "old -> new" line for the learning log
void PrintLearnChange(const char *label, float oldVal, float newVal, const char *unit,
                      const char *upMeaning, const char *downMeaning) {
    String line = String("[LEARN] ") + label + String(oldVal, 0) + unit + " -> " +
                  String(newVal, 0) + unit;
    float diff = newVal - oldVal;
    if (diff > 0)      line += "  (+" + String(diff, 0) + ", " + upMeaning + ")";
    else if (diff < 0) line += "  (" + String(diff, 0) + ", " + downMeaning + ")";
    else               line += "  (no change)";
    Serial.println(line);
}

// LEARN_RESULT from the app's Q&A screen, e.g.
// {"cmd":"LEARN_RESULT","r":14,"s":"Too weak","t0":204,"t1":205,"g0":16,"g1":15,"b0":27,"b1":28,"w":250}
// The algorithm runs in the app (algorithm.ts) - this just logs what it did.
void PrintLearnResult(const String &json) {
    StaticJsonDocument<256> doc;
    if (deserializeJson(doc, json) != DeserializationError::Ok) {
        Serial.println("[LEARN] Could not read the Q&A result");
        return;
    }
    int rating = doc["r"] | 0;
    const char *strength = doc["s"] | "?";
    float t0 = doc["t0"] | 0.0, t1 = doc["t1"] | 0.0;
    float g0 = doc["g0"] | 0.0, g1 = doc["g1"] | 0.0;
    float b0 = doc["b0"] | 0.0, b1 = doc["b1"] | 0.0;
    float w  = doc["w"]  | 0.0;

    Serial.println("[LEARN] ========== LEARNING ALGORITHM ==========");
    Serial.println("[LEARN] You rated it " + String(rating) + "/20, strength: " + String(strength));
    if (t0 == t1 && g0 == g1 && b0 == b1) {
        Serial.println("[LEARN] Rated 19-20 and just right - setpoints kept the same");
    }
    PrintLearnChange("Water temp: ", t0, t1, " F", "hotter = stronger extraction",
                     "cooler = less bitter");
    Serial.println("[LEARN]             (machine heats to " +
                   String((int)lround((t1 - 32) * 5.0 / 9.0)) + " C next brew)");
    PrintLearnChange("Beans:      ", b0, b1, " g", "more coffee = stronger",
                     "less coffee = milder");
    PrintLearnChange("Grind size: ", g0, g1, "", "coarser", "finer");
    Serial.println("[LEARN]             (saved in the app only - the grinder runs to bean weight)");
    Serial.println("[LEARN] Water:      " + String(w, 0) + " mL (fixed)");
    Serial.println("[LEARN] Saved as the new My Perfect Cup setpoints");
    Serial.println("[LEARN] ==========================================");
}

// ---------------------------------------------------------------------------
// Transition log - prints a line every time the machine state, the dispense
// phase, the hardware test, or any output pin changes. It reads the pins
// themselves, so it catches every change no matter which code made it.
// ---------------------------------------------------------------------------
const char *DispensePhaseLogName(DispensePhase phase) {
    switch (phase) {
        case DISPENSE_BLOOM:               return "Bloom";
        case DISPENSE_FILL_SHOWERHEAD:     return "Fill showerhead";
        case DISPENSE_DRAIN_SHOWERHEAD:    return "Drain showerhead";
        case DISPENSE_BLOOM_SOAK:          return "Bloom soak";
        case DISPENSE_PAUSE_BETWEEN_POURS: return "Pause between pours";
        case DISPENSE_COMPLETE:            return "Complete";
    }
    return "?";
}

String LogTime() {
    return "[" + String(millis() / 1000.0, 1) + "s] ";
}

String LogContext() {
    String ctx = String(BleStateName(CurrentState));
    if (CurrentState == DISPENSE) ctx += " / " + String(DispensePhaseLogName(CurrentDispensePhase));
    if (HwTest != HW_NONE)        ctx += " / test " + String(HwTestName());
    if (TempReadingValid())       ctx += " | " + String(CurrentTemperature, 1) + " C";
    return ctx;
}

void LogTransitions() {
    // Machine state
    static MachineStates logState = IDLE;
    static unsigned long logStateSince = 0;
    if (CurrentState != logState) {
        Serial.println(LogTime() + "[STATE] " + String(BleStateName(logState)) + " -> " +
                       String(BleStateName(CurrentState)) + "  (was in " +
                       String(BleStateName(logState)) + " for " +
                       String((millis() - logStateSince) / 1000.0, 1) + " s)");
        logState = CurrentState;
        logStateSince = millis();
    }

    // Dispense phase (only meaningful while dispensing)
    static int logPhase = -1;
    static unsigned int logPour = 0;
    int phase = (CurrentState == DISPENSE) ? (int)CurrentDispensePhase : -1;
    if (phase != logPhase || (phase != -1 && CurrentPour != logPour)) {
        if (phase != -1) {
            Serial.println(LogTime() + "[PHASE] " + String(DispensePhaseLogName(CurrentDispensePhase)) +
                           " | " + DispensePourName() + " | dispensed so far " +
                           String(DispensedSoFarML, 1) + " mL");
        }
        logPhase = phase;
        logPour = CurrentPour;
    }

    // Hardware test start / stop
    static HwTestMode logTest = HW_NONE;
    if (HwTest != logTest) {
        if (HwTest != HW_NONE) Serial.println(LogTime() + "[TEST] Running: " + String(HwTestName()));
        else                   Serial.println(LogTime() + "[TEST] Finished - back to " +
                                              String(BleStateName(CurrentState)));
        logTest = HwTest;
    }

    // Every output pin
    struct PinWatch { uint8_t pin; const char *name; const char *onText; const char *offText; int last; };
    static PinWatch pins[] = {
        {MOTOR_PWM_PIN, "Grinder motor", "ON",   "OFF",    -1},
        {MOTOR_DIR_PIN, "Grinder dir",   "HIGH", "LOW",    -1},
        {PUMP_1_PIN,    "Pump 1",        "ON",   "OFF",    -1},
        {PUMP_2_PIN,    "Pump 2",        "ON",   "OFF",    -1},
        {SOLENOID_PIN,  "Valve",         "OPEN", "CLOSED", -1},
        {HEATER_PIN,    "Heater",        "ON",   "OFF",    -1},
    };
    for (PinWatch &p : pins) {
        int now = digitalRead(p.pin);
        if (now == p.last) continue;
        bool first = (p.last == -1);
        p.last = now;
        if (first && now == LOW) continue;  // boot: don't list every pin as OFF

        String line = LogTime() + "[OUTPUT] " + p.name + " " + (now ? p.onText : p.offText) +
                      "  (" + LogContext() + ")";
        // Pump 2 / valve on outside a brew pour or a test = something unexpected
        if (now == HIGH && (p.pin == PUMP_2_PIN || p.pin == SOLENOID_PIN) &&
            CurrentState != DISPENSE && HwTest == HW_NONE) {
            line += "  !! NOT EXPECTED HERE";
        }
        Serial.println(line);
    }
}

// Watches the sensors and the Bluetooth link the whole time and prints a
// [FAULT] / [WARN] when a part drops out, and an [OK] when it comes back.
void MonitorParts() {
    // Bluetooth dropped - only a fault if a brew or test was running
    if (BleDisconnectPending) {
        BleDisconnectPending = false;
        if (CurrentState != IDLE || HwTest != HW_NONE) {
            PrintFault("Bluetooth link to the app",
                       "App disconnected during " + LogContext(),
                       "PHONE/APP side usually - app closed, phone too far, or phone Bluetooth off",
                       "The machine keeps going on its own; reopen the app to reconnect. "
                       "If it disconnects together with a reset (boot lines below), it is power.");
        }
    }

    // Temperature sensor (updated in IDLE/ERROR every 1 s and in HEAT)
    static int lastTempOk = -1;
    if (CurrentState == IDLE || CurrentState == ERROR || CurrentState == HEAT) {
        int tempOk = TempReadingValid() ? 1 : 0;
        if (lastTempOk != -1 && tempOk != lastTempOk) {
            if (!tempOk) {
                PrintFault("Temperature sensor DS18B20 (GPIO 21)", "Stopped answering (" + LogContext() + ")",
                           "HARDWARE - wire loose or disconnected",
                           "Data on GPIO 21, 4.7k pull-up to 3.3 V, 3.3 V and GND.");
            } else {
                Serial.println(LogTime() + "[OK] Temperature sensor answering again: " +
                               String(CurrentTemperature, 1) + " C");
            }
        }
        lastTempOk = tempOk;
    }

    // Scale - an HX711 that is not ready for over 1 s is not answering
    // (a working one is ready ~10 times a second).
    static unsigned long notReadySince[2] = {0, 0};
    static bool reported[2] = {false, false};
    bool ready[2] = {LoadCellBeans_1.is_ready(), LoadCellBeans_2.is_ready()};
    const char *names[2] = {"Scale HX711 #1 (DOUT 18 / CLK 8)", "Scale HX711 #2 (DOUT 19 / CLK 20)"};
    for (int i = 0; i < 2; i++) {
        if (ready[i]) {
            if (reported[i]) Serial.println(LogTime() + "[OK] " + String(names[i]) + " answering again");
            notReadySince[i] = 0;
            reported[i] = false;
        } else {
            if (notReadySince[i] == 0) notReadySince[i] = millis();
            if (!reported[i] && millis() - notReadySince[i] > 1000) {
                reported[i] = true;
                PrintFault(names[i], "Not answering for over 1 s (" + LogContext() + ")",
                           "HARDWARE - wire loose, no power, or a short",
                           "VCC/GND (not swapped), DOUT/CLK seated. If it went with a reset, check for a short.");
            }
        }
    }
}

// Why the board last restarted - a brownout or crash shows up here.
void PrintResetReason() {
    esp_reset_reason_t r = esp_reset_reason();
    switch (r) {
        case ESP_RST_POWERON:
            Serial.println("[BOOT] Reset reason: power on (normal)"); break;
        case ESP_RST_SW:
            Serial.println("[BOOT] Reset reason: software restart / upload (normal)"); break;
        case ESP_RST_EXT:
            Serial.println("[BOOT] Reset reason: reset button (normal)"); break;
        case ESP_RST_BROWNOUT:
            PrintFault("Power supply", "Board restarted because the voltage dipped (BROWNOUT)",
                       "HARDWARE - power",
                       "What turned on right before? (grinder start/reverse, pump, heater). "
                       "Separate motor supply, shared ground, bulk capacitor near the ESP32.");
            break;
        case ESP_RST_PANIC:
            PrintFault("Firmware", "Board restarted after a crash (PANIC)",
                       "SOFTWARE - a bug in the code",
                       "Scroll up: the 'Guru Meditation' lines before the reboot say where it crashed.");
            break;
        case ESP_RST_INT_WDT:
        case ESP_RST_TASK_WDT:
        case ESP_RST_WDT:
            PrintFault("Firmware", "Board restarted because the code froze (WATCHDOG)",
                       "SOFTWARE most likely - something blocked too long",
                       "Note which [STATE]/[OUTPUT] line was last before the reboot.");
            break;
        default:
            Serial.println("[BOOT] Reset reason code: " + String((int)r)); break;
    }
}

void setup() {
    Serial.begin(115200);
    delay(200);
    Serial.println();
    Serial.println("[BOOT] ===== PO1 starting =====");
    PrintResetReason();

    // Every actuator OFF before anything else.
    pinMode(MOTOR_PWM_PIN, OUTPUT);
    pinMode(MOTOR_DIR_PIN, OUTPUT);
    pinMode(PUMP_1_PIN, OUTPUT);
    pinMode(PUMP_2_PIN, OUTPUT);
    pinMode(SOLENOID_PIN, OUTPUT);
    pinMode(HEATER_PIN, OUTPUT);
    AllOutputsOff();
    digitalWrite(MOTOR_DIR_PIN, LOW);

    TempSensor.begin();
    // 0 means nothing answered on the OneWire bus (wiring or the 4.7k pull-up).
    Serial.println("[TEMP] Sensors found on GPIO " + String(TEMP_SENSOR_PIN) + ": " +
                   String(TempSensor.getDeviceCount()));
    if (TempSensor.getDeviceCount() == 0) {
        PrintFault("Temperature sensor DS18B20 (GPIO 21)", "Not found at startup - heating will fail",
                   "HARDWARE - sensor not connected or missing the pull-up",
                   "Data on GPIO 21, 4.7k pull-up between data and 3.3 V, 3.3 V and GND.");
    }
    TempSensor.setWaitForConversion(false);
    TempSensor.requestTemperatures();

    BleSetup();
    HandleTARE();
    Serial.println("[BOOT] Ready - brew or hardware test from the app");
}

void loop(){
    // BLE work deferred from callbacks - see the comment above
    // BleStatusUpdatePending for why this can't happen inside onWrite/etc.

    if (BleAdvertisingRestartPending) {
        BLEDevice::startAdvertising();
        BleAdvertisingRestartPending = false;
    }
    if (BleStatusUpdatePending) {
        BleSendStatusUpdate();
        BleStatusUpdatePending = false;
    }

    // Serial Monitor: every state / phase / output change since the last loop
    LogTransitions();
    MonitorParts();

    // Faster updates while IDLE so the Hardware Testing page feels live.
    static unsigned long lastBleNotify = 0;
    unsigned long notifyEveryMs = (CurrentState == IDLE || CurrentState == ERROR) ? 500 : 2000;
    if (pBleServer->getConnectedCount() > 0 && millis() - lastBleNotify > notifyEveryMs) {
        BleSendStatusUpdate();
        lastBleNotify = millis();
    }

    // Serial Monitor: print every time the app's screen changes.
    static const char *lastAppScreen = "";
    const char *appScreen = AppScreenName();
    if (strcmp(appScreen, lastAppScreen) != 0) {
        lastAppScreen = appScreen;
        Serial.println("========== [APP] Screen: " + String(appScreen) + " ==========");
    }

    // Just went into ERROR - tell the Hardware Testing page.
    static MachineStates lastState = IDLE;
    if (CurrentState == ERROR && lastState != ERROR) {
        Serial.println("[ERROR] !!!!! Machine stopped in ERROR during " +
                       String(BleStateName(lastState)) +
                       " - everything OFF. The reason is in the line above. "
                       "Check it with Hardware Testing, then tap Machine Fixed.");
        HwStatusMessage = "Machine error - fix, then Machine Fixed";
        BleStatusUpdatePending = true;
    }
    lastState = CurrentState;

    // "Machine Fixed" (CLEAR_ERROR) only means something while in ERROR - drop
    // a stray one so it can't instantly clear a future error.
    if (ClearErrorReceived && CurrentState != ERROR) {
        ClearErrorReceived = false;
    }

    // Serial Monitor: 'x' stops a running hardware test.
    if (HwTest != HW_NONE && Serial.available()) {
        char input = Serial.read();
        if (input == 'x' || input == 'X') StopHwTest("Stopped from Serial");
    }

    // Hardware Testing page commands
    if (HwCommandPending) {
        String command = String(PendingHwCommand);
        HwCommandPending = false;
        HandleHwCommand(command);
    }

    // Q&A result from the app - show what the learning algorithm changed
    if (LearnLogPending) {
        LearnLogPending = false;
        PrintLearnResult(String(PendingLearnLog));
    }

    // A brew command from the app ends any running test first.
    if (HwTest != HW_NONE && (RecipeReceived || StartCommandReceived)) {
        StopHwTest("Brew started");
    }

    // "Machine Fixed" while a test is running in ERROR - stop the test first,
    // then HandleERROR() below clears the error.
    if (HwTest != HW_NONE && ClearErrorReceived && CurrentState == ERROR) {
        StopHwTest("Machine fixed");
    }

    // Checked every loop regardless of CurrentState, so it works no matter
    // what the machine is doing when the app sends it.
    if (EmergencyStopReceived) {
        if (HwTest != HW_NONE) StopHwTest("Emergency stop");
        digitalWrite(MOTOR_PWM_PIN, LOW);
        digitalWrite(PUMP_1_PIN, LOW);
        digitalWrite(PUMP_2_PIN, LOW);
        digitalWrite(HEATER_PIN, LOW);
        digitalWrite(SOLENOID_PIN, LOW);
        Serial.println("[EMERGENCY_STOP] All actuators OFF");
        PrintFault("App", "Emergency stop pressed during " + String(BleStateName(CurrentState)),
                   "USER - not a machine fault", "Tap Machine Fixed in the app to go back to IDLE.");
        EmergencyStopReceived = false;
        CurrentState = ERROR;
        StateStartTime = millis();
        memset(&StateFlags, 0, sizeof(StateFlags));
    }

    // While a hardware test runs, the brew state machine waits (IDLE or ERROR).
    if (CurrentState == IDLE || CurrentState == ERROR) {
        UpdateIdleSensors();
        if (HwTest != HW_NONE) {
            RunHwTest();
            return;
        }
    }

    switch(CurrentState){
        case IDLE:
            HandleIDLE();
            break;
        case GRIND:
            HandleGRIND();
            break;
        case USER_PROMPT:
            HandleUSER_PROMPT();
            break;
        case HEAT:
            HandleHEAT();
            break;
        case DISPENSE:
            HandleDISPENSE();
            break;
        case ERROR:
            HandleERROR();
            break;
    }
}
