//
// Power Publisher
//
// Measures real AC power (Watts) and RMS current (Amps) across up to 16 split-core current
// transformer (CT) sensors alongside live AC line voltage from a ZMPT101B sensor, with
// automatic quadrature phase compensation and bidirectional polarity on Solar* circuits
// (positive when generating, negative for nighttime standby draw). Supports split-phase
// "<Prefix>Red" / "<Prefix>Black" / "<Prefix>White" panel triplets: when one hot leg and
// White neutral are clamped, the missing hot leg's current and power are synthesized and
// derived automatically; "*White" neutral channels are shown on the display but excluded
// from WebSocket telemetry. Same-unit "<Prefix>Red" + "<Prefix>Black" pairs (including
// derived legs) remain visible individually on the display and in GetReadings, and are
// combined automatically into a single "<Prefix>" telemetry topic. Displays live line
// voltage (V) and per-channel real power (W),
// RMS current (A), circuit voltage (120/240 V), or CT type on the touch display (tapping
// the display cycles between W, A, V, and CT type; tapping live line voltage calibrates or
// resets vScale; dimming to 5% brightness after 5 minutes idle, reverting all screens to
// the main Watts view after 10 minutes idle, and restoring 50% brightness on touch or
// sensor plug/unplug) and publishes per-channel power readings over WebSocket telemetry to
// canonical structured topics <Site>/Power/<Location>/<Item>/Power (declaring site,
// location, and group="Power" in hello, with item=<circuit>, quantity="Power", unit="W").
//
// DeviceServer Get reports each CT preset as ct1..ct16 (or custom for a custom
// calibration). Set ct1 100SC selects a preset by name and applies it immediately.
// Changing a circuit or device location removes obsolete telemetry topics and registers
// the current names. Telemetry publishing can be paused and resumed from the main display
// or via Set telemetry=on|off. Tap the location to edit it and select an optional
// display-only unit number (1-6 or None, also configurable via Set unit=1..6|none);
// the unit does not affect telemetry. The display backlight can also be queried or set
// remotely via the Wake and Backlight [on|dim|off|0-100] commands.
//
// Mux + ESP32-P4 ADC1 + ZMPT101B wiring (Waveshare ESP32-P4 4.3" Touch LCD, 40-pin header):
//     P4 Pin / GPIO   Wire color   PCB connection
//     -------------   ----------   -----------------------------------------------------------
//     GPIO2           purple       74HC4067 S0
//     GPIO3           orange       74HC4067 S1
//     GPIO4           brown        74HC4067 S2
//     GPIO28          white        74HC4067 S3
//     GPIO22          green        74HC4067 SIG (+ 470k-1M pull-down to GND for unplug detect)
//     GPIO21          blue         ZMPT101B OUT (direct; optional 470k-1M pull-down to GND)
//     5V              red          LM2596HV OUT+ (pre-adjusted to 5.00V DC before connecting)
//     3V3             red          74HC4067 VCC, ZMPT101B VCC, top 10k leg of 1.65V bias
//     GND             black        LM2596HV OUT-, 74HC4067 GND & EN, ZMPT101B GND, bottom 10k
//                                  leg + 10uF (-) cap of 1.65V bias, pull-down resistor(s)
//   On PCB: 9V AC wall-wart feeds LM2596HV AC input and ZMPT101B AC terminals in parallel.
//   CT S2 returns tie to the 1.65V bias node; CT S1 signals go to 74HC4067 C15..C0
//   (circuit 1 = C15 down to circuit 16 = C0; 20A option uses CORE_40A for 20A:25mA SCT006
//   + 20 ohm burden).
//

#include <Arduino.h>
#include <Preferences.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <sstream>
#include <string>
#include <vector>

#define SOUNDS_CUSTOM
#define TEXT_SIZE_2
#define TEXT_SIZE_3
#define TEXT_SIZE_4
#define TEXT_SIZE_5
#include "ArduinoBoard.h"

#ifndef ARDUINO_WAVESHARE_ESP32P4_TOUCH_LCD_43
#error "This sketch requires the Waveshare ESP32-P4 4.3 Touch LCD board."
#include "WrongBoard.h"
#endif

#include "CT_Calibration.h"
#include "DisplayValue.h"
#include "Format.h"
#include "LibraryVersion.h"
#include "MuxAdcPowerSensor.h"
#include "SerialTable.h"
#include "Timer.h"
#include "WiFiSettings.h"
#include "PublisherSketch.h"

const auto VERSION = MakeVersion("1.18");
constexpr auto SKETCH_NAME = "Power_Publisher";
constexpr auto PREF_NAMESPACE = SKETCH_NAME;
constexpr auto LEGACY_PREF_NAMESPACE = "ConsMeter";

// ----------- 16-Channel Configuration
constexpr size_t NUM_CT_INPUTS = PowerSensorBase::MAX_CHANNELS;
constexpr size_t MAX_LOCATION_LENGTH = 32;

constexpr uint8_t PIN_MUX_S0 = 2;
constexpr uint8_t PIN_MUX_S1 = 3;
constexpr uint8_t PIN_MUX_S2 = 4;
constexpr uint8_t PIN_MUX_S3 = 28;
constexpr uint8_t PIN_MUX_SIG = 22;
constexpr uint8_t PIN_AC_VOLTAGE = 21;

using CTCalibration::CT_TYPE_TABLE;
constexpr size_t NUM_AMP_OPTIONS = CTCalibration::NUM_CT_TYPES;
constexpr uint8_t CUSTOM_CT_TYPE_INDEX = 0xFF;
constexpr uint8_t DEFAULT_CT_TYPE_INDEX = 0; // 20SC
constexpr float DEFAULT_CT_AMPS = CT_TYPE_TABLE[DEFAULT_CT_TYPE_INDEX].ampsPerVolt;

// Display and listing order of CT_TYPE_TABLE indices (100R after 100SC). Kept separate from
// CT_TYPE_TABLE so saved NVS preset indices on deployed boards remain valid.
static_assert(NUM_AMP_OPTIONS == 5, "Update CT_TYPE_LIST_ORDER when NUM_CT_TYPES changes");
constexpr std::array<size_t, NUM_AMP_OPTIONS> CT_TYPE_LIST_ORDER = {
   0, // 20SC
   1, // 30SC
   3, // 100SC
   2, // 100R
   4, // 100NH
};

constexpr std::array<const char*, NUM_CT_INPUTS> PREF_KEY_CT_LOCATION = {
   "loc1", "loc2",  "loc3",  "loc4",  "loc5",  "loc6",  "loc7",  "loc8",
   "loc9", "loc10", "loc11", "loc12", "loc13", "loc14", "loc15", "loc16",
};

constexpr std::array<const char*, NUM_CT_INPUTS> PREF_KEY_CT_AMPS = {
   "amps1", "amps2",  "amps3",  "amps4",  "amps5",  "amps6",  "amps7",  "amps8",
   "amps9", "amps10", "amps11", "amps12", "amps13", "amps14", "amps15", "amps16",
};
constexpr std::array<const char*, NUM_CT_INPUTS> PREF_KEY_CT_TYPE = {
   "ctType1", "ctType2",  "ctType3",  "ctType4",  "ctType5",  "ctType6",  "ctType7",  "ctType8",
   "ctType9", "ctType10", "ctType11", "ctType12", "ctType13", "ctType14", "ctType15", "ctType16",
};
constexpr std::array<const char*, NUM_CT_INPUTS> PREF_KEY_CT_240V = {
   "v240_1", "v240_2",  "v240_3",  "v240_4",  "v240_5",  "v240_6",  "v240_7",  "v240_8",
   "v240_9", "v240_10", "v240_11", "v240_12", "v240_13", "v240_14", "v240_15", "v240_16",
};
constexpr std::array<const char*, NUM_CT_INPUTS> PREF_KEY_CH_PHASE_DEG = {
   "phDeg1", "phDeg2",  "phDeg3",  "phDeg4",  "phDeg5",  "phDeg6",  "phDeg7",  "phDeg8",
   "phDeg9", "phDeg10", "phDeg11", "phDeg12", "phDeg13", "phDeg14", "phDeg15", "phDeg16",
};
constexpr std::array<const char*, NUM_CT_INPUTS> PREF_KEY_CH_PHASE_MODE = {
   "phMod1", "phMod2",  "phMod3",  "phMod4",  "phMod5",  "phMod6",  "phMod7",  "phMod8",
   "phMod9", "phMod10", "phMod11", "phMod12", "phMod13", "phMod14", "phMod15", "phMod16",
};
constexpr std::array<const char*, NUM_CT_INPUTS> PREF_KEY_CH_POLARITY = {
   "chPol1", "chPol2",  "chPol3",  "chPol4",  "chPol5",  "chPol6",  "chPol7",  "chPol8",
   "chPol9", "chPol10", "chPol11", "chPol12", "chPol13", "chPol14", "chPol15", "chPol16",
};
constexpr auto PREF_KEY_VOLTAGE_SCALE = "vScale";
constexpr auto PREF_KEY_BOARD_PHASE_DEG = "phBoard";
constexpr auto PREF_KEY_BOARD_PHASE_MODE = "phMode";
constexpr auto PREF_KEY_TELEMETRY_ENABLED = "telEn";
constexpr auto PREF_KEY_DEVICE_UNIT = "deviceUnit";
constexpr uint8_t NUM_DEVICE_UNITS = 6;

constexpr uint32_t MS_PER_MINUTE = 60UL * 1000UL;
constexpr uint16_t DISPLAY_UPDATE_INTERVAL_MS = 200; // 5 updates per second
constexpr uint16_t AUTO_CAL_SAVE_INTERVAL_M = 30;    // Throttle gradual phase-drift NVS saves to 30 minutes
constexpr uint16_t CIRCUIT_VOLTAGE_120V = 120;
constexpr uint16_t CIRCUIT_VOLTAGE_240V = 240;

// ----------- Telemetry Configuration
constexpr uint8_t POWER_DECIMALS = 0;
constexpr uint16_t TELEMETRY_PUBLISH_INTERVAL_MS = DISPLAY_UPDATE_INTERVAL_MS;

// ----------- Display Layout
constexpr uint8_t HEADER_SIZE = DEFAULT_HEADING_SIZE;
constexpr uint8_t TABLE_TEXT_SIZE = DEFAULT_TEXT_SIZE;
constexpr uint8_t FOOTER_SIZE = DEFAULT_FOOTER_SIZE;
constexpr size_t LOCATION_COL_WIDTH = 23;

constexpr std::array<const char*, NUM_CT_INPUTS> DEFAULT_CHANNEL_NAMES = {
   "1", "2",  "3",  "4",  "5",  "6",  "7",  "8",
   "9", "10", "11", "12", "13", "14", "15", "16",
};

///
/// <summary>
/// Identifies which channel group provides the primary telemetry topic.
/// </summary>
///
enum class PrimaryTopicKind : uint8_t
{
   NONE = 0,
   CHANNEL = 1,
   COMBINED = 2,
   DERIVED = 3,
};

std::array<char[MAX_LOCATION_LENGTH], NUM_CT_INPUTS> ctLocations = {};
std::array<float, NUM_CT_INPUTS> ctAmps = {};
std::array<uint8_t, NUM_CT_INPUTS> ctTypeIndices = {};
std::array<bool, NUM_CT_INPUTS> ct240V = {};
std::array<TelemetryTopicHandle, NUM_CT_INPUTS> channelTopics = {};
std::array<TelemetryTopicHandle, PowerSensorBase::MAX_DERIVED_CHANNELS> derivedPowerTopics = {};
std::array<TelemetryTopicHandle, PowerSensorBase::MAX_COMBINED_CHANNELS> combinedPowerTopics = {};
PrimaryTopicKind primaryTelemetryKind = PrimaryTopicKind::NONE;
size_t primaryTelemetryIndex = 0;
bool telemetryTopicsResolved = false;
bool telemetryEnabled = true;
uint8_t deviceUnit = 0;
std::array<PowerSensorBase::ChannelConfig, NUM_CT_INPUTS> initialChannelConfig = {
   PowerSensorBase::ChannelConfig{ "1",  DEFAULT_CT_AMPS },
   PowerSensorBase::ChannelConfig{ "2",  DEFAULT_CT_AMPS },
   PowerSensorBase::ChannelConfig{ "3",  DEFAULT_CT_AMPS },
   PowerSensorBase::ChannelConfig{ "4",  DEFAULT_CT_AMPS },
   PowerSensorBase::ChannelConfig{ "5",  DEFAULT_CT_AMPS },
   PowerSensorBase::ChannelConfig{ "6",  DEFAULT_CT_AMPS },
   PowerSensorBase::ChannelConfig{ "7",  DEFAULT_CT_AMPS },
   PowerSensorBase::ChannelConfig{ "8",  DEFAULT_CT_AMPS },
   PowerSensorBase::ChannelConfig{ "9",  DEFAULT_CT_AMPS },
   PowerSensorBase::ChannelConfig{ "10", DEFAULT_CT_AMPS },
   PowerSensorBase::ChannelConfig{ "11", DEFAULT_CT_AMPS },
   PowerSensorBase::ChannelConfig{ "12", DEFAULT_CT_AMPS },
   PowerSensorBase::ChannelConfig{ "13", DEFAULT_CT_AMPS },
   PowerSensorBase::ChannelConfig{ "14", DEFAULT_CT_AMPS },
   PowerSensorBase::ChannelConfig{ "15", DEFAULT_CT_AMPS },
   PowerSensorBase::ChannelConfig{ "16", DEFAULT_CT_AMPS },
};
MuxAdcPowerSensor powerSensor(
   PIN_MUX_S0,
   PIN_MUX_S1,
   PIN_MUX_S2,
   PIN_MUX_S3,
   PIN_MUX_SIG,
   PIN_AC_VOLTAGE,
   initialChannelConfig.data());

size_t interactivePromptIndex = 0;
void sendNextLocationPrompt();
void sendNextAmpsPrompt();
void sendSingleChannelLocationPrompt();
void sendSingleChannelAmpsPrompt();
void sendSingleChannelVoltagePrompt();

TelemetryConfig TELEMETRY_CONFIG = {
   .group = TelemetryGroups::POWER,
   .decimals = POWER_DECIMALS,
   .unit = TelemetryUnits::WATTS,
   .description = "Electrical power for this circuit",
   .publishIntervalMs = TELEMETRY_PUBLISH_INTERVAL_MS,
};

// Full-speed CPU (360/400 MHz) when the display is awake for responsive UI rendering;
// half-speed CPU (180/200 MHz) when dimmed reduces heat while keeping MEM_CLK and SYS_CLK
// at full speed for MIPI-DSI PSRAM refresh, 1 kHz ADC sampling, and SDIO WiFi (90/100 MHz
// halves the bus clocks).
#ifdef CONFIG_ESP32P4_SELECTS_REV_LESS_V3
constexpr uint16_t CPU_FULL_FREQUENCY_MHZ = 360;
constexpr uint16_t CPU_DIM_FREQUENCY_MHZ = 180;
#else
constexpr uint16_t CPU_FULL_FREQUENCY_MHZ = 400;
constexpr uint16_t CPU_DIM_FREQUENCY_MHZ = 200;
#endif

SketchConfig PUBLISHER_CONFIG = {
   .sketchName = SKETCH_NAME,
   .version = VERSION,
   .preferencesNamespace = PREF_NAMESPACE,
   .cpuFrequencyMhz = CPU_DIM_FREQUENCY_MHZ,
   .enableOTA = true,
};

PublisherSketch sketch(PUBLISHER_CONFIG, TELEMETRY_CONFIG);

///
/// <summary>
/// Returns the live power reading in Watts for whichever topic is currently selected as
/// the primary telemetry value source.
/// </summary>
/// <returns>Primary topic power in Watts, or NAN when no telemetry topics are configured.</returns>
///
float getPrimaryTelemetryWatts()
{
   if (primaryTelemetryKind == PrimaryTopicKind::CHANNEL)
   {
      return powerSensor.watts(primaryTelemetryIndex);
   }
   if (primaryTelemetryKind == PrimaryTopicKind::COMBINED)
   {
      return powerSensor.combinedWatts(primaryTelemetryIndex);
   }
   if (primaryTelemetryKind == PrimaryTopicKind::DERIVED)
   {
      return powerSensor.derivedWatts(primaryTelemetryIndex);
   }
   return NAN;
}

///
/// <summary>
/// Returns the telemetry topic handle responsible for publishing the specified physical CT
/// channel (its combined "&lt;Prefix&gt;" topic when paired as Red+Black, or its standalone
/// channel topic).
/// </summary>
/// <param name="channel">Physical CT channel index (0 to NUM_CT_INPUTS - 1).</param>
/// <returns>Active telemetry topic handle, or an invalid handle if unpublished.</returns>
///
TelemetryTopicHandle topicHandleForChannel(size_t channel)
{
   ASSERT(channel < NUM_CT_INPUTS);

   int combinedIdx = powerSensor.combinedIndexForChannel(channel);
   if (combinedIdx >= 0)
   {
      return combinedPowerTopics[static_cast<size_t>(combinedIdx)];
   }
   return channelTopics[channel];
}

///
/// <summary>
/// Returns the telemetry topic handle responsible for publishing the specified virtual
/// derived channel (its combined "&lt;Prefix&gt;" topic when paired with its sibling hot leg,
/// or its standalone derived topic).
/// </summary>
/// <param name="derivedIndex">Virtual derived channel index.</param>
/// <returns>Active telemetry topic handle, or an invalid handle if unpublished.</returns>
///
TelemetryTopicHandle topicHandleForDerivedChannel(size_t derivedIndex)
{
   ASSERT(derivedIndex < PowerSensorBase::MAX_DERIVED_CHANNELS);

   int combinedIdx = powerSensor.combinedIndexForDerived(derivedIndex);
   if (combinedIdx >= 0)
   {
      return combinedPowerTopics[static_cast<size_t>(combinedIdx)];
   }
   return derivedPowerTopics[derivedIndex];
}

