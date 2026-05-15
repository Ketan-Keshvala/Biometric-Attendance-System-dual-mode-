/*
  ============================================================
  ESP32 Merged Project — Professional Edition
  ============================================================
  Features:
    1. Biometric Fingerprint Attendance System
    2. Room Occupancy Tracker (runs in background + live view)
    3. Face Attendance trigger for laptop camera app

  Hardware:
    - ESP32 Dev Module
    - Fingerprint sensor R305/R307 on Serial2:
        sensor TX → GPIO16 (RX2)
        sensor RX → GPIO17 (TX2)
    - SH1106 128×64 OLED via I2C:
        SDA = GPIO21  |  SCL = GPIO22
    - 4-Button console (momentary, wire to GND):
        NEXT   → GPIO32  |  PREV   → GPIO27
        SELECT → GPIO33  |  BACK   → GPIO14
    - Buzzer (optional) → GPIO26
    - Room Tracker:
        ENTER → GPIO18  |  EXIT  → GPIO19
        RELAY → GPIO23 (Active-LOW)
        RESET → GPIO13 (hold ≥2 s = counter reset; ≥5 s = counter reset + reboot)

  Reset behaviour on GPIO13:
    ≥ 2 s hold  →  Clears room occupancy counters (Flash NVS only; fingerprints untouched)
    ≥ 5 s hold  →  Same as above, then performs ESP.restart()
  ============================================================
*/

#include <WiFi.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Wire.h>
#include <U8g2lib.h>
#include <HardwareSerial.h>
#include <Adafruit_Fingerprint.h>
#include <Preferences.h>
#include <vector>

// ─────────────────────────────────────────────
//  CONFIGURATION — edit these to suit your site
// ─────────────────────────────────────────────
namespace Config {
  constexpr char WIFI_SSID[]         = "iot";
  constexpr char WIFI_PASS[]         = "project12345";
  constexpr char SCRIPT_URL[]        = "https://script.google.com/macros/s/AKfycbw1wsktN5ujibbBHGgj0ZFXKWUdCuySQKPc-luprl9s5ePSIoHTUNmXTF-06Nqirj5e/exec";
  constexpr char FACE_TRIGGER_URL[]  = "http://10.163.255.116:5000/start-face";

  // Pins
  constexpr int SDA_PIN         = 21;
  constexpr int SCL_PIN         = 22;
  constexpr int FINGER_RX       = 16;
  constexpr int FINGER_TX       = 17;
  constexpr int BTN_NEXT        = 32;
  constexpr int BTN_PREV        = 27;
  constexpr int BTN_SELECT      = 33;
  constexpr int BTN_BACK        = 14;
  constexpr int BUZZER          = 26;   // set to -1 to disable
  constexpr int ROOM_ENTER      = 18;
  constexpr int ROOM_EXIT       = 19;
  constexpr int ROOM_RELAY      = 23;   // Active-LOW
  constexpr int ROOM_RESET      = 13;

  // Timing
  constexpr uint32_t DEBOUNCE_MS         = 50;
  constexpr uint32_t SENSOR_BOUNCE_MS    = 600;
  constexpr uint32_t RESET_COUNTER_MS    = 2000;  // 2 s → counter reset only
  constexpr uint32_t RESET_SYSTEM_MS     = 5000;  // 5 s → counter reset + reboot
  constexpr uint32_t ROOM_REFRESH_MS     = 250;
  constexpr uint32_t WIFI_TIMEOUT_MS     = 15000;
}

// ─────────────────────────────────────────────
//  NVS namespaces
// ─────────────────────────────────────────────
constexpr char BIO_NS[]  = "att";
constexpr char ROOM_NS[] = "room";

// ─────────────────────────────────────────────
//  Menu
// ─────────────────────────────────────────────
const char* const MENU_ITEMS[] = {
  "1. Attendance",
  "2. List Names",
  "3. Enroll",
  "4. Search",
  "5. Delete ID",
  "6. Delete All",
  "7. Count FP",
  "8. Sys Params",
  "9. Room Occupancy",
  "10. Face Attendance"
};
constexpr int MENU_COUNT = sizeof(MENU_ITEMS) / sizeof(MENU_ITEMS[0]);

