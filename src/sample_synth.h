#pragma once
#include <cstdint>
#include "voice_shed.h"
#include "svf_setup.h"
#include <cstddef>
#include "daisysp.h"
#include "gain_ramp.h"
#include "envelope.h"
#include "looper_layer.h" // FilterMode, kFilterMinHz/kFilterMaxHz

// A polyphonic sample player (10 voices, or up to 16) -- the third synth engine
// alongside DexedSynth (FM) and GranularEngine (granular texture).
// Combines two proven patterns already in this codebase rather than
// inventing new ones: DexedSynth's own Voice[]/FindVoiceForNote()
// oldest-note-steal allocator (dexed_synth.h/.cpp), and
// GranularEngine's pitch-tracking math (note_rate_ = 2^((note-60)/12))
// plus its clamp-at-ends linear-interpolated buffer read (RenderGrain()).
//
// A SampleSlot is "one loaded sample plus how it maps to notes" --
// deliberately separate from a Voice (which is "one currently-sounding
// playback instance"). Multiple voices can read the same slot's buffer
// at once (e.g. a chromatic chord) since playback never writes to it.
// Slot audio itself is NOT owned by SampleSynth -- same "does not own
// the buffer" convention GranularEngine::SetSource() already uses --
// a caller (PerformanceStore's kit loader) owns the SDRAM-backed sample
// storage and hands in pointers via LoadSlot().
//
// Explicitly does NOT have the Layer effects cycle (Drive/Bitcrush/
// Chorus/etc.) or the Dexed-only wavefolder -- just filter, per-voice
// ADSR, and the two shared reverb/delay sends, per direct request.
class SampleSynth
{
  public:
    void Init(float sample_rate);

    static constexpr int kMaxVoices     = 16;
    static constexpr int kDefaultVoices = 10;
    static constexpr size_t kMaxProcessBlock = 256; // Process()'s largest block
    // 24, not some rounder number -- matches the real OP-1/OP-XY drum
    // engine's own 24-slot layout exactly, so an authentic multi-sample
    // kit (24 marker-sliced hits) never has to drop any of its slices.
    static constexpr int kMaxSampleSlots = 24;

    // Points slot `index` at already-loaded sample audio (SDRAM-backed,
    // owned by the caller -- see this class's own doc comment). len==0
    // clears the slot (NoteOn() then never matches it). chromatic=false
    // means "fixed native pitch, ignore the incoming note's pitch" (the
    // drum/one-shot case); chromatic=true pitch-shifts across
    // [low_note,high_note] around root_note, same 2^((note-root)/12)
    // formula GranularEngine::NoteOn() already uses.
    void ClearSlot(int index);
    // pitch_offset_semis defaults to 0 (today's exact behavior for
    // every existing caller) -- see SetSlotPitchOffsetSemis()'s own
    // comment for what a non-zero value does.
    void LoadSlot(int index, const float* buf_l, const float* buf_r, int32_t len,
                   bool chromatic, uint8_t root_note, uint8_t low_note, uint8_t high_note,
                   float volume01, int8_t pitch_offset_semis = 0);
    // The same, for 16-bit audio -- what Kits and Sounds load as (half
    // the memory of float, so the Voice and Drum engines each get their
    // own full-length arena). Captures stay float, see LoadSlot().
    void LoadSlot16(int index, const int16_t* pcm_l, const int16_t* pcm_r, int32_t len,
                     bool chromatic, uint8_t root_note, uint8_t low_note, uint8_t high_note,
                     float volume01, int8_t pitch_offset_semis = 0);
    bool  SlotHasSample(int index) const { return index >= 0 && index < kMaxSampleSlots && slots_[index].len > 0; }
    // The lowest note a slot answers to (a kit pad's own note).
    // Whether Release does anything: a drum pad plays to its end whatever the
    // key does, so only a pitched (chromatic) sample hears it.
    bool  UsesRelease() const
    {
        bool drums = false;
        for(const SampleSlot& s : slots_)
        {
            if(s.len > 0 && s.chromatic)
                return true;
            drums |= s.len > 0;
        }
        return !drums;
    }
    int   SlotLowNote(int index) const { return SlotHasSample(index) ? slots_[index].low_note : -1; }

