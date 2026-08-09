#include "RTC.h"
#include <Wire.h>
#include <WiFi.h>
#include <time.h>

char daysOfTheWeek[7][12] = {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"};

Rtc::Rtc() : date_time_(""), rtcFound(false) {}

void Rtc::setupRTC() {
    if (!rtc.begin()) {
        Serial.println("Couldn't find RTC");
        rtcFound = false;
        return;
    }
    rtcFound = true;

    if (rtc.lostPower()) {
        // Deliberately NOT __DATE__/__TIME__. Compile time looks like a real reading —
        // it sails through DataLogger's "year is not 2000" validity test — so every row
        // would upload with a created_at of whenever the firmware happened to be built,
        // quietly filling the archive with timestamps that are wrong but plausible.
        //
        // 2000-01-01 is the sentinel the rest of this firmware already treats as "clock
        // not set": the upload path drops created_at entirely and lets ThingSpeak apply
        // its own server time, which is approximately right instead of confidently wrong.
        Serial.println("[RTC] Lost power — time marked invalid until an NTP sync.");
        rtc.adjust(DateTime(2000, 1, 1, 0, 0, 0));
    }
}

// Deliberately does not run the lostPower() branch. If the DS3231 sits on the
// relay-switched rail with no backup cell, its oscillator-stop flag is set on every
// single wake — so calling setupRTC() here would reset the clock to the invalid
// sentinel each cycle and throw away a good NTP sync from the cycle before.
void Rtc::resume() {
    rtcFound = rtc.begin();
    if (!rtcFound) Serial.println("[RTC] Not responding after power-up.");
}

bool Rtc::syncWithNTP(const char* ntpServer, long gmtOffsetSec, int daylightOffsetSec) {
    if (WiFi.status() != WL_CONNECTED) {
        Serial.println("WiFi not connected, cannot sync NTP");
        return false;
    }

    // A probe, not a wait. getLocalTime() only asks whether the system clock reads later
    // than 2016, so once any earlier sync has set it every later call returns true
    // immediately without a server ever being contacted. Recording that here is the
    // difference between reporting a real sync and reporting a cached one.
    struct tm probe;
    bool alreadySet = getLocalTime(&probe, 0);

    // DNS on this network is unreliable enough that DataLogger hardcodes ThingSpeak's IP
    // to dodge it (see THINGSPEAK_IP, "error 601"). SNTP has to resolve its server before
    // it can send anything, so a dead resolver stops the clock dead. These two numeric
    // fallbacks — time.google.com and time.cloudflare.com — need no DNS at all.
    configTime(gmtOffsetSec, daylightOffsetSec, ntpServer,
               "216.239.35.0", "162.159.200.123");

    struct tm timeinfo;
    Serial.print("Waiting for NTP time sync...");

    // 1s per probe instead of getLocalTime()'s 5s default. Ten of those plus the delays
    // is ~15s rather than ~55s, which matters: this sits inside a 4-minute active window
    // that still has to log, drain the upload queue and serve the config portal.
    bool got = false;
    for (int retry = 0; retry < 10; retry++) {
        if (getLocalTime(&timeinfo, 1000)) { got = true; break; }
        Serial.print(".");
        delay(500);
    }

    if (!got) {
        Serial.println("\nFailed to get NTP time");
        return false;
    }

    // Successfully got NTP time, now update the DS3231 RTC hardware
    rtc.adjust(DateTime(timeinfo.tm_year + 1900, timeinfo.tm_mon + 1, timeinfo.tm_mday, 
                        timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec));

    Serial.printf("\nRTC synchronized — %s.\n",
                  alreadySet ? "from the already-set system clock (SNTP disciplines it "
                               "in the background; no round trip was needed now)"
                             : "fresh NTP round trip");
    return true;
}

bool Rtc::syncWithGSM(String gsmTime) {
    if (!rtcFound) return false;
    if (gsmTime.length() < 17) {
        Serial.println("[RTC] Invalid GSM time format.");
        return false;
    }

    // Format: "yy/mm/dd,hh:mm:ss+zz"
    //          01234567890123456
    int year = gsmTime.substring(0, 2).toInt() + 2000;
    int month = gsmTime.substring(3, 5).toInt();
    int day = gsmTime.substring(6, 8).toInt();
    int hour = gsmTime.substring(9, 11).toInt();
    int min = gsmTime.substring(12, 14).toInt();
    int sec = gsmTime.substring(15, 17).toInt();

    if (year < 2024) { // Basic sanity check
        Serial.println("[RTC] GSM time seems invalid (pre-2024). Skipping sync.");
        return false;
    }

    // Apply EAT Timezone Offset (+3 hours)
    DateTime gsmDt(year, month, day, hour, min, sec);
    TimeSpan eatOffset(0, 3, 0, 0); // 0 days, 3 hours, 0 mins, 0 secs
    DateTime localDt = gsmDt + eatOffset;

    rtc.adjust(localDt);
    Serial.println("[RTC] Synchronized with GSM network time (EAT Offset applied).");
    return true;
}

void Rtc::printDateTime() {
    std::string currentTime = getDateTime();
    Serial.println(currentTime.c_str());
}

std::string Rtc::getDateTime() {
    if (!rtcFound) {
        return "2000-01-01 00:00:00";
    }
    DateTime now = rtc.now();
    
    char buf[100];
    // Formats: Sunday, 2023-10-27 14:30:05
    snprintf(buf, sizeof(buf), "%s, %04d-%02d-%02d %02d:%02d:%02d", 
             daysOfTheWeek[now.dayOfTheWeek()],
             now.year(), now.month(), now.day(), 
             now.hour(), now.minute(), now.second());

    date_time_ = std::string(buf);
    return date_time_;
}
