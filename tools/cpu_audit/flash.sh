#!/bin/sh
# Flashes src/build/main.bin ($BUILD_DIR/main.bin if set) by the card: the Groovebox restarts as a USB
# drive (editor message 38), the file goes on, the card is ejected, and the
# bootloader installs it. Checks the boot first (check_boot.sh) and waits
# for the Groovebox to answer the editor again.
#   tools/cpu_audit/flash.sh [check]   (check: look at the build folder only)
HERE=$(cd "$(dirname "$0")" && pwd)
SRC="$HERE/../../src"
USB="$HERE/../usbtest"
BUILD=${BUILD_DIR:-$SRC/build}
[ ! "$BUILD/main.elf" -nt "$BUILD/main.bin" ] || { echo "main.bin is older than main.elf: build again"; exit 1; }
# A copied build folder keeps the old folder's dependency files, so a changed
# header rebuilds nothing and files disagree about a class's layout.
for d in "$BUILD"/*.d; do
    [ -f "$d" ] || continue
    [ "$(head -1 "$d" | sed 's/\.o:.*//; s|.*/||')" = "$(basename "$d" .d)" ] || continue
    o=$(head -1 "$d" | sed 's/:.*//')
    case "$o" in /*) ;; *) o="$SRC/$o" ;; esac
    [ "$(cd "$(dirname "$o")" 2>/dev/null && pwd -P)" = "$(cd "$BUILD" && pwd -P)" ] || { echo "$(basename "$d") belongs to another build folder: make a clean build"; exit 1; }
done
[ "$1" != check ] || { echo "build folder ok"; exit 0; }
"$HERE/check_boot.sh" "$BUILD/main.elf" > /dev/null || { "$HERE/check_boot.sh" "$BUILD/main.elf"; exit 1; }
"$USB/midisend" sx pzd 01 6000 38 w1000 > /dev/null
for i in $(seq 1 30); do sleep 1; [ -d /Volumes/PZD/SAMPLES ] && break; done
[ -d /Volumes/PZD ] || { echo "the card did not appear"; exit 1; }
cp "$BUILD/main.bin" /Volumes/PZD/main.bin && sync && cmp "$BUILD/main.bin" /Volumes/PZD/main.bin || { echo "copy failed"; exit 1; }
for i in 1 2 3 4 5 6; do diskutil eject /Volumes/PZD > /dev/null 2>&1; [ -d /Volumes/PZD ] || break; sleep 2; done
[ -d /Volumes/PZD ] && { echo "eject failed"; exit 1; }
sleep 20
for i in $(seq 1 14); do
    sleep 5
    "$USB/midisend" sx pzd 01 w300 2> /dev/null | grep -q "< 02" && { echo "flashed $(shasum "$BUILD/main.bin" | cut -c1-7), answering after $((20 + i * 5)) s"; exit 0; }
done
echo "no answer from the Groovebox"
exit 1
