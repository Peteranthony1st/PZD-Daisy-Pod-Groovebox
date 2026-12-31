#include "granular_engine.h"
#include "output_stage.h"
#include "fast_math.h"
#include "pan_law.h"
#include "svf_setup.h"
#include "itcm.h"
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include "stm32h7xx.h"

using namespace daisysp;

namespace
{
inline float Clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}
constexpr float kPi = 3.14159265358979323846f;

// See GranularEngine::IsLimiting()'s own comment. Same threshold/hold
// shape as DexedSynth's own equivalent -- 1.0 matches tanhf()'s own
// documented behavior (near-transparent below unity, compresses hard
// once a peak approaches/crosses it), 0.5s hold so a one-sample peak
// between two ~30Hz UI redraws still has a real chance of being seen.
constexpr float kPreLimiterClipThreshold = 1.f;
constexpr float kClipHoldSeconds         = 0.5f;
// Same peak-meter release shape as main.cpp's own kMeterReleaseSeconds
// -- instant attack, 300ms release, so GetPreLimiterLevel01() tracks a
// visible peak instead of a symmetric follower that decays to nothing
// in ~0.27ms @ 48kHz.
constexpr float kMeterReleaseSeconds = 0.3f;

// Distributes `hits` as evenly as possible across `steps` (the common
// Bresenham-style approximation to a true Euclidean rhythm -- same
// maximally-even result as the classic examples, e.g. EuclideanMask(8,3)
// gives the 3-3-2 "tresillo" spacing). `rotate` shifts the whole pattern
// by that many steps, used to turn a pulse into an off-beat without
// needing a separate algorithm.
uint16_t EuclideanMask(int steps, int hits, int rotate)
{
    if(steps <= 0 || steps > 16)
        return 0xFFFF;
    if(hits <= 0)
        return 0;
    if(hits >= steps)
        return (uint16_t)((1u << steps) - 1);
    uint16_t mask   = 0;
    int      bucket = 0;
    for(int i = 0; i < steps; i++)
    {
        bucket += hits;
        if(bucket >= steps)
        {
            bucket -= steps;
            mask |= (uint16_t)(1u << i);
        }
    }
    rotate %= steps;
    if(rotate < 0)
        rotate += steps;
    if(rotate != 0)
    {
        uint16_t all_bits = (uint16_t)((1u << steps) - 1);
        mask = (uint16_t)(((mask << rotate) | (mask >> (steps - rotate))) & all_bits);
    }
    return mask;
}

// Tiny xorshift32 PRNG for Spray and Direction::Random.
inline uint32_t NextRandom(uint32_t& state)
{
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}
} // namespace


void GranularEngine::Init(float sample_rate)
{
    sample_rate_ = sample_rate;
    for(int i = 0; i < kHannTableSize; i++)
        hann_table_[i]
            = (int32_t)(1073741823.f * (1.f - cosf(2.f * kPi * (float)i / (float)(kHannTableSize - 1))));

    for(int v = 0; v < kNumVoices; v++)
        voices_[v].adsr.Init(sample_rate);
    filter_l_.Init(sample_rate);
    filter_r_.Init(sample_rate);

    SetAttack01(attack01_);
    SetDecay01(decay01_);
    SetSustain01(sustain01_);
    SetRelease01(release01_);
    SetOutputLevel01(output_level01_);
    LoadDensity01(density01_);
    HoldLevel();
}

void GranularEngine::SetOutputLevel01(float v01)
{
    output_level01_ = Clampf(v01, 0.f, 1.f);
    // Same shape (not the same ceiling) as LooperLayer::SetVolume01()'s
    // own curve -- deliberately diverges here. This engine's own signal
    // chain already loses real level nothing else in the project has to:
    // overlap-gain compensation (1/overlapping grains, up to -6dB+
    // depending on Size and Density) and the shared linear center-pan law (-6dB at center,
    // unavoidable without diverging that too) both eat into it before
    // this multiply even runs. Real hardware testing (user report: still
    // very quiet with Mixer's Grains channel at 100%, i.e. output_level01_
    // ==1) confirmed the old 1.4x ceiling didn't leave this knob enough
    // real headroom to compensate. Process()'s own tanhf() soft limiter
    // (added alongside this change) is what makes it safe to push this
    // much higher without harsh digital clipping once a user actually
    // turns this all the way up -- pushed again after a second real-
    // hardware report that 4x's ceiling was still too quiet: at the top
    // of the range this now drives tanhf() into real, deliberate
    // saturation (louder AND more compressed, not just louder) rather
    // than staying clean, which is the tradeoff needed to make "all the
    // way up" actually loud given how much this engine's own gain chain
    // (overlap-gain, center pan) eats before this multiply runs.
    output_level_ = powf(output_level01_, 2.5f) * 12.f;
}

void GranularEngine::SetPan01(float v01)
{
    pan01_      = Clampf(v01, 0.f, 1.f);
    EqualPowerPan(pan01_, &pan_l_gain_, &pan_r_gain_);
}

void GranularEngine::BuildShadow(const float* buf_l, const float* buf_r, size_t len)
{
    float peak = 0.f;
    for(size_t i = 0; i < len; i++)
    {
        float a = fabsf(buf_l[i]), b = fabsf(buf_r[i]);
        if(a > peak)
            peak = a;
        if(b > peak)
            peak = b;
    }
    // Peak-normalized rather than a fixed +-1.0 mapping: a capture can sit
    // above full scale (no clipping that way) or well below it (no wasted
    // bits). src_inv_scale_ folds back into each grain's gain at render.
    float scale    = peak > 0.f ? 32767.f / peak : 1.f;
    src_inv_scale_ = 1.f / scale;
    for(size_t i = 0; i < len; i++)
    {
        float l = buf_l[i] * scale, r = buf_r[i] * scale;
        shadow_[2 * i]     = (int16_t)(l + (l >= 0.f ? 0.5f : -0.5f));
        shadow_[2 * i + 1] = (int16_t)(r + (r >= 0.f ? 0.5f : -0.5f));
    }
    shadow_base_l_   = buf_l;
    shadow_base_len_ = len;
}

void GranularEngine::SetSource(const float* buf_l, const float* buf_r, size_t len)
{
    // Hide the source from Process() while the 16-bit copy is rebuilt
    // (the audio callback can preempt this at any point) -- the fence
    // stops the compiler folding this store into the final one below.
    src_len_ = 0;
    std::atomic_signal_fence(std::memory_order_seq_cst);

    // Silence every grain outright rather than letting an in-flight
    // grain's position (computed against the OLD src_len_) carry over
    // into a shorter new buffer, where it could read out of bounds.
    for(int i = 0; i < kPoolGrains; i++)
    {
        grains_[i].active = false;
        release_fades_[i] = 0.f;
    }
    for(int v = 0; v < kNumVoices; v++)
    {
        voices_[v].gate = false;
        voices_[v].adsr.ForceRelease();
    }

    if(!shadow_)
        len = 0;
    else if(len > shadow_capacity_)
        len = shadow_capacity_;
    if(len > 0)
        BuildShadow(buf_l, buf_r, len);

    src_l_   = buf_l;
    src_r_   = buf_r;
    src_s16_ = shadow_;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    src_len_ = len;

    RecomputeWaveformPeaks();
    ResolveLegacyScan();
}

