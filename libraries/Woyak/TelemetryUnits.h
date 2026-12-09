#pragma once

///
/// <summary>
/// Canonical, case-sensitive UTF-8 unit symbols for telemetry topic metadata.
/// Values use the declared unit without implicit conversion.
/// Dimensionless indices, scores, and simulated values omit the unit attribute;
/// their descriptions identify the measurement instead.
/// </summary>
///
namespace TelemetryUnits
{
   inline constexpr const char* WATTS = "W";
   inline constexpr const char* KILOWATT_HOURS = "kWh";
   inline constexpr const char* AMPS = "A";
   inline constexpr const char* VOLTS = "V";
   inline constexpr const char* HERTZ = "Hz";
   inline constexpr const char* DEGREES = "°";
   inline constexpr const char* FAHRENHEIT = "°F";
   inline constexpr const char* CELSIUS = "°C";
   inline constexpr const char* MILES_PER_HOUR = "mph";
   inline constexpr const char* CENTIMETERS = "cm";
   inline constexpr const char* MILLIMETERS = "mm";
   inline constexpr const char* LUX = "lx";
   inline constexpr const char* MICROGRAMS_PER_CUBIC_METER = "µg/m³";
   inline constexpr const char* PARTS_PER_MILLION = "ppm";
   inline constexpr const char* PERCENT = "%";
   inline constexpr const char* HECTOPASCALS = "hPa";
   inline constexpr const char* DECIBEL_MILLIWATTS = "dBm";
}
