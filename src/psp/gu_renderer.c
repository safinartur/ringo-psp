#include "gu_renderer.h"

#include <pspkernel.h>
#include <pspgu.h>
#include <pspdisplay.h>
#include <malloc.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <lz4.h>

#include "data_win.h"
#include "log.h"
#include "text_utils.h"
#include "utils.h"
#include "vm_builtins.h"
#include "psp_power.h"

// ===[ Constants ]===

#define SCREEN_W 480
#define SCREEN_H 272
#define FRAME_BUFFER_WIDTH 512
#define DISPLAY_LIST_BYTES (512 * 1024)
#define UTPT_VERSION 3
// How a page is stored in texturas.utpt
#define UTPT_RAW 0
#define UTPT_LZ4 1

// GML primitive kinds (pr_*)
#define PR_POINTLIST 1
#define PR_LINELIST 2
#define PR_LINESTRIP 3
#define PR_TRIANGLELIST 4
#define PR_TRIANGLESTRIP 5
#define PR_TRIANGLEFAN 6
#define MAX_PRIMITIVE_VERTICES 1024
// Quads sharing texture and GPU state are sent to the GE in one draw call
#define BATCH_VERTICES (6 * 512)

// Speech bubbles: the battle runs at 640x480, so on the 480x272 screen bubble text is drawn at 57% and becomes
// unreadable. Bubble sprites (spr_blcon*) and any text that starts inside one are enlarged together,
// from the bubble's top-left corner, back to one texel per screen pixel (crisp, no filtering). The bubble may use
// the black side margins of the screen but never moves left (that would put it under the monster); if it doesn't
// fit, the zoom is reduced. Only views drawn below 1:1 get zoomed.
#define MAX_BUBBLES 8

// ===[ Types ]===

// Through-mode vertex: texture coords in texels, positions in screen pixels
typedef struct {
    float u, v;
    uint32_t color; // ABGR
    float x, y, z;
} GuVertex;

#define GU_VERTEX_FORMAT (GU_TEXTURE_32BITF | GU_COLOR_8888 | GU_VERTEX_32BITF | GU_TRANSFORM_2D)

// One page of texturas.utpt
typedef struct {
    uint16_t width;      // buffer width in pixels
    uint16_t height;     // stored rows
    uint8_t bpp;         // 4 or 8
    uint8_t texW, texH;  // power of two size passed to sceGuTexImage
    uint8_t codec;       // UTPT_RAW or UTPT_LZ4
    uint32_t fileOffset; // where the stored (packed) page is in the file
    uint32_t storedSize; // bytes of it in the file
    uint32_t dataOffset; // offset of the pixels in the unpacked page (the palette comes first)
    uint32_t size;       // unpacked: palette + swizzled pixels
    uint8_t* memory;     // cache slot, nullptr if not loaded
    uint32_t lastUse;
    uint32_t generation; // display list generation that last referenced it
    uint32_t lastFrame;  // frame that last drew from it
} GuPage;

// A rectangle of an original data.win texture page, stored at (x, y) of a repacked page
typedef struct {
    uint16_t origPage, origX, origY, width, height, page, x, y;
} GuRegion;

typedef struct {
    int32_t width, height;
    bool exists;
} GuSurface;

// A speech bubble drawn this frame, in game coordinates, and the transform applied to it and to its text
typedef struct {
    float x0, y0, x1, y1;
    float anchorX, anchorY;
    float shiftY;
    float zoom;
} GuBubble;

typedef struct {
    Renderer base; // Must be first field for struct embedding

    char* texturesPath;
    SceUID texturesFile;
    GuPage* pages;
    uint32_t pageCount;
    GuRegion* regions;
    uint32_t regionCount;
    // Regions of each TPAG item: tpagRefs[tpagFirst[i] .. tpagFirst[i] + tpagCount[i]) are indices into regions
    uint32_t* tpagFirst;
    uint16_t* tpagCount;
    uint16_t* tpagRefs;
    uint32_t tpagMapped;

    uint32_t cacheBytes;
    uint32_t frameNo;
    uint32_t needPeakBytes; // most bytes of pages drawn from within one second, since the last status line
    uint32_t useCounter;
    uint32_t generation;
    int32_t boundPage; // -1 = untextured, -2 = unknown
    bool boundLinear;
    bool listOpen;
    uint32_t batchCount;

    // Speech bubble zoom (see BUBBLE_ZOOM)
    bool* tpagIsBubble;
    GuBubble bubbles[2][MAX_BUBBLES]; // [0] = this frame, [1] = previous frame
    uint32_t bubbleCount[2];
    const GuBubble* zoom; // transform applied by toScreen while drawing a bubble or its text, nullptr if none
    float viewW, viewH;
    int scissorX, scissorY, scissorW, scissorH; // view clip rectangle

    // View transform: screen = (game - view) * scale + offset
    float viewX, viewY;
    float scaleX, scaleY;
    float offsetX, offsetY;

    // Draws into user surfaces are skipped (no render-to-texture yet)
    bool drawingEnabled;
    GuSurface* surfaces;
    uint32_t surfaceCount;

    // GPU state shadows
    bool blendEnable;
    int32_t blendMode;
    BlendFactors blendFactors;
    bool alphaTestEnable;
    uint8_t alphaTestRef;
    bool colorWriteR, colorWriteG, colorWriteB, colorWriteA;
    bool fogEnable;
    uint32_t fogColor;

    // draw_primitive_begin/end
    int32_t primitiveKind;
    GuVertex* primitiveVertices;
    uint32_t primitiveCount;

    // Packed pages. If they all fit in guTextureStoreLimit they are read once and kept here, and the card is not
    // touched again; otherwise each page is read from the card into `packed` when needed.
    uint8_t* store;
    uint32_t storeOffset; // file offset of store[0]
    uint32_t storeBytes;
    uint8_t* packed;      // room for the largest packed page (only without the store)

    uint32_t diskLoads;
    uint32_t loadMicros;  // time spent reading and unpacking pages since the last status line
    uint32_t resumeSeen; // pspResumeCount when texturesFile was opened

    // Frame capture (debug aid, see captureFrameIfRequested)
    bool drawBuffer; // false = drawing to the buffer at VRAM offset 0
    uint32_t presentedFrames;
    uint32_t* captureFrames;
    uint32_t captureFrameCount;
} GuRenderer;

static unsigned int __attribute__((aligned(16))) displayList[DISPLAY_LIST_BYTES / 4];
static GuVertex batchVertices[BATCH_VERTICES];
static GuRenderer* activeRenderer = nullptr;

static void loadCaptureList(GuRenderer* gu);

// ===[ Helpers ]===

static inline uint32_t toGuColor(uint32_t bgr, float alpha) {
    int32_t a = (int32_t) (alpha * 255.0f + 0.5f);
    if (a < 0) a = 0;
    if (a > 255) a = 255;
    return ((uint32_t) a << 24) | (bgr & 0xFFFFFF);
}

static inline uint8_t log2Ceil(uint32_t v) {
    uint8_t l = 0;
    while ((1u << l) < v) l++;
    return l;
}

static inline void toScreen(GuRenderer* gu, float gx, float gy, float* sx, float* sy) {
    if (gu->zoom != nullptr) {
        gx = gu->zoom->anchorX + (gx - gu->zoom->anchorX) * gu->zoom->zoom;
        gy = gu->zoom->anchorY + (gy - gu->zoom->anchorY) * gu->zoom->zoom + gu->zoom->shiftY;
    }
    *sx = (gx - gu->viewX) * gu->scaleX + gu->offsetX;
    *sy = (gy - gu->viewY) * gu->scaleY + gu->offsetY;
}

// Sends the pending quads to the GE. Must run before any GPU state change.
static void flushBatch(GuRenderer* gu) {
    if (gu->batchCount == 0) return;
    GuVertex* v = (GuVertex*) sceGuGetMemory(gu->batchCount * sizeof(GuVertex));
    memcpy(v, batchVertices, gu->batchCount * sizeof(GuVertex));
    sceGuDrawArray(GU_TRIANGLES, GU_VERTEX_FORMAT, (int) gu->batchCount, nullptr, v);
    gu->batchCount = 0;
}

static void startList(GuRenderer* gu) {
    sceGuStart(GU_DIRECT, displayList);
    gu->listOpen = true;
    gu->boundPage = -2;
}

// Waits for the GE to finish everything queued so far. Pages referenced before this point can be evicted afterwards.
static void flushList(GuRenderer* gu) {
    if (!gu->listOpen) return;
    flushBatch(gu);
    sceKernelDcacheWritebackAll();
    sceGuFinish();
    sceGuSync(GU_SYNC_FINISH, GU_SYNC_WHAT_DONE);
    gu->listOpen = false;
    gu->generation++;
}

// ===[ Texture file and cache ]===

static bool loadTextureFile(GuRenderer* gu) {
    gu->resumeSeen = pspResumeCount;
    gu->texturesFile = sceIoOpen(gu->texturesPath, PSP_O_RDONLY, 0);
    if (gu->texturesFile < 0) {
        logError("GuRenderer: Failed to open %s\n", gu->texturesPath);
        return false;
    }

    uint32_t header[8];
    if (sceIoRead(gu->texturesFile, header, sizeof(header)) != (int) sizeof(header) || memcmp(header, "UTPT", 4) != 0 || header[1] != UTPT_VERSION) {
        logError("GuRenderer: %s is not a version %d texture file\n", gu->texturesPath, UTPT_VERSION);
        return false;
    }
    gu->pageCount = header[2];
    gu->regionCount = header[3];
    uint32_t offPages = header[4];
    uint32_t offRegions = header[5];
    uint32_t offBlocks = header[6];
    uint32_t blockBytes = header[7];

    uint8_t* pageTable = (uint8_t*) safeMalloc(24 * gu->pageCount);
    sceIoLseek32(gu->texturesFile, (int) offPages, PSP_SEEK_SET);
    sceIoRead(gu->texturesFile, pageTable, 24 * gu->pageCount);
    gu->pages = (GuPage*) safeCalloc(gu->pageCount, sizeof(GuPage));
    uint32_t largestPacked = 0;
    uint32_t unpackedBytes = 0;
    repeat(gu->pageCount, i) {
        const uint8_t* e = pageTable + 24 * i;
        GuPage* page = &gu->pages[i];
        memcpy(&page->width, e, 2);
        memcpy(&page->height, e + 2, 2);
        page->bpp = e[4];
        page->codec = e[7];
        memcpy(&page->fileOffset, e + 8, 4);
        memcpy(&page->storedSize, e + 12, 4);
        memcpy(&page->size, e + 16, 4);
        memcpy(&page->dataOffset, e + 20, 4);
        page->texW = log2Ceil(page->width);
        page->texH = log2Ceil(page->height);
        bool inside = page->fileOffset >= offBlocks && blockBytes >= page->storedSize && offBlocks + blockBytes - page->storedSize >= page->fileOffset;
        if (page->codec > UTPT_LZ4 || !inside || (page->codec == UTPT_RAW && page->storedSize != page->size)) {
            logError("GuRenderer: %s - bad entry for page %u\n", gu->texturesPath, (unsigned) i);
            free(pageTable);
            return false;
        }
        if (page->codec != UTPT_RAW && page->storedSize > largestPacked) largestPacked = page->storedSize;
        unpackedBytes += page->size;
    }
    free(pageTable);

    gu->regions = (GuRegion*) safeMalloc(sizeof(GuRegion) * gu->regionCount);
    sceIoLseek32(gu->texturesFile, (int) offRegions, PSP_SEEK_SET);
    sceIoRead(gu->texturesFile, gu->regions, sizeof(GuRegion) * gu->regionCount);

    // Small enough: keep every packed page in RAM, so that nothing is read from the card while playing
    if (guTextureStoreLimit >= blockBytes && blockBytes > 0) {
        int64_t before = sceKernelGetSystemTimeWide();
        gu->store = (uint8_t*) malloc(blockBytes);
        bool readOk = gu->store != nullptr && sceIoLseek32(gu->texturesFile, (int) offBlocks, PSP_SEEK_SET) == (int) offBlocks;
        // In pieces, so that one failed read does not leave megabytes unaccounted for
        for (uint32_t done = 0; readOk && blockBytes > done;) {
            uint32_t piece = blockBytes - done > 512 * 1024 ? 512 * 1024 : blockBytes - done;
            readOk = sceIoRead(gu->texturesFile, gu->store + done, piece) == (int) piece;
            done += piece;
        }
        if (readOk) {
            gu->storeOffset = offBlocks;
            gu->storeBytes = blockBytes;
            sceIoClose(gu->texturesFile);
            gu->texturesFile = -1;
            logInfo("GuRenderer: packed pages kept in RAM, %u KB read in %u ms\n", (unsigned) (blockBytes / 1024), (unsigned) ((sceKernelGetSystemTimeWide() - before) / 1000));
        } else {
            logWarn("GuRenderer: could not keep %u KB of packed pages in RAM, reading them from the card instead\n", (unsigned) (blockBytes / 1024));
            free(gu->store);
            gu->store = nullptr;
        }
    }
    if (gu->store == nullptr && largestPacked > 0) gu->packed = (uint8_t*) safeMalloc(largestPacked);

    logInfo("GuRenderer: %u KB of pages packed into %u KB, largest packed page %u KB\n", (unsigned) (unpackedBytes / 1024), (unsigned) (blockBytes / 1024), (unsigned) (largestPacked / 1024));
    logInfo("GuRenderer: %s - %u pages, %u regions\n", gu->texturesPath, gu->pageCount, gu->regionCount);
    return true;
}

