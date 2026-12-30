//
// HVAC Viewer
//
// Displays three top-level tabs ("Temps", "HVAC", and "Cost"). The "Temps" tab subscribes
// via structured metadata filter to all temperature telemetry topics in the HVAC group
// (TelemetryGroups::HVAC, TelemetryQuantities::TEMPERATURE) and displays them in a live
// table with three value columns: an unlabeled column for standalone readings, and
// "Supply/Out" / "Return/In" columns for detected pairs (e.g. LoadIn/LoadOut,
// SourceIn/SourceOut, Inlet/Outlet, or Return/Supply). Topics are added, paired, updated,
// and removed dynamically as publishers come online or retire topics. The "HVAC" and
// "Cost" tabs are currently blank placeholders.
//
// The layout is computed at runtime from the display's dimensions, so the sketch runs on
// any display size, e.g. the Hosyond ESP32-S3 4" 480x320 display (Viewer board), the
// Waveshare ESP32-P4 800x480 display, or the 240x135 display on the Feather ESP32-S3 TFT.
//

#include <Arduino.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "ArduinoBoard.h"

#ifndef ARDUINO_DISPLAY_SUPPORTED
#error "This sketch requires a board with a display (e.g. Hosyond ESP32-S3 Viewer or Feather ESP32-S3)."
#include "WrongBoard.h"
#endif

#include "LibraryVersion.h"
#include "SerialX.h"
#include "Status.h"
#include "Structs.h"
#include "Table.h"
#include "TelemetryClient.h"
#include "TelemetryTaxonomy.h"
#include "TelemetryUnits.h"
#include "Timer.h"
#include "WiFiSettings.h"
#include "ViewerSketch.h"

const auto VERSION = MakeVersion("1.0");
constexpr auto SKETCH_NAME = "HVAC_Viewer";
constexpr auto PREFERENCES_NAMESPACE = SKETCH_NAME;

constexpr uint8_t TAB_TEXT_SIZE = DEFAULT_TEXT_SIZE;
constexpr uint8_t TABLE_TEXT_SIZE = DEFAULT_TEXT_SIZE;
constexpr int16_t CONTENT_TOP_PADDING = 16;
constexpr uint8_t DEFAULT_DECIMALS = 1;
constexpr uint8_t MAX_DECIMALS = 1;
constexpr uint16_t DISPLAY_UPDATE_MS = 200;

constexpr size_t VALUE_COL = 0;
constexpr size_t OUT_COL = 1;
constexpr size_t IN_COL = 2;

///
/// <summary>
/// Top-level viewer tabs displayed across the top of the screen.
/// </summary>
///
enum class Tab : uint8_t
{
   TEMPS = 0,
   HVAC = 1,
   COST = 2,
};

constexpr size_t NUM_TABS = 3;
constexpr std::array<const char*, NUM_TABS> TAB_LABELS = { "Temps", "HVAC", "Cost" };

///
/// <summary>
/// Tracks metadata and the latest numeric sample received for a single HVAC telemetry topic.
/// </summary>
///
struct TopicEntry
{
   TelemetryTopicMetadata metadata;
   double value = NAN;
   bool hasValue = false;
};

///
/// <summary>
/// Represents a single row in the HVAC table: either a standalone topic shown in the
/// unlabeled first value column, or a detected pair shown in the "Supply/Out" and
/// "Return/In" columns (optionally paired with a matching standalone value topic in the
/// first column).
/// </summary>
///
struct DisplayRow
{
   std::string label;
   bool isPair = false;
   std::string valueTopic;
   std::string inTopic;
   std::string outTopic;
};

///
/// <summary>
/// Defines a matching pair of item suffixes mapped to the "In" and "Out" columns.
/// </summary>
///
struct PairRule
{
   const char* inSuffix;
   const char* outSuffix;
};

constexpr std::array<PairRule, 3> PAIR_RULES = {
   PairRule{ "In", "Out" },
   PairRule{ "Inlet", "Outlet" },
   PairRule{ "Return", "Supply" },
};

SketchConfig SKETCH_CONFIG = {
   .sketchName = SKETCH_NAME,
   .version = VERSION,
   .preferencesNamespace = PREFERENCES_NAMESPACE,
   .enableOTA = true,
};

TelemetryConfig TELEMETRY_CONFIG = {};

ViewerSketch sketch(SKETCH_CONFIG, TELEMETRY_CONFIG);

const TelemetryTopicFilter HVAC_TEMP_FILTER = {
   .group = TelemetryGroups::HVAC,
   .quantity = TelemetryQuantities::TEMPERATURE,
};

