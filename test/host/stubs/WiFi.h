#pragma once
#include <Arduino.h>
enum { WL_CONNECTED = 3, WL_DISCONNECTED = 6 };
typedef int WiFiEvent_t;
typedef int WiFiEventInfo_t;
class WiFiClient : public Stream {
 public:
  int available() override { return (int)(data.size() - pos); }
  int read() override { return pos < data.size() ? (unsigned char)data[pos++] : -1; }
  int read(uint8_t *b, size_t n) { return (int)readBytes((char *)b, n); }
  bool connected() { return pos < data.size(); }
  IPAddress localIP() { return IPAddress(1); }
  std::string data;
  size_t pos = 0;
};
struct WiFiClass {
  int status();
  IPAddress softAPIP() { return IPAddress(2); }
  int softAPgetStationNum() { return 0; }
  int RSSI() { return -50; }
};
extern WiFiClass WiFi;
