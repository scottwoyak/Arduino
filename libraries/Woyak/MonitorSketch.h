#pragma once

// Requires the sketch to have already included, in order: ArduinoBoard.h (so the
// board-specific Arduino type is defined), and WiFiSettings.h (so WIFI_SSID,
// WIFI_PASSWORD, INFLUXDB_URL, and INFLUXDB_ORG are defined). This mirrors the include
// order already used by Publisher-based sketches (see PublisherSketch.h).

#include <sstream>

#include "ConfigCommandHandler.h"
#include "InfluxSketchBase.h"
#include "SerialX.h"

///
/// <summary>
/// Owns the initialization and loop sequence shared by every InfluxDB-only monitor
/// sketch: startup print, force-prompt window, sensor init, site resolution, WiFi,
/// rebooter, OTA, InfluxDB setup (including a single startup log point with the sketch
/// name, version, and Influx path), and the standard enclosure/CPU points. Unlike
/// PublisherSketch, MonitorSketch doesn't stream any value over a telemetry WebSocket
/// connection. A sketch registers its sensors, extra Influx points, and per-loop work
/// via the methods below before calling begin(), then calls begin() once from setup()
/// and loop() once from loop(). Shared lifecycle logic lives in InfluxSketchBase; this
/// class only supplies the Monitor-specific hook overrides.
/// </summary>
///
/// Site resolution defaults to a single fixed site/location (influxConfig.context). If
/// influxConfig.promptForContext is set instead, MonitorSketch prompts over Serial (or
/// loads the saved values from Preferences) for a site (chosen from the shared
/// SITE_OPTIONS list) and a
/// location (entered as free text), persisting them to Preferences under
/// config.preferencesNamespace. On boards with a button (ARDUINO_BUTTON_A_SUPPORTED),
/// gives the user a short buttonA-held window right after boot to force a re-prompt; on
/// boards without a button, automatically offers the re-prompt instead whenever a
/// Serial monitor is attached at boot (e.g. the board is inside an enclosure).
///
class MonitorSketch : public InfluxSketchBase, public ConfigCommandHandler
{
private:
   static constexpr auto BUCKET_KEY = "bucket";

   /// <summary>Site choices offered to every Monitor sketch that opts into site/location prompting (see influxConfig.promptForContext).</summary>
   static constexpr const char* SITE_OPTIONS[] = { "Bragg", "Lake" };

   /// <summary>Bucket choices (display label -> Influx bucket name) offered when influxConfig.promptForBucket is set.</summary>
   static constexpr const char* BUCKET_LABELS[] = { "30 Day", "7 Day" };
   static constexpr const char* BUCKET_NAMES[] = { INFLUXDB_BUCKET, INFLUXDB_BUCKET_7_DAY };

   std::string _bucketName = INFLUXDB_BUCKET;

   /// <summary>Commands registered via enableConfigCommands(), listed by "Help" after the built-ins.</summary>
   static constexpr DeviceServerClient::CommandInfo CONFIG_COMMANDS[] = {
      { "GetConfig", "Reports the current site, location, and (if applicable) bucket", { "gc" }, {}, false, { "Config" } },
      {
         "SetConfig",
         "Persists a new site/location/bucket value (or prompts interactively from the shell if omitted); requires Restart to take effect",
         { "sc" },
         {
            { "key", "Config key (site, location, or bucket)", false },
            { "value", "New value for the key", false },
         },
         false,
         { "Config" },
      },
   };

