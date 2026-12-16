#pragma once

#include <cmath>
#include <cstring>
#include <functional>
#include <map>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

#include <ArduinoJson.h>
#include <WebSocketsClient.h>
#include <esp_timer.h>

#include "DeviceHealth.h"
#include "DeviceServerClient.h"
#include "RollingRate.h"
#include "Status.h"
#include "Stopwatch.h"
#include "TelemetryConfig.h"
#include "Timer.h"
#include "Util.h"
#include "Logger.h"
#include "WebSocketJsonClient.h"

// Display-based error rendering is only available on boards with a display.
// ARDUINO_DISPLAY_SUPPORTED is defined by ArduinoBoard.h when the target board has one.
#ifdef ARDUINO_DISPLAY_SUPPORTED
#include "ArduinoWithDisplay.h"
#endif

///
/// <summary>
/// Number of seconds to wait before resetting the device after a telemetry error or
/// disconnect, giving Serial/display output time to be seen.
/// </summary>
///
constexpr float TELEMETRY_RESET_DELAY_S = 10.0f;

///
/// <summary>
/// Number of minutes the telemetry connection may stay down (dropped or never connected)
/// while the WebSocket retries in the background before the outage is reported to the
/// event handler, which by default resets the device.
/// </summary>
///
constexpr float TELEMETRY_OUTAGE_RESET_M = 10.0f;

///
/// <summary>
/// Maximum number of samples kept by TelemetryClient's rolling message rate tracker.
/// </summary>
///
constexpr uint16_t TELEMETRY_RATE_NUM_SAMPLES = 1000;

///
/// <summary>
/// Time window, in seconds, over which TelemetryClient averages its message rate.
/// </summary>
///
constexpr float TELEMETRY_RATE_WINDOW_S = 2.0f;

///
/// <summary>
/// Throttles logging of telemetry reconnect failures (disconnects, failed connection
/// attempts, errors) so a persistent outage doesn't flood the log with one message per
/// retry attempt - the underlying WebSocket keeps retrying in the background, often
/// multiple times per minute. The first failure since the last successful connection is
/// logged immediately with a caller-supplied detail message; further failures are
/// suppressed until the configured interval has elapsed, at which point a summary is
/// logged reporting the total elapsed downtime so far, and so on for as long as the
/// outage continues. Call reportSuccess() once the topic starts working again so the
/// next failure is logged immediately. Useful both for TelemetryEventHandler overrides
/// and for minimal/custom WebSocket clients (e.g. a sketch subscribing to a topic the
/// telemetry server can't yet multiplex onto an existing TelemetrySubscriber's
/// connection).
/// </summary>
///
class ReconnectLogThrottle
{
private:
   std::string _topic;
   bool _failureActive = false;
   TimerSecs _logTimer;
   Stopwatch _outageStopwatch;

public:
   ///
   /// <summary>
   /// Initializes a new instance of the ReconnectLogThrottle class.
   /// </summary>
   /// <param name="topic">Telemetry topic name, used in the throttled "still down" summary message.</param>
   /// <param name="intervalSecs">Minimum time between "still down" summary log messages, in seconds.</param>
   ///
   ReconnectLogThrottle(const std::string& topic, float intervalSecs)
      : _topic(topic), _logTimer(intervalSecs)
   {
   }

   ///
   /// <summary>
   /// Logs a reconnect-related failure, throttled as described in the class summary.
   /// </summary>
   /// <param name="detail">Detail message to log for the first failure in a new outage.</param>
   ///
   void reportFailure(const std::string& detail)
   {
      if (!_failureActive)
      {
         _failureActive = true;
         _logTimer.reset();
         _outageStopwatch.reset();
         _outageStopwatch.start();
         Logger.log(detail, LogSeverity::ERROR, "Telemetry");
      }
      else if (_logTimer.ready())
      {
         _logTimer.reset();
         uint16_t elapsedMinutes = (uint16_t)lround(_outageStopwatch.elapsedSecs() / 60.0);
         Logger.log("Haven't been able to reconnect to telemetry topic '" + _topic + "' for the last " + std::to_string(elapsedMinutes) + " minutes", LogSeverity::ERROR, "Telemetry");
      }
   }

   ///
   /// <summary>
   /// Marks the topic as healthy again, so the next failure is logged immediately
   /// instead of being throttled.
   /// </summary>
   ///
   void reportSuccess()
   {
      _failureActive = false;
      _outageStopwatch.stop();
   }
};

///
/// <summary>
/// Handles telemetry client lifecycle events (connect, disconnect, start, error, and
/// sent/received text). Provides default behavior for each event; sketches that need
/// custom behavior should derive from this class and override only the methods they
/// need. Contract: every override must call the base class implementation (typically
/// first) so any current or future logic added to the base method (e.g. status
/// updates, disconnect/reset handling) is never silently skipped.
/// </summary>
///
class TelemetryEventHandler
{
private:
   IStatus* _status;
#ifdef ARDUINO_DISPLAY_SUPPORTED
   ArduinoWithDisplay* _display;
#endif

public:
   ///
   /// <summary>
   /// Initializes a new instance of the TelemetryEventHandler class.
   /// </summary>
   /// <param name="status">Status indicator updated by the default event handling.</param>
#ifdef ARDUINO_DISPLAY_SUPPORTED
   /// <param name="display">Optional display used to report fatal outages before resetting.</param>
#endif
   ///
#ifdef ARDUINO_DISPLAY_SUPPORTED
   explicit TelemetryEventHandler(IStatus* status, ArduinoWithDisplay* display = nullptr) : _status(status), _display(display)
   {
   }
#else
   explicit TelemetryEventHandler(IStatus* status) : _status(status)
   {
   }
#endif

   virtual ~TelemetryEventHandler() = default;

   ///
   /// <summary>
   /// Invoked when the telemetry WebSocket connection is established. Default
   /// implementation does nothing.
   /// </summary>
   ///
   virtual void onConnected()
   {
   }

   ///
   /// <summary>
   /// Invoked when the telemetry client finishes starting up. Default implementation
   /// sets the status to RUNNING. The "Telemetry..." label printed by
   /// ArduinoBase::initClient() is completed by TelemetryClient::connect(), so this
   /// method does not print anything. Overrides
   /// </summary>
   ///
   virtual void onStarted()
   {
      _status->setStatus(Status::RUNNING);
   }

   ///
   /// <summary>
   /// Invoked when the telemetry connection has been down for TELEMETRY_OUTAGE_RESET_M
   /// minutes after being lost (the client retries in the background until then).
   /// Default implementation logs the reason,
   /// since a disconnect can happen at any time and not just while the "Telemetry..."
   /// label is still on screen, sets the status to FAILED, and resets the device.
   /// Overrides must call this base implementation (see class remarks).
   /// </summary>
   /// <param name="reason">Reason for the disconnect, as reported by the telemetry client</param>
   ///
   virtual void onDisconnected(const std::string& reason)
   {
      Logger.log("Telemetry connection lost (" + String(reason.c_str()) + "). Restarting in " + String(int(TELEMETRY_RESET_DELAY_S)) + "s", LogSeverity::ERROR, "Telemetry");

#ifdef ARDUINO_DISPLAY_SUPPORTED
      if (_display != nullptr)
      {
         // Unlike onConnectionFailed(), a disconnect can happen at any time after a
         // successful connection, not just while the "Telemetry..." label printed by
         // ArduinoBase::initClient() is still on screen, so print a standalone message
         // instead of assuming there's a label row to complete.
         _display->setTextSize(2);
         _display->clearDisplay();
         _display->display.setTextWrap(true);
         _display->println("Telemetry connection lost", Color::RED);
         _display->println(reason, Color::RED);
      }
#endif

      _status->setStatus(Status::FAILED);
      Util::reset(TELEMETRY_RESET_DELAY_S, std::string("Telemetry connection lost (") + reason + ")");
   }

   ///
   /// <summary>
   /// Invoked when the WebSocket has never successfully connected for
   /// TELEMETRY_OUTAGE_RESET_M minutes (retried in the background until then; e.g. the
   /// server isn't running, or it's unreachable). Default
   /// implementation logs a clearer message than the raw low-level socket teardown
   /// reason, completes the "Telemetry..." label (if a display was supplied) with
   /// "FAILED", sets the status to FAILED, and resets the device. Overrides must call
   /// this base implementation (see class remarks).
   /// </summary>
   /// <param name="reason">Low-level reason reported by the telemetry client, if any</param>
   ///
   virtual void onConnectionFailed(const std::string& reason)
   {
      Logger.log("Could not connect to telemetry server (" + String(reason.c_str()) + "). Restarting in " + String(int(TELEMETRY_RESET_DELAY_S)) + "s", LogSeverity::ERROR, "Telemetry");

#ifdef ARDUINO_DISPLAY_SUPPORTED
      if (_display != nullptr)
      {
         // Completes the "Telemetry..." label printed by ArduinoBase::initClient() -
         // see the matching comment in onStarted() above.
         _display->printlnR("FAILED", Color::RED);
         _display->println(reason, Color::RED);
      }
#endif

      _status->setStatus(Status::FAILED);
      Util::reset(TELEMETRY_RESET_DELAY_S, std::string("Could not connect to telemetry server (") + reason + ")");
   }

   ///
   /// <summary>
   /// Invoked when the telemetry client reports a nonfatal error. Default implementation
   /// logs the message and sets the status to FAILED without resetting the device or
   /// changing the display, preserving static content and incremental rendering state.
   /// </summary>
   /// <param name="message">Error message reported by the telemetry client</param>
   ///
   virtual void onError(const std::string& message)
   {
      Logger.log(message, LogSeverity::ERROR, "Telemetry");
      _status->setStatus(Status::FAILED);
   }

   ///
   /// <summary>
   /// Invoked when telemetry traffic succeeds after a previous nonfatal onError() call,
   /// provided no wanted topic remains rejected. Default implementation restores the
   /// status to RUNNING.
   /// </summary>
   ///
   virtual void onRecovered()
   {
      _status->setStatus(Status::RUNNING);
   }

   ///
   /// <summary>
   /// Invoked whenever a text message is sent. Default implementation does nothing;
   /// Serial echo logging of sent messages is handled independently by
   /// TelemetryClient and isn't tied to this override, so subclasses don't need to
   /// call the base implementation to preserve it.
   /// </summary>
   /// <param name="message">The message text that was sent</param>
   ///
   virtual void onSendText(const std::string& message)
   {
      (void)message;
   }

