// Chord mode: the chords themselves, played live, from a track, drawn and
// printed -- and nothing left sounding, whatever's pressed or changed.
#include "harness.h"
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
using A = Arpeggiator;
static int fails = 0;
#define CHECK(c, ...) do { if(!(c)) { fails++; if(fails < 30) { printf("   FAIL %s:%d ", #c, __LINE__); printf(__VA_ARGS__); printf("\n"); } } } while(0)
static std::set<int> On(int e) { std::set<int> r; for(int n = 0; n < 128; n++) if(S->sounding[e][n]) r.insert(n); return r; }
static std::string Str(const std::set<int>& s) { std::string r; for(int n : s) r += std::to_string(n) + " "; return r; }
static A::Settings Chord() { A::Settings s; s.on = true; s.mode = A::kChord; return s; }
static uint16_t K(std::initializer_list<int> l) { uint16_t k = 0; for(int i : l) k |= 1u << i; return k; }

static void Tables()
{
    A::Settings s = Chord();
    struct { int note; uint16_t keys; std::vector<int> want; const char* name; } t[] = {
        {60, 0, {60, 64, 67}, "C"}, {62, 0, {62, 65, 69}, "Dm"}, {71, 0, {71, 74, 77}, "Bdim"},
        {67, K({2}), {67, 71, 74, 77}, "G7"}, {60, K({2}), {60, 64, 67, 71}, "Cmaj7"}, // Auto 7: the scale's
        {60, K({6, 2}), {60, 64, 67, 70}, "C7"}, {62, K({3, 2}), {62, 65, 69, 72}, "Dm7"},
        {62, K({6}), {62, 66, 69}, "D"}, {60, K({8}), {60, 65, 67}, "Csus4"}, {60, K({1, 0}), {60, 63, 66, 69}, "Cdim7"},
        {60, K({1, 2}), {60, 63, 66, 70}, "Cm7b5"}, {60, K({6, 4, 5}), {60, 64, 67, 71, 74}, "Cmaj9"},
        {60, K({3, 2, 5}), {60, 63, 67, 70, 74}, "Cm9"}, {61, K({6}), {61, 65, 68}, "C#"},
        {60, K({7, 9, 10, 11}), {60, 64, 67}, "C"}, // keys that do nothing
    };
    for(auto& c : t)
    {
        int out[A::kMaxChordNotes]; char nm[24];
        const A::ChordKind k = A::KindFor(s, c.keys);
        const int n = A::ChordNotes(s, c.note, k, out);
        A::ChordText(s, c.note, k, 0, nm, sizeof nm);
        CHECK(std::vector<int>(out, out + n) == c.want, "%d %x", c.note, c.keys);
        CHECK(!strcmp(nm, c.name), "%s for %s", nm, c.name);
    }
    int out[A::kMaxChordNotes]; bool bass;
    s.voicing = 1; int n = A::ChordNotes(s, 60, A::KindFor(s, 0), out);
    CHECK((std::vector<int>(out, out + n) == std::vector<int>{64, 67, 72}), "voicing +1");
    s.voicing = -1; n = A::ChordNotes(s, 60, A::KindFor(s, 0), out);
    CHECK((std::vector<int>(out, out + n) == std::vector<int>{55, 60, 64}), "voicing -1");
    s.voicing = 0; s.bass = 1; n = A::ChordNotes(s, 60, A::KindFor(s, 0), out, &bass);
    CHECK((std::vector<int>(out, out + n) == std::vector<int>{48, 60, 64, 67}) && bass, "bass");
    // Every key, scale, note, set of type keys, voicing and bass: 3..8
    // different notes on the keyboard, named within the page's space.
    for(int sc = 0; sc < A::kNumScales; sc++) for(int key = 0; key < 12; key++) for(int note = 60; note < 128; note += 1)
    for(int keys = 0; keys < 512; keys += 1 + rand() % 40)
    {
        s.scale = sc; s.key = key; s.voicing = rand() % 13 - 6; s.bass = rand() % 3;
        const A::ChordKind k = A::KindFor(s, keys);
        n = A::ChordNotes(s, note, k, out);
        CHECK(n >= 2 && n <= A::kMaxChordNotes, "%d notes", n);
        for(int i = 0; i < n; i++) { CHECK(out[i] >= 0 && out[i] < 128, "%d", out[i]); for(int j = 0; j < i; j++) CHECK(out[i] != out[j], "double"); }
        char nm[64]; A::ChordText(s, note, k, 0, nm, sizeof nm); CHECK(strlen(nm) < 17, "%s", nm);
    }
    for(int i = 0; i < A::kNumPicks; i++)
        for(int j = 0; j < i; j++) CHECK(A::PickKeys(i) != A::PickKeys(j), "picks %d %d", i, j);
}

