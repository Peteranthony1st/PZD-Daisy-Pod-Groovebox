#pragma once
// The looper layers' Drive and Tremolo: DaisySP's Overdrive and Tremolo,
// worked out for both sides together, a block at a time.
#include <cstddef>
#include "fast_math.h"

// DaisySP's Overdrive: a gain into its soft clip, levelled back after.
class LayerDrive
{
  public:
    void SetDrive(float drive)
    {
        drive          = 2.f * (drive < 0.f ? 0.f : (drive > 1.f ? 1.f : drive));
        const float d2 = drive * drive;
        const float a  = drive * 0.5f;
        const float b  = d2 * d2 * drive * 24.f;
        pre_           = a + (b - a) * d2;
        const float x  = Clip(0.33f + drive * (2.f - drive) * (pre_ - 0.33f));
        post_          = (27.f + 9.f * x * x) / (x * (27.f + x * x));
    }
    // In place: x * dry + driven * wet.
    inline void Process(float* __restrict l, float* __restrict r, size_t n, float dry, float wet) const
    {
        const float pre = pre_;
        wet *= post_;
        for(size_t i = 0; i < n; i++)
        {
            // x(27 + x^2) / (27 + 9x^2), which is +-1 from +-3 on. Both
            // sides share the one divide: each is times the other's
            // denominator over the product.
            const float a = Clip(l[i] * pre), b = Clip(r[i] * pre);
            const float a2 = a * a, b2 = b * b;
            const float da = 27.f + 9.f * a2, db = 27.f + 9.f * b2;
            const float q  = wet / (da * db);
            l[i]           = l[i] * dry + a * (27.f + a2) * db * q;
            r[i]           = r[i] * dry + b * (27.f + b2) * da * q;
        }
    }

  private:
    static float Clip(float x)
    {
        x = x < 3.f ? x : 3.f;
        return x > -3.f ? x : -3.f;
    }
    float pre_ = 0.f, post_ = 1.f;
};

// DaisySP's Tremolo: a sine LFO on the level, between 1-depth and 1.
class LayerTremolo
{
  public:
    void Init(float sample_rate)
    {
        sr_recip_ = 1.f / sample_rate;
        phase_    = 0.f;
        SetFreq(1.f);
        SetDepth(1.f);
    }
    void SetFreq(float freq) { phase_inc_ = freq * sr_recip_; }
    void SetDepth(float depth)
    {
        depth = depth < 0.f ? 0.f : (depth > 1.f ? 1.f : depth);
        amp_  = depth * 0.5f;
        dc_   = 1.f - amp_;
    }
    // In place. The sine is worked out at the block's start, then turned a
    // sample's worth at a time.
    inline void Process(float* __restrict l, float* __restrict r, size_t n)
    {
        // One sample's turn: its sine, and 1 - its cosine (exact enough at
        // 10 Hz, where a turn is 0.0013 radians).
        const float w = phase_inc_ * 6.2831853f, turn_s = w * (1.f - w * w * (1.f / 6.f)), turn_c = 0.5f * w * w;
        float       s = FastSinTurns(phase_) * amp_, c = FastSinTurns(phase_ + 0.25f) * amp_;
        const float dc = dc_;
        for(size_t i = 0; i < n; i++)
        {
            const float mod = dc + s;
            const float ds  = c * turn_s - s * turn_c;
            c -= s * turn_s + c * turn_c;
            s += ds;
            l[i] *= mod;
            r[i] *= mod;
        }
        phase_ += phase_inc_ * (float)n;
        if(phase_ > 1.f)
            phase_ -= 1.f;
    }

  private:
    float sr_recip_, phase_, phase_inc_, amp_, dc_;
};
