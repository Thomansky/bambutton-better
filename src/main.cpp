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

struct StationDiag {
  char lastError[160];
  char state[16];
  char stage[48];     // Bambuddy's name for the current stage, if any
  char caliWhat[128]; // what the next job calibrates ("Bett, Fluss · Job #12")
  uint32_t lastOkAt;
  uint32_t fails;
};
struct Diag {
  char lastError[200];
  char lastClear[200];
  char queueNote[160];  // why the calibration preview is unavailable, if it is
  uint32_t polls;
  uint32_t errors;
  uint32_t lastOkAt;
  StationDiag st[STATION_COUNT];
};
static Diag diag = {};

// Calibration tracking, touched only by the worker task.
struct CaliTrack {
  int printerId = -1;         // the printer this state belongs to
  uint32_t queueNext = 0;     // next next-job lookup is due at this millis()
  bool wasAwaiting = false;
  uint32_t releasedAt = 0;    // plate released with a calibration ahead
  bool seenActive = false;    // the printer has started working since then
  uint32_t plainSince = 0;    // RUNNING with stage 0 ("printing") since then, 0 = not
  uint32_t offlineSince = 0;  // Bambuddy reports the printer disconnected since then
  uint32_t oldPlanSig = 0;    // the finished job's plan, taken while the plate waited
  bool planKnown = false;     // the new job's own stage plan has been seen
  bool planHasCali = false;   // … and it contains a calibration
  bool fast = false;          // poll this printer more often …
  uint32_t fastStart = 0;     // … since then (a start time, so no wrap-around trap)
  uint32_t lastFast = 0;
};
static CaliTrack cali[STATION_COUNT];
static const uint32_t QUEUE_POLL_MS = 15000;
static const uint32_t QUEUE_DENIED_RETRY_MS = 300000;
static const uint32_t RELEASED_MAX_MS = 15UL * 60UL * 1000UL;       // no plan seen yet
static const uint32_t RELEASED_CALI_MAX_MS = 45UL * 60UL * 1000UL;  // plan says it calibrates
static const uint32_t RELEASED_DISPATCH_MS = 5UL * 60UL * 1000UL;   // nothing started after the release
static const uint32_t PLAIN_PRINT_MS = 8000;   // printing this long means the preparation is over
static const uint32_t OFFLINE_END_MS = 60000;  // printer gone from Bambuddy this long: stop guessing
static const uint32_t FAST_FOLLOW_MS = 90000;  // after a press, watch that printer closely …
static const uint32_t FAST_POLL_MS = 2000;     // … at least this often (worst case, both printers
                                               // at the 1.5 s minimum interval: 80 reads/min)

static void lockedCopy(char *dst, size_t n, const String &s) {
  xSemaphoreTake(mux, portMAX_DELAY);
  strncpy(dst, s.c_str(), n - 1);
  dst[n - 1] = 0;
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
};
static Job job;
static uint32_t jobSeq = 0;

static const char *stationName(int i) { return i == 0 ? "A" : "B"; }

// ------------------------------------------------------------- worker thread

static void recordClear(int idx, const ApiResult &r) {
  String s = String(tr("Knopf ", "Button ")) + stationName(idx) + ": ";
  if (r.ok) s += "OK, HTTP " + String(r.status) + tr(" nach ", " after ") + String(r.ms) + " ms";
  else if (r.notAwaiting) s += String(tr("nichts zu räumen (HTTP 400) nach ", "nothing to clear (HTTP 400) after ")) + String(r.ms) + " ms";
  else s += String(tr("FEHLER nach ", "FAILED after ")) + String(r.ms) + " ms: " + r.error;
  lockedCopy(diag.lastClear, sizeof(diag.lastClear), s);
  if (!r.ok && !r.notAwaiting) lockedCopy(diag.lastError, sizeof(diag.lastError), s);
  // One write, not println()'s two: an Improv packet from the loop task must
  // never land between a log line and its newline (the host frames on newlines).
  Serial.printf("[bambuddy] %s\n", s.c_str());
}

