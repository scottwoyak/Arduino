//
// Reads live temperature and optional humidity from up to 4 auto-detected I2C temperature
// sensors connected through a 4-channel I2C multiplexor (PCA9546A / TCA9546A), uploads
// time-averaged readings to InfluxDB on the same schedule as Temp_Monitor, and publishes
// averaged temperatures over WebSocket telemetry. Intended for a headless Waveshare
// ESP32-S3-Zero board using the onboard NeoPixel LED for status.
//
// Behavior:
// - Uses the shared TempMonitorSketch class (see TempMonitorSketch.h) in multi-channel
//   I2C multiplexor mode so sampling intervals, Influx upload cadence, decimal precision,
//   humidity calculations, bucket/site/location handling, and OTA behavior stay in lockstep
//   with Temp_Monitor and Temp_Monitor_Display.
// - Probes the 4-channel I2C multiplexor (default address 0x70) and auto-detects a
//   TempSensor on each channel 0..3 (BME280, HDC302x, SHT4x, SHT3x, MCP9808, MS5837).
//   All sensors are optional; any or all sensors (or the multiplexor itself) may be
//   missing without failing startup.
// - Channel names ("Ch0".."Ch3" by default), telemetry group ("Environment" by default),
//   humidity uploads (enabled by default, matching Temp_Monitor), Influx upload interval
//   (60 s by default, or "off"), and telemetry publish interval (5 s by default, or "off")
//   are loaded non-blockingly from Preferences (NVS) so the sketch can be deployed remotely
//   via OTA without waiting on a Serial prompt. Change them remotely at any time using
//   DeviceServer SetConfig commands (influx, telemetry, group, humidity, ch0..ch3) followed
//   by Restart.
// - Samples all detected sensors every 5 s (or faster if influx/telemetry is configured
//   below 5 s), accumulates time-averaged temperature (and, when enabled and supported by
//   the sensor, humidity, dew point, and absolute humidity), posts points to InfluxDB at
//   the configured interval, and publishes temperature telemetry for each detected channel.
// - Verifies Wi-Fi connectivity each loop (handled by SketchBase::loop()) and resets
//   the device after SketchBase::WIFI_LOST_RESET_DELAY_S seconds if it cannot reconnect.
// - Supports push-based OTA firmware updates and DeviceServer commands (GetConfig,
//   SetConfig, GetReadings, Pause, Resume).
//
// Failure handling:
// - Missing sensors (or a missing multiplexor) are non-fatal; detected sensors continue
//   to be sampled and uploaded, and the sketch boots online even if no sensors are attached.
// - If InfluxDB is unavailable at startup, sampling continues and uploads resume after a
//   successful retry.
//
// Wiring (Waveshare ESP32-S3-Zero):
// - 4-channel I2C multiplexor (0x70): VCC -> 3.3V (red), GND -> GND (black),
//   SDA -> GPIO 1 (blue), SCL -> GPIO 2 (yellow).
// - Downstream channels 0..3: any auto-detected I2C TempSensor (sensors may share the
//   same I2C address across different channels).
// - Status LED: onboard WS2812 NeoPixel (no external LED required).
//
// Outputs:
// - Telemetry (created only for detected sensors):
//   - <Site>/<Group>/<Location>/<ChName>/Temperature (F), where Group defaults to
//     Environment and ChName defaults to Ch0..Ch3 (configurable via SetConfig).
// - Serial: initialization status, resolved bucket/site/location, and per-channel
//   detected sensor types and addresses.
//
// Remote configuration (DeviceServer SetConfig, followed by Restart):
// - SetConfig site <Bragg|Lake>
// - SetConfig location <Location>
// - SetConfig bucket <Bucket>
// - SetConfig influx <seconds|off|default>       (default: 60s; off disables Influx completely)
// - SetConfig telemetry <seconds|off|default>    (default: 5s; off disables Telemetry completely)
// - SetConfig group <Environment|HVAC|AirQuality|Power|Presence|Gate|System>
// - SetConfig humidity <on|off>
// - SetConfig ch0 <Name>  (through ch3; use "default" to restore Ch0..Ch3)
// - Pause / Resume  (runtime-only pause/resume of InfluxDB and telemetry uploads)
//
// InfluxDB points uploaded (Measurement: Sensors, created only for detected sensors):
//
// - site=<from Preferences>, location=<from Preferences>, item=<Ch0..Ch3 or custom name>
//     temperature: time-averaged temperature (F), sampled every 5 s, averaged over 60 s.
//     humidity, dewPoint, absoluteHumidity: time-averaged values matching Temp_Monitor
//     (uploaded when humidity is enabled and the detected sensor supports humidity).
//
// - site=<from Preferences>, location=<from Preferences>, item=CPU
//     temperature: rolling average of the ESP32 CPU temperature (F).
//

// Uncomment this to log to the local LogServer instead of the remote one.
//#define LOG_SERVER_LOCAL

#include <WiFi.h>
#include <Wire.h>

#include "ArduinoBoard.h"

#if !defined(ARDUINO_WAVESHARE_ESP32_S3_ZERO) && !defined(ARDUINO_WAVESHARE_ESP32S3_ZERO_SENSORS) && !defined(ARDUINO_WAVESHARE_ESP32S3_ZERO_SENSORS2)
#error "This sketch requires a Waveshare ESP32-S3-Zero board."
#include "WrongBoard.h"
#endif

#include "LibraryVersion.h"
#include "WiFiSettings.h"
#include "TempMonitorSketch.h"

// This sketch's own version (e.g. "1.0"); MakeVersion() appends the shared
// LIBRARY_VERSION build number so shared library changes bump every sketch's
// compiled VERSION without manually editing each sketch.
const auto VERSION = MakeVersion("1.0");
constexpr auto SKETCH_NAME = "Temp_Multi_Monitor";

// Preferences (NVS) namespace names are limited to 15 characters; SKETCH_NAME exceeds
// that, so a shorter dedicated namespace is used instead.
constexpr auto PREFERENCES_NAMESPACE = "TempMultiMon";

// I2C bus pins (stock Waveshare ESP32-S3-Zero) and 4-channel multiplexor settings
constexpr uint8_t I2C_SDA_PIN = 1;
constexpr uint8_t I2C_SCL_PIN = 2;
constexpr uint8_t I2C_MUX_ADDRESS = TempMonitorSketch::DEFAULT_MUX_ADDRESS;
constexpr uint8_t NUM_CHANNELS = 4;

// How long loop() yields to the FreeRTOS idle task each pass so the CPU core halts
// (via WAITI) between sensor samples while WIFI_PS_MAX_MODEM + reduced TX power keep
// the 2.4 GHz radio cool.
constexpr uint8_t LOOP_SLEEP_MS = 100;

TempMonitorSketch sketch(SKETCH_NAME, VERSION, PREFERENCES_NAMESPACE, I2C_MUX_ADDRESS, NUM_CHANNELS);

void setup()
{
#ifdef ARDUINO_WAVESHARE_ESP32_S3_ZERO
   Wire.setPins(I2C_SDA_PIN, I2C_SCL_PIN);
   Wire.begin();
#endif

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
