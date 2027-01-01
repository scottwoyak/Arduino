//
// HVAC Viewer
//
// Displays four top-level tabs ("Temps", "Zones", "HVAC", and "Cost") filtered to House
// items (excluding Garage and Barn locations). The "Temps" tab subscribes via structured
// metadata filter to temperature telemetry topics in the HVAC group and displays them in
// a live table with three value columns: an unlabeled column for standalone readings, and
// "Supply/Out" / "Return/In" columns for detected pairs (e.g. LoadIn/LoadOut,
// SourceIn/SourceOut, Inlet/Outlet, or Return/Supply). The "Zones" tab subscribes to House
// HVAC State, Mode, and DailyRuntime telemetry and displays thermostats (Mode, clock-style
// daily runtime, and dark red/blue row highlighting when heating or cooling). The "HVAC"
// tab displays House HVAC equipment daily runtimes (heat pumps, air handlers, water
// heaters, and aux heat), highlighting running rows in dark red or dark blue when
// heating/cooling mode is known.
// The "Cost" tab subscribes to House Power and DailyEnergy telemetry for the tracked
// HVAC/water-heating circuits and displays W, $/hr, kWh, and $ with a pinned Total row at
// the bottom. All four tables support vertical drag-to-scroll with a right-edge scrollbar
// and clickable column headers to sort ascending/descending. Topics are added, paired,
// updated, and removed dynamically as publishers come online or retire topics.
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
#include <span>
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

constexpr Color ACTIVE_TAB_BG = Color::ROYALBLUE;
constexpr Color ACTIVE_TAB_FG = Color::WHITE;
constexpr Color INACTIVE_TAB_BG = Color565::fromRGB(16, 32, 72);
constexpr Color INACTIVE_TAB_FG = Color::LIGHTSTEELBLUE;
constexpr Color TAB_DIVIDER_COLOR = Color565::fromRGB(40, 68, 144);

constexpr Color HVAC_STATE_HEATING_COLOR = Color::ORANGE;
constexpr Color HVAC_STATE_COOLING_COLOR = Color::CYAN;
constexpr Color HVAC_STATE_IDLE_COLOR = Color::GRAY;
constexpr Color HVAC_STATE_OFFLINE_COLOR = Color::RED;
constexpr Color HVAC_ROW_HEATING_BG = Color565::fromRGB(96, 12, 12);
constexpr Color HVAC_ROW_COOLING_BG = Color565::fromRGB(12, 28, 96);
constexpr Color SCROLLBAR_TRACK_COLOR = Color565::fromRGB(40, 40, 40);

constexpr int16_t SCROLLBAR_WIDTH_PX = 3;
constexpr int16_t SCROLLBAR_GAP_PX = 3;
constexpr int16_t SCROLLBAR_MIN_THUMB_PX = 16;
constexpr int16_t DRAG_THRESHOLD_PX = 10;

constexpr size_t VALUE_COL = 0;
constexpr size_t OUT_COL = 1;
constexpr size_t IN_COL = 2;

constexpr size_t ZONES_MODE_COL = 0;
constexpr size_t ZONES_RUNTIME_COL = 1;
constexpr size_t HVAC_RUNTIME_COL = 0;
constexpr int8_t HVAC_STATE_OFFLINE = -1;
constexpr int8_t HVAC_STATE_IDLE = 0;
constexpr int8_t HVAC_STATE_HEATING = 1;
constexpr int8_t HVAC_STATE_COOLING = 2;
constexpr int8_t HVAC_MODE_OFFLINE = -1;
constexpr int8_t HVAC_MODE_OFF = 0;
constexpr int8_t HVAC_MODE_HEAT = 1;
constexpr int8_t HVAC_MODE_COOL = 2;
constexpr int8_t HVAC_MODE_AUTO = 3;
constexpr double HVAC_RUNNING_WATTS_THRESHOLD = 50.0;
constexpr double HVAC_TEMP_DELTA_THRESHOLD = 2.0;

constexpr auto HOUSE_LOCATION = "House";
constexpr auto GARAGE_LOCATION = "Garage";
constexpr auto BARN_LOCATION = "Barn";
constexpr double RATE_PER_KWH = 0.24;
constexpr double WATTS_PER_KW = 1000.0;
constexpr size_t NUM_HVAC_POWER_ITEMS = 8;
constexpr std::array<const char*, NUM_HVAC_POWER_ITEMS> HVAC_POWER_ITEMS = {
   "MainFloorAir",
   "AtticAirHandler",
   "AuxHeat",
   "WaterHeater",
   "AuxWaterHeater",
   "RadiantHeatPump1",
   "RadiantHeatPump2",
   "UpstairsHeatPump",
};
constexpr size_t NUM_COST_ITEMS = 9;
constexpr size_t COST_WATTS_COL = 0;
constexpr size_t COST_RATE_COL = 1;
constexpr size_t COST_KWH_COL = 2;
constexpr size_t COST_DOLLARS_COL = 3;

///
/// <summary>
/// Top-level viewer tabs displayed across the top of the screen.
/// </summary>
///
enum class Tab : uint8_t
{
   TEMPS = 0,
   ZONES = 1,
   HVAC = 2,
   COST = 3,
};

constexpr size_t NUM_TABS = 4;
constexpr std::array<const char*, NUM_TABS> TAB_LABELS = { "Temps", "Zones", "HVAC", "Cost" };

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
/// Tracks live power (Watts) and daily energy (kWh) telemetry for one House HVAC circuit
/// displayed on the Cost tab.
/// </summary>
///
struct CostItemState
{
   const char* name = nullptr;
   double watts = NAN;
   bool hasWatts = false;
   double kwh = NAN;
   bool hasKwh = false;
   std::string powerTopic;
   std::string energyTopic;
};

///
/// <summary>
/// Identifies which metric an HVAC status telemetry topic supplies for a row on the HVAC
/// tab.
/// </summary>
///
enum class HvacMetric : uint8_t
{
   NONE = 0,
   STATE,
   MODE,
   DAILY_RUNTIME,
};

///
/// <summary>
/// Tracks live Mode, State (Calling), and DailyRuntime telemetry for one thermostat or
/// HVAC equipment item displayed on the HVAC tab.
/// </summary>
///
struct HvacItemState
{
   std::string label;
   int8_t mode = 0;
   bool hasMode = false;
   std::string modeTopic;
   int8_t state = 0;
   bool hasState = false;
   std::string stateTopic;
   double dailyRuntimeMinutes = NAN;
   bool hasDailyRuntime = false;
   std::string runtimeTopic;
};

///
/// <summary>
/// Associates an HVAC status telemetry topic name with its target row and metric.
/// </summary>
///
struct HvacTopicBinding
{
   std::string itemKey;
   HvacMetric metric = HvacMetric::NONE;
};

///
/// <summary>
/// Tracks the active sort column (0 = Item label column, 1..N = value columns) and sort
/// direction for a viewer tab's table.
/// </summary>
///
struct SortState
{
   int8_t column = 0;
   bool ascending = true;
};

///
/// <summary>
/// Tracks touch-down, vertical drag scrolling, and tap-on-release state for the active
/// tab's content area so vertical drags scroll the table while short taps on column
/// headers change sorting.
/// </summary>
///
struct TouchDragState
{
   bool wasTouching = false;
   bool active = false;
   bool dragging = false;
   bool tapEligible = false;
   Point16 startPoint = {};
   int16_t anchorY = 0;
};

///
/// <summary>
/// Represents a single row in the Temps table: either a standalone topic shown in the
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

   bool operator==(const DisplayRow& other) const
   {
      return label == other.label &&
         isPair == other.isPair &&
         valueTopic == other.valueTopic &&
         inTopic == other.inTopic &&
         outTopic == other.outTopic;
   }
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

const TelemetryTopicFilter HVAC_STATE_FILTER = {
   .location = HOUSE_LOCATION,
   .group = TelemetryGroups::HVAC,
   .quantity = TelemetryQuantities::STATE,
};

const TelemetryTopicFilter HVAC_MODE_FILTER = {
   .location = HOUSE_LOCATION,
   .group = TelemetryGroups::HVAC,
   .quantity = TelemetryQuantities::MODE,
};

const TelemetryTopicFilter HVAC_DAILY_RUNTIME_FILTER = {
   .location = HOUSE_LOCATION,
   .group = TelemetryGroups::HVAC,
   .quantity = TelemetryQuantities::DAILY_RUNTIME,
};

const TelemetryTopicFilter HOUSE_POWER_DAILY_RUNTIME_FILTER = {
   .location = HOUSE_LOCATION,
   .group = TelemetryGroups::POWER,
   .quantity = TelemetryQuantities::DAILY_RUNTIME,
};

const TelemetryTopicFilter HOUSE_POWER_FILTER = {
   .location = HOUSE_LOCATION,
   .group = TelemetryGroups::POWER,
   .quantity = TelemetryQuantities::POWER,
};

const TelemetryTopicFilter HOUSE_ENERGY_FILTER = {
   .location = HOUSE_LOCATION,
   .group = TelemetryGroups::POWER,
   .quantity = TelemetryQuantities::DAILY_ENERGY,
};

std::array<Table::Column, 4> tableColumns = {
   Table::Column("Item"),
   Table::Column("", "       ", Table::Alignment::RIGHT),
   Table::Column("Supply/Out", "       ", Table::Alignment::RIGHT),
   Table::Column("Return/In", "       ", Table::Alignment::RIGHT),
};

std::array<Table::Column, 3> zonesTableColumns = {
   Table::Column("Item"),
   Table::Column("Mode", "       ", Table::Alignment::RIGHT),
   Table::Column("Runtime", "       ", Table::Alignment::RIGHT),
};

std::array<Table::Column, 2> hvacTableColumns = {
   Table::Column("Item"),
   Table::Column("Runtime", "       ", Table::Alignment::RIGHT),
};

std::array<Table::Column, 5> costTableColumns = {
   Table::Column("Item"),
   Table::Column("W", "#####", Table::Alignment::RIGHT),
   Table::Column("$/hr", "$##.##", Table::Alignment::RIGHT),
   Table::Column("kWh", "###.#", Table::Alignment::RIGHT),
   Table::Column("$", "$###.##", Table::Alignment::RIGHT),
};

const std::array<Format, 4> COST_TOTAL_FORMATS = {
   Format("##### W", Format::Alignment::RIGHT),
   Format("$##.##/hr", Format::Alignment::RIGHT),
   Format("###.# kWh", Format::Alignment::RIGHT),
   Format("$###.##", Format::Alignment::RIGHT),
};

Table table(&sketch.arduino, 0, 0, tableColumns);
Table zonesTable(&sketch.arduino, 0, 0, zonesTableColumns);
Table hvacTable(&sketch.arduino, 0, 0, hvacTableColumns);
Table costTable(&sketch.arduino, 0, 0, costTableColumns);
Timer displayTimer(DISPLAY_UPDATE_MS);

std::map<std::string, TopicEntry> topics;
std::vector<DisplayRow> displayedRows;
bool structureDirty = true;
bool valuesDirty = false;

