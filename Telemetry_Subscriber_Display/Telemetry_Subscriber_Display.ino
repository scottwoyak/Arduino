//
// Telemetry Subscriber Display
//
// Subscribes to a topic on the TelemetryServer using TelemetryClient
// and displays the topic, server, and receive rate (how often values arrive from the
// server) on the display, along with a scatter plot of the received values.
//
// On disconnect the underlying WebSocket keeps retrying in the background, and the
// display is redrawn once the subscription is acknowledged again.
//
// Connects to the Raspberry Pi TelemetryServer, falling back to the production server if
// it can't be reached.
// Hold buttonA to suspend drawing the plot, which maximizes the receive rate.
// Hardware: Feather ESP32 with WiFi and TFT display.
//

// Uncomment to print each received sample (timestamp in ms, value) to Serial.
//#define PRINT_SAMPLES

#include <Arduino.h>
#include <array>
#include <string>

#include "ArduinoBoard.h"

#ifndef ARDUINO_DISPLAY_SUPPORTED
#error "This sketch requires a board with a display (e.g. Feather ESP32-S3 or Feather M0)."
#include "WrongBoard.h"
#endif

#include "LibraryVersion.h"
#include "ScatterPlot.h"
#include "SerialX.h"
#include "Table.h"
#include "TelemetryClient.h"
#include "Timer.h"
#include "WiFiSettings.h"
#include "ViewerSketch.h"

const auto VERSION = MakeVersion("1.0");
constexpr auto SKETCH_NAME = "Telemetry_Subscriber_Display";
constexpr uint32_t BAUD_RATE = 115200;
constexpr auto TOPIC_TEST = "Test/System/Bench/Test";
constexpr auto TOPIC_GATE_LEFT = "Bragg/Gate/Left/Angle";
constexpr auto TOPIC_GATE_RIGHT = "Bragg/Gate/Right/Angle";
constexpr auto TOPIC_WIND_BRAGG = "Bragg/Environment/Studio/WindSpeed";
constexpr std::array<const char*, 4> TOPICS = {
   TOPIC_TEST,
   TOPIC_GATE_LEFT,
   TOPIC_GATE_RIGHT,
   TOPIC_WIND_BRAGG,
};
constexpr auto PREFERENCES_NAMESPACE = "Subscriber";

// Selected at startup via prompt in setup().
std::string telemetryTopic;

TelemetryConfig TELEMETRY_CONFIG = {
   .prompts = TOPICS,
   .topic = TOPICS[0],
};
constexpr uint32_t RATE_UPDATE_INTERVAL_MS = 1000;

SketchConfig SKETCH_CONFIG = {
   .sketchName = SKETCH_NAME,
   .version = VERSION,
   .preferencesNamespace = PREFERENCES_NAMESPACE,
   .cpuFrequencyMhz = 240,
   .enableOTA = true,
};

ViewerSketch sketch(SKETCH_CONFIG, TELEMETRY_CONFIG);

Timer rateDisplayTimer(RATE_UPDATE_INTERVAL_MS);
Table table(&sketch.arduino, 0, 0);

// ----------- Received Value Scatter Plot (bottom of display, 5 second rolling span)
constexpr unsigned long PLOT_SPAN_MS = 5000UL;
constexpr auto VALUE_FORMAT = "###.###";
ScatterPlot valuePlot(&sketch.arduino, Rect16{}, "##.#s", VALUE_FORMAT);
TimedScatterPlotSeries* valueSeries = valuePlot.createTimedSeries(PLOT_SPAN_MS);
constexpr uint8_t VALUE_SERIES_POINT_SIZE = 1;

bool needsInitialDisplay = true;
bool plotNeedsDraw = false;

