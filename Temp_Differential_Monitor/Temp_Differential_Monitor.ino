//
// Measures supply and return pipe temperatures from two auto-detected I2C temperature
// sensors on a shared I2C bus, computes the temperature differential (Supply - Return),
// uploads time-averaged readings to InfluxDB on a fixed interval, and publishes them
// over WebSocket telemetry. Intended for a headless Waveshare ESP32-S3-Zero board using
// the onboard NeoPixel LED for status.
//
// Behavior:
// - Uses the shared PublisherSketch class (see PublisherSketch.h) to own the boot/init
//   sequence: status LED, sensor init, site/location prompting, WiFi, OTA, InfluxDB
//   setup/post/flush, and the WebSocket telemetry client.
// - Prompts over Serial for the device's site and base location (e.g. "Tank1") on first
//   boot and persists them to Preferences (NVS). Supply, Return, and Delta are attached
//   as the "item" tag in InfluxDB and the item segment in Telemetry topics.
// - Auto-detects two I2C temperature sensors at distinct addresses via TempSensor
//   (BME280, HDC302x, SHT4x, SHT3x, MCP9808, MS5837). When both sensors are the same
//   type, the sensor at the default I2C address is assigned to Supply and the alternate
//   address to Return (e.g. BME280 0x77/0x76, HDC302x or SHT3x 0x44/0x45, MCP9808
//   0x18/0x19). When two different sensor types are detected, prompts over Serial for
//   which sensor is Supply and saves the chosen I2C address to Preferences (NVS) for
//   unattended reboots.
// - Samples both sensors every SENSOR_INTERVAL_S seconds, accumulates time-averaged
//   Supply, Return, and Delta temperatures (no humidity), and submits the averaged
//   values to Telemetry.
// - Posts the time-averaged points to InfluxDB every INFLUX_INTERVAL_S seconds.
// - Supports push-based OTA firmware updates and DeviceServer commands (GetConfig,
//   SetConfig, GetTopic, GetReadings).
//
// Failure handling:
// - Both sensors are required; if fewer than two supported I2C sensors are detected or
//   either fails verification at startup, the sketch logs the error and resets after
//   SketchConfig::sensorFailureResetDelayS seconds (after WiFi/OTA are already up so an
//   OTA fix can still be pushed).
// - Wi-Fi connectivity is monitored each loop (handled by SketchBase::loop()); on loss,
//   the device resets after SketchBase::WIFI_LOST_RESET_DELAY_S seconds if it cannot
//   reconnect.
//
// Wiring (Waveshare ESP32-S3-Zero):
// - Both I2C sensors share the bus: VCC -> 3.3V (red), GND -> GND (black),
//   SDA -> GPIO 1 (blue), SCL -> GPIO 2 (yellow).
// - The two sensors must have distinct I2C addresses (for same-type pairs, leave the
//   Supply sensor at its default address and configure the Return sensor to an
//   alternate address).
// - Status LED: onboard WS2812 NeoPixel (no external LED).
//
// Outputs:
// - Telemetry:
//   - <Site>/HVAC/<Location>/Supply/Temperature (F)
//   - <Site>/HVAC/<Location>/Return/Temperature (F)
//   - <Site>/HVAC/<Location>/Delta/Temperature  (F, Supply - Return)
// - Serial: initialization status, resolved site/location, detected sensor types/
//   addresses, and Supply/Return assignment.
//
// InfluxDB points uploaded (Measurement: Sensors):
//
// - site=<from Serial prompt/Preferences>, location=<from Serial prompt/Preferences>, item=Supply
//     temperature: time-averaged supply pipe temperature (F) over INFLUX_INTERVAL_S.
//
// - site=<from Serial prompt/Preferences>, location=<from Serial prompt/Preferences>, item=Return
//     temperature: time-averaged return pipe temperature (F) over INFLUX_INTERVAL_S.
//
// - site=<from Serial prompt/Preferences>, location=<from Serial prompt/Preferences>, item=Delta
//     temperature: time-averaged temperature differential (Supply - Return, F) over
//     INFLUX_INTERVAL_S.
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
#include <cstring>
#include <sstream>
#include <string>

#include "ArduinoBoard.h"

#if !defined(ARDUINO_WAVESHARE_ESP32_S3_ZERO) && !defined(ARDUINO_WAVESHARE_ESP32S3_ZERO_SENSORS) && !defined(ARDUINO_WAVESHARE_ESP32S3_ZERO_SENSORS2)
#error "This sketch requires a Waveshare ESP32-S3-Zero board."
#include "WrongBoard.h"
#endif

#include "LibraryVersion.h"
#include "SerialX.h"
#include "TempSensor.h"
#include "Timer.h"

