// The audio audit: every engine rendered offline, as main.cpp's audio
// callback calls it (48-frame blocks), after random settings -- a random
// third of the editor's settings set at random through editor.cpp, so each
// goes through the firmware's own setters and ranges -- and now and then a
// random sound loaded. Each engine plays random chords (velocity, pitch
// bend, mod wheel) for 2 s, then every note is let go:
//
//   NaN or Inf   any sample, any time
//   runaway      a sample past +-8
//   stuck        still sounding 12 s after the last note off (the longest
//                release is 5 s)
//
// The reverb (DattorroReverb) and delay (SharedDelay) take every engine's
// sends and are checked the same way (the delay's tail only below 99%
// feedback, which repeats for ever by design).
//
//   audio <rounds> <seed>
//
// The card is $PZD_HOST_SD (a copy). Built with UBSan, as the others.
#define main render_main
#include "render.cpp"
#undef main
#include "editor.h"
#include "dattorro_reverb.h"
#include "shared_delay.h"

#include <cmath>
#include <string>
#include <vector>

namespace
{
size_t Room() { return 512; }
int    Bars() { return tempo.GetBars(); }
void   Preview(int, int, int) {}
void   Key(int, int, int, int) {}
void   Control(int, int, int, int) {}
// The Pod's answers, for reading a setting back.
std::vector<uint8_t> g_last;
void                 Send(const uint8_t* b, size_t n) { g_last.assign(b, b + n); }

const uint8_t kId[3] = {0x7D, 0x50, 0x5A};
void          Cmd(std::vector<uint8_t> body)
{
    body.insert(body.begin(), kId, kId + 3);
    Editor::Push(body.data(), body.size());
    Editor::Update(System::now_ms);
    sequencer.Tick(0, (uint32_t)(MidiSequencer::kPpq * 4 * tempo.GetBars()), false, 0);
}

// A setting's value (its step), read through the editor protocol.
int Get(int i)
{
    g_last.clear();
    Cmd({0x05, (uint8_t)(i & 127), (uint8_t)(i >> 7)});
    if(g_last.size() < 10 || g_last[4] != 0x06)
        return -1;
    return g_last[7] | g_last[8] << 7 | g_last[9] << 14;
}
// A DX7 voice with an operator's Level 4 above 0 sounds for as long as
// the note's off: the envelope ends there (a drone, as on a DX7).
bool DexedHoldsByLevel4(int e)
{
    const int base = e == 1 ? 0 : 166; // Dexed B's settings follow A's
    for(int op = 0; op < 6; op++)
        if(Get(base + 73 + op * 22) > 0)
            return true;
    return false;
}

// Nor is a very slow Rate 4 stuck: at 0 a DX7 takes about five minutes to
// fade. Rendered on, up to ten, it has to reach silence.
bool DexedFadesSlowly(int e)
{
    void  Render(int e, float* l, float* r, float* rl, float* rr, float* dl, float* dr);
    float l[48], r[48], rl[48], rr[48], dl[48], dr[48];
    for(int second = 0; second < 600; second++)
    {
        float peak = 0.f;
        for(int b = 0; b < 1000; b++)
        {
            Render(e, l, r, rl, rr, dl, dr);
            for(int i = 0; i < 48; i++)
                peak = fmaxf(peak, fmaxf(fabsf(l[i]), fabsf(r[i])));
        }
        if(peak < 1e-4f)
            return true;
    }
    return false;
}

int g_problems = 0;
void Problem(const std::string& s)
{
    if(++g_problems <= 40)
        printf("PROBLEM: %s\n", s.c_str());
}

constexpr size_t kBlock = 48;
const char*      kNames[] = {"Grains", "Dexed A", "Dexed B", "Ensemble", "Organ", "Supersaw", "SMPVO", "SMPDR"};

// One engine's block, as main.cpp renders it: the output written, the
// sends added to.
void Render(int e, float* l, float* r, float* rl, float* rr, float* dl, float* dr)
{
    switch(e)
    {
        case 0: granular.Process(kBlock, l, r, rl, rr, dl, dr); break;
        case 1:
        case 2:
        {
            for(size_t i = 0; i < kBlock; i++)
                l[i] = r[i] = 0.f;
            DexedSynth& d      = e == 1 ? dexed : dexed_b;
            const bool  active = d.Render(kBlock, l, r);
            dexed_bus.Process(kBlock, l, r, d.IsCentred(), active, rl, rr, dl, dr);
            break;
        }
        case 3: ensemble.Process(kBlock, l, r, rl, rr, dl, dr); break;
        case 4: organ.Process(kBlock, l, r, rl, rr, dl, dr); break;
        case 5: supersaw.Process(kBlock, l, r, rl, rr, dl, dr); break;
        case 6: sample_synth.Process(kBlock, l, r, rl, rr, dl, dr); break;
        case 7: sample_drum.Process(kBlock, l, r, rl, rr, dl, dr); break;
    }
}
void NoteOn(int e, int n, int v)
{
    switch(e)
    {
        case 0: granular.NoteOn(n, v); break;
        case 1: dexed.NoteOn(n, v); break;
        case 2: dexed_b.NoteOn(n, v); break;
        case 3: ensemble.NoteOn(n, v); break;
        case 4: organ.NoteOn(n, v); break;
        case 5: supersaw.NoteOn(n, v); break;
        case 6: sample_synth.NoteOn(n, v); break;
        case 7: sample_drum.NoteOn(n, v); break;
    }
}
void NoteOff(int e, int n)
{
    switch(e)
    {
        case 0: granular.NoteOff(n); break;
        case 1: dexed.NoteOff(n); break;
        case 2: dexed_b.NoteOff(n); break;
        case 3: ensemble.NoteOff(n); break;
        case 4: organ.NoteOff(n); break;
        case 5: supersaw.NoteOff(n); break;
        case 6: sample_synth.NoteOff(n); break;
        case 7: sample_drum.NoteOff(n); break;
    }
}
void Bend(int e, uint16_t b, float wheel)
{
    switch(e)
    {
        case 1: dexed.SetPitchBend14bit(b), dexed.SetModWheel01(wheel); break;
        case 2: dexed_b.SetPitchBend14bit(b), dexed_b.SetModWheel01(wheel); break;
        case 3: ensemble.SetPitchBend14bit(b), ensemble.SetModWheel01(wheel); break;
        case 4: organ.SetPitchBend14bit(b), organ.SetModWheel01(wheel); break;
        case 5: supersaw.SetPitchBend14bit(b), supersaw.SetModWheel01(wheel); break;
        case 6: sample_synth.SetPitchBend14bit(b), sample_synth.SetModWheel01(wheel); break;
        case 7: sample_drum.SetPitchBend14bit(b), sample_drum.SetModWheel01(wheel); break;
        default: break;
    }
}

struct Watch
{
    std::string what;
    float       peak = 0.f;
    bool        bad  = false;
    double      tail = 0.0, mid = 0.0; // energy over the last second, and 5-6 s after release
    long        tail_n = 0, mid_n = 0;
    void        Take(const float* l, const float* r, bool last_second, bool mid_second = false)
    {
        for(size_t i = 0; i < kBlock; i++)
        {
            const float a = l[i], b = r[i];
            if(!std::isfinite(a) || !std::isfinite(b))
            {
                if(!bad)
                    Problem(what + ": NaN or Inf");
                bad = true;
                return;
            }
            peak = std::max(peak, std::max(fabsf(a), fabsf(b)));
            if(last_second)
            {
                tail += (double)a * a + (double)b * b;
                tail_n += 2;
            }
            if(mid_second)
            {
                mid += (double)a * a + (double)b * b;
                mid_n += 2;
            }
        }
    }
    double TailDb() const { return tail_n ? 10.0 * log10(tail / tail_n + 1e-30) : -300.0; }
    double MidDb() const { return mid_n ? 10.0 * log10(mid / mid_n + 1e-30) : -300.0; }
    // Stuck: still audible and no longer fading (a long release, a big
    // reverb or a long delay feedback still falls; a held voice doesn't).
    bool Stuck() const { return TailDb() > -80.0 && TailDb() > MidDb() - 3.0; }
};
} // namespace

