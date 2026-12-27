#pragma once
#include <cstddef>
#include <cstdint>

// The Ensemble's divide-down oscillator: one master phase split into seven
// saws and squares (8', 4', 2', 1'), as on a string machine. The maths is
// daisysp::OscillatorBank's (Ben Sergentanis), itself from Emilie Gillet's
// plaits/dsp/oscillator/string_synth_oscillator.h -- both MIT, copyright
// (c) 2020 Electrosmith, Corp and Emilie Gillet.
//
// Rendered a stretch at a time instead of a sample per call. Between two
// of the master's eight segments the mix of saws is one straight line,
// phase x slope + a level per segment, so most samples are an add, a
// compare and a multiply-add; the PolyBLEP steps come at the segments.
class StringBank
{
  public:
    static constexpr int kNumRegs = 7;

    void Init(float sample_rate)
    {
        sample_rate_ = sample_rate;
        phase_ = next_ = 0.f;
        segment_       = 0;
        ratio_         = 0.f;
        gain_          = 1.f;
        for(int i = 0; i < kNumRegs; i++)
            regs_[i] = 0.f;
        regs_[0] = 1.f;
        dirty_   = true;
        SetFreq(440.f);
    }

    // Hz, of the 8'.
    void SetFreq(float hz)
    {
        float r = hz / sample_rate_;
        r       = r > 0.5f ? 0.5f : r;
        if(r != ratio_)
        {
            ratio_ = r;
            dirty_ = true;
        }
    }

    // Saw 8', square 8', saw 4', square 4', saw 2', square 2', saw 1'.
    void SetAmplitudes(const float* a)
    {
        for(int i = 0; i < kNumRegs; i++)
            if(regs_[i] != a[i])
            {
                regs_[i] = a[i];
                dirty_   = true;
            }
    }

    void SetGain(float g)
    {
        g = g > 1.f ? 1.f : (g < 0.f ? 0.f : g);
        if(g != gain_)
        {
            gain_  = g;
            dirty_ = true;
        }
    }

    inline void Render(float* out, size_t n)
    {
        if(dirty_)
            Recalc();
        const float freq = freq_, slope = slope_;
        float       phase = phase_, next = next_;
        int         seg   = segment_;
        float       level = level_[seg];
        for(size_t i = 0; i < n; i++)
        {
            float now = next;
            phase += freq;
            int s = (int)phase;
            if(s != seg)
            {
                float step = step_[s];
                if(s == 8)
                {
                    phase -= 8.f;
                    s = 0;
                }
                seg           = s;
                level         = level_[s];
                const float t = (phase - (float)s) * inv_freq_;
                const float u = 1.f - t;
                now += 0.5f * t * t * step;
                next = phase * slope + level - 0.5f * u * u * step;
            }
            else
                next = phase * slope + level;
            out[i] = 2.f * now;
        }
        phase_   = phase;
        next_    = next;
        segment_ = seg;
    }

  private:
    // After a pitch, registration or gain change: the increment, the
    // line's slope and levels, and the jump on entering each segment.
    void Recalc();

    float sample_rate_ = 48000.f;
    float ratio_ = 0.f, gain_ = 1.f;
    float regs_[kNumRegs] = {};
    bool  dirty_          = true;
    float phase_ = 0.f, next_ = 0.f;
    int   segment_ = 0;
    float freq_ = 0.f, inv_freq_ = 0.f, slope_ = 0.f;
    float level_[8] = {}, step_[9] = {};
};