// Bambu stage numbers (Bambu Studio's DeviceManager table, as Bambuddy names
// them) that are calibrations rather than heating, homing, checks or pauses.
static bool isCalibrationStage(int s) {
  switch (s) {
    case 1:   // auto bed leveling
    case 3:   // vibration compensation
    case 8:   // calibrating dynamic flow
    case 12:  // calibrating micro lidar
    case 18:  // calibrating the micro lidar
    case 19:  // calibrating flow ratio
    case 25:  // motor noise cancellation
    case 31:  // motor noise showoff
    case 36:  // measuring motion precision (vision encoder)
    case 37:  // enhancing motion precision
    case 38:  // measure motion accuracy
    case 39:  // nozzle offset calibration
    case 40:  // high temperature auto bed leveling
    case 43:  // laser calibration
    case 46:  // calibrating BirdsEye camera
    case 47:  // auto bed leveling - phase 1
    case 48:  // auto bed leveling - phase 2
    case 51:  // printing calibration lines
    case 53:  // live view camera calibration
    case 56:  // cutting module offset calibration
    case 57:  // measuring surface
    case 60:  // calibrating camera offset
    case 61:  // calibrating blade holder position
    case 65:  // calibrating nozzle clumping detection
      return true;
    default:
      return false;
  }
}

// IDLE / FINISH / FAILED carry stale stage numbers on some firmware; only a
// working printer's stage means anything.
static bool printerWorking(const String &state) {
  return state.length() && state != "IDLE" && state != "FINISH" && state != "FAILED";
}

static bool planContains(const PrinterStatus &ps, int stage) {
  for (uint8_t k = 0; k < ps.planLen; k++)
    if (ps.plan[k] == stage) return true;
  return false;
}

static bool planCalibrates(const PrinterStatus &ps) {
  for (uint8_t k = 0; k < ps.planLen; k++)
    if (isCalibrationStage(ps.plan[k])) return true;
  return false;
}

// FNV-1a over the plan, to tell the new job's plan from the one the
// finished job left behind in Bambuddy.
static uint32_t planSig(const PrinterStatus &ps) {
  uint32_t h = 2166136261u ^ ps.planLen;
  for (uint8_t k = 0; k < ps.planLen; k++) h = (h ^ ps.plan[k]) * 16777619u;
  return h;
}

static bool fastActive(const CaliTrack &c) {
  return c.fast && millis() - c.fastStart < FAST_FOLLOW_MS;
}

static void endRelease(int i) {
  cali[i].releasedAt = 0;
  stations[i].caliReleased = false;
}

// The plate was just released. If the next start calibrates, the LED fades
// from now until that calibration is over.
static void onCleared(int i) {
  Station &st = stations[i];
  st.awaiting = false;
  CaliTrack &c = cali[i];
  // Whatever happens next (job start, calibration), see it quickly.
  c.fast = true;
  c.fastStart = millis();
  c.lastFast = 0;
  if (settings.caliMode > 0 && st.caliAhead) {
    c.releasedAt = millis() ? millis() : 1;
    c.seenActive = false;
    c.plainSince = 0;
    c.offlineSince = 0;
    c.planKnown = false;
    c.planHasCali = false;
    st.caliReleased = true;  // c.oldPlanSig keeps the snapshot from the waiting plate
  }
  st.caliAhead = false;
}

