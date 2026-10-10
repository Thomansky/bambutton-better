#include "OnlineUpdate.h"
#include "Settings.h"
#include "certs.h"
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Update.h>
#include <mbedtls/sha256.h>

OnlineUpdate onlineUpdate;

#define UPDATE_BASE "https://thomansky.github.io/bambutton-better/firmware/"

static const uint32_t FIRST_CHECK_DELAY_MS = 3UL * 60UL * 1000UL;  // after the first connection
static const uint32_t CHECK_EVERY_MS = 24UL * 60UL * 60UL * 1000UL;
static const uint32_t STALL_MS = 20000;                              // no bytes for this long: give up
static const uint32_t TASK_STACK = 16384;

void OnlineUpdate::begin() {
  if (!_mtx) _mtx = xSemaphoreCreateMutex();
}

#define LOCK() xSemaphoreTake(_mtx, portMAX_DELAY)
#define UNLOCK() xSemaphoreGive(_mtx)

// "2.10.1" vs "2.9.0": numeric per part; missing parts count as 0.
int OnlineUpdate::compareVersions(const String &a, const String &b) {
  int ia = 0, ib = 0;
  for (int part = 0; part < 4; part++) {
    long va = 0, vb = 0;
    while (ia < (int)a.length() && isdigit((unsigned char)a[ia])) va = va * 10 + (a[ia++] - '0');
    while (ib < (int)b.length() && isdigit((unsigned char)b[ib])) vb = vb * 10 + (b[ib++] - '0');
    if (va != vb) return va < vb ? -1 : 1;
    if (ia < (int)a.length() && a[ia] == '.') ia++;
    if (ib < (int)b.length() && b[ib] == '.') ib++;
  }
  return 0;
}

void OnlineUpdate::setState(State s) { _state = s; }

void OnlineUpdate::fail(const String &why) {
  LOCK();
  _error = why;
  UNLOCK();
  setState(FAILED);
  Serial.printf("[update] %s\n", why.c_str());
}

// ------------------------------------------------------------------ task

void OnlineUpdate::taskMain(void *arg) {
  OnlineUpdate *self = (OnlineUpdate *)arg;
  self->doCheck();
  if (self->_state == AVAILABLE && self->_wantInstall) self->doInstall();
  self->_wantInstall = false;
  self->_busy = false;
  vTaskDelete(nullptr);
}

bool OnlineUpdate::startCheck() {
  if (_busy || _state == DONE) return false;
  if (WiFi.status() != WL_CONNECTED) {
    fail(tr("Kein WLAN — ein Online-Update braucht die Heimnetz-Verbindung.",
            "No Wi-Fi — an online update needs the home network connection."));
    return false;
  }
  _lastCheckAt = millis();
  _checkedOnce = true;
  setState(CHECKING);
  _busy = true;  // before the task exists, so a second click cannot start another
  if (xTaskCreate(taskMain, "update", TASK_STACK, this, 1, nullptr) != pdPASS) {
    _busy = false;
    fail(tr("Update-Task konnte nicht starten (zu wenig Speicher).", "Could not start the update task (out of memory)."));
    return false;
  }
  return true;
}

bool OnlineUpdate::startInstall() {
  // Also after a failed attempt: the task checks again first and installs
  // only what that fresh check reports as newer.
  LOCK();
  bool knownNewer = _latest.length() && compareVersions(_latest, FW_VERSION) > 0;
  UNLOCK();
  if (_busy || !(_state == AVAILABLE || (_state == FAILED && knownNewer))) return false;
  if (Update.isRunning()) return false;  // a browser upload is in progress
  _wantInstall = true;                   // re-checks first, then installs what it finds
  if (!startCheck()) {
    _wantInstall = false;
    return false;
  }
  return true;
}

bool OnlineUpdate::rebootDue() {
  if (_state != DONE || _rebootSignalled) return false;
  _rebootSignalled = true;
  return true;
}

