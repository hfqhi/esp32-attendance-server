#include "esp_camera.h"
#include "esp_http_server.h"
#include <lwip/sockets.h>
#include <WiFi.h>
#include <WebServer.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <Wire.h>
#include <Preferences.h>
#include "FS.h"
#include "SD_MMC.h"
#include "time.h"
#include <sys/time.h>
#include "driver/gpio.h"

// ==========================================
// 1. NETWORK & SERVER CONFIGURATION
// ==========================================
const char* WIFI_SSID     = "Fence";
const char* WIFI_PASSWORD = "fishie123";

// Replace 192.168.1.5 with your laptop's IPv4 address from `ipconfig`
const char* SERVER_BASE   = "http://10.119.56.236:5000";

// Philippine Standard Time (UTC+8)
const char* NTP_SERVER    = "pool.ntp.org";
const long  GMT_OFFSET    = 8 * 3600;
const int   DAYLIGHT_OFF  = 0;

// ==========================================
// 2. HARDWARE PINS (AI-THINKER ESP32-CAM)
// ==========================================
#define PWDN_GPIO_NUM     32
#define RESET_GPIO_NUM    -1
#define XCLK_GPIO_NUM      0
#define SIOD_GPIO_NUM     26
#define SIOC_GPIO_NUM     27
#define Y9_GPIO_NUM       35
#define Y8_GPIO_NUM       34
#define Y7_GPIO_NUM       39
#define Y6_GPIO_NUM       36
#define Y5_GPIO_NUM       21
#define Y4_GPIO_NUM       19
#define Y3_GPIO_NUM       18
#define Y2_GPIO_NUM        5
#define VSYNC_GPIO_NUM    25
#define HREF_GPIO_NUM     23
#define PCLK_GPIO_NUM     22
#define FLASH_LED_PIN      4
#define ONBOARD_LED_PIN   33

// Conflict-Free Peripheral Pins (MB102 + Level Shifter + I2C LCD + MM-FMD Buzzer)
#define LCD_SDA_PIN          13   // LV1 -> HV1 (LCD SDA)
#define LCD_SCL_PIN           3   // LV2 -> HV2 (LCD SCL)
#define BUZZER_PIN            1   // GPIO 1 (U0T) -> MM-FMD I/O
#define BUZZER_ACTIVE_LEVEL  LOW  // MM-FMD Low-Level Trigger: LOW = Beep
#define BUZZER_IDLE_LEVEL    HIGH // MM-FMD Low-Level Trigger: HIGH = Silent

// PCF8574 I2C Backpack Bit Mapping (Standard HD44780 Backpack)
#define PCF_RS 0x01
#define PCF_RW 0x02
#define PCF_EN 0x04
#define PCF_BL 0x08

WebServer camHttpServer(80);
httpd_handle_t streamHttpd = nullptr;
volatile bool isStreamingLive = false;
Preferences rtcPrefs;

uint8_t lcdI2CAddr = 0;
bool lcdAvailable = false;
bool buzzerAvailable = false;
bool sdAvailable = false;
bool serverReachable = false;
bool serverWebcamActive = false;
bool isFlushingOfflineBuffer = false;
bool httpServersStarted = false;
uint8_t serverFailStreak = 0;
const uint8_t SERVER_FAIL_THRESHOLD = 3;

unsigned long lastTelemetryMs = 0;
unsigned long lastSyncMs = 0;
unsigned long lastReconcileMs = 0;
unsigned long lastLcdClockMs = 0;
unsigned long lastLcdHardSyncMs = 0;
unsigned long lastAutonomousScanMs = 0;
unsigned long lastOfflineCheckMs = 0;
unsigned long lastOfflineSaveMs = 0;
unsigned long lastOfflineFlushAttemptMs = 0;
unsigned long lastNvsTimeSaveMs = 0;
unsigned long lastWifiReconnectMs = 0;
bool ntpInitialized = false;

const unsigned long TELEMETRY_INTERVAL_ONLINE_MS = 500;
const unsigned long TELEMETRY_INTERVAL_OFFLINE_MS = 1500;
const unsigned long SYNC_INTERVAL_MS = 2500;
const unsigned long RECONCILE_INTERVAL_MS = 60000;
const unsigned long LCD_CLOCK_INTERVAL_MS = 1000;
const unsigned long AUTONOMOUS_SCAN_INTERVAL_MS = 380;
const unsigned long OFFLINE_CHECK_INTERVAL_MS = 500;
const unsigned long OFFLINE_SAVE_COOLDOWN_MS = 3500;
const unsigned long OFFLINE_FLUSH_RETRY_MS = 3000;
const unsigned long PROMPT_MAX_HOLD_MS = 1200;
const int MAX_OFFLINE_BUFFER_FILES = 60;
const int MAX_OFFLINE_SYNC_BATCH = 12;

// LCD & Buzzer Live State
String currentClassStatus = "No Active Class";
String lcdLastRow1 = "";
String lcdLastRow2 = "";
bool lcdAlertActive = false;
unsigned long lcdAlertUntilMs = 0;
int lastHandledScanSeq = -1;
String lastAlignHint = "";
unsigned long lastAlignHintMs = 0;
String latestTelemetryPrompt = "";
unsigned long latestTelemetryPromptMs = 0;
String lastTelemetryPromptToken = "";
uint8_t lcdPromptPhase = 0;
int buzzerRemainingBeeps = 0;
unsigned long buzzerOnMs = 0;
unsigned long buzzerOffMs = 0;
unsigned long buzzerNextToggleMs = 0;
bool buzzerSounding = false;

// Empty-Room & Occupied-Scene Offline Presence Gate
uint8_t emptyRoomSample[64] = {0};
size_t emptyRoomFrameLen = 0;
uint8_t occupiedSample[64] = {0};
size_t occupiedFrameLen = 0;
uint8_t offlinePresenceHits = 0;
uint8_t offlineClearHits = 0;
bool offlineSubjectPresent = false;
unsigned long offlineOccupiedSinceMs = 0;
RTC_DATA_ATTR uint32_t bufferCounter = 1;

// ==========================================
// 3. PIN-LOCKED DIRECT PCF8574 16x2 LCD DRIVER (50 kHz)
// ==========================================
void pcfWriteExpander(uint8_t data) {
  if (lcdI2CAddr == 0) return;
  Wire.beginTransmission(lcdI2CAddr);
  Wire.write(data | PCF_BL);
  Wire.endTransmission();
}

void pcfPulseEnable(uint8_t data) {
  pcfWriteExpander(data | PCF_EN);
  delayMicroseconds(3);
  pcfWriteExpander(data & ~PCF_EN);
  delayMicroseconds(50);
}

void pcfWrite4Bits(uint8_t nibbleWithCtrl) {
  pcfWriteExpander(nibbleWithCtrl);
  delayMicroseconds(1);
  pcfPulseEnable(nibbleWithCtrl);
}

