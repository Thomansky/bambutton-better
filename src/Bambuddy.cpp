#include "Bambuddy.h"
#include "Settings.h"
#include <HTTPClient.h>
#include <WiFi.h>
#include "TlsClient.h"
#include <memory>
#include <ESPmDNS.h>

Bambuddy bambuddy;

static const size_t BODY_CAP = 24576;  // a status document is a few KB; never let it eat the heap

// "bambuddy.local:8000" -> "192.168.1.50:8000". Plain LwIP DNS cannot resolve
// .local names; they need an mDNS query. Resolved addresses are cached.
String Bambuddy::resolveHost(const String &hostPort) {
  String h = hostPort;
  String port;
  int colon = h.lastIndexOf(':');
  if (colon > 0) {
    port = h.substring(colon);
    h = h.substring(0, colon);
  }
  if (!h.endsWith(".local")) return hostPort;
  String name = h.substring(0, h.length() - 6);
  if (name == _mdnsName && _mdnsIp.length() && millis() - _mdnsAt < 300000) return _mdnsIp + port;
  IPAddress ip = MDNS.queryHost(name, 3000);
  if ((uint32_t)ip == 0) return hostPort;  // let the HTTP layer report the failure
  _mdnsName = name;
  _mdnsIp = ip.toString();
  _mdnsAt = millis();
  return _mdnsIp + port;
}

static String detailFrom(const String &body) {
  // Bambuddy answers errors as {"detail": "..."}; show that instead of raw JSON.
  JsonDocument d;
  if (deserializeJson(d, body) == DeserializationError::Ok) {
    const char *s = d["detail"].as<const char *>();
    if (!s) s = d["error"].as<const char *>();
    if (!s) s = d["message"].as<const char *>();
    if (s) return String(s);
  }
  return body;
}

// HTTPClient::getString() loops for as long as the socket looks connected, so
// a peer that vanished mid-response (half-open TCP) would hang the worker
// until the watchdog reboots the board. Read with a deadline instead.
static String readBody(HTTPClient &http, WiFiClient &client, uint32_t timeoutMs, bool &truncated) {
  truncated = false;
  // We ask for HTTP/1.0, so chunked framing should not occur; if a server
  // sends it anyway, fall back to the core's decoder.
  if (http.header("Transfer-Encoding").equalsIgnoreCase("chunked")) return http.getString();
  int len = http.getSize();  // -1 = unknown (read until the server closes)
  String out;
  if (len > 0) out.reserve((size_t)len < BODY_CAP ? len : BODY_CAP);
  uint32_t deadline = millis() + timeoutMs;
  uint8_t buf[257];  // one spare byte: String::concat copies length+1
  while ((len < 0 || (int)out.length() < len) && out.length() < BODY_CAP) {
    if ((int32_t)(deadline - millis()) <= 0) break;
    int avail = client.available();
    if (avail > 0) {
      int n = client.read(buf, avail > 256 ? 256 : avail);
      if (n > 0) {
        buf[n] = 0;
        out.concat((const char *)buf, n);
        continue;
      }
    }
    if (!client.connected()) break;
    delay(5);
  }
  if (out.length() >= BODY_CAP && (len < 0 ? (client.connected() || client.available() > 0) : (int)out.length() < len))
    truncated = true;
  return out;
}

