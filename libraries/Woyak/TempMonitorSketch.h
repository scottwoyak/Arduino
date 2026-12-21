#pragma once

#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>

#include "I2C.h"
#include "I2CMultiplexor.h"
#include "MonitorSketch.h"
#include "TelemetryClient.h"
#include "TelemetryTaxonomy.h"
#include "TelemetryUnits.h"
#include "TempSensor.h"
#include "Timer.h"

///
/// <summary>
/// A MonitorSketch specialized for one or more temperature/humidity sensors (either a single
/// sensor directly on the I2C bus or up to MAX_CHANNELS auto-detected sensors behind an I2C
/// multiplexor). Owns the temperature (and optional humidity, dew point, and absolute
/// humidity) time-averaged Influx fields, samples all active sensors, publishes averaged
/// temperature telemetry, exposes "GetReadings", "Pause", and "Resume" DeviceServer
/// commands, and persists non-blocking sketch configuration (influx/telemetry intervals,
/// telemetry group, humidity enable, and per-channel names in multi-channel mode) via
/// Preferences and GetConfig/SetConfig. Shared by Temp_Monitor (headless single-sensor),
/// Temp_Monitor_Display (display single-sensor), and Temp_Multi_Monitor (headless
/// multi-channel).
/// </summary>
///
class TempMonitorSketch : public MonitorSketch
{
public:
   /// <summary>How often, in seconds, the time-averaged Influx fields are uploaded (and the averaging period of those fields).</summary>
   static constexpr uint8_t INFLUX_INTERVAL_S = 60;

   /// <summary>Decimal places used when uploading/reporting temperature and dew point.</summary>
   static constexpr uint8_t INFLUX_TEMP_DECIMAL_PLACES = 3;

   /// <summary>Decimal places used when uploading/reporting humidity and absolute humidity.</summary>
   static constexpr uint8_t INFLUX_HUMIDITY_DECIMAL_PLACES = 2;

   /// <summary>Maximum number of I2C multiplexor sensor channels supported in multi-channel mode.</summary>
   static constexpr uint8_t MAX_CHANNELS = 8;

   /// <summary>Default 7-bit I2C address of PCA9546A/TCA9546A/TCA9548A multiplexors.</summary>
   static constexpr uint8_t DEFAULT_MUX_ADDRESS = 0x70;

   /// <summary>Default interval, in seconds, between telemetry publications.</summary>
   static constexpr uint8_t DEFAULT_TELEMETRY_INTERVAL_S = 5;

   /// <summary>Maximum configurable upload/publish interval, in seconds (24 hours).</summary>
   static constexpr uint32_t MAX_INTERVAL_S = 86400;

private:
   /// <summary>Default interval, in milliseconds, between sensor samples.</summary>
   static constexpr uint16_t SENSOR_INTERVAL_MS = 5000;

   /// <summary>Decimal places used for published temperature telemetry topics.</summary>
   static constexpr uint8_t TELEMETRY_DECIMAL_PLACES = 2;

   /// <summary>Maximum rate, in samples per second, at which single-sensor temperature telemetry is published.</summary>
   static constexpr uint16_t TELEMETRY_PUBLISH_RATE_PER_SEC = 1;

   static constexpr auto GROUP_KEY = "group";
   static constexpr auto HUMIDITY_KEY = "humidity";
   static constexpr auto INFLUX_INTERVAL_KEY = "influx";
   static constexpr auto TELEMETRY_INTERVAL_KEY = "telemetry";

   static constexpr std::array<const char*, 7> TELEMETRY_GROUP_OPTIONS = { {
      TelemetryGroups::ENVIRONMENT,
      TelemetryGroups::HVAC,
      TelemetryGroups::AIR_QUALITY,
      TelemetryGroups::POWER,
      TelemetryGroups::PRESENCE,
      TelemetryGroups::GATE,
      TelemetryGroups::SYSTEM,
   } };

   static constexpr std::array<DeviceServerClient::CommandInfo, 2> TEMP_COMMANDS = { {
      { "Pause", "Pauses InfluxDB and telemetry uploads until Resume or restart", {}, {}, false, { "Sketch" } },
      { "Resume", "Resumes InfluxDB and telemetry uploads after Pause", {}, {}, false, { "Sketch" } },
   } };

   ///
   /// <summary>
   /// Per-channel sensor state, Influx fields, and telemetry topic handle.
   /// </summary>
   ///
   struct Channel
   {
      uint8_t muxChannel = 0;
      std::string name;
      std::string sensorLabel;
      TempSensor sensor;
      bool detected = false;
      InfluxField* tempField = nullptr;
      InfluxField* humField = nullptr;
      InfluxField* dewPointField = nullptr;
      InfluxField* absoluteHumidityField = nullptr;
      TelemetryTopicHandle topic;
   };

   std::array<Channel, MAX_CHANNELS> _channels;
   uint8_t _channelCount = 1;
   bool _useMux = false;
   uint8_t _muxAddress = DEFAULT_MUX_ADDRESS;
   I2CMultiplexor _mux{ DEFAULT_MUX_ADDRESS };
   bool _muxFound = false;
   std::string _muxAddressText;
   bool _allowEsp32Fallback = false;

   std::string _defaultTelemetryGroup = TelemetryGroups::ENVIRONMENT;
   std::string _telemetryGroup = TelemetryGroups::ENVIRONMENT;
   bool _defaultHumidityEnabled = true;
   bool _humidityEnabled = true;
   uint32_t _defaultInfluxIntervalS = INFLUX_INTERVAL_S;
   uint32_t _influxIntervalS = INFLUX_INTERVAL_S;
   uint32_t _defaultTelemetryIntervalS = DEFAULT_TELEMETRY_INTERVAL_S;
   uint32_t _telemetryIntervalS = DEFAULT_TELEMETRY_INTERVAL_S;
   bool _hasSampled = false;
   bool _telemetryNeedsInitialPublish = true;
   bool _paused = false;
   uint8_t _interactiveChannelIndex = 0;

   TimerSecs _uploadTimer{ INFLUX_INTERVAL_S };
   Timer _sensorTimer{ SENSOR_INTERVAL_MS };
   TimerSecs _telemetryPublishTimer{ DEFAULT_TELEMETRY_INTERVAL_S };
   TelemetryEventHandler _telemetryHandler;
   TelemetryPublisher* _telemetryClient = nullptr;

   /// <summary>The single instance, used by static bridge functions registered with addSensor() and promptShellLine().</summary>
   inline static TempMonitorSketch* _tempInstance = nullptr;

   ///
   /// <summary>
   /// Builds the default 0-based channel name ("Ch0".."Ch7") matching the multiplexor channel index.
   /// </summary>
   /// <param name="index">Zero-based multiplexor channel index.</param>
   /// <returns>Default channel name string.</returns>
   ///
   static std::string _defaultChannelName(uint8_t index)
   {
      return "Ch" + std::to_string(index);
   }

   ///
   /// <summary>
   /// Builds the Preferences / SetConfig key ("ch0".."ch7") matching the multiplexor channel index.
   /// </summary>
   /// <param name="index">Zero-based multiplexor channel index.</param>
   /// <returns>Channel configuration key string.</returns>
   ///
   static std::string _channelConfigKey(uint8_t index)
   {
      return "ch" + std::to_string(index);
   }

   ///
   /// <summary>
   /// Formats a 7-bit I2C address in hexadecimal (e.g. "0x70").
   /// </summary>
   /// <param name="address">7-bit I2C address.</param>
   /// <returns>Formatted hex address string.</returns>
   ///
   static std::string _formatHexAddress(uint8_t address)
   {
      std::ostringstream out;
      out << "0x" << std::hex << static_cast<uint16_t>(address);
      return out.str();
   }

