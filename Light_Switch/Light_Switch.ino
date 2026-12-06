//
// Presence-activated LED strip light switch.
//
// Uses an HLK-LD2410C 24 GHz mmWave radar sensor (UART on RX/TX at 256000 baud and/or
// digital OUT pin on GPIO 5) to control an LED strip through a MOSFET trigger module on
// GPIO 10. Connects to WiFi, the telemetry server, and the DeviceServer via
// PublisherSketch (telemetry-only, no InfluxDB) for live sensing telemetry, OTA firmware
// updates, logging, and remote commands.
//
// Light logic (AUTO mode):
// - Turns ON when a moving target is detected within maxDetectDistCm with signal
//   energy >= turnOnMovingEnergy, reducing false triggers in an empty room. If UART
//   frames have not been received (OUT-pin-only wiring), falls back to the OUT pin.
// - Stays ON while moving presence within maxDetectDistCm or stationary presence within
//   maxDetectDistCm with energy >= holdStillEnergy remains active (or while OUT is HIGH
//   when UART is not connected), resetting the inactivity timer.
// - Turns OFF after inactivityTimeoutM minutes with no detected presence.
//
// Telemetry topics (site defaults to Bragg; location is prompted on first boot and saved):
// - LxMovingDistance/<site>/<location>: Moving target distance (cm)
// - LxMovingEnergy/<site>/<location>:   Moving target signal energy (%)
// - LxStillDistance/<site>/<location>:  Stationary target distance (cm)
// - LxStillEnergy/<site>/<location>:    Stationary target signal energy (%)
// - LxPresenceOut/<site>/<location>:    Digital OUT pin presence state (0 or 1)
//
// DeviceServer commands:
// - GetState (gs):            Reports light state, mode, remaining timer, and settings.
// - GetReadings (gr):         Reports live LD2410C radar readings and light state.
// - On:                       Forces the light ON (manual override).
// - Off:                      Forces the light OFF (manual override).
// - Auto:                     Returns the light to automatic presence control.
// - SetMaxDist (smd) <cm>:    Sets and persists max detection distance (10 - 600 cm).
// - SetWakeEnergy (swe) <n>:  Sets and persists min moving energy to turn ON (0 - 100).
// - SetStillEnergy (sse) <n>: Sets and persists min still energy to stay ON (0 - 100).
// - SetTimeout (sto) <min>:   Sets and persists inactivity timeout (0.1 - 120.0 min).
//
// Hardware: Waveshare ESP32-S3-Zero with:
// - HLK-LD2410C wired to 5V, GND, OUT -> GPIO 5, sensor TX -> board RX (GPIO 44), and
//   sensor RX -> board TX (GPIO 43).
// - MOSFET trigger module wired to GPIO 10 (TRIG/PWM) and shared GND, with the LED strip
//   and its power supply connected to the module's load/DC screw terminals.
//

#include <Arduino.h>
#include <array>
#include <cmath>
#include <iomanip>
#include <sstream>
#include <string>

#include "ArduinoBoard.h"
#include "LD2410.h"
#include "LibraryVersion.h"
#include "Logger.h"
#include "TelemetryUnits.h"
#include "Timer.h"

#include "WiFiSettings.h"

#include "PublisherSketch.h"

const auto VERSION = MakeVersion("1.0");
constexpr auto SKETCH_NAME = "Light_Switch";
constexpr auto PREFERENCES_NAMESPACE = "LightSwitch";

// ----------- Pins
constexpr uint8_t SENSOR_OUT_PIN = 5;
constexpr uint8_t MOSFET_PIN = 10;

// ----------- Telemetry
constexpr size_t MAX_TOPIC_LENGTH = 64;
constexpr uint8_t TELEMETRY_PUBLISH_RATE_HZ = 4;
constexpr uint16_t TELEMETRY_PUBLISH_INTERVAL_MS = 1000 / TELEMETRY_PUBLISH_RATE_HZ;
constexpr auto MOVING_DISTANCE_TOPIC_PREFIX = "LxMovingDistance";
constexpr auto MOVING_ENERGY_TOPIC_PREFIX = "LxMovingEnergy";
constexpr auto STILL_DISTANCE_TOPIC_PREFIX = "LxStillDistance";
constexpr auto STILL_ENERGY_TOPIC_PREFIX = "LxStillEnergy";
constexpr auto PRESENCE_OUT_TOPIC_PREFIX = "LxPresenceOut";

