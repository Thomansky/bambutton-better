# Bambutton (ESP32-C3, C++)

🇬🇧 [English](README.md) · 🇩🇪 Deutsch

Ein physischer Knopf, der in [Bambuddy](https://bambuddy.cool) die Druckplatte freigibt.
Die LED zeigt den Druckerzustand, ein Tastendruck meldet die Platte frei und stößt
den nächsten Job an. **Ein ESP32-C3 bedient zwei Drucker.** Die Weboberfläche gibt es
auf Deutsch und Englisch (Umschalter oben rechts; das Board merkt sich die Wahl).

## Was Version 2.0 ändert

Version 2.0 ist eine Überarbeitung der WLAN-Einrichtung und der Verbindungsverwaltung.
Die häufigsten Probleme der 1.x-Firmware und ihre Ursachen:

| Problem vorher | Ursache | Jetzt |
|---|---|---|
| WLAN-Einrichtung schlug oft fehl, Board blieb im Setup-Netz | Der ESP32-C3 Super Mini hat eine schlecht angepasste Antenne; mit voller Sendeleistung (19,5 dBm) kommt die Verbindung häufig gar nicht zustande. Die Firmware hat die Leistung nie begrenzt. | Sendeleistung standardmäßig 8,5 dBm (in der Oberfläche änderbar) |
| Nach einem Stromausfall blieb das Board dauerhaft im Setup-Netz | Genau ein Verbindungsversuch von 20 s beim Start, danach nur noch Setup-Netz und nie wieder ein Versuch. Der Router braucht nach einem Stromausfall aber 1–3 Minuten. | Das Board versucht endlos, ins Heimnetz zu kommen. Das Setup-Netz erscheint nur, solange keine Verbindung steht, und schließt sich danach von selbst. |
| Falsches Passwort → keine Rückmeldung, Board startet neu und ist weg | Speichern und Neustart ohne Test | Der Verbindungstest läuft live, während das Handy im Setup-Netz bleibt. Fehlermeldung im Klartext (Netz nicht gefunden, Passwort abgelehnt, keine IP vom Router …). Gespeichert wird nur, was funktioniert. |
| Nach der Einrichtung war das Board nicht auffindbar | Kein mDNS, Hostname wurde nicht gesetzt | Erreichbar als `http://bambutton.local/`; IP und Name werden nach dem Verbinden angezeigt |
| Setup-Seite öffnete sich auf manchen Handys nicht | DNS-Antworten wurden bei modernen Geräten (EDNS) verweigert, keine Umleitung der Systemabfragen | Eigener Captive-Portal-DNS, Umleitung für Android, iOS und Windows |
| Oberfläche und Knöpfe froren bei „Drucker laden“ / „Knopf testen“ ein; Watchdog-Neustart alle 3 Minuten im Setup-Modus | Bambuddy-Aufrufe liefen im Hauptprogramm; der Bambuddy-Task wurde im Setup-Modus nie gestartet, sein Herzschlag blieb stehen | Alle Bambuddy-Aufrufe laufen im Hintergrund-Task, die Seite fragt das Ergebnis ab |
| Tastendruck wurde Minuten später ausgeführt, wenn das WLAN zurückkam | Druck blieb unbegrenzt in der Warteschlange | Druck verfällt nach 30 s; die LED flackert kurz, wenn er nicht zugestellt werden konnte |
| „Knopf testen“ meldete Fehler, obwohl alles ging | Bambuddy antwortet mit HTTP 400, wenn kein Druck auf die Freigabe wartet | Wird als „Verbindung OK, nichts zu räumen“ angezeigt |

Weiterhin dabei: WLAN-Stromsparmodus aus, alle Fehler in der Weboberfläche, eine
`firmware.bin` (im Browser flashbar, danach OTA), Watchdog gegen Hänger.

## Installieren

**Der einfachste Weg:** die Flash-Seite öffnen —

### 👉 die GitLab-Pages-Seite dieses Projekts

Die Adresse steht im GitLab-Projekt unter *Deploy → Pages*. Nicht die Original-Seite
(thomansky.github.io) verwenden: Sie installiert die ursprüngliche Firmware ohne https.

Board per Datenkabel anstecken, „Verbinden & installieren“ klicken, fertig.
Chrome oder Edge am Desktop nötig (Web Serial); Firefox und Safari können das nicht.

Alternativ lokal:

```bash
pio run -t upload
```

## Einrichten

**Direkt auf der Flash-Seite (USB):** Gleich nach dem Installieren bietet die Flash-Seite
**„Connect to Wi-Fi“** an (Improv Wi-Fi über die serielle Schnittstelle). WLAN aus der
Liste wählen, Passwort eingeben — das Board verbindet sich und zeigt den Link zu seiner
Oberfläche. Das geht auch später jederzeit: Board anstecken, auf der Flash-Seite
„Verbinden“ klicken und „Connect to Wi-Fi“ wählen. Danach weiter mit Schritt 4.

**Oder mit dem Handy:**

1. Nach dem Flashen öffnet das Board das WLAN **`Bambutton-Setup`** (ohne Passwort;
   in der Oberfläche lässt sich später eines setzen).
2. Handy damit verbinden. Die Einrichtungsseite öffnet sich von selbst; falls nicht,
   im Browser **http://192.168.4.1/** eingeben.
3. Dein WLAN aus der Liste wählen (nur 2,4 GHz), Passwort eingeben, optional den
   Gerätenamen ändern, **„Verbinden & speichern“**. Das Board probiert die Verbindung
   sofort aus, während dein Handy im Setup-Netz bleibt. Nach wenigen Sekunden steht
   das Ergebnis auf der Seite: bei Erfolg **IP-Adresse und Name** (z. B.
   `http://bambutton.local/`), bei Misserfolg der Grund. Schließt das Handy die
   Setup-Ansicht beim Umschalten, einfach wieder öffnen.
4. Handy oder PC wieder mit dem Heimnetz verbinden und `http://bambutton.local/`
   (oder die angezeigte IP) öffnen. Das Setup-Netz schließt sich von selbst, sobald du
   es verlassen hast (frühestens 90 s nach dem Verbinden, spätestens nach 5 Minuten),
   oder sofort über den Knopf auf der Seite.
5. Bambuddy-Adresse (`IP:Port`) und API-Key eintragen, **„Testen, speichern & Drucker
   laden“**, den zwei Knöpfen Drucker zuordnen, speichern. Ein erfolgreicher Test speichert
   Adresse und Key sofort und zeigt, welche Rechte Bambuddy dem Key gibt.

Der API-Key wird in Bambuddy unter *Einstellungen → API-Schlüssel* angelegt. Er braucht die Schalter
**„Status lesen“** (Statusabfrage) und **„Drucker steuern“** (Platte freigeben; bei einem neuen Key
standardmäßig aus). Die Statusseite zeigt die ersten Zeichen des gespeicherten Keys
(`bb_xxxxx…`), genau den Anfang, den Bambuddy in seiner Key-Liste anzeigt. So siehst du,
welchen Key das Board benutzt.

### Wann das Setup-Netz erscheint und wann es verschwindet

- Es ist **nach dem Start offen, wenn kein WLAN gespeichert** ist (bis zur Abschaltung unten).
- Es erscheint **automatisch**, wenn das gespeicherte WLAN beim Start nach 30 s nicht
  erreichbar ist oder später für mehr als eine Minute wegbleibt. Das Board versucht
  parallel weiter, ins Heimnetz zu kommen (Stromausfall: der Router kommt irgendwann
  wieder, das Board verbindet sich dann ohne Zutun).
- Es **schließt sich von selbst**, sobald das Heimnetz steht: 90 s nach dem Verbinden,
  wenn niemand mehr im Setup-Netz ist, spätestens 5 Minuten nach dem Verbinden.
- Ohne Heimnetz **schaltet es sich nach 15 Minuten von selbst ab** (Erweitert →
  „Setup-Netz ohne Heimnetz automatisch schließen nach“; 5 bis 60 Minuten oder nie),
  sobald niemand mehr damit verbunden ist. Das Board versucht weiter, ins Heimnetz zu
  kommen; das Setup-Netz kommt erst wieder, wenn jemand es öffnet.
- Öffnen lässt es sich jederzeit durch **Halten eines Knopfes für 5 Sekunden** (die LED
  blinkt schnell zur Bestätigung; 10 Minuten offen), in der Oberfläche (Erweitert →
  „Setup-Netz für 10 Minuten öffnen“), durch **Halten von Knopf A beim Einschalten**
  (5 Minuten offen, unabhängig vom Heimnetz) oder per USB über die Flash-Seite
  („Connect to Wi-Fi“).
- Ist ein WLAN gespeichert und kommt 30 Minuten lang keine Verbindung zustande, startet
  das Board neu, sofern niemand im Setup-Netz ist (Selbstheilung, falls sich der
  WLAN-Stack verhakt hat).

## Verdrahtung

```
Knopf A:  LED = GPIO3,  Taster = GPIO4
Knopf B:  LED = GPIO5,  Taster = GPIO6
```

Taster gegen `3V3` (interner Pull-down), LED über Vorwiderstand gegen `GND`. Keine 5 V
an die GPIOs. Die Pins sind in der Firmware festgelegt (`src/Settings.cpp`).

Ein **kurzer Druck** (innerhalb von 1,5 s losgelassen) gibt die Platte frei. **5 Sekunden
halten** öffnet das Setup-Netz für 10 Minuten (die LED blinkt schnell zur Bestätigung).
Alles dazwischen bewirkt nichts.

## LED-Bedeutung

| Muster | Bedeutung |
|---|---|
| aus | kein Drucker zugeordnet (oder Ruhezustand „immer aus“) |
| folgt dem Kammerlicht | Normalbetrieb (umstellbar auf „immer an“ / „immer aus“ / „folgt dem Druckerstatus“, siehe unten) |
| fährt in 1 s von dunkel auf hell hoch, wiederholt | nur bei *Folgt dem Druckerstatus*: der Drucker **bereitet vor** (Aufheizen, Referenzfahrt, Bettnivellierung, Flusskalibrierung, Düse reinigen: Status PREPARE oder SLICING, oder RUNNING mit einer Stufe ungleich 0) |
| dauerhaft an | nur bei *Folgt dem Druckerstatus*: der Drucker **druckt** (RUNNING, Stufe 0) |
| lange an, kurz aus (1,5 s an, 0,5 s aus) | nur bei *Folgt dem Druckerstatus*: der Druck ist **pausiert** (PAUSE) |
| gleichmäßiges Blinken (0,4 s) | Platte räumen — der nächste Knopfdruck gibt den **nächsten Druck** frei |
| 3× schnell + 1× kurz | Platte räumen — der nächste Knopfdruck gibt eine **Kalibrierung** frei |
| langsames Auf- und Abfaden (3 s) | eine **Kalibrierung** läuft oder startet gleich von selbst; nichts zu drücken |
| sehr schnelles Blinken | Anfrage an Bambuddy läuft gerade |
| zwei ruhige Blinker nach dem Druck | Bambuddy hat die Freigabe angenommen |
| kurzes Flackern nach dem Druck | Freigabe abgelehnt oder nicht zustellbar (kein WLAN, Bambuddy nicht erreichbar, Drucker wartet nicht) |
| kurzer Blitz alle 2 s | keine Verbindung: kein WLAN oder Bambuddy antwortet nicht |
| schnelles Blinken auf Knopfdruck in der Oberfläche | „Identify“ — zeigt, welcher Knopf gemeint ist |

**LED im Ruhezustand** (Schritt 3 der Weboberfläche) hat vier Möglichkeiten: *folgt dem
Kammerlicht* (Standard), *immer an*, *immer aus* und *folgt dem Druckerstatus*. Die letzte
hält die LED **dunkel, solange nichts passiert**, egal was das Kammerlicht tut, und leuchtet
nur für einen Job auf dem Drucker: Hochfahren = bereitet vor, dauerhaft = druckt, lange an / kurz aus
= pausiert. Bambu-Drucker melden den ganzen Job über RUNNING, deshalb nutzt das Board
zusätzlich die Stufe (`stg_cur`): 0 heißt Drucken, alles andere ist Start-Arbeit. Hat ein Job
einmal Stufe 0 erreicht, lösen spätere Stufen (Filamentwechsel bei mehrfarbigen Drucken) das
Hochfahren nicht erneut aus. Nach einem Job übernehmen die gewohnten Platten-Muster (Blinken,
bis die Platte freigegeben ist). Ein Job, der in der Bambuddy-Warteschlange wartet, zählt nicht
(es gibt keine zusätzliche Bambuddy-Anfrage). Die
anderen drei Möglichkeiten verhalten sich unverändert. Alle Muster, die nicht in dieser Tabelle
mit „nur bei Folgt dem Druckerstatus“ stehen (Plattenfreigabe, Kalibrierung, keine
Verbindung, Rückmeldung nach dem Druck), haben Vorrang vor den Status-Mustern.

**Kommt ein Druck oder eine Kalibrierung?** (*Kalibrierungen anzeigen*, Schritt 3 der
Weboberfläche, standardmäßig an)

- Ein Knopfdruck macht immer dasselbe: Er meldet Bambuddy, dass die Platte frei ist. Was dann
  passiert, entscheidet Bambuddy, und die LED zeigt es vorher an. Hat Bambuddy für den Drucker
  eine Kalibrierung eingeplant, die nur noch auf die Platte wartet, blinkt die LED *3× schnell +
  1× kurz* statt gleichmäßig.
- Nach diesem Druck fadet die LED, bis die Kalibrierung vorbei ist — auch solange Bambuddy noch
  wartet, bis das Druckbett abgekühlt ist. Danach steht die Platte wieder zur Freigabe an, und
  die LED zeigt, was als Nächstes kommt: noch eine Kalibrierung oder ein Druck.
- Das braucht ein Bambuddy, das Kalibrierungen nach seinem Wartungsplan selbst startet
  (`GET /maintenance/runs/active`, gewünscht in
  [maziggy/bambuddy#3127](https://github.com/maziggy/bambuddy/issues/3127)). Mit jedem anderen
  Bambuddy zeigt das Freigeben immer das gleichmäßige Blinken; die Statusseite weist darauf hin.
  Der API-Key braucht dafür kein weiteres Recht als „Status lesen“.
- Für die Vision-Encoder-Kalibrierung der H2-Serie muss vor dem Knopfdruck die Platte getauscht
  werden. Die LED unterscheidet die Kalibrierungen nicht; die Statusseite nennt die nächste beim
  Namen.
- Die LED fadet auch bei einer Kalibrierung, die im Kalibrier-Tab von Bambu Studio oder am
  Drucker gestartet wurde. Das Board erkennt sie wie Bambuddy am Jobnamen: `auto_cali_for_user`,
  `auto_cali_for_user_param`, `calibrate_motion_precision`, `pa_line_calib_mode`,
  `pa_pattern_calib_mode` und alles unter `/usr/...`. Kalibrierschritte zu Beginn eines Drucks
  (`auto_pa_line_calib_mode`, Bettvermessung …) gehören zum Druck und faden nicht.
- Solange ein Drucker einen Job hat, fordert die LED nie zum Räumen auf — auch dann nicht, wenn
  ein Druck aus dem Slicer oder am Drucker gestartet wurde, ohne die Platte vorher freizugeben.
- Ein ausgeschalteter oder getrennter Drucker zeigt kein Kammerlicht. Eine Platte, die noch
  freigegeben werden muss, blinkt weiter.
- 90 Sekunden lang nach einem erfolgreichen Tastendruck fragt das Board diesen Drucker
  mindestens alle 2 Sekunden bei Bambuddy ab, damit der Jobstart schnell an der LED ankommt
  (nicht, solange Bambuddy das Board mit HTTP 429 drosselt).

## Diagnose

Der Bereich **Status & Diagnose** in der Weboberfläche zeigt live: WLAN-Zustand mit
Empfangsqualität, Grund des letzten fehlgeschlagenen Verbindungsversuchs, ob das
Setup-Netz offen ist, pro Knopf den Drucker, was die LED gerade zeigt und warum, und
den letzten Fehler, sowie Zahl und Fehler der Bambuddy-Abfragen.
**„Knopf jetzt testen“** löst exakt denselben `clear-plate`-Aufruf aus wie ein echter
Tastendruck und zeigt HTTP-Status, Antwort und Dauer — ohne serielle Konsole.

Die serielle Konsole (115200 Baud) protokolliert zusätzlich jedes WLAN-Ereignis mit
Grund, alle 30 s eine Gesundheitszeile (Heap, RSSI, Setup-Netz, Abfragen) und jeden
Bambuddy-Fehler.

## Fehlersuche

**Verbindung zum WLAN klappt nicht**
- Der ESP32-C3 kann nur **2,4 GHz**. Bei Routern mit gemeinsamem Namen für 2,4 und
  5 GHz funktioniert es meist trotzdem; sonst ein reines 2,4-GHz-Netz anlegen.
- „Passwort abgelehnt“ trotz richtigem Passwort: reine **WPA3**-Netze werden nicht
  unterstützt, WPA2 oder WPA2/WPA3-Mischbetrieb einstellen.
- „Router hat die Verbindung abgebrochen“ / „Netzwerk nicht gefunden“ bei kurzer
  Entfernung: **Sendeleistung** unter *Erweitert* prüfen. 8,5 dBm ist für den Super Mini
  fast immer die beste Wahl; höhere Werte verschlechtern die Verbindung häufig.
- Schlechte USB-Stromversorgung (dünnes Kabel, schwaches Netzteil) lässt das Board beim
  Senden abstürzen — anderes Kabel/Netzteil probieren.
- Versteckte Netze: „anderes Netz (manuell)“ wählen und den Namen eintippen.

**Setup-Seite öffnet sich nicht von selbst**
- Im Browser `http://192.168.4.1/` eingeben. Mobile Daten kurz abschalten, wenn das
  Handy sonst über LTE ins Internet geht.

**Board nach der Einrichtung nicht auffindbar**
- `http://bambutton.local/` funktioniert auf iPhone, Mac, Windows 10/11 und den meisten
  Android-Geräten; sonst die auf der Setup-Seite angezeigte IP verwenden oder im
  Router unter dem Hostnamen (Standard `bambutton`) nachsehen. Ein geänderter Name
  erscheint im Router nach der nächsten Verbindung.

**Bambuddy-Fehler**
- *HTTP 401*: Bambuddy akzeptiert den Key gar nicht — unbekannt, deaktiviert, abgelaufen oder
  gelöscht (wird der Benutzer gelöscht, dem er gehört, verschwindet der Key mit; ebenso beim
  Zurückspielen einer älteren Datenbank). Das ist nie ein fehlendes Recht. Den Key-Anfang auf der Statusseite mit *Einstellungen → API-Schlüssel*
  vergleichen, bei Bedarf einen neuen Key anlegen und über „Testen, speichern & Drucker laden“
  eintragen. Ein einzelner 401 mit dem Vermerk „seitdem wieder OK“ war ein kurzer Aussetzer bei
  Bambuddy.
- *HTTP 403*: Der Key ist gültig, aber ein Recht fehlt, oder das Konto seines Besitzers ist
  deaktiviert; die Meldung nennt den Grund. Die Statusabfrage braucht **„Status lesen“**, der Knopf
  braucht **„Drucker steuern“**.
- *HTTP 503*: Bambuddy konnte den Key kurz nicht prüfen; das erholt sich von selbst.
- *HTTP 404*: Adresse zeigt nicht auf Bambuddy oder die Drucker-ID existiert nicht mehr.
- *HTTP 400 beim Test*: kein Fehler — der Drucker wartet gerade nicht auf eine
  Plattenfreigabe.
- *HTTP 429*: Bambuddy begrenzt Abfragen (100/min); das Board schaltet automatisch für
  zwei Minuten auf ein längeres Intervall. Intervall in Schritt 2 erhöhen.
- *Keine Verbindung / Zeitüberschreitung*: Adresse als `IP:Port` (z. B.
  `192.168.1.50:8000`) oder `https://bambuddy.example.com`, Firewall des
  Bambuddy-Rechners prüfen.
- *TLS-Verbindung …*: `https://` funktioniert mit TLS 1.3 und 1.2 (wolfSSL). Die Adresse
  muss ein Domainname sein, und der Server braucht ein Zertifikat einer öffentlichen CA
  (Mozilla-Liste, z. B. Let's Encrypt), das zu diesem Namen passt. Selbstsignierte
  Zertifikate, reine IP-Adressen und `.local`-Namen gehen über https nicht; dafür
  `http://IP:Port` verwenden. Die Meldung nennt die Ursache: Name nicht auflösbar (DNS),
  keine TCP-Verbindung, Zertifikat nicht von einer öffentlichen CA, Name passt nicht,
  keine gemeinsame TLS-Version. Das Ablaufdatum wird nicht geprüft, weil das Board keine
  Uhr hat. Jede https-Anfrage dauert etwa 5 s (jedes Mal ein neuer TLS-Aufbau); http ist
  davon nicht betroffen.

## Firmware-Update

Diese Firmware hat kein Online-Update: Das Board lädt nie selbst Firmware herunter.

- **Über die Oberfläche:** neue `firmware.bin` hochladen (Erweitert), das Board startet
  neu. Falsche Dateien (bootloader.bin, partitions.bin) werden abgewiesen.
- **Über den Browser:** erneut über die Flash-Seite installieren. Einstellungen bleiben
  erhalten, wenn beim Flashen nicht „Erase“ gewählt wird.

## Selbst bauen

```bash
pip install platformio
pio run                 # baut .pio/build/esp32-c3-super-mini/firmware.bin
pio device monitor      # serielle Ausgabe, 115200 Baud
```

GitLab CI (`.gitlab-ci.yml`) baut und testet die Firmware bei jedem Push. Auf dem
Standard-Branch veröffentlicht sie die Flash-Seite mit der Firmware auf GitLab Pages. Jede
Pipeline hebt die Dateien außerdem als Artefakt zum Herunterladen auf (90 Tage). Der
Runner braucht Docker; Pages muss über https laufen, weil Browser Web Serial nur dort
erlauben.

## Lizenz

GPL-2.0-or-later (siehe `LICENSE`). Die Firmware bindet wolfSSL ein, das unter GPL-2.0
steht; frühere Versionen von Bambutton (bis v2.4.0) standen unter MIT.
