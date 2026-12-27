import { icon } from "./icons.js";
import { firebaseConfig } from "./config.js";
import {
  NAMES, dayOf, dayStart, dayDate, dayFrom, formatDay, isoDay, planClock, timeOf, ago,
  MAX_EVENTS, readEvents, readControl, readStatus, indexDoses, dosesOn, isTaken, nextDose, alertList, incidentsOn,
  overview, isOnline, readings, commandState,
} from "./model.js";

const PAGES = ["Home", "Schedule", "History"];
const SYMBOLS = ["Sunrise", "Sun", "Moon"];
const PILLS = {
  Medicines: ["Amlodipine", "Metformin", "Atorvastatin"],
  Vitamins: ["Vitamin D", "Vitamin B12", "Vitamin C"],
  Supplements: ["Calcium", "Magnesium", "Omega-3"],
};
const KNOWN = Object.values(PILLS).flat();
const MAX_PILLS = 5; // the gateway reloads this list every 3 seconds and has little memory
const HISTORY_ALERTS = 10;

const $ = (selector) => document.querySelector(selector);
const esc = (s) => String(s).replaceAll("&", "&amp;").replaceAll("<", "&lt;").replaceAll('"', "&quot;");

/* ---------- State ---------- */

const params = new URLSearchParams(location.search);
const emulator = params.has("emulator") && ["localhost", "127.0.0.1"].includes(location.hostname);
const sample = params.has("sample");
const ready = sample || emulator || !!firebaseConfig.apiKey;

let source, stopWatching;
let user;                                   // undefined until Firebase has checked the saved login
let status, events, control, connected;     // undefined until the first answer
let doses = new Map(), denied = false, startedAt = Date.now(), lostAt = 0;
let page = "Home", edit = -1, draft = null, notice = null;
let back = 0, monthly = false, allAlerts = false; // back: days before today, on the History page
let seenSos = sessionStorage.getItem("seen-sos"); // SOS whose full screen was closed
let truncated = false;                      // more events than one download holds
let shown = "", mode = "", drawnDay;        // what is on the screen now

const data = () => ({ status, events, doses, plan: control.plan, demo: control.demo, now: source.now() });
const today = () => dayOf(source.now());
const historyStart = () => {
  const d = dayDate(today());
  return dayFrom(d.getUTCFullYear(), d.getUTCMonth() - 2, 1);
};
const oldestBack = () => { // the day the download was cut off is incomplete, so stop after it
  const first = truncated && events.length ? Math.max(historyStart(), dayOf(events.at(-1).time) + 1) : historyStart();
  return Math.max(0, today() - first);
};

/* ---------- Shared pieces ---------- */

const LOGO = `<div class="logo"><span><svg width="36" height="36" viewBox="0 0 40 40" fill="currentColor" aria-hidden="true"><path d="M20 36C16 32 2 23 2 13A10 10 0 0 1 20 7 10 10 0 0 1 38 13C38 23 24 32 20 36"/><path d="M8 19h7l3-7 4 14 3-7h7" fill="none" stroke="var(--paper)" stroke-width="2.7" stroke-linecap="round" stroke-linejoin="round"/></svg></span>CareNest</div>`;
const LONG = { weekday: "long", month: "long", day: "numeric", year: "numeric" };
const SHORT = { weekday: "short", month: "short", day: "numeric" };
const dayName = (day) => (day === today() ? "Today" : day === today() - 1 ? "Yesterday" : formatDay(day, SHORT));

function deviceChip() {
  const lost = connected === false && lostAt && Date.now() - lostAt > 5000;
  const known = status !== undefined;
  const online = known && isOnline(status, source.now());
  const text = denied ? "No access" : lost ? "No internet" : !known ? "Connecting…" : `Pillbox ${online ? "online" : "offline"}`;
  const bad = denied || lost || (known && !online);
  return `<div class="device ${bad ? "offline" : ""}">${icon(bad ? "WifiOff" : "Wifi", 18)}${text}</div>`;
}
function header() {
  return `<header>${LOGO}<nav aria-label="Main">${PAGES.map((p, i) => `<button data-page="${p}" ${p === page ? 'aria-current="page"' : ""}>${icon(["House", "CalendarDays", "History"][i])}${p}</button>`).join("")}</nav>${deviceChip()}<button class="logout" id="signout" aria-label="Sign out">${icon("LogOut")}<span>Sign out</span></button></header>`;
}
const heading = (day) => `<div class="heading"><h1>${page === "Home" ? "Today" : page}</h1><div class="date">${formatDay(day, LONG)}</div></div>`;

