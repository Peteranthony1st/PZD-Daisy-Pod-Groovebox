#include "editor.h"
#ifdef CRASH_CATCH
#include "crash_catch.h"
#endif
#include <cstdio>
#include <cstring>
#include <cmath>
#include "supersaw_synth.h"
#include "dexed_synth.h"
#include "granular_engine.h"
#include "ensemble_synth.h"
#include "sample_synth.h"
#include "ui.h"
#include "arpeggiator.h"
#include "duck.h"
#include "tempo_clock.h"
#include "audio_engine.h"
#include "sequencer.h"
#include "usb_device.h"

namespace
{
// --- How the Pod shows values (as ui_supersaw.cpp's pages do) -------------

void Pct(float v01, char* out, size_t n)
{
    snprintf(out, n, "%d%%", (int)(v01 * 100.f + 0.5f));
}

// A bipolar knob (0.5 = none) as "+45%" / "-20%" / "0%".
void BiPct(float v01, char* out, size_t n)
{
    const int p = (int)((v01 * 2.f - 1.f) * 100.f + (v01 >= 0.5f ? 0.5f : -0.5f));
    if(p == 0)
        snprintf(out, n, "0%%");
    else
        snprintf(out, n, "%+d%%", p);
}

// Seconds, to the hundredth (this printf has no float support).
void Secs(float s, char* out, size_t n)
{
    const int cs = (int)(s * 100.f + 0.5f);
    snprintf(out, n, "%d.%02ds", cs / 100, cs % 100);
}

// Gain01 is 0 to +12 dB, as every engine's (see ui.cpp's FormatGainDb()).
void GainDb(float gain01, char* out, size_t n)
{
    const int t = (int)(gain01 * 120.4f + 0.5f);
    snprintf(out, n, "+%d.%ddB", t / 10, t % 10);
}

void Hz(float hz, char* out, size_t n)
{
    if(hz < 10.f)
        snprintf(out, n, "%d.%02dHz", (int)hz, (int)(hz * 100.f) % 100);
    else
        snprintf(out, n, "%dHz", (int)(hz + 0.5f));
}

// --- The settings ----------------------------------------------------------

enum Kind : uint8_t
{
    kLevel,  // 0..1
    kNumber, // lo..hi
    kChoice, // lo..hi, named
    kSwitch, // off/on, named
};

using S = SupersawSynth;
using D = DexedSynth;

// A setting of some engine (the void*), arg telling rows that share
// functions apart (a Dexed patch byte, say).
struct Setting
{
    const char* page;
    const char* name;
    Kind        kind;
    int         lo, hi;  // a number's, choice's or switch's values
    const char* choices; // "A|B|C"
    int         arg;
    float (*get)(void*, int); // a level's 0..1, else the value
    void (*set)(void*, int, float);
    void (*show)(void*, int, char*, size_t);
};

#define GET(expr) [](void* p, int a) -> float { S* s = (S*)p; (void)a; return (float)(expr); }
#define SET(stmt) [](void* p, int a, float v) { S* s = (S*)p; (void)a; stmt; }
#define SHOW(stmt) [](void* p, int a, char* o, size_t n) { S* s = (S*)p; (void)a; stmt; }

constexpr Setting kSupersaw[] = {
    {"SuperSaw", "Detune", kLevel, 0, 0, "", 0, GET(s->GetDetune01()), SET(s->SetDetune01(v)),
     SHOW(Pct(s->GetDetune01(), o, n))},
    {"SuperSaw", "Mix", kLevel, 0, 0, "", 0, GET(s->GetMix01()), SET(s->SetMix01(v)),
     SHOW(Pct(s->GetMix01(), o, n))},

    {"Osc2", "Wave", kChoice, 0, 2, "Saw|Square|Tri", 0, GET((int)s->GetOsc2Wave()),
     SET(s->SetOsc2Wave((S::Osc2Wave)(int)v)), SHOW(snprintf(o, n, "%s", "")) },
    {"Osc2", "Coarse", kNumber, -24, 24, "", 0, GET(s->GetOsc2Coarse()), SET(s->SetOsc2Coarse((int)v)),
     SHOW(snprintf(o, n, "%+dst", s->GetOsc2Coarse()))},
    {"Osc2", "Fine", kNumber, -50, 50, "", 0, GET((int)(s->GetOsc2Fine() + (s->GetOsc2Fine() >= 0 ? 0.5f : -0.5f))),
     SET(s->SetOsc2Fine(v)), SHOW(snprintf(o, n, "%+dct", (int)(s->GetOsc2Fine() + (s->GetOsc2Fine() >= 0 ? 0.5f : -0.5f))))},

    {"Balance", "Balance", kLevel, 0, 0, "", 0, GET(s->GetBalance01()), SET(s->SetBalance01(v)),
     SHOW(Pct(s->GetBalance01(), o, n))},

    {"Filter", "Type", kChoice, 0, 2, "LPF|HPF|BPF", 0, GET((int)s->GetFilterType()),
     SET(s->SetFilterType((S::FilterType)(int)v)), SHOW(snprintf(o, n, "%s", ""))},
    {"Filter", "Slope", kSwitch, 0, 1, "12dB|24dB", 0, GET(s->GetFilter24dB() ? 1 : 0),
     SET(s->SetFilter24dB(v > 0.5f)), SHOW(snprintf(o, n, "%s", ""))},
    {"Filter", "Cutoff", kLevel, 0, 0, "", 0, GET(s->GetCutoff01()), SET(s->SetCutoff01(v)),
     SHOW(Pct(s->GetCutoff01(), o, n))},
    {"Filter", "Resonance", kLevel, 0, 0, "", 0, GET(s->GetResonance01()), SET(s->SetResonance01(v)),
     SHOW(Pct(s->GetResonance01(), o, n))},

    {"FltEnv", "Attack", kLevel, 0, 0, "", 0, GET(s->GetAttack01(S::kFilterEnv)),
     SET(s->SetAttack01(S::kFilterEnv, v)), SHOW(Secs(S::AttackSeconds(s->GetAttack01(S::kFilterEnv)), o, n))},
    {"FltEnv", "Decay", kLevel, 0, 0, "", 0, GET(s->GetDecay01(S::kFilterEnv)),
     SET(s->SetDecay01(S::kFilterEnv, v)), SHOW(Secs(S::EnvSeconds(s->GetDecay01(S::kFilterEnv)), o, n))},
    {"FltEnv", "Sustain", kLevel, 0, 0, "", 0, GET(s->GetSustain01(S::kFilterEnv)),
     SET(s->SetSustain01(S::kFilterEnv, v)), SHOW(Pct(s->GetSustain01(S::kFilterEnv), o, n))},
    {"FltEnv", "Release", kLevel, 0, 0, "", 0, GET(s->GetRelease01(S::kFilterEnv)),
     SET(s->SetRelease01(S::kFilterEnv, v)), SHOW(Secs(S::EnvSeconds(s->GetRelease01(S::kFilterEnv)), o, n))},

    {"FltMod", "Env depth", kLevel, 0, 0, "", 0, GET(s->GetFilterEnvDepth01()), SET(s->SetFilterEnvDepth01(v)),
     SHOW(BiPct(s->GetFilterEnvDepth01(), o, n))},
    {"FltMod", "Key follow", kLevel, 0, 0, "", 0, GET(s->GetKeyFollow01()), SET(s->SetKeyFollow01(v)),
     SHOW(Pct(s->GetKeyFollow01(), o, n))},

    {"AmpEnv", "Attack", kLevel, 0, 0, "", 0, GET(s->GetAttack01(S::kAmpEnv)),
     SET(s->SetAttack01(S::kAmpEnv, v)), SHOW(Secs(S::AttackSeconds(s->GetAttack01(S::kAmpEnv)), o, n))},
    {"AmpEnv", "Decay", kLevel, 0, 0, "", 0, GET(s->GetDecay01(S::kAmpEnv)),
     SET(s->SetDecay01(S::kAmpEnv, v)), SHOW(Secs(S::EnvSeconds(s->GetDecay01(S::kAmpEnv)), o, n))},
    {"AmpEnv", "Sustain", kLevel, 0, 0, "", 0, GET(s->GetSustain01(S::kAmpEnv)),
     SET(s->SetSustain01(S::kAmpEnv, v)), SHOW(Pct(s->GetSustain01(S::kAmpEnv), o, n))},
    {"AmpEnv", "Release", kLevel, 0, 0, "", 0, GET(s->GetRelease01(S::kAmpEnv)),
     SET(s->SetRelease01(S::kAmpEnv, v)), SHOW(Secs(S::EnvSeconds(s->GetRelease01(S::kAmpEnv)), o, n))},

    {"LFO", "Wave", kChoice, 0, 3, "Tri|Saw|Square|S&H", 0, GET((int)s->GetLfoWave()),
     SET(s->SetLfoWave((S::LfoWave)(int)v)), SHOW(snprintf(o, n, "%s", ""))},
    {"LFO", "Rate", kLevel, 0, 0, "", 0, GET(s->GetLfoRate01()), SET(s->SetLfoRate01(v)),
     SHOW(Hz(s->GetLfoRateHz(), o, n))},
    {"LFO", "Sync", kSwitch, 0, 1, "Off|On", 0, GET(s->GetLfoSync() ? 1 : 0), SET(s->SetLfoSync(v > 0.5f)),
     SHOW(snprintf(o, n, "%s", ""))},
    {"LFO", "Synced rate", kNumber, 0, S::kNumSyncs - 1, "", 0, GET(s->GetLfoSyncIndex()),
     SET(s->SetLfoSyncIndex((int)v)), SHOW(snprintf(o, n, "%s", S::SyncName(s->GetLfoSyncIndex())))},
    {"LFO", "Fade", kLevel, 0, 0, "", 0, GET(s->GetLfoFade01()), SET(s->SetLfoFade01(v)),
     SHOW(Secs(s->Lfo().GetFadeSeconds(), o, n))},

    {"LFO depth", "Pitch", kLevel, 0, 0, "", 0, GET(s->GetLfoDepth01(S::kLfoPitch)),
     SET(s->SetLfoDepth01(S::kLfoPitch, v)), SHOW(BiPct(s->GetLfoDepth01(S::kLfoPitch), o, n))},
    {"LFO depth", "Filter", kLevel, 0, 0, "", 0, GET(s->GetLfoDepth01(S::kLfoFilter)),
     SET(s->SetLfoDepth01(S::kLfoFilter, v)), SHOW(BiPct(s->GetLfoDepth01(S::kLfoFilter), o, n))},
    {"LFO depth", "Amp", kLevel, 0, 0, "", 0, GET(s->GetLfoDepth01(S::kLfoAmp)),
     SET(s->SetLfoDepth01(S::kLfoAmp, v)), SHOW(BiPct(s->GetLfoDepth01(S::kLfoAmp), o, n))},

    {"Voice", "Mode", kChoice, 0, 2, "Poly|Mono|Legato", 0, GET((int)s->GetVoiceMode()),
     SET(s->SetVoiceMode((S::VoiceMode)(int)v)), SHOW(snprintf(o, n, "%s", ""))},
    {"Voice", "Portamento", kChoice, 0, 2, "Off|On|Chord", 0, GET((int)s->GetPorta()),
     SET(s->SetPorta((S::Porta)(int)v)), SHOW(snprintf(o, n, "%s", ""))},
    {"Voice", "Glide", kLevel, 0, 0, "", 0, GET(s->GetPortaTime01()), SET(s->SetPortaTime01(v)),
     SHOW(s->PortaTimeText(o, n))},
    {"Voice", "Glide mode", kSwitch, 0, 1, "Time|Rate", 0, GET(s->GetPortaRate() ? 1 : 0),
     SET(s->SetPortaRate(v > 0.5f)), SHOW(snprintf(o, n, "%s", ""))},
    {"Voice", "Voices", kNumber, 1, S::kMaxVoices, "", 0, GET(s->GetMaxVoices()), SET(s->SetMaxVoices((int)v)),
     SHOW(snprintf(o, n, "%d", s->GetMaxVoices()))},
    {"Voice", "Velocity", kLevel, 0, 0, "", 0, GET(s->GetVelSens01()), SET(s->SetVelSens01(v)),
     SHOW(s->GetVelSens01() > 0.f ? Pct(s->GetVelSens01(), o, n) : (void)snprintf(o, n, "Off"))},
    {"Voice", "Wheel", kChoice, 0, 3, "Off|Detune|Cutoff|Level", 0, GET((int)s->GetModWheelTarget()),
     SET(s->SetModWheelTarget((S::ModWheelTarget)(int)v)), SHOW(snprintf(o, n, "%s", ""))},

    {"Chorus", "Depth", kLevel, 0, 0, "", 0, GET(s->GetChorusDepth01()), SET(s->SetChorusDepth01(v)),
     SHOW(Pct(s->GetChorusDepth01(), o, n))},
    {"Chorus", "Rate", kLevel, 0, 0, "", 0, GET(s->GetChorusRate01()), SET(s->SetChorusRate01(v)),
     SHOW(Pct(s->GetChorusRate01(), o, n))},

    {"Mix", "Level", kLevel, 0, 0, "", 0, GET(s->GetOutputLevel01()), SET(s->SetOutputLevel01(v)),
     SHOW(Pct(s->GetOutputLevel01(), o, n))},
    {"Mix", "Gain", kLevel, 0, 0, "", 0, GET(s->GetGain01()), SET(s->SetGain01(v)),
     SHOW(GainDb(s->GetGain01(), o, n))},
};
#undef GET
#undef SET
#undef SHOW

// --- Dexed (both engines: one table) ----------------------------------------
// Most rows are one byte of the 156-byte DX7 voice (see dexed_synth.cpp's
// byte map), set as the Pod's pages set it: only when it changes, since
// each change updates the held voices. An operator's 21 bytes start at
// (6 - its number) * 21 -- the DX7 stores OP6 first.

const char* const kDx7Notes[12] = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
// Yamaha's naming, middle C (60) = C3, as the Pod's operator pages.
void YamahaNote(int midi, char* o, size_t n)
{
    snprintf(o, n, "%s%d", kDx7Notes[(midi < 0 ? 0 : midi) % 12], (midi < 0 ? 0 : midi) / 12 - 2);
}

float PbGet(void* p, int a)
{
    return (float)((D*)p)->GetPatchByte(a);
}
void PbSet(void* p, int a, float v)
{
    D*            d = (D*)p;
    const uint8_t b = (uint8_t)(v < 0.f ? 0 : (int)v);
    if(d->GetPatchByte(a) != b)
        d->SetPatchByte(a, b);
}
void PbShow(void* p, int a, char* o, size_t n)
{
    snprintf(o, n, "%d", ((D*)p)->GetPatchByte(a));
}
void NoText(void*, int, char* o, size_t n)
{
    snprintf(o, n, "%s", "");
}
// The frequency an operator plays (as its Frequency page shows it), on
// its Coarse row (a = base + 18).
void ShowFreq(D* d, int base, char* o, size_t n)
{
    const int  coarse = d->GetPatchByte(base + 18), fine = d->GetPatchByte(base + 19);
    if(d->GetPatchByte(base + 17))
    {
        const float hz = powf(10.f, (float)(coarse & 3)) * powf(10.f, (float)fine / 100.f);
        const int   t  = (int)(hz * 10.f + 0.5f);
        if(hz < 1000.f)
            snprintf(o, n, "%d.%dHz", t / 10, t % 10);
        else
            snprintf(o, n, "%dHz", (int)(hz + 0.5f));
        return;
    }
    const float ratio = (coarse == 0 ? 0.5f : (float)coarse) * (1.f + (float)fine / 100.f);
    const int   r     = (int)(ratio * 100.f + 0.5f);
    snprintf(o, n, "x%d.%02d", r / 100, r % 100);
}

#define DGET(expr) [](void* p, int a) -> float { D* d = (D*)p; (void)a; return (float)(expr); }
#define DSET(stmt) [](void* p, int a, float v) { D* d = (D*)p; (void)a; stmt; }
#define DSHOW(stmt) [](void* p, int a, char* o, size_t n) { D* d = (D*)p; (void)a; stmt; }
// A plain 0..hi patch byte.
#define PB(page, name, hi, byte) {page, name, kNumber, 0, hi, "", byte, PbGet, PbSet, PbShow}
#define PBC(page, name, hi, choices, byte) {page, name, kChoice, 0, hi, choices, byte, PbGet, PbSet, NoText}

#define CURVES "-LIN|-EXP|+EXP|+LIN"
#define OPERATOR(op, pg)                                                                       \
    {pg, "On", kSwitch, 0, 1, "Off|On", 6 - (op),                                              \
     DGET((d->GetOpSwitch() >> a) & 1), DSET(d->SetOpSwitch(v > 0.5f ? d->GetOpSwitch() | (1 << a) \
                                                          : d->GetOpSwitch() & ~(1 << a))), \
     NoText},                                                                                  \
    PBC(pg, "Mode", 1, "Ratio|Fixed", (6 - (op)) * 21 + 17),                                   \
    {pg, "Coarse", kNumber, 0, 31, "", (6 - (op)) * 21 + 18, PbGet, PbSet,                     \
     DSHOW(ShowFreq(d, a - 18, o, n))},                                                        \
    PB(pg, "Fine", 99, (6 - (op)) * 21 + 19),                                                  \
    {pg, "Detune", kNumber, -7, 7, "", (6 - (op)) * 21 + 20, DGET(d->GetPatchByte(a) - 7),     \
     DSET(PbSet(d, a, v + 7.f)), DSHOW(snprintf(o, n, "%+d", d->GetPatchByte(a) - 7))},       \
    PB(pg, "Level", 99, (6 - (op)) * 21 + 16),                                                 \
    PB(pg, "Rate 1", 99, (6 - (op)) * 21 + 0),                                                 \
    PB(pg, "Rate 2", 99, (6 - (op)) * 21 + 1),                                                 \
    PB(pg, "Rate 3", 99, (6 - (op)) * 21 + 2),                                                 \
    PB(pg, "Rate 4", 99, (6 - (op)) * 21 + 3),                                                 \
    PB(pg, "Level 1", 99, (6 - (op)) * 21 + 4),                                                \
    PB(pg, "Level 2", 99, (6 - (op)) * 21 + 5),                                                \
    PB(pg, "Level 3", 99, (6 - (op)) * 21 + 6),                                                \
    PB(pg, "Level 4", 99, (6 - (op)) * 21 + 7),                                                \
    {pg, "Break point", kNumber, 0, 99, "", (6 - (op)) * 21 + 8, PbGet, PbSet,                 \
     DSHOW(YamahaNote(d->GetPatchByte(a) + 21, o, n))},                                           \
    PBC(pg, "L curve", 3, CURVES, (6 - (op)) * 21 + 11),                                       \
    PBC(pg, "R curve", 3, CURVES, (6 - (op)) * 21 + 12),                                       \
    PB(pg, "L depth", 99, (6 - (op)) * 21 + 9),                                                \
    PB(pg, "R depth", 99, (6 - (op)) * 21 + 10),                                               \
    PB(pg, "Rate scaling", 7, (6 - (op)) * 21 + 13),                                           \
    PB(pg, "Key velocity", 7, (6 - (op)) * 21 + 15),                                           \
    PB(pg, "A mod sens", 3, (6 - (op)) * 21 + 14)

constexpr const char* kFilterModes = "Off|LP|HP|BP";

constexpr Setting kDexed[] = {
    // The Pod's quick pages.
    {"Sound", "Brightness", kLevel, 0, 0, "", 0, DGET(d->GetBrightness01()),
     DSET(if(fabsf(v - d->GetBrightness01()) > 0.002f) d->SetBrightness01(v)),
     DSHOW(BiPct(d->GetBrightness01(), o, n))},
    {"Sound", "Env speed", kLevel, 0, 0, "", 0, DGET(d->GetEnvSpeed01()),
     DSET(if(fabsf(v - d->GetEnvSpeed01()) > 0.002f) d->SetEnvSpeed01(v)),
     DSHOW(BiPct(d->GetEnvSpeed01(), o, n))},
    PB("Sound", "Feedback", 7, 135),
    {"Sound", "Wheel", kChoice, 0, 2, "Pitch|Amp|EG", 0, DGET((int)d->GetModWheelTarget()),
     DSET(d->SetModWheelTarget((D::ModWheelTarget)(int)v)), NoText},

    {"Filter", "Type", kChoice, 0, 3, kFilterModes, 0, DGET((int)d->GetFilterMode()),
     DSET(d->SetFilterMode((FilterMode)(int)v)), NoText},
    {"Filter", "Cutoff", kLevel, 0, 0, "", 0, DGET(d->GetFilterCutoff01()),
     DSET(d->SetFilterCutoff01(v)), DSHOW(Pct(d->GetFilterCutoff01(), o, n))},
    {"Filter", "Resonance", kLevel, 0, 0, "", 0, DGET(d->GetFilterResonance01()),
     DSET(d->SetFilterResonance01(v)), DSHOW(Pct(d->GetFilterResonance01(), o, n))},

    {"Fold", "Amount", kLevel, 0, 0, "", 0, DGET(d->GetFoldAmount01()), DSET(d->SetFoldAmount01(v)),
     DSHOW(Pct(d->GetFoldAmount01(), o, n))},
    {"Fold", "Trim", kLevel, 0, 0, "", 0, DGET(d->GetFoldTrim01()), DSET(d->SetFoldTrim01(v)),
     DSHOW(Pct(d->GetFoldTrim01(), o, n))},

    // Mix: this engine's level and pan, then the bus both engines share.
    {"Mix", "Level", kLevel, 0, 0, "", 0, DGET(d->GetEngineLevel01()), DSET(d->SetEngineLevel01(v)),
     DSHOW(Pct(d->GetEngineLevel01(), o, n))},
    {"Mix", "Pan", kLevel, 0, 0, "", 0, DGET(d->GetEnginePan01()), DSET(d->SetEnginePan01(v)),
     DSHOW(Pct(d->GetEnginePan01(), o, n))},
    {"Mix", "Bus level", kLevel, 0, 0, "", 0, DGET(d->GetOutputLevel01()), DSET(d->SetOutputLevel01(v)),
     DSHOW(Pct(d->GetOutputLevel01(), o, n))},
    {"Mix", "Bus pan", kLevel, 0, 0, "", 0, DGET(d->GetPan01()), DSET(d->SetPan01(v)),
     DSHOW(Pct(d->GetPan01(), o, n))},
    {"Mix", "Gain", kLevel, 0, 0, "", 0, DGET(d->GetGain01()), DSET(d->SetGain01(v)),
     DSHOW(GainDb(d->GetGain01(), o, n))},
    {"Mix", "Reverb send", kLevel, 0, 0, "", 0, DGET(d->GetReverbSend01()), DSET(d->SetReverbSend01(v)),
     DSHOW(Pct(d->GetReverbSend01(), o, n))},
    {"Mix", "Delay send", kLevel, 0, 0, "", 0, DGET(d->GetDelaySend01()), DSET(d->SetDelaySend01(v)),
     DSHOW(Pct(d->GetDelaySend01(), o, n))},

    // The voice (the Advanced pages' voice-wide part).
    {"Voice", "Algorithm", kNumber, 1, 32, "", 134, DGET(d->GetPatchByte(a) + 1),
     DSET(PbSet(d, a, v - 1.f)), DSHOW(snprintf(o, n, "%d", d->GetPatchByte(a) + 1))},
    PBC("Voice", "Osc key sync", 1, "Off|On", 136),
    {"Voice", "Transpose", kNumber, 0, 48, "", 144, PbGet, PbSet,
     DSHOW(YamahaNote((d->GetPatchByte(a) > 48 ? 24 : d->GetPatchByte(a)) + 36, o, n))},
    {"Voice", "P mod sens", kNumber, 0, 7, "", 143, DGET(d->GetPatchByte(a) & 7), PbSet,
     DSHOW(snprintf(o, n, "%d", d->GetPatchByte(a) & 7))},

    PBC("LFO", "Wave", 5, "Triangle|Saw down|Saw up|Square|Sine|S/hold", 142),
    PB("LFO", "Speed", 99, 137),
    PB("LFO", "Delay", 99, 138),
    PB("LFO", "PM depth", 99, 139),
    PB("LFO", "AM depth", 99, 140),
    PBC("LFO", "Key sync", 1, "Off|On", 141),

    PB("Pitch EG", "Rate 1", 99, 126),
    PB("Pitch EG", "Rate 2", 99, 127),
    PB("Pitch EG", "Rate 3", 99, 128),
    PB("Pitch EG", "Rate 4", 99, 129),
    PB("Pitch EG", "Level 1", 99, 130),
    PB("Pitch EG", "Level 2", 99, 131),
    PB("Pitch EG", "Level 3", 99, 132),
    PB("Pitch EG", "Level 4", 99, 133),

    OPERATOR(1, "OP1"),
    OPERATOR(2, "OP2"),
    OPERATOR(3, "OP3"),
    OPERATOR(4, "OP4"),
    OPERATOR(5, "OP5"),
    OPERATOR(6, "OP6"),
};

#undef DGET
#undef DSET
#undef DSHOW
#undef PB
#undef PBC
#undef CURVES
#undef OPERATOR

// --- Grains, the Ensemble and Organ, the samplers ----------------------------
// Rows any engine type T shares: its filter, envelope and mix, as each
// engine's own Filter, Env and Mix/FX pages.

#define TGET(T, expr) [](void* p, int a) -> float { T* s = (T*)p; (void)a; return (float)(expr); }
#define TSET(T, stmt) [](void* p, int a, float v) { T* s = (T*)p; (void)a; stmt; }
#define TSHOW(T, stmt) [](void* p, int a, char* o, size_t n) { T* s = (T*)p; (void)a; stmt; }
#define TLEVEL(T, page, name, get, set, show)                                                     \
    {page, name, kLevel, 0, 0, "", 0, TGET(T, s->get()), TSET(T, s->set(v)), TSHOW(T, show)}

#define FILTER_ROWS(T)                                                                            \
    {"Filter", "Type", kChoice, 0, 3, kFilterModes, 0, TGET(T, (int)s->GetFilterMode()),          \
     TSET(T, s->SetFilterMode((FilterMode)(int)v)), NoText},                                      \
    TLEVEL(T, "Filter", "Cutoff", GetFilterCutoff01, SetFilterCutoff01,                           \
           Pct(s->GetFilterCutoff01(), o, n)),                                                    \
    TLEVEL(T, "Filter", "Resonance", GetFilterResonance01, SetFilterResonance01,                  \
           Pct(s->GetFilterResonance01(), o, n))
#define ENV_ROWS_TO_SUSTAIN(T, page)                                                              \
    TLEVEL(T, page, "Attack", GetAttack01, SetAttack01, Secs(s->GetAttackSeconds(), o, n)),       \
    TLEVEL(T, page, "Decay", GetDecay01, SetDecay01, Secs(s->GetDecaySeconds(), o, n)),           \
    TLEVEL(T, page, "Sustain", GetSustain01, SetSustain01, Pct(s->GetSustain01(), o, n))
#define ENV_ROWS(T, page)                                                                         \
    ENV_ROWS_TO_SUSTAIN(T, page),                                                                 \
    TLEVEL(T, page, "Release", GetRelease01, SetRelease01, Secs(s->GetReleaseSeconds(), o, n))
#define MIX_ROWS(T)                                                                               \
    TLEVEL(T, "Mix", "Level", GetOutputLevel01, SetOutputLevel01, Pct(s->GetOutputLevel01(), o, n)), \
    TLEVEL(T, "Mix", "Pan", GetPan01, SetPan01, Pct(s->GetPan01(), o, n)),                        \
    TLEVEL(T, "Mix", "Gain", GetGain01, SetGain01, GainDb(s->GetGain01(), o, n)),                 \
    TLEVEL(T, "Mix", "Reverb send", GetReverbSend01, SetReverbSend01, Pct(s->GetReverbSend01(), o, n)), \
    TLEVEL(T, "Mix", "Delay send", GetDelaySend01, SetDelaySend01, Pct(s->GetDelaySend01(), o, n))

void Ms(float ms, char* o, size_t n)
{
    snprintf(o, n, "%dms", (int)(ms + 0.5f));
}

using G = GranularEngine;
constexpr Setting kGrains[] = {
    TLEVEL(G, "Grain", "Size", GetSize01, SetSize01, Ms(s->GetSizeMs(), o, n)),
    TLEVEL(G, "Grain", "Density", GetDensity01, SetDensity01,
           snprintf(o, n, "%d.%d", (int)(s->GetOverlap() * 10.f + 0.5f) / 10, (int)(s->GetOverlap() * 10.f + 0.5f) % 10)),
    TLEVEL(G, "Position", "Position", GetPosition01, SetPosition01, Pct(s->GetPosition01(), o, n)),
    TLEVEL(G, "Position", "Spray", GetSpray01, SetSpray01, Ms(s->GetSprayMs(), o, n)),
    // Scan: -2x..+2x, as the page shows it (no float printf).
    {"Scan", "Scan", kLevel, 0, 0, "", 0, TGET(G, s->GetScan01()), TSET(G, s->SetScan01(v)),
     TSHOW(G, {
         const int c = (int)(s->GetScanSpeed() * 100.f + (s->GetScanSpeed() >= 0.f ? 0.5f : -0.5f));
         snprintf(o, n, "%s%d.%02dx", c < 0 ? "-" : "+", (c < 0 ? -c : c) / 100, (c < 0 ? -c : c) % 100);
     })},
    // The modes the Pod's buttons cycle: cycled round to the one picked.
    {"Scan", "Mode", kChoice, 0, 2, "Loop|One shot|Ping pong", 0, TGET(G, (int)s->GetScanMode()),
     TSET(G, for(int k = 0; k < 3 && (int)s->GetScanMode() != (int)v; k++) s->CycleScanMode()), NoText},
    {"Scan", "Direction", kChoice, 0, 2, "Forward|Reverse|Random", 0, TGET(G, (int)s->GetDirection()),
     TSET(G, for(int k = 0; k < 3 && (int)s->GetDirection() != (int)v; k++) s->CycleDirection()), NoText},
    {"Rhythm", "Pattern", kNumber, 0, 6, "", 0, TGET(G, s->GetRhythmIndex()),
     TSET(G, for(int k = 0; k < 7 && s->GetRhythmIndex() != (int)v; k++) s->CycleRhythm()),
     TSHOW(G, snprintf(o, n, "%s", s->GetRhythmName()))},
    {"Rhythm", "Speed", kChoice, 0, 3, "Slow|Medium|Fast|Sync", 0, TGET(G, (int)s->GetGrainSpeed()),
     TSET(G, for(int k = 0; k < 4 && (int)s->GetGrainSpeed() != (int)v; k++) s->CycleGrainSpeed()), NoText},
    TLEVEL(G, "Rhythm", "Random", GetRandom01, SetRandom01, Pct(s->GetRandom01(), o, n)),
    TLEVEL(G, "Loop", "Start", GetLoopStart01, SetLoopStart01, Pct(s->GetLoopStart01(), o, n)),
    TLEVEL(G, "Loop", "End", GetLoopEnd01, SetLoopEnd01, Pct(s->GetLoopEnd01(), o, n)),
    {"Pitch", "Pitch", kNumber, -24, 24, "", 0, TGET(G, s->GetGrainTuneSemitones()),
     TSET(G, s->SetGrainTuneSemitones01((v + 24.f) / 48.f)),
     TSHOW(G, snprintf(o, n, "%+dst", s->GetGrainTuneSemitones()))},
    {"Pitch", "Keymap", kSwitch, 0, 1, "Off|On", 0, TGET(G, s->GetGrainFollowsNote() ? 1 : 0),
     TSET(G, s->SetGrainFollowsNote(v > 0.5f)), NoText},
    {"Pitch", "Voices", kSwitch, 0, 1, "Mono|Poly", 0, TGET(G, s->GetPoly() ? 1 : 0),
     TSET(G, s->SetPoly(v > 0.5f)), NoText},
    ENV_ROWS(G, "ADSR"),
    FILTER_ROWS(G),
    MIX_ROWS(G),
};

using E = EnsembleSynth;
// The Ensemble's 7 drawbars and the Organ's 9, by the Pod's names.
#define DRAWBAR(i, name)                                                                          \
    {"Registration", name, kLevel, 0, 0, "", i, TGET(E, s->GetDrawbarLevel(a)),                   \
     TSET(E, s->SetDrawbarLevel(a, v)), TSHOW(E, Pct(s->GetDrawbarLevel(a), o, n))}
#define LFO_ROWS(T)                                                                               \
    {"LFO", "Wave", kChoice, 0, 3, "Tri|Saw|Square|S&H", 0, TGET(T, (int)s->Lfo().GetWave()),     \
     TSET(T, s->Lfo().SetWave((SynthLfo::Wave)(int)v)), NoText},                                  \
    {"LFO", "Rate", kLevel, 0, 0, "", 0, TGET(T, s->Lfo().GetRate01()),                           \
     TSET(T, s->Lfo().SetRate01(v)), TSHOW(T, Hz(s->Lfo().GetRateHz(), o, n))},                   \
    {"LFO", "Sync", kSwitch, 0, 1, "Off|On", 0, TGET(T, s->Lfo().GetSync() ? 1 : 0),              \
     TSET(T, s->Lfo().SetSync(v > 0.5f)), NoText},                                                \
    {"LFO", "Synced rate", kNumber, 0, SynthLfo::kNumSyncs - 1, "", 0,                            \
     TGET(T, s->Lfo().GetSyncIndex()), TSET(T, s->Lfo().SetSyncIndex((int)v)),                    \
     TSHOW(T, snprintf(o, n, "%s", SynthLfo::SyncName(s->Lfo().GetSyncIndex())))},               \
    {"LFO", "Fade", kLevel, 0, 0, "", 0, TGET(T, s->Lfo().GetFade01()),                           \
     TSET(T, s->Lfo().SetFade01(v)), TSHOW(T, Secs(s->Lfo().GetFadeSeconds(), o, n))},            \
    {"LFO depth", "Pitch", kLevel, 0, 0, "", SynthLfo::kPitch, TGET(T, s->Lfo().GetDepth01(a)),   \
     TSET(T, s->Lfo().SetDepth01(a, v)), TSHOW(T, BiPct(s->Lfo().GetDepth01(a), o, n))},          \
    {"LFO depth", "Filter", kLevel, 0, 0, "", SynthLfo::kPitch + 1, TGET(T, s->Lfo().GetDepth01(a)), \
     TSET(T, s->Lfo().SetDepth01(a, v)), TSHOW(T, BiPct(s->Lfo().GetDepth01(a), o, n))},          \
    {"LFO depth", "Amp", kLevel, 0, 0, "", SynthLfo::kPitch + 2, TGET(T, s->Lfo().GetDepth01(a)), \
     TSET(T, s->Lfo().SetDepth01(a, v)), TSHOW(T, BiPct(s->Lfo().GetDepth01(a), o, n))}
#define ENSEMBLE_TAIL                                                                             \
    ENV_ROWS(E, "Env"),                                                                           \
    TLEVEL(E, "Chorus", "Depth", GetChorusDepth01, SetChorusDepth01, Pct(s->GetChorusDepth01(), o, n)), \
    TLEVEL(E, "Chorus", "Rate", GetChorusRate01, SetChorusRate01, Pct(s->GetChorusRate01(), o, n))

#define VOICE_ROWS(T, max)                                                                        \
    {"Voice", "Velocity", kLevel, 0, 0, "", 0, TGET(T, s->GetVelSens01()),                        \
     TSET(T, s->SetVelSens01(v)),                                                                 \
     TSHOW(T, s->GetVelSens01() > 0.f ? Pct(s->GetVelSens01(), o, n) : (void)snprintf(o, n, "Off"))}, \
    {"Voice", "Voices", kNumber, 1, max, "", 0, TGET(T, s->GetMaxVoices()),                       \
     TSET(T, s->SetMaxVoices((int)v)), TSHOW(T, snprintf(o, n, "%d", s->GetMaxVoices()))}

constexpr Setting kEnsemble[] = {
    DRAWBAR(0, "Saw 8'"), DRAWBAR(1, "Sq 8'"), DRAWBAR(2, "Saw 4'"), DRAWBAR(3, "Sq 4'"),
    DRAWBAR(4, "Saw 2'"), DRAWBAR(5, "Sq 2'"), DRAWBAR(6, "Saw 1'"),
    ENSEMBLE_TAIL,
    LFO_ROWS(E),
    FILTER_ROWS(E),
    MIX_ROWS(E),
    VOICE_ROWS(E, E::kMaxVoices),
    {"Voice", "Wheel", kChoice, 0, 3, "Off|Chorus|Level|Filter", 0, TGET(E, (int)s->GetModWheelTarget()),
     TSET(E, s->SetModWheelTarget((E::ModWheelTarget)(int)v)), NoText},
};

constexpr Setting kOrgan[] = {
    DRAWBAR(0, "16'"), DRAWBAR(1, "5 1/3'"), DRAWBAR(2, "8'"), DRAWBAR(3, "4'"),
    DRAWBAR(4, "2 2/3'"), DRAWBAR(5, "2'"), DRAWBAR(6, "1 3/5'"), DRAWBAR(7, "1 1/3'"),
    DRAWBAR(8, "1'"),
    {"Perc", "Perc", kSwitch, 0, 1, "Off|On", 0, TGET(E, s->GetPercOn() ? 1 : 0),
     TSET(E, s->SetPercOn(v > 0.5f)), NoText},
    {"Perc", "Harmonic", kSwitch, 0, 1, "2nd|3rd", 0, TGET(E, s->GetPercThird() ? 1 : 0),
     TSET(E, s->SetPercThird(v > 0.5f)), NoText},
    TLEVEL(E, "Perc", "Decay", GetPercDecay01, SetPercDecay01, Secs(s->GetPercDecaySeconds(), o, n)),
    TLEVEL(E, "Perc", "Volume", GetPercLevel01, SetPercLevel01, Pct(s->GetPercLevel01(), o, n)),
    TLEVEL(E, "Perc", "Click", GetClick01, SetClick01, Pct(s->GetClick01(), o, n)),
    ENSEMBLE_TAIL,
    FILTER_ROWS(E),
    MIX_ROWS(E),
    VOICE_ROWS(E, E::kMaxVoices),
    {"Voice", "Wheel", kChoice, 0, 3, "Off|Chorus|Level|Filter", 0, TGET(E, (int)s->GetModWheelTarget()),
     TSET(E, s->SetModWheelTarget((E::ModWheelTarget)(int)v)), NoText},
};

using SS = SampleSynth;
constexpr Setting kSmpvo[] = {
    FILTER_ROWS(SS),
    ENV_ROWS(SS, "Env"),
    MIX_ROWS(SS),
    {"Setup", "Voices", kSwitch, 0, 1, "Poly|Mono", 0, TGET(SS, s->GetChromaticMono() ? 1 : 0),
     TSET(SS, s->SetChromaticMono(v > 0.5f)), NoText},
    {"Setup", "Velocity", kLevel, 0, 0, "", 0, TGET(SS, s->GetVelSens01()), TSET(SS, s->SetVelSens01(v)),
     TSHOW(SS, s->GetVelSens01() > 0.f ? Pct(s->GetVelSens01(), o, n) : (void)snprintf(o, n, "Off"))},
    {"Setup", "Max voices", kNumber, 1, SS::kMaxVoices, "", 0, TGET(SS, s->GetMaxVoices()),
     TSET(SS, s->SetMaxVoices((int)v)), TSHOW(SS, snprintf(o, n, "%d", s->GetMaxVoices()))},
};
// SMPDR's Release: "--" for a drum kit, which has none, and the editor
// hides the row.
void DrumRelease(void* p, int, char* o, size_t n)
{
    const SS* s = (const SS*)p;
    if(s->UsesRelease())
        Secs(s->GetReleaseSeconds(), o, n);
    else
        snprintf(o, n, "--");
}
constexpr Setting kSmpdr[] = {
    FILTER_ROWS(SS),
    ENV_ROWS_TO_SUSTAIN(SS, "Env"),
    {"Env", "Release", kLevel, 0, 0, "", 0, TGET(SS, s->GetRelease01()), TSET(SS, s->SetRelease01(v)), DrumRelease},
    MIX_ROWS(SS),
    {"Setup", "Choke", kSwitch, 0, 1, "Off|On", 0, TGET(SS, s->GetMonoChoke() ? 1 : 0),
     TSET(SS, s->SetMonoChoke(v > 0.5f)), NoText},
    {"Setup", "Velocity", kLevel, 0, 0, "", 0, TGET(SS, s->GetVelSens01()), TSET(SS, s->SetVelSens01(v)),
     TSHOW(SS, s->GetVelSens01() > 0.f ? Pct(s->GetVelSens01(), o, n) : (void)snprintf(o, n, "Off"))},
    {"Setup", "Max voices", kNumber, 1, SS::kMaxVoices, "", 0, TGET(SS, s->GetMaxVoices()),
     TSET(SS, s->SetMaxVoices((int)v)), TSHOW(SS, snprintf(o, n, "%d", s->GetMaxVoices()))},
};

#undef TGET
#undef TSET
#undef TSHOW
#undef TLEVEL
#undef FILTER_ROWS
#undef ENV_ROWS
#undef ENV_ROWS_TO_SUSTAIN
#undef MIX_ROWS
#undef DRAWBAR
#undef LFO_ROWS
#undef ENSEMBLE_TAIL
#undef VOICE_ROWS

} // namespace

