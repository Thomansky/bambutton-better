// Runs the real firmware (main.cpp, Station.cpp, Bambuddy.cpp, Settings.cpp)
// on a PC against a simulated Bambuddy and measures what the LEDs really do.
//
//   sh test/host/run.sh          all scenarios
//   sh test/host/run.sh -v name  one scenario with the firmware's log
//   sh test/host/run.sh -p name  … with the status JSON the web page gets
//
// Everything happens on one simulated millisecond clock: the worker task runs
// in the foreground, and whenever it waits or talks to Bambuddy, the clock
// moves on and loop() (buttons, LEDs) runs in between, as on the board.
#include <Arduino.h>
#include <ArduinoJson.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <WebServer.h>
#include <WiFi.h>
#include <sys/wait.h>
#include <unistd.h>
#include "../../src/Improv.h"
#include "../../src/Net.h"

void setup();
void loop();
extern WebServer server;

// -------------------------------------------------------------- clock, pins
static uint32_t T = 0, END = 0, OFFSET = 0;  // ms since power-up; the board's clock starts at OFFSET
static bool booted = false, inside = false;
static int buttons[2] = {0, 0};
static uint16_t level[2] = {0, 0};
static std::vector<uint16_t> wave[2];
static std::multimap<uint32_t, std::function<void()>> events;
static void (*worker)(void *) = nullptr;
struct Done {};

static void at(uint32_t t, std::function<void()> f) { events.emplace(t, f); }
static void after(uint32_t ms, std::function<void()> f) { at(T + ms, f); }
static void bambuddyTick();

static void advance(uint32_t ms) {
  if (inside) return;  // loop() itself, or a handler it called
  while (ms--) {
    T++;
    inside = true;
    while (!events.empty() && events.begin()->first <= T) {
      auto f = events.begin()->second;
      events.erase(events.begin());
      f();
    }
    bambuddyTick();
    if (booted && T % 3 == 0) loop();
    inside = false;
    for (int i = 0; i < 2; i++) wave[i].push_back(level[i]);
    if (T >= END) throw Done();
  }
}

bool simLog = false;
HWCDC Serial;
EspClass ESP;
WiFiClass WiFi;
std::map<std::string, std::string> simPrefs;
static bool wifiUp = true;
uint32_t millis() { return OFFSET + T; }
void delay(uint32_t ms) { advance(ms); }
int digitalRead(int pin) { return pin == 4 ? buttons[0] : pin == 6 ? buttons[1] : 0; }
void ledcAttachPin(int, int) {}
void ledcWrite(int ch, uint32_t duty) { level[ch] = (uint16_t)duty; }
void EspClass::restart() {
  printf("    RESTART at %u ms\n", T);
  exit(99);
}
int WiFiClass::status() { return wifiUp ? WL_CONNECTED : WL_DISCONNECTED; }
int xTaskCreate(void (*fn)(void *), const char *name, int, void *, int, TaskHandle_t *) {
  if (!strcmp(name, "bambuddy")) worker = fn;
  return 1;
}

// The parts of the firmware that are not under test.
Net net;
ImprovSerial improv;
void Net::begin(bool) {}
void Net::loop() {}
bool Net::startTest(const String &, const String &, uint32_t) { return false; }
bool Net::openPortal(uint32_t) { return true; }
void Net::closePortalSoon(uint32_t) {}
void Net::forgetWifi() {}
bool Net::startScan() { return true; }
bool Net::scanning() { return false; }
void Net::fillScan(JsonArray) {}
String Net::rssiText() const { return ""; }
void Net::applyTxPower() {}
void Net::applyHostname() {}
void Net::fillStatus(JsonObject) {}
void ImprovSerial::begin(Stream &) {}
void ImprovSerial::loop() {}

// ------------------------------------------------------- simulated Bambuddy
struct Run {
  int id;
  std::string action, name, status = "pending", reason;
  double below = 0;
  bool plateAsked = false;
};
struct Printer {
  int id = 0;
  bool connected = true, gate = false, light = true, drying = false;
  std::string state = "IDLE", file, sub;
  double bed = 25;
  std::vector<Run> runs;
  int queue = 0;           // prints waiting
  bool bareNames = false;  // A1 / P1: calibration job without the /usr/ path
  bool taken = false;      // a start is on its way
  int stage = 0;           // stg_cur: 0 = printing, anything else = preparing / calibrating / cleaning …
  std::string stageName = "Printing";
};
static std::map<int, Printer> bb;
static std::map<std::string, uint32_t> mark;  // when things happened
static bool plansCalibrations = true;         // false: no such endpoint (stock Bambuddy)
static int runsStatus = 200, bbDown = 0, statusCode = 200;
static int clears = 0, runsReads = 0;
static int nextRun = 1;

static void stamp(const std::string &k) { mark[k] = T; }

static void finishJob(Printer &p, const std::string &what, const char *end = "FINISH") {
  p.state = end;
  stamp(what + ".end");
  // Bambuddy's completion handler runs a moment after the state arrives.
  after(700, [&p] { p.gate = true; });
}