void lcdSendByte(uint8_t value, uint8_t mode) {
  uint8_t highNib = (value & 0xF0) | mode;
  uint8_t lowNib  = ((value << 4) & 0xF0) | mode;
  pcfWrite4Bits(highNib);
  pcfWrite4Bits(lowNib);
}

void lcdCommand(uint8_t cmd) {
  lcdSendByte(cmd, 0x00);
}

void lcdWriteChar(uint8_t ch) {
  lcdSendByte(ch, PCF_RS);
}

void lcdSetCursor(uint8_t col, uint8_t row) {
  uint8_t rowOffset = (row == 0) ? 0x00 : 0x40;
  lcdCommand(0x80 | (col + rowOffset));
}

void lcdBeginHardware(uint8_t addr) {
  lcdI2CAddr = addr;
  delay(100);
  pcfWriteExpander(0x00);
  delay(30);

  // HD44780 4-bit initialization handshake
  for (int pass = 0; pass < 2; pass++) {
    pcfWrite4Bits(0x30);
    delay(5);
    pcfWrite4Bits(0x30);
    delayMicroseconds(200);
    pcfWrite4Bits(0x30);
    delayMicroseconds(200);
    pcfWrite4Bits(0x20);
    delayMicroseconds(200);

    lcdCommand(0x28); // 4-bit bus, 2 lines, 5x8 font
    lcdCommand(0x08); // Display OFF
    lcdCommand(0x01); // Clear display
    delay(3);
    lcdCommand(0x06); // Entry mode: increment cursor, no shift
    lcdCommand(0x0C); // Display ON, cursor OFF, blink OFF
  }
}

String sanitizeLcdAscii(const String& text) {
  String clean = "";
  clean.reserve(text.length());
  for (size_t i = 0; i < text.length(); i++) {
    uint8_t c = (uint8_t)text[i];
    if (c >= 0x20 && c <= 0x7E) {
      clean += (char)c;
    }
  }
  return clean;
}

String fitLcd16(const String& text) {
  String out = sanitizeLcdAscii(text);
  if (out.length() > 16) {
    out = out.substring(0, 16);
  }
  while (out.length() < 16) {
    out += ' ';
  }
  return out;
}

void writeLcdLines(const String& row1, const String& row2, bool forceRewrite = false) {
  if (!lcdAvailable || lcdI2CAddr == 0) return;
  String r1 = fitLcd16(row1);
  String r2 = fitLcd16(row2);
  if (forceRewrite || r1 != lcdLastRow1) {
    lcdSetCursor(0, 0);
    for (int i = 0; i < 16; i++) {
      lcdWriteChar((uint8_t)r1[i]);
    }
    lcdLastRow1 = r1;
  }
  if (forceRewrite || r2 != lcdLastRow2) {
    lcdSetCursor(0, 1);
    for (int i = 0; i < 16; i++) {
      lcdWriteChar((uint8_t)r2[i]);
    }
    lcdLastRow2 = r2;
  }
}

uint8_t scanI2CBusOnPins(int sdaPin, int sclPin) {
  Wire.end();
  delay(10);
  Wire.begin(sdaPin, sclPin);
  Wire.setClock(50000); // 50 kHz across 4-channel bi-directional logic level shifter
  delay(20);

  for (uint8_t addr = 0x08; addr <= 0x77; addr++) {
    Wire.beginTransmission(addr);
    if (Wire.endTransmission() == 0) {
      return addr;
    }
  }
  return 0;
}

bool initI2CLcd() {
  int usedSda = LCD_SDA_PIN;
  int usedScl = LCD_SCL_PIN;
  uint8_t detectedAddr = 0;

  for (int attempt = 0; attempt < 5 && detectedAddr == 0; attempt++) {
    detectedAddr = scanI2CBusOnPins(LCD_SDA_PIN, LCD_SCL_PIN);
    if (detectedAddr != 0) {
      usedSda = LCD_SDA_PIN;
      usedScl = LCD_SCL_PIN;
      break;
    }
    detectedAddr = scanI2CBusOnPins(LCD_SCL_PIN, LCD_SDA_PIN);
    if (detectedAddr != 0) {
      usedSda = LCD_SCL_PIN;
      usedScl = LCD_SDA_PIN;
      break;
    }
    delay(60);
  }

  if (detectedAddr == 0) {
    Serial.println("[LCD] Not detected on I2C (SDA=13, SCL=3) — continuing headless.");
    return false;
  }

  lcdBeginHardware(detectedAddr);
  lcdAvailable = true;
  writeLcdLines("CPE-3B Scanner", "Connecting...");
  Serial.printf("[LCD] Initialized 16x2 at 0x%02X (SDA=%d, SCL=%d, 50kHz)\n", detectedAddr, usedSda, usedScl);
  return true;
}

// ==========================================
// 4. NON-BLOCKING MM-FMD LOW-LEVEL BUZZER & LCD FEEDBACK
// ==========================================
bool initBuzzer() {
  Serial.flush();
  Serial.end();
  delay(20);

  pinMode(BUZZER_PIN, INPUT_PULLUP);
  delayMicroseconds(500);
  int highState = digitalRead(BUZZER_PIN);

  pinMode(BUZZER_PIN, INPUT_PULLDOWN);
  delayMicroseconds(500);
  int lowState = digitalRead(BUZZER_PIN);

  Serial.begin(115200, SERIAL_8N1, -1, 1);
  delay(20);

  if (highState == LOW || lowState == HIGH) {
    buzzerAvailable = true;
    Serial.println("[BUZZER] MM-FMD Low-Level Buzzer detected on GPIO 1 (U0T).");
  } else {
    buzzerAvailable = false;
    Serial.println("[BUZZER] Not detected on GPIO 1 (U0T) — continuing silent.");
  }

  Serial.flush();
  Serial.end();
  delay(10);

  if (buzzerAvailable) {
    gpio_reset_pin((gpio_num_t)BUZZER_PIN);
    pinMode(BUZZER_PIN, OUTPUT);
    digitalWrite(BUZZER_PIN, BUZZER_IDLE_LEVEL);
  }
  return buzzerAvailable;
}

void serviceBuzzer() {
  if (!buzzerAvailable) return;
  if (buzzerRemainingBeeps <= 0 && !buzzerSounding) return;

  unsigned long now = millis();
  if ((long)(now - buzzerNextToggleMs) < 0) return;

  if (buzzerSounding) {
    digitalWrite(BUZZER_PIN, BUZZER_IDLE_LEVEL);
    buzzerSounding = false;
    if (buzzerRemainingBeeps > 0) {
      buzzerRemainingBeeps--;
    }
    if (buzzerRemainingBeeps > 0) {
      buzzerNextToggleMs = now + buzzerOffMs;
    }
  } else if (buzzerRemainingBeeps > 0) {
    digitalWrite(BUZZER_PIN, BUZZER_ACTIVE_LEVEL);
    buzzerSounding = true;
    buzzerNextToggleMs = now + buzzerOnMs;
  }
}