// Finds the regions covering each TPAG item's source rectangle. Regions are sorted by original page.
static void mapTpagItems(GuRenderer* gu, DataWin* dw) {
    uint32_t count = dw->tpag.count;
    gu->tpagFirst = (uint32_t*) safeCalloc(count, sizeof(uint32_t));
    gu->tpagCount = (uint16_t*) safeCalloc(count, sizeof(uint16_t));
    gu->tpagMapped = count;

    int32_t maxPage = -1;
    repeat(gu->regionCount, i) {
        if ((int32_t) gu->regions[i].origPage > maxPage) maxPage = gu->regions[i].origPage;
    }
    uint32_t* pageStart = (uint32_t*) safeCalloc((size_t) (maxPage + 2), sizeof(uint32_t));
    repeat(gu->regionCount, i) pageStart[gu->regions[i].origPage + 1]++;
    for (int32_t p = 0; p <= maxPage; p++) pageStart[p + 1] += pageStart[p];

    // Two passes: count, then fill
    uint32_t total = 0;
    for (int pass = 0; pass < 2; pass++) {
        total = 0;
        repeat(count, t) {
            TexturePageItem* item = &dw->tpag.items[t];
            uint16_t n = 0;
            if (item->present && item->texturePageId >= 0 && item->texturePageId <= maxPage) {
                int32_t x0 = item->sourceX, y0 = item->sourceY;
                int32_t x1 = x0 + item->sourceWidth, y1 = y0 + item->sourceHeight;
                for (uint32_t r = pageStart[item->texturePageId]; pageStart[item->texturePageId + 1] > r; r++) {
                    GuRegion* reg = &gu->regions[r];
                    if (reg->origX >= x1 || reg->origY >= y1 || x0 >= reg->origX + reg->width || y0 >= reg->origY + reg->height) continue;
                    if (pass == 1) gu->tpagRefs[total + n] = (uint16_t) r;
                    n++;
                }
            }
            if (pass == 1) {
                gu->tpagFirst[t] = total;
                gu->tpagCount[t] = n;
            }
            total += n;
        }
        if (pass == 0) gu->tpagRefs = (uint16_t*) safeMalloc(sizeof(uint16_t) * (total > 0 ? total : 1));
    }
    free(pageStart);
    logInfo("GuRenderer: mapped %u TPAG items to %u region references\n", count, total);
}

static bool evictOne(GuRenderer* gu, bool allowCurrentGeneration) {
    int32_t victim = -1;
    repeat(gu->pageCount, i) {
        GuPage* page = &gu->pages[i];
        if (page->memory == nullptr) continue;
        if (!allowCurrentGeneration && page->generation == gu->generation) continue;
        if (victim < 0 || gu->pages[victim].lastUse > page->lastUse) victim = (int32_t) i;
    }
    if (victim < 0) return false;
    free(gu->pages[victim].memory);
    gu->pages[victim].memory = nullptr;
    gu->cacheBytes -= gu->pages[victim].size;
    return true;
}

uint32_t guTextureCacheLimit = 4 * 1024 * 1024;
uint32_t guTextureStoreLimit = 0;

bool GuRenderer_reclaimPage(void) {
    return activeRenderer != nullptr && evictOne(activeRenderer, false);
}

static bool ensurePageLoaded(GuRenderer* gu, uint32_t pageIndex) {
    GuPage* page = &gu->pages[pageIndex];
    page->lastUse = ++gu->useCounter;
    page->lastFrame = gu->frameNo;
    if (page->memory != nullptr) return true;

    uint8_t* memory = nullptr;
    while (true) {
        if (GU_TEXTURE_CACHE_BYTES >= gu->cacheBytes + page->size) {
            memory = (uint8_t*) memalign(16, page->size);
            if (memory != nullptr) break;
        }
        if (evictOne(gu, false)) continue;
        // Everything left is used by the frame being built: let the GE finish it, then those pages are free to go
        bool wasOpen = gu->listOpen;
        flushList(gu);
        if (wasOpen) startList(gu);
        if (!evictOne(gu, true)) {
            logError("GuRenderer: Out of memory loading texture page %u (%u bytes)\n", pageIndex, page->size);
            return false;
        }
    }

    int64_t before = sceKernelGetSystemTimeWide();
    const uint8_t* stored;
    if (gu->store != nullptr) {
        stored = gu->store + (page->fileOffset - gu->storeOffset);
    } else {
        // Unpacked pages are read straight into place
        uint8_t* target = page->codec == UTPT_RAW ? memory : gu->packed;
        // Handles opened before the console slept are no longer valid
        pspWaitAwake();
        if (gu->resumeSeen != pspResumeCount) {
            gu->resumeSeen = pspResumeCount;
            sceIoClose(gu->texturesFile);
            gu->texturesFile = sceIoOpen(gu->texturesPath, PSP_O_RDONLY, 0);
            logInfo("GuRenderer: Reopened %s after resume\n", gu->texturesPath);
        }
        bool readOk = false;
        for (int attempt = 0; !readOk && 20 > attempt; attempt++) {
            if (attempt > 0) {
                // A failed read right after waking: wait for the Memory Stick and reopen
                pspWaitAwake();
                sceKernelDelayThread(100 * 1000);
                if (gu->texturesFile >= 0) sceIoClose(gu->texturesFile);
                gu->texturesFile = sceIoOpen(gu->texturesPath, PSP_O_RDONLY, 0);
            }
            readOk = gu->texturesFile >= 0 && sceIoLseek32(gu->texturesFile, (int) page->fileOffset, PSP_SEEK_SET) == (int) page->fileOffset &&
                     sceIoRead(gu->texturesFile, target, page->storedSize) == (int) page->storedSize;
        }
        if (!readOk) {
            logError("GuRenderer: Short read for texture page %u\n", pageIndex);
            free(memory);
            return false;
        }
        stored = target;
    }
    if (page->codec == UTPT_LZ4) {
        if (LZ4_decompress_safe((const char*) stored, (char*) memory, (int) page->storedSize, (int) page->size) != (int) page->size) {
            logError("GuRenderer: Texture page %u does not unpack\n", pageIndex);
            free(memory);
            return false;
        }
    } else if (stored != memory) {
        memcpy(memory, stored, page->size);
    }
    gu->loadMicros += (uint32_t) (sceKernelGetSystemTimeWide() - before);
    sceKernelDcacheWritebackRange(memory, page->size);
    page->memory = memory;
    gu->cacheBytes += page->size;
    gu->diskLoads++;
    return true;
}

static void bindPage(GuRenderer* gu, int32_t pageIndex, bool linear) {
    if (gu->boundPage == pageIndex && (0 > pageIndex || gu->boundLinear == linear)) return;
    flushBatch(gu);
    gu->boundPage = pageIndex;
    gu->boundLinear = linear;
    if (0 > pageIndex) {
        sceGuDisable(GU_TEXTURE_2D);
        return;
    }
    GuPage* page = &gu->pages[pageIndex];
    sceGuEnable(GU_TEXTURE_2D);
    sceGuClutMode(GU_PSM_8888, 0, 0xFF, 0);
    sceGuClutLoad(page->bpp == 4 ? 2 : 32, page->memory);
    sceGuTexMode(page->bpp == 4 ? GU_PSM_T4 : GU_PSM_T8, 0, 0, GU_TRUE);
    sceGuTexImage(0, 1 << page->texW, 1 << page->texH, page->width, page->memory + page->dataOffset);
    sceGuTexFunc(GU_TFX_MODULATE, GU_TCC_RGBA);
    int filter = linear ? GU_LINEAR : GU_NEAREST;
    sceGuTexFilter(filter, filter);
    sceGuTexWrap(GU_CLAMP, GU_CLAMP);
}

// ===[ Drawing core ]===

static inline bool quadOffscreen(const float p[4][2]) {
    float minX = fminf(fminf(p[0][0], p[1][0]), fminf(p[2][0], p[3][0]));
    float maxX = fmaxf(fmaxf(p[0][0], p[1][0]), fmaxf(p[2][0], p[3][0]));
    float minY = fminf(fminf(p[0][1], p[1][1]), fminf(p[2][1], p[3][1]));
    float maxY = fmaxf(fmaxf(p[0][1], p[1][1]), fmaxf(p[2][1], p[3][1]));
    return 0.0f > maxX || minX > SCREEN_W || 0.0f > maxY || minY > SCREEN_H;
}

static inline uint32_t lerpColor(uint32_t a, uint32_t b, float t) {
    uint32_t out = 0;
    for (int shift = 0; 32 > shift; shift += 8) {
        float ca = (float) ((a >> shift) & 0xFF);
        float cb = (float) ((b >> shift) & 0xFF);
        out |= ((uint32_t) (ca + (cb - ca) * t + 0.5f) & 0xFF) << shift;
    }
    return out;
}

// Bilinear interpolation over a quad given as TL, TR, BL, BR
static inline void quadPoint(const float p[4][2], float u, float v, float* x, float* y) {
    float topX = p[0][0] + (p[1][0] - p[0][0]) * u, topY = p[0][1] + (p[1][1] - p[0][1]) * u;
    float botX = p[2][0] + (p[3][0] - p[2][0]) * u, botY = p[2][1] + (p[3][1] - p[2][1]) * u;
    *x = topX + (botX - topX) * v;
    *y = topY + (botY - topY) * v;
}

