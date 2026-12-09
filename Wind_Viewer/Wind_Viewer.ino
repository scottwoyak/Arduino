//
// Wind Viewer
//
// Subscribes to live wind speed telemetry over a WebSocket connection and renders it as
// a moving bar chart across the bottom fifth of the display, with a windowed histogram
// (and current-value marker along its axis) filling the space between it and the header.
//
// The layout is computed at runtime from the display's dimensions, so the sketch runs on
// any display size, e.g. the Hosyond ESP32-S3 4" 480x320 display (Viewer board), the
// 240x135 display on the Feather ESP32-S3 TFT, or the Waveshare ESP32-S3-Touch-LCD-4.3B's
// 800x480 display.
//
// Behavior:
// - Connects to WiFi, then opens a WebSocket connection to the telemetry server and
//   receives live wind speed readings as they arrive.
// - Tracks a windowed histogram of readings and a moving bar chart of recent readings.
// - On telemetry disconnect/error, keeps retrying in the background (throttled logging)
//   instead of resetting the device; the display simply stops updating until it reconnects.
// - Checks for a firmware update periodically.
//

// Uncomment this to build for the Waveshare ESP32-S3-Touch-LCD-4.3B instead of the
// selected Visual Micro board (that board has no dedicated board package entry).
//#define ARDUINO_WAVESHARE_ESP32S3_TOUCH_LCD_43

// Declares which VLW font sizes this sketch actually uses (2 and 3 are always included;
// 4 for MAX_HEADER_TEXT_SIZE; 5 for DEFAULT_HEADING_SIZE on larger displays). Excluding
// unused sizes 1, 6, and 7 saves ~147 KB of flash so OTA updates fit in 1.9 MB partitions.
#define TEXT_SIZES_CUSTOM
#define TEXT_SIZE_4
#define TEXT_SIZE_5

#include <string>
#include <vector>

constexpr const char* SITE_OPTIONS[] = { "Lake", "Bragg" };
constexpr auto PREFERENCES_NAMESPACE = "WindViewer";

// Short display header ("Wind/<Site>"), built once the site is resolved in setup().
std::string headerTitle;

#include "ArduinoBoard.h"

#ifndef ARDUINO_DISPLAY_SUPPORTED
#error "This sketch requires a board with a display (e.g. Feather ESP32-S3 or Viewer)."
#include "WrongBoard.h"
#endif

#include "BarChart.h"
#include "ColorRange.h"
#include "LibraryVersion.h"
#include "MovingBarChart.h"
#include "SerialX.h"
#include "Status.h"
#include "Stopwatch.h"
#include "TelemetryClient.h"
#include "TimedHistogramChart.h"
#include "Timer.h"
#include "WiFiSettings.h"
#include "ViewerSketch.h"

// This sketch's own version (e.g. "1.0"); MakeVersion() appends the shared
// LIBRARY_VERSION build number so shared library changes bump every sketch's
// compiled VERSION without manually editing each sketch.
const auto VERSION = MakeVersion("1.4");
constexpr auto SKETCH_NAME = "Wind_Viewer";

// ----------- Telemetry
SketchConfig SKETCH_CONFIG = {
   .sketchName = SKETCH_NAME,
   .version = VERSION,
   .preferencesNamespace = PREFERENCES_NAMESPACE,
   .enableOTA = true,
};

TelemetryConfig TELEMETRY_CONFIG = {};

ViewerSketch sketch(SKETCH_CONFIG, TELEMETRY_CONFIG, SITE_OPTIONS);

Format speedFormat("##.# mph", Format::Alignment::RIGHT);
Format axisValueL("##.#", Format::Alignment::LEFT);
Format axisValueR("##.#", Format::Alignment::RIGHT);

// ----------- Display layout
// The layout is computed at runtime from the display's dimensions (see initLayout) so
// that the sketch runs on displays of different sizes, e.g. the 480x320 Viewer board
// and the 240x135 Feather ESP32-S3 TFT.
constexpr uint8_t MIN_TEXT_SIZE = 2;
constexpr uint8_t MAX_HEADER_TEXT_SIZE = 4;

