#pragma once

// Set true to make AudioCallback() (main.cpp) output silence and skip
// touching the tempo clock or any layer entirely, without altering their
// state -- a way to make a multi-step, blocking main-loop operation
// atomic with respect to real-time audio.
//
// Why this exists: PerformanceStore::Load() restores layers one at a
// time, and each one can take a while (streaming its recorded audio off
// the SD card). The audio ISR keeps running throughout a blocking main-
// loop call like that -- it isn't paused just because main() is busy --
// so without this, a layer already restored earlier in the loop starts
// playing (and the tempo clock keeps ticking) while later layers are
// still being read, and every layer ends up started at a different
// sample offset: audibly out of sync with each other, and with the
// tempo/metronome. Ui::TriggerLoad() sets this before calling Load() and
// clears it only after every layer AND the tempo's phase (see
// TempoClock::ResetPhase()) have been fully restored, so playback always
// resumes with everything aligned to sample 0 at once.
extern volatile bool g_audio_suspended;

// Set (with g_audio_suspended) by Ui::TriggerLoad(): while suspended, the
// MIDI sequencer and the arps see the clock stopped, not frozen where the
// last performance was -- so the loaded one starts cleanly from bar 1, as
// when the looper's switched back on.
extern volatile bool g_seq_hold;

// Loop starts so far (TempoTick::loop_start) -- what the song counts its
// repeats in. Written by AudioCallback(), read by the UI.
extern volatile uint32_t g_loop_starts;

// Global:Tempo's Clock External (see midi_clock.h): whether MIDI clocks
// are arriving, and whether a MIDI Stop is holding everything where it
// is. Written by AudioCallback(), read by the UI.
extern volatile bool g_clock_receiving;
extern volatile bool g_ext_stopped;

// Live level meters + clip-indicator latches for the 4 Mixer channels
// that don't otherwise have anywhere to track this (the 4 loop layers
// already have their own, see LooperLayer::GetLevel()/IsClipping()) --
// Grains and Dexed read their own post-mixer-gain output (gran_l/
// dexed_l, the same signal that feeds both the live mix and a
// recording), Bypass reads its own post-gain/pre-pan monitor signal
// (byp_mono), and Master reads the final out[] after everything
// (volume, reverb, delay, filter, click) has been mixed in. All 4
// updated once per sample in AudioCallback() (main.cpp), same one-pole
// smoothing and clip-hold-latch convention as LooperLayer's own meter_/
// clip_hold_ -- see Ui::MixerGetLevel01()/MixerIsClipping().
extern float g_grains_level;
extern float g_dexed_level;
extern float g_bypass_level;
extern float g_master_level;
extern float g_grains_clip_hold;
extern float g_dexed_clip_hold;
extern float g_bypass_clip_hold;
extern float g_master_clip_hold;

// Live CPU load, for Global:Mixer's own readout -- see main.cpp's two
// daisy::CpuLoadMeter instances (that class's own smoothed-average
// reading feeds g_cpu_avg_load every block; g_cpu_peak_load is the
// highest single block seen since its own meter's last Reset(), which
// main.cpp calls on a rolling ~10s timer so a just-made change's new
// peak becomes visible again quickly instead of staying stuck on
// whatever the worst moment was several minutes ago). Both 0..1 (not a
// percentage -- the UI multiplies by 100 for display).
extern float g_cpu_avg_load;
extern float g_cpu_peak_load;
// Seconds left of the "!" by that reading: over 0 for a few seconds after
// VoiceGuard (voice_guard.h) let go of a note.
extern float g_cpu_shed_hold;