   ///
   /// <summary>
   /// Invoked whenever a telemetry sample is received. Default implementation does
   /// nothing; Serial echo logging of received messages is handled independently by
   /// TelemetryClient and isn't tied to this override, so subclasses don't need to
   /// call the base implementation to preserve it.
   /// </summary>
   /// <param name="value">The numeric sample value that was received</param>
   ///
   virtual void onReceiveSample(double value)
   {
      (void)value;
   }
};

#ifdef ARDUINO_DISPLAY_SUPPORTED
///
/// <summary>
/// TelemetryEventHandler specialization for subscriber "viewer" sketches that render
/// telemetry values on a display (e.g. Air_Viewer, Wind_Viewer, Wave_Viewer). Tracks
/// whether the static, mostly-unchanging parts of the screen (header, labels, etc.)
/// need a full clear and redraw, separately from a telemetry (re)connection: every
/// successful connect/reconnect calls onStarted(), but that by itself should only
/// reset per-value tracking state (via onReconnected()), not repaint the whole screen -
/// a flaky connection that reconnects repeatedly would otherwise flicker the display
/// once per reconnect. needsFullRedraw is set true initially (first draw after
/// startup).
/// </summary>
///
class TelemetryViewerEventHandler : public TelemetryEventHandler
{
public:
   // Set initially (for the first draw after setup()) and whenever the whole screen
   // needs to be cleared and redrawn. Not set on telemetry reconnection; see onReconnected().
   bool needsFullRedraw = true;

   ///
   /// <summary>
   /// Initializes a new instance of the TelemetryViewerEventHandler class.
   /// </summary>
   /// <param name="status">Status indicator updated by the default event handling.</param>
   /// <param name="display">Display used to report fatal outages by onDisconnected()/onConnectionFailed().</param>
   ///
   explicit TelemetryViewerEventHandler(IStatus* status, ArduinoWithDisplay* display) : TelemetryEventHandler(status, display)
   {
   }

   void onStarted() override
   {
      TelemetryEventHandler::onStarted();
      onReconnected();
   }

   ///
   /// <summary>
   /// Invoked every time the telemetry client (re)starts, including the first start.
   /// Default implementation does nothing. Override to reset per-value tracking state
   /// (e.g. drawn values, bar positions) so stale values redraw cleanly, without
   /// forcing a full clearDisplay()/redraw of the static screen content.
   /// </summary>
   ///
   virtual void onReconnected()
   {
   }
};
#endif

///
/// <summary>
/// Client for the TelemetryServer (WebSocket at /ws, optionally TLS).
/// </summary>
/// <remarks>
/// A client is either a publisher (DEVICE role) or a subscriber (CLIENT role).
/// Protocol (JSON text frames):
///   Handshake, sent on connect: {"type":"hello","role":"device","deviceId":"AA:BB:CC:DD:EE:FF","description":"...","token":"...","site":"...","location":"...","group":"..."} or {"type":"hello","role":"client","deviceId":"AA:BB:CC:DD:EE:FF","description":"...","token":"...","topics":["A","B"],"filters":[{"site":"Bragg","group":"AirQuality"}]}
///   Server reply:               {"type":"ack","role":"device"} or {"type":"ack","role":"client","topics":["A","B"]}
///   Subscribe (client to server): {"type":"subscribe","topics":["A","B"],"filters":[...]}
///   Create (device to server): {"type":"createTopic","topic":"Bragg/Power/Garage/StudioEast/Power","metadata":{"item":"StudioEast","quantity":"Power","unit":"W","decimals":0}}
///   Topic approval: {"type":"topicAck","topic":"Test","status":"created"} (or "updated"/"unchanged")
///   Remove (device to server): {"type":"removeTopic","topic":"Test"}
///   Removal acknowledgment: {"type":"topicAck","topic":"Test","status":"removed"} (or "not_found")
///   Topic rejection: {"type":"topicError","requestType":"createTopic","topic":"Test","code":"forbidden","message":"..."}
///   Sample (either direction): {"type":"sample","topic":"Test","value":1.23,"dt":100}
///   Metadata (server to client): {"type":"topic","topic":"Test","metadata":{"unit":"W","decimals":2}}
/// Samples are submitted only after the handshake and topic creation are acknowledged.
/// The "dt" field is microseconds since this topic's previous sample on this connection, or 0 for its first.
/// An optional fallback endpoint lets the client alternate between two servers (e.g. the
/// public Cloudflare host and a LAN server) until one works.
/// </remarks>
///
class TelemetryClient : public WebSocketJsonClient
{
   friend class PublisherSketch;

public:
   enum class Role
   {
      DEVICE,
      CLIENT,
   };

   typedef std::function<void(const std::string& topic, double value, int64_t dtMicros)> SampleHandler;
   typedef std::function<void(const TelemetryTopicMetadata& metadata, double value, int64_t dtMicros)> MetadataSampleHandler;
   typedef std::function<void(double value, int64_t dtMicros)> ValueSampleHandler;
   typedef std::function<void(const std::string& topic, const TelemetryTopicMetadata& metadata)> TopicHandler;
   typedef std::function<void(const std::string& topic)> TopicRemovalHandler;
   typedef std::function<void(const TelemetryTopicMetadata& metadata)> MetadataTopicRemovalHandler;

private:
   enum class TopicState
   {
      UNSENT,
      PENDING,
      TIMED_OUT,
      APPROVED,
      REJECTED,
      REMOVE_UNSENT,
      REMOVE_PENDING,
      REMOVE_TIMED_OUT,
   };

   static constexpr float TOPIC_REJECTED_RETRY_INTERVAL_S = 30.0f;

   struct TopicDefinition
   {
      std::string topic;
      TelemetryTopicMetadata metadata;
      uint32_t handleId = 0;
      TopicState state = TopicState::UNSENT;
      bool metadataChanged = false;
      bool wanted = true;
      bool hasSubmitted = false;
      bool hasFailed = false;
      int64_t micros = 0;
      double lastSample = 0.0;
      std::string lastValue;
      std::string lastError;
      TimerMillis ackTimer{ HANDSHAKE_ACK_TIMEOUT_MS };
      TimerSecs retryTimer{ TOPIC_REJECTED_RETRY_INTERVAL_S };
   };

   struct FilteredSampleBinding
   {
      TelemetryTopicFilter filter;
      ValueSampleHandler handler;
   };

   std::string _topic;
   TelemetryConfig _config;
   Role _role = Role::DEVICE;
   std::string _site;
   std::string _location;
   std::string _group;
   std::vector<std::string> _topics;
   std::vector<TelemetryTopicFilter> _filters;
   std::map<std::string, TelemetryTopicMetadata, std::less<>> _receivedTopics;
   SampleHandler _sampleHandler = nullptr;
   MetadataSampleHandler _metadataSampleHandler = nullptr;
   ValueSampleHandler _valueSampleHandler = nullptr;
   std::vector<FilteredSampleBinding> _filteredSampleHandlers;
   TopicHandler _topicHandler = nullptr;
   TopicRemovalHandler _topicRemovalHandler = nullptr;
   MetadataTopicRemovalHandler _metadataTopicRemovalHandler = nullptr;
   float _value = NAN;
   RollingRate _rate;
   std::vector<TopicDefinition> _topicDefinitions;
   uint32_t _nextTopicId = 1;
   bool _publishingEnabled = true;
   bool _hasError = false;

   static constexpr float CONNECTION_WARNING_INTERVAL_M = 1.0f;
   TimerSecs _connectionWarningTimer{ CONNECTION_WARNING_INTERVAL_M * 60.0f };
   bool _connectionWarningLogged = false;

   // user event handler; owned by this instance only when created by the constructor
   TelemetryEventHandler* _handler = nullptr;
   bool _ownsHandler = false;

   static constexpr uint32_t HEARTBEAT_PING_MS = 15000;
   static constexpr uint32_t HEARTBEAT_TIMEOUT_MS = 3000;
   static constexpr uint8_t HEARTBEAT_FAILURES = 2;

   // Sketch name/version, combined into _description by setSketchInfo() (called by
   // SketchBase's constructor) and sent in every handshake so the server can identify
   // which firmware is connecting.
   static inline std::string _description;

   /// <summary>The most recently started TelemetryClient instance, targeted by _onTelemetryCommand().</summary>
   static inline TelemetryClient* _activeClient = nullptr;

   /// <summary>Command registered with DeviceServerClient by begin(), listed alongside the built-ins.</summary>
   static constexpr DeviceServerClient::CommandInfo TELEMETRY_COMMANDS[] = {
      { "GetTelemetryStatus", "Reports whether the telemetry WebSocket is connected/ready, the current topic, and the sample rate", { "gts" }, {}, false, { "Telemetry" } },
   };

   ///
   /// <summary>
   /// Handles the "GetTelemetryStatus" command registered by begin().
   /// </summary>
   /// <param name="command">Full command text received from the DeviceServer.</param>
   /// <returns>True if the command was recognized and handled; otherwise false.</returns>
   ///
   static bool _onTelemetryCommand(const char* command)
   {
      std::istringstream stream(command);
      std::string verb;
      stream >> verb;

      if (strcasecmp(verb.c_str(), "GetTelemetryStatus") == 0)
      {
         if (_activeClient == nullptr)
         {
            DeviceServerClient::respond("No active telemetry client");
            return true;
         }

         std::string result = std::string("topic=\"") + _activeClient->getTopic() + "\"\n" +
            "connected=" + (_activeClient->isConnected() ? "true" : "false") + "\n" +
            "ready=" + (_activeClient->isReady() ? "true" : "false") + "\n" +
            "publishing=" + (_activeClient->isPublishingEnabled() ? "true" : "false") + "\n" +
            "rate=" + std::to_string(_activeClient->getRate()) + " samples/s";
         DeviceServerClient::respond(result.c_str());
         return true;
      }
      return false;
   }

   void _appendFilters(JsonDocument& doc) const
   {
      JsonArray filters = doc["filters"].to<JsonArray>();
      for (const TelemetryTopicFilter& filter : _filters)
      {
         JsonObject entry = filters.add<JsonObject>();
         if (!filter.site.empty())
         {
            entry["site"] = filter.site;
         }
         if (!filter.location.empty())
         {
            entry["location"] = filter.location;
         }
         if (!filter.item.empty())
         {
            entry["item"] = filter.item;
         }
         if (!filter.group.empty())
         {
            entry["group"] = filter.group;
         }
         if (!filter.quantity.empty())
         {
            entry["quantity"] = filter.quantity;
         }
         if (!filter.unit.empty())
         {
            entry["unit"] = filter.unit;
         }
         if (!filter.tag.empty())
         {
            entry["tag"] = filter.tag;
         }
      }
   }

