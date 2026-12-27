#include <ESP8266WiFi.h>
#include <WiFiClientSecure.h>
#include <ESP8266HTTPClient.h>
#include <SoftwareSerial.h>
#include <LittleFS.h>
#include <time.h>
#include <ArduinoJson.h>
#include <UniversalTelegramBot.h> 
#include "secrets.h"  

struct tcp_pcb;
extern struct tcp_pcb* tcp_tw_pcbs;
extern "C" void tcp_abort(struct tcp_pcb* pcb);

#ifndef TELEGRAM_CHAT_ID_2
#define TELEGRAM_CHAT_ID_2 ""
#endif

// ---- Settings ----
const uint8_t  UNO_RX_PIN = D5;   // from the UNO
const uint8_t  UNO_TX_PIN = D6;   // to the UNO
const long     UNO_BAUD   = 9600;

const char*    DEVICE_ID  = "carenest01";
const uint8_t  NUM_SLOTS  = 3;   // 0 morning, 1 noon, 2 night
const char* const SLOT_KEY[NUM_SLOTS] = {"morning", "noon", "night"};

const long     TZ_OFFSET_SEC          = 8 * 3600;   // Malaysia, UTC+8
const unsigned long HEARTBEAT_MS      = 60000UL;
const unsigned long TIME_PUSH_MS      = 3600000UL;
const unsigned long WIFI_RETRY_MS     = 10000UL;
const unsigned long CMD_ACK_TIMEOUT_MS = 1000UL;
const unsigned long NET_PUSH_MS       = 60000UL;   // the UNO shows OFFLINE after 150 s without news
const uint8_t  CMD_MAX_TRIES          = 3;
const long     CMD_MAX_AGE_SEC        = 120;   
const uint16_t UNO_LINE_MAX           = 160;

const bool     USB_FAKE_UNO           = true;

const unsigned long CONTROL_POLL_MS   = 3000UL;
const unsigned long AUTH_RETRY_MS     = 15000UL;
const uint16_t TLS_SMALL_BUF          = 1024;

const uint16_t GOOGLE_TLS_RX          = 4096;
const uint16_t GOOGLE_TLS_TX          = 1024;
const uint16_t TELEGRAM_TLS_RX        = 8192;
const bool     TELEGRAM_VERIFY_CERT   = true;

const char*    QUEUE_FILE     = "/queue.txt";
const char*    QUEUE_TMP_FILE = "/queue_tmp.txt";
const char*    TG_QUEUE_FILE  = "/tg_queue.txt";
const unsigned long TG_RETRY_MS = 30000UL;
const unsigned long QUEUE_RETRY_MS = 30000UL;
const unsigned long RECONNECT_SETTLE_MS = 3000UL;
const size_t   QUEUE_MAX_BYTES = 16 * 1024;

// Extra features
const unsigned long UNO_SILENT_MS      = 60000UL;  
const unsigned long UNO_BOOT_GRACE_MS  = 90000UL;   
const unsigned long TG_POLL_MS         = 30000UL;
const unsigned long TG_POLL_FAST_MS    = 10000UL;   
const long          TG_MSG_MAX_AGE_SEC = 120;
const unsigned long ESCALATE_MS        = 300000UL;   // repeat an unanswered alert after 5 min
const unsigned long ESCALATE_DEMO_MS   = 60000UL;   
const uint8_t       ESCALATE_MAX_ROUNDS = 2;
const unsigned long ALERT_COOLDOWN_MS  = 1800000UL;   
const int           SUMMARY_HOUR       = 21;   // 9 pm
const float         LOW_PILL_DEFAULT_G = 3.0f;
const float         REFILL_MARGIN_G    = 1.0f;
const uint8_t       WEIGHT_CONFIRM_N   = 3;   
const char*         TODAY_FILE         = "/today.json";
const uint32_t      LOW_HEAP_BYTES     = 5000;   
const unsigned long LOW_HEAP_MS        = 60000UL;
const char*         RESTART_NOTE_FILE  = "/restart_note.txt";

SoftwareSerial unoSerial;

BearSSL::WiFiClientSecure dbClient;  

String dbUrl;
String dbHost;
String idToken;
unsigned long tokenExpiresAtMs = 0;
unsigned long lastAuthTryMs    = 0;
bool   tlsProbed    = false;
bool   tgSmallBuf   = false;  

