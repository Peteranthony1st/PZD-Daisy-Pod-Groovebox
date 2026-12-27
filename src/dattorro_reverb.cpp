#include "dattorro_reverb.h"
#include "itcm.h"
#include <cstring>

// Real delay lengths and tap offsets below are el-visio/dattorro-verb's own
// tuned magic numbers (verb.c's initialize()), kept byte-for-byte -- only
// the storage (double->float, malloc->static array) changed. See
// dattorro_reverb.h's own top-of-file comment for the full story.

namespace
{
constexpr float kPreDelayLen       = 4800.f;
constexpr float kInDiffusion0Len   = 142.f;
constexpr float kInDiffusion1Len   = 107.f;
constexpr float kInDiffusion2Len   = 379.f;
constexpr float kInDiffusion3Len   = 277.f;
constexpr float kDecayDiffusion1Len = 672.f; // half 0; half 1 uses 908 (see Init)
constexpr float kDecayDiffusion1Len1 = 908.f;
constexpr float kPreDamping0Len = 4453.f;
constexpr float kPreDamping1Len = 4217.f;
constexpr float kDecayDiffusion2Len0 = 1800.f;
constexpr float kDecayDiffusion2Len1 = 2656.f;
constexpr float kPostDamping0Len = 3720.f;
constexpr float kPostDamping1Len = 3163.f;

enum Tap
{
    kTapMain = 0,
    kTapOut1 = 1,
    kTapOut2 = 2,
    kTapOut3 = 3,
};
} // namespace

void DattorroReverb::SetTapDelay(DelayBuffer& db, int tap, uint16_t delay_samples)
{
    db.read_offset_[tap] = (uint16_t)(db.mask_ + 1 - delay_samples);
}

void DattorroReverb::InitDelayBuffer(DelayBuffer& db, float* storage, uint16_t capacity,
                                      uint16_t initial_delay_samples)
{
    db.buf_  = storage;
    db.mask_ = (uint16_t)(capacity - 1);
    for(int tap = 0; tap < kMaxTaps; tap++)
        db.read_offset_[tap] = 0;
    SetTapDelay(db, kTapMain, initial_delay_samples);
}

// These five are the actual per-sample tank math -- Process() (ITCM) calls
// them roughly 28 times every sample (ProcessAllPass alone calls
// ReadDelay+WriteDelay internally), unconditionally, every time the reverb
// runs at all. Standalone, non-inlined functions (confirmed in the link
// map), so this was a real miss left over from the earlier SRAM-buffer
// move -- that fixed where the DATA lives, not where this CODE runs from.
// See itcm.h's own comment.
DSY_ITCM_TEXT
float DattorroReverb::ProcessDelay(DelayBuffer& db, uint16_t t, float in)
{
    db.buf_[t & db.mask_] = in;
    return db.buf_[(uint16_t)(t + db.read_offset_[kTapMain]) & db.mask_];
}

DSY_ITCM_TEXT
void DattorroReverb::WriteDelay(DelayBuffer& db, uint16_t t, float in)
{
    db.buf_[t & db.mask_] = in;
}

DSY_ITCM_TEXT
float DattorroReverb::ReadDelay(const DelayBuffer& db, int tap, uint16_t t)
{
    return db.buf_[(uint16_t)(t + db.read_offset_[tap]) & db.mask_];
}

DSY_ITCM_TEXT
float DattorroReverb::ProcessAllPass(DelayBuffer& db, uint16_t t, float gain, float in)
{
    float delayed = ReadDelay(db, kTapMain, t);
    float fed     = in + delayed * -gain;
    WriteDelay(db, t, fed);
    return delayed + fed * gain;
}

// ProcessAllPass() with its delay lengthened by extra_delay samples,
// fractional, read by linear interpolation -- the decay diffusion 1
// modulation (see Process()).
DSY_ITCM_TEXT
float DattorroReverb::ProcessAllPassMod(DelayBuffer& db, uint16_t t, float gain, float in,
                                         float extra_delay)
{
    int      whole = (int)extra_delay;
    float    frac  = extra_delay - (float)whole;
    uint16_t idx   = (uint16_t)(t + db.read_offset_[kTapMain] - whole);
    float    a     = db.buf_[idx & db.mask_];
    float    b     = db.buf_[(uint16_t)(idx - 1) & db.mask_];
    float delayed  = a + (b - a) * frac;
    float fed      = in + delayed * -gain;
    WriteDelay(db, t, fed);
    return delayed + fed * gain;
}

