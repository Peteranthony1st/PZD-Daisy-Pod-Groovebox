#pragma once
// The crash recorder (make CRASH_CATCH=1): see crash_catch.cpp.
void CrashAlive();       // the main loop, every pass
void CrashTick();        // the control timer
int  CrashRead(int i);   // the note, 16 bits at a time, low half first: 58 of them
void CrashClear();