    // Capture/Trim's own "Play" button (Ui::SampleSynthParamPage::Trim)
    // -- a plain, un-pitched, un-gated one-shot readout of slot 0 ONLY,
    // straight through at native speed regardless of that slot's own
    // chromatic/root_note (Tune is for keyboard playback, not for
    // judging the raw trimmed content itself) -- same "always restart
    // from the beginning, tap to retrigger" convention and reasoning as
    // GranularEngine::PlayTrimPreview(). Does not touch voices_[]/ADSR
    // at all -- mixed directly into Process()'s own sum.
    void PlayPreview();

    // ClearSlot()/LoadSlot() only ever touch slots_[] -- a voice
    // currently sounding (held_note != -1, or mid-release-tail with
    // adsr.IsRunning() still true) keeps referencing its own slot index
    // by number, not by content, so swapping that slot's buffer out
    // from under it makes it immediately jump to playing the NEW audio
    // with no NoteOn at all -- heard as "it just starts playing by
    // itself" right after a Kit/Sound load. Callers that replace many
    // slots at once (a whole Kit, or clearing all 24 for a single
    // Sound) call this first so no stale voice survives the swap.
    void ResetAllVoices();

    // Same 3-tier allocation as DexedSynth::FindVoiceForNote() --
    // retrigger the same note if already sounding, else prefer a free
    // AND genuinely idle voice (adsr.IsRunning()==false, the direct
    // equivalent of DexedSynth::VoiceIsIdle()) over one merely freed-
    // but-still-tailing, else steal the oldest by trigger order. A note
    // that matches no slot's range is a no-op -- no voice is touched.
    void NoteOn(uint8_t note, uint8_t velocity);
    // Frees held_note immediately (same convention as DexedSynth::
    // NoteOff()) -- the voice's own Adsr release tail keeps rendering
    // regardless, same as every other engine here. Calls
    // Adsr::ForceRelease() (not just clearing held_note) -- the real
    // fix for a confirmed-on-hardware stuck note found in EnsembleSynth
    // this engine shares the identical risk for: a fast NoteOn
    // immediately followed by this NoteOff, with no audio block ever
    // processed with gate=true in between, leaves Adsr's own gate-edge
    // detection never seeing the release. See Adsr::ForceRelease()'s own
    // doc comment for the full mechanism.
    void NoteOff(uint8_t note);
    // MIDI CC 123 (All Notes Off)/120 (All Sound Off) -- same real-world
    // need as DexedSynth::AllNotesOff() (see its own comment, including
    // the confirmed-on-hardware Akai MPK Mini Plus arp repro): releases
    // every currently-held voice regardless of note number.
    void AllNotesOff();

    // --- Pitch bend + mod wheel -- MIDI-controlled only, no UI page
    // (same "no own page, just a real-time controller input" treatment
    // DexedSynth::SetPitchBend14bit()/SetModWheel01() already get).
    // Bend range is +-2 semitones, same as Dexed's own default pitch
    // bend range (DexedSynth's kControllerPitchRange). Mod wheel drives
    // a simple pitch vibrato (classic "mod wheel = vibrato" convention)
    // since this engine has no filter-cutoff-mod or LFO concept of its
    // own to modulate instead.
    void SetPitchBend14bit(uint16_t raw14); // 0..16383, 8192 = center
    // Global Speed as a tape's: everything's pitch by this ratio (1 =
    // normal), on top of the wheel. From the audio callback.
    void SetTapeRatio(float ratio)
    {
        tape_ratio_      = ratio;
        pitch_bend_rate_ = bend_only_ * tape_ratio_;
    }
    void SetModWheel01(float v01);

