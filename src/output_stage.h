#pragma once
#include <cstddef>
#include "gain_ramp.h"
#include "svf_setup.h"

// An engine's filter over one side of its output, a block in place, after
// fade.Begin().
void FilterBlock(TptSvf& filter, const FilterFade& fade, float* x, size_t n);

// The end of a stereo engine's channel, a block at a time: Gain into the
// soft limiter, the Mixer's meter, then Level x Pan and the two sends. Every
// engine shares this one copy.
struct OutputStage
{
    float *out_l, *out_r; // in place
    float *reverb_l, *reverb_r, *delay_l, *delay_r;
    float  reverb_send, delay_send;
    float  sample_rate;

    // level and clip_hold are the engine's meter: the peak going into the
    // limiter (instant up, falling over ~300 ms) and how long to show it
    // clipping. Returns the block's output peak.
    float Run(size_t n, OutputRamps& ramps, float& level, float& clip_hold) const;
};
