#pragma once
#include <cmath>

// The JP-8000's knob laws for the Supersaw, as curves through points of its
// measured responses (knob 0..127 -> value), straight lines between them in
// log terms. The measurements are of the JP-8000's own firmware running in
// the JE-8086 emulator, as published by the JT-80x0 project; only a few of
// its points are used here, as facts about the instrument.
namespace JpLaws
{
struct Point
{
    float knob, value;
};

// Envelope time constant, seconds: 1 ms to 15 s, with the JP's own jumps
// (3 ms to 12.5 ms at knob 10, 3 s to 7.85 s at 117).
constexpr Point kEnvTau[] = {
    {0, 0.001f},   {8, 0.003f},   {9, 0.003f},   {10, 0.0125f}, {16, 0.0196f}, {24, 0.0337f},  {32, 0.0578f},
    {40, 0.0915f}, {48, 0.146f},  {56, 0.233f},  {64, 0.3143f}, {72, 0.424f},  {80, 0.5791f},  {88, 0.791f},
    {96, 1.2011f}, {104, 1.73f},  {112, 2.61f},  {116, 2.98f},  {117, 7.85f},  {120, 8.68f},   {127, 15.1f}};

// LFO 1 rate, Hz: 0.05 to 25 Hz.
constexpr Point kLfoHz[] = {
    {0, 0.0488f},   {8, 0.0808f},  {16, 0.1373f},  {24, 0.2318f},  {32, 0.3889f},  {40, 0.6557f},
    {48, 1.104f},   {56, 1.8561f}, {64, 3.2258f},  {72, 4.1822f},  {80, 5.4247f},  {88, 7.0373f},
    {96, 9.0845f},  {104, 11.756f}, {112, 15.363f}, {120, 19.972f}, {127, 25.15f}};

// The JP's attack charges towards 1.25 and stops at 1: from its time
// constant, the time to full is tau x ln(1.25 / 0.25).
constexpr float kAttackTarget   = 1.25f;
constexpr float kAttackPerTau   = 1.6094379f;
// DaisySP's Adsr shape that aims its attack at 1.25 (9x^10 + 0.3x + 1.01).
constexpr float kDaisyAttackShape = 0.605f;

template <int N>
inline float Value(const Point (&pts)[N], float v01)
{
    const float x = (v01 < 0.f ? 0.f : (v01 > 1.f ? 1.f : v01)) * 127.f;
    int         i = 0;
    while(i < N - 2 && x > pts[i + 1].knob)
        i++;
    const float t = (x - pts[i].knob) / (pts[i + 1].knob - pts[i].knob);
    return pts[i].value * powf(pts[i + 1].value / pts[i].value, t);
}

// The knob (0..1) for a value; the lowest such knob where the curve is flat.
template <int N>
inline float Knob(const Point (&pts)[N], float value)
{
    if(value <= pts[0].value)
        return 0.f;
    if(value >= pts[N - 1].value)
        return 1.f;
    int i = 0;
    while(i < N - 2 && value > pts[i + 1].value)
        i++;
    const float a = pts[i].value, b = pts[i + 1].value;
    const float t = b > a ? logf(value / a) / logf(b / a) : 0.f;
    return (pts[i].knob + t * (pts[i + 1].knob - pts[i].knob)) * (1.f / 127.f);
}
} // namespace JpLaws
