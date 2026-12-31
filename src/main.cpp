#include <cstring>
#include "pan_law.h"
#include "gain_ramp.h"
#include "profiler.h"
#include "voice_guard.h"
#include "note_queue.h"
#include "fast_math.h"
#include "svf_setup.h"
#include "daisy_pod.h"
#include "daisysp.h"
#include "dev/oled_ssd130x.h"
#include "tempo_clock.h"
#include "looper_layer.h"
#include "ui.h"
#include "performance_store.h"
#include "audio_engine.h"
#include "shared_delay.h"
#include "itcm.h"
#include "granular_engine.h"
#include "dexed_synth.h"
#include "ensemble_synth.h"
#include "supersaw_synth.h"
#include "sample_synth.h"
#include "sequencer.h"
#include "arpeggiator.h"
#include "live_export.h"
#include "pod_oled.h"
#include "dattorro_reverb.h"
#include "duck.h"
#include "live_fx.h"
#include "midi_clock.h"
#include "usb_device.h"
#include "editor.h"
#ifdef CPU_AUDIT
#include "cpu_audit.h"
#endif
#ifdef CRASH_CATCH
#include "crash_catch.h"
#endif

using namespace daisy;

// 38.4 seconds per layer at 48kHz, stereo, 16-bit. 4 layers (dropped from the original 5) to keep the
// per-layer SDRAM budget (Phaser per layer, plus one shared ReverbSc bus
// -- see fx_reverb_shared below) comfortable. Most per-layer effect
// objects are a few hundred bytes and live in ordinary SRAM via the
// LooperLayer array below -- Phaser and ReverbSc are the exceptions
// (~75KB/~386KB per instance), and are placed in SDRAM alongside these
// loop buffers.
//
// 1,843,200 samples: TempoClock's BPM/Bars ceiling (see tempo_clock.h's
// kMaxLoopSeconds) guarantees no recording can ever exceed 38.4s.
#define kBuffSize 1843200
#define kNumLayers 4

DaisyPod hw;

// True hardware PWM for 3 of the Pod's 6 RGB LED sub-pixels (LED1's Green/
// Blue, LED2's Red) -- the STM32H750's own TIM3 peripheral toggles these
// GPIOs in hardware every cycle, with zero CPU involvement per cycle (only
// a register write when the duty cycle actually changes), genuinely
// jitter-free unlike libDaisy's own software Led::Update() (a fixed-rate
// GPIO toggle from ControlTimerCallback(), itself at a lower NVIC priority
// than the audio DMA ISR and so not perfectly immune to its own timing
// jitter -- see that callback's own comment, since removed, for the full
// history). Only 3 of the 6 sub-pixels: per libDaisy's own per/pwm.h
// documented pin table, LED1-Green(D19)/LED1-Blue(D18)/LED2-Red(D17) all
// land on TIM3's own channels 1/2/4, but LED2-Green(D24) would need TIM5
// -- already claimed by ControlTimerCallback's own TimerHandle below, and
// per/pwm.h's own doc comment warns PWM and a TimerHandle can't share a
// timer -- and LED1-Red(D20)/LED2-Blue(D23) aren't wired to any TIM3/4/5
// channel libDaisy exposes at all. Those 3 unused sub-pixels are simply
// never driven again after DaisyPod::InitLeds()'s own ClearLeds() leaves
// them off, which is exactly the state this scheme wants for them anyway.
daisy::PWMHandle led_pwm_tim3;

using MyDisplay = daisy::OledDisplay<PodOledDriver>; // pod_oled.h: + screen saver commands
MyDisplay display;

// Aligned for the card's DMA, and Load() reads old saves' floats into them.
alignas(32) int16_t DSY_SDRAM_BSS buffer_l[kNumLayers][kBuffSize];
alignas(32) int16_t DSY_SDRAM_BSS buffer_r[kNumLayers][kBuffSize];

// Shared "undo last overdub" backup -- ONE instance, not one per layer
// (only one layer can be overdubbing at a time), restorable from
// Layer:Status's Button2 short tap (see Ui::HandleButton2()). Sized to
// exactly the same kMaxLoopSeconds ceiling as the main buffers above, so
// every loop this project can now produce always fits -- no partial/
// best-effort case to handle for anything recorded going forward. The
// actual copy happens incrementally, inside LooperLayer::Process()
// itself (the audio ISR), spread across the overdub's own count-in --
// see ConsumeOverdubSnapshotRequest()'s own comment for why it can't be
// deferred to this main loop. A loop from an old save made before this
// ceiling existed that happens to be longer than this is grandfathered
// (still plays fine) but simply won't offer Undo -- checked at the
// moment the snapshot would be taken, not assumed.
alignas(32) int16_t DSY_SDRAM_BSS g_undo_backup_l[kBuffSize];
alignas(32) int16_t DSY_SDRAM_BSS g_undo_backup_r[kBuffSize];
// -1 = no pending undo. Set by the main loop once a layer's incremental
// snapshot (see above) finishes; cleared either by a successful Undo or
// by a different layer's overdub taking the shared backup over first.
int    g_undo_owner_layer = -1;
size_t g_undo_backup_len  = 0;

// Grains' own dedicated capture buffer -- separate from the loop layers'
// buffers above (~10s @ 48kHz, chosen to fit comfortably in the SDRAM
// left over after the 4 loop layers -- raised from an original ~5s once
// that turned out too short for a real imported WAV file, e.g. a
// multi-bar commercial loop). Two sources write into it: Ui's
// TriggerGranularCaptureFromLayer() (an instant main-loop-side copy from
// whichever loop layer is selected) or live input recorded sample-by-
// sample in AudioCallback() while g_granular_capturing is true (see
// below). Either way, granular.SetSource() is pointed at it once the
// capture finishes, same as every other GranularEngine source.
constexpr size_t kGranularCaptureSamples = 480000; // ~10s @ 48kHz
float DSY_SDRAM_BSS g_granular_capture_l[kGranularCaptureSamples];
float DSY_SDRAM_BSS g_granular_capture_r[kGranularCaptureSamples];
// GranularEngine's own interleaved 16-bit copy of whatever it's playing
// (see GranularEngine::SetSourceShadow()) -- rebuilt on every SetSource().
int16_t DSY_SDRAM_BSS g_granular_shadow[kGranularCaptureSamples * 2];

// Shared between Ui (which starts/stops recording on Button2 press/
// release -- see Ui::HandleButton2()) and AudioCallback() (which actually
// writes live input samples in while true). volatile for the same
// ISR/main-loop-shared reason as every other cross-context flag in this
// file (g_encoder_pos etc.) -- Ui also clears write_pos to 0 right before
// setting this true, arming a fresh recording.
volatile bool   g_granular_capturing        = false;
volatile size_t g_granular_capture_write_pos = 0;

// The sampler engines' SDRAM arenas -- one Kit/Sound's worth of sample
// audio each (Ui::TriggerLoadSampleSynthKit() owns the bump-allocator
// loop that fills them from WAV files on load). 1,600,000 samples per
// channel (~33s @ 48kHz) each: real one-shot kits (EP-133 exports) run
// past 20s, and the factory Upright Piano multisample is ~29s. Stored
// 16-bit, so both engines' arenas together take the same 12.8MB the one
// float arena used to. Rows: Voice L, Voice R, Drum L, Drum R. The pack
// importer borrows the whole block as two float scratch buffers (rows
// 0-1 and rows 2-3), see Ui::TriggerSampleSynthPackImport().
constexpr size_t kSampleSynthArenaSamples = 1600000;
alignas(4) int16_t DSY_SDRAM_BSS g_sample_synth_arena[4][kSampleSynthArenaSamples];

// SampleSynth's own dedicated capture buffer -- same "Direct Record/
// Import/From Layer" pattern as Grains' own g_granular_capture_l/r
// above, sized shorter (6s, not 10s) since this plays one-shots, not
// sustained/scanned texture.
constexpr size_t kSampleSynthCaptureSamples = 288000; // 6s @ 48kHz
float DSY_SDRAM_BSS g_sample_synth_capture_l[kSampleSynthCaptureSamples];
float DSY_SDRAM_BSS g_sample_synth_capture_r[kSampleSynthCaptureSamples];
volatile bool   g_sample_synth_capturing        = false;
volatile size_t g_sample_synth_capture_write_pos = 0;

TempoClock  tempo;
LooperLayer layers[kNumLayers];
Ui          ui;

// One Phaser per layer, in SDRAM because it's not small enough to live
// directly as a LooperLayer member in ordinary SRAM. Each layer's
// instance is fully independent (not shared) -- LooperLayer::Init()
// takes a pointer to it and owns calling Init() on it.

// ONE shared reverb bus for every layer, not one per layer -- up to 4
// simultaneous ReverbSc instances (by far the heaviest thing in this
// signal chain, ~386KB each) was enough real-time DSP cost in the worst
// case to starve the main loop/TIM5 badly enough to cause actual audio
// glitches and OLED corruption, not just UI lag. Every layer's
// Reverb-Send-scaled signal is summed (see LooperLayer::Process()'s
// reverb_send_out parameter) and run through this single instance once
// per sample in AudioCallback() -- see fx_reverb_size01 below for how
// its shared Size control works. The 13 big delay buffers this needs
// (~166KB) live in fx_reverb_storage below -- moved from SDRAM into
// plain SRAM to test a real hypothesis: this is a memory-bound hot
// loop (13 delay-line/allpass/lowpass stages reading/writing those
// arrays every sample), so if SDRAM's own per-access latency was the
// dominant cost, SRAM's lower latency should cut real CPU, with zero
// audio-quality change (same algorithm, same constants, bit-identical
// output). Room for this was freed by moving ExportWav()/ImportWav()'s
// own scratch buffers (~196KB, performance_store.cpp) the other way
// into SDRAM -- those only ever run with the audio engine suspended,
// so SDRAM's extra latency costs nothing there. fx_reverb_shared
// itself only holds small, constantly-touched bookkeeping state
// (DelayBuffer structs, the "amount" coefficients), so it stays a
// plain object -- see DattorroReverbStorage's own doc comment for why
// this split exists.
DattorroReverb        fx_reverb_shared;
DattorroReverbStorage fx_reverb_storage;

// ONE shared cross-feedback ("ping-pong") delay, same "one shared
// instance, fed by per-engine sends" architecture as fx_reverb_shared
// above -- every engine/layer/Bypass has its own Delay Send into the
// SAME delay, set from Global:Delay/DlyTone. Cheap: two delay-line
// reads/writes, a one-pole filter and a few multiplies per sample (see
// SharedDelay::Bus). 3s per channel, ~1.15MB of SDRAM for both.
SharedDelay::Bus DSY_SDRAM_BSS fx_delay;

// Master-bus filter -- applied once to the final mix (layers + their
// reverb, summed) rather than per-layer, so it's a plain Svf pair
// living in ordinary SRAM (tiny, no big internal buffer like the
// per-layer effects above) instead of needing SDRAM placement.
TptSvf     fx_master_filter_l, fx_master_filter_r;
FilterFade fx_master_filter_fade;

// The MIDI-played granular voice (see granular_engine.h -- monophonic,
// two overlapping-grain layers). Small enough (Grain/Adsr/Svf state, no
// big internal buffer of its own) to live in ordinary SRAM -- it doesn't
// own the captured audio, just points at whichever buffer holds one (see
// g_granular_source_l/r below).
GranularEngine DSY_DTCM_BSS granular;

// The MIDI-played 6-operator/10-voice DX7 clone (see dexed_synth.h --
// real msfa engine underneath, own oldest-note-steal voice pool). Small
// enough (Dx7Note is ~700 bytes/voice per Synth_Dexed's own build) to
// live in ordinary SRAM.
DexedSynth DSY_DTCM_BSS dexed;
// DXD-B: a second, identical engine (Global:DXD-B), and the bus both
// render into -- one filter, fold, limiter and set of sends for the
// pair (see DexedBus). `dexed` above is DXD-A.
DexedSynth DSY_DTCM_BSS dexed_b;
DexedBus DSY_DTCM_BSS   dexed_bus;

// Dexed Split page routing (see Ui::DexedSplitOn()). g_dexed_sent holds,
// per engine and incoming key, the note actually sent to that engine
// (after its octave shift), or -1 -- so the NoteOff always releases what
// the NoteOn started, even if the split point or an octave changed while
// the key was held.
static int8_t g_dexed_sent[2][128];

// Every note an engine plays -- the keyboard's, a track's, an arp's -- with
// the engine's octave shift. The split isn't here: it picks which engine a
// key from the keyboard goes to (see LiveKeyOn()); a track or an arp names
// its engine already, and an arp may range across the split.
static void DexedRoutedNoteOn(int engine, uint8_t note, uint8_t velocity)
{
    DexedSynth& d = engine == 1 ? dexed_b : dexed;
    int n = (int)note + 12 * ui.DexedOctave(engine);
    if(n < 0 || n > 127)
        return;
    int8_t& sent = g_dexed_sent[engine][note];
    if(sent >= 0 && sent != n)
        d.NoteOff((uint8_t)sent); // key struck again after an octave change
    sent = (int8_t)n;
    d.NoteOn((uint8_t)n, velocity);
}

static void DexedRoutedNoteOff(int engine, uint8_t note)
{
    int8_t& sent = g_dexed_sent[engine][note];
    if(sent < 0)
        return;
    (engine == 1 ? dexed_b : dexed).NoteOff((uint8_t)sent);
    sent = -1;
}

static void DexedRoutedAllNotesOff(int engine)
{
    (engine == 1 ? dexed_b : dexed).AllNotesOff();
    for(int i = 0; i < 128; i++)
        g_dexed_sent[engine][i] = -1;
}

// A divide-down string-machine/ensemble-organ instrument (see
// ensemble_synth.h -- daisysp::OscillatorBank per voice, Dexed's own
// voice-stealing pattern). Measured on real hardware at ~22-23% peak CPU
// for 8 voices + the shared Chorus, well within budget alongside
// Dexed/Grains/the looper.
EnsembleSynth DSY_DTCM_BSS ensemble;
// The Organ: a second EnsembleSynth set up with SetOrgan(true) -- nine
// sine drawbars instead of the divide-down bank. Ordinary SRAM: DTCM has
// no room for another chorus delay line, and the organ is cheap anyway.
EnsembleSynth organ;
// The Supersaw (see supersaw_synth.h). Ordinary SRAM, like the Organ.
SupersawSynth supersaw;

// A 10-voice polyphonic sample player (see sample_synth.h -- combines
// DexedSynth's own voice-stealing pattern with GranularEngine's
// pitch-tracking/clamp-at-ends buffer read). Ported from the `optimise`
// branch, where it was originally built alongside Dexed/Grains.
SampleSynth DSY_DTCM_BSS sample_synth;
// The Drum sampler (SMPDR): a second SampleSynth, so a Kit and a Voice
// Sound can play at the same time, each on its own MIDI channel.
SampleSynth DSY_DTCM_BSS sample_drum;

// Lets go of notes when they'd need more CPU than there is.
VoiceGuard g_voice_guard;
static NoteQueue g_note_queue;

// The engines above (and Dexed's FM lookup tables, see msfa/synth.h's
// TABLE_MEM) live in DTCMRAM -- see DSY_DTCM_BSS in itcm.h. Startup only
// zeroes ordinary .bss, so clear that section here, as the very first
// ITCM filled before any constructor runs: libDaisy's audio path and
// its DMA handler live there (see the linker script), and a constructor
// could reach them. A plain word loop, so no library call comes first.
// .preinit_array runs first in __libc_init_array, after SystemInit.
// Nothing the reset handler calls before that may be in ITCM: it runs
// memset and memcpy itself (tools/cpu_audit/check_boot.sh checks).
extern "C" uint32_t _sitcm_text_w[] __asm__("_sitcm_text");
extern "C" uint32_t _eitcm_text_w[] __asm__("_eitcm_text");
extern "C" uint32_t _siitcm_text_w[] __asm__("_siitcm_text");
static void CopyItcmEarly()
{
    const uint32_t* src = _siitcm_text_w;
    for(uint32_t* d = _sitcm_text_w; d < _eitcm_text_w; d++)
        *d = *src++;
    __DSB();
    __ISB();
}
__attribute__((section(".preinit_array"), used)) static void (*const g_itcm_preinit)() = &CopyItcmEarly;

// constructor (priority 101 runs before every default-priority global
// constructor), so every object there starts exactly as it would in .bss.
extern "C" uint32_t _sdtcmram_bss, _edtcmram_bss;
__attribute__((constructor(101))) static void ZeroDtcmBss()
{
    memset(&_sdtcmram_bss, 0,
           (size_t)((char*)&_edtcmram_bss - (char*)&_sdtcmram_bss));
}

// The same for DSY_D2_BSS (itcm.h). libDaisy only sets the D2 SRAM
// enable bits when DATA_IN_D2_SRAM is defined; access works without them
// (they mark the RAM as the CPU's, keeping D2 awake in low-power modes),
// but set all three here as the reference manual intends.
extern "C" uint32_t _sd2_bss, _ed2_bss;
__attribute__((constructor(101))) static void ZeroD2Bss()
{
    RCC->AHB2ENR |= RCC_AHB2ENR_D2SRAM1EN | RCC_AHB2ENR_D2SRAM2EN | RCC_AHB2ENR_D2SRAM3EN;
    (void)RCC->AHB2ENR; // read back so the enable lands before the memset
    memset(&_sd2_bss, 0, (size_t)((char*)&_ed2_bss - (char*)&_sd2_bss));
}

// See audio_engine.h.
volatile bool g_audio_suspended = false;
volatile bool g_seq_hold        = false;
volatile uint32_t g_loop_starts = 0;

// See audio_engine.h.
float g_grains_level  = 0.f;
float g_dexed_level   = 0.f;
float g_bypass_level  = 0.f;
float g_master_level  = 0.f;
GainRamp g_master_ramp; // Master Level, gliding (see gain_ramp.h)
float g_grains_clip_hold = 0.f;
float g_dexed_clip_hold  = 0.f;
float g_bypass_clip_hold = 0.f;
float g_master_clip_hold = 0.f;

// See audio_engine.h. daisy::CpuLoadMeter itself (libDaisy, pulled in
// transitively via daisy_pod.h) does the real measurement -- two
// separate instances rather than one, since GetAvgCpuLoad()'s own
// smoothing should run forever uninterrupted, but the peak reading
// needs its own periodic Reset() (see kCpuPeakResetSeconds below) and
// Reset() clears a CpuLoadMeter's avg_ right along with its min_/max_,
// so sharing one instance between both readings would reset the
// average too.
daisy::CpuLoadMeter g_cpu_meter_avg;
daisy::CpuLoadMeter g_cpu_meter_peak;
float               g_cpu_avg_load  = 0.f;
float               g_cpu_peak_load = 0.f;
float               g_cpu_shed_hold = 0.f;