void GranularEngine::SetTrimRange(const float* buf_l, const float* buf_r, size_t len)
{
    // Deliberately O(1) -- no RecomputeWaveformPeaks() call here, see
    // this function's own doc comment for why that's the caller's job.
    if(shadow_base_l_ && buf_l >= shadow_base_l_
       && buf_l + len <= shadow_base_l_ + shadow_base_len_)
    {
        // Shrink to the smaller of the old/new lengths before moving the
        // start, so a callback landing mid-update never reads past either
        // range -- grains keep sounding through a live trim.
        if(len < src_len_)
            src_len_ = len;
        std::atomic_signal_fence(std::memory_order_seq_cst);
        src_l_   = buf_l;
        src_r_   = buf_r;
        src_s16_ = shadow_ + 2 * (buf_l - shadow_base_l_);
        std::atomic_signal_fence(std::memory_order_seq_cst);
        src_len_ = len;
        return;
    }

    // Outside the existing copy (not a path Trim takes) -- rebuild it.
    src_len_ = 0;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    if(!shadow_)
        len = 0;
    else if(len > shadow_capacity_)
        len = shadow_capacity_;
    if(len > 0)
        BuildShadow(buf_l, buf_r, len);
    src_l_   = buf_l;
    src_r_   = buf_r;
    src_s16_ = shadow_;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    src_len_ = len;
}

void GranularEngine::PlayTrimPreview()
{
    // Always restarts from the beginning, even if a previous preview is
    // still playing -- same "tap to (re)trigger" convention the preset
    // browser's own live preview already uses elsewhere in this
    // project, simplest thing that still feels responsive on repeated
    // taps. Process() reads src_l_/src_r_/src_len_ directly every
    // sample while active, so this always plays back whatever Trim
    // currently has selected, live -- there is nothing else to keep in
    // sync.
    preview_active_ = src_len_ > 0;
    preview_pos_     = 0;
}

void GranularEngine::RecomputeWaveformPeaks()
{
    if(src_len_ == 0)
    {
        for(int i = 0; i < kWaveformCols; i++)
            waveform_peaks_[i] = 0.f;
        return;
    }

    size_t per_col = src_len_ / (size_t)kWaveformCols;
    if(per_col < 1)
        per_col = 1;
    for(int col = 0; col < kWaveformCols; col++)
    {
        size_t start = (size_t)col * per_col;
        size_t end   = start + per_col;
        if(end > src_len_)
            end = src_len_;
        float peak = 0.f;
        for(size_t i = start; i < end; i++)
        {
            float a = fabsf(src_l_[i]);
            if(a > peak)
                peak = a;
        }
        waveform_peaks_[col] = peak;
    }
}

bool GranularEngine::VoiceBusy(int v) const
{
    if(voices_[v].gate || voices_[v].adsr.IsRunning())
        return true;
    for(int i = 0; i < kPoolGrains; i++)
        if(grains_[i].voice == v && (grains_[i].active || release_fades_[i] > 0.f))
            return true;
    return false;
}

bool GranularEngine::IsNoteActive() const
{
    for(int v = 0; v < kNumVoices; v++)
        if(voices_[v].gate)
            return true;
    return false;
}

void GranularEngine::SetPoly(bool on)
{
    if(on == poly_)
        return;
    poly_ = on;
    // Leaving Poly: let every voice but the first finish on its own
    // release rather than cutting it.
    if(!on)
        for(int v = 1; v < kNumVoices; v++)
            if(voices_[v].gate)
            {
                voices_[v].adsr.ForceRelease();
                voices_[v].gate = false;
            }
}

void GranularEngine::ChokeVoice(int v)
{
    // Every grain this voice owns moves to its own release-fade slot, so
    // it fades out over ~2ms instead of clicking or ringing on under the
    // voice's next note.
    for(int i = 0; i < kPoolGrains; i++)
    {
        if(!grains_[i].active || grains_[i].voice != v)
            continue;
        release_grains_[i] = grains_[i];
        release_fades_[i]  = 1.f;
        grains_[i].active  = false;
    }
}

void GranularEngine::NoteOn(uint8_t note, uint8_t velocity)
{
    const float note_rate = powf(2.f, ((float)note - 60.f) / 12.f);
    // Square-root taper, not linear (hearing is roughly logarithmic).
    const float note_gain = sqrtf((float)velocity / 127.f);
    // This runs from the MIDI timer, which the audio ISR can preempt;
    // choosing a voice and starting grains rewrites state Process() reads
    // every sample, so it happens in one go (same guard as DexedSynth).
    __disable_irq();
    // Which voice: the one already playing this key, else a free one,
    // else the oldest released one, else the oldest of all. Mono always
    // uses voice 0, choking it when the key changes.
    int vi = -1;
    if(!poly_)
    {
        vi = 0;
        if(voices_[0].note != -1 && voices_[0].note != (int)note)
            ChokeVoice(0);
    }
    else
    {
        for(int v = 0; v < kNumVoices && vi < 0; v++)
            if(voices_[v].note == (int)note && VoiceBusy(v))
                vi = v;
        for(int v = 0; v < kNumVoices && vi < 0; v++)
            if(!VoiceBusy(v))
                vi = v;
        if(vi < 0)
        {
            uint32_t oldest = 0xFFFFFFFFu;
            for(int pass = 0; pass < 2 && vi < 0; pass++)
                for(int v = 0; v < kNumVoices; v++)
                    if((pass == 1 || !voices_[v].gate) && voices_[v].triggered_at < oldest)
                    {
                        oldest = voices_[v].triggered_at;
                        vi     = v;
                    }
            ChokeVoice(vi);
        }
    }

    Voice& vc       = voices_[vi];
    bool   retrig   = vc.gate || vc.adsr.IsRunning();
    vc.note         = note;
    vc.gate         = true;
    vc.triggered_at = ++trigger_seq_;
    vc.note_rate    = note_rate;
    vc.note_gain    = note_gain;
    // Every note starts its pointer at Position (the GR-1's Scan Key Sync).
    vc.offset       = 0.f;
    vc.scan_sign    = 1.f;
    vc.rhythm_step  = 0;
    // A voice taken over mid-note restarts its attack from where its
    // envelope already is, not from zero (that would click).
    if(retrig)
        vc.adsr.Retrigger();

    // First grain straight away, not after the scheduler's countdown, so
    // nothing waits before it sounds. Rhythm step 0 gates it too: a
    // pattern that rests on step 0 starts genuinely silent.
    if(src_len_ > 0)
    {
        if((rhythm_mask_cached_ & 1u) != 0)
        {
            float note_mult = grain_follows_note_ ? vc.note_rate : 1.f;
            TriggerGrain(vi, -1, PointerSamples(vc),
                         grain_tune_rate_ * tape_ratio_ * note_mult * ResolveDirectionSign(),
                         vc.note_gain);
        }
        vc.rhythm_step = 1 % kRhythmSteps;
        int sounding   = 0;
        for(const Voice& o : voices_)
            sounding += o.gate || o.adsr.IsRunning();
        vc.countdown = SpawnIntervalSamples(sounding);
    }
    __enable_irq();
}

void GranularEngine::NoteOff(uint8_t note)
{
    for(int v = 0; v < kNumVoices; v++)
    {
        if(voices_[v].gate && voices_[v].note == (int)note)
        {
            // ForceRelease() (not just clearing the gate) -- a NoteOn
            // followed by this NoteOff with no audio block processed in
            // between would otherwise leave the Adsr's own gate-edge
            // detection never seeing the release (see
            // Adsr::ForceRelease()'s own doc comment).
            voices_[v].adsr.ForceRelease();
            voices_[v].gate = false;
        }
    }
}

void GranularEngine::AllNotesOff()
{
    for(int v = 0; v < kNumVoices; v++)
    {
        voices_[v].adsr.ForceRelease();
        voices_[v].gate = false;
    }
}

void GranularEngine::LoadSize01(float v01)
{
    size01_ = Clampf(v01, 0.f, 1.f);
}