static inline uint32_t quadColor(const uint32_t c[4], float u, float v) {
    if (c[0] == c[1] && c[0] == c[2] && c[0] == c[3]) return c[0];
    return lerpColor(lerpColor(c[0], c[1], u), lerpColor(c[2], c[3], u), v);
}

static void emitQuad(GuRenderer* gu, const GuVertex q[4]) {
    if (gu->batchCount + 6 > BATCH_VERTICES) flushBatch(gu);
    GuVertex* v = &batchVertices[gu->batchCount];
    v[0] = q[0]; v[1] = q[1]; v[2] = q[2];
    v[3] = q[1]; v[4] = q[3]; v[5] = q[2];
    gu->batchCount += 6;
}

// Draws the part [rx0, rx1] x [ry0, ry1] of a TPAG item's source rectangle (source-local coordinates) onto the screen quad
// p (TL, TR, BL, BR), with per-corner colours c (ABGR, same order). Each stored region inside the rectangle becomes one quad.
static void drawTpagRegion(GuRenderer* gu, int32_t tpagIndex, float rx0, float ry0, float rx1, float ry1, const float p[4][2], const uint32_t c[4]) {
    if (!gu->drawingEnabled) return;
    if (0 > tpagIndex || (uint32_t) tpagIndex >= gu->tpagMapped) return;
    if (rx1 <= rx0 || ry1 <= ry0) return;
    if (quadOffscreen(p)) return;

    TexturePageItem* item = &gu->base.dataWin->tpag.items[tpagIndex];
    float invW = 1.0f / (rx1 - rx0);
    float invH = 1.0f / (ry1 - ry0);
    // Nearest sampling drops whole rows and columns when shrinking (the battle screen is drawn at 57%), so use
    // linear filtering whenever a texel ends up smaller than a screen pixel
    float pixelsPerTexelX = hypotf(p[1][0] - p[0][0], p[1][1] - p[0][1]) * invW;
    float pixelsPerTexelY = hypotf(p[2][0] - p[0][0], p[2][1] - p[0][1]) * invH;
    bool linear = gu->base.texFilter || 0.99f > pixelsPerTexelX || 0.99f > pixelsPerTexelY;
    uint32_t first = gu->tpagFirst[tpagIndex];
    repeat(gu->tpagCount[tpagIndex], k) {
        GuRegion* reg = &gu->regions[gu->tpagRefs[first + k]];
        // Region in the item's source-local coordinates
        float qx0 = (float) reg->origX - (float) item->sourceX;
        float qy0 = (float) reg->origY - (float) item->sourceY;
        float ix0 = fmaxf(rx0, qx0), iy0 = fmaxf(ry0, qy0);
        float ix1 = fminf(rx1, qx0 + (float) reg->width), iy1 = fminf(ry1, qy0 + (float) reg->height);
        if (ix0 >= ix1 || iy0 >= iy1) continue;

        if (!ensurePageLoaded(gu, reg->page)) continue;
        gu->pages[reg->page].generation = gu->generation;
        bindPage(gu, reg->page, linear);

        float u0 = (ix0 - rx0) * invW, u1 = (ix1 - rx0) * invW;
        float v0 = (iy0 - ry0) * invH, v1 = (iy1 - ry0) * invH;
        float tu0 = (float) reg->x + (ix0 - qx0), tu1 = (float) reg->x + (ix1 - qx0);
        float tv0 = (float) reg->y + (iy0 - qy0), tv1 = (float) reg->y + (iy1 - qy0);

        GuVertex q[4];
        const float us[4] = { u0, u1, u0, u1 };
        const float vs[4] = { v0, v0, v1, v1 };
        const float tus[4] = { tu0, tu1, tu0, tu1 };
        const float tvs[4] = { tv0, tv0, tv1, tv1 };
        repeat(4, j) {
            quadPoint(p, us[j], vs[j], &q[j].x, &q[j].y);
            q[j].z = 0.0f;
            q[j].u = tus[j];
            q[j].v = tvs[j];
            q[j].color = quadColor(c, us[j], vs[j]);
        }
        emitQuad(gu, q);
    }
}

static void drawUntexturedQuad(GuRenderer* gu, const float p[4][2], const uint32_t c[4]) {
    if (!gu->drawingEnabled || quadOffscreen(p)) return;
    bindPage(gu, -1, false);
    GuVertex q[4];
    repeat(4, j) {
        q[j].x = p[j][0];
        q[j].y = p[j][1];
        q[j].z = 0.0f;
        q[j].u = q[j].v = 0.0f;
        q[j].color = c[j];
    }
    emitQuad(gu, q);
}

// Game-space quad (TL, TR, BL, BR) to screen
static void quadToScreen(GuRenderer* gu, const float g[4][2], float s[4][2]) {
    repeat(4, j) toScreen(gu, g[j][0], g[j][1], &s[j][0], &s[j][1]);
}

// Builds the game-space quad for a local rectangle transformed by scale, then rotation around (px, py), then translation
static void transformedQuad(float lx0, float ly0, float lx1, float ly1, float x, float y, float xscale, float yscale, float angleDeg, float g[4][2]) {
    const float lxs[4] = { lx0, lx1, lx0, lx1 };
    const float lys[4] = { ly0, ly0, ly1, ly1 };
    float rad = angleDeg * ((float) M_PI / 180.0f);
    float cs = cosf(rad), sn = sinf(rad);
    repeat(4, j) {
        float X = lxs[j] * xscale, Y = lys[j] * yscale;
        // GameMaker angles are counter-clockwise with Y pointing down
        g[j][0] = x + cs * X + sn * Y;
        g[j][1] = y - sn * X + cs * Y;
    }
}

// ===[ Vtable: lifecycle ]===

static void guInit(Renderer* renderer, DataWin* dataWin) {
    GuRenderer* gu = (GuRenderer*) renderer;
    renderer->dataWin = dataWin;
    renderer->drawColor = 0xFFFFFF;
    renderer->drawAlpha = 1.0f;
    renderer->drawFont = -1;
    renderer->drawHalign = 0;
    renderer->drawValign = 0;
    renderer->circlePrecision = 24;
    Matrix4f_identity(&renderer->gmlMatrices[MATRIX_WORLD]);

    if (loadTextureFile(gu)) {
        mapTpagItems(gu, dataWin);
    } else {
        gu->tpagMapped = 0;
    }
    loadCaptureList(gu);

    // Speech bubble sprites (see the comment on MAX_BUBBLES)
    gu->tpagIsBubble = (bool*) safeCalloc(dataWin->tpag.count > 0 ? dataWin->tpag.count : 1, sizeof(bool));
    repeat(dataWin->sprt.count, i) {
        Sprite* sprite = &dataWin->sprt.sprites[i];
        if (!sprite->present || sprite->name == nullptr || strncmp(sprite->name, "spr_blcon", 9) != 0) continue;
        repeat(sprite->textureCount, j) {
            int32_t t = sprite->tpagIndices[j];
            if (t >= 0 && (uint32_t) t < dataWin->tpag.count) gu->tpagIsBubble[t] = true;
        }
    }

    sceGuInit();
    startList(gu);
    sceGuDrawBuffer(GU_PSM_8888, (void*) 0, FRAME_BUFFER_WIDTH);
    sceGuDispBuffer(SCREEN_W, SCREEN_H, (void*) (FRAME_BUFFER_WIDTH * SCREEN_H * 4), FRAME_BUFFER_WIDTH);
    sceGuOffset(2048 - (SCREEN_W / 2), 2048 - (SCREEN_H / 2));
    sceGuViewport(2048, 2048, SCREEN_W, SCREEN_H);
    sceGuScissor(0, 0, SCREEN_W, SCREEN_H);
    sceGuEnable(GU_SCISSOR_TEST);
    sceGuDisable(GU_DEPTH_TEST);
    sceGuDisable(GU_CULL_FACE);
    sceGuShadeModel(GU_SMOOTH);
    sceGuEnable(GU_BLEND);
    sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0);
    sceGuDisable(GU_ALPHA_TEST);
    sceGuClearColor(0xFF000000);
    sceGuClear(GU_COLOR_BUFFER_BIT);
    flushList(gu);
    sceDisplayWaitVblankStart();
    sceGuDisplay(GU_TRUE);

    logInfo("GuRenderer: Initialized (%u KB texture cache)\n", (unsigned) (GU_TEXTURE_CACHE_BYTES / 1024));
}

static void guDestroy(Renderer* renderer) {
    VMBuiltins_resetD3D(renderer);
    GuRenderer* gu = (GuRenderer*) renderer;
    flushList(gu);
    sceGuTerm();
    if (gu->texturesFile >= 0) sceIoClose(gu->texturesFile);
    repeat(gu->pageCount, i) free(gu->pages[i].memory);
    free(gu->pages);
    free(gu->store);
    free(gu->packed);
    free(gu->regions);
    free(gu->tpagFirst);
    free(gu->tpagCount);
    free(gu->tpagRefs);
    free(gu->surfaces);
    free(gu->primitiveVertices);
    free(gu->texturesPath);
    free(gu->captureFrames);
    free(gu->tpagIsBubble);
    if (activeRenderer == gu) activeRenderer = nullptr;
    free(gu);
}

static void guBeginFrame(Renderer* renderer, MAYBE_UNUSED int32_t gameW, MAYBE_UNUSED int32_t gameH, MAYBE_UNUSED int32_t windowW, MAYBE_UNUSED int32_t windowH) {
    GuRenderer* gu = (GuRenderer*) renderer;
    // A frame that was built but never presented (room change) is simply dropped
    flushList(gu);
    startList(gu);
    // Texture need: bytes of all pages drawn from during the last second (30 frames)
    gu->frameNo++;
    uint32_t need = 0;
    repeat(gu->pageCount, i) {
        if (gu->pages[i].lastFrame != 0 && 30 >= gu->frameNo - gu->pages[i].lastFrame) need += gu->pages[i].size;
    }
    if (need > gu->needPeakBytes) gu->needPeakBytes = need;
    gu->drawingEnabled = true;
    memcpy(gu->bubbles[1], gu->bubbles[0], sizeof(gu->bubbles[0]));
    gu->bubbleCount[1] = gu->bubbleCount[0];
    gu->bubbleCount[0] = 0;
    gu->zoom = nullptr;
    sceGuScissor(0, 0, SCREEN_W, SCREEN_H);
    sceGuClearColor(0xFF000000);
    sceGuClear(GU_COLOR_BUFFER_BIT);
}

static void guEndFrameInit(MAYBE_UNUSED Renderer* renderer) {}
static void guEndFrameEnd(MAYBE_UNUSED Renderer* renderer) {}