String basePath;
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
bool   simulateTgOutage = false;
bool   bootLogged = false;
uint32_t heapMin = 0xFFFFFFFF;
unsigned long lowHeapSinceMs = 0;
unsigned long lastMemLogMs = 0;

// Last values read from Firebase, so only changes are sent to the UNO
int    scheduleMin[NUM_SLOTS] = {-1, -1, -1};
int    demoSetting = -1;
String lastHandledCmdId;
unsigned long lastNetPushMs = 0;
bool   lastNetSent = false;

// Commands wait here. Each one must be acknowledged by the UNO before the next is sent.
struct UnoCommand {
  String line;
  String cmdId;
};
const uint8_t CMD_QUEUE_SIZE = 10;
UnoCommand cmdQueue[CMD_QUEUE_SIZE];
uint8_t cmdHead = 0, cmdCount = 0, cmdTries = 0;
bool    cmdInFlight = false;
unsigned long cmdSentAtMs = 0;

unsigned long lastUnoLineMs = 0;
bool   unoSilentAlerted = false;

struct Reading { bool valid; float tempC, humidity, weightG; int light, slot; long idleS; };
Reading lastReading = {false, 0, 0, 0, 0, 0, 0};

float   lowPillG = LOW_PILL_DEFAULT_G;
uint8_t lowCount = 0, refillCount = 0;
bool    lowAlerted = false;

struct Cooldown { const char* type; unsigned long lastMs; bool used; };
Cooldown cooldowns[] = { {"temperature_high", 0, false}, {"inactivity", 0, false} };

// Urgent alerts waiting for someone to tap "I'm on it"
struct PendingAlert { bool active; uint16_t id; unsigned long firstMs, lastMs; uint8_t rounds; String type; String text; };
const uint8_t MAX_PENDING = 4;
PendingAlert pendingAlerts[MAX_PENDING];

int64_t tgOffset = -1;
unsigned long lastTgPollMs = 0;
String  tgReplyChat;

// Today's numbers for the daily summary (saved in flash so a restart keeps them)
struct DayStats {
  char date[11];
  uint16_t taken, late, missed, undue, sos, alerts, acked;
  uint32_t ackSecs;
  float tMin, tMax;
  bool summarySent;
};
DayStats today;

int      histHour = -1;
char     histDate[11] = "";
float    hSumT = 0, hSumH = 0, hMaxT = -100, hMinT = 200;
long     hSumL = 0;
uint16_t hN = 0;
String   pendingHistPath, pendingHistBody;
unsigned long lastClockCheckMs = 0;

struct UnoLine {
  char  type[12];
  float tempC;
  float humidity;
  int   light;
  float weightG;
  int   slot;
  long  idleS;
};

// Each UNO message becomes an event with a level. Anything above "info" also goes to Telegram.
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

// ---- Helpers ----
// Frees closed TCP connections straight away, otherwise memory slowly runs out
void tcpCleanup() {
  while (tcp_tw_pcbs != nullptr) tcp_abort(tcp_tw_pcbs);
}

// True once NTP has set the clock
bool isTimeValid() {
  return time(nullptr) > 1700000000;
}

long nowUtc() {
  return isTimeValid() ? (long)time(nullptr) : 0;
}

// Used before they are defined
void queueUnoCmd(const String& line, const String& cmdId);
// Uploads an event and alerts the caregiver, or saves it for later when offline
void logEvent(JsonDocument& ev);
// Sends the Telegram alert for an event (info events are skipped)
void notifyAlert(JsonDocument& ev, bool delayed);
// Sends a message to one chat, with an "I'm on it" button if ackId is set.
// If it fails, the message is saved and retried later.
bool sendTelegramTo(const String& chatId, const String& text, uint16_t ackId);

String fmtDuration(unsigned long secs) {
  if (secs < 60) return String(secs) + " s";
  if (secs < 3600) return String(secs / 60) + " min";
  char b[16];
  snprintf(b, sizeof(b), "%lu h %02lu min", secs / 3600, (secs % 3600) / 60);
  return String(b);
}

// Local date as YYYY-MM-DD
String localDate() {
  if (!isTimeValid()) return String();
  time_t now = time(nullptr);
  struct tm* lt = localtime(&now);
  char b[11];
  snprintf(b, sizeof(b), "%04d-%02d-%02d", lt->tm_year + 1900, lt->tm_mon + 1, lt->tm_mday);
  return String(b);
}

