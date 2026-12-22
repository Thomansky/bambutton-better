#pragma once
#include <Arduino.h>
#define UPDATE_SIZE_UNKNOWN 0xffffffffu
struct UpdateClass {
  bool isRunning() { return false; }
  bool begin(size_t) { return false; }
  size_t write(uint8_t *, size_t) { return 0; }
  bool end(bool) { return false; }
  void abort() {}
  bool hasError() { return false; }
  const char *errorString() { return ""; }
};
static UpdateClass Update;