static void Live()
{
    const int e = 4;
    Init(120, 1); SetLooper(false); S->arp.Get(e) = Chord(); Run(0.05);
    LiveKeyOn(e, e, 60, 100); Run(0.002);
    CHECK((On(e) == std::set<int>{60, 64, 67}), "at once: %s", Str(On(e)).c_str());
    LiveKeyOn(e, e, 51, 100); Run(0.002);             // Min under it
    CHECK((On(e) == std::set<int>{60, 63, 67}), "to minor: %s", Str(On(e)).c_str());
    size_t before = S->log.size();
    LiveKeyOn(e, e, 50, 100); Run(0.002);             // and a 7: one note more, the rest left be
    CHECK((On(e) == std::set<int>{60, 63, 67, 70}) && S->log.size() == before + 1, "to m7");
    LiveKeyOff(e, e, 51); LiveKeyOff(e, e, 50); Run(0.05);
    CHECK((On(e) == std::set<int>{60, 63, 67, 70}), "types let go");
    LiveKeyOn(e, e, 62, 100); Run(0.002); LiveKeyOff(e, e, 60); Run(0.01); // legato
    CHECK((On(e) == std::set<int>{62, 65, 69}), "legato: %s", Str(On(e)).c_str());
    LiveKeyOn(e, e, 36, 100); Run(0.002);             // a single note below
    CHECK((On(e) == std::set<int>{36, 62, 65, 69}), "single");
    S->arp.Get(e).voicing = 1; Run(0.002);
    CHECK((On(e) == std::set<int>{36, 65, 69, 74}), "voicing heard: %s", Str(On(e)).c_str());
    LiveKeyOff(e, e, 62); Run(0.002); CHECK((On(e) == std::set<int>{36}), "chord off");
    LiveKeyOff(e, e, 36); Run(0.002); CHECK(On(e).empty(), "all off");
    // The pedal.
    S->arp.Get(e).voicing = 0; S->arp.SetPedal(e, true);
    LiveKeyOn(e, e, 60, 100); LiveKeyOn(e, e, 40, 90); Run(0.01); LiveKeyOff(e, e, 60); LiveKeyOff(e, e, 40); Run(0.1);
    CHECK((On(e) == std::set<int>{40, 60, 64, 67}), "pedal holds");
    LiveKeyOn(e, e, 65, 100); Run(0.01); CHECK((On(e) == std::set<int>{40, 65, 69, 72}), "next under the pedal");
    S->arp.SetPedal(e, false); Run(0.01); CHECK((On(e) == std::set<int>{65, 69, 72}), "pedal up, key down");
    LiveKeyOff(e, e, 65); Run(0.01); CHECK(On(e).empty(), "off");
    // Strum: a note every 30 ms, either way; let go part way ends it.
    S->arp.Get(e).strum_ms = 30; S->log.clear();
    const double t0 = S->sample; LiveKeyOn(e, e, 60, 100); Run(0.2);
    CHECK(S->log.size() == 3, "%zu", S->log.size());
    for(size_t i = 0; i < 3 && i < S->log.size(); i++)
    { const double ms = (S->log[i].sample - t0) / 48.0; CHECK(fabs(ms - 30.0 * i) < 2, "strum %f", ms); }
    LiveKeyOff(e, e, 60); S->arp.Get(e).strum_dir = 1; S->log.clear(); LiveKeyOn(e, e, 60, 100); Run(0.045); LiveKeyOff(e, e, 60); Run(0.3);
    CHECK(S->log.size() == 4 && S->log[0].note == 67 && S->log[1].note == 64, "down, cut short: %zu", S->log.size());
    CHECK(On(e).empty(), "strum off");
    // Switched off, or to an arp, under a held chord.
    LiveKeyOn(e, e, 60, 100); Run(0.2); S->arp.Get(e).on = false; Run(0.01); CHECK(On(e).empty(), "arp off"); LiveKeyOff(e, e, 60);
    S->arp.Get(e).on = true; LiveKeyOn(e, e, 60, 100); LiveKeyOn(e, e, 40, 100); Run(0.2);
    S->arp.Get(e).mode = A::kGenerator; S->arp.Get(e).latch = false; Run(0.01); LiveKeyOff(e, e, 60); LiveKeyOff(e, e, 40); Run(1); CHECK(On(e).empty(), "mode changed");
}

