#ifndef EVENTLOG_H
#define EVENTLOG_H

#include <Arduino.h>

// Persistent diagnostics on the SD card, in two files:
//   /events.log     append-only history — boot records, faults, per-cycle counters
//   /breadcrumb.txt one line, overwritten before each blocking phase is entered
//
// The breadcrumb is the part that survives a freeze. A hung board cannot write
// anything after the fact, so the phase name has to reach the card *before* the
// phase runs; after a hang and a manual power cycle, begin() folds the stale
// breadcrumb into the new boot record. A clean run always leaves "SLEEP" there,
// so any other value names the phase that never returned.
//
// Every function is a no-op if the SD card is absent or unwritable.
namespace EventLog {

// Mounts nothing — SD.begin() must already have succeeded. Bumps the boot counter,
// rotates /events.log if it has grown too large, then writes the boot record.
void begin(const char *resetReason);

// Appends "boot,millis,time,TAG,message" to /events.log and mirrors it to Serial.
void event(const char *tag, const String &message);

// Overwrites /breadcrumb.txt with the phase about to be entered.
void breadcrumb(const char *phase);

// Supplies the wall-clock column. Until this is set, lines carry "-".
void setTimeSource(String (*fn)());

// Power-ups since the counter was first written (1 on the first boot after flashing).
uint32_t bootNumber();

} // namespace EventLog

#endif
