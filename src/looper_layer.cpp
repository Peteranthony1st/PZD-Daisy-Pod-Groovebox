#include "looper_layer.h"

volatile bool LooperLayer::undo_backup_blocked_ = false;
#include "pan_law.h"
#include "svf_setup.h"
#include "output_stage.h"
#include "itcm.h"
#include <math.h>
#include <cstring>

using namespace daisysp;

namespace
{
inline float Clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}
constexpr float kPi = 3.14159265358979323846f;
// kFilterMinHz/kFilterMaxHz now live in looper_layer.h (public), shared
// with main.cpp's master-bus filter.

// See LooperLayer::IsClipping()'s own comment -- same threshold/hold
// convention main.cpp's own Grains/Dexed/Bypass/Master meters use (see
// audio_engine.h), kept in sync by eye rather than shared, since they're
// each reading a different signal (this one's raw buffer content,
// pre-fader; main.cpp's are each engine's own post-mixer-gain output).
constexpr float kClipThreshold   = 1.f;
constexpr float kClipHoldSeconds = 0.5f;
// Peak-meter release time -- see main.cpp's own kMeterReleaseSeconds
// comment for why this replaced the original symmetric one-pole follower
// (0.3/0.7 per sample, same shape main.cpp's own meters briefly used):
// it decayed to ~1% within ~0.27ms @ 48kHz, invisible on a ~30Hz OLED
// redraw for anything bursty. Instant attack + this slow release is a
// real peak meter instead.
constexpr float kMeterReleaseSeconds = 0.3f;
} // namespace

void LooperLayer::Init(float*           buf_l,
                       float*           buf_r,
                       size_t           buffer_size,
                       float            sample_rate,
                       float*           undo_backup_l,
                       float*           undo_backup_r)
{
    buffer_l_    = buf_l;
    buffer_r_    = buf_r;
    buffer_size_ = buffer_size;
    sample_rate_ = sample_rate;
    undo_backup_l_ = undo_backup_l;
    undo_backup_r_ = undo_backup_r;

    filter_l_.Init(sample_rate_);
    filter_r_.Init(sample_rate_);

    drive_seen01_ = -1.f; // sets Drive in the first block
    fx_tremolo_.Init(sample_rate_);

    Reset();
}

void LooperLayer::Reset()
{
    state_             = LayerState::Empty;
    write_idx_         = 0;
    record_len_        = 0;
    target_len_        = 0;
    play_pos_          = 0.f;
    meter_             = 0.f;
    clip_hold_         = 0.f;
    record_write_phase_  = 0.f;
    prev_input_sample_l_ = 0.f;
    prev_input_sample_r_ = 0.f;
    for(int i = 0; i < kWaveformCols; i++)
        waveform_peaks_[i] = 0.f;
}

void LooperLayer::Clear()
{
    state_      = LayerState::Empty;
    write_idx_  = 0;
    record_len_ = 0;
    play_pos_   = 0.f;
    meter_      = 0.f;
    clip_hold_  = 0.f;
    record_write_phase_  = 0.f;
    prev_input_sample_l_ = 0.f;
    prev_input_sample_r_ = 0.f;
    for(int i = 0; i < kWaveformCols; i++)
        waveform_peaks_[i] = 0.f;
}

// --- Transport ----------------------------------------------------------

void LooperLayer::OnRecordButtonPressed(TempoClock& tempo)
{
    (void)tempo;
    switch(state_)
    {
        case LayerState::Empty: break; // long-press to arm, short press does nothing
        case LayerState::ArmedCountIn:
            state_ = LayerState::Empty; // cancel the count-in
            break;
        case LayerState::Recording:
            // Manual early stop: use whatever was captured so far.
            record_len_ = write_idx_ > 0 ? write_idx_ : 1;
            state_      = LayerState::Playing;
            play_pos_   = 0.f;
            break;
        case LayerState::Playing: state_ = LayerState::Paused; break;
        case LayerState::Paused: state_ = LayerState::Playing; break;
        // Manual early stop -- same idiom as Recording's own above, now
        // that overdub runs one full pass automatically instead of
        // lasting exactly as long as the button stays held (see
        // OnRecordButtonLongPress()'s comment).
        case LayerState::Overdubbing: state_ = LayerState::Playing; break;
        case LayerState::ArmedOverdubCountIn:
            state_ = LayerState::Playing; // cancel the count-in
            break;
    }
}

