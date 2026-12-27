#include "output_stage.h"
#include "itcm.h"

namespace
{
constexpr float kClipThreshold       = 1.f;
constexpr float kClipHoldSeconds     = 0.5f;
constexpr float kMeterReleaseSeconds = 0.3f;

inline float Max(float a, float b)
{
    return a > b ? a : b;
}
inline float Abs(float x)
{
    return __builtin_fabsf(x);
}
inline float Clamp(float x, float m)
{
    x = x < m ? x : m;
    return x > -m ? x : -m;
}

inline void AddSend(const float* __restrict in, float* __restrict bus, float g, size_t n)
{
    for(size_t i = 0; i < n; i++)
        bus[i] += in[i] * g;
}
// FilterBlock() for one kind of output, the filter's state in registers.
template <int kOut>
inline void FilterLoop(TptSvf& filter, float* x, size_t n)
{
    TptSvf f = filter;
    for(size_t i = 0; i < n; i++)
    {
        f.Process(x[i]);
        x[i] = kOut == 0 ? f.Low() : (kOut == 1 ? f.High() : f.Band());
    }
    filter = f;
}
// The same while its type changes; in flash, it's rare.
__attribute__((noinline)) void FadeBlock(TptSvf& filter, const FilterFade& fade, float* x, size_t n)
{
    TptSvf f = filter;
    float  g = fade.gain;
    for(size_t i = 0; i < n; i++)
    {
        g += 1.f / (float)FilterFade::kSamples;
        f.Process(x[i]);
        x[i] = fade.Mix(f, x[i], g);
    }
    filter = f;
}
} // namespace

DSY_ITCM_TEXT __attribute__((noinline))
void FilterBlock(TptSvf& filter, const FilterFade& fade, float* x, size_t n)
{
    if(fade.fading)
        return FadeBlock(filter, fade, x, n);
    switch(fade.to)
    {
        case FilterMode::LowPass: FilterLoop<0>(filter, x, n); break;
        case FilterMode::HighPass: FilterLoop<1>(filter, x, n); break;
        case FilterMode::BandPass: FilterLoop<2>(filter, x, n); break;
        default: break;
    }
}

DSY_ITCM_TEXT __attribute__((noinline))
float OutputStage::Run(size_t n, OutputRamps& ramps, float& level, float& clip_hold) const
{
    float* __restrict l = out_l;
    float* __restrict r = out_r;
    float dr = ramps.drive.now, gl = ramps.l.now, gr = ramps.r.now;
    const float ddr = ramps.drive.step, dgl = ramps.l.step, dgr = ramps.r.step;
    float       pre = 0.f, peak = 0.f;
    for(size_t i = 0; i < n; i++)
    {
        dr += ddr;
        gl += dgl;
        gr += dgr;
        float a = l[i] * dr, b = r[i] * dr;
        pre = Max(pre, Max(Abs(a), Abs(b)));
        // FastTanh() (fast_math.h) on both sides at once, sharing the one
        // divide: each is times the other's denominator over the product.
        a = Clamp(a, 4.97f);
        b = Clamp(b, 4.97f);
        const float a2 = a * a, b2 = b * b;
        const float na = a * (135135.f + a2 * (17325.f + a2 * (378.f + a2)));
        const float nb = b * (135135.f + b2 * (17325.f + b2 * (378.f + b2)));
        const float da = 135135.f + a2 * (62370.f + a2 * (3150.f + a2 * 28.f));
        const float db = 135135.f + b2 * (62370.f + b2 * (3150.f + b2 * 28.f));
        const float q  = 1.f / (da * db);
        const float ol = na * db * q * gl;
        const float o2 = nb * da * q * gr;
        peak           = Max(peak, Max(Abs(ol), Abs(o2)));
        l[i]           = ol;
        r[i]           = o2;
    }
    ramps.drive.now = dr;
    ramps.l.now     = gl;
    ramps.r.now     = gr;

    const float seconds = (float)n / sample_rate;
    level               = Max(pre, level - level * seconds * (1.f / kMeterReleaseSeconds));
    if(pre >= kClipThreshold)
        clip_hold = kClipHoldSeconds;
    else if(clip_hold > 0.f)
        clip_hold -= seconds;

    if(reverb_send > 0.f)
    {
        AddSend(l, reverb_l, reverb_send, n);
        AddSend(r, reverb_r, reverb_send, n);
    }
    if(delay_send > 0.f)
    {
        AddSend(l, delay_l, delay_send, n);
        AddSend(r, delay_r, delay_send, n);
    }
    return peak;
}