std::map<std::string, HvacItemState> hvacItems;
std::map<std::string, HvacTopicBinding> hvacTopicBindings;
std::vector<std::string> displayedZonesKeys;
bool zonesStructureDirty = true;
bool zonesValuesDirty = false;
std::vector<std::string> displayedHvacKeys;
bool hvacStructureDirty = true;
bool hvacValuesDirty = false;

std::array<CostItemState, NUM_COST_ITEMS> costItems = {
   CostItemState{ "MainFloorAir" },
   CostItemState{ "AuxHeat" },
   CostItemState{ "WaterHeater" },
   CostItemState{ "AuxWaterHeater" },
   CostItemState{ "RadiantControls" },
   CostItemState{ "RadiantHeatPump1" },
   CostItemState{ "RadiantHeatPump2" },
   CostItemState{ "AtticAirHandler" },
   CostItemState{ "UpstairsHeatPump" },
};
std::vector<size_t> displayedCostOrder;
bool costStructureDirty = true;
bool costValuesDirty = false;

SortState tempsSort = { 0, true };
SortState zonesSort = { 0, true };
SortState hvacSort = { 0, true };
SortState costSort = { 3, false };

size_t tempsScrollOffset = 0;
size_t zonesScrollOffset = 0;
size_t hvacScrollOffset = 0;
size_t costScrollOffset = 0;
size_t tempsTotalRows = 0;
size_t zonesTotalRows = 0;
size_t hvacTotalRows = 0;
size_t costTotalItems = NUM_COST_ITEMS;

Tab activeTab = Tab::TEMPS;
std::array<Rect16, NUM_TABS> tabRects = {};
int16_t tabBarHeight = 0;
int16_t contentTopY = 0;
int16_t scrollbarX = 0;
int16_t scrollbarTopY = 0;
int16_t scrollbarHeight = 0;
int16_t tableRowHeight = 1;
size_t maxLabelChars = 16;
size_t zonesMaxLabelChars = 16;
size_t hvacMaxLabelChars = 16;
size_t costMaxLabelChars = 16;
size_t maxVisibleRows = 1;
TouchDragState touchDrag = {};

void resetHvacItems();
void resetCostItems();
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
      tempsScrollOffset = 0;
      structureDirty = true;
      valuesDirty = false;
      resetHvacItems();
      resetCostItems();
   }

   void onReconnected() override
   {
      valuesDirty = true;
      zonesValuesDirty = true;
      hvacValuesDirty = true;
      costValuesDirty = true;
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
/// Truncates a row label with ".." when it exceeds the available Item column width so the
/// value columns always fit on screen.
/// </summary>
/// <param name="label">Full row label text.</param>
/// <param name="maxChars">Maximum character width allowed for the Item column.</param>
/// <returns>Display label fitting within maxChars.</returns>
///
std::string truncateRowLabel(const std::string& label, size_t maxChars)
{
   if (label.length() <= maxChars)
   {
      return label;
   }

   if (maxChars <= 2)
   {
      return label.substr(0, maxChars);
   }

   return label.substr(0, maxChars - 2) + "..";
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
      auto getTopicValue = [](const std::string& topic, double* outVal) -> bool
      {
         if (topic.empty())
         {
            return false;
         }
         auto it = topics.find(topic);
         if (it == topics.end() || !it->second.hasValue || !std::isfinite(it->second.value))
         {
            return false;
         }
         *outVal = it->second.value;
         return true;
      };

      if (tempsSort.column != 0)
      {
         double aVal = 0.0;
         double bVal = 0.0;
         bool aValid = false;
         bool bValid = false;
         if (tempsSort.column == 1)
         {
            aValid = getTopicValue(a.valueTopic, &aVal);
            bValid = getTopicValue(b.valueTopic, &bVal);
         }
         else if (tempsSort.column == 2)
         {
            aValid = a.isPair && getTopicValue(a.outTopic, &aVal);
            bValid = b.isPair && getTopicValue(b.outTopic, &bVal);
         }
         else if (tempsSort.column == 3)
         {
            aValid = a.isPair && getTopicValue(a.inTopic, &aVal);
            bValid = b.isPair && getTopicValue(b.inTopic, &bVal);
         }

         if (aValid != bValid)
         {
            return aValid;
         }
         if (aValid && aVal != bVal)
         {
            return tempsSort.ascending ? (aVal < bVal) : (aVal > bVal);
         }
         return a.label < b.label;
      }

      return tempsSort.ascending ? (a.label < b.label) : (a.label > b.label);
   });

   return rows;
}

///
/// <summary>
/// Returns true if a telemetry topic's location belongs to the House (excluding Garage
/// and Barn locations).
/// </summary>
/// <param name="location">Telemetry metadata location segment.</param>
/// <returns>True when the location should be displayed; false for Garage or Barn.</returns>
///
bool isHouseLocation(const std::string& location)
{
   return !equalsIgnoreCase(location, GARAGE_LOCATION) &&
      !equalsIgnoreCase(location, BARN_LOCATION);
}

