/*
 * CareNest - ESP8266 Wi-Fi Gateway
 * --------------------------------
 * Role: bridge between the Maker UNO (serial link) and the cloud
 *       (Firebase Realtime Database + Telegram alerts).
 *
 *   Memory: the ESP8266 has ~80 KB RAM, so Firebase is used through its REST API directly
 *   (no Firebase library), and only one TLS connection is open at a time.
 *
 *   Maker UNO  <--UART 9600-->  ESP8266  <--Wi-Fi/HTTPS-->  Firebase RTDB  <-->  Caregiver dashboard
 *                                   |
 *                                   +--HTTPS--> Telegram Bot API (alerts)
 *
 * Board     : Wemos D1 mini / Wemos D1 R2 / NodeMCU 1.0 (ESP8266)
 *             Arduino IDE: Tools > Board > "LOLIN(WEMOS) D1 R2 & mini" (or "LOLIN(WEMOS) D1 R1" for the UNO-shaped D1)
 * Libraries : - ArduinoJson (v7)
 *             - UniversalTelegramBot (Brian Lough) - only its Telegram root certificate is used
 *             - ESP8266HTTPClient, SoftwareSerial, LittleFS come with the ESP8266 board package
 *
 * Wiring (NodeMCU / Wemos):
 *   ESP D5 (GPIO14, RX)  <-- voltage divider (1k/2k) <-- UNO D13 (TX, 5V)
 *   ESP D6 (GPIO12, TX)  -----------------------------> UNO D12 (RX)  (3.3V is read as HIGH by the UNO)
 *   ESP GND              -----------------------------  UNO GND
 *
 * Message contract with the Maker UNO (Member 2's carenest_main.ino), 9600 baud, one line each:
 *   UNO -> ESP  TYPE,tempC,humidity,light,weight_g,slot,idle_s
 *               TYPE = STATUS REMIND ESCALATE TAKEN MISSED LATE UNDUE SOS HOT NOMOTION
 *               slot = 0 morning, 1 noon, 2 night
 *               ACK,<command>   (the UNO repeats each command it accepted)
 *               "CareNest ready" after the UNO restarts
 *   ESP -> UNO  TIME,h,m,s   DOSE,slot,h,m   OPEN,slot   NET,0/1   DEMO,0/1   TARE
 *               resent if no matching ACK within 1 s (3 tries)
 */

#include <ESP8266WiFi.h>
#include <WiFiClientSecure.h>
#include <ESP8266HTTPClient.h>
#include <SoftwareSerial.h>
#include <LittleFS.h>
#include <time.h>
#include <ArduinoJson.h>
#include <UniversalTelegramBot.h>   // only for TELEGRAM_CERTIFICATE_ROOT
#include "secrets.h"   // copy secrets.example.h -> secrets.h and fill in (never commit secrets.h)

// ------------------------------------------------------------------
// Configuration
// ------------------------------------------------------------------
const uint8_t  UNO_RX_PIN = D5;          // ESP receives from UNO
const uint8_t  UNO_TX_PIN = D6;          // ESP transmits to UNO
const long     UNO_BAUD   = 9600;

const char*    DEVICE_ID  = "carenest01";
const uint8_t  NUM_SLOTS  = 3;           // 0 morning, 1 noon, 2 night (matches the UNO)
const char* const SLOT_KEY[NUM_SLOTS] = {"morning", "noon", "night"};   // keys in control/schedule

const long     TZ_OFFSET_SEC          = 8 * 3600;   // Malaysia, UTC+8
const unsigned long HEARTBEAT_MS      = 60000UL;    // status/lastSeen update
const unsigned long TIME_PUSH_MS      = 3600000UL;  // resend time to UNO hourly
const unsigned long WIFI_RETRY_MS     = 10000UL;
const unsigned long CMD_ACK_TIMEOUT_MS = 1000UL;   // the UNO answers within 1 s
const unsigned long NET_PUSH_MS       = 60000UL;    // UNO shows OFFLINE if it hears nothing for 150 s
const uint8_t  CMD_MAX_TRIES          = 3;
const long     CMD_MAX_AGE_SEC        = 120;        // ignore stale commands (replay protection)
const uint16_t UNO_LINE_MAX           = 160;
// Test without the UNO: type UNO messages (e.g. {"e":"sos"}) into the Serial Monitor
// (115200 baud, "Newline") and they are handled as if the UNO sent them.
const bool     USB_FAKE_UNO           = true;
// The ESP8266 has very little RAM, so only ONE encrypted (TLS) connection is open at a time:
// /control is polled, and the Firebase connection is closed while signing in or sending Telegram.
const unsigned long CONTROL_POLL_MS   = 3000UL;
const unsigned long AUTH_RETRY_MS     = 15000UL;
const uint16_t TLS_SMALL_BUF          = 1024;       // used when a server supports small TLS records
// Google (Firebase) does not negotiate small records, but in practice sends records well under
// 4 KB for small requests, so a 4 KB receive buffer works and saves ~12 KB versus the 16 KB default.
const uint16_t GOOGLE_TLS_RX          = 4096;
const uint16_t GOOGLE_TLS_TX          = 1024;
const uint16_t TELEGRAM_TLS_RX        = 8192;
const bool     TELEGRAM_VERIFY_CERT   = true;       // set false only if the certificate check keeps failing

