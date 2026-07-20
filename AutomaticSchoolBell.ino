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
    <meta name="theme-color" content="#4f46e5">
    <title>School Bell</title>
    <script>
        (function () {
            try {
                var t = localStorage.getItem('asb-theme');
                if (!t) t = (window.matchMedia && window.matchMedia('(prefers-color-scheme: dark)').matches) ? 'dark' : 'light';
                document.documentElement.setAttribute('data-theme', t);
            } catch (e) { document.documentElement.setAttribute('data-theme', 'light'); }
        })();
    </script>
    <style>
        :root, [data-theme="light"] {
            --bg: #f5f6f8;
            --bg-tint: rgba(79,70,229,0.05);
            --surface: #ffffff;
            --surface-2: #f2f4f7;
            --surface-3: #eceff3;
            --border: #e6e8ee;
            --border-strong: #d3d8e0;
            --text: #101828;
            --text-muted: #5a6472;
            --text-faint: #98a2b3;
            --accent: #4f46e5;
            --accent-hover: #443dcc;
            --on-accent: #ffffff;
            --accent-soft: rgba(79,70,229,0.10);
            --ring: rgba(79,70,229,0.32);
            --danger: #d92d20;
            --danger-soft: rgba(217,45,32,0.09);
            --gold: #b7791f;
            --gold-soft: rgba(183,121,31,0.12);
            --ok: #067647;
            --shadow-sm: 0 1px 2px rgba(16,24,40,0.06);
            --shadow: 0 1px 3px rgba(16,24,40,0.08), 0 12px 28px -16px rgba(16,24,40,0.22);
            --shadow-lg: 0 24px 60px -24px rgba(16,24,40,0.35);
        }
        [data-theme="dark"] {
            --bg: #0a0c10;
            --bg-tint: rgba(124,120,255,0.06);
            --surface: #14171d;
            --surface-2: #1a1e26;
            --surface-3: #222732;
            --border: #262b34;
            --border-strong: #333a46;
            --text: #eef1f6;
            --text-muted: #9aa4b2;
            --text-faint: #6a7280;
            --accent: #7c78ff;
            --accent-hover: #928fff;
            --on-accent: #0a0c10;
            --accent-soft: rgba(124,120,255,0.14);
            --ring: rgba(124,120,255,0.4);
            --danger: #ff6b6b;
            --danger-soft: rgba(255,107,107,0.13);
            --gold: #f0c15a;
            --gold-soft: rgba(240,193,90,0.14);
            --ok: #3ddc84;
            --shadow-sm: 0 1px 2px rgba(0,0,0,0.4);
            --shadow: 0 1px 3px rgba(0,0,0,0.5), 0 16px 34px -18px rgba(0,0,0,0.7);
            --shadow-lg: 0 30px 70px -28px rgba(0,0,0,0.8);
        }

        * { box-sizing: border-box; margin: 0; padding: 0; }
        html { -webkit-text-size-adjust: 100%; }
        body {
            font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, Helvetica, Arial, sans-serif;
            background: radial-gradient(1200px 600px at 100% -10%, var(--bg-tint), transparent 60%), var(--bg);
            color: var(--text);
            line-height: 1.5;
            -webkit-font-smoothing: antialiased;
            min-height: 100vh;
            padding: 16px 14px calc(40px + env(safe-area-inset-bottom));
            transition: background-color .3s ease, color .3s ease;
        }
        .mono { font-family: ui-monospace, "SF Mono", "SFMono-Regular", "Roboto Mono", Menlo, Consolas, monospace; }
        .app { max-width: 620px; margin: 0 auto; display: flex; flex-direction: column; gap: 14px; }
        svg { display: block; }
        :focus-visible { outline: 2px solid var(--accent); outline-offset: 2px; }

        /* ---------- Top bar ---------- */
        .topbar { display: flex; align-items: center; justify-content: space-between; gap: 12px; padding: 4px 2px; }
        .brand { display: flex; align-items: center; gap: 12px; min-width: 0; }
        .brand-badge {
            width: 42px; height: 42px; border-radius: 13px; flex: none;
            display: flex; align-items: center; justify-content: center;
            background: linear-gradient(160deg, var(--accent), var(--accent-hover));
            color: var(--on-accent); box-shadow: var(--shadow-sm);
            transform-origin: 50% 12%;
        }
        .brand-badge svg { width: 23px; height: 23px; }
        .brand-badge.ringing { animation: swing .45s ease-in-out infinite; box-shadow: 0 0 0 4px var(--gold-soft), var(--shadow-sm); }
        .brand-title { font-size: 16px; font-weight: 700; letter-spacing: -0.01em; }
        .brand-sub { font-size: 12px; color: var(--text-muted); margin-top: -1px; }
        .topbar-actions { display: flex; align-items: center; gap: 8px; }

        .pill {
            display: inline-flex; align-items: center; gap: 6px; height: 30px; padding: 0 11px;
            border-radius: 999px; font-size: 12px; font-weight: 600; white-space: nowrap;
            background: var(--surface); border: 1px solid var(--border); color: var(--text-muted);
        }
        .pill .dot { width: 7px; height: 7px; border-radius: 50%; background: var(--ok); box-shadow: 0 0 0 3px color-mix(in srgb, var(--ok) 22%, transparent); }
        .pill.muted .dot { background: var(--danger); box-shadow: 0 0 0 3px var(--danger-soft); }

        /* ---------- Cards ---------- */
        .card {
            background: var(--surface); border: 1px solid var(--border); border-radius: 18px;
            padding: 18px; box-shadow: var(--shadow); transition: background-color .3s ease, border-color .3s ease;
        }
        .card-head { display: flex; align-items: center; justify-content: space-between; gap: 10px; margin-bottom: 14px; }
        .card-head h2 { font-size: 13px; font-weight: 700; letter-spacing: 0.02em; text-transform: uppercase; color: var(--text-muted); }
        .badge { font-size: 12px; font-weight: 700; color: var(--accent); background: var(--accent-soft); padding: 3px 10px; border-radius: 999px; }

        /* ---------- Buttons ---------- */
        .btn {
            display: inline-flex; align-items: center; justify-content: center; gap: 8px;
            height: 42px; padding: 0 16px; border-radius: 12px; border: 1px solid transparent;
            font-size: 14px; font-weight: 600; font-family: inherit; cursor: pointer; white-space: nowrap;
            transition: background-color .15s ease, border-color .15s ease, transform .1s ease, filter .15s ease;
        }
        .btn:active { transform: scale(0.98); }
        .btn svg { width: 17px; height: 17px; }
        .btn-primary { background: var(--accent); color: var(--on-accent); }
        .btn-primary:hover { background: var(--accent-hover); }
        .btn-soft { background: var(--surface-2); color: var(--text); border-color: var(--border); }
        .btn-soft:hover { background: var(--surface-3); }
        .btn-soft.on { background: var(--danger-soft); color: var(--danger); border-color: color-mix(in srgb, var(--danger) 40%, var(--border)); }
        .btn-soft.on:hover { background: color-mix(in srgb, var(--danger) 16%, transparent); }
        .btn-ghost { background: transparent; color: var(--text-muted); border-color: var(--border); }
        .btn-ghost:hover { background: var(--surface-2); color: var(--text); }
        .btn-block { width: 100%; }

        .icon-btn {
            width: 38px; height: 38px; flex: none; border-radius: 11px; cursor: pointer;
            display: inline-flex; align-items: center; justify-content: center;
            background: var(--surface); border: 1px solid var(--border); color: var(--text-muted);
            transition: background-color .15s ease, color .15s ease, border-color .15s ease;
        }
        .icon-btn svg { width: 18px; height: 18px; }
        .icon-btn:hover { background: var(--surface-2); color: var(--text); }
        .icon-btn.sm { width: 34px; height: 34px; border-radius: 9px; }
        .icon-btn.sm svg { width: 16px; height: 16px; }
        .icon-btn.danger:hover { color: var(--danger); border-color: color-mix(in srgb, var(--danger) 40%, var(--border)); background: var(--danger-soft); }
        .icon-btn.play:hover { color: var(--accent); border-color: color-mix(in srgb, var(--accent) 40%, var(--border)); background: var(--accent-soft); }
        .icon-btn.wifi-off { color: var(--danger); border-color: color-mix(in srgb, var(--danger) 35%, var(--border)); }

        .wifi-status { display: flex; align-items: center; gap: 13px; padding: 13px; border-radius: 13px; background: var(--surface-2); border: 1px solid var(--border); margin-bottom: 18px; }
        .wifi-status-icon { width: 42px; height: 42px; flex: none; border-radius: 12px; display: flex; align-items: center; justify-content: center; background: var(--surface); border: 1px solid var(--border); color: var(--text-muted); }
        .wifi-status-icon svg { width: 22px; height: 22px; }
        .wifi-status-icon.ok { color: var(--ok); }
        .wifi-status-icon.off { color: var(--danger); }
        .wifi-status-main { font-size: 14.5px; font-weight: 600; }
        .wifi-status-sub { font-size: 12.5px; color: var(--text-muted); margin-top: 1px; word-break: break-all; }
        .wifi-form { display: flex; flex-direction: column; gap: 10px; }
        .fld-label { font-size: 11px; text-transform: uppercase; letter-spacing: 0.06em; color: var(--text-muted); font-weight: 700; }
        .wifi-note { font-size: 12px; color: var(--text-muted); line-height: 1.45; }

        /* ---------- Hero clock ---------- */
        .hero { display: flex; flex-direction: column; gap: 14px; }
        .hero-clock { display: flex; align-items: baseline; justify-content: space-between; flex-wrap: wrap; gap: 6px 14px; }
        .hero-time { font-size: 40px; font-weight: 700; letter-spacing: -0.02em; line-height: 1; }
        .hero-time .sec { font-size: 22px; color: var(--text-muted); font-weight: 600; }
        .hero-time .ap { font-size: 16px; color: var(--text-muted); font-weight: 600; margin-left: 4px; }
        .hero-date { font-size: 13px; color: var(--text-muted); font-weight: 500; }
        .colon { animation: blink 1s steps(1) infinite; }

        .hero-next {
            display: none; align-items: center; gap: 13px; padding: 13px 14px; border-radius: 13px;
            background: var(--accent-soft); border: 1px solid color-mix(in srgb, var(--accent) 22%, transparent);
        }
        .hero-next-icon { width: 38px; height: 38px; flex: none; border-radius: 11px; display: flex; align-items: center; justify-content: center; background: var(--surface); color: var(--accent); box-shadow: var(--shadow-sm); }
        .hero-next-icon svg { width: 20px; height: 20px; transform-origin: 50% 50%; animation: hg-flip 4s ease-in-out infinite; }
        .hero-next-label { font-size: 11px; text-transform: uppercase; letter-spacing: 0.06em; color: var(--text-muted); font-weight: 700; }
        .hero-next-main { font-size: 14px; font-weight: 600; margin-top: 1px; }
        .hero-next-count { font-size: 13px; color: var(--accent); font-weight: 700; margin-top: 1px; }

        /* ---------- Segmented control ---------- */
        .segmented { display: grid; grid-template-columns: repeat(3, 1fr); gap: 4px; padding: 4px; background: var(--surface-2); border-radius: 12px; border: 1px solid var(--border); }
        .segmented button {
            height: 38px; border: none; border-radius: 9px; background: transparent; cursor: pointer;
            font-family: inherit; font-size: 13.5px; font-weight: 600; color: var(--text-muted);
            transition: background-color .18s ease, color .18s ease, box-shadow .18s ease;
        }
        .segmented button.active { background: var(--surface); color: var(--accent); box-shadow: var(--shadow-sm); }
        [data-theme="dark"] .segmented button.active { background: var(--surface-3); color: var(--text); }

        .control-grid { display: grid; grid-template-columns: 1fr 1fr; gap: 10px; margin-top: 12px; }

        /* ---------- Volume ---------- */
        .volume { display: flex; align-items: center; gap: 13px; margin-top: 16px; }
        .volume .vol-icon { color: var(--text-muted); flex: none; }
        .volume .vol-icon svg { width: 20px; height: 20px; }
        .vol-slider { -webkit-appearance: none; appearance: none; flex: 1; height: 6px; border-radius: 999px; background: var(--surface-3); outline: none; cursor: pointer; }
        .vol-slider::-webkit-slider-thumb { -webkit-appearance: none; width: 20px; height: 20px; border-radius: 50%; background: var(--accent); border: 3px solid var(--surface); box-shadow: var(--shadow-sm); cursor: pointer; }
        .vol-slider::-moz-range-thumb { width: 16px; height: 16px; border-radius: 50%; background: var(--accent); border: 3px solid var(--surface); cursor: pointer; }
        .vol-val { font-size: 14px; font-weight: 700; color: var(--text); min-width: 44px; text-align: right; }

        /* ---------- Bell list ---------- */
        .bell-list { display: flex; flex-direction: column; gap: 9px; max-height: 438px; overflow-y: auto; padding-right: 5px; }
        .bell-item {
            display: flex; align-items: center; gap: 13px; padding: 12px; border-radius: 13px;
            background: var(--surface-2); border: 1px solid var(--border);
            animation: rise .35s ease backwards;
        }
        .bell-ico { width: 40px; height: 40px; flex: none; border-radius: 11px; display: flex; align-items: center; justify-content: center; background: var(--surface); color: var(--accent); border: 1px solid var(--border); }
        .bell-ico svg { width: 20px; height: 20px; }
        .bell-info { flex: 1; min-width: 0; }
        .bell-label { font-size: 14.5px; font-weight: 600; white-space: nowrap; overflow: hidden; text-overflow: ellipsis; }
        .bell-meta { font-size: 12.5px; color: var(--text-muted); margin-top: 1px; white-space: nowrap; overflow: hidden; text-overflow: ellipsis; }
        .bell-time { font-size: 15px; font-weight: 700; color: var(--text); flex: none; }

        .empty { text-align: center; padding: 26px 14px; color: var(--text-faint); font-size: 13.5px; border: 1px dashed var(--border-strong); border-radius: 13px; }

        .add-form { display: grid; grid-template-columns: 1fr; gap: 10px; margin-top: 14px; padding-top: 14px; border-top: 1px solid var(--border); }
        @media (min-width: 600px) {
            .add-form { grid-template-columns: 1fr 1fr auto; align-items: center; }
            #newLabel { grid-column: 1 / -1; }
        }
        .time-group { display: flex; align-items: center; gap: 5px; }
        .time-group .field { flex: 1 1 0; width: auto; min-width: 0; padding: 0 24px 0 10px; background-position: right 7px center; text-align: center; text-align-last: center; }
        .time-sep { color: var(--text-faint); font-weight: 700; }
        .field {
            height: 42px; padding: 0 13px; border-radius: 11px; width: 100%;
            border: 1px solid var(--border); background: var(--surface-2); color: var(--text);
            font-size: 14px; font-family: inherit; outline: none; transition: border-color .15s ease, box-shadow .15s ease;
        }
        .field:focus { border-color: var(--accent); box-shadow: 0 0 0 3px var(--ring); }
        select.field { -webkit-appearance: none; appearance: none; background-image: url("data:image/svg+xml;utf8,<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16' viewBox='0 0 24 24' fill='none' stroke='%23888' stroke-width='2' stroke-linecap='round' stroke-linejoin='round'><path d='m6 9 6 6 6-6'/></svg>"); background-repeat: no-repeat; background-position: right 12px center; padding-right: 34px; }

        /* ---------- Storage ---------- */
        .storage { margin-bottom: 14px; }
        .storage-head { display: flex; justify-content: space-between; font-size: 12.5px; color: var(--text-muted); margin-bottom: 7px; }
        .storage-head b { color: var(--text); font-weight: 600; }
        .storage-track { height: 8px; border-radius: 999px; background: var(--surface-3); overflow: hidden; }
        #storageBar { height: 100%; width: 0%; border-radius: 999px; background: linear-gradient(90deg, var(--accent), var(--accent-hover)); transition: width .5s ease; }

        /* ---------- File list ---------- */
        .file-list { display: flex; flex-direction: column; gap: 8px; max-height: 260px; overflow-y: auto; margin-bottom: 14px; padding-right: 5px; }

        /* Accent-tinted scrollbars for the scrollable stacks */
        .bell-list, .file-list { scrollbar-width: thin; scrollbar-color: color-mix(in srgb, var(--accent) 60%, transparent) transparent; }
        .bell-list::-webkit-scrollbar, .file-list::-webkit-scrollbar { width: 8px; }
        .bell-list::-webkit-scrollbar-track, .file-list::-webkit-scrollbar-track { background: transparent; }
        .bell-list::-webkit-scrollbar-thumb, .file-list::-webkit-scrollbar-thumb { background: color-mix(in srgb, var(--accent) 55%, transparent); border-radius: 999px; border: 2px solid transparent; background-clip: padding-box; }
        .bell-list::-webkit-scrollbar-thumb:hover, .file-list::-webkit-scrollbar-thumb:hover { background: var(--accent); background-clip: padding-box; }
        .file-item { display: flex; align-items: center; gap: 11px; padding: 9px 11px; border-radius: 11px; background: var(--surface-2); border: 1px solid var(--border); }
        .file-ico { color: var(--accent); flex: none; }
        .file-ico svg { width: 18px; height: 18px; }
        .file-name { flex: 1; min-width: 0; font-size: 13.5px; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }
        .file-actions { display: flex; gap: 6px; flex: none; }

        /* ---------- Dropzone ---------- */
        .dropzone {
            display: flex; align-items: center; gap: 13px; padding: 15px; border-radius: 13px; cursor: pointer;
            border: 1.5px dashed var(--border-strong); background: var(--surface-2); margin-bottom: 10px;
            transition: border-color .18s ease, background-color .18s ease;
        }
        .dropzone:hover, .dropzone.drag { border-color: var(--accent); background: var(--accent-soft); }
        .dz-icon { width: 42px; height: 42px; flex: none; border-radius: 12px; display: flex; align-items: center; justify-content: center; background: var(--surface); color: var(--accent); border: 1px solid var(--border); }
        .dz-icon svg { width: 21px; height: 21px; }
        .dz-title { font-size: 14px; font-weight: 600; }
        .dz-sub { font-size: 12.5px; color: var(--text-muted); margin-top: 1px; overflow: hidden; text-overflow: ellipsis; white-space: nowrap; }

        /* ---------- Modal ---------- */
        .modal { display: none; position: fixed; inset: 0; z-index: 50; background: rgba(9,12,18,0.55); backdrop-filter: blur(5px); align-items: center; justify-content: center; padding: 16px; animation: fade .2s ease; }
        .modal.open { display: flex; }
        .modal-card { width: 100%; max-width: 380px; background: var(--surface); border: 1px solid var(--border); border-radius: 20px; padding: 20px; box-shadow: var(--shadow-lg); animation: pop .22s cubic-bezier(.2,.9,.3,1.15); }
        .modal-head { display: flex; align-items: center; justify-content: space-between; margin-bottom: 16px; }
        .modal-head h3 { font-size: 16px; font-weight: 700; }
        .cal-nav { display: flex; align-items: center; justify-content: space-between; margin-bottom: 14px; }
        #calMonthTitle { font-size: 15px; font-weight: 700; }
        .cal-grid { display: grid; grid-template-columns: repeat(7, minmax(0, 1fr)); gap: 5px; }
        .cal-dow { text-align: center; font-size: 10.5px; font-weight: 700; color: var(--text-faint); text-transform: uppercase; padding-bottom: 4px; }
        .cal-day { aspect-ratio: 1; display: flex; align-items: center; justify-content: center; border-radius: 10px; font-size: 13.5px; font-weight: 600; cursor: pointer; background: var(--surface-2); border: 1px solid var(--border); color: var(--text); transition: all .12s ease; }
        .cal-day:hover { border-color: var(--accent); }
        .cal-day.empty { background: transparent; border: none; cursor: default; }
        .cal-day.on { background: var(--accent); color: var(--on-accent); border-color: var(--accent); }
        .modal-actions { display: grid; grid-template-columns: 1fr 1fr; gap: 10px; margin-top: 20px; }

        .foot { text-align: center; font-size: 12px; color: var(--text-faint); padding: 4px 0 2px; }

        @keyframes swing { 0%,100% { transform: rotate(0); } 20% { transform: rotate(-13deg); } 40% { transform: rotate(10deg); } 60% { transform: rotate(-6deg); } 80% { transform: rotate(3deg); } }
        @keyframes blink { 0%,50% { opacity: 1; } 51%,100% { opacity: 0.25; } }
        @keyframes rise { from { opacity: 0; transform: translateY(5px); } to { opacity: 1; transform: none; } }
        @keyframes fade { from { opacity: 0; } to { opacity: 1; } }
        @keyframes pop { from { opacity: 0; transform: scale(0.95) translateY(6px); } to { opacity: 1; transform: none; } }
        @keyframes hg-flip { 0%, 40% { transform: rotate(0deg); } 50%, 90% { transform: rotate(180deg); } 100% { transform: rotate(360deg); } }
        @media (prefers-reduced-motion: reduce) { *, *::before, *::after { animation-duration: .001ms !important; animation-iteration-count: 1 !important; transition-duration: .001ms !important; } }
    </style>
