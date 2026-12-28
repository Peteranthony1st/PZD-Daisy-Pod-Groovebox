#pragma once
#include <cstddef>
#include <cstdint>
#include "profiler.h"

class GranularEngine;
class DexedSynth;
class EnsembleSynth;
class SupersawSynth;
class SampleSynth;

// Keeps the Groovebox running when it's asked for more notes than the CPU
// can play. The audio callback outranks everything else, so past 100% the
// code that ends notes, reads the knobs and draws the screen never runs
// again: the notes that caused it can't stop, and only the power switch
// gets it back. So the callback itself watches its load, a block at a
// time, and lets go of notes before that:
//
// The load here is the audio's alone. The control tick (knobs, buttons, MIDI
// and the tracks' notes) and the knobs' ADC take about 14% more, whatever
// plays, so at 86% the screen gets nothing and the notes start to come late.
//
// - Under the limits nothing happens at all, and a lone busy block is ignored.
// - Over kSteady for a tenth of a second (the screen would lag), or over
//   kBrief for 11 ms (the notes would), the engine using the most CPU fades
//   out a note, or up to four (released ones first, then the oldest held),
//   and the load is looked at again once the fades are over.
// - Two blocks in a row over 100%: several go at once, with a shorter fade.
//
// Each engine keeps its newest note, the lowest key held anywhere stays,
// and drums go last. Grains start fewer grains rather than lose a note, and
// get them back as room returns. Loops, recordings and effects are never
// touched, and no setting changes. A note let go of doesn't come back.
class VoiceGuard
{
  public:
    // In main.cpp's SustainEngine order.
    enum Engine
    {
        kGrains,
        kDexedA,
        kDexedB,
        kEnsemble,
        kOrgan,
        kSampler,
        kDrums,
        kSupersaw,
        kEngines
    };
    static constexpr float kSteady  = 0.76f; // the load it keeps under, over 0.1 s
    static constexpr float kBrief   = 0.85f; // and over 11 ms
    static constexpr float kTarget  = 0.74f; // what an overload is brought down to
    static constexpr float kRestore = 0.68f; // under this, Grains get grains back

    // Written out on purpose, see DexedBus's.
    VoiceGuard() {}

    void Init(GranularEngine* grains, DexedSynth* dexed_a, DexedSynth* dexed_b, EnsembleSynth* ensemble,
              EnsembleSynth* organ, SupersawSynth* supersaw, SampleSynth* sampler, SampleSynth* drums)
    {
        grains_ = grains;
        dexed_[0] = dexed_a;
        dexed_[1] = dexed_b;
        ens_[0] = ensemble;
        ens_[1] = organ;
        ssw_    = supersaw;
        smp_[0] = sampler;
        smp_[1] = drums;
    }

    // At the end of every block: its cycles, whole and per engine, and the
    // cycles there are for one.
    void Block(const uint32_t stage[Prof::kNumStages], uint32_t total, float budget)
    {
        const float load = (float)total / budget;
        sum_ += load - recent_[at_];
        const float two = (load + recent_[(at_ + kBlocks - 1) % kBlocks]) * 0.5f;
        recent_[at_]    = load;
        load_           = load;
        blocks_         = blocks_ + 1;
        at_             = (at_ + 1) % kBlocks;
        steady_ += (load - steady_) * (1.f / 75.f);
        wait_ -= wait_ > 0;
        late_wait_ -= late_wait_ > 0;
        if((two > 1.f && late_wait_ == 0) || (wait_ == 0 && (sum_ > kBrief * kBlocks || (steady_ > kSteady && sum_ > kTarget * kBlocks))))
            Shed(stage, budget, two);
        else if(restoring_ && --restore_in_ <= 0)
            Restore();
    }

    // For NoteQueue, from the control timer: the last block's load, the
    // blocks so far, the notes an engine plays, whether one more adds a
    // voice (or takes one over), and one let go of with the short fade
    // (interrupts off for that: the audio callback does the same).
    float    Load() const { return load_; }
    uint32_t Blocks() const { return blocks_; }
    int      Voices(int engine) const;
    bool     NoteAddsVoice(int engine) const;
    bool     LetGo(int engine);

    // Notes (and steps of Grains) let go of since power-up, for the tests.
    uint32_t Count() const { return count_; }

  private:
    static constexpr int kBlocks        = 8;   // the load is averaged over: 11 ms
    static constexpr int kRestoreBlocks = 150; // 0.2 s
    static constexpr int kGrainStep     = 4;   // grains let go of at a time

    void Shed(const uint32_t* stage, float budget, float two);
    void Restore();
    int  LowestHeld() const;
    bool ShedOne(int engine, int keep_note, bool fast);

    GranularEngine* grains_   = nullptr;
    DexedSynth*     dexed_[2] = {};
    EnsembleSynth*  ens_[2]   = {};
    SupersawSynth*  ssw_      = nullptr;
    SampleSynth*    smp_[2]   = {};

    float    recent_[kBlocks] = {};
    float    sum_             = 0.f;
    float    steady_          = 0.f; // the load, smoothed over 0.1 s
    int      at_ = 0, restore_in_ = 0;
    int      wait_ = 0, late_wait_ = 0; // blocks until the next one, over the limits and over 100%
    bool     restoring_ = false;
    uint32_t count_     = 0;

    volatile float    load_   = 0.f;
    volatile uint32_t blocks_ = 0;
};
