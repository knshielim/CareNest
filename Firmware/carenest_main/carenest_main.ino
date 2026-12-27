// CareNest smart pillbox - Arduino Uno (Maker UNO)
//
// UNO -> D1 (9600 baud): TYPE,tempC,humidity,light,weight_g,slot,idle_s
//   TYPE: STATUS REMIND ESCALATE TAKEN MISSED LATE UNDUE SOS HOT NOMOTION
//   slot: 0 morning, 1 noon, 2 night
//   "CareNest ready" after every restart
//
// D1 -> UNO (or Serial Monitor), answered with ACK,<command>:
//   TIME,h,m,s   DOSE,slot,h,m   OPEN,slot   NET,0/1   DEMO,0/1   TARE
//   Resend if no matching ACK in 1 s.
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <DHT.h>
#include <HX711.h>
#include <Adafruit_NeoPixel.h>
#include <SoftwareSerial.h>
#include <EEPROM.h>

// ---------- PINS ----------
#define HX_DT   A0
#define HX_SCK  A1
#define LDR_PIN A3
#define SOS_BTN 2
#define DHT_PIN 4
#define VIB_PIN 5
#define LED_PIN 6
#define PIR_PIN 7
#define BUZZER  8
#define ESP_RX  12
#define ESP_TX  13

// ---------- SETTINGS (change these) ----------
bool demoMode = true;

const float CAL_FACTOR   = 1049.5;  // redo if you move the load cell
const byte  LCD_ADDR     = 0x27;
const int   DARK_LEVEL   = 200;     // LDR below this = dark
const int   LIGHT_LEVEL  = 260;     // LDR above this = light (gap stops flicker)
const float PILL_DROP_G  = 2.0;     // drop that counts as taken; demo with 3 g or more
const float BOX_LIFTED_G = 30.0;    // bigger drop = box lifted, not a pill
const float HOT_C        = 33.0;    // hot room alert (C)
const byte  LED_COUNT    = 8;
const byte  LED_BRIGHT   = 60;      // 0-255, keep low on USB power
const byte  NIGHT_FROM_H = 22;
const byte  NIGHT_TO_H   = 7;

const unsigned long MINUTE = 60000UL;
const unsigned long HOUR   = 3600000UL;
//                                   demo          real
const unsigned long STAGE_MS[2]   = {20000UL,      10 * MINUTE};
const unsigned long DAY_IDLE[2]   = {3 * MINUTE,   4 * HOUR};
const unsigned long NIGHT_IDLE[2] = {10 * MINUTE,  10 * HOUR};
const unsigned long DEMO_EVERY_MS = 2 * MINUTE;
const unsigned long STATUS_EVERY_MS = 10000UL;
const unsigned long HOLD_MS       = 3000UL;
const unsigned long LINK_LOST_MS  = 150000UL;
const byte PLACE_BOX_S = 10;

const char *const SLOT_NAME[3] = {"MORNING", "NOON", "NIGHT"};
const byte SLOT_LED[3][2] = {{0, 1}, {3, 4}, {6, 7}};
int doseMin[3] = {8 * 60, 13 * 60, 20 * 60};

LiquidCrystal_I2C lcd(LCD_ADDR, 20, 4);
DHT dht(DHT_PIN, DHT11);
HX711 scale;
Adafruit_NeoPixel leds(LED_COUNT, LED_PIN, NEO_GRB + NEO_KHZ800);
SoftwareSerial esp(ESP_RX, ESP_TX);

// ---------- STATE ----------
float tempC = 0, hum = 0;
int light = 0;
bool isDark = false, asleep = false;

float weight = 0;
float restWeight = 0;
float steadyRef = 0;
unsigned long steadySince = 0, changedSince = 0, lastScale = 0;
bool boxLifted = false;

unsigned long lastDht = 0, lastLcd = 0, lastStatus = 0, lastMotion = 0, lastPress = 0;
bool noMotionSent = false, hotSent = false, lastBtn = HIGH;

bool clockSet = false;
unsigned long clockBaseMs = 0, clockBaseSec = 0;
int lastMinute = -1;
bool wasFired[3] = {false, false, false};
unsigned long firedAt[3] = {0, 0, 0};

bool reminding = false;
byte slot = 0;
byte pending = 0;
byte stage = 1;
unsigned long nextDemo = 0, remindStart = 0, dropSince = 0;
bool dropping = false;
float baseline = 0;

