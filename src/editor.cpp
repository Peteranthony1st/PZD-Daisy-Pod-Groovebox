#include "editor.h"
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
     SET(s->SetAttack01(S::kFilterEnv, v)), SHOW(Secs(S::EnvSeconds(s->GetAttack01(S::kFilterEnv)), o, n))},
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
     SET(s->SetAttack01(S::kAmpEnv, v)), SHOW(Secs(S::EnvSeconds(s->GetAttack01(S::kAmpEnv)), o, n))},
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
    {"Voice", "Portamento", kSwitch, 0, 1, "Off|On", 0, GET(s->GetPortamento() ? 1 : 0),
     SET(s->SetPortamento(v > 0.5f)), SHOW(snprintf(o, n, "%s", ""))},
    {"Voice", "Glide", kLevel, 0, 0, "", 0, GET(s->GetPortaTime01()), SET(s->SetPortaTime01(v)),
     SHOW(Secs(0.001f + s->GetPortaTime01() * 2.f, o, n))},
    {"Voice", "Voices", kNumber, 1, S::kMaxVoices, "", 0, GET(s->GetMaxVoices()), SET(s->SetMaxVoices((int)v)),
     SHOW(snprintf(o, n, "%d", s->GetMaxVoices()))},
    {"Voice", "Velocity", kLevel, 0, 0, "", 0, GET(s->GetVelSens01()), SET(s->SetVelSens01(v)),
     SHOW(s->GetVelSens01() > 0.f ? Pct(s->GetVelSens01(), o, n) : (void)snprintf(o, n, "Off"))},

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
#define ENV_ROWS(T, page)                                                                         \
    TLEVEL(T, page, "Attack", GetAttack01, SetAttack01, Secs(s->GetAttackSeconds(), o, n)),       \
    TLEVEL(T, page, "Decay", GetDecay01, SetDecay01, Secs(s->GetDecaySeconds(), o, n)),           \
    TLEVEL(T, page, "Sustain", GetSustain01, SetSustain01, Pct(s->GetSustain01(), o, n)),         \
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
    TLEVEL(G, "Grain", "Density", GetDensity01, SetDensity01, Hz(s->GetDensityHz(), o, n)),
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
};
constexpr Setting kSmpdr[] = {
    FILTER_ROWS(SS),
    ENV_ROWS(SS, "Env"),
    MIX_ROWS(SS),
    {"Setup", "Choke", kSwitch, 0, 1, "Off|On", 0, TGET(SS, s->GetMonoChoke() ? 1 : 0),
     TSET(SS, s->SetMonoChoke(v > 0.5f)), NoText},
    {"Setup", "Velocity", kLevel, 0, 0, "", 0, TGET(SS, s->GetVelSens01()), TSET(SS, s->SetVelSens01(v)),
     TSHOW(SS, s->GetVelSens01() > 0.f ? Pct(s->GetVelSens01(), o, n) : (void)snprintf(o, n, "Off"))},
};

#undef TGET
#undef TSET
#undef TSHOW
#undef TLEVEL
#undef FILTER_ROWS
#undef ENV_ROWS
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
             const int most = TempoClock::MaxBarsForBpm(u->tempo_->GetBpm());
             u->tempo_->SetBars((int)v < most ? (int)v : most);
         }),
         USHOW(snprintf(o, n, "%d", u->tempo_->GetBars()))},
        {"Tempo", "Metronome", kSwitch, 0, 1, "Off|On", 0, UGET(u->tempo_->IsMetronomeEnabled() ? 1 : 0),
         USET(u->tempo_->SetMetronomeEnabled(v > 0.5f)), NoText},
        {"Tempo", "Clock", kSwitch, 0, 1, "Int|Ext", 0, UGET(u->clock_external_ ? 1 : 0),
         USET(u->SetClockExternal(v > 0.5f)), NoText},
        {"Tempo", "Speed", kLevel, 0, 0, "", 0, UGET(u->project_speed01_), USET(u->SetProjectSpeed01(v)),
         USHOW({
             const int c = (int)(u->project_speed_ * 100.f + 0.5f);
             snprintf(o, n, "x%d.%02d", c / 100, c % 100);
         })},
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
    {col, "Mode", kSwitch, 0, 1, "Gen|Phrase", e, UGET(ArpR(u, a).mode), USET(ArpW(u, a).mode = (uint8_t)v), NoText}, \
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
     USET(ArpW(u, a).chord = (uint8_t)v), USHOW(snprintf(o, n, "%s", Arpeggiator::ChordName(ArpR(u, a).chord)))}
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
        return (uint32_t)(c * 1000000.f + 0.5f);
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

void Handle(const uint8_t* m, size_t len)
{
    if(len < 4 || memcmp(m, kId, 3) != 0)
        return;
    const uint8_t command = m[3];
    g_heard               = g_now;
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
        g_watch    = -1;
        g_pointers = false;
        if(g_seq)
            for(int t = 0; t < Seq::kTracks; t++)
                g_seen[t] = Version(t, false);
        Begin(0x02);
        Byte(kVersion);
        Num14((uint32_t)kCount);
        End();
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
} // namespace

namespace Editor
{
void Init(const Engines& e, void (*send)(const uint8_t* bytes, size_t n))
{
    void* const engines[kNumGroups] = {e.grains, e.dexed_a, e.dexed_b, e.ensemble, e.organ, e.supersaw,
                                       e.smpvo,  e.smpdr,   e.ui,      e.ui,       e.ui,    e.ui};
    for(int k = 0; k < kNumGroups; k++)
        g_groups[k].engine = engines[k];
    g_ssw    = e.supersaw;
    g_grains = e.grains;
    g_send   = send;
}

void InitTracks(MidiSequencer* seq, int (*loop_bars)(), void (*preview)(int engine, int note, int velocity))
{
    g_seq       = seq;
    g_loop_bars = loop_bars;
    g_preview   = preview;
}

void Push(const uint8_t* data, size_t len)
{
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
    // Changed on the Pod (or by anything else): tell the editor.
    if(g_connected)
    {
        for(int i = 0; i < kCount; i++)
            if(Encoded(i) != g_last[i])
                SendValue(i);
        TrackNews();
        WaveNews();
    }
}
} // namespace Editor
