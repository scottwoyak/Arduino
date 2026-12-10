//
// Wave Viewer
//
// Subscribes to live wave-height telemetry over a WebSocket connection and renders a
// smoothed rolling bar chart on the display. The telemetry topic
// (Lake/Environment/Dock/Ultrasonic/WaterLevel or Lake/Environment/Dock/Pressure/WaterLevel,
// matching Wave_Publisher's sensor-selected topics) is prompted for at startup and
// remembered, and subscribed via structured metadata filter.
//
// The layout is computed at runtime from the display's dimensions, so the sketch runs on
// any display size, e.g. the Hosyond ESP32-S3 4" 480x320 display (Viewer board, the
// default) or the 240x135 display on the Feather ESP32-S3 TFT.
//
// Behavior:
// - Connects to WiFi, then opens a WebSocket connection to the telemetry server and
//   receives live wave sensor readings as they arrive.
// - Applies short-term smoothing/buffering before updating the displayed value and chart.
// - On telemetry disconnect/error, keeps retrying in the background (throttled logging)
//   instead of resetting the device; the display simply stops updating until it reconnects.
// - Checks for a firmware update periodically.
//

// Declares which extra VLW font sizes this sketch actually uses (4 - see
// TEXT_SIZE/MAX_HEADER_TEXT_SIZE below; 2 and 3 are always included regardless, see
// ArduinoWithDisplay.h). TEXT_SIZES_CUSTOM keeps non-Feather boards (e.g. Hosyond) from
// pulling in all unused sizes so the firmware fits in a min_spiffs OTA partition.
#define TEXT_SIZES_CUSTOM
#define TEXT_SIZE_4

#include <string>
#include <vector>

constexpr auto ITEM_ULTRASONIC = "Ultrasonic";
constexpr auto ITEM_PRESSURE = "Pressure";
constexpr auto TOPIC_ULTRASONIC = "Lake/Environment/Dock/Ultrasonic/WaterLevel";
constexpr auto TOPIC_PRESSURE = "Lake/Environment/Dock/Pressure/WaterLevel";
constexpr auto LEGACY_TOPIC_ULTRASONIC = "Waves/Ultrasonic";
constexpr auto LEGACY_TOPIC_PRESSURE = "Waves/Pressure";
constexpr auto LEGACY_WATER_TOPIC_ULTRASONIC = "Lake/Water/Dock/Ultrasonic/WaterLevel";
constexpr auto LEGACY_WATER_TOPIC_PRESSURE = "Lake/Water/Dock/Pressure/WaterLevel";

constexpr const char* TELEMETRY_TOPICS[] = { TOPIC_ULTRASONIC, TOPIC_PRESSURE };
constexpr auto PREFERENCES_NAMESPACE = "WaveViewer";

// Selected at startup via prompt in setup().
std::string telemetryTopic;
std::string headerTitle;

#include <iomanip>
#include <sstream>

#include "ArduinoBoard.h"

#ifndef ARDUINO_DISPLAY_SUPPORTED
#error "This sketch requires a board with a display (e.g. Hosyond ESP32-S3 Viewer or Feather ESP32-S3)."
#include "WrongBoard.h"
#endif

#include "BarChart.h"
#include "MovingBarChart.h"
#include "BufferedTimeSeries.h"
#include "LibraryVersion.h"
#include "RollingRate.h"
#include "RollingStats.h"
#include "SerialX.h"
#include "Status.h"
#include "TelemetryClient.h"
#include "Timer.h"
#include "WiFiSettings.h"
#include "ViewerSketch.h"

// This sketch's own version (e.g. "1.0"); MakeVersion() appends the shared
// LIBRARY_VERSION build number so shared library changes bump every sketch's
// compiled VERSION without manually editing each sketch.
const auto VERSION = MakeVersion("1.0");
constexpr auto SKETCH_NAME = "Wave_Viewer";

// ----------- Telemetry
SketchConfig SKETCH_CONFIG = {
   .sketchName = SKETCH_NAME,
   .version = VERSION,
   .preferencesNamespace = PREFERENCES_NAMESPACE,
   .enableOTA = true,
};

TelemetryConfig TELEMETRY_CONFIG = {
   .prompts = TELEMETRY_TOPICS,
};

ViewerSketch sketch(SKETCH_CONFIG, TELEMETRY_CONFIG);
RollingRate displayRate(100);
RollingRate serverRate(100);
RollingStats sensorReadings(500);
std::string receivedValues;
uint32_t receivedValueCount = 0;
uint32_t rejectedSensorValueCount = 0;
bool newValueReceived = false;

// Elapsed time (reported by the telemetry server, via onSample) since the previous
// sample for this topic; more accurate than timing receipt locally via millis(), since
// it isn't affected by WiFi/processing jitter on this device.
int64_t lastSampleDtMicros = 0;

#ifdef ARDUINO_BUILTIN_LED_SUPPORTED
// ----------- Built-in LED (flashes on each received telemetry value)
constexpr uint16_t RECEIVE_LED_FLASH_MS = 20;
#endif

// ----------- Time Intervals