bool showResult = false, lastTaken = false, missedOpen = false;
unsigned long resultAt = 0;
bool sosActive = false;
unsigned long sosAt = 0;

bool linkSeen = false, netUp = false;
unsigned long lastLink = 0;

int buzzFreq = 0;
int ledState = -1;
byte lcdRow = 0;

char espLine[24], usbLine[24];
byte espLen = 0, usbLen = 0;
unsigned long espRxAt = 0, usbRxAt = 0;

// ---------- SENDING ----------
void printLine(Stream &s, const __FlashStringHelper *type) {
  s.print(type);     s.print(',');
  s.print(tempC, 1); s.print(',');
  s.print(hum, 0);   s.print(',');
  s.print(light);    s.print(',');
  s.print(weight, 1); s.print(',');
  s.print(slot);     s.print(',');
  s.println((millis() - lastMotion) / 1000);
}

void sendMsg(const __FlashStringHelper *type) {
  printLine(esp, type);
  printLine(Serial, type);
}

// ---------- OUTPUTS ----------
bool rxBusy() {
  return esp.available() || (espLen > 0 && millis() - espRxAt < 30);
}

void setBuzz(int freq) {
  if (freq == buzzFreq) return;
  buzzFreq = freq;
  if (freq > 0) tone(BUZZER, freq);
  else noTone(BUZZER);
}

// 0 off, 1 slot amber, 2 slot green, 3 slot red, 4 all red
void drawLeds(byte pic) {
  int state = pic * 10 + slot;
  if (pic == 0) state = 0;
  if (state == ledState || rxBusy()) return;
  ledState = state;
  leds.clear();
  if (pic == 4) {
    for (byte i = 0; i < LED_COUNT; i++) leds.setPixelColor(i, leds.Color(255, 0, 0));
  } else if (pic > 0) {
    uint32_t c = leds.Color(255, 140, 0);
    if (pic == 2) c = leds.Color(0, 255, 0);
    if (pic == 3) c = leds.Color(255, 0, 0);
    leds.setPixelColor(SLOT_LED[slot][0], c);
    leds.setPixelColor(SLOT_LED[slot][1], c);
  }
  leds.show();
}

// ---------- CLOCK ----------
unsigned long secOfDay(unsigned long now) {
  return (clockBaseSec + (now - clockBaseMs) / 1000) % 86400UL;
}

int minuteOfDay(unsigned long now) {
  return secOfDay(now) / 60;
}

byte nextSlot(int nowMin) {
  byte best = 0;
  int bestWait = 2000;
  for (byte i = 0; i < 3; i++) {
    int wait = (doseMin[i] - nowMin - 1 + 1440) % 1440;
    if (wait < bestWait) { bestWait = wait; best = i; }
  }
  return best;
}

void checkSchedule(unsigned long now) {
  if (demoMode) {
    if (!reminding && !showResult && (long)(now - nextDemo) >= 0) pending |= 1 << slot;
    return;
  }
  if (!clockSet) return;
  int m = minuteOfDay(now);
  if (m == lastMinute) return;
  int step = (m - lastMinute + 1440) % 1440;
  if (lastMinute < 0 || step > 5) step = 1;
  lastMinute = m;
  for (byte i = 0; i < 3; i++) {
    int ago = (m - doseMin[i] + 1440) % 1440;
    if (ago < step && !(wasFired[i] && now - firedAt[i] < 30 * MINUTE)) {
      wasFired[i] = true;
      firedAt[i] = now;
      pending |= 1 << i;
    }
  }
}

// ---------- COMMANDS ----------
void saveDoses() {
  EEPROM.update(0, 0xC4);
  EEPROM.put(1, doseMin);
}

void loadDoses() {
  if (EEPROM.read(0) != 0xC4) return;
  int d[3];
  EEPROM.get(1, d);
  for (byte i = 0; i < 3; i++) if (d[i] < 0 || d[i] >= 1440) return;
  for (byte i = 0; i < 3; i++) doseMin[i] = d[i];
}