void initEvent(JsonDocument& ev, const char* type, const char* level) {
  ev["type"]  = type;
  ev["level"] = level;
  ev["t"]     = nowUtc();
}

// Sends the local time to the UNO as TIME,h,m,s
void sendTimeToUno() {
  if (!isTimeValid()) return;
  time_t now = time(nullptr);
  struct tm* lt = localtime(&now);
  char line[20];
  snprintf(line, sizeof(line), "TIME,%d,%d,%d", lt->tm_hour, lt->tm_min, lt->tm_sec);
  queueUnoCmd(line, "");
  lastTimePushMs = millis();
}

// ---- Wi-Fi and Firebase ----
bool hasToken() {
  return idToken.length() > 0 && (long)(tokenExpiresAtMs - millis()) > 0;
}

bool isOnline() {
  return WiFi.status() == WL_CONNECTED && hasToken();
}

void connectWifi() {
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.setOutputPower(15.0);   // slightly lower power avoids USB voltage dips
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

// Checks once whether Telegram accepts small TLS buffers
void probeTlsHosts() {
  tgSmallBuf = dbClient.probeMaxFragmentLength("api.telegram.org", 443, TLS_SMALL_BUF);
  Serial.printf("[TLS] Telegram small buffers: %d\n", tgSmallBuf);
  dbClient.setInsecure();   // Firebase certificate is not checked, to save memory
  dbClient.setBufferSizes(GOOGLE_TLS_RX, GOOGLE_TLS_TX);
  tlsProbed = true;
}

// Signs in with the device account. The token lasts 1 hour and is renewed 5 minutes early.
bool firebaseSignIn() {
  lastAuthTryMs = millis();
  dbClient.stop();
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
  tokenExpiresAtMs = millis() + (unsigned long)(expiresIn - 300) * 1000UL;
  Serial.printf("[AUTH] signed in, free heap %u\n", ESP.getFreeHeap());
  return idToken.length() > 0;
}

// Sends one request to Firebase and returns the HTTP code (200 = OK)
int fbRequest(const char* method, const String& path, const String& body, String* response) {
  if (!hasToken()) return -100;
  HTTPClient http;
  http.setReuse(true);
  http.setTimeout(6000);
  String url = dbUrl + basePath + path + ".json?auth=" + idToken;
  if (!http.begin(dbClient, url)) return -101;
  if (body.length() > 0) http.addHeader("Content-Type", "application/json");

  int code = http.sendRequest(method, body);
  String reply = (code > 0) ? http.getString() : String();
  http.end();

  if (code != 200) {
    Serial.printf("[FB] %s %s failed, HTTP %d, TLS error %d, heap %u %s\n", method, path.c_str(), code,
                  dbClient.getLastSSLError(), ESP.getFreeHeap(), reply.substring(0, 120).c_str());
    if (code == 401) idToken = "";   // token expired, sign in again
    if (code < 0) { dbClient.stop(); tcpCleanup(); }   // connection broken, reopen it next time
  }
  if (response) *response = reply;
  return code;
}

// ---- Events and Telegram ----
const EventInfo* findEvent(const char* code) {
  for (const EventInfo& e : EVENT_TABLE) {
    if (strcmp(e.code, code) == 0) return &e;
  }
  return nullptr;
}

// The Telegram message for each kind of alert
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

// Telegram's root certificate, read once and reused
BearSSL::X509List* telegramCert = nullptr;

// Calls one Telegram Bot API method. The Firebase connection is closed first,
// because only one secure connection fits in memory.
int telegramCall(const char* method, const String& payload, String* response) {
  if (simulateTgOutage) {   // test switch: !tgfail on
    Serial.println("[TG] attempt failed (simulated outage)");
    return -99;
  }
  dbClient.stop();
  int code = -1, sslErr = 0;
  {
    BearSSL::WiFiClientSecure client;
    if (TELEGRAM_VERIFY_CERT && isTimeValid()) {
      if (!telegramCert) telegramCert = new BearSSL::X509List(TELEGRAM_CERTIFICATE_ROOT);
      client.setTrustAnchors(telegramCert);
    } else {
      client.setInsecure();
    }

    // 1 KB buffers if Telegram allows it, otherwise 8 KB
    if (tgSmallBuf) client.setBufferSizes(TLS_SMALL_BUF, TLS_SMALL_BUF);
    else client.setBufferSizes(TELEGRAM_TLS_RX, 1024);

    HTTPClient http;
    http.setTimeout(10000);
    String url = String("https://api.telegram.org/bot") + TELEGRAM_BOT_TOKEN + "/" + method;
    if (http.begin(client, url)) {
      http.addHeader("Content-Type", "application/json");
      code = http.POST(payload);
      if (response && code > 0) *response = http.getString();
      http.end();
    }
    sslErr = client.getLastSSLError();
    client.stop();
  }
  tcpCleanup();
  if (code != 200) Serial.printf("[TG] %s failed, HTTP %d, TLS error %d\n", method, code, sslErr);
  return code;
}

int telegramAttempt(const String& payload) {
  return telegramCall("sendMessage", payload, nullptr);
}

// Saves an alert to flash so it can be sent later
void queueTelegram(const String& payload) {
  File f = LittleFS.open(TG_QUEUE_FILE, "a");
  if (!f) return;
  if (f.size() + payload.length() < QUEUE_MAX_BYTES) f.println(payload);
  f.close();
  Serial.println("[TG] alert kept, will retry");
}

// Tries up to three times, waiting a little longer each time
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
  queueTelegram(payload);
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

// ---- Offline queue ----
// Saves an event to flash when it cannot be uploaded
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

// Uploads one event and adds the Firebase server time
bool pushEventToFirebase(const String& eventJson) {
  JsonDocument doc;
  if (deserializeJson(doc, eventJson)) return true;   // broken line, drop it
  doc["server_ts"][".sv"] = "timestamp";
  String body;
  serializeJson(doc, body);
  return fbRequest("POST", "/events", body, nullptr) == 200;
}

// Uploads saved events. Alerts among them go to Telegram marked "Delayed".
void flushQueue() {
  lastQueueRetryMs = millis();
  if (!LittleFS.exists(QUEUE_FILE)) return;
  File in = LittleFS.open(QUEUE_FILE, "r");
  if (!in) return;

  File rest;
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

// ---- Messages from the UNO ----
// Splits TYPE,temp,humidity,light,weight,slot,idle into fields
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

// Updates the live status shown on the dashboard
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

// Turns an event line from the UNO into a Firebase event
void handleEvent(const UnoLine& m) {
  const EventInfo* info = findEvent(m.type);
  if (!info) { Serial.printf("[UNO] unknown message type '%s'\n", m.type); return; }

  JsonDocument ev;
  initEvent(ev, info->type, info->level);
  ev["slot"]     = m.slot;
  ev["slotName"] = SLOT_KEY[m.slot];
  ev["weightG"]  = m.weightG;
  if (strcmp(m.type, "NOMOTION") == 0) ev["value"] = m.idleS / 60;   // minutes without movement
  if (strcmp(m.type, "HOT") == 0)      ev["value"] = m.tempC;
  logEvent(ev);
}

void saveToday();
// Starts a new day at midnight, after saving the old one
void rollDayIfNeeded();

// Counts the event for today's summary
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
    queueEvent(evJson);
  }
}

