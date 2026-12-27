// Made-up data in the same shape as the database. Open the site with ?sample to use it.
import { SLOTS, dayOf, dayStart } from "./model.js";

const MIN = 60_000, HOUR = 60 * MIN, DAY = 24 * HOUR;
export const SCENES = {
  ok: "All good", waiting: "Waiting", missed: "Missed", offline: "Offline", sos: "SOS",
  still: "No movement", hot: "Room too hot", empty: "No data yet", nosave: "Save fails", denied: "No access",
};

export function connect() {
  const scene = SCENES[sessionStorage.getItem("scene")] ? sessionStorage.getItem("scene") : "ok";
  const opened = Date.now(), today = dayOf(opened);
  const base = dayStart(today) + 14 * HOUR + 20 * MIN; // always 2:20 PM, so every state looks the same
  const now = () => base + Date.now() - opened;
  const late = scene === "waiting" || scene === "missed";
  let user = sessionStorage.getItem("sample-user") ? {} : null, tell = () => {}, listeners = null;

  const control = {
    schedule: { morning: "08:00", noon: "12:00", night: "20:00" },
    config: { demoMode: false, pills: {
      morning: [{ name: "Amlodipine", qty: 1 }, { name: "Vitamin D", qty: 1 }],
      noon: [{ name: "Calcium", qty: 1 }],
      night: [{ name: "Metformin", qty: 1 }, { name: "Vitamin B12", qty: 1 }],
    } },
  };
  if (scene === "waiting") control.schedule.noon = "14:10";

  function events() {
    const list = {};
    let n = 0;
    const add = (type, time, more) => { list[`e${String(n++).padStart(5, "0")}`] = { type, level: "info", t: Math.floor(time / 1000), server_ts: time, ...more }; };
    const at = (ago, h, m = 0) => dayStart(today - ago) + h * HOUR + m * MIN;
    for (let ago = 85; ago >= 0; ago--) {
      [8, 12, 20].forEach((h, slot) => {
        const due = at(ago, h);
        if (due > base || (ago === 0 && slot === 1 && late)) return;
        const missed = (ago === 3 && slot === 0) || (ago === 9 && slot === 2) || (ago > 13 && ago % 11 === 4 && slot === ago % 3);
        add("reminder", due, { slot });
        if (missed) add("dose_missed", due + 30 * MIN, { slot });
        else add("dose_taken", due + (((ago * [5, 7, 3][slot] + [6, 4, 9][slot]) % 18) + 1) * MIN, { slot });
      });
    }
    add("reconnected", at(1, 16, 40), { value: 22 * MIN });
    add("inactivity", at(5, 14, 5), { value: 240 });
    add("temperature_high", at(10, 14, 34), { value: 33.6 });
    if (scene === "waiting") add("reminder", at(0, 14, 10), { slot: 1 });
    if (scene === "missed") { add("reminder", at(0, 12), { slot: 1 }); add("dose_missed", at(0, 12, 30), { slot: 1 }); }
    if (scene === "sos") add("sos", at(0, 14, 18));
    if (scene === "still") add("inactivity", at(0, 14, 15), { value: 240 });
    if (scene === "hot") add("temperature_high", at(0, 14, 9), { value: 33.4 });
    return list;
  }
  const status = () => (scene === "empty" ? null : {
    tempC: scene === "hot" ? 33.8 : 24, humidity: 58, light: 612, weightG: 126, idleS: scene === "still" ? 14700 : 340,
    lastSeen: scene === "offline" ? base - 8 * MIN : now() - (now() % 10_000),
  });

  const pause = (ms) => new Promise((done) => setTimeout(done, ms));
  async function write(change) {
    await pause(500);
    if (scene === "nosave") throw new Error("sample failure");
    change();
    listeners?.onControl(structuredClone(control));
  }

  return {
    now, scene,
    async signIn() { await pause(400); user = {}; sessionStorage.setItem("sample-user", "1"); tell(user); },
    async signOut() { user = null; sessionStorage.removeItem("sample-user"); tell(user); },
    onUser(cb) { tell = cb; cb(user); },
    watch(_from, on) {
      listeners = on;
      on.onConnected(true);
      if (scene === "denied") { setTimeout(() => on.onError({ code: "PERMISSION_DENIED" }), 100); return () => {}; }
      on.onStatus(status());
      on.onEvents(scene === "empty" ? null : events());
      on.onControl(scene === "empty" ? null : structuredClone(control));
      const timer = setInterval(() => on.onStatus(status()), 10_000);
      return () => { clearInterval(timer); listeners = null; };
    },
    saveSlot: (slot, time, pills) => write(() => { control.schedule[SLOTS[slot]] = time; control.config.pills[SLOTS[slot]] = pills; }),
    setDemo: (on) => write(() => { control.config.demoMode = on; }),
    async send(cmd, slot = 0) {
      await write(() => { control.command = { cmd, slot, id: String(Date.now()).slice(-8), ts: Math.floor(now() / 1000), status: "pending" }; });
      const step = (state) => { control.command.status = state; listeners?.onControl(structuredClone(control)); };
      setTimeout(step, 1200, "sent");
      setTimeout(step, 2600, scene === "offline" ? "failed" : "done");
    },
  };
}
