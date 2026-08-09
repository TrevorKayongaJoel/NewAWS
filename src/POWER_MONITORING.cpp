#include "POWER_MONITORING.h"
#include "EVENTLOG.h"

// Power monitoring moved off the STM32 board (I2C slave 0x08) and onto sensors sitting
// on the ESP32's own bus. The seven published fields are unchanged, so nothing
// downstream — SensorData, the datalog columns, the ThingSpeak channels — had to move
// with it.
//
// What the hardware actually provides on this board:
//   ADS1115 0x48   all four inputs tied to the 3.3V rail
//   INA219  0x40   battery bus voltage + current
//   INA219  0x41   solar   bus voltage + current
//
// The 5V and DC-input rails are not wired to anything, so v2/v5 are published as 0
// rather than as a fabricated number. Wire them to spare ADS inputs later and this is
// the only file that changes.

// The ADS runs from the 3.3V rail, and its absolute-maximum input is VDD + 0.3V. The
// ±6.144V range is therefore unreachable on this board — selecting it would only throw
// away resolution. ±4.096V clears a 3.3V rail with headroom at 125µV/bit.
static const adsGain_t ADS_GAIN = GAIN_ONE;

PowerMonitoring::PowerMonitoring()
    : _battery(INA219_BATT_ADDR),
      _solar(INA219_SOLAR_ADDR),
      _adsOk(false),
      _battOk(false),
      _solarOk(false),
      _storedData{0, 0, 0, 0, 0, 0, 0} {}

void PowerMonitoring::begin(int sdaPin, int sclPin) {
    Wire.begin(sdaPin, sclPin);
    initSensors();
}

bool PowerMonitoring::initSensors() {
    _adsOk = _ads.begin(ADS1115_ADDR, &Wire);
    if (_adsOk) _ads.setGain(ADS_GAIN);

    // begin() is what writes the INA219 calibration register, and that register does not
    // survive a power cut. Calling this after each relay close is the difference between
    // real current readings and a permanent 0.00 A.
    _battOk  = _battery.begin(&Wire);
    _solarOk = _solar.begin(&Wire);

    return _adsOk && _battOk && _solarOk;
}

bool PowerMonitoring::readData() {
    // A device that missed the last init gets another chance here — the sensor rail may
    // simply not have settled yet when the relay closed.
    if (!_adsOk || !_battOk || !_solarOk) initSensors();

    VoltageData d = {0, 0, 0, 0, 0, 0, 0};

    if (_adsOk) {
        // All four inputs sit on the same 3.3V rail, so averaging them is free noise
        // reduction rather than four separate measurements. Split this out per-channel
        // if the rails are ever wired independently.
        float sum = 0.0f;
        for (uint8_t ch = 0; ch < 4; ch++) {
            sum += _ads.computeVolts(_ads.readADC_SingleEnded(ch));
        }
        d.v1 = sum / 4.0f;
    }

    if (_battOk) {
        d.v3 = _battery.getBusVoltage_V();
        d.v6 = _battery.getCurrent_mA() / 1000.0f; // amps — matches the old ACS712 scale
    }

    if (_solarOk) {
        d.v4 = _solar.getBusVoltage_V();
        d.v7 = _solar.getCurrent_mA() / 1000.0f;
    }

    _storedData = d;

    // Nothing answered: the bus is down or the rail is still dead. Report failure and
    // let the caller's retry loop and PWRMON event handle it.
    if (!_adsOk && !_battOk && !_solarOk) return false;

    // Some answered. Publishing the good readings beats discarding a healthy battery
    // measurement because the ADS is faulty, but a partial read is still a fault and
    // says nothing on its own — the zeroed fields look exactly like a flat rail.
    if (!_adsOk || !_battOk || !_solarOk) {
        String missing;
        if (!_adsOk)   missing += "ADS1115 ";
        if (!_battOk)  missing += "INA219-batt ";
        if (!_solarOk) missing += "INA219-solar ";
        missing.trim();
        EventLog::event("PWRMON", "no response from " + missing + "— those fields logged as 0");
    }

    return true;
}

VoltageData PowerMonitoring::getData() {
    return _storedData;
}
