#include "EVENTLOG.h"
#include <SD.h>
#include <Preferences.h>

static const char *EVENTS_FILE     = "/events.log";
static const char *EVENTS_OLD_FILE = "/events.old";
static const char *CRUMB_FILE      = "/breadcrumb.txt";

// Rotated at 256 KB, so current + previous can never occupy more than ~512 KB.
static const size_t EVENTS_MAX_BYTES = 256UL * 1024UL;

static uint32_t s_bootNumber = 0;
static String (*s_timeFn)() = nullptr;

static String stamp() {
    String t = s_timeFn ? s_timeFn() : String("-");
    if (t.length() == 0) t = "-";
    t.replace(",", ""); // commas would break the column layout
    return t;
}

void EventLog::setTimeSource(String (*fn)()) { s_timeFn = fn; }

uint32_t EventLog::bootNumber() { return s_bootNumber; }

void EventLog::event(const char *tag, const String &message) {
    // Serial stays the live view; the card is the copy that survives a power cycle.
    Serial.printf("[EVT] %s: %s\n", tag, message.c_str());

    File f = SD.open(EVENTS_FILE, FILE_APPEND);
    if (!f) return;
    f.printf("%u,%lu,%s,%s,%s\n", s_bootNumber, millis(), stamp().c_str(), tag, message.c_str());
    f.close();
}

void EventLog::breadcrumb(const char *phase) {
    // FILE_WRITE truncates, so the file only ever holds the most recent phase.
    File f = SD.open(CRUMB_FILE, FILE_WRITE);
    if (!f) return;
    f.printf("%u,%lu,%s,%s\n", s_bootNumber, millis(), stamp().c_str(), phase);
    f.close();
}

void EventLog::begin(const char *resetReason) {
    Preferences p;
    p.begin("weather_station", false);
    s_bootNumber = p.getUInt("bootcnt", 0) + 1;
    p.putUInt("bootcnt", s_bootNumber);
    p.end();

    // Read the previous run's crumb before anything overwrites it.
    String lastPhase = "none";
    File c = SD.open(CRUMB_FILE, FILE_READ);
    if (c) {
        String line = c.readStringUntil('\n');
        line.trim();
        if (line.length()) lastPhase = line;
        c.close();
    }

    File f = SD.open(EVENTS_FILE, FILE_READ);
    if (f) {
        bool oversized = f.size() > EVENTS_MAX_BYTES;
        f.close();
        if (oversized) {
            SD.remove(EVENTS_OLD_FILE);
            SD.rename(EVENTS_FILE, EVENTS_OLD_FILE);
        }
    }

    event("BOOT", String("reset=") + resetReason + " last_crumb=[" + lastPhase + "]");
}
