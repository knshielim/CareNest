// CareNest ESP8266 secrets
// 1. Copy this file to "secrets.h" in the same sketch folder.
// 2. Fill in the values.
// 3. Add "secrets.h" to .gitignore so it is never pushed to GitHub.
#pragma once

#define WIFI_SSID             "your-wifi-or-hotspot"
#define WIFI_PASSWORD         "your-wifi-password"

// Firebase console > Project settings > General > Web API key
#define FIREBASE_API_KEY      "AIza..."
// Firebase console > Realtime Database (Singapore region URL looks like this)
#define FIREBASE_DATABASE_URL "https://carenest-xxxxx-default-rtdb.asia-southeast1.firebasedatabase.app"

// Device account created in Firebase Authentication (Email/Password)
#define DEVICE_EMAIL          "device01@carenest.app"
#define DEVICE_PASSWORD       "a-long-random-password"

// From @BotFather, and the caregiver's chat id (see guide)
#define TELEGRAM_BOT_TOKEN    "123456789:AA..."
#define TELEGRAM_CHAT_ID      "123456789"

// Optional: a second family member's chat id. Urgent alerts nobody acknowledges are repeated
// to this chat too, and this person can also use the bot. Leave it out if there is none.
// #define TELEGRAM_CHAT_ID_2    "987654321"
