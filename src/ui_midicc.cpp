// MIDI CC: a controller's knobs turning the Groovebox's own (see ui.h,
// "MIDI CC: the standard map and Learn", and DESIGN.md, MIDI CC).
#include "ui.h"
#include "performance_store.h"
#include "audio_engine.h"
#include "font_tomthumb.h"
#include <cstdio>
#include <cstring>

using namespace daisy;

namespace
{
inline float Clamp01(float v)
{
    return v < 0.f ? 0.f : (v > 1.f ? 1.f : v);
}
// The standard map's rows, in kStdCc order.
enum StdRow
{
    kStdLevel,
    kStdPan,
    kStdReverb,
    kStdDelay,
    kStdCutoff,
    kStdRes,
    kStdAttack,
    kStdDecay,
    kStdRelease,
    kStdLfoRate,
    kStdLfoDepth
};
// The engines in main.cpp's SustainEngine order (also MidiSequencer's):
// Grains, DXD-A, DXD-B, Ensemble, Organ, SMPVO, SMPDR, Supersaw.
constexpr int kStdEngines = 8;
// Where each sits on Global:Synths (see MixerSetChannel()).
constexpr int kSynthsPos[kStdEngines] = {0, 1, 2, 3, 4, 6, 7, 5};
// A controller sending steps: two's complement (1 up, 127 down) or
// offset from 64 (65 up, 63 down).
constexpr uint8_t kRelTwos = 1, kRelOffset = 2;
} // namespace

// Level, Pan, Reverb, Delay, then CC 70-79's Sound Controllers: Cutoff
// (74), Resonance (71), Attack (73), Decay (75), Release (72), and the
// vibrato rate and depth (76, 77) as LFO rate and pitch depth.
const uint8_t Ui::kStdCc[Ui::kStdCcs] = {7, 10, 91, 93, 74, 71, 73, 75, 72, 76, 77};

Ui::NavRef Ui::CaptureNav() const
{
    NavRef n;
    n.screen          = screen_;
    n.global_page     = global_page_;
    n.home_slot       = home_slot_;
    n.cursor_layer    = cursor_layer_;
    n.seq_page        = seq_page_;
    n.layer_page      = layer_page_;
    n.scene_edit      = scene_edit_;
    n.song_edit       = song_edit_;
    n.bypass_fx_delay = bypass_fx_target_delay_;
    n.reverb_tone_b   = global_reverb_tone_target_b_;
    n.sends_ch        = sends_ch_;
    n.sends_delay     = sends_target_delay_;
    n.midi_row        = midi_row_;
    n.dexed_page      = dexed_param_page_;
    n.dexed_op_page   = dexed_op_page_;
    n.dexed_op_index  = dexed_op_index_;
    n.dexed_active    = dexed_active_;
    n.dexed_mix_sel   = dexed_mix_sel_;
    n.dexed_vib_sens  = dexed_vibrato_target_sens_;
    n.dexed_mix_gain  = dexed_mix_target_gain_;
    n.dexed_fx_delay  = dexed_fx_target_delay_;
    n.dexed_egr34     = dexed_op_egrate_target34_;
    n.dexed_egl34     = dexed_op_eglevel_target34_;
    n.dexed_bp        = dexed_op_bp_target_;
    n.dexed_pegr34    = dexed_pitch_egrate_target34_;
    n.dexed_pegl34    = dexed_pitch_eglevel_target34_;
    n.ssw_page        = supersaw_page_;
    n.ssw_fenv_sr     = ssw_fenv_sr_;
    n.ssw_aenv_sr     = ssw_aenv_sr_;
    n.ssw_fx_delay    = ssw_fx_delay_;
    n.ssw_midi_vel    = ssw_midi_vel_;
    n.ssw_lfo_dest    = ssw_lfo_dest_;
    n.duck_page       = duck_page_;
    n.ens_page        = ensemble_param_page_;
    n.ens_active      = ensemble_active_;
    n.ens_lfo_dest    = ensemble_lfo_dest_;
    n.ens_drawbar     = ensemble_drawbar_index_;
    n.ens_env_sr      = ensemble_env_target_sr_;
    n.ens_fx_delay    = ensemble_fx_target_delay_;
    n.ens_midi_vel    = ensemble_midi_vel_;
    n.smp_page        = sample_synth_param_page_;
    n.smp_mode        = sample_synth_mode_;
    n.smp_env_sr      = sample_synth_adsr_target_sr_;
    n.smp_mix_gain    = sample_synth_mix_target_gain_;
    n.smp_fx_delay    = sample_synth_fx_target_delay_;
    n.smp_midi_vel    = sample_midi_vel_;
    n.gr_page         = granular_param_page_;
    n.gr_env_sr       = granular_adsr_target_sr_;
    n.gr_mix_gain     = granular_mix_target_gain_;
    n.gr_fx_delay     = granular_fx_target_delay_;
    n.arp_page        = arp_page_;
    n.arp_engine      = arp_engine_;
    n.arp_track       = arp_track_;
    n.arp_setup_sel   = arp_setup_sel_;
    n.mixer_set       = mixer_set_;
    n.mixer_position  = mixer_position_;
    n.mixer_reverb    = mixer_target_reverb_;
    return n;
}