    // --- Per-voice ADSR -- one knob set shapes every voice identically,
    // same "one knob configures N internal objects" idiom
    // GranularEngine's own Attack/Decay/Sustain/Release already uses. --
    void  SetAttack01(float v01);
    float GetAttack01() const { return attack01_; }
    float GetAttackSeconds() const
    {
        return kMinAdsrSeconds * powf(kMaxAdsrSeconds / kMinAdsrSeconds, attack01_);
    }
    void  SetDecay01(float v01);
    float GetDecay01() const { return decay01_; }
    float GetDecaySeconds() const
    {
        return kMinAdsrSeconds * powf(kMaxAdsrSeconds / kMinAdsrSeconds, decay01_);
    }
    void  SetSustain01(float v01);
    float GetSustain01() const { return sustain01_; }
    void  SetRelease01(float v01);
    float GetRelease01() const { return release01_; }
    float GetReleaseSeconds() const
    {
        return kMinAdsrSeconds * powf(kMaxAdsrSeconds / kMinAdsrSeconds, release01_);
    }

    // --- Bus filter (post-mix) -- verbatim same shape as DexedSynth/
    // GranularEngine's own (FilterMode enum shared via looper_layer.h). -
    void       SetFilterMode(FilterMode m) { filter_mode_ = m; }
    FilterMode GetFilterMode() const { return filter_mode_; }
    void       SetFilterCutoff01(float v01) { filter_cutoff01_ = v01; }
    float      GetFilterCutoff01() const { return filter_cutoff01_; }
    void       SetFilterResonance01(float v01) { filter_res01_ = v01; }
    float      GetFilterResonance01() const { return filter_res01_; }

    // --- Output level / Pan -- same curve/law every other engine here
    // uses (SetOutputLevel01: powf(v01,2.5f)*1.4f; Pan: linear panL=1-v,
    // panR=v). ------------------------------------------------------
    void  SetOutputLevel01(float v01);
    float GetOutputLevel01() const { return output_level01_; }
    void  SetPan01(float v01);
    float GetPan01() const { return pan01_; }
    // Gain into the soft limiter, 0 to +12 dB (1x to 4x) -- same control
    // as EnsembleSynth::SetGain01(), for quiet samples. Not part of
    // SampleSynthPresetData (kits are load-only and that struct is baked
    // into KIT.DAT); SMPVO/SMPDR user presets carry it alongside instead.
    void  SetGain01(float v01)
    {
        gain01_ = v01 < 0.f ? 0.f : (v01 > 1.f ? 1.f : v01);
        gain_   = powf(4.f, gain01_);
    }
    float GetGain01() const { return gain01_; }

    // How much a note's velocity sets its level: 0 = every hit at full
    // level (as before this existed), 1 = soft hits down to silence. Its
    // own setting per engine (SMPVO/SMPDR's MIDI page, B2 then K1), kept with the
    // User presets like Gain rather than in SampleSynthPresetData. Applies
    // from the next note. SMPVO starts at 50%; SMPDR at 0%, so a kit plays
    // every hit at full level until it's turned up (main.cpp sets it).
    static constexpr float kDefaultVelSens01     = 0.5f;
    static constexpr float kDefaultDrumVelSens01 = 0.f;
    void  SetVelSens01(float v01) { vel_sens01_ = v01 < 0.f ? 0.f : (v01 > 1.f ? 1.f : v01); }
    float GetVelSens01() const { return vel_sens01_; }

    // Most notes at once, 1..kMaxVoices (the MIDI page's K2), as Ensemble's.
    // Kept with the User presets, like Vel Sens. Turning it down releases
    // held notes above it; a one-shot already ringing plays to its end.
    void SetMaxVoices(int n);
    int  GetMaxVoices() const { return max_voices_; }

