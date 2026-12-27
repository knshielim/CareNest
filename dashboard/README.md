# CareNest dashboard

Caregiver dashboard for the CareNest pillbox. Plain HTML, CSS and JavaScript, no build step.

## Connect it to Firebase

Copy `js/config.example.js` to `js/config.js` and fill in the Firebase settings and device ID.
`js/config.js` is not in this repository. The site needs the file even for `?sample`, where the
placeholder values are fine.

Log in with the caregiver account, never the device account. Other accounts see "No access"
until Member 3 adds their UID to `members`.

## Run it on your computer

In this folder:

    python -m http.server 8081

Open http://localhost:8081. Add `?sample` to the address to see made-up data without Firebase;
the menu at the top switches between states such as SOS, Missed and Offline.

## Put it on Vercel

In this folder, with `js/config.js` filled in, run `npx vercel --prod` and log in with your own Vercel account.
Run it again after each change.

## Files

| File | Purpose |
|---|---|
| `js/config.js` | Firebase settings and the device ID. Not in git; copy it from `js/config.example.js` |
| `js/live.js` | The only file that reads and writes Firebase |
| `js/model.js` | Rules: dose results, alerts, the main status |
| `js/app.js` | The pages |
| `js/sample.js` | Made-up data for `?sample` |
| `js/firebase-sdk.js` | Firebase 13.5.1, bundled so the site does not need Google's file server |

## Things to know

- Days are counted in UTC+8, whatever the time zone of the phone or laptop.
- The full SOS screen shows for 60 minutes, or until someone taps "I'm on it" in Telegram.
  Unanswered, it stays as a warning for 12 hours.
- The pillbox counts as offline 3 minutes after its last update.
- Pill names and quantities are saved in `control/config/pills`. The gateway ignores them, but it
  downloads all of `control/` every 3 seconds, so there is a limit of 5 pills per dose.