// Same threshold/hold convention as LooperLayer's own clip_hold_ (see
// its doc comment) -- kept here rather than shared with it, since each
// one is reading a different signal.
constexpr float kMeterClipThreshold   = 1.f;
constexpr float kMeterClipHoldSeconds = 0.5f;
// How long the level bar takes to fall from a peak back toward silence
// -- real "peak meter" shape (instant attack, slow release), not a
// symmetric one-pole follower. A symmetric filter decays to ~1% within
// ~13 samples (~0.27ms @ 48kHz) either way, which is invisible on a
// ~30Hz OLED redraw for anything that isn't a continuous tone --
// exactly what made Grains' own bursty, gappy output (discrete grains
// separated by silence, depending on Fill/Gap) look like it barely
// moved even at a loud Mixer level: the bar had already decayed back to
// nothing between grain onsets, long before the next redraw ever read
// it. 300ms release is the same ballpark a real console VU meter uses.
constexpr float kMeterReleaseSeconds = 0.3f;

// Peak-hold level follower + clip-hold latch, shared shape for all 4 of
// the meters above -- factored out since it's the same lines x 4
// channels otherwise. Inlined in practice (DSY_ITCM_TEXT callers, tiny
// body), so this costs nothing over writing it out longhand each time.
// Last stage before the codec: untouched below 0.8 (-2 dB), then a
// tanh knee that rounds everything above smoothly into +-1.0, so turning
// the mix up can't hard-clip at the output. Costs a tanhf() only on the
// rare samples above the knee.
static inline float MasterSoftLimit(float x)
{
    constexpr float kKnee = 0.8f;
    float           a     = fabsf(x);
    if(a <= kKnee)
        return x;
    float y = kKnee + (1.f - kKnee) * FastTanh((a - kKnee) * (1.f / (1.f - kKnee)));
    return x < 0.f ? -y : y;
}

static inline void UpdateLevelMeter(float& level, float& clip_hold, float sample,
                                      float sample_rate)
{
    float mag = fabsf(sample);
    if(mag > level)
        level = mag; // instant attack -- always show the true peak right away
    else
        level -= level * (1.f / (kMeterReleaseSeconds * sample_rate)); // slow release
    if(mag >= kMeterClipThreshold)
        clip_hold = kMeterClipHoldSeconds;
    else if(clip_hold > 0.f)
        clip_hold -= 1.f / sample_rate;
}

// How often the peak CPU reading rolls over -- short enough that
// turning a knob/toggling a feature shows its own new peak within a
// few seconds, rather than that number staying stuck at whatever the
// worst moment was several minutes ago. GetAvgCpuLoad() is NOT reset on
// this timer (see g_cpu_meter_avg/g_cpu_meter_peak's own comment for
// why they're two separate instances) -- only the peak reading rolls.
constexpr float kCpuPeakResetSeconds    = 3.f; // back down soon after a burst ends
float           g_cpu_peak_reset_countdown = kCpuPeakResetSeconds;

// Call once at the very end of every AudioCallback() invocation --
// both the normal path and the g_audio_suspended early-return path (see
// their own call sites) -- so the reading stays live (correctly low)
// even across a Load/Save rather than freezing at whatever it was right
// before one started.
namespace Prof
{
float g_avg[kNumStages];
float g_peak[kNumStages];

void EndBlock(uint32_t cycles[kNumStages], uint32_t total, size_t size, float sample_rate)
{
    uint32_t staged = 0;
    for(int s = 0; s < kOther; s++)
        staged += cycles[s];
    cycles[kOther] = total > staged ? total - staged : 0;
    // Budget = the cycles one block may take: core clock x block length.
    float inv_budget = sample_rate / ((float)SystemCoreClock * (float)size);
    for(int s = 0; s < kNumStages; s++)
    {
        float load = (float)cycles[s] * inv_budget;
        g_avg[s] += (load - g_avg[s]) * 0.01f; // ~1.3 s smoothing at 64-sample blocks
        if(load > g_peak[s])
            g_peak[s] = load;
    }
}

void ResetPeaks()
{
    for(int s = 0; s < kNumStages; s++)
        g_peak[s] = 0.f;
}
} // namespace Prof

static inline void FinishCpuMeterBlock(size_t size, float sample_rate)
{
    g_cpu_meter_avg.OnBlockEnd();
    g_cpu_meter_peak.OnBlockEnd();
    g_cpu_avg_load  = g_cpu_meter_avg.GetAvgCpuLoad();
    g_cpu_peak_load = g_cpu_meter_peak.GetMaxCpuLoad();

    if(g_cpu_shed_hold > 0.f)
        g_cpu_shed_hold -= (float)size / sample_rate;
    g_cpu_peak_reset_countdown -= (float)size / sample_rate;
    if(g_cpu_peak_reset_countdown <= 0.f)
    {
        g_cpu_meter_peak.Reset();
        Prof::ResetPeaks();
        g_cpu_peak_reset_countdown = kCpuPeakResetSeconds;
    }
}

// Written only by ControlTimerCallback (a 1kHz TIM5 ISR, see below), read
// only by the main loop, which diffs each against its own "last seen"
// value to build a UiControlEvents delta every iteration (see ui.h's
// UiControlEvents comment for why encoder/button edges need this
// treatment).
volatile int32_t  g_encoder_pos         = 0; // cumulative encoder position
volatile uint32_t g_encoder_click_falls = 0;
volatile uint32_t g_btn1_releases       = 0;
volatile uint32_t g_btn2_releases       = 0;

// Each button's held duration as of the most recent tick it was still
// pressed -- see ui.h's UiControlEvents::btn1_held_ms/btn2_held_ms
// comment for why this can't just be Switch::TimeHeldMs() read from the
// main loop. Naturally "freezes" at the correct value the instant a
// button releases (the write below only happens while Pressed() is
// still true), and stays there until the next press starts updating it
// again.
volatile float    g_btn1_held_ms        = 0.f;
volatile float    g_btn2_held_ms        = 0.f;

// Same convention, for GranularParamPage::Filter's own live oscilloscope.
constexpr size_t kGranularScopeSamples = 1024;
static float DSY_SDRAM_BSS g_granular_scope_l[kGranularScopeSamples];
static size_t      g_granular_scope_write_pos = 0;

// Same convention, for Screen::Dexed's own live oscilloscope pages
// (Feedback/Brightness/EnvSpeed/Filter/Mix/FX) -- captures Dexed's own
// dry output (dexed_l), same "instrument's own signal, not the final
// mix" treatment as the Granular scope above, so each page's own knobs
// (Feedback amount, Brightness, etc.) visibly change Dexed's actual
// output shape without other layers/instruments cluttering the trace.
constexpr size_t kDexedScopeSamples = 1024;
static float DSY_SDRAM_BSS g_dexed_scope_l[kDexedScopeSamples];
static size_t      g_dexed_scope_write_pos = 0;

// Same convention, for Screen::Ensemble's own live oscilloscope pages.
constexpr size_t kEnsembleScopeSamples = 1024;
static float DSY_SDRAM_BSS g_ensemble_scope_l[kEnsembleScopeSamples];
static size_t      g_ensemble_scope_write_pos = 0;

// Same convention, for Screen::SampleSynth's own live oscilloscope pages.
constexpr size_t kSampleSynthScopeSamples = 1024;
static float DSY_SDRAM_BSS g_sample_synth_scope_l[kSampleSynthScopeSamples];
static size_t      g_sample_synth_scope_write_pos = 0;

// Same convention, for Global:Bypass's own scope -- the monitored input
// as heard (after Gain/Volume), silence while Bypass is off.
constexpr size_t kBypassScopeSamples = 1024;
static float DSY_SDRAM_BSS g_bypass_scope_l[kBypassScopeSamples];
static size_t      g_bypass_scope_write_pos = 0;

// Same convention, for Screen::Mixer's own oscilloscope page -- captures
// the actual final post-fader mix (after reverb/bypass/master filter/
// click/master volume), not any one instrument's own signal.
constexpr size_t kMasterScopeSamples = 1024;
static float DSY_SDRAM_BSS g_master_scope_l[kMasterScopeSamples];
static size_t      g_master_scope_write_pos = 0;

TimerHandle control_timer;

// Runs Debounce() on the encoder/buttons (and the knob ADC smoothing) at
// a guaranteed 1kHz, independent of whatever the main loop is doing --
// see ui.h's UiControlEvents comment. Cheap (a few GPIO/ADC reads), so
// safe to run from this low-priority timer ISR (see per/tim.cpp: TIM5
// is installed at NVIC priority 0x0f, i.e. below the audio DMA ISR).
// Sustain pedal (CC 64), handled here once for every keyboard engine
// rather than inside each: while an engine's pedal is down a key's
// NoteOff is held back (g_sus_held), and pedal up releases every held
// note whose key isn't still physically down. A key struck again while
// sustained just retriggers, and waits for the pedal again.
enum SustainEngine
{
    kSusGrains,
    kSusDexedA,
    kSusDexedB,
    kSusEnsemble,
    kSusOrgan,
    kSusSmpvo,
    kSusSmpdr,
    kSusSupersaw,
    kSusEngines
};
static bool g_sus_pedal[kSusEngines];
static bool g_sus_key_down[kSusEngines][128];
static bool g_sus_held[kSusEngines][128];

// Global:Duck's note source: every note it plays counts here, and the
// audio callback starts a dip when the count moves (see Duck::Envelope).
// `track` is the MIDI track the note belongs to (-1 = none: a key played
// straight to its engine, a grid preview).
static volatile uint32_t g_duck_note_triggers = 0;
// The rest belongs to the audio callback: this block's dip (0..1 per
// sample), each channel's amount for it, and the audio source's detector.
static float          g_duck_depth[256];
static bool           g_duck_dipping = false; // any of this block's g_duck_depth above 0
static float          g_duck_amount[Duck::kChannels];
static Duck::Envelope g_duck_envelope;
static Duck::Detector g_duck_detector;

// Home's Live FX (see live_fx.h): the whole mix, after the master filter.
// Its recording of the mix, 2.7 s of 16-bit stereo, is in SDRAM.
static constexpr uint32_t kLiveFxRingFrames = 1u << 17;
static int16_t DSY_SDRAM_BSS g_live_fx_ring[2][kLiveFxRingFrames];
static LiveFx                g_live_fx;
static bool           g_duck_layer_hit = false; // the source track crossed it last block
static void DuckNote(int track, int engine, uint8_t note)
{
    const Duck::Settings& d = ui.GetDuck();
    if(!d.on || Duck::IsAudioSource(d.source))
        return;
    const bool from_source = d.source < Duck::kSrcEngines
                                 ? track == d.source - Duck::kSrcTracks
                                 : engine == d.source - Duck::kSrcEngines;
    if(from_source && Duck::NoteDucks(d, note))
        g_duck_note_triggers = g_duck_note_triggers + 1;
}

static void StartNote(int e, uint8_t note, uint8_t velocity, int track)
{
    DuckNote(track, e, note);
    switch(e)
    {
        case kSusGrains: granular.NoteOn(note, velocity); break;
        case kSusDexedA: DexedRoutedNoteOn(0, note, velocity); break;
        case kSusDexedB: DexedRoutedNoteOn(1, note, velocity); break;
        case kSusEnsemble: ensemble.NoteOn(note, velocity); break;
        case kSusOrgan: organ.NoteOn(note, velocity); break;
        case kSusSmpvo: sample_synth.NoteOn(note, velocity); break;
        case kSusSmpdr: sample_drum.NoteOn(note, velocity); break;
        case kSusSupersaw: supersaw.NoteOn(note, velocity); break;
    }
}

static void StopNote(int e, uint8_t note)
{
    switch(e)
    {
        case kSusGrains: granular.NoteOff(note); break;
        case kSusDexedA: DexedRoutedNoteOff(0, note); break;
        case kSusDexedB: DexedRoutedNoteOff(1, note); break;
        case kSusEnsemble: ensemble.NoteOff(note); break;
        case kSusOrgan: organ.NoteOff(note); break;
        case kSusSmpvo: sample_synth.NoteOff(note); break;
        case kSusSmpdr: sample_drum.NoteOff(note); break;
        case kSusSupersaw: supersaw.NoteOff(note); break;
    }
}

// Every note goes through here: at once when the CPU has room for it, a few
// milliseconds later when it hasn't (see note_queue.h).
static void EngineNoteOn(int e, uint8_t note, uint8_t velocity, int track = -1)
{
    if(g_audio_suspended) // nothing plays, so there's no load to go by
        StartNote(e, note, velocity, track);
    else
        g_note_queue.On(e, note, velocity, track, System::GetNow());
}

static void EngineNoteOff(int e, uint8_t note)
{
    g_note_queue.Off(e, note);
}

// Also forgets anything the pedal was holding, so a panic or CC 123
// can't leave a note waiting for a pedal-up that releases it later.
static void EngineAllNotesOff(int e)
{
    g_note_queue.AllOff(e);
    switch(e)
    {
        case kSusGrains: granular.AllNotesOff(); break;
        case kSusDexedA: DexedRoutedAllNotesOff(0); break;
        case kSusDexedB: DexedRoutedAllNotesOff(1); break;
        case kSusEnsemble: ensemble.AllNotesOff(); break;
        case kSusOrgan: organ.AllNotesOff(); break;
        case kSusSmpvo: sample_synth.AllNotesOff(); break;
        case kSusSmpdr: sample_drum.AllNotesOff(); break;
        case kSusSupersaw: supersaw.AllNotesOff(); break;
    }
    for(int n = 0; n < 128; n++)
    {
        g_sus_key_down[e][n] = false;
        g_sus_held[e][n]     = false;
    }
}

static void SustainNoteOn(int e, uint8_t note, uint8_t velocity, int track = -1)
{
    g_sus_key_down[e][note] = true;
    g_sus_held[e][note]     = false;
    EngineNoteOn(e, note, velocity, track);
}

static void SustainNoteOff(int e, uint8_t note)
{
    g_sus_key_down[e][note] = false;
    if(g_sus_pedal[e])
        g_sus_held[e][note] = true;
    else
        EngineNoteOff(e, note);
}

static void SustainPedal(int e, bool down)
{
    if(down == g_sus_pedal[e])
        return;
    g_sus_pedal[e] = down;
    if(down)
        return;
    for(int n = 0; n < 128; n++)
    {
        if(!g_sus_held[e][n])
            continue;
        g_sus_held[e][n] = false;
        if(!g_sus_key_down[e][n])
            EngineNoteOff(e, (uint8_t)n);
    }
}

// The MIDI sequencer (Home's M1..M8) -- its 64KB of note events live in
// the D2 SRAM (see DSY_D2_BSS). Played from ControlTimerCallback(), below,
// against the loop position the audio callback publishes each block.
MidiSequencer DSY_D2_BSS sequencer;
// Its patterns that aren't playing (8 per track, 512KB) -- see
// MidiSequencer::Init().
static MidiSequencer::Event DSY_SDRAM_BSS
    g_seq_patterns[MidiSequencer::kTracks * MidiSequencer::kPatterns * MidiSequencer::kMaxEvents];

// Global:Export's Live mode (see live_export.h) -- it records into the
// undo buffers above, 16-bit stereo, 19.2s in each.
LiveExport g_live_export;
volatile uint32_t g_seq_tick       = 0;
volatile uint32_t g_seq_loop_ticks = 0;
volatile bool     g_seq_running    = false;
static volatile bool g_reel_still = false, g_reel_back = false; // see ReelSpeed()
volatile uint32_t g_seq_record_starts = 0; // count-ins finished, see Tick()
// MIDI clock in (see midi_clock.h): fed by the MIDI loop, followed by the
// audio callback while Global:Tempo's Clock is External.
static MidiClockIn g_clock_in;
// MIDI over the Seed's own USB port (usb_device.h): a computer sees a
// class-compliant MIDI device, and what it sends plays exactly as the
// MIDI IN jack does. In D2 RAM: its event queue is too big for the rest
// of internal RAM.
static DSY_D2_BSS MidiHandler<UsbMidiTransport> g_usb_midi;

// MIDI out over USB: what the groovebox sends (clock, the MIDI tracks'
// notes, and the MIDI IN jack's thru), collected through each 1 kHz tick
// and queued at its end (UsbFlush()), for the next USB frame. The Pod has no
// MIDI OUT jack (its TX pin is the encoder's click), so this is the only
// way out. IRQs off around the buffer: notes can come from the main loop
// too (a sequencer edit's note-off).
static uint8_t g_usb_out[512];
static size_t  g_usb_out_len = 0;

static void UsbOut(const uint8_t* bytes, size_t n)
{
    const uint32_t primask = __get_PRIMASK();
    __disable_irq();
    if(g_usb_out_len + n <= sizeof(g_usb_out))
    {
        memcpy(g_usb_out + g_usb_out_len, bytes, n);
        g_usb_out_len += n;
    }
    __set_PRIMASK(primask);
}

// MIDI bytes that can still be queued now: what's left of this tick's
// buffer, and of the USB queue (a SysEx byte takes 4/3 of a byte there).
static size_t UsbOutRoom()
{
    const size_t tick = sizeof(g_usb_out) - g_usb_out_len;
    const size_t usb  = UsbDevice::MidiTxFree() / 4 * 3;
    return tick < usb ? tick : usb;
}

static void UsbFlush()
{
    static uint8_t send[sizeof(g_usb_out)];
    const uint32_t primask = __get_PRIMASK();
    __disable_irq();
    const size_t n = g_usb_out_len;
    memcpy(send, g_usb_out, n);
    g_usb_out_len = 0;
    __set_PRIMASK(primask);
    // Only once a computer has the port configured: nobody would read it.
    if(n > 0 && UsbDevice::Connected())
        g_usb_midi.SendMessage(send, n);
}

// A MIDI track's note out, on its engine's channel (Omni sends on 1). The
// note-off goes on the channel its note-on did, even if the channel
// changed in between.
static uint8_t g_usb_note_ch[MidiSequencer::kTracks][128];

static int EngineMidiChannel(int e); // below, with the MIDI loop

static void UsbTrackNote(int track, int engine, uint8_t note, uint8_t velocity)
{
    if(track < 0 || track >= (int)MidiSequencer::kTracks || note > 127)
        return;
    uint8_t msg[3];
    if(velocity > 0)
    {
        const int ch                 = EngineMidiChannel(engine);
        g_usb_note_ch[track][note]   = (uint8_t)(ch < 0 ? 0 : ch);
        msg[0]                       = (uint8_t)(0x90 | g_usb_note_ch[track][note]);
        msg[2]                       = velocity;
    }
    else
    {
        msg[0] = (uint8_t)(0x80 | g_usb_note_ch[track][note]);
        msg[2] = 0;
    }
    msg[1] = note;
    UsbOut(msg, 3);
}

// The MIDI IN jack's channel messages, passed on to the computer. Not
// clock or Start/Stop: the groovebox sends its own (UsbClockOut()).
static void UsbThru(const MidiEvent& ev)
{
    static const uint8_t kStatus[] = {0x80, 0x90, 0xA0, 0xB0, 0xC0, 0xD0, 0xE0};
    uint8_t              msg[3];
    if(ev.type <= PitchBend)
        msg[0] = (uint8_t)(kStatus[ev.type] | (ev.channel & 0x0F));
    else if(ev.type == ChannelMode)
        msg[0] = (uint8_t)(0xB0 | (ev.channel & 0x0F));
    else
        return;
    msg[1] = ev.data[0] & 0x7F;
    msg[2] = ev.data[1] & 0x7F;
    UsbOut(msg, ev.type == ProgramChange || ev.type == ChannelPressure ? 2 : 3);
}

