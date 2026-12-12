// The MIDI audit: libDaisy's MidiParser (what both the MIDI IN jack and
// USB MIDI go through) fed millions of random streams, every message it
// gives compared with what the MIDI 1.0 spec says the stream holds:
//
//   running status (and a Control Change 120-127 as Channel Mode, with or
//   without it), real-time bytes (F8-FF) anywhere, even mid-message,
//   System Common (which clears running status), SysEx of any length
//   (ended by F7; any other status byte cuts it short and it's dropped),
//   Note On velocity 0 as
//   Note Off, and stray data bytes with no status (ignored)
//
// plus pure garbage, checked for messages that can't be (a channel past
// 15, a data byte past 127). Built with UBSan, as the other audits.
//
//   midi <streams> <seed>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include "hid/midi_parser.h"

using namespace daisy;

namespace
{
// A message as the reference sees it.
struct Msg
{
    int     type, channel, d0, d1, sc, rt, cm;
    int     sysex_len;
    uint8_t sysex[SYSEX_BUFFER_LEN];
    bool    operator==(const Msg& o) const
    {
        if(type != o.type || channel != o.channel)
            return false;
        switch(type)
        {
            case NoteOff:
            case NoteOn:
            case PolyphonicKeyPressure:
            case ControlChange:
            case PitchBend: return d0 == o.d0 && d1 == o.d1;
            case ProgramChange:
            case ChannelPressure: return d0 == o.d0;
            case ChannelMode: return cm == o.cm && d1 == o.d1;
            case SystemRealTime: return rt == o.rt;
            case SystemCommon:
                if(sc != o.sc)
                    return false;
                if(sc == SystemExclusive)
                    return sysex_len == o.sysex_len && memcmp(sysex, o.sysex, sysex_len) == 0;
                if(sc == SongPositionPointer)
                    return d0 == o.d0 && d1 == o.d1;
                if(sc == MTCQuarterFrame || sc == SongSelect)
                    return d0 == o.d0;
                return true;
        }
        return false;
    }
};
Msg FromEvent(const MidiEvent& e)
{
    // The enums read as plain ints: the parser leaves the ones a message
    // doesn't use as they were.
    Msg m{};
    m.type    = e.type;
    m.channel = e.channel;
    m.d0      = e.data[0];
    m.d1      = e.data[1];
    memcpy(&m.sc, &e.sc_type, sizeof(int));
    memcpy(&m.rt, &e.srt_type, sizeof(int));
    memcpy(&m.cm, &e.cm_type, sizeof(int));
    m.sysex_len = e.sysex_message_len;
    memcpy(m.sysex, e.sysex_data, sizeof(m.sysex));
    return m;
}
std::string Show(const Msg& m)
{
    static const char* names[] = {"NoteOff", "NoteOn", "PolyAT", "CC", "Program", "ChanAT", "Bend",
                                  "SysCommon", "RealTime", "ChanMode"};
    char s[96];
    snprintf(s, sizeof(s), "%s ch%d %d %d (sc %d rt %d cm %d sysex %d)",
             m.type >= 0 && m.type < 10 ? names[m.type] : "?", m.channel + 1, m.d0, m.d1, m.sc, m.rt, m.cm,
             m.sysex_len);
    return s;
}

// The reference: the spec's own rules, written plainly.
struct Reference
{
    int  running = -1; // a channel status byte, or -1
    int  status  = -1; // the message being gathered
    int  need = 0, have = 0, d[2] = {};
    bool in_sysex = false;
    Msg  sysex{};