// ─────────────────────────────────────────────
//  Hardware objects
// ─────────────────────────────────────────────
U8G2_SH1106_128X64_NONAME_F_HW_I2C oled(U8G2_R0, U8X8_PIN_NONE);
HardwareSerial fingerSerial(2);
Adafruit_Fingerprint finger(&fingerSerial);
Preferences nvsBio;
Preferences nvsRoom;

// ─────────────────────────────────────────────
//  Button state (edge detection + debounce)
// ─────────────────────────────────────────────
struct Button {
  const int pin;
  int       lastState;
  uint32_t  lastDebounce;

  void begin()        { pinMode(pin, INPUT_PULLUP); lastState = digitalRead(pin); }
  bool fell()         { return digitalRead(pin) == LOW  && lastState == HIGH; }
  bool rose()         { return digitalRead(pin) == HIGH && lastState == LOW;  }
  void update()       { lastState = digitalRead(pin); }

  // Returns true once on falling edge (debounced).
  bool risingEdge() {
    int s = digitalRead(pin);
    bool hit = (s == LOW && lastState == HIGH && millis() - lastDebounce > Config::DEBOUNCE_MS);
    if (s != lastState) {
      lastDebounce = millis();
      lastState = s;
    }
    return hit;
  }
};

Button btnNext   { Config::BTN_NEXT,   HIGH, 0 };
Button btnPrev   { Config::BTN_PREV,   HIGH, 0 };
Button btnSelect { Config::BTN_SELECT, HIGH, 0 };
Button btnBack   { Config::BTN_BACK,   HIGH, 0 };

// ─────────────────────────────────────────────
//  Room tracker state
// ─────────────────────────────────────────────
struct RoomState {
  int      totalIn    = 0;
  int      totalOut   = 0;
  int      current    = 0;
  bool     screenActive = false;
  uint32_t lastRefresh  = 0;

  // Reset hold tracking
  uint32_t resetPressedAt  = 0;
  bool     counterResolved = false; // true after 2-s action fires
};
RoomState room;

// ─────────────────────────────────────────────
//  Menu index
// ─────────────────────────────────────────────
int menuIndex = 0;

// ─────────────────────────────────────────────
//  Forward declarations
// ─────────────────────────────────────────────
void oledShow(const String& l1, const String& l2 = "", uint16_t holdMs = 0);
void oledMenuDraw();

String urlEncode(const String& s);
void   beep(uint16_t ms);
void   beepOK();
void   beepFail();

bool sendToScript(const String& url);
void sendToGoogleSheet(const String& name);
bool triggerFaceAttendance();

void loadRoomData();
void saveRoomData();
void updateRelay();
void drawRoomOLED();
void serviceRoomTracker(bool refreshOLED);

int  waitForFinger(uint32_t timeoutMs = 20000, bool waitRemove = false);
int  pickID(int startId = 1);

void flowAttendance();
void flowListNames();
void flowEnroll();
void flowSearch();
void flowDeleteID();
void flowDeleteAll();
void flowCountFP();
void flowSysParams();
void flowRoomTracker();
void flowFaceAttendance();

// ═════════════════════════════════════════════
//  DISPLAY HELPERS
// ═════════════════════════════════════════════

void oledShow(const String& l1, const String& l2, uint16_t holdMs) {
  oled.clearBuffer();
  oled.setFont(u8g2_font_ncenB08_tr);
  oled.drawStr(0, 12, l1.c_str());
  if (l2.length()) oled.drawStr(0, 32, l2.c_str());
  oled.sendBuffer();
  if (holdMs) delay(holdMs);
}