function commandLine(cmd, slot = 0) {
  const state = control.command?.cmd === cmd && control.command.slot === slot && commandState(control.command, source.now());
  return state ? `<p class="commandState ${state.bad ? "bad" : ""}" role="status">${state.text}</p>` : "";
}
const busy = () => !!commandState(control.command, source.now())?.busy;

function pillRows(slot) {
  return control.plan[slot].pills.map((p, i) => `<div><i class="capsule c${i % 2}"></i><span class="drug">${esc(p.name)}</span><b>× ${p.qty}</b></div>`).join("") || "<p>No pills listed</p>";
}

/* ---------- Home ---------- */

function hero(main) {
  const all = dosesOn(today(), data());
  const remind = main.slot !== undefined && ["missed", "waiting", "norecord"].includes(main.key);
  return `<section class="hero ${main.tone}" role="status"><div class="message"><h2>${main.title}</h2><p>${main.text}</p>${remind ? `<button class="remind" id="remind" data-slot="${main.slot}" ${busy() ? "disabled" : ""}>${icon("BellRing", 17)}Remind now</button>${commandLine("remind", main.slot)}` : ""}</div><div class="doseTrack" aria-hidden="true">${all.map((d) => (isTaken(d.state) ? `<span>${icon("Check", 19)}</span>` : `<span class="pending">${icon("Clock3", 17)}</span>`)).join("")}</div></section>`;
}

const RESULT = {
  taken: ["done", "CircleCheck", "Taken"], late: ["done", "CircleCheck", "Taken late"], missed: ["issue", "CircleAlert", "Missed"],
  waiting: ["issue", "CircleAlert", "Waiting"], upcoming: ["future", "Clock3", "Not taken"], none: ["future", "Minus", "No record"],
};
function todaysDoses() {
  return `<section class="panel doses"><div class="title"><h2>Today’s doses</h2><button data-page="Schedule">Schedule ${icon("ChevronRight", 16)}</button></div><div class="doseList">${dosesOn(today(), data()).map((d) => {
    const [tone, mark, label] = RESULT[d.state];
    const extra = isTaken(d.state) ? `at ${timeOf(d.time)}` : d.state === "waiting" ? "Reminder sent" : "";
    return `<div class="dose d${d.slot}"><div class="tile">${icon(SYMBOLS[d.slot], 25)}</div><div class="doseInfo"><h3>${NAMES[d.slot]}</h3><p>${planClock(control.plan[d.slot].time)}</p></div><div class="result ${tone}"><strong>${icon(mark, 16)}${label}</strong>${extra ? `<span>${extra}</span>` : ""}</div></div>`;
  }).join("")}</div></section>`;
}
function nextPanel() {
  const next = nextDose(data());
  return `<section class="panel next"><div class="title"><h2>Next dose</h2>${icon("Pill", 23)}</div>${next
    ? `<div class="when">${icon(SYMBOLS[next.slot], 24)}${NAMES[next.slot]}${next.tomorrow ? " tomorrow" : ""} <b>${!next.demo ? planClock(control.plan[next.slot].time) : next.due ? `~ ${timeOf(next.due)}` : "Soon"}</b></div>${next.demo ? '<p class="demoNote">Demo mode: dose times are ignored</p>' : ""}<div class="meds">${pillRows(next.slot)}</div>`
    : control.demo ? '<div class="meds"><p>Demo mode: dose times are ignored</p></div>'
    : `<div class="meds"><p>No dose times yet</p><button class="remind" data-page="Schedule">Set dose times</button></div>`}</section>`;
}
function roomPanel(main) {
  return `<section class="panel room"><div class="title"><h2>Room readings</h2><small>${main.key === "silent" ? "Not updating" : status?.lastSeen ? `Updated ${ago(source.now() - status.lastSeen)}` : "No readings yet"}</small></div><div class="metrics">${readings(status).map(([ic, name, value], i) => `<div class="metric m${i}"><div class="tile">${icon(ic, 22)}</div><div><p>${name}</p><b>${value}</b></div></div>`).join("")}</div></section>`;
}
function alertsPanel(main) {
  const home = page === "Home";
  let list = alertList(events);
  if (main.key === "offline" && status?.lastSeen) list.unshift({ id: "now", icon: "WifiOff", text: "Pillbox offline", time: status.lastSeen });
  if (!home) list = list.filter((a) => dayOf(a.time) > today() - 14);
  const live = main.key === "offline" ? "now" : main.event?.id;
  const visible = list.slice(0, home ? 2 : allAlerts ? undefined : HISTORY_ALERTS);
  return `<section class="panel alerts" id="alerts"><div class="title"><h2>${home ? "Latest alerts" : "Alerts · 14 days"}</h2>${home ? `<button data-page="History" id="all">View all ${icon("ArrowRight", 16)}</button>` : ""}</div>${visible.map((a) => `<div class="alert ${a.id === live ? "live" : ""}"><div class="tile">${icon(a.icon, 19)}</div><div><h3>${esc(a.text)}</h3><p>${dayName(dayOf(a.time))} · ${timeOf(a.time)}${a.answeredBy ? ` · ${esc(a.answeredBy)} responded` : ""}</p></div></div>`).join("") || '<p class="none">No alerts</p>'}${visible.length < list.length && !home ? `<button class="more" id="more">Show all ${list.length}</button>` : ""}</section>`;
}
function emergencyCard(main) {
  return `<section class="emergencyCard">${icon("Siren", 40)}<div><h2>Help requested</h2><p>Pillbox SOS · ${timeOf(main.event.time)}</p></div></section>`;
}
const homePage = (main) => `<div class="grid home">${main.key === "sos" ? emergencyCard(main) : hero(main)}${nextPanel()}${todaysDoses()}${alertsPanel(main)}${roomPanel(main)}</div>`;