</head>
<body>
    <div class="app">
        <header class="topbar">
            <div class="brand">
                <span class="brand-badge" id="bellBadge">
                    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M6 8a6 6 0 0 1 12 0c0 7 3 9 3 9H3s3-2 3-9"/><path d="M10.3 21a1.94 1.94 0 0 0 3.4 0"/></svg>
                </span>
                <div>
                    <div class="brand-title">School Bell</div>
                    <div class="brand-sub">Automatic Controller</div>
                </div>
            </div>
            <div class="topbar-actions">
                <button class="icon-btn" id="wifiBtn" onclick="openWifiModal()" aria-label="Wi-Fi status"></button>
                <button class="icon-btn" id="themeToggle" onclick="toggleTheme()" aria-label="Toggle light or dark theme"></button>
            </div>
        </header>

        <section class="card hero">
            <div class="hero-clock">
                <div>
                    <div class="hero-time mono" id="liveClock">--:--</div>
                    <div class="hero-date" id="liveDate">Loading…</div>
                </div>
            </div>
            <div class="hero-next" id="heroNext">
                <div class="hero-next-icon">
                    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M5 22h14M5 2h14M17 22v-4.2a2 2 0 0 0-.6-1.4L12 12l-4.4 4.4a2 2 0 0 0-.6 1.4V22M7 2v4.2a2 2 0 0 0 .6 1.4L12 12l4.4-4.4a2 2 0 0 0 .6-1.4V2"/></svg>
                </div>
                <div>
                    <div class="hero-next-label">Next bell</div>
                    <div class="hero-next-main"><span id="nextBellName">—</span> · <span id="nextBellTime" class="mono">--:--</span></div>
                    <div class="hero-next-count mono" id="nextBellCountdown">--:--:--</div>
                </div>
            </div>
        </section>

        <section class="card">
            <div class="card-head"><h2>Profile &amp; Controls</h2></div>
            <div class="segmented" id="profileTabs">
                <button data-profile="Summer" onclick="changeProfile('Summer')">Summer</button>
                <button data-profile="Winter" onclick="changeProfile('Winter')">Winter</button>
                <button data-profile="Exam" onclick="changeProfile('Exam')">Exam</button>
            </div>
            <div class="control-grid">
                <button class="btn btn-soft" id="muteBtn" onclick="toggleMute()">Mute</button>
                <button class="btn btn-soft" onclick="openHolidayModal()">
                    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><rect x="3" y="4" width="18" height="18" rx="2"/><path d="M3 10h18M8 2v4M16 2v4"/></svg>
                    Holidays
                </button>
            </div>
            <div class="volume">
                <span class="vol-icon">
                    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M11 5 6 9H2v6h4l5 4z"/><path d="M15.5 8.5a5 5 0 0 1 0 7M18.5 5.5a9 9 0 0 1 0 13"/></svg>
                </span>
                <input type="range" id="volRange" class="vol-slider" min="0" max="100" value="80" aria-label="Output volume">
                <span class="vol-val mono" id="volValue">80%</span>
            </div>
        </section>

        <section class="card">
            <div class="card-head"><h2>Schedule</h2><span class="badge" id="profileBadge">—</span></div>
            <div class="bell-list" id="bellList"></div>
            <div class="add-form">
                <input type="text" id="newLabel" class="field" placeholder="Bell name (e.g. Assembly)" maxlength="23">
                <div class="time-group" role="group" aria-label="Bell time">
                    <select id="newHour" class="field" aria-label="Hour"></select>
                    <span class="time-sep">:</span>
                    <select id="newMin" class="field" aria-label="Minute"></select>
                    <select id="newAmPm" class="field" aria-label="AM or PM"><option>AM</option><option>PM</option></select>
                </div>
                <select id="newFileSelect" class="field"></select>
                <button class="btn btn-primary" onclick="addBellEvent()">
                    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M12 5v14M5 12h14"/></svg>
                    Add
                </button>
            </div>
        </section>

        <section class="card">
            <div class="card-head"><h2>Audio Library</h2></div>
            <div class="storage">
                <div class="storage-head"><span>SD Storage</span><span id="storageText">Reading…</span></div>
                <div class="storage-track"><div id="storageBar"></div></div>
            </div>
            <div class="file-list" id="fileList"></div>
            <form id="uploadForm" method="POST" action="/upload?key=%ADMIN_KEY%" enctype="multipart/form-data">
                <label class="dropzone" id="dropzone" for="audiofile">
                    <span class="dz-icon">
                        <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M21 15v4a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2v-4"/><path d="M17 8l-5-5-5 5M12 3v13"/></svg>
                    </span>
                    <span style="min-width:0">
                        <span class="dz-title" id="dzTitle">Choose or drop an MP3</span>
                        <div class="dz-sub" id="dzSub">Max 3 MB · .mp3 only</div>
                    </span>
                </label>
                <input type="file" name="audiofile" id="audiofile" accept=".mp3" hidden required>
                <button type="submit" class="btn btn-primary btn-block">
                    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M21 15v4a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2v-4"/><path d="M17 8l-5-5-5 5M12 3v13"/></svg>
                    Upload Track
                </button>
            </form>
        </section>

        <footer class="foot">Automatic School Bell · v1.0</footer>
    </div>

    <div class="modal" id="holidayModal">
        <div class="modal-card">
            <div class="modal-head">
                <h3>Holidays</h3>
                <button class="icon-btn sm" onclick="closeHolidayModal()" aria-label="Close">
                    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M18 6 6 18M6 6l12 12"/></svg>
                </button>
            </div>
            <div class="cal-nav">
                <button class="icon-btn sm" onclick="changeMonth(-1)" aria-label="Previous month">
                    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="m15 18-6-6 6-6"/></svg>
                </button>
                <div id="calMonthTitle" class="mono">—</div>
                <button class="icon-btn sm" onclick="changeMonth(1)" aria-label="Next month">
                    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="m9 18 6-6-6-6"/></svg>
                </button>
            </div>
            <div class="cal-grid" id="calGrid"></div>
            <div class="modal-actions">
                <button class="btn btn-ghost" onclick="closeHolidayModal()">Cancel</button>
                <button class="btn btn-primary" onclick="saveHolidays()">Save</button>
            </div>
        </div>
    </div>

    <div class="modal" id="wifiModal">
        <div class="modal-card">
            <div class="modal-head">
                <h3>Wi-Fi</h3>
                <button class="icon-btn sm" onclick="closeWifiModal()" aria-label="Close">
                    <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M18 6 6 18M6 6l12 12"/></svg>
                </button>
            </div>
            <div class="wifi-status">
                <span class="wifi-status-icon" id="wifiStatusIcon"></span>
                <div style="min-width:0">
                    <div class="wifi-status-main" id="wifiStatusMain">—</div>
                    <div class="wifi-status-sub" id="wifiStatusSub"></div>
                </div>
            </div>
            <div class="wifi-form">
                <span class="fld-label">Change network</span>
                <input type="text" id="wifiSsid" class="field" placeholder="Wi-Fi network name">
                <input type="password" id="wifiPass" class="field" placeholder="Wi-Fi password">
                <div class="wifi-note" id="wifiNote">Saving reboots the device and disconnects this page.</div>
            </div>
            <div class="modal-actions">
                <button class="btn btn-ghost" onclick="closeWifiModal()">Cancel</button>
                <button class="btn btn-primary" onclick="saveWifi()">Save &amp; Reboot</button>
            </div>
        </div>
    </div>

    <script>
        const ADMIN_KEY = "%ADMIN_KEY%";

        const S = (p, o) => `<svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round">${p}</svg>`;
        const ICON = {
            bell: S('<path d="M6 8a6 6 0 0 1 12 0c0 7 3 9 3 9H3s3-2 3-9"/><path d="M10.3 21a1.94 1.94 0 0 0 3.4 0"/>'),
            sunrise: S('<path d="M12 2v7M4.9 10.9l1.4 1.4M2 18h2M20 18h2M17.7 12.3l1.4-1.4M22 22H2M8 6l4-4 4 4M16 18a4 4 0 0 0-8 0"/>'),
            coffee: S('<path d="M17 8h1a4 4 0 0 1 0 8h-1"/><path d="M3 8h14v9a4 4 0 0 1-4 4H7a4 4 0 0 1-4-4z"/><path d="M6 2v2M10 2v2M14 2v2"/>'),
            activity: S('<path d="M22 12h-4l-3 9L9 3l-3 9H2"/>'),
            pencil: S('<path d="M12 20h9"/><path d="M16.5 3.5a2.1 2.1 0 0 1 3 3L7 19l-4 1 1-4z"/>'),
            home: S('<path d="M3 9.5 12 3l9 6.5V20a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2z"/><path d="M9 22V12h6v10"/>'),
            book: S('<path d="M4 19.5A2.5 2.5 0 0 1 6.5 17H20"/><path d="M6.5 2H20v20H6.5A2.5 2.5 0 0 1 4 19.5v-15A2.5 2.5 0 0 1 6.5 2z"/>'),
            music: S('<path d="M9 18V5l12-2v13"/><circle cx="6" cy="18" r="3"/><circle cx="18" cy="16" r="3"/>'),
            trash: S('<path d="M3 6h18M8 6V4a2 2 0 0 1 2-2h4a2 2 0 0 1 2 2v2m3 0v14a2 2 0 0 1-2 2H7a2 2 0 0 1-2-2V6"/><path d="M10 11v6M14 11v6"/>'),
            play: '<svg viewBox="0 0 24 24" fill="currentColor"><path d="M6 4.5v15a1 1 0 0 0 1.5.86l12-7.5a1 1 0 0 0 0-1.72l-12-7.5A1 1 0 0 0 6 4.5z"/></svg>',
            sun: S('<circle cx="12" cy="12" r="4"/><path d="M12 2v2M12 20v2M4.9 4.9l1.4 1.4M17.7 17.7l1.4 1.4M2 12h2M20 12h2M4.9 19.1l1.4-1.4M17.7 6.3l1.4-1.4"/>'),
            moon: S('<path d="M21 12.8A9 9 0 1 1 11.2 3a7 7 0 0 0 9.8 9.8z"/>'),
            volOn: S('<path d="M11 5 6 9H2v6h4l5 4z"/><path d="M15.5 8.5a5 5 0 0 1 0 7M18.5 5.5a9 9 0 0 1 0 13"/>'),
            volOff: S('<path d="M11 5 6 9H2v6h4l5 4z"/><path d="M22 9l-6 6M16 9l6 6"/>'),
            wifi: S('<path d="M2 8.8a15 15 0 0 1 20 0"/><path d="M5 12.9a10 10 0 0 1 14 0"/><path d="M8.5 16.4a5 5 0 0 1 7 0"/><path d="M12 20h.01"/>'),
            wifiOff: S('<path d="M2 2l20 20"/><path d="M8.5 16.4a5 5 0 0 1 7 0"/><path d="M2 8.8a15 15 0 0 1 4.2-2.7"/><path d="M10.7 5c4-.4 8.1.9 11.3 3.8"/><path d="M16.9 11.2a10 10 0 0 1 2.2 1.7"/><path d="M5 12.9a10 10 0 0 1 5.2-2.8"/><path d="M12 20h.01"/>')
        };

        function iconForLabel(label) {
            const l = (label || '').toLowerCase();
            if (/prayer|assembly|anthem|morning/.test(l)) return ICON.sunrise;
            if (/lunch|break|recess|snack|tiffin/.test(l)) return ICON.coffee;
            if (/sport|game|pt|physical|play|drill/.test(l)) return ICON.activity;
            if (/exam|test|quiz/.test(l)) return ICON.pencil;
            if (/dispersal|home|closing|leave|final|end|over/.test(l)) return ICON.home;
            if (/period|class|lesson|p\d/.test(l)) return ICON.book;
            return ICON.bell;
        }

        /* ---------- Theme ---------- */
        function updateThemeIcon(t) {
            document.getElementById('themeToggle').innerHTML = (t === 'dark') ? ICON.sun : ICON.moon;
        }
        function applyTheme(t) {
            document.documentElement.setAttribute('data-theme', t);
            try { localStorage.setItem('asb-theme', t); } catch (e) {}
            updateThemeIcon(t);
        }
        function toggleTheme() {
            const cur = document.documentElement.getAttribute('data-theme') === 'dark' ? 'dark' : 'light';
            applyTheme(cur === 'dark' ? 'light' : 'dark');
        }

        let audioFiles = [];
        let scheduleEvents = [];
        let clockTime = null;
        let isMuted = false;
        let wifiState = { connected: false, ssid: '', ip: '', rssi: 0 };
        let tempMask = 0, calMonth = 0, calYear = 2026;

        function init() {
            updateThemeIcon(document.documentElement.getAttribute('data-theme'));
            renderMuteButton();
            renderWifiButton();
            populateTimePicker();
            startClock();
            pollBellStatus();
            pollWifi();
            fetchVolume();
            fetchStorage();
            refreshFiles().then(fetchSchedule);

            const vol = document.getElementById('volRange');
            const paint = v => { vol.style.background = `linear-gradient(90deg, var(--accent) ${v}%, var(--surface-3) ${v}%)`; };
            vol.addEventListener('input', e => { document.getElementById('volValue').innerText = e.target.value + '%'; paint(e.target.value); });
            vol.addEventListener('change', e => fetch(`/api/set-volume?val=${e.target.value}&key=${ADMIN_KEY}`));

            const fileInput = document.getElementById('audiofile');
            const dz = document.getElementById('dropzone');
            fileInput.addEventListener('change', () => {
                if (fileInput.files.length) {
                    document.getElementById('dzTitle').innerText = fileInput.files[0].name;
                    document.getElementById('dzSub').innerText = 'Ready — tap Upload Track';
                }
            });
            ['dragenter', 'dragover'].forEach(ev => dz.addEventListener(ev, e => { e.preventDefault(); dz.classList.add('drag'); }));
            ['dragleave', 'drop'].forEach(ev => dz.addEventListener(ev, e => { e.preventDefault(); dz.classList.remove('drag'); }));
            dz.addEventListener('drop', e => { if (e.dataTransfer.files.length) { fileInput.files = e.dataTransfer.files; fileInput.dispatchEvent(new Event('change')); } });
        }

        function pollBellStatus() {
            const tick = () => fetch('/api/bell-status').then(r => r.json()).then(d => {
                document.getElementById('bellBadge').classList.toggle('ringing', !!(d.playing || d.preBell));
                if (typeof d.muted === 'boolean') { isMuted = d.muted; renderMuteButton(); }
            }).catch(() => {});
            tick();
            setInterval(tick, 1000);
        }

        function startClock() {
            setInterval(() => { if (clockTime) { clockTime.setSeconds(clockTime.getSeconds() + 1); renderClock(); renderCountdown(); } }, 1000);
            setInterval(syncTime, 15000);
            syncTime();
        }
        function syncTime() {
            fetch('/time').then(r => r.json()).then(d => { clockTime = new Date(d.yr, d.mo - 1, d.d, d.h, d.m, d.s); renderClock(); renderCountdown(); });
        }
        function renderClock() {
            if (!clockTime) return;
            let h = clockTime.getHours();
            const m = String(clockTime.getMinutes()).padStart(2, '0');
            const s = String(clockTime.getSeconds()).padStart(2, '0');
            const ap = h >= 12 ? 'PM' : 'AM';
            h = h % 12 || 12;
            document.getElementById('liveClock').innerHTML =
                `${String(h).padStart(2, '0')}<span class="colon">:</span>${m}<span class="sec">:${s}</span><span class="ap">${ap}</span>`;
            const days = ['Sunday', 'Monday', 'Tuesday', 'Wednesday', 'Thursday', 'Friday', 'Saturday'];
            const mon = ['Jan', 'Feb', 'Mar', 'Apr', 'May', 'Jun', 'Jul', 'Aug', 'Sep', 'Oct', 'Nov', 'Dec'];
            document.getElementById('liveDate').innerText =
                `${days[clockTime.getDay()]}, ${mon[clockTime.getMonth()]} ${clockTime.getDate()}, ${clockTime.getFullYear()}`;
        }
        function renderCountdown() {
            const box = document.getElementById('heroNext');
            if (!clockTime || !scheduleEvents.length) { box.style.display = 'none'; return; }
            const now = clockTime.getHours() * 3600 + clockTime.getMinutes() * 60 + clockTime.getSeconds();
            let best = null, min = Infinity;
            scheduleEvents.forEach(e => { let d = (e.hour * 3600 + e.minute * 60) - now; if (d <= 0) d += 86400; if (d < min) { min = d; best = e; } });
            if (!best) { box.style.display = 'none'; return; }
            box.style.display = 'flex';
            let eh = best.hour; const ap = eh >= 12 ? 'PM' : 'AM'; eh = eh % 12 || 12;
            document.getElementById('nextBellTime').innerText = `${String(eh).padStart(2, '0')}:${String(best.minute).padStart(2, '0')} ${ap}`;
            document.getElementById('nextBellName').innerText = best.label && best.label.length ? best.label : best.file;
            const h = Math.floor(min / 3600), m = Math.floor((min % 3600) / 60), s = min % 60;
            document.getElementById('nextBellCountdown').innerText = `${String(h).padStart(2, '0')}:${String(m).padStart(2, '0')}:${String(s).padStart(2, '0')}`;
        }

        function fetchVolume() {
            fetch('/get-volume').then(r => r.text()).then(v => {
                const vol = document.getElementById('volRange');
                vol.value = v;
                document.getElementById('volValue').innerText = v + '%';
                vol.style.background = `linear-gradient(90deg, var(--accent) ${v}%, var(--surface-3) ${v}%)`;
            });
        }

        function fetchStorage() {
            fetch('/api/storage-info').then(r => r.json()).then(d => {
                if (d.offline) { document.getElementById('storageText').innerText = 'SD offline'; return; }
                const mb = b => (b / 1048576).toFixed(0);
                const pct = d.total ? (d.used / d.total * 100) : 0;
                document.getElementById('storageText').innerHTML = `<b>${mb(d.used)} MB</b> of ${mb(d.total)} MB`;
                document.getElementById('storageBar').style.width = pct.toFixed(1) + '%';
            }).catch(() => { document.getElementById('storageText').innerText = 'Unreadable'; });
        }

        function refreshFiles() {
            return fetch('/api/list-files').then(r => r.json()).then(files => {
                const list = document.getElementById('fileList');
                const sel = document.getElementById('newFileSelect');
                if (files.offline) { list.innerHTML = '<div class="empty">SD card unmounted.</div>'; return; }
                audioFiles = files;
                sel.innerHTML = files.length ? '' : '<option value="">No MP3 files</option>';
                files.forEach(f => { const o = document.createElement('option'); o.value = f; o.innerText = f; sel.appendChild(o); });
                if (!files.length) { list.innerHTML = '<div class="empty">No audio tracks yet — upload one below.</div>'; return; }
                list.innerHTML = '';
                files.forEach(f => {
                    const row = document.createElement('div');
                    row.className = 'file-item';
                    row.innerHTML = `<span class="file-ico">${ICON.music}</span><span class="file-name mono">${f}</span>
                        <span class="file-actions">
                            <button class="icon-btn sm play" onclick="playFile('${f}')" aria-label="Play">${ICON.play}</button>
                            <button class="icon-btn sm danger" onclick="deleteFile('${f}')" aria-label="Delete">${ICON.trash}</button>
                        </span>`;
                    list.appendChild(row);
                });
            });
        }
        function playFile(f) { fetch(`/api/play-file?file=${encodeURIComponent(f)}&key=${ADMIN_KEY}`, { method: 'POST' }).then(r => { if (!r.ok) alert('Play error.'); }); }
        function deleteFile(f) {
            if (!confirm(`Delete "${f}" from the SD card?`)) return;
            fetch(`/api/delete-file?file=${encodeURIComponent(f)}&key=${ADMIN_KEY}`, { method: 'POST' })
                .then(r => { if (r.ok) refreshFiles().then(() => { fetchSchedule(); fetchStorage(); }); else alert('Denied.'); });
        }

        function fetchSchedule() {
            fetch('/api/get-schedule').then(r => r.json()).then(d => {
                document.getElementById('profileBadge').innerText = d.profile;
                document.querySelectorAll('#profileTabs button').forEach(b => b.classList.toggle('active', b.dataset.profile === d.profile));
                scheduleEvents = d.events;
                renderCountdown();
                const list = document.getElementById('bellList');
                if (!d.events.length) { list.innerHTML = '<div class="empty">No bells in this profile yet — add one below.</div>'; return; }
                list.innerHTML = '';
                d.events.forEach((e, i) => {
                    let h = e.hour; const ap = h >= 12 ? 'PM' : 'AM'; h = h % 12 || 12;
                    const time = `${String(h).padStart(2, '0')}:${String(e.minute).padStart(2, '0')} ${ap}`;
                    const row = document.createElement('div');
                    row.className = 'bell-item';
                    row.style.animationDelay = (i * 35) + 'ms';
                    row.innerHTML = `<span class="bell-ico">${iconForLabel(e.label)}</span>
                        <div class="bell-info"><div class="bell-label">${e.label && e.label.length ? e.label : 'Bell'}</div><div class="bell-meta">${e.file}</div></div>
                        <span class="bell-time mono">${time}</span>
                        <button class="icon-btn sm danger" onclick="deleteBellEvent(${e.index})" aria-label="Remove">${ICON.trash}</button>`;
                    list.appendChild(row);
                });
            });
        }

        function changeProfile(name) { fetch(`/api/change-profile?name=${name}&key=${ADMIN_KEY}`, { method: 'POST' }).then(fetchSchedule); }

        function populateTimePicker() {
            const hourSel = document.getElementById('newHour');
            const minSel = document.getElementById('newMin');
            for (let h = 1; h <= 12; h++) hourSel.add(new Option(String(h).padStart(2, '0'), h));
            for (let m = 0; m < 60; m++) minSel.add(new Option(String(m).padStart(2, '0'), m));
            hourSel.value = '8'; minSel.value = '0';   // sensible default: 08:00 AM
        }

        function addBellEvent() {
            const f = document.getElementById('newFileSelect').value;
            const lbl = document.getElementById('newLabel').value || 'Bell';
            const h12 = parseInt(document.getElementById('newHour').value, 10);
            const minute = parseInt(document.getElementById('newMin').value, 10);
            const ampm = document.getElementById('newAmPm').value;
            if (!f) return alert('Pick a track first.');
            // Convert the 12-hour selection to the 24-hour value the firmware stores.
            let hour = h12 % 12;
            if (ampm === 'PM') hour += 12;
            if (scheduleEvents.some(e => e.hour === hour && e.minute === minute)) {
                const disp = `${String(h12).padStart(2, '0')}:${String(minute).padStart(2, '0')} ${ampm}`;
                return alert(`Duplicate bell: a bell is already scheduled at ${disp} in this profile.`);
            }
            fetch(`/api/add-bell?hour=${hour}&minute=${minute}&file=${encodeURIComponent(f)}&label=${encodeURIComponent(lbl)}&key=${ADMIN_KEY}`, { method: 'POST' })
                .then(r => {
                    if (r.ok) { document.getElementById('newLabel').value = ''; fetchSchedule(); }
                    else if (r.status === 409) alert('Duplicate bell: a bell already exists at that time.');
                    else alert('Failed: limit reached or unauthorized.');
                });
        }
        function deleteBellEvent(i) {
            if (!confirm('Remove this bell?')) return;
            fetch(`/api/delete-bell?index=${i}&key=${ADMIN_KEY}`, { method: 'POST' }).then(r => { if (r.ok) fetchSchedule(); });
        }

        function renderMuteButton() {
            const b = document.getElementById('muteBtn');
            b.classList.toggle('on', isMuted);
            b.innerHTML = (isMuted ? ICON.volOff : ICON.volOn) + (isMuted ? 'Unmute' : 'Mute');
        }
        function toggleMute() {
            isMuted = !isMuted;            // optimistic; the 1s poll reconciles with the device
            renderMuteButton();
            fetch(`/api/toggle-mute?key=${ADMIN_KEY}`, { method: 'POST' }).catch(() => {});
        }

        /* ---------- Wi-Fi ---------- */
        function renderWifiButton() {
            const b = document.getElementById('wifiBtn');
            b.classList.toggle('wifi-off', !wifiState.connected);
            b.innerHTML = wifiState.connected ? ICON.wifi : ICON.wifiOff;
            b.setAttribute('aria-label', wifiState.connected
                ? ('Wi-Fi connected' + (wifiState.ssid ? ' to ' + wifiState.ssid : ''))
                : 'Wi-Fi disconnected — tap to set up');
        }
        function pollWifi() {
            const tick = () => fetch('/api/wifi-status').then(r => r.json()).then(d => {
                wifiState = d;
                renderWifiButton();
                if (document.getElementById('wifiModal').classList.contains('open')) renderWifiModal();
            }).catch(() => {});
            tick();
            setInterval(tick, 4000);
        }
        function openWifiModal() { renderWifiModal(); document.getElementById('wifiModal').classList.add('open'); }
        function closeWifiModal() { document.getElementById('wifiModal').classList.remove('open'); }
        function renderWifiModal() {
            const s = wifiState;
            const ico = document.getElementById('wifiStatusIcon');
            ico.className = 'wifi-status-icon ' + (s.connected ? 'ok' : 'off');
            ico.innerHTML = s.connected ? ICON.wifi : ICON.wifiOff;
            document.getElementById('wifiStatusMain').innerText = s.connected
                ? ('Connected' + (s.ssid ? ' · ' + s.ssid : '')) : 'Not connected';
            document.getElementById('wifiStatusSub').innerText = s.connected
                ? [s.ip, (s.rssi ? s.rssi + ' dBm' : '')].filter(Boolean).join('  ·  ')
                : 'Device is in setup (hotspot) mode.';
            const ssidField = document.getElementById('wifiSsid');
            if (s.ssid && !ssidField.value) ssidField.value = s.ssid;
        }
        function saveWifi() {
            const ssid = document.getElementById('wifiSsid').value.trim();
            const pass = document.getElementById('wifiPass').value;
            if (!ssid) return alert('Enter a network name.');
            if (!confirm('Save Wi-Fi settings? The device will reboot and this page will disconnect.')) return;
            const body = new URLSearchParams({ ssid: ssid, pass: pass });
            fetch(`/save-wifi?key=${ADMIN_KEY}`, { method: 'POST', headers: { 'Content-Type': 'application/x-www-form-urlencoded' }, body: body }).catch(() => {});
            document.getElementById('wifiNote').innerText = 'Saved. Device is rebooting — reconnect to its network, then reload this page.';
        }

        /* ---------- Holidays ---------- */
        function openHolidayModal() {
            if (!clockTime) { alert('Clock not synced yet — please wait.'); return; }
            if (!calMonth) { calMonth = clockTime.getMonth() + 1; calYear = clockTime.getFullYear(); }
            fetch(`/api/get-holidays?month=${calMonth}`).then(r => r.json()).then(d => {
                tempMask = d.mask; renderCalendar(); document.getElementById('holidayModal').classList.add('open');
            });
        }
        function closeHolidayModal() { document.getElementById('holidayModal').classList.remove('open'); }
        function changeMonth(off) {
            calMonth += off;
            if (calMonth > 12) { calMonth = 1; calYear++; } else if (calMonth < 1) { calMonth = 12; calYear--; }
            openHolidayModal();
        }
        function renderCalendar() {
            const grid = document.getElementById('calGrid');
            grid.innerHTML = '';
            const months = ['January', 'February', 'March', 'April', 'May', 'June', 'July', 'August', 'September', 'October', 'November', 'December'];
            document.getElementById('calMonthTitle').innerText = `${months[calMonth - 1]} ${calYear}`;
            ['Su', 'Mo', 'Tu', 'We', 'Th', 'Fr', 'Sa'].forEach(d => { const c = document.createElement('div'); c.className = 'cal-dow'; c.innerText = d; grid.appendChild(c); });
            const first = new Date(calYear, calMonth - 1, 1).getDay();
            const total = new Date(calYear, calMonth, 0).getDate();
            for (let i = 0; i < first; i++) { const e = document.createElement('div'); e.className = 'cal-day empty'; grid.appendChild(e); }
            for (let d = 1; d <= total; d++) {
                const bit = d - 1;
                const cell = document.createElement('div');
                cell.className = 'cal-day' + ((tempMask & (1 << bit)) ? ' on' : '');
                cell.innerText = d;
                cell.onclick = () => { tempMask ^= (1 << bit); cell.classList.toggle('on'); };
                grid.appendChild(cell);
            }
        }
        function saveHolidays() {
            const mask = tempMask >>> 0;
            fetch(`/api/save-holidays?mask=${mask}&month=${calMonth}&year=${calYear}&key=${ADMIN_KEY}`, { method: 'POST' })
                .then(r => { if (r.ok) { closeHolidayModal(); fetchSchedule(); } else alert('Authorization failed.'); });
        }

        window.onload = init;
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
    <title>School Bell · Setup</title>
    <script>
        (function () {
            try {
                var t = localStorage.getItem('asb-theme');
                if (!t) t = (window.matchMedia && window.matchMedia('(prefers-color-scheme: dark)').matches) ? 'dark' : 'light';
                document.documentElement.setAttribute('data-theme', t);
            } catch (e) { document.documentElement.setAttribute('data-theme', 'light'); }
        })();
    </script>
    <style>
        :root, [data-theme="light"] {
            --bg: #f5f6f8; --bg-tint: rgba(79,70,229,0.06); --surface: #ffffff;
            --surface-2: #f2f4f7; --border: #e6e8ee; --text: #101828; --text-muted: #5a6472;
            --accent: #4f46e5; --accent-hover: #443dcc; --on-accent: #fff; --ring: rgba(79,70,229,0.32);
            --shadow: 0 1px 3px rgba(16,24,40,0.08), 0 20px 44px -22px rgba(16,24,40,0.3);
        }
        [data-theme="dark"] {
            --bg: #0a0c10; --bg-tint: rgba(124,120,255,0.08); --surface: #14171d;
            --surface-2: #1a1e26; --border: #262b34; --text: #eef1f6; --text-muted: #9aa4b2;
            --accent: #7c78ff; --accent-hover: #928fff; --on-accent: #0a0c10; --ring: rgba(124,120,255,0.4);
            --shadow: 0 1px 3px rgba(0,0,0,0.5), 0 24px 54px -24px rgba(0,0,0,0.75);
        }
        * { box-sizing: border-box; margin: 0; padding: 0; }
        body {
            font-family: -apple-system, BlinkMacSystemFont, "Segoe UI", Roboto, Helvetica, Arial, sans-serif;
            background: radial-gradient(900px 500px at 100% -10%, var(--bg-tint), transparent 60%), var(--bg);
            color: var(--text); min-height: 100vh; display: flex; align-items: center; justify-content: center;
            padding: 20px; -webkit-font-smoothing: antialiased;
        }
        .card { width: 100%; max-width: 400px; background: var(--surface); border: 1px solid var(--border); border-radius: 20px; padding: 26px; box-shadow: var(--shadow); }
        .badge { width: 46px; height: 46px; border-radius: 14px; display: flex; align-items: center; justify-content: center; margin-bottom: 16px; background: linear-gradient(160deg, var(--accent), var(--accent-hover)); color: var(--on-accent); }
        .badge svg { width: 24px; height: 24px; }
        h1 { font-size: 19px; font-weight: 700; letter-spacing: -0.01em; }
        .sub { color: var(--text-muted); font-size: 13.5px; margin-top: 6px; line-height: 1.5; }
        form { display: flex; flex-direction: column; gap: 11px; margin-top: 22px; }
        .field { height: 46px; padding: 0 14px; border-radius: 12px; border: 1px solid var(--border); background: var(--surface-2); color: var(--text); font-size: 14.5px; font-family: inherit; outline: none; transition: border-color .15s ease, box-shadow .15s ease; }
        .field:focus { border-color: var(--accent); box-shadow: 0 0 0 3px var(--ring); }
        .btn { height: 46px; border: none; border-radius: 12px; background: var(--accent); color: var(--on-accent); font-size: 14.5px; font-weight: 600; font-family: inherit; cursor: pointer; margin-top: 4px; transition: background-color .15s ease, transform .1s ease; }
        .btn:hover { background: var(--accent-hover); }
        .btn:active { transform: scale(0.99); }
    </style>
