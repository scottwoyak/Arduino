#pragma once

#include <array>
#include <cctype>
#include <span>
#include <stdint.h>
#include <string>
#include <string_view>
#include <vector>

#include "TelemetryEndpoint.h"
#include "TelemetryTaxonomy.h"
#include "TelemetryUnits.h"
#include "Util.h"
#include "WiFiSettings.h"

///
/// <summary>
/// Opaque handle identifying a publisher topic created via TelemetryClient or
/// PublisherSketch, allowing sketches to submit samples and remove topics without
/// constructing or storing canonical topic strings.
/// </summary>
///
struct TelemetryTopicHandle
{
   uint32_t id = 0;

   ///
   /// <summary>
   /// Reports whether this handle refers to a created topic.
   /// </summary>
   /// <returns>True if valid (non-zero id); otherwise false.</returns>
   ///
   bool isValid() const
   {
      return id != 0;
   }

   bool operator==(const TelemetryTopicHandle& other) const
   {
      return id == other.id;
   }

   bool operator!=(const TelemetryTopicHandle& other) const
   {
      return id != other.id;
   }
};

///
/// <summary>
/// Owned topic attributes sent during creation, separately from numeric samples.
/// Setting quantity marks the topic as Structured on the server, inheriting any omitted
/// site, location, or group from the device's hello handshake.
/// Use TelemetryGroups, TelemetryQuantities, and TelemetryUnits constants for canonical
/// values; leave dimensionless units empty. Empty strings and a decimals value of -1
/// omit the corresponding attributes.
/// </summary>
///
struct TelemetryTopicMetadata
{
   std::string site;
   std::string location;
   std::string item;
   std::string group;
   std::string quantity;
   std::string unit;
   std::string description;
   int8_t decimals = -1;
   std::vector<std::string> tags;

   ///
   /// <summary>
   /// Tests whether this topic's tags list contains the given tag using a
   /// case-insensitive ASCII comparison.
   /// </summary>
   /// <param name="tag">Tag name to search for.</param>
   /// <returns>True if tags contains a matching entry; otherwise false.</returns>
   ///
   bool hasTag(std::string_view tag) const
   {
      if (tag.empty())
      {
         return false;
      }
      for (const std::string& candidate : tags)
      {
         if (candidate.size() != tag.size())
         {
            continue;
         }
         bool match = true;
         for (size_t i = 0; i < tag.size(); i++)
         {
            if (std::tolower(static_cast<unsigned char>(candidate[i])) !=
               std::tolower(static_cast<unsigned char>(tag[i])))
            {
               match = false;
               break;
            }
         }
         if (match)
         {
            return true;
         }
      }
      return false;
   }

   bool operator==(const TelemetryTopicMetadata& other) const
   {
      return site == other.site &&
         location == other.location &&
         item == other.item &&
         group == other.group &&
         quantity == other.quantity &&
         unit == other.unit &&
         description == other.description &&
         decimals == other.decimals &&
         tags == other.tags;
   }
};

///
/// <summary>
/// Metadata filter used by subscriber clients in hello/subscribe frames and local
/// per-filter sample callbacks. All non-empty fields within a single filter are ANDed
/// (case-insensitive); multiple filters and topic patterns are ORed.
/// </summary>
///
struct TelemetryTopicFilter
{
   std::string site;
   std::string location;
   std::string item;
   std::string group;
   std::string quantity;
   std::string unit;
   std::string tag;

   ///
   /// <summary>
   /// Tests whether the given topic metadata matches every non-empty field in this filter
   /// (case-insensitive ASCII comparison, matching TelemetryServer's filter semantics).
   /// </summary>
   /// <param name="metadata">Topic metadata to test against this filter.</param>
   /// <returns>True if all non-empty filter fields match; otherwise false.</returns>
   ///
   bool matches(const TelemetryTopicMetadata& metadata) const
   {
      auto fieldMatches = [](const std::string& filterValue, const std::string& actualValue) -> bool
      {
         if (filterValue.empty())
         {
            return true;
         }
         if (filterValue.size() != actualValue.size())
         {
            return false;
         }
         for (size_t i = 0; i < filterValue.size(); i++)
         {
            if (std::tolower(static_cast<unsigned char>(filterValue[i])) !=
               std::tolower(static_cast<unsigned char>(actualValue[i])))
            {
               return false;
            }
         }
         return true;
      };

      return fieldMatches(site, metadata.site) &&
         fieldMatches(location, metadata.location) &&
         fieldMatches(item, metadata.item) &&
         fieldMatches(group, metadata.group) &&
         fieldMatches(quantity, metadata.quantity) &&
         fieldMatches(unit, metadata.unit) &&
         (tag.empty() || metadata.hasTag(tag));
   }
};

