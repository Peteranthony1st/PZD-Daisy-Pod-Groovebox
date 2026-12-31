// The tape reel (Global:Speed): its page and buttons, and the clock, the
// loops and the MIDI tracks under it -- in time afterwards, however it was
// turned, with no clicks and no stuck notes. The audio callback's own part
// is taken from main.cpp as it is (see the Makefile).   reel <dir> [seconds] [seed]
#define private public
#define main render_main
#define SeqNote UnusedSeqNote
#include "render.cpp"
#undef SeqNote
#undef main
#undef private
#include <cmath>
#include <cstring>
#include <random>
#include <vector>

static volatile bool g_reel_still = false, g_reel_back = false;
#include "obj/reel_glue.inc"

static constexpr int      kB   = 64;
static constexpr uint32_t kPpq = MidiSequencer::kPpq;
static int                bad  = 0;
static void ok(bool c, const char* what)
{
    bad += !c;
    printf("%s %s\n", c ? "ok " : "BAD", what);
}

static int    sounding = 0, note_ons = 0, still_ons = 0, back_ons = 0, doubled = 0;
static double song = 0; // where the song is, in samples since it began
static int    on_count[128];
static bool   play_ssaw = false;
static void   Note(int, int, uint8_t n, uint8_t v)
{
    if(play_ssaw)
    {
        for(int c : {(int)n, n + 4, n + 7})
            v ? supersaw.NoteOn(c, v) : supersaw.NoteOff(c);
    }
    if(v)
    {
        doubled += on_count[n] > 0;
        on_count[n]++, sounding++, note_ons++;
        still_ons += g_reel_still, back_ons += g_reel_back;
    }
    else if(on_count[n])
        on_count[n]--, sounding--;
}

static std::vector<float> heard; // layer 1
static double             last_speed = 1;
static int                nudged_too_far = 0, wrong_beat = 0, beats_checked = 0;
static void Block(bool song_playing = false)
{
    static float zero[kB], l[kB], r[kB], x[kB], y[kB];
    const float  vari = ui.GetProjectSpeed();
    const TapeReel::Mode mode = ui.GetReelMode();
    float        speed = vari;
    const double was = tempo.GetLoopBeats();
    static float seen = 1.f;
    if(vari != seen && vari == 1.f)
        LoopsToWholeSamples();
    seen = vari;
    if(!ReelIdle(mode))
        speed = ReelSpeed(mode, vari, true, kB, kSr);
    const double nudge = (tempo.GetLoopBeats() - was) * 24000.;
    nudged_too_far += fabs(nudge) > .5001;
    song += nudge; // the loops put on whole samples: half a sample at most
    if(!ui.IsSongPlaying())
        g_reel_passed_back = 0;
    TempoClock::TempoTick ticks[kB];
    for(int i = 0; i < kB; i++)
    {
        ticks[i] = speed < 0.f ? ReelStepBack(speed) : tempo.Process(speed);
        if(ticks[i].loop_start)
        {
            if(g_reel_passed_back > 0)
                g_reel_passed_back--, ticks[i].loop_start = false;
            else
                g_loop_starts = g_loop_starts + 1;
        }
        song += speed;
    }
    last_speed = speed;
    // The bar and beat on screen, all the while: at the tape's own place
    // (either side of a beat's very edge will do).
    const double beat = song / 24000., edge = fabs(beat - floor(beat + .5));
    const int    all  = tempo.GetBars() * 4, now = ((int)floor(beat) % all + all) % all;
    beats_checked += speed < 0.f;
    wrong_beat += edge > .001 && tempo.GetBarInLoop() * 4 + tempo.GetBeatInBar() != now;
    const float* in[2] = {zero, zero};
    for(int L = 0; L < (int)kNumLayers; L++)
    {
        memset(l, 0, sizeof l), memset(r, 0, sizeof r);
        float *o[2] = {l, r}, *s[2] = {x, y};
        layers[L].Process(in, o, s, s, kB, ticks, tempo, speed);
        if(L == 0)
            heard.insert(heard.end(), l, l + kB);
    }
    sequencer.SetReel(g_reel_still, g_reel_back, ui.IsSongPlaying());
    sequencer.Tick(tempo.GetLoopTick(kPpq), (uint32_t)tempo.GetBars() * 4 * kPpq, true, 0);
}
static void Blocks(double secs)
{
    for(int i = 0; i < secs * kSr / kB; i++)
    {
        if(i % 8 == 0)
            Step();
        Block();
    }
}

