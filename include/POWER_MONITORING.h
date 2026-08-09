#ifndef POWER_MONITORING_H
#define POWER_MONITORING_H

#include <Arduino.h>
#include <Wire.h>
#include <Adafruit_ADS1X15.h>
#include <Adafruit_INA219.h>

// I2C addresses on the shared bus (SDA 21 / SCL 22).
#define ADS1115_ADDR     0x48
#define INA219_BATT_ADDR 0x40
#define INA219_SOLAR_ADDR 0x41

// Field layout is unchanged from the STM32 power board this class replaces, so
// SensorData, the /datalog.txt columns and the ThingSpeak channel mapping all stay
// as they were. v6/v7 are amps, not milliamps — the old ACS712 path reported amps
// and Channel 3 is calibrated to that.
struct VoltageData {
    float v1; // 3.3V Rail
    float v2; // 5V Rail    — not wired on this board, always 0
    float v3; // Battery
    float v4; // Solar
    float v5; // DC In      — not wired on this board, always 0
    float v6; // Battery current, amps
    float v7; // Solar current, amps
};

class PowerMonitoring {
  private:
    Adafruit_ADS1115 _ads;
    Adafruit_INA219  _battery;
    Adafruit_INA219  _solar;

    bool _adsOk;
    bool _battOk;
    bool _solarOk;

    VoltageData _storedData;

  public:
    PowerMonitoring();

    // Brings up the I2C bus, then the sensors.
    void begin(int sdaPin = 21, int sclPin = 22);

    // Initialises (or re-initialises) the three devices. Must be called again after
    // every relay power-up: the INA219's calibration register is volatile and is only
    // written inside begin(), so a rail that has been cut reports 0 mA forever unless
    // this runs. Returns true only if all three answered.
    bool initSensors();

    // Reads the devices that came up. False if none of them answered, which is what
    // the caller's retry loop and the PWRMON event key off.
    bool readData();

    // Returns the latest readings.
    VoltageData getData();
};

#endif
