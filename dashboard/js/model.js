// Turns the raw database values into what the pages show. No page or Firebase code here.

export const SLOTS = ["morning", "noon", "night"]; // database keys, in slot order 0, 1, 2
export const NAMES = ["Morning", "Afternoon", "Evening"];

const MIN = 60_000, HOUR = 60 * MIN, DAY = 24 * HOUR;
const ZONE = 8 * HOUR; // the pillbox runs on UTC+8, so days are counted there on every device

export const OFFLINE_AFTER = 3 * MIN;
const HOT_C = 33;           // same limit as the pillbox
const DARK_BELOW = 200;
const SCALE_NOISE_G = 1;    // the empty scale drifts a little around zero, so show that as 0.0 g
const SOS_URGENT = HOUR;    // full red screen, unless someone taps "I'm on it" in Telegram
const KEEP_WARNING = 12 * HOUR;
export const MAX_EVENTS = 3000;    // most events loaded at once
const DEMO_GAP = 2 * MIN;   // demo mode: the next reminder starts this long after a result
const REMINDER_LASTS = 45 * MIN; // the pillbox decides taken or missed within about 31 minutes

/* ---------- Days and times ---------- */

export const dayOf = (ms) => Math.floor((ms + ZONE) / DAY); // whole days, counted in UTC+8
export const dayStart = (day) => day * DAY - ZONE;
export const dayDate = (day) => new Date(day * DAY + 12 * HOUR); // read with UTC getters only
export const dayFrom = (year, month, date) => Math.floor(Date.UTC(year, month, date) / DAY);
export const formatDay = (day, options) => dayDate(day).toLocaleDateString("en-US", { ...options, timeZone: "UTC" });
export const isoDay = (day) => dayDate(day).toISOString().slice(0, 10);

const minutesOf = (hhmm) => { const [h, m] = hhmm.split(":").map(Number); return h * 60 + m; };
const clockOf = (minutes) => {
  const h = Math.floor(minutes / 60);
  return `${h % 12 || 12}:${String(minutes % 60).padStart(2, "0")} ${h < 12 ? "AM" : "PM"}`;
};
export const planClock = (hhmm) => (hhmm ? clockOf(minutesOf(hhmm)) : "Not set");
export const timeOf = (ms) => clockOf(Math.floor((ms - dayStart(dayOf(ms))) / MIN));

export function duration(ms) {
  const s = Math.max(0, Math.round(ms / 1000));
  if (s < 60) return `${s} sec`;
  const m = Math.floor(s / 60);
  if (m < 60) return `${m} min`;
  const h = Math.floor(m / 60);
  if (h < 48) return `${h} h${m % 60 ? ` ${m % 60} min` : ""}`;
  return `${Math.floor(h / 24)} days`;
}
export const ago = (ms) => (ms < MIN ? "just now" : `${duration(ms)} ago`);

/* ---------- Reading the database ---------- */

const lookup = (table, key) => (Object.hasOwn(table, key) ? table[key] : undefined);
const number = (v) => (typeof v === "number" && Number.isFinite(v) ? v : null);

// Events saved while the gateway was offline are uploaded later, so t (when it happened) comes
// before server_ts (when it arrived). t is 0 if the pillbox clock was not set.
export function readEvents(raw) {
  const events = Object.entries(raw || {})
    .filter(([, e]) => e && typeof e === "object")
    .map(([id, e]) => {
      const arrived = number(e.server_ts) || 0;
      return {
        id, type: String(e.type || ""), slot: [0, 1, 2].includes(e.slot) ? e.slot : null, value: number(e.value),
        by: e.by ? String(e.by) : "", alertType: String(e.alertType || ""),
        time: number(e.t) > 0 ? e.t * 1000 : arrived, arrived: arrived || number(e.t) * 1000,
      };
    })
    .filter((e) => e.type && e.time)
    .sort((a, b) => b.time - a.time || (a.id < b.id ? 1 : -1)); // newest first
  linkDoses(events);
  return events;
}