const char*    QUEUE_FILE     = "/queue.txt";
const char*    QUEUE_TMP_FILE = "/queue_tmp.txt";
const char*    TG_QUEUE_FILE  = "/tg_queue.txt";      // Telegram alerts that could not be sent yet
const unsigned long TG_RETRY_MS = 30000UL;            // retry unsent alerts every 30 s
const unsigned long QUEUE_RETRY_MS = 30000UL;         // retry unsent events every 30 s (Wi-Fi up, internet down)
const unsigned long RECONNECT_SETTLE_MS = 3000UL;     // let a phone hotspot's internet come up
const size_t   QUEUE_MAX_BYTES = 16 * 1024;

// ------------------------------------------------------------------
// Globals
// ------------------------------------------------------------------
SoftwareSerial unoSerial;     // pins set in setup() so the receive buffer can be enlarged

BearSSL::WiFiClientSecure dbClient;   // kept open between Firebase requests (closed before other TLS)

String dbUrl;                 // FIREBASE_DATABASE_URL without a trailing '/'
String dbHost;                // e.g. carenest-4eb2d-default-rtdb.asia-southeast1.firebasedatabase.app
String idToken;               // Firebase ID token for the device account
unsigned long tokenExpiresAtMs = 0;
unsigned long lastAuthTryMs    = 0;
bool   tlsProbed    = false;
bool   tgSmallBuf   = false;  // Telegram accepts 1 KB TLS records (saves ~15 KB RAM)

String basePath;              // "/devices/carenest01"
String unoLineBuffer;
String usbLineBuffer;

bool   wasOnline        = false;
unsigned long offlineSinceMs  = 0;
unsigned long lastWifiTryMs   = 0;
unsigned long lastHeartbeatMs = 0;
unsigned long lastTimePushMs  = 0;
unsigned long lastPollMs      = 0;
unsigned long lastTgRetryMs   = 0;
unsigned long lastQueueRetryMs = 0;
bool   simulateTgOutage = false;   // test switch: "!tgfail on" in the Serial Monitor

// Last values from /control, so only changes are forwarded to the UNO
int    scheduleMin[NUM_SLOTS] = {-1, -1, -1};   // dose time in minutes of the day, -1 = unknown
int    demoSetting = -1;                        // -1 unknown, 0 real schedule, 1 demo mode
String lastHandledCmdId;
unsigned long lastNetPushMs = 0;
bool   lastNetSent = false;

// Commands to the UNO wait in a small queue; each one needs an ACK before the next is sent
struct UnoCommand {
  String line;      // e.g. "OPEN,2"
  String cmdId;     // dashboard command id to mark done/failed, or "" for internal commands
};
const uint8_t CMD_QUEUE_SIZE = 10;
UnoCommand cmdQueue[CMD_QUEUE_SIZE];
uint8_t cmdHead = 0, cmdCount = 0, cmdTries = 0;
bool    cmdInFlight = false;
unsigned long cmdSentAtMs = 0;

// One parsed line from the UNO
struct UnoLine {
  char  type[12];
  float tempC;
  float humidity;
  int   light;
  float weightG;
  int   slot;
  long  idleS;
};

// UNO message type -> event name + alert level (anything not "info" also goes to Telegram)
struct EventInfo { const char* code; const char* type; const char* level; };

const EventInfo EVENT_TABLE[] = {
  { "REMIND",   "reminder",                "info"     },
  { "ESCALATE", "reminder_escalated",      "info"     },
  { "TAKEN",    "dose_taken",              "info"     },
  { "MISSED",   "dose_missed",             "alert"    },
  { "LATE",     "dose_taken_late",         "notice"   },
  { "UNDUE",    "pill_taken_off_schedule", "alert"    },
  { "SOS",      "sos",                     "critical" },
  { "HOT",      "temperature_high",        "alert"    },
  { "NOMOTION", "inactivity",              "alert"    },
};

// ------------------------------------------------------------------
// Helpers: time
// ------------------------------------------------------------------
bool isTimeValid() {
  return time(nullptr) > 1700000000;   // after Nov 2023 => NTP has synced
}

long nowUtc() {
  return isTimeValid() ? (long)time(nullptr) : 0;
}

