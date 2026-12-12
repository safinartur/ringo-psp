#include "common.h"
#include "platformdefs.h"
#include "gettime.h"
#include "runner.h"
#include "runner_keyboard.h"
#include "runner_mouse.h"

#include "gu_renderer.h"
#include "psp_power.h"
#include "psp_diag.h"
#include "data_win.h"

#include <pspkernel.h>
#include <pspctrl.h>
#include <malloc.h>

// PSP windowing backend: input from sceCtrl; presenting frames is up to the sceGu renderer.

#define PSP_SCREEN_WIDTH 480
#define PSP_SCREEN_HEIGHT 272
#define ANALOG_DEADZONE 48
// Measured at startup in src/psp/main.c
extern int pspHeapBudgetKB;
#define PSP_HEAP_BUDGET_KB pspHeapBudgetKB

extern volatile bool pspExitRequested;
extern unsigned pspReclaimCount;
extern DataWin* pspReclaimDataWin;

static Runner* g_runner = NULL;
static int32_t g_width = PSP_SCREEN_WIDTH;
static int32_t g_height = PSP_SCREEN_HEIGHT;
static uint32_t g_prevButtons = 0;

// Ringo Ishikawa keyboard defaults: arrows to move, Z/X/C/I = buttons 1-4, Space = menu, Enter = pause/confirm
static const struct {
    uint32_t button;
    int32_t gmlKey;
} BUTTON_MAP[] = {
    { PSP_CTRL_UP,       VK_UP },
    { PSP_CTRL_DOWN,     VK_DOWN },
    { PSP_CTRL_LEFT,     VK_LEFT },
    { PSP_CTRL_RIGHT,    VK_RIGHT },
    // Same layout as the game's own gamepad defaults (controls_new_ex.ini: joy_button1=face3, joy_button2=face1,
    // joy_button3=shoulder R, joy_button_menu=shoulder L, joy_button_pause=start)
    { PSP_CTRL_SQUARE,   'Z' },      // button 1: attack
    { PSP_CTRL_CROSS,    'X' },      // button 2
    { PSP_CTRL_RTRIGGER, 'C' },      // button 3
    { PSP_CTRL_CIRCLE,   'C' },      // button 3 again, so it can be pressed without the shoulder
    { PSP_CTRL_TRIANGLE, 'I' },      // button 4 (no gamepad default in the game)
    { PSP_CTRL_LTRIGGER, VK_SPACE }, // menu
    { PSP_CTRL_SELECT,   VK_SPACE }, // menu again
    { PSP_CTRL_START,    VK_ENTER }, // pause
};

bool platformInit(int32_t reqW, int32_t reqH, const char* title, bool headless, bool fullscreen) {
    (void) fullscreen;
    (void) reqW;
    (void) reqH;
    (void) title;
    (void) headless;
    sceCtrlSetSamplingCycle(0);
    sceCtrlSetSamplingMode(PSP_CTRL_MODE_ANALOG);
    logInfo("PSP platform backend: %dx%d\n", g_width, g_height);
    return true;
}

void platformExit(void) {
}

bool platformGetWindowSize(int32_t* outW, int32_t* outH) {
    if (!outW || !outH) return false;
    *outW = g_width;
    *outH = g_height;
    return true;
}

bool platformGetScaledWindowSize(int32_t* outW, int32_t* outH) {
    return platformGetWindowSize(outW, outH);
}

void platformSetWindowSize(int32_t width, int32_t height) {
    (void) width;
    (void) height;
}

void platformInitFunctions(Runner* runner) {
    g_runner = runner;
    runner->setCursor = NULL;
    runner->currentCursor = GML_CR_DEFAULT;
}

void platformSetWindowTitle(const char* title) {
    (void) title;
}

void platformGetMousePos(double* xPos, double* yPos) {
    if (xPos) *xPos = 0.0;
    if (yPos) *yPos = 0.0;
}

uint32_t pspLowestFps = 0;
uint32_t pspSlowestFrameMs = 0;