void triggerBuzzerPattern(int count, unsigned long onDurationMs, unsigned long offDurationMs) {
  if (!buzzerAvailable || count <= 0) return;
  buzzerRemainingBeeps = 0;
  buzzerSounding = false;
  buzzerOnMs = onDurationMs;
  buzzerOffMs = offDurationMs;
  buzzerRemainingBeeps = count;
  buzzerSounding = true;
  digitalWrite(BUZZER_PIN, BUZZER_ACTIVE_LEVEL);
  buzzerNextToggleMs = millis() + onDurationMs;
}

void showLcdScanAlert(const String& row1, const String& row2, unsigned long holdMs = 3200) {
  lcdAlertActive = true;
  lcdAlertUntilMs = millis() + holdMs;
  latestTelemetryPrompt = "";
  lastTelemetryPromptToken = "";
  lastAlignHint = "";
  writeLcdLines(row1, row2, true);
}

void showLcdAlignmentGuidance(const String& guidance) {
  if (guidance.length() == 0) return;
  unsigned long now = millis();
  if (lcdAlertActive && (long)(now - lcdAlertUntilMs) < 0) return;
  if (guidance == lastAlignHint && (now - lastAlignHintMs) < 400) return;
  lastAlignHint = guidance;
  lastAlignHintMs = now;
  latestTelemetryPrompt = guidance;
  latestTelemetryPromptMs = now;
  writeLcdLines("Scan Face Here", guidance);
}

void showLcdScannerPrompt(const String& prompt) {
  if (prompt.length() == 0) {
    latestTelemetryPrompt = "";
    lastTelemetryPromptToken = "";
    return;
  }
  unsigned long now = millis();
  if (lcdAlertActive && (long)(now - lcdAlertUntilMs) < 0) return;
  if (prompt != lastTelemetryPromptToken) {
    lastTelemetryPromptToken = prompt;
    latestTelemetryPrompt = prompt;
    latestTelemetryPromptMs = now;
    writeLcdLines("Scan Face Here", prompt);
  }
}

void handleScanFeedback(const String& status, const String& studentName, const String& subjectCode, const String& attStatus) {
  if (status.length() == 0 || status == "NO_FACE" || status == "IDLE" || status == "ERROR") return;

  String dispName = studentName.length() > 0 ? studentName : "Student";
  String subjTag = subjectCode.length() > 0 ? subjectCode : "CLASS";

  if (status == "LOGGED") {
    if (attStatus == "LATE") {
      showLcdScanAlert("LATE - " + subjTag, dispName, 3500);
      triggerBuzzerPattern(2, 120, 90);
    } else {
      showLcdScanAlert("PRESENT - " + subjTag, dispName, 3500);
      triggerBuzzerPattern(1, 160, 0);
    }
  } else if (status == "ALREADY_LOGGED") {
    showLcdScanAlert("ALREADY LOGGED", dispName, 3000);
    triggerBuzzerPattern(2, 75, 75);
  } else if (status == "NO_CLASS") {
    showLcdScanAlert("NO ACTIVE CLASS", dispName, 3000);
    triggerBuzzerPattern(2, 75, 75);
  } else if (status == "NOT_ENROLLED") {
    showLcdScanAlert("NOT ENROLLED", dispName, 3000);
    triggerBuzzerPattern(3, 85, 65);
  } else if (status == "UNKNOWN" || status == "SPOOF") {
    showLcdScanAlert("ACCESS DENIED", status == "SPOOF" ? "Spoof Blocked" : "Unknown Face", 3000);
    triggerBuzzerPattern(3, 100, 75);
  }
}

// ==========================================
// 5. CLOCK, NVS BACKUP, SERVER RTC SYNC & SD HELPERS
// ==========================================
void keepFlashGroundedOff() {
  pinMode(FLASH_LED_PIN, OUTPUT);
  digitalWrite(FLASH_LED_PIN, LOW);
}

void persistEpochToNvs(time_t epoch, bool forceImmediate = false) {
  if (epoch <= 1700000000) return;
  unsigned long nowMs = millis();
  if (!forceImmediate && (nowMs - lastNvsTimeSaveMs) < 60000) return;
  lastNvsTimeSaveMs = nowMs;
  if (rtcPrefs.begin("cpe3b_rtc", false)) {
    rtcPrefs.putULong("last_epoch", (uint32_t)epoch);
    rtcPrefs.end();
  }
}

void restoreClockFromNvsIfUnset() {
  setenv("TZ", "CST-8", 1);
  tzset();
  time_t nowEpoch = time(nullptr);
  if (nowEpoch > 1700000000) return;

  if (rtcPrefs.begin("cpe3b_rtc", true)) {
    uint32_t savedEpoch = rtcPrefs.getULong("last_epoch", 0);
    rtcPrefs.end();
    if (savedEpoch > 1700000000) {
      struct timeval tv = { .tv_sec = (time_t)savedEpoch, .tv_usec = 0 };
      settimeofday(&tv, nullptr);
    }
  }
}

void syncClockFromServerTime(const char* serverTimeStr) {
  if (!serverTimeStr || strlen(serverTimeStr) < 19) return;
  int yr = 0, mo = 0, dy = 0, hr = 0, mi = 0, sc = 0;
  if (sscanf(serverTimeStr, "%d-%d-%d %d:%d:%d", &yr, &mo, &dy, &hr, &mi, &sc) == 6 && yr >= 2024) {
    struct tm tmServer = {};
    tmServer.tm_year = yr - 1900;
    tmServer.tm_mon = mo - 1;
    tmServer.tm_mday = dy;
    tmServer.tm_hour = hr;
    tmServer.tm_min = mi;
    tmServer.tm_sec = sc;
    tmServer.tm_isdst = -1;

    setenv("TZ", "CST-8", 1);
    tzset();
    time_t epoch = mktime(&tmServer);
    if (epoch > 1700000000) {
      struct timeval tv = { .tv_sec = epoch, .tv_usec = 0 };
      settimeofday(&tv, nullptr);
      persistEpochToNvs(epoch, true);
    }
  }
}

void readClockSnapshot(String& dateIsoOut, String& timeFileOut, String& lcdLine2Out) {
  struct tm tinfo;
  if (getLocalTime(&tinfo, 15)) {
    time_t nowEpoch = time(nullptr);
    persistEpochToNvs(nowEpoch, false);

    char dIso[16], tFile[16], dayShort[8], monShort[8], dayNum[4], time12[12];
    strftime(dIso, sizeof(dIso), "%Y-%m-%d", &tinfo);
    strftime(tFile, sizeof(tFile), "%I-%M-%S%p", &tinfo);
    strftime(dayShort, sizeof(dayShort), "%a", &tinfo);
    strftime(monShort, sizeof(monShort), "%b", &tinfo);
    strftime(dayNum, sizeof(dayNum), "%d", &tinfo);

    int hr = tinfo.tm_hour % 12;
    if (hr == 0) hr = 12;
    const char* ampm = (tinfo.tm_hour >= 12) ? "PM" : "AM";
    snprintf(time12, sizeof(time12), "%d:%02d%s", hr, tinfo.tm_min, ampm);

    lcdLine2Out = String(dayShort) + " " + String(monShort) + String(dayNum) + " " + String(time12);
    dateIsoOut = String(dIso);
    timeFileOut = String(tFile);
  } else {
    char idxBuf[16];
    snprintf(idxBuf, sizeof(idxBuf), "SEQ-%04lu", (unsigned long)bufferCounter++);
    dateIsoOut = "0000-00-00";
    timeFileOut = String(idxBuf);
    lcdLine2Out = "SD Buffer Ready";
  }
}

