//
// Measures Supply, Return, Tank, and Ambient temperatures from auto-detected I2C
// temperature sensors connected through a 4-channel I2C multiplexor (PCA9546A / TCA9546A),
// computes the pipe temperature differential (Delta = Supply - Return) when both Supply
// and Return sensors are present, uploads time-averaged readings to InfluxDB on a fixed
// interval, and publishes them over WebSocket telemetry. Intended for a headless
// Waveshare ESP32-S3-Zero board using the onboard NeoPixel LED for status.
//
// Behavior:
// - Uses the shared PublisherSketch class (see PublisherSketch.h) to own the boot/init
//   sequence: status LED, sensor init, site/location prompting, WiFi, OTA, InfluxDB
//   setup/post/flush, and the WebSocket telemetry client.
// - Prompts over Serial for the device's site and base location (e.g. "Tank1") on first
//   boot and persists them to Preferences (NVS). Each sensor's name ("Supply", "Return",
//   "Tank", "Ambient", and "Delta") is attached as the "item" tag in InfluxDB and the
//   item segment in Telemetry topics.
// - Probes the 4-channel I2C multiplexor (default address 0x70) and auto-detects a
//   TempSensor on each channel (BME280, HDC302x, SHT4x, SHT3x, MCP9808, MS5837):
//   - Channel 0: Supply
//   - Channel 1: Return
//   - Channel 2: Tank
//   - Channel 3: Ambient
// - All sensors are optional; any or all sensors (or the multiplexor itself) may be
//   missing without failing startup. InfluxDB points and Telemetry topics are only
//   created for sensors detected at boot, and Delta (Supply - Return) is only created
//   when both Supply and Return are detected.
// - Samples all detected sensors every SENSOR_INTERVAL_S seconds, accumulates
//   time-averaged temperatures (no humidity), and submits the averaged values to
//   Telemetry.
// - Posts the time-averaged points to InfluxDB every INFLUX_INTERVAL_S seconds.
// - Supports push-based OTA firmware updates and DeviceServer commands (GetConfig,
//   SetConfig, GetTopic, GetReadings).
//
// Failure handling:
// - Missing sensors are non-fatal; detected sensors continue to be sampled and uploaded,
//   and the sketch still boots online even if no sensors are attached.
// - Wi-Fi connectivity is monitored each loop (handled by SketchBase::loop()); on loss,
//   the device resets after SketchBase::WIFI_LOST_RESET_DELAY_S seconds if it cannot
//   reconnect.
//
// Wiring (Waveshare ESP32-S3-Zero):
// - 4-channel I2C multiplexor (0x70): VCC -> 3.3V (red), GND -> GND (black),
//   SDA -> GPIO 1 (blue), SCL -> GPIO 2 (yellow).
// - Downstream channels (temperature sensors may share the same I2C address across
//   different channels):
//   - Channel 0: Supply pipe sensor
//   - Channel 1: Return pipe sensor
//   - Channel 2: Tank temperature sensor
//   - Channel 3: Ambient temperature sensor
// - Status LED: onboard WS2812 NeoPixel (no external LED).
//
// Outputs:
// - Telemetry (created only for detected sensors):
//   - <Site>/HVAC/<Location>/Supply/Temperature  (F, Channel 0)
//   - <Site>/HVAC/<Location>/Return/Temperature  (F, Channel 1)
//   - <Site>/HVAC/<Location>/Delta/Temperature   (F, Supply - Return, when both present)
//   - <Site>/HVAC/<Location>/Tank/Temperature    (F, Channel 2)
//   - <Site>/HVAC/<Location>/Ambient/Temperature (F, Channel 3)
// - Serial: initialization status, resolved site/location, and per-channel detected
//   sensor types and addresses.
//
// InfluxDB points uploaded (Measurement: Sensors, created only for detected sensors):
//
// - site=<from Serial prompt/Preferences>, location=<from Serial prompt/Preferences>, item=Supply
//     temperature: time-averaged supply pipe temperature (F) over INFLUX_INTERVAL_S.
//
// - site=<from Serial prompt/Preferences>, location=<from Serial prompt/Preferences>, item=Return
//     temperature: time-averaged return pipe temperature (F) over INFLUX_INTERVAL_S.
//
// - site=<from Serial prompt/Preferences>, location=<from Serial prompt/Preferences>, item=Delta
//     temperature: time-averaged temperature differential (Supply - Return, F) over
//     INFLUX_INTERVAL_S (only when both Supply and Return are detected).
//
// - site=<from Serial prompt/Preferences>, location=<from Serial prompt/Preferences>, item=Tank
//     temperature: time-averaged tank temperature (F) over INFLUX_INTERVAL_S.
//
// - site=<from Serial prompt/Preferences>, location=<from Serial prompt/Preferences>, item=Ambient
//     temperature: time-averaged ambient temperature (F) over INFLUX_INTERVAL_S.
//
// - site=<from Serial prompt/Preferences>, location=<from Serial prompt/Preferences>, item=CPU
//     temperature: rolling average of the ESP32 CPU temperature (F).
//

