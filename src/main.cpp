#include <Arduino.h>
#include <Wire.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Preferences.h>
#include "esp_sleep.h"
#include "esp_timer.h"
#include "driver/gpio.h"
#include "WIFI_CONNECTION.h"
#include "DHT22.h"
#include "AIR_PRESSURE.h"
#include "LIGHT_SENSOR.h"
#include "SOILMOISTURE.h"
#include "RTC.h"
#include "GSM.h"
#include "DAVIS.h"
#include "WINDSPEED.h"
#include "WIND_DIRECTION.h"
#include "POWER_MONITORING.h"
#include "DataLogger.h"
#include "SensorData.h"
#include "LORA.h"
#include "EVENTLOG.h"
#include "PULSEFILTER.h"
#include "esp_task_wdt.h"


uint32_t updateIntervalMinutes = 10;
uint32_t cyclesSinceLastUSSD = 9999; // Initialize to high to force first-time check

// Hardcoded WiFi credentials for testing
static const char* WIFI_SSID = "IoT-ra";
static const char* WIFI_PASSWORD = "P9$y#F5x!b&";

// Data Bundle Config (Estimated vs Carrier USSD)
static const uint32_t TOTAL_BUNDLE_BYTES = 100UL * 1024UL * 1024UL; // 100MB Monthly Bundle (Airtel Uganda)
static const float USSD_THRESHOLD_PCT = 20.0f; // 20% limit
static const String USSD_CODE = "*131#"; // Airtel Uganda Balance Code

static const uint64_t TON_MS  = 4ULL * 60ULL * 1000ULL; // max active window

// Deep sleep schedule uses UPDATE_INTERVAL_MINUTES as total cycle time.
// TON itself is dynamically shortened inside uploadPendingData() when the queue is empty.


// ---- Board pin map ----------------------------------------------------------
// Authoritative list for this board revision. Most of these live in the module that
// owns them, not here, so this is the one place they can be checked against a
// schematic without opening five files.
//
//    4  SIM800C PWRKEY      GSM_POWER_PIN, below
//    5  SD chip select      SD_CS_PIN, below
//   13  Sensor supply relay RELAY_PIN, below
//   14  LoRa RX             LORA.cpp
//   15  LoRa TX             LORA.cpp
//   18  SPI SCK             VSPI default, SD card
//   19  SPI MISO            VSPI default, SD card
//   21  I2C SDA             ADS1115 0x48, INA219 0x40/0x41, DS3231 0x68, BME280 0x76
//   22  I2C SCL             as above
//   23  SPI MOSI            VSPI default, SD card
//   25  DHT22 data          DHT22.h — initialised but unused; BME280 supplies T/RH
//   26  Rainfall reed       DAVIS.h, pull-up on
//   27  Windspeed reed      WINDSPEED.h, pull-up on
//   32  Wind direction      WIND_DIRECTION.cpp — ADC1
//   34  Soil moisture       SOILMOISTURE.cpp — ADC1, input-only
//   35  Light sensor        LIGHT_SENSOR.cpp — ADC1, input-only
//
// Every analog input is on ADC1 on purpose: ADC2 is unusable while WiFi is up, and this
// firmware reads sensors in the same active window that runs the uploads.

#define GSM_POWER_PIN  4    // SIM800C PWRKEY
static const uint32_t GSM_WARMUP_MS = 3000;

// Wind (26) / rain (25) interrupts stay attached permanently; only armed as
// light-sleep wake sources for the duration of each esp_light_sleep_start() call.
// Must track rainfallpin in DAVIS.h and PIN_WIND_SPEED in WINDSPEED.h — these arm the
// same two pins as light-sleep wake sources, and a mismatch means pulses are counted
// by the ISR while awake but never wake the board during SLEEP.
#define PIN_RAIN_WAKE  26
#define PIN_WIND_WAKE  27

// ---- Sensor supply relay ----------------------------------------------------
// Active-HIGH relay gating the sensor rail. Held closed for the active window and
// opened across the sleep, which is where nearly all of the cycle is spent.
#define RELAY_PIN        13
#define RELAY_ACTIVE     HIGH
#define RELAY_SETTLE_MS  500

// KNOWN LIMITATION — set this to 0 once the relay is bypassed and the sensor rail is
// permanently powered. That single change restores the behaviour everything below is
// designed around; nothing else needs touching.
//
// The wind and rain reed switches are on the switched rail, so while this is 1 their
// pulses are not reliably counted during SLEEP — and SLEEP is the entire logging
// interval. Expect the DIAG event to report wakes=0 with flat pulse counts; that is
// this flag, not a wiring fault or a broken ISR.
//
// It degrades quietly rather than dangerously: DAVIS.cpp and WINDSPEED.cpp configure
// both pins INPUT_PULLUP and the ESP32 retains GPIO config across light sleep, so an
// open contact still reads HIGH with the rail dead and the LEVEL_LOW wake source stays
// quiet. The failure mode is under-counted weather, not a wake loop.
#define RELAY_GATES_SENSORS 1

extern HardwareSerial SerialL;

