#!/usr/bin/env python3
# Loops on the Groovebox itself (needs the CPU_AUDIT build), in parts of a
# minute or two: record | save | speed. "record" loads Demo Song,
# prints a track into a 38.4 s loop, overdubs another and undoes it; "save"
# saves that to a new slot, loads it, checks it and deletes it again;
# "speed" follows the loop against the beat at several speeds.
import sys, time
from pod import LOOPER_SETTING, ms, nums, replies, set_setting

def ask(body, cmd="63", tries=5, wait=150):
    for _ in range(tries):
        r = replies(ms([body, "w%d" % wait]), cmd)
        if r:
            return nums(r[-1]) if cmd == "63" else r[-1]
    raise SystemExit("NO ANSWER from the Groovebox")

bad = 0
def ok(c, what):
    global bad
    bad += not c
    print("%s %s" % ("ok  " if c else "BAD ", what), flush=True)

def once(arg, wait):
    """A move that mustn't be sent twice: sent once, then its answer waited for."""
    r = replies(ms(["6209%02X" % arg, "w%d" % wait]), "63")
    return nums(r[-1]) if r else None

def prints(first):
    """Prints a track with notes to loop 1, the first from this one on."""
    for t in range(first, 8):
        v = once(16 + t, 300)
        if v and v[2]:
            print("     printing track %d" % (t + 1), flush=True)
            return t
    raise SystemExit("no track to print")

def loop(): return ask("620800")            # length, state, place, /1000, beat's place, /1000
def crc():  return tuple(ask("620804", wait=1500))
def until_playing(limit):
    end = time.time() + limit
    while time.time() < end:
        v = loop()
        if v[1] == PLAYING and v[0]:
            return True
        time.sleep(1)
    return False
def off_ms(v):
    d = (v[2] + v[3] / 1000) - (v[4] + v[5] / 1000)
    n = v[0]
    return ((d + n / 2) % n - n / 2) / 48

# LayerState's order in looper_layer.h
import os, re
h = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../src/looper_layer.h")).read()
names = re.findall(r"^\s*(\w+),?\s*(?://.*)?$", re.sub(r"//.*", "", h[h.index("enum class LayerState"):].split("{", 1)[1].split("}", 1)[0]), re.M)
PLAYING = names.index("Playing")

part = sys.argv[1]
if part == "record":
    ms(["40080000", "w300", "420800000000", "w300", "4408%02X%02X00" % (1000 & 127, 1000 >> 7), "w12000"])
    if b"Demo Song" not in ask("4608", "47"):
        raise SystemExit("Demo Song isn't loaded")
    ms([set_setting(LOOPER_SETTING, 1), "w300"])
    ask("620A32")
    v = once(0, 500)
    print("loop length to record: %s samples" % (v and v[3]))
    open("/tmp/pzd_loop_track", "w").write(str(prints(0)))
elif part == "recorded":
    ok(until_playing(80), "recorded")
    v = loop(); ok(v[0] == 1843200, "the loop is %.1f s long" % (v[0] / 48000))
    a = crc(); print("     checksum", a); ok(a[:2] != (0, 0), "has audio"); ok(crc() == a, "stays the same as it plays")
    bar = 2400 # ms at 100 BPM; recording starts on any bar, so whole ones are fine
    d = (off_ms(loop()) + bar / 2) % bar - bar / 2
    ok(abs(d) < .1, "on a bar line to %.3f ms" % d)
    open("/tmp/pzd_loop_crc", "w").write(repr(a)); prints(int(open("/tmp/pzd_loop_track").read()) + 1)
elif part == "undo":
    a = eval(open("/tmp/pzd_loop_crc").read())
    ok(until_playing(100), "overdubbed"); b = crc(); ok(b != a, "the overdub changed it")
    once(1, 3000); ok(crc() == a, "undo brings every sample back")
elif part == "save":
    a = eval(open("/tmp/pzd_loop_crc").read())
    ok(crc() == a, "before saving"); t = time.time(); v = once(2, 45000); print("     saved to its own new slot:", v)
    ok(bool(v) and v[0] > 0, "saved")
    ask("620905") # nothing: just that it answers
elif part == "load":
    a = eval(open("/tmp/pzd_loop_crc").read())
    once(0, 500); ok(ask("620800")[0] == 0, "cleared"); v = once(3, 45000); print("     ", v)
    ok(crc() == a, "loaded back: every sample the same")
    v = once(4, 3000); ok(bool(v) and v[0] == 0, "the test's save deleted")
elif part == "speed":
    print("speed %.4f" % (ask("620A%02X" % int(sys.argv[2]))[0] / 10000)); time.sleep(1)
    first, worst, t0, cpu = off_ms(loop()), 0, time.time(), []
    while time.time() - t0 < float(sys.argv[3]):
        d = off_ms(loop()) - first; worst = d if abs(d) > abs(worst) else worst
        c = ask("6204"); cpu += [c[14] / 100] if len(c) == 22 else []; time.sleep(1) # a reply can come cut short
    print("   slid %.3f ms at most in %d s; Loop CPU %.2f%%" % (worst, time.time() - t0, sum(cpu) / len(cpu)))
    ok(abs(worst) < 1, "stays with the beat")
print("%d problems" % bad)