std::array<Table::Column, 4> tableColumns = {
   Table::Column("Item"),
   Table::Column("", "       ", Table::Alignment::RIGHT),
   Table::Column("Supply/Out", "       ", Table::Alignment::RIGHT),
   Table::Column("Return/In", "       ", Table::Alignment::RIGHT),
};

Table table(&sketch.arduino, 0, 0, tableColumns);
Timer displayTimer(DISPLAY_UPDATE_MS);

std::map<std::string, TopicEntry> topics;
std::vector<DisplayRow> displayedRows;
bool structureDirty = true;
bool valuesDirty = false;

Tab activeTab = Tab::TEMPS;
std::array<Rect16, NUM_TABS> tabRects = {};
int16_t tabBarHeight = 0;
int16_t contentTopY = 0;
size_t maxLabelChars = 16;
size_t maxVisibleRows = 1;

void onTelemetryTopic(const std::string& topic, const TelemetryTopicMetadata& metadata);
void onTelemetrySample(const std::string& topic, double value, int64_t dtMicros);
void onTelemetryTopicRemoved(const std::string& topic);

///
/// <summary>
/// Handles telemetry WebSocket lifecycle events: registers topic, sample, and
/// topic-removal callbacks once, resets tracked topics on reconnect so server replay
/// rebuilds the table cleanly, and flags a full redraw after nonfatal errors.
/// </summary>
///
class HvacTelemetryHandler : public TelemetryViewerEventHandler
{
private:
   bool _configured = false;

public:
   ///
   /// <summary>
   /// Initializes a new instance of the HvacTelemetryHandler class.
   /// </summary>
   /// <param name="status">Status indicator updated by telemetry lifecycle events.</param>
   ///
   explicit HvacTelemetryHandler(IStatus* status) : TelemetryViewerEventHandler(status, &sketch.arduino) {}

   ///
   /// <summary>
   /// Registers the topic, sample, and topic-removal callbacks once.
   /// </summary>
   /// <param name="client">Active telemetry subscriber client.</param>
   ///
   void configure(TelemetrySubscriber* client)
   {
      ASSERT(client != nullptr);

      if (_configured)
      {
         return;
      }

      _configured = true;
      client->onTopic(onTelemetryTopic);
      client->onSample(TelemetryClient::SampleHandler(onTelemetrySample));
      client->onTopicRemoval(TelemetryClient::TopicRemovalHandler(onTelemetryTopicRemoved));
   }

   void onConnected() override
   {
      TelemetryViewerEventHandler::onConnected();
      configure(sketch.getClient());
      topics.clear();
      structureDirty = true;
      valuesDirty = false;
   }

   void onReconnected() override
   {
      valuesDirty = true;
   }

   void onError(const std::string& message) override
   {
      TelemetryViewerEventHandler::onError(message);
      needsFullRedraw = true;
   }
};

HvacTelemetryHandler telemetryHandler(sketch.getStatus());

///
/// <summary>
/// Converts a canonical UTF-8 temperature unit symbol into an ASCII string that renders
/// cleanly in the display's ASCII-only VLW font.
/// </summary>
/// <param name="unit">Canonical unit string from topic metadata (e.g. "°F", "°C").</param>
/// <returns>ASCII-safe unit text suitable for display rendering.</returns>
///
std::string formatDisplayUnit(const std::string& unit)
{
   if (unit == TelemetryUnits::FAHRENHEIT)
   {
      return "F";
   }
   if (unit == TelemetryUnits::CELSIUS)
   {
      return "C";
   }

   std::string ascii;
   ascii.reserve(unit.size());
   for (unsigned char ch : unit)
   {
      if (ch >= 0x20 && ch <= 0x7E)
      {
         ascii.push_back(static_cast<char>(ch));
      }
   }
   return ascii;
}

///
/// <summary>
/// Formats a topic's latest reading using its metadata decimal precision and ASCII-safe
/// unit, or returns "---" if no sample has arrived yet.
/// </summary>
/// <param name="entry">Tracked topic entry to format.</param>
/// <returns>Formatted value string constrained to the Value column width.</returns>
///
std::string formatTopicValue(const TopicEntry& entry)
{
   if (!entry.hasValue || !std::isfinite(entry.value))
   {
      return "---";
   }

   uint8_t decimals = entry.metadata.decimals >= 0
      ? min(static_cast<uint8_t>(entry.metadata.decimals), MAX_DECIMALS)
      : DEFAULT_DECIMALS;

   double displayValue = entry.value;
   double epsilon = 0.5 / std::pow(10.0, decimals);
   if (std::fabs(displayValue) < epsilon)
   {
      displayValue = 0.0;
   }

   std::ostringstream stream;
   stream.setf(std::ios::fixed);
   stream.precision(decimals);
   stream << displayValue;

   std::string unit = formatDisplayUnit(entry.metadata.unit);
   if (!unit.empty())
   {
      stream << ' ' << unit;
   }

   std::string result = stream.str();
   size_t maxWidth = tableColumns[1].format.length();
   if (result.length() > maxWidth)
   {
      result.resize(maxWidth);
   }
   return result;
}