///
/// <summary>
/// Rebuilds the telemetry topic handles for each standalone configured non-neutral CT
/// (excluding "*White" neutral channels and legs belonging to a same-unit Red+Black pair),
/// registers a single combined "&lt;Prefix&gt;" topic for each same-unit "&lt;Prefix&gt;Red"
/// + "&lt;Prefix&gt;Black" pair (including derived legs), registers any unpaired virtual
/// derived channels, removes obsolete topics, and updates the active TelemetryPublisher
/// primary topic immediately if running.
/// </summary>
///
void refreshTelemetryTopics()
{
   std::vector<TelemetryTopicHandle> oldHandles;
   if (sketch.client() != nullptr)
   {
      oldHandles = sketch.client()->getTopicHandles();
   }

   std::vector<TelemetryTopicHandle> newHandles;
   std::string deviceLocation = sketch.location().c_str();

   primaryTelemetryKind = PrimaryTopicKind::NONE;
   primaryTelemetryIndex = 0;

   for (size_t i = 0; i < NUM_CT_INPUTS; i++)
   {
      if (ctLocations[i][0] != '\0' &&
          !powerSensor.isWhiteChannel(i) &&
          !powerSensor.isCombinedChannel(i))
      {
         if (primaryTelemetryKind == PrimaryTopicKind::NONE)
         {
            primaryTelemetryKind = PrimaryTopicKind::CHANNEL;
            primaryTelemetryIndex = i;
         }

         if (telemetryEnabled && telemetryTopicsResolved)
         {
            channelTopics[i] = sketch.createTopic(TelemetryTopicMetadata{
               .location = deviceLocation,
               .item = ctLocations[i],
               .quantity = TelemetryQuantities::POWER,
               .unit = TelemetryUnits::WATTS,
               .description = "Electrical power for this circuit",
               .decimals = POWER_DECIMALS,
            });
            newHandles.push_back(channelTopics[i]);
         }
         else
         {
            channelTopics[i] = {};
         }
      }
      else
      {
         channelTopics[i] = {};
      }
   }

   size_t numCombined = powerSensor.combinedChannelCount();
   for (size_t c = 0; c < PowerSensorBase::MAX_COMBINED_CHANNELS; c++)
   {
      if (c < numCombined && powerSensor.combinedChannelName(c)[0] != '\0')
      {
         if (primaryTelemetryKind == PrimaryTopicKind::NONE)
         {
            primaryTelemetryKind = PrimaryTopicKind::COMBINED;
            primaryTelemetryIndex = c;
         }

         if (telemetryEnabled && telemetryTopicsResolved)
         {
            combinedPowerTopics[c] = sketch.createTopic(TelemetryTopicMetadata{
               .location = deviceLocation,
               .item = powerSensor.combinedChannelName(c),
               .quantity = TelemetryQuantities::POWER,
               .unit = TelemetryUnits::WATTS,
               .description = "Electrical power for this circuit",
               .decimals = POWER_DECIMALS,
            });
            newHandles.push_back(combinedPowerTopics[c]);
         }
         else
         {
            combinedPowerTopics[c] = {};
         }
      }
      else
      {
         combinedPowerTopics[c] = {};
      }
   }

   size_t numDerived = powerSensor.derivedChannelCount();
   for (size_t d = 0; d < PowerSensorBase::MAX_DERIVED_CHANNELS; d++)
   {
      if (d < numDerived &&
          !powerSensor.isDerivedCombined(d) &&
          powerSensor.derivedChannelName(d)[0] != '\0')
      {
         if (primaryTelemetryKind == PrimaryTopicKind::NONE)
         {
            primaryTelemetryKind = PrimaryTopicKind::DERIVED;
            primaryTelemetryIndex = d;
         }

         if (telemetryEnabled && telemetryTopicsResolved)
         {
            derivedPowerTopics[d] = sketch.createTopic(TelemetryTopicMetadata{
               .location = deviceLocation,
               .item = powerSensor.derivedChannelName(d),
               .quantity = TelemetryQuantities::POWER,
               .unit = TelemetryUnits::WATTS,
               .description = "Electrical power for this circuit",
               .decimals = POWER_DECIMALS,
            });
            newHandles.push_back(derivedPowerTopics[d]);
         }
         else
         {
            derivedPowerTopics[d] = {};
         }
      }
      else
      {
         derivedPowerTopics[d] = {};
      }
   }

   if (telemetryEnabled)
   {
      if (sketch.client() != nullptr)
      {
         for (TelemetryTopicHandle handle : oldHandles)
         {
            bool stillExists = std::any_of(newHandles.begin(), newHandles.end(), [handle](TelemetryTopicHandle candidate)
            {
               return candidate == handle;
            });
            if (!stillExists)
            {
               sketch.removeTopic(handle);
            }
         }
      }

      TelemetryTopicHandle primaryHandle = {};
      if (primaryTelemetryKind == PrimaryTopicKind::CHANNEL)
      {
         primaryHandle = channelTopics[primaryTelemetryIndex];
      }
      else if (primaryTelemetryKind == PrimaryTopicKind::COMBINED)
      {
         primaryHandle = combinedPowerTopics[primaryTelemetryIndex];
      }
      else if (primaryTelemetryKind == PrimaryTopicKind::DERIVED)
      {
         primaryHandle = derivedPowerTopics[primaryTelemetryIndex];
      }

      sketch.setPrimaryTopic(primaryHandle);
   }
}

bool importingConfig = false;

///
/// <summary>
/// Updates all physical CT channels on powerSensor so every channel is continuously sampled
/// for connection status, RMS current, and real power regardless of whether a location string
/// is assigned.
/// </summary>
///
void applyChannelConfigToSensor()
{
   for (size_t i = 0; i < NUM_CT_INPUTS; i++)
   {
      const char* name = ctLocations[i][0] != '\0' ? ctLocations[i] : DEFAULT_CHANNEL_NAMES[i];
      powerSensor.setChannelName(i, name);
      powerSensor.setCoreRating(ctAmps[i], i);
      powerSensor.setChannelPhaseOffsetDeg(i, ctTypeIndices[i] < NUM_AMP_OPTIONS ? CT_TYPE_TABLE[ctTypeIndices[i]].phaseOffsetDeg : 0.0f);
      powerSensor.setChannel240V(i, ct240V[i]);
   }

   if (!importingConfig)
   {
      refreshTelemetryTopics();
   }
}

///
/// <summary>
/// Removes a key from an open Preferences namespace if it exists.
/// </summary>
/// <param name="prefs">Open read-write Preferences instance.</param>
/// <param name="key">Key name to remove.</param>
///
void removePrefKeyIfPresent(Preferences* prefs, const char* key)
{
   ASSERT(prefs != nullptr);
   ASSERT(key != nullptr);

   if (prefs->isKey(key))
   {
      prefs->remove(key);
   }
}

///
/// <summary>
/// Clears a single CT channel's runtime settings and persisted Preferences keys back to defaults.
/// </summary>
/// <param name="prefs">Open read-write Preferences instance.</param>
/// <param name="inputIndex">Channel index (0 to 15).</param>
///
void resetChannelToDefaultsInPrefs(Preferences* prefs, size_t inputIndex)
{
   ASSERT(prefs != nullptr);
   ASSERT(inputIndex < NUM_CT_INPUTS);

   powerSensor.resetChannelAutoCalibration(inputIndex);

   ctLocations[inputIndex][0] = '\0';
   ctAmps[inputIndex] = DEFAULT_CT_AMPS;
   ctTypeIndices[inputIndex] = DEFAULT_CT_TYPE_INDEX;
   ct240V[inputIndex] = false;

   removePrefKeyIfPresent(prefs, PREF_KEY_CT_LOCATION[inputIndex]);
   removePrefKeyIfPresent(prefs, PREF_KEY_CT_AMPS[inputIndex]);
   removePrefKeyIfPresent(prefs, PREF_KEY_CT_TYPE[inputIndex]);
   removePrefKeyIfPresent(prefs, PREF_KEY_CT_240V[inputIndex]);
   removePrefKeyIfPresent(prefs, PREF_KEY_CH_PHASE_DEG[inputIndex]);
   removePrefKeyIfPresent(prefs, PREF_KEY_CH_PHASE_MODE[inputIndex]);
   removePrefKeyIfPresent(prefs, PREF_KEY_CH_POLARITY[inputIndex]);
}

///
/// <summary>
/// Finds the CT_TYPE_TABLE index matching an Amps-per-Volt calibration scale, or
/// CUSTOM_CT_TYPE_INDEX if no preset matches.
/// </summary>
/// <param name="ampsPerVolt">Calibration scale in Amps per 1.0V RMS.</param>
/// <returns>Matching CT_TYPE_TABLE index, or CUSTOM_CT_TYPE_INDEX.</returns>
///
uint8_t findCtTypeIndexForAmps(float ampsPerVolt)
{
   for (size_t type = 0; type < NUM_AMP_OPTIONS; type++)
   {
      if (std::fabs(CT_TYPE_TABLE[type].ampsPerVolt - ampsPerVolt) < 0.01f)
      {
         return static_cast<uint8_t>(type);
      }
   }

   return CUSTOM_CT_TYPE_INDEX;
}

///
/// <summary>
/// Returns the display label for a channel's configured CT preset (or "custom").
/// </summary>
/// <param name="inputIndex">Channel index (0 to 15).</param>
/// <returns>Preset display name or "custom".</returns>
///
const char* ctTypeNameForChannel(size_t inputIndex)
{
   ASSERT(inputIndex < NUM_CT_INPUTS);

   return ctTypeIndices[inputIndex] < NUM_AMP_OPTIONS
      ? CT_TYPE_TABLE[ctTypeIndices[inputIndex]].displayName
      : "custom";
}

Timer autoCalSaveTimer(AUTO_CAL_SAVE_INTERVAL_M * MS_PER_MINUTE);

///
/// <summary>
/// Persists auto-learned voltage-to-CT phase shift and solar channel polarities in Preferences.
/// </summary>
///
void saveAutoCalibration()
{
   if (importingConfig)
   {
      return;
   }

   Preferences prefs;
   prefs.begin(PREF_NAMESPACE, false);
   prefs.putFloat(PREF_KEY_BOARD_PHASE_DEG, powerSensor.phaseShiftDeg());
   prefs.putUChar(PREF_KEY_BOARD_PHASE_MODE, static_cast<uint8_t>(powerSensor.boardPhaseCalMode()));

   for (size_t i = 0; i < NUM_CT_INPUTS; i++)
   {
      if (powerSensor.isSolarChannel(i))
      {
         prefs.putFloat(PREF_KEY_CH_PHASE_DEG[i], powerSensor.channelPhaseShiftDeg(i));
         prefs.putUChar(PREF_KEY_CH_PHASE_MODE[i], static_cast<uint8_t>(powerSensor.solarChannelCalMode(i)));
         prefs.putChar(PREF_KEY_CH_POLARITY[i], powerSensor.channelPolarity(i));
      }
      else if (powerSensor.isWhiteChannel(i))
      {
         removePrefKeyIfPresent(&prefs, PREF_KEY_CH_PHASE_DEG[i]);
         removePrefKeyIfPresent(&prefs, PREF_KEY_CH_PHASE_MODE[i]);
         prefs.putChar(PREF_KEY_CH_POLARITY[i], powerSensor.channelPolarity(i));
      }
      else
      {
         removePrefKeyIfPresent(&prefs, PREF_KEY_CH_PHASE_DEG[i]);
         removePrefKeyIfPresent(&prefs, PREF_KEY_CH_PHASE_MODE[i]);
         removePrefKeyIfPresent(&prefs, PREF_KEY_CH_POLARITY[i]);
      }
   }

   prefs.end();
   powerSensor.markCalibrationSaved();
   autoCalSaveTimer.reset();
}

///
/// <summary>
/// Migrates saved channel names, CT ratings, voltage calibration, and auto-learned phase/polarity
/// settings from the legacy "ConsMeter" Preferences namespace into "Power_Publisher" on first boot
/// after renaming the sketch.
/// </summary>
///
void migrateLegacyPreferencesIfNeeded()
{
   Preferences currentPrefs;
   if (currentPrefs.begin(PREF_NAMESPACE, true))
   {
      bool hasSaved = currentPrefs.isKey(PREF_KEY_VOLTAGE_SCALE) ||
                      currentPrefs.isKey(PREF_KEY_BOARD_PHASE_MODE);
      for (size_t i = 0; i < NUM_CT_INPUTS && !hasSaved; i++)
      {
         hasSaved = currentPrefs.isKey(PREF_KEY_CT_LOCATION[i]) ||
                    currentPrefs.isKey(PREF_KEY_CT_AMPS[i]);
      }
      currentPrefs.end();
      if (hasSaved)
      {
         return;
      }
   }

   Preferences legacyPrefs;
   if (!legacyPrefs.begin(LEGACY_PREF_NAMESPACE, true))
   {
      return;
   }

   Preferences dstPrefs;
   if (dstPrefs.begin(PREF_NAMESPACE, false))
   {
      if (legacyPrefs.isKey(PREF_KEY_VOLTAGE_SCALE))
      {
         dstPrefs.putFloat(PREF_KEY_VOLTAGE_SCALE, legacyPrefs.getFloat(PREF_KEY_VOLTAGE_SCALE));
      }
      if (legacyPrefs.isKey(PREF_KEY_BOARD_PHASE_DEG))
      {
         dstPrefs.putFloat(PREF_KEY_BOARD_PHASE_DEG, legacyPrefs.getFloat(PREF_KEY_BOARD_PHASE_DEG));
      }
      if (legacyPrefs.isKey(PREF_KEY_BOARD_PHASE_MODE))
      {
         dstPrefs.putUChar(PREF_KEY_BOARD_PHASE_MODE, legacyPrefs.getUChar(PREF_KEY_BOARD_PHASE_MODE));
      }

      for (size_t i = 0; i < NUM_CT_INPUTS; i++)
      {
         if (legacyPrefs.isKey(PREF_KEY_CT_LOCATION[i]))
         {
            dstPrefs.putString(PREF_KEY_CT_LOCATION[i], legacyPrefs.getString(PREF_KEY_CT_LOCATION[i]));
         }
         if (legacyPrefs.isKey(PREF_KEY_CT_AMPS[i]))
         {
            dstPrefs.putFloat(PREF_KEY_CT_AMPS[i], legacyPrefs.getFloat(PREF_KEY_CT_AMPS[i]));
         }
         if (legacyPrefs.isKey(PREF_KEY_CH_PHASE_DEG[i]))
         {
            dstPrefs.putFloat(PREF_KEY_CH_PHASE_DEG[i], legacyPrefs.getFloat(PREF_KEY_CH_PHASE_DEG[i]));
         }
         if (legacyPrefs.isKey(PREF_KEY_CH_PHASE_MODE[i]))
         {
            dstPrefs.putUChar(PREF_KEY_CH_PHASE_MODE[i], legacyPrefs.getUChar(PREF_KEY_CH_PHASE_MODE[i]));
         }
         if (legacyPrefs.isKey(PREF_KEY_CH_POLARITY[i]))
         {
            dstPrefs.putChar(PREF_KEY_CH_POLARITY[i], legacyPrefs.getChar(PREF_KEY_CH_POLARITY[i]));
         }
      }

      dstPrefs.end();
   }

   legacyPrefs.end();
}

///
/// <summary>
/// Loads persisted per-input locations, CT current ratings, AC voltage calibration scale,
/// and auto-learned phase/solar polarity from Preferences and configures powerSensor.
/// </summary>
///
void loadChannelConfig()
{
   migrateLegacyPreferencesIfNeeded();

   Preferences prefs;
   bool hasPrefs = prefs.begin(PREF_NAMESPACE, true);
   deviceUnit = hasPrefs ? prefs.getUChar(PREF_KEY_DEVICE_UNIT, 0) : 0;
   if (deviceUnit > NUM_DEVICE_UNITS)
   {
      Serial.println("Invalid saved device unit; using none.");
      deviceUnit = 0;
   }

   for (size_t i = 0; i < NUM_CT_INPUTS; i++)
   {
      String savedLoc = (hasPrefs && prefs.isKey(PREF_KEY_CT_LOCATION[i]))
         ? prefs.getString(PREF_KEY_CT_LOCATION[i], "")
         : String("");
      strlcpy(ctLocations[i], savedLoc.c_str(), sizeof(ctLocations[i]));

      float savedAmps = (hasPrefs && prefs.isKey(PREF_KEY_CT_AMPS[i]))
         ? prefs.getFloat(PREF_KEY_CT_AMPS[i], DEFAULT_CT_AMPS)
         : DEFAULT_CT_AMPS;
      ctAmps[i] = savedAmps > 0.0f ? savedAmps : DEFAULT_CT_AMPS;
      ctTypeIndices[i] = CUSTOM_CT_TYPE_INDEX;
      if (hasPrefs && prefs.isKey(PREF_KEY_CT_TYPE[i]))
      {
         uint8_t savedType = prefs.getUChar(PREF_KEY_CT_TYPE[i], CUSTOM_CT_TYPE_INDEX);
         if (savedType < NUM_AMP_OPTIONS)
         {
            ctTypeIndices[i] = savedType;
            ctAmps[i] = CT_TYPE_TABLE[savedType].ampsPerVolt;
         }
      }
      if (ctTypeIndices[i] == CUSTOM_CT_TYPE_INDEX)
      {
         ctTypeIndices[i] = findCtTypeIndexForAmps(ctAmps[i]);
      }

      ct240V[i] = (hasPrefs && prefs.isKey(PREF_KEY_CT_240V[i]))
         ? prefs.getBool(PREF_KEY_CT_240V[i], false)
         : false;
   }

   if (hasPrefs && prefs.isKey(PREF_KEY_VOLTAGE_SCALE))
   {
      float savedVScale = prefs.getFloat(PREF_KEY_VOLTAGE_SCALE, MuxAdcPowerSensor::DEFAULT_VOLTAGE_SCALE);
      if (savedVScale > 0.0f)
      {
         powerSensor.setVoltageScale(savedVScale);
      }
   }

   telemetryEnabled = (hasPrefs && prefs.isKey(PREF_KEY_TELEMETRY_ENABLED))
      ? prefs.getBool(PREF_KEY_TELEMETRY_ENABLED, true)
      : true;
   sketch.setTelemetryEnabled(telemetryEnabled);

   applyChannelConfigToSensor();

   if (hasPrefs && prefs.isKey(PREF_KEY_BOARD_PHASE_DEG) && prefs.isKey(PREF_KEY_BOARD_PHASE_MODE))
   {
      float savedBoardPhase = prefs.getFloat(PREF_KEY_BOARD_PHASE_DEG, MuxAdcPowerSensor::DEFAULT_PHASE_SHIFT_DEG);
      uint8_t savedBoardModeRaw = prefs.getUChar(PREF_KEY_BOARD_PHASE_MODE, 0);
      MuxAdcPowerSensor::PhaseCalMode savedBoardMode = savedBoardModeRaw == 1
         ? MuxAdcPowerSensor::PhaseCalMode::NIGHT_AUTO
         : MuxAdcPowerSensor::PhaseCalMode::NOMINAL;
      powerSensor.restoreBoardPhaseCalibration(savedBoardPhase, savedBoardMode);
   }

   for (size_t i = 0; i < NUM_CT_INPUTS; i++)
   {
      if (!powerSensor.isSolarChannel(i) && !powerSensor.isWhiteChannel(i))
      {
         continue;
      }

      float savedChPhase = (hasPrefs && prefs.isKey(PREF_KEY_CH_PHASE_DEG[i]))
         ? prefs.getFloat(PREF_KEY_CH_PHASE_DEG[i], MuxAdcPowerSensor::DEFAULT_PHASE_SHIFT_DEG)
         : MuxAdcPowerSensor::DEFAULT_PHASE_SHIFT_DEG;
      uint8_t savedChModeRaw = (hasPrefs && prefs.isKey(PREF_KEY_CH_PHASE_MODE[i]))
         ? prefs.getUChar(PREF_KEY_CH_PHASE_MODE[i], 0)
         : 0;
      MuxAdcPowerSensor::PhaseCalMode savedChMode = savedChModeRaw == 1
         ? MuxAdcPowerSensor::PhaseCalMode::NIGHT_AUTO
         : MuxAdcPowerSensor::PhaseCalMode::NOMINAL;
      int8_t savedPolarity = (hasPrefs && prefs.isKey(PREF_KEY_CH_POLARITY[i]))
         ? prefs.getChar(PREF_KEY_CH_POLARITY[i], 0)
         : 0;
      powerSensor.restoreChannelAutoCalibration(i, savedChPhase, savedChMode, savedPolarity);
   }

   if (hasPrefs)
   {
      prefs.end();
   }
}

