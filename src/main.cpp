// Bambutton — physical plate-clear button for Bambuddy (ESP32-C3)
//
// Design notes:
//  * Wi-Fi lives in Net (src/Net.cpp): station mode is retried forever, the
//    setup network only appears while there is no connection and closes
//    again by itself, and the portal tests credentials live before storing
//    them. Tx power is capped because the ESP32-C3 Super Mini's antenna
//    cannot cope with full power.
//  * All Bambuddy traffic runs in a worker task, so the web UI, the captive
//    portal and the buttons stay responsive even while a slow call is in
//    flight. UI-triggered calls (connection test, "press now") are queued to
//    that worker as jobs and polled by the page.
//  * Every failure is kept in memory and shown in the web UI instead of only
//    being printed to a serial console nobody is watching.
//  * User-facing texts exist in German and English (tr()); the language is a
//    board setting so firmware messages and the page always match.
#include <Arduino.h>
#include <WiFi.h>
#include <WebServer.h>
#include <Update.h>
#include <ArduinoJson.h>

#include "Settings.h"
#include "Net.h"
#include "Bambuddy.h"
#include "Station.h"
#include "Improv.h"
#include "OnlineUpdate.h"
#include "page.h"

WebServer server(80);
Station stations[STATION_COUNT];

// A press is handed to the worker with its timestamp. The worker serves it as
// soon as the call in flight (at most a clear-plate with its 20 s timeout) is
// over; a press older than this is dropped with a visible "failed" flicker
// instead of firing much later.
static volatile uint32_t pressAt[STATION_COUNT] = {0, 0};
static const uint32_t PRESS_MAX_AGE_MS = 30000;

// Heartbeats: both the main loop and the worker stamp these. A separate
// watchdog task reboots the board if either stops moving — without this the
// board stays dead until someone unplugs it.
static volatile uint32_t hbLoop = 0;
static volatile uint32_t hbWorker = 0;
static SemaphoreHandle_t mux = nullptr;
static volatile uint32_t rebootAt = 0;      // deferred so the HTTP response gets out first
// After HTTP 429: poll slower for a while. A flag plus a start time rather
// than an end time: "end - now" compared as a signed number flips after
// 24.8 days of uptime and would leave the board throttled for weeks.
static volatile bool backoff = false;
static volatile uint32_t backoffAt = 0;
static const uint32_t BACKOFF_MS = 120000;

static bool throttledNow() {
  if (backoff && millis() - backoffAt >= BACKOFF_MS) backoff = false;
  return backoff;
}

// Whether Bambuddy's planned calibrations are known (for the status page).
enum CaliPlanState : uint8_t { CP_UNKNOWN = 0, CP_OK, CP_MISSING, CP_DENIED, CP_ERROR };

struct StationDiag {
  char lastError[256];
  char state[16];
  char stage[48];     // Bambuddy's name for the current stage, if any
  char job[64];       // the running job's name (subtask, else file)
  bool working;       // the printer has a job
  bool caliPending;   // a planned calibration (below) waits, else it runs
  char caliName[64];  // the calibration that concerns this printer now, "" = none
  char caliAction[24];
  char caliReason[32];
  float caliBed, caliBelow;
  uint32_t lastOkAt;       // last successful status poll
  uint32_t lastClearOkAt;  // last clear-plate Bambuddy accepted (or had nothing to clear)
  uint32_t fails;
};
struct Diag {
  char lastError[320];
  uint32_t lastErrorAt;     // millis() of lastError
  int8_t lastErrorStation;  // the button it belongs to
  bool lastErrorIsStatus;   // a status poll failed (else a clear-plate)
  char lastClear[320];
  uint32_t polls;
  uint32_t errors;
  uint32_t lastOkAt;
  uint8_t caliPlan;         // CaliPlanState: can planned calibrations be read?
  char caliError[256];
  StationDiag st[STATION_COUNT];
};
static Diag diag = {};

// After a press a printer is followed closely for a while, so the job start
// (or whatever happens instead) reaches the LED quickly. Worker task only.
struct Follow {
  bool fast = false;       // poll this printer more often …
  uint32_t fastStart = 0;  // … since then (a start time, so no wrap-around trap)
  uint32_t lastFast = 0;
};
static Follow follow[STATION_COUNT];
static const uint32_t FAST_FOLLOW_MS = 90000;  // after a press, watch that printer closely …
static const uint32_t FAST_POLL_MS = 2000;     // … at least this often (worst case, both printers
                                               // at the 1.5 s minimum interval: 80 reads/min)

// Cut on a character boundary: the texts carry umlauts and arrows, and half
// a UTF-8 sequence shows up as garbage on the page.
static void copyUtf8(char *dst, size_t n, const char *src) {
  size_t len = strlen(src);
  if (len >= n) {
    len = n - 1;
    while (len > 0 && ((uint8_t)src[len] & 0xC0) == 0x80) len--;
  }
  memcpy(dst, src, len);
  dst[len] = 0;
}

static void lockedCopy(char *dst, size_t n, const String &s) {
  xSemaphoreTake(mux, portMAX_DELAY);
  copyUtf8(dst, n, s.c_str());
  xSemaphoreGive(mux);
}

// UI-triggered Bambuddy calls run on the worker as jobs so the web server,
// buttons and captive portal never block for the duration of an HTTP call.
enum JobKind : uint8_t { JOB_NONE = 0, JOB_PRINTERS, JOB_TESTCLEAR };
struct Job {
  volatile uint8_t kind = JOB_NONE;
  volatile bool done = false;
  uint32_t id = 0;
  int station = 0;
  String host, key;
  ApiResult result;
  String printersJson;
  KeyCheck keyCheck;  // printer test: what Bambuddy says about the key
  bool saved = false; // printer test: address and key were stored
};
static Job job;
static uint32_t jobSeq = 0;

static const char *stationName(int i) { return i == 0 ? "A" : "B"; }

// ------------------------------------------------------------- worker thread

// The "last error" row: remember when and for which button, so the page can
// show its age and mark it as over once that button gets answers again.
static void noteError(int station, const String &s, bool statusPoll) {
  xSemaphoreTake(mux, portMAX_DELAY);
  copyUtf8(diag.lastError, sizeof(diag.lastError), s.c_str());
  diag.lastErrorAt = millis();
  diag.lastErrorStation = station;
  diag.lastErrorIsStatus = statusPoll;
  xSemaphoreGive(mux);
}