void LooperLayer::OnRecordButtonLongPress(TempoClock& tempo)
{
    switch(state_)
    {
        case LayerState::Empty:
            state_      = LayerState::ArmedCountIn;
            write_idx_  = 0;
            tempo.RequestRecordStart();
            break;
        case LayerState::Playing:
        case LayerState::Paused:
            // Arms a count-in exactly like Empty's own case above,
            // instead of jumping straight into Overdubbing -- a real
            // user report ("the original recording and the overdub were
            // about 1 beat late... can't we set it to also have a 4 beat
            // count in like layer record?") wanted overdub to start
            // precisely on a downbeat too, not whenever the button
            // physically got pressed. Process()'s own
            // ArmedOverdubCountIn handling below is what actually flips
            // this to Overdubbing once the count-in finishes, and seeds
            // overdub_remaining_ so it runs one full pass automatically
            // -- see that state's own comment for why holding the button
            // the whole time is no longer needed either.
            state_ = LayerState::ArmedOverdubCountIn;
            tempo.RequestRecordStart();
            break;
        default: break;
    }
}

void LooperLayer::OnRecordButtonReleased()
{
    // Intentionally empty now -- overdub used to last exactly as long as
    // the button stayed held (ending right here, on release), but now
    // runs one full pass automatically once armed (see
    // OnRecordButtonLongPress()'s comment), so releasing the button no
    // longer needs to do anything. Kept (rather than removed, along with
    // Ui::OnButton1Release()'s own call to it) as a real hook for any
    // future long-press-then-release gesture on this same button.
}

// --- Continuous controls --------------------------------------------------

// Out of line, and so out of ITCM: once per scene change.
__attribute__((noinline)) void LooperLayer::ApplySceneNow(bool play, float volume01)
{
    scene_play_ = 0;
    if(play && state_ == LayerState::Paused)
        state_ = LayerState::Playing;
    else if(!play && state_ == LayerState::Playing)
        state_ = LayerState::Paused;
    if(volume01 >= 0.f)
    {
        SetVolume01(volume01);
        ramp_snap_ = true;
    }
}

void LooperLayer::SetVolume01(float v)
{
    volume01_ = Clampf(v, 0.f, 1.f);
    volume_   = powf(volume01_, 2.5f) * 1.4f;
    if(volume_ < 0.f)
        volume_ = 0.f;
}

void LooperLayer::SetPan01(float v)
{
    // Locked during recording/count-in, same rationale as the original
    // firmware: what's captured shouldn't move while it's being captured.
    if(state_ == LayerState::Recording || state_ == LayerState::ArmedCountIn)
        return;
    pan_ = Clampf(v, 0.f, 1.f);
}

void LooperLayer::SetFreezeActive(bool active)
{
    freeze_active_ = active;
    if(active)
    {
        // Anchor the frozen window at wherever playback currently sits,
        // fresh phase so it starts a clean fade-in from silence (see the
        // Hann envelope in Process()) rather than picking up mid-cycle.
        freeze_anchor_ = play_pos_;
        freeze_phase_  = 0.f;
    }
}

void LooperLayer::NudgeFreeze(float delta_samples)
{
    if(record_len_ == 0)
        return;
    freeze_anchor_ += delta_samples;
    while(freeze_anchor_ >= (float)record_len_)
        freeze_anchor_ -= (float)record_len_;
    while(freeze_anchor_ < 0.f)
        freeze_anchor_ += (float)record_len_;
    freeze_phase_ = 0.f;
}

void LooperLayer::SetFilterCutoff01(float v)
{
    // Log-ish taper so most of the knob's travel sits in the useful
    // low/mid range, same feel as a real filter cutoff pot.
    v                 = Clampf(v, 0.f, 1.f);
    filter_cutoff01_  = v;
    filter_cutoff_hz_ = kFilterMinHz * powf(kFilterMaxHz / kFilterMinHz, v);
}

void LooperLayer::SetFilterResonance01(float v)
{
    filter_res01_ = Clampf(v, 0.f, 1.f);
    filter_res_   = filter_res01_ * 0.9f; // stay shy of self-oscillation
}

void LooperLayer::SetInputGain01(float v)
{
    input_gain01_ = Clampf(v, 0.f, 1.f);
    input_gain_   = 1.f + input_gain01_ * 3.f; // 1x..4x (0..+12dB)
}

void LooperLayer::SetDrive01(float v) { drive01_ = Clampf(v, 0.f, 1.f); }
void LooperLayer::SetDriveTrim01(float v) { drive_trim01_ = Clampf(v, 0.f, 1.f); }
void LooperLayer::SetTremoloDepth01(float v) { trem_depth01_ = Clampf(v, 0.f, 1.f); }
void LooperLayer::SetTremoloRate01(float v) { trem_rate01_ = Clampf(v, 0.f, 1.f); }

void LooperLayer::SetReverbSend01(float v)
{
    reverb_send_ = Clampf(v, 0.f, 1.f);
}