   ///
   /// <summary>
   /// Handles the answer to the interactive SetConfig bucket prompt sent via
   /// promptShellLine(): a blank answer keeps the current bucket, otherwise validates
   /// the selection (reprompting if invalid), then persists the chosen bucket and
   /// invokes _afterBucketPrompt() to complete (or continue) the interactive "SetConfig" flow.
   /// </summary>
   /// <param name="line">The shell input line entered in response to the bucket prompt.</param>
   ///
   static void _onInteractiveBucketAnswer(const char* line)
   {
      MonitorSketch* self = static_cast<MonitorSketch*>(_configInstance);

      String input = String(line);
      input.trim();

      const char* chosenBucket;
      if (input.length() == 0)
      {
         chosenBucket = self->_bucketName.c_str();
      }
      else
      {
         long selection = input.toInt();
         if (selection < 1 || selection > (long)std::size(BUCKET_NAMES))
         {
            DeviceServerClient::shell().println("Invalid selection.");
            self->_sendExtraPrompt();
            return;
         }

         chosenBucket = BUCKET_NAMES[selection - 1];
      }

      self->_applyInteractiveConfig(BUCKET_KEY, chosenBucket);
      self->_afterBucketPrompt();
   }

   ///
   /// <summary>
   /// Registers the "GetConfig"/"SetConfig" commands with DeviceServerClient, letting the
   /// DeviceServer list and remotely change this device's persisted site/location (and
   /// bucket, if influxConfig.promptForBucket is set). Called automatically by
   /// _resolveFixedSite() once the site/location have been resolved, so sketches get
   /// remote site/location management for free with no setup() changes needed. Only one
   /// DeviceServerClient::onCommand() handler is supported, so don't use promptForContext
   /// if the sketch registers its own handler.
   /// </summary>
   ///
   void enableConfigCommands()
   {
      _preferencesNamespace = DEVICE_CONFIG_NAMESPACE;
      if (_influxConfig.context.site == nullptr || _influxConfig.context.site[0] == '\0')
      {
         _siteOptions = SITE_OPTIONS;
      }
      else
      {
         _siteOptions = {};
      }
      _commandPreferences = &_arduino->preferences;
      _enableConfigCommands(CONFIG_COMMANDS, std::size(CONFIG_COMMANDS));
   }

   ///
   /// <summary>
   /// Prompts the user (via touch screen when supported, and over Serial) to pick a site
   /// from SITE_OPTIONS. Blocks until a valid selection is entered.
   /// </summary>
   /// <returns>The chosen site name.</returns>
   ///
   String _promptForSite()
   {
      Serial.println("Select a site:");
      for (size_t i = 0; i < std::size(SITE_OPTIONS); i++)
      {
         Serial.print("  ");
         Serial.print(i + 1);
         Serial.print(": ");
         Serial.println(SITE_OPTIONS[i]);
      }

#ifdef ARDUINO_TOUCH_SUPPORTED
      std::vector<String> labels;
      labels.reserve(std::size(SITE_OPTIONS));
      for (const char* opt : SITE_OPTIONS)
      {
         labels.push_back(opt);
      }
      size_t chosen = _arduino->promptTouchOption("Select Site", labels);
      return SITE_OPTIONS[chosen];
#else
      _arduino->printDisplayInitLabel("Site... ");
      _arduino->printDisplayInitValue("Waiting for Serial", Color::YELLOW);

      String label = "Enter selection (1-" + String(std::size(SITE_OPTIONS)) + "): ";
      long selection = SerialX::promptForInt(label, 1, (long)std::size(SITE_OPTIONS));
      _arduino->printDisplayInitValue(SITE_OPTIONS[selection - 1]);
      return SITE_OPTIONS[selection - 1];
#endif
   }

