#include "performance_store.h"
#include "svf_setup.h"
#include "dexed_sysex.h"
#include "dattorro_reverb.h"
#include <cstdio>
#include <cstring>
#include <cctype>
#include <strings.h>
#include <cstddef>
#include <cstdlib>
#include <math.h>
#include "per/sdmmc.h"
#include "sys/fatfs.h"
#include "ff_gen_drv.h"
#include "util/sd_diskio.h"
// FatFs's driver table (ff_gen_drv.c) and libDaisy's SD handle
// (per/sdmmc.cpp), for Remount().
extern "C" Disk_drvTypeDef disk;
extern SD_HandleTypeDef    hsd1;

using namespace daisy;

// ff.c (compiled into libdaisy.a with _USE_LFN enabled) calls these for
// every file operation, not just actual long-filename ones, and they're
// not provided by the prebuilt library -- normally they'd come from
// FatFs's option/unicode.c, but that's a large Unicode case-folding
// table we don't want to spend flash on. Every filename this firmware
// ever opens is a fixed, plain-ASCII 8.3 name ("PERF001.DAT", see
// SlotFilename() below), so a minimal ASCII-only stand-in is all that's
// ever actually exercised.
extern "C" WCHAR ff_convert(WCHAR chr, UINT dir)
{
    (void)dir;
    return chr < 0x80 ? chr : 0; // 0 = "unconvertible", fine for pure ASCII
}
extern "C" WCHAR ff_wtoupper(WCHAR chr)
{
    return (chr >= 'a' && chr <= 'z') ? (WCHAR)(chr - 0x20) : chr;
}

namespace PerformanceStore
{
namespace
{
daisy::SdmmcHandler   sdmmc;
daisy::FatFSInterface fsi;
bool                  card_ready = false;
// Whether this mount has been checked for old .snd multi-samples to
// convert -- see MigrateSndSoundsToMulti().
bool snd_migration_checked = false;

char last_error[24] = {};
void SetError(const char* step, FRESULT fr)
{
    snprintf(last_error, sizeof(last_error), "%s:%d", step, (int)fr);
    // The socket has no card-detect pin: a card that stops answering
    // (FR_DISK_ERR, FR_NOT_READY) has most likely been pulled out. Treat
    // it as gone, so every card page shows No SD card with its Retry and
    // nothing else tries the missing card in the meantime.
    if(fr == FR_DISK_ERR || fr == FR_NOT_READY)
        card_ready = false;
}
void ClearError()
{
    last_error[0] = '\0';
}

// Chunk size for streaming loop audio to/from the SD card -- small enough
// to keep progress updates responsive, large enough to not be dominated
// by per-call SD overhead.
constexpr UINT kChunkSamples = 4096;

// ImportAif()/ImportWav()'s own raw_buf chunk size -- deliberately
// separate from kChunkSamples above (which stays small for Export's own
// real-time-adjacent scratch buffers). Confirmed on real hardware: each
// f_read() chunk boundary corrupts several samples right at the start of
// the freshly-read buffer -- verified as a genuine hardware/SD-read
// artifact, not a decode or resampler logic bug (a faithful pure-
// software simulation of the exact same chunked-read structure, with no
// real SD/DMA involved, produces zero such defects; an independent
// reference decode of the same source file also shows nothing remotely
// close). Sized to cover a full real op-1 import (its own ~12-second
// recording ceiling, ~529,200 frames @44100Hz) in a single f_read(),
// which removes the chunk boundary itself rather than chasing the exact
// mechanism inside FatFs/the SD driver. Still a while loop below for any
// file that somehow exceeds this, just no longer the common case.
constexpr UINT kAudioDecodeChunkSamples = 600000;
// The raw-byte read buffer for ImportAif() and ImportWav() -- shared, since
// they never run at the same time; sized for ImportWav()'s widest case
// (stereo, 32-bit).
static uint8_t DSY_SDRAM_BSS g_decode_raw_buf[kAudioDecodeChunkSamples * 2 * 4];

// Save()/Load()/SaveGranularPreset()/LoadGranularPreset() used to stream
// their own raw audio to/from the SD card in chunks too, under their own
// separate kSdStreamChunkSamples constant -- unlike kChunkSamples above
// (also used by ExportWav()/ImportWav()'s per-block render/convert
// pipeline, which needs real same-sized scratch buffers per unit of
// chunk size), those 4 functions f_write()/f_read() directly into/from
// the caller's own existing SDRAM buffer with no intermediate buffer at
// all, so chunking there was never paying for anything memory-wise.
// Real-world measurement chased this down precisely: a Load() timed at
// ~15s for ~20MB (far below what the SDMMC bus itself can do at either
// FAST or VERY_FAST) dropped to ~2.5s just by cutting the chunk-call
// count ~16x (4096 -> 65536 samples/call) for the same total data,
// isolating ~10.5ms of fixed per-call DMA setup/teardown overhead as
// the real cost, not bus clock or SD bandwidth (measured at ~12.7MB/s,
// a believable number for FAST). Since the audio engine is already
// suspended for this whole call (TriggerLoad()/TriggerSave()), chunking
// was never protecting real-time audio either -- so those 4 functions
// now do one f_write()/f_read() per channel, no chunk loop at all.

// Kept inside its own "PERFORMANCES/" subfolder, same reasoning as
// "custom/" below -- tidier SD root, and it's still a plain PERFxxx.DAT
// name underneath so nothing else about the format changes. Named to
// read plainly in any file browser -- see this file's own SD-layout
// rename (PERF->PERFORMANCES, DEXP->DEXED, ENSP->ENSEMBLE, GRNP->GRAINS,
// SAMP->SAMPLES/DRUM KITS, SVU/SDU->SAMPLES/VOICE|DRUM PRESETS,
// WAV->EXPORTS, IMPORT->GRAINS IMPORT, DXIMPORT->DEXED IMPORT,
// SampleKit/SampleSound->DRUM PACK IMPORT/SOUND PACK IMPORT) -- every
// one of those old 4-letter engine codes had no relationship to what's
// shown on screen; "custom" alone stays untouched since MicroDexed
// Touch itself scans for that exact folder name (see ExportFilename()).
// The demos' names, read from PERFORMANCES/DEMOS/ by ListSlotGroups()
// (sorted, without ".DAT"): demo i is slot number kDemoRef + i.
static char g_demo_names[kMaxDemos][48];
static int  g_demo_count = 0;

// Earlier saves (1..kMaxSlots) loose in the folder, banks in BANKn/, the
// demos by name in DEMOS/.
void SlotFilename(int slot, char* out, size_t out_size)
{
    if(IsDemoRef(slot))
    {
        const int i = slot - kDemoRef;
        snprintf(out, out_size, "PERFORMANCES/DEMOS/%s.DAT", i < g_demo_count ? g_demo_names[i] : "?");
    }
    else if(RefBank(slot) > 0)
        snprintf(out, out_size, "PERFORMANCES/BANK%d/PERF%03d.DAT", RefBank(slot), slot % kBankRef);
    else
        snprintf(out, out_size, "PERFORMANCES/PERF%03d.DAT", slot);
}

// Own subfolder/numbering, same reasoning as SlotFilename()'s own split
// from the SD root -- a Grains preset is never targeted by ListSlots()
// this way either.
void GranularPresetFilename(int slot, char* out, size_t out_size)
{
    snprintf(out, out_size, "GRAINS/PRES%03d.DAT", slot);
}

// Own subfolder/numbering, same reasoning as GranularPresetFilename()
// above. Only ever called for USER slots (see SaveDexedPreset() and
// friends' own factory-range guard) -- factory slots are never files.
void DexedPresetFilename(int slot, char* out, size_t out_size)
{
    snprintf(out, out_size, "DEXED/PRES%03d.DAT", slot);
}

// Own subfolder/numbering, same reasoning as DexedPresetFilename() above.
// Only ever called for USER slots (see SaveEnsemblePreset() and friends'
// own factory-range guard) -- factory slots are never files.
// ENSEMBLE/ or ORGAN/ -- see SetEnsemblePresetFolder().
const char* g_ensemble_folder = "ENSEMBLE";

void EnsemblePresetFilename(int slot, char* out, size_t out_size)
{
    snprintf(out, out_size, "%s/PRES%03d.DAT", g_ensemble_folder, slot);
}

// Own subfolder for user-supplied WAV files to import as Grains capture
// audio -- unlike every other subfolder here, filenames underneath this
// one are arbitrary (whatever the user named the file on their
// computer), not a fixed 8.3 numbered pattern, so this takes a name
// rather than a slot number.
void ImportWavFilename(const char* filename, char* out, size_t out_size)
{
    snprintf(out, out_size, "GRAINS IMPORT/%s", filename);
}

// Own subfolder for user-supplied DX7 .syx files, deliberately separate
// from ImportWavFilename()'s own GRAINS IMPORT/ so a Grains WAV listing
// and a Dexed SysEx listing never mix into one folder.
void ImportSyxFilename(const char* filename, char* out, size_t out_size)
{
    snprintf(out, out_size, "DEXED IMPORT/%s", filename);
}

// Bare filename in the SD root (unlike PERFxxx.DAT/EXPnnn.wav, this one's
// not in its own subfolder -- it's a single file, not something that
// clutters a listing) -- see SavePrefs()/LoadPrefs().
constexpr const char* kPrefsFilename = "PREFS.DAT";

inline float Clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

// Each export mode is kept in its own subfolder with its own independent
// EXPnnn numbering sequence (see ExportWav()'s for_microdexed param) --
// "EXPORTS/" for full-quality native exports, "custom/" for
// MicroDexed-ready 44.1kHz ones. "custom" is deliberate, not cosmetic --
// that's the exact folder name MicroDexed Touch scans its SD slots for,
// so that card, moved straight into MicroDexed's second slot, is already
// laid out the way it expects with no copy step needed at all -- the one
// folder name this project's own SD-layout rename leaves untouched.
// Neither ever collides with ListSlots()/NextFreeSlot(), which only look
// inside "PERFORMANCES/" (see SlotFilename() above).
void ExportFilename(bool for_microdexed, int n, char* out, size_t out_size)
{
    if(for_microdexed)
        snprintf(out, out_size, "custom/EXP%03d.wav", n);
    else
        snprintf(out, out_size, "EXPORTS/EXP%03d.wav", n);
}

// Lowest-numbered free EXPnnn file in the given mode's folder -- same
// f_stat-scan pattern as NextFreeSlot(), just scoped per-mode. -1 if that
// mode's whole 001..999 range is somehow full.
int NextFreeExportNumber(bool for_microdexed)
{
    for(int n = 1; n <= 999; n++)
    {
        char    fname[24];
        FILINFO fno;
        ExportFilename(for_microdexed, n, fname, sizeof(fname));
        if(f_stat(fname, &fno) != FR_OK)
            return n;
    }
    return -1;
}

// Canonical 44-byte RIFF/WAVE PCM header. Every field lands on its own
// natural alignment boundary in this exact order (verified by the
// static_assert below), so this is portable across compilers without
// needing a packed attribute -- same "plain fields, stable layout"
// reasoning as FileHeader/LayerHeader above.
struct WavHeader
{
    char     riff[4];         // "RIFF"
    uint32_t riff_size;       // 36 + data_size
    char     wave[4];         // "WAVE"
    char     fmt[4];          // "fmt "
    uint32_t fmt_size;        // 16 for PCM
    uint16_t audio_format;    // 1 = PCM
    uint16_t num_channels;    // 2
    uint32_t sample_rate;
    uint32_t byte_rate;       // sample_rate * block_align
    uint16_t block_align;     // num_channels * bytes_per_sample
    uint16_t bits_per_sample; // 16
    char     data[4];         // "data"
    uint32_t data_size;       // total_samples * num_channels * bytes_per_sample
};
static_assert(sizeof(WavHeader) == 44, "WavHeader must be the canonical 44-byte layout");

// Upper bound on num_layers for the small play_pos_ snapshot/restore
// array below -- this project only ever has 4 (kNumLayers in main.cpp);
// generous headroom, not a hard architectural limit.
constexpr int kMaxExportLayers = 8;

// Exact-ratio linear-interpolation downsampler, 48000 -> 44100 Hz
// (44100/48000 == 147/160 exactly, gcd 300). Integer phase tracking, not
// a float accumulator, so there's zero long-term drift over an
// arbitrarily long loop. Streaming by design -- Push() only ever looks
// at the two most-recently-pushed samples, so its state survives being
// called across ExportWav()'s chunked I/O loop with no discontinuity at
// chunk boundaries; the chunking is purely an I/O detail this never
// sees. Only ever driven during ExportWav()'s pass 1 (the real write
// pass) when for_microdexed is true.
struct Resampler48to44_1
{
    static constexpr uint64_t kInRate  = 160;
    static constexpr uint64_t kOutRate = 147;

    bool     have_prev = false;
    float    prev_l = 0.f, prev_r = 0.f;
    uint64_t in_count  = 0;
    uint64_t out_count = 0;

    // Push one native-rate sample. Returns true if an output sample was
    // produced (written to *out_l/*out_r) -- most calls return false,
    // since kOutRate < kInRate. Never more than one emission per call
    // (kInRate/kOutRate < 2, so consecutive output positions are always
    // further apart than one input-sample interval).
    bool Push(float in_l, float in_r, float* out_l, float* out_r)
    {
        bool emitted = false;
        if(have_prev)
        {
            uint64_t n = in_count + 1;
            if(out_count * kInRate < n * kOutRate)
            {
                uint64_t base = in_count * kOutRate;
                float    frac = (float)(out_count * kInRate - base) / (float)kOutRate;
                *out_l  = prev_l + (in_l - prev_l) * frac;
                *out_r  = prev_r + (in_r - prev_r) * frac;
                out_count++;
                emitted = true;
            }
        }
        prev_l = in_l;
        prev_r = in_r;
        have_prev = true;
        in_count++;
        return emitted;
    }

    // Exact output-frame count for `n` native input frames -- needed to
    // size the WAV header's data_size before the render loop runs.
    static uint32_t OutputFrames(size_t n)
    {
        return (uint32_t)(((uint64_t)n * kOutRate + (kInRate - 1)) / kInRate);
    }
};

// Generalized version of the exact-ratio Catmull-Rom resampler formerly
// hardcoded to 44100->48000 only (kept its original name/shape, just
// with kInRate/kOutRate promoted from compile-time constants to runtime
// members set by Init() -- widened to support importing any of the
// common real-world WAV sample rates, not just 44.1/48kHz, per a real
// user request). Init() reduces the (in_hz, out_hz) pair by their GCD
// via the standard Euclidean algorithm, same "smallest exact integer
// ratio" reasoning the original 147:160 constant already relied on --
// keeps the in_count/out_count counters growing as slowly as possible
// over a long import, and keeps kMaxEmit (below) a real, provable bound
// rather than a guess.
struct Resampler44_1to48
{
    uint64_t in_rate  = 147;
    uint64_t out_rate = 160;

    // Every rate this project's own ImportWav() format check accepts
    // (8000..192000, see its own comment) reduces, against a fixed
    // 48000 Hz output, to a ratio whose numerator is at most 6 (the
    // 8000:48000 -> 1:6 case, the widest supported upsample) -- so at
    // most 6 output samples are ever due per input sample. 8 leaves a
    // real margin rather than sitting exactly on that computed bound.
    static constexpr int kMaxEmit = 8;

    void Init(uint32_t in_hz, uint32_t out_hz)
    {
        uint64_t a = in_hz, b = out_hz;
        while(b != 0)
        {
            uint64_t t = b;
            b          = a % b;
            a          = t;
        }
        uint64_t gcd = a > 0 ? a : 1;
        in_rate      = in_hz / gcd;
        out_rate     = out_hz / gcd;
    }

    // 4-sample rolling history (s0 oldest .. s3 newest) for Catmull-Rom
    // cubic interpolation, not the 2-point linear interpolation an
    // earlier version used. Linear interpolation between just two
    // samples is a known source of audible aliasing/imaging artifacts on
    // bright, dense program material -- fine for a quick draft, but
    // exactly what was left over (heard as "poppy"/crackly", worse under
    // Grains' own grain-boundary windowing) once the separate dropped-
    // sample bug above was fixed. Cubic uses the two neighboring samples
    // either side of the segment being interpolated to fit a smooth
    // curve instead of a straight line, which is a large, well-
    // established quality step up for a modest cost (one extra sample of
    // input latency, a few more FLOPs per output sample) -- not a full
    // windowed-sinc filter (a bigger, higher-risk change: a filter
    // kernel table plus real DSP tuning that's hard to verify without
    // being able to listen on hardware directly), which would be the
    // next step up if this still isn't enough.
    float    s0_l = 0.f, s1_l = 0.f, s2_l = 0.f, s3_l = 0.f;
    float    s0_r = 0.f, s1_r = 0.f, s2_r = 0.f, s3_r = 0.f;
    int      real_count = 0; // total real samples pushed so far (saturating checks only need <3)
    uint64_t in_count    = 0; // input-sample index of s1/s2's segment (see Push())
    uint64_t out_count  = 0;

    static float CatmullRom(float p0, float p1, float p2, float p3, float t)
    {
        float t2 = t * t;
        float t3 = t2 * t;
        return 0.5f
               * (2.f * p1 + (p2 - p0) * t + (2.f * p0 - 5.f * p1 + 4.f * p2 - p3) * t2
                  + (3.f * p1 - p0 - 3.f * p2 + p3) * t3);
    }

    // Push one input-rate sample. Writes up to kMaxEmit output samples
    // into out_l/out_r (each must have room for kMaxEmit) and returns
    // how many were actually produced -- see kMaxEmit's own comment for
    // why that bound is real, not a guess (see the dropped-sample
    // comment this replaced for the general shape).
    //
    // in_count/out_count start at 0 and only ever advance from inside the
    // real-processing branch below, in lockstep with the (already
    // verified correct) linear resampler's own timing -- an earlier
    // version instead jumped in_count straight to 1 once history was
    // primed while leaving out_count at 0, which desynced the two
    // permanently (every frac computed from then on used a mismatched
    // pair of counters, extrapolating wildly instead of interpolating)
    // and produced silence/garbage for the whole file instead of the
    // first few samples it meant to skip.
    int Push(float in_l, float in_r, float* out_l, float* out_r)
    {
        s0_l = s1_l; s1_l = s2_l; s2_l = s3_l; s3_l = in_l;
        s0_r = s1_r; s1_r = s2_r; s2_r = s3_r; s3_r = in_r;
        real_count++;

        // The very first segment [x[0],x[1]] finalizes once this call's
        // new sample (x[2]) is available as its s3 lookahead -- i.e. on
        // the 3rd real push, at which point s1==x[0]/s2==x[1]/s3==x[2]
        // but s0 is still the initial 0 (there's no real x[-1]) --
        // clamped to s1 (duplicate the edge sample) rather than left as
        // a stray 0, same idea as any edge-clamped interpolation.
        if(real_count < 3)
            return 0;
        if(real_count == 3)
        {
            s0_l = s1_l;
            s0_r = s1_r;
        }

        int      emitted = 0;
        uint64_t n       = in_count + 1;
        while(emitted < kMaxEmit && out_count * in_rate < n * out_rate)
        {
            uint64_t base = in_count * out_rate;
            float    frac = (float)(out_count * in_rate - base) / (float)out_rate;
            out_l[emitted] = CatmullRom(s0_l, s1_l, s2_l, s3_l, frac);
            out_r[emitted] = CatmullRom(s0_r, s1_r, s2_r, s3_r, frac);
            out_count++;
            emitted++;
        }
        in_count++;
        return emitted;
    }
};

// Fixed-layout header, written/read as one raw block. Every field is a
// plain float/int32/uint8 (no bitfields, no padding-sensitive types) so
// the layout is stable across compilers -- this firmware is both the only
// writer and the only reader, so exact binary compatibility with anything
// else was never a goal.
struct FileHeader
{
    char     magic[4]; // "OURO"
    uint32_t version;
    uint32_t num_layers;
    float    bpm;
    int32_t  bars;
    uint8_t  metronome_enabled;
    uint8_t  bypass;
    float    metronome_vol01;
    float    master_volume01;
    int32_t  master_filter_mode;
    float    master_filter_cutoff01;
    float    master_filter_res01;
    // Shared reverb bus's Size/decay (see main.cpp's fx_reverb_shared) --
    // global now, not per-layer any more (see LayerHeader below).
    float    reverb_size01;
    // How much of the Bypass live-monitor signal feeds that same shared
    // reverb bus (see Ui::GetBypassReverbSend01()) -- independent of
    // every layer's own Send.
    float    bypass_reverb_send01;

    // The other 6 DattorroReverb parameters -- added in version 12.
    // reverb_size01 above IS Decay (no new field needed for it, same
    // knob/meaning carried forward from every version back to 7).
    // These 6 are the FIRST fields ever added without bumping the
    // version to a hard-reject-everything-older value -- see
    // kFileHeaderV11Size and Load()'s own comment for why a v11 file
    // still loads cleanly, with these defaulted instead.
    float    reverb_predelay01;
    float    reverb_prefilter01;
    float    reverb_input_diffusion1_01;
    float    reverb_input_diffusion2_01;
    float    reverb_decay_diffusion01;
    float    reverb_damping01;

    // Which MIDI channel each engine listens on -- added in version 13,
    // same "append fields, bump the version, stay backward-compatible"
    // treatment as the 6 reverb fields above. -1 = Omni. See
    // Ui::GetDexedMidiChannel()/GetGranularMidiChannel()'s own comment.
    int32_t  dexed_midi_channel;
    int32_t  granular_midi_channel;

    // Which MIDI channel the new Ensemble engine listens on -- added in
    // version 14, same "append fields, bump the version, stay backward-
    // compatible" treatment as dexed_midi_channel/granular_midi_channel
    // above. -1 = Omni. See Ui::GetEnsembleMidiChannel().
    int32_t  ensemble_midi_channel;

    // Which MIDI channel the new SampleSynth engine listens on -- added
    // in version 15, same "append fields, bump the version, stay
    // backward-compatible" treatment as ensemble_midi_channel above.
    // -1 = Omni. See Ui::GetSampleSynthMidiChannel().
    int32_t  sample_synth_midi_channel;
    // v16: the shared delay's own settings (never saved before -- see
    // DelayState) and Bypass's Delay Send.
    float    delay_time01;
    float    delay_feedback01;
    int32_t  delay_sync;
    float    delay_pingpong01;
    float    delay_tone01;
    float    delay_to_reverb01;
    float    bypass_delay_send01;

    // Pad synth settings (added in version 7, removed in version 10 when
    // Pad synth itself was removed from the project) -- a performance
    // deals ONLY with the looper (audio + tempo/global/per-layer
    // settings); Grains owns its own fully independent save/load system
    // instead (see SaveGranularPreset()), with no cross-embedding into a
    // performance file.
};

struct LayerHeader
{
    uint32_t record_len; // samples (0 = empty layer, no audio follows)
    float    volume01;
    float    pan01;
    float    speed01; // unused since v17 (layers have no speed), written as 1x
    float    input_gain01;
    int32_t  filter_mode;
    float    filter_cutoff01;
    float    filter_res01;
    // Up to v16 one effect: its type (1 = Drive, 4 = Tremolo, others since
    // removed) and two params. From v17 effect is unused and the params
    // are Drive and its Trim; Tremolo has its own fields at the end.
    int32_t  effect;
    float    effect_param_a01;
    float    effect_param_b01;
    float    reverb_send01; // Size is now a global FileHeader field, not per-layer
    // Per-layer send into the shared delay bus (main.cpp's fx_delay_l/r).
    // Unlike Size above, the delay's own shared Time/Feedback aren't
    // saved anywhere yet (Ui-only state) -- a real gap, not fixed here.
    float    delay_send01;
    // v17: Tremolo, separate from Drive.
    float    tremolo_depth01;
    float    tremolo_rate01;
};
// A layer header before v17 ends at delay_send01.
constexpr size_t kLayerHeaderV16Size = offsetof(LayerHeader, tremolo_depth01);
constexpr int32_t kOldEffectDrive = 1, kOldEffectTremolo = 4;

// Bumped 1 -> 2 -> ... -> 10 -> 11 as FileHeader/LayerHeader's layout
// changed (most recently: added LayerHeader::delay_send01) -- every one
// of those bumps made Load() reject the older version cleanly (see
// below), so a performance saved under an older version correctly
// failed to load rather than being misread.
//
// 11 -> 12 (the 6 new DattorroReverb fields) was the FIRST exception to
// that: Load()/LoadPrefs() accept 11, 12, 13, 14, or 15 (see below),
// reading one more incremental chunk per version step and defaulting
// whatever wasn't present yet. 12 -> 13 (the 2 Dexed/Granular MIDI-
// channel fields), 13 -> 14 (the new Ensemble MIDI-channel field), and
// 14 -> 15 (the new SampleSynth MIDI-channel field) each extend the SAME
// chain one more link rather than replacing it -- dropping v11 support
// now would regress a compatibility promise already shipped.
// Still version-gated going forward -- anything older than 11 is still a
// hard, clean reject, same as always; reviving those is explicitly out
// of scope (see the reverb implementation plan).
constexpr uint32_t kFileVersion      = 18; // 17 -> 18: the layers' audio is 16-bit (LooperLayer::ToSample())
constexpr uint32_t kFileVersionV17   = 17; // 16 -> 17: the layers' Drive + Tremolo
constexpr uint32_t kFileVersionV16   = 16;
constexpr uint32_t kFileVersionV15   = 15;
constexpr uint32_t kFileVersionV14   = 14;
constexpr uint32_t kFileVersionV13   = 13;
constexpr uint32_t kFileVersionV12   = 12;
constexpr uint32_t kFileVersionPrev  = 11; // the oldest version Load() still accepts

// The exact on-disk size of FileHeader as it existed at version 11 --
// everything up to and including bypass_reverb_send01, with no padding
// before it (every preceding field is itself 4-byte, so this lands on a
// 4-byte boundary already). A v11 file is exactly this many bytes of
// header. Reading exactly this many bytes first (before anything newer
// is known to even exist) is what lets Load() tell the versions apart
// without needing a separate on-disk version scheme.
constexpr size_t kFileHeaderV11Size
    = offsetof(FileHeader, bypass_reverb_send01) + sizeof(float);
// Same idea, marking the boundary right after the 6 reverb fields (v12's
// own real size) -- everything from here to kFileHeaderV11Size is what a
// v12-but-not-v13 file has beyond a v11 one.
constexpr size_t kFileHeaderV12Size
    = offsetof(FileHeader, reverb_damping01) + sizeof(float);
// Same idea again, marking the boundary right after the 2 Dexed/Granular
// MIDI-channel fields (v13's own real size) -- everything from here to
// kFileHeaderV12Size is what a v13-but-not-v14 file has beyond a v12 one.
constexpr size_t kFileHeaderV13Size
    = offsetof(FileHeader, granular_midi_channel) + sizeof(int32_t);
// Same idea again, marking the boundary right after the Ensemble MIDI-
// channel field (v14's own real size) -- everything from here to
// kFileHeaderV13Size is what a v14-but-not-v15 file has beyond a v13 one.
constexpr size_t kFileHeaderV14Size
    = offsetof(FileHeader, ensemble_midi_channel) + sizeof(int32_t);
// ...and right after the SampleSynth MIDI-channel field (v15's own real
// size) -- everything past it is v16's delay block.
constexpr size_t kFileHeaderV15Size
    = offsetof(FileHeader, sample_synth_midi_channel) + sizeof(int32_t);
// The v16 delay block is read as one chunk right after v15's -- it must
// be exactly its 7 four-byte fields, with no padding before or after.
static_assert(offsetof(FileHeader, delay_time01) == kFileHeaderV15Size,
              "v16 delay block must start right after the v15 header");
static_assert(sizeof(FileHeader) == kFileHeaderV15Size + 7 * 4,
              "v16 delay block must be exactly 7 four-byte fields");

bool ReadLoop16(FIL& file, int16_t* dst, size_t len, FRESULT* fr)
{
    UINT       br;
    const UINT bytes = (UINT)(len * sizeof(int16_t));
    *fr              = f_read(&file, dst, bytes, &br);
    return *fr == FR_OK && br == bytes;
}

// A layer's channel as files before v18 hold it, in floats. Read into the
// buffer itself and halved in place: each time as many as the room left
// takes, so all in one read up to half the buffer (19.2 s, the most those
// versions recorded), and the last few of a longer, older one apart.
bool ReadLoopFloat(FIL& file, int16_t* dst, size_t len, size_t capacity, FRESULT* fr)
{
    static float tail[1024] DSY_SDRAM_BSS;
    for(size_t done = 0; done < len;)
    {
        const size_t room  = (capacity - done) / 2;
        const bool   whole = room > 1024;
        size_t       n     = whole ? room : 1024;
        if(n > len - done)
            n = len - done;
        uint8_t*   at    = whole ? (uint8_t*)(dst + done) : (uint8_t*)tail;
        const UINT bytes = (UINT)(n * sizeof(float));
        UINT       br;
        *fr = f_read(&file, at, bytes, &br);
        if(*fr != FR_OK || br != bytes)
            return false;
        for(size_t i = 0; i < n; i++)
        {
            float v;
            memcpy(&v, at + i * sizeof(float), sizeof(v));
            dst[done + i] = LooperLayer::ToSample(v);
        }
        done += n;
    }
    return true;
}

void WriteDelayState(FileHeader& hdr, const DelayState& d)
{
    hdr.delay_time01        = d.settings.time01;
    hdr.delay_feedback01    = d.settings.feedback01;
    hdr.delay_sync          = d.settings.sync ? 1 : 0;
    hdr.delay_pingpong01    = d.settings.pingpong01;
    hdr.delay_tone01        = d.settings.tone01;
    hdr.delay_to_reverb01   = d.to_reverb01;
    hdr.bypass_delay_send01 = d.bypass_send01;
}

void ReadDelayState(const FileHeader& hdr, DelayState* d)
{
    d->settings.time01     = hdr.delay_time01;
    d->settings.feedback01 = hdr.delay_feedback01;
    d->settings.sync       = hdr.delay_sync != 0;
    d->settings.pingpong01 = hdr.delay_pingpong01;
    d->settings.tone01     = hdr.delay_tone01;
    d->to_reverb01         = hdr.delay_to_reverb01;
    d->bypass_send01       = hdr.bypass_delay_send01;
}

} // namespace

void Init()
{
    SdmmcHandler::Config sd_cfg;
    // Was MEDIUM_SLOW (12.5MHz), raised to STANDARD (25MHz) and
    // stress-tested clean (many repeated Performance/Grains/Dexed
    // saves+loads, no FR_INVALID_OBJECT) -- the original slowdown
    // assumed a hand-wired SD socket with marginal signal integrity at
    // higher clock rates, but this is the real Daisy Pod's own built-in
    // socket, not hand-wired, so that justification didn't hold for
    // this hardware. The actual intermittent FR_INVALID_OBJECT symptom
    // was separately diagnosed and fixed this session (TriggerSave()/
    // TriggerSaveGranularPreset()/TriggerSaveDexedPreset() never
    // suspending the audio engine during the blocking SD write, racing
    // the SDMMC DMA transfer -- see g_audio_suspended's own comment in
    // audio_engine.h). FAST (50MHz) was then also stress-tested clean.
    // Tried VERY_FAST (ClockDiv=1, 100MHz) next but it gave no felt
    // speed improvement over FAST -- for files this small, fixed
    // overhead (f_open/f_close, FAT table updates, directory traversal,
    // SD command/response round-trips, the card's own internal NAND
    // write latency) almost certainly dominates total save/load time
    // far more than the raw bus clock does, so doubling the clock had
    // nothing left to buy. Reverted back to FAST, which is both
    // equally fast in practice and further from the SD controller's
    // spec edge. One single SdmmcHandler/FatFS mount backs every SD
    // operation in this project (Performance, Dexed preset, and Grains
    // preset save/load alike), so this setting governs all of them
    // uniformly -- there's no separate, per-file-type SD path.
    sd_cfg.speed = SdmmcHandler::Speed::FAST;
    sdmmc.Init(sd_cfg);

    FatFSInterface::Config fsi_cfg;
    fsi_cfg.media = FatFSInterface::Config::MEDIA_SD;
    fsi.Init(fsi_cfg);

    FATFS& fs = fsi.GetSDFileSystem();
    // opt=1 forces the mount to happen now (rather than lazily on first
    // access), so IsCardPresent() actually reflects whether a card is in
    // the slot right after Init() instead of only finding out on first use.
    card_ready = f_mount(&fs, fsi.GetSDPath(), 1) == FR_OK;
    snd_migration_checked = false;
}

// USB disk (usb_device.h): the card is the computer's until EndUsbDisk().
static bool usb_disk = false;
// Why the last Remount() failed (see GetMountError()).
static char mount_error[24] = {};

const char* GetMountError()
{
    if(usb_disk)
        return "USB disk on"; // the computer has the card (Global:USB)
    return card_ready ? "" : mount_error;
}

// main.bin as it was when the computer got the card, to tell new firmware.
static FILINFO usb_disk_fw;
static bool    usb_disk_fw_found = false;

bool BeginUsbDisk()
{
    if(usb_disk)
        return true;
    if(!card_ready)
        Remount();
    if(!card_ready)
        return false;
    usb_disk_fw_found = f_stat("main.bin", &usb_disk_fw) == FR_OK;
    // Nothing of the card cached here survives the computer's writes:
    // unmount (every file is closed by now), and a mount afterwards reads
    // it all afresh.
    f_mount(nullptr, fsi.GetSDPath(), 0);
    card_ready = false;
    usb_disk   = true;
    return true;
}

bool EndUsbDisk()
{
    if(!usb_disk)
        return false;
    usb_disk = false;
    Remount();
    if(!card_ready)
        return false;
    FILINFO fw;
    if(f_stat("main.bin", &fw) != FR_OK)
        return false;
    return !usb_disk_fw_found || fw.fsize != usb_disk_fw.fsize || fw.fdate != usb_disk_fw.fdate
           || fw.ftime != usb_disk_fw.ftime;
}

bool InUsbDisk()
{
    return usb_disk;
}

void Remount()
{
    mount_error[0] = '\0';
    if(usb_disk)
    {
        // The computer has the card: nothing here may touch it.
        snprintf(mount_error, sizeof(mount_error), "USB disk on");
        card_ready = false;
        return;
    }
    FATFS& fs = fsi.GetSDFileSystem();
    card_ready = f_mount(&fs, fsi.GetSDPath(), 1) == FR_OK;
    if(!card_ready)
    {
        // A card put back in the slot needs the SD handshake again, but
        // FatFs runs a drive's start-up only once (diskio.c's
        // is_initialized), so it stayed "No SD card" until a power cycle.
        // Switch the SD peripheral off (HAL_SD_DeInit(): handle State
        // RESET) and reset it through the RCC: a card pulled mid-read
        // leaves the SDMMC's internal DMA enabled, which DeInit doesn't
        // clear, and the high-speed switch's own read then fails (HAL
        // error 0x10000000) -- or the HAL waits forever for the card.
        // Then clear that flag: the mount starts the card exactly as at
        // power-on. A card that mounted above is left alone.
        HAL_SD_DeInit(&hsd1);
        __HAL_RCC_SDMMC1_FORCE_RESET();
        __HAL_RCC_SDMMC1_RELEASE_RESET();
        for(int i = 0; i < disk.nbr; i++)
            if(disk.drv[i] == &SD_Driver)
                disk.is_initialized[i] = 0;
        const FRESULT fr = f_mount(&fs, fsi.GetSDPath(), 1);
        card_ready       = fr == FR_OK;
        if(!card_ready)
            snprintf(mount_error, sizeof(mount_error), "mnt:%d sd:%lx", (int)fr,
                     (unsigned long)hsd1.ErrorCode);
    }
    snd_migration_checked = false; // possibly a different card
}

bool IsCardPresent()
{
    return card_ready;
}

namespace
{
// Which numbered save slots exist in one folder ("<prefix>NNN.DAT",
// e.g. PERFORMANCES/PERF013.DAT), from ONE directory scan into used[]
// (indexed by slot number, sized max_slot+1). Replaces the old
// f_stat()-per-slot loops, which had two real problems: up to 99+
// separate SD lookups per listing, and -- worse -- any failed SD read
// counted as "no file there", so a real save could vanish from a list
// (reported: PERF1/PERF13 missing, only PERF2 shown) and, through the
// matching NextFree*() loop, even be picked as "free" and overwritten by
// Save New. Here a read error retries the whole scan; if it still fails
// this returns false with the error set, and callers report it instead
// of guessing. A missing folder isn't an error -- just no saves yet.
static uint8_t slot_used[kMaxDexedPresets + 1]; // largest range of any caller

bool ScanSlotFolder(const char* folder, const char* prefix, int max_slot)
{
    size_t plen = strlen(prefix);
    for(int attempt = 0; attempt < 3; attempt++)
    {
        memset(slot_used, 0, (size_t)max_slot + 1);
        static DIR dir; // see the DTCMRAM/DMA comment on Save() below
        FRESULT    fr = f_opendir(&dir, folder);
        if(fr == FR_NO_PATH || fr == FR_NO_FILE)
            return true;
        if(fr != FR_OK)
        {
            SetError("dir", fr);
            continue;
        }
        static FILINFO fno; // see the DTCMRAM/DMA comment on Save() below
        bool           failed = false;
        while(true)
        {
            fr = f_readdir(&dir, &fno);
            if(fr != FR_OK)
            {
                SetError("dir", fr);
                failed = true;
                break;
            }
            if(fno.fname[0] == 0)
                break; // end of directory
            if((fno.fattrib & AM_DIR) || strncasecmp(fno.fname, prefix, plen) != 0)
                continue;
            int slot = 0, used_chars = 0;
            if(sscanf(fno.fname + plen, "%d%n", &slot, &used_chars) != 1
               || strcasecmp(fno.fname + plen + used_chars, ".DAT") != 0)
                continue; // not a real save file (stray/foreign), skip
            if(slot >= 1 && slot <= max_slot)
                slot_used[slot] = 1;
        }
        f_closedir(&dir);
        if(!failed)
        {
            ClearError();
            return true;
        }
    }
    return false;
}

// Ascending list of existing slots in min_slot..max_slot. 0 (error set)
// if the folder couldn't be read -- see ScanSlotFolder().
int ListSlotFolder(const char* folder, const char* prefix, int min_slot, int max_slot,
                   int* out, int max_out)
{
    if(!card_ready || !ScanSlotFolder(folder, prefix, max_slot))
        return 0;
    int count = 0;
    for(int slot = min_slot; slot <= max_slot && count < max_out; slot++)
        if(slot_used[slot])
            out[count++] = slot;
    return count;
}

// Lowest free slot in min_slot..max_slot, or -1 when full -- or when the
// folder couldn't be read (error set), so Save New never overwrites a
// save it simply failed to see.
int NextFreeSlotFolder(const char* folder, const char* prefix, int min_slot, int max_slot)
{
    if(!card_ready || !ScanSlotFolder(folder, prefix, max_slot))
        return -1;
    for(int slot = min_slot; slot <= max_slot; slot++)
        if(!slot_used[slot])
            return slot;
    return -1;
}
} // namespace

// --- Performance and snapshot folders -----------------------------------
// Both keep their saves in banks of kBankSize (BANK1/, BANK2/, ...), with
// anything loose in the folder itself from before banks shown as Earlier.
// Performances also have DEMOS/, read only, its files by name.
namespace
{
const char* KindRoot(bool snaps) { return snaps ? "SNAPSHOTS" : "PERFORMANCES"; }
const char* KindPrefix(bool snaps) { return snaps ? "SNAP" : "PERF"; }

// One folder's saves, as slot numbers, ascending. 0 for none or a read
// error (error set).
int ListGroup(bool snaps, int group, int* out, int max_out)
{
    if(!card_ready)
        return 0;
    if(group == kGroupDemos)
    {
        int n = 0;
        for(int i = 0; i < g_demo_count && n < max_out; i++)
            out[n++] = kDemoRef + i;
        return n;
    }
    if(group == kGroupEarlier)
        return ListSlotFolder(KindRoot(snaps), KindPrefix(snaps), 1, kMaxSlots, out, max_out);
    char folder[32];
    snprintf(folder, sizeof(folder), "%s/BANK%d", KindRoot(snaps), group);
    const int n = ListSlotFolder(folder, KindPrefix(snaps), 1, kBankSize, out, max_out);
    for(int i = 0; i < n; i++)
        out[i] += group * kBankRef;
    return n;
}

// The demos' names, sorted.
void ScanDemos()
{
    g_demo_count = 0;
    static DIR     dir;
    static FILINFO fno;
    if(f_opendir(&dir, "PERFORMANCES/DEMOS") != FR_OK)
        return;
    while(g_demo_count < kMaxDemos && f_readdir(&dir, &fno) == FR_OK && fno.fname[0] != 0)
    {
        if(fno.fattrib & AM_DIR)
            continue;
        const size_t len = strlen(fno.fname);
        if(len < 5 || len - 4 >= sizeof(g_demo_names[0]) || strcasecmp(fno.fname + len - 4, ".DAT") != 0)
            continue;
        memcpy(g_demo_names[g_demo_count], fno.fname, len - 4);
        g_demo_names[g_demo_count][len - 4] = 0;
        g_demo_count++;
    }
    f_closedir(&dir);
    // Insertion sort: a handful of names.
    for(int i = 1; i < g_demo_count; i++)
        for(int j = i; j > 0 && strcasecmp(g_demo_names[j - 1], g_demo_names[j]) > 0; j--)
        {
            char t[sizeof(g_demo_names[0])];
            memcpy(t, g_demo_names[j], sizeof(t));
            memcpy(g_demo_names[j], g_demo_names[j - 1], sizeof(t));
            memcpy(g_demo_names[j - 1], t, sizeof(t));
        }
}

int ListGroups(bool snaps, int* out_groups, int* out_counts, int max_out)
{
    int n   = 0;
    auto add = [&](int group) {
        static int scratch[kMaxSlots];
        const int  count = ListGroup(snaps, group, scratch, kMaxSlots);
        if(count > 0 && n < max_out)
        {
            out_groups[n] = group;
            out_counts[n] = count;
            n++;
        }
    };
    if(!snaps)
    {
        ScanDemos();
        add(kGroupDemos);
    }
    add(kGroupEarlier);
    for(int b = 1; b <= kBanks; b++)
        add(b);
    return n;
}

int ListAll(bool snaps, int* out, int max_out)
{
    int n = ListGroup(snaps, kGroupEarlier, out, max_out);
    for(int b = 1; b <= kBanks && n < max_out; b++)
        n += ListGroup(snaps, b, out + n, max_out - n);
    return n;
}

// The first free place in the banks (a new bank when one fills), or -1.
int NextFree(bool snaps)
{
    if(!card_ready)
        return -1;
    for(int b = 1; b <= kBanks; b++)
    {
        char folder[32];
        snprintf(folder, sizeof(folder), "%s/BANK%d", KindRoot(snaps), b);
        const int i = NextFreeSlotFolder(folder, KindPrefix(snaps), 1, kBankSize);
        if(i > 0)
            return b * kBankRef + i;
        if(GetLastError()[0] != '\0')
            return -1; // couldn't read it: never guess
    }
    return -1;
}

// The folder a save goes into, made if it isn't there yet.
bool MakeFolderFor(bool snaps, int slot)
{
    FRESULT fr = f_mkdir(KindRoot(snaps));
    if(fr == FR_OK || fr == FR_EXIST)
    {
        if(RefBank(slot) == 0)
            return true;
        char folder[32];
        snprintf(folder, sizeof(folder), "%s/BANK%d", KindRoot(snaps), RefBank(slot));
        fr = f_mkdir(folder);
        if(fr == FR_OK || fr == FR_EXIST)
            return true;
    }
    SetError("mkdir", fr);
    return false;
}
} // namespace

bool ValidSlot(int slot)
{
    if(IsDemoRef(slot))
        return slot - kDemoRef < kMaxDemos;
    const int b = RefBank(slot);
    if(b > 0)
        return b <= kBanks && slot % kBankRef >= 1 && slot % kBankRef <= kBankSize;
    return slot >= 1 && slot <= kMaxSlots;
}

int GroupOf(int slot) { return IsDemoRef(slot) ? kGroupDemos : RefBank(slot); }

const char* DemoName(int slot)
{
    const int i = slot - kDemoRef;
    return i >= 0 && i < g_demo_count ? g_demo_names[i] : "?";
}

int ListSlots(int* out_slots, int max_out) { return ListAll(false, out_slots, max_out); }
int ListSlotGroups(int* out_groups, int* out_counts, int max_out)
{
    return ListGroups(false, out_groups, out_counts, max_out);
}
int ListSlotsIn(int group, int* out_slots, int max_out) { return ListGroup(false, group, out_slots, max_out); }
int NextFreeSlot() { return NextFree(false); }
int ListSnapshotGroups(int* out_groups, int* out_counts, int max_out)
{
    return ListGroups(true, out_groups, out_counts, max_out);
}
int ListSnapshotsIn(int group, int* out_slots, int max_out) { return ListGroup(true, group, out_slots, max_out); }

// -- SD MGMT: generic delete/duplicate, shared by every category below --

bool DeleteFileGeneric(const char* path)
{
    ClearError();
    FRESULT fr = f_unlink(path);
    if(fr != FR_OK)
    {
        SetError("delete", fr);
        return false;
    }
    return true;
}

// Byte-for-byte, chunked (same reasoning as every audio-streaming loop
// elsewhere in this file: keeps progress responsive, doesn't need a
// buffer anywhere near the size of a whole performance/preset). Refuses
// to leave a partial file behind on any failure -- f_unlink()s dst_path
// rather than risking a later Load() silently misreading a half-written
// duplicate as real data.
bool CopyFileChunked(const char* src_path, const char* dst_path, ProgressFn on_progress)
{
    ClearError();
    static FIL src, dst;
    FRESULT    fr = f_open(&src, src_path, FA_READ);
    if(fr != FR_OK)
    {
        SetError("dupopen", fr);
        return false;
    }
    // FA_CREATE_NEW, not FA_CREATE_ALWAYS -- dst_path came from a
    // NextFree*Slot() scan moments ago, so this failing at all would mean
    // something raced/changed underneath us; better to fail loudly than
    // silently overwrite whatever's actually there.
    fr = f_open(&dst, dst_path, FA_CREATE_NEW | FA_WRITE);
    if(fr != FR_OK)
    {
        SetError("dupcreate", fr);
        f_close(&src);
        return false;
    }

    FSIZE_t       total = f_size(&src);
    FSIZE_t       done  = 0;
    static uint8_t buf[4096]; // see the DTCMRAM/DMA comment on Save() above
    bool          ok    = true;
    while(ok && done < total)
    {
        UINT to_read = (UINT)((total - done) < sizeof(buf) ? (total - done) : sizeof(buf));
        UINT br, bw;
        fr = f_read(&src, buf, to_read, &br);
        ok = fr == FR_OK && br == to_read;
        if(!ok)
        {
            SetError("dupread", fr);
            break;
        }
        fr = f_write(&dst, buf, br, &bw);
        ok = fr == FR_OK && bw == br;
        if(!ok)
        {
            SetError("dupwrite", fr);
            break;
        }
        done += br;
        if(on_progress && total > 0)
            on_progress((float)done / (float)total);
    }

    f_close(&src);
    FRESULT close_dst = f_close(&dst);
    if(ok && close_dst != FR_OK)
    {
        SetError("dupclose", close_dst);
        ok = false;
    }
    if(!ok)
        f_unlink(dst_path);
    return ok;
}

// After a delete, closes every gap from just above the deleted slot up to
// max_slot -- not just the one slot that was just freed -- shifting each
// surviving file down to the lowest free number below it. This is what
// keeps the numbering contiguous from 1 (or from the first user slot, for
// the two ranges that reserve low numbers for something else) so that
// NextFree*Slot()'s own "lowest free slot" scan naturally continues right
// after the last real save instead of reusing a hole a delete left behind
// while other, higher-numbered saves sit stranded above it. Scans past
// any gap rather than stopping at the first one, so it also repairs any
// non-contiguous numbering left over from before this existed.
//
// filename_fn must match SlotFilename()/GranularPresetFilename()'s own
// signature. If loaded_slot_inout is
// non-null and currently names a slot this moves, it's updated in place
// to follow that file to wherever it actually ends up.
void CompactSlotsAfterDelete(int  deleted_slot,
                              int  max_slot,
                              void (*filename_fn)(int, char*, size_t),
                              int* loaded_slot_inout)
{
    int target = deleted_slot;
    for(int src = deleted_slot + 1; src <= max_slot; src++)
    {
        char    src_name[48];
        FILINFO fno;
        filename_fn(src, src_name, sizeof(src_name));
        if(f_stat(src_name, &fno) != FR_OK)
            continue; // gap here -- nothing to shift down (yet)
        char dst_name[48];
        filename_fn(target, dst_name, sizeof(dst_name));
        f_rename(src_name, dst_name);
        if(loaded_slot_inout && *loaded_slot_inout == src)
            *loaded_slot_inout = target;
        target++;
    }
}

// The last slot number a save's folder can hold (gaps close up to it).
static int GroupLastSlot(int slot)
{
    return RefBank(slot) > 0 ? RefBank(slot) * kBankRef + kBankSize : kMaxSlots;
}

bool DeleteSlot(int slot, int* loaded_slot_inout)
{
    if(!card_ready || !ValidSlot(slot) || IsDemoRef(slot))
        return false;
    char fname[48];
    SlotFilename(slot, fname, sizeof(fname));
    if(!DeleteFileGeneric(fname))
        return false;
    if(loaded_slot_inout && *loaded_slot_inout == slot)
        *loaded_slot_inout = -1;
    CompactSlotsAfterDelete(slot, GroupLastSlot(slot), SlotFilename, loaded_slot_inout);
    return true;
}

bool DuplicateSlot(int slot, int* out_new_slot, ProgressFn on_progress)
{
    if(!out_new_slot)
        return false;
    *out_new_slot = -1;
    if(!card_ready || !ValidSlot(slot))
        return false;
    char    src[48];
    FILINFO fno;
    SlotFilename(slot, src, sizeof(src));
    if(f_stat(src, &fno) != FR_OK)
    {
        SetError("dupsrc", FR_NO_FILE);
        return false;
    }
    int new_slot = NextFreeSlot();
    if(new_slot < 0 || !MakeFolderFor(false, new_slot))
    {
        SetError("dupslot", FR_OK);
        return false;
    }
    char dst[48];
    SlotFilename(new_slot, dst, sizeof(dst));
    if(!CopyFileChunked(src, dst, on_progress))
        return false;
    *out_new_slot = new_slot;
    return true;
}

bool WriteSynthSnapshotBody(FIL& file, const SynthSnapshot& snap, const float* granular_l,
                            const float* granular_r, size_t granular_len, ProgressFn on_progress);
bool ReadSynthSnapshotBody(FIL& file, SynthSnapshot* out_snap, float* out_granular_l,
                           float* out_granular_r, size_t granular_capacity,
                           size_t* out_audio_len, ProgressFn on_progress);

// --- The MIDI sequencer's trailer ---------------------------------------
// Written after the last layer's audio: a SeqTrailer, then per track its
// MidiSequencer::TrackSave and that many raw MidiSequencer::Events. A file
// saved before the sequencer existed just ends after the layers (old
// firmware never reads past them, so this needs no version bump).
// The events live in D2 SRAM, which the SD card's DMA can't reach, so
// they go through g_seq_stage (SDRAM) a chunk at a time.
namespace
{
struct SeqTrailer
{
    char     magic[4]; // "SEQ1"
    uint32_t version;
    uint32_t num_tracks;
    uint32_t ppq; // ticks per beat the events were written at
};
constexpr uint32_t kSeqTrailerVersion = 1;
constexpr int      kSeqStageEvents    = 256;
MidiSequencer::Event DSY_SDRAM_BSS g_seq_stage[kSeqStageEvents];

// v2 ("SEQ2"): every pattern. Per track a TrackSave header (engine,
// paused, reserved[0] = the pattern playing; count 0), then for each
// pattern its TrackSave and that many events. v1 ("SEQ1", one pattern per
// track) still loads, into pattern A.
constexpr uint32_t kSeqTrailerV2 = 2;

bool WriteSeqEvents(FIL& file, const MidiSequencer& seq, int t, int p, int count)
{
    UINT    bw;
    FRESULT fr = FR_OK;
    bool    ok = true;
    for(int first = 0; ok && first < count;)
    {
        int n = seq.CopyPatternEvents(t, p, first, g_seq_stage, kSeqStageEvents);
        if(n <= 0)
        {
            // Fewer than counted (an edit landed meanwhile): pad, so the
            // file still holds exactly `count` events.
            n = count - first < kSeqStageEvents ? count - first : kSeqStageEvents;
            memset(g_seq_stage, 0, (size_t)n * sizeof(MidiSequencer::Event));
        }
        UINT bytes = (UINT)(n * sizeof(MidiSequencer::Event));
        fr         = f_write(&file, g_seq_stage, bytes, &bw);
        ok         = fr == FR_OK && bw == bytes;
        first += n;
    }
    if(!ok)
        SetError("seq", fr);
    return ok;
}

bool WriteSequence(FIL& file, const MidiSequencer& seq)
{
    static SeqTrailer               tr; // static: DMA can't reach the DTCM stack
    static MidiSequencer::TrackSave ts;
    tr = SeqTrailer{};
    memcpy(tr.magic, "SEQ2", 4);
    tr.version    = kSeqTrailerV2;
    tr.num_tracks = MidiSequencer::kTracks;
    tr.ppq        = MidiSequencer::kPpq;
    UINT    bw;
    FRESULT fr = f_write(&file, &tr, sizeof(tr), &bw);
    bool    ok = fr == FR_OK && bw == sizeof(tr);
    for(int t = 0; ok && t < MidiSequencer::kTracks; t++)
    {
        seq.SaveTrack(t, &ts);
        ts.reserved[0] = (uint8_t)seq.GetPattern(t);
        ts.reserved[1] = MidiSequencer::kPatterns;
        ts.count       = 0;
        fr = f_write(&file, &ts, sizeof(ts), &bw);
        ok = fr == FR_OK && bw == sizeof(ts);
        for(int p = 0; ok && p < MidiSequencer::kPatterns; p++)
        {
            seq.SavePattern(t, p, &ts);
            fr = f_write(&file, &ts, sizeof(ts), &bw);
            ok = fr == FR_OK && bw == sizeof(ts) && WriteSeqEvents(file, seq, t, p, ts.count);
        }
    }
    if(!ok && GetLastError()[0] == '\0')
        SetError("seq", fr);
    return ok;
}

void ReadSequence(FIL& file, MidiSequencer& seq)
{
    static SeqTrailer               tr;
    static MidiSequencer::TrackSave ts;
    tr = SeqTrailer{};
    UINT    br;
    FRESULT fr = f_read(&file, &tr, sizeof(tr), &br);
    if(fr != FR_OK || br != sizeof(tr) || tr.ppq != MidiSequencer::kPpq)
        return; // no trailer (an older performance): every track stays empty
    const bool v1 = memcmp(tr.magic, "SEQ1", 4) == 0 && tr.version == kSeqTrailerVersion;
    const bool v2 = memcmp(tr.magic, "SEQ2", 4) == 0 && tr.version == kSeqTrailerV2;
    if(!v1 && !v2)
        return;
    auto read_events = [&](int left, auto&& sink) {
        while(left > 0)
        {
            int  n     = left < kSeqStageEvents ? left : kSeqStageEvents;
            UINT bytes = (UINT)(n * sizeof(MidiSequencer::Event));
            if(f_read(&file, g_seq_stage, bytes, &br) != FR_OK || br != bytes)
                return false;
            sink(n);
            left -= n;
        }
        return true;
    };
    for(uint32_t t = 0; t < tr.num_tracks && t < (uint32_t)MidiSequencer::kTracks; t++)
    {
        fr = f_read(&file, &ts, sizeof(ts), &br);
        if(fr != FR_OK || br != sizeof(ts) || ts.count < 0 || ts.count > MidiSequencer::kMaxEvents)
            return;
        seq.LoadTrack((int)t, ts);
        if(v1)
        {
            // One pattern, straight into the track (A).
            if(!read_events(ts.count, [&](int n) { seq.AppendEvents((int)t, g_seq_stage, n); }))
                return;
            seq.AppendEvents((int)t, g_seq_stage, 0); // settles Empty for a track with no notes
            continue;
        }
        const int current  = ts.reserved[0];
        const int patterns = ts.reserved[1];
        for(int p = 0; p < patterns; p++)
        {
            fr = f_read(&file, &ts, sizeof(ts), &br);
            if(fr != FR_OK || br != sizeof(ts) || ts.count < 0
               || ts.count > MidiSequencer::kMaxEvents)
                return;
            const bool keep = p < MidiSequencer::kPatterns;
            if(keep)
                seq.LoadPattern((int)t, p, ts);
            if(!read_events(ts.count, [&](int n) {
                   if(keep)
                       seq.AppendPatternEvents((int)t, p, g_seq_stage, n);
               }))
                return;
        }
        seq.FinishLoad((int)t, current);
    }
}
} // namespace

namespace
{
// The scenes, after the synths: a header, then kScenes Scene structs as
// they are in memory (see scenes.h).
struct SceneTrailer
{
    char     magic[4]; // "SCN1"
    uint32_t version;
    uint32_t count;
    uint32_t size; // sizeof(Scene) when written
};
Scene DSY_SDRAM_BSS g_scene_stage[kScenes]; // DMA can't reach DTCM
constexpr uint32_t   kMaxSceneSize = 512;
uint8_t DSY_SDRAM_BSS g_scene_read[kMaxSceneSize];

bool WriteScenes(FIL& file, const Scene* scenes)
{
    static SceneTrailer tr;
    tr = SceneTrailer{};
    memcpy(tr.magic, "SCN1", 4);
    tr.version = 1;
    tr.count   = kScenes;
    tr.size    = sizeof(Scene);
    memcpy(g_scene_stage, scenes, sizeof(g_scene_stage));
    UINT    bw;
    FRESULT fr = f_write(&file, &tr, sizeof(tr), &bw);
    bool    ok = fr == FR_OK && bw == sizeof(tr);
    if(ok)
    {
        fr = f_write(&file, g_scene_stage, sizeof(g_scene_stage), &bw);
        ok = fr == FR_OK && bw == sizeof(g_scene_stage);
    }
    if(!ok)
        SetError("scn", fr);
    return ok;
}

bool ReadScenes(FIL& file, Scene* scenes)
{
    static SceneTrailer tr;
    for(int i = 0; i < kScenes; i++)
        scenes[i] = Scene{};
    UINT br;
    if(f_read(&file, &tr, sizeof(tr), &br) != FR_OK || br != sizeof(tr)
       || memcmp(tr.magic, "SCN1", 4) != 0 || tr.size < 32 || tr.size > kMaxSceneSize
       || tr.count > 64)
        return false; // an older performance: no scenes
    // An older, shorter Scene fills what it has; the rest stays default.
    const size_t keep = tr.size < sizeof(Scene) ? tr.size : sizeof(Scene);
    for(uint32_t i = 0; i < tr.count; i++)
    {
        if(f_read(&file, g_scene_read, tr.size, &br) != FR_OK || br != tr.size)
            return false;
        if(i < (uint32_t)kScenes)
            memcpy(&scenes[i], g_scene_read, keep);
    }
    for(int i = 0; i < kScenes; i++)
        for(int t = 0; t < MidiSequencer::kTracks; t++)
        {
            Scene& s = scenes[i];
            if(s.pattern[t] >= MidiSequencer::kPatterns)
                s.pattern[t] = -1;
            if(s.chain_len[t] > MidiSequencer::kMaxChain)
                s.chain_len[t] = 0;
            for(int k = 0; k < s.chain_len[t]; k++)
                if(s.chain[t][k] < 0 || s.chain[t][k] >= MidiSequencer::kPatterns)
                    s.chain_len[t] = 0;
        }
    return true;
}

// The song, after the scenes: the same kind of header, then the Song.
bool WriteSong(FIL& file, const Song& song)
{
    static SceneTrailer tr;
    tr = SceneTrailer{};
    memcpy(tr.magic, "SNG1", 4);
    tr.version = 1;
    tr.count   = 1;
    tr.size    = sizeof(Song);
    memcpy(g_scene_read, &song, sizeof(Song));
    UINT    bw;
    FRESULT fr = f_write(&file, &tr, sizeof(tr), &bw);
    bool    ok = fr == FR_OK && bw == sizeof(tr);
    if(ok)
    {
        fr = f_write(&file, g_scene_read, sizeof(Song), &bw);
        ok = fr == FR_OK && bw == sizeof(Song);
    }
    if(!ok)
        SetError("sng", fr);
    return ok;
}

bool ReadSong(FIL& file, Song* song)
{
    static SceneTrailer tr;
    UINT br;
    if(f_read(&file, &tr, sizeof(tr), &br) != FR_OK || br != sizeof(tr)
       || memcmp(tr.magic, "SNG1", 4) != 0 || tr.size < 4 || tr.size > kMaxSceneSize)
        return false;
    if(f_read(&file, g_scene_read, tr.size, &br) != FR_OK || br != tr.size)
        return false;
    memcpy(song, g_scene_read, tr.size < sizeof(Song) ? tr.size : sizeof(Song));
    if(song->len > Song::kSteps)
        song->len = 0;
    for(int i = 0; i < song->len; i++)
    {
        SongStep& st = song->steps[i];
        if(st.scene >= kScenes)
            st.scene = 0;
        if(st.repeats < 1)
            st.repeats = 1;
        if(st.repeats > Song::kMaxRepeats)
            st.repeats = Song::kMaxRepeats;
    }
    return true;
}

// Each track's chain as it was playing, after the song: the same kind of
// header, then per track its length and kMaxChain patterns.
struct ChainSave
{
    uint8_t len;
    int8_t  chain[MidiSequencer::kMaxChain];
};

bool WriteChains(FIL& file, const MidiSequencer& seq)
{
    static SceneTrailer tr;
    tr = SceneTrailer{};
    memcpy(tr.magic, "CHN1", 4);
    tr.version = 1;
    tr.count   = MidiSequencer::kTracks;
    tr.size    = sizeof(ChainSave);
    ChainSave* out = reinterpret_cast<ChainSave*>(g_scene_read);
    for(int t = 0; t < MidiSequencer::kTracks; t++)
    {
        out[t]     = ChainSave{};
        out[t].len = (uint8_t)seq.GetChain(t, out[t].chain);
    }
    const UINT bytes = (UINT)(MidiSequencer::kTracks * sizeof(ChainSave));
    UINT       bw;
    FRESULT    fr = f_write(&file, &tr, sizeof(tr), &bw);
    bool       ok = fr == FR_OK && bw == sizeof(tr);
    if(ok)
    {
        fr = f_write(&file, g_scene_read, bytes, &bw);
        ok = fr == FR_OK && bw == bytes;
    }
    if(!ok)
        SetError("chn", fr);
    return ok;
}

bool ReadChains(FIL& file, MidiSequencer& seq)
{
    static SceneTrailer tr;
    UINT br;
    if(f_read(&file, &tr, sizeof(tr), &br) != FR_OK || br != sizeof(tr)
       || memcmp(tr.magic, "CHN1", 4) != 0 || tr.size != sizeof(ChainSave) || tr.count > 64
       || tr.count * tr.size > kMaxSceneSize)
        return false; // an older performance: no chains
    const UINT bytes = (UINT)(tr.count * tr.size);
    if(f_read(&file, g_scene_read, bytes, &br) != FR_OK || br != bytes)
        return false;
    const ChainSave* in = reinterpret_cast<const ChainSave*>(g_scene_read);
    for(uint32_t t = 0; t < tr.count && t < (uint32_t)MidiSequencer::kTracks; t++)
        if(in[t].len >= 1 && in[t].len <= MidiSequencer::kMaxChain)
            seq.LoadChain((int)t, in[t].chain, in[t].len);
    return true;
}

// The arpeggiators, after the chains: the same kind of header, then
// Arpeggiator::kSaveEntries SaveEntry -- every engine's arp, then every
// track's patterns' (see Arpeggiator::Save()).
Arpeggiator::SaveEntry DSY_SDRAM_BSS g_arp_save[Arpeggiator::kSaveEntries];

bool WriteArps(FIL& file, const Arpeggiator& arp)
{
    static SceneTrailer tr;
    tr = SceneTrailer{};
    memcpy(tr.magic, "ARP1", 4);
    tr.version = 1;
    tr.count   = Arpeggiator::kSaveEntries;
    tr.size    = sizeof(Arpeggiator::SaveEntry);
    arp.Save(g_arp_save);
    const UINT bytes = (UINT)sizeof(g_arp_save);
    UINT       bw;
    FRESULT    fr = f_write(&file, &tr, sizeof(tr), &bw);
    bool       ok = fr == FR_OK && bw == sizeof(tr);
    if(ok)
    {
        fr = f_write(&file, g_arp_save, bytes, &bw);
        ok = fr == FR_OK && bw == bytes;
    }
    if(!ok)
        SetError("arp", fr);
    return ok;
}

bool ReadArps(FIL& file, Arpeggiator& arp)
{
    static SceneTrailer tr;
    UINT br;
    if(f_read(&file, &tr, sizeof(tr), &br) != FR_OK || br != sizeof(tr)
       || memcmp(tr.magic, "ARP1", 4) != 0 || tr.size != sizeof(Arpeggiator::SaveEntry)
       || tr.count > (uint32_t)Arpeggiator::kSaveEntries)
    {
        arp.Reset(); // an older performance: no arps
        return false;
    }
    const UINT bytes = (UINT)(tr.count * tr.size);
    if(f_read(&file, g_arp_save, bytes, &br) != FR_OK || br != bytes)
    {
        arp.Reset();
        return false;
    }
    arp.Load(g_arp_save, (int)tr.count);
    return true;
}

// Global:Duck's settings, after the arps: the same kind of header, then
// one Duck::Settings as it is in memory.
bool WriteDuck(FIL& file, const Duck::Settings& duck)
{
    static SceneTrailer tr;
    tr = SceneTrailer{};
    memcpy(tr.magic, "DCK1", 4);
    tr.version = 1;
    tr.count   = 1;
    tr.size    = sizeof(Duck::Settings);
    memcpy(g_scene_read, &duck, sizeof(Duck::Settings));
    UINT    bw;
    FRESULT fr = f_write(&file, &tr, sizeof(tr), &bw);
    bool    ok = fr == FR_OK && bw == sizeof(tr);
    if(ok)
    {
        fr = f_write(&file, g_scene_read, sizeof(Duck::Settings), &bw);
        ok = fr == FR_OK && bw == sizeof(Duck::Settings);
    }
    if(!ok)
        SetError("dck", fr);
    return ok;
}

bool ReadDuck(FIL& file, Duck::Settings* duck)
{
    static SceneTrailer tr;
    *duck = Duck::Settings{}; // an older performance: off
    UINT br;
    if(f_read(&file, &tr, sizeof(tr), &br) != FR_OK || br != sizeof(tr)
       || memcmp(tr.magic, "DCK1", 4) != 0 || tr.size < 4 || tr.size > kMaxSceneSize)
        return false;
    if(f_read(&file, g_scene_read, tr.size, &br) != FR_OK || br != tr.size)
        return false;
    memcpy(duck, g_scene_read, tr.size < sizeof(Duck::Settings) ? tr.size : sizeof(Duck::Settings));
    if(duck->source < 0 || duck->source >= Duck::kSources)
        duck->source = Duck::Settings{}.source;
    if(duck->sync_index < 0 || duck->sync_index >= Duck::kSyncValues)
        duck->sync_index = Duck::Settings{}.sync_index;
    return true;
}

// Live FX's settings, after the duck: the same kind of header, then one
// LiveFx::Settings as it is in memory (the chosen effect, each one's K2).
bool WriteLiveFx(FIL& file, const LiveFx::Settings& fx)
{
    static SceneTrailer tr;
    tr = SceneTrailer{};
    memcpy(tr.magic, "LFX1", 4);
    tr.version = 1;
    tr.count   = 1;
    tr.size    = sizeof(LiveFx::Settings);
    memcpy(g_scene_read, &fx, sizeof(LiveFx::Settings));
    UINT    bw;
    FRESULT fr = f_write(&file, &tr, sizeof(tr), &bw);
    bool    ok = fr == FR_OK && bw == sizeof(tr);
    if(ok)
    {
        fr = f_write(&file, g_scene_read, sizeof(LiveFx::Settings), &bw);
        ok = fr == FR_OK && bw == sizeof(LiveFx::Settings);
    }
    if(!ok)
        SetError("lfx", fr);
    return ok;
}

void ReadLiveFx(FIL& file, LiveFx::Settings* fx)
{
    static SceneTrailer tr;
    *fx = LiveFx::Settings{}; // an older performance: the defaults
    UINT br;
    if(f_read(&file, &tr, sizeof(tr), &br) != FR_OK || br != sizeof(tr)
       || memcmp(tr.magic, "LFX1", 4) != 0 || tr.size < 4 || tr.size > kMaxSceneSize)
        return;
    if(f_read(&file, g_scene_read, tr.size, &br) != FR_OK || br != tr.size)
        return;
    memcpy(fx, g_scene_read, tr.size < sizeof(LiveFx::Settings) ? tr.size : sizeof(LiveFx::Settings));
    if(fx->effect < 0 || fx->effect >= LiveFx::kEffects)
        fx->effect = LiveFx::Settings{}.effect;
    for(float& p : fx->param)
        if(!(p >= 0.f && p <= 1.f))
            p = 0.5f;
}
} // namespace

bool Save(int                slot,
          TempoClock&        tempo,
          LooperLayer*       layers,
          int                num_layers,
          float              master_volume01,
          bool               bypass,
          FilterMode         master_filter_mode,
          float              master_filter_cutoff01,
          float              master_filter_res01,
          float              reverb_size01,
          float              bypass_reverb_send01,
          float              reverb_predelay01,
          float              reverb_prefilter01,
          float              reverb_input_diffusion1_01,
          float              reverb_input_diffusion2_01,
          float              reverb_decay_diffusion01,
          float              reverb_damping01,
          const DelayState&  delay,
          const PerformanceExtrasOut* extras,
          ProgressFn         on_progress)
{
    if(!card_ready || !ValidSlot(slot) || IsDemoRef(slot)) // the demos are read only
        return false;

    char fname[48];
    SlotFilename(slot, fname, sizeof(fname));

    if(!MakeFolderFor(false, slot))
        return false;

    // FIL/FileHeader/LayerHeader are `static` here rather than ordinary
    // locals on purpose: this project's stack lives in DTCMRAM (see
    // STM32H750IB_flash.lds's _estack, right at the top of the 128K
    // DTCMRAM region), and the SDMMC peripheral's DMA cannot reach
    // DTCMRAM at all (see fatfs.h's FatFSInterface doc comment). Handing
    // f_write()/f_read() a plain stack-local buffer as the source/
    // destination silently fails the transfer -- that's exactly what was
    // happening here: f_open() alone (no DMA, just a directory entry)
    // succeeded, so a 0-byte file would appear on the card, but the very
    // first f_write() of the header (a stack local) failed, so Save()
    // always bailed out before writing anything past that. `static`
    // places these in ordinary .bss instead, which -- like every other
    // plain global in this project -- lands in AXI SRAM, which SDMMC's
    // DMA can reach. Safe as `static` (not re-entrancy-safe) because
    // Save()/Load() are only ever called synchronously, one at a time,
    // from the main loop (see Ui::TriggerSave()/TriggerLoad()).
    ClearError();
    static FIL file;
    FRESULT    fr = f_open(&file, fname, FA_CREATE_ALWAYS | FA_WRITE);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }

    static FileHeader hdr;
    hdr = FileHeader{};
    memcpy(hdr.magic, "OURO", 4);
    hdr.version                = kFileVersion;
    hdr.num_layers              = (uint32_t)num_layers;
    hdr.bpm                     = tempo.GetBpm();
    hdr.bars                    = tempo.GetBars();
    hdr.metronome_enabled       = tempo.IsMetronomeEnabled() ? 1 : 0;
    hdr.bypass                  = bypass ? 1 : 0;
    hdr.metronome_vol01         = tempo.GetMetronomeVolume01();
    hdr.master_volume01         = master_volume01;
    hdr.master_filter_mode      = (int32_t)master_filter_mode;
    hdr.master_filter_cutoff01  = master_filter_cutoff01;
    hdr.master_filter_res01     = master_filter_res01;
    hdr.reverb_size01           = reverb_size01;
    hdr.bypass_reverb_send01    = bypass_reverb_send01;
    hdr.reverb_predelay01              = reverb_predelay01;
    hdr.reverb_prefilter01             = reverb_prefilter01;
    hdr.reverb_input_diffusion1_01     = reverb_input_diffusion1_01;
    hdr.reverb_input_diffusion2_01     = reverb_input_diffusion2_01;
    hdr.reverb_decay_diffusion01       = reverb_decay_diffusion01;
    hdr.reverb_damping01               = reverb_damping01;
    // No longer part of a performance (each synth's user presets carry
    // their own) -- written as Omni so the fields stay well-defined.
    hdr.dexed_midi_channel             = -1;
    hdr.granular_midi_channel          = -1;
    hdr.ensemble_midi_channel          = -1;
    hdr.sample_synth_midi_channel      = -1;
    WriteDelayState(hdr, delay);

    UINT bw;
    fr        = f_write(&file, &hdr, sizeof(hdr), &bw);
    bool ok   = fr == FR_OK && bw == sizeof(hdr);
    if(!ok)
        SetError("hdr", fr);

    // Total sample-halves (L+R across all layers) for progress reporting.
    size_t total_units = 0;
    for(int i = 0; i < num_layers; i++)
        total_units += layers[i].GetRecordedLength() * 2;
    size_t done_units = 0;

    for(int i = 0; ok && i < num_layers; i++)
    {
        LooperLayer& layer = layers[i];
        size_t       len   = layer.GetRecordedLength();

        static LayerHeader lh; // see the FIL/FileHeader comment above
        lh = LayerHeader{};
        lh.record_len       = (uint32_t)len;
        lh.volume01          = layer.GetVolume01();
        lh.pan01              = layer.GetPan01();
        lh.speed01            = 0.5f; // 1x -- see LayerHeader
        lh.input_gain01       = layer.GetInputGain01();
        lh.filter_mode        = (int32_t)layer.GetFilterMode();
        lh.filter_cutoff01    = layer.GetFilterCutoff01();
        lh.filter_res01       = layer.GetFilterResonance01();
        lh.effect_param_a01   = layer.GetDrive01();
        lh.effect_param_b01   = layer.GetDriveTrim01();
        lh.tremolo_depth01    = layer.GetTremoloDepth01();
        lh.tremolo_rate01     = layer.GetTremoloRate01();
        lh.reverb_send01      = layer.GetReverbSend01();
        lh.delay_send01       = layer.GetDelaySend01();

        fr = f_write(&file, &lh, sizeof(lh), &bw);
        ok = fr == FR_OK && bw == sizeof(lh);
        if(!ok)
        {
            char step[8];
            snprintf(step, sizeof(step), "lhdr%d", i);
            SetError(step, fr);
            continue;
        }
        if(len == 0)
            continue;

        // One f_write() per channel covering the whole layer -- no chunk
        // loop. See this file's own comment above kChunkSamples for why
        // (chunking here was pure per-call DMA overhead for no benefit
        // beyond progress-bar granularity -- removed after measurement).
        int16_t* srcs[2] = {layer.GetBufferL(), layer.GetBufferR()};
        for(int ch = 0; ok && ch < 2; ch++)
        {
            UINT bytes = (UINT)(len * sizeof(int16_t));
            fr = f_write(&file, srcs[ch], bytes, &bw);
            ok = fr == FR_OK && bw == bytes;
            if(!ok)
            {
                char step[8];
                snprintf(step, sizeof(step), "aud%d%d", i, ch);
                SetError(step, fr);
                break;
            }
            done_units += len;
            if(on_progress && total_units > 0)
                on_progress((float)done_units / (float)total_units);
        }
    }

    if(ok && extras && extras->seq)
        ok = WriteSequence(file, *extras->seq);
    if(ok && extras && extras->synths)
        ok = WriteSynthSnapshotBody(file, *extras->synths, extras->granular_l,
                                    extras->granular_r, extras->granular_len, nullptr);
    if(ok && extras && extras->scenes)
        ok = WriteScenes(file, extras->scenes);
    if(ok && extras && extras->scenes && extras->song)
        ok = WriteSong(file, *extras->song);
    if(ok && extras && extras->scenes && extras->song && extras->seq)
        ok = WriteChains(file, *extras->seq);
    if(ok && extras && extras->scenes && extras->song && extras->seq && extras->arp)
        ok = WriteArps(file, *extras->arp);
    if(ok && extras && extras->scenes && extras->song && extras->seq && extras->arp && extras->duck)
        ok = WriteDuck(file, *extras->duck);
    if(ok && extras && extras->scenes && extras->song && extras->seq && extras->arp && extras->duck
       && extras->live_fx)
        ok = WriteLiveFx(file, *extras->live_fx);

    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

bool Load(int          slot,
          TempoClock&  tempo,
          LooperLayer* layers,
          int          num_layers,
          float*       out_master_volume01,
          bool*        out_bypass,
          FilterMode*  out_master_filter_mode,
          float*       out_master_filter_cutoff01,
          float*       out_master_filter_res01,
          float*       out_reverb_size01,
          float*       out_bypass_reverb_send01,
          float*       out_reverb_predelay01,
          float*       out_reverb_prefilter01,
          float*       out_reverb_input_diffusion1_01,
          float*       out_reverb_input_diffusion2_01,
          float*       out_reverb_decay_diffusion01,
          float*       out_reverb_damping01,
          DelayState*  inout_delay,
          PerformanceExtrasIn* extras,
          ProgressFn   on_progress)
{
    if(!card_ready || !ValidSlot(slot))
        return false;

    char fname[48];
    SlotFilename(slot, fname, sizeof(fname));

    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment in Save() above
    FRESULT    fr = f_open(&file, fname, FA_READ);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }

    // Read only the v11-sized prefix first -- that's every byte this
    // struct had BEFORE the 6 DattorroReverb fields (v12) or the 2
    // MIDI-channel fields (v13) were appended, so it's always present
    // (and always in this same shape) whether the file on disk is v11,
    // v12, or v13. Reading `sizeof(hdr)` (the full current size)
    // unconditionally would, for an older file, read past its real
    // header into whatever LayerHeader/audio bytes follow it in the
    // same file -- there's no EOF to stop it early, since the rest of
    // the file is still real content, just not more header. Each
    // version's own fields are read (or defaulted) incrementally below,
    // one chunk per version step, rather than a single binary check --
    // this is what lets v11 support keep working even after v13 adds
    // its own fields on top of what v12 already added.
    static FileHeader hdr;
    hdr = FileHeader{};
    UINT br;
    fr      = f_read(&file, &hdr, kFileHeaderV11Size, &br);
    bool ok = fr == FR_OK && br == (UINT)kFileHeaderV11Size;
    bool version_ok
        = ok && memcmp(hdr.magic, "OURO", 4) == 0
          && (hdr.version == kFileVersion || hdr.version == kFileVersionV17
              || hdr.version == kFileVersionV16
              || hdr.version == kFileVersionV15
              || hdr.version == kFileVersionV14
              || hdr.version == kFileVersionV13 || hdr.version == kFileVersionV12
              || hdr.version == kFileVersionPrev);

    if(ok && version_ok && hdr.version >= kFileVersionV12)
    {
        // v12 or newer -- the 6 reverb fields are real, read them too
        // (continuing from the current file position, right after the
        // v11 prefix above).
        UINT br2;
        fr = f_read(&file, &hdr.reverb_predelay01, kFileHeaderV12Size - kFileHeaderV11Size,
                     &br2);
        ok = fr == FR_OK && br2 == (UINT)(kFileHeaderV12Size - kFileHeaderV11Size);
    }
    else if(ok && version_ok)
    {
        // v11 -- default the 6 reverb fields to the Dattorro library's
        // own tuned values (same ones DattorroReverb::Init() uses), not
        // zero.
        hdr.reverb_predelay01          = 0.1f;
        hdr.reverb_prefilter01         = 0.85f;
        hdr.reverb_input_diffusion1_01 = 0.75f;
        hdr.reverb_input_diffusion2_01 = 0.625f;
        hdr.reverb_decay_diffusion01   = 0.70f;
        hdr.reverb_damping01           = 0.05f; // -> internal damping_amount_ 0.95
    }

    if(ok && version_ok && hdr.version >= kFileVersionV13)
    {
        // v13 or newer -- the 2 Dexed/Granular MIDI-channel fields are
        // real, read them too.
        UINT br3;
        fr = f_read(&file, &hdr.dexed_midi_channel, kFileHeaderV13Size - kFileHeaderV12Size,
                     &br3);
        ok = fr == FR_OK && br3 == (UINT)(kFileHeaderV13Size - kFileHeaderV12Size);
    }
    else if(ok && version_ok)
    {
        // v11 or v12 -- no MIDI-channel fields on disk yet; default both
        // to Omni, matching this project's own behavior before
        // per-engine routing existed.
        hdr.dexed_midi_channel    = -1;
        hdr.granular_midi_channel = -1;
    }

    if(ok && version_ok && hdr.version >= kFileVersionV14)
    {
        // v14 or newer -- the Ensemble MIDI-channel field is real, read
        // it too.
        UINT br4;
        fr = f_read(&file, &hdr.ensemble_midi_channel, kFileHeaderV14Size - kFileHeaderV13Size,
                     &br4);
        ok = fr == FR_OK && br4 == (UINT)(kFileHeaderV14Size - kFileHeaderV13Size);
    }
    else if(ok && version_ok)
    {
        // v11, v12, or v13 -- no Ensemble MIDI-channel field on disk
        // yet; default to Omni, same reasoning as dexed/granular above.
        hdr.ensemble_midi_channel = -1;
    }

    if(ok && version_ok && hdr.version >= kFileVersionV15)
    {
        // v15 or newer -- the SampleSynth MIDI-channel field is real, read it too.
        UINT br5;
        fr = f_read(&file, &hdr.sample_synth_midi_channel, kFileHeaderV15Size - kFileHeaderV14Size,
                     &br5);
        ok = fr == FR_OK && br5 == (UINT)(kFileHeaderV15Size - kFileHeaderV14Size);
    }
    else if(ok && version_ok)
    {
        // v11, v12, v13, or v14 -- no SampleSynth MIDI-channel field on
        // disk yet; default to Omni, same reasoning as the others above.
        hdr.sample_synth_midi_channel = -1;
    }

    // v16 -- the delay block. Older files never stored it, so it's simply
    // not read (and the live delay left as it is, see below).
    bool has_delay = ok && version_ok && hdr.version >= kFileVersionV16;
    if(has_delay)
    {
        UINT br6;
        fr = f_read(&file, &hdr.delay_time01, sizeof(FileHeader) - kFileHeaderV15Size, &br6);
        ok = fr == FR_OK && br6 == (UINT)(sizeof(FileHeader) - kFileHeaderV15Size);
    }

    if(!ok || !version_ok)
    {
        if(ok && !version_ok)
            SetError("magic", FR_OK); // not a FatFS error -- file content itself is wrong
        else if(!ok)
            SetError("hdr", fr);
        ok = false;
    }

    if(ok)
    {
        // Layers must be cleared (and the tempo unlocked) before BPM/Bars
        // can change -- see TempoClock::SetBpm()/SetBars(). Clearing here
        // also discards whatever was in memory before the load, which is
        // the intended "Load replaces the current in-memory performance"
        // behaviour (the file on disk for whatever was loaded/saved
        // before is untouched either way).
        tempo.Unlock();
        for(int i = 0; i < num_layers; i++)
            layers[i].Clear();

        tempo.Restore(hdr.bpm, hdr.bars); // MIDI tracks can have more bars than audio fits
        tempo.SetMetronomeEnabled(hdr.metronome_enabled != 0);
        tempo.SetMetronomeVolume01(hdr.metronome_vol01);
        // Every restored layer's play_pos_ starts at 0 (see
        // RestoreRecordedLength() below) -- the tempo's own phase needs
        // the same "sample 0 of bar 1" reset, or the metronome/beat
        // indicator resumes wherever it happened to be instead of
        // aligned with the newly loaded audio. Caller (Ui::TriggerLoad())
        // keeps the audio engine suspended across this whole call so
        // nothing advances either phase in between.
        tempo.ResetPhase();

        *out_master_volume01        = hdr.master_volume01;
        *out_bypass                  = hdr.bypass != 0;
        *out_master_filter_mode      = (FilterMode)hdr.master_filter_mode;
        *out_master_filter_cutoff01  = hdr.master_filter_cutoff01;
        *out_master_filter_res01     = hdr.master_filter_res01;
        *out_reverb_size01           = hdr.reverb_size01;
        *out_bypass_reverb_send01    = hdr.bypass_reverb_send01;
        *out_reverb_predelay01              = hdr.reverb_predelay01;
        *out_reverb_prefilter01             = hdr.reverb_prefilter01;
        *out_reverb_input_diffusion1_01     = hdr.reverb_input_diffusion1_01;
        *out_reverb_input_diffusion2_01     = hdr.reverb_input_diffusion2_01;
        *out_reverb_decay_diffusion01       = hdr.reverb_decay_diffusion01;
        *out_reverb_damping01               = hdr.reverb_damping01;
        if(has_delay && inout_delay)
            ReadDelayState(hdr, inout_delay);
    }

    int n = ok ? (int)hdr.num_layers : 0;
    if(n > num_layers)
        n = num_layers; // tolerate a saved file with fewer/more layers than we have now

    // Total sample-halves across all layers actually being restored, read
    // up front from each layer's header for progress reporting.
    size_t total_units = 0;
    size_t done_units  = 0;

    for(int i = 0; ok && i < n; i++)
    {
        static LayerHeader lh; // see the DTCMRAM/DMA comment in Save() above
        lh = LayerHeader{};
        const UINT lh_size = hdr.version >= kFileVersionV17 ? (UINT)sizeof(lh) : (UINT)kLayerHeaderV16Size;
        fr = f_read(&file, &lh, lh_size, &br);
        ok = fr == FR_OK && br == lh_size;
        if(!ok)
        {
            char step[8];
            snprintf(step, sizeof(step), "lhdr%d", i);
            SetError(step, fr);
            break;
        }

        LooperLayer& layer = layers[i];
        layer.SetVolume01(lh.volume01);
        layer.SetPan01(lh.pan01);
        layer.SetInputGain01(lh.input_gain01);
        layer.SetFilterMode((FilterMode)lh.filter_mode);
        layer.SetFilterCutoff01(lh.filter_cutoff01);
        layer.SetFilterResonance01(lh.filter_res01);
        // Drive and Tremolo; an older file's one effect carries over if
        // it was one of these two (the rest were removed), else both off.
        const bool v17 = hdr.version >= kFileVersionV17;
        layer.SetDrive01(v17 || lh.effect == kOldEffectDrive ? lh.effect_param_a01 : 0.f);
        layer.SetDriveTrim01(v17 || lh.effect == kOldEffectDrive ? lh.effect_param_b01 : 0.5f);
        layer.SetTremoloDepth01(v17 ? lh.tremolo_depth01
                                    : lh.effect == kOldEffectTremolo ? lh.effect_param_a01 : 0.f);
        layer.SetTremoloRate01(v17 ? lh.tremolo_rate01
                                   : lh.effect == kOldEffectTremolo ? lh.effect_param_b01 : 0.4f);
        layer.SetReverbSend01(lh.reverb_send01);
        layer.SetDelaySend01(lh.delay_send01);

        size_t len = lh.record_len;
        if(len > layer.GetBufferSize())
            len = layer.GetBufferSize(); // guard against a corrupt/foreign file

        total_units += len * 2;

        if(len > 0)
        {
            // One f_read() per channel covering the whole layer -- see
            // Save()'s own comment on why chunking bought nothing here.
            int16_t* dsts[2] = {layer.GetBufferL(), layer.GetBufferR()};
            for(int ch = 0; ok && ch < 2; ch++)
            {
                ok = hdr.version >= kFileVersion
                         ? ReadLoop16(file, dsts[ch], len, &fr)
                         : ReadLoopFloat(file, dsts[ch], len, layer.GetBufferSize(), &fr);
                if(!ok)
                {
                    char step[8];
                    snprintf(step, sizeof(step), "aud%d%d", i, ch);
                    SetError(step, fr);
                    break;
                }
                done_units += len;
                if(on_progress && total_units > 0)
                    on_progress((float)done_units / (float)total_units);
            }
        }
        layer.RestoreRecordedLength(len);
    }

    // The sequencer, then the synths -- each only if the file carries it
    // (a performance from before them ends after the layers).
    if(ok && extras && extras->seq)
        ReadSequence(file, *extras->seq);
    if(ok && extras && extras->synths)
    {
        const char saved_err[2] = {GetLastError()[0], 0};
        extras->synths_loaded   = ReadSynthSnapshotBody(
            file, extras->synths, extras->granular_l, extras->granular_r,
            extras->granular_capacity, &extras->granular_len, nullptr);
        if(!extras->synths_loaded && saved_err[0] == '\0')
            ClearError(); // just an older file -- not a failed load
    }
    if(extras && extras->scenes)
    {
        const bool has = ok && extras->synths_loaded && ReadScenes(file, extras->scenes);
        if(!has)
            for(int i = 0; i < kScenes; i++)
                extras->scenes[i] = Scene{};
        if(extras->song)
        {
            *extras->song = Song{};
            const bool chains = has && ReadSong(file, extras->song) && extras->seq
                                && ReadChains(file, *extras->seq);
            bool arps = false;
            if(extras->arp)
            {
                if(chains)
                    arps = ReadArps(file, *extras->arp);
                else
                    extras->arp->Reset();
            }
            bool duck = false;
            if(extras->duck)
            {
                if(arps)
                    duck = ReadDuck(file, extras->duck);
                else
                    *extras->duck = Duck::Settings{};
            }
            if(extras->live_fx)
            {
                if(duck)
                    ReadLiveFx(file, extras->live_fx);
                else
                    *extras->live_fx = LiveFx::Settings{};
            }
        }
    }

    f_close(&file);
    return ok;
}

namespace
{
// Header + one raw GranularPresetData block + audio_len samples each of
// L then R (float32, chunked -- see kChunkSamples), same shape as Save()'s
// own per-layer audio. audio_len lives in the header (not implied by file
// size alone) so a short/empty capture doesn't need padding to a fixed
// size.
struct GranularPresetFileHeader
{
    char     magic[4]; // "GRNP"
    uint32_t version;
    uint32_t audio_len;
};
// 10: added GranularPresetData::reverb_send01 -- a plain clean-reject
// bump like every one before it (see LoadGranularPreset()'s own
// version check), not a backward-compatible chain the way Performance
// files have for their own reverb fields -- this format has never
// carried that, so existing v9 Grains presets will need re-saving
// after this update, not just reload with a defaulted field. Briefly
// suspected (and directly ruled out by testing a revert of just this
// field) as the cause of a real save failure, which turned out instead
// to be Save()/SaveGranularPreset() never suspending the audio engine
// during a long SD write the way Load()/Export() already do -- see
// Ui::TriggerSave()'s/TriggerSaveGranularPreset()'s own comment on
// g_audio_suspended.
//
// 11: + output_level01/pan01/gain01/delay_send01/midi_channel, appended.
// Unlike every bump before it, v10 still loads: the audio follows the
// data block directly, so a v10 file is just the data cut short before
// output_level01, and those fields keep their "not stored" defaults.
//
// 12: + density01/spray01/scan_speed01/scan_mode/poly (the one-cloud,
// 4-voice engine), appended the same way. v10/v11 files still load:
// those fields keep their "not stored" defaults and ApplyPreset()
// converts the old two-cloud settings.
constexpr uint32_t kGranularPresetFileVersion   = 12;
constexpr uint32_t kGranularPresetFileVersionV11 = 11;
constexpr uint32_t kGranularPresetFileVersionV10 = 10;
constexpr size_t   kGranularPresetDataV10Size
    = offsetof(GranularEngine::GranularPresetData, output_level01);
constexpr size_t   kGranularPresetDataV11Size
    = offsetof(GranularEngine::GranularPresetData, density01);

// Same shape as GranularPresetFileHeader above, own magic/version. No
// audio, so no audio_len field -- just the header plus one raw
// DexedPresetData block, a single small f_write()/f_read() like the
// removed Fm/Pad presets used.
struct DexedPresetFileHeader
{
    char     magic[4]; // "DEXP"
    uint32_t version;
};
constexpr uint32_t kDexedPresetFileVersion   = 7; // + max_voices
constexpr uint32_t kDexedPresetFileVersionV6 = 6; // + op_switch, still loadable
constexpr uint32_t kDexedPresetFileVersionV5 = 5; // + mod_wheel_target/midi_channel, still loadable
constexpr uint32_t kDexedPresetFileVersionV4 = 4; // + gain01, still loadable
constexpr uint32_t kDexedPresetFileVersionV3 = 3; // + fold_amount01/fold_trim01, still loadable
constexpr uint32_t kDexedPresetFileVersionV2 = 2; // still loadable
// Same offsetof()-based incremental-version marker FileHeader/LayerHeader
// already use (see kFileHeaderV11Size's own comment) -- everything up
// to here is common to both v2 and v3; the 2 new trailing fields are
// read only for v3, defaulted (via DexedPresetData's own member
// initializers) for v2.
constexpr size_t kDexedPresetDataV2Size
    = offsetof(DexedSynth::DexedPresetData, fold_amount01);
// ...and the end of v3's (just before gain01).
constexpr size_t kDexedPresetDataV3Size
    = offsetof(DexedSynth::DexedPresetData, gain01);
// ...and the end of v4's (just before mod_wheel_target).
constexpr size_t kDexedPresetDataV4Size
    = offsetof(DexedSynth::DexedPresetData, mod_wheel_target);
// ...and the end of v5's (just before op_switch).
constexpr size_t kDexedPresetDataV5Size
    = offsetof(DexedSynth::DexedPresetData, op_switch);
// ...and the end of v6's (just before max_voices).
constexpr size_t kDexedPresetDataV6Size
    = offsetof(DexedSynth::DexedPresetData, max_voices);

// Same shape as DexedPresetFileHeader above, own magic/version -- a
// single, non-incremental version check is enough here (no backward-
// compatible chain needed yet, same starting point Dexed's own v1/v2
// presets had before fold_amount01/fold_trim01 were added).
struct EnsemblePresetFileHeader
{
    char     magic[4]; // "ENSP"
    uint32_t version;
};
constexpr uint32_t kEnsemblePresetFileVersion   = 6; // v6: + the LFO
constexpr uint32_t kEnsemblePresetFileVersionV5 = 5; // v5: + vel_sens01
constexpr uint32_t kEnsemblePresetFileVersionV4 = 4; // v4: + max_voices, Organ fields
constexpr uint32_t kEnsemblePresetFileVersionV3 = 3; // v3: + mod_wheel_target/midi_channel
constexpr uint32_t kEnsemblePresetFileVersionV2 = 2; // v2: + gain01
constexpr uint32_t kEnsemblePresetFileVersionV1 = 1;
constexpr size_t   kEnsemblePresetDataV1Size
    = offsetof(EnsembleSynth::EnsemblePresetData, gain01);
constexpr size_t   kEnsemblePresetDataV2Size
    = offsetof(EnsembleSynth::EnsemblePresetData, mod_wheel_target);
constexpr size_t   kEnsemblePresetDataV3Size
    = offsetof(EnsembleSynth::EnsemblePresetData, max_voices);
constexpr size_t   kEnsemblePresetDataV4Size
    = offsetof(EnsembleSynth::EnsemblePresetData, vel_sens01);
constexpr size_t   kEnsemblePresetDataV5Size
    = offsetof(EnsembleSynth::EnsemblePresetData, lfo_wave);
} // namespace

namespace
{
// The file write itself, shared by numbered user saves and library
// captures -- the caller has already made sure fname's folder exists.
bool SaveGranularPresetFile(const char*                               fname,
                            const GranularEngine::GranularPresetData& preset,
                            const float*                              audio_l,
                            const float*                              audio_r,
                            size_t                                    audio_len,
                            ProgressFn                                on_progress);
bool LoadGranularPresetFile(const char*                         fname,
                            GranularEngine::GranularPresetData* out_preset,
                            float*                              out_audio_l,
                            float*                              out_audio_r,
                            size_t                              audio_capacity,
                            size_t*                             out_audio_len,
                            ProgressFn                          on_progress);
} // namespace

bool SaveGranularPreset(int                                       slot,
                        const GranularEngine::GranularPresetData& preset,
                        const float*                              audio_l,
                        const float*                              audio_r,
                        size_t                                    audio_len,
                        ProgressFn                                on_progress)
{
    if(!card_ready || slot < 1 || slot > kMaxGranularPresets)
        return false;

    char fname[24];
    GranularPresetFilename(slot, fname, sizeof(fname));

    FRESULT mkdir_res = f_mkdir("GRAINS");
    if(mkdir_res != FR_OK && mkdir_res != FR_EXIST)
    {
        SetError("mkdir", mkdir_res);
        return false;
    }
    return SaveGranularPresetFile(fname, preset, audio_l, audio_r, audio_len, on_progress);
}

bool LoadGranularPreset(int                                  slot,
                        GranularEngine::GranularPresetData* out_preset,
                        float*                               out_audio_l,
                        float*                               out_audio_r,
                        size_t                                audio_capacity,
                        size_t*                               out_audio_len,
                        ProgressFn                            on_progress)
{
    if(!card_ready || slot < 1 || slot > kMaxGranularPresets || !out_preset || !out_audio_len)
        return false;

    char fname[24];
    GranularPresetFilename(slot, fname, sizeof(fname));
    return LoadGranularPresetFile(fname, out_preset, out_audio_l, out_audio_r, audio_capacity,
                                  out_audio_len, on_progress);
}

namespace
{
bool SaveGranularPresetFile(const char*                               fname,
                            const GranularEngine::GranularPresetData& preset,
                            const float*                              audio_l,
                            const float*                              audio_r,
                            size_t                                    audio_len,
                            ProgressFn                                on_progress)
{
    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, fname, FA_CREATE_ALWAYS | FA_WRITE);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }

    static GranularPresetFileHeader hdr;
    hdr = GranularPresetFileHeader{};
    memcpy(hdr.magic, "GRNP", 4);
    hdr.version   = kGranularPresetFileVersion;
    hdr.audio_len = (uint32_t)audio_len;

    static GranularEngine::GranularPresetData data;
    data = preset;

    UINT bw;
    fr      = f_write(&file, &hdr, sizeof(hdr), &bw);
    bool ok = fr == FR_OK && bw == sizeof(hdr);
    if(ok)
    {
        fr = f_write(&file, &data, sizeof(data), &bw);
        ok = fr == FR_OK && bw == sizeof(data);
    }
    if(!ok)
        SetError("hdr", fr);

    size_t total_units = audio_len * 2;
    size_t done_units  = 0;
    // One f_write() per channel covering the whole capture -- see
    // Save()'s own comment on why chunking bought nothing here.
    const float* srcs[2] = {audio_l, audio_r};
    for(int ch = 0; ok && ch < 2; ch++)
    {
        UINT bytes = (UINT)(audio_len * sizeof(float));
        fr = f_write(&file, srcs[ch], bytes, &bw);
        ok = fr == FR_OK && bw == bytes;
        if(!ok)
        {
            char step[8];
            snprintf(step, sizeof(step), "aud%d", ch);
            SetError(step, fr);
            break;
        }
        done_units += audio_len;
        if(on_progress && total_units > 0)
            on_progress((float)done_units / (float)total_units);
    }

    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

bool LoadGranularPresetFile(const char*                         fname,
                            GranularEngine::GranularPresetData* out_preset,
                            float*                              out_audio_l,
                            float*                              out_audio_r,
                            size_t                              audio_capacity,
                            size_t*                             out_audio_len,
                            ProgressFn                          on_progress)
{
    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, fname, FA_READ);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }

    static GranularPresetFileHeader hdr;
    hdr = GranularPresetFileHeader{};
    UINT br;
    fr      = f_read(&file, &hdr, sizeof(hdr), &br);
    bool ok = fr == FR_OK && br == sizeof(hdr);
    if(ok
       && (memcmp(hdr.magic, "GRNP", 4) != 0
           || (hdr.version != kGranularPresetFileVersion
               && hdr.version != kGranularPresetFileVersionV11
               && hdr.version != kGranularPresetFileVersionV10)))
    {
        ok = false;
        SetError("magic", FR_OK); // not a FatFS error -- file content itself is wrong
    }
    else if(!ok)
    {
        SetError("hdr", fr);
    }

    static GranularEngine::GranularPresetData data;
    data = GranularEngine::GranularPresetData{};
    if(ok)
    {
        UINT want = hdr.version == kGranularPresetFileVersionV10   ? (UINT)kGranularPresetDataV10Size
                    : hdr.version == kGranularPresetFileVersionV11 ? (UINT)kGranularPresetDataV11Size
                                                                   : (UINT)sizeof(data);
        fr = f_read(&file, &data, want, &br);
        ok = fr == FR_OK && br == want;
        if(!ok)
            SetError("data", fr);
    }
    if(ok)
        *out_preset = data;

    size_t len = ok ? (size_t)hdr.audio_len : 0;
    if(len > audio_capacity)
        len = audio_capacity; // never write past what the caller actually owns
    *out_audio_len = len;

    size_t total_units = len * 2;
    size_t done_units  = 0;
    // One f_read() per channel covering the whole capture -- see
    // Save()'s own comment on why chunking bought nothing here.
    float* dsts[2]       = {out_audio_l, out_audio_r};
    for(int ch = 0; ok && ch < 2; ch++)
    {
        UINT bytes = (UINT)(len * sizeof(float));
        fr = f_read(&file, dsts[ch], bytes, &br);
        ok = fr == FR_OK && br == bytes;
        if(!ok)
        {
            char step[8];
            snprintf(step, sizeof(step), "aud%d", ch);
            SetError(step, fr);
            break;
        }
        done_units += len;
        if(on_progress && total_units > 0)
            on_progress((float)done_units / (float)total_units);
    }

    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

} // namespace

int ListGranularPresets(int* out_numbers, int max_out)
{
    return ListSlotFolder("GRAINS", "PRES", 1, kMaxGranularPresets, out_numbers, max_out);
}

int NextFreeGranularPresetSlot()
{
    return NextFreeSlotFolder("GRAINS", "PRES", 1, kMaxGranularPresets);
}

bool DeleteGranularPreset(int slot, int* loaded_slot_inout)
{
    if(!card_ready || slot < 1 || slot > kMaxGranularPresets)
        return false;
    char fname[24];
    GranularPresetFilename(slot, fname, sizeof(fname));
    if(!DeleteFileGeneric(fname))
        return false;
    if(loaded_slot_inout && *loaded_slot_inout == slot)
        *loaded_slot_inout = 0;
    CompactSlotsAfterDelete(slot, kMaxGranularPresets, GranularPresetFilename, loaded_slot_inout);
    return true;
}

bool DuplicateGranularPreset(int slot, int* out_new_slot, ProgressFn on_progress)
{
    if(!out_new_slot)
        return false;
    *out_new_slot = -1;
    if(!card_ready || slot < 1 || slot > kMaxGranularPresets)
        return false;
    char    src[24];
    FILINFO fno;
    GranularPresetFilename(slot, src, sizeof(src));
    if(f_stat(src, &fno) != FR_OK)
    {
        SetError("dupsrc", FR_NO_FILE);
        return false;
    }
    int new_slot = NextFreeGranularPresetSlot();
    if(new_slot < 0)
    {
        SetError("dupslot", FR_OK);
        return false;
    }
    char dst[24];
    GranularPresetFilename(new_slot, dst, sizeof(dst));
    if(!CopyFileChunked(src, dst, on_progress))
        return false;
    *out_new_slot = new_slot;
    return true;
}

namespace
{
// "CAPTURED12" -> 12; 0 if name isn't CAPTURED + 1..99 (no leading zeros).
int ParseGranularCapturedBank(const char* name)
{
    const char* prefix = "CAPTURED";
    size_t      plen   = strlen(prefix);
    if(strncmp(name, prefix, plen) != 0)
        return 0;
    const char* d = name + plen;
    if(d[0] < '1' || d[0] > '9')
        return 0;
    int n = 0;
    for(; *d; d++)
    {
        if(*d < '0' || *d > '9')
            return 0;
        n = n * 10 + (*d - '0');
        if(n > kMaxGranularCapturedBanks)
            return 0;
    }
    return n;
}

bool IsDatName(const char* fname)
{
    size_t len = strlen(fname);
    return len > 4 && strcasecmp(fname + len - 4, ".dat") == 0;
}
} // namespace

int ListGranularCapturedBanks(uint8_t* out_numbers, int max_out)
{
    if(!card_ready || !out_numbers)
        return 0;
    static DIR dir; // see the DTCMRAM/DMA comment on Save() above
    if(f_opendir(&dir, "GRAINS") != FR_OK)
        return 0;
    int            count = 0;
    static FILINFO fno; // see the DTCMRAM/DMA comment on Save() above
    while(count < max_out && f_readdir(&dir, &fno) == FR_OK && fno.fname[0] != 0)
    {
        if(!(fno.fattrib & AM_DIR))
            continue;
        int n = ParseGranularCapturedBank(fno.fname);
        if(n == 0)
            continue;
        int j = count - 1; // insert in ascending order
        while(j >= 0 && out_numbers[j] > n)
        {
            out_numbers[j + 1] = out_numbers[j];
            j--;
        }
        out_numbers[j + 1] = (uint8_t)n;
        count++;
    }
    f_closedir(&dir);
    return count;
}

int ListGranularLibraryItems(const char* folder, char out_names[][kMaxGranularLibNameLen + 1],
                             int max_out)
{
    if(!card_ready || !folder || !out_names)
        return 0;
    char path[48];
    snprintf(path, sizeof(path), "GRAINS/%s", folder);
    static DIR dir; // see the DTCMRAM/DMA comment on Save() above
    if(f_opendir(&dir, path) != FR_OK)
        return 0; // no such folder yet -- nothing to list
    int            count = 0;
    static FILINFO fno; // see the DTCMRAM/DMA comment on Save() above
    while(count < max_out && f_readdir(&dir, &fno) == FR_OK && fno.fname[0] != 0)
    {
        if(fno.fname[0] == '.' || (fno.fattrib & AM_DIR) || !IsDatName(fno.fname))
            continue; // AppleDouble sidecars, subfolders, anything else
        if(strlen(fno.fname) > kMaxGranularLibNameLen)
            continue;
        snprintf(out_names[count], kMaxGranularLibNameLen + 1, "%s", fno.fname);
        count++;
    }
    f_closedir(&dir);
    // Insertion sort, same as SortNames() -- a few dozen names at most.
    static char tmp[kMaxGranularLibNameLen + 1];
    for(int i = 1; i < count; i++)
    {
        memcpy(tmp, out_names[i], sizeof(tmp));
        int j = i - 1;
        while(j >= 0 && strcasecmp(out_names[j], tmp) > 0)
        {
            memcpy(out_names[j + 1], out_names[j], sizeof(tmp));
            j--;
        }
        memcpy(out_names[j + 1], tmp, sizeof(tmp));
    }
    return count;
}

bool LoadGranularLibraryPreset(const char*                         folder,
                               const char*                         name,
                               GranularEngine::GranularPresetData* out_preset,
                               float*                              out_audio_l,
                               float*                              out_audio_r,
                               size_t                              audio_capacity,
                               size_t*                             out_audio_len,
                               ProgressFn                          on_progress)
{
    if(!card_ready || !folder || !name || !out_preset || !out_audio_len)
        return false;
    char fname[96];
    snprintf(fname, sizeof(fname), "GRAINS/%s/%s", folder, name);
    return LoadGranularPresetFile(fname, out_preset, out_audio_l, out_audio_r, audio_capacity,
                                  out_audio_len, on_progress);
}

bool SaveGranularCapture(const GranularEngine::GranularPresetData& preset,
                         const float*                              audio_l,
                         const float*                              audio_r,
                         size_t                                    audio_len,
                         char*                                     out_folder,
                         size_t                                    out_folder_size,
                         char*                                     out_name,
                         size_t                                    out_name_size,
                         ProgressFn                                on_progress)
{
    if(!card_ready)
        return false;
    FRESULT fr = f_mkdir("GRAINS");
    if(fr != FR_OK && fr != FR_EXIST)
    {
        SetError("mkdir", fr);
        return false;
    }
    // The highest existing bank if it has a free CAPnnn.DAT, else the next
    // bank number up -- same "never refill older banks" rule as
    // FindSampleBankWithSpace().
    static uint8_t banks[kMaxGranularCapturedBanks];
    int            bank_count = ListGranularCapturedBanks(banks, kMaxGranularCapturedBanks);
    char           fname[48];
    FILINFO        fno;
    for(int i = bank_count > 0 ? bank_count - 1 : 0; i < bank_count; i++)
    {
        for(int n = 1; n <= kGranularCapturedPerBank; n++)
        {
            snprintf(fname, sizeof(fname), "GRAINS/CAPTURED%d/CAP%03d.DAT", banks[i], n);
            if(f_stat(fname, &fno) == FR_OK)
                continue;
            if(!SaveGranularPresetFile(fname, preset, audio_l, audio_r, audio_len, on_progress))
                return false;
            snprintf(out_folder, out_folder_size, "CAPTURED%d", banks[i]);
            snprintf(out_name, out_name_size, "CAP%03d.DAT", n);
            return true;
        }
    }
    for(int b = bank_count > 0 ? banks[bank_count - 1] + 1 : 1; b <= kMaxGranularCapturedBanks; b++)
    {
        char folder[32];
        snprintf(folder, sizeof(folder), "GRAINS/CAPTURED%d", b);
        fr = f_mkdir(folder);
        if(fr != FR_OK && fr != FR_EXIST)
        {
            SetError("mkdir", fr);
            return false;
        }
        snprintf(fname, sizeof(fname), "%s/CAP001.DAT", folder);
        if(!SaveGranularPresetFile(fname, preset, audio_l, audio_r, audio_len, on_progress))
            return false;
        snprintf(out_folder, out_folder_size, "CAPTURED%d", b);
        snprintf(out_name, out_name_size, "CAP001.DAT");
        return true;
    }
    SetError("banksfull", FR_OK);
    return false;
}

namespace
{
void GranularCaptureFilename(int bank, int n, char* out, size_t out_size)
{
    snprintf(out, out_size, "GRAINS/CAPTURED%d/CAP%03d.DAT", bank, n);
}
} // namespace

bool DeleteGranularCapture(int bank, int n)
{
    if(!card_ready || bank < 1 || n < 1 || n > kGranularCapturedPerBank)
        return false;
    char fname[48];
    GranularCaptureFilename(bank, n, fname, sizeof(fname));
    if(!DeleteFileGeneric(fname))
        return false;
    // Close the gap, same as DeleteSampleSynthCapture().
    int target = n;
    for(int src = n + 1; src <= kGranularCapturedPerBank; src++)
    {
        char    src_name[48];
        FILINFO fno;
        GranularCaptureFilename(bank, src, src_name, sizeof(src_name));
        if(f_stat(src_name, &fno) != FR_OK)
            continue;
        char dst_name[48];
        GranularCaptureFilename(bank, target, dst_name, sizeof(dst_name));
        f_rename(src_name, dst_name);
        target++;
    }
    return true;
}

bool DuplicateGranularCapture(int bank, int n, int* out_new_n, ProgressFn on_progress)
{
    if(!out_new_n)
        return false;
    *out_new_n = -1;
    if(!card_ready || bank < 1 || n < 1 || n > kGranularCapturedPerBank)
        return false;
    char    src[48];
    FILINFO fno;
    GranularCaptureFilename(bank, n, src, sizeof(src));
    if(f_stat(src, &fno) != FR_OK)
    {
        SetError("dupsrc", FR_NO_FILE);
        return false;
    }
    int new_n = -1;
    for(int i = 1; i <= kGranularCapturedPerBank; i++)
    {
        char fname[48];
        GranularCaptureFilename(bank, i, fname, sizeof(fname));
        if(f_stat(fname, &fno) != FR_OK)
        {
            new_n = i;
            break;
        }
    }
    if(new_n < 0)
    {
        SetError("full", FR_OK); // stays in the same folder, like the Sampler's
        return false;
    }
    char dst[48];
    GranularCaptureFilename(bank, new_n, dst, sizeof(dst));
    if(!CopyFileChunked(src, dst, on_progress))
        return false;
    *out_new_n = new_n;
    return true;
}

bool SaveDexedPreset(int slot, const DexedSynth::DexedPresetData& preset)
{
    if(!card_ready || slot <= DexedSynth::GetNumFactoryPresets() || slot > kMaxDexedPresets)
        return false;

    char fname[24];
    DexedPresetFilename(slot, fname, sizeof(fname));

    FRESULT mkdir_res = f_mkdir("DEXED");
    if(mkdir_res != FR_OK && mkdir_res != FR_EXIST)
    {
        SetError("mkdir", mkdir_res);
        return false;
    }

    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, fname, FA_CREATE_ALWAYS | FA_WRITE);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }

    static DexedPresetFileHeader hdr;
    hdr = DexedPresetFileHeader{};
    memcpy(hdr.magic, "DEXP", 4);
    hdr.version = kDexedPresetFileVersion;

    static DexedSynth::DexedPresetData data;
    data = preset;

    UINT bw;
    fr      = f_write(&file, &hdr, sizeof(hdr), &bw);
    bool ok = fr == FR_OK && bw == sizeof(hdr);
    if(ok)
    {
        fr = f_write(&file, &data, sizeof(data), &bw);
        ok = fr == FR_OK && bw == sizeof(data);
    }
    if(!ok)
        SetError("data", fr);

    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

bool LoadDexedPreset(int slot, DexedSynth::DexedPresetData* out_preset)
{
    if(slot < 1 || slot > kMaxDexedPresets || !out_preset)
        return false;
    if(slot <= DexedSynth::GetNumFactoryPresets())
    {
        *out_preset = DexedSynth::GetFactoryPreset(slot - 1);
        return true;
    }
    if(!card_ready)
        return false;

    char fname[24];
    DexedPresetFilename(slot, fname, sizeof(fname));

    ClearError();
    static FIL file;
    FRESULT    fr = f_open(&file, fname, FA_READ);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }

    static DexedPresetFileHeader hdr;
    hdr = DexedPresetFileHeader{};
    UINT br;
    fr      = f_read(&file, &hdr, sizeof(hdr), &br);
    bool ok = fr == FR_OK && br == sizeof(hdr);
    if(ok
       && (memcmp(hdr.magic, "DEXP", 4) != 0
           || (hdr.version != kDexedPresetFileVersion
               && hdr.version != kDexedPresetFileVersionV6
               && hdr.version != kDexedPresetFileVersionV5
               && hdr.version != kDexedPresetFileVersionV4
               && hdr.version != kDexedPresetFileVersionV3
               && hdr.version != kDexedPresetFileVersionV2)))
    {
        ok = false;
        SetError("magic", FR_OK); // not a FatFS error -- file content itself is wrong
    }
    else if(!ok)
    {
        SetError("hdr", fr);
    }

    static DexedSynth::DexedPresetData data;
    // fold_amount01=0/fold_trim01=1 if a v2 file, gain01=0 if v2 or v3,
    // mod_wheel_target/midi_channel "not stored" if older than v5,
    // op_switch "not stored" (all operators on) if older than v6,
    // max_voices "not stored" (limit unchanged) if older than v7.
    data = DexedSynth::DexedPresetData{};
    if(ok)
    {
        // Common to every version -- read unconditionally.
        fr = f_read(&file, &data, kDexedPresetDataV2Size, &br);
        ok = fr == FR_OK && br == (UINT)kDexedPresetDataV2Size;
        if(!ok)
            SetError("data", fr);
    }
    if(ok && hdr.version != kDexedPresetFileVersionV2)
    {
        // v3 and newer -- the 2 trailing fold fields, plus gain01 for v4,
        // plus mod_wheel_target/midi_channel for v5, plus op_switch for
        // v6, plus max_voices for v7. Older files leave data's own default-member-initializer
        // values in place.
        size_t end = hdr.version == kDexedPresetFileVersionV3   ? kDexedPresetDataV3Size
                     : hdr.version == kDexedPresetFileVersionV4 ? kDexedPresetDataV4Size
                     : hdr.version == kDexedPresetFileVersionV5 ? kDexedPresetDataV5Size
                     : hdr.version == kDexedPresetFileVersionV6 ? kDexedPresetDataV6Size
                                                                : sizeof(data);
        UINT want = (UINT)(end - kDexedPresetDataV2Size);
        UINT fold_br;
        fr = f_read(&file, &data.fold_amount01, want, &fold_br);
        ok = fr == FR_OK && fold_br == want;
        if(!ok)
            SetError("fold", fr);
    }
    if(ok)
        *out_preset = data;

    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

int ListDexedPresets(int* out_numbers, int max_out)
{
    // One directory scan (see ScanSlotFolder()) instead of the ~370
    // f_stat() calls (one per possible user slot up to
    // kMaxDexedPresets=3500) this once did -- confirmed on hardware as
    // the cause of a slow, audible delay entering Dexed's Preset page.
    return ListSlotFolder("DEXED", "PRES", DexedSynth::GetNumFactoryPresets() + 1,
                          kMaxDexedPresets, out_numbers, max_out);
}

int NextFreeDexedPresetSlot(int search_from)
{
    int first = DexedSynth::GetNumFactoryPresets() + 1;
    if(search_from > first)
        first = search_from;
    return NextFreeSlotFolder("DEXED", "PRES", first, kMaxDexedPresets);
}

bool DeleteDexedPreset(int slot, int* loaded_slot_inout)
{
    if(!card_ready || slot <= DexedSynth::GetNumFactoryPresets() || slot > kMaxDexedPresets)
        return false;
    char fname[24];
    DexedPresetFilename(slot, fname, sizeof(fname));
    if(!DeleteFileGeneric(fname))
        return false;
    if(loaded_slot_inout && *loaded_slot_inout == slot)
        *loaded_slot_inout = 0;
    // No gap-closing renumber here, unlike the other categories: imported
    // banks occupy fixed slot ranges (DEXED/IMPORTS/IMPnnn.DAT), so shifting
    // every higher file down would push each import's voices across its
    // folder boundary. It was also slow -- an f_stat() per slot up to
    // kMaxDexedPresets. The gap simply stays, and NextFreeDexedPresetSlot()
    // hands it to the next Save New.
    return true;
}

bool DuplicateDexedPreset(int slot, int* out_new_slot, ProgressFn on_progress)
{
    if(!out_new_slot)
        return false;
    *out_new_slot = -1;
    if(!card_ready || slot <= DexedSynth::GetNumFactoryPresets() || slot > kMaxDexedPresets)
        return false;
    char    src[24];
    FILINFO fno;
    DexedPresetFilename(slot, src, sizeof(src));
    if(f_stat(src, &fno) != FR_OK)
    {
        SetError("dupsrc", FR_NO_FILE);
        return false;
    }
    int new_slot = NextFreeDexedPresetSlot();
    if(new_slot < 0)
    {
        SetError("dupslot", FR_OK);
        return false;
    }
    char dst[24];
    DexedPresetFilename(new_slot, dst, sizeof(dst));
    if(!CopyFileChunked(src, dst, on_progress))
        return false;
    *out_new_slot = new_slot;
    return true;
}

bool SaveEnsemblePreset(int slot, const EnsembleSynth::EnsemblePresetData& preset)
{
    if(!card_ready || slot < kEnsembleFirstUserSlot || slot > kMaxEnsemblePresets)
        return false;

    char fname[24];
    EnsemblePresetFilename(slot, fname, sizeof(fname));

    FRESULT mkdir_res = f_mkdir(g_ensemble_folder);
    if(mkdir_res != FR_OK && mkdir_res != FR_EXIST)
    {
        SetError("mkdir", mkdir_res);
        return false;
    }

    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, fname, FA_CREATE_ALWAYS | FA_WRITE);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }

    static EnsemblePresetFileHeader hdr;
    hdr = EnsemblePresetFileHeader{};
    memcpy(hdr.magic, "ENSP", 4);
    hdr.version = kEnsemblePresetFileVersion;

    static EnsembleSynth::EnsemblePresetData data;
    data = preset;

    UINT bw;
    fr      = f_write(&file, &hdr, sizeof(hdr), &bw);
    bool ok = fr == FR_OK && bw == sizeof(hdr);
    if(ok)
    {
        fr = f_write(&file, &data, sizeof(data), &bw);
        ok = fr == FR_OK && bw == sizeof(data);
    }
    if(!ok)
        SetError("data", fr);

    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

bool LoadEnsemblePreset(int slot, EnsembleSynth::EnsemblePresetData* out_preset)
{
    if(slot < kEnsembleFirstUserSlot || slot > kMaxEnsemblePresets || !out_preset
       || !card_ready)
        return false;

    char fname[24];
    EnsemblePresetFilename(slot, fname, sizeof(fname));

    ClearError();
    static FIL file;
    FRESULT    fr = f_open(&file, fname, FA_READ);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }

    static EnsemblePresetFileHeader hdr;
    hdr = EnsemblePresetFileHeader{};
    UINT br;
    fr      = f_read(&file, &hdr, sizeof(hdr), &br);
    bool ok = fr == FR_OK && br == sizeof(hdr);
    if(ok
       && (memcmp(hdr.magic, "ENSP", 4) != 0
           || (hdr.version != kEnsemblePresetFileVersion
               && hdr.version != kEnsemblePresetFileVersionV5
               && hdr.version != kEnsemblePresetFileVersionV4
               && hdr.version != kEnsemblePresetFileVersionV3
               && hdr.version != kEnsemblePresetFileVersionV2
               && hdr.version != kEnsemblePresetFileVersionV1)))
    {
        ok = false;
        SetError("magic", FR_OK); // not a FatFS error -- file content itself is wrong
    }
    else if(!ok)
    {
        SetError("hdr", fr);
    }

    static EnsembleSynth::EnsemblePresetData data;
    data = EnsembleSynth::EnsemblePresetData{};
    if(ok)
    {
        // A v1 file stops just before gain01, which then keeps its
        // default (0 = unity) -- exactly how it sounded before. A v2
        // file stops before mod_wheel_target ("not stored"), a v3 file
        // before wave (SawSquare, as it was made).
        UINT want = hdr.version == kEnsemblePresetFileVersionV1   ? (UINT)kEnsemblePresetDataV1Size
                    : hdr.version == kEnsemblePresetFileVersionV2 ? (UINT)kEnsemblePresetDataV2Size
                    : hdr.version == kEnsemblePresetFileVersionV3 ? (UINT)kEnsemblePresetDataV3Size
                    : hdr.version == kEnsemblePresetFileVersionV4 ? (UINT)kEnsemblePresetDataV4Size
                    : hdr.version == kEnsemblePresetFileVersionV5 ? (UINT)kEnsemblePresetDataV5Size
                                                                  : (UINT)sizeof(data);
        fr = f_read(&file, &data, want, &br);
        ok = fr == FR_OK && br == want;
        if(!ok)
            SetError("data", fr);
    }
    if(ok)
        *out_preset = data;

    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

int ListEnsemblePresets(int* out_numbers, int max_out)
{
    return ListSlotFolder(g_ensemble_folder, "PRES", kEnsembleFirstUserSlot, kMaxEnsemblePresets,
                          out_numbers, max_out);
}

int NextFreeEnsemblePresetSlot()
{
    return NextFreeSlotFolder(g_ensemble_folder, "PRES", kEnsembleFirstUserSlot, kMaxEnsemblePresets);
}

void SetEnsemblePresetFolder(bool organ)
{
    g_ensemble_folder = organ ? "ORGAN" : "ENSEMBLE";
}

bool DeleteEnsemblePreset(int slot, int* loaded_slot_inout)
{
    if(!card_ready || slot < kEnsembleFirstUserSlot || slot > kMaxEnsemblePresets)
        return false;
    char fname[24];
    EnsemblePresetFilename(slot, fname, sizeof(fname));
    if(!DeleteFileGeneric(fname))
        return false;
    if(loaded_slot_inout && *loaded_slot_inout == slot)
        *loaded_slot_inout = 0;
    CompactSlotsAfterDelete(slot, kMaxEnsemblePresets, EnsemblePresetFilename, loaded_slot_inout);
    return true;
}

bool DuplicateEnsemblePreset(int slot, int* out_new_slot, ProgressFn on_progress)
{
    if(!out_new_slot)
        return false;
    *out_new_slot = -1;
    if(!card_ready || slot < kEnsembleFirstUserSlot || slot > kMaxEnsemblePresets)
        return false;
    char    src[24];
    FILINFO fno;
    EnsemblePresetFilename(slot, src, sizeof(src));
    if(f_stat(src, &fno) != FR_OK)
    {
        SetError("dupsrc", FR_NO_FILE);
        return false;
    }
    int new_slot = NextFreeEnsemblePresetSlot();
    if(new_slot < 0)
    {
        SetError("dupslot", FR_OK);
        return false;
    }
    char dst[24];
    EnsemblePresetFilename(new_slot, dst, sizeof(dst));
    if(!CopyFileChunked(src, dst, on_progress))
        return false;
    *out_new_slot = new_slot;
    return true;
}

// --- Supersaw presets: SUPERSAW/PRESnnn.DAT, "SSWP" + version + the
// SupersawPresetData. The struct only grows by appending, so a shorter
// file from older firmware reads as a prefix (the rest keeps its
// defaults) and a longer one from newer firmware is cut to fit.
namespace
{
void SupersawPresetFilename(int slot, char* out, size_t out_size)
{
    snprintf(out, out_size, "SUPERSAW/PRES%03d.DAT", slot);
}
struct SupersawPresetFileHeader
{
    char     magic[4]; // "SSWP"
    uint32_t version;
    uint32_t size; // bytes of SupersawPresetData that follow
};
constexpr uint32_t kSupersawPresetFileVersion = 1;
} // namespace

bool SaveSupersawPreset(int slot, const SupersawSynth::SupersawPresetData& preset)
{
    if(!card_ready || slot < kSupersawFirstUserSlot || slot > kMaxSupersawPresets)
        return false;
    char fname[28];
    SupersawPresetFilename(slot, fname, sizeof(fname));
    FRESULT mkdir_res = f_mkdir("SUPERSAW");
    if(mkdir_res != FR_OK && mkdir_res != FR_EXIST)
    {
        SetError("mkdir", mkdir_res);
        return false;
    }
    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, fname, FA_CREATE_ALWAYS | FA_WRITE);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }
    static SupersawPresetFileHeader hdr;
    hdr = SupersawPresetFileHeader{};
    memcpy(hdr.magic, "SSWP", 4);
    hdr.version = kSupersawPresetFileVersion;
    hdr.size    = sizeof(SupersawSynth::SupersawPresetData);
    static SupersawSynth::SupersawPresetData data;
    data = preset;
    UINT bw;
    fr      = f_write(&file, &hdr, sizeof(hdr), &bw);
    bool ok = fr == FR_OK && bw == sizeof(hdr);
    if(ok)
    {
        fr = f_write(&file, &data, sizeof(data), &bw);
        ok = fr == FR_OK && bw == sizeof(data);
    }
    if(!ok)
        SetError("data", fr);
    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

bool LoadSupersawPreset(int slot, SupersawSynth::SupersawPresetData* out_preset)
{
    if(slot < kSupersawFirstUserSlot || slot > kMaxSupersawPresets || !out_preset || !card_ready)
        return false;
    char fname[28];
    SupersawPresetFilename(slot, fname, sizeof(fname));
    ClearError();
    static FIL file;
    FRESULT    fr = f_open(&file, fname, FA_READ);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }
    static SupersawPresetFileHeader hdr;
    hdr = SupersawPresetFileHeader{};
    UINT br;
    fr      = f_read(&file, &hdr, sizeof(hdr), &br);
    bool ok = fr == FR_OK && br == sizeof(hdr);
    if(ok && (memcmp(hdr.magic, "SSWP", 4) != 0 || hdr.version != kSupersawPresetFileVersion))
    {
        ok = false;
        SetError("magic", FR_OK); // not a FatFS error -- file content itself is wrong
    }
    else if(!ok)
        SetError("hdr", fr);
    static SupersawSynth::SupersawPresetData data;
    data = SupersawSynth::SupersawPresetData{};
    if(ok)
    {
        UINT want = hdr.size < sizeof(data) ? (UINT)hdr.size : (UINT)sizeof(data);
        fr        = f_read(&file, &data, want, &br);
        ok        = fr == FR_OK && br == want;
        if(!ok)
            SetError("data", fr);
    }
    if(ok)
        *out_preset = data;
    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

int ListSupersawPresets(int* out_numbers, int max_out)
{
    return ListSlotFolder("SUPERSAW", "PRES", kSupersawFirstUserSlot, kMaxSupersawPresets,
                          out_numbers, max_out);
}

int NextFreeSupersawPresetSlot()
{
    return NextFreeSlotFolder("SUPERSAW", "PRES", kSupersawFirstUserSlot, kMaxSupersawPresets);
}

bool DeleteSupersawPreset(int slot, int* loaded_slot_inout)
{
    if(!card_ready || slot < kSupersawFirstUserSlot || slot > kMaxSupersawPresets)
        return false;
    char fname[28];
    SupersawPresetFilename(slot, fname, sizeof(fname));
    if(!DeleteFileGeneric(fname))
        return false;
    if(loaded_slot_inout && *loaded_slot_inout == slot)
        *loaded_slot_inout = 0;
    CompactSlotsAfterDelete(slot, kMaxSupersawPresets, SupersawPresetFilename, loaded_slot_inout);
    return true;
}

bool DuplicateSupersawPreset(int slot, int* out_new_slot, ProgressFn on_progress)
{
    if(!out_new_slot)
        return false;
    *out_new_slot = -1;
    if(!card_ready || slot < kSupersawFirstUserSlot || slot > kMaxSupersawPresets)
        return false;
    char    src[28];
    FILINFO fno;
    SupersawPresetFilename(slot, src, sizeof(src));
    if(f_stat(src, &fno) != FR_OK)
    {
        SetError("dupsrc", FR_NO_FILE);
        return false;
    }
    int new_slot = NextFreeSupersawPresetSlot();
    if(new_slot < 0)
    {
        SetError("dupslot", FR_OK);
        return false;
    }
    char dst[28];
    SupersawPresetFilename(new_slot, dst, sizeof(dst));
    if(!CopyFileChunked(src, dst, on_progress))
        return false;
    *out_new_slot = new_slot;
    return true;
}

int ListImportWavFiles(char out_names[][kMaxImportWavNameLen + 1], int max_out)
{
    if(!card_ready)
        return 0;
    static DIR dir; // see the DTCMRAM/DMA comment on Save() above
    if(f_opendir(&dir, "GRAINS IMPORT") != FR_OK)
        return 0; // no GRAINS IMPORT/ folder yet -- not an error, just nothing to list

    int            count = 0;
    static FILINFO fno; // see the DTCMRAM/DMA comment on Save() above
    while(count < max_out)
    {
        if(f_readdir(&dir, &fno) != FR_OK || fno.fname[0] == 0)
            break; // error or end of directory
        if(fno.fattrib & AM_DIR)
            continue;
        if(fno.fname[0] == '.' && fno.fname[1] == '_')
            continue; // macOS AppleDouble sidecar file, not a real WAV -- see this function's doc comment
        size_t len = strlen(fno.fname);
        if(len < 4)
            continue; // too short for a ".wav" extension
        char ext[5];
        for(int i = 0; i < 4; i++)
            ext[i] = (char)tolower((unsigned char)fno.fname[len - 4 + i]);
        ext[4] = '\0';
        if(strcmp(ext, ".wav") != 0)
            continue;
        if(len > kMaxImportWavNameLen)
            continue; // skip, don't truncate -- see this function's doc comment
        snprintf(out_names[count], kMaxImportWavNameLen + 1, "%s", fno.fname);
        count++;
    }
    f_closedir(&dir);
    return count;
}

const char* SampleBankPrefix(SampleBank b)
{
    switch(b)
    {
        case SampleBank::Sounds: return "SOUNDS";
        case SampleBank::Captured: return "CAPTURED";
        case SampleBank::Kits: return "KITS";
        case SampleBank::Breaks: return "BREAKS";
        case SampleBank::Multi: return "MULTISMP";
    }
    return "SOUNDS";
}

void SampleBankFolder(SampleBank b, int n, char* out, size_t out_size)
{
    snprintf(out, out_size, "%s%d", SampleBankPrefix(b), n);
}

namespace
{
// "KITS12" -> 12 for prefix "KITS"; 0 if name isn't prefix + 1..99.
// Exact prefix match only, so "SOUNDS" never claims a "SOUNDSX" folder.
int ParseSampleBankNumber(const char* name, const char* prefix)
{
    size_t plen = strlen(prefix);
    if(strncmp(name, prefix, plen) != 0)
        return 0;
    const char* d = name + plen;
    if(d[0] < '1' || d[0] > '9')
        return 0; // also rejects leading zeros ("KITS01")
    int n = 0;
    for(; *d; d++)
    {
        if(*d < '0' || *d > '9')
            return 0;
        n = n * 10 + (*d - '0');
        if(n > kMaxSampleBanks)
            return 0;
    }
    return n;
}

bool IsSampleBankFileItem(SampleBank b, const char* fname)
{
    size_t len = strlen(fname);
    if(len < 4)
        return false; // too short for a ".wav" extension
    char ext[5];
    for(int i = 0; i < 4; i++)
        ext[i] = (char)tolower((unsigned char)fname[len - 4 + i]);
    ext[4] = '\0';
    // Multi-samples are MULTISMPn folders now; an old ".snd" manifest is
    // converted into one (MigrateSndSoundsToMulti()), never listed.
    (void)b;
    return strcmp(ext, ".wav") == 0;
}

// Insertion sort -- lists here are at most a few dozen names, sorted
// once per (re)scan, so nothing fancier is worth it.
void SortNames(char names[][kMaxSampleSynthWavNameLen + 1], int count)
{
    static char tmp[kMaxSampleSynthWavNameLen + 1];
    for(int i = 1; i < count; i++)
    {
        memcpy(tmp, names[i], sizeof(tmp));
        int j = i - 1;
        while(j >= 0 && strcasecmp(names[j], tmp) > 0)
        {
            memcpy(names[j + 1], names[j], sizeof(tmp));
            j--;
        }
        memcpy(names[j + 1], tmp, sizeof(tmp));
    }
}

// Items in a bank folder without collecting names -- what
// FindSampleBankWithSpace() needs, cheaper than a full listing.
int CountSampleBankItems(SampleBank b, int n)
{
    char path[24];
    char folder[16];
    SampleBankFolder(b, n, folder, sizeof(folder));
    snprintf(path, sizeof(path), "%s/%s", kSampleSynthFolder, folder);
    static DIR dir; // see the DTCMRAM/DMA comment on Save() above
    if(f_opendir(&dir, path) != FR_OK)
        return 0;
    bool           kit_type = IsFolderSampleBank(b);
    int            count    = 0;
    static FILINFO fno; // see the DTCMRAM/DMA comment on Save() above
    while(f_readdir(&dir, &fno) == FR_OK && fno.fname[0] != 0)
    {
        if(fno.fname[0] == '.')
            continue; // AppleDouble sidecars, hidden folders
        bool is_dir = (fno.fattrib & AM_DIR) != 0;
        if(kit_type ? is_dir : (!is_dir && IsSampleBankFileItem(b, fno.fname)))
            count++;
    }
    f_closedir(&dir);
    return count;
}
} // namespace

void MigrateSndSoundsToMulti(); // below

int ListSampleBanks(SampleBank b, uint8_t* out_numbers, int max_out)
{
    if((b == SampleBank::Sounds || b == SampleBank::Multi) && card_ready && !snd_migration_checked)
    {
        snd_migration_checked = true; // first, so its own listing doesn't recurse
        MigrateSndSoundsToMulti();
    }
    if(!card_ready || !out_numbers)
        return 0;
    static DIR dir; // see the DTCMRAM/DMA comment on Save() above
    if(f_opendir(&dir, kSampleSynthFolder) != FR_OK)
        return 0;
    const char*    prefix = SampleBankPrefix(b);
    int            count  = 0;
    static FILINFO fno; // see the DTCMRAM/DMA comment on Save() above
    while(count < max_out && f_readdir(&dir, &fno) == FR_OK && fno.fname[0] != 0)
    {
        if(!(fno.fattrib & AM_DIR))
            continue;
        int n = ParseSampleBankNumber(fno.fname, prefix);
        if(n == 0)
            continue;
        // Insert in ascending order (directory order is creation order).
        int j = count - 1;
        while(j >= 0 && out_numbers[j] > n)
        {
            out_numbers[j + 1] = out_numbers[j];
            j--;
        }
        out_numbers[j + 1] = (uint8_t)n;
        count++;
    }
    f_closedir(&dir);
    return count;
}

int ListSampleBankItems(SampleBank b, int n, char out_names[][kMaxSampleSynthWavNameLen + 1],
                        int max_out)
{
    if(!card_ready || !out_names)
        return 0;
    char folder[16];
    SampleBankFolder(b, n, folder, sizeof(folder));
    char path[24];
    snprintf(path, sizeof(path), "%s/%s", kSampleSynthFolder, folder);
    static DIR dir; // see the DTCMRAM/DMA comment on Save() above
    if(f_opendir(&dir, path) != FR_OK)
        return 0; // no such folder yet -- not an error, just nothing to list

    bool           kit_type = IsFolderSampleBank(b);
    int            count    = 0;
    static FILINFO fno; // see the DTCMRAM/DMA comment on Save() above
    while(count < max_out)
    {
        if(f_readdir(&dir, &fno) != FR_OK || fno.fname[0] == 0)
            break; // error or end of directory
        if(fno.fname[0] == '.')
            continue; // macOS AppleDouble sidecar file, see ListImportWavFiles()'s own comment
        bool is_dir = (fno.fattrib & AM_DIR) != 0;
        if(kit_type ? !is_dir : (is_dir || !IsSampleBankFileItem(b, fno.fname)))
            continue;
        if(strlen(fno.fname) > kMaxSampleSynthWavNameLen)
            continue; // skip, don't truncate -- see ListImportWavFiles()'s own comment
        snprintf(out_names[count], kMaxSampleSynthWavNameLen + 1, "%s", fno.fname);
        count++;
    }
    f_closedir(&dir);
    SortNames(out_names, count);
    return count;
}

namespace
{
int import_dest[4] = {}; // per SampleBank, see SetImportDestination()

// Make sure bank n's folder exists; n, or -1 (error set).
int EnsureSampleBank(SampleBank b, int n)
{
    char folder[16], path[24];
    SampleBankFolder(b, n, folder, sizeof(folder));
    snprintf(path, sizeof(path), "%s/%s", kSampleSynthFolder, folder);
    FRESULT fr = f_mkdir(path);
    if(fr != FR_OK && fr != FR_EXIST)
    {
        SetError("mkdir", fr);
        return -1;
    }
    return n;
}
} // namespace

void SetImportDestination(SampleBank b, int bank_number)
{
    import_dest[(int)b] = bank_number;
}

void ClearImportDestinations()
{
    for(int& d : import_dest)
        d = 0;
}

int NextNewSampleBank(SampleBank b)
{
    if(!card_ready)
        return -1;
    static uint8_t numbers[kMaxSampleBanks];
    int            count = ListSampleBanks(b, numbers, kMaxSampleBanks);
    int            next  = count > 0 ? numbers[count - 1] + 1 : 1; // ascending
    return next <= kMaxSampleBanks ? next : -1;
}

int SampleBankItemCount(SampleBank b, int n)
{
    return card_ready ? CountSampleBankItems(b, n) : 0;
}

int FindSampleBankWithSpace(SampleBank b, int prefer)
{
    if(!card_ready)
        return -1;
    f_mkdir(kSampleSynthFolder); // harmless if it already exists
    if(prefer > 0 && CountSampleBankItems(b, prefer) < kSampleBankCapacity)
        return EnsureSampleBank(b, prefer);
    int dest = import_dest[(int)b];
    if(dest > 0 && CountSampleBankItems(b, dest) < kSampleBankCapacity)
        return EnsureSampleBank(b, dest);
    static uint8_t numbers[kMaxSampleBanks];
    int            count = ListSampleBanks(b, numbers, kMaxSampleBanks);
    if(count > 0 && CountSampleBankItems(b, numbers[count - 1]) < kSampleBankCapacity)
        return numbers[count - 1];
    int next = count > 0 ? numbers[count - 1] + 1 : 1;
    if(next > kMaxSampleBanks)
    {
        SetError("banksfull", FR_OK);
        return -1;
    }
    return EnsureSampleBank(b, next);
}

namespace
{
// One note token, exactly s[0..len): letter A-G, optional '#' or 'b',
// octave (optionally negative), then optionally a velocity-layer suffix
// 'v' + letters/digits (Salamander-style "A0v10", FreePats "C4vH").
bool ParseNoteToken(const char* s, size_t len, uint8_t* out_note)
{
    if(len < 2)
        return false;
    char c = (char)toupper((unsigned char)s[0]);
    if(c < 'A' || c > 'G')
        return false;
    static const int kNoteIndex[7] = {9, 11, 0, 2, 4, 5, 7}; // A,B,C,D,E,F,G
    int    note_index = kNoteIndex[c - 'A'];
    size_t p          = 1;
    if(p < len && (s[p] == '#' || s[p] == 'b' || s[p] == 'B'))
    {
        note_index += (s[p] == '#') ? 1 : -1;
        p++;
    }
    bool neg = false;
    if(p < len && s[p] == '-')
    {
        neg = true;
        p++;
    }
    size_t digits_start = p;
    int    octave       = 0;
    while(p < len && isdigit((unsigned char)s[p]) && p - digits_start < 2)
        octave = octave * 10 + (s[p++] - '0');
    if(p == digits_start)
        return false;
    if(p < len)
    {
        // Only a velocity-layer suffix may follow the octave.
        if(s[p] != 'v' && s[p] != 'V')
            return false;
        if(++p >= len)
            return false;
        for(; p < len; p++)
            if(!isalnum((unsigned char)s[p]))
                return false;
    }
    if(neg)
        octave = -octave;
    int midi = (octave + 1) * 12 + note_index;
    if(midi < 0 || midi > 127)
        return false;
    *out_note = (uint8_t)midi;
    return true;
}
} // namespace

bool ParseNoteNameFromFilename(const char* filename, uint8_t* out_note)
{
    if(!filename || !out_note)
        return false;
    const char* dot = strrchr(filename, '.');
    size_t      end = dot ? (size_t)(dot - filename) : strlen(filename);
    if(end == 0)
        return false;
    // The last word: after the last space or '_' ("Cello C3", "Cello_C3",
    // or the whole name, "A0v10"); failing that, after the last '-'
    // ("Pad-F#2") -- tried second so "C-1" still reads as octave -1.
    size_t start = end;
    while(start > 0 && filename[start - 1] != ' ' && filename[start - 1] != '_')
        start--;
    uint8_t note = 0;
    if(!ParseNoteToken(filename + start, end - start, &note))
    {
        size_t dash = end;
        while(dash > start && filename[dash - 1] != '-')
            dash--;
        if(dash == start || !ParseNoteToken(filename + dash, end - dash, &note))
            return false;
    }
    *out_note = note;
    return true;
}

void SampleSynthKitDir(const char* kit_ref, char* out, size_t out_size)
{
    snprintf(out, out_size, "%s/%s", kSampleSynthFolder, kit_ref);
}

SampleBank SampleSynthKitBank(const char* kit_ref)
{
    static const SampleBank kFolderTypes[2] = {SampleBank::Breaks, SampleBank::Multi};
    for(SampleBank b : kFolderTypes)
    {
        const char* prefix = SampleBankPrefix(b);
        if(strncmp(kit_ref, prefix, strlen(prefix)) == 0)
            return b;
    }
    return SampleBank::Kits;
}

namespace
{
// Each kit's own folder holds exactly one of these, next to its pad WAVs.
void SampleSynthKitFilename(const char* kit_ref, char* out, size_t out_size)
{
    snprintf(out, out_size, "%s/%s/KIT.DAT", kSampleSynthFolder, kit_ref);
}
} // namespace

namespace
{
struct SampleSynthKitFileHeader
{
    char     magic[4]; // "SMPK"
    uint32_t version;
};
// 2: added the name field (right after the header, before params) --
// a clean reject of version 1 files, same "first-ever format change,
// no real content exists yet to preserve" reasoning GranularPresetData's
// own original kGranularPresetFileVersion comment documents.
// 3: added SampleSynthPresetData::mono_choke, appended at the struct's
// own end -- real kits already exist by this point (KIT001-011), so
// this one DOES need the version-tolerant read, same shape as
// kDexedPresetFileVersion's own v2->v3 bump (see kSampleSynthKitDataV2Size).
// Setup page's own Break Divide/Tune deliberately did NOT become a v4
// here -- there's no user-facing "Save Kit" action at all (this page
// is LOAD-ONLY, see SampleSynthParamPage::Preset's own doc comment),
// so nothing could ever actually write a non-default value to a kit
// file for a bump to protect; it's pure live/session state instead
// (Ui::sample_synth_setup_tune_semis_/_applied_slices_), same
// "resets to a sensible default on every reload" convention
// mono_choke/Pan/Level/etc. already follow for this exact reason.
constexpr uint32_t kSampleSynthKitFileVersion   = 3;
constexpr uint32_t kSampleSynthKitFileVersionV2 = 2; // previous version, still loadable
constexpr size_t   kSampleSynthKitDataV2Size
    = offsetof(SampleSynth::SampleSynthPresetData, mono_choke);
} // namespace

bool SaveSampleSynthKit(const char* kit_ref, const char* name,
                         const SampleSynth::SampleSynthPresetData& params,
                         const SampleSynthKitSlot slots[kMaxSampleSynthSlots])
{
    if(!card_ready || !kit_ref || kit_ref[0] == '\0')
        return false;

    char fname[64];
    SampleSynthKitFilename(kit_ref, fname, sizeof(fname));

    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, fname, FA_CREATE_ALWAYS | FA_WRITE);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }

    static SampleSynthKitFileHeader hdr;
    hdr = SampleSynthKitFileHeader{};
    memcpy(hdr.magic, "SMPK", 4);
    hdr.version = kSampleSynthKitFileVersion;

    static char name_buf[kMaxSampleSynthKitNameLen + 1];
    memset(name_buf, 0, sizeof(name_buf));
    if(name)
        snprintf(name_buf, sizeof(name_buf), "%s", name);

    static SampleSynth::SampleSynthPresetData data;
    data = params;
    static SampleSynthKitSlot slot_data[kMaxSampleSynthSlots];
    for(int i = 0; i < kMaxSampleSynthSlots; i++)
        slot_data[i] = slots[i];

    UINT bw;
    fr      = f_write(&file, &hdr, sizeof(hdr), &bw);
    bool ok = fr == FR_OK && bw == sizeof(hdr);
    if(ok)
    {
        fr = f_write(&file, name_buf, sizeof(name_buf), &bw);
        ok = fr == FR_OK && bw == sizeof(name_buf);
    }
    if(ok)
    {
        fr = f_write(&file, &data, sizeof(data), &bw);
        ok = fr == FR_OK && bw == sizeof(data);
    }
    if(ok)
    {
        fr = f_write(&file, slot_data, sizeof(slot_data), &bw);
        ok = fr == FR_OK && bw == sizeof(slot_data);
    }
    if(!ok)
        SetError("data", fr);

    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

// Used by LoadSampleSynthKit() -- opens the file, validates
// magic/version, reads just the name field, and leaves the file open
// positioned right after the name for the caller to keep reading
// params/slots. Returns the open
// FIL* on success (caller must f_close() it), nullptr on failure
// (error already set). out_version is optional -- LoadSampleSynthKit()
// needs it to know how much of SampleSynthPresetData a v2 file
// actually has on disk.
FIL* OpenSampleSynthKitAndReadName(const char* kit_ref, char* out_name, size_t out_name_size,
                                     uint32_t* out_version = nullptr)
{
    char fname[64];
    SampleSynthKitFilename(kit_ref, fname, sizeof(fname));

    ClearError();
    static FIL file;
    FRESULT    fr = f_open(&file, fname, FA_READ);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return nullptr;
    }

    static SampleSynthKitFileHeader hdr;
    hdr = SampleSynthKitFileHeader{};
    UINT br;
    fr      = f_read(&file, &hdr, sizeof(hdr), &br);
    bool ok = fr == FR_OK && br == sizeof(hdr);
    if(ok
       && (memcmp(hdr.magic, "SMPK", 4) != 0
           || (hdr.version != kSampleSynthKitFileVersion
               && hdr.version != kSampleSynthKitFileVersionV2)))
    {
        ok = false;
        SetError("magic", FR_OK); // not a FatFS error -- file content itself is wrong
    }
    else if(!ok)
    {
        SetError("hdr", fr);
    }
    if(ok && out_version)
        *out_version = hdr.version;

    static char name_buf[kMaxSampleSynthKitNameLen + 1];
    memset(name_buf, 0, sizeof(name_buf));
    if(ok)
    {
        fr = f_read(&file, name_buf, sizeof(name_buf), &br);
        ok = fr == FR_OK && br == sizeof(name_buf);
        if(!ok)
            SetError("name", fr);
    }
    if(ok && out_name)
        snprintf(out_name, out_name_size, "%s", name_buf);

    if(!ok)
    {
        f_close(&file);
        return nullptr;
    }
    return &file;
}

namespace
{
// A kit folder with no KIT.DAT -- WAVs the user copied in by hand. Pads
// are its WAVs in name order (so "01 kick.wav", "02 snare.wav" sets the
// order), one fixed-pitch pad per key from C2 up, the same layout as an
// imported drum pack; up to kMaxSampleSynthSlots, the rest ignored.
// Engine defaults otherwise, with Choke on in a Breaks bank (see
// ImportAifDrumPack()). The name is the folder's. Nothing is written --
// saving the kit (SMPDR's User page) is what gives it a KIT.DAT.
bool BuildSampleSynthKitFromFolder(const char* kit_ref, char* out_name, size_t out_name_size,
                                   SampleSynth::SampleSynthPresetData* out_params,
                                   SampleSynthKitSlot out_slots[kMaxSampleSynthSlots])
{
    constexpr uint8_t kBaseKey = 36; // C2, same as ImportAifDrumPack()
    char              dir_path[64];
    SampleSynthKitDir(kit_ref, dir_path, sizeof(dir_path));
    static DIR dir; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_opendir(&dir, dir_path);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }
    static char    names[kMaxSampleSynthSlots][kMaxSampleSynthWavNameLen + 1];
    int            count = 0;
    static FILINFO fno; // see the DTCMRAM/DMA comment on Save() above
    while(count < kMaxSampleSynthSlots)
    {
        if(f_readdir(&dir, &fno) != FR_OK || fno.fname[0] == 0)
            break;
        if(fno.fname[0] == '.' || (fno.fattrib & AM_DIR))
            continue; // AppleDouble sidecars, subfolders
        size_t len = strlen(fno.fname);
        if(len < 4 || len > kMaxSampleSynthWavNameLen
           || strcasecmp(fno.fname + len - 4, ".wav") != 0)
            continue;
        snprintf(names[count], sizeof(names[count]), "%s", fno.fname);
        count++;
    }
    f_closedir(&dir);
    if(count == 0)
    {
        SetError("no wavs", FR_OK);
        return false;
    }
    SortNames(names, count);

    *out_params            = SampleSynth::SampleSynthPresetData{};
    out_params->mono_choke = SampleSynthKitBank(kit_ref) == SampleBank::Breaks;
    for(int i = 0; i < kMaxSampleSynthSlots; i++)
    {
        out_slots[i] = SampleSynthKitSlot{};
        if(i >= count)
            continue;
        snprintf(out_slots[i].filename, sizeof(out_slots[i].filename), "%s", names[i]);
        out_slots[i].chromatic = false;
        out_slots[i].root_note = out_slots[i].low_note = out_slots[i].high_note
            = (uint8_t)(kBaseKey + i);
        out_slots[i].volume01 = 0.8f;
    }
    if(out_name && out_name_size > 0)
    {
        const char* slash = strrchr(kit_ref, '/');
        snprintf(out_name, out_name_size, "%.*s", kMaxSampleSynthKitNameLen,
                 slash ? slash + 1 : kit_ref);
    }
    return true;
}
} // namespace

bool BuildMultiSampleZones(const char* ref, SampleSynthKitSlot out_slots[kMaxSampleSynthSlots],
                           int* out_skipped)
{
    if(out_skipped)
        *out_skipped = 0;
    if(!card_ready || !ref || !out_slots)
        return false;
    char dir_path[64];
    SampleSynthKitDir(ref, dir_path, sizeof(dir_path));
    static DIR dir; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_opendir(&dir, dir_path);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }
    // Every WAV whose name states a note, kept sorted by that note (one
    // WAV per note -- a second one at the same note is skipped).
    static char    names[kMaxSampleSynthSlots][kMaxSampleSynthWavNameLen + 1];
    static uint8_t roots[kMaxSampleSynthSlots];
    int            count   = 0;
    int            skipped = 0;
    static FILINFO fno; // see the DTCMRAM/DMA comment on Save() above
    for(;;)
    {
        if(f_readdir(&dir, &fno) != FR_OK || fno.fname[0] == 0)
            break;
        if(fno.fname[0] == '.' || (fno.fattrib & AM_DIR))
            continue; // AppleDouble sidecars, subfolders
        size_t len = strlen(fno.fname);
        if(len < 4 || strcasecmp(fno.fname + len - 4, ".wav") != 0)
            continue;
        uint8_t root = 0;
        if(len > kMaxSampleSynthWavNameLen || !ParseNoteNameFromFilename(fno.fname, &root))
        {
            skipped++; // no note in the name -- nowhere to put it
            continue;
        }
        int pos = count;
        while(pos > 0 && roots[pos - 1] > root)
            pos--;
        if((pos > 0 && roots[pos - 1] == root) || count == kMaxSampleSynthSlots)
        {
            skipped++;
            continue;
        }
        for(int j = count; j > pos; j--)
        {
            roots[j] = roots[j - 1];
            memcpy(names[j], names[j - 1], sizeof(names[0]));
        }
        roots[pos] = root;
        snprintf(names[pos], sizeof(names[pos]), "%s", fno.fname);
        count++;
    }
    f_closedir(&dir);
    if(out_skipped)
        *out_skipped = skipped;
    if(count == 0)
    {
        SetError("no notes", FR_OK);
        return false;
    }
    // Each zone reaches halfway to its neighbours; the lowest and highest
    // stretch to the ends of the keyboard.
    for(int i = 0; i < kMaxSampleSynthSlots; i++)
    {
        out_slots[i] = SampleSynthKitSlot{};
        if(i >= count)
            continue;
        snprintf(out_slots[i].filename, sizeof(out_slots[i].filename), "%s", names[i]);
        out_slots[i].chromatic = true;
        out_slots[i].root_note = roots[i];
        out_slots[i].low_note  = i == 0 ? 0 : (uint8_t)((roots[i - 1] + roots[i]) / 2 + 1);
        out_slots[i].high_note = i == count - 1 ? 127 : (uint8_t)((roots[i] + roots[i + 1]) / 2);
        out_slots[i].volume01  = 0.8f;
    }
    return true;
}

bool LoadSampleSynthKit(const char* kit_ref, char* out_name, size_t out_name_size,
                         SampleSynth::SampleSynthPresetData* out_params,
                         SampleSynthKitSlot out_slots[kMaxSampleSynthSlots])
{
    if(!kit_ref || kit_ref[0] == '\0' || !out_params || !out_slots)
        return false;
    if(!card_ready)
        return false;

    static SampleSynth::SampleSynthPresetData data;
    data = SampleSynth::SampleSynthPresetData{};
    static SampleSynthKitSlot slot_data[kMaxSampleSynthSlots];
    for(int i = 0; i < kMaxSampleSynthSlots; i++)
        slot_data[i] = SampleSynthKitSlot{};

    // No KIT.DAT: a plain folder of WAVs the user copied in -- see
    // BuildSampleSynthKitFromFolder().
    char    dat[64];
    FILINFO dat_info;
    SampleSynthKitFilename(kit_ref, dat, sizeof(dat));
    if(f_stat(dat, &dat_info) == FR_NO_FILE)
        return BuildSampleSynthKitFromFolder(kit_ref, out_name, out_name_size, out_params,
                                             out_slots);

    uint32_t version = kSampleSynthKitFileVersion;
    FIL*     file    = OpenSampleSynthKitAndReadName(kit_ref, out_name, out_name_size, &version);
    if(!file)
        return false;

    UINT br;
    // Common to v2 and v3 -- read unconditionally. data was just
    // default-constructed above, so a v2 file leaves mono_choke at its
    // own default (false), same shape as kDexedPresetFileVersion's own
    // v2/v3 split.
    FRESULT fr = f_read(file, &data, kSampleSynthKitDataV2Size, &br);
    bool    ok = fr == FR_OK && br == (UINT)kSampleSynthKitDataV2Size;
    if(ok && version == kSampleSynthKitFileVersion)
    {
        // v3 only -- the trailing mono_choke field.
        UINT tail_br;
        fr = f_read(file, &data.mono_choke, sizeof(data) - kSampleSynthKitDataV2Size, &tail_br);
        ok = fr == FR_OK && tail_br == (UINT)(sizeof(data) - kSampleSynthKitDataV2Size);
    }
    if(ok)
    {
        fr = f_read(file, slot_data, sizeof(slot_data), &br);
        ok = fr == FR_OK && br == sizeof(slot_data);
    }
    if(!ok)
        SetError("data", fr);
    if(ok)
    {
        *out_params = data;
        for(int i = 0; i < kMaxSampleSynthSlots; i++)
            out_slots[i] = slot_data[i];
    }

    FRESULT close_res = f_close(file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

namespace
{
struct SampleSynthSoundFileHeader
{
    char     magic[4]; // "SNDM"
    uint32_t version;
};
constexpr uint32_t kSampleSynthSoundFileVersion = 1;
} // namespace

bool LoadSampleSynthSound(const char* filename, SampleSynthKitSlot out_slots[kMaxSampleSynthSlots],
                          const char* subfolder)
{
    if(!card_ready || !filename || !out_slots)
        return false;

    char fname[64];
    if(subfolder && subfolder[0] != '\0')
        snprintf(fname, sizeof(fname), "%s/%s/%s", kSampleSynthFolder, subfolder, filename);
    else
        snprintf(fname, sizeof(fname), "%s/%s", kSampleSynthFolder, filename);

    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, fname, FA_READ);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }

    static SampleSynthSoundFileHeader hdr;
    hdr = SampleSynthSoundFileHeader{};
    UINT br;
    fr      = f_read(&file, &hdr, sizeof(hdr), &br);
    bool ok = fr == FR_OK && br == sizeof(hdr);
    if(ok
       && (memcmp(hdr.magic, "SNDM", 4) != 0 || hdr.version != kSampleSynthSoundFileVersion))
    {
        ok = false;
        SetError("magic", FR_OK); // not a FatFS error -- file content itself is wrong
    }
    else if(!ok)
    {
        SetError("hdr", fr);
    }

    static SampleSynthKitSlot slot_data[kMaxSampleSynthSlots];
    for(int i = 0; i < kMaxSampleSynthSlots; i++)
        slot_data[i] = SampleSynthKitSlot{};
    if(ok)
    {
        fr = f_read(&file, slot_data, sizeof(slot_data), &br);
        ok = fr == FR_OK && br == sizeof(slot_data);
        if(!ok)
            SetError("data", fr);
    }
    if(ok)
    {
        for(int i = 0; i < kMaxSampleSynthSlots; i++)
            out_slots[i] = slot_data[i];
    }

    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

namespace
{
// Nested under kSampleSynthFolder ("SAMPLES/VOICE PRESETS/"), same
// "fold into SAMPLES/ instead of a cryptic sibling" reasoning as
// SampleSynthKitFilename()'s own comment above.
void SampleSynthVoiceUserPresetFilename(int slot, char* out, size_t out_size)
{
    snprintf(out, out_size, "%s/VOICE PRESETS/PRES%03d.DAT", kSampleSynthFolder, slot);
}
struct SampleSynthVoiceUserPresetFileHeader
{
    char     magic[4]; // "SVUP"
    uint32_t version;
};
// 2: + gain01, appended -- a v1 file is everything before it (the
// struct's own tail padding lands exactly where gain01 now starts).
// 3: + midi_channel, appended the same way.
// 4: + vel_sens01, appended (older files load the default, 50%).
// 5: + max_voices, appended (older files load 10).
constexpr uint32_t kSampleSynthVoiceUserPresetFileVersion   = 5;
constexpr uint32_t kSampleSynthVoiceUserPresetFileVersionV4 = 4;
constexpr uint32_t kSampleSynthVoiceUserPresetFileVersionV3 = 3;
constexpr uint32_t kSampleSynthVoiceUserPresetFileVersionV2 = 2;
constexpr uint32_t kSampleSynthVoiceUserPresetFileVersionV1 = 1;
constexpr size_t   kSampleSynthVoiceUserPresetV1Size
    = offsetof(SampleSynthVoiceUserPreset, gain01);
constexpr size_t   kSampleSynthVoiceUserPresetV2Size
    = offsetof(SampleSynthVoiceUserPreset, midi_channel);
constexpr size_t   kSampleSynthVoiceUserPresetV3Size
    = offsetof(SampleSynthVoiceUserPreset, vel_sens01);
constexpr size_t   kSampleSynthVoiceUserPresetV4Size
    = offsetof(SampleSynthVoiceUserPreset, max_voices);

// Nested under kSampleSynthFolder ("SAMPLES/DRUM PRESETS/"), same
// reasoning as SampleSynthVoiceUserPresetFilename() above.
void SampleSynthDrumUserPresetFilename(int slot, char* out, size_t out_size)
{
    snprintf(out, out_size, "%s/DRUM PRESETS/PRES%03d.DAT", kSampleSynthFolder, slot);
}
struct SampleSynthDrumUserPresetFileHeader
{
    char     magic[4]; // "SDUP"
    uint32_t version;
};
// 2: kit_slot (a number) replaced by kit_ref (the kit's folder) -- v1
// presets pointed at numbered kits that no longer exist, so they're a
// clean reject rather than a migration.
// 3: + gain01, appended, same as the voice presets' v2 above.
// 4: + midi_channel, appended, same as the voice presets' v3.
// 5: + vel_sens01, appended, as the voice presets' v4 (older files load 0%).
// 6: + max_voices, appended, as the voice presets' v5.
constexpr uint32_t kSampleSynthDrumUserPresetFileVersion   = 6;
constexpr uint32_t kSampleSynthDrumUserPresetFileVersionV5 = 5;
constexpr uint32_t kSampleSynthDrumUserPresetFileVersionV4 = 4;
constexpr uint32_t kSampleSynthDrumUserPresetFileVersionV3 = 3;
constexpr uint32_t kSampleSynthDrumUserPresetFileVersionV2 = 2;
constexpr size_t   kSampleSynthDrumUserPresetV2Size
    = offsetof(SampleSynthDrumUserPreset, gain01);
constexpr size_t   kSampleSynthDrumUserPresetV3Size
    = offsetof(SampleSynthDrumUserPreset, midi_channel);
constexpr size_t   kSampleSynthDrumUserPresetV4Size
    = offsetof(SampleSynthDrumUserPreset, vel_sens01);
constexpr size_t   kSampleSynthDrumUserPresetV5Size
    = offsetof(SampleSynthDrumUserPreset, max_voices);
} // namespace

bool SaveSampleSynthVoiceUserPreset(int slot, const SampleSynthVoiceUserPreset& preset)
{
    if(!card_ready || slot < 1 || slot > kMaxSampleSynthVoiceUserPresets)
        return false;

    char fname[40];
    SampleSynthVoiceUserPresetFilename(slot, fname, sizeof(fname));

    f_mkdir(kSampleSynthFolder); // harmless if it already exists, same as every other f_mkdir() call here
    char voice_presets_dir[32];
    snprintf(voice_presets_dir, sizeof(voice_presets_dir), "%s/VOICE PRESETS", kSampleSynthFolder);
    FRESULT mkdir_res = f_mkdir(voice_presets_dir);
    if(mkdir_res != FR_OK && mkdir_res != FR_EXIST)
    {
        SetError("mkdir", mkdir_res);
        return false;
    }

    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, fname, FA_CREATE_ALWAYS | FA_WRITE);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }

    static SampleSynthVoiceUserPresetFileHeader hdr;
    hdr = SampleSynthVoiceUserPresetFileHeader{};
    memcpy(hdr.magic, "SVUP", 4);
    hdr.version = kSampleSynthVoiceUserPresetFileVersion;

    static SampleSynthVoiceUserPreset data;
    data = preset;

    UINT bw;
    fr      = f_write(&file, &hdr, sizeof(hdr), &bw);
    bool ok = fr == FR_OK && bw == sizeof(hdr);
    if(ok)
    {
        fr = f_write(&file, &data, sizeof(data), &bw);
        ok = fr == FR_OK && bw == sizeof(data);
    }
    if(!ok)
        SetError("data", fr);

    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

bool LoadSampleSynthVoiceUserPreset(int slot, SampleSynthVoiceUserPreset* out_preset)
{
    if(!card_ready || slot < 1 || slot > kMaxSampleSynthVoiceUserPresets || !out_preset)
        return false;

    char fname[40];
    SampleSynthVoiceUserPresetFilename(slot, fname, sizeof(fname));

    ClearError();
    static FIL file;
    FRESULT    fr = f_open(&file, fname, FA_READ);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }

    static SampleSynthVoiceUserPresetFileHeader hdr;
    hdr = SampleSynthVoiceUserPresetFileHeader{};
    UINT br;
    fr      = f_read(&file, &hdr, sizeof(hdr), &br);
    bool ok = fr == FR_OK && br == sizeof(hdr);
    if(ok
       && (memcmp(hdr.magic, "SVUP", 4) != 0
           || (hdr.version != kSampleSynthVoiceUserPresetFileVersion
               && hdr.version != kSampleSynthVoiceUserPresetFileVersionV4
               && hdr.version != kSampleSynthVoiceUserPresetFileVersionV3
               && hdr.version != kSampleSynthVoiceUserPresetFileVersionV2
               && hdr.version != kSampleSynthVoiceUserPresetFileVersionV1)))
    {
        ok = false;
        SetError("magic", FR_OK); // not a FatFS error -- file content itself is wrong
    }
    else if(!ok)
    {
        SetError("hdr", fr);
    }

    static SampleSynthVoiceUserPreset data;
    data = SampleSynthVoiceUserPreset{};
    if(ok)
    {
        UINT want = hdr.version == kSampleSynthVoiceUserPresetFileVersionV1
                        ? (UINT)kSampleSynthVoiceUserPresetV1Size
                    : hdr.version == kSampleSynthVoiceUserPresetFileVersionV2
                        ? (UINT)kSampleSynthVoiceUserPresetV2Size
                    : hdr.version == kSampleSynthVoiceUserPresetFileVersionV3
                        ? (UINT)kSampleSynthVoiceUserPresetV3Size
                    : hdr.version == kSampleSynthVoiceUserPresetFileVersionV4
                        ? (UINT)kSampleSynthVoiceUserPresetV4Size
                        : (UINT)sizeof(data);
        fr = f_read(&file, &data, want, &br);
        ok = fr == FR_OK && br == want;
        if(!ok)
            SetError("data", fr);
    }
    if(ok)
        *out_preset = data;

    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

int ListSampleSynthVoiceUserPresets(int* out_numbers, int max_out)
{
    return ListSlotFolder("SAMPLES/VOICE PRESETS", "PRES", 1, kMaxSampleSynthVoiceUserPresets,
                          out_numbers, max_out);
}

int NextFreeSampleSynthVoiceUserPresetSlot()
{
    return NextFreeSlotFolder("SAMPLES/VOICE PRESETS", "PRES", 1,
                              kMaxSampleSynthVoiceUserPresets);
}

// No factory tier (every slot is a user save) -- same shape as
// DeleteGranularPreset()/DuplicateGranularPreset(). Global:SdMgmt's own
// Delete/Duplicate on the SMPVO User box.
bool DeleteSampleSynthVoiceUserPreset(int slot, int* loaded_slot_inout)
{
    if(!card_ready || slot < 1 || slot > kMaxSampleSynthVoiceUserPresets)
        return false;
    char fname[40];
    SampleSynthVoiceUserPresetFilename(slot, fname, sizeof(fname));
    if(!DeleteFileGeneric(fname))
        return false;
    if(loaded_slot_inout && *loaded_slot_inout == slot)
        *loaded_slot_inout = -1;
    CompactSlotsAfterDelete(slot, kMaxSampleSynthVoiceUserPresets,
                             SampleSynthVoiceUserPresetFilename, loaded_slot_inout);
    return true;
}

bool DuplicateSampleSynthVoiceUserPreset(int slot, int* out_new_slot, ProgressFn on_progress)
{
    if(!out_new_slot)
        return false;
    *out_new_slot = -1;
    if(!card_ready || slot < 1 || slot > kMaxSampleSynthVoiceUserPresets)
        return false;
    char    src[40];
    FILINFO fno;
    SampleSynthVoiceUserPresetFilename(slot, src, sizeof(src));
    if(f_stat(src, &fno) != FR_OK)
    {
        SetError("dupsrc", FR_NO_FILE);
        return false;
    }
    int new_slot = NextFreeSampleSynthVoiceUserPresetSlot();
    if(new_slot < 0)
    {
        SetError("dupslot", FR_OK);
        return false;
    }
    char dst[40];
    SampleSynthVoiceUserPresetFilename(new_slot, dst, sizeof(dst));
    if(!CopyFileChunked(src, dst, on_progress))
        return false;
    *out_new_slot = new_slot;
    return true;
}

bool SaveSampleSynthDrumUserPreset(int slot, const SampleSynthDrumUserPreset& preset)
{
    if(!card_ready || slot < 1 || slot > kMaxSampleSynthDrumUserPresets)
        return false;

    char fname[40];
    SampleSynthDrumUserPresetFilename(slot, fname, sizeof(fname));

    f_mkdir(kSampleSynthFolder); // harmless if it already exists, same as every other f_mkdir() call here
    char drum_presets_dir[32];
    snprintf(drum_presets_dir, sizeof(drum_presets_dir), "%s/DRUM PRESETS", kSampleSynthFolder);
    FRESULT mkdir_res = f_mkdir(drum_presets_dir);
    if(mkdir_res != FR_OK && mkdir_res != FR_EXIST)
    {
        SetError("mkdir", mkdir_res);
        return false;
    }

    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, fname, FA_CREATE_ALWAYS | FA_WRITE);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }

    static SampleSynthDrumUserPresetFileHeader hdr;
    hdr = SampleSynthDrumUserPresetFileHeader{};
    memcpy(hdr.magic, "SDUP", 4);
    hdr.version = kSampleSynthDrumUserPresetFileVersion;

    static SampleSynthDrumUserPreset data;
    data = preset;

    UINT bw;
    fr      = f_write(&file, &hdr, sizeof(hdr), &bw);
    bool ok = fr == FR_OK && bw == sizeof(hdr);
    if(ok)
    {
        fr = f_write(&file, &data, sizeof(data), &bw);
        ok = fr == FR_OK && bw == sizeof(data);
    }
    if(!ok)
        SetError("data", fr);

    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

bool LoadSampleSynthDrumUserPreset(int slot, SampleSynthDrumUserPreset* out_preset)
{
    if(!card_ready || slot < 1 || slot > kMaxSampleSynthDrumUserPresets || !out_preset)
        return false;

    char fname[40];
    SampleSynthDrumUserPresetFilename(slot, fname, sizeof(fname));

    ClearError();
    static FIL file;
    FRESULT    fr = f_open(&file, fname, FA_READ);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }

    static SampleSynthDrumUserPresetFileHeader hdr;
    hdr = SampleSynthDrumUserPresetFileHeader{};
    UINT br;
    fr      = f_read(&file, &hdr, sizeof(hdr), &br);
    bool ok = fr == FR_OK && br == sizeof(hdr);
    if(ok
       && (memcmp(hdr.magic, "SDUP", 4) != 0
           || (hdr.version != kSampleSynthDrumUserPresetFileVersion
               && hdr.version != kSampleSynthDrumUserPresetFileVersionV5
               && hdr.version != kSampleSynthDrumUserPresetFileVersionV4
               && hdr.version != kSampleSynthDrumUserPresetFileVersionV3
               && hdr.version != kSampleSynthDrumUserPresetFileVersionV2)))
    {
        ok = false;
        SetError("magic", FR_OK); // not a FatFS error -- file content itself is wrong
    }
    else if(!ok)
    {
        SetError("hdr", fr);
    }

    static SampleSynthDrumUserPreset data;
    data = SampleSynthDrumUserPreset{};
    if(ok)
    {
        UINT want = hdr.version == kSampleSynthDrumUserPresetFileVersionV2
                        ? (UINT)kSampleSynthDrumUserPresetV2Size
                    : hdr.version == kSampleSynthDrumUserPresetFileVersionV3
                        ? (UINT)kSampleSynthDrumUserPresetV3Size
                    : hdr.version == kSampleSynthDrumUserPresetFileVersionV4
                        ? (UINT)kSampleSynthDrumUserPresetV4Size
                    : hdr.version == kSampleSynthDrumUserPresetFileVersionV5
                        ? (UINT)kSampleSynthDrumUserPresetV5Size
                        : (UINT)sizeof(data);
        fr = f_read(&file, &data, want, &br);
        ok = fr == FR_OK && br == want;
        if(!ok)
            SetError("data", fr);
    }
    if(ok)
        *out_preset = data;

    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

int ListSampleSynthDrumUserPresets(int* out_numbers, int max_out)
{
    return ListSlotFolder("SAMPLES/DRUM PRESETS", "PRES", 1, kMaxSampleSynthDrumUserPresets,
                          out_numbers, max_out);
}

int NextFreeSampleSynthDrumUserPresetSlot()
{
    return NextFreeSlotFolder("SAMPLES/DRUM PRESETS", "PRES", 1, kMaxSampleSynthDrumUserPresets);
}

// No factory tier (every slot is a user save) -- same shape as
// DeleteSampleSynthVoiceUserPreset()/DuplicateSampleSynthVoiceUserPreset()
// above. Global:SdMgmt's own Delete/Duplicate on the SMPDR User box.
bool DeleteSampleSynthDrumUserPreset(int slot, int* loaded_slot_inout)
{
    if(!card_ready || slot < 1 || slot > kMaxSampleSynthDrumUserPresets)
        return false;
    char fname[40];
    SampleSynthDrumUserPresetFilename(slot, fname, sizeof(fname));
    if(!DeleteFileGeneric(fname))
        return false;
    if(loaded_slot_inout && *loaded_slot_inout == slot)
        *loaded_slot_inout = -1;
    CompactSlotsAfterDelete(slot, kMaxSampleSynthDrumUserPresets,
                             SampleSynthDrumUserPresetFilename, loaded_slot_inout);
    return true;
}

bool DuplicateSampleSynthDrumUserPreset(int slot, int* out_new_slot, ProgressFn on_progress)
{
    if(!out_new_slot)
        return false;
    *out_new_slot = -1;
    if(!card_ready || slot < 1 || slot > kMaxSampleSynthDrumUserPresets)
        return false;
    char    src[40];
    FILINFO fno;
    SampleSynthDrumUserPresetFilename(slot, src, sizeof(src));
    if(f_stat(src, &fno) != FR_OK)
    {
        SetError("dupsrc", FR_NO_FILE);
        return false;
    }
    int new_slot = NextFreeSampleSynthDrumUserPresetSlot();
    if(new_slot < 0)
    {
        SetError("dupslot", FR_OK);
        return false;
    }
    char dst[40];
    SampleSynthDrumUserPresetFilename(new_slot, dst, sizeof(dst));
    if(!CopyFileChunked(src, dst, on_progress))
        return false;
    *out_new_slot = new_slot;
    return true;
}

namespace
{
void SynthSnapshotFilename(int slot, char* out, size_t out_size)
{
    if(RefBank(slot) > 0)
        snprintf(out, out_size, "SNAPSHOTS/BANK%d/SNAP%03d.DAT", RefBank(slot), slot % kBankRef);
    else
        snprintf(out, out_size, "SNAPSHOTS/SNAP%03d.DAT", slot);
}
struct SynthSnapshotFileHeader
{
    char     magic[4]; // "SNAP"
    uint32_t version;
    uint32_t num_sections;
    uint32_t audio_len; // Grains audio, samples per channel
};
constexpr uint32_t kSynthSnapshotFileVersion = 1;
// Each section is a uint32 byte size then that struct's raw bytes, in
// SynthSnapshot's own member order. Every one of these structs only ever
// grows by appending fields, so a section saved by older firmware is a
// prefix of today's struct (the rest keeps its defaults), and a longer
// one from newer firmware is cut to what this build knows -- the same
// rule each engine's own preset file already follows, without a
// snapshot version bump every time an engine gains a field.
constexpr uint32_t kSynthSnapshotNumSections = 12;

void SynthSnapshotSections(SynthSnapshot* s, void** ptrs, uint32_t* sizes)
{
    ptrs[0] = &s->info;          sizes[0] = sizeof(s->info);
    ptrs[1] = &s->granular;      sizes[1] = sizeof(s->granular);
    ptrs[2] = &s->dexed;         sizes[2] = sizeof(s->dexed);
    ptrs[3] = &s->ensemble;      sizes[3] = sizeof(s->ensemble);
    ptrs[4] = &s->sampler_voice; sizes[4] = sizeof(s->sampler_voice);
    ptrs[5] = &s->sampler_drum;  sizes[5] = sizeof(s->sampler_drum);
    ptrs[6] = &s->dexed_pair;    sizes[6] = sizeof(s->dexed_pair);
    ptrs[7] = &s->dexed_b;       sizes[7] = sizeof(s->dexed_b);
    ptrs[8] = &s->organ;         sizes[8] = sizeof(s->organ);
    ptrs[9] = &s->sampler_pair;  sizes[9] = sizeof(s->sampler_pair);
    ptrs[10] = &s->supersaw;     sizes[10] = sizeof(s->supersaw);
    ptrs[11] = &s->global_fx;    sizes[11] = sizeof(s->global_fx);
}
} // namespace

// The body of a snapshot -- header, sections, Grains audio -- written at
// the file's current position. Shared by SaveSynthSnapshot() and a
// Performance (which carries one, see Save()).
bool WriteSynthSnapshotBody(FIL&                 file,
                            const SynthSnapshot& snap,
                            const float*         granular_l,
                            const float*         granular_r,
                            size_t               granular_len,
                            ProgressFn           on_progress)
{
    static SynthSnapshotFileHeader hdr;
    hdr = SynthSnapshotFileHeader{};
    memcpy(hdr.magic, "SNAP", 4);
    hdr.version      = kSynthSnapshotFileVersion;
    hdr.num_sections = kSynthSnapshotNumSections;
    hdr.audio_len    = (granular_l && granular_r) ? (uint32_t)granular_len : 0;

    static SynthSnapshot data;
    data = snap;
    void*    ptrs[kSynthSnapshotNumSections];
    uint32_t sizes[kSynthSnapshotNumSections];
    SynthSnapshotSections(&data, ptrs, sizes);

    UINT    bw;
    FRESULT fr = f_write(&file, &hdr, sizeof(hdr), &bw);
    bool    ok = fr == FR_OK && bw == sizeof(hdr);
    for(uint32_t i = 0; ok && i < kSynthSnapshotNumSections; i++)
    {
        static uint32_t size;
        size = sizes[i];
        fr   = f_write(&file, &size, sizeof(size), &bw);
        ok   = fr == FR_OK && bw == sizeof(size);
        if(ok)
        {
            fr = f_write(&file, ptrs[i], sizes[i], &bw);
            ok = fr == FR_OK && bw == sizes[i];
        }
    }
    if(!ok)
        SetError("data", fr);

    const float* srcs[2] = {granular_l, granular_r};
    for(int ch = 0; ok && ch < 2 && hdr.audio_len > 0; ch++)
    {
        UINT bytes = (UINT)(hdr.audio_len * sizeof(float));
        fr         = f_write(&file, srcs[ch], bytes, &bw);
        ok         = fr == FR_OK && bw == bytes;
        if(!ok)
        {
            char step[8];
            snprintf(step, sizeof(step), "aud%d", ch);
            SetError(step, fr);
            break;
        }
        if(on_progress)
            on_progress((float)(ch + 1) / 2.f);
    }
    return ok;
}

// ... and read back from the current position, leaving the file just
// past the body. false (with nothing written to *out_snap) for anything
// that isn't one -- a Performance saved before it carried synths ends
// before here.
bool ReadSynthSnapshotBody(FIL&           file,
                           SynthSnapshot* out_snap,
                           float*         out_granular_l,
                           float*         out_granular_r,
                           size_t         granular_capacity,
                           size_t*        out_audio_len,
                           ProgressFn     on_progress)
{
    static SynthSnapshotFileHeader hdr;
    hdr = SynthSnapshotFileHeader{};
    UINT    br;
    FRESULT fr = f_read(&file, &hdr, sizeof(hdr), &br);
    bool    ok = fr == FR_OK && br == sizeof(hdr);
    if(ok && (memcmp(hdr.magic, "SNAP", 4) != 0 || hdr.version != kSynthSnapshotFileVersion))
    {
        ok = false;
        SetError("magic", FR_OK); // not a FatFS error -- file content itself is wrong
    }
    else if(!ok)
    {
        SetError("hdr", fr);
    }

    static SynthSnapshot data;
    data = SynthSnapshot{};
    void*    ptrs[kSynthSnapshotNumSections];
    uint32_t sizes[kSynthSnapshotNumSections];
    SynthSnapshotSections(&data, ptrs, sizes);
    for(uint32_t i = 0; ok && i < hdr.num_sections; i++)
    {
        static uint32_t size;
        fr = f_read(&file, &size, sizeof(size), &br);
        ok = fr == FR_OK && br == sizeof(size);
        if(!ok)
            break;
        uint32_t want = i < kSynthSnapshotNumSections ? (size < sizes[i] ? size : sizes[i]) : 0;
        if(want > 0)
        {
            fr = f_read(&file, ptrs[i], want, &br);
            ok = fr == FR_OK && br == want;
        }
        if(ok && size > want)
        {
            fr = f_lseek(&file, f_tell(&file) + (size - want));
            ok = fr == FR_OK;
        }
    }
    if(!ok && GetLastError()[0] == '\0')
        SetError("data", fr);

    const FSIZE_t audio_start = f_tell(&file);
    size_t        len         = 0;
    if(ok && out_audio_len)
    {
        len = hdr.audio_len;
        if(len > granular_capacity)
            len = granular_capacity; // never write past what the caller actually owns
        float* dsts[2] = {out_granular_l, out_granular_r};
        for(int ch = 0; ok && ch < 2 && len > 0; ch++)
        {
            if(ch == 1)
            {
                fr = f_lseek(&file, audio_start + (FSIZE_t)hdr.audio_len * sizeof(float));
                ok = fr == FR_OK;
                if(!ok)
                    break;
            }
            UINT bytes = (UINT)(len * sizeof(float));
            fr         = f_read(&file, dsts[ch], bytes, &br);
            ok         = fr == FR_OK && br == bytes;
            if(!ok)
            {
                char step[8];
                snprintf(step, sizeof(step), "aud%d", ch);
                SetError(step, fr);
                break;
            }
            if(on_progress)
                on_progress((float)(ch + 1) / 2.f);
        }
        *out_audio_len = ok ? len : 0;
    }
    if(ok) // past the audio, whatever of it was read
        f_lseek(&file, audio_start + (FSIZE_t)hdr.audio_len * 2 * sizeof(float));
    if(ok)
        *out_snap = data;
    return ok;
}

bool SaveSynthSnapshot(int                  slot,
                       const SynthSnapshot& snap,
                       const float*         granular_l,
                       const float*         granular_r,
                       size_t               granular_len,
                       ProgressFn           on_progress)
{
    if(!card_ready || !ValidSnapshotSlot(slot) || !MakeFolderFor(true, slot))
        return false;

    char fname[48];
    SynthSnapshotFilename(slot, fname, sizeof(fname));
    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, fname, FA_CREATE_ALWAYS | FA_WRITE);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }
    bool    ok        = WriteSynthSnapshotBody(file, snap, granular_l, granular_r, granular_len,
                                     on_progress);
    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

bool LoadSynthSnapshot(int            slot,
                       SynthSnapshot* out_snap,
                       float*         out_granular_l,
                       float*         out_granular_r,
                       size_t         granular_capacity,
                       size_t*        out_audio_len,
                       ProgressFn     on_progress)
{
    if(!card_ready || !ValidSnapshotSlot(slot) || !out_snap)
        return false;

    char fname[48];
    SynthSnapshotFilename(slot, fname, sizeof(fname));
    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, fname, FA_READ);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }
    bool    ok        = ReadSynthSnapshotBody(file, out_snap, out_granular_l, out_granular_r,
                                    granular_capacity, out_audio_len, on_progress);
    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

int ListSynthSnapshots(int* out_numbers, int max_out) { return ListAll(true, out_numbers, max_out); }

int NextFreeSynthSnapshotSlot() { return NextFree(true); }

bool ValidSnapshotSlot(int slot) { return !IsDemoRef(slot) && ValidSlot(slot); }

// Same gap-closing delete and chunked copy as every other slot folder
// (see DeleteGranularPreset()/DuplicateGranularPreset()) -- a snapshot
// can carry Grains audio, so the copy can take a moment.
bool DeleteSynthSnapshot(int slot, int* loaded_slot_inout)
{
    if(!card_ready || !ValidSnapshotSlot(slot))
        return false;
    char fname[48];
    SynthSnapshotFilename(slot, fname, sizeof(fname));
    if(!DeleteFileGeneric(fname))
        return false;
    if(loaded_slot_inout && *loaded_slot_inout == slot)
        *loaded_slot_inout = -1;
    CompactSlotsAfterDelete(slot, GroupLastSlot(slot), SynthSnapshotFilename, loaded_slot_inout);
    return true;
}

bool DuplicateSynthSnapshot(int slot, int* out_new_slot, ProgressFn on_progress)
{
    if(!out_new_slot)
        return false;
    *out_new_slot = -1;
    if(!card_ready || !ValidSnapshotSlot(slot))
        return false;
    char    src[48];
    FILINFO fno;
    SynthSnapshotFilename(slot, src, sizeof(src));
    if(f_stat(src, &fno) != FR_OK)
    {
        SetError("dupsrc", FR_NO_FILE);
        return false;
    }
    int new_slot = NextFreeSynthSnapshotSlot();
    if(new_slot < 0 || !MakeFolderFor(true, new_slot))
    {
        SetError("dupslot", FR_OK);
        return false;
    }
    char dst[48];
    SynthSnapshotFilename(new_slot, dst, sizeof(dst));
    if(!CopyFileChunked(src, dst, on_progress))
        return false;
    *out_new_slot = new_slot;
    return true;
}

bool SaveSampleSynthCapture(const char* category_folder, const float* buf_l, const float* buf_r,
                             size_t len, char* out_filename, size_t out_filename_size)
{
    if(!card_ready || !category_folder || !buf_l || !buf_r || len == 0 || !out_filename)
        return false;

    f_mkdir(kSampleSynthFolder); // harmless if it already exists
    char dir_path[40];
    snprintf(dir_path, sizeof(dir_path), "%s/%s", kSampleSynthFolder, category_folder);
    f_mkdir(dir_path); // ditto -- CAPTURED1/2 should already exist, but don't assume it

    // Same "scan then pick the first free one" idiom as
    // NextFreeGranularPresetSlot(), just over filenames in this folder
    // instead of a fixed numbered-file scheme -- CAPnnn.wav, 001-032,
    // same per-category cap as every other Sounds category.
    char path[48];
    int  chosen = -1;
    for(int n = 1; n <= 32; n++)
    {
        char fname[16];
        snprintf(fname, sizeof(fname), "CAP%03d.wav", n);
        snprintf(path, sizeof(path), "%s/%s", dir_path, fname);
        FILINFO fno;
        if(f_stat(path, &fno) != FR_OK)
        {
            chosen = n;
            break;
        }
    }
    if(chosen < 0)
        return false; // this category is full -- caller tries the next one

    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, path, FA_CREATE_ALWAYS | FA_WRITE);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }

    const uint32_t data_size = (uint32_t)len * 2 * (uint32_t)sizeof(int16_t);
    static WavHeader hdr;
    memcpy(hdr.riff, "RIFF", 4);
    hdr.riff_size = 36 + data_size;
    memcpy(hdr.wave, "WAVE", 4);
    memcpy(hdr.fmt, "fmt ", 4);
    hdr.fmt_size        = 16;
    hdr.audio_format    = 1; // PCM
    hdr.num_channels    = 2;
    hdr.sample_rate     = 48000; // every capture source already produces 48kHz
    hdr.bits_per_sample = 16;
    hdr.block_align     = (uint16_t)(hdr.num_channels * (hdr.bits_per_sample / 8));
    hdr.byte_rate       = hdr.sample_rate * hdr.block_align;
    memcpy(hdr.data, "data", 4);
    hdr.data_size = data_size;

    UINT bw;
    fr      = f_write(&file, &hdr, sizeof(hdr), &bw);
    bool ok = fr == FR_OK && bw == sizeof(hdr);
    if(!ok)
        SetError("hdr", fr);

    // Chunked float->int16 PCM write, same conversion
    // (sample*32767, clamped) ExportWav() already uses -- the whole
    // capture (up to 6s/288000 samples) is already SDRAM-resident, so
    // this is just downconverting on the way out, not streaming from
    // anywhere slower.
    constexpr size_t kWriteChunkFrames = 2048;
    static int16_t   pcm_chunk[kWriteChunkFrames * 2] DSY_SDRAM_BSS;
    size_t           written_frames = 0;
    while(ok && written_frames < len)
    {
        size_t n = len - written_frames;
        if(n > kWriteChunkFrames)
            n = kWriteChunkFrames;
        for(size_t i = 0; i < n; i++)
        {
            float l = Clampf(buf_l[written_frames + i], -1.f, 1.f);
            float r = Clampf(buf_r[written_frames + i], -1.f, 1.f);
            pcm_chunk[2 * i]     = (int16_t)(l * 32767.f);
            pcm_chunk[2 * i + 1] = (int16_t)(r * 32767.f);
        }
        UINT bytes = (UINT)(n * 2 * sizeof(int16_t));
        fr         = f_write(&file, pcm_chunk, bytes, &bw);
        ok         = fr == FR_OK && bw == bytes;
        if(!ok)
            SetError("data", fr);
        written_frames += n;
    }

    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    ok = ok && close_res == FR_OK;

    if(ok)
        snprintf(out_filename, out_filename_size, "CAP%03d.wav", chosen);
    return ok;
}

void SampleSynthCaptureFilename(const char* category_folder, int n, char* out, size_t out_size)
{
    snprintf(out, out_size, "%s/%s/CAP%03d.wav", kSampleSynthFolder, category_folder, n);
}

bool DeleteSampleSynthCapture(const char* category_folder, int n)
{
    if(!card_ready || !category_folder || n < 1 || n > 32)
        return false;
    char fname[48];
    SampleSynthCaptureFilename(category_folder, n, fname, sizeof(fname));
    if(!DeleteFileGeneric(fname))
        return false;
    // Same gap-closing compaction as CompactSlotsAfterDelete(), inlined
    // because the filename depends on which CAPTUREDn bank this is.
    int target = n;
    for(int src = n + 1; src <= kSampleBankCapacity; src++)
    {
        char    src_name[48];
        FILINFO fno;
        SampleSynthCaptureFilename(category_folder, src, src_name, sizeof(src_name));
        if(f_stat(src_name, &fno) != FR_OK)
            continue;
        char dst_name[48];
        SampleSynthCaptureFilename(category_folder, target, dst_name, sizeof(dst_name));
        f_rename(src_name, dst_name);
        target++;
    }
    return true;
}

bool DuplicateSampleSynthCapture(const char* category_folder, int n, int* out_new_n,
                                  ProgressFn on_progress)
{
    if(!out_new_n)
        return false;
    *out_new_n = -1;
    if(!card_ready || !category_folder || n < 1 || n > 32)
        return false;
    char    src[48];
    FILINFO fno;
    SampleSynthCaptureFilename(category_folder, n, src, sizeof(src));
    if(f_stat(src, &fno) != FR_OK)
    {
        SetError("dupsrc", FR_NO_FILE);
        return false;
    }
    int new_n = -1;
    for(int i = 1; i <= 32; i++)
    {
        char fname[48];
        SampleSynthCaptureFilename(category_folder, i, fname, sizeof(fname));
        if(f_stat(fname, &fno) != FR_OK)
        {
            new_n = i;
            break;
        }
    }
    if(new_n < 0)
    {
        SetError("dupslot", FR_OK);
        return false; // this category is full -- caller does NOT spill to the other one
    }
    char dst[48];
    SampleSynthCaptureFilename(category_folder, new_n, dst, sizeof(dst));
    if(!CopyFileChunked(src, dst, on_progress))
        return false;
    *out_new_n = new_n;
    return true;
}

int ListAifFiles(const char* folder, char out_names[][kMaxSampleSynthWavNameLen + 1], int max_out,
                 int skip_first)
{
    if(!card_ready || !folder)
        return 0;
    static DIR dir; // see the DTCMRAM/DMA comment on Save() above
    if(f_opendir(&dir, folder) != FR_OK)
        return 0; // no such folder yet -- not an error, just nothing to list

    int            count = 0;
    static FILINFO fno; // see the DTCMRAM/DMA comment on Save() above
    while(count < max_out)
    {
        if(f_readdir(&dir, &fno) != FR_OK || fno.fname[0] == 0)
            break; // error or end of directory
        if(fno.fattrib & AM_DIR)
            continue; // skips the Done/ subfolder too, same as any other
        if(fno.fname[0] == '.' && fno.fname[1] == '_')
            continue; // macOS AppleDouble sidecar file, see ListImportWavFiles()'s own comment
        size_t len = strlen(fno.fname);
        // ".aif" and ".aiff" both -- the same AIFF container, and real
        // packs ship with either spelling.
        bool is_aif = (len >= 4 && strcasecmp(fno.fname + len - 4, ".aif") == 0)
                      || (len >= 5 && strcasecmp(fno.fname + len - 5, ".aiff") == 0);
        if(!is_aif)
            continue;
        if(len > kMaxSampleSynthWavNameLen)
            continue; // skip, don't truncate -- see ListImportWavFiles()'s own comment
        if(skip_first > 0)
        {
            skip_first--;
            continue;
        }
        snprintf(out_names[count], kMaxSampleSynthWavNameLen + 1, "%s", fno.fname);
        count++;
    }
    f_closedir(&dir);
    return count;
}

namespace
{
// AIFF's own sample-rate field is an 80-bit IEEE extended float (the
// one genuinely unusual part of the container) -- sign is always
// positive for a real sample rate, so only magnitude matters. Every
// real op1fun file checked decodes to exactly 44100 this way (verified
// against the known bit pattern by hand before trusting this in code).
// Returns 0 for anything outside a sane audio-rate exponent range
// rather than risking a bogus huge/negative value downstream.
uint32_t DecodeIeeeExtended(const uint8_t* b)
{
    int      exponent = ((b[0] & 0x7f) << 8) | b[1];
    uint64_t mantissa  = 0;
    for(int i = 0; i < 8; i++)
        mantissa = (mantissa << 8) | b[2 + i];
    if(exponent == 0 && mantissa == 0)
        return 0;
    exponent -= 16383;
    if(exponent < 0 || exponent > 32)
        return 0; // not a sane audio sample rate
    int shift = 63 - exponent;
    return shift >= 0 && shift < 64 ? (uint32_t)(mantissa >> shift) : 0;
}

// Raw op-1 JSON chunk contents (if any) plus the AIFF-level facts the
// importers need -- filled by ReadOp1AifInfo() below in one pass over
// the file's own chunks (COMM, APPL, SSND), independent of
// ImportAif()'s own separate pass that actually decodes the audio
// (kept as two small, simple passes rather than one combined one --
// same "simple over clever" reasoning most of this file already
// follows, and the file is only ever this size once per import, not a
// hot path).
struct Op1AifInfo
{
    bool     have_comm = false;
    uint16_t channels   = 0;
    uint32_t frames     = 0;
    uint16_t bits       = 0;
    uint32_t sample_rate = 0;
    bool     have_op1    = false;
    char     type[16]    = {}; // "drum", "sampler", or whatever else op1fun might emit
    // Drum: 24 start/end fractions (value/4294967295.0 * frames = real
    // frame offset -- see this file's own commit history for the full
    // write-up of this schema). Sampler: base_freq in Hz.
    uint32_t start[24] = {};
    uint32_t end[24]   = {};
    float    base_freq = 0.f;
};

// Hand-rolled, targeted JSON field reader -- NOT a general parser, same
// "read exactly the handful of known keys this project actually needs"
// style ImportWav()'s own RIFF chunk walker already follows. json is
// NUL-terminated text (the APPL chunk's own bytes after the "op-1"
// signature); only the few fields below are ever looked for, anything
// else in the blob (adsr/lfo/fx/knobs/reverse/playmode/volume/pitch --
// see this file's own commit history for why those are explicitly
// out of scope) is simply never read.
void ParseOp1Json(const char* json, Op1AifInfo* info)
{
    const char* p = strstr(json, "\"type\":\"");
    if(p)
    {
        p += 8;
        size_t i = 0;
        while(p[i] != '"' && p[i] != '\0' && i < sizeof(info->type) - 1)
        {
            info->type[i] = p[i];
            i++;
        }
        info->type[i] = '\0';
    }
    const char* bf = strstr(json, "\"base_freq\":");
    if(bf)
        info->base_freq = strtof(bf + 12, nullptr);

    auto parse_array = [](const char* key, const char* j, uint32_t* out, int max_n) {
        const char* a = strstr(j, key);
        if(!a)
            return;
        a = strchr(a, '[');
        if(!a)
            return;
        a++;
        for(int i = 0; i < max_n; i++)
        {
            char* end = nullptr;
            long  v   = strtol(a, &end, 10);
            if(end == a)
                break;
            out[i] = (uint32_t)v;
            a       = end;
            while(*a == ',' || *a == ' ')
                a++;
        }
    };
    parse_array("\"start\":", json, info->start, 24);
    parse_array("\"end\":", json, info->end, 24);
}

bool ReadOp1AifInfo(const char* path, Op1AifInfo* out)
{
    *out = Op1AifInfo{};
    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, path, FA_READ);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }

    static char form_id[4], aiff_id[4];
    UINT        br;
    uint32_t    form_size_unused;
    fr      = f_read(&file, form_id, 4, &br);
    bool ok = fr == FR_OK && br == 4 && memcmp(form_id, "FORM", 4) == 0;
    if(ok)
    {
        fr = f_read(&file, &form_size_unused, 4, &br); // big-endian, unused
        ok = fr == FR_OK && br == 4;
    }
    if(ok)
    {
        fr = f_read(&file, aiff_id, 4, &br);
        // Accept AIFC too -- see ImportAif()'s own comment on is_aifc.
        // This pass never touches SSND's actual PCM bytes, so the
        // compression type doesn't matter here, only that the chunk
        // layout past COMM is otherwise identical.
        ok = fr == FR_OK && br == 4
             && (memcmp(aiff_id, "AIFF", 4) == 0 || memcmp(aiff_id, "AIFC", 4) == 0);
    }
    if(!ok)
    {
        SetError("form", fr);
        f_close(&file);
        return false;
    }

    static char     chunk_id[4];
    static uint8_t  be32[4];
    bool            have_ssnd = false;
    static char     json_buf[2048]; // generous -- every real op-1 chunk seen is well under 1.5KB
    while(ok && !have_ssnd)
    {
        fr = f_read(&file, chunk_id, 4, &br);
        if(fr != FR_OK || br != 4)
            break;
        fr = f_read(&file, be32, 4, &br);
        if(fr != FR_OK || br != 4)
            break;
        uint32_t chunk_size = ((uint32_t)be32[0] << 24) | ((uint32_t)be32[1] << 16)
                               | ((uint32_t)be32[2] << 8) | (uint32_t)be32[3];

        if(memcmp(chunk_id, "COMM", 4) == 0 && chunk_size >= 18)
        {
            static uint8_t comm_buf[18];
            fr = f_read(&file, comm_buf, sizeof(comm_buf), &br);
            if(fr != FR_OK || br != sizeof(comm_buf))
            {
                ok = false;
                break;
            }
            out->channels = (uint16_t)((comm_buf[0] << 8) | comm_buf[1]);
            out->frames   = ((uint32_t)comm_buf[2] << 24) | ((uint32_t)comm_buf[3] << 16)
                             | ((uint32_t)comm_buf[4] << 8) | (uint32_t)comm_buf[5];
            out->bits     = (uint16_t)((comm_buf[6] << 8) | comm_buf[7]);
            out->sample_rate = DecodeIeeeExtended(comm_buf + 8);
            out->have_comm   = true;
            uint32_t remaining = chunk_size - 18 + (chunk_size & 1);
            if(remaining > 0)
                f_lseek(&file, f_tell(&file) + remaining);
        }
        else if(memcmp(chunk_id, "APPL", 4) == 0 && chunk_size >= 4)
        {
            static char sig[4];
            fr = f_read(&file, sig, 4, &br);
            if(fr == FR_OK && br == 4 && memcmp(sig, "op-1", 4) == 0)
            {
                uint32_t json_len = chunk_size - 4;
                if(json_len > sizeof(json_buf) - 1)
                    json_len = sizeof(json_buf) - 1;
                fr = f_read(&file, json_buf, json_len, &br);
                if(fr == FR_OK)
                {
                    json_buf[br] = '\0';
                    ParseOp1Json(json_buf, out);
                    out->have_op1 = true;
                }
                uint32_t skipped   = json_len;
                uint32_t remaining = chunk_size - 4 - skipped + (chunk_size & 1);
                if(remaining > 0)
                    f_lseek(&file, f_tell(&file) + remaining);
            }
            else
            {
                uint32_t remaining = chunk_size - 4 + (chunk_size & 1);
                f_lseek(&file, f_tell(&file) + remaining);
            }
        }
        else if(memcmp(chunk_id, "SSND", 4) == 0)
        {
            have_ssnd = true; // ImportAif() does the real audio read -- this pass just confirms it exists
            uint32_t skip = chunk_size + (chunk_size & 1);
            fr             = f_lseek(&file, f_tell(&file) + skip);
        }
        else
        {
            uint32_t skip = chunk_size + (chunk_size & 1);
            fr             = f_lseek(&file, f_tell(&file) + skip);
            if(fr != FR_OK)
                break;
        }
    }
    f_close(&file);
    return out->have_comm;
}
} // namespace

bool ImportAif(const char* filename, float* out_l, float* out_r, size_t audio_capacity,
                size_t* out_len, const char* folder)
{
    if(!card_ready || !filename || !out_l || !out_r || !out_len || !folder)
        return false;
    *out_len = 0;

    char path[112];
    snprintf(path, sizeof(path), "%s/%s", folder, filename);

    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, path, FA_READ);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }

    static char form_id[4], aiff_id[4];
    UINT        br;
    uint32_t    form_size_unused;
    bool        ok = true;
    fr = f_read(&file, form_id, 4, &br);
    ok = fr == FR_OK && br == 4 && memcmp(form_id, "FORM", 4) == 0;
    if(ok)
    {
        fr = f_read(&file, &form_size_unused, 4, &br);
        ok = fr == FR_OK && br == 4;
    }
    // Some real op1fun/OP-1-adjacent exports (confirmed against an
    // actual downloaded file) are AIFF-C ("AIFC"), not plain AIFF --
    // same chunk shape overall, but its COMM chunk carries two extra
    // fields (a 4-byte compression-type ID + a Pascal string) after
    // the same base 18 bytes, and its SSND PCM can be byte-swapped
    // ("sowt" = little-endian) instead of AIFF's always-big-endian.
    // Rejecting "AIFC" outright here (as this did before) is why that
    // file failed every import attempt with no useful error -- not a
    // decode bug, a format it never even tried to read.
    bool is_aifc = false;
    if(ok)
    {
        fr = f_read(&file, aiff_id, 4, &br);
        ok = fr == FR_OK && br == 4
             && (memcmp(aiff_id, "AIFF", 4) == 0 || memcmp(aiff_id, "AIFC", 4) == 0);
        is_aifc = ok && memcmp(aiff_id, "AIFC", 4) == 0;
    }
    if(!ok)
    {
        SetError("form", fr);
        f_close(&file);
        return false;
    }

    bool     have_comm = false, have_ssnd = false;
    bool     little_endian = false; // AIFC "sowt" only -- plain AIFF/AIFC "NONE" are big-endian
    uint16_t channels = 0, bits = 0;
    uint32_t sample_rate = 0, num_frames = 0, data_start_offset = 0;
    static char    chunk_id[4];
    static uint8_t be32[4];
    while(ok && !(have_comm && have_ssnd))
    {
        fr = f_read(&file, chunk_id, 4, &br);
        if(fr != FR_OK || br != 4)
            break;
        fr = f_read(&file, be32, 4, &br);
        if(fr != FR_OK || br != 4)
            break;
        uint32_t chunk_size = ((uint32_t)be32[0] << 24) | ((uint32_t)be32[1] << 16)
                               | ((uint32_t)be32[2] << 8) | (uint32_t)be32[3];

        if(memcmp(chunk_id, "COMM", 4) == 0 && chunk_size >= 18)
        {
            static uint8_t comm_buf[18];
            fr = f_read(&file, comm_buf, sizeof(comm_buf), &br);
            if(fr != FR_OK || br != sizeof(comm_buf))
            {
                ok = false;
                break;
            }
            channels    = (uint16_t)((comm_buf[0] << 8) | comm_buf[1]);
            num_frames  = ((uint32_t)comm_buf[2] << 24) | ((uint32_t)comm_buf[3] << 16)
                          | ((uint32_t)comm_buf[4] << 8) | (uint32_t)comm_buf[5];
            bits        = (uint16_t)((comm_buf[6] << 8) | comm_buf[7]);
            sample_rate = DecodeIeeeExtended(comm_buf + 8);
            have_comm   = true;
            uint32_t consumed = 18;
            if(is_aifc && chunk_size >= 22)
            {
                static uint8_t compression_id[4];
                fr = f_read(&file, compression_id, sizeof(compression_id), &br);
                if(fr != FR_OK || br != sizeof(compression_id))
                {
                    ok = false;
                    break;
                }
                consumed += 4;
                if(memcmp(compression_id, "sowt", 4) == 0)
                    little_endian = true;
                else if(memcmp(compression_id, "NONE", 4) != 0)
                {
                    // A real compressed codec (ima4/ulaw/alaw/etc) --
                    // out of scope, same reasoning every other
                    // unsupported-format case in this function uses.
                    SetError("format", FR_OK);
                    f_close(&file);
                    return false;
                }
            }
            uint32_t remaining = chunk_size - consumed + (chunk_size & 1);
            if(remaining > 0)
                f_lseek(&file, f_tell(&file) + remaining);
        }
        else if(memcmp(chunk_id, "SSND", 4) == 0)
        {
            static uint8_t ssnd_hdr[8]; // offset(4) + blockSize(4), both unused here
            fr = f_read(&file, ssnd_hdr, sizeof(ssnd_hdr), &br);
            if(fr != FR_OK || br != sizeof(ssnd_hdr))
            {
                ok = false;
                break;
            }
            data_start_offset = (uint32_t)f_tell(&file);
            have_ssnd         = true;
            uint32_t skip = chunk_size - 8 + (chunk_size & 1);
            fr             = f_lseek(&file, f_tell(&file) + skip);
            if(fr != FR_OK)
                break;
        }
        else
        {
            uint32_t skip = chunk_size + (chunk_size & 1);
            fr             = f_lseek(&file, f_tell(&file) + skip);
            if(fr != FR_OK)
                break;
        }
    }

    if(!ok || !have_comm || !have_ssnd)
    {
        SetError("chunks", fr);
        f_close(&file);
        return false;
    }
    // Scope confirmed against real op1fun files only -- 16-bit PCM,
    // mono or stereo (see this function's own doc comment for why
    // other depths/stereo-in-practice aren't the target case).
    bool rate_ok = sample_rate >= 8000 && sample_rate <= 192000;
    if(bits != 16 || (channels != 1 && channels != 2) || !rate_ok)
    {
        SetError("format", FR_OK); // not a FatFS error -- an unsupported format
        f_close(&file);
        return false;
    }

    fr = f_lseek(&file, data_start_offset);
    if(fr != FR_OK)
    {
        SetError("seek", fr);
        f_close(&file);
        return false;
    }

    uint32_t bytes_per_sample = 2;
    uint32_t bytes_per_frame  = (uint32_t)channels * bytes_per_sample;
    // Same defensive clamp ImportWav() uses -- trust what the file can
    // actually provide over a possibly-wrong declared frame count.
    uint32_t bytes_left_in_file = (uint32_t)f_size(&file) - data_start_offset;
    uint32_t max_frames_in_file = bytes_left_in_file / bytes_per_frame;
    if(num_frames > max_frames_in_file)
        num_frames = max_frames_in_file;

    bool   need_resample = sample_rate != 48000;
    static Resampler44_1to48 resampler; // see the DTCMRAM/DMA comment on Save() above
    resampler = Resampler44_1to48{};
    resampler.Init(sample_rate, 48000);

    // Same anti-aliasing prefilter as ImportWav() -- only engaged for a
    // genuine downsample, which no real op1fun file triggers (they're
    // all 44100), but kept for the same defensive reasoning.
    bool kNeedsAntiAlias = sample_rate > 48000;
    static TptSvf aa_l1, aa_r1, aa_l2, aa_r2;
    if(kNeedsAntiAlias)
    {
        aa_l1 = TptSvf{};
        aa_r1 = TptSvf{};
        aa_l2 = TptSvf{};
        aa_r2 = TptSvf{};
        aa_l1.Init((float)sample_rate);
        aa_r1.Init((float)sample_rate);
        aa_l2.Init((float)sample_rate);
        aa_r2.Init((float)sample_rate);
        aa_l1.SetFreq(21000.f);
        aa_r1.SetFreq(21000.f);
        aa_l2.SetFreq(21000.f);
        aa_r2.SetFreq(21000.f);
        aa_l1.SetRes(0.f);
        aa_r1.SetRes(0.f);
        aa_l2.SetRes(0.f);
        aa_r2.SetRes(0.f);
    }

    uint8_t* raw_buf = g_decode_raw_buf; // stereo, 16-bit -- see g_decode_raw_buf
    uint32_t       frames_done = 0;
    size_t         written     = 0;
    while(ok && frames_done < num_frames && written < audio_capacity)
    {
        UINT frames_this_chunk = (UINT)((num_frames - frames_done) < kAudioDecodeChunkSamples
                                             ? (num_frames - frames_done)
                                             : kAudioDecodeChunkSamples);
        UINT bytes_this_chunk  = frames_this_chunk * bytes_per_frame;
        fr = f_read(&file, raw_buf, bytes_this_chunk, &br);
        ok = fr == FR_OK && br == bytes_this_chunk;
        if(!ok)
        {
            SetError("data", fr);
            break;
        }

        // Big-endian 16-bit PCM for plain AIFF and AIFC "NONE" -- little-
        // endian only for AIFC "sowt" (see little_endian's own comment
        // above for why this isn't a fixed assumption any more).
        auto decode_sample = [&](UINT off) -> float {
            int16_t v = little_endian
                            ? (int16_t)(((uint16_t)raw_buf[off + 1] << 8) | raw_buf[off])
                            : (int16_t)(((uint16_t)raw_buf[off] << 8) | raw_buf[off + 1]);
            return (float)v / 32768.f;
        };

        for(UINT i = 0; i < frames_this_chunk && written < audio_capacity; i++)
        {
            float l, r;
            if(channels == 1)
            {
                l = r = decode_sample(i * bytes_per_sample);
            }
            else
            {
                l = decode_sample(i * bytes_per_frame);
                r = decode_sample(i * bytes_per_frame + bytes_per_sample);
            }

            if(!need_resample)
            {
                out_l[written] = l;
                out_r[written] = r;
                written++;
            }
            else
            {
                if(kNeedsAntiAlias)
                {
                    aa_l1.Process(l);
                    aa_r1.Process(r);
                    aa_l2.Process(aa_l1.Low());
                    aa_r2.Process(aa_r1.Low());
                    l = aa_l2.Low();
                    r = aa_r2.Low();
                }
                float rl[Resampler44_1to48::kMaxEmit], rr[Resampler44_1to48::kMaxEmit];
                int   n = resampler.Push(l, r, rl, rr);
                for(int k = 0; k < n && written < audio_capacity; k++)
                {
                    out_l[written] = rl[k];
                    out_r[written] = rr[k];
                    written++;
                }
            }
        }
        frames_done += frames_this_chunk;
    }

    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK && ok)
        SetError("close", close_res);
    if(ok)
    {
        // Same downward-only peak normalization ImportWav() already
        // does, but to a LOWER target than ImportWav()'s own 0.9 --
        // real op-1 exports confirmed landing near 0.95+ pre-normalize
        // (hotter than typical legacy/hand-placed Sound content, which
        // real examples show sitting well under 0.9 on their own,
        // e.g. ~0.72). SampleSynth's output chain has an always-active
        // tanhf() soft limiter (sample_synth.cpp's own Process()) that
        // compresses more aggressively the louder its input is -- confirmed
        // on real hardware as a continuous, pitch-dependent crackle on
        // every op-1 import regardless of its own content (sharp bass
        // AND smooth pad content both affected equally), consistent
        // with simply sitting closer to that nonlinearity than legacy
        // content ever does, not a decode/interpolation bug. A lower
        // target keeps new imports from pushing harder into that curve
        // than hand-placed Sounds already comfortably sit.
        constexpr float kTargetPeak = 0.7f;
        float           peak        = 0.f;
        for(size_t i = 0; i < written; i++)
        {
            float a = fabsf(out_l[i]);
            if(a > peak)
                peak = a;
            a = fabsf(out_r[i]);
            if(a > peak)
                peak = a;
        }
        if(peak > kTargetPeak)
        {
            float scale = kTargetPeak / peak;
            for(size_t i = 0; i < written; i++)
            {
                out_l[i] *= scale;
                out_r[i] *= scale;
            }
        }
        *out_len = written;
    }
    return ok && close_res == FR_OK;
}

namespace
{
// Drops a trailing ".aif"/".aiff" (any case) in place.
void StripAifExtension(char* name)
{
    size_t len = strlen(name);
    if(len > 5 && strcasecmp(name + len - 5, ".aiff") == 0)
        name[len - 5] = '\0';
    else if(len > 4 && strcasecmp(name + len - 4, ".aif") == 0)
        name[len - 4] = '\0';
}

// Removes every file in dir_path, then dir_path itself -- a kit folder
// only ever holds plain files (KIT.DAT + pad WAVs), so one level is all
// this needs. Carries on past a file it can't remove; the final folder
// removal then fails and reports it.
bool DeleteFolderAndFiles(const char* dir_path)
{
    static DIR     dir; // see the DTCMRAM/DMA comment on Save() above
    static FILINFO fno;
    static char    names[kMaxSampleSynthSlots + 8][kMaxSampleSynthWavNameLen + 1];
    // Collect first, delete after -- unlinking while f_readdir() is still
    // walking the same directory isn't safe in FatFs.
    for(;;)
    {
        if(f_opendir(&dir, dir_path) != FR_OK)
            break;
        int count = 0;
        while(count < (int)(sizeof(names) / sizeof(names[0])) && f_readdir(&dir, &fno) == FR_OK
              && fno.fname[0] != 0)
        {
            if(fno.fattrib & AM_DIR)
                continue;
            snprintf(names[count++], sizeof(names[0]), "%s", fno.fname);
        }
        f_closedir(&dir);
        if(count == 0)
            break;
        bool removed_any = false;
        for(int i = 0; i < count; i++)
        {
            char path[128];
            snprintf(path, sizeof(path), "%s/%s", dir_path, names[i]);
            removed_any = f_unlink(path) == FR_OK || removed_any;
        }
        if(!removed_any)
            break; // nothing more we can remove -- don't loop forever
    }
    return DeleteFileGeneric(dir_path);
}

// "<name>", "<name> 2", "<name> 3", ... -- the first that doesn't already
// exist under bank_path, truncated so the result stays a short kit name.
// Returns false only if 99 variants all exist.
bool MakeUniqueKitFolderName(const char* bank_path, const char* base, char* out, size_t out_size)
{
    for(int k = 1; k < 100; k++)
    {
        char candidate[kMaxSampleSynthKitNameLen + 1];
        if(k == 1)
            snprintf(candidate, sizeof(candidate), "%s", base);
        else
        {
            char suffix[4];
            snprintf(suffix, sizeof(suffix), " %d", k);
            int keep = (int)sizeof(candidate) - 1 - (int)strlen(suffix);
            snprintf(candidate, sizeof(candidate), "%.*s%s", keep, base, suffix);
        }
        char    path[96];
        FILINFO fno;
        snprintf(path, sizeof(path), "%s/%s", bank_path, candidate);
        if(f_stat(path, &fno) != FR_OK)
        {
            snprintf(out, out_size, "%s", candidate);
            return true;
        }
    }
    return false;
}

// Creates a new, uniquely-named kit folder in the lowest bank of type b
// with space and returns its kit_ref ("KITS1/name"). False (error set)
// if every bank is full or the folder can't be created.
bool CreateKitFolder(SampleBank b, const char* base_name, char* out_ref, size_t out_ref_size,
                     int prefer_bank = 0)
{
    int n = FindSampleBankWithSpace(b, prefer_bank);
    if(n < 0)
        return false;
    char bank_folder[16], bank_path[24];
    SampleBankFolder(b, n, bank_folder, sizeof(bank_folder));
    snprintf(bank_path, sizeof(bank_path), "%s/%s", kSampleSynthFolder, bank_folder);
    char kit_folder[kMaxSampleSynthKitNameLen + 1];
    if(!MakeUniqueKitFolderName(bank_path, base_name, kit_folder, sizeof(kit_folder)))
    {
        SetError("kitname", FR_EXIST);
        return false;
    }
    snprintf(out_ref, out_ref_size, "%s/%s", bank_folder, kit_folder);
    char dir[64];
    SampleSynthKitDir(out_ref, dir, sizeof(dir));
    FRESULT fr = f_mkdir(dir);
    if(fr != FR_OK)
    {
        SetError("mkdir", fr);
        return false;
    }
    return true;
}
} // namespace

// One-time conversion, run on the first Sounds/Multi bank listing after a
// mount: every old ".snd" multi-sample (a manifest in a SOUNDSn bank whose
// zone WAVs lived in SAMPLES/ZONES/<name>/) becomes a MULTISMPn folder of
// its own, its zone WAVs moved in -- renamed "<name> <note>.wav" where
// their own name doesn't already state the zone's root note -- and the
// manifest deleted. SMPVO User presets pointing at it are repointed. Only
// does real work once; afterwards there's no .snd left to find.
void MigrateSndSoundsToMulti()
{
    static const char* const kNoteNames[12]
        = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    static uint8_t numbers[kMaxSampleBanks];
    static char    snds[8][kMaxSampleSynthWavNameLen + 1];
    int            nb = ListSampleBanks(SampleBank::Sounds, numbers, kMaxSampleBanks);
    for(int bi = 0; bi < nb; bi++)
    {
        char bank[16], bank_path[24];
        SampleBankFolder(SampleBank::Sounds, numbers[bi], bank, sizeof(bank));
        snprintf(bank_path, sizeof(bank_path), "%s/%s", kSampleSynthFolder, bank);
        // Collect first, convert after -- converting changes the folder.
        static DIR     dir; // see the DTCMRAM/DMA comment on Save() above
        static FILINFO fno;
        int            count = 0;
        if(f_opendir(&dir, bank_path) != FR_OK)
            continue;
        while(count < 8 && f_readdir(&dir, &fno) == FR_OK && fno.fname[0] != 0)
        {
            size_t len = strlen(fno.fname);
            if(fno.fname[0] != '.' && !(fno.fattrib & AM_DIR) && len > 4
               && len <= kMaxSampleSynthWavNameLen && strcasecmp(fno.fname + len - 4, ".snd") == 0)
                snprintf(snds[count++], sizeof(snds[0]), "%s", fno.fname);
        }
        f_closedir(&dir);

        for(int si = 0; si < count; si++)
        {
            static SampleSynthKitSlot slots[kMaxSampleSynthSlots];
            if(!LoadSampleSynthSound(snds[si], slots, bank))
                continue;
            char base[kMaxSampleSynthWavNameLen + 1];
            snprintf(base, sizeof(base), "%.*s", (int)(strlen(snds[si]) - 4), snds[si]);
            char ref[kMaxSampleSynthKitRefLen];
            if(!CreateKitFolder(SampleBank::Multi, base, ref, sizeof(ref)))
                return; // card full or failing -- try again next mount
            char dir_path[64];
            SampleSynthKitDir(ref, dir_path, sizeof(dir_path));
            char zones_dir[96] = {};
            for(int i = 0; i < kMaxSampleSynthSlots; i++)
            {
                const char* zone = slots[i].filename; // relative to SAMPLES/
                if(zone[0] == '\0')
                    continue;
                const char* slash = strrchr(zone, '/');
                const char* zname = slash ? slash + 1 : zone;
                if(slash && zones_dir[0] == '\0')
                    snprintf(zones_dir, sizeof(zones_dir), "%s/%.*s", kSampleSynthFolder,
                             (int)(slash - zone), zone);
                char    dst_name[kMaxSampleSynthWavNameLen + 1];
                uint8_t note = 0;
                if(ParseNoteNameFromFilename(zname, &note) && note == slots[i].root_note)
                    snprintf(dst_name, sizeof(dst_name), "%s", zname);
                else
                    snprintf(dst_name, sizeof(dst_name), "%.40s %s%d.wav", base,
                             kNoteNames[slots[i].root_note % 12], slots[i].root_note / 12 - 1);
                char src[112], dst[112];
                snprintf(src, sizeof(src), "%s/%s", kSampleSynthFolder, zone);
                snprintf(dst, sizeof(dst), "%s/%s", dir_path, dst_name);
                f_rename(src, dst); // a zone already gone is just skipped
            }
            char snd_path[96];
            snprintf(snd_path, sizeof(snd_path), "%s/%s", bank_path, snds[si]);
            f_unlink(snd_path);
            // Only ever a ZONES/<name> folder -- a zone kept anywhere else
            // shares its folder with unrelated files, so that's left alone.
            char zones_prefix[24];
            snprintf(zones_prefix, sizeof(zones_prefix), "%s/ZONES/", kSampleSynthFolder);
            if(strncmp(zones_dir, zones_prefix, strlen(zones_prefix)) == 0)
                DeleteFolderAndFiles(zones_dir); // only leftovers (sidecars) remain

            // Repoint SMPVO User presets at the new folder.
            const char* rslash = strchr(ref, '/');
            static int  user_slots[kMaxSampleSynthVoiceUserPresets];
            int         nu = ListSampleSynthVoiceUserPresets(user_slots, kMaxSampleSynthVoiceUserPresets);
            for(int u = 0; u < nu && rslash; u++)
            {
                static SampleSynthVoiceUserPreset p;
                if(!LoadSampleSynthVoiceUserPreset(user_slots[u], &p)
                   || strcmp(p.category, bank) != 0 || strcmp(p.filename, snds[si]) != 0)
                    continue;
                snprintf(p.category, sizeof(p.category), "%.*s", (int)(rslash - ref), ref);
                snprintf(p.filename, sizeof(p.filename), "%s", rslash + 1);
                SaveSampleSynthVoiceUserPreset(user_slots[u], p);
            }
        }
    }
    char zones_root[24];
    snprintf(zones_root, sizeof(zones_root), "%s/ZONES", kSampleSynthFolder);
    f_unlink(zones_root); // only succeeds once it's empty
}

bool DeleteSampleSound(const char* bank_folder, const char* name)
{
    if(!card_ready || !bank_folder || !name || name[0] == '\0')
        return false;
    char path[96];
    snprintf(path, sizeof(path), "%s/%s/%s", kSampleSynthFolder, bank_folder, name);
    return DeleteFileGeneric(path);
}

bool DuplicateSampleSound(const char* bank_folder, const char* name, char* out_name,
                          size_t out_name_size, ProgressFn on_progress)
{
    if(!out_name || out_name_size == 0)
        return false;
    out_name[0] = '\0';
    if(!card_ready || !bank_folder || !name || name[0] == '\0')
        return false;
    char src[96];
    snprintf(src, sizeof(src), "%s/%s/%s", kSampleSynthFolder, bank_folder, name);
    const char* dot = strrchr(name, '.');
    size_t      blen = dot ? (size_t)(dot - name) : strlen(name);
    for(int k = 2; k <= 99; k++)
    {
        char cand[kMaxSampleSynthWavNameLen + 1];
        snprintf(cand, sizeof(cand), "%.*s %d%s", (int)blen, name, k, dot ? dot : "");
        if(strlen(cand) > kMaxSampleSynthWavNameLen)
            break; // would be skipped by every listing -- give up rather than hide it
        char    dst[96];
        FILINFO fno;
        snprintf(dst, sizeof(dst), "%s/%s/%s", kSampleSynthFolder, bank_folder, cand);
        if(f_stat(dst, &fno) == FR_OK)
            continue;
        if(!CopyFileChunked(src, dst, on_progress))
            return false;
        snprintf(out_name, out_name_size, "%s", cand);
        return true;
    }
    SetError("dupname", FR_OK);
    return false;
}

bool DeleteSampleSynthKit(const char* kit_ref)
{
    if(!card_ready || !kit_ref || kit_ref[0] == '\0')
        return false;
    char dir[64];
    SampleSynthKitDir(kit_ref, dir, sizeof(dir));
    return DeleteFolderAndFiles(dir);
}

bool DuplicateSampleSynthKit(const char* kit_ref, char* out_new_ref, size_t out_new_ref_size,
                              ProgressFn on_progress)
{
    if(!out_new_ref || out_new_ref_size == 0)
        return false;
    out_new_ref[0] = '\0';
    if(!card_ready || !kit_ref || kit_ref[0] == '\0')
        return false;

    char src_dir[64];
    SampleSynthKitDir(kit_ref, src_dir, sizeof(src_dir));
    static DIR     dir; // see the DTCMRAM/DMA comment on Save() above
    static FILINFO fno;
    static char    names[kMaxSampleSynthSlots + 8][kMaxSampleSynthWavNameLen + 1];
    if(f_opendir(&dir, src_dir) != FR_OK)
    {
        SetError("dupsrc", FR_NO_PATH);
        return false;
    }
    int count = 0;
    while(count < (int)(sizeof(names) / sizeof(names[0])) && f_readdir(&dir, &fno) == FR_OK
          && fno.fname[0] != 0)
    {
        if(!(fno.fattrib & AM_DIR) && fno.fname[0] != '.')
            snprintf(names[count++], sizeof(names[0]), "%s", fno.fname);
    }
    f_closedir(&dir);

    const char* slash = strrchr(kit_ref, '/');
    const char* base  = slash ? slash + 1 : kit_ref;
    char        new_ref[kMaxSampleSynthKitRefLen];
    // Copy into the same bank if it has room (see FindSampleBankWithSpace()).
    SampleBank src_type = SampleSynthKitBank(kit_ref);
    char       src_bank[16];
    snprintf(src_bank, sizeof(src_bank), "%.*s", (int)(slash ? slash - kit_ref : 0), kit_ref);
    int prefer = ParseSampleBankNumber(src_bank, SampleBankPrefix(src_type));
    if(!CreateKitFolder(src_type, base, new_ref, sizeof(new_ref), prefer))
        return false;
    char dst_dir[64];
    SampleSynthKitDir(new_ref, dst_dir, sizeof(dst_dir));

    for(int i = 0; i < count; i++)
    {
        char src[128], dst[128];
        snprintf(src, sizeof(src), "%s/%s", src_dir, names[i]);
        snprintf(dst, sizeof(dst), "%s/%s", dst_dir, names[i]);
        if(!CopyFileChunked(src, dst, nullptr))
        {
            DeleteFolderAndFiles(dst_dir); // don't leave half a kit behind
            return false;
        }
        if(on_progress)
            on_progress((float)(i + 1) / (float)count);
    }
    snprintf(out_new_ref, out_new_ref_size, "%s", new_ref);
    return true;
}

namespace
{
// f_mkdir()+f_rename() -- same two-call idiom SaveSampleSynthCapture()
// already uses for a folder that might not exist yet.
// on_progress, when given, hears 0..1 as the samples go out -- every 32
// chunks (64K frames), so the bar moves without an OLED redraw per chunk.
bool WriteSliceWav(const char* path, const float* buf_l, const float* buf_r, size_t len,
                   ProgressFn on_progress = nullptr)
{
    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, path, FA_CREATE_ALWAYS | FA_WRITE);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }
    const uint32_t data_size = (uint32_t)len * 2 * (uint32_t)sizeof(int16_t);
    static WavHeader hdr;
    memcpy(hdr.riff, "RIFF", 4);
    hdr.riff_size = 36 + data_size;
    memcpy(hdr.wave, "WAVE", 4);
    memcpy(hdr.fmt, "fmt ", 4);
    hdr.fmt_size        = 16;
    hdr.audio_format    = 1;
    hdr.num_channels    = 2;
    hdr.sample_rate     = 48000;
    hdr.bits_per_sample = 16;
    hdr.block_align     = (uint16_t)(hdr.num_channels * (hdr.bits_per_sample / 8));
    hdr.byte_rate       = hdr.sample_rate * hdr.block_align;
    memcpy(hdr.data, "data", 4);
    hdr.data_size = data_size;

    UINT bw;
    fr      = f_write(&file, &hdr, sizeof(hdr), &bw);
    bool ok = fr == FR_OK && bw == sizeof(hdr);
    if(!ok)
        SetError("hdr", fr);

    constexpr size_t kWriteChunkFrames = 2048;
    static int16_t   pcm_chunk[kWriteChunkFrames * 2] DSY_SDRAM_BSS;
    size_t           written_frames = 0;
    while(ok && written_frames < len)
    {
        size_t n = len - written_frames;
        if(n > kWriteChunkFrames)
            n = kWriteChunkFrames;
        for(size_t i = 0; i < n; i++)
        {
            float l = Clampf(buf_l[written_frames + i], -1.f, 1.f);
            float r = Clampf(buf_r[written_frames + i], -1.f, 1.f);
            pcm_chunk[2 * i]     = (int16_t)(l * 32767.f);
            pcm_chunk[2 * i + 1] = (int16_t)(r * 32767.f);
        }
        UINT bytes = (UINT)(n * 2 * sizeof(int16_t));
        fr         = f_write(&file, pcm_chunk, bytes, &bw);
        ok         = fr == FR_OK && bw == bytes;
        if(!ok)
            SetError("data", fr);
        written_frames += n;
        if(on_progress && (written_frames / kWriteChunkFrames) % 32 == 0)
            on_progress((float)written_frames / (float)len);
    }

    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}
} // namespace

namespace
{
// The real op-1 drum encoding: start/end are NOT a fraction of the file's
// own length (that assumption only looked plausible because the first test
// files sat close to the OP-1's 12-second drum-sample ceiling).
// Cross-checked against libop1 (padenot/libop1)'s frame_to_op1_time():
// op1_time = (0x7FFFFFFE / (44100*2*12)) * frame * 2 -- a frame index in a
// FIXED 44100 Hz reference, scaled by a constant independent of the file's
// duration. The multiplier is integer-truncated on purpose: libop1's own
// encoder computes it as int/int, so real files bake that in.
//
// The OP-1 Field's drum kits run to 20 seconds and use the same encoding
// against a 20-second reference instead (multiplier 1217). Its kits are
// stereo; reading one on the 12-second scale put every slice at 60% of
// where it belongs, so each pad started mid-hit (found on the OP-1F
// "labor of love" kits). See Op1DrumRefSeconds().
constexpr double kOp1NativeRateHz = 44100.0;

double Op1TimeToNativeFrame(uint32_t t, int ref_secs)
{
    constexpr int kOp1DrumkitEnd = 0x7FFFFFFE;
    int multiplier = kOp1DrumkitEnd / (int)(kOp1NativeRateHz * 2.0 * ref_secs); // 2028 or 1217
    return (double)t / (double)(multiplier * 2);
}

size_t Op1TimeToBufferFrame(uint32_t t, int ref_secs)
{
    return (size_t)(Op1TimeToNativeFrame(t, ref_secs) * (48000.0 / kOp1NativeRateHz));
}

// 20 for an OP-1 Field kit (stereo), 12 for the original OP-1 (mono) --
// unless the 20-second reading would put the last slice past the end of
// the file, which a real Field kit never does, so it can't misread a
// stereo kit that does use the 12-second scale.
int Op1DrumRefSeconds(const Op1AifInfo& info)
{
    if(info.channels != 2)
        return 12;
    uint32_t last_end = 0;
    for(int i = 0; i < kMaxSampleSynthSlots; i++)
        if(info.end[i] > info.start[i] && info.end[i] > last_end)
            last_end = info.end[i];
    return Op1TimeToNativeFrame(last_end, 20) <= (double)info.frames * 1.02 ? 20 : 12;
}

// Where each real slice sits in a total_len-frame (48 kHz) buffer -- the
// whole file as one slice when it has no op-1 drum data. Returns the count.
int Op1DrumSlices(const Op1AifInfo& info, bool has_slices, size_t total_len, size_t* slice_start,
                  size_t* slice_len)
{
    if(!has_slices)
    {
        slice_start[0] = 0;
        slice_len[0]   = total_len;
        return 1;
    }
    const int ref_secs    = Op1DrumRefSeconds(info);
    int       real_slices = 0;
    for(int i = 0; i < kMaxSampleSynthSlots; i++)
    {
        // A slot is padding -- not a real slice -- when its (start,end)
        // pair repeats ANY earlier slot: the first occurrence is real,
        // every repeat is filler. Not just the slot right before it --
        // arcade.aif (op1fun) puts the same region in slots 12 and 20,
        // then pads 21-23 with it, which the old "repeats the previous
        // slot" check imported as a 20th, duplicate pad (the kit has 19).
        bool is_padding = false;
        for(int k = 0; k < i && !is_padding; k++)
            is_padding = info.start[i] == info.start[k] && info.end[i] == info.end[k];
        if(is_padding || info.end[i] <= info.start[i])
            continue;
        size_t start = Op1TimeToBufferFrame(info.start[i], ref_secs);
        size_t end   = Op1TimeToBufferFrame(info.end[i], ref_secs);
        if(end > total_len)
            end = total_len;
        if(end <= start)
            continue;
        slice_start[real_slices] = start;
        slice_len[real_slices]   = end - start;
        real_slices++;
    }
    return real_slices;
}

} // namespace

void EnsureDrumImportFolders()
{
    if(!card_ready)
        return;
    f_mkdir(kSampleDrumImportFolder); // harmless if it already exists
    f_mkdir(kSampleKitImportFolder);
    f_mkdir(kSampleBreakImportFolder);
    // Each has its own Done/ -- see MoveToImportDoneFolder().
    f_mkdir("DRUM PACK IMPORT/KITS/Done");
    f_mkdir("DRUM PACK IMPORT/BREAKS/Done");
}

bool ImportAifDrumPack(const char* filename, const char* folder, bool is_break,
                        float* scratch_l, float* scratch_r, size_t scratch_capacity,
                        char* out_status, size_t out_status_size, ProgressFn progress_cb)
{
    if(!filename || !folder || !scratch_l || !scratch_r || !out_status)
        return false;

    char path[112];
    snprintf(path, sizeof(path), "%s/%s", folder, filename);

    // No op-1 drum data (a plain recording, or a sampler patch dropped in
    // here) isn't a reason to refuse it any more -- it imports as a
    // single whole-file slice and is classified by length like any pack.
    Op1AifInfo info;
    bool       has_slices
        = ReadOp1AifInfo(path, &info) && info.have_op1 && strcmp(info.type, "drum") == 0;

    size_t total_len = 0;
    if(!ImportAif(filename, scratch_l, scratch_r, scratch_capacity, &total_len, folder)
       || total_len == 0)
    {
        snprintf(out_status, out_status_size, "Fail:%s", GetLastError());
        return false;
    }

    // Base key span -- 24 consecutive chromatic keys, centered on the
    // keyboard (C2..B3), same "pick any reasonable consecutive range"
    // reasoning as every other fixed-mapping choice in this project;
    // there's no physical OP-1 pad layout to match since this plays
    // back through SampleSynth's own voices, not real hardware pads.
    constexpr uint8_t kBaseKey = 36; // C2
    SampleSynth::SampleSynthPresetData params; // engine defaults -- no OP-1 ADSR/FX import, see this file's own commit history
    // A Break's pads are sequential slices of ONE continuous recording
    // (confirmed against real op1fun break packs), not independent
    // sounds -- see SampleSynthPresetData::mono_choke's own comment for
    // why that makes them mutually exclusive by default. A Kit's pads are
    // separate hits that should ring over each other, so it stays poly.
    // Either can be changed per kit afterward (SampleSynth's Setup page).
    params.mono_choke = is_break;
    // Pass 1: where each real slice sits in the decoded buffer.
    size_t slice_start[kMaxSampleSynthSlots], slice_len[kMaxSampleSynthSlots];
    int    real_slices = Op1DrumSlices(info, has_slices, total_len, slice_start, slice_len);
    if(real_slices == 0)
    {
        snprintf(out_status, out_status_size, "No real slices");
        return false;
    }

    // Kit name = pack filename without ".aif", stripped BEFORE truncating
    // so a long name can't lose the extension but keep its dot, then
    // trailing spaces/dots dropped (FAT silently strips those from a
    // folder name, which would leave kit_ref not matching the folder).
    char kit_name[kMaxSampleSynthWavNameLen + 1];
    snprintf(kit_name, sizeof(kit_name), "%s", filename);
    StripAifExtension(kit_name);
    size_t nlen;
    kit_name[kMaxSampleSynthKitNameLen] = '\0';
    for(nlen = strlen(kit_name); nlen > 0 && (kit_name[nlen - 1] == ' ' || kit_name[nlen - 1] == '.');
        nlen--)
        kit_name[nlen - 1] = '\0';
    if(kit_name[0] == '\0')
        snprintf(kit_name, sizeof(kit_name), "Kit");

    char kit_ref[kMaxSampleSynthKitRefLen];
    if(!CreateKitFolder(is_break ? SampleBank::Breaks : SampleBank::Kits, kit_name, kit_ref,
                        sizeof(kit_ref)))
    {
        snprintf(out_status, out_status_size, "Fail:%s", GetLastError());
        return false;
    }
    char kit_dir[64];
    SampleSynthKitDir(kit_ref, kit_dir, sizeof(kit_dir));

    // Pass 2: write each slice as 01.wav, 02.wav, ... inside the kit's
    // own folder -- slot filenames are relative to it.
    SampleSynthKitSlot slots[kMaxSampleSynthSlots];
    int written = 0;
    for(int i = 0; i < real_slices; i++)
    {
        if(progress_cb)
            progress_cb((float)(i + 1) / (float)real_slices);
        char slice_name[16];
        snprintf(slice_name, sizeof(slice_name), "%02d.wav", written + 1);
        char slice_path[96];
        snprintf(slice_path, sizeof(slice_path), "%s/%s", kit_dir, slice_name);
        // SD writes occasionally fail transiently (seen on real hardware:
        // one slice of a 16-slice pack missing, every later pad shifted
        // down a key). Retry a few times; if it still won't write, fail
        // the whole pack rather than save one with a hole in it -- the
        // folder is removed below and the source file stays put for
        // Import to retry.
        bool slice_ok = false;
        for(int attempt = 0; attempt < 3 && !slice_ok; attempt++)
            slice_ok = WriteSliceWav(slice_path, scratch_l + slice_start[i],
                                     scratch_r + slice_start[i], slice_len[i]);
        if(!slice_ok)
        {
            snprintf(out_status, out_status_size, "Fail:%s", GetLastError());
            DeleteFolderAndFiles(kit_dir);
            return false;
        }
        snprintf(slots[written].filename, sizeof(slots[written].filename), "%s", slice_name);
        slots[written].chromatic = false;
        slots[written].low_note  = (uint8_t)(kBaseKey + written);
        slots[written].high_note = (uint8_t)(kBaseKey + written);
        slots[written].root_note = (uint8_t)(kBaseKey + written);
        slots[written].volume01  = 0.8f;
        written++;
    }
    for(int i = written; i < kMaxSampleSynthSlots; i++)
        slots[i] = SampleSynthKitSlot{};

    if(written == 0 || !SaveSampleSynthKit(kit_ref, kit_name, params, slots))
    {
        snprintf(out_status, out_status_size, "Fail:%s", GetLastError());
        DeleteFolderAndFiles(kit_dir); // don't leave a half-written kit behind
        return false;
    }
    snprintf(out_status, out_status_size, "%s %s (%d)", is_break ? "Break" : "Kit", kit_name,
             written);
    return true;
}

bool ImportAifSamplerPack(const char* filename, const char* folder, float* scratch_l,
                           float* scratch_r, size_t scratch_capacity, char* out_status,
                           size_t out_status_size, ProgressFn progress_cb)
{
    if(!filename || !folder || !scratch_l || !scratch_r || !out_status)
        return false;

    char path[112];
    snprintf(path, sizeof(path), "%s/%s", folder, filename);

    Op1AifInfo info;
    bool has_info = ReadOp1AifInfo(path, &info);
    if(has_info && info.have_op1 && strcmp(info.type, "drum") == 0)
    {
        snprintf(out_status, out_status_size, "Drum pack, not a Sound");
        return false;
    }
    if(has_info && info.have_op1 && strcmp(info.type, "sampler") != 0)
    {
        snprintf(out_status, out_status_size, "Unsupported type");
        return false;
    }

    size_t total_len = 0;
    if(!ImportAif(filename, scratch_l, scratch_r, scratch_capacity, &total_len, folder)
       || total_len == 0)
    {
        snprintf(out_status, out_status_size, "Fail:%s", GetLastError());
        return false;
    }

    uint8_t root_note = 60; // C4 default
    if(has_info && info.have_op1 && info.base_freq > 0.f)
    {
        float note_f = 69.f + 12.f * log2f(info.base_freq / 440.f);
        int   note_i = (int)(note_f + 0.5f);
        if(note_i >= 0 && note_i <= 127)
            root_note = (uint8_t)note_i;
    }
    else
    {
        // No op-1 chunk at all -- a plain recording someone included in
        // the pack. Honor a note name already in the source filename
        // (e.g. "SKOGSFIOL C4.aif") before falling back to C4.
        ParseNoteNameFromFilename(filename, &root_note);
    }

    char base_name[kMaxSampleSynthWavNameLen + 1];
    snprintf(base_name, sizeof(base_name), "%s", filename);
    StripAifExtension(base_name);
    // Bake the real note into the output filename, same convention
    // ParseNoteNameFromFilename() already reads back at load time (see
    // Ui::LoadSampleSynthFileIntoEngine()'s own plain-.wav branch) --
    // no new runtime loading code needed for this to play at the right
    // pitch later.
    static const char* const kNoteNames[12]
        = {"C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"};
    int octave    = root_note / 12 - 1;
    int note_idx  = root_note % 12;
    char out_name[kMaxSampleSynthWavNameLen + 1];
    snprintf(out_name, sizeof(out_name), "%s %s%d.wav", base_name, kNoteNames[note_idx], octave);

    int bank = FindSampleBankWithSpace(SampleBank::Sounds);
    if(bank < 0)
    {
        snprintf(out_status, out_status_size, "Fail:%s", GetLastError());
        return false;
    }
    char bank_folder[16];
    SampleBankFolder(SampleBank::Sounds, bank, bank_folder, sizeof(bank_folder));
    char dest_dir[48];
    snprintf(dest_dir, sizeof(dest_dir), "%s/%s", kSampleSynthFolder, bank_folder);
    char dest_path[112];
    snprintf(dest_path, sizeof(dest_path), "%s/%s", dest_dir, out_name);

    bool write_ok = false;
    for(int attempt = 0; attempt < 3 && !write_ok; attempt++) // see ImportAifDrumPack()'s own retry
        write_ok = WriteSliceWav(dest_path, scratch_l, scratch_r, total_len, progress_cb);
    if(!write_ok)
    {
        f_unlink(dest_path); // no half-written Sound left behind
        snprintf(out_status, out_status_size, "Fail:%s", GetLastError());
        return false;
    }
    snprintf(out_status, out_status_size, "%s", out_name);
    return true;
}

bool MoveToImportDoneFolder(const char* folder, const char* filename)
{
    if(!card_ready || !folder || !filename)
        return false;
    char done_dir[48];
    snprintf(done_dir, sizeof(done_dir), "%s/Done", folder); // longest: "DRUM PACK IMPORT/BREAKS/Done"
    f_mkdir(done_dir); // harmless if it already exists
    char src[112], dst[112];
    snprintf(src, sizeof(src), "%s/%s", folder, filename);
    snprintf(dst, sizeof(dst), "%s/%s", done_dir, filename);
    FRESULT fr = f_rename(src, dst);
    // The same name already in Done/ (a file imported again) -- keep both
    // as "name (2).ext", "name (3).ext", ... rather than leave this one
    // waiting, where every later Import would bring it in again.
    const char* dot = strrchr(filename, '.');
    int         base_len = dot ? (int)(dot - filename) : (int)strlen(filename);
    for(int n = 2; fr == FR_EXIST && n < 100; n++)
    {
        snprintf(dst, sizeof(dst), "%s/%.*s (%d)%s", done_dir, base_len, filename, n,
                  dot ? dot : "");
        fr = f_rename(src, dst);
    }
    return fr == FR_OK;
}

// One decoded frame into whichever output ImportWav()/ImportWav16() was
// given -- float, or 16-bit (clamped; the sampler arenas store this).
struct WavSink
{
    float*   fl = nullptr;
    float*   fr = nullptr;
    int16_t* il = nullptr;
    int16_t* ir = nullptr;

    static int16_t ToPcm(float v)
    {
        v = v > 1.f ? 1.f : (v < -1.f ? -1.f : v);
        return (int16_t)lrintf(v * 32767.f);
    }
    void Put(size_t i, float l, float r)
    {
        if(il)
        {
            il[i] = ToPcm(l);
            ir[i] = ToPcm(r);
        }
        else
        {
            fl[i] = l;
            fr[i] = r;
        }
    }
    float Peak(size_t n) const
    {
        float peak = 0.f;
        for(size_t i = 0; i < n; i++)
        {
            float a = il ? fabsf((float)il[i] * (1.f / 32767.f)) : fabsf(fl[i]);
            float b = il ? fabsf((float)ir[i] * (1.f / 32767.f)) : fabsf(fr[i]);
            if(a > peak)
                peak = a;
            if(b > peak)
                peak = b;
        }
        return peak;
    }
    void Scale(size_t n, float scale)
    {
        for(size_t i = 0; i < n; i++)
        {
            if(il)
            {
                il[i] = (int16_t)lrintf((float)il[i] * scale);
                ir[i] = (int16_t)lrintf((float)ir[i] * scale);
            }
            else
            {
                fl[i] *= scale;
                fr[i] *= scale;
            }
        }
    }
};

static bool ImportWavImpl(const char* filename, WavSink out, size_t audio_capacity,
                          size_t* out_len, ProgressFn on_progress, const char* folder);

bool ImportWav(const char* filename, float* out_l, float* out_r, size_t audio_capacity,
               size_t* out_len, ProgressFn on_progress, const char* folder)
{
    if(!out_l || !out_r)
        return false;
    WavSink sink;
    sink.fl = out_l;
    sink.fr = out_r;
    return ImportWavImpl(filename, sink, audio_capacity, out_len, on_progress, folder);
}

bool ImportWav16(const char* filename, int16_t* out_l, int16_t* out_r, size_t audio_capacity,
                 size_t* out_len, ProgressFn on_progress, const char* folder)
{
    if(!out_l || !out_r)
        return false;
    WavSink sink;
    sink.il = out_l;
    sink.ir = out_r;
    return ImportWavImpl(filename, sink, audio_capacity, out_len, on_progress, folder);
}

static bool ImportWavImpl(const char* filename, WavSink out, size_t audio_capacity,
                          size_t* out_len, ProgressFn on_progress, const char* folder)
{
    if(!card_ready || !filename || !out_len)
        return false;
    *out_len = 0;

    char fname[64];
    snprintf(fname, sizeof(fname), "%s/%s", folder, filename);

    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, fname, FA_READ);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }

    // -- RIFF/WAVE header -------------------------------------------------
    // All of these are `static` (see the DTCMRAM/DMA comment on Save()
    // above) -- f_read() into a plain stack-local here silently fails
    // the DMA transfer (stack lives in DTCMRAM, unreachable by SDMMC's
    // DMA), leaving the "destination" full of stale/garbage stack
    // contents while FRESULT still reports FR_OK -- exactly what was
    // happening here before this fix (a real file always failed the
    // very first magic-byte check with a misleadingly benign "riff:0").
    UINT br;
    static char     riff_id[4], wave_id[4];
    static uint32_t riff_size_unused;
    bool ok = true;
    fr = f_read(&file, riff_id, 4, &br);
    ok = fr == FR_OK && br == 4 && memcmp(riff_id, "RIFF", 4) == 0;
    if(ok)
    {
        fr = f_read(&file, &riff_size_unused, 4, &br);
        ok = fr == FR_OK && br == 4;
    }
    if(ok)
    {
        fr = f_read(&file, wave_id, 4, &br);
        ok = fr == FR_OK && br == 4 && memcmp(wave_id, "WAVE", 4) == 0;
    }
    if(!ok)
    {
        SetError("riff", fr);
        f_close(&file);
        return false;
    }

    // -- Walk chunks until fmt and data are both found -- unlike this
    // firmware's own fixed 44-byte WavHeader (used for ExportWav(), which
    // controls the exact layout it writes), a file from an arbitrary
    // computer/DAW can have extra metadata chunks (LIST/INFO/etc.) or the
    // chunks in a different order, so this walks generically instead of
    // assuming a fixed layout. --------------------------------------------
    bool     have_fmt = false, have_data = false;
    uint16_t audio_format = 0, num_channels = 0, bits_per_sample = 0;
    uint32_t sample_rate = 0, data_size = 0, data_start_offset = 0;
    static char     chunk_id[4]; // static -- see the DTCMRAM/DMA comment above
    static uint32_t chunk_size;
    while(ok && !(have_fmt && have_data))
    {
        fr = f_read(&file, chunk_id, 4, &br);
        if(fr != FR_OK || br != 4)
            break;
        fr = f_read(&file, &chunk_size, 4, &br);
        if(fr != FR_OK || br != 4)
            break;

        if(memcmp(chunk_id, "fmt ", 4) == 0)
        {
            static uint8_t fmt_buf[16]; // static -- see the DTCMRAM/DMA comment above
            if(chunk_size < 16)
            {
                ok = false;
                break;
            }
            fr = f_read(&file, fmt_buf, sizeof(fmt_buf), &br);
            if(fr != FR_OK || br != sizeof(fmt_buf))
            {
                ok = false;
                break;
            }
            memcpy(&audio_format, fmt_buf + 0, 2);
            memcpy(&num_channels, fmt_buf + 2, 2);
            memcpy(&sample_rate, fmt_buf + 4, 4);
            memcpy(&bits_per_sample, fmt_buf + 14, 2);
            uint32_t fmt_read = 16;
            // WAVE_FORMAT_EXTENSIBLE (0xFFFE) -- what many DAWs write for
            // 24-bit or multichannel exports: the real format code is the
            // first 2 bytes of the SubFormat GUID, 8 bytes past cbSize.
            if(audio_format == 0xFFFE && chunk_size >= 26)
            {
                static uint8_t ext_buf[10]; // static -- see the DTCMRAM/DMA comment above
                fr = f_read(&file, ext_buf, sizeof(ext_buf), &br);
                if(fr != FR_OK || br != sizeof(ext_buf))
                {
                    ok = false;
                    break;
                }
                memcpy(&audio_format, ext_buf + 8, 2);
                fmt_read += sizeof(ext_buf);
            }
            // Skip any remaining bytes of an extended fmt chunk (word-
            // aligned, same as every other chunk here).
            uint32_t remaining = chunk_size - fmt_read + (chunk_size & 1);
            if(remaining > 0)
                f_lseek(&file, f_tell(&file) + remaining);
            have_fmt = true;
        }
        else if(memcmp(chunk_id, "data", 4) == 0)
        {
            data_size         = chunk_size;
            data_start_offset = (uint32_t)f_tell(&file);
            have_data         = true;
            // Skipped like any other chunk (unlike an earlier version of
            // this function, which left the file pointer sitting here
            // assuming fmt always comes first) -- data_start_offset is
            // what the streaming loop below actually seeks back to once
            // the walk finishes, so this works whether fmt comes before
            // or after data in the file.
            uint32_t skip = chunk_size + (chunk_size & 1);
            fr             = f_lseek(&file, f_tell(&file) + skip);
            if(fr != FR_OK)
                break;
        }
        else
        {
            uint32_t skip = chunk_size + (chunk_size & 1); // word-aligned
            fr             = f_lseek(&file, f_tell(&file) + skip);
            if(fr != FR_OK)
                break;
        }
    }

    if(!ok || !have_fmt || !have_data)
    {
        SetError("chunks", fr);
        f_close(&file);
        return false;
    }
    // PCM at 16/24/32-bit, or 32-bit IEEE float (audio_format 3 -- what
    // several DAWs/export tools default to) -- widened from 16-bit-only
    // after a real user report: a commercial sample-pack loop (24-bit,
    // otherwise perfectly ordinary stereo/44.1kHz) failed to import with
    // no path to fix it short of re-encoding on a computer first.
    //
    // Sample rate: any of the common real-world WAV rates, not just
    // 48/44.1kHz -- widened per a real user request, using the same
    // exact-ratio Catmull-Rom resampler already proven for 44.1->48kHz
    // (see Resampler44_1to48's own comment), now generalized to any
    // (rate, 48000) pair via Init()'s runtime GCD reduction. Rates above
    // 48kHz (a genuine downsample) get a real anti-aliasing prefilter
    // first -- see kNeedsAntiAlias below -- rates at or below 48kHz are
    // pure upsampling, no aliasing risk, unchanged from before.
    bool format_ok = (audio_format == 1 && (bits_per_sample == 16 || bits_per_sample == 24
                                              || bits_per_sample == 32))
                      || (audio_format == 3 && bits_per_sample == 32);
    // Any rate in range, not just the standard ones -- the resampler
    // reduces any (rate, 48000) pair (e.g. the EP-133's own 46875 Hz).
    bool rate_ok = sample_rate >= 8000 && sample_rate <= 192000;
    if(!format_ok || (num_channels != 1 && num_channels != 2) || !rate_ok)
    {
        // Not a FatFS error -- the file itself is a format this importer
        // doesn't handle (see ImportWav()'s own doc comment for exactly
        // which formats are accepted).
        SetError("format", FR_OK);
        f_close(&file);
        return false;
    }

    // -- Stream-convert the data chunk -------------------------------
    // Seek back to the data payload's own start -- the chunk walk above
    // always skips past it (see the "data" branch's own comment), so
    // this is needed regardless of whether fmt came before or after it.
    fr = f_lseek(&file, data_start_offset);
    if(fr != FR_OK)
    {
        SetError("seek", fr);
        f_close(&file);
        return false;
    }

    // Some tools (streamed/live-bounced exports in particular) never go
    // back and patch the "data" chunk's declared size, leaving it as a
    // placeholder that's larger than what's actually there -- trusting
    // it as-is would read straight past the real audio into whatever
    // bytes happen to follow on disk (another chunk's raw data, or
    // undefined trailing bytes) as if they were more PCM, which plays
    // back as noise/crackle right where the real audio ends rather than
    // a clean stop. Clamp to what the file can actually provide instead.
    uint32_t bytes_left_in_file = (uint32_t)f_size(&file) - data_start_offset;
    if(data_size > bytes_left_in_file)
        data_size = bytes_left_in_file;

    bool   need_resample = sample_rate != 48000;
    static Resampler44_1to48 resampler; // see the DTCMRAM/DMA comment on Save() above
    resampler = Resampler44_1to48{};
    resampler.Init(sample_rate, 48000);

    // Anti-aliasing prefilter -- only engaged for a genuine downsample
    // (source rate above 48kHz: 88.2/96/176.4/192kHz). Rates at or below
    // 48kHz are pure upsampling (unchanged from the original 44.1kHz-
    // only behavior) with no aliasing risk, so this stays a no-op there.
    // Two cascaded TptSvf lowpass stages (same filter class every
    // other engine in this project already uses, just reused here
    // offline) for a real ~24dB/octave rolloff -- a single one-pole
    // stage's gentler ~6dB/octave was judged too weak to meaningfully
    // suppress content above the new 24kHz Nyquist on a real downsample
    // (e.g. 192kHz has up to 96kHz of content to fold down), without
    // going as far as a full windowed-sinc filter (this project's own
    // established "next step up if this still isn't enough" boundary --
    // see Resampler44_1to48's own comment). Cutoff set just under the
    // new Nyquist, not source-rate-dependent, since it only ever runs
    // when downsampling to this same fixed 48kHz output.
    bool kNeedsAntiAlias = sample_rate > 48000;
    static TptSvf aa_l1, aa_r1, aa_l2, aa_r2;
    if(kNeedsAntiAlias)
    {
        aa_l1 = TptSvf{};
        aa_r1 = TptSvf{};
        aa_l2 = TptSvf{};
        aa_r2 = TptSvf{};
        aa_l1.Init((float)sample_rate);
        aa_r1.Init((float)sample_rate);
        aa_l2.Init((float)sample_rate);
        aa_r2.Init((float)sample_rate);
        aa_l1.SetFreq(21000.f);
        aa_r1.SetFreq(21000.f);
        aa_l2.SetFreq(21000.f);
        aa_r2.SetFreq(21000.f);
        aa_l1.SetRes(0.f);
        aa_r1.SetRes(0.f);
        aa_l2.SetRes(0.f);
        aa_r2.SetRes(0.f);
    }

    // Raw bytes, not int16_t -- unlike the 16-bit-only version of this
    // function, the sample width varies by file (2/3/4 bytes), so this
    // reads and decodes generically instead of assuming int16_t layout.
    // Sized for the worst case (stereo, 4 bytes/sample). SDRAM, not
    // plain SRAM -- see the SRAM/SDRAM swap comment on the reverb's
    // own storage in main.cpp for why (freeing room there); this is
    // also a real SD card DMA target already, same as every other
    // SDRAM-placed DMA-target buffer in this project.
    uint8_t* raw_buf = g_decode_raw_buf;
    uint32_t       bytes_per_sample = (uint32_t)bits_per_sample / 8;
    uint32_t       bytes_per_frame  = (uint32_t)num_channels * bytes_per_sample;
    uint32_t       total_frames     = data_size / bytes_per_frame;
    uint32_t       frames_done      = 0;
    size_t         written          = 0;

    while(ok && frames_done < total_frames && written < audio_capacity)
    {
        UINT frames_this_chunk = (UINT)((total_frames - frames_done) < kAudioDecodeChunkSamples
                                             ? (total_frames - frames_done)
                                             : kAudioDecodeChunkSamples);
        UINT bytes_this_chunk  = frames_this_chunk * bytes_per_frame;
        fr = f_read(&file, raw_buf, bytes_this_chunk, &br);
        ok = fr == FR_OK && br == bytes_this_chunk;
        if(!ok)
        {
            SetError("data", fr);
            break;
        }

        // Decodes one little-endian sample starting at byte offset
        // `off` in raw_buf, to a -1..1 float, based on this stream's own
        // (constant for the whole file) audio_format/bits_per_sample.
        // 24-bit has no native integer type, so it's reconstructed by
        // hand: shift the 3 bytes into the TOP 24 bits of a 32-bit int,
        // then arithmetic-shift back down by 8 -- sign-extends and
        // rescales into the same numeric range a native 24-bit type
        // would have, in one step.
        auto decode_sample = [&](UINT off) -> float {
            if(audio_format == 3) // 32-bit IEEE float
            {
                float f;
                memcpy(&f, raw_buf + off, 4);
                return f;
            }
            if(bits_per_sample == 24)
            {
                int32_t v = (int32_t)((uint32_t)raw_buf[off] << 8
                                        | (uint32_t)raw_buf[off + 1] << 16
                                        | (uint32_t)raw_buf[off + 2] << 24);
                return (float)(v >> 8) / 8388608.f; // 2^23
            }
            if(bits_per_sample == 32) // 32-bit PCM int
            {
                int32_t v;
                memcpy(&v, raw_buf + off, 4);
                return (float)v / 2147483648.f; // 2^31
            }
            int16_t v; // 16-bit PCM int
            memcpy(&v, raw_buf + off, 2);
            return (float)v / 32768.f; // 2^15
        };

        for(UINT i = 0; i < frames_this_chunk && written < audio_capacity; i++)
        {
            float l, r;
            if(num_channels == 1)
            {
                l = r = decode_sample(i * bytes_per_sample);
            }
            else
            {
                l = decode_sample(i * bytes_per_frame);
                r = decode_sample(i * bytes_per_frame + bytes_per_sample);
            }

            if(!need_resample)
            {
                out.Put(written, l, r);
                written++;
            }
            else
            {
                if(kNeedsAntiAlias)
                {
                    aa_l1.Process(l);
                    aa_r1.Process(r);
                    aa_l2.Process(aa_l1.Low());
                    aa_r2.Process(aa_r1.Low());
                    l = aa_l2.Low();
                    r = aa_r2.Low();
                }
                float rl[Resampler44_1to48::kMaxEmit], rr[Resampler44_1to48::kMaxEmit];
                int   n = resampler.Push(l, r, rl, rr);
                for(int k = 0; k < n && written < audio_capacity; k++)
                {
                    out.Put(written, rl[k], rr[k]);
                    written++;
                }
            }
        }

        frames_done += frames_this_chunk;
        if(on_progress && total_frames > 0)
            on_progress((float)frames_done / (float)total_frames);
    }

    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK && ok)
        SetError("close", close_res);
    if(ok)
    {
        // Downward-only peak normalization -- a WAV authored/mastered on a
        // computer is often close to 0dBFS, whereas nothing else Grains
        // can capture (Direct Record off the pod's own audio-in, or a
        // loop layer's already-mixed audio) tends to sit anywhere near
        // that hot, so an unscaled import plays back jarringly loud next
        // to those. Only ever scales down (never boosts a quiet file) --
        // this is loudness-matching against the other capture sources,
        // not a general "make everything as loud as possible" normalizer.
        constexpr float kTargetPeak = 0.9f;
        float           peak        = out.Peak(written);
        if(peak > kTargetPeak)
            out.Scale(written, kTargetPeak / peak);
        *out_len = written;
    }
    return ok && close_res == FR_OK;
}

int ListImportSyxFiles(char out_names[][kMaxImportSyxNameLen + 1], int max_out)
{
    if(!card_ready)
        return 0;
    static DIR dir; // see the DTCMRAM/DMA comment on Save() above
    if(f_opendir(&dir, "DEXED IMPORT") != FR_OK)
        return 0; // no DEXED IMPORT/ folder yet -- not an error, just nothing to list

    int            count = 0;
    static FILINFO fno; // see the DTCMRAM/DMA comment on Save() above
    while(count < max_out)
    {
        if(f_readdir(&dir, &fno) != FR_OK || fno.fname[0] == 0)
            break; // error or end of directory
        if(fno.fattrib & AM_DIR)
            continue;
        if(fno.fname[0] == '.' && fno.fname[1] == '_')
            continue; // macOS AppleDouble sidecar file, see ListImportWavFiles()'s own comment
        size_t len = strlen(fno.fname);
        if(len < 4)
            continue; // too short for a ".syx" extension
        char ext[5];
        for(int i = 0; i < 4; i++)
            ext[i] = (char)tolower((unsigned char)fno.fname[len - 4 + i]);
        ext[4] = '\0';
        if(strcmp(ext, ".syx") != 0)
            continue;
        if(len > kMaxImportSyxNameLen)
            continue; // skip, don't truncate -- see this function's doc comment
        snprintf(out_names[count], kMaxImportSyxNameLen + 1, "%s", fno.fname);
        count++;
    }
    f_closedir(&dir);
    return count;
}

namespace
{
// 7-bit DX7 SysEx checksum: sum every data byte mod 128, then negate
// within 7 bits -- the same algorithm the spec defines for both the
// Single Voice and 32-Voice Bulk dump formats.
uint8_t Dx7SysexChecksum(const uint8_t* data, size_t len)
{
    uint8_t sum = 0;
    for(size_t i = 0; i < len; i++)
        sum = (uint8_t)((sum + data[i]) & 0x7F);
    return (uint8_t)((0x80 - sum) & 0x7F);
}
} // namespace

bool ImportDexedSyx(const char*                  filename,
                    DexedSynth::DexedPresetData out_presets[kMaxSyxBulkVoices],
                    int*                         out_count)
{
    if(!out_count)
        return false;
    *out_count = 0;
    if(!card_ready || !filename || !out_presets)
    {
        // Real bug fixed here: this early guard used to return false
        // WITHOUT ever calling SetError()/ClearError() -- if a PRIOR
        // call had left a stale message in last_error, this path would
        // silently keep showing that same old message forever, making a
        // genuinely-fixed problem look like it was still happening.
        snprintf(last_error, sizeof(last_error), "badcall");
        return false;
    }

    char fname[64];
    ImportSyxFilename(filename, fname, sizeof(fname));

    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, fname, FA_READ);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }

    // 32-voice bulk (4104 bytes) is the largest real shape read here --
    // static, see the DTCMRAM/DMA comment on Save() above (f_read() into
    // a plain stack-local silently fails the DMA transfer on this
    // target, leaving garbage behind while still reporting FR_OK).
    constexpr UINT kMaxSyxFileBytes = 6 + kMaxSyxBulkVoices * 128 + 2;
    static uint8_t buf[kMaxSyxFileBytes];

    // Real bug, confirmed on hardware (a byte-perfect file on the card,
    // verified independently on a computer, still had its own leading
    // byte come back missing -- everything after it shifted down by
    // one): a single large (whole-sector-multiple OR mixed) f_read()
    // starting at file offset 0 comes back corrupted on this hardware,
    // while an isolated 1-byte probe read at the same offset came back
    // correct every time. Splitting into "one sector-aligned call, one
    // small remainder call" (an earlier attempt) did NOT fix it either
    // -- confirmed on real hardware -- meaning the trigger is a large
    // direct-to-caller-buffer transfer specifically, not how it's split.
    // So this sidesteps that code path entirely: read the whole file in
    // small chunks (well under the SD card's own 512-byte sector size),
    // the same shape as the proven-working probe read, every single
    // time -- slower than one big transfer, but this is a one-off
    // preset import, not a hot path, so it doesn't matter.
    constexpr UINT kReadChunk = 128;
    UINT           br         = 0;
    while(br < sizeof(buf))
    {
        UINT want = sizeof(buf) - br;
        if(want > kReadChunk)
            want = kReadChunk;
        UINT got = 0;
        fr        = f_read(&file, buf + br, want, &got);
        if(fr != FR_OK)
            break;
        br += got;
        if(got < want)
            break; // hit EOF
    }
    f_close(&file);
    if(fr != FR_OK)
    {
        SetError("read", fr);
        return false;
    }
    // -- Frame validation: F0 43 0S ff bb bb <data...> cs F7 -- see this
    // function's own doc comment in performance_store.h for the two
    // recognized ff/bb-bb shapes (single voice / 32-voice bulk). Nothing
    // past this point is trusted until the length AND checksum both
    // check out.
    if(br < 8 || buf[0] != 0xF0 || buf[1] != 0x43)
    {
        // Rich diagnostic, kept short enough to fully fit on the 128px
        // display -- if chunked reading (above) still doesn't fix this,
        // seeing the actual bytes narrows it further than a bare name.
        snprintf(last_error, sizeof(last_error), "h%02X%02X n%u", buf[0], buf[1], (unsigned)br);
        return false;
    }
    uint8_t format     = buf[3];
    int     byte_count = ((int)buf[4] << 7) | buf[5];
    size_t  total_len  = 6 + (size_t)byte_count + 2; // header + data + checksum + F7

    if(byte_count < 0 || total_len != (size_t)br || buf[total_len - 1] != 0xF7)
    {
        snprintf(last_error, sizeof(last_error), "len%d/%u f%02X", byte_count, (unsigned)br,
                  format);
        return false;
    }

    const uint8_t* data     = buf + 6;
    uint8_t        checksum = buf[6 + byte_count];
    if(Dx7SysexChecksum(data, (size_t)byte_count) != checksum)
    {
        SetError("syxcs", FR_INVALID_PARAMETER);
        return false;
    }

    if(format == 0x00 && byte_count == 155)
    {
        // Single Voice Dump -- already this project's own unpacked
        // patch_[] layout byte-for-byte (see this function's doc
        // comment), no DexedSysex::UnpackVoice() step needed.
        DexedSynth::DexedPresetData p;
        memcpy(p.patch, data, 155);
        p.patch[155]   = 0;
        out_presets[0] = p;
        *out_count     = 1;
        return true;
    }
    else if(format == 0x09 && byte_count == kMaxSyxBulkVoices * 128)
    {
        for(int v = 0; v < kMaxSyxBulkVoices; v++)
        {
            DexedSynth::DexedPresetData p;
            DexedSysex::UnpackVoice(data + v * 128, p.patch);
            out_presets[v] = p;
        }
        *out_count = kMaxSyxBulkVoices;
        return true;
    }

    SetError("syxfmt", FR_INVALID_PARAMETER);
    return false;
}

namespace
{
// Own subfolder + numbering, same probe-based shape every other
// numbered slot in this file uses (see DexedPresetFilename() etc.) --
// one file per completed SysEx import, not one shared/appended
// manifest, so a single import's own folder record can be found,
// backed up, or manually removed independently of every other one.
void DexedImportFolderFilename(int slot, char* out, size_t out_size)
{
    snprintf(out, out_size, "DEXED/IMPORTS/IMP%03d.DAT", slot);
}

// One-time compatibility step: an earlier version of this feature kept
// every import folder appended in a single shared "DEXED/IMPORTS.DAT"
// file instead of one file per import. If that file still exists,
// split its records out into the new per-file scheme (so an import
// made under the old scheme keeps its own folder instead of silently
// falling back into the plain User list) and remove it -- this only
// ever does real work once; every subsequent boot finds nothing there
// and returns immediately.
void MigrateOldDexedImportManifest()
{
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    if(f_open(&file, "DEXED/IMPORTS.DAT", FA_READ) != FR_OK)
        return; // nothing to migrate -- not an error

    f_mkdir("DEXED/IMPORTS");
    for(;;)
    {
        DexedImportFolder rec;
        UINT              br = 0;
        if(f_read(&file, &rec, sizeof(rec), &br) != FR_OK || br != sizeof(rec))
            break;
        for(int slot = 1; slot <= kMaxDexedImportFolders; slot++)
        {
            char fname[40];
            DexedImportFolderFilename(slot, fname, sizeof(fname));
            FILINFO fno;
            if(f_stat(fname, &fno) == FR_OK)
                continue; // already taken, try the next slot
            static FIL out_file; // see the DTCMRAM/DMA comment on Save() above
            if(f_open(&out_file, fname, FA_CREATE_ALWAYS | FA_WRITE) == FR_OK)
            {
                UINT bw = 0;
                f_write(&out_file, &rec, sizeof(rec), &bw);
                f_close(&out_file);
            }
            break;
        }
    }
    f_close(&file);
    f_unlink("DEXED/IMPORTS.DAT"); // done -- never migrate again
}
} // namespace

bool SaveDexedImportFolder(const char* name, int first_slot, int last_slot)
{
    if(!card_ready || !name)
        return false;
    ClearError();
    f_mkdir("DEXED"); // harmless if it already exists -- SaveDexedPreset() usually made it first
    f_mkdir("DEXED/IMPORTS");
    MigrateOldDexedImportManifest();

    int slot = -1;
    for(int s = 1; s <= kMaxDexedImportFolders; s++)
    {
        char    fname[40];
        FILINFO fno;
        DexedImportFolderFilename(s, fname, sizeof(fname));
        if(f_stat(fname, &fno) != FR_OK)
        {
            slot = s;
            break;
        }
    }
    if(slot < 0)
    {
        SetError("ifull", FR_DENIED);
        return false;
    }

    DexedImportFolder rec = {};
    snprintf(rec.name, sizeof(rec.name), "%s", name);
    rec.first_slot = first_slot;
    rec.last_slot  = last_slot;

    char fname[40];
    DexedImportFolderFilename(slot, fname, sizeof(fname));
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, fname, FA_CREATE_ALWAYS | FA_WRITE);
    if(fr != FR_OK)
    {
        SetError("iopen", fr);
        return false;
    }
    UINT bw = 0;
    fr      = f_write(&file, &rec, sizeof(rec), &bw);
    f_close(&file);
    if(fr != FR_OK || bw != sizeof(rec))
    {
        SetError("iwrite", fr);
        return false;
    }
    return true;
}

int ListDexedImportFolders(DexedImportFolder* out, int max_out)
{
    if(!card_ready || !out)
        return 0;
    MigrateOldDexedImportManifest();

    int count = 0;
    for(int s = 1; s <= kMaxDexedImportFolders && count < max_out; s++)
    {
        char fname[40];
        DexedImportFolderFilename(s, fname, sizeof(fname));
        static FIL file; // see the DTCMRAM/DMA comment on Save() above
        if(f_open(&file, fname, FA_READ) != FR_OK)
            continue; // this slot number was never used -- not an error
        DexedImportFolder rec;
        UINT              br = 0;
        FRESULT           fr = f_read(&file, &rec, sizeof(rec), &br);
        f_close(&file);
        if(fr == FR_OK && br == sizeof(rec))
            out[count++] = rec;
    }
    return count;
}

namespace
{
FIL      g_live_file; // static storage: DMA can't reach the DTCM stack
char     g_live_fname[24];
bool     g_live_open = false;
bool     g_live_44k  = false;
uint32_t g_live_frames_written = 0;
Resampler48to44_1 g_live_resampler;
// Staging for the 44.1kHz conversion (the ring itself is written straight
// through at 48kHz -- it's in SDRAM, which the SD DMA can read).
int16_t DSY_SDRAM_BSS g_live_stage[2 * 1024];
WavHeader             g_live_hdr;

// The WAV is written with the audio paused (see live_export.h), like every
// other save, so a failed write is a real failure -- reported, never
// retried past (carrying on after one can leave stale sectors in the file).
FRESULT LiveWriteAll(const void* data, UINT bytes)
{
    UINT    bw = 0;
    FRESULT fr = f_write(&g_live_file, data, bytes, &bw);
    return fr == FR_OK && bw != bytes ? FR_DENIED : fr; // short write = card full
}

void FillLiveHeader(uint32_t frames)
{
    const uint32_t rate   = g_live_44k ? 44100 : 48000;
    const uint32_t data   = frames * 2 * sizeof(int16_t);
    g_live_hdr            = WavHeader{};
    memcpy(g_live_hdr.riff, "RIFF", 4);
    g_live_hdr.riff_size  = 36 + data;
    memcpy(g_live_hdr.wave, "WAVE", 4);
    memcpy(g_live_hdr.fmt, "fmt ", 4);
    g_live_hdr.fmt_size        = 16;
    g_live_hdr.audio_format    = 1;
    g_live_hdr.num_channels    = 2;
    g_live_hdr.sample_rate     = rate;
    g_live_hdr.block_align     = 2 * sizeof(int16_t);
    g_live_hdr.byte_rate       = rate * g_live_hdr.block_align;
    g_live_hdr.bits_per_sample = 16;
    memcpy(g_live_hdr.data, "data", 4);
    g_live_hdr.data_size = data;
}
} // namespace

bool LiveExportOpen(bool for_microdexed, char* out_name, size_t out_name_size)
{
    if(!card_ready || g_live_open)
        return false;
    ClearError();
    FRESULT mkdir_res = f_mkdir(for_microdexed ? "custom" : "EXPORTS");
    if(mkdir_res != FR_OK && mkdir_res != FR_EXIST)
    {
        SetError("mkdir", mkdir_res);
        return false;
    }
    int num = NextFreeExportNumber(for_microdexed);
    if(num < 0)
    {
        SetError("full", FR_OK);
        return false;
    }
    char* fname = g_live_fname;
    ExportFilename(for_microdexed, num, fname, sizeof(g_live_fname));
    FRESULT fr = f_open(&g_live_file, fname, FA_CREATE_ALWAYS | FA_WRITE);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }
    g_live_44k            = for_microdexed;
    g_live_frames_written = 0;
    g_live_resampler      = Resampler48to44_1{};
    FillLiveHeader(0); // sizes filled in by Close()
    fr = LiveWriteAll(&g_live_hdr, sizeof(g_live_hdr));
    if(fr != FR_OK)
    {
        SetError("ohdr", fr);
        f_close(&g_live_file);
        f_unlink(g_live_fname);
        return false;
    }
    g_live_open = true;
    if(out_name)
        snprintf(out_name, out_name_size, "EXP%03d", num);
    return true;
}

bool LiveExportWrite(const int16_t* frames_lr, size_t frames)
{
    if(!g_live_open)
        return false;
    FRESULT fr = FR_OK;
    if(!g_live_44k)
    {
        fr = LiveWriteAll(frames_lr, (UINT)(frames * 2 * sizeof(int16_t)));
        if(fr != FR_OK)
        {
            SetError("write", fr);
            return false;
        }
        g_live_frames_written += (uint32_t)frames;
        return true;
    }
    // 44.1kHz: through the same resampler ExportWav() uses, a stage at a time.
    size_t staged = 0;
    for(size_t i = 0; i <= frames; i++)
    {
        if(staged == 1024 || (i == frames && staged > 0))
        {
            fr = LiveWriteAll(g_live_stage, (UINT)(staged * 2 * sizeof(int16_t)));
            if(fr != FR_OK)
            {
                SetError("write", fr);
                return false;
            }
            g_live_frames_written += (uint32_t)staged;
            staged = 0;
        }
        if(i == frames)
            break;
        float ol, orr;
        if(g_live_resampler.Push(frames_lr[2 * i] / 32768.f, frames_lr[2 * i + 1] / 32768.f, &ol,
                                 &orr))
        {
            g_live_stage[2 * staged]     = (int16_t)(ol * 32767.f);
            g_live_stage[2 * staged + 1] = (int16_t)(orr * 32767.f);
            staged++;
        }
    }
    return true;
}

void LiveExportCancel()
{
    if(!g_live_open)
        return;
    g_live_open = false;
    f_close(&g_live_file);
    f_unlink(g_live_fname);
}

bool LiveExportClose()
{
    if(!g_live_open)
        return false;
    g_live_open = false;
    FillLiveHeader(g_live_frames_written);
    FRESULT fr = f_lseek(&g_live_file, 0);
    if(fr != FR_OK)
        SetError("cseek", fr);
    else if((fr = LiveWriteAll(&g_live_hdr, sizeof(g_live_hdr))) != FR_OK)
        SetError("chdr", fr);
    FRESULT close_res = f_close(&g_live_file);
    if(fr == FR_OK && close_res != FR_OK)
        SetError("close", close_res);
    if(fr != FR_OK || close_res != FR_OK)
        f_unlink(g_live_fname); // a broken file is worse than none
    return fr == FR_OK && close_res == FR_OK;
}

bool ExportWav(TempoClock&  tempo,
              LooperLayer* layers,
              int          num_layers,
              FilterMode   master_filter_mode,
              float        master_filter_cutoff01,
              float        master_filter_res01,
              float        reverb_size01,
              float        reverb_predelay01,
              float        reverb_prefilter01,
              float        reverb_input_diffusion1_01,
              float        reverb_input_diffusion2_01,
              float        reverb_decay_diffusion01,
              float        reverb_damping01,
              const SharedDelay::Settings& delay,
              float        delay_to_reverb01,
              bool         for_microdexed,
              float        project_speed,
              ProgressFn   on_progress)
{
    if(!card_ready)
        return false;

    ClearError();

    // Refuse mid-take: the Recording branch in LooperLayer::Process() is
    // gated only on state_, not on the (all-zero, silent) ticks this
    // offline render feeds it, so calling Process() on a Recording layer
    // here would overwrite real in-progress audio with silence. Also
    // refuse ArmedCountIn (nothing useful to export yet from that layer)
    // and an entirely-empty performance.
    bool any_content = false;
    for(int i = 0; i < num_layers; i++)
    {
        LayerState s = layers[i].GetState();
        if(s == LayerState::Recording || s == LayerState::ArmedCountIn)
        {
            SetError("busy", FR_OK);
            return false;
        }
        if(layers[i].HasContent())
            any_content = true;
    }
    if(!any_content)
    {
        SetError("empty", FR_OK);
        return false;
    }

    FRESULT mkdir_res = f_mkdir(for_microdexed ? "custom" : "EXPORTS");
    if(mkdir_res != FR_OK && mkdir_res != FR_EXIST)
    {
        SetError("mkdir", mkdir_res);
        return false;
    }

    int num = NextFreeExportNumber(for_microdexed);
    if(num < 0)
    {
        SetError("full", FR_OK);
        return false;
    }
    char fname[24];
    ExportFilename(for_microdexed, num, fname, sizeof(fname));

    static FIL file; // see the DTCMRAM/DMA comment in Save() above
    FRESULT    fr = f_open(&file, fname, FA_CREATE_ALWAYS | FA_WRITE);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }

    // sample_rate/total_samples stay at the true native rate -- they
    // drive mfilt_l/r.Init(), export_reverb.Init(), and nyquist_guard
    // below, all of which must keep running at the Pod's real 48kHz
    // regardless of export mode or vari-speed (only the read position and
    // the final written samples are affected by either -- see below).
    // render_len is the number of per-sample render ticks needed for one
    // full pass through the loop AT project_speed (unlike master volume,
    // vari-speed IS captured into exports, on purpose -- see this
    // function's header comment): at project_speed>1 a full pass
    // completes in fewer real-time-domain ticks (faster, shorter, higher
    // pitched), at <1 it takes more (slower, longer, lower). out_frames
    // is what actually goes in the WAV header/gets written -- render_len
    // for the Studio path, or that same count further resampled to
    // 44.1kHz for the CD path.
    const uint32_t sample_rate     = (uint32_t)tempo.GetSampleRate();
    const size_t   total_samples   = tempo.GetLoopLengthSamples();
    const size_t   render_len      = project_speed > 0.0001f
                                          ? (size_t)((float)total_samples / project_speed + 0.5f)
                                          : total_samples;
    const uint32_t out_sample_rate = for_microdexed ? 44100u : sample_rate;
    const uint32_t out_frames      = for_microdexed
                                          ? Resampler48to44_1::OutputFrames(render_len)
                                          : (uint32_t)render_len;
    const uint32_t data_size       = out_frames * 2 * (uint32_t)sizeof(int16_t);

    static WavHeader hdr;
    memcpy(hdr.riff, "RIFF", 4);
    hdr.riff_size = 36 + data_size;
    memcpy(hdr.wave, "WAVE", 4);
    memcpy(hdr.fmt, "fmt ", 4);
    hdr.fmt_size        = 16;
    hdr.audio_format    = 1; // PCM
    hdr.num_channels    = 2;
    hdr.sample_rate     = out_sample_rate;
    hdr.bits_per_sample = 16;
    hdr.block_align     = (uint16_t)(hdr.num_channels * (hdr.bits_per_sample / 8));
    hdr.byte_rate       = hdr.sample_rate * hdr.block_align;
    memcpy(hdr.data, "data", 4);
    hdr.data_size = data_size;

    UINT bw;
    fr      = f_write(&file, &hdr, sizeof(hdr), &bw);
    bool ok = fr == FR_OK && bw == sizeof(hdr);
    if(!ok)
        SetError("hdr", fr);

    // Snapshot every layer's real play_pos_ so live playback can resume
    // exactly where it was after this function returns (success or not
    // -- see the restore at the bottom, which always runs).
    int   n_snap = num_layers < kMaxExportLayers ? num_layers : kMaxExportLayers;
    static double saved_pos[kMaxExportLayers];
    for(int i = 0; i < n_snap; i++)
        saved_pos[i] = layers[i].GetPlayPosRaw();

    // Local master filter -- a fresh instance rather than main.cpp's live
    // fx_master_filter_l/r, since its only state is short-term signal
    // history (not a delay line/reverb tail like the per-layer effects
    // reused below), so a locally primed instance sounds the same as the
    // live one without plumbing a new cross-module pointer through Ui.
    // Same cutoff curve main.cpp already applies to the live master
    // filter (kFilterMinHz/kFilterMaxHz from looper_layer.h).
    TptSvf mfilt_l, mfilt_r;
    mfilt_l.Init((float)sample_rate);
    mfilt_r.Init((float)sample_rate);
    float mfilt_cutoff
        = kFilterMinHz * powf(kFilterMaxHz / kFilterMinHz, master_filter_cutoff01);
    float nyquist_guard = (float)sample_rate / 3.f - 1.f;
    mfilt_cutoff         = Clampf(mfilt_cutoff, kFilterMinHz, nyquist_guard);
    float mfilt_res      = Clampf(master_filter_res01, 0.f, 1.f) * 0.9f;
    mfilt_l.SetFreq(mfilt_cutoff);
    mfilt_l.SetRes(mfilt_res);
    mfilt_r.SetFreq(mfilt_cutoff);
    mfilt_r.SetRes(mfilt_res);

    // Local shared reverb bus, mirroring main.cpp's fx_reverb_shared --
    // every layer's Send-scaled signal (see LooperLayer::Process()'s
    // reverb_send_out parameter) is summed and run through this ONE
    // instance, same as live playback. `static` (not stack-local) --
    // this project's stack lives in DTCMRAM (128K total), nowhere near
    // enough room for the ~166KB export_reverb_storage below. Kept as
    // its own fully independent instance/storage rather than sharing
    // main.cpp's live fx_reverb_shared/fx_reverb_storage: exports run
    // with the real-time engine suspended, but reusing the live
    // reverb's own tank would leave it clobbered by whatever this
    // export just rendered once playback resumes. Primed by pass 0
    // below same as the master filter. export_reverb itself is a plain
    // object now (see DattorroReverbStorage's own doc comment for why
    // only the big delay buffers need SDRAM); export_reverb_storage is
    // zeroed before every Init() call, same reasoning as main.cpp's
    // fx_reverb_storage:
    // .sdram_bss isn't zero-initialized by startup code, so this
    // object's memory is raw leftover contents the first time this
    // runs, and (being `static`) whatever a previous export call left
    // behind on every call after that -- re-zeroing each time keeps
    // every export starting from the same clean state.
    static DattorroReverbStorage DSY_SDRAM_BSS export_reverb_storage;
    static DattorroReverb        export_reverb;
    memset(&export_reverb_storage, 0, sizeof(export_reverb_storage));
    export_reverb.Init((float)sample_rate, export_reverb_storage);
    // All 7 parameters re-applied from the live values passed in, same
    // treatment as main.cpp's AudioCallback() -- so an exported WAV
    // actually matches live playback instead of silently falling back
    // to Init()'s own tuned defaults for the 6 non-Decay parameters.
    export_reverb.SetDecay01(Clampf(reverb_size01, 0.f, 1.f));
    export_reverb.SetPreDelay01(Clampf(reverb_predelay01, 0.f, 1.f));
    export_reverb.SetPreFilter01(Clampf(reverb_prefilter01, 0.f, 1.f));
    export_reverb.SetInputDiffusion1_01(Clampf(reverb_input_diffusion1_01, 0.f, 1.f));
    export_reverb.SetInputDiffusion2_01(Clampf(reverb_input_diffusion2_01, 0.f, 1.f));
    export_reverb.SetDecayDiffusion01(Clampf(reverb_decay_diffusion01, 0.f, 1.f));
    export_reverb.SetDamping01(Clampf(reverb_damping01, 0.f, 1.f));

    // Local shared delay bus -- the exact same SharedDelay::Bus class as
    // main.cpp's fx_delay, so an export sounds like the Pod. Static/SDRAM/
    // re-cleared every call, same reasoning as export_reverb above.
    static SharedDelay::Bus DSY_SDRAM_BSS export_delay;
    export_delay.Init();
    export_delay.Configure(delay, tempo.GetBpm(), (float)sample_rate);
    const bool export_delay_off = SharedDelay::IsOff(delay.time01);

    // Dummy input/ticks for the offline Process() calls below -- a
    // Playing-state layer never reads either (confirmed against
    // LooperLayer::Process()'s Playing/Paused/Overdubbing block), so an
    // all-zero, never-written array is safe to reuse every chunk. SDRAM
    // now (see the SRAM/SDRAM swap comment on the reverb's own storage
    // in main.cpp for why), which -- unlike plain SRAM .bss -- is never
    // auto-zeroed at boot (confirmed against the startup code and the
    // linker script's own .sdram_bss NOLOAD section), so the old
    // declaration-time `= {}` initializer would silently stop doing
    // anything here; zeroed explicitly below instead, every call, same
    // "re-zero every call" treatment export_reverb_storage already gets
    // a few lines down.
    static float                 dummy_in_l[kChunkSamples] DSY_SDRAM_BSS;
    static float                 dummy_in_r[kChunkSamples] DSY_SDRAM_BSS;
    const float*                 in_ptrs[2] = {dummy_in_l, dummy_in_r};
    static TempoClock::TempoTick dummy_ticks[kChunkSamples] DSY_SDRAM_BSS;
    memset(dummy_in_l, 0, sizeof(dummy_in_l));
    memset(dummy_in_r, 0, sizeof(dummy_in_r));
    memset(dummy_ticks, 0, sizeof(dummy_ticks));

    static float   chunk_l[kChunkSamples] DSY_SDRAM_BSS;
    static float   chunk_r[kChunkSamples] DSY_SDRAM_BSS;
    static float   reverb_send_l[kChunkSamples] DSY_SDRAM_BSS;
    static float   reverb_send_r[kChunkSamples] DSY_SDRAM_BSS;
    // Same idea as reverb_send_l/r above, now processed through
    // export_delay below (the same SharedDelay::Bus as main.cpp) so
    // exported WAVs include Delay too, not just Reverb.
    static float   delay_send_l[kChunkSamples] DSY_SDRAM_BSS;
    static float   delay_send_r[kChunkSamples] DSY_SDRAM_BSS;
    static int16_t pcm_chunk[kChunkSamples * 2] DSY_SDRAM_BSS;

    // Two full passes over the loop: pass 0 is a throwaway priming pass
    // (runs every layer's real effects chain plus the master filter, but
    // writes nothing) so the master filter isn't starting cold at sample
    // 0 of the real pass -- a cold Svf at low cutoff/high resonance has a
    // real audible startup thump, not just a brief settle. Because the
    // render always starts at play_pos_==0 and runs exactly one loop
    // length, pass 0 naturally wraps play_pos_ back to (very near) 0 via
    // the normal modulo wraparound already in Process() -- forcing it
    // again below is just cheap insurance against float drift. Both
    // passes count toward on_progress so the bar moves smoothly across
    // the whole operation instead of sitting at 0% through all of pass 0.
    //
    // Pass 0 doubles as a peak scan: nothing here normalizes or limits
    // the live signal path, so a loop that never gets near clipping would
    // otherwise export using only a fraction of the 16-bit range and play
    // back noticeably quiet. Since pass 0 already computes the exact same
    // post-filter signal pass 1 will write, tracking its peak is free --
    // pass 1 then applies a flat makeup gain so the loudest sample lands
    // just under full scale instead of wherever it naturally fell.
    float             peak   = 0.f;
    float             makeup = 1.f;
    Resampler48to44_1 resampler; // only driven below when for_microdexed and write_this_pass
    for(int pass = 0; pass < 2 && ok; pass++)
    {
        bool write_this_pass = pass == 1;
        if(write_this_pass)
        {
            const float kExportTarget = 0.98f; // just under full scale, avoids quantizing right at the edge
            const float kMaxMakeup    = 8.f;   // don't blow up near-silent content into hiss/noise
            makeup = peak > 0.0001f ? Clampf(kExportTarget / peak, 0.f, kMaxMakeup) : 1.f;
        }

        for(int i = 0; i < n_snap; i++)
            layers[i].SetPlayPosRaw(0.f);

        size_t remaining = render_len;
        while(remaining > 0 && ok)
        {
            UINT n      = (UINT)(remaining < kChunkSamples ? remaining : kChunkSamples);
            UINT wcount = 0; // frames actually written into pcm_chunk this chunk (== n
                              // unless for_microdexed, since resampling emits 0 or 1
                              // output frame per native frame, not always 1)

            for(UINT i = 0; i < n; i++)
            {
                chunk_l[i]        = 0.f;
                chunk_r[i]        = 0.f;
                reverb_send_l[i]  = 0.f;
                reverb_send_r[i]  = 0.f;
                delay_send_l[i]   = 0.f;
                delay_send_r[i]   = 0.f;
            }
            float* out_ptrs[2]         = {chunk_l, chunk_r};
            float* reverb_send_ptrs[2] = {reverb_send_l, reverb_send_r};
            float* delay_send_ptrs[2]  = {delay_send_l, delay_send_r};

            for(int L = 0; L < num_layers; L++)
                layers[L].Process(in_ptrs, out_ptrs, reverb_send_ptrs, delay_send_ptrs, n,
                                    dummy_ticks, tempo, project_speed);

            for(UINT i = 0; i < n; i++)
            {
                // Same order as main.cpp's AudioCallback(): delay first,
                // so its echoes can also feed the reverb (Dly-Rev).
                if(!export_delay_off)
                {
                    if(i % 64 == 0) // every block, as live: it ends its fades there
                        export_delay.Configure(delay, tempo.GetBpm(), (float)sample_rate);
                    float delay_wet_l, delay_wet_r;
                    export_delay.Process(delay_send_l[i], delay_send_r[i], &delay_wet_l,
                                         &delay_wet_r);
                    chunk_l[i] += delay_wet_l;
                    chunk_r[i] += delay_wet_r;
                    reverb_send_l[i] += delay_wet_l * delay_to_reverb01;
                    reverb_send_r[i] += delay_wet_r * delay_to_reverb01;
                }

                float rev_wet_l, rev_wet_r;
                export_reverb.Process(reverb_send_l[i], reverb_send_r[i], &rev_wet_l, &rev_wet_r);
                chunk_l[i] += rev_wet_l;
                chunk_r[i] += rev_wet_r;

                float l = chunk_l[i];
                float r = chunk_r[i];
                if(master_filter_mode != FilterMode::Off)
                {
                    mfilt_l.Process(l);
                    mfilt_r.Process(r);
                    switch(master_filter_mode)
                    {
                        case FilterMode::LowPass:
                            l = mfilt_l.Low();
                            r = mfilt_r.Low();
                            break;
                        case FilterMode::HighPass:
                            l = mfilt_l.High();
                            r = mfilt_r.High();
                            break;
                        case FilterMode::BandPass:
                            l = mfilt_l.Band();
                            r = mfilt_r.Band();
                            break;
                        default: break;
                    }
                }
                if(write_this_pass)
                {
                    if(for_microdexed)
                    {
                        float rl, rr;
                        if(resampler.Push(l, r, &rl, &rr))
                        {
                            rl = Clampf(rl * makeup, -1.f, 1.f);
                            rr = Clampf(rr * makeup, -1.f, 1.f);
                            pcm_chunk[2 * wcount]     = (int16_t)(rl * 32767.f);
                            pcm_chunk[2 * wcount + 1] = (int16_t)(rr * 32767.f);
                            wcount++;
                        }
                    }
                    else
                    {
                        l = Clampf(l * makeup, -1.f, 1.f);
                        r = Clampf(r * makeup, -1.f, 1.f);
                        pcm_chunk[2 * wcount]     = (int16_t)(l * 32767.f);
                        pcm_chunk[2 * wcount + 1] = (int16_t)(r * 32767.f);
                        wcount++;
                    }
                }
                else
                {
                    float a = fabsf(l) > fabsf(r) ? fabsf(l) : fabsf(r);
                    if(a > peak)
                        peak = a;
                }
            }

            if(write_this_pass)
            {
                UINT bytes = wcount * 2 * (UINT)sizeof(int16_t);
                UINT written;
                fr = f_write(&file, pcm_chunk, bytes, &written);
                ok = fr == FR_OK && written == bytes;
                if(!ok)
                    SetError("data", fr);
            }

            remaining -= n;
            if(on_progress)
            {
                size_t done  = (size_t)pass * render_len + (render_len - remaining);
                size_t total = render_len * 2;
                on_progress((float)done / (float)total);
            }
        }
    }

    // Always restore -- runs whether the render above succeeded or bailed
    // out partway through, so a failed export never leaves live playback
    // resuming from the wrong phase.
    for(int i = 0; i < n_snap; i++)
        layers[i].SetPlayPosRaw(saved_pos[i]);

    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK && ok)
        SetError("close", close_res);

    return ok && close_res == FR_OK;
}

namespace
{
constexpr const char* kLooperDefaultFilename = "LOOPER.DAT";
struct LooperDefaultFile
{
    char     magic[4]; // "LOOP"
    uint32_t version;
    uint32_t on;
};
constexpr uint32_t kLooperDefaultFileVersion = 1;
} // namespace

bool SaveLooperDefault(bool on)
{
    if(!card_ready)
        return false;
    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, kLooperDefaultFilename, FA_CREATE_ALWAYS | FA_WRITE);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }
    static LooperDefaultFile data;
    data = LooperDefaultFile{};
    memcpy(data.magic, "LOOP", 4);
    data.version = kLooperDefaultFileVersion;
    data.on      = on ? 1u : 0u;
    UINT bw;
    fr      = f_write(&file, &data, sizeof(data), &bw);
    bool ok = fr == FR_OK && bw == sizeof(data);
    if(!ok)
        SetError("data", fr);
    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

bool LoadLooperDefault(bool* out_on)
{
    if(!card_ready || !out_on)
        return false;
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    if(f_open(&file, kLooperDefaultFilename, FA_READ) != FR_OK)
        return false; // never saved -- not an error
    static LooperDefaultFile data;
    data = LooperDefaultFile{};
    UINT br;
    FRESULT fr = f_read(&file, &data, sizeof(data), &br);
    bool    ok = fr == FR_OK && br == sizeof(data) && memcmp(data.magic, "LOOP", 4) == 0
              && data.version == kLooperDefaultFileVersion;
    f_close(&file);
    if(ok)
        *out_on = data.on != 0;
    return ok;
}

namespace
{
constexpr const char* kPedalFilename = "PEDAL.DAT";
struct PedalFile
{
    char     magic[4]; // "PEDL"
    uint32_t version;
    uint32_t reversed;
};
constexpr uint32_t kPedalFileVersion = 1;
} // namespace

namespace
{
constexpr const char* kMidiDefaultsFilename = "MIDICH.DAT";
struct MidiDefaultsFile
{
    char     magic[4]; // "MIDC"
    uint32_t version;
    uint32_t count;    // channels that follow
    int32_t  channels[kMidiDefaultEngines];
};
constexpr uint32_t kMidiDefaultsFileVersion = 1;
} // namespace

bool SaveMidiDefaults(const int channels[kMidiDefaultEngines])
{
    if(!card_ready || !channels)
        return false;
    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, kMidiDefaultsFilename, FA_CREATE_ALWAYS | FA_WRITE);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }
    static MidiDefaultsFile data;
    data = MidiDefaultsFile{};
    memcpy(data.magic, "MIDC", 4);
    data.version = kMidiDefaultsFileVersion;
    data.count   = kMidiDefaultEngines;
    for(int i = 0; i < kMidiDefaultEngines; i++)
        data.channels[i] = (int32_t)channels[i];
    UINT bw;
    fr      = f_write(&file, &data, sizeof(data), &bw);
    bool ok = fr == FR_OK && bw == sizeof(data);
    if(!ok)
        SetError("data", fr);
    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

bool LoadMidiDefaults(int channels[kMidiDefaultEngines])
{
    if(!card_ready || !channels)
        return false;
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    if(f_open(&file, kMidiDefaultsFilename, FA_READ) != FR_OK)
        return false; // never saved -- not an error
    static MidiDefaultsFile data;
    data = MidiDefaultsFile{};
    UINT    br;
    FRESULT fr = f_read(&file, &data, sizeof(data), &br);
    f_close(&file);
    const UINT header = offsetof(MidiDefaultsFile, channels);
    if(fr != FR_OK || br < header || memcmp(data.magic, "MIDC", 4) != 0
       || data.version != kMidiDefaultsFileVersion)
        return false;
    uint32_t n = (br - header) / sizeof(int32_t);
    if(n > data.count)
        n = data.count;
    for(uint32_t i = 0; i < n && i < (uint32_t)kMidiDefaultEngines; i++)
        if(data.channels[i] >= -1 && data.channels[i] <= 15)
            channels[i] = (int)data.channels[i];
    return true;
}

namespace
{
constexpr const char* kScreenFilename = "SCREEN.DAT";
struct ScreenFile
{
    char     magic[4]; // "SCRN"
    uint32_t version;
    uint32_t minutes;
};
} // namespace

bool SaveScreenSaver(uint32_t minutes)
{
    if(!card_ready)
        return false;
    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, kScreenFilename, FA_CREATE_ALWAYS | FA_WRITE);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }
    static ScreenFile data;
    data = ScreenFile{};
    memcpy(data.magic, "SCRN", 4);
    data.version = 1;
    data.minutes = minutes;
    UINT bw;
    fr      = f_write(&file, &data, sizeof(data), &bw);
    bool ok = fr == FR_OK && bw == sizeof(data);
    if(!ok)
        SetError("data", fr);
    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

bool LoadScreenSaver(uint32_t* out_minutes)
{
    if(!card_ready || !out_minutes)
        return false;
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    if(f_open(&file, kScreenFilename, FA_READ) != FR_OK)
        return false; // never saved -- not an error
    static ScreenFile data;
    data = ScreenFile{};
    UINT    br;
    FRESULT fr = f_read(&file, &data, sizeof(data), &br);
    bool ok = fr == FR_OK && br == sizeof(data) && memcmp(data.magic, "SCRN", 4) == 0
              && data.version == 1;
    f_close(&file);
    if(ok)
        *out_minutes = data.minutes;
    return ok;
}

bool SavePedalReversed(bool reversed)
{
    if(!card_ready)
        return false;
    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, kPedalFilename, FA_CREATE_ALWAYS | FA_WRITE);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }
    static PedalFile data;
    data = PedalFile{};
    memcpy(data.magic, "PEDL", 4);
    data.version = kPedalFileVersion;
    data.reversed = reversed ? 1u : 0u;
    UINT bw;
    fr      = f_write(&file, &data, sizeof(data), &bw);
    bool ok = fr == FR_OK && bw == sizeof(data);
    if(!ok)
        SetError("data", fr);
    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

bool LoadPedalReversed(bool* out_reversed)
{
    if(!card_ready || !out_reversed)
        return false;
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    if(f_open(&file, kPedalFilename, FA_READ) != FR_OK)
        return false; // never saved -- not an error
    static PedalFile data;
    data = PedalFile{};
    UINT br;
    FRESULT fr = f_read(&file, &data, sizeof(data), &br);
    bool    ok = fr == FR_OK && br == sizeof(data) && memcmp(data.magic, "PEDL", 4) == 0
              && data.version == kPedalFileVersion;
    f_close(&file);
    if(ok)
        *out_reversed = data.reversed != 0;
    return ok;
}

namespace
{
constexpr const char* kClockFilename = "CLOCK.DAT";
struct ClockFile
{
    char     magic[4]; // "CLCK"
    uint32_t version;
    uint32_t external;
};
} // namespace

bool SaveClockExternal(bool external)
{
    if(!card_ready)
        return false;
    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, kClockFilename, FA_CREATE_ALWAYS | FA_WRITE);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }
    static ClockFile data;
    data = ClockFile{};
    memcpy(data.magic, "CLCK", 4);
    data.version  = 1;
    data.external = external ? 1u : 0u;
    UINT bw;
    fr      = f_write(&file, &data, sizeof(data), &bw);
    bool ok = fr == FR_OK && bw == sizeof(data);
    if(!ok)
        SetError("data", fr);
    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

bool LoadClockExternal(bool* out_external)
{
    if(!card_ready || !out_external)
        return false;
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    if(f_open(&file, kClockFilename, FA_READ) != FR_OK)
        return false; // never saved -- not an error
    static ClockFile data;
    data = ClockFile{};
    UINT    br;
    FRESULT fr = f_read(&file, &data, sizeof(data), &br);
    bool    ok = fr == FR_OK && br == sizeof(data) && memcmp(data.magic, "CLCK", 4) == 0
              && data.version == 1;
    f_close(&file);
    if(ok)
        *out_external = data.external != 0;
    return ok;
}

namespace
{
constexpr const char* kCcMapFilename = "MIDIMAP.DAT";
struct CcMapHeader
{
    char     magic[4]; // "CCMP"
    uint32_t version;
    uint32_t count;
    uint32_t entry_size;
};
} // namespace

bool SaveCcMaps(const void* maps, uint32_t count, uint32_t entry_size)
{
    if(!card_ready)
        return false;
    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    FRESULT    fr = f_open(&file, kCcMapFilename, FA_CREATE_ALWAYS | FA_WRITE);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }
    static CcMapHeader h;
    h = CcMapHeader{};
    memcpy(h.magic, "CCMP", 4);
    h.version    = 2; // 2: the samplers' MIDI page has two sets of knobs, see the Ui constructor
    h.count      = count;
    h.entry_size = entry_size;
    UINT bw;
    fr      = f_write(&file, &h, sizeof(h), &bw);
    bool ok = fr == FR_OK && bw == sizeof(h);
    if(ok && count > 0)
    {
        // Through a static buffer, a record at a time, for the same DMA
        // reason as the header.
        static uint8_t rec[256];
        for(uint32_t i = 0; ok && i < count && entry_size <= sizeof(rec); i++)
        {
            memcpy(rec, (const uint8_t*)maps + i * entry_size, entry_size);
            fr = f_write(&file, rec, entry_size, &bw);
            ok = fr == FR_OK && bw == entry_size;
        }
        ok = ok && entry_size <= sizeof(rec);
    }
    if(!ok)
        SetError("data", fr);
    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK)
        SetError("close", close_res);
    return ok && close_res == FR_OK;
}

bool LoadCcMaps(void* maps, uint32_t max, uint32_t entry_size, uint32_t* out_count, uint32_t* out_version)
{
    if(!card_ready || !maps || !out_count)
        return false;
    static FIL file; // see the DTCMRAM/DMA comment on Save() above
    if(f_open(&file, kCcMapFilename, FA_READ) != FR_OK)
        return false; // never saved -- not an error
    static CcMapHeader h;
    h = CcMapHeader{};
    UINT    br;
    FRESULT fr = f_read(&file, &h, sizeof(h), &br);
    bool    ok = fr == FR_OK && br == sizeof(h) && memcmp(h.magic, "CCMP", 4) == 0
              && (h.version == 1 || h.version == 2) && h.entry_size == entry_size && h.count <= max;
    static uint8_t rec[256];
    ok = ok && entry_size <= sizeof(rec);
    uint32_t n = 0;
    for(; ok && n < h.count; n++)
    {
        fr = f_read(&file, rec, entry_size, &br);
        ok = fr == FR_OK && br == entry_size;
        if(ok)
            memcpy((uint8_t*)maps + n * entry_size, rec, entry_size);
    }
    f_close(&file);
    if(ok)
    {
        *out_count   = n;
        *out_version = h.version;
    }
    return ok;
}

bool SavePrefs(TempoClock&  tempo,
              float        master_volume01,
              bool         bypass,
              FilterMode   master_filter_mode,
              float        master_filter_cutoff01,
              float        master_filter_res01,
              float        reverb_size01,
              float        bypass_reverb_send01,
              float        reverb_predelay01,
              float        reverb_prefilter01,
              float        reverb_input_diffusion1_01,
              float        reverb_input_diffusion2_01,
              float        reverb_decay_diffusion01,
              float        reverb_damping01,
              int          dexed_midi_channel,
              int          granular_midi_channel,
              int          ensemble_midi_channel,
              int          sample_synth_midi_channel,
              const DelayState& delay)
{
    if(!card_ready)
        return false;

    ClearError();
    static FIL file; // see the DTCMRAM/DMA comment in Save() above
    FRESULT    fr = f_open(&file, kPrefsFilename, FA_CREATE_ALWAYS | FA_WRITE);
    if(fr != FR_OK)
    {
        SetError("open", fr);
        return false;
    }

    static FileHeader hdr;
    hdr = FileHeader{};
    memcpy(hdr.magic, "PREF", 4); // distinct from "OURO" -- never cross-loadable with Load()
    hdr.version                = kFileVersion;
    hdr.num_layers              = 0; // no layers/audio follow -- header only
    hdr.bpm                     = tempo.GetBpm();
    hdr.bars                    = tempo.GetBars();
    hdr.metronome_enabled       = tempo.IsMetronomeEnabled() ? 1 : 0;
    hdr.bypass                  = bypass ? 1 : 0;
    hdr.metronome_vol01         = tempo.GetMetronomeVolume01();
    hdr.master_volume01         = master_volume01;
    hdr.master_filter_mode      = (int32_t)master_filter_mode;
    hdr.master_filter_cutoff01  = master_filter_cutoff01;
    hdr.master_filter_res01     = master_filter_res01;
    hdr.reverb_size01           = reverb_size01;
    hdr.bypass_reverb_send01    = bypass_reverb_send01;
    hdr.reverb_predelay01              = reverb_predelay01;
    hdr.reverb_prefilter01             = reverb_prefilter01;
    hdr.reverb_input_diffusion1_01     = reverb_input_diffusion1_01;
    hdr.reverb_input_diffusion2_01     = reverb_input_diffusion2_01;
    hdr.reverb_decay_diffusion01       = reverb_decay_diffusion01;
    hdr.reverb_damping01               = reverb_damping01;
    hdr.dexed_midi_channel             = (int32_t)dexed_midi_channel;
    hdr.granular_midi_channel          = (int32_t)granular_midi_channel;
    hdr.ensemble_midi_channel          = (int32_t)ensemble_midi_channel;
    hdr.sample_synth_midi_channel      = (int32_t)sample_synth_midi_channel;
    WriteDelayState(hdr, delay);

    UINT bw;
    fr      = f_write(&file, &hdr, sizeof(hdr), &bw);
    bool ok = fr == FR_OK && bw == sizeof(hdr);
    if(!ok)
        SetError("hdr", fr);

    FRESULT close_res = f_close(&file);
    if(close_res != FR_OK && ok)
        SetError("close", close_res);

    return ok && close_res == FR_OK;
}

bool LoadPrefs(float*      out_bpm,
              int*        out_bars,
              float*      out_master_volume01,
              bool*       out_bypass,
              FilterMode* out_master_filter_mode,
              float*      out_master_filter_cutoff01,
              float*      out_master_filter_res01,
              float*      out_reverb_size01,
              float*      out_bypass_reverb_send01,
              bool*       out_metronome_enabled,
              float*      out_metronome_vol01,
              float*      out_reverb_predelay01,
              float*      out_reverb_prefilter01,
              float*      out_reverb_input_diffusion1_01,
              float*      out_reverb_input_diffusion2_01,
              float*      out_reverb_decay_diffusion01,
              float*      out_reverb_damping01,
              int*        out_dexed_midi_channel,
              int*        out_granular_midi_channel,
              int*        out_ensemble_midi_channel,
              int*        out_sample_synth_midi_channel,
              DelayState* inout_delay)
{
    // No card, no file, or wrong shape -- all silently "nothing saved
    // yet", not an error (see the header comment: the caller's own
    // hardcoded defaults should just stand in every one of these cases).
    if(!card_ready)
        return false;

    static FIL file; // see the DTCMRAM/DMA comment in Save() above
    FRESULT    fr = f_open(&file, kPrefsFilename, FA_READ);
    if(fr != FR_OK)
        return false;

    // Same v11/v12/v13 incremental-chunk read as Load() -- see its own
    // comment. PREFS.DAT is header-only (no LayerHeader/audio follows
    // it), so there's no risk of a short older-version read spilling
    // into unrelated content either way, but the same shape keeps this
    // in sync with Load() and avoids a second, subtly different scheme.
    static FileHeader hdr;
    hdr = FileHeader{};
    UINT br;
    fr      = f_read(&file, &hdr, kFileHeaderV11Size, &br);
    bool ok = fr == FR_OK && br == (UINT)kFileHeaderV11Size;
    bool version_ok
        = ok && memcmp(hdr.magic, "PREF", 4) == 0
          && (hdr.version == kFileVersion || hdr.version == kFileVersionV17
              || hdr.version == kFileVersionV16
              || hdr.version == kFileVersionV15
              || hdr.version == kFileVersionV14
              || hdr.version == kFileVersionV13 || hdr.version == kFileVersionV12
              || hdr.version == kFileVersionPrev);

    if(ok && version_ok && hdr.version >= kFileVersionV12)
    {
        UINT br2;
        fr = f_read(&file, &hdr.reverb_predelay01, kFileHeaderV12Size - kFileHeaderV11Size,
                     &br2);
        ok = fr == FR_OK && br2 == (UINT)(kFileHeaderV12Size - kFileHeaderV11Size);
    }
    else if(ok && version_ok)
    {
        hdr.reverb_predelay01          = 0.1f;
        hdr.reverb_prefilter01         = 0.85f;
        hdr.reverb_input_diffusion1_01 = 0.75f;
        hdr.reverb_input_diffusion2_01 = 0.625f;
        hdr.reverb_decay_diffusion01   = 0.70f;
        hdr.reverb_damping01           = 0.05f;
    }

    if(ok && version_ok && hdr.version >= kFileVersionV13)
    {
        UINT br3;
        fr = f_read(&file, &hdr.dexed_midi_channel, kFileHeaderV13Size - kFileHeaderV12Size,
                     &br3);
        ok = fr == FR_OK && br3 == (UINT)(kFileHeaderV13Size - kFileHeaderV12Size);
    }
    else if(ok && version_ok)
    {
        hdr.dexed_midi_channel    = -1;
        hdr.granular_midi_channel = -1;
    }

    if(ok && version_ok && hdr.version >= kFileVersionV14)
    {
        UINT br4;
        fr = f_read(&file, &hdr.ensemble_midi_channel, kFileHeaderV14Size - kFileHeaderV13Size,
                     &br4);
        ok = fr == FR_OK && br4 == (UINT)(kFileHeaderV14Size - kFileHeaderV13Size);
    }
    else if(ok && version_ok)
    {
        hdr.ensemble_midi_channel = -1;
    }

    if(ok && version_ok && hdr.version >= kFileVersionV15)
    {
        UINT br5;
        fr = f_read(&file, &hdr.sample_synth_midi_channel, kFileHeaderV15Size - kFileHeaderV14Size,
                     &br5);
        ok = fr == FR_OK && br5 == (UINT)(kFileHeaderV15Size - kFileHeaderV14Size);
    }
    else if(ok && version_ok)
    {
        hdr.sample_synth_midi_channel = -1;
    }

    bool has_delay = ok && version_ok && hdr.version >= kFileVersionV16;
    if(has_delay)
    {
        UINT br6;
        fr = f_read(&file, &hdr.delay_time01, sizeof(FileHeader) - kFileHeaderV15Size, &br6);
        ok = fr == FR_OK && br6 == (UINT)(sizeof(FileHeader) - kFileHeaderV15Size);
    }

    f_close(&file);
    if(!ok || !version_ok)
        return false;
    if(has_delay && inout_delay)
        ReadDelayState(hdr, inout_delay);

    *out_bpm                    = hdr.bpm;
    *out_bars                   = hdr.bars;
    *out_master_volume01        = hdr.master_volume01;
    *out_bypass                 = hdr.bypass != 0;
    *out_master_filter_mode     = (FilterMode)hdr.master_filter_mode;
    *out_master_filter_cutoff01 = hdr.master_filter_cutoff01;
    *out_master_filter_res01    = hdr.master_filter_res01;
    *out_reverb_size01          = hdr.reverb_size01;
    *out_bypass_reverb_send01   = hdr.bypass_reverb_send01;
    *out_metronome_enabled      = hdr.metronome_enabled != 0;
    *out_metronome_vol01        = hdr.metronome_vol01;
    *out_dexed_midi_channel     = (int)hdr.dexed_midi_channel;
    *out_granular_midi_channel  = (int)hdr.granular_midi_channel;
    *out_reverb_predelay01              = hdr.reverb_predelay01;
    *out_reverb_prefilter01             = hdr.reverb_prefilter01;
    *out_reverb_input_diffusion1_01     = hdr.reverb_input_diffusion1_01;
    *out_reverb_input_diffusion2_01     = hdr.reverb_input_diffusion2_01;
    *out_reverb_decay_diffusion01       = hdr.reverb_decay_diffusion01;
    *out_reverb_damping01               = hdr.reverb_damping01;
    *out_ensemble_midi_channel          = (int)hdr.ensemble_midi_channel;
    *out_sample_synth_midi_channel      = (int)hdr.sample_synth_midi_channel;
    return true;
}

const char* GetLastError()
{
    return last_error;
}

} // namespace PerformanceStore