   std::string _formatFilter(const TelemetryTopicFilter& filter) const
   {
      std::string result = "filter(";
      auto appendField = [&result](const char* key, const std::string& value)
      {
         if (!value.empty())
         {
            if (result.length() > 7)
            {
               result += ", ";
            }
            result += key;
            result += "=";
            result += value;
         }
      };

      appendField("site", filter.site);
      appendField("location", filter.location);
      appendField("item", filter.item);
      appendField("group", filter.group);
      appendField("quantity", filter.quantity);
      appendField("unit", filter.unit);
      appendField("tag", filter.tag);
      result += ")";
      return result;
   }

   void _sendHandshake()
   {
      JsonDocument doc;
      doc["type"] = "hello";
      doc["role"] = (_role == Role::DEVICE) ? "device" : "client";
      doc["deviceId"] = std::string(WiFi.macAddress().c_str());
      doc["description"] = _description;
      if (!_token.empty())
      {
         doc["token"] = _token;
      }
      if (_role == Role::DEVICE)
      {
         if (!_site.empty())
         {
            doc["site"] = _site;
         }
         if (!_location.empty())
         {
            doc["location"] = _location;
         }
         if (!_group.empty())
         {
            doc["group"] = _group;
         }
      }
      else if (_role == Role::CLIENT)
      {
         if (!_topics.empty() || _filters.empty())
         {
            JsonArray topics = doc["topics"].to<JsonArray>();
            for (const std::string& topic : _topics)
            {
               topics.add(topic);
            }
         }
         if (!_filters.empty())
         {
            _appendFilters(doc);
         }
      }

      _sendJson(doc);
   }

   void _sendSubscribe()
   {
      JsonDocument doc;
      doc["type"] = "subscribe";
      if (!_topics.empty() || _filters.empty())
      {
         JsonArray topics = doc["topics"].to<JsonArray>();
         for (const std::string& topic : _topics)
         {
            topics.add(topic);
         }
      }
      if (!_filters.empty())
      {
         _appendFilters(doc);
      }

      _sendJson(doc);
   }

   TopicDefinition* _findTopic(const char* topic)
   {
      for (TopicDefinition& definition : _topicDefinitions)
      {
         if (definition.topic == topic)
         {
            return &definition;
         }
      }
      return nullptr;
   }

   const TopicDefinition* _findTopic(const char* topic) const
   {
      for (const TopicDefinition& definition : _topicDefinitions)
      {
         if (definition.topic == topic)
         {
            return &definition;
         }
      }
      return nullptr;
   }

   TopicDefinition* _findTopic(TelemetryTopicHandle handle)
   {
      if (!handle.isValid())
      {
         return nullptr;
      }
      for (TopicDefinition& definition : _topicDefinitions)
      {
         if (definition.handleId == handle.id)
         {
            return &definition;
         }
      }
      return nullptr;
   }

   const TopicDefinition* _findTopic(TelemetryTopicHandle handle) const
   {
      if (!handle.isValid())
      {
         return nullptr;
      }
      for (const TopicDefinition& definition : _topicDefinitions)
      {
         if (definition.handleId == handle.id)
         {
            return &definition;
         }
      }
      return nullptr;
   }

   const TelemetryTopicMetadata* _findReceivedMetadata(std::string_view topic) const
   {
      auto it = _receivedTopics.find(topic);
      return it != _receivedTopics.end() ? &it->second : nullptr;
   }

   std::string _resolveTopicName(const TelemetryTopicMetadata& metadata) const
   {
      const std::string& effectiveSite = !metadata.site.empty() ? metadata.site : _site;
      const std::string& effectiveGroup = !metadata.group.empty() ? metadata.group : _group;
      const std::string& effectiveLocation = !metadata.location.empty() ? metadata.location : _location;

      ASSERT(!effectiveGroup.empty());
      ASSERT(!metadata.quantity.empty());

      return buildTelemetryTopic(
         effectiveSite.c_str(),
         effectiveGroup.c_str(),
         effectiveLocation.c_str(),
         metadata.quantity.c_str(),
         metadata.item.c_str());
   }

   TelemetryTopicHandle _createTopic(const char* topic, const TelemetryTopicMetadata& metadata, uint32_t preferredId = 0)
   {
      ASSERT(_role == Role::DEVICE);
      ASSERT(topic != nullptr && topic[0] != '\0');
      ASSERT(metadata.decimals >= -1 && metadata.decimals <= 15);
      ASSERT(metadata.location.find('/') == std::string::npos);
      ASSERT(metadata.item.find('/') == std::string::npos);

      if (preferredId != 0 && preferredId >= _nextTopicId)
      {
         _nextTopicId = preferredId + 1;
      }

      TopicDefinition* definition = _findTopic(topic);
      if (definition == nullptr)
      {
         uint32_t id = preferredId != 0 ? preferredId : _nextTopicId++;
         TopicDefinition created;
         created.topic = topic;
         created.metadata = metadata;
         created.handleId = id;
         _topicDefinitions.push_back(std::move(created));
         return { id };
      }

      if (preferredId != 0)
      {
         definition->handleId = preferredId;
      }

      definition->wanted = true;
      if (definition->state == TopicState::REMOVE_UNSENT || definition->state == TopicState::REMOVE_PENDING || definition->state == TopicState::REMOVE_TIMED_OUT)
      {
         definition->metadata = metadata;
         return { definition->handleId };
      }
      if (definition->metadata == metadata)
      {
         if (definition->state == TopicState::REJECTED)
         {
            definition->state = TopicState::UNSENT;
            definition->lastError.clear();
         }
         return { definition->handleId };
      }

      definition->metadata = metadata;
      definition->lastValue.clear();
      definition->hasFailed = false;
      definition->lastError.clear();
      if (definition->state == TopicState::PENDING || definition->state == TopicState::TIMED_OUT)
      {
         definition->metadataChanged = true;
      }
      else
      {
         definition->state = TopicState::UNSENT;
      }
      return { definition->handleId };
   }

   TelemetryTopicHandle _createTopicWithId(uint32_t handleId, const TelemetryTopicMetadata& metadata)
   {
      std::string topic = _resolveTopicName(metadata);
      return _createTopic(topic.c_str(), metadata, handleId);
   }

   TelemetryTopicHandle _createTopicWithId(uint32_t handleId, const char* topic, const TelemetryTopicMetadata& metadata)
   {
      return _createTopic(topic, metadata, handleId);
   }

   bool _submitDefinition(TopicDefinition* definition, double value)
   {
      ASSERT(definition != nullptr);

      if (!isReady() || !definition->wanted || definition->state != TopicState::APPROVED || std::isnan(value))
      {
         return false;
      }
      if (!std::isfinite(value))
      {
         _reportTopicError(std::string("Nonfinite sample for topic: ") + definition->topic);
         return false;
      }

      const int8_t decimals = definition->metadata.decimals;
      String formatted = decimals >= 0 ? String(value, static_cast<unsigned int>(decimals)) : String();
      const bool unchanged = decimals >= 0 ? definition->lastValue == formatted.c_str() : definition->lastSample == value;
      int64_t now = esp_timer_get_time();
      if (definition->hasSubmitted && unchanged)
      {
         if (_config.republishIntervalS == 0 || (now - definition->micros) < _config.republishIntervalS * 1000000LL)
         {
            return false;
         }
      }

      JsonDocument doc;
      doc["type"] = "sample";
      doc["topic"] = definition->topic;
      doc["value"] = value;
      doc["dt"] = definition->hasSubmitted ? now - definition->micros : 0;

      std::string json;
      serializeJson(doc, json);
      if (!_webSocket.sendTXT(json.c_str()))
      {
         _reportTopicError(std::string("Could not send sample for topic: ") + definition->topic);
         return false;
      }

      definition->micros = now;
      definition->lastValue = formatted.c_str();
      definition->lastSample = value;
      definition->hasSubmitted = true;
      _rate.tick();
      DeviceHealth::telemetryRate = _rate.get(TELEMETRY_RATE_WINDOW_S);
      DeviceHealth::telemetryRateMs = millis();
      _clearErrorIfRecovered();
      return true;
   }

   void _resetTopics()
   {
      for (TopicDefinition& definition : _topicDefinitions)
      {
         bool removing = definition.state == TopicState::REMOVE_UNSENT || definition.state == TopicState::REMOVE_PENDING || definition.state == TopicState::REMOVE_TIMED_OUT;
         definition.state = removing || !definition.wanted ? TopicState::REMOVE_UNSENT : TopicState::UNSENT;
         definition.hasSubmitted = false;
         definition.metadataChanged = false;
         definition.hasFailed = false;
         definition.lastError.clear();
      }
   }

   bool _hasRejectedTopic() const
   {
      for (const TopicDefinition& definition : _topicDefinitions)
      {
         if (definition.wanted && (definition.state == TopicState::REJECTED || definition.hasFailed))
         {
            return true;
         }
      }
      return false;
   }

   void _clearErrorIfRecovered()
   {
      if (!_hasError || _hasRejectedTopic())
      {
         return;
      }

      _hasError = false;
      if (_handler != nullptr)
      {
         _handler->onRecovered();
      }
   }

   void _reportTopicDefinitionError(TopicDefinition* definition, const std::string& message)
   {
      if (definition != nullptr)
      {
         definition->hasFailed = true;
         definition->retryTimer.reset();
         if (definition->lastError == message)
         {
            _hasError = true;
            return;
         }
         definition->lastError = message;
      }

      _reportTopicError(message);
   }

