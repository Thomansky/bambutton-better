# Bambutton (ESP32-C3, C++)

🇬🇧 English · 🇩🇪 [Deutsch](README.de.md)

A physical button that clears the build plate in [Bambuddy](https://bambuddy.cool).
The LED shows the printer state, one press acknowledges the plate and lets the next
queued job start. **One ESP32-C3 serves two printers.** The web UI is available in
English and German (toggle in the top right corner; the board remembers the choice).

## What version 2.0 changes

Version 2.0 reworks Wi-Fi setup and connection handling. The most common problems of
the 1.x firmware and their causes:

| Problem before | Cause | Now |
|---|---|---|
| Wi-Fi setup often failed, the board stayed in the setup network | The ESP32-C3 Super Mini has a badly matched antenna; at full transmit power (19.5 dBm) the connection often never comes up. The firmware never limited the power. | Transmit power defaults to 8.5 dBm (changeable in the UI) |
| After a power cut the board stayed in the setup network for good | Exactly one 20 s connection attempt at boot, then the setup network and never another try. A router needs 1–3 minutes after a power cut. | The board keeps trying to join the home network forever. The setup network only appears while there is no connection and closes again by itself. |
| Wrong password → no feedback, the board restarted and was gone | Save and restart without a test | The connection is tested live while the phone stays on the setup network. Errors in plain words (network not found, password rejected, no IP from the router …). Only working credentials are stored. |
| The board could not be found after setup | No mDNS, hostname never applied | Reachable as `http://bambutton.local/`; IP and name are shown right after connecting |
| The setup page did not open on some phones | DNS replies were refused for modern devices (EDNS), no redirect for the OS connectivity probes | Own captive-portal DNS, redirects for Android, iOS and Windows |
| UI and buttons froze on "load printers" / "test button"; watchdog reboot every 3 minutes in setup mode | Bambuddy calls ran on the main loop; the Bambuddy task never started in setup mode, so its heartbeat stalled | All Bambuddy calls run in the background task; the page polls for the result |
| A button press fired minutes later when Wi-Fi came back | The press waited in the queue indefinitely | A press expires after 30 s; the LED flickers briefly if it could not be delivered |
| "Test button" reported an error although everything worked | Bambuddy answers HTTP 400 when no print is waiting for the acknowledgement | Shown as "connection OK, nothing to clear" |

Still included: Wi-Fi power save off, every error visible in the web UI, a single
`firmware.bin` (flashable from the browser, OTA afterwards), watchdog against hangs.

## Install

**The easiest way:** open the flash page —

### 👉 this project's GitLab Pages site

The address is under *Deploy → Pages* in the GitLab project. Do not use the upstream page
(thomansky.github.io): it installs the original firmware without https support.

Plug the board in with a data cable, click "Connect & install", done.
Needs Chrome or Edge on a desktop (Web Serial); Firefox and Safari cannot do this.

Alternatively, locally:

```bash
pio run -t upload
```

## Setup

**Directly on the flash page (USB):** right after installing, the flash page offers
**"Connect to Wi-Fi"** (Improv Wi-Fi over the serial port). Pick your network from the list,
enter the password, and the board connects and shows a link to its web UI. This also works
any time later: plug the board in, click "Connect" on the flash page and choose "Connect to
Wi-Fi". Then continue with step 4 below.

**Or with your phone:**

1. After flashing, the board opens the Wi-Fi network **`Bambutton-Setup`** (no password;
   one can be set later in the UI).
2. Connect your phone to it. The setup page opens by itself; if it does not, enter
   **http://192.168.4.1/** in the browser.
3. Pick your Wi-Fi from the list (2.4 GHz only), enter the password, optionally change
   the device name, **"Connect & save"**. The board tries the connection right away while
   your phone stays on the setup network. After a few seconds the result is on the page:
   on success the **IP address and name** (e.g. `http://bambutton.local/`), on failure
   the reason. If your phone closes the setup view during the switch, simply reopen it.
4. Reconnect phone or PC to the home network and open `http://bambutton.local/` (or the
   IP shown). The setup network closes by itself once you have left it (90 s after
   connecting at the earliest, 5 minutes at the latest), or immediately via the button
   on the page.
5. Enter the Bambuddy address (`IP:port`) and API key, **"Test, save & load printers"**,
   assign printers to the two buttons, save. A test that succeeds stores address and key right
   away and shows which rights Bambuddy grants the key.

The API key is created in Bambuddy under *Settings → API Keys*. It needs the switches
**Read Status** (status polls) and **Control Printer** (clearing the plate; off by default on a
new key). The status page shows the first characters of the stored key (`bb_xxxxx…`), the same
prefix Bambuddy lists for each key, so you can tell which key the board uses.

### When the setup network appears and when it disappears

- It is open **after boot when no Wi-Fi is stored** (until the auto-off below).
- It appears **automatically** when the stored Wi-Fi is not reachable 30 s after boot,
  or later drops out for more than a minute. The board keeps trying to reach the home
  network in parallel (power cut: the router eventually comes back and the board
  connects without any action).
- It **closes by itself** once the home network is up: 90 s after connecting when nobody
  is on the setup network any more, 5 minutes after connecting at the latest.
- Without a home network it **switches off by itself after 15 minutes** (Advanced →
  "Close the setup network automatically after"; 5 to 60 minutes or never), as soon as
  nobody is connected to it. The board keeps trying to reach the home network; the setup
  network only comes back when someone opens it.
- It can be opened any time by **holding any button for 5 seconds** (the LED blinks fast
  to confirm; open for 10 minutes), in the UI (Advanced → "Open setup network for 10
  minutes"), by **holding button A while powering on** (open for 5 minutes regardless of
  the home network), or over USB from the flash page ("Connect to Wi-Fi").
- If a Wi-Fi is stored and no connection comes up for 30 minutes, the board restarts,
  provided nobody is on the setup network (self-healing in case the Wi-Fi stack got
  stuck).

## Wiring

```
Button A:  LED = GPIO3,  switch = GPIO4
Button B:  LED = GPIO5,  switch = GPIO6
```

Switch to `3V3` (internal pull-down), LED through a series resistor to `GND`. No 5 V on
the GPIOs. The pins are fixed in the firmware (`src/Settings.cpp`).

A **short press** (released within 1.5 s) clears the plate. **Holding for 5 s** opens the
setup network for 10 minutes (the LED blinks fast to confirm). Anything in between does
nothing.

## LED meaning

| Pattern | Meaning |
|---|---|
| off | no printer assigned (or idle mode "always off") |
| follows the chamber light | normal operation (switchable to "always on" / "always off" / "follows printer status", see below) |
| ramps up from dark to bright (1 s), repeats | *Follows printer status* only: the printer is **preparing** (heating, homing, levelling, flow calibration, nozzle cleaning: state PREPARE or SLICING, or RUNNING with a stage other than 0) |
| steady on | *Follows printer status* only: the printer is **printing** (RUNNING, stage 0) |
| long on, short off (1.5 s on, 0.5 s off) | *Follows printer status* only: the print is **paused** (PAUSE) |
| even blink (0.4 s) | plate needs clearing — the next press releases the **next print** |
| 3× quick + 1× short | plate needs clearing — the next press releases a **calibration** |
| slow fade up and down (3 s) | a **calibration** runs, or starts by itself in a moment; nothing to press |
| very fast blink | request to Bambuddy in flight |
| two calm blinks after a press | Bambuddy accepted the acknowledgement |
| short flicker after a press | rejected or undeliverable (no Wi-Fi, Bambuddy unreachable, printer not waiting) |
| short flash every 2 s | no link: no Wi-Fi or Bambuddy not answering |
| fast blink on request from the UI | "identify" — shows which button is meant |

**LED when idle** (step 3 in the web UI) has four choices: *follows the chamber light*
(default), *always on*, *always off* and *follows printer status*. The last one keeps the LED
**dark while nothing happens**, whatever the chamber light does, and lights it only for a job
on the printer: ramping = preparing, steady = printing, long on / short off = paused. Bambu printers
report RUNNING for the whole job, so the board uses the stage (`stg_cur`) as well: 0 means
printing, anything else is start-up work. Once a job has reached stage 0, later stages (a
filament change in a multi-colour print) no longer restart the ramp. After a job the usual
plate patterns take over (blink until the plate is released). A job waiting in Bambuddy's queue
does not count (no extra Bambuddy request is made).
The other three choices behave exactly as before. All the patterns above that are not in
this table (plate release, calibration, no link, press feedback) keep priority over the
status patterns.

**Print or calibration next?** (*Show calibrations*, step 3 in the web UI, on by default)

- A press always does the same: it tells Bambuddy the plate is clear. What happens next is
  Bambuddy's decision, and the LED shows it beforehand. When Bambuddy has a calibration planned
  for the printer that only waits for the plate, the LED shows *3× quick + 1× short* instead of
  the even blink.
- After that press the LED fades until the calibration is over — also while Bambuddy still
  waits for the bed to cool down. Then the plate is up for release again, and the LED shows
  what comes next: another calibration or a print.
- This needs a Bambuddy that starts calibrations by itself from its maintenance plan
  (`GET /maintenance/runs/active`, requested in
  [maziggy/bambuddy#3127](https://github.com/maziggy/bambuddy/issues/3127)). With any other
  Bambuddy a release always shows the even blink; the status page says so. The API key needs no
  further right than *Read Status*.
- For the vision encoder calibration of the H2 series the plate has to be swapped before the
  press. The LED does not tell the calibrations apart; the status page names the one that is
  next.
- The LED also fades during a calibration started from Bambu Studio's calibration tab or at the
  printer. The board recognises it by the job's name, like Bambuddy: `auto_cali_for_user`,
  `auto_cali_for_user_param`, `calibrate_motion_precision`, `pa_line_calib_mode`,
  `pa_pattern_calib_mode` and anything under `/usr/...`. Calibration steps at the start of a
  print (`auto_pa_line_calib_mode`, bed levelling …) belong to the print and do not fade.
- While a printer has a job, the LED never asks for the plate — not even if a print was started
  from the slicer or at the printer without releasing the plate first.
- A printer that is off or offline shows no chamber light. A plate that still has to be
  released keeps blinking.
- For 90 seconds after a press the board asks Bambuddy about that printer at least every
  2 seconds, so the job start reaches the LED quickly (not while Bambuddy throttles the board
  with HTTP 429).

## Diagnostics

The **Status & diagnostics** section of the web UI shows live: Wi-Fi state with signal
quality, the reason of the last failed connection attempt, whether the setup network is
open, per button the printer, what the LED shows right now and why, and its last error,
and the number of Bambuddy polls and errors. **"Test button now"** fires exactly the same
`clear-plate` call as a real press and shows HTTP status, answer and duration — no serial
console needed.

The serial console (115200 baud) additionally logs every Wi-Fi event with its reason, a
health line every 30 s (heap, RSSI, setup network, polls) and every Bambuddy error.

## Troubleshooting

**Cannot connect to Wi-Fi**
- The ESP32-C3 only does **2.4 GHz**. Routers that use one name for 2.4 and 5 GHz usually
  work anyway; otherwise create a dedicated 2.4 GHz network.
- "Password rejected" although the password is right: **WPA3-only** networks are not
  supported, use WPA2 or WPA2/WPA3 mixed mode.
- "The router dropped the connection" / "network not found" at short range: check the
  **transmit power** under *Advanced*. 8.5 dBm is almost always the best choice for the
  Super Mini; higher values frequently make the connection worse.
- A weak USB supply (thin cable, weak charger) makes the board reset while transmitting —
  try another cable or charger.
- Hidden networks: choose "other network (manual)" and type the name.

**The setup page does not open by itself**
- Enter `http://192.168.4.1/` in the browser. Switch mobile data off briefly if the phone
  otherwise reaches the internet via LTE.

**Board cannot be found after setup**
- `http://bambutton.local/` works on iPhone, Mac, Windows 10/11 and most Android devices;
  otherwise use the IP shown on the setup page or look in the router for the hostname
  (default `bambutton`; a new name shows up in the router after the next connection).

**Bambuddy errors**
- *HTTP 401*: Bambuddy does not accept the key at all — unknown, disabled, expired or deleted
  (deleting the user who owns it deletes the key too; so does restoring an older database).
  It is never a missing right.
  Compare the key prefix on the status page with *Settings → API Keys*, create a new key if
  needed and enter it with "Test, save & load printers". A single 401 that is marked "working
  again since then" was a brief hiccup on Bambuddy's side.
- *HTTP 403*: the key is valid but lacks a right, or its owner's account is deactivated; the
  message names the reason. Status needs **Read Status**, the button needs **Control Printer**.
- *HTTP 503*: Bambuddy could not check the key for a moment; it recovers by itself.
- *HTTP 404*: the address does not point at Bambuddy or the printer ID no longer exists.
- *HTTP 400 on test*: not an error — the printer is not waiting for a plate clear.
- *HTTP 429*: Bambuddy limits requests (100/min); the board automatically switches to a
  longer interval for two minutes. Raise the interval in step 2.
- *No connection / timeout*: address as `IP:port` (e.g. `192.168.1.50:8000`) or
  `https://bambuddy.example.com`, check the firewall of the Bambuddy host.
- *TLS connection …*: `https://` works with TLS 1.3 and 1.2 (wolfSSL). The address must
  be a domain name, and the server needs a certificate from a public CA (Mozilla list,
  e.g. Let's Encrypt) that matches that name. Self-signed certificates, bare IP addresses
  and `.local` names do not work over https; use `http://IP:port` for those. The message
  names the cause: name not resolvable (DNS), no TCP connection, certificate not from a
  public CA, name mismatch, no common TLS version. Certificate dates are not checked
  because the board has no clock. Each https request takes about 5 s (new TLS handshake
  every time); plain http is unaffected.

## Firmware update

There is no online update in this firmware: the board never downloads firmware by itself.

- **Via the UI:** upload a new `firmware.bin` (Advanced), the board restarts. Wrong files
  (bootloader.bin, partitions.bin) are rejected.
- **Via the browser:** install again from the flash page. Settings survive when "Erase"
  is not selected while flashing.

## Build it yourself

```bash
pip install platformio
pio run                 # builds .pio/build/esp32-c3-super-mini/firmware.bin
pio device monitor      # serial output, 115200 baud
```

GitLab CI (`.gitlab-ci.yml`) builds and tests the firmware on every push. On the default
branch it publishes the flash page with the firmware to GitLab Pages. Every pipeline also
keeps the files as a downloadable artifact (90 days). The runner needs Docker; Pages must
be served over https, because browsers allow Web Serial only there.

## License

GPL-2.0-or-later (see `LICENSE`). The firmware links wolfSSL, which is licensed under
GPL-2.0; earlier versions of Bambutton (up to v2.4.0) were MIT.
