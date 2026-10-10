#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>

// Firmware update straight from GitHub.
//
// The CI publishes every build of `main` to GitHub Pages: firmware.bin plus
// version.json ({"version","size","sha256","commit","built"}). The board
// fetches version.json over HTTPS (chain and host name checked against the
// roots in certs.h), compares it with its own version and, on request,
// streams firmware.bin into the spare OTA slot while hashing it. Only an
// image whose size and SHA-256 match version.json is activated; anything else
// is discarded and the running firmware stays.
//
// Checks and installs run in a short-lived task of their own (TLS needs more
// stack than the worker has), so buttons, LEDs and the web UI keep running.
// A passive check runs a few minutes after the first connection and then
// once a day; installing always needs a click.
class OnlineUpdate {
 public:
  enum State : uint8_t { IDLE, CHECKING, UP_TO_DATE, AVAILABLE, DOWNLOADING, DONE, FAILED };

  void begin();                    // from setup()
  void loop(bool online);          // from loop(): passive schedule
  bool startCheck();               // false while something runs
  bool startInstall();             // false unless a newer version is known
  bool rebootDue();                // true once, after a successful install
  void fillStatus(JsonObject o);
  bool running() const { return _busy; }

  static int compareVersions(const String &a, const String &b);  // <0, 0, >0

 private:
  static void taskMain(void *arg);
  void doCheck();
  void doInstall();
  void fail(const String &why);
  void setState(State s);

  volatile State _state = IDLE;
  volatile bool _wantInstall = false;
  volatile bool _busy = false;     // set before the task starts, cleared as its last act
  SemaphoreHandle_t _mtx = nullptr;  // guards the Strings below
  bool _rebootSignalled = false;
  String _latest, _commit, _built, _sha256, _error;
  uint32_t _size = 0;
  volatile uint32_t _got = 0;
  uint32_t _onlineSince = 0, _lastCheckAt = 0;
  bool _checkedOnce = false;
};

extern OnlineUpdate onlineUpdate;