bool runCommand(const char *line) {
  int a, b, c;
  char extra;
  unsigned long now = millis();

  if (sscanf(line, "TIME,%d,%d,%d%c", &a, &b, &c, &extra) == 3) {
    if (a < 0 || a > 23 || b < 0 || b > 59 || c < 0 || c > 59) return false;
    clockBaseSec = a * 3600UL + b * 60UL + c;
    clockBaseMs = now;
    clockSet = true;
    return true;
  }
  if (sscanf(line, "DOSE,%d,%d,%d%c", &a, &b, &c, &extra) == 3) {
    if (a < 0 || a > 2 || b < 0 || b > 23 || c < 0 || c > 59) return false;
    int newMin = b * 60 + c;
    if (doseMin[a] != newMin) {
      doseMin[a] = newMin;
      wasFired[a] = false;
      saveDoses();
    }
    return true;
  }
  if (sscanf(line, "OPEN,%d%c", &a, &extra) == 1) {
    if (a < 0 || a > 2) return false;
    if (!(reminding && slot == a)) pending |= 1 << a;
    return true;
  }
  if (sscanf(line, "NET,%d%c", &a, &extra) == 1) {
    if (a < 0 || a > 1) return false;
    netUp = a;
    return true;
  }
  if (sscanf(line, "DEMO,%d%c", &a, &extra) == 1) {
    if (a < 0 || a > 1) return false;
    if (demoMode != (bool)a) {
      demoMode = a;
      nextDemo = now + DEMO_EVERY_MS;
      lastMinute = -1;
      lastMotion = now;
    }
    return true;
  }
  if (strcmp(line, "TARE") == 0) {
    if (reminding || !scale.wait_ready_timeout(500)) return false;
    scale.tare(10);
    weight = restWeight = steadyRef = 0;
    steadySince = millis();
    boxLifted = false;
    return true;
  }
  return false;
}

void readCommands(Stream &s, char *buf, byte &len, unsigned long &rxAt, bool fromEsp) {
  if (len > 0 && !s.available() && millis() - rxAt > 500) len = 0;
  while (s.available()) {
    char ch = s.read();
    rxAt = millis();
    if (ch == '\r') continue;
    if (ch != '\n') {
      if (len < 23) buf[len++] = ch;
      else len = 24;
      continue;
    }
    bool ok = false;
    if (len > 0 && len < 24) {
      buf[len] = 0;
      ok = runCommand(buf);
      if (ok) {
        if (fromEsp) { linkSeen = true; lastLink = millis(); }
        s.print(F("ACK,"));
        s.println(buf);
      }
    }
    if (len > 0 && !ok) Serial.println(F("Bad command"));
    len = 0;
  }
}

// ---------- WEIGHT ----------
void readWeight(unsigned long now) {
  if (rxBusy() || !scale.is_ready()) return;
  lastScale = now;
  weight = weight * 0.8 + scale.get_units(1) * 0.2;
  boxLifted = restWeight - weight >= BOX_LIFTED_G;

  if (fabs(weight - steadyRef) > 1.0) { steadyRef = weight; steadySince = now; }
  bool steady = now - steadySince >= HOLD_MS;
  if (reminding || boxLifted || !steady) return;

  if (fabs(restWeight - weight) < 1.0) {
    restWeight += (weight - restWeight) * 0.02;
    changedSince = now;
    return;
  }
  if (now - changedSince < HOLD_MS) return;

  bool justTaken = lastTaken && now - resultAt < 10000;
  if (restWeight - weight >= PILL_DROP_G && !justTaken) {
    if (missedOpen) sendMsg(F("LATE"));
    else sendMsg(F("UNDUE"));
    missedOpen = false;
    lastMotion = now;
  }
  restWeight = weight;
}

// ---------- REMINDER ----------
void startReminder(unsigned long now) {
  for (byte i = 0; i < 3; i++) {
    if (pending & (1 << i)) { slot = i; break; }
  }
  pending &= ~(1 << slot);
  reminding = true;
  stage = 1;
  remindStart = now;
  baseline = restWeight;
  dropping = false;
  missedOpen = false;
  sendMsg(F("REMIND"));
}

void endReminder(unsigned long now, bool taken) {
  reminding = false;
  showResult = true;
  resultAt = now;
  lastTaken = taken;
  missedOpen = !taken;
  nextDemo = now + DEMO_EVERY_MS;
  if (taken) {
    restWeight = weight;
    lastMotion = now;
    sendMsg(F("TAKEN"));
  } else {
    sendMsg(F("MISSED"));
  }
}