void Ui::SetNav(const NavRef& n)
{
    screen_                        = n.screen;
    global_page_                   = n.global_page;
    home_slot_                     = n.home_slot;
    cursor_layer_                  = n.cursor_layer < 0 || n.cursor_layer >= num_layers_ ? 0 : n.cursor_layer;
    seq_page_                      = n.seq_page;
    layer_page_                    = n.layer_page;
    scene_edit_                    = n.scene_edit;
    song_edit_                     = n.song_edit;
    bypass_fx_target_delay_        = n.bypass_fx_delay;
    global_reverb_tone_target_b_   = n.reverb_tone_b;
    sends_ch_                      = n.sends_ch;
    sends_target_delay_            = n.sends_delay;
    midi_row_                      = n.midi_row;
    dexed_param_page_              = n.dexed_page;
    dexed_op_page_                 = n.dexed_op_page;
    dexed_op_index_                = n.dexed_op_index;
    dexed_mix_sel_                 = n.dexed_mix_sel;
    dexed_vibrato_target_sens_     = n.dexed_vib_sens;
    dexed_mix_target_gain_         = n.dexed_mix_gain;
    dexed_fx_target_delay_         = n.dexed_fx_delay;
    dexed_op_egrate_target34_      = n.dexed_egr34;
    dexed_op_eglevel_target34_     = n.dexed_egl34;
    dexed_op_bp_target_            = n.dexed_bp;
    dexed_pitch_egrate_target34_   = n.dexed_pegr34;
    dexed_pitch_eglevel_target34_  = n.dexed_pegl34;
    supersaw_page_                 = n.ssw_page;
    ssw_fenv_sr_                   = n.ssw_fenv_sr;
    ssw_aenv_sr_                   = n.ssw_aenv_sr;
    ssw_fx_delay_                  = n.ssw_fx_delay;
    ssw_midi_vel_                  = n.ssw_midi_vel;
    ssw_lfo_dest_                  = n.ssw_lfo_dest;
    duck_page_                     = n.duck_page;
    ensemble_param_page_           = n.ens_page;
    ensemble_lfo_dest_             = n.ens_lfo_dest;
    ensemble_drawbar_index_        = n.ens_drawbar;
    ensemble_env_target_sr_        = n.ens_env_sr;
    ensemble_fx_target_delay_      = n.ens_fx_delay;
    ensemble_midi_vel_             = n.ens_midi_vel;
    sample_synth_param_page_       = n.smp_page;
    sample_synth_adsr_target_sr_   = n.smp_env_sr;
    sample_synth_mix_target_gain_  = n.smp_mix_gain;
    sample_synth_fx_target_delay_  = n.smp_fx_delay;
    sample_midi_vel_               = n.smp_midi_vel;
    granular_param_page_           = n.gr_page;
    granular_adsr_target_sr_       = n.gr_env_sr;
    granular_mix_target_gain_      = n.gr_mix_gain;
    granular_fx_target_delay_      = n.gr_fx_delay;
    arp_page_                      = n.arp_page;
    arp_engine_                    = n.arp_engine;
    arp_track_                     = n.arp_track;
    arp_setup_sel_                 = n.arp_setup_sel;
    mixer_set_                     = n.mixer_set;
    mixer_position_                = n.mixer_position;
    mixer_target_reverb_           = n.mixer_reverb;
    // Which engine those pages act on: only the pointers, for the moment
    // the knob's code runs. SelectDexedEngine() and the others also swap
    // what's loaded and point the preset folders, which a knob turn
    // mustn't touch.
    const int da = n.dexed_active == 1 ? 1 : 0;
    if(dexed_engines_[da])
    {
        dexed_active_ = da;
        dexed_        = dexed_engines_[da];
    }
    const int ea = n.ens_active == 1 ? 1 : 0;
    if(ensemble_engines_[ea])
    {
        ensemble_active_ = ea;
        ensemble_        = ensemble_engines_[ea];
    }
    const int face = n.smp_mode == SampleSynthMode::Drum ? 1 : 0;
    if(sample_synth_engines_[face])
    {
        sample_synth_mode_    = n.smp_mode;
        sample_synth_         = sample_synth_engines_[face];
        sample_synth_arena_l_ = sample_synth_arenas_[face][0];
        sample_synth_arena_r_ = sample_synth_arenas_[face][1];
    }
}