// --- Global, the Mixer, FX and the Arp -------------------------------------------
// The Pod's own settings (its Ui's), read and set as its Global, Mixer,
// Duck and Arp pages do -- a friend of Ui for that.
struct EditorUi
{
    // Around a message: the open page's knobs let go of what it changed.
    static Ui::KnobTargets KnobsBefore(Ui* u) { return u->KnobTargetsNow(); }
    static void KnobsAfter(Ui* u, const Ui::KnobTargets& b, bool changed) { u->KnobsLetGo(b, changed); }

#define UGET(expr) [](void* p, int a) -> float { Ui* u = (Ui*)p; (void)a; return (float)(expr); }
#define USET(stmt) [](void* p, int a, float v) { Ui* u = (Ui*)p; (void)a; stmt; }
#define USHOW(stmt) [](void* p, int a, char* o, size_t n) { Ui* u = (Ui*)p; (void)a; stmt; }
#define ULEVEL(page, name, field)                                                                 \
    {page, name, kLevel, 0, 0, "", 0, UGET(u->field), USET(u->field = v < 0.f ? 0.f : (v > 1.f ? 1.f : v)), \
     USHOW(Pct(u->field, o, n))}
#define ENGINE_ON(e, name)                                                                        \
    {"Engines", name, kSwitch, 0, 1, "Off|On", e, UGET(u->EngineEnabled(a) ? 1 : 0),             \
     USET(u->SetEngineEnabled(a, v > 0.5f)), NoText}
#define MIDI_CH(e, name)                                                                          \
    {"MIDI", name, kNumber, -1, 15, "", e,                                                       \
     UGET(a == MidiSequencer::kDexedB ? u->GetDexedBMidiChannel() : *u->MidiRowChannel(a)),       \
     USET({                                                                                       \
         /* DXD-B while locked to A's channel: setting its own unlocks it. */                    \
         if(a == MidiSequencer::kDexedB && u->dexed_midi_lock_ && (int)v != u->dexed_midi_channel_) \
             u->dexed_midi_lock_ = false;                                                         \
         *u->MidiRowChannel(a) = (int)v;                                                          \
     }),                                                                                          \
     USHOW({                                                                                      \
         const int c = a == MidiSequencer::kDexedB ? u->GetDexedBMidiChannel() : *u->MidiRowChannel(a); \
         c < 0 ? (void)snprintf(o, n, "Omni") : (void)snprintf(o, n, "%d", c + 1);                \
     })}