///
/// <summary>
/// Builds a concise "Location/Item" display name, falling back to whichever segment is
/// present or the fallback string if neither is set.
/// </summary>
/// <param name="location">Topic location segment.</param>
/// <param name="item">Topic item (or paired base item) segment.</param>
/// <param name="fallback">Fallback text used when both location and item are empty.</param>
/// <returns>Concise display name.</returns>
///
std::string formatLocationItem(
   const std::string& location,
   const std::string& item,
   const std::string& fallback)
{
   if (!location.empty() && !item.empty())
   {
      return location + "/" + item;
   }
   if (!location.empty())
   {
      return location;
   }
   if (!item.empty())
   {
      return item;
   }
   return fallback;
}

///
/// <summary>
/// Truncates a row label with ".." when it exceeds the display's available Item column
/// width so the value columns always fit on screen.
/// </summary>
/// <param name="label">Full row label text.</param>
/// <returns>Display label fitting within maxLabelChars.</returns>
///
std::string truncateRowLabel(const std::string& label)
{
   if (label.length() <= maxLabelChars)
   {
      return label;
   }

   if (maxLabelChars <= 2)
   {
      return label.substr(0, maxLabelChars);
   }

   return label.substr(0, maxLabelChars - 2) + "..";
}

///
/// <summary>
/// Checks whether an item name ends with the given pair suffix (exact camelCase match, or
/// case-insensitive at the start of the string or after '_', '-', or ' ') and returns the
/// trimmed base item name.
/// </summary>
/// <param name="item">Topic item name to inspect.</param>
/// <param name="suffix">Pair suffix to match (e.g. "In", "Out", "Return", "Supply").</param>
/// <param name="baseItem">Receives the remaining base item name when matched.</param>
/// <returns>True if item ends with suffix.</returns>
///
bool stripPairSuffix(const std::string& item, const char* suffix, std::string* baseItem)
{
   ASSERT(suffix != nullptr);
   ASSERT(baseItem != nullptr);

   size_t suffixLen = std::strlen(suffix);
   if (item.length() < suffixLen)
   {
      return false;
   }

   size_t pos = item.length() - suffixLen;
   bool matched = item.compare(pos, suffixLen, suffix) == 0;
   if (!matched)
   {
      bool atBoundary = pos == 0 ||
         item[pos - 1] == '_' ||
         item[pos - 1] == '-' ||
         item[pos - 1] == ' ';
      if (!atBoundary)
      {
         return false;
      }

      matched = true;
      for (size_t i = 0; i < suffixLen; i++)
      {
         unsigned char itemCh = static_cast<unsigned char>(item[pos + i]);
         unsigned char suffixCh = static_cast<unsigned char>(suffix[i]);
         if (std::tolower(itemCh) != std::tolower(suffixCh))
         {
            matched = false;
            break;
         }
      }
   }

   if (!matched)
   {
      return false;
   }

   size_t baseLen = pos;
   while (baseLen > 0 &&
      (item[baseLen - 1] == '_' || item[baseLen - 1] == '-' || item[baseLen - 1] == ' '))
   {
      baseLen--;
   }

   *baseItem = item.substr(0, baseLen);
   return true;
}

///
/// <summary>
/// Compares two ASCII strings for case-insensitive equality.
/// </summary>
/// <param name="a">First string.</param>
/// <param name="b">Second string.</param>
/// <returns>True if both strings match ignoring ASCII case.</returns>
///
bool equalsIgnoreCase(const std::string& a, const std::string& b)
{
   if (a.length() != b.length())
   {
      return false;
   }

   for (size_t i = 0; i < a.length(); i++)
   {
      unsigned char aCh = static_cast<unsigned char>(a[i]);
      unsigned char bCh = static_cast<unsigned char>(b[i]);
      if (std::tolower(aCh) != std::tolower(bCh))
      {
         return false;
      }
   }
   return true;
}