void runReminder(unsigned long now) {
  if (showResult && now - resultAt >= 4000) {
    showResult = false;
    if (demoMode) slot = (slot + 1) % 3;
  }
  if (!reminding) {
    if (pending && !showResult) startReminder(now);
    else if (!showResult && !demoMode && clockSet) slot = nextSlot(minuteOfDay(now));
    return;
  }

  float drop = baseline - weight;
  if (drop >= PILL_DROP_G && drop < BOX_LIFTED_G) {
    if (!dropping) { dropping = true; dropSince = now; }
    if (now - dropSince >= HOLD_MS) { endReminder(now, true); return; }
  } else {
    dropping = false;
  }

  unsigned long stageMs = STAGE_MS[demoMode ? 0 : 1];
  unsigned long elapsed = now - remindStart;
  byte newStage = 1 + min(elapsed / stageMs, 2UL);
  if (newStage > stage) {
    stage = newStage;
    if (stage == 3) sendMsg(F("ESCALATE"));
  }
  bool busy = (boxLifted || dropping) && elapsed < 3 * stageMs + 30000UL;
  if (elapsed >= 3 * stageMs && !busy) endReminder(now, false);
}

// ---------- INACTIVITY (PIR + LDR + time of day) ----------
void checkMotion(unsigned long now) {
  light = analogRead(LDR_PIN);
  if (light < DARK_LEVEL) isDark = true;
  if (light > LIGHT_LEVEL) isDark = false;

  bool nightHours = true;
  if (clockSet) {
    byte h = secOfDay(now) / 3600;
    nightHours = h >= NIGHT_FROM_H || h < NIGHT_TO_H;
  }
  bool nowAsleep = isDark && nightHours;
  if (asleep && !nowAsleep) lastMotion = now;
  asleep = nowAsleep;

  if (digitalRead(PIR_PIN) == HIGH) lastMotion = now;

  unsigned long limit = asleep ? NIGHT_IDLE[demoMode ? 0 : 1] : DAY_IDLE[demoMode ? 0 : 1];
  if (now - lastMotion < limit) {
    noMotionSent = false;
  } else if (!noMotionSent) {
    noMotionSent = true;
    sendMsg(F("NOMOTION"));
  }
}

// ---------- LCD (one row at a time so the loop stays quick) ----------
void pad(byte used) {
  while (used++ < 20) lcd.print(' ');
}

byte print2(int v) {
  byte n = 0;
  if (v < 10) n += lcd.print('0');
  n += lcd.print(v);
  return n;
}

void drawRow(unsigned long now) {
  byte n = 0;
  lcd.setCursor(0, lcdRow);

  if (lcdRow == 0) {
    if (clockSet) {
      int m = minuteOfDay(now);
      n += print2(m / 60);
      n += lcd.print(':');
      n += print2(m % 60);
    } else {
      n += lcd.print(F("--:--"));
    }
    n += lcd.print(F("  "));
    n += lcd.print(tempC, 1);
    n += lcd.print(F("C  "));
    n += lcd.print(hum, 0);
    n += lcd.print('%');

  } else if (lcdRow == 1) {
    n += lcd.print(asleep ? F("Asleep ") : F("Awake  "));
    bool online = linkSeen && netUp && now - lastLink < LINK_LOST_MS;
    n += lcd.print(online ? F("ONLINE ") : F("OFFLINE"));
    if (demoMode) n += lcd.print(F("  DEMO"));

  } else if (lcdRow == 2) {
    if (sosActive) {
      n += lcd.print(F("** SOS **"));
    } else if (reminding) {
      n += lcd.print(F("TAKE "));
      n += lcd.print(SLOT_NAME[slot]);
      n += lcd.print(F(" PILL"));
    } else if (showResult) {
      n += lcd.print(SLOT_NAME[slot]);
      n += lcd.print(lastTaken ? F(" TAKEN") : F(" MISSED"));
    } else if (!demoMode && !clockSet) {
      n += lcd.print(F("Waiting for time"));
    } else {
      n += lcd.print(F("Next "));
      n += lcd.print(SLOT_NAME[slot]);
      n += lcd.print(' ');
      if (demoMode) {
        long left = (long)(nextDemo - now) / 1000;
        n += lcd.print(left > 0 ? left : 0L);
        n += lcd.print('s');
      } else {
        n += print2(doseMin[slot] / 60);
        n += lcd.print(':');
        n += print2(doseMin[slot] % 60);
      }
    }

  } else {
    if (now - lastScale > 3000) {
      n += lcd.print(F("SCALE ERROR"));
    } else if (boxLifted) {
      n += lcd.print(F("Put the box back"));
    } else {
      n += lcd.print(F("Box: "));
      n += lcd.print(weight, 1);
      n += lcd.print(F(" g"));
    }
  }
  pad(n);
  lcdRow = (lcdRow + 1) % 4;
}

