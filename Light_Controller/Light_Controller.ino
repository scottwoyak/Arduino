//
// Presence-activated LED strip light controller.
//
// Subscribes to live HLK-LD2410C presence telemetry published by Presence_Publisher
// and drives an LED strip through a MOSFET trigger module using ESP32 LEDC PWM on
// GPIO 10. Connects to WiFi, the telemetry server, and the DeviceServer via
// ViewerSketch for live presence monitoring, OTA firmware updates, logging, and remote
// commands.
//
// Light logic (AUTO mode):
// - Turns ON (at brightnessPct PWM duty) when a moving target is reported within
//   maxDetectDistCm with signal energy >= turnOnMovingEnergy, reducing false triggers
//   in an empty room. If UART target-state telemetry has not been received (OUT-pin-only
//   publisher wiring), falls back to LxPresenceOut.
// - Stays ON while moving presence within maxDetectDistCm or stationary presence within
//   maxDetectDistCm with energy >= holdStillEnergy remains active (or while LxPresenceOut
//   is 1 when UART telemetry is not present), resetting the inactivity timer.
// - Turns OFF after inactivityTimeoutM minutes with no detected presence (or after
//   telemetry goes stale for TELEMETRY_STALE_TIMEOUT_S seconds plus inactivityTimeoutM).
//
// Subscribed telemetry topics (site defaults to Bragg; location is prompted on first boot
// and saved):
// - LxMovingDistance/<site>/<location>: Moving target distance (cm)
// - LxMovingEnergy/<site>/<location>:   Moving target signal energy (%)
// - LxStillDistance/<site>/<location>:  Stationary target distance (cm)
// - LxStillEnergy/<site>/<location>:    Stationary target signal energy (%)
// - LxTargetState/<site>/<location>:    Target presence state (0=none, 1=moving, 2=still, 3=both)
// - LxPresenceOut/<site>/<location>:    Digital OUT pin presence state (0 or 1)
//
// DeviceServer commands:
// - GetState (gs):              Reports light state, brightness, mode, remaining timer, and settings.
// - GetReadings (gr):           Reports latest presence telemetry readings and light state.
// - On:                         Forces the light ON (manual override).
// - Off:                        Forces the light OFF (manual override).
// - Auto:                       Returns the light to automatic presence control.
// - SetBrightness (sb) <pct>:   Sets and persists PWM brightness when ON (1 - 100%).
// - SetMaxDist (smd) <cm>:      Sets and persists max detection distance (10 - 600 cm).
// - SetWakeEnergy (swe) <n>:    Sets and persists min moving energy to turn ON (0 - 100).
// - SetStillEnergy (sse) <n>:   Sets and persists min still energy to stay ON (0 - 100).
// - SetTimeout (sto) <min>:     Sets and persists inactivity timeout (0.1 - 120.0 min).
//
// Hardware: Waveshare ESP32-S3-Zero with:
// - MOSFET trigger module wired to GPIO 10 (TRIG/PWM) and shared GND, with the LED strip
//   and its power supply connected to the module's load/DC screw terminals.
//

#include <Arduino.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <iomanip>
#include <sstream>
#include <string>

#include "ArduinoBoard.h"
#include "LibraryVersion.h"
#include "Logger.h"
#include "SerialX.h"
#include "TelemetryClient.h"
#include "Timer.h"

#include "WiFiSettings.h"

#include "ViewerSketch.h"

const auto VERSION = MakeVersion("1.0");
constexpr auto SKETCH_NAME = "Light_Controller";
constexpr auto PREFERENCES_NAMESPACE = "LightCtrl";

// ----------- PWM / Pins
constexpr uint8_t MOSFET_PIN = 10;
constexpr uint32_t PWM_FREQ_HZ = 5000;
constexpr uint8_t PWM_RESOLUTION_BITS = 10;
constexpr uint32_t PWM_MAX_DUTY = (1UL << PWM_RESOLUTION_BITS) - 1;