#include "WiFiSettings.h"

#include "PublisherSketch.h"

// This sketch's own version (e.g. "1.0"); MakeVersion() appends the shared
// LIBRARY_VERSION build number so shared library changes bump every sketch's
// compiled VERSION without manually editing each sketch.
const auto VERSION = MakeVersion("1.0");
constexpr auto SKETCH_NAME = "Temp_Differential_Monitor";

// Preferences (NVS) namespace names are limited to 15 characters; SKETCH_NAME exceeds
// that, so a shorter dedicated namespace is used instead.
constexpr auto PREFERENCES_NAMESPACE = "TempDiffMon";
constexpr auto SUPPLY_ADDR_PREF_KEY = "supplyAddr";
constexpr uint8_t PROMPT_TIMEOUT_S = 10;

// I2C bus pins
constexpr uint8_t I2C_SDA_PIN = 1;
constexpr uint8_t I2C_SCL_PIN = 2;

// Item names shared across InfluxDB tags and Telemetry topics
constexpr auto ITEM_SUPPLY = "Supply";
constexpr auto ITEM_RETURN = "Return";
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
   .promptForContext = true,
};

TelemetryConfig TELEMETRY_CONFIG = {
   .group = TelemetryGroups::HVAC,
};

PublisherSketch sketch(SKETCH_CONFIG, INFLUX_CONFIG, TELEMETRY_CONFIG);

TempSensor sensorA;
TempSensor sensorB;
TempSensor* supplySensor = nullptr;
TempSensor* returnSensor = nullptr;
std::string sensorALabel;
std::string sensorBLabel;

InfluxField* supplyTempField = nullptr;
InfluxField* returnTempField = nullptr;
InfluxField* deltaTempField = nullptr;

