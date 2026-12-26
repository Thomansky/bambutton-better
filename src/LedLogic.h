#pragma once
// What the LED shows for a printer, and why: the one place that decides it.
// The LED, the status page and the tests (test/led_logic_test.cpp) all use
// it, so the light and the page can never tell two different stories.
// No Arduino types in here, so the rules also compile on a PC.
#include <stdint.h>
#include <string.h>
#include <ctype.h>

enum LedMode : uint8_t {
  LED_NONE = 0,    // no printer assigned: dark
  LED_NOLINK,      // Wi-Fi down or Bambuddy not answering
  LED_CALI_RUN,    // the printer calibrates, or is about to without another press
  LED_CALI_NEXT,   // plate waits: releasing it starts a calibration
  LED_AWAIT,       // plate waits: releasing it lets the next print start
  LED_IDLE,        // nothing to do: chamber light / on / off
  // Only with the idle setting "follows printer status" (see decideLed):
  LED_PREPARING,   // a job is starting: heating, levelling, slicing
  LED_PRINTING,    // a job runs
  LED_PAUSED,      // a job is paused
};

// Where a job stands (Bambuddy's state names: IDLE, PREPARE, SLICING, RUNNING,
// PAUSE, FINISH, FAILED).
enum JobPhase : uint8_t { PHASE_NONE = 0, PHASE_PREPARING, PHASE_RUNNING, PHASE_PAUSED };

// The calibration Bambuddy has planned for a printer (its maintenance plan
// starts them by itself, once the plate is released).
struct CaliPlan {
  bool pending = false;  // one waits for its turn …
  bool blocked = false;  // … but not for the plate or the bed: something else runs first
  bool running = false;  // one is on the printer, says Bambuddy
  bool fresh = false;    // … and has been for a short while only
};

struct LedInput {
  bool assigned = false;    // the button has a printer
  bool link = false;        // Bambuddy answers for this printer
  bool connected = false;   // the printer is connected to Bambuddy
  bool working = false;     // … and has a job (preparing, running, paused)
  bool gate = false;        // Bambuddy waits for "plate cleared"
  bool caliJob = false;     // the job is a calibration of the printer's own
  bool showCali = true;     // the calibration display is switched on
  bool showPrint = false;   // idle setting "follows printer status": show the job's phase
  uint8_t phase = PHASE_NONE;
  CaliPlan plan;
};

// Only these states mean there is a job on the printer. "unknown" (Bambuddy
// just restarted) and an empty state do not.
inline bool stateIsWorking(const char *s) {
  return s && (!strcmp(s, "RUNNING") || !strcmp(s, "PRINTING") || !strcmp(s, "PREPARE") ||
               !strcmp(s, "SLICING") || !strcmp(s, "PAUSE"));
}

// The phase of a job from the printer's state and its stage (Bambu's stg_cur).
// Anything that is not a job state (IDLE, FINISH, FAILED, unknown) is PHASE_NONE.
//
// Bambu printers report RUNNING for the whole job, including the start-up:
// heating, homing, levelling, flow calibration, nozzle cleaning. The stage
// tells them apart: 0 = printing, any other number = something else is going
// on. So a RUNNING job with a stage above 0 is still preparing.
//
// `printed` remembers that the stage has been 0 in this job. From then on a
// non-zero stage (a filament change in a multi-colour print, say) no longer
// counts as "starting". It is cleared when the job ends. -1 and 255 mean "no
// stage known": the job counts as printing.
inline uint8_t phaseOf(const char *s, int stage, bool &printed) {
  if (!stateIsWorking(s)) {
    printed = false;
    return PHASE_NONE;
  }
  if (!strcmp(s, "PAUSE")) return PHASE_PAUSED;
  if (!strcmp(s, "PREPARE") || !strcmp(s, "SLICING")) return PHASE_PREPARING;
  if (stage == 0) printed = true;
  if (!printed && stage > 0 && stage < 255) return PHASE_PREPARING;
  return PHASE_RUNNING;
}

inline LedMode decideLed(const LedInput &in) {
  if (!in.assigned) return LED_NONE;
  if (!in.link) return LED_NOLINK;
  if (in.connected && in.working) {
    // A job is on the printer. Whatever the gate says now is left over from
    // before (a print started at the printer or from the slicer does not
    // lower it), and there is no plate to clear while the printer works.
    // A run Bambuddy has just started counts before the job's name arrives;
    // later the name decides, so a run Bambuddy lost track of never makes a
    // print look like a calibration.
    if (in.showCali && (in.caliJob || (in.plan.running && in.plan.fresh))) return LED_CALI_RUN;
    if (in.showPrint) {
      if (in.phase == PHASE_PREPARING) return LED_PREPARING;
      if (in.phase == PHASE_PAUSED) return LED_PAUSED;
      return LED_PRINTING;
    }
    return LED_IDLE;
  }
  if (in.gate) return in.showCali && in.plan.pending ? LED_CALI_NEXT : LED_AWAIT;
  // Plate released: the calibration comes without another press, right away
  // or once the bed has cooled down.
  if (in.showCali && in.connected && (in.plan.running || (in.plan.pending && !in.plan.blocked))) return LED_CALI_RUN;
  return LED_IDLE;
}

// ------------------------------------------------------------ job names

// Compares one reported job name with a list entry the way Bambuddy does:
// without the folder, one print-file suffix, outer blanks and case.
inline bool jobNameIs(const char *value, const char *want) {
  if (!value) return false;
  for (const char *p = value; *p; p++)
    if (*p == '/' || *p == '\\') value = p + 1;
  while (*value == ' ') value++;
  size_t len = strlen(value);
  while (len && value[len - 1] == ' ') len--;
  static const char *const suffixes[] = {".gcode.3mf", ".gcode", ".3mf"};  // longest first
  for (const char *suf : suffixes) {
    size_t n = strlen(suf);
    if (len < n) continue;
    bool same = true;
    for (size_t i = 0; i < n && same; i++) same = tolower((unsigned char)value[len - n + i]) == suf[i];
    if (same) {
      len -= n;
      break;
    }
  }
  if (len != strlen(want)) return false;
  for (size_t i = 0; i < len; i++)
    if (tolower((unsigned char)value[i]) != want[i]) return false;
  return true;
}

// A calibration the printer runs for itself, not the preparation of a print.
// Same rule Bambuddy uses to keep such jobs out of the archive
// (backend/app/utils/print_jobs.py), except the pressure-advance line a print
// lays down before it starts (auto_pa_line_calib_mode): that belongs to the
// print. Names match exactly, as in Bambuddy: "auto" and "calib" are ordinary
// words in a user's own file names.
inline bool isCalibrationJob(const char *file, const char *subtask) {
  // The print's own flow line first: Bambuddy only overwrites fields a push
  // carries, so a /usr/ file name from an earlier calibration could still be
  // standing next to it.
  static const char *const preamble = "auto_pa_line_calib_mode";
  if (jobNameIs(subtask, preamble) || jobNameIs(file, preamble)) return false;
  if (file && !strncmp(file, "/usr/", 5)) return true;  // Bambu's own calibration gcode
  static const char *const names[] = {
      "auto_cali_for_user",          // bed levelling, vibration, motor noise …
      "auto_cali_for_user_param",    // … the same on current firmware, and on A1 / P1
      "calibrate_motion_precision",  // H2 series: vision encoder
      "pa_line_calib_mode",          // manual flow dynamics, line …
      "pa_pattern_calib_mode",       // … and pattern
  };
  for (const char *n : names)
    if (jobNameIs(file, n) || jobNameIs(subtask, n)) return true;
  return false;
}