///
/// <summary>
/// Persists a single CT input's location string (empty string disables telemetry for that channel).
/// </summary>
/// <param name="inputIndex">Channel index (0 to 15).</param>
/// <param name="loc">Location string (or empty to disable).</param>
///
void saveCtLocation(size_t inputIndex, const char* loc)
{
   ASSERT(inputIndex < NUM_CT_INPUTS);
   ASSERT(loc != nullptr);

   bool changed = strcmp(ctLocations[inputIndex], loc) != 0;

   Preferences prefs;
   prefs.begin(PREF_NAMESPACE, false);
   prefs.putString(PREF_KEY_CT_LOCATION[inputIndex], loc);
   prefs.end();

   if (changed)
   {
      powerSensor.resetChannelAutoCalibration(inputIndex);
   }

   strlcpy(ctLocations[inputIndex], loc, sizeof(ctLocations[inputIndex]));
   applyChannelConfigToSensor();

   if (changed)
   {
      powerSensor.resetChannelAutoCalibration(inputIndex);
      saveAutoCalibration();
   }
}

///
/// <summary>
/// Converts a user-entered nominal CT amp rating (20, 30, 100) into its hardware
/// Amps-per-Volt scale, or passes custom calibration values through unchanged.
/// </summary>
/// <param name="enteredAmps">Nominal CT rating or custom Amps-per-Volt value.</param>
/// <returns>Calibration scale in Amps per 1.0V RMS.</returns>
///
float resolveCtAmpsPerVolt(float enteredAmps)
{
   for (const auto& option : CT_TYPE_TABLE)
   {
      if (std::fabs(enteredAmps - option.ratedAmps) < 0.05f)
      {
         return option.ampsPerVolt;
      }
   }

   return enteredAmps;
}

///
/// <summary>
/// Converts a stored Amps-per-Volt scale back to its nominal CT amp label (20, 30, 100)
/// for Get and shell prompts, or rounds custom calibration values to the nearest integer.
/// </summary>
/// <param name="ampsPerVolt">Stored Amps-per-Volt scale.</param>
/// <returns>Display integer current rating in Amps.</returns>
///
uint16_t displayAmpsForScale(float ampsPerVolt)
{
   for (const auto& option : CT_TYPE_TABLE)
   {
      if (std::fabs(ampsPerVolt - option.ampsPerVolt) < 0.5f)
      {
         return option.ratedAmps;
      }
   }

   return static_cast<uint16_t>(ampsPerVolt + 0.5f);
}

///
/// <summary>
/// Persists a single CT input's current rating (Amps per 1.0V RMS) in Preferences.
/// </summary>
/// <param name="inputIndex">Channel index (0 to 15).</param>
/// <param name="amps">Calibration scale in Amps per 1.0V RMS.</param>
///
void saveCtAmps(size_t inputIndex, float amps)
{
   ASSERT(inputIndex < NUM_CT_INPUTS);

   bool changed = std::fabs(ctAmps[inputIndex] - amps) >= 0.01f;
   uint8_t matchedType = findCtTypeIndexForAmps(amps);

   Preferences prefs;
   prefs.begin(PREF_NAMESPACE, false);
   prefs.putFloat(PREF_KEY_CT_AMPS[inputIndex], amps);
   prefs.putUChar(PREF_KEY_CT_TYPE[inputIndex], matchedType);
   prefs.end();

   ctAmps[inputIndex] = amps;
   ctTypeIndices[inputIndex] = matchedType;
   applyChannelConfigToSensor();

   if (changed)
   {
      powerSensor.resetChannelAutoCalibration(inputIndex);
      saveAutoCalibration();
   }
}

///
/// <summary>
/// Persists and applies one CT type table entry to a channel.
/// </summary>
/// <param name="inputIndex">Channel index (0 to 15).</param>
/// <param name="typeIndex">Index in CT_TYPE_TABLE.</param>
///
void saveCtPreset(size_t inputIndex, size_t typeIndex)
{
   ASSERT(inputIndex < NUM_CT_INPUTS);
   ASSERT(typeIndex < NUM_AMP_OPTIONS);

   bool changed = ctTypeIndices[inputIndex] != typeIndex;

   Preferences prefs;
   prefs.begin(PREF_NAMESPACE, false);
   prefs.putFloat(PREF_KEY_CT_AMPS[inputIndex], CT_TYPE_TABLE[typeIndex].ampsPerVolt);
   prefs.putUChar(PREF_KEY_CT_TYPE[inputIndex], static_cast<uint8_t>(typeIndex));
   prefs.end();

   ctAmps[inputIndex] = CT_TYPE_TABLE[typeIndex].ampsPerVolt;
   ctTypeIndices[inputIndex] = static_cast<uint8_t>(typeIndex);
   applyChannelConfigToSensor();

   if (changed)
   {
      powerSensor.resetChannelAutoCalibration(inputIndex);
      saveAutoCalibration();
   }
}

///
/// <summary>
/// Persists a single CT input's 120V/240V circuit voltage mode in Preferences and applies it immediately.
/// </summary>
/// <param name="inputIndex">Channel index (0 to 15).</param>
/// <param name="is240V">True for a single-CT 240V circuit (2x power scaling); false for 120V.</param>
///
void saveCt240V(size_t inputIndex, bool is240V)
{
   ASSERT(inputIndex < NUM_CT_INPUTS);

   Preferences prefs;
   prefs.begin(PREF_NAMESPACE, false);
   prefs.putBool(PREF_KEY_CT_240V[inputIndex], is240V);
   prefs.end();

   ct240V[inputIndex] = is240V;
   powerSensor.setChannel240V(inputIndex, is240V);
}

///
/// <summary>
/// Swaps the name, CT type/amp rating, and 120V/240V setting between two CT channels,
/// persists both channels in Preferences, and resets per-channel auto-calibration.
/// </summary>
/// <param name="indexA">First channel index (0 to 15).</param>
/// <param name="indexB">Second channel index (0 to 15).</param>
///
void swapChannels(size_t indexA, size_t indexB)
{
   if (indexA == indexB || indexA >= NUM_CT_INPUTS || indexB >= NUM_CT_INPUTS)
   {
      return;
   }

   powerSensor.resetChannelAutoCalibration(indexA);
   powerSensor.resetChannelAutoCalibration(indexB);

   std::array<char, MAX_LOCATION_LENGTH> tempLoc = {};
   strlcpy(tempLoc.data(), ctLocations[indexA], tempLoc.size());
   strlcpy(ctLocations[indexA], ctLocations[indexB], sizeof(ctLocations[indexA]));
   strlcpy(ctLocations[indexB], tempLoc.data(), sizeof(ctLocations[indexB]));
   std::swap(ctAmps[indexA], ctAmps[indexB]);
   std::swap(ctTypeIndices[indexA], ctTypeIndices[indexB]);
   std::swap(ct240V[indexA], ct240V[indexB]);

   Preferences prefs;
   prefs.begin(PREF_NAMESPACE, false);
   prefs.putString(PREF_KEY_CT_LOCATION[indexA], ctLocations[indexA]);
   prefs.putFloat(PREF_KEY_CT_AMPS[indexA], ctAmps[indexA]);
   prefs.putUChar(PREF_KEY_CT_TYPE[indexA], ctTypeIndices[indexA]);
   prefs.putBool(PREF_KEY_CT_240V[indexA], ct240V[indexA]);
   prefs.putString(PREF_KEY_CT_LOCATION[indexB], ctLocations[indexB]);
   prefs.putFloat(PREF_KEY_CT_AMPS[indexB], ctAmps[indexB]);
   prefs.putUChar(PREF_KEY_CT_TYPE[indexB], ctTypeIndices[indexB]);
   prefs.putBool(PREF_KEY_CT_240V[indexB], ct240V[indexB]);
   prefs.end();

   applyChannelConfigToSensor();

   powerSensor.resetChannelAutoCalibration(indexA);
   powerSensor.resetChannelAutoCalibration(indexB);
   saveAutoCalibration();
}

///
/// <summary>
/// Returns true if all user-configurable settings for a channel are currently at
/// their defaults (empty location, default 20SC CT type, and 120V mode).
/// </summary>
/// <param name="inputIndex">Channel index (0 to 15).</param>
/// <returns>True when the channel matches default settings; false otherwise.</returns>
///
bool isChannelAtDefaults(size_t inputIndex)
{
   if (inputIndex >= NUM_CT_INPUTS)
   {
      return true;
   }

   return ctLocations[inputIndex][0] == '\0' &&
          ctTypeIndices[inputIndex] == DEFAULT_CT_TYPE_INDEX &&
          !ct240V[inputIndex];
}

///
/// <summary>
/// Reverts all persisted and runtime settings for a single CT channel back to defaults
/// (empty location, default 20SC CT type, 120V mode, and reset per-channel auto-calibration).
/// </summary>
/// <param name="inputIndex">Channel index (0 to 15).</param>
///
void clearChannelSettings(size_t inputIndex)
{
   if (inputIndex >= NUM_CT_INPUTS)
   {
      return;
   }

   Preferences prefs;
   prefs.begin(PREF_NAMESPACE, false);
   resetChannelToDefaultsInPrefs(&prefs, inputIndex);
   prefs.end();

   applyChannelConfigToSensor();
   powerSensor.resetChannelAutoCalibration(inputIndex);
   saveAutoCalibration();
}

///
/// <summary>
/// Parses a channel voltage mode string ("120", "120V", "240", or "240V", case-insensitive).
/// </summary>
/// <param name="text">Trimmed input string.</param>
/// <param name="outIs240V">Receives true for 240V or false for 120V when parsing succeeds.</param>
/// <returns>True if the text was a recognized voltage mode; false otherwise.</returns>
///
bool tryParseChannelVoltage(const char* text, bool* outIs240V)
{
   ASSERT(text != nullptr);
   ASSERT(outIs240V != nullptr);

   if (strcasecmp(text, "120") == 0 || strcasecmp(text, "120v") == 0)
   {
      *outIs240V = false;
      return true;
   }
   if (strcasecmp(text, "240") == 0 || strcasecmp(text, "240v") == 0)
   {
      *outIs240V = true;
      return true;
   }
   return false;
}

///
/// <summary>
/// Returns true if the user input string requests clearing a channel's location.
/// </summary>
/// <param name="text">Trimmed user input string.</param>
/// <returns>True if the location should be cleared.</returns>
///
bool isClearLocationValue(const char* text)
{
   ASSERT(text != nullptr);

   return strcmp(text, "-") == 0 ||
          strcasecmp(text, "none") == 0 ||
          strcasecmp(text, "off") == 0 ||
          strcasecmp(text, "unused") == 0;
}

///
/// <summary>
/// Returns the 0-based channel index that already uses the given circuit name, or -1 if
/// the name is empty or unique among all other channels on this meter.
/// </summary>
/// <param name="inputIndex">Channel index being edited (0 to 15).</param>
/// <param name="loc">Candidate circuit name.</param>
/// <returns>Conflicting channel index (0 to 15), or -1 if unique.</returns>
///
int findDuplicateChannel(size_t inputIndex, const char* loc)
{
   if (loc == nullptr || loc[0] == '\0')
   {
      return -1;
   }

   for (size_t i = 0; i < NUM_CT_INPUTS; i++)
   {
      if (i != inputIndex && ctLocations[i][0] != '\0' && strcasecmp(ctLocations[i], loc) == 0)
      {
         return static_cast<int>(i);
      }
   }

   return -1;
}

///
/// <summary>
/// Validates a candidate channel location entered in the interactive shell, printing an
/// error message to the shell when invalid (contains '/' or duplicates another channel).
/// </summary>
/// <param name="inputIndex">Channel index being edited (0 to 15).</param>
/// <param name="newLoc">Candidate location string (empty to clear).</param>
/// <returns>True if valid; false if an error was printed.</returns>
///
bool validateChannelLocationForShell(size_t inputIndex, const char* newLoc)
{
   ASSERT(newLoc != nullptr);

   if (strchr(newLoc, '/') != nullptr)
   {
      DeviceServerClient::shell().println("Error: circuit name must not contain '/'.");
      return false;
   }

   int duplicateChannel = findDuplicateChannel(inputIndex, newLoc);
   if (duplicateChannel >= 0)
   {
      DeviceServerClient::shell().println(
         ("Error: \"" + String(newLoc) + "\" is already used by channel " + String(duplicateChannel + 1) + ".").c_str());
      return false;
   }

   return true;
}

///
/// <summary>
/// Handles the shell answer for a single-channel location prompt ("sc <1-16>").
/// Pressing Return (empty input) keeps the previous location; "-", "none", or "off" clears it.
/// </summary>
/// <param name="line">User-entered location line from the shell.</param>
///
void onSingleChannelLocationAnswer(const char* line)
{
   String input = String(line);
   input.trim();

   if (input.length() > 0)
   {
      const char* newLoc = isClearLocationValue(input.c_str()) ? "" : input.c_str();
      if (!validateChannelLocationForShell(interactivePromptIndex, newLoc))
      {
         sendSingleChannelLocationPrompt();
         return;
      }

      saveCtLocation(interactivePromptIndex, newLoc);
   }

   sendSingleChannelAmpsPrompt();
}

///
/// <summary>
/// Sends the interactive shell prompt for a single channel's location ("sc <1-16>").
/// </summary>
///
void sendSingleChannelLocationPrompt()
{
   String currentLoc = ctLocations[interactivePromptIndex][0] != '\0' ? String(ctLocations[interactivePromptIndex]) : String("unused");
   String label = "Enter l" + String(interactivePromptIndex + 1) + " [" + currentLoc + "]: ";
   DeviceServerClient::shell().print(label);
   DeviceServerClient::shell().flushOutput();
   DeviceServerClient::promptShellLine(onSingleChannelLocationAnswer);
}

///
/// <summary>
/// Handles the shell answer for a single-channel CT amp rating prompt ("sc <1-16>").
/// Pressing Return (empty input) keeps the previous amp rating.
/// </summary>
/// <param name="line">User-entered amp rating line from the shell.</param>
///
void onSingleChannelAmpsAnswer(const char* line)
{
   String input = String(line);
   input.trim();

   if (input.length() > 0)
   {
      float parsed = input.toFloat();
      if (parsed <= 0.0f)
      {
         DeviceServerClient::shell().println("Invalid amps rating (must be > 0).");
         sendSingleChannelAmpsPrompt();
         return;
      }
      saveCtAmps(interactivePromptIndex, resolveCtAmpsPerVolt(parsed));
   }

   sendSingleChannelVoltagePrompt();
}

///
/// <summary>
/// Handles the shell answer for a single-channel 120V/240V prompt ("sc <1-16>").
/// Pressing Return (empty input) keeps the previous voltage setting.
/// </summary>
/// <param name="line">User-entered voltage line from the shell ("120" or "240").</param>
///
void onSingleChannelVoltageAnswer(const char* line)
{
   String input = String(line);
   input.trim();

   if (input.length() > 0)
   {
      bool is240V = false;
      if (!tryParseChannelVoltage(input.c_str(), &is240V))
      {
         DeviceServerClient::shell().println("Invalid voltage (must be 120 or 240).");
         sendSingleChannelVoltagePrompt();
         return;
      }
      saveCt240V(interactivePromptIndex, is240V);
   }

   std::string locSummary = ctLocations[interactivePromptIndex][0] != '\0' ? ctLocations[interactivePromptIndex] : "(unused)";
   std::string summary =
      "l" + std::to_string(interactivePromptIndex + 1) + "=" + locSummary +
      ", a" + std::to_string(interactivePromptIndex + 1) + "=" + std::to_string(displayAmpsForScale(ctAmps[interactivePromptIndex])) +
      ", v" + std::to_string(interactivePromptIndex + 1) + "=" + (ct240V[interactivePromptIndex] ? "240V" : "120V");
   DeviceServerClient::respond(summary.c_str());
}

///
/// <summary>
/// Sends the interactive shell prompt for a single channel's 120V/240V circuit voltage ("sc <1-16>").
/// </summary>
///
void sendSingleChannelVoltagePrompt()
{
   const char* currentVolts = ct240V[interactivePromptIndex] ? "240" : "120";
   String label = "Enter v" + String(interactivePromptIndex + 1);
   if (ctLocations[interactivePromptIndex][0] != '\0')
   {
      label += " (" + String(ctLocations[interactivePromptIndex]) + ")";
   }
   label += " (120/240) [" + String(currentVolts) + "]: ";
   DeviceServerClient::shell().print(label);
   DeviceServerClient::shell().flushOutput();
   DeviceServerClient::promptShellLine(onSingleChannelVoltageAnswer);
}

///
/// <summary>
/// Sends the interactive shell prompt for a single channel's CT amp rating ("sc <1-16>").
/// </summary>
///
void sendSingleChannelAmpsPrompt()
{
   uint16_t currentAmps = displayAmpsForScale(ctAmps[interactivePromptIndex]);
   String label = "Enter a" + String(interactivePromptIndex + 1);
   if (ctLocations[interactivePromptIndex][0] != '\0')
   {
      label += " (" + String(ctLocations[interactivePromptIndex]) + ")";
   }
   label += " [" + String(currentAmps) + "]: ";
   DeviceServerClient::shell().print(label);
   DeviceServerClient::shell().flushOutput();
   DeviceServerClient::promptShellLine(onSingleChannelAmpsAnswer);
}

///
/// <summary>
/// Handles the shell answer for one of the 16 location prompts during interactive Set.
/// Pressing Return (empty input) keeps that CT input's current location; "-", "none", or "off" clears it.
/// </summary>
/// <param name="line">User-entered location line from the shell.</param>
///
void onInteractiveLocationItemAnswer(const char* line)
{
   String input = String(line);
   input.trim();

   if (input.length() > 0)
   {
      const char* newLoc = isClearLocationValue(input.c_str()) ? "" : input.c_str();
      if (!validateChannelLocationForShell(interactivePromptIndex, newLoc))
      {
         sendNextLocationPrompt();
         return;
      }

      saveCtLocation(interactivePromptIndex, newLoc);
   }

   sketch.addInteractiveSummaryLine(
      "l" + std::to_string(interactivePromptIndex + 1),
      ctLocations[interactivePromptIndex][0] != '\0' ? ctLocations[interactivePromptIndex] : "(unused)");

   interactivePromptIndex++;
   if (interactivePromptIndex < NUM_CT_INPUTS)
   {
      sendNextLocationPrompt();
   }
   else
   {
      interactivePromptIndex = 0;
      sendNextAmpsPrompt();
   }
}

///
/// <summary>
/// Sends the interactive shell prompt for CT location 1..16.
/// </summary>
///
void sendNextLocationPrompt()
{
   String currentLoc = ctLocations[interactivePromptIndex][0] != '\0' ? String(ctLocations[interactivePromptIndex]) : String("unused");
   String label = "Enter l" + String(interactivePromptIndex + 1) + " [" + currentLoc + "]: ";
   DeviceServerClient::shell().print(label);
   DeviceServerClient::shell().flushOutput();
   DeviceServerClient::promptShellLine(onInteractiveLocationItemAnswer);
}

///
/// <summary>
/// Handles the shell answer for one of the 16 CT amp rating prompts during interactive Set.
/// Pressing Return (empty input) keeps that CT input's current amp rating.
/// </summary>
/// <param name="line">User-entered amp rating line from the shell.</param>
///
void onInteractiveAmpsItemAnswer(const char* line)
{
   String input = String(line);
   input.trim();

   float rating = ctAmps[interactivePromptIndex];
   if (input.length() > 0)
   {
      float parsed = input.toFloat();
      if (parsed <= 0.0f)
      {
         DeviceServerClient::shell().println("Invalid amps rating (must be > 0).");
         sendNextAmpsPrompt();
         return;
      }
      rating = resolveCtAmpsPerVolt(parsed);
   }

   saveCtAmps(interactivePromptIndex, rating);
   sketch.addInteractiveSummaryLine(
      "a" + std::to_string(interactivePromptIndex + 1),
      std::to_string(displayAmpsForScale(rating)));

   interactivePromptIndex++;
   if (interactivePromptIndex < NUM_CT_INPUTS)
   {
      sendNextAmpsPrompt();
   }
   else
   {
      sketch.finishInteractiveConfig();
   }
}