void GranularEngine::LoadDensity01(float v01)
{
    density01_  = Clampf(v01, 0.f, 1.f);
    density_hz_ = kMinDensityHz * powf(kMaxDensityHz / kMinDensityHz, density01_);
    overlap_    = GetSizeMs() * 0.001f * density_hz_;
}

void GranularEngine::ApplyOverlap()
{
    const float hz = Clampf(overlap_ / (GetSizeMs() * 0.001f), kMinDensityHz, kMaxDensityHz);
    density01_     = Clampf(logf(hz / kMinDensityHz) / logf(kMaxDensityHz / kMinDensityHz), 0.f, 1.f);
    density_hz_    = hz;
    HoldLevel();
}

float GranularEngine::LevelMakeup() const
{
    if(rhythm_index_ != 0)
        return 1.f; // its steps set the overlap, not Density
    const float len = GetSizeMs() * 0.001f;
    const float n   = Clampf(len * density_hz_, 1.f, (float)kPoolGrains);
    // Grains add up exactly when they all read the sample in step: Scan at
    // the speed they play at, with no Spray. A millisecond apart they don't.
    const float rate   = direction_ == Direction::Reverse ? -grain_tune_rate_ : grain_tune_rate_;
    const float spread = len * 1000.f * fabsf(scan_speed_ - rate) + GetSprayMs();
    return powf(n, 0.5f * (1.f - expf(-spread)));
}

void GranularEngine::HoldLevel()
{
    if(!loading_)
        grain_volume01_ = base_volume01_ * LevelMakeup();
}

void GranularEngine::SetSize01(float v01)
{
    const float ms = kMinGrainMs * powf(kMaxGrainMs / kMinGrainMs, Clampf(v01, 0.f, 1.f));
    LoadSize01((ms - kMinGrainMs) / (kMaxGrainMs - kMinGrainMs));
    ApplyOverlap();
}

float GranularEngine::GetSize01() const
{
    return Clampf(logf(GetSizeMs() / kMinGrainMs) / logf(kMaxGrainMs / kMinGrainMs), 0.f, 1.f);
}

void GranularEngine::SetDensity01(float v01)
{
    overlap_ = kMinOverlap * powf(kMaxOverlap / kMinOverlap, Clampf(v01, 0.f, 1.f));
    ApplyOverlap();
}

float GranularEngine::GetDensity01() const
{
    return Clampf(logf(overlap_ / kMinOverlap) / logf(kMaxOverlap / kMinOverlap), 0.f, 1.f);
}

void GranularEngine::SetRandom01(float v01)
{
    random01_ = Clampf(v01, 0.f, 1.f);
}

// Walks Off -> 4Floor -> Tresillo -> OffBeat -> Sparse -> EclSparse ->
// EclDense -> back to Off. Discrete (the Rhythm page's Button1) rather
// than a continuous knob sweep.
void GranularEngine::CycleRhythm()
{
    rhythm_index_ = (rhythm_index_ + 1) % kNumRhythmStates;
    RecomputeRhythmPattern();
    HoldLevel();
}

// Resolves rhythm_index_ into rhythm_mask_cached_/rhythm_name_cached_ --
// called only when the button actually cycles it, NOT per-hop (the
// per-hop check in Process() is just one bit test against the
// already-resolved mask). Steps are fixed at kRhythmSteps now that Speed
// (see SetGrainSpeed()) owns timing independently of Fill -- there's no
// separate "how coarse is the grid" control left to expose.
void GranularEngine::RecomputeRhythmPattern()
{
    switch(rhythm_index_)
    {
        case 0: // Off -- every hop fires, this engine's original behaviour
            rhythm_mask_cached_ = 0xFFFF;
            rhythm_name_cached_ = "Off";
            break;
        case 1: // evenly-spaced pulse
            rhythm_mask_cached_ = EuclideanMask(kRhythmSteps, kRhythmSteps / 2, 0);
            rhythm_name_cached_ = "4Floor";
            break;
        case 2: // classic 3-3-2 family
            rhythm_mask_cached_ = EuclideanMask(kRhythmSteps, kRhythmSteps * 3 / 8, 0);
            rhythm_name_cached_ = "Tresillo";
            break;
        case 3: // same pulse as 4Floor, shifted off the downbeat
            rhythm_mask_cached_ = EuclideanMask(kRhythmSteps, kRhythmSteps / 2, 1);
            rhythm_name_cached_ = "OffBeat";
            break;
        case 4: // 2 hits, maximally spread -- half-time feel
            rhythm_mask_cached_ = EuclideanMask(kRhythmSteps, 2, 0);
            rhythm_name_cached_ = "Sparse";
            break;
        case 5: // sparse Euclidean stop, denser than "Sparse" but still gappy
            rhythm_mask_cached_ = EuclideanMask(kRhythmSteps, 4, 0);
            rhythm_name_cached_ = "EclSparse";
            break;
        default: // dense Euclidean stop, just short of solid
            rhythm_mask_cached_ = EuclideanMask(kRhythmSteps, 11, 0);
            rhythm_name_cached_ = "EclDense";
            break;
    }
}

// Cycles Slow -> Medium -> Fast -> Sync -> back to Slow. Only takes
// effect once a Rhythm pattern is selected (see
// CurrentGrainIntervalSamples()) -- Fill/Gap/Size's own hop-rate
// derivation is untouched at Rhythm=Off, so nothing about today's
// continuous-texture behaviour changes for anyone who never touches
// Rhythm. Sync locks the pattern's whole kRhythmSteps-step cycle to
// exactly one bar (4 beats) of the Looper's live tempo (see
// SetExternalBpm()) -- the point of Speed existing at all is to stop
// Fill (a texture/thickness control) from secretly also being the only
// thing that decides how fast a rhythmic pattern repeats.
void GranularEngine::CycleGrainSpeed()
{
    grain_speed_ = (GrainSpeed)(((int)grain_speed_ + 1) % 4);
}

const char* GranularEngine::GetGrainSpeedName() const
{
    switch(grain_speed_)
    {
        case GrainSpeed::Slow: return "Slow";
        case GrainSpeed::Medium: return "Medium";
        case GrainSpeed::Fast: return "Fast";
        default: return "Sync";
    }
}

float GranularEngine::ComputeRhythmStepSamples() const
{
    switch(grain_speed_)
    {
        case GrainSpeed::Slow: return 0.400f * sample_rate_;
        case GrainSpeed::Medium: return 0.200f * sample_rate_;
        case GrainSpeed::Fast: return 0.100f * sample_rate_;
        default: // Sync -- one bar (4 beats) split into kRhythmSteps steps
        {
            float bpm = external_bpm_ > 1.f ? external_bpm_ : 120.f;
            return (240.f / bpm) * sample_rate_ / (float)kRhythmSteps;
        }
    }
}

float GranularEngine::CurrentGrainIntervalSamples() const
{
    return rhythm_index_ == 0 ? HopSamples() : ComputeRhythmStepSamples();
}

// The interval a sounding voice starts grains at: Density's, but no faster
// than its share of the pool lasts. Faster, every grain would be taken for
// the next while still fading in, and hardly be heard. A Rhythm keeps its
// steps.
float GranularEngine::SpawnIntervalSamples(int sounding) const
{
    if(rhythm_index_ != 0)
        return ComputeRhythmStepSamples();
    const float hop    = HopSamples();
    const float fewest = GrainLenSamples() * (float)(sounding > 1 ? sounding : 1) * (1.f / (float)grain_limit_);
    return hop > fewest ? hop : fewest;
}

// --- Fewer grains when the CPU runs out (voice_guard.h) -----------------

int GranularEngine::ActiveGrains() const
{
    int n = 0;
    for(const Grain& g : grains_)
        n += g.active;
    return n;
}