bool Ui::StdNav(int engine, int std, NavRef* nav, int* knob) const
{
    NavRef n;
    *knob = 0;
    if(engine < 0 || engine >= kStdEngines)
        return false;
    if(std <= kStdDelay)
    {
        // Level, Pan and the sends: the engine's channel on the mixer.
        n.screen         = Screen::Mixer;
        n.global_page    = GlobalPage::MixSynths;
        n.mixer_set      = 1;
        n.mixer_position = kSynthsPos[engine];
        n.mixer_reverb   = std == kStdReverb || std == kStdDelay;
        *knob            = std == kStdPan || std == kStdDelay ? 1 : 0;
        *nav             = n;
        return true;
    }
    const bool filter  = std == kStdCutoff || std == kStdRes;
    const bool env     = std == kStdAttack || std == kStdDecay || std == kStdRelease;
    const bool sr      = std == kStdRelease;
    const int  env_knb = std == kStdAttack ? 0 : 1; // A or S on K1, D or R on K2
    switch(engine)
    {
        case 0: // Grains: no LFO
            n.screen = Screen::Granular;
            if(filter)
                n.gr_page = GranularParamPage::Filter;
            else if(env)
            {
                n.gr_page   = GranularParamPage::ADSR;
                n.gr_env_sr = sr;
            }
            else
                return false;
            break;
        case 1:
        case 2: // DXD-A, DXD-B: the bus filter and the voice's LFO
            n.dexed_active = engine - 1;
            if(filter)
            {
                n.screen     = Screen::Dexed;
                n.dexed_page = DexedParamPage::Filter;
            }
            else if(std == kStdLfoRate || std == kStdLfoDepth)
            {
                n.screen        = Screen::DexedOperator;
                n.dexed_op_page = std == kStdLfoRate ? DexedOpParamPage::Lfo : DexedOpParamPage::LfoDepth;
                *knob           = 0; // LFO SPEED, PM DEPTH
                *nav            = n;
                return true;
            }
            else
                return false; // a DX7's envelopes are per operator
            break;
        case 3:
        case 4: // Ensemble, Organ (the Organ has no LFO)
            n.screen     = Screen::Ensemble;
            n.ens_active = engine - 3;
            if(filter)
                n.ens_page = EnsembleParamPage::Filter;
            else if(env)
            {
                n.ens_page   = EnsembleParamPage::Env;
                n.ens_env_sr = sr;
            }
            else if(engine == 3 && std == kStdLfoRate)
            {
                n.ens_page = EnsembleParamPage::Lfo;
                *nav       = n;
                return true;
            }
            else if(engine == 3 && std == kStdLfoDepth)
            {
                n.ens_page     = EnsembleParamPage::LfoDepth;
                n.ens_lfo_dest = SynthLfo::kPitch;
                *knob          = 1;
                *nav           = n;
                return true;
            }
            else
                return false;
            break;
        case 5:
        case 6: // SMPVO, SMPDR: no LFO
            n.screen   = Screen::SampleSynth;
            n.smp_mode = engine == 6 ? SampleSynthMode::Drum : SampleSynthMode::Voice;
            if(filter)
                n.smp_page = SampleSynthParamPage::Filter;
            else if(env)
            {
                n.smp_page   = SampleSynthParamPage::Env;
                n.smp_env_sr = sr;
            }
            else
                return false;
            break;
        case 7: // Supersaw: the amp envelope
            n.screen = Screen::Supersaw;
            if(filter)
                n.ssw_page = SupersawParamPage::Filter;
            else if(env)
            {
                n.ssw_page    = SupersawParamPage::AmpEnv;
                n.ssw_aenv_sr = sr;
            }
            else if(std == kStdLfoRate)
            {
                n.ssw_page = SupersawParamPage::Lfo;
                *nav       = n;
                return true;
            }
            else
            {
                n.ssw_page     = SupersawParamPage::LfoDepth;
                n.ssw_lfo_dest = SynthLfo::kPitch;
                *knob          = 1;
                *nav           = n;
                return true;
            }
            break;
    }
    if(filter)
        *knob = std == kStdRes ? 1 : 0;
    else
        *knob = env_knb;
    *nav = n;
    return true;
}

