#pragma once

#include "I2CTempSensor.h"
#include <Adafruit_BME280.h>
#include "Units.h"

//-------------------------------------------------------------------------------------------------
class BME280TempSensor : public I2CTempSensor
{
private:
   Adafruit_BME280 _bme;

public:
   BME280TempSensor(uint8_t address) : I2CTempSensor("BME280", address)
   {
   }
   virtual bool begin() { return _bme.begin(getAddress()); }
   virtual float readTemperatureF() { return Units::C2F(_bme.readTemperature()); }
   virtual float readTemperatureC() { return _bme.readTemperature(); }
   virtual float readHumidity() { return _bme.readHumidity(); }
   virtual bool supportsHumidity() { return true; }

   static BME280TempSensor* tryCreate(uint8_t address)
   {
      Adafruit_BME280 bme;
      if (bme.begin(address))
      {
         return new BME280TempSensor(address);
      }

      return nullptr;
   }
};

