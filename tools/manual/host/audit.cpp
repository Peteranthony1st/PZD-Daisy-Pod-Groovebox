// The screen audit: the firmware's own Ui, as the renderer runs it (this
// file includes render.cpp for its set-up and controls), driven around
// every page by a seeded random walk of what a player does, with every
// frame it draws checked as it's drawn:
//
//   off screen    text with pixels past an edge (the OLED drops them)
//   cut           6x8 text with characters left out for want of room
//   collides      text inked onto something already lit there: other
//                 text, a line, a box's edge, a knob row's circle or
//                 square, a graphic
//   overdrawn     text something drew over afterwards
//   erases        6x8 text whose own background box wipes out something
//
//   audit <steps> <seed> <out_dir>
//
// <out_dir>/report.tsv has one line per distinct problem (page, kind, the
// texts, how often), <out_dir>/pages.txt the pages reached, and a picture
// of each problem's first frame as <out_dir>/NNN.ppm (the offending
// pixels in red). The SD card is $PZD_HOST_SD, as for the renderer: give
// it a copy, as the walk saves, renames and deletes whatever it likes.
// The Ui's own state, to check it stays consistent (test code only).
#define private public
#define main render_main
#include "render.cpp"
#undef main
#undef private

#include <algorithm>
#include <array>
#include <map>
#include <set>
#include <vector>

int TomThumbDrawText_real(OneBitGraphicsDisplay*, int, int, const char*, bool);
int TomThumbDrawChar_real(OneBitGraphicsDisplay*, int, int, char, bool);
int TomThumbDrawTextVertical_real(OneBitGraphicsDisplay*, int, int, int, int, const char*, bool);

namespace
{
enum Owner : uint8_t
{
    kNone,
    kArt,  // pixels drawn directly (meters, waves, icons by hand)
    kLine,
    kBox,  // a rectangle's edge, or a filled rectangle
    kIcon, // a knob row's circle or square (a small arc or rectangle)
    kErase, // an area covered to draw over: a filled box of either colour,
            // or blanked pixels (a banner, a scrolling name's mask)
    kText,  // + element index
};
const char* OwnerName(int o)
{
    return o == kArt ? "graphic" : o == kLine ? "line" : o == kBox ? "box" : o == kIcon ? "knob icon" : "text";
}

struct Text
{
    std::string s;
    bool        small6x8 = false;
    bool        on       = true; // its ink's colour
    int         x0 = 999, y0 = 999, x1 = -1, y1 = -1;
    bool        off       = false;
    int         cut       = 0;
    std::vector<std::pair<int, int>> ink;
};

struct Problem
{
    std::string page, kind, what;
    int         count = 0, picture = -1;
};

struct Audit : DisplayProbe
{
    // This frame.
    std::vector<Text> texts;
    uint16_t          owner[64][128];
    uint8_t           shown[64][128];
    int               cur_text  = -1;
    int               shape     = kNone;
    int               depth     = 0;
    int               cur_owner = kArt;
    struct Found
    {
        std::string                      key; // kind \t what
        std::vector<std::pair<int, int>> pixels;
        int                              shape; // the shape that did it, or -1
    };
    std::vector<Found> found;

    // The whole walk.
    std::map<std::string, Problem> problems;
    std::map<std::string, int>     pages;
    std::string                    out;
    int                            pictures = 0;
    long                           frames   = 0;

