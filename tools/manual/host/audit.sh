#!/bin/sh
# The screen audit (audit.cpp), several walks at once, each on its own copy
# of the card template, merged into one page with a picture of each problem.
#
#   tools/manual/host/audit.sh [walks] [steps] [out_dir]
#
# Defaults: 8 walks of 1,000,000 steps into /tmp/pzd-audit. Prints a line
# per problem (none: "clean") and writes <out_dir>/report.html. Also lists
# undefined behaviour the firmware hit on the way (built with UBSan).
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
ROOT=$(cd "$HERE/../../.." && pwd)
WALKS=${1:-8}
STEPS=${2:-1000000}
OUT=${3:-/tmp/pzd-audit}
make -s -C "$HERE" audit
rm -rf "$OUT"
mkdir -p "$OUT"
for s in $(seq 1 "$WALKS"); do
    mkdir -p "$OUT/walk$s"
    cp -R "$ROOT/sdcard-template" "$OUT/sd$s"
    PZD_HOST_SD="$OUT/sd$s" "$HERE/audit" "$STEPS" "$((s + ${SEED0:-0}))" "$OUT/walk$s" > "$OUT/walk$s/out.txt" 2>&1 &
done
wait
rm -rf "$OUT"/sd*
python3 - "$OUT" "$WALKS" <<'EOF'
import csv, html, os, sys
from PIL import Image
out, walks = sys.argv[1], int(sys.argv[2])
seen, rows, ub = {}, [], set()
for s in range(1, walks + 1):
    d = f"{out}/walk{s}"
    for line in open(f"{d}/out.txt", errors="replace"):
        if "runtime error" in line or "no track" in line:
            ub.add(line.split("src/")[-1].strip())
    for r in list(csv.reader(open(f"{d}/report.tsv"), delimiter="\t"))[1:]:
        key = (r[2], r[3], r[4])
        if key in seen:
            seen[key][1] += int(r[1])
            continue
        png = f"walk{s}_{r[0]}.png"
        Image.open(f"{d}/{r[0]}.ppm").save(f"{out}/{png}")
        seen[key] = [png, int(r[1])]
for (page, kind, what), (png, n) in sorted(seen.items()):
    rows.append(f"<tr><td>{html.escape(page)}</td><td>{html.escape(kind)}</td><td>{html.escape(what)}</td>"
                f"<td>{n}</td><td><img src='{png}' width=384></td></tr>")
    print(f"{page}\t{kind}\t{what}\t({n} frames)")
for u in sorted(ub):
    print("UB:", u)
if not seen and not ub:
    print("clean")
open(f"{out}/report.html", "w").write(
    "<!doctype html><meta charset=utf-8><title>Screen audit</title><style>body{font:14px system-ui;"
    "background:#111;color:#eee}td{padding:6px;vertical-align:top;border-bottom:1px solid #333}"
    "img{image-rendering:pixelated}</style><h1>Screen audit</h1><p>" + str(len(seen)) + " problems, "
    + str(len(ub)) + " undefined-behaviour reports</p><table><tr><th>Page<th>Kind<th>Text<th>Frames<th></tr>"
    + "".join(rows) + "</table><pre>" + html.escape("\n".join(sorted(ub))) + "</pre>")
EOF
