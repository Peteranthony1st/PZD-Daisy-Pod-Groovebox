#!/bin/sh
# Finds objects whose default values would be lost at startup. main()
# wipes the DTCM, D2 and SDRAM .bss sections and then runs the
# constructors; an object there whose defaults the compiler worked out in
# advance has no constructor to run, and starts as all 0. The cure is a
# written-out constructor in its class (see DexedBus). The Mac build
# doesn't wipe, so it can't show this.
#   tools/cpu_audit/check_defaults.sh
# Scratch objects that are always filled before use are listed in SCRATCH.
cd "$(dirname "$0")/../../src" || exit 1
T=$(mktemp -d) && mkdir "$T/b"
make -n BUILD_DIR="$T/b" 2>/dev/null >"$T/log"
for f in $(grep -lE "DSY_(DTCM|D2|SDRAM)_BSS" *.cpp); do
    C=$(grep -E "arm-none-eabi-g\+\+ -c .* $f -o" "$T/log" | head -1 |
        sed -e 's/-Wa,[^ ]*//' -e 's/-flto[^ ]*//g' -e 's/-MMD -MP -MF"[^"]*"//' \
            -e 's/-MMD -MP -MF[^ ]*//' -e 's# -c # -S #' -e "s#-o [^ ]*#-o $T/$f.s#")
    [ -n "$C" ] || { echo "no compile command for $f"; continue; }
    eval "$C" 2>&1 | grep "error" &
done
wait
python3 - "$T" <<'P'
import sys, glob, re, os
SCRATCH = ('g_scene_stage', 'synths', 'presets', 'render_arp')
fail = False
files = sorted(glob.glob(sys.argv[1] + '/*.s'))
for p in files:
    sec = cur = ''
    n, bad = set(), {}
    for l in open(p):
        s = l.strip()
        if s.startswith('.section'):
            sec = s.split()[1].split(',')[0]
        elif s in ('.text', '.data', '.bss'):
            sec = s
        m = re.match(r'^([A-Za-z_][\w.$]*):', l)
        if m:
            cur = m[1]
        if re.match(r'\.(dtcmram_bss|d2_bss|sdram_bss)', sec) and cur:
            n.add(cur)
            m = re.match(r'\.(word|short|byte|4byte|2byte|ascii)\s+(.*)', s)
            if m and m[2].strip() not in ('0', '0x0'):
                bad[cur] = bad.get(cur, 0) + 1
    lost = {k: v for k, v in bad.items() if not any(x in k for x in SCRATCH)}
    fail |= bool(lost)
    print('  %-24s %3d objects  %s' % (os.path.basename(p)[:-2], len(n),
                                       'LOST DEFAULTS: %s' % lost if lost else 'ok'))
if not files:
    print('FAIL: nothing compiled')
    sys.exit(1)
print('FAIL: see above.' if fail else 'OK: no defaults lost.')
sys.exit(fail)
P
R=$?; rm -rf "$T"; exit $R
