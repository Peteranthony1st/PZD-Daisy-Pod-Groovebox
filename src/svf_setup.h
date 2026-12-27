#pragma once
#include <math.h>
#include <stddef.h>

enum class FilterMode
{
    Off,
    LowPass,
    HighPass,
    BandPass,
    kNumModes
};

// The project's one state-variable filter -- every engine's Filter page,
// the looper layers, the master filter and the import anti-alias filters.
//
// Andrew Simper's trapezoidal ("zero-delay-feedback") SVF, Cytomic 2013:
// https://cytomic.com/files/dsp/SvfLinearTrapOptimised2.pdf
// It replaces daisysp::Svf, Simper's earlier double-sampled design
// (musicdsp.org #92), whose resonance carried a cubic saturation term
// (`band -= drive * band^3`). With a loud input -- Dexed and Ensemble
// filter before their limiters, so a chord can reach +-4 -- or high
// resonance, that term over-corrected and crackled (heard on Ensemble's
// Dark Drone and on Dexed). This one is linear and stable for any input
// level, cutoff and resonance, so there's nothing to crackle, at about
// the same cost (one pass per sample instead of two).
//
// Same interface as daisysp::Svf as used here: SetFreq() in Hz,
// SetRes() 0..1 with the same knob-to-damping curve as before (so the
// knobs feel the same), Process(), Low()/High()/Band().
class TptSvf
{
  public:
    void Init(float sample_rate)
    {
        sample_rate_ = sample_rate;
        ic1eq_ = ic2eq_ = 0.f;
        low_ = band_ = high_ = 0.f;
        fc_  = 1000.f;
        k_   = 2.f;
        asked_hz_ = asked_res_ = -1.f;
        Update();
    }

    // Both setters skip the work (a tanf, and SetRes()'s powf) when the
    // value hasn't changed: they're called every block, and those library
    // calls live in QSPI flash, not ITCM -- a fetch the audio callback
    // can wait on when the UI's code has moved them out of the cache.
    // Only the check is built into each caller; the work itself stays in
    // flash, one copy.
    void SetFreq(float hz)
    {
        if(hz != asked_hz_)
            ChangeFreq(hz);
    }

    // 0 = no resonance (k = 2), 1 = maximum. Same res^0.25 curve as the
    // old filter's damping, but stopping at k = 0.05 (Q 20) instead of
    // 0, where a linear filter has no damping left at all.
    void SetRes(float r)
    {
        if(r != asked_res_)
            ChangeRes(r);
    }

    // Its memory emptied, for coming back in after being off.
    void Clear() { ic1eq_ = ic2eq_ = 0.f; }

    // Always inline: as a call it landed in QSPI flash, once per sample.
    __attribute__((always_inline)) inline void Process(float in)
    {
        float v3 = in - ic2eq_;
        float v1 = a1_ * ic1eq_ + a2_ * v3;
        float v2 = ic2eq_ + a2_ * ic1eq_ + a3_ * v3;
        ic1eq_   = 2.f * v1 - ic1eq_;
        ic2eq_   = 2.f * v2 - ic2eq_;
        low_     = v2;
        band_    = v1;
        high_    = in - k_ * v1 - v2;
    }

    inline float Low() const { return low_; }
    inline float High() const { return high_; }
    inline float Band() const { return band_; }

  private:
    static constexpr float kMinDamping = 0.05f;

    __attribute__((noinline)) void ChangeFreq(float hz)
    {
        asked_hz_ = hz;
        // Keep clear of Nyquist, where tan() blows up.
        float max_hz = sample_rate_ * 0.45f;
        fc_          = hz < 10.f ? 10.f : (hz > max_hz ? max_hz : hz);
        Update();
    }

    __attribute__((noinline)) void ChangeRes(float r)
    {
        asked_res_ = r;
        r          = r < 0.f ? 0.f : (r > 1.f ? 1.f : r);
        k_         = 2.f * (1.f - powf(r, 0.25f));
        if(k_ < kMinDamping)
            k_ = kMinDamping;
        Update();
    }

    void Update()
    {
        float g = tanf(3.14159265f * fc_ / sample_rate_);
        a1_     = 1.f / (1.f + g * (g + k_));
        a2_     = g * a1_;
        a3_     = g * a2_;
    }

