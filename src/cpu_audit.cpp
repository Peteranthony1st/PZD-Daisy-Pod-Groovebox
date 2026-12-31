// The CPU and memory audit (make CPU_AUDIT=1; never in a release). Driven
// from the Mac by tools/cpu_audit/ (see its README).
//
// Editor message 62 op ... -> 63 values (each 21 bits):
//   62 00          the memory timing test: cycles for each test (see below)
//   62 01 secs     start the profiler for secs seconds
//   62 02          the profiler's state: samples taken, target, file written
//   62 03          the CPU meter: average and peak load x 10000
//   62 04          each stage's average and peak (profiler.h) x 10000
//   62 05 a*4+l    looper track l (0-3): a 0 only its state, 1 B1, 2 B1 held,
//                  3 the tape reel's mode (the layer's number), 5 cleared; answers its state
//   62 06          exports the loops (WAV, as B1 on Global:Export): 1 if it worked
//
// The profiler: TIM7 at kProfHz, above the audio interrupt, records the
// interrupted PC and xPSR (its IPSR says which interrupt, 0 = main loop)
// into SDRAM; when done, the main loop writes them to PROF<n>.BIN on the
// card (header "PROF", count, rate, 0, then the PCs, then the IPSR bytes).
#include <cstdint>
#include <cstring>
#include "daisy_seed.h"
#include "itcm.h"
#include "fatfs.h"
#include "cpu_audit.h"
#include "profiler.h"
#include "looper_layer.h"
#include "performance_store.h"
#include "sequencer.h"
#include "tempo_clock.h"
#include "ui.h"
#include "voice_guard.h"

extern float g_cpu_avg_load;
extern float g_cpu_peak_load;
extern LooperLayer layers[];
extern TempoClock  tempo;
extern Ui          ui;
extern VoiceGuard  g_voice_guard;
static uint32_t    g_voice_n, g_voice_sum[VoiceGuard::kEngines + 1];
static uint8_t     g_voice_most[VoiceGuard::kEngines + 1];
volatile uint32_t  g_audit_ticks = 0, g_audit_draws = 0;