ApiResult Bambuddy::request(bool post, const String &path, String *bodyOut,
                            const String &host, const String &key, uint32_t timeoutMs,
                            JsonDocument *streamDoc, JsonDocument *filter) {
  ApiResult r;
  uint32_t t0 = millis();

  if (host.length() == 0 || key.length() == 0) {
    r.error = tr("Bambuddy ist nicht konfiguriert (Adresse und API-Key eintragen)",
                 "Bambuddy is not configured (enter address and API key)");
    return r;
  }
  if (WiFi.status() != WL_CONNECTED) {
    r.error = tr("Kein WLAN", "No Wi-Fi");
    return r;
  }

  String base = Settings::baseUrlFor(host);           // http(s)://host:port/api/v1
  bool https = Settings::isHttps(host);
  size_t schemeLen = https ? 8 : 7;
  String hostPort = base.substring(schemeLen, base.length() - 7);
  // https: keep the name. The certificate is checked against it, and SNI needs
  // it, so it must not be swapped for an mDNS-resolved IP.
  String url = String(https ? "https://" : "http://") + (https ? hostPort : resolveHost(hostPort)) + "/api/v1" + path;

  // https: wolfSSL (TLS 1.3/1.2), public CAs only. Chain and host name are
  // verified; dates are not, because the board has no clock.
  std::unique_ptr<WiFiClient> clientPtr;
  TlsClient *tls = nullptr;
  if (https) {
    tls = new TlsClient();
    clientPtr.reset(tls);
  } else {
    clientPtr.reset(new WiFiClient());
  }
  WiFiClient &client = *clientPtr;
  HTTPClient http;
  http.setConnectTimeout(5000);
  http.setTimeout(timeoutMs);
  http.setReuse(false);
  http.useHTTP10(true);  // no chunked responses: the body is Content-Length or close-delimited
  http.setUserAgent("Bambutton/2.0");
  // Redirects are reported, not followed: the core drops every custom header
  // (X-API-Key included) when it follows a path-only Location, and the
  // follow-up request would then fail with a misleading 401.
  http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
  const char *keep[] = {"Transfer-Encoding", "Location"};
  http.collectHeaders(keep, 2);

  if (!http.begin(client, url)) {
    r.error = String(tr("Ungültige Adresse: ", "Invalid address: ")) + url;
    r.ms = millis() - t0;
    return r;
  }
  http.addHeader("X-API-Key", key);
  http.addHeader("Accept", "application/json");

  // clear-plate takes no request body. The core omits Content-Length for an
  // empty payload, so add it ourselves; the server must never wait for data.
  if (post) http.addHeader("Content-Length", "0");
  int code = post ? http.POST(String("")) : http.GET();
  r.status = code;

  if (code > 0) {
    r.ok = (code >= 200 && code < 300);
    if (r.ok && streamDoc) {
      // Parse while receiving: a status document with AMS trays, HMS errors
      // and filament data can exceed any sensible RAM buffer; the filter keeps
      // only the handful of fields we use. The socket read timeout HTTPClient
      // installed bounds a stalled server (IncompleteInput after ~timeoutMs).
      DeserializationError e = filter
          ? deserializeJson(*streamDoc, http.getStream(), DeserializationOption::Filter(*filter))
          : deserializeJson(*streamDoc, http.getStream());
      if (e) {
        r.ok = false;
        r.error = String(tr("Antwort ist kein gültiges JSON (", "Response is not valid JSON (")) + e.c_str() + ")";
      }
    } else {
      bool truncated = false;
      String b = readBody(http, client, timeoutMs, truncated);
      if (!r.ok) r.detail = detailFrom(b);  // from the complete body, before the excerpt is cut
      r.body = b.length() > 300 ? b.substring(0, 300) : b;
      if (bodyOut) *bodyOut = std::move(b);
      if (r.ok && truncated) {
        r.ok = false;
        r.error = String(tr("Antwort größer als ", "Response larger than ")) + String(BODY_CAP / 1024) +
                  tr(" KB — abgeschnitten", " KB — truncated");
      }
    }
    if (!r.ok && r.error.length() == 0) {
      String detail = r.detail.length() > 300 ? r.detail.substring(0, 300) : r.detail;
      switch (code) {
        case 401:
          // Bambuddy answers 401 only when it does not accept the key at all —
          // never for missing rights (that is 403).
          r.error = String(tr("API-Key nicht akzeptiert (HTTP 401): unbekannt, deaktiviert, abgelaufen oder gelöscht. "
                              "In Bambuddy unter Einstellungen → API-Schlüssel prüfen und den Key neu eintragen.",
                              "API key not accepted (HTTP 401): unknown, disabled, expired or deleted. "
                              "Check it in Bambuddy under Settings → API Keys and enter it again.")) +
                    (detail.length() ? " (" + detail + ")" : String(""));
          break;
        case 403:
          r.error = String(tr("Recht fehlt (HTTP 403): ", "Permission missing (HTTP 403): ")) + detail +
                    tr(". Der Key braucht in Bambuddy „Status lesen“ und für die Plattenfreigabe „Drucker steuern“.",
                       ". In Bambuddy the key needs “Read Status” and, to clear the plate, “Control Printer”.");
          break;
        case 503:
          r.error = String(tr("Bambuddy ist kurz nicht verfügbar (HTTP 503): ",
                              "Bambuddy is briefly unavailable (HTTP 503): ")) + detail;
          break;
        case 301:
        case 302:
        case 303:
        case 307:
        case 308:
          r.error = String(tr("Weiterleitung (HTTP ", "Redirect (HTTP ")) + String(code) + tr(") nach ", ") to ") +
                    http.header("Location") +
                    tr(". Adresse prüfen: Bambuddy direkt ansprechen (IP:Port oder die https-Adresse ohne Pfad).",
                       ". Check the address: use Bambuddy directly (IP:port, or the https address without a path).");
          break;
        case 404:
          r.error = String(tr("Nicht gefunden (HTTP 404): Adresse oder Drucker-ID prüfen. ",
                              "Not found (HTTP 404): check the address or printer ID. ")) + detail;
          break;
        case 429:
          r.error = tr("Bambuddy drosselt die Anfragen (HTTP 429): Abfrageintervall erhöhen.",
                       "Bambuddy is rate limiting (HTTP 429): increase the poll interval.");
          break;
        default:
          if (code >= 500)
            r.error = String(tr("Bambuddy-Serverfehler (HTTP ", "Bambuddy server error (HTTP ")) + String(code) + "): " + detail;
          else
            r.error = "HTTP " + String(code) + ": " + detail;
      }
    }
  } else {
    String why = HTTPClient::errorToString(code);
    if (https && code == HTTPC_ERROR_CONNECTION_REFUSED && hostPort.indexOf(".local") >= 0)
      r.error = tr("https mit .local-Name nicht möglich: Zertifikat und Namensauflösung passen nicht. Domainname oder http://IP:Port verwenden.",
                   "https with a .local name is not supported: certificate and name resolution do not match. Use a real domain name or http://IP:port.");
    else if (tls && code == HTTPC_ERROR_CONNECTION_REFUSED && tls->lastError().length())
      // The TLS client says exactly what failed (TCP, certificate, version …).
      r.error = String(tr("TLS-Verbindung zu ", "TLS connection to ")) + hostPort + ": " + tls->lastError();
    else if (code == HTTPC_ERROR_CONNECTION_REFUSED)
      r.error = String(tr("Keine Verbindung zu ", "Cannot reach ")) + hostPort +
                tr(" (abgelehnt oder nicht erreichbar): Adresse, Port und Firewall prüfen",
                   " (refused or unreachable): check address, port and firewall");
    else if (code == HTTPC_ERROR_READ_TIMEOUT)
      r.error = String(tr("Zeitüberschreitung: ", "Timeout: ")) + hostPort +
                tr(" antwortet nicht innerhalb von ", " did not answer within ") + String(timeoutMs / 1000) + " s";
    else
      r.error = String(tr("Verbindungsfehler zu ", "Connection error to ")) + hostPort + ": " + why;
  }

  http.end();
  r.ms = millis() - t0;
  return r;
}

