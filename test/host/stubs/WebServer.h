#pragma once
#include <Arduino.h>
#include <WiFi.h>
enum { HTTP_GET, HTTP_POST };
enum { UPLOAD_FILE_START, UPLOAD_FILE_WRITE, UPLOAD_FILE_END, UPLOAD_FILE_ABORTED };
struct HTTPUpload { int status; String filename; size_t totalSize, currentSize; uint8_t *buf; };
class WebServer {
 public:
  WebServer(int) {}
  typedef std::function<void()> Fn;
  void on(const char *p, int, Fn f) { routes[p] = f; }
  void on(const char *p, int, Fn f, Fn) { routes[p] = f; }
  void onNotFound(Fn) {}
  void begin() {}
  void handleClient() {}
  bool hasArg(const char *k) { return args.count(k) > 0; }
  String arg(const char *k) { return args[k]; }
  String hostHeader() { return "board"; }
  void sendHeader(const char *, const String &, bool = false) {}
  void send(int, const char *, const String &b) { reply = b.s; }
  void send_P(int, const char *, const char *b) { reply = b; }
  WiFiClient &client() { return c; }
  HTTPUpload &upload() { return up; }
  // the test's side
  std::string call(const char *path, const std::string &body = "") {
    args.clear();
    if (!body.empty()) args["plain"] = String(body);
    routes[path]();
    return reply;
  }
  std::map<std::string, Fn> routes;
  std::map<std::string, String> args;
  std::string reply;
  WiFiClient c;
  HTTPUpload up;
};
