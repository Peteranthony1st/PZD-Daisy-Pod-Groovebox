#include "envelope.h"
#include "itcm.h"
#include <math.h>

namespace
{
constexpr float kAttackTarget = 1.01f; // the attack aims just past full
constexpr float kEndTarget    = -0.01f; // and the release just past silence
} // namespace

void Envelope::Init(float sample_rate)
{
    *this        = Envelope();
    sample_rate_ = (int)sample_rate;
    SetAttackTime(0.1f);
    SetDecayTime(0.1f);
    SetReleaseTime(0.1f);
}

void Envelope::SetAttackTime(float s)
{
    if(s == attack_s_)
        return;
    attack_s_ = s;
    // Reaches full in s seconds.
    attack_c_ = s > 0.f ? 1.f - expf(logf(1.f - 1.f / kAttackTarget) / (s * sample_rate_)) : 1.f;
}

// s is the time constant (to 1/e of the way).
float Envelope::Coef(float s) const
{
    return s > 0.f ? 1.f - expf(-1.f / (s * sample_rate_)) : 1.f;
}

void Envelope::SetDecayTime(float s)
{
    if(s != decay_s_)
    {
        decay_s_ = s;
        decay_c_ = Coef(s);
    }
}

void Envelope::SetReleaseTime(float s)
{
    if(s != release_s_)
    {
        release_s_ = s;
        release_c_ = Coef(s);
    }
}

DSY_ITCM_TEXT __attribute__((noinline))
size_t Envelope::Render(float* out, size_t n, bool gate)
{
    if(gate != gate_)
    {
        gate_ = gate;
        mode_ = gate ? kAttack : kRelease;
    }
    size_t i = 0;
    float  x = level_;
    if(mode_ == kAttack)
    {
        const float c = attack_c_;
        while(i < n)
        {
            x += c * (kAttackTarget - x);
            if(x > 1.f)
            {
                x        = 1.f;
                mode_    = kDecay;
                out[i++] = x;
                break;
            }
            out[i++] = x;
        }
    }
    if(mode_ == kDecay || mode_ == kRelease)
    {
        const float c  = mode_ == kDecay ? decay_c_ : release_c_;
        const float to = mode_ == kDecay ? sustain_ : kEndTarget;
        while(i < n)
        {
            const float next = x + c * (to - x);
            if(next < 0.f)
            {
                x     = 0.f;
                mode_ = kIdle;
                break;
            }
            if(next == x)
            {
                // Arrived (a held note at its sustain level): it stays.
                while(i < n)
                    out[i++] = x;
                break;
            }
            x        = next;
            out[i++] = x;
        }
    }
    level_              = x;
    const size_t alive  = mode_ == kIdle ? i : n;
    while(i < n)
        out[i++] = 0.f;
    return alive;
}