///
/// <summary>
/// Returns a copy of str with any trailing ASCII digits removed (e.g. "Tank1" -> "Tank").
/// </summary>
/// <param name="str">Input string.</param>
/// <returns>String without trailing digits.</returns>
///
std::string stripTrailingDigits(const std::string& str)
{
   size_t len = str.length();
   while (len > 0 && std::isdigit(static_cast<unsigned char>(str[len - 1])))
   {
      len--;
   }
   return str.substr(0, len);
}

///
/// <summary>
/// Returns whether haystack ends with needle (case-insensitively) at a word boundary
/// (start of string, after '_', '-', or ' ', or at a camelCase transition — e.g.
/// "RadiantTank" ends with "Tank").
/// </summary>
/// <param name="haystack">String to inspect.</param>
/// <param name="needle">Trailing word to match.</param>
/// <returns>True if haystack ends with needle on a word boundary.</returns>
///
bool endsWithWordIgnoreCase(const std::string& haystack, const std::string& needle)
{
   if (needle.empty() || haystack.length() < needle.length())
   {
      return false;
   }

   size_t pos = haystack.length() - needle.length();
   bool atWordBoundary = pos == 0 ||
      haystack[pos - 1] == '_' ||
      haystack[pos - 1] == '-' ||
      haystack[pos - 1] == ' ';

   if (!atWordBoundary && std::isupper(static_cast<unsigned char>(haystack[pos])) != 0)
   {
      bool prevLower = std::islower(static_cast<unsigned char>(haystack[pos - 1])) != 0;
      bool nextLower = (pos + 1 < haystack.length()) &&
         std::islower(static_cast<unsigned char>(haystack[pos + 1])) != 0;
      atWordBoundary = prevLower || nextLower;
   }

   if (!atWordBoundary)
   {
      return false;
   }

   return equalsIgnoreCase(haystack.substr(pos), needle);
}

///
/// <summary>
/// Searches unclaimed topics for a standalone topic that belongs in the first value column
/// of a paired row:
/// - When pairBaseItem is empty (e.g. RadiantTank1 with bare Supply/Return), matches a
///   same-location topic whose item matches pairLocation or its trailing word ignoring
///   trailing digits (e.g. RadiantTank1/Tank for RadiantTank1).
/// - When pairBaseItem is non-empty, matches an exact Location/Item match or a
///   concatenated-location match (location == pairLocation + pairBaseItem with item
///   matching pairBaseItem, ignoring trailing digits).
/// </summary>
/// <param name="pairLocation">Location segment of the paired row.</param>
/// <param name="pairBaseItem">Base item segment of the paired row.</param>
/// <param name="claimedTopics">Topics already assigned to pairs or rows.</param>
/// <returns>Canonical name of the matching standalone topic, or empty string if none.</returns>
///
std::string findMatchingValueTopic(
   const std::string& pairLocation,
   const std::string& pairBaseItem,
   const std::set<std::string>& claimedTopics)
{
   if (pairBaseItem.empty())
   {
      if (pairLocation.empty())
      {
         return "";
      }

      std::string locWithoutDigits = stripTrailingDigits(pairLocation);
      std::string suffixMatch;

      for (const auto& [topic, entry] : topics)
      {
         if (claimedTopics.count(topic) > 0 || entry.metadata.item.empty())
         {
            continue;
         }

         if (!equalsIgnoreCase(entry.metadata.location, pairLocation))
         {
            continue;
         }

         if (equalsIgnoreCase(entry.metadata.item, pairLocation) ||
            (!locWithoutDigits.empty() && equalsIgnoreCase(entry.metadata.item, locWithoutDigits)))
         {
            return topic;
         }

         std::string itemWithoutDigits = stripTrailingDigits(entry.metadata.item);
         if (suffixMatch.empty() &&
            !locWithoutDigits.empty() &&
            endsWithWordIgnoreCase(locWithoutDigits, itemWithoutDigits))
         {
            suffixMatch = topic;
         }
      }

      return suffixMatch;
   }

   for (const auto& [topic, entry] : topics)
   {
      if (claimedTopics.count(topic) > 0)
      {
         continue;
      }

      if (equalsIgnoreCase(entry.metadata.location, pairLocation) &&
         equalsIgnoreCase(entry.metadata.item, pairBaseItem))
      {
         return topic;
      }
   }

   if (pairLocation.empty())
   {
      return "";
   }

   std::string combinedLocation = pairLocation + pairBaseItem;
   std::string baseWithoutDigits = stripTrailingDigits(pairBaseItem);

   for (const auto& [topic, entry] : topics)
   {
      if (claimedTopics.count(topic) > 0)
      {
         continue;
      }

      if (!equalsIgnoreCase(entry.metadata.location, combinedLocation))
      {
         continue;
      }

      if (equalsIgnoreCase(entry.metadata.item, pairBaseItem) ||
         (!baseWithoutDigits.empty() && equalsIgnoreCase(entry.metadata.item, baseWithoutDigits)))
      {
         return topic;
      }
   }

   return "";
}