constexpr uint8_t SPEED_NUM_CHARS = 8; // "##.# mph"
constexpr uint8_t HEADER_PADDING = 6;
constexpr uint8_t VALUES_AXIS_PADDING = 8;

// ----------- Rolling bar chart (bottom fifth of the display)
constexpr RangeF GRAPH_RANGE = { 0, 30 };
constexpr float ROLLING_CHART_HEIGHT_FRACTION = 0.20f;

// ----------- Histogram (fills the space between the header and the rolling chart)
constexpr uint16_t HISTOGRAM_DURATION_S = 10 * 60;
constexpr RangeF CHART_RANGE = { 0, 30 };

// Histogram bins per pixel of chart width: 300 bins across the 480 pixel wide Viewer
// display, with narrower displays getting proportionally fewer bins so that bar width
// stays consistent across display sizes.
constexpr float HISTOGRAM_BINS_PER_PIXEL = 300.0f / 480.0f;

// Set by initLayout() once the display dimensions are known.
uint8_t headerTextSize;
uint8_t axisTextSize;
Rect16 chartRect;
MovingBarChart* rollingChart = nullptr;
TimedHistogramChart* histogramChart = nullptr;

// Colors bars from lime green (low speed) through yellow, orange, and red (high speed).
ColorRange speedColorRange;

// Samples the histogram and rolling chart at a fixed cadence (rather than once per
// telemetry message) so that a steady value accumulates counts/bars proportional to
// elapsed time instead of being under-represented relative to rapidly changing values,
// which arrive as more messages.
constexpr uint16_t SAMPLE_INTERVAL_MS = 100;
Timer sampleTimer(SAMPLE_INTERVAL_MS);

// A network hiccup can cause the sensor to stop publishing for a few seconds; since
// TelemetrySubscriber::getValue() simply keeps returning the last received value, the
// 100ms sampleTimer above would otherwise keep re-sampling that stale value into the
// histogram/rolling chart as if real data were still arriving. STALE_TIMEOUT_MS detects
// this by tracking how long it's been since the last message actually arrived (reset in
// WindTelemetryHandler::onReceiveText below) and is set well above the publisher's
// publish interval so normal gaps between messages don't false-trigger.
constexpr uint32_t STALE_TIMEOUT_MS = 2000;

///
/// <summary>
/// Computes the display layout and constructs the charts and slider from the display's
/// actual dimensions, scaling text sizes, chart heights and histogram bin count so the
/// sketch renders correctly on displays of different sizes. Must be called after
/// arduino.begin(), once the display has been initialized.
/// </summary>
///
void initLayout()
{
   uint16_t displayWidth = sketch.arduino.width();
   uint16_t displayHeight = sketch.arduino.height();

   // use the largest header size where the title and the right-aligned speed still fit
   // on a single line
   headerTextSize = MIN_TEXT_SIZE;
   for (uint8_t size = MAX_HEADER_TEXT_SIZE; size > MIN_TEXT_SIZE; size--)
   {
      uint16_t numChars = headerTitle.length() + SPEED_NUM_CHARS;
      if (sketch.arduino.charW(size) * numChars <= displayWidth)
      {
         headerTextSize = size;
         break;
      }
   }
   axisTextSize = headerTextSize > MIN_TEXT_SIZE ? headerTextSize - 1 : MIN_TEXT_SIZE;

   uint16_t headerHeight = sketch.arduino.charH(headerTextSize) + HEADER_PADDING;
   uint16_t valuesAxisHeight = sketch.arduino.charH(axisTextSize) + VALUES_AXIS_PADDING;
   uint16_t rollingChartHeight = displayHeight * ROLLING_CHART_HEIGHT_FRACTION;

   Rect16 graphRect = { 0, (uint16_t)(displayHeight - rollingChartHeight), displayWidth, rollingChartHeight };
   rollingChart = new MovingBarChart(graphRect, GRAPH_RANGE, Color::LIME, Color::BLACK);

   chartRect = { 0, headerHeight, displayWidth, (uint16_t)(displayHeight - headerHeight - rollingChartHeight - valuesAxisHeight) };
   uint16_t numBins = chartRect.width * HISTOGRAM_BINS_PER_PIXEL;
   histogramChart = new TimedHistogramChart(chartRect, CHART_RANGE, numBins, HISTOGRAM_DURATION_S * 1000, Color::LIME, Color::BLACK);
}

