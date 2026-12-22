#pragma once
#include <Arduino.h>
#include <WiFi.h>
enum { HTTPC_DISABLE_FOLLOW_REDIRECTS, HTTPC_ERROR_CONNECTION_REFUSED = -1, HTTPC_ERROR_READ_TIMEOUT = -11 };
// Answered by the simulated Bambuddy.
int simHttp(bool post, const std::string &path, std::string &body, uint32_t timeoutMs);
class HTTPClient {
 public:
  void setConnectTimeout(int) {}
  void setTimeout(uint32_t t) { timeout = t; }
  void setReuse(bool) {}
  void useHTTP10(bool) {}
  void setUserAgent(const char *) {}
  void setFollowRedirects(int) {}
  void collectHeaders(const char **, int) {}
  bool begin(WiFiClient &c, const String &u) { client = &c; url = u.s; return true; }
  void addHeader(const char *, const String &) {}
  int run(bool post) {
    size_t p = url.find("/api/v1");
    std::string body;
    int code = simHttp(post, url.substr(p + 7), body, timeout);
    client->data = body;
    client->pos = 0;
    return code;
  }
  int GET() { return run(false); }
  int POST(const String &) { return run(true); }
  int getSize() { return (int)client->data.size(); }
  String header(const char *) { return String(); }
  String getString() { return String(client->data); }
  Stream &getStream() { return *client; }
  void end() {}
  static String errorToString(int) { return "error"; }
  WiFiClient *client = nullptr;
  std::string url;
  uint32_t timeout = 5000;
};