///
/// <summary>
/// Parses a canonical structured topic string ("Site/Group/Location/Quantity" or
/// "Site/Group/Location/Item/Quantity") into a TelemetryTopicMetadata struct as a
/// fallback when a sample arrives before its server metadata frame.
/// </summary>
/// <param name="topic">Slash-delimited topic string to parse.</param>
/// <param name="out">Destination metadata struct populated on success.</param>
/// <returns>True if the topic matched the 4- or 5-segment canonical format; otherwise false.</returns>
///
inline bool parseCanonicalTelemetryTopic(std::string_view topic, TelemetryTopicMetadata* out)
{
   ASSERT(out != nullptr);

   std::array<std::string_view, 5> segments;
   size_t count = 0;
   size_t start = 0;
   while (start <= topic.size())
   {
      size_t slash = topic.find('/', start);
      std::string_view segment = slash == std::string_view::npos
         ? topic.substr(start)
         : topic.substr(start, slash - start);
      if (segment.empty() || count >= 5)
      {
         return false;
      }
      segments[count++] = segment;
      if (slash == std::string_view::npos)
      {
         break;
      }
      start = slash + 1;
   }

   if (count == 4)
   {
      *out = TelemetryTopicMetadata{
         .site = std::string(segments[0]),
         .location = std::string(segments[2]),
         .group = std::string(segments[1]),
         .quantity = std::string(segments[3]),
      };
      return true;
   }
   if (count == 5)
   {
      *out = TelemetryTopicMetadata{
         .site = std::string(segments[0]),
         .location = std::string(segments[2]),
         .item = std::string(segments[3]),
         .group = std::string(segments[1]),
         .quantity = std::string(segments[4]),
      };
      return true;
   }
   return false;
}

///
/// <summary>
/// Telemetry settings for a sketch: the primary topic (selectable or fixed), its metadata
/// and device handshake defaults, change-suppression precision and publish cadence, and
/// the server to connect to (primary and optional fallback endpoint, WebSocket path and
/// per-role authentication tokens). See TELEMETRY_RASPBERRY_ENDPOINT and similar in
/// WiFiSettings.h for the standard server values.
/// </summary>
///
struct TelemetryConfig
{
   /// <summary>Table of selectable telemetry topics, prompted for independently of influx.prompts. Leave empty for a sketch with a single fixed topic (see topic) instead of a user-selectable table.</summary>
   std::span<const char* const> prompts;

   /// <summary>Fixed telemetry topic used when prompts is empty (no selection prompt). Ignored if prompts is non-empty.</summary>
   const char* topic = nullptr;

   /// <summary>Default physical site sent in the device hello handshake, or empty to omit (populated automatically from the resolved site in PublisherSketch).</summary>
   const char* site = "";

   /// <summary>Default location sent in the device hello handshake, or empty to omit (populated automatically from the resolved location in PublisherSketch; must not contain '/').</summary>
   const char* location = "";

   /// <summary>Primary topic item (circuit, probe, or sub-component; must not contain '/'), or empty to omit.</summary>
   const char* item = "";

   /// <summary>Default functional group sent in the device hello handshake (e.g. TelemetryGroups::AIR_QUALITY), or empty to omit.</summary>
   const char* group = "";

   /// <summary>Primary topic measured quantity (e.g. TelemetryQuantities::PM25), or empty to omit.</summary>
   const char* quantity = "";

   /// <summary>Preferred display precision, also used to suppress insignificant sample changes without rounding transmitted values.</summary>
   uint8_t decimals = 2;

   /// <summary>Primary topic unit, or an empty string to omit it.</summary>
   const char* unit = "";

   /// <summary>Primary topic description, or an empty string to omit it.</summary>
   const char* description = "";

   /// <summary>How often (in milliseconds) the telemetry value source is read and published. 0 means every loop() iteration.</summary>
   uint16_t publishIntervalMs = 0;

   /// <summary>Maximum rate (messages per second) a publisher sends values. Values set faster are held and only the latest is sent when the next slot opens. 0 means no cap.</summary>
   uint16_t maxPublishRatePerSec = 30;

   /// <summary>Maximum time (in seconds) an unchanged value for a topic is suppressed before being republished anyway so the server does not expire idle topics. 0 suppresses unchanged values indefinitely.</summary>
   uint16_t republishIntervalS = 30;

   /// <summary>Server endpoint tried first.</summary>
   TelemetryEndpoint primary = TELEMETRY_RASPBERRY_ENDPOINT;

   /// <summary>Server endpoint alternated with if the primary is not ready. Leave the port 0 for no fallback.</summary>
   TelemetryEndpoint fallback = TELEMETRY_PRODUCTION_ENDPOINT;

   /// <summary>Token sent by clients that publish.</summary>
   const char* deviceToken = TELEMETRY_DEVICE_TOKEN;

   /// <summary>Token sent by clients that subscribe.</summary>
   const char* clientToken = TELEMETRY_CLIENT_TOKEN;

   /// <summary>WebSocket path.</summary>
   const char* path = TELEMETRY_PATH;
};
