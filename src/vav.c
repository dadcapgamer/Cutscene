/* SceAvPlayer setup shared by playback and the thumbnail grabber. */
#ifdef __vita__
#include "vav.h"
#include "video.h"
#include <SDL.h>
#include <malloc.h>
#include <psp2/gxm.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/sysmodule.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#define ALIGN(x, a) (((x) + ((a) - 1)) & ~((a) - 1))

/* Frame buffers we handed out, so a frame pointer can be traced back to its buffer's size. */
#define MAX_BLOCKS 24
static struct { uintptr_t base; uint32_t size; } g_blocks[MAX_BLOCKS];
static SDL_mutex *g_mu;
static int g_mem;   /* VAV_MEM_*: where decoder buffers go */
void vid_log(const char *fmt, ...);
void vav_mem_mode(int m) { g_mem = m; }

void vav_log_free(const char *when) {
    SceKernelFreeMemorySizeInfo fm;
    memset(&fm, 0, sizeof fm);
    fm.size = sizeof fm;
    if (sceKernelGetFreeMemorySize(&fm) >= 0)
        vid_log("  free memory (%s): user %d KB, cdram %d KB, phycont %d KB", when, fm.size_user / 1024, fm.size_cdram / 1024,
                fm.size_phycont / 1024);
}

/* One block of a type, aligned as that type needs; logs a refusal. */
static SceUID try_block(int type, uint32_t size, uint32_t *sz_out, const char *name) {
    uint32_t sz = type == SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW ? ALIGN(size, 256 * 1024)
                : type == SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW ? ALIGN(size, 1024 * 1024)
                : ALIGN(size, 4 * 1024);
    SceUID uid = sceKernelAllocMemBlock("cutscene_frame", type, sz, NULL);
    if (uid < 0) vid_log("    frame_alloc %u: %s refused (%08x)", (unsigned)size, name, (unsigned)uid);
    *sz_out = sz;
    return uid;
}

void vav_global_init(void) {
    sceSysmoduleLoadModule(SCE_SYSMODULE_AVPLAYER);
    g_mu = SDL_CreateMutex();
}

static void *mem_alloc(void *arg, uint32_t align, uint32_t size) {
    (void)arg;
    return memalign(align < 16 ? 16 : align, size);
}
static void mem_free(void *arg, void *p) { (void)arg; free(p); }

/* Decoded frames go to GPU-mapped memory so the renderer (and our CPU reads) can reach them. */
static void *frame_alloc(void *arg, uint32_t align, uint32_t size) {
    (void)arg; (void)align;
    void *base = NULL;
    if (g_mem == VAV_MEM_PLAIN) {
        base = memalign(align < 256 ? 256 : align, size);
        if (base) {
            SDL_LockMutex(g_mu);
            for (int i = 0; i < MAX_BLOCKS; i++)
                if (!g_blocks[i].base) { g_blocks[i].base = (uintptr_t)base; g_blocks[i].size = size | 0x80000000u; break; }
            SDL_UnlockMutex(g_mu);
        }
        vid_log("    frame_alloc plain %u -> %p", (unsigned)size, base);
        return base;
    }
    /* The hardware decoder writes frames by DMA, so its buffers must be physically contiguous:
     * CDRAM, else contiguous main RAM. Ordinary (scattered) RAM gives one frame, then the
     * decoder stops; Vita3K doesn't model this. */
    uint32_t sz = 0;
    SceUID uid = -1;
    const char *kind = "";
    if (g_mem == VAV_MEM_AUTO || g_mem == VAV_MEM_CDRAM) {
        uid = try_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, size, &sz, "CDRAM"); kind = "CDRAM";
    }
    if (uid < 0 && (g_mem == VAV_MEM_AUTO || g_mem == VAV_MEM_PHYCONT)) {
        uid = try_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_MAIN_PHYCONT_NC_RW, size, &sz, "phycont"); kind = "phycont";
    }
    if (uid < 0 && g_mem == VAV_MEM_UNCACHED) {
        uid = try_block(SCE_KERNEL_MEMBLOCK_TYPE_USER_RW_UNCACHE, size, &sz, "uncached"); kind = "uncached";
    }
    if (uid < 0) return NULL;
    int mrc = 0;
    if (sceKernelGetMemBlockBase(uid, &base) < 0 ||
        (mrc = sceGxmMapMemory(base, sz, SCE_GXM_MEMORY_ATTRIB_READ | SCE_GXM_MEMORY_ATTRIB_WRITE)) < 0) {
        vid_log("    frame_alloc %u: map failed %08x", (unsigned)size, (unsigned)mrc);
        sceKernelFreeMemBlock(uid);
        return NULL;
    }
    vid_log("    frame_alloc %u: %s", (unsigned)size, kind);
    SDL_LockMutex(g_mu);
    for (int i = 0; i < MAX_BLOCKS; i++)
        if (!g_blocks[i].base) { g_blocks[i].base = (uintptr_t)base; g_blocks[i].size = size; break; }
    SDL_UnlockMutex(g_mu);
    return base;
}