static void startPrint(Printer &p, const std::string &name, uint32_t ms) {
  p.taken = true;
  after(9000, [&p, name, ms] {
    p.taken = false;
    p.state = "PREPARE";
    p.file = "/data/Metadata/plate_1.gcode";
    p.sub = name;
    stamp(name + ".start");
    after(60000, [&p] { p.state = "RUNNING"; });
    after(ms, [&p, name] { finishJob(p, name); });
  });
}

static void startCalibration(Printer &p, int runId, uint32_t ms) {
  p.taken = true;
  after(4000, [&p, runId, ms] {
    p.state = "PREPARE";  // still with the names of the job before
    std::string what = "?", act;
    for (auto &r : p.runs) if (r.id == runId) act = r.action;
    what = act == "calibration" ? "level" : "vision";
    stamp(what + ".start");
    after(5000, [&p, act] {
      p.state = "RUNNING";
      std::string n = act == "calibration" ? "auto_cali_for_user_param" : "calibrate_motion_precision";
      p.file = p.bareNames ? n : "/usr/etc/print/O1S/" + n + ".gcode";
      p.sub = p.bareNames ? n : n + ".gcode";
    });
    after(ms, [&p, what, runId] {
      p.taken = false;
      finishJob(p, what);
      p.bed = 45;
      after(2500, [&p, runId] {  // the run is closed after the gate went up
        for (size_t i = 0; i < p.runs.size(); i++) if (p.runs[i].id == runId) p.runs.erase(p.runs.begin() + i);
      });
    });
  });
}

static void schedulerPass() {
  for (auto &kv : bb) {
    Printer &p = kv.second;
    bool idle = p.state == "IDLE" || p.state == "FINISH" || p.state == "FAILED";
    for (size_t i = 1; i < p.runs.size(); i++) p.runs[i].reason = "after_other_run";
    if (!p.runs.empty()) {
      Run &r = p.runs[0];
      bool vision = r.action == "motion_precision";
      if (r.status == "running") continue;
      if (!p.connected) r.reason = "printer_offline";
      else if (p.drying) r.reason = "already_drying";
      else if (!idle || p.taken) r.reason = "printer_busy";
      else if (p.gate) {
        r.reason = vision ? "vision_encoder_plate" : "awaiting_plate_clear";
        if (vision) r.plateAsked = true;
      } else if (r.below && p.bed >= r.below) r.reason = "bed_too_warm";
      else if (vision && !r.plateAsked) {
        r.plateAsked = true;
        p.gate = true;
        r.reason = "vision_encoder_plate";
      } else {
        r.status = "running";
        r.reason = "";
        startCalibration(p, r.id, 180000);
      }
    } else if (p.queue > 0 && idle && !p.gate && !p.taken && p.connected) {
      p.queue--;
      startPrint(p, "Teil", 200000);
    }
  }
}

static void bambuddyTick() {
  if (T % 1000 == 0)
    for (auto &kv : bb) if (kv.second.bed > 25) kv.second.bed -= 0.1;
  if (T % 30000 == 17000) schedulerPass();
}

static Run &plan(Printer &p, const char *action, double below = 0) {
  Run r;
  r.id = nextRun++;
  r.action = action;
  r.name = r.action == "calibration" ? "Printer Calibration" : "Vision Encoder Calibration";
  r.below = below;
  p.runs.push_back(r);
  return p.runs.back();
}

int simHttp(bool post, const std::string &path, std::string &body, uint32_t timeoutMs) {
  if (bbDown == 1) { advance(5); return HTTPC_ERROR_CONNECTION_REFUSED; }
  if (bbDown == 2) { advance(timeoutMs); return HTTPC_ERROR_READ_TIMEOUT; }
  advance(20);
  JsonDocument d;
  int code = 200, id = 0;
  char what[40] = "";
  if (sscanf(path.c_str(), "/printers/%d/%39s", &id, what) == 2) {
    if (!bb.count(id)) { code = 404; d["detail"] = "Printer not found"; }
    else if (post && !strcmp(what, "clear-plate")) {
      Printer &p = bb[id];
      if (!p.gate && p.state != "FINISH" && p.state != "FAILED") { code = 400; d["detail"] = "Printer is not awaiting plate-clear acknowledgment"; }
      else { p.gate = false; clears++; d["success"] = true; }
      advance(150);
    } else if (!post && !strcmp(what, "status")) {
      if (statusCode != 200) { code = statusCode; d["detail"] = "x"; }
      else {
        Printer &p = bb[id];
        d["id"] = id;
        d["name"] = "P";
        d["connected"] = p.connected;
        d["state"] = p.state;
        d["gcode_file"] = p.file;
        d["subtask_name"] = p.sub;
        d["stg_cur"] = p.stage;
        d["stg_cur_name"] = p.stageName;
        d["chamber_light"] = p.light;
        d["awaiting_plate_clear"] = p.gate;
        d["temperatures"]["bed"] = p.bed;
        for (int k = 0; k < 40; k++) d["ams"][k]["tray"]["name"] = "some filament or other";
      }
    } else { printf("    UNEXPECTED CALL %s %s\n", post ? "POST" : "GET", path.c_str()); exit(98); }
  } else if (!post && path == "/maintenance/runs/active") {
    runsReads++;
    if (!plansCalibrations) { code = 404; d["detail"] = "Not Found"; }
    else if (runsStatus != 200) { code = runsStatus; d["detail"] = "x"; }
    else {
      JsonArray a = d.to<JsonArray>();
      for (auto &kv : bb) {
        int pos = 0;
        for (auto &r : kv.second.runs) {
          JsonObject o = a.add<JsonObject>();
          o["id"] = r.id;
          o["printer_id"] = kv.first;
          o["item_id"] = 1;
          o["type_name"] = r.name;
          o["action"] = r.action;
          o["status"] = r.status;
          o["source"] = "due";
          if (r.reason.empty()) o["waiting_reason"] = nullptr;
          else o["waiting_reason"] = r.reason;
          o["waiting_detail"] = nullptr;
          if (r.reason == "bed_too_warm") {
            o["waiting_detail"].to<JsonObject>()["bed_temp"] = kv.second.bed;
            o["waiting_detail"]["threshold"] = r.below;
          }
          o["position"] = pos++;
        }
      }
    }
  } else { printf("    UNEXPECTED CALL %s %s\n", post ? "POST" : "GET", path.c_str()); exit(98); }
  body.clear();
  serializeJson(d, body);
  advance(20);
  return code;
}

