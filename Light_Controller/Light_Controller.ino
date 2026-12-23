//
// Presence-activated LED strip light controller.
//
// Subscribes to the ItemDetected telemetry topic published by Presence_Publisher and
// drives an LED strip through a MOSFET trigger module using ESP32 LEDC PWM on GPIO 3.
// Connects to WiFi, the telemetry server, and the DeviceServer via ViewerSketch for live
// presence monitoring, OTA firmware updates, logging, and remote commands.
//
// Light logic (AUTO mode):
// - Fades ON (to brightnessPct PWM duty over fadeOnMs) when ItemDetected is true (1).
// - Fades OFF (to 0% duty over fadeOffMs) when ItemDetected is false (0) or when
//   telemetry goes stale for TELEMETRY_STALE_TIMEOUT_S seconds.
//
// Subscribed telemetry topic (via structured metadata filter on site/location/
// group=Presence/quantity=ItemDetected; site defaults to Bragg and location is prompted
// on first boot and saved):
// - <Site>/Presence/<Location>/ItemDetected: Digital OUT pin presence state (0 or 1)
//
// DeviceServer commands:
// - GetState (gs):            Reports light state, brightness, fade times, and mode.
// - GetReadings (gr):         Reports latest ItemDetected telemetry state and light state.
// - On:                       Forces the light ON (manual override).
// - Off:                      Forces the light OFF (manual override).
// - Auto:                     Returns the light to automatic presence control.
// - SetBrightness (sb) <pct>: Sets and persists PWM brightness when ON (1 - 100%).
// - SetFadeOn (sfon) <ms>:    Sets and persists fade-on duration in ms (0 - 60000).
// - SetFadeOff (sfoff) <ms>:  Sets and persists fade-off duration in ms (0 - 60000).
//
// Hardware: Waveshare ESP32-S3-Zero with:
// - MOSFET trigger module wired to GPIO 3 (TRIG/PWM) and shared GND, with the LED strip
//   and its power supply connected to the module's load/DC screw terminals.
//

#include <Arduino.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <sstream>
#include <string>
#include <strings.h>

#include "ArduinoBoard.h"
#include "LibraryVersion.h"
#include "Logger.h"
#include "SerialX.h"
#include "Stopwatch.h"
#include "TelemetryClient.h"
#include "Timer.h"
#include "Util.h"

#include "WiFiSettings.h"

#include "ViewerSketch.h"

const auto VERSION = MakeVersion("1.0");
constexpr auto SKETCH_NAME = "Light_Controller";
constexpr auto PREFERENCES_NAMESPACE = "LightCtrl";

// ----------- PWM / Pins
constexpr uint8_t MOSFET_PIN = 3;
constexpr uint32_t PWM_FREQ_HZ = 5000;
constexpr uint8_t PWM_RESOLUTION_BITS = 10;
constexpr uint32_t PWM_MAX_DUTY = (1UL << PWM_RESOLUTION_BITS) - 1;

// ----------- Telemetry
// Exceeds TelemetryConfig::republishIntervalS (30s) by 3x so unchanged publisher values
// stay fresh while a powered-off publisher still allows the light to turn off safely.
constexpr uint16_t TELEMETRY_STALE_TIMEOUT_S = 90;

// Site for the presence publisher to subscribe to; location is entered as free text.
constexpr std::array<const char*, 1> SITE_OPTIONS = { "Bragg" };

// ----------- Light Defaults & Limits
constexpr uint8_t DEFAULT_BRIGHTNESS_PCT = 100;
constexpr uint8_t MIN_BRIGHTNESS_PCT = 1;
constexpr uint8_t MAX_BRIGHTNESS_PCT = 100;

constexpr uint16_t DEFAULT_FADE_ON_MS = 500;
constexpr uint16_t DEFAULT_FADE_OFF_MS = 500;
constexpr uint16_t MIN_FADE_MS = 0;
constexpr uint16_t MAX_FADE_MS = 60000;