namespace
{
constexpr uint32_t kProfHz  = 9973; // prime: no beat against the audio blocks
constexpr uint32_t kProfMax = 98304; // ~9.9 s; SDRAM has ~0.7 MB to spare
DSY_SDRAM_BSS uint32_t g_prof_pc[kProfMax];
DSY_SDRAM_BSS uint8_t  g_prof_exc[kProfMax]; // the IPSR: 0 main loop, else 16 + IRQn
volatile uint32_t    g_prof_n      = 0;
volatile uint32_t    g_prof_target = 0;
volatile bool        g_prof_done   = false;
uint32_t             g_prof_written = 0;

DSY_SDRAM_BSS uint8_t chunk[2048] __attribute__((aligned(32))); // for the card: SRAM has no room

// --- Memory timing ------------------------------------------------------
constexpr int kWords = 1024; // 4 KB a region
DSY_DTCM_BSS uint32_t      g_buf_dtcm[kWords];
uint32_t                   g_buf_axi[kWords] __attribute__((aligned(32)));
DSY_D2_BSS uint32_t        g_buf_d2[kWords] __attribute__((aligned(32)));
DSY_SDRAM_BSS uint32_t     g_buf_sdram[kWords] __attribute__((aligned(32)));
struct QspiTable
{
    uint32_t v[kWords];
    constexpr QspiTable() : v()
    {
        // A chase across the 128 cache lines, one word each, in a scrambled
        // order (stride 37 lines, coprime with 128), as the RAM buffers get.
        for(int i = 0; i < kWords; i++)
            v[i] = 0;
        for(int k = 0; k < 128; k++)
            v[((k * 37) % 128) * 8] = (uint32_t)((((k + 1) * 37) % 128) * 8);
    }
};
constexpr QspiTable kQspiTable;
const uint32_t*     g_qspi = kQspiTable.v;

inline uint32_t Now()
{
    asm volatile("" ::: "memory");
    __DSB();
    const uint32_t t = DWT->CYCCNT;
    asm volatile("" ::: "memory");
    return t;
}

void FillChase(uint32_t* b)
{
    for(int i = 0; i < kWords; i++)
        b[i] = 0;
    for(int k = 0; k < 128; k++)
        b[((k * 37) % 128) * 8] = (uint32_t)((((k + 1) * 37) % 128) * 8);
}

void Flush(const void* p, bool cached)
{
    if(cached)
        SCB_CleanInvalidateDCache_by_Addr((uint32_t*)p, kWords * 4);
}

__attribute__((noinline)) uint32_t SeqRead(const volatile uint32_t* b)
{
    uint32_t s = 0;
    for(int i = 0; i < kWords; i += 4)
        s += b[i] + b[i + 1] + b[i + 2] + b[i + 3];
    return s;
}

__attribute__((noinline)) uint32_t Chase(const volatile uint32_t* b)
{
    uint32_t i = 0;
    for(int k = 0; k < 128; k++)
        i = b[i];
    return i;
}

__attribute__((noinline)) void SeqWrite(uint32_t* b)
{
    for(int i = 0; i < kWords; i += 4)
    {
        b[i] = i;
        b[i + 1] = i;
        b[i + 2] = i;
        b[i + 3] = i;
    }
}

volatile uint32_t g_sink;

// Five tests on a region: sequential read hot / cold (1024 words), a chase
// of 128 dependent loads hot / cold (one a cache line: the latency), and a
// sequential write (1024 words, then cleaned to memory).
void Region(const uint32_t* r, uint32_t* w, bool cached, uint32_t* out)
{
    uint32_t t;
    g_sink = SeqRead(r);
    t      = Now();
    g_sink = SeqRead(r);
    out[0] = Now() - t;
    Flush(r, cached);
    t      = Now();
    g_sink = SeqRead(r);
    out[1] = Now() - t;
    g_sink = Chase(r);
    t      = Now();
    g_sink = Chase(r);
    out[2] = Now() - t;
    Flush(r, cached);
    t      = Now();
    g_sink = Chase(r);
    out[3] = Now() - t;
    if(w)
    {
        Flush(w, cached);
        t = Now();
        SeqWrite(w);
        if(cached)
            SCB_CleanDCache_by_Addr(w, kWords * 4);
        __DSB();
        out[4] = Now() - t;
        FillChase(w); // the chase table back
        if(cached)
            SCB_CleanDCache_by_Addr(w, kWords * 4);
    }
    else
        out[4] = 0;
}

// Code: 768 instructions (3 KB) straight through, run from ITCM and from
// QSPI flash, each with the instruction cache cold and hot.
#define AUDIT_BODY asm volatile(".rept 768\n add.w r0, r0, #1\n .endr" ::: "r0")
// (Both copies in QSPI: ITCM has no room for a 3 KB test. Their cold runs
// time a QSPI miss; an ITCM run is one cycle an instruction.)
__attribute__((noinline)) void CodeItcm()
{
    AUDIT_BODY;
}
__attribute__((noinline)) void CodeQspi()
{
    AUDIT_BODY;
}

void Code(void (*f)(), uint32_t* out)
{
    SCB_InvalidateICache();
    __DSB();
    __ISB();
    uint32_t t = Now();
    f();
    out[0] = Now() - t;
    t      = Now();
    f();
    out[1] = Now() - t;
}

void MemTest(uint32_t* out, int* n)
{
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
    FillChase(g_buf_dtcm);
    FillChase(g_buf_axi);
    FillChase(g_buf_d2);
    FillChase(g_buf_sdram);
    SCB_CleanDCache();
    __disable_irq();
    int k = 0;
    Region(g_buf_dtcm, g_buf_dtcm, false, out + k);
    k += 5;
    Region(g_buf_axi, g_buf_axi, true, out + k);
    k += 5;
    Region(g_buf_d2, g_buf_d2, true, out + k);
    k += 5;
    Region(g_buf_sdram, g_buf_sdram, true, out + k);
    k += 5;
    Region(g_qspi, nullptr, true, out + k);
    k += 5;
    Code(&CodeItcm, out + k);
    k += 2;
    Code(&CodeQspi, out + k);
    k += 2;
    __enable_irq();
    *n = k;
}
} // namespace

extern "C" __attribute__((used)) DSY_ITCM_TEXT void AuditProfSample(const uint32_t* frame)
{
    TIM7->SR = 0;
    const uint32_t n = g_prof_n;
    if(n < g_prof_target)
    {
        g_prof_pc[n]  = frame[6];
        g_prof_exc[n] = (uint8_t)frame[7];
        g_prof_n       = n + 1;
    }
    else if(g_prof_target)
    {
        TIM7->CR1     = 0;
        g_prof_target = 0;
        g_prof_done   = true;
    }
    __DSB();
}

// The interrupted context's stack frame (MSP or PSP) to AuditProfSample().
extern "C" __attribute__((naked)) DSY_ITCM_TEXT void TIM7_IRQHandler(void)
{
    asm volatile("tst lr, #4\n"
                 "ite eq\n"
                 "mrseq r0, msp\n"
                 "mrsne r0, psp\n"
                 "b AuditProfSample\n");
}

