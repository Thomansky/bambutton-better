#include "TlsClient.h"
#include "Settings.h"
#include <lwip/sockets.h>
#include <errno.h>
#include <esp_random.h>

#include <wolfssl/wolfcrypt/settings.h>
#include <wolfssl/ssl.h>
#include <wolfssl/error-ssl.h>
#include <wolfssl/wolfcrypt/error-crypt.h>

// Mozilla root CAs (curl.se/ca/cacert.pem), embedded via platformio.ini.
extern const uint8_t caPemStart[] asm("_binary_certs_cacrt_all_pem_start");
extern const uint8_t caPemEnd[] asm("_binary_certs_cacrt_all_pem_end");

// wolfSSL's random source (CUSTOM_RAND_GENERATE_BLOCK in include/user_settings.h).
extern "C" int bambutton_rng_block(unsigned char *out, unsigned int sz) {
  esp_fill_random(out, sz);
  return 0;
}

static int ioRecv(WOLFSSL *, char *buf, int sz, void *ctx) {
  return static_cast<TlsClient *>(ctx)->sockRecv(buf, sz);
}
static int ioSend(WOLFSSL *, char *buf, int sz, void *ctx) {
  return static_cast<TlsClient *>(ctx)->sockSend(buf, sz);
}

// One context for the life of the board: the CA list is parsed once.
static WOLFSSL_CTX *sharedCtx(String &err) {
  static WOLFSSL_CTX *ctx = nullptr;
  if (ctx) return ctx;
  wolfSSL_Init();
  WOLFSSL_CTX *c = wolfSSL_CTX_new(wolfSSLv23_client_method());  // TLS 1.2 and 1.3
  if (!c) {
    err = "wolfSSL: kein Speicher für den TLS-Kontext / out of memory for the TLS context";
    return nullptr;
  }
  wolfSSL_CTX_SetMinVersion(c, WOLFSSL_TLSV1_2);
  // Skip roots wolfSSL cannot parse instead of failing the whole list.
  int rc = wolfSSL_CTX_load_verify_buffer_ex(c, caPemStart, caPemEnd - caPemStart, WOLFSSL_FILETYPE_PEM,
                                             0, WOLFSSL_LOAD_FLAG_IGNORE_ERR);
  if (rc != WOLFSSL_SUCCESS) {
    err = String("wolfSSL: CA-Liste nicht ladbar / cannot load CA list (") + rc + ")";
    wolfSSL_CTX_free(c);
    return nullptr;
  }
  wolfSSL_CTX_set_verify(c, WOLFSSL_VERIFY_PEER, nullptr);
  wolfSSL_SetIORecv(c, ioRecv);
  wolfSSL_SetIOSend(c, ioSend);
  Serial.printf("[tls] wolfSSL %s, CA-Liste geladen, Heap frei %u B\n", wolfSSL_lib_version(),
                (unsigned)ESP.getFreeHeap());
  ctx = c;
  return ctx;
}

TlsClient::TlsClient() {}

TlsClient::~TlsClient() { stop(); }

int TlsClient::connect(IPAddress ip, uint16_t port) { return connect(ip, port, _timeout); }
int TlsClient::connect(const char *host, uint16_t port) { return connect(host, port, _timeout); }

int TlsClient::connect(IPAddress ip, uint16_t port, int32_t timeoutMs) {
  // An IP address cannot match a certificate name; refuse rather than skip the check.
  _error = tr("https braucht einen Domainnamen, keine IP-Adresse", "https needs a domain name, not an IP address");
  return 0;
}