constexpr auto BRIGHTNESS_PREF_KEY = "brightness";
constexpr auto FADE_ON_PREF_KEY = "fadeOnMs";
constexpr auto FADE_OFF_PREF_KEY = "fadeOffMs";

///
/// <summary>
/// Operating mode controlling whether presence telemetry or a manual command owns the light.
/// </summary>
///
enum class LightMode : uint8_t
{
   AUTO,
   MANUAL_ON,
   MANUAL_OFF,
};

SketchConfig SKETCH_CONFIG = {
   .sketchName = SKETCH_NAME,
   .version = VERSION,
   .preferencesNamespace = PREFERENCES_NAMESPACE,
   .cpuFrequencyMhz = 80,
   .enableOTA = true,
};

TelemetryConfig TELEMETRY_CONFIG = {};

///
/// <summary>
/// Commands registered with DeviceServerClient, listed by "Help" after the built-ins.
/// </summary>
///
constexpr uint8_t NUM_LIGHT_COMMANDS = 7;
constexpr std::array<DeviceServerClient::CommandInfo, NUM_LIGHT_COMMANDS> LIGHT_COMMANDS = {{
   { "GetState", "Reports the current light state, brightness, fade times, and mode", { "gs" } },
   { "On", "Turns the light on and holds it on until Off or Auto is issued" },
   { "Off", "Turns the light off and holds it off until On or Auto is issued" },
   { "Auto", "Returns the light to automatic presence-telemetry control" },
   {
      "SetBrightness",
      "Sets and persists the PWM brightness percentage when on (1-100)",
      { "sb" },
      {
         { "percent", "PWM brightness percentage (1-100)", true },
      },
   },
   {
      "SetFadeOn",
      "Sets and persists the fade-on duration in milliseconds (0-60000)",
      { "sfon" },
      {
         { "ms", "Fade-on duration in milliseconds (0-60000)", true },
      },
   },
   {
      "SetFadeOff",
      "Sets and persists the fade-off duration in milliseconds (0-60000)",
      { "sfoff" },
      {
         { "ms", "Fade-off duration in milliseconds (0-60000)", true },
      },
   },
}};

ViewerSketch sketch(SKETCH_CONFIG, TELEMETRY_CONFIG, SITE_OPTIONS);

// Latest received ItemDetected telemetry state.
bool itemDetected = false;
bool telemetryReceived = false;

// Configurable settings persisted in Preferences (NVS).
uint8_t brightnessPct = DEFAULT_BRIGHTNESS_PCT;
uint16_t fadeOnMs = DEFAULT_FADE_ON_MS;
uint16_t fadeOffMs = DEFAULT_FADE_OFF_MS;

// Active PWM fade state (perceptual gamma-2.0 curve in normalized 0.0-1.0 space).
uint32_t currentDuty = 0;
uint32_t fadeTargetDuty = 0;
float fadeStartLevel = 0.0f;
float fadeTargetLevel = 0.0f;
double fadeDurationMs = 0.0;
bool fading = false;
Stopwatch fadeStopwatch(false);

TimerSecs telemetryStaleTimer(TELEMETRY_STALE_TIMEOUT_S);
LightMode lightMode = LightMode::AUTO;
bool lightOn = false;

///
/// <summary>
/// Returns a short display name for the given light operating mode.
/// </summary>
/// <param name="mode">Light operating mode.</param>
/// <returns>"AUTO", "MANUAL_ON", or "MANUAL_OFF".</returns>
///
const char* modeText(LightMode mode)
{
   switch (mode)
   {
      case LightMode::MANUAL_ON:
         return "MANUAL_ON";
      case LightMode::MANUAL_OFF:
         return "MANUAL_OFF";
      case LightMode::AUTO:
      default:
         return "AUTO";
   }
}