   void _reportTopicError(const std::string& message)
   {
      _hasError = true;
      if (_handler != nullptr)
      {
         _handler->onError(message);
      }
      else
      {
         Logger.log(message, LogSeverity::ERROR, "Telemetry");
      }
   }

protected:
   void _onLoop() override
   {
      WebSocketJsonClient::_onLoop();
      if (!isReady() || _role != Role::DEVICE || !_publishingEnabled)
      {
         return;
      }

      bool removalOutstanding = false;
      for (TopicDefinition& definition : _topicDefinitions)
      {
         if (!definition.wanted && (definition.state == TopicState::PENDING || definition.state == TopicState::TIMED_OUT || definition.state == TopicState::REJECTED))
         {
            removalOutstanding = true;
         }
         if (definition.state == TopicState::REMOVE_PENDING && definition.ackTimer.ready())
         {
            definition.state = TopicState::REMOVE_TIMED_OUT;
            Logger.log("Topic removal acknowledgment timed out; still waiting: " + definition.topic, LogSeverity::WARN, "Telemetry");
         }
         if (definition.state == TopicState::REMOVE_UNSENT)
         {
            JsonDocument doc;
            doc["type"] = "removeTopic";
            doc["topic"] = definition.topic;
            std::string json;
            serializeJson(doc, json);
            definition.state = TopicState::REMOVE_PENDING;
            definition.ackTimer.reset();
            if (!_webSocket.sendTXT(json.c_str()))
            {
               definition.state = TopicState::REMOVE_TIMED_OUT;
               _reportTopicError("Could not send topic removal; will retry after reconnect: " + definition.topic);
               return;
            }
         }
         if (definition.state == TopicState::REMOVE_PENDING || definition.state == TopicState::REMOVE_TIMED_OUT)
         {
            removalOutstanding = true;
         }
      }

      for (TopicDefinition& definition : _topicDefinitions)
      {
         if (definition.state == TopicState::PENDING && definition.ackTimer.ready())
         {
            definition.state = TopicState::TIMED_OUT;
            definition.hasFailed = true;
            Logger.log("Topic creation acknowledgment timed out; still waiting: " + definition.topic, LogSeverity::WARN, "Telemetry");
         }
         if (!removalOutstanding && definition.wanted && definition.state == TopicState::REJECTED && definition.retryTimer.ready())
         {
            definition.state = TopicState::UNSENT;
         }
         if (removalOutstanding || !definition.wanted || definition.state != TopicState::UNSENT)
         {
            continue;
         }

         JsonDocument doc;
         doc["type"] = "createTopic";
         doc["topic"] = definition.topic;
         JsonObject metadata = doc["metadata"].to<JsonObject>();
         if (!definition.metadata.site.empty())
         {
            metadata["site"] = definition.metadata.site;
         }
         if (!definition.metadata.location.empty())
         {
            metadata["location"] = definition.metadata.location;
         }
         if (!definition.metadata.item.empty())
         {
            metadata["item"] = definition.metadata.item;
         }
         if (!definition.metadata.group.empty())
         {
            metadata["group"] = definition.metadata.group;
         }
         if (!definition.metadata.quantity.empty())
         {
            metadata["quantity"] = definition.metadata.quantity;
         }
         if (!definition.metadata.unit.empty())
         {
            metadata["unit"] = definition.metadata.unit;
         }
         if (!definition.metadata.description.empty())
         {
            metadata["description"] = definition.metadata.description;
         }
         if (definition.metadata.decimals >= 0)
         {
            metadata["decimals"] = definition.metadata.decimals;
         }
         if (!definition.metadata.tags.empty())
         {
            JsonArray tags = metadata["tags"].to<JsonArray>();
            for (const std::string& tag : definition.metadata.tags)
            {
               if (!tag.empty())
               {
                  tags.add(tag);
               }
            }
         }

         std::string json;
         serializeJson(doc, json);
         definition.state = TopicState::PENDING;
         definition.metadataChanged = false;
         definition.ackTimer.reset();
         if (!_webSocket.sendTXT(json.c_str()))
         {
            definition.state = TopicState::REJECTED;
            _reportTopicDefinitionError(&definition, "Could not send topic creation: " + definition.topic);
         }
      }
   }

   private:
   void _onConnected() override
   {
      _resetTopics();
      _sendHandshake();
      if (_handler != nullptr)
      {
         _handler->onConnected();
      }
   }

   void _onDisconnected(const std::string& reason, bool wasConnected) override
   {
      _resetTopics();
      _receivedTopics.clear();
      _onTelemetryDisconnected();
      if (wasConnected)
      {
         DeviceHealth::telemetryReconnects++;
      }

      // Report the first failure immediately, then at most once per minute until the handshake succeeds.
      if (!_connectionWarningLogged || _connectionWarningTimer.ready())
      {
         _connectionWarningLogged = true;
         _connectionWarningTimer.reset();
         std::string message = wasConnected
            ? ("Telemetry connection to " + getUrl() + " lost (" + reason + ")")
            : ("Could not connect to telemetry server " + getUrl() + " (" + reason + ")");
         Logger.log(message + "; will keep retrying for up to " + std::to_string((int)TELEMETRY_OUTAGE_RESET_M) + " minutes", LogSeverity::WARN, "Telemetry");
      }
   }

   void _onJsonMessage(JsonDocument& doc) override
   {
      const char* type = doc["type"];
      if (type != nullptr)
      {
         if (strcmp(type, "ack") == 0)
         {
            _ready = true;
            _hasError = false;
            _rate.reset();
            _connectionWarningLogged = false;
            if (_outageActive)
            {
               Logger.log("Telemetry reconnected (" + getUrl() + ")", LogSeverity::INFO, "Telemetry");
            }
            _clearOutage();
            if (_handler != nullptr)
            {
               _handler->onStarted();
            }
            return;
         }
         if (strcmp(type, "topicAck") == 0)
         {
            const char* topic = doc["topic"];
            const char* status = doc["status"];
            TopicDefinition* definition = topic != nullptr ? _findTopic(topic) : nullptr;
            if (definition != nullptr && status != nullptr &&
               (definition->state == TopicState::REMOVE_PENDING || definition->state == TopicState::REMOVE_TIMED_OUT) &&
               (strcmp(status, "removed") == 0 || strcmp(status, "not_found") == 0))
            {
               std::string removedTopic = topic;
               if (definition->wanted)
               {
                  definition->state = TopicState::UNSENT;
                  definition->hasSubmitted = false;
                  definition->lastValue.clear();
               }
               else
               {
                  for (auto it = _topicDefinitions.begin(); it != _topicDefinitions.end(); it++)
                  {
                     if (it->topic == topic)
                     {
                        _topicDefinitions.erase(it);
                        break;
                     }
                  }
               }
               _clearErrorIfRecovered();
               if (_topicRemovalHandler != nullptr)
               {
                  _topicRemovalHandler(removedTopic);
               }
               return;
            }
            if (definition == nullptr ||
               (definition->state != TopicState::PENDING && definition->state != TopicState::TIMED_OUT) || status == nullptr ||
               (strcmp(status, "created") != 0 && strcmp(status, "updated") != 0 && strcmp(status, "unchanged") != 0))
            {
               _reportTopicError("Invalid or unexpected topic acknowledgment");
               return;
            }
            if (definition->state == TopicState::TIMED_OUT)
            {
               Logger.log("Delayed topic creation acknowledgment received: " + definition->topic, LogSeverity::INFO, "Telemetry");
            }
            else if (definition->hasFailed)
            {
               Logger.log("Topic recovered: " + definition->topic, LogSeverity::INFO, "Telemetry");
            }
            definition->state = !definition->wanted ? TopicState::REMOVE_UNSENT :
               definition->metadataChanged ? TopicState::UNSENT : TopicState::APPROVED;
            if (definition->state == TopicState::APPROVED)
            {
               definition->hasFailed = false;
               definition->lastError.clear();
            }
            _clearErrorIfRecovered();
            return;
         }
         if (strcmp(type, "topicError") == 0)
         {
            const char* topic = doc["topic"] | "";
            const char* requestType = doc["requestType"] | "";
            const char* code = doc["code"] | "unknown";
            const char* message = doc["message"] | "unknown topic error";
            std::string errorText = std::string("Topic '") + topic + "' " + requestType + " rejected (" + code + "): " + message;
            TopicDefinition* definition = _findTopic(topic);
            if (definition != nullptr)
            {
               if (strcmp(requestType, "createTopic") == 0)
               {
                  definition->state = !definition->wanted ? TopicState::REMOVE_UNSENT :
                     definition->metadataChanged ? TopicState::UNSENT : TopicState::REJECTED;
               }
               else if (strcmp(requestType, "removeTopic") == 0)
               {
                  definition->state = definition->wanted ? TopicState::UNSENT : TopicState::REJECTED;
               }
               else if (definition->wanted && definition->state == TopicState::APPROVED && strcmp(code, "invalid_sample") != 0)
               {
                  definition->state = TopicState::REJECTED;
               }

               if (definition->state == TopicState::REJECTED)
               {
                  _reportTopicDefinitionError(definition, errorText);
                  return;
               }
            }
            _reportTopicError(errorText);
            return;
         }
         if (strcmp(type, "topic") == 0)
         {
            const char* topic = doc["topic"];
            if (topic == nullptr || !doc["metadata"].is<JsonObject>())
            {
               _reportTopicError("Invalid topic metadata message");
               return;
            }
            TelemetryTopicMetadata metadata;
            metadata.site = doc["metadata"]["site"] | "";
            metadata.location = doc["metadata"]["location"] | "";
            metadata.item = doc["metadata"]["item"] | "";
            metadata.group = doc["metadata"]["group"] | "";
            metadata.quantity = doc["metadata"]["quantity"] | "";
            metadata.unit = doc["metadata"]["unit"] | "";
            metadata.description = doc["metadata"]["description"] | "";
            if (!doc["metadata"]["decimals"].isNull())
            {
               if (!doc["metadata"]["decimals"].is<int>() || doc["metadata"]["decimals"].as<int>() < 0 || doc["metadata"]["decimals"].as<int>() > 15)
               {
                  _reportTopicError("Invalid topic decimal precision");
                  return;
               }
               metadata.decimals = doc["metadata"]["decimals"].as<int8_t>();
            }
            JsonArrayConst tagsArray = doc["metadata"]["tags"].as<JsonArrayConst>();
            if (!tagsArray.isNull())
            {
               for (JsonVariantConst tagVal : tagsArray)
               {
                  const char* tagStr = tagVal.as<const char*>();
                  if (tagStr != nullptr && tagStr[0] != '\0')
                  {
                     metadata.tags.emplace_back(tagStr);
                  }
               }
            }
            _receivedTopics[topic] = metadata;
            _clearErrorIfRecovered();
            if (_topicHandler != nullptr)
            {
               _topicHandler(topic, metadata);
            }
            return;
         }
         if (strcmp(type, "topicRemoved") == 0)
         {
            const char* topic = doc["topic"];
            if (topic != nullptr)
            {
               TelemetryTopicMetadata removedMetadata;
               bool hasMetadata = false;
               auto it = _receivedTopics.find(topic);
               if (it != _receivedTopics.end())
               {
                  removedMetadata = it->second;
                  hasMetadata = true;
                  _receivedTopics.erase(it);
               }
               else if (_metadataTopicRemovalHandler != nullptr)
               {
                  hasMetadata = parseCanonicalTelemetryTopic(topic, &removedMetadata);
               }

               if (_metadataTopicRemovalHandler != nullptr && hasMetadata)
               {
                  _metadataTopicRemovalHandler(removedMetadata);
               }
               if (_topicRemovalHandler != nullptr)
               {
                  _topicRemovalHandler(topic);
               }
            }
            return;
         }
         if (strcmp(type, "error") == 0)
         {
            const char* message = doc["message"] | "unknown error";
            _reportTopicError(std::string("Telemetry: server error: ") + message);
            return;
         }
         if (strcmp(type, "sample") != 0)
         {
            return;
         }
      }

      const char* topic = doc["topic"];
      if (topic == nullptr || !doc["value"].is<double>())
      {
         return;
      }

      double value = doc["value"].as<double>();
      int64_t dtMicros = doc["dt"] | 0;
      _value = (float)value;
      _rate.tick();
      DeviceHealth::telemetryRate = _rate.get(TELEMETRY_RATE_WINDOW_S);
      DeviceHealth::telemetryRateMs = millis();
      _clearErrorIfRecovered();
      if (_sampleHandler != nullptr)
      {
         _sampleHandler(topic, value, dtMicros);
      }
      if (_valueSampleHandler != nullptr)
      {
         _valueSampleHandler(value, dtMicros);
      }
      if (_metadataSampleHandler != nullptr || !_filteredSampleHandlers.empty())
      {
         const TelemetryTopicMetadata* metadata = _findReceivedMetadata(topic);
         TelemetryTopicMetadata fallbackMetadata;
         if (metadata == nullptr && parseCanonicalTelemetryTopic(topic, &fallbackMetadata))
         {
            metadata = &fallbackMetadata;
         }
         if (metadata != nullptr)
         {
            if (_metadataSampleHandler != nullptr)
            {
               _metadataSampleHandler(*metadata, value, dtMicros);
            }
            for (const FilteredSampleBinding& binding : _filteredSampleHandlers)
            {
               if (binding.filter.matches(*metadata))
               {
                  binding.handler(value, dtMicros);
               }
            }
         }
      }
      if (_handler != nullptr)
      {
         _handler->onReceiveSample(value);
      }
   }

