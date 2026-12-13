// The editor protocol's audit: the firmware's own editor.cpp (what the
// Chrome editor talks to over USB MIDI) sent a million random SysEx
// messages -- every command with random and out-of-range arguments (a
// track past 7, a setting past the count, a slot past any), unknown ones,
// short and long ones, the wrong ID -- with the Ui updated between, as the
// main loop does. Built with UBSan: an index out of range shows. At the
// end the editor must still answer hello and read a setting back.
//
//   editorfuzz <messages> <seed>
//
// The card is $PZD_HOST_SD (a copy: loads and the like touch it).
#define main render_main
#include "render.cpp"
#undef main
#include "editor.h"

#include <vector>

namespace
{
std::vector<std::vector<uint8_t>> g_out; // what the Pod sent, one message each
void Send(const uint8_t* b, size_t n)
{
    g_out.emplace_back(b, b + n);
    if(g_out.size() > 64)
        g_out.erase(g_out.begin());
}
size_t Room() { return 512; }
int    Bars() { return tempo.GetBars(); }
void   Preview(int, int, int) {}
void   Key(int, int, int, int) {}
void   Control(int, int, int, int) {}

const uint8_t kId[3]       = {0x7D, 0x50, 0x5A};
const uint8_t kCommands[] = {0x01, 0x03, 0x05, 0x07, 0x08, 0x10, 0x12, 0x14, 0x18, 0x19, 0x1A, 0x1B, 0x1C,
                             0x1D, 0x1E, 0x1F, 0x20, 0x22, 0x23, 0x24, 0x26, 0x28, 0x2A, 0x2C, 0x30, 0x32, 0x34,
                             0x40, 0x42, 0x44, 0x46, 0x38};
uint8_t        R7() { return (uint8_t)(rand() % 3 == 0 ? (rand() % 2 ? 0x7F : 0) : rand() % 128); }
} // namespace

int main(int argc, char** argv)
{
    const long messages = argc > 1 ? atol(argv[1]) : 1000000;
    srand((unsigned)(argc > 2 ? atoi(argv[2]) : 1));
    Init();
    Editor::Engines e{&granular, &dexed, &dexed_b, &ensemble, &organ, &supersaw, &sample_synth, &sample_drum, &ui};
    Editor::Init(e, Send, Room);
    Editor::InitTracks(&sequencer, Bars, Preview);
    Editor::SetKeyboard(Key, Control);
    for(long i = 0; i < messages; i++)
    {
        std::vector<uint8_t> m;
        const int            r = rand() % 100;
        if(r < 95)
            m.assign(kId, kId + 3);
        else
            for(int k = 0; k < 3; k++)
                m.push_back(R7());
        m.push_back(rand() % 10 ? kCommands[rand() % sizeof(kCommands)] : R7());
        // Mostly the right length or near it, now and then far off.
        const int len = rand() % 8 ? rand() % 12 : rand() % 120;
        for(int k = 0; k < len; k++)
            m.push_back(R7());
        // 0x38 restarts the Pod into the USB drive: the stand-in does
        // nothing, but leave it out so the walk stays as the Groovebox.
        if(m.size() > 3 && m[3] == 0x38)
            m[3] = 0x08;
        Editor::Push(m.data(), m.size());
        if(rand() % 4 == 0)
            Step();
        Editor::Update(System::now_ms);
        // The control tick's sequencer pass (main.cpp), which applies the
        // edits the editor queues: transport stopped.
        sequencer.Tick(0, (uint32_t)(MidiSequencer::kPpq * 4 * tempo.GetBars()), false, 0);
    }
    // Still answering: hello, then a setting read back.
    for(int k = 0; k < 20; k++)
    {
        Editor::Update(System::now_ms += 10);
        sequencer.Tick(0, (uint32_t)(MidiSequencer::kPpq * 4 * tempo.GetBars()), false, 0);
    }
    g_out.clear();
    const uint8_t hello[] = {0x7D, 0x50, 0x5A, 0x01};
    Editor::Push(hello, sizeof(hello));
    Editor::Update(System::now_ms += 10);
    bool ok = false;
    for(auto& o : g_out)
        if(o.size() > 5 && o[0] == 0xF0 && o[4] == 0x02)
            ok = true;
    const uint8_t get[] = {0x7D, 0x50, 0x5A, 0x05, 0x00, 0x00};
    Editor::Push(get, sizeof(get));
    Editor::Update(System::now_ms += 10);
    bool got = false;
    for(auto& o : g_out)
        if(o.size() > 6 && o[0] == 0xF0 && o[4] == 0x06 && o[5] == 0 && o[6] == 0)
            got = true;
    printf("%ld messages; afterwards hello %s, a setting read %s\n", messages, ok ? "answered" : "NOT ANSWERED",
           got ? "back" : "NOT BACK");
    return ok && got ? 0 : 1;
}