///
/// <summary>
/// Computes the LEDC PWM duty cycle corresponding to the configured brightnessPct when on.
/// </summary>
/// <returns>PWM duty cycle (0 - PWM_MAX_DUTY).</returns>
///
uint32_t targetOnDuty()
{
   return (PWM_MAX_DUTY * brightnessPct) / MAX_BRIGHTNESS_PCT;
}

///
/// <summary>
/// Converts a linear PWM duty cycle into a perceptual gamma-2.0 brightness level (0.0 - 1.0).
/// </summary>
/// <param name="duty">PWM duty cycle (0 - PWM_MAX_DUTY).</param>
/// <returns>Normalized perceptual level in [0.0, 1.0].</returns>
///
float dutyToLevel(uint32_t duty)
{
   if (duty == 0)
   {
      return 0.0f;
   }
   if (duty >= PWM_MAX_DUTY)
   {
      return 1.0f;
   }
   return std::sqrt(static_cast<float>(duty) / PWM_MAX_DUTY);
}

///
/// <summary>
/// Converts a perceptual gamma-2.0 brightness level (0.0 - 1.0) into a linear PWM duty cycle.
/// </summary>
/// <param name="level">Normalized perceptual level in [0.0, 1.0].</param>
/// <returns>PWM duty cycle (0 - PWM_MAX_DUTY).</returns>
///
uint32_t levelToDuty(float level)
{
   if (level <= 0.0f)
   {
      return 0;
   }
   if (level >= 1.0f)
   {
      return PWM_MAX_DUTY;
   }
   return static_cast<uint32_t>(std::lround(level * level * PWM_MAX_DUTY));
}

///
/// <summary>
/// Stops any active fade and immediately writes the given PWM duty cycle to the MOSFET pin.
/// </summary>
/// <param name="duty">PWM duty cycle (0 - PWM_MAX_DUTY).</param>
///
void setDutyImmediate(uint32_t duty)
{
   fading = false;
   fadeStopwatch.stop();
   currentDuty = duty;
   fadeTargetDuty = duty;
   ledcWrite(MOSFET_PIN, currentDuty);
}

///
/// <summary>
/// Starts a perceptual fade from the current PWM duty cycle to targetDuty, scaling duration
/// proportionally when reversing mid-fade so transition speed remains consistent.
/// </summary>
/// <param name="targetDuty">Destination PWM duty cycle (0 - PWM_MAX_DUTY).</param>
/// <param name="fullDurationMs">Configured full-scale fade duration in milliseconds (0 = instant).</param>
///
void startFade(uint32_t targetDuty, uint16_t fullDurationMs)
{
   if (targetDuty == currentDuty || fullDurationMs == 0)
   {
      setDutyImmediate(targetDuty);
      return;
   }

   fadeStartLevel = dutyToLevel(currentDuty);
   fadeTargetLevel = dutyToLevel(targetDuty);
   fadeTargetDuty = targetDuty;

   float fullSpan = dutyToLevel(targetOnDuty());
   float deltaLevel = std::fabs(fadeTargetLevel - fadeStartLevel);
   float fraction = (fullSpan > 0.0f) ? std::min(1.0f, deltaLevel / fullSpan) : 1.0f;
   fadeDurationMs = fullDurationMs * fraction;

   if (fadeDurationMs <= 0.0)
   {
      setDutyImmediate(targetDuty);
      return;
   }

   fading = true;
   fadeStopwatch.reset();
   fadeStopwatch.start();
}

///
/// <summary>
/// Advances any active PWM fade based on elapsed time since the fade started.
/// </summary>
///
void updateFade()
{
   if (!fading)
   {
      return;
   }

   double elapsedMs = fadeStopwatch.elapsedMillis();
   if (elapsedMs >= fadeDurationMs)
   {
      setDutyImmediate(fadeTargetDuty);
      return;
   }

   float progress = static_cast<float>(elapsedMs / fadeDurationMs);
   float level = fadeStartLevel + (fadeTargetLevel - fadeStartLevel) * progress;
   uint32_t nextDuty = levelToDuty(level);
   if (nextDuty != currentDuty)
   {
      currentDuty = nextDuty;
      ledcWrite(MOSFET_PIN, currentDuty);
   }
}

