// Global Speed's pitch, every engine: the fundamental each one plays at a
// speed against the one at normal speed, for notes struck before and after
// the change, with the wheel bent too. "hash": the sound at normal speed, to
// hold against another version's. "knob <dir>": K1's semitones and the page.
//   tape [hash | knob <dir>]
#define private public
#define main render_main
#include "render.cpp"
#undef main
#undef private
#include <cmath>
#include <cstring>
#include <vector>

static const char* kName[8] = {"Grains", "Dexed A", "Dexed B", "Ensemble", "Organ", "Supersaw", "SMPVO", "SMPDR"};
static float       sine_l[288000], sine_r[288000];

static void On(int e, int n)
{
    switch(e)
    {
        case 0: granular.NoteOn(n, 100); break;
        case 1: dexed.NoteOn(n, 100); break;
        case 2: dexed_b.NoteOn(n, 100); break;
        case 3: ensemble.NoteOn(n, 100); break;
        case 4: organ.NoteOn(n, 100); break;
        case 5: supersaw.NoteOn(n, 100); break;
        case 6: sample_synth.NoteOn(n, 100); break;
        case 7: sample_drum.NoteOn(n, 100); break;
    }
}
static void Off(int e)
{
    switch(e)
    {
        case 0: granular.AllNotesOff(); break;
        case 1: dexed.AllNotesOff(); break;
        case 2: dexed_b.AllNotesOff(); break;
        case 3: ensemble.AllNotesOff(); break;
        case 4: organ.AllNotesOff(); break;
        case 5: supersaw.AllNotesOff(); break;
        case 6: sample_synth.AllNotesOff(); break;
        case 7: sample_drum.AllNotesOff(); break;
    }
}
static void Bend(int e, uint16_t b)
{
    switch(e)
    {
        case 1: dexed.SetPitchBend14bit(b); break;
        case 2: dexed_b.SetPitchBend14bit(b); break;
        case 3: ensemble.SetPitchBend14bit(b); break;
        case 4: organ.SetPitchBend14bit(b); break;
        case 5: supersaw.SetPitchBend14bit(b); break;
        case 6: sample_synth.SetPitchBend14bit(b); break;
        case 7: sample_drum.SetPitchBend14bit(b); break;
    }
}
static void Run(int e, int blocks, std::vector<float>* out)
{
    float l[64], r[64], x[4][64];
    for(int b = 0; b < blocks; b++)
    {
        memset(x, 0, sizeof x), memset(l, 0, sizeof l), memset(r, 0, sizeof r);
        switch(e)
        {
            case 0: granular.Process(64, l, r, x[0], x[1], x[2], x[3]); break;
            case 1: dexed.Render(64, l, r); break;
            case 2: dexed_b.Render(64, l, r); break;
            case 3: ensemble.Process(64, l, r, x[0], x[1], x[2], x[3]); break;
            case 4: organ.Process(64, l, r, x[0], x[1], x[2], x[3]); break;
            case 5: supersaw.Process(64, l, r, x[0], x[1], x[2], x[3]); break;
            case 6: sample_synth.Process(64, l, r, x[0], x[1], x[2], x[3]); break;
            case 7: sample_drum.Process(64, l, r, x[0], x[1], x[2], x[3]); break;
        }
        if(out)
            out->insert(out->end(), l, l + 64);
    }
}
#ifndef TAPE_HASH_ONLY
static void Tape(int e, float r)
{
    switch(e)
    {
        case 0: granular.SetTapeRatio(r); break;
        case 1: dexed.SetTapeRatio(r); break;
        case 2: dexed_b.SetTapeRatio(r); break;
        case 3: ensemble.SetTapeRatio(r); break;
        case 4: organ.SetTapeRatio(r); break;
        case 5: supersaw.SetTapeRatio(r); break;
        case 6: sample_synth.SetTapeRatio(r); break;
        case 7: sample_drum.SetTapeRatio(r); break;
    }
}
#endif
// The strongest partial near `about` Hz, to a fraction of a cent.
static double Peak(const std::vector<float>& x, double about)
{
    auto power = [&](double f) {
        double c = 0, s = 0;
        for(size_t i = 0; i < x.size(); i++)
        {
            const double w = 0.5 - 0.5 * cos(2 * M_PI * i / x.size()), a = 2 * M_PI * f * i / 48000.0;
            c += x[i] * w * cos(a), s += x[i] * w * sin(a);
        }
        return c * c + s * s;
    };
    double best = about, bp = -1;
    for(double step : {1.0, 0.1, 0.01})
    {
        const double mid = best;
        for(int k = -12; k <= 12; k++)
        {
            const double f = mid + k * step, p = power(f);
            if(p > bp)
                bp = p, best = f;
        }
    }
    return best;
}