static void frame_free(void *arg, void *p) {
    (void)arg;
    if (!p) return;
    bool plain = false;
    SDL_LockMutex(g_mu);
    for (int i = 0; i < MAX_BLOCKS; i++)
        if (g_blocks[i].base == (uintptr_t)p) { plain = g_blocks[i].size >> 31; g_blocks[i].base = 0; g_blocks[i].size = 0; }
    SDL_UnlockMutex(g_mu);
    if (plain) { free(p); return; }
    SceUID uid = sceKernelFindMemBlockByAddr(p, 0);
    if (uid >= 0) { sceGxmUnmapMemory(p); sceKernelFreeMemBlock(uid); }
}

SceAvPlayerHandle vav_create(int buffers) {
    SceAvPlayerInitData in;
    memset(&in, 0, sizeof in);
    in.memoryReplacement.allocate = mem_alloc;
    in.memoryReplacement.deallocate = mem_free;
    in.memoryReplacement.allocateTexture = frame_alloc;
    in.memoryReplacement.deallocateTexture = frame_free;
    in.basePriority = 0xA0;
    in.numOutputVideoFrameBuffers = buffers;
    in.autoStart = SCE_TRUE;
    return sceAvPlayerInit(&in);
}

/* The buffer size tells us the padding: try the usual layouts, most padded first, and keep the
 * first that fills the buffer exactly (or nearly). */
void vav_frame_layout(const void *data, uint32_t w, uint32_t h, uint32_t *pitch, uint32_t *plane_h) {
    uint32_t size = 0;
    SDL_LockMutex(g_mu);
    for (int i = 0; i < MAX_BLOCKS; i++)
        if (g_blocks[i].base && (uintptr_t)data >= g_blocks[i].base && (uintptr_t)data < g_blocks[i].base + (g_blocks[i].size & 0x7fffffffu)) {
            size = (g_blocks[i].size & 0x7fffffffu) - (uint32_t)((uintptr_t)data - g_blocks[i].base);
            break;
        }
    SDL_UnlockMutex(g_mu);
    *pitch = ALIGN(w, 16);
    *plane_h = ALIGN(h, 16);
    if (!size) return;
    const uint32_t c[][2] = { { ALIGN(w, 64), ALIGN(h, 16) }, { ALIGN(w, 32), ALIGN(h, 16) }, { ALIGN(w, 16), ALIGN(h, 16) },
                              { ALIGN(w, 16), h }, { w, ALIGN(h, 16) } };
    for (unsigned i = 0; i < sizeof c / sizeof c[0]; i++) {
        uint32_t need = c[i][0] * c[i][1] * 3 / 2;
        if (need == size || (need <= size && size - need < c[i][0] * 8)) { *pitch = c[i][0]; *plane_h = c[i][1]; return; }
    }
    if (size < ALIGN(w, 16) * ALIGN(h, 16) * 3 / 2) { *pitch = w; *plane_h = h; }
}

uint64_t vav_duration(SceAvPlayerHandle h) {
    uint64_t best = 0;
    for (uint32_t i = 0; i < 4; i++) {
        SceAvPlayerStreamInfo info;
        memset(&info, 0, sizeof info);
        if (sceAvPlayerGetStreamInfo(h, i, &info) < 0) continue;
        if (info.duration > best) best = info.duration;
    }
    return best;
}
#else
typedef int cutscene_vav_unused;
#endif