// ------------------------------------------------------------ measuring
// Names the pattern a LED showed between two moments, from its on and off times.
static std::string pattern(int ch, uint32_t from, uint32_t to) {
  std::vector<std::pair<int, uint32_t>> seg;
  int greys = 0;
  // Where the board's clock starts again at 0 (day 49.7), one pulse of the
  // running pattern comes out a little longer or shorter: leave it out.
  uint32_t wrap = 0u - OFFSET;
  if (OFFSET && from < wrap && wrap < to) {
    std::string a = pattern(ch, from, wrap - 500), b = pattern(ch, wrap + 500, to);
    return a == b ? a : a + " then " + b;
  }
  for (uint32_t t = from; t < to && t < wave[ch].size(); t++) {
    int v = wave[ch][t];
    if (v > 5 && v < 1000) greys++;
    int on = v > 500;
    if (seg.empty() || seg.back().first != on) seg.push_back({on, 0});
    seg.back().second++;
  }
  if (seg.empty()) return "nothing";
  if (greys > 200) {
    // A drop from bright to dark within a few ms: the "starting" ramp.
    // The calibration fade is smooth and never jumps.
    int jumps = 0;
    for (uint32_t t = from + 1; t < to && t < wave[ch].size(); t++)
      if (wave[ch][t - 1] > 800 && wave[ch][t] < 100) jumps++;
    if (jumps >= 2) return "ramp";
    return greys > (int)(to - from) * 8 / 10 ? "fade" : "part fade";
  }
  if (seg.size() == 1) return seg[0].first ? "on" : "off";
  std::map<std::string, int> k;
  for (size_t i = 1; i + 1 < seg.size(); i++) {
    uint32_t d = seg[i].second;
    auto is = [d](uint32_t want) { return d + 8 >= want && d <= want + 8; };
    if (seg[i].first) k[is(1500) ? "pause" : is(400) ? "even" : is(120) || is(90) ? "3+1" : is(70) ? "blip" : is(220) ? "accepted" : is(45) ? "flicker" : is(80) ? "busy" : "?on" + std::to_string(d)]++;
    else k[is(500) ? "gap" : is(400) ? "gap" : is(120) || is(1310) ? "3+1" : is(1930) ? "blip" : is(220) ? "accepted" : is(45) ? "flicker" : is(80) ? "busy" : "?off" + std::to_string(d)]++;
  }
  k.erase("gap");
  if (k.size() == 1) return k.begin()->first;
  std::string s = "mix:";
  for (auto &e : k) s += " " + e.first + "x" + std::to_string(e.second);
  return s;
}

static int bad = 0;
static bool dumpPages = false;  // -p: print the status JSON the page gets
static void check(bool ok, const std::string &what) {
  printf("    %s %s\n", ok ? "ok  " : "FAIL", what.c_str());
  if (!ok) bad++;
}
static void led(int ch, uint32_t from, uint32_t to, const char *want, const std::string &when) {
  std::string got = pattern(ch, from, to);
  check(got == want, std::string(ch ? "B " : "A ") + when + ": " + got + (got == want ? "" : std::string("  (should be: ") + want + ")"));
}
// No moment of that pattern in between (a wrong first impression counts too).
static void never(int ch, uint32_t from, uint32_t to, const char *dont, const std::string &when) {
  bool seen = false;
  uint32_t wrap = 0u - OFFSET;  // the board's clock passes 2^32 here: one pulse of a running pattern is cut short
  for (uint32_t t = from; t + 2400 <= to && !seen; t += 300) {
    if (OFFSET && t < wrap + 500 && wrap < t + 2400 + 500) continue;
    seen = pattern(ch, t, t + 2400) == dont;
  }
  check(!seen, std::string(ch ? "B " : "A ") + when + ": never \"" + dont + "\"");
}
static void press(int ch) {
  buttons[ch] = 1;
  stamp(std::string("press") + (ch ? "B" : "A"));
  after(120, [ch] { buttons[ch] = 0; });
}
// The page must say what the LED shows.
static std::map<std::string, std::string> pages;
static void page(const char *name) {
  pages[name] = server.call("/api/status");
  if (dumpPages) printf("PAGE %s %s\n", name, pages[name].c_str());
}
static void pageSays(const char *name, int ch, int mode, const char *cali = nullptr) {
  JsonDocument d;
  deserializeJson(d, pages[name]);
  if (d["stations"][ch]["led"].isNull()) return;  // firmware before 2.4
  int got = d["stations"][ch]["led"];
  std::string c = d["stations"][ch]["cali"]["action"] | "";
  check(got == mode && (!cali || c == cali), std::string("page \"") + name + "\": led " + std::to_string(got) + (c.empty() ? "" : ", " + c));
}

