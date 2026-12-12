#include <loop.h>

#include <pspkernel.h>
#include <pspctrl.h>
#include <psppower.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "utils.h"
#include "psp_power.h"

PSP_MODULE_INFO("Ringo", PSP_MODULE_USER, 1, 0);
PSP_MAIN_THREAD_ATTR(THREAD_ATTR_USER | THREAD_ATTR_VFPU);
// Memory budget: the whole game must fit in 23 MB so it runs on a PSP-1000 (24 MB of user memory).
//   EBOOT code/data ~2.4 MB + main stack 1 MB + heap 19 MB = ~22.4 MB.
// Textures and audio are streamed from the Memory Stick into fixed-size caches inside the heap.
// The VM recurses on script calls, so give the main thread a generous stack
PSP_MAIN_THREAD_STACK_SIZE_KB(1024);
// Ringo needs more than the 19 MB that fits a PSP-1000: take everything the console has, minus a
// reserve for thread stacks (PSP-2000/3000/PPSSPP give ~50 MB with MEMSIZE 1, a PSP-1000 ~20 MB).
#define PSP_HEAP_RESERVE_KB 1024
PSP_HEAP_SIZE_KB(-1);
PSP_HEAP_THRESHOLD_SIZE_KB(PSP_HEAP_RESERVE_KB);
int pspHeapBudgetKB = 0;
const char* pspBakedCodePath = nullptr;

// ===[ Elastic heap ]===
// When the game cannot get memory, cached data that can be read again from the Memory Stick (texture pages,
// scripts that are not running) is dropped and the allocation is retried, instead of crashing.
#include "gu_renderer.h"
#include "data_win.h"
void* __real_malloc(size_t size);
void* __real_calloc(size_t count, size_t size);
void* __real_realloc(void* ptr, size_t size);
static int pspMainThreadId = -1;
static bool pspReclaiming = false;
unsigned pspReclaimCount = 0;
DataWin* pspReclaimDataWin = nullptr;

static bool pspReclaim(void) {
    if (pspReclaiming || sceKernelGetThreadId() != pspMainThreadId) return false;
    pspReclaiming = true;
    bool freed = GuRenderer_reclaimPage();
    if (!freed && pspReclaimDataWin != nullptr) freed = DataWin_trimCodeCache(pspReclaimDataWin, 0) > 0;
    pspReclaiming = false;
    if (freed) pspReclaimCount++;
    return freed;
}

// ===[ Exact heap accounting ]===
// Every block passing through the wrappers is counted, so the journal shows the true peak, including spikes that
// last a fraction of a second (saving, entering a location). Blocks libc takes for itself bypass the wrappers;
// the status line corrects the counter from mallinfo() every few seconds.
#include <malloc.h>
#include "psp_diag.h"
#include "psp_fpu.h"
#include "vm.h"
void __real_free(void* ptr);
volatile int32_t pspLiveBytes = 0;
volatile int32_t pspLivePeakBytes = 0;
volatile bool pspPeakPending = false;
int32_t pspPeakLoggedBytes = 0;
uint32_t pspPeakRequestBytes = 0;
const char* pspPeakRequestCode = nullptr;
uint32_t pspAllocFailures = 0;
bool pspDiagArmed = false;
struct VMContext* pspDiagVm = nullptr;
#define PSP_BLOCK_OVERHEAD 4
#define PSP_PEAK_STEP_BYTES (64 * 1024)

static const char* pspCurrentScriptName(void) {
    if (pspDiagVm == nullptr || pspDiagVm->currentCallFrame == nullptr || sceKernelGetThreadId() != pspMainThreadId) return "-";
    return VM_getCurrentCallFrameCodeName(pspDiagVm);
}

