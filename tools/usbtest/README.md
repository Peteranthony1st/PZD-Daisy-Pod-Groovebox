# USB test tools (Mac)

Small command-line tools for testing the Groovebox's USB device from a Mac:
MIDI both ways, and its USB audio both ways. They talk to CoreMIDI and
CoreAudio directly, so what they report is what the Groovebox sent.

| Tool | Does |
|---|---|
| `midisend` | Lists MIDI ports; sends notes, a scale or MIDI clock; listens (and measures clock BPM per run); talks the editor protocol |
| `carec` | Records an audio input from its IOProc, counting frames against the host clock |
| `caplay` | Plays a sine to an audio output from its IOProc |

Build (Xcode's command-line tools):

    swiftc -O midisend.swift -o midisend
    swiftc -O carec.swift -o carec
    swiftc -O caplay.swift -o caplay

Examples, with the Groovebox connected (`pzd` matches "PZD Groovebox"):

    ./midisend scale pzd 1                 # a C major scale on channel 1
    ./midisend listen pzd 10               # what it sends for 10 s
    ./midisend ed pzd                      # the editor's settings table, a set, then 10 s of Pod changes
    ./midisend sx pzd 38                   # an editor message (here: restart as the USB drive)
    ./midisend sx pzd r:903C64 w500 r:803C00   # raw MIDI: middle C for half a second
    ./caplay pzd 30 440 0.25 &             # a tone into it (Bypass on to hear it)
    ./carec pzd 20 out.raw                 # 20 s of its mix, float32 stereo