// Gives each dose event the day it counts for and the time of the reminder it belongs to.
function linkDoses(events) {
  let last = null; // the newest reminder: { slot, day, start, state }
  for (let i = events.length - 1; i >= 0; i--) { // oldest first
    const e = events[i], state = lookup(OUTCOME, e.type);
    if (!state || e.slot === null) continue;
    const day = dayOf(e.time), early = e.slot === 2 && e.time - dayStart(day) < 4 * HOUR;
    if (e.type === "reminder") {
      // "Remind now" after midnight, for an evening dose that is still open
      const again = early && last?.slot === 2 && last.day === day - 1 && last.state !== "taken";
      last = { slot: e.slot, day: again ? last.day : day, start: e.time };
    } else if (state === "late" && last?.state === "missed") {
      e.slot = last.slot; // the pillbox has moved on by now and reports the next dose
    } else if (last?.slot !== e.slot || last.state || e.time - last.start > 2 * REMINDER_LASTS) {
      last = { slot: e.slot, day: early ? day - 1 : day, start: null }; // its reminder is not in the list
    }
    last.state = state === "waiting" ? undefined : state === "late" ? "taken" : state;
    e.day = last.day;
    e.reminded = last.start;
  }
}

export function readStatus(raw) {
  return raw && typeof raw === "object" ? { ...raw, lastSeen: number(raw.lastSeen) } : null;
}

export function readControl(raw) {
  const schedule = raw?.schedule || {}, config = raw?.config || {};
  return {
    plan: SLOTS.map((key) => ({
      time: typeof schedule[key] === "string" && /^([01]\d|2[0-3]):[0-5]\d$/.test(schedule[key]) ? schedule[key] : "",
      pills: Object.values(config.pills?.[key] || {}).filter((p) => p?.name)
        .map((p) => ({ name: String(p.name), qty: Number(p.qty) || 1 })),
    })),
    demo: typeof config.demoMode === "boolean" ? config.demoMode : true, // the pillbox starts in demo mode until told otherwise
    command: raw?.command || null,
  };
}

/* ---------- Doses ---------- */

const OUTCOME = {
  reminder: "waiting", reminder_escalated: "waiting",
  dose_taken: "taken", dose_taken_late: "late", dose_missed: "missed",
};
export const isTaken = (state) => state === "taken" || state === "late";

// Groups dose events by day so that the calendar does not search the full list for every cell.
export function indexDoses(events) {
  const byDay = new Map();
  for (const e of events) {
    if (e.day === undefined) continue; // not a dose
    if (!byDay.has(e.day)) byDay.set(e.day, [[], [], []]);
    byDay.get(e.day)[e.slot].push(e);
  }
  return byDay;
}

// State: taken, late, missed, waiting (reminder running), upcoming, or none (no record).
// The newest event decides, because a missed dose can still be taken late.
export function dosesOn(day, { doses, plan, now, demo }) {
  return SLOTS.map((_, i) => {
    const newest = doses.get(day)?.[i][0];
    const due = plan[i].time ? dayStart(day) + minutesOf(plan[i].time) * MIN : null;
    let state = newest && OUTCOME[newest.type];
    if (state === "waiting" && now - newest.time > REMINDER_LASTS) state = "none";
    if (!state) state = day >= dayOf(now) && (demo || due === null || now < due + REMINDER_LASTS) ? "upcoming" : "none";
    return { slot: i, day, state, due, time: newest?.time ?? null, reminded: newest?.reminded ?? null };
  });
}

export function nextDose(data) {
  const today = dayOf(data.now);
  if (data.demo) { // demo mode ignores the dose times and goes through the doses one after another
    const newest = data.events.find((e) => e.day !== undefined && e.type !== "dose_taken_late");
    const running = newest && lookup(OUTCOME, newest.type) === "waiting" && data.now - newest.time < REMINDER_LASTS;
    const slot = running ? (newest.slot + 1) % 3 : data.status?.slot;
    if (![0, 1, 2].includes(slot)) return null;
    const due = running || !newest ? 0 : newest.time + DEMO_GAP;
    return { slot, due: due > data.now ? due : null, demo: true };
  }
  for (const day of [today, today + 1]) {
    const open = dosesOn(day, data).filter((d) => d.state === "upcoming" && d.due > data.now);
    if (open.length) return { ...open[0], tomorrow: day > today };
  }
  return null;
}

/* ---------- Alerts ---------- */

const doseName = (e) => (e.slot === null ? "Dose" : `${NAMES[e.slot]} dose`);