</head>
<body>
    <div class="card">
        <div class="badge">
            <svg viewBox="0 0 24 24" fill="none" stroke="currentColor" stroke-width="2" stroke-linecap="round" stroke-linejoin="round"><path d="M6 8a6 6 0 0 1 12 0c0 7 3 9 3 9H3s3-2 3-9"/><path d="M10.3 21a1.94 1.94 0 0 0 3.4 0"/></svg>
        </div>
        <h1>Connect to Wi-Fi</h1>
        <div class="sub">Link your School Bell to a network to unlock the full dashboard, live clock sync, and remote control.</div>
        <form action="/save-wifi" method="POST">
            <input type="text" name="ssid" placeholder="Wi-Fi network name" class="field" required>
            <input type="password" name="pass" placeholder="Wi-Fi password" class="field">
            <input type="password" name="key" placeholder="Admin key" class="field" required>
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
        char buf[96];
        snprintf(buf, sizeof(buf), "{\"playing\":%s,\"preBell\":%s,\"muted\":%s}",
                 playing ? "true" : "false", preBellActive ? "true" : "false",
                 systemMuted ? "true" : "false");
        request->send(200, "application/json", buf);
    });

    // Live Wi-Fi state powering the dashboard header indicator + settings panel.
    server.on("/api/wifi-status", HTTP_GET, [](AsyncWebServerRequest *request){
        bool conn = (WiFi.status() == WL_CONNECTED);
        String ssid = conn ? WiFi.SSID() : String("");
        if (ssid.length() == 0 && xSemaphoreTake(prefsMutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            ssid = prefs.getString("sta_ssid", "");
            xSemaphoreGive(prefsMutex);
        }
        String ip = conn ? WiFi.localIP().toString() : WiFi.softAPIP().toString();
        long rssi = conn ? WiFi.RSSI() : 0;
        String json = "{\"connected\":" + String(conn ? "true" : "false") +
                      ",\"ssid\":\"" + ssid + "\",\"ip\":\"" + ip + "\",\"rssi\":" + String(rssi) + "}";
        request->send(200, "application/json", json);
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
                bool duplicate = false;
                for (uint8_t i = 0; i < scheduleCount; i++) {
                    if (ramSchedule[i].hour == hr && ramSchedule[i].minute == mn) { duplicate = true; break; }
                }
                if (duplicate) {
                    xSemaphoreGive(spiAndRamMutex);
                    request->send(409, "text/plain", "Duplicate bell time");
                } else if (scheduleCount < MAX_EVENTS) {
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