void queueUnoCmd(const String& line, const String& cmdId);

// Sends the local (Malaysian) time to the UNO as TIME,h,m,s
void sendTimeToUno() {
  if (!isTimeValid()) return;
  time_t now = time(nullptr);
  struct tm* lt = localtime(&now);                 // configTime() applied the UTC+8 offset
  char line[20];
  snprintf(line, sizeof(line), "TIME,%d,%d,%d", lt->tm_hour, lt->tm_min, lt->tm_sec);
  queueUnoCmd(line, "");
  lastTimePushMs = millis();
}

// ------------------------------------------------------------------
// Helpers: connectivity
// ------------------------------------------------------------------
bool hasToken() {
  return idToken.length() > 0 && (long)(tokenExpiresAtMs - millis()) > 0;
}

bool isOnline() {
  return WiFi.status() == WL_CONNECTED && hasToken();
}

void connectWifi() {
  WiFi.persistent(false);          // don't rewrite Wi-Fi settings to flash on every boot
  WiFi.mode(WIFI_STA);
  WiFi.setOutputPower(15.0);       // dBm (max 20.5): lower peak current, avoids USB power dips
  Serial.flush();
  WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  Serial.print("[WiFi] connecting");
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < 20000UL) {
    delay(500);
    Serial.print(".");
  }
  Serial.println();
  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("[WiFi] connected, IP " + WiFi.localIP().toString());
  } else {
    Serial.println("[WiFi] not connected yet, will keep retrying in loop()");
  }
  lastWifiTryMs = millis();
}

void maintainWifi() {
  if (WiFi.status() == WL_CONNECTED) return;
  if (millis() - lastWifiTryMs < WIFI_RETRY_MS) return;
  Serial.println("[WiFi] reconnecting...");
  WiFi.reconnect();
  lastWifiTryMs = millis();
}

// ------------------------------------------------------------------
// Firebase setup
// ------------------------------------------------------------------
// Asks each server once whether it accepts small TLS buffers (Max Fragment Length)
void probeTlsHosts() {
  tgSmallBuf = dbClient.probeMaxFragmentLength("api.telegram.org", 443, TLS_SMALL_BUF);
  Serial.printf("[TLS] Telegram small buffers: %d\n", tgSmallBuf);
  dbClient.setInsecure();   // see report: certificate pinning is future work
  dbClient.setBufferSizes(GOOGLE_TLS_RX, GOOGLE_TLS_TX);
  tlsProbed = true;
}

// Signs the device account in with email + password and keeps the ID token (valid 1 hour)
bool firebaseSignIn() {
  lastAuthTryMs = millis();
  dbClient.stop();                                   // one TLS connection at a time
  Serial.printf("[AUTH] signing in, free heap %u\n", ESP.getFreeHeap());

  BearSSL::WiFiClientSecure client;
  client.setInsecure();
  client.setBufferSizes(GOOGLE_TLS_RX, GOOGLE_TLS_TX);

  HTTPClient http;
  String url = String("https://identitytoolkit.googleapis.com/v1/accounts:signInWithPassword?key=") + FIREBASE_API_KEY;
  if (!http.begin(client, url)) {
    Serial.println("[AUTH] could not start request");
    return false;
  }
  http.addHeader("Content-Type", "application/json");

  JsonDocument body;
  body["email"] = DEVICE_EMAIL;
  body["password"] = DEVICE_PASSWORD;
  body["returnSecureToken"] = true;
  String payload;
  serializeJson(body, payload);

  int code = http.POST(payload);
  String resp = (code > 0) ? http.getString() : String();
  http.end();
  int sslErr = client.getLastSSLError();
  client.stop();

  if (code != 200) {
    Serial.printf("[AUTH] sign-in failed, HTTP %d, TLS error %d, heap %u %s\n",
                  code, sslErr, ESP.getFreeHeap(), resp.substring(0, 200).c_str());
    return false;
  }

  JsonDocument filter;
  filter["idToken"] = true;
  filter["expiresIn"] = true;
  JsonDocument res;
  if (deserializeJson(res, resp, DeserializationOption::Filter(filter))) {
    Serial.println("[AUTH] could not read sign-in reply");
    return false;
  }
  idToken = res["idToken"] | "";
  long expiresIn = atol(res["expiresIn"] | "3600");
  tokenExpiresAtMs = millis() + (unsigned long)(expiresIn - 300) * 1000UL;   // renew 5 min early
  Serial.printf("[AUTH] signed in, free heap %u\n", ESP.getFreeHeap());
  return idToken.length() > 0;
}

