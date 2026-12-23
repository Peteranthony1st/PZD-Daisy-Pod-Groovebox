#pragma once
#include <cstddef>
#include <cstdint>

class SupersawSynth;
class DexedSynth;
class GranularEngine;
class EnsembleSynth;
class SampleSynth;
class Ui;
class MidiSequencer;

// The computer editor's side on the Pod (tools/editor/editor.html, in
// Chrome): a table of settings -- each with its page, name, kind, range,
// and how to read, set and show it -- served over USB MIDI as SysEx, so
// the editor builds its pages from the Pod rather than knowing them. Live
// both ways: a setting changed in the editor is set here, and one changed
// on the Pod is announced to the editor.
//
// The protocol: F0 7D 50 5A <command> ... F7 (7D: a non-commercial ID;
// 50 5A: "PZ"). Numbers are 7-bit bytes, low first; text is ASCII ending
// in 0.
//
//   computer -> Pod
//     01                hello
//     03 i i            describe setting i
//     05 i i            get setting i
//     07 i i v v v      set setting i to v
//     08                still here (every 2 s while the editor is open)
//   Pod -> computer
//     02 ver n n        hello back: protocol version (3), settings count
//     04 i i kind s s lo lo engine page name choices
//                       (lo: a number's lowest value + 8192)
//                       a setting: kind 0 level, 1 number, 2 choice, 3
//                       switch; s its steps (0 for a level); choices
//                       "A|B|C" for a choice or switch
//     09 kept           still here back: kept 0 if the Pod had given the
//                       editor up (75 s unheard -- it stops watching for
//                       changes then), so it reads everything again
//     06 i i v v v text a setting's value (a level's 0..1000000, else its
//                       step) and how the Pod shows it -- the answer to a
//                       get or set, and sent unasked when it changes
//
// The MIDI tracks' notes (the grid). t a track 0..7, ticks 1/96 beat
// (21 bits), a note at its exact start tick. Edits go through the same
// queue as the Pod's own grid and are applied by the sequencer.
//   computer -> Pod
//     10 t              track info
//     12 t k k          its current pattern's notes from the k'th (k 0
//                       takes a fresh copy to read from)
//     14 t              show track t (7F: none): its playhead and changes
//     18 t tick note vel len     add a note (and sound it)
//     19 t tick note             delete
//     1A t tick note vel         velocity
//     1B t tick note len         length
//     1C t tick note roll        roll: repeats in its step, 1..8
//     1D t tick note tick2 note2 move, keeping velocity, length, roll
//     1E t p            switch to pattern p (as the Pod does)
//     1F t note         sound a note on the track's engine
//     24 t              play/pause, as B1 on the track's Home box
//     20 t which v      a track setting: which 0 engine (sequencer.h's
//                       numbering), 1 length index (shorter if it would
//                       run past 16 bars), 2 quantise index, 3 swing
//                       0..100, 4 the current pattern's transpose + 24
//
// The card as a USB drive (Global:USB): the Pod restarts as one, and comes
// back as the Groovebox when the computer ejects it.
//   computer -> Pod
//     38                restart as the drive
//   Pod -> computer
//     39 why            "" restarting; else why not (no card, an export)
//
// The editor's keyboard: notes played as the Pod's own keys play them,
// through the engine's (or track's) arp, a track recording them when
// it's armed. Handled as it arrives, in the control tick with the Pod's
// MIDI, not queued for the main loop.
//   computer -> Pod
//     22 kind target note vel    kind 0: an engine (sequencer.h's
//                                numbering), 1: a MIDI track 0..7;
//                                vel 0 lets the key go
//     23 kind target what a b    its wheels and pedal, for that engine or
//                                track's engine alone: what 0 pitch bend
//                                (a b its 14 bits, low first), 1 mod
//                                wheel a, 2 sustain pedal a (CC 64's
//                                value, Global:MIDI's Reversed applies),
//                                3 the pedal let go (nothing playing
//                                there now)
//
// Grains' sound, to draw: an overview of its recording (the loudest and
// quietest point of each of 1000 slices of the left channel), and while
// asked, its voices' live pointers.
//   computer -> Pod
//     30                the overview's state
//     32 k k            50 slices from the k'th
//     34 on             send the pointers (1) or stop (0)
//   Pod -> computer
//     31 ready ver ver cols cols len len len
//                       ready 0 while it's still being worked out; ver
//                       changes with the sound; len its frames
//     33 ver ver k k (min max)...   each 0..126, 63 = silence
//     35 n p p ...      n pointers, each 0..16383 across the recording,
//                       about 15 times a second while asked
//     36                the sound changed (ask 30 again)
//
//   Pod -> computer
//     11 t engine state len step length quant pattern next+1 mm version
//        swing transpose+24
//                       track info: len its length and step its grid's
//                       step in ticks; length/quant the setting indexes;
//                       mm which patterns have notes; version (14 bits)
//                       changes whenever anything here or a note does
//     13 t version count k notes...  up to 12 notes from the k'th, each
//                       tick len note vel roll
//     15 t pos          the shown track's playhead, while it plays
//     16 t              track t changed (read its info again)
//
// Threading: Push() from the MIDI loop (the control interrupt) queues;
// Update() from the main loop does everything else -- the same place the
// Pod's knobs set things.
namespace Editor
{
// The engines whose settings it serves.
struct Engines
{
    GranularEngine* grains;
    DexedSynth *    dexed_a, *dexed_b;
    EnsembleSynth * ensemble, *organ;
    SupersawSynth*  supersaw;
    SampleSynth *   smpvo, *smpdr;
    Ui*             ui; // Global, the Mixer, FX and the Arp
};
// send: one SysEx message out. room: the bytes that can still go out
// now; the Pod's news waits for room (a Performance load changes hundreds
// of settings at once), so answers to the editor's questions always fit.
void Init(const Engines& engines, void (*send)(const uint8_t* bytes, size_t n), size_t (*room)());
// The MIDI tracks: the sequencer, the loop's length in bars, and how to
// sound a note for a moment (the grid's preview).
void InitTracks(MidiSequencer* seq, int (*loop_bars)(),
                void (*preview)(int engine, int note, int velocity));
// Where the editor's keyboard plays (see 22 and 23 above); called from Push().
void SetKeyboard(void (*key)(int kind, int target, int note, int velocity),
                 void (*control)(int kind, int target, int what, int value));
// One SysEx message's body (no F0, no F7).
#ifdef CPU_AUDIT
// The CPU audit build only (make CPU_AUDIT=1): editor message 62 -> 63,
// see cpu_audit.cpp.
void SetAudit(void (*audit)(int op, int arg, uint32_t* out, int* n));
#endif
void Push(const uint8_t* data, size_t len);
void Update(uint32_t now_ms);
} // namespace Editor
