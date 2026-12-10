//
// Presence publisher.
//
// Reads an HLK-LD2410C 24 GHz mmWave radar sensor (UART on RX/TX at 256000 baud and/or
// digital OUT pin on GPIO 5) and publishes live sensing telemetry via PublisherSketch
// (telemetry-only, no InfluxDB) for consumption by Light_Controller and other subscribers.
// Also connects to the DeviceServer for OTA firmware updates, logging, and GetReadings,
// and turns the onboard status LED orange while the sensor's OUT pin (PresenceOut) is HIGH.
//
// Telemetry topics (site defaults to Bragg; location is prompted on first boot and saved):
// - <Site>/Presence/<Location>/MovingDistance: Moving target distance (cm)
// - <Site>/Presence/<Location>/MovingEnergy:   Moving target signal energy (%)
// - <Site>/Presence/<Location>/StillDistance:  Stationary target distance (cm)
// - <Site>/Presence/<Location>/StillEnergy:    Stationary target signal energy (%)
// - <Site>/Presence/<Location>/TargetState:    Target presence state (0=none, 1=moving, 2=still, 3=both)
// - <Site>/Presence/<Location>/PresenceOut:    Digital OUT pin presence state (0 or 1)
//
// DeviceServer commands:
// - GetReadings (gr): Reports live LD2410C radar readings and OUT pin state.
//
// Hardware: Waveshare ESP32-S3-Zero with:
// - HLK-LD2410C wired to 5V, GND, OUT -> GPIO 5, sensor TX -> board RX (GPIO 44), and
//   sensor RX -> board TX (GPIO 43).
//

#include <Arduino.h>
#include <array>
#include <sstream>
#include <string>

#include "ArduinoBoard.h"
#include "ColorX.h"
#include "LD2410.h"
#include "LibraryVersion.h"
#include "Logger.h"
#include "TelemetryUnits.h"
#include "Timer.h"

#include "WiFiSettings.h"

#include "PublisherSketch.h"

const auto VERSION = MakeVersion("1.0");
constexpr auto SKETCH_NAME = "Presence_Publisher";
constexpr auto PREFERENCES_NAMESPACE = "PresencePub";

// ----------- Pins
constexpr uint8_t SENSOR_OUT_PIN = 5;

// ----------- Telemetry
constexpr uint8_t TELEMETRY_PUBLISH_RATE_HZ = 4;
constexpr uint16_t TELEMETRY_PUBLISH_INTERVAL_MS = 1000 / TELEMETRY_PUBLISH_RATE_HZ;

TelemetryTopicHandle movingDistanceTopic;
TelemetryTopicHandle movingEnergyTopic;
TelemetryTopicHandle stillDistanceTopic;
TelemetryTopicHandle stillEnergyTopic;
TelemetryTopicHandle targetStateTopic;
TelemetryTopicHandle presenceOutTopic;

SketchConfig SKETCH_CONFIG = {
   .sketchName = SKETCH_NAME,
   .version = VERSION,
   .preferencesNamespace = PREFERENCES_NAMESPACE,
   .cpuFrequencyMhz = 80,
   .enableOTA = true,
};

TelemetryConfig TELEMETRY_CONFIG = {
   .group = TelemetryGroups::PRESENCE,
   .quantity = TelemetryQuantities::MOVING_DISTANCE,
   .decimals = 0,
   .unit = TelemetryUnits::CENTIMETERS,
   .description = "Moving target distance",
   .publishIntervalMs = TELEMETRY_PUBLISH_INTERVAL_MS,
};

PublisherSketch sketch(SKETCH_CONFIG, TELEMETRY_CONFIG);
LD2410 sensor(RX, TX, SENSOR_OUT_PIN);
Timer telemetryTimer(TELEMETRY_PUBLISH_INTERVAL_MS);
bool showingPresenceLed = false;
bool lastPresenceOut = false;

///
/// <summary>
/// Updates the onboard status LED to orange while the sensor's OUT pin is HIGH
/// (PresenceOut == 1), restoring the normal RUNNING color when OUT goes LOW.
/// Leaves non-RUNNING statuses (connecting, updating, failed) and Locate flashing intact.
/// </summary>
/// <param name="presenceOut">True when the LD2410C OUT pin is HIGH.</param>
///
void updatePresenceLed(bool presenceOut)
{
#ifdef ARDUINO_NEOPIXEL_SUPPORTED
   bool isNormalRunning = (sketch.getStatus()->currentStatus() == Status::RUNNING) && !sketch.isLocating();
   bool showOrange = isNormalRunning && presenceOut;

   if (showOrange == showingPresenceLed)
   {
      return;
   }

   showingPresenceLed = showOrange;
   if (showOrange)
   {
      sketch.arduino.neoPixel.runAtNextRisingEdge([]()
      {
         sketch.arduino.neoPixel.setColor(Color::ORANGE);
         sketch.arduino.neoPixel.turnOn();
      });
   }
   else if (isNormalRunning)
   {
      sketch.getStatus()->applyTransient(Status::RUNNING);
   }
#else
   (void)presenceOut;
#endif
}