    // For VoiceGuard (voice_guard.h), from the audio callback: notes sounding,
    // the lowest key held, and letting go of one note over a few ms.
    int  SoundingVoices() const;
    int  LowestHeldNote() const;
    bool ShedVoice(int keep_note, bool fast);

    // --- Reverb/delay send -- identical shape to DexedSynth/
    // GranularEngine's own, same shared buses in main.cpp. -----------
    void  SetReverbSend01(float v01) { reverb_send01_ = v01; }
    float GetReverbSend01() const { return reverb_send01_; }
    void  SetDelaySend01(float v01) { delay_send01_ = v01; }
    float GetDelaySend01() const { return delay_send01_; }

    // See SampleSynthPresetData::mono_choke's own comment.
    void SetMonoChoke(bool v) { mono_choke_ = v; }
    bool GetMonoChoke() const { return mono_choke_; }

    // SMPVO's own Tune page -- Mono/Poly for CHROMATIC content, a
    // deliberately different mechanism from mono_choke_ above (that
    // one's specifically for one-shot/drum pads choking each other,
    // with a fade-out window; this is classic monophonic-synth "last
    // note wins," where the displaced note just gets a normal release
    // via its own existing gate/ADSR, since chromatic content already
    // responds to NoteOff -- see NoteOn()'s own comment). Off (Poly)
    // by default.
    void SetChromaticMono(bool v) { chromatic_mono_ = v; }
    bool GetChromaticMono() const { return chromatic_mono_; }

    // Setup page's own Tune knob -- a live poke, no reload needed (the
    // buffer pointer/len are untouched, only this one field is read at
    // NoteOn() time, see that function's own comment). Deliberately a
    // flat additive offset applied to BOTH chromatic and one-shot
    // slots the same way: for a one-shot (drum) slot, which otherwise
    // always plays at native pitch regardless of which key triggered
    // it, this is the only way to transpose it at all; for a chromatic
    // Sound it's equivalent to shifting root_note, just without
    // needing to cache/restore the original root_note to compute a
    // relative shift each time the knob moves.
    void SetSlotPitchOffsetSemis(int index, int8_t semis);

    // Same PRE-limiter tap convention as DexedSynth::IsLimiting()/
    // GetPreLimiterLevel01() -- see those for the full reasoning (a
    // post-tanhf()/post-output_level_/post-pan check could never
    // usefully fire).
    bool  IsLimiting() const { return pre_limiter_clip_hold_ > 0.f; }
    float GetPreLimiterLevel01() const { return pre_limiter_level_; }

    // Renders `size` samples. WRITES out_l/out_r (main.cpp needs this
    // exact signal for more than one consumer, same reasoning as every
    // other engine's own Process() doc comment). ADDS into
    // reverb_send_l/r and delay_send_l/r (already zeroed by the caller
    // for this block, same shared-bus convention every other
    // contributor uses).
    void Process(size_t size, float* out_l, float* out_r, float* reverb_send_l,
                 float* reverb_send_r, float* delay_send_l, float* delay_send_r);

    // Flat snapshot of every knob-adjustable setting -- NOT the sample
    // audio itself (that's identified by filename/slot assignment, see
    // PerformanceStore's own kit save/load), same "preset != captured
    // audio" split GranularPresetData already uses.
    struct SampleSynthPresetData
    {
        float   attack01        = 0.01f;
        float   decay01         = 0.3f;
        float   sustain01       = 0.8f;
        float   release01       = 0.2f;
        int32_t filter_mode     = (int32_t)FilterMode::Off;
        float   filter_cutoff01 = 1.f;
        float   filter_res01    = 0.f;
        float   output_level01  = 0.70f;
        float   pan01           = 0.5f;
        float   reverb_send01   = 0.f;
        float   delay_send01    = 0.f;
        // Appended, not inserted -- see PerformanceStore's own
        // kSampleSynthKitDataV2Size comment for why field order here
        // matters for old-kit-file compatibility. One-shot (non-
        // chromatic) voices only: a new pad choke every other one-shot
        // voice instead of layering over it. Off by default (matches
        // every kit saved before this existed, and a real drum kit's
        // independent kick/snare/hihat pads should keep overlapping
        // freely) -- PerformanceStore::ImportAifDrumPack() turns it on
        // for imported Breaks only, since every pad there is a
        // sequential slice of one continuous recording (confirmed
        // against real op1fun break packs), not an independent sound,
        // so two of them ringing at once is never musically intended.
        bool mono_choke = false;
    };
    void                   ApplyPreset(const SampleSynthPresetData& p);
    SampleSynthPresetData  CapturePreset() const;