void refreshIdleLcdDisplay() {
  if (!lcdAvailable || isFlushingOfflineBuffer) return;
  unsigned long now = millis();
  if (lcdAlertActive) {
    if ((long)(now - lcdAlertUntilMs) >= 0) {
      lcdAlertActive = false;
    } else {
      return;
    }
  }

  if (latestTelemetryPrompt.length() > 0) {
    if ((now - latestTelemetryPromptMs) < PROMPT_MAX_HOLD_MS) {
      writeLcdLines("Scan Face Here", latestTelemetryPrompt);
      return;
    }
    latestTelemetryPrompt = "";
    lastTelemetryPromptToken = "";
    lastAlignHint = "";
  }

  bool forceSync = (now - lastLcdHardSyncMs) >= 5000;
  if (forceSync) {
    lastLcdHardSyncMs = now;
  }

  String dateIso, timeFile, lcdLine2;
  readClockSnapshot(dateIso, timeFile, lcdLine2);
  lcdPromptPhase = (lcdPromptPhase + 1) % 3;

  if (!serverReachable) {
    if (lcdPromptPhase == 2) {
      writeLcdLines("Ready to Scan", "Offline Save SD", forceSync);
    } else {
      writeLcdLines("Offline Scanner", lcdLine2, forceSync);
    }
    return;
  }

  if (lcdPromptPhase == 2) {
    String subPrompt = (currentClassStatus == "No Active Class") ? "Look at Camera" : currentClassStatus;
    writeLcdLines("Ready to Scan", subPrompt, forceSync);
  } else {
    writeLcdLines(currentClassStatus, lcdLine2, forceSync);
  }
}

void ensureDir(const String& path) {
  if (!SD_MMC.exists(path)) {
    SD_MMC.mkdir(path);
  }
}

void ensureParentDirs(const String& filePath) {
  int slashIdx = 1;
  while ((slashIdx = filePath.indexOf('/', slashIdx)) != -1) {
    String subDir = filePath.substring(0, slashIdx);
    if (subDir.length() > 0 && !SD_MMC.exists(subDir)) {
      SD_MMC.mkdir(subDir);
    }
    slashIdx++;
  }
}

String urlEncodeParam(const String& str) {
  String encoded = "";
  const char* hex = "0123456789ABCDEF";
  for (size_t i = 0; i < str.length(); i++) {
    char c = str[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '/') {
      encoded += c;
    } else {
      encoded += '%';
      encoded += hex[(c >> 4) & 0x0F];
      encoded += hex[c & 0x0F];
    }
  }
  return encoded;
}

// ==========================================
// 6. EMPTY-ROOM & OCCUPIED-SCENE OFFLINE PRESENCE GATE
// ==========================================
void sampleFrameSignature(camera_fb_t* fb, uint8_t outSample[64]) {
  size_t usable = fb->len > 512 ? fb->len - 512 : fb->len;
  size_t step = usable / 64;
  if (step == 0) step = 1;
  for (int i = 0; i < 64; i++) {
    size_t idx = 256 + i * step;
    if (idx >= fb->len) idx = fb->len - 1;
    outSample[i] = fb->buf[idx];
  }
}

int compareFrameSignatures(const uint8_t a[64], const uint8_t b[64], int threshold = 22) {
  int diffCount = 0;
  for (int i = 0; i < 64; i++) {
    if (abs((int)a[i] - (int)b[i]) > threshold) {
      diffCount++;
    }
  }
  return diffCount;
}

bool hasSubjectPresenceOffline(camera_fb_t* fb) {
  if (!fb || fb->len < 1500) return false;

  uint8_t currSample[64];
  sampleFrameSignature(fb, currSample);

  if (emptyRoomFrameLen == 0) {
    memcpy(emptyRoomSample, currSample, 64);
    emptyRoomFrameLen = fb->len;
    offlinePresenceHits = 0;
    offlineClearHits = 0;
    offlineSubjectPresent = false;
    return false;
  }

  long emptyLenDiff = abs((long)fb->len - (long)emptyRoomFrameLen);
  bool differsFromEmpty = (emptyLenDiff > (long)(emptyRoomFrameLen * 0.06f)) ||
                          (compareFrameSignatures(currSample, emptyRoomSample, 20) >= 10);

  if (!offlineSubjectPresent) {
    if (differsFromEmpty) {
      offlinePresenceHits++;
      if (offlinePresenceHits >= 2) {
        offlineSubjectPresent = true;
        offlineOccupiedSinceMs = millis();
        offlinePresenceHits = 0;
        offlineClearHits = 0;
        memcpy(occupiedSample, currSample, 64);
        occupiedFrameLen = fb->len;
        return true;
      }
    } else {
      // Adapt empty-room baseline slowly when unoccupied
      for (int i = 0; i < 64; i++) {
        emptyRoomSample[i] = (uint8_t)((emptyRoomSample[i] * 3 + currSample[i]) / 4);
      }
      emptyRoomFrameLen = (emptyRoomFrameLen * 3 + fb->len) / 4;
      offlinePresenceHits = 0;
    }
    return false;
  }

  // Occupied state: reset as soon as student steps away so the next student can be captured
  if (!differsFromEmpty) {
    offlineClearHits++;
    if (offlineClearHits >= 2) {
      offlineSubjectPresent = false;
      offlinePresenceHits = 0;
      offlineClearHits = 0;
    }
    return false;
  }
  offlineClearHits = 0;

  // If a different person steps in without leaving the frame empty, re-arm after cooldown
  if ((millis() - offlineOccupiedSinceMs) > 4000) {
    long occLenDiff = abs((long)fb->len - (long)occupiedFrameLen);
    bool newSubjectInFrame = (occLenDiff > (long)(occupiedFrameLen * 0.08f)) ||
                             (compareFrameSignatures(currSample, occupiedSample, 22) >= 14);
    if (newSubjectInFrame) {
      offlineSubjectPresent = false;
      offlinePresenceHits = 1;
    }
  }
  return false;
}

