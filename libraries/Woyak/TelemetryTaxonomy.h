#pragma once

#include <cstring>
#include <string>

#include "Util.h"

///
/// <summary>
/// Canonical PascalCase functional domain names for telemetry topic metadata ("group").
/// </summary>
///
namespace TelemetryGroups
{
   inline constexpr const char* POWER = "Power";
   inline constexpr const char* CLIMATE = "Climate";
   inline constexpr const char* AIR_QUALITY = "AirQuality";
   inline constexpr const char* HVAC = "HVAC";
   inline constexpr const char* ENVIRONMENT = "Environment";
   inline constexpr const char* PRESENCE = "Presence";
   inline constexpr const char* GATE = "Gate";
   inline constexpr const char* WEATHER = "Weather";
   inline constexpr const char* WATER = "Water";
   inline constexpr const char* SYSTEM = "System";
}

///
/// <summary>
/// Canonical PascalCase measured phenomenon names for telemetry topic metadata ("quantity").
/// </summary>
///
namespace TelemetryQuantities
{
   // Power
   inline constexpr const char* POWER = "Power";
   inline constexpr const char* DAILY_ENERGY = "DailyEnergy";
   inline constexpr const char* YESTERDAY_ENERGY = "YesterdayEnergy";
   inline constexpr const char* ENERGY = "Energy";
   inline constexpr const char* VOLTAGE = "Voltage";
   inline constexpr const char* CURRENT = "Current";
   inline constexpr const char* FREQUENCY = "Frequency";
   inline constexpr const char* POWER_FACTOR = "PowerFactor";

   // Climate / HVAC
   inline constexpr const char* TEMPERATURE = "Temperature";
   inline constexpr const char* HUMIDITY = "Humidity";
   inline constexpr const char* PRESSURE = "Pressure";
   inline constexpr const char* DEW_POINT = "DewPoint";
   inline constexpr const char* FLOW_RATE = "FlowRate";

   // AirQuality
   inline constexpr const char* CO2 = "CO2";
   inline constexpr const char* VOC = "VOC";
   inline constexpr const char* NOX = "NOx";
   inline constexpr const char* PM1 = "PM1";
   inline constexpr const char* PM25 = "PM2.5";
   inline constexpr const char* PM4 = "PM4";
   inline constexpr const char* PM10 = "PM10";
   inline constexpr const char* AQI = "AQI";
   inline constexpr const char* IAQ = "IAQ";
   inline constexpr const char* FORMALDEHYDE = "Formaldehyde";
   inline constexpr const char* RADON = "Radon";

   // Environment
   inline constexpr const char* ILLUMINANCE = "Illuminance";
   inline constexpr const char* DISTANCE = "Distance";

   // Presence
   inline constexpr const char* MOVING_DISTANCE = "MovingDistance";
   inline constexpr const char* MOVING_ENERGY = "MovingEnergy";
   inline constexpr const char* STILL_DISTANCE = "StillDistance";
   inline constexpr const char* STILL_ENERGY = "StillEnergy";
   inline constexpr const char* TARGET_STATE = "TargetState";
   inline constexpr const char* PRESENCE_OUT = "PresenceOut";

   // Gate
   inline constexpr const char* ANGLE = "Angle";

   // Weather
   inline constexpr const char* WIND_SPEED = "WindSpeed";
   inline constexpr const char* WIND_GUST = "WindGust";
   inline constexpr const char* WIND_DIRECTION = "WindDirection";
   inline constexpr const char* RAIN = "Rain";
   inline constexpr const char* SOLAR_RADIATION = "SolarRadiation";
   inline constexpr const char* UV_INDEX = "UVIndex";
   inline constexpr const char* CLOUD_COVER = "CloudCover";

   // Water
   inline constexpr const char* WATER_LEVEL = "WaterLevel";
   inline constexpr const char* TANK_LEVEL = "TankLevel";
   inline constexpr const char* SOIL_MOISTURE = "SoilMoisture";
   inline constexpr const char* MOISTURE = "Moisture";

   // System
   inline constexpr const char* RSSI = "RSSI";
   inline constexpr const char* UPTIME = "Uptime";
   inline constexpr const char* FREE_HEAP = "FreeHeap";
   inline constexpr const char* BATTERY = "Battery";
   inline constexpr const char* BATTERY_VOLTAGE = "BatteryVoltage";
   inline constexpr const char* TEST = "Test";
}

///
/// <summary>
/// Builds a canonical telemetry topic string from structured taxonomy dimensions:
/// "Site/Group/Location/Quantity" when item is omitted, or
/// "Site/Group/Location/Item/Quantity" when item is provided. Empty optional segments
/// (site, location, or item) are omitted.
/// </summary>
/// <param name="site">Physical site name (e.g. "Bragg", "Lake").</param>
/// <param name="group">Functional group (e.g. TelemetryGroups::AIR_QUALITY).</param>
/// <param name="location">Optional location within the site; must not contain '/'.</param>
/// <param name="quantity">Measured quantity name (e.g. TelemetryQuantities::PM25).</param>
/// <param name="item">Optional circuit, probe, or sub-component name; must not contain '/'.</param>
/// <returns>Canonical slash-delimited telemetry topic name.</returns>
///
inline std::string buildTelemetryTopic(
   const char* site,
   const char* group,
   const char* location,
   const char* quantity,
   const char* item = nullptr)
{
   ASSERT(group != nullptr && group[0] != '\0');
   ASSERT(quantity != nullptr && quantity[0] != '\0');
   ASSERT(location == nullptr || strchr(location, '/') == nullptr);
   ASSERT(item == nullptr || strchr(item, '/') == nullptr);

   std::string topic;
   auto appendSegment = [&topic](const char* segment)
   {
      if (segment != nullptr && segment[0] != '\0')
      {
         if (!topic.empty())
         {
            topic += "/";
         }
         topic += segment;
      }
   };

   appendSegment(site);
   appendSegment(group);
   appendSegment(location);
   appendSegment(item);
   appendSegment(quantity);
   return topic;
}