// ----------- Presence / Light Defaults & Limits
constexpr uint16_t DEFAULT_MAX_DETECT_DIST_CM = 400;
constexpr uint16_t MIN_DETECT_DIST_CM = 10;
constexpr uint16_t MAX_SENSOR_DIST_CM = 600;

constexpr uint8_t DEFAULT_TURN_ON_MOVING_ENERGY = 50;
constexpr uint8_t DEFAULT_HOLD_STILL_ENERGY = 0;
constexpr uint8_t MAX_ENERGY = 100;

constexpr float DEFAULT_INACTIVITY_TIMEOUT_M = 5.0f;
constexpr float MIN_INACTIVITY_TIMEOUT_M = 0.1f;
constexpr float MAX_INACTIVITY_TIMEOUT_M = 120.0f;

constexpr auto MAX_DIST_PREF_KEY = "maxDist";
constexpr auto WAKE_ENERGY_PREF_KEY = "wakeEnergy";
constexpr auto STILL_ENERGY_PREF_KEY = "stillEnergy";
constexpr auto TIMEOUT_PREF_KEY = "timeoutM";

///
/// <summary>
/// Operating mode controlling whether the presence sensor or a manual command owns the light.
/// </summary>
///
enum class LightMode : uint8_t
{
   AUTO,
   MANUAL_ON,
   MANUAL_OFF,
};

// Topic buffers populated once site and location are resolved (see onSiteResolved()).
std::array<char, MAX_TOPIC_LENGTH> movingDistanceTopic = {};
std::array<char, MAX_TOPIC_LENGTH> movingEnergyTopic = {};
std::array<char, MAX_TOPIC_LENGTH> stillDistanceTopic = {};
std::array<char, MAX_TOPIC_LENGTH> stillEnergyTopic = {};
std::array<char, MAX_TOPIC_LENGTH> presenceOutTopic = {};

SketchConfig SKETCH_CONFIG = {
   .sketchName = SKETCH_NAME,
   .version = VERSION,
   .preferencesNamespace = PREFERENCES_NAMESPACE,
   .cpuFrequencyMhz = 80,
   .enableOTA = true,
};

TelemetryConfig TELEMETRY_CONFIG = {
   .topic = movingDistanceTopic.data(),
   .decimals = 0,
   .unit = TelemetryUnits::CENTIMETERS,
   .description = "Moving target distance",
   .publishIntervalMs = TELEMETRY_PUBLISH_INTERVAL_MS,
};

