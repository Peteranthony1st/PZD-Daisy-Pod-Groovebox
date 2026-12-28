#pragma once
#include <cstdint>

// An arpeggiator per synth engine (main.cpp's SustainEngine order), all on
// one clock. Three modes:
//
//   Generator -- the key pressed builds a pool: the arp's scale from that
//     note, Range octaves of it. The arp walks the pool: Steps long, moving
//     Jump notes at a time in a Shape (up, up/down, 3 forward 2 back...),
//     each note played Repeat times. No stored patterns -- four controls
//     and the scale make the melody, so a new scale is a new tune.
//   Phrase -- a pre-programmed phrase plays from the key pressed: written
//     in scale steps (so it's in the arp's scale, and the scale colours
//     it), each step with its own velocity, length, octave, chance and
//     ratchet.
//   Chord -- one key plays a whole chord, at once rather than on a step.
//     The octave C3..B3 says which: its black keys the type (Dim, Min,
//     Maj, Sus), its white keys what's added (6, 7, M7, 9 -- any of them
//     together). C4 and up plays the chord on that key; below C3, plain
//     single notes. With no type held it's the page's (Type: Auto is the
//     triad the key and scale have on that note). A type pressed under a
//     sounding chord changes it, moving only the notes that differ; letting
//     one go changes nothing. One chord at a time, held as long as its key
//     (or the pedal). Voicing turns it over (the lowest note up an octave,
//     or the highest down), Bass adds the root below, Strum and Loose
//     spread the notes in time. A track records the keys pressed, not the
//     chord, so all of that can change afterwards.
//
// In the other two: hold two or more keys and the arp plays that chord instead (over Range
// octaves): Follow works out the chord in any inversion (E G C is C major)
// and plays it from its root; Lock plays the notes held, moved onto the
// scale. As on other arps, a new chord is taken at the next step: the note
// playing is never cut off or played again. A step plays with whatever keys
// are down when it's due; once they've stopped changing for a moment (a
// strum, kSettleMs) the chord's taken for good, for the steps after. With
// Latch only pressing keys changes the chord -- letting go never does. One key: Chord picks which scale notes make the
// pool: a Triad, 7th or Power chord
// built in the scale on the note pressed (C major, Lock: F plays F A C, G
// plays G B D, A plays A C E), or the whole Scale for runs.
//
// Follow: the key pressed is the new key (the scale moves with it). Lock:
// the key stays put and the note pressed only says where in it to start,
// so D in C major plays D Dorian-ish, G plays G Mixolydian-ish -- chord
// changes with one finger. Either way a new key takes over on the next
// step. Latch keeps it playing after the key's let go.
//
// Variation 1..99 picks a fixed flavour -- accents, short and long notes,
// octave jumps, the odd rest and ratchet per step -- the same every time
// (so it saves and exports the same); 0 is straight.
//
// Arps: one per engine (kEngines, for playing live -- Global:Arp), then one
// per MIDI track (TrackArp(t)), which plays the track's notes and the keys
// while the track's selected. A track's arp settings are per pattern: the
// pattern playing picks them. A pattern never set up takes the settings of
// the one last edited the first time it's played or opened, so a track
// feels like one arp until a pattern's made different.
//
// Threads: Tick(), KeyDown() and KeyUp() run in main.cpp's 1kHz control
// interrupt (with the live MIDI and the sequencer, so a note from an arp
// can't land in the middle of an engine's own voice allocation). The UI
// only writes settings.
class Arpeggiator
{
  public:
    static constexpr int kEngines  = 8;  // main.cpp's SustainEngine
    static constexpr int kTracks   = 8;  // MidiSequencer::kTracks
    static constexpr int kPatterns = 8;  // MidiSequencer::kPatterns
    static constexpr int kInstances = kEngines + kTracks;
    static constexpr int TrackArp(int t) { return kEngines + t; }
    static constexpr int kPpq      = 96; // ticks per beat, as the sequencer

    enum Mode : uint8_t
    {
        kGenerator,
        kPhrase,
        kChord,
        kNumModes
    };

    struct Settings;