///
/// <summary>
/// Groups tracked HVAC temperature topics into sorted display rows, pairing matching
/// In/Out, Inlet/Outlet, and Return/Supply topics within the same location, attaching any
/// matching standalone topic to the pair's first value column, and keeping all other topics
/// as standalone single-value rows.
/// </summary>
/// <returns>Sorted list of display rows ready for table rendering or text reporting.</returns>
///
std::vector<DisplayRow> buildDisplayRows()
{
   struct PairKey
   {
      std::string location;
      std::string baseItem;
      size_t ruleIndex = 0;

      bool operator<(const PairKey& other) const
      {
         if (location != other.location)
         {
            return location < other.location;
         }
         if (baseItem != other.baseItem)
         {
            return baseItem < other.baseItem;
         }
         return ruleIndex < other.ruleIndex;
      }
   };

   struct PendingPair
   {
      std::string inTopic;
      std::string outTopic;
   };

   std::map<PairKey, PendingPair> pendingPairs;
   for (const auto& [topic, entry] : topics)
   {
      if (entry.metadata.item.empty())
      {
         continue;
      }

      for (size_t ruleIndex = 0; ruleIndex < PAIR_RULES.size(); ruleIndex++)
      {
         std::string baseItem;
         if (stripPairSuffix(entry.metadata.item, PAIR_RULES[ruleIndex].inSuffix, &baseItem))
         {
            PendingPair& pending = pendingPairs[PairKey{ entry.metadata.location, baseItem, ruleIndex }];
            if (pending.inTopic.empty())
            {
               pending.inTopic = topic;
            }
            break;
         }

         if (stripPairSuffix(entry.metadata.item, PAIR_RULES[ruleIndex].outSuffix, &baseItem))
         {
            PendingPair& pending = pendingPairs[PairKey{ entry.metadata.location, baseItem, ruleIndex }];
            if (pending.outTopic.empty())
            {
               pending.outTopic = topic;
            }
            break;
         }
      }
   }

   struct CompletedPair
   {
      std::string location;
      std::string baseItem;
      DisplayRow row;
   };

   std::vector<CompletedPair> completedPairs;
   std::set<std::string> claimedTopics;

   for (const auto& [key, pending] : pendingPairs)
   {
      if (pending.inTopic.empty() || pending.outTopic.empty())
      {
         continue;
      }

      DisplayRow row;
      row.label = formatLocationItem(key.location, key.baseItem, pending.inTopic);
      row.isPair = true;
      row.inTopic = pending.inTopic;
      row.outTopic = pending.outTopic;

      claimedTopics.insert(pending.inTopic);
      claimedTopics.insert(pending.outTopic);
      completedPairs.push_back(CompletedPair{ key.location, key.baseItem, std::move(row) });
   }

   std::vector<DisplayRow> rows;
   for (CompletedPair& pair : completedPairs)
   {
      std::string matchedTopic = findMatchingValueTopic(pair.location, pair.baseItem, claimedTopics);
      if (!matchedTopic.empty())
      {
         pair.row.valueTopic = matchedTopic;
         claimedTopics.insert(matchedTopic);
      }
      rows.push_back(std::move(pair.row));
   }

   for (const auto& [topic, entry] : topics)
   {
      if (claimedTopics.count(topic) > 0)
      {
         continue;
      }

      DisplayRow row;
      row.label = formatLocationItem(entry.metadata.location, entry.metadata.item, topic);
      row.isPair = false;
      row.valueTopic = topic;
      rows.push_back(std::move(row));
   }

   std::stable_sort(rows.begin(), rows.end(), [](const DisplayRow& a, const DisplayRow& b)
   {
      return a.label < b.label;
   });

   return rows;
}

///
/// <summary>
/// Records a newly discovered or updated HVAC telemetry topic and marks the table for
/// rebuild or value reformatting.
/// </summary>
/// <param name="topic">Canonical telemetry topic name.</param>
/// <param name="metadata">Server-supplied structured metadata for the topic.</param>
///
void onTelemetryTopic(const std::string& topic, const TelemetryTopicMetadata& metadata)
{
   if (!HVAC_TEMP_FILTER.matches(metadata))
   {
      if (topics.erase(topic) > 0)
      {
         structureDirty = true;
      }
      return;
   }

   auto it = topics.find(topic);
   if (it == topics.end())
   {
      topics[topic] = TopicEntry{ metadata, NAN, false };
      structureDirty = true;
   }
   else
   {
      bool labelChanged = it->second.metadata.location != metadata.location ||
         it->second.metadata.item != metadata.item;
      it->second.metadata = metadata;
      if (labelChanged)
      {
         structureDirty = true;
      }
      else
      {
         valuesDirty = true;
      }
   }
}

