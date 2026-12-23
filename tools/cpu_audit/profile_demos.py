# Profiles the demo Performances with their songs playing, on the audit
# build: for each, load it, turn the Looper on (songs need it), play the song
# from its start, record ~10 s of samples (PROF<n>.BIN on the card), and read
# the CPU meter; then fetch the files and the build's main.elf into DIR.
#   python3 profile_demos.py DIR [demo numbers, 0-6; default all]
#   0 Demo Song, 1 Dexed, 2 Ensemble and Organ, 3 Grains, 4 Samplers, 5 Sidechain, 6 Supersaw
# The profile numbering restarts at every boot, so run this straight after
# flashing (or a restart), and fetch before profiling again.
import os, shutil, sys, time
from pod import DEMOS, LOOPER_SETTING, REPO, cpu, fetch, ms, nums, replies, set_setting

if len(sys.argv) < 2:
    raise SystemExit("usage: profile_demos.py DIR [demo numbers 0-6]")
dest = sys.argv[1]
which = [int(x) for x in sys.argv[2:]] or list(range(len(DEMOS)))
log = []
for n, d in enumerate(which):
    s = 1000 + d  # the demos are slots 1000 + their place in the list
    out = ms(["40080000", "w300", "420800000000", "w300", "4408%02X%02X00" % (s & 127, s >> 7), "w9000", "4608", "w500"])
    loaded = replies(out, "47")
    name = loaded[-1][7:].split(b"\0")[0].decode(errors="replace") if loaded else "?"
    ms([set_setting(LOOPER_SETTING, 1), "w300", "2A00", "w500"])
    song = replies(ms(["26", "w300"]), "27")
    playing = bool(song) and song[0][1] == 1
    time.sleep(3)
    ms(["620114", "w300"])  # 20 s asked; the buffer holds ~9.9 s
    t0 = time.time()
    peak = avg = 0.0
    st = None
    while time.time() - t0 < 30:
        time.sleep(2)
        a, p = cpu()
        if a is not None:
            avg = max(avg, a)
            peak = max(peak, p)
        r = replies(ms(["6202", "w300"]), "63")
        st = nums(r[0]) if r else None
        if st and st[2]:
            break
    ms(["2A7F", "w300"])
    line = "PROF%d  %-20s (%s) %s  CPU meter avg %.1f%% peak %.1f%%" % (
        n, DEMOS[d], name, "playing" if playing else "SONG NOT PLAYING", avg, peak)
    print(line)
    sys.stdout.flush()
    log.append(line)
got = fetch("PROF", dest)
shutil.copy(os.path.join(REPO, "src", "build", "main.elf"), dest)
with open(os.path.join(dest, "runs.txt"), "w") as f:
    f.write("\n".join(log) + "\n")
print("fetched %s and main.elf into %s" % (", ".join(got), dest))