///
/// <summary>
/// Starts fading the MOSFET PWM output to turn the LED strip on or off, and logs state
/// transitions via Logger.
/// </summary>
/// <param name="on">True to fade the LED strip on; false to fade it off.</param>
/// <param name="reason">Short description of why the light changed state.</param>
///
void setLight(bool on, const char* reason)
{
   bool changed = (on != lightOn);
   lightOn = on;
   startFade(on ? targetOnDuty() : 0, on ? fadeOnMs : fadeOffMs);

   if (changed)
   {
      Logger.log(
         std::string("Light turned ") + (on ? "ON" : "OFF") + " (" + reason + ")",
         LogSeverity::INFO,
         "Light");
   }
}

///
/// <summary>
/// Loads persisted brightness and fade duration settings from Preferences (NVS), falling back
/// to defaults for any missing or out-of-range values.
/// </summary>
///
void loadSettings()
{
   sketch.arduino.preferences.begin(PREFERENCES_NAMESPACE, true);
   uint8_t savedBrightness = sketch.arduino.preferences.getUChar(BRIGHTNESS_PREF_KEY, DEFAULT_BRIGHTNESS_PCT);
   uint16_t savedFadeOnMs = sketch.arduino.preferences.getUShort(FADE_ON_PREF_KEY, DEFAULT_FADE_ON_MS);
   uint16_t savedFadeOffMs = sketch.arduino.preferences.getUShort(FADE_OFF_PREF_KEY, DEFAULT_FADE_OFF_MS);
   sketch.arduino.preferences.end();

   if (savedBrightness >= MIN_BRIGHTNESS_PCT && savedBrightness <= MAX_BRIGHTNESS_PCT)
   {
      brightnessPct = savedBrightness;
   }
   if (savedFadeOnMs <= MAX_FADE_MS)
   {
      fadeOnMs = savedFadeOnMs;
   }
   if (savedFadeOffMs <= MAX_FADE_MS)
   {
      fadeOffMs = savedFadeOffMs;
   }
}

///
/// <summary>
/// Persists brightnessPct to Preferences (NVS) and immediately updates the PWM output if
/// the light is currently on (or re-targets an in-progress fade-on).
/// </summary>
/// <param name="percent">New PWM brightness percentage (1-100).</param>
///
void saveBrightness(uint8_t percent)
{
   brightnessPct = percent;
   sketch.arduino.preferences.begin(PREFERENCES_NAMESPACE, false);
   sketch.arduino.preferences.putUChar(BRIGHTNESS_PREF_KEY, brightnessPct);
   sketch.arduino.preferences.end();

   if (lightOn)
   {
      if (fading)
      {
         startFade(targetOnDuty(), fadeOnMs);
      }
      else
      {
         setDutyImmediate(targetOnDuty());
      }
   }
}

///
/// <summary>
/// Persists a fade duration setting (in milliseconds) to Preferences (NVS).
/// </summary>
/// <param name="prefKey">Preferences key under PREFERENCES_NAMESPACE.</param>
/// <param name="setting">Pointer to the in-memory fade duration variable to update.</param>
/// <param name="ms">New fade duration in milliseconds.</param>
///
void saveFadeDuration(const char* prefKey, uint16_t* setting, uint16_t ms)
{
   ASSERT(prefKey != nullptr);
   ASSERT(setting != nullptr);

   *setting = ms;
   sketch.arduino.preferences.begin(PREFERENCES_NAMESPACE, false);
   sketch.arduino.preferences.putUShort(prefKey, ms);
   sketch.arduino.preferences.end();
}