// Every note plays on, thinner: grains start no faster than the lower limit
// lasts (SpawnIntervalSamples(), with the level made up as Density's is),
// and the oldest ones over it fade out now, over 2 ms.
bool GranularEngine::ShedGrains(int count)
{
    int active = ActiveGrains();
    if(active <= kFewestGrains)
        return false;
    const int from = active < grain_limit_ ? active : grain_limit_;
    grain_limit_   = from - count > kFewestGrains ? from - count : kFewestGrains;
    for(; active > grain_limit_; active--)
    {
        int oldest = -1;
        for(int i = 0; i < kPoolGrains; i++)
            if(grains_[i].active && (oldest < 0 || grains_[i].phase > grains_[oldest].phase))
                oldest = i;
        release_grains_[oldest] = grains_[oldest];
        release_fades_[oldest]  = 1.f;
        grains_[oldest].active  = false;
    }
    return true;
}

float GranularEngine::GrainLenSamples() const
{
    float ms = Clampf(size01_, 0.f, 1.f) * (kMaxGrainMs - kMinGrainMs) + kMinGrainMs;
    return ms * 0.001f * sample_rate_;
}

float GranularEngine::HopSamples() const
{
    return sample_rate_ / density_hz_;
}

void GranularEngine::SetPosition01(float v01)
{
    position01_ = Clampf(v01, 0.f, 1.f);
}

void GranularEngine::SetTapeRatio(float ratio)
{
    const float change = ratio / tape_ratio_;
    tape_ratio_        = ratio;
    for(int i = 0; i < kPoolGrains; i++)
    {
        grains_[i].read_inc *= change;
        release_grains_[i].read_inc *= change;
    }
}

void GranularEngine::SetSpray01(float v01)
{
    spray01_ = Clampf(v01, 0.f, 1.f);
    HoldLevel();
}

void GranularEngine::SetScan01(float v01)
{
    // Centre dead zone holds the pointer still; either side runs up to
    // 2x, squared so the slow, time-stretching speeds get most of the
    // knob (1x sits at about 70% of each side).
    legacy_scan_pending_ = false; // a knob turn (or a resolved old preset) wins
    scan01_         = Clampf(v01, 0.f, 1.f);
    float off       = scan01_ - 0.5f;
    float mag       = fabsf(off) - kScanDeadZone;
    if(mag <= 0.f)
        scan_speed_ = 0.f;
    else
    {
        float t     = mag / (0.5f - kScanDeadZone);
        scan_speed_ = (off < 0.f ? -1.f : 1.f) * t * t * kMaxScanSpeed;
    }
    HoldLevel();
}

const char* GranularEngine::GetScanModeName() const
{
    switch(scan_mode_)
    {
        case ScanMode::OneShot: return "One shot";
        case ScanMode::PingPong: return "Ping pong";
        default: return "Loop";
    }
}

void GranularEngine::SetLoopStart01(float v01)
{
    loop_start01_ = Clampf(v01, 0.f, 1.f);
}

void GranularEngine::SetLoopEnd01(float v01)
{
    loop_end01_ = Clampf(v01, 0.f, 1.f);
}

float GranularEngine::PointerSamples(const Voice& vc) const
{
    return position01_ * (float)src_len_ + vc.offset;
}

// Called from Process() (ITCM) once per sounding voice per sample.
DSY_ITCM_TEXT
void GranularEngine::AdvancePointer(Voice& vc, float lo, float hi)
{
    if(scan_speed_ == 0.f)
        return;
    float base = position01_ * (float)src_len_;
    float p    = base + vc.offset + scan_speed_ * tape_ratio_ * vc.scan_sign;
    float span = hi - lo;
    if(span < 1.f)
        p = lo;
    else if(p > hi || p < lo)
    {
        bool over = p > hi;
        switch(scan_mode_)
        {
            case ScanMode::Loop: p += over ? -span : span; break;
            case ScanMode::OneShot: p = over ? hi : lo; break;
            case ScanMode::PingPong:
                p            = over ? 2.f * hi - p : 2.f * lo - p;
                vc.scan_sign = -vc.scan_sign;
                break;
        }
        p = Clampf(p, lo, hi);
    }
    vc.offset = p - base;
}

void GranularEngine::SetGrainTuneSemitones01(float v01)
{
    v01                    = Clampf(v01, 0.f, 1.f);
    grain_tune_semitones_  = (int)(v01 * 48.f + 0.5f) - 24; // -24..+24
    grain_tune_rate_       = powf(2.f, (float)grain_tune_semitones_ / 12.f);
    HoldLevel();
}

float GranularEngine::GetGrainTuneSemitones01() const
{
    // SetGrainTuneSemitones01() rounds v01*48 to the nearest integer
    // before subtracting 24, so the 01 range that maps to a given
    // semitone S is [(S+23.5)/48, (S+24.5)/48) -- this must return a
    // value strictly inside that bucket, i.e. its center (S+24)/48, not
    // its exclusive upper edge. An earlier version added another +0.5
    // here (on top of the setter's own rounding), landing exactly on
    // that upper edge -- Capture/Save round-tripping this straight back
    // through the setter (see CapturePreset()/ApplyPreset()) then always
    // rounded up into the NEXT semitone, so a saved-and-reloaded Grains
    // preset always came back a semitone sharp.
    return (float)(grain_tune_semitones_ + 24) / 48.f;
}

void GranularEngine::SetDirection01(float v01)
{
    v01      = Clampf(v01, 0.f, 1.f);
    int mode = (int)(v01 * 3.f);
    if(mode > 2)
        mode = 2;
    direction_ = (Direction)mode;
    HoldLevel();
}

float GranularEngine::GetDirection01() const
{
    return ((float)(int)direction_ + 0.5f) / 3.f;
}

DSY_ITCM_TEXT
float GranularEngine::Random01()
{
    return (float)(NextRandom(rng_state_) & 0x00FFFFFFu) / (float)0x00FFFFFFu;
}

float GranularEngine::ResolveDirectionSign()
{
    switch(direction_)
    {
        case Direction::Reverse: return -1.f;
        case Direction::Random: return Random01() < 0.5f ? -1.f : 1.f;
        case Direction::Forward:
        default: return 1.f;
    }
}

const char* GranularEngine::GetDirectionName() const
{
    switch(direction_)
    {
        case Direction::Reverse: return "Reverse";
        case Direction::Random: return "Random";
        default: return "Forward";
    }
}

void GranularEngine::SetAttack01(float v01)
{
    attack01_ = Clampf(v01, 0.f, 1.f);
    for(int v = 0; v < kNumVoices; v++)
        voices_[v].adsr.SetAttackTime(GetAttackSeconds());
}
void GranularEngine::SetDecay01(float v01)
{
    decay01_ = Clampf(v01, 0.f, 1.f);
    for(int v = 0; v < kNumVoices; v++)
        voices_[v].adsr.SetDecayTime(GetDecaySeconds());
}
void GranularEngine::SetSustain01(float v01)
{
    sustain01_ = Clampf(v01, 0.f, 1.f);
    for(int v = 0; v < kNumVoices; v++)
        voices_[v].adsr.SetSustainLevel(sustain01_);
}
void GranularEngine::SetRelease01(float v01)
{
    release01_ = Clampf(v01, 0.f, 1.f);
    for(int v = 0; v < kNumVoices; v++)
        voices_[v].adsr.SetReleaseTime(GetReleaseSeconds());
}
float GranularEngine::GetAttackSeconds() const
{
    return kMinAdsrSeconds * powf(kMaxAdsrSeconds / kMinAdsrSeconds, attack01_);
}
float GranularEngine::GetDecaySeconds() const
{
    return kMinAdsrSeconds * powf(kMaxAdsrSeconds / kMinAdsrSeconds, decay01_);
}
float GranularEngine::GetReleaseSeconds() const
{
    return kMinAdsrSeconds * powf(kMaxAdsrSeconds / kMinAdsrSeconds, release01_);
}