// ----------- Telemetry
constexpr auto MOVING_DISTANCE_TOPIC_PREFIX = "LxMovingDistance";
constexpr auto MOVING_ENERGY_TOPIC_PREFIX = "LxMovingEnergy";
constexpr auto STILL_DISTANCE_TOPIC_PREFIX = "LxStillDistance";
constexpr auto STILL_ENERGY_TOPIC_PREFIX = "LxStillEnergy";
constexpr auto TARGET_STATE_TOPIC_PREFIX = "LxTargetState";
constexpr auto PRESENCE_OUT_TOPIC_PREFIX = "LxPresenceOut";

// Exceeds TelemetryConfig::republishIntervalS (30s) by 3x so unchanged publisher values
// stay fresh while a powered-off publisher still allows the light to time out safely.
constexpr uint16_t TELEMETRY_STALE_TIMEOUT_S = 90;

// Site for the presence publisher to subscribe to; location is entered as free text.
constexpr std::array<const char*, 1> SITE_OPTIONS = { "Bragg" };

// ----------- Presence / Light Defaults & Limits
constexpr uint8_t DEFAULT_BRIGHTNESS_PCT = 100;
constexpr uint8_t MIN_BRIGHTNESS_PCT = 1;
constexpr uint8_t MAX_BRIGHTNESS_PCT = 100;

constexpr uint16_t DEFAULT_MAX_DETECT_DIST_CM = 400;
constexpr uint16_t MIN_DETECT_DIST_CM = 10;
constexpr uint16_t MAX_SENSOR_DIST_CM = 600;

constexpr uint8_t DEFAULT_TURN_ON_MOVING_ENERGY = 50;
constexpr uint8_t DEFAULT_HOLD_STILL_ENERGY = 0;
constexpr uint8_t MAX_ENERGY = 100;

constexpr float DEFAULT_INACTIVITY_TIMEOUT_M = 5.0f;
constexpr float MIN_INACTIVITY_TIMEOUT_M = 0.1f;
constexpr float MAX_INACTIVITY_TIMEOUT_M = 120.0f;

constexpr auto BRIGHTNESS_PREF_KEY = "brightness";
constexpr auto MAX_DIST_PREF_KEY = "maxDist";
constexpr auto WAKE_ENERGY_PREF_KEY = "wakeEnergy";
constexpr auto STILL_ENERGY_PREF_KEY = "stillEnergy";
constexpr auto TIMEOUT_PREF_KEY = "timeoutM";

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

///
/// <summary>
/// Target presence state published on the LxTargetState telemetry topic.
/// </summary>
///
enum class TargetState : uint8_t
{
   NONE = 0,
   MOVING = 1,
   STATIONARY = 2,
   BOTH = 3,
};

SketchConfig SKETCH_CONFIG = {
   .sketchName = SKETCH_NAME,
   .version = VERSION,
   .preferencesNamespace = PREFERENCES_NAMESPACE,
   .cpuFrequencyMhz = 80,
   .enableOTA = true,
};

TelemetryConfig TELEMETRY_CONFIG = {
   .topic = "unresolved",
};

///
/// <summary>
/// Commands registered with DeviceServerClient, listed by "Help" after the built-ins.
/// </summary>
///
constexpr uint8_t NUM_LIGHT_COMMANDS = 9;
constexpr std::array<DeviceServerClient::CommandInfo, NUM_LIGHT_COMMANDS> LIGHT_COMMANDS = {{
   { "GetState", "Reports the current light state, brightness, mode, remaining timer, and sensitivity settings", { "gs" } },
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
      "SetMaxDist",
      "Sets and persists the maximum detection distance in cm (10-600)",
      { "smd" },
      {
         { "cm", "Maximum detection distance in centimeters (10-600)", true },
      },
   },
   {
      "SetWakeEnergy",
      "Sets and persists the minimum moving energy (0-100) required to turn the light on",
      { "swe" },
      {
         { "energy", "Minimum moving signal energy (0-100)", true },
      },
   },
   {
      "SetStillEnergy",
      "Sets and persists the minimum stationary energy (0-100) required to keep the light on",
      { "sse" },
      {
         { "energy", "Minimum stationary signal energy (0-100)", true },
      },
   },
   {
      "SetTimeout",
      "Sets and persists the inactivity timeout in minutes (0.1-120.0)",
      { "sto" },
      {
         { "minutes", "Inactivity timeout in minutes (0.1-120.0)", true },
      },
   },
}};

