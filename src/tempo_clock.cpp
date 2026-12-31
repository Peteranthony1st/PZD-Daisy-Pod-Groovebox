#include "tempo_clock.h"
#include "itcm.h"
#include <cmath>

namespace
{
constexpr float kPi = 3.14159265358979323846f;

inline float Clamp(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}
} // namespace

void TempoClock::Init(float sample_rate)
{
    sample_rate_          = sample_rate;
    bpm_                  = 100.f;
    bars_                 = 4;
    keep_bars_            = false;
    most_bars_            = 4;
    phase_bpm_            = bpm_;
    phase_spb_            = SamplesPerBeat();
    locked_               = false;
    metronome_enabled_    = true;
    metronome_vol_        = 0.30f;
    phase_samples_        = 0.0;
    beat_in_bar_          = 0;
    bar_in_loop_          = 0;
    count_state_          = CountState::Idle;
    count_in_beats_remaining_      = 0;
    record_pending_after_count_in_ = false;
    click_env_            = 0.f;
    click_phase_          = 0.f;
    click_freq_           = 1200.f;
    click_audible_        = false;
    // ~12 ms decay to a short, punchy click regardless of sample rate.
    click_decay_coeff_ = expf(-1.f / (0.012f * sample_rate_));
}

float TempoClock::SamplesPerBeat() const
{
    return (60.f / bpm_) * sample_rate_;
}

// Without this the loop position would jump as BPM is turned, back or
// forward by part of a beat, cutting MIDI notes off and playing some twice.
__attribute__((noinline)) void TempoClock::Retime()
{
    const float bpm = bpm_; // (the main loop can change it at any time)
    phase_samples_ *= (double)phase_bpm_ / (double)bpm;
    phase_bpm_ = bpm;
    phase_spb_ = (60.f / bpm) * sample_rate_;
}

uint32_t TempoClock::GetLoopTick(uint32_t ppq) const
{
    const float spb   = phase_spb_;
    uint32_t    beats = (uint32_t)(GetBarInLoop() * kBeatsPerBar + GetBeatInBar());
    uint32_t    frac  = spb > 0.f ? (uint32_t)((float)phase_samples_ / spb * (float)ppq) : 0;
    return beats * ppq + (frac < ppq ? frac : ppq - 1);
}

double TempoClock::GetLoopBeats() const
{
    const float spb   = phase_spb_;
    const int   beats = GetBarInLoop() * kBeatsPerBar + GetBeatInBar();
    return (double)beats + (spb > 0.f ? phase_samples_ / (double)spb : 0.0);
}

void TempoClock::SetBpm(float bpm)
{
    if(locked_)
        return;
    bpm_ = Clamp(bpm, 50.f, 240.f);
    // A slower tempo fits fewer bars in kMaxLoopSeconds: Bars comes down
    // with it (as SetBars() would, and a Performance's load does), so the
    // loop never outgrows the layers' buffers. (Not while MIDI tracks hold
    // notes: see SetKeepBars().)
    SetBars(bars_);
}

int TempoClock::MaxBarsForBpm(float bpm)
{
    // bars * kBeatsPerBar * (60/bpm) <= kMaxLoopSeconds
    // <=> bars <= kMaxLoopSeconds * bpm / (60 * kBeatsPerBar)
    // 60 * kBeatsPerBar == 240, and kMaxLoopSeconds/240 == 1/6.25, so this
    // is exactly "one more bar every 6.25 BPM" -- see the header's own
    // comment for why that's the real boundary, not a rounded one.
    int max_bars = (int)(kMaxLoopSeconds * bpm / (60.f * (float)kBeatsPerBar));
    return max_bars > 16 ? 16 : (max_bars < 1 ? 1 : max_bars);
}

int TempoClock::GetMaxBars() const
{
    const int fits = MaxBarsForBpm(bpm_);
    return keep_bars_ && most_bars_ > fits ? most_bars_ : fits;
}

void TempoClock::SetKeepBars(bool keep)
{
    if(!keep || !keep_bars_ || bars_ > most_bars_)
        most_bars_ = bars_;
    keep_bars_ = keep;
    if(!keep && !FitsAudio())
        SetBars(bars_);
}

