#pragma once
#include <Arduino.h>
// Settings start out as the test wants them: PREF values by key.
extern std::map<std::string, std::string> simPrefs;
class Preferences {
 public:
  bool begin(const char *, bool) { return true; }
  void end() {}
  String getString(const char *k, const char *d) { auto i = simPrefs.find(k); return i == simPrefs.end() ? String(d) : String(i->second); }
  String getString(const char *k, const String &d) { return getString(k, d.c_str()); }
  long num(const char *k, long d) { auto i = simPrefs.find(k); return i == simPrefs.end() ? d : atol(i->second.c_str()); }
  int getInt(const char *k, int d = 0) { return (int)num(k, d); }
  unsigned getUInt(const char *k, unsigned d = 0) { return (unsigned)num(k, d); }
  uint8_t getUChar(const char *k, uint8_t d = 0) { return (uint8_t)num(k, d); }
  int8_t getChar(const char *k, int8_t d = 0) { return (int8_t)num(k, d); }
  bool getBool(const char *k, bool d = false) { return num(k, d) != 0; }
  bool isKey(const char *k) { return simPrefs.count(k) > 0; }
  void putString(const char *k, const String &v) { simPrefs[k] = v.s; }
  void putInt(const char *k, int v) { simPrefs[k] = std::to_string(v); }
  void putUInt(const char *k, unsigned v) { simPrefs[k] = std::to_string(v); }
  void putUChar(const char *k, uint8_t v) { simPrefs[k] = std::to_string(v); }
  void putChar(const char *k, int8_t v) { simPrefs[k] = std::to_string(v); }
  void putBool(const char *k, bool v) { simPrefs[k] = std::to_string(v); }
};