int GranularEngine::GetVoicePointers01(float* out, int max_out) const
{
    if(src_len_ == 0)
        return 0;
    int n = 0;
    for(int v = 0; v < kNumVoices && n < max_out; v++)
        if(voices_[v].gate || voices_[v].adsr.IsRunning())
            out[n++] = Clampf(PointerSamples(voices_[v]) / (float)src_len_, 0.f, 1.f);
    return n;
}

float GranularEngine::GetGrainSizeFraction01() const
{
    if(src_len_ == 0)
        return 0.f;
    return Clampf(GrainLenSamples() / (float)src_len_, 0.f, 1.f);
}

DSY_ITCM_TEXT
void GranularEngine::TriggerGrain(int v, int at, float read_pos, float read_inc, float gain)
{
    // How a chord shares the pool: a free slot first; failing that, if
    // this voice holds less than its fair share (pool / voices sounding)
    // it takes the oldest grain of the voice holding the most; otherwise
    // it reuses its own oldest grain. One note alone gets all 32. A
    // stolen grain always fades out rather than cutting -- even late in
    // its window, a Hann grain on hot material is still loud enough to
    // click.
    int victim = -1;
    for(int i = 0; i < kPoolGrains && victim < 0; i++)
        if(!grains_[i].active)
            victim = i;
    if(victim < 0)
    {
        int owned[kNumVoices] = {};
        int sounding          = 0;
        for(int i = 0; i < kPoolGrains; i++)
            owned[grains_[i].voice]++;
        for(int k = 0; k < kNumVoices; k++)
            // Still running at sample `at` of the chunk: the voices up to v
            // have had theirs, the rest are at the one before. (-1: outside
            // the audio, just now.)
            if(voices_[k].gate
               || (at < 0 ? voices_[k].adsr.IsRunning() : (k <= v ? at : at - 1) < chunk_live_[k]))
                sounding++;
        int share = kPoolGrains / (sounding > 0 ? sounding : 1);
        int from  = v;
        if(owned[v] < share)
            for(int k = 0; k < kNumVoices; k++)
                if(owned[k] > owned[from])
                    from = k;
        float worst = -1.f;
        for(int i = 0; i < kPoolGrains; i++)
            if(grains_[i].voice == from && grains_[i].phase > worst)
            {
                worst  = grains_[i].phase;
                victim = i;
            }
        if(victim < 0)
            victim = 0;
        release_grains_[victim] = grains_[victim];
        release_fades_[victim]  = 1.f;
    }

    float len   = GrainLenSamples();
    Grain& g    = grains_[victim];
    g.active    = true;
    g.voice     = (uint8_t)v;
    g.phase     = 0.f;
    g.phase_inc = len > 0.f ? 1.f / len : 1.f;
    float start = src_len_ > 0 ? fmodf(read_pos, (float)src_len_) : 0.f;
    if(start < 0.f && src_len_ > 0)
        start += (float)src_len_;
    g.read_idx  = (int32_t)start;
    g.read_frac = start - (float)g.read_idx;
    g.read_inc = read_inc;
    g.gain     = gain;
}

// Three of the Cortex-M7's one-cycle multiplies, with plain C++ for the
// computer builds.
namespace
{
#if defined(__ARM_FEATURE_DSP)
// The low (left) halves of two stereo frames, and the high (right) ones,
// each as a pair for DualMul().
inline uint32_t PairLow(uint32_t a, uint32_t b) { return __PKHBT(a, b, 16); }
inline uint32_t PairHigh(uint32_t a, uint32_t b) { return __PKHTB(b, a, 16); }
inline int32_t  DualMul(uint32_t a, uint32_t b) { return (int32_t)__SMUAD(a, b); }
inline int32_t  MulHigh(int32_t a, int32_t b)
{
    int32_t r;
    __asm__("smmulr %0, %1, %2" : "=r"(r) : "r"(a), "r"(b));
    return r;
}
inline int32_t AddMulHigh(int32_t acc, int32_t a, int32_t b)
{
    int32_t r;
    __asm__("smmlar %0, %1, %2, %3" : "=r"(r) : "r"(a), "r"(b), "r"(acc));
    return r;
}
#else
inline uint32_t PairLow(uint32_t a, uint32_t b) { return (a & 0xffffu) | (b << 16); }
inline uint32_t PairHigh(uint32_t a, uint32_t b) { return (b & 0xffff0000u) | (a >> 16); }
inline int32_t  DualMul(uint32_t a, uint32_t b)
{
    return (int32_t)(int16_t)a * (int16_t)b + (int32_t)(int16_t)(a >> 16) * (int16_t)(b >> 16);
}
inline int32_t MulHigh(int32_t a, int32_t b)
{
    return (int32_t)(((int64_t)a * b + 0x80000000LL) >> 32);
}
inline int32_t AddMulHigh(int32_t acc, int32_t a, int32_t b) { return acc + MulHigh(a, b); }
#endif
inline uint32_t LoadFrame(const int16_t* p)
{
    uint32_t w;
    std::memcpy(&w, p, sizeof(w));
    return w;
}
} // namespace

