#pragma once
#include <math.h>
#include <stddef.h>
#include <string.h>
#include "daisysp.h"

// The shared delay bus, in one place so the screen (Ui), the live audio
// (main.cpp) and WAV export (PerformanceStore::ExportWav()) can't
// disagree -- export used to carry its own copy of this code.
namespace SharedDelay
{
constexpr size_t kMaxSamples  = 144000; // 3s @ 48kHz -- room for a synced 1/2 note down to 40 BPM
constexpr float  kMinMs       = 20.f;
constexpr float  kMaxMs       = (float)kMaxSamples / 48000.f * 1000.f;
constexpr float  kMaxFeedback = 0.9f; // below 1.0 so the cross-feedback can't self-oscillate

// Below this the bus is skipped entirely ("Off") -- matches the screen's
// own 0% rounding, see main.cpp's delay_bypassed.
inline bool IsOff(float time01) { return time01 < 0.005f; }

// Tempo-synced note values, shortest first (quarter note = 1 beat).
constexpr int kNumSyncDivisions = 8;
inline float SyncBeats(int idx)
{
    static const float kBeats[kNumSyncDivisions]
        = {0.25f, 1.f / 3.f, 0.5f, 2.f / 3.f, 0.75f, 1.f, 1.5f, 2.f};
    return kBeats[idx < 0 ? 0 : idx >= kNumSyncDivisions ? kNumSyncDivisions - 1 : idx];
}
inline const char* SyncName(int idx)
{
    static const char* const kNames[kNumSyncDivisions]
        = {"1/16", "1/8T", "1/8", "1/4T", "1/8D", "1/4", "1/4D", "1/2"};
    return kNames[idx < 0 ? 0 : idx >= kNumSyncDivisions ? kNumSyncDivisions - 1 : idx];
}
// With Sync on, the Time knob steps through the note values (its very
// bottom is still "Off", same as free time).
inline int SyncIndex(float time01)
{
    int idx = (int)(time01 * kNumSyncDivisions);
    return idx >= kNumSyncDivisions ? kNumSyncDivisions - 1 : idx;
}

// Delay time in ms. Free: exponential from 20ms to 3s, so the short
// slapback end gets more of the knob's travel (same curve shape the ADSR
// times use). Synced: the chosen note value at this BPM, halved until it
// fits the buffer (only a 1/2 note below 40 BPM needs that).
inline float TimeMs(float time01, bool sync, float bpm)
{
    time01 = time01 < 0.f ? 0.f : time01 > 1.f ? 1.f : time01;
    if(!sync)
        return kMinMs * powf(kMaxMs / kMinMs, time01);
    float ms = SyncBeats(SyncIndex(time01)) * 60000.f / (bpm > 1.f ? bpm : 1.f);
    while(ms > kMaxMs)
        ms *= 0.5f;
    return ms;
}

struct Settings
{
    float time01      = 0.f;
    float feedback01  = 0.35f;
    bool  sync        = false;
    float pingpong01  = 0.f; // 0 = echoes follow the source's own pan, 1 = full L/R bounce
    float tone01      = 0.f; // 0 = bright repeats, 1 = each repeat noticeably darker
};

// Two delay lines with crossed feedback (L's echo feeds R and vice
// versa). Ping-Pong only changes what goes IN: at 0 each side gets its
// own input, which is exactly how this bus has always behaved (a centred
// sound echoes on both sides together, a panned one bounces); at 1 the
// input is summed to mono into the left line only, so every echo
// alternates L, R, L, R whatever the pan. Tone is a one-pole low-pass on
// the feedback only -- the first echo stays bright, each repeat after it
// is filtered once more.
class Bus
{
  public:
    // Lives in SDRAM, which isn't zeroed at boot -- clear everything.
    void Init()
    {
        memset((void*)this, 0, sizeof(*this));
        l_.Init();
        r_.Init();
    }

    // Every block. A new Time (or Sync step, or tempo) isn't jumped to: the
    // read point travels there, as a tape echo's motor changing speed, so
    // the echoes bend in pitch on the way -- up an octave at most as the
    // time shortens, down two as it lengthens. The time and tone (a powf,
    // and an expf) are worked out only when what they come from changes.
    void Configure(const Settings& s, float bpm, float sample_rate)
    {
        if(!have_time_ || s.time01 != cfg_time01_ || s.sync != cfg_sync_ || bpm != cfg_bpm_
           || sample_rate != cfg_sr_)
            SetTime(s, bpm, sample_rate);
        if(step_ != 0.f || (float)now_ != delay_samples_)
            Travel(sample_rate);
        // In and out of Off over ~10 ms (see gain_ramp.h).
        const float wet = IsOff(s.time01) ? 0.f : 1.f;
        wet_step_       = (wet - wet_now_) * (1.f / 480.f);
        if(fabsf(wet - wet_now_) < 1e-3f)
        {
            wet_now_  = wet;
            wet_step_ = 0.f;
        }
        float fb = s.feedback01 < 0.f ? 0.f : s.feedback01 > 1.f ? 1.f : s.feedback01;
        feedback_ = fb * kMaxFeedback;
        pingpong_ = s.pingpong01 < 0.f ? 0.f : s.pingpong01 > 1.f ? 1.f : s.pingpong01;
        if(!have_tone_ || s.tone01 != cfg_tone01_ || sample_rate != cfg_tone_sr_)
            SetTone(s, sample_rate);
    }