void CpuAudit(int op, int arg, uint32_t* out, int* n)
{
    *n = 0;
    switch(op)
    {
        case 0: MemTest(out, n); break;
        case 1:
        {
            const uint32_t want = (uint32_t)(arg > 0 ? arg : 10) * kProfHz;
            g_prof_n       = 0;
            g_prof_done    = false;
            g_prof_written = 0;
            g_prof_target  = want < kProfMax ? want : kProfMax;
            RCC->APB1LENR |= RCC_APB1LENR_TIM7EN;
            (void)RCC->APB1LENR;
            TIM7->CR1  = 0;
            TIM7->PSC  = 0;
            TIM7->ARR  = daisy::System::GetPClk1Freq() * 2 / kProfHz - 1;
            TIM7->CNT  = 0;
            TIM7->SR   = 0;
            TIM7->DIER = TIM_DIER_UIE;
            NVIC_SetPriority(TIM7_IRQn, 0);
            NVIC_EnableIRQ(TIM7_IRQn);
            TIM7->CR1 = TIM_CR1_CEN;
            out[0]    = g_prof_target;
            *n        = 1;
            break;
        }
        case 2:
            out[0] = g_prof_n;
            out[1] = g_prof_target;
            out[2] = g_prof_written;
            out[3] = g_prof_done ? 1 : 0;
            *n     = 4;
            break;
        case 3:
            out[0] = (uint32_t)(g_cpu_avg_load * 10000.f);
            out[1] = (uint32_t)(g_cpu_peak_load * 10000.f);
            out[2] = g_voice_guard.Count(); // notes let go of since power-up
            out[3] = g_audit_ticks & 0x1FFFFF; // control ticks (1000 a second) and screens drawn
            out[4] = g_audit_draws & 0x1FFFFF;
            *n     = 5;
            break;
        case 4:
            for(int s = 0; s < Prof::kNumStages; s++)
            {
                out[s * 2]     = (uint32_t)(Prof::g_avg[s] * 10000.f);
                out[s * 2 + 1] = (uint32_t)(Prof::g_peak[s] * 10000.f);
            }
            *n = Prof::kNumStages * 2;
            break;
        case 5:
        {
            LooperLayer& l = layers[arg & 3];
            switch(arg >> 2)
            {
                case 1: l.OnRecordButtonPressed(tempo); break;
                case 2: l.OnRecordButtonLongPress(tempo); break;
                case 3: ui.reel_test_ = arg & 3; break; // the reel: 0 play, 1 held, 2 rewind, 3 forward
                case 5: l.Clear(); break;
                case 6: ui.reel_scrub_ = (arg & 3) == 1 ? -1 : (arg & 3) == 2 ? 1 : 0; break; // turned as it plays: back, on
                default: break;
            }
            out[0] = (uint32_t)l.GetState();
            *n     = 1;
            break;
        }
        case 6:
            ui.TriggerExport();
            out[0] = ui.export_status_[0] == 'E' ? 1 : 0; // "Exported WAV" or "Fail:..."
            *n     = 1;
            break;
        case 7: // voices sounding since the last arg 1: readings, then average x10 and most, by engine and in all but Grains
        {
            const uint32_t d = g_voice_n ? g_voice_n : 1;
            out[0]           = g_voice_n;
            for(int e = 0; e <= VoiceGuard::kEngines; e++)
            {
                out[1 + e * 2] = g_voice_sum[e] * 10 / d;
                out[2 + e * 2] = g_voice_most[e];
                if(arg == 1)
                    g_voice_sum[e] = g_voice_most[e] = 0;
            }
            if(arg == 1)
                g_voice_n = 0;
            *n = 3 + VoiceGuard::kEngines * 2;
            break;
        }
        case 8: // loop arg & 3: its length, state, place and the beat's (whole samples, thousandths); + 4: a checksum
        {
            LooperLayer& l   = layers[arg & 3];
            const size_t len = l.GetRecordedLength();
            if(arg & 4)
            {
                uint32_t       h     = 2166136261u;
                const int16_t* ch[2] = {l.GetBufferL(), l.GetBufferR()};
                for(const int16_t* c : ch)
                    for(size_t i = 0; i < len; i++)
                        h = (h ^ (uint16_t)c[i]) * 16777619u;
                out[0] = h & 0xFFFF;
                out[1] = h >> 16;
                out[2] = (uint32_t)len;
                *n     = 3;
                break;
            }
            __disable_irq();
            const double pos  = l.GetPlayPosRaw();
            const double beat = tempo.GetLoopBeats();
            __enable_irq();
            const double want = beat * 60.0 / (double)tempo.GetBpm() * (double)tempo.GetSampleRate();
            out[0]            = (uint32_t)len;
            out[1]            = (uint32_t)l.GetState();
            out[2]            = (uint32_t)pos;
            out[3]            = (uint32_t)((pos - (double)out[2]) * 1000.0);
            out[4]            = (uint32_t)want;
            out[5]            = (uint32_t)((want - (double)out[4]) * 1000.0);
            *n                = 6;
            break;
        }
        case 9: // moves for the loop test: see tools/cpu_audit/loop_test.py
        {
            static int made = -1; // the test's own save, the only one it deletes
            if(arg == 0) // empty loops, 16 bars at 100 BPM: 38.4 s
            {
                for(int i = 0; i < 4; i++)
                    layers[i].Clear();
                tempo.Unlock();
                tempo.SetBpm(100.f);
                tempo.SetBars(16);
            }
            else if(arg == 1)
            {
                ui.cursor_layer_ = 0;
                ui.TriggerUndoOverdub();
            }
            else if(arg == 2)
            {
                ui.TriggerSave(true);
                made = ui.file_status_[0] == 'S' ? ui.loaded_slot_ : -1;
            }
            else if(arg == 3 && made >= 0)
                ui.TriggerLoad(made);
            else if(arg == 4 && made >= 0)
            {
                PerformanceStore::DeleteSlot(made, &ui.loaded_slot_);
                made = -1;
            }
            else if(arg >= 16 && arg < 24) // print track arg - 16 to loop 1
            {
                ui.seq_print_dest_ = 0;
                ui.StartSeqPrint(arg - 16);
            }
            out[0] = (uint32_t)(made + 1);
            out[1] = (uint32_t)ui.file_status_[0];
            out[2] = (uint32_t)(ui.seq_print_layer_ + 1);
            out[3] = tempo.GetLoopLengthSamples();
            *n     = 4;
            break;
        }
        case 10: ui.SetProjectSpeed01((float)arg / 100.f); out[0] = (uint32_t)(ui.GetProjectSpeed() * 10000.f); *n = 1; break;
        default: break;
    }
}

