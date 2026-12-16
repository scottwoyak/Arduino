#pragma once

#include "Humidity.h"
#include "I2CTempSensor.h"
#include "ITempSensor.h"
#include "TempSensorCallibration.h"
#include "Timer.h"
#include "Util.h"

// sensor types
#include "BME280TempSensor.h"
#if !defined(CONFIG_IDF_TARGET_ESP32P4) && !defined(ARDUINO_WAVESHARE_ESP32P4_TOUCH_LCD_43)
#include "DS18B20TempSensor.h"
#endif
#include "HDC302xTempSensor.h"
#include "MCP9808TempSensor.h"
#include "MS5837TempSensor.h"
#include "SHT3xTempSensor.h"
#include "SHT4xTempSensor.h"

#if defined(ARDUINO_ARCH_ESP32)
#include "ESP32TempSensor.h"
#endif

#include <array>
#include <string>

///
/// <summary>
/// A temperature/humidity reading along with humidity values derived from it.
/// </summary>
///
struct Readings
{
   float tempF;
   float humidity;
   float dewPointF;
   float absoluteHumidity;
   float heatIndexF;
};

///
/// <summary>
/// Null-object temperature sensor used when no physical sensor is detected.
/// </summary>
///
class NullSensor : public ITempSensor
{
public:
   bool exists() override { return false; }
   const char* type() const override { return "None"; }
   const char* id() override { return "??"; }
   uint8_t address() override { return 0; }
   bool begin() override { return true; }
   float readTemperatureF() override { return NAN; }
   float readTemperatureC() override { return NAN; }
   float readHumidity() override { return NAN; }
   bool supportsHumidity() override { return false; }
   void readBoth(float& tempF, float& hum) override
   {
      tempF = NAN;
      hum = NAN;
   }
};

///
/// <summary>
/// Detects and wraps a concrete temperature sensor implementation.
/// Applies optional calibration offsets to returned readings.
/// </summary>
///
class TempSensor : public ITempSensor
{
private:
   // the actual sensor this class manages. Defaults to a NullSensor so
   // callers never need to guard against a null pointer.
   ITempSensor* _sensor = new NullSensor();
   bool _beginCalled = false;

   ///
   /// <summary>
   /// Detects and creates the most appropriate sensor for the current hardware.
   /// </summary>
   /// <param name="print">True to print detection details to Serial.</param>
   /// <param name="allowEsp32Fallback">True to fall back to the internal ESP32 CPU temperature sensor when no external sensor is detected.</param>
   /// <param name="excludeAddress">Optional 7-bit I2C address to skip (e.g. already claimed by another TempSensor on the same bus), or 0 to scan all addresses.</param>
   /// <returns>A concrete sensor instance, or a NullSensor when none is detected.</returns>
   ///
   ITempSensor* _create(bool print, bool allowEsp32Fallback, uint8_t excludeAddress = 0)
   {
      if (print) Serial.println("Detecting Temperature Sensor...");

      ITempSensor* sensor = nullptr;

      if (sensor == nullptr)
      {
         // Scan 0x77 (primary/default) first, then 0x76 (alternate), verifying the BME280
         // chip ID so an MS5837 at 0x76 can still be detected below.
         constexpr std::array<uint8_t, 2> BME280_ADDRESSES = { BME280_ADDRESS, BME280_ADDRESS_ALTERNATE };
         for (uint8_t address : BME280_ADDRESSES)
         {
            if (address != excludeAddress && I2C::exists(address))
            {
               sensor = BME280TempSensor::tryCreate(address);
               if (sensor != nullptr)
               {
                  break;
               }
            }
         }
      }

      if (sensor == nullptr)
      {
         // Multiple sensors use 0x44-0x47: HDC302x (0x44-0x47), SHT4x (0x44), SHT3x (0x44-0x45).
         int8_t address = I2CTempSensor::detect(0x44, 4, excludeAddress);
         if (address != 0)
         {
            if (print) Serial.println(String("  Something found at 0x") + String(address, HEX));

            if (print) Serial.print("  Checking HDC302x... ");
            sensor = HDC302xTempSensor::tryCreate(address);

            if (sensor != nullptr)
            {
               if (print) Serial.println("Success");
            }
            else
            {
               if (print) Serial.println("Nope");
               if (address == SHT4x_DEFAULT_ADDR)
               {
                  if (print) Serial.print("  Checking SHT4x... ");
                  sensor = SHT4xTempSensor::tryCreate();

                  if (sensor != nullptr)
                  {
                     if (print) Serial.println("Success");
                  }
                  else
                  {
                     if (print) Serial.println("Nope");
                  }
               }
            }

            if (sensor == nullptr && (address == 0x44 || address == 0x45))
            {
               if (print) Serial.println("  Defaulting to SHT3x");
               sensor = new SHT3xTempSensor(address);
            }
         }
      }

      if (sensor == nullptr)
      {
         int8_t address = I2CTempSensor::detect(MCP9808_I2CADDR_DEFAULT, 8, excludeAddress);
         if (address != 0)
         {
            sensor = new MCP9808TempSensor(3, address);
         }
      }

      if (sensor == nullptr)
      {
         int8_t address = I2CTempSensor::detect(MS5837TempSensor::DEFAULT_I2C_ADDRESS, 1, excludeAddress);
         if (address != 0)
         {
            sensor = new MS5837TempSensor();
         }
      }

#if defined(ARDUINO_ARCH_ESP32)
      if (sensor == nullptr && allowEsp32Fallback)
      {
         if (print) Serial.println("  Defaulting to internal ESP32 CPU temperature sensor");
         sensor = new ESP32TempSensor();
      }
#endif

      if (print)
      {
         if (sensor != nullptr)
         {
            Serial.println(String("  Found: ") + sensor->type() + " at 0x" + String(sensor->address(), HEX));
         }
         else
         {
            Serial.println("No sensor detected.");
            Serial.println("Scanning I2C addresses...");
            bool found = false;
            for (int8_t address = 1; address < 127; address++)
            {
               if (I2C::exists(address))
               {
                  found = true;
                  Serial.print("  0x");
                  Serial.print(address, HEX);
                  Serial.println(": Found Device");
               }
            }
            if (!found)
            {
               Serial.println("No devices detected");
            }
         }
      }

      if (sensor == nullptr)
      {
         sensor = new NullSensor();
      }

      return sensor;
   }