/* ---------- Schedule ---------- */

function editor() {
  return `<form id="editor" ${draft.saving ? "inert" : ""}><label>Dose time<input id="time" required type="time" value="${draft.time}"></label><h3>Pills</h3>${draft.pills.map((p, j) => `<fieldset data-j="${j}"><legend>Pill ${j + 1}</legend><select aria-label="Pill ${j + 1}" required><option value="" ${!p.name && !p.other ? "selected" : ""}>Choose a pill</option>${Object.entries(PILLS).map(([group, list]) => `<optgroup label="${group}">${list.map((x) => `<option ${p.name === x && !p.other ? "selected" : ""}>${x}</option>`).join("")}</optgroup>`).join("")}<option ${p.other ? "selected" : ""}>Other</option></select>${p.other ? `<input required maxlength="24" class="custom" placeholder="Pill name" aria-label="Pill name" value="${esc(p.name)}">` : ""}<div class="row"><span>Quantity</span><button type="button" data-step="-1" aria-label="Decrease quantity">${icon("Minus", 16)}</button><input aria-label="Quantity" class="qty" required min="1" max="20" step="1" type="number" value="${p.qty}"><button type="button" data-step="1" aria-label="Increase quantity">${icon("Plus", 16)}</button><button type="button" data-delete="${j}" aria-label="Remove pill ${j + 1}">${icon("Trash2", 18)}</button></div></fieldset>`).join("")}${draft.pills.length < MAX_PILLS ? `<button type="button" id="add">${icon("Plus", 18)}Add pill</button>` : ""}<p role="alert" id="error">${draft.error || ""}</p><div class="actions"><button type="button" id="cancel">Cancel</button><button class="solid" id="save">${draft.saving ? "Saving…" : "Save"}</button></div></form>`;
}
function schedulePage() {
  const weight = readings(status)[3][2];
  return `<div class="plans">${control.plan.map((slot, i) => `<section class="panel slot d${i}"><div class="row"><div class="tile">${icon(SYMBOLS[i], 23)}</div><div><h2>${NAMES[i]}</h2><p>${planClock(slot.time)}</p></div>${edit < 0 ? `<button class="edit" data-edit="${i}" aria-label="Edit ${NAMES[i]}">${icon("Pencil", 16)} Edit</button>` : ""}</div>${edit === i ? editor() : `<div class="meds">${pillRows(i)}</div>`}</section>`).join("")}</div>
<section class="panel settings"><div class="row">${icon("Scale")}<div><h3>Pillbox weight</h3><p>${weight}</p>${commandLine("tare")}</div><button id="zero" ${busy() ? "disabled" : ""}>Zero the scale</button></div><div class="row">${icon("Timer")}<div><h3>Demo mode</h3><p>Reminds every few minutes, ignores dose times</p></div><button role="switch" aria-label="Demo mode" aria-checked="${control.demo}" id="demo">${control.demo ? "On" : "Off"}</button></div></section>`;
}

/* ---------- History ---------- */

// How each state looks in the calendar: colour, icon, word.
const MARK = {
  taken: [0, "Check", "Taken"], late: [0, "Check", "Taken late"], missed: [1, "X", "Missed"],
  upcoming: [2, "Clock3", "Not taken"], waiting: [3, "Bell", "Waiting"], none: [4, "Minus", "No record"],
};
const dot = (state) => `<span class="dot k${MARK[state][0]}">${icon(MARK[state][1], 16)}</span>`;

function doseStamp(i, compact, time = planClock(control.plan[i].time)) {
  const known = time && time !== "Not set";
  return `<span class="stamp stamp${i}" title="${NAMES[i]}${known ? ` · ${time}` : ""}"><span class="sr">${NAMES[i]} </span>${icon(SYMBOLS[i], compact ? 18 : 21)}<time>${known ? (compact ? time.replace(":00", "") : time) : "–"}</time></span>`;
}

