//
// Presence-activated LED strip light controller.
//
// Subscribes to the ItemDetected telemetry topic published by Presence_Publisher and
// drives an LED strip through a MOSFET trigger module using ESP32 LEDC PWM on GPIO 10.
// Connects to WiFi, the telemetry server, and the DeviceServer via ViewerSketch for live
// presence monitoring, OTA firmware updates, logging, and remote commands.
//
// Light logic (AUTO mode):
// - Turns ON (at brightnessPct PWM duty) when ItemDetected is true (1).
// - Turns OFF immediately when ItemDetected is false (0) or when telemetry goes stale
//   for TELEMETRY_STALE_TIMEOUT_S seconds.
//
// Subscribed telemetry topic (via structured metadata filter on site/location/
// group=Presence/quantity=ItemDetected; site defaults to Bragg and location is prompted
// on first boot and saved):
// - <Site>/Presence/<Location>/ItemDetected: Digital OUT pin presence state (0 or 1)
//
// DeviceServer commands:
// - GetState (gs):            Reports light state, brightness, and mode.
// - GetReadings (gr):         Reports latest ItemDetected telemetry state and light state.
// - On:                       Forces the light ON (manual override).
// - Off:                      Forces the light OFF (manual override).
// - Auto:                     Returns the light to automatic presence control.
// - SetBrightness (sb) <pct>: Sets and persists PWM brightness when ON (1 - 100%).
//
// Hardware: Waveshare ESP32-S3-Zero with:
// - MOSFET trigger module wired to GPIO 10 (TRIG/PWM) and shared GND, with the LED strip
//   and its power supply connected to the module's load/DC screw terminals.
//

#include <Arduino.h>
#include <array>
#include <cmath>
#include <sstream>
#include <string>
#include <strings.h>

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
// Exceeds TelemetryConfig::republishIntervalS (30s) by 3x so unchanged publisher values
// stay fresh while a powered-off publisher still allows the light to turn off safely.
constexpr uint16_t TELEMETRY_STALE_TIMEOUT_S = 90;

// Site for the presence publisher to subscribe to; location is entered as free text.
constexpr std::array<const char*, 1> SITE_OPTIONS = { "Bragg" };

// ----------- Light Defaults & Limits
constexpr uint8_t DEFAULT_BRIGHTNESS_PCT = 100;
constexpr uint8_t MIN_BRIGHTNESS_PCT = 1;
constexpr uint8_t MAX_BRIGHTNESS_PCT = 100;

constexpr auto BRIGHTNESS_PREF_KEY = "brightness";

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
constexpr uint8_t NUM_LIGHT_COMMANDS = 5;
constexpr std::array<DeviceServerClient::CommandInfo, NUM_LIGHT_COMMANDS> LIGHT_COMMANDS = {{
   { "GetState", "Reports the current light state, brightness, and mode", { "gs" } },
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
}};

ViewerSketch sketch(SKETCH_CONFIG, TELEMETRY_CONFIG, SITE_OPTIONS);

// Latest received ItemDetected telemetry state.
bool itemDetected = false;
bool telemetryReceived = false;

// Configurable settings persisted in Preferences (NVS).
uint8_t brightnessPct = DEFAULT_BRIGHTNESS_PCT;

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
/// Loads persisted brightness setting from Preferences (NVS), falling back to default
/// for any missing or out-of-range value.
/// </summary>
///
void loadSettings()
{
   sketch.arduino.preferences.begin(PREFERENCES_NAMESPACE, true);
   uint8_t savedBrightness = sketch.arduino.preferences.getUChar(BRIGHTNESS_PREF_KEY, DEFAULT_BRIGHTNESS_PCT);
   sketch.arduino.preferences.end();

   if (savedBrightness >= MIN_BRIGHTNESS_PCT && savedBrightness <= MAX_BRIGHTNESS_PCT)
   {
      brightnessPct = savedBrightness;
   }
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
/// Handles sketch-specific light and PWM brightness commands registered via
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
          << ", brightness = " << static_cast<uint16_t>(brightnessPct) << "%";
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
}
