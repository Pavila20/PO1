/*
 * Hardware test build.
 * One firmware for bench-testing every part of the machine from the app's
 * Hardware Testing page (Settings -> Hardware Testing), so nothing needs to
 * be reflashed between tests. Nothing runs on its own: every actuator stays
 * OFF until the app starts a test, and only one test runs at a time
 * (starting a new test stops the current one first).
 *
 * Commands (BLE, sent by the app's Hardware Testing page):
 *   {"cmd":"TEST_GRINDER","seconds":10}      motor on, direction flips every 5s
 *   {"cmd":"TEST_GRIND_WEIGHT","grams":20}   grinder + scale: grind until +N g
 *   {"cmd":"TEST_PUMP","pump":1,"ml":100}    pump until N mL on its flow sensor
 *   {"cmd":"TEST_PUMP","pump":2,"seconds":5} pump for N s (ignores flow sensor)
 *   {"cmd":"TEST_SOLENOID","seconds":5}      open the solenoid for N s
 *   {"cmd":"TEST_HEATER","tempC":40}         heater on until N C
 *   TARE                                     zero the scale (only when idle)
 *   STOP_TEST / EMERGENCY_STOP / RESET       everything OFF
 *
 * Pump 2 always opens the solenoid while it runs, same as the real dispense.
 *
 * Serial (115200): 'x' = stop everything.
 */

#include <Arduino.h>

#include <BLEDevice.h>
#include <BLEServer.h>
#include <BLEUtils.h>
#include <BLE2902.h>
#include <ArduinoJson.h>
#include "HX711.h"
#include <OneWire.h>
#include <DallasTemperature.h>
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"

//======================================================================================
// GPIO PIN CONFIGURATION - matches the PCB pin list
//======================================================================================
#define FLOW_SENSOR_PIN_1  6
#define FLOW_SENSOR_PIN_2  7
#define MOTOR_DIR_PIN     15
#define MOTOR_PWM_PIN     16
#define HEATER_PIN        17  // SSR
#define DOUT_1            18  // HX711_ADC1
#define CLK_1              8  // HX711_CLK1
#define DOUT_2            19  // HX711_ADC2
#define CLK_2             20  // HX711_CLK2
#define SOLENOID_PIN      35
#define PUMP_1_PIN        36
#define PUMP_2_PIN        37
#define TEMP_SENSOR_PIN   21

//======================================================================================
// SAFETY LIMITS
//======================================================================================
const unsigned long GRINDER_MAX_MS = 60000;
const unsigned long DIRECTION_SWITCH_MS = 5000;
const float MAX_BEAN_WEIGHT_G = 75.0;
const unsigned long PUMP_MAX_MS = 60000;
const unsigned long FLOW_START_TIMEOUT_MS = 5000;
const unsigned long SOLENOID_MAX_MS = 30000;
const unsigned long HEATER_MAX_MS = 600000;
const float HEATER_MAX_TARGET_C = 95.0;
const float HEATER_CUTOFF_C = 100.0;

//======================================================================================
// SENSORS
//======================================================================================
HX711 LoadCellBeans_1;
HX711 LoadCellBeans_2;
float Offset_1 = 0.0;
float Offset_2 = 0.0;
float CalibrationFactor_1 = 164.6 / 69800;
float CalibrationFactor_2 = 164.6 / 71600;
float CurrentWeight = 0.0;
unsigned long LastWeightRead = 0;

OneWire OneWireInstance(TEMP_SENSOR_PIN);
DallasTemperature TempSensor(&OneWireInstance);
float CurrentTemperature = DEVICE_DISCONNECTED_C;
unsigned long LastTempRead = 0;

const float FLOW_SENSOR_CALIBRATION = 0.272; // pulses per mL, both sensors
volatile unsigned long FlowPulseCount_1 = 0;
volatile unsigned long FlowPulseCount_2 = 0;

void IRAM_ATTR FlowSensor1ISR() { FlowPulseCount_1 = FlowPulseCount_1 + 1; }
void IRAM_ATTR FlowSensor2ISR() { FlowPulseCount_2 = FlowPulseCount_2 + 1; }

unsigned long ReadFlowPulses(int sensor) {
  noInterrupts();
  unsigned long count = sensor == 1 ? FlowPulseCount_1 : FlowPulseCount_2;
  interrupts();
  return count;
}

void ResetFlowPulses() {
  noInterrupts();
  FlowPulseCount_1 = 0;
  FlowPulseCount_2 = 0;
  interrupts();
}