function historyPage(main) {
  const now = today(), selected = now - back, oldest = now - oldestBack(), info = data();
  const d = dayDate(selected), year = d.getUTCFullYear(), month = d.getUTCMonth();
  const weekEnd = now - 7 * Math.floor(back / 7);
  const first = monthly ? dayFrom(year, month, 1) : weekEnd - 6;
  const last = monthly ? dayFrom(year, month + 1, 0) : weekEnd;
  const range = Array.from({ length: last - first + 1 }, (_, i) => first + i);
  const valid = (day) => day >= oldest && day <= now;
  const states = new Map(range.filter(valid).map((day) => [day, dosesOn(day, info).map((x) => x.state)]));
  const flat = [...states.values()].flat();
  const taken = flat.filter(isTaken).length, total = taken + flat.filter((s) => s === "missed").length;

  const monthDay = (day) => formatDay(day, { month: "short", day: "numeric" });
  const title = monthly ? formatDay(first, { month: "long", year: "numeric" }) : weekEnd === now ? "Last 7 days" : `${monthDay(first)} – ${monthDay(last)}`;
  const attr = (day) => (valid(day) ? `data-day="${day}" aria-pressed="${day === selected}" aria-label="${formatDay(day, LONG)}. ${states.get(day).map((s, i) => `${NAMES[i]} ${MARK[s][2]}`).join(", ")}"` : "disabled");
  const weekly = () => `<div class="calendar"><div class="axis"><span></span>${NAMES.map((_, i) => doseStamp(i, true)).join("")}</div>${range.map((day) => `<button ${attr(day)}><span>${formatDay(day, { weekday: "short" })}<b>${dayDate(day).getUTCDate()}</b></span>${valid(day) ? states.get(day).map(dot).join("") : "<span>–</span>".repeat(3)}</button>`).join("")}</div>`;
  const shape = (day) => {
    const s = states.get(day);
    return !s || s.every((x) => x === "none") ? "" : s.includes("missed") ? "miss" : s.every(isTaken) ? "complete" : "pending";
  };
  const month_ = () => `<div class="monthGrid">${["Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"].map((n) => `<b>${n}</b>`).join("")}${"<span></span>".repeat((dayDate(first).getUTCDay() + 6) % 7)}${range.map((day) => `<button ${attr(day)}><span class="dayShape ${shape(day)}">${dayDate(day).getUTCDate()}</span></button>`).join("")}</div>`;
  const legend = monthly
    ? [["complete", "All taken"], ["pending", "Incomplete"], ["miss", "Missed"]].map(([c, n]) => `<span><i class="dayShape ${c}"></i>${n}</span>`).join("")
    : ["taken", "missed", "upcoming", "waiting", "none"].filter((s) => flat.includes(s) || (s === "taken" && flat.includes("late"))).map((s) => `<span>${dot(s)}${MARK[s][2]}</span>`).join("");
  const arrow = (step, name, off) => `<button data-period="${step}" aria-label="${name} ${monthly ? "month" : "week"}" ${off ? "disabled" : ""}>${icon(step > 0 ? "ChevronLeft" : "ChevronRight")}</button>`;

  return `<div class="history"><div class="weekCol"><section class="panel week"><div class="row modes"><div><button data-mode="week" aria-pressed="${!monthly}">Week</button><button data-mode="month" aria-pressed="${monthly}">Month</button></div><strong>${total ? `${taken}/${total} taken` : "No doses yet"}</strong></div><div class="periodNav">${arrow(1, "Previous", first <= oldest)}<h2 aria-live="polite">${title}</h2>${arrow(-1, "Next", last >= now)}</div>${monthly ? month_() : weekly()}<div class="legend">${legend}</div>${truncated ? '<p class="cut">Earlier days have too many records to show.</p>' : ""}</section>
<section class="panel log"><div class="row"><button data-move="1" aria-label="Previous day" ${selected <= oldest ? "disabled" : ""}>${icon("ChevronLeft")}</button><label>${icon("CalendarDays", 18)}${back ? formatDay(selected, SHORT) : `Today, ${monthDay(now)}`}<input type="date" id="pick" aria-label="Choose day" value="${isoDay(selected)}" min="${isoDay(oldest)}" max="${isoDay(now)}"></label><button data-move="-1" aria-label="Next day" ${back ? "" : "disabled"}>${icon("ChevronRight")}</button></div>${dayLog(selected, info)}</section></div>${alertsPanel(main)}</div>`;
}

