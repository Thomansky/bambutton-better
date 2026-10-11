#include "Bambuddy.h"
#include "Settings.h"
#include <HTTPClient.h>
#include <WiFi.h>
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

  String base = Settings::baseUrlFor(host);           // http://host:port/api/v1
  String hostPort = base.substring(7, base.length() - 7);
  String url = "http://" + resolveHost(hostPort) + "/api/v1" + path;

  WiFiClient client;
  HTTPClient http;
  http.setConnectTimeout(5000);
  http.setTimeout(timeoutMs);
  http.setReuse(false);
  http.useHTTP10(true);  // no chunked responses: the body is Content-Length or close-delimited
  http.setUserAgent("Bambutton/2.0");
  // Our paths match Bambuddy's routes exactly; this only covers a GET being
  // redirected by FastAPI's trailing-slash handling after a route change.
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  const char *keep[] = {"Transfer-Encoding"};
  http.collectHeaders(keep, 1);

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
        case 403:
          r.error = String(tr("API-Key abgelehnt (HTTP ", "API key rejected (HTTP ")) + String(code) +
                    tr("). Key prüfen; er braucht die Rechte printers:read und printers:clear_plate.",
                       "). Check the key; it needs the permissions printers:read and printers:clear_plate.");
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
    if (code == HTTPC_ERROR_CONNECTION_REFUSED)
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
  filter["stg"] = true;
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
  out.planLen = 0;
  for (JsonVariant v : doc["stg"].as<JsonArray>()) {
    if (out.planLen >= sizeof(out.plan)) break;
    int s = v | -1;
    if (s >= 0 && s < 255) out.plan[out.planLen++] = (uint8_t)s;
  }
  out.valid = true;
  return r;
}

ApiResult Bambuddy::getNextJob(int printerId, NextJob &out) {
  settings.lock();
  String host = settings.host, key = settings.apiKey;
  uint32_t timeout = settings.httpTimeoutMs;
  settings.unlock();
  if (timeout > 8000) timeout = 8000;

  // The list carries thumbnails, file names, AMS mappings … per item; keep
  // only what decides "does the next start calibrate?". Bambuddy returns the
  // items in queue order, including "Any <model>" jobs this printer may pick
  // up — the same item its printer card shows as "Next in queue". It is a
  // hint: with shortest-job-first, a key that only sees its owner's jobs, or
  // a cross-model job, the scheduler can start a different one.
  JsonDocument filter;
  JsonObject f = filter.add<JsonObject>();
  f["id"] = true;
  f["printer_id"] = true;
  f["manual_start"] = true;
  f["scheduled_time"] = true;
  f["bed_levelling"] = true;
  f["flow_cali"] = true;
  f["vibration_cali"] = true;
  f["nozzle_offset_cali"] = true;
  JsonDocument doc;
  ApiResult r = request(false, "/queue/?status=pending&printer_id=" + String(printerId), nullptr, host, key,
                        timeout, &doc, &filter);
  if (!r.ok) return r;
  if (!doc.is<JsonArray>()) {
    r.ok = false;
    r.error = tr("Unerwartetes Antwortformat der Warteschlange", "Unexpected queue response format");
    return r;
  }
  for (JsonObject it : doc.as<JsonArray>()) {
    if (it["manual_start"] | false) continue;  // waits for a click, not for the plate
    // The board has no clock, and a scheduled job does not start on release.
    if (!it["scheduled_time"].isNull()) continue;
    out.found = true;
    out.id = it["id"] | 0;
    out.pinned = !it["printer_id"].isNull();
    const char *b = it["bed_levelling"].as<const char *>();
    const char *fl = it["flow_cali"].as<const char *>();
    const char *no = it["nozzle_offset_cali"].as<const char *>();
    out.bedLevelling = b ? b : "";
    out.flowCali = fl ? fl : "";
    out.nozzleOffsetCali = no ? no : "";
    out.vibrationCali = it["vibration_cali"] | false;
    break;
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
