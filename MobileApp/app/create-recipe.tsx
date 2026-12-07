import AsyncStorage from "@react-native-async-storage/async-storage";
import Slider from "@react-native-community/slider";
import { useRouter } from "expo-router";
import { MotiView } from "moti";
import { useEffect, useState } from "react";
import { Alert, StyleSheet, Text, View } from "react-native";
import { useTheme } from "../context/ThemeContext";

import { getUserProfiles, savePourProfile } from "../src/backend/api/database";
import { getSessionUser } from "../src/backend/auth/session";
import { GradientButton } from "../src/components/auth/AuthControls";
import HeartCupIcon from "../src/components/HeartCupIcon";
import ScreenShell from "../src/components/ScreenShell";
import {
  Glass,
  Motion,
  Pop,
  Radii,
  SoftShadow,
} from "../src/constants/DesignSystem";
import { formatTempC } from "../src/utils/temperature";

// Taste slider range. The bean-weight mapping below is built for 1-15.
const TASTE_MIN = 1;
const TASTE_MAX = 15;
const TASTE_DEFAULT = 8;

// Friendly word for where the slider sits (1-15)
const describe = (v: number) => (v <= 5 ? "Mild" : v <= 10 ? "Balanced" : "Bold");

// Taste screen - the start of every "Brew My Perfect Cup".
//  - No cup yet:          the slider creates My Perfect Cup.
//  - Slider left alone:   brews the learned cup as-is (the Q&A keeps refining it).
//  - Slider moved:        starts a new cup from the slider (replaces the learned one).
export default function CreateRecipeScreen() {
  const router = useRouter();
  const { colors, theme } = useTheme();
  const isDark = theme === "dark";
  const glass = isDark ? Glass.dark : Glass.light;
  const pop = isDark ? Pop.dark : Pop.light;

  const [sliderValue, setSliderValue] = useState(TASTE_DEFAULT);
  const [savedTaste, setSavedTaste] = useState(TASTE_DEFAULT);
  const [currentCup, setCurrentCup] = useState<any | null>(null);
  const [isLoading, setIsLoading] = useState(true);
  const [isSaving, setIsSaving] = useState(false);

  const trackBgColor = isDark ? "rgba(255,255,255,0.15)" : "rgba(148,102,86,0.2)";

  // Load the user's current My Perfect Cup and the taste they last picked
  useEffect(() => {
    const load = async () => {
      try {
        const user = await getSessionUser();
        if (user?.sub) {
          const profiles = await getUserProfiles(user.sub);
          const cup = profiles.find(
            (p: any) => p.profileId === `${user.sub}_ai-optimized`,
          );
          setCurrentCup(cup || null);

          if (cup) {
            const prefStr = await AsyncStorage.getItem("user_coffee_pref");
            const pref = prefStr ? parseInt(prefStr, 10) : NaN;
            const taste = isNaN(pref)
              ? TASTE_DEFAULT
              : Math.max(TASTE_MIN, Math.min(TASTE_MAX, pref));
            setSavedTaste(taste);
            setSliderValue(taste);
          }
        }
      } catch (error) {
        console.error("Failed to load current cup:", error);
      } finally {
        setIsLoading(false);
      }
    };
    load();
  }, []);

  const sliderMoved = !!currentCup && sliderValue !== savedTaste;

  const buttonLabel = isSaving
    ? "Saving..."
    : !currentCup
      ? "Create My Cup"
      : sliderMoved
        ? `Start New Cup at Taste ${sliderValue}`
        : "Brew My Cup";

  // Brew the learned cup exactly as it is saved - learning flow (ends with the Q&A)
  const brewCurrentCup = () => {
    router.replace({
      pathname: "/coffee-details",
      params: {
        name: "My Perfect Cup",
        strength: "Custom",
        isCustom: "true",
        recipeId: currentCup.profileId,
        mode: "learn",
      },
    });
  };

  const handleContinue = () => {
    if (currentCup && !sliderMoved) {
      brewCurrentCup();
      return;
    }
    if (currentCup && sliderMoved) {
      Alert.alert(
        "Start a new cup?",
        `This replaces your current cup's learned settings with a fresh start at taste ${sliderValue}.`,
        [
          { text: "Cancel", style: "cancel" },
          { text: "Start New Cup", onPress: handleSave },
        ],
      );
      return;
    }
    handleSave();
  };

  const handleSave = async () => {
    setIsSaving(true);
    try {
      const user = await getSessionUser();
      const realUserId = user?.sub || "unknown-user";

      // 1. Temperature Mapping: 191°F to 205°F
      const calculatedTemp = Math.round(190 + sliderValue);

      // 2. Grind Size Mapping: 29 (Coarse) to 15 (Fine)
      const calculatedGrind = Math.round(30 - sliderValue);

      // 3. NEW Bean Weight Mapping: 12g to 28g (Linear mapping for 1-15 scale)
      // Formula: 12 + (sliderValue - 1) * (total_range / steps)
      const calculatedWeight = Math.round(12 + (sliderValue - 1) * (16 / 14));

      // Save the profile and keep the returned object for its ID
      const savedProfile = await savePourProfile({
        userId: realUserId,
        name: "My Perfect Cup",
        targetTemp: calculatedTemp,
        grindSize: calculatedGrind,
        coffeeWeight: calculatedWeight,
        waterVolume: 250,
        bloomTime: 30,
        dispenseRate: 3.5,
        isDefault: false,
        profileId: `ai-optimized`, // savePourProfile prefixes this with the userId
      });

      await AsyncStorage.setItem("user_coffee_pref", sliderValue.toString());

      // Go to the details screen before brewing
      router.replace({
        pathname: "/coffee-details",
        params: {
          name: "My Perfect Cup",
          strength: "Custom",
          isCustom: "true",
          recipeId: savedProfile.profileId, // ID returned by savePourProfile
          mode: "learn", // first cup of the learning flow - ends with the Q&A
        },
      });
    } catch (error) {
      console.error("Failed to save baseline to cloud:", error);
      Alert.alert("Error", "Could not save your profile to the cloud.");
    } finally {
      setIsSaving(false);
    }
  };

  return (
    <ScreenShell
      title="Your Taste"
      onBack={() => router.back()}
      backDisabled={isSaving}
      contentStyle={styles.content}
    >
      <MotiView
        from={{ opacity: 0, scale: 0.6, translateY: 20 }}
        animate={{ opacity: 1, scale: 1, translateY: 0 }}
        transition={Motion.spring}
        style={styles.iconContainer}
      >
        <MotiView
          from={{ translateY: 0, rotate: "-3deg" }}
          animate={{ translateY: -6, rotate: "3deg" }}
          transition={{
            type: "timing",
            duration: 2600,
            loop: true,
            repeatReverse: true,
          }}
        >
          <HeartCupIcon width={130} />
        </MotiView>
      </MotiView>

      <MotiView
        from={{ opacity: 0, translateY: 20 }}
        animate={{ opacity: 1, translateY: 0 }}
        transition={{ ...Motion.spring, delay: 150 }}
        style={[
          styles.card,
          {
            backgroundColor: glass.surface,
            borderColor: glass.border,
            ...SoftShadow,
          },
        ]}
      >
        <Text style={[styles.label, { color: colors.text }]}>
          {currentCup ? "Your taste" : "Set your baseline strength preference"}
        </Text>

        <Text style={[styles.sliderValueText, { color: pop }]}>
          {sliderValue}
        </Text>
        <Text style={[styles.descriptor, { color: colors.subtext }]}>
          {describe(sliderValue)}
        </Text>

        <Slider
          style={{ width: "100%", height: 40 }}
          minimumValue={TASTE_MIN}
          maximumValue={TASTE_MAX}
          step={1}
          value={sliderValue}
          onValueChange={setSliderValue}
          minimumTrackTintColor={pop}
          maximumTrackTintColor={trackBgColor}
          thumbTintColor={pop}
        />

        <View style={styles.sliderLabelsRow}>
          <Text style={[styles.sliderSubLabel, { color: colors.subtext }]}>
            Weak
          </Text>
          <Text style={[styles.sliderSubLabel, { color: colors.subtext }]}>
            Strong
          </Text>
        </View>

        {currentCup && (
          <Text style={[styles.currentCupText, { color: colors.subtext }]}>
            Your cup now: {formatTempC(currentCup.targetTemp)} · Grind{" "}
            {currentCup.grindSize} · {currentCup.coffeeWeight}g
          </Text>
        )}
      </MotiView>

      <View style={{ flex: 1 }} />

      <Text style={[styles.infoText, { color: colors.subtext }]}>
        {!currentCup
          ? "We will use this to brew your first cup. After you rate it, the machine will learn and automatically adjust for next time!"
          : sliderMoved
            ? "Moving the slider starts a new cup from this taste. Rate it after brewing to refine it again."
            : "Brews your learned cup. Rate it after brewing and it keeps getting closer to perfect."}
      </Text>

      <GradientButton
        label={buttonLabel}
        onPress={handleContinue}
        loading={isSaving || isLoading}
      />
    </ScreenShell>
  );
}

const styles = StyleSheet.create({
  content: { paddingHorizontal: 24, paddingBottom: 24, paddingTop: 6 },
  iconContainer: { alignItems: "center", marginBottom: 18 },
  card: {
    borderRadius: Radii.xl,
    borderWidth: 1,
    padding: 22,
  },
  label: {
    fontSize: 18,
    fontWeight: "700",
    marginBottom: 6,
    textAlign: "center",
  },
  sliderValueText: {
    fontSize: 56,
    fontWeight: "800",
    textAlign: "center",
  },
  descriptor: {
    fontSize: 15,
    fontWeight: "600",
    textAlign: "center",
    marginBottom: 8,
  },
  sliderLabelsRow: {
    flexDirection: "row",
    justifyContent: "space-between",
    paddingHorizontal: 10,
  },
  sliderSubLabel: { fontSize: 14, fontWeight: "600" },
  currentCupText: {
    fontSize: 14,
    fontWeight: "600",
    textAlign: "center",
    marginTop: 14,
  },
  infoText: {
    textAlign: "center",
    fontSize: 14,
    marginBottom: 18,
    paddingHorizontal: 10,
    lineHeight: 20,
  },
});
