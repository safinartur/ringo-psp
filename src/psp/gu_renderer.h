#ifndef _BS_GU_RENDERER_H_
#define _BS_GU_RENDERER_H_

#include "common.h"
#include "renderer.h"

// texturas.utpt holds the texture pages packed with LZ4 (about 1/8 of their size). If all the packed pages fit in
// guTextureStoreLimit bytes they are read once at start and stay in RAM, so the card is not touched while playing;
// otherwise each one is read from the Memory Stick when needed. Either way a page is unpacked into a fixed-size LRU
// cache in main RAM (the GE reads it from there).
extern uint32_t guTextureStoreLimit;
// Upper bound of the texture page cache: 4 MB by default, more when the heap is large enough (set in main).
// The cache also shrinks by itself when the game runs out of heap (GuRenderer_reclaimPage).
extern uint32_t guTextureCacheLimit;
#define GU_TEXTURE_CACHE_BYTES guTextureCacheLimit
// Frees the least recently used texture page that the frame being built does not use. Returns false when there is none.
bool GuRenderer_reclaimPage(void);

// sceGu renderer for the PSP. Textures come from texturas.utpt (built by tools/reempaquetar_clut.py), next to data.win.
Renderer* GuRenderer_create(const char* dataWinPath);

// Finishes the current display list and swaps the frame buffers. Called by the PSP backend's platformSwapBuffers.
void GuRenderer_present(void);

// Bytes of texture pages currently cached, and pages loaded into the cache so far (read and/or unpacked)
uint32_t GuRenderer_cacheBytes(void);
uint32_t GuRenderer_diskLoads(void);
// Milliseconds spent loading pages (reading and unpacking) since the previous call
uint32_t GuRenderer_takeLoadMs(void);
// Most bytes of pages drawn from within one second since the previous call (what the cache would have to hold)
uint32_t GuRenderer_takeNeedPeakBytes(void);

#endif /* _BS_GU_RENDERER_H_ */
