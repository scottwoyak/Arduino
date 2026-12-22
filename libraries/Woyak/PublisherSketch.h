#pragma once

// Requires the sketch to have already included, in order: ArduinoBoard.h (so the
// board-specific Arduino type is defined), and WiFiSettings.h (so WIFI_SSID,
// WIFI_PASSWORD, INFLUXDB_URL, and INFLUXDB_ORG are
// defined). This mirrors the include order already used by Gate/Wind/Wave_Publisher.

#include "ConfigCommandHandler.h"
#include "InfluxSketchBase.h"
#include "TelemetryClient.h"
#include "TopicResolver.h"

#include <sstream>
#include <vector>

///
/// <summary>
/// Owns the initialization and loop sequence shared by every Gate/Wind/Wave-style
/// publisher sketch: startup print, force-prompt window, sensor init, site resolution,
/// WiFi, rebooter, OTA, InfluxDB setup (including a single startup log point with the
/// sketch name, version, and telemetry topic), standard enclosure/CPU points, and the
/// telemetry WebSocket client. A sketch registers its sensors, published value, extra
/// Influx points, and per-loop work via the methods below before calling begin(), then
/// calls begin() once from setup() and loop() once from loop(). Shared lifecycle logic
/// lives in InfluxSketchBase; this class adds the telemetry-specific pieces on top.
/// </summary>
///
class PublisherSketch : public InfluxSketchBase, public ConfigCommandHandler
{
private:
   /// <summary>Function that produces the value streamed over telemetry.</summary>
   float (*_valueSource)() = nullptr;

   ///
   /// <summary>
   /// Default telemetry event handler used unless a custom handler is registered via
   /// setTelemetryHandler(). Extends TelemetryEventHandler with a single extra
   /// onStarted() callback slot (see PublisherSketch::setOnStartedCallback()) so a sketch can
   /// run its own onStarted() logic (e.g. turning off the status LED) without
   /// subclassing TelemetryEventHandler and risking skipping base-class behavior that
   /// Publisher itself may rely on.
   /// </summary>
   ///
   class PublisherTelemetryHandler : public TelemetryEventHandler
   {
   private:
      std::function<void()> _onStartedCallback = nullptr;

   public:
#ifdef ARDUINO_DISPLAY_SUPPORTED
      explicit PublisherTelemetryHandler(IStatus* status, ArduinoWithDisplay* display = nullptr) : TelemetryEventHandler(status, display)
      {
      }
#else
      explicit PublisherTelemetryHandler(IStatus* status) : TelemetryEventHandler(status)
      {
      }
#endif

      void setOnStartedCallback(std::function<void()> callback)
      {
         _onStartedCallback = callback;
      }

      void onStarted() override
      {
         TelemetryEventHandler::onStarted();

         if (_onStartedCallback != nullptr)
         {
            _onStartedCallback();
         }
      }

      void onRecovered() override
      {
         TelemetryEventHandler::onRecovered();

         if (_onStartedCallback != nullptr)
         {
            _onStartedCallback();
         }
      }
   };

   /// <summary>Default telemetry event handler driving the status LED on connect/disconnect, used unless a custom handler is registered via setTelemetryHandler().</summary>
   PublisherTelemetryHandler _telemetryHandler;

   /// <summary>Custom handler registered via setTelemetryHandler(), used instead of _telemetryHandler if set.</summary>
   TelemetryEventHandler* _customTelemetryHandler = nullptr;

   /// <summary>Optional callback invoked once the Influx site has been resolved, before the telemetry topic is used.</summary>
   void (*_siteResolvedHandler)(const InfluxContext&) = nullptr;

   /// <summary>Optional parameterless callback invoked once the site/location has been resolved, before the telemetry topic is used.</summary>
   void (*_siteResolvedSimpleHandler)() = nullptr;

   /// <summary>Site choices offered when influxConfig.promptForContext is set.</summary>
   static constexpr const char* SITE_OPTIONS[] = { "Bragg", "Lake" };

   /// <summary>Commands registered via enableConfigCommands() when influxConfig.promptForContext is set, listed by "Help" alongside the built-ins.</summary>
   static constexpr DeviceServerClient::CommandInfo CONFIG_COMMANDS[] = {
      { "GetConfig", "Reports the current site and location", { "gc" }, {}, false, { "Config" } },
      {
         "SetConfig",
         "Persists a new site/location value (or prompts interactively from the shell if omitted); requires Restart to take effect",
         { "sc" },
         {
            { "key", "Config key (site or location)", false },
            { "value", "New value for the key", false },
         },
         false,
         { "Config" },
      },
   };