// ==========================================
// 7. CAMERA & MICROSD INITIALIZATION (LOW-LATENCY)
// ==========================================
bool initCamera() {
  camera_config_t config;
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer   = LEDC_TIMER_0;
  config.pin_d0       = Y2_GPIO_NUM;
  config.pin_d1       = Y3_GPIO_NUM;
  config.pin_d2       = Y4_GPIO_NUM;
  config.pin_d3       = Y5_GPIO_NUM;
  config.pin_d4       = Y6_GPIO_NUM;
  config.pin_d5       = Y7_GPIO_NUM;
  config.pin_d6       = Y8_GPIO_NUM;
  config.pin_d7       = Y9_GPIO_NUM;
  config.pin_xclk     = XCLK_GPIO_NUM;
  config.pin_pclk     = PCLK_GPIO_NUM;
  config.pin_vsync    = VSYNC_GPIO_NUM;
  config.pin_href     = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn     = PWDN_GPIO_NUM;
  config.pin_reset    = RESET_GPIO_NUM;
  config.xclk_freq_hz = 20000000;
  config.pixel_format = PIXFORMAT_JPEG;

  bool hasPsram = psramFound();
  if (hasPsram) {
    config.frame_size   = FRAMESIZE_CIF;
    config.jpeg_quality = 12;
    config.fb_location  = CAMERA_FB_IN_PSRAM;
    config.fb_count     = 2;
    config.grab_mode    = CAMERA_GRAB_LATEST;
  } else {
    Serial.println("[CAM] PSRAM not detected — using DRAM CIF buffer.");
    config.frame_size   = FRAMESIZE_CIF;
    config.jpeg_quality = 12;
    config.fb_location  = CAMERA_FB_IN_DRAM;
    config.fb_count     = 1;
    config.grab_mode    = CAMERA_GRAB_WHEN_EMPTY;
  }

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK && !hasPsram) {
    config.frame_size   = FRAMESIZE_QVGA;
    config.jpeg_quality = 12;
    err = esp_camera_init(&config);
  }

  if (err != ESP_OK) {
    return false;
  }

  sensor_t* s = esp_camera_sensor_get();
  if (s != nullptr) {
    if (s->id.PID == OV3660_PID) {
      s->set_brightness(s, 1);
      s->set_saturation(s, -2);
    }
    s->set_hmirror(s, 0);
    s->set_vflip(s, 0);
  }

  for (int i = 0; i < 6; i++) {
    camera_fb_t* warmup = esp_camera_fb_get();
    if (warmup) esp_camera_fb_return(warmup);
    delay(25);
  }

  return true;
}

bool initMicroSD() {
  if (!SD_MMC.begin("/sdcard", true)) {
    keepFlashGroundedOff();
    Serial.println("[SD] Mount failed. Verify FAT32 format.");
    return false;
  }
  keepFlashGroundedOff();

  if (SD_MMC.cardType() == CARD_NONE) return false;

  ensureDir("/enrolled_faces");
  ensureDir("/captured_proofs");
  ensureDir("/attendance_logs");
  ensureDir("/offline_buffer");
  Serial.println("[SD] Ready (/captured_proofs, /attendance_logs, /enrolled_faces, /offline_buffer).");
  return true;
}

// ==========================================
// 8. OFFLINE BUFFERING & LOOP-FREE BATCH CLEANUP
// ==========================================
String extractBaseFilename(const String& rawPath) {
  int slashIdx = rawPath.lastIndexOf('/');
  return (slashIdx >= 0) ? rawPath.substring(slashIdx + 1) : rawPath;
}

void parseOfflineBufferTimestamp(const String& baseName, String& dateOut, String& timeOut) {
  dateOut = "";
  timeOut = "";
  if (!baseName.startsWith("BUF_")) return;

  int dotIdx = baseName.lastIndexOf('.');
  String stem = (dotIdx > 4) ? baseName.substring(4, dotIdx) : baseName.substring(4);
  int sepIdx = stem.indexOf('_');
  if (sepIdx > 0) {
    dateOut = stem.substring(0, sepIdx);
    timeOut = stem.substring(sepIdx + 1);
  }
}

void bufferFrameOnlyWhenOffline(camera_fb_t* fb, const String& dateIso, const String& timeFile) {
  if (!sdAvailable || !fb) return;
  if (millis() - lastOfflineSaveMs < OFFLINE_SAVE_COOLDOWN_MS) return;

  File root = SD_MMC.open("/offline_buffer");
  int count = 0;
  if (root && root.isDirectory()) {
    File f = root.openNextFile();
    while (f) { count++; f.close(); f = root.openNextFile(); }
    root.close();
  }
  if (count >= MAX_OFFLINE_BUFFER_FILES) return;

  String fullPath = "/offline_buffer/BUF_" + dateIso + "_" + timeFile + ".jpg";
  File img = SD_MMC.open(fullPath, FILE_WRITE);
  if (img) {
    img.write(fb->buf, fb->len);
    img.flush();
    img.close();
    lastOfflineSaveMs = millis();
    showLcdScanAlert("OFFLINE SAVED", timeFile, 2200);
    triggerBuzzerPattern(1, 130, 0);
  }
  keepFlashGroundedOff();
}

void flushAndDeleteOfflineBufferToServer() {
  if (!sdAvailable || WiFi.status() != WL_CONNECTED || isFlushingOfflineBuffer) return;
  unsigned long now = millis();
  if ((now - lastOfflineFlushAttemptMs) < OFFLINE_FLUSH_RETRY_MS) return;
  lastOfflineFlushAttemptMs = now;

  // 1. Collect filenames first and close directory handle before deleting any files
  String batchNames[MAX_OFFLINE_SYNC_BATCH];
  int batchCount = 0;
  bool hasMoreFiles = false;

  File root = SD_MMC.open("/offline_buffer");
  if (!root || !root.isDirectory()) return;

  File entry = root.openNextFile();
  while (entry) {
    if (!entry.isDirectory()) {
      String baseName = extractBaseFilename(String(entry.name()));
      if (baseName.length() > 0 && !baseName.startsWith(".")) {
        if (batchCount < MAX_OFFLINE_SYNC_BATCH) {
          batchNames[batchCount++] = baseName;
        } else {
          hasMoreFiles = true;
        }
      }
    }
    entry.close();
    entry = root.openNextFile();
  }
  root.close();

  if (batchCount == 0) return;

  // 2. Upload each file using normalized /offline_buffer/<baseName> path and delete upon completion
  isFlushingOfflineBuffer = true;
  writeLcdLines("SYNCING OFFLINE", "Please Wait...", true);

  int loggedCount = 0;
  int processedCount = 0;

  for (int i = 0; i < batchCount; i++) {
    serviceBuzzer();
    String baseName = batchNames[i];
    String fullPath = "/offline_buffer/" + baseName;
    if (!SD_MMC.exists(fullPath)) continue;

    File imgFile = SD_MMC.open(fullPath, FILE_READ);
    if (!imgFile) {
      SD_MMC.remove(fullPath);
      continue;
    }

    size_t fsize = imgFile.size();
    uint8_t* buf = (uint8_t*)ps_malloc(fsize);
    if (!buf) buf = (uint8_t*)malloc(fsize);

    if (!buf || fsize == 0) {
      imgFile.close();
      if (buf) free(buf);
      SD_MMC.remove(fullPath);
      continue;
    }

    size_t bytesRead = imgFile.read(buf, fsize);
    imgFile.close();

    if (bytesRead == 0) {
      free(buf);
      SD_MMC.remove(fullPath);
      continue;
    }

    String capDate, capTime;
    parseOfflineBufferTimestamp(baseName, capDate, capTime);

    HTTPClient http;
    http.begin(String(SERVER_BASE) + "/api/esp32/sync_offline");
    http.addHeader("Content-Type", "image/jpeg");
    http.addHeader("X-Camera-Source", "esp32");
    if (capDate.length() > 0) http.addHeader("X-Capture-Date", capDate);
    if (capTime.length() > 0) http.addHeader("X-Capture-Time", capTime);
    http.setConnectTimeout(1500);
    http.setTimeout(4000);

    int code = http.POST(buf, bytesRead);
    String respBody = (code == 200) ? http.getString() : "";
    http.end();
    free(buf);

    if (code == 200 || code == 400) {
      SD_MMC.remove(fullPath);
      processedCount++;
      if (code == 200 && respBody.indexOf("\"LOGGED\"") >= 0) {
        loggedCount++;
      }
    } else {
      // Server temporarily unreachable; stop batch and retry later
      break;
    }
    yield();
  }

  isFlushingOfflineBuffer = false;
  if (hasMoreFiles) {
    lastOfflineFlushAttemptMs = 0;
  }

  if (loggedCount > 0) {
    showLcdScanAlert("SYNCED OFFLINE", String(loggedCount) + " Attended", 2600);
    triggerBuzzerPattern(1, 150, 0);
  } else if (processedCount > 0) {
    showLcdScanAlert("SYNCED OFFLINE", String(processedCount) + " Processed", 2000);
  }
  keepFlashGroundedOff();
}