// Uncomment this to log to the local LogServer instead of the remote one.
//#define LOG_SERVER_LOCAL

#include <Arduino.h>
#include <WiFi.h>
#include <Wire.h>
#include <array>
#include <cmath>
#include <sstream>
#include <string>

#include "ArduinoBoard.h"

#if !defined(ARDUINO_WAVESHARE_ESP32_S3_ZERO) && !defined(ARDUINO_WAVESHARE_ESP32S3_ZERO_SENSORS) && !defined(ARDUINO_WAVESHARE_ESP32S3_ZERO_SENSORS2)
#error "This sketch requires a Waveshare ESP32-S3-Zero board."
#include "WrongBoard.h"
#endif

#include "I2C.h"
#include "I2CMultiplexor.h"
#include "LibraryVersion.h"
#include "TempSensor.h"
#include "Timer.h"

#include "WiFiSettings.h"

#include "PublisherSketch.h"

// This sketch's own version (e.g. "1.0"); MakeVersion() appends the shared
// LIBRARY_VERSION build number so shared library changes bump every sketch's
// compiled VERSION without manually editing each sketch.
const auto VERSION = MakeVersion("1.02");
constexpr auto SKETCH_NAME = "Temp_Differential_Monitor";

// Preferences (NVS) namespace names are limited to 15 characters; SKETCH_NAME exceeds
// that, so a shorter dedicated namespace is used instead.
constexpr auto PREFERENCES_NAMESPACE = "TempDiffMon";

// I2C bus pins and 4-channel multiplexor address
constexpr uint8_t I2C_SDA_PIN = 1;
constexpr uint8_t I2C_SCL_PIN = 2;
constexpr uint8_t I2C_MUX_ADDRESS = 0x70;

///
/// <summary>
/// Indices into the per-channel sensor arrays.
/// </summary>
///
enum SensorIndex : uint8_t
{
   SUPPLY_INDEX = 0,
   RETURN_INDEX = 1,
   TANK_INDEX = 2,
   AMBIENT_INDEX = 3,
   NUM_SENSORS = 4,
};

///
/// <summary>
/// Static configuration for one I2C multiplexor sensor channel.
/// </summary>
///
struct ChannelConfig
{
   uint8_t channel;
   const char* item;
   const char* description;
};

constexpr std::array<ChannelConfig, NUM_SENSORS> CHANNEL_CONFIGS = { {
   { 0, "Supply", "Time-averaged supply pipe temperature" },
   { 1, "Return", "Time-averaged return pipe temperature" },
   { 2, "Tank", "Time-averaged tank temperature" },
   { 3, "Ambient", "Time-averaged ambient temperature" },
} };

constexpr auto ITEM_DELTA = "Delta";

// Timing and precision
constexpr uint8_t SENSOR_INTERVAL_S = 5;
constexpr uint8_t INFLUX_INTERVAL_S = 60;
constexpr uint8_t INFLUX_TEMP_DECIMAL_PLACES = 3;
constexpr uint8_t TELEMETRY_DECIMAL_PLACES = 2;

// How long loop() yields to the FreeRTOS idle task each pass so the CPU core halts
// (via WAITI) between sensor samples while WIFI_PS_MAX_MODEM + reduced TX power keep
// the 2.4 GHz radio cool.
constexpr uint8_t LOOP_SLEEP_MS = 100;

SketchConfig SKETCH_CONFIG = {
   .sketchName = SKETCH_NAME,
   .version = VERSION,
   .preferencesNamespace = PREFERENCES_NAMESPACE,
   .cpuFrequencyMhz = 80,
   .enableOTA = true,
};

InfluxConfig INFLUX_CONFIG = {
   .context = { INFLUXDB_BUCKET_7_DAY, nullptr, nullptr },
   .promptForContext = true,
};

TelemetryConfig TELEMETRY_CONFIG = {
   .group = TelemetryGroups::HVAC,
};

