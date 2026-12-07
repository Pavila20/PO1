import { useRouter } from "expo-router";
import { ArrowLeft } from "lucide-react-native";
import { useEffect, useState } from "react";
import {
  Alert,
  ScrollView,
  StyleSheet,
  Switch,
  Text,
  TouchableOpacity,
  View,
} from "react-native";
import { SafeAreaView } from "react-native-safe-area-context";
import { useTheme } from "../../context/ThemeContext";
import {
  getSessionUser,
  signOutLocal,
} from "../../src/backend/auth/session"; // AWS

export default function SettingsTab() {
  const router = useRouter();
  const { colors, mode, setMode } = useTheme();
  const [email, setEmail] = useState("");

  // Show which account is signed in
  useEffect(() => {
    getSessionUser()
      .then((user) => setEmail(user?.email ?? ""))
      .catch(() => {});
  }, []);

  const handleLogout = () => {
    Alert.alert("Log Out", "Are you sure you want to log out?", [
      { text: "Cancel", style: "cancel" },
      {
        text: "Log Out",
        style: "destructive",
        onPress: async () => {
          try {
            await signOutLocal();
            router.replace("/"); // Go back to Welcome screen
          } catch (error: any) {
            Alert.alert("Error", error.message);
          }
        },
      },
    ]);
  };

  return (
    <View style={[styles.container, { backgroundColor: colors.background }]}>
      <SafeAreaView edges={["top"]} style={{ flex: 1 }}>
        <View style={styles.header}>
          <TouchableOpacity onPress={() => router.back()} style={styles.back}>
            <ArrowLeft size={24} color={colors.text} />
          </TouchableOpacity>
          <Text style={[styles.headerTitle, { color: colors.text }]}>
            Settings
          </Text>
        </View>

        <ScrollView contentContainerStyle={styles.content}>
          {/* Appearance */}
          <Text style={[styles.sectionTitle, { color: colors.subtext }]}>
            APPEARANCE
          </Text>
          <View style={[styles.section, { backgroundColor: colors.card }]}>
            <View
              style={[
                styles.row,
                { borderBottomWidth: 1, borderBottomColor: colors.inputBorder },
              ]}
            >
              <Text style={[styles.label, { color: colors.text }]}>
                Dark Mode
              </Text>
              <Switch
                value={mode === "dark"}
                onValueChange={(val) => setMode(val ? "dark" : "light")}
                trackColor={{ false: "#767577", true: colors.tint }}
              />
            </View>
            <View style={styles.row}>
              <Text style={[styles.label, { color: colors.text }]}>
                Use System Theme
              </Text>
              <Switch
                value={mode === "system"}
                onValueChange={(val) => setMode(val ? "system" : "light")}
                trackColor={{ false: "#767577", true: colors.tint }}
              />
            </View>
          </View>

          {/* Account */}
          <Text
            style={[
              styles.sectionTitle,
              { color: colors.subtext, marginTop: 30 },
            ]}
          >
            ACCOUNT
          </Text>
          <View style={[styles.section, { backgroundColor: colors.card }]}>
            <View style={styles.row}>
              <Text style={[styles.label, { color: colors.text }]}>
                Signed in as
              </Text>
              <Text
                style={[styles.value, { color: colors.subtext }]}
                numberOfLines={1}
              >
                {email || "--"}
              </Text>
            </View>
          </View>

          {/* Logout Button */}
          <TouchableOpacity
            style={[styles.logoutButton, { borderColor: colors.inputBorder }]}
            onPress={handleLogout}
          >
            <Text style={styles.logoutText}>Log Out</Text>
          </TouchableOpacity>
        </ScrollView>
      </SafeAreaView>
    </View>
  );
}

const styles = StyleSheet.create({
  container: { flex: 1 },
  header: { paddingHorizontal: 24, paddingVertical: 20 },
  back: { marginBottom: 12 },
  value: { fontSize: 14, flexShrink: 1, marginLeft: 12 },
  headerTitle: { fontSize: 32, fontWeight: "bold", fontFamily: "serif" },
  content: { padding: 24 },
  sectionTitle: {
    fontSize: 13,
    fontWeight: "600",
    marginBottom: 10,
    marginLeft: 10,
  },
  section: { borderRadius: 16, overflow: "hidden" },
  row: {
    flexDirection: "row",
    justifyContent: "space-between",
    alignItems: "center",
    padding: 16,
  },
  label: { fontSize: 16, fontWeight: "500" },
  logoutButton: {
    marginTop: 40,
    padding: 18,
    borderRadius: 16,
    borderWidth: 1,
    alignItems: "center",
    backgroundColor: "transparent",
  },
  logoutText: {
    color: "#FF3B30",
    fontSize: 16,
    fontWeight: "bold",
  },
});