  private:
    struct SampleSlot
    {
        const float* buf_l = nullptr;
        const float* buf_r = nullptr;
        // Set instead of buf_l/buf_r for a LoadSlot16() slot.
        const int16_t* pcm_l = nullptr;
        const int16_t* pcm_r = nullptr;
        int32_t      len   = 0;
        bool         chromatic = false;
        uint8_t      root_note = 60;
        uint8_t      low_note  = 0;
        uint8_t      high_note = 127;
        float        volume01  = 0.8f;
        // See SetSlotPitchOffsetSemis()'s own comment -- only read for
        // one-shot (chromatic==false) slots, at NoteOn() time.
        int8_t       pitch_offset_semis = 0;
        // Both channels hold the same audio (a mono file loads into both),
        // so a voice reads and smooths it once -- see RenderVoice().
        bool         mono = false;

        float L(int i) const { return pcm_l ? (float)pcm_l[i] * (1.f / 32768.f) : buf_l[i]; }
        float R(int i) const { return pcm_r ? (float)pcm_r[i] * (1.f / 32768.f) : buf_r[i]; }
    };
    SampleSlot slots_[kMaxSampleSlots];

    struct Voice
    {
        int           held_note   = -1; // -1 = free
        uint8_t       velocity     = 100;
        float         vel_gain     = 1.f; // from velocity and Vel Sens, set at NoteOn
        uint32_t      triggered_at = 0;
        int           slot         = -1; // which SampleSlot this voice reads from
        double        read_pos     = 0.0; // a float runs out of digits (and off pitch) seconds in
        float         read_inc     = 1.f;
        Envelope      adsr;
        bool          shed         = false; // let go by ShedVoice(), fading out
    };
    VoiceShed::Info ShedInfo(int i) const;
    Voice    voices_[kMaxVoices];
    uint32_t trigger_seq_ = 0;
    int      max_voices_  = kDefaultVoices;

    int FindVoiceForNote(uint8_t note);
    // Renders one voice's own next sample (clamp-at-ends linear
    // interpolation, same shape/reasoning as GranularEngine::
    // RenderGrain() -- a one-shot sample is not a seamless loop, so
    // wrapping at the ends would fabricate a real discontinuity).
    void RenderVoice(Voice& v, float& out_l, float& out_r, float pitch_mult);

    // The actual fade duration for a one-shot of this length -- never
    // more than half the slice itself. kOneShotTailFadeSamples applied
    // as a flat, unscaled duration was a real, confirmed-on-hardware
    // bug: a splice shorter than that window (op-1 break slices range
    // from tens of ms to multiple seconds) had `remaining < window`
    // true from its very FIRST sample, so the whole hit played back
    // already attenuated from the start -- for short enough slices,
    // near silent the whole way through, not just faded at the tail.
    static float OneShotFadeWindow(int32_t slot_len)
    {
        float half = (float)slot_len * 0.5f;
        return kOneShotTailFadeSamples < half ? kOneShotTailFadeSamples : half;
    }

    float sample_rate_ = 48000.f;