float FlowMl(int sensor) {
  return (float)ReadFlowPulses(sensor) / FLOW_SENSOR_CALIBRATION;
}

bool SensorsStarted = false;

//======================================================================================
// TEST STATE
//======================================================================================
enum TestMode { NONE, GRINDER, GRIND_WEIGHT, PUMP, SOLENOID, HEATER };
TestMode CurrentTest = NONE;

int TestPump = 1;
unsigned long TestDurationMs = 0;  // time-based tests
float TestTargetMl = 0.0;          // pump by volume (0 = time-based)
float TestTargetGrams = 0.0;
float TestTargetTempC = 0.0;
float InitialWeight = 0.0;
float GroundWeight = 0.0;
unsigned long TestStartTime = 0;
unsigned long LastDirectionSwitch = 0;
bool MotorDirHigh = false;
String StatusMessage = "Waiting for app";

const char *TestName() {
  switch (CurrentTest) {
    case NONE: return "";
    case GRINDER: return "GRINDER";
    case GRIND_WEIGHT: return "GRIND_WEIGHT";
    case PUMP: return TestPump == 1 ? "PUMP1" : "PUMP2";
    case SOLENOID: return "SOLENOID";
    case HEATER: return "HEATER";
  }
  return "";
}

//======================================================================================
// BLE COMMUNICATION (app <-> machine)
//======================================================================================
#define BLE_SERVICE_UUID      "6e400001-b5a3-f393-e0a9-e50e24dcca9e"
#define BLE_STATUS_CHAR_UUID  "6e400003-b5a3-f393-e0a9-e50e24dcca9e" // NOTIFY: machine -> app
#define BLE_COMMAND_CHAR_UUID "6e400002-b5a3-f393-e0a9-e50e24dcca9e" // WRITE:  app -> machine

BLEServer *pBleServer = nullptr;
BLECharacteristic *pBleStatusChar = nullptr;
BLECharacteristic *pBleCommandChar = nullptr;

// BLE callbacks run on the Bluetooth task's small stack - they only copy the
// command and set flags, the real work happens in loop().
volatile bool BleAdvertisingRestartPending = false;
volatile bool BleStatusUpdatePending = false;
volatile bool CommandPending = false;
char PendingCommand[160];

class BleServerCallbacks : public BLEServerCallbacks {
  void onConnect(BLEServer *server) override {
    Serial.println("[BLE] App connected");
  }
  void onDisconnect(BLEServer *server) override {
    Serial.println("[BLE] App disconnected");
    BleAdvertisingRestartPending = true;
  }
};

class BleCommandCallbacks : public BLECharacteristicCallbacks {
  void onWrite(BLECharacteristic *characteristic) override {
    String value = String(characteristic->getValue().c_str());
    Serial.print("[BLE] Command received: ");
    Serial.println(value);
    strncpy(PendingCommand, value.c_str(), sizeof(PendingCommand) - 1);
    PendingCommand[sizeof(PendingCommand) - 1] = '\0';
    CommandPending = true;
  }
};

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

// Short keys keep the packet small enough for one BLE notification.
// act is a bitmask of what's ON: 1 motor, 2 pump 1, 4 pump 2, 8 solenoid,
// 16 heater.
void BleSendStatusUpdate() {
  StaticJsonDocument<384> doc;
  doc["status"] = CurrentTest == NONE ? "IDLE" : "TEST";
  doc["test"] = TestName();
  doc["msg"] = StatusMessage.substring(0, 32);
  doc["ready"] = SensorsStarted;
  doc["w"] = serialized(String(CurrentWeight, 1));
  doc["gw"] = serialized(String(GroundWeight, 1));
  doc["f1"] = serialized(String(FlowMl(1), 1));
  doc["f2"] = serialized(String(FlowMl(2), 1));
  if (CurrentTemperature != DEVICE_DISCONNECTED_C) {
    doc["t"] = serialized(String(CurrentTemperature, 1));
  }
  int act = 0;
  if (digitalRead(MOTOR_PWM_PIN)) act |= 1;
  if (digitalRead(PUMP_1_PIN)) act |= 2;
  if (digitalRead(PUMP_2_PIN)) act |= 4;
  if (digitalRead(SOLENOID_PIN)) act |= 8;
  if (digitalRead(HEATER_PIN)) act |= 16;
  doc["act"] = act;
  doc["el"] = CurrentTest == NONE ? 0 : (millis() - TestStartTime) / 1000;

  String json;
  serializeJson(doc, json);

  pBleStatusChar->setValue(json.c_str());
  pBleStatusChar->notify();
}

