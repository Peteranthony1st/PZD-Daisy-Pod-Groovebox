#pragma once
#include <cstdint>
#include <cmath>

// MIDI clock in: the tempo and position of whatever sends 24 clocks a
// beat (a DAW, another groovebox), and its Start/Continue/Stop and Song
// Position. See DESIGN.md, MIDI clock.
//
// Two halves. MidiClockIn is fed from the control interrupt as each
// message arrives; ClockFollow runs once per audio block and says what
// the looper's clock should do. The audio callback reads MidiClockIn
// through Read(): it can interrupt the writer, so the writer fills the
// other of two copies and then switches over, and a read always sees
// one whole copy.
class MidiClockIn
{
  public:
    static constexpr int kClocksPerBeat = 24;

    struct State
    {
        uint32_t last_tick  = 0;     // System::GetTick() at the last clock
        float    interval_s = 0.f;   // between clocks, smoothed (0 = no tempo yet)
        int32_t  index      = -1;    // the sender's clock count at the last clock
        bool     running    = false; // started or continued, not stopped
        uint32_t starts = 0, continues = 0, stops = 0, locates = 0; // each event's count
    };

    void Init(uint32_t tick_freq)
    {
        tick_freq_ = tick_freq;
        w_         = State{};
        next_      = 0;
        pending_   = kNone;
        have_tick_ = false;
        ring_head_ = ring_n_ = 0;
        Publish();
    }

    void OnClock(uint32_t tick)
    {
        // The tempo from the time across the last bar of clocks: each
        // arrives up to 1 ms late (they're read once a millisecond), and
        // over a bar that's a few hundredths of a BPM, not one or two.
        if(have_tick_ && (float)(uint32_t)(tick - w_.last_tick) / (float)tick_freq_ > kGapS)
            ring_n_ = 0; // a gap: start the tempo over
        ring_[ring_head_] = tick;
        ring_head_        = (ring_head_ + 1) % kRing;
        if(ring_n_ < kRing)
            ring_n_++;
        if(ring_n_ >= 2)
        {
            const uint32_t oldest = ring_[(ring_head_ + kRing - ring_n_) % kRing];
            w_.interval_s
                = (float)(uint32_t)(tick - oldest) / (float)tick_freq_ / (float)(ring_n_ - 1);
        }
        else
            w_.interval_s = 0.f;
        have_tick_   = true;
        w_.last_tick = tick;
        // Start and Continue take effect on the clock after them.
        if(pending_ == kStart)
        {
            next_ = 0;
            w_.running = true;
            w_.starts++;
        }
        else if(pending_ == kContinue)
        {
            w_.running = true;
            w_.continues++;
        }
        pending_ = kNone;
        if(w_.running)
            w_.index = next_++;
        Publish();
    }

    void OnStart() { pending_ = kStart; }
    void OnContinue() { pending_ = kContinue; }
    void OnStop()
    {
        pending_   = kNone;
        w_.running = false;
        w_.stops++;
        Publish();
    }
    // In 16ths (6 clocks each): where the next Continue picks up.
    void OnSongPosition(uint16_t sixteenths)
    {
        next_    = (int32_t)sixteenths * 6;
        w_.index = next_ - 1;
        w_.locates++;
        Publish();
    }

    State    Read() const { return buf_[active_]; }
    uint32_t TickFreq() const { return tick_freq_; }

    static constexpr float kGapS = 0.3f; // longer than 1/24 beat at 8 BPM
    static constexpr int   kRing = kClocksPerBeat * 4 + 1; // a bar's clocks

  private:
    enum Pending : uint8_t
    {
        kNone,
        kStart,
        kContinue
    };
    void Publish()
    {
        const int other = 1 - active_;
        buf_[other]     = w_;
        active_         = other;
    }

    uint32_t     tick_freq_ = 1;
    State        w_;
    int32_t      next_      = 0;
    Pending      pending_   = kNone;
    bool         have_tick_ = false;
    uint32_t     ring_[kRing] = {};
    int          ring_head_ = 0, ring_n_ = 0;
    State        buf_[2];
    volatile int active_ = 0;
};

// What the looper's clock does with it, once per audio block.
class ClockFollow
{
  public:
    enum Transport
    {
        kNoChange,
        kStart,
        kContinue,
        kStop
    };

    struct In
    {
        MidiClockIn::State s;
        uint32_t now_tick;
        uint32_t tick_freq;
        float    own_bpm;    // the looper's tempo now
        double   own_beats;  // where it is in the loop, in beats
        int      loop_beats; // the loop's length in beats
        bool     tempo_free; // the tempo may follow (no audio held or recording)
        bool     trim_ok;    // speed is the normal 1x (no vari-speed, scrub or freeze)
    };