    // Tempo: as the Tempo page, not while locked, nor (BPM) while
    // following MIDI clock.
    static constexpr Setting kGlobal[] = {
        {"Engines", "Looper", kSwitch, 0, 1, "Off|On", 0, UGET(u->looper_enabled_ ? 1 : 0),
         USET(u->SetLooperEnabled(v > 0.5f)), NoText},
        ENGINE_ON(MidiSequencer::kGrains, "Grains"),
        ENGINE_ON(MidiSequencer::kDexedA, "Dexed A"),
        ENGINE_ON(MidiSequencer::kDexedB, "Dexed B"),
        ENGINE_ON(MidiSequencer::kEnsemble, "Ensemble"),
        ENGINE_ON(MidiSequencer::kOrgan, "Organ"),
        ENGINE_ON(MidiSequencer::kSupersaw, "Supersaw"),
        ENGINE_ON(MidiSequencer::kSmpvo, "SMPVO"),
        ENGINE_ON(MidiSequencer::kSmpdr, "SMPDR"),

        {"Tempo", "BPM", kNumber, 50, 240, "", 0, UGET((int)(u->tempo_->GetBpm() + 0.5f)),
         USET(if(!u->tempo_->IsLocked() && !(u->clock_external_ && g_clock_receiving))
                  u->tempo_->SetBpm(v)),
         USHOW(snprintf(o, n, "%d BPM", (int)(u->tempo_->GetBpm() + 0.5f)))},
        {"Tempo", "Bars", kNumber, 1, 16, "", 0, UGET(u->tempo_->GetBars()),
         USET(if(!u->tempo_->IsLocked()) {
             const int most = u->tempo_->GetMaxBars();
             u->tempo_->SetBars((int)v < most ? (int)v : most);
         }),
         USHOW(snprintf(o, n, "%d", u->tempo_->GetBars()))},
        {"Tempo", "Metronome", kSwitch, 0, 1, "Off|On", 0, UGET(u->tempo_->IsMetronomeEnabled() ? 1 : 0),
         USET(u->tempo_->SetMetronomeEnabled(v > 0.5f)), NoText},
        {"Tempo", "Clock", kSwitch, 0, 1, "Int|Ext", 0, UGET(u->clock_external_ ? 1 : 0),
         USET(u->SetClockExternal(v > 0.5f)), NoText},
        {"Tempo", "Speed", kNumber, -Ui::kSpeedSemis, Ui::kSpeedSemis, "", 0, UGET(u->speed_semis_),
         USET(u->SetSpeedSemis((int)v)), USHOW(snprintf(o, n, u->speed_semis_ ? "%+dst" : "%dst", u->speed_semis_))},
        {"Tempo", "Bypass", kSwitch, 0, 1, "Off|On", 0, UGET(u->bypass_ ? 1 : 0),
         USET(u->bypass_ = v > 0.5f), NoText},

        MIDI_CH(MidiSequencer::kGrains, "Grains"),
        MIDI_CH(MidiSequencer::kDexedA, "Dexed A"),
        MIDI_CH(MidiSequencer::kDexedB, "Dexed B"),
        MIDI_CH(MidiSequencer::kEnsemble, "Ensemble"),
        MIDI_CH(MidiSequencer::kOrgan, "Organ"),
        MIDI_CH(MidiSequencer::kSupersaw, "Supersaw"),
        MIDI_CH(MidiSequencer::kSmpvo, "SMPVO"),
        MIDI_CH(MidiSequencer::kSmpdr, "SMPDR"),
        {"MIDI", "Pedal", kSwitch, 0, 1, "Norm|Rev", 0, UGET(u->pedal_reversed_ ? 1 : 0),
         USET(u->SetPedalReversed(v > 0.5f)), NoText},

        {"Dexed split", "Mode", kSwitch, 0, 1, "Layer|Split", 0, UGET(u->dexed_split_ ? 1 : 0),
         USET(u->dexed_split_ = v > 0.5f), NoText},
        {"Dexed split", "Split at", kNumber, Ui::kDexedSplitLowNote, Ui::kDexedSplitHighNote, "", 0,
         UGET(u->dexed_split_note_), USET(u->dexed_split_note_ = (int)v),
         USHOW(YamahaNote(u->dexed_split_note_, o, n))},
        {"Dexed split", "Octave A", kNumber, -2, 2, "", 0, UGET(u->dexed_octave_[0]),
         USET(u->dexed_octave_[0] = (int)v), USHOW(snprintf(o, n, "%+d", u->dexed_octave_[0]))},
        {"Dexed split", "Octave B", kNumber, -2, 2, "", 1, UGET(u->dexed_octave_[1]),
         USET(u->dexed_octave_[1] = (int)v), USHOW(snprintf(o, n, "%+d", u->dexed_octave_[1]))},

        {"Screen", "Saver", kChoice, 0, Ui::kSaverOptions - 1, "Off|1 min|2 min|5 min|10 min|30 min", 0,
         UGET(u->saver_option_), USET(u->saver_option_ = (int)v), NoText},
    };

