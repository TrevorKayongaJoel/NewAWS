#include "DAVIS.h"
#include "esp_timer.h"
#include "PULSEFILTER.h"

// =========================================================
// GLOBAL HELPERS FOR INTERRUPTS
// =========================================================

// 1. Global pointer to the class instance
Davis* davisInstance = nullptr;

// 2. Global Interrupt Service Routine (ISR) wrapper
void IRAM_ATTR rainISR() {
  if (davisInstance) {
    davisInstance->handleInterrupt();
  }
}

// 3. Rollback hook handed to the coincidence filter, so the wind channel can revoke a
//    tip that turned out to be the same electrical event.
static void IRAM_ATTR rainUndoHook() {
  if (davisInstance) {
    davisInstance->undoLastPulse();
  }
}

// =========================================================
// CLASS IMPLEMENTATION
// =========================================================

Davis::Davis(){
  rainCounter = 0;
  lastDebounceTime = 0;
  prevDebounceTime = 0;
  _lastIntervalTips = 0;
  // Point the global pointer to this object so the ISR can find it
  davisInstance = this;
}

void Davis::setupRainGauge(){
  // Use INPUT_PULLUP if your sensor connects to Ground when tipped.
  // Note: Some ESP32 pins (like 34, 35, 36, 39) are INPUT ONLY and do not have internal pullups.
  // If using pin 34, make sure you have a physical 10k resistor from Pin 34 to 3.3V.
  // If using a standard GPIO (like 25, 26, 27), INPUT_PULLUP works fine.
  pinMode(rainfallpin, INPUT_PULLUP);

  // Attach the Interrupt
  // FALLING = triggers when switch connects to Ground
  attachInterrupt(digitalPinToInterrupt(rainfallpin), rainISR, FALLING);
  PulseFilter::setUndoHandler(PulseFilter::RAIN, rainUndoHook);
}

// This runs automatically when the bucket tips
void IRAM_ATTR Davis::handleInterrupt() {
  // A tipping bucket holds the contact shut for milliseconds. Anything already gone by
  // the time the handler runs, a few microseconds later, was an electrical glitch.
  if (digitalRead(rainfallpin) != LOW) return;

  unsigned long currentTime = millis();

  // Debounce logic
  if ((currentTime - lastDebounceTime) > DEBOUNCE_TIME) {
    prevDebounceTime = lastDebounceTime;
    rainCounter++;
    lastDebounceTime = currentTime;

    // If the wind line broke at the same instant, this was one common-mode event on
    // both wires rather than two unrelated sensors firing together.
    if (!PulseFilter::accept(PulseFilter::RAIN, esp_timer_get_time())) {
      undoLastPulse();
    }
  }
}

void IRAM_ATTR Davis::undoLastPulse() {
  if (rainCounter > 0) rainCounter--;
  lastDebounceTime = prevDebounceTime;
}

void Davis::countWakePulse() {
  // Same debounce window as the ISR, against the same timestamp — whichever path
  // sees the tip first credits it, the other is rejected as a bounce.
  unsigned long currentTime = millis();
  if ((currentTime - lastDebounceTime) > DEBOUNCE_TIME) {
    prevDebounceTime = lastDebounceTime; // keep undoLastPulse() exact on every crediting path
    rainCounter++;
    lastDebounceTime = currentTime;
  }
}

int Davis::readRainGauge(){
  noInterrupts();
  unsigned int tips = rainCounter;
  rainCounter = 0;
  interrupts();

  _lastIntervalTips = tips;
  return (int)tips;
}