struct Nt { uint32_t tick, len; int note; };
static void Put(int t, const std::vector<Nt>& v, uint32_t len)
{
    for(auto& n : v) { S->seq.RequestAddNote(t, n.tick, n.note, 100, n.len, len); Run(0.002); }
}
static void Track()
{
    // Types and roots on one tick, the roots written first, transposed:
    // the chords move whole, the type keys keep their meaning.
    for(int tp : {0, 2, -5, 12, -12})
    {
        Init(120, 1); const int t = 1, e = 4; const uint32_t L = 384;
        S->seq.SetEngine(t, e); S->arp.PatternSettings(t, 0) = Chord();
        Put(t, {{0, 180, 62}, {0, 24, 51}, {0, 24, 50}, {192, 180, 67}, {192, 24, 54}, {192, 24, 50}, {96, 48, 40}}, L);
        S->seq.SetTranspose(t, 0, tp); S->seq.RequestPlay(t, true); Run(4.05);
        while(S->g_seq_tick < 30 || S->g_seq_tick > 60) Run(0.005);
        std::set<int> dm7, g7; for(int n : {62, 65, 69, 72}) dm7.insert(n + tp); for(int n : {67, 71, 74, 77}) g7.insert(n + tp);
        CHECK(On(e) == dm7, "Dm7 %+d: %s", tp, Str(On(e)).c_str());
        while(S->g_seq_tick < 100 || S->g_seq_tick > 130) Run(0.005);
        dm7.insert(40 + tp); CHECK(On(e) == dm7, "and a low note: %s", Str(On(e)).c_str());
        while(S->g_seq_tick < 220 || S->g_seq_tick > 300) Run(0.005);
        CHECK(On(e) == g7, "G7 %+d: %s", tp, Str(On(e)).c_str());
        S->seq.RequestPlay(t, false); Run(0.05); CHECK(On(e).empty(), "paused");
    }
}

// Render() (the grid's ghosts, and Print) against what the track plays.
static void Rendered()
{
    int total = 0, off = 0;
    for(int seed = 0; seed < 300; seed++)
    {
        srand(900 + seed); const float bpm = 70 + rand() % 120; Init(bpm, 1); const int t = 0, e = 4; const uint32_t L = 384;
        A::Settings s = Chord(); s.key = rand() % 12; s.scale = rand() % 8; s.voicing = rand() % 9 - 4; s.bass = rand() % 3;
        s.chord_type = rand() % 5; s.chord_extra = rand() % 5; s.strum_ms = 5 * (rand() % 10); s.loose = rand() % 101; s.strum_dir = rand() % 3;
        S->seq.SetEngine(t, e); S->arp.PatternSettings(t, 0) = s;
        std::vector<Nt> v; for(int b = 0; b < 4; b++) { v.push_back({(uint32_t)b * 96, 60, 60 + rand() % 24}); for(int k = 0; k < rand() % 3; k++) v.push_back({(uint32_t)b * 96, 24, 48 + rand() % 12}); }
        std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return std::pair(a.tick, a.note) < std::pair(b.tick, b.note); });
        v.erase(std::unique(v.begin(), v.end(), [](auto& a, auto& b) { return a.tick == b.tick && a.note == b.note; }), v.end());
        Put(t, v, L); const int tp = rand() % 13 - 6; S->seq.SetTranspose(t, 0, tp); S->seq.RequestPlay(t, true); Run(2.0 * 240 / bpm);
        static MidiSequencer::Event play[1536], scratch[1024]; static int16_t pt[1024]; static int32_t sh[1024];
        static A::KeyEvent keys[1536]; static A::RenderedNote out[512]; static A r;
        const int n = S->seq.BuildPlayCopy(t, L, play, 1536, scratch, pt, sh);
        for(int i = 0; i < n; i++) keys[i] = {play[i].tick, play[i].note, play[i].velocity};
        const int m = r.Render(s, keys, n, L, out, 512, 60000.f / (bpm * 96), tp);
        // One lap of the real thing (in one Run(): each new one starts
        // with an audio block, which would hurry the clock).
        S->log.clear(); const uint64_t lap = S->tick / L + 1;
        Run(2.2 * 240 / bpm);
        std::multiset<std::pair<int, int>> want, got;
        for(int i = 0; i < m; i++) want.insert({out[i].note, out[i].velocity});
        for(auto& l : S->log) if(l.vel && l.tick / L == lap) got.insert({l.note, l.vel});
        total++; if(want != got) off++;
        CHECK(want == got, "seed %d: %zu drawn, %zu heard", seed, want.size(), got.size());
        // Each drawn note's time against the strum's.
        for(int i = 0; i < m; i++) CHECK(out[i].tick < L && out[i].length > 0, "seed %d note %d", seed, i);
    }
    printf("   drawn = heard in %d of %d\n", total - off, total);
}