static void recordClear(int idx, const ApiResult &r) {
  String s = String(tr("Knopf ", "Button ")) + stationName(idx) + ": ";
  if (r.ok) s += "OK, HTTP " + String(r.status) + tr(" nach ", " after ") + String(r.ms) + " ms";
  else if (r.notAwaiting) s += String(tr("nichts zu räumen (HTTP 400) nach ", "nothing to clear (HTTP 400) after ")) + String(r.ms) + " ms";
  else s += String(tr("FEHLER nach ", "FAILED after ")) + String(r.ms) + " ms: " + r.error;
  lockedCopy(diag.lastClear, sizeof(diag.lastClear), s);
  if (r.ok || r.notAwaiting) diag.st[idx].lastClearOkAt = millis();
  else noteError(idx, s, false);
  // One write, not println()'s two: an Improv packet from the loop task must
  // never land between a log line and its newline (the host frames on newlines).
  Serial.printf("[bambuddy] %s\n", s.c_str());
}

// ------------------------------------------------- printer status -> LED
//
// The worker keeps what Bambuddy last said about each printer here and turns
// it into the LED's mode with decideLed() (LedLogic.h). Worker task only.
struct View {
  int printerId = 0;       // the printer all of this is about
  bool valid = false;      // Bambuddy has answered for it since the link came up …
  bool lost = false;       // … but not to the last few polls
  bool connected = false;
  bool working = false;
  uint32_t turnedAt = 0;   // when "working" last changed
  bool gate = false;       // Bambuddy waits for "plate cleared"
  bool caliJob = false;    // the job is a calibration of the printer's own
  CaliLine cali;           // what Bambuddy has planned for it
  int runId = 0;           // the run seen running …
  uint32_t runSeenAt = 0;  // … since then
};
static View view[STATION_COUNT];

// Bambuddy's planned calibrations, read for both printers with one call.
struct CaliRead {
  bool tried = false;
  uint32_t triedAt = 0;
  uint32_t okAt = 0;
  uint8_t state = CP_UNKNOWN;
};
static CaliRead caliRead;
static volatile bool caliRestart = false;  // set when address or key change: ask afresh
static bool pollingOff = false;  // Bambuddy polling deliberately switched off

static const uint32_t CALI_NEAR_MS = 5000;      // while a plate waits or a calibration is near …
static const uint32_t CALI_FAR_MS = 30000;      // … and otherwise
static const uint32_t CALI_ERROR_MS = 15000;    // after a failed read: a press must not wait behind retries
static const uint32_t CALI_ABSENT_MS = 600000;  // this Bambuddy has none, or the key may not see them
static const uint32_t CALI_KEEP_MS = 120000;    // no newer answer: how long the last one still counts
static const uint32_t CALI_FRESH_MS = 90000;    // a just started run counts before its job name arrives
static const uint32_t CALI_END_MS = 30000;      // a run may still be listed this long after its job ended

static LedMode applyLed(int i) {
  Station &st = stations[i];
  View &v = view[i];
  LedInput in;
  in.assigned = st.active;
  in.showCali = settings.caliMode > 0;
  if (!pollingOff) {
    in.link = v.valid && !v.lost && v.printerId == st.printerId;
    in.connected = v.connected;
    in.working = v.working;
    in.gate = v.gate;
    in.caliJob = v.caliJob;
    in.plan.pending = v.cali.pending;
    in.plan.blocked = v.cali.next.reason == "already_drying";
    in.plan.running = v.cali.running;
    in.plan.fresh = v.cali.running && millis() - v.runSeenAt < CALI_FRESH_MS;
    if (v.cali.running && !in.plan.fresh && !v.working && millis() - v.turnedAt >= CALI_END_MS) {
      // Long since over: Bambuddy missed the end (restarted meanwhile) and
      // lists the run for hours. It starts nothing else until it notices.
      in.plan.running = false;
      in.plan.blocked = true;
    }
  } else {
    in.link = true;  // nothing is known and nothing is wrong: plain idle LED
  }
  LedMode m = decideLed(in);
  if (m != st.mode) {
    static const char *const names[] = {"aus", "keine Verbindung", "Kalibrierung", "Platte -> Kalibrierung",
                                        "Platte -> Druck", "Ruhe"};
    Serial.printf("[led] Knopf %s: %s\n", stationName(i), names[m]);
    st.mode = m;
  }
  return m;
}

// The calibration that concerns the printer now, for the status page.
static void publishCali(int i) {
  const View &v = view[i];
  bool next = v.cali.pending && (!v.cali.running || (v.gate && !v.working));
  const CaliRun &c = next ? v.cali.next : v.cali.now;
  bool any = next || v.cali.running;
  StationDiag &d = diag.st[i];
  xSemaphoreTake(mux, portMAX_DELAY);
  d.caliPending = next;
  copyUtf8(d.caliName, sizeof(d.caliName), any ? (c.name.length() ? c.name.c_str() : "?") : "");
  copyUtf8(d.caliAction, sizeof(d.caliAction), any ? c.action.c_str() : "");
  copyUtf8(d.caliReason, sizeof(d.caliReason), any ? c.reason.c_str() : "");
  d.caliBed = c.bed;
  d.caliBelow = c.below;
  xSemaphoreGive(mux);
}

static void dropCali() {
  for (int i = 0; i < STATION_COUNT; i++) {
    view[i].cali = CaliLine();
    view[i].runId = 0;
    publishCali(i);
  }
}

static void readCalibrations() {
  int ids[STATION_COUNT];
  CaliLine line[STATION_COUNT];
  for (int i = 0; i < STATION_COUNT; i++) ids[i] = stations[i].active ? view[i].printerId : 0;
  ApiResult r = bambuddy.getCalibrations(ids, STATION_COUNT, line);
  hbWorker = millis();
  uint8_t was = caliRead.state;
  caliRead.tried = true;
  caliRead.triedAt = millis();
  if (r.ok) {
    caliRead.state = CP_OK;
    caliRead.okAt = millis();
    for (int i = 0; i < STATION_COUNT; i++) {
      View &v = view[i];
      v.cali = line[i];
      int run = line[i].running ? line[i].now.id : 0;
      if (run != v.runId) {
        v.runId = run;
        v.runSeenAt = millis();
      }
      publishCali(i);
    }
  } else {
    if (r.status == 429) {
      backoffAt = millis();
      backoff = true;
    }
    caliRead.state = (r.status == 404 || r.status == 405) ? CP_MISSING
                     : (r.status == 401 || r.status == 403) ? CP_DENIED : CP_ERROR;
    // None to be had: the plain release blink. One failed read changes
    // nothing; stepCalibrations() drops an answer that gets too old.
    if (caliRead.state != CP_ERROR) dropCali();
  }
  if (caliRead.state != was)
    Serial.printf("[wartung] Kalibrierplan: %s\n", r.ok ? "lesbar" : r.error.c_str());
  xSemaphoreTake(mux, portMAX_DELAY);
  diag.caliPlan = caliRead.state;
  copyUtf8(diag.caliError, sizeof(diag.caliError), r.ok ? "" : r.error.c_str());
  xSemaphoreGive(mux);
}