// Debug aid: if capturas.txt (one frame number per line) exists next to data.win, those frames are saved as
// captura_<frame>.bmp in the same folder
static void captureFrameIfRequested(GuRenderer* gu) {
    if (gu->captureFrames == nullptr) return;
    uint32_t frame = gu->presentedFrames;
    bool wanted = false;
    repeat(gu->captureFrameCount, i) wanted |= gu->captureFrames[i] == frame;
    if (!wanted) return;

    const uint32_t* vram = (const uint32_t*) (0x44000000 + (gu->drawBuffer ? FRAME_BUFFER_WIDTH * SCREEN_H * 4 : 0));
    uint32_t rowBytes = SCREEN_W * 3;
    uint32_t imageBytes = rowBytes * SCREEN_H;
    uint8_t header[54] = { 'B', 'M' };
    uint32_t fileSize = 54 + imageBytes, dataOffset = 54, infoSize = 40, width = SCREEN_W, height = SCREEN_H;
    uint16_t planes = 1, bits = 24;
    memcpy(header + 2, &fileSize, 4);
    memcpy(header + 10, &dataOffset, 4);
    memcpy(header + 14, &infoSize, 4);
    memcpy(header + 18, &width, 4);
    memcpy(header + 22, &height, 4);
    memcpy(header + 26, &planes, 2);
    memcpy(header + 28, &bits, 2);
    memcpy(header + 34, &imageBytes, 4);

    uint8_t* row = (uint8_t*) safeMalloc(rowBytes);
    size_t dirLen = strlen(gu->texturesPath) - strlen("texturas.utpt");
    char path[256];
    snprintf(path, sizeof(path), "%.*scaptura_%lu.bmp", (int) dirLen, gu->texturesPath, (unsigned long) frame);
    SceUID fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
    if (fd >= 0) {
        sceIoWrite(fd, header, sizeof(header));
        for (int32_t y = SCREEN_H - 1; y >= 0; y--) {
            repeat(SCREEN_W, x) {
                uint32_t px = vram[y * FRAME_BUFFER_WIDTH + x]; // ABGR
                row[x * 3 + 0] = (uint8_t) (px >> 16);
                row[x * 3 + 1] = (uint8_t) (px >> 8);
                row[x * 3 + 2] = (uint8_t) px;
            }
            sceIoWrite(fd, row, rowBytes);
        }
        sceIoClose(fd);
        logInfo("GuRenderer: Saved %s\n", path);
    }
    free(row);
}

static void loadCaptureList(GuRenderer* gu) {
    size_t dirLen = strlen(gu->texturesPath) - strlen("texturas.utpt");
    char path[256];
    snprintf(path, sizeof(path), "%.*scapturas.txt", (int) dirLen, gu->texturesPath);
    SceUID fd = sceIoOpen(path, PSP_O_RDONLY, 0);
    if (fd < 0) return;
    char text[512];
    int n = sceIoRead(fd, text, sizeof(text) - 1);
    sceIoClose(fd);
    if (n <= 0) return;
    text[n] = '\0';
    char* p = text;
    while (*p != '\0') {
        char* end;
        unsigned long frame = strtoul(p, &end, 10);
        if (end == p) {
            p++;
            continue;
        }
        gu->captureFrames = (uint32_t*) safeRealloc(gu->captureFrames, (gu->captureFrameCount + 1) * sizeof(uint32_t));
        gu->captureFrames[gu->captureFrameCount++] = (uint32_t) frame;
        p = end;
    }
    logInfo("GuRenderer: %u frames to capture from %s\n", gu->captureFrameCount, path);
}

void GuRenderer_present(void) {
    GuRenderer* gu = activeRenderer;
    if (gu == nullptr || !gu->listOpen) return;
    flushList(gu);
    captureFrameIfRequested(gu);
    sceGuSwapBuffers();
    gu->drawBuffer = !gu->drawBuffer;
    gu->presentedFrames++;
}

// Fits a w x h game area into the 480x272 screen, keeping the aspect ratio, and clips drawing to it
static void fitToScreen(GuRenderer* gu, int32_t w, int32_t h) {
    if (0 >= w || 0 >= h) {
        w = SCREEN_W;
        h = SCREEN_H;
    }
    float s = fminf((float) SCREEN_W / (float) w, (float) SCREEN_H / (float) h);
    gu->scaleX = gu->scaleY = s;
    gu->offsetX = ((float) SCREEN_W - (float) w * s) * 0.5f;
    gu->offsetY = ((float) SCREEN_H - (float) h * s) * 0.5f;
    gu->viewW = (float) w;
    gu->viewH = (float) h;
    gu->scissorX = (int) (gu->offsetX + 0.5f);
    gu->scissorY = (int) (gu->offsetY + 0.5f);
    gu->scissorW = (int) ((float) w * s + 0.5f);
    gu->scissorH = (int) ((float) h * s + 0.5f);
    if (gu->listOpen) {
        flushBatch(gu);
        sceGuScissor(gu->scissorX, gu->scissorY, gu->scissorW, gu->scissorH);
    }
}

// Speech bubbles may spill into the black margins: lift the view clip while drawing one, then restore it
static void setFullScreenClip(GuRenderer* gu, bool full) {
    if (!gu->listOpen) return;
    flushBatch(gu);
    if (full) sceGuScissor(0, 0, SCREEN_W, SCREEN_H);
    else sceGuScissor(gu->scissorX, gu->scissorY, gu->scissorW, gu->scissorH);
}

static void guBeginView(Renderer* renderer, int32_t viewX, int32_t viewY, int32_t viewW, int32_t viewH, MAYBE_UNUSED int32_t portX, MAYBE_UNUSED int32_t portY, MAYBE_UNUSED int32_t portW, MAYBE_UNUSED int32_t portH, MAYBE_UNUSED float viewAngle) {
    GuRenderer* gu = (GuRenderer*) renderer;
    gu->viewX = (float) viewX;
    gu->viewY = (float) viewY;
    fitToScreen(gu, viewW, viewH);
}

static void guEndView(MAYBE_UNUSED Renderer* renderer) {}
static void guApplyProjection(MAYBE_UNUSED Renderer* renderer, MAYBE_UNUSED const Matrix4f* viewMatrix, MAYBE_UNUSED const Matrix4f* projectionMatrix) {}

static void guSetGuiProjection(Renderer* renderer, int32_t guiW, int32_t guiH, MAYBE_UNUSED int32_t portW, MAYBE_UNUSED int32_t portH, MAYBE_UNUSED bool renderingToUserSurface) {
    GuRenderer* gu = (GuRenderer*) renderer;
    fitToScreen(gu, guiW, guiH);
}

static void guBeginGUI(Renderer* renderer, int32_t guiW, int32_t guiH, MAYBE_UNUSED int32_t portX, MAYBE_UNUSED int32_t portY, int32_t portW, int32_t portH, MAYBE_UNUSED int32_t targetSurfaceId) {
    GuRenderer* gu = (GuRenderer*) renderer;
    gu->viewX = 0.0f;
    gu->viewY = 0.0f;
    gu->drawingEnabled = true;
    guSetGuiProjection(renderer, guiW, guiH, portW, portH, false);
}

static void guEndGUI(MAYBE_UNUSED Renderer* renderer) {}

// ===[ Speech bubbles ]===

// Remembers a bubble drawn this frame and works out its zoom (see the comment on MAX_BUBBLES).
// Returns nullptr when the view is already drawn at 1:1 or larger.
static const GuBubble* recordBubble(GuRenderer* gu, float x0, float y0, float x1, float y1) {
    if (gu->scaleX >= 0.99f || gu->bubbleCount[0] >= MAX_BUBBLES) return nullptr;
    GuBubble* b = &gu->bubbles[0][gu->bubbleCount[0]++];
    b->x0 = fminf(x0, x1);
    b->y0 = fminf(y0, y1);
    b->x1 = fmaxf(x0, x1);
    b->y1 = fmaxf(y0, y1);
    b->anchorX = b->x0;
    b->anchorY = b->y0;

    // Screen-space size at the normal scale, and how far it may grow to the right edge of the screen
    float screenLeft = (b->x0 - gu->viewX) * gu->scaleX + gu->offsetX;
    float screenTop = (b->y0 - gu->viewY) * gu->scaleY + gu->offsetY;
    float screenW = (b->x1 - b->x0) * gu->scaleX;
    float screenH = (b->y1 - b->y0) * gu->scaleY;
    float zoom = 1.0f / gu->scaleX;
    if (screenW > 0.0f && screenLeft + screenW * zoom > SCREEN_W) zoom = ((float) SCREEN_W - screenLeft) / screenW;
    if (zoom < 1.0f) zoom = 1.0f;
    b->zoom = zoom;

    // Growing downwards past the bottom of the screen: move it up instead (never above the top)
    float bottom = screenTop + screenH * zoom;
    b->shiftY = bottom > SCREEN_H ? -fminf(bottom - (float) SCREEN_H, fmaxf(screenTop, 0.0f)) / gu->scaleY : 0.0f;
    return b;
}

// The bubble (this frame's, else last frame's) that contains a point, for text drawn inside it
static const GuBubble* findBubble(GuRenderer* gu, float x, float y) {
    for (int list = 0; 2 > list; list++) {
        repeat(gu->bubbleCount[list], i) {
            const GuBubble* b = &gu->bubbles[list][i];
            if (x >= b->x0 && x <= b->x1 && y >= b->y0 && y <= b->y1) return b;
        }
    }
    return nullptr;
}

// ===[ Vtable: sprites ]===

static void guDrawSprite(Renderer* renderer, int32_t tpagIndex, float x, float y, float originX, float originY, float xscale, float yscale, float angleDeg, uint32_t color, float alpha) {
    GuRenderer* gu = (GuRenderer*) renderer;
    DataWin* dw = renderer->dataWin;
    if (0 > tpagIndex || (uint32_t) tpagIndex >= dw->tpag.count) return;
    TexturePageItem* item = &dw->tpag.items[tpagIndex];

    // The source rectangle sits at (targetX, targetY) inside the sprite's bounding box
    float lx0 = (float) item->targetX - originX;
    float ly0 = (float) item->targetY - originY;
    float g[4][2], s[4][2];
    transformedQuad(lx0, ly0, lx0 + (float) item->targetWidth, ly0 + (float) item->targetHeight, x, y, xscale, yscale, angleDeg, g);

    const GuBubble* bubble = nullptr;
    if (gu->tpagIsBubble != nullptr && (uint32_t) tpagIndex < gu->tpagMapped && gu->tpagIsBubble[tpagIndex] && angleDeg == 0.0f) {
        float bx0 = x - originX * xscale, by0 = y - originY * yscale;
        bubble = recordBubble(gu, bx0, by0, bx0 + (float) item->boundingWidth * xscale, by0 + (float) item->boundingHeight * yscale);
    }
    gu->zoom = bubble;
    quadToScreen(gu, g, s);
    gu->zoom = nullptr;

    uint32_t c = toGuColor(color, alpha);
    const uint32_t cs[4] = { c, c, c, c };
    if (bubble != nullptr) setFullScreenClip(gu, true);
    drawTpagRegion(gu, tpagIndex, 0.0f, 0.0f, (float) item->sourceWidth, (float) item->sourceHeight, s, cs);
    if (bubble != nullptr) setFullScreenClip(gu, false);
}

static void drawSpritePartCorners(Renderer* renderer, int32_t tpagIndex, float srcOffX, float srcOffY, float srcW, float srcH, float x, float y, float xscale, float yscale, float angleDeg, float pivotX, float pivotY, const uint32_t cs[4]) {
    GuRenderer* gu = (GuRenderer*) renderer;
    if (0 > tpagIndex || (uint32_t) tpagIndex >= renderer->dataWin->tpag.count) return;

    // Unrotated corners, then rotate around the pivot
    float g[4][2];
    transformedQuad(0.0f, 0.0f, srcW, srcH, x, y, xscale, yscale, 0.0f, g);
    if (angleDeg != 0.0f) {
        float rad = angleDeg * ((float) M_PI / 180.0f);
        float cs0 = cosf(rad), sn = sinf(rad);
        repeat(4, j) {
            float dx = g[j][0] - pivotX, dy = g[j][1] - pivotY;
            g[j][0] = pivotX + cs0 * dx + sn * dy;
            g[j][1] = pivotY - sn * dx + cs0 * dy;
        }
    }
    float s[4][2];
    quadToScreen(gu, g, s);
    drawTpagRegion(gu, tpagIndex, srcOffX, srcOffY, srcOffX + srcW, srcOffY + srcH, s, cs);
}