///
/// <summary>
/// Reports whether haystack contains needle ignoring ASCII case.
/// </summary>
/// <param name="haystack">String to search.</param>
/// <param name="needle">Substring to look for.</param>
/// <returns>True if needle occurs within haystack ignoring case.</returns>
///
bool containsIgnoreCase(const std::string& haystack, const char* needle)
{
   ASSERT(needle != nullptr);

   size_t needleLen = std::strlen(needle);
   if (needleLen == 0)
   {
      return true;
   }
   if (haystack.length() < needleLen)
   {
      return false;
   }

   for (size_t i = 0; i <= haystack.length() - needleLen; i++)
   {
      bool match = true;
      for (size_t j = 0; j < needleLen; j++)
      {
         unsigned char a = static_cast<unsigned char>(haystack[i + j]);
         unsigned char b = static_cast<unsigned char>(needle[j]);
         if (std::tolower(a) != std::tolower(b))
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

///
/// <summary>
/// Returns the canonical HVAC Power item name if itemName matches one of the tracked heat
/// pump or air handler items (case-insensitive), or nullptr otherwise.
/// </summary>
/// <param name="itemName">Candidate item slug to check.</param>
/// <returns>Canonical item name from HVAC_POWER_ITEMS, or nullptr if not tracked.</returns>
///
const char* findTrackedHvacPowerItem(const std::string& itemName)
{
   for (const char* tracked : HVAC_POWER_ITEMS)
   {
      if (equalsIgnoreCase(itemName, tracked))
      {
         return tracked;
      }
   }
   return nullptr;
}

///
/// <summary>
/// Reports whether an item name belongs to HVAC equipment (heat pumps, air handlers,
/// water heaters, or aux heat) displayed on the HVAC tab rather than a thermostat on the
/// Zones tab.
/// </summary>
/// <param name="itemName">Item label or slug.</param>
/// <returns>True for HVAC equipment; otherwise false.</returns>
///
bool isHvacEquipmentName(const std::string& itemName)
{
   return findTrackedHvacPowerItem(itemName) != nullptr ||
      containsIgnoreCase(itemName, "HeatPump") ||
      containsIgnoreCase(itemName, "AirHandler") ||
      containsIgnoreCase(itemName, "WaterHeater") ||
      containsIgnoreCase(itemName, "AuxHeat");
}

///
/// <summary>
/// Reports whether an item represents a thermostat displayed on the Zones tab rather than
/// HVAC equipment displayed on the HVAC tab. Thermostats publish a Mode topic and do not
/// match equipment names.
/// </summary>
/// <param name="item">Tracked HVAC item state.</param>
/// <returns>True for thermostat rows on the Zones tab; false for equipment on the HVAC tab.</returns>
///
bool isThermostatItem(const HvacItemState& item)
{
   if (isHvacEquipmentName(item.label))
   {
      return false;
   }
   return !item.modeTopic.empty();
}

///
/// <summary>
/// Compares two ASCII strings lexicographically without regard to case.
/// </summary>
/// <param name="a">First string.</param>
/// <param name="b">Second string.</param>
/// <returns>Negative if a &lt; b, 0 if equal, or positive if a &gt; b.</returns>
///
int compareStringsIgnoreCase(const std::string& a, const std::string& b)
{
   size_t minLen = min(a.length(), b.length());
   for (size_t i = 0; i < minLen; i++)
   {
      unsigned char ca = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(a[i])));
      unsigned char cb = static_cast<unsigned char>(std::tolower(static_cast<unsigned char>(b[i])));
      if (ca != cb)
      {
         return ca < cb ? -1 : 1;
      }
   }
   if (a.length() == b.length())
   {
      return 0;
   }
   return a.length() < b.length() ? -1 : 1;
}

///
/// <summary>
/// Clears all tracked Zones and HVAC tab items and topic bindings, flagging both tables
/// for rebuild after a telemetry reconnect.
/// </summary>
///
void resetHvacItems()
{
   hvacItems.clear();
   hvacTopicBindings.clear();
   zonesScrollOffset = 0;
   zonesStructureDirty = true;
   zonesValuesDirty = false;
   hvacScrollOffset = 0;
   hvacStructureDirty = true;
   hvacValuesDirty = false;
}

///
/// <summary>
/// Strips a trailing case-insensitive suffix from text when doing so leaves a non-empty
/// prefix.
/// </summary>
/// <param name="text">Input string to inspect.</param>
/// <param name="suffix">Suffix to remove if matched.</param>
/// <returns>Text without the trailing suffix, or the original text if not matched.</returns>
///
std::string stripSuffixIgnoreCase(const std::string& text, const char* suffix)
{
   ASSERT(suffix != nullptr);

   size_t suffixLen = std::strlen(suffix);
   if (suffixLen == 0 || text.length() <= suffixLen)
   {
      return text;
   }

   size_t pos = text.length() - suffixLen;
   if (equalsIgnoreCase(text.substr(pos), suffix))
   {
      return text.substr(0, pos);
   }

   return text;
}

///
/// <summary>
/// Extracts the display slug from a House HVAC or Power runtime topic (e.g. "MainFloor"
/// from "{Site}/HVAC/House/MainFloorCalling", "...Mode", or "...DailyRuntime", or
/// "MainFloorAir" from "{Site}/Power/House/MainFloorAir/DailyRuntime").
/// </summary>
/// <param name="topic">Canonical telemetry topic name.</param>
/// <param name="metadata">Structured metadata for the topic.</param>
/// <param name="metric">HVAC metric supplied by the topic.</param>
/// <returns>Item display slug for grouping Mode, State, and DailyRuntime on one row.</returns>
///
std::string extractHvacItemSlug(
   const std::string& topic,
   const TelemetryTopicMetadata& metadata,
   HvacMetric metric)
{
   std::string candidate = metadata.item;
   if (candidate.empty())
   {
      size_t slash = topic.rfind('/');
      candidate = (slash == std::string::npos) ? topic : topic.substr(slash + 1);
      if (slash != std::string::npos &&
         (equalsIgnoreCase(candidate, TelemetryQuantities::DAILY_RUNTIME) ||
            equalsIgnoreCase(candidate, TelemetryQuantities::STATE) ||
            equalsIgnoreCase(candidate, TelemetryQuantities::MODE)))
      {
         size_t prevSlash = topic.rfind('/', slash - 1);
         candidate = (prevSlash == std::string::npos)
            ? topic.substr(0, slash)
            : topic.substr(prevSlash + 1, slash - prevSlash - 1);
      }
   }

   switch (metric)
   {
      case HvacMetric::STATE:
      {
         std::string stripped = stripSuffixIgnoreCase(candidate, "Calling");
         if (stripped == candidate)
         {
            stripped = stripSuffixIgnoreCase(candidate, "Running");
         }
         if (stripped == candidate)
         {
            stripped = stripSuffixIgnoreCase(candidate, "State");
         }
         return stripped;
      }
      case HvacMetric::MODE:
         return stripSuffixIgnoreCase(candidate, "Mode");
      case HvacMetric::DAILY_RUNTIME:
         return stripSuffixIgnoreCase(candidate, "DailyRuntime");
      default:
         return candidate;
   }
}

///
/// <summary>
/// Classifies a telemetry topic into a Zones/HVAC row binding when it matches House HVAC
/// State, Mode, or DailyRuntime, or a tracked air handler's House Power DailyRuntime.
/// </summary>
/// <param name="topic">Canonical telemetry topic name.</param>
/// <param name="metadata">Structured metadata for the topic.</param>
/// <param name="outBinding">Receives the resolved binding on match.</param>
/// <returns>True if the topic belongs on the Zones or HVAC tab; otherwise false.</returns>
///
bool classifyHvacTopic(
   const std::string& topic,
   const TelemetryTopicMetadata& metadata,
   HvacTopicBinding* outBinding)
{
   ASSERT(outBinding != nullptr);

   HvacMetric metric = HvacMetric::NONE;
   bool fromPowerDailyRuntime = false;
   if (HVAC_STATE_FILTER.matches(metadata))
   {
      metric = HvacMetric::STATE;
   }
   else if (HVAC_MODE_FILTER.matches(metadata))
   {
      metric = HvacMetric::MODE;
   }
   else if (HVAC_DAILY_RUNTIME_FILTER.matches(metadata))
   {
      metric = HvacMetric::DAILY_RUNTIME;
   }
   else if (HOUSE_POWER_DAILY_RUNTIME_FILTER.matches(metadata))
   {
      metric = HvacMetric::DAILY_RUNTIME;
      fromPowerDailyRuntime = true;
   }
   else
   {
      return false;
   }

   std::string itemKey = extractHvacItemSlug(topic, metadata, metric);
   if (itemKey.empty())
   {
      return false;
   }

   if (fromPowerDailyRuntime)
   {
      const char* canonical = findTrackedHvacPowerItem(itemKey);
      if (canonical != nullptr)
      {
         itemKey = canonical;
      }
      else if (!isHvacEquipmentName(itemKey))
      {
         return false;
      }
   }

   *outBinding = HvacTopicBinding{ itemKey, metric };
   return true;
}

///
/// <summary>
/// Removes a telemetry topic from the Zones/HVAC item state, erasing its row if no metrics
/// remain bound to that item or flagging rebuilds if it changed between Zones and HVAC.
/// </summary>
/// <param name="topic">Canonical telemetry topic name to remove.</param>
///
void removeHvacTopic(const std::string& topic)
{
   auto bindIt = hvacTopicBindings.find(topic);
   if (bindIt == hvacTopicBindings.end())
   {
      return;
   }

   HvacTopicBinding binding = bindIt->second;
   hvacTopicBindings.erase(bindIt);

   auto itemIt = hvacItems.find(binding.itemKey);
   if (itemIt == hvacItems.end())
   {
      return;
   }

   HvacItemState& item = itemIt->second;
   bool wasThermostat = isThermostatItem(item);

   if (binding.metric == HvacMetric::MODE && item.modeTopic == topic)
   {
      item.modeTopic.clear();
      item.hasMode = false;
      item.mode = 0;
   }
   else if (binding.metric == HvacMetric::STATE && item.stateTopic == topic)
   {
      item.stateTopic.clear();
      item.hasState = false;
      item.state = 0;
   }
   else if (binding.metric == HvacMetric::DAILY_RUNTIME && item.runtimeTopic == topic)
   {
      item.runtimeTopic.clear();
      item.hasDailyRuntime = false;
      item.dailyRuntimeMinutes = NAN;
   }

   if (item.modeTopic.empty() && item.stateTopic.empty() && item.runtimeTopic.empty())
   {
      hvacItems.erase(itemIt);
      if (wasThermostat)
      {
         zonesStructureDirty = true;
         hvacValuesDirty = true;
      }
      else
      {
         hvacStructureDirty = true;
      }
   }
   else if (wasThermostat != isThermostatItem(item))
   {
      zonesStructureDirty = true;
      hvacStructureDirty = true;
   }
   else if (wasThermostat)
   {
      zonesValuesDirty = true;
      if (binding.metric == HvacMetric::STATE)
      {
         hvacValuesDirty = true;
      }
   }
   else
   {
      hvacValuesDirty = true;
   }
}

///
/// <summary>
/// Registers or updates a Zones or HVAC status/runtime topic's row binding from its
/// structured metadata.
/// </summary>
/// <param name="topic">Canonical telemetry topic name.</param>
/// <param name="metadata">Structured metadata for the topic.</param>
/// <returns>True if the topic matched a Zones or HVAC filter; otherwise false.</returns>
///
bool registerHvacTopic(const std::string& topic, const TelemetryTopicMetadata& metadata)
{
   HvacTopicBinding newBinding;
   if (!classifyHvacTopic(topic, metadata, &newBinding))
   {
      removeHvacTopic(topic);
      return false;
   }

   auto existing = hvacTopicBindings.find(topic);
   if (existing != hvacTopicBindings.end())
   {
      if (existing->second.itemKey == newBinding.itemKey &&
         existing->second.metric == newBinding.metric)
      {
         return true;
      }
      removeHvacTopic(topic);
   }

   auto [itemIt, inserted] = hvacItems.try_emplace(newBinding.itemKey);
   if (inserted)
   {
      itemIt->second.label = newBinding.itemKey;
   }

   HvacItemState& item = itemIt->second;
   bool wasThermostat = isThermostatItem(item);

   if (newBinding.metric == HvacMetric::MODE)
   {
      item.modeTopic = topic;
   }
   else if (newBinding.metric == HvacMetric::STATE)
   {
      item.stateTopic = topic;
   }
   else if (newBinding.metric == HvacMetric::DAILY_RUNTIME)
   {
      item.runtimeTopic = topic;
   }

   bool nowThermostat = isThermostatItem(item);
   if (inserted)
   {
      if (nowThermostat)
      {
         zonesStructureDirty = true;
      }
      else
      {
         hvacStructureDirty = true;
      }
   }
   else if (wasThermostat != nowThermostat)
   {
      zonesStructureDirty = true;
      hvacStructureDirty = true;
   }

   hvacTopicBindings[topic] = newBinding;
   if (nowThermostat)
   {
      zonesValuesDirty = true;
   }
   else
   {
      hvacValuesDirty = true;
   }
   return true;
}

///
/// <summary>
/// Applies an incoming numeric sample to an already-bound Zones or HVAC topic.
/// </summary>
/// <param name="topic">Canonical telemetry topic name.</param>
/// <param name="value">Received finite numeric sample value.</param>
/// <returns>True if the topic was bound to a Zones or HVAC row; otherwise false.</returns>
///
bool applyHvacSample(const std::string& topic, double value)
{
   auto bindIt = hvacTopicBindings.find(topic);
   if (bindIt == hvacTopicBindings.end())
   {
      return false;
   }

   const HvacTopicBinding& binding = bindIt->second;
   auto itemIt = hvacItems.find(binding.itemKey);
   if (itemIt == hvacItems.end())
   {
      return false;
   }

   HvacItemState& item = itemIt->second;
   if (binding.metric == HvacMetric::MODE)
   {
      item.mode = static_cast<int8_t>(std::lround(value));
      item.hasMode = true;
   }
   else if (binding.metric == HvacMetric::STATE)
   {
      item.state = static_cast<int8_t>(std::lround(value));
      item.hasState = true;
   }
   else if (binding.metric == HvacMetric::DAILY_RUNTIME)
   {
      item.dailyRuntimeMinutes = max(0.0, value);
      item.hasDailyRuntime = true;
   }

   if (isThermostatItem(item))
   {
      zonesValuesDirty = true;
      if (binding.metric == HvacMetric::STATE)
      {
         hvacValuesDirty = true;
      }
   }
   else
   {
      hvacValuesDirty = true;
   }
   return true;
}

///
/// <summary>
/// Returns a numeric sort rank for a thermostat Mode code so descending order places
/// active modes (Auto, Heat, Cool) ahead of Off and Offline.
/// </summary>
/// <param name="mode">Integer mode code.</param>
/// <returns>Sort rank.</returns>
///
int hvacModeSortRank(int8_t mode)
{
   switch (mode)
   {
      case HVAC_MODE_AUTO: return 4;
      case HVAC_MODE_HEAT: return 3;
      case HVAC_MODE_COOL: return 2;
      case HVAC_MODE_OFF: return 1;
      case HVAC_MODE_OFFLINE: return 0;
      default: return -1;
   }
}

///
/// <summary>
/// Builds the sorted Zones tab row keys (thermostats only) using the active zonesSort
/// column and direction (0 = Item, 1 = Mode, 2 = Runtime).
/// </summary>
/// <returns>Ordered thermostat keys into hvacItems.</returns>
///
std::vector<std::string> buildZonesRowOrder()
{
   std::vector<std::string> thermostats;
   for (const auto& [key, item] : hvacItems)
   {
      if (isThermostatItem(item))
      {
         thermostats.push_back(key);
      }
   }

   std::stable_sort(thermostats.begin(), thermostats.end(), [](const std::string& aKey, const std::string& bKey)
      {
         const HvacItemState& a = hvacItems.at(aKey);
         const HvacItemState& b = hvacItems.at(bKey);

         if (zonesSort.column == 1)
         {
            if (a.hasMode != b.hasMode)
            {
               return a.hasMode;
            }
            if (a.hasMode)
            {
               int ra = hvacModeSortRank(a.mode);
               int rb = hvacModeSortRank(b.mode);
               if (ra != rb)
               {
                  return zonesSort.ascending ? (ra < rb) : (ra > rb);
               }
            }
            return compareStringsIgnoreCase(a.label, b.label) < 0;
         }

         if (zonesSort.column == 2)
         {
            bool aValid = a.hasDailyRuntime && std::isfinite(a.dailyRuntimeMinutes);
            bool bValid = b.hasDailyRuntime && std::isfinite(b.dailyRuntimeMinutes);
            if (aValid != bValid)
            {
               return aValid;
            }
            if (aValid && a.dailyRuntimeMinutes != b.dailyRuntimeMinutes)
            {
               return zonesSort.ascending
                  ? (a.dailyRuntimeMinutes < b.dailyRuntimeMinutes)
                  : (a.dailyRuntimeMinutes > b.dailyRuntimeMinutes);
            }
            return compareStringsIgnoreCase(a.label, b.label) < 0;
         }

         int cmp = compareStringsIgnoreCase(a.label, b.label);
         return zonesSort.ascending ? (cmp < 0) : (cmp > 0);
      });

   return thermostats;
}

///
/// <summary>
/// Builds the sorted HVAC tab row keys (non-thermostat equipment such as radiant heat
/// pumps and air handlers) using the active hvacSort column and direction.
/// </summary>
/// <returns>Ordered equipment keys into hvacItems.</returns>
///
std::vector<std::string> buildHvacRowOrder()
{
   std::vector<std::string> equipment;
   for (const auto& [key, item] : hvacItems)
   {
      if (!isThermostatItem(item))
      {
         equipment.push_back(key);
      }
   }

   std::stable_sort(equipment.begin(), equipment.end(), [](const std::string& aKey, const std::string& bKey)
      {
         const HvacItemState& a = hvacItems.at(aKey);
         const HvacItemState& b = hvacItems.at(bKey);

         if (hvacSort.column == 1)
         {
            bool aValid = a.hasDailyRuntime && std::isfinite(a.dailyRuntimeMinutes);
            bool bValid = b.hasDailyRuntime && std::isfinite(b.dailyRuntimeMinutes);
            if (aValid != bValid)
            {
               return aValid;
            }
            if (aValid && a.dailyRuntimeMinutes != b.dailyRuntimeMinutes)
            {
               return hvacSort.ascending
                  ? (a.dailyRuntimeMinutes < b.dailyRuntimeMinutes)
                  : (a.dailyRuntimeMinutes > b.dailyRuntimeMinutes);
            }
            return compareStringsIgnoreCase(a.label, b.label) < 0;
         }

         int cmp = compareStringsIgnoreCase(a.label, b.label);
         return hvacSort.ascending ? (cmp < 0) : (cmp > 0);
      });

   return equipment;
}

///
/// <summary>
/// Decodes a thermostat Mode enum value into display text and its corresponding color.
/// </summary>
/// <param name="mode">Integer mode code (-1=Offline, 0=Off, 1=Heat, 2=Cool, 3=Auto).</param>
/// <param name="outColor">Receives the foreground color for the Mode cell.</param>
/// <returns>Human-readable mode label.</returns>
///
std::string formatHvacMode(int8_t mode, Color* outColor)
{
   ASSERT(outColor != nullptr);

   switch (mode)
   {
      case HVAC_MODE_OFFLINE:
         *outColor = HVAC_STATE_OFFLINE_COLOR;
         return "Offline";
      case HVAC_MODE_OFF:
         *outColor = HVAC_STATE_IDLE_COLOR;
         return "Off";
      case HVAC_MODE_HEAT:
         *outColor = Color::VALUE;
         return "Heat";
      case HVAC_MODE_COOL:
         *outColor = Color::VALUE;
         return "Cool";
      case HVAC_MODE_AUTO:
         *outColor = Color::VALUE;
         return "Auto";
      default:
         *outColor = Color::GRAY;
         return std::to_string(mode);
   }
}

///
/// <summary>
/// Decodes a thermostat Calling/State enum value into display text and color coding.
/// </summary>
/// <param name="state">Integer state code (-1=Offline, 0=Idle, 1=Heating, 2=Cooling).</param>
/// <param name="outColor">Receives the foreground color for the State cell.</param>
/// <returns>Human-readable state label.</returns>
///
std::string formatHvacState(int8_t state, Color* outColor)
{
   ASSERT(outColor != nullptr);

   switch (state)
   {
      case HVAC_STATE_OFFLINE:
         *outColor = HVAC_STATE_OFFLINE_COLOR;
         return "Offline";
      case HVAC_STATE_IDLE:
         *outColor = HVAC_STATE_IDLE_COLOR;
         return "Idle";
      case HVAC_STATE_HEATING:
         *outColor = HVAC_STATE_HEATING_COLOR;
         return "Heating";
      case HVAC_STATE_COOLING:
         *outColor = HVAC_STATE_COOLING_COLOR;
         return "Cooling";
      default:
         *outColor = Color::GRAY;
         return std::to_string(state);
   }
}

///
/// <summary>
/// Formats a runtime duration in minutes as clock-style "H:MM" text (e.g. "2:15", "0:45").
/// </summary>
/// <param name="minutes">Runtime duration in minutes.</param>
/// <returns>Clock-formatted runtime string.</returns>
///
std::string formatRuntimeClock(double minutes)
{
   long totalMinutes = std::lround(max(0.0, minutes));
   long hours = totalMinutes / 60;
   long mins = totalMinutes % 60;

   std::ostringstream stream;
   stream << hours << ':';
   if (mins < 10)
   {
      stream << '0';
   }
   stream << mins;
   return stream.str();
}

///
/// <summary>
/// Clears all tracked Cost tab readings and topic bindings, flagging the Cost table for
/// rebuild after a telemetry reconnect.
/// </summary>
///
void resetCostItems()
{
   for (CostItemState& item : costItems)
   {
      item.watts = NAN;
      item.hasWatts = false;
      item.kwh = NAN;
      item.hasKwh = false;
      item.powerTopic.clear();
      item.energyTopic.clear();
   }
   costScrollOffset = 0;
   costStructureDirty = true;
   costValuesDirty = false;
}

///
/// <summary>
/// Finds the index of a tracked Cost tab circuit by its telemetry item name
/// (case-insensitive).
/// </summary>
/// <param name="itemName">Telemetry metadata item segment.</param>
/// <returns>Index into costItems if tracked, or NUM_COST_ITEMS if not tracked.</returns>
///
size_t findCostItemIndex(const std::string& itemName)
{
   for (size_t i = 0; i < costItems.size(); i++)
   {
      if (equalsIgnoreCase(itemName, costItems[i].name))
      {
         return i;
      }
   }
   return NUM_COST_ITEMS;
}

///
/// <summary>
/// Returns the Cost item indices sorted according to the active costSort column and
/// direction, always placing items with readings ahead of items without readings and
/// breaking ties alphabetically by item name.
/// </summary>
/// <returns>Ordered indices into costItems.</returns>
///
std::vector<size_t> buildCostRowOrder()
{
   std::vector<size_t> order;
   order.reserve(costItems.size());
   for (size_t i = 0; i < costItems.size(); i++)
   {
      order.push_back(i);
   }

   std::sort(order.begin(), order.end(), [](size_t aIdx, size_t bIdx)
      {
         const CostItemState& a = costItems[aIdx];
         const CostItemState& b = costItems[bIdx];

         if (costSort.column == 0)
         {
            int cmp = compareStringsIgnoreCase(a.name, b.name);
            return costSort.ascending ? (cmp < 0) : (cmp > 0);
         }

         bool sortByWatts = (costSort.column == 1 || costSort.column == 2);
         bool aValid = sortByWatts
            ? (a.hasWatts && std::isfinite(a.watts))
            : (a.hasKwh && std::isfinite(a.kwh));
         bool bValid = sortByWatts
            ? (b.hasWatts && std::isfinite(b.watts))
            : (b.hasKwh && std::isfinite(b.kwh));

         if (aValid != bValid)
         {
            return aValid;
         }

         if (aValid)
         {
            double aVal = sortByWatts ? a.watts : a.kwh;
            double bVal = sortByWatts ? b.watts : b.kwh;
            if (aVal != bVal)
            {
               return costSort.ascending ? (aVal < bVal) : (aVal > bVal);
            }
         }

         return aIdx < bIdx;
      });

   return order;
}

///
/// <summary>
/// Records or updates metadata for an HVAC temperature, HVAC status/runtime, or House
/// power/daily-energy topic, marking the corresponding table for rebuild or refresh as
/// needed.
/// </summary>
/// <param name="topic">Canonical telemetry topic name.</param>
/// <param name="metadata">Server-supplied structured metadata for the topic.</param>
///
void onTelemetryTopic(const std::string& topic, const TelemetryTopicMetadata& metadata)
{
   if (HVAC_TEMP_FILTER.matches(metadata) && isHouseLocation(metadata.location))
   {
      removeHvacTopic(topic);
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
      return;
   }

   if (topics.erase(topic) > 0)
   {
      structureDirty = true;
   }

   if (HOUSE_POWER_FILTER.matches(metadata))
   {
      removeHvacTopic(topic);
      size_t index = findCostItemIndex(metadata.item);
      if (index < costItems.size())
      {
         costItems[index].powerTopic = topic;
      }
   }
   else if (HOUSE_ENERGY_FILTER.matches(metadata))
   {
      removeHvacTopic(topic);
      size_t index = findCostItemIndex(metadata.item);
      if (index < costItems.size())
      {
         costItems[index].energyTopic = topic;
      }
   }
   else
   {
      registerHvacTopic(topic, metadata);
   }
}

///
/// <summary>
/// Records an incoming numeric sample for a tracked HVAC temperature topic, HVAC status
/// or runtime topic, or House power/daily-energy circuit, resolving metadata on the fly
/// if the sample arrived before its metadata frame.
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
   if (it != topics.end())
   {
      it->second.value = value;
      it->second.hasValue = true;
      valuesDirty = true;
      hvacValuesDirty = true;
      return;
   }

   if (applyHvacSample(topic, value))
   {
      return;
   }

   for (CostItemState& item : costItems)
   {
      if (item.powerTopic == topic)
      {
         item.watts = max(0.0, value);
         item.hasWatts = true;
         costValuesDirty = true;
         hvacValuesDirty = true;
         return;
      }
      if (item.energyTopic == topic)
      {
         item.kwh = max(0.0, value);
         item.hasKwh = true;
         costValuesDirty = true;
         return;
      }
   }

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

   if (!hasMetadata)
   {
      return;
   }

   if (HVAC_TEMP_FILTER.matches(metadata) && isHouseLocation(metadata.location))
   {
      topics[topic] = TopicEntry{ metadata, value, true };
      structureDirty = true;
      hvacValuesDirty = true;
   }
   else if (HOUSE_POWER_FILTER.matches(metadata))
   {
      size_t index = findCostItemIndex(metadata.item);
      if (index < costItems.size())
      {
         costItems[index].powerTopic = topic;
         costItems[index].watts = max(0.0, value);
         costItems[index].hasWatts = true;
         costValuesDirty = true;
         hvacValuesDirty = true;
      }
   }
   else if (HOUSE_ENERGY_FILTER.matches(metadata))
   {
      size_t index = findCostItemIndex(metadata.item);
      if (index < costItems.size())
      {
         costItems[index].energyTopic = topic;
         costItems[index].kwh = max(0.0, value);
         costItems[index].hasKwh = true;
         costValuesDirty = true;
      }
   }
   else if (registerHvacTopic(topic, metadata))
   {
      applyHvacSample(topic, value);
   }
}