DSY_ITCM_TEXT
float DattorroReverb::ProcessLowPass(float& state, float freq, float in)
{
    state += (in - state) * freq;
    return state;
}

void DattorroReverb::Init(float /*sample_rate*/, DattorroReverbStorage& storage)
{
    // Hardcoded for 48kHz, see this class's own header comment.
    memset(storage.pre_delay_storage_, 0, sizeof(storage.pre_delay_storage_));
    memset(storage.in_diffusion0_storage_, 0, sizeof(storage.in_diffusion0_storage_));
    memset(storage.in_diffusion1_storage_, 0, sizeof(storage.in_diffusion1_storage_));
    memset(storage.in_diffusion2_storage_, 0, sizeof(storage.in_diffusion2_storage_));
    memset(storage.in_diffusion3_storage_, 0, sizeof(storage.in_diffusion3_storage_));
    memset(storage.decay_diffusion1_storage0_, 0, sizeof(storage.decay_diffusion1_storage0_));
    memset(storage.decay_diffusion1_storage1_, 0, sizeof(storage.decay_diffusion1_storage1_));
    memset(storage.pre_damping_storage0_, 0, sizeof(storage.pre_damping_storage0_));
    memset(storage.pre_damping_storage1_, 0, sizeof(storage.pre_damping_storage1_));
    memset(storage.decay_diffusion2_storage0_, 0, sizeof(storage.decay_diffusion2_storage0_));
    memset(storage.decay_diffusion2_storage1_, 0, sizeof(storage.decay_diffusion2_storage1_));
    memset(storage.post_damping_storage0_, 0, sizeof(storage.post_damping_storage0_));
    memset(storage.post_damping_storage1_, 0, sizeof(storage.post_damping_storage1_));

    InitDelayBuffer(pre_delay_, storage.pre_delay_storage_, kPreDelayCapacity,
                     (uint16_t)kPreDelayLen);

    InitDelayBuffer(in_diffusion_[0], storage.in_diffusion0_storage_, kInDiffusion0Capacity,
                     (uint16_t)kInDiffusion0Len);
    InitDelayBuffer(in_diffusion_[1], storage.in_diffusion1_storage_, kInDiffusion1Capacity,
                     (uint16_t)kInDiffusion1Len);
    InitDelayBuffer(in_diffusion_[2], storage.in_diffusion2_storage_, kInDiffusion2Capacity,
                     (uint16_t)kInDiffusion2Len);
    InitDelayBuffer(in_diffusion_[3], storage.in_diffusion3_storage_, kInDiffusion3Capacity,
                     (uint16_t)kInDiffusion3Len);

    InitDelayBuffer(decay_diffusion1_[0], storage.decay_diffusion1_storage0_,
                     kDecayDiffusion1Capacity, (uint16_t)kDecayDiffusion1Len);
    InitDelayBuffer(decay_diffusion1_[1], storage.decay_diffusion1_storage1_,
                     kDecayDiffusion1Capacity, (uint16_t)kDecayDiffusion1Len1);

    InitDelayBuffer(pre_damping_[0], storage.pre_damping_storage0_, kPreDampingCapacity,
                     (uint16_t)kPreDamping0Len);
    SetTapDelay(pre_damping_[0], kTapOut1, 353);
    SetTapDelay(pre_damping_[0], kTapOut2, 3627);
    SetTapDelay(pre_damping_[0], kTapOut3, 1990);

    InitDelayBuffer(pre_damping_[1], storage.pre_damping_storage1_, kPreDampingCapacity,
                     (uint16_t)kPreDamping1Len);
    SetTapDelay(pre_damping_[1], kTapOut1, 266);
    SetTapDelay(pre_damping_[1], kTapOut2, 2974);
    SetTapDelay(pre_damping_[1], kTapOut3, 2111);

    InitDelayBuffer(decay_diffusion2_[0], storage.decay_diffusion2_storage0_,
                     kDecayDiffusion2Capacity0, (uint16_t)kDecayDiffusion2Len0);
    SetTapDelay(decay_diffusion2_[0], kTapOut1, 187);
    SetTapDelay(decay_diffusion2_[0], kTapOut2, 1228);

    InitDelayBuffer(decay_diffusion2_[1], storage.decay_diffusion2_storage1_,
                     kDecayDiffusion2Capacity1, (uint16_t)kDecayDiffusion2Len1);
    SetTapDelay(decay_diffusion2_[1], kTapOut1, 335);
    SetTapDelay(decay_diffusion2_[1], kTapOut2, 1913);

    InitDelayBuffer(post_damping_[0], storage.post_damping_storage0_, kPostDampingCapacity,
                     (uint16_t)kPostDamping0Len);
    SetTapDelay(post_damping_[0], kTapOut1, 1066);
    SetTapDelay(post_damping_[0], kTapOut2, 2673);

    InitDelayBuffer(post_damping_[1], storage.post_damping_storage1_, kPostDampingCapacity,
                     (uint16_t)kPostDamping1Len);
    SetTapDelay(post_damping_[1], kTapOut1, 121);
    SetTapDelay(post_damping_[1], kTapOut2, 1996);

    pre_filter_state_ = 0.f;
    damping_state_[0] = 0.f;
    damping_state_[1] = 0.f;
    t_                = 0;

    // Same default values as the original library's own initialize()
    // (verb.c lines 226-232) -- set via the real setters, not just member
    // initializers, so derived fields like decay_diffusion2_amount_ come
    // out consistent with SetDecay01()'s own clamp logic.
    SetPreDelay01(0.1f);
    pre_now_ = pre_target_;
    SetTapDelay(pre_delay_, kTapMain, (uint16_t)pre_target_);
    SetPreFilter01(0.85f);
    SetInputDiffusion1_01(0.75f);
    SetInputDiffusion2_01(0.625f);
    SetDecay01(0.75f);
    SetDecayDiffusion01(0.70f);
    SetDamping01(0.05f); // -> damping_amount_ = 0.95, matching the original's default
}