void LooperLayer::SetDelaySend01(float v)
{
    delay_send_ = Clampf(v, 0.f, 1.f);
}

// --- Save/load ------------------------------------------------------------

void LooperLayer::RestoreRecordedLength(size_t len)
{
    write_idx_  = len;
    record_len_ = len;
    play_pos_   = 0.f;
    state_      = len > 0 ? LayerState::Playing : LayerState::Empty;

    // The incremental per-sample cache update in Process() never ran for
    // this audio (it came from PerformanceStore::Load()'s f_read() straight
    // into buffer_l_, not the normal record path), so do a one-time full
    // rebuild here instead. Fine to be O(len) in this one spot -- Load()
    // is already a slow, blocking, progress-barred operation, not
    // something that happens on every UI redraw.
    for(int i = 0; i < kWaveformCols; i++)
        waveform_peaks_[i] = 0.f;
    if(len > 0)
    {
        for(size_t i = 0; i < len; i++)
        {
            int bucket = (int)(i * (size_t)kWaveformCols / len);
            if(bucket >= kWaveformCols)
                bucket = kWaveformCols - 1;
            float a = fabsf(buffer_l_[i]);
            if(a > waveform_peaks_[bucket])
                waveform_peaks_[bucket] = a;
        }
    }
}

void LooperLayer::RestoreFromBackup(const float* backup_l, const float* backup_r, size_t len)
{
    // Clamp defensively -- the caller (main.cpp) already only takes a
    // snapshot sized to this layer's own GetRecordedLength() at the time,
    // which can never exceed buffer_size_, but there's no reason to trust
    // that invariant blindly from inside the one function that writes
    // straight into the audio buffer.
    if(len > buffer_size_)
        len = buffer_size_;

    // Only the wrapped arc this overdub pass has actually reached so far
    // was ever captured (see undo_backup_l_'s own comment for why this is
    // lazy, not a bulk pre-copy) -- indices beyond that were never
    // touched this pass, so buffer_l_/r_ there is STILL the correct
    // pre-overdub value with or without a backup, and restoring from
    // whatever stale data happens to sit in backup_l_/r_ there would be
    // actively wrong, not just redundant. This also makes a mid-overdub
    // Undo (the pass hasn't auto-stopped back to Playing yet) correct
    // for free: it just restores less, exactly as much as has actually
    // been overwritten so far.
    float touched_f = (float)len - overdub_remaining_;
    if(touched_f < 0.f)
        touched_f = 0.f;
    if(touched_f > (float)len)
        touched_f = (float)len;
    size_t touched = (size_t)touched_f;

    for(size_t n = 0; n < touched; n++)
    {
        size_t idx         = (overdub_start_idx_ + n) % len;
        buffer_l_[idx] = backup_l[idx];
        buffer_r_[idx] = backup_r[idx];
    }

    // play_pos_/state_/record_len_ are deliberately left untouched -- just
    // the buffer content underneath whatever's already playing. Same
    // one-time full rebuild as RestoreRecordedLength() above, for the
    // same reason -- the incremental per-sample cache update in Process()
    // never ran for this restored audio. Rebuilt from the WHOLE buffer,
    // not just the restored arc, since whatever wasn't restored is still
    // exactly what it was already contributing to the cached peaks.
    for(int i = 0; i < kWaveformCols; i++)
        waveform_peaks_[i] = 0.f;
    for(size_t i = 0; i < len; i++)
    {
        int bucket = (int)(i * (size_t)kWaveformCols / len);
        if(bucket >= kWaveformCols)
            bucket = kWaveformCols - 1;
        float a = fabsf(buffer_l_[i]);
        if(a > waveform_peaks_[bucket])
            waveform_peaks_[bucket] = a;
    }
}

// --- Effects chain --------------------------------------------------------

// Effect settings only change between blocks (knob moves land via the
// UI), so they're applied once per block, and Drive's, which take real
// maths, only when the knob has moved.
void LooperLayer::ApplyEffectParams()
{
    if(drive01_ != drive_seen01_)
    {
        drive_seen01_ = drive01_;
        fx_drive_.SetDrive(drive01_);
    }
    if(trem_depth01_ <= 0.f)
        return; // off: Render() skips it
    fx_tremolo_.SetFreq(TremoloHz(trem_rate01_));
    fx_tremolo_.SetDepth(trem_depth01_);
}

namespace
{
inline void AddTo(const float* __restrict in, float* __restrict bus, float g, size_t n)
{
    for(size_t i = 0; i < n; i++)
        bus[i] += in[i] * g;
}
} // namespace

