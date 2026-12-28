# CPU and memory audit

Measures where the Groovebox's processor time goes and what each memory
costs, on the Groovebox itself. Used to decide what lives in ITCM and to
check every change by measurement rather than estimate.

## The audit build

    cd src && make clean && make CPU_AUDIT=1 && cd ..
    tools/cpu_audit/flash.sh

`CPU_AUDIT=1` adds `src/cpu_audit.cpp`: editor message 62 runs the memory
test, starts the profiler (TIM7 at 9973 Hz, above the audio interrupt,
recording the interrupted address and which interrupt it was into SDRAM,
written to `PROF<n>.BIN` on the card) and reads the CPU meter. A normal
`make` leaves all of it out. Build normally again before a release.

The scripts need Python 3, the Arm toolchain on the PATH (`arm-none-eabi-nm`,
`objdump`, `addr2line`) and `tools/usbtest/midisend` built (see its README),
with the Groovebox connected by USB.

| Script | Does |
|---|---|
| `flash.sh` | Installs `src/build/main.bin` through the card (the Groovebox as a USB drive), after `check_boot.sh` |
| `check_boot.sh` | Checks nothing the reset handler calls is in ITCM: it runs before ITCM is filled, so a C library function moved there would stop the firmware starting |
| `memtest.py` | Cycles per read, cache miss and write in DTCM, AXI, D2, SDRAM and QSPI, and code from QSPI cold and hot |
| `profile_demos.py DIR` | Profiles the demo Performances with their songs playing (~10 s each), then fetches the profiles and `main.elf` into DIR |
| `analyse.py DIR` | Time by context, memory and function; `--inlined audio` by inlined function; `--itcm` ITCM's functions by size and time |
| `compare.py BEFORE AFTER` | The audio interrupt before and after a change, demo by demo |

A change, measured:

    tools/cpu_audit/profile_demos.py /tmp/before      # on the build before
    (make the change, make CPU_AUDIT=1, flash.sh)
    tools/cpu_audit/profile_demos.py /tmp/after
    tools/cpu_audit/compare.py /tmp/before /tmp/after

Profile numbers restart at every boot: profile straight after flashing (or
a restart), and fetch before profiling again (`profile_demos.py` does both).

## What it found (December 2026)

Cycles a 32-byte cache line costs on a miss, measured: AXI ~9, D2 ~21,
SDRAM ~145, QSPI data ~460, QSPI code ~270 (34 cycles an instruction
instead of 1). In cache, every memory is equally fast; DTCM and ITCM are
never cached and never slow.

Code in QSPI that runs every block pays those misses every block: the main
loop's code (also in QSPI) evicts it from the 16 KB instruction cache in
between. Moving libDaisy's and the HAL's every-block audio path into ITCM
(by section name in the linker script), a word-at-a-time `memset`, and
working out per-block pan, filter and delay maths only when their settings
change took the audio interrupt from 34.6% to 29.6% of all time with the
demos playing (18.4% to 12.8% idle), and the knobs' ADC interrupt from
4.4% to 1.8%.

With songs playing, most of the rest is the engines' own work (Grains'
grain rendering, the Ensemble, the samplers, the reverb): changes to their
code rather than where it lives.

## Finding a crash

`make CRASH_CATCH=1 BUILD_DIR=...` builds a firmware that notes a fault, or a
main loop that stops for 15 s, and restarts (src/crash_catch.cpp). Then
`crash.py <main.elf>` names the place; `crash.py <main.elf> clear` forgets it.
Never in a release.

Give every build its own new folder: never copy one (flash.sh refuses it).