    // --- Phrase mode ---------------------------------------------------
    // A phrase step: a scale step from the root as in a 7-note scale (0 the
    // root, 2 the third, 4 the fifth, 7 the octave -- see PhraseNote()), or
    // a rest or a tie (the note before carries on through it); then its
    // velocity (0 ghost, 1 soft, 2 normal, 3 accent), length (0 short,
    // 1 normal, 2 long -- the whole step), octave (-1..+1), chance (1: plays
    // half the time) and ratchet (1..3 hits in the step).
    static constexpr int8_t kRest = -128, kTie = -127;
    static constexpr int    kMaxPhraseSteps = 16;
    struct Step
    {
        int8_t  degree;
        uint8_t velocity, length;
        int8_t  octave;
        uint8_t chance, ratchet;
    };
    struct Phrase
    {
        const char* name; // up to 7 letters (the Phrase page's footer)
        int         len;
        Step        steps[kMaxPhraseSteps];
    };
    static constexpr int kNumPhrases = 24;
    static const Phrase& GetPhrase(int i);

    // --- Generator mode ------------------------------------------------
    static constexpr int kMaxGenSteps = 16;
    static constexpr int kMaxJump     = 7;
    static constexpr int kNumShapes   = 9;
    static constexpr int kMaxRepeat   = 4;
    static constexpr int kMaxRange    = 3;  // octaves
    static constexpr int kMaxPool     = 40; // 3 octaves of a 12-note scale + 1
    static const char*   ShapeName(int s);  // "Up", "3+2-" ...
    // Saved by number, so new ones go on the end; NextChord() steps them in
    // a sensible order (Triad, 7th, Sus2, Sus4, Power, Scale).
    enum Chord : uint8_t
    {
        kTriad,
        kSeventh,
        kPower,
        kScaleRun,
        kSus2,
        kSus4,
        kNumChords
    };
    static const char* ChordName(int c); // "Triad" ...
    static uint8_t     NextChord(int c);

    // --- Chord mode -----------------------------------------------------
    static constexpr int kTypeOctave = 48; // C3..B3: the type keys
    static constexpr int kChordKeys  = 60; // C4 and up: chords
    enum ChordType : uint8_t
    {
        kTypeAuto,
        kTypeMaj,
        kTypeMin,
        kTypeSus,
        kTypeDim,
        kNumTypes
    };
    static constexpr int     kNumExtras = 5; // Off, 6, 7, M7, 9
    static constexpr uint8_t kNumStrumDirs = 3; // Up, Down, Up/Dn
    static constexpr int     kMaxVoicing = 6, kMaxBass = 2, kMaxStrumMs = 120;
    static const char* TypeName(int t);     // "Auto" ...
    static const char* ExtraName(int x);    // "Off" ...
    static const char* StrumDirName(int d); // "Up" ...
    static const char* BassName(int b);     // "Off", "Root", "Low"
    // What a type-octave key does (0 = C .. 11 = B): "Dim", "7"...; nullptr
    // if nothing.
    static const char* TypeKeyName(int k);
    static bool        IsTypeKey(int k) { return k == 1 || k == 3 || k == 6 || k == 8; }
    // A chord's kind: a type and what's added (bit 0 a 6, 1 a 7, 2 a M7,
    // 3 a 9).
    struct ChordKind
    {
        uint8_t type, extras;
    };
    static constexpr int kMaxChordNotes = 8; // three, four extras, a bass
    // The kind for the type keys held (bit k: key k), or the settings' own.
    // latest: the type key pressed last, if more than one's down (-1: any).
    static ChordKind KindFor(const Settings& s, uint16_t keys, int latest = -1);
    // The chord on key `note`, bass first if there is one (*bass says so),
    // then lowest first; returns how many notes.
    static int ChordNotes(const Settings& s, int note, ChordKind k, int* out, bool* bass = nullptr);
    // Its name ("Dm7"); transpose: semitones the notes are moved by.
    static void ChordText(const Settings& s, int note, ChordKind k, int transpose, char* out, int size);
    static void KindText(ChordKind k, char* out, int size); // "Min 7"
    // The chords the MIDI grid picks from, each as the type keys to hold.
    static constexpr int kNumPicks = 19;
    static uint16_t      PickKeys(int i);

    // --- Feel ------------------------------------------------------------
    static constexpr int kNumVariations = 100; // 0 = straight
    struct Flavour
    {
        int   velocity; // added to the key's
        float gate;     // times Gate
        int   octave;   // semitones added: 0, +12, -12
        bool  rest;
        int   ratchet;  // plays per step: 1..3
    };
    static Flavour StepFlavour(int variation, int k);