static bool caliReadable() {
  return settings.caliMode > 0 && caliRead.state != CP_MISSING && caliRead.state != CP_DENIED;
}

static bool pressWaiting() {
  for (int i = 0; i < STATION_COUNT; i++)
    if (pressAt[i]) return true;
  return false;
}

// Keep the planned calibrations current: often while they can matter to the
// next press, now and then otherwise. Runs on every worker pass.
static void stepCalibrations(bool throttled) {
  if (settings.caliMode == 0 || caliRestart) {
    caliRestart = false;
    if (caliRead.tried) {
      caliRead = CaliRead();
      dropCali();
      lockedCopy(diag.caliError, sizeof(diag.caliError), "");
      diag.caliPlan = CP_UNKNOWN;
    }
    if (settings.caliMode == 0) return;
  }
  bool known = false;
  for (int i = 0; i < STATION_COUNT; i++) known = known || view[i].cali.pending || view[i].cali.running;
  if (known && millis() - caliRead.okAt >= CALI_KEEP_MS) dropCali();
  if (throttled || pressWaiting()) return;
  bool any = false, near = false;
  for (int i = 0; i < STATION_COUNT; i++) {
    const View &v = view[i];
    if (!stations[i].active || !v.valid) continue;
    any = true;
    if (follow[i].fast || (!v.working && (v.gate || v.cali.pending || v.cali.running))) near = true;
  }
  if (!any) return;
  uint32_t every = !caliReadable() ? CALI_ABSENT_MS
                   : caliRead.state == CP_ERROR ? CALI_ERROR_MS : (near ? CALI_NEAR_MS : CALI_FAR_MS);
  if (!caliRead.tried || millis() - caliRead.triedAt >= every) readCalibrations();
}

static bool fastActive(const Follow &f) {
  return f.fast && millis() - f.fastStart < FAST_FOLLOW_MS;
}

// The plate was just released: show at once what follows (a planned
// calibration comes by itself now), and watch that printer closely for a while.
static void onCleared(int i) {
  view[i].gate = false;
  applyLed(i);
  Follow &f = follow[i];
  f.fast = true;
  f.fastStart = millis();
  f.lastFast = 0;
}

static void pollStation(int i) {
  Station &st = stations[i];
  View &v = view[i];
  int id = v.printerId;
  PrinterStatus ps;
  ApiResult r = bambuddy.getStatus(id, ps);
  hbWorker = millis();
  if (st.printerId != id) return;  // the button got another printer meanwhile
  diag.polls++;
  if (r.ok && ps.valid) {
    // Bambuddy keeps the last state, job and light of a printer that dropped
    // off MQTT; only a connected printer's count. The gate is Bambuddy's own
    // and stands either way (with Auto Off the printer is off by then).
    bool working = ps.connected && stateIsWorking(ps.state.c_str());
    bool turned = !v.valid || v.gate != ps.awaitingPlateClear || v.working != working;
    if (!v.valid || v.working != working) v.turnedAt = millis();
    v.valid = true;
    v.lost = false;
    v.connected = ps.connected;
    v.working = working;
    v.gate = ps.awaitingPlateClear;
    v.caliJob = working && isCalibrationJob(ps.gcodeFile.c_str(), ps.subtaskName.c_str());
    st.chamberLight = ps.connected && ps.chamberLight;
    st.online = ps.connected;
    diag.st[i].fails = 0;
    diag.st[i].lastOkAt = millis();
    diag.lastOkAt = millis();
    lockedCopy(diag.st[i].state, sizeof(diag.st[i].state), ps.state);
    lockedCopy(diag.st[i].lastError, sizeof(diag.st[i].lastError), "");
    lockedCopy(diag.st[i].stage, sizeof(diag.st[i].stage),
               (working && ps.stgCur >= 0 && ps.stgCur < 255) ? ps.stgName : String(""));
    // The job's name as the printer reports it, for the status page: tells a
    // print from a calibration run, and names a calibration this board does
    // not recognise yet.
    String job = ps.subtaskName.length() ? ps.subtaskName : ps.gcodeFile;
    lockedCopy(diag.st[i].job, sizeof(diag.st[i].job), working ? job : String(""));
    diag.st[i].working = working;
    // A job ended or a plate came up for release: ask what comes next before
    // the LED says anything, so it never starts out with the wrong pattern.
    if (turned && caliReadable() && !throttledNow() && !pressWaiting()) readCalibrations();
    publishCali(i);
  } else {
    diag.errors++;
    diag.st[i].fails++;
    if (r.status == 429) {
      backoffAt = millis();
      backoff = true;
    }
    lockedCopy(diag.st[i].lastError, sizeof(diag.st[i].lastError), r.error);
    noteError(i, String(tr("Status Knopf ", "Status button ")) + stationName(i) + ": " + r.error, true);
    if (diag.st[i].fails >= 3) v.lost = true;
    Serial.printf("[bambuddy] Status Knopf %s: %s\n", stationName(i), r.error.c_str());
  }
  applyLed(i);
}

static void runJob() {
  uint8_t kind = job.kind;  // read once: the loop task may be re-arming the job
  if (kind == JOB_NONE) return;
  if (kind == JOB_PRINTERS) {
    JsonDocument list;
    ApiResult r = bambuddy.getPrinters(list, job.host, job.key);
    String out = "[]";
    if (r.ok) {
      JsonArray src;
      if (list.is<JsonArray>()) src = list.as<JsonArray>();
      else if (list["printers"].is<JsonArray>()) src = list["printers"].as<JsonArray>();
      else if (list["results"].is<JsonArray>()) src = list["results"].as<JsonArray>();
      else if (list["items"].is<JsonArray>()) src = list["items"].as<JsonArray>();
      JsonDocument arr;
      JsonArray a = arr.to<JsonArray>();
      for (JsonVariant p : src) {
        JsonObject o = a.add<JsonObject>();
        o["id"] = p["id"].as<int>();
        const char *name = p["friendly_name"].as<const char *>();
        if (!name) name = p["name"].as<const char *>();
        if (!name) name = p["display_name"].as<const char *>();
        o["name"] = name ? name : tr("Drucker", "Printer");
      }
      out = "";
      serializeJson(arr, out);
    }
    KeyCheck kc;
    bool saved = false;
    if (r.ok) {
      // Which rights does this key really have? (Bambuddy's own answer.)
      bambuddy.checkKey(job.host, job.key, kc);
      if (kc.checked && !kc.valid) {
        // The list worked but Bambuddy does not know the key: either its login
        // is off (then no key is checked), or the check failed for a moment.
        // Ask instead of guessing; when unsure, say nothing about the key.
        bool enabled = true;
        ApiResult a = bambuddy.authEnabled(job.host, job.key, enabled);
        if (a.ok && !enabled) kc.authOff = true;
        else kc.checked = false;
      }
      // Address and key just worked: store them right away, so "tested but
      // never saved" cannot leave the board polling with an old key.
      settings.lock();
      if (settings.host != job.host || settings.apiKey != job.key) {
        settings.host = job.host;
        settings.apiKey = job.key;
        settings.save();
        saved = true;
      }
      settings.unlock();
      if (saved) caliRestart = true;
      if (saved) Serial.println("[bambuddy] Getestete Adresse und Key gespeichert");
    }
    xSemaphoreTake(mux, portMAX_DELAY);
    job.result = r;
    job.printersJson = out;
    job.key = "";  // the secret is not needed any more
    job.keyCheck = kc;
    job.saved = saved;
    xSemaphoreGive(mux);
    job.done = true;
  } else if (kind == JOB_TESTCLEAR) {
    Station &st = stations[job.station];
    st.busy = true;
    ApiResult r = bambuddy.clearPlate(st.printerId);
    recordClear(job.station, r);
    if (r.ok) onCleared(job.station);
    st.feedback(r.ok);
    st.busy = false;
    xSemaphoreTake(mux, portMAX_DELAY);
    job.result = r;
    xSemaphoreGive(mux);
    job.done = true;
  }
}