   /// <summary>Telemetry settings, copied from the constructor argument.</summary>
   TelemetryConfig _telemetryConfig;

   /// <summary>Resolves the telemetry topic and connects the telemetry client.</summary>
   TopicResolver _topicResolver;

   struct TopicDefinition
   {
      uint32_t handleId = 0;
      std::string topic;
      TelemetryTopicMetadata metadata;
   };
   std::vector<TopicDefinition> _pendingTopics;
   uint32_t _nextPendingTopicId = 1;
   TelemetryTopicHandle _pendingPrimaryHandle;
   std::string _derivedPrimaryTopic;

       /// <summary>Constructed by begin(), once the telemetry topic has been resolved.</summary>
       TelemetryPublisher* _client = nullptr;

       bool _telemetryEnabled = true;
       bool _topicRequiresRestart = false;

       Timer _publishTimer;

       /// <summary>The single instance, used by the static _onPublisherCommand() bridge function (DeviceServerClient::onConfigCommand() only accepts a captureless function pointer).</summary>
       inline static PublisherSketch* _publisherInstance = nullptr;

       /// <summary>Commands handled directly by PublisherSketch, listed by "Help" alongside the built-ins (SetTopic is only registered when _topicResolver.hasPrompts() is true).</summary>
       static constexpr DeviceServerClient::CommandInfo PUBLISHER_COMMANDS[] = {
          { "GetTopic", "Reports the current telemetry topic(s)", { "gt" }, {}, false, { "Telemetry" } },
          {
             "SetTopic",
             "Persists a new telemetry topic (some devices require Restart)",
             { "st" },
             {
                { "topic", "Telemetry topic name", true },
             },
             false,
             { "Telemetry" },
          },
       };

       ///
       /// <summary>
       /// Validates, persists, and (when restart isn't required) applies a new telemetry topic.
       /// </summary>
       /// <param name="value">New telemetry topic name.</param>
       /// <returns>Result or error message.</returns>
       ///
       std::string _applySetTopic(const std::string& value)
       {
          ASSERT(_client != nullptr);

          bool requiresRestart = _topicRequiresRestart;
          std::string result = _topicResolver.trySetTopic(value, !requiresRestart, requiresRestart);
          if (!requiresRestart && result.rfind("Error:", 0) != 0 && _client->getTopic() != value)
          {
             std::string oldTopic = _client->getTopic();
             if (!oldTopic.empty())
             {
                _client->removeTopic(oldTopic.c_str());
             }
             _client->setTopic(value);
          }
          return result;
       }

       ///
       /// <summary>
       /// Populates sketch-supplied extra config keys plus the resolved telemetry topic when
       /// this publisher prompts for its topic.
       /// </summary>
       /// <param name="out">Target JSON object for ExportConfig.</param>
       ///
       void _exportExtraConfig(JsonObject out) override
       {
          ConfigCommandHandler::_exportExtraConfig(out);

          if (_topicResolver.hasPrompts())
          {
             const char* resolved = _topicResolver.topic();
             if (resolved != nullptr && resolved[0] != '\0')
             {
                out["topic"] = resolved;
             }
          }
       }

       ///
       /// <summary>
       /// Delegates to sketch-supplied SetConfig callbacks first, then handles "topic" when
       /// this publisher prompts for its telemetry topic.
       /// </summary>
       /// <param name="key">Config key.</param>
       /// <param name="value">New value.</param>
       /// <param name="result">Receives the confirmation or error message.</param>
       /// <returns>True if the key was recognized; otherwise false.</returns>
       ///
       bool _trySetExtraConfig(const std::string& key, const std::string& value, std::string& result) override
       {
          if (ConfigCommandHandler::_trySetExtraConfig(key, value, result))
          {
             return true;
          }

          if (_topicResolver.hasPrompts() && strcasecmp(key.c_str(), "topic") == 0)
          {
             result = _applySetTopic(value);
             return true;
          }

          return false;
       }

