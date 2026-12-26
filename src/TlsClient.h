#pragma once
#include <WiFi.h>

#ifdef BAMBUTTON_HOST_SIM
// Host simulator: https requests go to the simulated Bambuddy like http ones.
class TlsClient : public WiFiClient {
 public:
  const String &lastError() const { return _error; }
  String _error;
};
#else

// HTTPS for the Bambuddy requests: wolfSSL over a plain WiFiClient socket.
// HTTPClient takes any WiFiClient, so this only overrides the I/O calls.
// TLS 1.3 and 1.2. The server certificate is checked against the Mozilla CA
// list (certs/cacrt_all.pem): chain and host name, not dates (no clock).
class TlsClient : public WiFiClient {
 public:
  TlsClient();
  ~TlsClient() override;

  int connect(IPAddress ip, uint16_t port) override;
  int connect(IPAddress ip, uint16_t port, int32_t timeoutMs) override;
  int connect(const char *host, uint16_t port) override;
  int connect(const char *host, uint16_t port, int32_t timeoutMs) override;
  size_t write(uint8_t b) override;
  size_t write(const uint8_t *buf, size_t size) override;
  int available() override;
  int read() override;
  int read(uint8_t *buf, size_t size) override;
  int peek() override;
  void flush() override;
  void stop() override;
  uint8_t connected() override;
  operator bool() override { return connected(); }

  // Why the last connect() failed, for the web UI ("" = no TLS error).
  const String &lastError() const { return _error; }
  // Negotiated protocol and cipher after a successful connect.
  String version() const;
  String cipher() const;

  // Raw socket I/O for wolfSSL's callbacks.
  int sockRecv(char *buf, int sz);
  int sockSend(const char *buf, int sz);

 private:
  int handshake(const char *host);
  void describe(int err);

  struct WOLFSSL *_ssl = nullptr;
  int _peeked = -1;     // one byte held back by peek()
  String _error;
};
#endif  // BAMBUTTON_HOST_SIM