static void guDrawSpritePart(Renderer* renderer, int32_t tpagIndex, float srcOffX, float srcOffY, float srcW, float srcH, float x, float y, float xscale, float yscale, float angleDeg, float pivotX, float pivotY, uint32_t color, float alpha) {
    uint32_t c = toGuColor(color, alpha);
    const uint32_t cs[4] = { c, c, c, c };
    drawSpritePartCorners(renderer, tpagIndex, srcOffX, srcOffY, srcW, srcH, x, y, xscale, yscale, angleDeg, pivotX, pivotY, cs);
}

// GameMaker corner colours go TL, TR, BR, BL; quads here are TL, TR, BL, BR
static void guDrawSpritePartColor(Renderer* renderer, int32_t tpagIndex, float srcOffX, float srcOffY, float srcW, float srcH, float x, float y, float xscale, float yscale, float angleDeg, float pivotX, float pivotY, uint32_t color1, uint32_t color2, uint32_t color3, uint32_t color4, float alpha) {
    const uint32_t cs[4] = { toGuColor(color1, alpha), toGuColor(color2, alpha), toGuColor(color4, alpha), toGuColor(color3, alpha) };
    drawSpritePartCorners(renderer, tpagIndex, srcOffX, srcOffY, srcW, srcH, x, y, xscale, yscale, angleDeg, pivotX, pivotY, cs);
}

static void guDrawSpritePos(Renderer* renderer, int32_t tpagIndex, float x1, float y1, float x2, float y2, float x3, float y3, float x4, float y4, float alpha) {
    GuRenderer* gu = (GuRenderer*) renderer;
    DataWin* dw = renderer->dataWin;
    if (0 > tpagIndex || (uint32_t) tpagIndex >= dw->tpag.count) return;
    TexturePageItem* item = &dw->tpag.items[tpagIndex];

    // The quad covers the whole bounding box; in source-local coordinates that starts at -targetX
    const float g[4][2] = { { x1, y1 }, { x2, y2 }, { x4, y4 }, { x3, y3 } };
    float s[4][2];
    quadToScreen(gu, g, s);
    uint32_t c = toGuColor(0xFFFFFF, alpha);
    const uint32_t cs[4] = { c, c, c, c };
    drawTpagRegion(gu, tpagIndex, -(float) item->targetX, -(float) item->targetY,
                   (float) item->boundingWidth - (float) item->targetX, (float) item->boundingHeight - (float) item->targetY, s, cs);
}

static void guDrawSpriteTiled(Renderer* renderer, int32_t tpagIndex, float originX, float originY, float x, float y, float xscale, float yscale, bool tileX, bool tileY, float roomW, float roomH, uint32_t color, float alpha) {
    DataWin* dw = renderer->dataWin;
    if (0 > tpagIndex || (uint32_t) tpagIndex >= dw->tpag.count) return;
    TexturePageItem* item = &dw->tpag.items[tpagIndex];

    float axScale = fabsf(xscale), ayScale = fabsf(yscale);
    float tileW = (float) item->boundingWidth * axScale;
    float tileH = (float) item->boundingHeight * ayScale;
    if (0 >= tileW || 0 >= tileH) return;

    float startX, endX, startY, endY;
    if (tileX) {
        startX = fmodf(x - originX * axScale, tileW);
        if (startX > 0) startX -= tileW;
        endX = roomW;
    } else {
        startX = x - originX * axScale;
        endX = startX + tileW;
    }
    if (tileY) {
        startY = fmodf(y - originY * ayScale, tileH);
        if (startY > 0) startY -= tileH;
        endY = roomH;
    } else {
        startY = y - originY * ayScale;
        endY = startY + tileH;
    }

    int32_t tilesX = tileX ? ((int32_t) ((endX - startX) / tileW) + 1) : 1;
    int32_t tilesY = tileY ? ((int32_t) ((endY - startY) / tileH) + 1) : 1;
    repeat(tilesY, iy) {
        float dy = startY + (float) iy * tileH;
        if (dy >= endY) break;
        repeat(tilesX, ix) {
            float dx = startX + (float) ix * tileW;
            if (dx >= endX) break;
            // Same placement as drawSprite with the origin folded into the tile position
            guDrawSprite(renderer, tpagIndex, dx + originX * axScale, dy + originY * ayScale, originX, originY, xscale, yscale, 0.0f, color, alpha);
        }
    }
}

static void guDrawTiledPart(Renderer* renderer, int32_t tpagIndex, int32_t srcX, int32_t srcY, int32_t srcW, int32_t srcH, float dstX, float dstY, float dstW, float dstH, uint32_t color, float alpha) {
    if (0 > tpagIndex || (uint32_t) tpagIndex >= renderer->dataWin->tpag.count) return;
    if (0 >= srcW || 0 >= srcH) return;
    int32_t tilesY = (int32_t) (dstH / (float) srcH) + 2;
    int32_t tilesX = (int32_t) (dstW / (float) srcW) + 2;
    repeat(tilesY, iy) {
        float rowY = dstY + (float) iy * (float) srcH;
        if (rowY >= dstY + dstH) break;
        float rowH = fminf((float) srcH, dstY + dstH - rowY);
        repeat(tilesX, ix) {
            float colX = dstX + (float) ix * (float) srcW;
            if (colX >= dstX + dstW) break;
            float colW = fminf((float) srcW, dstX + dstW - colX);
            guDrawSpritePart(renderer, tpagIndex, (float) srcX, (float) srcY, colW, rowH, colX, rowY, 1.0f, 1.0f, 0.0f, 0.0f, 0.0f, color, alpha);
        }
    }
}

static void guDrawTile(Renderer* renderer, RoomTile* tile, float offsetX, float offsetY) {
    int32_t tpagIndex = Renderer_resolveObjectTPAGIndex(renderer->dataWin, tile);
    if (0 > tpagIndex) return;
    TexturePageItem* item = &renderer->dataWin->tpag.items[tpagIndex];

    // Tile source coordinates are in the background's bounding box; clamp them to the stored content
    int32_t srcX = tile->sourceX, srcY = tile->sourceY;
    int32_t srcW = (int32_t) tile->width, srcH = (int32_t) tile->height;
    float drawX = (float) tile->x + offsetX;
    float drawY = (float) tile->y + offsetY;
    if (item->targetX > srcX) {
        int32_t clip = item->targetX - srcX;
        drawX += (float) clip * tile->scaleX;
        srcW -= clip;
        srcX = item->targetX;
    }
    if (item->targetY > srcY) {
        int32_t clip = item->targetY - srcY;
        drawY += (float) clip * tile->scaleY;
        srcH -= clip;
        srcY = item->targetY;
    }
    int32_t right = item->targetX + item->sourceWidth;
    int32_t bottom = item->targetY + item->sourceHeight;
    if (srcX + srcW > right) srcW = right - srcX;
    if (srcY + srcH > bottom) srcH = bottom - srcY;
    if (0 >= srcW || 0 >= srcH) return;

    guDrawSpritePart(renderer, tpagIndex, (float) (srcX - item->targetX), (float) (srcY - item->targetY), (float) srcW, (float) srcH,
                     drawX, drawY, tile->scaleX, tile->scaleY, 0.0f, 0.0f, 0.0f, tile->color & 0xFFFFFF, tile->alpha);
}

// ===[ Vtable: shapes ]===

static void guDrawRectangleColor(Renderer* renderer, float x1, float y1, float x2, float y2, uint32_t color1, uint32_t color2, uint32_t color3, uint32_t color4, float alpha, bool outline) {
    GuRenderer* gu = (GuRenderer*) renderer;
    if (outline) {
        // One game pixel wide edges
        uint32_t top[4] = { toGuColor(color1, alpha), toGuColor(color2, alpha), toGuColor(color1, alpha), toGuColor(color2, alpha) };
        uint32_t bottom[4] = { toGuColor(color4, alpha), toGuColor(color3, alpha), toGuColor(color4, alpha), toGuColor(color3, alpha) };
        uint32_t left[4] = { toGuColor(color1, alpha), toGuColor(color1, alpha), toGuColor(color4, alpha), toGuColor(color4, alpha) };
        uint32_t right[4] = { toGuColor(color2, alpha), toGuColor(color2, alpha), toGuColor(color3, alpha), toGuColor(color3, alpha) };
        const float edges[4][4] = {
            { x1, y1, x2 + 1.0f, y1 + 1.0f },
            { x1, y2, x2 + 1.0f, y2 + 1.0f },
            { x1, y1 + 1.0f, x1 + 1.0f, y2 },
            { x2, y1 + 1.0f, x2 + 1.0f, y2 },
        };
        const uint32_t* colors[4] = { top, bottom, left, right };
        repeat(4, e) {
            const float g[4][2] = { { edges[e][0], edges[e][1] }, { edges[e][2], edges[e][1] }, { edges[e][0], edges[e][3] }, { edges[e][2], edges[e][3] } };
            float s[4][2];
            quadToScreen(gu, g, s);
            drawUntexturedQuad(gu, s, colors[e]);
        }
        return;
    }
    const float g[4][2] = { { x1, y1 }, { x2, y1 }, { x1, y2 }, { x2, y2 } };
    float s[4][2];
    quadToScreen(gu, g, s);
    const uint32_t cs[4] = { toGuColor(color1, alpha), toGuColor(color2, alpha), toGuColor(color4, alpha), toGuColor(color3, alpha) };
    drawUntexturedQuad(gu, s, cs);
}

static void guDrawRectangle(Renderer* renderer, float x1, float y1, float x2, float y2, uint32_t color, float alpha, bool outline) {
    guDrawRectangleColor(renderer, x1, y1, x2, y2, color, color, color, color, alpha, outline);
}

static void guDrawLineColor(Renderer* renderer, float x1, float y1, float x2, float y2, float width, uint32_t color1, uint32_t color2, float alpha) {
    GuRenderer* gu = (GuRenderer*) renderer;
    float dx = x2 - x1, dy = y2 - y1;
    float len = sqrtf(dx * dx + dy * dy);
    if (len <= 0.0f) return;
    float half = fmaxf(width, 1.0f) * 0.5f;
    float nx = -dy / len * half, ny = dx / len * half;
    const float g[4][2] = { { x1 + nx, y1 + ny }, { x2 + nx, y2 + ny }, { x1 - nx, y1 - ny }, { x2 - nx, y2 - ny } };
    float s[4][2];
    quadToScreen(gu, g, s);
    uint32_t c1 = toGuColor(color1, alpha), c2 = toGuColor(color2, alpha);
    const uint32_t cs[4] = { c1, c2, c1, c2 };
    drawUntexturedQuad(gu, s, cs);
}

static void guDrawLine(Renderer* renderer, float x1, float y1, float x2, float y2, float width, uint32_t color, float alpha) {
    guDrawLineColor(renderer, x1, y1, x2, y2, width, color, color, alpha);
}