// Bambuddy reports for a valid key exactly the permissions the key can use
// (its switches narrowed by what its owner may do). A 401 here while the
// printer list worked with the same key means Bambuddy's login is off: then
// every key is accepted and none is checked.
ApiResult Bambuddy::checkKey(const String &host, const String &key, KeyCheck &out) {
  JsonDocument filter;
  filter["permissions"] = true;
  filter["username"] = true;
  JsonDocument doc;
  ApiResult r = request(false, "/auth/me", nullptr, host, key, 8000, &doc, &filter);
  if (r.ok) {
    out.checked = true;
    out.valid = true;
    for (JsonVariant p : doc["permissions"].as<JsonArray>()) {
      const char *s = p.as<const char *>();
      if (!s) continue;
      if (!strcmp(s, "printers:read")) out.canRead = true;
      if (!strcmp(s, "printers:clear_plate")) out.canClear = true;
    }
    const char *u = doc["username"].as<const char *>();
    out.owner = u ? u : "";
  } else if (r.status == 401) {
    out.checked = true;
  }
  return r;
}

ApiResult Bambuddy::authEnabled(const String &host, const String &key, bool &enabled) {
  JsonDocument filter;
  filter["auth_enabled"] = true;
  JsonDocument doc;
  ApiResult r = request(false, "/auth/status", nullptr, host, key, 8000, &doc, &filter);
  if (r.ok) {
    if (doc["auth_enabled"].isNull()) {
      r.ok = false;  // not the answer we know: don't guess
    } else {
      enabled = doc["auth_enabled"] | true;
    }
  }
  return r;
}

ApiResult Bambuddy::getPrinters(JsonDocument &doc, const String &host, const String &key) {
  // Bambuddy answers with an array of printer objects carrying many fields;
  // keep only id and the name variants of each element.
  JsonDocument filter;
  JsonObject f = filter.add<JsonObject>();
  f["id"] = true;
  f["name"] = true;
  f["friendly_name"] = true;
  f["display_name"] = true;
  ApiResult r = request(false, "/printers/", nullptr, host, key, 10000, &doc, &filter);
  if (!r.ok) {
    if (r.status > 0 && r.status < 300)
      r.error += tr(" Zeigt die Adresse wirklich auf Bambuddy?", " Does the address really point at Bambuddy?");
    return r;
  }
  if (!doc.is<JsonArray>()) {
    r.ok = false;
    r.error = tr("Unerwartetes Antwortformat: keine Druckerliste. Zeigt die Adresse wirklich auf Bambuddy?",
                 "Unexpected response format: not a printer list. Does the address really point at Bambuddy?");
  }
  return r;
}