bool Ui::ApplyExternalKnob(const NavRef& nav, int knob, float value, int delta, ExtKnob& st)
{
    const NavRef here = CaptureNav();
    SetNav(nav);
    const KnobContext ctx = CurrentKnobContext();
    const size_t      ci  = (size_t)ctx;
    float* const      raw = knob == 0 ? k1_pickup_raw_ : k2_pickup_raw_;
    bool* const       eng = knob == 0 ? k1_pickup_engaged_ : k2_pickup_engaged_;
    // Where that page's setting is now, as a knob position.
    SyncPickupTargets(ctx);
    const float now = Clamp01(raw[ci]);
    bool        apply;
    float       v;
    if(delta != 0)
    {
        // Steps, from where it is: carried between messages so small
        // steps add up on a setting with few values, and started over
        // from the setting when it's moved some other way.
        constexpr float kStep = 1.f / 128.f;
        if(st.pos < 0.f || fabsf(st.pos - now) > 1.5f * kStep)
            st.pos = now;
        st.pos = Clamp01(st.pos + (float)delta * kStep);
        v      = st.pos;
        apply  = true;
    }
    else
    {
        // A position: picked up as the Pod's knobs are, and picked up
        // again if the setting was moved some other way since.
        if(st.engaged && st.prev >= 0.f && fabsf(now - st.prev) > 0.03f)
            st.engaged = false;
        const float prev = st.prev < 0.f ? value : st.prev;
        float       tgt  = now;
        apply            = KnobPickUp(prev, value, tgt, st.engaged);
        v                = value;
        st.prev          = value;
    }
    if(apply)
    {
        ext_knob_  = knob;
        ext_apply_ = true;
        ApplyPageKnobs(knob == 0 ? v : k1_committed_, knob == 1 ? v : k2_committed_, ctx);
        ext_knob_  = -1;
        ext_apply_ = false;
        // The Pod's own knob there catches the new value, as after any
        // other change behind its back.
        raw[ci] = v;
        eng[ci] = false;
        if(delta == 0)
            st.prev = v;
    }
    SetNav(here);
    return apply;
}

void Ui::DrainMidiCc()
{
    while(cc_q_tail_ != cc_q_head_)
    {
        const CcMsg m = cc_q_[cc_q_tail_ % kCcQueue];
        cc_q_tail_    = cc_q_tail_ + 1;
        HandleMidiCc(m.channel, m.cc, m.value);
    }
    // A knob turned only a little while learning: a few messages, then
    // quiet -- a position, not steps.
    if(learn_ == Learn::WaitCc && learn_n_ > 0 && System::GetNow() - learn_first_ms_ > 400)
        LearnFinish(false);
}