    // False while Off, once its fade is over: nothing to Process().
    bool Running() const { return wet_now_ != 0.f || wet_step_ != 0.f; }

    // Read both lines before either Write(), so the crossed feedback uses
    // this sample's real output, not a half-updated one.
    inline void Process(float in_l, float in_r, float* out_l, float* out_r)
    {
        if(step_ != 0.f)
        {
            now_ += step_;
            l_.SetDelay((float)now_);
            r_.SetDelay((float)now_);
        }
        float wet_l = l_.Read();
        float wet_r = r_.Read();
        lp_l_ += tone_coef_ * (wet_l - lp_l_);
        lp_r_ += tone_coef_ * (wet_r - lp_r_);
        float mono = (in_l + in_r) * 0.7071f; // ~equal loudness when it all goes one side
        float w_l  = in_l + pingpong_ * (mono - in_l);
        float w_r  = in_r * (1.f - pingpong_);
        // Off fades what's written as well as what's heard, so there's no
        // edge in the lines where writing stopped and started again.
        wet_now_ += wet_step_;
        l_.Write((w_l + lp_r_ * feedback_) * wet_now_);
        r_.Write((w_r + lp_l_ * feedback_) * wet_now_);
        *out_l = wet_l * wet_now_;
        *out_r = wet_r * wet_now_;
    }

  private:
    // These run only while something changes, so they're kept out of
    // line, and out of ITCM.
    __attribute__((noinline)) void SetTime(const Settings& s, float bpm, float sample_rate)
    {
        cfg_time01_ = s.time01;
        cfg_sync_   = s.sync;
        cfg_bpm_    = bpm;
        cfg_sr_     = sample_rate;
        if(have_time_ && IsOff(s.time01))
            return; // fading out: stay where it is
        float samples = TimeMs(s.time01, s.sync, bpm) * 0.001f * sample_rate;
        samples       = samples < 1.f ? 1.f
                        : samples > (float)kMaxSamples - 1.f ? (float)kMaxSamples - 1.f
                                                              : samples;
        delay_samples_ = samples;
        // Nothing to bend: the first time, or coming from Off.
        if(!have_time_ || !Running())
            Arrive();
        have_time_ = true;
    }

    // How far the read point moves each sample of the block to come:
    // towards the target over ~120 ms, within the speed limits (see
    // Configure()), and easing in rather than starting at full speed.
    __attribute__((noinline)) void Travel(float sample_rate)
    {
        const float left = delay_samples_ - (float)now_;
        if(fabsf(left) < 0.02f && fabsf(step_) < 1e-3f)
        {
            Arrive();
            return;
        }
        float want = left / (0.12f * sample_rate);
        want       = want < -1.f ? -1.f : want > 0.75f ? 0.75f : want;
        step_ += (want - step_) * 0.2f;
    }

    __attribute__((noinline)) void SetTone(const Settings& s, float sample_rate)
    {
        cfg_tone01_  = s.tone01;
        cfg_tone_sr_ = sample_rate;
        have_tone_   = true;
        if(s.tone01 < 0.005f)
            tone_coef_ = 1.f; // filter fully open -- repeats untouched
        else
        {
            // 18kHz down to 800Hz across the knob, exponential.
            float fc   = 18000.f * powf(800.f / 18000.f, s.tone01 > 1.f ? 1.f : s.tone01);
            tone_coef_ = 1.f - expf(-6.2831853f * fc / sample_rate);
        }
    }

    void Arrive()
    {
        now_  = delay_samples_;
        step_ = 0.f;
        l_.SetDelay(delay_samples_);
        r_.SetDelay(delay_samples_);
    }

    // No default member initializers, on purpose: they'd give Bus a
    // constructor that writes to SDRAM before main() has even switched
    // SDRAM on (global constructors run first) -- a hard fault at boot.
    // Init() clears and sets everything instead.
    daisysp::DelayLine<float, kMaxSamples> l_, r_;
    float feedback_;
    float pingpong_;
    float tone_coef_;
    float lp_l_, lp_r_;
    // What Configure() last worked the time and tone out from (Init()
    // clears the flags, so the first Configure() always does).
    bool  have_time_, have_tone_;
    bool  cfg_sync_;
    float cfg_time01_, cfg_bpm_, cfg_sr_, delay_samples_;
    float cfg_tone01_, cfg_tone_sr_;
    // Where the read point is on its way to delay_samples_ -- a double, as
    // a float can't add the small last steps to a long delay.
    double now_;
    float  step_;
    float  wet_now_, wet_step_; // 1, or 0 while Off
};
} // namespace SharedDelay