DHTSensor            dhtsensor;
AirPressure          airpressure;
LightSensor          lightsensor;
Soilmoisture         soilmoisture;
Rtc                  rtc1;
Davis                davisrain;
WindSpeedSensor      windspeedsensor;
WindDirectionSensor  winddirectionsensor;
PowerMonitoring      powermonitoring;
GSM                  simmodule;
Lora                 loramodule;
// SD chip select. The socket is wired to 3V3 with a 1K pull-up on CS, so it is not on
// the relay-switched rail. SCK/MISO/MOSI stay on the VSPI defaults (18/19/23) — change
// this if CS_SD lands on a different GPIO on your board revision.
#define SD_CS_PIN 5

DataLogger           dataLogger(SD_CS_PIN);

float computeAvgPower(float duty, float pActive_mW, float pSleep_mW) {
    return (duty * pActive_mW) + ((1.0f - duty) * pSleep_mW);
}

// A legitimate phase can run long — a queue upload spends two 16s ThingSpeak rate-limit
// waits per record. 90s clears that with margin while still rebooting a frozen station
// inside two minutes, instead of leaving it dead until someone drives out to it.
static const uint32_t WDT_TIMEOUT_S = 90;

// The Arduino default task watchdog is 5s with only IDLE0 subscribed: that catches a
// non-yielding spin, but not a blocking call that still yields to the idle task — which
// is the failure mode that can freeze loop() indefinitely with no reset. Re-initialising
// widens the timeout enough to subscribe the loop task itself across its slow phases.
// The trade-off is that the idle check relaxes from 5s to WDT_TIMEOUT_S.
static void wdtWatchThisTask() {
    esp_task_wdt_init(WDT_TIMEOUT_S, true);
    esp_task_wdt_add(NULL);
}

// EventLog asks for a timestamp string and stays unaware of which clock supplies it.
// Same shape as the datalog rows: "2026-07-30T09:32:50".
static String rtcTimeString() {
    String t = String(rtc1.getDateTime().c_str());
    int commaIdx = t.indexOf(", ");
    if (commaIdx != -1) t = t.substring(commaIdx + 2);
    t.replace(" ", "T");
    return t;
}

static const char *resetReasonName(esp_reset_reason_t reason) {
    switch (reason) {
        case ESP_RST_POWERON:   return "Power-on";
        case ESP_RST_EXT:       return "External pin";
        case ESP_RST_SW:        return "Software";
        case ESP_RST_PANIC:     return "Exception/Panic";
        case ESP_RST_INT_WDT:   return "Interrupt Watchdog";
        case ESP_RST_TASK_WDT:  return "Task Watchdog";
        case ESP_RST_WDT:       return "Other Watchdog";
        case ESP_RST_DEEPSLEEP: return "Deep Sleep";
        case ESP_RST_BROWNOUT:  return "Brownout";
        case ESP_RST_SDIO:      return "SDIO";
        default:                return "Unknown";
    }
}

void gsmPowerOn() {
    Serial.println("[DC] GSM Power Gate: ON");
    digitalWrite(GSM_POWER_PIN, HIGH);
    delay(GSM_WARMUP_MS);
    simmodule.setupGSM();
}

void gsmPowerOff() {
    Serial.println("[DC] GSM Power Gate: OFF");
    digitalWrite(GSM_POWER_PIN, LOW);
}

// The flush() calls are load-bearing. Serial is buffered, so if switching the coil
// browns the board out, the reset discards the buffered line and the serial log shows
// the app producing no output whatsoever — indistinguishable from a crash in static
// init. Draining the UART first means the last line you see is the last thing that ran.
void relayOn() {
    Serial.println("[DC] Sensor Relay: ON");
    Serial.flush();
    digitalWrite(RELAY_PIN, RELAY_ACTIVE);
    delay(RELAY_SETTLE_MS);
}

void relayOff() {
    Serial.println("[DC] Sensor Relay: OFF");
    Serial.flush();
    digitalWrite(RELAY_PIN, !RELAY_ACTIVE);
}

// Every I2C device on the switched rail comes up cold and has to be configured again.
// This is not belt-and-braces: the INA219 holds its calibration in a volatile register
// written only by begin(), so without this the current readings sit at exactly 0.00 A
// for the rest of the deployment while the voltages carry on looking healthy.
void reinitSwitchedSensors() {
    // SD first: every phase below writes a breadcrumb or an event, and the card sits on
    // the switched rail too. Re-mounting after the others would leave the first write of
    // the cycle hitting a stale mount handle.
    dataLogger.remount();
    powermonitoring.initSensors();
    airpressure.sensor_setup();
    rtc1.resume();  // NOT setupRTC() — that would reset the clock on every wake
}

void loraSleep() {
    Serial.println("[DC] LoRa: AT+LOWPOWER");
    while (SerialL.available()) SerialL.read();
    SerialL.println("AT+LOWPOWER");
    delay(200);
}

void loraWake() {
    Serial.println("[DC] LoRa: waking");
    SerialL.println("AT");
    delay(300);
    while (SerialL.available()) SerialL.read();
}

// Blanking intervals match each sensor's debounce, so a single mechanical closure
// can't be counted twice and we sleep through the contact's dwell instead of
// spinning awake waiting for it to reopen.
static const uint32_t WIND_BLANK_US = 25000;   // 25ms, matches WindSpeedSensor::DEBOUNCE_MS
static const uint32_t RAIN_BLANK_US = 200000;  // 200ms, matches Davis::DEBOUNCE_TIME

static uint32_t g_gpioWakes = 0;          // GPIO wakes since the last duty cycle (diagnostics)
static uint32_t g_commonModeRejects = 0;  // Wakes where both lines were low — noise, not weather
static uint64_t g_windowStartUs = 0;      // Start of the current diagnostics window

