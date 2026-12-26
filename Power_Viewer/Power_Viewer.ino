//
// Power Viewer
//
// Subscribes to live solar production and home power consumption telemetry published by
// the Power Hub (structured Bragg/Power topics for Solar, Total, and HVAC across Power,
// DailyEnergy, and YesterdayEnergy quantities, plus dynamically tracked Power and
// DailyEnergy circuit topics carrying the "powerhub:shown" tag and circuit YesterdayEnergy
// topics while the Details view is active) over a WebSocket connection and renders a
// dual-section live and daily view.
//
// The screen is divided vertically into two independently tappable sections under the
// "Power" title (tapping the heading toggles between this dual-section view and a
// full-screen Details bar view showing Solar, Total, and HVAC pinned at the top followed
// by a gap and a vertically scrollable, globally sorted list of all active individual
// circuits formatted as "Item (Location)" (main name in white, parenthesized location in
// gray) with bracketed yesterday-at-current-time readouts in Today mode; dragging
// Today mode; dragging vertically scrolls the list while tapping the Details bars/labels
// toggles between Today daily energy and live Now power; a left arrow in the Details heading
// indicates the way back, and both headers right-align the active net value (colored
// green for net production or orange for net usage, alongside yesterday's net value in
// gray when showing Today); the upper-right Settings gear icon on touch displays
// configures the $/kWh electricity rate; tapping the values column of any bar chart
// switches units, cycling kWh -> $ -> % of Total or kW -> $/hr -> % of Total in Details),
// with the selected mode, units, and rate persisted in Preferences:
// - Top (kW or $/hr, tap to toggle between 2 views):
//   1. Now Bars: Three 0-20 kW horizontal bars showing live power for Solar, Total, and
//      HVAC, followed by a center-zero (-20 to +20 kW) horizontal Net bar (orange left,
//      green right, white zero line) with right-aligned readouts.
//   2. Today History: A 24-hour center-zero chart anchored at local midnight showing
//      per-column average power (Solar green on top, Consumption blue on bottom, 20 kW full
//      scale), followed by live Usage, Solar, and Net totals.
// - Bottom (kWh or $):
//   Today Bars: Three 0-100/200 kWh horizontal bars showing daily energy for Solar, Total,
//   and HVAC, followed by a center-zero (-100/200 to +100/200 kWh) horizontal Net bar
//   (orange left, green right, white zero line) with right-aligned today and bracketed
//   yesterday-at-current-time readouts.
//
// The layout adapts at runtime to the display's dimensions, supporting both large
// displays (e.g. the 480x320 Hosyond ESP32-S3 Viewer board) and compact displays
// (e.g. the 240x135 Feather ESP32-S3 TFT).
//

#include <Arduino.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <ctime>
#include <map>
#include <sstream>
#include <string>
#include <vector>

#include "ArduinoBoard.h"

#ifndef ARDUINO_DISPLAY_SUPPORTED
#error "This sketch requires a board with a display (e.g. Hosyond ESP32-S3 Viewer or Feather ESP32-S3)."
#include "WrongBoard.h"
#endif

#include "Bar.h"
#include "DisplayValue.h"
#include "Field.h"
#include "FieldRow.h"
#include "LibraryVersion.h"
#include "MovingBarChart.h"
#include "SerialX.h"
#include "Status.h"
#include "TelemetryClient.h"
#include "TelemetryTaxonomy.h"
#include "TimeSync.h"
#include "Timer.h"
#include "WiFiSettings.h"
#include "ViewerSketch.h"

const auto VERSION = MakeVersion("1.13");
constexpr auto SKETCH_NAME = "Power_Viewer";
constexpr auto PREFERENCES_NAMESPACE = SKETCH_NAME;

// ----------- Telemetry Configuration
constexpr auto POWER_SITE = "Bragg";
constexpr auto SOLAR_ITEM = "Solar";
constexpr auto TOTAL_ITEM = "Total";
constexpr auto HVAC_ITEM = "HVAC";
constexpr auto HOUSE_LOCATION = "House";
constexpr auto GARAGE_LOCATION = "Garage";
constexpr auto BARN_LOCATION = "Barn";
constexpr auto POWERHUB_SHOWN_TAG = "powerhub:shown";

constexpr uint16_t DISPLAY_UPDATE_MS = 200;
constexpr uint16_t CHART_SAMPLE_MS = 200;
constexpr uint16_t TODAY_CHART_PERSIST_S = 60;
constexpr auto TODAY_CHART_DAY_PREF_KEY = "todayDay";
constexpr auto TODAY_CHART_BINS_PREF_KEY = "todayKwBins";
constexpr auto LEGACY_TODAY_CHART_BINS_PREF_KEY = "todayBins";
constexpr auto NOW_VIEW_PREF_KEY = "nowView";
constexpr auto EXPANDED_VIEW_PREF_KEY = "expandedView";
constexpr auto EXPANDED_METRIC_PREF_KEY = "expMetric";
constexpr auto UNIT_PREF_KEY = "unit";
constexpr auto EXPANDED_UNIT_PREF_KEY = "expUnit";
constexpr auto RATE_PREF_KEY = "rate";
constexpr uint16_t EMPTY_HUNDREDTHS_KW = 0xFFFF;
constexpr uint16_t MAX_TODAY_CHART_COLS = 480;
constexpr uint8_t NUM_MULTI_BARS = 3;
constexpr uint8_t MULTI_BAR_HVAC_ROW = 2;
constexpr uint8_t NUM_EXPANDED_FIXED_ROWS = 3;
constexpr uint8_t NUM_EXPANDED_DYNAMIC_ROWS = 11;
constexpr uint8_t NUM_EXPANDED_BARS = NUM_EXPANDED_FIXED_ROWS + NUM_EXPANDED_DYNAMIC_ROWS;
constexpr uint8_t EXPANDED_SOLAR_ROW = 0;
constexpr uint8_t EXPANDED_TOTAL_ROW = 1;
constexpr uint8_t EXPANDED_HVAC_ROW = 2;
constexpr uint8_t EXPANDED_DYNAMIC_START = NUM_EXPANDED_FIXED_ROWS;
constexpr size_t MAX_TRACKED_CIRCUITS = 64;

// Full-scale power (in kW), daily energy (in kWh), and electricity rate ($/kWh).
constexpr float MAX_POWER_KW = 20.0f;
constexpr float DEFAULT_MAX_ENERGY_KWH = 100.0f;
constexpr float MAX_ENERGY_KWH = 200.0f;
constexpr float WATTS_PER_KW = 1000.0f;
constexpr float DEFAULT_RATE_PER_KWH = 0.24f;
constexpr float MAX_RATE_PER_KWH = 99.99f;

// ----------- Display Configuration
constexpr auto MAIN_TITLE_TEXT = "Power";
constexpr auto DETAILS_TODAY_TITLE_TEXT = "Today";
constexpr auto DETAILS_NOW_TITLE_TEXT = "Now";
constexpr auto NOW_POWER_SECTION_TEXT = "Rate (kW)";
constexpr auto TODAY_POWER_SECTION_TEXT = "Today (kW)";
constexpr auto TODAY_ENERGY_SECTION_TEXT = "Today (kWh)";
constexpr auto NOW_COST_SECTION_TEXT = "Rate ($/hr)";
constexpr auto TODAY_COST_RATE_SECTION_TEXT = "Today ($/hr)";
constexpr auto TODAY_COST_SECTION_TEXT = "Today ($)";
constexpr uint8_t HEADING_TEXT_SIZE = DEFAULT_HEADING_SIZE;
constexpr uint8_t TABLE_TEXT_SIZE = DEFAULT_FOOTER_SIZE;
constexpr int16_t OUTER_MARGIN_PX = 4;
constexpr int16_t ROW_GAP_PX = 3;
constexpr int16_t SECTION_GAP_LARGE_PX = 20;
constexpr int16_t SECTION_GAP_SMALL_PX = 6;
constexpr int16_t HEADING_GAP_PX = 4;
constexpr int16_t CHART_LABEL_GAP_PX = 4;
constexpr int16_t MULTI_BAR_ROW_GAP_LARGE_PX = 6;
constexpr int16_t MULTI_BAR_ROW_GAP_SMALL_PX = 3;
constexpr int16_t MULTI_BAR_MAX_HEIGHT_LARGE_PX = 22;
constexpr size_t YESTERDAY_KWH_CHARS = 7;          // "[###.#]"
constexpr size_t YESTERDAY_NET_KWH_CHARS = 8;      // "[+###.#]"
constexpr size_t YESTERDAY_COST_CHARS = 9;         // "[$###.##]"
constexpr size_t YESTERDAY_NET_COST_CHARS = 10;    // "[+$###.##]"
constexpr size_t YESTERDAY_PERCENT_CHARS = 8;      // "[###.#%]"
constexpr size_t TODAY_YESTERDAY_GAP_CHARS = 1;
constexpr int16_t MULTI_BAR_MIN_YESTERDAY_BAR_WIDTH_PX = 40;
constexpr uint8_t MULTI_BAR_LABEL_CHARS = 5;
constexpr uint8_t EXPANDED_LABEL_CHARS_LARGE = 24;
constexpr uint8_t EXPANDED_LABEL_CHARS_SMALL = 8;
constexpr int16_t EXPANDED_LABEL_GAP_PX = 10;
constexpr int16_t EXPANDED_GROUP_GAP_LARGE_PX = 8;
constexpr int16_t EXPANDED_SCROLLBAR_WIDTH_PX = 3;
constexpr int16_t EXPANDED_SCROLLBAR_GAP_PX = 3;
constexpr int16_t EXPANDED_SCROLLBAR_MIN_THUMB_PX = 16;
constexpr int16_t EXPANDED_DRAG_THRESHOLD_PX = 10;
constexpr float EXPANDED_SUB_HEIGHT_RATIO = 0.8f;
constexpr uint8_t CHART_LABEL_CHARS = 3;
constexpr float ROTATED_HEADING_ANGLE_DEG = 270.0f;
constexpr uint32_t SECONDS_PER_DAY = 24UL * 60UL * 60UL;
#ifdef ARDUINO_TOUCH_SUPPORTED
constexpr int16_t GEAR_MARGIN_PX = 4;
constexpr int16_t GEAR_TAP_WIDTH_PX = 56;
constexpr uint8_t TITLE_NET_GEAR_GAP_CHARS = 3;
constexpr int16_t SETTINGS_MARGIN_X = 16;
constexpr int16_t SETTINGS_GAP_PX = 10;
constexpr int16_t SETTINGS_SECTION_GAP_PX = 16;
constexpr int16_t SETTINGS_CORNER_RADIUS_PX = 8;
constexpr uint8_t SETTINGS_PROMPT_TIMEOUT_M = 5;
#endif

constexpr Color TODAY_GRID_COLOR = Color565::fromRGB(48, 48, 48);
constexpr Color BAR_TRACK_COLOR = Color565::fromRGB(32, 32, 32);
constexpr Color DELTA_POSITIVE_COLOR = Color::LIME;
constexpr Color DELTA_NEGATIVE_COLOR = Color::DODGERBLUE;
constexpr Color NET_POSITIVE_COLOR = Color::LIME;
constexpr Color NET_NEGATIVE_COLOR = Color::ORANGE;
constexpr Color SOLAR_COLOR = Color::LIME;
constexpr Color TOTAL_COLOR = Color::ROYALBLUE;
constexpr Color HVAC_HOUSE_COLOR = Color::ROYALBLUE;
constexpr Color HVAC_GARAGE_COLOR = Color::DEEPSKYBLUE;
constexpr Color HVAC_BARN_COLOR = Color::LIGHTBLUE;
constexpr Color HVAC_COLOR = HVAC_HOUSE_COLOR;
constexpr Color EXPANDED_SUB_COLOR = Color::LIGHTSKYBLUE;
constexpr Color BLUE_TEXT_COLOR = Color::LIGHTSKYBLUE;
constexpr Color YESTERDAY_COLOR = Color::GRAY;

// ----------- Sketch & State
SketchConfig SKETCH_CONFIG = {
   .sketchName = SKETCH_NAME,
   .version = VERSION,
   .preferencesNamespace = PREFERENCES_NAMESPACE,
   .enableOTA = true,
   .enableRebooter = true,
};

ViewerSketch sketch(SKETCH_CONFIG);
Timer displayTimer(DISPLAY_UPDATE_MS);
Timer chartSampleTimer(CHART_SAMPLE_MS);

///
/// <summary>
/// Display modes for the top (kW) section.
/// </summary>
///
enum class TopViewMode : uint8_t
{
   BARS = 0,
   TODAY_HISTORY = 2,
};

///
/// <summary>
/// Display unit modes for power and daily energy readouts.
/// </summary>
///
enum class DisplayUnit : uint8_t
{
   KW = 0,
   COST = 1,
};

///
/// <summary>
/// Display unit modes for the expanded Details bar view.
/// </summary>
///
enum class ExpandedUnit : uint8_t
{
   KWH = 0,
   COST = 1,
   PERCENT = 2,
};

constexpr uint8_t NUM_EXPANDED_UNITS = 3;

///
/// <summary>
/// Metric modes for the expanded Details bar view (Today daily energy vs. live Power).
/// </summary>
///
enum class ExpandedMetric : uint8_t
{
   TODAY = 0,
   NOW = 1,
};

///
/// <summary>
/// Holds the latest solar production, whole-home consumption, and HVAC power and daily
/// energy readings received from telemetry.
/// </summary>
///
struct SolarReadings
{
   float productionKw = NAN;
   float productionTodayKwh = NAN;
   float productionYesterdayKwh = NAN;
   float consumptionKw = NAN;
   float consumptionTodayKwh = NAN;
   float consumptionYesterdayKwh = NAN;
   float hvacKw = NAN;
   float hvacTodayKwh = NAN;
   float hvacYesterdayKwh = NAN;
   float houseHvacKw = NAN;
   float houseHvacTodayKwh = NAN;
   float garageHvacKw = NAN;
   float garageHvacTodayKwh = NAN;
   float barnHvacKw = NAN;
   float barnHvacTodayKwh = NAN;

   ///
   /// <summary>
   /// Returns whether at least one telemetry metric has been received.
   /// </summary>
   /// <returns>True if any power or daily energy field is non-NaN; otherwise false.</returns>
   ///
   bool hasAnyReading() const
   {
      return !std::isnan(productionKw) ||
         !std::isnan(productionTodayKwh) ||
         !std::isnan(productionYesterdayKwh) ||
         !std::isnan(consumptionKw) ||
         !std::isnan(consumptionTodayKwh) ||
         !std::isnan(consumptionYesterdayKwh) ||
         !std::isnan(hvacKw) ||
         !std::isnan(hvacTodayKwh) ||
         !std::isnan(hvacYesterdayKwh) ||
         !std::isnan(houseHvacKw) ||
         !std::isnan(houseHvacTodayKwh) ||
         !std::isnan(garageHvacKw) ||
         !std::isnan(garageHvacTodayKwh) ||
         !std::isnan(barnHvacKw) ||
         !std::isnan(barnHvacTodayKwh);
   }
};

///
/// <summary>
/// Represents a dynamically tracked circuit received via the PowerHub "powerhub:shown"
/// tag filter, holding its building location, circuit name, and latest scaled reading
/// (kW for live Power topics, or kWh for DailyEnergy topics).
/// </summary>
///
struct TrackedCircuit
{
   std::string location;
   std::string item;
   float value = NAN;
};

SolarReadings latestReadings;
float netPowerKw = NAN;
float netEnergyKwh = NAN;
float netYesterdayEnergyKwh = NAN;
std::map<std::string, TrackedCircuit> powerCircuits;
std::map<std::string, TrackedCircuit> dailyCircuits;
std::map<std::string, TrackedCircuit> yesterdayCircuits;
bool readingsDirty = false;
TopViewMode topViewMode = TopViewMode::BARS;
bool showingExpandedToday = false;
ExpandedMetric expandedMetric = ExpandedMetric::TODAY;
DisplayUnit displayUnit = DisplayUnit::KW;
ExpandedUnit expandedUnit = ExpandedUnit::KWH;
DisplayUnit appliedMainUnit = DisplayUnit::KW;
bool mainFormatsApplied = false;
ExpandedUnit appliedExpandedUnit = ExpandedUnit::KWH;
ExpandedMetric appliedExpandedMetric = ExpandedMetric::TODAY;
bool expandedFormatsApplied = false;
float activeEnergyBarMax = DEFAULT_MAX_ENERGY_KWH;
float appliedExpandedEnergyBarMax = DEFAULT_MAX_ENERGY_KWH;
float ratePerKwh = DEFAULT_RATE_PER_KWH;
bool showingSettings = false;

void onTelemetryTopic(const std::string& topic, const TelemetryTopicMetadata& metadata);
void onTelemetryTopicSample(const std::string& topic, double value, int64_t dtMicros);
void onTelemetrySample(const TelemetryTopicMetadata& metadata, double value, int64_t dtMicros);
void onTelemetryTopicRemoved(const std::string& topic);

///
/// <summary>
/// Builds the structured telemetry metadata filters matching the active view, adding
/// Power and DailyEnergy filters tagged "powerhub:shown" plus YesterdayEnergy only
/// while the expanded Details view is displayed.
/// </summary>
/// <returns>Metadata filters for the active telemetry subscription.</returns>
///
std::vector<TelemetryTopicFilter> buildTelemetryFilters()
{
   std::vector<TelemetryTopicFilter> filters = {
      { .site = POWER_SITE, .item = SOLAR_ITEM, .group = TelemetryGroups::POWER },
      { .site = POWER_SITE, .item = TOTAL_ITEM, .group = TelemetryGroups::POWER },
      { .site = POWER_SITE, .item = HVAC_ITEM, .group = TelemetryGroups::POWER },
   };
   if (showingExpandedToday)
   {
      filters.push_back({
         .site = POWER_SITE,
         .group = TelemetryGroups::POWER,
         .quantity = TelemetryQuantities::POWER,
         .tag = POWERHUB_SHOWN_TAG,
      });
      filters.push_back({
         .site = POWER_SITE,
         .group = TelemetryGroups::POWER,
         .quantity = TelemetryQuantities::DAILY_ENERGY,
         .tag = POWERHUB_SHOWN_TAG,
      });
      filters.push_back({
         .site = POWER_SITE,
         .group = TelemetryGroups::POWER,
         .quantity = TelemetryQuantities::YESTERDAY_ENERGY,
      });
   }
   return filters;
}

///
/// <summary>
/// Handles telemetry WebSocket lifecycle events: configures topic, sample, and
/// topic-removal callbacks, clears tracked circuits on reconnect so server replay
/// rebuilds them cleanly, updates subscribed filters when toggling the expanded Details
/// view, and flags a full screen redraw if an error message overwrote the display.
/// </summary>
///
class SolarTelemetryHandler : public TelemetryViewerEventHandler
{
private:
   bool _configured = false;

public:
   ///
   /// <summary>
   /// Initializes a new instance of the SolarTelemetryHandler class.
   /// </summary>
   /// <param name="status">Status indicator updated by telemetry lifecycle events.</param>
   ///
   explicit SolarTelemetryHandler(IStatus* status) : TelemetryViewerEventHandler(status, &sketch.arduino) {}

   ///
   /// <summary>
   /// Updates the client's subscribed metadata filters to match the active view, adding
   /// "powerhub:shown" Power and DailyEnergy filters only while the Details view is active.
   /// </summary>
   /// <param name="client">Active telemetry subscriber client.</param>
   ///
   void syncFilters(TelemetrySubscriber* client)
   {
      ASSERT(client != nullptr);

      client->setFilters(buildTelemetryFilters());
   }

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
      client->onSample(TelemetryClient::SampleHandler(onTelemetryTopicSample));
      client->onSample(TelemetryClient::MetadataSampleHandler(onTelemetrySample));
      client->onTopicRemoval(TelemetryClient::TopicRemovalHandler(onTelemetryTopicRemoved));
   }

   void onConnected() override
   {
      TelemetryViewerEventHandler::onConnected();
      configure(sketch.getClient());
      powerCircuits.clear();
      dailyCircuits.clear();
      yesterdayCircuits.clear();
      readingsDirty = true;
   }

   void onError(const std::string& message) override
   {
      TelemetryViewerEventHandler::onError(message);
      needsFullRedraw = true;
   }
};