///
/// <summary>
/// Draws the sketch's title header ("Wind/<Site>") at the top of the display.
/// </summary>
///
void displayHeader()
{
   sketch.arduino.setCursor(0, 0);
   sketch.arduino.setTextSize(headerTextSize);
   sketch.arduino.println(headerTitle, Color::HEADING);
}

///
/// <summary>
/// Handles telemetry lifecycle events for this sketch: draws the header once started
/// and feeds the charts/stats on each received value. Disconnects and failed connections use the base class behavior: the WebSocket retries in the background and the device resets only after the outage lasts TELEMETRY_OUTAGE_RESET_M minutes.
/// </summary>
///
class WindTelemetryHandler : public TelemetryViewerEventHandler
{
private:
   Stopwatch _sinceLastReceive{ false };

public:
   explicit WindTelemetryHandler(IStatus* status) : TelemetryViewerEventHandler(status, &sketch.arduino)
   {
   }

   void onReconnected() override
   {
      histogramChart->reset();
      rollingChart->reset();
      _sinceLastReceive.reset();
      _sinceLastReceive.start();
   }

   ///
   /// <summary>
   /// Indicates whether telemetry has gone stale, i.e. no message has actually been
   /// received in the last STALE_TIMEOUT_MS, so the last value returned by getValue() is
   /// no longer trustworthy and should not be fed into the charts.
   /// </summary>
   /// <returns>true if no telemetry message has arrived recently; false otherwise</returns>
   ///
   bool isStale() const
   {
      return _sinceLastReceive.elapsedMillis() >= STALE_TIMEOUT_MS;
   }

   void onReceiveText(const std::string& text) override
   {
      (void)text;

      _sinceLastReceive.reset();

      // feed the charts/stats only when a new value has actually arrived, rather than
      // every loop() iteration, so stale values aren't repeatedly re-sampled. Skip NaN
      // values (e.g. before the topic has actually been published) since the axis
      // marker renders NaN as a solid red bar.
      float speed = sketch.getClient()->getValue();
      if (!isnan(speed))
      {
         histogramChart->setCurrentValue(speed);
      }
   }
};

WindTelemetryHandler telemetryHandler(sketch.getStatus());

///
/// <summary>
/// Migrates a legacy Wind_Viewer topic preference ("Wind/Lake" or "Wind/Bragg")
/// to the shared Device site preference so OTA-updated viewers don't block on a
/// first-boot site prompt.
/// </summary>
///
void migrateLegacyTopicToSite()
{
   bool hasSite = false;
   if (sketch.arduino.preferences.begin("Device", true))
   {
      hasSite = sketch.arduino.preferences.isKey("site");
      sketch.arduino.preferences.end();
   }
   if (hasSite)
   {
      return;
   }

   String legacyTopic;
   if (sketch.arduino.preferences.begin(PREFERENCES_NAMESPACE, true))
   {
      if (sketch.arduino.preferences.isKey("topic"))
      {
         legacyTopic = sketch.arduino.preferences.getString("topic");
      }
      sketch.arduino.preferences.end();
   }

   for (const char* option : SITE_OPTIONS)
   {
      if (legacyTopic.equalsIgnoreCase(String("Wind/") + option))
      {
         if (sketch.arduino.preferences.begin("Device", false))
         {
            sketch.arduino.preferences.putString("site", option);
            sketch.arduino.preferences.end();
         }
         break;
      }
   }
}

