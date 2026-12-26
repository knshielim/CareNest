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
 *
 * Extra features:
 *   - UNO watchdog: Telegram alert if the pillbox sends nothing for 60 s, and when it is back
 *   - Two-way Telegram bot: /status, /remind, /summary, /help (only from the caregiver chat ids)
 *   - "I'm on it" button on urgent alerts; unacknowledged alerts are repeated (and sent to a
 *     backup contact, TELEGRAM_CHAT_ID_2) up to 2 times
 *   - Daily summary on Telegram at 21:00 and in /daily/<date>
 *   - Low pill stock alert from the load cell (level in control/config/lowPillG)
 *   - Alert cooldown: at most one high-temperature / no-movement alert per 30 min
 *   - Hourly averages in /history/<date>/<hour> for dashboard charts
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
// Closed TCP connections wait in TIME_WAIT for a while and each keeps some RAM. With many
// short TLS connections (Telegram, Firebase) that adds up, so they are released right away.
struct tcp_pcb;
extern struct tcp_pcb* tcp_tw_pcbs;
extern "C" void tcp_abort(struct tcp_pcb* pcb);

#ifndef TELEGRAM_CHAT_ID_2
#define TELEGRAM_CHAT_ID_2 ""   // optional backup contact for unacknowledged alerts
#endif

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

// Extra features
const unsigned long UNO_SILENT_MS      = 60000UL;   // no line from the UNO for this long => alert
const unsigned long UNO_BOOT_GRACE_MS  = 90000UL;   // give the UNO time to start after a reboot
const unsigned long TG_POLL_MS         = 30000UL;   // check Telegram for caregiver messages
const unsigned long TG_POLL_FAST_MS    = 10000UL;   // ...more often while an alert waits for "I'm on it"
const long          TG_MSG_MAX_AGE_SEC = 120;       // ignore old Telegram commands (like the dashboard)
const unsigned long ESCALATE_MS        = 300000UL;  // repeat an unacknowledged urgent alert after 5 min
const unsigned long ESCALATE_DEMO_MS   = 60000UL;   // ...after 1 min in demo mode
const uint8_t       ESCALATE_MAX_ROUNDS = 2;
const unsigned long ALERT_COOLDOWN_MS  = 1800000UL; // at most one HOT / NOMOTION alert per 30 min
const int           SUMMARY_HOUR       = 21;        // daily summary at 9 pm local time
const float         LOW_PILL_DEFAULT_G = 3.0f;      // low-stock level unless control/config/lowPillG says otherwise
const float         REFILL_MARGIN_G    = 1.0f;      // weight must rise this much above the level to count as refilled
const uint8_t       WEIGHT_CONFIRM_N   = 3;         // readings in a row (30 s) before low/refill is believed
const char*         TODAY_FILE         = "/today.json";
const uint32_t      LOW_HEAP_BYTES     = 5000;      // below this for LOW_HEAP_MS: save state and restart cleanly
const unsigned long LOW_HEAP_MS        = 60000UL;
const char*         RESTART_NOTE_FILE  = "/restart_note.txt";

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
bool   bootLogged = false;
uint32_t heapMin = 0xFFFFFFFF;     // lowest free heap seen since boot (sent with the heartbeat)
unsigned long lowHeapSinceMs = 0;
unsigned long lastMemLogMs = 0;         // a "gateway_started" event (with the restart reason) is sent once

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

// --- Extra features: state ---
// UNO watchdog
unsigned long lastUnoLineMs = 0;
bool   unoSilentAlerted = false;

// Latest readings (for /status, history and the low-stock check)
struct Reading { bool valid; float tempC, humidity, weightG; int light, slot; long idleS; };
Reading lastReading = {false, 0, 0, 0, 0, 0, 0};

// Low pill stock
float   lowPillG = LOW_PILL_DEFAULT_G;
uint8_t lowCount = 0, refillCount = 0;
bool    lowAlerted = false;

// Alert cooldown
struct Cooldown { const char* type; unsigned long lastMs; bool used; };
Cooldown cooldowns[] = { {"temperature_high", 0, false}, {"inactivity", 0, false} };

// Urgent alerts waiting for "I'm on it"
struct PendingAlert { bool active; uint16_t id; unsigned long firstMs, lastMs; uint8_t rounds; String type; String text; };
const uint8_t MAX_PENDING = 4;
PendingAlert pendingAlerts[MAX_PENDING];

// Telegram bot
int64_t tgOffset = -1;           // next update_id to ask Telegram for (-1 = only the latest)
unsigned long lastTgPollMs = 0;
String  tgReplyChat;             // who sent /remind; told when the UNO answers

// Today's numbers for the daily summary (kept in flash so a restart does not reset them)
struct DayStats {
  char date[11];
  uint16_t taken, late, missed, undue, sos, alerts, acked;
  uint32_t ackSecs;
  float tMin, tMax;
  bool summarySent;
};
DayStats today;

