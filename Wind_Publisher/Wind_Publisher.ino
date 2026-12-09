//
// Wind Publisher
//
// Reads wind speed from an anemometer and publishes live readings over a WebSocket
// telemetry connection, while also uploading rolling-averaged enclosure temperature/
// humidity and a point-in-time CPU temperature reading to InfluxDB on a fixed interval.
//
// The site/location is chosen from INFLUX_PROMPTS and used for both InfluxDB and the
// canonical structured telemetry topic ("<Site>/Environment/<Location>/WindSpeed").
// See PublisherSketch.h for the shared init/loop sequence, site selection, and InfluxDB
// behavior.
//
// InfluxDB points uploaded (Measurement: Sensors, bucket=<selected>):
//
// - site=<selected>, location=<selected>, item=Enclosure
//     temperature: rolling average of the enclosure sensor's readTemperatureF(),
//     sampled every SENSOR_INTERVAL_MS, over the last INFLUX_ROLLING_SAMPLES readings.
//     humidity: rolling average of the enclosure sensor's readHumidity(), sampled every
//     SENSOR_INTERVAL_MS, over the last INFLUX_ROLLING_SAMPLES readings.
//
// - site=<selected>, location=<selected>, item=CPU
//     temperature: the ESP32 CPU temperature at upload time.
//
// Note: wind speed is only streamed live over telemetry, not uploaded to InfluxDB.
//

#include "ArduinoBoard.h"

#if !defined(ARDUINO_WAVESHARE_ESP32S3_ZERO_SENSORS) && !defined(ARDUINO_WAVESHARE_ESP32S3_ZERO_SENSORS2)
#error "This sketch requires the Waveshare (Sensors) or Waveshare (Sensors2) board."
#include "WrongBoard.h"
#endif
#include "LibraryVersion.h"
#include "WindMeter.h"
#include "WiFiSettings.h"

#include "PublisherSketch.h"

// This sketch's own version (e.g. "1.2"); MakeVersion() appends the shared
// LIBRARY_VERSION build number so shared library changes bump every sketch's
// compiled VERSION without manually editing each sketch.
const auto VERSION = MakeVersion("1.3");
constexpr auto SKETCH_NAME = "Wind_Publisher";

// ----------- InfluxDB / Telemetry site selection
constexpr InfluxContext INFLUX_PROMPTS[] = {
   { "Telemetry_30_Day", "Lake", "Dock" },
   { "Telemetry_30_Day", "Bragg", "Studio" },
   { "Telemetry_30_Day", "Test", "Bench" },
};

// ----------- Wind sensor pins
constexpr uint8_t WIND_SENSOR_PIN = 11;
constexpr uint8_t WIND_SENSOR_GROUND_PIN = 13; // held LOW to power the wind encoder/sensor
constexpr uint8_t WIND_SENSOR_POWER_PIN = 12; // held HIGH to power the wind encoder/sensor

InfluxConfig INFLUX_CONFIG = {
   .prompts = INFLUX_PROMPTS,
   .includeEnclosureTemp = true,
   .includeCpuTemp = true,
};

// Caps publishing at 20 samples/sec rather than every loop() iteration, since faster
// updates aren't useful and would just add WiFi/WebSocket send overhead.
constexpr uint16_t TELEMETRY_PUBLISH_INTERVAL_MS = 1000 / 20;

TelemetryConfig TELEMETRY_CONFIG = {
   .group = TelemetryGroups::ENVIRONMENT,
   .quantity = TelemetryQuantities::WIND_SPEED,
   .unit = TelemetryUnits::MILES_PER_HOUR,
   .description = "Wind speed",
   .publishIntervalMs = TELEMETRY_PUBLISH_INTERVAL_MS,
};

SketchConfig PUBLISHER_CONFIG = {
   .sketchName = SKETCH_NAME,
   .version = VERSION,
   .preferencesNamespace = SKETCH_NAME,
   .cpuFrequencyMhz = 80,
   .enableOTA = true,
};

PublisherSketch sketch(PUBLISHER_CONFIG, INFLUX_CONFIG, TELEMETRY_CONFIG);

// Uses the board's general-purpose LED (discrete LED on Sensors, NeoPixel pixel 1 on Sensors2).
WindMeter wind(WIND_SENSOR_PIN, &sketch.arduino.led, LEDColor::CLEAR_PINK);

///
/// <summary>
/// Formats the current wind speed for the "GetReadings" command registered via
/// sketch.onReadings().
/// </summary>
/// <returns>Formatted readings text.</returns>
///
static std::string getReadings()
{
   std::ostringstream text;
   text.precision(1);
   text << std::fixed << "speed=" << wind.getSpeed() << " mph";
   return text.str();
}

void setup()
{
   // power the wind encoder/sensor
   pinMode(WIND_SENSOR_GROUND_PIN, OUTPUT);
   pinMode(WIND_SENSOR_POWER_PIN, OUTPUT);
   digitalWrite(WIND_SENSOR_GROUND_PIN, LOW);
   digitalWrite(WIND_SENSOR_POWER_PIN, HIGH);

   sketch.addSensor("WindMeter", []() { wind.begin(); return true; });
   sketch.setValueSource([]() { return wind.getSpeed(); });
   sketch.onReadings(getReadings, "Reports the current wind speed in mph");

   // Turn off the status LED once telemetry finishes starting, since the sketch is
   // then fully up and running and no longer needs the LED for startup/connectivity
   // feedback.
   sketch.setOnStartedCallback([]() { sketch.arduino.off(); });

   sketch.begin();

   Logger.logInitializationComplete();
}

void loop()
{
   sketch.loop();
}