   ///
   /// <summary>
   /// Prompts the user (via touch screen when supported, and over Serial) to pick an
   /// Influx bucket from BUCKET_LABELS / BUCKET_NAMES. Blocks until a valid selection is
   /// entered.
   /// </summary>
   /// <returns>The chosen Influx bucket name.</returns>
   ///
   std::string _promptForBucket()
   {
      Serial.println("Select a bucket:");
      for (size_t i = 0; i < std::size(BUCKET_LABELS); i++)
      {
         Serial.print("  ");
         Serial.print(i + 1);
         Serial.print(": ");
         Serial.println(BUCKET_LABELS[i]);
      }

#ifdef ARDUINO_TOUCH_SUPPORTED
      std::vector<String> labels;
      labels.reserve(std::size(BUCKET_LABELS));
      for (const char* opt : BUCKET_LABELS)
      {
         labels.push_back(opt);
      }
      size_t chosen = _arduino->promptTouchOption("Select Bucket", labels);
      return BUCKET_NAMES[chosen];
#else
      _arduino->printDisplayInitLabel("Bucket... ");
      _arduino->printDisplayInitValue("Waiting for Serial", Color::YELLOW);

      String label = "Enter selection (1-" + String(std::size(BUCKET_LABELS)) + "): ";
      long selection = SerialX::promptForInt(label, 1, (long)std::size(BUCKET_LABELS));
      _arduino->printDisplayInitValue(BUCKET_LABELS[selection - 1]);
      return BUCKET_NAMES[selection - 1];
#endif
   }

   ///
   /// <summary>
   /// Prompts the user for a bucket (if influxConfig.promptForBucket is set), site (unless
   /// fixed via influxConfig.context.site), and location (via touch screen when supported,
   /// and over Serial), storing them into _bucketName, _siteName, and _locationName. If
   /// _locationName already holds a previously saved value (i.e. this is a reconfigure of
   /// an existing saved config), the touch keyboard pre-populates it and Serial allows
   /// entering a blank line to keep it instead of requiring it to be retyped. Blocks until
   /// all values are entered/selected non-empty.
   /// </summary>
   ///
   void _promptForSiteLocation()
   {
      Serial.println("Configure this device's site/location:");
      if (_influxConfig.promptForBucket)
      {
         _bucketName = _promptForBucket();
      }
      else if (_influxConfig.context.bucket != nullptr && _influxConfig.context.bucket[0] != '\0')
      {
         _bucketName = _influxConfig.context.bucket;
      }

      if (_influxConfig.context.site != nullptr && _influxConfig.context.site[0] != '\0')
      {
         _siteName = _influxConfig.context.site;
      }
      else
      {
         _siteName = _promptForSite();
      }

#ifdef ARDUINO_TOUCH_SUPPORTED
      _locationName = _arduino->promptTouchText("Enter Location", _locationName);
#else
      String previousLocation = _locationName;
      String prompt = previousLocation.length() > 0
         ? "Enter location (blank to keep \"" + previousLocation + "\"): "
         : "Enter location: ";

      _arduino->printDisplayInitLabel("Location... ");
      _arduino->printDisplayInitValue("Waiting for Serial", Color::YELLOW);

      do
      {
         _locationName = SerialX::prompt(prompt);
         _locationName.trim();
         if (_locationName.length() == 0 && previousLocation.length() > 0)
         {
            _locationName = previousLocation;
         }
      } while (_locationName.length() == 0);

      _arduino->printDisplayInitValue(_locationName.c_str());
#endif
   }

   ///
   /// <summary>
   /// Asks the user (via touch screen when supported, and over Serial) whether to keep
   /// the currently loaded saved site/location or enter new values instead. Call only
   /// after _loadSavedConfig() has populated _siteName/_locationName. Waits up to
   /// PROMPT_TIMEOUT_S seconds for a response, defaulting to "keep saved" if none arrives.
   /// </summary>
   /// <returns>True if the saved configuration should be kept; false to reconfigure.</returns>
   ///
   bool _promptKeepSavedConfig()
   {
      static constexpr uint16_t PROMPT_TIMEOUT_S = 10;

      String savedLabel = "Keep saved: " + _siteName + "/" + _locationName;
      if (_influxConfig.promptForBucket)
      {
         savedLabel += String(" (") + _bucketName.c_str() + ")";
      }

      String options[] = {
         savedLabel,
         "Enter new values",
      };

      Serial.println("Reconfigure this device's site/location:");
      for (size_t i = 0; i < std::size(options); i++)
      {
         Serial.print("  ");
         Serial.print(i + 1);
         Serial.print(": ");
         Serial.println(options[i]);
      }

#ifdef ARDUINO_TOUCH_SUPPORTED
      std::vector<String> labels = { options[0], options[1] };
      size_t selection = _arduino->promptTouchOption("Reconfigure Site?", labels, 0, PROMPT_TIMEOUT_S * 1000UL);
      return selection == 0;
#else
      _arduino->printDisplayInitLabel("Config... ");
      _arduino->printDisplayInitValue("Waiting for Serial", Color::YELLOW);

      size_t selection = SerialX::readSelectionWithTimeout(std::size(options), 0, PROMPT_TIMEOUT_S * 1000UL);
      _arduino->printDisplayInitValue("OK");
      return selection == 0;
#endif
   }

