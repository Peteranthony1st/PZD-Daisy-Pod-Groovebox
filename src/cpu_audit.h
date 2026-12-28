#pragma once
#include <cstdint>

// The CPU audit build (make CPU_AUDIT=1): see cpu_audit.cpp.
// op from editor message 62; out up to 32 values, *n how many.
void CpuAudit(int op, int arg, uint32_t* out, int* n);
// From the main loop: writes PROF<n>.BIN once a profile is done.
void CpuAuditPoll();
extern volatile uint32_t g_audit_ticks, g_audit_draws; // control ticks, screens drawn