    enum Rate : uint8_t
    {
        kRate4,
        kRate8,
        kRate8T,
        kRate16,
        kRate16T,
        kRate32,
        kNumRates
    };
    static const char* RateName(int r); // "1/4" ...
    static constexpr int kNumScales = 8;
    static const char* ScaleName(int s); // "Major" ...
    static uint16_t    ScaleMask(int s); // bit n: n semitones above the key is in it
    static int         ScaleLen(int s);  // notes in an octave of it
    static const char* KeyName(int k);   // "C" ...

    struct Settings
    {
        bool    on      = false;
        uint8_t mode    = kGenerator;
        uint8_t rate    = kRate16;
        bool    latch   = true;
        // Generator
        uint8_t steps   = 8;
        uint8_t jump    = 1;
        uint8_t shape   = 0;
        uint8_t repeat  = 1;
        // Phrase
        uint8_t phrase  = 0;
        int8_t  octave  = 0; // the phrase up or down, -2..+2
        // Feel
        float   gate01    = 0.6f; // of the step
        float   swing01   = 0.f;  // delays every second step by up to half a step
        uint8_t variation = 0;
        // Key
        uint8_t key   = 0; // 0 = C
        uint8_t scale = 0; // see ScaleName()
        bool    lock  = false; // false = Follow
        uint8_t range = 2;     // octaves, 1..kMaxRange
        uint8_t chord = kTriad;
        // Chord mode
        uint8_t chord_type  = kTypeAuto; // with no type key held
        uint8_t chord_extra = 0;         // ... an index, see ExtraName()
        int8_t  voicing     = 0;         // times turned over, up or down
        uint8_t bass        = 0;         // see BassName()
        uint8_t strum_ms    = 0;         // between one note and the next
        uint8_t loose       = 0;         // percent
        uint8_t strum_dir   = 0;
    };
    // The pool for a key pressed (lowest first); returns its size.
    static int PoolNotes(const Settings& s, int from, int* out);
    // Which pool note step k of the pattern plays (0..n-1).
    static int GenIndex(const Settings& s, int n, int k);
    // A phrase step's note from the key played (before the step's and the
    // phrase's octave): Follow -- `degree` steps up the scale from it; Lock
    // -- up the arp's own scale from the scale note nearest it. Steps count
    // as in a 7-note scale: in a 5- or 6-note one each lands on the scale's
    // note nearest that step's place in a major scale, so an octave stays an
    // octave and a fifth a fifth.
    static int PhraseNote(const Settings& s, int root, int degree);

    // An arp's settings: an engine's own, or a track's playing pattern's.
    Settings&       Get(int i) { return i < kEngines ? settings_[i] : pattern_[i - kEngines][cur_[i - kEngines]]; }
    const Settings& Get(int i) const
    {
        return i < kEngines ? settings_[i] : pattern_[i - kEngines][cur_[i - kEngines]];
    }
    bool            IsOn(int i) const { return Get(i).on; }
    // Track t's pattern p's settings, to edit (UI): one never set up takes
    // the last edited's first.
    Settings&       PatternSettings(int t, int p);
    // Without taking anything over (for drawing a summary).
    const Settings& PeekPattern(int t, int p) const
    {
        return own_[t][p] ? pattern_[t][p] : pattern_[t][last_[t]];
    }
    void CopyPattern(int t, int from, int to); // a pattern copied, its arp too
    void CopyToAllPatterns(int t, int from);
    // Control interrupt: the pattern track t is playing (its arp's
    // settings); a change silences the arp, to start afresh.
    void SetPlayingPattern(int t, int p);
    // Control interrupt: track t is back at its top -- its arp's pattern
    // starts over with it, so every loop plays the same (a Steps that
    // doesn't divide the loop would otherwise start each one somewhere
    // else).
    void TrackLoopStart(int t);
    // Defaults everywhere (all off), every arp silenced (a performance
    // without arps loading). Main loop: the silencing is left to Tick(), so
    // a note off never lands mid-way through an engine's voice allocation.
    void Reset();
    // Saving with a performance: the first kSavedFirst engines' settings,
    // then every track's patterns', then the engines added since (the
    // Supersaw) -- so a file from before them still lines up.
    // kSaveEntries of SaveEntry.
    static constexpr int kSavedFirst = 7;
    struct SaveEntry
    {
        uint8_t on, mode, rate, latch, steps, jump, shape, repeat;
        uint8_t phrase, variation, key, scale, lock, range, chord, own;
        float   gate01, swing01;
        int8_t  octave; // the phrase's
        uint8_t chord_type, chord_extra;
        int8_t  voicing;
        uint8_t bass, strum_ms, loose, strum_dir;
    };
    static_assert(sizeof(SaveEntry) == 32, "SaveEntry is a file format, and full");
    static constexpr int kSaveEntries = kEngines + kTracks * kPatterns;
    void Save(SaveEntry* out) const;
    void Load(const SaveEntry* in, int n);

