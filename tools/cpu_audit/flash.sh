#!/bin/sh
# Flashes src/build/main.bin by the card: the Groovebox restarts as a USB
# drive (editor message 38), the file goes on, the card is ejected, and the
# bootloader installs it. Checks the boot first (check_boot.sh) and waits
# for the Groovebox to answer the editor again.
#   tools/cpu_audit/flash.sh
HERE=$(cd "$(dirname "$0")" && pwd)
SRC="$HERE/../../src"
USB="$HERE/../usbtest"
[ ! "$SRC/build/main.elf" -nt "$SRC/build/main.bin" ] || { echo "main.bin is older than main.elf: build again"; exit 1; }
"$HERE/check_boot.sh" "$SRC/build/main.elf" > /dev/null || { "$HERE/check_boot.sh" "$SRC/build/main.elf"; exit 1; }
"$USB/midisend" sx pzd 01 6000 38 w1000 > /dev/null
for i in $(seq 1 30); do sleep 1; [ -d /Volumes/PZD/SAMPLES ] && break; done
[ -d /Volumes/PZD ] || { echo "the card did not appear"; exit 1; }
cp "$SRC/build/main.bin" /Volumes/PZD/main.bin && sync && cmp "$SRC/build/main.bin" /Volumes/PZD/main.bin || { echo "copy failed"; exit 1; }
for i in 1 2 3 4 5 6; do diskutil eject /Volumes/PZD > /dev/null 2>&1; [ -d /Volumes/PZD ] || break; sleep 2; done
[ -d /Volumes/PZD ] && { echo "eject failed"; exit 1; }
sleep 20
for i in $(seq 1 14); do
    sleep 5
    "$USB/midisend" sx pzd 01 w300 2> /dev/null | grep -q "< 02" && { echo "flashed $(shasum "$SRC/build/main.bin" | cut -c1-7), answering after $((20 + i * 5)) s"; exit 0; }
done
echo "no answer from the Groovebox"
exit 1