// Sleeps on the timer alone for the blanking period, with GPIO wake disarmed — used
// right after crediting a pulse so the still-closed switch can't immediately re-wake us.
static void blankingSleep(uint32_t blankUs, uint64_t deadlineUs) {
    uint64_t now = esp_timer_get_time();
    uint64_t until = now + (uint64_t)blankUs;
    if (until > deadlineUs) until = deadlineUs; // never overshoot the duty cycle
    if (until <= now) return;

    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
    esp_sleep_enable_timer_wakeup(until - now);
    esp_light_sleep_start();
}

// Sleeps until the duty-cycle deadline, waking on wind/rain pulses along the way to
// count them. Returns true once the deadline is reached.
//
// The ISR cannot run during light sleep: attachInterrupt's edge config and the
// sleep-wake trigger share one interrupt-type register on classic ESP32, so the
// CPU-facing interrupt must be masked while the pin is armed as a LEVEL_LOW wake
// source (leaving it enabled fires the ISR in a tight loop → watchdog panic). Masking
// clears pin.int_ena but leaves pin.wakeup_enable set, so the pulse still wakes the
// chip — it just arrives with no ISR behind it. Hence we credit it here by hand.
bool lightSleepUntil(uint64_t deadlineUs) {
    while (true) {
        uint64_t now = esp_timer_get_time();
        if (deadlineUs <= now) return true;

        esp_sleep_enable_timer_wakeup(deadlineUs - now);
        gpio_intr_disable((gpio_num_t)PIN_RAIN_WAKE);
        gpio_intr_disable((gpio_num_t)PIN_WIND_WAKE);
        gpio_wakeup_enable((gpio_num_t)PIN_RAIN_WAKE, GPIO_INTR_LOW_LEVEL);
        gpio_wakeup_enable((gpio_num_t)PIN_WIND_WAKE, GPIO_INTR_LOW_LEVEL);
        esp_sleep_enable_gpio_wakeup();

        esp_light_sleep_start();

        esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
        // Sample the pins immediately — a reed switch can reopen within a few ms.
        bool rainLow = (gpio_get_level((gpio_num_t)PIN_RAIN_WAKE) == 0);
        bool windLow = (gpio_get_level((gpio_num_t)PIN_WIND_WAKE) == 0);

        // Restore edge-triggering before unmasking, or a still-low pin storms the ISR.
        gpio_wakeup_disable((gpio_num_t)PIN_RAIN_WAKE);
        gpio_wakeup_disable((gpio_num_t)PIN_WIND_WAKE);
        gpio_set_intr_type((gpio_num_t)PIN_RAIN_WAKE, GPIO_INTR_NEGEDGE);
        gpio_set_intr_type((gpio_num_t)PIN_WIND_WAKE, GPIO_INTR_NEGEDGE);
        gpio_intr_enable((gpio_num_t)PIN_RAIN_WAKE);
        gpio_intr_enable((gpio_num_t)PIN_WIND_WAKE);

        if (cause == ESP_SLEEP_WAKEUP_TIMER) return true;

        if (cause == ESP_SLEEP_WAKEUP_GPIO) {
            g_gpioWakes++;
            uint32_t blankUs = 0;

            if (rainLow && windLow) {
                // Both lines low in the same sample is the common-mode fault, not a
                // bucket tip that happens to land inside a wind contact's dwell — this
                // sample was taken microseconds after the wake, so the two events really
                // were simultaneous. Credit neither, but still blank, or we spin
                // re-waking on a level that has not cleared.
                g_commonModeRejects++;
                blankUs = RAIN_BLANK_US;
            } else {
                if (rainLow) {
                    davisrain.countWakePulse();
                    blankUs = RAIN_BLANK_US;
                }
                if (windLow) {
                    windspeedsensor.countWakePulse();
                    if (WIND_BLANK_US > blankUs) blankUs = WIND_BLANK_US;
                }
            }
            if (blankUs) blankingSleep(blankUs, deadlineUs);
        }
    }
}