function dayLog(day, info) {
  // Every recorded result, because demo mode can run the same dose several times a day.
  const results = (doses.get(day) || [[], [], []]).flatMap((list, slot) => {
    const done = list.filter((e) => e.type.startsWith("dose_"));
    return done.map((e) => ({ slot, state: { dose_taken: "taken", dose_taken_late: "late", dose_missed: "missed" }[e.type], time: e.time, reminded: e.reminded, order: e.time }));
  });
  // The schedule may have changed since, so a past day shows when the reminder really came.
  const planned = (x) => (x.reminded ? timeOf(x.reminded) : day === today() ? undefined : "");
  const open = dosesOn(day, info).filter((d) => ["waiting", "upcoming", "none"].includes(d.state) && (d.state === "waiting" || !results.some((r) => r.slot === d.slot)))
    .map((d) => ({ ...d, order: d.state === "waiting" ? d.time : d.due ?? dayStart(day + 1) }));
  const incidents = incidentsOn(day, events).map((item) => ({ ...item, order: item.time }));
  return [...results, ...open, ...incidents].sort((a, b) => a.order - b.order).map((x) => (x.text
    ? `<div class="entry incident ${x.type === "offline" || x.type === "uno_unresponsive" ? "disconnect" : x.type === "sos" ? "sosEvent" : ""}">${icon(x.icon)}${esc(x.text)}<time>${timeOf(x.time)}</time></div>`
    : `<div class="entry record">${doseStamp(x.slot, false, planned(x))}<span class="outcome">${dot(x.state)}${x.state === "waiting" ? "Reminder sent" : MARK[x.state][2]}</span><time>${x.state === "upcoming" || x.state === "none" ? "—" : timeOf(x.time)}</time></div>`)).join("");
}

/* ---------- Login, waiting and emergency screens ---------- */

const WAVES = `<svg class="sceneArt" viewBox="0 0 390 147" aria-hidden="true" preserveAspectRatio="none"><path fill="#edddfc" d="M0 0H390V44C214 197 143 5 0 117Z"/><path fill="#ffd1c2" d="M0 0H390V53C286 160 191 117 110 86Q57 65 0 112Z"/><path fill="#c2aaf4" d="M0 0H390V66C281 141 240 121 143 84Q81 60 0 128Z"/><path fill="#e3d7fb" d="M0 0H390V44C260 140 220 81 128 63Q58 50 0 120Z"/></svg>`;
function loginPage() {
  const form = `<h1>Caregiver login</h1><p>Check today’s doses and alerts.</p><form class="auth" id="login" novalidate>
<label for="email">Email address</label>
<div class="field"><input id="email" type="email" autocomplete="username" autocapitalize="none" spellcheck="false" required aria-describedby="emailError" placeholder="you@example.com"></div><p id="emailError" role="alert"></p>
<label for="password">Password</label>
<div class="field"><input id="password" type="password" autocomplete="current-password" required aria-describedby="passwordError" placeholder="Enter password"><button type="button" id="eye" aria-label="Show password">${icon("Eye", 20)}</button></div><p id="passwordError" role="alert"></p>
<button class="submit" id="enter">Log in</button></form>`;
  const setup = `<h1>Not connected yet</h1><p>Add the Firebase API key in js/config.js.</p><div class="auth"><a class="submit" href="?sample">Open with sample data</a></div>`;
  return `<main class="signin">${WAVES}<div class="access">${LOGO}${ready ? form : setup}</div></main>`;
}
function takeover(main) {
  return `<div class="takeover" role="alertdialog" aria-modal="true" aria-labelledby="sosTitle" aria-describedby="sosText"><div class="fullContent"><div class="alarm">${icon("Siren", 70)}</div><h1 id="sosTitle">SOS</h1><h2>Help requested</h2><p id="sosText">Pillbox button pressed at ${timeOf(main.event.time)}<br>Check on them now.</p><button id="continue">View dashboard ${icon("ArrowRight")}</button><small>The SOS alert will stay active</small></div></div>`;
}
const sosBar = (main) => `<button class="sos" id="sosbar" aria-label="SOS active. Open emergency screen">${icon("Siren", 40)}<div><strong>SOS</strong><b>Button pressed · ${timeOf(main.event.time)}</b><span>Check on them now.</span></div></button>`;

function waitingPage() {
  const slow = Date.now() - startedAt > 10_000;
  const [title, text] = denied ? ["No access", "This account can’t see the pillbox. Log in with the caregiver account."]
    : slow ? ["Can’t connect", "Check your internet or VPN. This page keeps trying."] : ["Connecting…", "Getting the latest information."];
  return `<div class="hero ${denied || slow ? "warning" : ""}" role="status"><div class="message"><h2>${title}</h2><p>${text}</p></div></div>`;
}