// MIDI clock out while Global:Tempo's Clock is Internal: Start when the
// loop starts (always from bar 1), 24 clocks a beat, Stop when it stops.
// Following someone else's clock (External) it sends none.
static void UsbClockOut(uint32_t tick, uint32_t loop_ticks, bool running);
volatile bool      g_ext_stopped  = false; // a MIDI Stop holds everything where it is
volatile uint32_t  g_seq_restarts = 0;     // a MIDI Start: the sequencer starts over
volatile uint32_t  g_seq_resumes  = 0;     // a MIDI Continue: it carries on from there
// Which engine a live key went to while a sequencer track had the
// keyboard (-1 = channel routing), so its NoteOff follows it even if the
// selection changed in between.
static int8_t g_seq_live_engine[128];
static int8_t g_seq_live_track[128];

// The arpeggiators (see arpeggiator.h): one per engine for playing live,
// one per MIDI track. A key (or a track's note) headed for an arp that's on
// goes to the arp instead, which plays the engine. g_arp_key remembers
// which keys went to an arp, so a key's NoteOff follows it even if the arp
// was switched in between; g_arp_note_engine which engine each arp note
// went to (+1, 0 = none), so its NoteOff does even if the track's engine
// changed.
static Arpeggiator g_arp;
static bool        g_arp_key[Arpeggiator::kInstances][128];
static int8_t      g_arp_note_engine[Arpeggiator::kInstances][128];

static int ArpEngine(int arp)
{
    return arp < Arpeggiator::kEngines ? arp : sequencer.GetEngine(arp - Arpeggiator::kEngines);
}

static void ArpNote(int arp, uint8_t note, uint8_t velocity)
{
    if(velocity > 0)
    {
        const int e = ArpEngine(arp);
        g_arp_note_engine[arp][note] = (int8_t)(e + 1);
        EngineNoteOn(e, note, velocity,
                     arp >= Arpeggiator::kEngines ? arp - Arpeggiator::kEngines : -1);
        if(arp >= Arpeggiator::kEngines) // a MIDI track's arp: the track's notes, out
            UsbTrackNote(arp - Arpeggiator::kEngines, e, note, velocity);
    }
    else
    {
        const int e = g_arp_note_engine[arp][note] > 0 ? g_arp_note_engine[arp][note] - 1 : ArpEngine(arp);
        g_arp_note_engine[arp][note] = 0;
        EngineNoteOff(e, note);
        if(arp >= Arpeggiator::kEngines)
            UsbTrackNote(arp - Arpeggiator::kEngines, e, note, 0);
    }
}

// A key for engine e, through arp `arp` if it's on (the engine's own, or a
// track's while it's selected), else straight to the engine.
static void KeyOn(int arp, int e, uint8_t note, uint8_t velocity)
{
    g_arp_key[arp][note] = g_arp.IsOn(arp);
    if(g_arp_key[arp][note])
        g_arp.KeyDown(arp, note, velocity);
    else
        SustainNoteOn(e, note, velocity,
                      arp >= Arpeggiator::kEngines ? arp - Arpeggiator::kEngines : -1);
}

static void KeyOff(int arp, int e, uint8_t note)
{
    if(g_arp_key[arp][note])
    {
        g_arp_key[arp][note] = false;
        g_arp.KeyUp(arp, note);
    }
    else
        SustainNoteOff(e, note);
}

// The computer editor's keyboard (editor.h, 22), in the control tick like
// the keys above: an engine through its own arp, or a MIDI track as the
// keyboard plays one selected on Home -- its engine through its arp, and
// recorded when it's armed. A track's key remembers its engine, so the
// key lets go of the engine it started even if the track's changed since.
static int8_t g_ed_track_engine[MidiSequencer::kTracks][128];
static void EditorKey(int kind, int target, int note, int velocity)
{
    if(note < 0 || note > 127)
        return;
    if(kind == 0 && target >= 0 && target < kSusEngines)
    {
        if(velocity > 0)
            KeyOn(target, target, (uint8_t)note, (uint8_t)velocity);
        else
            KeyOff(target, target, (uint8_t)note);
    }
    else if(kind == 1 && target >= 0 && target < MidiSequencer::kTracks)
    {
        const int arp = Arpeggiator::TrackArp(target);
        if(velocity > 0)
        {
            const int e                      = sequencer.GetEngine(target);
            g_ed_track_engine[target][note] = (int8_t)e;
            KeyOn(arp, e, (uint8_t)note, (uint8_t)velocity);
            sequencer.OnLiveNote(target, (uint8_t)note, (uint8_t)velocity);
        }
        else if(g_ed_track_engine[target][note] >= 0)
        {
            KeyOff(arp, g_ed_track_engine[target][note], (uint8_t)note);
            sequencer.OnLiveNote(target, (uint8_t)note, 0);
            g_ed_track_engine[target][note] = -1;
        }
    }
}

// A key from the keyboard for engine e (its MIDI channel). With the Dexed
// Split on, DXD-A takes the keys below the split note and DXD-B the rest --
// before any arp, so an arp plays from its side's keys but can range across
// the split. g_split_skipped remembers a key the split kept from an engine,
// so its NoteOff is kept from it too, even if the split moved meanwhile.
static bool g_split_skipped[2][128];
static void LiveKeyOn(int e, uint8_t note, uint8_t velocity)
{
    if(e == kSusDexedA || e == kSusDexedB)
    {
        const int  d    = e == kSusDexedB ? 1 : 0;
        const bool skip = ui.DexedSplitOn()
                          && (d == 0 ? note >= ui.DexedSplitNote() : note < ui.DexedSplitNote());
        g_split_skipped[d][note] = skip;
        if(skip)
            return; // the other engine's side of the split
    }
    KeyOn(e, e, note, velocity);
}

static void LiveKeyOff(int e, uint8_t note)
{
    if(e == kSusDexedA || e == kSusDexedB)
    {
        const int d = e == kSusDexedB ? 1 : 0;
        if(g_split_skipped[d][note])
        {
            g_split_skipped[d][note] = false;
            return;
        }
    }
    KeyOff(e, e, note);
}

// The arps' clock: the loop position while the looper runs (so steps land
// on its beat grid), else free-running at the tempo. The clock comes in as
// read once for the whole interrupt -- the same reading the sequencer got
// (see ControlTimerCallback()).
// back: the tape reel's taking the song backwards; the arps step on with it.
static void ArpTick(uint32_t seq_tick, uint32_t loop_ticks, bool seq_running, bool back)
{
    static uint64_t tick         = 0;
    static uint32_t prev         = 0;
    static bool     was_running  = false;
    static float    frac         = 0.f;
    static uint32_t last_count   = System::GetTick();
    // Timed by the clock, not by counting calls: TIM5 runs at 2x what its
    // period assumes (libDaisy clocks timers at 2x PCLK1), so this is
    // called about 2000 times a second, not 1000. The raw timer count, not
    // System::GetUs(): that's the count divided down, so it wraps every
    // ~18s at an odd value and a difference across the wrap is garbage.
    const uint32_t now_count = System::GetTick();
    const float    dt_us     = (float)(now_count - last_count) * 1e6f / (float)System::GetTickFreq();
    last_count               = now_count;
    if(seq_running && loop_ticks > 0)
    {
        const uint32_t t = seq_tick;
        if(!was_running)
        {
            // Onto the loop's grid: the next loop's worth up, plus here.
            tick = (tick / loop_ticks + 1) * loop_ticks + t;
            prev = t;
        }
        uint32_t d = t >= prev ? t - prev : t + loop_ticks - prev;
        if(back)
            d = (loop_ticks - d) % loop_ticks;
        if(d > loop_ticks / 2)
            // A jump back (a load), not time passing: onto the
            // loop's grid again from here, still counting forwards.
            tick = (tick / loop_ticks + 1) * loop_ticks + t;
        else
            tick += d;
        prev = t;
    }
    else
    {
        frac += tempo.GetBpm() * (float)Arpeggiator::kPpq / 60e6f * dt_us;
        const uint32_t whole = (uint32_t)frac;
        tick += whole;
        frac -= (float)whole;
    }
    was_running = seq_running && loop_ticks > 0;
    // Each track's arp follows its pattern, and falls silent when the
    // track stops playing or the looper's turned off (a latched chord would
    // carry on otherwise). Played live it still arps, looper on or off.
    static bool     track_was_playing[MidiSequencer::kTracks] = {};
    static uint32_t track_pos[MidiSequencer::kTracks]         = {};
    static bool     seq_was_running                           = false;
    if(seq_was_running && !seq_running)
        for(int t = 0; t < MidiSequencer::kTracks; t++)
            g_arp.Stop(Arpeggiator::TrackArp(t));
    seq_was_running = seq_running;
    for(int t = 0; t < MidiSequencer::kTracks; t++)
    {
        g_arp.SetPlayingPattern(t, sequencer.GetPattern(t));
        const MidiSequencer::State st = sequencer.GetState(t);
        const bool playing = st == MidiSequencer::State::Playing || st == MidiSequencer::State::Recording;
        if(track_was_playing[t] && !playing)
            g_arp.Stop(Arpeggiator::TrackArp(t));
        track_was_playing[t] = playing;
        // Back at the track's top: its arp's pattern starts over too.
        const uint32_t pos = sequencer.GetPosTicks(t);
        if(seq_running && !back && playing && pos < track_pos[t])
            g_arp.TrackLoopStart(t);
        track_pos[t] = pos;
    }
    // The sustain pedal, for Chord mode (an arp's own notes don't hold).
    for(int a = 0; a < Arpeggiator::kInstances; a++)
        g_arp.SetPedal(a, g_sus_pedal[ArpEngine(a)]);
    g_arp.Tick(tick, true, System::GetNow());
}

// The MIDI grid's preview (see Ui::PreviewSeq()): the note under the
// cursor (on a chord track, the chord it plays), sounded for kPreviewMs straight on the track's engine -- not its
// arp, so it's the pitch itself that's heard. A new one cuts the last.
static void GridPreview()
{
    static constexpr uint32_t kPreviewMs = 250;
    static uint32_t           seen       = 0;
    static int                engine = -1, count = 0;
    static uint8_t            notes[Arpeggiator::kMaxChordNotes];
    const auto                stop = [&] {
        for(int i = 0; engine >= 0 && i < count; i++)
            EngineNoteOff(engine, notes[i]);
        engine = -1;
    };
    static uint32_t           off_at = 0;
    const uint32_t            now    = System::GetNow();
    const uint32_t            seq    = ui.PreviewSeq();
    if(seq != seen)
    {
        seen = seq;
        stop();
        int vel;
        count = ui.GetPreview(&engine, notes, &vel);
        if(engine < 0 || engine >= kSusEngines)
            engine = -1;
        else
        {
            for(int i = 0; i < count; i++)
                EngineNoteOn(engine, notes[i], (uint8_t)vel);
            off_at = now + kPreviewMs;
        }
    }
    else if(engine >= 0 && (int32_t)(now - off_at) >= 0)
        stop();
}

// A track's note: through the track's arp if its pattern has one on.
static bool g_seq_arp_note[MidiSequencer::kTracks][128];
static void SeqNote(int track, int engine, uint8_t note, uint8_t velocity)
{
    const int arp = Arpeggiator::TrackArp(track);
    // The arp onto the pattern playing before its notes reach it -- a new
    // pattern's first notes come in the same tick as the switch, before
    // ArpTick() would catch up (and silence them).
    g_arp.SetPlayingPattern(track, sequencer.GetPattern(track));
    if(velocity > 0)
    {
        g_seq_arp_note[track][note] = g_arp.IsOn(arp);
        if(g_seq_arp_note[track][note])
            // A chord's notes land together.
            g_arp.KeyDown(arp, note, velocity, true, sequencer.GetTranspose(track));
        else
        {
            EngineNoteOn(engine, note, velocity, track);
            UsbTrackNote(track, engine, note, velocity);
        }
    }
    else if(g_seq_arp_note[track][note])
    {
        g_seq_arp_note[track][note] = false;
        g_arp.KeyUp(arp, note, true);
    }
    else
    {
        EngineNoteOff(engine, note);
        UsbTrackNote(track, engine, note, 0);
    }
}

// An engine's MIDI channel, 0-15, or -1 for Omni (see Ui::Get*MidiChannel()).
static int EngineMidiChannel(int e)
{
    switch(e)
    {
        case kSusGrains: return ui.GetGranularMidiChannel();
        case kSusDexedA: return ui.GetDexedMidiChannel();
        case kSusDexedB: return ui.GetDexedBMidiChannel();
        case kSusEnsemble: return ui.GetEnsembleMidiChannel();
        case kSusOrgan: return ui.GetOrganMidiChannel();
        case kSusSmpvo: return ui.GetSampleSynthMidiChannel();
        case kSusSmpdr: return ui.GetSampleDrumMidiChannel();
        case kSusSupersaw: return ui.GetSupersawMidiChannel();
    }
    return -1;
}

// What CC 64 last said per engine (0 = nothing yet, 1 = up, 2 = down),
// before Global:MIDI's Reversed flips it. Kept raw so flipping the
// setting re-applies at once, and "nothing yet" stays up either way --
// a reversed pedal at rest sends nothing until it is first pressed.
static uint8_t g_sus_raw[kSusEngines];
static uint8_t g_sus_raw_any; // same, any channel -- the page's readout
static bool    g_sus_reversed;

static bool SustainDown(uint8_t raw)
{
    return raw != 0 && ((raw == 2) != g_sus_reversed);
}

// The editor keyboard's wheels and pedal (editor.h, 23): for the one
// engine it plays, or a track's engine, as a keyboard's on that engine's
// MIDI channel would be -- but no other engine sharing the channel.
static void EditorControl(int kind, int target, int what, int value)
{
    int e = -1;
    if(kind == 0 && target >= 0 && target < kSusEngines)
        e = target;
    else if(kind == 1 && target >= 0 && target < MidiSequencer::kTracks)
        e = sequencer.GetEngine(target);
    if(e < 0 || e >= kSusEngines)
        return;
    if(what == 0) // pitch bend, 0..16383 (Grains has none)
    {
        const uint16_t raw = (uint16_t)(value > 16383 ? 16383 : value);
        switch(e)
        {
            case kSusDexedA: dexed.SetPitchBend14bit(raw); break;
            case kSusDexedB: dexed_b.SetPitchBend14bit(raw); break;
            case kSusEnsemble: ensemble.SetPitchBend14bit(raw); break;
            case kSusOrgan: organ.SetPitchBend14bit(raw); break;
            case kSusSmpvo: sample_synth.SetPitchBend14bit(raw); break;
            case kSusSmpdr: sample_drum.SetPitchBend14bit(raw); break;
            case kSusSupersaw: supersaw.SetPitchBend14bit(raw); break;
        }
    }
    else if(what == 1) // mod wheel (Grains has none)
    {
        const float v = (float)(value & 0x7F) / 127.f;
        switch(e)
        {
            case kSusDexedA: dexed.SetModWheel01(v); break;
            case kSusDexedB: dexed_b.SetModWheel01(v); break;
            case kSusEnsemble: ensemble.SetModWheel01(v); break;
            case kSusOrgan: organ.SetModWheel01(v); break;
            case kSusSmpvo: sample_synth.SetModWheel01(v); break;
            case kSusSmpdr: sample_drum.SetModWheel01(v); break;
            case kSusSupersaw: supersaw.SetModWheel01(v); break;
        }
    }
    else if(what == 2) // sustain pedal, as CC 64 (see the MIDI loop)
    {
        const uint8_t raw = (value & 0x7F) >= 64 ? 2 : 1;
        g_sus_raw_any     = raw;
        g_sus_raw[e]      = raw;
        SustainPedal(e, SustainDown(raw));
    }
    else if(what == 3) // the pedal let go: "nothing yet", up either way
    {
        g_sus_raw[e] = 0;
        SustainPedal(e, false);
    }
}