void oledMenuDraw() {
  oled.clearBuffer();
  oled.setFont(u8g2_font_ncenB08_tr);

  int start = max(0, menuIndex - 1);
  int end   = min(MENU_COUNT - 1, start + 2);
  if (end - start < 2) start = max(0, end - 2);

  int y = 12;
  for (int i = start; i <= end; ++i) {
    if (i == menuIndex) {
      oled.setFont(u8g2_font_ncenB10_tr);
      oled.drawStr(0, y, (String("> ") + MENU_ITEMS[i]).c_str());
      oled.setFont(u8g2_font_ncenB08_tr);
    } else {
      oled.drawStr(0, y, (String("  ") + MENU_ITEMS[i]).c_str());
    }
    y += 18;
  }
  oled.sendBuffer();
}

// ═════════════════════════════════════════════
//  UTILITIES
// ═════════════════════════════════════════════

String urlEncode(const String& s) {
  String out;
  char   hex[4];
  for (size_t i = 0; i < s.length(); ++i) {
    uint8_t c = (uint8_t)s[i];
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out += (char)c;
    } else if (c == ' ') {
      out += '+';
    } else {
      sprintf(hex, "%%%02X", c);
      out += hex;
    }
  }
  return out;
}

void beep(uint16_t ms) {
  if (Config::BUZZER < 0) return;
  digitalWrite(Config::BUZZER, HIGH);
  delay(ms);
  digitalWrite(Config::BUZZER, LOW);
}
void beepOK()   { beep(70);  }
void beepFail() { beep(250); }

// ═════════════════════════════════════════════
//  NETWORK
// ═════════════════════════════════════════════

bool sendToScript(const String& url) {
  WiFiClientSecure client;
  client.setInsecure();   // development — replace with cert in production
  HTTPClient https;
  if (!https.begin(client, url)) return false;
  int code = https.GET();
  Serial.printf("[HTTP] code=%d body=%s\n", code, https.getString().c_str());
  https.end();
  return (code == 200 || code == 201);
}

void sendToGoogleSheet(const String& name) {
  if (WiFi.status() != WL_CONNECTED) { Serial.println("WiFi not connected"); return; }
  String url = String(Config::SCRIPT_URL)
             + "?name=" + urlEncode(name)
             + "&source=fingerprint&device=ESP32";
  Serial.println("[Sheet] " + url);
  sendToScript(url);
}

bool triggerFaceAttendance() {
  if (WiFi.status() != WL_CONNECTED) { Serial.println("WiFi not connected"); return false; }
  WiFiClient  client;
  HTTPClient  http;
  if (!http.begin(client, Config::FACE_TRIGGER_URL)) return false;
  int code = http.GET();
  Serial.printf("[Face] code=%d resp=%s\n", code, http.getString().c_str());
  http.end();
  return (code == 200 || code == 201);
}

// ═════════════════════════════════════════════
//  ROOM TRACKER — CORE
// ═════════════════════════════════════════════

void loadRoomData() {
  room.totalIn  = (int)nvsRoom.getUInt("in",  0);
  room.totalOut = (int)nvsRoom.getUInt("out", 0);
  room.current  = (int)nvsRoom.getUInt("cur", 0);

  // Sanitise against corrupt flash
  auto clamp = [](int& v) { if (v < 0 || v > 1000000) v = 0; };
  clamp(room.totalIn); clamp(room.totalOut); clamp(room.current);

  Serial.printf("[Room] Loaded IN=%d OUT=%d CUR=%d\n",
                room.totalIn, room.totalOut, room.current);
}

void saveRoomData() {
  nvsRoom.putUInt("in",  (uint32_t)room.totalIn);
  nvsRoom.putUInt("out", (uint32_t)room.totalOut);
  nvsRoom.putUInt("cur", (uint32_t)room.current);
}

void updateRelay() {
  // Relay is Active-LOW: energise (LOW) when room is occupied, de-energise when empty
  digitalWrite(Config::ROOM_RELAY, room.current > 0 ? LOW : HIGH);
}