void Ui::HandleMidiCc(uint8_t channel, uint8_t cc, uint8_t value)
{
    if(learn_ == Learn::WaitCc)
    {
        // Four messages from one knob say what it sends: a position
        // never repeats (a controller sends on a change), steps do.
        if(learn_ch_ != channel || learn_cc_ != cc)
        {
            learn_ch_       = channel;
            learn_cc_       = cc;
            learn_n_        = 0;
            learn_repeats_  = 0;
            learn_last_     = -1;
            learn_first_ms_ = System::GetNow();
        }
        if(value == learn_last_)
            learn_repeats_++;
        learn_last_ = value;
        if(++learn_n_ >= 4)
            LearnFinish(learn_repeats_ >= 2);
        return;
    }
    for(int i = 0; i < cc_map_count_; i++)
    {
        const CcMap& m = cc_maps_[i];
        if(m.channel != channel || m.cc != cc)
            continue;
        int delta = 0;
        if(m.relative == kRelTwos)
            delta = value == 0 ? 0 : (value < 64 ? value : (int)value - 128);
        else if(m.relative == kRelOffset)
            delta = (int)value - 64;
        if(m.relative && delta == 0)
            return;
        ApplyExternalKnob(m.nav, m.knob, (float)value / 127.f, delta, cc_map_knob_[i]);
        return; // a learned knob takes the place of the standard one
    }
    int si = -1;
    for(int i = 0; i < kStdCcs; i++)
        if(kStdCc[i] == cc)
            si = i;
    if(si < 0)
        return;
    // The engines the keys would play: the selected MIDI track's, else
    // each on this channel (or Omni).
    const int track = GetSeqLiveTrack();
    const int ch[kStdEngines]
        = {granular_midi_channel_,    GetDexedMidiChannel(),      GetDexedBMidiChannel(),
           ensemble_midi_channel_,    organ_midi_channel_,        sample_synth_midi_channel_,
           sample_drum_midi_channel_, supersaw_midi_channel_};
    for(int e = 0; e < kStdEngines; e++)
    {
        const bool hit = track >= 0 ? (seq_ && seq_->GetEngine(track) == e)
                                    : (ch[e] == -1 || ch[e] == (int)channel);
        NavRef n;
        int    k;
        if(hit && StdNav(e, si, &n, &k))
            ApplyExternalKnob(n, k, (float)value / 127.f, 0, std_knob_[e][si]);
    }
}

void Ui::CcAreaName(char* out, size_t n) const
{
    switch(screen_)
    {
        case Screen::Layer: snprintf(out, n, "L%d", cursor_layer_ + 1); break;
        case Screen::Granular: snprintf(out, n, "GR"); break;
        case Screen::Dexed:
        case Screen::DexedOperator: snprintf(out, n, dexed_active_ == 1 ? "DXB" : "DXA"); break;
        case Screen::Ensemble: snprintf(out, n, ensemble_active_ == 1 ? "ORG" : "ENS"); break;
        case Screen::Supersaw: snprintf(out, n, "SSW"); break;
        case Screen::SampleSynth:
            snprintf(out, n, sample_synth_mode_ == SampleSynthMode::Drum ? "SMD" : "SMV");
            break;
        case Screen::Mixer:
            snprintf(out, n, "%s", MixerChannelName(MixerSetChannel(mixer_position_)));
            break;
        case Screen::SeqTrack: snprintf(out, n, "M%d", HomeSeqTrack() + 1); break;
        case Screen::Arp: snprintf(out, n, "Arp"); break;
        case Screen::Duck: snprintf(out, n, "Duck"); break;
        case Screen::LiveFx: snprintf(out, n, "LFX"); break;
        case Screen::Speed:
        case Screen::Global: snprintf(out, n, "Glb"); break;
        default: snprintf(out, n, "Home"); break;
    }
}

void Ui::LearnCaptureKnob(int knob)
{
    learn_nav_  = CaptureNav();
    learn_knob_ = knob;
    char area[12];
    CcAreaName(area, sizeof(area));
    const char* label = knob == 0 ? footer_k1_label_ : footer_k2_label_;
    snprintf(learn_name_, sizeof(learn_name_), "%s %s", area, label[0] ? label : (knob == 0 ? "K1" : "K2"));
    learn_    = Learn::WaitCc;
    learn_ch_ = learn_cc_ = -1;
    learn_n_  = 0;
}

void Ui::LearnFinish(bool steps)
{
    const int ch = learn_ch_, cc = learn_cc_;
    learn_       = Learn::Off;
    if(ch < 0 || cc < 0)
        return;
    uint8_t rel = 0;
    if(steps)
        rel = learn_last_ < 32 || learn_last_ > 96 ? kRelTwos : kRelOffset;
    // The same controller knob moves to its new setting.
    int i = 0;
    while(i < cc_map_count_ && !(cc_maps_[i].channel == ch && cc_maps_[i].cc == cc))
        i++;
    if(i == cc_map_count_)
    {
        if(cc_map_count_ >= kCcMaps)
        {
            snprintf(cc_toast_, sizeof(cc_toast_), "Learn: %d mapped, clear one", kCcMaps);
            cc_toast_ms_ = System::GetNow();
            return;
        }
        cc_map_count_++;
    }
    CcMap& m   = cc_maps_[i];
    m          = CcMap{};
    m.channel  = (uint8_t)ch;
    m.cc       = (uint8_t)cc;
    m.knob     = (uint8_t)learn_knob_;
    m.relative = rel;
    m.nav      = learn_nav_;
    snprintf(m.name, sizeof(m.name), "%s", learn_name_);
    cc_map_knob_[i] = ExtKnob{};
    SaveCcMaps();
    snprintf(cc_toast_, sizeof(cc_toast_), "CC%d > %s", cc, m.name);
    cc_toast_ms_ = System::GetNow();
}