void setup()
{
   SerialX::begin();

   sketch.beginBanner();

   migrateLegacyTopicToSite();
   sketch.resolveSite();
   headerTitle = "Wind/" + std::string(sketch.site().c_str());

   sketch.beginConnect();

   // the layout depends on the header title's length, so build it only once the
   // site is known
   initLayout();

   speedColorRange.addStop(0, Color::LIME);
   speedColorRange.addStop(2, Color::LIME);
   speedColorRange.addStop(10, Color::YELLOW);
   speedColorRange.addStop(15, Color::ORANGE);
   speedColorRange.addStop(20, Color::RED);
   histogramChart->setColorRange(&speedColorRange);
   rollingChart->setColorRange(&speedColorRange);

   sketch.beginTelemetry(TelemetryTopicFilter{
      .site = sketch.site().c_str(),
      .group = TelemetryGroups::ENVIRONMENT,
      .quantity = TelemetryQuantities::WIND_SPEED,
   }, &telemetryHandler);
   delay(1000);

   Logger.logInitializationComplete();
}

void loop()
{
   sketch.loop();

   TelemetrySubscriber* client = sketch.getClient();

   if (!client->isStarted())
   {
      return;
   }

   if (telemetryHandler.needsFullRedraw)
   {
      telemetryHandler.needsFullRedraw = false;
      sketch.arduino.clearDisplay();
      displayHeader();
   }

   float speed = client->getValue();

   // Skip sampling until the first real value has arrived, and stop sampling once
   // telemetry has gone stale (no message received in a while); otherwise the last
   // received value would keep getting re-sampled into the charts as if the sensor were
   // steadily reporting it, when in fact a network hiccup has just stopped updates.
   // Calm wind (a speed of zero) is a legitimate steady value, and since the publisher
   // only sends changes, no messages arrive while it persists, so it is never stale.
   bool stale = telemetryHandler.isStale() && speed != 0;
   if (sampleTimer.ready() && !isnan(speed) && !stale)
   {
      histogramChart->set(speed);
      rollingChart->set(speed);
   }

   // display values
   sketch.arduino.setCursor(0, 0);
   sketch.arduino.setTextSize(headerTextSize);
   if (stale)
   {
      sketch.arduino.printlnR(speedFormat, Color::RED);
   }
   else
   {
      sketch.arduino.printlnR(speed, speedFormat, speedColorRange.getColor(speed));
   }

   displayHistogram();
   rollingChart->draw(&sketch.arduino.display);
}

///
/// <summary>
/// Draws the histogram: a windowed histogram of recent readings with a current-value
/// slider, auto-scaling the visible range to the current values.
/// </summary>
///
void displayHistogram()
{
   RangeF range = histogramChart->getCurrentValuesRange();

   if (range.max < 5)
   {
      histogramChart->setVisibleRange(RangeF(0, 5));
   }
   else if (range.max < 10)
   {
      histogramChart->setVisibleRange(RangeF(0, 10));
   }
   else if (range.max < 15)
   {
      histogramChart->setVisibleRange(RangeF(0, 15));
   }
   else if (range.max < 20)
   {
      histogramChart->setVisibleRange(RangeF(0, 20));
   }
   else
   {
      histogramChart->setVisibleRange(RangeF(0, 30));
   }

   histogramChart->draw(&sketch.arduino.display);

   sketch.arduino.setTextSize(axisTextSize);
   sketch.arduino.setCursor(0, chartRect.bottom() + 3);

   RangeF displayRange = histogramChart->getVisibleRange();
   sketch.arduino.print(displayRange.min, axisValueL, Color::GRAY);
   sketch.arduino.printC((displayRange.min + displayRange.max) / 2, axisValueL, Color::GRAY);
   sketch.arduino.printR(displayRange.max, axisValueR, Color::GRAY);
}