/* ---------- Drawing ---------- */

// A selector that finds the same control again after a redraw.
function focusKey() {
  const el = document.activeElement;
  if (!el || el === document.body) return "";
  if (el.id) return `#${el.id}`;
  const pill = el.closest("fieldset");
  if (pill) {
    const own = el.matches("select") ? "select" : el.matches(".custom") ? ".custom" : el.matches(".qty") ? ".qty"
      : el.dataset.step ? `[data-step="${el.dataset.step}"]` : "[data-delete]";
    return `[data-j="${pill.dataset.j}"] ${own}`;
  }
  for (const key of ["page", "edit", "mode", "period", "move", "day"]) if (el.dataset[key] !== undefined) return `[data-${key}="${el.dataset[key]}"]`;
  return "";
}
const focusOn = (selector) => {
  const el = selector && $(selector);
  if (!el) return;
  el.focus({ preventScroll: true });
  if (el.matches(".custom")) el.setSelectionRange(el.value.length, el.value.length);
};

function closeDialog() { $("dialog")?.close(); $("#extra").innerHTML = ""; }

// "emergencyOpen": full red screen. "urgent": red bar, after someone closed the full screen.
const sosMode = (main) => (main.key !== "sos" ? "" : seenSos === main.event.id ? "urgent" : "emergencyOpen");

// Keep showing the chosen day in History when midnight passes, within the days allowed.
function followDay() {
  if (back && drawnDay !== undefined) back += today() - drawnDay;
  drawnDay = today();
  back = Math.max(0, Math.min(oldestBack(), back));
}

function draw(focus) {
  let html, name = page;
  mode = "";
  if (user === undefined && ready) html = Date.now() - startedAt < 800 ? "" : `<main>${waitingPage()}</main>`;
  else if (!user) { html = loginPage(); name = "Log in"; }
  else if (!source || denied || status === undefined || events === undefined || control === undefined) html = `${header()}<main>${waitingPage()}</main>`;
  else {
    followDay();
    const main = overview(data());
    const urgent = main.key === "sos";
    mode = sosMode(main);
    if (mode === "emergencyOpen") { html = takeover(main); name = "SOS"; closeDialog(); }
    else {
      const body = { Home: homePage, Schedule: schedulePage, History: historyPage }[page](main);
      const note = notice ? `<p class="notice ${notice.bad ? "bad" : ""}" role="status">${notice.text}</p>` : "";
      html = `${urgent ? sosBar(main) : ""}${header()}<main>${heading(page === "History" ? today() - back : today())}${note}${body}</main>`;
    }
  }
  if (html === shown) return focusOn(focus);
  const keep = focus || focusKey();
  shown = html;
  $("#app").innerHTML = html;
  document.body.className = `lilac ${mode}`;
  document.title = `${name} | CareNest`;
  $("meta[name=theme-color]").content = mode === "emergencyOpen" ? "#bd001e" : mode === "urgent" ? "#cc092c" : user ? "#faf9fd" : "#e3d7fb"; // phone status bar
  focusOn(mode === "emergencyOpen" ? "#continue" : keep);
}

// New data must not disturb someone who is typing in the editor. Changes to an SOS still come through.
function refresh() {
  if (edit >= 0 && user && control && events && status !== undefined && !denied) {
    if (sosMode(overview(data())) === mode) {
      if ($(".device")) $(".device").outerHTML = deviceChip();
      return;
    }
  }
  draw();
}

function go(next, fromHistory = false) {
  page = PAGES.includes(next) ? next : "Home";
  edit = -1; draft = null; notice = null; allAlerts = false;
  if (!fromHistory && location.hash.slice(1) !== page.toLowerCase()) history.pushState(null, "", `#${page.toLowerCase()}`);
  draw();
  if (!fromHistory) scrollTo(0, 0);
}
const pageFromAddress = () => PAGES.find((p) => p.toLowerCase() === location.hash.slice(1)) || "Home";

/* ---------- Actions ---------- */

const saveError = (e) => (e.message === "timeout" ? "No answer from the server. Check your internet, then check if it was saved."
  : e.code === "PERMISSION_DENIED" ? "This account is not allowed to change this." : "Not saved. Check your internet and try again.");

async function attempt(action) { // for buttons outside the editor
  notice = null;
  try { await action(); } catch (e) { notice = { bad: true, text: saveError(e) }; }
  shown = ""; // the pressed button was disabled by hand, so always redraw it
  draw();
}

