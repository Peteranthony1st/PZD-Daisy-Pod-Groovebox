#include "note_queue.h"
#include "daisy_seed.h"

namespace
{
// What a note takes of the CPU, measured on the Pod (Grains: eight grains),
// in VoiceGuard::Engine's order.
constexpr float kNoteCost[VoiceGuard::kEngines]
    = {0.040f, 0.0135f, 0.0085f, 0.008f, 0.007f, 0.011f, 0.005f, 0.0145f};

// IRQs off: for Off() from the main loop, which this timer can interrupt,
// and for letting go of a voice, which the audio callback does too. (Never
// around an engine's NoteOn: that turns them back on itself.)
struct Quiet
{
    uint32_t primask;
    Quiet() : primask(__get_PRIMASK()) { __disable_irq(); }
    ~Quiet() { __set_PRIMASK(primask); }
};
} // namespace

// What one more note takes, or 0 if it takes a voice over instead.
float NoteQueue::Cost(int engine) const
{
    return guard_->NoteAddsVoice(engine) ? kNoteCost[engine] : 0.f;
}

// The load once everything started so far is playing.
float NoteQueue::Load()
{
    const uint32_t block = guard_->Blocks();
    if(block != block_)
        started_ = 0.f; // measured now
    for(uint32_t n = block - block_ < kFading ? block - block_ : kFading; n > 0; n--)
    {
        for(int i = kFading - 1; i > 0; i--)
            fading_[i] = fading_[i - 1];
        fading_[0] = 0.f;
    }
    block_ = block;
    return guard_->Load() + started_;
}

void NoteQueue::Start(const Slot& s, uint32_t now, float cost)
{
    if(now - burst_at_[s.engine] > kBurstMs)
    {
        burst_at_[s.engine] = now;
        burst_n_[s.engine]  = 0;
    }
    burst_n_[s.engine]++;
    Load(); // up to this block, before adding to it
    started_ += cost;
    start_(s.engine, s.note, s.velocity, s.track);
}

void NoteQueue::On(int engine, uint8_t note, uint8_t velocity, int track, uint32_t now)
{
    for(int i = ending_ - 1; i >= 0; i--)
        if(endings_[i].engine == engine && endings_[i].note == note)
            End(i); // struck again before its short note ended: that first
    Slot s;
    s.engine   = (uint8_t)engine;
    s.note     = note;
    s.velocity = velocity;
    s.track    = (int8_t)track;
    s.at       = (uint16_t)now;
    for(int i = 0; i < waiting_; i++)
        if(slots_[i].engine == engine)
        {
            if(slots_[i].note == note)
            {
                // Struck again while it waits: one note, from when it was first.
                s.turn    = slots_[i].turn;
                s.at      = slots_[i].at;
                slots_[i] = s;
                return;
            }
            s.turn++;
        }
    const float cost = Cost(engine);
    if(engine == VoiceGuard::kDrums || cost <= 0.f || Load() + cost <= kLimit || waiting_ == kSlots)
    {
        Start(s, now, cost);
        return;
    }
    int at = waiting_;
    for(; at > 0 && slots_[at - 1].turn > s.turn; at--)
        slots_[at] = slots_[at - 1];
    slots_[at] = s;
    waiting_++;
    waited_++;
}

void NoteQueue::Off(int engine, uint8_t note)
{
    {
        Quiet q;
        for(int i = 0; i < waiting_; i++)
            if(slots_[i].engine == engine && slots_[i].note == note)
                slots_[i].off = true;
    }
    stop_(engine, note); // the engine may be playing the same key from before
}

void NoteQueue::End(int i)
{
    const Ending e = endings_[i];
    endings_[i]    = endings_[--ending_];
    stop_(e.engine, e.note);
}

void NoteQueue::AllOff(int engine)
{
    int n = 0;
    for(int i = 0; i < waiting_; i++)
        if(slots_[i].engine != engine)
            slots_[n++] = slots_[i];
    waiting_ = n;
    for(int i = ending_ - 1; i >= 0; i--)
        if(endings_[i].engine == engine)
            End(i);
}

void NoteQueue::Clear()
{
    waiting_ = 0;
    while(ending_ > 0)
        End(ending_ - 1);
}

void NoteQueue::Tick(uint32_t now)
{
    for(int i = ending_ - 1; i >= 0; i--)
        if((int32_t)(now - endings_[i].at) >= 0)
            End(i);
    if(waiting_ == 0)
        return;

    float cost[kEngines]; // each engine's next note, looked up once until it plays one
    for(float& c : cost)
        c = -1.f;
    float load    = Load();
    float need    = 0.f;
    bool  overdue = false;
    int   n       = 0; // those still waiting
    for(int i = 0; i < waiting_; i++)
    {
        const Slot     s   = slots_[i];
        const uint32_t age = (uint16_t)(now - s.at);
        float&         c   = cost[s.engine];
        if(c < 0.f)
            c = Cost(s.engine);
        const bool late = age >= kLongestMs && !overdue; // one a tick, so VoiceGuard keeps up
        if((c > 0.f && load + c > kLimit && !late) || (s.off && ending_ == kEndings))
        {
            if(age >= kPatientMs)
                need += c;
            slots_[n++] = s;
            continue;
        }
        overdue  = overdue || late;
        longest_ = age > longest_ ? age : longest_;
        Start(s, now, c);
        load = Load();
        c    = -1.f;
        if(s.off)
            endings_[ending_++] = {s.engine, s.note, now + kSoundMs};
    }
    waiting_ = n;
    if(need > 0.f)
        MakeRoom(need, now);
}

// Lets go of as many old notes as the waiting ones need, less what's
// fading already. Notes of the chord that's starting go only once every
// engine is out of older ones.
void NoteQueue::MakeRoom(float need, uint32_t now)
{
    need -= kLimit - Load(); // less what's free, or more if it's over already
    for(float f : fading_)
        need -= f;
    if(need <= 0.f)
        return;
    int  spare[kEngines]; // notes each may lose
    bool chord = false;
    auto count = [&] {
        for(int e = 0; e < kEngines; e++)
        {
            const int keep = !chord && now - burst_at_[e] <= kBurstMs && burst_n_[e] > 1 ? burst_n_[e] : 1;
            spare[e]       = e == VoiceGuard::kGrains || e == VoiceGuard::kDrums ? 0 : guard_->Voices(e) - keep;
        }
    };
    count();
    while(need > 0.f)
    {
        // The engine whose spare notes take the most.
        int best = -1;
        for(int e = 0; e < kEngines; e++)
            if(spare[e] > 0 && (best < 0 || (float)spare[e] * kNoteCost[e] > (float)spare[best] * kNoteCost[best]))
                best = e;
        if(best < 0)
        {
            if(chord)
                return;
            chord = true;
            count();
            continue;
        }
        bool gone;
        {
            Quiet q;
            gone = guard_->LetGo(best);
        }
        if(!gone)
        {
            spare[best] = 0;
            continue;
        }
        spare[best]--;
        need -= kNoteCost[best];
        fading_[0] += kNoteCost[best];
    }
}
