#!/usr/bin/env python3
"""Reads the last crash off a CRASH_CATCH=1 build and names its addresses.
   crash.py <main.elf> [clear]"""
import subprocess, sys
from pod import ms, replies, nums

WHAT = {1: "a fault", 2: "the main loop stopped"}
CFSR = {0: "IACCVIOL", 1: "DACCVIOL", 3: "MUNSTKERR", 4: "MSTKERR", 5: "MLSPERR", 7: "MMARVALID",
        8: "IBUSERR", 9: "PRECISERR", 10: "IMPRECISERR", 11: "UNSTKERR", 12: "STKERR", 13: "LSPERR",
        15: "BFARVALID", 16: "UNDEFINSTR", 17: "INVSTATE", 18: "INVPC", 19: "NOCP", 24: "UNALIGNED", 25: "DIVBYZERO"}

r = replies(ms(["64", "w300", "6402", "w300"] + (["6401", "w300"] if "clear" in sys.argv else [])), "65")
if len(r) < 2:
    sys.exit("no answer (is it a CRASH_CATCH=1 build?)")
h = nums(r[0]) + nums(r[1])
v = [h[i] | h[i + 1] << 16 for i in range(0, 58, 2)]
flash = v[28] == 0xF1A5C0DE  # a build with the flash check appended
if flash:
    print("flash check:", "%d bad 4K sectors, the first at %08x" % (v[26], 0x90040000 + v[27] * 4096) if v[26] else "good")
if v[0] != 0xC4A5D00D:
    sys.exit("no crash noted")


def where(a):
    return subprocess.run(["arm-none-eabi-addr2line", "-Cfie", sys.argv[1], hex(a & ~1)],
                          capture_output=True, text=True).stdout.replace("\n", " ")


print(WHAT.get(v[1], v[1]), " CFSR %08x" % v[10], [n for b, n in CFSR.items() if v[10] >> b & 1],
      "HFSR %08x BFAR %08x MMFAR %08x" % (v[11], v[12], v[13]))
print("sp %08x exc %08x _impure_ptr %08x" % (v[14], v[15], v[16]))
print(" ".join("%s=%08x" % p for p in zip("r0 r1 r2 r3 r12 lr pc xpsr".split(), v[2:10])))
if v[1] == 1:
    print("pc", where(v[8]))
    print("lr", where(v[7]))
for a in v[17:26 if flash else 29]:
    if a:
        print("  %08x" % a, where(a - 2))