void drawRoomOLED() {
  oled.clearBuffer();

  oled.setFont(u8g2_font_6x12_tr);
  oled.drawStr(0, 10, room.current > 0 ? "Lights: ON" : "Lights: OFF");

  char num[12];
  snprintf(num, sizeof(num), "%d", room.current);
  oled.setFont(u8g2_font_ncenB24_tr);
  oled.drawStr(42, 42, num);

  char left[20], right[20];
  snprintf(left,  sizeof(left),  "IN:%d",  room.totalIn);
  snprintf(right, sizeof(right), "OUT:%d", room.totalOut);
  oled.setFont(u8g2_font_6x12_tr);
  oled.drawStr(0,  62, left);
  oled.drawStr(72, 62, right);

  oled.sendBuffer();
}

/*
  serviceRoomTracker — must be called from every polling loop.
  refreshOLED: true only when the room screen is the active view.

  GPIO13 RESET logic (two tiers, fingerprint data untouched):
    ≥ RESET_COUNTER_MS (2 s) → clear room counters in NVS
    ≥ RESET_SYSTEM_MS  (5 s) → above, then ESP.restart()
*/
void serviceRoomTracker(bool refreshOLED) {
  const uint32_t now = millis();

  // ── ENTER sensor ──────────────────────────
  static int lastEnter = HIGH;
  static uint32_t lastEnterTime = 0;
  int enterState = digitalRead(Config::ROOM_ENTER);
  if (enterState == LOW && lastEnter == HIGH &&
      now - lastEnterTime > Config::SENSOR_BOUNCE_MS) {
    room.totalIn++;
    room.current++;
    lastEnterTime = now;
    Serial.printf("[Room] ENTER  IN=%d CUR=%d\n", room.totalIn, room.current);
    saveRoomData();
    updateRelay();
    if (refreshOLED && room.screenActive) drawRoomOLED();
  }
  lastEnter = enterState;

  // ── EXIT sensor ───────────────────────────
  static int lastExit = HIGH;
  static uint32_t lastExitTime = 0;
  int exitState = digitalRead(Config::ROOM_EXIT);
  if (exitState == LOW && lastExit == HIGH &&
      now - lastExitTime > Config::SENSOR_BOUNCE_MS) {
    room.totalOut++;
    if (room.current > 0) room.current--;
    lastExitTime = now;
    Serial.printf("[Room] EXIT  OUT=%d CUR=%d\n", room.totalOut, room.current);
    saveRoomData();
    updateRelay();
    if (refreshOLED && room.screenActive) drawRoomOLED();
  }
  lastExit = exitState;

  // ── RESET button (GPIO13) — two-tier ──────
  if (digitalRead(Config::ROOM_RESET) == LOW) {
    if (room.resetPressedAt == 0) {
      room.resetPressedAt  = now;
      room.counterResolved = false;
    }
    uint32_t held = now - room.resetPressedAt;

    // Tier 1: 2 s → clear room counters only (runs once per press)
    if (!room.counterResolved && held >= Config::RESET_COUNTER_MS) {
      room.counterResolved = true;
      room.totalIn = room.totalOut = room.current = 0;
      saveRoomData();
      updateRelay();
      Serial.println("[Reset] Room counters cleared (2 s hold)");
      oledShow("Counters Reset", "Hold 5s=Reboot", 0);
      if (room.screenActive) drawRoomOLED();
    }

    // Tier 2: 5 s → full system restart (fingerprint NVS left intact)
    if (held >= Config::RESET_SYSTEM_MS) {
      Serial.println("[Reset] Full system restart (5 s hold)");
      oledShow("System Reboot", "Restarting...", 800);
      ESP.restart();                         // does not return
    }

  } else {
    // Button released — clear hold tracking
    room.resetPressedAt  = 0;
    room.counterResolved = false;
  }

  // ── Periodic OLED refresh while room screen is active ─
  if (refreshOLED && room.screenActive &&
      now - room.lastRefresh >= Config::ROOM_REFRESH_MS) {
    room.lastRefresh = now;
    drawRoomOLED();
  }
}

// ═════════════════════════════════════════════
//  FINGERPRINT HELPERS
// ═════════════════════════════════════════════

