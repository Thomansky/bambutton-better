#include "Station.h"
#include "Settings.h"

static const uint32_t SHORT_PRESS_MS = 1500;  // released within this: clear plate
static const uint32_t LONG_PRESS_MS = 5000;   // held this long: open the setup network

static const uint16_t FULL = 1023;            // 10-bit PWM
static const uint32_t PWM_HZ = 5000;          // well above flicker, fine for a plain LED
static const uint32_t BREATHE_MS = 3000;      // one fade up and down
static const uint32_t CODE_MS = 2400;         // one "3 quick + 1 short" cycle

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
  _identifyUntil = millis() + durationMs;
  if (_identifyUntil == 0) _identifyUntil = 1;
}

void Station::feedback(bool ok) {
  _fbOk = ok;
  _fbUntil = millis() + (ok ? 900 : 1500);
  if (_fbUntil == 0) _fbUntil = 1;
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

// "3 quick flashes, pause, 1 short flash, long pause": distinct from every
// regular blink, readable from across the room.
static bool calibrationCode(uint32_t now) {
  uint32_t p = now % CODE_MS;
  if (p < 600) return (p / 120) % 2 == 0;  // on 0-120, 240-360, 480-600
  if (p >= 1000 && p < 1090) return true;  // the short one
  return false;
}

void Station::updateLed(uint32_t now) {
  if (_led < 0) return;
  bool on;
  // Forget expired deadlines: an old "until" compared as a signed difference
  // looks like the future again after 24.8 days and would bring the identify
  // blink or the feedback flicker back for weeks.
  if (_identifyUntil != 0 && (int32_t)(_identifyUntil - now) <= 0) _identifyUntil = 0;
  if (_fbUntil != 0 && (int32_t)(_fbUntil - now) <= 0) _fbUntil = 0;
  if (_identifyUntil != 0 && (int32_t)(_identifyUntil - now) > 0) {
    on = ((now / 150) % 2) == 0;          // fast blink: "this is the one"
  } else if (_fbUntil != 0 && (int32_t)(_fbUntil - now) > 0) {
    on = _fbOk ? ((now / 220) % 2) == 0   // two calm blinks: accepted
               : ((now / 45) % 2) == 0;   // flicker: rejected / failed
  } else if (!active) {
    on = false;                           // no printer assigned -> dark
  } else if (busy) {
    on = ((now / 80) % 2) == 0;           // very fast: request in flight
  } else if (noLink) {
    on = (now % 2000) < 70;               // heartbeat blip: no connection
  } else if (caliRunning || caliReleased) {
    writeLevel(breathe(now));             // calibrating (or about to)
    return;
  } else if (awaiting && caliAhead) {
    on = calibrationCode(now);            // plate to clear, then a calibration
  } else if (awaiting) {
    on = ((now / 400) % 2) == 0;          // slow blink: plate needs clearing
  } else if (idleMode == IDLE_ON) {
    on = true;
  } else if (idleMode == IDLE_OFF) {
    on = false;
  } else {
    on = chamberLight;                    // follow the chamber light
  }
  writeLevel(on ? FULL : 0);
}