static void guDrawTriangle(Renderer* renderer, float x1, float y1, float x2, float y2, float x3, float y3, uint32_t color1, uint32_t color2, uint32_t color3, float alpha, bool outline) {
    GuRenderer* gu = (GuRenderer*) renderer;
    if (outline) {
        guDrawLineColor(renderer, x1, y1, x2, y2, 1.0f, color1, color2, alpha);
        guDrawLineColor(renderer, x2, y2, x3, y3, 1.0f, color2, color3, alpha);
        guDrawLineColor(renderer, x3, y3, x1, y1, 1.0f, color3, color1, alpha);
        return;
    }
    if (!gu->drawingEnabled) return;
    bindPage(gu, -1, false);
    flushBatch(gu);
    GuVertex* v = (GuVertex*) sceGuGetMemory(3 * sizeof(GuVertex));
    const float xs[3] = { x1, x2, x3 }, ys[3] = { y1, y2, y3 };
    const uint32_t cs[3] = { color1, color2, color3 };
    repeat(3, j) {
        toScreen(gu, xs[j], ys[j], &v[j].x, &v[j].y);
        v[j].z = 0.0f;
        v[j].u = v[j].v = 0.0f;
        v[j].color = toGuColor(cs[j], alpha);
    }
    sceGuDrawArray(GU_TRIANGLES, GU_VERTEX_FORMAT, 3, nullptr, v);
}

// ===[ Vtable: draw_primitive (untextured) ]===

static void guPrimitiveBegin(Renderer* renderer, int32_t kind) {
    GuRenderer* gu = (GuRenderer*) renderer;
    gu->primitiveKind = kind;
    gu->primitiveCount = 0;
    if (gu->primitiveVertices == nullptr) gu->primitiveVertices = (GuVertex*) safeMalloc(sizeof(GuVertex) * MAX_PRIMITIVE_VERTICES);
}

static void guPrimitiveBeginTexture(Renderer* renderer, int32_t kind, MAYBE_UNUSED int32_t texture) {
    guPrimitiveBegin(renderer, kind);
}

static void guDrawVertex(Renderer* renderer, float x, float y, MAYBE_UNUSED float z, uint32_t color, float alpha, MAYBE_UNUSED float u, MAYBE_UNUSED float v) {
    GuRenderer* gu = (GuRenderer*) renderer;
    if (gu->primitiveVertices == nullptr || gu->primitiveCount >= MAX_PRIMITIVE_VERTICES) return;
    GuVertex* vert = &gu->primitiveVertices[gu->primitiveCount++];
    toScreen(gu, x, y, &vert->x, &vert->y);
    vert->z = 0.0f;
    vert->u = vert->v = 0.0f;
    vert->color = toGuColor(color, alpha);
}

static void guPrimitiveEnd(Renderer* renderer) {
    GuRenderer* gu = (GuRenderer*) renderer;
    if (!gu->drawingEnabled || gu->primitiveCount == 0) return;
    int prim;
    switch (gu->primitiveKind) {
        case PR_POINTLIST: prim = GU_POINTS; break;
        case PR_LINELIST: prim = GU_LINES; break;
        case PR_LINESTRIP: prim = GU_LINE_STRIP; break;
        case PR_TRIANGLESTRIP: prim = GU_TRIANGLE_STRIP; break;
        case PR_TRIANGLEFAN: prim = GU_TRIANGLE_FAN; break;
        default: prim = GU_TRIANGLES; break;
    }
    bindPage(gu, -1, false);
    flushBatch(gu);
    GuVertex* v = (GuVertex*) sceGuGetMemory(gu->primitiveCount * sizeof(GuVertex));
    memcpy(v, gu->primitiveVertices, gu->primitiveCount * sizeof(GuVertex));
    sceGuDrawArray(prim, GU_VERTEX_FORMAT, (int) gu->primitiveCount, nullptr, v);
    gu->primitiveCount = 0;
}

// ===[ Vtable: text ]===

// Draws one glyph at local position (lx, ly) in text space; screen = base + local * scale
static void drawGlyph(GuRenderer* gu, DataWin* dw, Font* font, FontGlyph* glyph, float lx, float ly, float baseX, float baseY, float scaleX, float scaleY, const uint32_t cs[4]) {
    int32_t tpagIndex;
    float rx0, ry0;
    if (font->isSpriteFont) {
        if (0 > font->spriteIndex || (uint32_t) font->spriteIndex >= dw->sprt.count) return;
        Sprite* sprite = &dw->sprt.sprites[font->spriteIndex];
        int32_t glyphIndex = (int32_t) (glyph - font->glyphs);
        if (0 > glyphIndex || glyphIndex >= (int32_t) sprite->textureCount) return;
        tpagIndex = sprite->tpagIndices[glyphIndex];
        if (0 > tpagIndex) return;
        // Sprite-font glyphs sit at the cell offset (see gs_renderer.c)
        ly += (float) (int32_t) dw->tpag.items[tpagIndex].targetY - (float) font->spriteOriginYAdjust;
        rx0 = 0.0f;
        ry0 = 0.0f;
    } else {
        tpagIndex = font->tpagIndex;
        rx0 = (float) glyph->sourceX;
        ry0 = (float) glyph->sourceY;
    }
    float x0 = baseX + lx * scaleX, y0 = baseY + ly * scaleY;
    float x1 = x0 + (float) glyph->sourceWidth * scaleX, y1 = y0 + (float) glyph->sourceHeight * scaleY;
    const float s[4][2] = { { x0, y0 }, { x1, y0 }, { x0, y1 }, { x1, y1 } };
    drawTpagRegion(gu, tpagIndex, rx0, ry0, rx0 + (float) glyph->sourceWidth, ry0 + (float) glyph->sourceHeight, s, cs);
}

// Shared by drawText and drawTextColor. c1..c4 are GameMaker corner colours (TL, TR, BR, BL) across each line.
static void drawTextInternal(Renderer* renderer, const char* text, float x, float y, float xscale, float yscale, int32_t c1, int32_t c2, int32_t c3, int32_t c4, float alpha, float lineSeparation) {
    GuRenderer* gu = (GuRenderer*) renderer;
    DataWin* dw = renderer->dataWin;
    if (0 > renderer->drawFont || (uint32_t) renderer->drawFont >= dw->font.count) return;
    Font* font = &dw->font.fonts[renderer->drawFont];

    int32_t textLen = (int32_t) strlen(text);
    if (textLen == 0) return;
    bool gradient = !(c1 == c2 && c1 == c3 && c1 == c4);

    float scaleX = xscale * font->scaleX * gu->scaleX;
    float scaleY = yscale * font->scaleY * gu->scaleY;
    float baseX, baseY;
    const GuBubble* bubble = findBubble(gu, x, y);
    if (bubble != nullptr) {
        scaleX *= bubble->zoom;
        scaleY *= bubble->zoom;
        setFullScreenClip(gu, true);
    }
    gu->zoom = bubble;
    toScreen(gu, x, y, &baseX, &baseY);
    gu->zoom = nullptr;

    int32_t lineCount = TextUtils_countLines(text, textLen);
    // Caller-supplied separation is in world pre-scale pixels; divide by font->scaleY so the transform restores it
    float lineStride = (0.0f > lineSeparation) ? TextUtils_lineStride(font) : (lineSeparation / (font->scaleY != 0.0f ? font->scaleY : 1.0f));
    float valignOffset = 0.0f;
    if (renderer->drawValign == 1) valignOffset = -(float) lineCount * lineStride / 2.0f;
    else if (renderer->drawValign == 2) valignOffset = -(float) lineCount * lineStride;

    float cursorY = valignOffset - (float) font->ascenderOffset;
    int32_t lineStart = 0;
    while (textLen >= lineStart) {
        int32_t lineEnd = lineStart;
        while (textLen > lineEnd && !TextUtils_isNewlineChar(text[lineEnd])) lineEnd++;
        int32_t lineLen = lineEnd - lineStart;
        const char* line = text + lineStart;

        float lineWidth = (renderer->drawHalign != 0 || gradient) ? TextUtils_measureLineWidth(font, line, lineLen) : 0.0f;
        float cursorX = 0.0f;
        if (renderer->drawHalign == 1) cursorX = -lineWidth / 2.0f;
        else if (renderer->drawHalign == 2) cursorX = -lineWidth;
        float gradientX = 0.0f;

        int32_t pos = 0;
        uint16_t ch = 0;
        bool hasCh = lineLen > pos;
        if (hasCh) ch = TextUtils_decodeUtf8(line, lineLen, &pos);
        while (hasCh) {
            FontGlyph* glyph = TextUtils_findGlyph(font, ch);
            uint16_t nextCh = 0;
            bool hasNext = lineLen > pos;
            if (hasNext) nextCh = TextUtils_decodeUtf8(line, lineLen, &pos);

            if (glyph != nullptr) {
                if (glyph->sourceWidth > 0 && glyph->sourceHeight > 0 && ch != ' ') {
                    uint32_t cs[4];
                    if (gradient) {
                        float left = lineWidth > 0.0f ? gradientX / lineWidth : 0.0f;
                        float right = lineWidth > 0.0f ? (gradientX + (float) glyph->shift) / lineWidth : 1.0f;
                        cs[0] = toGuColor((uint32_t) Color_lerp(c1, c2, left), alpha);
                        cs[1] = toGuColor((uint32_t) Color_lerp(c1, c2, right), alpha);
                        cs[2] = toGuColor((uint32_t) Color_lerp(c4, c3, left), alpha);
                        cs[3] = toGuColor((uint32_t) Color_lerp(c4, c3, right), alpha);
                    } else {
                        cs[0] = cs[1] = cs[2] = cs[3] = toGuColor((uint32_t) c1, alpha);
                    }
                    drawGlyph(gu, dw, font, glyph, cursorX + (float) glyph->offset, cursorY, baseX, baseY, scaleX, scaleY, cs);
                }
                cursorX += (float) glyph->shift;
                gradientX += (float) glyph->shift;
                if (hasNext) {
                    float kern = TextUtils_getKerningOffset(glyph, nextCh);
                    cursorX += kern;
                    gradientX += kern;
                }
            }
            ch = nextCh;
            hasCh = hasNext;
        }

        cursorY += lineStride;
        if (textLen > lineEnd) {
            lineStart = TextUtils_skipNewline(text, lineEnd, textLen);
        } else {
            break;
        }
    }
    if (bubble != nullptr) setFullScreenClip(gu, false);
}

static void guDrawText(Renderer* renderer, const char* text, float x, float y, float xscale, float yscale, MAYBE_UNUSED float angleDeg, float lineSeparation) {
    int32_t c = (int32_t) renderer->drawColor;
    drawTextInternal(renderer, text, x, y, xscale, yscale, c, c, c, c, renderer->drawAlpha, lineSeparation);
}

static void guDrawTextColor(Renderer* renderer, const char* text, float x, float y, float xscale, float yscale, MAYBE_UNUSED float angleDeg, int32_t c1, int32_t c2, int32_t c3, int32_t c4, float alpha, float lineSeparation) {
    drawTextInternal(renderer, text, x, y, xscale, yscale, c1, c2, c3, c4, alpha, lineSeparation);
}

// ===[ Vtable: frame and GPU state ]===

static void guFlush(MAYBE_UNUSED Renderer* renderer) {}

