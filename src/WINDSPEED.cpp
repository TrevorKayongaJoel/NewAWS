#include "WINDSPEED.h"
#include "esp_timer.h"
#include "PULSEFILTER.h"

// Pointer for the global ISR
WindSpeedSensor* speedSensorInstance = nullptr;

// Global ISR wrapper
void IRAM_ATTR speedGlobalISR() {
  if (speedSensorInstance) {
    speedSensorInstance->handleInterrupt();
  }
}

// Rollback hook handed to the coincidence filter, so the rain channel can revoke a
// wind pulse that turned out to be the same electrical event.
static void IRAM_ATTR speedUndoHook() {
  if (speedSensorInstance) {
    speedSensorInstance->undoLastPulse();
  }
}

WindSpeedSensor::WindSpeedSensor() {
  _pin = PIN_WIND_SPEED;
  _pulseCount = 0;
  _lastPulseTime = 0;
  _prevPulseTime = 0;
  _windowStartUs = 0;
  _lastWindowPulses = 0;
  speedSensorInstance = this;
}

void WindSpeedSensor::setupSensor() {
  pinMode(_pin, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(_pin), speedGlobalISR, FALLING);
  PulseFilter::setUndoHandler(PulseFilter::WIND, speedUndoHook);
  _windowStartUs = esp_timer_get_time();
}

// ---------------------------------------------------------
// Counts rotations. Speed is derived from pulses-per-second
// over the whole logging window, not from a single interval,
// so the value survives the board being asleep between pulses.
// ---------------------------------------------------------
void IRAM_ATTR WindSpeedSensor::handleInterrupt() {
  // A reed switch stays shut for milliseconds. Anything already gone by the time the
  // handler runs, a few microseconds after the edge, was an electrical glitch.
  if (digitalRead(_pin) != LOW) return;

  unsigned long currentTime = millis();

  // Debounce: only accept pulse if enough time passed since last one.
  // 25ms limit prevents the "32km/h" bounce noise.
  if ((currentTime - _lastPulseTime) > DEBOUNCE_MS) {
    _prevPulseTime = _lastPulseTime;
    _pulseCount++;
    _lastPulseTime = currentTime;

    // If the rain line broke at the same instant, this was one common-mode event on
    // both wires rather than two unrelated sensors firing together.
    if (!PulseFilter::accept(PulseFilter::WIND, esp_timer_get_time())) {
      undoLastPulse();
    }
  }
}

void IRAM_ATTR WindSpeedSensor::undoLastPulse() {
  if (_pulseCount > 0) _pulseCount--;
  _lastPulseTime = _prevPulseTime;
}

void WindSpeedSensor::countWakePulse() {
  // Same debounce window as the ISR, against the same timestamp — whichever path
  // sees the pulse first credits it, the other is rejected as a bounce.
  unsigned long currentTime = millis();
  if ((currentTime - _lastPulseTime) > DEBOUNCE_MS) {
    _prevPulseTime = _lastPulseTime; // keep undoLastPulse() exact on every crediting path
    _pulseCount++;
    _lastPulseTime = currentTime;
  }
}

float WindSpeedSensor::readWindSpeedKPH() {
  uint64_t nowUs = esp_timer_get_time();

  noInterrupts();
  uint32_t pulses = _pulseCount;
  _pulseCount = 0;
  interrupts();

  float elapsedSec = (float)(nowUs - _windowStartUs) / 1000000.0f;
  _windowStartUs = nowUs;
  _lastWindowPulses = pulses;

  if (elapsedSec <= 0.0f) return 0.0;

  // Frequency (Hz) = pulses / elapsed seconds; speed = Hz * calibration factor
  return ((float)pulses / elapsedSec) * KPH_PER_HZ;
}
