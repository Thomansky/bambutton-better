#include "Station.h"
#include "Settings.h"

static const uint32_t SHORT_PRESS_MS = 1500;  // released within this: clear plate
static const uint32_t LONG_PRESS_MS = 5000;   // held this long: open the setup network

static const uint16_t FULL = 1023;            // 10-bit PWM
static const uint32_t PWM_HZ = 5000;          // well above flicker, fine for a plain LED
static const uint32_t BREATHE_MS = 3000;      // one fade up and down
static const uint32_t CALI_NEXT_MS = 2400;    // one "3 quick + 1 short" cycle
static const uint32_t RAMP_MS = 1000;         // one dark-to-bright ramp: a job is starting
static const uint32_t PAUSE_CYCLE_MS = 2000;  // paused: 1.5 s on, 0.5 s off (the plate blink is 0.4 s / 0.4 s)
static const uint32_t PAUSE_ON_MS = 1500;
static const uint32_t FB_OK_MS = 880;         // two calm blinks, 220 ms on and off
static const uint32_t FB_FAIL_MS = 1500;      // flicker

void Station::begin(int idx, int ledPin, int buttonPin, int printerId_) {
  index = idx;
  _led = ledPin;
  _btn = buttonPin;
  printerId = printerId_;
  active = printerId > 0;
  // One LEDC channel per station (the C3 has six); the pin is routed to the
  // PWM peripheral from here on, so only writeLevel() may drive it.
  _channel = idx;
  ledcSetup(_channel, PWM_HZ, 10);
  ledcAttachPin(_led, _channel);
  writeLevel(0);
  pinMode(_btn, INPUT_PULLDOWN);  // button pulls the pin to 3V3 when pressed
  _stable = (digitalRead(_btn) == HIGH);
}

void Station::writeLevel(uint16_t level) {
  if (_channel < 0) return;
  if ((int)level == _level) return;  // the LED runs every loop pass; skip no-op writes
  _level = level;
  ledcWrite(_channel, level);
}

void Station::pollButton() {
  if (_btn < 0) return;
  bool raw = (digitalRead(_btn) == HIGH);
  uint32_t now = millis();
  if (raw != _stable) {
    if (_changeStart == 0) {
      _changeStart = now ? now : 1;
    } else if (now - _changeStart >= 40) {  // 40 ms debounce
      _stable = raw;
      _changeStart = 0;
      if (raw) {
        _pressedAt = now ? now : 1;  // pressed: decide on release (or at 5 s)
        _longFired = false;
      } else if (_pressedAt && !_longFired && now - _pressedAt < SHORT_PRESS_MS) {
        _pending = true;             // released quickly: a normal press
      }
    }
  } else {
    _changeStart = 0;
  }
  // Still held after 5 s: fire the long press once while the finger is
  // still on the button, so the LED can acknowledge it right away.
  if (_stable && _pressedAt && !_longFired && now - _pressedAt >= LONG_PRESS_MS) {
    _longFired = true;
    _longPending = true;
  }
}

bool Station::consumePress() {
  if (!_pending) return false;
  _pending = false;
  return true;
}

bool Station::consumeLongPress() {
  if (!_longPending) return false;
  _longPending = false;
  return true;
}

void Station::identify(uint32_t durationMs) {
  _identifyAt = millis();
  _identifyMs = durationMs;
  _identify = true;
}

void Station::feedback(bool ok) {
  _fbOk = ok;
  _fbAt = millis();
  _fb = true;
}

// Time since a start another task may have stamped a moment after "now" was
// read: that is "just started", not 49 days ago.
static uint32_t since(uint32_t now, uint32_t start) {
  uint32_t d = now - start;
  return (int32_t)d < 0 ? 0 : d;
}

// Slow fade up and down. A triangle wave squared approximates the eye's
// response, so the light seems to swell evenly instead of jumping at the
// bottom; a small floor keeps the LED from looking switched off.
static uint16_t breathe(uint32_t now) {
  uint32_t p = now % BREATHE_MS;
  uint32_t half = BREATHE_MS / 2;
  uint32_t tri = p < half ? p : BREATHE_MS - p;  // 0 .. half
  uint32_t lin = tri * 1000UL / half;            // 0 .. 1000
  uint32_t level = 20 + (lin * lin / 1000UL) * (FULL - 20) / 1000UL;
  return (uint16_t)level;
}

// Dark to full in one second, then dark again and repeat: "a job is about to
// start". The sudden drop tells it from the calibration's smooth breathing.
static uint16_t ramp(uint32_t now) {
  uint32_t lin = (now % RAMP_MS) * 1000UL / RAMP_MS;  // 0 .. 999
  return (uint16_t)((lin * lin / 1000UL) * FULL / 1000UL);
}

// Three quick flashes, a pause, one short flash, a longer pause: unlike the
// even 400 ms blink of a plain plate release, so "the next press starts a
// calibration" is told apart at a glance.
static bool caliNextOn(uint32_t now) {
  uint32_t p = now % CALI_NEXT_MS;
  if (p < 600) return (p % 240) < 120;  // 0-120, 240-360, 480-600 ms
  return p >= 1000 && p < 1090;
}

void Station::updateLed(uint32_t now) {
  if (_led < 0) return;
  if (_identify && since(now, _identifyAt) >= _identifyMs) _identify = false;
  if (_fb && since(now, _fbAt) >= (_fbOk ? FB_OK_MS : FB_FAIL_MS)) _fb = false;
  uint8_t m = mode;  // read once: the worker task may change it meanwhile
  bool on;
  if (_identify) {
    on = ((since(now, _identifyAt) / 150) % 2) == 0;  // fast blink: "this is the one"
  } else if (_fb) {
    uint32_t t = since(now, _fbAt);
    on = _fbOk ? ((t / 220) % 2) == 0     // two calm blinks: accepted
               : ((t / 45) % 2) == 0;     // flicker: rejected / failed
  } else if (!active) {
    on = false;                           // no printer assigned -> dark
  } else if (busy) {
    on = ((now / 80) % 2) == 0;           // very fast: request in flight
  } else if (m == LED_NOLINK) {
    on = (now % 2000) < 70;               // heartbeat blip: no connection
  } else if (m == LED_CALI_RUN) {
    writeLevel(breathe(now));             // calibrating, or about to
    return;
  } else if (m == LED_CALI_NEXT) {
    on = caliNextOn(now);                 // releasing the plate starts a calibration
  } else if (m == LED_AWAIT) {
    on = ((now / 400) % 2) == 0;          // releasing the plate lets the next print start
  } else if (m == LED_PREPARING) {
    writeLevel(ramp(now));                // a job is starting (idle setting "follows printer status")
    return;
  } else if (m == LED_PRINTING) {
    on = true;
  } else if (m == LED_PAUSED) {
    on = (now % PAUSE_CYCLE_MS) < PAUSE_ON_MS;
  } else if (idleMode == IDLE_ON) {
    on = true;
  } else if (idleMode == IDLE_OFF || idleMode == IDLE_STATUS) {
    on = false;                           // "follows printer status": dark while nothing happens
  } else {
    on = chamberLight;                    // follow the chamber light
  }
  writeLevel(on ? FULL : 0);
}
