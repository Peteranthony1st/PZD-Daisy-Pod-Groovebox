#pragma once
#include <cstdint>
#include "voice_guard.h"

// Every note on its way to an engine -- a key's, a track's, an arp's --
// comes through here. With room on the CPU it starts at once, untouched.
// When a chord would take the audio over its time (every engine's chord on
// beat 1, say), what doesn't fit waits a few milliseconds while old notes
// are let go of, released ones first, then starts as the room opens: spread
// over a few blocks instead of a crackle in one.
//
// Drums never wait, nor does a note that adds no voice (Mono, Legato, Chord
// glide, an engine already at its Voices). No note is dropped: after
// kLongestMs they start whatever the load, one a tick, and VoiceGuard sees
// to the rest. A key let go of while its note waits still sounds, briefly.
//
// Runs in the control timer; Off() may also come from the main loop. It
// stays in flash: it only does anything when the CPU is nearly full.
class NoteQueue
{
  public:
    using StartFn = void (*)(int engine, uint8_t note, uint8_t velocity, int track);
    using StopFn  = void (*)(int engine, uint8_t note);

    static constexpr float    kLimit     = 0.80f; // a note starts at once if it keeps the load under this
    static constexpr uint32_t kLongestMs = 20;    // under Chord glide's window, so a chord stays one
    static constexpr uint32_t kPatientMs = 1;     // waits this long before an old note goes for it
    static constexpr uint32_t kSoundMs   = 3;     // a note let go of while waiting: two blocks at least

    // Written out on purpose, see DexedBus's.
    NoteQueue() {}

    void Init(VoiceGuard* guard, StartFn start, StopFn stop)
    {
        guard_ = guard;
        start_ = start;
        stop_  = stop;
    }

    void On(int engine, uint8_t note, uint8_t velocity, int track, uint32_t now);
    void Off(int engine, uint8_t note);
    void AllOff(int engine); // forgets what's waiting; the engine's own notes are the caller's
    void Clear();            // the same for every engine: audio is suspended
    void Tick(uint32_t now); // once a control tick, after its notes

    int      Waiting() const { return waiting_; }
    uint32_t Waited() const { return waited_; }   // notes that didn't start at once, since power-up
    uint32_t Longest() const { return longest_; } // ms, the longest any of them waited

  private:
    static constexpr int      kEngines = VoiceGuard::kEngines;
    static constexpr int      kSlots   = 128; // every engine's 16 voices at once
    static constexpr int      kEndings = 16;
    static constexpr int      kFading  = 5;  // blocks a fast fade still costs its voice
    static constexpr uint32_t kBurstMs = 30; // notes this close together are one chord
    struct Slot
    {
        uint8_t  engine = 0, note = 0, velocity = 0;
        int8_t   track = -1;
        uint8_t  turn  = 0; // its engine's 1st, 2nd... note waiting: every engine's first goes first
        bool     off   = false; // its key was let go of
        uint16_t at    = 0;     // ms, when it was struck
    };
    struct Ending // started after its key was let go of: ends at `at`
    {
        uint8_t  engine = 0, note = 0;
        uint32_t at     = 0;
    };

    float Cost(int engine) const;
    float Load();
    void  Start(const Slot& s, uint32_t now, float cost);
    void  End(int i);
    void  MakeRoom(float need, uint32_t now);

    VoiceGuard* guard_ = nullptr;
    StartFn     start_ = nullptr;
    StopFn      stop_  = nullptr;

    Slot     slots_[kSlots]; // in the order they'll start
    int      waiting_ = 0;
    Ending   endings_[kEndings];
    int      ending_  = 0;
    uint32_t block_   = 0;          // the audio block the next two count from
    float    started_ = 0.f;        // the load of notes started since it
    float    fading_[kFading] = {}; // and of the notes let go of, by block
    uint32_t burst_at_[kEngines] = {}; // each engine's latest chord, and its notes so far
    int      burst_n_[kEngines]  = {};
    uint32_t waited_ = 0, longest_ = 0;
};