// Hourly history
int      histHour = -1;
char     histDate[11] = "";
float    hSumT = 0, hSumH = 0, hMaxT = -100, hMinT = 200;
long     hSumL = 0;
uint16_t hN = 0;
String   pendingHistPath, pendingHistBody;
unsigned long lastClockCheckMs = 0;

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
void tcpCleanup() {
  while (tcp_tw_pcbs != nullptr) tcp_abort(tcp_tw_pcbs);
}

bool isTimeValid() {
  return time(nullptr) > 1700000000;   // after Nov 2023 => NTP has synced
}

long nowUtc() {
  return isTimeValid() ? (long)time(nullptr) : 0;
}

void queueUnoCmd(const String& line, const String& cmdId);
void logEvent(JsonDocument& ev);
void notifyAlert(JsonDocument& ev, bool delayed);
bool sendTelegramTo(const String& chatId, const String& text, uint16_t ackId);

// "45 s", "12 min", "1 h 05 min"
String fmtDuration(unsigned long secs) {
  if (secs < 60) return String(secs) + " s";
  if (secs < 3600) return String(secs / 60) + " min";
  char b[16];
  snprintf(b, sizeof(b), "%lu h %02lu min", secs / 3600, (secs % 3600) / 60);
  return String(b);
}

// Local date "YYYY-MM-DD" (empty if the clock is not set yet)
String localDate() {
  if (!isTimeValid()) return String();
  time_t now = time(nullptr);
  struct tm* lt = localtime(&now);
  char b[11];
  snprintf(b, sizeof(b), "%04d-%02d-%02d", lt->tm_year + 1900, lt->tm_mon + 1, lt->tm_mday);
  return String(b);
}

// A new event document with the device time filled in
void initEvent(JsonDocument& ev, const char* type, const char* level) {
  ev["type"]  = type;
  ev["level"] = level;
  ev["t"]     = nowUtc();
}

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
  tcpCleanup();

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
    if (code < 0) { dbClient.stop(); tcpCleanup(); } // connection broken: reconnect next time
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
  } else if (type == "uno_unresponsive") {
    msg = "📵 The pillbox has stopped responding (no data for " + fmtDuration(ev["value"] | 0UL) +
          "). Please check its power and cable.";
  } else if (type == "uno_recovered") {
    msg = "✅ The pillbox is responding again (it was silent for " + fmtDuration(ev["value"] | 0UL) + ").";
  } else if (type == "low_pill_stock") {
    msg = "💊 Pills are running low (" + String(ev["value"] | 0.0f, 1) + " g left in the box). Please refill it soon.";
  } else {
    msg = "CareNest alert: " + type;
  }
  if (delayed) msg += "\n(Delayed — the device was offline when this happened.)";
  return msg;
}

// Opens a short-lived TLS connection to Telegram and calls one Bot API method (POST, JSON);
// returns the HTTP code and, when asked, the reply. The Firebase connection is closed first,
// because the ESP8266 cannot hold two encrypted connections at once.
// Telegram's root certificate, parsed once and kept (re-parsing it for every request churned the heap)
BearSSL::X509List* telegramCert = nullptr;

int telegramCall(const char* method, const String& payload, String* response) {
  if (simulateTgOutage) {                     // fault-injection test, see readUsbFakeUno()
    Serial.println("[TG] attempt failed (simulated outage)");
    return -99;
  }
  dbClient.stop();
  int code = -1, sslErr = 0;
  {                                           // the TLS client lives only inside this block
    BearSSL::WiFiClientSecure client;
    if (TELEGRAM_VERIFY_CERT && isTimeValid()) {
      if (!telegramCert) telegramCert = new BearSSL::X509List(TELEGRAM_CERTIFICATE_ROOT);
      client.setTrustAnchors(telegramCert);
    } else {
      client.setInsecure();
    }
    // 1 KB records if Telegram agreed to them; otherwise 8 KB is enough for its handshake and
    // short replies, and still fits in memory (the 16 KB default does not)
    if (tgSmallBuf) client.setBufferSizes(TLS_SMALL_BUF, TLS_SMALL_BUF);
    else client.setBufferSizes(TELEGRAM_TLS_RX, 1024);

    HTTPClient http;
    http.setTimeout(10000);                   // phone hotspots can be slow to answer
    String url = String("https://api.telegram.org/bot") + TELEGRAM_BOT_TOKEN + "/" + method;
    if (http.begin(client, url)) {
      http.addHeader("Content-Type", "application/json");
      code = http.POST(payload);
      if (response && code > 0) *response = http.getString();
      http.end();
    }
    sslErr = client.getLastSSLError();
    client.stop();
  }                                           // client fully destroyed here
  tcpCleanup();
  if (code != 200) Serial.printf("[TG] %s failed, HTTP %d, TLS error %d\n", method, code, sslErr);
  return code;
}