// ---------- SETUP ----------
void setup() {
  Serial.begin(9600);
  esp.begin(9600);

  pinMode(SOS_BTN, INPUT_PULLUP);
  pinMode(BUZZER, OUTPUT);
  pinMode(VIB_PIN, OUTPUT);
  pinMode(PIR_PIN, INPUT);

  loadDoses();
  leds.begin();
  leds.setBrightness(LED_BRIGHT);
  leds.clear();
  leds.show();

  dht.begin();
  lcd.init();
  lcd.backlight();
  lcd.setCursor(0, 0); lcd.print(F("CareNest starting"));
  lcd.setCursor(0, 1); lcd.print(F("Put the EMPTY box"));
  lcd.setCursor(0, 2); lcd.print(F("on the plate now."));

  scale.begin(HX_DT, HX_SCK);
  scale.set_scale(CAL_FACTOR);

  for (byte s = PLACE_BOX_S; s > 0; s--) {
    lcd.setCursor(0, 3);
    lcd.print(F("Zeroing in "));
    lcd.print(s);
    lcd.print(F(" s  "));
    delay(1000);
  }
  if (scale.wait_ready_timeout(2000)) scale.tare(20);
  else Serial.println(F("HX711 not found"));

  unsigned long now = millis();
  lastMotion = steadySince = changedSince = lastScale = resultAt = now;
  nextDemo = now + DEMO_EVERY_MS;
  lcd.clear();
  tone(BUZZER, 1000, 200);
  Serial.println(F("CareNest ready"));
  esp.println(F("CareNest ready"));
}

// ---------- LOOP ----------
void loop() {
  readCommands(esp, espLine, espLen, espRxAt, true);
  readCommands(Serial, usbLine, usbLen, usbRxAt, false);

  unsigned long now = millis();

  bool btn = digitalRead(SOS_BTN);
  if (btn == LOW && lastBtn == HIGH && now - lastPress > 500) {
    lastPress = now;
    sosActive = true;
    sosAt = now;
    lastMotion = now;
    sendMsg(F("SOS"));
  }
  lastBtn = btn;
  if (sosActive && now - sosAt >= 5000) sosActive = false;

  readWeight(now);
  checkMotion(now);

  if (now - lastDht >= 2000 && !rxBusy()) {
    lastDht = now;
    float h = dht.readHumidity();
    float t = dht.readTemperature();
    if (!isnan(h) && !isnan(t)) { hum = h; tempC = t; }
    if (tempC >= HOT_C && !hotSent) { hotSent = true; sendMsg(F("HOT")); }
    if (tempC < HOT_C - 1) hotSent = false;
  }

  checkSchedule(now);
  runReminder(now);

  unsigned int phase = now % 1000;
  int freq = 0;
  bool vib = false;
  byte pic = 0;
  if (sosActive) {
    if (phase < 500) { freq = 2000; pic = 4; }
  } else if (reminding) {
    if (phase < 500) pic = 1;
    if (stage == 1) {
      if (now % 2000 < 100) freq = 1000;
    } else if (stage == 2) {
      if (phase < 300) { freq = 1500; vib = true; }
    } else {
      if (phase < 700) { freq = 2500; vib = true; }
    }
  } else if (showResult) {
    pic = lastTaken ? 2 : 3;
  }
  setBuzz(freq);
  digitalWrite(VIB_PIN, vib ? HIGH : LOW);
  drawLeds(pic);

  if (now - lastStatus >= STATUS_EVERY_MS) {
    lastStatus = now;
    sendMsg(F("STATUS"));
  }

  if (now - lastLcd >= 125) {
    lastLcd = now;
    drawRow(now);
  }
}