// True if the same alert was already sent in the last 30 minutes
bool inCooldown(const String& type) {
  for (Cooldown& c : cooldowns) {
    if (type != c.type) continue;
    if (c.used && millis() - c.lastMs < ALERT_COOLDOWN_MS) return true;
    c.used = true;
    c.lastMs = millis();
  }
  return false;
}

// Alerts that need someone to respond
bool needsAck(const String& type) {
  return type == "sos" || type == "dose_missed" || type == "uno_unresponsive";
}

// Remembers an urgent alert. The id is random so an old button cannot match after a restart.
uint16_t addPendingAlert(const String& type, const String& text) {
  uint8_t slot = 0;
  for (uint8_t i = 0; i < MAX_PENDING; i++) {
    if (!pendingAlerts[i].active) { slot = i; break; }
    if (pendingAlerts[i].firstMs < pendingAlerts[slot].firstMs) slot = i;
  }
  PendingAlert& p = pendingAlerts[slot];
  p.active  = true;
  p.id      = 1 + (uint16_t)(ESP.random() % 60000);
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

// Repeats urgent alerts nobody answered, also to the backup contact.
// Gives up after two repeats.
void checkEscalations() {
  unsigned long interval = (demoSetting == 1) ? ESCALATE_DEMO_MS : ESCALATE_MS;
  for (PendingAlert& p : pendingAlerts) {
    if (!p.active || millis() - p.lastMs < interval) continue;
    unsigned long waitedS = (millis() - p.firstMs) / 1000;
    if (p.rounds >= ESCALATE_MAX_ROUNDS) {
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

// Sends the UNO everything it needs after it restarts
void syncUno() {
  sendTimeToUno();
  for (int i = 0; i < NUM_SLOTS; i++) {
    if (scheduleMin[i] >= 0) {
      queueUnoCmd("DOSE," + String(i) + "," + String(scheduleMin[i] / 60) + "," + String(scheduleMin[i] % 60), "");
    }
  }
  if (demoSetting >= 0) queueUnoCmd("DEMO," + String(demoSetting), "");
  lastNetPushMs = 0;
}

// Alerts once when the box stays light, and resets after a refill
void checkLowPill(float w) {
  if (w < -1.0f) return;   // scale not ready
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

// Keeps the latest reading for /status, the hourly history and today's min/max
void recordReading(const UnoLine& m) {
  lastReading = {true, m.tempC, m.humidity, m.weightG, m.light, m.slot, m.idleS};
  hSumT += m.tempC; hSumH += m.humidity; hSumL += m.light; hN++;
  if (m.tempC > hMaxT) hMaxT = m.tempC;
  if (m.tempC < hMinT) hMinT = m.tempC;
  if (today.tMax < -50 || m.tempC > today.tMax) today.tMax = m.tempC;
  if (today.tMin > 150 || m.tempC < today.tMin) today.tMin = m.tempC;
  checkLowPill(m.weightG);
}

// Handles one line from the UNO
void handleUnoLine(const String& line) {

  // The UNO is talking again after the watchdog alert
  if (unoSilentAlerted) {
    unoSilentAlerted = false;
    clearPendingAlerts("uno_unresponsive");
    JsonDocument ev;
    initEvent(ev, "uno_recovered", "notice");
    ev["value"] = (millis() - lastUnoLineMs) / 1000;
    lastUnoLineMs = millis();
    logEvent(ev);
    syncUno();
  }
  lastUnoLineMs = millis();

  if (line.startsWith("ACK,")) {
    handleAck(line.substring(4));
    return;
  }
  if (line == "CareNest ready") {   // the UNO restarted
    Serial.println("[UNO] restarted, resending time and schedule");
    syncUno();
    return;
  }
  UnoLine m;
  if (!parseUnoLine(line, m)) {
    Serial.println("[UNO] " + line);
    return;
  }
  if (strcmp(m.type, "STATUS") == 0) {
    recordReading(m);
    if (isOnline()) updateStatus(m);
  } else {
    handleEvent(m);
  }
}

// Reads from the UNO and handles each full line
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
      unoLineBuffer = "";
    }
  }
}

// Test mode: Serial Monitor lines are handled like UNO lines.
// Also accepts !tgfail on/off, !summary, !hour and !poll.
void readUsbFakeUno() {
  if (!USB_FAKE_UNO) return;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\n') {
      usbLineBuffer.trim();
      if (usbLineBuffer == "!tgfail on" || usbLineBuffer == "!tgfail off") {
        simulateTgOutage = usbLineBuffer.endsWith("on");
        Serial.println(simulateTgOutage ? "[TEST] Telegram outage simulated" : "[TEST] Telegram outage ended");
      } else if (usbLineBuffer == "!summary") {
        sendDailySummary();
      } else if (usbLineBuffer == "!hour") {
        flushHistoryHour();
        sendPendingHistory();
      } else if (usbLineBuffer == "!poll") {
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

// ---- Commands to the UNO ----
// Writes the result of a command back to Firebase for the dashboard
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

// Called when the UNO answers, or after three tries
void finishUnoCmd(bool ok) {
  UnoCommand& c = cmdQueue[cmdHead];
  if (ok) Serial.println("[UNO] ACK " + c.line);
  else    Serial.println("[UNO] no ACK, giving up: " + c.line);
  if (c.cmdId == "tg") {   // started from Telegram, so reply there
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

// Sends the next command, or resends it if no ACK came within 1 s
void pumpUnoCmds() {
  if (cmdCount == 0) return;
  if (!cmdInFlight) {
    cmdInFlight = true;
    cmdTries = 0;
  } else if (millis() - cmdSentAtMs < CMD_ACK_TIMEOUT_MS) {
    return;
  } else if (cmdTries >= CMD_MAX_TRIES) {
    finishUnoCmd(false);
    return;
  }
  unoSerial.println(cmdQueue[cmdHead].line);
  cmdTries++;
  cmdSentAtMs = millis();
  Serial.println("[UNO] cmd sent: " + cmdQueue[cmdHead].line);
}

// Tells the UNO whether we are online, so its LCD is right
void pushNetState() {
  bool online = isOnline();
  if (lastNetPushMs != 0 && online == lastNetSent && millis() - lastNetPushMs < NET_PUSH_MS) return;
  lastNetPushMs = millis();
  lastNetSent = online;
  queueUnoCmd(online ? "NET,1" : "NET,0", "");
}

// Checks a dashboard command first: it must be new, complete and less than 2 minutes old
void handleCommand(JsonVariant cmd) {
  const char* status = cmd["status"] | "";
  if (strcmp(status, "pending") != 0) return;

  const char* name = cmd["cmd"] | "";
  const char* id   = cmd["id"]  | "";
  int  slot = cmd["slot"] | 0;
  long ts   = cmd["ts"]   | 0L;

  if (strlen(id) == 0 || strlen(id) > 8) { setCommandStatus("rejected"); return; }
  if (isTimeValid() && labs(nowUtc() - ts) > CMD_MAX_AGE_SEC) {
    Serial.println("[CMD] stale command rejected");
    setCommandStatus("expired");
    return;
  }

  if (strcmp(name, "remind") == 0) {
    if (slot < 0 || slot >= NUM_SLOTS) { setCommandStatus("rejected"); return; }
    queueUnoCmd("OPEN," + String(slot), id);
  } else if (strcmp(name, "tare") == 0) {
    queueUnoCmd("TARE", id);
  } else {
    setCommandStatus("rejected");
    return;
  }
  setCommandStatus("sent");
}

// Turns "HH:MM" into minutes of the day, or -1
int parseHHMM(const char* hhmm) {
  int h, m;
  if (sscanf(hhmm, "%d:%d", &h, &m) != 2 || h < 0 || h > 23 || m < 0 || m > 59) return -1;
  return h * 60 + m;
}

// Reads control/ every 3 seconds and passes any changes to the UNO
void pollControl() {
  lastPollMs = millis();
  String payload;
  if (fbRequest("GET", "/control", "", &payload) != 200) return;

  JsonDocument doc;
  if (deserializeJson(doc, payload)) return;

  if (doc["schedule"].is<JsonObject>()) {
    for (int i = 0; i < NUM_SLOTS; i++) {
      int mins = parseHHMM(doc["schedule"][SLOT_KEY[i]] | "");
      if (mins >= 0 && mins != scheduleMin[i]) {
        scheduleMin[i] = mins;
        queueUnoCmd("DOSE," + String(i) + "," + String(mins / 60) + "," + String(mins % 60), "");
      }
    }
  }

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

// ---- Watchdog ----
// Alerts the caregiver if the UNO has been quiet for a minute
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

// ---- Daily summary and hourly history ----
void resetToday(const String& date) {
  memset(&today, 0, sizeof(today));
  strncpy(today.date, date.c_str(), sizeof(today.date) - 1);
  today.tMin = 200;
  today.tMax = -100;
}

void saveToday() {
  JsonDocument d;
  d["date"] = today.date;
  d["taken"] = today.taken;   d["late"] = today.late;     d["missed"] = today.missed;
  d["undue"] = today.undue;   d["sos"] = today.sos;       d["alerts"] = today.alerts;
  d["acked"] = today.acked;   d["ackSecs"] = today.ackSecs;
  d["tMin"] = today.tMin;     d["tMax"] = today.tMax;     d["sent"] = today.summarySent;
  d["low"] = lowAlerted;   // kept here so it survives a restart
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

// Share of due doses that were taken, or -1 if none were due
int adherencePct() {
  int due = today.taken + today.missed;
  return due > 0 ? (today.taken * 100 + due / 2) / due : -1;
}

// Saves today's numbers to daily/<date>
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

void rollDayIfNeeded() {
  String d = localDate();
  if (d.length() == 0 || d == today.date) return;
  if (today.date[0] == 0) {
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

// Saves the averages for the hour that just ended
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

// Runs every 5 s: new day, new hour and the 9 pm summary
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

// ---- Telegram bot ----
String chatIdString(int64_t id) {
  char b[24];
  snprintf(b, sizeof(b), "%lld", (long long)id);
  return String(b);
}

// Only the caregiver (and the backup contact) can use the bot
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

// Next dose time for the /status reply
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

// Starts a reminder from Telegram. The reply is sent once the UNO answers.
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

// Someone tapped "I'm on it"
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

// Handles /status, /remind, /summary and /help
void handleTgMessage(JsonObject m) {
  int64_t chat = m["chat"]["id"] | (int64_t)0;
  String who = m["from"]["first_name"] | "Someone";
  if (!isAllowedChat(chat)) {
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
  // Remove the bot name, e.g. /status@CareNestAlertBot
  int at = text.indexOf('@');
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
    } else {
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
    sendTelegramTo(chatStr, helpText(), 0);
  }
}

// Handles button taps: "I'm on it" and the /remind slot buttons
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

// Checks Telegram for new messages with a short request, so the UNO is still served in between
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
  // Keep only the fields we use, to save memory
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
  resp = String();
  if (err) { Serial.printf("[BOT] bad reply: %s\n", err.c_str()); return; }

  for (JsonObject u : res["result"].as<JsonArray>()) {
    int64_t uid = u["update_id"] | (int64_t)0;
    if (uid + 1 > tgOffset) tgOffset = uid + 1;   // so Telegram does not send it again
    if (u["message"].is<JsonObject>()) handleTgMessage(u["message"].as<JsonObject>());
    else if (u["callback_query"].is<JsonObject>()) handleTgCallback(u["callback_query"].as<JsonObject>());
  }
}

// ---- Heartbeat and reconnect ----
// Lets the dashboard know the gateway is alive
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

// Runs when the internet comes back: sends the saved events and alerts
void onBackOnline() {
  unsigned long downMs = millis() - offlineSinceMs;
  Serial.printf("[NET] back online after %lu ms, free heap %u\n", downMs, ESP.getFreeHeap());
  delay(RECONNECT_SETTLE_MS);   // a phone hotspot needs a moment before the internet works
  dbClient.stop();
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

// ---- Memory watch ----
// Logs free memory every minute and restarts cleanly if it stays too low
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

// ---- Setup and main loop ----
void setup() {
  Serial.begin(115200);

  // Bigger receive buffer, because Firebase requests can block for a moment
  unoSerial.begin(UNO_BAUD, SWSERIAL_8N1, UNO_RX_PIN, UNO_TX_PIN, false, 256);
  delay(200);
  Serial.println("\n=== CareNest ESP8266 gateway ===");

  // Why did the board last restart?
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

  // Sign in when Wi-Fi is up, and again before the token expires
  if (WiFi.status() == WL_CONNECTED && !hasToken() &&
      (lastAuthTryMs == 0 || millis() - lastAuthTryMs > AUTH_RETRY_MS)) {
    if (!tlsProbed) probeTlsHosts();
    firebaseSignIn();
  }

  bool online = isOnline();

  if (online && !wasOnline && offlineSinceMs != 0) onBackOnline();
  // Just went offline: close the dead connection to free its memory
  if (!online && wasOnline) {
    offlineSinceMs = millis();
    dbClient.stop();
    Serial.printf("[NET] went offline, free heap %u\n", ESP.getFreeHeap());
  }
  // Log one gateway_started event with the restart reason
  if (online && !bootLogged) {
    bootLogged = true;
    JsonDocument ev;
    initEvent(ev, "gateway_started", "info");
    ev["reason"] = ESP.getResetReason();
    if (ESP.getResetInfoPtr()->reason == REASON_EXCEPTION_RST) ev["info"] = ESP.getResetInfo();
    if (LittleFS.exists(RESTART_NOTE_FILE)) {
      File f = LittleFS.open(RESTART_NOTE_FILE, "r");
      if (f) { ev["note"] = f.readString(); f.close(); }
      LittleFS.remove(RESTART_NOTE_FILE);
    }
    ev["freeHeap"] = ESP.getFreeHeap();
    logEvent(ev);
  }
  // First connection after boot
  if (online && !wasOnline && offlineSinceMs == 0) {
    offlineSinceMs = 1;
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