   float _tempCorrectionA = 0;
   float _tempCorrectionB = 0;
   float _tempCorrectionC = 0;
   bool _hasTempCorrection = false;

   ///
   /// <summary>
   /// Evaluates the configured temperature correction polynomial (a + b*T + c*T^2) against
   /// a raw Fahrenheit reading.
   /// </summary>
   /// <param name="rawTempF">Uncorrected temperature reading in Fahrenheit.</param>
   /// <returns>Correction offset, in Fahrenheit, to add to the raw reading.</returns>
   ///
   float _computeTempCorrectionF(float rawTempF) const
   {
      return _tempCorrectionA + _tempCorrectionB * rawTempF + _tempCorrectionC * rawTempF * rawTempF;
   }

   ///
   /// <summary>
   /// Verifies that the just-initialized _sensor actually produces a usable reading,
   /// catching sensors that detect/begin() successfully but then fail every subsequent
   /// read (e.g. a flaky I2C connection) rather than silently reporting NaN forever.
   /// </summary>
   /// <param name="print">True to print verification failure details to Serial.</param>
   /// <returns>True if temperature (and humidity, when supported) read back as finite values.</returns>
   ///
   bool _verifyReadable(bool print)
   {
      float tempF = _sensor->readTemperatureF();
      bool tempOk = isfinite(tempF);

      bool humOk = true;
      float hum = NAN;
      if (_sensor->supportsHumidity())
      {
         hum = _sensor->readHumidity();
         humOk = isfinite(hum);
      }

      if (!tempOk || !humOk)
      {
         if (print)
         {
            Serial.print("  Sensor detected but failed verification read (tempF=");
            Serial.print(tempF);
            if (_sensor->supportsHumidity())
            {
               Serial.print(", humidity=");
               Serial.print(hum);
            }
            Serial.println(")");
         }
         return false;
      }

      return true;
   }

   ///
   /// <summary>
   /// Calls _sensor->begin(), verifies it can actually be read (see _verifyReadable()),
   /// and applies any matching temperature correction. Shared by every begin() overload
   /// once _sensor has been assigned.
   /// </summary>
   /// <param name="print">True to print verification/correction details to Serial.</param>
   /// <returns>True when initialization succeeds and the sensor can be read; otherwise false.</returns>
   ///
   bool _completeBegin(bool print)
   {
      bool status = _sensor->begin();

      if (status)
      {
         status = _verifyReadable(print);
      }

      if (status)
      {
         std::string id = _sensor->id();
         for (int i = 0; i < NUM_CORRECTIONS; i++)
         {
            if (id == CORRECTIONS[i].id)
            {
               _tempCorrectionA = CORRECTIONS[i].tempA;
               _tempCorrectionB = CORRECTIONS[i].tempB;
               _tempCorrectionC = CORRECTIONS[i].tempC;
               _hasTempCorrection = true;
               break;
            }
         }
      }

      return status;
   }

public:

   ~TempSensor()
   {
      delete _sensor;
   }

   ///
   /// <summary>
   /// Detects and initializes a temperature sensor with Serial diagnostics enabled. Does
   /// not fall back to the internal ESP32 CPU temperature sensor; use
   /// begin(bool, bool) to allow that fallback.
   /// </summary>
   /// <returns>True when initialization succeeds; otherwise false.</returns>
   ///
   bool begin() override { return begin(true, false); }

   ///
   /// <summary>
   /// Detects and initializes a temperature sensor. Does not fall back to the internal
   /// ESP32 CPU temperature sensor; use begin(bool, bool) to allow that fallback.
   /// </summary>
   /// <param name="print">True to print detection details to Serial.</param>
   /// <returns>True when initialization succeeds; otherwise false.</returns>
   ///
   bool begin(bool print) { return begin(print, false); }

   ///
   /// <summary>
   /// Detects and initializes a temperature sensor.
   /// </summary>
   /// <param name="print">True to print detection details to Serial.</param>
   /// <param name="allowEsp32Fallback">True to fall back to the internal ESP32 CPU temperature sensor when no external sensor is detected; defaults to false.</param>
   /// <param name="excludeAddress">Optional 7-bit I2C address to skip (e.g. already claimed by another TempSensor on the same bus); defaults to 0 (no exclusion).</param>
   /// <returns>True when initialization succeeds; otherwise false.</returns>
   ///
   bool begin(bool print, bool allowEsp32Fallback, uint8_t excludeAddress = 0)
   {
      ASSERT(!_beginCalled);

      _beginCalled = true;
      delete _sensor;
      _sensor = _create(print, allowEsp32Fallback, excludeAddress);

      return _completeBegin(print);
   }

#if !defined(CONFIG_IDF_TARGET_ESP32P4) && !defined(ARDUINO_WAVESHARE_ESP32P4_TOUCH_LCD_43)
   ///
   /// <summary>
   /// Initializes a DS18B20 temperature sensor on the specified one-wire pin.
   /// </summary>
   /// <param name="oneWirePin">GPIO pin connected to the DS18B20 data line.</param>
   /// <param name="print">True to print setup details to Serial.</param>
   /// <returns>True when initialization succeeds; otherwise false.</returns>
   ///
   bool begin(uint8_t oneWirePin, bool print)
   {
      ASSERT(!_beginCalled);

      _beginCalled = true;
      if (print) Serial.println("Creating DS18B20 sensor");
      delete _sensor;
      _sensor = new DS18B20TempSensor(oneWirePin);
      return _completeBegin(print);
   }
#endif

   ///
   /// <summary>
   /// Uses and initializes a caller-provided sensor implementation.
   /// </summary>
   /// <param name="sensor">Pre-created sensor instance to use.</param>
   /// <param name="print">True to print setup details to Serial.</param>
   /// <returns>True when initialization succeeds; otherwise false.</returns>
   ///
   bool begin(ITempSensor* sensor, bool print)
   {
      ASSERT(!_beginCalled);

      _beginCalled = true;
      if (print) Serial.println("Using provided sensor");
      delete _sensor;
      _sensor = sensor;
      return _completeBegin(print);
   }

   ///
   /// <summary>
   /// Indicates whether the active sensor is available.
   /// </summary>
   /// <returns>True when a backing sensor exists and reports available; otherwise false.</returns>
   ///
   bool exists() override
   {
      return _sensor->exists();
   }

   ///
   /// <summary>
   /// Gets the detected sensor type name.
   /// </summary>
   /// <returns>Sensor type string, or "None" when no sensor is initialized.</returns>
   ///
   const char* type() const override
   {
      return _sensor->type();
   }

   ///
   /// <summary>
   /// Gets the active sensor I2C address when applicable.
   /// </summary>
   /// <returns>The sensor address, or 0 when no sensor is initialized.</returns>
   ///
   uint8_t address() override
   {
      return _sensor->address();
   }

   ///
   /// <summary>
   /// Gets the constant term of the configured temperature correction polynomial. For
   /// sensors calibrated with only a flat offset (linear/quadratic terms both 0), this is
   /// the entire correction applied to every reading.
   /// </summary>
   /// <returns>Constant term of the temperature correction polynomial.</returns>
   ///
   float tempCorrectionF() const
   {
      return _tempCorrectionA;
   }