async function logIn() {
  const button = $("#enter"), error = $("#passwordError");
  if (button.disabled) return;
  const empty = [["#email", "Enter your email."], ["#password", "Enter your password."]].filter(([id, text]) => {
    const blank = !$(id).value.trim();
    $(id).setAttribute("aria-invalid", blank);
    $(`${id}Error`).textContent = blank ? text : "";
    return blank;
  });
  if (empty.length) { $(empty[0][0]).focus(); return; }
  button.disabled = true;
  button.textContent = "Logging in…";
  try { await source.signIn($("#email").value.trim(), $("#password").value); } catch (e) {
    error.textContent = e.code === "auth/network-request-failed" ? "Can’t reach Firebase. Check your internet or VPN."
      : e.code === "auth/too-many-requests" ? "Too many tries. Wait a few minutes."
      : /api-key|configuration/.test(e.code) ? "The Firebase API key in js/config.js is wrong."
      : e.code === "auth/user-disabled" ? "This account is turned off in Firebase."
      : ["auth/invalid-credential", "auth/wrong-password", "auth/user-not-found", "auth/invalid-email"].includes(e.code) ? "Wrong email or password."
      : `Login failed (${e.code || e.message}).`;
    button.disabled = false;
    button.textContent = "Log in";
  }
}

async function saveEditor() {
  const mine = draft, slot = edit, who = user;
  if (mine.saving) return;
  const times = control.plan.map((p, i) => (i === slot ? mine.time : p.time)).filter(Boolean);
  mine.error = times.some((t, i) => i && t <= times[i - 1]) ? "Keep morning, afternoon and evening in order."
    : mine.pills.some((p) => !p.name.trim()) ? "Enter a pill name."
    : mine.pills.length > MAX_PILLS ? `Keep up to ${MAX_PILLS} pills per dose.`
    : JSON.stringify(control.plan[slot]) !== mine.before ? "Someone else just changed this dose. Cancel and open it again." : "";
  if (mine.error) { $("#error").textContent = mine.error; return; }
  mine.saving = true;
  draw();
  try { await source.saveSlot(slot, mine.time, mine.pills.map((p) => ({ name: p.name.trim(), qty: Number(p.qty) }))); }
  catch (e) { mine.error = saveError(e); }
  mine.saving = false;
  if (user !== who) return;
  if (draft !== mine) { // this editor was closed in the meantime; leave the one that is open now alone
    notice = mine.error ? { bad: true, text: `${NAMES[slot]}: ${mine.error}` } : { text: "Schedule saved" };
    return draw();
  }
  if (mine.error) return draw("#save");
  edit = -1; draft = null;
  notice = { text: "Schedule saved" };
  draw(`[data-edit="${slot}"]`);
  scrollTo(0, 0);
}

function askZero() {
  $("#extra").innerHTML = `<dialog><h2>Zero the scale?</h2><p>The weight will reset to 0 g.</p><div class="actions"><button id="back">Cancel</button><button class="solid" id="confirm">Zero the scale</button></div></dialog>`;
  $("dialog").showModal();
}

function movePeriod(step) {
  if (monthly) {
    const d = dayDate(today() - back), month = d.getUTCMonth() - step;
    const lastDate = dayDate(dayFrom(d.getUTCFullYear(), month + 1, 0)).getUTCDate();
    back = today() - dayFrom(d.getUTCFullYear(), month, Math.min(d.getUTCDate(), lastDate));
  } else back += step * 7;
  back = Math.max(0, Math.min(oldestBack(), back));
  draw(`[data-period="${step}"]`);
  if (document.activeElement === document.body) focusOn(".periodNav button:enabled");
}

const CLICKS = {
  signout: () => { seenSos = null; sessionStorage.removeItem("seen-sos"); source.signOut(); },
  continue: () => { seenSos = overview(data()).event.id; sessionStorage.setItem("seen-sos", seenSos); draw("#sosbar"); scrollTo(0, 0); },
  sosbar: () => { seenSos = null; sessionStorage.removeItem("seen-sos"); draw(); },
  remind: (b) => { b.disabled = true; attempt(() => source.send("remind", Number(b.dataset.slot))); },
  zero: askZero,
  back: () => $("dialog").close(),
  confirm: () => { $("dialog").close(); attempt(() => source.send("tare")); },
  demo: (b) => { b.disabled = true; attempt(() => source.setDemo(!control.demo)).then(() => { if (b.isConnected) b.disabled = false; }); },
  more: () => { allAlerts = true; draw(); },
  add: () => { draft.pills.push({ name: "", qty: 1, other: false }); draw(); $("#editor fieldset:last-of-type select").focus(); },
  cancel: () => { const slot = edit; edit = -1; draft = null; draw(`[data-edit="${slot}"]`); },
  eye: (b) => {
    const input = b.previousElementSibling, show = input.type === "password";
    input.type = show ? "text" : "password";
    b.innerHTML = icon(show ? "EyeOff" : "Eye");
    b.setAttribute("aria-label", show ? "Hide password" : "Show password");
  },
};

