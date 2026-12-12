// The file audit: the firmware's own saving and loading (the Ui's, the
// same calls its buttons make), checked against what lands on the card.
//
//   round trip   save, load that save, save again: the two files must be
//                byte for byte the same, or loading lost or changed
//                something (the first differing offset is shown)
//   lists        each folder's list (as Global:Perf and Global:Snap show
//                it) against the files actually there
//   banks        saving on past a full bank of 32 opens the next
//   duplicate/delete   a copy is the same bytes, a delete is gone from
//                the card and from the list
//
// Between rounds the Ui is walked at random (as the screen audit does) so
// each round saves a different state.
//
//   files <rounds> <seed>
//
// The card is $PZD_HOST_SD: give it a copy. Prints each problem and a
// summary; exit status 1 if there were any.
#define private public
#define main render_main
#include "render.cpp"
#undef main
#undef private

#include <cstddef>
#include <dirent.h>
#include <sys/stat.h>
#include <map>
#include <set>
#include <vector>

namespace
{
std::string g_root;
int         g_problems = 0, g_checks = 0;

void Problem(const std::string& s)
{
    g_problems++;
    printf("PROBLEM: %s\n", s.c_str());
}

std::string Read(const std::string& path)
{
    std::string s;
    FILE*       f = fopen(path.c_str(), "rb");
    if(!f)
        return s;
    char buf[65536];
    size_t n;
    while((n = fread(buf, 1, sizeof(buf), f)) > 0)
        s.append(buf, n);
    fclose(f);
    return s;
}

// Every file under the card, path (from the card's root) -> size and mtime.
void Scan(const std::string& rel, std::map<std::string, std::pair<long, long>>& out)
{
    DIR* d = opendir((g_root + "/" + rel).c_str());
    if(!d)
        return;
    while(dirent* e = readdir(d))
    {
        if(e->d_name[0] == '.')
            continue;
        const std::string r = rel.empty() ? e->d_name : rel + "/" + e->d_name;
        struct stat       st;
        if(stat((g_root + "/" + r).c_str(), &st) != 0)
            continue;
        if(S_ISDIR(st.st_mode))
            Scan(r, out);
        else
            out[r] = {(long)st.st_size, (long)st.st_mtimespec.tv_nsec + (long)st.st_mtime * 1000000000L};
    }
    closedir(d);
}
std::map<std::string, std::pair<long, long>> Card()
{
    std::map<std::string, std::pair<long, long>> m;
    Scan("", m);
    return m;
}
// Files new since `before` (or rewritten: a save over its own slot).
std::vector<std::string> NewFiles(const std::map<std::string, std::pair<long, long>>& before)
{
    std::vector<std::string> v;
    for(auto& kv : Card())
    {
        auto it = before.find(kv.first);
        if(it == before.end() || it->second != kv.second)
            v.push_back(kv.first);
    }
    return v;
}

// A snapshot's (alone, or inside a Performance) sampler presets carry
// their structs' padding as it was in memory -- read in from whatever file
// they last came from -- which loading ignores: blanked before comparing.
// The gaps are worked out from the structs, so nothing else is hidden.
void BlankPadding(std::string& f)
{
    using V = PerformanceStore::SampleSynthVoiceUserPreset;
    using D = PerformanceStore::SampleSynthDrumUserPreset;
    const size_t v0 = offsetof(V, mono) + 1, v1 = offsetof(V, gain01);
    const size_t d0 = offsetof(D, break_tune_semis) + 1, d1 = offsetof(D, gain01);
    using P = SampleSynth::SampleSynthPresetData; // its own tail after mono_choke
    const size_t p0 = offsetof(P, mono_choke) + 1, p1 = sizeof(P);
    for(size_t at = f.find("SNAP"); at != std::string::npos; at = f.find("SNAP", at + 4))
    {
        uint32_t ver, n;
        if(at + 16 > f.size())
            break;
        memcpy(&ver, &f[at + 4], 4);
        memcpy(&n, &f[at + 8], 4);
        if(ver != 1 || n < 6 || n > 32)
            continue;
        size_t p = at + 16;
        for(uint32_t i = 0; i < n && p + 4 <= f.size(); i++)
        {
            uint32_t size;
            memcpy(&size, &f[p], 4);
            p += 4;
            if(p + size > f.size())
                break;
            const size_t params = i == 4 ? offsetof(V, params) : offsetof(D, params);
            if((i == 4 || i == 5) && size >= params + p1)
                for(size_t k = p0; k < p1; k++)
                    f[p + params + k] = 0;
            if(i == 4 && size >= v1)
                for(size_t k = v0; k < v1; k++)
                    f[p + k] = 0;
            if(i == 5 && size >= d1)
                for(size_t k = d0; k < d1; k++)
                    f[p + k] = 0;
            p += size;
        }
        break;
    }
}

// A Performance's chained tracks start over from the chain's first pattern
// when it loads (MidiSequencer::StartChain(), as the sequencer starts over):
// the track's own pattern and that pattern's length, quantise and swing
// set to that, in both
// files before they're compared.
void ChainsFromTop(std::string& f)
{
    const size_t seq = f.find("SEQ2"), chn = f.find("CHN1");
    if(seq == std::string::npos || chn == std::string::npos || chn + 16 > f.size())
        return;
    uint32_t count, size, tracks;
    memcpy(&count, &f[chn + 8], 4);
    memcpy(&size, &f[chn + 12], 4);
    memcpy(&tracks, &f[seq + 8], 4);
    size_t p = seq + 16;
    for(uint32_t t = 0; t < tracks && p + 12 <= f.size(); t++)
    {
        const size_t head = p;
        const int    pats = (uint8_t)f[head + 6] ? (uint8_t)f[head + 6] : 8;
        p += 12;
        std::vector<size_t> pat_at;
        for(int k = 0; k < pats && p + 12 <= f.size(); k++)
        {
            pat_at.push_back(p);
            int32_t n;
            memcpy(&n, &f[p + 8], 4);
            p += 12 + 8 * (size_t)n;
        }
        const size_t rec = chn + 16 + t * size;
        if(t >= count || rec + size > f.size())
            continue;
        const uint8_t len   = (uint8_t)f[rec];
        const int8_t  first = (int8_t)f[rec + 1];
        if(len >= 2 && first >= 0 && first < (int)pat_at.size())
        {
            f[head + 5] = (char)first;
            for(int k = 1; k <= 3; k++) // length, quantise, swing: that pattern's
                f[head + k] = f[pat_at[first] + k];
        }
    }
}

std::string FirstDiff(const std::string& a, const std::string& b)
{
    std::string out = "sizes " + std::to_string(a.size()) + "/" + std::to_string(b.size()) + ", differing bytes:";
    int         shown = 0, n = 0;
    for(size_t k = 0; k < std::min(a.size(), b.size()); k++)
        if(a[k] != b[k])
        {
            if(shown++ < 12)
            {
                char s[40];
                snprintf(s, sizeof(s), " @%zu %02x->%02x", k, (uint8_t)a[k], (uint8_t)b[k]);
                out += s;
            }
            n++;
        }
    return out + " (" + std::to_string(n) + " in all)";
}

// Save, load, save again; the two saves compared. `save` makes a new save,
// `load` loads the one just made, `over` saves over it (so a new save's
// own numbering, as Dexed's names get, doesn't count as a difference).
template <typename Save, typename Load, typename Over>
void RoundTrip(const char* what, Save save, Load load, Over over)
{
    g_checks++;
    auto before = Card();
    save();
    auto a = NewFiles(before);
    if(a.size() != 1)
    {
        Problem(std::string(what) + ": a save made " + std::to_string(a.size()) + " new files ("
                + ui.sample_synth_voice_user_status_ + " | " + ui.sample_synth_drum_user_status_ + ")");
        return;
    }
    std::string first = Read(g_root + "/" + a[0]);
    BlankPadding(first);
    ChainsFromTop(first);
    load();
    before = Card();
    over(); // saved over the slot just loaded, as Save does
    auto b = NewFiles(before);
    if(b.size() != 1)
    {
        Problem(std::string(what) + ": the second save made " + std::to_string(b.size()) + " new files");
        return;
    }
    std::string second = Read(g_root + "/" + b[0]);
    BlankPadding(second);
    ChainsFromTop(second);
    if(first != second)
        Problem(std::string(what) + ": saved, loaded and saved again, " + a[0] + " vs " + b[0] + ": "
                + FirstDiff(first, second));
}

// A folder's list against the card: Performances (snaps false) or
// snapshots, each group's count and every slot's file.
void CheckLists(bool snaps)
{
    g_checks++;
    const char* root   = snaps ? "SNAPSHOTS" : "PERFORMANCES";
    const char* prefix = snaps ? "SNAP" : "PERF";
    int         groups[64], counts[64];
    const int   n = snaps ? PerformanceStore::ListSnapshotGroups(groups, counts, 64)
                          : PerformanceStore::ListSlotGroups(groups, counts, 64);
    std::map<int, int> listed;
    for(int i = 0; i < n; i++)
        listed[groups[i]] = counts[i];
    // What's there: loose PREFnnn.DAT ("Earlier"), BANKn/PREFnnn.DAT.
    std::map<int, int> there;
    for(auto& kv : Card())
    {
        const std::string& p = kv.first;
        if(p.rfind(std::string(root) + "/", 0) != 0)
            continue;
        const std::string rest = p.substr(strlen(root) + 1);
        int               bank = 0, num = 0;
        char              pre[8] = {};
        if(sscanf(rest.c_str(), "BANK%d/%4s%d.DAT", &bank, pre, &num) == 3 && strcmp(pre, prefix) == 0)
        {
            if(num >= 1 && num <= PerformanceStore::kBankSize)
                there[bank]++;
        }
        else if(sscanf(rest.c_str(), "%4s%d.DAT", pre, &num) == 2 && strcmp(pre, prefix) == 0
                && rest.find('/') == std::string::npos)
            there[PerformanceStore::kGroupEarlier]++;
        else if(!snaps && rest.rfind("DEMOS/", 0) == 0 && rest.size() > 10
                && rest.compare(rest.size() - 4, 4, ".DAT") == 0)
            there[PerformanceStore::kGroupDemos]++;
    }
    if(listed != there)
    {
        std::string s = std::string(root) + " lists";
        for(auto& kv : listed)
            s += " " + std::to_string(kv.first) + ":" + std::to_string(kv.second);
        s += " but the card has";
        for(auto& kv : there)
            s += " " + std::to_string(kv.first) + ":" + std::to_string(kv.second);
        Problem(s);
    }
}

// A Performance's file, as performance_store.cpp's SlotFilename() names it.
void SlotPath(int slot, char* out, size_t n)
{
    const int bank = slot / PerformanceStore::kBankRef;
    if(bank > 0)
        snprintf(out, n, "PERFORMANCES/BANK%d/PERF%03d.DAT", bank, slot % PerformanceStore::kBankRef);
    else
        snprintf(out, n, "PERFORMANCES/PERF%03d.DAT", slot);
}

void Walk(int actions)
{
    for(int i = 0; i < actions; i++)
    {
        const int r = rand() % 100;
        if(r < 50)
        {
            UiControlEvents ev;
            ev.encoder_delta = r < 30 ? 1 : -1;
            Step(ev);
            Step();
        }
        else if(r < 60)
        {
            Hold("enc", 60);
            Rest();
        }
        else if(r < 76)
        {
            Hold(r < 68 ? "b1" : "b2", 60);
            Rest();
        }
        else if(r < 80)
        {
            Hold(r < 78 ? "b1" : "b2", 900);
            Rest();
        }
        else
        {
            const int k = r < 90 ? 0 : 1;
            hw.knob[k]  = (float)(rand() % 1001) / 1000.f;
            for(int s = 0; s < 10; s++)
                Step();
        }
    }
    // Back to Home, so a walk doesn't leave a page mid-edit.
    Hold("enc", 700);
    Rest();
}
// Snapshots carry the global reverb and delay: a new one puts back what it
// saved; one from before (11 sections) leaves the current ones alone.
void CheckSnapshotFx()
{
    g_checks += 2;
    auto set_fx = [](float v) {
        ui.reverb_size01_ = ui.reverb_damping01_ = ui.reverb_predelay01_ = v;
        ui.delay_time01_ = ui.delay_feedback01_ = ui.delay_to_reverb01_ = v;
    };
    auto fx_is = [](float v) {
        return ui.reverb_size01_ == v && ui.reverb_damping01_ == v && ui.reverb_predelay01_ == v
               && ui.delay_time01_ == v && ui.delay_feedback01_ == v && ui.delay_to_reverb01_ == v;
    };
    set_fx(0.25f);
    auto before = Card();
    ui.TriggerSaveSnapshot(true);
    auto made = NewFiles(before);
    const int slot = ui.snap_loaded_slot_;
    set_fx(0.75f);
    ui.TriggerLoadSnapshot(slot);
    if(!fx_is(0.25f))
        Problem("Snapshot: the reverb and delay it saved didn't come back");
    // The same file as firmware before this wrote it: the last section gone.
    if(made.size() == 1)
    {
        std::string f = Read(g_root + "/" + made[0]);
        uint32_t    n;
        memcpy(&n, &f[8], 4);
        size_t p = 16;
        for(uint32_t i = 0; i + 1 < n; i++)
        {
            uint32_t size;
            memcpy(&size, &f[p], 4);
            p += 4 + size;
        }
        uint32_t last;
        memcpy(&last, &f[p], 4);
        std::string old = f.substr(0, p) + f.substr(p + 4 + last);
        n--;
        memcpy(&old[8], &n, 4);
        FILE* w = fopen((g_root + "/" + made[0]).c_str(), "wb");
        fwrite(old.data(), 1, old.size(), w);
        fclose(w);
        set_fx(0.5f);
        ui.TriggerLoadSnapshot(slot);
        if(!fx_is(0.5f))
            Problem("Snapshot from before: loading it changed the reverb or delay");
    }
}
} // namespace