/*
  Blocks until a finger is placed (waitRemove=false) or lifted (waitRemove=true),
  or until timeoutMs elapses.  Room tracker is serviced while waiting.
*/
int waitForFinger(uint32_t timeoutMs, bool waitRemove) {
  const uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    serviceRoomTracker(false);
    int p = finger.getImage();
    if (!waitRemove && p == FINGERPRINT_OK)       return FINGERPRINT_OK;
    if ( waitRemove && p == FINGERPRINT_NOFINGER) return FINGERPRINT_NOFINGER;
    delay(60);
  }
  return -1;  // timeout
}

/*
  Scroll-wheel ID picker (1–200) using the four buttons.
  Returns selected ID, or -1 if BACK was pressed.
*/
int pickID(int startId) {
  int id = constrain(startId, 1, 200);
  oledShow("Select ID:", String(id));

  auto refreshOLED = [&]() { oledShow("Select ID:", String(id)); };

  uint32_t holdStartNext = 0, holdStartPrev = 0;
  bool     nextHeld = false, prevHeld = false;
  uint32_t lastRepeat = 0;
  uint32_t repeatInterval = 150;

  while (true) {
    serviceRoomTracker(false);

    if (btnBack.risingEdge())   { oledShow("Canceled", "", 600); return -1; }
    if (btnSelect.risingEdge()) { oledShow("ID Selected:", String(id), 600); return id; }

    // ── NEXT hold-to-scroll ────────────────
    if (digitalRead(Config::BTN_NEXT) == LOW) {
      if (!nextHeld) {
        nextHeld = true; holdStartNext = millis();
        if (++id > 200) id = 1;
        refreshOLED(); lastRepeat = millis(); repeatInterval = 150;
      } else {
        uint32_t held = millis() - holdStartNext;
        repeatInterval = (held > 2000) ? 30 : (held > 1000) ? 80 : 120;
        if (held > 500 && millis() - lastRepeat > repeatInterval) {
          if (++id > 200) id = 1;
          refreshOLED(); lastRepeat = millis();
        }
      }
    } else { nextHeld = false; }

    // ── PREV hold-to-scroll ────────────────
    if (digitalRead(Config::BTN_PREV) == LOW) {
      if (!prevHeld) {
        prevHeld = true; holdStartPrev = millis();
        if (--id < 1) id = 200;
        refreshOLED(); lastRepeat = millis(); repeatInterval = 150;
      } else {
        uint32_t held = millis() - holdStartPrev;
        repeatInterval = (held > 2000) ? 30 : (held > 1000) ? 80 : 120;
        if (held > 500 && millis() - lastRepeat > repeatInterval) {
          if (--id < 1) id = 200;
          refreshOLED(); lastRepeat = millis();
        }
      }
    } else { prevHeld = false; }

    delay(20);
  }
}

// ═════════════════════════════════════════════
//  NVS HELPERS
// ═════════════════════════════════════════════

String nameForID(int id) {
  return nvsBio.getString(("n" + String(id)).c_str(), "");
}

void storeName(int id, const String& name) {
  nvsBio.putString(("n" + String(id)).c_str(), name);
}

void removeName(int id) {
  nvsBio.remove(("n" + String(id)).c_str());
}

// ═════════════════════════════════════════════
//  MENU FLOWS
// ═════════════════════════════════════════════

// ── 1. Attendance ─────────────────────────────
void flowAttendance() {
  oledShow("Attendance", "Place finger / BACK");
  while (true) {
    serviceRoomTracker(false);

    if (btnBack.risingEdge()) { oledShow("Canceled", "", 500); return; }

    int p = finger.getImage();
    if (p == FINGERPRINT_NOFINGER) { delay(50); continue; }
    if (p != FINGERPRINT_OK)       { oledShow("Capture err", String(p), 800); return; }
    if (finger.image2Tz() != FINGERPRINT_OK) { oledShow("Feature err", "", 800); return; }

    int r = finger.fingerFastSearch();
    if (r == FINGERPRINT_OK) {
      String name = nameForID(finger.fingerID);
      if (!name.length()) name = "Unknown";
      oledShow("Welcome", name, 800);
      Serial.printf("[Attendance] ID=%d Name=%s\n", finger.fingerID, name.c_str());
      sendToGoogleSheet(name);
      beepOK();
    } else if (r == FINGERPRINT_NOTFOUND) {
      oledShow("No match", "", 900); beepFail();
    } else {
      oledShow("Search err", String(r), 900);
    }
    return;
  }
}

