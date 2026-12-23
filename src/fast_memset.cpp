// memset a word at a time, in place of newlib-nano's, a 16-byte loop that
// stores one byte a pass: the audio callback clears its buffers with it
// every block (measured: 1.2% of the CPU, now about half that). In QSPI,
// not ITCM: the reset handler calls memset before ITCM is filled.
#include <cstddef>
#include <cstdint>
#include "itcm.h"

extern "C" __attribute__((used, optimize("no-tree-loop-distribute-patterns"))) void*
memset(void* dst, int c, size_t n)
{
    uint8_t* d = (uint8_t*)dst;
    const uint8_t b = (uint8_t)c;
    while(n && ((uintptr_t)d & 3))
    {
        *d++ = b;
        n--;
    }
    uint32_t  w  = b * 0x01010101u;
    uint32_t* dw = (uint32_t*)d;
    while(n >= 32)
    {
        dw[0] = w; dw[1] = w; dw[2] = w; dw[3] = w;
        dw[4] = w; dw[5] = w; dw[6] = w; dw[7] = w;
        dw += 8;
        n -= 32;
    }
    while(n >= 4)
    {
        *dw++ = w;
        n -= 4;
    }
    d = (uint8_t*)dw;
    while(n--)
        *d++ = b;
    return dst;
}