bool markServerSuccess() {
  bool wasOffline = !serverReachable;
  serverFailStreak = 0;
  serverReachable = true;
  return wasOffline;
}

void markServerFailure() {
  if (serverFailStreak < SERVER_FAIL_THRESHOLD) {
    serverFailStreak++;
  }
  if (serverFailStreak >= SERVER_FAIL_THRESHOLD) {
    serverReachable = false;
  }
}

// ==========================================
// 9. AUTONOMOUS DIRECT SCANNER (WORKS WITHOUT WEB DASHBOARD)
// ==========================================
void runAutonomousServerScan() {
  if (isFlushingOfflineBuffer || serverWebcamActive) return;
  if (WiFi.status() != WL_CONNECTED) {
    serverFailStreak = SERVER_FAIL_THRESHOLD;
    serverReachable = false;
    return;
  }

  camera_fb_t* fb = esp_camera_fb_get();
  if (!fb) return;

  HTTPClient http;
  http.begin(String(SERVER_BASE) + "/api/verify_frame");
  http.addHeader("Content-Type", "image/jpeg");
  http.addHeader("X-Camera-Source", "esp32");
  http.setConnectTimeout(serverReachable ? 800 : 400);
  http.setTimeout(serverReachable ? 1800 : 600);

  int code = http.POST(fb->buf, fb->len);
  String payload = (code == 200) ? http.getString() : "";
  http.end();

  if (code == 200) {
    bool wasOffline = markServerSuccess();
    if (wasOffline) {
      offlineSubjectPresent = false;
      emptyRoomFrameLen = 0;
      esp_camera_fb_return(fb);
      flushAndDeleteOfflineBufferToServer();
      keepFlashGroundedOff();
      return;
    }

    JsonDocument doc;
    if (!deserializeJson(doc, payload)) {
      const char* clsStatus = doc["class_status"] | "";
      if (strlen(clsStatus) > 0) {
        currentClassStatus = String(clsStatus);
      }

      int scanSeq      = doc["scan_seq"] | -1;
      String status    = doc["status"] | "";
      String stuName   = doc["student_name"] | "";
      String subjCode  = doc["subject_code"] | "";
      String attStatus = doc["attendance_status"] | status;
      String alignHint = doc["alignment_hint"] | "";

      bool isNewEvent = true;
      if (scanSeq >= 0) {
        if (scanSeq < lastHandledScanSeq) {
          lastHandledScanSeq = scanSeq;
        } else if (scanSeq > lastHandledScanSeq) {
          lastHandledScanSeq = scanSeq;
        } else {
          isNewEvent = false;
        }
      }

      if (status == "UNKNOWN" && stuName.length() == 0) {
        stuName = "Unknown Face";
      } else if (status == "SPOOF" && stuName.length() == 0) {
        stuName = "Spoof Blocked";
      }

      if (isNewEvent && status != "NO_FACE" && status != "ERROR" && status.length() > 0) {
        handleScanFeedback(status, stuName, subjCode, attStatus);
      } else if (status == "NO_FACE") {
        if (alignHint.length() > 0) {
          showLcdAlignmentGuidance(alignHint);
        } else {
          latestTelemetryPrompt = "";
          lastTelemetryPromptToken = "";
        }
      }
    }
  } else {
    markServerFailure();
    if (!serverReachable && sdAvailable && hasSubjectPresenceOffline(fb)) {
      String dateIso, timeFile, lcdLine2;
      readClockSnapshot(dateIso, timeFile, lcdLine2);
      bufferFrameOnlyWhenOffline(fb, dateIso, timeFile);
    }
  }

  esp_camera_fb_return(fb);
  keepFlashGroundedOff();
}

// ==========================================
// 10. FAST ZERO-DELAY TELEMETRY & 1:1 MICROSD SYNC
// ==========================================
void pollFastTelemetry() {
  if (isFlushingOfflineBuffer) return;
  if (WiFi.status() != WL_CONNECTED) {
    serverFailStreak = SERVER_FAIL_THRESHOLD;
    serverReachable = false;
    return;
  }

  HTTPClient http;
  http.begin(String(SERVER_BASE) + "/api/esp32/telemetry");
  http.setConnectTimeout(serverReachable ? 800 : 400);
  http.setTimeout(serverReachable ? 800 : 400);

  int code = http.GET();
  if (code == 200) {
    bool wasOffline = markServerSuccess();

    JsonDocument doc;
    if (!deserializeJson(doc, http.getString())) {
      serverWebcamActive = doc["pause_autonomous"] | false;
      const char* clsStatus = doc["class_status"] | "";
      if (strlen(clsStatus) > 0) {
        currentClassStatus = String(clsStatus);
      }

      JsonObject lastScan = doc["last_scan"];
      if (!lastScan.isNull()) {
        const char* scanPrompt = lastScan["prompt"] | "";
        if (strlen(scanPrompt) > 0) {
          showLcdScannerPrompt(String(scanPrompt));
        } else {
          latestTelemetryPrompt = "";
        }

        int seq = lastScan["seq"] | 0;
        if (seq < lastHandledScanSeq) {
          lastHandledScanSeq = 0;
        }
        if (lastHandledScanSeq < 0) {
          lastHandledScanSeq = seq;
        } else if (seq > lastHandledScanSeq) {
          lastHandledScanSeq = seq;
          String sStatus = lastScan["status"] | "";
          String sName   = lastScan["student_name"] | "";
          String sSubj   = lastScan["subject_code"] | "";
          String sAtt    = lastScan["attendance_status"] | "";
          handleScanFeedback(sStatus, sName, sSubj, sAtt);
        }
      }
    }

    http.end();
    if (wasOffline) {
      flushAndDeleteOfflineBufferToServer();
    }
    return;
  } else {
    markServerFailure();
  }

  http.end();
}