///
/// <summary>
/// Sends the interactive shell prompt for CT amp rating 1..16 (skipping unused inputs).
/// </summary>
///
void sendNextAmpsPrompt()
{
   while (interactivePromptIndex < NUM_CT_INPUTS && ctLocations[interactivePromptIndex][0] == '\0')
   {
      interactivePromptIndex++;
   }

   if (interactivePromptIndex >= NUM_CT_INPUTS)
   {
      sketch.finishInteractiveConfig();
      return;
   }

   uint16_t currentAmps = displayAmpsForScale(ctAmps[interactivePromptIndex]);
   String label = "Enter a" + String(interactivePromptIndex + 1) + " (" + String(ctLocations[interactivePromptIndex]) + ") [" + String(currentAmps) + "]: ";
   DeviceServerClient::shell().print(label);
   DeviceServerClient::shell().flushOutput();
   DeviceServerClient::promptShellLine(onInteractiveAmpsItemAnswer);
}

///
/// <summary>
/// Starts the 16-item location and amps prompt sequence during interactive Set.
/// </summary>
///
void startInteractiveChannelPrompts()
{
   interactivePromptIndex = 0;
   sendNextLocationPrompt();
}

///
/// <summary>
/// Returns extra configuration text for the Get command reporting vScale, phase
/// calibration, telemetry state, display unit, and an ASCII table of the 16 CT channels
/// (location l#, preset ct#, amp rating a#, and circuit voltage v#).
/// </summary>
/// <returns>Formatted configuration text for Get.</returns>
///
std::string getExtraConfigText()
{
   std::ostringstream out;
   out << std::fixed;
   out.precision(1);
   out << "vScale=" << powerSensor.voltageScale();
   out.precision(2);
   out << "\nphase=" << powerSensor.phaseShiftDeg() << " deg (" << powerSensor.phaseCalibrationMode() << ")";
   out << "\ntelemetry=" << (telemetryEnabled ? "on" : "off");
   out << "\nunit=";
   if (deviceUnit > 0)
   {
      out << static_cast<uint16_t>(deviceUnit);
   }
   else
   {
      out << "none";
   }

   constexpr const char* LOC_HEADER = "Location (l#)";
   constexpr const char* CT_HEADER = "CT (ct#)";
   constexpr const char* AMPS_HEADER = "Amps (a#)";
   constexpr const char* VOLTS_HEADER = "Volts (v#)";

   size_t maxLocLen = strlen(LOC_HEADER);
   for (size_t i = 0; i < NUM_CT_INPUTS; i++)
   {
      maxLocLen = std::max(maxLocLen, strlen(ctLocations[i]));
   }

   std::array<SerialTable::Column, 5> columns = { {
      { "Ch", 4 },
      { LOC_HEADER, maxLocLen + 2 },
      { CT_HEADER, strlen(CT_HEADER) + 2 },
      { AMPS_HEADER, strlen(AMPS_HEADER) + 2 },
      { VOLTS_HEADER, strlen(VOLTS_HEADER) },
   } };

   SerialTable table(nullptr, columns);
   String tableOutput = table.formatHeader();
   for (size_t i = 0; i < NUM_CT_INPUTS; i++)
   {
      tableOutput += table.formatRow(
         static_cast<uint16_t>(i + 1),
         ctLocations[i],
         ctTypeNameForChannel(i),
         displayAmpsForScale(ctAmps[i]),
         ct240V[i] ? "240V" : "120V");
   }

   while (tableOutput.endsWith("\n"))
   {
      tableOutput.remove(tableOutput.length() - 1);
   }

   out << "\n\n" << tableOutput.c_str();
   return out.str();
}

void refreshTelemetryButtonDisplay();
void refreshCtSettingsDisplay(size_t inputIndex);
void refreshDisplayAfterImport();

///
/// <summary>
/// Populates Power_Publisher's portable configuration (telemetry toggle, optional display
/// unit, and any configured/non-default CT channels) into the JSON object returned by
/// ExportConfig. Hardware-specific vScale and auto-learned phase calibration are
/// intentionally omitted so a replacement device keeps its own ADC/trim-pot calibration
/// and re-learns phase.
/// </summary>
/// <param name="out">Target JSON object to populate.</param>
///
void exportExtraConfig(JsonObject out)
{
   out["telemetry"] = telemetryEnabled ? "on" : "off";
   if (deviceUnit > 0)
   {
      out["unit"] = deviceUnit;
   }

   for (size_t i = 0; i < NUM_CT_INPUTS; i++)
   {
      bool hasLoc = ctLocations[i][0] != '\0';
      bool hasNonDefaultType = ctTypeIndices[i] != DEFAULT_CT_TYPE_INDEX;
      bool has240V = ct240V[i];
      if (!hasLoc && !hasNonDefaultType && !has240V)
      {
         continue;
      }

      std::string ch = std::to_string(i + 1);
      if (hasLoc)
      {
         out["l" + ch] = ctLocations[i];
      }

      if (ctTypeIndices[i] < NUM_AMP_OPTIONS)
      {
         if (hasNonDefaultType || hasLoc)
         {
            out["ct" + ch] = CT_TYPE_TABLE[ctTypeIndices[i]].displayName;
         }
      }
      else
      {
         std::ostringstream ampsOut;
         float rounded = std::round(ctAmps[i]);
         if (std::fabs(ctAmps[i] - rounded) < 0.01f)
         {
            ampsOut << static_cast<int>(rounded);
         }
         else
         {
            ampsOut << std::fixed;
            ampsOut.precision(2);
            ampsOut << ctAmps[i];
         }
         out["a" + ch] = ampsOut.str();
      }

      if (has240V)
      {
         out["v" + ch] = "240";
      }
   }
}

///
/// <summary>
/// Returns true if an ImportConfig JSON object contains Power_Publisher telemetry or
/// channel keys (used to decide whether to clear all 16 channels to defaults before
/// applying a full exported snapshot).
/// </summary>
/// <param name="in">Parsed JSON object being imported.</param>
/// <returns>True if the JSON includes telemetry or any channel key; false otherwise.</returns>
///
bool hasPowerChannelOrTelemetryKeys(JsonObjectConst in)
{
   for (JsonPairConst kv : in)
   {
      const char* k = kv.key().c_str();
      if (strcasecmp(k, "telemetry") == 0)
      {
         return true;
      }

      for (size_t i = 0; i < NUM_CT_INPUTS; i++)
      {
         std::string ch = std::to_string(i + 1);
         if (strcasecmp(k, ("l" + ch).c_str()) == 0 ||
             strcasecmp(k, ("location" + ch).c_str()) == 0 ||
             strcasecmp(k, ("ct" + ch).c_str()) == 0 ||
             strcasecmp(k, ("a" + ch).c_str()) == 0 ||
             strcasecmp(k, ("amps" + ch).c_str()) == 0 ||
             strcasecmp(k, ("v" + ch).c_str()) == 0 ||
             strcasecmp(k, ("volts" + ch).c_str()) == 0)
         {
            return true;
         }
      }
   }

   return false;
}

///
/// <summary>
/// Prepares Power_Publisher for a bulk ImportConfig operation: suppresses intermediate
/// telemetry/display churn and, when importing a Power_Publisher config snapshot, resets
/// all 16 channels back to defaults in a single Preferences transaction so omitted
/// channels revert cleanly and duplicate-name checks never reject a valid clone/swap.
/// </summary>
/// <param name="in">Parsed JSON object being imported.</param>
///
void beforeImportConfig(JsonObjectConst in)
{
   importingConfig = true;

   if (!hasPowerChannelOrTelemetryKeys(in))
   {
      return;
   }

   Preferences prefs;
   prefs.begin(PREF_NAMESPACE, false);
   deviceUnit = 0;
   removePrefKeyIfPresent(&prefs, PREF_KEY_DEVICE_UNIT);
   for (size_t i = 0; i < NUM_CT_INPUTS; i++)
   {
      resetChannelToDefaultsInPrefs(&prefs, i);
   }
   prefs.end();
}

///
/// <summary>
/// Completes a bulk ImportConfig operation: applies all updated channel settings to
/// powerSensor, synchronizes telemetry topics once, saves auto-calibration state once,
/// and refreshes the active display view.
/// </summary>
/// <param name="in">Parsed JSON object that was imported.</param>
///
void afterImportConfig(JsonObjectConst in)
{
   (void)in;
   importingConfig = false;

   applyChannelConfigToSensor();
   saveAutoCalibration();
   refreshDisplayAfterImport();
}

///
/// <summary>
/// Persists the telemetry enabled/paused state in Preferences and applies it immediately.
/// When paused, no topic creations, removals, or samples are sent to the telemetry server;
/// when resumed, unsent topics are cleared and the current channel topics are synchronized.
/// </summary>
/// <param name="enabled">True to resume telemetry publishing; false to pause it.</param>
///
void saveTelemetryEnabled(bool enabled)
{
   Preferences prefs;
   prefs.begin(PREF_NAMESPACE, false);
   prefs.putBool(PREF_KEY_TELEMETRY_ENABLED, enabled);
   prefs.end();

   telemetryEnabled = enabled;
   if (enabled)
   {
      if (sketch.client() != nullptr)
      {
         sketch.client()->clearUnsentTopics();
      }
      if (!importingConfig)
      {
         refreshTelemetryTopics();
      }
      sketch.setTelemetryEnabled(true);
   }
   else
   {
      sketch.setTelemetryEnabled(false);
   }

   if (!importingConfig)
   {
      refreshTelemetryButtonDisplay();
   }
}

///
/// <summary>
/// Persists the optional display-only device unit number (0 for none, 1 to NUM_DEVICE_UNITS)
/// in Preferences.
/// </summary>
/// <param name="unit">Unit number (0 for none, 1 to NUM_DEVICE_UNITS).</param>
/// <returns>True if the setting was persisted; false on Preferences error.</returns>
///
bool saveDeviceUnit(uint8_t unit)
{
   ASSERT(unit <= NUM_DEVICE_UNITS);

   Preferences prefs;
   if (!prefs.begin(PREF_NAMESPACE, false))
   {
      Serial.println("Failed to open preferences for device unit.");
      return false;
   }

   bool saved = true;
   if (unit == 0)
   {
      removePrefKeyIfPresent(&prefs, PREF_KEY_DEVICE_UNIT);
      deviceUnit = 0;
   }
   else if (prefs.putUChar(PREF_KEY_DEVICE_UNIT, unit) == 0)
   {
      Serial.println("Failed to save device unit.");
      saved = false;
   }
   else
   {
      deviceUnit = unit;
   }

   prefs.end();
   return saved;
}

///
/// <summary>
/// Persists the ZMPT101B AC voltage calibration scale in Preferences and applies it immediately.
/// </summary>
/// <param name="scale">AC line volts per 1.0V RMS at ZMPT101B OUT.</param>
///
void saveVoltageScale(float scale)
{
   Preferences prefs;
   prefs.begin(PREF_NAMESPACE, false);
   prefs.putFloat(PREF_KEY_VOLTAGE_SCALE, scale);
   prefs.end();

   powerSensor.setVoltageScale(scale);
}

///
/// <summary>
/// Handles extra Set keys (applied immediately without requiring a restart):
/// - Channel number "1".."16" with no value: interactively prompts for that channel's location, amps, and voltage
/// - Direct keys "l1".."l16" (or "location1".."location16"; use "-", "none", or "off" to clear)
/// - Direct keys "a1".."a16" (or "amps1".."amps16")
/// - Direct keys "ct1".."ct16" select a CT preset by name (e.g. "100SC")
/// - Direct keys "v1".."v16" (or "volts1".."volts16"; "120" or "240" for single-CT 240V circuits)
/// - "vcal" with actual AC line voltage (e.g. "vcal=120.1") or "vscale" with raw V/V scale
/// - "phase=auto" to clear saved phase/polarity learning and immediately re-learn automatically
/// - "telemetry=on|off" (or "resume|pause") to resume or pause telemetry publishing
/// - "unit=1..6|none" to set or clear the display-only unit number
/// </summary>
/// <param name="key">Config key passed to Set.</param>
/// <param name="value">New value string.</param>
/// <param name="result">Receives the confirmation or error message.</param>
/// <returns>True if the key was recognized; false otherwise.</returns>
///
bool trySetExtraConfig(const std::string& key, const std::string& value, std::string& result)
{
   if (strcasecmp(key.c_str(), "unit") == 0)
   {
      if (value.empty() || isClearLocationValue(value.c_str()) || value == "0")
      {
         if (!saveDeviceUnit(0))
         {
            result = "Error: failed to save unit";
            return true;
         }
         result = "unit=none";
         return true;
      }

      char* unitEnd = nullptr;
      long unitVal = std::strtol(value.c_str(), &unitEnd, 10);
      if (unitEnd == value.c_str() || *unitEnd != '\0' || unitVal < 1 || unitVal > NUM_DEVICE_UNITS)
      {
         result = "Error: unit must be 1-" + std::to_string(NUM_DEVICE_UNITS) + " or none";
         return true;
      }

      if (!saveDeviceUnit(static_cast<uint8_t>(unitVal)))
      {
         result = "Error: failed to save unit";
         return true;
      }
      result = "unit=" + std::to_string(unitVal);
      return true;
   }

   if (strcasecmp(key.c_str(), "telemetry") == 0)
   {
      if (strcasecmp(value.c_str(), "on") == 0 || strcasecmp(value.c_str(), "true") == 0 ||
          strcasecmp(value.c_str(), "resume") == 0 || value == "1")
      {
         saveTelemetryEnabled(true);
         result = "telemetry=on";
         return true;
      }
      if (strcasecmp(value.c_str(), "off") == 0 || strcasecmp(value.c_str(), "false") == 0 ||
          strcasecmp(value.c_str(), "pause") == 0 || value == "0")
      {
         saveTelemetryEnabled(false);
         result = "telemetry=off";
         return true;
      }

      result = "Error: telemetry must be on or off";
      return true;
   }

   if (strcasecmp(key.c_str(), "phase") == 0)
   {
      if (strcasecmp(value.c_str(), "auto") != 0 && strcasecmp(value.c_str(), "reset") != 0)
      {
         result = "Error: phase calibration is automatic; use phase=auto to reset and re-learn";
         return true;
      }

      powerSensor.resetAllAutoCalibration();
      saveAutoCalibration();
      result = "Reset phase and CT polarity to automatic learning";
      return true;
   }

   if (strcasecmp(key.c_str(), "vcal") == 0)
   {
      float actualVolts = std::strtof(value.c_str(), nullptr);
      if (actualVolts <= 0.0f)
      {
         result = "Error: vcal must be the measured AC line voltage in volts (e.g. 120.1)";
         return true;
      }
      if (!powerSensor.voltageConnected() || powerSensor.voltageSensorRmsVolts() <= 0.0f)
      {
         result = "Error: AC voltage sensor is not currently detecting an AC signal";
         return true;
      }

      float newScale = actualVolts / powerSensor.voltageSensorRmsVolts();
      saveVoltageScale(newScale);

      std::ostringstream msg;
      msg << std::fixed;
      msg.precision(1);
      msg << "Calibrated AC voltage to " << actualVolts << " V (vScale=" << newScale << ")";
      result = msg.str();
      return true;
   }

   if (strcasecmp(key.c_str(), "vscale") == 0)
   {
      float newScale = strcasecmp(value.c_str(), "default") == 0
         ? MuxAdcPowerSensor::DEFAULT_VOLTAGE_SCALE
         : std::strtof(value.c_str(), nullptr);
      if (newScale <= 0.0f)
      {
         result = "Error: vscale must be > 0 (or 'default' for 1200.0)";
         return true;
      }

      saveVoltageScale(newScale);
      std::ostringstream msg;
      msg << std::fixed;
      msg.precision(1);
      msg << "vScale=" << newScale;
      result = msg.str();
      return true;
   }

   char* endPtr = nullptr;
   long channelNum = std::strtol(key.c_str(), &endPtr, 10);
   if (endPtr != key.c_str() && *endPtr == '\0')
   {
      if (channelNum < 1 || channelNum > static_cast<long>(NUM_CT_INPUTS))
      {
         result = "Error: channel must be between 1 and " + std::to_string(NUM_CT_INPUTS);
         return true;
      }

      if (!DeviceServerClient::isShellCommand())
      {
         result = "Error: interactive channel prompt requires the shell";
         return true;
      }

      interactivePromptIndex = static_cast<size_t>(channelNum - 1);
      sendSingleChannelLocationPrompt();
      result = "";
      return true;
   }

   for (size_t i = 0; i < NUM_CT_INPUTS; i++)
   {
      std::string shortLocKey = "l" + std::to_string(i + 1);
      std::string longLocKey = "location" + std::to_string(i + 1);
      if (strcasecmp(key.c_str(), shortLocKey.c_str()) == 0 || strcasecmp(key.c_str(), longLocKey.c_str()) == 0)
      {
         if (value.empty())
         {
            result = "Error: value must not be empty (use '-' to clear)";
            return true;
         }

         bool clear = isClearLocationValue(value.c_str());
         const char* newLoc = clear ? "" : value.c_str();
         if (strchr(newLoc, '/') != nullptr)
         {
            result = "Error: circuit name must not contain '/'";
            return true;
         }
         int duplicateChannel = findDuplicateChannel(i, newLoc);
         if (duplicateChannel >= 0)
         {
            result = "Error: \"" + value + "\" is already used by l" + std::to_string(duplicateChannel + 1);
            return true;
         }

         saveCtLocation(i, newLoc);
         result = shortLocKey + "=" + (clear ? "(unused)" : value);
         return true;
      }

      std::string shortAmpsKey = "a" + std::to_string(i + 1);
      std::string longAmpsKey = "amps" + std::to_string(i + 1);
      if (strcasecmp(key.c_str(), shortAmpsKey.c_str()) == 0 || strcasecmp(key.c_str(), longAmpsKey.c_str()) == 0)
      {
         if (value.empty())
         {
            result = "Error: value must not be empty";
            return true;
         }

         float entered = std::strtof(value.c_str(), nullptr);
         if (entered <= 0.0f)
         {
            result = "Error: " + shortAmpsKey + " must be a positive CT rating (e.g. 20, 30, 100)";
            return true;
         }

         float rating = resolveCtAmpsPerVolt(entered);
         saveCtAmps(i, rating);
         result = shortAmpsKey + "=" + std::to_string(displayAmpsForScale(rating));
         return true;
      }

      std::string ctKey = "ct" + std::to_string(i + 1);
      if (strcasecmp(key.c_str(), ctKey.c_str()) == 0)
      {
         for (size_t type = 0; type < NUM_AMP_OPTIONS; type++)
         {
            if (strcasecmp(value.c_str(), CT_TYPE_TABLE[type].displayName) == 0)
            {
               if (ctTypeIndices[i] != type)
               {
                  saveCtPreset(i, type);
                  if (!importingConfig)
                  {
                     refreshCtSettingsDisplay(i);
                  }
               }
               result = ctKey + "=" + CT_TYPE_TABLE[type].displayName;
               return true;
            }
         }

         result = "Error: " + ctKey + " must be a CT preset: ";
         for (size_t idx = 0; idx < NUM_AMP_OPTIONS; idx++)
         {
            if (idx > 0)
            {
               result += ", ";
            }
            result += CT_TYPE_TABLE[CT_TYPE_LIST_ORDER[idx]].displayName;
         }
         return true;
      }

      std::string shortVoltsKey = "v" + std::to_string(i + 1);
      std::string longVoltsKey = "volts" + std::to_string(i + 1);
      if (strcasecmp(key.c_str(), shortVoltsKey.c_str()) == 0 || strcasecmp(key.c_str(), longVoltsKey.c_str()) == 0)
      {
         bool is240V = false;
         if (!tryParseChannelVoltage(value.c_str(), &is240V))
         {
            result = "Error: " + shortVoltsKey + " must be 120 or 240";
            return true;
         }

         saveCt240V(i, is240V);
         result = shortVoltsKey + "=" + (is240V ? "240V" : "120V");
         return true;
      }
   }

   return false;
}