// One Firebase REST request. method: GET / POST / PATCH / PUT, path: e.g. "/status".
// Returns the HTTP code (200 = OK); the reply body goes into *response when given.
int fbRequest(const char* method, const String& path, const String& body, String* response) {
  if (!hasToken()) return -100;
  HTTPClient http;
  http.setReuse(true);                               // keep the connection for the next request
  http.setTimeout(6000);
  String url = dbUrl + basePath + path + ".json?auth=" + idToken;
  if (!http.begin(dbClient, url)) return -101;
  if (body.length() > 0) http.addHeader("Content-Type", "application/json");

  int code = http.sendRequest(method, body);
  String reply = (code > 0) ? http.getString() : String();   // always read, so the connection can be reused
  http.end();

  if (code != 200) {
    Serial.printf("[FB] %s %s failed, HTTP %d, TLS error %d, heap %u %s\n", method, path.c_str(), code,
                  dbClient.getLastSSLError(), ESP.getFreeHeap(), reply.substring(0, 120).c_str());
    if (code == 401) idToken = "";                   // token expired/invalid: sign in again
    if (code < 0) dbClient.stop();                   // connection broken: reconnect next time
  }
  if (response) *response = reply;
  return code;
}

// ------------------------------------------------------------------
// Event formatting
// ------------------------------------------------------------------
const EventInfo* findEvent(const char* code) {
  for (const EventInfo& e : EVENT_TABLE) {
    if (strcmp(e.code, code) == 0) return &e;
  }
  return nullptr;
}

// Builds the Telegram text for an alert-level event
String buildAlertText(JsonDocument& ev, bool delayed) {
  String type = ev["type"] | "";
  String slotName = ev["slotName"] | "";
  String msg;
  if (type == "sos") {
    msg = "🚨 SOS button pressed! Please check on them immediately.";
  } else if (type == "dose_missed") {
    msg = "💊 The " + slotName + " dose was missed.";
  } else if (type == "dose_taken_late") {
    msg = "✅ The " + slotName + " dose was taken late.";
  } else if (type == "pill_taken_off_schedule") {
    msg = "⚠️ Pills were taken from the box when no dose was due. Please check for a double dose.";
  } else if (type == "inactivity") {
    msg = "⚠️ No movement detected for " + String(ev["value"] | 0) + " minutes.";
  } else if (type == "temperature_high") {
    msg = "🌡️ Medicine storage temperature is high: " + String(ev["value"] | 0.0f, 1) + " °C.";
  } else {
    msg = "CareNest alert: " + type;
  }
  if (delayed) msg += "\n(Delayed — the device was offline when this happened.)";
  return msg;
}

// Opens a short-lived TLS connection to Telegram and sends one message; returns the HTTP code.
// The Firebase connection is closed first, because the ESP8266 cannot hold two encrypted
// connections at once.
int telegramAttempt(const String& payload) {
  if (simulateTgOutage) {                     // fault-injection test, see readUsbFakeUno()
    Serial.println("[TG] attempt failed (simulated outage)");
    return -99;
  }
  BearSSL::WiFiClientSecure client;
  BearSSL::X509List* cert = nullptr;
  if (TELEGRAM_VERIFY_CERT && isTimeValid()) {
    cert = new BearSSL::X509List(TELEGRAM_CERTIFICATE_ROOT);
    client.setTrustAnchors(cert);
  } else {
    client.setInsecure();
  }
  // 1 KB records if Telegram agreed to them; otherwise 8 KB is enough for its handshake and
  // short replies, and still fits in memory (the 16 KB default does not)
  if (tgSmallBuf) client.setBufferSizes(TLS_SMALL_BUF, TLS_SMALL_BUF);
  else client.setBufferSizes(TELEGRAM_TLS_RX, 1024);

  HTTPClient http;
  http.setTimeout(10000);                     // phone hotspots can be slow to answer
  int code = -1;
  String url = String("https://api.telegram.org/bot") + TELEGRAM_BOT_TOKEN + "/sendMessage";
  if (http.begin(client, url)) {
    http.addHeader("Content-Type", "application/json");
    code = http.POST(payload);
    http.end();
  }
  int sslErr = client.getLastSSLError();
  client.stop();
  delete cert;
  if (code != 200) Serial.printf("[TG] attempt failed, HTTP %d, TLS error %d\n", code, sslErr);
  return code;
}

// Sends an alert, retrying once (a timeout can mean the reply was lost; a rare duplicate
// alert is better than a missed one)
void queueTelegram(const String& payload) {
  File f = LittleFS.open(TG_QUEUE_FILE, "a");
  if (!f) return;
  if (f.size() + payload.length() < QUEUE_MAX_BYTES) f.println(payload);
  f.close();
  Serial.println("[TG] alert kept, will retry");
}