///
/// <summary>
/// Removes a retired or expired telemetry topic from the tracked Temps, HVAC, or Cost
/// state and marks the affected table for update.
/// </summary>
/// <param name="topic">Canonical telemetry topic name of the removed topic.</param>
///
void onTelemetryTopicRemoved(const std::string& topic)
{
   if (topics.erase(topic) > 0)
   {
      structureDirty = true;
   }

   removeHvacTopic(topic);

   for (CostItemState& item : costItems)
   {
      if (item.powerTopic == topic)
      {
         item.powerTopic.clear();
         item.watts = NAN;
         item.hasWatts = false;
         costValuesDirty = true;
         hvacValuesDirty = true;
      }
      if (item.energyTopic == topic)
      {
         item.energyTopic.clear();
         item.kwh = NAN;
         item.hasKwh = false;
         costValuesDirty = true;
      }
   }
}

///
/// <summary>
/// Computes the maximum character budget for the Item label column given a table's column
/// definitions, optional wider cell formats (e.g. a Total row with units), minimum column
/// spacing, and the display's width.
/// </summary>
/// <param name="columns">Table column definitions (index 0 is the label column).</param>
/// <param name="extraFormats">Optional per-value-column formats that may be wider than column defaults.</param>
/// <param name="displayWidth">Display width in pixels.</param>
/// <param name="charW">Character advance width in pixels for the table text size.</param>
/// <param name="minColumnSpacing">Minimum pixel gap reserved between adjacent columns.</param>
/// <returns>Maximum label length in characters.</returns>
///
size_t computeMaxLabelChars(
   std::span<const Table::Column> columns,
   std::span<const Format> extraFormats,
   int16_t displayWidth,
   int16_t charW,
   int16_t minColumnSpacing)
{
   int16_t valueColsWidth = 0;
   for (size_t i = 1; i < columns.size(); i++)
   {
      size_t colChars = max(columns[i].format.length(), std::strlen(columns[i].title));
      size_t valueIdx = i - 1;
      if (valueIdx < extraFormats.size())
      {
         colChars = max(colChars, extraFormats[valueIdx].length());
      }
      valueColsWidth += static_cast<int16_t>(colChars) * charW + minColumnSpacing;
   }

   int16_t availableLabelWidth = displayWidth - valueColsWidth;
   return availableLabelWidth > charW ? static_cast<size_t>(availableLabelWidth / charW) : 5;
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

   int16_t defaultSpacing = static_cast<int16_t>(charW * 1.5f);
   int16_t tableWidth = displayWidth - SCROLLBAR_WIDTH_PX - SCROLLBAR_GAP_PX;

   table.setPosition(0, contentTopY);
   table.setWidth(tableWidth);

   zonesTable.setPosition(0, contentTopY);
   zonesTable.setWidth(tableWidth);

   hvacTable.setPosition(0, contentTopY);
   hvacTable.setWidth(tableWidth);

   costTable.setPosition(0, contentTopY);
   costTable.setColumnSpacing(charW);
   costTable.setWidth(tableWidth);

   maxLabelChars = computeMaxLabelChars(
      tableColumns,
      std::span<const Format>(),
      tableWidth,
      charW,
      defaultSpacing);
   zonesMaxLabelChars = computeMaxLabelChars(
      zonesTableColumns,
      std::span<const Format>(),
      tableWidth,
      charW,
      defaultSpacing);
   hvacMaxLabelChars = computeMaxLabelChars(
      hvacTableColumns,
      std::span<const Format>(),
      tableWidth,
      charW,
      defaultSpacing);
   costMaxLabelChars = computeMaxLabelChars(
      costTableColumns,
      COST_TOTAL_FORMATS,
      tableWidth,
      charW,
      charW);

   table.setLabelWidth(static_cast<int16_t>(maxLabelChars));
   zonesTable.setLabelWidth(static_cast<int16_t>(zonesMaxLabelChars));
   hvacTable.setLabelWidth(static_cast<int16_t>(hvacMaxLabelChars));
   costTable.setLabelWidth(static_cast<int16_t>(costMaxLabelChars));

   int16_t tableHeaderHeight = charH + 2;
   tableRowHeight = max<int16_t>(1, charH);
   scrollbarX = displayWidth - SCROLLBAR_WIDTH_PX;
   scrollbarTopY = contentTopY + tableHeaderHeight;
   scrollbarHeight = max<int16_t>(0, displayHeight - scrollbarTopY);

   int16_t availableTableHeight = displayHeight - contentTopY - tableHeaderHeight - 4;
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
/// Draws the top tab bar ("Temps", "Zones", "HVAC", "Cost"), highlighting the currently
/// active tab.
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
      Color bgColor = isActive ? ACTIVE_TAB_BG : INACTIVE_TAB_BG;
      Color fgColor = isActive ? ACTIVE_TAB_FG : INACTIVE_TAB_FG;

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
            static_cast<uint16_t>(TAB_DIVIDER_COLOR));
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
      static_cast<uint16_t>(TAB_DIVIDER_COLOR));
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
/// Draws or clears the right-edge vertical scrollbar for the currently displayed table
/// when totalItems exceeds visibleCapacity.
/// </summary>
/// <param name="totalItems">Total number of scrollable items in the table.</param>
/// <param name="visibleCapacity">Maximum number of scrollable items visible at once.</param>
/// <param name="scrollOffset">Zero-based index of the first visible scrollable item.</param>
///
void drawScrollbar(size_t totalItems, size_t visibleCapacity, size_t scrollOffset)
{
   if (scrollbarHeight <= 0)
   {
      return;
   }

   if (visibleCapacity == 0 || totalItems <= visibleCapacity)
   {
      sketch.arduino.display.fillRect(
         scrollbarX,
         scrollbarTopY,
         SCROLLBAR_WIDTH_PX,
         scrollbarHeight,
         static_cast<uint16_t>(Color::BLACK));
      return;
   }

   int16_t thumbHeight = max<int16_t>(
      SCROLLBAR_MIN_THUMB_PX,
      static_cast<int16_t>((static_cast<int32_t>(scrollbarHeight) * static_cast<int32_t>(visibleCapacity)) /
         static_cast<int32_t>(totalItems)));
   thumbHeight = min(thumbHeight, scrollbarHeight);

   size_t maxOffset = totalItems - visibleCapacity;
   int16_t travel = scrollbarHeight - thumbHeight;
   int16_t thumbOffset = (maxOffset > 0)
      ? static_cast<int16_t>((static_cast<int32_t>(travel) * static_cast<int32_t>(scrollOffset)) /
         static_cast<int32_t>(maxOffset))
      : 0;

   if (thumbOffset > 0)
   {
      sketch.arduino.display.fillRect(
         scrollbarX,
         scrollbarTopY,
         SCROLLBAR_WIDTH_PX,
         thumbOffset,
         static_cast<uint16_t>(SCROLLBAR_TRACK_COLOR));
   }

   sketch.arduino.display.fillRect(
      scrollbarX,
      scrollbarTopY + thumbOffset,
      SCROLLBAR_WIDTH_PX,
      thumbHeight,
      static_cast<uint16_t>(Color::GRAY));

   int16_t belowOffset = thumbOffset + thumbHeight;
   int16_t belowHeight = scrollbarHeight - belowOffset;
   if (belowHeight > 0)
   {
      sketch.arduino.display.fillRect(
         scrollbarX,
         scrollbarTopY + belowOffset,
         SCROLLBAR_WIDTH_PX,
         belowHeight,
         static_cast<uint16_t>(SCROLLBAR_TRACK_COLOR));
   }
}