// ── 2. List Names ─────────────────────────────
void flowListNames() {
  struct Entry { int id; String name; };
  std::vector<Entry> list;

  for (int i = 1; i <= 200; ++i) {
    String n = nameForID(i);
    if (n.length()) list.push_back({i, n});
  }
  if (list.empty()) { oledShow("No names stored", "", 1000); return; }

  int idx = 0;
  oledShow("List Names", "NEXT/PREV/BACK", 600);

  while (true) {
    serviceRoomTracker(false);
    oledShow("ID " + String(list[idx].id) + ":", list[idx].name);

    if (btnNext.risingEdge())   { if (++idx >= (int)list.size()) idx = 0; }
    if (btnPrev.risingEdge())   { if (--idx < 0) idx = (int)list.size()-1; }
    if (btnSelect.risingEdge()) { oledShow("Selected:", list[idx].name, 700); }
    if (btnBack.risingEdge())   { oledShow("List closed", "", 400); return; }

    delay(50);
  }
}

// ── 3. Enroll ─────────────────────────────────
void flowEnroll() {
  oledShow("Enroll", "Choose ID");
  int id = pickID(1);
  if (id < 0) return;

  oledShow("Type name in", "Serial Monitor", 800);
  Serial.println("Enter name for ID " + String(id) + " then press Enter:");
  while (!Serial.available()) { serviceRoomTracker(false); delay(30); }
  String name = Serial.readStringUntil('\n');
  name.trim();
  if (!name.length()) name = "User" + String(id);
  Serial.println("Name: " + name);

  // First capture
  oledShow("Place finger", "1st capture");
  if (waitForFinger(30000) != FINGERPRINT_OK || finger.image2Tz(1) != FINGERPRINT_OK) {
    oledShow("Capture 1 fail", "", 1200); beepFail(); return;
  }
  oledShow("Lift finger", "");
  if (waitForFinger(20000, true) != FINGERPRINT_NOFINGER) {
    oledShow("Remove timeout", "", 1000); beepFail(); return;
  }

  // Second capture
  oledShow("Same finger again", "");
  if (waitForFinger(30000) != FINGERPRINT_OK || finger.image2Tz(2) != FINGERPRINT_OK) {
    oledShow("Capture 2 fail", "", 1200); beepFail(); return;
  }

  // Build & store model
  oledShow("Creating model...", "");
  if (finger.createModel() != FINGERPRINT_OK) {
    oledShow("Model fail", "", 1200); beepFail(); return;
  }

  if (finger.storeModel(id) == FINGERPRINT_OK) {
    storeName(id, name);
    oledShow("Enrolled OK", name, 1200);
    beepOK();
    Serial.printf("[Enroll] ID=%d Name=%s\n", id, name.c_str());
  } else {
    oledShow("Store failed", "", 1200); beepFail();
  }
}

// ── 4. Search ─────────────────────────────────
void flowSearch() {
  oledShow("Search", "Place finger");
  while (true) {
    serviceRoomTracker(false);
    int p = finger.getImage();
    if (p == FINGERPRINT_NOFINGER) { delay(50); continue; }
    if (p != FINGERPRINT_OK)       { oledShow("Capture err", String(p), 800); return; }
    if (finger.image2Tz() != FINGERPRINT_OK) { oledShow("Feature err", "", 800); return; }

    int r = finger.fingerFastSearch();
    if (r == FINGERPRINT_OK) {
      String name = nameForID(finger.fingerID);
      if (!name.length()) name = "Unknown";
      oledShow("Match:", name, 1200); beepOK();
      Serial.printf("[Search] ID=%d Name=%s\n", finger.fingerID, name.c_str());
    } else if (r == FINGERPRINT_NOTFOUND) {
      oledShow("No match", "", 1000); beepFail();
    } else {
      oledShow("Search err", String(r), 1000);
    }
    return;
  }
}

