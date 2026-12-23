#!/bin/sh
# Before flashing anything that changes what lives in ITCM: the reset
# handler runs before ITCM is filled, and calls memset and memcpy itself,
# so nothing it calls may be in ITCM (0x0-0xFFFF) -- if it is, the Pod
# crashes at every power-up. Also lists the functions reached through
# veneers into ITCM, for a look.
#   tools/cpu_audit/check_boot.sh [path/to/main.elf]
ELF=${1:-$(dirname "$0")/../../src/build/main.elf}
R=$(arm-none-eabi-nm "$ELF" | awk '$3=="Reset_Handler"{print $1}')
[ -n "$R" ] || { echo "no Reset_Handler in $ELF"; exit 1; }
CALLS=$(arm-none-eabi-objdump -d "$ELF" --start-address=0x$R --stop-address=$(printf '0x%x' $((0x$R + 0x80))) |
        grep -oE "bl[x]?\s+[0-9a-f]+ <[^>]+>")
echo "Reset_Handler calls:"
echo "$CALLS" | sed 's/^/  /'
BAD=0
for a in $(echo "$CALLS" | awk '{print $2}'); do
    [ $((0x$a)) -lt $((0x10000)) ] && BAD=1
    case "$(echo "$CALLS" | grep "$a")" in *_veneer*) BAD=1 ;; esac
done
if [ $BAD = 1 ]; then
    echo "FAIL: the reset handler calls into ITCM (or through a veneer) -- the Pod would not boot."
    exit 1
fi
echo "OK: nothing the reset handler calls is in ITCM."
