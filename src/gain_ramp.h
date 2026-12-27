#pragma once

// Gains that glide to a new setting over about 10 ms instead of jumping
// there at the next audio block, so moving a level, pan or gain is
// silent. Every channel's output stage uses them.
//
//   GainRamp g = gain_ramp_;        // a local copy, so the loop keeps it in registers
//   g.Begin(target);                // once per block
//   for(...) out = in * g.Next();   // every sample
//   gain_ramp_ = g;
//
// Each block covers part of what's left (a one-pole, in straight lines),
// and at rest Next() returns exactly the target. The time is 480 samples,
// 10 ms at the 48 kHz everything runs at; a block must be no longer.
struct GainRamp
{
    float now = 0.f, step = 0.f;

    void         Begin(float target); // in ITCM once, not inlined at every use
    inline float Next() { return now += step; }
    // Straight there: for a channel that isn't sounding, so a sound
    // loaded in silence starts at its own level.
    inline void Snap(float target)
    {
        now  = target;
        step = 0.f;
    }
};

// What an engine's output stage needs: the gain into the limiter, then
// Level x Pan for each side.
struct OutputRamps
{
    GainRamp drive, l, r;

    void Begin(float drive_to, float l_to, float r_to);
    void Snap(float drive_to, float l_to, float r_to);
};