// The loop's audio from here on, n samples of it, in place: the meter,
// Filter, Drive, Tremolo, Volume x Pan, and out to the mix and the sends.
DSY_ITCM_TEXT __attribute__((noinline))
void LooperLayer::Render(float* __restrict l, float* __restrict r, size_t n, const Outputs& to)
{
    float peak = 0.f;
    for(size_t i = 0; i < n; i++)
    {
        const float m = __builtin_fabsf(l[i]);
        peak          = m > peak ? m : peak;
    }
    const float seconds = (float)n / sample_rate_;
    MeterFall(seconds);
    if(peak > meter_)
        meter_ = peak;
    if(peak >= kClipThreshold)
        clip_hold_ = kClipHoldSeconds;

    if(to.filtering)
    {
        FilterBlock(filter_l_, filter_fade_, l, n);
        FilterBlock(filter_r_, filter_fade_, r, n);
    }
    if(drive01_ > 0.f)
    {
        const float trim  = drive_trim01_ >= 0.5f ? 1.f + (drive_trim01_ - 0.5f) * 2.f
                                                  : drive_trim01_ * 2.f;
        const float blend = drive01_ * 20.f < 1.f ? drive01_ * 20.f : 1.f;
        fx_drive_.Process(l, r, n, 1.f - blend, trim * blend);
    }
    if(trem_depth01_ > 0.f)
        fx_tremolo_.Process(l, r, n);

    float       gl = ramp_l_.now, gr = ramp_r_.now;
    const float dl = ramp_l_.step, dr = ramp_r_.step;
    float* __restrict ol = to.out_l;
    float* __restrict or_ = to.out_r;
    for(size_t i = 0; i < n; i++)
    {
        gl += dl;
        gr += dr;
        const float a = l[i] * gl, b = r[i] * gr;
        l[i] = a;
        r[i] = b;
        ol[i] += a;
        or_[i] += b;
    }
    ramp_l_.now = gl;
    ramp_r_.now = gr;

    // Only accumulate when there's an actual send. After Volume and Pan, so
    // the reverb and delay return stays where the loop is in the mix.
    if(reverb_send_ > 0.f)
    {
        AddTo(l, to.reverb_l, reverb_send_, n);
        AddTo(r, to.reverb_r, reverb_send_, n);
    }
    if(delay_send_ > 0.f)
    {
        AddTo(l, to.delay_l, delay_send_, n);
        AddTo(r, to.delay_r, delay_send_, n);
    }
}

// The peak meter's release, and the clip light's.
inline void LooperLayer::MeterFall(float seconds)
{
    meter_ -= meter_ * seconds * (1.f / kMeterReleaseSeconds);
    if(clip_hold_ > 0.f)
        clip_hold_ -= seconds;
}

// The next n samples of the loop as it plays, interpolated at the project's
// speed, moving play_pos_ on.
inline void LooperLayer::ReadLoop(float* __restrict l, float* __restrict r, size_t n, float speed)
{
    const size_t len = record_len_;
    if(speed == 1.f && play_pos_ == (float)(size_t)play_pos_)
    {
        // At the speed it was recorded: straight copies, up to the loop point.
        size_t pos = (size_t)play_pos_;
        while(n > 0)
        {
            const size_t left = len - pos, k = n < left ? n : left;
            const float* bl = buffer_l_ + pos;
            const float* br = buffer_r_ + pos;
            for(size_t i = 0; i < k; i++)
                l[i] = bl[i];
            for(size_t i = 0; i < k; i++)
                r[i] = br[i];
            l += k;
            r += k;
            n -= k;
            pos += k;
            if(pos >= len)
                pos = 0;
        }
        play_pos_ = (float)pos;
        return;
    }
    const float  flen = (float)len;
    const float* bl   = buffer_l_;
    const float* br   = buffer_r_;
    float        pos  = play_pos_;
    for(size_t i = 0; i < n; i++)
    {
        const size_t a    = (size_t)pos;
        const size_t b    = a + 1 < len ? a + 1 : 0;
        const float  frac = pos - (float)a;
        l[i]              = bl[a] * (1.f - frac) + bl[b] * frac;
        r[i]              = br[a] * (1.f - frac) + br[b] * frac;
        pos += speed;
        while(pos >= flen)
            pos -= flen;
        while(pos < 0.f)
            pos += flen;
    }
    play_pos_ = pos;
}

// --- Audio ------------------------------------------------------------