ViewerSketch sketch(SKETCH_CONFIG, TELEMETRY_CONFIG, SITE_OPTIONS);

// Resolved telemetry topics populated in setup() after resolveSiteLocation().
std::string movingDistanceTopic;
std::string movingEnergyTopic;
std::string stillDistanceTopic;
std::string stillEnergyTopic;
std::string targetStateTopic;
std::string presenceOutTopic;

// Latest received presence telemetry values.
TargetState targetState = TargetState::NONE;
uint16_t movingDistanceCm = 0;
uint8_t movingEnergy = 0;
uint16_t stillDistanceCm = 0;
uint8_t stillEnergy = 0;
bool outPinHigh = false;
bool hasMovingDist = false;
bool hasMovingEnergy = false;
bool hasStillDist = false;
bool hasStillEnergy = false;
bool hasUartTelemetry = false;
bool hasOutTelemetry = false;
bool telemetryReceived = false;

// Configurable settings persisted in Preferences (NVS).
uint8_t brightnessPct = DEFAULT_BRIGHTNESS_PCT;
uint16_t maxDetectDistCm = DEFAULT_MAX_DETECT_DIST_CM;
uint8_t turnOnMovingEnergy = DEFAULT_TURN_ON_MOVING_ENERGY;
uint8_t holdStillEnergy = DEFAULT_HOLD_STILL_ENERGY;
float inactivityTimeoutM = DEFAULT_INACTIVITY_TIMEOUT_M;

TimerSecs inactivityTimer(DEFAULT_INACTIVITY_TIMEOUT_M * 60.0f);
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
/// Returns a short display name for the given radar target state.
/// </summary>
/// <param name="state">Target presence state.</param>
/// <returns>"None", "Moving", "Still", or "Both".</returns>
///
const char* targetStateText(TargetState state)
{
   switch (state)
   {
      case TargetState::MOVING:
         return "Moving";
      case TargetState::STATIONARY:
         return "Still";
      case TargetState::BOTH:
         return "Both";
      case TargetState::NONE:
      default:
         return "None";
   }
}

///
/// <summary>
/// Formats a floating-point duration in minutes to 1 decimal place.
/// </summary>
/// <param name="minutes">Duration in minutes.</param>
/// <returns>Formatted duration string (e.g. "5.0").</returns>
///
std::string formatMinutes(float minutes)
{
   std::ostringstream out;
   out << std::fixed << std::setprecision(1) << minutes;
   return out.str();
}

///
/// <summary>
/// Updates the MOSFET LEDC PWM duty cycle to reflect the current lightOn state and
/// brightnessPct setting.
/// </summary>
///
void applyPwmOutput()
{
   uint32_t duty = lightOn ? (PWM_MAX_DUTY * brightnessPct) / MAX_BRIGHTNESS_PCT : 0;
   ledcWrite(MOSFET_PIN, duty);
}

