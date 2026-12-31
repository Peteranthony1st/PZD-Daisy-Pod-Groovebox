#pragma once
#include <cmath>
#include <cstddef>
#include <cstdint>

// The song as a tape on a reel (Global:Speed): grabbed it slows to a stop,
// turned by hand it moves either way at the speed of the turning. Turned as
// it plays, forwards pushes it on faster, and backwards takes it from the
// motor, as a hand on a record does, until the turning stops. Wound it
// races past, and let go it spins back up from wherever it was left. This
// works out how fast it moves, a block at a time; the audio callback moves
// the loops and the song's position by it together. No hardware here.
class TapeReel
{
  public:
    enum Mode : uint8_t
    {
        kPlay,
        kHeld,
        kRewind,
        kForward
    };
    static constexpr float kSpinSeconds = 0.35f; // to a stop, or back up
    static constexpr float kWindSpeed   = 4.f;
    // A detent's worth of tape: a turn of the encoder in 1.8 s (a record's
    // 33 1/3) plays at about normal speed.
    static constexpr float kClickSeconds = 0.075f;
    // Detents come one by one; the tape moves smoothly between them.
    static constexpr float kHandSeconds = 0.07f;
    static constexpr float kMaxHand     = 6.f;
    // Turned back while it plays: how fast the hand stops the motor, and how
    // long after the last detent it lets go.
    static constexpr float kGripSeconds = 0.06f;
    static constexpr float kGripHold    = 0.2f;

    void Reset() { moving_ = false, motor_ = 1.f, a_ = hand_ = grip_ = 0.f, from_ = to_ = 1.f; }

    // Nothing to do: the song plays at its own speed.
    bool Idle(Mode m) const { return m == kPlay && !moving_; }

    // The next block of n samples: play is the song's own speed, clicks
    // the detents turned since the last. True once, when it's back at that
    // speed.
    bool Begin(Mode m, float play, int clicks, size_t n, float sample_rate)
    {
        if(!moving_)
        {
            moving_ = true;
            motor_ = target_ = to_ = play;
            a_ = hand_ = grip_ = 0.f;
        }
        const float dt = (float)n / sample_rate;
        if(m != kPlay)
            grip_ = 0.f;
        else if(clicks < 0 || (clicks > 0 && grip_ > 0.f)) // and forwards again, still in hand
            grip_ = kGripHold;
        else if(grip_ > 0.f)
            grip_ -= dt;
        const bool  gripped = grip_ > 0.f;
        const float target  = gripped || m == kHeld ? 0.f
                              : m == kPlay          ? play
                              : m == kRewind        ? -kWindSpeed
                                                    : kWindSpeed;
        if(target != target_)
        {
            const float far = fabsf(target - motor_);
            rate_           = (far > 1.f ? far : 1.f) / (gripped ? kGripSeconds : kSpinSeconds);
            target_         = target;
        }
        const float step = rate_ * dt;
        motor_ = fabsf(target - motor_) <= step ? target : motor_ + (target > motor_ ? step : -step);

        // Two smoothers in a row; over time they move the tape exactly the
        // detents' distance.
        const float k = 1.f - expf(-dt / kHandSeconds);
        a_ += (float)clicks * kClickSeconds / dt * k;
        a_ = a_ > kMaxHand ? kMaxHand : (a_ < -kMaxHand ? -kMaxHand : a_);
        hand_ += (a_ - hand_) * k;
        a_ -= a_ * k;
        if(fabsf(hand_) < 0.001f && fabsf(a_) < 0.001f)
            a_ = hand_ = 0.f;

        from_ = to_;
        to_   = motor_ + hand_;
        if(m == kPlay && !gripped && motor_ == play && hand_ == 0.f && from_ == to_)
        {
            moving_ = false;
            return true;
        }
        return false;
    }

    // The block's speed at its start and end, going evenly between, and
    // over the whole of it.
    float From() const { return from_; }
    float To() const { return to_; }
    float Speed() const { return 0.5f * (from_ + to_); }

    // How loud tape is at a speed: gone as it stops.
    static float Loudness(float speed)
    {
        const float s = fabsf(speed) * (1.f / 0.12f);
        return s < 1.f ? s : 1.f;
    }

  private:
    bool  moving_ = false;
    float motor_ = 1.f, target_ = 1.f, rate_ = 1.f;
    float a_ = 0.f, hand_ = 0.f;
    float grip_ = 0.f; // seconds left of it
    float from_ = 1.f, to_ = 1.f;
};