SensorData readAllSensors() {
    SensorData data;
    //Serial.println("[DC] readAllSensors: before airPressure.readPressure");
    data.airPressure = airpressure.readPressure();
    //Serial.println("[DC] readAllSensors: after airPressure.readPressure");

    //Serial.println("[DC] readAllSensors: before airPressure.readAltitude");
    data.altitude = airpressure.readAltitude(1013.25);
    //Serial.println("[DC] readAllSensors: after airPressure.readAltitude");

    //Serial.println("[DC] readAllSensors: before airPressure.readTemperature");
    data.temperature = airpressure.readTemperature();
    //Serial.println("[DC] readAllSensors: after airPressure.readTemperature");

    //Serial.println("[DC] readAllSensors: before airPressure.readHumidity");
    data.humidity = airpressure.readHumidity();
    //Serial.println("[DC] readAllSensors: after airPressure.readHumidity");

    //Serial.println("[DC] readAllSensors: before powermonitoring.readData");
    bool pmOk = false;
    for (int attempt = 0; attempt < 3; attempt++) {
        if (powermonitoring.readData()) {
            pmOk = true;
            break;
        }
        Serial.printf("[DC] Power monitoring attempt %d failed. Retrying...\n", attempt + 1);
        delay(100);
    }
    if (pmOk) {
        Serial.println("[DC] readAllSensors: power monitoring ok");
        VoltageData v = powermonitoring.getData();
        data.volt_3v3   = v.v1; data.volt_5v = v.v2; data.volt_batt = v.v3;
        data.volt_solar = v.v4; data.volt_dc = v.v5; data.curr_batt = v.v6;
        data.curr_solar = v.v7;
    } else {
        EventLog::event("PWRMON", "no I2C response after 3 attempts — voltages logged as 0");
        data.volt_3v3 = data.volt_5v = data.volt_batt = 0.0f;
        data.volt_solar = data.volt_dc = data.curr_batt = data.curr_solar = 0.0f;
    }

    //Serial.println("[DC] readAllSensors: before lightsensor.readLightLevel");
    data.lightLevel    = lightsensor.readLightLevel();
    //Serial.println("[DC] readAllSensors: after lightsensor.readLightLevel");

    //Serial.println("[DC] readAllSensors: before soilmoisture.readSoilMoisture");
    data.soilMoisture  = soilmoisture.readSoilMoisture();
    //Serial.println("[DC] readAllSensors: after soilmoisture.readSoilMoisture");

    //Serial.println("[DC] readAllSensors: before davisrain.readRainGauge");
    data.rainCount     = davisrain.readRainGauge();
    //Serial.println("[DC] readAllSensors: after davisrain.readRainGauge");

    //Serial.println("[DC] readAllSensors: before windspeedsensor.readWindSpeedKPH");
    data.windSpeed     = windspeedsensor.readWindSpeedKPH();
    //Serial.println("[DC] readAllSensors: after windspeedsensor.readWindSpeedKPH");

    //Serial.println("[DC] readAllSensors: before winddirectionsensor.readWindDirectionDeg");
    data.windDirection = winddirectionsensor.readWindDirectionDeg();
    //Serial.println("[DC] readAllSensors: after winddirectionsensor.readWindDirectionDeg");

    return data;
}

void logToSD(SensorData &data) {
    Serial.println("[DC] === SD Log Phase ===");
    String timeStr = String(rtc1.getDateTime().c_str());
    if (!dataLogger.logSensorData(timeStr, data)) {
        // A silent drop here is what makes a dead card look like a dead station: no row
        // is written, nothing queues, and the uploads simply stop with no complaint.
        EventLog::event("SDLOG", "write failed — this reading was lost");
    }
}

void transmitData(SensorData &data, unsigned long tonStart) {
    Serial.println("[DC] === TX Phase ===");
    
    // LoRa Transmission
    EventLog::breadcrumb("LORA");
    loraWake();
    String payload = "T:" + String(data.temperature, 1) + ",H:" + String(data.humidity, 1);
    String atCmd = "AT+DTRX=0,1," + String(payload.length()) + "," + payload;
    if (!loramodule.sendData(atCmd, 3000)) {
        EventLog::event("LORA", "no response to AT+DTRX within 3000 ms");
    }
    loraSleep();

    bool wifiSuccess = false;

    EventLog::breadcrumb("WIFI");
    // Ensure AP_STA mode and AP are up (may already be from pre-log sync)
    if (WiFi.getMode() != WIFI_AP_STA) {
        WiFi.mode(WIFI_AP_STA);
    }
    if (WiFi.softAPIP() == IPAddress(0, 0, 0, 0)) {
        if (WiFi.softAP("ESP32_Weather_Config")) {
            Serial.println("[WiFi AP] Config AP Started successfully!");
        }
    }
    Serial.print("[WiFi AP] AP IP Address: ");
    Serial.println(WiFi.softAPIP());

    // Connect to router only if not already connected from pre-log sync
    if (WiFi.status() != WL_CONNECTED) {
        WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
        Serial.printf("[WiFi STA] Connecting to router SSID: %s ", WIFI_SSID);
        int elapsed = 0;
        while (WiFi.status() != WL_CONNECTED && elapsed < 15) {
            Serial.print(".");
            delay(1000);
            esp_task_wdt_reset();
            elapsed++;
        }
        Serial.println();
    } else {
        Serial.println("[WiFi STA] Already connected from pre-log sync.");
    }

    if (WiFi.status() == WL_CONNECTED) {
        Serial.println("[WiFi STA] Connected!");
        Serial.print("[WiFi STA] IP Address: ");
        Serial.println(WiFi.localIP());

        // NTP already synced before logging — no need to sync again
        // Upload queue data over WiFi
        EventLog::breadcrumb("UPLOAD");
        wifiSuccess = dataLogger.uploadPendingDataWiFi(tonStart, TON_MS);
        if (wifiSuccess) {
            Serial.println("[WiFi] Queue upload completed successfully over WiFi.");
        } else {
            EventLog::event("UPLOAD", "queue upload did not complete — retrying next cycle");
        }
    } else {
        EventLog::event("WIFI", String("STA connect to ") + WIFI_SSID + " timed out after 15s");
    }

    // GSM fallback disabled — WiFi only for now
    // if (!wifiSuccess) {
    //     Serial.println("[Fallback] WiFi failed. Powering on GSM...");
    //     gsmPowerOn();
    //     String networkTime = simmodule.getNetworkTime();
    //     if (networkTime != "") { rtc1.syncWithGSM(networkTime); }
    //     dataLogger.uploadPendingData(simmodule, tonStart, TON_MS);
    //     simmodule.disconnectGPRS();
    //     gsmPowerOff();
    // }
    if (!wifiSuccess) {
        Serial.println("[Fallback] WiFi failed. GSM fallback is disabled.");
    }

    Serial.println("[DC] TX Phase complete.");
}