    // --- Rendering (main loop) -----------------------------------------
    // What a track's arp plays over a pattern, worked out offline -- for
    // drawing it on the MIDI grid and printing it into notes. `ev` is one
    // lap of the track's playback (tick order, offs before ons at a shared
    // tick, as the sequencer plays it) of `len` ticks; the notes of the
    // third lap come back (the first two settle latch and the step count,
    // as a track that's been playing). This object is used as scratch: give
    // it one of its own, not the live arps.
    struct KeyEvent
    {
        uint32_t tick;
        uint8_t  note, velocity; // velocity 0 = key up
    };
    struct RenderedNote
    {
        uint32_t tick, length; // length may run past the end (it wraps)
        uint8_t  note, velocity;
    };
    // ms_per_tick (the tempo) and transpose (which `ev` has had) matter only
    // to Chord mode: its strum is in ms, and its keys mean what they did
    // before the transpose.
    int Render(const Settings& s, const KeyEvent* ev, int n, uint32_t len, RenderedNote* out, int max,
               float ms_per_tick = 1.f, int transpose = 0);
    // For drawing: the step last played (-1 = stopped) and the key the
    // arp plays from (-1 = none yet).
    int LastStep(int e) const { return arps_[e].active ? arps_[e].last_step : -1; }
    int Root(int e) const { return arps_[e].root; }
    // The pool engine e's Generator is playing (held chord or one-key
    // chord); 0 when it has no key yet. Whether it's a held chord.
    int  CurrentPool(int e, int* out) const;
    bool HoldingChord(int e) const { return arps_[e].chord_count >= 2; }
    // The held chord's name for display ("Am7", "F/C"...); "" if none.
    void HeldChordName(int e, char* out, int size) const;

    // Chord mode, for drawing: the type keys down, and the last chord
    // played (note before its transpose; -1 = none yet).
    struct ChordView
    {
        uint16_t  keys;
        int       note, transpose;
        ChordKind kind;
        bool      sounding;
    };
    ChordView GetChordView(int e) const;

    using NoteFn = void (*)(int engine, uint8_t note, uint8_t velocity); // vel 0 = off
    void Init(NoteFn fn) { note_fn_ = fn; }

    // --- Control interrupt ------------------------------------------------
    // at_once: the keys come together, no strum to wait out (a track's
    // notes, which land on the same tick). transpose: semitones the note's
    // been moved by its track, which Chord mode takes back off to tell the
    // type octave from the chords.
    void KeyDown(int e, uint8_t note, uint8_t velocity, bool at_once = false, int transpose = 0);
    void KeyUp(int e, uint8_t note, bool at_once = false);
    // The sustain pedal, for Chord mode's keys played live.
    void SetPedal(int e, bool down);
    // abs_tick: ticks since the clock started, never wrapping (the loop
    // position when the looper runs, so steps land on the beat grid);
    // running: it's advancing; now_ms: the time (for the strum window).
    void Tick(uint64_t abs_tick, bool running, uint32_t now_ms);
    void Stop(int e);    // silence it and forget its keys (off, panic)
    void StopAll();