void ControlTimerCallback(void*)
{
#ifdef CPU_AUDIT
    g_audit_ticks++;
#endif
#ifdef CRASH_CATCH
    CrashTick();
#endif
    hw.ProcessAllControls();
    g_encoder_pos += hw.encoder.Increment();
    if(hw.encoder.FallingEdge())
        g_encoder_click_falls++;
    // Switch::TimeHeldMs()/Pressed()/FallingEdge() are only reliable when
    // checked at the same rate Debounce() runs (see Switch's own doc
    // comment) -- true here (this whole callback is that same guaranteed
    // 1kHz tick), unlike reading them from the main loop's own irregular
    // iteration rate. Capturing the held duration every tick it's still
    // pressed (not just at the FallingEdge tick itself, when Pressed()
    // has *already* gone false and TimeHeldMs() would already read 0) is
    // what makes g_btn1_held_ms/g_btn2_held_ms trustworthy after the
    // fact.
    if(hw.button1.Pressed())
        g_btn1_held_ms = hw.button1.TimeHeldMs();
    if(hw.button1.FallingEdge())
        g_btn1_releases++;
    if(hw.button2.Pressed())
        g_btn2_held_ms = hw.button2.TimeHeldMs();
    if(hw.button2.FallingEdge())
        g_btn2_releases++;

    // MIDI polled here rather than the main loop for the same reason
    // buttons are: this runs at a guaranteed, jitter-free 1kHz regardless
    // of whatever the main loop's OLED redraw (blocking I2C) is doing.
    // Polled from the main loop instead, a redraw stall could delay
    // draining the UART long enough that a very fast tap's NoteOn AND
    // NoteOff both end up sitting in the queue together, getting drained
    // in the same pass with no audio block ever seeing the note as held
    // in between -- silence instead of a short blip. Same reasoning
    // applies to pitch bend: smoother, evenly-spaced bend_ratio_ updates
    // read far more natural than whatever's left of them after being
    // bunched up behind an OLED write.
    hw.midi.Listen();
    g_usb_midi.Listen();
    // Triple-click panic from the encoder (see Ui::TakePanicRequest()):
    // the same release as a MIDI CC 123, on every engine and channel.
    if(ui.TakePanicRequest())
    {
        g_arp.StopAll();
        for(int e = 0; e < kSusEngines; e++)
            EngineAllNotesOff(e);
    }
    // -1 (Omni) matches any channel; otherwise the event's own 0-indexed
    // channel must match exactly -- see Ui::GetDexedMidiChannel()/
    // GetGranularMidiChannel()'s own doc comment. Read once per poll
    // (not once per event) since both can only change between UI
    // redraws anyway, not mid-event-queue.
    int dexed_ch        = ui.GetDexedMidiChannel();
    int dexed_b_ch      = ui.GetDexedBMidiChannel();
    int granular_ch     = ui.GetGranularMidiChannel();
    int ensemble_ch     = ui.GetEnsembleMidiChannel();
    int organ_ch        = ui.GetOrganMidiChannel();
    const int seq_track = ui.GetSeqLiveTrack();
    int sample_synth_ch = ui.GetSampleSynthMidiChannel();
    int sample_drum_ch  = ui.GetSampleDrumMidiChannel();
    int supersaw_ch     = ui.GetSupersawMidiChannel();
    // Per SustainEngine, for the note/pedal dispatch below.
    const int sus_ch[kSusEngines] = {granular_ch, dexed_ch,        dexed_b_ch,     ensemble_ch,
                                     organ_ch,    sample_synth_ch, sample_drum_ch, supersaw_ch};
    if(ui.IsPedalReversed() != g_sus_reversed)
    {
        g_sus_reversed = ui.IsPedalReversed();
        for(int e = 0; e < kSusEngines; e++)
            SustainPedal(e, SustainDown(g_sus_raw[e]));
    }
    // The MIDI IN jack and USB play the same way (see g_usb_midi).
    auto handle_event = [&](MidiEvent event) {
        if(event.type == NoteOn)
        {
            NoteOnEvent noteon = event.AsNoteOn();
            // A sequencer track selected on Home takes the keyboard: every
            // channel plays its engine, and it records if armed.
            if(seq_track >= 0 && noteon.note < 128)
            {
                const int e                  = sequencer.GetEngine(seq_track);
                g_seq_live_engine[noteon.note] = (int8_t)e;
                g_seq_live_track[noteon.note]  = (int8_t)seq_track;
                KeyOn(Arpeggiator::TrackArp(seq_track), e, noteon.note, noteon.velocity);
                sequencer.OnLiveNote(seq_track, noteon.note, noteon.velocity);
            }
            else
                for(int e = 0; e < kSusEngines; e++)
                    if(sus_ch[e] == -1 || noteon.channel == sus_ch[e])
                        LiveKeyOn(e, noteon.note, noteon.velocity);
        }
        else if(event.type == NoteOff)
        {
            NoteOffEvent noteoff = event.AsNoteOff();
            if(noteoff.note < 128 && g_seq_live_engine[noteoff.note] >= 0)
            {
                KeyOff(Arpeggiator::TrackArp(g_seq_live_track[noteoff.note]),
                       g_seq_live_engine[noteoff.note], noteoff.note);
                sequencer.OnLiveNote(g_seq_live_track[noteoff.note], noteoff.note, 0);
                g_seq_live_engine[noteoff.note] = -1;
            }
            else
                for(int e = 0; e < kSusEngines; e++)
                    if(sus_ch[e] == -1 || noteoff.channel == sus_ch[e])
                        LiveKeyOff(e, noteoff.note);
        }
        else if(event.type == PitchBend)
        {
            // Grains has no pitch bend input (see DESIGN.md's own MIDI
            // section) -- Dexed and Ensemble both read this.
            // PitchBendEvent::value is already roughly centered near 0
            // (see MidiEvent::AsPitchBend()'s own -8192 offset), not the
            // raw 0..16383 CC value Dx7Note::compute()/EnsembleSynth::
            // SetPitchBend14bit() itself expect -- re-center and clamp
            // back to that range here.
            PitchBendEvent pb = event.AsPitchBend();
            {
                int32_t raw = (int32_t)pb.value + 8192;
                raw         = raw < 0 ? 0 : (raw > 16383 ? 16383 : raw);
                if(dexed_ch == -1 || pb.channel == dexed_ch)
                    dexed.SetPitchBend14bit((uint16_t)raw);
                if(dexed_b_ch == -1 || pb.channel == dexed_b_ch)
                    dexed_b.SetPitchBend14bit((uint16_t)raw);
            }
            if(ensemble_ch == -1 || pb.channel == ensemble_ch)
            {
                int32_t raw = (int32_t)pb.value + 8192;
                raw         = raw < 0 ? 0 : (raw > 16383 ? 16383 : raw);
                ensemble.SetPitchBend14bit((uint16_t)raw);
            }
            if(organ_ch == -1 || pb.channel == organ_ch)
            {
                int32_t raw = (int32_t)pb.value + 8192;
                raw         = raw < 0 ? 0 : (raw > 16383 ? 16383 : raw);
                organ.SetPitchBend14bit((uint16_t)raw);
            }
            if(sample_synth_ch == -1 || pb.channel == sample_synth_ch)
            {
                int32_t raw = (int32_t)pb.value + 8192;
                raw         = raw < 0 ? 0 : (raw > 16383 ? 16383 : raw);
                sample_synth.SetPitchBend14bit((uint16_t)raw);
            }
            if(sample_drum_ch == -1 || pb.channel == sample_drum_ch)
            {
                int32_t raw = (int32_t)pb.value + 8192;
                raw         = raw < 0 ? 0 : (raw > 16383 ? 16383 : raw);
                sample_drum.SetPitchBend14bit((uint16_t)raw);
            }
            if(supersaw_ch == -1 || pb.channel == supersaw_ch)
            {
                int32_t raw = (int32_t)pb.value + 8192;
                raw         = raw < 0 ? 0 : (raw > 16383 ? 16383 : raw);
                supersaw.SetPitchBend14bit((uint16_t)raw);
            }
        }
        // CC 120-127 arrive as Channel Mode (the parser's type for them):
        // All Sound Off (120) and All Notes Off (123) are handled with the
        // Control Changes below; the rest stay unused, as before.
        else if(event.type == ControlChange
                || (event.type == ChannelMode && (event.data[0] == 120 || event.data[0] == 123)))
        {
            ControlChangeEvent cc = event.AsControlChange();
            if(cc.control_number == 1) // mod wheel
            {
                // Grains has no mod-wheel input. Dexed's own target is
                // always one of Pitch/Amp/EgBias (no Off); Ensemble's
                // own defaults to Off (see EnsembleSynth::ModWheelTarget's
                // own comment) -- both read the same raw CC1 value
                // regardless, each engine's own target picks whether/how
                // it does anything with it.
                if(dexed_ch == -1 || cc.channel == dexed_ch)
                    dexed.SetModWheel01((float)cc.value / 127.f);
                if(dexed_b_ch == -1 || cc.channel == dexed_b_ch)
                    dexed_b.SetModWheel01((float)cc.value / 127.f);
                if(ensemble_ch == -1 || cc.channel == ensemble_ch)
                    ensemble.SetModWheel01((float)cc.value / 127.f);
                if(organ_ch == -1 || cc.channel == organ_ch)
                    organ.SetModWheel01((float)cc.value / 127.f);
                // SampleSynth's own mod wheel drives a fixed pitch
                // vibrato (see SampleSynth::SetModWheel01()'s own
                // comment) -- no target concept to gate here, same as
                // Dexed's own always-on targets.
                if(sample_synth_ch == -1 || cc.channel == sample_synth_ch)
                    sample_synth.SetModWheel01((float)cc.value / 127.f);
                if(sample_drum_ch == -1 || cc.channel == sample_drum_ch)
                    sample_drum.SetModWheel01((float)cc.value / 127.f);
                if(supersaw_ch == -1 || cc.channel == supersaw_ch)
                    supersaw.SetModWheel01((float)cc.value / 127.f);
            }
            // CC 123 (All Notes Off) / CC 120 (All Sound Off) -- see
            // DexedSynth::AllNotesOff()'s own doc comment for why this
            // exists at all (confirmed on hardware: an Akai MPK Mini
            // Plus's own arpeggiator can leave a note stuck without
            // this, same root cause across every engine here since they
            // all share this same plain NoteOn/NoteOff dispatch).
            else if(cc.control_number == 123 || cc.control_number == 120)
            {
                for(int e = 0; e < kSusEngines; e++)
                    if(sus_ch[e] == -1 || cc.channel == sus_ch[e])
                    {
                        g_arp.Stop(e);
                        for(int t = 0; t < MidiSequencer::kTracks; t++)
                            if(sequencer.GetEngine(t) == e) // its tracks' arps too
                                g_arp.Stop(Arpeggiator::TrackArp(t));
                        EngineAllNotesOff(e);
                    }
            }
            // Sustain pedal: down at 64 and above, the usual MIDI split
            // (flipped by Global:MIDI's Reversed, see SustainDown()).
            else if(cc.control_number == 64)
            {
                uint8_t raw   = cc.value >= 64 ? 2 : 1;
                g_sus_raw_any = raw;
                for(int e = 0; e < kSusEngines; e++)
                    if(sus_ch[e] == -1 || cc.channel == sus_ch[e])
                    {
                        g_sus_raw[e] = raw;
                        SustainPedal(e, SustainDown(raw));
                    }
            }
            // Every other CC turns a setting: the standard map or a
            // learned knob, applied by the UI (see ui_midicc.cpp).
            else
                ui.PushMidiCc(cc.channel, cc.control_number, cc.value);
        }
        // MIDI clock and transport, stamped as they're read (this runs
        // once a millisecond, so to within 1 ms).
        else if(event.type == SystemRealTime)
        {
            switch(event.srt_type)
            {
                case daisy::TimingClock: g_clock_in.OnClock(System::GetTick()); break;
                case daisy::Start: g_clock_in.OnStart(); break;
                case daisy::Continue: g_clock_in.OnContinue(); break;
                case daisy::Stop: g_clock_in.OnStop(); break;
                default: break;
            }
        }
        else if(event.type == SystemCommon && event.sc_type == daisy::SongPositionPointer)
            g_clock_in.OnSongPosition(event.AsSongPositionPointer().position);
        else if(event.type == SystemCommon && event.sc_type == daisy::SystemExclusive)
            Editor::Push(event.sysex_data, event.sysex_message_len); // the computer editor's
    };
    while(hw.midi.HasEvents())
    {
        const MidiEvent event = hw.midi.PopEvent();
        UsbThru(event);
        handle_event(event);
    }
    while(g_usb_midi.HasEvents())
        handle_event(g_usb_midi.PopEvent());
    ui.SetPedalState(g_sus_raw_any == 0 ? -1 : (SustainDown(g_sus_raw_any) ? 1 : 0));

    // The sequencer, after the live notes so a note recorded this tick is
    // already in place.
    // The published clock, read once for both: the audio callback can
    // preempt this interrupt, and read twice the arps could see the next
    // tick before the sequencer -- a bar's first step played before the
    // sequencer had sent the bar's chord, the old chord on the bar line.
    const uint32_t seq_tick    = g_seq_tick;
    const uint32_t seq_loop    = g_seq_loop_ticks;
    // A MIDI Start while playing stops the sequencer for one tick, so it
    // starts over from bar 1; a Continue keeps its place.
    static uint32_t seen_restarts = 0, seen_resumes = 0;
    const bool      restart       = g_seq_restarts != seen_restarts;
    seen_restarts                 = g_seq_restarts;
    if(g_seq_resumes != seen_resumes)
    {
        seen_resumes = g_seq_resumes;
        sequencer.RequestResume();
    }
    const bool seq_running = g_seq_running && !restart;
    // Clock out first: a Start goes ahead of the notes on its first beat.
    UsbClockOut(seq_tick, seq_loop, seq_running);
    const bool reel_still = g_reel_still, reel_back = g_reel_back;
    sequencer.SetReel(reel_still, reel_back, ui.IsSongPlaying());
    sequencer.Tick(seq_tick, seq_loop, seq_running, g_seq_record_starts);
    ArpTick(seq_tick, seq_loop, seq_running && !reel_still, reel_back);
    GridPreview();
    if(g_audio_suspended)
        g_note_queue.Clear();
    else
        g_note_queue.Tick(System::GetNow()); // the notes that had to wait
    UsbFlush();
}

static void UsbClockOut(uint32_t tick, uint32_t loop_ticks, bool running)
{
    static bool     was_running = false;
    static uint32_t last        = 0;
    constexpr uint32_t kTicksPerClock = MidiSequencer::kPpq / 24;
    const bool     send   = !ui.IsClockExternal();
    const uint32_t clock  = tick / kTicksPerClock;
    const uint32_t clocks = loop_ticks / kTicksPerClock; // a loop's worth
    if(running && !was_running)
    {
        // Start, then the clock that marks its first beat.
        last = clock;
        if(send)
        {
            const uint8_t msg[2] = {0xFA, 0xF8};
            UsbOut(msg, 2);
        }
    }
    else if(!running && was_running)
    {
        if(send)
        {
            const uint8_t msg = 0xFC;
            UsbOut(&msg, 1);
        }
    }
    else if(running && clocks > 0 && clock != last)
    {
        // Every clock passed since the last tick (the loop wraps). A jump
        // further than that (a load) moves the beat, it doesn't play it.
        const uint32_t passed = (clock + clocks - last) % clocks;
        last                  = clock;
        if(send && passed <= 2)
            for(uint32_t i = 0; i < passed; i++)
            {
                const uint8_t msg = 0xF8;
                UsbOut(&msg, 1);
            }
    }
    was_running = running;
}

// Global:Tempo's Clock External, once per audio block (see midi_clock.h):
// the tempo follows the sender's while no audio is held or recording;
// Start goes to bar 1, Stop holds everything where it is, Continue carries
// on; and the loop is trimmed onto the sender's position while the tempos
// match. Returns the trim for the block's speed.
volatile bool g_clock_receiving = false; // for Global:Tempo's EXT
// The following itself: out of line, and so out of ITCM, as it's once a
// block and only with Clock External.
__attribute__((noinline)) static float FollowExternal(ClockFollow& follow, float project_speed)
{
    bool recording = false;
    for(int L = 0; L < kNumLayers; L++)
    {
        const LayerState st = layers[L].GetState();
        recording = recording || st == LayerState::Recording || st == LayerState::Overdubbing
                    || st == LayerState::ArmedCountIn || st == LayerState::ArmedOverdubCountIn;
    }
    ClockFollow::In fi;
    fi.s          = g_clock_in.Read();
    fi.now_tick   = System::GetTick();
    fi.tick_freq  = g_clock_in.TickFreq();
    fi.own_bpm    = tempo.GetBpm();
    fi.own_beats  = tempo.GetLoopBeats();
    fi.loop_beats = tempo.GetBars() * TempoClock::kBeatsPerBar;
    fi.tempo_free = !tempo.IsLocked() && !recording;
    fi.trim_ok    = project_speed == 1.f;
    const ClockFollow::Out o = follow.Update(fi);
    g_clock_receiving        = o.receiving;

    if(o.set_bpm)
    {
        tempo.SetBpm(o.bpm);
        tempo.SetBars(tempo.GetBars()); // a slower tempo fits fewer (see MaxBarsForBpm())
    }
    if(o.transport == ClockFollow::kStop)
        g_ext_stopped = true;
    else if(o.transport == ClockFollow::kStart)
    {
        g_ext_stopped  = false;
        g_seq_restarts = g_seq_restarts + 1;
    }
    else if(o.transport == ClockFollow::kContinue)
    {
        if(g_ext_stopped)
            g_seq_resumes = g_seq_resumes + 1;
        g_ext_stopped = false;
    }
    if(o.jump)
    {
        // Every audio track by the same distance.
        const float spb    = 60.f / tempo.GetBpm() * tempo.GetSampleRate();
        const float target = (float)o.jump_beats * spb;
        const float delta  = target - (float)tempo.GetLoopBeats() * spb;
        for(int L = 0; L < kNumLayers; L++)
        {
            if(!layers[L].HasContent())
                continue;
            const double len = (double)layers[L].GetRecordedLength();
            double pos = o.transport == ClockFollow::kStart ? (double)target : layers[L].GetPlayPosRaw() + (double)delta;
            while(pos >= len)
                pos -= len;
            while(pos < 0.0)
                pos += len;
            layers[L].SetPlayPosRaw(pos);
        }
        tempo.SetPhaseToPosition(target);
    }
    return o.trim;
}

static float FollowMidiClock(float project_speed)
{
    static ClockFollow follow;
    static bool        was_ext = false;
    const bool         ext     = ui.IsClockExternal();
    if(ext != was_ext)
    {
        was_ext = ext;
        follow.Reset();
        g_ext_stopped = false;
    }
    if(!ext)
    {
        g_clock_receiving = false;
        return 1.f;
    }
    return FollowExternal(follow, project_speed);
}

// The tape reel (Global:Speed, see tape_reel.h), once per block while it's
// in use: the block's speed, the loops told of it, and the engines' clock
// held while the tape's still or going backwards. Out of ITCM, as it's
// seldom used.
static TapeReel  g_reel;
static uint32_t  g_reel_seen = 0; // the encoder's detents taken so far
static inline bool ReelIdle(TapeReel::Mode mode) { return g_reel.Idle(mode) && ui.GetReelClicks() == g_reel_seen; }
// Loop starts gone back over while a song plays: they don't count, and
// nothing changes on them, when they come round again.
static uint32_t  g_reel_passed_back = 0;
// Back at 1x from another speed, the loops go back onto whole samples, for a
// straight copy, and the song's position with them.
__attribute__((noinline)) static void LoopsToWholeSamples()
{
    bool nudged = false;
    for(int L = 0; L < kNumLayers; L++)
    {
        const LayerState st = layers[L].GetState();
        if(!layers[L].HasContent() || (st != LayerState::Playing && st != LayerState::Paused))
            continue;
        const double pos = layers[L].GetPlayPosRaw(), whole = floor(pos + 0.5);
        layers[L].SetPlayPosRaw(whole >= (double)layers[L].GetRecordedLength() ? 0.0 : whole);
        if(!nudged)
            tempo.Nudge(whole - pos);
        nudged = true;
    }
}

// Every engine's pitch as the tape's: at the song's speed, or the reel's
// (either way; down to very low as it stops).
__attribute__((noinline)) static void SetTapeRatio(float ratio)
{
    granular.SetTapeRatio(ratio);
    dexed.SetTapeRatio(ratio);
    dexed_b.SetTapeRatio(ratio);
    ensemble.SetTapeRatio(ratio);
    organ.SetTapeRatio(ratio);
    supersaw.SetTapeRatio(ratio);
    sample_synth.SetTapeRatio(ratio);
    sample_drum.SetTapeRatio(ratio);
    static float was = 1.f; // the song's speed back at 1x
    if(ratio == 1.f && was != 1.f && !LooperLayer::reel.on)
        LoopsToWholeSamples();
    was = ratio;
}

__attribute__((noinline)) static float ReelPitch(float speed)
{
    const float s = fabsf(speed);
    return s < 0.06f ? 0.06f : s;
}

// The engines' sound, and what they've sent to the reverb and delay, going
// as the tape stops: the loops' own does in LooperLayer::ReadReel().
__attribute__((noinline)) static void ReelFade(float* const* bufs, int n, size_t size)
{
    const float g0 = TapeReel::Loudness(LooperLayer::reel.from),
                dg = (TapeReel::Loudness(LooperLayer::reel.to) - g0) / (float)size;
    if(g0 == 1.f && dg == 0.f)
        return;
    for(int b = 0; b < n; b++)
        for(size_t i = 0; i < size; i++)
            bufs[b][i] *= g0 + dg * (float)i;
}