    struct Out
    {
        bool      receiving = false; // clocks are arriving
        Transport transport = kNoChange;
        bool      set_bpm   = false;
        float     bpm       = 0.f;
        bool      jump      = false; // move to jump_beats now
        double    jump_beats = 0.0;
        float     trim      = 1.f;   // on the looper's speed, to stay in step
    };

    void Reset()
    {
        seen_starts_ = seen_continues_ = seen_stops_ = seen_locates_ = 0;
        primed_      = false;
        err_lp_      = 0.f;
    }

    // Out of line, and so out of ITCM: once a block, and only when
    // following a clock.
    __attribute__((noinline)) Out Update(const In& in)
    {
        Out o;
        const MidiClockIn::State& s = in.s;
        if(!primed_)
        {
            // Events from before following began are history.
            seen_starts_    = s.starts;
            seen_continues_ = s.continues;
            seen_stops_     = s.stops;
            seen_locates_   = s.locates;
            primed_         = true;
        }
        // A clock stamped just after `now` was read is no time ago, not
        // a wrap of the counter.
        const int32_t d_tick = (int32_t)(in.now_tick - s.last_tick);
        const float   since  = d_tick > 0 ? (float)d_tick / (float)in.tick_freq : 0.f;
        o.receiving       = s.interval_s > 0.f && since < MidiClockIn::kGapS;
        const float ext_bpm
            = s.interval_s > 0.f ? 60.f / (s.interval_s * MidiClockIn::kClocksPerBeat) : 0.f;

        // Where the sender is, in beats: its last clock, plus how far
        // towards the next one (stopped, it stays put).
        double ext_beats = 0.0;
        if(s.index >= 0)
        {
            double frac = 0.0;
            if(s.running && s.interval_s > 0.f)
            {
                frac = since / s.interval_s;
                frac = frac > 1.0 ? 1.0 : frac;
            }
            ext_beats = ((double)s.index + frac) / MidiClockIn::kClocksPerBeat;
        }
        const double loop  = in.loop_beats > 0 ? (double)in.loop_beats : 1.0;
        const double in_loop = ext_beats - floor(ext_beats / loop) * loop;

        if(s.starts != seen_starts_)
        {
            o.transport = kStart;
            o.jump      = true;
        }
        else if(s.continues != seen_continues_)
        {
            o.transport = kContinue;
            o.jump      = true;
        }
        else if(s.stops != seen_stops_ && !s.running)
            o.transport = kStop;
        else if(s.locates != seen_locates_ && s.running)
            o.jump = true;
        seen_starts_    = s.starts;
        seen_continues_ = s.continues;
        seen_stops_     = s.stops;
        seen_locates_   = s.locates;
        o.jump_beats    = in_loop;

        if(o.receiving && in.tempo_free)
        {
            o.set_bpm = true;
            o.bpm     = ext_bpm;
        }

        // In step: a small speed trim pulls the loop onto the sender's
        // position, when the tempos are the same -- following, or the
        // recorded tempo matching. With audio held it moves at most 0.4%
        // (a few cents, heard as nothing); following, there's no audio to
        // bend, so it can pull harder and keep up with a tempo ramp. A
        // different recorded tempo keeps its own time, from where Start
        // put it.
        const float bpm_now = o.set_bpm ? ext_bpm : in.own_bpm;
        const bool  same    = ext_bpm > 0.f && fabsf(bpm_now / ext_bpm - 1.f) < kSameTempo;
        if(o.receiving && s.running && s.index >= 0 && in.trim_ok && same && !o.jump)
        {
            double err = in_loop - in.own_beats;
            if(err > loop / 2)
                err -= loop;
            else if(err < -loop / 2)
                err += loop;
            if(fabs(err) > kJumpBeats)
            {
                // Too far out to pull in (clocks lost): go straight there.
                o.jump  = true;
                err_lp_ = 0.f;
            }
            else
            {
                err_lp_ += ((float)err - err_lp_) * kErrSmooth;
                const float lim = in.tempo_free ? kMaxTrimFree : kMaxTrim;
                float       t   = err_lp_ * (in.tempo_free ? kGainFree : kGain);
                t               = t > lim ? lim : (t < -lim ? -lim : t);
                o.trim  = 1.f + t;
            }
        }
        else
            err_lp_ = 0.f;
        return o;
    }

    static constexpr float kSameTempo = 0.003f; // inside what the trim can hold
    static constexpr float kMaxTrim     = 0.004f;
    static constexpr float kGain        = 0.5f; // trim per beat out (~1 s to settle)
    static constexpr float kMaxTrimFree = 0.05f;
    static constexpr float kGainFree    = 2.f;
    static constexpr float kErrSmooth = 0.05f;  // per block: the clocks' 1 ms jitter
    static constexpr float kJumpBeats = 0.25f;

  private:
    uint32_t seen_starts_ = 0, seen_continues_ = 0, seen_stops_ = 0, seen_locates_ = 0;
    bool     primed_ = false;
    float    err_lp_ = 0.f;
};
