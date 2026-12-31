// Direct Record on Grains' and SMPVO's Capture pages, driven by its real
// buttons with a stand-in for the audio side: start, stop, full, page left,
// B1 while recording, loads arriving meanwhile. capture <out_dir>
#define private public
#define main render_main
#include "render.cpp"
#undef main
#undef private

static int  bad = 0;
static void Check(bool ok, const char* what)
{
    printf("%s   %s\n", ok ? "ok  " : "FAIL", what);
    bad += !ok;
}

static float n_in; // each sample its own value, so the length can be read back
static void Audio(const UiControlEvents&)
{
    auto run = [](volatile bool& on, volatile size_t& pos, float* l, float* r, size_t cap) {
        for(int i = 0; on && i < 480; i++)
        {
            if(pos >= cap)
            {
                on = false;
                break;
            }
            l[pos] = r[pos] = n_in;
            pos = pos + 1;
        }
    };
    run(g_granular_capturing, g_granular_capture_write_pos, g_granular_capture_l, g_granular_capture_r,
        kGranularCaptureSamples);
    run(g_sample_synth_capturing, g_sample_synth_capture_write_pos, g_sample_synth_capture_l,
        g_sample_synth_capture_r, kSampleSynthCaptureSamples);
}

static void Turn(int d)
{
    UiControlEvents ev;
    ev.encoder_delta = d;
    Step(ev);
    Step();
}

static void Shot(const std::string& f)
{
    System::now_ms += 40;
    ui.Update(UiControlEvents());
    Save(f);
}

// A tap, then through the count-in.
static void Record()
{
    Hold("b2", 60);
    for(int i = 0; i < 300; i++)
        Step();
}

static void Page(bool gr)
{
    ui.screen_ = gr ? Ui::Screen::Granular : Ui::Screen::SampleSynth;
    if(gr)
        ui.granular_param_page_ = Ui::GranularParamPage::Capture;
    else
    {
        ui.sample_synth_mode_       = Ui::SampleSynthMode::Voice;
        ui.sample_synth_param_page_ = Ui::SampleSynthParamPage::Capture;
    }
    Rest();
}