       ///
       /// <summary>
       /// Handles the "GetTopic"/"SetTopic" commands registered by begin(). Registered
       /// with DeviceServerClient::onConfigCommand() since it only accepts a captureless
       /// function pointer.
       /// </summary>
       /// <param name="command">Full command text received from the DeviceServer.</param>
       /// <returns>True if the command was recognized and handled; otherwise false.</returns>
       ///
       static bool _onPublisherCommand(const char* command)
       {
          std::istringstream stream(command);
          std::string verb;
          stream >> verb;

          if (strcasecmp(verb.c_str(), "GetTopic") == 0)
          {
             std::string topics = _publisherInstance->_client != nullptr
                ? _publisherInstance->_client->formatTopics()
                : "";
             if (_publisherInstance->_client == nullptr)
             {
                const char* resolved = _publisherInstance->_topicResolver.topic();
                topics = resolved != nullptr ? resolved : "";
             }
             DeviceServerClient::respond(topics.c_str());
             return true;
          }
          if (_publisherInstance->_topicResolver.hasPrompts() && strcasecmp(verb.c_str(), "SetTopic") == 0)
          {
             std::string value;
             std::getline(stream >> std::ws, value);
             DeviceServerClient::respond(_publisherInstance->_applySetTopic(value).c_str());
             return true;
          }
          return false;
       }

   protected:
   ///
   /// <summary>
   /// Publisher's fixed-site fallback (used when influxConfig.prompts is empty): an empty
   /// InfluxContext, since Publisher has no fixed Influx site of its own.
   /// </summary>
   ///
   InfluxContext _resolveFixedSite() override
   {
      if (!_influxConfig.promptForContext)
      {
         return {};
      }

      static constexpr auto SITE_KEY = "site";
      static constexpr auto LOCATION_KEY = "location";
      static constexpr uint16_t PROMPT_TIMEOUT_S = 10;

      bool hasFixedSite = _influxConfig.context.site != nullptr && _influxConfig.context.site[0] != '\0';

      if (_skipBaseLocation && hasFixedSite)
      {
         _siteName = _influxConfig.context.site;
         _preferencesNamespace = DEVICE_CONFIG_NAMESPACE;
         _siteOptions = {};
         _commandPreferences = &_arduino->preferences;
         _enableConfigCommands(CONFIG_COMMANDS, std::size(CONFIG_COMMANDS));
         return { _influxConfig.context.bucket, _siteName.c_str(), "" };
      }

      _arduino->preferences.begin(DEVICE_CONFIG_NAMESPACE, true);
      bool hasSaved = (hasFixedSite || _arduino->preferences.isKey(SITE_KEY)) && _arduino->preferences.isKey(LOCATION_KEY);
      if (hasSaved)
      {
         _siteName = hasFixedSite ? _influxConfig.context.site : _arduino->preferences.getString(SITE_KEY);
         _locationName = _arduino->preferences.getString(LOCATION_KEY);
      }
      _arduino->preferences.end();

      if (!hasSaved && _config.preferencesNamespace != nullptr && strcmp(_config.preferencesNamespace, DEVICE_CONFIG_NAMESPACE) != 0)
      {
         _arduino->preferences.begin(_config.preferencesNamespace, true);
         bool hasLegacy = (hasFixedSite || _arduino->preferences.isKey(SITE_KEY)) && _arduino->preferences.isKey(LOCATION_KEY);
         if (hasLegacy)
         {
            _siteName = hasFixedSite ? _influxConfig.context.site : _arduino->preferences.getString(SITE_KEY);
            _locationName = _arduino->preferences.getString(LOCATION_KEY);
         }
         _arduino->preferences.end();

         if (hasLegacy)
         {
            _arduino->preferences.begin(DEVICE_CONFIG_NAMESPACE, false);
            if (_siteName.length() > 0)
            {
               _arduino->preferences.putString(SITE_KEY, _siteName);
            }
            _arduino->preferences.putString(LOCATION_KEY, _locationName);
            _arduino->preferences.end();
            hasSaved = true;
         }
      }

      bool reconfigure = !hasSaved;
      if (hasSaved && _shouldForcePrompt())
      {
         String savedLabel = "Keep saved: " + _siteName + "/" + _locationName;
         Serial.println("Reconfigure this device's site/location:");
         Serial.println("  1: " + savedLabel);
         Serial.println("  2: Enter new values");

#ifdef ARDUINO_TOUCH_SUPPORTED
         std::vector<String> labels = { savedLabel, "Enter new values" };
         reconfigure = _arduino->promptTouchOption("Reconfigure Site?", labels, 0, PROMPT_TIMEOUT_S * 1000UL) != 0;
#else
         _arduino->printDisplayInitLabel("Config... ");
         _arduino->printDisplayInitValue("Waiting for Serial", Color::YELLOW);
         reconfigure = SerialX::readSelectionWithTimeout(2, 0, PROMPT_TIMEOUT_S * 1000UL) != 0;
         _arduino->printDisplayInitValue("OK");
#endif
      }

      if (reconfigure)
      {
         if (hasFixedSite)
         {
            _siteName = _influxConfig.context.site;
         }
         else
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
            std::vector<String> siteLabels;
            for (const char* opt : SITE_OPTIONS)
            {
               siteLabels.push_back(opt);
            }
            size_t chosen = _arduino->promptTouchOption("Select Site", siteLabels);
            _siteName = SITE_OPTIONS[chosen];
#else
            _arduino->printDisplayInitLabel("Site... ");
            _arduino->printDisplayInitValue("Waiting for Serial", Color::YELLOW);
            String label = "Enter selection (1-" + String(std::size(SITE_OPTIONS)) + "): ";
            long selection = SerialX::promptForInt(label, 1, (long)std::size(SITE_OPTIONS));
            _siteName = SITE_OPTIONS[selection - 1];
            _arduino->printDisplayInitValue(_siteName.c_str());
#endif
         }

         #ifdef ARDUINO_TOUCH_SUPPORTED
         _locationName = _arduino->promptTouchText("Enter Location", _locationName);
#else
         _arduino->printDisplayInitLabel("Location... ");
         _arduino->printDisplayInitValue("Waiting for Serial", Color::YELLOW);

         String previousLocation = _locationName;
         String prompt = previousLocation.length() > 0
            ? "Enter location (blank to keep \"" + previousLocation + "\"): "
            : "Enter location: ";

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

         _arduino->preferences.begin(DEVICE_CONFIG_NAMESPACE, false);
         _arduino->preferences.putString(SITE_KEY, _siteName);
         _arduino->preferences.putString(LOCATION_KEY, _locationName);
         _arduino->preferences.end();
      }