// Sends one prepared Telegram payload; returns true when Telegram accepted it
bool sendTelegramPayload(const String& payload) {
  for (int attempt = 1; attempt <= 3; attempt++) {
    if (telegramAttempt(payload) == 200) {
      Serial.printf("[TG] sent (attempt %d)\n", attempt);
      return true;
    }
    delay(1500 * attempt);
  }
  return false;
}

void sendTelegram(const String& text) {
  if (WiFi.status() != WL_CONNECTED) return;
  dbClient.stop();
  Serial.printf("[TG] free heap before send: %u\n", ESP.getFreeHeap());

  JsonDocument body;
  body["chat_id"] = TELEGRAM_CHAT_ID;
  body["text"] = text;
  String payload;
  serializeJson(body, payload);

  if (!sendTelegramPayload(payload)) queueTelegram(payload);   // never lose an alert
}

// Retries alerts that could not be sent earlier
void flushTelegramQueue() {
  lastTgRetryMs = millis();
  if (!LittleFS.exists(TG_QUEUE_FILE)) return;
  File in = LittleFS.open(TG_QUEUE_FILE, "r");
  if (!in) return;
  File rest;
  bool failed = false;
  while (in.available()) {
    String line = in.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) continue;
    if (!failed) dbClient.stop();
    if (!failed && sendTelegramPayload(line)) continue;
    if (!failed) { failed = true; rest = LittleFS.open(QUEUE_TMP_FILE, "w"); }
    if (rest) rest.println(line);
  }
  in.close();
  LittleFS.remove(TG_QUEUE_FILE);
  if (failed && rest) {
    rest.close();
    LittleFS.rename(QUEUE_TMP_FILE, TG_QUEUE_FILE);
  }
}

// ------------------------------------------------------------------
// Offline queue (LittleFS) - events survive Wi-Fi drops and reboots
// ------------------------------------------------------------------
void queueEvent(const String& eventJson) {
  File f = LittleFS.open(QUEUE_FILE, "a");
  if (!f) { Serial.println("[Q] open failed"); return; }
  if (f.size() + eventJson.length() > QUEUE_MAX_BYTES) {
    Serial.println("[Q] queue full, event dropped");
    f.close();
    return;
  }
  f.println(eventJson);
  f.close();
  Serial.println("[Q] queued: " + eventJson);
}

// Pushes one event JSON string to Firebase; returns true on success
bool pushEventToFirebase(const String& eventJson) {
  JsonDocument doc;
  if (deserializeJson(doc, eventJson)) return true;      // malformed line: drop it
  doc["server_ts"][".sv"] = "timestamp";
  String body;
  serializeJson(doc, body);
  return fbRequest("POST", "/events", body, nullptr) == 200;
}

void flushQueue() {
  lastQueueRetryMs = millis();
  if (!LittleFS.exists(QUEUE_FILE)) return;
  File in = LittleFS.open(QUEUE_FILE, "r");
  if (!in) return;

  File rest;                 // lines that could not be sent are copied here
  bool failed = false;
  int sent = 0;

  while (in.available()) {
    String line = in.readStringUntil('\n');
    line.trim();
    if (line.length() == 0) continue;

    if (!failed && pushEventToFirebase(line)) {
      sent++;
      JsonDocument ev;
      if (!deserializeJson(ev, line) && strcmp(ev["level"] | "", "info") != 0) {
        sendTelegram(buildAlertText(ev, true));
      }
    } else {
      if (!failed) { failed = true; rest = LittleFS.open(QUEUE_TMP_FILE, "w"); }
      if (rest) rest.println(line);
    }
  }
  in.close();
  LittleFS.remove(QUEUE_FILE);
  if (failed && rest) {
    rest.close();
    LittleFS.rename(QUEUE_TMP_FILE, QUEUE_FILE);
  }
  Serial.printf("[Q] flushed %d event(s)%s\n", sent, failed ? ", some kept for later" : "");
}

// ------------------------------------------------------------------
// Handling messages from the UNO
// ------------------------------------------------------------------
// Splits "TYPE,tempC,humidity,light,weight_g,slot,idle_s" into its fields
bool parseUnoLine(const String& line, UnoLine& m) {
  char buf[72];
  line.toCharArray(buf, sizeof(buf));
  char* parts[8];
  int n = 0;
  char* p = strtok(buf, ",");
  while (p && n < 8) { parts[n++] = p; p = strtok(nullptr, ","); }
  if (n != 7) return false;
  strncpy(m.type, parts[0], sizeof(m.type) - 1);
  m.type[sizeof(m.type) - 1] = 0;
  m.tempC    = atof(parts[1]);
  m.humidity = atof(parts[2]);
  m.light    = atoi(parts[3]);
  m.weightG  = atof(parts[4]);
  m.slot     = atoi(parts[5]);
  m.idleS    = atol(parts[6]);
  return m.slot >= 0 && m.slot < NUM_SLOTS;
}