void TempoClock::Restore(float bpm, int bars)
{
    if(locked_)
        return;
    bpm_       = Clamp(bpm, 50.f, 240.f);
    bars_      = bars < 1 ? 1 : (bars > 16 ? 16 : bars);
    most_bars_ = bars_;
    if(bar_in_loop_ >= bars_)
        bar_in_loop_ = 0;
}

void TempoClock::SetBars(int bars)
{
    if(locked_)
        return;
    int ceiling = GetMaxBars();
    bars_       = bars < 1 ? 1 : (bars > ceiling ? ceiling : bars);
    if(bar_in_loop_ >= bars_)
        bar_in_loop_ = 0; // avoid a stale "Bar 5 of 3"-style display if Bars shrinks
}

size_t TempoClock::GetLoopLengthSamples() const
{
    float samples = SamplesPerBeat() * (float)kBeatsPerBar * (float)bars_;
    return (size_t)(samples + 0.5f);
}

void TempoClock::SetMetronomeVolume01(float v)
{
    metronome_vol_ = Clamp(v, 0.f, 1.f);
}

void TempoClock::RequestRecordStart()
{
    count_state_ = CountState::WaitingForBar;
}

void TempoClock::ResetPhase()
{
    phase_samples_ = 0.0;
    // NOT 0 -- see beat_in_bar_/bar_in_loop_'s comment in the header for
    // why raw values run one step ahead of what's audible. During a live
    // recording, a new layer's sample 0 always lands on the SAME
    // Process() call that a downbeat tick fires on, and beat_in_bar_/
    // bar_in_loop_ have already been incremented to 1 (mod their range)
    // by the time that call returns -- that's what GetBeatInBar()'s "-1"
    // correction is undoing to report the downbeat as beat 0. A caller
    // of ResetPhase() is asserting "every layer's play_pos_ is 0 right
    // now, as if a downbeat just fired", so the raw counters need that
    // *post*-downbeat value, not Init()'s pre-anything-has-happened 0 --
    // leaving them at 0 here meant the next tick.downbeat (and its
    // click) didn't fire until a full beat after the loop's actual
    // downbeat had already played silently, i.e. the metronome landing
    // exactly one beat late relative to the audio.
    beat_in_bar_                    = 1 % kBeatsPerBar;
    bar_in_loop_                    = 1 % bars_;
    count_state_                    = CountState::Idle;
    count_in_beats_remaining_       = 0;
    record_pending_after_count_in_  = false;
    click_env_                      = 0.f;
    click_phase_                    = 0.f;
    click_audible_                  = false;
}

void TempoClock::SetPhaseToPosition(float pos_samples)
{
    Retime(); // pos_samples is at the BPM now
    float spb = phase_spb_;
    if(spb <= 0.f)
        return;

    int total_beats = kBeatsPerBar * bars_;
    int beat_idx     = (int)(pos_samples / spb);
    if(beat_idx < 0)
        beat_idx = 0;
    if(beat_idx >= total_beats)
        beat_idx = total_beats - 1;

    phase_samples_ = (double)(pos_samples - (float)beat_idx * spb);
    if(phase_samples_ < 0.0)
        phase_samples_ = 0.0;

    int beat_in_bar_audible = beat_idx % kBeatsPerBar;
    int bar_in_loop_audible = beat_idx / kBeatsPerBar;
    // Raw counters run one step ahead of what's audible -- see
    // ResetPhase()'s comment for why.
    beat_in_bar_ = (beat_in_bar_audible + 1) % kBeatsPerBar;
    bar_in_loop_ = (bar_in_loop_audible + 1) % bars_;

    count_state_                    = CountState::Idle;
    count_in_beats_remaining_       = 0;
    record_pending_after_count_in_  = false;
    click_env_                      = 0.f;
    click_phase_                    = 0.f;
    click_audible_                  = false;
}