///
/// <summary>
/// Active metric shown in the right-hand value column of the main display.
/// </summary>
///
enum class DisplayValueMode : uint8_t
{
   WATTS,
   AMPS,
   VOLTS,
   CT_TYPE,
   COUNT,
};

constexpr float LINE_VOLTAGE_DISPLAY_HYSTERESIS_V = 0.08f;
constexpr size_t VALUE_COL_WIDTH = 8;
Format rowIndexFormat("## ", Format::Alignment::RIGHT);
Format rowLocationFormat(LOCATION_COL_WIDTH);
Format rowAmpsFormat(" ###.# A", Format::Alignment::RIGHT);
Format rowWattsFormat(" ##### W", Format::Alignment::RIGHT);
Format rowVoltsFormat(" ##### V", Format::Alignment::RIGHT);
Format rowCtTypeFormat(VALUE_COL_WIDTH, Format::Alignment::RIGHT);
constexpr uint8_t MAIN_VOLTAGE_TEXT_SIZE = TABLE_TEXT_SIZE + 1;
constexpr int16_t MAIN_VOLTAGE_GEAR_GAP = 8;
constexpr int16_t MAIN_VOLTAGE_TAP_PAD_X = 8;
constexpr int16_t TABLE_TOP_GAP = 10;

Format lineVoltageFormat("###.# V", Format::Alignment::RIGHT);
DisplayValue lineVoltageField(
   &sketch.arduino,
   lineVoltageFormat,
   MAIN_VOLTAGE_TEXT_SIZE,
   DisplayValue::Alignment::RIGHT);
float displayedLineVoltage = NAN;
bool displayedVoltageConnected = false;
String displayedDeviceLocation;
uint8_t displayedDeviceUnit = 0;
Rect16 mainLocationRect;
Rect16 mainVoltageRect;

constexpr int16_t TELEMETRY_BUTTON_HEIGHT = 52;
constexpr int16_t TELEMETRY_BUTTON_GAP = 10;
constexpr int16_t TELEMETRY_BUTTON_MARGIN_X = 8;
constexpr int16_t TELEMETRY_BUTTON_CORNER_RADIUS = 8;

Timer updateTimer(DISPLAY_UPDATE_INTERVAL_MS);
int16_t valueStartY = 0;
size_t displayedDerivedCount = 0;
bool displayReady = false;
DisplayValueMode displayValueMode = DisplayValueMode::WATTS;
Rect16 telemetryButtonRect;

///
/// <summary>
/// Computes the rectangle for the telemetry Resume button sitting
/// directly above the bottom version footer when telemetry is paused.
/// </summary>
/// <returns>Bounding rectangle of the telemetry Resume button.</returns>
///
Rect16 computeTelemetryButtonRect()
{
   int16_t footerHeight = std::max<int16_t>(sketch.arduino.charH(TABLE_TEXT_SIZE), sketch.arduino.charH(FOOTER_SIZE));
   int16_t top = sketch.arduino.height() - footerHeight - TELEMETRY_BUTTON_GAP - TELEMETRY_BUTTON_HEIGHT;
   return Rect16(
      TELEMETRY_BUTTON_MARGIN_X,
      top,
      sketch.arduino.width() - 2 * TELEMETRY_BUTTON_MARGIN_X,
      TELEMETRY_BUTTON_HEIGHT);
}

///
/// <summary>
/// Draws the red Resume button at the bottom of the main display while telemetry is paused,
/// or clears that area when telemetry is running.
/// </summary>
///
void drawTelemetryButton()
{
   telemetryButtonRect = computeTelemetryButtonRect();
   if (telemetryEnabled)
   {
      sketch.arduino.display.fillRect(
         telemetryButtonRect.left(),
         telemetryButtonRect.top(),
         telemetryButtonRect.width,
         telemetryButtonRect.height,
         static_cast<uint16_t>(Color::BLACK));
      return;
   }

   constexpr const char* LABEL = "Resume";
   sketch.arduino.display.fillRoundRect(
      telemetryButtonRect.left(),
      telemetryButtonRect.top(),
      telemetryButtonRect.width,
      telemetryButtonRect.height,
      TELEMETRY_BUTTON_CORNER_RADIUS,
      static_cast<uint16_t>(Color::DARKRED));
   sketch.arduino.display.drawRoundRect(
      telemetryButtonRect.left(),
      telemetryButtonRect.top(),
      telemetryButtonRect.width,
      telemetryButtonRect.height,
      TELEMETRY_BUTTON_CORNER_RADIUS,
      static_cast<uint16_t>(Color::WHITE));

   sketch.arduino.setTextSize(TABLE_TEXT_SIZE);
   const int16_t tw = sketch.arduino.display.textWidth(LABEL);
   const int16_t th = sketch.arduino.charH(TABLE_TEXT_SIZE);
   sketch.arduino.display.setTextColor(static_cast<uint16_t>(Color::WHITE), static_cast<uint16_t>(Color::DARKRED));
   sketch.arduino.display.setCursor(
      telemetryButtonRect.left() + (telemetryButtonRect.width - tw) / 2,
      telemetryButtonRect.top() + (telemetryButtonRect.height - th) / 2);
   sketch.arduino.display.print(LABEL);
}

constexpr int16_t GEAR_RADIUS = 16;
constexpr int16_t GEAR_MARGIN = 6;
constexpr int16_t GEAR_TAP_SIZE = 50;

///
/// <summary>
/// Computes the top Y limit below the main-view header row ("Power", AC line voltage,
/// and gear icon) where the channel table area begins.
/// </summary>
/// <returns>Top Y pixel coordinate of the channel table area.</returns>
///
int16_t computeTableTopLimit()
{
   return std::max<int16_t>(sketch.arduino.charH(HEADER_SIZE), GEAR_TAP_SIZE) + TABLE_TOP_GAP;
}

///
/// <summary>
/// Computes the vertical start coordinate to center the physical + derived channel rows
/// between the top header row and the bottom telemetry toggle button.
/// </summary>
/// <returns>Top Y pixel coordinate for the first table row.</returns>
///
int16_t computeTableStartY()
{
   int16_t topLimit = computeTableTopLimit();
   int16_t bottomLimit = computeTelemetryButtonRect().top() - TELEMETRY_BUTTON_GAP;
   size_t totalRows = NUM_CT_INPUTS + powerSensor.derivedChannelCount();
   int16_t valuesHeight = static_cast<int16_t>(totalRows) * sketch.arduino.charH(TABLE_TEXT_SIZE);
   int16_t availableHeight = bottomLimit - topLimit;
   int16_t startY = topLimit + (availableHeight - valuesHeight) / 2;
   return startY < topLimit ? topLimit : startY;
}

///
/// <summary>
/// Truncates text with a trailing ".." if its rendered pixel width at the current
/// display text size exceeds maxWidth.
/// </summary>
/// <param name="text">Text string to fit.</param>
/// <param name="maxWidth">Maximum allowed width in pixels.</param>
/// <returns>Original text if it fits, or the truncated text ending in "..".</returns>
///
String truncateDisplayText(const String& text, int16_t maxWidth)
{
   if (maxWidth <= 0 || sketch.arduino.display.textWidth(text.c_str()) <= maxWidth)
   {
      return text;
   }

   String truncated = text;
   while (truncated.length() > 1 && sketch.arduino.display.textWidth((truncated + "..").c_str()) > maxWidth)
   {
      truncated.remove(truncated.length() - 1);
   }
   truncated += "..";
   return truncated;
}

///
/// <summary>
/// Draws the footer row with the device location (and optional display-only unit badge)
/// in the lower left and firmware version in the lower right, and updates the lower-left
/// location tap target.
/// </summary>
///
void drawFooter()
{
   constexpr int16_t FOOTER_TEXT_GAP = 12;
   constexpr int16_t FOOTER_TAP_PAD_X = 16;
   constexpr int16_t FOOTER_MIN_TAP_WIDTH = 120;
   constexpr int16_t FOOTER_VERSION_GAP = 8;

   const int16_t screenW = sketch.arduino.width();
   const int16_t screenH = sketch.arduino.height();
   const int16_t locH = sketch.arduino.charH(TABLE_TEXT_SIZE);
   const int16_t versionH = sketch.arduino.charH(FOOTER_SIZE);
   const int16_t footerH = std::max<int16_t>(locH, versionH);

   sketch.arduino.display.fillRect(0, screenH - footerH, screenW, footerH, static_cast<uint16_t>(Color::BLACK));

   sketch.arduino.setTextSize(FOOTER_SIZE);
   const int16_t versionW = sketch.arduino.display.textWidth(VERSION);
   sketch.arduino.setCursor(0, screenH - versionH);
   sketch.arduino.printR(VERSION, Color::LIGHTGRAY);

   displayedDeviceLocation = sketch.location();
   displayedDeviceUnit = deviceUnit;
   const bool hasLocation = displayedDeviceLocation.length() > 0;
   String locLabel = hasLocation ? displayedDeviceLocation : "(set)";
   String unitLabel;
   if (deviceUnit > 0)
   {
      unitLabel = ": [Unit " + String(deviceUnit) + "]";
   }
   sketch.arduino.setTextSize(TABLE_TEXT_SIZE);
   const int16_t unitW = sketch.arduino.display.textWidth(unitLabel.c_str());
   const int16_t maxLocW = screenW - versionW - unitW - FOOTER_TEXT_GAP;
   locLabel = truncateDisplayText(locLabel, maxLocW);

   sketch.arduino.setCursor(0, screenH - locH);
   sketch.arduino.print(locLabel.c_str(), hasLocation ? Color::CYAN : Color::GRAY);
   sketch.arduino.print(unitLabel.c_str(), Color::LIGHTGRAY);

   const int16_t locW = sketch.arduino.display.textWidth(locLabel.c_str()) + unitW;
   const int16_t tapW = std::min<int16_t>(
      std::max<int16_t>(locW + FOOTER_TAP_PAD_X, FOOTER_MIN_TAP_WIDTH),
      screenW - versionW - FOOTER_VERSION_GAP);
   const int16_t tapTop = screenH - footerH - TELEMETRY_BUTTON_GAP;
   mainLocationRect = Rect16(0, tapTop, tapW, screenH - tapTop);
}

// ----------- Gear icon & Touch Settings UI
constexpr uint16_t DISPLAY_DIM_TIMEOUT_M = 5;
constexpr float DISPLAY_ON_LEVEL = 0.50f;
constexpr float DISPLAY_DIM_LEVEL = 0.05f;
constexpr uint16_t DISPLAY_REVERT_TIMEOUT_M = 10;

constexpr int16_t SETTINGS_MARGIN_X = 8;
constexpr int16_t SETTINGS_GAP = 8;
constexpr int16_t SETTINGS_CH_ROW_GAP = 6;
constexpr int16_t SETTINGS_SECTION_GAP = 14;
constexpr int16_t SETTINGS_CORNER_RADIUS = 8;
constexpr int16_t SETTINGS_CH_BOX_HEIGHT = 52;
constexpr int16_t SETTINGS_OPTION_BOX_HEIGHT = 52;
constexpr int16_t SETTINGS_OK_BOX_HEIGHT = 54;

///
/// <summary>
/// Counts CT type presets in CT_TYPE_TABLE that are shown in the touch settings UI.
/// </summary>
/// <returns>Number of display-selectable CT type presets.</returns>
///
constexpr size_t countDisplayCtTypes()
{
   size_t count = 0;
   for (size_t i = 0; i < NUM_AMP_OPTIONS; i++)
   {
      if (CT_TYPE_TABLE[i].showInDisplay)
      {
         count++;
      }
   }
   return count;
}

constexpr size_t NUM_DISPLAY_AMP_OPTIONS = countDisplayCtTypes();

// Ordered list of CT_TYPE_TABLE indices shown in the touch settings UI (initialized via
// an inline constexpr lambda so Visual Micro's .ino prototype extractor doesn't emit a
// broken forward declaration with stripped std::array template arguments).
constexpr std::array<size_t, NUM_DISPLAY_AMP_OPTIONS> DISPLAY_CT_TYPE_INDICES = []() constexpr
{
   std::array<size_t, NUM_DISPLAY_AMP_OPTIONS> indices = {};
   size_t pos = 0;
   for (size_t i = 0; i < NUM_AMP_OPTIONS; i++)
   {
      const size_t typeIndex = CT_TYPE_LIST_ORDER[i];
      if (CT_TYPE_TABLE[typeIndex].showInDisplay)
      {
         indices[pos++] = typeIndex;
      }
   }
   return indices;
}();

constexpr size_t CHANNEL_GRID_COLS = 2;
constexpr size_t CHANNEL_GRID_ROWS = NUM_CT_INPUTS / CHANNEL_GRID_COLS;
constexpr size_t MAX_AMP_GRID_COLS = 5;
constexpr size_t AMP_GRID_COLS = NUM_DISPLAY_AMP_OPTIONS < MAX_AMP_GRID_COLS ? NUM_DISPLAY_AMP_OPTIONS : MAX_AMP_GRID_COLS;
constexpr size_t AMP_GRID_ROWS = (NUM_DISPLAY_AMP_OPTIONS + AMP_GRID_COLS - 1) / AMP_GRID_COLS;
constexpr size_t NUM_VOLTAGE_OPTIONS = 2;
constexpr uint16_t SWAP_HOLD_MS = 500;
constexpr uint16_t PAUSE_HOLD_MS = 1000;
constexpr size_t NO_SWAP_CHANNEL = NUM_CT_INPUTS;

Timer displayDimTimer(DISPLAY_DIM_TIMEOUT_M * MS_PER_MINUTE);
Timer mainScreenRevertTimer(DISPLAY_REVERT_TIMEOUT_M * MS_PER_MINUTE);
Timer channelHoldTimer(SWAP_HOLD_MS);
Timer powerHeaderHoldTimer(PAUSE_HOLD_MS);
bool displayDimmed = false;
float displayBacklightLevel = DISPLAY_ON_LEVEL;
std::array<bool, NUM_CT_INPUTS> lastPhysicalConnected = {};
bool lastVoltageConnected = false;
bool showingSettings = false;
bool wasTouching = false;
bool holdingPowerHeader = false;
bool holdTriggeredPause = false;
size_t selectedSettingsChannel = 0;
size_t swapSourceChannel = NO_SWAP_CHANNEL;
size_t heldChannel = NO_SWAP_CHANNEL;
bool holdTriggeredSwap = false;
int16_t settingsChannelHeaderY = 0;
std::array<Rect16, NUM_CT_INPUTS> channelBoxRects = {};
std::array<bool, NUM_CT_INPUTS> settingsChannelConnected = {};
std::array<Rect16, NUM_DISPLAY_AMP_OPTIONS> ampBoxRects = {};
std::array<Rect16, NUM_VOLTAGE_OPTIONS> voltageBoxRects = {};
Rect16 selectedTrashIconRect;
Rect16 selectedEditIconRect;
Rect16 okBoxRect;

///
/// <summary>
/// Draws the gear icon in the upper right corner of the main display.
/// </summary>
///
void drawGear()
{
   const int16_t cx = sketch.arduino.width() - GEAR_MARGIN - GEAR_RADIUS;
   const int16_t cy = GEAR_MARGIN + GEAR_RADIUS;
   const uint16_t color = static_cast<uint16_t>(Color::GRAY);

   constexpr uint8_t NUM_TEETH = 8;
   for (uint8_t i = 0; i < NUM_TEETH; i++)
   {
      const float angle = i * 2.0f * static_cast<float>(M_PI) / NUM_TEETH;
      sketch.arduino.display.fillCircle(
         cx + static_cast<int16_t>(std::lround(GEAR_RADIUS * 0.8f * std::cos(angle))),
         cy + static_cast<int16_t>(std::lround(GEAR_RADIUS * 0.8f * std::sin(angle))),
         GEAR_RADIUS / 5,
         color);
   }

   sketch.arduino.display.fillCircle(cx, cy, GEAR_RADIUS * 7 / 10, color);
   sketch.arduino.display.fillCircle(cx, cy, GEAR_RADIUS * 3 / 10, static_cast<uint16_t>(Color::BLACK));
}

///
/// <summary>
/// Determines whether a touch is within the upper-right gear icon tap target.
/// </summary>
/// <param name="x">Touch x coordinate.</param>
/// <param name="y">Touch y coordinate.</param>
/// <returns>True if the touch is within the gear tap area.</returns>
///
bool onGear(int16_t x, int16_t y)
{
   return x >= sketch.arduino.width() - GEAR_TAP_SIZE && y < GEAR_TAP_SIZE;
}

///
/// <summary>
/// Determines whether a touch is within the upper-left "Power" heading tap/hold target.
/// </summary>
/// <param name="x">Touch x coordinate.</param>
/// <param name="y">Touch y coordinate.</param>
/// <returns>True if the touch is within the "Power" header area.</returns>
///
bool onPowerHeader(int16_t x, int16_t y)
{
   return x < mainVoltageRect.left() && y < std::max<int16_t>(sketch.arduino.charH(HEADER_SIZE), GEAR_TAP_SIZE);
}

///
/// <summary>
/// Returns true if the given touch point falls within rect.
/// </summary>
/// <param name="rect">Tap target to test.</param>
/// <param name="x">Touch x coordinate.</param>
/// <param name="y">Touch y coordinate.</param>
/// <returns>True if the touch point is inside the rect.</returns>
///
bool inRect(const Rect16& rect, int16_t x, int16_t y)
{
   return x >= rect.left() && x < rect.right() && y >= rect.top() && y < rect.bottom();
}

///
/// <summary>
/// Updates the telemetry Resume button area if the main display is currently visible.
/// </summary>
///
void refreshTelemetryButtonDisplay()
{
   if (displayReady && !showingSettings)
   {
      sketch.arduino.startWrite();
      drawTelemetryButton();
      sketch.arduino.endWrite();
   }
}

///
/// <summary>
/// Computes the upper-right AC Line Voltage position and tap target directly to the
/// left of the gear icon, vertically aligned with the gear icon.
/// </summary>
///
void computeMainVoltageRect()
{
   const int16_t gearTapLeft = sketch.arduino.width() - GEAR_TAP_SIZE;
   const int16_t voltRight = gearTapLeft - MAIN_VOLTAGE_GEAR_GAP;
   const int16_t voltWidth = lineVoltageField.width();
   const int16_t voltLeft = voltRight - voltWidth;
   const int16_t centerY = GEAR_MARGIN + GEAR_RADIUS;
   const int16_t tapLeft = std::max<int16_t>(0, voltLeft - MAIN_VOLTAGE_TAP_PAD_X);
   const int16_t tapH = std::max<int16_t>(sketch.arduino.charH(HEADER_SIZE), GEAR_TAP_SIZE);

   mainVoltageRect = Rect16(tapLeft, 0, gearTapLeft - tapLeft, tapH);
   lineVoltageField.setPosition(voltRight, centerY, VerticalAnchor::MIDDLE);
   lineVoltageField.invalidate();
}