int TlsClient::connect(const char *host, uint16_t port, int32_t timeoutMs) {
  stop();
  _error = "";
  // Resolve first, so a DNS failure is not reported as a TCP failure.
  IPAddress ip;
  if (!WiFi.hostByName(host, ip) || (uint32_t)ip == 0) {
    _error = String(tr("Name nicht auflösbar (DNS): ", "Cannot resolve name (DNS): ")) + host +
             tr(" — DNS-Server: ", " — DNS server: ") + WiFi.dnsIP().toString();
    Serial.printf("[tls] DNS %s fehlgeschlagen (DNS-Server %s)\n", host, WiFi.dnsIP().toString().c_str());
    return 0;
  }
  errno = 0;
  if (!WiFiClient::connect(ip, port, timeoutMs)) {
    int e = errno;
    _error = String(tr("Keine TCP-Verbindung zu ", "No TCP connection to ")) + host + " (" + ip.toString() + ":" +
             port + ", errno " + e + " " + strerror(e) + ")";
    Serial.printf("[tls] TCP %s -> %s:%u fehlgeschlagen: errno %d %s (GW %s)\n", host, ip.toString().c_str(), port, e,
                  strerror(e), WiFi.gatewayIP().toString().c_str());
    return 0;
  }
  Serial.printf("[tls] TCP %s -> %s:%u ok\n", host, ip.toString().c_str(), port);
  if (!handshake(host)) {
    stop();
    return 0;
  }
  return 1;
}

int TlsClient::handshake(const char *host) {
  WOLFSSL_CTX *ctx = sharedCtx(_error);
  if (!ctx) return 0;
  _ssl = wolfSSL_new(ctx);
  if (!_ssl) {
    _error = tr("wolfSSL: kein Speicher für die Verbindung", "wolfSSL: out of memory for the connection");
    return 0;
  }
  wolfSSL_SetIOReadCtx(_ssl, this);
  wolfSSL_SetIOWriteCtx(_ssl, this);
  wolfSSL_UseSNI(_ssl, WOLFSSL_SNI_HOST_NAME, host, strlen(host));
  wolfSSL_check_domain_name(_ssl, host);  // certificate must name this host
  wolfSSL_UseSupportedCurve(_ssl, WOLFSSL_ECC_X25519);
  wolfSSL_UseSupportedCurve(_ssl, WOLFSSL_ECC_SECP256R1);
  wolfSSL_UseSupportedCurve(_ssl, WOLFSSL_ECC_SECP384R1);

  uint32_t t0 = millis();
  int rc = wolfSSL_connect(_ssl);
  if (rc != WOLFSSL_SUCCESS) {
    describe(wolfSSL_get_error(_ssl, rc));
    Serial.printf("[tls] %s: Handshake fehlgeschlagen: %s\n", host, _error.c_str());
    return 0;
  }
  Serial.printf("[tls] %s: %s %s in %u ms, Heap frei %u B\n", host, wolfSSL_get_version(_ssl),
                wolfSSL_get_cipher_name(_ssl), (unsigned)(millis() - t0), (unsigned)ESP.getFreeHeap());
  return 1;
}

void TlsClient::describe(int err) {
  char buf[80];
  wolfSSL_ERR_error_string_n(err, buf, sizeof(buf));
  String why;
  switch (err) {
    case ASN_NO_SIGNER_E:
      why = tr("Zertifikat stammt nicht von einer öffentlichen CA (selbstsigniert?)",
               "certificate is not from a public CA (self-signed?)");
      break;
    case ASN_SIG_CONFIRM_E:
      why = tr("Zertifikatssignatur ungültig", "certificate signature is invalid");
      break;
    case DOMAIN_NAME_MISMATCH:
      why = tr("Zertifikat passt nicht zum Namen", "certificate does not match the name");
      break;
    case VERSION_ERROR:
    case MATCH_SUITE_ERROR:
      why = tr("Server und Board finden keine gemeinsame TLS-Version/Verschlüsselung",
               "server and board share no TLS version/cipher");
      break;
    case SOCKET_ERROR_E:
    case SOCKET_PEER_CLOSED_E:
      why = tr("Verbindung während des TLS-Aufbaus abgebrochen", "connection dropped during the TLS handshake");
      break;
    case MEMORY_E:
      why = tr("zu wenig Speicher", "out of memory");
      break;
    default:
      why = buf;
  }
  _error = why + " (wolfSSL " + String(err) + ")";
}

