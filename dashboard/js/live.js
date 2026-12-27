// Data from Firebase. sample.js offers the same functions with made-up data.
import {
  initializeApp, getAuth, signInWithEmailAndPassword, signOut, onAuthStateChanged, connectAuthEmulator,
  getDatabase, ref, query, orderByChild, startAt, limitToLast, onValue, set, update, connectDatabaseEmulator,
} from "./firebase-sdk.js";
import { firebaseConfig, DEVICE_ID } from "./config.js";
import { SLOTS, MAX_EVENTS } from "./model.js";

export function connect({ emulator = false } = {}) {
  const app = initializeApp(emulator ? { ...firebaseConfig, apiKey: "emulator" } : firebaseConfig);
  const auth = getAuth(app), db = getDatabase(app);
  if (emulator) {
    connectAuthEmulator(auth, "http://127.0.0.1:9099", { disableWarnings: true });
    connectDatabaseEmulator(db, "127.0.0.1", 9000);
  }
  const at = (path) => ref(db, `devices/${DEVICE_ID}/${path}`);
  let offset = 0, connected = false;
  const now = () => Date.now() + offset; // the server's clock, so a wrong phone clock does no harm

  // Firebase keeps offline writes and sends them later without telling anyone. Refuse them
  // instead, so "Not saved" is always true.
  function write(send) {
    if (!connected) return Promise.reject(new Error("offline"));
    return Promise.race([send(), new Promise((_, reject) => setTimeout(() => reject(new Error("timeout")), 10_000))]);
  }

  return {
    now,
    signIn: (email, password) => signInWithEmailAndPassword(auth, email, password),
    signOut: () => signOut(auth),
    onUser: (cb) => onAuthStateChanged(auth, cb),

    // from(): the time of the oldest event wanted. It depends on now(), so events are asked for once
    // connected: by then the server's clock is known and the saved login has been sent.
    watch(from, { onConnected, onStatus, onEvents, onControl, onError }) {
      let since, stopEvents;
      const askForEvents = () => {
        if (from() === since) return;
        since = from();
        stopEvents?.();
        stopEvents = onValue(query(at("events"), orderByChild("server_ts"), startAt(since), limitToLast(MAX_EVENTS)), (s) => onEvents(s.val()), onError);
      };
      const stops = [
        onValue(ref(db, ".info/serverTimeOffset"), (s) => { offset = s.val() || 0; }),
        onValue(ref(db, ".info/connected"), (s) => {
          connected = s.val() === true;
          if (connected) askForEvents();
          onConnected(connected);
        }),
        onValue(at("status"), (s) => onStatus(s.val()), onError),
        onValue(at("control"), (s) => onControl(s.val()), onError),
      ];
      return () => { stops.forEach((stop) => stop()); stopEvents?.(); };
    },

    // The gateway downloads all of control/ every 3 seconds, so keep the pill list small.
    saveSlot: (slot, time, pills) => write(() => update(at("control"), {
      [`schedule/${SLOTS[slot]}`]: time, [`config/pills/${SLOTS[slot]}`]: pills,
    })),
    setDemo: (on) => write(() => set(at("control/config/demoMode"), on)),
    // One set() with a new id each time, and ts in seconds: the gateway ignores anything else.
    send: (cmd, slot = 0) => write(() => set(at("control/command"), {
      cmd, slot, id: crypto.getRandomValues(new Uint32Array(1))[0].toString(36).padStart(7, "0"),
      ts: Math.floor(now() / 1000), status: "pending",
    })),
  };
}