///
/// <summary>
/// Updates the displayed Temps rows from the current set of tracked House HVAC topics,
/// applying sorting, scroll offset, and the scrollbar. Updates rows in place without
/// clearing the screen unless fullRedraw is true or transitioning from an empty table.
/// </summary>
/// <param name="fullRedraw">True to clear the content area and redraw the full table (e.g. tab switch).</param>
///
void drawTableStructure(bool fullRedraw = false)
{
   std::vector<DisplayRow> rows = buildDisplayRows();
   tempsTotalRows = rows.size();
   if (rows.empty())
   {
      clearContentArea();
      table.clearRows();
      displayedRows.clear();
      tempsScrollOffset = 0;
      sketch.arduino.setTextSize(TABLE_TEXT_SIZE);
      sketch.arduino.setCursor(0, contentTopY);
      sketch.arduino.println("Waiting for HVAC temperatures...", Color::GRAY);
      structureDirty = false;
      valuesDirty = false;
      return;
   }

   if (fullRedraw || table.rowCount() == 0)
   {
      clearContentArea();
      table.invalidate();
   }

   size_t maxOffset = rows.size() > maxVisibleRows ? (rows.size() - maxVisibleRows) : 0;
   tempsScrollOffset = min(tempsScrollOffset, maxOffset);

   displayedRows.clear();
   size_t endIndex = min(rows.size(), tempsScrollOffset + maxVisibleRows);
   for (size_t i = tempsScrollOffset; i < endIndex; i++)
   {
      const DisplayRow& row = rows[i];
      size_t rowIndex = displayedRows.size();
      std::string label = truncateRowLabel(row.label, maxLabelChars);
      if (rowIndex < table.rowCount())
      {
         table.setLabel(rowIndex, label.c_str());
      }
      else
      {
         table.addRow(label.c_str());
      }
      displayedRows.push_back(row);
   }
   table.truncateRows(displayedRows.size());

   table.setSortIndicator(tempsSort.column, tempsSort.ascending);
   updateTableValues();
   table.draw();
   drawScrollbar(rows.size(), maxVisibleRows, tempsScrollOffset);

   structureDirty = false;
   valuesDirty = false;
}

///
/// <summary>
/// Updates a single Cost table row's W, $/hr, kWh, and $ cells from the given readings.
/// </summary>
/// <param name="rowIndex">Zero-based row index in costTable.</param>
/// <param name="hasWatts">True if a power reading is available.</param>
/// <param name="watts">Live power in Watts.</param>
/// <param name="hasKwh">True if a daily energy reading is available.</param>
/// <param name="kwh">Daily energy in kWh.</param>
/// <param name="valueColor">Foreground color used when a reading is available.</param>
///
void setCostRowCells(
   size_t rowIndex,
   bool hasWatts,
   double watts,
   bool hasKwh,
   double kwh,
   Color valueColor)
{
   if (hasWatts && std::isfinite(watts))
   {
      double dollarsPerHour = (watts / WATTS_PER_KW) * RATE_PER_KWH;
      costTable.setValue(rowIndex, COST_WATTS_COL, watts, valueColor);
      costTable.setValue(rowIndex, COST_RATE_COL, dollarsPerHour, valueColor);
   }
   else
   {
      costTable.setValueNone(rowIndex, COST_WATTS_COL, Color::GRAY);
      costTable.setValueNone(rowIndex, COST_RATE_COL, Color::GRAY);
   }

   if (hasKwh && std::isfinite(kwh))
   {
      double dollars = kwh * RATE_PER_KWH;
      costTable.setValue(rowIndex, COST_KWH_COL, kwh, valueColor);
      costTable.setValue(rowIndex, COST_DOLLARS_COL, dollars, valueColor);
   }
   else
   {
      costTable.setValueNone(rowIndex, COST_KWH_COL, Color::GRAY);
      costTable.setValueNone(rowIndex, COST_DOLLARS_COL, Color::GRAY);
   }
}

