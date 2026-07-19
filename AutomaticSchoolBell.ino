#include <Arduino.h>
#include <WiFi.h>
#include <Preferences.h>
#include <ESPAsyncWebServer.h>
#include <DNSServer.h>
#include <ESPmDNS.h>
#include <SD.h>
#include <Wire.h>
#include <RTClib.h>
#include <Audio.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <time.h>
#include <sys/time.h>

// ====================== PIN CONFIGURATION ======================
#define DEVICE_HOSTNAME "schoolbell"
#define PIN_I2S_BCLK 17
#define PIN_I2S_LRCLK 18
#define PIN_I2S_DOUT 21
#define PIN_SD_CS 10
#define PIN_MUTE_CTRL 5  
#define PIN_I2C_SDA 8
#define PIN_I2C_SCL 9
#define PIN_SWITCH_PA 4  

// --- RGB Common Anode LED Pins ---
#define PIN_LED_R 38
#define PIN_LED_G 39
#define PIN_LED_B 40

#define MAX_EVENTS 30
#define MAX_LABEL_LEN 23

#define AP_SSID "ASBell_Setup"
#define AP_PASS "AdminBell2026"
#define ADMIN_KEY "ChangeMe_SetAStrongKey"

// ====================== DATA STRUCTURES & ENUMS ======================
struct BellEvent {
    uint8_t hour;
    uint8_t minute;
    char filename[32]; 
    char label[MAX_LABEL_LEN + 1]; // User-facing name, e.g. "Prayer Bell", "Period 1"
    bool enabled = true;
};

enum LedState {
    LED_BOOTING,
    LED_CONNECTING,
    LED_AP_MODE,
    LED_NORMAL,
    LED_PRE_BELL,
    LED_EMERGENCY,
    LED_HOLIDAY // Pulsing Cyan for Holiday Lockouts
};

// ====================== GLOBALS, CACHE & STATE FLAGS ======================
BellEvent ramSchedule[MAX_EVENTS];
uint8_t scheduleCount = 0;
String currentProfile = "Summer";

RTC_DS3231 rtc;
Preferences prefs;
AsyncWebServer server(80);
DNSServer dnsServer;
Audio audio;

bool isConnected = false;
bool apActive = false;
bool systemMuted = false;
bool sdInitialized = false;
bool rtcInitialized = false;
volatile bool preBellActive = false; // Evaluated by Core 1 LED Task without thread locking

// ====================== HOLIDAY STORAGE & LOCK-FREE FLAGS ======================
uint32_t cachedHolidayMasks[12] = {0}; // Array of 12 masks (Index 0 = Jan, Index 11 = Dec)
uint16_t cachedHolidayYear = 2026;     // Operational target calendar year
volatile bool sysHolidayActive = false; // Evaluated globally by tasks for hardware lockout

unsigned long lastNtpSyncTime = 0;
const unsigned long NTP_SYNC_INTERVAL = 24 * 60 * 60 * 1000; // 24 Hours

SemaphoreHandle_t spiAndRamMutex;
SemaphoreHandle_t prefsMutex;

static File uploadFile;
static bool uploadError = false;
static String uploadSafeName; // computed once per upload session, not per chunk
const size_t MAX_FILE_SIZE = 3 * 1024 * 1024; 

// ====================== HIGH-PERFORMANCE TIME CONTEXT ======================
void syncSystemTimeFromRTC() {
    if (rtcInitialized) {
        DateTime rtcNow = rtc.now();
        struct timeval tv;
        tv.tv_sec = rtcNow.unixtime();
        tv.tv_usec = 0;
        settimeofday(&tv, NULL);
        Serial.printf("[Clock] ESP32 internal clock calibrated from DS3231: %02d:%02d:%02d\n", rtcNow.hour(), rtcNow.minute(), rtcNow.second());
    }
}

DateTime getSafeTime() {
    time_t now;
    struct tm timeinfo;
    time(&now);
    localtime_r(&now, &timeinfo);
    return DateTime(timeinfo.tm_year + 1900, timeinfo.tm_mon + 1, timeinfo.tm_mday, 
                    timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec);
}

bool requestIsAuthorized(AsyncWebServerRequest *request) {
    if (request->hasParam("key")) return request->getParam("key")->value() == ADMIN_KEY;
    if (request->hasParam("key", true)) return request->getParam("key", true)->value() == ADMIN_KEY;
    return false;
}

String sanitizeFilename(const String &rawName) {
    String name = rawName;
    int lastSlash = -1;
    for (int i = 0; i < (int)name.length(); i++) {
        if (name[i] == '/' || name[i] == '\\') lastSlash = i;
    }
    if (lastSlash >= 0) name = name.substring(lastSlash + 1);
    name.replace("..", "");
    if (name.length() == 0) name = "bell.mp3";
    if (name.length() > 31) name = name.substring(name.length() - 31);
    return name;
}

// Strips characters that would break the pipe-delimited schedule file format
// or JSON output, keeps things human-readable. Falls back to "Bell" if empty.
String sanitizeLabel(const String &rawName) {
    String out;
    out.reserve(rawName.length());
    for (int i = 0; i < (int)rawName.length(); i++) {
        char c = rawName[i];
        if (c == '|' || c == '\n' || c == '\r' || c == '"' || c == '\\') continue;
        out += c;
    }
    out.trim();
    if (out.length() == 0) out = "Bell";
    if (out.length() > MAX_LABEL_LEN) out = out.substring(0, MAX_LABEL_LEN);
    return out;
}

// ====================== HARDWARE CONTROL & LED DRIVER ======================
void setHardwareMute(bool mute) {
    digitalWrite(PIN_MUTE_CTRL, mute ? HIGH : LOW);
}

void setSystemMute(bool mute) {
    systemMuted = mute;
    setHardwareMute(mute);

    if (xSemaphoreTake(prefsMutex, portMAX_DELAY) == pdTRUE) {
        prefs.putBool("muted", mute);
        xSemaphoreGive(prefsMutex);
    }

    if (mute && audio.isRunning()) {
        audio.stopSong();
        Serial.println("Playback stopped by Global Mute override.");
    }
}

// Backward-compatible LED PWM Initialization (Supports ESP32 Core v2.x and v3.x)
void initLEDs() {
    #if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
        ledcAttach(PIN_LED_R, 5000, 8);
        ledcAttach(PIN_LED_G, 5000, 8);
        ledcAttach(PIN_LED_B, 5000, 8);
    #else
        ledcSetup(0, 5000, 8);
        ledcSetup(1, 5000, 8);
        ledcSetup(2, 5000, 8);
        ledcAttachPin(PIN_LED_R, 0);
        ledcAttachPin(PIN_LED_G, 1);
        ledcAttachPin(PIN_LED_B, 2);
    #endif
}

// Write to PWM channels using inverted common-anode logic
void writeRGB(uint8_t r, uint8_t g, uint8_t b) {
    #if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
        ledcWrite(PIN_LED_R, 255 - r);
        ledcWrite(PIN_LED_G, 255 - g);
        ledcWrite(PIN_LED_B, 255 - b);
    #else
        ledcWrite(0, 255 - r);
        ledcWrite(1, 255 - g);
        ledcWrite(2, 255 - b);
    #endif
}

// ====================== FILE SYSTEM PERSISTENCE ======================
// Schedule line format: HH:MM=filename.mp3|Label Text
// The "|Label" suffix is optional so old schedule files (written before
// labels existed) still load fine with an empty label.
void saveRAMToProfileFile(String prof) {
    if (!sdInitialized) {
        Serial.println("Write aborted: SD card offline.");
        return;
    }
    String path = "/schedule_" + prof + ".txt";
    SD.remove(path);
    File file = SD.open(path, FILE_WRITE);
    if (!file) {
        Serial.println("CRITICAL: Failed to open schedule file for writing!");
        return;
    }
    for (uint8_t i = 0; i < scheduleCount; i++) {
        file.printf("%02d:%02d=%s|%s\n", ramSchedule[i].hour, ramSchedule[i].minute,
                     ramSchedule[i].filename, ramSchedule[i].label);
    }
    file.close();
    Serial.printf("Profile successfully saved to SD: %s\n", path.c_str());
}

void loadProfileToRAM(String prof) {
    if (xSemaphoreTake(spiAndRamMutex, portMAX_DELAY) == pdTRUE) {
        currentProfile = prof;

        if (xSemaphoreTake(prefsMutex, portMAX_DELAY) == pdTRUE) {
            prefs.putString("profile", prof);
            xSemaphoreGive(prefsMutex);
        }

        scheduleCount = 0;
        
        if (!sdInitialized) {
            xSemaphoreGive(spiAndRamMutex);
            Serial.println("Read aborted: SD card offline.");
            return;
        }

        File file = SD.open("/schedule_" + prof + ".txt");
        if (!file) {
            xSemaphoreGive(spiAndRamMutex);
            Serial.println("Profile configuration file not found on SD. Initiating empty cache.");
            return;
        }

        while (file.available() && scheduleCount < MAX_EVENTS) {
            String line = file.readStringUntil('\n');
            line.trim();
            if (line.length() == 0 || line[0] == '#') continue;

            int sep1 = line.indexOf(':');
            int sep2 = line.indexOf('=');
            if (sep1 > 0 && sep2 > sep1) {
                ramSchedule[scheduleCount].hour = line.substring(0, sep1).toInt();
                ramSchedule[scheduleCount].minute = line.substring(sep1 + 1, sep2).toInt();
                
                String remainder = line.substring(sep2 + 1);
                String fname = remainder;
                String label = "";
                int sep3 = remainder.indexOf('|');
                if (sep3 >= 0) {
                    fname = remainder.substring(0, sep3);
                    label = remainder.substring(sep3 + 1);
                }

                strncpy(ramSchedule[scheduleCount].filename, fname.c_str(), sizeof(ramSchedule[scheduleCount].filename) - 1);
                ramSchedule[scheduleCount].filename[sizeof(ramSchedule[scheduleCount].filename) - 1] = '\0'; 
                strncpy(ramSchedule[scheduleCount].label, label.c_str(), sizeof(ramSchedule[scheduleCount].label) - 1);
                ramSchedule[scheduleCount].label[sizeof(ramSchedule[scheduleCount].label) - 1] = '\0';
                ramSchedule[scheduleCount].enabled = true;
                scheduleCount++;
            }
        }
        file.close();
        xSemaphoreGive(spiAndRamMutex);
        Serial.printf("RAM Cache Updated -> %s Profile Loaded (%d events active)\n", prof.c_str(), scheduleCount);
    }
}

// ====================== AUDIO INTERFACE ======================
void audioInit() {
    audio.setPinout(PIN_I2S_BCLK, PIN_I2S_LRCLK, PIN_I2S_DOUT);
    audio.setVolumeSteps(100); 
    uint8_t initialVol = 80;
    if (xSemaphoreTake(prefsMutex, portMAX_DELAY) == pdTRUE) {
        initialVol = prefs.getUChar("volume", 80);
        xSemaphoreGive(prefsMutex);
    }
    audio.setVolume(initialVol);
}