void updateStatus(const UnoLine& m) {
  JsonDocument st;
  st["tempC"]    = m.tempC;
  st["humidity"] = m.humidity;
  st["light"]    = m.light;
  st["weightG"]  = m.weightG;
  st["slot"]     = m.slot;
  st["slotName"] = SLOT_KEY[m.slot];
  st["idleS"]    = m.idleS;
  st["online"]   = true;
  st["lastSeen"][".sv"] = "timestamp";
  String body;
  serializeJson(st, body);
  fbRequest("PATCH", "/status", body, nullptr);
}

void handleEvent(const UnoLine& m) {
  const EventInfo* info = findEvent(m.type);
  if (!info) { Serial.printf("[UNO] unknown message type '%s'\n", m.type); return; }

  JsonDocument ev;
  ev["type"]     = info->type;
  ev["level"]    = info->level;
  ev["t"]        = nowUtc();                     // device time (UTC epoch, 0 if unknown)
  ev["slot"]     = m.slot;
  ev["slotName"] = SLOT_KEY[m.slot];
  ev["weightG"]  = m.weightG;
  if (strcmp(m.type, "NOMOTION") == 0) ev["value"] = m.idleS / 60;   // minutes without movement
  if (strcmp(m.type, "HOT") == 0)      ev["value"] = m.tempC;

  String evJson;
  serializeJson(ev, evJson);

  if (isOnline() && pushEventToFirebase(evJson)) {
    Serial.println("[FB] event pushed: " + evJson);
    if (strcmp(info->level, "info") != 0) sendTelegram(buildAlertText(ev, false));
  } else {
    queueEvent(evJson);
  }
}

// Called when the UNO restarts (or at boot): give it the time, dose times, mode and network state
void syncUno() {
  sendTimeToUno();
  for (int i = 0; i < NUM_SLOTS; i++) {
    if (scheduleMin[i] >= 0) {
      queueUnoCmd("DOSE," + String(i) + "," + String(scheduleMin[i] / 60) + "," + String(scheduleMin[i] % 60), "");
    }
  }
  if (demoSetting >= 0) queueUnoCmd("DEMO," + String(demoSetting), "");
  lastNetPushMs = 0;                               // NET goes out on the next loop
}

void handleUnoLine(const String& line) {
  if (line.startsWith("ACK,")) {                   // the UNO accepted a command
    handleAck(line.substring(4));
    return;
  }
  if (line == "CareNest ready") {                  // UNO restarted: resend everything it needs
    Serial.println("[UNO] restarted, resending time and schedule");
    syncUno();
    return;
  }
  UnoLine m;
  if (!parseUnoLine(line, m)) {
    Serial.println("[UNO] " + line);              // e.g. "Bad command", "HX711 not found"
    return;
  }
  if (strcmp(m.type, "STATUS") == 0) {
    if (isOnline()) updateStatus(m);
  } else {
    handleEvent(m);
  }
}

void readUno() {
  while (unoSerial.available()) {
    char c = (char)unoSerial.read();
    if (c == '\n') {
      unoLineBuffer.trim();
      if (unoLineBuffer.length() > 0) handleUnoLine(unoLineBuffer);
      unoLineBuffer = "";
    } else if (unoLineBuffer.length() < UNO_LINE_MAX) {
      unoLineBuffer += c;
    } else {
      unoLineBuffer = "";            // line too long / corrupted, drop it
    }
  }
}

// Lets the Serial Monitor stand in for the UNO while testing alone,
// e.g. type  SOS,28.5,60,300,12.3,0,45   or   ACK,OPEN,2
void readUsbFakeUno() {
  if (!USB_FAKE_UNO) return;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n') {
      usbLineBuffer.trim();
      if (usbLineBuffer == "!tgfail on" || usbLineBuffer == "!tgfail off") {
        simulateTgOutage = usbLineBuffer.endsWith("on");
        Serial.println(simulateTgOutage ? "[TEST] Telegram outage simulated" : "[TEST] Telegram outage ended");
      } else if (usbLineBuffer.length() > 0) {
        Serial.println("[USB->as UNO] " + usbLineBuffer);
        handleUnoLine(usbLineBuffer);
      }
      usbLineBuffer = "";
    } else if (usbLineBuffer.length() < UNO_LINE_MAX) {
      usbLineBuffer += c;
    }
  }
}

// ------------------------------------------------------------------
// Command queue to the UNO (each command waits for ACK,<command>)
// ------------------------------------------------------------------
void setCommandStatus(const char* status) {
  fbRequest("PUT", "/control/command/status", String("\"") + status + "\"", nullptr);
}