///
/// <summary>
/// Parses a single integer command argument within [minVal, maxVal] with no trailing tokens.
/// </summary>
/// <param name="stream">Command argument stream positioned after the verb.</param>
/// <param name="minVal">Minimum allowed value (inclusive).</param>
/// <param name="maxVal">Maximum allowed value (inclusive).</param>
/// <param name="result">Pointer receiving the parsed integer on success.</param>
/// <returns>True if a valid integer in range was parsed with no extra tokens; otherwise false.</returns>
///
bool parseIntArg(std::istringstream* stream, int32_t minVal, int32_t maxVal, int32_t* result)
{
   ASSERT(stream != nullptr);
   ASSERT(result != nullptr);

   int32_t value = 0;
   std::string extra;
   if (!(*stream >> value) || (*stream >> extra) || value < minVal || value > maxVal)
   {
      return false;
   }

   *result = value;
   return true;
}

///
/// <summary>
/// Checks whether at least one ItemDetected sample has arrived within
/// TELEMETRY_STALE_TIMEOUT_S.
/// </summary>
/// <returns>True if presence telemetry is recent; false if never received or stale.</returns>
///
bool isTelemetryFresh()
{
   return telemetryReceived && telemetryStaleTimer.remaining() > 0.0f;
}

///
/// <summary>
/// Applies automatic light control based on the latest ItemDetected telemetry state.
/// </summary>
///
void updateAutoLight()
{
   if (lightMode != LightMode::AUTO)
   {
      return;
   }

   bool fresh = isTelemetryFresh();
   bool shouldBeOn = fresh && itemDetected;
   if (shouldBeOn != lightOn)
   {
      setLight(shouldBeOn, shouldBeOn ? "ItemDetected true" : (fresh ? "ItemDetected false" : "telemetry timeout"));
   }
}

///
/// <summary>
/// Updates cached ItemDetected state when a telemetry sample arrives from Presence_Publisher.
/// </summary>
/// <param name="value">Numeric ItemDetected sample value (0 or 1).</param>
/// <param name="dtMicros">Microseconds since the previous sample.</param>
///
void onTelemetrySample(double value, int64_t dtMicros)
{
   (void)dtMicros;

   if (!std::isfinite(value))
   {
      return;
   }

   telemetryReceived = true;
   telemetryStaleTimer.reset();
   itemDetected = (value >= 0.5);
}

///
/// <summary>
/// Builds a formatted summary of the latest ItemDetected telemetry state and light state for
/// the DeviceServer "GetReadings" command.
/// </summary>
/// <returns>Formatted readings string.</returns>
///
std::string formatReadings()
{
   std::ostringstream out;
   out << "Light: " << (lightOn ? "ON" : "OFF") << " (" << static_cast<uint16_t>(lightOn ? brightnessPct : 0) << "%, " << modeText(lightMode) << ")";

   if (!telemetryReceived)
   {
      out << ", Telemetry: waiting";
      return out.str();
   }

   if (!isTelemetryFresh())
   {
      out << ", Telemetry: stale";
   }

   out << ", ItemDetected: " << (itemDetected ? "true" : "false");
   return out.str();
}