// ── 5. Delete ID ──────────────────────────────
void flowDeleteID() {
  int id = pickID(1);
  if (id < 0) return;

  oledShow("Confirm delete?", "SELECT=Yes BACK=No");
  while (true) {
    serviceRoomTracker(false);
    if (btnSelect.risingEdge()) {
      if (finger.deleteModel(id) == FINGERPRINT_OK) {
        removeName(id);
        oledShow("Deleted ID", String(id), 900); beepOK();
        Serial.printf("[Delete] ID=%d\n", id);
      } else {
        oledShow("Delete failed", "", 900); beepFail();
      }
      return;
    }
    if (btnBack.risingEdge()) { oledShow("Canceled", "", 700); return; }
    delay(30);
  }
}

// ── 6. Delete All ─────────────────────────────
void flowDeleteAll() {
  oledShow("Delete ALL", "Type Y in Serial", 800);
  Serial.println("DELETE ALL: type Y within 10 s to confirm.");

  const uint32_t t0 = millis();
  while (millis() - t0 < 10000UL) {
    serviceRoomTracker(false);
    if (Serial.available()) {
      String ans = Serial.readStringUntil('\n');
      ans.trim(); ans.toLowerCase();
      if (ans == "y" || ans == "yes") {
        oledShow("Wiping all FP...", "");
        for (int i = 1; i <= 200; ++i) finger.deleteModel(i);
        nvsBio.clear();
        oledShow("All FP deleted", "", 1000); beepOK();
        Serial.println("[DeleteAll] Done");
      } else {
        oledShow("Canceled", "", 900);
        Serial.println("[DeleteAll] Aborted");
      }
      return;
    }
    delay(50);
  }
  oledShow("Timeout", "Canceled", 800);
}

// ── 7. Count fingerprints ─────────────────────
void flowCountFP() {
  finger.getTemplateCount();
  oledShow("Templates:", String(finger.templateCount), 1000);
  Serial.printf("[Count] %d templates\n", finger.templateCount);
}

// ── 8. System parameters ─────────────────────
void flowSysParams() {
  finger.getParameters();
  Serial.println("[SysParams]");
  Serial.printf("  Status Reg   : %d\n",    finger.status_reg);
  Serial.printf("  System ID    : %d\n",    finger.system_id);
  Serial.printf("  Capacity     : %d\n",    finger.capacity);
  Serial.printf("  Security Lvl : %d\n",    finger.security_level);
  Serial.printf("  Device Addr  : 0x%lX\n", finger.device_addr);
  Serial.printf("  Packet Len   : %d\n",    finger.packet_len);
  Serial.printf("  Baud Rate    : %d\n",    finger.baud_rate);
  oledShow("Sys params", "See Serial", 900);
}

// ── 9. Room Occupancy (live view) ─────────────
void flowRoomTracker() {
  room.screenActive  = true;
  room.lastRefresh   = 0;
  oledShow("Room Tracker", "BACK to exit", 500);
  drawRoomOLED();

  while (true) {
    serviceRoomTracker(true);
    if (btnBack.risingEdge()) {
      room.screenActive = false;
      oledShow("Exit room view", "", 500);
      return;
    }
    delay(20);
  }
}

// ── 10. Face Attendance ───────────────────────
void flowFaceAttendance() {
  oledShow("Face Attendance", "Triggering...", 700);
  if (triggerFaceAttendance()) {
    oledShow("Camera active", "on laptop", 1000);
    Serial.println("[Face] Triggered OK");
  } else {
    oledShow("Trigger failed", "Check laptop URL", 1200);
    Serial.println("[Face] Trigger failed");
    beepFail();
  }
}