void queueUnoCmd(const String& line, const String& cmdId) {
  if (cmdCount >= CMD_QUEUE_SIZE) {
    Serial.println("[UNO] command queue full, dropped: " + line);
    return;
  }
  uint8_t idx = (cmdHead + cmdCount) % CMD_QUEUE_SIZE;
  cmdQueue[idx].line = line;
  cmdQueue[idx].cmdId = cmdId;
  cmdCount++;
}

void finishUnoCmd(bool ok) {
  UnoCommand& c = cmdQueue[cmdHead];
  if (ok) Serial.println("[UNO] ACK " + c.line);
  else    Serial.println("[UNO] no ACK, giving up: " + c.line);
  if (c.cmdId.length() > 0 && isOnline()) setCommandStatus(ok ? "done" : "failed");
  cmdHead = (cmdHead + 1) % CMD_QUEUE_SIZE;
  cmdCount--;
  cmdInFlight = false;
}

void handleAck(const String& acked) {
  if (cmdInFlight && acked == cmdQueue[cmdHead].line) finishUnoCmd(true);
}

void pumpUnoCmds() {
  if (cmdCount == 0) return;
  if (!cmdInFlight) {
    cmdInFlight = true;
    cmdTries = 0;
  } else if (millis() - cmdSentAtMs < CMD_ACK_TIMEOUT_MS) {
    return;                                        // still waiting for the ACK
  } else if (cmdTries >= CMD_MAX_TRIES) {
    finishUnoCmd(false);
    return;
  }
  unoSerial.println(cmdQueue[cmdHead].line);       // first try, or a resend
  cmdTries++;
  cmdSentAtMs = millis();
  Serial.println("[UNO] cmd sent: " + cmdQueue[cmdHead].line);
}

// Keeps the UNO's ONLINE/OFFLINE display right (it shows OFFLINE after 150 s of silence)
void pushNetState() {
  bool online = isOnline();
  if (lastNetPushMs != 0 && online == lastNetSent && millis() - lastNetPushMs < NET_PUSH_MS) return;
  lastNetPushMs = millis();
  lastNetSent = online;
  queueUnoCmd(online ? "NET,1" : "NET,0", "");
}

// command: {"cmd":"remind"|"tare", "slot":0-2, "id":"a1", "ts":<epoch s>, "status":"pending"}
void handleCommand(JsonVariant cmd) {
  const char* status = cmd["status"] | "";
  if (strcmp(status, "pending") != 0) return;          // already handled

  const char* name = cmd["cmd"] | "";
  const char* id   = cmd["id"]  | "";
  int  slot = cmd["slot"] | 0;
  long ts   = cmd["ts"]   | 0L;

  // Validation (security): reject stale, malformed or out-of-range commands
  if (strlen(id) == 0 || strlen(id) > 8) { setCommandStatus("rejected"); return; }
  if (isTimeValid() && labs(nowUtc() - ts) > CMD_MAX_AGE_SEC) {
    Serial.println("[CMD] stale command rejected");
    setCommandStatus("expired");
    return;
  }

  if (strcmp(name, "remind") == 0) {               // start that slot's reminder now
    if (slot < 0 || slot >= NUM_SLOTS) { setCommandStatus("rejected"); return; }
    queueUnoCmd("OPEN," + String(slot), id);
  } else if (strcmp(name, "tare") == 0) {          // re-zero the scale
    queueUnoCmd("TARE", id);
  } else {
    setCommandStatus("rejected");
    return;
  }
  setCommandStatus("sent");
}

// Parses "HH:MM" into minutes of the day, or -1
int parseHHMM(const char* hhmm) {
  int h, m;
  if (sscanf(hhmm, "%d:%d", &h, &m) != 2 || h < 0 || h > 23 || m < 0 || m > 59) return -1;
  return h * 60 + m;
}

// Reads /control every few seconds and forwards anything that changed to the UNO
void pollControl() {
  lastPollMs = millis();
  String payload;
  if (fbRequest("GET", "/control", "", &payload) != 200) return;

  JsonDocument doc;
  if (deserializeJson(doc, payload)) return;

  // schedule: {"morning":"08:00","noon":"13:00","night":"20:00"}
  if (doc["schedule"].is<JsonObject>()) {
    for (int i = 0; i < NUM_SLOTS; i++) {
      int mins = parseHHMM(doc["schedule"][SLOT_KEY[i]] | "");
      if (mins >= 0 && mins != scheduleMin[i]) {
        scheduleMin[i] = mins;
        queueUnoCmd("DOSE," + String(i) + "," + String(mins / 60) + "," + String(mins % 60), "");
      }
    }
  }
  // config: {"demoMode":true}
  if (doc["config"]["demoMode"].is<bool>()) {
    int demo = doc["config"]["demoMode"].as<bool>() ? 1 : 0;
    if (demo != demoSetting) {
      demoSetting = demo;
      queueUnoCmd("DEMO," + String(demo), "");
    }
  }
  if (doc["command"].is<JsonObject>()) {
    String id = doc["command"]["id"] | "";
    if (id.length() > 0 && id != lastHandledCmdId) {
      lastHandledCmdId = id;
      handleCommand(doc["command"].as<JsonVariant>());
    }
  }
}