static void guClearScreen(Renderer* renderer, uint32_t color, float alpha) {
    GuRenderer* gu = (GuRenderer*) renderer;
    if (!gu->drawingEnabled || !gu->listOpen) return;
    flushBatch(gu);
    sceGuClearColor(toGuColor(color, alpha));
    sceGuClear(GU_COLOR_BUFFER_BIT);
}

static int32_t guCreateSpriteFromSurface(MAYBE_UNUSED Renderer* renderer, MAYBE_UNUSED int32_t surfaceID, MAYBE_UNUSED int32_t x, MAYBE_UNUSED int32_t y, MAYBE_UNUSED int32_t w, MAYBE_UNUSED int32_t h, MAYBE_UNUSED bool removeback, MAYBE_UNUSED bool smooth, MAYBE_UNUSED int32_t xorig, MAYBE_UNUSED int32_t yorig) {
    return -1;
}

static void guDeleteSprite(MAYBE_UNUSED Renderer* renderer, MAYBE_UNUSED int32_t spriteIndex) {}

static int blendFactorToGu(int32_t factor, bool isSource, unsigned int* fix) {
    switch (factor) {
        case bm_zero: *fix = 0x000000; return GU_FIX;
        case bm_one: *fix = 0xFFFFFF; return GU_FIX;
        case bm_src_color: return isSource ? GU_DST_COLOR : GU_SRC_COLOR;
        case bm_inv_src_color: return isSource ? GU_ONE_MINUS_DST_COLOR : GU_ONE_MINUS_SRC_COLOR;
        case bm_src_alpha: return GU_SRC_ALPHA;
        case bm_inv_src_alpha: return GU_ONE_MINUS_SRC_ALPHA;
        case bm_dest_alpha: return GU_DST_ALPHA;
        case bm_inv_dest_alpha: return GU_ONE_MINUS_DST_ALPHA;
        case bm_dest_color: return isSource ? GU_DST_COLOR : GU_SRC_COLOR;
        case bm_inv_dest_color: return isSource ? GU_ONE_MINUS_DST_COLOR : GU_ONE_MINUS_SRC_COLOR;
        default: return GU_SRC_ALPHA;
    }
}

static void applyBlend(GuRenderer* gu) {
    if (!gu->listOpen) return;
    flushBatch(gu);
    if (!gu->blendEnable) {
        sceGuDisable(GU_BLEND);
        return;
    }
    sceGuEnable(GU_BLEND);
    switch (gu->blendMode) {
        case bm_add: sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_FIX, 0, 0xFFFFFF); return;
        case bm_subtract: sceGuBlendFunc(GU_REVERSE_SUBTRACT, GU_SRC_ALPHA, GU_FIX, 0, 0xFFFFFF); return;
        case bm_max: sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_COLOR, 0, 0); return;
        case -1: {
            // Custom factors from gpu_set_blendmode_ext
            unsigned int srcFix = 0, dstFix = 0;
            int src = blendFactorToGu(gu->blendFactors.src, true, &srcFix);
            int dst = blendFactorToGu(gu->blendFactors.dst, false, &dstFix);
            sceGuBlendFunc(GU_ADD, src, dst, srcFix, dstFix);
            return;
        }
        default: sceGuBlendFunc(GU_ADD, GU_SRC_ALPHA, GU_ONE_MINUS_SRC_ALPHA, 0, 0); return;
    }
}

static BlendFactors guGpuGetBlendFactors(Renderer* renderer) { return ((GuRenderer*) renderer)->blendFactors; }
static int32_t guGpuGetBlendMode(Renderer* renderer) { return ((GuRenderer*) renderer)->blendMode; }

static void guGpuSetBlendMode(Renderer* renderer, int32_t mode) {
    GuRenderer* gu = (GuRenderer*) renderer;
    gu->blendMode = mode;
    applyBlend(gu);
}

static void guGpuSetBlendModeExt(Renderer* renderer, int32_t sfactor, int32_t dfactor, int32_t sfactorAlpha, int32_t dfactorAlpha) {
    GuRenderer* gu = (GuRenderer*) renderer;
    gu->blendFactors.src = sfactor;
    gu->blendFactors.dst = dfactor;
    gu->blendFactors.srcAlpha = sfactorAlpha;
    gu->blendFactors.dstAlpha = dfactorAlpha;
    gu->blendMode = -1;
    applyBlend(gu);
}

static void guGpuSetBlendEnable(Renderer* renderer, bool enable) {
    GuRenderer* gu = (GuRenderer*) renderer;
    gu->blendEnable = enable;
    applyBlend(gu);
}

static bool guGpuGetBlendEnable(Renderer* renderer) { return ((GuRenderer*) renderer)->blendEnable; }

static void guGpuSetTexFilter(Renderer* renderer, bool enable) {
    GuRenderer* gu = (GuRenderer*) renderer;
    renderer->texFilter = enable;
    gu->boundPage = -2; // re-apply the filter on the next bind
}

static void applyAlphaTest(GuRenderer* gu) {
    if (!gu->listOpen) return;
    flushBatch(gu);
    if (gu->alphaTestEnable) {
        sceGuAlphaFunc(GU_GREATER, gu->alphaTestRef, 0xFF);
        sceGuEnable(GU_ALPHA_TEST);
    } else {
        sceGuDisable(GU_ALPHA_TEST);
    }
}

static void guGpuSetAlphaTestEnable(Renderer* renderer, bool enable) {
    GuRenderer* gu = (GuRenderer*) renderer;
    gu->alphaTestEnable = enable;
    applyAlphaTest(gu);
}

static bool guGpuGetAlphaTestEnable(Renderer* renderer) { return ((GuRenderer*) renderer)->alphaTestEnable; }

static void guGpuSetAlphaTestRef(Renderer* renderer, uint8_t ref) {
    GuRenderer* gu = (GuRenderer*) renderer;
    gu->alphaTestRef = ref;
    applyAlphaTest(gu);
}

static void guGpuSetColorWriteEnable(Renderer* renderer, bool red, bool green, bool blue, bool alpha) {
    GuRenderer* gu = (GuRenderer*) renderer;
    gu->colorWriteR = red;
    gu->colorWriteG = green;
    gu->colorWriteB = blue;
    gu->colorWriteA = alpha;
    if (gu->listOpen) {
        flushBatch(gu);
        // sceGuPixelMask bits set = channel NOT written
        unsigned int mask = (red ? 0 : 0x000000FF) | (green ? 0 : 0x0000FF00) | (blue ? 0 : 0x00FF0000) | (alpha ? 0 : 0xFF000000);
        sceGuPixelMask(mask);
    }
}

static void guGpuGetColorWriteEnable(Renderer* renderer, bool* red, bool* green, bool* blue, bool* alpha) {
    GuRenderer* gu = (GuRenderer*) renderer;
    if (red) *red = gu->colorWriteR;
    if (green) *green = gu->colorWriteG;
    if (blue) *blue = gu->colorWriteB;
    if (alpha) *alpha = gu->colorWriteA;
}

static void guGpuSetFog(Renderer* renderer, bool enable, uint32_t color, MAYBE_UNUSED float start, MAYBE_UNUSED float end) {
    GuRenderer* gu = (GuRenderer*) renderer;
    gu->fogEnable = enable;
    gu->fogColor = color;
}

// ===[ Vtable: surfaces (bookkeeping only; drawing into user surfaces is skipped) ]===

static int32_t guCreateSurface(Renderer* renderer, int32_t width, int32_t height) {
    GuRenderer* gu = (GuRenderer*) renderer;
    uint32_t id = gu->surfaceCount++;
    gu->surfaces = (GuSurface*) safeRealloc(gu->surfaces, gu->surfaceCount * sizeof(GuSurface));
    gu->surfaces[id].width = width;
    gu->surfaces[id].height = height;
    gu->surfaces[id].exists = true;
    return (int32_t) id;
}

static bool guSurfaceExists(Renderer* renderer, int32_t surfaceID) {
    GuRenderer* gu = (GuRenderer*) renderer;
    if (0 > surfaceID || (uint32_t) surfaceID >= gu->surfaceCount) return false;
    return gu->surfaces[surfaceID].exists;
}

static bool guSetRenderTarget(Renderer* renderer, int32_t surfaceID, MAYBE_UNUSED bool implicitApplicationSurface) {
    GuRenderer* gu = (GuRenderer*) renderer;
    if (surfaceID == APPLICATION_SURFACE_ID || surfaceID == RENDER_TARGET_HOST_FRAMEBUFFER) {
        gu->drawingEnabled = true;
        return true;
    }
    if (!guSurfaceExists(renderer, surfaceID)) return false;
    gu->drawingEnabled = false;
    return true;
}

static int32_t guEnsureApplicationSurface(MAYBE_UNUSED Renderer* renderer, MAYBE_UNUSED int32_t width, MAYBE_UNUSED int32_t height) {
    return APPLICATION_SURFACE_ID;
}

static float guGetSurfaceWidth(Renderer* renderer, int32_t surfaceID) {
    if (!guSurfaceExists(renderer, surfaceID)) return 0.0f;
    return (float) ((GuRenderer*) renderer)->surfaces[surfaceID].width;
}

static float guGetSurfaceHeight(Renderer* renderer, int32_t surfaceID) {
    if (!guSurfaceExists(renderer, surfaceID)) return 0.0f;
    return (float) ((GuRenderer*) renderer)->surfaces[surfaceID].height;
}

static void guDrawSurface(MAYBE_UNUSED Renderer* renderer, MAYBE_UNUSED int32_t surfaceID, MAYBE_UNUSED int32_t srcLeft, MAYBE_UNUSED int32_t srcTop, MAYBE_UNUSED int32_t srcWidth, MAYBE_UNUSED int32_t srcHeight, MAYBE_UNUSED float x, MAYBE_UNUSED float y, MAYBE_UNUSED float xscale, MAYBE_UNUSED float yscale, MAYBE_UNUSED float angleDeg, MAYBE_UNUSED uint32_t color, MAYBE_UNUSED float alpha) {}
static void guDrawSurfaceColor(MAYBE_UNUSED Renderer* renderer, MAYBE_UNUSED int32_t surfaceID, MAYBE_UNUSED int32_t srcLeft, MAYBE_UNUSED int32_t srcTop, MAYBE_UNUSED int32_t srcWidth, MAYBE_UNUSED int32_t srcHeight, MAYBE_UNUSED float x, MAYBE_UNUSED float y, MAYBE_UNUSED float xscale, MAYBE_UNUSED float yscale, MAYBE_UNUSED float angleDeg, MAYBE_UNUSED uint32_t color1, MAYBE_UNUSED uint32_t color2, MAYBE_UNUSED uint32_t color3, MAYBE_UNUSED uint32_t color4, MAYBE_UNUSED float alpha) {}
static void guDrawSurfaceTiled(MAYBE_UNUSED Renderer* renderer, MAYBE_UNUSED int32_t surfaceID, MAYBE_UNUSED float x, MAYBE_UNUSED float y, MAYBE_UNUSED float xscale, MAYBE_UNUSED float yscale, MAYBE_UNUSED float roomW, MAYBE_UNUSED float roomH, MAYBE_UNUSED uint32_t color, MAYBE_UNUSED float alpha) {}

static void guSurfaceResize(Renderer* renderer, int32_t surfaceID, int32_t width, int32_t height) {
    if (!guSurfaceExists(renderer, surfaceID)) return;
    GuRenderer* gu = (GuRenderer*) renderer;
    gu->surfaces[surfaceID].width = width;
    gu->surfaces[surfaceID].height = height;
}