ApiResult Bambuddy::getStatus(int printerId, PrinterStatus &out) {
  settings.lock();
  String host = settings.host, key = settings.apiKey;
  uint32_t timeout = settings.httpTimeoutMs;
  settings.unlock();
  // Status is served from Bambuddy's memory and answers fast; a long timeout
  // here would only delay button presses queued behind a poll.
  if (timeout > 6000) timeout = 6000;

  // The status document is large (temperatures, AMS trays, HMS errors,
  // filament data …) — parsed straight from the socket, keeping only the
  // handful of fields the button needs.
  JsonDocument filter;
  filter["awaiting_plate_clear"] = true;
  filter["chamber_light"] = true;
  filter["connected"] = true;
  filter["state"] = true;
  filter["stg_cur"] = true;
  filter["stg_cur_name"] = true;
  filter["gcode_file"] = true;
  filter["subtask_name"] = true;
  JsonDocument doc;
  ApiResult r = request(false, "/printers/" + String(printerId) + "/status", nullptr, host, key, timeout, &doc, &filter);
  if (!r.ok) return r;
  out.awaitingPlateClear = doc["awaiting_plate_clear"] | false;
  out.chamberLight = doc["chamber_light"] | false;
  out.connected = doc["connected"] | false;
  const char *st = doc["state"].as<const char *>();
  out.state = st ? st : "";
  out.stgCur = doc["stg_cur"] | -1;
  const char *sn = doc["stg_cur_name"].as<const char *>();
  out.stgName = sn ? sn : "";
  const char *gf = doc["gcode_file"].as<const char *>();
  const char *sub = doc["subtask_name"].as<const char *>();
  out.gcodeFile = gf ? gf : "";
  out.subtaskName = sub ? sub : "";
  out.valid = true;
  return r;
}

ApiResult Bambuddy::getCalibrations(const int *ids, int n, CaliLine *out) {
  settings.lock();
  String host = settings.host, key = settings.apiKey;
  uint32_t timeout = settings.httpTimeoutMs;
  settings.unlock();
  if (timeout > 6000) timeout = 6000;  // as for the status: a press may be waiting

  JsonDocument filter;
  JsonObject f = filter.add<JsonObject>();
  f["id"] = true;
  f["printer_id"] = true;
  f["type_name"] = true;
  f["action"] = true;
  f["status"] = true;
  f["position"] = true;
  f["waiting_reason"] = true;
  f["waiting_detail"]["bed_temp"] = true;
  f["waiting_detail"]["threshold"] = true;
  JsonDocument doc;
  ApiResult r = request(false, "/maintenance/runs/active", nullptr, host, key, timeout, &doc, &filter);
  if (!r.ok) return r;
  if (!doc.is<JsonArray>()) {
    r.ok = false;
    r.error = tr("Unerwartete Antwort: keine Liste", "Unexpected answer: not a list");
    return r;
  }
  for (int k = 0; k < n; k++) {
    if (ids[k] <= 0) continue;
    int best = 0;
    for (JsonObject o : doc.as<JsonArray>()) {
      if ((o["printer_id"] | 0) != ids[k]) continue;
      const char *status = o["status"] | "";
      bool running = !strcmp(status, "running");
      if (!running && strcmp(status, "pending")) continue;
      int pos = o["position"] | 0;
      // Listed in the order they go out; the position settles it anyway.
      if (running ? out[k].running : (out[k].pending && pos >= best)) continue;
      CaliRun c;
      c.id = o["id"] | 0;
      c.name = o["type_name"] | "";
      c.action = o["action"] | "";
      c.reason = o["waiting_reason"] | "";
      c.bed = o["waiting_detail"]["bed_temp"] | -1.0f;
      c.below = o["waiting_detail"]["threshold"] | -1.0f;
      if (running) {
        out[k].running = true;
        out[k].now = c;
      } else {
        out[k].pending = true;
        out[k].next = c;
        best = pos;
      }
    }
  }
  return r;
}

ApiResult Bambuddy::clearPlate(int printerId) {
  settings.lock();
  String host = settings.host, key = settings.apiKey;
  uint32_t timeout = settings.httpTimeoutMs;
  settings.unlock();

  ApiResult r = request(true, "/printers/" + String(printerId) + "/clear-plate", nullptr, host, key, timeout);
  if (!r.ok && r.status == 400) {
    // Bambuddy: "Printer is not awaiting plate-clear acknowledgment". That is
    // not a connection problem; the printer simply has nothing to clear.
    r.notAwaiting = true;
    r.error = String(tr("Drucker wartet gerade nicht auf eine Plattenfreigabe (",
                        "Printer is not waiting for a plate clear right now (")) + r.detail + ")";
  }
  return r;
}