static inline void pspCountBlock(void* memory, size_t requested) {
    if (memory == NULL) return;
    int32_t live = pspLiveBytes + (int32_t) malloc_usable_size(memory) + PSP_BLOCK_OVERHEAD;
    pspLiveBytes = live;
    if (pspLivePeakBytes >= live) return;
    pspLivePeakBytes = live;
    if (!pspDiagArmed || PSP_PEAK_STEP_BYTES > live - pspPeakLoggedBytes) return;
    pspPeakPending = true;
    if (requested > pspPeakRequestBytes) {
        pspPeakRequestBytes = (uint32_t) requested;
        pspPeakRequestCode = pspCurrentScriptName();
    }
}

static inline void pspUncountBlock(void* memory) {
    if (memory != NULL) pspLiveBytes -= (int32_t) malloc_usable_size(memory) + PSP_BLOCK_OVERHEAD;
}

static void pspAllocFailed(size_t size) {
    static bool reporting = false;
    if (!pspDiagArmed || reporting) return;
    pspAllocFailures++;
    if (pspAllocFailures > 20) return;
    reporting = true;
    logError("OUT OF MEMORY: %u KB wanted, heap used %d KB of %d KB, texture cache %u KB, script %s\n", (unsigned) (size / 1024), (int) (pspLiveBytes / 1024), pspHeapBudgetKB, (unsigned) (GuRenderer_cacheBytes() / 1024), pspCurrentScriptName());
    reporting = false;
}

void* __wrap_malloc(size_t size) {
    void* memory = __real_malloc(size);
    while (memory == NULL && size > 0 && pspReclaim()) memory = __real_malloc(size);
    if (memory == NULL && size > 0) pspAllocFailed(size);
    pspCountBlock(memory, size);
    return memory;
}

void* __wrap_calloc(size_t count, size_t size) {
    void* memory = __real_calloc(count, size);
    while (memory == NULL && count > 0 && size > 0 && pspReclaim()) memory = __real_calloc(count, size);
    if (memory == NULL && count > 0 && size > 0) pspAllocFailed(count * size);
    pspCountBlock(memory, count * size);
    return memory;
}

void* __wrap_realloc(void* ptr, size_t size) {
    int32_t before = ptr != NULL ? (int32_t) malloc_usable_size(ptr) + PSP_BLOCK_OVERHEAD : 0;
    void* memory = __real_realloc(ptr, size);
    while (memory == NULL && size > 0 && pspReclaim()) memory = __real_realloc(ptr, size);
    if (memory == NULL && size > 0) {
        // The old block is still there
        pspAllocFailed(size);
        return NULL;
    }
    pspLiveBytes -= before;
    pspCountBlock(memory, size);
    return memory;
}

// Texture pages are taken with memalign; the renderer handles a failure itself, so this one only counts
void* __real_memalign(size_t alignment, size_t size);
void* __wrap_memalign(size_t alignment, size_t size) {
    void* memory = __real_memalign(alignment, size);
    pspCountBlock(memory, size);
    return memory;
}

void __wrap_free(void* ptr) {
    pspUncountBlock(ptr);
    __real_free(ptr);
}

char* __wrap_strdup(const char* text) {
    size_t size = strlen(text) + 1;
    char* copy = (char*) __wrap_malloc(size);
    if (copy != NULL) memcpy(copy, text, size);
    return copy;
}

volatile bool pspExitRequested = false;

static int exitCallback(int arg1, int arg2, void* common) {
    (void) arg1;
    (void) arg2;
    (void) common;
    pspExitRequested = true;
    return 0;
}

volatile uint32_t pspResumeCount = 0;
const char* pspDataWinPath = nullptr;

volatile uint32_t pspAsleep = 0;

static int powerCallback(int unknown, int powerInfo, void* common) {
    (void) unknown;
    (void) common;
    if (powerInfo & (PSP_POWER_CB_SUSPENDING | PSP_POWER_CB_STANDBY | PSP_POWER_CB_RESUMING)) pspAsleep = 1;
    if (powerInfo & PSP_POWER_CB_RESUME_COMPLETE) {
        pspResumeCount++;
        pspAsleep = 0;
    }
    return 0;
}