// Called from RenderPoolSpan() (itself ITCM, see below) once per
// grain per span -- the actual per-grain buffer read/interpolation/
// windowing, same miss as SampleSynth::RenderVoice()'s own (see its
// comment): a real, standalone out-of-line function left out when the
// callers above it were tagged. Grain state lives in locals for the whole
// span and is written back once at the end.
DSY_ITCM_TEXT
void GranularEngine::RenderGrainSpan(Grain& g, float* fade, float fade_inc, int32_t* out,
                                      size_t count) const
{
    const int      len       = (int)src_len_;
    const int16_t* src       = src_s16_;
    int            idx       = g.read_idx;
    float          frac      = g.read_frac;
    const float    read_inc  = g.read_inc;
    float          phase     = g.phase;
    const float    phase_inc = g.phase_inc;
    const float    gain      = g.gain * src_inv_scale_;
    float        f        = fade ? *fade : 1.f;

    // Fast path: how many samples this grain can run before its read
    // position nears either end of the source or its window finishes --
    // worked out once, so those samples need none of the per-sample edge
    // clamps or end checks below. One sample of margin each way absorbs
    // rounding in the running sums. A release grain (fade != null) also
    // stops short of its fade reaching zero.
    //
    // It runs in whole numbers, which the M7 does in far fewer cycles than
    // the same sum in floats: both channels' two samples are read as two
    // words, blended by one dual multiply each, and scaled by the window
    // and gain as they're added.
    size_t j = 0;
    constexpr float kMaxFastInc = 256.f;                // keeps `pos` inside 32 bits
    constexpr float kGainOne    = kChunkOne * 8589934592.f / 32767.f; // see gain_q
    const float     gain_f      = gain * f * kGainOne;
    if(len > 2 && phase_inc > 0.f && idx >= 0 && idx < len - 2 && read_inc < kMaxFastInc
       && read_inc > -kMaxFastInc && gain_f < 2147483000.f)
    {
        const float read_pos = (float)idx + frac;
        float by_phase = (1.f - phase) / phase_inc - 1.f;
        float by_read  = read_inc > 0.f   ? ((float)(len - 2) - read_pos) / read_inc - 1.f
                         : read_inc < 0.f ? read_pos / -read_inc - 1.f
                                          : (float)count;
        float safe_f   = by_phase < by_read ? by_phase : by_read;
        if(fade)
        {
            float by_fade = fade_inc > 0.f ? f / fade_inc - 1.f : (float)count;
            if(by_fade < safe_f)
                safe_f = by_fade;
        }
        const size_t safe = safe_f <= 0.f ? 0 : (safe_f >= (float)count ? count : (size_t)safe_f);
        if(safe > 0)
        {
            // Position: 16 bits of fraction, from frame `idx` on. Window:
            // the table's index in the top 10 bits, half a step up so that
            // cutting it off takes the nearest entry.
            constexpr float kPhaseOne = (float)(kHannTableSize - 1) * 4194304.f; // 1 << 22
            const uint32_t* const base = (const uint32_t*)(const void*)(src + 2 * idx);
            int32_t        pos       = (int32_t)(frac * 65536.f);
            const int32_t  pos_step  = (int32_t)(read_inc * 65536.f + (read_inc < 0.f ? -0.5f : 0.5f));
            uint32_t       win       = (uint32_t)(phase * kPhaseOne) + (1u << 21);
            const uint32_t win_step  = (uint32_t)(phase_inc * kPhaseOne + 0.5f);
            // The two blend weights add up to 32767, and AddMulHigh() and
            // MulHigh() each drop 32 bits (the window's full scale is 31).
            int32_t        gain_q    = (int32_t)gain_f;
            const int32_t  gain_step = fade ? (int32_t)(gain * fade_inc * kGainOne) : 0;
            int32_t*       o         = out;
            int32_t* const o_end     = out + 2 * safe;
            do
            {
                const int16_t* const p  = (const int16_t*)(base + (pos >> 16));
                const uint32_t       a  = LoadFrame(p), b = LoadFrame(p + 2);
                const uint32_t       fr = ((uint32_t)pos >> 1) & 0x7fffu;
                const uint32_t       w  = (fr << 16) + 32767u - fr;
                const int32_t        e  = MulHigh(hann_table_[win >> 22], gain_q);
                o[0] = AddMulHigh(o[0], DualMul(PairLow(a, b), w), e);
                o[1] = AddMulHigh(o[1], DualMul(PairHigh(a, b), w), e);
                pos += pos_step;
                win += win_step;
                gain_q -= gain_step;
                o += 2;
            } while(o != o_end);

            j = safe;
            const float n = (float)safe;
            phase += phase_inc * n;
            if(fade)
                f -= fade_inc * n;
            // Whole samples and the rest kept apart: far into a long
            // source one float hasn't the digits left for both.
            frac += read_inc * n;
            const int whole = (int)floorf(frac);
            idx += whole;
            frac -= (float)whole;
        }
    }

    for(; j < count; j++)
    {
        int   idx0 = idx;
        float fr   = frac;
        if(idx0 < 0)
        {
            idx0 = 0;
            fr   = 0.f;
        }
        else if(idx0 >= len)
        {
            idx0 = len - 1;
            fr   = 0.f;
        }
        // Clamp, don't wrap, at the buffer's last sample -- src_l_/src_r_
        // isn't guaranteed to be a seamless loop (a captured loop layer
        // usually is, by construction, but an imported one-shot sample
        // almost never is), so interpolating straight from the last sample
        // back to sample 0 here would fabricate a real discontinuity right
        // in the middle of a grain's read, past the Hann window's own
        // fade-out at the grain's actual start/end -- audible as a click,
        // worse the more of the buffer a grain (or Scan, sweeping its
        // anchor close to both ends) reads through.
        int   idx1 = idx0 + 1 < len ? idx0 + 1 : idx0;
        const int16_t* p0 = src + 2 * idx0;
        const int16_t* p1 = src + 2 * idx1;
        float l    = (float)p0[0] + ((float)p1[0] - (float)p0[0]) * fr;
        float r    = (float)p0[1] + ((float)p1[1] - (float)p0[1]) * fr;
        // Nearest entry -- see kHannTableSize's own comment.
        float env  = (float)hann_table_[(int)(Clampf(phase, 0.f, 1.f) * (float)(kHannTableSize - 1) + 0.5f)]
                    * (gain * f * (kChunkOne / 2147483648.f));

        out[2 * j] += (int32_t)(l * env);
        out[2 * j + 1] += (int32_t)(r * env);

        // Same clamp-not-wrap reasoning as idx1 above, for the grain's
        // ongoing read position -- a grain that runs past either end just
        // holds at that edge (silent-ish anyway, this close to the buffer
        // boundary and to the grain's own natural end) instead of jumping to
        // the opposite end of a buffer that was never meant to loop.
        frac += read_inc;
        const int whole = (int)floorf(frac);
        idx += whole;
        frac -= (float)whole;
        if(idx >= len)
        {
            idx  = len - 1;
            frac = 0.f;
        }
        else if(idx < 0)
        {
            idx  = 0;
            frac = 0.f;
        }
        phase += phase_inc;
        if(fade)
        {
            f -= fade_inc;
            if(f < 0.f)
                f = 0.f;
        }
        if(phase >= 1.f)
        {
            g.active = false;
            // A finished release grain's window is already at 0, so its
            // remaining fade would only render silence -- free the slot.
            f = 0.f;
            break;
        }
        if(fade && f <= 0.f)
            break;
    }

    g.read_idx  = idx;
    g.read_frac = frac;
    g.phase     = phase;
    if(fade)
        *fade = f;
}

// Called from Process() (itself ITCM) for each span between trigger
// points -- same missed-callee pattern as RenderGrainSpan()'s own comment.
DSY_ITCM_TEXT
void GranularEngine::RenderPoolSpan(size_t from, size_t to)
{
    if(to <= from)
        return;
    const size_t count    = to - from;
    const float  kFadeInc = 1.f / (0.002f * sample_rate_);
    for(int i = 0; i < kPoolGrains; i++)
    {
        int v = grains_[i].voice;
        if(grains_[i].active)
            RenderGrainSpan(grains_[i], nullptr, 0.f, chunk_[v] + 2 * from, count);
        if(release_fades_[i] > 0.f)
        {
            int rv = release_grains_[i].voice;
            RenderGrainSpan(release_grains_[i], &release_fades_[i], kFadeInc,
                            chunk_[rv] + 2 * from, count);
        }
    }
}