   void _onError(const std::string& reason) override
   {
      Logger.log(std::string("Telemetry: invalid message: ") + reason, LogSeverity::ERROR, "Telemetry");
   }

   void _onHandshakeAckTimeout() override
   {
      Logger.log(std::string("Telemetry: no handshake ack from ") + getUrl() + " within " + std::to_string(HANDSHAKE_ACK_TIMEOUT_MS) + "ms; forcing reconnect", LogSeverity::WARN, "Telemetry");
   }

protected:
    void _onOutageExpired(const std::string& reason, bool wasConnected) override
    {
       Logger.log("Telemetry did not reconnect within " + std::to_string((int)TELEMETRY_OUTAGE_RESET_M) + " minutes", LogSeverity::ERROR, "Telemetry");
       if (_handler != nullptr)
       {
          if (wasConnected)
          {
             _handler->onDisconnected(reason);
          }
          else
          {
             _handler->onConnectionFailed(reason);
          }
       }
    }

     ///
    /// <summary>
    /// Called when the WebSocket connection is lost or a connection attempt fails.
   /// Subclasses should reset any per-connection state here.
   /// </summary>
   ///
   virtual void _onTelemetryDisconnected()
   {
   }

   ///
   /// <summary>
   /// Sets the role and topic used in the handshake.
   /// </summary>
   /// <param name="role">DEVICE to publish, CLIENT to subscribe</param>
   /// <param name="topic">Topic name (may be empty for Role::DEVICE until topics are registered)</param>
   ///
   void _setRole(Role role, const std::string& topic)
   {
      ASSERT(role == Role::DEVICE || !topic.empty() || !_filters.empty());

      _role = role;
      _topic = topic;
      _topics.clear();
      if (!topic.empty())
      {
         _topics.push_back(topic);
      }
   }

   ///
   /// <summary>
   /// Configures this client as a subscriber with topic patterns and/or metadata filters.
   /// </summary>
   /// <param name="topics">Optional topic names or wildcard patterns to subscribe to.</param>
   /// <param name="filters">Optional metadata filters to subscribe to.</param>
   ///
   void _setClientSubscription(const std::vector<std::string>& topics, const std::vector<TelemetryTopicFilter>& filters)
   {
      ASSERT(!topics.empty() || !filters.empty());

      _role = Role::CLIENT;
      _topic = !topics.empty() ? topics[0] : "";
      _topics = topics;
      _filters = filters;
   }

public:
   ///
   /// <summary>
   /// Sets the sketch name/version sent (combined into a single description string) in
   /// every handshake. Call once at startup (SketchBase's constructor does this
   /// automatically) before any TelemetryClient connects.
   /// </summary>
   /// <param name="sketchName">Sketch name, as passed to SketchConfig.</param>
   /// <param name="version">Sketch version, as passed to SketchConfig.</param>
   ///
   static void setSketchInfo(const char* sketchName, const char* version)
   {
      _description = std::string(sketchName != nullptr ? sketchName : "") + " " + (version != nullptr ? version : "");
   }

   ///
   /// <summary>
   /// Initializes a new instance of the TelemetryClient class.
   /// </summary>
   /// <param name="config">Telemetry settings; the server endpoints, path and tokens are used by begin().</param>
   /// <param name="status">Status indicator used by the default event handler. If nullptr and no handler is supplied, no handler is used.</param>
   /// <param name="handler">Event handler for connection lifecycle events, or nullptr to use a default handler.</param>
   ///
   explicit TelemetryClient(const TelemetryConfig& config, IStatus* status = nullptr, TelemetryEventHandler* handler = nullptr)
      : _config(config),
        _rate(TELEMETRY_RATE_NUM_SAMPLES)
   {
      _outageTimeoutM = TELEMETRY_OUTAGE_RESET_M;

      if (config.site != nullptr)
      {
         _site = config.site;
      }
      if (config.location != nullptr)
      {
         ASSERT(strchr(config.location, '/') == nullptr);

         _location = config.location;
      }
      if (config.group != nullptr)
      {
         _group = config.group;
      }

      if (handler != nullptr)
      {
         _handler = handler;
      }
      else if (status != nullptr)
      {
         _handler = new TelemetryEventHandler(status);
         _ownsHandler = true;
      }
   }

   virtual ~TelemetryClient()
   {
      if (_activeClient == this)
      {
         _activeClient = nullptr;
      }

      if (_ownsHandler)
      {
         delete _handler;
      }
   }

   ///
   /// <summary>
   /// Replaces the event handler used by this client. Any previously owned default
   /// handler is deleted.
   /// </summary>
   /// <param name="handler">The new event handler; must not be nullptr.</param>
   ///
   void setHandler(TelemetryEventHandler* handler)
   {
      ASSERT(handler != nullptr);

      if (_ownsHandler)
      {
         delete _handler;
      }

      _handler = handler;
      _ownsHandler = false;
   }

   ///
   /// <summary>
   /// Connects using the role and topic already configured (see TelemetryPublisher and
   /// TelemetrySubscriber). Connection completes asynchronously; call loop() regularly.
   /// </summary>
   /// <param name="host">Server host name or IP address</param>
   /// <param name="port">Server port</param>
   /// <param name="useTls">True to connect with TLS (wss://); false for plain ws://</param>
   /// <param name="path">WebSocket path</param>
   ///
   void begin(const char* host, uint16_t port, bool useTls = false, const char* path = "/ws")
   {
      _activeClient = this;
      DeviceServerClient::onConfigCommand(_onTelemetryCommand, TELEMETRY_COMMANDS, std::size(TELEMETRY_COMMANDS));
      WebSocketJsonClient::begin(host, port, useTls, path, HEARTBEAT_PING_MS, HEARTBEAT_TIMEOUT_MS, HEARTBEAT_FAILURES);
   }

   ///
   /// <summary>
   /// Connects using the given server configuration: sets the token matching this
   /// client's role and the fallback endpoint (if any), then connects to the primary
   /// endpoint. Connection completes asynchronously; call loop() regularly.
   /// </summary>
   ///
   void begin()
   {
      ASSERT(_config.primary.host != nullptr);

      setToken(_role == Role::DEVICE ? _config.deviceToken : _config.clientToken);
      if (_config.fallback.port != 0)
      {
         setFallbackEndpoint(_config.fallback.host, _config.fallback.port, _config.fallback.useTls);
      }
      begin(_config.primary.host, _config.primary.port, _config.primary.useTls, _config.path);
   }

   ///
   /// <summary>
   /// Starts this client's connection, printing the standard "Telemetry..." init status
   /// line, and blocks until it resolves (connects or fails). The client itself remains
   /// async afterward. If it hasn't started within the connect timeout, "FAILED" is
   /// reported but the client is left running so it keeps retrying in the background;
   /// the caller decides how to proceed. Requires ArduinoBoard.h to have been included.
   /// </summary>
   /// <param name="arduino">The board wrapper.</param>
   /// <param name="status">Status indicator driven during the connection.</param>
   /// <returns>True if the client started before the timeout; false otherwise.</returns>
   ///
   bool connect(Arduino* arduino, IStatus* status)
   {
      arduino->initClient("Telemetry", [this]() { begin(); }, status);
      if (arduino->waitForClient([this]() { return isStarted(); }, [this]() { loop(); }))
      {
         // "Direct" vs "OK" lets you tell at a glance (via serial/display) whether the
         // connection went straight to the local/LAN server or had to fall back to the
         // public (e.g. Cloudflare) endpoint - see TelemetryClient::isDirectConnection().
         std::string result = isDirectConnection() ? getHost() : "OK";
         Logger.log(result);
         arduino->printInitValue(result.c_str());
         return true;
      }

      status->setStatus(Status::FAILED);
      Logger.log("FAILED", LogSeverity::ERROR);
      arduino->printInitValue("FAILED", Color::RED);
      return false;
   }

   ///
   /// <summary>
   /// Connects as a publisher.
   /// </summary>
   /// <param name="host">Server host name or IP address</param>
   /// <param name="port">Server port</param>
   /// <param name="useTls">True to connect with TLS (wss://); false for plain ws://</param>
   /// <param name="path">WebSocket path</param>
   ///
   void beginPublisher(const char* host, uint16_t port, bool useTls = false, const char* path = "/ws")
   {
      _role = Role::DEVICE;
      begin(host, port, useTls, path);
   }