///
/// <summary>
/// Draws or updates the live AC Line Voltage in the upper right next to the gear icon.
/// </summary>
/// <param name="forceRedraw">True to force a full sprite redraw.</param>
///
void drawMainLineVoltage(bool forceRedraw = false)
{
   const bool connected = powerSensor.voltageConnected();
   const bool stateChanged = forceRedraw || (connected != displayedVoltageConnected);
   displayedVoltageConnected = connected;

   if (connected)
   {
      float liveVolts = powerSensor.lineVoltage();
      if (stateChanged ||
          std::isnan(displayedLineVoltage) ||
          std::fabs(liveVolts - displayedLineVoltage) >= LINE_VOLTAGE_DISPLAY_HYSTERESIS_V)
      {
         displayedLineVoltage = liveVolts;
      }
      if (stateChanged)
      {
         lineVoltageField.invalidate();
      }
      lineVoltageField.draw(displayedLineVoltage);
   }
   else
   {
      displayedLineVoltage = NAN;
      if (stateChanged)
      {
         lineVoltageField.invalidate();
      }
      lineVoltageField.draw(lineVoltageFormat.toNoValueString(), Color::GRAY);
   }
}

///
/// <summary>
/// Draws the static frame (heading, live AC line voltage, gear icon, telemetry
/// Resume button, and location/version footer) for the main power view.
/// </summary>
///
void drawMainFrame()
{
   sketch.arduino.startWrite();
   sketch.arduino.clearDisplay();
   sketch.arduino.setTextSize(HEADER_SIZE);
   sketch.arduino.setCursor(0, 0);
   sketch.arduino.println("Power", Color::HEADING);
   drawGear();
   computeMainVoltageRect();
   displayedLineVoltage = NAN;
   drawMainLineVoltage(true);
   drawTelemetryButton();
   drawFooter();
   displayedDerivedCount = powerSensor.derivedChannelCount();
   valueStartY = computeTableStartY();
   sketch.arduino.endWrite();
}

///
/// <summary>
/// Draws the section label above the 2x8 channel grid, showing either the hold-to-swap
/// hint or an active swap prompt naming the source channel.
/// </summary>
///
void drawSettingsChannelHeader()
{
   const int16_t headerH = sketch.arduino.charH(FOOTER_SIZE);
   sketch.arduino.display.fillRect(
      SETTINGS_MARGIN_X,
      settingsChannelHeaderY,
      sketch.arduino.width() - 2 * SETTINGS_MARGIN_X,
      headerH,
      static_cast<uint16_t>(Color::BLACK));
   sketch.arduino.setTextSize(FOOTER_SIZE);
   sketch.arduino.setCursor(SETTINGS_MARGIN_X, settingsChannelHeaderY);
   if (swapSourceChannel != NO_SWAP_CHANNEL)
   {
      String prompt = "Tap target to swap with Ch " + String(swapSourceChannel + 1);
      sketch.arduino.println(prompt.c_str(), Color::ORANGE);
   }
   else
   {
      sketch.arduino.println("Channel (hold to swap)", Color::SUB_LABEL);
   }
}

///
/// <summary>
/// Draws a trash can icon centered at (cx, cy) for clearing a selected channel's settings.
/// </summary>
/// <param name="cx">Center X coordinate in pixels.</param>
/// <param name="cy">Center Y coordinate in pixels.</param>
/// <param name="color">Icon stroke/fill color.</param>
///
void drawTrashIcon(int16_t cx, int16_t cy, Color color)
{
   const uint16_t c = static_cast<uint16_t>(color);

   // Lid handle and top bar
   sketch.arduino.display.fillRect(cx - 3, cy - 10, 6, 2, c);
   sketch.arduino.display.fillRect(cx - 3, cy - 8, 2, 1, c);
   sketch.arduino.display.fillRect(cx + 1, cy - 8, 2, 1, c);
   sketch.arduino.display.fillRect(cx - 9, cy - 7, 18, 2, c);

   // Can body walls and two vertical ribs
   sketch.arduino.display.fillRect(cx - 7, cy - 5, 2, 14, c);
   sketch.arduino.display.fillRect(cx + 5, cy - 5, 2, 14, c);
   sketch.arduino.display.fillRect(cx - 6, cy + 8, 12, 2, c);
   sketch.arduino.display.fillRect(cx - 3, cy - 2, 2, 8, c);
   sketch.arduino.display.fillRect(cx + 1, cy - 2, 2, 8, c);
}

///
/// <summary>
/// Draws a diagonal pencil icon centered at (cx, cy) for editing a selected channel's name.
/// </summary>
/// <param name="cx">Center X coordinate in pixels.</param>
/// <param name="cy">Center Y coordinate in pixels.</param>
/// <param name="color">Icon fill color.</param>
///
void drawPencilIcon(int16_t cx, int16_t cy, Color color)
{
   const uint16_t c = static_cast<uint16_t>(color);

   // Sharpened tip pointing lower-left
   sketch.arduino.display.fillTriangle(cx - 9, cy + 9, cx - 6, cy + 2, cx - 2, cy + 6, c);

   // Main diagonal shaft
   sketch.arduino.display.fillTriangle(cx - 6, cy + 2, cx - 2, cy + 6, cx + 5, cy - 1, c);
   sketch.arduino.display.fillTriangle(cx - 6, cy + 2, cx + 5, cy - 1, cx + 1, cy - 5, c);

   // Eraser cap separated from the shaft by a small diagonal gap
   sketch.arduino.display.fillTriangle(cx + 3, cy - 7, cx + 7, cy - 3, cx + 9, cy - 5, c);
   sketch.arduino.display.fillTriangle(cx + 3, cy - 7, cx + 9, cy - 5, cx + 5, cy - 9, c);
}

///
/// <summary>
/// Draws a single channel box in the settings 2x8 grid showing the channel number
/// and configured name. Border and channel number are white when a CT is physically
/// plugged in, or gray when unplugged, regardless of label assignment. When a channel
/// is selected (and not armed for swap), a pencil (edit) icon is drawn on the far left
/// before the channel label and a trash can (clear) icon is drawn on the far right.
/// When a channel is armed as the swap source, it is highlighted in orange.
/// </summary>
/// <param name="index">Channel index (0 to 15).</param>
///
void drawSettingsChannelBox(size_t index)
{
   constexpr int16_t CH_BOX_PAD_X = 8;
   constexpr int16_t CH_ICON_BTN_WIDTH = 34;
   constexpr int16_t CH_ICON_PAD_EDGE = 4;
   constexpr int16_t CH_ICON_TEXT_GAP = 2;

   const Rect16& rect = channelBoxRects[index];
   const bool isSwapSource = (index == swapSourceChannel);
   const bool selected = (index == selectedSettingsChannel);
   const bool showActionIcons = selected && !isSwapSource;
   const bool configured = (ctLocations[index][0] != '\0');
   const bool connected = powerSensor.isPhysicallyConnected(index);
   settingsChannelConnected[index] = connected;

   const Color bg = isSwapSource ? Color::DARKORANGE : (selected ? Color::DARKGREEN : (configured ? Color::DARKBLUE : Color::BLACK));
   const Color border = isSwapSource ? Color::WHITE : (connected ? Color::WHITE : Color::GRAY);
   const Color numColor = isSwapSource ? Color::BLACK : border;
   const Color nameColor = isSwapSource ? Color::BLACK : ((connected || selected) ? Color::WHITE : Color::LIGHTGRAY);

   sketch.arduino.display.fillRoundRect(rect.left(), rect.top(), rect.width, rect.height, SETTINGS_CORNER_RADIUS, static_cast<uint16_t>(bg));
   sketch.arduino.display.drawRoundRect(rect.left(), rect.top(), rect.width, rect.height, SETTINGS_CORNER_RADIUS, static_cast<uint16_t>(border));
   if (selected || isSwapSource)
   {
      sketch.arduino.display.drawRoundRect(rect.left() + 1, rect.top() + 1, rect.width - 2, rect.height - 2, SETTINGS_CORNER_RADIUS, static_cast<uint16_t>(border));
   }

   const int16_t textLeft = showActionIcons
      ? (rect.left() + CH_ICON_PAD_EDGE + CH_ICON_BTN_WIDTH + CH_ICON_TEXT_GAP)
      : (rect.left() + CH_BOX_PAD_X);
   const int16_t rightReserveW = showActionIcons
      ? (CH_ICON_PAD_EDGE + CH_ICON_BTN_WIDTH + CH_ICON_TEXT_GAP)
      : CH_BOX_PAD_X;
   const String numStr = (index + 1 < 10) ? (" " + String(index + 1)) : String(index + 1);
   const int16_t maxTextW = (rect.left() + rect.width) - textLeft - rightReserveW;
   uint8_t textSize = TABLE_TEXT_SIZE;
   String displayName = configured ? String(ctLocations[index]) : String("");

   if (configured)
   {
      sketch.arduino.setTextSize(textSize);
      const String fullText = numStr + " " + displayName;
      if (sketch.arduino.display.textWidth(fullText.c_str()) > maxTextW)
      {
         textSize = FOOTER_SIZE;
         sketch.arduino.setTextSize(textSize);
         const int16_t prefixW = sketch.arduino.display.textWidth((numStr + " ").c_str());
         displayName = truncateDisplayText(displayName, maxTextW - prefixW);
      }
   }
   else
   {
      sketch.arduino.setTextSize(textSize);
   }

   const int16_t textH = sketch.arduino.charH(textSize);
   const int16_t textY = rect.top() + (rect.height - textH) / 2;
   sketch.arduino.display.setCursor(textLeft, textY);
   sketch.arduino.display.setTextColor(static_cast<uint16_t>(numColor), static_cast<uint16_t>(bg));
   sketch.arduino.display.print(numStr.c_str());

   if (configured)
   {
      sketch.arduino.display.setTextColor(static_cast<uint16_t>(nameColor), static_cast<uint16_t>(bg));
      sketch.arduino.display.print(" ");
      sketch.arduino.display.print(displayName.c_str());
   }

   if (showActionIcons)
   {
      const int16_t editX = rect.left() + CH_ICON_PAD_EDGE;
      const int16_t trashX = rect.left() + rect.width - CH_ICON_PAD_EDGE - CH_ICON_BTN_WIDTH;
      const int16_t iconCy = rect.top() + rect.height / 2;

      selectedEditIconRect = Rect16(rect.left(), rect.top(), CH_ICON_PAD_EDGE + CH_ICON_BTN_WIDTH, rect.height);
      selectedTrashIconRect = Rect16(trashX, rect.top(), CH_ICON_BTN_WIDTH + CH_ICON_PAD_EDGE, rect.height);

      const Color trashColor = isChannelAtDefaults(index) ? Color::GRAY : Color::WHITE;
      drawPencilIcon(editX + CH_ICON_BTN_WIDTH / 2, iconCy, Color::WHITE);
      drawTrashIcon(trashX + CH_ICON_BTN_WIDTH / 2, iconCy, trashColor);
   }
}

///
/// <summary>
/// Finds the settings grid button index for a CT_TYPE_TABLE preset index.
/// </summary>
/// <param name="typeIndex">CT_TYPE_TABLE index (or CUSTOM_CT_TYPE_INDEX).</param>
/// <returns>Display button index, or NUM_DISPLAY_AMP_OPTIONS if hidden or custom.</returns>
///
size_t findDisplayAmpIndex(uint8_t typeIndex)
{
   for (size_t i = 0; i < NUM_DISPLAY_AMP_OPTIONS; i++)
   {
      if (DISPLAY_CT_TYPE_INDICES[i] == typeIndex)
      {
         return i;
      }
   }
   return NUM_DISPLAY_AMP_OPTIONS;
}

///
/// <summary>
/// Draws a single CT type preset button in the settings grid.
/// </summary>
/// <param name="displayIndex">Button index (0 to NUM_DISPLAY_AMP_OPTIONS - 1).</param>
///
void drawSettingsAmpBox(size_t displayIndex)
{
   const size_t typeIndex = DISPLAY_CT_TYPE_INDICES[displayIndex];
   const Rect16& rect = ampBoxRects[displayIndex];
   const bool selected = (ctTypeIndices[selectedSettingsChannel] == typeIndex);
   const Color bg = selected ? Color::DARKGREEN : Color::BLUE;
   const Color border = selected ? Color::WHITE : Color::GRAY;

   sketch.arduino.display.fillRoundRect(rect.left(), rect.top(), rect.width, rect.height, SETTINGS_CORNER_RADIUS, static_cast<uint16_t>(bg));
   sketch.arduino.display.drawRoundRect(rect.left(), rect.top(), rect.width, rect.height, SETTINGS_CORNER_RADIUS, static_cast<uint16_t>(border));
   if (selected)
   {
      sketch.arduino.display.drawRoundRect(rect.left() + 1, rect.top() + 1, rect.width - 2, rect.height - 2, SETTINGS_CORNER_RADIUS, static_cast<uint16_t>(border));
   }

   const char* label = CT_TYPE_TABLE[typeIndex].displayName;
   uint8_t labelTextSize = TABLE_TEXT_SIZE;
   sketch.arduino.setTextSize(labelTextSize);
   int16_t tw = sketch.arduino.display.textWidth(label);
   if (tw > rect.width - 8)
   {
      labelTextSize = FOOTER_SIZE;
      sketch.arduino.setTextSize(labelTextSize);
      tw = sketch.arduino.display.textWidth(label);
   }

   const int16_t labelTextH = sketch.arduino.charH(labelTextSize);
   sketch.arduino.display.setTextColor(static_cast<uint16_t>(Color::WHITE), static_cast<uint16_t>(bg));
   sketch.arduino.display.setCursor(rect.left() + (rect.width - tw) / 2, rect.top() + (rect.height - labelTextH) / 2);
   sketch.arduino.display.print(label);
}

///
/// <summary>
/// Draws a single 120V/240V circuit voltage toggle button in the settings view.
/// </summary>
/// <param name="index">Voltage option index (0 = 120V, 1 = 240V).</param>
///
void drawSettingsVoltageBox(size_t index)
{
   constexpr std::array<const char*, NUM_VOLTAGE_OPTIONS> VOLTAGE_LABELS = { "120V", "240V" };
   const Rect16& rect = voltageBoxRects[index];
   const bool selected = (ct240V[selectedSettingsChannel] == (index == 1));
   const Color bg = selected ? Color::DARKGREEN : Color::BLUE;
   const Color border = selected ? Color::WHITE : Color::GRAY;

   sketch.arduino.display.fillRoundRect(rect.left(), rect.top(), rect.width, rect.height, SETTINGS_CORNER_RADIUS, static_cast<uint16_t>(bg));
   sketch.arduino.display.drawRoundRect(rect.left(), rect.top(), rect.width, rect.height, SETTINGS_CORNER_RADIUS, static_cast<uint16_t>(border));
   if (selected)
   {
      sketch.arduino.display.drawRoundRect(rect.left() + 1, rect.top() + 1, rect.width - 2, rect.height - 2, SETTINGS_CORNER_RADIUS, static_cast<uint16_t>(border));
   }

   sketch.arduino.setTextSize(TABLE_TEXT_SIZE);
   const int16_t voltTextH = sketch.arduino.charH(TABLE_TEXT_SIZE);
   const char* label = VOLTAGE_LABELS[index];
   const int16_t tw = sketch.arduino.display.textWidth(label);
   sketch.arduino.display.setTextColor(static_cast<uint16_t>(Color::WHITE), static_cast<uint16_t>(bg));
   sketch.arduino.display.setCursor(rect.left() + (rect.width - tw) / 2, rect.top() + (rect.height - voltTextH) / 2);
   sketch.arduino.display.print(label);
}

///
/// <summary>
/// Redraws all detail controls (CT type buttons, voltage buttons, and the selected
/// channel box's action icons) for the currently selected channel without clearing the screen.
/// </summary>
///
void drawSettingsSelectedChannelDetails()
{
   sketch.arduino.startWrite();
   for (size_t i = 0; i < NUM_DISPLAY_AMP_OPTIONS; i++)
   {
      drawSettingsAmpBox(i);
   }
   for (size_t i = 0; i < NUM_VOLTAGE_OPTIONS; i++)
   {
      drawSettingsVoltageBox(i);
   }
   drawSettingsChannelBox(selectedSettingsChannel);
   sketch.arduino.endWrite();
}

///
/// <summary>
/// Selects a CT channel in the settings view and incrementally redraws only the
/// affected channel boxes and detail controls when the settings view is active.
/// </summary>
/// <param name="channel">Channel index (0 to 15) to select.</param>
///
void selectSettingsChannel(size_t channel)
{
   if (selectedSettingsChannel == channel)
   {
      return;
   }

   size_t prevChannel = selectedSettingsChannel;
   uint8_t prevCtType = ctTypeIndices[prevChannel];
   bool prev240V = ct240V[prevChannel];
   selectedSettingsChannel = channel;

   if (!showingSettings)
   {
      return;
   }

   sketch.arduino.startWrite();
   drawSettingsChannelBox(prevChannel);
   drawSettingsChannelBox(channel);

   uint8_t newCtType = ctTypeIndices[channel];
   if (prevCtType != newCtType)
   {
      size_t prevDisplayIndex = findDisplayAmpIndex(prevCtType);
      if (prevDisplayIndex < NUM_DISPLAY_AMP_OPTIONS)
      {
         drawSettingsAmpBox(prevDisplayIndex);
      }
      size_t newDisplayIndex = findDisplayAmpIndex(newCtType);
      if (newDisplayIndex < NUM_DISPLAY_AMP_OPTIONS)
      {
         drawSettingsAmpBox(newDisplayIndex);
      }
   }

   if (prev240V != ct240V[channel])
   {
      drawSettingsVoltageBox(0);
      drawSettingsVoltageBox(1);
   }

   sketch.arduino.endWrite();
}

///
/// <summary>
/// Synchronizes cached physical CT connection states with the sensor so plug events
/// that occurred while a modal editor was open do not retroactively change selection.
/// </summary>
///
void syncLastPhysicalConnected()
{
   for (size_t i = 0; i < NUM_CT_INPUTS; i++)
   {
      lastPhysicalConnected[i] = powerSensor.isPhysicallyConnected(i);
   }
}