///
/// <summary>
/// Updates every visible Cost item row and the bottom Total summary row without rebuilding
/// the table structure.
/// </summary>
///
void updateCostTableValues()
{
   for (size_t i = 0; i < displayedCostOrder.size(); i++)
   {
      const CostItemState& item = costItems[displayedCostOrder[i]];
      setCostRowCells(i, item.hasWatts, item.watts, item.hasKwh, item.kwh, Color::VALUE);
   }

   double totalWatts = 0.0;
   bool anyWatts = false;
   double totalKwh = 0.0;
   bool anyKwh = false;
   for (const CostItemState& item : costItems)
   {
      if (item.hasWatts && std::isfinite(item.watts))
      {
         totalWatts += item.watts;
         anyWatts = true;
      }
      if (item.hasKwh && std::isfinite(item.kwh))
      {
         totalKwh += item.kwh;
         anyKwh = true;
      }
   }

   setCostRowCells(
      displayedCostOrder.size(),
      anyWatts,
      totalWatts,
      anyKwh,
      totalKwh,
      Color::HEADING);
}

///
/// <summary>
/// Updates the Cost table according to costSort and costScrollOffset with a pinned Total
/// summary row at the bottom. Updates rows in place without clearing the screen unless
/// fullRedraw is true or the visible row count changed.
/// </summary>
/// <param name="fullRedraw">True to clear the content area and redraw the full table (e.g. tab switch).</param>
///
void drawCostTableStructure(bool fullRedraw = false)
{
   std::vector<size_t> order = buildCostRowOrder();
   costTotalItems = order.size();
   size_t maxItemRows = maxVisibleRows > 1 ? (maxVisibleRows - 1) : 0;
   size_t maxOffset = order.size() > maxItemRows ? (order.size() - maxItemRows) : 0;
   costScrollOffset = min(costScrollOffset, maxOffset);

   size_t endIndex = min(order.size(), costScrollOffset + maxItemRows);
   size_t visibleItemCount = endIndex - costScrollOffset;
   size_t targetRowCount = visibleItemCount + 1;
   bool rebuildRows = (costTable.rowCount() != targetRowCount);

   if (fullRedraw || rebuildRows)
   {
      clearContentArea();
   }

   displayedCostOrder.clear();
   if (rebuildRows)
   {
      costTable.clearRows();
      for (size_t i = costScrollOffset; i < endIndex; i++)
      {
         size_t itemIndex = order[i];
         std::string label = truncateRowLabel(costItems[itemIndex].name, costMaxLabelChars);
         costTable.addRow(label.c_str());
         displayedCostOrder.push_back(itemIndex);
      }

      size_t totalRowIndex = displayedCostOrder.size();
      costTable.addRow("Total", Color::HEADING);
      costTable.setRowDivider(totalRowIndex);
      for (size_t col = 0; col < COST_TOTAL_FORMATS.size(); col++)
      {
         costTable.setCellFormat(totalRowIndex, col, COST_TOTAL_FORMATS[col]);
      }
   }
   else
   {
      if (fullRedraw)
      {
         costTable.invalidate();
      }
      for (size_t i = costScrollOffset; i < endIndex; i++)
      {
         size_t itemIndex = order[i];
         size_t rowIndex = displayedCostOrder.size();
         std::string label = truncateRowLabel(costItems[itemIndex].name, costMaxLabelChars);
         costTable.setLabel(rowIndex, label.c_str());
         displayedCostOrder.push_back(itemIndex);
      }
   }

   costTable.setSortIndicator(costSort.column, costSort.ascending);
   updateCostTableValues();
   costTable.draw();
   drawScrollbar(order.size(), maxItemRows, costScrollOffset);

   costStructureDirty = false;
   costValuesDirty = false;
}

///
/// <summary>
/// Updates a single Zones table row's Mode and Runtime cells and sets its row background
/// highlight from the thermostat's active Heating/Cooling state.
/// </summary>
/// <param name="rowIndex">Zero-based row index in zonesTable.</param>
/// <param name="item">Tracked thermostat state.</param>
///
void setZonesRowCells(size_t rowIndex, const HvacItemState& item)
{
   if (item.hasMode)
   {
      Color modeColor = Color::VALUE;
      std::string modeText = formatHvacMode(item.mode, &modeColor);
      zonesTable.setValue(rowIndex, ZONES_MODE_COL, modeText, modeColor);
   }
   else if (!item.modeTopic.empty())
   {
      zonesTable.setValue(rowIndex, ZONES_MODE_COL, "---", Color::GRAY);
   }
   else
   {
      zonesTable.setValue(rowIndex, ZONES_MODE_COL, "", Color::VALUE);
   }

   Color rowBg = Color::BLACK;
   if (item.hasState)
   {
      if (item.state == HVAC_STATE_HEATING)
      {
         rowBg = HVAC_ROW_HEATING_BG;
      }
      else if (item.state == HVAC_STATE_COOLING)
      {
         rowBg = HVAC_ROW_COOLING_BG;
      }
   }
   zonesTable.setRowBackgroundColor(rowIndex, rowBg);

   if (item.hasDailyRuntime && std::isfinite(item.dailyRuntimeMinutes))
   {
      Color runtimeColor = (std::lround(max(0.0, item.dailyRuntimeMinutes)) == 0)
         ? Color::GRAY
         : Color::VALUE;
      zonesTable.setValue(
         rowIndex,
         ZONES_RUNTIME_COL,
         formatRuntimeClock(item.dailyRuntimeMinutes),
         runtimeColor);
   }
   else if (!item.runtimeTopic.empty())
   {
      zonesTable.setValue(rowIndex, ZONES_RUNTIME_COL, "---", Color::GRAY);
   }
   else
   {
      zonesTable.setValue(rowIndex, ZONES_RUNTIME_COL, "", Color::VALUE);
   }
}

///
/// <summary>
/// Updates every visible row's Mode, Runtime cells, and row background in the Zones table
/// without rebuilding its row structure.
/// </summary>
///
void updateZonesTableValues()
{
   for (size_t i = 0; i < displayedZonesKeys.size(); i++)
   {
      auto it = hvacItems.find(displayedZonesKeys[i]);
      if (it != hvacItems.end())
      {
         setZonesRowCells(i, it->second);
      }
   }
}

///
/// <summary>
/// Updates the Zones table (thermostats only) sorted by zonesSort and sliced by
/// zonesScrollOffset. Updates rows in place without clearing the screen unless fullRedraw
/// is true or transitioning from an empty table.
/// </summary>
/// <param name="fullRedraw">True to clear the content area and redraw the full table (e.g. tab switch).</param>
///
void drawZonesTableStructure(bool fullRedraw = false)
{
   std::vector<std::string> orderedKeys = buildZonesRowOrder();
   zonesTotalRows = orderedKeys.size();
   if (orderedKeys.empty())
   {
      clearContentArea();
      zonesTable.clearRows();
      displayedZonesKeys.clear();
      zonesScrollOffset = 0;
      sketch.arduino.setTextSize(TABLE_TEXT_SIZE);
      sketch.arduino.setCursor(0, contentTopY);
      sketch.arduino.println("Waiting for thermostat status...", Color::GRAY);
      zonesStructureDirty = false;
      zonesValuesDirty = false;
      return;
   }

   if (fullRedraw || zonesTable.rowCount() == 0)
   {
      clearContentArea();
      zonesTable.invalidate();
   }

   size_t maxOffset = orderedKeys.size() > maxVisibleRows ? (orderedKeys.size() - maxVisibleRows) : 0;
   zonesScrollOffset = min(zonesScrollOffset, maxOffset);

   displayedZonesKeys.clear();
   size_t endIndex = min(orderedKeys.size(), zonesScrollOffset + maxVisibleRows);
   for (size_t i = zonesScrollOffset; i < endIndex; i++)
   {
      const std::string& key = orderedKeys[i];
      const HvacItemState& item = hvacItems.at(key);
      size_t rowIndex = displayedZonesKeys.size();
      std::string label = truncateRowLabel(item.label, zonesMaxLabelChars);
      if (rowIndex < zonesTable.rowCount())
      {
         zonesTable.setLabel(rowIndex, label.c_str());
      }
      else
      {
         zonesTable.addRow(label.c_str());
      }
      displayedZonesKeys.push_back(key);
   }
   zonesTable.truncateRows(displayedZonesKeys.size());

   zonesTable.setSortIndicator(zonesSort.column, zonesSort.ascending);
   updateZonesTableValues();
   zonesTable.draw();
   drawScrollbar(orderedKeys.size(), maxVisibleRows, zonesScrollOffset);

   zonesStructureDirty = false;
   zonesValuesDirty = false;
}

///
/// <summary>
/// Infers the active heating or cooling state for a running HVAC equipment item (such as a
/// radiant heat pump or air handler) from its live power draw, Supply/Out vs Return/In
/// temperature differential, and active House thermostat state.
/// </summary>
/// <param name="itemKey">Equipment item key (e.g. "RadiantHeatPump1", "MainFloorAir").</param>
/// <returns>HVAC_STATE_HEATING, HVAC_STATE_COOLING, or HVAC_STATE_IDLE when off or unknown.</returns>
///
int8_t inferEquipmentRunningMode(const std::string& itemKey)
{
   size_t costIdx = findCostItemIndex(itemKey);
   if (costIdx >= costItems.size())
   {
      return HVAC_STATE_IDLE;
   }

   const CostItemState& power = costItems[costIdx];
   if (!power.hasWatts || !std::isfinite(power.watts) || power.watts < HVAC_RUNNING_WATTS_THRESHOLD)
   {
      return HVAC_STATE_IDLE;
   }

   if (containsIgnoreCase(itemKey, "WaterHeater") || containsIgnoreCase(itemKey, "AuxHeat"))
   {
      return HVAC_STATE_HEATING;
   }

   bool foundIn = false;
   bool foundOut = false;
   double inTemp = NAN;
   double outTemp = NAN;
   for (const auto& [topic, entry] : topics)
   {
      (void)topic;
      if (!entry.hasValue || !std::isfinite(entry.value) || entry.metadata.item.empty())
      {
         continue;
      }

      for (const PairRule& rule : PAIR_RULES)
      {
         std::string baseItem;
         bool isIn = stripPairSuffix(entry.metadata.item, rule.inSuffix, &baseItem);
         bool isOut = !isIn && stripPairSuffix(entry.metadata.item, rule.outSuffix, &baseItem);
         if (!isIn && !isOut)
         {
            continue;
         }

         bool matchesLocation = equalsIgnoreCase(entry.metadata.location, itemKey);
         bool matchesBaseExact = equalsIgnoreCase(baseItem, itemKey);
         bool matchesBasePrefix = !matchesBaseExact &&
            baseItem.length() > itemKey.length() &&
            equalsIgnoreCase(baseItem.substr(0, itemKey.length()), itemKey) &&
            !std::isdigit(static_cast<unsigned char>(baseItem[itemKey.length()]));
         if (!matchesLocation && !matchesBaseExact && !matchesBasePrefix)
         {
            break;
         }

         std::string loopKind = matchesBasePrefix ? baseItem.substr(itemKey.length()) : baseItem;
         // Skip heat-pump ground/source loops because SourceOut < SourceIn during heating.
         if (loopKind.length() >= 6 && equalsIgnoreCase(loopKind.substr(0, 6), "Source"))
         {
            break;
         }

         if (isIn)
         {
            inTemp = entry.value;
            foundIn = true;
         }
         else
         {
            outTemp = entry.value;
            foundOut = true;
         }
         break;
      }
   }

   if (foundIn && foundOut)
   {
      double delta = outTemp - inTemp;
      if (delta >= HVAC_TEMP_DELTA_THRESHOLD)
      {
         return HVAC_STATE_HEATING;
      }
      if (delta <= -HVAC_TEMP_DELTA_THRESHOLD)
      {
         return HVAC_STATE_COOLING;
      }
   }

   bool matchedThermostat = false;
   size_t heatingCount = 0;
   size_t coolingCount = 0;
   for (const auto& [key, item] : hvacItems)
   {
      if (!isThermostatItem(item) || !item.hasState)
      {
         continue;
      }

      if (key.length() <= itemKey.length() &&
         equalsIgnoreCase(itemKey.substr(0, key.length()), key))
      {
         matchedThermostat = true;
         if (item.state == HVAC_STATE_HEATING || item.state == HVAC_STATE_COOLING)
         {
            return item.state;
         }
      }

      if (item.state == HVAC_STATE_HEATING)
      {
         heatingCount++;
      }
      else if (item.state == HVAC_STATE_COOLING)
      {
         coolingCount++;
      }
   }

   if (matchedThermostat)
   {
      return HVAC_STATE_IDLE;
   }

   if (heatingCount > 0 && coolingCount == 0)
   {
      return HVAC_STATE_HEATING;
   }
   if (coolingCount > 0 && heatingCount == 0)
   {
      return HVAC_STATE_COOLING;
   }

   return HVAC_STATE_IDLE;
}