///
/// <summary>
/// Drives the MOSFET PWM output to turn the LED strip on or off, and logs state transitions
/// via Logger.
/// </summary>
/// <param name="on">True to turn the LED strip on; false to turn it off.</param>
/// <param name="reason">Short description of why the light changed state.</param>
///
void setLight(bool on, const char* reason)
{
   bool changed = (on != lightOn);
   lightOn = on;
   applyPwmOutput();

   if (on)
   {
      inactivityTimer.reset();
   }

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
/// Applies the configured inactivityTimeoutM to inactivityTimer.
/// </summary>
///
void applyTimeoutDuration()
{
   inactivityTimer.setDurationMs(static_cast<unsigned long>(inactivityTimeoutM * 60.0f * 1000.0f));
}

///
/// <summary>
/// Loads persisted brightness, sensitivity, and timeout settings from Preferences (NVS),
/// falling back to defaults for any missing or out-of-range values.
/// </summary>
///
void loadSettings()
{
   sketch.arduino.preferences.begin(PREFERENCES_NAMESPACE, true);
   uint8_t savedBrightness = sketch.arduino.preferences.getUChar(BRIGHTNESS_PREF_KEY, DEFAULT_BRIGHTNESS_PCT);
   uint16_t savedDist = sketch.arduino.preferences.getUShort(MAX_DIST_PREF_KEY, DEFAULT_MAX_DETECT_DIST_CM);
   uint8_t savedWake = sketch.arduino.preferences.getUChar(WAKE_ENERGY_PREF_KEY, DEFAULT_TURN_ON_MOVING_ENERGY);
   uint8_t savedStill = sketch.arduino.preferences.getUChar(STILL_ENERGY_PREF_KEY, DEFAULT_HOLD_STILL_ENERGY);
   float savedTimeout = sketch.arduino.preferences.getFloat(TIMEOUT_PREF_KEY, DEFAULT_INACTIVITY_TIMEOUT_M);
   sketch.arduino.preferences.end();

   if (savedBrightness >= MIN_BRIGHTNESS_PCT && savedBrightness <= MAX_BRIGHTNESS_PCT)
   {
      brightnessPct = savedBrightness;
   }

   if (savedDist >= MIN_DETECT_DIST_CM && savedDist <= MAX_SENSOR_DIST_CM)
   {
      maxDetectDistCm = savedDist;
   }

   if (savedWake <= MAX_ENERGY)
   {
      turnOnMovingEnergy = savedWake;
   }

   if (savedStill <= MAX_ENERGY)
   {
      holdStillEnergy = savedStill;
   }

   if (!std::isnan(savedTimeout) && savedTimeout >= MIN_INACTIVITY_TIMEOUT_M && savedTimeout <= MAX_INACTIVITY_TIMEOUT_M)
   {
      inactivityTimeoutM = savedTimeout;
   }

   applyTimeoutDuration();
}

///
/// <summary>
/// Persists brightnessPct to Preferences (NVS) and immediately updates the PWM output if
/// the light is currently on.
/// </summary>
/// <param name="percent">New PWM brightness percentage (1-100).</param>
///
void saveBrightness(uint8_t percent)
{
   brightnessPct = percent;
   sketch.arduino.preferences.begin(PREFERENCES_NAMESPACE, false);
   sketch.arduino.preferences.putUChar(BRIGHTNESS_PREF_KEY, brightnessPct);
   sketch.arduino.preferences.end();
   applyPwmOutput();
}

///
/// <summary>
/// Persists maxDetectDistCm to Preferences (NVS).
/// </summary>
/// <param name="distCm">New maximum detection distance in centimeters.</param>
///
void saveMaxDist(uint16_t distCm)
{
   maxDetectDistCm = distCm;
   sketch.arduino.preferences.begin(PREFERENCES_NAMESPACE, false);
   sketch.arduino.preferences.putUShort(MAX_DIST_PREF_KEY, maxDetectDistCm);
   sketch.arduino.preferences.end();
}

///
/// <summary>
/// Persists turnOnMovingEnergy to Preferences (NVS).
/// </summary>
/// <param name="energy">New minimum moving energy (0-100) to turn the light on.</param>
///
void saveWakeEnergy(uint8_t energy)
{
   turnOnMovingEnergy = energy;
   sketch.arduino.preferences.begin(PREFERENCES_NAMESPACE, false);
   sketch.arduino.preferences.putUChar(WAKE_ENERGY_PREF_KEY, turnOnMovingEnergy);
   sketch.arduino.preferences.end();
}

///
/// <summary>
/// Persists holdStillEnergy to Preferences (NVS).
/// </summary>
/// <param name="energy">New minimum stationary energy (0-100) to keep the light on.</param>
///
void saveStillEnergy(uint8_t energy)
{
   holdStillEnergy = energy;
   sketch.arduino.preferences.begin(PREFERENCES_NAMESPACE, false);
   sketch.arduino.preferences.putUChar(STILL_ENERGY_PREF_KEY, holdStillEnergy);
   sketch.arduino.preferences.end();
}

///
/// <summary>
/// Persists inactivityTimeoutM to Preferences (NVS) and updates the inactivity timer.
/// </summary>
/// <param name="minutes">New inactivity timeout in minutes.</param>
///
void saveTimeout(float minutes)
{
   inactivityTimeoutM = minutes;
   sketch.arduino.preferences.begin(PREFERENCES_NAMESPACE, false);
   sketch.arduino.preferences.putFloat(TIMEOUT_PREF_KEY, inactivityTimeoutM);
   sketch.arduino.preferences.end();
   applyTimeoutDuration();
}

///
/// <summary>
/// Checks whether at least one presence telemetry sample has arrived within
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
/// Checks whether the latest UART telemetry reports a moving target strong and close enough
/// to wake the light from the OFF state.
/// </summary>
/// <returns>True if a qualifying moving target is present; false otherwise.</returns>
///
bool hasMovingWakeTarget()
{
   bool hasMoving = (targetState == TargetState::MOVING) || (targetState == TargetState::BOTH);

   return hasMoving &&
          hasMovingDist &&
          hasMovingEnergy &&
          movingEnergy >= turnOnMovingEnergy &&
          movingDistanceCm > 0 &&
          movingDistanceCm <= maxDetectDistCm;
}

///
/// <summary>
/// Checks whether the latest UART telemetry reports moving presence within maxDetectDistCm
/// or stationary presence within maxDetectDistCm meeting holdStillEnergy.
/// </summary>
/// <returns>True if qualifying presence is detected within range; false otherwise.</returns>
///
bool hasActiveUartPresence()
{
   bool hasMoving = (targetState == TargetState::MOVING) || (targetState == TargetState::BOTH);
   bool hasStill = (targetState == TargetState::STATIONARY) || (targetState == TargetState::BOTH);

   bool activeMoving = hasMoving && hasMovingDist && movingDistanceCm <= maxDetectDistCm;
   bool activeStill = hasStill &&
                      hasStillDist &&
                      hasStillEnergy &&
                      stillEnergy >= holdStillEnergy &&
                      stillDistanceCm <= maxDetectDistCm;

   return activeMoving || activeStill;
}

///
/// <summary>
/// Updates cached presence readings when a telemetry sample arrives from Presence_Publisher.
/// </summary>
/// <param name="topic">Telemetry topic name for the received sample.</param>
/// <param name="value">Numeric sample value.</param>
/// <param name="dtMicros">Microseconds since the previous sample on this topic.</param>
///
void onTelemetrySample(const std::string& topic, double value, int64_t dtMicros)
{
   (void)dtMicros;

   if (!std::isfinite(value))
   {
      return;
   }

   telemetryReceived = true;
   telemetryStaleTimer.reset();

   if (topic == movingDistanceTopic)
   {
      movingDistanceCm = static_cast<uint16_t>(std::clamp(std::lround(value), 0L, static_cast<long>(UINT16_MAX)));
      hasMovingDist = true;
   }
   else if (topic == movingEnergyTopic)
   {
      movingEnergy = static_cast<uint8_t>(std::clamp(std::lround(value), 0L, static_cast<long>(MAX_ENERGY)));
      hasMovingEnergy = true;
   }
   else if (topic == stillDistanceTopic)
   {
      stillDistanceCm = static_cast<uint16_t>(std::clamp(std::lround(value), 0L, static_cast<long>(UINT16_MAX)));
      hasStillDist = true;
   }
   else if (topic == stillEnergyTopic)
   {
      stillEnergy = static_cast<uint8_t>(std::clamp(std::lround(value), 0L, static_cast<long>(MAX_ENERGY)));
      hasStillEnergy = true;
   }
   else if (topic == targetStateTopic)
   {
      long rawState = std::lround(value);
      if (rawState >= static_cast<long>(TargetState::NONE) && rawState <= static_cast<long>(TargetState::BOTH))
      {
         targetState = static_cast<TargetState>(rawState);
         hasUartTelemetry = true;
      }
   }
   else if (topic == presenceOutTopic)
   {
      outPinHigh = (value >= 0.5);
      hasOutTelemetry = true;
   }
}

///
/// <summary>
/// Builds a formatted summary of the latest presence telemetry readings and light state for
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

   if (hasUartTelemetry)
   {
      out << ", Target: " << targetStateText(targetState)
          << ", Moving: " << movingDistanceCm << " cm (" << static_cast<uint16_t>(movingEnergy) << "%)"
          << ", Still: " << stillDistanceCm << " cm (" << static_cast<uint16_t>(stillEnergy) << "%)";
   }
   else
   {
      out << ", UART: no frames";
   }

   if (hasOutTelemetry)
   {
      out << ", OUT: " << (outPinHigh ? "HIGH" : "LOW");
   }

   return out.str();
}