String TlsClient::version() const { return _ssl ? wolfSSL_get_version(_ssl) : ""; }
String TlsClient::cipher() const { return _ssl ? wolfSSL_get_cipher_name(_ssl) : ""; }

// Blocking socket I/O, bounded by the SO_RCVTIMEO/SO_SNDTIMEO that
// WiFiClient::connect and setTimeout() put on the socket.
int TlsClient::sockRecv(char *buf, int sz) {
  int n = lwip_recv(fd(), buf, sz, 0);
  if (n > 0) return n;
  if (n == 0) return WOLFSSL_CBIO_ERR_CONN_CLOSE;
  if (errno == EAGAIN || errno == EWOULDBLOCK) return WOLFSSL_CBIO_ERR_TIMEOUT;
  if (errno == EINTR) return WOLFSSL_CBIO_ERR_ISR;
  if (errno == ECONNRESET) return WOLFSSL_CBIO_ERR_CONN_RST;
  return WOLFSSL_CBIO_ERR_GENERAL;
}

int TlsClient::sockSend(const char *buf, int sz) {
  int n = lwip_send(fd(), buf, sz, 0);
  if (n > 0) return n;
  if (errno == EAGAIN || errno == EWOULDBLOCK) return WOLFSSL_CBIO_ERR_TIMEOUT;
  if (errno == EINTR) return WOLFSSL_CBIO_ERR_ISR;
  if (errno == EPIPE || errno == ECONNRESET) return WOLFSSL_CBIO_ERR_CONN_CLOSE;
  return WOLFSSL_CBIO_ERR_GENERAL;
}

size_t TlsClient::write(uint8_t b) { return write(&b, 1); }

size_t TlsClient::write(const uint8_t *buf, size_t size) {
  if (!_ssl || size == 0) return 0;
  int n = wolfSSL_write(_ssl, buf, (int)size);
  return n > 0 ? (size_t)n : 0;
}

int TlsClient::available() {
  if (!_ssl) return 0;
  int n = wolfSSL_pending(_ssl) + (_peeked >= 0 ? 1 : 0);
  if (n > 0) return n;
  // Nothing decrypted yet: if the socket has bytes, decrypt the next record.
  char probe;
  if (lwip_recv(fd(), &probe, 1, MSG_PEEK | MSG_DONTWAIT) <= 0) return 0;
  uint8_t b;
  if (wolfSSL_peek(_ssl, &b, 1) <= 0) return 0;  // e.g. a TLS 1.3 session ticket, no data
  return wolfSSL_pending(_ssl);
}

int TlsClient::read() {
  uint8_t b;
  return read(&b, 1) == 1 ? b : -1;
}

int TlsClient::read(uint8_t *buf, size_t size) {
  if (!_ssl || size == 0) return -1;
  size_t got = 0;
  if (_peeked >= 0) {
    buf[got++] = (uint8_t)_peeked;
    _peeked = -1;
  }
  if (got < size && available() > 0) {
    int n = wolfSSL_read(_ssl, buf + got, (int)(size - got));
    if (n > 0) got += n;
  }
  return got > 0 ? (int)got : -1;
}

int TlsClient::peek() {
  if (_peeked < 0) {
    uint8_t b;
    if (available() <= 0 || wolfSSL_read(_ssl, &b, 1) != 1) return -1;
    _peeked = b;
  }
  return _peeked;
}

void TlsClient::flush() {}

uint8_t TlsClient::connected() {
  if (!_ssl) return 0;
  if (_peeked >= 0 || wolfSSL_pending(_ssl) > 0) return 1;
  return WiFiClient::connected();
}

void TlsClient::stop() {
  if (_ssl) {
    wolfSSL_free(_ssl);  // no close_notify: HTTP/1.0 bodies are length- or close-delimited
    _ssl = nullptr;
  }
  _peeked = -1;
  WiFiClient::stop();
}
