#include <stdio.h>
#include <stdarg.h>
#include <string.h>

#include <malloc.h>
#include <pspkernel.h>
#include "log.h"
#include "psp_diag.h"
#include "psp_power.h"

uint32_t pspLogWarnings = 0;
uint32_t pspLogErrors = 0;

uint32_t pspSecondsSinceStart(void) {
    static int64_t start = 0;
    int64_t now = sceKernelGetSystemTimeWide();
    if (start == 0) start = now;
    return (uint32_t) ((now - start) / 1000000);
}

// Copy of everything that is logged, kept next to EBOOT.PBP so a crash can be read afterwards
static FILE* pspLogFile = NULL;
static char pspLogPath[256];
static uint32_t pspLogResumeSeen = 0;

void pspLogOpen(const char* gameDir) {
    char path[256];
    // Every launch gets its own file: ringo_log_001.txt, ringo_log_002.txt, ...
    for (int n = 1; 999 >= n; n++) {
        snprintf(path, sizeof(path), "%sringo_log_%03d.txt", gameDir, n);
        FILE* probe = fopen(path, "r");
        if (probe == NULL) break;
        fclose(probe);
    }
    pspLogFile = fopen(path, "w");
    memcpy(pspLogPath, path, sizeof(pspLogPath));
    pspSecondsSinceStart();
}

// stdout ends up in PPSSPP's log window and in PSPLink's console
void platformLog(const logType type, const char *format, va_list va) {
    const char* textPrefix = "";
    switch (type) {
        case LOG_TYPE_NORMAL:
            break;
        case LOG_TYPE_WARNING:
            textPrefix = "Warning: ";
            break;
        case LOG_TYPE_ERROR:
            textPrefix = "Error: ";
            break;
        case LOG_TYPE_DEBUG:
            textPrefix = "Debug: ";
            break;
    }

    if (type == LOG_TYPE_WARNING) pspLogWarnings++;
    if (type == LOG_TYPE_ERROR) pspLogErrors++;

    // After sleep the log file has to be reopened (appending), or everything logged afterwards is lost
    if (pspLogFile != NULL && pspLogResumeSeen != pspResumeCount && !pspAsleep) {
        pspLogResumeSeen = pspResumeCount;
        fclose(pspLogFile);
        pspLogFile = fopen(pspLogPath, "a");
    }

    if (pspLogFile != NULL) {
        va_list copy;
        va_copy(copy, va);
        // Warnings and errors carry the play time, so they can be matched with the status lines around them
        if (type == LOG_TYPE_WARNING || type == LOG_TYPE_ERROR) fprintf(pspLogFile, "[%us] ", (unsigned) pspSecondsSinceStart());
        fputs(textPrefix, pspLogFile);
        vfprintf(pspLogFile, format, copy);
        va_end(copy);
        fflush(pspLogFile);
    }

    fputs(textPrefix, stdout);
    vprintf(format, va);
}

// Startup memory survey: prints how much heap is in use and how much was added since the previous mark
void pspMemMark(const char* tag, int minDeltaKB) {
    static int lastKB = 0;
    struct mallinfo mi = mallinfo();
    int nowKB = (int) (mi.uordblks / 1024);
    if (nowKB - lastKB < minDeltaKB && lastKB - nowKB < minDeltaKB) return;
    logInfo("MEM %6d KB (%+d) after %s\n", nowKB, nowKB - lastKB, tag);
    lastKB = nowKB;
}
