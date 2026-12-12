#ifndef _BS_PSP_POWER_H_
#define _BS_PSP_POWER_H_

#include <stdint.h>

// Incremented by the power callback each time the console wakes up from sleep. Files opened on the Memory Stick
// before sleeping are no longer valid afterwards, so code that keeps a file open reopens it when this changes.
extern volatile uint32_t pspResumeCount;

// Path of data.win, kept for reopening it after a resume
extern const char* pspDataWinPath;

// Non-zero from the moment the console starts going to sleep until it has fully woken up. Threads keep running for
// a moment after waking, before the Memory Stick is usable again; reads made in that gap fail.
extern volatile uint32_t pspAsleep;

// Blocks while the console is asleep or still waking up (at most about 10 seconds). Call before reading a file.
void pspWaitAwake(void);

// Waits for the console to be awake and reopens data.win if it slept since the file was opened (src/backends/psp.c)
void pspBeforeDataWinRead(void);

#endif /* _BS_PSP_POWER_H_ */