DSY_ITCM_TEXT
void LooperLayer::Process(AudioHandle::InputBuffer  in,
                          AudioHandle::OutputBuffer out,
                          AudioHandle::OutputBuffer reverb_send_out,
                          AudioHandle::OutputBuffer delay_send_out,
                          size_t                    size,
                          const TempoClock::TempoTick* ticks,
                          TempoClock&                  tempo,
                          float                        project_speed)
{
    if(size > kMaxBlock) // Export, thousands at a time
        return ProcessLong(in, out, reverb_send_out, delay_send_out, size, ticks, tempo, project_speed);
    // The pan's gains (a sinf and a cosf) only when it moves.
    if(pan_ != pan_seen_)
    {
        EqualPowerPan(pan_, &pan_gain_l_, &pan_gain_r_); // see pan_law.h
        pan_seen_ = pan_;
    }
    const float panL = pan_gain_l_, panR = pan_gain_r_;

    // Block-rate setup: everything below that only changes between blocks
    // (knob moves arrive from the UI) is worked out once here instead of
    // every sample -- filter coefficients (a tanf and powf per channel),
    // effect settings, and the constants the meter/clip/fade steps divide by.
    ApplyEffectParams();
    const bool filtering = filter_fade_.Begin(filter_mode_, size, filter_l_, filter_r_);
    if(filtering)
    {
        filter_hz_now_ = GlideHz(filter_hz_now_, Clampf(filter_cutoff_hz_, kFilterMinHz, sample_rate_ / 3.f - 1.f));
        filter_l_.SetFreq(filter_hz_now_);
        filter_l_.SetRes(filter_res_);
        filter_r_.SetFreq(filter_hz_now_);
        filter_r_.SetRes(filter_res_);
    }
    else
        filter_hz_now_ = 0.f;
    const float gain_l = volume_ * panL;
    const float gain_r = volume_ * panR;
    if(ramp_snap_)
    {
        ramp_l_.Snap(gain_l);
        ramp_r_.Snap(gain_r);
        ramp_snap_ = false;
    }
    ramp_l_.Begin(gain_l);
    ramp_r_.Begin(gain_r);
    const Outputs to = {out[0], out[1], reverb_send_out[0], reverb_send_out[1],
                        delay_send_out[0], delay_send_out[1], filtering};
    float work_l[kMaxBlock], work_r[kMaxBlock];

    // The ordinary case, a loop playing or paused for the whole block.
    // Everything else goes a sample at a time.
    const bool playing = state_ == LayerState::Playing;
    bool       scene   = false; // changing in this block
    if(scene_play_ != 0)
        for(size_t i = 0; i < size; i++)
            scene |= ticks[i].loop_start;
    if(record_len_ > 0 && !scene
       && ((playing && !freeze_active_) || state_ == LayerState::Paused))
    {
        if(playing)
        {
            ReadLoop(work_l, work_r, size, project_speed);
            Render(work_l, work_r, size, to);
            return;
        }
        // Paused keeps its place on the beat grid with the other tracks.
        MeterFall((float)size / sample_rate_);
        const float flen = (float)record_len_;
        for(size_t i = 0; i < size; i++)
        {
            play_pos_ += project_speed;
            while(play_pos_ >= flen)
                play_pos_ -= flen;
            while(play_pos_ < 0.f)
                play_pos_ += flen;
        }
    }
    else if(ProcessSteps(in, size, ticks, tempo, project_speed, work_l, work_r, to))
        return;
    // Silent all block: be at the setting when it's next heard.
    ramp_l_.Snap(gain_l);
    ramp_r_.Snap(gain_r);
}

// Process() for more than a block, a block at a time.
__attribute__((noinline))
void LooperLayer::ProcessLong(AudioHandle::InputBuffer     in,
                              AudioHandle::OutputBuffer    out,
                              AudioHandle::OutputBuffer    reverb_send_out,
                              AudioHandle::OutputBuffer    delay_send_out,
                              size_t                       size,
                              const TempoClock::TempoTick* ticks,
                              TempoClock&                  tempo,
                              float                        project_speed)
{
    for(size_t i = 0; i < size; i += kMaxBlock)
    {
        const float* const in_i[2]  = {in[0] + i, in[1] + i};
        float*             out_i[2] = {out[0] + i, out[1] + i};
        float*             rev_i[2] = {reverb_send_out[0] + i, reverb_send_out[1] + i};
        float*             dly_i[2] = {delay_send_out[0] + i, delay_send_out[1] + i};
        Process(in_i, out_i, rev_i, dly_i, size - i < kMaxBlock ? size - i : kMaxBlock, ticks + i, tempo,
                project_speed);
    }
}