    void FrameStart() override
    {
        texts.clear();
        found.clear();
        fills.clear();
        last_outline_id = -1;
        memset(owner, 0, sizeof(owner));
        memset(shown, 0, sizeof(shown));
        cur_text = -1;
        depth    = 0;
    }
    void Line(int, int, int, int, bool on) override { Shape(kLine, on); }
    // Filled boxes this frame: a pop-up's frame drawn round one, before or
    // after it, is part of the pop-up.
    std::vector<std::array<int, 4>> fills;
    std::array<int, 4>              last_outline{-9, -9, -9, -9};
    int                             shape_id = 0, last_outline_id = -1;
    static bool Around(const std::array<int, 4>& a, const std::array<int, 4>& b)
    {
        return abs(a[0] - b[0]) <= 2 && abs(a[1] - b[1]) <= 2 && abs(a[2] - b[2]) <= 2 && abs(a[3] - b[3]) <= 2;
    }
    void Rect(int x1, int y1, int x2, int y2, bool fill, bool on) override
    {
        const std::array<int, 4> r{std::min(x1, x2), std::min(y1, y2), std::max(x1, x2), std::max(y1, y2)};
        bool                     frame = false;
        if(depth == 0 && fill)
        {
            fills.push_back(r);
            if(last_outline_id >= 0 && Around(r, last_outline))
                found.erase(std::remove_if(found.begin(), found.end(),
                                           [&](const Found& f) { return f.shape == last_outline_id; }),
                            found.end());
        }
        else
            for(auto& f : fills)
                frame = frame || Around(r, f);
        Shape(fill || frame ? kErase : r[2] - r[0] <= 6 && r[3] - r[1] <= 6 ? kIcon : kBox, on);
        if(depth == 1 && !fill)
            last_outline = r, last_outline_id = shape_id;
    }
    void Arc(int, int, int r, bool on) override { Shape(r <= 4 ? kIcon : kArt, on); }
    void Shape(int o, bool on)
    {
        if(depth++ == 0)
        {
            shape = on ? o : kErase;
            shape_id++;
        }
    }
    void ShapeEnd() override
    {
        if(depth > 0 && --depth == 0)
            shape = kNone;
    }
    void TextBegin(const char* s, int w, int, bool on) override
    {
        texts.push_back(Text());
        texts.back().s        = s;
        texts.back().small6x8 = w == 6;
        texts.back().on       = on;
        cur_text              = (int)texts.size() - 1;
    }
    void TextEnd(const char* s, int drawn) override
    {
        Text& t = texts[cur_text];
        t.cut   = (int)strlen(s) - drawn;
        cur_text = -1;
    }
    void Pixel(int x, int y, bool on) override
    {
        const bool inside = x < 128 && y < 64;
        if(cur_text >= 0)
        {
            Text&      t   = texts[cur_text];
            const bool ink = on == t.on; // 6x8 also paints its box, in the other colour
            if(!inside)
            {
                t.off = true;
                return;
            }
            const int  prev  = owner[y][x];
            const bool lit   = shown[y][x] != 0;
            const int  me    = kText + cur_text;
            if(ink)
            {
                t.x0 = std::min(t.x0, x), t.y0 = std::min(t.y0, y);
                t.x1 = std::max(t.x1, x), t.y1 = std::max(t.y1, y);
                t.ink.push_back({x, y});
                // Inked where something is already in the ink's colour.
                if(prev != kNone && prev != me && lit == on)
                    Report("collides with " + What(prev), t.s + Also(prev), x, y);
            }
            else if(prev != kNone && prev != me && lit && !on)
                Report("erases " + What(prev), t.s + Also(prev), x, y);
            owner[y][x] = ink ? me : kNone;
            shown[y][x] = on;
            return;
        }
        if(!inside)
            return;
        const int o = depth > 0 ? shape : kArt;
        // Anything landing on text's ink afterwards, in either colour (the
        // same colour runs into the letters, the other cuts them) -- but an
        // area blanked on purpose to draw over is a cover, not a clash.
        if(owner[y][x] >= kText && o != kErase)
            Report("overdrawn by " + std::string(OwnerName(o)), texts[owner[y][x] - kText].s, x, y);
        owner[y][x] = on ? o : kNone;
        shown[y][x] = on;
    }
    std::string What(int o) { return o >= kText ? "text" : OwnerName(o); }
    std::string Also(int o) { return o >= kText ? " | " + texts[o - kText].s : ""; }
    void        Report(const std::string& kind, const std::string& what, int x, int y)
    {
        const int by = cur_text < 0 && depth > 0 ? shape_id : -1;
        for(auto& f : found)
            if(f.key == kind + "\t" + what && f.shape == by)
            {
                f.pixels.push_back({x, y});
                return;
            }
        found.push_back({kind + "\t" + what, {{x, y}}, by});
    }
    std::string Page()
    {
        // The title: the first 6x8 text on the top row.
        for(auto& t : texts)
            if(t.small6x8 && t.y0 < 8)
                return t.s;
        return "(no title)";
    }
    void FrameEnd() override
    {
        frames++;
        for(auto& t : texts)
        {
            if(t.off)
                Report("off screen", t.s, std::max(0, std::min(127, t.x1)), std::max(0, std::min(63, t.y0)));
            if(t.cut > 0)
                Report("cut (" + std::to_string(t.cut) + " characters)", t.s, 127, std::max(0, t.y0));
        }
        const std::string page = Page();
        pages[page]++;
        for(auto& f : found)
        {
            const std::string key = page + "\t" + f.key;
            Problem&          p   = problems[key];
            if(p.count++ == 0)
            {
                p.page    = page;
                p.picture = pictures++;
                Picture(p.picture, f.pixels);
            }
        }
    }
    void Picture(int n, const std::vector<std::pair<int, int>>& marks)
    {
        char name[512];
        snprintf(name, sizeof(name), "%s/%03d.ppm", out.c_str(), n);
        FILE* f = fopen(name, "wb");
        if(!f)
            return;
        constexpr int kS = 4;
        fprintf(f, "P6\n%d %d\n255\n", 128 * kS, 64 * kS);
        std::set<int> red;
        for(auto& m : marks)
            red.insert(m.second * 128 + m.first);
        for(int y = 0; y < 64 * kS; y++)
            for(int x = 0; x < 128 * kS; x++)
            {
                const int  k  = (y / kS) * 128 + x / kS;
                const bool on = display.px[y / kS][x / kS];
                if(red.count(k))
                    fputc(255, f), fputc(40, f), fputc(40, f);
                else if(on)
                    fputc(235, f), fputc(242, f), fputc(255, f);
                else
                    fputc(0, f), fputc(0, f), fputc(0, f);
            }
        fclose(f);
    }
};
Audit g_audit;
} // namespace