    float sample_rate_ = 48000.f;
    float fc_ = 1000.f, k_ = 2.f;
    float asked_hz_ = -1.f, asked_res_ = -1.f; // the last settings (-1: none yet)
    float a1_ = 0.f, a2_ = 0.f, a3_ = 0.f;
    float ic1eq_ = 0.f, ic2eq_ = 0.f;
    float low_ = 0.f, band_ = 0.f, high_ = 0.f;
};

// A cutoff on its way to `to`, at most this ratio a block: a fast knob turn
// never reaches it, a jump (an editor slider clicked, a MIDI CC) takes up
// to ~40 ms across the whole range instead of clicking. From 0 (nothing
// sounding, so far) it starts there.
inline float GlideHz(float now, float to)
{
    constexpr float kRatio = 1.25f;
    if(now <= 0.f)
        return to;
    if(to > now * kRatio)
        return now * kRatio;
    return to * kRatio < now ? now * (1.f / kRatio) : to;
}

// A filter's type, changed with a ~10 ms fade: the filter gives every type
// at once, so both are there to blend. Members are 0 at rest, and it runs
// on whole blocks:
//
//   if(fade.Begin(mode, size, filter_l, filter_r)) // else it's off
//       ... FilterBlock(), or Low()/High()/Band() while !fade.fading
//
// A change during a fade waits for it to finish.
struct FilterFade
{
    static constexpr int kSamples = 512; // whole blocks of 64

    FilterMode from = FilterMode::Off, to = FilterMode::Off;
    int        left   = 0; // samples still to fade after this block
    bool       fading = false; // this block
    float      gain   = 0.f;   // how far to `to`, at this block's start

    bool Begin(FilterMode mode, size_t n, TptSvf& l, TptSvf& r)
    {
        if(mode == to && !fading)
            return to != FilterMode::Off;
        return Change(mode, (int)n, l, r);
    }
    // Straight there: for a channel that isn't sounding.
    void Snap(FilterMode mode, TptSvf& l, TptSvf& r)
    {
        if(mode != to || fading)
            Arrive(mode, l, r);
    }
    // One sample of the blend, g of the way.
    float Mix(const TptSvf& f, float dry, float g) const
    {
        const float a = Pick(f, from, dry), b = Pick(f, to, dry);
        return a + (b - a) * g;
    }
    // Both sides of a sample, for the callers that work a sample at a time.
    __attribute__((noinline)) void Process(TptSvf& fl, TptSvf& fr, float& l, float& r)
    {
        fl.Process(l);
        fr.Process(r);
        gain += 1.f / (float)kSamples;
        l = Mix(fl, l, gain);
        r = Mix(fr, r, gain);
    }

  private:
    static float Pick(const TptSvf& f, FilterMode m, float dry)
    {
        return m == FilterMode::LowPass    ? f.Low()
               : m == FilterMode::HighPass ? f.High()
               : m == FilterMode::BandPass ? f.Band()
                                           : dry;
    }
    __attribute__((noinline)) bool Change(FilterMode mode, int n, TptSvf& l, TptSvf& r)
    {
        if(left == 0)
        {
            from   = to; // the last fade is done
            fading = false;
            if(mode == to)
                return to != FilterMode::Off;
            if(from == FilterMode::Off)
            {
                l.Clear();
                r.Clear();
            }
            to     = mode;
            left   = kSamples;
            fading = true;
        }
        gain = 1.f - (float)left / (float)kSamples;
        left = left > n ? left - n : 0;
        return true;
    }
    __attribute__((noinline)) void Arrive(FilterMode mode, TptSvf& l, TptSvf& r)
    {
        if(to == FilterMode::Off)
        {
            l.Clear();
            r.Clear();
        }
        from = to = mode;
        left      = 0;
        fading    = false;
    }
};

// A knob's cutoff curve, lo * (hi / lo)^v01, worked out only when v01 moves
// (its powf is in flash too), and gliding there after a jump.
class CutoffCurve
{
  public:
    float Hz(float v01, float lo, float hi)
    {
        if(v01 != v01_)
            Change(v01, lo, hi);
        if(now_ != hz_)
            now_ = GlideHz(now_, hz_);
        return now_;
    }
    // Nothing sounding: start from the next setting, wherever it is.
    void Snap() { now_ = 0.f; }

  private:
    __attribute__((noinline)) void Change(float v01, float lo, float hi)
    {
        v01_ = v01;
        hz_  = lo * powf(hi / lo, v01);
    }
    float v01_ = -1.f, hz_ = 0.f, now_ = 0.f;
};