SolarTelemetryHandler telemetryHandler(sketch.getStatus());

///
/// <summary>
/// Off-screen sprite and draw-cache state for the top heading's right-aligned net
/// comparison ("today kWh [yesterday]" or "$today [$yesterday]"), drawing today's net in
/// its net-sign color and yesterday's value in gray without flicker or stale overhang.
/// </summary>
///
struct TitleNetState
{
   LGFX_Sprite sprite;
   bool spriteCreated = false;
   int16_t spriteWidth = 0;
   uint8_t spriteTextSize = 0;
   int16_t mainLeftX = 0;
   int16_t detailsLeftX = 0;
   int16_t rightX = 0;
   bool hasDrawn = false;
   uint32_t lastClearCount = 0;
   int16_t lastLeftX = INT16_MIN;
   std::string lastTodayText;
   std::string lastYesterdayText;
   Color lastTodayColor = Color::GRAY;

   explicit TitleNetState(LGFX* display) : sprite(display) {}
};

TitleNetState titleNet(&sketch.arduino.display);

std::array<DisplayValue, NUM_MULTI_BARS> nowBarValues = {
   DisplayValue(&sketch.arduino, Format("##.# kW"), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format("##.# kW"), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format("##.# kW"), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
};
DisplayValue nowNetBarValue(&sketch.arduino, Format("+##.# kW"), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT);

std::array<DisplayValue, NUM_MULTI_BARS> todayBarValues = {
   DisplayValue(&sketch.arduino, Format("###.# kWh"), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format("###.# kWh"), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format("###.# kWh"), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
};
DisplayValue todayNetBarValue(&sketch.arduino, Format("+###.# kWh"), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT);

std::array<DisplayValue, NUM_MULTI_BARS> todayBarYesterdayValues = {
   DisplayValue(&sketch.arduino, Format(YESTERDAY_NET_KWH_CHARS), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format(YESTERDAY_NET_KWH_CHARS), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format(YESTERDAY_NET_KWH_CHARS), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
};
DisplayValue todayNetBarYesterdayValue(&sketch.arduino, Format(YESTERDAY_NET_KWH_CHARS), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT);

constexpr std::array<const char*, NUM_MULTI_BARS> MULTI_BAR_LABELS = { "Solar", "Total", "HVAC" };
constexpr std::array<Color, NUM_MULTI_BARS> MULTI_BAR_COLORS = { SOLAR_COLOR, DELTA_NEGATIVE_COLOR, HVAC_COLOR };
constexpr std::array<Color, NUM_MULTI_BARS> MULTI_BAR_TEXT_COLORS = { SOLAR_COLOR, BLUE_TEXT_COLOR, BLUE_TEXT_COLOR };

std::array<DisplayValue, NUM_EXPANDED_BARS> expandedBarValues = {
   DisplayValue(&sketch.arduino, Format("###.# kWh"), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format("###.# kWh"), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format("###.# kWh"), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format("###.# kWh"), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format("###.# kWh"), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format("###.# kWh"), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format("###.# kWh"), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format("###.# kWh"), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format("###.# kWh"), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format("###.# kWh"), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format("###.# kWh"), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format("###.# kWh"), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format("###.# kWh"), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format("###.# kWh"), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
};

std::array<DisplayValue, NUM_EXPANDED_BARS> expandedBarYesterdayValues = {
   DisplayValue(&sketch.arduino, Format(YESTERDAY_KWH_CHARS), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format(YESTERDAY_KWH_CHARS), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format(YESTERDAY_KWH_CHARS), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format(YESTERDAY_KWH_CHARS), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format(YESTERDAY_KWH_CHARS), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format(YESTERDAY_KWH_CHARS), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format(YESTERDAY_KWH_CHARS), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format(YESTERDAY_KWH_CHARS), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format(YESTERDAY_KWH_CHARS), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format(YESTERDAY_KWH_CHARS), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format(YESTERDAY_KWH_CHARS), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format(YESTERDAY_KWH_CHARS), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format(YESTERDAY_KWH_CHARS), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
   DisplayValue(&sketch.arduino, Format(YESTERDAY_KWH_CHARS), TABLE_TEXT_SIZE, DisplayValue::Alignment::RIGHT),
};

Field nowUsageField(&sketch.arduino, "Usage", "##.# kW", TABLE_TEXT_SIZE);
Field nowSolarField(&sketch.arduino, "Solar", "##.# kW", TABLE_TEXT_SIZE);
Field nowNetField(&sketch.arduino, "Net", "+##.# kW", TABLE_TEXT_SIZE);
FieldRow nowSummaryRow(&nowUsageField, &nowSolarField, &nowNetField, Color::GRAY);

///
/// <summary>
/// Holds the laid-out bar widgets and row Y coordinates for a 4-row horizontal bar
/// section (three component bars for Solar, Total, and HVAC plus a center-zero Net bar).
/// </summary>
///
struct MultiBarLayout
{
   std::array<Bar*, NUM_MULTI_BARS> bars = {};
   StackedHorizontalBar* hvacBar = nullptr;
   std::array<int16_t, NUM_MULTI_BARS> barTextY = {};
   CenterZeroHorizontalBar* netBar = nullptr;
   int16_t netBarTextY = 0;
   bool showYesterday = false;
};

///
/// <summary>
/// Holds the laid-out bar widgets, row coordinates, and cached dynamic circuit labels
/// for the full-screen 14-row Details bar chart.
/// </summary>
///
struct ExpandedBarLayout
{
   std::array<HorizontalBar*, NUM_EXPANDED_BARS> bars = {};
   std::array<int16_t, NUM_EXPANDED_BARS> barBandY = {};
   std::array<int16_t, NUM_EXPANDED_BARS> barTextY = {};
   std::array<std::string, NUM_EXPANDED_BARS> drawnLabels = {};
   int16_t labelLeftX = 0;
   int16_t labelWidth = 0;
   uint8_t maxLabelChars = EXPANDED_LABEL_CHARS_LARGE;
   int16_t barLeftX = 0;
   int16_t barWidth = 0;
   int16_t todayBarWidth = 0;
   int16_t nowBarWidth = 0;
   int16_t mainBandHeight = 0;
   int16_t mainBarHeight = 0;
   int16_t subBandHeight = 0;
   int16_t subBarHeight = 0;
   int16_t valuesLeftX = 0;
   int16_t todayValuesLeftX = 0;
   int16_t nowValuesLeftX = 0;
   int16_t contentRightX = 0;
   int16_t rowStepPx = 0;
   int16_t scrollbarX = 0;
   int16_t scrollbarTopY = 0;
   int16_t scrollbarHeight = 0;
   size_t lastScrollTotal = SIZE_MAX;
   size_t lastScrollOffset = SIZE_MAX;
   int16_t groupDividerY = -1;
   bool showYesterday = false;
};

///
/// <summary>
/// Tracks touch-down and vertical drag scrolling state for the full-screen Details view
/// so vertical drags scroll the circuit list while short taps toggle Today/Now or units.
/// </summary>
///
struct ExpandedTouchState
{
   bool active = false;
   bool dragging = false;
   bool tapEligible = false;
   bool wasTouching = false;
   Point16 startPoint;
   int16_t anchorY = 0;
};

///
/// <summary>
/// Stores a single column of the 24-hour Today (kW) chart as average power in hundredths
/// of a kW (or EMPTY_HUNDREDTHS_KW when the column has not yet been recorded today).
/// </summary>
///
struct TodayChartSample
{
   uint16_t prodHundredthsKw = EMPTY_HUNDREDTHS_KW;
   uint16_t consHundredthsKw = EMPTY_HUNDREDTHS_KW;
};

MultiBarLayout nowMultiBar;
MultiBarLayout todayMultiBar;
ExpandedBarLayout expandedBarLayout;
size_t expandedScrollOffset = 0;
size_t expandedMaxScrollOffset = 0;
ExpandedTouchState expandedTouch;
MovingBarChart* todayChart = nullptr;
std::array<TodayChartSample, MAX_TODAY_CHART_COLS> todayChartSamples;

Rect16 todayChartRect;
Rect16 nowSectionRect;
Rect16 todaySectionRect;
Rect16 expandedSectionRect;
Rect16 titleTouchRect;
Rect16 nowTouchRect;
Rect16 todayTouchRect;
int16_t multiBarValuesLeftX = 0;
int16_t todayMultiBarValuesLeftX = 0;
int16_t nowSummaryRowY = 0;
int16_t headingColWidth = 0;
int16_t contentLeftX = 0;
uint8_t sectionTextSize = TABLE_TEXT_SIZE;
int16_t chartLabelRightX = 0;
int32_t todayChartDayId = -1;
bool isLargeDisplay = false;
#ifdef ARDUINO_TOUCH_SUPPORTED
Rect16 gearTouchRect;
int16_t gearCenterX = 0;
int16_t gearCenterY = 0;
int16_t gearRadius = 12;
Rect16 rateBoxRect;
Rect16 okBoxRect;
uint8_t settingsButtonTextSize = TABLE_TEXT_SIZE;
#endif
Timer todayPersistTimer(TODAY_CHART_PERSIST_S * 1000UL);
int32_t todayActiveCol = -1;
float todayColProdSum = 0.0f;
float todayColConsSum = 0.0f;
uint32_t todayColSamples = 0;
bool todayChartPrefsDirty = false;

///
/// <summary>
/// Converts a kW or kWh value into the currently selected display unit ($/hr or $ when
/// DisplayUnit::COST is active, or unchanged when DisplayUnit::KW is active).
/// </summary>
/// <param name="value">Input power in kW or energy in kWh (or NAN).</param>
/// <returns>Scaled display value in the active unit (preserving NAN).</returns>
///
float toDisplayValue(float value)
{
   return (displayUnit == DisplayUnit::COST) ? (value * ratePerKwh) : value;
}

///
/// <summary>
/// Computes the signed Net display value from solar production and consumption so that
/// displayed Solar minus displayed Total matches displayed Net without rounding drift.
/// </summary>
/// <param name="prodRaw">Solar production in kW or kWh.</param>
/// <param name="consRaw">Total consumption in kW or kWh.</param>
/// <param name="fallbackNetRaw">Fallback signed net value in kW or kWh if either input is NAN.</param>
/// <returns>Signed net value in the active display unit.</returns>
///
float computeDisplayNet(float prodRaw, float consRaw, float fallbackNetRaw)
{
   if (!std::isnan(prodRaw) && !std::isnan(consRaw))
   {
      if (displayUnit == DisplayUnit::COST)
      {
         float roundedProd = std::round(prodRaw * ratePerKwh * 100.0f) / 100.0f;
         float roundedCons = std::round(consRaw * ratePerKwh * 100.0f) / 100.0f;
         return roundedProd - roundedCons;
      }

      float roundedProd = std::round(prodRaw * 10.0f) / 10.0f;
      float roundedCons = std::round(consRaw * 10.0f) / 10.0f;
      return roundedProd - roundedCons;
   }

   return toDisplayValue(fallbackNetRaw);
}

///
/// <summary>
/// Computes today's signed net energy or cost (positive when solar production exceeds
/// total consumption) in the requested unit without rounding drift relative to displayed
/// Solar and Total values.
/// </summary>
/// <param name="useCost">True for dollars ($), false for energy (kWh).</param>
/// <returns>Today's signed net value in the requested unit, or NAN if unavailable.</returns>
///
float computeTodayNet(bool useCost)
{
   if (!std::isnan(latestReadings.productionTodayKwh) && !std::isnan(latestReadings.consumptionTodayKwh))
   {
      if (useCost)
      {
         float roundedProd = std::round(latestReadings.productionTodayKwh * ratePerKwh * 100.0f) / 100.0f;
         float roundedCons = std::round(latestReadings.consumptionTodayKwh * ratePerKwh * 100.0f) / 100.0f;
         return roundedProd - roundedCons;
      }

      float roundedProd = std::round(latestReadings.productionTodayKwh * 10.0f) / 10.0f;
      float roundedCons = std::round(latestReadings.consumptionTodayKwh * 10.0f) / 10.0f;
      return roundedProd - roundedCons;
   }

   if (std::isnan(netEnergyKwh))
   {
      return NAN;
   }

   return useCost ? (netEnergyKwh * ratePerKwh) : netEnergyKwh;
}

///
/// <summary>
/// Computes yesterday's signed net energy or cost at the current time of day (positive
/// when solar production exceeded total consumption), matching computeTodayNet() rounding
/// discipline.
/// </summary>
/// <param name="useCost">True for dollars ($), false for energy (kWh).</param>
/// <returns>Yesterday's signed net value in the requested unit, or NAN if unavailable.</returns>
///
float computeYesterdayNet(bool useCost)
{
   if (!std::isnan(latestReadings.productionYesterdayKwh) && !std::isnan(latestReadings.consumptionYesterdayKwh))
   {
      if (useCost)
      {
         float roundedProd = std::round(latestReadings.productionYesterdayKwh * ratePerKwh * 100.0f) / 100.0f;
         float roundedCons = std::round(latestReadings.consumptionYesterdayKwh * ratePerKwh * 100.0f) / 100.0f;
         return roundedProd - roundedCons;
      }

      float roundedProd = std::round(latestReadings.productionYesterdayKwh * 10.0f) / 10.0f;
      float roundedCons = std::round(latestReadings.consumptionYesterdayKwh * 10.0f) / 10.0f;
      return roundedProd - roundedCons;
   }

   return NAN;
}

///
/// <summary>
/// Formats a non-negative net magnitude for the top heading with no leading padding
/// (e.g. "$12.34" when useCost is true, or "42.5" when false), or returns "---" when NAN.
/// </summary>
/// <param name="value">Magnitude in the active unit, or NAN.</param>
/// <param name="useCost">True to format as currency ("$###.##"), false as energy ("###.#").</param>
/// <returns>Trimmed formatted value string without trailing unit suffix.</returns>
///
std::string formatTitleValue(float value, bool useCost)
{
   if (std::isnan(value))
   {
      return "---";
   }

   const Format fmt = useCost ? Format("$###.##") : Format("###.#");
   std::string formatted = fmt.toString(std::fabs(value));
   size_t start = formatted.find_first_not_of(' ');
   if (start == std::string::npos)
   {
      return "---";
   }
   size_t end = formatted.find_last_not_of(' ');
   return formatted.substr(start, end - start + 1);
}

///
/// <summary>
/// Formats a yesterday comparison value in brackets for the active display unit (e.g.
/// "[14.2]", "[-45.3]", "[$3.41]", "[-$10.87]"), returning an empty string when the value
/// is NAN so unavailable readings stay blank.
/// </summary>
/// <param name="displayValue">Yesterday value already converted to the active display unit (kWh or $).</param>
/// <param name="isNet">True to include an explicit leading '+'/'-' sign for signed Net values.</param>
/// <returns>Trimmed bracketed string, or empty string if displayValue is NAN.</returns>
///
std::string formatBracketedYesterday(float displayValue, bool isNet)
{
   if (std::isnan(displayValue))
   {
      return "";
   }

   const bool useCost = (displayUnit == DisplayUnit::COST);
   const Format fmt = useCost
      ? (isNet ? Format("+$###.##") : Format("$###.##"))
      : (isNet ? Format("+###.#") : Format("###.#"));
   std::string formatted = fmt.toString(displayValue);
   size_t start = formatted.find_first_not_of(' ');
   if (start == std::string::npos)
   {
      return "";
   }
   size_t end = formatted.find_last_not_of(' ');
   return "[" + formatted.substr(start, end - start + 1) + "]";
}

///
/// <summary>
/// Formats a yesterday energy value for the expanded Details view enclosed in square
/// brackets using the active expandedUnit (kWh, $, or % of yesterday's total), or returns
/// an empty string if the value is unavailable.
/// </summary>
/// <param name="yesterdayKwh">Yesterday's cumulative energy reading in kWh (or NAN).</param>
/// <param name="yesterdayTotalKwh">Yesterday's total home consumption in kWh for percent mode (or NAN).</param>
/// <returns>Trimmed bracketed string such as "[45.2]", "[$10.85]", or "[38.5%]", or empty string.</returns>
///
std::string formatExpandedYesterday(float yesterdayKwh, float yesterdayTotalKwh)
{
   if (std::isnan(yesterdayKwh))
   {
      return "";
   }

   float displayValue = yesterdayKwh;
   if (expandedUnit == ExpandedUnit::COST)
   {
      displayValue = yesterdayKwh * ratePerKwh;
   }
   else if (expandedUnit == ExpandedUnit::PERCENT)
   {
      if (std::isnan(yesterdayTotalKwh) || yesterdayTotalKwh <= 0.0f)
      {
         return "";
      }
      displayValue = yesterdayKwh / yesterdayTotalKwh * 100.0f;
   }

   const Format fmt = (expandedUnit == ExpandedUnit::COST)
      ? Format("$###.##")
      : ((expandedUnit == ExpandedUnit::PERCENT) ? Format("###.#%") : Format("###.#"));
   std::string formatted = fmt.toString(displayValue);
   size_t start = formatted.find_first_not_of(' ');
   if (start == std::string::npos)
   {
      return "";
   }
   size_t end = formatted.find_last_not_of(' ');
   return "[" + formatted.substr(start, end - start + 1) + "]";
}

///
/// <summary>
/// Invalidates the cached top-heading net dollar sprite so the next drawTitleNet() repaints.
/// </summary>
///
void invalidateTitleNet()
{
   titleNet.hasDrawn = false;
}

///
/// <summary>
/// Selects the display color for a signed net value: green when solar production exceeds
/// usage (at or above the displayed rounding threshold), and orange otherwise.
/// </summary>
/// <param name="netValue">Signed net value in the active display unit (or NAN).</param>
/// <param name="useCostPrecision">True for two-decimal currency formatting, false for one-decimal kW/kWh formatting.</param>
/// <returns>NET_POSITIVE_COLOR for net production, or NET_NEGATIVE_COLOR for net usage.</returns>
///
Color getNetValueColor(float netValue, bool useCostPrecision)
{
   float positiveThreshold = useCostPrecision ? 0.005f : 0.05f;
   return (netValue >= positiveThreshold) ? NET_POSITIVE_COLOR : NET_NEGATIVE_COLOR;
}

///
/// <summary>
/// Updates and renders today's net value alongside yesterday's net value at the current
/// time in the top heading bar using the active table units ("today kWh [yesterday]" or
/// "$today [$yesterday]") without signs, coloring today's value green for net production
/// or orange for net usage and yesterday's bracketed value in gray.
/// </summary>
///
void drawTitleNet()
{
   int16_t areaLeftX = showingExpandedToday ? titleNet.detailsLeftX : titleNet.mainLeftX;
   int16_t availWidth = max<int16_t>(0, static_cast<int16_t>(titleNet.rightX - areaLeftX));
   int16_t titleHeight = sketch.arduino.charH(HEADING_TEXT_SIZE);
   if (availWidth <= 0 || titleHeight <= 0)
   {
      return;
   }

   const bool useCost = showingExpandedToday
      ? (expandedUnit != ExpandedUnit::KWH)
      : (displayUnit == DisplayUnit::COST);
   const bool showLiveNet = showingExpandedToday && (expandedMetric == ExpandedMetric::NOW);

   std::string todayText;
   std::string yesterdayText;
   Color todayColor = Color::GRAY;

   if (showLiveNet)
   {
      float liveNet = std::isnan(netPowerKw) ? NAN : (useCost ? (netPowerKw * ratePerKwh) : netPowerKw);
      todayText = formatTitleValue(liveNet, useCost);
      if (useCost)
      {
         if (!std::isnan(liveNet))
         {
            todayText += "/hr";
         }
      }
      else
      {
         todayText += " kW";
      }
      todayColor = std::isnan(liveNet)
         ? Color::GRAY
         : getNetValueColor(liveNet, useCost);
   }
   else
   {
      float todayNet = computeTodayNet(useCost);
      float yesterdayNet = computeYesterdayNet(useCost);

      todayText = formatTitleValue(todayNet, useCost);
      if (!useCost)
      {
         todayText += " kWh";
      }
      todayColor = std::isnan(todayNet)
         ? Color::GRAY
         : getNetValueColor(todayNet, useCost);

      if (!std::isnan(yesterdayNet))
      {
         yesterdayText = "[" + formatTitleValue(yesterdayNet, useCost) + "]";
      }
   }

   // Reference width for "$99.99 [$99.99]" / "99.9 kWh [99.9]" (15 chars) keeps font size steady.
   constexpr size_t REF_COMBINED_CHARS = 15;
   uint8_t chosenSize = TABLE_TEXT_SIZE;
   bool includeYesterday = !yesterdayText.empty();
   if (includeYesterday)
   {
      size_t combinedChars = todayText.length() + 1 + yesterdayText.length();
      size_t targetChars = max(REF_COMBINED_CHARS, combinedChars);
      bool fitsCombined = false;
      for (uint8_t sz = HEADING_TEXT_SIZE; sz >= TABLE_TEXT_SIZE; sz--)
      {
         if (static_cast<int16_t>(targetChars) * sketch.arduino.charW(sz) <= availWidth)
         {
            chosenSize = sz;
            fitsCombined = true;
            break;
         }
         if (sz == TABLE_TEXT_SIZE)
         {
            break;
         }
      }
      if (!fitsCombined)
      {
         if (static_cast<int16_t>(combinedChars) * sketch.arduino.charW(TABLE_TEXT_SIZE) <= availWidth)
         {
            chosenSize = TABLE_TEXT_SIZE;
         }
         else
         {
            includeYesterday = false;
            yesterdayText.clear();
         }
      }
   }

   if (!includeYesterday)
   {
      chosenSize = TABLE_TEXT_SIZE;
      for (uint8_t sz = HEADING_TEXT_SIZE; sz >= TABLE_TEXT_SIZE; sz--)
      {
         if (static_cast<int16_t>(todayText.length()) * sketch.arduino.charW(sz) <= availWidth)
         {
            chosenSize = sz;
            break;
         }
         if (sz == TABLE_TEXT_SIZE)
         {
            break;
         }
      }
   }

   if (titleNet.hasDrawn &&
      sketch.arduino.clearCount() == titleNet.lastClearCount &&
      areaLeftX == titleNet.lastLeftX &&
      chosenSize == titleNet.spriteTextSize &&
      availWidth == titleNet.spriteWidth &&
      todayText == titleNet.lastTodayText &&
      yesterdayText == titleNet.lastYesterdayText &&
      todayColor == titleNet.lastTodayColor)
   {
      return;
   }

   if (!titleNet.spriteCreated || titleNet.spriteWidth != availWidth || titleNet.spriteTextSize != chosenSize)
   {
      if (titleNet.spriteCreated)
      {
         titleNet.sprite.unloadFont();
         titleNet.sprite.deleteSprite();
         titleNet.spriteCreated = false;
      }
      sketch.arduino.createSprite(titleNet.sprite, availWidth, titleHeight, chosenSize);
      titleNet.spriteCreated = true;
      titleNet.spriteWidth = availWidth;
      titleNet.spriteTextSize = chosenSize;
   }

   int16_t todayW = static_cast<int16_t>(titleNet.sprite.textWidth(todayText.c_str()));
   int16_t spaceW = includeYesterday ? static_cast<int16_t>(titleNet.sprite.textWidth(" ")) : 0;
   int16_t yestW = includeYesterday ? static_cast<int16_t>(titleNet.sprite.textWidth(yesterdayText.c_str())) : 0;
   int16_t totalW = todayW + spaceW + yestW;
   int16_t textX = max<int16_t>(0, static_cast<int16_t>(availWidth - totalW));
   int16_t textY = max<int16_t>(0, static_cast<int16_t>((titleHeight - sketch.arduino.charH(chosenSize)) / 2));

   titleNet.sprite.fillScreen(static_cast<uint16_t>(Color::BLACK));
   titleNet.sprite.setTextColor(static_cast<uint16_t>(todayColor), static_cast<uint16_t>(Color::BLACK));
   titleNet.sprite.setCursor(textX, textY);
   titleNet.sprite.print(todayText.c_str());

   if (includeYesterday)
   {
      titleNet.sprite.setTextColor(static_cast<uint16_t>(YESTERDAY_COLOR), static_cast<uint16_t>(Color::BLACK));
      titleNet.sprite.setCursor(textX + todayW + spaceW, textY);
      titleNet.sprite.print(yesterdayText.c_str());
   }

   titleNet.sprite.pushSprite(areaLeftX, 0);

   titleNet.hasDrawn = true;
   titleNet.lastClearCount = sketch.arduino.clearCount();
   titleNet.lastLeftX = areaLeftX;
   titleNet.lastTodayText = todayText;
   titleNet.lastYesterdayText = yesterdayText;
   titleNet.lastTodayColor = todayColor;
}

///
/// <summary>
/// Formats a full-scale chart or breakdown axis maximum concisely (integer when >= 10 or
/// effectively whole, otherwise one decimal place) so labels stay within 3 characters.
/// </summary>
/// <param name="maxValue">Full-scale magnitude in the active display unit.</param>
/// <returns>Formatted axis label string.</returns>
///
std::string formatAxisMaxLabel(float maxValue)
{
   std::ostringstream out;
   out << std::fixed;
   float roundedInt = std::round(maxValue);
   if (roundedInt >= 10.0f || std::fabs(maxValue - roundedInt) < 0.05f)
   {
      out.precision(0);
      out << roundedInt;
   }
   else
   {
      out.precision(1);
      out << maxValue;
   }
   return out.str();
}

///
/// <summary>
/// Formats an electricity rate in $/kWh with at least 2 decimal places while preserving up
/// to 4 decimal places for sub-cent tariffs (e.g. 0.24 -> "0.24", 0.245 -> "0.245").
/// </summary>
/// <param name="rate">Electricity rate in dollars per kWh.</param>
/// <returns>Formatted numeric rate string without currency symbol or unit suffix.</returns>
///
std::string formatRateValue(float rate)
{
   std::ostringstream out;
   out << std::fixed;
   out.precision(4);
   out << rate;
   std::string s = out.str();
   size_t dotPos = s.find('.');
   if (dotPos != std::string::npos)
   {
      while (s.length() > dotPos + 3 && s.back() == '0')
      {
         s.pop_back();
      }
   }
   return s;
}

///
/// <summary>
/// Updates and renders a 4-row horizontal bar section (Solar, Total, and HVAC component
/// bars plus a center-zero Net bar) and its right-aligned numeric readouts (plus optional
/// bracketed yesterday-at-current-time readouts for the Today section).
/// </summary>
/// <param name="layout">Laid-out multi-bar widgets and row coordinates.</param>
/// <param name="values">Three right-aligned DisplayValue widgets for Solar, Total, and HVAC.</param>
/// <param name="netValueWidget">Right-aligned DisplayValue widget for the signed Net readout.</param>
/// <param name="netValue">Signed net value in kW or kWh (positive when Solar exceeds Usage).</param>
/// <param name="solarValue">Solar production magnitude in kW or kWh.</param>
/// <param name="totalValue">Total consumption magnitude in kW or kWh.</param>
/// <param name="hvacValue">Combined HVAC consumption magnitude in kW or kWh.</param>
/// <param name="houseHvacValue">House HVAC consumption magnitude in kW or kWh.</param>
/// <param name="garageHvacValue">Garage HVAC consumption magnitude in kW or kWh.</param>
/// <param name="barnHvacValue">Barn HVAC consumption magnitude in kW or kWh.</param>
///
void drawMultiBarDynamic(
   const MultiBarLayout& layout,
   std::array<DisplayValue, NUM_MULTI_BARS>* values,
   DisplayValue* netValueWidget,
   float netValue,
   float solarValue,
   float totalValue,
   float hvacValue,
   float houseHvacValue,
   float garageHvacValue,
   float barnHvacValue,
   std::array<DisplayValue, NUM_MULTI_BARS>* yesterdayValues = nullptr,
   DisplayValue* netYesterdayWidget = nullptr,
   float netYesterdayValue = NAN,
   float solarYesterdayValue = NAN,
   float totalYesterdayValue = NAN,
   float hvacYesterdayValue = NAN)
{
   ASSERT(values != nullptr);
   ASSERT(netValueWidget != nullptr);
   ASSERT(layout.netBar != nullptr);
   ASSERT(layout.hvacBar != nullptr);

   const std::array<float, NUM_MULTI_BARS> barValues = {
      solarValue,
      totalValue,
      hvacValue,
   };
   const std::array<float, NUM_MULTI_BARS> yestBarValues = {
      solarYesterdayValue,
      totalYesterdayValue,
      hvacYesterdayValue,
   };
   const bool drawYesterday = layout.showYesterday && yesterdayValues != nullptr && netYesterdayWidget != nullptr;

   for (uint8_t i = 0; i < NUM_MULTI_BARS; i++)
   {
      ASSERT(layout.bars[i] != nullptr);

      float v = barValues[i];
      if (i == MULTI_BAR_HVAC_ROW)
      {
         bool hasBuildingBreakdown = !std::isnan(houseHvacValue) || !std::isnan(garageHvacValue) || !std::isnan(barnHvacValue);
         if (hasBuildingBreakdown)
         {
            layout.hvacBar->setSegments({
               { std::isnan(houseHvacValue) ? 0.0f : houseHvacValue, HVAC_HOUSE_COLOR },
               { std::isnan(garageHvacValue) ? 0.0f : garageHvacValue, HVAC_GARAGE_COLOR },
               { std::isnan(barnHvacValue) ? 0.0f : barnHvacValue, HVAC_BARN_COLOR },
            });
         }
         else
         {
            layout.hvacBar->setSegments({
               { std::isnan(v) ? 0.0f : v, HVAC_HOUSE_COLOR },
            });
         }
         layout.hvacBar->draw(&sketch.arduino.display);
      }
      else
      {
         layout.bars[i]->set(std::isnan(v) ? 0.0f : v);
         layout.bars[i]->draw(&sketch.arduino.display);
      }
      (*values)[i].draw(toDisplayValue(v), MULTI_BAR_TEXT_COLORS[i]);
      if (drawYesterday)
      {
         std::string yestText = formatBracketedYesterday(toDisplayValue(yestBarValues[i]), false);
         (*yesterdayValues)[i].draw(yestText, YESTERDAY_COLOR);
      }
   }

   layout.netBar->set(std::isnan(netValue) ? 0.0f : netValue);
   layout.netBar->draw(&sketch.arduino.display);
   float displayNet = computeDisplayNet(solarValue, totalValue, netValue);
   netValueWidget->draw(displayNet, getNetValueColor(displayNet, displayUnit == DisplayUnit::COST));
   if (drawYesterday)
   {
      float displayYestNet = computeDisplayNet(solarYesterdayValue, totalYesterdayValue, netYesterdayValue);
      std::string yestNetText = formatBracketedYesterday(displayYestNet, true);
      netYesterdayWidget->draw(yestNetText, YESTERDAY_COLOR);
   }
}

///
/// <summary>
/// Updates and renders the dynamic widgets for the active top (kW or $/hr) section mode.
/// </summary>
///
void drawNowDynamic()
{
   if (topViewMode == TopViewMode::BARS)
   {
      drawMultiBarDynamic(
         nowMultiBar,
         &nowBarValues,
         &nowNetBarValue,
         netPowerKw,
         latestReadings.productionKw,
         latestReadings.consumptionKw,
         latestReadings.hvacKw,
         latestReadings.houseHvacKw,
         latestReadings.garageHvacKw,
         latestReadings.barnHvacKw);
   }
   else
   {
      float displayNet = computeDisplayNet(latestReadings.productionKw, latestReadings.consumptionKw, netPowerKw);
      nowSummaryRow.draw(
         toDisplayValue(latestReadings.consumptionKw),
         BLUE_TEXT_COLOR,
         toDisplayValue(latestReadings.productionKw),
         DELTA_POSITIVE_COLOR,
         displayNet,
         getNetValueColor(displayNet, displayUnit == DisplayUnit::COST));
   }
}

///
/// <summary>
/// Updates the active full-scale energy bar maximum between DEFAULT_MAX_ENERGY_KWH (100 kWh)
/// and MAX_ENERGY_KWH (200 kWh) once any Today bar value reaches 100 kWh, keeping all Today
/// bar charts (MultiBar and Details) synchronized.
/// </summary>
/// <param name="extraMaxValue">Optional additional Today energy value (e.g. from Details rows) to include.</param>
///
void updateEnergyBarScale(float extraMaxValue = 0.0f)
{
   const std::array<float, 5> candidates = {
      latestReadings.productionTodayKwh,
      latestReadings.consumptionTodayKwh,
      latestReadings.hvacTodayKwh,
      std::fabs(netEnergyKwh),
      extraMaxValue,
   };

   float peak = 0.0f;
   for (float value : candidates)
   {
      if (std::isfinite(value) && value > peak)
      {
         peak = value;
      }
   }

   float desiredMax = (peak >= DEFAULT_MAX_ENERGY_KWH) ? MAX_ENERGY_KWH : DEFAULT_MAX_ENERGY_KWH;
   if (desiredMax == activeEnergyBarMax)
   {
      return;
   }

   activeEnergyBarMax = desiredMax;
   RangeF componentRange(0.0f, activeEnergyBarMax);
   RangeF netRange(-activeEnergyBarMax, activeEnergyBarMax);

   for (uint8_t i = 0; i < NUM_MULTI_BARS; i++)
   {
      if (todayMultiBar.bars[i] != nullptr)
      {
         todayMultiBar.bars[i]->setRange(componentRange);
      }
   }
   if (todayMultiBar.netBar != nullptr)
   {
      todayMultiBar.netBar->setRange(netRange);
   }

   if (expandedMetric == ExpandedMetric::TODAY)
   {
      for (uint8_t i = 0; i < NUM_EXPANDED_BARS; i++)
      {
         if (expandedBarLayout.bars[i] != nullptr)
         {
            expandedBarLayout.bars[i]->setRange(componentRange);
         }
      }
      appliedExpandedEnergyBarMax = activeEnergyBarMax;
   }
}

///
/// <summary>
/// Updates and renders the dynamic widgets for the bottom (kWh or $) section.
/// </summary>
///
void drawTodayDynamic()
{
   updateEnergyBarScale();

   drawMultiBarDynamic(
      todayMultiBar,
      &todayBarValues,
      &todayNetBarValue,
      netEnergyKwh,
      latestReadings.productionTodayKwh,
      latestReadings.consumptionTodayKwh,
      latestReadings.hvacTodayKwh,
      latestReadings.houseHvacTodayKwh,
      latestReadings.garageHvacTodayKwh,
      latestReadings.barnHvacTodayKwh,
      &todayBarYesterdayValues,
      &todayNetBarYesterdayValue,
      netYesterdayEnergyKwh,
      latestReadings.productionYesterdayKwh,
      latestReadings.consumptionYesterdayKwh,
      latestReadings.hvacYesterdayKwh);
}

///
/// <summary>
/// Returns whether a equals b using an ASCII case-insensitive comparison.
/// </summary>
/// <param name="a">First string to compare.</param>
/// <param name="b">Null-terminated string to compare against.</param>
/// <returns>True if the two strings match ignoring ASCII case; otherwise false.</returns>
///
bool equalsIgnoreCase(const std::string& a, const char* b)
{
   ASSERT(b != nullptr);

   size_t bLen = strlen(b);
   if (a.size() != bLen)
   {
      return false;
   }

   for (size_t i = 0; i < bLen; i++)
   {
      unsigned char ac = static_cast<unsigned char>(a[i]);
      unsigned char bc = static_cast<unsigned char>(b[i]);
      if (std::tolower(ac) != std::tolower(bc))
      {
         return false;
      }
   }
   return true;
}

///
/// <summary>
/// Truncates a circuit label so it fits within maxChars characters in the expanded bar
/// chart's left label column without overflowing into the bars.
/// </summary>
/// <param name="label">Original circuit label.</param>
/// <param name="maxChars">Maximum visible characters.</param>
/// <returns>Truncated label string.</returns>
///
std::string truncateExpandedLabel(const std::string& label, uint8_t maxChars)
{
   if (label.size() <= maxChars)
   {
      return label;
   }
   return label.substr(0, maxChars);
}

///
/// <summary>
/// Updates the label text for a single dynamic circuit row in the expanded Details bar
/// chart if it changed since the last draw. The main item name renders in white and any
/// parenthesized location suffix (e.g. " (Garage)") renders in gray. All labels align
/// flush-left.
/// </summary>
/// <param name="rowIndex">Expanded bar row index (dynamic rows 3..13).</param>
/// <param name="label">Display label text, or empty if the row is unused.</param>
///
void updateExpandedRowLabel(uint8_t rowIndex, const std::string& label)
{
   if (expandedBarLayout.drawnLabels[rowIndex] == label)
   {
      return;
   }

   expandedBarLayout.drawnLabels[rowIndex] = label;
   int16_t rowHeight = sketch.arduino.charH(TABLE_TEXT_SIZE);

   sketch.arduino.display.fillRect(
      expandedBarLayout.labelLeftX,
      expandedBarLayout.barTextY[rowIndex],
      expandedBarLayout.labelWidth,
      rowHeight,
      static_cast<uint16_t>(Color::BLACK));

   if (label.empty())
   {
      return;
   }

   sketch.arduino.setTextSize(TABLE_TEXT_SIZE);
   std::string displayLabel = truncateExpandedLabel(label, expandedBarLayout.maxLabelChars);
   sketch.arduino.setCursor(expandedBarLayout.labelLeftX, expandedBarLayout.barTextY[rowIndex]);

   size_t parenPos = displayLabel.find(" (");
   if (parenPos != std::string::npos)
   {
      sketch.arduino.print(displayLabel.substr(0, parenPos).c_str(), Color::WHITE);
      sketch.arduino.print(displayLabel.substr(parenPos).c_str(), Color::GRAY);
   }
   else
   {
      sketch.arduino.print(displayLabel.c_str(), Color::WHITE);
   }
}

///
/// <summary>
/// Draws or clears the right-edge vertical scrollbar for the expanded Details dynamic list
/// whenever the total item count or current scroll offset changes.
/// </summary>
/// <param name="totalItems">Total number of scrollable dynamic items.</param>
/// <param name="scrollOffset">Zero-based index of the first visible dynamic item.</param>
///
void drawExpandedScrollbar(size_t totalItems, size_t scrollOffset)
{
   if (expandedBarLayout.scrollbarHeight <= 0)
   {
      return;
   }

   if (expandedBarLayout.lastScrollTotal == totalItems &&
       expandedBarLayout.lastScrollOffset == scrollOffset)
   {
      return;
   }

   expandedBarLayout.lastScrollTotal = totalItems;
   expandedBarLayout.lastScrollOffset = scrollOffset;

   if (totalItems <= NUM_EXPANDED_DYNAMIC_ROWS)
   {
      sketch.arduino.display.fillRect(
         expandedBarLayout.scrollbarX,
         expandedBarLayout.scrollbarTopY,
         EXPANDED_SCROLLBAR_WIDTH_PX,
         expandedBarLayout.scrollbarHeight,
         static_cast<uint16_t>(Color::BLACK));
      return;
   }

   sketch.arduino.display.fillRect(
      expandedBarLayout.scrollbarX,
      expandedBarLayout.scrollbarTopY,
      EXPANDED_SCROLLBAR_WIDTH_PX,
      expandedBarLayout.scrollbarHeight,
      static_cast<uint16_t>(BAR_TRACK_COLOR));

   int16_t trackHeight = expandedBarLayout.scrollbarHeight;
   int16_t thumbHeight = max<int16_t>(
      EXPANDED_SCROLLBAR_MIN_THUMB_PX,
      static_cast<int16_t>((static_cast<int32_t>(trackHeight) * NUM_EXPANDED_DYNAMIC_ROWS) / static_cast<int32_t>(totalItems)));
   thumbHeight = min(thumbHeight, trackHeight);

   size_t maxOffset = totalItems - NUM_EXPANDED_DYNAMIC_ROWS;
   int16_t travel = trackHeight - thumbHeight;
   int16_t thumbOffset = (maxOffset > 0)
      ? static_cast<int16_t>((static_cast<int32_t>(travel) * static_cast<int32_t>(scrollOffset)) / static_cast<int32_t>(maxOffset))
      : 0;

   sketch.arduino.display.fillRect(
      expandedBarLayout.scrollbarX,
      expandedBarLayout.scrollbarTopY + thumbOffset,
      EXPANDED_SCROLLBAR_WIDTH_PX,
      thumbHeight,
      static_cast<uint16_t>(Color::GRAY));
}

///
/// <summary>
/// Looks up yesterday's energy reading (in kWh) for a dynamically tracked circuit by
/// case-insensitive location and item match, or returns NAN if none has been received.
/// </summary>
/// <param name="location">Circuit location name (e.g. "House", "Garage", "Barn").</param>
/// <param name="item">Circuit item name (e.g. "HVAC", "EV Charger").</param>
/// <returns>Yesterday's energy reading in kWh, or NAN if unavailable.</returns>
///
float findYesterdayCircuitKwh(const std::string& location, const std::string& item)
{
   for (const auto& entry : yesterdayCircuits)
   {
      if (equalsIgnoreCase(entry.second.location, location.c_str())
         && equalsIgnoreCase(entry.second.item, item.c_str()))
      {
         return entry.second.value;
      }
   }

   return NAN;
}

///
/// <summary>
/// Updates and renders all 14 rows of the full-screen Details bar chart: Solar, Total,
/// and HVAC pinned at the top, followed by a scrollable, globally sorted list of all
/// active individual circuits formatted as "Item (Location)" (main name in white,
/// parenthesized location in gray) for either Today (DailyEnergy, with bracketed
/// yesterday-at-current-time values) or live Now (Power).
/// </summary>
///
void drawExpandedTodayDynamic()
{
   struct ExpandedRowEntry
   {
      std::string label;
      float value = NAN;
      float yesterdayKwh = NAN;
      Color color = EXPANDED_SUB_COLOR;
   };

   const bool isNow = (expandedMetric == ExpandedMetric::NOW);
   const bool drawYesterday = !isNow && expandedBarLayout.showYesterday;
   const std::map<std::string, TrackedCircuit>& activeCircuits = isNow ? powerCircuits : dailyCircuits;

   std::vector<ExpandedRowEntry> candidates;
   candidates.reserve(activeCircuits.size());

   for (const auto& kv : activeCircuits)
   {
      const TrackedCircuit& circuit = kv.second;
      if (circuit.item.empty() || !std::isfinite(circuit.value))
      {
         continue;
      }

      std::string label = circuit.location.empty()
         ? circuit.item
         : (circuit.item + " (" + circuit.location + ")");
      float yestKwh = drawYesterday ? findYesterdayCircuitKwh(circuit.location, circuit.item) : NAN;
      candidates.push_back({ label, circuit.value, yestKwh, EXPANDED_SUB_COLOR });
   }

   std::sort(
      candidates.begin(),
      candidates.end(),
      [](const ExpandedRowEntry& a, const ExpandedRowEntry& b)
      {
         bool aFinite = std::isfinite(a.value);
         bool bFinite = std::isfinite(b.value);
         if (aFinite != bFinite)
         {
            return aFinite;
         }
         if (aFinite && a.value != b.value)
         {
            return a.value > b.value;
         }
         return a.label < b.label;
      });

   std::array<ExpandedRowEntry, NUM_EXPANDED_BARS> rows;
   rows[EXPANDED_SOLAR_ROW] = {
      SOLAR_ITEM,
      isNow ? latestReadings.productionKw : latestReadings.productionTodayKwh,
      latestReadings.productionYesterdayKwh,
      SOLAR_COLOR
   };
   rows[EXPANDED_TOTAL_ROW] = {
      TOTAL_ITEM,
      isNow ? latestReadings.consumptionKw : latestReadings.consumptionTodayKwh,
      latestReadings.consumptionYesterdayKwh,
      BLUE_TEXT_COLOR
   };
   rows[EXPANDED_HVAC_ROW] = {
      HVAC_ITEM,
      isNow ? latestReadings.hvacKw : latestReadings.hvacTodayKwh,
      latestReadings.hvacYesterdayKwh,
      BLUE_TEXT_COLOR
   };

   size_t maxScrollOffset = (candidates.size() > NUM_EXPANDED_DYNAMIC_ROWS)
      ? (candidates.size() - NUM_EXPANDED_DYNAMIC_ROWS)
      : 0;
   expandedMaxScrollOffset = maxScrollOffset;
   if (expandedScrollOffset > maxScrollOffset)
   {
      expandedScrollOffset = maxScrollOffset;
   }

   size_t dynamicCount = min<size_t>(candidates.size() - expandedScrollOffset, NUM_EXPANDED_DYNAMIC_ROWS);
   for (size_t i = 0; i < dynamicCount; i++)
   {
      rows[EXPANDED_DYNAMIC_START + i] = candidates[expandedScrollOffset + i];
   }

   if (!isNow)
   {
      float maxRowValue = 0.0f;
      for (uint8_t i = 0; i < EXPANDED_DYNAMIC_START; i++)
      {
         if (std::isfinite(rows[i].value) && rows[i].value > maxRowValue)
         {
            maxRowValue = rows[i].value;
         }
      }
      for (const ExpandedRowEntry& candidate : candidates)
      {
         if (std::isfinite(candidate.value) && candidate.value > maxRowValue)
         {
            maxRowValue = candidate.value;
         }
      }
      updateEnergyBarScale(maxRowValue);
   }

   float totalValue = rows[EXPANDED_TOTAL_ROW].value;
   float yesterdayTotalKwh = latestReadings.consumptionYesterdayKwh;
   for (uint8_t i = 0; i < NUM_EXPANDED_BARS; i++)
   {
      ASSERT(expandedBarLayout.bars[i] != nullptr);

      if (i >= EXPANDED_DYNAMIC_START)
      {
         updateExpandedRowLabel(i, rows[i].label);
      }

      float v = rows[i].value;
      expandedBarLayout.bars[i]->set(std::isnan(v) ? 0.0f : v);
      expandedBarLayout.bars[i]->draw(&sketch.arduino.display);

      float displayVal = v;
      if (expandedUnit == ExpandedUnit::COST)
      {
         displayVal = std::isnan(v) ? NAN : (v * ratePerKwh);
      }
      else if (expandedUnit == ExpandedUnit::PERCENT)
      {
         displayVal = (!std::isnan(v) && !std::isnan(totalValue) && totalValue > 0.0f)
            ? (v / totalValue * 100.0f)
            : NAN;
      }

      expandedBarValues[i].draw(displayVal, rows[i].color);

      if (drawYesterday)
      {
         std::string yestText = formatExpandedYesterday(rows[i].yesterdayKwh, yesterdayTotalKwh);
         expandedBarYesterdayValues[i].draw(yestText, YESTERDAY_COLOR);
      }
   }

   drawExpandedScrollbar(candidates.size(), expandedScrollOffset);
}

///
/// <summary>
/// Updates and renders the dynamic value widgets for the active screen view.
/// </summary>
///
void drawFields()
{
   drawTitleNet();

   if (showingExpandedToday)
   {
      drawExpandedTodayDynamic();
   }
   else
   {
      drawNowDynamic();
      drawTodayDynamic();
   }
}

///
/// <summary>
/// Computes the layout and constructs the 4 horizontal bars (Solar, Total, HVAC, and
/// center-zero Net) for a MultiBar section.
/// </summary>
/// <param name="layout">Target MultiBarLayout structure to populate.</param>
/// <param name="sectionRect">Bounding rectangle of the section's content area.</param>
/// <param name="maxScale">Full-scale positive magnitude (0..maxScale for components, -maxScale..+maxScale for Net).</param>
/// <param name="values">Three right-aligned DisplayValue widgets for Solar, Total, and HVAC.</param>
/// <param name="netValueWidget">Right-aligned DisplayValue widget for the signed Net readout.</param>
/// <param name="barLeftX">Shared left X pixel coordinate for all bars.</param>
/// <param name="barWidth">Shared pixel width for all bars.</param>
/// <param name="displayWidth">Display pixel width used to right-align numeric readouts.</param>
/// <param name="rowHeight">Character pixel height at TABLE_TEXT_SIZE.</param>
///
void initMultiBarLayout(
   MultiBarLayout* layout,
   const Rect16& sectionRect,
   float maxScale,
   std::array<DisplayValue, NUM_MULTI_BARS>* values,
   DisplayValue* netValueWidget,
   int16_t barLeftX,
   int16_t barWidth,
   int16_t displayWidth,
   int16_t rowHeight)
{
   ASSERT(layout != nullptr);
   ASSERT(values != nullptr);
   ASSERT(netValueWidget != nullptr);

   constexpr uint8_t NUM_MULTI_BAR_ROWS = NUM_MULTI_BARS + 1;
   int16_t maxBarGap = isLargeDisplay ? MULTI_BAR_ROW_GAP_LARGE_PX : MULTI_BAR_ROW_GAP_SMALL_PX;
   int16_t barGap = max<int16_t>(1, min<int16_t>(maxBarGap, static_cast<int16_t>((sectionRect.height - NUM_MULTI_BAR_ROWS * rowHeight) / NUM_MULTI_BARS)));
   int16_t totalGapHeight = NUM_MULTI_BARS * barGap;
   int16_t bandHeight = max<int16_t>(rowHeight, (sectionRect.height - totalGapHeight) / NUM_MULTI_BAR_ROWS);
   int16_t barHeight = min<int16_t>(bandHeight, isLargeDisplay ? MULTI_BAR_MAX_HEIGHT_LARGE_PX : rowHeight);
   int16_t totalRowsHeight = NUM_MULTI_BAR_ROWS * bandHeight + totalGapHeight;
   int16_t firstBandY = sectionRect.y + max<int16_t>(0, (sectionRect.height - totalRowsHeight) / 2);

   RangeF componentRange(0.0f, maxScale);
   RangeF netRange(-maxScale, maxScale);

   for (uint8_t i = 0; i < NUM_MULTI_BARS; i++)
   {
      int16_t bandY = firstBandY + i * (bandHeight + barGap);
      int16_t barY = bandY + (bandHeight - barHeight) / 2;
      int16_t textY = bandY + (bandHeight - rowHeight) / 2;

      layout->barTextY[i] = textY;
      (*values)[i].setPosition(displayWidth, textY);
      if (i == MULTI_BAR_HVAC_ROW)
      {
         layout->hvacBar = new StackedHorizontalBar(
            Rect16(barLeftX, barY, barWidth, barHeight),
            componentRange,
            BAR_TRACK_COLOR);
         layout->bars[i] = layout->hvacBar;
      }
      else
      {
         layout->bars[i] = new HorizontalBar(
            Rect16(barLeftX, barY, barWidth, barHeight),
            componentRange,
            MULTI_BAR_COLORS[i],
            BAR_TRACK_COLOR);
      }
   }

   int16_t netBandY = firstBandY + NUM_MULTI_BARS * (bandHeight + barGap);
   int16_t netBarY = netBandY + (bandHeight - barHeight) / 2;
   layout->netBarTextY = netBandY + (bandHeight - rowHeight) / 2;
   netValueWidget->setPosition(displayWidth, layout->netBarTextY);
   layout->netBar = new CenterZeroHorizontalBar(
      Rect16(barLeftX, netBarY, barWidth, barHeight),
      netRange,
      NET_POSITIVE_COLOR,
      NET_NEGATIVE_COLOR,
      BAR_TRACK_COLOR);
}

///
/// <summary>
/// Computes the layout and constructs the 14 horizontal bars for the full-screen Details
/// bar view (Solar, Total, and HVAC pinned at the top, a group gap, 11 scrollable dynamic
/// rows for individual circuits, and a right-edge scrollbar).
/// </summary>
/// <param name="layout">Target ExpandedBarLayout structure to populate.</param>
/// <param name="sectionRect">Full-screen content bounding rectangle below the main title.</param>
/// <param name="values">Fourteen right-aligned DisplayValue widgets for the expanded rows.</param>
/// <param name="displayWidth">Display pixel width used to right-align numeric readouts.</param>
/// <param name="charWidth">Character pixel width at TABLE_TEXT_SIZE.</param>
/// <param name="rowHeight">Character pixel height at TABLE_TEXT_SIZE.</param>
///
void initExpandedBarLayout(
   ExpandedBarLayout* layout,
   const Rect16& sectionRect,
   std::array<DisplayValue, NUM_EXPANDED_BARS>* values,
   int16_t displayWidth,
   int16_t charWidth,
   int16_t rowHeight)
{
   ASSERT(layout != nullptr);
   ASSERT(values != nullptr);

   layout->maxLabelChars = isLargeDisplay ? EXPANDED_LABEL_CHARS_LARGE : EXPANDED_LABEL_CHARS_SMALL;
   layout->labelLeftX = sectionRect.x;
   layout->labelWidth = static_cast<int16_t>(layout->maxLabelChars) * charWidth;

   size_t maxNowFormatChars = max(
      max(Format("##.# kW").length(), Format("$##.##/hr").length()),
      Format("###.#%").length());
   size_t maxTodayOnlyFormatChars = max(
      max(Format("###.# kWh").length(), Format("$###.##").length()),
      Format("###.#%").length());
   size_t todayKwhTotalChars = Format("###.# kWh").length() + TODAY_YESTERDAY_GAP_CHARS + YESTERDAY_KWH_CHARS;
   size_t todayCostTotalChars = Format("$###.##").length() + TODAY_YESTERDAY_GAP_CHARS + YESTERDAY_COST_CHARS;
   size_t todayPctTotalChars = Format("###.#%").length() + TODAY_YESTERDAY_GAP_CHARS + YESTERDAY_PERCENT_CHARS;

   int16_t contentRightX = displayWidth - EXPANDED_SCROLLBAR_WIDTH_PX - EXPANDED_SCROLLBAR_GAP_PX;
   int16_t barLeftX = layout->labelLeftX + layout->labelWidth + EXPANDED_LABEL_GAP_PX;
   int16_t nowBarRightX = contentRightX - static_cast<int16_t>(maxNowFormatChars) * charWidth - CHART_LABEL_GAP_PX;
   int16_t nowBarWidth = max<int16_t>(16, nowBarRightX - barLeftX);

   int16_t maxTodayWithYestWidth = static_cast<int16_t>(max(max(todayKwhTotalChars, todayCostTotalChars), todayPctTotalChars)) * charWidth;
   int16_t todayBarRightWithYest = contentRightX - maxTodayWithYestWidth - CHART_LABEL_GAP_PX;
   layout->showYesterday = (todayBarRightWithYest - barLeftX) >= MULTI_BAR_MIN_YESTERDAY_BAR_WIDTH_PX;
   int16_t todayBarRightX = layout->showYesterday
      ? todayBarRightWithYest
      : (contentRightX - static_cast<int16_t>(maxTodayOnlyFormatChars) * charWidth - CHART_LABEL_GAP_PX);
   int16_t todayBarWidth = max<int16_t>(16, todayBarRightX - barLeftX);

   layout->barLeftX = barLeftX;
   layout->todayBarWidth = todayBarWidth;
   layout->nowBarWidth = nowBarWidth;
   layout->todayValuesLeftX = todayBarRightX;
   layout->nowValuesLeftX = nowBarRightX;
   layout->barWidth = todayBarWidth;
   layout->valuesLeftX = todayBarRightX;
   layout->contentRightX = contentRightX;
   layout->scrollbarX = displayWidth - EXPANDED_SCROLLBAR_WIDTH_PX;
   int16_t barWidth = todayBarWidth;

   constexpr uint8_t NUM_MAIN_ROWS = NUM_EXPANDED_FIXED_ROWS;
   constexpr uint8_t NUM_DYNAMIC_ROWS = NUM_EXPANDED_BARS - NUM_EXPANDED_FIXED_ROWS;
   constexpr uint8_t NUM_GROUP_BREAKS = 1;
   constexpr float WEIGHTED_ROW_UNITS = NUM_MAIN_ROWS + NUM_DYNAMIC_ROWS * EXPANDED_SUB_HEIGHT_RATIO;

   int16_t minRowSum = static_cast<int16_t>(NUM_EXPANDED_BARS) * rowHeight;
   int16_t minMainBand = static_cast<int16_t>(std::ceil(rowHeight / EXPANDED_SUB_HEIGHT_RATIO));
   int16_t targetMinRowSum = static_cast<int16_t>(NUM_MAIN_ROWS * minMainBand + NUM_DYNAMIC_ROWS * rowHeight);
   int16_t extraGroupGap = (isLargeDisplay &&
      sectionRect.height >= static_cast<int16_t>(minRowSum + (NUM_EXPANDED_BARS - 1) + NUM_GROUP_BREAKS * EXPANDED_GROUP_GAP_LARGE_PX))
      ? EXPANDED_GROUP_GAP_LARGE_PX
      : 0;
   int16_t availHeight = sectionRect.height - NUM_GROUP_BREAKS * extraGroupGap;
   int16_t maxBarGap = isLargeDisplay ? MULTI_BAR_ROW_GAP_LARGE_PX : MULTI_BAR_ROW_GAP_SMALL_PX;
   int16_t barGap = max<int16_t>(1, min<int16_t>(maxBarGap, static_cast<int16_t>((availHeight - targetMinRowSum) / (NUM_EXPANDED_BARS - 1))));
   int16_t totalGapHeight = (NUM_EXPANDED_BARS - 1) * barGap + NUM_GROUP_BREAKS * extraGroupGap;

   int16_t rowsAvailHeight = max<int16_t>(minRowSum, static_cast<int16_t>(sectionRect.height - totalGapHeight));
   int16_t mainBandHeight = max<int16_t>(rowHeight, static_cast<int16_t>(rowsAvailHeight / WEIGHTED_ROW_UNITS));
   int16_t subBandHeight = max<int16_t>(rowHeight, static_cast<int16_t>(std::lround(mainBandHeight * EXPANDED_SUB_HEIGHT_RATIO)));
   if (NUM_MAIN_ROWS * mainBandHeight + NUM_DYNAMIC_ROWS * subBandHeight > rowsAvailHeight)
   {
      mainBandHeight = max<int16_t>(rowHeight, static_cast<int16_t>((rowsAvailHeight - NUM_DYNAMIC_ROWS * subBandHeight) / NUM_MAIN_ROWS));
   }

   int16_t mainBarHeight = min<int16_t>(mainBandHeight, isLargeDisplay ? MULTI_BAR_MAX_HEIGHT_LARGE_PX : rowHeight);
   int16_t subBarHeight = max<int16_t>(4, static_cast<int16_t>(std::lround(min(subBandHeight, mainBarHeight) * EXPANDED_SUB_HEIGHT_RATIO)));
   layout->mainBandHeight = mainBandHeight;
   layout->mainBarHeight = mainBarHeight;
   layout->subBandHeight = subBandHeight;
   layout->subBarHeight = subBarHeight;

   int16_t totalRowsHeight = NUM_MAIN_ROWS * mainBandHeight + NUM_DYNAMIC_ROWS * subBandHeight + totalGapHeight;
   int16_t bandY = sectionRect.y + max<int16_t>(0, (sectionRect.height - totalRowsHeight) / 2);

   RangeF energyRange(0.0f, activeEnergyBarMax);
   for (uint8_t i = 0; i < NUM_EXPANDED_BARS; i++)
   {
      if (i == EXPANDED_DYNAMIC_START)
      {
         bandY += extraGroupGap;
      }

      bool fixedRow = (i < EXPANDED_DYNAMIC_START);
      int16_t rowBandHeight = fixedRow ? mainBandHeight : subBandHeight;
      int16_t rowBarHeight = fixedRow ? mainBarHeight : subBarHeight;
      int16_t barY = bandY + (rowBandHeight - rowBarHeight) / 2;
      int16_t textY = bandY + (rowBandHeight - rowHeight) / 2;
      Color initialColor = (i == EXPANDED_SOLAR_ROW) ? SOLAR_COLOR
         : ((i == EXPANDED_TOTAL_ROW) ? TOTAL_COLOR
            : (fixedRow ? HVAC_COLOR : EXPANDED_SUB_COLOR));

      layout->barBandY[i] = bandY;
      layout->barTextY[i] = textY;
      (*values)[i].setPosition(contentRightX, textY);
      layout->bars[i] = new HorizontalBar(
         Rect16(barLeftX, barY, barWidth, rowBarHeight),
         energyRange,
         initialColor,
         BAR_TRACK_COLOR);

      bandY += rowBandHeight + barGap;
   }

   layout->rowStepPx = subBandHeight + barGap;
   layout->scrollbarTopY = layout->barBandY[EXPANDED_DYNAMIC_START];
   layout->scrollbarHeight = (layout->barBandY[NUM_EXPANDED_BARS - 1] + subBandHeight) - layout->scrollbarTopY;

   int16_t gapTop = layout->barBandY[EXPANDED_DYNAMIC_START - 1] + mainBandHeight;
   int16_t gapBottom = layout->barBandY[EXPANDED_DYNAMIC_START];
   layout->groupDividerY = (gapBottom - gapTop >= 3)
      ? static_cast<int16_t>((gapTop + gapBottom - 1) / 2)
      : -1;
}

///
/// <summary>
/// Computes the responsive display layout for both top (kW) views, the bottom (kWh) view,
/// and the Details view, along with touch hit-test rectangles.
/// </summary>
///
void initLayout()
{
   int16_t displayWidth = sketch.arduino.width();
   int16_t displayHeight = sketch.arduino.height();
   isLargeDisplay = displayHeight >= LARGE_DISPLAY_MIN_HEIGHT;

   int16_t titleHeight = sketch.arduino.charH(HEADING_TEXT_SIZE);
   int16_t rowHeight = sketch.arduino.charH(TABLE_TEXT_SIZE);
   int16_t charWidth = sketch.arduino.charW(TABLE_TEXT_SIZE);

   int16_t topGap = isLargeDisplay ? OUTER_MARGIN_PX : 1;
   int16_t itemGap = isLargeDisplay ? ROW_GAP_PX : 1;
   int16_t sectionGap = isLargeDisplay ? SECTION_GAP_LARGE_PX : SECTION_GAP_SMALL_PX;

   // With the headings rotated on the left, all remaining vertical space goes to the two
   // sections and their optional single-row tables.
   int16_t fixedHeight = titleHeight + topGap +
      itemGap + rowHeight + sectionGap +
      itemGap + rowHeight;
   int16_t totalChartHeight = max(static_cast<int16_t>(32), static_cast<int16_t>(displayHeight - fixedHeight));
   int16_t nowChartHeight = totalChartHeight / 2;
   int16_t todayChartHeight = totalChartHeight - nowChartHeight;

   int16_t nowChartY = titleHeight + topGap;
   int16_t nowRowY = nowChartY + nowChartHeight + itemGap;
   int16_t nowBottomY = nowRowY + rowHeight;

   int16_t todayChartY = nowBottomY + sectionGap;
   int16_t todayRowY = todayChartY + todayChartHeight + itemGap;
   int16_t todayBottomY = todayRowY + rowHeight;

   int16_t minSectionHeight = min(
      static_cast<int16_t>(nowBottomY - nowChartY),
      static_cast<int16_t>(todayBottomY - todayChartY));
   int16_t maxSectionLabelChars = static_cast<int16_t>(max(
      strlen(TODAY_ENERGY_SECTION_TEXT),
      strlen(TODAY_COST_RATE_SECTION_TEXT)));
   sectionTextSize = (isLargeDisplay &&
      maxSectionLabelChars * sketch.arduino.charW(TABLE_TEXT_SIZE + 1) <= minSectionHeight)
      ? static_cast<uint8_t>(TABLE_TEXT_SIZE + 1)
      : TABLE_TEXT_SIZE;
   headingColWidth = sketch.arduino.charH(sectionTextSize);

   // Place content (Y-axis labels + chart, and the one-row value tables) to the right of
   // the rotated section heading column.
   contentLeftX = headingColWidth + HEADING_GAP_PX;
   chartLabelRightX = contentLeftX + charWidth * CHART_LABEL_CHARS;
   int16_t chartX = chartLabelRightX + CHART_LABEL_GAP_PX;
   int16_t chartWidth = max(static_cast<int16_t>(16), static_cast<int16_t>(displayWidth - chartX));

   todayChartRect = Rect16(chartX, nowChartY, chartWidth, nowChartHeight);
   nowSummaryRowY = nowRowY;

   nowSectionRect = Rect16(contentLeftX, nowChartY, displayWidth - contentLeftX, nowBottomY - nowChartY);
   todaySectionRect = Rect16(contentLeftX, todayChartY, displayWidth - contentLeftX, todayBottomY - todayChartY);
   int16_t expandedLeftX = isLargeDisplay ? OUTER_MARGIN_PX : 0;
   expandedSectionRect = Rect16(expandedLeftX, nowChartY, displayWidth - expandedLeftX, displayHeight - nowChartY);

   int16_t splitY = (nowBottomY + todayChartY) / 2;
   nowTouchRect = Rect16(0, nowChartY, displayWidth, splitY - nowChartY);
   todayTouchRect = Rect16(0, splitY, displayWidth, displayHeight - splitY);

   int16_t headingCharW = sketch.arduino.charW(HEADING_TEXT_SIZE);
   int16_t titlePadX = headingCharW / 2;
   int16_t detailsArrowEndX = 2 + titleHeight * 9 / 16;
   int16_t detailsTitleX = detailsArrowEndX + titlePadX;
   size_t maxDetailsTitleChars = max(strlen(DETAILS_TODAY_TITLE_TEXT), strlen(DETAILS_NOW_TITLE_TEXT));
   titleNet.mainLeftX = static_cast<int16_t>(strlen(MAIN_TITLE_TEXT)) * headingCharW + titlePadX;
   titleNet.detailsLeftX = detailsTitleX + static_cast<int16_t>(maxDetailsTitleChars) * headingCharW + titlePadX;
#ifdef ARDUINO_TOUCH_SUPPORTED
   int16_t baseGearRadius = min<int16_t>(14, max<int16_t>(10, static_cast<int16_t>((titleHeight - 2 * GEAR_MARGIN_PX) / 2)));
   gearRadius = max<int16_t>(9, static_cast<int16_t>(std::lround(baseGearRadius * 0.9f)));
   gearCenterX = displayWidth - GEAR_MARGIN_PX - gearRadius;
   gearCenterY = titleHeight / 2;
   gearTouchRect = Rect16(displayWidth - GEAR_TAP_WIDTH_PX, 0, GEAR_TAP_WIDTH_PX, titleHeight + topGap);
   titleTouchRect = Rect16(0, 0, displayWidth - GEAR_TAP_WIDTH_PX, titleHeight + topGap);
   int16_t gearLeftX = gearCenterX - gearRadius;
   titleNet.rightX = min<int16_t>(
      titleTouchRect.x + titleTouchRect.width,
      gearLeftX - TITLE_NET_GEAR_GAP_CHARS * headingCharW);
#else
   titleTouchRect = Rect16(0, 0, displayWidth, titleHeight + topGap);
   titleNet.rightX = displayWidth;
#endif
   invalidateTitleNet();

   nowSummaryRow.setBounds(chartX, nowRowY, chartWidth);

   RangeF powerRange(-MAX_POWER_KW, MAX_POWER_KW);

   // Reserve enough right-side value width for both kW/kWh and $/hr/$ formats so bar edges
   // stay steady across unit mode switches, plus room for bracketed yesterday values next
   // to Today's current values when sufficient bar width remains.
   size_t maxNowFormatChars = max(Format("+##.# kW").length(), Format("+$##.##/hr").length());
   int16_t maxNowValueWidth = static_cast<int16_t>(maxNowFormatChars) * charWidth;
   int16_t barLeftX = contentLeftX + MULTI_BAR_LABEL_CHARS * charWidth + CHART_LABEL_GAP_PX;
   int16_t nowBarRightX = displayWidth - maxNowValueWidth - CHART_LABEL_GAP_PX;
   int16_t nowBarWidth = max<int16_t>(16, nowBarRightX - barLeftX);
   multiBarValuesLeftX = nowBarRightX;

   size_t todayKwhTotalChars = Format("+###.# kWh").length() + TODAY_YESTERDAY_GAP_CHARS + YESTERDAY_NET_KWH_CHARS;
   size_t todayCostTotalChars = Format("+$###.##").length() + TODAY_YESTERDAY_GAP_CHARS + YESTERDAY_NET_COST_CHARS;
   int16_t maxTodayWithYestWidth = static_cast<int16_t>(max(todayKwhTotalChars, todayCostTotalChars)) * charWidth;
   int16_t todayBarRightWithYest = displayWidth - maxTodayWithYestWidth - CHART_LABEL_GAP_PX;
   bool showTodayBarYesterday = (todayBarRightWithYest - barLeftX) >= MULTI_BAR_MIN_YESTERDAY_BAR_WIDTH_PX;

   size_t maxTodayOnlyChars = max(Format("+###.# kWh").length(), Format("+$###.##").length());
   int16_t todayBarRightX = showTodayBarYesterday
      ? todayBarRightWithYest
      : (displayWidth - static_cast<int16_t>(maxTodayOnlyChars) * charWidth - CHART_LABEL_GAP_PX);
   int16_t todayBarWidth = max<int16_t>(16, todayBarRightX - barLeftX);
   todayMultiBarValuesLeftX = todayBarRightX;

   nowMultiBar.showYesterday = false;
   todayMultiBar.showYesterday = showTodayBarYesterday;
   initMultiBarLayout(&nowMultiBar, nowSectionRect, MAX_POWER_KW, &nowBarValues, &nowNetBarValue, barLeftX, nowBarWidth, displayWidth, rowHeight);
   initMultiBarLayout(&todayMultiBar, todaySectionRect, activeEnergyBarMax, &todayBarValues, &todayNetBarValue, barLeftX, todayBarWidth, displayWidth, rowHeight);
   initExpandedBarLayout(&expandedBarLayout, expandedSectionRect, &expandedBarValues, displayWidth, charWidth, rowHeight);

   todayChart = new MovingBarChart(
      todayChartRect,
      powerRange,
      SOLAR_COLOR,
      DELTA_NEGATIVE_COLOR,
      Color::BLACK,
      Color::GRAY);
   todayChart->setSecondaryColors(SOLAR_COLOR, DELTA_NEGATIVE_COLOR);
}

///
/// <summary>
/// Updates the dual-section (main view) DisplayValue and Field formats and alignment
/// positions to match the currently selected displayUnit (kW/kWh or $/hr/$).
/// </summary>
///
void applyMainUnitFormats()
{
   const bool useCost = (displayUnit == DisplayUnit::COST);
   const Format nowFormat = useCost ? Format("$##.##/hr") : Format("##.# kW");
   const Format nowNetFormat = useCost ? Format("+$##.##/hr") : Format("+##.# kW");
   const Format todayFormat = useCost ? Format("$###.##") : Format("###.# kWh");
   const Format todayNetFormat = useCost ? Format("+$###.##") : Format("+###.# kWh");
   const size_t yestNetChars = useCost ? YESTERDAY_NET_COST_CHARS : YESTERDAY_NET_KWH_CHARS;
   const Format yestBarFormat(yestNetChars);

   int16_t displayWidth = sketch.arduino.width();
   int16_t charWidth = sketch.arduino.charW(TABLE_TEXT_SIZE);
   int16_t todayBarValueRightX = todayMultiBar.showYesterday
      ? static_cast<int16_t>(displayWidth - static_cast<int16_t>(yestNetChars + TODAY_YESTERDAY_GAP_CHARS) * charWidth)
      : displayWidth;

   for (uint8_t i = 0; i < NUM_MULTI_BARS; i++)
   {
      nowBarValues[i].setFormat(nowFormat);
      nowBarValues[i].setPosition(displayWidth, nowMultiBar.barTextY[i]);
      todayBarValues[i].setFormat(todayFormat);
      todayBarValues[i].setPosition(todayBarValueRightX, todayMultiBar.barTextY[i]);
      todayBarYesterdayValues[i].setFormat(yestBarFormat);
      todayBarYesterdayValues[i].setPosition(displayWidth, todayMultiBar.barTextY[i]);
   }
   nowNetBarValue.setFormat(nowNetFormat);
   nowNetBarValue.setPosition(displayWidth, nowMultiBar.netBarTextY);
   todayNetBarValue.setFormat(todayNetFormat);
   todayNetBarValue.setPosition(todayBarValueRightX, todayMultiBar.netBarTextY);
   todayNetBarYesterdayValue.setFormat(yestBarFormat);
   todayNetBarYesterdayValue.setPosition(displayWidth, todayMultiBar.netBarTextY);

   nowUsageField.setFormat(nowFormat);
   nowSolarField.setFormat(nowFormat);
   nowNetField.setFormat(nowNetFormat);
   nowSummaryRow.setBounds(todayChartRect.x, nowSummaryRowY, todayChartRect.width);

   appliedMainUnit = displayUnit;
   mainFormatsApplied = true;
}

///
/// <summary>
/// Updates the expanded Details view DisplayValue formats, alignment positions, and bar
/// value ranges to match the currently selected expandedMetric (Today vs. Now) and
/// expandedUnit (kWh/kW, $/$/hr, or % of Total).
/// </summary>
///
void applyExpandedUnitFormats()
{
   int16_t contentRightX = expandedBarLayout.contentRightX;
   int16_t charWidth = sketch.arduino.charW(TABLE_TEXT_SIZE);
   const bool isNow = (expandedMetric == ExpandedMetric::NOW);
   const bool showYesterday = !isNow && expandedBarLayout.showYesterday;
   const bool rangeChanged = !expandedFormatsApplied ||
      appliedExpandedMetric != expandedMetric ||
      (!isNow && appliedExpandedEnergyBarMax != activeEnergyBarMax);
   const RangeF barRange = isNow ? RangeF(0.0f, MAX_POWER_KW) : RangeF(0.0f, activeEnergyBarMax);

   int16_t targetBarWidth = isNow ? expandedBarLayout.nowBarWidth : expandedBarLayout.todayBarWidth;
   expandedBarLayout.barWidth = targetBarWidth;
   expandedBarLayout.valuesLeftX = isNow ? expandedBarLayout.nowValuesLeftX : expandedBarLayout.todayValuesLeftX;

   const Format expandedFormat = (expandedUnit == ExpandedUnit::PERCENT)
      ? Format("###.#%")
      : (isNow
         ? ((expandedUnit == ExpandedUnit::COST) ? Format("$##.##/hr") : Format("##.# kW"))
         : ((expandedUnit == ExpandedUnit::COST) ? Format("$###.##") : Format("###.# kWh")));

   const size_t yestChars = (expandedUnit == ExpandedUnit::COST)
      ? YESTERDAY_COST_CHARS
      : ((expandedUnit == ExpandedUnit::PERCENT) ? YESTERDAY_PERCENT_CHARS : YESTERDAY_KWH_CHARS);
   const int16_t valueRightX = showYesterday
      ? (contentRightX - static_cast<int16_t>(yestChars + TODAY_YESTERDAY_GAP_CHARS) * charWidth)
      : contentRightX;

   for (uint8_t i = 0; i < NUM_EXPANDED_BARS; i++)
   {
      if (rangeChanged && expandedBarLayout.bars[i] != nullptr)
      {
         bool fixedRow = (i < EXPANDED_DYNAMIC_START);
         int16_t rowBandHeight = fixedRow ? expandedBarLayout.mainBandHeight : expandedBarLayout.subBandHeight;
         int16_t rowBarHeight = fixedRow ? expandedBarLayout.mainBarHeight : expandedBarLayout.subBarHeight;
         int16_t barY = expandedBarLayout.barBandY[i] + (rowBandHeight - rowBarHeight) / 2;
         expandedBarLayout.bars[i]->setRect(Rect16(expandedBarLayout.barLeftX, barY, targetBarWidth, rowBarHeight));
         expandedBarLayout.bars[i]->setRange(barRange);
      }
      expandedBarValues[i].setFormat(expandedFormat);
      expandedBarValues[i].setPosition(valueRightX, expandedBarLayout.barTextY[i]);
      if (showYesterday)
      {
         expandedBarYesterdayValues[i].setFormat(Format(yestChars));
         expandedBarYesterdayValues[i].setPosition(contentRightX, expandedBarLayout.barTextY[i]);
      }
   }

   appliedExpandedUnit = expandedUnit;
   appliedExpandedMetric = expandedMetric;
   if (!isNow)
   {
      appliedExpandedEnergyBarMax = activeEnergyBarMax;
   }
   expandedFormatsApplied = true;
}

///
/// <summary>
/// Updates every DisplayValue and Field format across both the main and expanded Details
/// views.
/// </summary>
///
void applyUnitFormats()
{
   applyMainUnitFormats();
   applyExpandedUnitFormats();
}

///
/// <summary>
/// Draws the right-aligned Y-axis labels (top, middle, and bottom) in gray to the left of
/// a chart.
/// </summary>
/// <param name="chartRect">Bounding rectangle of the chart.</param>
/// <param name="topLabel">Top full-scale label text.</param>
/// <param name="middleLabel">Midpoint label text.</param>
/// <param name="bottomLabel">Bottom label text.</param>
///
void drawChartLabels(
   const Rect16& chartRect,
   const char* topLabel,
   const char* middleLabel,
   const char* bottomLabel)
{
   int16_t charWidth = sketch.arduino.charW(TABLE_TEXT_SIZE);
   int16_t charHeight = sketch.arduino.charH(TABLE_TEXT_SIZE);

   int16_t topY = chartRect.y;
   int16_t centerY = chartRect.y + (chartRect.height - charHeight) / 2;
   int16_t bottomY = chartRect.y + chartRect.height - charHeight;

   sketch.arduino.setTextSize(TABLE_TEXT_SIZE);

   int16_t topChars = static_cast<int16_t>(strlen(topLabel));
   sketch.arduino.setCursor(chartLabelRightX - topChars * charWidth, topY);
   sketch.arduino.print(topLabel, Color::GRAY);

   int16_t middleChars = static_cast<int16_t>(strlen(middleLabel));
   sketch.arduino.setCursor(chartLabelRightX - middleChars * charWidth, centerY);
   sketch.arduino.print(middleLabel, Color::GRAY);

   int16_t bottomChars = static_cast<int16_t>(strlen(bottomLabel));
   sketch.arduino.setCursor(chartLabelRightX - bottomChars * charWidth, bottomY);
   sketch.arduino.print(bottomLabel, Color::GRAY);
}

///
/// <summary>
/// Draws faint vertical reference lines across the Today 24-hour chart at 06:00 (25%),
/// 12:00 (50%), and 18:00 (75%).
/// </summary>
///
void drawTodayGridLines()
{
   uint16_t gridColor = static_cast<uint16_t>(TODAY_GRID_COLOR);
   for (uint8_t quarter = 1; quarter <= 3; quarter++)
   {
      int16_t lineX = todayChartRect.x + (todayChartRect.width * quarter) / 4;
      sketch.arduino.display.drawFastVLine(lineX, todayChartRect.y, todayChartRect.height, gridColor);
   }
}

///
/// <summary>
/// Returns the current local calendar day encoded as (year * 1000 + yday), or -1 if the
/// system clock has not yet been synchronized via NTP.
/// </summary>
/// <returns>Encoded local calendar day, or -1 if time is not synced.</returns>
///
int32_t currentLocalDayId()
{
   if (!TimeSync::isSynced())
   {
      return -1;
   }

   time_t now = time(nullptr);
   struct tm timeInfo;
   localtime_r(&now, &timeInfo);
   return static_cast<int32_t>(timeInfo.tm_year) * 1000 + static_cast<int32_t>(timeInfo.tm_yday);
}

///
/// <summary>
/// Clears all in-memory Today Summary chart samples to their unrecorded state.
/// </summary>
///
void clearTodayChartSamples()
{
   todayChartSamples.fill({ EMPTY_HUNDREDTHS_KW, EMPTY_HUNDREDTHS_KW });
}

///
/// <summary>
/// Resets the running average accumulator for the active Today Summary chart column.
/// </summary>
///
void resetTodayColumnAccumulator()
{
   todayActiveCol = -1;
   todayColProdSum = 0.0f;
   todayColConsSum = 0.0f;
   todayColSamples = 0;
}

///
/// <summary>
/// Applies any persisted Today Summary chart column samples for the current day into todayChart.
/// </summary>
///
void populateTodayChartFromSamples()
{
   uint16_t numCols = min(todayChart->getNumBars(), MAX_TODAY_CHART_COLS);
   for (uint16_t i = 0; i < numCols; i++)
   {
      const TodayChartSample& sample = todayChartSamples[i];
      if (sample.prodHundredthsKw != EMPTY_HUNDREDTHS_KW &&
          sample.consHundredthsKw != EMPTY_HUNDREDTHS_KW)
      {
         float prodKw = sample.prodHundredthsKw * 0.01f;
         float consKw = sample.consHundredthsKw * 0.01f;
         todayChart->setAt(i, 0.0f, prodKw, consKw);
      }
   }
}

///
/// <summary>
/// Persists the current day's Today Summary chart average kW samples to Preferences.
/// </summary>
///
void saveTodayChartHistory()
{
   uint16_t numCols = min(todayChart->getNumBars(), MAX_TODAY_CHART_COLS);
   size_t numBytes = static_cast<size_t>(numCols) * sizeof(TodayChartSample);

   if (!sketch.arduino.preferences.begin(PREFERENCES_NAMESPACE, false))
   {
      Logger.log("Today chart save failed: preferences.begin() failed", LogSeverity::ERROR);
      return;
   }

   sketch.arduino.preferences.putInt(TODAY_CHART_DAY_PREF_KEY, todayChartDayId);
   size_t written = sketch.arduino.preferences.putBytes(TODAY_CHART_BINS_PREF_KEY, todayChartSamples.data(), numBytes);
   if (written != numBytes)
   {
      // NVS overwrites blobs by writing a new copy before erasing the old one; if free
      // space is tight, remove the old blob first and retry once.
      sketch.arduino.preferences.remove(TODAY_CHART_BINS_PREF_KEY);
      written = sketch.arduino.preferences.putBytes(TODAY_CHART_BINS_PREF_KEY, todayChartSamples.data(), numBytes);
   }
   size_t freeEntries = sketch.arduino.preferences.freeEntries();
   sketch.arduino.preferences.end();

   if (written == numBytes)
   {
      todayChartPrefsDirty = false;
   }
   else
   {
      std::ostringstream msg;
      msg << "Today chart save failed: wrote " << written << "/" << numBytes
          << " bytes (free NVS entries: " << freeEntries << ")";
      Logger.log(msg.str(), LogSeverity::ERROR);
   }
}

///
/// <summary>
/// Clears the in-memory and Preferences-persisted Today chart samples for a new calendar day.
/// </summary>
/// <param name="dayId">The new encoded local calendar day ID.</param>
///
void resetTodayChartHistory(int32_t dayId)
{
   clearTodayChartSamples();
   resetTodayColumnAccumulator();
   todayChartPrefsDirty = false;
   todayChartDayId = dayId;

   sketch.arduino.preferences.begin(PREFERENCES_NAMESPACE, false);
   sketch.arduino.preferences.putInt(TODAY_CHART_DAY_PREF_KEY, todayChartDayId);
   sketch.arduino.preferences.remove(TODAY_CHART_BINS_PREF_KEY);
   sketch.arduino.preferences.end();
}

///
/// <summary>
/// Loads the persisted top view mode, expanded view settings, display units, and electricity rate from Preferences.
/// </summary>
///
void loadViewPreferences()
{
   if (sketch.arduino.preferences.begin(PREFERENCES_NAMESPACE, true))
   {
      uint8_t savedTop = sketch.arduino.preferences.getUChar(NOW_VIEW_PREF_KEY, 0);
      bool savedExpanded = sketch.arduino.preferences.getBool(EXPANDED_VIEW_PREF_KEY, false);
      uint8_t savedExpMetric = sketch.arduino.preferences.getUChar(EXPANDED_METRIC_PREF_KEY, static_cast<uint8_t>(ExpandedMetric::TODAY));
      uint8_t savedUnit = sketch.arduino.preferences.getUChar(UNIT_PREF_KEY, static_cast<uint8_t>(DisplayUnit::KW));
      uint8_t defaultExpUnit = (savedUnit == static_cast<uint8_t>(DisplayUnit::COST))
         ? static_cast<uint8_t>(ExpandedUnit::COST)
         : static_cast<uint8_t>(ExpandedUnit::KWH);
      uint8_t savedExpUnit = sketch.arduino.preferences.getUChar(EXPANDED_UNIT_PREF_KEY, defaultExpUnit);
      float savedRate = sketch.arduino.preferences.getFloat(RATE_PREF_KEY, DEFAULT_RATE_PER_KWH);
      sketch.arduino.preferences.end();

      topViewMode = (savedTop == static_cast<uint8_t>(TopViewMode::TODAY_HISTORY))
         ? TopViewMode::TODAY_HISTORY
         : TopViewMode::BARS;
      showingExpandedToday = savedExpanded;
      expandedMetric = (savedExpMetric == static_cast<uint8_t>(ExpandedMetric::NOW))
         ? ExpandedMetric::NOW
         : ExpandedMetric::TODAY;
      displayUnit = (savedUnit == static_cast<uint8_t>(DisplayUnit::COST))
         ? DisplayUnit::COST
         : DisplayUnit::KW;
      expandedUnit = (savedExpUnit < NUM_EXPANDED_UNITS)
         ? static_cast<ExpandedUnit>(savedExpUnit)
         : ((displayUnit == DisplayUnit::COST) ? ExpandedUnit::COST : ExpandedUnit::KWH);
      ratePerKwh = (std::isfinite(savedRate) && savedRate > 0.0f && savedRate <= MAX_RATE_PER_KWH)
         ? savedRate
         : DEFAULT_RATE_PER_KWH;
   }
}

///
/// <summary>
/// Persists the current top view mode, expanded view toggle and metric, display units, and electricity rate to Preferences.
/// </summary>
///
void saveViewPreferences()
{
   sketch.arduino.preferences.begin(PREFERENCES_NAMESPACE, false);
   sketch.arduino.preferences.putUChar(NOW_VIEW_PREF_KEY, static_cast<uint8_t>(topViewMode));
   sketch.arduino.preferences.putBool(EXPANDED_VIEW_PREF_KEY, showingExpandedToday);
   sketch.arduino.preferences.putUChar(EXPANDED_METRIC_PREF_KEY, static_cast<uint8_t>(expandedMetric));
   sketch.arduino.preferences.putUChar(UNIT_PREF_KEY, static_cast<uint8_t>(displayUnit));
   sketch.arduino.preferences.putUChar(EXPANDED_UNIT_PREF_KEY, static_cast<uint8_t>(expandedUnit));
   sketch.arduino.preferences.putFloat(RATE_PREF_KEY, ratePerKwh);
   sketch.arduino.preferences.end();
}

///
/// <summary>
/// Loads the persisted Today Summary chart samples from Preferences if they match today's
/// local calendar day; otherwise resets the stored samples for the new day.
/// </summary>
///
void loadTodayChartHistory()
{
   clearTodayChartSamples();
   resetTodayColumnAccumulator();
   todayChartPrefsDirty = false;

   int32_t todayId = currentLocalDayId();
   uint16_t numCols = min(todayChart->getNumBars(), MAX_TODAY_CHART_COLS);
   size_t expectedBytes = static_cast<size_t>(numCols) * sizeof(TodayChartSample);
   int32_t savedDayId = -1;
   size_t savedBytes = 0;

   if (sketch.arduino.preferences.begin(PREFERENCES_NAMESPACE, false))
   {
      if (sketch.arduino.preferences.isKey(LEGACY_TODAY_CHART_BINS_PREF_KEY))
      {
         sketch.arduino.preferences.remove(LEGACY_TODAY_CHART_BINS_PREF_KEY);
      }

      savedDayId = sketch.arduino.preferences.getInt(TODAY_CHART_DAY_PREF_KEY, -1);
      savedBytes = sketch.arduino.preferences.getBytesLength(TODAY_CHART_BINS_PREF_KEY);
      if (todayId >= 0 && savedDayId == todayId && savedBytes == expectedBytes)
      {
         sketch.arduino.preferences.getBytes(TODAY_CHART_BINS_PREF_KEY, todayChartSamples.data(), expectedBytes);
         sketch.arduino.preferences.end();
         todayChartDayId = todayId;

         uint16_t populatedCols = 0;
         for (uint16_t i = 0; i < numCols; i++)
         {
            if (todayChartSamples[i].prodHundredthsKw != EMPTY_HUNDREDTHS_KW &&
                todayChartSamples[i].consHundredthsKw != EMPTY_HUNDREDTHS_KW)
            {
               populatedCols++;
            }
         }
         std::ostringstream msg;
         msg << "Loaded Today chart: " << populatedCols << "/" << numCols << " cols (day " << todayId << ")";
         Logger.log(msg.str());
         return;
      }
      sketch.arduino.preferences.end();
   }

   std::ostringstream msg;
   msg << "Today chart not loaded (todayId=" << todayId
       << ", savedDayId=" << savedDayId
       << ", savedBytes=" << savedBytes
       << ", expectedBytes=" << expectedBytes << ")";
   Logger.log(msg.str());

   if (todayId >= 0)
   {
      resetTodayChartHistory(todayId);
   }
}

///
/// <summary>
/// Updates a Today Summary chart column sample in memory whenever its 0.01 kW rounded
/// average values change, flagging Preferences for persistence.
/// </summary>
/// <param name="colIndex">Zero-based column index in todayChart.</param>
/// <param name="prodKw">Average solar production over the column in kW.</param>
/// <param name="consKw">Average home consumption over the column in kW.</param>
/// <returns>True if the recorded hundredths-of-kW sample changed; otherwise false.</returns>
///
bool updateTodayChartSample(uint16_t colIndex, float prodKw, float consKw)
{
   uint16_t numCols = min(todayChart->getNumBars(), MAX_TODAY_CHART_COLS);
   if (colIndex >= numCols)
   {
      return false;
   }

   uint16_t prodHundredths = static_cast<uint16_t>(std::clamp(std::lround(prodKw * 100.0f), 0L, 65534L));
   uint16_t consHundredths = static_cast<uint16_t>(std::clamp(std::lround(consKw * 100.0f), 0L, 65534L));

   TodayChartSample& existing = todayChartSamples[colIndex];
   if (existing.prodHundredthsKw == prodHundredths && existing.consHundredthsKw == consHundredths)
   {
      return false;
   }

   existing.prodHundredthsKw = prodHundredths;
   existing.consHundredthsKw = consHundredths;
   todayChartPrefsDirty = true;
   return true;
}

///
/// <summary>
/// Samples live solar production and home consumption into the active 24-hour Today Summary
/// column average, handles local midnight rollover, persists history to Preferences on
/// column transitions and periodically, and redraws the Today Summary chart when active.
/// </summary>
///
void sampleTodayChart()
{
   if (!TimeSync::isSynced())
   {
      return;
   }

   int32_t dayId = currentLocalDayId();
   if (todayChartDayId < 0)
   {
      loadTodayChartHistory();
      todayChart->clear();
      populateTodayChartFromSamples();
      todayPersistTimer.reset();
      if (!showingSettings && !showingExpandedToday && topViewMode == TopViewMode::TODAY_HISTORY)
      {
         todayChart->reset();
         todayChart->draw(&sketch.arduino.display);
         drawTodayGridLines();
      }
   }
   else if (todayChartDayId != dayId)
   {
      todayChart->clear();
      resetTodayChartHistory(dayId);
      todayPersistTimer.reset();
      if (!showingSettings && !showingExpandedToday && topViewMode == TopViewMode::TODAY_HISTORY)
      {
         todayChart->reset();
         todayChart->draw(&sketch.arduino.display);
         drawTodayGridLines();
      }
   }

   uint16_t numCols = todayChart->getNumBars();
   if (numCols == 0 ||
       std::isnan(latestReadings.productionKw) ||
       std::isnan(latestReadings.consumptionKw))
   {
      return;
   }

   time_t now = time(nullptr);
   struct tm timeInfo;
   localtime_r(&now, &timeInfo);
   uint32_t secondsSinceMidnight =
      static_cast<uint32_t>(timeInfo.tm_hour) * 3600UL +
      static_cast<uint32_t>(timeInfo.tm_min) * 60UL +
      static_cast<uint32_t>(timeInfo.tm_sec);

   uint16_t colIndex = static_cast<uint16_t>(
      min(static_cast<uint32_t>(numCols - 1), (secondsSinceMidnight * numCols) / SECONDS_PER_DAY));

   bool colAdvanced = (todayActiveCol >= 0 && colIndex != static_cast<uint16_t>(todayActiveCol));
   if (colAdvanced && todayChartPrefsDirty)
   {
      saveTodayChartHistory();
      todayPersistTimer.reset();
   }

   if (todayActiveCol != static_cast<int32_t>(colIndex))
   {
      todayActiveCol = colIndex;
      todayColProdSum = 0.0f;
      todayColConsSum = 0.0f;
      todayColSamples = 0;
   }

   todayColProdSum += latestReadings.productionKw;
   todayColConsSum += latestReadings.consumptionKw;
   todayColSamples++;

   float invSamples = 1.0f / static_cast<float>(todayColSamples);
   float avgProdKw = todayColProdSum * invSamples;
   float avgConsKw = todayColConsSum * invSamples;

   if (updateTodayChartSample(colIndex, avgProdKw, avgConsKw))
   {
      const TodayChartSample& sample = todayChartSamples[colIndex];
      todayChart->setAt(
         colIndex,
         0.0f,
         sample.prodHundredthsKw * 0.01f,
         sample.consHundredthsKw * 0.01f);
      if (!showingSettings && !showingExpandedToday && topViewMode == TopViewMode::TODAY_HISTORY)
      {
         todayChart->draw(&sketch.arduino.display);
         drawTodayGridLines();
      }
   }

   if (todayChartPrefsDirty && todayPersistTimer.ready())
   {
      saveTodayChartHistory();
   }
}

///
/// <summary>
/// Draws the right-aligned left-side labels (Solar, Total, HVAC, and Net) and resets the
/// bar and value widgets for a 4-row MultiBar section.
/// </summary>
/// <param name="layout">Laid-out multi-bar widgets and row coordinates.</param>
/// <param name="values">Three right-aligned DisplayValue widgets for Solar, Total, and HVAC.</param>
/// <param name="netValueWidget">Right-aligned DisplayValue widget for the signed Net readout.</param>
/// <param name="yesterdayValues">Optional three right-aligned yesterday DisplayValue widgets.</param>
/// <param name="netYesterdayWidget">Optional right-aligned yesterday Net DisplayValue widget.</param>
///
void renderMultiBarStatic(
   const MultiBarLayout& layout,
   std::array<DisplayValue, NUM_MULTI_BARS>* values,
   DisplayValue* netValueWidget,
   std::array<DisplayValue, NUM_MULTI_BARS>* yesterdayValues = nullptr,
   DisplayValue* netYesterdayWidget = nullptr)
{
   ASSERT(values != nullptr);
   ASSERT(netValueWidget != nullptr);
   ASSERT(layout.netBar != nullptr);

   int16_t charWidth = sketch.arduino.charW(TABLE_TEXT_SIZE);
   int16_t labelRightX = contentLeftX + MULTI_BAR_LABEL_CHARS * charWidth;

   sketch.arduino.setTextSize(TABLE_TEXT_SIZE);
   for (uint8_t i = 0; i < NUM_MULTI_BARS; i++)
   {
      ASSERT(layout.bars[i] != nullptr);

      int16_t labelX = labelRightX - static_cast<int16_t>(strlen(MULTI_BAR_LABELS[i])) * charWidth;
      sketch.arduino.setCursor(labelX, layout.barTextY[i]);
      sketch.arduino.print(MULTI_BAR_LABELS[i], Color::GRAY);
      layout.bars[i]->reset();
      (*values)[i].invalidate();
      if (layout.showYesterday && yesterdayValues != nullptr)
      {
         (*yesterdayValues)[i].invalidate();
      }
   }

   int16_t netLabelX = labelRightX - static_cast<int16_t>(strlen("Net")) * charWidth;
   sketch.arduino.setCursor(netLabelX, layout.netBarTextY);
   sketch.arduino.print("Net", Color::GRAY);
   layout.netBar->reset();
   netValueWidget->invalidate();
   if (layout.showYesterday && netYesterdayWidget != nullptr)
   {
      netYesterdayWidget->invalidate();
   }
}

#ifdef ARDUINO_TOUCH_SUPPORTED
///
/// <summary>
/// Draws the settings gear icon in the upper-right corner of the main display.
/// </summary>
///
void drawGear()
{
   const uint16_t color = static_cast<uint16_t>(Color::GRAY);

   constexpr uint8_t NUM_TEETH = 8;
   for (uint8_t i = 0; i < NUM_TEETH; i++)
   {
      const float angle = i * 2.0f * static_cast<float>(M_PI) / NUM_TEETH;
      sketch.arduino.display.fillCircle(
         gearCenterX + static_cast<int16_t>(std::lround(gearRadius * 0.8f * std::cos(angle))),
         gearCenterY + static_cast<int16_t>(std::lround(gearRadius * 0.8f * std::sin(angle))),
         max<int16_t>(2, gearRadius / 5),
         color);
   }

   sketch.arduino.display.fillCircle(gearCenterX, gearCenterY, gearRadius * 7 / 10, color);
   sketch.arduino.display.fillCircle(gearCenterX, gearCenterY, gearRadius * 3 / 10, static_cast<uint16_t>(Color::BLACK));
}

///
/// <summary>
/// Draws a pencil edit icon centered at (cx, cy).
/// </summary>
/// <param name="cx">Center X coordinate.</param>
/// <param name="cy">Center Y coordinate.</param>
/// <param name="color">Icon stroke color.</param>
///
void drawEditIcon(int16_t cx, int16_t cy, Color color)
{
   const uint16_t c = static_cast<uint16_t>(color);
   const int16_t x0 = cx - 9;
   const int16_t y0 = cy + 9;

   // Pencil shaft (diagonal body from bottom-left to top-right)
   sketch.arduino.display.drawLine(x0 + 3, y0 - 7, x0 + 13, y0 - 17, c);
   sketch.arduino.display.drawLine(x0 + 7, y0 - 3, x0 + 17, y0 - 13, c);
   sketch.arduino.display.drawLine(x0 + 13, y0 - 17, x0 + 17, y0 - 13, c);
   sketch.arduino.display.drawLine(x0 + 11, y0 - 15, x0 + 15, y0 - 11, c);
   sketch.arduino.display.drawLine(x0 + 3, y0 - 7, x0 + 7, y0 - 3, c);

   // Pencil tip (pointing to bottom-left)
   sketch.arduino.display.drawLine(x0 + 3, y0 - 7, x0, y0, c);
   sketch.arduino.display.drawLine(x0 + 7, y0 - 3, x0, y0, c);
}

///
/// <summary>
/// Draws the editable electricity rate box on the Settings screen.
/// </summary>
///
void drawSettingsRateBox()
{
   sketch.arduino.display.fillRoundRect(
      rateBoxRect.x,
      rateBoxRect.y,
      rateBoxRect.width,
      rateBoxRect.height,
      SETTINGS_CORNER_RADIUS_PX,
      static_cast<uint16_t>(Color::DARKBLUE));
   sketch.arduino.display.drawRoundRect(
      rateBoxRect.x,
      rateBoxRect.y,
      rateBoxRect.width,
      rateBoxRect.height,
      SETTINGS_CORNER_RADIUS_PX,
      static_cast<uint16_t>(Color::WHITE));

   std::string rateText = "$" + formatRateValue(ratePerKwh) + "/kWh";
   sketch.arduino.setTextSize(settingsButtonTextSize);
   const int16_t textH = sketch.arduino.charH(settingsButtonTextSize);
   const int16_t tw = sketch.arduino.display.textWidth(rateText.c_str());
   sketch.arduino.display.setTextColor(static_cast<uint16_t>(Color::WHITE), static_cast<uint16_t>(Color::DARKBLUE));
   sketch.arduino.display.setCursor(
      rateBoxRect.x + (rateBoxRect.width - tw) / 2,
      rateBoxRect.y + (rateBoxRect.height - textH) / 2);
   sketch.arduino.display.print(rateText.c_str());

   drawEditIcon(rateBoxRect.right() - 28, rateBoxRect.y + rateBoxRect.height / 2, Color::LIGHTGRAY);
}

///
/// <summary>
/// Renders the full touch Settings screen for editing the electricity rate ($/kWh).
/// </summary>
///
void drawSettingsScreen()
{
   const int16_t displayWidth = sketch.arduino.width();
   const int16_t displayHeight = sketch.arduino.height();
   const int16_t contentW = displayWidth - 2 * SETTINGS_MARGIN_X;

   sketch.arduino.clearDisplay();

   // Screen heading
   sketch.arduino.setTextSize(HEADING_TEXT_SIZE);
   sketch.arduino.setCursor(SETTINGS_MARGIN_X, 8);
   sketch.arduino.println("Settings", Color::HEADING);

   const int16_t titleH = sketch.arduino.charH(HEADING_TEXT_SIZE);
   const int16_t labelH = sketch.arduino.charH(TABLE_TEXT_SIZE);
   int16_t y = 8 + titleH + SETTINGS_GAP_PX;

   const int16_t bottomMargin = 12;
   const int16_t overhead = (labelH + 4) + SETTINGS_SECTION_GAP_PX + bottomMargin;
   const int16_t availH = displayHeight - y - overhead;
   const int16_t boxH = constrain(static_cast<int16_t>(availH / 2), static_cast<int16_t>(labelH + 14), static_cast<int16_t>(56));

   settingsButtonTextSize = (sketch.arduino.charH(DEFAULT_TEXT_SIZE) + 12 <= boxH)
      ? DEFAULT_TEXT_SIZE
      : TABLE_TEXT_SIZE;

   // Electricity rate editor box
   sketch.arduino.setTextSize(TABLE_TEXT_SIZE);
   sketch.arduino.setCursor(SETTINGS_MARGIN_X, y);
   sketch.arduino.println("Rate", Color::SUB_LABEL);
   y += labelH + 4;

   rateBoxRect = Rect16(SETTINGS_MARGIN_X, y, contentW, boxH);
   drawSettingsRateBox();

   // OK button anchored near the bottom
   const int16_t okY = max<int16_t>(rateBoxRect.bottom() + SETTINGS_SECTION_GAP_PX, displayHeight - bottomMargin - boxH);
   okBoxRect = Rect16(SETTINGS_MARGIN_X, okY, contentW, boxH);

   sketch.arduino.display.fillRoundRect(okBoxRect.x, okBoxRect.y, okBoxRect.width, okBoxRect.height, SETTINGS_CORNER_RADIUS_PX, static_cast<uint16_t>(Color::DARKGREEN));
   sketch.arduino.display.drawRoundRect(okBoxRect.x, okBoxRect.y, okBoxRect.width, okBoxRect.height, SETTINGS_CORNER_RADIUS_PX, static_cast<uint16_t>(Color::WHITE));

   sketch.arduino.setTextSize(settingsButtonTextSize);
   const int16_t okTextH = sketch.arduino.charH(settingsButtonTextSize);
   const int16_t okTw = sketch.arduino.display.textWidth("OK");
   sketch.arduino.display.setTextColor(static_cast<uint16_t>(Color::WHITE), static_cast<uint16_t>(Color::DARKGREEN));
   sketch.arduino.display.setCursor(okBoxRect.x + (okBoxRect.width - okTw) / 2, okBoxRect.y + (okBoxRect.height - okTextH) / 2);
   sketch.arduino.display.print("OK");
}

///
/// <summary>
/// Opens the on-screen touch numeric keypad to edit the electricity rate ($/kWh) and
/// persists any valid positive rate to Preferences immediately.
/// </summary>
///
void editRateTouch()
{
   std::string promptTitle = "Rate ($/kWh)";
   String initialText = formatRateValue(ratePerKwh).c_str();

   while (true)
   {
      bool cancelled = false;
      String entered = sketch.arduino.promptTouchNumber(
         promptTitle.c_str(),
         initialText,
         true,
         SETTINGS_PROMPT_TIMEOUT_M * 60UL * 1000UL,
         true,
         false,
         &cancelled);
      if (cancelled)
      {
         return;
      }

      entered.trim();
      char* endPtr = nullptr;
      float parsedRate = std::strtof(entered.c_str(), &endPtr);
      if (endPtr != entered.c_str() && *endPtr == '\0' &&
          std::isfinite(parsedRate) && parsedRate > 0.0f && parsedRate <= MAX_RATE_PER_KWH)
      {
         ratePerKwh = parsedRate;
         saveViewPreferences();
         return;
      }

      promptTitle = "Invalid - Rate ($/kWh)";
      initialText = entered;
   }
}
#endif

///
/// <summary>
/// Draws the static and initial dynamic content of the top (kW or $/hr) section (including
/// its mode-specific rotated heading) for the current topViewMode.
/// </summary>
/// <param name="clearArea">True to clear the top section and its rotated heading before drawing.</param>
///
void renderNowSection(bool clearArea)
{
   if (clearArea)
   {
      sketch.arduino.display.fillRect(
         0,
         nowSectionRect.y,
         sketch.arduino.width(),
         nowSectionRect.height,
         static_cast<uint16_t>(Color::BLACK));
   }

   const bool useCost = (displayUnit == DisplayUnit::COST);
   const char* topHeading = (topViewMode == TopViewMode::TODAY_HISTORY)
      ? (useCost ? TODAY_COST_RATE_SECTION_TEXT : TODAY_POWER_SECTION_TEXT)
      : (useCost ? NOW_COST_SECTION_TEXT : NOW_POWER_SECTION_TEXT);
   sketch.arduino.drawRotatedText(
      topHeading,
      headingColWidth / 2.0f,
      nowSectionRect.y + nowSectionRect.height / 2.0f,
      ROTATED_HEADING_ANGLE_DEG,
      sectionTextSize);

   if (topViewMode == TopViewMode::BARS)
   {
      renderMultiBarStatic(nowMultiBar, &nowBarValues, &nowNetBarValue);
   }
   else
   {
      std::string maxLabel = formatAxisMaxLabel(useCost ? (MAX_POWER_KW * ratePerKwh) : MAX_POWER_KW);
      drawChartLabels(todayChartRect, maxLabel.c_str(), "0", maxLabel.c_str());
      todayChart->reset();
      todayChart->draw(&sketch.arduino.display);
      drawTodayGridLines();

      nowSummaryRow.invalidate();
   }

   drawNowDynamic();
}

///
/// <summary>
/// Draws the static and initial dynamic content of the bottom (kWh or $) section (including
/// its rotated heading).
/// </summary>
/// <param name="clearArea">True to clear the bottom section and its rotated heading before drawing.</param>
///
void renderTodaySection(bool clearArea)
{
   if (clearArea)
   {
      sketch.arduino.display.fillRect(
         0,
         todaySectionRect.y,
         sketch.arduino.width(),
         todaySectionRect.height,
         static_cast<uint16_t>(Color::BLACK));
   }

   const bool useCost = (displayUnit == DisplayUnit::COST);
   const char* bottomHeading = useCost ? TODAY_COST_SECTION_TEXT : TODAY_ENERGY_SECTION_TEXT;
   sketch.arduino.drawRotatedText(
      bottomHeading,
      headingColWidth / 2.0f,
      todaySectionRect.y + todaySectionRect.height / 2.0f,
      ROTATED_HEADING_ANGLE_DEG,
      sectionTextSize);

   renderMultiBarStatic(
      todayMultiBar,
      &todayBarValues,
      &todayNetBarValue,
      &todayBarYesterdayValues,
      &todayNetBarYesterdayValue);

   drawTodayDynamic();
}

///
/// <summary>
/// Draws the static left-side summary labels (Solar, Total, and HVAC) in white, clears
/// cached dynamic circuit labels, and resets all 14 bar and value widgets for the
/// full-screen Details bar view.
/// </summary>
///
void renderExpandedTodayStatic()
{
   sketch.arduino.setTextSize(TABLE_TEXT_SIZE);

   constexpr std::array<uint8_t, NUM_EXPANDED_FIXED_ROWS> PARENT_ROWS = {
      EXPANDED_SOLAR_ROW,
      EXPANDED_TOTAL_ROW,
      EXPANDED_HVAC_ROW,
   };
   constexpr std::array<const char*, NUM_EXPANDED_FIXED_ROWS> PARENT_LABELS = {
      SOLAR_ITEM,
      TOTAL_ITEM,
      HVAC_ITEM,
   };

   for (uint8_t i = 0; i < NUM_EXPANDED_FIXED_ROWS; i++)
   {
      uint8_t row = PARENT_ROWS[i];
      sketch.arduino.setCursor(expandedBarLayout.labelLeftX, expandedBarLayout.barTextY[row]);
      sketch.arduino.print(PARENT_LABELS[i], Color::WHITE);
   }

   if (expandedBarLayout.groupDividerY >= 0)
   {
      sketch.arduino.display.drawFastHLine(
         expandedSectionRect.x,
         expandedBarLayout.groupDividerY,
         expandedSectionRect.width,
         static_cast<uint16_t>(Color::DARKGRAY));
   }

   for (uint8_t i = 0; i < NUM_EXPANDED_BARS; i++)
   {
      ASSERT(expandedBarLayout.bars[i] != nullptr);

      expandedBarLayout.drawnLabels[i] = "\x01";
      expandedBarLayout.bars[i]->reset();
      expandedBarValues[i].invalidate();
      expandedBarYesterdayValues[i].invalidate();
   }

   expandedBarLayout.lastScrollTotal = SIZE_MAX;
   expandedBarLayout.lastScrollOffset = SIZE_MAX;
}

///
/// <summary>
/// Draws the full-screen Details bar chart view (Solar, Total, and HVAC pinned at the top,
/// followed by scrollable globally sorted individual Item (Location) circuits, bars, and
/// right-aligned values).
/// </summary>
/// <param name="clearArea">True to clear the full expanded content area before drawing.</param>
///
void renderExpandedTodayView(bool clearArea)
{
   if (clearArea)
   {
      sketch.arduino.display.fillRect(
         0,
         expandedSectionRect.y,
         sketch.arduino.width(),
         sketch.arduino.height() - expandedSectionRect.y,
         static_cast<uint16_t>(Color::BLACK));
   }

   renderExpandedTodayStatic();
   drawExpandedTodayDynamic();
}

///
/// <summary>
/// Clears any leftover pixels in the right-aligned expanded value columns when switching
/// between unit formats of different widths, without touching the bars or scrollbar.
/// </summary>
/// <param name="rowHeight">Character height for TABLE_TEXT_SIZE.</param>
///
void clearExpandedBarValueOverhang(int16_t rowHeight)
{
   int16_t contentRightX = expandedBarLayout.contentRightX;
   const bool showYesterday = (expandedMetric == ExpandedMetric::TODAY) && expandedBarLayout.showYesterday;
   for (uint8_t i = 0; i < NUM_EXPANDED_BARS; i++)
   {
      int16_t clearWidth = showYesterday
         ? (contentRightX - expandedBarLayout.valuesLeftX)
         : ((contentRightX - expandedBarValues[i].width()) - expandedBarLayout.valuesLeftX);
      if (clearWidth > 0)
      {
         sketch.arduino.display.fillRect(
            expandedBarLayout.valuesLeftX,
            expandedBarLayout.barTextY[i],
            clearWidth,
            rowHeight,
            static_cast<uint16_t>(Color::BLACK));
      }
      if (showYesterday)
      {
         expandedBarValues[i].invalidate();
         expandedBarYesterdayValues[i].invalidate();
      }
   }
}

///
/// <summary>
/// Clears any leftover pixels to the left of narrower right-aligned MultiBar values when
/// switching between unit formats of different widths, without touching the bars or blanking
/// the pixels that the new value sprites are about to overwrite.
/// </summary>
/// <param name="layout">MultiBar layout providing row Y positions.</param>
/// <param name="values">Three right-aligned component DisplayValue widgets.</param>
/// <param name="netValueWidget">Right-aligned Net DisplayValue widget.</param>
/// <param name="displayWidth">Full display width in pixels.</param>
/// <param name="rowHeight">Character height for TABLE_TEXT_SIZE.</param>
///
void clearMultiBarValueOverhang(
   const MultiBarLayout& layout,
   const std::array<DisplayValue, NUM_MULTI_BARS>& values,
   const DisplayValue& netValueWidget,
   int16_t valuesLeftX,
   int16_t displayWidth,
   int16_t rowHeight)
{
   for (uint8_t i = 0; i < NUM_MULTI_BARS; i++)
   {
      int16_t clearWidth = layout.showYesterday
         ? (displayWidth - valuesLeftX)
         : ((displayWidth - values[i].width()) - valuesLeftX);
      if (clearWidth > 0)
      {
         sketch.arduino.display.fillRect(
            valuesLeftX,
            layout.barTextY[i],
            clearWidth,
            rowHeight,
            static_cast<uint16_t>(Color::BLACK));
      }
   }

   int16_t netClearWidth = layout.showYesterday
      ? (displayWidth - valuesLeftX)
      : ((displayWidth - netValueWidget.width()) - valuesLeftX);
   if (netClearWidth > 0)
   {
      sketch.arduino.display.fillRect(
         valuesLeftX,
         layout.netBarTextY,
         netClearWidth,
         rowHeight,
         static_cast<uint16_t>(Color::BLACK));
   }
}

///
/// <summary>
/// Cycles the active display units (kWh -> $ -> % of Total in the expanded Details view,
/// or kW/kWh <-> $/hr/$ in the dual-section view), saves the preference, updates all value
/// formats, and refreshes only the changed headings, numeric readouts, and axis scale
/// labels without clearing the bars or 24-hour chart.
/// </summary>
///
void toggleDisplayUnit()
{
   int16_t displayWidth = sketch.arduino.width();
   int16_t rowHeight = sketch.arduino.charH(TABLE_TEXT_SIZE);

   if (showingExpandedToday)
   {
      expandedUnit = static_cast<ExpandedUnit>((static_cast<uint8_t>(expandedUnit) + 1) % NUM_EXPANDED_UNITS);
      displayUnit = (expandedUnit == ExpandedUnit::KWH) ? DisplayUnit::KW : DisplayUnit::COST;
      saveViewPreferences();
      applyExpandedUnitFormats();
      clearExpandedBarValueOverhang(rowHeight);
      drawTitleNet();
      drawExpandedTodayDynamic();
      return;
   }

   displayUnit = (displayUnit == DisplayUnit::KW) ? DisplayUnit::COST : DisplayUnit::KW;
   expandedUnit = (displayUnit == DisplayUnit::COST) ? ExpandedUnit::COST : ExpandedUnit::KWH;
   saveViewPreferences();
   applyMainUnitFormats();

   const bool useCost = (displayUnit == DisplayUnit::COST);

   // Top section rotated heading
   sketch.arduino.display.fillRect(
      0,
      nowSectionRect.y,
      headingColWidth,
      nowSectionRect.height,
      static_cast<uint16_t>(Color::BLACK));
   const char* topHeading = (topViewMode == TopViewMode::TODAY_HISTORY)
      ? (useCost ? TODAY_COST_RATE_SECTION_TEXT : TODAY_POWER_SECTION_TEXT)
      : (useCost ? NOW_COST_SECTION_TEXT : NOW_POWER_SECTION_TEXT);
   sketch.arduino.drawRotatedText(
      topHeading,
      headingColWidth / 2.0f,
      nowSectionRect.y + nowSectionRect.height / 2.0f,
      ROTATED_HEADING_ANGLE_DEG,
      sectionTextSize);

   // Top section numbers and scale labels (bars/chart left untouched)
   if (topViewMode == TopViewMode::BARS)
   {
      clearMultiBarValueOverhang(nowMultiBar, nowBarValues, nowNetBarValue, multiBarValuesLeftX, displayWidth, rowHeight);
   }
   else
   {
      std::string maxLabel = formatAxisMaxLabel(useCost ? (MAX_POWER_KW * ratePerKwh) : MAX_POWER_KW);
      sketch.arduino.display.fillRect(
         contentLeftX,
         todayChartRect.y,
         chartLabelRightX - contentLeftX,
         todayChartRect.height,
         static_cast<uint16_t>(Color::BLACK));
      drawChartLabels(todayChartRect, maxLabel.c_str(), "0", maxLabel.c_str());

      sketch.arduino.display.fillRect(
         todayChartRect.x,
         nowSummaryRowY,
         todayChartRect.width,
         rowHeight,
         static_cast<uint16_t>(Color::BLACK));
      nowSummaryRow.invalidate();
   }

   drawNowDynamic();

   // Bottom section rotated heading
   sketch.arduino.display.fillRect(
      0,
      todaySectionRect.y,
      headingColWidth,
      todaySectionRect.height,
      static_cast<uint16_t>(Color::BLACK));
   const char* bottomHeading = useCost ? TODAY_COST_SECTION_TEXT : TODAY_ENERGY_SECTION_TEXT;
   sketch.arduino.drawRotatedText(
      bottomHeading,
      headingColWidth / 2.0f,
      todaySectionRect.y + todaySectionRect.height / 2.0f,
      ROTATED_HEADING_ANGLE_DEG,
      sectionTextSize);

   // Bottom section numbers (bars left untouched)
   clearMultiBarValueOverhang(todayMultiBar, todayBarValues, todayNetBarValue, todayMultiBarValuesLeftX, displayWidth, rowHeight);

   drawTitleNet();
   drawTodayDynamic();
}

///
/// <summary>
/// Draws the top-left screen heading ("Power" for the dual-section view, or a back arrow
/// and "Details" for the expanded Today bar view) and today's right-aligned net value in
/// the active table units, optionally clearing the title area first so the heading can
/// switch without flickering the settings gear icon.
/// </summary>
/// <param name="clearArea">True to clear titleTouchRect before printing the heading.</param>
///
void drawTitle(bool clearArea)
{
   if (clearArea)
   {
      sketch.arduino.display.fillRect(
         titleTouchRect.x,
         titleTouchRect.y,
         titleTouchRect.width,
         titleTouchRect.height,
         static_cast<uint16_t>(Color::BLACK));
      invalidateTitleNet();
   }

   sketch.arduino.setTextSize(HEADING_TEXT_SIZE);
   int16_t titleX = 0;
   if (showingExpandedToday)
   {
      int16_t titleHeight = sketch.arduino.charH(HEADING_TEXT_SIZE);
      int16_t stroke = max<int16_t>(2, titleHeight / 8);
      int16_t arrowTipX = 2;
      int16_t arrowEndX = arrowTipX + titleHeight * 9 / 16;
      // Align the arrow's vertical center with the uppercase 'D' glyph (excluding descender space).
      int16_t shaftTopY = (titleHeight * 7 / 16) - (stroke / 2);
      int16_t shaftBottomY = shaftTopY + stroke - 1;
      int16_t upperTipY = shaftTopY + (stroke - 1) / 2;
      int16_t lowerTipY = shaftBottomY - (stroke - 1) / 2;
      int16_t arrowHeadSize = titleHeight * 9 / 32;
      int16_t diagWidth = stroke + 1;
      uint16_t color = static_cast<uint16_t>(Color::HEADING);

      sketch.arduino.display.fillRect(arrowTipX + 1, shaftTopY, arrowEndX - arrowTipX, stroke, color);
      for (int16_t dx = 0; dx < diagWidth; dx++)
      {
         sketch.arduino.display.drawLine(
            arrowTipX + dx, upperTipY,
            arrowTipX + arrowHeadSize + dx, upperTipY - arrowHeadSize,
            color);
         sketch.arduino.display.drawLine(
            arrowTipX + dx, lowerTipY,
            arrowTipX + arrowHeadSize + dx, lowerTipY + arrowHeadSize,
            color);
      }

      titleX = arrowEndX + sketch.arduino.charW(HEADING_TEXT_SIZE) / 2;
   }
   const char* titleText = showingExpandedToday
      ? ((expandedMetric == ExpandedMetric::NOW) ? DETAILS_NOW_TITLE_TEXT : DETAILS_TODAY_TITLE_TEXT)
      : MAIN_TITLE_TEXT;
   sketch.arduino.setCursor(titleX, 0);
   sketch.arduino.println(titleText, Color::HEADING);

   drawTitleNet();
}

///
/// <summary>
/// Draws the static screen elements (title, settings gear icon, section headings, and active
/// section views) and refreshes all dynamic fields and charts for a full redraw.
/// </summary>
///
void drawStatic()
{
   static bool firstDraw = true;

   telemetryHandler.needsFullRedraw = false;
   sketch.arduino.clearDisplay();

   // Top screen title
   drawTitle(false);

#ifdef ARDUINO_TOUCH_SUPPORTED
   drawGear();
#endif

   if (firstDraw)
   {
      firstDraw = false;
      todayChart->clear();
      populateTodayChartFromSamples();
      chartSampleTimer.reset();
      todayPersistTimer.reset();
   }

   if (showingExpandedToday)
   {
      renderExpandedTodayView(false);
   }
   else
   {
      renderNowSection(false);
      renderTodaySection(false);
   }
}

///
/// <summary>
/// Toggles between the dual-section main view and the full-screen Details view, resetting
/// the scroll position and dynamic circuit maps, updating telemetry filters, and redrawing
/// the heading and content area.
/// </summary>
///
void toggleExpandedTodayView()
{
   showingExpandedToday = !showingExpandedToday;
   expandedScrollOffset = 0;
   expandedMaxScrollOffset = 0;
   saveViewPreferences();
   powerCircuits.clear();
   dailyCircuits.clear();
   yesterdayCircuits.clear();
   if (showingExpandedToday)
   {
      if (!expandedFormatsApplied ||
          appliedExpandedUnit != expandedUnit ||
          appliedExpandedMetric != expandedMetric ||
          (expandedMetric == ExpandedMetric::TODAY && appliedExpandedEnergyBarMax != activeEnergyBarMax))
      {
         applyExpandedUnitFormats();
      }
   }
   else if (!mainFormatsApplied || appliedMainUnit != displayUnit)
   {
      applyMainUnitFormats();
   }
   telemetryHandler.syncFilters(sketch.getClient());
   drawTitle(true);
   sketch.arduino.display.fillRect(
      0,
      expandedSectionRect.y,
      sketch.arduino.width(),
      sketch.arduino.height() - expandedSectionRect.y,
      static_cast<uint16_t>(Color::BLACK));
   if (showingExpandedToday)
   {
      renderExpandedTodayView(false);
   }
   else
   {
      renderNowSection(false);
      renderTodaySection(false);
   }
}

///
/// <summary>
/// Polls the touch panel for debounced taps on the upper-right settings gear, the Settings
/// screen controls, the top heading (to toggle between the main view and "Details"),
/// the bar-chart values column (to cycle units), the top/bottom main view sections, and
/// vertical drag-to-scroll gestures in the Details list.
/// </summary>
///
void handleTouch()
{
   Point16 touchPt;
   bool tapped = false;
   bool touched = sketch.arduino.pollTouch(&touchPt, &tapped);

   if (!showingExpandedToday || showingSettings)
   {
      expandedTouch.active = false;
      expandedTouch.dragging = false;
      expandedTouch.tapEligible = false;
      expandedTouch.wasTouching = touched;

      if (!tapped)
      {
         return;
      }

#ifdef ARDUINO_TOUCH_SUPPORTED
      if (showingSettings)
      {
         if (rateBoxRect.contains(touchPt))
         {
            editRateTouch();
            drawSettingsScreen();
         }
         else if (okBoxRect.contains(touchPt))
         {
            showingSettings = false;
            drawStatic();
         }
         return;
      }

      if (gearTouchRect.contains(touchPt))
      {
         showingSettings = true;
         drawSettingsScreen();
         return;
      }
#endif

      if (titleTouchRect.contains(touchPt))
      {
         toggleExpandedTodayView();
         expandedTouch.wasTouching = true;
         return;
      }

      if (nowTouchRect.contains(touchPt))
      {
         if (topViewMode == TopViewMode::BARS && touchPt.x >= multiBarValuesLeftX)
         {
            toggleDisplayUnit();
         }
         else
         {
            topViewMode = (topViewMode == TopViewMode::BARS)
               ? TopViewMode::TODAY_HISTORY
               : TopViewMode::BARS;
            saveViewPreferences();
            renderNowSection(true);
         }
      }
      else if (todayTouchRect.contains(touchPt))
      {
         if (touchPt.x >= todayMultiBarValuesLeftX)
         {
            toggleDisplayUnit();
         }
      }
      return;
   }

   if (tapped)
   {
#ifdef ARDUINO_TOUCH_SUPPORTED
      if (gearTouchRect.contains(touchPt))
      {
         expandedTouch.active = false;
         expandedTouch.dragging = false;
         expandedTouch.tapEligible = false;
         expandedTouch.wasTouching = touched;
         showingSettings = true;
         drawSettingsScreen();
         return;
      }
#endif

      if (titleTouchRect.contains(touchPt))
      {
         expandedTouch.active = false;
         expandedTouch.dragging = false;
         expandedTouch.tapEligible = false;
         expandedTouch.wasTouching = touched;
         toggleExpandedTodayView();
         return;
      }
   }

   if (touched)
   {
      if (!expandedTouch.wasTouching && touchPt.y >= expandedSectionRect.y)
      {
         expandedTouch.active = true;
         expandedTouch.dragging = false;
         expandedTouch.tapEligible = tapped;
         expandedTouch.startPoint = touchPt;
         expandedTouch.anchorY = touchPt.y;
      }
      else if (expandedTouch.active)
      {
         int dyFromStart = touchPt.y - expandedTouch.startPoint.y;
         if (!expandedTouch.dragging && std::abs(dyFromStart) >= EXPANDED_DRAG_THRESHOLD_PX)
         {
            expandedTouch.dragging = true;
         }

         if (expandedTouch.dragging)
         {
            int16_t rowStepPx = max<int16_t>(1, expandedBarLayout.rowStepPx);
            int deltaY = expandedTouch.anchorY - touchPt.y;
            if (std::abs(deltaY) >= rowStepPx)
            {
               int32_t steps = deltaY / rowStepPx;
               int32_t desired = static_cast<int32_t>(expandedScrollOffset) + steps;
               int32_t clamped = std::clamp<int32_t>(desired, 0, static_cast<int32_t>(expandedMaxScrollOffset));
               if (desired != clamped)
               {
                  expandedTouch.anchorY = touchPt.y;
               }
               else
               {
                  expandedTouch.anchorY -= static_cast<int16_t>(steps * rowStepPx);
               }

               if (static_cast<size_t>(clamped) != expandedScrollOffset)
               {
                  expandedScrollOffset = static_cast<size_t>(clamped);
                  readingsDirty = false;
                  displayTimer.reset();
                  drawExpandedTodayDynamic();
               }
            }
         }
      }
   }
   else if (expandedTouch.active)
   {
      bool shouldTap = !expandedTouch.dragging && expandedTouch.tapEligible;
      Point16 tapPt = expandedTouch.startPoint;
      expandedTouch.active = false;
      expandedTouch.dragging = false;
      expandedTouch.tapEligible = false;

      if (shouldTap)
      {
         if (tapPt.x >= expandedBarLayout.valuesLeftX)
         {
            toggleDisplayUnit();
         }
         else
         {
            expandedMetric = (expandedMetric == ExpandedMetric::TODAY)
               ? ExpandedMetric::NOW
               : ExpandedMetric::TODAY;
            expandedScrollOffset = 0;
            saveViewPreferences();
            applyExpandedUnitFormats();
            drawTitle(true);
            renderExpandedTodayView(true);
         }
      }
   }

   expandedTouch.wasTouching = touched;
}

///
/// <summary>
/// Tracks or updates PowerHub circuits dynamically whenever TelemetryServer delivers a
/// topic metadata frame, adding topics carrying the "powerhub:shown" tag for live Power
/// or DailyEnergy, tracking per-circuit YesterdayEnergy topics, and removing any topic
/// whose tag was cleared.
/// </summary>
/// <param name="topic">Canonical slash-delimited telemetry topic name.</param>
/// <param name="metadata">Structured topic metadata including location, item, quantity, and tags.</param>
///
void onTelemetryTopic(const std::string& topic, const TelemetryTopicMetadata& metadata)
{
   if (!showingExpandedToday || !equalsIgnoreCase(metadata.group, TelemetryGroups::POWER))
   {
      return;
   }

   bool isPower = equalsIgnoreCase(metadata.quantity, TelemetryQuantities::POWER);
   bool isDaily = equalsIgnoreCase(metadata.quantity, TelemetryQuantities::DAILY_ENERGY);
   bool isYesterday = equalsIgnoreCase(metadata.quantity, TelemetryQuantities::YESTERDAY_ENERGY);
   if (!isPower && !isDaily && !isYesterday)
   {
      return;
   }

   bool isTotalItem = equalsIgnoreCase(metadata.item, TOTAL_ITEM);
   bool isHvac = metadata.location.empty() && equalsIgnoreCase(metadata.item, HVAC_ITEM);

   if (isYesterday)
   {
      bool isSummary = isTotalItem
         || isHvac
         || equalsIgnoreCase(metadata.item, SOLAR_ITEM);
      if (isSummary)
      {
         return;
      }

      auto it = yesterdayCircuits.find(topic);
      std::string itemName = !metadata.item.empty() ? metadata.item : topic;
      if (it != yesterdayCircuits.end())
      {
         it->second.location = metadata.location;
         it->second.item = itemName;
         readingsDirty = true;
      }
      else if (yesterdayCircuits.size() < MAX_TRACKED_CIRCUITS * 2)
      {
         yesterdayCircuits[topic] = { metadata.location, itemName, NAN };
         readingsDirty = true;
      }
      return;
   }

   std::map<std::string, TrackedCircuit>* targetMap = isPower ? &powerCircuits : &dailyCircuits;
   if (metadata.hasTag(POWERHUB_SHOWN_TAG) && !isTotalItem && !isHvac)
   {
      auto it = targetMap->find(topic);
      std::string itemName = !metadata.item.empty() ? metadata.item : topic;
      if (it != targetMap->end())
      {
         it->second.location = metadata.location;
         it->second.item = itemName;
         readingsDirty = true;
      }
      else if (targetMap->size() < MAX_TRACKED_CIRCUITS)
      {
         (*targetMap)[topic] = { metadata.location, itemName, NAN };
         readingsDirty = true;
      }
   }
   else if (targetMap->erase(topic) > 0)
   {
      readingsDirty = true;
   }
}

///
/// <summary>
/// Updates the latest scaled reading for any dynamically tracked PowerHub circuit matching
/// the incoming sample's topic string (converting live Watts to kW, keeping DailyEnergy
/// and YesterdayEnergy in kWh).
/// </summary>
/// <param name="topic">Canonical telemetry topic name of the incoming sample.</param>
/// <param name="value">Sample value (Watts for Power, kWh for DailyEnergy and YesterdayEnergy).</param>
/// <param name="dtMicros">Elapsed microseconds since the publisher's previous sample on this topic.</param>
///
void onTelemetryTopicSample(const std::string& topic, double value, int64_t dtMicros)
{
   (void)dtMicros;

   if (!showingExpandedToday || !std::isfinite(value))
   {
      return;
   }

   auto powerIt = powerCircuits.find(topic);
   if (powerIt != powerCircuits.end())
   {
      powerIt->second.value = max(0.0f, static_cast<float>(value / WATTS_PER_KW));
      readingsDirty = true;
      return;
   }

   auto dailyIt = dailyCircuits.find(topic);
   if (dailyIt != dailyCircuits.end())
   {
      dailyIt->second.value = max(0.0f, static_cast<float>(value));
      readingsDirty = true;
      return;
   }

   auto yestIt = yesterdayCircuits.find(topic);
   if (yestIt != yesterdayCircuits.end())
   {
      yestIt->second.value = max(0.0f, static_cast<float>(value));
      readingsDirty = true;
      return;
   }

   const TelemetryTopicMetadata* metadata = sketch.getClient()->getTopicMetadata(topic);
   if (metadata != nullptr)
   {
      onTelemetryTopic(topic, *metadata);
      auto pIt = powerCircuits.find(topic);
      if (pIt != powerCircuits.end())
      {
         pIt->second.value = max(0.0f, static_cast<float>(value / WATTS_PER_KW));
         readingsDirty = true;
      }
      else
      {
         auto dIt = dailyCircuits.find(topic);
         if (dIt != dailyCircuits.end())
         {
            dIt->second.value = max(0.0f, static_cast<float>(value));
            readingsDirty = true;
         }
         else
         {
            auto yIt = yesterdayCircuits.find(topic);
            if (yIt != yesterdayCircuits.end())
            {
               yIt->second.value = max(0.0f, static_cast<float>(value));
               readingsDirty = true;
            }
         }
      }
   }
}

///
/// <summary>
/// Receives incoming telemetry samples for solar, whole-home, and HVAC summary power and
/// daily/yesterday energy topics, converting live Watts readings to kW and keeping
/// daily/yesterday energy readings in kWh.
/// </summary>
/// <param name="metadata">Structured topic metadata identifying location, item, group, and quantity.</param>
/// <param name="value">Sample value (Watts for Power, kWh for DailyEnergy and YesterdayEnergy).</param>
/// <param name="dtMicros">Elapsed microseconds since the publisher's previous sample on this topic.</param>
///
void onTelemetrySample(const TelemetryTopicMetadata& metadata, double value, int64_t dtMicros)
{
   (void)dtMicros;

   if (!std::isfinite(value) || !equalsIgnoreCase(metadata.group, TelemetryGroups::POWER))
   {
      return;
   }

   bool isPower = equalsIgnoreCase(metadata.quantity, TelemetryQuantities::POWER);
   bool isDaily = equalsIgnoreCase(metadata.quantity, TelemetryQuantities::DAILY_ENERGY);
   bool isYesterday = equalsIgnoreCase(metadata.quantity, TelemetryQuantities::YESTERDAY_ENERGY);
   if (!isPower && !isDaily && !isYesterday)
   {
      return;
   }

   float scaledValue = max(0.0f, static_cast<float>(isPower ? (value / WATTS_PER_KW) : value));

   if (metadata.location.empty())
   {
      if (equalsIgnoreCase(metadata.item, SOLAR_ITEM))
      {
         if (isPower)
         {
            latestReadings.productionKw = scaledValue;
         }
         else if (isDaily)
         {
            latestReadings.productionTodayKwh = scaledValue;
         }
         else
         {
            latestReadings.productionYesterdayKwh = scaledValue;
         }
      }
      else if (equalsIgnoreCase(metadata.item, TOTAL_ITEM))
      {
         if (isPower)
         {
            latestReadings.consumptionKw = scaledValue;
         }
         else if (isDaily)
         {
            latestReadings.consumptionTodayKwh = scaledValue;
         }
         else
         {
            latestReadings.consumptionYesterdayKwh = scaledValue;
         }
      }
      else if (equalsIgnoreCase(metadata.item, HVAC_ITEM))
      {
         if (isPower)
         {
            latestReadings.hvacKw = scaledValue;
         }
         else if (isDaily)
         {
            latestReadings.hvacTodayKwh = scaledValue;
         }
         else
         {
            latestReadings.hvacYesterdayKwh = scaledValue;
         }
      }
      else
      {
         return;
      }
   }
   else if (equalsIgnoreCase(metadata.item, HVAC_ITEM) && (isPower || isDaily))
   {
      if (equalsIgnoreCase(metadata.location, HOUSE_LOCATION))
      {
         if (isPower)
         {
            latestReadings.houseHvacKw = scaledValue;
         }
         else
         {
            latestReadings.houseHvacTodayKwh = scaledValue;
         }
      }
      else if (equalsIgnoreCase(metadata.location, GARAGE_LOCATION))
      {
         if (isPower)
         {
            latestReadings.garageHvacKw = scaledValue;
         }
         else
         {
            latestReadings.garageHvacTodayKwh = scaledValue;
         }
      }
      else if (equalsIgnoreCase(metadata.location, BARN_LOCATION))
      {
         if (isPower)
         {
            latestReadings.barnHvacKw = scaledValue;
         }
         else
         {
            latestReadings.barnHvacTodayKwh = scaledValue;
         }
      }
      else
      {
         return;
      }
   }
   else
   {
      return;
   }

   if (!std::isnan(latestReadings.productionKw) && !std::isnan(latestReadings.consumptionKw))
   {
      float roundedProdKw = std::round(latestReadings.productionKw * 10.0f) / 10.0f;
      float roundedConsKw = std::round(latestReadings.consumptionKw * 10.0f) / 10.0f;
      netPowerKw = roundedProdKw - roundedConsKw;
   }

   if (!std::isnan(latestReadings.productionTodayKwh) && !std::isnan(latestReadings.consumptionTodayKwh))
   {
      float roundedProdKwh = std::round(latestReadings.productionTodayKwh * 10.0f) / 10.0f;
      float roundedConsKwh = std::round(latestReadings.consumptionTodayKwh * 10.0f) / 10.0f;
      netEnergyKwh = roundedProdKwh - roundedConsKwh;
   }

   if (!std::isnan(latestReadings.productionYesterdayKwh) && !std::isnan(latestReadings.consumptionYesterdayKwh))
   {
      float roundedProdYest = std::round(latestReadings.productionYesterdayKwh * 10.0f) / 10.0f;
      float roundedConsYest = std::round(latestReadings.consumptionYesterdayKwh * 10.0f) / 10.0f;
      netYesterdayEnergyKwh = roundedProdYest - roundedConsYest;
   }

   readingsDirty = true;
}

///
/// <summary>
/// Removes a hidden, retired, or expired PowerHub circuit topic from the dynamically
/// tracked Power, DailyEnergy, and YesterdayEnergy maps so it immediately disappears from
/// the Details view.
/// </summary>
/// <param name="topic">Canonical telemetry topic name of the removed topic.</param>
///
void onTelemetryTopicRemoved(const std::string& topic)
{
   bool removedPower = powerCircuits.erase(topic) > 0;
   bool removedDaily = dailyCircuits.erase(topic) > 0;
   bool removedYesterday = yesterdayCircuits.erase(topic) > 0;
   if (removedPower || removedDaily || removedYesterday)
   {
      readingsDirty = true;
   }
}

///
/// <summary>
/// Formats the latest solar and power telemetry readings as a human-readable string for
/// the DeviceServer "GetReadings" command.
/// </summary>
/// <returns>Formatted summary of live solar production, home consumption, HVAC usage, and daily energy.</returns>
///
std::string formatReadings()
{
   if (!latestReadings.hasAnyReading())
   {
      return "No telemetry readings received yet";
   }

   auto formatMetric = [](float value, const char* unit) -> std::string
   {
      if (std::isnan(value))
      {
         return std::string("--- ") + unit;
      }

      std::ostringstream out;
      out.setf(std::ios::fixed);
      out.precision(2);
      out << value << " " << unit;
      return out.str();
   };

   std::ostringstream stream;
   stream << "Solar: " << formatMetric(latestReadings.productionKw, "kW")
          << " (" << formatMetric(latestReadings.productionTodayKwh, "kWh today") << "), "
          << "Usage: " << formatMetric(latestReadings.consumptionKw, "kW")
          << " (" << formatMetric(latestReadings.consumptionTodayKwh, "kWh today") << "), "
          << "HVAC: " << formatMetric(latestReadings.hvacKw, "kW")
          << " (" << formatMetric(latestReadings.hvacTodayKwh, "kWh today") << "), "
          << "Net: " << formatMetric(netPowerKw, "kW")
          << " (" << formatMetric(netEnergyKwh, "kWh today") << ")";
   if (!std::isnan(latestReadings.productionYesterdayKwh) ||
      !std::isnan(latestReadings.consumptionYesterdayKwh) ||
      !std::isnan(latestReadings.hvacYesterdayKwh))
   {
      stream << ", Yesterday: Solar " << formatMetric(latestReadings.productionYesterdayKwh, "kWh")
             << ", Usage " << formatMetric(latestReadings.consumptionYesterdayKwh, "kWh")
             << ", HVAC " << formatMetric(latestReadings.hvacYesterdayKwh, "kWh")
             << ", Net " << formatMetric(netYesterdayEnergyKwh, "kWh");
   }
   return stream.str();
}

void setup()
{
   SerialX::begin();

   sketch.onReadings(formatReadings, "Reports the latest solar production and power consumption telemetry readings");
   sketch.begin();

   initLayout();
   loadViewPreferences();
   applyUnitFormats();
   loadTodayChartHistory();

   TelemetrySubscriber* client = sketch.beginTelemetry(buildTelemetryFilters(), &telemetryHandler);
   telemetryHandler.configure(client);

   sketch.completeInitialization();
   drawStatic();
}

void loop()
{
   sketch.loop();

   if (!telemetryHandler.needsFullRedraw || showingSettings)
   {
      handleTouch();
   }

   TelemetrySubscriber* client = sketch.getClient();
   if (!client->isStarted())
   {
      return;
   }

   if (!showingSettings)
   {
      if (telemetryHandler.needsFullRedraw)
      {
         drawStatic();
      }

      if (readingsDirty && displayTimer.ready())
      {
         readingsDirty = false;
         drawFields();
      }
   }

   if (chartSampleTimer.ready())
   {
      sampleTodayChart();
   }
}
