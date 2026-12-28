// The crash recorder (make CRASH_CATCH=1; never in a release). A fault, or
// a main loop that stops for kHangMs, is noted in the RTC's backup
// registers, which a reset keeps, and the Groovebox restarts. Editor message
// 64 -> 65 reads the note back (64 01 clears it). See tools/cpu_audit.
//
// 0 magic, 1 what (1 a fault, 2 a stopped main loop), 2-9 the fault's r0-r3,
// r12, lr, pc, xpsr, 10 CFSR, 11 HFSR, 12 BFAR, 13 MMFAR, 14 sp, 15 the
// exception return, 16 newlib's _impure_ptr, 17-28 return addresses up the
// stack. (30 and 31 are usb_device.cpp's.)
#include "crash_catch.h"
#include "daisy_seed.h"
#include <reent.h>

extern "C" uint32_t _estack;


namespace
{
constexpr uint32_t kMagic  = 0xC4A5D00D;
constexpr uint32_t kHangMs = 15000; // a load can keep the main loop for several seconds
volatile uint32_t  g_alive_ms = 0;

volatile uint32_t* Reg(int i) { return &RTC->BKP0R + i; }

bool IsCode(uint32_t a)
{
    return (a & 1) && ((a > 0x90040000u && a < 0x90200000u) || (a > 0x100u && a < 0xFFFFu));
}

[[noreturn]] void Save(uint32_t what, const uint32_t* sp, uint32_t exc)
{
    __disable_irq();
    PWR->CR1 |= PWR_CR1_DBP;
    __DSB();
    const uint32_t top   = (uint32_t)&_estack;
    const bool     stack = (uint32_t)sp >= 0x20000000u && (uint32_t)sp + 32 <= top;
    *Reg(0) = kMagic;
    *Reg(1) = what;
    for(int i = 0; i < 8; i++)
        *Reg(2 + i) = stack ? sp[i] : 0;
    *Reg(10) = SCB->CFSR;
    *Reg(11) = SCB->HFSR;
    *Reg(12) = SCB->BFAR;
    *Reg(13) = SCB->MMFAR;
    *Reg(14) = (uint32_t)sp;
    *Reg(15) = exc;
    *Reg(16) = (uint32_t)_impure_ptr;
    int k = 17;
    for(const uint32_t* p = sp + (what == 1 ? 8 : 0); stack && k < 29 && (uint32_t)p < top; p++)
        if(IsCode(*p))
            *Reg(k++) = *p;
    while(k < 29)
        *Reg(k++) = 0;
    __DSB();
    NVIC_SystemReset();
    for(;;) {}
}
} // namespace

extern "C" __attribute__((used)) void CrashSave(const uint32_t* sp, uint32_t exc) { Save(1, sp, exc); }

// In front of libDaisy's own (the link takes the first).
extern "C" __attribute__((naked, used)) void HardFault_Handler(void)
{
    asm volatile("tst lr, #4\n"
                 "ite eq\n"
                 "mrseq r0, msp\n"
                 "mrsne r0, psp\n"
                 "mov r1, lr\n"
                 "b CrashSave\n");
}

void CrashAlive() { g_alive_ms = daisy::System::GetNow(); }

void CrashTick()
{
    if(g_alive_ms && daisy::System::GetNow() - g_alive_ms > kHangMs)
        Save(2, (const uint32_t*)__get_MSP(), 0);
}

int CrashRead(int i) { return i < 58 ? (int)((*Reg(i / 2) >> (i & 1 ? 16 : 0)) & 0xFFFF) : 0; }

void CrashClear()
{
    PWR->CR1 |= PWR_CR1_DBP;
    *Reg(0) = 0;
}