///
/// <summary>
/// Commands registered with DeviceServerClient, listed by "Help" after the built-ins.
/// </summary>
///
constexpr uint8_t NUM_LIGHT_COMMANDS = 8;
constexpr std::array<DeviceServerClient::CommandInfo, NUM_LIGHT_COMMANDS> LIGHT_COMMANDS = {{
   { "GetState", "Reports the current light state, mode, remaining timer, and sensitivity settings", { "gs" } },
   { "On", "Turns the light on and holds it on until Off or Auto is issued" },
   { "Off", "Turns the light off and holds it off until On or Auto is issued" },
   { "Auto", "Returns the light to automatic presence-sensor control" },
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

PublisherSketch sketch(SKETCH_CONFIG, TELEMETRY_CONFIG);
LD2410 sensor(RX, TX, SENSOR_OUT_PIN);

uint16_t maxDetectDistCm = DEFAULT_MAX_DETECT_DIST_CM;
uint8_t turnOnMovingEnergy = DEFAULT_TURN_ON_MOVING_ENERGY;
uint8_t holdStillEnergy = DEFAULT_HOLD_STILL_ENERGY;
float inactivityTimeoutM = DEFAULT_INACTIVITY_TIMEOUT_M;

TimerSecs inactivityTimer(DEFAULT_INACTIVITY_TIMEOUT_M * 60.0f);
Timer telemetryTimer(TELEMETRY_PUBLISH_INTERVAL_MS);
LightMode lightMode = LightMode::AUTO;
bool lightOn = false;

///
/// <summary>
/// Builds and registers the telemetry topics once the site and location have been resolved.
/// </summary>
/// <param name="site">The resolved site/location context.</param>
///
void onSiteResolved(const InfluxContext& site)
{
   std::string suffix = std::string("/") + site.site + "/" + site.location;
   strlcpy(movingDistanceTopic.data(), (std::string(MOVING_DISTANCE_TOPIC_PREFIX) + suffix).c_str(), movingDistanceTopic.size());
   strlcpy(movingEnergyTopic.data(), (std::string(MOVING_ENERGY_TOPIC_PREFIX) + suffix).c_str(), movingEnergyTopic.size());
   strlcpy(stillDistanceTopic.data(), (std::string(STILL_DISTANCE_TOPIC_PREFIX) + suffix).c_str(), stillDistanceTopic.size());
   strlcpy(stillEnergyTopic.data(), (std::string(STILL_ENERGY_TOPIC_PREFIX) + suffix).c_str(), stillEnergyTopic.size());
   strlcpy(presenceOutTopic.data(), (std::string(PRESENCE_OUT_TOPIC_PREFIX) + suffix).c_str(), presenceOutTopic.size());

   sketch.createTopic(movingDistanceTopic.data(), TelemetryTopicMetadata{ .unit = TelemetryUnits::CENTIMETERS, .description = "Moving target distance", .decimals = 0 });
   sketch.createTopic(movingEnergyTopic.data(), TelemetryTopicMetadata{ .unit = TelemetryUnits::PERCENT, .description = "Moving target signal energy", .decimals = 0 });
   sketch.createTopic(stillDistanceTopic.data(), TelemetryTopicMetadata{ .unit = TelemetryUnits::CENTIMETERS, .description = "Stationary target distance", .decimals = 0 });
   sketch.createTopic(stillEnergyTopic.data(), TelemetryTopicMetadata{ .unit = TelemetryUnits::PERCENT, .description = "Stationary target signal energy", .decimals = 0 });
   sketch.createTopic(presenceOutTopic.data(), TelemetryTopicMetadata{ .description = "Digital OUT pin presence state (0 = none, 1 = detected)", .decimals = 0 });
}

///
/// <summary>
/// Publishes the latest LD2410C sensing values to the telemetry server.
/// </summary>
///
void publishTelemetry()
{
   if (sensor.hasFrame())
   {
      sketch.submit(movingDistanceTopic.data(), sensor.movingDistanceCm());
      sketch.submit(movingEnergyTopic.data(), sensor.movingEnergy());
      sketch.submit(stillDistanceTopic.data(), sensor.stationaryDistanceCm());
      sketch.submit(stillEnergyTopic.data(), sensor.stationaryEnergy());
   }

   sketch.submit(presenceOutTopic.data(), sensor.isOutPinHigh() ? 1 : 0);
}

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
/// Drives the MOSFET output to turn the LED strip on or off, and logs state transitions
/// via Logger.
/// </summary>
/// <param name="on">True to turn the LED strip on; false to turn it off.</param>
/// <param name="reason">Short description of why the light changed state.</param>
///
void setLight(bool on, const char* reason)
{
   bool changed = (on != lightOn);
   lightOn = on;
   digitalWrite(MOSFET_PIN, on ? HIGH : LOW);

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
/// Loads persisted sensitivity and timeout settings from Preferences (NVS), falling back
/// to defaults for any missing or out-of-range values.
/// </summary>
///
void loadSettings()
{
   sketch.arduino.preferences.begin(PREFERENCES_NAMESPACE, true);
   uint16_t savedDist = sketch.arduino.preferences.getUShort(MAX_DIST_PREF_KEY, DEFAULT_MAX_DETECT_DIST_CM);
   uint8_t savedWake = sketch.arduino.preferences.getUChar(WAKE_ENERGY_PREF_KEY, DEFAULT_TURN_ON_MOVING_ENERGY);
   uint8_t savedStill = sketch.arduino.preferences.getUChar(STILL_ENERGY_PREF_KEY, DEFAULT_HOLD_STILL_ENERGY);
   float savedTimeout = sketch.arduino.preferences.getFloat(TIMEOUT_PREF_KEY, DEFAULT_INACTIVITY_TIMEOUT_M);
   sketch.arduino.preferences.end();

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
/// Checks whether the latest UART radar frame contains a moving target strong and close
/// enough to wake the light from the OFF state.
/// </summary>
/// <returns>True if a qualifying moving target is present; false otherwise.</returns>
///
bool hasMovingWakeTarget()
{
   LD2410::TargetState state = sensor.targetState();
   bool hasMoving = (state == LD2410::TargetState::MOVING) || (state == LD2410::TargetState::BOTH);
   uint16_t movingDist = sensor.movingDistanceCm();
   uint8_t movingEnergy = sensor.movingEnergy();

   return hasMoving &&
          movingEnergy >= turnOnMovingEnergy &&
          movingDist > 0 &&
          movingDist <= maxDetectDistCm;
}

///
/// <summary>
/// Checks whether the latest UART radar frame reports moving presence within
/// maxDetectDistCm or stationary presence within maxDetectDistCm meeting holdStillEnergy.
/// </summary>
/// <returns>True if qualifying presence is detected within range; false otherwise.</returns>
///
bool hasActiveUartPresence()
{
   LD2410::TargetState state = sensor.targetState();
   bool hasMoving = (state == LD2410::TargetState::MOVING) || (state == LD2410::TargetState::BOTH);
   bool hasStill = (state == LD2410::TargetState::STATIONARY) || (state == LD2410::TargetState::BOTH);

   bool activeMoving = hasMoving && sensor.movingDistanceCm() <= maxDetectDistCm;
   bool activeStill = hasStill &&
                      sensor.stationaryEnergy() >= holdStillEnergy &&
                      sensor.stationaryDistanceCm() <= maxDetectDistCm;

   return activeMoving || activeStill;
}

///
/// <summary>
/// Builds a formatted summary of the latest LD2410C radar readings and light state for
/// the DeviceServer "GetReadings" command.
/// </summary>
/// <returns>Formatted readings string.</returns>
///
std::string formatReadings()
{
   std::ostringstream out;
   out << "Light: " << (lightOn ? "ON" : "OFF") << " (" << modeText(lightMode) << ")";

   if (sensor.hasFrame())
   {
      out << ", Target: " << sensor.targetStateText()
          << ", Moving: " << sensor.movingDistanceCm() << " cm (" << static_cast<uint16_t>(sensor.movingEnergy()) << "%)"
          << ", Still: " << sensor.stationaryDistanceCm() << " cm (" << static_cast<uint16_t>(sensor.stationaryEnergy()) << "%)";
   }
   else
   {
      out << ", UART: no frames";
   }

   out << ", OUT: " << (sensor.isOutPinHigh() ? "HIGH" : "LOW");
   return out.str();
}

///
/// <summary>
/// Handles sketch-specific light and sensitivity commands registered via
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
      out << "), maxDist = " << maxDetectDistCm << " cm"
          << ", wakeEnergy = " << static_cast<uint16_t>(turnOnMovingEnergy)
          << ", stillEnergy = " << static_cast<uint16_t>(holdStillEnergy)
          << ", timeout = " << formatMinutes(inactivityTimeoutM) << " min";
      DeviceServerClient::respond(out.str().c_str());
   }
   else if (strcasecmp(verb.c_str(), "On") == 0)
   {
      lightMode = LightMode::MANUAL_ON;
      setLight(true, "command On");
      DeviceServerClient::respond("ON (MANUAL_ON)");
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
   pinMode(MOSFET_PIN, OUTPUT);
   digitalWrite(MOSFET_PIN, LOW);

   loadSettings();

   sketch.addSensor("LD2410C", []() {
      sensor.begin();
      pinMode(SENSOR_OUT_PIN, INPUT_PULLDOWN);
      return true;
   });
   sketch.onSiteResolved(onSiteResolved);
   sketch.onReadings(formatReadings, "Reports the latest LD2410C radar readings and light state");
   sketch.setCommandHandler(onLightCommand, LIGHT_COMMANDS.data(), LIGHT_COMMANDS.size());

   sketch.begin();
   sketch.completeInitialization();
}

void loop()
{
   bool gotFrame = sensor.read();
   bool outHigh = sensor.isOutPinHigh();

   if (lightMode == LightMode::AUTO)
   {
      if (!lightOn)
      {
         bool shouldTurnOn = gotFrame ? hasMovingWakeTarget() : (!sensor.hasFrame() && outHigh);
         if (shouldTurnOn)
         {
            setLight(true, sensor.hasFrame() ? "motion detected" : "OUT pin HIGH");
         }
      }
      else
      {
         bool presenceActive = sensor.hasFrame()
            ? (gotFrame && hasActiveUartPresence())
            : outHigh;
         if (presenceActive)
         {
            inactivityTimer.reset();
         }
         else if (inactivityTimer.ready())
         {
            setLight(false, "inactivity timeout");
         }
      }
   }

   if (telemetryTimer.ready())
   {
      publishTelemetry();
   }

   sketch.loop();
}
