#pragma once

#include <sstream>
#include <string>

#include "MonitorSketch.h"
#include "TelemetryClient.h"
#include "TelemetryUnits.h"
#include "TempSensor.h"
#include "Timer.h"

///
/// <summary>
/// A MonitorSketch specialized for a single temperature/humidity sensor. Owns the
/// temperature, humidity, dew point, and absolute humidity time-averaged Influx
/// fields, samples the sensor, publishes averaged temperature telemetry, and exposes a
/// "GetReadings" DeviceServer command. Shared by Temp_Monitor (headless) and
/// Temp_Monitor_Display (with display); the display sketch layers its own rendering on top
/// of the values this class already tracks.
/// </summary>
///
class TempMonitorSketch : public MonitorSketch
{
public:
   /// <summary>How often, in seconds, the time-averaged Influx fields are uploaded (and the averaging period of those fields).</summary>
   static constexpr uint8_t INFLUX_INTERVAL_S = 60;

   /// <summary>Decimal places used when uploading/reporting temperature and dew point.</summary>
   static constexpr uint8_t INFLUX_TEMP_DECIMAL_PLACES = 3;

   /// <summary>Decimal places used when uploading/reporting humidity and absolute humidity.</summary>
   static constexpr uint8_t INFLUX_HUMIDITY_DECIMAL_PLACES = 2;

private:
   /// <summary>How often, in milliseconds, updateReadings() samples the sensor.</summary>
   static constexpr uint16_t SENSOR_INTERVAL_MS = 5000;

   /// <summary>Decimal places used for the published temperature topic.</summary>
   static constexpr uint8_t TELEMETRY_DECIMAL_PLACES = 2;

   /// <summary>Maximum rate, in samples per second, at which temperature telemetry is published.</summary>
   static constexpr uint16_t TELEMETRY_PUBLISH_RATE_PER_SEC = 1;

   TempSensor _sensor;
   bool _allowEsp32Fallback = false;
   TimerSecs _uploadTimer{ INFLUX_INTERVAL_S };
   Timer _sensorTimer{ SENSOR_INTERVAL_MS };
   Timer _telemetryPublishTimer{ 1000 / TELEMETRY_PUBLISH_RATE_PER_SEC };
   std::string _telemetryTopic;
   TelemetryEventHandler _telemetryHandler;
   TelemetryPublisher* _telemetryClient = nullptr;

   InfluxField* _tempField = nullptr;
   InfluxField* _humField = nullptr;
   InfluxField* _dewPointField = nullptr;
   InfluxField* _absoluteHumidityField = nullptr;

   /// <summary>The single instance, used by the static bridge functions _initSensor()/_sensorTypeLabel() to reach the instance.</summary>
   inline static TempMonitorSketch* _tempInstance = nullptr;

   ///
   /// <summary>
   /// Initializes the sensor. Registered with addSensor() from begin() since
   /// addSensor() only accepts a captureless function pointer.
   /// </summary>
   /// <returns>True if the sensor initialized successfully.</returns>
   ///
   static bool _initSensor()
   {
      return _tempInstance->_sensor.begin(false, _tempInstance->_allowEsp32Fallback);
   }

   ///
   /// <summary>
   /// Returns the sensor's type label. Registered with addSensor() from begin() since
   /// addSensor() only accepts a captureless function pointer.
   /// </summary>
   /// <returns>The sensor's type label.</returns>
   ///
   static const char* _sensorTypeLabel()
   {
      return _tempInstance->_sensor.type();
   }

   ///
   /// <summary>
   /// Formats the latest temperature, humidity, dew point, and absolute humidity for the
   /// "GetReadings" command registered via onReadings().
   /// </summary>
   /// <returns>Formatted readings text.</returns>
   ///
   std::string _getReadings() const
   {
      auto formatVal = [](float val, int decimals, const char* unit) -> std::string
      {
         if (isnan(val))
         {
            return "NAN";
         }
         std::ostringstream out;
         out.precision(decimals);
         out << std::fixed << val << " " << unit;
         return out.str();
      };

      return
         "temperature=" + formatVal(temp(), 1, "F") + "\n" +
         "humidity=" + formatVal(humidity(), 1, "%") + "\n" +
         "dewPoint=" + formatVal(dewPoint(), 1, "F") + "\n" +
         "absoluteHumidity=" + formatVal(absoluteHumidity(), 2, "g/m3");
   }

   ///
   /// <summary>
   /// Creates the site/location-specific temperature topic and starts the telemetry
   /// publisher after the shared monitor initialization has completed.
   /// </summary>
   ///
   void _afterOTASetup() override
   {
      _telemetryTopic = "Temperature";
      const InfluxContext& resolvedSite = context();
      if (resolvedSite.site != nullptr && resolvedSite.site[0] != '\0')
      {
         _telemetryTopic += std::string("/") + resolvedSite.site;
      }
      if (resolvedSite.location != nullptr && resolvedSite.location[0] != '\0')
      {
         _telemetryTopic += std::string("/") + resolvedSite.location;
      }

      TelemetryConfig telemetryConfig = {
         .topic = _telemetryTopic.c_str(),
         .decimals = TELEMETRY_DECIMAL_PLACES,
         .unit = TelemetryUnits::FAHRENHEIT,
         .description = "Time-averaged temperature",
         .maxPublishRatePerSec = TELEMETRY_PUBLISH_RATE_PER_SEC,
      };
      _telemetryClient = new TelemetryPublisher(_telemetryTopic, telemetryConfig, _status, &_telemetryHandler);
      _telemetryClient->connect(_arduino, _status);
   }