    // The mixer's channels as Screen::Mixer's (kMix* order); Master has a
    // level only.
#define MIX_CH(ch, name)                                                                          \
    {name, "Level", kLevel, 0, 0, "", ch, UGET(u->MixerGetVolume01(a)), USET(u->MixerSetVolume01(a, v)), \
     USHOW(Pct(u->MixerGetVolume01(a), o, n))},                                                   \
    {name, "Pan", kLevel, 0, 0, "", ch, UGET(u->MixerGetPan01(a)), USET(u->MixerSetPan01(a, v)),  \
     USHOW(Pct(u->MixerGetPan01(a), o, n))},                                                      \
    {name, "Reverb", kLevel, 0, 0, "", ch, UGET(u->MixerGetSend01(a)), USET(u->MixerSetSend01(a, v)), \
     USHOW(Pct(u->MixerGetSend01(a), o, n))},                                                     \
    {name, "Delay", kLevel, 0, 0, "", ch, UGET(u->MixerGetDelaySend01(a)),                        \
     USET(u->MixerSetDelaySend01(a, v)), USHOW(Pct(u->MixerGetDelaySend01(a), o, n))}
    static constexpr Setting kMixer[] = {
        MIX_CH(0, "L1"), MIX_CH(1, "L2"), MIX_CH(2, "L3"), MIX_CH(3, "L4"), MIX_CH(4, "GR"),
        MIX_CH(5, "DXA"), MIX_CH(6, "DXB"), MIX_CH(7, "ESB"), MIX_CH(8, "ORG"), MIX_CH(9, "VOI"),
        MIX_CH(10, "DRM"), MIX_CH(11, "SSW"), MIX_CH(12, "BYP"),
        {"MAS", "Level", kLevel, 0, 0, "", Ui::kMixMas, UGET(u->MixerGetVolume01(a)),
         USET(u->MixerSetVolume01(a, v)), USHOW(Pct(u->MixerGetVolume01(a), o, n))},
    };

    // Duck's source as stored: M1..M8, the engines (sequencer order),
    // A1..A4, the input.
    static void SourceName(int src, char* o, size_t n)
    {
        static const char* const kEngines[8] = {"GR", "DXA", "DXB", "ENS", "ORG", "SMV", "SMD", "SSW"};
        if(src < Duck::kSrcEngines)
            snprintf(o, n, "M%d", src + 1);
        else if(src < Duck::kSrcLayers)
            snprintf(o, n, "%s", kEngines[src - Duck::kSrcEngines]);
        else if(src < Duck::kSrcInput)
            snprintf(o, n, "A%d", src - Duck::kSrcLayers + 1);
        else
            snprintf(o, n, "IN");
    }
#define DUCK_AMT(ch, name)                                                                        \
    {"Duck amount", name, kLevel, 0, 0, "", ch, UGET(u->duck_.amount[a]),                         \
     USET(u->duck_.amount[a] = v < 0.f ? 0.f : (v > 1.f ? 1.f : v)), USHOW(Pct(u->duck_.amount[a], o, n))}
    static constexpr Setting kFx[] = {
        {"Filter", "Type", kChoice, 0, 3, kFilterModes, 0, UGET((int)u->master_filter_mode_),
         USET(u->master_filter_mode_ = (FilterMode)(int)v), NoText},
        ULEVEL("Filter", "Cutoff", master_filter_cutoff01_),
        ULEVEL("Filter", "Resonance", master_filter_res01_),

        ULEVEL("Reverb", "Size", reverb_size01_),
        ULEVEL("Reverb", "Pre-delay", reverb_predelay01_),
        ULEVEL("Reverb", "Pre-filter", reverb_prefilter01_),
        ULEVEL("Reverb", "Decay diff", reverb_decay_diffusion01_),
        ULEVEL("Reverb", "Damping", reverb_damping01_),
        ULEVEL("Reverb", "Input diff 1", reverb_input_diffusion1_01_),
        ULEVEL("Reverb", "Input diff 2", reverb_input_diffusion2_01_),

        {"Delay", "Sync", kSwitch, 0, 1, "Off|On", 0, UGET(u->delay_sync_ ? 1 : 0),
         USET(u->delay_sync_ = v > 0.5f), NoText},
        {"Delay", "Time", kLevel, 0, 0, "", 0, UGET(u->delay_time01_),
         USET(u->delay_time01_ = v < 0.f ? 0.f : (v > 1.f ? 1.f : v)),
         USHOW(u->FormatDelayTime(u->delay_time01_, o, n))},
        ULEVEL("Delay", "Feedback", delay_feedback01_),
        ULEVEL("Delay", "Ping-pong", delay_pingpong01_),
        ULEVEL("Delay", "Tone", delay_tone01_),
        ULEVEL("Delay", "To reverb", delay_to_reverb01_),

        ULEVEL("Bypass", "Reverb send", bypass_reverb_send01_),
        ULEVEL("Bypass", "Delay send", bypass_delay_send01_),

        {"Duck", "Duck", kSwitch, 0, 1, "Off|On", 0, UGET(u->duck_.on ? 1 : 0),
         USET(u->duck_.on = v > 0.5f ? 1 : 0), NoText},
        // As the Source page: a MIDI source forgets its chosen notes.
        {"Duck", "Source", kNumber, 0, Duck::kSources - 1, "", 0, UGET(u->duck_.source),
         USET({
             u->duck_.source = (int)v;
             if(!Duck::IsAudioSource(u->duck_.source))
                 for(uint8_t& b : u->duck_.notes)
                     b = 0;
         }),
         USHOW(SourceName(u->duck_.source, o, n))},
        {"Duck", "Threshold", kLevel, 0, 0, "", 0, UGET(1.f - u->duck_.thresh_db / Duck::kThreshMinDb),
         USET(u->duck_.thresh_db = Duck::kThreshMinDb * (1.f - (v < 0.f ? 0.f : (v > 1.f ? 1.f : v)))),
         USHOW(snprintf(o, n, "%ddB", (int)(u->duck_.thresh_db - 0.5f)))},
        {"Duck", "Low only", kSwitch, 0, 1, "Off|On", 0, UGET(u->duck_.filter ? 1 : 0),
         USET(u->duck_.filter = v > 0.5f ? 1 : 0), NoText},
        {"Duck", "Hold", kLevel, 0, 0, "", 0, UGET(u->duck_.hold_ms / Duck::kHoldMaxMs),
         USET(u->duck_.hold_ms = (v < 0.f ? 0.f : (v > 1.f ? 1.f : v)) * Duck::kHoldMaxMs),
         USHOW(snprintf(o, n, "%dms", (int)(u->duck_.hold_ms + 0.5f)))},
        {"Duck", "Release sync", kSwitch, 0, 1, "Off|On", 0, UGET(u->duck_.sync ? 1 : 0),
         USET(u->duck_.sync = v > 0.5f ? 1 : 0), NoText},
        {"Duck", "Release", kLevel, 0, 0, "", 0,
         UGET(logf(u->duck_.release_ms / Duck::kReleaseMinMs) / logf(Duck::kReleaseMaxMs / Duck::kReleaseMinMs)),
         USET(u->duck_.release_ms = Duck::kReleaseMinMs
                                    * powf(Duck::kReleaseMaxMs / Duck::kReleaseMinMs,
                                           v < 0.f ? 0.f : (v > 1.f ? 1.f : v))),
         USHOW(snprintf(o, n, "%dms", (int)(u->duck_.release_ms + 0.5f)))},
        {"Duck", "Release note", kChoice, 0, Duck::kSyncValues - 1, "1/32|1/16|1/8|1/4|1/2", 0,
         UGET(u->duck_.sync_index), USET(u->duck_.sync_index = (int)v), NoText},
        DUCK_AMT(0, "A1"), DUCK_AMT(1, "A2"), DUCK_AMT(2, "A3"), DUCK_AMT(3, "A4"),
        DUCK_AMT(4, "GR"), DUCK_AMT(5, "DXD"), DUCK_AMT(6, "ENS"), DUCK_AMT(7, "ORG"),
        DUCK_AMT(8, "SSW"), DUCK_AMT(9, "SMV"), DUCK_AMT(10, "SMD"), DUCK_AMT(11, "BYP"),
    };

    // Each engine's arp (a 0..7), and each MIDI track's -- its current
    // pattern's, the one its grid shows (a 8..15) -- as the Arp pages set
    // them. Reading only peeks: opening a pattern's arp to edit takes over
    // the last edited one's settings if it was never set up, as on the Pod,
    // so that's done only to change one.
    static const Arpeggiator::Settings& ArpR(Ui* u, int a)
    {
        if(a < Arpeggiator::kEngines)
            return u->arp_->Get(a);
        const int t = a - Arpeggiator::kEngines;
        return u->arp_->PeekPattern(t, u->seq_ ? u->seq_->GetPattern(t) : 0);
    }
    static Arpeggiator::Settings& ArpW(Ui* u, int a)
    {
        if(a < Arpeggiator::kEngines)
            return u->arp_->Get(a);
        const int t = a - Arpeggiator::kEngines;
        return u->arp_->PatternSettings(t, u->seq_ ? u->seq_->GetPattern(t) : 0);
    }
#define ARP_ROWS(e, col)                                                                          \
    {col, "On", kSwitch, 0, 1, "Off|On", e, UGET(ArpR(u, a).on ? 1 : 0), USET(ArpW(u, a).on = v > 0.5f), NoText}, \
    {col, "Mode", kChoice, 0, Arpeggiator::kNumModes - 1, "Gen|Phrase|Chord", e, UGET(ArpR(u, a).mode), USET(ArpW(u, a).mode = (uint8_t)v), NoText}, \
    {col, "Rate", kNumber, 0, Arpeggiator::kNumRates - 1, "", e, UGET(ArpR(u, a).rate),            \
     USET(ArpW(u, a).rate = (uint8_t)v), USHOW(snprintf(o, n, "%s", Arpeggiator::RateName(ArpR(u, a).rate)))}, \
    {col, "Latch", kSwitch, 0, 1, "Off|On", e, UGET(ArpR(u, a).latch ? 1 : 0), USET(ArpW(u, a).latch = v > 0.5f), NoText}, \
    {col, "Steps", kNumber, 1, Arpeggiator::kMaxGenSteps, "", e, UGET(ArpR(u, a).steps),           \
     USET(ArpW(u, a).steps = (uint8_t)v), USHOW(snprintf(o, n, "%d", ArpR(u, a).steps))},          \
    {col, "Jump", kNumber, 1, Arpeggiator::kMaxJump, "", e, UGET(ArpR(u, a).jump),                 \
     USET(ArpW(u, a).jump = (uint8_t)v), USHOW(snprintf(o, n, "%d", ArpR(u, a).jump))},            \
    {col, "Shape", kNumber, 0, Arpeggiator::kNumShapes - 1, "", e, UGET(ArpR(u, a).shape),         \
     USET(ArpW(u, a).shape = (uint8_t)v), USHOW(snprintf(o, n, "%s", Arpeggiator::ShapeName(ArpR(u, a).shape)))}, \
    {col, "Repeat", kNumber, 1, Arpeggiator::kMaxRepeat, "", e, UGET(ArpR(u, a).repeat),           \
     USET(ArpW(u, a).repeat = (uint8_t)v), USHOW(snprintf(o, n, "x%d", ArpR(u, a).repeat))},       \
    {col, "Phrase", kNumber, 0, Arpeggiator::kNumPhrases - 1, "", e, UGET(ArpR(u, a).phrase),      \
     USET(ArpW(u, a).phrase = (uint8_t)v),                                                         \
     USHOW(snprintf(o, n, "%s", Arpeggiator::GetPhrase(ArpR(u, a).phrase).name))},                 \
    {col, "Octave", kNumber, -2, 2, "", e, UGET(ArpR(u, a).octave), USET(ArpW(u, a).octave = (int8_t)v), \
     USHOW(snprintf(o, n, "%+d", ArpR(u, a).octave))},                                             \
    {col, "Gate", kLevel, 0, 0, "", e, UGET((ArpR(u, a).gate01 - 0.05f) / 0.95f),                  \
     USET(ArpW(u, a).gate01 = 0.05f + 0.95f * (v < 0.f ? 0.f : (v > 1.f ? 1.f : v))),             \
     USHOW(Pct(ArpR(u, a).gate01, o, n))},                                                         \
    {col, "Swing", kLevel, 0, 0, "", e, UGET(ArpR(u, a).swing01),                                  \
     USET(ArpW(u, a).swing01 = v < 0.f ? 0.f : (v > 1.f ? 1.f : v)), USHOW(Pct(ArpR(u, a).swing01, o, n))}, \
    {col, "Variation", kNumber, 0, Arpeggiator::kNumVariations - 1, "", e, UGET(ArpR(u, a).variation), \
     USET(ArpW(u, a).variation = (uint8_t)v), USHOW(snprintf(o, n, "%d", ArpR(u, a).variation))},  \
    {col, "Key", kNumber, 0, 11, "", e, UGET(ArpR(u, a).key), USET(ArpW(u, a).key = (uint8_t)v),    \
     USHOW(snprintf(o, n, "%s", Arpeggiator::KeyName(ArpR(u, a).key)))},                           \
    {col, "Scale", kNumber, 0, Arpeggiator::kNumScales - 1, "", e, UGET(ArpR(u, a).scale),         \
     USET(ArpW(u, a).scale = (uint8_t)v), USHOW(snprintf(o, n, "%s", Arpeggiator::ScaleName(ArpR(u, a).scale)))}, \
    {col, "Key mode", kSwitch, 0, 1, "Follow|Lock", e, UGET(ArpR(u, a).lock ? 1 : 0),             \
     USET(ArpW(u, a).lock = v > 0.5f), NoText},                                                    \
    {col, "Range", kNumber, 1, Arpeggiator::kMaxRange, "", e, UGET(ArpR(u, a).range),              \
     USET(ArpW(u, a).range = (uint8_t)v), USHOW(snprintf(o, n, "%d oct", ArpR(u, a).range))},      \
    {col, "Chord", kNumber, 0, Arpeggiator::kNumChords - 1, "", e, UGET(ArpR(u, a).chord),         \
     USET(ArpW(u, a).chord = (uint8_t)v), USHOW(snprintf(o, n, "%s", Arpeggiator::ChordName(ArpR(u, a).chord)))}, \
    {col, "Chord type", kChoice, 0, Arpeggiator::kNumTypes - 1, "Auto|Maj|Min|Sus|Dim", e, UGET(ArpR(u, a).chord_type), \
     USET(ArpW(u, a).chord_type = (uint8_t)v), NoText},                                            \
    {col, "Chord extra", kChoice, 0, Arpeggiator::kNumExtras - 1, "Off|6|7|M7|9", e, UGET(ArpR(u, a).chord_extra), \
     USET(ArpW(u, a).chord_extra = (uint8_t)v), NoText},                                           \
    {col, "Voicing", kNumber, -Arpeggiator::kMaxVoicing, Arpeggiator::kMaxVoicing, "", e, UGET(ArpR(u, a).voicing), \
     USET(ArpW(u, a).voicing = (int8_t)v), USHOW(snprintf(o, n, "%+d", ArpR(u, a).voicing))},      \
    {col, "Chord bass", kChoice, 0, Arpeggiator::kMaxBass, "Off|Root|Low", e, UGET(ArpR(u, a).bass), \
     USET(ArpW(u, a).bass = (uint8_t)v), NoText},                                                  \
    {col, "Strum", kNumber, 0, Arpeggiator::kMaxStrumMs, "", e, UGET(ArpR(u, a).strum_ms),         \
     USET(ArpW(u, a).strum_ms = (uint8_t)v), USHOW(snprintf(o, n, "%dms", ArpR(u, a).strum_ms))},  \
    {col, "Loose", kNumber, 0, 100, "", e, UGET(ArpR(u, a).loose),                                 \
     USET(ArpW(u, a).loose = (uint8_t)v), USHOW(snprintf(o, n, "%d%%", ArpR(u, a).loose))},        \
    {col, "Strum dir", kChoice, 0, Arpeggiator::kNumStrumDirs - 1, "Up|Down|Up/Dn", e, UGET(ArpR(u, a).strum_dir), \
     USET(ArpW(u, a).strum_dir = (uint8_t)v), NoText}
    static constexpr Setting kArp[] = {
        ARP_ROWS(MidiSequencer::kGrains, "GR"),   ARP_ROWS(MidiSequencer::kDexedA, "DXA"),
        ARP_ROWS(MidiSequencer::kDexedB, "DXB"),  ARP_ROWS(MidiSequencer::kEnsemble, "ENS"),
        ARP_ROWS(MidiSequencer::kOrgan, "ORG"),   ARP_ROWS(MidiSequencer::kSupersaw, "SSW"),
        ARP_ROWS(MidiSequencer::kSmpvo, "SMV"),   ARP_ROWS(MidiSequencer::kSmpdr, "SMD"),
        ARP_ROWS(Arpeggiator::kEngines + 0, "M1"), ARP_ROWS(Arpeggiator::kEngines + 1, "M2"),
        ARP_ROWS(Arpeggiator::kEngines + 2, "M3"), ARP_ROWS(Arpeggiator::kEngines + 3, "M4"),
        ARP_ROWS(Arpeggiator::kEngines + 4, "M5"), ARP_ROWS(Arpeggiator::kEngines + 5, "M6"),
        ARP_ROWS(Arpeggiator::kEngines + 6, "M7"), ARP_ROWS(Arpeggiator::kEngines + 7, "M8"),
    };
#undef UGET
#undef USET
#undef USHOW
#undef ULEVEL
#undef ENGINE_ON
#undef MIDI_CH
#undef MIX_CH
#undef DUCK_AMT
#undef ARP_ROWS

