#pragma once
#include <Arduino.h>

// One physical button + LED, bound to one Bambuddy printer.
//
// Button: a short press (released within 1.5 s) clears the plate; holding
// for 5 s opens the setup network (reported via consumeLongPress). Presses
// between those two lengths do nothing.
//
// The LED is driven by PWM (LEDC), so it can fade as well as blink.
//
// LED vocabulary (single colour, so patterns are kept clearly distinct),
// highest priority first:
//   identify    150 ms blink for a few seconds   "this is the one" (web UI, long press)
//   feedback    2 calm blinks = accepted, 1.5 s flicker = rejected/failed
//   busy         80 ms blink                     clear-plate request in flight
//   no link     short blip every 2 s             no Wi-Fi / Bambuddy unreachable
//   calibrating slow fade up and down (3 s)      a calibration is running, or the
//                                                plate was released and the next
//                                                start calibrates
//   cali ahead  3 quick flashes, pause, 1 short  plate needs clearing AND the next
//               flash, long pause (2.4 s cycle)  job starts with a calibration
//   awaiting    400 ms blink                     plate needs clearing
//   idle        chamber light / on / off         (configurable)
class Station {
 public:
  void begin(int idx, int ledPin, int buttonPin, int printerId);
  void pollButton();               // call often — debounced edge detection
  void updateLed(uint32_t nowMs);  // call often — time based, no timers needed
  void identify(uint32_t durationMs);
  void feedback(bool ok);          // result of a clear-plate attempt
  bool consumePress();             // true exactly once per short press
  bool consumeLongPress();         // true exactly once per 5 s hold
  bool isPressed() const { return _stable; }

  int index = 0;
  int printerId = 0;
  bool active = false;
  uint8_t idleMode = 0;            // IdleLed from Settings

  // written by the worker task, read by the LED/web code
  volatile bool awaiting = false;
  volatile bool chamberLight = true;
  volatile bool busy = false;      // a clear-plate call is in flight
  volatile bool noLink = false;    // Wi-Fi down or Bambuddy not answering
  volatile bool online = true;     // printer connected to Bambuddy
  volatile bool caliAhead = false;     // next job's start calibrates (plate still to clear)
  volatile bool caliRunning = false;   // printer reports a calibration stage right now
  volatile bool caliReleased = false;  // released; the start (with calibration) is on its way

 private:
  void writeLevel(uint16_t level);  // 0..1023

  int _led = -1;
  int _btn = -1;
  int _channel = -1;
  bool _stable = false;
  uint32_t _changeStart = 0;
  uint32_t _pressedAt = 0;
  bool _longFired = false;
  volatile bool _pending = false;
  volatile bool _longPending = false;
  uint32_t _identifyUntil = 0;
  uint32_t _fbUntil = 0;
  bool _fbOk = false;
  int _level = -1;
};