DSY_ITCM_TEXT
void GranularEngine::Process(size_t size, float* out_l, float* out_r, float* reverb_send_l,
                              float* reverb_send_r, float* delay_send_l, float* delay_send_r)
{
    // Per-block constants (were divisions every sample).
    const float meter_release = 1.f / (kMeterReleaseSeconds * sample_rate_);
    const float inv_sr        = 1.f / sample_rate_;

    // Which voices have anything to do this block (a held key, an
    // envelope still releasing, or a grain still playing/fading).
    bool busy[kNumVoices];
    int  sounding = 0;
    bool any_busy = false;
    for(int v = 0; v < kNumVoices; v++)
    {
        busy[v] = VoiceBusy(v);
        any_busy |= busy[v];
        if(voices_[v].gate || voices_[v].adsr.IsRunning())
            sounding++;
    }

    // Overlap-add gain compensation: grains overlapping at once (Size x
    // the grain rate, at most a voice's share of the pool) would otherwise
    // add up linearly. Full 1/n, not sqrt -- sqrt still let loudness creep
    // up as density rose. The share follows the notes over half a grain, as
    // the grains themselves change hands.
    const float grain_len      = GrainLenSamples();
    const float spawn_interval = SpawnIntervalSamples(sounding);
    const float sharing        = sounding > 1 ? (float)sounding : 1.f;
    const float share_step     = 2.f * (float)size * (float)(kNumVoices - 1) / grain_len;
    if(!any_busy)
        sharing_ = sharing;
    sharing_      = Clampf(sharing, sharing_ - share_step, sharing_ + share_step);
    // Fewer grains when the CPU's short (ShedGrains()) add up less evenly:
    // made up in full they'd sound louder, so only to the same loudness.
    const float most = grain_limit_ == kPoolGrains ? (float)kPoolGrains : sqrtf((float)(grain_limit_ * kPoolGrains));
    float overlap = grain_len / (rhythm_index_ == 0 ? HopSamples() : spawn_interval);
    overlap       = Clampf(overlap, 1.f, rhythm_index_ == 0 ? most / sharing_ : (float)kPoolGrains);
    const float overlap_gain = grain_volume01_ / overlap;
    const float level_l      = output_level_ * gain_ * pan_l_gain_;
    const float level_r      = output_level_ * gain_ * pan_r_gain_;

    // Silent and nothing pending: skip all the per-sample work. Output is
    // plain zero, the sends get nothing, and the meters decay as they
    // would have.
    if(!any_busy && !preview_active_ && last_block_peak_ < 1e-6f)
    {
        for(size_t i = 0; i < size; i++)
            out_l[i] = out_r[i] = 0.f;
        pre_limiter_level_ -= pre_limiter_level_ * meter_release * (float)size;
        if(pre_limiter_level_ < 0.f)
            pre_limiter_level_ = 0.f;
        if(pre_limiter_clip_hold_ > 0.f)
            pre_limiter_clip_hold_ -= inv_sr * (float)size;
        ramps_.Snap(overlap_gain, level_l, level_r);
        filter_fade_.Snap(filter_mode_, filter_l_, filter_r_);
        cutoff_curve_.Snap();
        return;
    }
    bool has_source = src_len_ > 0;

    const bool filtering = filter_fade_.Begin(filter_mode_, size, filter_l_, filter_r_);
    if(!filtering)
        cutoff_curve_.Snap();
    float cutoff_hz = cutoff_curve_.Hz(filter_cutoff01_, kFilterMinHz, kFilterMaxHz);
    float nyquist_guard = sample_rate_ / 3.f - 1.f;
    cutoff_hz = cutoff_hz < kFilterMinHz ? kFilterMinHz
                : cutoff_hz > nyquist_guard ? nyquist_guard
                                            : cutoff_hz;
    filter_l_.SetFreq(cutoff_hz);
    filter_l_.SetRes(filter_res01_ * 0.9f);
    filter_r_.SetFreq(cutoff_hz);
    filter_r_.SetRes(filter_res01_ * 0.9f);

    OutputRamps ramps = ramps_; // see gain_ramp.h
    ramps.Begin(overlap_gain, level_l, level_r);

    // Chord headroom target, see chord_scale_.
    const float chord_target = sounding > 1 ? 1.f / sqrtf((float)sounding) : 1.f;
    const float chord_step   = 1.f / (0.008f * sample_rate_);

    // Pointer range (Loop Start/End) -- min/max so Start above End still
    // makes a correct range.
    float la      = loop_start01_ * (float)src_len_;
    float lb      = loop_end01_ * (float)src_len_;
    float loop_lo = fminf(la, lb);
    float loop_hi = fmaxf(la, lb);
    if(loop_hi > (float)src_len_ - 1.f)
        loop_hi = (float)src_len_ - 1.f;
    const float spray_samples = GetSprayMs() * 0.001f * sample_rate_;
    const float random        = rhythm_index_ == 0 ? random01_ : 0.f;

    for(size_t base = 0; base < size; base += kRenderChunk)
    {
        const size_t n = size - base < kRenderChunk ? size - base : kRenderChunk;
        for(int v = 0; v < kNumVoices; v++)
            for(size_t j = 0; busy[v] && j < n; j++) // the others are never read
            {
                chunk_[v][2 * j]     = 0;
                chunk_[v][2 * j + 1] = 0;
                chunk_env_[v][j]     = 0.f;
            }

        if(has_source)
        {
            size_t done = 0;
            for(int v = 0; v < kNumVoices; v++)
            {
                Voice& vc      = voices_[v];
                chunk_live_[v] = -1;
                if(busy[v] && (vc.gate || vc.adsr.IsRunning()))
                    chunk_live_[v] = (int)vc.adsr.Render(chunk_env_[v], n, vc.gate);
            }
            for(size_t j = 0; j < n; j++)
            {
                for(int v = 0; v < kNumVoices; v++)
                {
                    if(!busy[v])
                        continue;
                    Voice& vc        = voices_[v];
                    // Grains keep spawning through the WHOLE release tail,
                    // not just while the key is held -- otherwise a long
                    // Release has nothing new to shape once the grains in
                    // flight at NoteOff finish.
                    if(!vc.gate && (int)j >= chunk_live_[v])
                        continue;
                    AdvancePointer(vc, loop_lo, loop_hi);
                    vc.countdown -= 1.f;
                    if(vc.countdown > 0.f)
                        continue;
                    // Rhythm gate: the step clock advances on every hop,
                    // but only a step set in the pattern spawns a grain.
                    bool fires     = ((rhythm_mask_cached_ >> vc.rhythm_step) & 1u) != 0;
                    vc.rhythm_step = (vc.rhythm_step + 1) % kRhythmSteps;
                    if(fires)
                    {
                        float pos = PointerSamples(vc);
                        if(spray_samples > 0.f)
                            pos += (Random01() * 2.f - 1.f) * spray_samples;
                        float note_mult = grain_follows_note_ ? vc.note_rate : 1.f;
                        RenderPoolSpan(done, j);
                        done = j;
                        TriggerGrain(v, (int)j, pos, grain_tune_rate_ * tape_ratio_ * note_mult * ResolveDirectionSign(),
                                     vc.note_gain);
                    }
                    vc.countdown += random > 0.f
                                        ? spawn_interval * (1.f + random * (2.f * Random01() - 1.f))
                                        : spawn_interval;
                }
            }
            RenderPoolSpan(done, n);
        }

        for(size_t j = 0; j < n; j++)
        {
            const size_t i = base + j;
            float mixed_l = 0.f, mixed_r = 0.f;
            for(int v = 0; v < kNumVoices; v++)
            {
                if(!busy[v])
                    continue;
                mixed_l += (float)chunk_[v][2 * j] * chunk_env_[v][j];
                mixed_r += (float)chunk_[v][2 * j + 1] * chunk_env_[v][j];
            }
            if(chord_scale_ < chord_target)
                chord_scale_ = fminf(chord_scale_ + chord_step, chord_target);
            else if(chord_scale_ > chord_target)
                chord_scale_ = fmaxf(chord_scale_ - chord_step, chord_target);
            const float grain_gain = ramps.drive.Next() * chord_scale_ * (1.f / kChunkOne);
            mixed_l *= grain_gain;
            mixed_r *= grain_gain;

            // Safety backstop -- overlap and chord compensation handle the
            // common case, but release fades and a hot source can still
            // add up past full scale. A cheap hard clamp, since this runs
            // every sample.
            mixed_l = Clampf(mixed_l, -1.f, 1.f);
            mixed_r = Clampf(mixed_r, -1.f, 1.f);

            out_l[i] = mixed_l;
            out_r[i] = mixed_r;
        }
    }

    if(filtering)
    {
        FilterBlock(filter_l_, filter_fade_, out_l, size);
        FilterBlock(filter_r_, filter_fade_, out_r, size);
    }

    // Level and Pan go into the limiter here, not after it as on the
    // other engines: Output Level reaches well past unity, to make up for
    // the overlap gain and the centre pan, and the limiter is what makes
    // the top of that knob loud instead of clipped.
    for(size_t i = 0; i < size; i++)
    {
        out_l[i] *= ramps.l.Next();
        out_r[i] *= ramps.r.Next();
    }
    ramps_ = ramps;

    // Trim preview (see PlayTrimPreview()), AFTER the level, pan and
    // filter on purpose: Output Level can scale by up to 12x, tuned for a
    // real grain signal, far too loud for the raw sample. Its own fixed
    // gain keeps its loudness the same wherever the knobs are.
    constexpr float kPreviewGain = 0.5f;
    for(size_t i = 0; preview_active_ && i < size; i++)
    {
        if(preview_pos_ < src_len_)
        {
            out_l[i] += src_l_[preview_pos_] * kPreviewGain;
            out_r[i] += src_r_[preview_pos_] * kPreviewGain;
            preview_pos_++;
        }
        else
            preview_active_ = false;
    }

    // The meter, limiter and sends, with no more gain.
    OutputRamps unity;
    unity.Snap(1.f, 1.f, 1.f);
    const OutputStage out = {out_l, out_r, reverb_send_l, reverb_send_r, delay_send_l, delay_send_r,
                             reverb_send01_, delay_send01_, sample_rate_};
    last_block_peak_ = out.Run(size, unity, pre_limiter_level_, pre_limiter_clip_hold_);
}