int telegramAttempt(const String& payload) {
  return telegramCall("sendMessage", payload, nullptr);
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

// Sends a message to one chat. ackId > 0 adds an "I'm on it" button (see handleAckButton).
// Returns true if Telegram accepted it; otherwise it is kept in flash and retried.
bool sendTelegramTo(const String& chatId, const String& text, uint16_t ackId) {
  JsonDocument body;
  body["chat_id"] = chatId;
  body["text"] = text;
  if (ackId > 0) {
    body["reply_markup"]["inline_keyboard"][0][0]["text"] = "✅ I'm on it";
    body["reply_markup"]["inline_keyboard"][0][0]["callback_data"] = "ack:" + String(ackId);
  }
  String payload;
  serializeJson(body, payload);

  if (WiFi.status() != WL_CONNECTED) { queueTelegram(payload); return false; }
  Serial.printf("[TG] free heap before send: %u\n", ESP.getFreeHeap());
  if (sendTelegramPayload(payload)) return true;
  queueTelegram(payload);                                         // never lose an alert
  return false;
}

void sendTelegram(const String& text) {
  sendTelegramTo(TELEGRAM_CHAT_ID, text, 0);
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
        notifyAlert(ev, true);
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
  initEvent(ev, info->type, info->level);        // t = device time (UTC epoch, 0 if unknown)
  ev["slot"]     = m.slot;
  ev["slotName"] = SLOT_KEY[m.slot];
  ev["weightG"]  = m.weightG;
  if (strcmp(m.type, "NOMOTION") == 0) ev["value"] = m.idleS / 60;   // minutes without movement
  if (strcmp(m.type, "HOT") == 0)      ev["value"] = m.tempC;
  logEvent(ev);
}

// ------------------------------------------------------------------
// Events: log to Firebase (or the offline queue), count for today, alert the caregiver
// ------------------------------------------------------------------
void saveToday();
void rollDayIfNeeded();

void countForToday(JsonDocument& ev) {
  rollDayIfNeeded();
  String type = ev["type"] | "";
  String level = ev["level"] | "info";
  bool changed = true;
  if (type == "dose_taken") today.taken++;
  else if (type == "dose_taken_late") { today.taken++; today.late++; }
  else if (type == "dose_missed") today.missed++;
  else if (type == "pill_taken_off_schedule") today.undue++;
  else if (type == "sos") today.sos++;
  else changed = false;
  if (level != "info") { today.alerts++; changed = true; }
  if (changed) saveToday();
}

void logEvent(JsonDocument& ev) {
  countForToday(ev);
  String evJson;
  serializeJson(ev, evJson);
  if (isOnline() && pushEventToFirebase(evJson)) {
    Serial.println("[FB] event pushed: " + evJson);
    notifyAlert(ev, false);
  } else {
    queueEvent(evJson);                          // alerts go out, marked "Delayed", when it is flushed
  }
}

// Repeated alerts about the same slow problem are muted for ALERT_COOLDOWN_MS
bool inCooldown(const String& type) {
  for (Cooldown& c : cooldowns) {
    if (type != c.type) continue;
    if (c.used && millis() - c.lastMs < ALERT_COOLDOWN_MS) return true;
    c.used = true;
    c.lastMs = millis();
  }
  return false;
}

// Urgent alerts that need someone to tap "I'm on it"
bool needsAck(const String& type) {
  return type == "sos" || type == "dose_missed" || type == "uno_unresponsive";
}

uint16_t addPendingAlert(const String& type, const String& text) {
  uint8_t slot = 0;
  for (uint8_t i = 0; i < MAX_PENDING; i++) {    // a free slot, else the oldest one
    if (!pendingAlerts[i].active) { slot = i; break; }
    if (pendingAlerts[i].firstMs < pendingAlerts[slot].firstMs) slot = i;
  }
  PendingAlert& p = pendingAlerts[slot];
  p.active  = true;
  p.id      = 1 + (uint16_t)(ESP.random() % 60000);   // random, so a button from before a restart cannot match
  p.firstMs = p.lastMs = millis();
  p.rounds  = 0;
  p.type    = type;
  p.text    = text;
  return p.id;
}

bool anyPendingAlert() {
  for (PendingAlert& p : pendingAlerts) if (p.active) return true;
  return false;
}

void clearPendingAlerts(const String& type) {
  for (PendingAlert& p : pendingAlerts) if (p.active && p.type == type) p.active = false;
}

void notifyAlert(JsonDocument& ev, bool delayed) {
  String type = ev["type"] | "";
  String level = ev["level"] | "info";
  if (level == "info") return;
  if (!delayed && inCooldown(type)) {
    Serial.println("[ALERT] same alert sent recently, Telegram skipped: " + type);
    return;
  }
  String text = buildAlertText(ev, delayed);
  uint16_t ackId = needsAck(type) ? addPendingAlert(type, text) : 0;
  sendTelegramTo(TELEGRAM_CHAT_ID, text, ackId);
}

// Repeats urgent alerts nobody acknowledged, also to the backup contact if there is one
void checkEscalations() {
  unsigned long interval = (demoSetting == 1) ? ESCALATE_DEMO_MS : ESCALATE_MS;
  for (PendingAlert& p : pendingAlerts) {
    if (!p.active || millis() - p.lastMs < interval) continue;
    unsigned long waitedS = (millis() - p.firstMs) / 1000;
    if (p.rounds >= ESCALATE_MAX_ROUNDS) {        // give up and record it
      p.active = false;
      JsonDocument ev;
      initEvent(ev, "alert_unacknowledged", "info");
      ev["alertType"] = p.type;
      ev["value"] = waitedS;
      logEvent(ev);
      continue;
    }
    p.rounds++;
    p.lastMs = millis();
    String msg = "⏰ Not acknowledged after " + fmtDuration(waitedS) + ":\n" + p.text;
    Serial.printf("[ALERT] escalation %u for %s\n", p.rounds, p.type.c_str());
    sendTelegramTo(TELEGRAM_CHAT_ID, msg, p.id);
    if (strlen(TELEGRAM_CHAT_ID_2) > 0) sendTelegramTo(TELEGRAM_CHAT_ID_2, "👥 Backup contact: " + msg, p.id);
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

// Low pill stock: alert once when the weight stays under the level, re-arm after a refill
void checkLowPill(float w) {
  if (w < -1.0f) return;                           // scale not ready or not zeroed
  if (!lowAlerted) {
    lowCount = (w < lowPillG) ? lowCount + 1 : 0;
    if (lowCount >= WEIGHT_CONFIRM_N) {
      lowAlerted = true;
      lowCount = 0;
      saveToday();
      JsonDocument ev;
      initEvent(ev, "low_pill_stock", "alert");
      ev["value"] = w;
      ev["weightG"] = w;
      logEvent(ev);
    }
  } else {
    refillCount = (w > lowPillG + REFILL_MARGIN_G) ? refillCount + 1 : 0;
    if (refillCount >= WEIGHT_CONFIRM_N) {
      lowAlerted = false;
      refillCount = 0;
      saveToday();
      JsonDocument ev;
      initEvent(ev, "pills_refilled", "info");
      ev["value"] = w;
      ev["weightG"] = w;
      logEvent(ev);
    }
  }
}

// A STATUS line: remember it, add it to this hour's averages and today's min/max
void recordReading(const UnoLine& m) {
  lastReading = {true, m.tempC, m.humidity, m.weightG, m.light, m.slot, m.idleS};
  hSumT += m.tempC; hSumH += m.humidity; hSumL += m.light; hN++;
  if (m.tempC > hMaxT) hMaxT = m.tempC;
  if (m.tempC < hMinT) hMinT = m.tempC;
  if (today.tMax < -50 || m.tempC > today.tMax) today.tMax = m.tempC;
  if (today.tMin > 150 || m.tempC < today.tMin) today.tMin = m.tempC;
  checkLowPill(m.weightG);
}

void handleUnoLine(const String& line) {
  // Watchdog: any line means the UNO is alive
  if (unoSilentAlerted) {
    unoSilentAlerted = false;
    clearPendingAlerts("uno_unresponsive");
    JsonDocument ev;
    initEvent(ev, "uno_recovered", "notice");
    ev["value"] = (millis() - lastUnoLineMs) / 1000;
    lastUnoLineMs = millis();
    logEvent(ev);
    syncUno();                                     // it may have restarted: resend time and schedule
  }
  lastUnoLineMs = millis();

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
    recordReading(m);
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
      } else if (usbLineBuffer == "!summary") {   // test: send the daily summary now
        sendDailySummary();
      } else if (usbLineBuffer == "!hour") {      // test: close this hour's history now
        flushHistoryHour();
        sendPendingHistory();
      } else if (usbLineBuffer == "!poll") {      // test: check Telegram now
        pollTelegram();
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
  if (c.cmdId == "tg") {                           // started from Telegram: answer there
    sendTelegramTo(tgReplyChat, ok ? "✅ The reminder is now running on the pillbox."
                                   : "❌ The pillbox did not answer. Please check its power and cable.", 0);
  } else if (c.cmdId.length() > 0 && isOnline()) {
    setCommandStatus(ok ? "done" : "failed");
  }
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
  if (doc["config"]["lowPillG"].is<float>()) lowPillG = doc["config"]["lowPillG"].as<float>();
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
// UNO watchdog
// ------------------------------------------------------------------
void checkUnoWatchdog() {
  if (unoSilentAlerted || millis() < UNO_BOOT_GRACE_MS) return;
  if (millis() - lastUnoLineMs < UNO_SILENT_MS) return;
  unoSilentAlerted = true;
  Serial.println("[UNO] no data from the pillbox, alerting");
  JsonDocument ev;
  initEvent(ev, "uno_unresponsive", "alert");
  ev["value"] = (millis() - lastUnoLineMs) / 1000;
  logEvent(ev);
}

// ------------------------------------------------------------------
// Daily numbers, daily summary and hourly history
// ------------------------------------------------------------------
void resetToday(const String& date) {
  memset(&today, 0, sizeof(today));
  strncpy(today.date, date.c_str(), sizeof(today.date) - 1);
  today.tMin = 200;                                // "no reading yet"
  today.tMax = -100;
}

void saveToday() {
  JsonDocument d;
  d["date"] = today.date;
  d["taken"] = today.taken;   d["late"] = today.late;     d["missed"] = today.missed;
  d["undue"] = today.undue;   d["sos"] = today.sos;       d["alerts"] = today.alerts;
  d["acked"] = today.acked;   d["ackSecs"] = today.ackSecs;
  d["tMin"] = today.tMin;     d["tMax"] = today.tMax;     d["sent"] = today.summarySent;
  d["low"] = lowAlerted;                           // not daily, but must also survive a restart
  File f = LittleFS.open(TODAY_FILE, "w");
  if (!f) return;
  serializeJson(d, f);
  f.close();
}

void loadToday() {
  resetToday("");
  File f = LittleFS.open(TODAY_FILE, "r");
  if (!f) return;
  JsonDocument d;
  if (!deserializeJson(d, f)) {
    strncpy(today.date, d["date"] | "", sizeof(today.date) - 1);
    today.taken = d["taken"] | 0;  today.late = d["late"] | 0;   today.missed = d["missed"] | 0;
    today.undue = d["undue"] | 0;  today.sos = d["sos"] | 0;     today.alerts = d["alerts"] | 0;
    today.acked = d["acked"] | 0;  today.ackSecs = d["ackSecs"] | 0;
    today.tMin = d["tMin"] | 200.0f; today.tMax = d["tMax"] | -100.0f;
    today.summarySent = d["sent"] | false;
    lowAlerted = d["low"] | false;
  }
  f.close();
}

int adherencePct() {
  int due = today.taken + today.missed;
  return due > 0 ? (today.taken * 100 + due / 2) / due : -1;
}

void writeDaily() {
  if (!isOnline() || today.date[0] == 0) return;
  JsonDocument d;
  d["taken"] = today.taken;        d["late"] = today.late;       d["missed"] = today.missed;
  d["offSchedule"] = today.undue;  d["sos"] = today.sos;         d["alerts"] = today.alerts;
  d["acknowledged"] = today.acked;
  if (today.acked > 0) d["avgAckS"] = today.ackSecs / today.acked;
  if (adherencePct() >= 0) d["adherencePct"] = adherencePct();
  if (today.tMax > -50) { d["tempMin"] = serialized(String(today.tMin, 1)); d["tempMax"] = serialized(String(today.tMax, 1)); }
  String body;
  serializeJson(d, body);
  fbRequest("PUT", String("/daily/") + today.date, body, nullptr);
}

// Starts a new day at local midnight (the finished day is saved to /daily first)
void rollDayIfNeeded() {
  String d = localDate();
  if (d.length() == 0 || d == today.date) return;
  if (today.date[0] == 0) {                        // counted before the clock was set: keep the counts
    strncpy(today.date, d.c_str(), sizeof(today.date) - 1);
  } else {
    writeDaily();
    resetToday(d);
  }
  saveToday();
}

String summaryText() {
  String s = String("📋 CareNest daily summary, ") + today.date + "\n";
  if (today.taken + today.missed == 0) {
    s += "💊 No doses recorded yet today\n";
  } else {
    s += "💊 Doses: " + String(today.taken) + " taken";
    if (today.late > 0) s += " (" + String(today.late) + " late)";
    s += ", " + String(today.missed) + " missed. Adherence " + String(adherencePct()) + "%\n";
  }
  s += "⚠️ Taken off schedule: " + String(today.undue) + " · 🚨 SOS: " + String(today.sos) + "\n";
  if (today.tMax > -50) s += "🌡️ Temperature: " + String(today.tMin, 1) + " to " + String(today.tMax, 1) + " °C\n";
  s += "🔔 Alerts: " + String(today.alerts);
  if (today.acked > 0) s += ", " + String(today.acked) + " acknowledged (average " + fmtDuration(today.ackSecs / today.acked) + ")";
  return s;
}

void sendDailySummary() {
  rollDayIfNeeded();
  sendTelegram(summaryText());
  writeDaily();
}

// Closes the current hour: averages go to /history/<date>/<hour> (kept and retried if offline)
void flushHistoryHour() {
  if (hN == 0 || histDate[0] == 0) return;
  JsonDocument d;
  d["tempC"]    = serialized(String(hSumT / hN, 1));
  d["tempMin"]  = serialized(String(hMinT, 1));
  d["tempMax"]  = serialized(String(hMaxT, 1));
  d["humidity"] = serialized(String(hSumH / hN, 0));
  d["light"]    = hSumL / hN;
  if (lastReading.valid) d["weightG"] = serialized(String(lastReading.weightG, 1));
  d["samples"]  = hN;
  pendingHistBody = "";
  serializeJson(d, pendingHistBody);
  char path[32];
  snprintf(path, sizeof(path), "/history/%s/%02d", histDate, histHour);
  pendingHistPath = path;
  hSumT = hSumH = 0; hSumL = 0; hN = 0; hMaxT = -100; hMinT = 200;
  Serial.println("[HIST] " + pendingHistPath + " " + pendingHistBody);
}

void sendPendingHistory() {
  if (pendingHistPath.length() == 0 || !isOnline()) return;
  if (fbRequest("PUT", pendingHistPath, pendingHistBody, nullptr) == 200) {
    pendingHistPath = "";
    pendingHistBody = "";
  }
}

// Runs every few seconds: new day, new hour, 9 pm summary
void checkClock() {
  if (!isTimeValid()) return;
  rollDayIfNeeded();
  time_t now = time(nullptr);
  struct tm* lt = localtime(&now);
  int hour = lt->tm_hour;
  if (histHour < 0) {
    histHour = hour;
    localDate().toCharArray(histDate, sizeof(histDate));
  } else if (hour != histHour) {
    flushHistoryHour();
    histHour = hour;
    localDate().toCharArray(histDate, sizeof(histDate));
  }
  sendPendingHistory();
  if (hour >= SUMMARY_HOUR && !today.summarySent && isOnline()) {
    today.summarySent = true;
    saveToday();
    sendDailySummary();
  }
}

// ------------------------------------------------------------------
// Two-way Telegram bot
// ------------------------------------------------------------------
String chatIdString(int64_t id) {
  char b[24];
  snprintf(b, sizeof(b), "%lld", (long long)id);
  return String(b);
}

bool isAllowedChat(int64_t id) {
  if (id == atoll(TELEGRAM_CHAT_ID)) return true;
  return strlen(TELEGRAM_CHAT_ID_2) > 0 && id == atoll(TELEGRAM_CHAT_ID_2);
}

String helpText() {
  return "CareNest bot commands:\n"
         "/status: live readings from the pillbox\n"
         "/remind: start a dose reminder now\n"
         "/summary: today's doses and alerts\n\n"
         "Urgent alerts have an \"I'm on it\" button. If nobody taps it, the alert is repeated.";
}

String nextDoseLine() {
  if (!isTimeValid()) return "";
  time_t now = time(nullptr);
  struct tm* lt = localtime(&now);
  int cur = lt->tm_hour * 60 + lt->tm_min;
  int best = -1, bestSlot = -1, first = -1, firstSlot = -1;
  for (int i = 0; i < NUM_SLOTS; i++) {
    int m = scheduleMin[i];
    if (m < 0) continue;
    if (m > cur && (best < 0 || m < best)) { best = m; bestSlot = i; }
    if (first < 0 || m < first) { first = m; firstSlot = i; }
  }
  if (best < 0) { best = first; bestSlot = firstSlot; }
  if (best < 0) return "";
  char b[64];
  snprintf(b, sizeof(b), "⏰ Next dose: %s at %02d:%02d\n", SLOT_KEY[bestSlot], best / 60, best % 60);
  return String(b);
}

String statusText() {
  String s = "📊 CareNest status\n";
  if (!lastReading.valid) {
    s += "Pillbox: no data yet\n";
  } else {
    if (unoSilentAlerted) s += "📵 Pillbox: NOT responding (" + fmtDuration((millis() - lastUnoLineMs) / 1000) + ")\n";
    else s += "✅ Pillbox: responding\n";
    s += "🌡️ " + String(lastReading.tempC, 1) + " °C · 💧 " + String(lastReading.humidity, 0) + " % humidity\n";
    s += "💊 Pills in box: " + String(lastReading.weightG, 1) + " g";
    s += lowAlerted ? " (low, please refill)\n" : "\n";
  }
  s += nextDoseLine();
  s += "📅 Today: " + String(today.taken) + " taken, " + String(today.missed) + " missed\n";
  s += "📶 Wi-Fi " + String(WiFi.RSSI()) + " dBm";
  if (demoSetting == 1) s += " · demo mode ON";
  return s;
}

void answerCallback(const String& callbackId, const String& text) {
  JsonDocument b;
  b["callback_query_id"] = callbackId;
  b["text"] = text;
  String payload;
  serializeJson(b, payload);
  telegramCall("answerCallbackQuery", payload, nullptr);
}

// Starts a reminder from Telegram; the reply comes when the UNO answers (finishUnoCmd)
void startRemoteRemind(int slot, const String& chat, const String& who) {
  tgReplyChat = chat;
  queueUnoCmd("OPEN," + String(slot), "tg");
  JsonDocument ev;
  initEvent(ev, "remote_reminder", "info");
  ev["slot"] = slot;
  ev["slotName"] = SLOT_KEY[slot];
  ev["by"] = who;
  ev["via"] = "telegram";
  logEvent(ev);
}

void handleAckButton(uint16_t id, const String& who, const String& callbackId) {
  for (PendingAlert& p : pendingAlerts) {
    if (!p.active || p.id != id) continue;
    p.active = false;
    unsigned long secs = (millis() - p.firstMs) / 1000;
    today.acked++;
    today.ackSecs += secs;
    saveToday();
    answerCallback(callbackId, "Thanks, marked as handled");
    String msg = "👍 " + who + " is handling it (after " + fmtDuration(secs) + ").";
    sendTelegramTo(TELEGRAM_CHAT_ID, msg, 0);
    if (p.rounds > 0 && strlen(TELEGRAM_CHAT_ID_2) > 0) sendTelegramTo(TELEGRAM_CHAT_ID_2, msg, 0);
    JsonDocument ev;
    initEvent(ev, "alert_acknowledged", "info");
    ev["alertType"] = p.type;
    ev["value"] = secs;
    ev["by"] = who;
    logEvent(ev);
    return;
  }
  answerCallback(callbackId, "This alert was already handled.");
}

void handleTgMessage(JsonObject m) {
  int64_t chat = m["chat"]["id"] | (int64_t)0;
  String who = m["from"]["first_name"] | "Someone";
  if (!isAllowedChat(chat)) {                       // security: strangers who find the bot get nothing
    Serial.printf("[BOT] message from unknown chat %lld ignored\n", (long long)chat);
    JsonDocument ev;
    initEvent(ev, "telegram_rejected", "info");
    ev["by"] = who;
    logEvent(ev);
    return;
  }
  long date = m["date"] | 0L;
  if (isTimeValid() && labs(nowUtc() - date) > TG_MSG_MAX_AGE_SEC) {
    Serial.println("[BOT] old message ignored");
    return;
  }
  String text = m["text"] | "";
  text.trim();
  text.toLowerCase();
  int at = text.indexOf('@');                      // "/status@CareNestAlertBot"
  int sp = text.indexOf(' ');
  if (at > 0 && (sp < 0 || at < sp)) text.remove(at, (sp < 0 ? text.length() : sp) - at);
  String chatStr = chatIdString(chat);
  Serial.println("[BOT] " + who + ": " + text);

  if (text.startsWith("/status")) {
    sendTelegramTo(chatStr, statusText(), 0);
  } else if (text.startsWith("/summary")) {
    rollDayIfNeeded();
    sendTelegramTo(chatStr, summaryText(), 0);
  } else if (text.startsWith("/remind")) {
    String arg = text.substring(7);
    arg.trim();
    int slot = -1;
    for (int i = 0; i < NUM_SLOTS; i++) if (arg == SLOT_KEY[i] || arg == String(i)) slot = i;
    if (slot >= 0) {
      startRemoteRemind(slot, chatStr, who);
    } else {                                       // no slot given: offer buttons
      JsonDocument b;
      b["chat_id"] = chatStr;
      b["text"] = "Which dose should the pillbox remind about now?";
      for (int i = 0; i < NUM_SLOTS; i++) {
        b["reply_markup"]["inline_keyboard"][0][i]["text"] = SLOT_KEY[i];
        b["reply_markup"]["inline_keyboard"][0][i]["callback_data"] = "remind:" + String(i);
      }
      String payload;
      serializeJson(b, payload);
      telegramCall("sendMessage", payload, nullptr);
    }
  } else {
    sendTelegramTo(chatStr, helpText(), 0);        // /start, /help or anything else
  }
}

void handleTgCallback(JsonObject c) {
  String callbackId = c["id"] | "";
  String data = c["data"] | "";
  String who = c["from"]["first_name"] | "Someone";
  int64_t chat = c["message"]["chat"]["id"] | (int64_t)0;
  if (!isAllowedChat(chat)) {
    answerCallback(callbackId, "Not allowed");
    return;
  }
  Serial.println("[BOT] button " + data + " by " + who);
  if (data.startsWith("ack:")) {
    handleAckButton((uint16_t)data.substring(4).toInt(), who, callbackId);
  } else if (data.startsWith("remind:")) {
    int slot = data.substring(7).toInt();
    if (slot < 0 || slot >= NUM_SLOTS) return;
    answerCallback(callbackId, String("Starting the ") + SLOT_KEY[slot] + " reminder");
    startRemoteRemind(slot, chatIdString(chat), who);
  }
}

// Asks Telegram for new messages and button taps (short request, no long polling, so the
// gateway keeps serving the UNO; one TLS connection at a time)
void pollTelegram() {
  lastTgPollMs = millis();
  JsonDocument req;
  req["offset"] = tgOffset;
  req["limit"] = 5;
  req["timeout"] = 0;
  req["allowed_updates"][0] = "message";
  req["allowed_updates"][1] = "callback_query";
  String payload;
  serializeJson(req, payload);
  String resp;
  if (telegramCall("getUpdates", payload, &resp) != 200) return;

  JsonDocument filter;
  JsonObject f = filter["result"][0].to<JsonObject>();
  f["update_id"] = true;
  f["message"]["chat"]["id"] = true;
  f["message"]["from"]["first_name"] = true;
  f["message"]["text"] = true;
  f["message"]["date"] = true;
  f["callback_query"]["id"] = true;
  f["callback_query"]["data"] = true;
  f["callback_query"]["from"]["first_name"] = true;
  f["callback_query"]["message"]["chat"]["id"] = true;
  JsonDocument res;
  DeserializationError err = deserializeJson(res, resp, DeserializationOption::Filter(filter));
  resp = String();                                 // free the raw reply before answering
  if (err) { Serial.printf("[BOT] bad reply: %s\n", err.c_str()); return; }

  for (JsonObject u : res["result"].as<JsonArray>()) {
    int64_t uid = u["update_id"] | (int64_t)0;
    if (uid + 1 > tgOffset) tgOffset = uid + 1;    // Telegram forgets updates below the offset
    if (u["message"].is<JsonObject>()) handleTgMessage(u["message"].as<JsonObject>());
    else if (u["callback_query"].is<JsonObject>()) handleTgCallback(u["callback_query"].as<JsonObject>());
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
  st["heapMin"] = heapMin;
  st["maxBlock"] = ESP.getMaxFreeBlockSize();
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
// Memory watch: logs free memory, and restarts cleanly (state is in flash) if it stays too low
// ------------------------------------------------------------------
void checkMemory() {
  uint32_t h = ESP.getFreeHeap();
  if (h < heapMin) heapMin = h;
  if (millis() - lastMemLogMs > 60000UL) {
    lastMemLogMs = millis();
    Serial.printf("[MEM] free %u, largest block %u, lowest %u\n", h, ESP.getMaxFreeBlockSize(), heapMin);
  }
  if (h >= LOW_HEAP_BYTES) { lowHeapSinceMs = 0; return; }
  if (lowHeapSinceMs == 0) { lowHeapSinceMs = millis(); return; }
  if (millis() - lowHeapSinceMs < LOW_HEAP_MS) return;
  Serial.printf("[MEM] free memory below %u bytes for a minute, restarting\n", LOW_HEAP_BYTES);
  saveToday();
  File f = LittleFS.open(RESTART_NOTE_FILE, "w");
  if (f) { f.print("low_memory"); f.close(); }
  dbClient.stop();
  delay(100);
  ESP.restart();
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
  loadToday();
  lastUnoLineMs = millis();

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
  if (online && !bootLogged) {   // record why the gateway (re)started, for diagnosing crashes
    bootLogged = true;
    JsonDocument ev;
    initEvent(ev, "gateway_started", "info");
    ev["reason"] = ESP.getResetReason();
    if (ESP.getResetInfoPtr()->reason == REASON_EXCEPTION_RST) ev["info"] = ESP.getResetInfo();   // crash details
    if (LittleFS.exists(RESTART_NOTE_FILE)) {      // restarted on purpose by checkMemory()
      File f = LittleFS.open(RESTART_NOTE_FILE, "r");
      if (f) { ev["note"] = f.readString(); f.close(); }
      LittleFS.remove(RESTART_NOTE_FILE);
    }
    ev["freeHeap"] = ESP.getFreeHeap();
    logEvent(ev);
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

  // Extra features
  checkMemory();
  checkUnoWatchdog();
  if (millis() - lastClockCheckMs > 5000UL) {
    lastClockCheckMs = millis();
    checkClock();
  }
  if (online) checkEscalations();
  unsigned long tgEvery = anyPendingAlert() ? TG_POLL_FAST_MS : TG_POLL_MS;
  if (isOnline() && !cmdInFlight && millis() - lastTgPollMs > tgEvery) pollTelegram();
}