void platformSwapBuffers(void) {
    GuRenderer_present();

    static uint32_t frames = 0;
    static uint64_t windowStart = 0;
    static uint64_t lastFrame = 0;
    static uint32_t slowestMs = 0;
    static uint32_t windows = 0;
    static Room* lastRoom = NULL;
    uint64_t now = nowNanos();
    frames++;
    if (lastFrame != 0) {
        uint32_t frameMs = (uint32_t) ((now - lastFrame) / 1000000ull);
        if (frameMs > slowestMs) slowestMs = frameMs;
    }
    lastFrame = now;

    Room* room = g_runner != NULL ? g_runner->currentRoom : NULL;
    if (room != lastRoom) {
        logInfo("PSP: [%us] room %s -> %s, heap used %d KB\n", (unsigned) pspSecondsSinceStart(), lastRoom != NULL ? lastRoom->name : "-", room != NULL ? room->name : "-", (int) (pspLiveBytes / 1024));
        lastRoom = room;
    }

    // The exact peak grew: say by how much and which game script asked for the biggest block
    if (pspPeakPending && windowStart == 0) {
        // Startup is covered by the MEM marks
        pspPeakLoggedBytes = pspLivePeakBytes;
        pspPeakRequestBytes = 0;
        pspPeakPending = false;
    }
    if (pspPeakPending) {
        int32_t peak = pspLivePeakBytes;
        logInfo("MEM: [%us] new peak %d KB (+%d KB), biggest request %u KB by %s\n", (unsigned) pspSecondsSinceStart(), (int) (peak / 1024), (int) ((peak - pspPeakLoggedBytes) / 1024),
                (unsigned) (pspPeakRequestBytes / 1024), pspPeakRequestCode != NULL ? pspPeakRequestCode : "-");
        pspPeakLoggedBytes = peak;
        pspPeakRequestBytes = 0;
        pspPeakRequestCode = NULL;
        pspPeakPending = false;
    }

    // Status line in the log every 5 seconds
    if (now - windowStart < 5000000000ull)
        return;

    extern unsigned long __malloc_max_sbrked_mem;
    struct mallinfo mi = mallinfo();
    // Blocks taken by libc itself are not seen by the wrappers: bring the exact counter back in line
    int32_t uncounted = (int32_t) mi.uordblks - pspLiveBytes;
    pspLiveBytes = (int32_t) mi.uordblks;
    if (pspLiveBytes > pspLivePeakBytes) pspLivePeakBytes = pspLiveBytes;
    if (windows == 0) pspPeakLoggedBytes = pspLivePeakBytes;
    uint32_t fps = frames / 5;
    windows++;
    // The first windows are loading, not play
    if (windows > 2) {
        if (pspLowestFps == 0 || pspLowestFps > fps) pspLowestFps = fps;
        if (slowestMs > pspSlowestFrameMs) pspSlowestFrameMs = slowestMs;
    }
    DataWin* statDw = g_runner != NULL ? g_runner->dataWin : NULL;
    pspReclaimDataWin = statDw;
    pspDiagVm = g_runner != NULL ? g_runner->vmContext : NULL;
    logInfo("PSP: %u FPS, room %s, heap used %d KB (peak %d) of %d KB, texture cache %u KB (need %u), pages read %u (%u ms), code %u KB/%u loads, masks %u KB/%u loads, reclaims %u, free outside %d KB"
            " | t=%us, slowest frame %u ms, instances %d, heap reach %d KB (peak %u), holes %d KB, uncounted %d KB, alloc failures %u, warnings %u, errors %u\n",
            (unsigned) fps, room != NULL ? room->name : "-",
            mi.uordblks / 1024, (int) (pspLivePeakBytes / 1024), PSP_HEAP_BUDGET_KB, (unsigned) (GuRenderer_cacheBytes() / 1024), (unsigned) (GuRenderer_takeNeedPeakBytes() / 1024), (unsigned) GuRenderer_diskLoads(), (unsigned) GuRenderer_takeLoadMs(),
            statDw != NULL ? (unsigned) (statDw->codeCacheBytes / 1024) : 0, statDw != NULL ? (unsigned) statDw->codeCacheLoads : 0,
            statDw != NULL ? (unsigned) (statDw->maskCacheBytes / 1024) : 0, statDw != NULL ? (unsigned) statDw->maskCacheLoads : 0,
            pspReclaimCount, (int) (sceKernelTotalFreeMemSize() / 1024),
            (unsigned) pspSecondsSinceStart(), (unsigned) slowestMs, g_runner != NULL ? (int) arrlen(g_runner->instances) : 0,
            (int) (mi.arena / 1024), (unsigned) (__malloc_max_sbrked_mem / 1024), (int) (mi.fordblks / 1024), (int) (uncounted / 1024),
            (unsigned) pspAllocFailures, (unsigned) pspLogWarnings, (unsigned) pspLogErrors);
    frames = 0;
    slowestMs = 0;
    windowStart = now;
}