///
/// <summary>
/// Updates a single HVAC equipment table row's Runtime cell and running-mode background
/// highlight from the given item.
/// </summary>
/// <param name="rowIndex">Zero-based row index in hvacTable.</param>
/// <param name="itemKey">Equipment item key in hvacItems.</param>
/// <param name="item">Tracked HVAC equipment state.</param>
///
void setHvacRowCells(size_t rowIndex, const std::string& itemKey, const HvacItemState& item)
{
   Color rowBg = Color::BLACK;
   int8_t runningMode = item.hasState ? item.state : inferEquipmentRunningMode(itemKey);
   if (runningMode == HVAC_STATE_HEATING)
   {
      rowBg = HVAC_ROW_HEATING_BG;
   }
   else if (runningMode == HVAC_STATE_COOLING)
   {
      rowBg = HVAC_ROW_COOLING_BG;
   }
   hvacTable.setRowBackgroundColor(rowIndex, rowBg);

   if (item.hasDailyRuntime && std::isfinite(item.dailyRuntimeMinutes))
   {
      Color runtimeColor = (std::lround(max(0.0, item.dailyRuntimeMinutes)) == 0)
         ? Color::GRAY
         : Color::VALUE;
      hvacTable.setValue(
         rowIndex,
         HVAC_RUNTIME_COL,
         formatRuntimeClock(item.dailyRuntimeMinutes),
         runtimeColor);
   }
   else if (!item.runtimeTopic.empty())
   {
      hvacTable.setValue(rowIndex, HVAC_RUNTIME_COL, "---", Color::GRAY);
   }
   else
   {
      hvacTable.setValue(rowIndex, HVAC_RUNTIME_COL, "", Color::VALUE);
   }
}

///
/// <summary>
/// Updates every visible row's Runtime cell and row background in the HVAC equipment table
/// without rebuilding its row structure.
/// </summary>
///
void updateHvacTableValues()
{
   for (size_t i = 0; i < displayedHvacKeys.size(); i++)
   {
      const std::string& key = displayedHvacKeys[i];
      auto it = hvacItems.find(key);
      if (it != hvacItems.end())
      {
         setHvacRowCells(i, key, it->second);
      }
   }
}

///
/// <summary>
/// Updates the HVAC table (radiant heat pumps and tracked air handlers) sorted by hvacSort
/// and sliced by hvacScrollOffset. Updates rows in place without clearing the screen
/// unless fullRedraw is true or transitioning from an empty table.
/// </summary>
/// <param name="fullRedraw">True to clear the content area and redraw the full table (e.g. tab switch).</param>
///
void drawHvacTableStructure(bool fullRedraw = false)
{
   std::vector<std::string> orderedKeys = buildHvacRowOrder();
   hvacTotalRows = orderedKeys.size();
   if (orderedKeys.empty())
   {
      clearContentArea();
      hvacTable.clearRows();
      displayedHvacKeys.clear();
      hvacScrollOffset = 0;
      sketch.arduino.setTextSize(TABLE_TEXT_SIZE);
      sketch.arduino.setCursor(0, contentTopY);
      sketch.arduino.println("Waiting for HVAC runtime...", Color::GRAY);
      hvacStructureDirty = false;
      hvacValuesDirty = false;
      return;
   }

   if (fullRedraw || hvacTable.rowCount() == 0)
   {
      clearContentArea();
      hvacTable.invalidate();
   }

   size_t maxOffset = orderedKeys.size() > maxVisibleRows ? (orderedKeys.size() - maxVisibleRows) : 0;
   hvacScrollOffset = min(hvacScrollOffset, maxOffset);

   displayedHvacKeys.clear();
   size_t endIndex = min(orderedKeys.size(), hvacScrollOffset + maxVisibleRows);
   for (size_t i = hvacScrollOffset; i < endIndex; i++)
   {
      const std::string& key = orderedKeys[i];
      const HvacItemState& item = hvacItems.at(key);
      size_t rowIndex = displayedHvacKeys.size();
      std::string label = truncateRowLabel(item.label, hvacMaxLabelChars);
      if (rowIndex < hvacTable.rowCount())
      {
         hvacTable.setLabel(rowIndex, label.c_str());
      }
      else
      {
         hvacTable.addRow(label.c_str());
      }
      displayedHvacKeys.push_back(key);
   }
   hvacTable.truncateRows(displayedHvacKeys.size());

   hvacTable.setSortIndicator(hvacSort.column, hvacSort.ascending);
   updateHvacTableValues();
   hvacTable.draw();
   drawScrollbar(orderedKeys.size(), maxVisibleRows, hvacScrollOffset);

   hvacStructureDirty = false;
   hvacValuesDirty = false;
}