void Ui::SaveCcMaps()
{
    if(!PerformanceStore::IsCardPresent())
        PerformanceStore::Remount();
    g_audio_suspended = true; // see TriggerSave() -- a blocking SD write
    const bool ok     = PerformanceStore::SaveCcMaps(cc_maps_, (uint32_t)cc_map_count_, sizeof(CcMap));
    g_audio_suspended = false;
    if(!ok)
    {
        snprintf(cc_toast_, sizeof(cc_toast_), "%s",
                 PerformanceStore::IsCardPresent() ? "Mapping not saved" : "No SD card");
        cc_toast_ms_ = System::GetNow();
    }
}

void Ui::DeleteCcMap(int i)
{
    if(i < 0 || i >= cc_map_count_)
        return;
    for(int k = i; k + 1 < cc_map_count_; k++)
    {
        cc_maps_[k]     = cc_maps_[k + 1];
        cc_map_knob_[k] = cc_map_knob_[k + 1];
    }
    cc_map_count_--;
    if(cc_list_cursor_ >= cc_map_count_)
        cc_list_cursor_ = cc_map_count_ > 0 ? cc_map_count_ - 1 : 0;
    SaveCcMaps();
}

void Ui::DrawLearnOverlay()
{
    // Over the title row, on every page: what Learn is waiting for, then
    // what it mapped.
    const bool toast = cc_toast_[0] != '\0' && System::GetNow() - cc_toast_ms_ < 2000;
    if(!toast && cc_toast_[0] != '\0')
        cc_toast_[0] = '\0';
    const char* text = toast                       ? cc_toast_
                       : learn_ == Learn::WaitKnob ? "LEARN: TURN A SETTING'S KNOB"
                       : learn_ == Learn::WaitCc   ? "LEARN: TURN A CONTROLLER KNOB"
                                                   : nullptr;
    if(!text)
        return;
    disp_->DrawRect(0, 0, disp_->Width() - 1, 8, true, true);
    TomThumbDrawText(disp_, 2, 6, text, false);
}

void Ui::DrawMidiLearnScreen()
{
    // Global:MIDI while Learn is on: the mappings, K2 picking one, B1
    // clearing it.
    disp_->SetCursor(0, 0);
    WriteUpper("MIDI Learn");
    disp_->DrawLine(0, 9, disp_->Width() - 1, 9, true);
    if(cc_map_count_ == 0)
    {
        TomThumbDrawText(disp_, 2, 20, "Turn a setting's knob on any page,", true);
        TomThumbDrawText(disp_, 2, 28, "then a knob on your controller.", true);
    }
    else
    {
        constexpr int kRows = 5;
        int           top   = cc_list_cursor_ - kRows / 2;
        if(top > cc_map_count_ - kRows)
            top = cc_map_count_ - kRows;
        if(top < 0)
            top = 0;
        for(int r = 0; r < kRows && top + r < cc_map_count_; r++)
        {
            const int    i   = top + r;
            const CcMap& m   = cc_maps_[i];
            const int    y   = 12 + r * 7;
            const bool   sel = i == cc_list_cursor_;
            char         line[40];
            snprintf(line, sizeof(line), "CH%d CC%d%s  %s", m.channel + 1, m.cc, m.relative ? "r" : "",
                     m.name);
            if(sel)
                disp_->DrawRect(0, y - 1, disp_->Width() - 1, y + 5, true, true);
            TomThumbDrawText(disp_, 2, y + 5, line, !sel);
        }
    }
    char count[8];
    snprintf(count, sizeof(count), "%d/%d", cc_map_count_, kCcMaps);
    DrawControlRow(kFooterRow1Y, false, kFooterDividerY, "", "", count, "Mapping");
    DrawControlRow(kFooterRow2Y, true, kFooterInterRowDividerY, cc_map_count_ > 0 ? "Clear" : "", "",
                   "", "Learn:On");
}