// ------------------------------------------------------------------
// Heartbeat (lets the dashboard show "device offline")
// ------------------------------------------------------------------
void sendHeartbeat() {
  JsonDocument st;
  st["online"] = true;
  st["lastSeen"][".sv"] = "timestamp";
  st["rssi"] = WiFi.RSSI();
  st["freeHeap"] = ESP.getFreeHeap();
  st["uptimeS"] = millis() / 1000;
  String body;
  serializeJson(st, body);
  fbRequest("PATCH", "/status", body, nullptr);
  lastHeartbeatMs = millis();
}

// Logs reconnect time (useful for the performance section of the report)
void onBackOnline() {
  unsigned long downMs = millis() - offlineSinceMs;
  Serial.printf("[NET] back online after %lu ms, free heap %u\n", downMs, ESP.getFreeHeap());
  delay(RECONNECT_SETTLE_MS);                 // Wi-Fi is up before the phone's internet is
  dbClient.stop();                            // the old connection died while offline
  JsonDocument ev;
  ev["type"]  = "reconnected";
  ev["level"] = "info";
  ev["value"] = downMs;
  ev["t"]     = nowUtc();
  String evJson;
  serializeJson(ev, evJson);
  pushEventToFirebase(evJson);
  flushQueue();
  flushTelegramQueue();
  sendHeartbeat();
}

// ------------------------------------------------------------------
// Setup & loop
// ------------------------------------------------------------------
void setup() {
  Serial.begin(115200);          // USB debug
  // 256-byte receive buffer: Firebase calls can block for a few hundred ms
  unoSerial.begin(UNO_BAUD, SWSERIAL_8N1, UNO_RX_PIN, UNO_TX_PIN, false, 256);
  delay(200);
  Serial.println("\n=== CareNest ESP8266 gateway ===");
  // Why did the board last restart? (readable at 115200, unlike the boot ROM message)
  Serial.println("[BOOT] reset reason: " + ESP.getResetReason());
  Serial.println("[BOOT] reset info  : " + ESP.getResetInfo());
  Serial.printf("[BOOT] free heap   : %u bytes\n", ESP.getFreeHeap());

  basePath = String("/devices/") + DEVICE_ID;

  if (!LittleFS.begin()) Serial.println("[FS] LittleFS mount failed");

  connectWifi();
  configTime(TZ_OFFSET_SEC, 0, "pool.ntp.org", "time.google.com");

  dbUrl = FIREBASE_DATABASE_URL;
  while (dbUrl.endsWith("/")) dbUrl.remove(dbUrl.length() - 1);
  dbHost = dbUrl;
  dbHost.replace("https://", "");
  int slash = dbHost.indexOf('/');
  if (slash > 0) dbHost = dbHost.substring(0, slash);
}

void loop() {
  maintainWifi();
  readUno();
  readUsbFakeUno();
  pumpUnoCmds();

  // Sign in (and renew the token every ~55 minutes) whenever Wi-Fi is up
  if (WiFi.status() == WL_CONNECTED && !hasToken() &&
      (lastAuthTryMs == 0 || millis() - lastAuthTryMs > AUTH_RETRY_MS)) {
    if (!tlsProbed) probeTlsHosts();
    firebaseSignIn();
  }

  bool online = isOnline();

  if (online && !wasOnline && offlineSinceMs != 0) onBackOnline();
  if (!online && wasOnline) {
    offlineSinceMs = millis();
    dbClient.stop();             // free the dead connection's ~6 KB now, so reconnecting has room
    Serial.printf("[NET] went offline, free heap %u\n", ESP.getFreeHeap());
  }
  if (online && !wasOnline && offlineSinceMs == 0) {
    offlineSinceMs = 1;          // first connection after boot
    flushQueue();
    sendHeartbeat();
  }
  wasOnline = online;

  if (online && millis() - lastPollMs > CONTROL_POLL_MS) pollControl();

  if (online && millis() - lastHeartbeatMs > HEARTBEAT_MS) sendHeartbeat();

  if (online && millis() - lastTgRetryMs > TG_RETRY_MS) flushTelegramQueue();

  if (online && millis() - lastQueueRetryMs > QUEUE_RETRY_MS) flushQueue();

  if (isTimeValid() && (lastTimePushMs == 0 || millis() - lastTimePushMs > TIME_PUSH_MS)) {
    sendTimeToUno();
  }

  pushNetState();
}