// ═════════════════════════════════════════════
//  SETUP
// ═════════════════════════════════════════════
void setup() {
  Serial.begin(115200);
  delay(200);
  Serial.println("=== ESP32 Biometric + Room Tracker + Face Attendance ===");

  Wire.begin(Config::SDA_PIN, Config::SCL_PIN);
  oled.begin();
  oledShow("Booting...", "");

  nvsBio.begin(BIO_NS,   false);
  nvsRoom.begin(ROOM_NS, false);
  loadRoomData();

  // Outputs
  if (Config::BUZZER >= 0) { pinMode(Config::BUZZER, OUTPUT); digitalWrite(Config::BUZZER, LOW); }
  pinMode(Config::ROOM_RELAY, OUTPUT);
  digitalWrite(Config::ROOM_RELAY, HIGH);   // start de-energised

  // Inputs
  pinMode(Config::ROOM_ENTER, INPUT_PULLUP);
  pinMode(Config::ROOM_EXIT,  INPUT_PULLUP);
  pinMode(Config::ROOM_RESET, INPUT_PULLUP);

  btnNext.begin(); btnPrev.begin(); btnSelect.begin(); btnBack.begin();

  // Fingerprint sensor
  fingerSerial.begin(57600, SERIAL_8N1, Config::FINGER_RX, Config::FINGER_TX);
  finger.begin(57600);
  delay(200);
  if (finger.verifyPassword()) {
    oledShow("Fingerprint OK", "");
    delay(600);
  } else {
    oledShow("FP not found!", "Check wiring", 1500);
    Serial.println("[Finger] Sensor not detected");
  }

  // WiFi
  WiFi.begin(Config::WIFI_SSID, Config::WIFI_PASS);
  oledShow("Connecting WiFi", "");
  const uint32_t t0 = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - t0 < Config::WIFI_TIMEOUT_MS) {
    serviceRoomTracker(false);
    Serial.print(".");
    delay(300);
  }
  Serial.println();

  if (WiFi.status() == WL_CONNECTED) {
    oledShow("WiFi OK", WiFi.localIP().toString(), 800);
  } else {
    oledShow("WiFi Failed", "Offline mode", 900);
  }

  updateRelay();
  oledMenuDraw();
  Serial.println("Ready — use NEXT / PREV / SELECT / BACK");
  Serial.println("Serial cmds: enroll | list | delete <id> | room | face | menu");
}

// ═════════════════════════════════════════════
//  LOOP
// ═════════════════════════════════════════════
void loop() {
  // Room tracker always runs in the background
  serviceRoomTracker(false);

  // ── Menu navigation ───────────────────────
  if (btnNext.risingEdge()) {
    if (++menuIndex >= MENU_COUNT) menuIndex = 0;
    oledMenuDraw();
  }
  if (btnPrev.risingEdge()) {
    if (--menuIndex < 0) menuIndex = MENU_COUNT - 1;
    oledMenuDraw();
  }

  // ── Select (launch flow) ──────────────────
  if (btnSelect.risingEdge()) {
    switch (menuIndex) {
      case 0: flowAttendance();    break;
      case 1: flowListNames();     break;
      case 2: flowEnroll();        break;
      case 3: flowSearch();        break;
      case 4: flowDeleteID();      break;
      case 5: flowDeleteAll();     break;
      case 6: flowCountFP();       break;
      case 7: flowSysParams();     break;
      case 8: flowRoomTracker();   break;
      case 9: flowFaceAttendance();break;
    }
    oledMenuDraw();
  }

  // ── Back at menu level → redraw ───────────
  if (btnBack.risingEdge()) oledMenuDraw();

  // ── Serial convenience commands ───────────
  if (Serial.available()) {
    String cmd = Serial.readStringUntil('\n');
    cmd.trim(); cmd.toLowerCase();

    if (cmd == "enroll" || cmd == "e")      { flowEnroll();        oledMenuDraw(); }
    else if (cmd == "list")                 { flowListNames();     oledMenuDraw(); }
    else if (cmd == "room")                 { flowRoomTracker();   oledMenuDraw(); }
    else if (cmd == "face")                 { flowFaceAttendance();oledMenuDraw(); }
    else if (cmd == "menu")                 { oledMenuDraw(); }
    else if (cmd.startsWith("delete ")) {
      int id = cmd.substring(7).toInt();
      finger.deleteModel(id);
      removeName(id);
      Serial.printf("[Serial] Deleted ID %d\n", id);
    }
  }

  delay(20);
}