///
/// <summary>
/// Draws the content area for whichever tab is currently selected.
/// </summary>
/// <param name="fullRedraw">True to clear and redraw the entire content area; false to update rows in place.</param>
///
void drawActiveTabContent(bool fullRedraw = false)
{
   if (activeTab == Tab::TEMPS)
   {
      drawTableStructure(fullRedraw);
   }
   else if (activeTab == Tab::ZONES)
   {
      drawZonesTableStructure(fullRedraw);
   }
   else if (activeTab == Tab::HVAC)
   {
      drawHvacTableStructure(fullRedraw);
   }
   else if (activeTab == Tab::COST)
   {
      drawCostTableStructure(fullRedraw);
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
   drawActiveTabContent(true);
}

///
/// <summary>
/// Returns the Table instance currently displayed on the active tab.
/// </summary>
/// <returns>Pointer to the active tab's Table.</returns>
///
Table* getActiveTable()
{
   if (activeTab == Tab::TEMPS)
   {
      return &table;
   }
   if (activeTab == Tab::ZONES)
   {
      return &zonesTable;
   }
   if (activeTab == Tab::HVAC)
   {
      return &hvacTable;
   }
   return &costTable;
}

///
/// <summary>
/// Returns the current scroll offset pointer and maximum valid scroll offset for the
/// active tab.
/// </summary>
/// <param name="outScrollOffset">Receives pointer to the active tab's scroll offset.</param>
/// <returns>Maximum valid scroll offset (0 when all rows fit on screen).</returns>
///
size_t getActiveScrollBounds(size_t** outScrollOffset)
{
   ASSERT(outScrollOffset != nullptr);

   if (activeTab == Tab::TEMPS)
   {
      *outScrollOffset = &tempsScrollOffset;
      return tempsTotalRows > maxVisibleRows ? (tempsTotalRows - maxVisibleRows) : 0;
   }
   if (activeTab == Tab::ZONES)
   {
      *outScrollOffset = &zonesScrollOffset;
      return zonesTotalRows > maxVisibleRows ? (zonesTotalRows - maxVisibleRows) : 0;
   }
   if (activeTab == Tab::HVAC)
   {
      *outScrollOffset = &hvacScrollOffset;
      return hvacTotalRows > maxVisibleRows ? (hvacTotalRows - maxVisibleRows) : 0;
   }

   *outScrollOffset = &costScrollOffset;
   size_t maxItemRows = maxVisibleRows > 1 ? (maxVisibleRows - 1) : 0;
   return costTotalItems > maxItemRows ? (costTotalItems - maxItemRows) : 0;
}

///
/// <summary>
/// Updates the active tab's sort column/direction when a column header is tapped, resets
/// scroll position to the top, and redraws the active table.
/// </summary>
/// <param name="columnIndex">Zero-based table column index (0 = Item, 1..N = value columns).</param>
///
void handleHeaderClick(int8_t columnIndex)
{
   SortState* sort = nullptr;
   size_t* scrollOffset = nullptr;
   if (activeTab == Tab::TEMPS)
   {
      sort = &tempsSort;
      scrollOffset = &tempsScrollOffset;
   }
   else if (activeTab == Tab::ZONES)
   {
      sort = &zonesSort;
      scrollOffset = &zonesScrollOffset;
   }
   else if (activeTab == Tab::HVAC)
   {
      sort = &hvacSort;
      scrollOffset = &hvacScrollOffset;
   }
   else
   {
      sort = &costSort;
      scrollOffset = &costScrollOffset;
   }

   if (sort->column == columnIndex)
   {
      sort->ascending = !sort->ascending;
   }
   else
   {
      sort->column = columnIndex;
      sort->ascending = (columnIndex == 0);
   }

   *scrollOffset = 0;
   displayTimer.reset();
   drawActiveTabContent();
}

///
/// <summary>
/// Polls the touchscreen to handle tab bar taps, vertical drag-to-scroll in the active
/// table, and column header taps to change sort order.
/// </summary>
///
void handleTouch()
{
   Point16 touchPt;
   bool tapped = false;
   bool touched = sketch.arduino.pollTouch(&touchPt, &tapped);

   if (tapped && touchPt.y < tabBarHeight)
   {
      touchDrag.active = false;
      touchDrag.dragging = false;
      touchDrag.tapEligible = false;
      touchDrag.wasTouching = touched;

      for (size_t i = 0; i < NUM_TABS; i++)
      {
         if (tabRects[i].contains(touchPt))
         {
            selectTab(static_cast<Tab>(i));
            return;
         }
      }
      return;
   }

   if (touched)
   {
      if (!touchDrag.wasTouching && touchPt.y >= tabBarHeight)
      {
         touchDrag.active = true;
         touchDrag.dragging = false;
         touchDrag.tapEligible = tapped;
         touchDrag.startPoint = touchPt;
         touchDrag.anchorY = touchPt.y;
      }
      else if (touchDrag.active)
      {
         int dyFromStart = touchPt.y - touchDrag.startPoint.y;
         if (!touchDrag.dragging && std::abs(dyFromStart) >= DRAG_THRESHOLD_PX)
         {
            touchDrag.dragging = true;
         }

         if (touchDrag.dragging)
         {
            size_t* scrollOffset = nullptr;
            size_t maxOffset = getActiveScrollBounds(&scrollOffset);
            int deltaY = touchDrag.anchorY - touchPt.y;
            if (std::abs(deltaY) >= tableRowHeight)
            {
               int32_t steps = deltaY / tableRowHeight;
               int32_t desired = static_cast<int32_t>(*scrollOffset) + steps;
               int32_t clamped = std::clamp<int32_t>(desired, 0, static_cast<int32_t>(maxOffset));
               if (desired != clamped)
               {
                  touchDrag.anchorY = touchPt.y;
               }
               else
               {
                  touchDrag.anchorY -= static_cast<int16_t>(steps * tableRowHeight);
               }

               if (static_cast<size_t>(clamped) != *scrollOffset)
               {
                  *scrollOffset = static_cast<size_t>(clamped);
                  displayTimer.reset();
                  drawActiveTabContent();
               }
            }
         }
      }
   }
   else if (touchDrag.active)
   {
      bool shouldTap = !touchDrag.dragging && touchDrag.tapEligible;
      Point16 tapPt = touchDrag.startPoint;
      touchDrag.active = false;
      touchDrag.dragging = false;
      touchDrag.tapEligible = false;

      if (shouldTap)
      {
         int8_t hitCol = getActiveTable()->hitTestHeaderColumn(tapPt);
         if (hitCol >= 0)
         {
            handleHeaderClick(hitCol);
         }
      }
   }

   touchDrag.wasTouching = touched;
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
   drawActiveTabContent(true);
}

///
/// <summary>
/// Formats all tracked HVAC temperature topics, thermostat/equipment status and runtime
/// readings, and House HVAC cost readings for the DeviceServer "GetReadings" command.
/// </summary>
/// <returns>Multi-line summary of current HVAC temperature, status, runtime, and cost values.</returns>
///
std::string formatReadings()
{
   std::ostringstream stream;
   bool firstLine = true;

   std::vector<DisplayRow> rows = buildDisplayRows();
   for (const DisplayRow& row : rows)
   {
      if (!firstLine)
      {
         stream << '\n';
      }
      firstLine = false;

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

   auto appendHvacItem = [&stream, &firstLine](const HvacItemState& item)
   {
      if (!firstLine)
      {
         stream << '\n';
      }
      firstLine = false;

      stream << item.label << ": ";
      bool wroteField = false;
      Color unusedColor = Color::VALUE;
      if (!item.modeTopic.empty())
      {
         stream << "Mode " << (item.hasMode ? formatHvacMode(item.mode, &unusedColor) : "---");
         wroteField = true;
      }
      if (!item.stateTopic.empty())
      {
         if (wroteField)
         {
            stream << ", ";
         }
         stream << "State " << (item.hasState ? formatHvacState(item.state, &unusedColor) : "---");
         wroteField = true;
      }
      if (!item.runtimeTopic.empty())
      {
         if (wroteField)
         {
            stream << ", ";
         }
         stream << "Runtime "
            << ((item.hasDailyRuntime && std::isfinite(item.dailyRuntimeMinutes))
               ? formatRuntimeClock(item.dailyRuntimeMinutes)
               : "---");
      }
   };

   std::vector<std::string> zonesOrder = buildZonesRowOrder();
   for (const std::string& key : zonesOrder)
   {
      appendHvacItem(hvacItems.at(key));
   }

   std::vector<std::string> hvacOrder = buildHvacRowOrder();
   for (const std::string& key : hvacOrder)
   {
      appendHvacItem(hvacItems.at(key));
   }

   bool anyCost = false;
   for (const CostItemState& item : costItems)
   {
      if (item.hasWatts || item.hasKwh)
      {
         anyCost = true;
         break;
      }
   }

   if (anyCost)
   {
      std::vector<size_t> order = buildCostRowOrder();
      double totalWatts = 0.0;
      bool anyWatts = false;
      double totalKwh = 0.0;
      bool anyKwh = false;

      stream.setf(std::ios::fixed);
      for (size_t idx : order)
      {
         const CostItemState& item = costItems[idx];
         if (!firstLine)
         {
            stream << '\n';
         }
         firstLine = false;

         stream << item.name << ": ";
         if (item.hasWatts && std::isfinite(item.watts))
         {
            totalWatts += item.watts;
            anyWatts = true;
            stream.precision(0);
            stream << item.watts << " W ($";
            stream.precision(2);
            stream << ((item.watts / WATTS_PER_KW) * RATE_PER_KWH) << "/hr), ";
         }
         else
         {
            stream << "--- W ($--.--/hr), ";
         }

         if (item.hasKwh && std::isfinite(item.kwh))
         {
            totalKwh += item.kwh;
            anyKwh = true;
            stream.precision(1);
            stream << item.kwh << " kWh ($";
            stream.precision(2);
            stream << (item.kwh * RATE_PER_KWH) << ')';
         }
         else
         {
            stream << "--- kWh ($---.--)";
         }
      }

      stream << "\nTotal: ";
      if (anyWatts)
      {
         stream.precision(0);
         stream << totalWatts << " W ($";
         stream.precision(2);
         stream << ((totalWatts / WATTS_PER_KW) * RATE_PER_KWH) << "/hr), ";
      }
      else
      {
         stream << "--- W ($--.--/hr), ";
      }

      if (anyKwh)
      {
         stream.precision(1);
         stream << totalKwh << " kWh ($";
         stream.precision(2);
         stream << (totalKwh * RATE_PER_KWH) << ')';
      }
      else
      {
         stream << "--- kWh ($---.--)";
      }
   }

   if (firstLine)
   {
      return "No HVAC readings received yet";
   }

   return stream.str();
}

void setup()
{
   SerialX::begin();

   sketch.onReadings(formatReadings, "Reports the latest HVAC temperature, status, runtime, and cost readings");
   sketch.begin();

   initLayout();

   std::vector<TelemetryTopicFilter> filters = {
      HVAC_TEMP_FILTER,
      HVAC_STATE_FILTER,
      HVAC_MODE_FILTER,
      HVAC_DAILY_RUNTIME_FILTER,
      HOUSE_POWER_DAILY_RUNTIME_FILTER,
      HOUSE_POWER_FILTER,
      HOUSE_ENERGY_FILTER,
   };
   TelemetrySubscriber* client = sketch.beginTelemetry(filters, &telemetryHandler);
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

   handleTouch();

#ifdef ARDUINO_BUTTON_A_SUPPORTED
   if (sketch.arduino.buttonA.wasPressed())
   {
      size_t nextIndex = (static_cast<size_t>(activeTab) + 1) % NUM_TABS;
      selectTab(static_cast<Tab>(nextIndex));
   }
#endif

   if (!sketch.getClient()->isStarted() || !displayTimer.ready())
   {
      return;
   }

   if (activeTab == Tab::TEMPS)
   {
      if (structureDirty)
      {
         drawTableStructure();
      }
      else if (valuesDirty)
      {
         valuesDirty = false;
         if (tempsSort.column != 0)
         {
            std::vector<DisplayRow> allRows = buildDisplayRows();
            size_t maxOffset = allRows.size() > maxVisibleRows ? (allRows.size() - maxVisibleRows) : 0;
            size_t clampedOffset = min(tempsScrollOffset, maxOffset);
            size_t endIndex = min(allRows.size(), clampedOffset + maxVisibleRows);
            std::vector<DisplayRow> visibleSlice(allRows.begin() + clampedOffset, allRows.begin() + endIndex);
            if (visibleSlice != displayedRows)
            {
               drawTableStructure();
               return;
            }
         }
         updateTableValues();
         table.draw();
      }
   }
   else if (activeTab == Tab::ZONES)
   {
      if (zonesStructureDirty)
      {
         drawZonesTableStructure();
      }
      else if (zonesValuesDirty)
      {
         zonesValuesDirty = false;
         if (zonesSort.column != 0)
         {
            std::vector<std::string> orderedKeys = buildZonesRowOrder();
            size_t maxOffset = orderedKeys.size() > maxVisibleRows ? (orderedKeys.size() - maxVisibleRows) : 0;
            size_t clampedOffset = min(zonesScrollOffset, maxOffset);
            size_t endIndex = min(orderedKeys.size(), clampedOffset + maxVisibleRows);
            std::vector<std::string> visibleSlice(orderedKeys.begin() + clampedOffset, orderedKeys.begin() + endIndex);
            if (visibleSlice != displayedZonesKeys)
            {
               drawZonesTableStructure();
               return;
            }
         }
         updateZonesTableValues();
         zonesTable.draw();
      }
   }
   else if (activeTab == Tab::HVAC)
   {
      if (hvacStructureDirty)
      {
         drawHvacTableStructure();
      }
      else if (hvacValuesDirty)
      {
         hvacValuesDirty = false;
         if (hvacSort.column != 0)
         {
            std::vector<std::string> orderedKeys = buildHvacRowOrder();
            size_t maxOffset = orderedKeys.size() > maxVisibleRows ? (orderedKeys.size() - maxVisibleRows) : 0;
            size_t clampedOffset = min(hvacScrollOffset, maxOffset);
            size_t endIndex = min(orderedKeys.size(), clampedOffset + maxVisibleRows);
            std::vector<std::string> visibleSlice(orderedKeys.begin() + clampedOffset, orderedKeys.begin() + endIndex);
            if (visibleSlice != displayedHvacKeys)
            {
               drawHvacTableStructure();
               return;
            }
         }
         updateHvacTableValues();
         hvacTable.draw();
      }
   }
   else if (activeTab == Tab::COST)
   {
      if (costStructureDirty)
      {
         drawCostTableStructure();
      }
      else if (costValuesDirty)
      {
         costValuesDirty = false;
         std::vector<size_t> allOrder = buildCostRowOrder();
         size_t maxItemRows = maxVisibleRows > 1 ? (maxVisibleRows - 1) : 0;
         size_t maxOffset = allOrder.size() > maxItemRows ? (allOrder.size() - maxItemRows) : 0;
         size_t clampedOffset = min(costScrollOffset, maxOffset);
         size_t endIndex = min(allOrder.size(), clampedOffset + maxItemRows);
         std::vector<size_t> visibleSlice(allOrder.begin() + clampedOffset, allOrder.begin() + endIndex);
         if (visibleSlice != displayedCostOrder)
         {
            drawCostTableStructure();
         }
         else
         {
            updateCostTableValues();
            costTable.draw();
         }
      }
   }
}
