#!/bin/sh
# Builds the firmware for this PC and runs it against a simulated Bambuddy.
# Needs g++ and ArduinoJson as fetched by "pio run". SRC=<dir> tests other
# sources (e.g. an older checkout).
set -e
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
SRC=${SRC:-$root/src}
AJ=${AJ:-$root/.pio/libdeps/esp32-c3-super-mini/ArduinoJson/src}
OUT=${OUT:-${TMPDIR:-/tmp}/bambutton-sim}
mkdir -p "$OUT"
flags="-DBAMBUTTON_HOST_SIM -std=gnu++17 -O1 -w -DARDUINOJSON_ENABLE_ARDUINO_STRING=1 -DARDUINOJSON_ENABLE_ARDUINO_STREAM=1 -DARDUINOJSON_ENABLE_ARDUINO_PRINT=0 -DARDUINOJSON_ENABLE_PROGMEM=0 -I$here/stubs -I$AJ"
pids=""
for f in "$SRC/main.cpp" "$SRC/Station.cpp" "$SRC/Bambuddy.cpp" "$SRC/Settings.cpp" "$here/sim.cpp"; do
  g++ $flags -c "$f" -o "$OUT/$(basename "$f" .cpp).o" &
  pids="$pids $!"
done
for p in $pids; do wait "$p"; done
g++ "$OUT"/main.o "$OUT"/Station.o "$OUT"/Bambuddy.o "$OUT"/Settings.o "$OUT"/sim.o -o "$OUT/sim"
exec "$OUT/sim" "$@"