int main(int argc, char** argv)
{
    const int rounds = argc > 1 ? atoi(argv[1]) : 20;
    srand((unsigned)(argc > 2 ? atoi(argv[2]) : 1));
    Init();
    Editor::Engines en{&granular, &dexed, &dexed_b, &ensemble, &organ, &supersaw, &sample_synth, &sample_drum,
                       &ui};
    Editor::Init(en, Send, Room);
    Editor::InitTracks(&sequencer, Bars, Preview);
    Editor::SetKeyboard(Key, Control);
    static DattorroReverb        reverb;
    static DattorroReverbStorage reverb_storage;
    reverb.Init(kSr, reverb_storage);
    static SharedDelay::Bus delay;
    delay.Init();
    for(int round = 0; round < rounds; round++)
    {
        // Settings: a random third of them, at random (the Pod clamps each).
        for(int i = 0; i < 900; i++)
            if(rand() % 3 == 0)
            {
                const uint32_t v = rand() % 2 ? (uint32_t)(rand() % 1000001) : (uint32_t)(rand() % 200);
                Cmd({0x07, (uint8_t)(i & 127), (uint8_t)(i >> 7), (uint8_t)(v & 127), (uint8_t)((v >> 7) & 127),
                     (uint8_t)((v >> 14) & 127)});
            }
        // Now and then a random sound in each engine (its list's first folders).
        if(round % 2 == 0)
            for(int e = 0; e < 8; e++)
                if(rand() % 2)
                {
                    const uint32_t slot = 1 + rand() % 60;
                    Cmd({0x44, (uint8_t)e, (uint8_t)(slot & 127), (uint8_t)((slot >> 7) & 127), 0});
                }
        for(int k = 0; k < 10; k++)
            Step();
        // The reverb and delay as Global sets them, as main.cpp does.
        reverb.SetDecay01(ui.GetReverbSize01());
        reverb.SetPreDelay01(ui.GetReverbPreDelay01());
        reverb.SetPreFilter01(ui.GetReverbPreFilter01());
        reverb.SetInputDiffusion1_01(ui.GetReverbInputDiffusion1_01());
        reverb.SetInputDiffusion2_01(ui.GetReverbInputDiffusion2_01());
        reverb.SetDecayDiffusion01(ui.GetReverbDecayDiffusion01());
        reverb.SetDamping01(ui.GetReverbDamping01());
        SharedDelay::Settings ds = ui.GetDelaySettings();

        for(int e = 0; e < 8; e++)
        {
            Watch w, fx;
            w.what  = std::string(kNames[e]) + " (round " + std::to_string(round) + ")";
            fx.what = std::string("Reverb/Delay after ") + w.what;
            std::vector<int> held;
            const long       play = (long)(2.f * kSr / kBlock), tail = (long)(12.f * kSr / kBlock);
            const long       last = (long)(1.f * kSr / kBlock);
            float l[kBlock], r[kBlock], rl[kBlock], rr[kBlock], dl[kBlock], dr[kBlock], ol[kBlock], orr[kBlock];
            for(long b = 0; b < play + tail; b++)
            {
                delay.Configure(ds, tempo.GetBpm(), kSr); // every block, as main.cpp does
                if(b < play && rand() % 6 == 0)
                {
                    if(held.size() < 12 && rand() % 3)
                    {
                        const int n = 24 + rand() % 84;
                        NoteOn(e, n, 1 + rand() % 127);
                        held.push_back(n);
                    }
                    else if(!held.empty())
                    {
                        const size_t k = rand() % held.size();
                        NoteOff(e, held[k]);
                        held.erase(held.begin() + k);
                    }
                    if(rand() % 4 == 0)
                        Bend(e, (uint16_t)(rand() % 16384), (float)(rand() % 101) / 100.f);
                }
                if(b == play)
                {
                    for(int n : held)
                        NoteOff(e, n);
                    held.clear();
                    Bend(e, 8192, 0.f);
                }
                for(size_t i = 0; i < kBlock; i++)
                    rl[i] = rr[i] = dl[i] = dr[i] = 0.f;
                Render(e, l, r, rl, rr, dl, dr);
                const bool mid_s = b >= play + 5 * last && b < play + 6 * last;
                w.Take(l, r, b >= play + tail - last, mid_s);
                for(size_t i = 0; i < kBlock; i++)
                {
                    float rvl, rvr, dyl, dyr;
                    reverb.Process(rl[i], rr[i], &rvl, &rvr);
                    delay.Process(dl[i], dr[i], &dyl, &dyr);
                    ol[i]  = rvl + dyl;
                    orr[i] = rvr + dyr;
                }
                fx.Take(ol, orr, b >= play + tail - last, mid_s);
                if(w.bad || fx.bad)
                    break;
            }
            if(!w.bad && w.peak > 8.f)
                Problem(w.what + ": runaway, peak " + std::to_string(w.peak));
            if(!w.bad && w.Stuck() && !((e == 1 || e == 2) && (DexedHoldsByLevel4(e) || DexedFadesSlowly(e))))
                Problem(w.what + ": stuck, 12 s after the last note off " + std::to_string(w.TailDb())
                        + " dB, no quieter than 5 s after (" + std::to_string(w.MidDb()) + " dB)");
            if(!fx.bad && fx.peak > 8.f)
                Problem(fx.what + ": runaway, peak " + std::to_string(fx.peak));
            // High feedback (repeats seconds apart, each barely quieter) and full
            // reverb decay ring on by design.
            if(!fx.bad && ds.feedback01 < 0.9f && ui.GetReverbSize01() < 0.99f && fx.Stuck() && w.TailDb() < -80.0)
                Problem(fx.what + ": stuck, 12 s on (" + std::to_string(fx.TailDb()) + " dB, delay feedback "
                        + std::to_string(ds.feedback01) + ", reverb " + std::to_string(ui.GetReverbSize01()) + ")");
        }
        printf("round %d done\n", round);
        fflush(stdout);
    }
    printf("%d rounds, 8 engines each, %d problems\n", rounds, g_problems);
    return g_problems ? 1 : 0;
}