WebServer configServer(80);

void handleRoot() {
    Preferences preferences;
    preferences.begin("weather_station", true);
    uint32_t currentInterval = preferences.getUInt("interval", 10);
    preferences.end();

    String html = R"rawliteral(<!DOCTYPE html>
<html lang="en">
<head>
    <meta charset="UTF-8">
    <meta name="viewport" content="width=device-width, initial-scale=1.0">
    <title>Weather Station Configuration</title>
    <link href="https://fonts.googleapis.com/css2?family=Outfit:wght@300;400;600&display=swap" rel="stylesheet">
    <style>
        :root {
            --bg-grad: linear-gradient(135deg, #0f172a 0%, #1e1b4b 100%);
            --glass-bg: rgba(255, 255, 255, 0.03);
            --glass-border: rgba(255, 255, 255, 0.08);
            --accent: linear-gradient(135deg, #6366f1 0%, #a855f7 100%);
            --accent-hover: linear-gradient(135deg, #4f46e5 0%, #9333ea 100%);
            --text-main: #f8fafc;
            --text-muted: #94a3b8;
        }
        * { box-sizing: border-box; margin: 0; padding: 0; }
        body {
            font-family: 'Outfit', sans-serif;
            background: var(--bg-grad);
            color: var(--text-main);
            min-height: 100vh;
            display: flex;
            align-items: center;
            justify-content: center;
            padding: 20px;
            overflow: hidden;
            position: relative;
        }
        body::before {
            content: '';
            position: absolute;
            width: 300px;
            height: 300px;
            background: rgba(99, 102, 241, 0.15);
            border-radius: 50%;
            top: -50px;
            left: -50px;
            filter: blur(80px);
            z-index: 0;
        }
        body::after {
            content: '';
            position: absolute;
            width: 300px;
            height: 300px;
            background: rgba(168, 85, 247, 0.15);
            border-radius: 50%;
            bottom: -50px;
            right: -50px;
            filter: blur(80px);
            z-index: 0;
        }
        .container {
            background: var(--glass-bg);
            border: 1px solid var(--glass-border);
            backdrop-filter: blur(20px);
            -webkit-backdrop-filter: blur(20px);
            border-radius: 24px;
            padding: 40px;
            width: 100%;
            max-width: 440px;
            box-shadow: 0 25px 50px -12px rgba(0, 0, 0, 0.5);
            z-index: 10;
            text-align: center;
            animation: fadeIn 0.8s ease-out;
        }
        @keyframes fadeIn {
            from { opacity: 0; transform: translateY(20px); }
            to { opacity: 1; transform: translateY(0); }
        }
        .logo {
            font-size: 2.5rem;
            font-weight: 600;
            background: var(--accent);
            -webkit-background-clip: text;
            -webkit-text-fill-color: transparent;
            margin-bottom: 8px;
            letter-spacing: -0.5px;
        }
        .subtitle {
            color: var(--text-muted);
            font-size: 0.95rem;
            margin-bottom: 32px;
        }
        .form-group {
            margin-bottom: 24px;
            text-align: left;
        }
        label {
            display: block;
            font-size: 0.875rem;
            font-weight: 600;
            margin-bottom: 8px;
            color: var(--text-muted);
            text-transform: uppercase;
            letter-spacing: 0.5px;
        }
        .input-wrapper {
            position: relative;
            display: flex;
            align-items: center;
        }
        input[type="number"] {
            width: 100%;
            background: rgba(255, 255, 255, 0.05);
            border: 1px solid var(--glass-border);
            border-radius: 12px;
            padding: 14px 16px;
            font-family: inherit;
            font-size: 1rem;
            color: var(--text-main);
            outline: none;
            transition: all 0.3s;
        }
        input[type="number"]:focus {
            border-color: #6366f1;
            background: rgba(255, 255, 255, 0.08);
            box-shadow: 0 0 0 4px rgba(99, 102, 241, 0.15);
        }
        .unit {
            position: absolute;
            right: 16px;
            color: var(--text-muted);
            font-size: 0.9rem;
            pointer-events: none;
        }
        button {
            width: 100%;
            background: var(--accent);
            color: white;
            border: none;
            border-radius: 12px;
            padding: 16px;
            font-family: inherit;
            font-size: 1rem;
            font-weight: 600;
            cursor: pointer;
            transition: all 0.3s;
            box-shadow: 0 10px 15px -3px rgba(99, 102, 241, 0.3);
            margin-top: 8px;
        }
        button:hover {
            background: var(--accent-hover);
            transform: translateY(-2px);
            box-shadow: 0 12px 20px -3px rgba(99, 102, 241, 0.4);
        }
        button:active {
            transform: translateY(0);
        }
        .footer {
            margin-top: 32px;
            font-size: 0.75rem;
            color: var(--text-muted);
        }
    </style>
</head>
<body>
    <div class="container">
        <div class="logo">AURA</div>
        <div class="subtitle">Weather Station Control Center</div>
        <form action="/save" method="POST">
            <div class="form-group">
                <label for="interval">Sleeping Interval</label>
                <div class="input-wrapper">
                    <input type="number" id="interval" name="interval" min="1" max="1440" value="%CURRENT_INTERVAL%" required>
                    <span class="unit">min</span>
                </div>
            </div>
            <button type="submit">Apply & Reboot</button>
        </form>
        <div class="footer">Connected to Local AP • Changes persist across power cycles</div>
    </div>
</body>
</html>)rawliteral";

    html.replace("%CURRENT_INTERVAL%", String(currentInterval));
    configServer.send(200, "text/html", html);
}

void handleSave() {
    if (configServer.hasArg("interval")) {
        uint32_t newInterval = configServer.arg("interval").toInt();
        if (newInterval > 0 && newInterval <= 1440) {
            Preferences preferences;
            preferences.begin("weather_station", false);
            preferences.putUInt("interval", newInterval);
            preferences.end();

            // Verify the save actually took
            Preferences verify;
            verify.begin("weather_station", true);
            uint32_t savedVal = verify.getUInt("interval", 0);
            verify.end();
            bool saveOk = (savedVal == newInterval);

            String html = R"rawliteral(<!DOCTYPE html>
<html lang="en">
<head>
    <meta charset="UTF-8">
    <meta name="viewport" content="width=device-width, initial-scale=1.0">
    <title>Settings Saved</title>
    <link href="https://fonts.googleapis.com/css2?family=Outfit:wght@300;400;600&display=swap" rel="stylesheet">
    <style>
        :root {
            --bg-grad: linear-gradient(135deg, #0f172a 0%, #1e1b4b 100%);
            --glass-bg: rgba(255, 255, 255, 0.03);
            --glass-border: rgba(255, 255, 255, 0.08);
            --text-main: #f8fafc;
            --text-muted: #94a3b8;
            --green: #22c55e;
            --red: #ef4444;
        }
        body {
            font-family: 'Outfit', sans-serif;
            background: var(--bg-grad);
            color: var(--text-main);
            min-height: 100vh;
            display: flex;
            align-items: center;
            justify-content: center;
            padding: 20px;
        }
        .container {
            background: var(--glass-bg);
            border: 1px solid var(--glass-border);
            backdrop-filter: blur(20px);
            border-radius: 24px;
            padding: 40px;
            width: 100%;
            max-width: 400px;
            text-align: center;
            box-shadow: 0 25px 50px -12px rgba(0, 0, 0, 0.5);
        }
        .icon { font-size: 3rem; margin-bottom: 16px; }
        .status-ok  { color: var(--green); }
        .status-err { color: var(--red); }
        h2 { font-weight: 600; margin-bottom: 12px; }
        .value {
            font-size: 2.5rem;
            font-weight: 600;
            background: linear-gradient(135deg, #6366f1 0%, #a855f7 100%);
            -webkit-background-clip: text;
            -webkit-text-fill-color: transparent;
            margin: 12px 0;
        }
        p { color: var(--text-muted); font-size: 0.95rem; margin-top: 8px; }
        .spinner {
            width: 24px; height: 24px;
            border: 2px solid rgba(255,255,255,0.15);
            border-radius: 50%;
            border-top-color: #6366f1;
            animation: spin 1s linear infinite;
            display: inline-block; vertical-align: middle; margin-right: 8px;
        }
        @keyframes spin { to { transform: rotate(360deg); } }
    </style>
</head>
<body>
    <div class="container">
        %STATUS_BLOCK%
    </div>
</body>
</html>)rawliteral";

            String statusBlock;
            if (saveOk) {
                statusBlock = "<div class='icon status-ok'>&#10003;</div>"
                              "<h2>Setting Confirmed</h2>"
                              "<div class='value'>%NEW_INTERVAL% min</div>"
                              "<p>Interval saved successfully.</p>"
                              "<p style='margin-top:20px'><span class='spinner'></span>Station rebooting...</p>";
            } else {
                statusBlock = "<div class='icon status-err'>&#10007;</div>"
                              "<h2>Save Failed</h2>"
                              "<p>The interval could not be written to flash. Please try again.</p>";
            }
            statusBlock.replace("%NEW_INTERVAL%", String(newInterval));
            html.replace("%STATUS_BLOCK%", statusBlock);

            configServer.send(200, "text/html", html);
            if (saveOk) {
                delay(2000);
                ESP.restart();
            }
            return;
        }
    }
    configServer.send(400, "text/plain", "Bad Request");
}

void runConfigPortal(unsigned long tonStart, bool isManualBoot) {
    Serial.println("[WiFi AP] Reusing WiFi Access Point...");
    
    // Ensure we are in WIFI_AP_STA mode and AP is started
    if (WiFi.getMode() != WIFI_AP_STA) {
        WiFi.mode(WIFI_AP_STA);
    }
    
    // If soft AP IP is zero, it means soft AP is not running, so start it
    if (WiFi.softAPIP() == IPAddress(0, 0, 0, 0)) {
        WiFi.softAP("ESP32_Weather_Config");
    }
    
    Serial.print("[WiFi AP] AP IP Address: ");
    Serial.println(WiFi.softAPIP());
    if (WiFi.status() == WL_CONNECTED) {
        Serial.print("[WiFi STA] Connected IP Address: ");
        Serial.println(WiFi.localIP());
    }

    configServer.on("/", handleRoot);
    configServer.on("/save", HTTP_POST, handleSave);
    configServer.begin();
    Serial.println("[WiFi AP] HTTP server started on port 80");

    unsigned long apStart = millis();
    // 1.5 minutes (90s) for manual boot/reset, 1 minute for scheduled timer wakeups.
    // The timer resets while a client is connected, so this is only the wait for someone
    // to show up — not a cap on how long they get to configure.
    const unsigned long AP_WAIT_TIMEOUT = isManualBoot ? 90000 : 60000;
    // 10 minutes max configuration window for manual boot, normal TON_MS for scheduled wakes
    unsigned long activeWindowLimit = isManualBoot ? (10ULL * 60ULL * 1000ULL) : TON_MS;

    Serial.printf("[WiFi AP] Config Portal ready. Timeout: %lu ms. Max active window: %lu ms.\n", 
                  AP_WAIT_TIMEOUT, activeWindowLimit);

    while (millis() - tonStart < activeWindowLimit) {
        esp_task_wdt_reset(); // portal can hold the loop task for minutes
        configServer.handleClient();

        int numStations = WiFi.softAPgetStationNum();
        if (numStations > 0) {
            apStart = millis(); // Reset timeout as long as client is connected
        } else {
            if (millis() - apStart > AP_WAIT_TIMEOUT) {
                Serial.println("[WiFi AP] No clients connected within timeout. Shutting down portal.");
                break;
            }
        }
        delay(10);
    }

    configServer.close();
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_OFF);
    Serial.println("[WiFi AP] Portal shut down.");
}


void setup() {
    Serial.begin(115200);
    delay(200);

    // Proof of life before any GPIO moves, so a bootloop can be told apart from a crash
    // in static initialisation — the latter never reaches this line.
    Serial.println("\n[DC] Boot: app entered, Serial up.");
    Serial.flush();

    // Sensor rail first. Every I2C device below is downstream of this relay, so nothing
    // that could stall belongs ahead of it.
    pinMode(RELAY_PIN, OUTPUT);
    relayOn();

    Serial.println("[DC] Boot: relay closed, supply held.");
    Serial.flush();

    // Load persisted config
    Preferences preferences;
    preferences.begin("weather_station", true);
    updateIntervalMinutes = preferences.getUInt("interval", 10);
    cyclesSinceLastUSSD = preferences.getUInt("ussd_cycles", 9999);
    preferences.end();

    Wire.setTimeOut(50); // Set global I2C timeout to prevent hangs

    const char *resetReason = resetReasonName(esp_reset_reason());
    Serial.println("\n[DC] ================================");
    Serial.print("[DC] Reset reason: ");
    Serial.println(resetReason);
    Serial.println("[DC] ================================");

    // SD comes up first, so the boot record and every breadcrumb below reach the card.
    // If it fails, EventLog degrades to Serial-only rather than blocking the boot.
    bool sdOk = dataLogger.begin();
    EventLog::begin(resetReason);
    if (!sdOk) Serial.println("[DC] No SD card — diagnostics this run are Serial-only.");

#if RELAY_GATES_SENSORS
    // Written every boot so a field log explains its own flat pulse counts, instead of
    // sending someone out to chase a wiring fault that is really a design decision.
    EventLog::event("RELAY", "sensor rail gated across SLEEP — wind/rain under-counted "
                             "until the relay is bypassed (RELAY_GATES_SENSORS=0)");
#endif

    wdtWatchThisTask();

    EventLog::breadcrumb("SETUP_I2C");
    pinMode(GSM_POWER_PIN, OUTPUT);
    digitalWrite(GSM_POWER_PIN, LOW);

    powermonitoring.begin(21, 22);
    Wire.setClock(100000);
    delay(200);

    EventLog::breadcrumb("SETUP_RTC");
    rtc1.setupRTC();
    // From here on, log lines carry a wall-clock time instead of "-".
    EventLog::setTimeSource(rtcTimeString);
    if (rtcTimeString().startsWith("2000-01-01")) {
        EventLog::event("RTC", "not found or unset — timestamps invalid until NTP sync");
    }

    EventLog::breadcrumb("SETUP_SENSORS");
    dhtsensor.getsensor();
    airpressure.sensor_setup();
    davisrain.setupRainGauge();
    windspeedsensor.setupSensor();
    winddirectionsensor.setupSensor();
    lightsensor.setupSensor();
    soilmoisture.setupSensor();

    EventLog::breadcrumb("SETUP_LORA");
    loramodule.setupLora();
    Serial.println("[DC] Setup complete — wind/rain interrupts attached permanently.");

    // ---- Interrupt self-test (power-on only) --------------------------------
    // Board stays awake for 30s printing live pulse counts, so the anemometer and
    // rain gauge can be verified by hand while a laptop is still connected. This
    // isolates sensor/wiring/ISR faults from the light-sleep counting path.
    // Safe to delete once the sensors are trusted.
    EventLog::breadcrumb("SELFTEST");
    Serial.println("[SELFTEST] 30s interrupt check — spin the anemometer / tip the gauge.");
    for (int s = 1; s <= 30; s++) {
        delay(1000);
        esp_task_wdt_reset();
        // rejects climbing while the counts stay flat means the filter is holding and the
        // wiring fault is still there — the quickest read on whether a repair worked.
        Serial.printf("[SELFTEST] t=%02ds  windPulses=%u  rainTips=%u  rejects=%u  (levels W=%d R=%d)\n",
                      s,
                      windspeedsensor.peekPulses(),
                      davisrain.peekTips(),
                      PulseFilter::rejects(),
                      digitalRead(PIN_WIND_WAKE),
                      digitalRead(PIN_RAIN_WAKE));
    }
    Serial.printf("[SELFTEST] Done — wind=%u rain=%u pulses, %u coincidences rejected in 30s.\n",
                  windspeedsensor.peekPulses(), davisrain.peekTips(), PulseFilter::rejects());

    // Discard everything the selftest just counted. Hand-spinning the anemometer, or 30s
    // of wiring noise, must not reach the meteorological record — without this, every
    // reboot injects the selftest straight into the first logged reading. These reads
    // close and drop the window; the return values are deliberately unused, and they also
    // restart the wind averaging window from the end of the selftest rather than setup.
    windspeedsensor.readWindSpeedKPH();
    davisrain.readRainGauge();
    PulseFilter::resetRejects();

    g_windowStartUs = esp_timer_get_time();
}

void runDutyCycle(bool isManualBoot) {
    unsigned long tonStart = millis();
    uint64_t cycleStartUs = esp_timer_get_time();

    EventLog::breadcrumb("SENSORS");
    Serial.println("[DC] before readAllSensors");
    SensorData currentData = readAllSensors();
    Serial.println("[DC] after readAllSensors");

    // Interrupt health, readable from the field with no physical access:
    //   wakes=0                  → pins never fired (wiring / sensor / pull-up)
    //   wakes>0 but pulses=0     → wakes happen but counting is broken
    // cmReject counts wakes where both lines were low; isrReject counts coincident edges
    // caught while awake. Both should be ~0 on healthy wiring — a large count is the
    // common-mode fault, and watching them drop is how you confirm a repair worked.
    {
        char diag[160];
        snprintf(diag, sizeof(diag),
                 "wakes=%u windPulses=%u rainPulses=%u cmReject=%u isrReject=%u window=%.1fs",
                 g_gpioWakes,
                 windspeedsensor.lastWindowPulses(),
                 davisrain.lastIntervalTips(),
                 g_commonModeRejects,
                 PulseFilter::rejects(),
                 (float)(cycleStartUs - g_windowStartUs) / 1000000.0f);
        EventLog::event("DIAG", diag);
    }
    g_commonModeRejects = 0;
    PulseFilter::resetRejects();
    g_gpioWakes = 0;
    g_windowStartUs = cycleStartUs;

    // Sync RTC via NTP BEFORE logging so the timestamp is accurate
    {
        EventLog::breadcrumb("NTP");
        WiFi.mode(WIFI_AP_STA);
        WiFi.softAP("ESP32_Weather_Config");
        WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
        Serial.printf("[WiFi] Pre-log NTP sync: connecting to %s", WIFI_SSID);
        int elapsed = 0;
        while (WiFi.status() != WL_CONNECTED && elapsed < 15) {
            Serial.print(".");
            delay(1000);
            esp_task_wdt_reset();
            elapsed++;
        }
        Serial.println();
        if (WiFi.status() == WL_CONNECTED) {
            if (rtc1.syncWithNTP("pool.ntp.org", 3 * 3600, 0)) { // EAT (GMT+3)
                Serial.println("[WiFi] NTP synced. Timestamp will be accurate.");
            } else {
                EventLog::event("NTP", "sync failed while connected — using existing RTC time");
            }
        } else {
            EventLog::event("NTP", "pre-log WiFi connect failed — using existing RTC time");
        }
    }

    EventLog::breadcrumb("SDLOG");
    Serial.println("[DC] before logToSD");
    logToSD(currentData);
    Serial.println("[DC] after logToSD");

    Serial.println("[DC] before transmitData");
    transmitData(currentData, tonStart);
    Serial.println("[DC] after transmitData");

    // Run WiFi Configuration Portal
    EventLog::breadcrumb("PORTAL");
    runConfigPortal(tonStart, isManualBoot);

    EventLog::event("CYCLE", String("active window closed after ") + (millis() - tonStart) + " ms");
}

static uint64_t nextDutyCycleUs = 0; // esp_timer_get_time() deadline for the next scheduled duty cycle
static bool firstCycle = true;

void loop() {
    // SLEEP is the only crumb a healthy station should ever be found holding. The task
    // watchdog is dropped across the sleep — the interval far exceeds WDT_TIMEOUT_S, and
    // a sleeping board is not a hung one — then re-armed for the active phases.
    EventLog::breadcrumb("SLEEP");
    esp_task_wdt_delete(NULL);

#if RELAY_GATES_SENSORS
    // The first cycle has no sleep to gate — nextDutyCycleUs is 0 and setup() has just
    // left the rail up — so cutting it here would buy nothing and cost a power-cycle.
    bool gated = (nextDutyCycleUs > esp_timer_get_time());
    if (gated) relayOff();
#endif

    // Sleeps until the deadline, counting any wind/rain pulses that wake it on the way.
    lightSleepUntil(nextDutyCycleUs);

    esp_task_wdt_add(NULL);

#if RELAY_GATES_SENSORS
    if (gated) {
        relayOn();
        reinitSwitchedSensors();
    }
#endif

    bool isManualBoot = firstCycle;
    firstCycle = false;

    runDutyCycle(isManualBoot);

    nextDutyCycleUs = esp_timer_get_time() + (uint64_t)updateIntervalMinutes * 60ULL * 1000000ULL;
}

