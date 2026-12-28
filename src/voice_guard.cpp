#include "voice_guard.h"
#include "granular_engine.h"
#include "dexed_synth.h"
#include "ensemble_synth.h"
#include "supersaw_synth.h"
#include "sample_synth.h"

// Only runs in an overload, so it all stays in flash: the fast memory is full.

__attribute__((noinline)) int VoiceGuard::Voices(int engine) const
{
    switch(engine)
    {
        case kGrains: return grains_->ActiveGrains();
        case kDexedA:
        case kDexedB: return dexed_[engine - kDexedA]->SoundingVoices();
        case kEnsemble:
        case kOrgan: return ens_[engine - kEnsemble]->SoundingVoices();
        case kSupersaw: return ssw_->SoundingVoices();
        default: return smp_[engine - kSampler]->SoundingVoices();
    }
}

// The bass note: the lowest key held anywhere, or kNoNote.
__attribute__((noinline)) int VoiceGuard::LowestHeld() const
{
    int low = VoiceShed::kNoNote;
    for(int n : {dexed_[0]->LowestHeldNote(), dexed_[1]->LowestHeldNote(), ens_[0]->LowestHeldNote(),
                 ens_[1]->LowestHeldNote(), ssw_->LowestHeldNote(), smp_[0]->LowestHeldNote()})
        low = n < low ? n : low;
    return low;
}

__attribute__((noinline)) bool VoiceGuard::ShedOne(int engine, int keep_note, bool fast)
{
    switch(engine)
    {
        case kGrains: return grains_->ShedGrains(kGrainStep);
        case kDexedA:
        case kDexedB: return dexed_[engine - kDexedA]->ShedVoice(keep_note, fast);
        case kEnsemble:
        case kOrgan: return ens_[engine - kEnsemble]->ShedVoice(keep_note, fast);
        case kSupersaw: return ssw_->ShedVoice(keep_note, fast);
        default: return smp_[engine - kSampler]->ShedVoice(keep_note, fast);
    }
}

__attribute__((noinline)) bool VoiceGuard::LetGo(int engine)
{
    if(!ShedOne(engine, LowestHeld(), true))
        return false;
    count_++;
    return true;
}

__attribute__((noinline)) bool VoiceGuard::NoteAddsVoice(int engine) const
{
    const int n = Voices(engine);
    if(n == 0)
        return true;
    switch(engine)
    {
        case kGrains: return grains_->GetPoly();
        // A steal's old note plays on in a spare slot while it fades.
        case kDexedA:
        case kDexedB: return dexed_[engine - kDexedA]->GetMaxVoices() > 1;
        case kEnsemble:
        case kOrgan: return n < ens_[engine - kEnsemble]->GetMaxVoices();
        // Chord glide's notes take the voices of the chord before.
        case kSupersaw:
            return n < ssw_->GetMaxVoices() && ssw_->GetVoiceMode() == SupersawSynth::VoiceMode::Poly
                   && ssw_->GetPorta() != SupersawSynth::Porta::Chord;
        case kSampler: return n < smp_[0]->GetMaxVoices() && !smp_[0]->GetChromaticMono();
        default: return n < smp_[1]->GetMaxVoices();
    }
}

__attribute__((noinline)) void VoiceGuard::Shed(const uint32_t* stage, float budget, float two)
{
    const bool late = two > 1.f; // audio is dropping out now

    // What each engine plays, and what it cost this block. The two Dexeds
    // are timed together: split by their notes.
    int   voices[kEngines];
    float load[kEngines], each[kEngines];
    for(int e = 0; e < kEngines; e++)
        voices[e] = Voices(e);
    const float   inv = 1.f / budget;
    const int     dex = voices[kDexedA] + voices[kDexedB];
    const uint8_t timed[kEngines] = {Prof::kGrains, Prof::kDexed, Prof::kDexed, Prof::kEnsemble,
                                     Prof::kOrgan, Prof::kSampler, Prof::kSmpDrum, Prof::kSupersaw};
    for(int e = 0; e < kEngines; e++)
    {
        const int sharing = e == kDexedA || e == kDexedB ? dex : voices[e];
        each[e]           = sharing > 0 ? (float)stage[timed[e]] * inv / (float)sharing : 0.f;
        // Never so little that one engine is emptied for next to nothing.
        each[e] = each[e] < 0.002f ? 0.002f : each[e];
        load[e] = each[e] * (float)voices[e];
    }

    const int low   = LowestHeld();
    float     over  = (late ? two : sum_ * (1.f / kBlocks)) - kTarget;
    const int most  = late ? 32 : 4; // slowly on purpose, but faster than a fast arp
    bool      tried[kEngines] = {}; // nothing more to give
    for(int n = 0; n < most; n++)
    {
        int e = -1;
        for(int k = 0; k < kEngines; k++)
            if(k != kDrums && !tried[k] && voices[k] > 1 && (e < 0 || load[k] > load[e]))
                e = k;
        if(e < 0 && !tried[kDrums] && voices[kDrums] > 1)
            e = kDrums;
        if(e < 0)
            break;
        const int gone = e == kGrains ? kGrainStep : 1;
        if(!ShedOne(e, low, late))
        {
            tried[e] = true;
            n--;
            continue;
        }
        if(e == kGrains)
        {
            restoring_  = true;
            restore_in_ = kRestoreBlocks;
        }
        count_++;
        voices[e] -= gone;
        load[e] -= each[e] * (float)gone;
        over -= each[e] * (float)gone;
        if(over <= 0.f)
            break;
    }
    // Until the fades are over and the load's measured without them. A
    // sudden jump over 100% in the meantime doesn't wait for a slow fade.
    late_wait_ = late ? 6 : 0;
    wait_      = (late ? 4 : 8) + kBlocks;
}

// One grain back at a time, a few a second, while there's plenty of room.
__attribute__((noinline)) void VoiceGuard::Restore()
{
    restore_in_ = kRestoreBlocks;
    if(steady_ < kRestore)
        restoring_ = grains_->AllowMoreGrains();
}
