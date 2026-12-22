#pragma once
#include <Arduino.h>
#include <ArduinoJson.h>

// Every call records exactly what happened so the web UI can show it.
struct ApiResult {
  bool ok = false;
  int status = 0;            // HTTP status, or a negative HTTPClient error code
  bool notAwaiting = false;  // clear-plate: Bambuddy said "nothing to clear" (HTTP 400)
  String body;               // response body (truncated)
  String detail;             // "detail"/"error"/"message" from an error body, else the body excerpt
  String error;              // human readable summary, empty when ok
  uint32_t ms = 0;           // duration, so slow calls are obvious
};

struct PrinterStatus {
  bool awaitingPlateClear = false;
  bool chamberLight = false;
  bool connected = false;
  String state;              // IDLE / PREPARE / RUNNING / PAUSE / FINISH / FAILED / ...
  int stgCur = -1;           // Bambu stage number (-1 / 255 = none, 0 = printing)
  String stgName;            // Bambuddy's human-readable stage name
  String gcodeFile;          // the running job's file ("/usr/etc/print/…" for the printer's own)
  String subtaskName;        // the running job's name
  bool valid = false;
};

// What Bambuddy says about an API key (GET /api/v1/auth/me).
struct KeyCheck {
  bool checked = false;   // Bambuddy answered the question at all
  bool valid = false;     // the key is accepted
  bool authOff = false;   // Bambuddy's login is switched off: any key works, none is checked
  bool canRead = false;   // "Read Status" → printers:read (status polls)
  bool canClear = false;  // "Control Printer" → printers:clear_plate (the button)
  String owner;           // the key's owner as Bambuddy reports it
};

// One calibration Bambuddy has planned or started by itself (its maintenance
// plan, GET /maintenance/runs/active).
struct CaliRun {
  int id = 0;
  String name;            // the maintenance type's name
  String action;          // "calibration" / "motion_precision" (vision encoder)
  String reason;          // what a waiting one waits for, "" = nothing (yet)
  float bed = -1;         // bed temperature now, and …
  float below = -1;       // … what it has to fall below; -1 = not said
};
// Where one printer stands in that list.
struct CaliLine {
  bool running = false;   // "now" is on the printer
  bool pending = false;   // "next" is the first one waiting
  CaliRun now, next;
};

class Bambuddy {
 public:
  // Uses the given host/key (connection test from the web UI) …
  ApiResult getPrinters(JsonDocument &doc, const String &host, const String &key);
  ApiResult checkKey(const String &host, const String &key, KeyCheck &out);
  // Is Bambuddy's login switched on? (public GET /auth/status)
  ApiResult authEnabled(const String &host, const String &key, bool &enabled);
  // … or the stored configuration.
  ApiResult getStatus(int printerId, PrinterStatus &out);
  ApiResult clearPlate(int printerId);
  // Fills out[k] for printer ids[k]. HTTP 404: this Bambuddy does not start
  // calibrations by itself.
  ApiResult getCalibrations(const int *ids, int n, CaliLine *out);

 private:
  // With streamDoc/filter set, a 2xx body is parsed straight from the socket
  // (only the filtered fields are kept), so the size of the document does not
  // matter. Without them the body is read into memory (bounded).
  ApiResult request(bool post, const String &path, String *bodyOut,
                    const String &host, const String &key, uint32_t timeoutMs,
                    JsonDocument *streamDoc = nullptr, JsonDocument *filter = nullptr);
  String resolveHost(const String &hostPort);
  String _mdnsName, _mdnsIp;
  uint32_t _mdnsAt = 0;
};

extern Bambuddy bambuddy;