void* platformGetProcAddress(const char* name) {
    (void) name;
    return NULL;
}

void pspBeforeDataWinRead(void) {
    // After sleep, data.win (kept open to load rooms on demand) must be reopened
    static uint32_t resumeSeen = 0;
    pspWaitAwake();
    if (resumeSeen != pspResumeCount && g_runner != NULL && g_runner->dataWin != NULL && g_runner->dataWin->lazyLoadFile != NULL) {
        resumeSeen = pspResumeCount;
        logInfo("PSP: Woke up from sleep (%u), t=%us\n", (unsigned) pspResumeCount, (unsigned) pspSecondsSinceStart());
        fclose(g_runner->dataWin->lazyLoadFile);
        g_runner->dataWin->lazyLoadFile = NULL;
        for (int attempt = 0; g_runner->dataWin->lazyLoadFile == NULL && 20 > attempt; attempt++) {
            if (attempt > 0) sceKernelDelayThread(100 * 1000);
            g_runner->dataWin->lazyLoadFile = fopen(pspDataWinPath, "rb");
        }
        if (g_runner->dataWin->lazyLoadFile == NULL) logError("PSP: Could not reopen %s after resume\n", pspDataWinPath);
        else logInfo("PSP: Reopened %s after resume\n", pspDataWinPath);
    }
}

bool platformHandleEvents(void) {
    pspBeforeDataWinRead();

    SceCtrlData pad;
    sceCtrlPeekBufferPositive(&pad, 1);

    uint32_t buttons = pad.Buttons;
    // The analog stick doubles as the d-pad
    if (pad.Lx < 128 - ANALOG_DEADZONE) buttons |= PSP_CTRL_LEFT;
    if (pad.Lx > 128 + ANALOG_DEADZONE) buttons |= PSP_CTRL_RIGHT;
    if (pad.Ly < 128 - ANALOG_DEADZONE) buttons |= PSP_CTRL_UP;
    if (pad.Ly > 128 + ANALOG_DEADZONE) buttons |= PSP_CTRL_DOWN;

    if (buttons != g_prevButtons && g_runner != NULL) {
        // Several buttons can share a key: a key is down while any of its buttons is held
        const size_t count = sizeof(BUTTON_MAP) / sizeof(BUTTON_MAP[0]);
        for (size_t i = 0; i < count; i++) {
            bool firstForKey = true;
            uint32_t keyButtons = 0;
            for (size_t j = 0; j < count; j++) {
                if (BUTTON_MAP[j].gmlKey != BUTTON_MAP[i].gmlKey) continue;
                if (j < i) firstForKey = false;
                keyButtons |= BUTTON_MAP[j].button;
            }
            if (!firstForKey) continue;
            bool down = (buttons & keyButtons) != 0;
            bool wasDown = (g_prevButtons & keyButtons) != 0;
            if (down && !wasDown) RunnerKeyboard_onKeyDown(g_runner->keyboard, BUTTON_MAP[i].gmlKey);
            if (!down && wasDown) RunnerKeyboard_onKeyUp(g_runner->keyboard, BUTTON_MAP[i].gmlKey);
        }
    }
    g_prevButtons = buttons;

    return pspExitRequested;
}

void platformSleepUntil(uint64_t time) {
    int64_t remaining = (int64_t) time - (int64_t) nowNanos();
    if (remaining > 1000000)
        sceKernelDelayThread((SceUInt) ((remaining - 500000) / 1000));
    while (nowNanos() < time) {
        YIELD();
    }
}