///
/// <summary>
/// Records an incoming numeric sample for an HVAC temperature topic, creating a tracked
/// entry on the fly if the sample arrived before its metadata frame.
/// </summary>
/// <param name="topic">Canonical telemetry topic name.</param>
/// <param name="value">Received sample value.</param>
/// <param name="dtMicros">Elapsed microseconds since the publisher's previous sample.</param>
///
void onTelemetrySample(const std::string& topic, double value, int64_t dtMicros)
{
   (void)dtMicros;

   if (!std::isfinite(value))
   {
      return;
   }

   auto it = topics.find(topic);
   if (it == topics.end())
   {
      TelemetryTopicMetadata metadata;
      bool hasMetadata = false;
      const TelemetryTopicMetadata* cached = sketch.getClient()->getTopicMetadata(topic);
      if (cached != nullptr)
      {
         metadata = *cached;
         hasMetadata = true;
      }
      else
      {
         hasMetadata = parseCanonicalTelemetryTopic(topic, &metadata);
      }

      if (hasMetadata && !HVAC_TEMP_FILTER.matches(metadata))
      {
         return;
      }

      topics[topic] = TopicEntry{ metadata, value, true };
      structureDirty = true;
      return;
   }

   it->second.value = value;
   it->second.hasValue = true;
   valuesDirty = true;
}

///
/// <summary>
/// Removes a retired or expired HVAC telemetry topic from the tracked set and marks the
/// table for rebuild.
/// </summary>
/// <param name="topic">Canonical telemetry topic name of the removed topic.</param>
///
void onTelemetryTopicRemoved(const std::string& topic)
{
   if (topics.erase(topic) > 0)
   {
      structureDirty = true;
   }
}

///
/// <summary>
/// Computes the tab bar bounds, content top position, maximum visible row count, and Item
/// column character budget from the display's dimensions. Must be called after the display
/// is initialized.
/// </summary>
///
void initLayout()
{
   int16_t displayWidth = sketch.arduino.width();
   int16_t displayHeight = sketch.arduino.height();
   int16_t tabCharH = sketch.arduino.charH(TAB_TEXT_SIZE);
   int16_t charW = sketch.arduino.charW(TABLE_TEXT_SIZE);
   int16_t charH = sketch.arduino.charH(TABLE_TEXT_SIZE);

   int16_t tabPadY = max(static_cast<int16_t>(4), static_cast<int16_t>(tabCharH / 3));
   tabBarHeight = tabCharH + 2 * tabPadY;
   contentTopY = tabBarHeight + CONTENT_TOP_PADDING;

   int16_t tabWidth = displayWidth / static_cast<int16_t>(NUM_TABS);
   for (size_t i = 0; i < NUM_TABS; i++)
   {
      int16_t x = static_cast<int16_t>(i) * tabWidth;
      int16_t width = (i + 1 == NUM_TABS) ? (displayWidth - x) : tabWidth;
      tabRects[i] = Rect16{
         static_cast<uint16_t>(x),
         0,
         static_cast<uint16_t>(width),
         static_cast<uint16_t>(tabBarHeight),
      };
   }

   table.setPosition(0, contentTopY);

   int16_t columnSpacing = static_cast<int16_t>(charW * 1.5f);
   int16_t valueColsWidth = 0;
   for (size_t i = 1; i < tableColumns.size(); i++)
   {
      size_t colChars = max(tableColumns[i].format.length(), std::strlen(tableColumns[i].title));
      valueColsWidth += static_cast<int16_t>(colChars) * charW + columnSpacing;
   }

   int16_t availableLabelWidth = displayWidth - valueColsWidth;
   maxLabelChars = availableLabelWidth > charW ? static_cast<size_t>(availableLabelWidth / charW) : 5;

   int16_t tableHeaderHeight = charH + 2;
   int16_t availableTableHeight = displayHeight - contentTopY - tableHeaderHeight;
   maxVisibleRows = availableTableHeight > charH ? static_cast<size_t>(availableTableHeight / charH) : 1;
}