    void Channel(int st, std::vector<Msg>& out)
    {
        Msg m{};
        m.channel = st & 15;
        m.d0      = d[0];
        m.d1      = d[1];
        switch(st >> 4)
        {
            case 0x8: m.type = NoteOff; break;
            case 0x9: m.type = d[1] == 0 ? NoteOff : NoteOn; break;
            case 0xA: m.type = PolyphonicKeyPressure; break;
            case 0xB:
                if(d[0] >= 120)
                {
                    m.type = ChannelMode;
                    m.cm   = d[0] - 120;
                }
                else
                    m.type = ControlChange;
                break;
            case 0xC: m.type = ProgramChange; break;
            case 0xD: m.type = ChannelPressure; break;
            case 0xE: m.type = PitchBend; break;
        }
        out.push_back(m);
    }
    void Byte(uint8_t b, std::vector<Msg>& out)
    {
        if(b >= 0xF8) // real-time: anywhere, changes nothing else
        {
            Msg m{};
            m.type = SystemRealTime;
            m.rt   = b & 7;
            out.push_back(m);
            return;
        }
        if(b & 0x80)
        {
            if(in_sysex) // any status ends a SysEx: F7 properly (passed on),
            {            // any other cuts it short (dropped, incomplete)
                in_sysex = false;
                if(b == 0xF7)
                {
                    out.push_back(sysex);
                    return;
                }
            }
            if(b >= 0xF0) // System Common: clears running status
            {
                running = -1;
                status  = -1;
                const int sc = b & 7;
                if(sc == 0) // SysEx
                {
                    in_sysex          = true;
                    sysex             = Msg{};
                    sysex.type        = SystemCommon;
                    sysex.sc          = SystemExclusive;
                    sysex.sysex_len   = 0;
                    return;
                }
                if(sc == 1 || sc == 3) // MTC quarter frame, Song Select: one byte
                    status = b, need = 1, have = 0;
                else if(sc == 2) // Song Position: two
                    status = b, need = 2, have = 0;
                else // F4 F5 F6, or an F7 with no SysEx: passed on as they are, harmless
                {
                    Msg m{};
                    m.type = SystemCommon;
                    m.sc   = sc;
                    out.push_back(m);
                }
                return;
            }
            running = status = b;
            need             = (b >> 4) == 0xC || (b >> 4) == 0xD ? 1 : 2;
            have             = 0;
            return;
        }
        if(in_sysex)
        {
            if(sysex.sysex_len < SYSEX_BUFFER_LEN)
                sysex.sysex[sysex.sysex_len++] = b;
            return;
        }
        if(status < 0)
        {
            if(running < 0)
                return; // a stray data byte
            status = running;
            need   = (running >> 4) == 0xC || (running >> 4) == 0xD ? 1 : 2;
            have   = 0;
        }
        d[have++] = b;
        if(have < need)
            return;
        if(status >= 0xF0)
        {
            Msg m{};
            m.type = SystemCommon;
            m.sc   = status & 7;
            m.d0   = d[0];
            m.d1   = need > 1 ? d[1] : 0;
            out.push_back(m);
            status = -1;
            return;
        }
        if(need == 1)
            d[1] = 0;
        Channel(status, out);
        status = -1; // the next data bytes are running status
    }
};

// A random stream of real messages, with running status, real-time bytes
// dropped in mid-message, SysEx of any length, and now and then one with
// no F7 (ended by the next status instead).
std::vector<uint8_t> Stream(int messages, bool messy)
{
    std::vector<uint8_t> s;
    int                  running = -1;
    auto                 rt      = [&] {
        if(rand() % 6 == 0)
            s.push_back((uint8_t)(0xF8 + rand() % 8));
    };
    for(int i = 0; i < messages; i++)
    {
        const int r = rand() % 100;
        if(r < 70)
        {
            const int kind = 0x8 + rand() % 7, ch = rand() % 16;
            const int st   = kind << 4 | ch;
            const int need = kind == 0xC || kind == 0xD ? 1 : 2;
            // Control Changes past 119 (Channel Mode) as often as the rest.
            int d0 = kind == 0xB && rand() % 3 == 0 ? 120 + rand() % 8 : rand() % 128;
            int d1 = rand() % 4 == 0 ? 0 : rand() % 128;
            if(st != running || rand() % 3 == 0)
            {
                s.push_back((uint8_t)st);
                running = st;
            }
            rt();
            s.push_back((uint8_t)d0);
            if(need == 2)
            {
                rt();
                s.push_back((uint8_t)d1);
            }
        }
        else if(r < 80)
        {
            s.push_back(0xF0);
            const int len = rand() % 2 ? rand() % 20 : rand() % 300;
            for(int k = 0; k < len; k++)
            {
                rt();
                s.push_back((uint8_t)(rand() % 128));
            }
            if(!messy || rand() % 4)
                s.push_back(0xF7);
            running = -1;
        }
        else if(r < 90)
        {
            const int sc = 1 + rand() % 6; // F1..F6
            s.push_back((uint8_t)(0xF0 | sc));
            const int n = sc == 2 ? 2 : (sc == 1 || sc == 3) ? 1 : 0;
            for(int k = 0; k < n; k++)
                s.push_back((uint8_t)(rand() % 128));
            running = -1;
        }
        else if(r < 95)
            s.push_back((uint8_t)(0xF8 + rand() % 8));
        else if(messy)
            s.push_back((uint8_t)(rand() % 128)); // stray data
    }
    return s;
}

int g_problems = 0, g_clean = 0, g_messy = 0;
void Problem(const std::string& s)
{
    if(++g_problems <= 12 && (getenv("MIDI_SHOW") == nullptr || s.find("messy") == std::string::npos))
        printf("PROBLEM: %s\n", s.c_str());
}
} // namespace