const ALERTS = {
  sos: () => ["Siren", "SOS button pressed"],
  dose_missed: (e) => ["TriangleAlert", `${doseName(e)} missed`],
  inactivity: () => ["Footprints", "No movement detected"],
  temperature_high: (e) => ["Thermometer", e.value === null ? "Room too hot" : `Room too hot, ${e.value.toFixed(1)} °C`],
  pill_taken_off_schedule: () => ["Pill", "Pills taken off schedule"],
  low_pill_stock: () => ["Pill", "Pills running low"],
  uno_unresponsive: () => ["WifiOff", "Pillbox not responding"],
};
const NOTES = {
  dose_taken_late: null, dose_taken: null, reminder: null, reminder_escalated: null, dose_missed: null, // shown as doses
  pills_refilled: () => ["Pill", "Box refilled"],
  uno_recovered: () => ["Wifi", "Pillbox responding again"],
  alert_acknowledged: (e) => ["CircleCheck", `${e.by || "Someone"} responded${e.value === null ? "" : ` in ${duration(e.value * 1000)}`}`],
  alert_unacknowledged: () => ["CircleAlert", "No one responded"],
  remote_reminder: (e) => ["BellRing", `Reminder started${e.by ? ` by ${e.by}` : ""}`],
};

const toItem = (e, [icon, text]) => ({ id: e.id, type: e.type, time: e.time, icon, text });

// The gateway reports a lost connection only once it is back: value is how long it was away, in ms.
const outage = (e) => (e.type === "reconnected" && e.value >= OFFLINE_AFTER
  ? { id: e.id, type: "offline", time: e.time - e.value, icon: "WifiOff", text: `Pillbox offline for ${duration(e.value)}` } : null);

// Which alert each answer is for: alert id -> who answered. An answer does not name its alert, but
// its value is how many seconds after the alert it came. Presses within a minute count as one.
function answers(events) {
  const by = new Map();
  for (const a of events) {
    if (a.type !== "alert_acknowledged") continue;
    const same = events.filter((e) => e.type === a.alertType && e.arrived <= a.arrived + 2000);
    if (!same.length) continue;
    const sent = a.value === null ? a.arrived : a.arrived - a.value * 1000;
    const miss = (e) => Math.abs(e.arrived - sent);
    const target = same.reduce((best, e) => (miss(e) < miss(best) ? e : best));
    for (const e of same) if (e === target || (e.arrived > target.arrived && e.arrived - target.arrived < MIN)) by.set(e.id, a.by || "Someone");
  }
  return by;
}

export function alertList(events) {
  const by = answers(events), list = [];
  for (const e of events) {
    const words = lookup(ALERTS, e.type)?.(e);
    if (words) list.push({ ...toItem(e, words), answeredBy: by.get(e.id) || "" });
    else if (outage(e)) list.push(outage(e));
  }
  return list.sort((a, b) => b.time - a.time);
}

// Everything on one day except doses, for the daily log.
export function incidentsOn(day, events) {
  return events.map((e) => {
    if (e.type === "dose_missed") return null;
    const words = (lookup(ALERTS, e.type) || lookup(NOTES, e.type))?.(e);
    return words ? toItem(e, words) : outage(e);
  }).filter((item) => item && dayOf(item.time) === day);
}

/* ---------- The main status ---------- */