   ///
   /// <summary>
   /// Formats a sensor's detected type and 7-bit I2C address (e.g. "BME280 (0x77)").
   /// </summary>
   /// <param name="sensor">Initialized temperature sensor to describe.</param>
   /// <returns>Formatted sensor type and hex I2C address.</returns>
   ///
   static std::string _formatSensorLabel(TempSensor* sensor)
   {
      ASSERT(sensor != nullptr);

      std::ostringstream out;
      out << sensor->type() << " (" << _formatHexAddress(sensor->address()) << ")";
      return out.str();
   }

   ///
   /// <summary>
   /// Matches a candidate group string case-insensitively against TELEMETRY_GROUP_OPTIONS.
   /// </summary>
   /// <param name="value">Candidate group name.</param>
   /// <returns>Canonical PascalCase group name if valid; otherwise nullptr.</returns>
   ///
   static const char* _matchTelemetryGroup(const std::string& value)
   {
      for (const char* option : TELEMETRY_GROUP_OPTIONS)
      {
         if (strcasecmp(option, value.c_str()) == 0)
         {
            return option;
         }
      }
      return nullptr;
   }

   ///
   /// <summary>
   /// Formats the list of valid telemetry group names for error messages.
   /// </summary>
   /// <returns>Comma-separated list of valid telemetry group names.</returns>
   ///
   static std::string _validTelemetryGroupsList()
   {
      std::string list;
      for (size_t i = 0; i < TELEMETRY_GROUP_OPTIONS.size(); i++)
      {
         if (i > 0)
         {
            list += ", ";
         }
         list += TELEMETRY_GROUP_OPTIONS[i];
      }
      return list;
   }

   ///
   /// <summary>
   /// Parses a boolean string ("on"/"off", "true"/"false", "1"/"0", "yes"/"no").
   /// </summary>
   /// <param name="value">Candidate boolean string.</param>
   /// <param name="parsed">Receives the parsed boolean value when valid.</param>
   /// <returns>True if value was recognized as a valid boolean; otherwise false.</returns>
   ///
   static bool _parseBoolValue(const std::string& value, bool* parsed)
   {
      ASSERT(parsed != nullptr);

      if (strcasecmp(value.c_str(), "on") == 0 ||
         strcasecmp(value.c_str(), "true") == 0 ||
         strcasecmp(value.c_str(), "yes") == 0 ||
         value == "1")
      {
         *parsed = true;
         return true;
      }

      if (strcasecmp(value.c_str(), "off") == 0 ||
         strcasecmp(value.c_str(), "false") == 0 ||
         strcasecmp(value.c_str(), "no") == 0 ||
         value == "0")
      {
         *parsed = false;
         return true;
      }

      return false;
   }

   ///
   /// <summary>
   /// Formats an interval in seconds for display in GetConfig and SetConfig messages
   /// (e.g. "60s", or "off" when 0).
   /// </summary>
   /// <param name="intervalS">Interval in seconds, or 0 for disabled.</param>
   /// <returns>Formatted interval string.</returns>
   ///
   static std::string _formatIntervalS(uint32_t intervalS)
   {
      if (intervalS == 0)
      {
         return "off";
      }
      return std::to_string(intervalS) + "s";
   }

   ///
   /// <summary>
   /// Parses an interval setting in seconds ("off"/"0"/"false"/"none" for 0, "default" for
   /// defaultIntervalS, or a positive integer with optional trailing 's' up to MAX_INTERVAL_S).
   /// </summary>
   /// <param name="value">Candidate interval string.</param>
   /// <param name="defaultIntervalS">Default value used when value is "default".</param>
   /// <param name="parsed">Receives the parsed interval in seconds when valid.</param>
   /// <returns>True if value was valid; otherwise false.</returns>
   ///
   static bool _parseIntervalValue(const std::string& value, uint32_t defaultIntervalS, uint32_t* parsed)
   {
      ASSERT(parsed != nullptr);

      if (value.empty())
      {
         return false;
      }

      if (strcasecmp(value.c_str(), "default") == 0)
      {
         *parsed = defaultIntervalS;
         return true;
      }

      if (strcasecmp(value.c_str(), "off") == 0 ||
         strcasecmp(value.c_str(), "false") == 0 ||
         strcasecmp(value.c_str(), "none") == 0 ||
         value == "0")
      {
         *parsed = 0;
         return true;
      }

      std::string numeric = value;
      if (numeric.back() == 's' || numeric.back() == 'S')
      {
         numeric.pop_back();
      }
      if (numeric.empty() || numeric.size() > 6)
      {
         return false;
      }

      for (char c : numeric)
      {
         if (c < '0' || c > '9')
         {
            return false;
         }
      }

      unsigned long raw = std::strtoul(numeric.c_str(), nullptr, 10);
      if (raw > MAX_INTERVAL_S)
      {
         return false;
      }

      *parsed = static_cast<uint32_t>(raw);
      return true;
   }

   ///
   /// <summary>
   /// Computes the sensor sampling interval in milliseconds: defaults to SENSOR_INTERVAL_MS,
   /// speeding up automatically if either enabled upload/publish interval is shorter.
   /// </summary>
   /// <returns>Sensor sampling interval in milliseconds.</returns>
   ///
   unsigned long _computeSensorIntervalMs() const
   {
      unsigned long intervalMs = SENSOR_INTERVAL_MS;
      if (_telemetryIntervalS > 0 && _telemetryIntervalS * 1000UL < intervalMs)
      {
         intervalMs = _telemetryIntervalS * 1000UL;
      }
      if (_influxIntervalS > 0 && _influxIntervalS * 1000UL < intervalMs)
      {
         intervalMs = _influxIntervalS * 1000UL;
      }
      return intervalMs;
   }

   ///
   /// <summary>
   /// Persists a string setting to Preferences under the sketch's namespace.
   /// </summary>
   /// <param name="key">Preferences key.</param>
   /// <param name="value">Value to store.</param>
   ///
   void _persistTempString(const char* key, const char* value)
   {
      ASSERT(key != nullptr);
      ASSERT(value != nullptr);

      _arduino->preferences.begin(_config.preferencesNamespace, false);
      _arduino->preferences.putString(key, value);
      _arduino->preferences.end();
   }

   ///
   /// <summary>
   /// Persists a boolean setting to Preferences under the sketch's namespace.
   /// </summary>
   /// <param name="key">Preferences key.</param>
   /// <param name="value">Boolean value to store.</param>
   ///
   void _persistTempBool(const char* key, bool value)
   {
      ASSERT(key != nullptr);

      _arduino->preferences.begin(_config.preferencesNamespace, false);
      _arduino->preferences.putBool(key, value);
      _arduino->preferences.end();
   }

   ///
   /// <summary>
   /// Persists an unsigned 32-bit setting to Preferences under the sketch's namespace.
   /// </summary>
   /// <param name="key">Preferences key.</param>
   /// <param name="value">Value to store.</param>
   ///
   void _persistTempUInt(const char* key, uint32_t value)
   {
      ASSERT(key != nullptr);

      _arduino->preferences.begin(_config.preferencesNamespace, false);
      _arduino->preferences.putUInt(key, value);
      _arduino->preferences.end();
   }