__attribute__((noinline)) static float ReelSpeed(TapeReel::Mode mode, float play, bool running, size_t size,
                                                 float sample_rate)
{
    const uint32_t turned = ui.GetReelClicks();
    const int      clicks = (int32_t)(turned - g_reel_seen);
    g_reel_seen           = turned;
    if(!running)
    {
        g_reel.Reset();
        LooperLayer::reel.on = false;
        g_reel_still = g_reel_back = false;
        return play;
    }
    if(g_reel.Begin(mode, play, clicks, size, sample_rate))
    {
        LooperLayer::reel.on = false;
        g_reel_still = g_reel_back = false;
        if(play == 1.f)
            LoopsToWholeSamples();
        return play;
    }
    LooperLayer::reel.on   = true;
    LooperLayer::reel.from = g_reel.From();
    LooperLayer::reel.to   = g_reel.To();
    const float speed      = g_reel.Speed();
    if(fabsf(speed) < 0.02f)
        g_reel_still = true;
    else if(fabsf(speed) > 0.05f)
        g_reel_still = false;
    g_reel_back = speed < 0.f;
    return speed;
}

__attribute__((noinline)) static TempoClock::TempoTick ReelStepBack(float speed)
{
    if(tempo.StepBack(-speed) && ui.IsSongPlaying())
        g_reel_passed_back++;
    return TempoClock::TempoTick{};
}

// The codec's DMA buffers sit in a deliberately non-cacheable RAM region
// (libDaisy's MPU setup), so every access to them is a slow bus round
// trip -- and the callback used to read in[] and read-add-write out[] once
// per layer/engine/stage, every sample. Instead the input is copied once
// into these DTCM buffers (zero-wait-state, CPU-only -- DMA never touches
// them), everything mixes into the DTCM output, and the result is copied
// to the codec's buffer once at the end of the block.
float DSY_DTCM_BSS g_fast_in[2][256];
float DSY_DTCM_BSS g_fast_out[2][256];