// Random keys, settings, patterns, pedals, switches: then everything let go.
static void Fuzz(int seed)
{
    srand(seed); Init(60 + rand() % 180, 1); std::vector<std::pair<int, int>> down; const uint32_t L = 384;
    for(int t = 0; t < 8; t++) { S->seq.SetEngine(t, rand() % 8); for(int p = 0; p < 3; p++) { S->arp.PatternSettings(t, p) = Chord(); } }
    for(int e = 0; e < 8; e++) S->arp.Get(e) = Chord();
    for(int t = 0; t < 4; t++) { std::vector<Nt> v; for(int i = 0; i < 14; i++) v.push_back({(uint32_t)(rand() % 16) * 24, (uint32_t)(12 + rand() % 200), 36 + rand() % 50}); Put(t, v, L); S->seq.RequestPlay(t, true); }
    for(int i = 0; i < 4000; i++)
    {
        const int a = rand() % A::kInstances, r = rand() % 100;
        const int arp = a, e = arp < 8 ? arp : S->seq.GetEngine(arp - 8);
        A::Settings& s = arp < 8 ? S->arp.Get(arp) : S->arp.PatternSettings(arp - 8, rand() % 3);
        if(r < 40) { const int n = 40 + rand() % 50; LiveKeyOn(arp, e, n, 1 + rand() % 127); down.push_back({arp * 1000 + e, n}); }
        else if(r < 75 && !down.empty()) { const size_t k = rand() % down.size(); LiveKeyOff(down[k].first / 1000, down[k].first % 1000, down[k].second); down.erase(down.begin() + k); }
        else if(r < 80) { s.voicing = rand() % 13 - 6; s.bass = rand() % 3; }
        else if(r < 84) { s.strum_ms = rand() % 121; s.loose = rand() % 101; s.strum_dir = rand() % 3; s.chord_type = rand() % 5; s.chord_extra = rand() % 5; }
        else if(r < 86) s.mode = rand() % 3;
        else if(r < 88) s.on = rand() % 4;
        else if(r < 91) S->arp.SetPedal(arp, rand() % 2);
        else if(r < 93) S->seq.RequestPattern(rand() % 4, rand() % 3);
        else if(r < 95) S->seq.SetTranspose(rand() % 4, rand() % 3, rand() % 25 - 12);
        else if(r < 96) S->seq.RequestPlay(rand() % 4, rand() % 2);
        else if(r < 97) S->seq.SetEngine(rand() % 4, rand() % 8);
        Run((rand() % 20) * 0.001);
    }
    for(auto& d : down) LiveKeyOff(d.first / 1000, d.first % 1000, d.second);
    for(int t = 0; t < 8; t++) S->seq.RequestPlay(t, false);
    for(int a = 0; a < A::kInstances; a++) S->arp.SetPedal(a, false);
    for(int e = 0; e < 8; e++) S->arp.Get(e).latch = false; // (a latched arp plays on)
    for(int e = 0; e < 8; e++) if(S->arp.Get(e).mode != A::kChord) S->arp.Get(e).on = false;
    for(int t = 0; t < 8; t++) for(int p = 0; p < 3; p++) if(S->arp.PatternSettings(t, p).mode != A::kChord) S->arp.PatternSettings(t, p).on = false;
    Run(1.0);
    for(int s = 0; s < 16; s++) for(int e = 0; e < 8; e++) for(int n = 0; n < 128; n++)
        CHECK(S->src_sounding[s][e][n] == 0, "seed %d: arp %d engine %d note %d x%d", seed, s, e, n, S->src_sounding[s][e][n]);
}
static void Saved()
{
    static A a, b; static A::SaveEntry x[A::kSaveEntries], y[A::kSaveEntries];
    A::Settings s = Chord(); s.chord_type = 4; s.chord_extra = 3; s.voicing = -5; s.bass = 2; s.strum_ms = 95; s.loose = 77; s.strum_dir = 2;
    a.Get(7) = s; a.PatternSettings(3, 5) = s; a.Save(x); b.Load(x, A::kSaveEntries); b.Save(y);
    CHECK(!memcmp(x, y, sizeof x), "round trip"); const A::Settings& g = b.PeekPattern(3, 5);
    CHECK(g.voicing == -5 && g.loose == 77 && g.strum_ms == 95 && g.mode == A::kChord, "values");
    memset(x, 0, sizeof x); b.Load(x, A::kSaveEntries); CHECK(b.Get(0).voicing == 0 && b.Get(0).strum_ms == 0, "an older file");
}
int main()
{
    Tables(); Live(); Track(); Rendered(); Saved();
    for(int i = 1; i <= 25; i++) Fuzz(i);
    printf("%s: %d failures\n", fails ? "FAILED" : "ok", fails);
    return fails != 0;
}