   ///
   /// <summary>
   /// Loads persisted non-blocking sketch configuration (telemetry group, humidity enable,
   /// Influx/telemetry intervals, and multi-channel names) from Preferences under
   /// _config.preferencesNamespace, falling back to defaults for any unset keys without
   /// blocking on Serial.
   /// </summary>
   ///
   void _loadTempConfig()
   {
      _telemetryGroup = _defaultTelemetryGroup;
      _humidityEnabled = _defaultHumidityEnabled;
      _influxIntervalS = _defaultInfluxIntervalS;
      _telemetryIntervalS = _defaultTelemetryIntervalS;

      if (_useMux)
      {
         for (uint8_t i = 0; i < _channelCount; i++)
         {
            _channels[i].muxChannel = i;
            _channels[i].name = _defaultChannelName(i);
         }
      }
      else
      {
         _channels[0].muxChannel = 0;
         _channels[0].name = "Sensor";
      }

      if (_config.preferencesNamespace == nullptr || _config.preferencesNamespace[0] == '\0')
      {
         return;
      }

      if (!_arduino->preferences.begin(_config.preferencesNamespace, true))
      {
         return;
      }

      if (_arduino->preferences.isKey(GROUP_KEY))
      {
         String savedGroup = _arduino->preferences.getString(GROUP_KEY);
         const char* canonical = _matchTelemetryGroup(savedGroup.c_str());
         if (canonical != nullptr)
         {
            _telemetryGroup = canonical;
         }
      }

      if (_arduino->preferences.isKey(HUMIDITY_KEY))
      {
         _humidityEnabled = _arduino->preferences.getBool(HUMIDITY_KEY, _defaultHumidityEnabled);
      }

      if (_arduino->preferences.isKey(INFLUX_INTERVAL_KEY))
      {
         uint32_t savedInflux = _arduino->preferences.getUInt(INFLUX_INTERVAL_KEY, _defaultInfluxIntervalS);
         if (savedInflux <= MAX_INTERVAL_S)
         {
            _influxIntervalS = savedInflux;
         }
      }

      if (_arduino->preferences.isKey(TELEMETRY_INTERVAL_KEY))
      {
         uint32_t savedTelemetry = _arduino->preferences.getUInt(TELEMETRY_INTERVAL_KEY, _defaultTelemetryIntervalS);
         if (savedTelemetry <= MAX_INTERVAL_S)
         {
            _telemetryIntervalS = savedTelemetry;
         }
      }

      if (_useMux)
      {
         for (uint8_t i = 0; i < _channelCount; i++)
         {
            std::string key = _channelConfigKey(i);
            if (_arduino->preferences.isKey(key.c_str()))
            {
               String savedName = _arduino->preferences.getString(key.c_str());
               savedName.trim();
               if (savedName.length() > 0 && savedName.indexOf('/') < 0)
               {
                  _channels[i].name = savedName.c_str();
               }
            }
         }
      }

      _arduino->preferences.end();
   }

   ///
   /// <summary>
   /// Initializes the single sensor in non-mux mode. Registered with addSensor() from
   /// begin() since addSensor() only accepts a captureless function pointer.
   /// </summary>
   /// <returns>True if the sensor initialized successfully.</returns>
   ///
   static bool _initSingleSensor()
   {
      bool ok = _tempInstance->_channels[0].sensor.begin(false, _tempInstance->_allowEsp32Fallback);
      _tempInstance->_channels[0].detected = ok;
      return ok;
   }

   ///
   /// <summary>
   /// Returns the single sensor's type label. Registered with addSensor() from begin().
   /// </summary>
   /// <returns>The sensor's type label.</returns>
   ///
   static const char* _singleSensorTypeLabel()
   {
      return _tempInstance->_channels[0].sensor.type();
   }

   ///
   /// <summary>
   /// Probes the I2C bus for the multiplexor and isolates all downstream channels.
   /// </summary>
   /// <returns>True if the multiplexor responded at _muxAddress; otherwise false.</returns>
   ///
   static bool _initMux()
   {
      _tempInstance->_muxFound = I2C::exists(_tempInstance->_muxAddress);
      if (_tempInstance->_muxFound)
      {
         _tempInstance->_mux.off();
      }
      return _tempInstance->_muxFound;
   }

   ///
   /// <summary>
   /// Returns the formatted hex I2C address of the multiplexor for addSensor() status output.
   /// </summary>
   /// <returns>Formatted hex I2C address string.</returns>
   ///
   static const char* _muxAddressLabel()
   {
      return _tempInstance->_muxAddressText.c_str();
   }

   ///
   /// <summary>
   /// Selects a multiplexor channel and auto-detects a temperature sensor on that channel.
   /// </summary>
   /// <param name="index">Zero-based channel index.</param>
   /// <returns>True if a readable temperature sensor was detected on the channel; otherwise false.</returns>
   ///
   bool _initMuxChannel(uint8_t index)
   {
      ASSERT(index < _channelCount);

      if (!_muxFound)
      {
         _channels[index].detected = false;
         return false;
      }

      _mux.select(_channels[index].muxChannel);
      bool ok = _channels[index].sensor.begin(false);
      _mux.off();

      _channels[index].detected = ok;
      if (ok)
      {
         _channels[index].sensorLabel = _formatSensorLabel(&_channels[index].sensor);
      }
      return ok;
   }

   ///
   /// <summary>
   /// Returns the formatted detected sensor label for a multiplexor channel.
   /// </summary>
   /// <param name="index">Zero-based channel index.</param>
   /// <returns>Formatted sensor type and hex address string.</returns>
   ///
   const char* _muxChannelLabel(uint8_t index) const
   {
      ASSERT(index < _channelCount);

      return _channels[index].sensorLabel.c_str();
   }

   // Captureless bridge functions required by SketchBase::addSensor() for channels 0..7.
   static bool _initChannel0() { return _tempInstance->_initMuxChannel(0); }
   static bool _initChannel1() { return _tempInstance->_initMuxChannel(1); }
   static bool _initChannel2() { return _tempInstance->_initMuxChannel(2); }
   static bool _initChannel3() { return _tempInstance->_initMuxChannel(3); }
   static bool _initChannel4() { return _tempInstance->_initMuxChannel(4); }
   static bool _initChannel5() { return _tempInstance->_initMuxChannel(5); }
   static bool _initChannel6() { return _tempInstance->_initMuxChannel(6); }
   static bool _initChannel7() { return _tempInstance->_initMuxChannel(7); }

   static const char* _channelLabel0() { return _tempInstance->_muxChannelLabel(0); }
   static const char* _channelLabel1() { return _tempInstance->_muxChannelLabel(1); }
   static const char* _channelLabel2() { return _tempInstance->_muxChannelLabel(2); }
   static const char* _channelLabel3() { return _tempInstance->_muxChannelLabel(3); }
   static const char* _channelLabel4() { return _tempInstance->_muxChannelLabel(4); }
   static const char* _channelLabel5() { return _tempInstance->_muxChannelLabel(5); }
   static const char* _channelLabel6() { return _tempInstance->_muxChannelLabel(6); }
   static const char* _channelLabel7() { return _tempInstance->_muxChannelLabel(7); }

   static constexpr std::array<bool (*)(), MAX_CHANNELS> CHANNEL_INIT_FUNCS = { {
      _initChannel0, _initChannel1, _initChannel2, _initChannel3,
      _initChannel4, _initChannel5, _initChannel6, _initChannel7,
   } };

   static constexpr std::array<const char* (*)(), MAX_CHANNELS> CHANNEL_LABEL_FUNCS = { {
      _channelLabel0, _channelLabel1, _channelLabel2, _channelLabel3,
      _channelLabel4, _channelLabel5, _channelLabel6, _channelLabel7,
   } };

