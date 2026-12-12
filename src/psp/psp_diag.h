#ifndef _BS_PSP_DIAG_H_
#define _BS_PSP_DIAG_H_

#include <stdint.h>
#include <stdbool.h>

// Diagnostics written to ringo_log_NNN.txt.
// The malloc wrappers in src/psp/main.c count every block, so the peak is exact (not a sample taken once in a while).
extern volatile int32_t pspLiveBytes;     // heap bytes in use right now
extern volatile int32_t pspLivePeakBytes; // highest value ever reached
extern volatile bool pspPeakPending;      // the peak grew noticeably since the last "new peak" line
extern int32_t pspPeakLoggedBytes;        // peak value at the last "new peak" line
extern uint32_t pspPeakRequestBytes;      // biggest single request while the peak was growing
extern const char* pspPeakRequestCode;    // game script that made that request
extern uint32_t pspAllocFailures;         // requests that could not be served even after dropping caches
extern bool pspDiagArmed;                 // false during startup probing
extern uint32_t pspLogWarnings;
extern uint32_t pspLogErrors;
extern uint32_t pspLowestFps;
extern uint32_t pspSlowestFrameMs;
struct VMContext;
extern struct VMContext* pspDiagVm;

uint32_t pspSecondsSinceStart(void);

#endif /* _BS_PSP_DIAG_H_ */
