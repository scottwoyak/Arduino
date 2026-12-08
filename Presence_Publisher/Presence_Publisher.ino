//
// Presence publisher.
//
// Reads an HLK-LD2410C 24 GHz mmWave radar sensor (UART on RX/TX at 256000 baud and/or
// digital OUT pin on GPIO 5) and publishes live sensing telemetry via PublisherSketch
// (telemetry-only, no InfluxDB) for consumption by Light_Controller and other subscribers.
// Also connects to the DeviceServer for OTA firmware updates, logging, and GetReadings,
// and turns the onboard status LED orange while the sensor's OUT pin (LxPresenceOut) is HIGH.
//
// Telemetry topics (site defaults to Bragg; location is prompted on first boot and saved):
// - LxMovingDistance/<site>/<location>: Moving target distance (cm)
// - LxMovingEnergy/<site>/<location>:   Moving target signal energy (%)
// - LxStillDistance/<site>/<location>:  Stationary target distance (cm)
// - LxStillEnergy/<site>/<location>:    Stationary target signal energy (%)
// - LxTargetState/<site>/<location>:    Target presence state (0=none, 1=moving, 2=still, 3=both)
// - LxPresenceOut/<site>/<location>:    Digital OUT pin presence state (0 or 1)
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
constexpr size_t MAX_TOPIC_LENGTH = 64;
constexpr uint8_t TELEMETRY_PUBLISH_RATE_HZ = 4;
constexpr uint16_t TELEMETRY_PUBLISH_INTERVAL_MS = 1000 / TELEMETRY_PUBLISH_RATE_HZ;
constexpr auto MOVING_DISTANCE_TOPIC_PREFIX = "LxMovingDistance";
constexpr auto MOVING_ENERGY_TOPIC_PREFIX = "LxMovingEnergy";
constexpr auto STILL_DISTANCE_TOPIC_PREFIX = "LxStillDistance";
constexpr auto STILL_ENERGY_TOPIC_PREFIX = "LxStillEnergy";
constexpr auto TARGET_STATE_TOPIC_PREFIX = "LxTargetState";
constexpr auto PRESENCE_OUT_TOPIC_PREFIX = "LxPresenceOut";

// Topic buffers populated once site and location are resolved (see onSiteResolved()).
std::array<char, MAX_TOPIC_LENGTH> movingDistanceTopic = {};
std::array<char, MAX_TOPIC_LENGTH> movingEnergyTopic = {};
std::array<char, MAX_TOPIC_LENGTH> stillDistanceTopic = {};
std::array<char, MAX_TOPIC_LENGTH> stillEnergyTopic = {};
std::array<char, MAX_TOPIC_LENGTH> targetStateTopic = {};
std::array<char, MAX_TOPIC_LENGTH> presenceOutTopic = {};

SketchConfig SKETCH_CONFIG = {
   .sketchName = SKETCH_NAME,
   .version = VERSION,
   .preferencesNamespace = PREFERENCES_NAMESPACE,
   .cpuFrequencyMhz = 80,
   .enableOTA = true,
};

TelemetryConfig TELEMETRY_CONFIG = {
   .topic = movingDistanceTopic.data(),
   .decimals = 0,
   .unit = TelemetryUnits::CENTIMETERS,
   .description = "Moving target distance",
   .publishIntervalMs = TELEMETRY_PUBLISH_INTERVAL_MS,
};

PublisherSketch sketch(SKETCH_CONFIG, TELEMETRY_CONFIG);
LD2410 sensor(RX, TX, SENSOR_OUT_PIN);
Timer telemetryTimer(TELEMETRY_PUBLISH_INTERVAL_MS);
bool showingPresenceLed = false;

///
/// <summary>
/// Updates the onboard status LED to orange while the sensor's OUT pin is HIGH
/// (LxPresenceOut == 1), restoring the normal RUNNING color when OUT goes LOW.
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
/// Builds and registers the telemetry topics once the site and location have been resolved.
/// </summary>
/// <param name="site">The resolved site/location context.</param>
///
void onSiteResolved(const InfluxContext& site)
{
   std::string suffix = std::string("/") + site.site + "/" + site.location;
   strlcpy(movingDistanceTopic.data(), (std::string(MOVING_DISTANCE_TOPIC_PREFIX) + suffix).c_str(), movingDistanceTopic.size());
   strlcpy(movingEnergyTopic.data(), (std::string(MOVING_ENERGY_TOPIC_PREFIX) + suffix).c_str(), movingEnergyTopic.size());
   strlcpy(stillDistanceTopic.data(), (std::string(STILL_DISTANCE_TOPIC_PREFIX) + suffix).c_str(), stillDistanceTopic.size());
   strlcpy(stillEnergyTopic.data(), (std::string(STILL_ENERGY_TOPIC_PREFIX) + suffix).c_str(), stillEnergyTopic.size());
   strlcpy(targetStateTopic.data(), (std::string(TARGET_STATE_TOPIC_PREFIX) + suffix).c_str(), targetStateTopic.size());
   strlcpy(presenceOutTopic.data(), (std::string(PRESENCE_OUT_TOPIC_PREFIX) + suffix).c_str(), presenceOutTopic.size());

   sketch.createTopic(movingDistanceTopic.data(), TelemetryTopicMetadata{ .unit = TelemetryUnits::CENTIMETERS, .description = "Moving target distance", .decimals = 0 });
   sketch.createTopic(movingEnergyTopic.data(), TelemetryTopicMetadata{ .unit = TelemetryUnits::PERCENT, .description = "Moving target signal energy", .decimals = 0 });
   sketch.createTopic(stillDistanceTopic.data(), TelemetryTopicMetadata{ .unit = TelemetryUnits::CENTIMETERS, .description = "Stationary target distance", .decimals = 0 });
   sketch.createTopic(stillEnergyTopic.data(), TelemetryTopicMetadata{ .unit = TelemetryUnits::PERCENT, .description = "Stationary target signal energy", .decimals = 0 });
   sketch.createTopic(targetStateTopic.data(), TelemetryTopicMetadata{ .description = "Target presence state (0 = none, 1 = moving, 2 = stationary, 3 = both)", .decimals = 0 });
   sketch.createTopic(presenceOutTopic.data(), TelemetryTopicMetadata{ .description = "Digital OUT pin presence state (0 = none, 1 = detected)", .decimals = 0 });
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
      sketch.submit(movingDistanceTopic.data(), sensor.movingDistanceCm());
      sketch.submit(movingEnergyTopic.data(), sensor.movingEnergy());
      sketch.submit(stillDistanceTopic.data(), sensor.stationaryDistanceCm());
      sketch.submit(stillEnergyTopic.data(), sensor.stationaryEnergy());
      sketch.submit(targetStateTopic.data(), static_cast<uint8_t>(sensor.targetState()));
   }

   sketch.submit(presenceOutTopic.data(), sensor.isOutPinHigh() ? 1 : 0);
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

   out << ", OUT: " << (sensor.isOutPinHigh() ? "HIGH" : "LOW");
   return out.str();
}

void setup()
{
   sketch.addSensor("LD2410C", []()
   {
      sensor.begin();
      pinMode(SENSOR_OUT_PIN, INPUT_PULLDOWN);
      return true;
   });
   sketch.onSiteResolved(onSiteResolved);
   sketch.onReadings(formatReadings, "Reports the latest LD2410C radar readings");

   sketch.begin();
   sketch.completeInitialization();
}

void loop()
{
   sensor.read();

   if (telemetryTimer.ready())
   {
      publishTelemetry();
   }

   sketch.loop();
   updatePresenceLed(sensor.isOutPinHigh());
}
