//
// Reads live temperature and humidity from a single sensor and uploads averaged
// readings to InfluxDB on a fixed interval. This is the display-free counterpart to
// Temp_Monitor_Display, intended for a Waveshare ESP32-S3-Zero board with no display.
//
// Behavior:
// - Uses the shared TempMonitorSketch class (see TempMonitorSketch.h) to own the boot/init sequence:
//   status LED, sensor init hook, WiFi, OTA, and the standard InfluxDB
//   setup/post/flush cycle.
// - This device's bucket/site/location is prompted for over Serial the first time it
//   runs, then saved to Preferences (NVS) so it survives reboots and OTA firmware
//   updates. On subsequent boots the saved value is used automatically, unless a Serial
//   monitor is attached at boot, which offers a re-prompt. This is handled by the
//   shared MonitorSketch class (see MonitorSketch.h) via InfluxConfig's
//   promptForContext/promptForBucket flags, since this sketch prompts for a bucket/site
//   (from fixed lists) and a free-text location, rather than picking a single fixed
//   InfluxContext entry.
// - Samples temperature and humidity every SENSOR_INTERVAL_MS and accumulates
//   time-averaged values for the next upload.
// - Verifies Wi-Fi connectivity each loop (handled by SketchBase::loop()) and resets
//   the device after SketchBase::WIFI_LOST_RESET_DELAY_S seconds if it cannot reconnect.
// - Posts telemetry to InfluxDB every INFLUX_INTERVAL_S seconds (handled by TempMonitorSketch::loop()).
// - Publishes the time-averaged temperature to a telemetry topic derived from the
//   resolved site/location.
// - Supports push-based OTA firmware updates: when an update is requested, downloads
//   and installs it before restarting.
//
// Failure handling:
// - If no external sensor is detected, initialization fails by default. Pass true as the
//   fourth TempMonitorSketch constructor argument to fall back to the ESP32 CPU sensor.
// - If InfluxDB is unavailable at startup, sampling continues and uploads resume after a successful retry.
// - Runtime InfluxDB post/flush failures are logged to Serial and retried the following cycle.
//
// Outputs:
// - Telemetry: publishes the time-averaged temperature to
//   <Site>/Environment/<Location>/Temperature with structured taxonomy metadata,
//   using the site and location resolved during startup.
// - Serial: sensor type printed during initialization; the resolved (or
//   prompted-for) bucket/site/location printed during startup.
//
// Usage:
// - Flash to a Waveshare ESP32-S3-Zero (wired per WaveShare_ESP32_S3_Zero_Sensors).
// - Power on and allow initialization to complete.
// - Observe periodic telemetry uploads in InfluxDB.
//
// InfluxDB points uploaded (Measurement: Sensors):
//
// - site=<from Serial prompt/Preferences>, location=<from Serial prompt/Preferences>, item=Sensor
//     temperature: time-averaged value of sensor.readTemperatureF(), sampled every
//     SENSOR_INTERVAL_MS, averaged over the INFLUX_INTERVAL_S upload interval.
//     humidity: time-averaged value of sensor.readHumidity(), sampled every
//     SENSOR_INTERVAL_MS, averaged over the INFLUX_INTERVAL_S upload interval.
//     dewPoint, absoluteHumidity: time-averaged values derived from the
//     same temperature/humidity reading (see TempSensor::readAll()), sampled every
//     SENSOR_INTERVAL_MS, averaged over the INFLUX_INTERVAL_S upload interval.
//
// - site=<from Serial prompt/Preferences>, location=<from Serial prompt/Preferences>, item=CPU
//     temperature: rolling average of the ESP32 CPU temperature (F).
//

// Uncomment this to log to the local LogServer instead of the remote one.
//#define LOG_SERVER_LOCAL

#include "ArduinoBoard.h"

#if !defined(ARDUINO_WAVESHARE_ESP32S3_ZERO_SENSORS) && !defined(ARDUINO_WAVESHARE_ESP32S3_ZERO_SENSORS2)
#error "This sketch requires the Waveshare (Sensors) or Waveshare (Sensors2) board."
#include "WrongBoard.h"
#endif

#include "LibraryVersion.h"
#include "WiFiSettings.h"
#include "TempMonitorSketch.h"

// This sketch's own version (e.g. "2.0"); MakeVersion() appends the shared
// LIBRARY_VERSION build number so shared library changes bump every sketch's
// compiled VERSION without manually editing each sketch.
const auto VERSION = MakeVersion("2.6");
constexpr auto SKETCH_NAME = "Temp_Monitor";
constexpr auto PREFERENCES_NAMESPACE = "TempMonitor";

// Extra status LED wired directly to the board: signal on LED_STATUS_PIN, ground on
// LED_STATUS_GROUND_PIN (held LOW), alongside the board's built-in RGB LED/NeoPixel status.
constexpr uint8_t LED_STATUS_PIN = 13;
constexpr uint8_t LED_STATUS_GROUND_PIN = 12;

// How long loop() yields to the FreeRTOS idle task each pass so the CPU core halts
// (via WAITI) between sensor samples, while WIFI_PS_MAX_MODEM + reduced TX power keep
// the 2.4 GHz radio cool. This sketch has no display/buttons to service, so a headless
// device can afford to yield between loop() passes; Temp_Monitor_Display does not do
// this since it needs to stay responsive.
constexpr uint8_t LOOP_SLEEP_MS = 100;

SingleLedStatus ledStatus(LED_STATUS_PIN);

TempMonitorSketch sketch(SKETCH_NAME, VERSION, PREFERENCES_NAMESPACE);

void setup()
{
   // the led ground pin is wired to a pin, so power it up
   pinMode(LED_STATUS_GROUND_PIN, OUTPUT);
   digitalWrite(LED_STATUS_GROUND_PIN, LOW);

   // Registered before sketch.begin() (which calls arduino.begin()) so ledStatus.begin()
   // is invoked along with the board's built-in status indicators.
   sketch.arduino.addStatus(&ledStatus);

   sketch.begin();

   // Enable maximum WiFi modem sleep (sleeps across the AP's full DTIM interval rather
   // than waking on every 100 ms beacon) and step TX power down from the 19.5 dBm max to
   // 15 dBm (~half the RF amplifier dissipation), since the WiFi radio is the primary
   // heat source on the ESP32-S3.
   WiFi.setSleep(WIFI_PS_MAX_MODEM);
   WiFi.setTxPower(WIFI_POWER_15dBm);

   Logger.logInitializationComplete();
}

void loop()
{
   sketch.loop();

   // Yield to the FreeRTOS idle task (which halts the CPU core via WAITI) instead of
   // busy-spinning between sensor samples.
   delay(LOOP_SLEEP_MS);
}