static Printer &printer(int id) {
  bb[id].id = id;
  return bb[id];
}
static const uint32_t S = 1000, MIN = 60000;

struct Scenario {
  const char *name;
  uint32_t length;
  std::function<void()> script, verify;
};

static std::vector<Scenario> scenarios() {
  std::vector<Scenario> all;

  all.push_back({"print", 12 * MIN,
    [] {
      Printer &p = printer(6);
      p.queue = 2;
      printer(5).light = false;
      at(6 * MIN, [] { page("waiting"); });
      at(6 * MIN + 5 * S, [] { press(0); });
      at(8 * MIN, [] { page("printing"); });
    },
    [] {
      uint32_t end = mark["Teil.end"], pr = mark["pressA"];
      (void)end;
      led(0, 90 * S, 3 * MIN, "on", "first print runs, chamber light on");
      led(0, 5 * MIN, pr, "even", "print done, next is a print");
      led(0, pr + 100 + 450, pr + 1100, "accepted", "press accepted");
      led(0, pr + 1500, pr + 25 * S, "on", "released, next print comes");
      led(0, 8 * MIN, 9 * MIN, "on", "next print runs");
      led(1, 10 * S, 12 * MIN - 1, "off", "other printer idle, light off");
      check(clears == 1, "one release sent");
      pageSays("waiting", 0, 4);
      pageSays("printing", 0, 5);
    }});

  all.push_back({"calibration-round", 32 * MIN,
    [] {
      Printer &p = printer(6);
      printer(5).light = false;
      p.queue = 2;
      at(2 * MIN, [&p] { plan(p, "calibration"); plan(p, "motion_precision", 33); });
      // released as someone would: a while after each finish
      static int step = 0;
      static std::function<void()> watch = [&p] {
        if (p.gate) {
          step++;
          std::string n = "gate" + std::to_string(step);
          stamp(n);
          after(20 * S, [n] { page(n.c_str()); });
          after(25 * S, [] { press(0); });
          after(26 * S, [n] { stamp(n + ".pressed"); });
          after(35 * S, [n] { page((n + ".after").c_str()); });
          if (step < 3) after(60 * S, watch);
        } else after(200, watch);
      };
      at(3 * MIN, watch);
    },
    [] {
      uint32_t g1 = mark["gate1"], g2 = mark["gate2"], g3 = mark["gate3"];
      led(0, g1 + 4 * S, g1 + 24 * S, "3+1", "print done, levelling is planned");
      never(0, g1, g1 + 25 * S, "even", "print done");
      led(0, mark["gate1.pressed"] + 200, mark["level.end"] - 1, "fade", "released until levelling ends, no gap");
      led(0, g2 + 4 * S, g2 + 24 * S, "3+1", "levelling done, vision encoder planned");
      never(0, g2, g2 + 25 * S, "even", "levelling done");
      led(0, mark["gate2.pressed"] + 200, mark["vision.end"] - 1, "fade", "released, bed cools, vision encoder runs, no gap");
      led(0, g3 + 4 * S, g3 + 24 * S, "even", "all calibrated, next is a print");
      led(0, mark["gate3.pressed"] + 1 * S, g3 + 50 * S, "on", "released, print comes");
      check(mark["vision.start"] - mark["gate2.pressed"] > 60 * S, "(the bed did have to cool)");
      check(clears == 3, "three releases, nothing else sent");
      pageSays("gate1", 0, 3, "calibration");
      pageSays("gate1.after", 0, 2, "calibration");
      pageSays("gate2", 0, 3, "motion_precision");
      pageSays("gate2.after", 0, 2, "motion_precision");
      pageSays("gate3", 0, 4);
    }});

  all.push_back({"vision-plate-asked", 8 * MIN,
    [] {
      Printer &p = printer(6);
      p.state = "IDLE";
      at(1 * MIN, [&p] { plan(p, "motion_precision"); });
      at(3 * MIN, [] { press(0); });
    },
    [] {
      led(0, 100 * S, 3 * MIN, "3+1", "idle printer, Bambuddy asks for the vision encoder plate");
      led(0, mark["pressA"] + 1500, mark["vision.end"], "fade", "plate released");
    }});

  all.push_back({"started-at-printer", 8 * MIN,
    [] {
      // The plate was never released; the print was started from the slicer.
      Printer &p = printer(6);
      p.state = "FINISH";
      p.gate = true;
      at(1 * MIN, [&p] { startPrint(p, "Extern", 3 * MIN); });
      at(3 * MIN, [] { page("extern"); });
    },
    [] {
      led(0, 5 * S, 60 * S, "even", "plate waits");
      led(0, mark["Extern.start"] + 4 * S, mark["Extern.end"], "on", "print runs although nobody released: no blinking");
      led(0, mark["Extern.end"] + 6 * S, mark["Extern.end"] + 40 * S, "even", "that print is done");
      pageSays("extern", 0, 5);
    }});

  all.push_back({"calibration-by-name", 6 * MIN,
    [] {
      // Stock Bambuddy, calibration started at an A1 / P1: only the bare name.
      plansCalibrations = false;
      Printer &p = printer(6);
      p.sub = p.file = "Halter";
      at(1 * MIN, [&p] { p.state = "RUNNING"; p.file = p.sub = "auto_cali_for_user_param"; });
      at(4 * MIN, [&p] { finishJob(p, "cal"); });
      at(5 * MIN, [] { page("stock"); });
    },
    [] {
      led(0, 65 * S, 4 * MIN, "fade", "levelling runs");
      led(0, 4 * MIN + 6 * S, 6 * MIN - 1, "even", "levelling done");
      check(runsReads <= 2, "a Bambuddy without calibration plan is not asked over and over (" + std::to_string(runsReads) + ")");
      pageSays("stock", 0, 4);
    }});

  all.push_back({"flow-line-is-a-print", 5 * MIN,
    [] {
      Printer &p = printer(6);
      at(1 * MIN, [&p] { p.state = "RUNNING"; p.sub = "auto_pa_line_calib_mode"; p.file = "/usr/etc/print/x.gcode"; });
    },
    [] { led(0, 65 * S, 5 * MIN - 1, "on", "flow line at the start of a print"); }});

  all.push_back({"offline", 6 * MIN,
    [] {
      Printer &p = printer(6);
      p.light = true;
      p.state = "RUNNING";
      at(1 * MIN, [&p] { p.connected = false; });
      at(3 * MIN, [&p] { p.gate = true; });
      at(4 * MIN, [] { page("offline"); });
      at(5 * MIN, [] { press(0); });
    },
    [] {
      led(0, 10 * S, 60 * S, "on", "prints, light on");
      led(0, 65 * S, 3 * MIN, "off", "printer switched off: its last known light does not count");
      led(0, 3 * MIN + 5 * S, 5 * MIN, "even", "plate waits although the printer is off");
      led(0, 5 * MIN + 3 * S, 6 * MIN - 1, "off", "released");
      pageSays("offline", 0, 4);
    }});

  all.push_back({"bambuddy-gone", 8 * MIN,
    [] {
      Printer &p = printer(6);
      p.state = "FINISH";
      p.gate = true;
      plan(p, "calibration").reason = "awaiting_plate_clear";
      at(1 * MIN, [] { bbDown = 1; });
      at(3 * MIN, [] { page("gone"); press(0); });
      at(4 * MIN, [] { bbDown = 0; });
      at(6 * MIN, [] { bbDown = 2; });
      at(7 * MIN, [] { bbDown = 0; });
    },
    [] {
      led(0, 5 * S, 60 * S, "3+1", "calibration next");
      led(0, 75 * S, 3 * MIN, "blip", "Bambuddy gone");
      led(0, 3 * MIN + 300, 3 * MIN + 1500, "flicker", "press cannot be delivered");
      led(0, 4 * MIN + 5 * S, 6 * MIN, "3+1", "Bambuddy back");
      led(0, 6 * MIN + 50 * S, 7 * MIN, "blip", "Bambuddy hangs");
      led(0, 7 * MIN + 15 * S, 8 * MIN - 1, "3+1", "Bambuddy back again");
      pageSays("gone", 0, 1);
    }});

  all.push_back({"wifi-gone", 5 * MIN,
    [] {
      Printer &p = printer(6);
      p.state = "FINISH";
      p.gate = true;
      at(1 * MIN, [] { wifiUp = false; });
      at(2 * MIN, [] { press(0); });
      at(3 * MIN, [] { wifiUp = true; });
    },
    [] {
      led(0, 62 * S, 2 * MIN, "blip", "no Wi-Fi");
      led(0, 2 * MIN + 200, 2 * MIN + 1500, "flicker", "press cannot be delivered");
      led(0, 3 * MIN + 2 * S, 5 * MIN - 1, "even", "Wi-Fi back: right again within 2 s");
      check(clears == 0, "the lost press does not fire later");
    }});

  all.push_back({"plan-unreadable", 12 * MIN,
    [] {
      Printer &p = printer(6);
      p.state = "FINISH";
      p.gate = true;
      plan(p, "calibration").reason = "awaiting_plate_clear";
      at(1 * MIN, [] { runsStatus = 500; });
      at(5 * MIN, [] { page("error"); runsStatus = 200; });
      at(6 * MIN, [] { runsStatus = 403; });
      at(8 * MIN, [] { page("denied"); runsStatus = 200; server.call("/api/save", "{\"key\":\"bb_new\"}"); });
    },
    [] {
      led(0, 61 * S, 2 * MIN + 50 * S, "3+1", "one failed read changes nothing");
      led(0, 3 * MIN + 10 * S, 5 * MIN, "even", "no answer for minutes: plain release");
      led(0, 5 * MIN + 20 * S, 6 * MIN, "3+1", "readable again");
      led(0, 6 * MIN + 10 * S, 8 * MIN, "even", "key may not read it: plain release");
      led(0, 8 * MIN + 3 * S, 12 * MIN - 1, "3+1", "new key: asked again at once");
    }});

  all.push_back({"other-printer-on-button", 4 * MIN,
    [] {
      Printer &p = printer(6);
      p.state = "FINISH";
      p.gate = true;
      plan(p, "calibration").reason = "awaiting_plate_clear";
      printer(5).light = false;
      printer(7).light = true;
      simPrefs["poll_ms"] = "30000";
      at(1 * MIN, [] { server.call("/api/save", "{\"p0\":7,\"p1\":6}"); });
      at(2 * MIN, [] { server.call("/api/save", "{\"p1\":0}"); });
    },
    [] {
      led(0, 5 * S, 60 * S, "3+1", "printer 6 on button A");
      led(0, 61 * S + 500, 4 * MIN - 1, "on", "printer 7 on button A: nothing left of printer 6");
      led(1, 61 * S + 500, 2 * MIN, "3+1", "printer 6 on button B");
      led(1, 2 * MIN + 10, 4 * MIN - 1, "off", "no printer on button B");
    }});

  all.push_back({"two-printers", 6 * MIN,
    [] {
      Printer &a = printer(6), &b = printer(5);
      a.state = b.state = "FINISH";
      a.gate = b.gate = true;
      plan(b, "calibration").reason = "awaiting_plate_clear";
      at(1 * MIN, [] { press(0); });
      at(1 * MIN + 50, [] { press(1); });
    },
    [] {
      led(0, 5 * S, 60 * S, "even", "next is a print");
      led(1, 5 * S, 60 * S, "3+1", "next is a calibration");
      led(0, 65 * S, 6 * MIN - 1, "on", "released");
      led(1, 65 * S, mark["level.end"], "fade", "released, calibrates");
    }});

  all.push_back({"drying-first", 6 * MIN,
    [] {
      Printer &p = printer(6);
      p.state = "FINISH";
      p.gate = p.drying = true;
      plan(p, "calibration");
      at(1 * MIN, [] { press(0); });
      at(3 * MIN, [&p] { page("drying"); p.drying = false; });
    },
    [] {
      led(0, 10 * S, 60 * S, "3+1", "plate waits");
      led(0, 90 * S, 3 * MIN, "on", "released, but the filament dries first");
      led(0, 4 * MIN, 6 * MIN - 1, "fade", "now it calibrates");
      pageSays("drying", 0, 5, "calibration");
    }});

  all.push_back({"display-off", 4 * MIN,
    [] {
      simPrefs["cali_m"] = "0";
      Printer &p = printer(6);
      p.state = "FINISH";
      p.gate = true;
      plan(p, "calibration");
      at(1 * MIN, [] { press(0); });
      at(3 * MIN, [] { server.call("/api/save", "{\"caliMode\":1}"); });
    },
    [] {
      led(0, 5 * S, 60 * S, "even", "calibration display off: plain blink");
      led(0, 65 * S, 3 * MIN, "on", "… and no fade");
      led(0, 3 * MIN + 1 * S, 4 * MIN - 1, "fade", "switched on");
    }});

  all.push_back({"polling-off", 4 * MIN,
    [] {
      Printer &p = printer(6);
      p.state = "FINISH";
      p.gate = true;
      at(1 * MIN, [] { server.call("/api/save", "{\"apiEnabled\":false}"); });
      at(2 * MIN, [] { server.call("/api/save", "{\"apiEnabled\":true}"); });
    },
    [] {
      led(0, 62 * S, 2 * MIN, "off", "polling switched off: quiet");
      led(0, 2 * MIN + 1 * S, 4 * MIN - 1, "even", "switched on again");
    }});

  all.push_back({"end-missed", 12 * MIN,
    [] {
      // Bambuddy restarts during the calibration and never sees it end.
      Printer &p = printer(6);
      p.state = "FINISH";
      p.gate = true;
      plan(p, "calibration");
      plan(p, "motion_precision");
      at(1 * MIN, [] { press(0); });
      at(3 * MIN, [&p] {
        events.clear();
        p.taken = false;
        at(5 * MIN, [&p] { p.state = "FINISH"; });
      });
    },
    [] {
      led(0, 65 * S, 5 * MIN, "fade", "released, calibrates");
      led(0, 6 * MIN, 12 * MIN - 1, "on", "over, although Bambuddy still lists it");
    }});

  all.push_back({"throttled", 8 * MIN,
    [] {
      Printer &p = printer(6);
      p.state = "FINISH";
      p.gate = true;
      plan(p, "calibration").reason = "awaiting_plate_clear";
      at(1 * MIN, [] { statusCode = 429; });
      at(1 * MIN + 5 * S, [&p] { statusCode = 200; p.runs.clear(); });
    },
    [] {
      led(0, 5 * S, 60 * S, "3+1", "calibration next");
      led(0, 3 * MIN + 10 * S, 8 * MIN - 1, "even", "run cancelled while Bambuddy throttled: right again");
    }});

  // ---- idle setting "follows printer status" (IDLE_STATUS = 3) ----
  // The printer is walked through the whole list of Bambuddy states.
  all.push_back({"status-led", 14 * MIN,
    [] {
      simPrefs["idleled"] = "3";
      Printer &p = printer(6);
      printer(5).light = false;
      p.light = true;  // the chamber light stays on all the time: it must not matter
      at(2 * MIN, [&p] { p.state = "PREPARE"; stamp("prepare"); });
      at(4 * MIN, [&p] { p.state = "SLICING"; stamp("slicing"); });
      at(5 * MIN, [&p] { p.state = "RUNNING"; stamp("running"); });
      at(7 * MIN, [&p] { p.state = "PAUSE"; stamp("pause"); });
      at(8 * MIN, [&p] { p.state = "RUNNING"; stamp("running2"); });
      at(10 * MIN, [&p] { p.state = "FINISH"; stamp("finish"); p.gate = true; });
      at(11 * MIN, [&p] { p.gate = false; p.state = "IDLE"; stamp("idle"); });
      at(12 * MIN, [&p] { p.state = "FAILED"; stamp("failed"); });
    },
    [] {
      led(0, 20 * S, 110 * S, "off", "idle, chamber light on: dark");
      led(0, 2 * MIN + 10 * S, 4 * MIN - 1, "ramp", "PREPARE: starting");
      led(0, 4 * MIN + 10 * S, 5 * MIN - 1, "ramp", "SLICING: starting");
      led(0, 5 * MIN + 10 * S, 7 * MIN - 1, "on", "RUNNING: steady on");
      led(0, 7 * MIN + 10 * S, 8 * MIN - 1, "pause", "PAUSE: 1.5 s on, 0.5 s off");
      led(0, 8 * MIN + 10 * S, 10 * MIN - 1, "on", "RUNNING again: steady on");
      led(0, 10 * MIN + 10 * S, 11 * MIN - 1, "even", "FINISH, plate waits: plate blink wins");
      led(0, 11 * MIN + 10 * S, 12 * MIN - 1, "off", "IDLE: dark although the chamber light is on");
      led(0, 12 * MIN + 10 * S, 14 * MIN - 1, "off", "FAILED: dark");
      led(1, 10 * S, 14 * MIN - 1, "off", "other button has no job: dark");
      never(0, 2 * MIN + 10 * S, 4 * MIN, "fade", "starting is never mistaken for the calibration fade");
    }});

  // A print started with the idle setting on: the whole way through, as it
  // happens after a press (PREPARE -> RUNNING -> FINISH).
  all.push_back({"status-led-print", 8 * MIN,
    [] {
      simPrefs["idleled"] = "3";
      Printer &p = printer(6);
      p.queue = 1;
      printer(5).light = false;
      p.gate = true;
      p.state = "FINISH";
      at(10 * S, [] { press(0); });
    },
    [] {
      uint32_t st = mark["Teil.start"];
      led(0, 2 * S, 9 * S, "even", "plate waits");
      check(st > 0, "the print started");
      led(0, st + 3 * S, st + 50 * S, "ramp", "print is preparing");
      led(0, st + 65 * S, st + 150 * S, "on", "print runs");
    }});

  // Bambu printers report RUNNING for the whole job; only stg_cur tells the
  // start-up (homing, levelling, flow calibration, cleaning) from printing.
  // Seen on a real print: RUNNING with stages 'Homing toolhead', 'Changing
  // filament', 'Calibrating dynamic flow', 'Vibration compensation',
  // 'Cleaning nozzle tip', 'Auto bed leveling', then printing.
  all.push_back({"status-led-stages", 16 * MIN,
    [] {
      simPrefs["idleled"] = "3";
      Printer &p = printer(6);
      printer(5).light = false;
      at(1 * MIN, [&p] { p.state = "RUNNING"; p.stage = 13; p.stageName = "Homing toolhead"; stamp("homing"); });
      at(2 * MIN, [&p] { p.stage = 4; p.stageName = "Changing filament"; });
      at(3 * MIN, [&p] { p.stage = 1; p.stageName = "Auto bed leveling"; });
      at(4 * MIN, [&p] { p.stage = 0; p.stageName = "Printing"; stamp("printing"); });
      // a filament change in a running multi-colour print is not a new start
      at(6 * MIN, [&p] { p.stage = 4; p.stageName = "Changing filament"; stamp("swap"); });
      at(7 * MIN, [&p] { p.stage = 0; p.stageName = "Printing"; });
      at(8 * MIN, [&p] { p.state = "PAUSE"; p.stage = 16; p.stageName = "Paused (user)"; stamp("pause"); });
      at(9 * MIN, [&p] { p.state = "RUNNING"; p.stage = 0; p.stageName = "Printing"; });
      at(10 * MIN, [&p] { p.state = "FINISH"; p.stage = 255; p.stageName = ""; stamp("finish"); p.gate = true; });
      at(11 * MIN, [&p] { p.gate = false; p.state = "IDLE"; });
      // the next job starts over with the ramp
      at(12 * MIN, [&p] { p.state = "RUNNING"; p.stage = 13; p.stageName = "Homing toolhead"; stamp("homing2"); });
      at(13 * MIN, [&p] { p.stage = 0; p.stageName = "Printing"; });
      // a printer that reports no stage at all counts as printing
      at(14 * MIN, [&p] { p.state = "IDLE"; });
      at(14 * MIN + 30 * S, [&p] { p.state = "RUNNING"; p.stage = 255; p.stageName = ""; });
    },
    [] {
      led(0, 20 * S, 55 * S, "off", "idle: dark");
      led(0, 1 * MIN + 10 * S, 2 * MIN - 1, "ramp", "RUNNING, homing: ramp");
      led(0, 2 * MIN + 10 * S, 3 * MIN - 1, "ramp", "RUNNING, changing filament at the start: ramp");
      led(0, 3 * MIN + 10 * S, 4 * MIN - 1, "ramp", "RUNNING, bed levelling: ramp");
      led(0, 4 * MIN + 10 * S, 6 * MIN - 1, "on", "stage 0: printing, steady");
      led(0, 6 * MIN + 10 * S, 7 * MIN - 1, "on", "filament change during the print: still steady");
      led(0, 7 * MIN + 10 * S, 8 * MIN - 1, "on", "printing again");
      led(0, 8 * MIN + 10 * S, 9 * MIN - 1, "pause", "PAUSE (stage 16): not the ramp");
      led(0, 9 * MIN + 10 * S, 10 * MIN - 1, "on", "resumed: steady");
      led(0, 11 * MIN + 10 * S, 12 * MIN - 1, "off", "idle again: dark");
      led(0, 12 * MIN + 10 * S, 13 * MIN - 1, "ramp", "next job starts over with the ramp");
      led(0, 13 * MIN + 10 * S, 14 * MIN - 1, "on", "next job prints");
      led(0, 14 * MIN + 40 * S, 16 * MIN - 1, "on", "no stage reported: printing");
      never(0, 4 * MIN + 10 * S, 6 * MIN, "ramp", "never back to the ramp once printing");
    }});

  // The other idle settings are untouched by all this.
  all.push_back({"idle-always-on", 4 * MIN,
    [] {
      simPrefs["idleled"] = "1";
      printer(5).light = false;
      printer(6).light = false;
      at(1 * MIN, [] { printer(6).state = "PREPARE"; });
      at(2 * MIN, [] { printer(6).state = "PAUSE"; });
    },
    [] {
      led(0, 20 * S, 3 * MIN + 50 * S, "on", "always on stays on, whatever the printer does");
    }});

  all.push_back({"idle-follow-light-unchanged", 4 * MIN,
    [] {
      printer(5).light = false;
      printer(6).light = false;
      at(1 * MIN, [] { printer(6).state = "PREPARE"; });
      at(2 * MIN, [] { printer(6).state = "PAUSE"; });
    },
    [] {
      led(0, 20 * S, 3 * MIN + 50 * S, "off", "chamber light off: dark in every state, as before");
    }});

  return all;
}