   ///
   /// <summary>
   /// Connects as a subscriber to the given topics. Connection completes asynchronously;
   /// call loop() regularly.
   /// </summary>
   /// <param name="host">Server host name or IP address</param>
   /// <param name="port">Server port</param>
   /// <param name="topics">Topics to subscribe to. Empty subscribes to all topics.</param>
   /// <param name="useTls">True to connect with TLS (wss://); false for plain ws://</param>
   /// <param name="path">WebSocket path</param>
   ///
   void beginSubscriber(const char* host, uint16_t port, const std::vector<std::string>& topics, bool useTls = false, const char* path = "/ws")
   {
      _role = Role::CLIENT;
      _topics = topics;
      begin(host, port, useTls, path);
   }

   ///
   /// <summary>
   /// Sets the handler invoked for each received sample (subscribers only).
   /// </summary>
   /// <param name="handler">Handler called with the topic, value, and dt in microseconds</param>
   ///
   void onSample(SampleHandler handler)
   {
      _sampleHandler = handler;
   }

   ///
   /// <summary>
   /// Sets the handler invoked for each received sample with its resolved structured
   /// metadata (subscribers only). Falls back to parsing canonical topic segments if a
   /// sample arrives before its server metadata frame.
   /// </summary>
   /// <param name="handler">Handler called with the topic metadata, value, and dt in microseconds.</param>
   ///
   void onSample(MetadataSampleHandler handler)
   {
      _metadataSampleHandler = handler;
   }

   ///
   /// <summary>
   /// Sets the handler invoked for each received sample without requiring topic or metadata
   /// arguments (ideal for single-stream subscribers).
   /// </summary>
   /// <param name="handler">Handler called with the sample value and dt in microseconds.</param>
   ///
   void onSample(ValueSampleHandler handler)
   {
      _valueSampleHandler = handler;
   }

   ///
   /// <summary>
   /// Registers a callback invoked whenever a received sample's structured metadata matches
   /// the given filter (case-insensitive AND across all non-empty filter fields). Multiple
   /// filtered handlers may be registered on the same subscriber.
   /// </summary>
   /// <param name="filter">Metadata filter selecting which samples invoke this handler.</param>
   /// <param name="handler">Handler called with the sample value and dt in microseconds.</param>
   ///
   void onSample(const TelemetryTopicFilter& filter, ValueSampleHandler handler)
   {
      ASSERT(handler != nullptr);

      _filteredSampleHandlers.push_back({ filter, handler });
   }

   ///
   /// <summary>
   /// Removes all per-filter sample handlers registered via onSample(filter, handler).
   /// </summary>
   ///
   void clearFilteredSampleHandlers()
   {
      _filteredSampleHandlers.clear();
   }

   ///
   /// <summary>
   /// Registers a subscriber callback for topic definitions and metadata updates.
   /// </summary>
   /// <param name="handler">Handler receiving the topic and its complete attributes.</param>
   ///
   void onTopic(TopicHandler handler)
   {
      _topicHandler = handler;
   }

   ///
   /// <summary>
   /// Registers a callback for topic removals (publisher removal acknowledgments and
   /// subscriber topicRemoved notifications).
   /// </summary>
   /// <param name="handler">Handler receiving the removed topic name.</param>
   ///
   void onTopicRemoval(TopicRemovalHandler handler)
   {
      _topicRemovalHandler = handler;
   }

   ///
   /// <summary>
   /// Registers a subscriber callback for topic removals delivering the removed topic's
   /// structured metadata instead of a raw topic string.
   /// </summary>
   /// <param name="handler">Handler receiving the removed topic's metadata.</param>
   ///
   void onTopicRemoval(MetadataTopicRemovalHandler handler)
   {
      _metadataTopicRemovalHandler = handler;
   }

   ///
   /// <summary>
   /// Sets the default site sent in the device hello handshake so topics inherit it.
   /// Call before begin()/connect().
   /// </summary>
   /// <param name="site">Physical site name, or nullptr/empty to omit.</param>
   ///
   void setSite(const char* site)
   {
      _site = site != nullptr ? site : "";
   }

   ///
   /// <summary>
   /// Sets the default location sent in the device hello handshake so topics inherit it.
   /// Call before begin()/connect(). Must not contain '/'.
   /// </summary>
   /// <param name="location">Location name within the site, or nullptr/empty to omit.</param>
   ///
   void setLocation(const char* location)
   {
      ASSERT(location == nullptr || strchr(location, '/') == nullptr);

      _location = location != nullptr ? location : "";
   }

   ///
   /// <summary>
   /// Sets the default functional group sent in the device hello handshake so topics inherit it.
   /// Call before begin()/connect().
   /// </summary>
   /// <param name="group">Functional group name (e.g. TelemetryGroups::AIR_QUALITY), or nullptr/empty to omit.</param>
   ///
   void setGroup(const char* group)
   {
      _group = group != nullptr ? group : "";
   }

   ///
   /// <summary>
   /// Changes the subscribed topics on an existing subscriber connection.
   /// </summary>
   /// <param name="topics">New topics. Empty subscribes to all topics (when no filters are set).</param>
   ///
   void setTopics(const std::vector<std::string>& topics)
   {
      _topics = topics;
      if (_role == Role::CLIENT && isConnected())
      {
         _sendSubscribe();
      }
   }

   ///
   /// <summary>
   /// Changes the subscribed metadata filters on a subscriber connection.
   /// </summary>
   /// <param name="filters">Metadata filters to subscribe to (ORed across entries).</param>
   ///
   void setFilters(const std::vector<TelemetryTopicFilter>& filters)
   {
      _filters = filters;
      if (_role == Role::CLIENT && isConnected())
      {
         _sendSubscribe();
      }
   }

   ///
   /// <summary>
   /// Changes both subscribed topic patterns and metadata filters in a single subscribe message.
   /// </summary>
   /// <param name="topics">Topic names or wildcard patterns to subscribe to.</param>
   /// <param name="filters">Metadata filters to subscribe to.</param>
   ///
   void setSubscription(const std::vector<std::string>& topics, const std::vector<TelemetryTopicFilter>& filters)
   {
      _topics = topics;
      _filters = filters;
      if (_role == Role::CLIENT && isConnected())
      {
         _sendSubscribe();
      }
   }

   ///
   /// <summary>
   /// Returns the latest server-supplied metadata for a subscribed topic, or nullptr if no
   /// topic metadata frame has been received for that topic on the current connection.
   /// </summary>
   /// <param name="topic">Topic name to look up.</param>
   /// <returns>Pointer to cached metadata, or nullptr if unknown.</returns>
   ///
   const TelemetryTopicMetadata* getTopicMetadata(const std::string& topic) const
   {
      return _findReceivedMetadata(topic);
   }

   ///
   /// <summary>
   /// Returns the latest server-supplied metadata for a subscribed topic without allocating
   /// a temporary std::string, or nullptr if no metadata frame has been received.
   /// </summary>
   /// <param name="topic">Non-null topic name to look up.</param>
   /// <returns>Pointer to cached metadata, or nullptr if unknown.</returns>
   ///
   const TelemetryTopicMetadata* getTopicMetadata(const char* topic) const
   {
      ASSERT(topic != nullptr);

      return _findReceivedMetadata(topic);
   }

   ///
   /// <summary>
   /// Returns the publisher metadata for a created topic handle, or nullptr if not found.
   /// </summary>
   /// <param name="handle">Topic handle returned by createTopic().</param>
   /// <returns>Pointer to stored metadata, or nullptr if the handle is unknown.</returns>
   ///
   const TelemetryTopicMetadata* getTopicMetadata(TelemetryTopicHandle handle) const
   {
      const TopicDefinition* definition = _findTopic(handle);
      return definition != nullptr ? &definition->metadata : nullptr;
   }

   ///
   /// <summary>
   /// Returns the derived or explicit topic name for a created topic handle, or nullptr if
   /// the handle is unknown.
   /// </summary>
   /// <param name="handle">Topic handle returned by createTopic().</param>
   /// <returns>Pointer to the topic name, or nullptr if unknown.</returns>
   ///
   const std::string* getTopicName(TelemetryTopicHandle handle) const
   {
      const TopicDefinition* definition = _findTopic(handle);
      return definition != nullptr ? &definition->topic : nullptr;
   }

   ///
   /// <summary>
   /// Retains a topic definition and requests approval after the hello handshake.
   /// Repeating an unchanged definition is harmless. Definitions replay after reconnects.
   /// Timed-out requests remain outstanding and may be approved by a late acknowledgment;
   /// metadata updates wait for that response before another creation request is sent.
   /// </summary>
   /// <param name="topic">Nonempty topic name owned by this publisher.</param>
   /// <param name="metadata">Complete attributes; omitted fields clear previous attributes.</param>
   /// <returns>Opaque handle that can be passed to submit(), isTopicReady(), and removeTopic().</returns>
   ///
   TelemetryTopicHandle createTopic(const char* topic, const TelemetryTopicMetadata& metadata)
   {
      return _createTopic(topic, metadata);
   }

   ///
   /// <summary>
   /// Derives the canonical topic string from the device's hello defaults (site, location,
   /// group) plus the supplied metadata, retains the topic definition, and requests approval.
   /// </summary>
   /// <param name="metadata">Complete attributes (quantity is required; site/location/group inherit from hello defaults if empty).</param>
   /// <returns>Opaque handle that can be passed to submit(), isTopicReady(), and removeTopic().</returns>
   ///
   TelemetryTopicHandle createTopic(const TelemetryTopicMetadata& metadata)
   {
      std::string topic = _resolveTopicName(metadata);
      return _createTopic(topic.c_str(), metadata);
   }

   ///
   /// <summary>
   /// Retires a topic and queues its removal from the server. Removal is retried after reconnect.
   /// </summary>
   /// <param name="topic">Nonempty topic name to remove.</param>
   ///
   void removeTopic(const char* topic)
   {
      ASSERT(_role == Role::DEVICE);
      ASSERT(topic != nullptr && topic[0] != '\0');

      TopicDefinition* definition = _findTopic(topic);
      if (definition == nullptr)
      {
         TopicDefinition created;
         created.topic = topic;
         created.handleId = _nextTopicId++;
         _topicDefinitions.push_back(std::move(created));
         definition = &_topicDefinitions.back();
      }
      definition->wanted = false;
      if (definition->state != TopicState::PENDING && definition->state != TopicState::TIMED_OUT &&
         definition->state != TopicState::REMOVE_PENDING && definition->state != TopicState::REMOVE_TIMED_OUT)
      {
         definition->state = TopicState::REMOVE_UNSENT;
      }
   }