   ///
   /// <summary>
   /// Formats a floating-point measurement with unit for GetReadings output.
   /// </summary>
   /// <param name="val">Measurement value, or NAN if unavailable.</param>
   /// <param name="decimals">Fixed decimal places to display.</param>
   /// <param name="unit">Unit suffix (e.g. "F", "%", "g/m3").</param>
   /// <returns>Formatted measurement string, or "NAN".</returns>
   ///
   static std::string _formatVal(float val, uint8_t decimals, const char* unit)
   {
      if (isnan(val))
      {
         return "NAN";
      }

      std::ostringstream out;
      out.precision(decimals);
      out << std::fixed << val << " " << unit;
      return out.str();
   }

   ///
   /// <summary>
   /// Formats the latest readings across all channels for the "GetReadings" command
   /// registered via onReadings().
   /// </summary>
   /// <returns>Formatted readings text.</returns>
   ///
   std::string _getReadings() const
   {
      if (!_useMux)
      {
         if (!_humidityEnabled)
         {
            return "temperature=" + _formatVal(temp(), 1, "F");
         }

         return
            "temperature=" + _formatVal(temp(), 1, "F") + "\n" +
            "humidity=" + _formatVal(humidity(), 1, "%") + "\n" +
            "dewPoint=" + _formatVal(dewPoint(), 1, "F") + "\n" +
            "absoluteHumidity=" + _formatVal(absoluteHumidity(), 2, "g/m3");
      }

      std::ostringstream out;
      for (uint8_t i = 0; i < _channelCount; i++)
      {
         if (i > 0)
         {
            out << "\n";
         }

         const Channel& ch = _channels[i];
         out << ch.name << " (Ch " << static_cast<uint16_t>(ch.muxChannel) << "): ";
         if (!ch.detected || ch.tempField == nullptr)
         {
            out << "not detected";
            continue;
         }

         out << _formatVal(ch.tempField->get(), 1, "F");
         if (_humidityEnabled && ch.humField != nullptr && ch.dewPointField != nullptr && ch.absoluteHumidityField != nullptr)
         {
            out << ", " << _formatVal(ch.humField->get(), 1, "%")
                << ", dp " << _formatVal(ch.dewPointField->get(), 1, "F")
                << ", ah " << _formatVal(ch.absoluteHumidityField->get(), 2, "g/m3");
         }
         out << " [" << ch.sensorLabel << "]";
      }

      return out.str();
   }

   ///
   /// <summary>
   /// Samples one active channel and updates its time-averaged Influx fields.
   /// </summary>
   /// <param name="ch">Channel to sample.</param>
   ///
   void _sampleChannel(Channel* ch)
   {
      ASSERT(ch != nullptr);
      ASSERT(ch->tempField != nullptr);

      if (_useMux)
      {
         _mux.select(ch->muxChannel);
      }

      if (_humidityEnabled && ch->humField != nullptr && ch->dewPointField != nullptr && ch->absoluteHumidityField != nullptr)
      {
         Readings readings = ch->sensor.readAll();
         ch->tempField->set(readings.tempF);
         ch->humField->set(readings.humidity);
         ch->dewPointField->set(readings.dewPointF);
         ch->absoluteHumidityField->set(readings.absoluteHumidity);
      }
      else
      {
         ch->tempField->set(ch->sensor.readTemperatureF());
      }
   }

   ///
   /// <summary>
   /// Appends influx, telemetry, group, humidity, and (in multi-channel mode) ch0..ch(N-1)
   /// lines to GetConfig.
   /// </summary>
   /// <returns>Formatted extra configuration text.</returns>
   ///
   std::string _extraConfigText() override
   {
      std::string text = MonitorSketch::_extraConfigText();
      auto appendLine = [&text](const std::string& line)
      {
         if (!text.empty())
         {
            text += "\n";
         }
         text += line;
      };

      appendLine(std::string(INFLUX_INTERVAL_KEY) + "=" + _formatIntervalS(_influxIntervalS));
      appendLine(std::string(TELEMETRY_INTERVAL_KEY) + "=" + _formatIntervalS(_telemetryIntervalS));
      appendLine(std::string(GROUP_KEY) + "=" + _telemetryGroup);
      appendLine(std::string(HUMIDITY_KEY) + "=" + (_humidityEnabled ? "on" : "off"));

      if (_useMux)
      {
         for (uint8_t i = 0; i < _channelCount; i++)
         {
            appendLine(_channelConfigKey(i) + "=" + _channels[i].name);
         }
      }

      return text;
   }

   ///
   /// <summary>
   /// Handles SetConfig keys for bucket (via MonitorSketch), influx, telemetry, group,
   /// humidity, and (in multi-channel mode) ch0..ch(N-1) channel names.
   /// </summary>
   /// <param name="key">Config key.</param>
   /// <param name="value">New value.</param>
   /// <param name="result">Set to the response message when the key is recognized.</param>
   /// <returns>True if the key was recognized; otherwise false.</returns>
   ///
   bool _trySetExtraConfig(const std::string& key, const std::string& value, std::string& result) override
   {
      if (MonitorSketch::_trySetExtraConfig(key, value, result))
      {
         return true;
      }

      if (strcasecmp(key.c_str(), INFLUX_INTERVAL_KEY) == 0)
      {
         uint32_t parsed = 0;
         if (!_parseIntervalValue(value, _defaultInfluxIntervalS, &parsed))
         {
            result = "Error: influx must be off (0) or 1-" + std::to_string(MAX_INTERVAL_S) + " seconds";
            return true;
         }

         std::string label = _formatIntervalS(parsed);
         if (parsed == _influxIntervalS)
         {
            result = "influx is unchanged (" + label + ").";
            return true;
         }

         _persistTempUInt(INFLUX_INTERVAL_KEY, parsed);
         result = "Saved influx=" + label + ". Restart required to apply.";
         return true;
      }

      if (strcasecmp(key.c_str(), TELEMETRY_INTERVAL_KEY) == 0)
      {
         uint32_t parsed = 0;
         if (!_parseIntervalValue(value, _defaultTelemetryIntervalS, &parsed))
         {
            result = "Error: telemetry must be off (0) or 1-" + std::to_string(MAX_INTERVAL_S) + " seconds";
            return true;
         }

         std::string label = _formatIntervalS(parsed);
         if (parsed == _telemetryIntervalS)
         {
            result = "telemetry is unchanged (" + label + ").";
            return true;
         }

         _persistTempUInt(TELEMETRY_INTERVAL_KEY, parsed);
         result = "Saved telemetry=" + label + ". Restart required to apply.";
         return true;
      }

      if (strcasecmp(key.c_str(), GROUP_KEY) == 0)
      {
         if (value.empty())
         {
            result = "Error: value must not be empty. Valid groups: " + _validTelemetryGroupsList();
            return true;
         }

         const char* canonical = _matchTelemetryGroup(value);
         if (canonical == nullptr)
         {
            result = "Error: unknown group \"" + value + "\". Valid groups: " + _validTelemetryGroupsList();
            return true;
         }

         if (strcasecmp(_telemetryGroup.c_str(), canonical) == 0)
         {
            result = std::string("group is unchanged (\"") + canonical + "\").";
            return true;
         }

         _persistTempString(GROUP_KEY, canonical);
         result = std::string("Saved group=\"") + canonical + "\". Restart required to apply.";
         return true;
      }

      if (strcasecmp(key.c_str(), HUMIDITY_KEY) == 0)
      {
         bool parsed = false;
         if (!_parseBoolValue(value, &parsed))
         {
            result = "Error: humidity must be on or off";
            return true;
         }

         const char* label = parsed ? "on" : "off";
         if (parsed == _humidityEnabled)
         {
            result = std::string("humidity is unchanged (") + label + ").";
            return true;
         }

         _persistTempBool(HUMIDITY_KEY, parsed);
         result = std::string("Saved humidity=") + label + ". Restart required to apply.";
         return true;
      }

      if (_useMux)
      {
         for (uint8_t i = 0; i < _channelCount; i++)
         {
            std::string channelKey = _channelConfigKey(i);
            if (strcasecmp(key.c_str(), channelKey.c_str()) != 0)
            {
               continue;
            }

            if (value.empty())
            {
               result = "Error: value must not be empty";
               return true;
            }

            if (value.find('/') != std::string::npos)
            {
               result = "Error: channel name must not contain '/'";
               return true;
            }

            std::string resolvedName = strcasecmp(value.c_str(), "default") == 0
               ? _defaultChannelName(i)
               : value;

            if (_channels[i].name == resolvedName)
            {
               result = channelKey + " is unchanged (\"" + resolvedName + "\").";
               return true;
            }

            _persistTempString(channelKey.c_str(), resolvedName.c_str());
            result = "Saved " + channelKey + "=\"" + resolvedName + "\". Restart required to apply.";
            return true;
         }
      }

      return false;
   }