    // --- Global:USB's drive ------------------------------------------------
    // Why the Pod can't restart as a USB drive now (nullptr: it can) -- the
    // checks Global:USB's B2 makes.
    static const char* DiskRefusal(Ui* u)
    {
        if(u->live_open_)
            return "Stop the export first";
        if(!PerformanceStore::IsCardPresent())
            return "No SD card";
        return nullptr;
    }

    // --- The song and scenes (Home's Song and Scenes pages) ----------------
    // 0 stopped, 1 playing, 2 recording.
    static int SongMode(Ui* u) { return u->song_rec_ ? 2 : u->song_playing_ ? 1 : 0; }
    static int SongStepPlaying(Ui* u) { return u->song_step_; }
    static const Song& SongOf(Ui* u) { return u->song_; }
    static int  ScenePlaying(Ui* u) { return u->scene_playing_; }
    static int  SceneNext(Ui* u) { return u->scene_next_; }
    static bool SceneUsed(Ui* u, int i) { return u->scenes_[i].used != 0; }
    static bool LooperOn(Ui* u) { return u->IsLooperEnabled(); }
    // As B1 on the Song page: plays from `from`, or stops.
    static void SongPlay(Ui* u, int from)
    {
        if(u->song_rec_)
            u->StopSongRecord();
        else if(u->song_playing_)
            u->StopSong();
        if(from >= 0)
            u->StartSong(from);
    }
    // As B1 on the Scenes page: launches it at the loop's next start
    // (again before then calls it off).
    static void LaunchScene(Ui* u, int i)
    {
        if(i >= 0 && i < kScenes)
            u->LaunchScene(i);
    }

    // --- Dexed's patches, for the editor's browser ------------------------
    // The folders in the Pod's Preset page's order: the factory categories
    // (Roms 1-4, then Dexed's own), each import folder, then User.
    static void DexedRefresh(Ui* u) { u->RefreshDexedPresetSlots(); }
    static int  DexedFolders(Ui* u) { return DexedSynth::kNumFactoryCategories + u->dexed_import_folder_count_ + 1; }
    // Folder f: its kind (0 Roms, 1 Dexed, 2 an import, 3 User), name and
    // how many patches.
    static int DexedFolder(Ui* u, int f, int* kind, const char** name)
    {
        if(f < DexedSynth::kNumFactoryCategories)
        {
            *kind = f < DexedSynth::kNumRomCategories ? 0 : 1;
            *name = DexedSynth::GetFactoryCategoryName(f);
            return DexedSynth::GetFactoryCategoryCount(f);
        }
        f -= DexedSynth::kNumFactoryCategories;
        if(f < u->dexed_import_folder_count_)
        {
            const PerformanceStore::DexedImportFolder& d = u->dexed_import_folders_[f];
            *kind = 2;
            *name = d.name;
            return d.last_slot - d.first_slot + 1;
        }
        *kind = 3;
        *name = "User";
        return u->dexed_preset_user_slot_count_;
    }
    // The i-th patch of folder f, as the Pod's slot number (-1: none).
    static int DexedSlotAt(Ui* u, int f, int i)
    {
        int kind;
        const char* name;
        if(i < 0 || i >= DexedFolder(u, f, &kind, &name))
            return -1;
        if(kind < 2)
            return DexedSynth::GetFactoryCategorySlot(f, i);
        if(kind == 2)
            return u->dexed_import_folders_[f - DexedSynth::kNumFactoryCategories].first_slot + i;
        return u->dexed_preset_user_slots_[i];
    }
    // The folder a slot is in (-1: none, e.g. INIT VOICE).
    static int DexedFolderOf(Ui* u, int slot)
    {
        if(slot < 1)
            return -1;
        if(slot <= DexedSynth::GetNumFactoryPresets())
            for(int c = 0; c < DexedSynth::kNumFactoryCategories; c++)
            {
                const int first = DexedSynth::GetFactoryCategorySlot(c, 0);
                if(slot >= first && slot < first + DexedSynth::GetFactoryCategoryCount(c))
                    return c;
            }
        for(int j = 0; j < u->dexed_import_folder_count_; j++)
            if(slot >= u->dexed_import_folders_[j].first_slot && slot <= u->dexed_import_folders_[j].last_slot)
                return DexedSynth::kNumFactoryCategories + j;
        return DexedSynth::kNumFactoryCategories + u->dexed_import_folder_count_;
    }
    static const char* DexedName(Ui* u, int slot) { return u->DexedSlotName(slot); }
    // What DXD-A (0) or DXD-B (1) has loaded.
    static int DexedLoaded(Ui* u, int e)
    {
        return u->dexed_active_ == e ? u->dexed_loaded_preset_slot_ : u->dexed_parked_slot_;
    }
    // Loads a patch into DXD-A or DXD-B as its Preset page does, then
    // puts back whichever engine the Pod's pages were showing.
    static void DexedLoad(Ui* u, int e, int slot)
    {
        const int was = u->dexed_active_;
        u->SelectDexedEngine(e);
        u->LoadDexedSlot(slot);
        u->SelectDexedEngine(was);
    }

    // --- Every engine's sounds, for the editor's browser ------------------
    // e is the engine in the sequencer's numbering. Dexed A and B have the
    // folders above; Supersaw, Ensemble and Organ a Factory folder and a
    // User one. The User lists are the editor's own copies: Ensemble and
    // Organ share the Pod's (it holds whichever engine its pages show).
    static constexpr int kMaxUser = PerformanceStore::kMaxEnsemblePresets;
    static inline int    user_[3][kMaxUser] = {}; // Ensemble, Organ, Supersaw
    static inline int    user_count_[3]     = {};
    static int  UserList(int e) { return e == MidiSequencer::kOrgan ? 1 : e == MidiSequencer::kSupersaw ? 2 : 0; }
    static bool Dexed(int e) { return e == MidiSequencer::kDexedA || e == MidiSequencer::kDexedB; }
    static bool Sampler(int e) { return e == MidiSequencer::kSmpvo || e == MidiSequencer::kSmpdr; }
    static bool Grains(int e) { return e == MidiSequencer::kGrains; }
    // Not an engine: the Performances, on the same messages.
    static constexpr int kPerf = MidiSequencer::kNumEngines;
    static bool Perf(int e) { return e == kPerf; }
    static bool Browsable(Ui* u, int e)
    {
        return Dexed(e) || Perf(e) || (Grains(e) && u->granular_) || (Sampler(e) && u->sample_synth_engines_[SmpFace(e)])
               || (e == MidiSequencer::kSupersaw && u->supersaw_)
               || ((e == MidiSequencer::kEnsemble || e == MidiSequencer::kOrgan)
                   && u->ensemble_engines_[e == MidiSequencer::kOrgan ? 1 : 0]);
    }
    // --- Performances -----------------------------------------------------
    // Global:Perf's folders: the demos, Earlier, each bank (kind 0, 1, 2),
    // a save by its own slot number (see PerformanceStore).
    static inline int pf_groups_[Ui::kMaxGroups] = {}, pf_counts_[Ui::kMaxGroups] = {};
    static inline int pf_group_count_ = 0;
    static inline int pf_items_[PerformanceStore::kMaxSlots] = {};
    static inline int pf_item_count_ = 0, pf_items_f_ = -1;
    static void PfRefresh()
    {
        pf_group_count_ = PerformanceStore::ListSlotGroups(pf_groups_, pf_counts_, Ui::kMaxGroups);
        pf_items_f_     = -1;
    }
    static int PfItems(int f)
    {
        if(f < 0 || f >= pf_group_count_)
            return 0;
        if(pf_items_f_ != f)
        {
            pf_item_count_ = PerformanceStore::ListSlotsIn(pf_groups_[f], pf_items_, PerformanceStore::kMaxSlots);
            pf_items_f_    = f;
        }
        return pf_item_count_;
    }
    static int PfFolder(int f, int* kind, const char** name)
    {
        static char label[12];
        const int   g = pf_groups_[f];
        *kind = g == PerformanceStore::kGroupDemos ? 0 : g == PerformanceStore::kGroupEarlier ? 1 : 2;
        if(*kind == 2)
            snprintf(label, sizeof(label), "Bank %d", g);
        *name = *kind == 0 ? "Demos" : *kind == 1 ? "Earlier" : label;
        return pf_counts_[f];
    }
    static int PfFolderOf(int slot)
    {
        if(slot < 1)
            return -1;
        if(pf_group_count_ == 0)
            PfRefresh();
        const int g = PerformanceStore::GroupOf(slot);
        for(int f = 0; f < pf_group_count_; f++)
            if(pf_groups_[f] == g)
                return f;
        return -1;
    }

    // --- Grains' presets --------------------------------------------------
    // The Preset page's folders (Starter, each Captured bank: kind 0, 1)
    // then the User page's saves (kind 2). A library preset is numbered
    // folder * kGrPerFolder + item + 1; a User save kGrUser + its slot.
    static constexpr int kGrPerFolder = PerformanceStore::kGranularCapturedPerBank;
    static constexpr int kGrUser      = 1 << 20;
    static inline uint8_t gr_banks_[PerformanceStore::kMaxGranularCapturedBanks] = {};
    static inline int     gr_bank_count_ = 0;
    static inline int     gr_user_[PerformanceStore::kMaxGranularPresets] = {};
    static inline int     gr_user_count_ = 0;
    static inline char    gr_names_[kGrPerFolder][PerformanceStore::kMaxGranularLibNameLen + 1] = {};
    static inline int     gr_names_count_ = 0, gr_names_f_ = -1;
    static void GrRefresh()
    {
        gr_bank_count_ = PerformanceStore::ListGranularCapturedBanks(gr_banks_, PerformanceStore::kMaxGranularCapturedBanks);
        gr_user_count_ = PerformanceStore::ListGranularPresets(gr_user_, PerformanceStore::kMaxGranularPresets);
        gr_names_f_    = -1;
    }
    static int  GrFolders() { return 1 + gr_bank_count_ + 1; }
    static bool GrUserFolder(int f) { return f == 1 + gr_bank_count_; }
    static void GrFolderDir(int f, char* out, size_t size)
    {
        if(f == 0)
            snprintf(out, size, "%s", PerformanceStore::kGranularStarterFolder);
        else
            snprintf(out, size, "CAPTURED%d", gr_banks_[f - 1]);
    }
    static int GrNames(int f)
    {
        if(f < 0 || f > gr_bank_count_)
            return 0;
        if(gr_names_f_ != f)
        {
            char dir[16];
            GrFolderDir(f, dir, sizeof(dir));
            gr_names_count_ = PerformanceStore::ListGranularLibraryItems(dir, gr_names_, kGrPerFolder);
            gr_names_f_     = f;
        }
        return gr_names_count_;
    }
    static int GrFolder(int f, int* kind, const char** name)
    {
        static char label[20];
        if(GrUserFolder(f))
        {
            *kind = 2;
            *name = "User";
            return gr_user_count_;
        }
        *kind = f == 0 ? 0 : 1;
        if(f == 0)
            snprintf(label, sizeof(label), "Starter");
        else
            snprintf(label, sizeof(label), "Captured %d", gr_banks_[f - 1]);
        *name = label;
        return GrNames(f);
    }
    static int GrSlotAt(int f, int i)
    {
        if(GrUserFolder(f))
            return i >= 0 && i < gr_user_count_ ? kGrUser + gr_user_[i] : -1;
        return i >= 0 && i < GrNames(f) ? f * kGrPerFolder + i + 1 : -1;
    }
    static void GrName(Ui* u, int slot, char* out, size_t size)
    {
        if(slot >= kGrUser)
            snprintf(out, size, "GRAINS%d", slot - kGrUser);
        else if(slot >= 1)
        {
            const int f = (slot - 1) / kGrPerFolder, i = (slot - 1) % kGrPerFolder;
            if(i < GrNames(f))
                Ui::GranularLibDisplayName(gr_names_[i], out, size);
            else
                snprintf(out, size, "?");
        }
        else
            u->LiveSnapEngineName(0, out, size); // Empty / Capture
    }
    static int GrLoaded(Ui* u)
    {
        if(u->granular_loaded_preset_slot_ > 0)
            return kGrUser + u->granular_loaded_preset_slot_;
        if(u->granular_loaded_lib_name_[0] == '\0')
            return 0;
        if(gr_bank_count_ == 0 && gr_user_count_ == 0)
            GrRefresh();
        for(int f = 0; f <= gr_bank_count_; f++)
        {
            char dir[16];
            GrFolderDir(f, dir, sizeof(dir));
            if(strcasecmp(dir, u->granular_loaded_lib_folder_) != 0)
                continue;
            const int n = GrNames(f);
            for(int i = 0; i < n; i++)
                if(strcasecmp(gr_names_[i], u->granular_loaded_lib_name_) == 0)
                    return f * kGrPerFolder + i + 1;
        }
        return 0;
    }
    static int GrLoadedKey(Ui* u)
    {
        if(u->granular_loaded_preset_slot_ > 0)
            return kGrUser + u->granular_loaded_preset_slot_;
        uint32_t h = 2166136261u;
        for(const char* c = u->granular_loaded_lib_folder_; *c; c++)
            h = (h ^ (uint8_t)*c) * 16777619u;
        for(const char* c = u->granular_loaded_lib_name_; *c; c++)
            h = (h ^ (uint8_t)*c) * 16777619u;
        if(u->granular_loaded_lib_name_[0])
            return (int)(h & 0xFFFFF) | 1;
        // Neither: a capture of its own, or Empty.
        return u->granular_ && u->granular_->GetSourceLen() > 0 ? -4 : -3;
    }
    static void GrLoad(Ui* u, int slot)
    {
        if(slot >= kGrUser)
            u->LoadGranularUserSlot(slot - kGrUser);
        else if(slot >= 1)
        {
            const int f = (slot - 1) / kGrPerFolder, i = (slot - 1) % kGrPerFolder;
            if(i >= GrNames(f))
                return;
            char dir[16];
            GrFolderDir(f, dir, sizeof(dir));
            u->LoadGranularLibrary(dir, gr_names_[i]);
        }
    }