void OnlineUpdate::loop(bool online) {
  uint32_t now = millis();
  if (!online) {
    _onlineSince = 0;
    return;
  }
  if (!_onlineSince) _onlineSince = now ? now : 1;
  if (_busy || _state == DOWNLOADING || _state == DONE) return;
  bool due = !_checkedOnce ? now - _onlineSince > FIRST_CHECK_DELAY_MS : now - _lastCheckAt > CHECK_EVERY_MS;
  if (due) startCheck();
}

// ------------------------------------------------------------------ check

void OnlineUpdate::doCheck() {
  WiFiClientSecure client;
  client.setCACert(UPDATE_ROOT_CAS);
  client.setHandshakeTimeout(20);
  HTTPClient http;
  http.setConnectTimeout(10000);
  http.setTimeout(15000);
  http.setUserAgent("Bambutton/" FW_VERSION);
  http.useHTTP10(true);  // never chunked: the body is Content-Length or close-delimited
  if (!http.begin(client, UPDATE_BASE "version.json")) {
    fail(tr("Update-Adresse ungültig", "Invalid update address"));
    return;
  }
  int code = http.GET();
  if (code != 200) {
    String why = code > 0 ? "HTTP " + String(code) : String(HTTPClient::errorToString(code));
    http.end();
    if (code == HTTPC_ERROR_CONNECTION_REFUSED || code == HTTPC_ERROR_SEND_HEADER_FAILED)
      why += tr(" (TLS-Verbindung zu GitHub fehlgeschlagen — Zertifikat oder Internetzugang prüfen)",
                " (TLS connection to GitHub failed — check certificate or internet access)");
    fail(String(tr("Versionsprüfung fehlgeschlagen: ", "Version check failed: ")) + why);
    return;
  }
  JsonDocument doc;
  DeserializationError e = deserializeJson(doc, http.getStream());
  http.end();
  if (e) {
    fail(String(tr("version.json unlesbar: ", "version.json unreadable: ")) + e.c_str());
    return;
  }
  const char *v = doc["version"].as<const char *>();
  const char *sha = doc["sha256"].as<const char *>();
  uint32_t size = doc["size"] | 0;
  if (!v || !sha || strlen(sha) != 64 || size < 262144) {
    fail(tr("version.json unvollständig", "version.json incomplete"));
    return;
  }
  bool newer = compareVersions(String(v), FW_VERSION) > 0;
  LOCK();
  _latest = v;
  _sha256 = sha;
  _sha256.toLowerCase();
  _commit = doc["commit"] | "";
  _built = doc["built"] | "";
  _size = size;
  _error = "";
  UNLOCK();
  setState(newer ? AVAILABLE : UP_TO_DATE);
  Serial.printf("[update] Installiert %s, verfügbar %s (%s)\n", FW_VERSION, v, newer ? "neuer" : "aktuell");
}

// ------------------------------------------------------------------ install