   ///
   /// <summary>
   /// Polls telemetry and queues the latest time-averaged temperature for publishing.
   /// </summary>
   ///
   void _beforeOTACheck() override
   {
      ASSERT(_telemetryClient != nullptr);

      if (_telemetryClient->isStarted())
      {
#ifndef ARDUINO_PLAYGROUND_SUPPORTED
         delay(1);
#endif
         if (_telemetryPublishTimer.ready())
         {
            _telemetryClient->setValue(temp());
         }
      }

      _telemetryClient->loop();
   }

   public:
   ///
   /// <summary>
   /// Creates a TempMonitorSketch bound to the given board. Register any extra loop
   /// hooks afterward, then call begin(); the temp/humidity sensor itself is owned and
   /// registered internally. SketchConfig's enableOTA/enableRebooter and InfluxConfig's
   /// post interval/prompt-for-context/CPU temp are identical across all
   /// TempMonitorSketch-based sketches, so they are fixed internally rather than passed in.
   /// </summary>
   /// <param name="sketchName">Sketch name, printed at boot and used as the OTA update identifier.</param>
   /// <param name="version">Sketch version string, printed at boot and used for OTA update checks.</param>
   /// <param name="preferencesNamespace">Preferences (NVS) namespace used to persist the prompted Influx site/location.</param>
   /// <param name="allowEsp32Fallback">True to use the ESP32 CPU temperature sensor when no external sensor is detected; defaults to false.</param>
   ///
   TempMonitorSketch(
      const char* sketchName,
      const char* version,
      const char* preferencesNamespace,
      bool allowEsp32Fallback = false)
      : MonitorSketch(
                    SketchConfig{ .sketchName = sketchName, .version = version, .preferencesNamespace = preferencesNamespace, .cpuFrequencyMhz = 80, .enableOTA = true },
                    InfluxConfig{ .promptForContext = true, .promptForBucket = true, .includeCpuTemp = true }),
#ifdef ARDUINO_DISPLAY_SUPPORTED
        _telemetryHandler(_status, &arduino)
#else
        _telemetryHandler(_status)
#endif
   {
      ASSERT(_tempInstance == nullptr);

      _allowEsp32Fallback = allowEsp32Fallback;
      _tempInstance = this;
   }

   ///
   /// <summary>
   /// Registers the sensor init hook, then runs MonitorSketch::begin() and registers
   /// the temperature/humidity/dew point/absolute humidity time-averaged Influx fields,
   /// the temperature telemetry topic, and the "GetReadings" DeviceServer command.
   /// </summary>
   ///
   void begin()
   {
      // Register before MonitorSketch::begin() so the sensor initializes before WiFi/Influx.
      // Static bridge functions are needed because addSensor() accepts function pointers.
      addSensor("Sensor", _initSensor, _sensorTypeLabel);
      onReadings([this]() { return _getReadings(); }, "Reports the latest temperature, humidity, dew point, and absolute humidity");

      MonitorSketch::begin();

      InfluxPoint* point = addPoint({ { "item", "Sensor" } });
      _tempField = point->addTimeAverageField(INFLUX_INTERVAL_S, "temperature", INFLUX_TEMP_DECIMAL_PLACES);
      _humField = point->addTimeAverageField(INFLUX_INTERVAL_S, "humidity", INFLUX_HUMIDITY_DECIMAL_PLACES);
      _dewPointField = point->addTimeAverageField(INFLUX_INTERVAL_S, "dewPoint", INFLUX_TEMP_DECIMAL_PLACES);
      _absoluteHumidityField = point->addTimeAverageField(INFLUX_INTERVAL_S, "absoluteHumidity", INFLUX_HUMIDITY_DECIMAL_PLACES);
   }

   ///
   /// <summary>
   /// Runs MonitorSketch::loop(), then samples the sensor and updates the
   /// time-averaged Influx fields, once per sensorIntervalMs. Telemetry publishes the
   /// latest averaged temperature while the shared monitor loop polls its connection.
   /// Call once per loop().
   /// </summary>
   ///
   void loop()
   {
      MonitorSketch::loop();

      if (_uploadTimer.ready())
      {
         postPoints();
      }

      if (!_sensorTimer.ready())
      {
         return;
      }

      Readings readings = _sensor.readAll();
      _tempField->set(readings.tempF);
      _humField->set(readings.humidity);
      _dewPointField->set(readings.dewPointF);
      _absoluteHumidityField->set(readings.absoluteHumidity);
   }

   /// <summary>Current time-averaged temperature, in Fahrenheit.</summary>
   float temp() const { return _tempField->get(); }

   /// <summary>Current time-averaged relative humidity, 0-100%.</summary>
   float humidity() const { return _humField->get(); }

   /// <summary>Current time-averaged dew point, in Fahrenheit.</summary>
   float dewPoint() const { return _dewPointField->get(); }

   /// <summary>Current time-averaged absolute humidity, in grams per cubic meter.</summary>
   float absoluteHumidity() const { return _absoluteHumidityField->get(); }

   /// <summary>The underlying sensor, for callers that need type()/supportsHumidity()/etc.</summary>
   TempSensor& sensor() { return _sensor; }
};