// Decay diffusion 2 follows Decay, within limits.
static float DecayDiffusion2(float decay)
{
    const float d = decay + 0.15f;
    return d < 0.25f ? 0.25f : (d > 0.50f ? 0.50f : d);
}

void DattorroReverb::SetDecay01(float v01)
{
    decay_amount_.Snap(v01);
    decay_diffusion2_amount_.Snap(DecayDiffusion2(v01));
}

void DattorroReverb::GlideDecay01(float v01)
{
    decay_amount_.Begin(v01);
    decay_diffusion2_amount_.Begin(DecayDiffusion2(v01));
}

void DattorroReverb::SetDamping01(float v01)
{
    // Inverted -- see this setter's own doc comment in dattorro_reverb.h.
    damping_amount_ = 1.f - v01;
}

void DattorroReverb::SetPreDelay01(float v01)
{
    pre_target_ = (float)(uint16_t)(v01 * (float)kMaxPreDelaySamples);
}

void DattorroReverb::SetPreFilter01(float v01)
{
    pre_filter_amount_ = v01;
}

void DattorroReverb::SetInputDiffusion1_01(float v01)
{
    input_diffusion1_amount_ = v01;
}

void DattorroReverb::SetInputDiffusion2_01(float v01)
{
    input_diffusion2_amount_ = v01;
}

void DattorroReverb::SetDecayDiffusion01(float v01)
{
    decay_diffusion1_amount_ = v01;
}