   ///
   /// <summary>
   /// Continues the interactive shell SetConfig flow after the bucket prompt in
   /// multi-channel mode by prompting for influx interval, telemetry interval, telemetry
   /// group, humidity, and ch0..ch(N-1). Single-sensor mode completes immediately after bucket,
   /// preserving existing behavior.
   /// </summary>
   ///
   void _afterBucketPrompt() override
   {
      if (!_useMux)
      {
         _finishInteractiveConfig();
         return;
      }

      _sendInteractiveInfluxPrompt();
   }

   ///
   /// <summary>
   /// Sends the InfluxDB upload interval prompt during interactive shell SetConfig.
   /// </summary>
   ///
   void _sendInteractiveInfluxPrompt()
   {
      String label = "Enter Influx upload interval in seconds (or off) [" + String(_formatIntervalS(_influxIntervalS).c_str()) + "]: ";
      DeviceServerClient::shell().print(label);
      DeviceServerClient::shell().flushOutput();

      DeviceServerClient::promptShellLine(_onInteractiveInfluxAnswer);
   }

   ///
   /// <summary>
   /// Handles the answer to the interactive SetConfig Influx upload interval prompt.
   /// </summary>
   /// <param name="line">Shell input line.</param>
   ///
   static void _onInteractiveInfluxAnswer(const char* line)
   {
      String input = String(line);
      input.trim();

      uint32_t chosen = _tempInstance->_influxIntervalS;
      if (input.length() > 0 && !_parseIntervalValue(input.c_str(), _tempInstance->_defaultInfluxIntervalS, &chosen))
      {
         DeviceServerClient::shell().println("Enter off (0) or a number of seconds.");
         _tempInstance->_sendInteractiveInfluxPrompt();
         return;
      }

      _tempInstance->_applyInteractiveConfig(INFLUX_INTERVAL_KEY, _formatIntervalS(chosen));
      _tempInstance->_sendInteractiveTelemetryPrompt();
   }

   ///
   /// <summary>
   /// Sends the telemetry publish interval prompt during interactive shell SetConfig.
   /// </summary>
   ///
   void _sendInteractiveTelemetryPrompt()
   {
      String label = "Enter telemetry publish interval in seconds (or off) [" + String(_formatIntervalS(_telemetryIntervalS).c_str()) + "]: ";
      DeviceServerClient::shell().print(label);
      DeviceServerClient::shell().flushOutput();

      DeviceServerClient::promptShellLine(_onInteractiveTelemetryAnswer);
   }

   ///
   /// <summary>
   /// Handles the answer to the interactive SetConfig telemetry publish interval prompt.
   /// </summary>
   /// <param name="line">Shell input line.</param>
   ///
   static void _onInteractiveTelemetryAnswer(const char* line)
   {
      String input = String(line);
      input.trim();

      uint32_t chosen = _tempInstance->_telemetryIntervalS;
      if (input.length() > 0 && !_parseIntervalValue(input.c_str(), _tempInstance->_defaultTelemetryIntervalS, &chosen))
      {
         DeviceServerClient::shell().println("Enter off (0) or a number of seconds.");
         _tempInstance->_sendInteractiveTelemetryPrompt();
         return;
      }

      _tempInstance->_applyInteractiveConfig(TELEMETRY_INTERVAL_KEY, _formatIntervalS(chosen));
      if (chosen == 0)
      {
         _tempInstance->_sendInteractiveHumidityPrompt();
      }
      else
      {
         _tempInstance->_sendInteractiveGroupPrompt();
      }
   }

   ///
   /// <summary>
   /// Sends the telemetry group selection prompt during interactive shell SetConfig.
   /// </summary>
   ///
   void _sendInteractiveGroupPrompt()
   {
      DeviceServerClient::shell().println("Select a telemetry group:");
      for (size_t i = 0; i < TELEMETRY_GROUP_OPTIONS.size(); i++)
      {
         DeviceServerClient::shell().print("  ");
         DeviceServerClient::shell().print(i + 1);
         DeviceServerClient::shell().print(": ");
         DeviceServerClient::shell().println(TELEMETRY_GROUP_OPTIONS[i]);
      }

      String label = "Enter selection (1-" + String(TELEMETRY_GROUP_OPTIONS.size()) + ") [" + String(_telemetryGroup.c_str()) + "]: ";
      DeviceServerClient::shell().print(label);
      DeviceServerClient::shell().flushOutput();

      DeviceServerClient::promptShellLine(_onInteractiveGroupAnswer);
   }

   ///
   /// <summary>
   /// Handles the answer to the interactive SetConfig telemetry group prompt.
   /// </summary>
   /// <param name="line">Shell input line.</param>
   ///
   static void _onInteractiveGroupAnswer(const char* line)
   {
      String input = String(line);
      input.trim();

      const char* chosenGroup = _tempInstance->_telemetryGroup.c_str();
      if (input.length() > 0)
      {
         long selection = input.toInt();
         if (selection >= 1 && selection <= static_cast<long>(TELEMETRY_GROUP_OPTIONS.size()))
         {
            chosenGroup = TELEMETRY_GROUP_OPTIONS[selection - 1];
         }
         else
         {
            const char* matched = _matchTelemetryGroup(input.c_str());
            if (matched == nullptr)
            {
               DeviceServerClient::shell().println("Invalid selection.");
               _tempInstance->_sendInteractiveGroupPrompt();
               return;
            }
            chosenGroup = matched;
         }
      }

      _tempInstance->_applyInteractiveConfig(GROUP_KEY, chosenGroup);
      _tempInstance->_sendInteractiveHumidityPrompt();
   }

   ///
   /// <summary>
   /// Sends the humidity enable/disable prompt during interactive shell SetConfig.
   /// </summary>
   ///
   void _sendInteractiveHumidityPrompt()
   {
      String label = String("Enable humidity (on/off) [") + (_humidityEnabled ? "on" : "off") + "]: ";
      DeviceServerClient::shell().print(label);
      DeviceServerClient::shell().flushOutput();

      DeviceServerClient::promptShellLine(_onInteractiveHumidityAnswer);
   }

