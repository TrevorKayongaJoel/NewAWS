#ifndef WIND_SPEED_H
#define WIND_SPEED_H

#include <Arduino.h>
#define PIN_WIND_SPEED   27

class WindSpeedSensor {
  public:
    WindSpeedSensor();
    void setupSensor();

    // Mean wind speed over the elapsed window, then resets the counter/window.
    float readWindSpeedKPH();

    // Raw pulse count from the window readWindSpeedKPH() last closed (diagnostics).
    uint32_t lastWindowPulses() const { return _lastWindowPulses; }

    // Live count for the window still in progress, without resetting it.
    uint32_t peekPulses() const { return _pulseCount; }

    // Interrupt function must be public
    void IRAM_ATTR handleInterrupt();

    // Removes the pulse just credited, restoring the debounce timestamp that preceded
    // it. Called when the coincidence filter rules that pulse to be common-mode noise.
    void IRAM_ATTR undoLastPulse();

    // Credits a pulse detected by a light-sleep GPIO wake, where the ISR could not
    // run because its CPU interrupt was masked. Shares the ISR's debounce state, so
    // a pulse already counted by the ISR is rejected here (and vice versa).
    void countWakePulse();

  private:
    int _pin;

    // Volatile variables are modified inside the Interrupt (ISR)
    volatile uint32_t _pulseCount;              // Pulses accumulated this window
    volatile unsigned long _lastPulseTime;      // Time of the previous valid pulse
    volatile unsigned long _prevPulseTime;      // The one before that, for undoLastPulse()

    uint64_t _windowStartUs;                    // Window start (esp_timer, survives light sleep)
    uint32_t _lastWindowPulses;                 // Count from the most recently closed window

    // Constants
    const float KPH_PER_HZ = 4.02336;           // Calibration (2.5mph * 1.609)
    const unsigned long DEBOUNCE_MS = 25;       // Ignore pulses faster than 25ms (max ~100mph)
};

#endif