// A stalled task must never mean "dead until power-cycled".
static void watchdogTask(void *) {
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(5000));
    uint32_t now = millis();
    // The worker may legitimately block for a while on slow Bambuddy calls,
    // so it gets a much longer leash than the main loop.
    bool loopStalled = (now - hbLoop) > 120000;
    bool workerStalled = (now - hbWorker) > 240000;
    if (loopStalled || workerStalled) {
      Serial.printf("WATCHDOG: %s hängt -> Neustart\n",
                    loopStalled ? "Hauptschleife" : "Bambuddy-Task");
      Serial.flush();
      delay(200);
      ESP.restart();
    }
  }
}

static void workerTask(void *) {
  uint32_t lastPoll = 0;
  bool pollNow = true;  // don't wait for the interval (a flag: "lastPoll = 0" did nothing right after boot)
  for (;;) {
    hbWorker = millis();
    if (job.kind != JOB_NONE && !job.done) runJob();

    bool link = net.staConnected();
    settings.lock();
    bool configured = settings.hasApi();
    bool enabled = settings.apiEnabled;
    uint32_t interval = settings.pollIntervalMs;
    settings.unlock();
    bool canTalk = link && configured && enabled;
    pollingOff = configured && !enabled;
    for (int i = 0; i < STATION_COUNT; i++) {
      // Another printer on this button, or no link: what was known is void.
      // The LED shows "no link" until Bambuddy has answered for the printer.
      if (view[i].printerId == stations[i].printerId && (canTalk || !view[i].valid)) continue;
      view[i] = View();
      view[i].printerId = stations[i].printerId;
      stations[i].chamberLight = false;
      publishCali(i);
      follow[i].fast = false;
      pollNow = true;
    }

    // Button presses first — that is what someone is standing there waiting for.
    for (int i = 0; i < STATION_COUNT; i++) {
      uint32_t at = pressAt[i];
      if (!at) continue;
      pressAt[i] = 0;
      Station &st = stations[i];
      if (!st.active) continue;
      if (millis() - at > PRESS_MAX_AGE_MS) {
        st.feedback(false);
        ApiResult r;
        r.ms = millis() - at;
        r.error = String(tr("Tastendruck verworfen: Bambuddy-Task war ", "press dropped: the Bambuddy task was busy for ")) +
                  String(r.ms / 1000) + tr(" s blockiert", " s");
        recordClear(i, r);
        continue;
      }
      if (!canTalk) {
        st.feedback(false);
        ApiResult r;
        r.error = !link ? tr("kein WLAN", "no Wi-Fi")
                        : (!configured ? tr("Bambuddy nicht konfiguriert", "Bambuddy not configured")
                                       : tr("Bambuddy-Abfrage abgeschaltet", "Bambuddy polling switched off"));
        recordClear(i, r);
        continue;
      }
      st.busy = true;
      ApiResult r = bambuddy.clearPlate(st.printerId);
      hbWorker = millis();
      recordClear(i, r);
      if (r.ok) onCleared(i);
      st.feedback(r.ok);  // before busy ends, so nothing flashes in between
      st.busy = false;
      pollNow = true;  // so the LED reflects reality
    }

    if (canTalk) {
      // Right after a press a printer is followed every 2 s (or the shorter
      // configured interval) for 90 s, so the job start and a calibration
      // reach the LED quickly. Not while Bambuddy throttles us: then it goes
      // back to the regular, backed-off poll. Settled before the regular poll,
      // so that one never skips a printer the fast follow will not serve.
      bool throttled = throttledNow();
      for (int i = 0; i < STATION_COUNT; i++) {
        Follow &f = follow[i];
        if (f.fast && (!stations[i].active || throttled || !fastActive(f))) f.fast = false;
      }

      uint32_t iv = interval;
      if (throttled && iv < 15000) iv = 15000;
      if (pollNow || millis() - lastPoll >= iv) {
        pollNow = false;
        lastPoll = millis();
        for (int i = 0; i < STATION_COUNT; i++) {
          if (!stations[i].active) continue;
          if (follow[i].fast) continue;  // polled by the fast follow below
          if (pressWaiting()) break;  // serve it first; it triggers a new poll
          pollStation(i);
        }
      }
      uint32_t fastIv = interval < FAST_POLL_MS ? interval : FAST_POLL_MS;
      for (int i = 0; i < STATION_COUNT; i++) {
        Follow &f = follow[i];
        if (!f.fast) continue;
        if (pressWaiting()) break;
        if (millis() - f.lastFast >= fastIv) {
          f.lastFast = millis();
          pollStation(i);
        }
      }
      stepCalibrations(throttled);
    }
    for (int i = 0; i < STATION_COUNT; i++) applyLed(i);
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

// ------------------------------------------------------------- web endpoints

static void sendJson(JsonDocument &doc, int code = 200) {
  String out;
  serializeJson(doc, out);
  server.sendHeader("Cache-Control", "no-store");
  server.send(code, "application/json", out);
}

static void sendError(const String &msg, int code = 400) {
  JsonDocument out;
  out["ok"] = false;
  out["error"] = msg;
  sendJson(out, code);
}

static bool bodyJson(JsonDocument &doc) {
  if (!server.hasArg("plain")) return false;
  return deserializeJson(doc, server.arg("plain")) == DeserializationError::Ok;
}

static void scheduleReboot(uint32_t inMs) {
  uint32_t t = millis() + inMs;
  rebootAt = t ? t : 1;
}

// Did this request arrive over the setup network? Decided by the interface it
// came in on, so a home LAN that happens to use 192.168.4.x is not affected.
static bool fromAp() {
  return net.apActive() && server.client().localIP() == net.apIp();
}

// Captive portal: a phone on the setup network probing some other host name
// (connectivitycheck.gstatic.com, captive.apple.com, msftconnecttest.com …)
// is redirected to the portal address, which makes the OS pop the page up.
static bool captiveRedirect() {
  if (!fromAp()) return false;
  String host = server.hostHeader();
  String ap = net.apIp().toString();
  if (host == ap || host == ap + ":80") return false;
  server.sendHeader("Location", "http://" + ap + "/", true);
  server.sendHeader("Cache-Control", "no-store");
  server.send(302, "text/plain", "");
  return true;
}

static void sendPage() {
  server.sendHeader("Cache-Control", "no-store");
  server.send_P(200, "text/html", PAGE_HTML);
}

static void handleRoot() {
  if (captiveRedirect()) return;
  sendPage();
}

static void handleNotFound() {
  if (captiveRedirect()) return;
  if (fromAp()) {
    sendPage();  // anything a captive-portal browser asks for shows the page
    return;
  }
  server.send(404, "text/plain", "Not found");
}

static void handleStatus() {
  JsonDocument doc;
  doc["version"] = FW_VERSION;
  doc["uptime"] = millis() / 1000;
  doc["heap"] = ESP.getFreeHeap();
  JsonObject n = doc["net"].to<JsonObject>();
  net.fillStatus(n);
  JsonObject up = doc["update"].to<JsonObject>();
  onlineUpdate.fillStatus(up);
  settings.lock();
  doc["host"] = settings.host;
  doc["hasKey"] = settings.apiKey.length() > 0;
  // The first 8 characters are what Bambuddy itself lists for each key, so
  // the stored key can be matched against Settings → API Keys.
  doc["keyPrefix"] = settings.apiKey.substring(0, 8);
  doc["apiEnabled"] = settings.apiEnabled;
  doc["pollMs"] = settings.pollIntervalMs;
  doc["idleLed"] = settings.idleLed;
  doc["apPassSet"] = settings.apPass.length() > 0;
  doc["lang"] = settings.lang;
  doc["caliMode"] = settings.caliMode;
  settings.unlock();
  doc["polls"] = diag.polls;
  doc["errors"] = diag.errors;
  doc["lastOkAgo"] = diag.lastOkAt ? (int)((millis() - diag.lastOkAt) / 1000) : -1;
  xSemaphoreTake(mux, portMAX_DELAY);
  doc["lastError"] = String(diag.lastError);
  if (diag.lastError[0]) {
    uint32_t now = millis();
    uint32_t errAge = now - diag.lastErrorAt;
    doc["lastErrorAgo"] = errAge / 1000;
    // Over once that button got an answer after the error (ages compared,
    // not timestamps, so nothing flips after 24.8 days).
    int s = diag.lastErrorStation;
    // A failed press is only over when a later press went through, not when
    // the status polls work (they need a different right).
    bool over = false;
    if (s >= 0 && s < STATION_COUNT) {
      uint32_t ok = diag.lastErrorIsStatus ? diag.st[s].lastOkAt : diag.st[s].lastClearOkAt;
      over = ok && (now - ok) < errAge;
    }
    doc["lastErrorOver"] = over;
  }
  doc["lastClear"] = String(diag.lastClear);
  doc["caliPlan"] = diag.caliPlan;
  if (diag.caliError[0]) doc["caliError"] = String(diag.caliError);
  JsonArray arr = doc["stations"].to<JsonArray>();
  for (int i = 0; i < STATION_COUNT; i++) {
    JsonObject o = arr.add<JsonObject>();
    o["printerId"] = stations[i].printerId;
    // What the LED shows (LedMode). Every other word about the printer on
    // the page follows from it, so page and LED always agree.
    uint8_t m = stations[i].mode;
    o["led"] = m;
    o["awaiting"] = m == LED_AWAIT || m == LED_CALI_NEXT;
    o["light"] = (bool)stations[i].chamberLight;
    o["online"] = (bool)stations[i].online;
    o["noLink"] = m == LED_NOLINK;
    o["working"] = diag.st[i].working;
    o["state"] = String(diag.st[i].state);
    o["error"] = String(diag.st[i].lastError);
    o["fails"] = diag.st[i].fails;
    o["okAgo"] = diag.st[i].lastOkAt ? (int)((millis() - diag.st[i].lastOkAt) / 1000) : -1;
    o["stage"] = String(diag.st[i].stage);
    o["job"] = String(diag.st[i].job);
    if (diag.st[i].caliName[0]) {
      JsonObject c = o["cali"].to<JsonObject>();
      c["name"] = String(diag.st[i].caliName);
      c["action"] = String(diag.st[i].caliAction);
      c["pending"] = diag.st[i].caliPending;
      c["reason"] = String(diag.st[i].caliReason);
      if (diag.st[i].caliBed >= 0) c["bed"] = diag.st[i].caliBed;
      if (diag.st[i].caliBelow >= 0) c["below"] = diag.st[i].caliBelow;
    }
  }
  xSemaphoreGive(mux);
  sendJson(doc);
}

static void handleWifiState() {
  JsonDocument doc;
  JsonObject n = doc.to<JsonObject>();
  net.fillStatus(n);
  n["lang"] = settings.lang;
  sendJson(doc);
}

static void handleScan() {
  bool fresh = server.hasArg("fresh");
  if (fresh || (!net.hasScan() && !net.scanning())) net.startScan();
  JsonDocument doc;
  doc["scanning"] = net.scanning();
  doc["failed"] = net.scanFailed() && !net.scanning();
  doc["testing"] = net.testing();
  JsonArray arr = doc["networks"].to<JsonArray>();
  if (!net.scanning()) net.fillScan(arr);
  sendJson(doc);
}

// Reads ssid/pass/hostname/seq from the body, validates, applies the hostname.
static bool readWifiBody(String &ssid, String &pass, uint32_t &seq) {
  JsonDocument in;
  if (!bodyJson(in)) {
    sendError(tr("Ungültige Anfrage", "Invalid request"));
    return false;
  }
  ssid = in["ssid"] | "";
  ssid.trim();
  pass = in["pass"] | "";
  seq = in["seq"] | 0;
  String hn = in["hostname"] | "";
  if (ssid.length() == 0) {
    sendError(tr("Kein WLAN-Name angegeben", "No network name given"));
    return false;
  }
  if (ssid.length() > 32) {
    sendError(tr("WLAN-Name zu lang (max. 32 Zeichen)", "Network name too long (max. 32 characters)"));
    return false;
  }
  bool renamed = false;
  settings.lock();
  // Same network, empty password field: keep the stored password.
  if (pass.length() == 0 && ssid == settings.wifiSsid) pass = settings.wifiPass;
  if (hn.length()) {
    String clean = Settings::cleanHostname(hn);
    if (clean != settings.hostname) {
      settings.hostname = clean;
      settings.save();
      renamed = true;
    }
  }
  settings.unlock();
  if (renamed) net.applyHostname();
  if (pass.length() > 0 && pass.length() < 8) {
    sendError(tr("Das WLAN-Passwort hat mindestens 8 Zeichen (leer lassen = offenes Netz)",
                 "A Wi-Fi password has at least 8 characters (leave empty for an open network)"));
    return false;
  }
  if (pass.length() > 63) {
    sendError(tr("WLAN-Passwort zu lang (max. 63 Zeichen)", "Wi-Fi password too long (max. 63 characters)"));
    return false;
  }
  return true;
}

static void handleWifiConnect() {
  String ssid, pass;
  uint32_t seq;
  if (!readWifiBody(ssid, pass, seq)) return;
  if (!net.startTest(ssid, pass, seq)) {
    sendError(tr("Es läuft bereits ein Verbindungsversuch — bitte warten",
                 "A connection attempt is already running — please wait"));
    return;
  }
  JsonDocument out;
  out["ok"] = true;
  out["seq"] = seq;
  sendJson(out);
}

static void handleWifiSave() {
  String ssid, pass;
  uint32_t seq;
  if (!readWifiBody(ssid, pass, seq)) return;
  settings.lock();
  settings.wifiSsid = ssid;
  settings.wifiPass = pass;
  settings.save();
  settings.unlock();
  JsonDocument out;
  out["ok"] = true;
  sendJson(out);
  scheduleReboot(800);
}

static void handleWifiFinish() {
  if (net.apActive() && (!net.staConnected() || net.testing())) {
    sendError(tr("Das Setup-Netz schließt erst, wenn die WLAN-Verbindung steht",
                 "The setup network only closes once the Wi-Fi connection is up"));
    return;
  }
  JsonDocument out;
  out["ok"] = true;
  sendJson(out);
  net.closePortalSoon(600);  // after this reply has left the board
}

static void handleWifiPortal() {
  net.openPortal(10UL * 60UL * 1000UL);
  JsonDocument out;
  out["ok"] = true;
  out["apSsid"] = AP_SSID;
  sendJson(out);
}

static void handleWifiForget() {
  net.forgetWifi();
  JsonDocument out;
  out["ok"] = true;
  sendJson(out);
  scheduleReboot(800);
}

// A pasted key often brings a space or line break along; Bambuddy then
// rejects it with 401 although it looks right. Trim it, and refuse anything
// with whitespace or control characters inside.
static bool cleanKey(String &k, String &err) {
  k.trim();
  for (size_t i = 0; i < k.length(); i++) {
    uint8_t c = (uint8_t)k[i];
    if (c <= 0x20 || c >= 0x7F) {
      err = tr("Der API-Key enthält Leer- oder Sonderzeichen. Bitte nur den Key aus Bambuddy einfügen (beginnt mit bb_).",
               "The API key contains spaces or special characters. Paste only the key from Bambuddy (starts with bb_).");
      return false;
    }
  }
  return true;
}

static bool startJob(uint8_t kind, int station, const String &host, const String &key, uint32_t &idOut) {
  if (job.kind != JOB_NONE && !job.done) return false;
  job.kind = JOB_NONE;
  job.done = false;
  job.station = station;
  job.host = host;
  job.key = key;
  job.keyCheck = KeyCheck();
  job.saved = false;
  job.id = ++jobSeq;
  idOut = job.id;
  job.kind = kind;  // last: the worker picks it up from here
  return true;
}

static void handlePrinters() {
  JsonDocument in;
  String h, k;
  if (bodyJson(in)) {
    h = in["host"] | "";
    k = in["key"] | "";
  }
  h.trim();
  String keyErr;
  if (!cleanKey(k, keyErr)) {
    sendError(keyErr);
    return;
  }
  settings.lock();
  if (h.length() == 0) h = settings.host;
  if (k.length() == 0) k = settings.apiKey;
  settings.unlock();
  if (h.length() == 0 || k.length() == 0) {
    sendError(tr("Bitte Bambuddy-Adresse und API-Key eintragen", "Please enter the Bambuddy address and API key"));
    return;
  }
  if (h.startsWith("https://")) {
    sendError(tr("https wird nicht unterstützt — bitte die Adresse als IP:Port (http) angeben",
                 "https is not supported — please enter the address as IP:port (http)"));
    return;
  }
  if (!net.staConnected()) {
    sendError(tr("Kein WLAN — Bambuddy kann erst nach der WLAN-Verbindung erreicht werden",
                 "No Wi-Fi — Bambuddy can only be reached once the Wi-Fi connection is up"));
    return;
  }
  uint32_t id;
  if (!startJob(JOB_PRINTERS, 0, h, k, id)) {
    sendError(tr("Bitte warten — eine andere Anfrage läuft noch", "Please wait — another request is still running"));
    return;
  }
  JsonDocument out;
  out["ok"] = true;
  out["job"] = id;
  sendJson(out);
}

static void handleJob() {
  uint32_t id = server.hasArg("id") ? (uint32_t)server.arg("id").toInt() : 0;
  JsonDocument out;
  if (id != job.id || job.kind == JOB_NONE) {
    out["ok"] = false;
    out["error"] = tr("Unbekannte Anfrage", "Unknown request");
    sendJson(out);
    return;
  }
  if (!job.done) {
    out["pending"] = true;
    sendJson(out);
    return;
  }
  xSemaphoreTake(mux, portMAX_DELAY);
  out["ok"] = job.result.ok;
  out["status"] = job.result.status;
  out["ms"] = job.result.ms;
  out["error"] = job.result.error;
  out["notAwaiting"] = job.result.notAwaiting;
  if (job.kind == JOB_PRINTERS) {
    JsonDocument p;
    deserializeJson(p, job.printersJson);
    out["printers"] = p.as<JsonArray>();
    out["saved"] = job.saved;
    if (job.keyCheck.checked) {
      JsonObject k = out["key"].to<JsonObject>();
      k["valid"] = job.keyCheck.valid;
      k["authOff"] = job.keyCheck.authOff;
      k["read"] = job.keyCheck.canRead;
      k["clear"] = job.keyCheck.canClear;
      k["owner"] = job.keyCheck.owner;
    }
  } else {
    out["body"] = job.result.body;
  }
  xSemaphoreGive(mux);
  sendJson(out);
}

static void applyStations() {
  for (int i = 0; i < STATION_COUNT; i++) {
    // The worker sees the changed number and starts over for that button.
    stations[i].printerId = settings.stations[i].printerId;
    stations[i].active = settings.stations[i].printerId > 0;
    stations[i].idleMode = settings.idleLed;
  }
}

static void handleSave() {
  JsonDocument in;
  if (!bodyJson(in)) {
    sendError(tr("Ungültige Anfrage", "Invalid request"));
    return;
  }
  String h = in["host"] | "";
  h.trim();
  if (h.startsWith("https://")) {
    sendError(tr("https wird nicht unterstützt — bitte die Adresse als IP:Port (http) angeben",
                 "https is not supported — please enter the address as IP:port (http)"));
    return;
  }
  String k = in["key"] | "";
  String keyErr;
  if (!cleanKey(k, keyErr)) {
    sendError(keyErr);
    return;
  }
  String ap = in["apPass"] | "";
  if (!in["apPass"].isNull() && ap.length() > 0 && (ap.length() < 8 || ap.length() > 63)) {
    sendError(tr("Das Setup-Netz-Passwort hat 8 bis 63 Zeichen (leer = offenes Setup-Netz)",
                 "The setup network password has 8 to 63 characters (empty = open setup network)"));
    return;
  }
  int tx = in["txPower"] | -1;
  if (tx >= 0 && !Settings::validTxPower(tx)) {
    sendError(tr("Ungültige Sendeleistung", "Invalid transmit power"));
    return;
  }

  settings.lock();
  if (!in["host"].isNull()) settings.host = h;  // sent only when edited; empty clears it
  if (k.length()) settings.apiKey = k;
  if (!in["apiEnabled"].isNull()) settings.apiEnabled = in["apiEnabled"].as<bool>();
  if (!in["p0"].isNull()) settings.stations[0].printerId = in["p0"] | 0;
  if (!in["p1"].isNull()) settings.stations[1].printerId = in["p1"] | 0;
  if (!in["pollMs"].isNull()) {
    uint32_t p = in["pollMs"] | 3000;
    settings.pollIntervalMs = p < 1500 ? 1500 : (p > 60000 ? 60000 : p);
  }
  if (!in["idleLed"].isNull()) {
    int m = in["idleLed"] | 0;
    settings.idleLed = (m < 0 || m > IDLE_OFF) ? IDLE_FOLLOW_LIGHT : (uint8_t)m;
  }
  if (!in["lang"].isNull()) {
    int l = in["lang"] | 0;
    settings.lang = (l == LANG_EN) ? LANG_EN : LANG_DE;
  }
  if (!in["apTimeout"].isNull()) {
    int m = in["apTimeout"] | 15;
    settings.apTimeoutMin = (m < 0) ? 0 : (m > 120 ? 120 : (uint8_t)m);
  }
  if (!in["caliMode"].isNull()) {
    int m = in["caliMode"] | 1;
    settings.caliMode = m == 0 ? 0 : 1;
  }
  if (tx >= 0) settings.txPower = (int8_t)tx;
  if (!in["apPass"].isNull()) settings.apPass = ap;
  settings.save();
  settings.unlock();

  if (!in["host"].isNull() || k.length()) caliRestart = true;
  applyStations();
  net.applyTxPower();
  // Only settings that change how we talk to Bambuddy lift a 429 back-off;
  // a language toggle must not.
  if (!in["host"].isNull() || k.length() || !in["apiEnabled"].isNull() || !in["p0"].isNull() ||
      !in["p1"].isNull() || !in["pollMs"].isNull())
    backoff = false;
  JsonDocument out;
  out["ok"] = true;
  sendJson(out);
}

static int argIndex() {
  int i = server.hasArg("i") ? server.arg("i").toInt() : -1;
  return (i >= 0 && i < STATION_COUNT) ? i : -1;
}

static void handleIdentify() {
  int i = argIndex();
  if (i < 0) {
    sendError(tr("Ungültiger Knopf", "Invalid button"));
    return;
  }
  stations[i].identify(4000);
  JsonDocument out;
  out["ok"] = true;
  sendJson(out);
}

// Fires the exact same call a real button press makes, via the worker, and
// reports the raw result — this is what makes a failing clear-plate diagnosable.
static void handleTestClear() {
  int i = argIndex();
  if (i < 0) {
    sendError(tr("Ungültiger Knopf", "Invalid button"));
    return;
  }
  if (!stations[i].active) {
    sendError(tr("Diesem Knopf ist kein Drucker zugeordnet", "No printer is assigned to this button"));
    return;
  }
  if (!net.staConnected()) {
    sendError(tr("Kein WLAN", "No Wi-Fi"));
    return;
  }
  settings.lock();
  bool configured = settings.hasApi();
  settings.unlock();
  if (!configured) {
    sendError(tr("Bambuddy ist nicht konfiguriert", "Bambuddy is not configured"));
    return;
  }
  uint32_t id;
  if (!startJob(JOB_TESTCLEAR, i, "", "", id)) {
    sendError(tr("Bitte warten — eine andere Anfrage läuft noch", "Please wait — another request is still running"));
    return;
  }
  JsonDocument out;
  out["ok"] = true;
  out["job"] = id;
  sendJson(out);
}

static void handleUpdateState() {
  JsonDocument doc;
  JsonObject o = doc.to<JsonObject>();
  onlineUpdate.fillStatus(o);
  sendJson(doc);
}

static void handleUpdateCheck() {
  if (!net.staConnected()) {
    sendError(tr("Kein WLAN — ein Online-Update braucht die Heimnetz-Verbindung.",
                 "No Wi-Fi — an online update needs the home network connection."));
    return;
  }
  if (!onlineUpdate.startCheck()) {
    sendError(tr("Es läuft bereits eine Prüfung oder ein Update.", "A check or an update is already running."));
    return;
  }
  JsonDocument out;
  out["ok"] = true;
  sendJson(out);
}

static void handleUpdateInstall() {
  if (Update.isRunning()) {
    sendError(tr("Es läuft gerade ein Upload über den Browser.", "A browser upload is running right now."));
    return;
  }
  if (!onlineUpdate.startInstall()) {
    sendError(tr("Keine neuere Version bekannt — bitte zuerst nach Updates suchen.",
                 "No newer version known — please check for updates first."));
    return;
  }
  JsonDocument out;
  out["ok"] = true;
  sendJson(out);
}

static void handleReboot() {
  JsonDocument out;
  out["ok"] = true;
  sendJson(out);
  scheduleReboot(500);
}

static String otaError;
static bool otaOwned = false;  // this upload started Update and may end/abort it

static void handleOtaDone() {
  JsonDocument out;
  bool ok = otaError.length() == 0 && !Update.hasError();
  out["ok"] = ok;
  if (!ok) out["error"] = otaError.length() ? otaError : String(tr("Update fehlgeschlagen: ", "Update failed: ")) + Update.errorString();
  server.sendHeader("Connection", "close");
  sendJson(out);
  if (ok) scheduleReboot(800);
}

static void handleOtaUpload() {
  HTTPUpload &up = server.upload();
  hbLoop = millis();  // a slow upload must not look like a stalled loop
  if (up.status == UPLOAD_FILE_START) {
    otaError = "";
    otaOwned = false;
    if (onlineUpdate.running()) {
      otaError = tr("Es läuft gerade ein Online-Update.", "An online update is running right now.");
      return;
    }
    Serial.printf("OTA start: %s\n", up.filename.c_str());
    otaOwned = Update.begin(UPDATE_SIZE_UNKNOWN);
    if (!otaOwned)
      otaError = String(tr("Update kann nicht starten: ", "Update cannot start: ")) + Update.errorString();
  } else if (up.status == UPLOAD_FILE_WRITE) {
    if (otaError.length()) return;
    if (up.totalSize == 0 && up.currentSize > 0 && up.buf[0] != 0xE9) {
      otaError = tr("Das ist kein ESP32-Firmware-Image (firmware.bin erwartet)",
                    "This is not an ESP32 firmware image (firmware.bin expected)");
      if (otaOwned) Update.abort();
      otaOwned = false;
      return;
    }
    if (Update.write(up.buf, up.currentSize) != up.currentSize) {
      otaError = String(tr("Schreibfehler: ", "Write error: ")) + Update.errorString();
      if (otaOwned) Update.abort();
      otaOwned = false;
    }
  } else if (up.status == UPLOAD_FILE_END) {
    if (otaError.length()) return;
    if (up.totalSize < 262144) {
      otaError = tr("Datei zu klein für eine Firmware — bootloader.bin/partitions.bin gehören nicht hierher",
                    "File too small for a firmware — bootloader.bin/partitions.bin do not belong here");
      if (otaOwned) Update.abort();
      otaOwned = false;
      return;
    }
    if (Update.end(true)) Serial.printf("OTA fertig: %u Bytes\n", (unsigned)up.totalSize);
    else otaError = String(tr("Update unvollständig: ", "Update incomplete: ")) + Update.errorString();
    otaOwned = false;
  } else if (up.status == UPLOAD_FILE_ABORTED) {
    otaError = tr("Upload abgebrochen", "Upload aborted");
    if (otaOwned) Update.abort();  // never the online install running in another task
    otaOwned = false;
  }
}

static void setupRoutes() {
  server.on("/", HTTP_GET, handleRoot);
  server.on("/api/status", HTTP_GET, handleStatus);
  server.on("/api/scan", HTTP_GET, handleScan);
  server.on("/api/wifi/state", HTTP_GET, handleWifiState);
  server.on("/api/wifi/connect", HTTP_POST, handleWifiConnect);
  server.on("/api/wifi/save", HTTP_POST, handleWifiSave);
  server.on("/api/wifi/finish", HTTP_POST, handleWifiFinish);
  server.on("/api/wifi/portal", HTTP_POST, handleWifiPortal);
  server.on("/api/wifi/forget", HTTP_POST, handleWifiForget);
  server.on("/api/printers", HTTP_POST, handlePrinters);
  server.on("/api/job", HTTP_GET, handleJob);
  server.on("/api/save", HTTP_POST, handleSave);
  server.on("/api/identify", HTTP_POST, handleIdentify);
  server.on("/api/testclear", HTTP_POST, handleTestClear);
  server.on("/api/reboot", HTTP_POST, handleReboot);
  server.on("/api/update", HTTP_GET, handleUpdateState);
  server.on("/api/update/check", HTTP_POST, handleUpdateCheck);
  server.on("/api/update/install", HTTP_POST, handleUpdateInstall);
  server.on("/api/ota", HTTP_POST, handleOtaDone, handleOtaUpload);
  server.onNotFound(handleNotFound);
}

// -------------------------------------------------------------------- sketch

void setup() {
  Serial.begin(115200);
  delay(300);
  Serial.println("\nBambutton " FW_VERSION);

  mux = xSemaphoreCreateMutex();
  settings.load();

  for (int i = 0; i < STATION_COUNT; i++) {
    stations[i].begin(i, settings.stations[i].ledPin, settings.stations[i].buttonPin,
                      settings.stations[i].printerId);
    stations[i].idleMode = settings.idleLed;  // the LED shows "no link" until the first answer
  }

  // Holding button A during boot opens the setup network (the stored
  // network is still tried in the background).
  int high = 0;
  for (int i = 0; i < 6; i++) {
    if (digitalRead(settings.stations[0].buttonPin) == HIGH) high++;
    delay(15);
  }
  bool forceSetup = high >= 5;
  if (forceSetup) Serial.println("Config-Taste gehalten -> Setup-Netz");

  net.begin(forceSetup);

  setupRoutes();
  server.begin();
  improv.begin(Serial);  // Wi-Fi provisioning over USB from the flash page
  onlineUpdate.begin();

  hbLoop = hbWorker = millis();
  // 12 KB: the 8 KB original was tight once Bambuddy responses got parsed.
  xTaskCreate(workerTask, "bambuddy", 12288, nullptr, 1, nullptr);
  xTaskCreate(watchdogTask, "watchdog", 2560, nullptr, 3, nullptr);
}

void loop() {
  server.handleClient();
  net.loop();
  improv.loop();
  onlineUpdate.loop(net.staConnected());
  if (onlineUpdate.rebootDue()) scheduleReboot(2000);  // let the page see "done" first

  uint32_t now = millis();
  hbLoop = now;

  // Periodic health line: a falling heap points at a leak, a falling RSSI at
  // reception. Both are the usual suspects behind "it just disappears".
  static uint32_t lastLog = 0;
  if (now - lastLog > 30000) {
    lastLog = now;
    Serial.printf("[%lus] Heap %u B (min %u) | WLAN %s RSSI %d dBm (%s) | Setup-Netz %s (%d) | Abfragen %u, Fehler %u\n",
                  (unsigned long)(now / 1000), (unsigned)ESP.getFreeHeap(),
                  (unsigned)ESP.getMinFreeHeap(), net.staConnected() ? "ok" : "AUS",
                  net.rssi(), net.rssiText().c_str(), net.apActive() ? "an" : "aus",
                  net.apClients(), (unsigned)diag.polls, (unsigned)diag.errors);
  }

  for (int i = 0; i < STATION_COUNT; i++) {
    stations[i].pollButton();
    if (stations[i].consumePress()) pressAt[i] = now ? now : 1;
    if (stations[i].consumeLongPress()) {
      // Held for 5 s: open the setup network for 10 minutes and acknowledge
      // with the identify blink.
      Serial.printf("Knopf %s lange gedrueckt -> Setup-Netz\n", stationName(i));
      net.openPortal(10UL * 60UL * 1000UL);
      stations[i].identify(3000);
    }
    stations[i].updateLed(now);
  }

  if (rebootAt && (int32_t)(now - rebootAt) > 0) {
    Serial.println("Neustart");
    Serial.flush();
    ESP.restart();
  }
  delay(2);
}