   ///
   /// <summary>
   /// Handles the answer to the interactive SetConfig humidity prompt.
   /// </summary>
   /// <param name="line">Shell input line.</param>
   ///
   static void _onInteractiveHumidityAnswer(const char* line)
   {
      String input = String(line);
      input.trim();

      bool chosen = _tempInstance->_humidityEnabled;
      if (input.length() > 0 && !_parseBoolValue(input.c_str(), &chosen))
      {
         DeviceServerClient::shell().println("Enter on or off.");
         _tempInstance->_sendInteractiveHumidityPrompt();
         return;
      }

      _tempInstance->_applyInteractiveConfig(HUMIDITY_KEY, chosen ? "on" : "off");
      _tempInstance->_interactiveChannelIndex = 0;
      _tempInstance->_sendInteractiveChannelPrompt();
   }

   ///
   /// <summary>
   /// Sends the channel name prompt for _interactiveChannelIndex during interactive SetConfig.
   /// </summary>
   ///
   void _sendInteractiveChannelPrompt()
   {
      if (_interactiveChannelIndex >= _channelCount)
      {
         _finishInteractiveConfig();
         return;
      }

      String label = "Enter name for " + String(_channelConfigKey(_interactiveChannelIndex).c_str()) +
         " [" + String(_channels[_interactiveChannelIndex].name.c_str()) + "]: ";
      DeviceServerClient::shell().print(label);
      DeviceServerClient::shell().flushOutput();

      DeviceServerClient::promptShellLine(_onInteractiveChannelAnswer);
   }

   ///
   /// <summary>
   /// Handles the answer to the interactive SetConfig channel name prompt.
   /// </summary>
   /// <param name="line">Shell input line.</param>
   ///
   static void _onInteractiveChannelAnswer(const char* line)
   {
      String input = String(line);
      input.trim();

      uint8_t idx = _tempInstance->_interactiveChannelIndex;
      std::string chosenName = input.length() > 0
         ? std::string(input.c_str())
         : _tempInstance->_channels[idx].name;

      if (chosenName.find('/') != std::string::npos)
      {
         DeviceServerClient::shell().println("Channel name must not contain '/'.");
         _tempInstance->_sendInteractiveChannelPrompt();
         return;
      }

      _tempInstance->_applyInteractiveConfig(_channelConfigKey(idx), chosenName);
      _tempInstance->_interactiveChannelIndex++;
      _tempInstance->_sendInteractiveChannelPrompt();
   }

   ///
   /// <summary>
   /// Handles the "Pause" and "Resume" DeviceServer commands registered by begin().
   /// </summary>
   /// <param name="command">Full command text received from the DeviceServer.</param>
   /// <returns>True if the command was recognized and handled; otherwise false.</returns>
   ///
   static bool _onTempCommand(const char* command)
   {
      ASSERT(_tempInstance != nullptr);

      std::istringstream stream(command);
      std::string verb;
      stream >> verb;

      if (strcasecmp(verb.c_str(), "Pause") == 0)
      {
         if (_tempInstance->_paused)
         {
            DeviceServerClient::respond("Already paused.");
            return true;
         }

         _tempInstance->pause();
         Logger.log("Uploads paused");
         DeviceServerClient::respond("Paused InfluxDB and telemetry uploads.");
         return true;
      }

      if (strcasecmp(verb.c_str(), "Resume") == 0)
      {
         if (!_tempInstance->_paused)
         {
            DeviceServerClient::respond("Not paused.");
            return true;
         }

         _tempInstance->resume();
         Logger.log("Uploads resumed");
         DeviceServerClient::respond("Resumed InfluxDB and telemetry uploads.");
         return true;
      }

      return false;
   }

   ///
   /// <summary>
   /// Enables InfluxDB only when the configured Influx upload interval is non-zero.
   /// </summary>
   /// <param name="hasSiteTable">Unused (MonitorSketch resolves site via promptForContext).</param>
   /// <returns>True when Influx uploads are enabled; false when configured as off (0).</returns>
   ///
   bool _shouldUseInflux(bool /*hasSiteTable*/) override
   {
      return _influxIntervalS > 0;
   }

   ///
   /// <summary>
   /// Suppresses both sensor and standard InfluxDB point uploads while paused.
   /// </summary>
   /// <returns>True when uploads are not paused; false while paused.</returns>
   ///
   bool _extraInfluxReadyCondition() override
   {
      return !_paused;
   }

   ///
   /// <summary>
   /// Creates the site/location-specific temperature telemetry topic(s) and starts the
   /// telemetry publisher after shared monitor initialization and sensor detection complete,
   /// unless telemetry publishing is disabled (_telemetryIntervalS == 0).
   /// </summary>
   ///
   void _afterOTASetup() override
   {
      if (_telemetryIntervalS == 0)
      {
         Logger.log("Telemetry disabled (telemetry=off)");
         return;
      }

      const InfluxContext& resolvedSite = context();

      if (!_useMux)
      {
         TelemetryConfig telemetryConfig = {
            .site = resolvedSite.site,
            .location = resolvedSite.location,
            .group = _telemetryGroup.c_str(),
            .quantity = TelemetryQuantities::TEMPERATURE,
            .decimals = TELEMETRY_DECIMAL_PLACES,
            .unit = TelemetryUnits::FAHRENHEIT,
            .description = "Time-averaged temperature",
            .maxPublishRatePerSec = TELEMETRY_PUBLISH_RATE_PER_SEC,
         };
         _telemetryClient = new TelemetryPublisher(telemetryConfig, _status, &_telemetryHandler);
         _telemetryClient->connect(_arduino, _status);
         return;
      }

      TelemetryConfig telemetryConfig = {
         .site = resolvedSite.site,
         .location = resolvedSite.location,
         .group = _telemetryGroup.c_str(),
         .decimals = TELEMETRY_DECIMAL_PLACES,
      };
      _telemetryClient = new TelemetryPublisher(telemetryConfig, _status, &_telemetryHandler);

      for (uint8_t i = 0; i < _channelCount; i++)
      {
         if (!_channels[i].detected)
         {
            continue;
         }

         _channels[i].topic = _telemetryClient->createTopic(TelemetryTopicMetadata{
            .item = _channels[i].name,
            .quantity = TelemetryQuantities::TEMPERATURE,
            .unit = TelemetryUnits::FAHRENHEIT,
            .description = "Time-averaged temperature",
            .decimals = TELEMETRY_DECIMAL_PLACES,
         });
      }

      _telemetryClient->connect(_arduino, _status);
   }