#ifndef TAPE_HASH_ONLY
static int Knob(const std::string& dir)
{
    int  bad = 0;
    auto ok  = [&](bool c, const char* what) { bad += !c, printf("%s %s\n", c ? "ok " : "BAD", what); };
    ui.screen_ = Ui::Screen::Speed;
    while(ui.splash_active_)
        Step();
    Rest();
    ok(ui.GetProjectSpeed() == 1.f, "starts at exactly 1x");
    // K1 picked up from either side, slow and fast, for every setting it can
    // find: nothing moves until the knob is there, then each semitone in
    // order; and turned away from right on the setting, it follows.
    const auto sweep = [&](float from, int set, int way, float by) {
        ui.screen_ = Ui::Screen::Global, ui.global_page_ = Ui::GlobalPage::File, hw.knob[0] = from, Rest();
        ui.SetSpeedSemis(set);
        ui.screen_ = Ui::Screen::Speed, Rest();
        bool good = ui.speed_semis_ == set;
        for(int prev = set; hw.knob[0] != (way < 0 ? 0.f : 1.f);)
        {
            hw.knob[0] = std::max(0.f, std::min(1.f, hw.knob[0] + way * by)), Step();
            good &= (ui.speed_semis_ - prev) * way >= 0 && (by > .01f || abs(ui.speed_semis_ - prev) <= 1);
            prev = ui.speed_semis_;
        }
        Rest();
        if(!(good && ui.speed_semis_ == way * Ui::kSpeedSemis))
            printf("  from %.2f, set %d, way %d by %.3f: ends %d, order %s\n", from, set, way, by, ui.speed_semis_, good ? "good" : "bad");
        return good && ui.speed_semis_ == way * Ui::kSpeedSemis;
    };
    int lost = 0;
    for(int set = -11; set <= 11; set++)
        for(float by : {.002f, .007f, .06f})
        {
            const float at = ((float)(set + 12) + .5f) / 25.f;
            lost += !sweep(0.f, set, 1, by), lost += !sweep(1.f, set, -1, by);
            lost += !sweep(at, set, 1, by), lost += !sweep(at, set, -1, by);
        }
    printf("%d of 276 sweeps wrong\n", lost);
    ok(!lost, "K1 gives every semitone in order, never the wrong way");
    sweep(1.f, 0, -1, .01f);
    ok(ui.GetProjectSpeed() == .5f, "-12 is half speed");
    // Resting on every edge with a little noise: at most one change each.
    int flicks = 0;
    for(int k = 1; k < Ui::kSpeedSteps; k++)
    {
        int was = -99, n = 0;
        for(int i = 0; i < 200; i++)
        {
            ui.SetProjectSpeed01((float)k / Ui::kSpeedSteps + (i & 1 ? .004f : -.004f));
            n += was != -99 && ui.speed_semis_ != was, was = ui.speed_semis_;
        }
        flicks += n > 1;
    }
    ok(!flicks, "no flicking on an edge");
    bool exact = true;
    for(int n = -12; n <= 12; n++)
    {
        ui.SetSpeedSemis(n);
        exact &= fabs(1200 * log2(ui.GetProjectSpeed()) - 100 * n) < .01;
        const float held = ui.GetProjectSpeed01();
        ui.SetProjectSpeed01(held);
        exact &= ui.speed_semis_ == n;
        ui.k1_pickup_engaged_[(size_t)Ui::KnobContext::GlobalSpeed] = false;
        ui.k1_moved_ = false, ui.k1_entry_raw_ = hw.knob[0];
        if(n == -12 || n == -5 || n == 0 || n == 12)
            Rest(), Save(dir + "/speed" + std::to_string(n) + ".pbm");
    }
    ok(exact, "every step exactly a semitone, and the knob picks up where it is");
    UiControlEvents ev;
    ui.SetSpeedSemis(7);
    Hold("b2", 60), Rest();
    ok(ui.GetProjectSpeed() == 1.f, "B2 resets");
    printf("%d problems\n", bad);
    return bad != 0;
}
#endif

