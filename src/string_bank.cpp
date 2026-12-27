#include "string_bank.h"
#include "itcm.h"

DSY_ITCM_TEXT __attribute__((noinline))
void StringBank::Recalc()
{
    dirty_ = false;
    // Very high notes play an octave (or two) down, a register up.
    float f     = ratio_ * 8.f;
    int   shift = 0;
    while(f > 0.5f)
    {
        shift += 2;
        f *= 0.5f;
    }
    freq_     = f;
    inv_freq_ = f > 0.f ? 1.f / f : 0.f;
    float r[kNumRegs] = {};
    for(int i = 0; i + shift < kNumRegs; i++)
        r[i + shift] = regs_[i];
    const float g8 = (r[0] + 2.f * r[1]) * gain_;
    const float g4 = (r[2] - r[1] + 2.f * r[3]) * gain_;
    const float g2 = (r[4] - r[3] + 2.f * r[5]) * gain_;
    const float g1 = (r[6] - r[5]) * gain_;
    slope_         = g8 * 0.125f + g4 * 0.25f + g2 * 0.5f + g1;
    for(int s = 0; s <= 8; s++)
    {
        step_[s] = -g1 - ((s & 1) == 0 ? g2 : 0.f) - ((s & 3) == 0 ? g4 : 0.f)
                   - (s == 8 ? g8 : 0.f);
        if(s < 8)
            level_[s] = -(g8 * 0.5f + ((float)(s & 4) + 2.f) * g4 * 0.25f
                          + ((float)(s & 6) + 1.f) * g2 * 0.5f + ((float)s + 0.5f) * g1);
    }
}