   ///
   /// <summary>
   /// Polls telemetry and submits the latest time-averaged temperature(s) at the configured
   /// telemetry interval (when telemetry is enabled).
   /// </summary>
   ///
   void _beforeOTACheck() override
   {
      if (_telemetryClient == nullptr)
      {
         return;
      }

      if (!_paused && _telemetryClient->isStarted())
      {
#ifndef ARDUINO_PLAYGROUND_SUPPORTED
         delay(1);
#endif
         bool initialReady = false;
         if (_telemetryNeedsInitialPublish && _hasSampled)
         {
            if (!_useMux)
            {
               initialReady = true;
            }
            else
            {
               initialReady = true;
               for (uint8_t i = 0; i < _channelCount; i++)
               {
                  if (_channels[i].detected && _channels[i].topic.isValid() && !_telemetryClient->isTopicReady(_channels[i].topic))
                  {
                     initialReady = false;
                     break;
                  }
               }
            }
         }

         if (initialReady || _telemetryPublishTimer.ready())
         {
            if (initialReady)
            {
               _telemetryNeedsInitialPublish = false;
               _telemetryPublishTimer.reset();
            }

            if (!_useMux)
            {
               _telemetryClient->setValue(temp());
            }
            else
            {
               for (uint8_t i = 0; i < _channelCount; i++)
               {
                  if (_channels[i].detected && _channels[i].tempField != nullptr && _channels[i].topic.isValid())
                  {
                     _telemetryClient->submit(_channels[i].topic, _channels[i].tempField->get());
                  }
               }
            }
         }
      }

      _telemetryClient->loop();
   }

public:
   ///
   /// <summary>
   /// Creates a single-sensor TempMonitorSketch bound to the given board. Register any
   /// extra loop hooks afterward, then call begin(); the temp/humidity sensor itself is
   /// owned and registered internally. SketchConfig's enableOTA/enableRebooter and
   /// InfluxConfig's post interval/prompt-for-context/CPU temp are identical across all
   /// TempMonitorSketch-based sketches, so they are fixed internally rather than passed in.
   /// </summary>
   /// <param name="sketchName">Sketch name, printed at boot and used as the OTA update identifier.</param>
   /// <param name="version">Sketch version string, printed at boot and used for OTA update checks.</param>
   /// <param name="preferencesNamespace">Preferences (NVS) namespace used to persist sketch settings.</param>
   /// <param name="allowEsp32Fallback">True to use the ESP32 CPU temperature sensor when no external sensor is detected; defaults to false.</param>
   ///
   TempMonitorSketch(
      const char* sketchName,
      const char* version,
      const char* preferencesNamespace,
      bool allowEsp32Fallback = false)
      : MonitorSketch(
         SketchConfig{ .sketchName = sketchName, .version = version, .preferencesNamespace = preferencesNamespace, .cpuFrequencyMhz = 80, .enableOTA = true },
         InfluxConfig{ .promptForContext = true, .promptForBucket = true, .includeCpuTemp = true }),
#ifdef ARDUINO_DISPLAY_SUPPORTED
        _telemetryHandler(_status, &arduino)
#else
        _telemetryHandler(_status)
#endif
   {
      ASSERT(_tempInstance == nullptr);

      _allowEsp32Fallback = allowEsp32Fallback;
      _tempInstance = this;
   }

   ///
   /// <summary>
   /// Creates a multi-channel TempMonitorSketch that probes up to channelCount sensors
   /// behind an I2C multiplexor (PCA9546A / TCA9546A / TCA9548A). All channels are
   /// optional (non-fatal if absent), and channel names, telemetry group, and humidity
   /// uploads are loaded non-blockingly from Preferences (configurable via SetConfig).
   /// </summary>
   /// <param name="sketchName">Sketch name, printed at boot and used as the OTA update identifier.</param>
   /// <param name="version">Sketch version string, printed at boot and used for OTA update checks.</param>
   /// <param name="preferencesNamespace">Preferences (NVS) namespace used to persist sketch settings.</param>
   /// <param name="muxAddress">7-bit I2C address of the multiplexor (typically 0x70).</param>
   /// <param name="channelCount">Number of multiplexor channels to scan (1 to MAX_CHANNELS).</param>
   ///
   TempMonitorSketch(
      const char* sketchName,
      const char* version,
      const char* preferencesNamespace,
      uint8_t muxAddress,
      uint8_t channelCount)
      : MonitorSketch(
         SketchConfig{ .sketchName = sketchName, .version = version, .preferencesNamespace = preferencesNamespace, .cpuFrequencyMhz = 80, .enableOTA = true },
         InfluxConfig{ .promptForContext = true, .promptForBucket = true, .includeCpuTemp = true }),
        _mux(muxAddress),
#ifdef ARDUINO_DISPLAY_SUPPORTED
        _telemetryHandler(_status, &arduino)
#else
        _telemetryHandler(_status)
#endif
   {
      ASSERT(_tempInstance == nullptr);
      ASSERT(channelCount >= 1 && channelCount <= MAX_CHANNELS);

      _useMux = true;
      _muxAddress = muxAddress;
      _muxAddressText = _formatHexAddress(muxAddress);
      _channelCount = channelCount;
      _tempInstance = this;
   }

   ///
   /// <summary>
   /// Sets the default telemetry group used when no "group" override is saved in
   /// Preferences. Must be called before begin().
   /// </summary>
   /// <param name="group">Canonical TelemetryGroups constant (e.g. TelemetryGroups::ENVIRONMENT or TelemetryGroups::HVAC).</param>
   ///
   void setDefaultTelemetryGroup(const char* group)
   {
      ASSERT(group != nullptr && _matchTelemetryGroup(group) != nullptr);

      _defaultTelemetryGroup = _matchTelemetryGroup(group);
   }

   ///
   /// <summary>
   /// Sets whether humidity, dew point, and absolute humidity fields are uploaded by
   /// default when no "humidity" override is saved in Preferences. Must be called before begin().
   /// </summary>
   /// <param name="enabled">True to upload humidity fields by default; false for temperature-only.</param>
   ///
   void setDefaultHumidityEnabled(bool enabled)
   {
      _defaultHumidityEnabled = enabled;
   }

   ///
   /// <summary>
   /// Sets the default InfluxDB upload interval (in seconds) used when no "influx" override
   /// is saved in Preferences. Pass 0 to disable InfluxDB uploads by default. Must be called
   /// before begin().
   /// </summary>
   /// <param name="intervalS">Upload interval in seconds (0 to disable, up to MAX_INTERVAL_S).</param>
   ///
   void setDefaultInfluxIntervalS(uint32_t intervalS)
   {
      ASSERT(intervalS <= MAX_INTERVAL_S);

      _defaultInfluxIntervalS = intervalS;
   }

   ///
   /// <summary>
   /// Sets the default telemetry publish interval (in seconds) used when no "telemetry"
   /// override is saved in Preferences. Pass 0 to disable telemetry publishing by default.
   /// Must be called before begin().
   /// </summary>
   /// <param name="intervalS">Publish interval in seconds (0 to disable, up to MAX_INTERVAL_S).</param>
   ///
   void setDefaultTelemetryIntervalS(uint32_t intervalS)
   {
      ASSERT(intervalS <= MAX_INTERVAL_S);

      _defaultTelemetryIntervalS = intervalS;
   }