DSY_ITCM_TEXT
TempoClock::TempoTick TempoClock::Process(float speed)
{
    TempoTick tick{false, false, false, false, false, false};

    if(bpm_ != phase_bpm_)
        Retime();
    phase_samples_ += (double)speed;
    const float spb = phase_spb_;
    if(phase_samples_ >= spb)
    {
        phase_samples_ -= spb;
        tick.beat     = true;
        tick.downbeat = (beat_in_bar_ == 0);
        // Same relationship to tick.downbeat that beat_in_bar_ has to
        // tick.beat (increment right as the new bar's first beat fires,
        // not one beat early on the previous bar's last beat) -- see
        // GetBarInLoop()'s comment for why that timing matters.
        if(tick.downbeat)
            bar_in_loop_ = (bar_in_loop_ + 1) % bars_;
        beat_in_bar_  = (beat_in_bar_ + 1) % kBeatsPerBar;
        tick.bar      = (beat_in_bar_ == 0);
        // The raw bar counter is already one ahead (see ResetPhase()).
        tick.loop_start = tick.downbeat && bar_in_loop_ == 1 % bars_;

        // Count-in only ever begins right on a downbeat, so the count
        // clicks land on a clean bar boundary instead of mid-bar. These
        // are deliberately sequential ifs, not an exclusive switch: the
        // beat that transitions WaitingForBar -> CountingIn must also be
        // handled as the first count-in beat in this same tick, or the
        // count-in comes out one beat short.
        if(count_state_ == CountState::WaitingForBar && tick.downbeat)
        {
            count_state_              = CountState::CountingIn;
            count_in_beats_remaining_ = kCountInBeats;
        }

        if(count_state_ == CountState::CountingIn)
        {
            tick.count_in_beat = true;
            count_in_beats_remaining_--;
            if(count_in_beats_remaining_ <= 0)
            {
                // The next beat tick (a downbeat, since the count-in is
                // exactly one bar long) is where recording begins.
                count_state_                   = CountState::Idle;
                record_pending_after_count_in_ = true;
            }
        }
        else if(count_state_ == CountState::Idle && record_pending_after_count_in_
                && tick.downbeat)
        {
            tick.record_start               = true;
            record_pending_after_count_in_  = false;
        }
    }

    return tick;
}

bool TempoClock::StepBack(float speed)
{
    if(bpm_ != phase_bpm_)
        Retime();
    phase_samples_ -= (double)speed;
    if(phase_samples_ >= 0.0)
        return false;
    phase_samples_ += (double)phase_spb_;
    // Back over the start of the beat sounding, which the raw counters are
    // one ahead of (see ResetPhase()): Process()'s own steps undone.
    bool loop = false;
    if(beat_in_bar_ == 1 % kBeatsPerBar)
    {
        loop         = bar_in_loop_ == 1 % bars_;
        bar_in_loop_ = (bar_in_loop_ + bars_ - 1) % bars_;
    }
    beat_in_bar_ = (beat_in_bar_ + kBeatsPerBar - 1) % kBeatsPerBar;
    return loop;
}

void TempoClock::Nudge(double samples)
{
    const double p = phase_samples_ + samples;
    if(p >= 0.0 && p < (double)phase_spb_)
        phase_samples_ = p;
}

DSY_ITCM_TEXT
float TempoClock::RenderClick(const TempoTick& tick)
{
    if(tick.beat || tick.count_in_beat)
    {
        click_phase_ = 0.f;
        // Count-in clicks and the downbeat get a higher, more insistent
        // pitch than regular beats so they're easy to tell apart by ear.
        click_freq_ = tick.count_in_beat ? 1800.f
                      : tick.downbeat     ? 1600.f
                                          : 1000.f;
        // Count-in clicks always sound (so a quantized record-start is
        // actually audible) even with the regular per-beat metronome
        // toggled off; regular beat clicks still respect that toggle.
        click_audible_ = tick.count_in_beat || metronome_enabled_;
        click_env_     = click_audible_ ? 1.f : 0.f; // silent: no sinf to pay for
    }

    float out = 0.f;
    if(click_env_ > 0.0005f)
    {
        out = sinf(click_phase_) * click_env_;
        click_phase_ += 2.f * kPi * click_freq_ / sample_rate_;
        if(click_phase_ > 2.f * kPi)
            click_phase_ -= 2.f * kPi;
        click_env_ *= click_decay_coeff_;
    }
    else
    {
        click_env_ = 0.f;
    }

    return click_audible_ ? out * metronome_vol_ : 0.f;
}