///
/// <summary>
/// Handles sketch-specific light, PWM brightness, and sensitivity commands registered via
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
      out << (lightOn ? "ON" : "OFF") << " (" << modeText(lightMode);
      if (lightOn && lightMode == LightMode::AUTO)
      {
         uint32_t remainingSecs = static_cast<uint32_t>(std::ceil(inactivityTimer.remaining()));
         uint32_t mins = remainingSecs / 60;
         uint32_t secs = remainingSecs % 60;
         out << ", " << mins << "m " << secs << "s remaining";
      }
      out << "), brightness = " << static_cast<uint16_t>(brightnessPct) << "%"
          << ", maxDist = " << maxDetectDistCm << " cm"
          << ", wakeEnergy = " << static_cast<uint16_t>(turnOnMovingEnergy)
          << ", stillEnergy = " << static_cast<uint16_t>(holdStillEnergy)
          << ", timeout = " << formatMinutes(inactivityTimeoutM) << " min";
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
      if (lightOn)
      {
         inactivityTimer.reset();
      }
      Logger.log("Light mode set to AUTO", LogSeverity::INFO, "Light");
      DeviceServerClient::respond(lightOn ? "AUTO (light ON)" : "AUTO (light OFF)");
   }
   else if (strcasecmp(verb.c_str(), "SetBrightness") == 0)
   {
      int32_t value = 0;
      std::string extra;
      if (!(stream >> value) || (stream >> extra) || value < MIN_BRIGHTNESS_PCT || value > MAX_BRIGHTNESS_PCT)
      {
         DeviceServerClient::respond("Error: percent must be an integer between 1 and 100");
         return;
      }
      saveBrightness(static_cast<uint8_t>(value));
      Logger.log("Updated brightness = " + std::to_string(brightnessPct) + "%", LogSeverity::INFO, "Light");
      DeviceServerClient::respond(("Saved brightness = " + std::to_string(brightnessPct) + "%").c_str());
   }
   else if (strcasecmp(verb.c_str(), "SetMaxDist") == 0)
   {
      int32_t value = 0;
      std::string extra;
      if (!(stream >> value) || (stream >> extra) || value < MIN_DETECT_DIST_CM || value > MAX_SENSOR_DIST_CM)
      {
         DeviceServerClient::respond("Error: cm must be an integer between 10 and 600");
         return;
      }
      saveMaxDist(static_cast<uint16_t>(value));
      Logger.log("Updated maxDist = " + std::to_string(maxDetectDistCm) + " cm", LogSeverity::INFO, "Light");
      DeviceServerClient::respond(("Saved maxDist = " + std::to_string(maxDetectDistCm) + " cm").c_str());
   }
   else if (strcasecmp(verb.c_str(), "SetWakeEnergy") == 0)
   {
      int32_t value = 0;
      std::string extra;
      if (!(stream >> value) || (stream >> extra) || value < 0 || value > MAX_ENERGY)
      {
         DeviceServerClient::respond("Error: energy must be an integer between 0 and 100");
         return;
      }
      saveWakeEnergy(static_cast<uint8_t>(value));
      Logger.log("Updated wakeEnergy = " + std::to_string(turnOnMovingEnergy), LogSeverity::INFO, "Light");
      DeviceServerClient::respond(("Saved wakeEnergy = " + std::to_string(turnOnMovingEnergy)).c_str());
   }
   else if (strcasecmp(verb.c_str(), "SetStillEnergy") == 0)
   {
      int32_t value = 0;
      std::string extra;
      if (!(stream >> value) || (stream >> extra) || value < 0 || value > MAX_ENERGY)
      {
         DeviceServerClient::respond("Error: energy must be an integer between 0 and 100");
         return;
      }
      saveStillEnergy(static_cast<uint8_t>(value));
      Logger.log("Updated stillEnergy = " + std::to_string(holdStillEnergy), LogSeverity::INFO, "Light");
      DeviceServerClient::respond(("Saved stillEnergy = " + std::to_string(holdStillEnergy)).c_str());
   }
   else if (strcasecmp(verb.c_str(), "SetTimeout") == 0)
   {
      float value = NAN;
      std::string extra;
      if (!(stream >> value) || (stream >> extra) || std::isnan(value) || value < MIN_INACTIVITY_TIMEOUT_M || value > MAX_INACTIVITY_TIMEOUT_M)
      {
         DeviceServerClient::respond("Error: minutes must be a number between 0.1 and 120.0");
         return;
      }
      saveTimeout(value);
      Logger.log("Updated timeout = " + formatMinutes(inactivityTimeoutM) + " min", LogSeverity::INFO, "Light");
      DeviceServerClient::respond(("Saved timeout = " + formatMinutes(inactivityTimeoutM) + " min").c_str());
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

   sketch.onReadings(formatReadings, "Reports the latest presence telemetry readings and light state");
   sketch.setCommandHandler(onLightCommand, LIGHT_COMMANDS.data(), LIGHT_COMMANDS.size());
   sketch.beginBanner();

   sketch.resolveSiteLocation();
   std::string suffix = "/" + sketch.siteLocation();
   movingDistanceTopic = std::string(MOVING_DISTANCE_TOPIC_PREFIX) + suffix;
   movingEnergyTopic = std::string(MOVING_ENERGY_TOPIC_PREFIX) + suffix;
   stillDistanceTopic = std::string(STILL_DISTANCE_TOPIC_PREFIX) + suffix;
   stillEnergyTopic = std::string(STILL_ENERGY_TOPIC_PREFIX) + suffix;
   targetStateTopic = std::string(TARGET_STATE_TOPIC_PREFIX) + suffix;
   presenceOutTopic = std::string(PRESENCE_OUT_TOPIC_PREFIX) + suffix;

   sketch.beginConnect();

   TelemetrySubscriber* client = sketch.beginTelemetry(movingDistanceTopic.c_str());
   client->onSample(onTelemetrySample);
   client->setTopics({
      movingDistanceTopic,
      movingEnergyTopic,
      stillDistanceTopic,
      stillEnergyTopic,
      targetStateTopic,
      presenceOutTopic,
   });

   sketch.completeInitialization();
}

void loop()
{
   sketch.loop();

   if (lightMode == LightMode::AUTO)
   {
      bool fresh = isTelemetryFresh();
      if (!lightOn)
      {
         if (fresh)
         {
            bool shouldTurnOn = hasUartTelemetry
               ? hasMovingWakeTarget()
               : (hasOutTelemetry && outPinHigh);
            if (shouldTurnOn)
            {
               setLight(true, hasUartTelemetry ? "motion detected" : "OUT pin HIGH");
            }
         }
      }
      else
      {
         bool presenceActive = fresh && (hasUartTelemetry ? hasActiveUartPresence() : (hasOutTelemetry && outPinHigh));
         if (presenceActive)
         {
            inactivityTimer.reset();
         }
         else if (inactivityTimer.ready())
         {
            setLight(false, fresh ? "inactivity timeout" : "telemetry timeout");
         }
      }
   }
}