  private:
    struct State
    {
        bool     held[128]   = {};
        int      held_count  = 0;
        // The chord the arp plays, taken kSettleMs after the keys stop
        // changing: the keys down -- with Latch, the keys down as the last
        // one was pressed (so letting go, finger by finger, changes
        // nothing).
        bool     chord[128]   = {};
        int      chord_count  = 0;
        bool     struck[128]  = {}; // the keys down as of the last press
        int      struck_count = 0;
        bool     pressed      = false; // a key's gone down since the chord was taken
        uint32_t changed_ms   = 0;
        bool     settled      = true;
        // Starting, as other arps synced to a clock: on the first step at or
        // after the key went down -- never part way through one, and never
        // on one just played (stopped and started again within a step).
        bool     starting     = false;
        uint64_t press_tick   = 0;
        uint64_t start_at     = 0;
        bool     start_known  = false;
        int      root        = -1; // the key the arp plays from
        uint8_t  velocity    = 100;
        bool     active      = false;
        int      step        = 0;  // the next step to play
        int      last_step   = -1;
        uint32_t cycle       = 0;  // times round the pattern (a chance step's dice)
        int      last_index  = -1; // the pool note last played (Generator)
        int      index_before = -1; // ... and the one before this step's
        uint32_t change_ms   = 0;  // ... in ms
        uint32_t down_ms[128] = {}; // when each key went down
        uint8_t  rate_used   = 0xFF; // the rate the steps are on (a change waits for its grid)
        int64_t  last_slot   = -1; // the step slot last played
        int      sounding    = -1; // note on now
        uint64_t off_at      = 0;  // tick its gate ends
        // A ratchet's repeats still to come within the step.
        int      ratchet_left  = 0;
        uint64_t ratchet_next  = 0;
        int      ratchet_every = 0;
        int      ratchet_len   = 0;
        uint8_t  ratchet_vel   = 0;
        int      ratchet_note  = -1;
        // Chord mode (root: the chord's key, struck: the plain notes
        // sounding, step: chords since the track's top).
        struct Voice
        {
            uint8_t  note, velocity;
            uint8_t  state; // 0 free, 1 waiting for its strum, 2 sounding
            uint16_t delay; // ms after the chord
        };
        Voice     voices[kMaxChordNotes] = {};
        uint32_t  chord_ms    = 0;     // when it was played
        uint16_t  type_keys   = 0;     // the type keys down
        uint8_t   type_src[12] = {};   // ... the note holding each, + 1
        int8_t    type_last   = -1;    // the type pressed last
        int8_t    transpose   = 0;     // of root
        int16_t   shown_note  = -1;    // see ChordView
        ChordKind shown       = {0, 0};
        bool      chord_mode  = false; // this State is a chord's, not an arp's
        bool      chord_down  = false; // a chord is held
        bool      strike      = false; // it's still to be played (next Tick())
        bool      reform      = false; // its type changed
        int8_t    voiced      = 0;     // the Voicing and Bass it's played with
        bool      pedal       = false;
        bool      pedal_holds = false; // the key's up, the pedal has it
    };
    void SyncMode(int e);
    void ChordKeyDown(int e, uint8_t note, uint8_t velocity, int transpose);
    void ChordKeyUp(int e, uint8_t note, bool at_once);
    void ChordTick(int e);
    void ChordRelease(int e); // its notes end
    void PlainOff(int e, int note);
    void VoiceOff(State& a, int e, int v);
    bool VoiceSounding(const State& a, int note) const;
    int  StepTicks(const Settings& s) const;
    void NoteOff(int e);
    void NoteOn(int e, int note, int velocity, uint64_t now, int len);
    // Follow's chord finder: the root (0..11) and quality (an index into
    // the chord table) of a set of pitch classes; false if no match.
    static bool FindChord(uint16_t pcs, int* root, int* quality);
    // The keys down become the chord; true if it took one. final: the strum
    // has settled (else just for the step due now -- it's taken again when
    // it settles).
    bool        TakeChord(int e, bool final = true);
    // Plays step k of engine e's arp now (a step of st ticks).
    void        PlayStep(int e, int k, uint64_t abs_tick, int st);
    static constexpr uint32_t kSettleMs = 40;
    uint32_t ms_ = 0; // the time, as of the last Tick()
    uint64_t now_tick_ = 0; // the clock, as of the last Tick()

    Settings settings_[kEngines];
    Settings pattern_[kTracks][kPatterns];
    bool     own_[kTracks][kPatterns] = {}; // set up (else the last edited's)
    uint8_t  last_[kTracks]           = {}; // the pattern last edited
    uint8_t  cur_[kTracks]            = {}; // the pattern playing
    void     Inherit(int t, int p);
    volatile bool stop_all_ = false; // Reset() asked Tick() to silence everything
    State    arps_[kInstances];
    NoteFn   note_fn_ = nullptr;
};