void pspWaitAwake(void) {
    for (int i = 0; pspAsleep && 500 > i; i++) sceKernelDelayThread(20 * 1000);
}

static int callbackThread(SceSize args, void* argp) {
    (void) args;
    (void) argp;
    int cbid = sceKernelCreateCallback("Exit Callback", exitCallback, nullptr);
    sceKernelRegisterExitCallback(cbid);
    int powerCbid = sceKernelCreateCallback("Power Callback", powerCallback, nullptr);
    scePowerRegisterCallback(-1, powerCbid);
    sceKernelSleepThreadCB();
    return 0;
}

static void setupCallbacks(void) {
    int thid = sceKernelCreateThread("callback_thread", callbackThread, 0x11, 0xFA0, 0, nullptr);
    if (thid >= 0)
        sceKernelStartThread(thid, 0, nullptr);
}

void pspLogOpen(const char* gameDir);

int main(int argc, char* argv[]) {
    (void) argc;
    unsigned int fpuBefore = pspFpuMakeSafe();
    pspMainThreadId = sceKernelGetThreadId();
    // The heap is already reserved when main() starts; find its size by probing with one big block
    for (int kb = 64 * 1024; kb > 0; kb -= 256) {
        void* volatile probe = malloc((size_t) kb * 1024);
        if (probe != NULL) {
            *(volatile char*) probe = 0;
            free(probe);
            pspHeapBudgetKB = kb;
            break;
        }
    }
    int freeOutsideHeapKB = (int) (sceKernelMaxFreeMemSize() / 1024);
    setbuf(stderr, NULL);
    setbuf(stdout, NULL);
    setupCallbacks();
    // Homebrew starts at 222 MHz; the bytecode interpreter needs the full 333 MHz
    scePowerSetClockFrequency(333, 333, 166);

    // Installed as a folder, everything lives next to the EBOOT.PBP (ms0:/PSP/GAME/<folder>/).
    // Started from an ISO, the game files are in disc0:/PSP_GAME/USRDIR/, which is read-only,
    // so saves and journals go to PSP/RINGO_SAVE/ on the card (ef0: on a PSP Go without a card).
    char* gameDir;
    char* saveDir;
    if (strncmp(argv[0], "disc0:", 6) == 0 || strncmp(argv[0], "umd0:", 5) == 0) {
        gameDir = safeStrdup("disc0:/PSP_GAME/USRDIR/");
        const char* device = "ms0:";
        SceUID probeDir = sceIoDopen("ms0:/PSP");
        if (probeDir >= 0) sceIoDclose(probeDir);
        else device = "ef0:";
        char path[64];
        snprintf(path, sizeof(path), "%s/PSP", device);
        sceIoMkdir(path, 0777);
        snprintf(path, sizeof(path), "%s/PSP/RINGO_SAVE", device);
        sceIoMkdir(path, 0777);
        snprintf(path, sizeof(path), "%s/PSP/RINGO_SAVE/", device);
        saveDir = safeStrdup(path);
    } else {
        gameDir = safeStrdup(argv[0]);
        char* slash = strrchr(gameDir, '/');
        if (slash != nullptr)
            slash[1] = '\0';
        saveDir = safeStrdup(gameDir);
    }
    size_t dirLen = strlen(gameDir);
    pspLogOpen(saveDir);
    {
        extern unsigned long __malloc_max_sbrked_mem;
        struct mallinfo startInfo = mallinfo();
        __malloc_max_sbrked_mem = (unsigned long) startInfo.arena;
        pspLiveBytes = (int32_t) startInfo.uordblks;
        pspLivePeakBytes = pspLiveBytes;
        pspDiagArmed = true;
    }
    logInfo("PSP: heap budget %d KB, free outside heap %d KB\n", pspHeapBudgetKB, freeOutsideHeapKB);
    // Busy scenes need up to 5.5 MB of pages at once (logs 010/012); a smaller cache unpacks pages over and over
    // (5 FPS). The same console measures 19200 or 19456 KB of heap, and play peaks at about 13.6 MB with a 4 MB cache,
    // so from 18 MB of heap the cache gets 7 MB. Packed pages stay on the card: keeping them in RAM (4.3 MB) would
    // leave too little for the cache. If the heap does run out, the cache gives pages back by itself (pspReclaim).
    if (pspHeapBudgetKB >= 18 * 1024) {
        guTextureCacheLimit = 7 * 1024 * 1024;
    }
    logInfo("PSP: FPU control was 0x%08X, traps now off\n", fpuBefore);
    char* dataWinPath = (char*) safeMalloc(dirLen + sizeof("data.win"));
    memcpy(dataWinPath, gameDir, dirLen);
    memcpy(dataWinPath + dirLen, "data.win", sizeof("data.win"));

    char* bakedCodePath = (char*) safeMalloc(dirLen + sizeof("CODE.BIN"));
    memcpy(bakedCodePath, gameDir, dirLen);
    memcpy(bakedCodePath + dirLen, "CODE.BIN", sizeof("CODE.BIN"));
    pspBakedCodePath = bakedCodePath;
    // A PSP-1000 (about 17 MB of heap) gets a smaller texture cache
    // PSP-1000: the 4 MB texture cache fits now that scripts and masks stay on the card (2 MB made the room entry re-read 10x more pages)

    CommandLineArgs args = {0};

    args.exitAtFrame = -1;
#ifdef ENABLE_VM_TRACING
    args.traceBytecodeAfterFrame = 0;
#endif
    args.speedMultiplier = 1.0;
    args.fastForwardSpeed = 0.0;
    args.osType = OS_WINDOWS;
    args.profilerFramesBetween = 0;
    {
        // Diagnostic switch: a file named PROFILE.ON next to the game makes the journal list the slowest game scripts every 10 seconds
        size_t saveDirLen = strlen(saveDir);
        char* profileSwitch = (char*) safeMalloc(saveDirLen + sizeof("PROFILE.ON"));
        memcpy(profileSwitch, saveDir, saveDirLen);
        memcpy(profileSwitch + saveDirLen, "PROFILE.ON", sizeof("PROFILE.ON"));
        FILE* switchFile = fopen(profileSwitch, "rb");
        if (switchFile != nullptr) {
            fclose(switchFile);
            args.profilerFramesBetween = 300;
        }
        free(profileSwitch);
    }
    args.loadType = DATAWINLOADTYPE_LOAD_PER_CHUNK;
    args.lazyRooms = true;
    args.lazyTextures = true;
    args.lazyAudio = true;
    args.disableLogColours = true;
    args.renderer = PSP_GU;
    args.dataWinPath = dataWinPath;
    pspDataWinPath = dataWinPath;
    args.saveFolder = saveDir;

    int ret = loop(args, argv[0]);
    logInfo("PSP: main loop ended with code %d\n", ret);
    {
        extern unsigned long __malloc_max_sbrked_mem;
        logInfo("PSP: summary: played %u s, heap peak %d KB of %d KB, heap reach peak %u KB, reclaims %u, alloc failures %u, lowest FPS %u, slowest frame %u ms, warnings %u, errors %u\n",
                (unsigned) pspSecondsSinceStart(), (int) (pspLivePeakBytes / 1024), pspHeapBudgetKB, (unsigned) (__malloc_max_sbrked_mem / 1024), pspReclaimCount, (unsigned) pspAllocFailures,
                (unsigned) pspLowestFps, (unsigned) pspSlowestFrameMs, (unsigned) pspLogWarnings, (unsigned) pspLogErrors);
    }
    freeCommandLineArgs(&args);
    free(dataWinPath);
    free(gameDir);
    free(saveDir);
    sceKernelExitGame();
    return ret;
}