// What does the next job calibrate? Asked only while the plate waits, every
// 15 s per printer — well inside Bambuddy's 100 reads/min.
static void lookAhead(int i) {
  Station &st = stations[i];
  uint8_t mode = settings.caliMode;
  NextJob nj;
  ApiResult r = bambuddy.getNextJob(st.printerId, nj);
  if (!r.ok) {
    st.caliAhead = false;
    lockedCopy(diag.st[i].caliWhat, sizeof(diag.st[i].caliWhat), "");
    if (r.status == 401 || r.status == 403) {
      lockedCopy(diag.queueNote, sizeof(diag.queueNote),
                 tr("Der API-Key darf die Warteschlange nicht lesen; die Vorschau auf Kalibrierungen ist aus. "
                    "In Bambuddy beim Key das Recht zum Lesen der Warteschlange erlauben.",
                    "The API key may not read the queue, so the calibration preview is off. "
                    "Allow queue read access for the key in Bambuddy."));
      cali[i].queueNext = millis() + QUEUE_DENIED_RETRY_MS;  // ask again in 5 min, not every 15 s
    } else {
      lockedCopy(diag.queueNote, sizeof(diag.queueNote),
                 String(tr("Warteschlange nicht lesbar: ", "Queue not readable: ")) + r.error);
    }
    return;
  }
  lockedCopy(diag.queueNote, sizeof(diag.queueNote), "");
  String what;
  auto add = [&](const char *de, const char *en, const String &v, bool boolOn) {
    bool forced = v == "on" || boolOn;
    bool maybe = mode >= 2 && v == "auto";
    if (!forced && !maybe) return;
    if (what.length()) what += ", ";
    what += tr(de, en);
    if (!forced) what += " (auto)";
  };
  if (nj.found) {
    add("Bett", "bed", nj.bedLevelling, false);
    add("Fluss", "flow", nj.flowCali, false);
    add("Düsenversatz", "nozzle offset", nj.nozzleOffsetCali, false);
    if (mode >= 2 && nj.vibrationCali) add("Schwingung", "vibration", "", true);
  }
  st.caliAhead = what.length() > 0;
  if (st.caliAhead) {
    what += " · Job #" + String(nj.id);
    if (!nj.pinned) what += tr(" · beliebiger Drucker des Modells", " · any printer of the model");
  }
  lockedCopy(diag.st[i].caliWhat, sizeof(diag.st[i].caliWhat), what);
}

static void trackCalibration(int i, const PrinterStatus &ps) {
  Station &st = stations[i];
  CaliTrack &c = cali[i];
  uint32_t now = millis();
  uint8_t mode = settings.caliMode;

  // The button was given another printer: nothing learned so far applies.
  if (c.printerId != st.printerId) {
    c = CaliTrack();
    c.printerId = st.printerId;
    st.caliAhead = false;
    st.caliReleased = false;
    lockedCopy(diag.st[i].caliWhat, sizeof(diag.st[i].caliWhat), "");
  }

  // Bambuddy keeps the last state and stage of a printer that dropped off
  // MQTT; only a connected printer's stage is current.
  bool working = printerWorking(ps.state);
  bool live = ps.connected && working;

  st.caliRunning = mode > 0 && live && isCalibrationStage(ps.stgCur);
  lockedCopy(diag.st[i].stage, sizeof(diag.st[i].stage),
             (live && ps.stgCur >= 0 && ps.stgCur < 255) ? ps.stgName : String(""));

  if (mode == 0) {
    st.caliAhead = false;
    endRelease(i);
    c.wasAwaiting = ps.awaitingPlateClear;
    return;
  }

  // Look ahead while the plate waits: at once when the gate goes up, then
  // every 15 s (the queue can be reordered or edited meanwhile).
  if (ps.awaitingPlateClear) {
    if (!c.wasAwaiting || (int32_t)(now - c.queueNext) >= 0) {
      c.queueNext = now + QUEUE_POLL_MS;  // lookAhead may push this further out
      lookAhead(i);
    }
  } else if (!st.caliReleased) {
    st.caliAhead = false;
  }
  c.wasAwaiting = ps.awaitingPlateClear;
  // While the plate waits, Bambuddy's plan is the finished job's. Remember it,
  // so after the release a leftover plan is not taken for the new job's.
  if (ps.awaitingPlateClear) c.oldPlanSig = planSig(ps);

  // Released with a calibration ahead: fade until the calibration is over.
  // The queue could only guess; once the job runs, the printer's own plan
  // ("stg") says whether it calibrates at all. A plan counts when it differs
  // from the finished job's and contains the stage the printer reports; a
  // plan identical to the old one is left alone, and the time rule below
  // decides instead.
  if (st.caliReleased) {
    if (working) c.seenActive = true;
    if (live && ps.stgCur > 0 && ps.stgCur < 255 && ps.planLen && planSig(ps) != c.oldPlanSig &&
        planContains(ps, ps.stgCur)) {
      bool cal = planCalibrates(ps);
      if (!c.planKnown || cal != c.planHasCali)
        Serial.printf("[cali] Knopf %s: Job-Plan %s Kalibrierung\n", stationName(i), cal ? "mit" : "ohne");
      c.planKnown = true;
      c.planHasCali = cal;
    }
    // Time, not poll count: the fast follow polls more often, and a short
    // "stage 0" between preparation steps must not end the fade.
    bool plainPrinting = ps.state == "RUNNING" && ps.stgCur == 0;
    if (!plainPrinting) c.plainSince = 0;
    else if (!c.plainSince) c.plainSince = now ? now : 1;
    bool plainLong = c.plainSince && now - c.plainSince >= PLAIN_PRINT_MS;
    if (ps.connected) c.offlineSince = 0;
    else if (!c.offlineSince) c.offlineSince = now ? now : 1;
    bool goneOffline = c.offlineSince && now - c.offlineSince > OFFLINE_END_MS;

    bool done = (c.planKnown && !c.planHasCali)   // the job runs, but calibrates nothing
                || plainLong;                     // preparation over, printing
    uint32_t cap = c.planHasCali ? RELEASED_CALI_MAX_MS : RELEASED_MAX_MS;
    if (done ||
        (c.seenActive && !working) ||                                  // job ended, failed or was cancelled
        ps.awaitingPlateClear ||                                       // gate is up again
        goneOffline ||                                                 // printer gone from Bambuddy
        (!c.seenActive && now - c.releasedAt > RELEASED_DISPATCH_MS) ||  // nothing started
        now - c.releasedAt > cap)                                      // hard cap after the release
      endRelease(i);
  }
}