///
/// <summary>
/// Draws the touch configuration view:
/// - Top row: "Configure" heading.
/// - Upper portion: 16 channel buttons (2x8 column-major grid: 1-8 left, 9-16 right)
///   showing channel numbers and names, with plugged-in CTs shown in white and the
///   selected channel highlighted with a pencil (edit) icon on its left and a trash can
///   (clear) icon on its right.
/// - Middle portion: the selected channel's CT type preset buttons and 120V/240V circuit
///   voltage toggle buttons.
/// - Lower portion: full-width "OK" button to return to the main power view.
/// </summary>
///
void drawSettingsView()
{
   sketch.arduino.startWrite();
   sketch.arduino.clearDisplay();
   sketch.arduino.setTextSize(HEADER_SIZE);
   sketch.arduino.setCursor(0, 0);
   sketch.arduino.println("Configure", Color::HEADING);

   const int16_t screenW = sketch.arduino.width();
   const int16_t screenH = sketch.arduino.height();
   const int16_t contentW = screenW - 2 * SETTINGS_MARGIN_X;

   constexpr int16_t SETTINGS_LABEL_GAP = 4;
   constexpr int16_t SETTINGS_MIN_OPTION_BOX_HEIGHT = 32;

   int16_t y = sketch.arduino.charH(HEADER_SIZE) + SETTINGS_GAP;

   // Upper portion: 16 channel buttons (2 columns x 8 rows: 1-8 left, 9-16 right)
   settingsChannelHeaderY = y;
   drawSettingsChannelHeader();
   y = settingsChannelHeaderY + sketch.arduino.charH(FOOTER_SIZE) + SETTINGS_LABEL_GAP;

   const int16_t chBoxW = (contentW - static_cast<int16_t>(CHANNEL_GRID_COLS - 1) * SETTINGS_GAP) / static_cast<int16_t>(CHANNEL_GRID_COLS);
   const int16_t chBoxH = SETTINGS_CH_BOX_HEIGHT;

   for (size_t i = 0; i < NUM_CT_INPUTS; i++)
   {
      const size_t col = i / CHANNEL_GRID_ROWS;
      const size_t row = i % CHANNEL_GRID_ROWS;
      const int16_t bx = SETTINGS_MARGIN_X + static_cast<int16_t>(col) * (chBoxW + SETTINGS_GAP);
      const int16_t by = y + static_cast<int16_t>(row) * (chBoxH + SETTINGS_CH_ROW_GAP);
      channelBoxRects[i] = Rect16(bx, by, chBoxW, chBoxH);
      drawSettingsChannelBox(i);
   }

   y += static_cast<int16_t>(CHANNEL_GRID_ROWS) * chBoxH + static_cast<int16_t>(CHANNEL_GRID_ROWS - 1) * SETTINGS_CH_ROW_GAP + SETTINGS_SECTION_GAP;

   // Bottom full-width OK button
   const int16_t okBoxH = SETTINGS_OK_BOX_HEIGHT;
   okBoxRect = Rect16(SETTINGS_MARGIN_X, screenH - SETTINGS_MARGIN_X - okBoxH, contentW, okBoxH);
   sketch.arduino.display.fillRoundRect(
      okBoxRect.left(),
      okBoxRect.top(),
      okBoxRect.width,
      okBoxRect.height,
      SETTINGS_CORNER_RADIUS,
      static_cast<uint16_t>(Color::DARKGREEN));
   sketch.arduino.display.drawRoundRect(
      okBoxRect.left(),
      okBoxRect.top(),
      okBoxRect.width,
      okBoxRect.height,
      SETTINGS_CORNER_RADIUS,
      static_cast<uint16_t>(Color::WHITE));

   // Selected channel's CT type and 120V/240V voltage sections
   const int16_t footerH = sketch.arduino.charH(FOOTER_SIZE);
   const int16_t sectionOverhead =
      (footerH + SETTINGS_LABEL_GAP) +
      static_cast<int16_t>(AMP_GRID_ROWS - 1) * SETTINGS_GAP +
      SETTINGS_SECTION_GAP +
      (footerH + SETTINGS_LABEL_GAP) +
      SETTINGS_SECTION_GAP;
   const int16_t availButtonRowsH = okBoxRect.top() - y - sectionOverhead;
   int16_t optionBoxH = availButtonRowsH / static_cast<int16_t>(AMP_GRID_ROWS + 1);
   if (optionBoxH > SETTINGS_OPTION_BOX_HEIGHT)
   {
      optionBoxH = SETTINGS_OPTION_BOX_HEIGHT;
   }
   if (optionBoxH < SETTINGS_MIN_OPTION_BOX_HEIGHT)
   {
      optionBoxH = SETTINGS_MIN_OPTION_BOX_HEIGHT;
   }

   sketch.arduino.setTextSize(FOOTER_SIZE);
   sketch.arduino.setCursor(SETTINGS_MARGIN_X, y);
   sketch.arduino.println("CT Type", Color::SUB_LABEL);
   y = sketch.arduino.getCursorY() + SETTINGS_LABEL_GAP;

   const int16_t ampBoxH = optionBoxH;
   const int16_t ampBoxW = (contentW - static_cast<int16_t>(AMP_GRID_COLS - 1) * SETTINGS_GAP) / static_cast<int16_t>(AMP_GRID_COLS);

   for (size_t i = 0; i < NUM_DISPLAY_AMP_OPTIONS; i++)
   {
      const size_t col = i % AMP_GRID_COLS;
      const size_t row = i / AMP_GRID_COLS;
      const int16_t bx = SETTINGS_MARGIN_X + static_cast<int16_t>(col) * (ampBoxW + SETTINGS_GAP);
      const int16_t by = y + static_cast<int16_t>(row) * (ampBoxH + SETTINGS_GAP);
      ampBoxRects[i] = Rect16(bx, by, ampBoxW, ampBoxH);
      drawSettingsAmpBox(i);
   }

   y += static_cast<int16_t>(AMP_GRID_ROWS) * ampBoxH + static_cast<int16_t>(AMP_GRID_ROWS - 1) * SETTINGS_GAP + SETTINGS_SECTION_GAP;

   sketch.arduino.setTextSize(FOOTER_SIZE);
   sketch.arduino.setCursor(SETTINGS_MARGIN_X, y);
   sketch.arduino.println("Voltage", Color::SUB_LABEL);
   y = sketch.arduino.getCursorY() + SETTINGS_LABEL_GAP;

   const int16_t voltBoxW = (contentW - static_cast<int16_t>(NUM_VOLTAGE_OPTIONS - 1) * SETTINGS_GAP) / static_cast<int16_t>(NUM_VOLTAGE_OPTIONS);
   const int16_t voltBoxH = optionBoxH;

   for (size_t i = 0; i < NUM_VOLTAGE_OPTIONS; i++)
   {
      const int16_t bx = SETTINGS_MARGIN_X + static_cast<int16_t>(i) * (voltBoxW + SETTINGS_GAP);
      voltageBoxRects[i] = Rect16(bx, y, voltBoxW, voltBoxH);
      drawSettingsVoltageBox(i);
   }

   sketch.arduino.setTextSize(TABLE_TEXT_SIZE);
   const int16_t buttonTextH = sketch.arduino.charH(TABLE_TEXT_SIZE);
   sketch.arduino.display.setTextColor(static_cast<uint16_t>(Color::WHITE), static_cast<uint16_t>(Color::DARKGREEN));
   const int16_t okTw = sketch.arduino.display.textWidth("OK");
   sketch.arduino.display.setCursor(okBoxRect.left() + (okBoxRect.width - okTw) / 2, okBoxRect.top() + (okBoxRect.height - buttonTextH) / 2);
   sketch.arduino.display.print("OK");
   sketch.arduino.endWrite();
}

///
/// <summary>
/// Edits the device location and optional display-only unit, persists changes, and refreshes
/// telemetry topics when the location changes.
/// </summary>
///
void editDeviceLocationTouch()
{
   String kbTitle = "Enter Location";
   String initialText = sketch.location();
   uint8_t selectedUnit = deviceUnit;

   while (true)
   {
      bool cancelled = false;
      String entered = sketch.arduino.promptTouchText(
         kbTitle.c_str(),
         initialText,
         DISPLAY_REVERT_TIMEOUT_M * MS_PER_MINUTE,
         true,
         false,
         &cancelled,
         &selectedUnit,
         NUM_DEVICE_UNITS,
         "Unit:");
      if (cancelled)
      {
         return;
      }
      entered.trim();
      if (entered.indexOf('/') >= 0)
      {
         kbTitle = "No '/' allowed - try again";
         initialText = entered;
         continue;
      }
      if (entered.length() > 0 && entered != sketch.location())
      {
         sketch.setLocation(entered.c_str());
         refreshTelemetryTopics();
      }
      if (selectedUnit != deviceUnit)
      {
         saveDeviceUnit(selectedUnit);
      }
      return;
   }
}

///
/// <summary>
/// Opens the on-screen touch numeric keypad to calibrate AC line voltage (vScale)
/// directly on the device or reset vScale back to DEFAULT_VOLTAGE_SCALE, persisting
/// the change to NVS immediately.
/// </summary>
///
void editLineVoltageTouch()
{
   std::ostringstream title;
   if (powerSensor.voltageConnected())
   {
      title << std::fixed;
      title.precision(1);
      title << "Line Voltage (" << powerSensor.lineVoltage() << "V)";
   }
   else
   {
      title << "Line Voltage";
   }
   std::string promptTitle = title.str();

   while (true)
   {
      bool cancelled = false;
      bool resetToDefault = false;
      String entered = sketch.arduino.promptTouchNumber(
         promptTitle.c_str(),
         "",
         true,
         DISPLAY_REVERT_TIMEOUT_M * MS_PER_MINUTE,
         true,
         false,
         &cancelled,
         "Reset to Default",
         &resetToDefault);
      if (cancelled)
      {
         return;
      }

      if (resetToDefault)
      {
         saveVoltageScale(MuxAdcPowerSensor::DEFAULT_VOLTAGE_SCALE);
         displayedLineVoltage = NAN;
         return;
      }

      entered.trim();
      char* endPtr = nullptr;
      float actualVolts = std::strtof(entered.c_str(), &endPtr);
      if (endPtr != entered.c_str() && *endPtr == '\0' && std::isfinite(actualVolts) && actualVolts > 0.0f)
      {
         if (powerSensor.voltageConnected() && powerSensor.voltageSensorRmsVolts() > 0.0f)
         {
            saveVoltageScale(actualVolts / powerSensor.voltageSensorRmsVolts());
            displayedLineVoltage = NAN;
         }
         return;
      }

      promptTitle = "Invalid - Line Voltage (V)";
   }
}

///
/// <summary>
/// Opens the on-screen touch keyboard directly to edit the location for a channel.
/// </summary>
/// <param name="ch">Channel index (0 to 15).</param>
///
void editChannelLocationTouch(size_t ch)
{
   ASSERT(ch < NUM_CT_INPUTS);

   String kbTitle = "Location " + String(ch + 1);
   String initialText = String(ctLocations[ch]);

   while (true)
   {
      bool cancelled = false;
      String entered = sketch.arduino.promptTouchText(
         kbTitle.c_str(),
         initialText,
         DISPLAY_REVERT_TIMEOUT_M * MS_PER_MINUTE,
         true,
         true,
         &cancelled);
      if (cancelled)
      {
         return;
      }
      entered.trim();
      bool clear = (entered.length() == 0) || isClearLocationValue(entered.c_str());
      const char* newLoc = clear ? "" : entered.c_str();
      if (strchr(newLoc, '/') != nullptr)
      {
         kbTitle = "No '/' allowed - try again";
         initialText = entered;
         continue;
      }
      int duplicateChannel = findDuplicateChannel(ch, newLoc);
      if (duplicateChannel < 0)
      {
         saveCtLocation(ch, newLoc);
         return;
      }

      kbTitle = "Used by Ch " + String(duplicateChannel + 1) + " - try again";
      initialText = entered;
   }
}

///
/// <summary>
/// Redraws the settings view when its selected channel's CT preset changes remotely.
/// </summary>
/// <param name="inputIndex">Channel index (0 to 15).</param>
///
void refreshCtSettingsDisplay(size_t inputIndex)
{
   if (displayReady && showingSettings && selectedSettingsChannel == inputIndex)
   {
      drawSettingsSelectedChannelDetails();
   }
}

///
/// <summary>
/// Refreshes the active screen after a bulk ImportConfig completes.
/// </summary>
///
void refreshDisplayAfterImport()
{
   if (!displayReady)
   {
      return;
   }

   if (showingSettings)
   {
      swapSourceChannel = NO_SWAP_CHANNEL;
      drawSettingsView();
   }
   else
   {
      refreshTelemetryButtonDisplay();
   }
}

///
/// <summary>
/// Determines whether a channel's telemetry topic is currently unable to publish
/// (telemetry disconnected, topic rejected, or creation acknowledgment timed out).
/// </summary>
/// <param name="handle">Telemetry topic handle for the channel.</param>
/// <returns>True when telemetry is enabled and the topic is in an error/disconnected state.</returns>
///
bool isChannelTopicError(TelemetryTopicHandle handle)
{
   return telemetryEnabled &&
          handle.isValid() &&
          sketch.client() != nullptr &&
          sketch.client()->hasTopicError(handle);
}

constexpr std::array<Color, NUM_AMP_OPTIONS> CT_TYPE_COLORS = {
   Color::CYAN,   // 20SC
   Color::LIME,   // 30SC
   Color::YELLOW, // 100R
   Color::ORANGE, // 100SC
   Color::ORCHID, // 100NH
};

///
/// <summary>
/// Returns the display color for a configured circuit voltage value (120V vs 240V).
/// </summary>
/// <param name="volts">Configured circuit voltage (120 or 240).</param>
/// <returns>Display color for the voltage value.</returns>
///
Color colorForVoltage(uint16_t volts)
{
   return volts >= CIRCUIT_VOLTAGE_240V ? Color::ORANGE : Color::LIME;
}

///
/// <summary>
/// Returns the display color for a CT type label so each CT preset, derived channel,
/// and custom calibration stands out at a glance.
/// </summary>
/// <param name="ctType">CT type label (e.g. "20SC", "100SC", "derived", "custom").</param>
/// <returns>Display color for the CT type.</returns>
///
Color colorForCtType(const char* ctType)
{
   ASSERT(ctType != nullptr);

   for (size_t i = 0; i < NUM_AMP_OPTIONS; i++)
   {
      if (strcmp(ctType, CT_TYPE_TABLE[i].displayName) == 0)
      {
         return CT_TYPE_COLORS[i];
      }
   }

   if (strcmp(ctType, "derived") == 0)
   {
      return Color::SKYBLUE;
   }

   return Color::HOTPINK;
}

///
/// <summary>
/// Prints a single channel row's label and active value column (Watts, Amps, circuit Volts,
/// or CT type) on the main display. Labels longer than LOCATION_COL_WIDTH are truncated to
/// avoid Format overflow. Labels render in red when the channel's telemetry topic cannot
/// publish (disconnected, rejected, or timed out). When a CT is physically plugged in before
/// its first full measurement completes, placeholder dashes render in white instead of gray
/// so plug-in feedback is immediate.
/// </summary>
/// <param name="label">Channel location label.</param>
/// <param name="hasReading">True if the channel has a latched live reading.</param>
/// <param name="physicallyConnected">True if a CT jack is physically detected on the channel.</param>
/// <param name="amps">RMS current in Amps.</param>
/// <param name="watts">Real power in Watts.</param>
/// <param name="volts">Configured circuit voltage (120 or 240).</param>
/// <param name="ctType">Configured CT type name (or "custom"/"derived").</param>
/// <param name="topicError">True when the channel's telemetry topic is disconnected, rejected, or timed out.</param>
///
void drawChannelValueRow(
   const char* label,
   bool hasReading,
   bool physicallyConnected,
   float amps,
   float watts,
   uint16_t volts,
   const char* ctType,
   bool topicError)
{
   ASSERT(label != nullptr);
   ASSERT(ctType != nullptr);

   std::string displayLabel(label);
   if (displayLabel.length() > LOCATION_COL_WIDTH)
   {
      displayLabel.resize(LOCATION_COL_WIDTH);
   }
   sketch.arduino.print(displayLabel, rowLocationFormat, topicError ? Color::RED : Color::LABEL);

   if (displayValueMode == DisplayValueMode::VOLTS)
   {
      Color voltsColor = (physicallyConnected || hasReading) ? colorForVoltage(volts) : Color::GRAY;
      sketch.arduino.printlnR(volts, rowVoltsFormat, voltsColor);
      return;
   }

   if (displayValueMode == DisplayValueMode::CT_TYPE)
   {
      Color ctColor = (physicallyConnected || hasReading) ? colorForCtType(ctType) : Color::GRAY;
      sketch.arduino.printlnR(rowCtTypeFormat.toString(ctType), ctColor);
      return;
   }

   if (hasReading)
   {
      if (displayValueMode == DisplayValueMode::AMPS)
      {
         sketch.arduino.printlnR(amps, rowAmpsFormat, Color::VALUE2);
      }
      else
      {
         sketch.arduino.printlnR(watts, rowWattsFormat, Color::VALUE);
      }
   }
   else
   {
      const Format& valueFormat = displayValueMode == DisplayValueMode::AMPS ? rowAmpsFormat : rowWattsFormat;
      Color placeholderColor = physicallyConnected ? Color::WHITE : Color::GRAY;
      sketch.arduino.printlnR(valueFormat.toNoValueString(), placeholderColor);
   }
}

///
/// <summary>
/// Renders the upper-right live AC voltage, lower-left device location, and a 3-column table of all 16 CT inputs on the display:
/// Column 1: Channel number (1-16, white when physically plugged in, gray when unplugged)
/// Column 2: Configured location name
/// Column 3: Real power (W), RMS current (A), circuit voltage (120/240 V), or CT type (cycled by tapping the display)
/// </summary>
///
void updateDisplay()
{
   if (!displayReady)
   {
      return;
   }

   if (showingSettings)
   {
      for (size_t i = 0; i < NUM_CT_INPUTS; i++)
      {
         if (powerSensor.isPhysicallyConnected(i) != settingsChannelConnected[i])
         {
            drawSettingsChannelBox(i);
         }
      }
      return;
   }

   sketch.arduino.startWrite();

   if (powerSensor.derivedChannelCount() != displayedDerivedCount)
   {
      int16_t topLimit = computeTableTopLimit();
      int16_t clearBottom = computeTelemetryButtonRect().top();
      sketch.arduino.display.fillRect(
         0,
         topLimit,
         sketch.arduino.width(),
         clearBottom - topLimit,
         static_cast<uint16_t>(Color::BLACK));
      displayedDerivedCount = powerSensor.derivedChannelCount();
      valueStartY = computeTableStartY();
   }

   if (sketch.location() != displayedDeviceLocation || deviceUnit != displayedDeviceUnit)
   {
      drawFooter();
   }

   drawMainLineVoltage();

   sketch.arduino.setCursor(0, valueStartY);
   sketch.arduino.setTextSize(TABLE_TEXT_SIZE);

   for (size_t i = 0; i < NUM_CT_INPUTS; i++)
   {
      bool physicallyConnected = powerSensor.isPhysicallyConnected(i);
      Color indexColor = physicallyConnected ? Color::WHITE : Color::SUB_LABEL;
      sketch.arduino.print(i + 1, rowIndexFormat, indexColor);
      drawChannelValueRow(
         ctLocations[i],
         powerSensor.isConnected(i),
         physicallyConnected,
         powerSensor.amps(i),
         powerSensor.watts(i),
         ct240V[i] ? CIRCUIT_VOLTAGE_240V : CIRCUIT_VOLTAGE_120V,
         ctTypeNameForChannel(i),
         isChannelTopicError(topicHandleForChannel(i)));
   }

   size_t numDerived = powerSensor.derivedChannelCount();
   for (size_t d = 0; d < numDerived; d++)
   {
      sketch.arduino.print(" + ", Color::SUB_LABEL);
      drawChannelValueRow(
         powerSensor.derivedChannelName(d),
         powerSensor.isDerivedConnected(d),
         false,
         powerSensor.derivedAmps(d),
         powerSensor.derivedWatts(d),
         CIRCUIT_VOLTAGE_120V,
         "derived",
         isChannelTopicError(topicHandleForDerivedChannel(d)));
   }

   sketch.arduino.endWrite();
}

