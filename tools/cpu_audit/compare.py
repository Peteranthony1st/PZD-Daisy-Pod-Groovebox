# Two folders of profiles of the same runs (before and after a change): the
# audio interrupt's share of all time, and how much of it ran from QSPI.
#   python3 compare.py BEFORE AFTER
import os, sys
from analyse import load

a, b = load(sys.argv[1]), load(sys.argv[2])


def runs(d):
    p = os.path.join(d, "runs.txt")
    return {l.split()[0] + ".BIN": " ".join(l.split()[1:3]) for l in open(p)} if os.path.exists(p) else {}


names = runs(sys.argv[2]) or runs(sys.argv[1])


def stats(prof):
    _, _, pcs, exc = prof
    audio = [p for p, e in zip(pcs, exc) if e in (27, 28)]
    q = sum(1 for p in audio if p >= 0x90000000)
    return 100 * len(audio) / len(pcs), 100 * q / len(pcs)


print("%-26s %24s %22s" % ("", "audio interrupt", "from QSPI"))
ta = tb = 0.0
for pa, pb in zip(a, b):
    sa, sb = stats(pa), stats(pb)
    ta += sa[0]
    tb += sb[0]
    print("%-26s %7.2f%% -> %6.2f%% (%+5.2f)  %5.2f%% -> %5.2f%%" %
          (names.get(pa[0], pa[0])[:26], sa[0], sb[0], sb[0] - sa[0], sa[1], sb[1]))
n = min(len(a), len(b))
print("%-26s %7.2f%% -> %6.2f%% (%+5.2f, %.0f%% less)" % ("average", ta / n, tb / n, (tb - ta) / n, 100 * (ta - tb) / ta))