static void pollStation(int i) {
  Station &st = stations[i];
  PrinterStatus ps;
  ApiResult r = bambuddy.getStatus(st.printerId, ps);
  diag.polls++;
  if (r.ok && ps.valid) {
    st.awaiting = ps.awaitingPlateClear;
    st.chamberLight = ps.chamberLight;
    st.online = ps.connected;
    st.noLink = false;
    diag.st[i].fails = 0;
    diag.st[i].lastOkAt = millis();
    diag.lastOkAt = millis();
    lockedCopy(diag.st[i].state, sizeof(diag.st[i].state), ps.state);
    lockedCopy(diag.st[i].lastError, sizeof(diag.st[i].lastError), "");
    trackCalibration(i, ps);
  } else {
    diag.errors++;
    diag.st[i].fails++;
    if (r.status == 429) {
      backoffAt = millis();
      backoff = true;
    }
    lockedCopy(diag.st[i].lastError, sizeof(diag.st[i].lastError), r.error);
    lockedCopy(diag.lastError, sizeof(diag.lastError),
               String(tr("Status Knopf ", "Status button ")) + stationName(i) + ": " + r.error);
    if (diag.st[i].fails >= 3) st.noLink = true;
    Serial.printf("[bambuddy] Status Knopf %s: %s\n", stationName(i), r.error.c_str());
  }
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
    xSemaphoreTake(mux, portMAX_DELAY);
    job.result = r;
    job.printersJson = out;
    xSemaphoreGive(mux);
    job.done = true;
  } else if (kind == JOB_TESTCLEAR) {
    Station &st = stations[job.station];
    st.busy = true;
    ApiResult r = bambuddy.clearPlate(st.printerId);
    st.busy = false;
    recordClear(job.station, r);
    st.feedback(r.ok);
    if (r.ok) onCleared(job.station);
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
      st.busy = false;
      hbWorker = millis();
      recordClear(i, r);
      st.feedback(r.ok);
      if (r.ok) {
        onCleared(i);
        lastPoll = 0;  // re-poll immediately so the LED reflects reality
      }
    }

    if (canTalk) {
      // Right after a press a printer is followed every 2 s (or the shorter
      // configured interval) for 90 s, so the job start and a calibration
      // reach the LED quickly. Not while Bambuddy throttles us: then it goes
      // back to the regular, backed-off poll. Settled before the regular poll,
      // so that one never skips a printer the fast follow will not serve.
      bool throttled = throttledNow();
      for (int i = 0; i < STATION_COUNT; i++) {
        CaliTrack &c = cali[i];
        if (c.fast && (!stations[i].active || throttled || !fastActive(c))) c.fast = false;
      }

      uint32_t iv = interval;
      if (throttled && iv < 15000) iv = 15000;
      if (millis() - lastPoll >= iv) {
        lastPoll = millis();
        for (int i = 0; i < STATION_COUNT; i++) {
          if (!stations[i].active) continue;
          if (cali[i].fast) continue;  // polled by the fast follow below
          if (pressAt[0] || pressAt[1]) break;  // a press is waiting: serve it first
          pollStation(i);
          hbWorker = millis();
        }
      }
      uint32_t fastIv = interval < FAST_POLL_MS ? interval : FAST_POLL_MS;
      for (int i = 0; i < STATION_COUNT; i++) {
        CaliTrack &c = cali[i];
        if (!c.fast) continue;
        if (pressAt[0] || pressAt[1]) break;
        if (millis() - c.lastFast >= fastIv) {
          c.lastFast = millis();
          pollStation(i);
          hbWorker = millis();
        }
      }
    } else {
      for (int i = 0; i < STATION_COUNT; i++) {
        // Deliberately switched off: plain idle LED. Otherwise: "no link".
        stations[i].noLink = !(configured && !enabled);
        stations[i].awaiting = false;
        stations[i].caliAhead = false;
        stations[i].caliRunning = false;
        cali[i].fast = false;
        endRelease(i);
      }
    }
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
  doc["lastClear"] = String(diag.lastClear);
  doc["queueNote"] = String(diag.queueNote);
  JsonArray arr = doc["stations"].to<JsonArray>();
  for (int i = 0; i < STATION_COUNT; i++) {
    JsonObject o = arr.add<JsonObject>();
    o["printerId"] = stations[i].printerId;
    o["awaiting"] = (bool)stations[i].awaiting;
    o["light"] = (bool)stations[i].chamberLight;
    o["online"] = (bool)stations[i].online;
    o["noLink"] = (bool)stations[i].noLink;
    o["state"] = String(diag.st[i].state);
    o["error"] = String(diag.st[i].lastError);
    o["fails"] = diag.st[i].fails;
    o["okAgo"] = diag.st[i].lastOkAt ? (int)((millis() - diag.st[i].lastOkAt) / 1000) : -1;
    o["stage"] = String(diag.st[i].stage);
    o["cali"] = (bool)stations[i].caliRunning;
    o["caliAhead"] = (bool)stations[i].caliAhead;
    o["caliWhat"] = String(diag.st[i].caliWhat);
    o["caliReleased"] = (bool)stations[i].caliReleased;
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

static bool startJob(uint8_t kind, int station, const String &host, const String &key, uint32_t &idOut) {
  if (job.kind != JOB_NONE && !job.done) return false;
  job.kind = JOB_NONE;
  job.done = false;
  job.station = station;
  job.host = host;
  job.key = key;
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
  } else {
    out["body"] = job.result.body;
  }
  xSemaphoreGive(mux);
  sendJson(out);
}

static void applyStations() {
  for (int i = 0; i < STATION_COUNT; i++) {
    stations[i].printerId = settings.stations[i].printerId;
    stations[i].active = settings.stations[i].printerId > 0;
    stations[i].idleMode = settings.idleLed;
    if (!stations[i].active) {
      stations[i].awaiting = false;
      stations[i].chamberLight = false;
      stations[i].caliAhead = false;
      stations[i].caliRunning = false;
      stations[i].caliReleased = false;
    }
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
    settings.caliMode = (m < 0 || m > 2) ? 1 : (uint8_t)m;
  }
  if (tx >= 0) settings.txPower = (int8_t)tx;
  if (!in["apPass"].isNull()) settings.apPass = ap;
  settings.save();
  settings.unlock();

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
    stations[i].idleMode = settings.idleLed;
    stations[i].noLink = true;  // until the first successful poll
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