///
/// <summary>
/// Handles sketch-specific light, PWM brightness, and fade duration commands registered via
/// sketch.setCommandHandler().
/// </summary>
/// <param name="command">Full command text received from the DeviceServer.</param>
///
void onLightCommand(const char* command)
{
   std::istringstream stream(command);
   std::string verb;
   stream >> verb;

   if (strcasecmp(verb.c_str(), "GetState") == 0)
   {
      std::ostringstream out;
      out << (lightOn ? "ON" : "OFF") << " (" << modeText(lightMode) << ")"
          << ", brightness = " << static_cast<uint16_t>(brightnessPct) << "%"
          << ", fadeOn = " << fadeOnMs << "ms"
          << ", fadeOff = " << fadeOffMs << "ms";
      DeviceServerClient::respond(out.str().c_str());
   }
   else if (strcasecmp(verb.c_str(), "On") == 0)
   {
      lightMode = LightMode::MANUAL_ON;
      setLight(true, "command On");
      DeviceServerClient::respond(("ON (" + std::to_string(brightnessPct) + "%, MANUAL_ON)").c_str());
   }
   else if (strcasecmp(verb.c_str(), "Off") == 0)
   {
      lightMode = LightMode::MANUAL_OFF;
      setLight(false, "command Off");
      DeviceServerClient::respond("OFF (MANUAL_OFF)");
   }
   else if (strcasecmp(verb.c_str(), "Auto") == 0)
   {
      lightMode = LightMode::AUTO;
      Logger.log("Light mode set to AUTO", LogSeverity::INFO, "Light");
      updateAutoLight();
      DeviceServerClient::respond(lightOn ? "AUTO (light ON)" : "AUTO (light OFF)");
   }
   else if (strcasecmp(verb.c_str(), "SetBrightness") == 0)
   {
      int32_t value = 0;
      if (!parseIntArg(&stream, MIN_BRIGHTNESS_PCT, MAX_BRIGHTNESS_PCT, &value))
      {
         DeviceServerClient::respond("Error: percent must be an integer between 1 and 100");
         return;
      }
      saveBrightness(static_cast<uint8_t>(value));
      Logger.log("Updated brightness = " + std::to_string(brightnessPct) + "%", LogSeverity::INFO, "Light");
      DeviceServerClient::respond(("Saved brightness = " + std::to_string(brightnessPct) + "%").c_str());
   }
   else if (strcasecmp(verb.c_str(), "SetFadeOn") == 0)
   {
      int32_t value = 0;
      if (!parseIntArg(&stream, MIN_FADE_MS, MAX_FADE_MS, &value))
      {
         DeviceServerClient::respond("Error: ms must be an integer between 0 and 60000");
         return;
      }
      saveFadeDuration(FADE_ON_PREF_KEY, &fadeOnMs, static_cast<uint16_t>(value));
      Logger.log("Updated fadeOn = " + std::to_string(fadeOnMs) + "ms", LogSeverity::INFO, "Light");
      DeviceServerClient::respond(("Saved fadeOn = " + std::to_string(fadeOnMs) + "ms").c_str());
   }
   else if (strcasecmp(verb.c_str(), "SetFadeOff") == 0)
   {
      int32_t value = 0;
      if (!parseIntArg(&stream, MIN_FADE_MS, MAX_FADE_MS, &value))
      {
         DeviceServerClient::respond("Error: ms must be an integer between 0 and 60000");
         return;
      }
      saveFadeDuration(FADE_OFF_PREF_KEY, &fadeOffMs, static_cast<uint16_t>(value));
      Logger.log("Updated fadeOff = " + std::to_string(fadeOffMs) + "ms", LogSeverity::INFO, "Light");
      DeviceServerClient::respond(("Saved fadeOff = " + std::to_string(fadeOffMs) + "ms").c_str());
   }
   else
   {
      DeviceServerClient::respond((std::string("Unhandled command: ") + command).c_str());
   }
}

void setup()
{
   SerialX::begin();

   ledcAttach(MOSFET_PIN, PWM_FREQ_HZ, PWM_RESOLUTION_BITS);
   ledcWrite(MOSFET_PIN, 0);

   loadSettings();

   sketch.onReadings(formatReadings, "Reports the latest ItemDetected telemetry state and light state");
   sketch.setCommandHandler(onLightCommand, LIGHT_COMMANDS.data(), LIGHT_COMMANDS.size());
   sketch.beginBanner();

   sketch.resolveSiteLocation();
   sketch.beginConnect();

   TelemetrySubscriber* client = sketch.beginTelemetry(TelemetryTopicFilter{
      .site = sketch.site().c_str(),
      .location = sketch.location().c_str(),
      .group = TelemetryGroups::PRESENCE,
      .quantity = TelemetryQuantities::ITEM_DETECTED,
   });
   client->onSample(onTelemetrySample);

   sketch.completeInitialization();
}

void loop()
{
   sketch.loop();
   updateAutoLight();
   updateFade();
}