static void guSurfaceFree(Renderer* renderer, int32_t surfaceID) {
    if (!guSurfaceExists(renderer, surfaceID)) return;
    ((GuRenderer*) renderer)->surfaces[surfaceID].exists = false;
}

static void guSurfaceCopy(MAYBE_UNUSED Renderer* renderer, MAYBE_UNUSED int32_t destSurfaceID, MAYBE_UNUSED int32_t destX, MAYBE_UNUSED int32_t destY, MAYBE_UNUSED int32_t srcSurfaceID, MAYBE_UNUSED int32_t srcX, MAYBE_UNUSED int32_t srcY, MAYBE_UNUSED int32_t srcW, MAYBE_UNUSED int32_t srcH, MAYBE_UNUSED bool part) {}
static bool guSurfaceGetPixels(MAYBE_UNUSED Renderer* renderer, MAYBE_UNUSED int32_t surfaceID, MAYBE_UNUSED uint8_t* outRGBA) { return false; }

// ===[ Vtable: shaders and texture queries (unsupported) ]===

static void guGpuSetShader(Renderer* renderer, int32_t shaderIndex) { renderer->currentShader = shaderIndex; }
static void guGpuResetShader(Renderer* renderer) { renderer->currentShader = -1; }
static int32_t guShaderGetUniform(MAYBE_UNUSED Renderer* renderer, MAYBE_UNUSED int32_t shaderIndex, MAYBE_UNUSED char* uniform) { return -1; }
static int32_t guShaderGetSamplerIndex(MAYBE_UNUSED Renderer* renderer, MAYBE_UNUSED int32_t shaderIndex, MAYBE_UNUSED char* uniform) { return -1; }
static void guShaderSetUniformF(MAYBE_UNUSED Renderer* renderer, MAYBE_UNUSED int32_t handle, MAYBE_UNUSED int32_t count, MAYBE_UNUSED float v1, MAYBE_UNUSED float v2, MAYBE_UNUSED float v3, MAYBE_UNUSED float v4) {}
static void guShaderSetUniformFArray(MAYBE_UNUSED Renderer* renderer, MAYBE_UNUSED int32_t handle, MAYBE_UNUSED float* values, MAYBE_UNUSED uint32_t count) {}
static void guShaderSetUniformI(MAYBE_UNUSED Renderer* renderer, MAYBE_UNUSED int32_t handle, MAYBE_UNUSED int32_t count, MAYBE_UNUSED int32_t v1, MAYBE_UNUSED int32_t v2, MAYBE_UNUSED int32_t v3, MAYBE_UNUSED int32_t v4) {}
static uint32_t guSpriteGetTexture(MAYBE_UNUSED Renderer* renderer, MAYBE_UNUSED int32_t tpagIndex) { return 0; }
static uint32_t guSurfaceGetTexture(MAYBE_UNUSED Renderer* renderer, MAYBE_UNUSED int32_t surfaceID) { return 0; }
static float guTextureGetTexelWidth(MAYBE_UNUSED Renderer* renderer, MAYBE_UNUSED uint32_t texID) { return 1.0f; }
static float guTextureGetTexelHeight(MAYBE_UNUSED Renderer* renderer, MAYBE_UNUSED uint32_t texID) { return 1.0f; }
static bool guTextureGetUVs(MAYBE_UNUSED Renderer* renderer, MAYBE_UNUSED uint32_t texID, MAYBE_UNUSED float* outUVs) { return false; }
static void guTextureSetStage(MAYBE_UNUSED Renderer* renderer, MAYBE_UNUSED int32_t slot, MAYBE_UNUSED uint32_t texID) {}
static bool guShaderIsCompiled(MAYBE_UNUSED Renderer* renderer, MAYBE_UNUSED int32_t shader) { return false; }
static bool guShadersSupported(void) { return false; }

static void guSetMatrix(Renderer* renderer, int32_t matrixType, Matrix4f matrix) {
    if (matrixType >= 0 && matrixType < MATRICES_MAX) renderer->gmlMatrices[matrixType] = matrix;
}

static RendererVtable guVtable;

// ===[ Public API ]===

Renderer* GuRenderer_create(const char* dataWinPath) {
    GuRenderer* gu = (GuRenderer*) safeCalloc(1, sizeof(GuRenderer));
    gu->base.vtable = &guVtable;
    guVtable.init = guInit;
    guVtable.destroy = guDestroy;
    guVtable.beginFrame = guBeginFrame;
    guVtable.endFrameInit = guEndFrameInit;
    guVtable.endFrameEnd = guEndFrameEnd;
    guVtable.beginView = guBeginView;
    guVtable.endView = guEndView;
    guVtable.applyProjection = guApplyProjection;
    guVtable.beginGUI = guBeginGUI;
    guVtable.setGuiProjection = guSetGuiProjection;
    guVtable.endGUI = guEndGUI;
    guVtable.drawSprite = guDrawSprite;
    guVtable.drawSpritePart = guDrawSpritePart;
    guVtable.drawSpritePartColor = guDrawSpritePartColor;
    guVtable.drawSpritePos = guDrawSpritePos;
    guVtable.drawRectangle = guDrawRectangle;
    guVtable.drawRectangleColor = guDrawRectangleColor;
    guVtable.drawLine = guDrawLine;
    guVtable.drawLineColor = guDrawLineColor;
    guVtable.drawTriangle = guDrawTriangle;
    guVtable.drawText = guDrawText;
    guVtable.drawTextColor = guDrawTextColor;
    guVtable.primitiveBegin = guPrimitiveBegin;
    guVtable.primitiveBeginTexture = guPrimitiveBeginTexture;
    guVtable.primitiveEnd = guPrimitiveEnd;
    guVtable.drawVertex = guDrawVertex;
    guVtable.flush = guFlush;
    guVtable.clearScreen = guClearScreen;
    guVtable.createSpriteFromSurface = guCreateSpriteFromSurface;
    guVtable.deleteSprite = guDeleteSprite;
    guVtable.gpuGetBlendFactors = guGpuGetBlendFactors;
    guVtable.gpuGetBlendMode = guGpuGetBlendMode;
    guVtable.gpuSetBlendMode = guGpuSetBlendMode;
    guVtable.gpuSetBlendModeExt = guGpuSetBlendModeExt;
    guVtable.gpuSetBlendEnable = guGpuSetBlendEnable;
    guVtable.gpuSetTexFilter = guGpuSetTexFilter;
    guVtable.gpuSetAlphaTestEnable = guGpuSetAlphaTestEnable;
    guVtable.gpuGetAlphaTestEnable = guGpuGetAlphaTestEnable;
    guVtable.gpuSetAlphaTestRef = guGpuSetAlphaTestRef;
    guVtable.gpuSetColorWriteEnable = guGpuSetColorWriteEnable;
    guVtable.gpuGetColorWriteEnable = guGpuGetColorWriteEnable;
    guVtable.gpuGetBlendEnable = guGpuGetBlendEnable;
    guVtable.gpuSetFog = guGpuSetFog;
    guVtable.drawTile = guDrawTile;
    guVtable.drawSpriteTiled = guDrawSpriteTiled;
    guVtable.drawTiledPart = guDrawTiledPart;
    guVtable.createSurface = guCreateSurface;
    guVtable.surfaceExists = guSurfaceExists;
    guVtable.setRenderTarget = guSetRenderTarget;
    guVtable.ensureApplicationSurface = guEnsureApplicationSurface;
    guVtable.getSurfaceWidth = guGetSurfaceWidth;
    guVtable.getSurfaceHeight = guGetSurfaceHeight;
    guVtable.drawSurface = guDrawSurface;
    guVtable.drawSurfaceColor = guDrawSurfaceColor;
    guVtable.drawSurfaceTiled = guDrawSurfaceTiled;
    guVtable.surfaceResize = guSurfaceResize;
    guVtable.surfaceFree = guSurfaceFree;
    guVtable.surfaceCopy = guSurfaceCopy;
    guVtable.surfaceGetPixels = guSurfaceGetPixels;
    guVtable.gpuSetShader = guGpuSetShader;
    guVtable.gpuResetShader = guGpuResetShader;
    guVtable.shaderGetUniform = guShaderGetUniform;
    guVtable.shaderGetSamplerIndex = guShaderGetSamplerIndex;
    guVtable.shaderSetUniformF = guShaderSetUniformF;
    guVtable.shaderSetUniformFArray = guShaderSetUniformFArray;
    guVtable.shaderSetUniformI = guShaderSetUniformI;
    guVtable.spriteGetTexture = guSpriteGetTexture;
    guVtable.surfaceGetTexture = guSurfaceGetTexture;
    guVtable.textureGetTexelWidth = guTextureGetTexelWidth;
    guVtable.textureGetTexelHeight = guTextureGetTexelHeight;
    guVtable.textureGetUVs = guTextureGetUVs;
    guVtable.textureSetStage = guTextureSetStage;
    guVtable.shaderIsCompiled = guShaderIsCompiled;
    guVtable.shadersSupported = guShadersSupported;
    guVtable.setMatrix = guSetMatrix;

    // texturas.utpt lives next to data.win
    const char* slash = strrchr(dataWinPath, '/');
    size_t dirLen = slash != nullptr ? (size_t) (slash - dataWinPath + 1) : 0;
    gu->texturesPath = (char*) safeMalloc(dirLen + sizeof("texturas.utpt"));
    memcpy(gu->texturesPath, dataWinPath, dirLen);
    memcpy(gu->texturesPath + dirLen, "texturas.utpt", sizeof("texturas.utpt"));
    gu->texturesFile = -1;

    gu->base.drawColor = 0xFFFFFF;
    gu->base.drawAlpha = 1.0f;
    gu->base.drawFont = -1;
    gu->base.circlePrecision = 24;
    gu->base.currentShader = -1;
    gu->boundPage = -2;
    gu->drawingEnabled = true;
    gu->scaleX = gu->scaleY = 1.0f;
    gu->blendEnable = true;
    gu->blendMode = bm_normal;
    gu->blendFactors.src = bm_src_alpha;
    gu->blendFactors.dst = bm_inv_src_alpha;
    gu->blendFactors.srcAlpha = bm_src_alpha;
    gu->blendFactors.dstAlpha = bm_inv_src_alpha;
    gu->colorWriteR = gu->colorWriteG = gu->colorWriteB = gu->colorWriteA = true;
    activeRenderer = gu;
    return (Renderer*) gu;
}

// Texture cache statistics for the PSP backend's periodic log line
// How much cache the last second of play really needed: if this is above the limit, pages are being re-read from the card
uint32_t GuRenderer_takeNeedPeakBytes(void) {
    if (activeRenderer == nullptr) return 0;
    uint32_t peak = activeRenderer->needPeakBytes;
    activeRenderer->needPeakBytes = 0;
    return peak;
}
uint32_t GuRenderer_cacheBytes(void) { return activeRenderer != nullptr ? activeRenderer->cacheBytes : 0; }
uint32_t GuRenderer_diskLoads(void) { return activeRenderer != nullptr ? activeRenderer->diskLoads : 0; }

uint32_t GuRenderer_takeLoadMs(void) {
    if (activeRenderer == nullptr) return 0;
    uint32_t ms = activeRenderer->loadMicros / 1000;
    activeRenderer->loadMicros = 0;
    return ms;
}