// Returns { key, tone, icon, title, text, slot?, event? }. The most serious problem wins.
export function overview(data) {
  const { status, events, now, demo } = data;
  const recent = (type, within = KEEP_WARNING) => events.find((e) => e.type === type && now - e.time < within);
  const after = (types, time) => events.some((e) => e.time >= time && types.includes(e.type));
  const today = dosesOn(dayOf(now), data);

  const sos = recent("sos");
  if (sos && !answers(events).has(sos.id)) {
    return now - sos.time < SOS_URGENT
      ? { key: "sos", tone: "danger", icon: "Siren", title: "SOS button pressed", text: "Check on them now.", event: sos }
      : { key: "sos-old", tone: "danger", icon: "Siren", title: "SOS not answered", text: `Pressed at ${timeOf(sos.time)}. Check on them.`, event: sos };
  }

  if (!status && !events.length) return { key: "empty", tone: "warning", icon: "WifiOff", title: "No data yet", text: "Switch on the pillbox and connect it." };
  if (!isOnline(status, now)) {
    return { key: "offline", tone: "warning", icon: "WifiOff", title: "Pillbox offline",
      text: status?.lastSeen ? `Last update ${ago(now - status.lastSeen)}.` : "No update received yet." };
  }

  // The gateway stays online without the pillbox, so this one lasts until the pillbox is heard again.
  // After a restart the gateway reports it anew if the pillbox is still silent.
  const silent = recent("uno_unresponsive", Infinity);
  const alive = ["uno_recovered", "gateway_started", "sos", "inactivity", "temperature_high", "pill_taken_off_schedule", ...Object.keys(OUTCOME)];
  if (silent && !events.some((e) => e.time > silent.time && alive.includes(e.type))) {
    return { key: "silent", tone: "warning", icon: "WifiOff", title: "Pillbox not responding", text: "Check its power and cable.", event: silent };
  }

  const still = recent("inactivity");
  const lastMoved = now - (number(status.idleS) ?? 0) * 1000;
  if (still && lastMoved < still.time && !after(["dose_taken", "dose_taken_late"], still.time)) {
    return { key: "still", tone: "danger", icon: "Footprints", title: "No movement detected", text: `Last movement ${ago(now - lastMoved)}.`, event: still };
  }

  // Last evening's dose stays open after midnight, until today's first dose is due.
  const evening = dosesOn(dayOf(now) - 1, data)[2];
  const open = today.every((d) => d.state === "upcoming") && now - evening.time < KEEP_WARNING ? [evening] : [];
  const nameOf = (d) => (d === evening ? "Last evening’s" : NAMES[d.slot]);

  const missed = [...open, ...today].filter((d) => d.state === "missed").at(-1);
  if (missed) {
    return { key: "missed", tone: "danger", icon: "TriangleAlert", title: `${nameOf(missed)} dose missed`,
      text: `No pills taken by ${timeOf(missed.time)}.`, slot: missed.slot, event: doseEvent(data, missed) };
  }
  const waiting = [...open, ...today].find((d) => d.state === "waiting");
  if (waiting) {
    return { key: "waiting", tone: "warning", icon: "Clock3", title: `Waiting for ${nameOf(waiting).toLowerCase()} dose`,
      text: `Reminder sent at ${timeOf(waiting.time)}.`, slot: waiting.slot };
  }
  if (number(status.tempC) >= HOT_C) {
    return { key: "hot", tone: "warning", icon: "Thermometer", title: "Room too hot", text: `${status.tempC.toFixed(1)} °C now.`, event: recent("temperature_high") };
  }
  const unknown = today.find((d) => d.state === "none");
  if (unknown && !demo) {
    return { key: "norecord", tone: "warning", icon: "CircleAlert", title: `No ${NAMES[unknown.slot].toLowerCase()} record`,
      text: unknown.due ? `Due at ${timeOf(unknown.due)}, nothing reported.` : "Nothing reported.", slot: unknown.slot };
  }
  return { key: "ok", tone: "", icon: "Check", title: "On track", text: `${today.filter((d) => isTaken(d.state)).length} of 3 doses taken` };
}

const doseEvent = ({ doses }, dose) => doses.get(dose.day)?.[dose.slot][0];

export const isOnline = (status, now) => !!status?.lastSeen && now - status.lastSeen < OFFLINE_AFTER;

export function readings(status) {
  const show = (v, text) => (number(v) === null ? "–" : text(v));
  return [
    ["Thermometer", "Temperature", show(status?.tempC, (v) => `${v.toFixed(1)} °C`)],
    ["Droplets", "Humidity", show(status?.humidity, (v) => `${Math.round(v)}%`)],
    ["Lightbulb", "Light", show(status?.light, (v) => (v < DARK_BELOW ? "Dark" : "Bright"))],
    ["Weight", "Pillbox weight", show(status?.weightG, (v) => `${(Math.abs(v) < SCALE_NOISE_G ? 0 : v).toFixed(1)} g`)],
  ];
}

/* ---------- Commands ---------- */

// What to tell the caregiver about the last "Remind now" or "Zero the scale".
export function commandState(command, now) {
  if (!command?.status) return null;
  const age = now - command.ts * 1000;
  if (!(age < 10 * MIN)) return null; // old news
  const remind = command.cmd === "remind";
  switch (command.status) {
    case "pending": return age < 15_000 ? { busy: true, text: "Sending…" } : { bad: true, text: "No answer. The pillbox may be offline." };
    case "sent": return age < 30_000 ? { busy: true, text: "Sent, waiting for the pillbox…" } : { bad: true, text: "The pillbox did not confirm." };
    case "done": return { text: remind ? "Reminder started" : "Scale set to zero" };
    case "failed": return { bad: true, text: "The pillbox did not answer. Try again." };
    case "expired": return { bad: true, text: "Sent too late. Try again." };
    default: return { bad: true, text: "The pillbox refused this. Try again." };
  }
}