static void Pattern(int t, int p, int length, int bars, uint8_t note)
{
    sequencer.SwitchPattern(t, p);
    sequencer.tracks_[t].length_index = (uint8_t)length;
    for(int b = 0; b < bars * 4; b++)
    {
        sequencer.Insert(t, b * kPpq, note, 100);
        sequencer.Insert(t, b * kPpq + kPpq * 3 / 4, note, 0);
    }
    sequencer.tracks_[t].state = MidiSequencer::State::Playing;
}

static std::string Dir;
static void Shot(const char* n) { ui.Draw(), Save(Dir + "/reel-" + n + ".pbm"); }

int main(int argc, char** argv)
{
    Dir                 = argc > 1 ? argv[1] : ".";
    const double secs   = argc > 2 ? atof(argv[2]) : 120;
    std::mt19937 rnd(argc > 3 ? atoi(argv[3]) : 1);
    Init();
    while(ui.splash_active_)
        Step();
    sequencer.Init(&Note, g_seq_patterns);
    tempo.SetBpm(120.f), tempo.SetBars(2);
    const size_t len = tempo.GetLoopLengthSamples(); // 192000
    // 250 Hz: a whole number of cycles in the loop, so any click is the reel's.
    for(int L : {0, 1})
    {
        for(size_t i = 0; i < len; i++)
            layers[L].GetBufferL()[i] = layers[L].buffer_r_[i]
                = LooperLayer::ToSample(0.5f * sinf(2.f * (float)M_PI * (float)(i % 192) / 192.f));
        layers[L].RestoreRecordedLength(len);
        layers[L].state_ = L ? LayerState::Paused : LayerState::Playing;
    }
    tempo.ResetPhase();
    Pattern(0, 0, 2, 2, 40); // the loop's length
    Pattern(1, 0, 3, 4, 41); // two loops
    Pattern(2, 0, 2, 2, 42), Pattern(2, 1, 1, 1, 43), Pattern(2, 2, 3, 4, 44); // chained: 1, 1/2, 2 loops
    const int8_t chain[3] = {0, 1, 2};
    ui.screen_ = Ui::Screen::Global, ui.global_page_ = Ui::GlobalPage::Speed;
    Step(), Shot("cover");
    {
        UiControlEvents e;
        e.encoder_click_fell = true;
        Step(e), Step();
        ok(ui.screen_ == Ui::Screen::Speed, "a press opens it");
    }
    Block();
    sequencer.StartChain(2, chain, 3);
    sequencer.tracks_[2].chain_sync = true;
    Blocks(.5);

    // --- The page
    Shot("play");
    Hold("b1", 60);
    ok(ui.GetReelMode() == TapeReel::kHeld, "B1 grabs");
    Blocks(.6);
    ok(last_speed == 0. && sounding == 0, "it stops, and the notes with it");
    Shot("held");
    const double before = song;
    UiControlEvents turn;
    for(int i = 0; i < 24; i++)
        turn.encoder_delta = 1, Step(turn), Blocks(.075);
    Blocks(1.);
    ok(fabs(song - before - 1.8 * kSr) < 200, "24 detents move it 1.8 s of tape");
    ok(ui.screen_ == Ui::Screen::Speed, "turning stays on the page");
    const double b2 = song;
    for(int i = 0; i < 10; i++)
        turn.encoder_delta = -1, Step(turn), Blocks(.04);
    Blocks(1.);
    ok(fabs(song - b2 + .75 * kSr) < 200, "and back");
    ui.SetSpeedSemis(-5);
    hw.button1.pressed = true, hw.button1.down_ms = System::now_ms;
    Blocks(1.);
    ok(ui.GetReelMode() == TapeReel::kRewind && last_speed == -4., "B1 held rewinds");
    Shot("rewind");
    Release("b1", 1000), Blocks(.8);
    ok(ui.GetReelMode() == TapeReel::kHeld && last_speed == 0., "and holds again after");
    Hold("b1", 60), Blocks(1.);
    ok(g_reel.Idle(ui.GetReelMode()) && fabs(last_speed - ui.GetProjectSpeed()) < 1e-6, "B1 lets go, to the song's speed");
    hw.button2.pressed = true, hw.button2.down_ms = System::now_ms;
    Blocks(1.);
    ok(ui.GetReelMode() == TapeReel::kForward && last_speed == 4., "B2 held goes forward");
    Shot("forward");
    Release("b2", 1000), Blocks(1.);
    ok(ui.speed_semis_ == -5 && g_reel.Idle(ui.GetReelMode()), "and plays on after, the speed not reset");
    Hold("b2", 60);
    ok(ui.speed_semis_ == 0, "B2 tapped resets the speed");
    layers[2].state_ = LayerState::ArmedCountIn;
    Hold("b1", 60);
    ok(ui.GetReelMode() == TapeReel::kPlay, "not while recording");
    Shot("busy");
    hw.button1.pressed = true, hw.button1.down_ms = System::now_ms;
    Blocks(.6);
    ok(ui.GetReelMode() == TapeReel::kPlay, "nor winding");
    Release("b1", 600);
    layers[2].state_ = LayerState::Empty;
    Hold("b1", 60), Blocks(.6);
    ui.screen_ = Ui::Screen::Home;
    Blocks(1.);
    ok(g_reel.Idle(ui.GetReelMode()), "leaving the page lets go");

    // --- Turned as it plays
    ui.screen_ = Ui::Screen::Speed;
    for(int st : {0, -5, 12})
    {
        ui.SetSpeedSemis(st), Blocks(1.);
        const double v = ui.GetProjectSpeed();
        const auto   go = [&](int way, int n, double gap) {
            const double a = song;
            double       least = 99, most = -99;
            for(int i = 0; i < n; i++)
            {
                turn.encoder_delta = way, Step(turn), Blocks(gap);
                if(i > 4)
                    least = std::min(least, last_speed), most = std::max(most, last_speed);
            }
            Blocks(1.2);
            printf("  %+dst, %d detents %s at %.0f a second: %.2f to %.2fx, moved %.2f s\n", st, n, way > 0 ? "on" : "back",
                   1 / gap, least, most, (song - a) / kSr);
            ok(g_reel.Idle(ui.GetReelMode()) && fabs(last_speed - v) < 1e-6, "  and it plays on by itself");
            return way > 0 ? least > v + .5 : most < -.3;
        };
        ok(go(1, 24, .05), "turned on, it goes faster than it plays");
        ok(go(-1, 24, .1), "turned back slowly, it goes back");
        ok(go(-1, 24, .03), "turned back fast, it goes back");
    }
    ui.SetSpeedSemis(0), Blocks(1.);
    layers[2].state_ = LayerState::ArmedCountIn;
    const double rec = song;
    turn.encoder_delta = -1, Step(turn), Blocks(.5);
    ok(last_speed == 1. && fabs(song - rec - .5 * kSr) < 600 && ui.screen_ == Ui::Screen::Speed, "not while recording");
    layers[2].state_ = LayerState::Empty;
    Blocks(.5);
    ok(last_speed == 1., "nor saved up for after it");
    // --- In time, whatever's done with it
    ui.screen_ = Ui::Screen::Speed;
    double worst = 0;
    int    slips = 0, stuck = 0, chains = 0, rounds = 0, fract = 0;
    const double loop_ticks = tempo.GetBars() * 4 * kPpq;
    const auto   first      = heard.size();
    std::vector<size_t> grabs;
    double       done = 0;
    const auto   R    = [&](double a, double b) { return a + (b - a) * (rnd() % 10000) / 1e4; };
    while(done < secs)
    {
        const size_t was = heard.size();
        if(rnd() % 3 == 0)
            ui.SetSpeedSemis(rnd() % 2 ? 0 : (int)(rnd() % 25) - 12);
        ui.reel_grabbed_ = rnd() % 2; // or turned and wound as it plays
        for(int g = rnd() % 5; g >= 0; g--)
            switch(rnd() % 4)
            {
                case 0: ui.reel_wind_ = -1, Blocks(R(.05, 2.)), ui.reel_wind_ = 0; break;
                case 1: ui.reel_wind_ = 1, Blocks(R(.05, 2.)), ui.reel_wind_ = 0; break;
                case 2: Blocks(R(.02, .7)); break;
                default:
                    for(int k = rnd() % 40, way = rnd() % 2 ? 1 : -1; k >= 0; k--)
                        ui.reel_clicks_ = ui.reel_clicks_ + (uint32_t)way, Blocks(R(.01, .12));
            }
        ui.reel_grabbed_ = false;
        ui.SetSpeedSemis(rnd() % 3 ? 0 : ui.speed_semis_);
        Blocks(1.2);
        rounds++;
        // Everything against where the song should be.
        const double at = fmod(fmod(song + 0., (double)len) + len, (double)len);
        const auto   gap = [&](double a, double b, double n) { return fabs(remainder(a - b, n)); };
        worst = std::max(worst, gap(tempo.GetLoopBeats() * 24000., at, len));
        worst = std::max(worst, gap(layers[0].play_pos_, tempo.GetLoopBeats() * 24000., len));
        worst = std::max(worst, gap(layers[1].play_pos_, layers[0].play_pos_, len));
        fract += ui.speed_semis_ == 0 && layers[0].play_pos_ != floor(layers[0].play_pos_);
        if(ui.speed_semis_ == 0 && layers[0].play_pos_ != floor(layers[0].play_pos_) && fract < 4)
            printf("  round %d: at %.4f, idle %d motor %.6f hand %.6f from %.6f to %.6f speed %.6f\n", rounds, layers[0].play_pos_,
                   g_reel.Idle(ui.GetReelMode()), g_reel.motor_, g_reel.hand_, g_reel.from_, g_reel.to_, last_speed);
        if(fabs(remainder(sequencer.GetPosTicks(1) - tempo.GetLoopTick(kPpq), loop_ticks)) > 1 && slips < 3)
            printf("  round %d: track 2 off within the loop\n", rounds);
        const double t = tempo.GetLoopTick(kPpq) + loop_ticks * floor((song - 0.) / len + 1e-6 - (at > len - 2 ? 1 : 0));
        const double two = fmod(fmod(t, 2 * loop_ticks) + 2 * loop_ticks, 2 * loop_ticks);
        slips += gap(sequencer.GetPosTicks(1), two, 2 * loop_ticks) > 2;
        const double c3 = fmod(fmod(t, 3.5 * loop_ticks) + 3.5 * loop_ticks, 3.5 * loop_ticks);
        const int    p  = c3 < loop_ticks ? 0 : c3 < 1.5 * loop_ticks ? 1 : 2;
        const double el = c3 - (p == 0 ? 0 : p == 1 ? loop_ticks : 1.5 * loop_ticks);
        if(sequencer.GetPattern(2) != p || fabs(sequencer.GetPosTicks(2) - el) > 2)
        {
            if(chains++ < 3)
                printf("  round %d: chain plays %d at %u, should be %d at %.0f\n", rounds, sequencer.GetPattern(2), sequencer.GetPosTicks(2), p, el);
        }
        stuck += sounding > 3;
        done += (heard.size() - was) / kSr;
    }
    printf("%d rounds; furthest out of time %.3f samples\n", rounds, worst);
    ok(worst < .1 && !nudged_too_far, "clock, playing loop and paused loop together");
    printf("beat counter: %d blocks checked going backwards\n", beats_checked);
    ok(!wrong_beat, "the beat counter follows the tape, both ways");
    ok(!fract, "loops back on whole samples at normal speed");
    ok(!slips, "a two-loop track keeps its place");
    ok(!chains, "a chain keeps its place");
    ok(!stuck && !doubled && !still_ons, "no stuck or doubled notes, none with the tape still");
    printf("%d notes played, %d of them backwards\n", note_ons, back_ons);
    // 250 Hz at 0.5 and at most 10x the speed never steps further than this.
    float step = 0;
    for(size_t i = first + 1; i < heard.size(); i++)
        step = std::max(step, fabsf(heard[i] - heard[i - 1]));
    float jerk = 0; // against a straight line on: a click is a corner
    for(size_t i = first + 2; i < heard.size(); i++)
        jerk = std::max(jerk, fabsf(heard[i] - 2 * heard[i - 1] + heard[i - 2]));
    printf("largest step %.4f, corner %.4f\n", step, jerk);
    ok(step < .5f * 2 * M_PI * 250 / kSr * 10.5f && jerk < .06f, "no clicks");
    // --- Backwards every note plays once, for as long as it does forwards;
    // and moving off in the middle of one, it sounds again.
    const int8_t alone[1] = {0};
    sequencer.StartChain(2, alone, 1);
    ui.SetSpeedSemis(0), Blocks(6.);
    ui.reel_grabbed_ = true, Blocks(1.);
    int turns_bad = 0, sounded = 0;
    for(int k = 0; k < 60; k++) // a detent at a time, back and on, at rest between
    {
        const double b0 = song / 24000.;
        note_ons = 0;
        ui.reel_clicks_ = ui.reel_clicks_ + (uint32_t)(k % 7 < 4 ? -1 : 1);
        Blocks(.8);
        const double b1 = song / 24000., lo = std::min(b0, b1), hi = std::max(b0, b1);
        // A note is down for the first 3/4 of each beat, on two tracks (and the chain's).
        const bool down = fmod(lo + 1000, 1.) < .74 || fmod(hi + 1000, 1.) < .74 || floor(lo) != floor(hi);
        const bool clear = fmod(lo + 1000, 1.) > .77 && floor(lo) == floor(hi);
        turns_bad += (down && note_ons < 2) || (clear && note_ons > 0) || sounding != 0;
        sounded += note_ons > 0;
    }
    printf("%d of 60 single detents sounded notes\n", sounded);
    ok(!turns_bad, "single detents sound what's down there, and nothing's left on");
    note_ons = back_ons = 0;
    const double r0 = song;
    ui.reel_wind_ = -1, Blocks(4.), ui.reel_wind_ = 0, Blocks(1.);
    const double beats = (r0 - song) / 24000.;
    printf("rewound %.1f beats: %d notes backwards\n", beats, back_ons);
    ok(fabs(back_ons - 2 * beats) <= 4 || fabs(back_ons - 3 * beats) <= 6, "rewinding plays every note");
    ui.reel_grabbed_ = false, Blocks(1.);
    // --- With a song playing, a loop start gone back over doesn't count twice.
    ui.song_playing_ = true, ui.song_waiting_ = false, ui.song_.len = 1, ui.song_.steps[0].repeats = 30;
    ui.song_step_ = 0, ui.song_queued_ = false, ui.song_step_loop_ = g_loop_starts;
    const uint32_t s0 = g_loop_starts;
    const double   p0 = floor(song / len);
    Blocks(5.);
    ui.reel_grabbed_ = true, ui.reel_wind_ = -1, Blocks(3.), ui.reel_wind_ = 0, ui.reel_grabbed_ = false;
    Blocks(18.);
    ok((double)(g_loop_starts - s0) == floor(song / len) - p0, "a song counts its loops once");
    // --- A synth on the tape: never louder for being wound.
    ui.song_playing_ = false, play_ssaw = true;
    const auto loud = [&](double secs, const char* name) {
        float  peak = 0;
        double sum  = 0;
        int    n    = 0;
        for(int i = 0; i < secs * kSr / kB; i++)
        {
            if(i % 8 == 0)
                Step();
            Block();
            static float l[kB], r[kB], x[kB];
            const bool   on = LooperLayer::reel.on;
            const float  at = on ? ReelPitch((float)last_speed) : ui.GetProjectSpeed();
            static float ratio = 1.f;
            if(at != ratio)
                SetTapeRatio(ratio = at);
            supersaw.Process(kB, l, r, x, x, x, x);
            float* const b[2] = {l, r};
            if(on)
                ReelFade(b, 2, kB);
            if(i * kB > .6 * kSr)
                for(float v : l)
                    peak = std::max(peak, fabsf(v)), sum += v * v, n++;
        }
        printf("  %-8s peak %.3f rms %.3f\n", name, peak, sqrt(sum / n));
        return peak;
    };
    Blocks(3.);
    const float normal = loud(8., "play");
    ui.reel_wind_ = 1;
    const float fwd = loud(5., "forward");
    ui.reel_wind_ = -1;
    const float rew = loud(5., "rewind");
    ui.reel_wind_ = 0, ui.reel_grabbed_ = true;
    const float held = loud(3., "held");
    ui.reel_grabbed_ = false;
    const float again = loud(5., "play");
    ok(fwd < normal * 1.26f && rew < normal * 1.26f && again < normal * 1.26f, "winding is no louder than playing (within 2 dB)");
    ok(held == 0.f, "held is silent");
    printf("%d problems\n", bad);
    return bad != 0;
}
