// TESTING ONLY: drives the hardware test firmware (PO1_FALL2026/src/Main.cpp)
// so each part of the machine can be bench-tested on its own from the app,
// without reflashing a different main for every test. Reached from
// Settings -> Hardware Testing. Remove (with its Settings row) before release.

import { useRouter } from "expo-router";
import { ArrowLeft } from "lucide-react-native";
import { type ReactNode, useEffect, useState } from "react";
import {
  Alert,
  ScrollView,
  StyleSheet,
  Text,
  TextInput,
  TouchableOpacity,
  View,
} from "react-native";
import { SafeAreaView } from "react-native-safe-area-context";
import { useTheme } from "../context/ThemeContext";
import {
  getMachineStatus,
  sendMachineCommand,
} from "../src/backend/api/machine";

// Bits in the firmware's "act" field - which outputs are ON right now.
const OUTPUTS = [
  { bit: 1, label: "Motor" },
  { bit: 2, label: "Pump 1" },
  { bit: 4, label: "Pump 2" },
  { bit: 8, label: "Solenoid" },
  { bit: 16, label: "Heater" },
];

export default function HardwareTestScreen() {
  const router = useRouter();
  const { colors } = useTheme();

  const [status, setStatus] = useState<any>(null);
  const [log, setLog] = useState<string[]>([]);

  const [grinderSeconds, setGrinderSeconds] = useState("10");
  const [grindGrams, setGrindGrams] = useState("20");
  const [pump1Ml, setPump1Ml] = useState("100");
  const [pump2Ml, setPump2Ml] = useState("100");
  const [pumpSeconds, setPumpSeconds] = useState("5");
  const [solenoidSeconds, setSolenoidSeconds] = useState("5");
  const [heaterTempC, setHeaterTempC] = useState("40");

  const addLog = (msg: string) => {
    const line = `[${new Date().toLocaleTimeString()}] ${msg}`;
    setLog((prev) => [line, ...prev].slice(0, 30));
  };

  // Polling also (re)connects over BLE - getMachineStatus scans if needed.
  useEffect(() => {
    let isPolling = false;
    const interval = setInterval(async () => {
      if (isPolling) return;
      isPolling = true;
      setStatus(await getMachineStatus());
      isPolling = false;
    }, 1000);
    return () => clearInterval(interval);
  }, []);

  const send = async (command: string | object) => {
    const payload =
      typeof command === "string" ? command : JSON.stringify(command);
    const result = await sendMachineCommand(payload);
    addLog(result.success ? `Sent ${payload}` : `FAILED to send ${payload}`);
  };

  const num = (value: string, fallback: number) => {
    const n = parseFloat(value);
    return Number.isFinite(n) && n > 0 ? n : fallback;
  };

  const confirmHeater = () => {
    Alert.alert(
      "Heater Test",
      "Make sure the boiler has water in it before heating. The heater turns off at the target temperature, at 100 °C, or after 10 minutes.",
      [
        { text: "Cancel", style: "cancel" },
        {
          text: "Start Heating",
          onPress: () =>
            send({ cmd: "TEST_HEATER", tempC: num(heaterTempC, 40) }),
        },
      ],
    );
  };

  const connected = status !== null;
  const ready = connected && status.ready;
  const machineError = connected && status.status === "ERROR";

  const confirmMachineFixed = () => {
    Alert.alert(
      "Machine Fixed?",
      "This clears the machine error so you can brew again. Only tap it once the problem is fixed.",
      [
        { text: "Cancel", style: "cancel" },
        { text: "Machine Fixed", onPress: () => send("CLEAR_ERROR") },
      ],
    );
  };
  const activeOutputs = connected
    ? OUTPUTS.filter((o) => (status.act ?? 0) & o.bit).map((o) => o.label)
    : [];

  const reading = (label: string, value: any, unit: string) => (
    <View style={styles.reading}>
      <Text style={[styles.readingLabel, { color: colors.subtext }]}>
        {label}
      </Text>
      <Text style={[styles.readingValue, { color: colors.text }]}>
        {value != null ? `${value} ${unit}` : "--"}
      </Text>
    </View>
  );

  const input = (value: string, onChange: (v: string) => void, unit: string) => (
    <View style={styles.inputRow}>
      <TextInput
        value={value}
        onChangeText={onChange}
        keyboardType="numeric"
        style={[
          styles.input,
          {
            backgroundColor: colors.inputBackground,
            borderColor: colors.inputBorder,
            color: colors.inputText,
          },
        ]}
      />
      <Text style={[styles.unit, { color: colors.subtext }]}>{unit}</Text>
    </View>
  );

  const button = (label: string, onPress: () => void) => (
    <TouchableOpacity
      style={[
        styles.testBtn,
        { backgroundColor: colors.primaryButton, opacity: ready ? 1 : 0.4 },
      ]}
      disabled={!ready}
      onPress={onPress}
    >
      <Text style={[styles.testBtnText, { color: colors.primaryButtonText }]}>
        {label}
      </Text>
    </TouchableOpacity>
  );

  const section = (title: string, hint: string, children: ReactNode) => (
    <View style={[styles.card, { backgroundColor: colors.card }]}>
      <Text style={[styles.cardTitle, { color: colors.text }]}>{title}</Text>
      <Text style={[styles.cardHint, { color: colors.subtext }]}>{hint}</Text>
      {children}
    </View>
  );

  return (
    <View style={[styles.container, { backgroundColor: colors.background }]}>
      <SafeAreaView edges={["top"]} style={{ flex: 1 }}>
        <View style={styles.header}>
          <TouchableOpacity onPress={() => router.back()}>
            <ArrowLeft size={24} color={colors.text} />
          </TouchableOpacity>
          <Text style={[styles.headerTitle, { color: colors.text }]}>
            Hardware Testing
          </Text>
          <View style={{ width: 24 }} />
        </View>

        <ScrollView contentContainerStyle={styles.content}>
          {/* Live status */}
          <View style={[styles.card, { backgroundColor: colors.card }]}>
            <Text style={[styles.cardTitle, { color: colors.text }]}>
              {!connected
                ? "Searching for machine..."
                : !ready
                  ? "Connected - starting sensors..."
                  : status.test
                    ? `Running: ${status.test} (${status.el ?? 0}s)`
                    : machineError
                      ? "Machine error - tests still work"
                      : "Ready - nothing running"}
            </Text>
            {connected && status.msg ? (
              <Text style={[styles.cardHint, { color: colors.subtext }]}>
                {status.msg}
              </Text>
            ) : null}
            <View style={styles.readings}>
              {reading("Scale", connected ? status.w : null, "g")}
              {reading("Ground", connected ? status.gw : null, "g")}
              {reading("Flow 1", connected ? status.f1 : null, "mL")}
              {reading("Flow 2", connected ? status.f2 : null, "mL")}
              {reading("Water temp", connected ? status.t : null, "°C")}
            </View>
            <Text style={[styles.cardHint, { color: colors.subtext }]}>
              ON:{" "}
              {activeOutputs.length > 0 ? activeOutputs.join(", ") : "nothing"}
            </Text>
          </View>

          {machineError && (
            <View style={styles.errorCard}>
              <Text style={styles.errorTitle}>Machine Error</Text>
              <Text style={styles.errorText}>
                The last brew stopped with an error. The tests below still work, so you
                can check each part. When it's fixed, tap Machine Fixed to clear the
                error and brew again.
              </Text>
              <TouchableOpacity
                style={styles.fixedBtn}
                onPress={confirmMachineFixed}
              >
                <Text style={styles.fixedBtnText}>MACHINE FIXED</Text>
              </TouchableOpacity>
            </View>
          )}

          <TouchableOpacity
            style={styles.stopBtn}
            onPress={() => send("STOP_TEST")}
          >
            <Text style={styles.stopBtnText}>STOP EVERYTHING</Text>
          </TouchableOpacity>

          {section(
            "Grinder Only",
            "Runs the motor, flipping direction every 10 s. Max 60 s.",
            <>
              {input(grinderSeconds, setGrinderSeconds, "seconds")}
              {button("Run Grinder", () =>
                send({ cmd: "TEST_GRINDER", seconds: num(grinderSeconds, 10) }),
              )}
            </>,
          )}

          {section(
            "Scale Only",
            "Live weight shows above. Empty the scale before zeroing.",
            button("Zero (Tare) Scale", () => send("TARE")),
          )}

          {section(
            "Grinder + Scale",
            "Grinds until the scale goes up by this many grams. Max 75 g / 60 s.",
            <>
              {input(grindGrams, setGrindGrams, "grams")}
              {button("Grind to Weight", () =>
                send({ cmd: "TEST_GRIND_WEIGHT", grams: num(grindGrams, 20) }),
              )}
            </>,
          )}

          {section(
            "Pump 1 (boiler fill)",
            "By volume stops at the target on Flow 1, or if no flow after 5 s.",
            <>
              {input(pump1Ml, setPump1Ml, "mL")}
              {button("Pump 1 by Volume", () =>
                send({ cmd: "TEST_PUMP", pump: 1, ml: num(pump1Ml, 100) }),
              )}
              {button(`Pump 1 for ${num(pumpSeconds, 5)} s`, () =>
                send({ cmd: "TEST_PUMP", pump: 1, seconds: num(pumpSeconds, 5) }),
              )}
            </>,
          )}

          {section(
            "Pump 2 (dispense)",
            "Opens the solenoid while it runs. By volume uses Flow 2.",
            <>
              {input(pump2Ml, setPump2Ml, "mL")}
              {button("Pump 2 by Volume", () =>
                send({ cmd: "TEST_PUMP", pump: 2, ml: num(pump2Ml, 100) }),
              )}
              {button(`Pump 2 for ${num(pumpSeconds, 5)} s`, () =>
                send({ cmd: "TEST_PUMP", pump: 2, seconds: num(pumpSeconds, 5) }),
              )}
            </>,
          )}

          {section(
            "Timed Pump Runs",
            "How long the timed pump buttons run (ignores the flow sensors). Max 60 s.",
            input(pumpSeconds, setPumpSeconds, "seconds"),
          )}

          {section(
            "Solenoid",
            "Opens the valve, then closes it. Max 30 s.",
            <>
              {input(solenoidSeconds, setSolenoidSeconds, "seconds")}
              {button("Open Solenoid", () =>
                send({
                  cmd: "TEST_SOLENOID",
                  seconds: num(solenoidSeconds, 5),
                }),
              )}
            </>,
          )}

          {section(
            "Heater",
            "Heats until the water temp reaches the target. Max 95 °C.",
            <>
              {input(heaterTempC, setHeaterTempC, "°C")}
              {button("Start Heater", confirmHeater)}
            </>,
          )}

          <View style={styles.log}>
            {log.length === 0 ? (
              <Text style={styles.logLine}>Commands you send show here.</Text>
            ) : (
              log.map((line, i) => (
                <Text key={i} style={styles.logLine}>
                  {line}
                </Text>
              ))
            )}
          </View>
        </ScrollView>
      </SafeAreaView>
    </View>
  );
}