int main(int argc, char** argv)
{
    const std::string out = argc > 1 ? argv[1] : ".";
    Init();
    after_step = &Audio;
    Rest(); Hold("enc", 60); Rest(); // past the splash
    for(int g = 3; g >= 0; g--)
    {
        release_late = g < 2;
        const bool       gr  = g & 1;
        volatile bool&   on  = gr ? g_granular_capturing : g_sample_synth_capturing;
        volatile size_t& pos = gr ? g_granular_capture_write_pos : g_sample_synth_capture_write_pos;
        bool&            was = gr ? ui.granular_was_capturing_ : ui.sample_synth_was_capturing_;
        int&             src = gr ? ui.granular_capture_source_ : ui.sample_synth_capture_source_;
        size_t&          len = gr ? ui.granular_capture_full_len_ : ui.sample_synth_capture_full_len_;
        const size_t     cap = gr ? kGranularCaptureSamples : kSampleSynthCaptureSamples;
        const std::string n  = gr ? "grains" : "smpvo";
        printf("%s, release %s\n", n.c_str(), release_late ? "late" : "at once");
        layers[0].Clear();
        n_in = 0.3f;
        Page(gr);
        Shot(out + "/" + n + "-idle.pbm");
        Hold("b2", 60);
        const char* shot[3] = {"-3.pbm", "-2.pbm", "-1.pbm"};
        const uint32_t t0 = ui.direct_count_ms_; // the press itself
        for(int k = 0; k < 3; k++)
        {
            for(int i = 0; i < 40; i++) Step();
            Shot(out + "/" + n + shot[k]);
            if(k == 0) { Hold("b1", 60); Rest(); Check(ui.direct_counting_ && src == -1, "B1 does nothing in the count"); }
            Check(!on && ui.direct_counting_, "counting, not recording");
            while(System::now_ms < t0 + 1000u * (k + 1) - 60) Step();
        }
        while(!on && System::now_ms < t0 + 4000) Step();
        printf("     starts %u ms after the press\n", (unsigned)(System::now_ms - t0));
        Check(System::now_ms - t0 == 3000 && !ui.direct_counting_ && pos == 480, "recording at 3 s, from the start");
        for(int i = 0; i < 200; i++) Step();
        Check(on && was, "a tap starts it, and it carries on let go");
        Shot(out + "/" + n + "-rec.pbm");
        Hold("b1", 60); Rest();
        Check(on && src == -1, "B1 leaves the source alone");
        Hold("b1", 1000); Rest();
        Check(on && src == -1, "nor does holding it");
        const size_t before = pos;
        Hold("b2", 1200); Rest();
        Check(!on && !was && len == pos && pos >= before && pos < before + 1000, "the next press stops it at once, held or not");
        for(int i = 0; i < 400; i++) Step();
        Check(!on && !ui.direct_counting_, "and letting go doesn't count in again");
        Shot(out + "/" + n + "-done.pbm");

        // A bouncing contact: Pressed() drops out for a moment, no release.
        Control("b2").pressed = true; Control("b2").down_ms = System::now_ms;
        Step(); Step();
        Control("b2").pressed = false; Step();
        Control("b2").pressed = true; Step(); Step();
        Check(ui.direct_counting_, "a bounce isn't a second press");
        Release("b2", 60); Rest();
        Check(ui.direct_counting_, "nor is letting go after it");
        Hold("b2", 60); Rest();
        Check(!on && !ui.direct_counting_, "called off");

        const size_t kept = len;
        Hold("b2", 60); Rest();
        Hold("b2", 60);
        for(int i = 0; i < 400; i++) Step();
        Check(!on && !ui.direct_counting_ && len == kept, "a press in the count calls it off, the old recording stays");
        Hold("b2", 60); Rest(); Turn(1);
        Page(gr);
        for(int i = 0; i < 400; i++) Step();
        Check(!on && !ui.direct_counting_ && len == kept, "leaving in the count calls it off");

        Control("b2").pressed = true; Control("b2").down_ms = System::now_ms;
        for(size_t i = 0; i < cap / 480 + 600; i++) Step();
        Check(!on && !was && len == cap && pos == cap, "full: stops itself, and a held button doesn't start another");
        Release("b2", 9999); Rest();
        Check(!on && len == cap, "nor does letting go");

        UiControlEvents quick; quick.btn2_released = true; quick.btn2_held_ms = 20;
        Step(quick);
        for(int i = 0; i < 350; i++) Step();
        Check(on, "a tap seen only as its release starts it");
        Step(quick); Rest();
        Check(!on && len == pos && len < cap, "and stops it");

        Record();
        for(int i = 0; i < 100; i++) Step();
        Turn(1); Rest();
        Check(!on && !was && len == pos && len > 40000, "turning to another page keeps it");
        Page(gr);
        Record();
        for(int i = 0; i < 100; i++) Step();
        Hold("enc", 60); Rest();
        Check(!on && !was && len == pos && len > 40000, "clicking out keeps it");

        Page(gr);
        ui.Preview(0, 60, 0);
        Record(); Check(on, "recording again");
        if(gr)
        {
            ui.LoadGranularLibrary(PerformanceStore::kGranularStarterFolder, "Guitar Loop.DAT");
            const size_t lib = len;
            Rest();
            Check(!on && !was && len == lib, "a Grains load drops it, the loaded length stays");
            Page(gr); Record();
            ui.TriggerNewGranularPreset(); Rest();
            Check(!on && !was && len == 0, "New drops it");
            Page(gr); Record();
        }
        ui.TriggerLoad(1); Rest();
        Check(!on && !was, "a Performance load drops it");
        Page(gr); Hold("b2", 60); Rest();
        ui.TriggerLoad(1);
        for(int i = 0; i < 400; i++) Step();
        Check(!on && !was && !ui.direct_counting_, "and a count-in");

        Page(gr);
        src = -2; Rest();
        Record();
        Check(!on && !was, "Import: a tap doesn't record");
        src = 0;
        layers[0].Clear();
        Hold("b2", 1000); Rest();
        Check(!on && !was, "Layer: a hold copies, doesn't record");
        src = -1;
    }
    printf("%d problems\n", bad);
    return bad != 0;
}