   ///
   /// <summary>
   /// Retires a previously created topic handle and queues its removal from the server.
   /// </summary>
   /// <param name="handle">Valid topic handle returned by createTopic().</param>
   ///
   void removeTopic(TelemetryTopicHandle handle)
   {
      ASSERT(_role == Role::DEVICE);
      ASSERT(handle.isValid());

      TopicDefinition* definition = _findTopic(handle);
      if (definition == nullptr)
      {
         return;
      }
      definition->wanted = false;
      if (definition->state != TopicState::PENDING && definition->state != TopicState::TIMED_OUT &&
         definition->state != TopicState::REMOVE_PENDING && definition->state != TopicState::REMOVE_TIMED_OUT)
      {
         definition->state = TopicState::REMOVE_UNSENT;
      }
   }

   ///
   /// <summary>
   /// Reports whether a topic's current definition is approved on this connection.
   /// </summary>
   /// <param name="topic">Nonempty topic name.</param>
   /// <returns>True only after a successful topicAck for the current metadata.</returns>
   ///
   bool isTopicReady(const char* topic)
   {
      ASSERT(topic != nullptr && topic[0] != '\0');

      TopicDefinition* definition = _findTopic(topic);
      return isReady() && definition != nullptr && definition->wanted && definition->state == TopicState::APPROVED;
   }

   ///
   /// <summary>
   /// Reports whether a topic handle's current definition is approved on this connection.
   /// </summary>
   /// <param name="handle">Topic handle returned by createTopic().</param>
   /// <returns>True only after a successful topicAck for the current metadata.</returns>
   ///
   bool isTopicReady(TelemetryTopicHandle handle)
   {
      TopicDefinition* definition = _findTopic(handle);
      return isReady() && definition != nullptr && definition->wanted && definition->state == TopicState::APPROVED;
   }

   ///
   /// <summary>
   /// Reports whether a topic handle is currently unable to publish due to a telemetry
   /// disconnect, rejection, or acknowledgment timeout. Returns false while publishing is
   /// paused, while approved, or during initial pending registration (avoiding transient
   /// error flicker on startup or rename).
   /// </summary>
   /// <param name="handle">Topic handle returned by createTopic().</param>
   /// <returns>True if the topic is disconnected, rejected, or timed out; false otherwise.</returns>
   ///
   bool hasTopicError(TelemetryTopicHandle handle) const
   {
      const TopicDefinition* definition = _findTopic(handle);
      if (!_publishingEnabled || definition == nullptr || !definition->wanted)
      {
         return false;
      }

      if (!isReady())
      {
         return true;
      }

      return definition->state == TopicState::REJECTED ||
             definition->state == TopicState::TIMED_OUT ||
             definition->hasFailed;
   }

   ///
   /// <summary>
   /// Enables or disables sending topic creations and samples to the telemetry server while
   /// keeping the WebSocket connection alive. Re-enabling resets per-topic submission state
   /// so fresh samples publish immediately.
   /// </summary>
   /// <param name="enabled">True to send telemetry; false to suppress all outbound telemetry traffic.</param>
   ///
   virtual void setPublishingEnabled(bool enabled)
   {
      if (_publishingEnabled == enabled)
      {
         return;
      }

      _publishingEnabled = enabled;
      if (_publishingEnabled)
      {
         for (TopicDefinition& definition : _topicDefinitions)
         {
            definition.hasSubmitted = false;
            definition.lastValue.clear();
         }
      }
   }

   ///
   /// <summary>
   /// Reports whether publishing to the telemetry server is currently enabled.
   /// </summary>
   /// <returns>True if publishing is enabled; false if paused/disabled.</returns>
   ///
   bool isPublishingEnabled() const
   {
      return _publishingEnabled;
   }

   ///
   /// <summary>
   /// Removes any queued topic definitions that have not yet been sent to the server.
   /// Useful before re-registering current topics when re-enabling publishing after edits.
   /// </summary>
   ///
   void clearUnsentTopics()
   {
      ASSERT(_role == Role::DEVICE);

      for (auto it = _topicDefinitions.begin(); it != _topicDefinitions.end(); )
      {
         if (it->state == TopicState::UNSENT)
         {
            it = _topicDefinitions.erase(it);
         }
         else
         {
            it++;
         }
      }
   }

   ///
   /// <summary>
   /// Submits an unrounded numeric sample after topic approval. Insignificant changes
   /// are suppressed using metadata precision until republishIntervalS elapses.
   /// </summary>
   /// <param name="topic">Previously created topic name.</param>
   /// <param name="value">Sample value; NAN indicates an unavailable reading.</param>
   /// <returns>True if sent; false if disabled, unavailable, unchanged, disconnected, or unapproved.</returns>
   ///
   bool submit(const char* topic, double value)
   {
      ASSERT(_role == Role::DEVICE);
      ASSERT(topic != nullptr && topic[0] != '\0');

      if (!_publishingEnabled)
      {
         return false;
      }

      return _submitDefinition(_findTopic(topic), value);
   }

   ///
   /// <summary>
   /// Submits an unrounded numeric sample for a previously created topic handle after topic
   /// approval. Insignificant changes are suppressed using metadata precision until
   /// republishIntervalS elapses.
   /// </summary>
   /// <param name="handle">Valid topic handle returned by createTopic().</param>
   /// <param name="value">Sample value; NAN indicates an unavailable reading.</param>
   /// <returns>True if sent; false if disabled, unavailable, unchanged, disconnected, or unapproved.</returns>
   ///
   bool submit(TelemetryTopicHandle handle, double value)
   {
      ASSERT(_role == Role::DEVICE);
      ASSERT(handle.isValid());

      if (!_publishingEnabled)
      {
         return false;
      }

      return _submitDefinition(_findTopic(handle), value);
   }

   ///
   /// <summary>
   /// Gets the role of this client.
   /// </summary>
   /// <returns>DEVICE for publishers; CLIENT for subscribers</returns>
   ///
   Role getRole() const
   {
      return _role;
   }

   ///
   /// <summary>
   /// Selects the primary topic locally. Publishers also declare the selected topic (or clear
   /// it when passed an empty string). Subscribers use setTopics() to change their server-side
   /// subscription.
   /// </summary>
   /// <param name="topic">Primary topic name (may be empty for Role::DEVICE).</param>
   ///
   virtual void setTopic(const std::string& topic)
   {
      ASSERT(_role == Role::DEVICE || !topic.empty());

      _topic = topic;
      _topics.clear();
      if (!topic.empty())
      {
         _topics.push_back(topic);
      }
   }

   ///
   /// <summary>
   /// Gets the topic this client publishes or subscribes to (set by TelemetryPublisher / TelemetrySubscriber).
   /// </summary>
   /// <returns>The topic name, or empty if none was set.</returns>
   ///
   const std::string& getTopic() const
   {
      return _topic;
   }

   ///
   /// <summary>
   /// Gets all topics registered on this client (published topic definitions for devices,
   /// or subscribed topics for viewers/clients).
   /// </summary>
   /// <returns>Vector of topic names, or empty if none are registered.</returns>
   ///
   std::vector<std::string> getTopics() const
   {
      if (_role == Role::DEVICE && !_topicDefinitions.empty())
      {
         std::vector<std::string> topics;
         topics.reserve(_topicDefinitions.size());
         for (const TopicDefinition& definition : _topicDefinitions)
         {
            if (definition.wanted)
            {
               topics.push_back(definition.topic);
            }
         }
         return topics;
      }

      if (!_topics.empty())
      {
         return _topics;
      }

      if (!_topic.empty())
      {
         return { _topic };
      }

      return {};
   }

   ///
   /// <summary>
   /// Gets handles for all active (wanted) publisher topics registered on this client.
   /// </summary>
   /// <returns>Vector of active topic handles.</returns>
   ///
   std::vector<TelemetryTopicHandle> getTopicHandles() const
   {
      std::vector<TelemetryTopicHandle> handles;
      if (_role == Role::DEVICE)
      {
         handles.reserve(_topicDefinitions.size());
         for (const TopicDefinition& definition : _topicDefinitions)
         {
            if (definition.wanted)
            {
               handles.push_back({ definition.handleId });
            }
         }
      }
      return handles;
   }

   ///
   /// <summary>
   /// Formats all registered/subscribed topics and metadata filters as a newline-separated
   /// string for GetTopic.
   /// </summary>
   /// <returns>Newline-separated list of topic names and/or filters, or empty if none are registered.</returns>
   ///
   std::string formatTopics() const
   {
      std::vector<std::string> topics = getTopics();
      std::string result;
      for (const std::string& topic : topics)
      {
         if (!result.empty())
         {
            result += "\n";
         }
         result += topic;
      }
      if (_role == Role::CLIENT)
      {
         for (const TelemetryTopicFilter& filter : _filters)
         {
            if (!result.empty())
            {
               result += "\n";
            }
            result += _formatFilter(filter);
         }
      }
      return result;
   }

   ///
   /// <summary>
   /// Gets the most recently received value (subscribers only).
   /// </summary>
   /// <returns>The latest value, or NAN if none has been received yet.</returns>
   ///
   float getValue() const
   {
      return _value;
   }

   ///
   /// <summary>
   /// Same as isReady().
   /// </summary>
   /// <returns>True if the handshake has been acknowledged; otherwise false.</returns>
   ///
   bool isStarted() const
   {
      return isReady();
   }

   ///
   /// <summary>
   /// Returns the rolling rate of published (or received) samples.
   /// </summary>
   /// <returns>Samples per second</returns>
   ///
   float getRate() const
   {
      return _rate.get(TELEMETRY_RATE_WINDOW_S);
   }
};

///
/// <summary>
/// TelemetryClient specialization that publishes a value to a topic, sending when the
/// value (at the configured decimal places) changes or republishIntervalS elapses.
/// </summary>
///
class TelemetryPublisher : public TelemetryClient
{
private:
   TelemetryTopicMetadata _primaryMetadata;
   uint32_t _minIntervalMicros;
   int64_t _lastPublishMicros = 0;
   bool _hasPublished = false;
   float _pendingValue = NAN;
   bool _pendingNew = false;

   void _onTelemetryDisconnected() override
   {
      _hasPublished = false;
   }