void playAudioFile(const char* filename) {
    if (!sdInitialized) {
        Serial.println("Playback blocked: SD card offline.");
        return;
    }
    if (audio.isRunning()) {
        audio.stopSong();
    }
    
    char path[64];
    snprintf(path, sizeof(path), "/%s", filename);
    
    setHardwareMute(false); 
    vTaskDelay(pdMS_TO_TICKS(100)); 
    
    if (xSemaphoreTake(spiAndRamMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        audio.connecttoFS(SD, path);
        xSemaphoreGive(spiAndRamMutex);
    } else {
        Serial.println("CRITICAL: SPI Bus timed out. Playback aborted.");
        setHardwareMute(true); 
    }
}

void audio_eof_mp3(const char *info) {
    setHardwareMute(true); 
}

// ====================== TIME & NETWORK ENGINE ======================
void syncNTPtoRTC() {
    if (WiFi.status() == WL_CONNECTED) {
        configTime(19800, 0, "pool.ntp.org", "time.nist.gov"); // IST (UTC+5:30)
        struct tm timeinfo;
        if (getLocalTime(&timeinfo)) {
            if (rtcInitialized) {
                rtc.adjust(DateTime(timeinfo.tm_year + 1900, timeinfo.tm_mon + 1, timeinfo.tm_mday, 
                                    timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec));
                Serial.println("[Clock] Physical DS3231 synchronized with NTP server time.");
            }
        }
    }
}

void setupAP() {
    WiFi.softAP(AP_SSID, AP_PASS);
    dnsServer.start(53, "*", WiFi.softAPIP());
    apActive = true;
}

void connectToSTA() {
    String ssid, pass;
    if (xSemaphoreTake(prefsMutex, portMAX_DELAY) == pdTRUE) {
        ssid = prefs.getString("sta_ssid", "");
        pass = prefs.getString("sta_pass", "");
        xSemaphoreGive(prefsMutex);
    }

    if (ssid.length() > 0) {
        WiFi.mode(WIFI_AP_STA);
        setupAP();
        WiFi.begin(ssid.c_str(), pass.c_str());
        WiFi.setAutoReconnect(true); 
    } else {
        WiFi.mode(WIFI_AP);
        setupAP();
    }
}

void manageWiFi() {
    if (WiFi.status() == WL_CONNECTED) {
        if (!isConnected) {
            isConnected = true;
            apActive = false;
            dnsServer.stop();
            WiFi.mode(WIFI_STA); 
            syncNTPtoRTC();
            lastNtpSyncTime = millis();
            MDNS.begin(DEVICE_HOSTNAME);
        } else {
            if (millis() - lastNtpSyncTime >= NTP_SYNC_INTERVAL) {
                syncNTPtoRTC();
                lastNtpSyncTime = millis();
            }
        }
    } else {
        if (isConnected) { 
            isConnected = false;
            WiFi.mode(WIFI_AP_STA);
            setupAP(); 
        }
    }
}

// ====================== WEBPAGE HTML & CSS ======================
const char DASHBOARD_HTML[] PROGMEM = R"rawhtml(
<!DOCTYPE html>
<html lang="en">
<head>
    <meta charset="UTF-8">
    <meta name="viewport" content="width=device-width, initial-scale=1.0">
    <title>Automatic School Bell V1.0</title>
    <style>
        :root {
            --void: #070a12;
            --panel: #101726;
            --panel-2: #141d30;
            --edge: rgba(255,255,255,0.07);
            --edge-soft: rgba(255,255,255,0.04);
            --brass-1: #ffd47a;
            --brass-2: #c9862f;
            --brass-shadow: #4a3110;
            --teal: #2fe6b8;
            --teal-dim: rgba(47,230,184,0.16);
            --danger: #ff4d6d;
            --danger-dim: rgba(255,77,109,0.16);
            --text-hi: #f5f7fb;
            --text-mid: #93a0b8;
            --text-low: #57617a;
            --r-lg: 22px;
            --r-md: 16px;
            --r-sm: 11px;
            --font-display: -apple-system, "Segoe UI", "Helvetica Neue", system-ui, sans-serif;
            --font-mono: ui-monospace, "SF Mono", "Cascadia Mono", "Consolas", "Roboto Mono", monospace;
        }
        * { box-sizing: border-box; margin: 0; padding: 0; }
        html { scroll-behavior: smooth; }
        body {
            background:
                radial-gradient(circle at 15% -10%, rgba(47,230,184,0.10), transparent 55%),
                radial-gradient(circle at 90% 10%, rgba(255,212,122,0.08), transparent 45%),
                var(--void);
            color: var(--text-hi);
            font-family: var(--font-display);
            padding: 18px 16px 60px;
            min-height: 100vh;
            -webkit-font-smoothing: antialiased;
        }
        .container { max-width: 760px; margin: 0 auto; display: flex; flex-direction: column; gap: 18px; }

        :focus-visible { outline: 2px solid var(--teal); outline-offset: 2px; border-radius: 6px; }

        .panel {
            position: relative;
            background: linear-gradient(165deg, var(--panel-2), var(--panel));
            border: 1px solid var(--edge);
            border-radius: var(--r-lg);
            padding: 22px;
            box-shadow: 0 18px 40px -22px rgba(0,0,0,0.7), inset 0 1px 0 rgba(255,255,255,0.05);
            overflow: hidden;
        }
        .panel::before {
            content: "";
            position: absolute; top: 0; left: 0; right: 0; height: 1px;
            background: linear-gradient(90deg, transparent, rgba(255,255,255,0.35), transparent);
        }

        header { display: flex; flex-direction: column; gap: 16px; }
        .header-top { display: flex; justify-content: space-between; align-items: flex-start; gap: 12px; }
        .brand { display: flex; align-items: center; gap: 12px; }

        .brand-mark {
            width: 44px; height: 44px; border-radius: 50%; flex-shrink: 0;
            background: radial-gradient(circle at 32% 28%, #fff6df 0%, var(--brass-1) 35%, var(--brass-2) 78%, var(--brass-shadow) 100%);
            box-shadow: 0 2px 8px rgba(0,0,0,0.5), inset 0 1px 1px rgba(255,255,255,0.7);
            display: flex; align-items: center; justify-content: center;
            transform-origin: 50% 15%;
        }
        .brand-mark svg { width: 24px; height: 24px; color: #4a3110; }
        .brand-mark.ringing {
            animation: bell-swing 0.42s ease-in-out infinite;
            box-shadow: 0 2px 8px rgba(0,0,0,0.5), inset 0 1px 1px rgba(255,255,255,0.7), 0 0 22px rgba(255,212,122,0.65);
        }
        @keyframes bell-swing {
            0%   { transform: rotate(0deg); }
            15%  { transform: rotate(-16deg); }
            30%  { transform: rotate(13deg); }
            45%  { transform: rotate(-9deg); }
            60%  { transform: rotate(6deg); }
            75%  { transform: rotate(-3deg); }
            100% { transform: rotate(0deg); }
        }
        h1 { font-size: 19px; font-weight: 800; letter-spacing: 0.05em; }
        .subtitle { color: var(--text-mid); font-size: 12.5px; margin-top: 2px; letter-spacing: 0.02em; }

        .status-pill {
            display: inline-flex; align-items: center; gap: 7px;
            padding: 6px 12px; border-radius: 999px;
            background: var(--teal-dim); border: 1px solid rgba(47,230,184,0.3);
            font-size: 11px; font-weight: 700; letter-spacing: 0.08em; color: var(--teal);
            text-transform: uppercase; white-space: nowrap;
        }
        .status-dot { width: 7px; height: 7px; border-radius: 50%; background: var(--teal); box-shadow: 0 0 8px var(--teal); animation: pulse-dot 2s ease-in-out infinite; }

        .clock-badge {
            padding: 10px 16px;
            background: linear-gradient(160deg, rgba(255,255,255,0.06), rgba(255,255,255,0.015));
            border: 1px solid var(--edge);
            border-radius: var(--r-md);
            font-family: var(--font-mono);
            text-align: right;
            display: flex; flex-direction: column; gap: 2px;
        }
        #live-date { font-size: 10.5px; color: var(--text-mid); text-transform: uppercase; letter-spacing: 0.08em; }
        #live-clock { color: var(--text-hi); font-size: 20px; font-weight: 700; letter-spacing: 0.02em; text-shadow: 0 0 18px rgba(47,230,184,0.25); }
        .colon-blink { animation: blink-colon 1s steps(1) infinite; }

        #countdown-banner {
            display: none;
            align-items: center; gap: 14px;
            background: linear-gradient(135deg, rgba(255,212,122,0.14), rgba(255,212,122,0.04));
            border: 1px solid rgba(255,212,122,0.35);
            padding: 14px 16px; border-radius: var(--r-md);
        }
        .cb-ring { width: 36px; height: 36px; border-radius: 50%; border: 2px solid var(--brass-1); flex-shrink: 0; position: relative; display: flex; align-items: center; justify-content: center; color: var(--brass-1); }
        .cb-ring svg { width: 18px; height: 18px; }
        .cb-ring::after { content:""; position:absolute; inset:-2px; border-radius:50%; border:2px solid var(--brass-1); opacity:0.6; animation: ring-pulse 1.8s ease-out infinite; }
        .cb-text { font-size: 12.5px; color: var(--text-mid); line-height: 1.5; }
        .cb-text b { color: var(--text-hi); }
        #next-bell-countdown { font-family: var(--font-mono); color: var(--brass-1); font-weight: 700; }

        h2 {
            font-size: 12px; font-weight: 800; letter-spacing: 0.12em; text-transform: uppercase;
            color: var(--text-mid); margin-bottom: 18px; display: flex; align-items: center; justify-content: space-between;
        }
        h2 span.count { font-family: var(--font-mono); color: var(--teal); background: var(--teal-dim); padding: 2px 8px; border-radius: 999px; font-size: 11px; letter-spacing: 0; }

        .profile-tabs { display: flex; gap: 6px; margin-bottom: 16px; background: rgba(0,0,0,0.25); padding: 5px; border-radius: 14px; border: 1px solid var(--edge-soft); }
        .tab-btn {
            flex: 1; padding: 10px 8px; border-radius: 10px; border: none; background: transparent;
            color: var(--text-mid); font-weight: 700; font-size: 12.5px; letter-spacing: 0.03em; cursor: pointer;
            transition: background 0.25s ease, color 0.25s ease, box-shadow 0.25s ease; font-family: var(--font-display);
        }
        .tab-btn.active {
            background: linear-gradient(160deg, #3dffcf, var(--teal));
            color: #062a22; box-shadow: 0 4px 14px -4px rgba(47,230,184,0.6);
        }

        .action-row { display: flex; gap: 10px; flex-wrap: wrap; margin-bottom: 4px; }
        .btn {
            display: inline-flex; align-items: center; justify-content: center; gap: 8px;
            padding: 11px 18px; border-radius: 12px; font-weight: 700; font-size: 13px;
            border: none; cursor: pointer; font-family: var(--font-display);
            transition: transform 0.15s ease, box-shadow 0.15s ease, filter 0.15s ease;
        }
        .btn:active { transform: translateY(1px) scale(0.98); }
        .btn-ghost-warn { flex: 1; background: rgba(255,77,109,0.1); color: var(--danger); border: 1px solid rgba(255,77,109,0.3); }
        .btn-ghost-warn:hover { background: rgba(255,77,109,0.18); }
        .btn-ghost-brass { flex: 1; background: rgba(255,212,122,0.1); color: var(--brass-1); border: 1px solid rgba(255,212,122,0.3); }
        .btn-ghost-brass:hover { background: rgba(255,212,122,0.18); }
        .btn-submit { background: linear-gradient(160deg, #3dffcf, var(--teal)); color: #062a22; box-shadow: 0 6px 16px -6px rgba(47,230,184,0.55); }
        .btn-submit:hover { filter: brightness(1.06); }

        .slider-container { display: flex; align-items: center; gap: 16px; width: 100%; margin-top: 18px; }
        .slider-label { font-size: 12px; color: var(--text-mid); white-space: nowrap; font-weight: 600; }
        .vol-slider {
            flex-grow: 1; height: 6px; border-radius: 4px; outline: none; -webkit-appearance: none; cursor: pointer;
            background: linear-gradient(90deg, var(--teal) 80%, rgba(255,255,255,0.08) 80%);
        }
        .vol-slider::-webkit-slider-thumb {
            -webkit-appearance: none; width: 18px; height: 18px; border-radius: 50%;
            background: radial-gradient(circle at 32% 28%, #fff, var(--teal) 70%);
            box-shadow: 0 2px 8px rgba(0,0,0,0.5), 0 0 0 4px rgba(47,230,184,0.15);
            margin-top: -6px;
        }
        .vol-slider::-moz-range-thumb {
            width: 18px; height: 18px; border-radius: 50%; border: none;
            background: radial-gradient(circle at 32% 28%, #fff, var(--teal) 70%);
            box-shadow: 0 2px 8px rgba(0,0,0,0.5);
        }
        .vol-label { font-family: var(--font-mono); font-size: 14px; font-weight: 700; color: var(--teal); min-width: 42px; text-align: right; }

        .bell-stack { display: flex; flex-direction: column; gap: 10px; }
        .bell-card {
            display: flex; align-items: center; gap: 14px;
            background: linear-gradient(160deg, rgba(255,255,255,0.045), rgba(255,255,255,0.01));
            border: 1px solid var(--edge);
            border-left: 3px solid transparent;
            border-image: linear-gradient(180deg, var(--brass-1), var(--brass-2)) 1;
            border-radius: var(--r-sm);
            padding: 12px 14px;
            animation: card-in 0.4s ease backwards;
            transition: transform 0.18s ease, box-shadow 0.18s ease, background 0.18s ease;
        }
        .bell-card:hover { transform: translateX(3px); box-shadow: -6px 6px 22px -12px rgba(255,212,122,0.35); background: linear-gradient(160deg, rgba(255,255,255,0.07), rgba(255,255,255,0.015)); }
        .bell-dome {
            width: 36px; height: 36px; border-radius: 50%; flex-shrink: 0;
            background: radial-gradient(circle at 32% 28%, #fff6df 0%, var(--brass-1) 35%, var(--brass-2) 78%, var(--brass-shadow) 100%);
            box-shadow: 0 2px 6px rgba(0,0,0,0.45), inset 0 1px 1px rgba(255,255,255,0.6);
            display: flex; align-items: center; justify-content: center; color: #4a3110;
        }
        .bell-dome svg { width: 19px; height: 19px; }
        .bell-info { flex: 1; min-width: 0; }
        .bell-label { font-size: 13.5px; font-weight: 700; color: var(--text-hi); overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
        .bell-time { font-family: var(--font-mono); font-size: 15px; font-weight: 700; color: var(--teal); letter-spacing: 0.02em; margin-top: 1px; }
        .bell-file { font-size: 11.5px; color: var(--text-mid); margin-top: 2px; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
        .empty-state {
            text-align: center; padding: 28px 16px; color: var(--text-low); font-size: 13px;
            border: 1px dashed var(--edge); border-radius: var(--r-sm); background: rgba(255,255,255,0.015);
        }

        .icon-btn {
            width: 34px; height: 34px; border-radius: 10px; flex-shrink: 0;
            display: inline-flex; align-items: center; justify-content: center;
            border: 1px solid var(--edge); background: rgba(255,255,255,0.03); color: var(--text-mid);
            cursor: pointer; transition: all 0.15s ease;
        }
        .icon-btn svg { width: 16px; height: 16px; }
        .icon-btn:hover { color: var(--text-hi); background: rgba(255,255,255,0.08); }
        .icon-btn.danger:hover { color: var(--danger); background: var(--danger-dim); border-color: rgba(255,77,109,0.35); }
        .icon-btn.play:hover { color: var(--teal); background: var(--teal-dim); border-color: rgba(47,230,184,0.35); }

        .add-bell-form {
            display: flex; gap: 10px; margin-top: 16px; background: rgba(0,0,0,0.22);
            padding: 14px; border-radius: var(--r-md); flex-wrap: wrap; border: 1px solid var(--edge-soft);
        }
        .add-bell-form * { flex: 1; min-width: 130px; }
        .input-field, select {
            padding: 11px 14px; border-radius: 10px; border: 1px solid var(--edge);
            background-color: rgba(0,0,0,0.3); color: var(--text-hi); font-size: 13.5px; outline: none;
            font-family: var(--font-display); transition: border-color 0.15s ease;
        }
        .input-field:focus, select:focus { border-color: var(--teal); }

        .file-stack { display: flex; flex-direction: column; gap: 8px; }
        .file-item {
            display: flex; justify-content: space-between; align-items: center; gap: 12px;
            padding: 10px 12px; border-radius: var(--r-sm); background: rgba(255,255,255,0.02);
            border: 1px solid var(--edge-soft); transition: background 0.15s ease;
        }
        .file-item:hover { background: rgba(255,255,255,0.045); }
        .file-name-wrap { display: flex; align-items: center; gap: 10px; min-width: 0; }
        .file-dot { width: 8px; height: 8px; border-radius: 50%; background: var(--teal); box-shadow: 0 0 6px var(--teal); flex-shrink: 0; }
        .file-name { font-size: 13px; color: var(--text-hi); font-family: var(--font-mono); overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
        .file-actions { display: flex; gap: 6px; flex-shrink: 0; }
        .file-scroll { max-height: 220px; overflow-y: auto; padding-right: 2px; }
        .file-scroll::-webkit-scrollbar { width: 6px; }
        .file-scroll::-webkit-scrollbar-thumb { background: var(--edge); border-radius: 4px; }

        .storage-box { margin-bottom: 16px; background: rgba(0,0,0,0.22); padding: 14px; border-radius: var(--r-md); border: 1px solid var(--edge-soft); }
        .storage-head { display: flex; justify-content: space-between; font-size: 11.5px; color: var(--text-mid); margin-bottom: 8px; letter-spacing: 0.02em; }
        .storage-track { width: 100%; height: 8px; background: rgba(255,255,255,0.06); border-radius: 4px; overflow: hidden; }
        #storage-bar { width: 0%; height: 100%; background: linear-gradient(90deg, var(--teal), #3dffcf); transition: width 0.4s ease; box-shadow: 0 0 10px rgba(47,230,184,0.5); }

        .dropzone {
            display: flex; align-items: center; gap: 14px; padding: 14px 16px; border-radius: var(--r-md);
            border: 1.5px dashed var(--edge); background: rgba(255,255,255,0.02); cursor: pointer;
            transition: border-color 0.2s ease, background 0.2s ease, transform 0.15s ease;
        }
        .dropzone:hover, .dropzone.drag-over { border-color: var(--teal); background: var(--teal-dim); transform: translateY(-1px); }
        .dropzone input[type=file] { display: none; }
        .dz-icon {
            width: 40px; height: 40px; border-radius: 50%; flex-shrink: 0; display: flex; align-items: center; justify-content: center;
            background: rgba(47,230,184,0.12); color: var(--teal); transition: transform 0.2s ease;
        }
        .dropzone:hover .dz-icon { transform: translateY(-2px); }
        .dz-text { flex: 1; min-width: 0; }
        .dz-title { font-size: 13px; font-weight: 700; color: var(--text-hi); }
        .dz-sub { font-size: 11.5px; color: var(--text-mid); margin-top: 2px; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
        .dz-browse-chip {
            flex-shrink: 0; padding: 9px 16px; border-radius: 999px; font-size: 12px; font-weight: 700;
            background: linear-gradient(160deg, #3dffcf, var(--teal)); color: #062a22;
            box-shadow: 0 4px 12px -4px rgba(47,230,184,0.55); white-space: nowrap;
        }
        .dropzone:active .dz-browse-chip { transform: scale(0.96); }
        .upload-row { display: flex; gap: 10px; margin-top: 12px; }

        .modal {
            display: none; position: fixed; z-index: 1000; inset: 0;
            background-color: rgba(6,9,16,0.8); align-items: center; justify-content: center; backdrop-filter: blur(6px);
            animation: fade-in 0.2s ease;
        }
        .modal-content {
            background: linear-gradient(165deg, var(--panel-2), var(--panel));
            padding: 24px; border-radius: var(--r-lg); border: 1px solid var(--edge);
            max-width: 380px; width: 90%; box-shadow: 0 24px 60px -20px rgba(0,0,0,0.7);
            animation: modal-in 0.25s cubic-bezier(.2,.9,.3,1.2);
        }
        .modal-title { font-size: 14px; font-weight: 800; letter-spacing: 0.06em; text-transform: uppercase; color: var(--text-hi); margin-bottom: 14px; }
        .cal-nav { display: flex; justify-content: space-between; align-items: center; margin-bottom: 14px; }
        .cal-nav-btn {
            width: 32px; height: 32px; border-radius: 9px; border: 1px solid var(--edge); background: rgba(255,255,255,0.03);
            color: var(--text-mid); cursor: pointer; display: flex; align-items: center; justify-content: center;
        }
        .cal-nav-btn:hover { color: var(--text-hi); background: rgba(255,255,255,0.08); }
        #cal-month-title { font-size: 14.5px; color: var(--text-hi); font-weight: 700; font-family: var(--font-mono); }
        .calendar-grid { display: grid; grid-template-columns: repeat(7, 1fr); gap: 6px; }
        .cal-day-header { text-align: center; font-size: 10px; color: var(--text-low); font-weight: 700; padding-bottom: 4px; text-transform: uppercase; }
        .cal-day {
            aspect-ratio: 1; display: flex; align-items: center; justify-content: center; border-radius: 9px;
            background-color: rgba(255,255,255,0.03); color: var(--text-hi); font-size: 13px; font-weight: 600;
            cursor: pointer; border: 1px solid var(--edge-soft); transition: all 0.15s ease; font-family: var(--font-mono);
        }
        .cal-day:hover { border-color: var(--teal); }
        .cal-day.empty { background: transparent; border: none; cursor: default; }
        .cal-day.selected-holiday {
            background: linear-gradient(160deg, #ff7a92, var(--danger)); color: #2a0810; border-color: var(--danger);
            box-shadow: 0 0 12px rgba(255,77,109,0.5);
        }
        .modal-actions { display: flex; gap: 10px; margin-top: 20px; }
        .btn-cancel { flex: 1; background: rgba(255,255,255,0.06); color: var(--text-hi); }
        .btn-cancel:hover { background: rgba(255,255,255,0.1); }

        footer { text-align: center; font-size: 11px; color: var(--text-low); margin-top: 6px; letter-spacing: 0.04em; }

        @keyframes pulse-dot { 0%,100% { opacity: 1; } 50% { opacity: 0.35; } }
        @keyframes blink-colon { 0%,50% { opacity: 1; } 51%,100% { opacity: 0.15; } }
        @keyframes ring-pulse { 0% { transform: scale(1); opacity: 0.6; } 100% { transform: scale(1.6); opacity: 0; } }
        @keyframes card-in { from { opacity: 0; transform: translateY(6px); } to { opacity: 1; transform: translateY(0); } }
        @keyframes fade-in { from { opacity: 0; } to { opacity: 1; } }
        @keyframes modal-in { from { opacity: 0; transform: scale(0.94) translateY(8px); } to { opacity: 1; transform: scale(1) translateY(0); } }

        @media (prefers-reduced-motion: reduce) {
            *, *::before, *::after { animation-duration: 0.001ms !important; animation-iteration-count: 1 !important; transition-duration: 0.001ms !important; }
        }
        @media (max-width: 600px) {
            .add-bell-form { flex-direction: column; }
            .add-bell-form * { width: 100%; }
            .header-top { flex-direction: column; align-items: stretch; }
            .clock-badge { align-items: flex-end; }
        }
    </style>
</head>
<body>
    <div class="container">
        <header class="panel">
            <div class="header-top">
                <div class="brand">
                    <div class="brand-mark" id="brandBellMark">
                        <svg viewBox="0 0 24 24" fill="currentColor"><path d="M12 2a1 1 0 0 1 1 1v1.06A7.002 7.002 0 0 1 19 11v4.28l1.6 2.4a1 1 0 0 1-.83 1.56H4.23a1 1 0 0 1-.83-1.56L5 15.28V11a7.002 7.002 0 0 1 6-6.94V3a1 1 0 0 1 1-1zm0 19a2.5 2.5 0 0 1-2.45-2h4.9A2.5 2.5 0 0 1 12 21z"/></svg>
                    </div>
                    <div>
                        <h1>AUTOMATIC SCHOOL BELL</h1>
                        <div class="subtitle">V 1.0 &middot; Hardware Isolated Timing Controller</div>
                    </div>
                </div>
                <div class="clock-badge">
                    <div id="live-date">--</div>
                    <div id="live-clock">--:--:-- --</div>
                </div>
            </div>
            <div class="status-pill"><span class="status-dot"></span> System Online</div>
            <div id="countdown-banner">
                <div class="cb-ring"><svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M12 2a1 1 0 0 1 1 1v1.06A7.002 7.002 0 0 1 19 11v4.28l1.6 2.4a1 1 0 0 1-.83 1.56H4.23a1 1 0 0 1-.83-1.56L5 15.28V11a7.002 7.002 0 0 1 6-6.94V3a1 1 0 0 1 1-1z"/></svg></div>
                <div class="cb-text">
                    Next bell at <b><span id="next-bell-time">--:-- --</span></b> &middot; <span id="next-bell-name">--</span><br>
                    in <span id="next-bell-countdown">--:--:--</span>
                </div>
            </div>
        </header>

        <section class="panel">
            <h2>System Profile Workspace</h2>
            <div class="profile-tabs">
                <button class="tab-btn" id="tab-Summer" onclick="changeProfile('Summer')">Summer</button>
                <button class="tab-btn" id="tab-Winter" onclick="changeProfile('Winter')">Winter</button>
                <button class="tab-btn" id="tab-Exam" onclick="changeProfile('Exam')">Exam</button>
            </div>

            <div class="action-row">
                <button onclick="toggleMute()" class="btn btn-ghost-warn">Toggle Global Mute</button>
                <button onclick="openHolidayModal()" class="btn btn-ghost-brass">Set Holidays</button>
            </div>

            <div class="slider-container">
                <span class="slider-label">Output Vol</span>
                <input type="range" id="volRange" min="0" max="100" value="80" class="vol-slider">
                <span id="volValue" class="vol-label">80%</span>
            </div>
        </section>

        <section class="panel">
            <h2>Scheduled Bell Array <span class="count" id="profile-title">...</span></h2>
            <div class="bell-stack" id="bell-stack"></div>

            <div class="add-bell-form">
                <input type="text" id="newLabel" class="input-field" placeholder="Bell name (e.g. Prayer Bell)" maxlength="23">
                <input type="time" id="newTime" class="input-field" required>
                <select id="newFileSelect" class="input-field"></select>
                <button onclick="addBellEvent()" class="btn btn-submit" style="flex:0 0 auto; min-width:auto;">Add Bell</button>
            </div>
        </section>

        <section class="panel">
            <h2>Stored Audio Tracks</h2>
            <div class="file-scroll">
                <div class="file-stack" id="file-list"></div>
            </div>
        </section>

        <section class="panel">
            <h2>Upload Audio Stream</h2>
            <div class="storage-box">
                <div class="storage-head"><span>SD Card Storage</span><span id="storage-text">Reading...</span></div>
                <div class="storage-track"><div id="storage-bar"></div></div>
            </div>

            <form method="POST" action="/upload?key=%ADMIN_KEY%" enctype="multipart/form-data" id="uploadForm">
                <label class="dropzone" id="dropzone" for="audiofile">
                    <div class="dz-icon">
                        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" width="20" height="20"><path d="M12 16V4M7 9l5-5 5 5M4 20h16"/></svg>
                    </div>
                    <div class="dz-text">
                        <div class="dz-title" id="dzTitle">Choose an MP3 or drop it here</div>
                        <div class="dz-sub" id="dzSub">Max 3 MB per track</div>
                    </div>
                    <span class="dz-browse-chip">Browse Files</span>
                </label>
                <input type="file" name="audiofile" id="audiofile" accept=".mp3" required>
                <div class="upload-row">
                    <button type="submit" class="btn btn-submit" style="flex:1;">Upload Track</button>
                </div>
            </form>
        </section>

        <footer>Automatic School Bell V 1.0 &copy; 2026</footer>
    </div>

    <div id="holidayModal" class="modal">
        <div class="modal-content">
            <div class="modal-title">Set Calendar Holidays</div>
            <div class="cal-nav">
                <button class="cal-nav-btn" onclick="changeMonth(-1)" aria-label="Previous month">
                    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" width="16" height="16"><path d="M15 18l-6-6 6-6"/></svg>
                </button>
                <div id="cal-month-title">...</div>
                <button class="cal-nav-btn" onclick="changeMonth(1)" aria-label="Next month">
                    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round" width="16" height="16"><path d="M9 6l6 6-6 6"/></svg>
                </button>
            </div>
            <div class="calendar-grid" id="calendarGrid"></div>
            <div class="modal-actions">
                <button onclick="saveHolidays()" class="btn btn-submit" style="flex:1;">Save</button>
                <button onclick="closeHolidayModal()" class="btn btn-cancel" style="flex:1;">Cancel</button>
            </div>
        </div>
    </div>

    <script>
        const ADMIN_KEY = "%ADMIN_KEY%";
        const ICON_TRASH = '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M4 7h16M9 7V4h6v3M6 7l1 13a2 2 0 0 0 2 2h6a2 2 0 0 0 2-2l1-13"/></svg>';
        const ICON_PLAY = '<svg viewBox="0 0 24 24" fill="currentColor"><path d="M6 4l14 8-14 8V4z"/></svg>';

        const ICON_BELL_DEFAULT = '<svg viewBox="0 0 24 24" fill="currentColor"><path d="M12 2a1 1 0 0 1 1 1v1.06A7.002 7.002 0 0 1 19 11v4.28l1.6 2.4a1 1 0 0 1-.83 1.56H4.23a1 1 0 0 1-.83-1.56L5 15.28V11a7.002 7.002 0 0 1 6-6.94V3a1 1 0 0 1 1-1zm0 19a2.5 2.5 0 0 1-2.45-2h4.9A2.5 2.5 0 0 1 12 21z"/></svg>';
        const ICON_PRAYER = '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M12 3v6M9 4.5c0 3-1.5 4.5-3 6-1.5 1.5-2 3-2 5a1 1 0 0 0 1 1h1M15 4.5c0 3 1.5 4.5 3 6 1.5 1.5 2 3 2 5a1 1 0 0 1-1 1h-1M8 21v-3a4 4 0 0 1 8 0v3"/></svg>';
        const ICON_LUNCH = '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M6 2v7a2 2 0 0 0 2 2v11M6 2v9M9 2v9M17 2c-2 0-3 2-3 5s1 4 3 4v11"/></svg>';
        const ICON_SPORTS = '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><circle cx="12" cy="12" r="9"/><path d="M12 3v18M3.6 8.5h16.8M3.6 15.5h16.8"/></svg>';
        const ICON_PERIOD = '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M4 19.5A2.5 2.5 0 0 1 6.5 17H20"/><path d="M6.5 2H20v20H6.5A2.5 2.5 0 0 1 4 19.5v-15A2.5 2.5 0 0 1 6.5 2z"/></svg>';
        const ICON_EXAM = '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M16 3l5 5-9.5 9.5L6 19l1.5-5.5L16 3z"/><path d="M4 21h16"/></svg>';
        const ICON_HOME = '<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M3 11l9-8 9 8"/><path d="M5 10v10h14V10"/><path d="M9 20v-6h6v6"/></svg>';

        function getIconForLabel(label) {
            const l = (label || '').toLowerCase();
            if (/prayer|assembly|anthem/.test(l)) return ICON_PRAYER;
            if (/lunch|break|recess|snack/.test(l)) return ICON_LUNCH;
            if (/sport|game|pt|physical|play/.test(l)) return ICON_SPORTS;
            if (/exam|test/.test(l)) return ICON_EXAM;
            if (/dispersal|home|closing|leave|final/.test(l)) return ICON_HOME;
            if (/period|class|p\d/.test(l)) return ICON_PERIOD;
            return ICON_BELL_DEFAULT;
        }

        let availableAudioFiles = [];
        let activeScheduleEvents = [];
        let localSystemTime = null;

        let tempHolidayMask = 0;
        let activeHolidayMonth = 0;
        let activeHolidayYear = 2026;

        function initDashboard() {
            startLocalClock();
            startBellStatusPoll();
            fetchVolumeState();
            fetchStorageInfo();
            refreshSDCardFiles().then(() => { fetchActiveSchedule(); });

            const volEl = document.getElementById('volRange');
            volEl.addEventListener('change', (e) => {
                fetch(`/api/set-volume?val=${e.target.value}&key=${ADMIN_KEY}`);
            });
            volEl.addEventListener('input', (e) => {
                document.getElementById('volValue').innerText = e.target.value + '%';
                e.target.style.background = `linear-gradient(90deg, var(--teal) ${e.target.value}%, rgba(255,255,255,0.08) ${e.target.value}%)`;
            });

            const fileInput = document.getElementById('audiofile');
            const dropzone = document.getElementById('dropzone');
            fileInput.addEventListener('change', () => {
                if (fileInput.files.length > 0) {
                    document.getElementById('dzTitle').innerText = fileInput.files[0].name;
                    document.getElementById('dzSub').innerText = 'Ready to upload — tap Upload Track';
                }
            });
            ['dragenter','dragover'].forEach(evt => dropzone.addEventListener(evt, (e) => { e.preventDefault(); dropzone.classList.add('drag-over'); }));
            ['dragleave','drop'].forEach(evt => dropzone.addEventListener(evt, (e) => { e.preventDefault(); dropzone.classList.remove('drag-over'); }));
            dropzone.addEventListener('drop', (e) => {
                if (e.dataTransfer.files.length > 0) {
                    fileInput.files = e.dataTransfer.files;
                    fileInput.dispatchEvent(new Event('change'));
                }
            });
        }

        function startBellStatusPoll() {
            setInterval(() => {
                fetch('/api/bell-status').then(r => r.json()).then(data => {
                    const mark = document.getElementById('brandBellMark');
                    if (data.playing || data.preBell) {
                        mark.classList.add('ringing');
                    } else {
                        mark.classList.remove('ringing');
                    }
                }).catch(() => {});
            }, 1000);
        }

        function startLocalClock() {
            setInterval(() => {
                if (localSystemTime) {
                    localSystemTime.setSeconds(localSystemTime.getSeconds() + 1);
                    renderTime();
                    updateCountdown();
                }
            }, 1000);
            setInterval(syncTimeWithServer, 15000);
            syncTimeWithServer();
        }

        function syncTimeWithServer() {
            fetch('/time').then(r => r.json()).then(data => {
                localSystemTime = new Date(data.yr, data.mo - 1, data.d, data.h, data.m, data.s);
                renderTime();
                updateCountdown();
            });
        }

        function renderTime() {
            if (!localSystemTime) return;
            let hours = localSystemTime.getHours();
            const minutes = String(localSystemTime.getMinutes()).padStart(2, '0');
            const seconds = String(localSystemTime.getSeconds()).padStart(2, '0');
            const ampm = hours >= 12 ? 'PM' : 'AM';
            hours = hours % 12; hours = hours ? hours : 12;
            document.getElementById('live-clock').innerHTML =
                String(hours).padStart(2, '0') + '<span class="colon-blink">:</span>' + minutes + '<span class="colon-blink">:</span>' + seconds + ' ' + ampm;

            const days = ["Sunday","Monday","Tuesday","Wednesday","Thursday","Friday","Saturday"];
            const months = ["Jan","Feb","Mar","Apr","May","Jun","Jul","Aug","Sep","Oct","Nov","Dec"];
            document.getElementById('live-date').innerText =
                `${days[localSystemTime.getDay()]}, ${months[localSystemTime.getMonth()]} ${String(localSystemTime.getDate()).padStart(2,'0')}, ${localSystemTime.getFullYear()}`;
        }

        function updateCountdown() {
            if (!localSystemTime || activeScheduleEvents.length === 0) {
                document.getElementById('countdown-banner').style.display = 'none';
                return;
            }
            const nowInSeconds = (localSystemTime.getHours() * 3600) + (localSystemTime.getMinutes() * 60) + localSystemTime.getSeconds();
            let closestEvent = null, minDiffSeconds = Infinity;
            activeScheduleEvents.forEach(e => {
                let diff = (e.hour * 3600 + e.minute * 60) - nowInSeconds;
                if (diff <= 0) diff += 24 * 3600;
                if (diff < minDiffSeconds) { minDiffSeconds = diff; closestEvent = e; }
            });
            if (closestEvent) {
                document.getElementById('countdown-banner').style.display = 'flex';
                let evHr = closestEvent.hour;
                const ampm = evHr >= 12 ? 'PM' : 'AM';
                evHr = evHr % 12; evHr = evHr ? evHr : 12;
                document.getElementById('next-bell-time').innerText = String(evHr).padStart(2,'0') + ':' + String(closestEvent.minute).padStart(2,'0') + ' ' + ampm;
                const h = Math.floor(minDiffSeconds/3600), m = Math.floor((minDiffSeconds%3600)/60), s = minDiffSeconds%60;
                document.getElementById('next-bell-countdown').innerText = String(h).padStart(2,'0')+':'+String(m).padStart(2,'0')+':'+String(s).padStart(2,'0');
                document.getElementById('next-bell-name').innerText = closestEvent.label && closestEvent.label.length ? closestEvent.label : closestEvent.file;
            } else {
                document.getElementById('countdown-banner').style.display = 'none';
            }
        }

        function openHolidayModal() {
            if (!localSystemTime) { alert("Clock not synchronized. Please wait."); return; }
            if (!activeHolidayMonth) {
                activeHolidayMonth = localSystemTime.getMonth() + 1;
                activeHolidayYear = localSystemTime.getFullYear();
            }
            fetch(`/api/get-holidays?month=${activeHolidayMonth}`).then(r => r.json()).then(data => {
                tempHolidayMask = data.mask;
                renderCalendarGrid();
                document.getElementById('holidayModal').style.display = 'flex';
            });
        }
        function closeHolidayModal() { document.getElementById('holidayModal').style.display = 'none'; }
        function changeMonth(offset) {
            activeHolidayMonth += offset;
            if (activeHolidayMonth > 12) { activeHolidayMonth = 1; activeHolidayYear++; }
            else if (activeHolidayMonth < 1) { activeHolidayMonth = 12; activeHolidayYear--; }
            openHolidayModal();
        }

        function renderCalendarGrid() {
            const grid = document.getElementById('calendarGrid');
            grid.innerHTML = '';
            const months = ["January","February","March","April","May","June","July","August","September","October","November","December"];
            document.getElementById('cal-month-title').innerText = `${months[activeHolidayMonth - 1]} ${activeHolidayYear}`;
            ["Su","Mo","Tu","We","Th","Fr","Sa"].forEach(day => {
                let div = document.createElement('div'); div.className = 'cal-day-header'; div.innerText = day; grid.appendChild(div);
            });
            const firstDayIndex = new Date(activeHolidayYear, activeHolidayMonth - 1, 1).getDay();
            const totalDays = new Date(activeHolidayYear, activeHolidayMonth, 0).getDate();
            for (let i = 0; i < firstDayIndex; i++) {
                let e = document.createElement('div'); e.className = 'cal-day empty'; grid.appendChild(e);
            }
            for (let d = 1; d <= totalDays; d++) {
                let dayBtn = document.createElement('div'); dayBtn.className = 'cal-day'; dayBtn.innerText = d;
                const bitPosition = d - 1;
                if ((tempHolidayMask & (1 << bitPosition)) !== 0) dayBtn.classList.add('selected-holiday');
                dayBtn.onclick = () => {
                    if ((tempHolidayMask & (1 << bitPosition)) !== 0) {
                        tempHolidayMask &= ~(1 << bitPosition); dayBtn.classList.remove('selected-holiday');
                    } else {
                        tempHolidayMask |= (1 << bitPosition); dayBtn.classList.add('selected-holiday');
                    }
                };
                grid.appendChild(dayBtn);
            }
        }

        function saveHolidays() {
            const unsignedMask = tempHolidayMask >>> 0;
            fetch(`/api/save-holidays?mask=${unsignedMask}&month=${activeHolidayMonth}&year=${activeHolidayYear}&key=${ADMIN_KEY}`, { method: 'POST' })
                .then(r => {
                    if (r.ok) { closeHolidayModal(); fetchActiveSchedule(); }
                    else alert("Authorization failed. Key invalid.");
                });
        }

        function fetchStorageInfo() {
            fetch('/api/storage-info').then(r => r.json()).then(data => {
                if (data.offline) {
                    document.getElementById('storage-text').innerText = "SD Card OFFLINE";
                    document.getElementById('storage-bar').style.width = '0%';
                    return;
                }
                const totalMB = (data.total / (1024*1024)).toFixed(1);
                const usedMB = (data.used / (1024*1024)).toFixed(1);
                const pct = ((data.used / data.total) * 100).toFixed(1);
                document.getElementById('storage-text').innerText = `${usedMB} / ${totalMB} MB (${pct}%)`;
                document.getElementById('storage-bar').style.width = pct + '%';
            }).catch(() => { document.getElementById('storage-text').innerText = "Unreadable"; });
        }

        function fetchVolumeState() {
            fetch('/get-volume').then(r => r.text()).then(v => {
                const volEl = document.getElementById('volRange');
                volEl.value = v;
                document.getElementById('volValue').innerText = v + '%';
                volEl.style.background = `linear-gradient(90deg, var(--teal) ${v}%, rgba(255,255,255,0.08) ${v}%)`;
            });
        }

        function refreshSDCardFiles() {
            return fetch('/api/list-files').then(r => r.json()).then(files => {
                const fileList = document.getElementById('file-list');
                if (files.offline) {
                    fileList.innerHTML = '<div class="empty-state">SD card unmounted — insert a card to load tracks.</div>';
                    return;
                }
                availableAudioFiles = files;
                const select = document.getElementById('newFileSelect');
                select.innerHTML = files.length === 0 ? '<option value="">No MP3 files on SD</option>' : '';
                files.forEach(f => {
                    let opt = document.createElement('option'); opt.value = f; opt.innerText = f; select.appendChild(opt);
                });

                fileList.innerHTML = '';
                if (files.length === 0) {
                    fileList.innerHTML = '<div class="empty-state">No audio tracks loaded yet.</div>';
                    return;
                }
                files.forEach(f => {
                    const row = document.createElement('div');
                    row.className = 'file-item';
                    row.innerHTML = `
                        <div class="file-name-wrap"><span class="file-dot"></span><span class="file-name">${f}</span></div>
                        <div class="file-actions">
                            <button class="icon-btn play" onclick="playAudioFile('${f}')" aria-label="Play">${ICON_PLAY}</button>
                            <button class="icon-btn danger" onclick="deleteAudioFile('${f}')" aria-label="Delete">${ICON_TRASH}</button>
                        </div>`;
                    fileList.appendChild(row);
                });
            });
        }

        function playAudioFile(filename) {
            fetch(`/api/play-file?file=${filename}&key=${ADMIN_KEY}`, {method: 'POST'}).then(r => { if(!r.ok) alert("Play error."); });
        }

        function deleteAudioFile(filename) {
            if(!confirm(`Permanently delete "${filename}" from SD storage?`)) return;
            fetch(`/api/delete-file?file=${filename}&key=${ADMIN_KEY}`, {method: 'POST'}).then(r => {
                if (r.ok) { refreshSDCardFiles().then(() => { fetchActiveSchedule(); fetchStorageInfo(); }); }
                else alert('Operation denied.');
            });
        }

        function fetchActiveSchedule() {
            fetch('/api/get-schedule').then(r => r.json()).then(data => {
                document.getElementById('profile-title').innerText = data.profile;
                document.querySelectorAll('.tab-btn').forEach(b => b.classList.remove('active'));
                const activeTab = document.getElementById('tab-' + data.profile);
                if (activeTab) activeTab.classList.add('active');

                const stack = document.getElementById('bell-stack');
                stack.innerHTML = '';
                activeScheduleEvents = data.events;
                updateCountdown();

                if (data.events.length === 0) {
                    stack.innerHTML = '<div class="empty-state">No bells programmed in this profile yet — add one below.</div>';
                    return;
                }
                data.events.forEach((e, idx) => {
                    let hours24 = e.hour;
                    const ampm = hours24 >= 12 ? 'PM' : 'AM';
                    let hours12 = hours24 % 12; hours12 = hours12 ? hours12 : 12;
                    const displayTime = String(hours12).padStart(2,'0') + ':' + String(e.minute).padStart(2,'0') + ' ' + ampm;
                    const displayLabel = e.label && e.label.length ? e.label : 'Bell';

                    const card = document.createElement('div');
                    card.className = 'bell-card';
                    card.style.animationDelay = (idx * 40) + 'ms';
                    card.innerHTML = `
                        <div class="bell-dome">${getIconForLabel(e.label)}</div>
                        <div class="bell-info">
                            <div class="bell-label">${displayLabel}</div>
                            <div class="bell-time">${displayTime}</div>
                            <div class="bell-file">${e.file}</div>
                        </div>
                        <button class="icon-btn danger" onclick="deleteBellEvent(${e.index})" aria-label="Remove bell">${ICON_TRASH}</button>`;
                    stack.appendChild(card);
                });
            });
        }

        function changeProfile(profileName) {
            fetch(`/api/change-profile?name=${profileName}&key=${ADMIN_KEY}`, {method: 'POST'}).then(() => fetchActiveSchedule());
        }

        function addBellEvent() {
            const timeVal = document.getElementById('newTime').value;
            const fileVal = document.getElementById('newFileSelect').value;
            const labelVal = document.getElementById('newLabel').value || 'Bell';
            if(!timeVal || !fileVal) return alert('Pick a time and a track first.');
            const [hour, minute] = timeVal.split(':');
            fetch(`/api/add-bell?hour=${hour}&minute=${minute}&file=${fileVal}&label=${encodeURIComponent(labelVal)}&key=${ADMIN_KEY}`, {method: 'POST'})
                .then(r => {
                    if(r.ok) { document.getElementById('newLabel').value = ''; fetchActiveSchedule(); }
                    else alert('Failed: limit reached or unauthorized.');
                });
        }

        function deleteBellEvent(index) {
            if(!confirm('Remove this bell permanently?')) return;
            fetch(`/api/delete-bell?index=${index}&key=${ADMIN_KEY}`, {method: 'POST'}).then(r => { if(r.ok) fetchActiveSchedule(); });
        }

        function toggleMute() {
            fetch(`/api/toggle-mute?key=${ADMIN_KEY}`, {method: 'POST'}).then(() => alert('Global mute toggled.'));
        }

        window.onload = initDashboard;
    </script>
</body>
</html>
)rawhtml";

const char PORTAL_HTML[] PROGMEM = R"rawhtml(
<!DOCTYPE html>
<html lang="en">
<head>
    <meta charset="UTF-8">
    <meta name="viewport" content="width=device-width, initial-scale=1.0">
    <title>Automatic School Bell Provisioning</title>
    <style>
        :root {
            --void: #070a12; --panel: #101726; --panel-2: #141d30; --edge: rgba(255,255,255,0.07);
            --brass-1: #ffd47a; --brass-2: #c9862f; --brass-shadow: #4a3110;
            --teal: #2fe6b8; --text-hi: #f5f7fb; --text-mid: #93a0b8;
            --font-display: -apple-system, "Segoe UI", system-ui, sans-serif;
        }
        * { box-sizing: border-box; margin: 0; padding: 0; }
        body {
            background: radial-gradient(circle at 20% -10%, rgba(47,230,184,0.10), transparent 55%), var(--void);
            color: var(--text-hi); font-family: var(--font-display); padding: 24px;
            display: flex; align-items: center; min-height: 100vh;
        }
        .container {
            max-width: 420px; margin: 0 auto; width: 100%;
            background: linear-gradient(165deg, var(--panel-2), var(--panel));
            border: 1px solid var(--edge); padding: 28px; border-radius: 22px;
            box-shadow: 0 18px 40px -20px rgba(0,0,0,0.7);
        }
        .brand-mark {
            width: 44px; height: 44px; border-radius: 50%; margin-bottom: 14px;
            background: radial-gradient(circle at 32% 28%, #fff6df 0%, var(--brass-1) 35%, var(--brass-2) 78%, var(--brass-shadow) 100%);
            box-shadow: 0 2px 8px rgba(0,0,0,0.5), inset 0 1px 1px rgba(255,255,255,0.7);
            display: flex; align-items: center; justify-content: center; color: #4a3110;
        }
        .brand-mark svg { width: 22px; height: 22px; }
        h2 { font-size: 18px; font-weight: 800; letter-spacing: 0.02em; }
        .sub { color: var(--text-mid); font-size: 13px; margin-top: 6px; line-height: 1.5; }
        form { display: flex; flex-direction: column; gap: 12px; margin-top: 20px; }
        .input-field {
            padding: 12px 14px; border-radius: 12px; border: 1px solid var(--edge);
            background: rgba(0,0,0,0.3); color: white; font-size: 14px; outline: none;
            font-family: var(--font-display); transition: border-color 0.15s ease;
        }
        .input-field:focus { border-color: var(--teal); }
        .btn {
            padding: 13px; border-radius: 12px; border: none; font-weight: 700; cursor: pointer;
            background: linear-gradient(160deg, #3dffcf, var(--teal)); color: #062a22;
            box-shadow: 0 6px 16px -6px rgba(47,230,184,0.55); font-size: 14px;
        }
        .btn:hover { filter: brightness(1.06); }
    </style>
</head>
<body>
    <div class="container">
        <div class="brand-mark"><svg viewBox="0 0 24 24" fill="currentColor"><path d="M12 2a1 1 0 0 1 1 1v1.06A7.002 7.002 0 0 1 19 11v4.28l1.6 2.4a1 1 0 0 1-.83 1.56H4.23a1 1 0 0 1-.83-1.56L5 15.28V11a7.002 7.002 0 0 1 6-6.94V3a1 1 0 0 1 1-1zm0 19a2.5 2.5 0 0 1-2.45-2h4.9A2.5 2.5 0 0 1 12 21z"/></svg></div>
        <h2>Network Provisioning</h2>
        <div class="sub">Connect Automatic School Bell V 1.0 to your Wi-Fi network to enable the full dashboard.</div>
        <form action="/save-wifi" method="POST">
            <input type="text" name="ssid" placeholder="Wi-Fi network name" class="input-field" required>
            <input type="password" name="pass" placeholder="Wi-Fi password" class="input-field">
            <input type="password" name="key" placeholder="Admin key" class="input-field" required>
            <button type="submit" class="btn">Connect</button>
        </form>
    </div>
</body>
</html>
)rawhtml";

// ====================== DYNAMIC TEMPLATE PROCESSOR ======================
String htmlProcessor(const String& var) {
    if (var == "ADMIN_KEY") {
        return String(ADMIN_KEY);
    }
    return String();
}

// ====================== WEB SERVER APPLICATION INTERFACES ======================
void setupWebServer() {
    server.on("/", HTTP_GET, [](AsyncWebServerRequest *request){
        if (WiFi.status() == WL_CONNECTED) {
            request->send_P(200, "text/html", DASHBOARD_HTML, htmlProcessor);
        } else {
            request->send_P(200, "text/html", PORTAL_HTML, htmlProcessor);
        }
    });

    // Upgraded Endpoint: Outputs full structural JSON schema reflecting exact physical system values
    server.on("/time", HTTP_GET, [](AsyncWebServerRequest *request){
        time_t timeNow;
        struct tm timeinfo;
        time(&timeNow);
        localtime_r(&timeNow, &timeinfo);
        
        char timeBuffer[128];
        snprintf(timeBuffer, sizeof(timeBuffer), 
                 "{\"yr\":%d,\"mo\":%d,\"d\":%d,\"h\":%d,\"m\":%d,\"s\":%d,\"w\":%d}", 
                 timeinfo.tm_year + 1900, timeinfo.tm_mon + 1, timeinfo.tm_mday,
                 timeinfo.tm_hour, timeinfo.tm_min, timeinfo.tm_sec, timeinfo.tm_wday);
        request->send(200, "application/json", timeBuffer);
    });

    server.on("/get-volume", HTTP_GET, [](AsyncWebServerRequest *request){
        uint8_t currentVol = 80;
        if (xSemaphoreTake(prefsMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            currentVol = prefs.getUChar("volume", 80);
            xSemaphoreGive(prefsMutex);
        }
        request->send(200, "text/plain", String(currentVol));
    });

    server.on("/api/set-volume", HTTP_GET, [](AsyncWebServerRequest *request){
        if (!requestIsAuthorized(request)) { request->send(401, "text/plain", "Unauthorized"); return; }
        if (request->hasParam("val")) {
            int targetVol = request->getParam("val")->value().toInt();
            targetVol = constrain(targetVol, 0, 100);
            if (xSemaphoreTake(prefsMutex, portMAX_DELAY) == pdTRUE) {
                prefs.putUChar("volume", targetVol);
                xSemaphoreGive(prefsMutex);
            }
            audio.setVolume(targetVol);
            request->send(200, "text/plain", "OK");
        } else {
            request->send(400, "text/plain", "Bad Request");
        }
    });
    
    server.on("/api/toggle-mute", HTTP_POST, [](AsyncWebServerRequest *request){
        if (!requestIsAuthorized(request)) { request->send(401, "text/plain", "Unauthorized"); return; }
        setSystemMute(!systemMuted);
        request->send(200, "text/plain", "Muted Toggled");
    });

    // Lightweight status feed the dashboard polls once a second to decide
    // whether to animate the header bell icon (rings during the 3-second
    // pre-bell warning window and for the duration of actual playback).
    server.on("/api/bell-status", HTTP_GET, [](AsyncWebServerRequest *request){
        bool playing = false;
        if (xSemaphoreTake(spiAndRamMutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            playing = audio.isRunning();
            xSemaphoreGive(spiAndRamMutex);
        }
        char buf[64];
        snprintf(buf, sizeof(buf), "{\"playing\":%s,\"preBell\":%s}",
                 playing ? "true" : "false", preBellActive ? "true" : "false");
        request->send(200, "application/json", buf);
    });
    
    server.on("/api/list-files", HTTP_GET, [](AsyncWebServerRequest *request){
        if (!sdInitialized) {
            request->send(200, "application/json", "{\"offline\":true}");
            return;
        }
        if (xSemaphoreTake(spiAndRamMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
            File root = SD.open("/");
            String jsonOutput = "[";
            jsonOutput.reserve(1024); // Optimization: Prevent Heap Fragmentation on long lists
            
            File file = root.openNextFile();
            bool entryLogged = false;

            while (file) {
                String fileName = String(file.name());
                if (!file.isDirectory() && (fileName.endsWith(".mp3") || fileName.endsWith(".MP3"))) {
                    if (entryLogged) jsonOutput += ",";
                    jsonOutput += "\"" + fileName + "\"";
                    entryLogged = true;
                }
                file.close(); 
                file = root.openNextFile();
            }
            root.close();
            jsonOutput += "]";
            xSemaphoreGive(spiAndRamMutex);
            request->send(200, "application/json", jsonOutput);
        } else {
            request->send(503, "text/plain", "Storage Engine Busy");
        }
    });

    server.on("/api/play-file", HTTP_POST, [](AsyncWebServerRequest *request){
        if (!requestIsAuthorized(request)) { request->send(401, "text/plain", "Unauthorized"); return; }
        if (!sdInitialized) { request->send(503, "text/plain", "SD Card Offline"); return; }
        if (request->hasParam("file")) {
            String f = sanitizeFilename(request->getParam("file")->value());
            playAudioFile(f.c_str());
            request->send(200, "text/plain", "OK");
        } else {
            request->send(400, "text/plain", "Parameters Missing");
        }
    });

    server.on("/api/storage-info", HTTP_GET, [](AsyncWebServerRequest *request){
        if (!sdInitialized) {
            request->send(200, "application/json", "{\"offline\":true}");
            return;
        }
        if (xSemaphoreTake(spiAndRamMutex, pdMS_TO_TICKS(150)) == pdTRUE) {
            uint64_t total = SD.totalBytes();
            uint64_t used = SD.usedBytes();
            xSemaphoreGive(spiAndRamMutex);
            String json = "{\"total\":" + String(total) + ",\"used\":" + String(used) + "}";
            request->send(200, "application/json", json);
        } else {
            request->send(503, "text/plain", "Storage Engine Busy");
        }
    });

    server.on("/api/delete-file", HTTP_POST, [](AsyncWebServerRequest *request){
        if (!requestIsAuthorized(request)) { request->send(401, "text/plain", "Unauthorized"); return; }
        if (!sdInitialized) { request->send(503, "text/plain", "SD Card Offline"); return; }
        if (request->hasParam("file")) {
            String f = request->getParam("file")->value();
            f = sanitizeFilename(f); 

            if (f.endsWith(".mp3") || f.endsWith(".MP3")) {
                if (xSemaphoreTake(spiAndRamMutex, portMAX_DELAY) == pdTRUE) {
                    bool deleted = SD.remove("/" + f);
                    xSemaphoreGive(spiAndRamMutex);
                    if (deleted) {
                        request->send(200, "text/plain", "OK");
                    } else {
                        request->send(404, "text/plain", "Target File Missing");
                    }
                } else {
                    request->send(503, "text/plain", "Storage Bus Busy");
                }
            } else {
                request->send(403, "text/plain", "Protected filetype error!");
            }
        } else {
            request->send(400, "text/plain", "Parameters Missing");
        }
    });

    // JSON now includes each event's user-chosen "label" (e.g. "Prayer Bell",
    // "Period 1") alongside the raw filename, so the dashboard can show a
    // friendly name and pick a matching icon instead of just the mp3 name.
    server.on("/api/get-schedule", HTTP_GET, [](AsyncWebServerRequest *request){
        String jsonOutput = "{\"profile\":\"" + currentProfile + "\",\"events\":[";
        jsonOutput.reserve(2560); // Optimization: Reserve buffer memory upfront
        
        if (xSemaphoreTake(spiAndRamMutex, pdMS_TO_TICKS(200)) == pdTRUE) {
            for (uint8_t i = 0; i < scheduleCount; i++) {
                if (i > 0) jsonOutput += ",";
                jsonOutput += "{\"index\":" + String(i) + 
                             ",\"hour\":" + String(ramSchedule[i].hour) + 
                             ",\"minute\":" + String(ramSchedule[i].minute) + 
                             ",\"file\":\"" + String(ramSchedule[i].filename) + "\"" +
                             ",\"label\":\"" + String(ramSchedule[i].label) + "\"}";
            }
            xSemaphoreGive(spiAndRamMutex);
        }
        jsonOutput += "]}";
        request->send(200, "application/json", jsonOutput);
    });

    server.on("/api/change-profile", HTTP_POST, [](AsyncWebServerRequest *request){
        if (!requestIsAuthorized(request)) { request->send(401, "text/plain", "Unauthorized"); return; }
        if (request->hasParam("name")) {
            String targetProfile = request->getParam("name")->value();
            if (targetProfile == "Summer" || targetProfile == "Winter" || targetProfile == "Exam") {
                loadProfileToRAM(targetProfile);
                request->send(200, "text/plain", "OK");
                return;
            }
        }
        request->send(400, "text/plain", "Invalid Request");
    });

    // Accepts an optional "label" param so each bell can carry a human name
    // ("Prayer Bell", "Period 1", "Lunch Break", ...); defaults to "Bell".
    server.on("/api/add-bell", HTTP_POST, [](AsyncWebServerRequest *request){
        if (!requestIsAuthorized(request)) { request->send(401, "text/plain", "Unauthorized"); return; }
        if (request->hasParam("hour") && request->hasParam("minute") && request->hasParam("file")) {
            uint8_t hr = request->getParam("hour")->value().toInt();
            uint8_t mn = request->getParam("minute")->value().toInt();
            String f = sanitizeFilename(request->getParam("file")->value());
            String lbl = request->hasParam("label") ? sanitizeLabel(request->getParam("label")->value()) : String("Bell");

            if (xSemaphoreTake(spiAndRamMutex, portMAX_DELAY) == pdTRUE) {
                if (scheduleCount < MAX_EVENTS) {
                    ramSchedule[scheduleCount].hour = hr;
                    ramSchedule[scheduleCount].minute = mn;
                    strncpy(ramSchedule[scheduleCount].filename, f.c_str(), sizeof(ramSchedule[scheduleCount].filename) - 1);
                    ramSchedule[scheduleCount].filename[sizeof(ramSchedule[scheduleCount].filename) - 1] = '\0';
                    strncpy(ramSchedule[scheduleCount].label, lbl.c_str(), sizeof(ramSchedule[scheduleCount].label) - 1);
                    ramSchedule[scheduleCount].label[sizeof(ramSchedule[scheduleCount].label) - 1] = '\0';
                    ramSchedule[scheduleCount].enabled = true;
                    scheduleCount++;
                    
                    saveRAMToProfileFile(currentProfile);
                    xSemaphoreGive(spiAndRamMutex);
                    request->send(200, "text/plain", "OK");
                } else {
                    xSemaphoreGive(spiAndRamMutex);
                    request->send(429, "text/plain", "Cache Limit Reached");
                }
            }
        } else {
            request->send(400, "text/plain", "Missing Parameters");
        }
    });

    server.on("/api/delete-bell", HTTP_POST, [](AsyncWebServerRequest *request){
        if (!requestIsAuthorized(request)) { request->send(401, "text/plain", "Unauthorized"); return; }
        if (request->hasParam("index")) {
            uint8_t indexTarget = request->getParam("index")->value().toInt();
            
            if (xSemaphoreTake(spiAndRamMutex, portMAX_DELAY) == pdTRUE) {
                if (indexTarget < scheduleCount) {
                    for (uint8_t i = indexTarget; i < scheduleCount - 1; i++) {
                        ramSchedule[i] = ramSchedule[i + 1];
                    }
                    scheduleCount--;
                    
                    saveRAMToProfileFile(currentProfile);
                    xSemaphoreGive(spiAndRamMutex);
                    request->send(200, "text/plain", "OK");
                    return;
                }
                xSemaphoreGive(spiAndRamMutex);
            }
        }
        request->send(400, "text/plain", "Index Error Processing");
    });

    server.on("/save-wifi", HTTP_POST, [](AsyncWebServerRequest *request){
        if (!requestIsAuthorized(request)) { request->send(401, "text/plain", "Unauthorized"); return; }
        if (request->hasParam("ssid", true)) {
            if (xSemaphoreTake(prefsMutex, portMAX_DELAY) == pdTRUE) {
                prefs.putString("sta_ssid", request->getParam("ssid", true)->value());
                prefs.putString("sta_pass", request->hasParam("pass", true) ? request->getParam("pass", true)->value() : "");
                xSemaphoreGive(prefsMutex);
            }
            request->send(200, "text/html", "<h3>Rebooting system...</h3>");
            vTaskDelay(pdMS_TO_TICKS(2000));
            ESP.restart();
        }
    });

    // =======================================================================
    // FULL YEAR BITMASKED HOLIDAY ENDPOINTS
    // =======================================================================

    // Fetch Holiday Status for a Specific Month from contiguous NVS array cache
    server.on("/api/get-holidays", HTTP_GET, [](AsyncWebServerRequest *request){
        uint8_t targetMonth = 1;
        if (request->hasParam("month")) {
            targetMonth = request->getParam("month")->value().toInt();
        }
        if (targetMonth < 1 || targetMonth > 12) targetMonth = 1;

        uint32_t mask = 0;
        uint16_t hYear = 2026;
        
        if (xSemaphoreTake(prefsMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            mask = cachedHolidayMasks[targetMonth - 1]; // 0-indexed lookup (0 = Jan, 11 = Dec)
            hYear = cachedHolidayYear;
            xSemaphoreGive(prefsMutex);
        }
        
        char buffer[128];
        snprintf(buffer, sizeof(buffer), "{\"mask\":%u,\"month\":%d,\"year\":%d}", mask, targetMonth, hYear);
        request->send(200, "application/json", buffer);
    });

    // Save Holiday Bitmask for a Specific Month
    server.on("/api/save-holidays", HTTP_POST, [](AsyncWebServerRequest *request){
        if (!requestIsAuthorized(request)) { request->send(401, "text/plain", "Unauthorized"); return; }
        if (request->hasParam("mask") && request->hasParam("month") && request->hasParam("year")) {
            uint32_t mask = strtoul(request->getParam("mask")->value().c_str(), NULL, 10);
            uint8_t month = request->getParam("month")->value().toInt();
            uint16_t year = request->getParam("year")->value().toInt();
            
            if (month >= 1 && month <= 12) {
                if (xSemaphoreTake(prefsMutex, portMAX_DELAY) == pdTRUE) {
                    // Update internal array cache
                    cachedHolidayMasks[month - 1] = mask;
                    cachedHolidayYear = year;
                    
                    // Save the entire 48-byte array block instantly to partition
                    prefs.putBytes("hol_masks", cachedHolidayMasks, sizeof(cachedHolidayMasks));
                    prefs.putUShort("hol_year", year);
                    
                    xSemaphoreGive(prefsMutex);
                }
                Serial.printf("[Holiday] Saved Month %d Bitmask: 0x%08X\n", month, mask);
                request->send(200, "text/plain", "OK");
            } else {
                request->send(400, "text/plain", "Invalid Month");
            }
        } else {
            request->send(400, "text/plain", "Bad Request");
        }
    });

    server.on("/upload", HTTP_POST, [](AsyncWebServerRequest *request) {
        if (!requestIsAuthorized(request)) { request->send(401, "text/plain", "Unauthorized"); return; }
        if (!sdInitialized) { request->send(503, "text/html", "<h3>Upload Denied: SD Card Unmounted</h3>"); return; }
        if (uploadError) {
            request->send(413, "text/html", "<h3>File exceeds 3MB threshold. Failed.</h3>");
        } else {
            request->send(200, "text/html", "<h3>Track synchronized! Refreshing system.</h3><script>setTimeout(()=>window.location='/', 1500);</script>");
        }
    }, [](AsyncWebServerRequest *request, String filename, size_t index, uint8_t *data, size_t len, bool final) {
        if (!sdInitialized || !requestIsAuthorized(request)) return;

        // sanitize once per upload session (was recomputed on every chunk before)
        if (!index) {
            uploadSafeName = sanitizeFilename(filename);
            uploadError = false;
            if (xSemaphoreTake(spiAndRamMutex, portMAX_DELAY) == pdTRUE) {
                if (uploadFile) uploadFile.close(); 
                uploadFile = SD.open("/" + uploadSafeName, FILE_WRITE);
                xSemaphoreGive(spiAndRamMutex);
            }
        }
        if (!uploadError && (index + len) > MAX_FILE_SIZE) {
            uploadError = true;
            if (xSemaphoreTake(spiAndRamMutex, portMAX_DELAY) == pdTRUE) {
                if (uploadFile) uploadFile.close();
                SD.remove("/" + uploadSafeName); 
                xSemaphoreGive(spiAndRamMutex);
            }
            return;
        }
        if (!uploadError && uploadFile) {
            if (xSemaphoreTake(spiAndRamMutex, portMAX_DELAY) == pdTRUE) {
                uploadFile.write(data, len);
                xSemaphoreGive(spiAndRamMutex); 
            }
        }
        if (final && xSemaphoreTake(spiAndRamMutex, portMAX_DELAY) == pdTRUE) {
            if (uploadFile) uploadFile.close();
            xSemaphoreGive(spiAndRamMutex);
        }
    });

    server.begin();
}

// ====================== OS RTOS TASKS ======================

// --- HW Isolated LED Animation Task (Core 1) ---
void ledTask(void* pvParameters) {
    initLEDs();
    writeRGB(0, 0, 0);

    uint8_t fadeVal = 0;
    bool fadeUp = true;
    
    for (;;) {
        LedState targetState = LED_NORMAL;
        bool inPAMode = (digitalRead(PIN_SWITCH_PA) == LOW);
        
        if (inPAMode) {
            targetState = LED_EMERGENCY;
        } else if (preBellActive) {
            targetState = LED_PRE_BELL;
        } else if (sysHolidayActive) {
            targetState = LED_HOLIDAY; // Priority: Cyan Pulsing Lockout overrides everything but Warnings/Mics
        } else if (apActive) {
            targetState = LED_AP_MODE;
        } else if (!isConnected && WiFi.status() != WL_CONNECTED) {
            targetState = LED_CONNECTING;
        } else {
            targetState = LED_NORMAL;
        }

        // Breathing/fading engine calculations
        if (fadeUp) {
            fadeVal += 15;
            if (fadeVal >= 255) fadeUp = false;
        } else {
            fadeVal -= 15;
            if (fadeVal <= 15) fadeUp = true;
        }
        
        switch (targetState) {
            case LED_BOOTING:
                writeRGB(0, 0, 255); 
                vTaskDelay(pdMS_TO_TICKS(100));
                break;
                
            case LED_CONNECTING:
                writeRGB(0, 0, fadeVal); 
                vTaskDelay(pdMS_TO_TICKS(35));
                break;
                
            case LED_AP_MODE:
                writeRGB(fadeVal / 2, 0, fadeVal); 
                vTaskDelay(pdMS_TO_TICKS(35));
                break;
                
            case LED_NORMAL:
                writeRGB(0, 100, 0); 
                vTaskDelay(pdMS_TO_TICKS(200));
                break;
                
            case LED_PRE_BELL:
                writeRGB(fadeVal, (uint8_t)(fadeVal * 0.85), 0); 
                vTaskDelay(pdMS_TO_TICKS(15));
                break;
                
            case LED_EMERGENCY:
                writeRGB(fadeVal, 0, 0); 
                vTaskDelay(pdMS_TO_TICKS(15));
                break;

            case LED_HOLIDAY:
                writeRGB(0, fadeVal / 2, fadeVal); // Pulsing Cyan
                vTaskDelay(pdMS_TO_TICKS(35));
                break;
        }
    }
}

void networkTask(void* pvParameters) {
    connectToSTA();
    setupWebServer();
    for (;;) {
        manageWiFi();
        if (apActive) dnsServer.processNextRequest();
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

void appTask(void* pvParameters) {
    audioInit();

    bool startMuted = false;
    String startProfile = "Summer";
    if (xSemaphoreTake(prefsMutex, portMAX_DELAY) == pdTRUE) {
        startMuted = prefs.getBool("muted", false);
        startProfile = prefs.getString("profile", "Summer");
        xSemaphoreGive(prefsMutex);
    }
    setSystemMute(startMuted);
    loadProfileToRAM(startProfile);

    static int lastTriggeredMinute = -1; 
    bool wasInPAMode = false; 
    uint32_t lastLocalPoll = 0;
    uint32_t lastPhysicalRtcSync = millis(); 

    for (;;) {
        bool inPAMode = (digitalRead(PIN_SWITCH_PA) == LOW);

        if (inPAMode) {
            if (!wasInPAMode) {
                Serial.println("EMERGENCY ANNOUNCEMENT SWITCH ACTIVATED!");
                if (audio.isRunning()) {
                    audio.stopSong();
                }
                setHardwareMute(false); 
                wasInPAMode = true;     
            }
            vTaskDelay(pdMS_TO_TICKS(10));
            continue; 
        }

        if (wasInPAMode) {
            Serial.println("Emergency Mode Released. Re-engaging background mute.");
            setHardwareMute(true); 
            wasInPAMode = false;                  
        }

        // Run the high-performance audio engine loop
        if (xSemaphoreTake(spiAndRamMutex, pdMS_TO_TICKS(1)) == pdTRUE) {
            audio.loop(); 
            xSemaphoreGive(spiAndRamMutex);
        }

        // Optimization: Execute system checks strictly every 200 ms via lock-free system clock
        if (millis() - lastLocalPoll >= 200) {
            lastLocalPoll = millis();
            DateTime now = getSafeTime();

            // Calibrate local clock from actual physical DS3231 once every 30 minutes to eliminate drift
            if (millis() - lastPhysicalRtcSync >= 1800000) {
                lastPhysicalRtcSync = millis();
                syncSystemTimeFromRTC();
            }

            // --- 48-Byte Full Year Bitmasked Holiday Validation ---
            bool isHolidayActive = false;
            if (xSemaphoreTake(prefsMutex, pdMS_TO_TICKS(5)) == pdTRUE) {
                if (now.year() == cachedHolidayYear) {
                    uint8_t month = now.month();
                    uint8_t day = now.day();
                    if (month >= 1 && month <= 12 && day >= 1 && day <= 31) {
                        // Check specific bit inside month index array
                        isHolidayActive = (cachedHolidayMasks[month - 1] & (1UL << (day - 1))) != 0;
                    }
                }
                xSemaphoreGive(prefsMutex);
            }
            sysHolidayActive = isHolidayActive;

            // --- 3-Second Pre-Bell Warning Prediction Logic (Bypassed on Holidays) ---
            bool preBellMatched = false;
            if (!isHolidayActive) {
                uint32_t currentSeconds = (now.hour() * 3600) + (now.minute() * 60) + now.second();

                if (xSemaphoreTake(spiAndRamMutex, pdMS_TO_TICKS(5)) == pdTRUE) {
                    for (uint8_t i = 0; i < scheduleCount; i++) {
                        if (ramSchedule[i].enabled) {
                            uint32_t eventSeconds = (ramSchedule[i].hour * 3600) + (ramSchedule[i].minute * 60);
                            int32_t diff = eventSeconds - currentSeconds;
                            if (diff < 0) diff += 86400; // Wraparound circular 24h limits
                            
                            // Set warning condition true if within 1, 2, or 3 seconds of scheduled event
                            if (diff > 0 && diff <= 3) {
                                preBellMatched = true;
                                break;
                            }
                        }
                    }
                    xSemaphoreGive(spiAndRamMutex);
                }
            }
            preBellActive = preBellMatched; 

            // --- Execute Active Schedule / Abort on Holiday ---
            if (!systemMuted && !isHolidayActive) {
                if (now.second() == 0 && now.minute() != lastTriggeredMinute) {
                    lastTriggeredMinute = now.minute(); 
                    
                    char fileToPlay[32];
                    bool foundMatch = false;

                    if (xSemaphoreTake(spiAndRamMutex, pdMS_TO_TICKS(5)) == pdTRUE) {
                        for (uint8_t i = 0; i < scheduleCount; i++) {
                            if (ramSchedule[i].enabled && 
                                ramSchedule[i].hour == now.hour() && 
                                ramSchedule[i].minute == now.minute()) {
                                strncpy(fileToPlay, ramSchedule[i].filename, sizeof(fileToPlay) - 1);
                                fileToPlay[sizeof(fileToPlay) - 1] = '\0';
                                foundMatch = true;
                                break; 
                            }
                        }
                        xSemaphoreGive(spiAndRamMutex);
                    }

                    if (foundMatch) {
                        playAudioFile(fileToPlay);
                    }
                }
            } else if (isHolidayActive) {
                // HARDWARE HOLIDAY OVERRIDE LOCKOUT
                setHardwareMute(true); 
                if (audio.isRunning()) {
                    audio.stopSong();
                    Serial.println("[Holiday Override] Playback aborted instantly.");
                }
            }
        }

        // Tailor task yielding based on context to maximize audio buffer streaming
        if (audio.isRunning()) {
            vTaskDelay(pdMS_TO_TICKS(1)); // Run decoder hot to prevent dropouts
        } else {
            vTaskDelay(pdMS_TO_TICKS(10)); // Rest when idle to lower CPU heat
        }
    }
}

// ====================== ARDUINO SETUP ======================
void setup() {
    Serial.begin(115200);
    delay(1000); 

    Serial.println("\n==================================");
    Serial.println("   AUTOMATIC SCHOOL BELL V 1.0    ");
    Serial.println("==================================");

    if (psramFound()) {
        Serial.printf("✓ PSRAM detected: %u KB free of %u KB total\n",
                       ESP.getFreePsram() / 1024, ESP.getPsramSize() / 1024);
    } else {
        Serial.println("⚠ PSRAM not detected — check Tools > PSRAM is set to Enabled/OPI PSRAM.");
    }

    spiAndRamMutex = xSemaphoreCreateMutex(); 
    prefsMutex = xSemaphoreCreateMutex();
    
    pinMode(PIN_MUTE_CTRL, OUTPUT);
    setHardwareMute(true); 
    
    pinMode(PIN_SWITCH_PA, INPUT_PULLUP);
    
    // Core 1 Breathing LED driver
    xTaskCreatePinnedToCore(ledTask, "LedTask", 2048, NULL, 1, NULL, 1); 

    Wire.begin(PIN_I2C_SDA, PIN_I2C_SCL);
    rtcInitialized = rtc.begin();
    if (!rtcInitialized) {
        Serial.println("❌ RTC Module NOT Found! Software backup clock loaded.");
    } else {
        Serial.println("✓ DS3231 RTC Module Online.");
        if (rtc.lostPower()) {
            rtc.adjust(DateTime(2026, 1, 1, 0, 0, 0));
        }
        syncSystemTimeFromRTC(); // Sync the ESP32 clock immediately on boot
    }

    sdInitialized = SD.begin(PIN_SD_CS);
    if (!sdInitialized) {
        Serial.println("❌ SD Card Module failed to mount!");
    } else {
        Serial.println("✓ SD Card Module Mounted.");
    }

    // Initialize Preferences & Load Holiday System
    prefs.begin("chronobell", false);
    if (prefs.getBytes("hol_masks", cachedHolidayMasks, sizeof(cachedHolidayMasks)) == 0) {
        memset(cachedHolidayMasks, 0, sizeof(cachedHolidayMasks)); // Clean on fresh boots
    }
    cachedHolidayYear = prefs.getUShort("hol_year", 2026);
    Serial.println("[NVS] Loaded 48-byte Holiday database block successfully.");

    xTaskCreatePinnedToCore(networkTask, "NetTask", 6144, NULL, 2, NULL, 0); 
    xTaskCreatePinnedToCore(appTask, "AppTask", 8192, NULL, 3, NULL, 1);   
}

void loop() {
    vTaskDelay(pdMS_TO_TICKS(1000));
}