// How often summary stats (server/display rates, received/rejected value lists) are
// printed to the serial log.
constexpr unsigned long LOG_INTERVAL_MS = 5000;

// Duration of history retained in the waveHeight buffer. waveHeight.get() interpolates
// a value at the midpoint of this window (i.e. roughly BUFFER_TIME_SPAN_MS / 2 behind
// "now"), so this also determines the display/chart lag.
constexpr unsigned long BUFFER_TIME_SPAN_MS = 2000;

// Expected sample spacing, used only to size the waveHeight buffer's interpolation
// resolution. Set to support telemetry arriving at up to 30 samples/sec; readings are
// processed as soon as they arrive rather than on a fixed poll interval.
constexpr unsigned long BUFFER_RESOLUTION_MS = 33;

// How often the rolling bar chart is redrawn on the display.
constexpr unsigned long CHART_UPDATE_MS = 30;

// Maximum plausible rate of depth change (cm/sec); larger rates of change are
// glitches/dropouts and are rejected so a single bad reading doesn't spike the baseline
// average or the chart. Derived from a 6 cm max jump at the ~5 samples/sec telemetry rate.
constexpr float MAX_RATE_CM_PER_SEC = 30;

BufferedTimeSeries waveHeight(BUFFER_TIME_SPAN_MS, BUFFER_RESOLUTION_MS);
Timer logTimer(LOG_INTERVAL_MS);
Timer chartTimer(CHART_UPDATE_MS);

Format heightFormat("###.# cm", Format::Alignment::RIGHT);

// ----------- Display layout
// The layout is computed at runtime from the display's dimensions (see initLayout) so
// that the sketch runs on displays of different sizes, e.g. the 480x320 Viewer board
// and the 240x135 Feather ESP32-S3 TFT.
constexpr uint8_t TEXT_SIZE = DEFAULT_TEXT_SIZE;
constexpr uint8_t MIN_HEADER_TEXT_SIZE = 2;
constexpr uint8_t MAX_HEADER_TEXT_SIZE = 4;
constexpr uint8_t HEADER_PADDING = 4;

// ----------- Rolling bar chart view
constexpr Color LakeBlue = Color565::fromRGB(0, 0, 255);

// Maximum expected magnitude of the wave height in either direction. The chart itself
// has no zero-baseline concept (bars always fill from their range minimum upward), so
// the chart is given a range of 0..2*WAVE_HEIGHT_MAX and values are shifted by
// +WAVE_HEIGHT_MAX before being plotted so that zero renders in the middle.
constexpr float WAVE_HEIGHT_MAX = 15;

// Set by initLayout() once the display dimensions are known.
uint8_t headerTextSize;
Rect16 rollingRect;
MovingBarChart* waterLevelChart = nullptr;

///
/// <summary>
/// Computes the display layout and constructs the rolling chart from the display's
/// actual dimensions, so the sketch renders correctly on displays of different sizes.
/// Must be called after arduino.begin(), once the display has been initialized.
/// </summary>
///
void initLayout()
{
   uint16_t displayWidth = sketch.arduino.width();
   uint16_t displayHeight = sketch.arduino.height();

   // use the largest header size where the header title still fits on a single line
   headerTextSize = MIN_HEADER_TEXT_SIZE;
   for (uint8_t size = MAX_HEADER_TEXT_SIZE; size > MIN_HEADER_TEXT_SIZE; size--)
   {
      if (sketch.arduino.charW(size) * headerTitle.length() <= displayWidth)
      {
         headerTextSize = size;
         break;
      }
   }

   uint16_t headerHeight = sketch.arduino.charH(headerTextSize) + HEADER_PADDING;

   rollingRect = { 0, headerHeight, displayWidth, (uint16_t)(displayHeight - headerHeight) };
   waterLevelChart = new MovingBarChart(rollingRect, RangeF(0, 2 * WAVE_HEIGHT_MAX), LakeBlue, Color::BLACK);
}

///
/// <summary>
/// Draws the sketch's title header at the top of the display.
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
/// Handles telemetry lifecycle events for this sketch: clears the display once
/// started. Disconnects and failed connections use the base class behavior: the WebSocket retries in the background and the device resets only after the outage lasts TELEMETRY_OUTAGE_RESET_M minutes.
/// </summary>
///
class WaveTelemetryHandler : public TelemetryViewerEventHandler
{
private:

public:
   explicit WaveTelemetryHandler(IStatus* status) : TelemetryViewerEventHandler(status, &sketch.arduino)
   {
   }

   void onReconnected() override
   {
      waterLevelChart->reset();
   }

   void onReceiveSample(double value) override
   {
      (void)value;
      serverRate.tick();
      newValueReceived = true;

#ifdef ARDUINO_BUILTIN_LED_SUPPORTED
      // briefly flash the built-in LED to indicate a new value was received
      sketch.arduino.led.flash(RECEIVE_LED_FLASH_MS);
#endif
   }
};

WaveTelemetryHandler telemetryHandler(sketch.getStatus());

