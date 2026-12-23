# Reads a folder of PROF<n>.BIN files with the main.elf they were taken on:
# where the time went, by context (the audio interrupt, the main loop, the
# other interrupts), by memory (ITCM or QSPI) and by function, including
# the functions the compiler inlined.
#   python3 analyse.py DIR                  every profile: contexts and top functions
#   python3 analyse.py DIR --inlined audio  the audio interrupt by inlined function
#   python3 analyse.py DIR --itcm           ITCM's functions: their size and time
import bisect, collections, os, struct, subprocess, sys

CTX = {0: "main loop", 27: "audio", 28: "audio", 29: "knob ADC", 66: "control tick", 117: "USB"}
GROUPS = {"audio": (27, 28), "main": (0,), "adc": (29,), "tick": (66,), "usb": (117,)}


def load(d):
    profs = []
    for f in sorted(os.listdir(d)):
        if f.startswith("PROF") and f.endswith(".BIN"):
            raw = open(os.path.join(d, f), "rb").read()
            magic, cnt, hz, _ = struct.unpack("<4I", raw[:16])
            pcs = struct.unpack("<%dI" % cnt, raw[16:16 + 4 * cnt])
            profs.append((f, hz, pcs, raw[16 + 4 * cnt:16 + 5 * cnt]))
    return profs


def symbols(elf):
    out = subprocess.run(["arm-none-eabi-nm", "-n", "-S", "-C", elf], capture_output=True, text=True).stdout
    syms = []
    for l in out.splitlines():
        p = l.split(None, 3)
        if len(p) == 4 and p[2].lower() in "tw":
            syms.append((int(p[0], 16), int(p[1], 16), p[3]))
    syms.sort()
    return syms


def region(pc):
    return "ITCM" if pc < 0x10000 else "QSPI" if 0x90000000 <= pc < 0x98000000 else "other"


def main():
    d = sys.argv[1]
    elf = os.path.join(d, "main.elf")
    profs = load(d)
    syms = symbols(elf)
    starts = [s[0] for s in syms]

    def sym(pc):
        i = bisect.bisect_right(starts, pc) - 1
        return syms[i][2] if i >= 0 and pc < syms[i][0] + max(syms[i][1], 2) else "?%08x" % pc

    runs = {}
    if os.path.exists(os.path.join(d, "runs.txt")):
        for l in open(os.path.join(d, "runs.txt")):
            runs[l.split()[0] + ".BIN"] = l.strip()

    if "--inlined" in sys.argv:
        want = GROUPS[sys.argv[sys.argv.index("--inlined") + 1]]
        pcs = [p for _, _, ps, ex in profs for p, e in zip(ps, ex) if e in want]
        total = sum(len(ps) for _, _, ps, _ in profs)
        uniq = sorted(set(pcs))
        res = subprocess.run(["arm-none-eabi-addr2line", "-e", elf, "-f", "-i", "-C", "-s", "-a"] +
                             ["%x" % p for p in uniq], capture_output=True, text=True).stdout.splitlines()
        frames, cur = {}, None
        for l in res:
            if l.startswith("0x"):
                cur = int(l, 16)
                frames[cur] = []
            else:
                frames[cur].append(l)
        inner = collections.Counter()
        for p in pcs:
            fr = frames.get(p, ["?"])
            inner[(fr[0].split("(")[0], region(p))] += 1
        print("innermost function, % of all time across the profiles:")
        for (k, r), v in inner.most_common(40):
            print("  %5.2f%%  %-4s %s" % (100 * v / total, r, k[:90]))
        return

    if "--itcm" in sys.argv:
        hits = collections.Counter()
        total = 0
        for _, _, ps, _ in profs:
            total += len(ps)
            for p in ps:
                if p < 0x10000:
                    hits[sym(p)] += 1
        rows = [(s[1], hits[s[2]], s[2]) for s in syms if s[0] < 0x10000]
        print("ITCM: %d bytes in %d functions" % (sum(r[0] for r in rows), len(rows)))
        for size, h, name in sorted(rows, reverse=True)[:40]:
            print("  %6d B  %5.2f%%  %s" % (size, 100 * h / total, name[:80]))
        return

    for f, hz, pcs, exc in profs:
        cnt = len(pcs)
        ctx = collections.Counter(CTX.get(e, "irq %d" % (e - 16)) for e in exc)
        audio = [p for p, e in zip(pcs, exc) if e in (27, 28)]
        reg = collections.Counter(region(p) for p in audio)
        print("== %s  %s" % (f, runs.get(f, "")))
        print("   contexts: " + ", ".join("%s %.1f%%" % (k, 100 * v / cnt) for k, v in ctx.most_common(6)))
        print("   audio interrupt by memory: " + ", ".join("%s %.1f%%" % (k, 100 * v / cnt) for k, v in reg.most_common()))
        for (fn, r), v in collections.Counter((sym(p), region(p)) for p in audio).most_common(10):
            print("     %5.2f%%  %-4s %s" % (100 * v / cnt, r, fn[:90]))


if __name__ == "__main__":
    main()