// A block a sample at a time: recording, overdubbing, their count-ins,
// Freeze and a scene change. What's to be heard is gathered in work_l/r and
// goes through Render() in one run (more if it stops and starts). True if
// any of it was heard.
__attribute__((noinline))
bool LooperLayer::ProcessSteps(AudioHandle::InputBuffer     in,
                               size_t                       size,
                               const TempoClock::TempoTick* ticks,
                               TempoClock&                  tempo,
                               float                        project_speed,
                               float*                       work_l,
                               float*                       work_r,
                               const Outputs&               to)
{
    if(state_ == LayerState::Empty && scene_play_ == 0)
        return false;
    const float meter_release = 1.f / (kMeterReleaseSeconds * sample_rate_);
    const float clip_step     = 1.f / sample_rate_;
    size_t      run = 0, run_end = 0; // the samples waiting for Render()

    for(size_t i = 0; i < size; i++)
    {
        const TempoClock::TempoTick& tick = ticks[i];
        if(tick.loop_start && scene_play_ != 0)
            ApplySceneNow(scene_play_ == 1, scene_vol01_); // volume from the next block
        const float mic_in    = in[0][i];
        const float guitar_in = in[1][i];

        if(state_ == LayerState::ArmedCountIn)
        {
            if(tick.record_start)
            {
                state_      = LayerState::Recording;
                write_idx_  = 0;
                target_len_ = tempo.GetLoopLengthSamples();
                if(target_len_ > buffer_size_)
                    target_len_ = buffer_size_; // don't record past SDRAM allocation
                for(int c = 0; c < kWaveformCols; c++)
                    waveform_peaks_[c] = 0.f;
                // Seeded at -project_speed, not 0 -- this makes the very
                // first native slot (idx==0) always land at interpolation
                // weight t==1 (i.e. exactly the first real sample
                // captured) regardless of project_speed's value, so this
                // scheme degenerates to the original plain write_idx_++
                // behavior at project_speed==1.0. See the write loop below.
                record_write_phase_  = -project_speed;
                prev_input_sample_l_ = 0.f;
                prev_input_sample_r_ = 0.f;
            }
        }

        if(state_ == LayerState::ArmedOverdubCountIn)
        {
            // Keeps outputting this layer's already-recorded audio the
            // whole time -- see the "audible" check further below, which
            // treats this state the same as Playing/Paused -- unlike
            // ArmedCountIn above, there's nothing to reset here, just a
            // wait for the same count-in to finish.

            if(tick.record_start)
            {
                state_ = LayerState::Overdubbing;
                // One full pass, same target the base recording itself
                // used (record_len_ was set to exactly this at the time
                // -- see target_len_'s own comment) -- auto-stops back to
                // Playing once this reaches 0, in the overdub-write block
                // below.
                overdub_remaining_ = (float)record_len_;
                // Where this pass starts, in buffer-index space -- see
                // overdub_start_idx_'s own comment for why Undo needs
                // this, together with overdub_remaining_, to know exactly
                // which wrapped arc of the backup is actually valid.
                overdub_start_idx_ = record_len_ > 0 ? (size_t)play_pos_ % record_len_ : 0;
                // Fresh interpolation state -- don't blend the first
                // sample of this overdub against whatever was captured
                // the last time this layer recorded or overdubbed.
                prev_input_sample_l_ = 0.f;
                prev_input_sample_r_ = 0.f;
                // Ownership can be claimed immediately -- unlike the old
                // bulk-copy design, there's no "finish copying first"
                // step to wait for: the backup now fills in lazily, one
                // sample at a time, exactly in step with the overdub
                // write below, so it's always exactly as complete as the
                // pass itself is. See ConsumeOverdubSnapshotRequest()'s
                // own doc comment for what happens next.
                overdub_snapshot_pending_ = true;
            }
        }

        if(state_ == LayerState::Recording)
        {
            // True stereo capture, both jacks always -- see DESIGN.md's
            // input front-end notes for why a Mic/Guitar/Line routing
            // selector was dropped: on this hardware it never did
            // anything but pick which jack(s) fed the recording, no
            // actual gain difference, so it wasn't earning its menu
            // slot. input_gain_ (SetInputGain01) is the real fix for a
            // quiet source.
            float sample_l = Clampf(mic_in * input_gain_, -1.5f, 1.5f);
            float sample_r = Clampf(guitar_in * input_gain_, -1.5f, 1.5f);
            float mag_l    = fabsf(sample_l);
            if(mag_l > meter_)
                meter_ = mag_l;
            else
                meter_ -= meter_ * meter_release;
            if(mag_l >= kClipThreshold)
                clip_hold_ = kClipHoldSeconds;
            else if(clip_hold_ > 0.f)
                clip_hold_ -= clip_step;

            // Vari-speed-aware write: real input arrives 1-per-real-sample
            // regardless of project_speed, but target_len_ (native-space)
            // never changes, so the write cursor must advance through
            // native space by project_speed per real sample -- exactly
            // mirroring play_pos_'s own advance below. At project_speed>1
            // one real sample can fill more than one native slot (upsample
            // via linear interpolation between this and the previous real
            // sample); at project_speed<1 several real samples pass before
            // crossing into a new native slot (decimation -- same "no
            // anti-alias filter" simplification the playback read path
            // below already accepts, just mirrored to the write side).
            // Degenerates to the original plain write_idx_++ at
            // project_speed==1.0 (first_idx==last_idx every step, t always
            // 1, one slot per real sample).
            float old_phase = record_write_phase_;
            float new_phase = old_phase + project_speed;
            int   first_idx = (int)floorf(old_phase) + 1;
            int   last_idx  = (int)floorf(new_phase);
            if(last_idx >= (int)target_len_)
                last_idx = (int)target_len_ - 1;

            for(int idx = first_idx; idx <= last_idx; idx++)
            {
                if(idx < 0)
                    continue; // pre-roll from the -project_speed seed
                float t = (idx - old_phase) / project_speed; // 0..1 across [prev, this]
                float l = prev_input_sample_l_ + t * (sample_l - prev_input_sample_l_);
                float r = prev_input_sample_r_ + t * (sample_r - prev_input_sample_r_);
                buffer_l_[idx] = l;
                buffer_r_[idx] = r;
                if(target_len_ > 0)
                {
                    int bucket = (int)((size_t)idx * (size_t)kWaveformCols / target_len_);
                    if(bucket >= kWaveformCols)
                        bucket = kWaveformCols - 1;
                    float a = fabsf(l);
                    if(a > waveform_peaks_[bucket])
                        waveform_peaks_[bucket] = a;
                }
                write_idx_ = (size_t)idx + 1;
            }
            record_write_phase_  = new_phase;
            prev_input_sample_l_ = sample_l;
            prev_input_sample_r_ = sample_r;

            if(write_idx_ >= target_len_)
            {
                record_len_ = target_len_;
                state_      = LayerState::Playing;
                play_pos_   = 0.f;
            }
            continue; // no monitoring while recording, matches original firmware
        }

        if(state_ == LayerState::Overdubbing && record_len_ > 0)
        {
            float sample_l = mic_in * input_gain_;
            float sample_r = guitar_in * input_gain_;

            // Same vari-speed-aware interpolated write as Recording above,
            // keyed off play_pos_ (already shared with the playback read
            // a few lines below) instead of a separate cursor -- wraps
            // instead of stopping at a target, and adds instead of
            // replacing. old_pos/new_pos are local previews only; the one
            // real play_pos_ mutation+wraparound still happens exactly
            // once, unchanged, in the shared advance block below.
            float effective_speed = project_speed;
            float old_pos = play_pos_;
            float new_pos = old_pos + effective_speed;
            int   reclen    = (int)record_len_;
            int   first_idx = (int)floorf(old_pos) + 1;
            int   last_idx  = (int)floorf(new_pos);

            for(int idx = first_idx; idx <= last_idx; idx++)
            {
                int wrapped = idx % reclen; // a step can span the loop
                                             // boundary at high combined
                                             // speed on a short layer
                float t = (idx - old_pos) / effective_speed;
                float add_l = prev_input_sample_l_ + t * (sample_l - prev_input_sample_l_);
                float add_r = prev_input_sample_r_ + t * (sample_r - prev_input_sample_r_);

                // Lazy Undo-overdub backup: capture this sample's
                // pre-overdub value the instant before it's overwritten,
                // not ahead of time -- see undo_backup_l_'s own comment
                // in the header for why this is free (same cache line
                // the very next two lines already touch) where a
                // separate bulk copy ahead of the write was a real,
                // measured, audible cost.
                if(undo_backup_l_ && undo_backup_r_ && !undo_backup_blocked_)
                {
                    undo_backup_l_[wrapped] = buffer_l_[wrapped];
                    undo_backup_r_[wrapped] = buffer_r_[wrapped];
                }
                buffer_l_[wrapped] = Clampf(buffer_l_[wrapped] + add_l, -1.5f, 1.5f);
                buffer_r_[wrapped] = Clampf(buffer_r_[wrapped] + add_r, -1.5f, 1.5f);

                // Waveform cache: same peak-hold simplification as before,
                // just now potentially touching more than one bucket per
                // real sample.
                int bucket = (int)((size_t)wrapped * (size_t)kWaveformCols / record_len_);
                if(bucket >= kWaveformCols)
                    bucket = kWaveformCols - 1;
                float a = fabsf(buffer_l_[wrapped]);
                if(a > waveform_peaks_[bucket])
                    waveform_peaks_[bucket] = a;
            }
            prev_input_sample_l_ = sample_l;
            prev_input_sample_r_ = sample_r;

            // Auto-stop after exactly one full pass -- same "runs a
            // fixed native-space duration, not tied to the button"
            // shape as Recording's own write_idx_ >= target_len_ check,
            // see overdub_remaining_'s own comment.
            overdub_remaining_ -= effective_speed;
            if(overdub_remaining_ <= 0.f)
                state_ = LayerState::Playing;
        }

        if((state_ == LayerState::Playing || state_ == LayerState::Overdubbing
            || state_ == LayerState::ArmedOverdubCountIn
            || state_ == LayerState::Paused)
           && record_len_ > 0)
        {
            // Paused still advances play_pos_ (just produces no audio) so
            // it stays phase-locked to the shared beat grid the whole
            // time it's paused, instead of freezing and then resuming
            // from a stale position that's drifted out of sync with
            // every other (still-running) layer.
            bool audible = state_ == LayerState::Playing || state_ == LayerState::Overdubbing
                           || state_ == LayerState::ArmedOverdubCountIn;

            if(audible)
            {
                float raw_l, raw_r;

                if(freeze_active_)
                {
                    // Freeze drone: instead of reading play_pos_ and
                    // advancing through the rest of the loop, loop a tiny
                    // window (kFreezeWindowMs) around freeze_anchor_ over
                    // and over. Hann-windowed per cycle (0 at phase 0 AND
                    // 1, same click-avoidance principle as GranularEngine's
                    // own grain envelope, see ReadHann()) so the loop point
                    // never clicks and it genuinely sustains a texture
                    // instead of holding one static sample.
                    float window_len = kFreezeWindowMs * 0.001f * sample_rate_;
                    if(window_len > (float)record_len_)
                        window_len = (float)record_len_;
                    if(window_len < 4.f)
                        window_len = 4.f;

                    float read_pos = freeze_anchor_ + freeze_phase_ * window_len;
                    while(read_pos >= (float)record_len_)
                        read_pos -= (float)record_len_;
                    while(read_pos < 0.f)
                        read_pos += (float)record_len_;

                    int   idx0 = (int)read_pos;
                    int   idx1 = (idx0 + 1) % (int)record_len_;
                    float frac = read_pos - idx0;

                    float env = 0.5f - 0.5f * cosf(freeze_phase_ * 2.f * kPi);

                    raw_l = (buffer_l_[idx0] * (1.f - frac) + buffer_l_[idx1] * frac) * env;
                    raw_r = (buffer_r_[idx0] * (1.f - frac) + buffer_r_[idx1] * frac) * env;

                    // Keep play_pos_ synced to the live freeze read
                    // position so un-freezing resumes exactly where the
                    // drone left off, no jump.
                    play_pos_ = read_pos;

                    float speed_now = project_speed;
                    freeze_phase_ += speed_now / window_len;
                    while(freeze_phase_ >= 1.f)
                        freeze_phase_ -= 1.f;
                    while(freeze_phase_ < 0.f)
                        freeze_phase_ += 1.f;
                }
                else
                {
                    int   idx0 = (int)play_pos_;
                    int   idx1 = (idx0 + 1) % (int)record_len_;
                    float frac = play_pos_ - idx0;

                    raw_l = buffer_l_[idx0] * (1.f - frac) + buffer_l_[idx1] * frac;
                    raw_r = buffer_r_[idx0] * (1.f - frac) + buffer_r_[idx1] * frac;
                }

                if(run_end != i)
                {
                    if(run_end > run)
                        Render(work_l + run, work_r + run, run_end - run, to.From(run));
                    run = i;
                }
                run_end   = i + 1;
                work_l[i] = raw_l;
                work_r[i] = raw_r;
            }
            else
            {
                meter_ -= meter_ * meter_release;
                if(clip_hold_ > 0.f)
                    clip_hold_ -= clip_step;
            }

            // While frozen, the audible branch above already advanced
            // freeze_phase_ and synced play_pos_ to the live freeze read
            // position -- the normal full-loop advance below is only for
            // the non-frozen case (including the silent Paused state,
            // which still needs to stay phase-locked to the beat grid).
            if(!(audible && freeze_active_))
            {
                play_pos_ += project_speed;
                while(play_pos_ >= (float)record_len_)
                    play_pos_ -= (float)record_len_;
                while(play_pos_ < 0.f)
                    play_pos_ += (float)record_len_;
            }
        }
    }
    if(run_end > run)
        Render(work_l + run, work_r + run, run_end - run, to.From(run));
    return run_end > 0;
}