    // --- SMPVO's and SMPDR's banks ----------------------------------------
    // The folders their Preset page lists: SMPVO's Sounds, Captured and
    // Multi banks (kinds 0-2), SMPDR's Kits and Breaks (0-1). A sound is
    // numbered by its place: folder * kSmpPerFolder + item + 1. The open
    // folder's names are read from the card once and kept.
    static constexpr int kSmpPerFolder = Ui::kMaxSampleSynthSoundsListed;
    static constexpr int kSmpMaxBanks  = 200;
    static inline Ui::SampleBankEntry smp_banks_[2][kSmpMaxBanks] = {};
    static inline uint8_t             smp_kind_[2][kSmpMaxBanks]  = {};
    static inline int                 smp_count_[2]               = {};
    static inline char smp_names_[kSmpPerFolder][PerformanceStore::kMaxSampleSynthWavNameLen + 1] = {};
    static inline int  smp_names_count_ = 0;
    static inline int  smp_names_face_ = -1, smp_names_f_ = -1; // what smp_names_ holds
    static int  SmpFace(int e) { return e == MidiSequencer::kSmpdr ? 1 : 0; }
    static void SmpRefresh(Ui* u, int face)
    {
        int n = 0;
        const int types = face ? Ui::kNumDrumBankTypes : Ui::kNumVoiceBankTypes;
        for(int t = 0; t < types && n < kSmpMaxBanks; t++)
        {
            const int got = Ui::ListFaceSampleBanks(face == 1, smp_banks_[face] + n, kSmpMaxBanks - n, t);
            for(int i = 0; i < got; i++)
                smp_kind_[face][n + i] = (uint8_t)t;
            n += got;
        }
        smp_count_[face] = n;
        smp_names_face_  = -1;
        (void)u;
    }
    // Folder f's names, from the card unless they're the ones already held.
    static int SmpNames(int face, int f)
    {
        if(f < 0 || f >= smp_count_[face])
            return 0;
        if(smp_names_face_ != face || smp_names_f_ != f)
        {
            const Ui::SampleBankEntry& b = smp_banks_[face][f];
            smp_names_count_ = PerformanceStore::ListSampleBankItems(b.type, b.number, smp_names_, kSmpPerFolder);
            smp_names_face_  = face;
            smp_names_f_     = f;
        }
        return smp_names_count_;
    }
    // The slot of item `name` in the bank folder `folder` ("SOUNDS2"), 0: none.
    static int SmpFind(int face, const char* folder, const char* name)
    {
        if(smp_count_[face] == 0)
            SmpRefresh(nullptr, face);
        for(int f = 0; f < smp_count_[face]; f++)
        {
            char d[16];
            Ui::SampleBankEntryFolder(smp_banks_[face][f], d, sizeof(d));
            if(strcasecmp(d, folder) != 0)
                continue;
            const int n = SmpNames(face, f);
            for(int i = 0; i < n; i++)
                if(strcasecmp(smp_names_[i], name) == 0)
                    return f * kSmpPerFolder + i + 1;
            return 0;
        }
        return 0;
    }
    // What's loaded, as "FOLDER/name" (empty: nothing from the card).
    static void SmpLoadedRef(Ui* u, int face, char* out, size_t size)
    {
        if(face)
            snprintf(out, size, "%s", u->sample_synth_drum_kit_ref_);
        else if(u->sample_synth_voice_source_ == Ui::SampleSynthVoiceSource::Imported
                && u->sample_synth_voice_sound_name_[0] != '\0')
            snprintf(out, size, "%s/%s", u->sample_synth_voice_sound_category_,
                     u->sample_synth_voice_sound_name_);
        else
            snprintf(out, size, "%s",
                     u->sample_synth_voice_source_ == Ui::SampleSynthVoiceSource::Captured ? "*" : "");
    }
    // A cheap stand-in for what's loaded, to notice a change (no card reads).
    static int SmpLoadedKey(Ui* u, int face)
    {
        char ref[PerformanceStore::kMaxSampleSynthKitRefLen + PerformanceStore::kMaxSampleSynthWavNameLen + 2];
        SmpLoadedRef(u, face, ref, sizeof(ref));
        uint32_t h = 2166136261u;
        for(const char* c = ref; *c; c++)
            h = (h ^ (uint8_t)*c) * 16777619u;
        return ref[0] ? (int)(h & 0x1FFFFF) | 1 : 0;
    }
    static int SmpLoadedSlot(Ui* u, int face)
    {
        char ref[PerformanceStore::kMaxSampleSynthKitRefLen + PerformanceStore::kMaxSampleSynthWavNameLen + 2];
        SmpLoadedRef(u, face, ref, sizeof(ref));
        char* slash = strchr(ref, '/');
        if(!slash)
            return 0;
        *slash = '\0';
        return SmpFind(face, ref, slash + 1);
    }
    // Loads as the Preset page does, into SMPVO or SMPDR whichever the
    // Pod's pages are showing, then puts those back.
    static void SmpLoad(Ui* u, int face, int slot)
    {
        const int f = (slot - 1) / kSmpPerFolder, i = (slot - 1) % kSmpPerFolder;
        if(slot < 1 || i >= SmpNames(face, f))
            return;
        char folder[16];
        Ui::SampleBankEntryFolder(smp_banks_[face][f], folder, sizeof(folder));
        const Ui::SampleSynthMode was = u->sample_synth_mode_;
        u->SelectSampleFace(face ? Ui::SampleSynthMode::Drum : Ui::SampleSynthMode::Voice);
        if(face)
        {
            char ref[PerformanceStore::kMaxSampleSynthKitRefLen];
            snprintf(ref, sizeof(ref), "%s/%s", folder, smp_names_[i]);
            u->LoadSampleSynthKitByRef(ref);
        }
        else
        {
            u->sample_synth_capture_unsaved_ = false; // the capture is being replaced
            u->LoadSampleSynthFileIntoEngine(folder, smp_names_[i]);
        }
        u->SelectSampleFace(was);
    }

    static EnsembleSynth* Ens(Ui* u, int e) { return u->ensemble_engines_[e == MidiSequencer::kOrgan ? 1 : 0]; }
    // Runs f with Ensemble (0) or Organ (1) on the Pod's pages, then puts
    // back whichever they were showing.
    template <typename F>
    static void WithEnsemble(Ui* u, int which, F f)
    {
        const int was = u->ensemble_active_;
        u->SelectEnsembleEngine(which);
        f();
        u->SelectEnsembleEngine(was);
    }
    static void Refresh(Ui* u, int e)
    {
        if(Dexed(e))
            return DexedRefresh(u);
        if(Sampler(e))
            return SmpRefresh(u, SmpFace(e));
        if(Grains(e))
            return GrRefresh();
        if(Perf(e))
            return PfRefresh();
        const int l = UserList(e);
        if(e == MidiSequencer::kSupersaw)
            user_count_[l] = PerformanceStore::ListSupersawPresets(user_[l], kMaxUser);
        else
            WithEnsemble(u, l, [&] {
                user_count_[l] = PerformanceStore::ListEnsemblePresets(user_[l], kMaxUser);
            });
    }
    static int Folders(Ui* u, int e)
    {
        return Dexed(e)     ? DexedFolders(u)
               : Sampler(e) ? smp_count_[SmpFace(e)]
               : Grains(e)  ? GrFolders()
               : Perf(e)    ? pf_group_count_
                            : 2;
    }
    static int Factory(Ui* u, int e)
    {
        return e == MidiSequencer::kSupersaw ? SupersawSynth::GetNumFactoryPresets()
                                             : Ens(u, e)->GetNumFactoryPresets();
    }
    static int FactoryBase(int e) { return e == MidiSequencer::kSupersaw ? Ui::kSswFactoryBase : Ui::kEnsembleFactorySlotBase; }
    static int Folder(Ui* u, int e, int f, int* kind, const char** name)
    {
        if(Dexed(e))
            return DexedFolder(u, f, kind, name);
        if(Grains(e))
            return GrFolder(f, kind, name);
        if(Perf(e))
            return PfFolder(f, kind, name);
        if(Sampler(e))
        {
            static char label[20];
            const int   face = SmpFace(e);
            Ui::SampleBankEntry b = smp_banks_[face][f];
            const int   items = b.items;
            b.items           = -1; // "Sounds 2", without "(N free)"
            Ui::SampleBankEntryLabel(b, label, sizeof(label));
            *kind = smp_kind_[face][f];
            *name = label;
            return items < 0 ? 0 : items;
        }
        *kind = f == 0 ? 1 : 3;
        *name = f == 0 ? "Factory" : "User";
        return f == 0 ? Factory(u, e) : user_count_[UserList(e)];
    }
    static int SlotAt(Ui* u, int e, int f, int i)
    {
        if(Dexed(e))
            return DexedSlotAt(u, f, i);
        if(Grains(e))
            return GrSlotAt(f, i);
        if(Perf(e))
            return i >= 0 && i < PfItems(f) ? pf_items_[i] : -1;
        if(Sampler(e))
            return i >= 0 && i < SmpNames(SmpFace(e), f) ? f * kSmpPerFolder + i + 1 : -1;
        int         kind;
        const char* name;
        if(i < 0 || f < 0 || f > 1 || i >= Folder(u, e, f, &kind, &name))
            return -1;
        return f == 0 ? FactoryBase(e) + i : user_[UserList(e)][i];
    }
    static int FolderOf(Ui* u, int e, int slot)
    {
        if(Dexed(e))
            return DexedFolderOf(u, slot);
        if(Grains(e))
            return slot < 1 ? -1 : slot >= kGrUser ? GrFolders() - 1 : (slot - 1) / kGrPerFolder;
        if(Perf(e))
            return PfFolderOf(slot);
        if(Sampler(e))
            return slot < 1 ? -1 : (slot - 1) / kSmpPerFolder;
        return slot < 1 ? -1 : slot >= FactoryBase(e) ? 0 : 1;
    }
    static void Name(Ui* u, int e, int slot, char* out, size_t size)
    {
        if(Dexed(e))
            snprintf(out, size, "%s", DexedName(u, slot));
        else if(Grains(e))
            GrName(u, slot, out, size);
        else if(Perf(e))
        {
            if(slot >= 1)
                Ui::SlotLabel(false, slot, false, out, size); // its folder goes alongside
            else
                snprintf(out, size, "New");
        }
        else if(Sampler(e) && slot >= 1)
        {
            const int f = (slot - 1) / kSmpPerFolder, i = (slot - 1) % kSmpPerFolder;
            snprintf(out, size, "%s", i < SmpNames(SmpFace(e), f) ? smp_names_[i] : "?");
            const size_t len = strlen(out);
            if(len > 4 && strcasecmp(out + len - 4, ".wav") == 0)
                out[len - 4] = '\0';
        }
        else if(Sampler(e))
            u->LiveSnapEngineName(e == MidiSequencer::kSmpdr ? 6 : 3, out, size); // Empty / Capture
        else if(slot < 1)
            snprintf(out, size, "New");
        else if(slot >= FactoryBase(e))
            snprintf(out, size, "%s",
                     e == MidiSequencer::kSupersaw
                         ? SupersawSynth::GetFactoryPresetName(slot - Ui::kSswFactoryBase)
                         : Ens(u, e)->GetFactoryPresetName(slot - Ui::kEnsembleFactorySlotBase));
        else
            snprintf(out, size, "%s%d",
                     e == MidiSequencer::kSupersaw ? "SSAW" : e == MidiSequencer::kOrgan ? "ORGN" : "ENSM",
                     slot);
    }
    static int Loaded(Ui* u, int e)
    {
        if(Dexed(e))
            return DexedLoaded(u, e == MidiSequencer::kDexedB ? 1 : 0);
        if(Grains(e))
            return GrLoaded(u);
        if(Perf(e))
            return u->loaded_slot_ < 0 ? 0 : u->loaded_slot_;
        if(Sampler(e))
            return SmpLoadedSlot(u, SmpFace(e));
        if(e == MidiSequencer::kSupersaw)
            return u->ssw_loaded_slot_;
        const int l = UserList(e);
        return u->ensemble_active_ == l ? u->ensemble_loaded_preset_slot_ : u->ensemble_parked_slot_;
    }
    // What's loaded, cheaply (no card reads): notices a change.
    static int LoadedKey(Ui* u, int e)
    {
        return Sampler(e) ? SmpLoadedKey(u, SmpFace(e)) : Grains(e) ? GrLoadedKey(u) : Loaded(u, e);
    }
    // Loads a sound as the engine's Preset page does.
    static void Load(Ui* u, int e, int slot)
    {
        if(Dexed(e))
            DexedLoad(u, e == MidiSequencer::kDexedB ? 1 : 0, slot);
        else if(Grains(e))
            GrLoad(u, slot);
        else if(Perf(e))
        {
            if(PerformanceStore::ValidSlot(slot))
                u->TriggerLoad(slot);
        }
        else if(Sampler(e))
            SmpLoad(u, SmpFace(e), slot);
        else if(e == MidiSequencer::kSupersaw)
            u->LoadSupersawSlot(slot);
        else
            WithEnsemble(u, UserList(e), [&] { u->LoadEnsembleSlot(slot); });
    }
};