DSY_ITCM_TEXT
void AudioCallback(AudioHandle::InputBuffer  in_hw,
                   AudioHandle::OutputBuffer out_hw,
                   size_t                    size)
{
    const float* in_ptrs[2]  = {g_fast_in[0], g_fast_in[1]};
    float*       out_ptrs[2] = {g_fast_out[0], g_fast_out[1]};
    AudioHandle::InputBuffer  in  = in_ptrs;
    AudioHandle::OutputBuffer out = out_ptrs;

    static TempoClock::TempoTick ticks[256];
    static float                 click[256];
    // Every layer's Reverb-Send-scaled signal is summed here (see
    // LooperLayer::Process()'s reverb_send_out parameter), then run
    // through the ONE shared fx_reverb_shared once per sample below --
    // not once per layer any more, see fx_reverb_shared's comment.
    static float reverb_send_l[256];
    static float reverb_send_r[256];
    // Same idea, for the shared delay bus (fx_delay_l/r) further below.
    static float delay_send_l[256];
    static float delay_send_r[256];
    static float gran_l[256];
    static float gran_r[256];
    static float dexed_l[256];
    static float dexed_r[256];
    static float ensemble_l[256];
    static float ensemble_r[256];
    static float samp_l[256];
    static float samp_r[256];

    // Global:Duck (see duck.h). The dip for this block, g_duck_depth, is
    // worked out before any channel renders; DuckGain() turns it into one
    // channel's gain. A ducked channel renders its sends into the ch_*
    // buffers first, so DuckDone() can duck them with it.
    static float duck_gain[256];
    static float ch_rev_l[256], ch_rev_r[256], ch_dly_l[256], ch_dly_r[256];
    // A wet print (see Ui::StartSeqPrint()) has the shared delay and reverb
    // to itself, from its count-in on: every channel it doesn't print has
    // its sends faded out here (over 10 ms), and back in when it's done.
    static float print_others = 1.f; // the other channels' sends
    const int    print_layer  = ui.GetSeqPrintLayer();
    const bool   print_wet    = print_layer >= 0 && ui.GetSeqPrintWet();
    const float  others_from  = print_others;
    print_others += print_wet ? -0.125f : 0.125f;
    print_others = print_others < 0.f ? 0.f : print_others > 1.f ? 1.f : print_others;
    const bool others_held = others_from < 1.f || print_others < 1.f;
    // Which channels print; kept while the sends fade back in after it.
    static uint32_t print_channels = 0;
    if(print_wet)
    {
        print_channels = 0;
        for(int e = 0; e < MidiSequencer::kNumEngines; e++)
            if(ui.GetSeqPrintMask() & (1u << e))
                print_channels |= 1u << Duck::EngineChannel(e);
    }
    float send_from = 1.f, send_step = 0.f; // this channel's sends, for DuckDone()
    auto DuckGain = [&](int ch, size_t n) -> bool {
        const float a    = g_duck_dipping ? g_duck_amount[ch] : 0.f;
        const bool  held = others_held && (print_channels & (1u << ch)) == 0;
        send_from        = held ? others_from : 1.f;
        send_step        = held ? (print_others - others_from) / (float)n : 0.f;
        if(a <= 0.f && !held)
            return false; // nothing to do: the block runs as if Duck were off
        for(size_t i = 0; i < n; i++)
            duck_gain[i] = 1.f - a * g_duck_depth[i];
        return true;
    };
    auto DuckSends = [&](bool ducked, size_t n, float** rl, float** rr, float** dl, float** dr) {
        if(!ducked)
            return;
        for(size_t i = 0; i < n; i++)
            ch_rev_l[i] = ch_rev_r[i] = ch_dly_l[i] = ch_dly_r[i] = 0.f;
        *rl = ch_rev_l;
        *rr = ch_rev_r;
        *dl = ch_dly_l;
        *dr = ch_dly_r;
    };
    // The channel's dry signal through duck_gain, and its sends with it
    // onto the shared busses.
    // One copy in ITCM: left to the compiler it landed in QSPI (8 calls a
    // block, a loop each); inlined, the 8 copies filled the ITCM.
    auto DuckDone = [&](float* l, float* r, size_t n) __attribute__((noinline, section(".itcm_text"))) {
        for(size_t i = 0; i < n; i++)
        {
            const float g = duck_gain[i];
            l[i] *= g;
            r[i] *= g;
            const float s = g * (send_from + send_step * (float)i);
            reverb_send_l[i] += ch_rev_l[i] * s;
            reverb_send_r[i] += ch_rev_r[i] * s;
            delay_send_l[i] += ch_dly_l[i] * s;
            delay_send_r[i] += ch_dly_r[i] * s;
        }
    };

    const float sample_rate = hw.AudioSampleRate(); // needed by both paths below
    g_cpu_meter_avg.OnBlockStart();
    g_cpu_meter_peak.OnBlockStart();
    const uint32_t prof_start                  = Prof::Now();
    uint32_t       prof[Prof::kNumStages]      = {};
    uint32_t       prof_t                      = 0;

    if(g_audio_suspended)
    {
        g_reel.Reset();
        g_reel_seen          = ui.GetReelClicks();
        LooperLayer::reel.on = false;
        g_reel_still = g_reel_back = false;
        if(g_seq_hold) // a performance loading: the clock's stopped
        {
            g_seq_tick    = 0;
            g_seq_running = false;
        }
        for(size_t i = 0; i < size; i++)
        {
            out_hw[0][i] = 0.f;
            out_hw[1][i] = 0.f;
        }
        FinishCpuMeterBlock(size, sample_rate);
        return;
    }
    for(size_t i = 0; i < size; i++)
    {
        g_fast_in[0][i] = in_hw[0][i];
        g_fast_in[1][i] = in_hw[1][i];
    }
    UsbDevice::AudioRead(g_fast_in[0], g_fast_in[1], size); // a computer's audio joins Audio In

    // The dip: started by the note source (counted in DuckNote()), the
    // input crossing its threshold this block, or an audio track having
    // crossed it last block (the tracks render after the engines).
    {
        const Duck::Settings& duck = ui.GetDuck();
        static uint32_t       notes_seen = 0;
        const uint32_t        notes      = g_duck_note_triggers;
        int                   trig_at    = -1;
        if(notes != notes_seen)
        {
            notes_seen = notes;
            trig_at    = 0;
        }
        if(g_duck_layer_hit)
        {
            g_duck_layer_hit = false;
            trig_at          = 0;
        }
        if(duck.on && duck.source == Duck::kSrcInput)
        {
            const int hit = g_duck_detector.Process(in[0], in[1], size, sample_rate, duck.filter,
                                                    duck.thresh_db);
            if(trig_at < 0)
                trig_at = hit;
        }
        if(!duck.on)
            g_duck_envelope.Reset();
        g_duck_envelope.Render(g_duck_depth, size, sample_rate, duck.hold_ms,
                               Duck::ReleaseMs(duck, tempo.GetBpm()), duck.on ? trig_at : -1);
        g_duck_dipping = false;
        for(size_t i = 0; i < size && !g_duck_dipping; i++)
            g_duck_dipping = g_duck_depth[i] > 0.f;
        // Each channel's amount, none for the source's own channel.
        int src_ch = -1;
        if(duck.source < Duck::kSrcEngines)
            src_ch = Duck::EngineChannel(sequencer.GetEngine(duck.source - Duck::kSrcTracks));
        else if(duck.source < Duck::kSrcLayers)
            src_ch = Duck::EngineChannel(duck.source - Duck::kSrcEngines);
        else if(duck.source < Duck::kSrcInput)
            src_ch = Duck::kA1 + duck.source - Duck::kSrcLayers;
        else
            src_ch = Duck::kByp;
        for(int c = 0; c < Duck::kChannels; c++)
            g_duck_amount[c] = duck.on && c != src_ch ? duck.amount[c] : 0.f;
    }

    // Grains' Direct Record capture is applied further below, after
    // dexed_l/r are computed -- see g_granular_capturing's own comment
    // there for why.

    // Block-rate: tape-style multiplier on top of every layer's own Speed
    // and the tempo clock's own tick rate -- see Ui::GetProjectSpeed(),
    // TempoClock::Process(), LooperLayer::Process(). Read here, before
    // the loops below, since both need it.
    const float vari_speed    = ui.GetProjectSpeed(); // sample_rate already read above
    const TapeReel::Mode reel_mode = ui.GetReelMode();
    const bool           reel_idle = ReelIdle(reel_mode);
    float project_speed = vari_speed * FollowMidiClock(reel_idle ? vari_speed : 0.f); // (not trimmed meanwhile)

    // Skipped along with the loop layers below when Global:Looper is off
    // -- ResetPhase() (called once, right when it's switched off) already
    // leaves bar/beat position, count-in state, and the click envelope at
    // a clean bar-1-beat-1 rest state, and not calling Process() here is
    // what keeps it sitting there (frozen, not just paused) instead of
    // silently continuing to advance in the background while disabled.
    // A MIDI Stop (Clock External) holds it the same way, without the
    // reset, so a Continue picks up where it stopped.
    bool looper_enabled = ui.IsLooperEnabled() && !g_ext_stopped;
    if(!reel_idle)
        project_speed = ReelSpeed(reel_mode, vari_speed, looper_enabled, size, sample_rate);
    // The engines too, played live or from a track. Not the clock's trim:
    // a few cents, and it moves all the time.
    static float tape_ratio = 1.f;
    const float  engines_at = LooperLayer::reel.on ? ReelPitch(project_speed) : vari_speed;
    if(engines_at != tape_ratio)
    {
        tape_ratio = engines_at;
        SetTapeRatio(tape_ratio);
    }
    if(!ui.IsSongPlaying())
        g_reel_passed_back = 0;
    static uint8_t  live_wrap[256];
    static uint32_t live_prev_tick = 0;
    static bool     live_was_watching = false;
    const int       live_state = g_live_export.state;
    const bool      live_watch = live_state == LiveExport::kArmed
                            || live_state == LiveExport::kRecording;
    if(live_watch && !live_was_watching) // first block: nothing to compare yet
        live_prev_tick = tempo.GetLoopTick(MidiSequencer::kPpq);
    live_was_watching = live_watch;
    for(size_t i = 0; i < size; i++)
        live_wrap[i] = 0;
    for(size_t i = 0; i < size; i++)
    {
        out[0][i] = 0.f;
        out[1][i] = 0.f;
        reverb_send_l[i] = 0.f;
        reverb_send_r[i] = 0.f;
        delay_send_l[i]  = 0.f;
        delay_send_r[i]  = 0.f;

        if(looper_enabled)
        {
            ticks[i] = project_speed < 0.f ? ReelStepBack(project_speed) : tempo.Process(project_speed);
            click[i] = tempo.RenderClick(ticks[i]);
            if(ticks[i].record_start)
                g_seq_record_starts = g_seq_record_starts + 1;
            if(ticks[i].loop_start)
            {
                if(g_reel_passed_back > 0)
                {
                    g_reel_passed_back--;
                    ticks[i].loop_start = false;
                }
                else
                    g_loop_starts = g_loop_starts + 1;
            }
            // A live export starts, and counts its loops, where the loop
            // position wraps back to bar 1.
            if(live_watch)
            {
                uint32_t lt  = tempo.GetLoopTick(MidiSequencer::kPpq);
                live_wrap[i] = lt < live_prev_tick;
                live_prev_tick = lt;
            }
        }
        else
        {
            ticks[i] = TempoClock::TempoTick{};
            click[i] = 0.f;
        }
    }
    // The sequencer's clock, once per block (see sequencer.h).
    g_seq_loop_ticks = (uint32_t)tempo.GetBars() * TempoClock::kBeatsPerBar * MidiSequencer::kPpq;
    g_seq_tick       = looper_enabled ? tempo.GetLoopTick(MidiSequencer::kPpq) : 0;
    g_seq_running    = looper_enabled;

    // Skipped entirely when disabled from Global:Granular -- a real
    // compute saving, not just muting: gran_l/r stay at zero instead of
    // GranularEngine::Process() ever running.
    if(ui.IsGranularEnabled())
    {
        prof_t = Prof::Now();
        const bool ducked = DuckGain(Duck::kGr, size);
        float *    rl = reverb_send_l, *rr = reverb_send_r, *dl = delay_send_l, *dr = delay_send_r;
        DuckSends(ducked, size, &rl, &rr, &dl, &dr);
        granular.Process(size, gran_l, gran_r, rl, rr, dl, dr);
        if(ducked)
            DuckDone(gran_l, gran_r, size);
        prof[Prof::kGrains] = Prof::Now() - prof_t;
    }
    else
    {
        for(size_t i = 0; i < size; i++)
        {
            gran_l[i] = 0.f;
            gran_r[i] = 0.f;
        }
    }

    // Same for Granular's own oscilloscope (GranularParamPage::Filter),
    // and Screen::Mixer's own Grains level/clip meter -- same signal
    // either way, runs unconditionally so both correctly show silence
    // while Grains is off (gran_l already zeroed above in that case).
    for(size_t i = 0; i < size; i++)
    {
        g_granular_scope_l[g_granular_scope_write_pos] = gran_l[i];
        g_granular_scope_write_pos
            = (g_granular_scope_write_pos + 1) % kGranularScopeSamples;
        UpdateLevelMeter(g_grains_level, g_grains_clip_hold, gran_l[i], sample_rate);
    }

    // Skipped entirely when disabled from Global:Dexed -- same real
    // CPU-saving pattern as ui.IsGranularEnabled()/IsLooperEnabled()
    // above (a plain "don't call Process() at all", not just a mute).
    // Computed here, before the loop-layer block below, so dexed_l/r
    // are already valid when mixed_in is built from them.
    //
    // DXD-A and DXD-B each add into dexed_l/r at their own Level and Pan,
    // then the shared bus finishes the pair in place. The bus runs while
    // either engine is on; each engine only renders while its own is.
    {
        const bool a_on = ui.IsDexedEnabled();
        const bool b_on = ui.IsDexedBEnabled();
        for(size_t i = 0; i < size; i++)
        {
            dexed_l[i] = 0.f;
            dexed_r[i] = 0.f;
        }
        if(a_on || b_on)
        {
            prof_t      = Prof::Now();
            bool active = false;
            bool mono   = true;
            if(a_on)
            {
                active = dexed.Render(size, dexed_l, dexed_r) || active;
                mono   = mono && dexed.IsCentred();
            }
            if(b_on)
            {
                active = dexed_b.Render(size, dexed_l, dexed_r) || active;
                mono   = mono && dexed_b.IsCentred();
            }
            const bool ducked = DuckGain(Duck::kDxd, size);
            float *    rl = reverb_send_l, *rr = reverb_send_r, *dl = delay_send_l,
                  *dr = delay_send_r;
            DuckSends(ducked, size, &rl, &rr, &dl, &dr);
            dexed_bus.Process(size, dexed_l, dexed_r, mono, active, rl, rr, dl, dr);
            if(ducked)
                DuckDone(dexed_l, dexed_r, size);
            prof[Prof::kDexed] = Prof::Now() - prof_t;
        }
    }

    // Same for Dexed's own oscilloscope pages (see g_dexed_scope_l's own
    // comment above) -- captured after the enabled/disabled branch above
    // either way, so the scope just shows silence while Dexed's off.
    // Also feeds Screen::Mixer's own Dexed level/clip meter, same signal.
    for(size_t i = 0; i < size; i++)
    {
        g_dexed_scope_l[g_dexed_scope_write_pos] = dexed_l[i];
        g_dexed_scope_write_pos = (g_dexed_scope_write_pos + 1) % kDexedScopeSamples;
        UpdateLevelMeter(g_dexed_level, g_dexed_clip_hold, dexed_l[i], sample_rate);
    }

    // Skipped entirely when disabled from Global:Ensemble -- same real
    // CPU-saving pattern as ui.IsDexedEnabled() above.
    if(ui.IsEnsembleEnabled())
    {
        prof_t = Prof::Now();
        ensemble.SetClock((float)g_seq_tick / (float)MidiSequencer::kPpq, tempo.GetBpm(),
                          g_seq_running && !g_reel_still);
        const bool ducked = DuckGain(Duck::kEns, size);
        float *    rl = reverb_send_l, *rr = reverb_send_r, *dl = delay_send_l, *dr = delay_send_r;
        DuckSends(ducked, size, &rl, &rr, &dl, &dr);
        ensemble.Process(size, ensemble_l, ensemble_r, rl, rr, dl, dr);
        if(ducked)
            DuckDone(ensemble_l, ensemble_r, size);
        prof[Prof::kEnsemble] = Prof::Now() - prof_t;
    }
    else
    {
        for(size_t i = 0; i < size; i++)
        {
            ensemble_l[i] = 0.f;
            ensemble_r[i] = 0.f;
        }
    }

    // The Organ, the same way. Its own buffers only for the scope below;
    // it then joins ensemble_l/r, so every mix and capture point after
    // this carries both without listing the Organ separately. (Each
    // engine's Mixer meter reads its own pre-limiter level instead.)
    static float organ_l[256];
    static float organ_r[256];
    const bool   organ_on = ui.IsOrganEnabled();
    if(organ_on)
    {
        prof_t = Prof::Now();
        const bool ducked = DuckGain(Duck::kOrg, size);
        float *    rl = reverb_send_l, *rr = reverb_send_r, *dl = delay_send_l, *dr = delay_send_r;
        DuckSends(ducked, size, &rl, &rr, &dl, &dr);
        organ.Process(size, organ_l, organ_r, rl, rr, dl, dr);
        if(ducked)
            DuckDone(organ_l, organ_r, size);
        prof[Prof::kOrgan] = Prof::Now() - prof_t;
    }

    // Same for Ensemble's own oscilloscope pages (see g_ensemble_scope_l's
    // own comment above) -- whichever of Ensemble/Organ those pages are
    // editing, captured after the enabled/disabled branches either way,
    // so the scope just shows silence while it's off.
    const float* scope_src = ui.EnsembleScopeIsOrgan() ? organ_l : ensemble_l;
    const bool   scope_off = ui.EnsembleScopeIsOrgan() && !organ_on;
    for(size_t i = 0; i < size; i++)
    {
        g_ensemble_scope_l[g_ensemble_scope_write_pos] = scope_off ? 0.f : scope_src[i];
        g_ensemble_scope_write_pos = (g_ensemble_scope_write_pos + 1) % kEnsembleScopeSamples;
    }
    if(organ_on)
        for(size_t i = 0; i < size; i++)
        {
            ensemble_l[i] += organ_l[i];
            ensemble_r[i] += organ_r[i];
        }

    // The Supersaw, the same way as the Organ: its own buffers (for
    // printing), then onto ensemble_l/r. Its LFO gets the clock first: the
    // loop position while the looper runs, so a synced LFO sits on bar 1.
    static float ssw_l[256];
    static float ssw_r[256];
    const bool   ssw_on = ui.IsSupersawEnabled();
    if(ssw_on)
    {
        supersaw.SetClock((float)g_seq_tick / (float)MidiSequencer::kPpq, tempo.GetBpm(),
                          g_seq_running && !g_reel_still);
        prof_t = Prof::Now();
        const bool ducked = DuckGain(Duck::kSsw, size);
        float *    rl = reverb_send_l, *rr = reverb_send_r, *dl = delay_send_l, *dr = delay_send_r;
        DuckSends(ducked, size, &rl, &rr, &dl, &dr);
        supersaw.Process(size, ssw_l, ssw_r, rl, rr, dl, dr);
        if(ducked)
            DuckDone(ssw_l, ssw_r, size);
        prof[Prof::kSupersaw] = Prof::Now() - prof_t;
        for(size_t i = 0; i < size; i++)
        {
            ensemble_l[i] += ssw_l[i];
            ensemble_r[i] += ssw_r[i];
        }
    }

    // Skipped entirely when disabled from Global:SMPVO/SMPDR -- same
    // real CPU-saving pattern as ui.IsEnsembleEnabled() above. Voice
    // and Drum render separately (the scope shows whichever face is
    // open), then Drum is summed into samp_l/r.
    static float samp_drum_l[256];
    static float samp_drum_r[256];
    const bool smp_voice_on = ui.IsSampleVoiceEnabled();
    const bool smp_drum_on  = ui.IsSampleDrumEnabled();
    if(smp_voice_on)
    {
        prof_t = Prof::Now();
        const bool ducked = DuckGain(Duck::kSmv, size);
        float *    rl = reverb_send_l, *rr = reverb_send_r, *dl = delay_send_l, *dr = delay_send_r;
        DuckSends(ducked, size, &rl, &rr, &dl, &dr);
        sample_synth.Process(size, samp_l, samp_r, rl, rr, dl, dr);
        if(ducked)
            DuckDone(samp_l, samp_r, size);
        prof[Prof::kSampler] = Prof::Now() - prof_t;
    }
    else
        for(size_t i = 0; i < size; i++)
        {
            samp_l[i] = 0.f;
            samp_r[i] = 0.f;
        }
    if(smp_drum_on)
    {
        prof_t = Prof::Now();
        const bool ducked = DuckGain(Duck::kSmd, size);
        float *    rl = reverb_send_l, *rr = reverb_send_r, *dl = delay_send_l, *dr = delay_send_r;
        DuckSends(ducked, size, &rl, &rr, &dl, &dr);
        sample_drum.Process(size, samp_drum_l, samp_drum_r, rl, rr, dl, dr);
        if(ducked)
            DuckDone(samp_drum_l, samp_drum_r, size);
        prof[Prof::kSmpDrum] = Prof::Now() - prof_t;
    }

    // Same for the sampler's own oscilloscope pages -- captured either
    // way, so the scope just shows silence while that engine's off.
    const bool   smp_scope_drum = ui.SampleScopeIsDrum();
    const float* smp_scope_src  = smp_scope_drum ? samp_drum_l : samp_l;
    const bool   smp_scope_on   = smp_scope_drum ? smp_drum_on : smp_voice_on;
    for(size_t i = 0; i < size; i++)
    {
        g_sample_synth_scope_l[g_sample_synth_scope_write_pos] = smp_scope_on ? smp_scope_src[i] : 0.f;
        g_sample_synth_scope_write_pos
            = (g_sample_synth_scope_write_pos + 1) % kSampleSynthScopeSamples;
    }
    if(smp_drum_on)
        for(size_t i = 0; i < size; i++)
        {
            samp_l[i] += samp_drum_l[i];
            samp_r[i] += samp_drum_r[i];
        }

    if(LooperLayer::reel.on)
    {
        float* const bufs[] = {gran_l, gran_r, dexed_l, dexed_r, ensemble_l, ensemble_r, organ_l, organ_r,
                               ssw_l, ssw_r, samp_l, samp_r, reverb_send_l, reverb_send_r, delay_send_l, delay_send_r};
        ReelFade(bufs, 16, size);
    }

    // SampleSynth's own Direct Record capture -- same shape as Grains'
    // own g_granular_capturing block below, writing live input plus
    // every OTHER generated-audio engine (Dexed/Grains/Ensemble, not
    // SampleSynth's own samp_l/r -- that would be a self-capture
    // feedback loop, same reasoning as Grains' own capture excluding
    // gran_l/r).
    if(g_sample_synth_capturing)
    {
        for(size_t i = 0; i < size; i++)
        {
            if(g_sample_synth_capture_write_pos >= kSampleSynthCaptureSamples)
            {
                g_sample_synth_capturing = false;
                break;
            }
            g_sample_synth_capture_l[g_sample_synth_capture_write_pos]
                = in[0][i] + dexed_l[i] + gran_l[i] + ensemble_l[i];
            g_sample_synth_capture_r[g_sample_synth_capture_write_pos]
                = in[1][i] + dexed_r[i] + gran_r[i] + ensemble_r[i];
            g_sample_synth_capture_write_pos++;
        }
    }

    // Grains' Direct Record capture -- see g_granular_capturing's own
    // comment above. Writes live input PLUS Dexed's own generated audio
    // (not Grains' own gran_l/r -- that would be a self-capture feedback
    // loop, capturing Grains' output back into the very buffer it's
    // about to grain from) -- same "internally-generated audio should be
    // capturable, not just a physical patch cable" reasoning as
    // mixed_in below, just for Grains' own capture buffer instead of a
    // loop layer.
    if(g_granular_capturing)
    {
        for(size_t i = 0; i < size; i++)
        {
            if(g_granular_capture_write_pos >= kGranularCaptureSamples)
            {
                g_granular_capturing = false;
                break;
            }
            g_granular_capture_l[g_granular_capture_write_pos]
                = in[0][i] + dexed_l[i] + ensemble_l[i] + samp_l[i];
            g_granular_capture_r[g_granular_capture_write_pos]
                = in[1][i] + dexed_r[i] + ensemble_r[i] + samp_r[i];
            g_granular_capture_write_pos++;
        }
    }

    // Recording input is live input PLUS Grains/Dexed's own generated
    // audio, summed -- so playing either instrument while a layer is
    // actively recording captures it together with the live input, same
    // "always summed, no toggle" decision this project already made
    // before (Pad/Fm's own equivalent construct, since removed along
    // with those instruments): a live+synth mix is what someone pressing
    // record while playing a MIDI keyboard actually wants.
    static float mixed_in_l[256];
    static float mixed_in_r[256];
    for(size_t i = 0; i < size; i++)
    {
        mixed_in_l[i] = in[0][i] + gran_l[i] + dexed_l[i] + ensemble_l[i] + samp_l[i];
        mixed_in_r[i] = in[1][i] + gran_r[i] + dexed_r[i] + ensemble_r[i] + samp_r[i];
    }
    const float* const       mixed_ptr_arr[2] = {mixed_in_l, mixed_in_r};
    AudioHandle::InputBuffer mixed_in         = mixed_ptr_arr;

    // Printing a sequencer track (see Ui::StartSeqPrint()): that layer
    // records only the engines in the mask -- no live input, no others.
    // Ensemble/Organ and SMPVO/SMPDR were summed into one buffer each
    // above, so the other half is taken back out; DXD-A and DXD-B share
    // one bus, so either bit prints both. A wet print adds what the delay
    // and reverb gave back last block, which waits in print_in since then.
    const uint32_t print_mask  = ui.GetSeqPrintMask();
    static float   print_in_l[256];
    static float   print_in_r[256];
    const float* const       print_ptr_arr[2] = {print_in_l, print_in_r};
    AudioHandle::InputBuffer print_in         = print_ptr_arr;
    static bool              print_in_wet     = false;
    if(print_layer >= 0)
    {
        auto bit = [print_mask](int e) { return (print_mask & (1u << e)) != 0; };
        const bool dx  = bit(MidiSequencer::kDexedA) || bit(MidiSequencer::kDexedB);
        const bool ens = bit(MidiSequencer::kEnsemble), org = bit(MidiSequencer::kOrgan) && organ_on;
        const bool ssw = bit(MidiSequencer::kSupersaw) && ssw_on;
        const bool smv = bit(MidiSequencer::kSmpvo), smd = bit(MidiSequencer::kSmpdr) && smp_drum_on;
        for(size_t i = 0; i < size; i++)
        {
            float l = print_in_wet ? print_in_l[i] : 0.f, r = print_in_wet ? print_in_r[i] : 0.f;
            if(bit(MidiSequencer::kGrains))
            {
                l += gran_l[i];
                r += gran_r[i];
            }
            if(dx)
            {
                l += dexed_l[i];
                r += dexed_r[i];
            }
            if(ens) // ensemble_l holds the Organ and Supersaw too, when on
            {
                l += ensemble_l[i] - (organ_on ? organ_l[i] : 0.f) - (ssw_on ? ssw_l[i] : 0.f);
                r += ensemble_r[i] - (organ_on ? organ_r[i] : 0.f) - (ssw_on ? ssw_r[i] : 0.f);
            }
            if(org)
            {
                l += organ_l[i];
                r += organ_r[i];
            }
            if(ssw)
            {
                l += ssw_l[i];
                r += ssw_r[i];
            }
            if(smv) // samp_l holds SMPDR too, when it's on
            {
                l += samp_l[i] - (smp_drum_on ? samp_drum_l[i] : 0.f);
                r += samp_r[i] - (smp_drum_on ? samp_drum_r[i] : 0.f);
            }
            if(smd)
            {
                l += samp_drum_l[i];
                r += samp_drum_r[i];
            }
            print_in_l[i] = l;
            print_in_r[i] = r;
        }
    }

    // Each layer mixes its own dry signal directly into out[], and adds
    // its Reverb Send contribution into reverb_send_l/r (see above --
    // the actual shared ReverbSc runs once per sample further down).
    //
    // Skipped entirely when disabled from Global:Looper -- a real stop,
    // not a layer's own phase-locked pause: no layer's Process()
    // runs at all (no recording, no playback, no reverb-send
    // contribution), same "skip the call outright" CPU-saving pattern as
    // ui.IsGranularEnabled() above.
    prof_t = Prof::Now();
    if(looper_enabled)
    {
        float* reverb_send_ptrs[2] = {reverb_send_l, reverb_send_r};
        float* delay_send_ptrs[2]  = {delay_send_l, delay_send_r};
        // A track that's ducked, or is Global:Duck's audio source, plays
        // into its own buffer first (its sends too, when ducked).
        static float  lay_l[256], lay_r[256];
        float*        lay_out[2]    = {lay_l, lay_r};
        float*        ch_rev_ptrs[2] = {ch_rev_l, ch_rev_r};
        float*        ch_dly_ptrs[2] = {ch_dly_l, ch_dly_r};
        const Duck::Settings& duck  = ui.GetDuck();
        for(int L = 0; L < kNumLayers; L++)
        {
            LayerState st = layers[L].GetState();
            bool       is_recording_ish = st == LayerState::Recording
                                           || st == LayerState::Overdubbing
                                           || st == LayerState::ArmedCountIn
                                           || st == LayerState::ArmedOverdubCountIn;
            AudioHandle::InputBuffer layer_in
                = !is_recording_ish ? in : L == print_layer ? print_in : mixed_in;
            const bool ducked = DuckGain(Duck::kA1 + L, size);
            const bool source = duck.on && duck.source == Duck::kSrcLayers + L;
            if(!ducked && !source)
            {
                layers[L].Process(layer_in, out, reverb_send_ptrs, delay_send_ptrs, size, ticks,
                                   tempo, project_speed);
                continue;
            }
            for(size_t i = 0; i < size; i++)
                lay_l[i] = lay_r[i] = 0.f;
            if(ducked)
                for(size_t i = 0; i < size; i++)
                    ch_rev_l[i] = ch_rev_r[i] = ch_dly_l[i] = ch_dly_r[i] = 0.f;
            layers[L].Process(layer_in, lay_out, ducked ? ch_rev_ptrs : reverb_send_ptrs,
                               ducked ? ch_dly_ptrs : delay_send_ptrs, size, ticks, tempo,
                               project_speed);
            if(source
               && g_duck_detector.Process(lay_l, lay_r, size, sample_rate, duck.filter,
                                          duck.thresh_db)
                      >= 0)
                g_duck_layer_hit = true; // dips from the next block
            if(ducked)
                DuckDone(lay_l, lay_r, size);
            for(size_t i = 0; i < size; i++)
            {
                out[0][i] += lay_l[i];
                out[1][i] += lay_r[i];
            }
        }
    }
    prof[Prof::kLooper] = Prof::Now() - prof_t;

    // Grains' own dry signal into the master mix -- unconditional, same
    // position (before the shared reverb Process() call and the master
    // filter) so it applies equally alongside the loops. (Disabled above
    // already zeroed gran_l/r, so this add is a harmless no-op rather
    // than needing its own separate mute.)
    for(size_t i = 0; i < size; i++)
    {
        out[0][i] += gran_l[i] + dexed_l[i] + ensemble_l[i] + samp_l[i];
        out[1][i] += gran_r[i] + dexed_r[i] + ensemble_r[i] + samp_r[i];
    }

    GainRamp    master_gain  = g_master_ramp;
    master_gain.Begin(ui.GetMasterVolume());
    const bool  byp          = ui.IsBypassed();
    const float bypass_gain  = ui.GetBypassGain();
    const float bypass_reverb_send01 = ui.GetBypassReverbSend01() * print_others;
    const float bypass_delay_send01  = ui.GetBypassDelaySend01() * print_others;
    // Screen::Mixer's own Bypass channel -- multiplies on top of
    // bypass_gain above (see Ui::GetBypassMixVolume01()'s own comment for
    // why these are two separate controls), plus a genuine Pan, applied
    // to both the dry monitor mix and its reverb send below (same "pan
    // affects the send too" treatment LooperLayer::Process() already
    // uses for every loop layer).
    const float bypass_mix_volume = ui.GetBypassMixVolume();
    const float bypass_pan01      = ui.GetBypassPan01();
    // Its gains (a sinf and a cosf) only when the pan moves.
    static float bypass_pan_seen = -1.f, bypass_pan_l = 0.f, bypass_pan_r = 0.f;
    if(bypass_pan01 != bypass_pan_seen)
    {
        EqualPowerPan(bypass_pan01, &bypass_pan_l, &bypass_pan_r); // see pan_law.h
        bypass_pan_seen = bypass_pan01;
    }
    const bool mfilt_on = fx_master_filter_fade.Begin(ui.GetMasterFilterMode(), size, fx_master_filter_l,
                                                      fx_master_filter_r);

    // Block-rate controls (matches LooperLayer's own per-layer filter
    // curve -- kFilterMinHz/kFilterMaxHz in looper_layer.h -- so the
    // master filter feels consistent with the per-layer ones).
    // (its powf only when the knob moves)
    static float mfilt_seen01 = -1.f, mfilt_curve_hz = 0.f;
    const float  mfilt01      = ui.GetMasterFilterCutoff01();
    if(mfilt01 != mfilt_seen01)
    {
        mfilt_curve_hz = kFilterMinHz * powf(kFilterMaxHz / kFilterMinHz, mfilt01);
        mfilt_seen01   = mfilt01;
    }
    float mfilt_cutoff = mfilt_curve_hz;
    float nyquist_guard = hw.AudioSampleRate() / 3.f - 1.f;
    mfilt_cutoff = mfilt_cutoff < kFilterMinHz ? kFilterMinHz
                   : mfilt_cutoff > nyquist_guard ? nyquist_guard
                                                   : mfilt_cutoff;
    float mfilt_res = ui.GetMasterFilterResonance01() * 0.9f;
    static float mfilt_now = 0.f; // on its way there after a jump
    mfilt_now    = GlideHz(mfilt_on ? mfilt_now : 0.f, mfilt_cutoff);
    mfilt_cutoff = mfilt_now;
    fx_master_filter_l.SetFreq(mfilt_cutoff);
    fx_master_filter_l.SetRes(mfilt_res);
    fx_master_filter_r.SetFreq(mfilt_cutoff);
    fx_master_filter_r.SetRes(mfilt_res);

    // Shared reverb's Size/decay -- one Global:Reverb setting (see
    // Ui::GetReverbSize01()) applied to the single shared instance,
    // replacing what used to be an independent SetFeedback() per layer.
    // "Size" is the direct continuation of this same knob/field; it maps
    // straight onto the Dattorro engine's own Decay parameter.
    fx_reverb_shared.GlideDecay01(ui.GetReverbSize01());
    // The other 6 DattorroReverb parameters -- Global:Reverb Tone/
    // Diffusion (see Ui::GetReverbPreDelay01() and friends).
    fx_reverb_shared.SetPreDelay01(ui.GetReverbPreDelay01());
    fx_reverb_shared.SetPreFilter01(ui.GetReverbPreFilter01());
    fx_reverb_shared.SetInputDiffusion1_01(ui.GetReverbInputDiffusion1_01());
    fx_reverb_shared.SetInputDiffusion2_01(ui.GetReverbInputDiffusion2_01());
    fx_reverb_shared.SetDecayDiffusion01(ui.GetReverbDecayDiffusion01());
    fx_reverb_shared.SetDamping01(ui.GetReverbDamping01());

    // Shared delay's settings -- same "Global setting drives the single
    // shared instance" pattern as the reverb above. See SharedDelay for
    // the Time curve, Sync, Ping-Pong and Tone.
    fx_delay.Configure(ui.GetDelaySettings(), tempo.GetBpm(), hw.AudioSampleRate());
    // How much of the delay's output also feeds the reverb (Global:Dly-Rev)
    // -- so echoes sit in the same space as the dry sound.
    const float delay_to_reverb01 = ui.GetDelayToReverb01();

    // Both busses otherwise run their full fixed per-sample cost
    // unconditionally regardless of input level or decay/feedback
    // settings (confirmed on hardware: Reverb Size/Decay only scales a
    // feedback coefficient, never changes how much work Process() does)
    // -- a real, measured chunk of CPU even with every engine disabled
    // and nothing feeding either bus. Size/Time at their own lowest
    // reachable knob position now skips the real algorithm entirely
    // instead of running it on near-silent input. Known trade-off for
    // delay specifically: dropping Time to 0 while a long Feedback tail
    // is still ringing freezes that tail rather than fading it out --
    // accepted deliberately, same spirit as Reverb Size already losing
    // its own initial diffusion "splash" at Decay 0 (inaudible there
    // since zero decay already kills the tail almost immediately).
    // A real pot (Ui::ApplyKnobs()'s raw_k1/raw_k2) almost never settles
    // on an exact 0.0f at its physical end-stop -- ADC noise, the pot's
    // own tolerance, and the existing drift deadband all mean the real
    // value can easily sit at e.g. 0.002 while still rounding to the
    // "0%" the screen shows (that rounding is `(int)(v*100+0.5)`, which
    // is 0 for any v < 0.005). A strict `<= 0.f` check would almost
    // never fire in practice, bypassing nothing despite the screen
    // reading 0% -- matching that same display-rounding threshold here
    // instead keeps "shows 0% on screen" and "is actually bypassed"
    // perfectly in sync.
    // It fades out first (and back in) over ~10 ms, so turning Size to 0
    // under a ringing tail doesn't click.
    static GainRamp reverb_wet;
    const bool      reverb_off = ui.GetReverbSize01() < 0.005f;
    reverb_wet.Begin(reverb_off ? 0.f : 1.f);
    const bool reverb_bypassed = reverb_off && reverb_wet.now == 0.f;
    const bool delay_bypassed  = !fx_delay.Running(); // Off, and faded out
    print_in_wet               = print_wet;
    // Bypass's duck, on its dry signal and its sends alike.
    const bool byp_ducked = DuckGain(Duck::kByp, size);
    // Live FX's tempo for this block: g_seq_tick is where the block ends.
    {
        const float bpm = tempo.GetBpm();
        g_live_fx.BeginBlock(size, sample_rate, bpm, g_seq_running && !g_reel_still && !g_reel_back,
                             (float)g_seq_tick / (float)MidiSequencer::kPpq
                                 - (float)size * bpm / (60.f * sample_rate));
    }

    for(size_t i = 0; i < size; i++)
    {
        const float byp_duck = byp_ducked ? duck_gain[i] : 1.f;
        // Bypass's own Send into the shared reverb bus -- independent of
        // every layer's own Send, same bus though. Must happen BEFORE
        // the Process() call right below, which is what actually
        // consumes reverb_send_l/r for this sample. Same bypass_gain/
        // mix-volume-scaled, L+R-summed-to-mono treatment as the dry
        // bypass mix further down (see its own comment for why mono),
        // now also panned the same way -- same "pan affects the send
        // too" treatment LooperLayer::Process() uses for every layer.
        if(byp && bypass_reverb_send01 > 0.f)
        {
            float byp_mono_base
                = (in[0][i] + in[1][i]) * bypass_gain * bypass_mix_volume * byp_duck;
            reverb_send_l[i] += byp_mono_base * bypass_pan_l * bypass_reverb_send01;
            reverb_send_r[i] += byp_mono_base * bypass_pan_r * bypass_reverb_send01;
        }
        // Same for Bypass's own Delay Send (Global:Bypass, B2) -- before
        // the delay reads delay_send_l/r for this sample further down.
        if(byp && bypass_delay_send01 > 0.f)
        {
            float byp_mono_base
                = (in[0][i] + in[1][i]) * bypass_gain * bypass_mix_volume * byp_duck;
            delay_send_l[i] += byp_mono_base * bypass_pan_l * bypass_delay_send01;
            delay_send_r[i] += byp_mono_base * bypass_pan_r * bypass_delay_send01;
        }

        // Shared delay first, so its echoes can also feed the reverb
        // below (Global:Dly-Rev). Skipped entirely at Time 0 -- see
        // delay_bypassed's own comment above.
        float wet_l = 0.f, wet_r = 0.f; // both, for a wet print
        if(!delay_bypassed)
        {
            float delay_wet_l, delay_wet_r;
            uint32_t t0 = Prof::Now();
            fx_delay.Process(delay_send_l[i], delay_send_r[i], &delay_wet_l, &delay_wet_r);
            prof[Prof::kDelay] += Prof::Now() - t0;
            out[0][i] += delay_wet_l;
            out[1][i] += delay_wet_r;
            wet_l = delay_wet_l;
            wet_r = delay_wet_r;
            reverb_send_l[i] += delay_wet_l * delay_to_reverb01;
            reverb_send_r[i] += delay_wet_r * delay_to_reverb01;
        }

        // Shared reverb: process the summed sends once per sample and
        // mix the wet result into out[] -- BEFORE bypass/master filter/
        // click, same position this used to be added in when it ran
        // per-layer inside LooperLayer::Process() itself. Skipped
        // entirely at Size 0 -- see reverb_bypassed's own comment above.
        if(!reverb_bypassed)
        {
            float rev_wet_l, rev_wet_r;
            uint32_t t0 = Prof::Now();
            fx_reverb_shared.Process(reverb_send_l[i], reverb_send_r[i], &rev_wet_l,
                                       &rev_wet_r);
            prof[Prof::kReverb] += Prof::Now() - t0;
            const float wet = reverb_wet.Next();
            out[0][i] += rev_wet_l * wet;
            out[1][i] += rev_wet_r * wet;
            wet_l += rev_wet_l * wet;
            wet_r += rev_wet_r * wet;
        }
        if(print_wet) // the layers are done with print_in: it's next block's
        {
            print_in_l[i] = wet_l;
            print_in_r[i] = wet_r;
        }

        if(byp)
        {
            // Digital "wet monitor" mix -- the original's analog bypass
            // relay had no equivalent DSP path to hook into on the Pod,
            // so this mixes a dry copy of the live input straight into
            // the output bus, same idea (hear your loops AND your live
            // input) implemented in software. See DESIGN.md. Scaled by
            // the selected layer's input gain so a quiet source (e.g. a
            // guitar with no preamp) is actually audible here too, not
            // just once it's recorded.
            //
            // Summed to mono (both input channels added together, sent
            // to both outputs) rather than kept as independent L/R --
            // the Pod has one physical input jack (a stereo TRS), and a
            // plain mono guitar cable plugged into it only excites ONE
            // of the two ADC channels (the other gets shorted to ground
            // by the missing ring contact), so a straight per-channel
            // passthrough left that signal audible on only one output
            // side. This only affects the bypass *monitor* -- recording
            // still captures each ADC channel independently (see
            // LooperLayer::Process()'s mic_in/guitar_in), so a genuinely
            // stereo source still records in true stereo.
            //
            // Also scaled by Screen::Mixer's own Bypass Volume and panned
            // (bypass_mix_volume/bypass_pan_l/r above) -- panning this
            // mono signal spreads it across the stereo field same as any
            // other mixer channel, same linear law as everything else.
            float byp_mono = (in[0][i] + in[1][i]) * bypass_gain * bypass_mix_volume * byp_duck;
            out[0][i] += byp_mono * bypass_pan_l;
            out[1][i] += byp_mono * bypass_pan_r;
            UpdateLevelMeter(g_bypass_level, g_bypass_clip_hold, byp_mono, sample_rate);
            g_bypass_scope_l[g_bypass_scope_write_pos] = byp_mono;
            g_bypass_scope_write_pos = (g_bypass_scope_write_pos + 1) % kBypassScopeSamples;
        }
        else
        {
            // No live bypass signal at all while off -- decay the meter
            // toward silence instead of leaving it holding a stale
            // reading, same release rate UpdateLevelMeter() uses (not a
            // separate, much-faster ad hoc decay).
            g_bypass_level -= g_bypass_level * (1.f / (kMeterReleaseSeconds * sample_rate));
            if(g_bypass_clip_hold > 0.f)
                g_bypass_clip_hold -= 1.f / sample_rate;
            g_bypass_scope_l[g_bypass_scope_write_pos] = 0.f;
            g_bypass_scope_write_pos = (g_bypass_scope_write_pos + 1) % kBypassScopeSamples;
        }

        // Master filter -- applied to the full mix (all layers, their
        // reverb, and the bypass monitor) but deliberately AFTER this
        // point so the metronome click below stays unfiltered and
        // stays clearly audible regardless of the filter setting.
        if(fx_master_filter_fade.fading)
            fx_master_filter_fade.Process(fx_master_filter_l, fx_master_filter_r, out[0][i], out[1][i]);
        else if(mfilt_on)
        {
            fx_master_filter_l.Process(out[0][i]);
            fx_master_filter_r.Process(out[1][i]);
            switch(fx_master_filter_fade.to)
            {
                case FilterMode::LowPass:
                    out[0][i] = fx_master_filter_l.Low();
                    out[1][i] = fx_master_filter_r.Low();
                    break;
                case FilterMode::HighPass:
                    out[0][i] = fx_master_filter_l.High();
                    out[1][i] = fx_master_filter_r.High();
                    break;
                case FilterMode::BandPass:
                    out[0][i] = fx_master_filter_l.Band();
                    out[1][i] = fx_master_filter_r.Band();
                    break;
                default: break;
            }
        }

        // Live FX on the whole mix, before the master volume -- so Live
        // export captures it, and the click below stays clear of it.
        g_live_fx.Process(out[0][i], out[1][i]);

        // A live export takes the mix before the metronome's click.
        const float mv     = master_gain.Next();
        const float live_l = out[0][i] * mv, live_r = out[1][i] * mv;
        out[0][i] = (out[0][i] + click[i]) * mv;
        out[1][i] = (out[1][i] + click[i]) * mv;

        // Screen::Mixer's own oscilloscope -- the actual final signal,
        // captured last, same "write every block, wrap" pattern as
        // g_pad_scope_l/g_granular_scope_l above. Also feeds the Master
        // channel's own level/clip meter on the same page.
        // Master meter reads BEFORE the limiter, so its clip light shows
        // when the limiter below is working hard.
        UpdateLevelMeter(g_master_level, g_master_clip_hold, out[0][i], sample_rate);
        out[0][i] = MasterSoftLimit(out[0][i]);
        out[1][i] = MasterSoftLimit(out[1][i]);
        g_master_scope_l[g_master_scope_write_pos] = out[0][i];
        g_master_scope_write_pos = (g_master_scope_write_pos + 1) % kMasterScopeSamples;

        if(live_watch)
        {
            LiveExport& lx = g_live_export;
            if(live_wrap[i])
            {
                if(lx.state == LiveExport::kArmed)
                {
                    lx.state      = LiveExport::kRecording;
                    lx.loops_done = 0;
                }
                else if(lx.state == LiveExport::kRecording && !lx.song
                        && (lx.loops_done = lx.loops_done + 1) >= lx.loops_target)
                    lx.state = LiveExport::kDone;
            }
            if(lx.state == LiveExport::kRecording)
            {
                if(lx.frames < lx.Capacity())
                {
                    auto pcm = [](float v) {
                        v = MasterSoftLimit(v);
                        v = v > 1.f ? 1.f : (v < -1.f ? -1.f : v);
                        return (int16_t)(v * 32767.f);
                    };
                    const uint32_t f = lx.frames;
                    int16_t* dst = lx.seg[f / lx.seg_frames] + (f % lx.seg_frames) * 2;
                    dst[0]       = pcm(live_l);
                    dst[1]       = pcm(live_r);
                    lx.frames    = f + 1;
                    if(lx.song && f + 1 + LiveExport::kFlushMargin >= lx.Capacity())
                        lx.flush_req = true;
                }
                else
                {
                    lx.full  = true; // out of memory: keep what's there
                    lx.state = LiveExport::kDone;
                }
            }
        }
    }

    g_master_ramp = master_gain;

    const bool mute_out = g_live_export.mute; // a song export: silent while it records
    for(size_t i = 0; i < size; i++)
    {
        out_hw[0][i] = mute_out ? 0.f : g_fast_out[0][i];
        out_hw[1][i] = mute_out ? 0.f : g_fast_out[1][i];
    }
    UsbDevice::AudioWrite(out_hw[0], out_hw[1], size); // the same mix to a computer
    const uint32_t cycles = Prof::Now() - prof_start;
    Prof::EndBlock(prof, cycles, size, sample_rate);
    static uint32_t shed = 0; // NoteQueue lets notes go too, between blocks
    g_voice_guard.Block(prof, cycles, (float)SystemCoreClock * (float)size / sample_rate);
    if(g_voice_guard.Count() != shed)
    {
        shed            = g_voice_guard.Count();
        g_cpu_shed_hold = kCpuPeakResetSeconds;
    }
    FinishCpuMeterBlock(size, sample_rate);
}