///
/// <summary>
/// Migrates a legacy saved topic ("Waves/Ultrasonic" or "Waves/Pressure") in NVS to its
/// canonical structured topic before resolveTopic() runs, so OTA updates don't trigger a
/// first-boot prompt.
/// </summary>
///
static void migrateLegacyTopic()
{
   String savedTopic;
   if (sketch.arduino.preferences.begin(PREFERENCES_NAMESPACE, true))
   {
      if (sketch.arduino.preferences.isKey("topic"))
      {
         savedTopic = sketch.arduino.preferences.getString("topic");
      }
      sketch.arduino.preferences.end();
   }

   const char* migratedTopic = nullptr;
   if (savedTopic == LEGACY_TOPIC_ULTRASONIC || savedTopic == LEGACY_WATER_TOPIC_ULTRASONIC)
   {
      migratedTopic = TOPIC_ULTRASONIC;
   }
   else if (savedTopic == LEGACY_TOPIC_PRESSURE || savedTopic == LEGACY_WATER_TOPIC_PRESSURE)
   {
      migratedTopic = TOPIC_PRESSURE;
   }

   if (migratedTopic != nullptr && sketch.arduino.preferences.begin(PREFERENCES_NAMESPACE, false))
   {
      sketch.arduino.preferences.putString("topic", migratedTopic);
      sketch.arduino.preferences.end();
   }
}

void setup()
{
   SerialX::begin();

   sketch.beginBanner();

   migrateLegacyTopic();
   telemetryTopic = sketch.resolveTopic();
   const char* selectedItem = telemetryTopic == TOPIC_ULTRASONIC ? ITEM_ULTRASONIC : ITEM_PRESSURE;
   headerTitle = std::string("Waves/") + selectedItem;

   initLayout();

   sketch.beginConnect();

   sketch.beginTelemetry(TelemetryTopicFilter{
      .site = "Lake",
      .location = "Dock",
      .item = selectedItem,
      .group = TelemetryGroups::ENVIRONMENT,
      .quantity = TelemetryQuantities::WATER_LEVEL,
   }, &telemetryHandler);
   sketch.getClient()->onSample([](double, int64_t dtMicros)
   {
      lastSampleDtMicros = dtMicros;
   });

   delay(1000);

   Logger.logInitializationComplete();
}

float lastSensorReading = NAN;

void loop()
{
   sketch.loop();

   TelemetrySubscriber* client = sketch.getClient();

   if (client->isStarted() == false)
   {
      return;
   }

   if (telemetryHandler.needsFullRedraw)
   {
      telemetryHandler.needsFullRedraw = false;
      sketch.arduino.clearDisplay();
      displayHeader();
   }

   // get value
   float sensorReading = client->getValue();
   float avgSensorReading = sensorReadings.get();

   if (newValueReceived && !isnan(sensorReading))
   {
      newValueReceived = false;

      if (receivedValues.length() > 0)
      {
         receivedValues += "\n";
      }

      float elapsedSecs = lastSampleDtMicros / 1000000.0f;
      float maxAllowedJump = MAX_RATE_CM_PER_SEC * elapsedSecs;

      if (!isnan(lastSensorReading) && fabs(sensorReading - lastSensorReading) > maxAllowedJump)
      {
         float rejectedDelta = avgSensorReading - sensorReading;
         std::ostringstream rejectedValueWithHeight;
         rejectedValueWithHeight << "*" << sensorReading << " (*" << std::fixed << std::setprecision(1) << rejectedDelta << ")";
         receivedValues += rejectedValueWithHeight.str();
         receivedValueCount++;
         rejectedSensorValueCount++;
      }
      else
      {
         lastSensorReading = sensorReading;

         sensorReadings.set(sensorReading);
         avgSensorReading = sensorReadings.get();

         float delta = avgSensorReading - sensorReading;
         waveHeight.set(delta, lastSampleDtMicros / 1000);

         std::ostringstream valueWithHeight;
         valueWithHeight << sensorReading << " (" << std::fixed << std::setprecision(1) << delta << ")";
         receivedValues += valueWithHeight.str();
         receivedValueCount++;
      }
   }

   if (waveHeight.ready() == false)
   {
      return;
   }

   if (chartTimer.ready())
   {
      waterLevelChart->set(waveHeight.get() + WAVE_HEIGHT_MAX);

      // display values
      sketch.arduino.setCursor(0, 0);
      sketch.arduino.setTextSize(3);
      sketch.arduino.printlnR(waveHeight.get(), heightFormat, Color::VALUE);
      sketch.arduino.setCursor(0, rollingRect.y);

      displayRate.tick();
      waterLevelChart->draw(&sketch.arduino.display);
   }

   if (logTimer.ready())
   {
      Serial.println("------------------------------- Wave Data");
      Serial.println(String("Server Rate: ") + String(serverRate.get()) + " data pts per sec");
      Serial.println(String("Display Rate: ") + String(displayRate.get()) + " data pts per sec");
      Serial.println(String("Received Values (") + String(receivedValueCount) + ", " + String(rejectedSensorValueCount) + " rejected):");
      Serial.println(receivedValues.c_str());
      Serial.println();
      receivedValues.clear();
      receivedValueCount = 0;
      rejectedSensorValueCount = 0;
   }
}