      _preferencesNamespace = DEVICE_CONFIG_NAMESPACE;
      if (hasFixedSite)
      {
         _siteOptions = {};
      }
      else
      {
         _siteOptions = SITE_OPTIONS;
      }
      _commandPreferences = &_arduino->preferences;
      _enableConfigCommands(CONFIG_COMMANDS, std::size(CONFIG_COMMANDS));

      _printAndLogStatus("Location... ", (std::string(_siteName.c_str()) + "/" + _locationName.c_str()).c_str());

      InfluxContext site = _influxConfig.context;
      site.site = _siteName.c_str();
      site.location = _locationName.c_str();
      return site;
   }

   ///
   /// <summary>
   /// Returns whether the telemetry topic is selected from a prompt table.
   /// </summary>
   /// <returns>True if telemetryConfig.prompts is non-empty.</returns>
   ///
   bool _hasExtraPrompts() override
   {
      return _topicResolver.hasPrompts();
   }

   ///
   /// <summary>
   /// Resolves the telemetry topic and reports it.
   /// </summary>
   /// <param name="forcePrompt">If true, always prompts even if a saved topic exists.</param>
   ///
   void _resolveExtra(bool forcePrompt) override
   {
      if (_siteResolvedHandler != nullptr)
      {
         _siteResolvedHandler(_site);
      }

      if (_siteResolvedSimpleHandler != nullptr)
      {
         _siteResolvedSimpleHandler();
      }

      if (_topicResolver.isConfigured())
      {
         _topicResolver.resolve(_arduino, _status, forcePrompt);
      }
   }

   ///
   /// <summary>Publisher only uses Influx when a selectable site table or context resolved a bucket.</summary>
   ///
   bool _shouldUseInflux(bool hasSiteTable) override
   {
      return hasSiteTable || (_influxConfig.promptForContext && _site.bucket != nullptr && _site.bucket[0] != '\0');
   }

   ///
   /// <summary>
   /// Constructs the telemetry WebSocket client and starts its connection, then blocks
   /// (via ArduinoBase::waitForClient()) until it resolves (connects or fails) before
   /// returning, so its "Telemetry... " label always completes before the next setup
   /// step (DeviceServerClient::begin()) can print anything. The telemetry client itself remains
   /// fully async - only this setup-time wait is blocking - and Influx::endInit() is not
   /// called since the initialization display (WiFi, Time, Influx, and now Telemetry
   /// rows) is left on-screen so the connection's OK/FAILED result (printed by
   /// TelemetryEventHandler) stays visible. Sketches that show a different UI once
   /// connected (e.g. via client()->isStarted()) are responsible for clearing the
   /// display themselves at that point.
   /// </summary>
   ///
   void _afterOTASetup() override
   {
      TelemetryConfig effectiveConfig = _telemetryConfig;
      if (_site.site != nullptr && _site.site[0] != '\0' && (effectiveConfig.site == nullptr || effectiveConfig.site[0] == '\0'))
      {
         effectiveConfig.site = _site.site;
      }
      if (_site.location != nullptr && _site.location[0] != '\0' && (effectiveConfig.location == nullptr || effectiveConfig.location[0] == '\0'))
      {
         effectiveConfig.location = _site.location;
      }

      const char* resolvedTopic = _topicResolver.topic();
      std::string primaryTopic;
      if (resolvedTopic != nullptr && resolvedTopic[0] != '\0')
      {
         primaryTopic = resolvedTopic;
      }
      else if (effectiveConfig.quantity != nullptr && effectiveConfig.quantity[0] != '\0' &&
         effectiveConfig.group != nullptr && effectiveConfig.group[0] != '\0')
      {
         _derivedPrimaryTopic = buildTelemetryTopic(
            effectiveConfig.site,
            effectiveConfig.group,
            effectiveConfig.location,
            effectiveConfig.quantity,
            effectiveConfig.item);
         primaryTopic = _derivedPrimaryTopic;
      }

      _client = new TelemetryPublisher(primaryTopic, effectiveConfig, _status, _customTelemetryHandler != nullptr ? _customTelemetryHandler : &_telemetryHandler);
      if (_site.site != nullptr && _site.site[0] != '\0')
      {
         _client->setSite(_site.site);
      }
      if (_site.location != nullptr && _site.location[0] != '\0')
      {
         _client->setLocation(_site.location);
      }
      _client->setPublishingEnabled(_telemetryEnabled);
      if (_topicRequiresRestart)
      {
         std::string oldTopic = _topicResolver.pendingRemoval();
         if (!oldTopic.empty())
         {
            if (oldTopic == _client->getTopic())
            {
               _topicResolver.clearPendingRemoval(oldTopic);
            }
            else
            {
               _client->onTopicRemoval([this](const std::string& topic) { _topicResolver.clearPendingRemoval(topic); });
               _client->removeTopic(oldTopic.c_str());
            }
         }
      }
      for (const TopicDefinition& definition : _pendingTopics)
      {
         TelemetryTopicHandle handle = definition.topic.empty()
            ? _client->_createTopicWithId(definition.handleId, definition.metadata)
            : _client->_createTopicWithId(definition.handleId, definition.topic.c_str(), definition.metadata);
         const std::string* name = _client->getTopicName(handle);
         if (name != nullptr && !_client->getTopic().empty() && *name == _client->getTopic())
         {
            _client->setPrimaryTopic(handle);
         }
      }
      _pendingTopics.clear();
      if (_pendingPrimaryHandle.isValid())
      {
         _client->setPrimaryTopic(_pendingPrimaryHandle);
         _pendingPrimaryHandle = {};
      }
      _client->connect(_arduino, _status);

      _publisherInstance = this;
      size_t commandCount = _topicResolver.hasPrompts() ? std::size(PUBLISHER_COMMANDS) : 1;
      DeviceServerClient::onConfigCommand(_onPublisherCommand, PUBLISHER_COMMANDS, commandCount);
   }

   ///
   /// <summary>Publishes the current value (if due) and polls the telemetry client, before the standard OTA/sensor/Influx loop work runs.</summary>
   ///
   void _beforeOTACheck() override
   {
      if (_client->isStarted())
      {
         // without a delay, the waveshare crashes (not needed on Playground boards)
         #ifndef ARDUINO_PLAYGROUND_SUPPORTED
         delay(1);
#endif

         if (_telemetryEnabled && _publishTimer.ready() && _valueSource != nullptr)
         {
            _client->setValue(_valueSource());
         }
      }

      _client->loop(); // Continuously poll for events and maintain connection
   }

   ///
   /// <summary>Publisher only runs the standard Influx post/flush cycle once telemetry has started.</summary>
   ///
   bool _extraInfluxReadyCondition() override
   {
      return _client->isStarted();
   }

   ///
   /// <summary>Publisher posts points asynchronously.</summary>
   ///
   bool _postAsync() override
   {
      return true;
   }