int main(int argc, char **argv) {
  setvbuf(stdout, nullptr, _IOLBF, 0);
  std::string only;
  for (int i = 1; i < argc; i++) {
    if (!strcmp(argv[i], "-v")) simLog = true;
    else if (!strcmp(argv[i], "-p")) dumpPages = true;
    else only = argv[i];
  }
  // Also with the board's clock about to pass 2^31 and 2^32 ms: timers must
  // not notice (24.8 and 49.7 days of uptime).
  struct { const char *name; uint32_t offset; } clocks[] = {
      {"", 0}, {" (day 24.8)", 0x7fffffffu - 3 * 60000}, {" (day 49.7)", 0xffffffffu - 3 * 60000}};
  int failed = 0, count = 0;
  for (auto &clock : clocks) {
    for (auto &s : scenarios()) {
      if (!only.empty() && only != s.name) continue;
      printf("%s%s\n", s.name, clock.name);
      count++;
      fflush(stdout);
      pid_t pid = fork();
      if (!pid) {  // a fresh board for each
        OFFSET = clock.offset;
        END = s.length;
        simPrefs = {{"bb_host", "10.0.0.2:8000"}, {"bb_key", "bb_test"}, {"p0", "6"}, {"p1", "5"}};
        s.script();
        if (!bb.count(5)) printer(5).light = false;
        try {
          setup();
          booted = true;
          worker(nullptr);
        } catch (Done &) {
        }
        s.verify();
        fflush(stdout);
        _exit(bad > 250 ? 250 : bad);
      }
      int st = 0;
      waitpid(pid, &st, 0);
      if (st) failed++;
    }
  }
  printf("\n%d of %d scenario runs passed\n", count - failed, count);
  return failed ? 1 : 0;
}