// Linker-provided symbols from STM32H750IB_qspi_custom.lds -- .itcm_text
// has a load address (LMA) in QSPIFLASH and a run address (VMA) in
// ITCMRAM, same relationship .data already has between QSPIFLASH and
// SRAM. The stock startup code's own copy-down loop only knows about
// .data's symbols, not this new section, so nothing copies these bytes
// into ITCM without this -- ITCM has no power-on contents of its own
// (same "not zero/not anything in particular at boot" issue this
// project already hit with .sdram_bss, except this is executable code,
// not data, so the CPU would execute whatever garbage was already
// sitting there instead of just misbehaving numerically).
extern uint8_t _sitcm_text[];
extern uint8_t _eitcm_text[];
extern uint8_t _siitcm_text[];

// Started as the USB drive (Global:USB, usb_device.h): hand the card over,
// serve it until the computer ejects it (or B2, or the cable comes out),
// then restart as the Groovebox -- through the bootloader, which installs
// a new main.bin if one was copied on. No audio, no Ui: only this.
static void RunUsbDisk()
{
    if(!PerformanceStore::BeginUsbDisk())
    {
        Ui::DrawUsbDiskMode(&display, "NO SD CARD", "", "", "Restart");
        for(;;)
        {
            hw.ProcessAllControls();
            if(hw.button2.FallingEdge())
                UsbDevice::Restart();
            System::Delay(1);
        }
    }
    UsbDevice::StartDisk();
    Ui::DrawUsbDiskMode(&display, "THE CARD IS ON USB", "EJECT IT ON THE COMPUTER",
                        "THEN THE GROOVEBOX RESTARTS", "Stop");
    for(;;)
    {
        hw.ProcessAllControls();
        if(UsbDevice::DiskReleased() || hw.button2.FallingEdge())
            break;
        System::Delay(1);
    }
    const bool fw = PerformanceStore::EndUsbDisk();
    if(fw)
        Ui::DrawUsbDiskMode(&display, "NEW FIRMWARE", "INSTALLING: ABOUT 30 S",
                            "THE SCREEN STAYS LIKE THIS");
    else
        Ui::DrawUsbDiskMode(&display, "RESTARTING", "", "");
    System::Delay(100);
    UsbDevice::Restart();
}