//======================================================================================
// ACTUATORS
//======================================================================================
void AllOutputsOff() {
  digitalWrite(MOTOR_PWM_PIN, LOW);
  digitalWrite(PUMP_1_PIN, LOW);
  digitalWrite(PUMP_2_PIN, LOW);
  digitalWrite(SOLENOID_PIN, LOW);
  digitalWrite(HEATER_PIN, LOW);
}

void StopTest(const String &message) {
  AllOutputsOff();
  if (CurrentTest != NONE) {
    Serial.print("[TEST] ");
    Serial.print(TestName());
    Serial.print(" stopped: ");
    Serial.println(message);
  }
  CurrentTest = NONE;
  StatusMessage = message;
  BleStatusUpdatePending = true;
}

//======================================================================================
// SENSOR SETUP / READING
//======================================================================================
// Blocking - only call while nothing is running.
void TareScale() {
  Serial.println("[SCALE] Taring - keep the scale empty...");
  unsigned long start = millis();
  while ((!LoadCellBeans_1.is_ready() || !LoadCellBeans_2.is_ready()) &&
         (millis() - start < 5000)) {
    delay(50);
  }

  if (!LoadCellBeans_1.is_ready() || !LoadCellBeans_2.is_ready()) {
    Serial.println("[SCALE] One or both HX711s not ready - tare skipped.");
    StatusMessage = "Scale not ready";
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
  StatusMessage = "Scale zeroed";
}

// Runs once the app has connected - the app finds the machine first, then
// the other components start.
void StartSensors() {
  Serial.println("[BOOT] App connected - starting sensors...");

  pinMode(FLOW_SENSOR_PIN_1, INPUT_PULLUP);
  pinMode(FLOW_SENSOR_PIN_2, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(FLOW_SENSOR_PIN_1), FlowSensor1ISR, RISING);
  attachInterrupt(digitalPinToInterrupt(FLOW_SENSOR_PIN_2), FlowSensor2ISR, RISING);

  TempSensor.begin();
  TempSensor.setWaitForConversion(false); // don't block loop() ~750 ms per read
  TempSensor.requestTemperatures();
  // TEMPORARY diagnostic - 0 means nothing answered on the OneWire bus
  // (wiring or the 4.7k pull-up resistor).
  Serial.println("[TEMP] Sensors found on GPIO " + String(TEMP_SENSOR_PIN) + ": " +
                 String(TempSensor.getDeviceCount()));

  LoadCellBeans_1.begin(DOUT_1, CLK_1);
  LoadCellBeans_2.begin(DOUT_2, CLK_2);
  delay(2000); // let the load cells settle before taring
  TareScale();

  SensorsStarted = true;
  StatusMessage = "Ready";
  BleStatusUpdatePending = true;
  Serial.println("[BOOT] Ready");
}

void UpdateSensors() {
  // Scale - non-blocking, only reads when both HX711s have a sample ready.
  if (millis() - LastWeightRead >= 100 &&
      LoadCellBeans_1.is_ready() && LoadCellBeans_2.is_ready()) {
    LastWeightRead = millis();
    float raw = (LoadCellBeans_1.read() - Offset_1) * CalibrationFactor_1 +
                (LoadCellBeans_2.read() - Offset_2) * CalibrationFactor_2;
    CurrentWeight = 0.5 * CurrentWeight + 0.5 * raw;
  }

  // Temperature - collect the last conversion, start the next one.
  if (millis() - LastTempRead >= 1000) {
    LastTempRead = millis();
    CurrentTemperature = TempSensor.getTempCByIndex(0);
    TempSensor.requestTemperatures();

    // TEMPORARY diagnostic - live reading every 2 s while no test runs.
    static unsigned long lastTempPrint = 0;
    if (CurrentTest == NONE && millis() - lastTempPrint >= 2000) {
      lastTempPrint = millis();
      if (CurrentTemperature == DEVICE_DISCONNECTED_C) {
        Serial.println("[TEMP] No sensor reading (disconnected)");
      } else {
        Serial.println("[TEMP] " + String(CurrentTemperature, 1) + " C");
      }
    }
  }
}

//======================================================================================
// TESTS
//======================================================================================
void BeginTest(TestMode mode, const String &message) {
  StopTest("Switching test");
  CurrentTest = mode;
  TestStartTime = millis();
  StatusMessage = message;
  BleStatusUpdatePending = true;
  Serial.print("[TEST] Starting ");
  Serial.print(TestName());
  Serial.print(" - ");
  Serial.println(message);
}

void StartMotor() {
  digitalWrite(MOTOR_DIR_PIN, LOW);
  MotorDirHigh = false;
  LastDirectionSwitch = millis();
  digitalWrite(MOTOR_PWM_PIN, HIGH);
}

void HandleCommand(const String &value) {
  if (value == "STOP_TEST" || value == "EMERGENCY_STOP" || value == "RESET" ||
      value == "STOP_GRIND") {
    StopTest("Stopped");
    return;
  }

  if (value == "TARE") {
    if (CurrentTest != NONE) {
      StatusMessage = "Stop the test before taring";
    } else if (!SensorsStarted) {
      StatusMessage = "Sensors not started yet";
    } else {
      TareScale();
    }
    BleStatusUpdatePending = true;
    return;
  }

  if (!value.startsWith("{")) {
    Serial.println("[CMD] Unknown command - ignored");
    return;
  }

  StaticJsonDocument<192> doc;
  if (deserializeJson(doc, value) != DeserializationError::Ok) {
    Serial.println("[CMD] Bad JSON - ignored");
    return;
  }
  String cmd = doc["cmd"] | "";

  if (!SensorsStarted) {
    StatusMessage = "Sensors not started yet";
    BleStatusUpdatePending = true;
    return;
  }

  if (cmd == "TEST_GRINDER") {
    unsigned long seconds = doc["seconds"] | 10;
    TestDurationMs = min(seconds * 1000UL, GRINDER_MAX_MS);
    GroundWeight = 0.0;
    BeginTest(GRINDER, "Grinder running");
    StartMotor();
  } else if (cmd == "TEST_GRIND_WEIGHT") {
    TestTargetGrams = doc["grams"] | 20.0f;
    if (TestTargetGrams > MAX_BEAN_WEIGHT_G) TestTargetGrams = MAX_BEAN_WEIGHT_G;
    InitialWeight = CurrentWeight;
    GroundWeight = 0.0;
    BeginTest(GRIND_WEIGHT, "Grinding to " + String(TestTargetGrams, 0) + " g");
    StartMotor();
  } else if (cmd == "TEST_PUMP") {
    TestPump = (doc["pump"] | 1) == 2 ? 2 : 1;
    TestTargetMl = doc["ml"] | 0.0f;
    unsigned long seconds = doc["seconds"] | 0;
    TestDurationMs = seconds > 0 ? min(seconds * 1000UL, PUMP_MAX_MS) : PUMP_MAX_MS;
    ResetFlowPulses();
    BeginTest(PUMP, TestTargetMl > 0
                        ? "Pumping " + String(TestTargetMl, 0) + " mL"
                        : "Pumping " + String(TestDurationMs / 1000) + " s");
    if (TestPump == 2) {
      digitalWrite(SOLENOID_PIN, HIGH);
      digitalWrite(PUMP_2_PIN, HIGH);
    } else {
      digitalWrite(PUMP_1_PIN, HIGH);
    }
  } else if (cmd == "TEST_SOLENOID") {
    unsigned long seconds = doc["seconds"] | 5;
    TestDurationMs = min(seconds * 1000UL, SOLENOID_MAX_MS);
    BeginTest(SOLENOID, "Solenoid open");
    digitalWrite(SOLENOID_PIN, HIGH);
  } else if (cmd == "TEST_HEATER") {
    if (CurrentTemperature == DEVICE_DISCONNECTED_C) {
      Serial.println("[HEATER] Not started - temp sensor not found");
      StopTest("Temp sensor not found");
      return;
    }
    TestTargetTempC = doc["tempC"] | 40.0f;
    if (TestTargetTempC > HEATER_MAX_TARGET_C) TestTargetTempC = HEATER_MAX_TARGET_C;
    BeginTest(HEATER, "Heating to " + String(TestTargetTempC, 0) + " C");
    digitalWrite(HEATER_PIN, HIGH);
  } else {
    Serial.println("[CMD] Unknown cmd - ignored");
  }
}

void RunTest() {
  unsigned long elapsed = millis() - TestStartTime;

  switch (CurrentTest) {
    case NONE:
      return;

    case GRINDER:
    case GRIND_WEIGHT:
      if (CurrentTest == GRIND_WEIGHT) {
        GroundWeight = CurrentWeight - InitialWeight;
        if (GroundWeight >= TestTargetGrams) {
          StopTest("Target reached: " + String(GroundWeight, 1) + " g");
          return;
        }
        if (GroundWeight > MAX_BEAN_WEIGHT_G) {
          StopTest("Over max bean weight");
          return;
        }
        if (elapsed > GRINDER_MAX_MS) {
          StopTest("Timeout - target not reached");
          return;
        }
      } else if (elapsed > TestDurationMs) {
        StopTest("Grinder done");
        return;
      }
      if (millis() - LastDirectionSwitch > DIRECTION_SWITCH_MS) {
        MotorDirHigh = !MotorDirHigh;
        digitalWrite(MOTOR_DIR_PIN, MotorDirHigh ? HIGH : LOW);
        LastDirectionSwitch = millis();
        Serial.println(MotorDirHigh ? "[GRIND] Direction HIGH" : "[GRIND] Direction LOW");
      }
      return;

    case PUMP: {
      float pumped = FlowMl(TestPump);
      if (TestTargetMl > 0) {
        if (pumped >= TestTargetMl) {
          StopTest("Pumped " + String(pumped, 0) + " mL");
          return;
        }
        if (elapsed > FLOW_START_TIMEOUT_MS && ReadFlowPulses(TestPump) == 0) {
          StopTest("No flow on sensor " + String(TestPump));
          return;
        }
      }
      if (elapsed > TestDurationMs) {
        StopTest(TestTargetMl > 0 ? "Timeout at " + String(pumped, 0) + " mL"
                                  : "Done, " + String(pumped, 0) + " mL");
        return;
      }
      return;
    }

    case SOLENOID:
      if (elapsed > TestDurationMs) {
        StopTest("Solenoid closed");
      }
      return;

    case HEATER:
      if (CurrentTemperature == DEVICE_DISCONNECTED_C) {
        StopTest("Temp sensor lost - heater OFF");
        return;
      }
      if (CurrentTemperature > HEATER_CUTOFF_C) {
        StopTest("Overheat - heater OFF");
        return;
      }
      if (CurrentTemperature >= TestTargetTempC) {
        StopTest("Reached " + String(CurrentTemperature, 1) + " C");
        return;
      }
      if (elapsed > HEATER_MAX_MS) {
        StopTest("Heater timeout");
        return;
      }
      static unsigned long lastHeaterPrint = 0;
      if (millis() - lastHeaterPrint >= 1000) {
        lastHeaterPrint = millis();
        Serial.println("[HEATER] ON | " + String(CurrentTemperature, 1) + " C / target " +
                       String(TestTargetTempC, 0) + " C | " + String(elapsed / 1000) + " s");
      }
      return;
  }
}

//======================================================================================
// IMPLEMENTATION LOGIC
//======================================================================================
void setup() {
  // TEMPORARY - the PCB browns out and resets when BLE starts (power
  // supply can't handle the radio's startup current spike). Disabling the
  // detector lets it boot for bench testing; fix the power supply and
  // remove this before the real build.

  Serial.begin(115200);

  // Every actuator OFF before anything else.
  pinMode(MOTOR_PWM_PIN, OUTPUT);
  pinMode(MOTOR_DIR_PIN, OUTPUT);
  pinMode(PUMP_1_PIN, OUTPUT);
  pinMode(PUMP_2_PIN, OUTPUT);
  pinMode(SOLENOID_PIN, OUTPUT);
  pinMode(HEATER_PIN, OUTPUT);
  AllOutputsOff();
  digitalWrite(MOTOR_DIR_PIN, LOW);

  // BLE only at boot - the sensors start once the app has connected.
  Serial.println("[BOOT] Starting BLE...");
  BleSetup();
  Serial.println("[BOOT] Waiting for the app to connect...");
}

void loop() {
  if (BleAdvertisingRestartPending) {
    BLEDevice::startAdvertising();
    BleAdvertisingRestartPending = false;
  }

  if (Serial.available()) {
    char input = Serial.read();
    if (input == 'x' || input == 'X') StopTest("Stopped from Serial");
  }

  if (!SensorsStarted && pBleServer->getConnectedCount() > 0) {
    StartSensors();
  }

  if (CommandPending) {
    String command = String(PendingCommand);
    CommandPending = false;
    HandleCommand(command);
  }

  if (SensorsStarted) {
    UpdateSensors();
    RunTest();
  }

  static unsigned long lastNotify = 0;
  if (pBleServer->getConnectedCount() > 0 &&
      (BleStatusUpdatePending || millis() - lastNotify > 500)) {
    BleStatusUpdatePending = false;
    BleSendStatusUpdate();
    lastNotify = millis();
  }
}