namespace
{
// The engines the editor shows, one after another in the Pod's order,
// then the Pod's own settings: a setting's number is its place in them all.
struct Group
{
    const char*    name;
    const Setting* table;
    int            count;
    void*          engine;
};
#define ROWS(t) (int)(sizeof(t) / sizeof(t[0]))
constexpr int kNumGroups = 12;
Group         g_groups[kNumGroups] = {
    {"Grains", kGrains, ROWS(kGrains), nullptr},
    {"Dexed A", kDexed, ROWS(kDexed), nullptr},
    {"Dexed B", kDexed, ROWS(kDexed), nullptr},
    {"Ensemble", kEnsemble, ROWS(kEnsemble), nullptr},
    {"Organ", kOrgan, ROWS(kOrgan), nullptr},
    {"Supersaw", kSupersaw, ROWS(kSupersaw), nullptr},
    {"SMPVO", kSmpvo, ROWS(kSmpvo), nullptr},
    {"SMPDR", kSmpdr, ROWS(kSmpdr), nullptr},
    {"Global", EditorUi::kGlobal, ROWS(EditorUi::kGlobal), nullptr},
    {"Mixer", EditorUi::kMixer, ROWS(EditorUi::kMixer), nullptr},
    {"FX", EditorUi::kFx, ROWS(EditorUi::kFx), nullptr},
    {"Arp", EditorUi::kArp, ROWS(EditorUi::kArp), nullptr},
};
constexpr int kCount = ROWS(kGrains) + 2 * ROWS(kDexed) + ROWS(kEnsemble) + ROWS(kOrgan)
                       + ROWS(kSupersaw) + ROWS(kSmpvo) + ROWS(kSmpdr) + ROWS(EditorUi::kGlobal)
                       + ROWS(EditorUi::kMixer) + ROWS(EditorUi::kFx) + ROWS(EditorUi::kArp);
#undef ROWS

// Setting i: its row and its engine.
const Setting* Find(int i, void** engine)
{
    for(const Group& g : g_groups)
    {
        if(i < g.count)
        {
            *engine = g.engine;
            return &g.table[i];
        }
        i -= g.count;
    }
    return nullptr;
}
const char* GroupOf(int i)
{
    for(const Group& g : g_groups)
    {
        if(i < g.count)
            return g.name;
        i -= g.count;
    }
    return "";
}

// --- State -----------------------------------------------------------------

SupersawSynth* g_ssw  = nullptr;
void (*g_send)(const uint8_t*, size_t) = nullptr;
size_t (*g_room)()                     = nullptr;
bool     g_connected = false;    // an editor has said hello, and been heard lately
uint32_t g_now = 0, g_heard = 0;  // ms: now, and when the editor last spoke
constexpr uint32_t kGiveUpMs = 75000; // past Chrome's slowest background timers
// Each setting's value as last sent (SDRAM: SRAM is short).
__attribute__((section(".sdram_bss"))) uint32_t g_last[kCount];

// Requests from the MIDI loop, for Update().
constexpr int     kQueue = 16, kMsg = 16;
uint8_t           g_q[kQueue][kMsg];
uint8_t           g_q_len[kQueue];
volatile uint32_t g_q_head = 0, g_q_tail = 0;

constexpr uint8_t kId[3]  = {0x7D, 0x50, 0x5A};
constexpr uint8_t kVersion = 3; // 2: descriptions name the engine; 3: and a number's lowest value

// A setting's value as sent: a level's 0..1000000, else its step from lo.
uint32_t Encoded(int i)
{
    void*          e;
    const Setting& p = *Find(i, &e);
    const float    v = p.get(e, p.arg);
    if(p.kind == kLevel)
    {
        const float c = v < 0.f ? 0.f : (v > 1.f ? 1.f : v);
        // A kit with or without a Release shows it differently: a bit above
        // the ones that are sent, so the change goes out.
        const uint32_t none = p.show == DrumRelease && !((SS*)e)->UsesRelease() ? 1u << 31 : 0;
        return (uint32_t)(c * 1000000.f + 0.5f) | none;
    }
    const int step = (int)(v + (v >= 0.f ? 0.5f : -0.5f)) - p.lo;
    return step < 0 ? 0 : (uint32_t)step;
}

// The message being built: F0, the ID, then the command's bytes.
uint8_t g_out[128];
size_t  g_n = 0;

void Begin(uint8_t command)
{
    g_out[0] = 0xF0;
    memcpy(g_out + 1, kId, 3);
    g_out[4] = command;
    g_n      = 5;
}
void Byte(uint32_t b)
{
    if(g_n < sizeof(g_out) - 1)
        g_out[g_n++] = (uint8_t)(b & 0x7F);
}
void Num14(uint32_t v)
{
    Byte(v);
    Byte(v >> 7);
}
void Num21(uint32_t v)
{
    Byte(v);
    Byte(v >> 7);
    Byte(v >> 14);
}
void Text(const char* t)
{
    for(; *t && g_n < sizeof(g_out) - 2; t++)
        Byte((uint8_t)*t);
    Byte(0);
}
void End()
{
    g_out[g_n++] = 0xF7;
    if(g_send)
        g_send(g_out, g_n);
}

void SendValue(int i)
{
    void*          e;
    const Setting& p = *Find(i, &e);
    char           shown[24];
    shown[0] = '\0';
    p.show(e, p.arg, shown, sizeof(shown));
    g_last[i] = Encoded(i);
    Begin(0x06);
    Num14((uint32_t)i);
    Num21(g_last[i]);
    Text(shown);
    End();
}

void Describe(int i)
{
    void*          e;
    const Setting& p     = *Find(i, &e);
    const int      steps = p.kind == kLevel ? 0 : p.hi - p.lo + 1;
    Begin(0x04);
    Num14((uint32_t)i);
    Byte(p.kind);
    Num14((uint32_t)steps);
    Num14((uint32_t)(p.lo + 8192)); // a number's lowest value, so it can be typed
    Text(GroupOf(i));
    Text(p.page);
    Text(p.name);
    Text(p.choices);
    End();
}

uint32_t Read14(const uint8_t* b)
{
    return (uint32_t)b[0] | (uint32_t)b[1] << 7;
}

// FNV-1a, for telling when something changed.
uint32_t Mix(uint32_t h, uint32_t v)
{
    return (h ^ v) * 16777619u;
}

// --- Grains' sound --------------------------------------------------------------
// Worked out a piece per main-loop pass when the sound changes (a capture,
// a load, a trim), so no single pass takes long.

constexpr int kWaveCols = 1000, kWaveChunk = 50;
GranularEngine* g_grains = nullptr;
__attribute__((section(".sdram_bss"))) uint8_t g_wave[kWaveCols][2]; // min, max
const float* g_wave_src   = nullptr; // the sound worked out (or being)
size_t       g_wave_len   = 0;
uint32_t     g_wave_sum   = 0; // of the Pod's own small waveform, which a new sound redraws
int          g_wave_col   = kWaveCols; // next slice to work out; kWaveCols = done
uint32_t     g_wave_ver   = 0;
bool         g_wave_told  = true; // the editor knows the latest
bool         g_pointers   = false; // the editor wants the pointers
uint32_t     g_pointers_at = 0;

uint8_t WaveByte(float v)
{
    v = v < -1.f ? -1.f : (v > 1.f ? 1.f : v);
    return (uint8_t)(63.f + v * 63.f + (v >= 0.f ? 0.5f : -0.5f));
}

void WaveWork()
{
    if(!g_grains)
        return;
    const float* src = g_grains->GetSourceL();
    const size_t len = g_grains->GetSourceLen();
    // A load can reuse the buffer at the same length: the Pod's own small
    // waveform (recomputed with every new sound) tells them apart.
    uint32_t     sum   = 2166136261u;
    const float* peaks = g_grains->GetWaveformPeaks();
    for(int c = 0; c < GranularEngine::kWaveformCols; c++)
        sum = Mix(sum, (uint32_t)(peaks[c] * 65535.f));
    if(src != g_wave_src || len != g_wave_len || sum != g_wave_sum)
    {
        g_wave_src = src;
        g_wave_len = len;
        g_wave_sum = sum;
        g_wave_col = 0;
        g_wave_ver++;
        g_wave_told = false;
    }
    // About 24k samples a pass.
    for(int budget = 0; g_wave_col < kWaveCols && budget < 24000;)
    {
        const size_t a = (size_t)g_wave_col * len / kWaveCols;
        size_t       b = (size_t)(g_wave_col + 1) * len / kWaveCols;
        if(b <= a)
            b = a + 1;
        float lo = 0.f, hi = 0.f;
        if(src && len)
            for(size_t i = a; i < b && i < len; i++)
            {
                const float v = src[i];
                lo            = v < lo ? v : lo;
                hi            = v > hi ? v : hi;
            }
        g_wave[g_wave_col][0] = WaveByte(lo);
        g_wave[g_wave_col][1] = WaveByte(hi);
        budget += (int)(b - a);
        g_wave_col++;
    }
}

void SendWaveState()
{
    Begin(0x31);
    Byte(g_wave_col >= kWaveCols ? 1 : 0);
    Num14(g_wave_ver);
    Num14((uint32_t)kWaveCols);
    Num21((uint32_t)g_wave_len);
    End();
}

void SendWave(int k)
{
    Begin(0x33);
    Num14(g_wave_ver);
    Num14((uint32_t)k);
    for(int c = k; c < k + kWaveChunk && c < kWaveCols; c++)
    {
        Byte(g_wave[c][0]);
        Byte(g_wave[c][1]);
    }
    End();
}

void WaveNews()
{
    if(!g_wave_told && g_wave_col >= kWaveCols)
    {
        g_wave_told = true;
        Begin(0x36);
        End();
    }
    if(!g_pointers || !g_grains || g_now - g_pointers_at < 66)
        return;
    g_pointers_at = g_now;
    float p[8];
    const int n = g_grains->GetVoicePointers01(p, 8);
    Begin(0x35);
    Byte((uint32_t)n);
    for(int k = 0; k < n; k++)
        Num14((uint32_t)(p[k] * 16383.f + 0.5f));
    End();
}

// --- The MIDI tracks ----------------------------------------------------------

using Seq = MidiSequencer;

Seq* g_seq = nullptr;
int (*g_loop_bars)() = nullptr;
void (*g_preview)(int, int, int) = nullptr;
void (*g_key)(int, int, int, int)  = nullptr;
void (*g_control)(int, int, int, int) = nullptr;
#ifdef CPU_AUDIT
void (*g_audit)(int, int, uint32_t*, int*) = nullptr; // see cpu_audit.cpp
#endif
int      g_watch = -1;          // the track the editor shows
uint32_t g_seen[Seq::kTracks];  // each track's version as last told
uint32_t g_watch_pos = 0xFFFFFFFF;
uint32_t g_updates   = 0;

// A note: its on and off events as one.
struct Note
{
    uint32_t tick, len;
    uint8_t  note, vel, roll;
};

// The copy a read of a track's notes comes from, so the chunks agree
// (SDRAM: there's no room in SRAM).
__attribute__((section(".sdram_bss"))) Seq::Event g_ev[Seq::kMaxEvents];
__attribute__((section(".sdram_bss"))) Note       g_notes[Seq::kMaxEvents / 2];
int      g_note_count = 0;
int      g_snap_track = -1;
uint32_t g_snap_version = 0;

uint32_t TrackLen(int t)
{
    return Seq::TrackTicksFor(g_seq->GetLengthIndex(t), g_loop_bars());
}

// Each note on with its length, as the Pod's grid reads them: its note
// off is the next event of that pitch (none, or struck again first: one
// step).
int PairNotes(const Seq::Event* ev, int n, uint32_t len_ticks, uint32_t step, Note* out, int max)
{
    int found = 0;
    for(int i = 0; i < n && found < max; i++)
    {
        if(ev[i].velocity == 0)
            continue;
        Note nt{ev[i].tick, step, ev[i].note, ev[i].velocity, (uint8_t)(ev[i].roll < 2 ? 1 : ev[i].roll)};
        for(int k = 1; k < n; k++)
        {
            const Seq::Event& e = ev[(i + k) % n];
            if(e.note != nt.note)
                continue;
            if(e.velocity == 0)
            {
                nt.len = (e.tick + len_ticks - nt.tick) % len_ticks;
                if(nt.len == 0)
                    nt.len = len_ticks;
            }
            break;
        }
        out[found++] = nt;
    }
    return found;
}

// Changes whenever the track's settings, state or pattern do (and, with
// notes, any of its notes).
uint32_t Version(int t, bool notes)
{
    uint32_t h = 2166136261u;
    h = Mix(h, (uint32_t)g_seq->GetEngine(t));
    h = Mix(h, (uint32_t)g_seq->GetState(t));
    h = Mix(h, TrackLen(t));
    h = Mix(h, (uint32_t)g_seq->GetQuantIndex(t));
    h = Mix(h, (uint32_t)g_seq->GetPattern(t) << 8 | (uint32_t)(g_seq->GetNextPattern(t) + 1));
    for(int p = 0; p < Seq::kPatterns; p++)
        h = Mix(h, g_seq->PatternHasNotes(t, p));
    h           = Mix(h, (uint32_t)g_seq->GetSwing(t) << 8 | (uint32_t)(g_seq->GetTranspose(t) + 64));
    const int n = g_seq->GetEventCount(t);
    h           = Mix(h, (uint32_t)n);
    if(notes)
    {
        const Seq::Event* ev = g_seq->GetEvents(t);
        for(int i = 0; i < n; i++)
            h = Mix(h, ev[i].tick << 9 ^ (uint32_t)ev[i].note << 1 ^ (uint32_t)ev[i].velocity << 16
                           ^ (uint32_t)ev[i].roll << 24);
    }
    return h & 0x3FFF;
}

void SendInfo(int t)
{
    uint32_t has = 0;
    for(int p = 0; p < Seq::kPatterns; p++)
        if(g_seq->PatternHasNotes(t, p))
            has |= 1u << p;
    Begin(0x11);
    Byte((uint32_t)t);
    Byte((uint32_t)g_seq->GetEngine(t));
    Byte((uint32_t)g_seq->GetState(t));
    Num21(TrackLen(t));
    Num21(Seq::GridTicks(g_seq->GetQuantIndex(t)));
    Byte((uint32_t)g_seq->GetLengthIndex(t));
    Byte((uint32_t)g_seq->GetQuantIndex(t));
    Byte((uint32_t)g_seq->GetPattern(t));
    Byte((uint32_t)(g_seq->GetNextPattern(t) + 1));
    Num14(has);
    Num14(Version(t, true));
    Byte((uint32_t)g_seq->GetSwing(t));
    Byte((uint32_t)(g_seq->GetTranspose(t) + Seq::kMaxTranspose));
    End();
}

void Snapshot(int t)
{
    g_snap_track   = t;
    g_snap_version = Version(t, true);
    // In pieces, so interrupts are never off for long.
    int n = 0, got;
    while(n < Seq::kMaxEvents && (got = g_seq->CopyEvents(t, n, g_ev + n, 64)) > 0)
        n += got;
    g_note_count = PairNotes(g_ev, n, TrackLen(t), Seq::GridTicks(g_seq->GetQuantIndex(t)), g_notes,
                             Seq::kMaxEvents / 2);
}

void SendNotes(int t, int k)
{
    if(k == 0 || t != g_snap_track)
        Snapshot(t);
    Begin(0x13);
    Byte((uint32_t)t);
    Num14(g_snap_version);
    Num14((uint32_t)g_note_count);
    Num14((uint32_t)k);
    for(int i = k; i < g_note_count && i < k + 12; i++)
    {
        Num21(g_notes[i].tick);
        Num21(g_notes[i].len);
        Byte(g_notes[i].note);
        Byte(g_notes[i].vel);
        Byte(g_notes[i].roll);
    }
    End();
}

uint32_t Read21(const uint8_t* b)
{
    return (uint32_t)b[0] | (uint32_t)b[1] << 7 | (uint32_t)b[2] << 14;
}

// A note as it is now (not the copy), by its exact start.
bool FindLive(int t, uint32_t tick, uint8_t note, Note* out)
{
    const Seq::Event* ev = g_seq->GetEvents(t);
    const int         n  = g_seq->GetEventCount(t);
    for(int i = 0; i < n; i++)
        if(ev[i].velocity > 0 && ev[i].note == note && ev[i].tick == tick)
        {
            // Its length: its note off is the next event of its pitch.
            uint32_t len = Seq::GridTicks(g_seq->GetQuantIndex(t)), L = TrackLen(t);
            for(int k = 1; k < n; k++)
            {
                const Seq::Event& e = ev[(i + k) % n];
                if(e.note != note)
                    continue;
                if(e.velocity == 0)
                {
                    len = (e.tick + L - tick) % L;
                    if(len == 0)
                        len = L;
                }
                break;
            }
            *out = Note{tick, len, note, ev[i].velocity, (uint8_t)(ev[i].roll < 2 ? 1 : ev[i].roll)};
            return true;
        }
    return false;
}

// m: the command's bytes after the command itself.
void HandleTrack(uint8_t command, const uint8_t* m, size_t len)
{
    if(!g_seq || len < 1)
        return;
    const int t = m[0];
    if(command == 0x14)
    {
        g_watch     = t < Seq::kTracks ? t : -1;
        g_watch_pos = 0xFFFFFFFF;
        return;
    }
    if(t >= Seq::kTracks)
        return;
    const uint32_t L = TrackLen(t);
    switch(command)
    {
        case 0x10: SendInfo(t); break;
        case 0x12:
            if(len >= 3)
                SendNotes(t, (int)Read14(m + 1));
            break;
        case 0x18: // t tick note vel len
            if(len >= 9 && m[5] > 0)
            {
                g_seq->RequestAddNote(t, Read21(m + 1) % L, m[4], m[5], Read21(m + 6), L);
                if(g_preview)
                    g_preview(g_seq->GetEngine(t), m[4], m[5]);
            }
            break;
        case 0x19:
            if(len >= 5)
                g_seq->RequestDeleteNote(t, (int32_t)Read21(m + 1), (int32_t)Read21(m + 1) + 1, m[4], L);
            break;
        case 0x1A:
            if(len >= 6)
                g_seq->RequestSetVelocity(t, (int32_t)Read21(m + 1), (int32_t)Read21(m + 1) + 1, m[4],
                                          m[5], L);
            break;
        case 0x1B:
            if(len >= 8)
                g_seq->RequestSetLength(t, (int32_t)Read21(m + 1), (int32_t)Read21(m + 1) + 1, m[4],
                                        Read21(m + 5), L);
            break;
        case 0x1C:
            if(len >= 6)
                g_seq->RequestSetRoll(t, (int32_t)Read21(m + 1), (int32_t)Read21(m + 1) + 1, m[4],
                                      m[5], L);
            break;
        case 0x1D: // t tick note tick2 note2
        {
            if(len < 9)
                break;
            const uint32_t from = Read21(m + 1), to = Read21(m + 5) % L;
            Note           nt, there;
            // Not onto another note (adding there would fail, losing it).
            if(!FindLive(t, from, m[4], &nt) || FindLive(t, to, m[8], &there))
                break;
            g_seq->RequestDeleteNote(t, (int32_t)from, (int32_t)from + 1, m[4], L);
            g_seq->RequestAddNote(t, to, m[8], nt.vel, nt.len, L);
            if(nt.roll > 1)
                g_seq->RequestSetRoll(t, (int32_t)to, (int32_t)to + 1, m[8], nt.roll, L);
            break;
        }
        case 0x1E:
            if(len >= 2 && m[1] < Seq::kPatterns)
                g_seq->RequestPattern(t, m[1]);
            break;
        case 0x24: g_seq->RequestTap(t); break; // play/pause, as B1 on the Pod
        case 0x1F:
            if(len >= 2 && g_preview)
                g_preview(g_seq->GetEngine(t), m[1], 100);
            break;
        case 0x20: // t which value -- as the Pod's track pages set them
        {
            if(len < 3)
                break;
            const int v = m[2];
            switch(m[1])
            {
                case 0:
                    if(v < Seq::kNumEngines)
                        g_seq->SetEngine(t, v);
                    break;
                case 1:
                {
                    int li = v < Seq::kNumLengths ? v : Seq::kNumLengths - 1;
                    while(li > 0 && !Seq::LengthFits(li, g_loop_bars()))
                        li--;
                    g_seq->SetLengthIndex(t, li);
                    break;
                }
                case 2:
                    if(v < Seq::kNumQuant)
                        g_seq->SetQuantIndex(t, v);
                    break;
                case 3: g_seq->SetSwing(t, v > 100 ? 100 : v); break;
                case 4:
                    if(v <= 2 * Seq::kMaxTranspose)
                        g_seq->SetTranspose(t, g_seq->GetPattern(t), v - Seq::kMaxTranspose);
                    break;
                default: break;
            }
            break;
        }
        default: break;
    }
}

// Every 20 or so main-loop passes: tell the editor what changed, and
// where the shown track is.
void TrackNews()
{
    if(!g_seq || ++g_updates % 20 != 0)
        return;
    for(int t = 0; t < Seq::kTracks; t++)
    {
        const uint32_t v = Version(t, t == g_watch);
        if(v != g_seen[t])
        {
            g_seen[t] = v;
            Begin(0x16);
            Byte((uint32_t)t);
            End();
        }
    }
    if(g_watch >= 0)
    {
        const Seq::State st = g_seq->GetState(g_watch);
        const uint32_t   pos = st == Seq::State::Playing || st == Seq::State::Recording
                                   ? g_seq->GetPosTicks(g_watch)
                                   : 0x1FFFFF; // not moving: no playhead
        if(pos != g_watch_pos)
        {
            g_watch_pos = pos;
            Begin(0x15);
            Byte((uint32_t)g_watch);
            Num21(pos);
            End();
        }
    }
}

// Each engine's sounds (the editor's browser): the folders its Preset page
// lists. e is the engine in the sequencer's numbering (0 Grains, 1 Dexed A, 2 Dexed B,
// 3 Ensemble, 4 Organ, 5 SMPVO, 6 SMPDR, 7 Supersaw), or 8 for the
// Performances (Global:Perf's folders, a save by its slot number).
//   computer -> Pod
//     40 e k k             e's folders from the k'th
//     42 e f f k k         folder f's sounds from the k'th
//     44 e s s s           load sound s
//     46 e                 what e has loaded
//   Pod -> computer
//     41 e n n k k (kind c c name)...     n folders; each its kind (0 Roms,
//                                         1 factory, 2 an import, 3 User;
//                                         SMPVO 0 Sounds, 1 Captured,
//                                         2 Multi; SMPDR 0 Kits, 1 Breaks;
//                                         Grains 0 Starter, 1 Captured,
//                                         2 User; Performances 0 Demos,
//                                         1 Earlier, 2 a bank),
//                                         count and name, 4 a message
//     43 e f f n n k k (s s s name)...    folder f's n sounds, 5 a message
//     47 e s s s f f name                 e's sound, its folder (16383:
//                                         none) -- an answer to 44/46, and
//                                         unasked when it changes on the Pod
Ui* g_ui = nullptr;
constexpr int kEngines = EditorUi::kPerf + 1; // and the Performances
int g_sound_seen[kEngines] = {-2, -2, -2, -2, -2, -2, -2, -2, -2}; // what the editor was last told

void SendLoaded(int e)
{
    const int slot = EditorUi::Loaded(g_ui, e);
    const int f    = EditorUi::FolderOf(g_ui, e, slot);
    char      name[24];
    EditorUi::Name(g_ui, e, slot, name, sizeof(name));
    g_sound_seen[e] = EditorUi::LoadedKey(g_ui, e);
    Begin(0x47);
    Byte((uint32_t)e);
    Num21((uint32_t)(slot < 0 ? 0 : slot));
    Num14((uint32_t)(f < 0 ? 16383 : f));
    Text(name);
    End();
}

void HandleSounds(uint8_t command, const uint8_t* m, size_t len)
{
    if(!g_ui || len < 1 || m[0] >= kEngines || !EditorUi::Browsable(g_ui, m[0]))
        return;
    const int e = m[0];
    m++;
    len--;
    char name[24];
    if(command == 0x40 && len >= 2)
    {
        const int k0 = (int)Read14(m);
        if(k0 == 0)
            EditorUi::Refresh(g_ui, e); // the card's saves and imports, fresh
        const int n = EditorUi::Folders(g_ui, e);
        Begin(0x41);
        Byte((uint32_t)e);
        Num14((uint32_t)n);
        Num14((uint32_t)k0);
        for(int k = k0; k < n && k < k0 + 4; k++)
        {
            int         kind;
            const char* folder;
            const int   count = EditorUi::Folder(g_ui, e, k, &kind, &folder);
            Byte((uint32_t)kind);
            Num14((uint32_t)count);
            Text(folder);
        }
        End();
    }
    else if(command == 0x42 && len >= 4)
    {
        const int   f = (int)Read14(m), k0 = (int)Read14(m + 2);
        int         kind;
        const char* folder;
        const int   n = f < EditorUi::Folders(g_ui, e) ? EditorUi::Folder(g_ui, e, f, &kind, &folder) : 0;
        Begin(0x43);
        Byte((uint32_t)e);
        Num14((uint32_t)f);
        Num14((uint32_t)n);
        Num14((uint32_t)k0);
        for(int k = k0; k < n && k < k0 + 5; k++)
        {
            const int slot = EditorUi::SlotAt(g_ui, e, f, k);
            name[0]        = 0;
            if(slot >= 0)
                EditorUi::Name(g_ui, e, slot, name, sizeof(name));
            Num21((uint32_t)(slot < 0 ? 0 : slot));
            Text(name);
        }
        End();
    }
    else if(command == 0x44 && len >= 3)
    {
        const int slot = (int)(m[0] | m[1] << 7 | m[2] << 14);
        if(slot >= 1)
            EditorUi::Load(g_ui, e, slot);
        SendLoaded(e);
    }
    else if(command == 0x46)
        SendLoaded(e);
}

// The song and the scenes (Home's Song and Scenes pages).
//   computer -> Pod
//     26                the song's state
//     28 k              its steps from the k'th
//     2A step           play the song from step (7F: stop), as B1 on the
//                       Song page
//     2C i              launch scene i at the loop's next start (again
//                       before then calls it off), as B1 on Scenes
//   Pod -> computer
//     27 mode step len playing+1 next+1 used used used looper ver ver
//                       mode 0 stopped, 1 playing, 2 recording; step the
//                       one playing; the scene playing and the one
//                       launched (0: none); used which of the 16 scenes
//                       have something (16 bits); looper 1 on; ver
//                       changes with the steps -- an answer to 26, and
//                       unasked when any of it changes
//     29 len k (scene repeats)...   up to 40 steps from the k'th
bool     g_song_asked = false;
uint32_t g_song_seen  = 0;

uint32_t SongSteps()
{
    const Song& song = EditorUi::SongOf(g_ui);
    uint32_t    h    = song.len;
    for(int i = 0; i < song.len; i++)
        h = Mix(h, (uint32_t)song.steps[i].scene << 8 | song.steps[i].repeats);
    return h & 0x3FFF;
}

uint32_t SongKey()
{
    uint32_t h = SongSteps();
    h = Mix(h, (uint32_t)EditorUi::SongMode(g_ui));
    h = Mix(h, (uint32_t)EditorUi::SongStepPlaying(g_ui));
    h = Mix(h, (uint32_t)(EditorUi::ScenePlaying(g_ui) + 1));
    h = Mix(h, (uint32_t)(EditorUi::SceneNext(g_ui) + 1));
    h = Mix(h, EditorUi::LooperOn(g_ui) ? 1u : 0u);
    for(int i = 0; i < kScenes; i++)
        h = Mix(h, EditorUi::SceneUsed(g_ui, i) ? 1u : 0u);
    return h;
}

void SendSong()
{
    uint32_t used = 0;
    for(int i = 0; i < kScenes; i++)
        if(EditorUi::SceneUsed(g_ui, i))
            used |= 1u << i;
    g_song_seen = SongKey();
    Begin(0x27);
    Byte((uint32_t)EditorUi::SongMode(g_ui));
    Byte((uint32_t)EditorUi::SongStepPlaying(g_ui));
    Byte((uint32_t)EditorUi::SongOf(g_ui).len);
    Byte((uint32_t)(EditorUi::ScenePlaying(g_ui) + 1));
    Byte((uint32_t)(EditorUi::SceneNext(g_ui) + 1));
    Num21(used);
    Byte(EditorUi::LooperOn(g_ui) ? 1 : 0);
    Num14(SongSteps());
    End();
}

void HandleSong(uint8_t command, const uint8_t* m, size_t len)
{
    if(!g_ui)
        return;
    if(command == 0x26)
    {
        g_song_asked = true;
        SendSong();
    }
    else if(command == 0x28 && len >= 1)
    {
        const Song& song = EditorUi::SongOf(g_ui);
        Begin(0x29);
        Byte(song.len);
        Byte(m[0]);
        for(int i = m[0]; i < song.len && i < m[0] + 40; i++)
        {
            Byte(song.steps[i].scene);
            Byte(song.steps[i].repeats);
        }
        End();
    }
    else if(command == 0x2A && len >= 1)
        EditorUi::SongPlay(g_ui, m[0] == 0x7F ? -1 : m[0]);
    else if(command == 0x2C && len >= 1)
        EditorUi::LaunchScene(g_ui, m[0]);
}

void HandleMessage(const uint8_t* m, size_t len)
{
    if(len < 4 || memcmp(m, kId, 3) != 0)
        return;
    const uint8_t command = m[3];
    g_heard               = g_now;
#ifdef CPU_AUDIT
    if(command == 0x62 && len >= 5 && g_audit) // the CPU audit (make CPU_AUDIT=1)
    {
        uint32_t out[32];
        int      n = 0;
        g_audit(m[4], len >= 6 ? m[5] : 0, out, &n);
        Begin(0x63);
        for(int i = 0; i < n; i++)
            Num21(out[i]);
        End();
        return;
    }
#endif
#ifdef CRASH_CATCH
    if(command == 0x64) // the last crash (make CRASH_CATCH=1): 64 the first half, 64 02 the second; 64 01 clears it
    {
        Begin(0x65);
        const int from = len >= 5 && m[4] == 2 ? 29 : 0;
        for(int i = from; i < from + 29; i++)
            Num21(CrashRead(i));
        End();
        if(len >= 5 && m[4] == 1)
            CrashClear();
        return;
    }
#endif
    if(command == 0x08) // still here
    {
        Begin(0x09);
        Byte(g_connected ? 1 : 0);
        End();
        if(!g_connected)
        {
            // It reads everything again: start from what it'll read.
            g_connected = true;
            for(int k = 0; k < kCount; k++)
                g_last[k] = Encoded(k);
        }
        return;
    }
    if(command == 0x01) // hello
    {
        // The editor asks for each value next; only later changes go unasked.
        g_connected = true;
        for(int k = 0; k < kCount; k++)
            g_last[k] = Encoded(k);
        g_watch      = -1;
        g_pointers   = false;
        g_song_asked = false;
        if(g_seq)
            for(int t = 0; t < Seq::kTracks; t++)
                g_seen[t] = Version(t, false);
        Begin(0x02);
        Byte(kVersion);
        Num14((uint32_t)kCount);
        End();
        return;
    }
    if(command == 0x38) // restart as a USB drive for the card, as Global:USB does
    {
        const char* no = g_ui ? EditorUi::DiskRefusal(g_ui) : "Not ready";
        Begin(0x39);
        Text(no ? no : "");
        End();
        if(!no)
        {
            System::Delay(50); // the answer out first
            UsbDevice::RestartIntoDisk();
        }
        return;
    }
    if(command == 0x30)
    {
        SendWaveState();
        return;
    }
    if(command == 0x32 && len >= 6)
    {
        SendWave((int)Read14(m + 4));
        return;
    }
    if(command == 0x34 && len >= 5)
    {
        g_pointers = m[4] != 0;
        return;
    }
    if(command == 0x26 || command == 0x28 || command == 0x2A || command == 0x2C)
    {
        HandleSong(command, m + 4, len - 4);
        return;
    }
    if(command >= 0x40 && command <= 0x46)
    {
        HandleSounds(command, m + 4, len - 4);
        return;
    }
    if(command >= 0x10)
    {
        HandleTrack(command, m + 4, len - 4);
        return;
    }
    if(len < 6)
        return;
    const int i = (int)Read14(m + 4);
    if(i >= kCount)
        return;
    if(command == 0x03)
        Describe(i);
    else if(command == 0x05)
        SendValue(i);
    else if(command == 0x07 && len >= 9)
    {
        void*          e;
        const Setting& p = *Find(i, &e);
        const uint32_t v = (uint32_t)m[6] | (uint32_t)m[7] << 7 | (uint32_t)m[8] << 14;
        if(p.kind == kLevel)
            p.set(e, p.arg, (float)(v > 1000000 ? 1000000 : v) / 1000000.f);
        else
        {
            const int hi = p.hi - p.lo;
            p.set(e, p.arg, (float)(p.lo + ((int)v > hi ? hi : (int)v)));
        }
        SendValue(i); // as the Pod has it now
    }
}

void Handle(const uint8_t* m, size_t len)
{
    // What may move a setting: a value, a track's edit, a sound or a scene.
    const uint8_t command = len >= 4 ? m[3] : 0;
    if(!g_ui || !(command == 0x07 || (command >= 0x10 && command < 0x60)))
    {
        HandleMessage(m, len);
        return;
    }
    const int      i      = command == 0x07 && len >= 6 ? (int)Read14(m + 4) : kCount;
    const uint32_t was    = i < kCount ? Encoded(i) : 0;
    const auto     before = EditorUi::KnobsBefore(g_ui);
    HandleMessage(m, len);
    EditorUi::KnobsAfter(g_ui, before, i < kCount && Encoded(i) != was);
}
} // namespace