int main(int argc, char** argv)
{
    if(argc < 3 || !getenv("PZD_HOST_SD"))
    {
        fprintf(stderr, "usage: PZD_HOST_SD=<card copy> files <rounds> <seed>\n");
        return 2;
    }
    g_root          = getenv("PZD_HOST_SD");
    const int rounds = atoi(argv[1]);
    srand((unsigned)atoi(argv[2]));
    Init();
    for(int round = 0; round < rounds; round++)
    {
        Walk(400);
        RoundTrip("Performance", [] { ui.TriggerSave(true); }, [] { ui.TriggerLoad(ui.loaded_slot_); },
                  [] { ui.TriggerSave(false); });
        RoundTrip("Snapshot", [] { ui.TriggerSaveSnapshot(true); },
                  [] { ui.TriggerLoadSnapshot(ui.snap_loaded_slot_); }, [] { ui.TriggerSaveSnapshot(false); });
        RoundTrip("Dexed preset", [] { ui.TriggerSaveDexedPreset(true); },
                  [] { ui.LoadDexedSlot(ui.dexed_loaded_preset_slot_); }, [] { ui.TriggerSaveDexedPreset(false); });
        for(int organ = 0; organ < 2; organ++)
        {
            ui.SelectEnsembleEngine(organ);
            RoundTrip(organ ? "Organ preset" : "Ensemble preset", [] { ui.TriggerSaveEnsemblePreset(true); },
                      [] { ui.LoadEnsembleSlot(ui.ensemble_loaded_preset_slot_); },
                      [] { ui.TriggerSaveEnsemblePreset(false); });
        }
        RoundTrip("Supersaw preset", [] { ui.TriggerSaveSupersawPreset(true); },
                  [] { ui.LoadSupersawSlot(ui.ssw_loaded_slot_); }, [] { ui.TriggerSaveSupersawPreset(false); });
        RoundTrip("Grains preset", [] { ui.TriggerSaveGranularPreset(true); },
                  [] { ui.LoadGranularUserSlot(ui.granular_loaded_preset_slot_); },
                  [] { ui.TriggerSaveGranularPreset(false); });
        // A sampler preset needs something loaded: a Sound, a Kit.
        ui.SelectSampleFace(Ui::SampleSynthMode::Voice);
        ui.LoadSampleSynthFileIntoEngine("SOUNDS1", round % 2 ? "Acid Bass C2.wav" : "Brass Hit C3.wav");
        RoundTrip("SMPVO user preset", [] { ui.TriggerSaveSampleSynthVoiceUserPreset(true); },
                  [] {
                      ui.RefreshSampleSynthVoiceUserSlots();
                      for(int i = 0; i < ui.sample_synth_voice_user_count_; i++)
                          if(ui.sample_synth_voice_user_numbers_[i] == ui.sample_synth_voice_user_loaded_slot_)
                              ui.sample_synth_voice_user_cursor_ = i;
                      ui.TriggerLoadSampleSynthVoiceUserPreset();
                  },
                  [] { ui.TriggerSaveSampleSynthVoiceUserPreset(false); });
        ui.SelectSampleFace(Ui::SampleSynthMode::Drum);
        ui.LoadSampleSynthKitByRef(round % 2 ? "KITS1/808 Boom" : "KITS1/909 Punch");
        RoundTrip("SMPDR user preset", [] { ui.TriggerSaveSampleSynthDrumUserPreset(true); },
                  [] {
                      ui.RefreshSampleSynthDrumUserSlots();
                      for(int i = 0; i < ui.sample_synth_drum_user_count_; i++)
                          if(ui.sample_synth_drum_user_numbers_[i] == ui.sample_synth_drum_user_loaded_slot_)
                              ui.sample_synth_drum_user_cursor_ = i;
                      ui.TriggerLoadSampleSynthDrumUserPreset();
                  },
                  [] { ui.TriggerSaveSampleSynthDrumUserPreset(false); });
        CheckLists(false);
        CheckLists(true);
        if(round % 4 == 0)
            CheckSnapshotFx();

        // Now and then: a duplicate (the same bytes) and a delete (gone).
        if(round % 3 == 2 && ui.loaded_slot_ > 0)
        {
            g_checks++;
            auto before = Card();
            int  copy   = -1;
            if(!PerformanceStore::DuplicateSlot(ui.loaded_slot_, &copy))
                Problem(std::string("Duplicate failed: ") + PerformanceStore::GetLastError());
            else
            {
                auto made = NewFiles(before);
                char from[96];
                SlotPath(ui.loaded_slot_, from, sizeof(from));
                if(made.size() != 1 || Read(g_root + "/" + made[0]) != Read(g_root + "/" + from))
                    Problem("Duplicate: the copy isn't the same bytes as " + std::string(from));
                char cp[96];
                SlotPath(copy, cp, sizeof(cp));
                int loaded = copy;
                if(!PerformanceStore::DeleteSlot(copy, &loaded))
                    Problem(std::string("Delete failed: ") + PerformanceStore::GetLastError());
                struct stat st;
                if(stat((g_root + "/" + cp).c_str(), &st) == 0)
                    Problem(std::string("Delete: ") + cp + " still on the card");
            }
            CheckLists(false);
        }
    }
    printf("%d rounds, %d checks, %d problems\n", rounds, g_checks, g_problems);
    return g_problems ? 1 : 0;
}
