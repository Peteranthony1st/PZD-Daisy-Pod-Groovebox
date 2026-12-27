#include "gain_ramp.h"
#include "itcm.h"

DSY_ITCM_TEXT __attribute__((noinline))
void GainRamp::Begin(float target)
{
    const float d = target - now;
    if(d < 1e-5f && d > -1e-5f)
        Snap(target);
    else
        step = d * (1.f / 480.f);
}

DSY_ITCM_TEXT __attribute__((noinline))
void OutputRamps::Begin(float drive_to, float l_to, float r_to)
{
    drive.Begin(drive_to);
    l.Begin(l_to);
    r.Begin(r_to);
}

DSY_ITCM_TEXT __attribute__((noinline))
void OutputRamps::Snap(float drive_to, float l_to, float r_to)
{
    drive.Snap(drive_to);
    l.Snap(l_to);
    r.Snap(r_to);
}