void OnlineUpdate::doInstall() {
  setState(DOWNLOADING);
  _got = 0;
  LOCK();
  String wantSha = _sha256;
  uint32_t wantSize = _size;
  String version = _latest;
  UNLOCK();

  WiFiClientSecure client;
  client.setCACert(UPDATE_ROOT_CAS);
  client.setHandshakeTimeout(20);
  HTTPClient http;
  http.setConnectTimeout(10000);
  http.setTimeout(STALL_MS);
  http.setUserAgent("Bambutton/" FW_VERSION);
  http.useHTTP10(true);
  if (!http.begin(client, UPDATE_BASE "firmware.bin")) {
    fail(tr("Update-Adresse ungültig", "Invalid update address"));
    return;
  }
  int code = http.GET();
  if (code != 200) {
    http.end();
    fail(String(tr("Download fehlgeschlagen: ", "Download failed: ")) +
         (code > 0 ? "HTTP " + String(code) : String(HTTPClient::errorToString(code))));
    return;
  }
  int len = http.getSize();
  if (len != (int)wantSize) {
    // GitHub Pages caches for up to 10 minutes: version.json and the binary
    // can briefly come from different builds. Refuse rather than guess.
    http.end();
    fail(String(tr("Dateigröße passt nicht zu version.json (", "File size does not match version.json (")) +
         String(len) + " / " + String(wantSize) +
         tr("). GitHub verteilt gerade einen neuen Build — in ein paar Minuten noch einmal versuchen.",
            "). GitHub is rolling out a new build — try again in a few minutes."));
    return;
  }
  if (!Update.begin(wantSize, U_FLASH)) {
    http.end();
    fail(String(tr("Update kann nicht starten: ", "Update cannot start: ")) + Update.errorString());
    return;
  }

  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
  mbedtls_sha256_starts_ret(&sha, 0);
  WiFiClient *s = http.getStreamPtr();
  uint8_t *buf = (uint8_t *)malloc(4096);
  bool ok = buf != nullptr && s != nullptr;
  String why = ok ? "" : String(tr("zu wenig Speicher", "out of memory"));
  uint32_t lastData = millis();
  while (ok && _got < wantSize) {
    int avail = s->available();
    if (avail < 0) {
      ok = false;
      why = tr("TLS-Fehler während des Downloads", "TLS error during the download");
      break;
    }
    if (avail == 0) {
      if (!s->connected() && s->available() == 0) {
        ok = false;
        why = tr("Verbindung während des Downloads verloren", "Connection lost during the download");
        break;
      }
      if (millis() - lastData > STALL_MS) {
        ok = false;
        why = tr("Download hängt (keine Daten mehr)", "Download stalled (no more data)");
        break;
      }
      delay(5);
      continue;
    }
    size_t want = wantSize - _got;
    if (want > 4096) want = 4096;
    if ((size_t)avail < want) want = (size_t)avail;
    int n = s->read(buf, want);
    if (n <= 0) continue;
    lastData = millis();
    mbedtls_sha256_update_ret(&sha, buf, n);
    if (Update.write(buf, n) != (size_t)n) {
      ok = false;
      why = String(tr("Schreibfehler: ", "Write error: ")) + Update.errorString();
      break;
    }
    _got += n;
  }
  free(buf);
  http.end();

  uint8_t digest[32];
  mbedtls_sha256_finish_ret(&sha, digest);
  mbedtls_sha256_free(&sha);
  if (ok) {
    char hex[65];
    for (int i = 0; i < 32; i++) snprintf(hex + i * 2, 3, "%02x", digest[i]);
    if (wantSha != hex) {
      ok = false;
      why = tr("Prüfsumme stimmt nicht — Download verworfen, alte Firmware läuft weiter",
               "Checksum mismatch — download discarded, the old firmware keeps running");
    }
  }
  if (!ok) {
    Update.abort();
    fail(why);
    return;
  }
  if (!Update.end(true)) {
    fail(String(tr("Update unvollständig: ", "Update incomplete: ")) + Update.errorString());
    return;
  }
  Serial.printf("[update] Version %s installiert (%u Bytes), Neustart\n", version.c_str(), (unsigned)_got);
  setState(DONE);
}

// ------------------------------------------------------------------ status

void OnlineUpdate::fillStatus(JsonObject o) {
  static const char *names[] = {"idle", "checking", "current", "available", "downloading", "done", "failed"};
  State st = _state;
  o["state"] = names[st];
  o["installed"] = FW_VERSION;
  LOCK();
  o["latest"] = _latest;
  o["commit"] = _commit;
  o["built"] = _built;
  o["error"] = _error;
  o["size"] = _size;
  o["newer"] = _latest.length() && compareVersions(_latest, FW_VERSION) > 0;
  UNLOCK();
  o["got"] = (uint32_t)_got;
  o["busy"] = (bool)_busy;
  o["checkedAgo"] = _checkedOnce ? (int)((millis() - _lastCheckAt) / 1000) : -1;
}