   ///
   /// <summary>
   /// Loads persisted non-blocking sketch settings, registers sensor init hook(s), runs
   /// MonitorSketch::begin(), and registers the time-averaged Influx fields and
   /// "GetReadings" DeviceServer command.
   /// </summary>
   ///
   void begin()
   {
      _loadTempConfig();

      _sensorTimer.setDurationMs(_computeSensorIntervalMs());
      if (_influxIntervalS > 0)
      {
         _uploadTimer.setDurationMs(_influxIntervalS * 1000UL);
      }
      if (_telemetryIntervalS > 0)
      {
         _telemetryPublishTimer.setDurationMs(_telemetryIntervalS * 1000UL);
      }
      _hasSampled = false;
      _telemetryNeedsInitialPublish = true;
      _paused = false;

      DeviceServerClient::onConfigCommand(_onTempCommand, TEMP_COMMANDS.data(), TEMP_COMMANDS.size());

      if (!_useMux)
      {
         // Register before MonitorSketch::begin() so the sensor initializes before WiFi/Influx.
         // Static bridge functions are needed because addSensor() accepts function pointers.
         addSensor("Sensor", _initSingleSensor, _singleSensorTypeLabel);
         onReadings([this]() { return _getReadings(); }, "Reports the latest temperature, humidity, dew point, and absolute humidity");
      }
      else
      {
         addSensor("I2C Mux", _initMux, _muxAddressLabel, false);
         for (uint8_t i = 0; i < _channelCount; i++)
         {
            addSensor(_channels[i].name.c_str(), CHANNEL_INIT_FUNCS[i], CHANNEL_LABEL_FUNCS[i], false);
         }
         onReadings([this]() { return _getReadings(); }, "Reports the latest readings for each multiplexor channel");
      }

      MonitorSketch::begin();

      float averagingWindowS = static_cast<float>(_influxIntervalS > 0 ? _influxIntervalS : INFLUX_INTERVAL_S);

      if (!_useMux)
      {
         InfluxPoint* point = addPoint({ { "item", "Sensor" } });
         _channels[0].tempField = point->addTimeAverageField(averagingWindowS, "temperature", INFLUX_TEMP_DECIMAL_PLACES);
         if (_humidityEnabled)
         {
            _channels[0].humField = point->addTimeAverageField(averagingWindowS, "humidity", INFLUX_HUMIDITY_DECIMAL_PLACES);
            _channels[0].dewPointField = point->addTimeAverageField(averagingWindowS, "dewPoint", INFLUX_TEMP_DECIMAL_PLACES);
            _channels[0].absoluteHumidityField = point->addTimeAverageField(averagingWindowS, "absoluteHumidity", INFLUX_HUMIDITY_DECIMAL_PLACES);
         }
         return;
      }

      uint8_t detectedCount = 0;
      for (uint8_t i = 0; i < _channelCount; i++)
      {
         if (!_channels[i].detected)
         {
            continue;
         }

         detectedCount++;

         InfluxPoint* point = addPoint({ { "item", _channels[i].name.c_str() } });
         _channels[i].tempField = point->addTimeAverageField(averagingWindowS, "temperature", INFLUX_TEMP_DECIMAL_PLACES);
         if (_humidityEnabled && _channels[i].sensor.supportsHumidity())
         {
            _channels[i].humField = point->addTimeAverageField(averagingWindowS, "humidity", INFLUX_HUMIDITY_DECIMAL_PLACES);
            _channels[i].dewPointField = point->addTimeAverageField(averagingWindowS, "dewPoint", INFLUX_TEMP_DECIMAL_PLACES);
            _channels[i].absoluteHumidityField = point->addTimeAverageField(averagingWindowS, "absoluteHumidity", INFLUX_HUMIDITY_DECIMAL_PLACES);
         }
      }

      if (detectedCount == 0)
      {
         Logger.log("No temperature sensors detected; continuing online with no active sensor channels", LogSeverity::WARN);
      }
   }

   ///
   /// <summary>
   /// Runs MonitorSketch::loop(), posts time-averaged Influx points at the configured
   /// Influx interval (if enabled), and samples all active sensors once per sensor interval.
   /// Telemetry publishes the latest averaged temperature(s) at the configured telemetry
   /// interval (if enabled) while the shared monitor loop polls its connection.
   /// Call once per loop().
   /// </summary>
   ///
   void loop()
   {
      MonitorSketch::loop();

      if (!_paused && _influxIntervalS > 0 && _uploadTimer.ready())
      {
         postPoints();
      }

      if (!_sensorTimer.ready())
      {
         return;
      }

      if (!_useMux)
      {
         _sampleChannel(&_channels[0]);
         _hasSampled = true;
         return;
      }

      for (uint8_t i = 0; i < _channelCount; i++)
      {
         if (_channels[i].detected && _channels[i].tempField != nullptr)
         {
            _sampleChannel(&_channels[i]);
         }
      }

      if (_muxFound)
      {
         _mux.off();
      }

      _hasSampled = true;
   }

   /// <summary>Current time-averaged temperature of channel 0, in Fahrenheit.</summary>
   float temp() const { return _channels[0].tempField != nullptr ? _channels[0].tempField->get() : NAN; }

   /// <summary>Current time-averaged relative humidity of channel 0, 0-100%, or NAN if disabled/unavailable.</summary>
   float humidity() const { return _channels[0].humField != nullptr ? _channels[0].humField->get() : NAN; }

   /// <summary>Current time-averaged dew point of channel 0, in Fahrenheit, or NAN if disabled/unavailable.</summary>
   float dewPoint() const { return _channels[0].dewPointField != nullptr ? _channels[0].dewPointField->get() : NAN; }

   /// <summary>Current time-averaged absolute humidity of channel 0, in grams per cubic meter, or NAN if disabled/unavailable.</summary>
   float absoluteHumidity() const { return _channels[0].absoluteHumidityField != nullptr ? _channels[0].absoluteHumidityField->get() : NAN; }

   /// <summary>The underlying sensor for channel 0, for callers that need type()/supportsHumidity()/etc.</summary>
   TempSensor& sensor() { return _channels[0].sensor; }

   /// <summary>Number of configured sensor channels (1 in single-sensor mode, or channelCount in mux mode).</summary>
   uint8_t channelCount() const { return _channelCount; }

   /// <summary>True if humidity, dew point, and absolute humidity uploads are enabled.</summary>
   bool humidityEnabled() const { return _humidityEnabled; }

   /// <summary>Active InfluxDB upload interval in seconds (0 when Influx uploads are disabled).</summary>
   uint32_t influxIntervalS() const { return _influxIntervalS; }

   /// <summary>Active telemetry publish interval in seconds (0 when telemetry is disabled).</summary>
   uint32_t telemetryIntervalS() const { return _telemetryIntervalS; }

   /// <summary>Active telemetry group name (e.g. "Environment" or "HVAC").</summary>
   const std::string& telemetryGroup() const { return _telemetryGroup; }

   /// <summary>True while InfluxDB and telemetry uploads are paused at runtime.</summary>
   bool isPaused() const { return _paused; }

   ///
   /// <summary>
   /// Pauses InfluxDB and telemetry uploads at runtime (resumes on resume() or restart).
   /// Local sensor sampling continues so GetReadings and displays remain live.
   /// </summary>
   ///
   void pause()
   {
      _paused = true;
      if (_telemetryClient != nullptr)
      {
         _telemetryClient->setPublishingEnabled(false);
      }
   }

   ///
   /// <summary>
   /// Resumes InfluxDB and telemetry uploads after pause().
   /// </summary>
   ///
   void resume()
   {
      _paused = false;
      if (_influxIntervalS > 0)
      {
         _uploadTimer.reset();
      }
      if (_telemetryClient != nullptr)
      {
         _telemetryClient->setPublishingEnabled(true);
         _telemetryNeedsInitialPublish = true;
      }
   }

   ///
   /// <summary>
   /// Reports whether a sensor was detected on the given 0-based channel index.
   /// </summary>
   /// <param name="index">Zero-based channel index.</param>
   /// <returns>True if a sensor was detected on that channel; otherwise false.</returns>
   ///
   bool channelDetected(uint8_t index) const
   {
      ASSERT(index < _channelCount);

      return _channels[index].detected;
   }

   ///
   /// <summary>
   /// Returns the configured item name for the given 0-based channel index.
   /// </summary>
   /// <param name="index">Zero-based channel index.</param>
   /// <returns>Channel item name.</returns>
   ///
   const std::string& channelName(uint8_t index) const
   {
      ASSERT(index < _channelCount);

      return _channels[index].name;
   }

   ///
   /// <summary>
   /// Returns the current time-averaged temperature for the given 0-based channel index.
   /// </summary>
   /// <param name="index">Zero-based channel index.</param>
   /// <returns>Time-averaged temperature in Fahrenheit, or NAN if the channel was not detected.</returns>
   ///
   float channelTemp(uint8_t index) const
   {
      ASSERT(index < _channelCount);

      return _channels[index].tempField != nullptr ? _channels[index].tempField->get() : NAN;
   }
};
