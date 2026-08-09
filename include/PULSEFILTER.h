#ifndef PULSEFILTER_H
#define PULSEFILTER_H

#include <Arduino.h>

// Cross-channel coincidence filter for the wind and rain inputs.
//
// A common-mode wiring fault — water bridging the two lines, or a sensor ground that
// moves under load — pulls both inputs low at the same instant, and both counters
// credit a pulse. Genuine wind pulses and bucket tips are physically uncorrelated at
// this timescale, so two credited edges within COINCIDENCE_US of each other are the
// fault talking, not the weather.
//
// Both pins share one GPIO interrupt, so their handlers run back-to-back microseconds
// apart. The second to arrive is the one that spots the coincidence: it rejects itself
// and calls back into the other channel to undo the credit that one already took.
//
// Only credited edges are registered here, so an undo always has a real pulse to remove.
namespace PulseFilter {

enum Channel : uint8_t { WIND = 0, RAIN = 1 };
static const uint8_t CHANNEL_COUNT = 2;

// Removes the credit a channel has just taken. Runs in ISR context.
typedef void (*UndoFn)();

// Registered once per sensor during setup.
void setUndoHandler(Channel ch, UndoFn fn);

// Registers a credited edge on `ch` and reports whether it should stand. On false the
// coinciding channel has already been rolled back, and the caller must roll itself back.
bool IRAM_ATTR accept(Channel ch, uint64_t nowUs);

// Coincidences discarded since the last reset — a direct measure of how bad the
// common-mode fault is, and of whether a wiring repair actually worked.
uint32_t rejects();
void resetRejects();

} // namespace PulseFilter

#endif