public:
   ///
   /// <summary>
   /// Creates a PublisherSketch bound to the given board and configuration. Register
   /// sensors, the value source, extra Influx points, and loop hooks afterward, then
   /// call begin().
   /// </summary>
   /// <param name="config">Shared configuration.</param>
   /// <param name="influxConfig">InfluxDB settings.</param>
   /// <param name="telemetryConfig">Telemetry settings (topic table or fixed topic, decimals, publish cadence).</param>
   ///
   PublisherSketch(const SketchConfig& config, const InfluxConfig& influxConfig, const TelemetryConfig& telemetryConfig)
      : InfluxSketchBase(config, influxConfig),
#ifdef ARDUINO_DISPLAY_SUPPORTED
        _telemetryHandler(_status, &arduino),
#else
        _telemetryHandler(_status),
#endif
        _telemetryConfig(telemetryConfig),
        _topicResolver(config.preferencesNamespace, &_telemetryConfig),
        _publishTimer(telemetryConfig.publishIntervalMs)
   {
   }

   ///
   /// <summary>
   /// Creates a telemetry-only PublisherSketch (no InfluxDB upload) that prompts for and
   /// persists the device location under a fixed site (or prompts for site as well when
   /// fixedSite is nullptr).
   /// </summary>
   /// <param name="config">Shared configuration.</param>
   /// <param name="telemetryConfig">Telemetry settings (topic table or fixed topic, decimals, publish cadence).</param>
   /// <param name="fixedSite">Fixed site name (defaults to "Bragg"), or nullptr to prompt for site.</param>
   ///
   PublisherSketch(const SketchConfig& config, const TelemetryConfig& telemetryConfig, const char* fixedSite = "Bragg")
      : PublisherSketch(config, InfluxConfig{ .context = { nullptr, fixedSite, nullptr }, .promptForContext = true }, telemetryConfig)
   {
   }

   ///
   /// <summary>
   /// Registers the function that produces the value streamed over telemetry at the
   /// configured publish cadence. If the underlying sensor needs to be read/refreshed
   /// first (e.g. calling read() on a driver before x()/y()/etc. return updated values),
   /// do that inside valueFunc before returning the value.
   /// </summary>
   /// <param name="valueFunc">Captureless function returning the value to publish.</param>
   ///
   void setValueSource(float (*valueFunc)())
   {
      _valueSource = valueFunc;
   }

   ///
   /// <summary>
   /// Requires a restart to apply SetTopic when the topic determines boot-time hardware.
   /// Call before begin().
   /// </summary>
   /// <param name="required">True to defer topic changes until restart.</param>
   ///
   void setTopicRequiresRestart(bool required)
   {
      _topicRequiresRestart = required;
   }

   ///
   /// <summary>
   /// Sets the primary topic's structured item dimension (e.g. "Ultrasonic", "Pressure")
   /// before the telemetry client is constructed during begin(). Useful when the item is
   /// determined dynamically after site or topic resolution (e.g. inside an addSensor
   /// callback).
   /// </summary>
   /// <param name="item">Item name (must not be nullptr or contain '/'), or empty to omit.</param>
   ///
   void setTelemetryItem(const char* item)
   {
      ASSERT(item != nullptr);
      ASSERT(strchr(item, '/') == nullptr);
      ASSERT(_client == nullptr);

      _telemetryConfig.item = item;
   }

   ///
   /// <summary>
   /// Registers a function called during begin() once the Influx site/location has been
   /// resolved, before the telemetry topic is read. Lets a sketch build its telemetry
   /// topic (e.g. into the buffer TelemetryConfig::topic points to) from the site.
   /// </summary>
   /// <param name="handler">Captureless function receiving the resolved site.</param>
   ///
   void onSiteResolved(void (*handler)(const InfluxContext&))
   {
      _siteResolvedHandler = handler;
   }

   ///
   /// <summary>
   /// Registers a parameterless function called during begin() once the device's site and
   /// location have been resolved, before the telemetry topic is read.
   /// </summary>
   /// <param name="handler">Captureless function invoked after site/location resolution.</param>
   ///
   void onSiteResolved(void (*handler)())
   {
      _siteResolvedSimpleHandler = handler;
   }

   ///
   /// <summary>
   /// Registers a custom telemetry event handler (e.g. to drive custom on-screen status
   /// text/colors), used instead of the default TelemetryEventHandler. Must be called
   /// before begin(), since begin() constructs the telemetry client with whichever
   /// handler is active at that point.
   /// </summary>
   /// <param name="handler">Custom handler instance, owned by the caller.</param>
   ///
   void setTelemetryHandler(TelemetryEventHandler* handler)
   {
      _customTelemetryHandler = handler;
   }

   ///
   /// <summary>
   /// Registers a callback invoked when telemetry finishes starting (and again if
   /// telemetry recovers after a nonfatal error), run after the default
   /// TelemetryEventHandler::onStarted()/onRecovered() behavior (status set to RUNNING,
   /// etc.). Useful for sketch-specific startup completion behavior (e.g. turning off the
   /// status LED) without the risk of subclassing TelemetryEventHandler and missing
   /// base-class behavior PublisherSketch relies on. Ignored if a custom handler is
   /// registered via setTelemetryHandler(), since that replaces this default handler
   /// entirely. Must be called before begin().
   /// </summary>
   /// <param name="callback">Function invoked once telemetry finishes starting or recovers from a nonfatal error.</param>
   ///
   void setOnStartedCallback(std::function<void()> callback)
   {
      _telemetryHandler.setOnStartedCallback(callback);
   }

   ///
   /// <summary>Returns the telemetry client, constructed by begin().</summary>
   ///
   TelemetryPublisher* client()
   {
      return _client;
   }

   ///
   /// <summary>
   /// Creates or updates a topic's complete metadata. May be called before begin().
   /// Definitions are retained and automatically sent again after reconnecting.
   /// </summary>
   /// <param name="topic">Nonempty topic name.</param>
   /// <param name="metadata">Complete topic attributes; omitted attributes are cleared.</param>
   /// <returns>Opaque handle that can be passed to submit() and removeTopic().</returns>
   ///
   TelemetryTopicHandle createTopic(const char* topic, const TelemetryTopicMetadata& metadata)
   {
      ASSERT(topic != nullptr && topic[0] != '\0');
      ASSERT(metadata.decimals >= -1 && metadata.decimals <= 15);
      ASSERT(metadata.location.find('/') == std::string::npos);
      ASSERT(metadata.item.find('/') == std::string::npos);

      if (_client != nullptr)
      {
         return _client->createTopic(topic, metadata);
      }

      for (TopicDefinition& definition : _pendingTopics)
      {
         if (definition.topic == topic)
         {
            definition.metadata = metadata;
            return { definition.handleId };
         }
      }
      uint32_t id = _nextPendingTopicId++;
      _pendingTopics.push_back({ id, topic, metadata });
      return { id };
   }

   ///
   /// <summary>
   /// Creates or updates a topic using only structured metadata; the canonical topic string
   /// is derived automatically from the resolved site, location, default group, and metadata.
   /// May be called in setup() before begin() (even before site/location are resolved) or at
   /// runtime after begin().
   /// </summary>
   /// <param name="metadata">Complete topic attributes (quantity is required; site, location, and group inherit from the sketch if empty).</param>
   /// <returns>Opaque handle that can be passed to submit() and removeTopic().</returns>
   ///
   TelemetryTopicHandle createTopic(const TelemetryTopicMetadata& metadata)
   {
      ASSERT(!metadata.quantity.empty());
      ASSERT(metadata.decimals >= -1 && metadata.decimals <= 15);
      ASSERT(metadata.location.find('/') == std::string::npos);
      ASSERT(metadata.item.find('/') == std::string::npos);

      if (_client != nullptr)
      {
         return _client->createTopic(metadata);
      }

      for (TopicDefinition& definition : _pendingTopics)
      {
         if (definition.topic.empty() &&
            definition.metadata.site == metadata.site &&
            definition.metadata.location == metadata.location &&
            definition.metadata.item == metadata.item &&
            definition.metadata.group == metadata.group &&
            definition.metadata.quantity == metadata.quantity)
         {
            definition.metadata = metadata;
            return { definition.handleId };
         }
      }
      uint32_t id = _nextPendingTopicId++;
      _pendingTopics.push_back({ id, "", metadata });
      return { id };
   }

   ///
   /// <summary>
   /// Sets the primary telemetry topic (used by setValueSource()) from a topic handle
   /// returned by createTopic(), or clears it when given an invalid handle. May be called
   /// before or after begin().
   /// </summary>
   /// <param name="handle">Topic handle returned by createTopic(), or invalid handle to clear.</param>
   ///
   void setPrimaryTopic(TelemetryTopicHandle handle)
   {
      if (_client != nullptr)
      {
         _client->setPrimaryTopic(handle);
         return;
      }

      _pendingPrimaryHandle = handle;
   }

   ///
   /// <summary>
   /// Submits a numeric sample for a previously created topic. Samples are sent only
   /// after the server approves that topic on the current connection.
   /// </summary>
   /// <param name="topic">Previously created topic name.</param>
   /// <param name="value">Sample value; NAN indicates an unavailable reading.</param>
   /// <returns>True if sent; false if unavailable, unchanged, disconnected, or unapproved.</returns>
   ///
   bool submit(const char* topic, double value)
   {
      ASSERT(_client != nullptr);

      return _client->submit(topic, value);
   }

   ///
   /// <summary>
   /// Submits a numeric sample for a previously created topic handle. Samples are sent only
   /// after the server approves that topic on the current connection.
   /// </summary>
   /// <param name="handle">Valid handle returned by createTopic().</param>
   /// <param name="value">Sample value; NAN indicates an unavailable reading.</param>
   /// <returns>True if sent; false if unavailable, unchanged, disconnected, or unapproved.</returns>
   ///
   bool submit(TelemetryTopicHandle handle, double value)
   {
      ASSERT(_client != nullptr);

      return _client->submit(handle, value);
   }

   ///
   /// <summary>
   /// Retires a previously created topic handle and queues its removal from the server.
   /// </summary>
   /// <param name="handle">Valid handle returned by createTopic().</param>
   ///
   void removeTopic(TelemetryTopicHandle handle)
   {
      ASSERT(_client != nullptr);

      _client->removeTopic(handle);
   }

   ///
   /// <summary>
   /// Enables or disables publishing to the telemetry server. May be called before begin()
   /// or at runtime; when disabled, no topic creations or samples are sent.
   /// </summary>
   /// <param name="enabled">True to send telemetry; false to pause all telemetry publishing.</param>
   ///
   void setTelemetryEnabled(bool enabled)
   {
      _telemetryEnabled = enabled;
      if (_client != nullptr)
      {
         _client->setPublishingEnabled(enabled);
      }
   }

   ///
   /// <summary>
   /// Reports whether telemetry publishing is currently enabled.
   /// </summary>
   /// <returns>True if telemetry publishing is enabled; otherwise false.</returns>
   ///
   bool isTelemetryEnabled() const
   {
      return _telemetryEnabled;
   }

   ///
   /// <summary>Returns the resolved or derived primary telemetry topic (only valid after begin() returns).</summary>
   ///
   const char* telemetryTopic() const
   {
      if (_client != nullptr && !_client->getTopic().empty())
      {
         return _client->getTopic().c_str();
      }
      const char* resolved = _topicResolver.topic();
      if (resolved != nullptr && resolved[0] != '\0')
      {
         return resolved;
      }
      return !_derivedPrimaryTopic.empty() ? _derivedPrimaryTopic.c_str() : resolved;
   }

   ///
   /// <summary>
   /// Updates the device's location in memory, Preferences, InfluxContext, and DeviceServerClient.
   /// </summary>
   /// <param name="location">Non-empty new location string.</param>
   ///
   void setLocation(const char* location) override
   {
      ConfigCommandHandler::setLocation(location);
      _site.location = _locationName.c_str();
      if (_client != nullptr)
      {
         _client->setLocation(_site.location);
      }
   }
};