   ///
   /// <summary>
   /// Prompts the user over Serial for the site and location, then saves the
   /// entered/selected values to Preferences for next time.
   /// </summary>
   ///
   void _promptAndSaveSiteLocation()
   {
      _promptForSiteLocation();

      _arduino->preferences.begin(DEVICE_CONFIG_NAMESPACE, false);
      if (_influxConfig.context.site == nullptr || _influxConfig.context.site[0] == '\0')
      {
         _arduino->preferences.putString(SITE_KEY, _siteName);
      }
      _arduino->preferences.putString(LOCATION_KEY, _locationName);
      if (_influxConfig.promptForBucket)
      {
         _arduino->preferences.putString(BUCKET_KEY, _bucketName.c_str());
      }
      _arduino->preferences.end();
   }

   ///
   /// <summary>
   /// Checks whether this device's site/location have been saved to Preferences.
   /// </summary>
   /// <returns>True if a saved configuration exists; otherwise false.</returns>
   ///
   bool _hasSavedConfig()
   {
      bool hasFixedSite = _influxConfig.context.site != nullptr && _influxConfig.context.site[0] != '\0';

      _arduino->preferences.begin(DEVICE_CONFIG_NAMESPACE, true);
      bool hasSavedConfig = (hasFixedSite || _arduino->preferences.isKey(SITE_KEY)) && _arduino->preferences.isKey(LOCATION_KEY);
      _arduino->preferences.end();

      if (!hasSavedConfig && _config.preferencesNamespace != nullptr && strcmp(_config.preferencesNamespace, DEVICE_CONFIG_NAMESPACE) != 0)
      {
         _arduino->preferences.begin(_config.preferencesNamespace, true);
         bool hasLegacy = (hasFixedSite || _arduino->preferences.isKey(SITE_KEY)) && _arduino->preferences.isKey(LOCATION_KEY);
         String legacySite = _arduino->preferences.isKey(SITE_KEY) ? _arduino->preferences.getString(SITE_KEY) : "";
         String legacyLocation = _arduino->preferences.getString(LOCATION_KEY);
         bool hasLegacyBucket = _arduino->preferences.isKey(BUCKET_KEY);
         String legacyBucket = hasLegacyBucket ? _arduino->preferences.getString(BUCKET_KEY) : "";
         _arduino->preferences.end();

         if (hasLegacy)
         {
            _arduino->preferences.begin(DEVICE_CONFIG_NAMESPACE, false);
            if (legacySite.length() > 0)
            {
               _arduino->preferences.putString(SITE_KEY, legacySite);
            }
            _arduino->preferences.putString(LOCATION_KEY, legacyLocation);
            if (hasLegacyBucket && legacyBucket.length() > 0 && legacyBucket != "Monitor")
            {
               _arduino->preferences.putString(BUCKET_KEY, legacyBucket);
            }
            _arduino->preferences.end();
            hasSavedConfig = true;
         }
      }

      return hasSavedConfig;
   }

