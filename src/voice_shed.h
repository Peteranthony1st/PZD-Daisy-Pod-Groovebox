#pragma once
#include <cstdint>

// What each synth engine offers VoiceGuard (voice_guard.h): how many notes
// it's playing, and which one to let go of when the CPU is about to run
// out. Called from the audio callback only.
namespace VoiceShed
{
// A shed note's fade, as an envelope time constant: a release at this
// setting is silent after about 4.6 of them. The usual one is about 10 ms,
// the fast one (audio already running late) about 2.5 ms.
constexpr float kFadeTau     = 0.0022f;
constexpr float kFastFadeTau = 0.00055f;

constexpr int kNoNote = 128; // above every MIDI note

struct Info
{
    bool     sounding; // costs CPU, and isn't fading out already
    bool     held;     // its key is still down
    int      note;
    uint32_t at; // when it started: the engine's own count of notes
};

// The voice to let go of, or -1. Released notes first, oldest first, then
// held ones, oldest first. Never the engine's newest note, and never the
// held note keep_note (the lowest in the mix).
template <typename F>
int Pick(int n, int keep_note, F info)
{
    int      newest = -1;
    uint32_t newest_at = 0;
    for(int i = 0; i < n; i++)
    {
        const Info v = info(i);
        if(v.sounding && (newest < 0 || v.at > newest_at))
        {
            newest    = i;
            newest_at = v.at;
        }
    }
    int  best = -1;
    Info b    = {};
    for(int i = 0; i < n; i++)
    {
        const Info v = info(i);
        if(!v.sounding || i == newest || (v.held && v.note == keep_note))
            continue;
        if(best < 0 || (v.held != b.held ? b.held : v.at < b.at))
        {
            best = i;
            b    = v;
        }
    }
    return best;
}

template <typename F>
int Count(int n, F info)
{
    int count = 0;
    for(int i = 0; i < n; i++)
        count += info(i).sounding;
    return count;
}

// The lowest key held, or kNoNote.
template <typename F>
int LowestHeld(int n, F info)
{
    int low = kNoNote;
    for(int i = 0; i < n; i++)
    {
        const Info v = info(i);
        if(v.sounding && v.held && v.note < low)
            low = v.note;
    }
    return low;
}
} // namespace VoiceShed