    // Pitch bend + mod wheel (vibrato) -- see SetPitchBend14bit()/
    // SetModWheel01()'s own comments. current_pitch_mult_ is recomputed
    // once per sample in Process() (bend * vibrato LFO) and read by
    // RenderVoice() for every active voice that same sample -- a global
    // multiplier on top of each voice's own read_inc, not baked into
    // read_inc itself, since bend/vibrato both change continuously
    // while a note is still held.
    static constexpr float kPitchBendSemitones  = 2.f; // same range Dexed's own default uses
    static constexpr float kVibratoHz           = 5.f;
    static constexpr float kVibratoMaxSemitones = 0.5f; // depth at full mod wheel
    // ~40ms @ 48kHz (bumped from ~20ms -- still audibly clicking there,
    // confirmed on hardware, so duration was still the limiting factor
    // rather than the fade mechanism itself). Shared by Process() (a
    // one-shot's own natural end) and NoteOn() (choking an overlapping
    // one-shot when mono_choke_ is on) -- both need the same forced
    // fade so neither path ever stops a one-shot with a hard, click-
    // producing discontinuity. Real op-1 break slices are cut wherever
    // the next hit begins, not at a zero-crossing, so without this the
    // buffer's own last sample is often far from silent.
    static constexpr float kOneShotTailFadeSamples = 1920.f;
    bool  mono_choke_        = false; // see SampleSynthPresetData::mono_choke
    bool  chromatic_mono_    = false; // see SetChromaticMono()'s own comment
    float pitch_bend01_      = 0.f; // -1..1, 0 = center
    float bend_only_         = 1.f; // 2^(bend_semitones/12), cached by the setter
    float tape_ratio_        = 1.f;
    float pitch_bend_rate_   = 1.f; // the two together
    float mod_wheel01_       = 0.f;
    float vibrato_phase_     = 0.f;
    float current_pitch_mult_ = 1.f; // recomputed once per sample in Process()

    TptSvf filter_l_, filter_r_;
    FilterFade filter_fade_;
    CutoffCurve cutoff_curve_;
    FilterMode   filter_mode_     = FilterMode::Off;
    float        filter_cutoff01_ = 1.f;
    float        filter_res01_    = 0.f;

    float attack01_ = 0.01f, decay01_ = 0.3f, sustain01_ = 0.8f, release01_ = 0.2f;
    static constexpr float kMinAdsrSeconds = 0.005f;
    static constexpr float kMaxAdsrSeconds = 3.f;

    float output_level01_ = 0.70f;
    float output_level_   = 1.f; // powf(output_level01_,2.5f)*1.4f, cached by the setter
    float gain01_         = 0.f;
    // Level x Gain into the limiter, and Pan after it, gliding (see
    // gain_ramp.h).
    OutputRamps ramps_;
    float vel_sens01_     = kDefaultVelSens01;
    float gain_           = 1.f; // powf(4, gain01_), cached by SetGain01()
    float pan01_          = 0.5f;
    float pan_l_gain_ = 0.7071f; // EqualPowerPan(pan01_), control-rate cache
    float pan_r_gain_ = 0.7071f;

    float reverb_send01_ = 0.f;
    float delay_send01_  = 0.f;

    // Same threshold/hold-seconds convention as every other clip latch
    // in this project (DexedSynth::IsLimiting(), LooperLayer::clip_hold_).
    static constexpr float kPreLimiterClipThreshold = 1.f;
    static constexpr float kClipHoldSeconds         = 0.5f;
    static constexpr float kMeterReleaseSeconds     = 0.3f;
    float pre_limiter_clip_hold_ = 0.f;
    // Loudest output sample of the last block -- Process() only skips while
    // this is silent, so a filter/chorus/fold tail is never cut off.
    float last_block_peak_ = 0.f;
    float pre_limiter_level_     = 0.f;

    // See PlayPreview()'s own comment.
    bool  preview_active_ = false;
    float preview_pos_    = 0.f;
};