// Runs once per sample, unconditionally, whenever reverb isn't bypassed
// (see main.cpp's reverb_bypassed) -- the one function in the real-time
// call graph that hadn't already been moved to ITCM (DexedSynth's own
// RenderQuantum()/Process() already are; see itcm.h's own doc comment
// for the general policy).
DSY_ITCM_TEXT
void DattorroReverb::Process(float in1, float in2, float* out1, float* out2)
{
    // Mono-sum into the tank -- see this class's own header comment on why.
    float in = (in1 + in2) * 0.5f;

    // Decay diffusion 1's modulation: its delay sweeps 0..16 samples longer
    // and back as a triangle every 65536 samples (~1.4 s), same depth and
    // rate as the original (verb.c's own process()). The original moved it
    // in whole-sample jumps every 2048 samples -- each jump a small step in
    // the waveform, heard as a faint crackle under held notes -- so here it
    // moves continuously and is read with interpolation instead.
    float mod = (t_ & 0x8000u) == 0 ? (float)t_ * (1.f / 2048.f)
                                    : (float)(65536u - t_) * (1.f / 2048.f);

    float x;
    if(pre_now_ == pre_target_)
        x = ProcessDelay(pre_delay_, t_, in);
    else
    {
        // On its way to a new setting: half a sample per sample, read
        // between samples, so turning it bends the reverb instead of
        // clicking.
        const float left = pre_target_ - pre_now_;
        pre_now_ += left > 0.5f ? 0.5f : left < -0.5f ? -0.5f : left;
        const uint16_t whole = (uint16_t)pre_now_;
        SetTapDelay(pre_delay_, kTapMain, whole);
        const float a = ProcessDelay(pre_delay_, t_, in);
        const float b = pre_delay_.buf_[(uint16_t)(t_ + pre_delay_.read_offset_[kTapMain] - 1)
                                        & pre_delay_.mask_];
        x = a + (b - a) * (pre_now_ - (float)whole);
    }
    x       = ProcessLowPass(pre_filter_state_, pre_filter_amount_, x);

    x = ProcessAllPass(in_diffusion_[0], t_, input_diffusion1_amount_, x);
    x = ProcessAllPass(in_diffusion_[1], t_, input_diffusion1_amount_, x);
    x = ProcessAllPass(in_diffusion_[2], t_, input_diffusion2_amount_, x);
    x = ProcessAllPass(in_diffusion_[3], t_, input_diffusion2_amount_, x);

    const float decay = decay_amount_.Next();
    const float dd2   = decay_diffusion2_amount_.Next();
    for(int i = 0; i < 2; i++)
    {
        int   other = 1 - i;
        float x1    = x + ReadDelay(post_damping_[other], kTapMain, t_) * decay;
        x1          = ProcessAllPassMod(decay_diffusion1_[i], t_, -decay_diffusion1_amount_, x1,
                                             mod);
        x1          = ProcessDelay(pre_damping_[i], t_, x1);
        x1          = ProcessLowPass(damping_state_[i], damping_amount_, x1);
        x1 *= decay;
        x1 = ProcessAllPass(decay_diffusion2_[i], t_, dd2, x1);
        WriteDelay(post_damping_[i], t_, x1);
    }

    // The original library increments its own `t` before the caller reads
    // getLeft()/getRight() (they're separate public calls, made only after
    // DattorroVerb_process() has already done `v->t++`) -- so its output
    // taps are always read one position ahead of the t used for this same
    // cycle's tank update. Matched here exactly: increment first, then
    // read, rather than reading with the pre-increment t_.
    t_++;

    *out1 = ReadDelay(pre_damping_[1], kTapOut1, t_)
            + ReadDelay(pre_damping_[1], kTapOut2, t_)
            - ReadDelay(decay_diffusion2_[1], kTapOut2, t_)
            + ReadDelay(post_damping_[1], kTapOut2, t_)
            - ReadDelay(pre_damping_[0], kTapOut3, t_)
            - ReadDelay(decay_diffusion2_[0], kTapOut1, t_)
            + ReadDelay(post_damping_[0], kTapOut1, t_);

    *out2 = ReadDelay(pre_damping_[0], kTapOut1, t_)
            + ReadDelay(pre_damping_[0], kTapOut2, t_)
            - ReadDelay(decay_diffusion2_[0], kTapOut2, t_)
            + ReadDelay(post_damping_[0], kTapOut2, t_)
            - ReadDelay(pre_damping_[1], kTapOut3, t_)
            - ReadDelay(decay_diffusion2_[1], kTapOut1, t_)
            + ReadDelay(post_damping_[1], kTapOut1, t_);
}