///
/// <summary>
/// Publishes the latest LD2410C sensing values to the telemetry server.
/// </summary>
///
void publishTelemetry()
{
   if (sensor.hasFrame())
   {
      // Submit distance and energy before target state so subscribers already have the
      // matching frame measurements when a state transition arrives.
      sketch.submit(movingDistanceTopic, sensor.movingDistanceCm());
      sketch.submit(movingEnergyTopic, sensor.movingEnergy());
      sketch.submit(stillDistanceTopic, sensor.stationaryDistanceCm());
      sketch.submit(stillEnergyTopic, sensor.stationaryEnergy());
      sketch.submit(targetStateTopic, static_cast<uint8_t>(sensor.targetState()));
   }

   sketch.submit(presenceOutTopic, sensor.isOutPinHigh() ? 1 : 0);
}

///
/// <summary>
/// Builds a formatted summary of the latest LD2410C UART radar readings (target state,
/// moving distance/energy, and stationary distance/energy).
/// </summary>
/// <returns>Formatted radar readings string, or "UART: no frames" if no frame has arrived.</returns>
///
std::string formatRadarValues()
{
   std::ostringstream out;
   if (sensor.hasFrame())
   {
      out << "Target: " << sensor.targetStateText()
          << ", Moving: " << sensor.movingDistanceCm() << " cm (" << static_cast<uint16_t>(sensor.movingEnergy()) << "%)"
          << ", Still: " << sensor.stationaryDistanceCm() << " cm (" << static_cast<uint16_t>(sensor.stationaryEnergy()) << "%)";
   }
   else
   {
      out << "UART: no frames";
   }

   return out.str();
}

///
/// <summary>
/// Builds a formatted summary of the latest LD2410C radar readings for the DeviceServer
/// "GetReadings" command.
/// </summary>
/// <returns>Formatted readings string.</returns>
///
std::string formatReadings()
{
   return formatRadarValues() + ", OUT: " + (sensor.isOutPinHigh() ? "HIGH" : "LOW");
}

void setup()
{
   sketch.addSensor("LD2410C", []()
   {
      sensor.begin();
      pinMode(SENSOR_OUT_PIN, INPUT_PULLDOWN);
      return true;
   });
   movingDistanceTopic = sketch.createTopic(TelemetryTopicMetadata{
      .quantity = TelemetryQuantities::MOVING_DISTANCE,
      .unit = TelemetryUnits::CENTIMETERS,
      .description = "Moving target distance",
      .decimals = 0,
   });
   movingEnergyTopic = sketch.createTopic(TelemetryTopicMetadata{
      .quantity = TelemetryQuantities::MOVING_ENERGY,
      .unit = TelemetryUnits::PERCENT,
      .description = "Moving target signal energy",
      .decimals = 0,
   });
   stillDistanceTopic = sketch.createTopic(TelemetryTopicMetadata{
      .quantity = TelemetryQuantities::STILL_DISTANCE,
      .unit = TelemetryUnits::CENTIMETERS,
      .description = "Stationary target distance",
      .decimals = 0,
   });
   stillEnergyTopic = sketch.createTopic(TelemetryTopicMetadata{
      .quantity = TelemetryQuantities::STILL_ENERGY,
      .unit = TelemetryUnits::PERCENT,
      .description = "Stationary target signal energy",
      .decimals = 0,
   });
   targetStateTopic = sketch.createTopic(TelemetryTopicMetadata{
      .quantity = TelemetryQuantities::TARGET_STATE,
      .description = "Target presence state (0 = none, 1 = moving, 2 = stationary, 3 = both)",
      .decimals = 0,
   });
   presenceOutTopic = sketch.createTopic(TelemetryTopicMetadata{
      .quantity = TelemetryQuantities::PRESENCE_OUT,
      .description = "Digital OUT pin presence state (0 = none, 1 = detected)",
      .decimals = 0,
   });
   sketch.onReadings(formatReadings, "Reports the latest LD2410C radar readings");

   sketch.begin();
   lastPresenceOut = sensor.isOutPinHigh();
   sketch.completeInitialization();
}

void loop()
{
   sensor.read();

   bool presenceOut = sensor.isOutPinHigh();
   if (presenceOut != lastPresenceOut)
   {
      lastPresenceOut = presenceOut;
      Logger.log(
         std::string("PresenceOut changed to ") + (presenceOut ? "true" : "false") + " (" + formatRadarValues() + ")",
         LogSeverity::INFO,
         "Presence");
   }

   if (telemetryTimer.ready())
   {
      publishTelemetry();
   }

   sketch.loop();
   updatePresenceLed(presenceOut);
}