   ///
   /// <summary>
   /// Indicates whether a temperature correction was found for the detected sensor's ID.
   /// </summary>
   /// <returns>True when a correction is configured; otherwise false.</returns>
   ///
   bool hasTempCorrection() const
   {
      return _hasTempCorrection;
   }

   ///
   /// <summary>
   /// Gets the configured temperature correction polynomial coefficients (a + b*T + c*T^2),
   /// evaluated against the raw Fahrenheit reading.
   /// </summary>
   /// <param name="a">Receives the constant term.</param>
   /// <param name="b">Receives the linear term coefficient.</param>
   /// <param name="c">Receives the quadratic term coefficient.</param>
   ///
   void getTempCorrection(float& a, float& b, float& c) const
   {
      a = _tempCorrectionA;
      b = _tempCorrectionB;
      c = _tempCorrectionC;
   }

   ///
   /// <summary>
   /// Sets a flat temperature correction offset (a degree-0 polynomial), clearing any
   /// previously configured linear/quadratic terms.
   /// </summary>
   /// <param name="correction">Correction value to add to Fahrenheit readings.</param>
   ///
   void setTempCorrectionF(float correction)
   {
      _tempCorrectionA = correction;
      _tempCorrectionB = 0;
      _tempCorrectionC = 0;
      _hasTempCorrection = true;
   }

   ///
   /// <summary>
   /// Sets the full temperature correction polynomial (a + b*T + c*T^2), evaluated against
   /// the raw Fahrenheit reading.
   /// </summary>
   /// <param name="a">Constant term.</param>
   /// <param name="b">Linear term coefficient.</param>
   /// <param name="c">Quadratic term coefficient.</param>
   ///
   void setTempCorrection(float a, float b, float c)
   {
      _tempCorrectionA = a;
      _tempCorrectionB = b;
      _tempCorrectionC = c;
      _hasTempCorrection = true;
   }

   ///
   /// <summary>
   /// Gets the unique identifier for the active sensor when available.
   /// </summary>
   /// <returns>Sensor ID string, or "??" when no sensor is initialized.</returns>
   ///
   const char* id() override
   {
      return _sensor->id();
   }

   ///
   /// <summary>
   /// Reads temperature in Fahrenheit from the active sensor.
   /// </summary>
   /// <returns>Temperature in Fahrenheit with correction applied, or NaN when unavailable.</returns>
   ///
   float readTemperatureF() override
   {
      float rawTempF = _sensor->readTemperatureF();
      return rawTempF + _computeTempCorrectionF(rawTempF);
   }

   ///
   /// <summary>
   /// Reads temperature in Celsius from the active sensor.
   /// </summary>
   /// <returns>Temperature in Celsius with correction applied, or NaN when unavailable.</returns>
   ///
   float readTemperatureC() override
   {
      float rawTempC = _sensor->readTemperatureC();
      float correctionF = _computeTempCorrectionF(Units::C2F(rawTempC));
      return rawTempC + Units::F2C(correctionF);
   }

   ///
   /// <summary>
   /// Reads relative humidity from the active sensor.
   /// </summary>
   /// <returns>Humidity with correction applied, or NaN when unavailable.</returns>
   ///
   float readHumidity() override
   {
      return _sensor->readHumidity();
   }

   ///
   /// <summary>
   /// Indicates whether the active sensor can measure humidity.
   /// </summary>
   /// <returns>True when humidity is supported; otherwise false.</returns>
   ///
   bool supportsHumidity() override
   {
      return _sensor->supportsHumidity();
   }

   ///
   /// <summary>
   /// Reads both temperature (F) and humidity from the active sensor.
   /// </summary>
   /// <param name="tempF">Receives the Fahrenheit temperature reading.</param>
   /// <param name="hum">Receives the humidity reading.</param>
   ///
   void readBoth(float& tempF, float& hum) override
   {
      _sensor->readBoth(tempF, hum);
      tempF += _computeTempCorrectionF(tempF);
   }

   ///
   /// <summary>
   /// Reads temperature and humidity, then computes dew point, absolute humidity, and
   /// heat index from that single reading.
   /// </summary>
   /// <returns>The raw reading along with its derived humidity values.</returns>
   ///
   Readings readAll()
   {
      Readings readings;
      readBoth(readings.tempF, readings.humidity);
      readings.dewPointF = Humidity::dewPointF(readings.tempF, readings.humidity);
      readings.absoluteHumidity = Humidity::absoluteHumidity(Units::F2C(readings.tempF), readings.humidity);
      readings.heatIndexF = Humidity::heatIndexF(readings.tempF, readings.humidity);
      return readings;
   }
};