void GranularEngine::ApplyPreset(const GranularPresetData& p)
{
    loading_ = true;
    LoadSize01(p.size01);
    SetPosition01(p.position01);
    SetLoopStart01(p.scan_start01);
    SetLoopEnd01(p.scan_end01);
    SetGrainTuneSemitones01(p.grain_tune01);
    SetGrainFollowsNote(p.grain_follows_note);
    SetDirection01(p.direction01);
    grain_volume01_ = p.grain_volume01;

    if(p.density01 >= 0.f)
    {
        LoadDensity01(p.density01);
        SetRandom01(p.jitter01);
        SetSpray01(p.spray01 >= 0.f ? p.spray01 : 0.f);
        SetScan01(p.scan_speed01 >= 0.f ? p.scan_speed01 : 0.5f);
        scan_mode_ = p.scan_mode >= 0 ? (ScanMode)(p.scan_mode % 3) : ScanMode::Loop;
    }
    else
    {
        // A two-cloud preset. If its moving Scan cloud was audible and at
        // least as loud as the fixed Grain cloud, the one cloud takes the
        // Scan cloud's part (it moves); otherwise it keeps the Grain
        // cloud's (it holds at Position).
        const float off   = p.scan01 - 0.5f;
        const bool  moved = fabsf(off) > 0.09f && p.scan_volume01 > 0.001f
                           && p.scan_volume01 >= p.grain_volume01;
        float fill = moved ? p.scan_fill01 * 10.f : p.fill01 * 16.f;
        float gap  = moved ? p.scan_gap01 : p.gap01;
        // Old interval: grain length / fill, stretched by up to 7x by Gap.
        float len  = GrainLenSamples();
        float hop  = (fill >= 1.f ? len / fill : len) * (1.f + gap * 6.f);
        float hz   = hop > 1.f ? sample_rate_ / hop : kMaxDensityHz;
        hz         = Clampf(hz, kMinDensityHz, kMaxDensityHz);
        SetRandom01(0.f);
        LoadDensity01(logf(hz / kMinDensityHz) / logf(kMaxDensityHz / kMinDensityHz));
        // Old Jitter: up to one grain length either side.
        float spray_ms = p.jitter01 * (len / sample_rate_) * 1000.f;
        SetSpray01(sqrtf(Clampf(spray_ms / kMaxSprayMs, 0.f, 1.f)));
        if(moved)
        {
            grain_volume01_ = p.scan_volume01;
            SetPosition01(p.scan_start01);
            direction_ = (Direction)(p.scan_direction % 3);
            scan_mode_ = p.scan_bounce ? ScanMode::PingPong : ScanMode::Loop;
            // Old speed: up to 1 buffer per second, the same either side
            // of its dead zone.
            float t             = (fabsf(off) - 0.09f) / (0.5f - 0.09f);
            legacy_scan_frac_   = (off < 0.f ? -1.f : 1.f) * Clampf(t, 0.f, 1.f);
            legacy_scan_pending_ = true;
            scan01_             = 0.5f;
            scan_speed_         = 0.f;
            ResolveLegacyScan();
        }
        else
        {
            SetScan01(0.5f);
            scan_mode_ = p.scan_bounce ? ScanMode::PingPong : ScanMode::Loop;
        }
    }

    SetPoly(p.poly != 0);
    SetAttack01(p.attack01);
    SetDecay01(p.decay01);
    SetSustain01(p.sustain01);
    SetRelease01(p.release01);
    SetFilterMode((FilterMode)p.filter_mode);
    SetFilterCutoff01(p.filter_cutoff01);
    SetFilterResonance01(p.filter_res01);
    rhythm_index_ = p.rhythm_index % kNumRhythmStates;
    RecomputeRhythmPattern();
    grain_speed_ = (GrainSpeed)(p.grain_speed % 4);
    SetReverbSend01(p.reverb_send01);
    if(p.output_level01 >= 0.f)
        SetOutputLevel01(p.output_level01);
    if(p.pan01 >= 0.f)
        SetPan01(p.pan01);
    if(p.gain01 >= 0.f)
        SetGain01(p.gain01);
    if(p.delay_send01 >= 0.f)
        SetDelaySend01(p.delay_send01);
    loading_       = false;
    base_volume01_ = grain_volume01_ / LevelMakeup();
}

void GranularEngine::ResolveLegacyScan()
{
    if(!legacy_scan_pending_ || src_len_ == 0)
        return;
    // Buffer fraction per second -> samples per sample, then back onto
    // the Scan knob (see SetScan01()'s curve).
    float x   = Clampf(legacy_scan_frac_ * (float)src_len_ / sample_rate_, -kMaxScanSpeed,
                       kMaxScanSpeed);
    float t   = sqrtf(fabsf(x) / kMaxScanSpeed);
    float v01 = 0.5f + (x < 0.f ? -1.f : 1.f) * (kScanDeadZone + t * (0.5f - kScanDeadZone));
    const float volume = grain_volume01_; // part of the load: as saved
    SetScan01(v01); // also clears legacy_scan_pending_
    grain_volume01_ = volume;
    base_volume01_  = volume / LevelMakeup();
}

GranularEngine::GranularPresetData GranularEngine::CapturePreset() const
{
    GranularPresetData p;
    p.size01              = size01_;
    p.position01          = position01_;
    p.scan_start01        = loop_start01_;
    p.scan_end01          = loop_end01_;
    p.grain_tune01        = GetGrainTuneSemitones01();
    p.grain_follows_note  = grain_follows_note_;
    p.direction01         = GetDirection01();
    p.attack01            = attack01_;
    p.decay01             = decay01_;
    p.sustain01           = sustain01_;
    p.release01           = release01_;
    p.filter_mode         = (int32_t)filter_mode_;
    p.filter_cutoff01     = filter_cutoff01_;
    p.filter_res01        = filter_res01_;
    p.grain_volume01      = grain_volume01_;
    p.rhythm_index        = rhythm_index_;
    p.grain_speed         = (int32_t)grain_speed_;
    p.reverb_send01       = reverb_send01_;
    p.output_level01      = output_level01_;
    p.pan01               = pan01_;
    p.gain01              = gain01_;
    p.delay_send01        = delay_send01_;
    p.density01           = density01_;
    p.jitter01            = random01_;
    p.spray01             = spray01_;
    p.scan_speed01        = scan01_;
    p.scan_mode           = (int32_t)scan_mode_;
    p.poly                = poly_ ? 1 : 0;
    return p;
}