const styles = StyleSheet.create({
  container: { flex: 1 },
  header: {
    flexDirection: "row",
    justifyContent: "space-between",
    alignItems: "center",
    paddingHorizontal: 24,
    paddingVertical: 16,
  },
  headerTitle: { fontSize: 20, fontWeight: "700" },
  content: { padding: 24, paddingTop: 8, gap: 16 },
  card: { borderRadius: 16, padding: 16, gap: 10 },
  cardTitle: { fontSize: 16, fontWeight: "700" },
  cardHint: { fontSize: 13 },
  readings: { flexDirection: "row", flexWrap: "wrap", gap: 12 },
  reading: { minWidth: 90 },
  readingLabel: { fontSize: 12 },
  readingValue: { fontSize: 18, fontWeight: "700" },
  inputRow: { flexDirection: "row", alignItems: "center", gap: 10 },
  input: {
    flex: 1,
    borderWidth: 1,
    borderRadius: 10,
    paddingHorizontal: 12,
    paddingVertical: 8,
    fontSize: 16,
  },
  unit: { width: 60, fontSize: 14 },
  testBtn: { paddingVertical: 12, borderRadius: 12, alignItems: "center" },
  testBtnText: { fontWeight: "700", fontSize: 15 },
  stopBtn: {
    backgroundColor: "#FF3B30",
    paddingVertical: 16,
    borderRadius: 16,
    alignItems: "center",
  },
  stopBtnText: { color: "#fff", fontWeight: "800", fontSize: 16 },
  errorCard: {
    borderRadius: 16,
    padding: 16,
    gap: 10,
    borderWidth: 2,
    borderColor: "#FF3B30",
    backgroundColor: "rgba(255,59,48,0.08)",
  },
  errorTitle: { color: "#FF3B30", fontSize: 16, fontWeight: "800" },
  errorText: { color: "#FF3B30", fontSize: 13 },
  fixedBtn: {
    backgroundColor: "#34C759",
    paddingVertical: 14,
    borderRadius: 14,
    alignItems: "center",
  },
  fixedBtnText: { color: "#fff", fontWeight: "800", fontSize: 16 },
  log: {
    backgroundColor: "#1e1e1e",
    borderRadius: 12,
    padding: 12,
    gap: 4,
  },
  logLine: { color: "#6f6", fontSize: 11, fontFamily: "monospace" },
});