namespace Editor
{
void Init(const Engines& e, void (*send)(const uint8_t* bytes, size_t n), size_t (*room)())
{
    void* const engines[kNumGroups] = {e.grains, e.dexed_a, e.dexed_b, e.ensemble, e.organ, e.supersaw,
                                       e.smpvo,  e.smpdr,   e.ui,      e.ui,       e.ui,    e.ui};
    for(int k = 0; k < kNumGroups; k++)
        g_groups[k].engine = engines[k];
    g_ssw    = e.supersaw;
    g_grains = e.grains;
    g_ui     = e.ui;
    g_send   = send;
    g_room   = room;
}

void InitTracks(MidiSequencer* seq, int (*loop_bars)(), void (*preview)(int engine, int note, int velocity))
{
    g_seq       = seq;
    g_loop_bars = loop_bars;
    g_preview   = preview;
}

void SetKeyboard(void (*key)(int kind, int target, int note, int velocity),
                 void (*control)(int kind, int target, int what, int value))
{
    g_key     = key;
    g_control = control;
}

#ifdef CPU_AUDIT
void SetAudit(void (*audit)(int op, int arg, uint32_t* out, int* n))
{
    g_audit = audit;
}
#endif

void Push(const uint8_t* data, size_t len)
{
    // A key: played now (Push() runs where the Pod's own MIDI is handled).
    if(len >= 8 && data[3] == 0x22 && memcmp(data, kId, 3) == 0)
    {
        if(g_key)
            g_key(data[4], data[5], data[6] & 0x7F, data[7] & 0x7F);
        return;
    }
    // Its wheels and pedal: the same.
    if(len >= 9 && data[3] == 0x23 && memcmp(data, kId, 3) == 0)
    {
        if(g_control)
            g_control(data[4], data[5], data[6], (data[7] & 0x7F) | (data[8] & 0x7F) << 7);
        return;
    }
    const uint32_t h = g_q_head;
    if(len > (size_t)kMsg || h - g_q_tail >= (uint32_t)kQueue)
        return; // not ours (too long), or full
    memcpy(g_q[h % kQueue], data, len);
    g_q_len[h % kQueue] = (uint8_t)len;
    g_q_head            = h + 1;
}

void Update(uint32_t now_ms)
{
    if(!g_ssw)
        return;
    g_now = now_ms;
    // Closing the editor says nothing: stop watching once it's quiet.
    if(g_connected && now_ms - g_heard > kGiveUpMs)
    {
        g_connected = false;
        g_watch     = -1;
        g_pointers  = false;
    }
    WaveWork();
    while(g_q_tail != g_q_head)
    {
        // A move is three of the sequencer's edits: leave the rest for
        // the next pass rather than overfill its queue.
        if(g_seq && g_seq->EditRoom() < 3)
            break;
        const uint32_t t = g_q_tail;
        Handle(g_q[t % kQueue], g_q_len[t % kQueue]);
        g_q_tail = t + 1;
    }
    // Changed on the Pod (or by anything else): tell the editor, while
    // there's room for a message and an answer after it (USB carries 48
    // bytes a frame; a Performance load changes hundreds of settings). What
    // waits goes out on a later pass: each is told by comparing with what
    // was last sent.
    const auto room = [] { return !g_room || g_room() >= 2 * sizeof(g_out); };
    if(g_connected)
    {
        for(int i = 0; i < kCount && room(); i++)
            if(Encoded(i) != g_last[i])
                SendValue(i);
        if(room())
            TrackNews();
        if(room())
            WaveNews();
        if(room() && g_song_asked && g_ui && SongKey() != g_song_seen)
            SendSong();
        // A sound loaded on the Pod: the browser follows.
        for(int e = 0; e < kEngines && g_ui && room(); e++)
            if(g_sound_seen[e] != -2 && EditorUi::LoadedKey(g_ui, e) != g_sound_seen[e])
                SendLoaded(e);
    }
}
} // namespace Editor