   void _onLoop() override
   {
      TelemetryClient::_onLoop();

      if (!isPublishingEnabled() || getTopic().empty() || !isTopicReady(getTopic().c_str()) || !_pendingNew || isnan(_pendingValue))
      {
         return;
      }

      int64_t now = esp_timer_get_time();
      if (_hasPublished && _minIntervalMicros > 0 && (now - _lastPublishMicros) < _minIntervalMicros)
      {
         return;
      }

      _pendingNew = false;
      if (submit(getTopic().c_str(), _pendingValue))
      {
         _lastPublishMicros = now;
         _hasPublished = true;
      }
   }

   static std::string _resolvePrimaryTopic(const TelemetryConfig& config)
   {
      if (config.topic != nullptr && config.topic[0] != '\0')
      {
         return config.topic;
      }
      if (config.quantity != nullptr && config.quantity[0] != '\0' &&
         config.group != nullptr && config.group[0] != '\0')
      {
         return buildTelemetryTopic(config.site, config.group, config.location, config.quantity, config.item);
      }
      return "";
   }

public:
   ///
   /// <summary>
   /// Initializes a new instance of the TelemetryPublisher class.
   /// </summary>
   /// <param name="topic">The primary telemetry topic to create and submit values to (may be empty if topics are added later).</param>
   /// <param name="config">Connection, metadata, change-suppression precision, and cadence settings.</param>
   /// <param name="status">Status indicator used by the default event handler, if no handler is supplied.</param>
   /// <param name="handler">Event handler for connection lifecycle events, or nullptr to use a default handler.</param>
   ///
   TelemetryPublisher(const std::string& topic, const TelemetryConfig& config, IStatus* status = nullptr, TelemetryEventHandler* handler = nullptr)
      : TelemetryClient(config, status, handler)
   {
      ASSERT(config.unit != nullptr);
      ASSERT(config.description != nullptr);
      ASSERT(config.decimals <= 15);

      _primaryMetadata = {
         .site = config.site != nullptr ? config.site : "",
         .location = config.location != nullptr ? config.location : "",
         .item = config.item != nullptr ? config.item : "",
         .group = config.group != nullptr ? config.group : "",
         .quantity = config.quantity != nullptr ? config.quantity : "",
         .unit = config.unit,
         .description = config.description,
         .decimals = static_cast<int8_t>(config.decimals),
      };
      _minIntervalMicros = config.maxPublishRatePerSec == 0 ? 0 : 1000000UL / config.maxPublishRatePerSec;
      _setRole(Role::DEVICE, topic);
      if (!topic.empty())
      {
         createTopic(topic.c_str(), _primaryMetadata);
      }
   }

   ///
   /// <summary>
   /// Initializes a new instance of the TelemetryPublisher class. Uses config.topic if set,
   /// otherwise derives the canonical topic automatically from config.site, config.group,
   /// config.location, config.item, and config.quantity.
   /// </summary>
   /// <param name="config">Telemetry settings with either topic or structured group/quantity set.</param>
   /// <param name="status">Status indicator used by the default event handler, if no handler is supplied.</param>
   /// <param name="handler">Event handler for connection lifecycle events, or nullptr to use a default handler.</param>
   ///
   explicit TelemetryPublisher(const TelemetryConfig& config, IStatus* status = nullptr, TelemetryEventHandler* handler = nullptr)
      : TelemetryPublisher(_resolvePrimaryTopic(config), config, status, handler)
   {
   }

   ///
   /// <summary>
   /// Returns the opaque handle for the current primary topic, or an invalid handle if no
   /// primary topic is set.
   /// </summary>
   /// <returns>Handle for the primary topic, or invalid handle.</returns>
   ///
   TelemetryTopicHandle getPrimaryTopicHandle() const
   {
      if (getTopic().empty())
      {
         return {};
      }
      for (TelemetryTopicHandle handle : getTopicHandles())
      {
         const std::string* name = getTopicName(handle);
         if (name != nullptr && *name == getTopic())
         {
            return handle;
         }
      }
      return {};
   }

   ///
   /// <summary>
   /// Selects an already-created topic handle as the primary topic (or clears the primary
   /// topic when given an invalid handle).
   /// </summary>
   /// <param name="handle">Topic handle returned by createTopic(), or invalid handle to clear.</param>
   ///
   void setPrimaryTopic(TelemetryTopicHandle handle)
   {
      if (!handle.isValid())
      {
         setTopic("");
         return;
      }

      const std::string* name = getTopicName(handle);
      const TelemetryTopicMetadata* metadata = getTopicMetadata(handle);
      ASSERT(name != nullptr && metadata != nullptr);

      setTopic(*name, *metadata);
   }

   ///
   /// <summary>
   /// Submits an unrounded numeric sample to the primary topic immediately (bypassing the
   /// setValue() rate-cap queue).
   /// </summary>
   /// <param name="value">Sample value; NAN indicates an unavailable reading.</param>
   /// <returns>True if sent; false if disabled, unavailable, unchanged, disconnected, or unapproved.</returns>
   ///
   bool submitPrimary(double value)
   {
      ASSERT(!getTopic().empty());

      return submit(getTopic().c_str(), value);
   }

   ///
   /// <summary>
   /// Selects and creates the primary topic using the configured attributes (or clears the
   /// primary topic when empty). Discards any queued value belonging to the previous primary topic.
   /// </summary>
   /// <param name="topic">Primary topic name, or empty to clear the primary topic.</param>
   ///
   void setTopic(const std::string& topic) override
   {
      if (getTopic() == topic)
      {
         return;
      }
      TelemetryClient::setTopic(topic);
      _pendingNew = false;
      _hasPublished = false;
      if (!topic.empty())
      {
         createTopic(topic.c_str(), _primaryMetadata);
      }
   }

   ///
   /// <summary>
   /// Selects and creates the primary topic using explicit structured metadata (or clears
   /// the primary topic when empty), updating the stored primary metadata so subsequent
   /// primary-topic operations preserve it. Discards any queued value if the topic changed.
   /// </summary>
   /// <param name="topic">Primary topic name, or empty to clear the primary topic.</param>
   /// <param name="metadata">Structured metadata for the primary topic.</param>
   ///
   void setTopic(const std::string& topic, const TelemetryTopicMetadata& metadata)
   {
      bool topicChanged = getTopic() != topic;
      _primaryMetadata = metadata;
      if (topicChanged)
      {
         TelemetryClient::setTopic(topic);
         _pendingNew = false;
         _hasPublished = false;
      }
      if (!topic.empty())
      {
         createTopic(topic.c_str(), _primaryMetadata);
      }
   }

   ///
   /// <summary>
   /// Enables or disables publishing on this publisher, discarding any pending primary
   /// sample so stale values are never sent when re-enabled.
   /// </summary>
   /// <param name="enabled">True to send telemetry; false to suppress all outbound telemetry traffic.</param>
   ///
   void setPublishingEnabled(bool enabled) override
   {
      TelemetryClient::setPublishingEnabled(enabled);
      _pendingNew = false;
      _hasPublished = false;
   }

   ///
   /// <summary>
   /// Queues the latest primary value until its topic is approved and the rate cap allows
   /// submission. Unchanged values are suppressed until republishIntervalS elapses.
   /// </summary>
   /// <param name="value">The value to submit.</param>
   ///
   void setValue(float value)
   {
      if (!isPublishingEnabled() || getTopic().empty())
      {
         return;
      }

      _pendingValue = value;
      _pendingNew = true;
   }
};

///
/// <summary>
/// TelemetryClient specialization that subscribes to a single topic.
/// </summary>
///
class TelemetrySubscriber : public TelemetryClient
{
public:
   ///
   /// <summary>
   /// Initializes a new instance of the TelemetrySubscriber class.
   /// </summary>
   /// <param name="topic">The telemetry topic to subscribe to.</param>
   /// <param name="status">Status indicator used by the default event handler, if no handler is supplied.</param>
   /// <param name="handler">Event handler for connection lifecycle events, or nullptr to use a default handler.</param>
   ///
   TelemetrySubscriber(const std::string& topic, const TelemetryConfig& config, IStatus* status = nullptr, TelemetryEventHandler* handler = nullptr)
      : TelemetryClient(config, status, handler)
   {
      _setRole(Role::CLIENT, topic);
   }

   ///
   /// <summary>
   /// Initializes a new instance of the TelemetrySubscriber class that subscribes to config.topic.
   /// </summary>
   /// <param name="config">Telemetry settings, with topic set.</param>
   /// <param name="status">Status indicator used by the default event handler, if no handler is supplied.</param>
   /// <param name="handler">Event handler for connection lifecycle events, or nullptr to use a default handler.</param>
   ///
   explicit TelemetrySubscriber(const TelemetryConfig& config, IStatus* status = nullptr, TelemetryEventHandler* handler = nullptr)
      : TelemetrySubscriber(config.topic, config, status, handler)
   {
   }

   ///
   /// <summary>
   /// Initializes a new instance of the TelemetrySubscriber class that subscribes using
   /// metadata filters.
   /// </summary>
   /// <param name="filters">Non-empty list of metadata filters (ORed across entries).</param>
   /// <param name="config">Telemetry connection settings.</param>
   /// <param name="status">Status indicator used by the default event handler, if no handler is supplied.</param>
   /// <param name="handler">Event handler for connection lifecycle events, or nullptr to use a default handler.</param>
   ///
   TelemetrySubscriber(
      const std::vector<TelemetryTopicFilter>& filters,
      const TelemetryConfig& config,
      IStatus* status = nullptr,
      TelemetryEventHandler* handler = nullptr)
      : TelemetryClient(config, status, handler)
   {
      _setClientSubscription({}, filters);
   }

   ///
   /// <summary>
   /// Initializes a new instance of the TelemetrySubscriber class that subscribes using
   /// topic patterns and/or metadata filters (ORed across both).
   /// </summary>
   /// <param name="topics">Topic names or wildcard patterns to subscribe to.</param>
   /// <param name="filters">Metadata filters to subscribe to.</param>
   /// <param name="config">Telemetry connection settings.</param>
   /// <param name="status">Status indicator used by the default event handler, if no handler is supplied.</param>
   /// <param name="handler">Event handler for connection lifecycle events, or nullptr to use a default handler.</param>
   ///
   TelemetrySubscriber(
      const std::vector<std::string>& topics,
      const std::vector<TelemetryTopicFilter>& filters,
      const TelemetryConfig& config,
      IStatus* status = nullptr,
      TelemetryEventHandler* handler = nullptr)
      : TelemetryClient(config, status, handler)
   {
      _setClientSubscription(topics, filters);
   }
};
