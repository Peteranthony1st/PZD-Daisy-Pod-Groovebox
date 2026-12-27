#pragma once
#include <cstddef>
#include <cstdint>

// A note's volume envelope for the engines that work it out every sample
// (Grains and the samplers): daisysp::Adsr's curves and rules (Paul
// Batchelor's, by way of Soundpipe; remade by Steffan Diedrichsen, MIT,
// copyright (c) 2020 Electrosmith, Corp), rendered a stretch at a time.
class Envelope
{
  public:
    enum Segment : uint8_t
    {
        kIdle    = 0,
        kAttack  = 1,
        kDecay   = 2,
        kRelease = 4
    };

    // Written out on purpose, see DexedBus's.
    Envelope() {}

    void Init(float sample_rate);
    void Retrigger() { mode_ = kAttack; } // from wherever the level is
    // Into the release now, whatever the gate was last seen as: a note on
    // and off between two blocks never shows the gate up.
    void ForceRelease()
    {
        mode_ = kRelease;
        gate_ = false;
    }
    // Seconds.
    void SetAttackTime(float s);
    void SetDecayTime(float s);
    void SetReleaseTime(float s);
    void SetSustainLevel(float v)
    {
        // At 0 the decay heads just under it, so the envelope ends.
        sustain_ = v <= 0.f ? -0.01f : (v > 1.f ? 1.f : v);
    }
    bool IsRunning() const { return mode_ != kIdle; }

    // The next n samples into out. Returns how many of them it was still
    // running after: n, or fewer if it ended (0 from there on).
    size_t Render(float* out, size_t n, bool gate);
    float  Process(bool gate)
    {
        float v;
        Render(&v, 1, gate);
        return v;
    }

  private:
    float Coef(float seconds) const;

    float   level_ = 0.f, sustain_ = 0.7f;
    float   attack_s_ = -1.f, decay_s_ = -1.f, release_s_ = -1.f;
    float   attack_c_ = 0.f, decay_c_ = 0.f, release_c_ = 0.f;
    int     sample_rate_ = 48000;
    uint8_t mode_        = kIdle;
    bool    gate_        = false;
};