///
/// <summary>
/// Clears the tab content region below the tab bar.
/// </summary>
///
void clearContentArea()
{
   int16_t displayWidth = sketch.arduino.width();
   int16_t displayHeight = sketch.arduino.height();
   sketch.arduino.display.fillRect(
      0,
      tabBarHeight,
      displayWidth,
      displayHeight - tabBarHeight,
      static_cast<uint16_t>(Color::BLACK));
}

///
/// <summary>
/// Draws the top tab bar ("Temps", "HVAC", "Cost"), highlighting the currently active tab.
/// </summary>
///
void drawTabBar()
{
   int16_t displayWidth = sketch.arduino.width();
   int16_t tabCharH = sketch.arduino.charH(TAB_TEXT_SIZE);

   sketch.arduino.setTextSize(TAB_TEXT_SIZE);

   for (size_t i = 0; i < NUM_TABS; i++)
   {
      bool isActive = static_cast<Tab>(i) == activeTab;
      const Rect16& rect = tabRects[i];
      Color bgColor = isActive ? Color::ORANGE : Color::BLACK;
      Color fgColor = isActive ? Color::BLACK : Color::GRAY;

      sketch.arduino.display.fillRect(
         rect.left(),
         rect.top(),
         rect.width,
         rect.height,
         static_cast<uint16_t>(bgColor));

      if (i > 0 && !isActive && static_cast<Tab>(i - 1) != activeTab)
      {
         sketch.arduino.display.drawFastVLine(
            rect.left(),
            0,
            rect.height - 1,
            static_cast<uint16_t>(Color::DIMGRAY));
      }

      const char* label = TAB_LABELS[i];
      int16_t textWidth = static_cast<int16_t>(sketch.arduino.display.textWidth(label));
      int16_t textX = static_cast<int16_t>(rect.left()) +
         max(static_cast<int16_t>(0), static_cast<int16_t>((static_cast<int16_t>(rect.width) - textWidth) / 2));
      int16_t textY = (tabBarHeight - tabCharH) / 2;

      sketch.arduino.setCursor(textX, textY);
      sketch.arduino.print(label, fgColor, bgColor);
   }

   sketch.arduino.display.drawFastHLine(
      0,
      tabBarHeight - 1,
      displayWidth,
      static_cast<uint16_t>(Color::DIMGRAY));
}

///
/// <summary>
/// Updates a single table cell from the specified tracked topic's latest value.
/// </summary>
/// <param name="rowIndex">Zero-based table row index.</param>
/// <param name="columnIndex">Zero-based value column index.</param>
/// <param name="topic">Canonical telemetry topic name.</param>
///
void setTopicCell(size_t rowIndex, size_t columnIndex, const std::string& topic)
{
   auto it = topics.find(topic);
   if (it == topics.end())
   {
      return;
   }

   const TopicEntry& entry = it->second;
   Color valueColor = entry.hasValue ? Color::VALUE : Color::GRAY;
   table.setValue(rowIndex, columnIndex, formatTopicValue(entry), valueColor);
}

///
/// <summary>
/// Updates every visible row's formatted value cells in the table without rebuilding its
/// row structure.
/// </summary>
///
void updateTableValues()
{
   for (size_t i = 0; i < displayedRows.size(); i++)
   {
      const DisplayRow& row = displayedRows[i];
      if (!row.valueTopic.empty())
      {
         setTopicCell(i, VALUE_COL, row.valueTopic);
      }
      if (row.isPair)
      {
         setTopicCell(i, IN_COL, row.inTopic);
         setTopicCell(i, OUT_COL, row.outTopic);
      }
   }
}

///
/// <summary>
/// Clears the tab content area and rebuilds the displayed Temps rows from the current set
/// of tracked HVAC topics, or shows a waiting message when none exist yet.
/// </summary>
///
void drawTableStructure()
{
   clearContentArea();

   table.clearRows();
   displayedRows.clear();

   std::vector<DisplayRow> rows = buildDisplayRows();
   if (rows.empty())
   {
      sketch.arduino.setTextSize(TABLE_TEXT_SIZE);
      sketch.arduino.setCursor(0, contentTopY);
      sketch.arduino.println("Waiting for HVAC temperatures...", Color::GRAY);
      structureDirty = false;
      valuesDirty = false;
      return;
   }

   bool hasOverflow = rows.size() > maxVisibleRows;
   size_t rowLimit = (hasOverflow && maxVisibleRows > 1) ? (maxVisibleRows - 1) : maxVisibleRows;

   for (const DisplayRow& row : rows)
   {
      if (displayedRows.size() >= rowLimit)
      {
         break;
      }

      std::string label = truncateRowLabel(row.label);
      table.addRow(label.c_str());
      displayedRows.push_back(row);
   }

   updateTableValues();
   table.draw();

   if (hasOverflow)
   {
      size_t remaining = rows.size() - displayedRows.size();
      sketch.arduino.setTextSize(TABLE_TEXT_SIZE);
      sketch.arduino.setCursor(0, table.getRect().bottom());
      sketch.arduino.println("+" + std::to_string(remaining) + " more", Color::GRAY);
   }

   structureDirty = false;
   valuesDirty = false;
}