int main(void)
{
    // ITCM is already filled: see CopyItcmEarly().

    // Flush-to-zero: without this, the FPU can fall back to slow
    // microcoded handling for denormalized floats -- and a feedback
    // network decaying toward silence (the shared reverb's tail, the
    // shared delay's repeats, every layer's own fade-outs) is exactly
    // the signal shape that produces them, on every single use. No
    // audible cost: denormals are values near 1e-38 and smaller.
    // __set_FPSCR takes effect immediately for the foreground context;
    // FPU->FPDSCR is the DEFAULT status word a lazily-saved FPU context
    // gets restored to after an interrupt, so that path doesn't quietly
    // come back without it. Same "as early as possible" placement as
    // the ITCM copy just above -- before any floating-point code (which
    // is effectively everything past this point) ever runs.
    __set_FPSCR(__get_FPSCR() | FPU_FPDSCR_FZ_Msk);
    FPU->FPDSCR |= FPU_FPDSCR_FZ_Msk;

    // true = libDaisy's "boost": the core at 480 MHz instead of its
    // default 400 MHz -- 20% more headroom for the audio callback. Every
    // rev V Daisy Seed (anything from the last few years) is rated for
    // it; libDaisy re-derives the bus and peripheral clocks to match.
    hw.Init(true);
    // The scope rings live in SDRAM, which isn't zeroed at boot -- clear
    // them so the first screens don't show leftover noise.
    memset(g_granular_scope_l, 0, sizeof(g_granular_scope_l));
    memset(g_dexed_scope_l, 0, sizeof(g_dexed_scope_l));
    memset(g_ensemble_scope_l, 0, sizeof(g_ensemble_scope_l));
    memset(g_sample_synth_scope_l, 0, sizeof(g_sample_synth_scope_l));
    memset(g_bypass_scope_l, 0, sizeof(g_bypass_scope_l));
    memset(g_master_scope_l, 0, sizeof(g_master_scope_l));
    g_live_fx.Init(g_live_fx_ring[0], g_live_fx_ring[1], kLiveFxRingFrames);

    // hw.Init() -> InitMidi() claims D13 as MIDI UART TX via
    // MidiUartHandler::Config's default-constructed transport_config --
    // the exact same physical pin as the encoder's click button (see
    // daisy_pod.cpp's ENC_CLICK_PIN). The Pod's actual MIDI IN jack only
    // ever wires up D14/RX per Electrosmith's own pinout diagram, so that
    // TX claim is never usable here regardless -- re-init with TX
    // disabled (Pin(PORTX, 0), the standard "don't claim this pin"
    // sentinel) and re-init the encoder afterward to reclaim D13, rather
    // than relying on TX simply never being driven.
    {
        MidiUartHandler::Config midi_config;
        midi_config.transport_config.tx = Pin(PORTX, 0);
        hw.midi.Init(midi_config);
        hw.encoder.Init(seed::D26, seed::D25, seed::D13);
    }
    g_clock_in.Init(System::GetTickFreq());
    hw.midi.StartReceive();
    {
        MidiHandler<UsbMidiTransport>::Config usb_config;
        g_usb_midi.Init(usb_config);
        UsbDevice::Init(); // MIDI and the USB drive, see usb_device.h
        g_usb_midi.StartReceive();
    }

    // 64, not 48 -- exactly matches msfa's own fixed 64-sample
    // rendering quantum (_N_ in msfa/synth.h), so DexedSynth::Process()'s
    // staging buffer (stage_f_/stage_pos_) never carries an irregular
    // leftover between calls the way 48 did (LCM(48,64)=192 -- a messy
    // relationship). compute()'s own real cost is unchanged either way
    // (750 calls/sec, tied to the quantum, not the outer block), traded
    // for ~0.33ms more latency per block (1.333ms vs 1ms) -- but the
    // real-world saving turned out bigger than that bookkeeping-cleanup
    // framing alone predicted: a controlled same-content A/B (identical
    // performance/sounds, only this value changed) measured 94% peak
    // CPU at 48 vs 84% at 64, confirmed on hardware, not just fewer ISR
    // entries on paper.
    hw.SetAudioBlockSize(64);
    // SetAudioBlockSize() above just called SetHidUpdateRates()
    // internally, which reconfigures knob1/knob2's own smoothing-filter
    // time constant from AudioCallbackRate() (sample_rate/block_size --
    // now 750Hz). That's the WRONG rate for this project: knobs are
    // actually always processed at a fixed, real 1kHz from
    // ControlTimerCallback() (TIM5, see its own comment below),
    // completely independent of the audio block size -- the two numbers
    // only matched before by coincidence (1000Hz block-implied rate ==
    // 1000Hz real poll rate at the old block size of 48). Left alone,
    // this would silently make every knob read slightly less smoothed/
    // twitchier than intended, for a reason that has nothing to do with
    // the Dexed-alignment goal above -- re-assert the real rate
    // explicitly instead of trusting what the library just computed.
    hw.knob1.SetSampleRate(1000.f);
    hw.knob2.SetSampleRate(1000.f);

    tempo.Init(hw.AudioSampleRate());

    // See audio_engine.h's own comment on g_cpu_avg_load/g_cpu_peak_load.
    // Default 1Hz smoothing cutoff (CpuLoadMeter's own default) is fine
    // for both -- the peak instance's own periodic Reset() (see
    // kCpuPeakResetSeconds in AudioCallback()) is what actually keeps
    // its reading current, not a faster smoothing filter.
    // hw.AudioBlockSize() (the real, currently-configured value), not a
    // literal -- CpuLoadMeter::Init() needs the actual block size to
    // know how much real time counts as "100% load" per block
    // (secPerBlock = blockSize/sampleRate internally); a stale literal
    // here silently miscalibrates every reading by whatever ratio the
    // real block size has since changed to (this exact bug, caught
    // after the 48->64 block size change: both calls still said `48`,
    // inflating every reading by 64/48 =~1.33x -- a measurement error,
    // not an actual CPU increase).
    g_cpu_meter_avg.Init(hw.AudioSampleRate(), hw.AudioBlockSize());
    Prof::Init(); // per-stage cycle counts for Global:Mixer's profile view
    g_cpu_meter_peak.Init(hw.AudioSampleRate(), hw.AudioBlockSize());

    for(int i = 0; i < kNumLayers; i++)
        layers[i].Init(buffer_l[i], buffer_r[i], kBuffSize, hw.AudioSampleRate(),
                       g_undo_backup_l, g_undo_backup_r);

    fx_master_filter_l.Init(hw.AudioSampleRate());
    fx_master_filter_r.Init(hw.AudioSampleRate());

    granular.Init(hw.AudioSampleRate());
    granular.SetSourceShadow(g_granular_shadow, kGranularCaptureSamples);
    dexed_bus.Init(hw.AudioSampleRate());
    dexed.SetBus(&dexed_bus);
    dexed_b.SetBus(&dexed_bus);
    g_voice_guard.Init(&granular, &dexed, &dexed_b, &ensemble, &organ, &supersaw, &sample_synth, &sample_drum);
    g_note_queue.Init(&g_voice_guard, StartNote, StopNote);
    dexed.Init(hw.AudioSampleRate());
    dexed_b.Init(hw.AudioSampleRate());
    memset(g_dexed_sent, -1, sizeof(g_dexed_sent));
    ensemble.Init(hw.AudioSampleRate());
    organ.SetOrgan(true); // before Init(), which builds its wave
    organ.Init(hw.AudioSampleRate());
    supersaw.Init(hw.AudioSampleRate());
#ifdef SUPERSAW_CPU_TEST
    // The worst case: full Detune and Mix, OSC2 on, 24 dB filter swept by
    // its envelope and the LFO, pitch LFO (new increments every step),
    // chorus on -- 10 notes held from power-on.
    supersaw.SetDetune01(1.f);
    supersaw.SetMix01(1.f);
    supersaw.SetOsc2Wave(SupersawSynth::Osc2Wave::Square);
    supersaw.SetOsc2Coarse(-12);
    supersaw.SetBalance01(0.5f);
    supersaw.SetCutoff01(0.6f);
    supersaw.SetResonance01(0.3f);
    supersaw.SetFilterEnvDepth01(0.8f);
    supersaw.SetLfoRate01(0.5f);
    supersaw.SetLfoDepth01(SupersawSynth::kLfoFilter, 0.7f);
    supersaw.SetLfoDepth01(SupersawSynth::kLfoPitch, 0.55f);
    supersaw.SetOutputLevel01(0.5f);
    for(int i = 0; i < 10; i++)
        supersaw.NoteOn((uint8_t)(36 + i * 5), 100);
#endif
    sample_synth.Init(hw.AudioSampleRate());
    sample_drum.Init(hw.AudioSampleRate());
    sample_drum.SetVelSens01(SampleSynth::kDefaultDrumVelSens01);
    sequencer.Init(&SeqNote, g_seq_patterns);
    g_arp.Init(&ArpNote);
    memset(g_seq_live_engine, -1, sizeof(g_seq_live_engine));
    memset(g_seq_live_track, -1, sizeof(g_seq_live_track));

    // The Stage-1 diagnostic overrides that used to force max Fill/zero
    // Gap/an always-on Scan sweep (needed back when there were no real
    // knobs to test with) are gone now that the Grain page is fully
    // built -- the class's own defaults (Fill=2/3, Gap=0.1, Scan off)
    // apply at boot instead, same as every other engine's own hardcoded
    // defaults. Also meaningfully cheaper at rest: max Fill was forcing
    // the densest, most CPU-expensive grain scheduling as the permanent
    // starting state every boot, not just as something the Fill knob
    // could reach if asked for.

    // No manual zero needed here any more -- fx_reverb_shared AND
    // fx_reverb_storage (see its own declaration comment: moved out of
    // SDRAM into plain SRAM to test whether SDRAM's own per-access
    // latency was the reverb's dominant CPU cost) are both plain .bss
    // now, already zero at boot. Contrast fx_delay's own Init()
    // just below -- those are still real .sdram_bss objects, which
    // (per libDaisy's own sdram.h, confirmed against the linker
    // script/startup code) start out holding raw leftover SDRAM
    // contents, not zero, since only ordinary .bss gets zero-filled at
    // boot.
    fx_reverb_shared.Init(hw.AudioSampleRate(), fx_reverb_storage);
    // Init() itself seeds every parameter (PreDelay, PreFilter, both Input
    // Diffusions, DecayDiffusion, Damping) to the original library's own
    // tuned defaults -- nothing else to set here. Decay itself (the one
    // parameter that WAS already user-facing as "Size") is applied every
    // block in AudioCallback() from Ui::GetReverbSize01() (see there), same
    // live-update pattern as the master filter's cutoff/res just above.

    // SDRAM isn't zeroed at boot -- Bus::Init() clears all of it first.
    fx_delay.Init();

    // I2C1 defaults already target the Pod's header pins (D11=SCL,
    // D12=SDA) and address 0x3C -- most cheap SSD1306/SSD1309 modules
    // need no further configuration. If your module replies on 0x3D
    // instead, uncomment the line below.
    MyDisplay::Config disp_cfg;
    // disp_cfg.driver_config.transport_config.i2c_address = 0x3D;

    // libDaisy's SSD130x transport defaults to 1MHz I2C (Fast Mode Plus).
    // That's aggressive for typical cheap OLED breakout pull-ups/header
    // wiring, and this driver has no bus-recovery: SendData() blocks
    // byte-by-byte with a 1s timeout each, so one glitched byte in a
    // 1024-byte frame can stall the *entire* main loop -- which is also
    // where the encoder/buttons/pot get read -- for up to ~17 minutes.
    // 400kHz is far more forgiving and still plenty fast for this display.
    disp_cfg.driver_config.transport_config.i2c_config.speed
        = daisy::I2CHandle::Config::Speed::I2C_400KHZ;
    display.Init(disp_cfg);
    Ui::DrawSplash(&display); // up until Ui::Update() takes it down
    ui.SetDisplayCommand(&PodOledDriver::Command);

    PerformanceStore::Init(); // mounts the SD card if one is present
    if(UsbDevice::DiskBoot())
        RunUsbDisk(); // started as the USB drive: that's all this start does

    ui.Init(&hw, &display, &tempo, layers, kNumLayers, &granular, g_granular_scope_l,
            kGranularScopeSamples, g_granular_capture_l, g_granular_capture_r,
            kGranularCaptureSamples, &g_granular_capturing, &g_granular_capture_write_pos,
            g_master_scope_l, kMasterScopeSamples, g_dexed_scope_l, kDexedScopeSamples,
            &dexed, &dexed_b, &ensemble, &organ, g_ensemble_scope_l, kEnsembleScopeSamples,
            &sample_synth, &sample_drum, g_sample_synth_scope_l, kSampleSynthScopeSamples,
            g_bypass_scope_l, kBypassScopeSamples,
            &g_sample_synth_arena[0][0], kSampleSynthArenaSamples,
            g_sample_synth_capture_l, g_sample_synth_capture_r, kSampleSynthCaptureSamples,
            &g_sample_synth_capturing, &g_sample_synth_capture_write_pos, g_undo_backup_l,
            g_undo_backup_r, &g_undo_owner_layer,
            &g_undo_backup_len);
    ui.SetSupersaw(&supersaw);
    // The computer editor (editor.h), over USB MIDI.
    Editor::Init({&granular, &dexed, &dexed_b, &ensemble, &organ, &supersaw, &sample_synth, &sample_drum, &ui},
                 UsbOut, UsbOutRoom);
    Editor::InitTracks(
        &sequencer, [] { return tempo.GetBars(); },
        [](int engine, int note, int velocity) { ui.Preview(engine, note, velocity); });
    memset(g_ed_track_engine, -1, sizeof(g_ed_track_engine));
    Editor::SetKeyboard(&EditorKey, &EditorControl);
#ifdef CPU_AUDIT
    Editor::SetAudit(&CpuAudit);
#endif
    ui.SetSequencer(&sequencer);
    ui.SetArpeggiator(&g_arp);
    ui.SetDuckDetector(&g_duck_detector);
    ui.SetLiveFx(&g_live_fx);
    // Each float of an undo buffer holds one 16-bit stereo frame.
    g_live_export.seg[0]     = g_undo_backup_l;
    g_live_export.seg[1]     = g_undo_backup_r;
    g_live_export.seg_frames = kBuffSize / 2; // L and R interleaved in each
    ui.SetLiveExport(&g_live_export);
    ui.ApplyStartupDefaults(); // no-op if nothing's been saved yet (see PerformanceStore::LoadPrefs())

    // Hardware PWM setup for LED1-Green/LED1-Blue/LED2-Red -- see
    // led_pwm_tim3's own comment above for which pins/why only these 3.
    // Must run after hw.Init() (already happened, above) since
    // DaisyPod::InitLeds() configures D17/D18/D19 as plain GPIO outputs;
    // this reconfigures those same 3 pins to the timer's own alternate
    // function, superseding that -- the corresponding daisy::Led
    // sub-objects inside pod_->led1/led2 are simply never Update()'d
    // again (Ui::UpdateLeds() no longer calls pod_->UpdateLeds() at all).
    {
        daisy::PWMHandle::Config pwm_cfg;
        pwm_cfg.periph = daisy::PWMHandle::Config::Peripheral::TIM_3;
        pwm_cfg.period = 0xff; // 8-bit duty resolution, plenty for a flat on/off level
        led_pwm_tim3.Init(pwm_cfg);

        // All 3 need Polarity::LOW: this Pod's RGB LEDs are wired
        // active-low (see DaisyPod::InitLeds()'s own led1/led2.Init(...,
        // /*invert=*/true) call) -- PWMHandle's own default is
        // Polarity::HIGH ("pin high during the active/on fraction"),
        // which on an active-low LED drives it ON during the fraction
        // meant to be OFF and vice versa. Confirmed as a real bug on
        // hardware: at the default polarity, Set(0.0) ("off") held the
        // pin low 100% of the time, which an active-low LED reads as
        // fully ON, permanently.
        //
        // Channel 1 (LED1-Green, D19/PA6) and Channel 4 (LED2-Red,
        // D17/PB1) both default to exactly the pin we want -- only the
        // polarity needs overriding, not the pin.
        daisy::PWMHandle::Channel::Config ch1_cfg;
        ch1_cfg.polarity = daisy::PWMHandle::Channel::Config::Polarity::LOW;
        led_pwm_tim3.Channel1().Init(ch1_cfg);

        daisy::PWMHandle::Channel::Config ch4_cfg;
        ch4_cfg.polarity = daisy::PWMHandle::Channel::Config::Polarity::LOW;
        led_pwm_tim3.Channel4().Init(ch4_cfg);

        // Channel 2 defaults to PC7 (the Seed's own onboard LED) --
        // must override the pin to PA7/D18 (LED1-Blue) too.
        daisy::PWMHandle::Channel::Config ch2_cfg;
        ch2_cfg.pin      = seed::D18;
        ch2_cfg.polarity = daisy::PWMHandle::Channel::Config::Polarity::LOW;
        led_pwm_tim3.Channel2().Init(ch2_cfg);

        ui.SetLedPwmChannels(&led_pwm_tim3.Channel1(), &led_pwm_tim3.Channel2(),
                              &led_pwm_tim3.Channel4());
    }

    hw.StartAdc();
    hw.StartAudio(AudioCallback);
    // The audio callback (SAI1's DMA) one below the USB interrupt (0, see
    // usb_device.h), which must answer within a 1 ms frame.
    HAL_NVIC_SetPriority(DMA1_Stream0_IRQn, 1, 0);
    HAL_NVIC_SetPriority(DMA1_Stream1_IRQn, 1, 0);
    // Everything else libDaisy starts at the top (0) goes below it: the
    // knobs' ADC DMA (thousands a second), the screen's I2C and its DMA,
    // and serial MIDI's UART and DMA. They only move data and can wait out
    // a block; above the audio they cut into it -- the time landing in
    // whichever stage was running (the reverb's per-sample timing caught
    // it most: its peak 4 -> 6 with the screen on DMA).
    HAL_NVIC_SetPriority(DMA1_Stream2_IRQn, 2, 0); // ADC1: knobs
    HAL_NVIC_SetPriority(DMA1_Stream6_IRQn, 2, 0); // I2C1 TX: the screen
    HAL_NVIC_SetPriority(I2C1_EV_IRQn, 2, 0);
    HAL_NVIC_SetPriority(DMA1_Stream5_IRQn, 2, 0); // UART RX: serial MIDI
    HAL_NVIC_SetPriority(DMA2_Stream4_IRQn, 2, 0); // UART TX
    HAL_NVIC_SetPriority(USART1_IRQn, 2, 0);

    // Drive control polling from TIM5 at 1kHz -- matches Encoder/Switch's
    // own internal 1kHz debounce rate cap, so nothing is gained by going
    // faster. TIM2 is off-limits (used internally by System for
    // sub-millisecond timing); TIM5 is otherwise unused here. See
    // ControlTimerCallback() above and ui.h's UiControlEvents comment for
    // why this can't just be a call in the while(1) loop below.
    TimerHandle::Config tim_cfg;
    tim_cfg.periph     = TimerHandle::Config::Peripheral::TIM_5;
    tim_cfg.enable_irq = true;
    tim_cfg.period     = System::GetPClk2Freq() / 1000;
    control_timer.Init(tim_cfg);
    control_timer.SetCallback(ControlTimerCallback);
    control_timer.Start();
    // Above the USB drive's work (15, see usb_device.h): a card read or
    // write for a computer never delays the sequencer's tick.
    HAL_NVIC_SetPriority(TIM5_IRQn, 14, 0);

    // Main loop's own "last seen" checkpoints for the ISR's monotonic
    // counters, used to build each iteration's UiControlEvents delta.
    int32_t  last_encoder_pos         = 0;
    uint32_t last_encoder_click_falls = 0;
    uint32_t last_btn1_releases       = 0;
    uint32_t last_btn2_releases       = 0;

    // The Daisy Seed's own onboard LED stays lit from boot -- leave it as a
    // "just powered up" sign for 10 seconds, then switch it off.
    bool seed_led_off = false;

    for(;;)
    {
        if(!seed_led_off && System::GetNow() > 10000)
        {
            hw.seed.SetLed(false);
            seed_led_off = true;
        }
        UiControlEvents events;
        events.encoder_delta      = g_encoder_pos - last_encoder_pos;
        events.encoder_click_fell = g_encoder_click_falls != last_encoder_click_falls;
        // One button release per pass: two quick taps that both land while
        // a pass is busy (e.g. B2 to open a folder, B2 again to load) used
        // to merge into a single event, so the second tap did nothing. The
        // extra release now waits for the next pass instead.
        events.btn1_released      = g_btn1_releases != last_btn1_releases;
        events.btn2_released      = g_btn2_releases != last_btn2_releases;
        events.btn1_held_ms       = g_btn1_held_ms;
        events.btn2_held_ms       = g_btn2_held_ms;
        last_encoder_pos          = g_encoder_pos;
        last_encoder_click_falls  = g_encoder_click_falls;
        if(events.btn1_released)
            last_btn1_releases++;
        if(events.btn2_released)
            last_btn2_releases++;

        // MIDI is polled from ControlTimerCallback() (TIM5 ISR) now, not
        // here -- see its own comment for why.

        // Claim Undo-backup ownership -- the real copy already happened
        // inside LooperLayer::Process() itself, spread across the
        // overdub's own count-in (see ConsumeOverdubSnapshotRequest()'s
        // own comment for why: a main-loop-deferred bulk copy, like this
        // used to be, could race real overdub audio already landing in
        // the buffer). This is just cheap bookkeeping -- which layer's
        // backup is now valid -- safe to leave at the main loop's own
        // pace since it's no longer time-critical.
        for(int L = 0; L < kNumLayers; L++)
        {
            if(!layers[L].ConsumeOverdubSnapshotRequest())
                continue;
            if(LooperLayer::IsUndoBackupBlocked())
                continue; // a live export has the buffer -- nothing was copied
            g_undo_owner_layer = L;
            g_undo_backup_len  = layers[L].GetRecordedLength();
        }

        ui.Update(events);
        Editor::Update(System::GetNow());
#ifdef CPU_AUDIT
        CpuAuditPoll();
#endif
#ifdef CRASH_CATCH
        CrashAlive();
#endif

        hw.DelayMs(1);
    }
}
