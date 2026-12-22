// Just enough of the Arduino core to run the real firmware on a PC, with a
// simulated clock (see ../sim.cpp).
#pragma once
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <algorithm>
#include <functional>
#include <map>
#include <string>
#include <vector>

typedef uint8_t byte;
#define HIGH 1
#define LOW 0
#define INPUT_PULLDOWN 9
#define PROGMEM
#define F(x) (x)

class String {
 public:
  String() {}
  String(const char *c) : s(c ? c : "") {}
  String(const std::string &c) : s(c) {}
  explicit String(int v) : s(std::to_string(v)) {}
  explicit String(unsigned v) : s(std::to_string(v)) {}
  explicit String(long v) : s(std::to_string(v)) {}
  explicit String(unsigned long v) : s(std::to_string(v)) {}
  const char *c_str() const { return s.c_str(); }
  size_t length() const { return s.size(); }
  bool isEmpty() const { return s.empty(); }
  bool reserve(size_t) { return true; }
  bool concat(const char *c) { s += c; return true; }
  bool concat(const char *c, size_t n) { s.append(c, n); return true; }
  bool concat(char c) { s += c; return true; }
  char operator[](size_t i) const { return i < s.size() ? s[i] : 0; }
  char &operator[](size_t i) { return s[i]; }
  String &operator+=(const String &o) { s += o.s; return *this; }
  String &operator+=(const char *o) { s += o ? o : ""; return *this; }
  String &operator+=(char c) { s += c; return *this; }
  bool operator==(const String &o) const { return s == o.s; }
  bool operator==(const char *o) const { return s == (o ? o : ""); }
  bool operator!=(const String &o) const { return s != o.s; }
  bool operator!=(const char *o) const { return !(*this == o); }
  bool equalsIgnoreCase(const String &o) const { return !strcasecmp(s.c_str(), o.s.c_str()); }
  bool startsWith(const char *p) const { return s.compare(0, strlen(p), p) == 0; }
  bool endsWith(const char *p) const { size_t n = strlen(p); return s.size() >= n && s.compare(s.size() - n, n, p) == 0; }
  int indexOf(char c, int from = 0) const { auto p = s.find(c, from); return p == std::string::npos ? -1 : (int)p; }
  int indexOf(const char *c, int from = 0) const { auto p = s.find(c, from); return p == std::string::npos ? -1 : (int)p; }
  int lastIndexOf(char c) const { auto p = s.rfind(c); return p == std::string::npos ? -1 : (int)p; }
  String substring(size_t a) const { return a >= s.size() ? String() : String(s.substr(a)); }
  String substring(size_t a, size_t b) const { return a >= s.size() || b <= a ? String() : String(s.substr(a, b - a)); }
  void remove(size_t i) { if (i < s.size()) s.erase(i); }
  void remove(size_t i, size_t n) { if (i < s.size()) s.erase(i, n); }
  void trim() {
    size_t a = 0, b = s.size();
    while (a < b && isspace((unsigned char)s[a])) a++;
    while (b > a && isspace((unsigned char)s[b - 1])) b--;
    s = s.substr(a, b - a);
  }
  void toLowerCase() { for (auto &c : s) c = tolower((unsigned char)c); }
  long toInt() const { return atol(s.c_str()); }
  std::string s;
};
inline String operator+(const String &a, const String &b) { return String(a.s + b.s); }
inline String operator+(const String &a, const char *b) { return String(a.s + (b ? b : "")); }
inline String operator+(const char *a, const String &b) { return String(std::string(a) + b.s); }

class Print {
 public:
  virtual ~Print() {}
  virtual size_t write(uint8_t) { return 1; }
};
class Printable {
 public:
  virtual size_t printTo(Print &p) const = 0;
};
class Stream : public Print {
 public:
  virtual int available() { return 0; }
  virtual int read() { return -1; }
  virtual size_t readBytes(char *b, size_t n) {
    size_t k = 0;
    for (int c; k < n && (c = read()) >= 0;) b[k++] = (char)c;
    return k;
  }
  void setTimeout(unsigned long) {}
};
extern bool simLog;  // print the firmware's own log lines
class HWCDC : public Stream {
 public:
  void begin(long) {}
  void flush() {}
  void println(const char *s) { if (simLog) printf("      | %s\n", s); }
  void println(const String &s) { println(s.c_str()); }
  int printf(const char *f, ...) __attribute__((format(printf, 2, 3))) {
    if (!simLog) return 0;
    va_list a;
    va_start(a, f);
    ::printf("      | ");
    int n = vprintf(f, a);
    va_end(a);
    return n;
  }
};
extern HWCDC Serial;

class IPAddress {
 public:
  IPAddress(uint32_t v = 0) : v(v) {}
  operator uint32_t() const { return v; }
  String toString() const { return "192.168.4.1"; }
  uint32_t v;
};

uint32_t millis();
void delay(uint32_t ms);
int digitalRead(int pin);
inline void pinMode(int, int) {}
inline void ledcSetup(int, uint32_t, int) {}
void ledcAttachPin(int pin, int channel);
void ledcWrite(int channel, uint32_t duty);

struct EspClass {
  uint32_t getFreeHeap() { return 200000; }
  uint32_t getMinFreeHeap() { return 150000; }
  [[noreturn]] void restart();
};
extern EspClass ESP;

// FreeRTOS: one simulated task at a time, so locks are always free.
typedef void *SemaphoreHandle_t;
typedef void *TaskHandle_t;
#define portMAX_DELAY 0xffffffffu
#define pdMS_TO_TICKS(x) (x)
#define pdTRUE 1
inline SemaphoreHandle_t xSemaphoreCreateMutex() { static int m; return &m; }
inline int xSemaphoreTake(SemaphoreHandle_t, uint32_t) { return 1; }
inline int xSemaphoreGive(SemaphoreHandle_t) { return 1; }
inline void vTaskDelay(uint32_t ms) { delay(ms); }
int xTaskCreate(void (*fn)(void *), const char *name, int, void *, int, TaskHandle_t *);