///
/// <summary>
/// Migrates a legacy saved topic ("Test", "Gate/Left", "Gate/Right", or "Wind/Bragg") in
/// NVS to its canonical structured topic before resolveTopic() runs, so OTA updates don't
/// trigger a first-boot prompt.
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
   if (savedTopic == "Test")
   {
      migratedTopic = TOPIC_TEST;
   }
   else if (savedTopic == "Gate/Left")
   {
      migratedTopic = TOPIC_GATE_LEFT;
   }
   else if (savedTopic == "Gate/Right")
   {
      migratedTopic = TOPIC_GATE_RIGHT;
   }
   else if (savedTopic == "Wind/Bragg")
   {
      migratedTopic = TOPIC_WIND_BRAGG;
   }

   if (migratedTopic != nullptr && sketch.arduino.preferences.begin(PREFERENCES_NAMESPACE, false))
   {
      sketch.arduino.preferences.putString("topic", migratedTopic);
      sketch.arduino.preferences.end();
   }
}

void setup()
{
   SerialX::begin(BAUD_RATE);

   valueSeries->pointSize = VALUE_SERIES_POINT_SIZE;

   sketch.beginBanner();

   migrateLegacyTopic();
   telemetryTopic = sketch.resolveTopic();

   sketch.beginConnect();

   TelemetrySubscriber* client = sketch.beginTelemetry();
   client->onSample([](const std::string& topic, double value, int64_t dtMicros)
   {
#ifdef PRINT_SAMPLES
      Serial.print(millis());
      Serial.print(", ");
      Serial.println(value, 3);
#endif

      if (!needsInitialDisplay)
      {
         valueSeries->add(value);
         plotNeedsDraw = true;
      }
   });

   sketch.completeInitialization();
}

void loop()
{
   sketch.loop();

   TelemetrySubscriber* client = sketch.getClient();

   if (!client->isReady())
   {
      // Redraw the table/plot once the subscription (re)starts.
      needsInitialDisplay = true;
      return;
   }

   if (needsInitialDisplay)
   {
      sketch.arduino.clearDisplay();
      sketch.arduino.setCursor(0, 0);
      sketch.arduino.setTextSize(3);
      sketch.arduino.println("Subscriber", Color::HEADING);
      sketch.arduino.moveCursorY(4);

      sketch.arduino.setTextSize(2);
      table.clearRows();
      table.setPosition(0, sketch.arduino.getCursor().y);
      table.addRow("Topic", "                              ");
      table.addRow("Host", "                        ", Color::VALUE2);
      table.addRow("Rate", "###/s");

      table.setValue(0, telemetryTopic, Color::VALUE);
      table.setValue(1, client->getHost(), Color::VALUE2);
      table.setValueNone(2);
      table.draw();

      constexpr int16_t PLOT_TOP_PADDING_PX = 5;
      int16_t plotTop = table.getRect().bottom() + PLOT_TOP_PADDING_PX;
      valuePlot.setRect(0, plotTop, sketch.arduino.width(), sketch.arduino.height() - plotTop);
      valuePlot.setYAxisFormat(VALUE_FORMAT);
      valuePlot.setColors(Color::BLACK, Color::BLACK, Color::GRAY, Color::GRAY);
      valuePlot.setShowXMinMaxValue(false);
      valuePlot.setShowXRangeValue(true);
      valuePlot.setShowYRangeValue(false);
      valuePlot.setYAxisMode(ScatterPlot::AxisMode::GROW_ONLY);
      valueSeries->showPoints = true;
      valueSeries->showLines = false;
      valuePlot.clear();
      valuePlot.invalidate();
      plotNeedsDraw = true;

      rateDisplayTimer.reset();
      needsInitialDisplay = false;
   }

   if (rateDisplayTimer.ready())
   {
      table.setValue(2, client->getRate());
   }

   table.draw();

   valueSeries->updateWindow(millis());

   // Drawing the plot is by far the most expensive step in loop(), so only redraw it when a
   // new point has been added. Holding buttonA suspends drawing entirely to show the maximum
   // receive rate.
   if (!sketch.arduino.buttonA.isPressed() && plotNeedsDraw)
   {
      plotNeedsDraw = false;
      valuePlot.draw();
   }
}