///
/// <summary>
/// Draws the content area for whichever tab is currently selected.
/// </summary>
///
void drawActiveTabContent()
{
   if (activeTab == Tab::TEMPS)
   {
      drawTableStructure();
   }
   else
   {
      clearContentArea();
   }
}

///
/// <summary>
/// Switches to the specified tab, updating the tab bar and redrawing the content area.
/// </summary>
/// <param name="tab">Tab to activate.</param>
///
void selectTab(Tab tab)
{
   if (tab == activeTab)
   {
      return;
   }

   activeTab = tab;
   drawTabBar();
   drawActiveTabContent();
}

///
/// <summary>
/// Handles a screen tap by selecting whichever tab contains the tapped coordinates.
/// </summary>
/// <param name="point">Screen coordinates of the tap.</param>
///
void handleTap(Point16 point)
{
   for (size_t i = 0; i < NUM_TABS; i++)
   {
      if (tabRects[i].contains(point))
      {
         selectTab(static_cast<Tab>(i));
         return;
      }
   }
}

///
/// <summary>
/// Clears the display and redraws the tab bar and the active tab's content.
/// </summary>
///
void drawStatic()
{
   telemetryHandler.needsFullRedraw = false;

   sketch.arduino.clearDisplay();
   drawTabBar();
   drawActiveTabContent();
}

///
/// <summary>
/// Formats all tracked HVAC telemetry topics and their latest readings for the
/// DeviceServer "GetReadings" command.
/// </summary>
/// <returns>Multi-line summary of current HVAC topics and values.</returns>
///
std::string formatReadings()
{
   std::vector<DisplayRow> rows = buildDisplayRows();
   if (rows.empty())
   {
      return "No HVAC temperature readings received yet";
   }

   std::ostringstream stream;
   bool first = true;
   for (const DisplayRow& row : rows)
   {
      if (!first)
      {
         stream << '\n';
      }
      first = false;

      if (row.isPair)
      {
         stream << row.label << ": ";
         if (!row.valueTopic.empty())
         {
            auto valIt = topics.find(row.valueTopic);
            stream << (valIt != topics.end() ? formatTopicValue(valIt->second) : "---") << ", ";
         }
         auto outIt = topics.find(row.outTopic);
         auto inIt = topics.find(row.inTopic);
         stream << "Supply/Out "
            << (outIt != topics.end() ? formatTopicValue(outIt->second) : "---")
            << ", Return/In "
            << (inIt != topics.end() ? formatTopicValue(inIt->second) : "---");
      }
      else
      {
         auto valIt = topics.find(row.valueTopic);
         stream << row.label << ": "
            << (valIt != topics.end() ? formatTopicValue(valIt->second) : "---");
      }
   }
   return stream.str();
}

void setup()
{
   SerialX::begin();

   sketch.onReadings(formatReadings, "Reports the latest HVAC temperature readings");
   sketch.begin();

   initLayout();

   TelemetrySubscriber* client = sketch.beginTelemetry(HVAC_TEMP_FILTER, &telemetryHandler);
   telemetryHandler.configure(client);

   sketch.completeInitialization();
   drawStatic();
}

void loop()
{
   sketch.loop();

   if (telemetryHandler.needsFullRedraw)
   {
      drawStatic();
      return;
   }

   Point16 tapPoint;
   if (sketch.arduino.pollTap(&tapPoint))
   {
      handleTap(tapPoint);
   }

#ifdef ARDUINO_BUTTON_A_SUPPORTED
   if (sketch.arduino.buttonA.wasPressed())
   {
      size_t nextIndex = (static_cast<size_t>(activeTab) + 1) % NUM_TABS;
      selectTab(static_cast<Tab>(nextIndex));
   }
#endif

   if (!sketch.getClient()->isStarted())
   {
      return;
   }

   if (!displayTimer.ready() || activeTab != Tab::TEMPS)
   {
      return;
   }

   if (structureDirty)
   {
      drawTableStructure();
   }
   else if (valuesDirty)
   {
      valuesDirty = false;
      updateTableValues();
      table.draw();
   }
}