int main(int argc, char** argv)
{
    const int streams = argc > 1 ? atoi(argv[1]) : 100000;
    srand((unsigned)(argc > 2 ? atoi(argv[2]) : 1));
    long messages = 0;
    for(int n = 0; n < streams; n++)
    {
        const bool           messy = n % 2 == 1 && !getenv("MIDI_CLEAN");
        std::vector<uint8_t> s     = Stream(1 + rand() % 40, messy);
        MidiParser           p;
        p.Init();
        Reference        ref;
        std::vector<Msg> want, got;
        for(uint8_t b : s)
        {
            ref.Byte(b, want);
            MidiEvent e;
            memset(&e, 0, sizeof(e));
            if(p.Parse(b, &e))
                got.push_back(FromEvent(e));
        }
        messages += (long)want.size();
        size_t k = 0;
        while(k < want.size() && k < got.size() && want[k] == got[k])
            k++;
        if(k < want.size() || k < got.size())
        {
            std::string bytes;
            for(uint8_t b : s)
            {
                char h[4];
                snprintf(h, sizeof(h), "%02X ", b);
                bytes += h;
            }
            (messy ? g_messy : g_clean)++;
            Problem("stream " + std::to_string(n) + (messy ? " (messy)" : "") + ": message " + std::to_string(k)
                    + " should be " + (k < want.size() ? Show(want[k]) : "nothing") + ", parser gave "
                    + (k < got.size() ? Show(got[k]) : "nothing") + "\n    bytes: " + bytes.substr(0, 600));
        }
    }
    // Pure garbage: nothing impossible comes out.
    MidiParser p;
    p.Init();
    for(long i = 0; i < 20000000; i++)
    {
        MidiEvent e;
        memset(&e, 0, sizeof(e));
        if(!p.Parse((uint8_t)(rand() & 0xFF), &e))
            continue;
        if(e.type < 0 || e.type >= MessageLast || e.channel < 0 || e.channel > 15 || e.data[0] > 127
           || e.data[1] > 127 || e.sysex_message_len > SYSEX_BUFFER_LEN)
            Problem("garbage gave an impossible message: " + Show(FromEvent(e)));
    }
    printf("%d streams (%d clean ones wrong, %d messy ones wrong), %ld messages, 20000000 garbage bytes, %d problems\n",
           streams, g_clean, g_messy, messages, g_problems);
    return g_problems ? 1 : 0;
}