PublisherSketch sketch(SKETCH_CONFIG, INFLUX_CONFIG, TELEMETRY_CONFIG);

I2CMultiplexor mux(I2C_MUX_ADDRESS);
bool muxFound = false;

std::array<TempSensor, NUM_SENSORS> sensors;
std::array<bool, NUM_SENSORS> sensorDetected = {};
std::array<std::string, NUM_SENSORS> sensorLabels;
std::array<InfluxField*, NUM_SENSORS> tempFields = {};
std::array<TelemetryTopicHandle, NUM_SENSORS> topics;

bool deltaEnabled = false;
InfluxField* deltaTempField = nullptr;
TelemetryTopicHandle deltaTopic;

TimerSecs sensorTimer(SENSOR_INTERVAL_S);
TimerSecs uploadTimer(INFLUX_INTERVAL_S);

///
/// <summary>
/// Formats a sensor's detected type and 7-bit I2C address (e.g. "BME280 (0x77)").
/// </summary>
/// <param name="sensor">Initialized temperature sensor to describe.</param>
/// <returns>Formatted sensor type and hex I2C address.</returns>
///
static std::string formatSensorLabel(TempSensor* sensor)
{
   ASSERT(sensor != nullptr);

   std::ostringstream out;
   out << sensor->type() << " (0x" << std::hex << static_cast<uint16_t>(sensor->address()) << ")";
   return out.str();
}

///
/// <summary>
/// Probes the I2C bus for the 4-channel multiplexor and isolates all downstream channels.
/// </summary>
/// <returns>True if the multiplexor responded at I2C_MUX_ADDRESS; otherwise false.</returns>
///
static bool initMux()
{
   muxFound = I2C::exists(I2C_MUX_ADDRESS);
   if (muxFound)
   {
      mux.off();
   }
   return muxFound;
}

///
/// <summary>
/// Selects a multiplexor channel and auto-detects a temperature sensor on that channel.
/// </summary>
/// <param name="index">Sensor index into CHANNEL_CONFIGS.</param>
/// <returns>True if a readable temperature sensor was detected on the channel; otherwise false.</returns>
///
static bool initChannel(uint8_t index)
{
   ASSERT(index < NUM_SENSORS);

   if (!muxFound)
   {
      sensorDetected[index] = false;
      return false;
   }

   mux.select(CHANNEL_CONFIGS[index].channel);
   bool ok = sensors[index].begin(false);
   mux.off();

   sensorDetected[index] = ok;
   if (ok)
   {
      sensorLabels[index] = formatSensorLabel(&sensors[index]);
   }
   return ok;
}

///
/// <summary>
/// Formats a temperature value in Fahrenheit for GetReadings output.
/// </summary>
/// <param name="value">Temperature in Fahrenheit, or NAN if unavailable.</param>
/// <returns>Formatted string such as "120.5 F", or "NAN".</returns>
///
static std::string formatTemp(float value)
{
   if (isnan(value))
   {
      return "NAN";
   }

   std::ostringstream out;
   out.precision(1);
   out << std::fixed << value << " F";
   return out.str();
}

///
/// <summary>
/// Formats the latest time-averaged temperatures for each multiplexor channel (and Delta
/// when both Supply and Return are present) for the "GetReadings" command registered via
/// sketch.onReadings().
/// </summary>
/// <returns>Formatted readings text.</returns>
///
static std::string getReadings()
{
   std::ostringstream out;

   for (uint8_t i = 0; i < NUM_SENSORS; i++)
   {
      if (i > 0)
      {
         out << "\n";
      }

      out << CHANNEL_CONFIGS[i].item << " (Ch " << static_cast<uint16_t>(CHANNEL_CONFIGS[i].channel) << "): ";
      if (!sensorDetected[i] || tempFields[i] == nullptr)
      {
         out << "not detected";
      }
      else
      {
         out << formatTemp(tempFields[i]->get()) << " [" << sensorLabels[i] << "]";
      }
   }

   out << "\n" << ITEM_DELTA << ": ";
   if (deltaEnabled && deltaTempField != nullptr)
   {
      out << formatTemp(deltaTempField->get());
   }
   else
   {
      out << "unavailable";
   }

   return out.str();
}

