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
| `docs/screenshots/gateway/` | Test screenshots for the report, with captions in `captions.md` |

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
| `control/config` | Dashboard | `demoMode` |