TelemetryTopicHandle supplyTopic;
TelemetryTopicHandle returnTopic;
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
/// Assigns the two auto-detected sensors to Supply and Return. When both sensors are the
/// same type, sensorA (probed at the default address first) is Supply and sensorB is
/// Return. When the sensors are different types, prompts over Serial for which sensor is
/// Supply and persists the chosen I2C address to Preferences (NVS).
/// </summary>
///
static void assignSupplyAndReturn()
{
   ASSERT(sensorA.exists());
   ASSERT(sensorB.exists());

   if (strcmp(sensorA.type(), sensorB.type()) == 0)
   {
      supplySensor = &sensorA;
      returnSensor = &sensorB;
   }
   else
   {
      bool hasSaved = false;
      size_t savedIndex = 0;

      sketch.arduino.preferences.begin(PREFERENCES_NAMESPACE, true);
      if (sketch.arduino.preferences.isKey(SUPPLY_ADDR_PREF_KEY))
      {
         uint8_t savedAddr = sketch.arduino.preferences.getUChar(SUPPLY_ADDR_PREF_KEY, 0);
         if (savedAddr == sensorA.address())
         {
            hasSaved = true;
            savedIndex = 0;
         }
         else if (savedAddr == sensorB.address())
         {
            hasSaved = true;
            savedIndex = 1;
         }
      }
      sketch.arduino.preferences.end();

      std::array<String, 2> options = {
         String(sensorALabel.c_str()),
         String(sensorBLabel.c_str()),
      };

      size_t chosenIndex = savedIndex;
      if (hasSaved)
      {
         if (Serial)
         {
            Serial.println("Different sensor types detected. Select the Supply sensor:");
            for (size_t i = 0; i < options.size(); i++)
            {
               Serial.print("  ");
               Serial.print(i + 1);
               Serial.print(": ");
               Serial.print(options[i]);
               if (i == savedIndex)
               {
                  Serial.print(" (saved)");
               }
               Serial.println();
            }
            chosenIndex = SerialX::readSelectionWithTimeout(options.size(), savedIndex, PROMPT_TIMEOUT_S * 1000UL);
         }
      }
      else
      {
         chosenIndex = SerialX::promptForOption(
            "Different sensor types detected. Select the Supply sensor:",
            options.data(),
            options.size());
      }

      supplySensor = (chosenIndex == 0) ? &sensorA : &sensorB;
      returnSensor = (chosenIndex == 0) ? &sensorB : &sensorA;

      if (!hasSaved || chosenIndex != savedIndex)
      {
         sketch.arduino.preferences.begin(PREFERENCES_NAMESPACE, false);
         sketch.arduino.preferences.putUChar(SUPPLY_ADDR_PREF_KEY, supplySensor->address());
         sketch.arduino.preferences.end();
      }
   }

   Logger.log("Sensor assignment: Supply=" + formatSensorLabel(supplySensor) + ", Return=" + formatSensorLabel(returnSensor));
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
/// Formats the latest time-averaged Supply, Return, and Delta temperatures for the
/// "GetReadings" command registered via sketch.onReadings().
/// </summary>
/// <returns>Formatted readings text.</returns>
///
static std::string getReadings()
{
   ASSERT(supplySensor != nullptr);
   ASSERT(returnSensor != nullptr);
   ASSERT(supplyTempField != nullptr);
   ASSERT(returnTempField != nullptr);
   ASSERT(deltaTempField != nullptr);

   return
      "supply=" + formatTemp(supplyTempField->get()) + " [" + formatSensorLabel(supplySensor) + "]\n" +
      "return=" + formatTemp(returnTempField->get()) + " [" + formatSensorLabel(returnSensor) + "]\n" +
      "delta=" + formatTemp(deltaTempField->get());
}

///
/// <summary>
/// Reads both temperature sensors, updates the time-averaged InfluxDB fields for Supply,
/// Return, and Delta (Supply - Return), and submits the averaged values to Telemetry.
/// </summary>
///
static void sampleSensors()
{
   ASSERT(supplySensor != nullptr);
   ASSERT(returnSensor != nullptr);
   ASSERT(supplyTempField != nullptr);
   ASSERT(returnTempField != nullptr);
   ASSERT(deltaTempField != nullptr);

   float supplyTempF = supplySensor->readTemperatureF();
   float returnTempF = returnSensor->readTemperatureF();
   float deltaTempF = supplyTempF - returnTempF;

   supplyTempField->set(supplyTempF);
   returnTempField->set(returnTempF);
   deltaTempField->set(deltaTempF);

   sketch.submit(supplyTopic, supplyTempField->get());
   sketch.submit(returnTopic, returnTempField->get());
   sketch.submit(deltaTopic, deltaTempField->get());
}

void setup()
{
#ifdef ARDUINO_WAVESHARE_ESP32_S3_ZERO
   Wire.setPins(I2C_SDA_PIN, I2C_SCL_PIN);
   Wire.begin();
#endif

   sketch.addSensor(
      "Sensor 1",
      []()
      {
         bool ok = sensorA.begin(false);
         if (ok)
         {
            sensorALabel = formatSensorLabel(&sensorA);
         }
         return ok;
      },
      []()
      {
         return sensorALabel.c_str();
      });
   sketch.addSensor(
      "Sensor 2",
      []()
      {
         bool ok = sensorB.begin(false, false, sensorA.address());
         if (ok)
         {
            sensorBLabel = formatSensorLabel(&sensorB);
         }
         return ok;
      },
      []()
      {
         return sensorBLabel.c_str();
      });

   supplyTopic = sketch.createTopic(TelemetryTopicMetadata{
      .item = ITEM_SUPPLY,
      .quantity = TelemetryQuantities::TEMPERATURE,
      .unit = TelemetryUnits::FAHRENHEIT,
      .description = "Time-averaged supply pipe temperature",
      .decimals = TELEMETRY_DECIMAL_PLACES,
   });
   returnTopic = sketch.createTopic(TelemetryTopicMetadata{
      .item = ITEM_RETURN,
      .quantity = TelemetryQuantities::TEMPERATURE,
      .unit = TelemetryUnits::FAHRENHEIT,
      .description = "Time-averaged return pipe temperature",
      .decimals = TELEMETRY_DECIMAL_PLACES,
   });
   deltaTopic = sketch.createTopic(TelemetryTopicMetadata{
      .item = ITEM_DELTA,
      .quantity = TelemetryQuantities::TEMPERATURE,
      .unit = TelemetryUnits::FAHRENHEIT,
      .description = "Time-averaged supply minus return temperature differential",
      .decimals = TELEMETRY_DECIMAL_PLACES,
   });

   sketch.onReadings(getReadings, "Reports the latest Supply, Return, and Delta temperatures");

   sketch.begin();

   assignSupplyAndReturn();

   InfluxPoint* supplyPoint = sketch.addPoint({ { "item", ITEM_SUPPLY } });
   supplyTempField = supplyPoint->addTimeAverageField(INFLUX_INTERVAL_S, "temperature", INFLUX_TEMP_DECIMAL_PLACES);

   InfluxPoint* returnPoint = sketch.addPoint({ { "item", ITEM_RETURN } });
   returnTempField = returnPoint->addTimeAverageField(INFLUX_INTERVAL_S, "temperature", INFLUX_TEMP_DECIMAL_PLACES);

   InfluxPoint* deltaPoint = sketch.addPoint({ { "item", ITEM_DELTA } });
   deltaTempField = deltaPoint->addTimeAverageField(INFLUX_INTERVAL_S, "temperature", INFLUX_TEMP_DECIMAL_PLACES);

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
