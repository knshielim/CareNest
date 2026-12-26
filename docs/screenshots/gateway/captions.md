# CareNest - report screenshots (Member 3: gateway, cloud, alerts)
Taken 26 Dec 2026. Suggested figure captions:

| File | Suggested caption |
| --- | --- |
| 01_firebase_auth_users.jpg | Firebase Authentication: separate device and caregiver accounts (least privilege) |
| 02_firebase_security_rules.jpg | Realtime Database security rules: role-based read/write per device |
| 03_firebase_device_status_live.jpg | Live device status written by the ESP8266 (sensor values, heartbeat, Wi-Fi signal, free memory) |
| 04_firebase_events_log.jpg | Event log in Firebase: dose taken, SOS, missed dose, inactivity and temperature events with device and server timestamps |
| 05_firebase_control_command_schedule.jpg | Control node: unlock command (marked failed with no UNO attached), thresholds and dose schedule set from the cloud |
| 06_serial_first_signin_rest_api.png | Gateway boot: Wi-Fi, Firebase sign-in via REST API, schedule/config/time sent to the UNO |
| 07_serial_sos_telegram_sent.png | SOS event pushed to Firebase and Telegram alert sent |
| 08_serial_alert_timeout_before_fix.png | Challenge: one Telegram alert timed out (HTTP -11) on a slow hotspot, before the timeout/retry fix |
| 09_serial_all_alerts_after_fix.jpg | After the fix: all four alert types delivered on the first attempt; unlock command retried 3 times |
| 10_serial_command_retry_schedule_offline.jpg | Command retry and timeout, schedule change (09:30) forwarded to the UNO, offline detection |
| 11_serial_offline_test_before_fix.jpg | Challenge: queued events uploaded after reconnecting, but the delayed Telegram alert failed while the hotspot's internet was still starting |
| 12_serial_offline_test_after_fix.jpg | Offline test passing: SOS queued while offline, uploaded after 57 s offline, delayed Telegram alert sent on the first attempt (this run still used the earlier code without the saved-alert retry queue) |

| 13_serial_uno_protocol_commands.jpg | Gateway speaking the UNO's CSV protocol: dose times (DOSE), demo mode, time sync (TIME) and network state (NET) sent with up to 3 tries each |
| 14_serial_uno_protocol_events_alerts.jpg | UNO-format STATUS, SOS and MISSED lines converted to Firebase events, with Telegram alerts sent on the first attempt |
| 15_firebase_control_three_slots_demo.jpg | Control node with the three dose slots (morning, noon, night) and the demo-mode switch |
| 16_firebase_status_from_uno_protocol.jpg | Device status built from the UNO's status line: temperature, humidity, light, box weight, current slot and idle time |
| 17_test_telegram_outage_alert_kept_and_resent.jpg | Fault-injection test: simulated Telegram outage; the SOS alert fails 3 times, is saved, and is delivered by the 30-second retry once Telegram is back |
| 18_test_offline_sos_queued_net0_to_uno.jpg | Offline test: the gateway detects the outage, tells the UNO (NET,0) and queues the SOS in flash memory |
| 19_test_crash_on_reconnect_recovered_from_flash.jpg | Challenge: the board crashed (Exception 29, out of memory) on reconnect; after the automatic reboot the queued SOS was still in flash, was uploaded and the Telegram alert was sent |
| 20_test_offline_after_fix_memory_freed_events_queued.jpg | After the fix: the dead connection is closed on going offline (free memory rises from about 13 KB to 24.6 KB); SOS and missed-dose events queued |
| 21_test_reconnect_after_fix_no_crash_alerts_delivered.jpg | After the fix: back online after 115 s with 25 KB free, no crash; both queued events uploaded and both delayed Telegram alerts sent on the first attempt |
| 22_telegram_botfather_start.jpg | Creating the alert bot: BotFather, Telegram's official bot for making bots |
| 23_telegram_botfather_newbot.jpg | /newbot command to create the CareNest alert bot |
| 24_telegram_botfather_name.jpg | Bot display name set to "CareNest Alerts" |
| 25_telegram_botfather_bot_created.jpg | Bot created as @CareNestAlertBot (the access token is not shown and must stay private) |
| 26_telegram_alerts_live_and_delayed.jpg | Caregiver's Telegram chat: live SOS and missed-dose alerts, the SOS delivered after the simulated outage (22:40), and an SOS marked "Delayed" after the device was offline (22:44) |
| 27_telegram_alerts_full_test_session.jpg | Full test session on the caregiver's phone, including the SOS and missed night dose queued offline and delivered after reconnecting (22:51) |
| 28_telegram_phone_notification.jpg | Alerts arriving as phone notifications, so the caregiver does not need the app open |
| 29_security_rules_block_unauthenticated_read.jpg | Security test: reading the device data without signing in is refused (HTTP 401, "Permission denied") |