// The Pod's text calls, each reported as one piece of text.
int TomThumbDrawText(OneBitGraphicsDisplay* d, int x, int y, const char* s, bool on)
{
    g_audit.TextBegin(s, 4, 6, on);
    const int r = TomThumbDrawText_real(d, x, y, s, on);
    g_audit.TextEnd(s, (int)strlen(s));
    return r;
}
int TomThumbDrawChar(OneBitGraphicsDisplay* d, int x, int y, char c, bool on)
{
    const char s[2] = {c, 0};
    g_audit.TextBegin(s, 4, 6, on);
    const int r = TomThumbDrawChar_real(d, x, y, c, on);
    g_audit.TextEnd(s, 1);
    return r;
}
int TomThumbDrawTextVertical(OneBitGraphicsDisplay* d, int bx, int yt, int yb, int sc, const char* s, bool on)
{
    // A window scrolled through on purpose: its own clipping, not checked.
    return TomThumbDrawTextVertical_real(d, bx, yt, yb, sc, s, on);
}

int main(int argc, char** argv)
{
    if(argc < 4)
    {
        fprintf(stderr, "usage: audit <steps> <seed> <out_dir>\n");
        return 2;
    }
    const long steps = atol(argv[1]);
    srand((unsigned)atoi(argv[2]));
    g_audit.out   = argv[3];
    display.probe = &g_audit;
    Init();
    // The last actions, to show how a broken state was reached.
    std::vector<std::string> log;
    bool                     told = false;
    const long trace_from = getenv("AUDIT_TRACE") ? atol(getenv("AUDIT_TRACE")) : -1;
    for(long i = 0; i < steps; i++)
    {
        if(i == trace_from)
            after_step = [](const UiControlEvents& ev) {
                printf("    step: screen %d home_slot %d seq_page %d enc_d %d click %d b1r %d b2r %d\n",
                       (int)ui.screen_, ui.home_slot_, ui.seq_page_, ev.encoder_delta, ev.encoder_click_fell,
                       ev.btn1_released, ev.btn2_released);
            };
        const int r = rand() % 100;
        log.push_back(std::to_string(r) + " -> ");
        if(r < 30)
        {
            UiControlEvents ev;
            ev.encoder_delta = 1;
            Step(ev);
            Step();
        }
        else if(r < 50)
        {
            UiControlEvents ev;
            ev.encoder_delta = -1;
            Step(ev);
            Step();
        }
        else if(r < 60)
        {
            Hold("enc", 60);
            Rest();
        }
        else if(r < 68)
        {
            Hold("b1", 60);
            Rest();
        }
        else if(r < 76)
        {
            Hold("b2", 60);
            Rest();
        }
        else if(r < 79)
        {
            Hold(r < 78 ? "b1" : "b2", 900);
            Rest();
        }
        else if(r < 80)
        {
            Hold("enc", 900);
            Rest();
        }
        else if(r < 95)
        {
            // A knob to somewhere: the ends as often as anywhere between.
            const int   k  = r < 88 ? 0 : 1;
            const int   w  = rand() % 4;
            const float to = w == 0 ? 0.f : w == 1 ? 1.f : (float)(rand() % 1000) / 1000.f;
            float       fr = hw.knob[k];
            for(int s = 1; s <= 10; s++)
            {
                hw.knob[k] = fr + (to - fr) * (float)s / 10.f;
                Step();
            }
        }
        else
            for(int t = 0; t < 400; t += 10)
                Step();
        log.back() += g_audit.Page();
        if(log.size() > 40)
            log.erase(log.begin());
        // A track's pages with no track chosen on Home.
        if(!told && ui.screen_ == Ui::Screen::SeqTrack && ui.HomeSeqTrack() < 0)
        {
            told = true;
            printf("track page with no track, step %ld (home_slot %d, arp_track %d):\n", i, ui.home_slot_,
                   ui.arp_track_);
            for(auto& l : log)
                printf("  %s\n", l.c_str());
        }
    }
    std::string rp = g_audit.out + "/report.tsv";
    FILE*       f  = fopen(rp.c_str(), "w");
    fprintf(f, "picture\tcount\tpage\tkind\twhat\n");
    for(auto& kv : g_audit.problems)
    {
        const size_t a = kv.first.find('\t'), b = kv.first.find('\t', a + 1);
        fprintf(f, "%03d\t%d\t%s\t%s\t%s\n", kv.second.picture, kv.second.count, kv.second.page.c_str(),
                kv.first.substr(a + 1, b - a - 1).c_str(), kv.first.substr(b + 1).c_str());
    }
    fclose(f);
    rp = g_audit.out + "/pages.txt";
    f  = fopen(rp.c_str(), "w");
    for(auto& kv : g_audit.pages)
        fprintf(f, "%8d  %s\n", kv.second, kv.first.c_str());
    fclose(f);
    printf("%ld steps, %ld frames, %zu pages, %zu problems\n", steps, g_audit.frames, g_audit.pages.size(),
           g_audit.problems.size());
    return 0;
}