// Counts the voices sounding in every engine at the same moment, once a
// millisecond at most. Grains counts grains, so it stays out of the total.
static void CountVoices()
{
    static uint32_t last = 0;
    const uint32_t  now  = daisy::System::GetNow();
    if(now == last)
        return;
    last           = now;
    uint32_t total = 0;
    for(int e = 0; e <= VoiceGuard::kEngines; e++)
    {
        const uint32_t v = e < VoiceGuard::kEngines ? (uint32_t)g_voice_guard.Voices(e) : total;
        total += e > VoiceGuard::kGrains && e < VoiceGuard::kEngines ? v : 0;
        g_voice_sum[e] += v;
        if(v > g_voice_most[e])
            g_voice_most[e] = (uint8_t)v;
    }
    g_voice_n++;
}

void CpuAuditPoll()
{
    CountVoices();
    if(!g_prof_done || g_prof_written)
        return;
    static FIL            file; // not DTCM: the card's DMA reads through it
    UINT                  bw;
    static int run = 0;
    char       name[16] = "PROF0.BIN";
    name[4]             = (char)('0' + run % 10);
    run++;
    if(f_open(&file, name, FA_CREATE_ALWAYS | FA_WRITE) != FR_OK)
    {
        g_prof_written = 2097151;
        return;
    }
    const uint32_t hdr[4] = {0x464F5250u, g_prof_n, kProfHz, 0};
    f_write(&file, hdr, sizeof(hdr), &bw);
    for(int part = 0; part < 2; part++)
    {
        const uint8_t* src  = part ? (const uint8_t*)g_prof_exc : (const uint8_t*)g_prof_pc;
        uint32_t       left = part ? g_prof_n : g_prof_n * 4;
        while(left)
        {
            const uint32_t c = left < sizeof(chunk) ? left : sizeof(chunk);
            memcpy(chunk, src, c);
            SCB_CleanDCache_by_Addr((uint32_t*)chunk, sizeof(chunk));
            if(f_write(&file, chunk, c, &bw) != FR_OK || bw != c)
                break;
            src += c;
            left -= c;
        }
    }
    f_close(&file);
    g_prof_written = g_prof_n ? g_prof_n : 1;
}