   ///
   /// <summary>
   /// Loads this device's saved site/location from Preferences into _siteName
   /// and _locationName.
   /// </summary>
   ///
   void _loadSavedConfig()
   {
      _arduino->preferences.begin(DEVICE_CONFIG_NAMESPACE, true);
      if (_influxConfig.context.site != nullptr && _influxConfig.context.site[0] != '\0')
      {
         _siteName = _influxConfig.context.site;
      }
      else
      {
         _siteName = _arduino->preferences.getString(SITE_KEY);
      }
      _locationName = _arduino->preferences.getString(LOCATION_KEY);
      if (_influxConfig.promptForBucket)
      {
         _bucketName = _arduino->preferences.getString(BUCKET_KEY, INFLUXDB_BUCKET).c_str();
      }
      else if (_influxConfig.context.bucket != nullptr && _influxConfig.context.bucket[0] != '\0')
      {
         _bucketName = _influxConfig.context.bucket;
      }
      _arduino->preferences.end();
   }

protected:
   ///
   /// <summary>
   /// Returns the "bucket=..." GetConfig line when influxConfig.promptForBucket is set;
   /// otherwise empty. See ConfigCommandHandler::_extraConfigText().
   /// </summary>
   /// <returns>The extra config text, or empty.</returns>
   ///
   std::string _extraConfigText() override
   {
      if (_influxConfig.promptForBucket)
      {
         return "bucket=" + _bucketName;
      }
      return std::string();
   }

   ///
   /// <summary>
   /// Persists a new bucket value to Preferences, validating it against BUCKET_NAMES.
   /// See ConfigCommandHandler::_trySetExtraConfig().
   /// </summary>
   /// <param name="key">The config key, already known not to be "site" or "location".</param>
   /// <param name="value">The new value.</param>
   /// <param name="result">Set to the response message when the key is "bucket".</param>
   /// <returns>True if the key was "bucket"; otherwise false.</returns>
   ///
   bool _trySetExtraConfig(const std::string& key, const std::string& value, std::string& result) override
   {
      if (strcasecmp(key.c_str(), "bucket") != 0)
      {
         return false;
      }

      if (!_influxConfig.promptForBucket)
      {
         result = "Error: this device doesn't support changing bucket";
         return true;
      }

      bool valid = false;
      for (const char* bucketName : BUCKET_NAMES)
      {
         if (strcasecmp(bucketName, value.c_str()) == 0)
         {
            valid = true;
            break;
         }
      }
      if (!valid)
      {
         result = "Error: unknown bucket \"" + value + "\"";
         return true;
      }

      if (strcasecmp(_bucketName.c_str(), value.c_str()) == 0)
      {
         result = "bucket is unchanged (\"" + value + "\").";
         return true;
      }

      _persistString(BUCKET_KEY, value.c_str());
      result = "Saved bucket=\"" + value + "\". Restart required to apply.";
      return true;
   }

   ///
   /// <summary>
   /// Returns true when influxConfig.promptForBucket is set, so the interactive shell
   /// "SetConfig" flow (see ConfigCommandHandler::_onInteractiveLocationAnswer()) chains
   /// a bucket selection prompt after site/location. See ConfigCommandHandler::_hasExtraInteractivePrompt().
   /// </summary>
   /// <returns>True if a bucket prompt should follow the location prompt; otherwise false.</returns>
   ///
   bool _hasExtraInteractivePrompt() override
   {
      return _influxConfig.promptForBucket;
   }

   ///
   /// <summary>
   /// Writes the "Select a bucket" prompt (30 Day / 7 Day) to the shell channel and
   /// registers _onInteractiveBucketAnswer() to handle the next shell input line as the
   /// answer. See ConfigCommandHandler::_sendExtraPrompt().
   /// </summary>
   ///
   void _sendExtraPrompt() override
   {
      DeviceServerClient::shell().println("Select a bucket:");
      for (size_t i = 0; i < std::size(BUCKET_LABELS); i++)
      {
         DeviceServerClient::shell().print("  ");
         DeviceServerClient::shell().print(i + 1);
         DeviceServerClient::shell().print(": ");
         DeviceServerClient::shell().println(BUCKET_LABELS[i]);
      }

      String label = "Enter selection (1-" + String(std::size(BUCKET_LABELS)) + ")";
      for (size_t i = 0; i < std::size(BUCKET_NAMES); i++)
      {
         if (strcmp(BUCKET_NAMES[i], _bucketName.c_str()) == 0)
         {
            label += " [" + String(BUCKET_LABELS[i]) + "]";
            break;
         }
      }
      label += ": ";
      DeviceServerClient::shell().print(label);
      DeviceServerClient::shell().flushOutput();

      DeviceServerClient::promptShellLine(_onInteractiveBucketAnswer);
   }

