#pragma once
#include <Arduino.h>
#include "LedLogic.h"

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
//   cali run    slow fade up and down (3 s)      the printer calibrates, or will by
//                                                itself now that the plate is released
//   cali next   3 quick + 1 short flash (2.4 s)  plate waits, and releasing it starts
//                                                a calibration Bambuddy has planned
//   awaiting    400 ms blink                     plate waits, and releasing it lets
//                                                the next print start
//   preparing   1 s ramp dark -> bright, repeats a job is starting (stage not 0: heating, levelling …)
//   printing    steady on                        a job runs
//   paused      1.5 s on, 0.5 s off              a job is paused
//   idle        chamber light / on / off / dark  (configurable)
// The last three need the idle setting "follows printer status" (IDLE_STATUS);
// it also keeps the idle LED dark. Which pattern applies is decided in
// LedLogic.h (decideLed).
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
  volatile uint8_t mode = LED_NOLINK;   // LedMode: what the printer's status means
  volatile bool chamberLight = false;   // off while the printer is offline
  volatile bool busy = false;           // a clear-plate call is in flight
  volatile bool online = false;         // printer connected to Bambuddy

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
  // Flag, start and length instead of an end time: "end - now" as a signed
  // number looks like the future again after 24.8 days.
  volatile bool _identify = false;
  volatile uint32_t _identifyAt = 0, _identifyMs = 0;
  volatile bool _fb = false, _fbOk = false;
  volatile uint32_t _fbAt = 0;
  int _level = -1;
};
