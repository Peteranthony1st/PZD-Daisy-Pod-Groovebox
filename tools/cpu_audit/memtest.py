# The audit build's memory timing test (editor message 62 00): what a read,
# a cache miss and a write cost in each memory, and code run cold and hot.
#   python3 memtest.py [runs]
import sys
from pod import ms, replies, nums

for run in range(int(sys.argv[1]) if len(sys.argv) > 1 else 3):
    r = replies(ms(["6200", "w500"]), "63")
    if not r:
        raise SystemExit("no answer: is the CPU_AUDIT build on the Groovebox?")
    v = nums(r[0])
    print("cycles per access (sequential: 1024 words; latency: a chain of 128 loads, one a cache line)")
    for i, name in enumerate(["DTCM", "AXI", "D2", "SDRAM", "QSPI"]):
        x = v[i * 5:i * 5 + 5]
        print("  %-6s read hot %5.2f cold %5.2f | latency hot %5.1f cold %5.1f | write %5.2f" %
              (name, x[0] / 1024, x[1] / 1024, x[2] / 128, x[3] / 128, x[4] / 1024))
    c = v[25:29]
    print("  code (768 instructions, both copies in QSPI): cold %.2f, hot %.2f / %.2f cycles an instruction" %
          (c[2] / 768, c[1] / 768, c[3] / 768))
    print()
