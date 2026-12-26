# CareNest

Smart medication and wellbeing monitor for elderly people who live alone, built for SWE403 Technology and Application of IoT (XMUM).

A pillbox on a load-cell scale reminds the user to take each dose (morning, noon, night), checks the dose was taken, watches room activity and temperature, and has an SOS button. A Maker UNO runs the sensors and reminders; a Wemos D1 (ESP8266) connects it to Firebase and sends Telegram alerts to the caregiver.

```
Sensors -> Maker UNO <-UART 9600-> Wemos D1 (ESP8266) <-HTTPS-> Firebase Realtime Database <-> Caregiver dashboard
                                         |
                                         +--HTTPS--> Telegram Bot API (alerts)
```

## Repository layout

| Folder | Contents |
| --- | --- |
| `gateway/carenest_esp8266/` | ESP8266 gateway firmware (Wi-Fi, Firebase, Telegram, offline queue) |
| `firebase/` | Realtime Database security rules |

## Gateway (ESP8266) setup

1. Arduino IDE: add `http://arduino.esp8266.com/stable/package_esp8266com_index.json` to the board manager URLs and install **esp8266**. Board: **LOLIN(WEMOS) D1 R2 & mini**.
2. Libraries: **ArduinoJson** (v7) and **UniversalTelegramBot** (only its Telegram certificate is used).
3. Copy `secrets.example.h` to `secrets.h` in the same folder and fill in your Wi-Fi, Firebase and Telegram details. `secrets.h` is ignored by git.
4. Wiring to the UNO: UNO D13 (TX) -> 1k/2k voltage divider -> D1 D5; D1 D6 -> UNO D12 (RX); GND -> GND.
5. Upload and open the Serial Monitor at 115200 baud. Lines such as `SOS,28.6,61,310,150.1,0,0` typed there are handled as if the UNO sent them.

### UNO <-> gateway messages

- UNO -> gateway: `TYPE,tempC,humidity,light,weight_g,slot,idle_s` with TYPE = `STATUS REMIND ESCALATE TAKEN MISSED LATE UNDUE SOS HOT NOMOTION`, plus `ACK,<command>`.
- Gateway -> UNO: `TIME,h,m,s` `DOSE,slot,h,m` `OPEN,slot` `NET,0/1` `DEMO,0/1` `TARE`, each resent up to 3 times until acknowledged.

### Firebase layout (`/devices/carenest01`)

| Path | Written by | Contents |
| --- | --- | --- |
| `members/{uid}` | Console | `"device"` or `"caregiver"` |
| `status/` | Gateway | temperature, humidity, light, box weight, slot, idle time, heartbeat |
| `events/{id}` | Gateway | type, level, slot, value, timestamps |
| `control/command` | Dashboard | `remind` / `tare`, slot, id, ts, status |
| `control/schedule` | Dashboard | `morning`, `noon`, `night` as `"HH:MM"` |
| `control/config` | Dashboard | `demoMode`, `lowPillG` (low-stock level in grams, default 3) |
| `history/{date}/{hour}` | Gateway | hourly averages: temperature (avg/min/max), humidity, light, weight, samples |
| `daily/{date}` | Gateway | doses taken/late/missed, off-schedule, SOS, alerts, acknowledged, adherence %, temperature range |

### Telegram bot

Alerts go to the caregiver chat (`TELEGRAM_CHAT_ID`, plus an optional backup contact `TELEGRAM_CHAT_ID_2`). The bot only answers those chats:

| Command | What it does |
| --- | --- |
| `/status` | Live readings, pill weight, next dose, today's doses, Wi-Fi |
| `/remind [morning\|noon\|night]` | Starts a reminder on the pillbox now (buttons if no slot is given) |
| `/summary` | Today's summary (also sent automatically at 21:00) |
| `/help` | List of commands |

SOS, missed-dose and "pillbox not responding" alerts carry an **I'm on it** button. If nobody taps it, the alert is repeated (after 5 min, or 1 min in demo mode) up to two times, also to the backup contact.

### Other gateway features

- Watchdog: alert if the UNO sends nothing for 60 s, and a "responding again" message (plus a resync) when it is back.
- Low pill stock alert from the load cell, re-armed after a refill.
- Cooldown: at most one high-temperature or no-movement alert per 30 minutes.
- Offline queue in flash for events and alerts; delayed alerts are marked as such.
- Memory watch: closed TCP connections are released at once; if free memory stays under 5 KB for a minute the gateway saves its state and restarts. Each start is logged as a `gateway_started` event with the reset reason.

Serial Monitor test commands: `!summary`, `!hour`, `!poll`, `!tgfail on|off`.