void acknowledgeSyncTask(int taskId) {
  HTTPClient ack;
  ack.begin(String(SERVER_BASE) + "/api/esp32/sync_ack");
  ack.addHeader("Content-Type", "application/json");
  ack.setTimeout(800);
  ack.POST("{\"id\":" + String(taskId) + "}");
  ack.end();
}

bool downloadFileFromServerToSd(const String& localRelPath, const String& sdPath) {
  if (!sdAvailable) return false;
  ensureParentDirs(sdPath);

  HTTPClient dl;
  String url = String(SERVER_BASE) + "/api/esp32/download_sync_file?path=" + urlEncodeParam(localRelPath);
  dl.begin(url);
  dl.setTimeout(2000);

  int code = dl.GET();
  if (code == 200) {
    if (SD_MMC.exists(sdPath)) {
      SD_MMC.remove(sdPath);
    }
    File out = SD_MMC.open(sdPath, FILE_WRITE);
    if (out) {
      dl.writeToStream(&out);
      out.flush();
      out.close();
      dl.end();
      keepFlashGroundedOff();
      return true;
    }
  } else if (code == 404) {
    dl.end();
    return true;
  }
  dl.end();
  keepFlashGroundedOff();
  return false;
}

void processPendingSdSyncTasks() {
  if (WiFi.status() != WL_CONNECTED || isFlushingOfflineBuffer) return;

  HTTPClient http;
  http.begin(String(SERVER_BASE) + "/api/esp32/sync_tasks");
  http.setTimeout(900);

  if (http.GET() == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, http.getString())) {
      const char* clsStatus = doc["class_status"] | "";
      if (strlen(clsStatus) > 0) {
        currentClassStatus = String(clsStatus);
      }

      if (sdAvailable) {
        JsonArray tasks = doc["tasks"].as<JsonArray>();
        for (JsonObject t : tasks) {
          serviceBuzzer();
          int taskId          = t["id"] | -1;
          String action       = t["action"] | "";
          String sdPath       = t["sd_path"] | "";
          String localRelPath = t["local_rel_path"] | "";

          if (taskId < 0 || sdPath.length() == 0) continue;

          bool ok = false;
          if (action == "DOWNLOAD_FILE") {
            ok = downloadFileFromServerToSd(localRelPath, sdPath);
          } else if (action == "DELETE_FILE") {
            if (SD_MMC.exists(sdPath)) {
              SD_MMC.remove(sdPath);
            }
            ok = true;
          }

          if (ok) {
            acknowledgeSyncTask(taskId);
          }
        }
      }
    }
  }
  http.end();
  keepFlashGroundedOff();
}

void reconcileFullSdManifest() {
  if (!sdAvailable || WiFi.status() != WL_CONNECTED || isFlushingOfflineBuffer) return;

  HTTPClient http;
  http.begin(String(SERVER_BASE) + "/api/esp32/reconcile_manifest");
  http.setTimeout(1500);

  if (http.GET() == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, http.getString())) {
      JsonArray files = doc["files"].as<JsonArray>();
      for (JsonObject f : files) {
        String sdPath       = f["sd_path"] | "";
        String localRelPath = f["local_rel_path"] | "";
        bool overwrite      = f["overwrite"] | false;

        if (sdPath.length() == 0 || localRelPath.length() == 0) continue;

        if (overwrite || !SD_MMC.exists(sdPath)) {
          downloadFileFromServerToSd(localRelPath, sdPath);
          serviceBuzzer();
          yield();
        }
      }
    }
  }
  http.end();
  keepFlashGroundedOff();
}

bool sendHeartbeatToServer() {
  if (WiFi.status() != WL_CONNECTED) {
    serverFailStreak = SERVER_FAIL_THRESHOLD;
    serverReachable = false;
    return false;
  }

  HTTPClient http;
  http.begin(String(SERVER_BASE) + "/api/esp32/register");
  http.addHeader("Content-Type", "application/json");
  http.setConnectTimeout(serverReachable ? 900 : 400);
  http.setTimeout(serverReachable ? 1000 : 450);

  String body = "{\"ip\":\"" + WiFi.localIP().toString() + "\"}";
  int code = http.POST(body);
  if (code == 200) {
    JsonDocument doc;
    if (!deserializeJson(doc, http.getString())) {
      serverWebcamActive = doc["pause_autonomous"] | false;
      const char* clsStatus = doc["class_status"] | "";
      if (strlen(clsStatus) > 0) {
        currentClassStatus = String(clsStatus);
      }
      const char* srvTime = doc["server_time"] | "";
      if (strlen(srvTime) > 0) {
        syncClockFromServerTime(srvTime);
      }
    }
  }
  http.end();

  bool wasOffline = false;
  if (code == 200) {
    wasOffline = markServerSuccess();
  } else {
    markServerFailure();
  }

  if (serverReachable) {
    // Always drain any buffered offline files whenever server is reachable
    flushAndDeleteOfflineBufferToServer();
    if (wasOffline) {
      processPendingSdSyncTasks();
      reconcileFullSdManifest();
    }
  }
  return serverReachable;
}

// ==========================================
// 11. HIGH-SPEED WEB DASHBOARD STREAMING ENDPOINTS
// ==========================================
void handleSingleCapture() {
  camera_fb_t* fb = esp_camera_fb_get();
  if (!fb) {
    camHttpServer.send(503, "text/plain", "Camera capture failed");
    return;
  }
  camHttpServer.sendHeader("Access-Control-Allow-Origin", "*");
  camHttpServer.sendHeader("Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");
  camHttpServer.send_P(200, "image/jpeg", (const char*)fb->buf, fb->len);
  esp_camera_fb_return(fb);
}

#define STREAM_PART_BOUNDARY "123456789000000000000987654321"
static const char* STREAM_CONTENT_TYPE = "multipart/x-mixed-replace;boundary=" STREAM_PART_BOUNDARY;
static const char* STREAM_PART_FULL_FMT = "\r\n--" STREAM_PART_BOUNDARY "\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n";

