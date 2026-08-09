#ifndef DAVIS_H
#define DAVIS_H

#include <Arduino.h>

class Davis {
  public:
    Davis();
    void setupRainGauge();

    // Bucket tips since the last call, then resets — each reading covers exactly
    // one logging interval.
    int readRainGauge();

    // Tip count from the interval readRainGauge() last closed (diagnostics).
    unsigned int lastIntervalTips() const { return _lastIntervalTips; }

    // Live count for the interval still in progress, without resetting it.
    unsigned int peekTips() const { return rainCounter; }

    // This must be public so the ISR can access it
    void IRAM_ATTR handleInterrupt();

    // Removes the tip just credited, restoring the debounce timestamp that preceded it.
    // Called when the coincidence filter rules that tip to be common-mode noise.
    void IRAM_ATTR undoLastPulse();

    // Credits a tip detected by a light-sleep GPIO wake, where the ISR could not
    // run because its CPU interrupt was masked. Shares the ISR's debounce state, so
    // a tip already counted by the ISR is rejected here (and vice versa).
    void countWakePulse();

  private:
    // UPDATE THIS PIN to match your wiring
    const int rainfallpin = 26;

    // Volatile is crucial for variables changed in an interrupt
    volatile unsigned int rainCounter;
    volatile unsigned long lastDebounceTime;
    volatile unsigned long prevDebounceTime; // the one before, for undoLastPulse()

    unsigned int _lastIntervalTips;

    // 200ms debounce to prevent double-counting a single tip
    const unsigned long DEBOUNCE_TIME = 200;
};

#endif