///
/// <summary>
/// Sets the display backlight brightness level (0.0 to 1.0), updates dimmed state,
/// switches CPU speed between full speed (awake) and half speed (dimmed/off), and
/// resets the inactivity dim and screen-revert timers whenever the display is awake.
/// </summary>
/// <param name="level">Target backlight level from 0.0 (off) to 1.0 (full).</param>
/// <param name="dimmed">True if the display is dimmed or off; false if awake.</param>
///
void setDisplayBacklight(float level, bool dimmed)
{
   if (level < 0.0f)
   {
      level = 0.0f;
   }
   else if (level > 1.0f)
   {
      level = 1.0f;
   }

   displayBacklightLevel = level;
   displayDimmed = dimmed;
   if (level <= 0.0f)
   {
      sketch.arduino.displayOff();
   }
   else
   {
      sketch.arduino.displayLevel(level);
   }

   const uint16_t targetCpuMhz = dimmed ? CPU_DIM_FREQUENCY_MHZ : CPU_FULL_FREQUENCY_MHZ;
   if (getCpuFrequencyMhz() != targetCpuMhz)
   {
      if (!setCpuFrequencyMhz(targetCpuMhz))
      {
         Logger.log(
            "Failed to set CPU frequency to " + std::to_string(targetCpuMhz) +
               " MHz (running at " + std::to_string(getCpuFrequencyMhz()) +
               " MHz; supported: " + getSupportedCpuFrequencyMhz() + ")",
            LogSeverity::WARN);
      }
   }

   if (!dimmed)
   {
      displayDimTimer.reset();
      mainScreenRevertTimer.reset();
   }
}

///
/// <summary>
/// Formats the current display backlight percentage and state (on, dim, or off).
/// </summary>
/// <returns>Formatted backlight status string, e.g. "50% (on)" or "5% (dim)".</returns>
///
std::string formatBacklightStatus()
{
   int percent = static_cast<int>(std::lround(displayBacklightLevel * 100.0f));
   const char* state = displayBacklightLevel <= 0.0f ? "off" : (displayDimmed ? "dim" : "on");
   return std::to_string(percent) + "% (" + state + ")";
}

constexpr std::array<DeviceServerClient::CommandInfo, 3> SKETCH_COMMANDS = { {
   {
      "Backlight",
      "Gets or sets display backlight brightness (on, dim, off, or 0-100)",
      { "bl" },
      {
         { "level", "on, dim, off, or 0-100; omit to query", false },
      },
      false,
      { "Sketch" },
   },
   {
      "Wake",
      "Wakes the display backlight to active brightness and resets the dim timer",
      {},
      {},
      false,
      { "Sketch" },
   },
   {
      "VoltageWave",
      "Captures 100 raw 1 kHz AC voltage samples (min/max/mean, wideband vs 60 Hz RMS, raw mV)",
      { "vw" },
      {},
      false,
      { "Sketch" },
   },
} };

///
/// <summary>
/// Handles sketch-specific DeviceServer commands ("Wake", "Backlight", and "VoltageWave").
/// </summary>
/// <param name="command">Normalized command text received from DeviceServer.</param>
///
void onSketchCommand(const char* command)
{
   ASSERT(command != nullptr);

   std::istringstream stream(command);
   std::string verb;
   std::string arg;
   stream >> verb >> arg;

   if (strcasecmp(verb.c_str(), "Wake") == 0)
   {
      setDisplayBacklight(DISPLAY_ON_LEVEL, false);
      DeviceServerClient::respond(("backlight=" + formatBacklightStatus()).c_str());
      return;
   }

   if (strcasecmp(verb.c_str(), "VoltageWave") == 0)
   {
      DeviceServerClient::respond(powerSensor.captureVoltageWaveform().c_str());
      return;
   }

   if (strcasecmp(verb.c_str(), "Backlight") == 0)
   {
      if (arg.empty())
      {
         DeviceServerClient::respond(("backlight=" + formatBacklightStatus()).c_str());
         return;
      }

      if (strcasecmp(arg.c_str(), "on") == 0 || strcasecmp(arg.c_str(), "wake") == 0)
      {
         setDisplayBacklight(DISPLAY_ON_LEVEL, false);
      }
      else if (strcasecmp(arg.c_str(), "dim") == 0)
      {
         setDisplayBacklight(DISPLAY_DIM_LEVEL, true);
      }
      else if (strcasecmp(arg.c_str(), "off") == 0)
      {
         setDisplayBacklight(0.0f, true);
      }
      else
      {
         char* endPtr = nullptr;
         float percent = std::strtof(arg.c_str(), &endPtr);
         if (endPtr == arg.c_str() || *endPtr != '\0' || !std::isfinite(percent) || percent < 0.0f || percent > 100.0f)
         {
            DeviceServerClient::respond("Error: usage Backlight [on|dim|off|0-100]");
            return;
         }

         float level = percent / 100.0f;
         bool dimmed = (level <= DISPLAY_DIM_LEVEL);
         setDisplayBacklight(level, dimmed);
      }

      DeviceServerClient::respond(("backlight=" + formatBacklightStatus()).c_str());
      return;
   }

   DeviceServerClient::respond((std::string("Unknown command: ") + command).c_str());
}

///
/// <summary>
/// Reverts the display to the main power view showing Watts, clearing any active
/// settings or swap state.
/// </summary>
/// <param name="forceMainFrame">True to always redraw the full main frame (e.g. after a modal screen).</param>
///
void revertToMainWattsScreen(bool forceMainFrame = false)
{
   bool needMainFrame = forceMainFrame || showingSettings;
   swapSourceChannel = NO_SWAP_CHANNEL;
   heldChannel = NO_SWAP_CHANNEL;
   holdTriggeredSwap = false;
   holdingPowerHeader = false;
   holdTriggeredPause = false;
   showingSettings = false;
   displayValueMode = DisplayValueMode::WATTS;

   if (needMainFrame)
   {
      sketch.arduino.startWrite();
      drawMainFrame();
      updateDisplay();
      sketch.arduino.endWrite();
   }
   else
   {
      updateDisplay();
   }
}

///
/// <summary>
/// Completes a modal touch prompt (keyboard or numeric keypad): waits for finger release,
/// syncs CT plug states, and either reverts straight to the dimmed main Watts screen on
/// inactivity timeout or resets idle timers and redraws the caller's screen.
/// </summary>
/// <param name="returnToSettings">True to redraw the Configure view when not timed out; false for the main view.</param>
///
void finishTouchModal(bool returnToSettings)
{
   lgfx::touch_point_t tp;
   while (sketch.arduino.display.getTouch(&tp) > 0)
   {
      delay(10);
   }
   wasTouching = false;
   syncLastPhysicalConnected();

   if (sketch.arduino.lastPromptTimedOut())
   {
      revertToMainWattsScreen(true);
      setDisplayBacklight(DISPLAY_DIM_LEVEL, true);
      return;
   }

   displayDimTimer.reset();
   mainScreenRevertTimer.reset();
   if (returnToSettings)
   {
      drawSettingsView();
   }
   else
   {
      sketch.arduino.startWrite();
      drawMainFrame();
      updateDisplay();
      sketch.arduino.endWrite();
   }
}

///
/// <summary>
/// Polls capacitive touch input and sensor plug/unplug state to dim the backlight after
/// inactivity, revert all views to the main Watts screen after the 10-minute idle timeout,
/// wake to active brightness on touch or plug/unplug activity, cycle the main view between
/// Watts, Amps, Volts, and CT type, and open/close the gear settings view to edit channel
/// settings.
/// </summary>
///
void handleTouch()
{
   if (!displayReady)
   {
      return;
   }

   bool plugStateChanged = false;
   int newlyPluggedChannel = -1;
   for (size_t i = 0; i < NUM_CT_INPUTS; i++)
   {
      bool connected = powerSensor.isPhysicallyConnected(i);
      if (connected != lastPhysicalConnected[i])
      {
         lastPhysicalConnected[i] = connected;
         plugStateChanged = true;
         if (connected)
         {
            newlyPluggedChannel = static_cast<int>(i);
         }
      }
   }

   bool voltageNowConnected = powerSensor.voltageConnected();
   if (voltageNowConnected != lastVoltageConnected)
   {
      lastVoltageConnected = voltageNowConnected;
      plugStateChanged = true;
   }

   if (plugStateChanged)
   {
      displayDimTimer.reset();
      mainScreenRevertTimer.reset();
      if (displayDimmed)
      {
         setDisplayBacklight(DISPLAY_ON_LEVEL, false);
      }

      if (newlyPluggedChannel >= 0 && swapSourceChannel == NO_SWAP_CHANNEL && heldChannel == NO_SWAP_CHANNEL)
      {
         selectSettingsChannel(static_cast<size_t>(newlyPluggedChannel));
      }

      if (showingSettings)
      {
         for (size_t i = 0; i < NUM_CT_INPUTS; i++)
         {
            if (lastPhysicalConnected[i] != settingsChannelConnected[i])
            {
               drawSettingsChannelBox(i);
            }
         }
      }
      else if (voltageNowConnected != displayedVoltageConnected)
      {
         sketch.arduino.startWrite();
         drawMainLineVoltage();
         sketch.arduino.endWrite();
      }
   }

   lgfx::touch_point_t tp;
   bool touched = sketch.arduino.display.getTouch(&tp) > 0;
   bool tapped = touched && !wasTouching;
   wasTouching = touched;

   if (touched)
   {
      displayDimTimer.reset();
      mainScreenRevertTimer.reset();
   }
   else
   {
      heldChannel = NO_SWAP_CHANNEL;
      holdTriggeredSwap = false;
      holdingPowerHeader = false;
      holdTriggeredPause = false;
   }

   if (!tapped)
   {
      if (touched && !showingSettings && !displayDimmed && holdingPowerHeader && !holdTriggeredPause)
      {
         if (!onPowerHeader(tp.x, tp.y))
         {
            holdingPowerHeader = false;
         }
         else if (powerHeaderHoldTimer.ready())
         {
            holdTriggeredPause = true;
            holdingPowerHeader = false;
            saveTelemetryEnabled(false);
         }
         return;
      }

      if (touched && showingSettings && !displayDimmed && heldChannel != NO_SWAP_CHANNEL && !holdTriggeredSwap)
      {
         if (!inRect(channelBoxRects[heldChannel], tp.x, tp.y))
         {
            heldChannel = NO_SWAP_CHANNEL;
         }
         else if (channelHoldTimer.ready())
         {
            swapSourceChannel = heldChannel;
            holdTriggeredSwap = true;
            drawSettingsChannelHeader();
            drawSettingsChannelBox(swapSourceChannel);
         }
         return;
      }

      if (!displayDimmed && displayDimTimer.ready())
      {
         setDisplayBacklight(DISPLAY_DIM_LEVEL, true);
      }
      if ((showingSettings || displayValueMode != DisplayValueMode::WATTS) && mainScreenRevertTimer.ready())
      {
         revertToMainWattsScreen();
      }
      return;
   }

   if (displayDimmed)
   {
      setDisplayBacklight(DISPLAY_ON_LEVEL, false);
      return;
   }

   if (!showingSettings)
   {
      if (onGear(tp.x, tp.y))
      {
         swapSourceChannel = NO_SWAP_CHANNEL;
         heldChannel = NO_SWAP_CHANNEL;
         holdTriggeredSwap = false;
         holdingPowerHeader = false;
         holdTriggeredPause = false;
         showingSettings = true;
         drawSettingsView();
      }
      else if (inRect(mainVoltageRect, tp.x, tp.y))
      {
         bool hasCustomScale = std::fabs(powerSensor.voltageScale() - MuxAdcPowerSensor::DEFAULT_VOLTAGE_SCALE) >= 0.5f;
         if (powerSensor.voltageConnected() || hasCustomScale)
         {
            editLineVoltageTouch();
            finishTouchModal(false);
         }
      }
      else if (onPowerHeader(tp.x, tp.y))
      {
         if (telemetryEnabled)
         {
            holdingPowerHeader = true;
            holdTriggeredPause = false;
            powerHeaderHoldTimer.reset();
         }
      }
      else if (inRect(mainLocationRect, tp.x, tp.y))
      {
         editDeviceLocationTouch();
         finishTouchModal(false);
      }
      else if (!telemetryEnabled && inRect(telemetryButtonRect, tp.x, tp.y))
      {
         saveTelemetryEnabled(true);
      }
      else
      {
         displayValueMode = static_cast<DisplayValueMode>(
            (static_cast<uint8_t>(displayValueMode) + 1) % static_cast<uint8_t>(DisplayValueMode::COUNT));
         updateDisplay();
      }
      return;
   }

   for (size_t i = 0; i < NUM_CT_INPUTS; i++)
   {
      if (inRect(channelBoxRects[i], tp.x, tp.y))
      {
         if (swapSourceChannel != NO_SWAP_CHANNEL)
         {
            size_t sourceCh = swapSourceChannel;
            swapSourceChannel = NO_SWAP_CHANNEL;
            heldChannel = NO_SWAP_CHANNEL;
            if (sourceCh != i)
            {
               size_t prevSelected = selectedSettingsChannel;
               swapChannels(sourceCh, i);
               selectedSettingsChannel = i;
               drawSettingsChannelHeader();
               drawSettingsChannelBox(sourceCh);
               drawSettingsChannelBox(i);
               if (prevSelected != sourceCh && prevSelected != i)
               {
                  drawSettingsChannelBox(prevSelected);
               }
               drawSettingsSelectedChannelDetails();
            }
            else
            {
               drawSettingsChannelHeader();
               drawSettingsChannelBox(sourceCh);
            }
            return;
         }

         if (i == selectedSettingsChannel)
         {
            if (inRect(selectedEditIconRect, tp.x, tp.y))
            {
               heldChannel = NO_SWAP_CHANNEL;
               holdTriggeredSwap = false;
               editChannelLocationTouch(selectedSettingsChannel);
               finishTouchModal(true);
               return;
            }

            if (inRect(selectedTrashIconRect, tp.x, tp.y))
            {
               heldChannel = NO_SWAP_CHANNEL;
               holdTriggeredSwap = false;
               if (!isChannelAtDefaults(selectedSettingsChannel))
               {
                  clearChannelSettings(selectedSettingsChannel);
                  drawSettingsSelectedChannelDetails();
               }
               return;
            }
         }

         heldChannel = i;
         holdTriggeredSwap = false;
         channelHoldTimer.reset();
         selectSettingsChannel(i);
         return;
      }
   }

   if (swapSourceChannel != NO_SWAP_CHANNEL)
   {
      size_t prevSwap = swapSourceChannel;
      swapSourceChannel = NO_SWAP_CHANNEL;
      drawSettingsChannelHeader();
      drawSettingsChannelBox(prevSwap);
   }

   if (inRect(okBoxRect, tp.x, tp.y))
   {
      heldChannel = NO_SWAP_CHANNEL;
      holdTriggeredSwap = false;
      showingSettings = false;
      sketch.arduino.startWrite();
      drawMainFrame();
      updateDisplay();
      sketch.arduino.endWrite();
      return;
   }

   for (size_t i = 0; i < NUM_DISPLAY_AMP_OPTIONS; i++)
   {
      if (inRect(ampBoxRects[i], tp.x, tp.y))
      {
         const size_t typeIndex = DISPLAY_CT_TYPE_INDICES[i];
         if (ctTypeIndices[selectedSettingsChannel] != typeIndex)
         {
            uint8_t prevCtType = ctTypeIndices[selectedSettingsChannel];
            saveCtPreset(selectedSettingsChannel, typeIndex);
            sketch.arduino.startWrite();
            size_t prevDisplayIndex = findDisplayAmpIndex(prevCtType);
            if (prevDisplayIndex < NUM_DISPLAY_AMP_OPTIONS)
            {
               drawSettingsAmpBox(prevDisplayIndex);
            }
            drawSettingsAmpBox(i);
            drawSettingsChannelBox(selectedSettingsChannel);
            sketch.arduino.endWrite();
         }
         return;
      }
   }

   for (size_t i = 0; i < NUM_VOLTAGE_OPTIONS; i++)
   {
      if (inRect(voltageBoxRects[i], tp.x, tp.y))
      {
         const bool want240V = (i == 1);
         if (ct240V[selectedSettingsChannel] != want240V)
         {
            saveCt240V(selectedSettingsChannel, want240V);
            sketch.arduino.startWrite();
            drawSettingsVoltageBox(0);
            drawSettingsVoltageBox(1);
            drawSettingsChannelBox(selectedSettingsChannel);
            sketch.arduino.endWrite();
         }
         return;
      }
   }
}

void setup()
{
   loadChannelConfig();

   sketch.addSensor("PowerSensor", []() { return powerSensor.begin(); });
   sketch.setValueSource(getPrimaryTelemetryWatts);
   sketch.onSiteResolved([]()
   {
      telemetryTopicsResolved = true;
      refreshTelemetryTopics();
   });
   sketch.onExtraConfig(getExtraConfigText, trySetExtraConfig, startInteractiveChannelPrompts);
   sketch.onConfigTransfer(exportExtraConfig, beforeImportConfig, afterImportConfig);
   sketch.onReadings(
      []() { return "backlight=" + formatBacklightStatus() + "\n" + powerSensor.formatReadings(); },
      "Reports real power (W), RMS current (A), power factor, AC line voltage (V), and backlight state");
   sketch.setCommandHandler(onSketchCommand, SKETCH_COMMANDS.data(), SKETCH_COMMANDS.size());
   sketch.arduino.setRotation(DisplayRotation::PORTRAIT_FLIP);

   sketch.begin();
   setDisplayBacklight(DISPLAY_ON_LEVEL, false);
   sketch.completeInitialization();

   // Draw static heading, live AC voltage, gear icon, telemetry button, and footer after completeInitialization() clears the startup screen
   drawMainFrame();

   displayReady = true;
   updateDisplay();
   syncLastPhysicalConnected();
   lastVoltageConnected = powerSensor.voltageConnected();
   displayDimTimer.reset();
   mainScreenRevertTimer.reset();
}

void loop()
{
   handleTouch();

   if (updateTimer.ready())
   {
      updateDisplay();

      if (telemetryEnabled)
      {
         for (size_t i = 0; i < NUM_CT_INPUTS; i++)
         {
            bool isPrimary = primaryTelemetryKind == PrimaryTopicKind::CHANNEL && i == primaryTelemetryIndex;
            if (!isPrimary && channelTopics[i].isValid())
            {
               sketch.submit(channelTopics[i], powerSensor.watts(i));
            }
         }

         size_t numCombined = powerSensor.combinedChannelCount();
         for (size_t c = 0; c < numCombined; c++)
         {
            bool isPrimary = primaryTelemetryKind == PrimaryTopicKind::COMBINED && c == primaryTelemetryIndex;
            if (!isPrimary && combinedPowerTopics[c].isValid())
            {
               sketch.submit(combinedPowerTopics[c], powerSensor.combinedWatts(c));
            }
         }

         size_t numDerived = powerSensor.derivedChannelCount();
         for (size_t d = 0; d < numDerived; d++)
         {
            bool isPrimary = primaryTelemetryKind == PrimaryTopicKind::DERIVED && d == primaryTelemetryIndex;
            if (!isPrimary && derivedPowerTopics[d].isValid())
            {
               sketch.submit(derivedPowerTopics[d], powerSensor.derivedWatts(d));
            }
         }
      }
   }

   if (powerSensor.hasUrgentCalibrationUpdate() ||
       (powerSensor.hasCalibrationDriftUpdate() && autoCalSaveTimer.ready()))
   {
      saveAutoCalibration();
   }

   sketch.loop();
}