static esp_err_t streamHandler(httpd_req_t* req) {
  camera_fb_t* fb = nullptr;
  esp_err_t res = ESP_OK;
  char partBuf[128];

  int sockfd = httpd_req_to_sockfd(req);
  if (sockfd >= 0) {
    int nodelay = 1;
    setsockopt(sockfd, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
  }

  res = httpd_resp_set_type(req, STREAM_CONTENT_TYPE);
  if (res != ESP_OK) return res;
  httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
  httpd_resp_set_hdr(req, "Cache-Control", "no-store, no-cache, must-revalidate, max-age=0");

  isStreamingLive = true;
  while (true) {
    fb = esp_camera_fb_get();
    if (!fb) {
      res = ESP_FAIL;
    } else {
      size_t hlen = snprintf(partBuf, sizeof(partBuf), STREAM_PART_FULL_FMT, (unsigned int)fb->len);
      res = httpd_resp_send_chunk(req, partBuf, hlen);
      if (res == ESP_OK) {
        res = httpd_resp_send_chunk(req, (const char*)fb->buf, fb->len);
      }
      esp_camera_fb_return(fb);
      fb = nullptr;
    }
    if (res != ESP_OK) {
      break;
    }
    taskYIELD();
  }
  isStreamingLive = false;
  return res;
}

void startCameraStreamServer() {
  if (streamHttpd != nullptr) return;
  httpd_config_t config = HTTPD_DEFAULT_CONFIG();
  config.server_port = 81;
  config.ctrl_port = 32769;
  config.max_uri_handlers = 4;
  config.max_open_sockets = 4;
  config.lru_purge_enable = true;
  config.task_priority = tskIDLE_PRIORITY + 5;
  config.stack_size = 6144;

  httpd_uri_t streamUri = {
    .uri      = "/stream",
    .method   = HTTP_GET,
    .handler  = streamHandler,
    .user_ctx = nullptr
  };

  if (httpd_start(&streamHttpd, &config) == ESP_OK) {
    httpd_register_uri_handler(streamHttpd, &streamUri);
  }
}

void ensureNetworkServersStarted() {
  if (httpServersStarted || WiFi.status() != WL_CONNECTED) return;
  WiFi.setSleep(false);
  camHttpServer.on("/capture", HTTP_GET, handleSingleCapture);
  camHttpServer.begin();
  startCameraStreamServer();
  httpServersStarted = true;
  if (!ntpInitialized) {
    configTime(GMT_OFFSET, DAYLIGHT_OFF, NTP_SERVER);
    ntpInitialized = true;
  }
  Serial.printf("[WIFI] HTTP & MJPEG servers ready at http://%s\n", WiFi.localIP().toString().c_str());
}

// ==========================================
// 12. SETUP & MAIN LOOP
// ==========================================
void setup() {
  keepFlashGroundedOff();
  restoreClockFromNvsIfUnset();

  // TX-only on GPIO 1 (RX = -1) so UART0 never hijacks GPIO 3 (I2C SCL)
  Serial.begin(115200, SERIAL_8N1, -1, 1);
  delay(200);
  Serial.println("\n=== CPE-3B Attendance System ESP32-CAM Node ===");

  pinMode(ONBOARD_LED_PIN, OUTPUT);
  digitalWrite(ONBOARD_LED_PIN, HIGH);

  bool camOk = initCamera();
  initI2CLcd();

  if (!camOk) {
    Serial.println("[FATAL] Camera init failed.");
    writeLcdLines("CAMERA ERROR", "Check OV2640");
    while (true) delay(1000);
  }

  sdAvailable = initMicroSD();
  keepFlashGroundedOff();

  WiFi.mode(WIFI_STA);
  WiFi.setSleep(false);
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.printf("[WIFI] Connecting to %s", WIFI_SSID);

  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 25) {
    delay(400);
    Serial.print(".");
    attempts++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.printf("\n[WIFI] Online at http://%s\n", WiFi.localIP().toString().c_str());
    ensureNetworkServersStarted();

    if (sendHeartbeatToServer()) {
      pollFastTelemetry();
      processPendingSdSyncTasks();
      reconcileFullSdManifest();
    }
  } else {
    Serial.println("\n[WIFI] Offline — autonomous SD capture active");
  }

  // Hand GPIO 1 (U0T) over to the MM-FMD Low-Level Buzzer after LCD & Wi-Fi init
  initBuzzer();

  if (WiFi.status() == WL_CONNECTED) {
    String readyTop = serverReachable ? "CPE-3B Ready" : "Server Offline";
    showLcdScanAlert(readyTop, WiFi.localIP().toString(), 2500);
    triggerBuzzerPattern(serverReachable ? 1 : 2, 110, 80);
  } else {
    showLcdScanAlert("Offline Scanner", sdAvailable ? "SD Ready" : "No SD Card", 2500);
    triggerBuzzerPattern(2, 110, 80);
  }

  keepFlashGroundedOff();
}

void loop() {
  serviceBuzzer();

  if (WiFi.status() == WL_CONNECTED) {
    ensureNetworkServersStarted();

    camHttpServer.handleClient();
    yield();

    if (isStreamingLive) {
      unsigned long telemInterval = serverReachable ? TELEMETRY_INTERVAL_ONLINE_MS : TELEMETRY_INTERVAL_OFFLINE_MS;
      if (millis() - lastTelemetryMs >= telemInterval) {
        lastTelemetryMs = millis();
        pollFastTelemetry();
      }
    }

    unsigned long syncInterval = isStreamingLive ? 10000 : SYNC_INTERVAL_MS;
    if (millis() - lastSyncMs >= syncInterval) {
      lastSyncMs = millis();
      if (sendHeartbeatToServer() && !isStreamingLive && !serverWebcamActive) {
        processPendingSdSyncTasks();
      }
    }

    // Autonomous scanner runs when dashboard stream and webcam are both off
    if (!isStreamingLive && !serverWebcamActive && (millis() - lastAutonomousScanMs >= AUTONOMOUS_SCAN_INTERVAL_MS)) {
      lastAutonomousScanMs = millis();
      runAutonomousServerScan();
    }

    if (!isStreamingLive && !serverWebcamActive && (millis() - lastReconcileMs >= RECONCILE_INTERVAL_MS)) {
      lastReconcileMs = millis();
      if (serverReachable) {
        reconcileFullSdManifest();
      }
    }
  } else {
    serverFailStreak = SERVER_FAIL_THRESHOLD;
    serverReachable = false;
    if (millis() - lastWifiReconnectMs >= 15000) {
      lastWifiReconnectMs = millis();
      WiFi.reconnect();
    }
  }

  if (millis() - lastLcdClockMs >= LCD_CLOCK_INTERVAL_MS) {
    lastLcdClockMs = millis();
    refreshIdleLcdDisplay();
  }

  // Autonomous offline MicroSD buffering whenever server is unreachable or Wi-Fi is off
  if (!serverReachable && (millis() - lastOfflineCheckMs >= OFFLINE_CHECK_INTERVAL_MS)) {
    lastOfflineCheckMs = millis();
    camera_fb_t* fb = esp_camera_fb_get();
    if (fb) {
      if (hasSubjectPresenceOffline(fb)) {
        String dateIso, timeFile, lcdLine2;
        readClockSnapshot(dateIso, timeFile, lcdLine2);
        bufferFrameOnlyWhenOffline(fb, dateIso, timeFile);
      }
      esp_camera_fb_return(fb);
    }
  }
}