///
/// <summary>
/// Reads all detected temperature sensors across their multiplexor channels, updates the
/// time-averaged InfluxDB fields (plus Delta when both Supply and Return are present),
/// and submits the averaged values to Telemetry.
/// </summary>
///
static void sampleSensors()
{
   std::array<float, NUM_SENSORS> temps = { NAN, NAN, NAN, NAN };

   for (uint8_t i = 0; i < NUM_SENSORS; i++)
   {
      if (!sensorDetected[i])
      {
         continue;
      }

      ASSERT(tempFields[i] != nullptr);

      mux.select(CHANNEL_CONFIGS[i].channel);
      float tempF = sensors[i].readTemperatureF();
      temps[i] = tempF;

      tempFields[i]->set(tempF);
      sketch.submit(topics[i], tempFields[i]->get());
   }

   if (muxFound)
   {
      mux.off();
   }

   if (deltaEnabled)
   {
      ASSERT(deltaTempField != nullptr);

      float deltaTempF = temps[SUPPLY_INDEX] - temps[RETURN_INDEX];
      deltaTempField->set(deltaTempF);
      sketch.submit(deltaTopic, deltaTempField->get());
   }
}

void setup()
{
#ifdef ARDUINO_WAVESHARE_ESP32_S3_ZERO
   Wire.setPins(I2C_SDA_PIN, I2C_SCL_PIN);
   Wire.begin();
#endif

   sketch.addSensor("I2C Mux", initMux, []() { return "0x70"; }, false);
   sketch.addSensor(CHANNEL_CONFIGS[SUPPLY_INDEX].item, []() { return initChannel(SUPPLY_INDEX); }, []() { return sensorLabels[SUPPLY_INDEX].c_str(); }, false);
   sketch.addSensor(CHANNEL_CONFIGS[RETURN_INDEX].item, []() { return initChannel(RETURN_INDEX); }, []() { return sensorLabels[RETURN_INDEX].c_str(); }, false);
   sketch.addSensor(CHANNEL_CONFIGS[TANK_INDEX].item, []() { return initChannel(TANK_INDEX); }, []() { return sensorLabels[TANK_INDEX].c_str(); }, false);
   sketch.addSensor(CHANNEL_CONFIGS[AMBIENT_INDEX].item, []() { return initChannel(AMBIENT_INDEX); }, []() { return sensorLabels[AMBIENT_INDEX].c_str(); }, false);

   sketch.onReadings(getReadings, "Reports the latest Supply, Return, Tank, Ambient, and Delta temperatures");

   sketch.begin();

   uint8_t detectedCount = 0;
   for (uint8_t i = 0; i < NUM_SENSORS; i++)
   {
      if (!sensorDetected[i])
      {
         continue;
      }

      detectedCount++;

      InfluxPoint* point = sketch.addPoint({ { "item", CHANNEL_CONFIGS[i].item } });
      tempFields[i] = point->addTimeAverageField(INFLUX_INTERVAL_S, "temperature", INFLUX_TEMP_DECIMAL_PLACES);

      topics[i] = sketch.createTopic(TelemetryTopicMetadata{
         .item = CHANNEL_CONFIGS[i].item,
         .quantity = TelemetryQuantities::TEMPERATURE,
         .unit = TelemetryUnits::FAHRENHEIT,
         .description = CHANNEL_CONFIGS[i].description,
         .decimals = TELEMETRY_DECIMAL_PLACES,
      });
   }

   deltaEnabled = sensorDetected[SUPPLY_INDEX] && sensorDetected[RETURN_INDEX];
   if (deltaEnabled)
   {
      InfluxPoint* deltaPoint = sketch.addPoint({ { "item", ITEM_DELTA } });
      deltaTempField = deltaPoint->addTimeAverageField(INFLUX_INTERVAL_S, "temperature", INFLUX_TEMP_DECIMAL_PLACES);

      deltaTopic = sketch.createTopic(TelemetryTopicMetadata{
         .item = ITEM_DELTA,
         .quantity = TelemetryQuantities::TEMPERATURE,
         .unit = TelemetryUnits::FAHRENHEIT,
         .description = "Time-averaged supply minus return temperature differential",
         .decimals = TELEMETRY_DECIMAL_PLACES,
      });
   }

   if (detectedCount == 0)
   {
      Logger.log("No temperature sensors detected; continuing online with no active sensor channels", LogSeverity::WARN);
   }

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

   if (sensorTimer.ready())
   {
      sampleSensors();
   }

   if (uploadTimer.ready())
   {
      sketch.postPoints();
   }

   // Yield to the FreeRTOS idle task (which halts the CPU core via WAITI) instead of
   // busy-spinning between sensor samples.
   delay(LOOP_SLEEP_MS);
}