document.addEventListener("click", (e) => {
  const b = e.target.closest("button");
  if (!b) return;
  const a = b.dataset;
  if (a.page) { go(a.page); if (b.id === "all") $("#alerts")?.scrollIntoView(); }
  else if (CLICKS[b.id]) CLICKS[b.id](b);
  else if (a.edit !== undefined) {
    edit = Number(a.edit);
    notice = null;
    draft = { before: JSON.stringify(control.plan[edit]), time: control.plan[edit].time, pills: control.plan[edit].pills.map((p) => ({ ...p, other: !KNOWN.includes(p.name) })) };
    draw("#time");
    $("#editor").closest("section").scrollIntoView({ block: "start" });
  } else if (a.mode) { monthly = a.mode === "month"; draw(); }
  else if (a.period) movePeriod(Number(a.period));
  else if (a.move) { back += Number(a.move); draw(`[data-move="${a.move}"]`); }
  else if (a.day) { back = today() - Number(a.day); draw(); }
  else if (a.step) {
    const input = b.parentNode.querySelector("input");
    input.value = Math.min(20, Math.max(1, Number(input.value) + Number(a.step)));
    draft.pills[b.closest("fieldset").dataset.j].qty = Number(input.value);
  } else if (a.delete !== undefined) { draft.pills.splice(Number(a.delete), 1); draw("#add"); }
});

document.addEventListener("input", (e) => {
  const x = e.target, box = x.closest("fieldset");
  if (x.closest(".auth") && x.value.trim()) { x.removeAttribute("aria-invalid"); $(`#${x.id}Error`).textContent = ""; }
  else if (x.id === "time") draft.time = x.value;
  else if (box && x.tagName === "INPUT") draft.pills[box.dataset.j][x.classList.contains("qty") ? "qty" : "name"] = x.value;
});

document.addEventListener("change", (e) => {
  const x = e.target;
  if (x.matches("#editor select")) {
    const j = x.closest("fieldset").dataset.j, other = x.value === "Other";
    draft.pills[j] = { ...draft.pills[j], other, name: other ? "" : x.value };
    draw();
    $(`[data-j="${j}"] ${other ? ".custom" : "select"}`).focus();
  } else if (x.id === "pick" && x.value) {
    const [y, m, d] = x.value.split("-").map(Number);
    back = Math.max(0, Math.min(oldestBack(), today() - dayFrom(y, m - 1, d)));
    draw();
  } else if (x.id === "scene") { sessionStorage.setItem("scene", x.value); sessionStorage.removeItem("seen-sos"); location.reload(); }
});

document.addEventListener("submit", (e) => {
  e.preventDefault();
  if (e.target.id === "login") logIn();
  if (e.target.id === "editor") saveEditor();
});
addEventListener("popstate", () => go(pageFromAddress(), true));

/* ---------- Start ---------- */

function watch() {
  startedAt = Date.now();
  stopWatching = source.watch(() => dayStart(historyStart()), {
    onConnected: (v) => { connected = v; lostAt = v ? 0 : lostAt || Date.now(); refresh(); },
    onStatus: (v) => { status = readStatus(v); refresh(); },
    onControl: (v) => { control = readControl(v); reindex(); },
    onEvents: (v) => { events = readEvents(v); truncated = Object.keys(v || {}).length >= MAX_EVENTS; reindex(); },
    onError: () => { denied = true; edit = -1; draw(); },
  });
}
function reindex() {
  if (events && control) doses = indexDoses(events);
  refresh();
}
function forget() { // leave nothing of one account behind for the next
  stopWatching?.();
  stopWatching = null;
  status = events = control = connected = undefined;
  doses = new Map(); denied = false; edit = -1; draft = notice = null; back = 0; lostAt = 0; truncated = false; drawnDay = undefined;
  closeDialog();
}

page = pageFromAddress();
if (ready) {
  const { connect, SCENES } = await import(sample ? "./sample.js" : "./live.js");
  source = connect({ emulator });
  if (sample) {
    const bar = document.createElement("div");
    bar.className = "sampleBar";
    bar.innerHTML = `<b>Sample data</b><select id="scene" aria-label="Sample state">${Object.entries(SCENES).map(([k, n]) => `<option value="${k}" ${k === source.scene ? "selected" : ""}>${n}</option>`).join("")}</select>`;
    document.body.prepend(bar);
  }
  source.onUser((u) => { forget(); user = u; if (u) watch(); draw(); scrollTo(0, 0); });
  setInterval(refresh, 1000); // offline and "min ago" change even when no new data arrives
}
draw();