int main(int argc, char** argv)
{
    Init();
    for(int i = 0; i < 288000; i++) // 261.63 Hz: note 60 of the samplers and Grains
        sine_l[i] = sine_r[i] = 0.4f * sinf(2.f * (float)M_PI * fmodf(261.6256f * i / 48000.f, 1.f));
    granular.SetSource(sine_l, sine_r, 288000);
    granular.SetPosition01(.3f);
    granular.SetSpray01(0.f);
    // Pointer moving at the grains' own speed: they add up to the sine.
    granular.SetScan01(.5f + .04f + sqrtf(.5f) * .46f);
    sample_synth.LoadSlot(0, sine_l, sine_r, 288000, true, 60, 0, 127, .8f);
    sample_drum.LoadSlot(0, sine_l, sine_r, 288000, false, 60, 0, 127, .8f);
    supersaw.SetDetune01(0.f);
#ifndef TAPE_HASH_ONLY
    if(argc > 2)
        return Knob(argv[2]);
#endif
    if(argc > 1)
    {
        for(int e = 0; e < 8; e++)
        {
            std::vector<float> x;
            for(int n : {48, 60, 67})
            {
                On(e, n), Run(e, 300, &x);
                Bend(e, 12000), Run(e, 200, &x);
                Bend(e, 8192), Run(e, 200, &x);
            }
            Off(e), Run(e, 600, &x);
            uint64_t h = 1469598103934665603ull;
            for(float v : x)
            {
                uint32_t w;
                memcpy(&w, &v, 4);
                h = (h ^ w) * 1099511628211ull;
            }
            printf("%-9s %016llx\n", kName[e], (unsigned long long)h);
        }
        return 0;
    }
#ifndef TAPE_HASH_ONLY
    // Everything that sways the pitch by itself, off.
    supersaw.SetMix01(0.f), supersaw.SetBalance01(0.f), supersaw.SetChorusDepth01(0.f);
    for(int d = 0; d < 3; d++)
        supersaw.SetLfoDepth01(d, .5f);
    ensemble.SetChorusDepth01(0.f), organ.SetChorusDepth01(0.f);
    for(DexedSynth* d : {&dexed, &dexed_b})
    {
        for(int b : {139, 140, 143})
            d->SetPatchByte(b, 0);
        for(int op = 0; op < 6; op++)
            d->SetPatchByte(op * 21 + 20, 7);
    }
    int bad = 0;
    for(int e = 0; e < 8; e++)
    {
        printf("%-9s", kName[e]);
        double base = 0, bent = 0;
        for(float r : {1.f, .06f, .3f, .5f, .8f, 1.3f, 2.f, 4.f, 6.f})
            for(int how = 0; how < 3; how++) // struck before; struck after; and bent up 2 semitones
            {
                if(how == 2 && e == 0)
                    continue; // Grains has no bend
                if((e >= 6 && r > 2.f) || (e == 4 && r < .1f))
                    continue; // the sample's over too soon; the 16' drawbar's the strongest
                Tape(e, how == 0 ? 1.f : r);
                Bend(e, how == 2 ? 16383 : 8192);
                On(e, 60);
                Run(e, 100, nullptr);
                Tape(e, r);
                Run(e, 900, nullptr); // past the attack, and any grain begun at the old speed
                std::vector<float> x;
                Run(e, 1500, &x);
                if(e == 0)
                {
                    int n = 0;
                    for(auto& g : granular.grains_)
                        if(g.active && ++n && fabsf(fabsf(g.read_inc) / r - 1.f) > 1e-4f)
                            bad++, printf("(! %.4f)", g.read_inc);
                    if(!n)
                        bad++, printf("(no grains)");
                    if(how == 0)
                        printf("  x%.2g %d grains", r, n);
                    Off(e), Run(e, 3000, nullptr);
                    continue;
                }
                Off(e);
                Bend(e, 8192);
                Run(e, 3000, nullptr);
                double& ref = how == 2 ? bent : base;
                const double f = Peak(x, ref ? ref * r : 261.6256 * (how == 2 ? 1.1225 : 1.0));
                if(!ref)
                    ref = f;
                const double cents = 1200 * log2(f / (ref * r));
                if(how != 1)
                    printf("  x%.2g%s %+.1fc", r, how ? "+bend" : "", cents);
                if(fabs(cents) > 3)
                    bad++, printf("(!)");
            }
        Tape(e, 1.f);
        puts("");
    }
    printf("%d problems\n", bad);
    return bad != 0;
#endif
}