   ///
   /// <summary>
   /// Invoked once the interactive SetConfig bucket prompt finishes. Subclasses that want
   /// to chain additional interactive prompts (e.g. group, humidity, channel names) may
   /// override this and call _finishInteractiveConfig() when their prompts complete.
   /// </summary>
   ///
   virtual void _afterBucketPrompt()
   {
      _finishInteractiveConfig();
   }

   ///
   /// <summary>
   /// Returns influxConfig.context unless influxConfig.promptForContext is set, in which
   /// case a site/location is prompted for over Serial (or loaded from
   /// Preferences) instead.
   /// </summary>
   ///
   InfluxContext _resolveFixedSite() override
   {
      if (!_influxConfig.promptForContext)
      {
         return _influxConfig.context;
      }

      bool hasSavedConfig = _hasSavedConfig();
      bool reconfigure = _shouldForcePrompt();

      if (reconfigure && hasSavedConfig)
      {
         _loadSavedConfig();
         reconfigure = !_promptKeepSavedConfig();
      }

      if (reconfigure || !hasSavedConfig)
      {
         _promptAndSaveSiteLocation();
      }
      else
      {
         _loadSavedConfig();
      }

      enableConfigCommands();

      std::string locationStatus = siteLocation();
      if (_influxConfig.promptForBucket)
      {
         locationStatus += " (" + _bucketName + ")";
      }
      _printAndLogStatus("Location... ", locationStatus.c_str());

      return InfluxContext{ _bucketName.c_str(), _siteName.c_str(), _locationName.c_str() };
   }

   ///
   /// <summary>Monitor always uses Influx, regardless of whether a site table was configured.</summary>
   ///
   bool _shouldUseInflux(bool /*hasSiteTable*/) override
   {
      return true;
   }

public:
   ///
   /// <summary>
    /// Creates a MonitorSketch bound to the given board and configuration. Register
    /// sensors, extra Influx points, and loop hooks afterward, then call begin().
    /// </summary>
   /// <param name="config">Shared configuration.</param>
   /// <param name="influxConfig">InfluxDB settings.</param>
   ///
   MonitorSketch(const SketchConfig& config, const InfluxConfig& influxConfig)
      : InfluxSketchBase(config, influxConfig)
   {
   }

   ///
   /// <summary>
   /// Initializes the monitor and marks it running once its startup sequence finishes.
   /// Influx and Hub failures are nonfatal and are reported separately.
   /// </summary>
   ///
   void begin()
   {
      InfluxSketchBase::begin();

      if (_status->currentStatus() == Status::SERVICES_CONNECTING)
      {
         _status->setStatus(Status::RUNNING);
      }
   }

   ///
   /// <summary>
   /// Formats this device's site and location as "Site/Location". Only valid once
   /// begin() has resolved the site (i.e. influxConfig.promptForContext was set).
   /// </summary>
   /// <returns>The formatted "Site/Location" string.</returns>
   ///
   std::string siteLocation() const
   {
      return std::string(_siteName.c_str()) + "/" + _locationName.c_str();
   }

   ///
   /// <summary>
   /// Signals a fatal sensor initialization failure using the same status indicator and
    /// config.sensorFailureResetDelayS delay MonitorSketch uses internally for its
    /// own fatal init failures.
   /// </summary>
   ///
   void reportSensorFailure()
   {
      _status->setStatus(Status::FAILED);
      Util::reset(_config.sensorFailureResetDelayS, "Sensor failure reported");
   }
};
