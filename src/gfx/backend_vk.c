// The NVN replayer on Vulkan (milestone 3.3): the mtl_* execution layer that MacNativeGames implements on Metal
// (nvn_mtl.m), written anew for Vulkan against the same interface (nvn_mtl.h, nvn_obj.h). Step 1: memory pools,
// submissions and their completion; the recorded command stream is walked, and the commands with CPU-visible effects
// (events, counters, buffer copies and updates) run; drawing comes in the next steps.
//  - memory pools: imported VkBuffers by default; opt-in Linux host-visible copies are synchronized below.
//    A GPU address is the CPU address, and mtl_addr finds the buffer and offset for it;
//  - a submission is one command buffer; its fence is the value it signals on one timeline semaphore;
//  - visible effects of completion (event values, counter records) are written by the retire thread after the GPU has
//    finished the submission, in submission order, and only then is the fence complete for mtl_wait (as on Metal).
// Without a usable Vulkan device everything completes at once (the null device's behaviour, events still written).
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include "../runtime/platform/linux_io.h"
#endif

#include "compat/gfx_compat.h"
#include "host/hle.h"
#include "nvn/nvn_dirty.h"
#include "nvn/nvn_obj.h"
#include "nvn/nvn_mtl.h"
#include "../vk/present.h"
#include "../vk/present_trace.h"
#include "vkb.h"
#ifdef __linux__
#include "vkb_image_pool.h"
#endif
#include "vkb_shader.h"
#include "vkb_audit.h"
#include "vkb_lock.h"
#include "nvn/totk_timeline.h"
#include "nvn/totk_vpool.h"

#define VLOG(...) LOG("[vk] " __VA_ARGS__)

static _Atomic int g_ok = -1;   // -1 not initialised, 0 no Vulkan (null behaviour), 1 ready
static VkSemaphore g_timeline;
static uint64_t g_fence;                 // last submitted (submit thread; read under g_mu by others)
static uint64_t g_done;                  // last retired (under g_mu)
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;

void mtl_finish(void);
static void pass_end(void);
static void pass_end_why(int why);
int mtl_wait(uint64_t fence, uint64_t timeout_ns);
static uint64_t gpu_ticks(void) { return runtime_now_ns() * 12 / 625; }   // the Switch's 19.2 MHz counter

// Cumulative host timings, sampled by the existing per-frame diagnostics. Queue
// host synchronization is unchanged; a long mutex wait is distinct from time
// spent inside the driver. These do not measure GPU execution duration.
static _Atomic uint64_t g_submit_lock_ns, g_submit_call_ns;
// 归因实验（2026-12-22）：vkQueueSubmit2 驱动调用约 14 ms/帧，占帧时间约 42%。按本次提交携带的
// command buffer 数分桶累计耗时，判断驱动成本是否随 cb 数增长（每帧约 2+2*chunks 个 cb，chunks 约 10.7）。
// 每桶记次数与纳秒和；日志每帧输出均值。诊断用，不改提交行为。
static _Atomic uint64_t g_sub_cb_n[17], g_sub_cb_ns[17];
// 2026-12-25: mtl_sub_commit 的细粒度归因（P0 诊断）。@queue_api_ms 里除了驱动 vkQueueSubmit2 本身，
// 还混着提交线程在 mtl_sub_commit 里的前置工作（镜像写回、影子写回、池同步/上传记录、EndCB）。
// 下面把整段提交路径按自然步骤拆成累计纳秒，逐帧由 nvn-per-frame 取走（@sub_* 行），
// 与 @sub_cpu_ms / @queue_api_ms 同一帧口径对账。这些都不测 GPU 执行时长。
enum { SUB_PRE = 0, SUB_MIRROR, SUB_SHADOW, SUB_POOLSYNC, SUB_ENDCB, SUB_LOCK, SUB_CALL, SUB_COUNT };
static _Atomic uint64_t g_submit_ns[SUB_COUNT];
static _Atomic uint64_t g_submit_n[SUB_COUNT];   // 每帧提交次数（诊断：提交频率）
// One-off submit attribution (TOTK_VK_SUBTAG): the call site label of the current mtl_sub_commit, set by the
// callers just before they commit and cleared by mtl_sub_commit. Only read on the committing thread.
static const char *g_sub_tag;
void mtl_sub_tag(const char *tag) { g_sub_tag = tag; }
// The output blit recorded by mtl_present after the frame's own submission: it rides the next submission's tail
// instead of costing a second vkQueueSubmit2 per frame (see mtl_present). Single producer (the replay thread),
// consumed by mtl_sub_commit on the same thread.
static VkCommandBuffer g_shot_cb = VK_NULL_HANDLE;
// Its own command pool: the slot pools are reset by mtl_sub_begin of the next frame, which would invalidate a
// command buffer taken from one (vkQueueSubmit2 then failed with VK_ERROR_OUT_OF_DATE, 2026-12-27).
static VkCommandPool g_shot_pool;
int vkb_submit_timing(uint64_t *lock_ns, uint64_t *call_ns, uint64_t *step_ns, uint64_t *step_n) {
    if (atomic_load_explicit(&g_ok, memory_order_relaxed) != 1) return 0;
    *lock_ns = atomic_load_explicit(&g_submit_lock_ns, memory_order_relaxed);
    *call_ns = atomic_load_explicit(&g_submit_call_ns, memory_order_relaxed);
    if (step_ns) for (int i = 0; i < SUB_COUNT; i++) step_ns[i] = atomic_load_explicit(&g_submit_ns[i], memory_order_relaxed);
    if (step_n) for (int i = 0; i < SUB_COUNT; i++) step_n[i] = atomic_load_explicit(&g_submit_n[i], memory_order_relaxed);
    return 1;
}
void vkb_submit_step_add(int kind, uint64_t t0) {
    atomic_fetch_add_explicit(&g_submit_ns[kind], runtime_now_ns() - t0, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_submit_n[kind], 1, memory_order_relaxed);
}
// 时长已知的步骤（如锁等待/驱动调用本体）显式累加，不再读时钟：既避免把后续 unlock 时间算进本步骤，
// 也让故障注入测试的确定性时钟不必为步骤计时预留额外读数。
void vkb_submit_step_add_ns(int kind, uint64_t ns) {
    atomic_fetch_add_explicit(&g_submit_ns[kind], ns, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_submit_n[kind], 1, memory_order_relaxed);
}
static VkResult tracked_queue_submit(uint32_t count, const VkSubmitInfo2 *submits) {
    uint64_t begin = runtime_now_ns();
    vk_queue_lock();
    uint64_t held = runtime_now_ns();
    VkResult result = vk.vkQueueSubmit2(vkc.queue, count, submits, VK_NULL_HANDLE);
    uint64_t finished = runtime_now_ns();
    vk_queue_unlock();
    atomic_fetch_add_explicit(&g_submit_lock_ns, held - begin, memory_order_relaxed);
    atomic_fetch_add_explicit(&g_submit_call_ns, finished - held, memory_order_relaxed);
    vkb_submit_step_add_ns(SUB_LOCK, held - begin);
    vkb_submit_step_add_ns(SUB_CALL, finished - held);
    {   // cb 数分桶归因：0..15 各自一桶，16+ 归最后一桶
        uint32_t ncb = 0;
        for (uint32_t i = 0; i < count; i++) ncb += submits[i].commandBufferInfoCount;
        int b = ncb < 16 ? (int)ncb : 16;
        atomic_fetch_add_explicit(&g_sub_cb_n[b], 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&g_sub_cb_ns[b], finished - held, memory_order_relaxed);
    }
    return result;
}

// ---------------- memory pools ----------------
// sh..defer_pass: the pool's copy in device memory (below, "copies of the pools in device memory")
typedef struct pc_ordered_upload pc_ordered_upload;
typedef struct { uintptr_t lo, hi, base; VkBuffer buf; VkDeviceMemory mem; const void *key; VkDeviceSize bytes;
                 VkBuffer sbuf; VkDeviceSize soff; uint32_t sh; uint8_t no_shadow, filled; uint64_t stamp, sync_sub, used_sub, defer_pass, wb_sub;
                 uint8_t *cmap; uint32_t ch; uint8_t cfilled; uint64_t cstamp, pc_sub; void *host_ref; pc_ordered_upload *uploads; } pool_ent;
static pool_ent *g_pools;
static int g_npools, g_capools;
static vkb_rw g_pool_mu = VKB_RW_INITIALIZER;   // recording threads look pools up for every draw (read); changes write
static uint64_t g_pool_bytes;

// vkb_lock.h: Windows slim reader-writer locks (zero-initialised = unlocked), with the wait measured as vkb_lock does
#ifdef __linux__
static void rw_lock(vkb_rw *l, int kind, int write) {
    int rc = write ? pthread_rwlock_trywrlock(&l->native) : pthread_rwlock_tryrdlock(&l->native);
    if (!rc) return;
    uint64_t t0 = runtime_now_ns();
    rc = write ? pthread_rwlock_wrlock(&l->native) : pthread_rwlock_rdlock(&l->native);
    if (rc) die("pthread reader/writer lock");
    atomic_fetch_add_explicit(&vkb_lock_wait_ns[kind], runtime_now_ns() - t0, memory_order_relaxed);
    atomic_fetch_add_explicit(&vkb_lock_waits[kind], 1, memory_order_relaxed);
}
void vkb_rw_read(vkb_rw *l, int kind) { rw_lock(l, kind, 0); }
void vkb_rw_write(vkb_rw *l, int kind) { rw_lock(l, kind, 1); }
void vkb_rw_read_end(vkb_rw *l) { if (pthread_rwlock_unlock(&l->native)) die("pthread unlock"); }
void vkb_rw_write_end(vkb_rw *l) { vkb_rw_read_end(l); }
#else
void vkb_rw_read(vkb_rw *l, int kind) {
    if (TryAcquireSRWLockShared((PSRWLOCK)l)) return;
    uint64_t t0 = runtime_now_ns();
    AcquireSRWLockShared((PSRWLOCK)l);
    atomic_fetch_add_explicit(&vkb_lock_wait_ns[kind], runtime_now_ns() - t0, memory_order_relaxed);
    atomic_fetch_add_explicit(&vkb_lock_waits[kind], 1, memory_order_relaxed);
}
void vkb_rw_read_end(vkb_rw *l) { ReleaseSRWLockShared((PSRWLOCK)l); }
void vkb_rw_write(vkb_rw *l, int kind) {
    if (TryAcquireSRWLockExclusive((PSRWLOCK)l)) return;
    uint64_t t0 = runtime_now_ns();
    AcquireSRWLockExclusive((PSRWLOCK)l);
    atomic_fetch_add_explicit(&vkb_lock_wait_ns[kind], runtime_now_ns() - t0, memory_order_relaxed);
    atomic_fetch_add_explicit(&vkb_lock_waits[kind], 1, memory_order_relaxed);
}
void vkb_rw_write_end(vkb_rw *l) { ReleaseSRWLockExclusive((PSRWLOCK)l); }

#endif

// ---- per recording thread (vkb_mt.c design, implemented below in "several recording threads")
static __thread int t_worker;          // vkb_worker(): 0 the translation thread (and any other), 1.. the recording threads
static __thread int t_recording;       // recording a chunk (or the prologue) of a submission
static __thread VkCommandBuffer t_cb;  // the command buffer it records (VK_NULL_HANDLE: the submission's own)
static __thread uint64_t t_seq;        // the position of the command being replayed
int vkb_worker(void) { return t_worker; }
int vkb_mt_recording(void) { return t_recording; }
uint64_t vkb_seq(void) { return t_seq; }
void vkb_seq_set(uint64_t seq) { t_seq = seq; }
void vkb_cmd_set(VkCommandBuffer cb) { t_cb = cb; }

static void wb_forget(VkBuffer host);
static uint32_t memory_type(uint32_t bits) {
    for (uint32_t i = 0; i < vkc.memory.memoryTypeCount; i++) if (bits & (1u << i)) return i;
    return UINT32_MAX;
}

// Game commands recorded per frame: barriers with their image layout changes, and rendering begun by pass_begin.
static PFN_vkCmdPipelineBarrier2 g_real_barrier;
static vkb_cnt g_n_barriers, g_n_img_barriers, g_n_passes, g_n_shadowskipped;
enum { GAME_BARRIER_OFF, GAME_BARRIER_PROFILE, GAME_BARRIER_COALESCE };
enum { GAME_BARRIER_UNKNOWN_MASK = 256 };
static int g_game_barrier_mode;
static vkb_cnt g_game_barrier_masks[GAME_BARRIER_UNKNOWN_MASK + 1];
static int g_barrier_narrow;   // TOTK_VK_BARRIER_NARROW: invalidation bits get a narrower barrier
static vkb_cnt g_game_barrier_covered;
static _Atomic uint64_t g_timing_passes, g_timing_draws;
static uint64_t g_parts;
_Atomic uint64_t vkb_lock_wait_ns[LK_COUNT], vkb_lock_waits[LK_COUNT], vkb_step_ns[PK_COUNT], vkb_step_n[PK_COUNT];
static void VKAPI_CALL count_barrier(VkCommandBuffer cb, const VkDependencyInfo *d) {
    vkb_cnt_add(g_n_barriers, 1); vkb_cnt_add(g_n_img_barriers, d->imageMemoryBarrierCount);
    g_real_barrier(cb, d);
}
void mtl_stats(uint64_t *passes, uint64_t *draws) {
    *passes = atomic_load_explicit(&g_timing_passes, memory_order_relaxed);
    *draws = atomic_load_explicit(&g_timing_draws, memory_order_relaxed);
}

// Memory allocated through Vulkan (the memory log line every 300 presents), by kind: device-local (video memory),
// host memory, game memory imported (takes no video memory). Counted by wrapping vkAllocateMemory / vkFreeMemory.
enum { MK_DEVICE, MK_HOST, MK_IMPORT, MK_N };
static PFN_vkAllocateMemory g_real_alloc;
static PFN_vkFreeMemory g_real_free;
static _Atomic uint64_t g_mem_bytes[MK_N], g_mem_peak[MK_N], g_mem_count[MK_N];
enum { MEMTAB = 1 << 16 };
static struct { uint64_t mem, size; int kind, tag; } *g_memtab;   // open addressing by handle; mem 0 free, 1 removed
__thread int vkb_mtag;
static _Atomic uint64_t g_tag_bytes[MT_N];
static pthread_mutex_t g_memtab_mu = PTHREAD_MUTEX_INITIALIZER;
static __thread int t_retire;   // the retire thread: it completes the submissions, so it never waits for them
static _Atomic uint64_t g_oom_events, g_oom_recovered;
// Out of memory (the commit limit, the GPU heap's budget - L7, #31): give back the upload memory of idle slots, let
// the GPU finish what is in flight (the frees deferred to it: images, shaders, buffers) and try again, up to ~2 s.
// Pool copies have their own way out (they stay in game memory): one try after the reclaim, no wait.
static VkResult alloc_retry(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a, VkDeviceMemory *m,
                            int tag, VkResult r) {
    uint64_t n = atomic_fetch_add(&g_oom_events, 1) + 1, freed = 0, t0 = runtime_now_ns();
    int tries = tag == MT_POOL_COPY ? 1 : 40;
    for (int t = 0; t < tries && (r == VK_ERROR_OUT_OF_DEVICE_MEMORY || r == VK_ERROR_OUT_OF_HOST_MEMORY); t++) {
        freed += vkb_ring_reclaim();
        if (tries > 1) {
            if (!t_retire) mtl_wait(mtl_last_fence(), 50000000);
            struct timespec ts = {0, 25000000};   // the page file may grow meanwhile
            nanosleep(&ts, NULL);
        }
        r = g_real_alloc(d, ai, a, m);
    }
    if (r == VK_SUCCESS) atomic_fetch_add(&g_oom_recovered, 1);
    if (n <= 20 || r != VK_SUCCESS)
        VLOG("out of memory for %llu MiB (use %d): %s after %.0f ms, %.0f MiB of upload memory given back (%llu so far, %llu recovered)",
             (unsigned long long)(ai->allocationSize >> 20), tag, r == VK_SUCCESS ? "allocated" : "still failing",
             (runtime_now_ns() - t0) / 1e6, freed / 1048576.0, (unsigned long long)n, (unsigned long long)atomic_load(&g_oom_recovered));
    return r;
}
static VkResult count_alloc_impl(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a,
                                 VkDeviceMemory *m, int retry) {
    VkResult r = g_real_alloc(d, ai, a, m);
    int tag = vkb_mtag;
    vkb_mtag = MT_OTHER;
    int kind = MK_HOST;
    for (const VkBaseInStructure *p = ai->pNext; p; p = p->pNext) if (p->sType == VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT) kind = MK_IMPORT;
    if (r != VK_SUCCESS && kind != MK_IMPORT && retry) r = alloc_retry(d, ai, a, m, tag, r);
    if (r != VK_SUCCESS) return r;
    if (kind == MK_IMPORT) tag = -1;   // game memory, not ours
    else atomic_fetch_add(&g_tag_bytes[tag], ai->allocationSize);
    if (kind != MK_IMPORT && ai->memoryTypeIndex < vkc.memory.memoryTypeCount &&
        (vkc.memory.memoryHeaps[vkc.memory.memoryTypes[ai->memoryTypeIndex].heapIndex].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT)) kind = MK_DEVICE;
    uint64_t n = atomic_fetch_add(&g_mem_bytes[kind], ai->allocationSize) + ai->allocationSize, pk = atomic_load(&g_mem_peak[kind]);
    while (n > pk && !atomic_compare_exchange_weak(&g_mem_peak[kind], &pk, n)) {}
    atomic_fetch_add(&g_mem_count[kind], 1);
    pthread_mutex_lock(&g_memtab_mu);
    if (!g_memtab && !(g_memtab = calloc(MEMTAB, sizeof *g_memtab))) die("memory table");
    uint64_t h = (uint64_t)(uintptr_t)*m;
    for (uint32_t i = (uint32_t)(h * 0x9E3779B97F4A7C15ull >> 48), k = 0; k < MEMTAB; i = (i + 1) & (MEMTAB - 1), k++)
        if (g_memtab[i].mem <= 1) { g_memtab[i].mem = h; g_memtab[i].size = ai->allocationSize; g_memtab[i].kind = kind; g_memtab[i].tag = tag; break; }
    pthread_mutex_unlock(&g_memtab_mu);
    return r;
}
static VkResult VKAPI_CALL count_alloc(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a, VkDeviceMemory *m) {
    return count_alloc_impl(d, ai, a, m, 1);
}
#ifdef __linux__
static VkResult VKAPI_CALL count_pool_alloc(VkDevice d, const VkMemoryAllocateInfo *ai, const VkAllocationCallbacks *a, VkDeviceMemory *m) {
    int previous = vkb_mtag;
    vkb_mtag = MT_IMAGE;
    // VMA may hold its pool lock here. The retry path can wait for a retirement that needs the same lock.
    VkResult r = count_alloc_impl(d, ai, a, m, 0);
    vkb_mtag = previous;
    return r;
}
#endif
static void VKAPI_CALL count_free(VkDevice d, VkDeviceMemory m, const VkAllocationCallbacks *a) {
    if (m && g_memtab) {
        uint64_t h = (uint64_t)(uintptr_t)m;
        pthread_mutex_lock(&g_memtab_mu);
        for (uint32_t i = (uint32_t)(h * 0x9E3779B97F4A7C15ull >> 48), k = 0; k < MEMTAB && g_memtab[i].mem; i = (i + 1) & (MEMTAB - 1), k++)
            if (g_memtab[i].mem == h) {
                atomic_fetch_sub(&g_mem_bytes[g_memtab[i].kind], g_memtab[i].size);
                atomic_fetch_sub(&g_mem_count[g_memtab[i].kind], 1);
                if (g_memtab[i].tag >= 0) atomic_fetch_sub(&g_tag_bytes[g_memtab[i].tag], g_memtab[i].size);
                g_memtab[i].mem = 1;
                break;
            }
        pthread_mutex_unlock(&g_memtab_mu);
    }
    g_real_free(d, m, a);
}
// The memory log line: what the driver counts for this process per heap (VK_EXT_memory_budget) and what we allocated.
static void pool_copy_log(void);
static void memory_log(void) {
    char drv[256] = "";
    if (vkc.has_memory_budget) {
        VkPhysicalDeviceMemoryBudgetPropertiesEXT b = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_BUDGET_PROPERTIES_EXT};
        VkPhysicalDeviceMemoryProperties2 p = {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_MEMORY_PROPERTIES_2, &b};
        vk.vkGetPhysicalDeviceMemoryProperties2(vkc.gpu, &p);
        int n = 0;
        for (uint32_t h = 0; h < p.memoryProperties.memoryHeapCount && n < (int)sizeof drv - 64; h++)
            n += snprintf(drv + n, sizeof drv - (size_t)n, " heap %u%s %.0f of %.0f MiB;", h,
                          p.memoryProperties.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT ? " (video)" : "",
                          b.heapUsage[h] / 1048576.0, b.heapBudget[h] / 1048576.0);
    }
    VLOG("memory: driver (this process, used of budget):%s ours: video memory %.0f MiB in %llu (peak %.0f), of it pool copies %.0f; "
         "host %.0f MiB (peak %.0f); game memory imported %.0f MiB", drv[0] ? drv : " -", atomic_load(&g_mem_bytes[MK_DEVICE]) / 1048576.0,
         (unsigned long long)atomic_load(&g_mem_count[MK_DEVICE]), atomic_load(&g_mem_peak[MK_DEVICE]) / 1048576.0, vkb_shadow_bytes() / 1048576.0,
         atomic_load(&g_mem_bytes[MK_HOST]) / 1048576.0, atomic_load(&g_mem_peak[MK_HOST]) / 1048576.0, atomic_load(&g_mem_bytes[MK_IMPORT]) / 1048576.0);
    vkb_shader_report();
    uint64_t rc, rb, rp, rpk, rmade, rfreed;
    vkb_ring_stats(&rc, &rb, &rp);
    vkb_ring_counts(&rpk, &rmade, &rfreed);
    VLOG("memory: upload rings %.0f MiB (peak %.0f) in %llu chunks over %llu slot x thread pairs; chunks made %llu, given back %llu",
         rb / 1048576.0, rpk / 1048576.0, (unsigned long long)rc, (unsigned long long)rp, (unsigned long long)rmade,
         (unsigned long long)rfreed);
    void plat_memory_map(void);   // runtime/platform.h
    static int map = -1;
    if (map < 0) map = getenv("TOTK_MEMMAP") != NULL;
    if (map) {   // development: the whole process by kind (slow)
        plat_memory_map();
        uint64_t vb, vn;
        totk_vpool_host_stats(&vb, &vn);
        VLOG("memory: CPU_NO_ACCESS physical pools' own storage %.0f MiB in %llu", vb / 1048576.0, (unsigned long long)vn);
        static const char *const tn[MT_N] = {"other", "images", "upload rings", "descriptors", "pool copies", "mirrors",
                                             "uniform copies", "write-back", "copy back"};
        char tl[384];
        int at = 0;
        for (int t = 0; t < MT_N; t++)
            at += snprintf(tl + at, sizeof tl - (size_t)at, " %s %.0f;", tn[t], atomic_load(&g_tag_bytes[t]) / 1048576.0);
        VLOG("memory: ours by use (MiB):%s", tl);
    }
    pool_copy_log();
}

// Shadow-map throttle (TOTK_VK_SHADOW_THROTTLE, default off). The heaviest pass of a frame on Deck is the game's
// depth-only shadow pass: 720x720, no colour targets, ~492 draws, 16 times a present, ~1.97 ms of GPU time a frame
// (pass profile of presents 2673..2676, 2026-12-26). Its contents change slowly while the camera is still, so every
// Nth present redraws it and the others reuse the previous contents: loadOp stays LOAD, the pass is simply not begun,
// and its draws are suppressed like a conditional that evaluated to disabled. The first shadow pass of a frame always
// draws (the game may switch shadow maps mid-frame), and a frame whose present count is not a multiple of N draws.
static int g_shadow_throttle;    // 0 off, N>0 redraw every Nth present
static __thread int g_shadow_off; // this pass is throttled: its draws and clears are skipped
static int shadow_throttle(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("TOTK_VK_SHADOW_THROTTLE"); v = e && atoi(e) > 0 ? atoi(e) : 0; }
    return v;
}
static void backend_init(void) {
    if (g_ok >= 0) return;
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&mu);
    if (g_ok < 0) {
        int ok = vk_init(NULL);   // already done by the window when there is one
        if (ok) {
            VkSemaphoreTypeCreateInfo ti = {VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
            VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &ti};
            ok = vk_check(vk.vkCreateSemaphore(vkc.device, &si, NULL, &g_timeline), "timeline semaphore");
        }
        void retire_start(void);
        if (ok) retire_start();
        if (ok) {
            const char *barriers = getenv("TOTK_VK_GAME_BARRIERS");
            if (barriers && !strcmp(barriers, "profile")) g_game_barrier_mode = GAME_BARRIER_PROFILE;
            if (barriers && !strcmp(barriers, "coalesce")) g_game_barrier_mode = GAME_BARRIER_COALESCE;
            g_real_barrier = vk.vkCmdPipelineBarrier2; vk.vkCmdPipelineBarrier2 = count_barrier;
            g_real_alloc = vk.vkAllocateMemory; vk.vkAllocateMemory = count_alloc;
            g_real_free = vk.vkFreeMemory; vk.vkFreeMemory = count_free;
#ifdef __linux__
            const char *pool = getenv("TOTK_VK_IMAGE_SUBALLOC");
            if (pool && !strcmp(pool, "1")) {
                VkResult r = vkb_image_pool_init(vkc.instance, vkc.gpu, vkc.device, vk.vkGetInstanceProcAddr,
                                                 vk.vkGetDeviceProcAddr, count_pool_alloc, count_free, vkc.has_memory_budget);
                VLOG("texture suballocation: %s (%d)", r == VK_SUCCESS ? "on" : "initialization failed", (int)r);
            }
#endif
            g_shadow_throttle = shadow_throttle();
            if (g_shadow_throttle) VLOG("shadow throttle: depth-only 720x720 passes redrawn every %d presents (TOTK_VK_SHADOW_THROTTLE)", g_shadow_throttle);
        }
        vkb_state_reset();
        VLOG("replayer %s", ok ? "on Vulkan" : "without a GPU: submissions complete at once");
        atomic_store(&g_ok, ok);
    }
    pthread_mutex_unlock(&mu);
}

// Host memory [a, b) (aligned) imported as a buffer the GPU reads and writes in place. 0: not importable.
static int import_host(uintptr_t a, uintptr_t b, VkBuffer *out_buf, VkDeviceMemory *out_mem) {
    // The import needs committed memory: guest pages are committed on first touch, so the range is committed now.
    // A virtual pool is an inaccessible address range (totk_vpool_win.c): no memory to import (sparse binding, later).
    if (b <= a) return 0;
#ifdef __linux__
    if (!linux_host_readable(a, b - a)) return 0;
#else
    MEMORY_BASIC_INFORMATION mi;
    if (a >= GUEST_LO && b <= GUEST_HI) plat_commit(a, b - a);
    else if (!VirtualQuery((void *)a, &mi, sizeof mi) || mi.State != MEM_COMMIT || mi.Protect == PAGE_NOACCESS) return 0;
#endif
    VkMemoryHostPointerPropertiesEXT hp = {VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT};
    if (!vk_check(vk.vkGetMemoryHostPointerPropertiesEXT(vkc.device, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                                          (void *)a, &hp), "host pointer properties")) return 0;
    VkExternalMemoryBufferCreateInfo eb = {VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                           .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT};
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, &eb, .size = b - a,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                 VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VkBuffer buf;
    if (!vk_check(vk.vkCreateBuffer(vkc.device, &bi, NULL, &buf), "pool buffer")) return 0;
    VkMemoryRequirements req;
    vk.vkGetBufferMemoryRequirements(vkc.device, buf, &req);
    uint32_t type = memory_type(req.memoryTypeBits & hp.memoryTypeBits);
    VkImportMemoryHostPointerInfoEXT imp = {VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
        .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, .pHostPointer = (void *)a};
    VkMemoryAllocateFlagsInfo fl = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, &imp, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fl, .allocationSize = b - a, .memoryTypeIndex = type};
    VkDeviceMemory dm;
    if (type == UINT32_MAX || !vk_check(vk.vkAllocateMemory(vkc.device, &ai, NULL, &dm), "pool import")) {
        VLOG("memory %#llx..%#llx: cannot import (memory types %#x / %#x)", (unsigned long long)a, (unsigned long long)b, req.memoryTypeBits, hp.memoryTypeBits);
        vk.vkDestroyBuffer(vkc.device, buf, NULL);
        return 0;
    }
    if (!vk_check(vk.vkBindBufferMemory(vkc.device, buf, dm, 0), "pool bind")) {
        vk.vkDestroyBuffer(vkc.device, buf, NULL);
        vk.vkFreeMemory(vkc.device, dm, NULL);
        return 0;
    }
    *out_buf = buf; *out_mem = dm;
    return 1;
}

// Pinned adaptation: kuraeow/ultratears@d657eff841e4ab80cd2aa4ba30f17d85f6402d9d.
// Opt-in until the integrated Linux path passes Deck A/B tests.
// ---------------- pool copies (Linux) ----------------
// amdgpu checks every imported host range (a userptr) at every submission, page by page: on the Steam Deck the two
// vkQueueSubmit2 calls of a frame took ~15 ms each with TOTK's ~1.1 GiB of imported pools (2026-11-01), and with
// imports the write watch cannot work (runtime/platform/linux.c). So on Linux each pool is a host-visible buffer of
// our own holding a copy of its game
// memory at the same offsets, and the two are kept the same around the GPU's work:
//  - CPU -> copy: right before a submission is submitted (pc_sync), the pools it uses get the pages written since their
//    copy was last brought up to date (the write watch, nvn_dirty_runs); a pool not tracked gets all of it.
//  - GPU -> game memory: the GPU writes recorded in a submission (vkb_pool_use) are copied from the copy into game
//    memory when it has completed (pc_writeback, on the retire thread, before its events and counters let the game
//    see it done), as GPU writes (nvn_dirty_gpu_write_*: the next sync does not take them for the CPU's).
//  - Both wrote: byte by byte, as the device copies on Windows do it (wb_merge, wb_bytes). A recorded GPU write is the
//    whole range a shader may store to, mostly far more than it stores, and TOTK binds the same ranges every frame, so
//    there is nearly always an earlier submission's write not back yet. When the copies left those ranges out whole
//    (our rule until 2026-11-01), the CPU's updates to the bytes the GPU does not store never
//    reached the GPU, and the copy back put the copy's old bytes over them in game memory (L20 on the Steam Deck: the
//    Depths ground not drawn, Link lit wrongly). Now each GPU write keeps game memory's bytes as of its submission's
//    sync (its snapshot, `was`): a byte that differs from it later is the CPU's, newer than the GPU's work (the game
//    writes a buffer for its next use after the GPU is done with it). Such bytes go into the copy at the next sync,
//    and the copy back keeps them in game memory (and marks their page written, so that the copy takes it again);
//    the other bytes of the range get the GPU's. Unlike upstream, an unavailable or over-budget snapshot is fatal;
//    an untracked guest pool is also fatal instead of silently using the GPU-wins fallback.
// This fork keeps copies opt-in (TOTK_POOL_COPY=1); TOTK_POOL_IMPORT=1 wins. Integrated GPUs only; no frozen-region
// optimization is imported. The copies stay a candidate path: a machine that cannot support them keeps the imports it
// already had, so enabling them in the launcher cannot make the game fail to start (pool_copies_off below).
static int g_pool_copies = -1;
int vkb_pool_copies(void) {
    if (g_pool_copies < 0) {
#ifdef __linux__
        const char *copy = getenv("TOTK_POOL_COPY"), *imp = getenv("TOTK_POOL_IMPORT");
        g_pool_copies = copy && !strcmp(copy, "1") && !(imp && !strcmp(imp, "1"));
#else
        g_pool_copies = 0;
#endif
        VLOG("memory pools: %s", g_pool_copies ? "experimental host-visible copies" : "game memory imported");
    }
    return g_pool_copies;
}
// A copy the environment cannot keep (no asynchronous write watch, a discrete GPU, pool shadows on): imports for the
// whole run. Only before the first pool, while no copy holds game memory's bytes: a copy already filled would have to
// be written back first, and the checks below are properties of the machine, not of one pool.
static void pool_copies_off(const char *why) {
    if (g_npools) die("pool copies became unavailable after pools were copied: %s; restart without TOTK_POOL_COPY", why);
    g_pool_copies = 0;
    VLOG("memory pool copies disabled: %s (game memory imported)", why);
}

static const pool_ent *pool_find(uintptr_t addr, uint64_t len);
// ---- the pool table's read lock, held across one command's lookups ----
// A draw looks the table up 15 to 20 times (every vertex stream, index range, uniform and storage buffer of both
// stages, L13). Four recording threads take and drop that one read lock ~148 000 times a frame on the Deck, which
// showed up as 7.5 % of the process's CPU in the copy arm (pthread_rwlock_tryrdlock / _unlock, perf on case-perf3)
// while the lock itself never waited (pools 0.00 ms / 0 in the per-frame line): the cost is the shared cache line
// moving between cores, not contention. One command now takes it once, at its start, and every lookup in it nests.
// A thread holding it only ever holds the READ lock, and a writer of the table drops this thread's hold first
// (pool_hold_drop / pool_hold_restore), so a batch can never wait for a writer that waits for it.
static __thread int g_pool_held;                      // lookups this thread holds the read lock for
static _Atomic uint64_t g_pool_locks;                 // times the read lock was really taken (the per-frame log line)
static int g_pool_batch = -1;                         // TOTK_VK_NO_POOL_BATCH=1 (development A/B): lock per lookup
static int pool_batch_on(void) {
    if (g_pool_batch < 0) {
        const char *e = getenv("TOTK_VK_NO_POOL_BATCH");
        g_pool_batch = vkb_pool_copies() && !(e && *e && *e != '0');
    }
    return g_pool_batch;
}
static void pool_lock(void) {
    if (g_pool_held++) return;   // already ours further up this command
    atomic_fetch_add_explicit(&g_pool_locks, 1, memory_order_relaxed);
    vkb_rw_read(&g_pool_mu, LK_POOLS);
}
static void pool_unlock(void) {
    if (--g_pool_held) return;
    vkb_rw_read_end(&g_pool_mu);
}
// A writer of the table cannot take the write lock while this thread holds the read one — a draw's batched hold spans
// the very call that wants to update a copy — so its hold goes down first and comes back after. The depth is the
// writer's own nesting (at most one below a batched draw), never more than one lock here.
static int pool_hold_drop(void) {
    int d = g_pool_held;
    if (d) { g_pool_held = 0; vkb_rw_read_end(&g_pool_mu); }
    return d;
}
static void pool_hold_restore(int d) {
    if (!d) return;
    g_pool_held = 0;
    pool_lock();
    g_pool_held = d;
}
int vkb_pool_hold(void) {   // vkb_draw.c: one read lock for a whole command (0: the caller locks per lookup)
    if (!pool_batch_on()) return 0;
    pool_lock();
    return 1;
}
void vkb_pool_unhold(void) { pool_unlock(); }
uint64_t vkb_pool_lock_count(void) { return atomic_load_explicit(&g_pool_locks, memory_order_relaxed); }

// A GPU write into the copy of the pool whose buffer is buf (a pool made again at the same address is another one);
// fence 0: in the submission being recorded. was: game memory's bytes [lo, hi) at its submission's sync (NULL: none
// taken until sync; an unsafe snapshot budget fails explicitly).
typedef struct { uint64_t lo, hi, fence; VkBuffer buf; uint8_t *was; } pc_range;
enum { PC_SNAP_MAX = 16 << 20, PC_ORDERED_BYTES = 256, C16_UPDATE_BYTES = 2368 };
struct pc_ordered_upload {
    pc_ordered_upload *next;
    uint64_t address, last_use;
    unsigned size;
    int dirty, c16;
    uint8_t data[PC_ORDERED_BYTES], present[PC_ORDERED_BYTES];
};
static pc_range *g_pc_pend;   // g_pc_mu: GPU writes not yet in game memory
static int g_npc_pend, g_cappc_pend;
static uint64_t g_pc_snapshot_live, g_pc_upload_retired;
static pthread_mutex_t g_pc_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_pc_in_bytes, g_pc_back_bytes, g_pc_kept, g_pc_snap_bytes, g_pc_ns;   // the per-frame log line (g_pc_mu)
static uint64_t g_pc_back_ns;   // retire 线程 pc_back 全部耗时（诊断，g_pc_mu）| retire thread pc_back total time (diagnostic, g_pc_mu)
uint64_t mtl_pc_back_ns_take(void) {   // 诊断：取走并清零 retire 线程 pc_back 累计耗时 | Diagnostic: take and zero the retire thread pc_back cumulative time
    pthread_mutex_lock(&g_pc_mu);
    uint64_t v = g_pc_back_ns;
    g_pc_back_ns = 0;
    pthread_mutex_unlock(&g_pc_mu);
    return v;
}
static void pc_pend_add(VkBuffer buf, uint64_t addr, uint64_t len) {
    pthread_mutex_lock(&g_pc_mu);
    for (int k = g_npc_pend - 1; k >= 0 && k >= g_npc_pend - 8; k--)   // written again in this submission
        if (!g_pc_pend[k].fence && g_pc_pend[k].buf == buf && g_pc_pend[k].lo == addr && g_pc_pend[k].hi == addr + len) { pthread_mutex_unlock(&g_pc_mu); return; }
    if (g_npc_pend >= 65536) die("pool copies: too many outstanding GPU writes");
    if (g_npc_pend == g_cappc_pend) {
        g_cappc_pend = g_cappc_pend ? g_cappc_pend * 2 : 1024;
        if (!(g_pc_pend = realloc(g_pc_pend, sizeof *g_pc_pend * (size_t)g_cappc_pend))) die("pool copies: GPU writes");
    }
    g_pc_pend[g_npc_pend++] = (pc_range){addr, addr + len, 0, buf, NULL};
    pthread_mutex_unlock(&g_pc_mu);
}
static void pc_free_uploads(pc_ordered_upload *upload) {
    while (upload) {
        pc_ordered_upload *next = upload->next;
        free(upload);
        upload = next;
    }
}

// A range belongs to the live pool that backs the descriptor, not to a reused guest address.
static void pc_track_upload_bytes(uint64_t addr, VkDescriptorBufferInfo binding, unsigned size, uint64_t fence, int c16) {
    if (!addr || !size || size > binding.range || !binding.buffer) return;
    pool_lock();
    pool_ent *p = (pool_ent *)pool_find((uintptr_t)addr, size);
    if (!p || !p->cmap || p->buf != binding.buffer || addr - p->base != binding.offset) {
        pool_unlock();
        return;
    }
    pthread_mutex_lock(&g_pc_mu);
    pc_ordered_upload **link = &p->uploads;
    while (size) {
        const unsigned part = size < PC_ORDERED_BYTES ? size : PC_ORDERED_BYTES;
        while (*link && (*link)->address < addr) link = &(*link)->next;
        pc_ordered_upload *upload = *link;
        if (!upload || upload->address != addr) {
            upload = calloc(1, sizeof *upload);
            if (!upload) die("pool ordered upload tracking");
            upload->address = addr;
            upload->next = *link;
            *link = upload;
        }
        if (part > upload->size) upload->size = part;
        upload->last_use = fence;
        upload->c16 |= c16;
        addr += part;
        size -= part;
    }
    pthread_mutex_unlock(&g_pc_mu);
    pool_unlock();
}

static void pc_track_upload(uint64_t addr, VkDescriptorBufferInfo binding, uint64_t fence) {
    const unsigned bytes = binding.range < PC_ORDERED_BYTES ? (unsigned)binding.range : PC_ORDERED_BYTES;
    pc_track_upload_bytes(addr, binding, bytes, fence, 0);
}

void vkb_pool_track_ordered_upload(uint64_t addr, VkDescriptorBufferInfo binding) {
    if (!vkb_pool_copies()) return;
    const char *disabled = getenv("TOTK_VK_NO_ORDERED_EXPOSURE_UPLOAD");
    if (!disabled || strcmp(disabled, "1")) pc_track_upload(addr, binding, g_fence + 1);
}

void vkb_pool_track_terrain_c16_upload(uint64_t addr, VkDescriptorBufferInfo binding) {
    if (binding.range < C16_UPDATE_BYTES || !vkb_pool_copies()) return;
    static __thread int enabled = -1;
    if (enabled < 0) {
        const char *option = getenv("TOTK_VK_ORDERED_C16_UPLOAD");
        enabled = !option || !strcmp(option, "1");
    }
    if (enabled) pc_track_upload_bytes(addr, binding, C16_UPDATE_BYTES, g_fence + 1, 1);
}

// Keep ranges while a submission can still access them. Overlapping bindings only stage each byte once.
static void pc_expire_uploads(pool_ent *p) {
    for (pc_ordered_upload **link = &p->uploads; *link;) {
        pc_ordered_upload *upload = *link;
        if (upload->last_use <= g_pc_upload_retired) {
            *link = upload->next;
            free(upload);
        } else link = &upload->next;
    }
}

// Host writes to these bytes must be in queue order relative to older GPU reads and writes to the pool copy.
static inline void pc_store(const pool_ent *p, uint64_t addr, const uint8_t *src, uint64_t bytes) {
    if (!p->uploads) {
        memcpy(p->cmap + (addr - p->base), src, bytes);
        return;
    }
    const uint64_t origin = addr, end = addr + bytes;
    for (pc_ordered_upload *upload = p->uploads; upload && upload->address < end && addr < end;
         upload = upload->next) {
        const uint64_t edge = upload->address + upload->size;
        if (addr >= edge) continue;
        const uint64_t lo = addr > upload->address ? addr : upload->address;
        const uint64_t hi = end < edge ? end : edge;
        if (addr < lo) memcpy(p->cmap + (addr - p->base), src + (addr - origin), lo - addr);
        memcpy(upload->data + (lo - upload->address), src + (lo - origin), hi - lo);
        memset(upload->present + (lo - upload->address), 1, hi - lo);
        upload->dirty = 1;
        addr = hi;
    }
    if (addr < end) memcpy(p->cmap + (addr - p->base), src + (addr - origin), end - addr);
}
// g_pc_mu held: game memory [a, b) into p's copy. Inside an earlier submission's GPU write not back yet (from index i
// on) only the bytes the CPU changed since that write's snapshot; with no snapshot, or in a whole copy, none.
static void pc_put(const pool_ent *p, uint64_t a, uint64_t b, int i, int whole) {
    for (; i < g_npc_pend; i++) {
        const pc_range *r = &g_pc_pend[i];
        if (!r->fence || r->buf != p->buf || r->lo >= b || r->hi <= a) continue;
        uint64_t lo = r->lo > a ? r->lo : a, hi = r->hi < b ? r->hi : b;
        if (lo > a) pc_put(p, a, lo, i + 1, whole);
        if (!whole && r->was) {
            const uint8_t *g = (const uint8_t *)(uintptr_t)lo, *w = r->was + (lo - r->lo);
            for (uint64_t n = hi - lo, k = 0; k < n;) {
                uint64_t m = n - k < 64 ? n - k : 64;
                if (memcmp(g + k, w + k, m)) {
                    for (uint64_t x = k; x < k + m; x++) {
                        const uint8_t byte = g[x];
                        if (byte != w[x]) pc_store(p, lo + x, &byte, 1);
                    }
                }
                k += m;
            }
            g_pc_in_bytes += hi - lo;
        }
        if (hi < b) pc_put(p, hi, b, i + 1, whole);
        return;
    }
    pc_store(p, a, (const uint8_t *)(uintptr_t)a, b - a);
    g_pc_in_bytes += b - a;
}
static uint64_t g_pc_copy_ns;   // of g_pc_ns: copying (the rest is the write watch's scan; the log line, g_pc_mu)
static void pc_run(void *ctx, size_t off, size_t n) {   // nvn_dirty_runs: off from the pool's start
    const pool_ent *p = ctx;
    uint64_t t0 = runtime_now_ns();
    pc_put(p, p->lo + off, p->lo + off + n, 0, 0);
    g_pc_copy_ns += runtime_now_ns() - t0;
}
// Before submission `fence` is submitted (g_pool_mu read, g_pc_mu held): the pools it used brought up to date.
static void pc_sync_pool(pool_ent *p) {
    pc_expire_uploads(p);
    if (!p->cfilled) {   // the first use: all of it (writes up to now are in it)
        nvn_dirty_scan_who(NVN_SCAN_WHO_PC_SYNC);
        nvn_dirty_since((const void *)p->lo, p->hi - p->lo, UINT64_MAX);
        p->cstamp = nvn_dirty_now();
        uint64_t t0 = runtime_now_ns();
        pc_put(p, p->lo, p->hi, 0, 1);
        g_pc_copy_ns += runtime_now_ns() - t0;
        p->cfilled = 1;
        return;
    }
    // The stamp before the look: a page another thread's scan stamps meanwhile is copied again next time, not missed
    // (the pages this look finds written are newer than it too: copied twice, a few MiB a frame).
    uint64_t stamp = nvn_dirty_now();
    int r = nvn_dirty_runs((const void *)p->lo, p->hi - p->lo, p->cstamp, 0, pc_run, p);
    p->cstamp = stamp;
    // Not tracked: in the guest window anything may have written it, so all of it; outside (a pool whose storage is
    // ours, totk_vpool_win.c) the game cannot write it, and its first copy holds what the CPU gave it.
    if (r < 0 && p->lo >= GUEST_LO && p->hi <= GUEST_HI)
        die("pool copies: write watch became unavailable; restart without TOTK_POOL_COPY");
}
// The caller holds the pool table through both sync and upload recording.
static void pc_sync_locked(uint64_t fence) {
    uint64_t t0 = runtime_now_ns();
    pthread_mutex_lock(&g_pc_mu);
    // once a submission: with partial submission (vkb_mt_submit) at the first part that uses the pool, as the GPU may be
    // reading the copy for the parts already submitted
    for (int i = 0; i < g_npools; i++)
        if (g_pools[i].cmap && g_pools[i].pc_sub != fence && __atomic_load_n(&g_pools[i].used_sub, __ATOMIC_RELAXED) == fence) {
            pc_sync_pool(&g_pools[i]);
            g_pools[i].pc_sub = fence;
        }
    uint64_t ts = runtime_now_ns();
    for (int k = 0; k < g_npc_pend; k++) {   // this submission's GPU writes: game memory as the GPU starts from it
        pc_range *r = &g_pc_pend[k];
        if (r->fence) continue;
        r->fence = fence;
        uint64_t bytes = r->hi - r->lo;
        // No silent GPU-wins fallback: it can discard a newer CPU write.
        if (bytes > PC_SNAP_MAX || bytes > (256ull << 20) - g_pc_snapshot_live || !(r->was = malloc(bytes)))
            die("pool copies: GPU write snapshot budget exceeded; restart without TOTK_POOL_COPY");
        memcpy(r->was, (const void *)(uintptr_t)r->lo, bytes);
        g_pc_snapshot_live += bytes;
        g_pc_snap_bytes += bytes;
    }
    g_pc_copy_ns += runtime_now_ns() - ts;
    g_pc_ns += runtime_now_ns() - t0;
    pthread_mutex_unlock(&g_pc_mu);
}
// g_pc_mu held: write r of a completed submission, from p's copy into game memory. With a snapshot, a byte the CPU
// changed since it stays. Compare/exchange closes the race between comparing and writing. After the GPU watch
// reset, explicitly mark the entire range: a CPU store can race with that reset even on a byte we did not keep.
// the GPU's bytes put in are also put into the snapshots of later writes not back yet (from index k on): for those
// they are what their GPU started from, not changes of the CPU.
static void pc_back(const pool_ent *p, const pc_range *r, int k) {
    uint64_t pb_t0 = runtime_now_ns();
    dm_guest_write_prepare((void *)(uintptr_t)r->lo, r->hi - r->lo);
    void *tok = nvn_dirty_gpu_write_begin((void *)(uintptr_t)r->lo, r->hi - r->lo);
    const uint8_t *c = p->cmap + (r->lo - p->base);
    uint8_t *g = (uint8_t *)(uintptr_t)r->lo;
    uint64_t n = r->hi - r->lo, kept = 0, kept_page = UINT64_MAX;
    if (!r->was) die("pool copies: completed GPU write has no snapshot");
    for (uint64_t x = 0; x < n;) {
        uint64_t end = x + 1;
        if (!((r->lo + x) & 7) && n - x >= 8) {
            uint64_t before, value;
            memcpy(&before, r->was + x, 8);
            memcpy(&value, c + x, 8);
            // Unchanged GPU words need no store, regardless of a CPU update.
            if (before == value || __atomic_compare_exchange_n((uint64_t *)(void *)(g + x),
                    &before, value, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) { x += 8; continue; }
            end = x + 8;
        }
        // A changed word, unaligned prefix or tail: preserve CPU bytes while
        // still publishing the neighbouring bytes the GPU actually changed.
        for (; x < end; x++) {
            uint8_t before = r->was[x];
            if (before == c[x] || __atomic_compare_exchange_n(g + x, &before, c[x], 0,
                    __ATOMIC_RELAXED, __ATOMIC_RELAXED)) continue;
            uint64_t page = (r->lo + x) >> 12;
            if (page != kept_page) { kept_page = page; kept++; }
        }
    }
    nvn_dirty_gpu_write_end(tok);
    if (!nvn_dirty_mark_range(g, n) && r->lo >= GUEST_LO && r->hi <= GUEST_HI)
        die("pool copies: writeback range lost its dirty tracking");
    g_pc_kept += kept;
    for (int j = k; j < g_npc_pend; j++) {   // the GPU's bytes into the snapshots of later writes over them
        pc_range *o = &g_pc_pend[j];
        if (o == r || !o->was || o->buf != r->buf || o->lo >= r->hi || o->hi <= r->lo) continue;
        uint64_t lo = o->lo > r->lo ? o->lo : r->lo, hi = o->hi < r->hi ? o->hi : r->hi;
        for (uint64_t a = lo; a < hi;) {   // where game memory now holds the copy's bytes (all but the kept ones): whole
            uint64_t m = hi - a < 4096 ? hi - a : 4096;
            if (!memcmp(g + (a - r->lo), c + (a - r->lo), m)) { memcpy(o->was + (a - o->lo), c + (a - r->lo), m); a += m; continue; }
            for (uint64_t e = a + m; a < e; a++) if (g[a - r->lo] == c[a - r->lo]) o->was[a - o->lo] = c[a - r->lo];
        }
    }
    g_pc_back_bytes += n;
    g_pc_back_ns += runtime_now_ns() - pb_t0;
}
// Retire thread, submission `fence` complete: its GPU writes from the copies into game memory (pc_back).
static void pc_writeback(uint64_t fence) {
    if (!vkb_pool_copies()) return;
    pool_lock();
    pthread_mutex_lock(&g_pc_mu);
    for (int k = 0; k < g_npc_pend;) {
        pc_range r = g_pc_pend[k];
        if (!r.fence || r.fence > fence) { k++; continue; }
        g_pc_pend[k] = g_pc_pend[--g_npc_pend];   // out of the list first: pc_back walks the others
        const pool_ent *p = pool_find((uintptr_t)r.lo, r.hi - r.lo);
        if (p && p->buf == r.buf && p->cmap) pc_back(p, &r, 0);   // else the pool is gone, and with it what its GPU writes meant
        if (r.was) g_pc_snapshot_live -= r.hi - r.lo;
        free(r.was);
    }
    g_pc_upload_retired = fence;
    pthread_mutex_unlock(&g_pc_mu);
    pool_unlock();
}
// A pool as a host-visible copy of [a, b) (pc_sync fills it at its first use). 0: no memory.
static int pc_alloc(uintptr_t a, uintptr_t b, VkBuffer *out_buf, uint8_t **map, uint32_t *h) {
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = b - a,
        .usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT |
                 VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT |
                 VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    VkBuffer buf;
    if (!vk_check(vk.vkCreateBuffer(vkc.device, &bi, NULL, &buf), "pool copy buffer")) return 0;
    if (!(*h = vkb_poolmem_alloc(buf, map))) {
        VLOG("memory %#llx..%#llx: no memory for its copy", (unsigned long long)a, (unsigned long long)b);
        vk.vkDestroyBuffer(vkc.device, buf, NULL);
        return 0;
    }
    *out_buf = buf;
    return 1;
}

static void pool_copy_log(void) {
    if (!vkb_pool_copies()) return;
    pthread_mutex_lock(&g_pc_mu);
    VLOG("pool copies cumulative: in %.1f MiB, back %.1f MiB, observed kept CPU pages %llu, snapshots %.1f MiB (live %.1f); "
         "sync %.1f ms (copy %.1f ms, back %.1f ms)", g_pc_in_bytes / 1048576.0, g_pc_back_bytes / 1048576.0,
         (unsigned long long)g_pc_kept, g_pc_snap_bytes / 1048576.0, g_pc_snapshot_live / 1048576.0,
         g_pc_ns / 1000000.0, g_pc_copy_ns / 1000000.0, g_pc_back_ns / 1000000.0);
    pthread_mutex_unlock(&g_pc_mu);
}

void mtl_pool_add(const void *mem, uint64_t size) {
    backend_init();
    if (!g_ok || !mem || !size) return;
    int copy = vkb_pool_copies();
#ifdef __linux__
    // The copies need three things of the machine. Any one missing is a property of this Deck/driver, not of this
    // pool, so the whole run keeps the imports it would have had before the candidate was enabled.
    if (copy) {
        uint64_t probe, page;
        if (plat_written_pages(GUEST_LO, 4096, &probe, 1, &page) < 0)
            pool_copies_off("no asynchronous write watch");
        else if (vkc.props.deviceType != VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU)
            pool_copies_off("a discrete GPU");
        else if (vkb_shadow_on())
            pool_copies_off("pool shadows are on");
        copy = g_pool_copies;
    }
#endif
    uintptr_t align = copy ? 4096 : vkc.host_pointer_alignment ? vkc.host_pointer_alignment : 4096;
    uintptr_t lo = (uintptr_t)mem;
    if (align & (align - 1) || size > UINTPTR_MAX - lo || lo + size > UINTPTR_MAX - (align - 1))
        die("invalid memory pool bounds");
    uintptr_t hi = lo + size, a = lo & ~(align - 1), b = (hi + align - 1) & ~(align - 1);
#ifdef __linux__
    if (copy && !linux_host_readable(a, b - a)) return;   // virtual/inaccessible pools keep their separate NVN path
#endif
    VkBuffer buf;
    VkDeviceMemory dm = VK_NULL_HANDLE;
    uint8_t *cmap = NULL;
    uint32_t ch = 0;
    void *host_ref = NULL;
#ifdef __linux__
    /* Copy-backed pools also read/write the source on the CPU. Protect their
       full source span and imports' alignment padding before touching it. */
    host_ref = plat_memory_hold(a, b - a);
    if (!host_ref) die("pool host reference allocation");
#endif
    if (copy ? !pc_alloc(a, b, &buf, &cmap, &ch) : !import_host(a, b, &buf, &dm)) {
#ifdef __linux__
        plat_memory_release(host_ref);
#endif
        if (copy) die("pool copy allocation failed");
        return;
    }
    int hold = pool_hold_drop();   // a batched draw on this thread holds the read lock (pool_hold_drop)
    vkb_rw_write(&g_pool_mu, LK_POOLS);
    if (g_npools == g_capools) {
        g_capools = g_capools ? g_capools * 2 : 64;
        g_pools = realloc(g_pools, (size_t)g_capools * sizeof *g_pools);
        if (!g_pools) die("pool table");
    }
    if (copy) for (int j = 0; j < g_npools; j++)
        if (g_pools[j].lo < hi && lo < g_pools[j].hi)
            die("experimental pool copies cannot alias overlapping pools; restart without TOTK_POOL_COPY");
    int i = g_npools;
    while (i > 0 && g_pools[i - 1].lo > lo) { g_pools[i] = g_pools[i - 1]; i--; }
    g_pools[i] = (pool_ent){lo, hi, a, buf, dm, mem, b - a};
    g_pools[i].host_ref = host_ref;
    g_pools[i].cmap = cmap; g_pools[i].ch = ch;
    g_npools++;
    for (int j = i - 4; j <= i + 4; j++)   // overlapping pools: one copy each would diverge, so neither is copied
        if (j >= 0 && j < g_npools && j != i && g_pools[j].lo < hi && lo < g_pools[j].hi) {
            static int said;
            if (said++ < 8) VLOG("memory pool %p+%#llx overlaps pool %#llx..%#llx: neither is copied to device memory", mem,
                                 (unsigned long long)size, (unsigned long long)g_pools[j].lo, (unsigned long long)g_pools[j].hi);
            g_pools[i].no_shadow = g_pools[j].no_shadow = 1;
            if (g_pools[j].sh) { vkb_shadow_free(g_pools[j].sh); g_pools[j].sh = 0; }
        }
    g_pool_bytes += hi - lo;
    static unsigned said;
    if (said++ < 4) VLOG("memory pool %p+%#llx %s (%d pools, %.1f MiB)", mem, (unsigned long long)size,
                       copy ? "copied" : "imported", g_npools, g_pool_bytes / 1048576.0);
    else if (vkc.has_checkpoints || vkc.has_buffer_marker)   // with the deletions: a lost device's copies against the pool table
        VLOG("memory pool %p %#llx..%#llx imported as %#llx..%#llx (present %llu)", mem, (unsigned long long)lo, (unsigned long long)hi,
             (unsigned long long)a, (unsigned long long)b, (unsigned long long)vkb_frame());
    vkb_rw_write_end(&g_pool_mu);
    pool_hold_restore(hold);
}

static void destroy_later(VkImageView view, VkImage img, VkDeviceMemory mem, VkBuffer buf);
static void destroy_later_release(VkImageView view, VkImage img, VkDeviceMemory mem, VkBuffer buf,
                                  void (*release)(void *), void *arg);
#ifdef __linux__
typedef struct pool_release { void *host_ref; void (*release)(void *); void *arg; } pool_release;
static void pool_release_backing(void *opaque) {
    pool_release *r = opaque;
    plat_memory_release(r->host_ref);
    if (r->release) r->release(r->arg);
    free(r);
}
#endif
void mtl_pool_del(const void *mem) {
    mtl_pool_del_release(mem, NULL, NULL);
}
void mtl_pool_del_release(const void *mem, void (*release)(void *), void *arg) {
    if (g_ok != 1) { if (release) release(arg); return; }
    pool_ent e = {0};
    int hold = pool_hold_drop();
    vkb_rw_write(&g_pool_mu, LK_POOLS);
    for (int i = 0; i < g_npools; i++)
        if (g_pools[i].key == mem) {
            e = g_pools[i];
            memmove(&g_pools[i], &g_pools[i + 1], (size_t)(g_npools - i - 1) * sizeof *g_pools);
            g_npools--;
            g_pool_bytes -= e.hi - e.lo;
            break;
        }
    if (e.sh) vkb_shadow_free(e.sh);
    if (e.ch) vkb_poolmem_free(e.ch);
    if (e.buf) wb_forget(e.buf);
    pc_free_uploads(e.uploads);
    vkb_rw_write_end(&g_pool_mu);
    pool_hold_restore(hold);
    if (!e.buf) { if (release) release(arg); return; }
#ifdef __linux__
    if (e.host_ref) {
        pool_release *r = malloc(sizeof *r);
        if (!r) die("pool reference retirement allocation");
        *r = (pool_release){e.host_ref, release, arg};
        release = pool_release_backing; arg = r;
    }
#endif
    if (vkc.has_checkpoints || vkc.has_buffer_marker) VLOG("memory pool %p %#llx..%#llx deleted (present %llu)", mem, (unsigned long long)e.lo, (unsigned long long)e.hi, (unsigned long long)vkb_frame());
    // No wait for the GPU here (the translation thread deletes pools in queue order since 2026-10-28, hle_nvn.c
    // x_poolrel): the game waited for the GPU work that used the pool; its copy in device memory is reused after the
    // submission being recorded (vkb_shadow_free), the import goes after it too (below).
    // A submission of another game thread may be being recorded already and have copied from the pool (the copies of
    // recently used pools at its start, sync_gather): the import goes when that submission is done (destroy_later).
    destroy_later_release(VK_NULL_HANDLE, VK_NULL_HANDLE, e.mem, e.buf, release, arg);
}

void mtl_pool_invalidate(const pool_t *p, uint64_t off, uint64_t n) { (void)p; (void)off; (void)n; }   // zero-copy: nothing cached

static __thread int g_pool_last;   // the entry this thread found last (draws use a few pools over and over)
static const pool_ent *pool_find(uintptr_t addr, uint64_t len) {   // g_pool_mu held
    if (len > UINT64_MAX - addr) return NULL;
    uint64_t end = (uint64_t)addr + len;
    if (g_pool_last < g_npools && addr >= g_pools[g_pool_last].lo && end <= g_pools[g_pool_last].hi) return &g_pools[g_pool_last];
    int lo = 0, hi = g_npools - 1, found = -1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        if (g_pools[m].lo <= addr) { found = m; lo = m + 1; } else hi = m - 1;
    }
    for (int i = found; i >= 0 && i > found - 4; i--)   // nested / adjacent pools: the closest few that start below
        if (addr >= g_pools[i].lo && end <= g_pools[i].hi) { g_pool_last = i; return &g_pools[i]; }
    return NULL;
}

// ---------------- copies of the pools in device memory (discrete GPUs; memory: vkb_shadow.c) ----------------
// Game memory is host memory imported into Vulkan, so on a discrete GPU every vertex, index and constant a draw reads
// crosses PCIe: on the Great Sky Island 28 of the frame's 34 ms of GPU time were spent inside render passes, 7.6 ms with
// the pools copied to device memory (experiment, 2026-10-24). A pool the GPU uses gets a copy in device memory; in a
// submission, once the copy is current, every GPU access to the pool goes to it (vkb_pool_addr). Keeping it current:
//  - CPU writes: pages written since the copy was last brought up to date (the write watch, nvn_dirty_runs) are copied
//    in when the pool is first used in a submission. In a render pass (no copies there) a pool with written pages stays
//    in game memory until the pass ends, unless a shader writes it (then the pass ends); a clean one switches at once.
//    At the first pass of a submission, the pools used in the two before are brought up to date together.
//  - GPU writes (shader stores, buffer copies, uniform updates, texture-to-buffer copies) go to the copy and are copied
//    back to game memory at the end of the submission, through host memory and the retire thread (wb_merge), which
//    leaves alone the pages the CPU wrote meanwhile (the CPU reads the results after the game's wait).
//    In a page the CPU also wrote, the GPU gets the bytes the CPU left unchanged (snap_take, wb_bytes); without a
//    snapshot (the CPU wrote there before the GPU write was recorded) the page stays the CPU's (counted in the log line).
// Pages the copy back writes are not CPU writes; were the write watch to count them, they would only be copied in again.
// The game writes memory for a submission before it is submitted, and does not overwrite what the GPU still reads (it
// waits for the GPU first), so bringing a copy up to date early (ahead, or for the whole pool) does not change results.
// Integrated GPUs (the Steam Deck) read host memory at full speed: no copies there (vkb_shadow_on).
typedef struct { VkBuffer src, dst; VkDeviceSize soff, doff, n; uint64_t base, stamp; } wb_t;   // base: the pool's import address; stamp: its copy's
static wb_t *g_wb;                 // GPU-written ranges of copies in this submission: back to game memory at its end
static int g_nwb, g_capwb;
static VkBufferCopy *g_runs;       // copies being gathered (sync_gather / sync_flush)
static int g_nruns, g_caruns;
typedef struct { VkBuffer src, dst; int first, n; uint64_t base; } run_grp;   // base: the source pool's import address
static run_grp *g_grp;
static int g_ngrp, g_capgrp;
static uint64_t g_shadow_budget, g_presync_sub;
static uint64_t g_sh_in, g_sh_in_bytes, g_sh_out_bytes, g_sh_deferred, g_sh_scan_ns;   // the per-frame log line

static void shadow_barrier(VkCommandBuffer cb, VkPipelineStageFlags2 src, VkAccessFlags2 sa, VkPipelineStageFlags2 dst, VkAccessFlags2 da) {
    VkMemoryBarrier2 mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = src, .srcAccessMask = sa, .dstStageMask = dst, .dstAccessMask = da};
    VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vk.vkCmdPipelineBarrier2(cb, &dep);
}
static void run_put(VkBuffer src, VkBuffer dst, VkDeviceSize soff, VkDeviceSize doff, VkDeviceSize n, uint64_t base) {
    if (g_nruns == g_caruns) {
        g_caruns = g_caruns ? g_caruns * 2 : 256;
        if (!(g_runs = realloc(g_runs, sizeof *g_runs * (size_t)g_caruns))) die("pool copy runs");
    }
    if (!g_ngrp || g_grp[g_ngrp - 1].src != src || g_grp[g_ngrp - 1].dst != dst) {
        if (g_ngrp == g_capgrp) {
            g_capgrp = g_capgrp ? g_capgrp * 2 : 64;
            if (!(g_grp = realloc(g_grp, sizeof *g_grp * (size_t)g_capgrp))) die("pool copy groups");
        }
        g_grp[g_ngrp++] = (run_grp){src, dst, g_nruns, 0, base};
    }
    g_runs[g_nruns++] = (VkBufferCopy){soff, doff, n};
    g_grp[g_ngrp - 1].n++;
    g_sh_in_bytes += n;
}
static void run_written(void *ctx, size_t off, size_t n) {   // nvn_dirty_runs: off from the pool's start
    const pool_ent *p = ctx;
    VkDeviceSize o = (p->lo - p->base) + off;
    run_put(p->buf, p->sbuf, o, p->soff + o, n, p->base);
}
static void sync_flush(void) {   // the gathered copies, outside a pass (threads recording: in the prologue)
    if (!g_nruns) return;
    int mt = t_recording;
    if (mt) vkb_pro_begin();
    else pass_end_why(PE_SHADOW);
    VkCommandBuffer cb = vkb_cmd();
    vkb_checkpoint("pool copies in", NULL, NULL);
    shadow_barrier(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                   VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    for (int g = 0; g < g_ngrp; g++) {
        if (vkc.has_checkpoints || vkc.has_buffer_marker) {   // which pool each copy reads (a lost device stopped in one, 2026-10-27)
            const VkBufferCopy *r = &g_runs[g_grp[g].first];
            VkDeviceSize n = 0;
            for (int k = 0; k < g_grp[g].n; k++) n += r[k].size;
            char k1[32], k2[32];
            snprintf(k1, sizeof k1, "%llx", (unsigned long long)(g_grp[g].base + r[0].srcOffset));
            snprintf(k2, sizeof k2, "%d runs %llu bytes", g_grp[g].n, (unsigned long long)n);
            vkb_checkpoint("pool copy in", k1, k2);
        }
        vk.vkCmdCopyBuffer(cb, g_grp[g].src, g_grp[g].dst, (uint32_t)g_grp[g].n, &g_runs[g_grp[g].first]);
    }
    shadow_barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
    g_sh_in += (uint64_t)g_nruns;
    g_nruns = g_ngrp = 0;
    if (mt) vkb_pro_end();
}
// Gathers the copies that bring p's copy up to date for submission sub (g_pool_mu held). 1: current once they are
// recorded (sync_flush); 0: p stays in game memory for now (a pass is open, copies are needed and may_end is 0) or
// for good (no_shadow).
static int sync_gather(pool_ent *p, uint64_t sub, int may_end) {
    if (p->no_shadow) return 0;
    // GPU writes of an earlier submission not yet in game memory (wb_merge): the copy is the only current one
    if (p->wb_sub && p->wb_sub <= g_fence && !mtl_wait(p->wb_sub, 0)) may_end = 1;
    if (!may_end && vkb_in_pass() && p->defer_pass == vkb_pass_serial()) return 0;   // already found written in this pass
    if (!p->sh) {
        if (!g_shadow_budget) {   // half of the largest device-local heap
            for (uint32_t h = 0; h < vkc.memory.memoryHeapCount; h++)
                if ((vkc.memory.memoryHeaps[h].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) && vkc.memory.memoryHeaps[h].size / 2 > g_shadow_budget)
                    g_shadow_budget = vkc.memory.memoryHeaps[h].size / 2;
            VLOG("copies of memory pools: up to %llu MiB of device memory", (unsigned long long)(g_shadow_budget >> 20));
        }
        const char *why = !nvn_dirty_tracked((const void *)p->lo, p->hi - p->lo) ? "its writes are not tracked"
                        : vkb_shadow_bytes() + p->bytes > g_shadow_budget ? "over the device memory budget"
                        : !(p->sh = vkb_shadow_alloc(p->bytes, &p->sbuf, &p->soff)) ? "no device memory" : NULL;
        if (why) {
            p->no_shadow = 1;
            static int said;
            if (said++ < 16) VLOG("[temporary] memory pool %#llx+%#llx stays in game memory: %s", (unsigned long long)p->lo, (unsigned long long)(p->hi - p->lo), why);
            return 0;
        }
        p->filled = 0;
    }
    nvn_dirty_scan_who(NVN_SCAN_WHO_SYNC_GATHER);
    uint64_t t0 = runtime_now_ns();
    int first = g_nruns, grp = g_ngrp;
    uint64_t bytes0 = g_sh_in_bytes;
    if (!p->filled) {
        nvn_dirty_since((const void *)p->lo, p->hi - p->lo, UINT64_MAX);   // writes so far are in the whole copy
        run_put(p->buf, p->sbuf, 0, p->soff, p->bytes, p->base);
    } else if (nvn_dirty_runs((const void *)p->lo, p->hi - p->lo, p->stamp, 65536, run_written, p) < 0) {
        p->no_shadow = 1;   // its writes can no longer be told
        vkb_shadow_free(p->sh); p->sh = 0;
        return 0;
    }
    uint64_t stamp = nvn_dirty_now();
    g_sh_scan_ns += runtime_now_ns() - t0;
    if (g_nruns > first && vkb_in_pass() && !may_end) {   // copies need the pass to end: game memory for the rest of it
        g_sh_in_bytes = bytes0;
        g_nruns = first; g_ngrp = grp;
        if (grp) g_grp[grp - 1].n = first - g_grp[grp - 1].first;
        p->defer_pass = vkb_pass_serial();
        g_sh_deferred++;
        return 0;
    }
    p->filled = 1;
    p->stamp = stamp;
    p->sync_sub = sub;
    return 1;
}
// What a GPU write's range held before it, for wb_merge: in a page the CPU also wrote, the GPU gets every byte the CPU
// left unchanged (game memory still equal to "before") instead of the whole page going to the CPU. Page by page, the
// GPU's writes next to the CPU's were lost (about 20 pages a frame on the Great Sky Island) and the stale bytes came back
// into the copy at its next update: the game makes vertex data on the GPU in buffers it also writes from the CPU, and
// meshes got stray vertices (L13 in dev-local/docs/issues.md).
// "Before" comes from the copy itself, copied on the GPU just ahead of the write into host memory of the slot (bf_*): it
// is game memory as of the copy's last update, whatever the CPU writes meanwhile (the game writes the next frame while
// this one is recorded). Where the CPU has not written the range's pages since the update, game memory is "before"
// itself and is copied on the CPU (no GPU copy, no barriers); in a pass on one recording thread with pages the CPU
// wrote (no copy possible there), the page rule stays.
typedef struct wb_snap_s { uint64_t addr, len; uint8_t *data; int owned; } wb_snap_t;
static wb_snap_t *g_snaps;   // this submission's (shadow_writeback hands them to its retire job)
static int g_nsnaps, g_capsnaps;
static uint64_t g_snap_bytes;
enum { BF_CAP = 16u << 20 };
typedef struct { VkBuffer buf; VkDeviceMemory mem; uint8_t *map; } bfst_t;
static bfst_t g_bfst[VKB_SLOTS];   // per slot: "before" copies, read by the retire thread once the submission is done
static VkDeviceSize g_bf_used;     // in the current submission's slot
static uint8_t *bf_map(int slot, VkBuffer *buf) {
    bfst_t *b = &g_bfst[slot];
    if (!b->map) {
        VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = BF_CAP, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        if (!vk_check(vk.vkCreateBuffer(vkc.device, &bi, NULL, &b->buf), "copy back before-buffer")) return NULL;
        VkMemoryRequirements req;
        vk.vkGetBufferMemoryRequirements(vkc.device, b->buf, &req);
        uint32_t type = UINT32_MAX, want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        for (int pass = 0; pass < 2 && type == UINT32_MAX; pass++)   // cached first: the CPU reads it
            for (uint32_t i = 0; i < vkc.memory.memoryTypeCount && type == UINT32_MAX; i++) {
                VkMemoryPropertyFlags f = vkc.memory.memoryTypes[i].propertyFlags;
                if ((req.memoryTypeBits & (1u << i)) && (f & want) == want && (pass || (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT))) type = i;
            }
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type};
        void *m;
        vkb_mtag = MT_COPY_BACK;
        if (type == UINT32_MAX || !vk_check(vk.vkAllocateMemory(vkc.device, &ai, NULL, &b->mem), "copy back before-memory")) {
            vk.vkDestroyBuffer(vkc.device, b->buf, NULL); b->buf = VK_NULL_HANDLE; return NULL;
        }
        vk.vkBindBufferMemory(vkc.device, b->buf, b->mem, 0);
        if (!vk_check(vk.vkMapMemory(vkc.device, b->mem, 0, VK_WHOLE_SIZE, 0, &m), "copy back before-map")) return NULL;
        b->map = m;
    }
    *buf = b->buf;
    return b->map;
}
static wb_snap_t *snap_new(uint64_t addr, uint64_t len) {   // NULL: the same range already has one
    for (int k = g_nsnaps - 1; k >= 0 && k >= g_nsnaps - 8; k--)
        if (g_snaps[k].addr == addr && g_snaps[k].len == len) return NULL;   // written again: the first "before" counts
    if (g_nsnaps == g_capsnaps) {
        g_capsnaps = g_capsnaps ? g_capsnaps * 2 : 256;
        if (!(g_snaps = realloc(g_snaps, sizeof *g_snaps * (size_t)g_capsnaps))) die("copy back snapshots");
    }
    wb_snap_t *s = &g_snaps[g_nsnaps++];
    *s = (wb_snap_t){addr, len, NULL, 0};
    return s;
}
static void snap_take(const pool_ent *p, uint64_t addr, uint64_t len) {
    VkDeviceSize n = (len + 15) & ~(VkDeviceSize)15;
    VkBuffer bf;
    uint8_t *map;
    nvn_dirty_scan_who(NVN_SCAN_WHO_SNAP_TAKE);
    int cpu_wrote = nvn_dirty_since((const void *)(uintptr_t)addr, len, p->stamp);   // else game memory is "before" itself
    if (cpu_wrote && (t_recording || !vkb_in_pass()) && g_bf_used + n <= BF_CAP && (map = bf_map(vkb_slot(), &bf))) {
        wb_snap_t *s = snap_new(addr, len);
        if (!s) return;
        s->data = map + g_bf_used;
        if (t_recording) vkb_pro_begin();   // threads recording: in the prologue, after the copy's update there
        VkCommandBuffer cb = vkb_cmd();
        shadow_barrier(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        VkBufferCopy r = {p->soff + (addr - p->base), g_bf_used, len};
        vk.vkCmdCopyBuffer(cb, p->sbuf, bf, 1, &r);
        shadow_barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                       VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_HOST_READ_BIT);
        if (t_recording) vkb_pro_end();
        g_bf_used += n;
        return;
    }
    if (cpu_wrote) return;   // and no copy possible: the page rule
    if (g_snap_bytes + len > (64u << 20)) return;   // a bound: GPU writes per submission are far below it
    wb_snap_t *s = snap_new(addr, len);
    if (!s) return;
    if (!(s->data = malloc(len))) die("copy back snapshot");
    memcpy(s->data, (const void *)(uintptr_t)addr, len);
    s->owned = 1;
    g_snap_bytes += len;
}
static void wb_add(pool_ent *p, uint64_t addr, uint64_t len) {   // a GPU write to p's copy (g_pool_mu written, or read + g_wb_mu)
    __atomic_store_n(&p->wb_sub, g_fence + 1, __ATOMIC_RELAXED);
    snap_take(p, addr, len);
    VkDeviceSize o = addr - p->base;
    if (g_nwb && g_wb[g_nwb - 1].dst == p->buf && o <= g_wb[g_nwb - 1].doff + g_wb[g_nwb - 1].n && g_wb[g_nwb - 1].doff <= o + len) {
        wb_t *w = &g_wb[g_nwb - 1];   // overlaps or touches the last one: merged
        VkDeviceSize lo = w->doff < o ? w->doff : o, hi = w->doff + w->n > o + len ? w->doff + w->n : o + len;
        w->soff -= w->doff - lo; w->doff = lo; w->n = hi - lo;
        return;
    }
    if (g_nwb == g_capwb) {
        g_capwb = g_capwb ? g_capwb * 2 : 256;
        if (!(g_wb = realloc(g_wb, sizeof *g_wb * (size_t)g_capwb))) die("pool copies back");
    }
    g_wb[g_nwb++] = (wb_t){p->sbuf, p->buf, p->soff + o, o, len, p->base, p->stamp};
}
static void wb_forget(VkBuffer host) {   // a pool deleted (g_pool_mu held): its writes have nowhere to go
    for (int k = 0; k < g_nwb;) if (g_wb[k].dst == host) g_wb[k] = g_wb[--g_nwb]; else k++;
}
static int wb_cmp(const void *a, const void *b) {
    const wb_t *x = a, *y = b;
    if (x->dst != y->dst) return (uintptr_t)x->dst < (uintptr_t)y->dst ? -1 : 1;
    return x->doff < y->doff ? -1 : x->doff > y->doff;
}
// The copy back goes through host memory of the submission's slot (wbst_t): the GPU copies the written ranges there,
// and when the submission has completed the retire thread copies them into game memory, page by page, except pages
// the CPU wrote since the copy was brought up to date (wb_merge). Copied straight into game memory, the whole range
// overwrote what the game's CPU wrote there meanwhile: about 45% of the ranges on the Great Sky Island (2026-10-24).
// The game's own writes are newer than the GPU's there (it writes a buffer for its next use after the GPU's), so the
// CPU's pages win. A slot is reused only after its submission has retired, so its host memory is free by then.
typedef struct { VkBuffer buf; VkDeviceMemory mem; uint8_t *map; VkDeviceSize cap; } wbst_t;
static wbst_t g_wbst[VKB_SLOTS];
static uint64_t *g_wb_ranges;   // per range of the last shadow_writeback: guest address, bytes, stamp, offset in the slot's memory
static int g_wb_nranges;
static uint64_t g_wb_kept_pages, g_wb_pages;   // pages left to the CPU's writes / all pages copied back (the log line)
static uint64_t g_wb_byte_pages;               // pages both wrote, merged byte by byte (wb_bytes)
static wb_snap_t *g_wb_snaps;                  // the last shadow_writeback's snapshots, for its retire job
static int g_wb_nsnaps;
static uint8_t *wbst_get(int slot, VkDeviceSize need, VkBuffer *buf) {   // the slot's host memory, at least need bytes
    wbst_t *s = &g_wbst[slot];
    if (s->cap < need) {
        if (s->buf) { vk.vkDestroyBuffer(vkc.device, s->buf, NULL); vk.vkFreeMemory(vkc.device, s->mem, NULL); }
        *s = (wbst_t){0};
        VkDeviceSize cap = 1u << 20;
        while (cap < need) cap *= 2;
        VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = cap, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        if (!vk_check(vk.vkCreateBuffer(vkc.device, &bi, NULL, &s->buf), "copy back buffer")) die("copy back buffer");
        VkMemoryRequirements req;
        vk.vkGetBufferMemoryRequirements(vkc.device, s->buf, &req);
        uint32_t type = UINT32_MAX, want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        for (int pass = 0; pass < 2 && type == UINT32_MAX; pass++)   // cached first: the CPU reads it
            for (uint32_t i = 0; i < vkc.memory.memoryTypeCount && type == UINT32_MAX; i++) {
                VkMemoryPropertyFlags f = vkc.memory.memoryTypes[i].propertyFlags;
                if ((req.memoryTypeBits & (1u << i)) && (f & want) == want && (pass || (f & VK_MEMORY_PROPERTY_HOST_CACHED_BIT))) type = i;
            }
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type};
        vkb_mtag = MT_COPY_BACK;
        if (type == UINT32_MAX || !vk_check(vk.vkAllocateMemory(vkc.device, &ai, NULL, &s->mem), "copy back memory")) die("copy back memory");
        vk.vkBindBufferMemory(vkc.device, s->buf, s->mem, 0);
        void *p;
        if (!vk_check(vk.vkMapMemory(vkc.device, s->mem, 0, VK_WHOLE_SIZE, 0, &p), "copy back map")) die("copy back map");
        s->map = p; s->cap = cap;
    }
    *buf = s->buf;
    return s->map;
}
// Retire thread, the submission complete: its copied-back ranges into game memory, but for pages the CPU wrote since.
// These writes are the GPU's, not the CPU's (nvn_dirty_gpu_write_*): counted as the CPU's, a later submission's copy
// back to the same range would find them newer than its copy and keep them in place of its own GPU writes.
// The caller has already looked at the range's write watch (nvn_dirty_since / nvn_dirty_runs) and now writes the GPU's
// bytes itself: the look happened, so no second one (a scan of the same pages, on the same global mutex) is made here.
// The GPU's own writes are then published as explicit marks (nvn_dirty_mark_range, as pc_back does): a byte the CPU
// wrote during the copy is newer than the GPU's work and wins, and the mark keeps the copy from taking it again.
static void wb_put(uint64_t a, const uint8_t *src, uint64_t n) {
    memcpy((void *)(uintptr_t)a, src, n);
    nvn_dirty_mark_range((const void *)(uintptr_t)a, n);
}
// Page [p, e) the CPU wrote since the copy was current: the GPU's bytes (gpu: its byte p) where game memory still holds
// what a snapshot saw; 1 if a snapshot covered any of it. The caller's look already happened, so no second scan is made
// here; the GPU's bytes are published as explicit marks afterwards (nvn_dirty_mark_range, as pc_back does).
static int wb_bytes(uint64_t p, uint64_t e, const uint8_t *gpu, const wb_snap_t *s, int ns) {
    int covered = 0;
    for (int k = 0; k < ns; k++) {
        uint64_t lo = s[k].addr > p ? s[k].addr : p, hi = s[k].addr + s[k].len < e ? s[k].addr + s[k].len : e;
        if (lo >= hi) continue;
        covered = 1;
        uint8_t *g = (uint8_t *)(uintptr_t)lo;
        const uint8_t *was = s[k].data + (lo - s[k].addr), *now = gpu + (lo - p);
        for (uint64_t b = 0; b < hi - lo; b++) if (g[b] == was[b]) g[b] = now[b];
    }
    if (covered) nvn_dirty_mark_range((const void *)(uintptr_t)p, e - p);
    return covered;
}
static void wb_merge(const uint64_t *r, int n, const uint8_t *src, const wb_snap_t *snaps, int nsnaps) {
    nvn_dirty_scan_who(NVN_SCAN_WHO_WB_MERGE);   // the retire thread: one location for the whole merge
    for (int k = 0; k < n; k++, r += 4) {
        uint64_t a = r[0], len = r[1], stamp = r[2];
        if (!nvn_dirty_since((const void *)(uintptr_t)a, len, stamp)) { wb_put(a, src + r[3], len); g_wb_pages += (len + 4095) / 4096; continue; }
        // The range's write watch is looked once (the scan above); its pages are then walked from the generations it
        // gathered, instead of asking the watch again per page. The per-page loop used to pay two kernel scans per page
        // (the look here and the forget-scan inside wb_put): the retire thread is outside every submission epoch, so
        // nothing deduped them -- the 301-frame-periodic long frames of prof-log 20261223 were 341 PAGEMAP_SCAN calls
        // on one global mutex per spike frame, where a typical frame asks 5.
        uint64_t p = a;
        while (p < a + len) {
            uint64_t e = ((p >> 12) + 1) << 12;
            if (e > a + len) e = a + len;
            if (nvn_dirty_since((const void *)(uintptr_t)p, e - p, stamp)) {
                if (wb_bytes(p, e, src + r[3] + (p - a), snaps, nsnaps)) { g_wb_byte_pages++; p = e; continue; }
                g_wb_kept_pages++;
                static int logged, want = -1;   // TOTK_WB_LOG=1 (development): which GPU writes the CPU's pages replaced
                if (want < 0) want = getenv("TOTK_WB_LOG") != NULL;
                if (want && logged++ < 2000)
                    VLOG("[wb] GPU write %#llx+%llu: page %#llx kept for the CPU's writes (frame %llu)", (unsigned long long)a,
                         (unsigned long long)len, (unsigned long long)p, (unsigned long long)vkb_frame());
            } else wb_put(p, src + r[3] + (p - a), e - p);
            p = e;
        }
        g_wb_pages += (len + 4095) / 4096;
    }
}
static void shadow_writeback(VkCommandBuffer cb) {   // end of a submission: GPU writes to the slot's host memory
    int hold = pool_hold_drop();
    vkb_rw_write(&g_pool_mu, LK_POOLS);
    g_wb_ranges = NULL; g_wb_nranges = 0;
    g_wb_snaps = g_snaps; g_wb_nsnaps = g_nsnaps;   // taken by the job (also with no range: then only freed)
    g_snaps = NULL; g_nsnaps = g_capsnaps = 0; g_snap_bytes = 0; g_bf_used = 0;
    if (g_nwb) {
        qsort(g_wb, (size_t)g_nwb, sizeof *g_wb, wb_cmp);
        int m = 0;   // overlapping ranges of one pool merged
        for (int k = 1; k < g_nwb; k++) {
            wb_t *w = &g_wb[m];
            if (g_wb[k].dst == w->dst && g_wb[k].doff <= w->doff + w->n) {
                VkDeviceSize hi = g_wb[k].doff + g_wb[k].n;
                if (hi > w->doff + w->n) w->n = hi - w->doff;
                if (g_wb[k].stamp < w->stamp) w->stamp = g_wb[k].stamp;
            } else g_wb[++m] = g_wb[k];
        }
        g_nwb = m + 1;
        g_wb_ranges = malloc(sizeof *g_wb_ranges * 4 * (size_t)g_nwb);
        if (!g_wb_ranges) die("copy back ranges");
        VkDeviceSize total = 0;
        for (int k = 0; k < g_nwb; k++) {
            uint64_t *r = &g_wb_ranges[4 * k];
            r[0] = g_wb[k].base + g_wb[k].doff; r[1] = g_wb[k].n; r[2] = g_wb[k].stamp; r[3] = total;
            total += (g_wb[k].n + 15) & ~(VkDeviceSize)15;
        }
        g_wb_nranges = g_nwb;
        VkBuffer st;
        wbst_get(vkb_slot(), total, &st);
        vkb_checkpoint("pool copies out", NULL, NULL);
        shadow_barrier(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        for (int k = 0; k < g_nwb;) {
            int e = k;
            VkBufferCopy r[64];
            int n = 0;
            while (e < g_nwb && g_wb[e].src == g_wb[k].src && n < 64) {
                r[n++] = (VkBufferCopy){g_wb[e].soff, g_wb_ranges[4 * e + 3], g_wb[e].n};
                g_sh_out_bytes += g_wb[e].n;
                e++;
            }
            vk.vkCmdCopyBuffer(cb, g_wb[k].src, st, (uint32_t)n, r);
            k = e;
        }
        shadow_barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT | VK_PIPELINE_STAGE_2_HOST_BIT,
                       VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT | VK_ACCESS_2_HOST_READ_BIT);
        g_nwb = 0;
    }
    vkb_rw_write_end(&g_pool_mu);
    pool_hold_restore(hold);
}
// The first pass of a submission: the pools used in the two before are brought up to date together (one pair of
// barriers), so that draws in passes find them current.
static void shadow_presync(void) {
    uint64_t sub = g_fence + 1;
    if (!vkb_shadow_on() || __atomic_load_n(&g_presync_sub, __ATOMIC_ACQUIRE) == sub) return;
    int hold = pool_hold_drop();
    vkb_rw_write(&g_pool_mu, LK_POOLS);
    if (g_presync_sub == sub) { vkb_rw_write_end(&g_pool_mu); pool_hold_restore(hold); return; }   // another thread did it meanwhile
    __atomic_store_n(&g_presync_sub, sub, __ATOMIC_RELEASE);
    for (int i = 0; i < g_npools; i++)
        if (g_pools[i].sh && g_pools[i].sync_sub != sub && g_pools[i].used_sub + 2 >= sub) sync_gather(&g_pools[i], sub, 1);
    sync_flush();
    vkb_rw_write_end(&g_pool_mu);
    pool_hold_restore(hold);
}
static pool_ent *pool_find_mut(uintptr_t addr, uint64_t len);
// The GPU writes of this submission (g_wb, g_snaps and the slot's "before" buffer) when the pool table is only read:
// a write to a pool already current in the submission is recorded under the read lock and this one, so the recording
// threads do not wait for each other's uniform updates and stores (the write lock is for bringing a copy up to date).
static pthread_mutex_t g_wb_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t g_pool_use_n[3];   // the per-frame log line: write lock to update a copy / for a write / writes under the read lock
void vkb_pool_use(uint64_t addr, uint64_t len, int write) {
    if (g_ok != 1 || !addr || !len) return;
    if (len > UINT64_MAX - addr) die("invalid GPU pool range");
    uint64_t sub = g_fence + 1;
    if (vkb_pool_copies()) {
        pool_lock();
        pool_ent *p = pool_find_mut((uintptr_t)addr, 1);
        uint64_t bytes = p && len > p->hi - addr ? p->hi - addr : len;
        if (p) __atomic_store_n(&p->used_sub, sub, __ATOMIC_RELAXED);
        if (p && write) pc_pend_add(p->buf, addr, bytes);
        pool_unlock();
    }
    if (!vkb_shadow_on()) return;
    pool_lock();   // the common cases: a pool already current in this submission, or not copied
    pool_ent *p = pool_find_mut((uintptr_t)addr, len);
    int done = !p || p->no_shadow || (p->sync_sub == sub && !write);
    if (p) __atomic_store_n(&p->used_sub, sub, __ATOMIC_RELAXED);
    if (!done && write && p->sync_sub == sub) {
        pthread_mutex_lock(&g_wb_mu);
        wb_add(p, addr, len);
        pthread_mutex_unlock(&g_wb_mu);
        atomic_fetch_add_explicit(&g_pool_use_n[2], 1, memory_order_relaxed);
        done = 1;
    }
    pool_unlock();
    if (done) return;
    atomic_fetch_add_explicit(&g_pool_use_n[write ? 1 : 0], 1, memory_order_relaxed);
    int hold = pool_hold_drop();   // this thread's own read hold would wait for the write lock it now wants
    vkb_rw_write(&g_pool_mu, LK_POOLS);
    p = pool_find_mut((uintptr_t)addr, len);   // the table may have changed between the locks
    if (p) {
        p->used_sub = sub;
        // threads recording: the copies go into the prologue, before every chunk (no pass to end)
        int ok = p->sync_sub == sub || sync_gather(p, sub, write || t_recording);
        sync_flush();
        if (ok && write) wb_add(p, addr, len);
    }
    vkb_rw_write_end(&g_pool_mu);
    pool_hold_restore(hold);
}
int vkb_pool_addr(uint64_t addr, uint64_t len, VkBuffer *buf, VkDeviceSize *off) {
    if (g_ok != 1) return 0;
    pool_lock();
    pool_ent *p = pool_find_mut((uintptr_t)addr, len);
    if (p) {
        uint64_t sub = g_fence + 1;
        __atomic_store_n(&p->used_sub, sub, __ATOMIC_RELAXED);
        if (p->sh && p->sync_sub == sub) { *buf = p->sbuf; *off = p->soff + (addr - p->base); }
        else { *buf = p->buf; *off = addr - p->base; }
    }
    pool_unlock();
    return p != NULL;
}
static pool_ent *pool_find_mut(uintptr_t addr, uint64_t len) { return (pool_ent *)pool_find(addr, len); }

uint64_t vkb_pool_room(uint64_t addr) {   // bytes from addr to the end of the imported pool holding it (0: none)
    if (g_ok != 1) return 0;
    pool_lock();
    const pool_ent *p = pool_find((uintptr_t)addr, 1);
    uint64_t n = p ? p->hi - addr : 0;
    pool_unlock();
    return n;
}

// ---- ranges across pools, in the GPU's address space (hle_nvn.c "GPU addresses, as the Switch's") ----
// A range the game binds that runs on past the end of its pool continues, on the Switch, into the pools that follow in
// the GPU's address space (TOTK's Depths terrain: vertices read through a buffer bound in the pool before theirs, L20).
// Here pools are buffers of their own, so such a range is put together: a device-local buffer laid out as the GPU
// address space, from the start of the pool the range starts in, filled from the pools' pieces at the start of a
// submission (outside a pass) and kept current from their written pages. Until it is filled a draw gets an empty buffer.
// [temporary] GPU writes into the pools behind a span are not seen by it until they are back in game memory.
uint64_t nvn_cpu2va(uint64_t cpu);
int nvn_va_pieces(uint64_t va, uint64_t len, void (*fn)(void *ctx, uint64_t cpu, uint64_t off, uint64_t n), void *ctx);
typedef struct { uint64_t va, len, used_sub, stamp; VkBuffer buf; VkDeviceMemory mem; int filled; } span_t;
enum { SPANS = 16 };
static span_t g_spans[SPANS];
static int g_nspans;
static pthread_mutex_t g_span_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_span_bytes_in;   // copied into spans (the per-frame log line)
int vkb_span_addr(uint64_t addr, uint64_t len, VkBuffer *buf, VkDeviceSize *off) {
    if (g_ok != 1 || !addr || !len || len > (1ull << 31)) return 0;
    uint64_t va = nvn_cpu2va(addr), sub = g_fence + 1;
    if (!va || va == addr) return 0;   // GPU addresses off, or not in a pool
    uint64_t lo = va;
    {   // from the start of the pool the range starts in: draws starting at other places in it share the span
        pool_lock();
        const pool_ent *p = pool_find((uintptr_t)addr, 1);
        if (p) lo = va - (addr - p->lo);
        pool_unlock();
    }
    uint64_t hi = (va + len + 0xfff) & ~0xfffull;
    pthread_mutex_lock(&g_span_mu);
    int k = -1;
    for (int i = 0; i < g_nspans; i++) if (g_spans[i].va == lo) { k = i; break; }
    if (k >= 0 && g_spans[k].va + g_spans[k].len < hi) {   // reaches further than the span made so far: made again, larger
        destroy_later(VK_NULL_HANDLE, VK_NULL_HANDLE, g_spans[k].mem, g_spans[k].buf);
        g_spans[k] = g_spans[--g_nspans];
        k = -1;
    }
    if (k < 0) {
        if (g_nspans == SPANS) {   // the least recently used goes
            int o = 0;
            for (int i = 1; i < SPANS; i++) if (g_spans[i].used_sub < g_spans[o].used_sub) o = i;
            destroy_later(VK_NULL_HANDLE, VK_NULL_HANDLE, g_spans[o].mem, g_spans[o].buf);
            g_spans[o] = g_spans[--g_nspans];
        }
        span_t s = {lo, hi - lo, sub};
        VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = s.len,
            .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                     VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT};
        VkMemoryRequirements req;
        if (vk.vkCreateBuffer(vkc.device, &bi, NULL, &s.buf) != VK_SUCCESS) { pthread_mutex_unlock(&g_span_mu); return 0; }
        vk.vkGetBufferMemoryRequirements(vkc.device, s.buf, &req);
        uint32_t type = UINT32_MAX;   // device-local
        for (uint32_t t = 0; t < vkc.memory.memoryTypeCount && type == UINT32_MAX; t++)
            if ((req.memoryTypeBits >> t & 1) && (vkc.memory.memoryTypes[t].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) type = t;
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type};
        if (ai.memoryTypeIndex == UINT32_MAX || vk.vkAllocateMemory(vkc.device, &ai, NULL, &s.mem) != VK_SUCCESS) {
            vk.vkDestroyBuffer(vkc.device, s.buf, NULL);
            pthread_mutex_unlock(&g_span_mu);
            return 0;
        }
        vk.vkBindBufferMemory(vkc.device, s.buf, s.mem, 0);
        static int said;
        if (said++ < 16) VLOG("[gpu va] range %#llx+%#llx across pools (from %#llx): a buffer of %llu MiB laid out as the GPU address space",
                              (unsigned long long)va, (unsigned long long)len, (unsigned long long)addr, (unsigned long long)(s.len >> 20));
        k = g_nspans++;
        g_spans[k] = s;
    }
    span_t *s = &g_spans[k];
    s->used_sub = sub;
    int ok = s->filled;
    if (ok) { *buf = s->buf; *off = va - s->va; }
    pthread_mutex_unlock(&g_span_mu);
    return ok;
}
typedef struct { span_t *s; VkCommandBuffer cb; int whole; uint64_t bytes; } span_fill;
static void span_run(void *ctx, size_t off, size_t n) {   // nvn_dirty_runs inside one piece: ctx carries the piece
    struct piece { span_fill *f; uint64_t cpu, soff; } *pc = ctx;
    const pool_ent *p = pool_find((uintptr_t)(pc->cpu + off), n);   // g_pool_mu held (span_presync)
    if (p) {
        if (vkb_pool_copies()) __atomic_store_n(&((pool_ent *)p)->used_sub, g_fence + 1, __ATOMIC_RELAXED);
        VkBufferCopy c = {(pc->cpu + off) - p->base, pc->soff + off, n};
        vk.vkCmdCopyBuffer(pc->f->cb, p->buf, pc->f->s->buf, 1, &c);
        pc->f->bytes += n;
    }
}
static void span_piece(void *ctx, uint64_t cpu, uint64_t off, uint64_t n) {
    span_fill *f = ctx;
    struct piece { span_fill *f; uint64_t cpu, soff; } pc = {f, cpu, off};
    if (f->whole || nvn_dirty_runs((const void *)(uintptr_t)cpu, n, f->s->stamp, 65536, span_run, &pc) < 0) span_run(&pc, 0, n);
}
// At the first pass of a submission (shadow_presync's place): spans used lately, filled or brought up to date.
static void span_presync(void) {
    static _Atomic uint64_t done_sub;
    uint64_t sub = g_fence + 1;
    if (!g_nspans || atomic_load(&done_sub) == sub) return;
    pool_lock();   // the pool table before g_span_mu, the order vkb_span_addr takes them in
    pthread_mutex_lock(&g_span_mu);
    if (atomic_exchange(&done_sub, sub) == sub) { pthread_mutex_unlock(&g_span_mu); pool_unlock(); return; }
    // then the prologue: the order sync_flush takes the pool table and it in
    int mt = t_recording, any = 0;
    VkCommandBuffer cb = VK_NULL_HANDLE;
    for (int i = 0; i < g_nspans; i++) {
        span_t *s = &g_spans[i];
        if (s->used_sub + 2 < sub) continue;
        if (!cb) {
            if (mt) vkb_pro_begin(); else pass_end_why(PE_SHADOW);
            cb = vkb_cmd();
            shadow_barrier(cb, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        }
        span_fill f = {s, cb, !s->filled, 0};
        uint64_t stamp = nvn_dirty_now();
        nvn_va_pieces(s->va, s->len, span_piece, &f);
        s->stamp = stamp;
        s->filled = 1;
        g_span_bytes_in += f.bytes;
        any = 1;
    }
    if (cb) {
        if (any) shadow_barrier(cb, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, VK_ACCESS_2_MEMORY_READ_BIT);
        if (mt) vkb_pro_end();
    }
    pool_unlock();
    pthread_mutex_unlock(&g_span_mu);
}
int mtl_addr(uint64_t addr, uint64_t len, void **buf, uint64_t *off) {
    if (g_ok != 1) { *buf = NULL; *off = 0; return 0; }
    pool_lock();
    const pool_ent *p = pool_find((uintptr_t)addr, len);
    if (p) {
        *buf = (void *)p->buf; *off = addr - p->base;
        if (vkb_pool_copies()) __atomic_store_n(&((pool_ent *)p)->used_sub, g_fence + 1, __ATOMIC_RELAXED);
    }
    pool_unlock();
    return p != NULL;
}

// ---------------- submissions ----------------
typedef struct { int kind; volatile uint32_t *val; uint32_t mode, v; uint64_t addr, type; } post_op;   // 1 event, 2 counter
typedef struct { VkCommandPool pool; VkCommandBuffer cb; uint64_t fence; } cmd_slot;
#define SLOTS VKB_SLOTS
static cmd_slot g_slots[SLOTS];
static int g_nslots, g_cur = -1;
static post_op *g_post;
static int g_npost, g_capost;
static uint64_t g_op_count[OP_COUNT_];
static int g_op_said[OP_COUNT_];

typedef struct job { uint64_t fence; post_op *ops; int n; int slot; uint64_t *wb; int nwb; struct job *next; struct wb_snap_s *snaps; int nsnaps; uint64_t frame; } job;
static job *g_jobs, **g_jobs_tail = &g_jobs;

// ---------------- per-frame GPU time (mtl_gpu_ms / mtl_gpu_span) ----------------
// One row per frame: the GPU span of all its submissions added up, plus the window they covered. The front end
// reads it 8 frames late (hle_nvn.c), by which time the retire thread has had 8 presents to fill the row, and a
// frame still on the GPU reads as -1 / 0 rather than as a partial sum. Submissions land in the row of the frame
// tagged by mtl_set_frame, which the front end sets at every present, so a row's frame is the front end's own
// frame number. The ring only has to cover the read lag: a frame's submissions are recorded back to back.
typedef struct { uint64_t fence, frame, dur_ns, beg_ns, end_ns; } sub_gpu_t;
enum { GFR = 128 };
static sub_gpu_t g_frgpu[GFR];
static unsigned g_frn;                                        // rows written so far (monotonic)
static pthread_mutex_t g_frgpu_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint64_t g_record_frame;                        // the frame whose work is being recorded
void mtl_set_frame(uint64_t f) {
    // The front end calls this at the end of a present, with the frame whose work starts now: what is recorded
    // from here lands in f's row, the one its own log line reads. Work before the first present (initialization)
    // stays in frame 0, which is where its log line is.
    atomic_store_explicit(&g_record_frame, f, memory_order_relaxed);
}

// The frame's row: its submissions merged. A slot's queries are read after its wait and stay valid: they are
// overwritten only by that slot's next submission, which is queued after complete(), below. Returns the merged
// row once every submission of the frame has retired, NULL while any of them is still on the GPU.
static const sub_gpu_t *gpu_frame_row(uint64_t f) {
    static sub_gpu_t row;
    // A frame whose recording is still open can gain submissions: report nothing rather than a partial frame.
    if (atomic_load_explicit(&g_record_frame, memory_order_relaxed) <= f) return NULL;
    uint64_t done = mtl_done();
    int found = 0;
    pthread_mutex_lock(&g_frgpu_mu);
    for (unsigned k = g_frn < GFR ? 0 : g_frn - GFR; k < g_frn; k++) {
        const sub_gpu_t *r = &g_frgpu[k % GFR];
        if (r->frame != f) continue;
        if (r->fence > done) { found = 0; break; }             // nothing rather than a partial frame
        if (!found) row = *r, found = 1;
        else { row.dur_ns += r->dur_ns;
               if (r->beg_ns < row.beg_ns) row.beg_ns = r->beg_ns;
               if (r->end_ns > row.end_ns) row.end_ns = r->end_ns; }
    }
    pthread_mutex_unlock(&g_frgpu_mu);
    return found ? &row : NULL;
}
double mtl_gpu_ms(uint64_t f) {
    const sub_gpu_t *r = gpu_frame_row(f);
    return r ? (double)r->dur_ns / 1e6 : -1;
}
int mtl_gpu_span(uint64_t f, uint64_t *t0, uint64_t *t1) {
    const sub_gpu_t *r = gpu_frame_row(f);
    if (!r) return 0;
    *t0 = r->beg_ns; *t1 = r->end_ns;
    return 1;
}

static void run_posts(const post_op *ops, int n) {
    for (int i = 0; i < n; i++) {
        if (ops[i].kind == 1) {
            if (ops[i].mode == 1) *ops[i].val += ops[i].v;
            else *ops[i].val = ops[i].v;
        } else {
            // NVNcounterData {counter, timestamp}. Samples passed: [temporary] reported as visible until draws are replayed
            // (with 0 the game culls every queried object); timestamps and other types report counter 0, as on Metal.
            uint64_t rec[2] = {ops[i].type == NVN_COUNTER_TYPE_SAMPLES_PASSED ? 1u << 20 : 0, gpu_ticks()};
            guest_prepare_write((void *)(uintptr_t)ops[i].addr, sizeof rec);
            memcpy((void *)(uintptr_t)ops[i].addr, rec, sizeof rec);
        }
    }
}

static void cpend_done(uint64_t fence);   // conditional rendering (below): the submission's counter reports are in memory
static void complete(uint64_t fence) {
    pthread_mutex_lock(&g_mu);
    if (fence > g_done) g_done = fence;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

// ---- TOTK_VK_CHECKPOINTS=1 (development): a marker before each draw, dispatch and copy names it; when the device is
// lost, the markers the GPU last reached (VK_NV_device_diagnostic_checkpoints) are reported with what they name.
enum { CKPT_RING = 1 << 16 };
typedef struct { uint64_t frame; uint32_t n; const char *what; char k1[32], k2[32]; } ckpt_t;
static ckpt_t *g_ckpt;
static _Atomic uint32_t g_ckpt_n;
// VK_AMD_buffer_marker: before each marked command the GPU writes its number at the top of the pipe (the commands before
// it have started) and at the bottom (they have finished) into host memory, which can be read after the device is lost
static VkBuffer g_mk_buf;
static VkDeviceMemory g_mk_mem;
static volatile uint32_t *g_mk;   // [0] top, [1] bottom: checkpoint number + 1
static int marker_init(void) {
    static int state;   // 0 not tried, 1 ready, -1 failed
    if (state) return state > 0;
    state = -1;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = 256, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    if (vk.vkCreateBuffer(vkc.device, &bi, NULL, &g_mk_buf) != VK_SUCCESS) return 0;
    VkMemoryRequirements req;
    vk.vkGetBufferMemoryRequirements(vkc.device, g_mk_buf, &req);
    uint32_t type = UINT32_MAX, want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < vkc.memory.memoryTypeCount && type == UINT32_MAX; i++)
        if ((req.memoryTypeBits & (1u << i)) && (vkc.memory.memoryTypes[i].propertyFlags & want) == want) type = i;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type};
    void *m;
    if (type == UINT32_MAX || vk.vkAllocateMemory(vkc.device, &ai, NULL, &g_mk_mem) != VK_SUCCESS) return 0;
    vk.vkBindBufferMemory(vkc.device, g_mk_buf, g_mk_mem, 0);
    if (vk.vkMapMemory(vkc.device, g_mk_mem, 0, VK_WHOLE_SIZE, 0, &m) != VK_SUCCESS) return 0;
    g_mk = m;
    g_mk[0] = g_mk[1] = 0;
    state = 1;
    VLOG("checkpoints: GPU-written markers on (VK_AMD_buffer_marker)");
    return 1;
}
void vkb_checkpoint(const char *what, const char *k1, const char *k2) {
    if (!vkc.has_checkpoints && !vkc.has_buffer_marker) return;
    if (!g_ckpt && !(g_ckpt = calloc(CKPT_RING, sizeof *g_ckpt))) return;
    uint32_t n = atomic_fetch_add(&g_ckpt_n, 1), i = n % CKPT_RING;
    ckpt_t *c = &g_ckpt[i];
    c->frame = vkb_frame(); c->n = n; c->what = what;
    snprintf(c->k1, sizeof c->k1, "%s", k1 ? k1 : "-");
    snprintf(c->k2, sizeof c->k2, "%s", k2 ? k2 : "-");
    VkCommandBuffer cb = vkb_cmd();
    if (vkc.has_checkpoints) vk.vkCmdSetCheckpointNV(cb, (void *)(uintptr_t)(i + 1));
    if (vkc.has_buffer_marker && marker_init()) {
        vk.vkCmdWriteBufferMarkerAMD(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, g_mk_buf, 0, n + 1);
        vk.vkCmdWriteBufferMarkerAMD(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, g_mk_buf, 4, n + 1);
    }
}
static const pool_ent *pool_find(uintptr_t addr, uint64_t len);
static void checkpoint_addr(const char *k1) {   // an address: what the memory and the pool table hold now
    unsigned long long a = strtoull(k1, NULL, 16);
    if (!a) return;
#ifdef __linux__
    pool_lock();
    const pool_ent *p = pool_find((uintptr_t)a, 1);
    VLOG("    memory %#llx readable %d; pool %s", a, linux_host_readable((uintptr_t)a, 1), p ? "registered" : "none");
#else
    MEMORY_BASIC_INFORMATION mi = {0};
    VirtualQuery((void *)(uintptr_t)a, &mi, sizeof mi);
    pool_lock();
    const pool_ent *p = pool_find((uintptr_t)a, 1);
    VLOG("    memory %#llx: state %#lx protect %#lx region %p+%#llx; pool %s %#llx..%#llx", a, mi.State, mi.Protect, mi.BaseAddress,
         (unsigned long long)mi.RegionSize, p ? "registered" : "none", p ? (unsigned long long)p->lo : 0ull, p ? (unsigned long long)p->hi : 0ull);
#endif
    pool_unlock();
}
static void checkpoint_line(const char *how, uint32_t n) {
    const ckpt_t *c = &g_ckpt[n % CKPT_RING];
    if (c->n != n) { VLOG("  %s #%u: no longer in the ring", how, n); return; }
    VLOG("  %s #%u present %llu %s %s %s", how, n, (unsigned long long)c->frame, c->what, c->k1, c->k2);
    checkpoint_addr(c->k1);
}
static void checkpoint_report(void) {
    if (g_mk && g_ckpt) {   // the markers: commands after the bottom one up to the top one had started and not finished
        uint32_t top = g_mk[0], bottom = g_mk[1], last = atomic_load(&g_ckpt_n);
        VLOG("device lost: GPU markers: all finished before #%d, started up to #%d (last %u recorded)", (int)bottom - 1, (int)top - 1, last);
        if (bottom && top >= bottom) {
            uint32_t from = bottom - 1, to = top - 1 > from + 60 ? from + 60 : top - 1;
            for (uint32_t k = from; k <= to; k++) checkpoint_line(k == from ? "in flight (first)" : "in flight", k);
            if (top - 1 > to) VLOG("  ... %u more up to #%u", top - 1 - to, top - 1);
        }
        for (uint32_t k = top; k < top + 3 && k < last; k++) checkpoint_line("not started", k);
    }
    if (!vkc.has_checkpoints || !g_ckpt) return;
    VkCheckpointDataNV d[16];
    uint32_t n = 16;
    for (uint32_t i = 0; i < n; i++) d[i] = (VkCheckpointDataNV){VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV};
    vk_queue_lock();
    vk.vkGetQueueCheckpointDataNV(vkc.queue, &n, d);
    vk_queue_unlock();
    VLOG("device lost: %u checkpoints reached (last %u recorded)", n, (unsigned)atomic_load(&g_ckpt_n));
    for (uint32_t i = 0; i < n; i++) {
        uintptr_t m = (uintptr_t)d[i].pCheckpointMarker;
        if (!m || m > CKPT_RING) continue;
        const ckpt_t *c = &g_ckpt[m - 1];
        VLOG("  stage %#llx: #%u present %llu %s %s %s", (unsigned long long)d[i].stage, c->n, (unsigned long long)c->frame, c->what, c->k1, c->k2);
        checkpoint_addr(c->k1);
    }
}

// ---- deferred destruction: objects given up while a submission is recorded may be used by its earlier commands (a
// texture view replaced in the middle of a frame, a texture the game finalizes). Destroying them after waiting for the
// last submitted work (as before) freed what the open submission still referred to: the GPU read a destroyed view and
// the device was lost (TOTK's item-get screen, 2026-10-24). Now each waits for the first submission after it was given up.
// Deleted memory pools' imports too (mtl_pool_del): another game thread's submission, recorded while the pool was being
// deleted, brought the copies of recently used pools up to date from it (2026-10-27, L16).
// Samplers the game re-registered (vkb_draw.c): their own wait used to stop the game thread for the whole GPU.
typedef struct dead { uint64_t fence; VkImageView view; VkImage img; VkDeviceMemory mem; VkBuffer buf; VkShaderEXT sh;
                      VkSampler samp; void (*release)(void *); void *arg; struct dead *next; } dead;
static dead *g_dead_new, *g_dead;   // given up since the last submission (no fence yet) / waiting for their fence
static pthread_mutex_t g_dead_mu = PTHREAD_MUTEX_INITIALIZER;
static void destroy_later_release(VkImageView view, VkImage img, VkDeviceMemory mem, VkBuffer buf,
                                  void (*release)(void *), void *arg) {
    dead *d = malloc(sizeof *d);
    if (!d) die("deferred destruction");
    *d = (dead){.view = view, .img = img, .mem = mem, .buf = buf, .release = release, .arg = arg};
    pthread_mutex_lock(&g_dead_mu);
    d->next = g_dead_new; g_dead_new = d;
    pthread_mutex_unlock(&g_dead_mu);
}
static void destroy_later(VkImageView view, VkImage img, VkDeviceMemory mem, VkBuffer buf) {
    destroy_later_release(view, img, mem, buf, NULL, NULL);
}
void vkb_destroy_later(VkImageView view, VkImage img, VkDeviceMemory mem) { destroy_later(view, img, mem, VK_NULL_HANDLE); }
void vkb_destroy_texture_later(VkImage img, VkDeviceMemory mem, void *allocation) {
#ifdef __linux__
    if (allocation) {
        destroy_later_release(VK_NULL_HANDLE, img, VK_NULL_HANDLE, VK_NULL_HANDLE, vkb_image_pool_release, allocation);
        return;
    }
#else
    (void)allocation;
#endif
    vkb_destroy_later(VK_NULL_HANDLE, img, mem);
}
// A shader object no program holds any more (vkb_shader.c): the submission being recorded may still bind it.
void vkb_destroy_shader_later(VkShaderEXT sh) {
    dead *d = malloc(sizeof *d);
    if (!d) die("deferred destruction");
    *d = (dead){.sh = sh};
    pthread_mutex_lock(&g_dead_mu);
    d->next = g_dead_new; g_dead_new = d;
    pthread_mutex_unlock(&g_dead_mu);
}
static void dead_tag(uint64_t fence) {   // a submission: what was given up so far waits for it
    pthread_mutex_lock(&g_dead_mu);
    while (g_dead_new) { dead *d = g_dead_new; g_dead_new = d->next; d->fence = fence; d->next = g_dead; g_dead = d; }
    pthread_mutex_unlock(&g_dead_mu);
}
// A sampler the game's pool gave up while this submission is being recorded (mtl_reg_samp): an earlier command of it may
// still sample with it, so it waits for its submission's fence like the rest. Before this, re-registering a sampler
// stopped the game thread for every submission in flight (mtl_finish, marked [temporary] since 2026-10-24).
static _Atomic uint64_t g_samp_deferred;
void vkb_destroy_sampler_later(VkSampler s) {
    if (!s) return;
    dead *d = malloc(sizeof *d);
    if (!d) die("deferred destruction");
    *d = (dead){.samp = s};
    atomic_fetch_add_explicit(&g_samp_deferred, 1, memory_order_relaxed);
    pthread_mutex_lock(&g_dead_mu);
    d->next = g_dead_new; g_dead_new = d;
    pthread_mutex_unlock(&g_dead_mu);
}
uint64_t vkb_samplers_deferred(void) { return atomic_load_explicit(&g_samp_deferred, memory_order_relaxed); }
static void dead_reap(uint64_t done) {   // the GPU finished up to `done`
    dead *free_list = NULL;
    pthread_mutex_lock(&g_dead_mu);
    for (dead **p = &g_dead; *p;) {
        if ((*p)->fence <= done) { dead *d = *p; *p = d->next; d->next = free_list; free_list = d; } else p = &(*p)->next;
    }
    pthread_mutex_unlock(&g_dead_mu);
    while (free_list) {
        dead *d = free_list; free_list = d->next;
        if (d->sh) vk.vkDestroyShaderEXT(vkc.device, d->sh, NULL);
        if (d->samp) vk.vkDestroySampler(vkc.device, d->samp, NULL);
        if (d->view) vk.vkDestroyImageView(vkc.device, d->view, NULL);
        if (d->img) vk.vkDestroyImage(vkc.device, d->img, NULL);
        if (d->buf) vk.vkDestroyBuffer(vkc.device, d->buf, NULL);
        if (d->mem) vk.vkFreeMemory(vkc.device, d->mem, NULL);
        if (d->release) d->release(d->arg);
        free(d);
    }
}

static void gpu_span(int slot, uint64_t fence);
static void gpu_account(const job *j);
// Retires submissions in order: waits for the GPU, writes their events and counters, completes their fence.
static void *retire_thread(void *unused) {
    (void)unused;
    pthread_setname_np("totk-vk-retire");
    t_retire = 1;
    for (;;) {
        pthread_mutex_lock(&g_mu);
        while (!g_jobs) pthread_cond_wait(&g_cv, &g_mu);
        job *j = g_jobs;
        g_jobs = j->next;
        if (!g_jobs) g_jobs_tail = &g_jobs;
        pthread_mutex_unlock(&g_mu);
        VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &g_timeline,
                                  .pValues = &j->fence};
        VkResult r = vk.vkWaitSemaphores(vkc.device, &wi, UINT64_MAX);
        if (r != VK_SUCCESS) { vk_check(r, "vkWaitSemaphores"); checkpoint_report(); die("GPU submission %llu lost", (unsigned long long)j->fence); }
        if (totk_tl_on()) gpu_span(j->slot, j->fence);   // TOTK_TIMELINE: when the GPU ran this command buffer
        gpu_account(j);   // per-frame GPU time: this submission's span into its frame's row (mtl_gpu_ms)
        if (j->wb) { wb_merge(j->wb, j->nwb, g_wbst[j->slot].map, (const wb_snap_t *)j->snaps, j->nsnaps); free(j->wb); }   // GPU writes into game memory
        for (int k = 0; k < j->nsnaps; k++) if (((wb_snap_t *)j->snaps)[k].owned) free(((wb_snap_t *)j->snaps)[k].data);
        free(j->snaps);
        pc_writeback(j->fence);
        run_posts(j->ops, j->n);
        cpend_done(j->fence);
        vkb_tex_lumbox_finish(j->slot);
        complete(j->fence);
        dead_reap(j->fence);
        free(j->ops);
        free(j);
    }
    return NULL;
}
void retire_start(void) {
    pthread_t t;
    if (pthread_create(&t, NULL, retire_thread, NULL)) die("retire thread");
}

// GPU time of every submission (a timestamp at its start and end), summed per frame for the per-frame log line, and the
// time the recording thread waits for a free command slot (the GPU is behind).
static VkQueryPool g_tsq;
static int g_ts_used[SLOTS];
static uint64_t g_gpu_ns, g_slot_wait_ns;
static void gpu_time_begin(int slot) {   // into the slot's own command buffer (the submission's first)
    if (!g_tsq) {
        VkQueryPoolCreateInfo ci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP, .queryCount = 2 * SLOTS};
        if (!vk_check(vk.vkCreateQueryPool(vkc.device, &ci, NULL, &g_tsq), "timestamp pool")) return;
        vk.vkResetQueryPool(vkc.device, g_tsq, 0, 2 * SLOTS);
    }
    if (g_ts_used[slot]) {   // the slot's previous submission is complete
        uint64_t t[2];
        if (vk.vkGetQueryPoolResults(vkc.device, g_tsq, (uint32_t)(2 * slot), 2, sizeof t, t, sizeof t[0], VK_QUERY_RESULT_64_BIT) == VK_SUCCESS && t[1] > t[0])
            g_gpu_ns += (uint64_t)((double)(t[1] - t[0]) * vkc.props.limits.timestampPeriod);
        g_ts_used[slot] = 0;
    }
    vk.vkCmdResetQueryPool(g_slots[slot].cb, g_tsq, (uint32_t)(2 * slot), 2);
    vk.vkCmdWriteTimestamp2(g_slots[slot].cb, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, g_tsq, (uint32_t)(2 * slot));
}
// The GPU span of a completed command buffer on the host clock: it ended about when the retire thread saw its fence
// (the thread waits on fences in order), and lasted what its two timestamps say.
static void gpu_span(int slot, uint64_t fence) {
    uint64_t end = runtime_now_ns(), t[2];
    if (!g_tsq || slot < 0) return;
    if (vk.vkGetQueryPoolResults(vkc.device, g_tsq, (uint32_t)(2 * slot), 2, sizeof t, t, sizeof t[0], VK_QUERY_RESULT_64_BIT) != VK_SUCCESS || t[1] <= t[0]) return;
    uint64_t dur = (uint64_t)((double)(t[1] - t[0]) * vkc.props.limits.timestampPeriod);
    totk_tl_at(TL_GPU, end > dur ? end - dur : 0, fence, end);
}
static void gpu_time_end(int slot, VkCommandBuffer cb) {   // into the submission's last command buffer
    if (!g_tsq) return;
    vk.vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, g_tsq, (uint32_t)(2 * slot + 1));
    g_ts_used[slot] = 1;
}

// A retired submission into its frame's row: the two timestamps give its GPU duration, the retire thread's own
// clock where it ran (the thread waits on fences in order, so the submission ended about now). Read after the
// wait, before the slot can be reused, so the queries are still this submission's.
static void gpu_account(const job *j) {
    uint64_t t[2];
    if (!g_tsq || j->slot < 0) return;
    if (vk.vkGetQueryPoolResults(vkc.device, g_tsq, (uint32_t)(2 * j->slot), 2, sizeof t, t, sizeof t[0],
                                 VK_QUERY_RESULT_64_BIT) != VK_SUCCESS || t[1] <= t[0]) return;
    uint64_t dur = (uint64_t)((double)(t[1] - t[0]) * vkc.props.limits.timestampPeriod), end = runtime_now_ns();
    pthread_mutex_lock(&g_frgpu_mu);
    sub_gpu_t *row = NULL;
    for (unsigned k = g_frn < GFR ? 0 : g_frn - GFR; k < g_frn; k++)
        if (g_frgpu[k % GFR].frame == j->frame) { row = &g_frgpu[k % GFR]; break; }
    if (row) { row->dur_ns += dur; if (end - dur < row->beg_ns) row->beg_ns = end - dur; if (end > row->end_ns) row->end_ns = end; }
    else g_frgpu[g_frn++ % GFR] = (sub_gpu_t){j->fence, j->frame, dur, end - dur, end};
    pthread_mutex_unlock(&g_frgpu_mu);
}

// A submission whose recording took over 100 ms: where the time went (log line "long submission"). The game waits for
// its recording at the present: these are the hitches when new parts of the world arrive.
extern uint64_t vkb_astc_ns, vkb_shader_load_ns;
static uint64_t g_sub_t0, g_sub_snap[6];
static void sub_snap(uint64_t v[6]) {
    v[0] = vkb_step_ns[PK_CREATE]; v[1] = vkb_step_ns[PK_UPLOAD]; v[2] = vkb_astc_ns; v[3] = vkb_shader_load_ns;
    v[4] = g_sh_scan_ns; v[5] = g_sh_in_bytes;
}
static void sub_long_check(uint64_t fence) {
    uint64_t now = runtime_now_ns(), v[6];
    if (!g_sub_t0 || now - g_sub_t0 < 100000000ull) return;
    sub_snap(v);
    static int said;
    if (said++ < 64)
        VLOG("long submission %llu: recorded in %.0f ms: new images %.0f ms, uploads %.0f ms (ASTC %.0f ms), shaders made %.0f ms, "
             "pool copy checks %.0f ms, pool copies in %.1f MiB; draws %llu", (unsigned long long)fence, (now - g_sub_t0) / 1e6,
             (v[0] - g_sub_snap[0]) / 1e6, (v[1] - g_sub_snap[1]) / 1e6, (v[2] - g_sub_snap[2]) / 1e6, (v[3] - g_sub_snap[3]) / 1e6,
             (v[4] - g_sub_snap[4]) / 1e6, (v[5] - g_sub_snap[5]) / 1048576.0, (unsigned long long)vkb_draw_count());
}

int mtl_slot_free(void) {   // a submission can begin without waiting for the GPU (work that can wait checks first)
    if (g_ok != 1) return 0;
    if (g_nslots < SLOTS) return 1;
    pthread_mutex_lock(&g_mu);
    uint64_t done = g_done;
    pthread_mutex_unlock(&g_mu);
    for (int i = 0; i < g_nslots; i++) if (g_slots[i].fence <= done) return 1;
    return 0;
}
void mtl_sub_begin(void) {
    backend_init();
    g_sub_t0 = runtime_now_ns();
    sub_snap(g_sub_snap);
    g_npost = 0;
    if (g_ok != 1) return;
    pthread_mutex_lock(&g_mu);
    uint64_t done = g_done;
    pthread_mutex_unlock(&g_mu);
    int pick = -1;
    for (int i = 0; i < g_nslots; i++) if (g_slots[i].fence <= done) { pick = i; break; }
    if (pick < 0 && g_nslots < SLOTS) {
        VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
                                      .queueFamilyIndex = vkc.family};
        cmd_slot *s = &g_slots[g_nslots];
        if (!vk_check(vk.vkCreateCommandPool(vkc.device, &pi, NULL, &s->pool), "command pool")) die("command pool");
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = s->pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        if (!vk_check(vk.vkAllocateCommandBuffers(vkc.device, &ai, &s->cb), "command buffer")) die("command buffer");
        pick = g_nslots++;
    }
    if (pick < 0) {   // all in flight: the oldest
        pick = 0;
        for (int i = 1; i < g_nslots; i++) if (g_slots[i].fence < g_slots[pick].fence) pick = i;
        uint64_t t0 = runtime_now_ns();
        mtl_wait(g_slots[pick].fence, UINT64_MAX);
        g_slot_wait_ns += runtime_now_ns() - t0;
    }
    g_cur = pick;
    nvn_dirty_epoch_begin();   // write-watch scans: once per range in this submission (nvn_dirty_win.c)
    vkb_slot_reset(pick);   // its previous submission is complete: upload memory and descriptors are free
    vkb_mt_slot_reset(pick);
    vk.vkResetCommandPool(vkc.device, g_slots[pick].pool, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vk.vkBeginCommandBuffer(g_slots[pick].cb, &bi);
    gpu_time_begin(pick);
}

static void post(post_op o) {
    if (g_npost == g_capost) {
        g_capost = g_capost ? g_capost * 2 : 64;
        g_post = realloc(g_post, (size_t)g_capost * sizeof *g_post);
        if (!g_post) die("post ops");
    }
    g_post[g_npost++] = o;
}
void mtl_sub_event(volatile uint32_t *val, uint32_t mode, uint32_t v) { post((post_op){1, val, mode, v, 0, 0}); }
static uint64_t g_counter_types[32];   // reports by NVN counter type (the per-frame log line)
// ---------- Conditional rendering (NVN SetRenderEnableConditional), evaluated in GPU order ----------
// Ported from MacNativeGames nvn_mtl.m (cpend_*, cond_eval; MIT). TOTK gates its ClearColor commands with it: the CPU
// writes counter=1 to request a clear and the TIMESTAMP_TOP report replayed right after the clear resets it to 0, so the
// clear runs once. Counter reports replayed earlier whose memory write has not happened yet (run_posts writes it when
// the submission retires) are kept here with the value they will write: 0 for timestamps and other types, unknown for
// samples passed. A conditional looks there first, then at game memory - the counter values the GPU would see.
// Replaying every gated clear (as before 2026-10-24) cleared light and history targets on frames the game had not
// asked for: menu and world lighting went black for a few frames after camera cuts.
typedef struct { uint64_t addr, fence, val; int known; } cpend_ent;
#define CPEND_N 4096
static cpend_ent g_cpend[CPEND_N];
static unsigned g_cpend_head, g_cpend_tail;
static pthread_mutex_t g_cpend_mu = PTHREAD_MUTEX_INITIALIZER;   // replay thread pushes, retire thread clears
static void cpend_push(uint64_t addr, uint64_t fence, uint64_t val, int known) {
    pthread_mutex_lock(&g_cpend_mu);
    g_cpend[g_cpend_head % CPEND_N] = (cpend_ent){addr, fence, val, known};
    g_cpend_head++;
    pthread_mutex_unlock(&g_cpend_mu);
}
static void cpend_done(uint64_t fence) {   // the reports of this submission are in memory now
    pthread_mutex_lock(&g_cpend_mu);
    if (g_cpend_head - g_cpend_tail > CPEND_N) g_cpend_tail = g_cpend_head - CPEND_N;
    for (unsigned i = g_cpend_tail; i != g_cpend_head; i++)
        if (g_cpend[i % CPEND_N].addr && g_cpend[i % CPEND_N].fence <= fence) g_cpend[i % CPEND_N].addr = 0;
    while (g_cpend_tail != g_cpend_head && !g_cpend[g_cpend_tail % CPEND_N].addr) g_cpend_tail++;
    pthread_mutex_unlock(&g_cpend_mu);
}
static int cpend_lookup(uint64_t addr, uint64_t *val) {   // 1 known (in *val), 0 pending but unknown, -1 none (read memory)
    int r = -1;
    pthread_mutex_lock(&g_cpend_mu);
    unsigned n = g_cpend_head - g_cpend_tail;
    if (n > CPEND_N) n = CPEND_N;
    for (unsigned k = 0; k < n; k++) {   // the latest report to the address
        const cpend_ent *e = &g_cpend[(g_cpend_head - 1 - k) % CPEND_N];
        if (e->addr == addr) { r = e->known; *val = e->val; break; }
    }
    pthread_mutex_unlock(&g_cpend_mu);
    return r;
}
static vkb_cnt g_cond_skipped;     // draws and clears not replayed (log line)
static uint64_t g_cond_unknown;    // conditionals taken as enabled (log line; the walk / one thread)
static int cond_eval(const p_render_cond *c) {   // 1: rendering enabled
    uint64_t x = 0, y = 0;
    int kx = cpend_lookup(c->addr, &x), ky = cpend_lookup(c->addr + 16, &y);
    void *bf; uint64_t off;
    if (kx == 0 || ky == 0 || !mtl_addr(c->addr, 32, &bf, &off)) { g_cond_unknown++; return 1; }
    if (kx < 0) memcpy(&x, (const void *)(uintptr_t)c->addr, 8);
    if (ky < 0) memcpy(&y, (const void *)(uintptr_t)(c->addr + 16), 8);
    return c->mode == 0 ? x == y : x != y;
}
void mtl_sub_counter(uint64_t addr, uint32_t type) {
    g_counter_types[type & 31]++;
    cpend_push(addr, g_fence + 1, 0, type != NVN_COUNTER_TYPE_SAMPLES_PASSED);   // the counter word run_posts will write
    post((post_op){2, NULL, 0, 0, addr, type});
}

// Everything before is visible to everything after (step 1: transfers only; passes get precise barriers later).
static void full_barrier(VkCommandBuffer cb) {
    VkMemoryBarrier2 mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vk.vkCmdPipelineBarrier2(cb, &di);
}

// A guest barrier's mask says what the game wants ordered: ORDER_* bits order draws against each other,
// INVALIDATE_TEXTURE/SHADER/TEXTURE_DESCRIPTOR/ZCULL invalidate caches. Today every mask gets the same global
// barrier. With TOTK_VK_BARRIER_NARROW=1 the invalidation bits get a narrower barrier: the writes before the
// barrier only need to be visible to the stages that read the invalidated caches, not to all commands. The
// ORDER_* bits still order the draws themselves, so they keep the global barrier.
static void narrow_barrier(VkCommandBuffer cb, uint32_t mask) {
    VkPipelineStageFlags2 dst = 0;
    if (mask & 0x10) dst |= VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;   // INVALIDATE_TEXTURE
    if (mask & 0x20) dst |= VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;    // INVALIDATE_SHADER
    if (mask & 0x40) dst |= VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT;     // INVALIDATE_TEXTURE_DESCRIPTOR
    if (mask & 0x80) dst |= VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT;   // INVALIDATE_ZCULL
    if (!dst) dst = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkMemoryBarrier2 mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = dst,
        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT};
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vk.vkCmdPipelineBarrier2(cb, &di);
}

// TOTK_WATCH=<address>:<bytes>: GPU-side writes into that range (buffer copies, inline uniform updates) are logged too.
static int watched(uint64_t dst, uint64_t n) {
    static uint64_t lo, hi;
    static int init;
    if (!init) {
        init = 1;
        const char *e = getenv("TOTK_WATCH");
        if (e) { char *end; lo = strtoull(e, &end, 0); hi = *end == ':' ? lo + strtoull(end + 1, NULL, 0) : lo; }
    }
    return hi > lo && dst < hi && lo < dst + n;
}

void mtl_sub_copy(uint64_t src, uint64_t dst, uint64_t n) {
    if (watched(dst, n)) {
        static int said;
        if (said++ < 32) VLOG("[watch] present %llu: GPU copy %#llx -> %#llx (%llu bytes)", (unsigned long long)vkb_frame(),
                              (unsigned long long)src, (unsigned long long)dst, (unsigned long long)n);
    }
    if (g_ok != 1 || !n) { if (g_ok != 1 && n) memmove((void *)(uintptr_t)dst, (const void *)(uintptr_t)src, n); return; }
    pass_end_why(PE_COPY);
    vkb_mirrors_evict(src, n);   // ranges that straddle a mirror: game memory first
    vkb_mirrors_evict(dst, n);
    vkb_pool_use(src, n, 0);
    vkb_pool_use(dst, n, 1);
    vkb_ucap_drop(dst, n);
    VkBuffer sb, db; VkDeviceSize so, dof;
    int from_cap = vkb_ucap_range(src, n, &sb, &so);   // the source as of the submit call
    if (watched(dst, n)) {
        float cv[4] = {0}, mv[4] = {0};
        vkb_ucap_read(src + 0x30, cv, 16);
        memcpy(mv, (const void *)(uintptr_t)(src + 0x30), 16);
        static int said;
        if (vkb_frame() >= 330 && said++ < 64) VLOG("[watch] present %llu: copy %#llx -> %#llx from the capture %d (why %d); source +0x30 captured %g %g %g %g, memory now %g %g %g %g",
                              (unsigned long long)vkb_frame(), (unsigned long long)src, (unsigned long long)dst, from_cap, vkb_ucap_why(src, n), cv[0], cv[1], cv[2], cv[3], mv[0], mv[1], mv[2], mv[3]);
    }
    if ((!from_cap && !vkb_gpu_addr(src, n, &sb, &so)) || !vkb_gpu_addr(dst, n, &db, &dof)) {
        vkb_audit(A_COPY_SKIPPED, NULL);
        static int said; if (said++ < 8) VLOG("copy %#llx -> %#llx (%llu bytes) outside the memory pools: skipped",
                                              (unsigned long long)src, (unsigned long long)dst, (unsigned long long)n);
        return;
    }
    pass_end_why(PE_COPY);
    VkCommandBuffer cb = vkb_cmd();
    full_barrier(cb);
    VkBufferCopy r = {so, dof, n};
    vkb_checkpoint("copy buffer", NULL, NULL);
    vk.vkCmdCopyBuffer(cb, sb, db, 1, &r);
    full_barrier(cb);
}

static uint64_t g_updates_skipped;   // TOTK_VK_UPDATE=skip: updates left out, for the measurement line
// Inline updates kept in the copy (vkb_ucap.c) while a pass is open: written to memory when it ends, all at once.
typedef struct { uint64_t dst, n; const uint8_t *data; } ub_t;
static __thread ub_t *t_ub;
static __thread int t_nub, t_capub;
static void ub_write(VkCommandBuffer cb, uint64_t dst, uint64_t n, const uint8_t *data) {   // between full barriers
    VkBuffer db; VkDeviceSize off;
    if (!vkb_gpu_addr(dst, n, &db, &off)) return;
    // vkCmdUpdateBuffer: 4-byte aligned, at most 65536 bytes per call
    if (!(off & 3) && !(n & 3)) {
        for (uint64_t k = 0; k < n; k += 65536) vk.vkCmdUpdateBuffer(cb, db, off + k, n - k < 65536 ? n - k : 65536, data + k);
    } else {
        vkb_audit(A_UPDATE_SKIPPED, NULL);
        static int said; if (said++ < 4) VLOG("[temporary] unaligned uniform update %#llx+%llu: skipped", (unsigned long long)dst, (unsigned long long)n);
    }
}
static void ub_flush(VkCommandBuffer cb) {   // the pass has ended
    if (!t_nub) return;
    for (int i = 0; i < t_nub; i++) { vkb_mirrors_evict(t_ub[i].dst, t_ub[i].n); vkb_pool_use(t_ub[i].dst, t_ub[i].n, 1); }
    full_barrier(cb);
    for (int i = 0, first = 0; i < t_nub; i++) {
        const ub_t *w = &t_ub[i];
        // Transfers to overlapping destinations must complete in command order.
        for (int j = first; j < i; j++) {
            if (t_ub[j].dst < w->dst + w->n && w->dst < t_ub[j].dst + t_ub[j].n) {
                full_barrier(cb);
                first = i;
                break;
            }
        }
        ub_write(cb, w->dst, w->n, w->data);
    }
    full_barrier(cb);
    t_nub = 0;
}
int vkb_ub_pending(void) { return t_nub != 0; }
int vkb_ub_deferred(uint64_t addr, uint64_t size) {   // a kept update of this pass not yet in memory overlaps the range
    if (!size) return 0;
    for (int i = 0; i < t_nub; i++) if (t_ub[i].dst < addr + size && addr < t_ub[i].dst + t_ub[i].n) return 1;
    return 0;
}
static void update_buffer(uint64_t dst, uint64_t n, const uint8_t *data) {
    if (watched(dst, n)) {
        static int said;
        float f[4] = {0};
        memcpy(f, data, n < 16 ? n : 16);
        if (said++ < 32) VLOG("[watch] present %llu: uniform update %#llx+%llu from command memory %p: %g %g %g %g",
                              (unsigned long long)vkb_frame(), (unsigned long long)dst, (unsigned long long)n,
                              (const void *)data, f[0], f[1], f[2], f[3]);
    }
    if (g_ok != 1) { memcpy((void *)(uintptr_t)dst, data, n); return; }
    if (!n) return;
    // TOTK_VK_UPDATE=skip (measurement only): the update is left out altogether -- no pass break, no pair of barriers, no
    // command -- so the frame says what the 236 breaks a frame cost. Draws read the submit-call capture of the bytes
    // (vkb_ucap.c), which is what the game wrote before the update, so the frame renders with those uniforms a step old.
    static int skip_update = -1;
    if (skip_update < 0) { const char *e = getenv("TOTK_VK_UPDATE"); skip_update = e && !strcmp(e, "skip"); }
    if (skip_update) { g_updates_skipped++; return; }
    // Kept in the copy: later draws read a version with it, CPU reads see it (vkb_ucap.c); else later draws read the
    // updated memory and CPU reads (pointers) the updated bytes.
    int kept = vkb_ucap_update(dst, n, data);
    if (kept && vkb_in_pass()) {
        // Earlier draws hold their own versions. Only the final bytes need to reach memory.
        if (t_nub && t_ub[t_nub - 1].dst == dst && t_ub[t_nub - 1].n == n) {
            t_ub[t_nub - 1].data = data;
            return;
        }
        if (t_nub == t_capub) { t_capub = t_capub ? t_capub * 2 : 256; if (!(t_ub = realloc(t_ub, sizeof *t_ub * (size_t)t_capub))) die("kept uniform updates"); }
        t_ub[t_nub++] = (ub_t){dst, n, data};
        return;
    }
    pass_end_why(PE_UPDATE);
    vkb_mirrors_evict(dst, n);
    vkb_pool_use(dst, n, 1);
    VkCommandBuffer cb = vkb_cmd();
    full_barrier(cb);
    ub_write(cb, dst, n, data);
    full_barrier(cb);
}

// ---------------- render passes (milestone 3.3 step 3) ----------------
// SetRenderTargets only records the targets; the pass (dynamic rendering) begins at the first command that renders and
// ends before anything that is not a draw or a clear (copies, other passes, the end of the submission).
static __thread p_set_rt g_rt;       // current render targets (per recording thread)
static _Atomic uint64_t g_ticket;   // presents so far
static __thread int g_in_pass;
static __thread uint32_t g_pass_fb;      // the current pass's feedback targets (vkb.h)
static __thread VkExtent2D g_pass_extent;

VkCommandBuffer vkb_cmd(void) { return t_cb ? t_cb : g_cur >= 0 ? g_slots[g_cur].cb : VK_NULL_HANDLE; }
int vkb_slot(void) { return g_cur; }
int vkb_slot_idle(int s) { return s != g_cur && s < g_nslots && g_slots[s].fence <= mtl_done(); }   // (vkb_ring_reclaim)
int vkb_in_pass(void) { return g_in_pass; }
const p_set_rt *vkb_rt(void) { return &g_rt; }
uint64_t vkb_frame(void) { return atomic_load(&g_ticket); }
int vkb_rt_count(void) { return g_rt.n < 0 ? 0 : g_rt.n > 8 ? 8 : g_rt.n; }
VkExtent2D vkb_rt_extent(void) { return g_pass_extent; }
int vkb_ready(void) { return g_ok == 1; }

// ---- TOTK_GPU_PASSPROF=<seconds>: GPU time of every render pass of a window of PP_FRAMES presents that opens
// <seconds> after the game first presents (a timestamp at a pass's start and end; work between passes - copies,
// dispatches, barriers - as gaps). One timestamp pair per pass, not per draw: per-draw timestamps serialise the GPU and
// inflate small draws. Naming one present in advance proved uncatchable twice, because nothing knows which present lands
// in the scene the harness walked to, so the window is a delay from play and the report aggregates it by pass kind -
// extent, formats and first fragment shader - ranked by total GPU time, with the per-frame totals beside it
// (development). A pure delay also proved uncatchable once: the save load and its movie run long enough that the delay
// expires on the title screen, so with TOTK_GPU_PASSPROF_DRAWS=<draws> the window additionally waits until one
// presented frame records at least that many draws of its own - the real scene's workload, far above any title or
// loading screen. The comparison is that frame's draws, not the running total: the total crosses any threshold during
// the title anyway.
enum { PP_MAX = 8192, PP_FRAMES = 4, PP_KINDS = 256 };
typedef struct { uint32_t w, h, ncolor, fmt0, depth, draws; uint64_t draws0, frame; char key[16]; } pp_info;
typedef struct { char kind[80]; uint32_t count; uint64_t draws; double ms, max_ms; } pp_kind;
static VkQueryPool g_ppq;
static pp_info g_pp[PP_MAX];
static pp_kind g_ppk[PP_KINDS];
static int g_ppn, g_ppkn, g_pp_done;
static uint64_t g_pp_t0;        // first present: the window opens pp_after_s() after this
static uint64_t g_pp_present0;  // the present that closed the first profiled frame, and the last
static uint64_t g_pp_present1;
static int g_pp_started;        // window open: the passes recorded from here are timed
static int g_pp_frames;         // profiled presents closed so far
// The profiled frame is recorded by several threads at once (the pass profile no longer forces one thread,
// vkb_mt_on), so the table is shared: its bookkeeping is under a lock, and which pass this thread opened is
// per thread. A pass's draw count comes from its recording worker; the GPU timestamps determine coverage.
static __thread int g_pp_open = -1;
static pthread_mutex_t g_pp_mu = PTHREAD_MUTEX_INITIALIZER;
static long pp_after_s(void) {   // start the window this many seconds after the first present
    static long at = -1;
    if (at < 0) { const char *e = getenv("TOTK_GPU_PASSPROF"); at = e ? atol(e) : 0; }
    return at;
}
static int pp_on(void) { return g_pp_started && !g_pp_done && g_pp_frames < PP_FRAMES; }
static long pp_draws_gate(void) {   // 0 (default): pure delay, the old behaviour
    static long at = -1;
    if (at < 0) { const char *e = getenv("TOTK_GPU_PASSPROF_DRAWS"); at = e ? atol(e) : 0; }
    return at;
}
void vkb_passprof_note(const char *key) {   // vkb_draw.c: the first fragment shader of the open pass
    if (g_pp_open < 0 || !key) return;
    pthread_mutex_lock(&g_pp_mu);
    if (!g_pp[g_pp_open].key[0]) snprintf(g_pp[g_pp_open].key, sizeof g_pp[0].key, "%.12s", key);
    pthread_mutex_unlock(&g_pp_mu);
}
static void pp_begin(VkCommandBuffer cb, VkExtent2D ext) {
    if (!pp_on() || g_pp_open >= 0) return;   // one pass open per thread (a pass inside a pass: the profile is of the first)
    pthread_mutex_lock(&g_pp_mu);
    if (g_pp_done || g_ppn >= PP_MAX / 2) { pthread_mutex_unlock(&g_pp_mu); return; }
    if (!g_ppq) {
        VkQueryPoolCreateInfo ci = {VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_TIMESTAMP,
                                            .queryCount = PP_MAX};
        if (!vk_check(vk.vkCreateQueryPool(vkc.device, &ci, NULL, &g_ppq), "pass timestamp pool")) { g_pp_done = 1; pthread_mutex_unlock(&g_pp_mu); return; }
        vk.vkResetQueryPool(vkc.device, g_ppq, 0, PP_MAX);
    }
    pp_info *p = &g_pp[g_ppn];
    memset(p, 0, sizeof *p);
    p->w = ext.width; p->h = ext.height;
    p->ncolor = (uint32_t)(g_rt.n < 0 ? 0 : g_rt.n);
    p->fmt0 = g_rt.n > 0 && g_rt.color[0] ? (uint32_t)g_rt.color[0]->d.format : 0;
    p->depth = g_rt.depth ? (uint32_t)g_rt.depth->d.format : 0;
    p->frame = vkb_frame();
    p->draws0 = vkb_worker_draw_count();
    vk.vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, g_ppq, (uint32_t)(2 * g_ppn));
    g_pp_open = g_ppn++;
    pthread_mutex_unlock(&g_pp_mu);
}
static void pp_end(VkCommandBuffer cb) {
    if (g_pp_open < 0) return;
    int i = g_pp_open;
    g_pp_open = -1;
    pthread_mutex_lock(&g_pp_mu);
    g_pp[i].draws = (uint32_t)(vkb_worker_draw_count() - g_pp[i].draws0);
    vk.vkCmdWriteTimestamp2(cb, VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, g_ppq, (uint32_t)(2 * i + 1));
    pthread_mutex_unlock(&g_pp_mu);
}
static int pp_cmp(const void *a, const void *b) {
    double x = ((const pp_kind *)a)->ms, y = ((const pp_kind *)b)->ms;
    return x < y ? 1 : x > y ? -1 : 0;
}

typedef struct { uint64_t frame, start, end; } pp_interval;
typedef struct { uint64_t covered, between; } pp_coverage;

static int pp_interval_order(const void *a, const void *b) {
    const pp_interval *x = a, *y = b;
    if (x->frame != y->frame) return x->frame < y->frame ? -1 : 1;
    return (x->start > y->start) - (x->start < y->start);
}

// Timestamps from different command buffers may arrive out of order or cover the same GPU ticks. Union the
// intervals within each present. Gaps measure uncovered time inside a present's span, which can include idle time.
static pp_coverage pp_measure_coverage(pp_interval *intervals, size_t count) {
    qsort(intervals, count, sizeof *intervals, pp_interval_order);
    pp_coverage result = {0};
    uint64_t frame = 0, end = 0;
    int have_interval = 0;
    for (size_t i = 0; i < count; i++) {
        const pp_interval *interval = &intervals[i];
        if (interval->end < interval->start) continue;
        if (!have_interval || frame != interval->frame) {
            frame = interval->frame;
            end = interval->end;
            have_interval = 1;
            result.covered += end - interval->start;
            continue;
        }
        if (interval->start > end) {
            result.between += interval->start - end;
            end = interval->start;
        }
        if (interval->end > end) {
            result.covered += interval->end - end;
            end = interval->end;
        }
    }
    return result;
}

static void pp_report(void) {   // once the window is full: wait for the GPU, read, group by kind, print
    g_pp_done = 1;
    if (!g_ppn) return;
    mtl_finish();
    uint64_t *ts = malloc(sizeof *ts * 2 * (size_t)g_ppn);
    pp_interval *intervals = malloc(sizeof *intervals * (size_t)g_ppn);
    if (!ts || !intervals) { free(ts); free(intervals); return; }
    VkResult r = vk.vkGetQueryPoolResults(vkc.device, g_ppq, 0, (uint32_t)(2 * g_ppn), sizeof *ts * 2 * (size_t)g_ppn, ts, sizeof *ts,
                                         VK_QUERY_RESULT_64_BIT);
    if (r != VK_SUCCESS) { VLOG("pass profile: results %d", (int)r); free(ts); free(intervals); return; }
    double per = vkc.props.limits.timestampPeriod / 1e6;
    for (int i = 0; i < g_ppn; i++) {
        pp_info *p = &g_pp[i];
        double ms = ts[2 * i + 1] > ts[2 * i] ? (double)(ts[2 * i + 1] - ts[2 * i]) * per : 0;
        intervals[i] = (pp_interval){p->frame, ts[2 * i], ts[2 * i + 1]};
        char kind[80];
        // No spaces in the kind: one field, and the log line stays parseable as it is read back.
        snprintf(kind, sizeof kind, "%ux%u/%uc/fmt%x/d%x/%s", p->w, p->h, p->ncolor, p->fmt0, p->depth,
                 p->key[0] ? p->key : "-");
        pp_kind *k = NULL;
        for (int j = 0; j < g_ppkn; j++)
            if (!strcmp(g_ppk[j].kind, kind)) { k = &g_ppk[j]; break; }
        if (!k && g_ppkn < PP_KINDS) {
            k = &g_ppk[g_ppkn++];
            memset(k, 0, sizeof *k);
            snprintf(k->kind, sizeof k->kind, "%s", kind);
        }
        if (k) { k->count++; k->draws += p->draws; k->ms += ms; if (ms > k->max_ms) k->max_ms = ms; }
    }
    pp_coverage coverage = pp_measure_coverage(intervals, (size_t)g_ppn);
    double inpass = (double)coverage.covered * per, gaps = (double)coverage.between * per;
    int frames = g_pp_frames ? g_pp_frames : 1;
    VLOG("pass profile of presents %llu..%llu: %d passes over %d presents, %.2f ms in passes, %.2f ms between them, "
         "%.2f ms first to last (%.2f ms in passes per present) [timestamp union]",
         (unsigned long long)g_pp_present0, (unsigned long long)g_pp_present1, g_ppn, g_pp_frames, inpass, gaps, inpass + gaps,
         inpass / frames);
    qsort(g_ppk, (size_t)g_ppkn, sizeof *g_ppk, pp_cmp);
    for (int k = 0; k < g_ppkn && k < 25; k++) {
        pp_kind *r = &g_ppk[k];
        VLOG("  %7.3f ms x%u  %s  %u draws avg  per present %.2f ms  peak %.3f ms", r->ms, r->count, r->kind,
             (unsigned)(r->draws / (r->count ? r->count : 1)), r->ms / frames, r->max_ms);
    }
    free(intervals);
    free(ts);
}
// Called once per present at the report point: anchors the clock at the first present, counts the presents inside the
// window, and takes the report when the window is full. Runs whether or not the window is visible, so a frame the game
// drops cannot leave the profile waiting for a present that never comes.
static void pp_window(void) {
    if (pp_after_s() <= 0 || g_pp_done || vkb_frame() < 1) return;   // off: nothing timed, nothing allocated
    static uint64_t seen;   // the running total at the previous present: the gate reads one frame's own draws
    uint64_t draws = atomic_load_explicit(&g_timing_draws, memory_order_relaxed);
    if (!g_pp_t0) { g_pp_t0 = runtime_now_ns(); seen = draws; return; }
    uint64_t frame_draws = draws - seen;
    seen = draws;
    if (!g_pp_started) {   // the window opens at a present, never mid-frame: a frame half in the window is not measurable
        if ((runtime_now_ns() - g_pp_t0) / 1000000000ull < (uint64_t)pp_after_s()) return;
        if (pp_draws_gate() > 0 && frame_draws < (uint64_t)pp_draws_gate()) {
            g_pp_t0 = runtime_now_ns();   // still title/loading work: re-arm the delay and keep waiting for the scene
            return;
        }
        g_pp_started = 1;
        return;
    }
    if (!g_pp_present0) g_pp_present0 = vkb_frame();
    g_pp_present1 = vkb_frame();
    if (++g_pp_frames < PP_FRAMES) return;
    pp_report();
}

static void pass_end(void) {
    if (!g_in_pass) return;
    vk.vkCmdEndRendering(vkb_cmd());
    pp_end(vkb_cmd());
    g_in_pass = 0;
    ub_flush(vkb_cmd());   // the pass's kept uniform updates reach memory
}

static uint32_t level_size(uint32_t v, const view_t *view) {
    uint32_t base = view && view->set_levels ? view->base_level : 0, s = v >> base;
    return s ? s : 1;
}

// 0 when the targets cannot be rendered to (no image yet for a format). Without any target the pass has no attachments
// and covers `bare` (the draw's viewport): TOTK draws with no targets whose fragment shaders write storage buffers (the
// ambient light from the environment cube map goes to the scene buffer that the lighting reads).
// fb: targets that the pass's draws also sample (vkb.h): TOTK's G-buffer decals read the G-buffer they draw into and
// effects read the depth they test against, as on NVN where a bound target may be sampled.
static __thread uint64_t g_pass_serial;   // passes begun on this thread (vkb_pass_serial: per-pass state of the draws)
uint64_t vkb_pass_serial(void) { return g_pass_serial; }
static void shadow_presync(void);
static void span_presync(void);
static int pass_begin(VkExtent2D bare, uint32_t fb) {
    if (g_in_pass) return 1;
    shadow_presync();
    span_presync();   // ranges across pools brought up to date (outside a pass)
    g_pass_serial++;
    if (!vkc.has_feedback_loop && !vkb_fb_general()) fb = 0;
    const VkImageLayout fb_layout = vkc.has_feedback_loop ? VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT : VK_IMAGE_LAYOUT_GENERAL;
    g_pass_fb = fb;
    VkCommandBuffer cb = vkb_cmd();
    if (vkb_stores_take()) {   // storage writes of earlier draws are visible to this pass (vkb_draw.c g_stores_pending)
        VkMemoryBarrier2 mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
            .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
        VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
        vk.vkCmdPipelineBarrier2(cb, &dep);
    }
    VkRenderingAttachmentInfo color[8] = {0}, depth = {0}, stencil = {0};
    uint32_t w = UINT32_MAX, h = UINT32_MAX, layers = 1;
    int ncolor = g_rt.n < 0 ? 0 : g_rt.n > 8 ? 8 : g_rt.n, any = 0;
    for (int i = 0; i < ncolor; i++) {
        color[i].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        vkb_image *im = g_rt.color[i] ? vkb_image_of(g_rt.color[i]) : NULL;
        const view_t *v = g_rt.has_cview[i] ? &g_rt.cview[i] : NULL;
        if (im && im->refresh_from) vkb_tex_refresh(cb, im);   // newer contents at this memory in another size (not in a pass yet)
        VkImageView image_view = im && im->aspect == VK_IMAGE_ASPECT_COLOR_BIT ? vkb_view(im, v, 1, -1) : VK_NULL_HANDLE;
        if (!image_view) {
            if (im) vkb_audit(A_RT_NOT_ATTACHABLE, NULL);
            if (im) {   // once per texture: which views of which textures (GPU compression into block-sized texels, L19)
                static uint64_t seen[64];
                static int nseen;
                int k = 0;
                while (k < nseen && seen[k] != im->serial) k++;
                if (k == nseen && nseen < 64) {
                    seen[nseen++] = im->serial;
                    VLOG("[temporary] texture %llu (format %#x %ux%u levels %u at %p) as a render target: not attachable (compressed); view %s%#x level %d, present %llu",
                         (unsigned long long)im->serial, im->d.format, im->width, im->height, im->levels, (const void *)im->storage,
                         v && v->set_format ? "format " : "no format ", v && v->set_format ? v->format : 0, v && v->set_levels ? v->base_level : 0,
                         (unsigned long long)vkb_frame());
                }
            }
            continue;
        }
        int loop = (fb >> i) & 1;
        VkImageLayout layout = loop ? fb_layout : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        vkb_image_use(cb, im, layout, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | (loop ? VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT : 0),
                      VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | (loop ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT : 0));
        color[i].imageView = image_view;
        vkb_image_written(im);
        color[i].imageLayout = layout;
        color[i].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        color[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        uint32_t lw = level_size(im->width, v), lh = level_size(im->height, v);
        if (lw < w) w = lw;
        if (lh < h) h = lh;
        any = 1;
    }
    vkb_image *dim = g_rt.depth ? vkb_image_of(g_rt.depth) : NULL;
    if (dim && dim->refresh_from) vkb_tex_refresh(cb, dim);
    if (dim && (dim->aspect & (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT))) {
        const view_t *v = g_rt.has_dview ? &g_rt.dview : NULL;
        int loop = (fb & VKB_FB_DEPTH) != 0;
        VkImageLayout layout = loop ? fb_layout : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        vkb_image_use(cb, dim, layout,
                      VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | (loop ? VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT : 0),
                      VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | (loop ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT : 0));
        VkRenderingAttachmentInfo a = {VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = vkb_view(dim, v, 1, -1),
            .imageLayout = layout, .loadOp = VK_ATTACHMENT_LOAD_OP_LOAD,
            .storeOp = VK_ATTACHMENT_STORE_OP_STORE};
        vkb_image_written(dim);
        if (dim->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) depth = a;
        if (dim->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) stencil = a;
        uint32_t lw = level_size(dim->width, v), lh = level_size(dim->height, v);
        if (lw < w) w = lw;
        if (lh < h) h = lh;
        any = 1;
    }
    if (!any) {
        if (ncolor || !bare.width || !bare.height) return 0;   // targets that cannot be attached: not drawn
        w = bare.width < vkc.props.limits.maxFramebufferWidth ? bare.width : vkc.props.limits.maxFramebufferWidth;
        h = bare.height < vkc.props.limits.maxFramebufferHeight ? bare.height : vkc.props.limits.maxFramebufferHeight;
    }
    // Shadow throttle: a depth-only pass of the shadow-map size is redrawn every Nth present (see shadow_throttle).
    // The pass is not begun and its draws are suppressed; the depth image keeps its previous contents (loadOp LOAD).
    g_shadow_off = 0;
    if (g_shadow_throttle && !ncolor && depth.imageView && w == 720 && h == 720) {
        uint64_t fr = atomic_load(&g_ticket);
        if ((fr % (uint64_t)g_shadow_throttle) != 0) {
            g_shadow_off = 1;
            vkb_cnt_add(g_n_shadowskipped, 1);
            return 1;
        }
    }
    g_pass_extent = (VkExtent2D){w, h};
    VkRenderingInfo ri = {VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, {w, h}}, .layerCount = layers,
        .colorAttachmentCount = (uint32_t)ncolor, .pColorAttachments = color,
        .pDepthAttachment = depth.imageView ? &depth : NULL, .pStencilAttachment = stencil.imageView ? &stencil : NULL};
    vkb_checkpoint("begin pass", NULL, NULL);
    pp_begin(cb, g_pass_extent);
    vk.vkCmdBeginRendering(cb, &ri);
    vkb_cnt_add(g_n_passes, 1);
    g_in_pass = 1;
    return 1;
}

// TOTK_VK_TRACE=<n>[@<present>]: the first n render-target and clear commands (from that present on), with their
// textures (development).
static long trace_left(void) {
    static long left = -1;
    static unsigned long long from;
    if (left < 0) {
        const char *e = getenv("TOTK_VK_TRACE");
        left = e ? atol(e) : 0;
        from = e && strchr(e, '@') ? strtoull(strchr(e, '@') + 1, NULL, 10) : 0;
    }
    if (atomic_load(&g_ticket) < from) return 0;
    return left > 0 ? left-- : 0;
}
static void trace_tex(const char *what, int i, const tex_t *t, const view_t *v) {
    if (t) VLOG("  %s %d: texture %llu format %#x target %d %ux%ux%u levels %u%s layers %u+%u level %u format %#x @%p", what, i,
                (unsigned long long)t->serial, t->d.format, t->d.target, t->d.width, t->d.height, t->d.depth, t->d.levels,
                v ? " | view" : "", v && v->set_layers ? v->min_layer : 0, v && v->set_layers ? v->nlayers : 0,
                v && v->set_levels ? v->base_level : 0, v && v->set_format ? v->format : 0u, (const void *)t->mem);
}
// TOTK_RT_LOG=<NVN format>:<width>x<height> (development): render targets of that format and size, once per texture
// serial and level, with their memory and shape; and draws into one that conditional rendering skipped (terrain tiles
// baked into 0xd:260x260 targets, L19).
int vkb_rt_log_d(const nvn_texdesc *d) {   // TOTK_RT_LOG matches this descriptor (also copies, clears, uploads)
    static int fmt = -2;
    static unsigned w, h;
    if (fmt == -2) { const char *e = getenv("TOTK_RT_LOG"); fmt = e && sscanf(e, "%i:%ux%u", &fmt, &w, &h) == 3 ? fmt : -1; }
    return fmt >= 0 && d && (int)d->format == fmt && d->width == w && d->height == h;
}
int vkb_rt_log_match(const tex_t *t) { return t && vkb_rt_log_d(&t->d); }
static void rt_log(int skipped) {
    static uint64_t seen[8192];
    static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
    for (int i = 0; i < g_rt.n && i < 8; i++) {
        const tex_t *t = g_rt.color[i];
        if (!vkb_rt_log_match(t)) continue;
        unsigned level = g_rt.has_cview[i] && g_rt.cview[i].set_levels ? (unsigned)g_rt.cview[i].base_level : 0;
        // once per texture, level and present (a target drawn again later, as when a save loads, shows again)
        uint64_t k = ((t->serial << 5 | level) << 1 | (uint64_t)skipped) * 0x100000001B3ull ^ vkb_frame();
        pthread_mutex_lock(&mu);
        int dup = 0;
        for (unsigned j = (unsigned)(k * 0x9E3779B97F4A7C15ull >> 51), n = 0; n < 8192; j = (j + 1) & 8191, n++) {
            if (seen[j] == k + 1) { dup = 1; break; }
            if (!seen[j]) { seen[j] = k + 1; break; }
        }
        pthread_mutex_unlock(&mu);
        if (dup) continue;
        vkb_image *im = vkb_image_of(t);
        VLOG("[rtlog] %s texture %llu level %u (image %llu%s) format %#x %ux%u levels %u flags %#x at %p, present %llu",
             skipped ? "draw skipped (conditional rendering) into" : "target", (unsigned long long)t->serial, level,
             im ? (unsigned long long)im->serial : 0ull, im && im->gpu_written ? ", GPU-written" : "", t->d.format, t->d.width, t->d.height,
             t->d.levels, t->d.flags, (const void *)t->mem, (unsigned long long)vkb_frame());
    }
}
static void trace_rt(void) {
    rt_log(0);
    if (!trace_left()) return;
    VLOG("[trace] SetRenderTargets %d colour + %s", g_rt.n, g_rt.depth ? "depth" : "no depth");
    for (int i = 0; i < g_rt.n && i < 8; i++) trace_tex("colour", i, g_rt.color[i], g_rt.has_cview[i] ? &g_rt.cview[i] : NULL);
    trace_tex("depth", 0, g_rt.depth, g_rt.has_dview ? &g_rt.dview : NULL);
}

int vkb_pass_begin(VkExtent2D bare, uint32_t fb) { return pass_begin(bare, fb); }
uint32_t vkb_pass_fb(void) { return g_in_pass ? g_pass_fb : 0; }
vkb_cnt vkb_pass_end_n[PE_COUNT];   // passes ended, by reason (the per-frame log line)
static void pass_end_why(int why) { if (g_in_pass) vkb_cnt_add(vkb_pass_end_n[why], 1); pass_end(); }
void vkb_pass_end_r(int why) { pass_end_why(why); }
void vkb_pass_end(void) { pass_end_why(PE_OTHER); }

// The area a clear covers: on NVN (as in GL) clears are limited to the scissor rectangle. TOTK builds the Depths'
// revealed-area mask (500x400) in 50x50 tiles, clearing each tile under its scissor before drawing it; clearing the
// whole target wiped the tiles drawn before, so the mask stayed empty: the Depths' ground dark and its map unrevealed
// (L20, 2026-10-27). TOTK_VK_CLEAR_SCISSOR=0: whole target as before (A/B).
static VkRect2D clear_rect(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("TOTK_VK_CLEAR_SCISSOR"); on = !e || *e != '0'; }
    VkRect2D full = {{0, 0}, g_pass_extent}, s;
    if (!on || !vkb_scissor(&s)) return full;
    int32_t x0 = s.offset.x, y0 = s.offset.y, x1 = x0 + (int32_t)s.extent.width, y1 = y0 + (int32_t)s.extent.height;
    if (x1 > (int32_t)g_pass_extent.width) x1 = (int32_t)g_pass_extent.width;
    if (y1 > (int32_t)g_pass_extent.height) y1 = (int32_t)g_pass_extent.height;
    if (x1 <= x0 || y1 <= y0) return (VkRect2D){{0, 0}, {0, 0}};
    return (VkRect2D){{x0, y0}, {(uint32_t)(x1 - x0), (uint32_t)(y1 - y0)}};
}
static void clear_color(const p_clear_color *c) {
    if (trace_left()) {
        VkRect2D s = {0};
        int has = vkb_scissor(&s);
        float v[4] = {0};
        int hv = vkb_viewport0(v);
        VLOG("[trace] ClearColor index %d mask %#x rgba %g %g %g %g scissor %s %d,%d %ux%u viewport %s %g,%g %gx%g", c->index, c->mask, c->rgba[0],
             c->rgba[1], c->rgba[2], c->rgba[3], has ? "set" : "none", s.offset.x, s.offset.y, s.extent.width, s.extent.height, hv ? "set" : "none",
             v[0], v[1], v[2], v[3]);
    }
    if (c->index < 0 || c->index >= 8 || c->index >= g_rt.n || !g_rt.color[c->index]) return;
    static int skip = -2;   // TOTK_VK_SKIP_CLEAR=<index>: colour clears of that target index are not replayed (development A/B)
    if (skip == -2) { const char *e = getenv("TOTK_VK_SKIP_CLEAR"); skip = e ? atoi(e) : -1; }
    if (c->index == skip) return;
    if ((c->mask & 0xF) != 0xF) {   // [temporary] per-channel masked clears need a draw (step 5)
        vkb_audit(A_CLEAR_MASKED, NULL);
        static int said; if (!said++) VLOG("[temporary] clear with channel mask %#x: not replayed yet", c->mask);
        if (!(c->mask & 0xF)) return;
    }
    if (!pass_begin((VkExtent2D){0, 0}, 0)) return;
    VkClearAttachment a = {VK_IMAGE_ASPECT_COLOR_BIT, (uint32_t)c->index, {.color = {{c->rgba[0], c->rgba[1], c->rgba[2], c->rgba[3]}}}};
    vkb_image *im = vkb_image_of(g_rt.color[c->index]);
    const nvn_texdesc *d = im ? &im->d : NULL;
    if (d && (d->format == 0x27 || d->format == 0x28 || d->format == 0x2C || d->format == 0x2D || d->format == 0x2F || d->format == 0x30))
        for (int k = 0; k < 4; k++) a.clearValue.color.uint32[k] = (uint32_t)c->rgba[k];   // integer targets (NVN takes float values)
    VkClearRect r = {clear_rect(), 0, 1};
    if (!r.rect.extent.width || !r.rect.extent.height) return;
    vkb_checkpoint("clear attachment", NULL, NULL);
    vk.vkCmdClearAttachments(vkb_cmd(), 1, &a, 1, &r);
}

static void clear_ds(const p_clear_ds *c) {
    if (!g_rt.depth || !pass_begin((VkExtent2D){0, 0}, 0)) return;
    vkb_image *im = vkb_image_of(g_rt.depth);
    if (!im) return;
    VkImageAspectFlags asp = 0;
    if ((im->aspect & VK_IMAGE_ASPECT_DEPTH_BIT) && c->depth_mask) asp |= VK_IMAGE_ASPECT_DEPTH_BIT;
    if ((im->aspect & VK_IMAGE_ASPECT_STENCIL_BIT) && (c->stencil_mask & 0xFF)) asp |= VK_IMAGE_ASPECT_STENCIL_BIT;
    if (!asp) return;
    if ((asp & VK_IMAGE_ASPECT_STENCIL_BIT) && (c->stencil_mask & 0xFF) != 0xFF) {
        static int said; if (!said++) VLOG("[temporary] stencil clear with write mask %#x: cleared fully", c->stencil_mask);
    }
    VkClearAttachment a = {asp, 0, {.depthStencil = {c->depth, (uint32_t)c->stencil}}};
    VkClearRect r = {clear_rect(), 0, 1};
    if (!r.rect.extent.width || !r.rect.extent.height) return;
    vkb_checkpoint("clear attachment", NULL, NULL);
    vk.vkCmdClearAttachments(vkb_cmd(), 1, &a, 1, &r);
}

// ClearTexture: a region of one texture outside a pass
static void clear_tex(const p_clear_tex *c) {
    pass_end_why(PE_CLEAR_TEX);
    vkb_image *im = vkb_image_of(c->tex);
    if (!im) return;
    if (vkb_rt_log_match(c->tex)) VLOG("[rtlog] clear texture %llu (image %llu), present %llu", (unsigned long long)c->tex->serial, (unsigned long long)im->serial, (unsigned long long)vkb_frame());
    VkCommandBuffer cb = vkb_cmd();
    const view_t *v = c->has_view ? &c->view : NULL;
    uint32_t level = v && v->set_levels ? v->base_level : 0, layer = v && v->set_layers ? v->min_layer : 0;
    uint32_t lw = im->width >> level, lh = im->height >> level;
    if (!lw) lw = 1;
    if (!lh) lh = 1;
    int full = c->r.xoffset == 0 && c->r.yoffset == 0 && (uint32_t)c->r.width >= lw && (uint32_t)c->r.height >= lh;
    if (!full || (c->mask & 0xF) != 0xF) {   // [temporary] partial clears need a pass with a scissor (step 5)
        static int said; if (said++ < 4) VLOG("[temporary] partial ClearTexture %dx%d of %ux%u mask %#x: not replayed yet",
                                              c->r.width, c->r.height, lw, lh, c->mask);
        return;
    }
    vkb_image_use(cb, im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    vkb_image_written(im);
    uint32_t nlayers = c->r.depth > 0 ? (uint32_t)c->r.depth : 1;
    VkImageSubresourceRange range = {im->aspect, level, 1, layer + (uint32_t)c->r.zoffset, nlayers};
    if (im->aspect == VK_IMAGE_ASPECT_COLOR_BIT) {
        VkClearColorValue cv;
        memcpy(&cv, &c->c, sizeof cv);
        vkb_checkpoint("clear texture", NULL, NULL);
        vk.vkCmdClearColorImage(cb, im->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &cv, 1, &range);
    } else {
        VkClearDepthStencilValue dv = {c->c.f[0], c->c.u[1]};
        vkb_checkpoint("clear depth texture", NULL, NULL);
        vk.vkCmdClearDepthStencilImage(cb, im->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &dv, 1, &range);
    }
}

void mtl_tex_release(tex_t *t) { vkb_tex_release(t); }

// ---------------- presentation ----------------

// TOTK_SHOT=<present number>:<file.bmp>: saves that presented frame (development check of the picture).
static VkBuffer g_shot_buf;
static VkDeviceMemory g_shot_mem;
// Whether this present is the screenshot the game asked for: the same test shot_record makes, lifted out so the
// command buffer can be taken from the right pool before it is recorded.
static int shot_at_matches(uint64_t n) {
    static long long at = -1;
    if (at == -1) { const char *e = getenv("TOTK_SHOT"); at = e ? atoll(e) : 0; }
    return at > 0 && (uint64_t)at == n;
}
static VkBuffer shot_record(VkCommandBuffer cb, uint64_t n, VkImage out, uint32_t w, uint32_t h) {
    if (!shot_at_matches(n)) return VK_NULL_HANDLE;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = (VkDeviceSize)w * h * 4,
                             .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    if (!vk_check(vk.vkCreateBuffer(vkc.device, &bi, NULL, &g_shot_buf), "shot buffer")) return VK_NULL_HANDLE;
    VkMemoryRequirements req;
    vk.vkGetBufferMemoryRequirements(vkc.device, g_shot_buf, &req);
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < vkc.memory.memoryTypeCount && type == UINT32_MAX; i++)
        if ((req.memoryTypeBits & (1u << i)) && (vkc.memory.memoryTypes[i].propertyFlags &
            (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)) == (VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT))
            type = i;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type};
    if (type == UINT32_MAX || !vk_check(vk.vkAllocateMemory(vkc.device, &ai, NULL, &g_shot_mem), "shot memory")) return VK_NULL_HANDLE;
    vk.vkBindBufferMemory(vkc.device, g_shot_buf, g_shot_mem, 0);
    VkBufferImageCopy r = {.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, .imageExtent = {w, h, 1}};
    vk.vkCmdCopyImageToBuffer(cb, out, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g_shot_buf, 1, &r);
    return g_shot_buf;
}
static void shot_write(uint64_t fence, uint32_t w, uint32_t h) {
    const char *e = getenv("TOTK_SHOT"), *path = e ? strchr(e, ':') : NULL;
    mtl_wait(fence, UINT64_MAX);
    void *px = NULL;
    if (path && vk.vkMapMemory(vkc.device, g_shot_mem, 0, VK_WHOLE_SIZE, 0, &px) == VK_SUCCESS) {
        FILE *f = fopen(path + 1, "wb");
        if (f) {   // 32-bit BGRA, top-down
            uint32_t size = w * h * 4;
            uint8_t hdr[54] = {'B', 'M'};
            uint32_t v;
            v = 54 + size; memcpy(hdr + 2, &v, 4);
            v = 54; memcpy(hdr + 10, &v, 4);
            v = 40; memcpy(hdr + 14, &v, 4);
            memcpy(hdr + 18, &w, 4);
            int32_t nh = -(int32_t)h; memcpy(hdr + 22, &nh, 4);
            hdr[26] = 1; hdr[28] = 32;
            memcpy(hdr + 34, &size, 4);
            fwrite(hdr, 1, sizeof hdr, f);
            fwrite(px, 1, size, f);
            fclose(f);
            VLOG("frame saved to %s (%ux%u)", path + 1, w, h);
        }
        vk.vkUnmapMemory(vkc.device, g_shot_mem);
    }
    vk.vkDestroyBuffer(vkc.device, g_shot_buf, NULL);
    vk.vkFreeMemory(vkc.device, g_shot_mem, NULL);
    g_shot_buf = VK_NULL_HANDLE;
}
static _Atomic long long g_dump_key_at;   // vkb_dump_request (F9)

// F9 range check (development): the index, vertex, constant and storage ranges the traced draws read (vkb_vcheck_add), compared once the
// GPU is idle between the pool's copy in device memory and game memory. A range that differs where the CPU has not
// written since the copy's update means draws read different data than the game holds (the copy went wrong).
// Also, for the vertex and index ranges: their game memory hashed when the draw was recorded; a range the traced frames
// read with different contents is one the CPU rewrites frame by frame (TOTK skins on the GPU: cloth, L13).
typedef struct { uint64_t addr, len, hash; uint32_t draw; int kind; } vrange_t;
static vrange_t *g_vr;
static int g_nvr, g_capvr;
static pthread_mutex_t g_vr_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t vr_hash(uint64_t addr, uint64_t len) {
    const uint8_t *p = (const uint8_t *)(uintptr_t)addr;
    uint64_t h = 0xcbf29ce484222325ull;
    for (uint64_t i = 0; i + 8 <= len; i += 8) { uint64_t v; memcpy(&v, p + i, 8); h = (h ^ v) * 0x100000001b3ull; }
    return h;
}
void vkb_vcheck_add(uint64_t addr, uint64_t len, uint32_t draw, int kind) {
    uint64_t h = len <= (64u << 20) ? vr_hash(addr, len) : 0;
    pthread_mutex_lock(&g_vr_mu);
    int dup = 0;
    for (int k = g_nvr - 1; k >= 0 && k >= g_nvr - 32 && !dup; k--) dup = g_vr[k].addr == addr && g_vr[k].len == len && g_vr[k].hash == h;
    if (!dup && g_nvr < 60000) {
        if (g_nvr == g_capvr && !(g_vr = realloc(g_vr, sizeof *g_vr * (size_t)(g_capvr = g_capvr ? g_capvr * 2 : 1024)))) die("range check");
        g_vr[g_nvr++] = (vrange_t){addr, len, h, draw, kind};
    }
    pthread_mutex_unlock(&g_vr_mu);
}
static int vr_cmp(const void *a, const void *b) {
    const vrange_t *x = a, *y = b;
    if (x->addr != y->addr) return x->addr < y->addr ? -1 : 1;
    if (x->len != y->len) return x->len < y->len ? -1 : 1;
    return x->draw < y->draw ? -1 : x->draw > y->draw;
}
static void vchange_report(void) {   // g_vr_mu held
    vrange_t *s = malloc(sizeof *s * (size_t)(g_nvr ? g_nvr : 1));
    if (!s) return;
    memcpy(s, g_vr, sizeof *s * (size_t)g_nvr);
    qsort(s, (size_t)g_nvr, sizeof *s, vr_cmp);
    int said = 0;
    for (int i = 0; i < g_nvr;) {
        int j = i, changed = 0;
        while (j < g_nvr && s[j].addr == s[i].addr && s[j].len == s[i].len) { changed |= s[j].hash != s[i].hash; j++; }
        static const char *const kn[] = {"indices", "vertices", "constants", "storage"};
        if (changed && said++ < 400)
            VLOG("[vchange] %s %#llx+%llu: contents differ between the traced draws #%u and #%u (%d reads)", kn[s[i].kind & 3],
                 (unsigned long long)s[i].addr, (unsigned long long)s[i].len, s[i].draw, s[j - 1].draw, j - i);
        i = j;
    }
    VLOG("[vchange] %d ranges read with different contents in the traced frames", said);
    free(s);
}
static pool_ent *pool_find_mut(uintptr_t addr, uint64_t len);
static void vcheck_run(void) {
    enum { CAP = 64u << 20 };
    VkBuffer st = VK_NULL_HANDLE;
    VkDeviceMemory sm = VK_NULL_HANDLE;
    uint8_t *map = NULL;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = CAP, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    if (!vk_check(vk.vkCreateBuffer(vkc.device, &bi, NULL, &st), "range check buffer")) return;
    VkMemoryRequirements req;
    vk.vkGetBufferMemoryRequirements(vkc.device, st, &req);
    uint32_t type = UINT32_MAX, want = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (uint32_t i = 0; i < vkc.memory.memoryTypeCount && type == UINT32_MAX; i++)
        if ((req.memoryTypeBits & (1u << i)) && (vkc.memory.memoryTypes[i].propertyFlags & want) == want) type = i;
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type};
    void *m;
    if (type == UINT32_MAX || !vk_check(vk.vkAllocateMemory(vkc.device, &ai, NULL, &sm), "range check memory")) { vk.vkDestroyBuffer(vkc.device, st, NULL); return; }
    vk.vkBindBufferMemory(vkc.device, st, sm, 0);
    if (!vk_check(vk.vkMapMemory(vkc.device, sm, 0, VK_WHOLE_SIZE, 0, &m), "range check map")) goto out;
    map = m;
    static const char *const kinds[] = {"indices", "vertices", "constants", "storage"};
    pthread_mutex_lock(&g_vr_mu);
    vchange_report();
    int checked = 0, bad = 0, cpu = 0, said = 0;
    for (int k = 0; k < g_nvr;) {   // in batches that fit the staging buffer
        typedef struct { vrange_t r; VkDeviceSize at; uint64_t stamp; } item;
        static item it[4096];
        int n = 0;
        VkDeviceSize used = 0;
        mtl_sub_begin();
        VkCommandBuffer cb = vkb_cmd();
        pool_lock();
        for (; k < g_nvr && n < 4096; k++) {
            const vrange_t *r = &g_vr[k];
            if (used + r->len > CAP) { if (!n) { k++; continue; } break; }   // larger than the buffer: not checked
            pool_ent *p = pool_find_mut((uintptr_t)r->addr, r->len);
            if (!p || !p->sh || !p->filled) continue;   // read from game memory itself: nothing to compare
            VkBufferCopy c = {p->soff + (r->addr - p->base), used, r->len};
            vk.vkCmdCopyBuffer(cb, p->sbuf, st, 1, &c);
            it[n++] = (item){*r, used, p->stamp};
            used += (r->len + 15) & ~15ull;
        }
        pool_unlock();
        mtl_sub_tag("write-watch"); mtl_wait(mtl_sub_commit(), UINT64_MAX);
        for (int i = 0; i < n; i++) {
            const uint8_t *g = (const uint8_t *)(uintptr_t)it[i].r.addr, *c = map + it[i].at;
            uint64_t diff = 0, first = 0;
            for (uint64_t b = 0; b < it[i].r.len; b++) if (g[b] != c[b]) { if (!diff++) first = b; }
            checked++;
            if (!diff) continue;
            nvn_dirty_scan_who(NVN_SCAN_WHO_VCHECK);
            int wrote = nvn_dirty_since(g, it[i].r.len, it[i].stamp);
            if (wrote) { cpu++; continue; }
            bad++;
            if (said++ < 200)
                VLOG("[vcheck] draw #%u %s %#llx+%llu: the copy differs from game memory in %llu bytes (first at +%llu), no CPU write since its update",
                     it[i].r.draw, kinds[it[i].r.kind & 3], (unsigned long long)it[i].r.addr, (unsigned long long)it[i].r.len,
                     (unsigned long long)diff, (unsigned long long)first);
        }
    }
    VLOG("[vcheck] %d ranges of the traced draws compared: %d differ with no CPU write, %d differ where the CPU wrote since", checked, bad, cpu);
    g_nvr = 0;
    pthread_mutex_unlock(&g_vr_mu);
out:
    vk.vkDestroyBuffer(vkc.device, st, NULL);
    vk.vkFreeMemory(vkc.device, sm, NULL);
}
// TOTK_DUMP=<present number>:<dir>: the frame's render targets (development); TOTK_DUMP_EXIT=1 then exits
static void dump_check(uint64_t n) {
    static long long dump_at = -1;
    static const char *dump_dir;
    if (dump_at == -1) { const char *e = getenv("TOTK_DUMP"); dump_at = e ? atoll(e) : 0; dump_dir = e && strchr(e, ':') ? strchr(e, ':') + 1 : NULL; }
    if (dump_at > 0 && n >= (uint64_t)dump_at && dump_dir) {   // present numbers can skip: the first at or after it
        dump_at = -2;
        vkb_tex_dump(dump_dir);
        if (getenv("TOTK_DUMP_EXIT")) { fflush(NULL); _Exit(0); }   // short development runs: done after the dump
    }
    static long long auto_at = -1;   // TOTK_DUMP_KEY_AT=<present>: F9 pressed there (scripted runs)
    if (auto_at == -1) { const char *e = getenv("TOTK_DUMP_KEY_AT"); auto_at = e ? atoll(e) : 0; }
    if (auto_at > 0 && n >= (uint64_t)auto_at) { auto_at = 0; vkb_dump_request(); }
    long long key_at = atomic_load(&g_dump_key_at);   // F9 with TOTK_DUMP_KEY=<dir>: <dir>/f<present>, the game goes on
    if (key_at > 0 && n >= (uint64_t)key_at && atomic_compare_exchange_strong(&g_dump_key_at, &key_at, 0)) {
        char dir[512];
        snprintf(dir, sizeof dir, "%s/f%llu", getenv("TOTK_DUMP_KEY"), (unsigned long long)n);
#ifdef _WIN32
        CreateDirectoryA(getenv("TOTK_DUMP_KEY"), NULL);
        CreateDirectoryA(dir, NULL);
#else
        mkdir(getenv("TOTK_DUMP_KEY"), 0755);
        mkdir(dir, 0755);
#endif
        vkb_tex_dump(dir);
        vcheck_run();
        vkb_tex_vcheck_run();
        VLOG("F9: frame %llu dumped to %s (its draws traced above)", (unsigned long long)n, dir);
    }
}
// TOTK_DUMP_KEY=<dir> (development: catching what a person sees while playing): F9 traces the draws of the next frames
// (TOTK_VK_DRAWTRACE) and dumps the render targets of the frame after them. Those frames are recorded on one thread
// (vkb_mt_on), the rest of the game as usual.
void vkb_dump_request(void) {
    const char *d = getenv("TOTK_DUMP_KEY");
    if (!d || !*d || atomic_load(&g_dump_key_at)) return;
    uint64_t f = vkb_frame();
    vkb_draw_trace_arm(f + 1, getenv("TOTK_DUMP_KEY_DRAWS") ? atoll(getenv("TOTK_DUMP_KEY_DRAWS")) : 6000);   // about two frames on the island
    atomic_store(&g_dump_key_at, (long long)f + 3);
    VLOG("F9: tracing from frame %llu, dump at %llu", (unsigned long long)f + 1, (unsigned long long)f + 3);
}

uint64_t mtl_present(const tex_t *t, double period_s, const int crop[4]) {
    (void)period_s;
    uint64_t n = atomic_fetch_add(&g_ticket, 1) + 1;
    ND_TRACE("ticket\t%" PRIu64 "\t%" PRIu64, n, nd_trace_ns());
    // Replay joins the recording workers before present. Publish cumulative telemetry for the game thread.
    // Each counter is sampled independently, and an asynchronous present may be one or more frames behind.
    uint64_t passes = vkb_cnt_sum(g_n_passes);
    atomic_store_explicit(&g_timing_passes, passes, memory_order_relaxed);
    atomic_store_explicit(&g_timing_draws, vkb_draw_count(), memory_order_relaxed);
    if (g_game_barrier_mode && n % 300 == 0) {
        uint64_t total = 0, covered = vkb_cnt_sum(g_game_barrier_covered);
        static uint64_t previous[GAME_BARRIER_UNKNOWN_MASK + 1];
        for (unsigned mask = 0; mask <= GAME_BARRIER_UNKNOWN_MASK; mask++) {
            uint64_t count = vkb_cnt_sum(g_game_barrier_masks[mask]);
            if (count != previous[mask])
                VLOG("game barrier mask %#x: %llu since last sample", mask, (unsigned long long)(count - previous[mask]));
            total += count;
            previous[mask] = count;
        }
        VLOG("game barriers present %llu: requested %llu, covered %llu, emitted %llu",
             (unsigned long long)n, (unsigned long long)total, (unsigned long long)covered,
             (unsigned long long)(total - (g_game_barrier_mode == GAME_BARRIER_COALESCE ? covered : 0)));
    }
    if (dm_stats() && (n == 1 || n % 300 == 0)) {
        uint64_t sl, sm;
        vkb_shader_stats(&sl, &sm);
        uint64_t dn, dsk;
        vkb_draw_stats(&dn, &dsk);
        VLOG("present %llu: shaders loaded %llu, without translation %llu; draws %llu, skipped %llu", (unsigned long long)n,
             (unsigned long long)sl, (unsigned long long)sm, (unsigned long long)dn, (unsigned long long)dsk);
        static uint64_t pb, pi, pp, pd, pn;
        if (n > pn) {
            double f = (double)(n - pn);
            static uint64_t pparts, pgpu, pwait;
            VLOG("memory pools: %d imported, %.1f MiB", g_npools, (double)g_pool_bytes / 1048576.0);
            {
                static uint64_t pct[32];
                char cl[256]; int cn = 0;
                for (int k = 0; k < 32; k++) if (g_counter_types[k] > pct[k]) { cn += snprintf(cl + cn, sizeof cl - (size_t)cn, " type %d: %.1f", k, (double)(g_counter_types[k] - pct[k]) / f); pct[k] = g_counter_types[k]; }
                if (cn) VLOG("per frame: counter reports by type:%s", cl);
            }
            {
                static uint64_t pc, pb, pn, ph, pd, pw, pp, pr;
                uint64_t c, b, ns, h, d, w, p, r;
                vkb_ucap_stats(&c, &b, &ns, &h, &d, &w, &p, &r);
                VLOG("per frame: uniforms copied at submit %.2f MiB in %.0f submissions (%.2f ms on the game thread), bindings from the copy %.0f, dropped by GPU writes %.1f",
                     (double)(b - pb) / 1048576.0 / f, (double)(c - pc) / f, (double)(ns - pn) / 1e6 / f, (double)(h - ph) / f, (double)(d - pd) / f);
                VLOG("per frame: uniform capture of that %.2f ms walking and sorting %.0f ranges + %.2f ms copying the bytes",
                     (double)(w - pw) / 1e6 / f, (double)(r - pr) / f, (double)(p - pp) / 1e6 / f);
                pc = c; pb = b; pn = ns; ph = h; pd = d;
                pw = w; pp = p; pr = r;
            }
            if (vkb_shadow_on()) {
                static uint64_t pin, pib, pob, pdf, psc, pwp, pwk, pwb, pu0, pu1, pu2;
                VLOG("per frame: pool copies %.1f MiB of device memory; in %.0f copies %.2f MiB, back %.2f MiB, "
                     "left in game memory in a pass %.0f, write watch %.2f ms; pages copied back %.0f, left to CPU writes %.1f, merged by bytes %.1f; pool uses under the write lock %.0f to update + %.0f writes, writes under the read lock %.0f", (double)vkb_shadow_bytes() / 1048576.0,
                     (double)(g_sh_in - pin) / f, (double)(g_sh_in_bytes - pib) / 1048576.0 / f, (double)(g_sh_out_bytes - pob) / 1048576.0 / f,
                     (double)(g_sh_deferred - pdf) / f, (double)(g_sh_scan_ns - psc) / 1e6 / f,
                     (double)(g_wb_pages - pwp) / f, (double)(g_wb_kept_pages - pwk) / f, (double)(g_wb_byte_pages - pwb) / f,
                     (double)(g_pool_use_n[0] - pu0) / f, (double)(g_pool_use_n[1] - pu1) / f, (double)(g_pool_use_n[2] - pu2) / f);
                pu0 = g_pool_use_n[0]; pu1 = g_pool_use_n[1]; pu2 = g_pool_use_n[2];
                pwp = g_wb_pages; pwk = g_wb_kept_pages; pwb = g_wb_byte_pages;
                pin = g_sh_in; pib = g_sh_in_bytes; pob = g_sh_out_bytes; pdf = g_sh_deferred; psc = g_sh_scan_ns;
            }
            memory_log();
            static uint64_t psamp;
            uint64_t nsamp = vkb_samplers_deferred();
            VLOG("per frame: GPU %.1f ms (whole submissions), recording waited %.1f ms for a free command slot, "
                 "samplers given up %.1f",
                 (double)(g_gpu_ns - pgpu) / 1e6 / f, (double)(g_slot_wait_ns - pwait) / 1e6 / f,
                 (double)(nsamp - psamp) / f);
            pgpu = g_gpu_ns; pwait = g_slot_wait_ns;
            psamp = nsamp;
            static uint64_t pl[LK_COUNT], pn[LK_COUNT];
            uint64_t l0 = atomic_load(&vkb_lock_wait_ns[0]), l1 = atomic_load(&vkb_lock_wait_ns[1]), l2 = atomic_load(&vkb_lock_wait_ns[2]);
            static uint64_t plk;
            uint64_t plk_now = vkb_pool_lock_count();
            VLOG("per frame: lock waits (all threads) texture registry %.2f ms / %.0f, images %.2f ms / %.0f, pools %.2f ms / %.0f "
                 "(pool table lookups that really locked: %.0f)",
                 (double)(l0 - pl[0]) / 1e6 / f, (double)(atomic_load(&vkb_lock_waits[0]) - pn[0]) / f,
                 (double)(l1 - pl[1]) / 1e6 / f, (double)(atomic_load(&vkb_lock_waits[1]) - pn[1]) / f,
                 (double)(l2 - pl[2]) / 1e6 / f, (double)(atomic_load(&vkb_lock_waits[2]) - pn[2]) / f,
                 (double)(plk_now - plk) / f);
            plk = plk_now;
            for (int k = 0; k < LK_COUNT; k++) { pl[k] = atomic_load(&vkb_lock_wait_ns[k]); pn[k] = atomic_load(&vkb_lock_waits[k]); }
            static uint64_t ps[PK_COUNT], psn[PK_COUNT];
            VLOG("per frame: new images %.2f ms / %.1f, uploads %.2f ms / %.1f, queue submits %.2f ms / %.1f",
                 (double)(vkb_step_ns[0] - ps[0]) / 1e6 / f, (double)(vkb_step_n[0] - psn[0]) / f, (double)(vkb_step_ns[1] - ps[1]) / 1e6 / f,
                 (double)(vkb_step_n[1] - psn[1]) / f, (double)(vkb_step_ns[2] - ps[2]) / 1e6 / f, (double)(vkb_step_n[2] - psn[2]) / f);
            for (int k = 0; k < PK_COUNT; k++) { ps[k] = vkb_step_ns[k]; psn[k] = vkb_step_n[k]; }
            {   // cb 数分桶归因：每个有提交的桶打一行均值（诊断 vkQueueSubmit2 成本是否随 cb 数增长）
                char buf[256]; int off = 0;
                for (int b = 0; b < 17; b++) {
                    uint64_t n = atomic_exchange_explicit(&g_sub_cb_n[b], 0, memory_order_relaxed);
                    uint64_t ns = atomic_exchange_explicit(&g_sub_cb_ns[b], 0, memory_order_relaxed);
                    if (!n) continue;
                    off += snprintf(buf + off, sizeof buf - off, " cb%d %.2f ms x%llu", b * 1,
                                    (double)ns / n / 1e6, (unsigned long long)n);
                }
                if (off) VLOG("per frame: submit cb buckets:%s", buf);
            }
            {   // ASTC as BC7 (vkb_bc7.c)
                static uint64_t ph, pmi, pe, pi, pens;
                uint64_t h, mi, en, dr, ens; size_t q;
                vkb_bc7_stats(&h, &mi, &en, &dr, &ens, &q);
                uint64_t vkb_bc7_images(void), bi = vkb_bc7_images();
                VLOG("per frame: ASTC as BC7: %.1f images, %.1f surfaces from the cache, %.1f not there, %.1f encoded in the background "
                     "(%.1f ms each), %.1f MiB queued, %llu dropped", (double)(bi - pi) / f, (double)(h - ph) / f, (double)(mi - pmi) / f,
                     (double)(en - pe) / f, en > pe ? (double)(ens - pens) / 1e6 / (double)(en - pe) : 0.0, q / 1048576.0, (unsigned long long)dr);
                ph = h; pmi = mi; pe = en; pi = bi; pens = ens;
            }
            static uint64_t pm, psh, ptb;
            uint64_t im_made, im_shared, im_back;
            vkb_tex_image_stats(&im_made, &im_shared, &im_back);
            VLOG("per frame: images made %.1f, shared with a live texture %.1f, taken back from the side %.1f",
                 (double)(im_made - pm) / f, (double)(im_shared - psh) / f, (double)(im_back - ptb) / f);
            pm = im_made; psh = im_shared; ptb = im_back;
            VLOG("per frame: %.0f draws, %.0f render passes, %.0f barriers (%.0f image layout changes), %.1f extra GPU submissions", (double)(dn - pd) / f,
                 (double)(passes - pp) / f, (double)(vkb_cnt_sum(g_n_barriers) - pb) / f,
                 (double)(vkb_cnt_sum(g_n_img_barriers) - pi) / f, (double)(g_parts - pparts) / f);
            pparts = g_parts;
            if (g_shadow_throttle) {
                static uint64_t pss;
                uint64_t ss = vkb_cnt_sum(g_n_shadowskipped);
                if (ss > pss) VLOG("per frame: shadow passes throttled %.1f (every %d presents)", (double)(ss - pss) / f, g_shadow_throttle);
                pss = ss;
            }
            static const char *const why[PE_COUNT] = {"other", "set targets", "game barrier", "buffer copy", "uniform update", "texture clear",
                "end of submission", "after a storing draw", "snapshot", "sampled targets changed", "texture to prepare", "mirror", "dispatch", "texture copy", "pool copies"};
            static uint64_t prev[PE_COUNT];
            char line[512]; int at = 0;
            for (int k = 0; k < PE_COUNT; k++) {
                uint64_t ended = vkb_cnt_sum(vkb_pass_end_n[k]);
                if (ended > prev[k] && at < (int)sizeof line - 48)
                    at += snprintf(line + at, sizeof line - (size_t)at, " %s %.0f,", why[k], (double)(ended - prev[k]) / f);
                prev[k] = ended;
            }
            if (at) VLOG("passes ended per frame by:%s", line);
            static uint64_t p_skip;
            if (g_updates_skipped > p_skip) {
                VLOG("uniform updates left out: %.0f/frame (%llu total): the frame renders with those uniforms as of"
                     " the submit call", (double)(g_updates_skipped - p_skip) / f, (unsigned long long)g_updates_skipped);
                p_skip = g_updates_skipped;
            }
            static uint64_t pk, pv, pvh, pz;
            uint64_t k, v, vh, z;
            vkb_ucap_keep_stats(&k, &v, &vh, &z);
            if (k > pk) VLOG("per frame: inline uniform updates kept in the copy %.1f (versions built %.1f, reused %.1f), readers of memory not yet written %.2f",
                     (double)(k - pk) / f, (double)(v - pv) / f, (double)(vh - pvh) / f, (double)(z - pz) / f);
            pk = k; pv = v; pvh = vh; pz = z;
        }
        pb = vkb_cnt_sum(g_n_barriers); pi = vkb_cnt_sum(g_n_img_barriers); pp = passes; pd = dn; pn = n;
    }
    vkb_tex_snap_flush();
    vkb_tex_lumlog(t, n);
    vkb_audit_present(n);
    dump_check(n);
    vkb_gprof_report();
    pp_window();
    static int shot_wanted = -1;
    if (shot_wanted < 0) shot_wanted = getenv("TOTK_SHOT") || getenv("TOTK_DUMP");
    vkb_image *im = g_ok == 1 && (vkp_active() || shot_wanted) ? vkb_image_of(t) : NULL;   // headless: only for TOTK_SHOT
    if (!im) {
        vkp_frame();
        ND_TRACE("drop\t%" PRIu64 "\tno-image", n);
        return n;
    }
    VkImage out;
    int slot = vkp_out_acquire(im->width, im->height, &out);
    if (slot < 0) {
        ND_TRACE("drop\t%" PRIu64 "\tno-output-slot", n);
        return n;
    }
    mtl_sub_begin();
    // The screenshot frame records into the slot's own buffer and submits at once; every other frame records into
    // the shot pool's buffer, which rides the next submission instead of the slot pool that mtl_sub_begin resets.
    VkCommandBuffer cb;
    if (shot_at_matches(n)) {
        cb = vkb_cmd();
    } else {
        if (!g_shot_pool) {
            VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                          .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT};
            if (!vk_check(vk.vkCreateCommandPool(vkc.device, &pi, NULL, &g_shot_pool), "shot command pool")) die("shot pool");
        }
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = g_shot_pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        if (!vk_check(vk.vkAllocateCommandBuffers(vkc.device, &ai, &cb), "shot command buffer")) die("shot cb");
        VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                       .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
        if (!vk_check(vk.vkBeginCommandBuffer(cb, &bi), "shot begin")) die("shot begin");
    }
    int lum_sample = vkb_tex_lumbox_active(n);
    VkPipelineStageFlags2 image_reads = VK_PIPELINE_STAGE_2_BLIT_BIT;
    if (lum_sample) image_reads |= VK_PIPELINE_STAGE_2_COPY_BIT;
    vkb_image_use(cb, im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, image_reads, VK_ACCESS_2_TRANSFER_READ_BIT);
    if (lum_sample) vkb_tex_lumbox_record(cb, im, n, t->serial);
    VkImageMemoryBarrier2 b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_NONE,
        .dstStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = out,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    VkDependencyInfo di = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &b};
    vk.vkCmdPipelineBarrier2(cb, &di);
    static int crop_copy = -1;
    if (crop_copy < 0) {
        const char *e = getenv("TOTK_VK_CROP_COPY");
        crop_copy = e && strcmp(e, "1") == 0;
    }
    // The full-size screenshot readback needs valid pixels outside the visible rectangle as well.
    VkRect2D copied = vkp_copy_rect(im->width, im->height, crop_copy && !shot_wanted ? crop : NULL);
    static VkRect2D previous_copy;
    if (lum_sample && (copied.offset.x != previous_copy.offset.x || copied.offset.y != previous_copy.offset.y ||
                       copied.extent.width != previous_copy.extent.width ||
                       copied.extent.height != previous_copy.extent.height)) {
        VLOG("present copy region %d,%d %ux%u of %ux%u", copied.offset.x, copied.offset.y,
             copied.extent.width, copied.extent.height, im->width, im->height);
        previous_copy = copied;
    }
    VkOffset3D lo = {copied.offset.x, copied.offset.y, 0};
    VkOffset3D hi = {lo.x + (int32_t)copied.extent.width, lo.y + (int32_t)copied.extent.height, 1};
    VkImageBlit r = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {lo, hi},
                     {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {lo, hi}};
    vk.vkCmdBlitImage(cb, im->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, out, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r, VK_FILTER_NEAREST);
    b.srcStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT; b.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    b.dstStageMask = VK_PIPELINE_STAGE_2_BLIT_BIT; b.dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT;
    b.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL; b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    vk.vkCmdPipelineBarrier2(cb, &di);
    VkBuffer shot = shot_record(cb, n, out, im->width, im->height);
    if (shot) {   // the screenshot path: a submission of its own, then the blocking write
        mtl_sub_tag("shot"); uint64_t fence = mtl_sub_commit();
        shot_write(fence, im->width, im->height);
        vkp_out_ready(slot, g_timeline, fence, crop, n, lum_sample);
    } else {
        // The picture is already in the output image; the frame's own submission carries the blit. The pending
        // command buffer joins the next submission's tail (mtl_sub_commit), so a frame costs one vkQueueSubmit2
        // instead of two: the second one measured ~14 ms of driver time on the Deck (2026-12-27).
        vk.vkEndCommandBuffer(cb);
        g_shot_cb = cb;
    }
    return n;
}

// A long submission goes to the GPU in parts, split where the render targets change (the pass ends there anyway): the
// GPU starts on the first part while the rest is recorded. One part per NVN submission made the GPU wait for the whole
// recording: on the Great Sky Island ~20 ms of recording then ~26 ms of GPU time, one after the other (2026-10-24; as
// SavageWind found for BotW). Events and counters recorded in a part are signalled when that part completes.
// TOTK_VK_SPLIT=<draws> (default 0: one part per submission). Measured on the Great Sky Island without frame pacing: 45.6 ms
// a frame with one part, 49.4 ms with parts of 1000 draws (2026-10-24); with pool copies (GPU 12 ms, recording ~30 ms) 36.9 ms
// with parts of 1500 draws against 36-41 ms with one: no gain - off.
static uint64_t g_part_draws;   // vkb_draw_count() when the current part began
static void split_if_due(void) {
    static long long every = -1;
    if (every < 0) { const char *e = getenv("TOTK_VK_SPLIT"); every = e ? atoll(e) : 0; }
    if (g_ok != 1 || every <= 0 || g_cur < 0) return;
    uint64_t n = vkb_draw_count();
    if (n < g_part_draws) g_part_draws = n;
    if (n - g_part_draws < (uint64_t)every) return;
    mtl_sub_tag("split"); mtl_sub_commit();
    mtl_sub_begin();
    g_part_draws = n;
    g_parts++;
}

static __thread int g_render_off;   // SetRenderEnable(false), or a conditional that evaluated to disabled
int vkb_render_suppressed(void) { return g_render_off; }

static const uint8_t *const *g_rest;
static int g_nrest;
void mtl_exec_rest(const uint64_t *h, int n) { g_rest = (const uint8_t *const *)h; g_nrest = n; }
void mtl_sub_index(const uint64_t *h, int n) { (void)h; (void)n; }

// The commands of a handle, in one of three ways: one thread replaying everything (EX_ONE), the walk of a submission
// before threads record it (EX_WALK: state, events and counters, conditionals, captured uniforms voided; cuts chunks),
// and a chunk on a recording thread (EX_CHUNK: up to the chunk's end, without events and counters). The position
// (t_seq) advances by one per command read, the same in all three.
enum { EX_ONE, EX_WALK, EX_CHUNK };
typedef struct mt_chunk mt_chunk;
static int walk_op(const uint8_t *p, int hidx);   // EX_WALK: a command at depth 0 (may cut a chunk before it)
static int exec_ops(const uint8_t *p, int depth, int mode, int hidx, const mt_chunk *c);
void mtl_exec(const uint8_t *p) {
    if (trace_left()) VLOG("[trace] command handle %p (submission %llu, present %llu)", (const void *)p, (unsigned long long)(g_fence + 1),
                           (unsigned long long)vkb_frame());
    exec_ops(p, 0, EX_ONE, 0, NULL);
}
static int chunk_end_at(const mt_chunk *c, int hidx, const uint8_t *p);
static void walk_command(uint32_t op, const uint8_t *a);
static int mt_condition_next(const mt_chunk *c);
static int exec_ops(const uint8_t *p, int depth, int mode, int hidx, const mt_chunk *c) {   // 1: stopped at the chunk's end
    int barrier_covers = 0;
    for (;;) {
        op_hdr h;
        memcpy(&h, p, sizeof h);
        if (h.size < 8 || (h.size & 7) || h.op >= OP_COUNT_) die("corrupt command record at %p: op %u size %u", (const void *)p, h.op, h.size);
        if (mode == EX_CHUNK && !depth && chunk_end_at(c, hidx, p)) return 1;
        if (mode == EX_WALK && !depth) walk_op(p, hidx);
        t_seq++;
        const uint8_t *a = p + 8;
        if (mode != EX_CHUNK) g_op_count[h.op]++;
        if (mode == EX_WALK) {
            if (h.op == OP_END) return 0;
            if (h.op == OP_JUMP) { const uint8_t *t; memcpy(&t, a, 8); p = t; continue; }
            if (h.op == OP_CALL) { const uint8_t *t; memcpy(&t, a, 8); exec_ops(t, depth + 1, mode, hidx, c); }
            else walk_command(h.op, a);
            p += h.size;
            continue;
        }
        // Each replay invocation starts without a prior barrier. Only CPU-only commands can carry coverage
        // forward. A call can emit GPU work, and target changes can submit the current command buffer.
        int keep_coverage = 0;
        switch (h.op) {
        case OP_END: return 0;
        case OP_BEGIN: break;
        case OP_JUMP: { const uint8_t *t; memcpy(&t, a, 8); p = t; barrier_covers = 0; continue; }
        case OP_CALL: { const uint8_t *t; memcpy(&t, a, 8); exec_ops(t, depth + 1, mode, hidx, c); break; }
        case OP_SIGNAL_EVENT: {   // a chunk: the walk posted it
            if (mode == EX_CHUNK) break;
            volatile uint32_t *val; uint32_t m, v;
            memcpy(&val, a, 8); memcpy(&m, a + 8, 4); memcpy(&v, a + 12, 4);
            mtl_sub_event(val, m, v);
            break;
        }
        case OP_REPORT_COUNTER: { if (mode == EX_CHUNK) break; uint64_t t, ad; memcpy(&t, a, 8); memcpy(&ad, a + 8, 8); mtl_sub_counter(ad, (uint32_t)t); break; }
        case OP_RESET_COUNTER: break;
        case OP_COPY_B2B: {
            uint64_t s, d, n;
            memcpy(&s, a, 8); memcpy(&d, a + 8, 8); memcpy(&n, a + 16, 8);
            vkb_tex_b2b_log(s, d, n);
            mtl_sub_copy(s, d, n);
            break;
        }
        case OP_SET_RT: pass_end_why(PE_SET_RT); if (mode == EX_ONE) split_if_due(); memcpy(&g_rt, a, sizeof g_rt); trace_rt(); break;
        case OP_CLEAR_COLOR: if (g_render_off) vkb_cnt_add(g_cond_skipped, 1); else if (g_ok == 1) clear_color((const p_clear_color *)a); break;
        case OP_CLEAR_DS: if (g_render_off) vkb_cnt_add(g_cond_skipped, 1); else if (g_ok == 1) clear_ds((const p_clear_ds *)a); break;
        case OP_CLEAR_TEX: if (g_ok == 1) clear_tex((const p_clear_tex *)a); break;
        case OP_COPY_STRIDE: vkb_copy_stride(((const p_copy_stride *)a)->stride); keep_coverage = 1; break;
        case OP_COPY_B2T: if (g_ok == 1) vkb_copy_buf_tex((const p_copy_b2t *)a, 1); break;
        case OP_COPY_T2B: if (g_ok == 1) vkb_copy_buf_tex((const p_copy_b2t *)a, 0); break;
        case OP_COPY_T2T: if (g_ok == 1) vkb_copy_tex_tex((const p_copy_t2t *)a); break;
        case OP_BIND_PROGRAM: case OP_BIND_STATE: case OP_VIEWPORTS: case OP_SCISSOR: case OP_DEPTH_RANGE: case OP_STENCIL:
        case OP_POLY_OFFSET: case OP_BLEND_COLOR: case OP_BIND_VATTR: case OP_BIND_VSTREAM: case OP_BIND_VBUF: case OP_BIND_UBO:
        case OP_BIND_SSBO: case OP_BIND_TEX: case OP_BIND_IMG: case OP_DEPTH_CLAMP: case OP_RASTER_DISCARD: case OP_PRIM_RESTART:
            vkb_state(h.op, a);
            keep_coverage = 1;
            break;
        case OP_DRAW: case OP_DRAW_IDX:
            if (g_render_off || g_shadow_off) { vkb_cnt_add(g_cond_skipped, 1); rt_log(1); break; }
            if (g_ok == 1) vkb_draw(a, h.op == OP_DRAW_IDX);
            break;
        case OP_DISPATCH: if (g_ok == 1) vkb_dispatch(a); break;
        case OP_BARRIER:
            if (g_ok == 1) {
                pass_end_why(PE_BARRIER);
                uint32_t mask;
                memcpy(&mask, a, sizeof mask);
                if (g_game_barrier_mode) {
                    vkb_cnt_add(g_game_barrier_masks[mask < GAME_BARRIER_UNKNOWN_MASK ? mask : GAME_BARRIER_UNKNOWN_MASK], 1);
                    if (barrier_covers) vkb_cnt_add(g_game_barrier_covered, 1);
                }
                // Today every guest mask uses the same global Vulkan barrier. Two such barriers with no device
                // commands between them cover the same earlier writes and later accesses.
                if (g_game_barrier_mode != GAME_BARRIER_COALESCE || !barrier_covers) {
                    if (g_barrier_narrow) narrow_barrier(vkb_cmd(), mask);
                    else full_barrier(vkb_cmd());
                }
                barrier_covers = 1;
                keep_coverage = 1;
            }
            break;
        case OP_SET_TEX_POOL: case OP_SET_SAMP_POOL: case OP_BIND_SAMP: keep_coverage = 1; break;
        // rendering enable / conditional rendering: draws and clears are skipped while off (dispatches are not)
        case OP_RENDER_ENABLE: g_render_off = !((const p_flag *)a)->value; break;
        case OP_RENDER_COND:
            g_render_off = mode == EX_CHUNK ? mt_condition_next(c) : !cond_eval((const p_render_cond *)a);
            break;
        case OP_UPDATE_UB: { uint64_t d, n; memcpy(&d, a, 8); memcpy(&n, a + 8, 8); update_buffer(d, n, a + 16); break; }
        default:
            vkb_audit(A_OP_NOT_REPLAYED, NULL);
            if (!g_op_said[h.op]++) VLOG("command %u not replayed yet (steps 2-5 of milestone 3.3)", h.op);
            break;
        }
        if (!keep_coverage) barrier_covers = 0;
        p += h.size;
    }
}

// Threads recording (vkb_mt_submit): the submission's command buffers after the slot's own, the last one for the work at
// its end (copies back, the GPU end time).
enum { MT_MAXCH = 96 };
static VkCommandBuffer g_mt_list[2 * MT_MAXCH + 2];
static int g_mt_nlist;
static VkCommandBuffer wp_get(int slot, int w);

static void pc_emit_upload(VkCommandBuffer cb, const pool_ent *p, const pc_ordered_upload *upload,
                           VkBufferCopy *ranges, uint32_t count) {
    VkBuffer staging;
    VkDeviceSize offset;
    void *mapped = vkb_ring_alloc(upload->size, 4, &staging, &offset);
    memcpy(mapped, upload->data, upload->size);
    for (uint32_t i = 0; i < count; i++) ranges[i].srcOffset += offset;
    VkBufferMemoryBarrier2 barrier = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = p->buf, .offset = upload->address - p->base, .size = upload->size};
    const VkDependencyInfo deps = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .bufferMemoryBarrierCount = 1, .pBufferMemoryBarriers = &barrier};
    vk.vkCmdPipelineBarrier2(cb, &deps);
    vk.vkCmdCopyBuffer(cb, staging, p->buf, count, ranges);
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT;
    barrier.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT;
    vk.vkCmdPipelineBarrier2(cb, &deps);
}

// The pool table stays locked from pc_sync_locked through recording so the backing buffer cannot change.
static VkCommandBuffer pc_record_ordered_uploads(uint64_t fence) {
    VkCommandBuffer cb = VK_NULL_HANDLE;
    for (int k = 0; k < g_npools; k++) {
        const pool_ent *p = &g_pools[k];
        if (p->pc_sub != fence) continue;
        for (pc_ordered_upload *upload = p->uploads; upload; upload = upload->next) {
            if (!upload->dirty) continue;
            VkBufferCopy ranges[PC_ORDERED_BYTES / 2];
            uint32_t count = 0;
            for (uint32_t i = 0; i < upload->size;) {
                if (!upload->present[i]) { i++; continue; }
                const uint32_t start = i++;
                while (i < upload->size && upload->present[i]) i++;
                ranges[count++] = (VkBufferCopy){start, upload->address - p->base + start, i - start};
            }
            if (!cb) cb = wp_get(g_cur, VKB_MAXREC);
            pc_emit_upload(cb, p, upload, ranges, count);
            static int c16_reported;
            if (upload->c16 && !c16_reported) {
                VLOG("C16 queue-ordered uploads active");
                c16_reported = 1;
            }
            memset(upload->present, 0, upload->size);
            upload->dirty = 0;
        }
    }
    if (cb) {
        if (!vk_check(vk.vkEndCommandBuffer(cb), "end ordered pool upload"))
            die("pool upload command buffer failed");
        static int reported;
        if (!reported) {
            VLOG("ordered exposure buffer uploads active");
            reported = 1;
        }
    }
    return cb;
}

uint64_t mtl_sub_commit(void) {
    uint64_t fence = ++g_fence;
    // One-off attribution: when TOTK_VK_SUBTAG is set, log which call site submitted this frame's work so the
    // per-frame submit count can be tied to a source (the second vkQueueSubmit2 of a frame is the P0 target).
    static int subtag = -1;
    if (subtag < 0) { const char *e = getenv("TOTK_VK_SUBTAG"); subtag = e && *e ? 1 : 0; }
    if (subtag) VLOG("sub commit #%llu from %s", (unsigned long long)fence, g_sub_tag ? g_sub_tag : "?");
    g_sub_tag = NULL;
    post_op *ops = NULL;
    if (g_npost) {
        ops = malloc((size_t)g_npost * sizeof *ops);
        if (!ops) die("post ops");
        memcpy(ops, g_post, (size_t)g_npost * sizeof *ops);
    }
    int n = g_npost;
    g_npost = 0;
    if (g_ok != 1) { run_posts(ops, n); free(ops); complete(fence); return fence; }
    pass_end_why(PE_SUBMIT);
    sub_long_check(fence);
    uint64_t t_m0 = runtime_now_ns();   // 提交线程从 mtl_sub_commit 入口起的墙钟（@sub_pre_ms 用）
    VkCommandBuffer last = g_mt_nlist ? g_mt_list[g_mt_nlist - 1] : g_slots[g_cur].cb;
    vkb_mirrors_submit(last);   // written ranges back to game memory before the fence
    vkb_submit_step_add(SUB_MIRROR, t_m0);
    uint64_t t_m1 = runtime_now_ns();
    shadow_writeback(last);
    vkb_submit_step_add(SUB_SHADOW, t_m1);
    uint64_t t_m2 = runtime_now_ns();
    dead_tag(fence);
    gpu_time_end(g_cur, last);
    cmd_slot *s = &g_slots[g_cur];
    s->fence = fence;
    vk.vkEndCommandBuffer(s->cb);
    if (g_mt_nlist) vk.vkEndCommandBuffer(last);
    VkCommandBufferSubmitInfo cbi[2 * MT_MAXCH + 4];
    uint64_t ts0 = runtime_now_ns();
    vkb_submit_step_add(SUB_ENDCB, t_m2);   // 含 dead_tag / gpu_time_end / EndCB / cbi 组装
    VkCommandBuffer upload_cb = VK_NULL_HANDLE;
    if (vkb_pool_copies()) {
        pool_lock();
        pc_sync_locked(fence);
        upload_cb = pc_record_ordered_uploads(fence);
        pool_unlock();
    }
    vkb_submit_step_add(SUB_POOLSYNC, ts0);
    int ncbi = 0;
    if (upload_cb)
        cbi[ncbi++] = (VkCommandBufferSubmitInfo){VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = upload_cb};
    VkCommandBuffer shot_cb = VK_NULL_HANDLE;
    if (g_shot_cb) {   // the previous frame's output blit: after this frame's work, same queue, same signal
        shot_cb = g_shot_cb;
        cbi[ncbi++] = (VkCommandBufferSubmitInfo){VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = shot_cb};
        g_shot_cb = VK_NULL_HANDLE;
    }
    cbi[ncbi++] = (VkCommandBufferSubmitInfo){VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = s->cb};
    for (int i = 0; i < g_mt_nlist; i++)
        cbi[ncbi++] = (VkCommandBufferSubmitInfo){VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = g_mt_list[i]};
    VkSemaphoreSubmitInfo sig = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = g_timeline, .value = fence,
                                 .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    VkSubmitInfo2 si = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .commandBufferInfoCount = (uint32_t)ncbi, .pCommandBufferInfos = cbi,
                        .signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &sig};
    VkResult r = tracked_queue_submit(1, &si);
    vkb_step_add(PK_SUBMIT, ts0);
    if (shot_cb) vk.vkFreeCommandBuffers(vkc.device, g_shot_pool, 1, &shot_cb);   // queued: the pool may reclaim it
    vkb_submit_step_add(SUB_PRE, t_m0);   // 前置工作合计（镜像+影子+EndCB+池同步），与分段自洽
    if (r != VK_SUCCESS) { vk_check(r, "vkQueueSubmit2"); die("GPU submission failed"); }
    job *j = malloc(sizeof *j);
    if (!j) die("retire job");
    // frame: the one being presented while this was recorded (g_wb_ranges: in the slot's copy back memory)
    *j = (job){fence, ops, n, g_cur, g_wb_ranges, g_wb_nranges, NULL, (struct wb_snap_s *)g_wb_snaps, g_wb_nsnaps,
               atomic_load_explicit(&g_record_frame, memory_order_relaxed)};
    g_wb_ranges = NULL; g_wb_snaps = NULL; g_wb_nsnaps = 0;
    totk_tl(TL_COMMIT, fence, 1);
    pthread_mutex_lock(&g_mu);
    *g_jobs_tail = j;
    g_jobs_tail = &j->next;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
    g_cur = -1;
    static uint64_t said_at;
    if (fence == 1 || fence >= said_at + 3000) {
        said_at = fence;
        VLOG("submission %llu: commands so far draw %llu, indexed %llu, dispatch %llu, clear %llu, set targets %llu, "
             "render enable %llu, conditional render %llu (draws and clears skipped %llu, conditionals unknown %llu)",
             (unsigned long long)fence, (unsigned long long)g_op_count[OP_DRAW], (unsigned long long)g_op_count[OP_DRAW_IDX],
             (unsigned long long)g_op_count[OP_DISPATCH], (unsigned long long)g_op_count[OP_CLEAR_COLOR],
             (unsigned long long)g_op_count[OP_SET_RT], (unsigned long long)g_op_count[OP_RENDER_ENABLE],
             (unsigned long long)g_op_count[OP_RENDER_COND], (unsigned long long)vkb_cnt_sum(g_cond_skipped), (unsigned long long)g_cond_unknown);
    }
    return fence;
}

// ---------------- several recording threads (vkb.h, "vkb_mt.c") ----------------
// One submission of the Great Sky Island is one handle of 5000-7000 draws; recording it took ~25 ms of one thread
// (2026-10-24), the most of the 33 ms frame. Here the translation thread walks it once in order (exec_ops EX_WALK:
// render state, events and counters, conditional rendering, the GPU writes that void captured uniforms) and cuts it into
// chunks of about MT_DRAWS draws at render target changes, each with the state at its start. Recording threads take the
// chunks as they are cut (the translation thread too, after the walk) and record each into a command buffer of their
// own, with their own caches, upload ring and descriptor memory. Work that has to come before every chunk goes into the
// prologue (texture uploads and pool copies: the CPU wrote those bytes before the submission). Images: each chunk keeps
// the layout every image is first needed in and the one it is left in (vkb_trk); a small command buffer before each
// chunk waits for all earlier work and moves its images there. The submission is then one vkQueueSubmit2 of: the slot's
// command buffer (GPU start time, captured uniforms, the move into the prologue's layouts), the prologue, and for each
// chunk its move and itself, then the end (copies back).
// [temporary] Mirrors of written storage buffers are not made (one thread only); TOTK_VK_RECORD_THREADS=1 records as before.
// A pass longer than MT_SPLIT draws (the Great Sky Island's G-buffer pass: ~2100 draws, one chunk of 12 of the
// submission's 14 ms while the other threads waited) is cut inside: the chunk ends its pass and the next one begins it
// again with LOAD (every pass loads its targets), after the barrier between chunks. Depth-only passes (the shadow maps,
// ~1100 draws) are not cut: with them cut the sun's shadows went missing in one autotest of two (2026-10-27, not
// understood yet). A pass without colour targets but with a depth target (a storage-write pass: no targets to load) is
// cut at the same threshold when TOTK_VK_SPLIT_NOCOLOR=1, so its long chunks come apart too; the depth-only case above
// stays uncut until the 2026-10-27 shadow loss is understood.
enum { MT_DRAWS = 400, MT_SPLIT = 500 };
static int g_mt_split_nocolor;   // TOTK_VK_SPLIT_NOCOLOR: also cut segments without colour targets (not depth-only)
struct mt_chunk {
    int h0, h1; const uint8_t *p0, *p1;   // its first command, and the one after its last (h1 == the handle count: the end)
    uint64_t seq;                         // the position before its first command
    void *state; p_set_rt rt; int render_off; int64_t stride;   // the state it starts in
    uint8_t *conditions;
    size_t condition_count, condition_capacity;
    VkCommandBuffer cb;
    vkb_trk trk;
    uint64_t draws, ns;                   // the log line: its draws and dispatches, its recording time
};
static mt_chunk g_ch[MT_MAXCH];
static int g_nch;
static __thread size_t t_condition_next;
static const uint64_t *g_mt_h;
static int g_mt_n, g_mt_threads;
static pthread_mutex_t g_mt_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_mt_cv = PTHREAD_COND_INITIALIZER, g_mt_done_cv = PTHREAD_COND_INITIALIZER;
static int g_mt_avail, g_mt_next, g_mt_done;   // chunks cut / taken / recorded
static uint64_t g_mt_draws;                    // draws in the chunk being cut
static void *g_walk_state;                     // where the walk ended: the next one starts there
static p_set_rt g_walk_rt;
static int g_walk_off, g_walk_have;
static int64_t g_walk_stride;
// the prologue: any recording thread, one at a time
static pthread_mutex_t g_pro_mu = PTHREAD_MUTEX_INITIALIZER;
static VkCommandBuffer g_pro_cb;
static vkb_trk g_pro_trk;
static __thread VkCommandBuffer t_pro_cb;
static __thread vkb_trk *t_pro_trk;
static __thread int t_pro_depth;
// command buffers per slot and recording thread; [VKB_MAXREC]: the prologue's, the moves' and the end's
typedef struct { VkCommandPool pool; VkCommandBuffer *cb; int n, used; } wpool_t;
static wpool_t g_wp[SLOTS][VKB_MAXREC + 1];

int vkb_mt_on(void) {
    static int n = -1;
    if (n < 0) {
#ifdef _WIN32
        SYSTEM_INFO si;
        GetSystemInfo(&si);
        int cpus = (int)si.dwNumberOfProcessors;
#else
        long available_cpus = sysconf(_SC_NPROCESSORS_ONLN);
        int cpus = available_cpus > 0 ? (int)available_cpus : 1;
#endif
        const char *e = getenv("TOTK_VK_RECORD_THREADS");
        n = e && *e ? atoi(e) : cpus >= 8 ? 4 : cpus >= 4 ? 2 : 1;
        if (n > VKB_MAXREC) n = VKB_MAXREC;
        if (n < 1) n = 1;
        const char *sn = getenv("TOTK_VK_SPLIT_NOCOLOR");
        g_mt_split_nocolor = sn && *sn && strcmp(sn, "0") != 0;
        const char *bn = getenv("TOTK_VK_BARRIER_NARROW");
        g_barrier_narrow = bn && *bn && strcmp(bn, "0") != 0;
        // The pass profile keeps its timestamps per thread (pp_begin) and measures the frame as the game plays it; the
        // others follow the recording in order. Measured on the Deck: with the profile in this list every case ran at
        // 19.5 FPS and 45 ms of CPU submit against 31 FPS and 22 ms without it, so the profile of the passes was taken
        // in a run the CPU held back - which is what it was meant to explain.
        static const char *const diag[] = {"TOTK_VK_DRAWTRACE", "TOTK_VK_TRACE", "TOTK_SNAP", "TOTK_GPU_PROF",
                                           "TOTK_VK_CHECKPOINTS", "TOTK_AUDIT", "TOTK_VK_SPLIT", "TOTK_VK_STORES_LOG", "TOTK_WATCH"};
        const char *why = NULL;   // development tools that follow the recording in order: one thread
        for (unsigned i = 0; i < sizeof diag / sizeof *diag; i++) if (getenv(diag[i])) why = diag[i];
        if (n > 1 && why) n = 1;
        if (n > 1 && g_ok != 1) n = 1;
        g_mt_threads = n;
        VLOG("recording threads: %d%s%s", n, why ? " (one: " : "", why ? why : "");
        if (why) VLOG("  (one thread while %s is set)", why);
    }
    return n > 1 && !atomic_load(&g_dump_key_at);   // F9 (TOTK_DUMP_KEY): its traced frames on one thread, in order
}

static VkCommandBuffer wp_get(int slot, int w) {   // a command buffer of that thread's pool for the slot, begun
    wpool_t *p = &g_wp[slot][w];
    if (!p->pool) {
        VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, .flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT,
                                      .queueFamilyIndex = vkc.family};
        if (!vk_check(vk.vkCreateCommandPool(vkc.device, &pi, NULL, &p->pool), "recording command pool")) die("command pool");
    }
    if (p->used == p->n) {
        int add = 16;
        if (!(p->cb = realloc(p->cb, sizeof *p->cb * (size_t)(p->n + add)))) die("command buffers");
        VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = p->pool,
                                          .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = (uint32_t)add};
        if (!vk_check(vk.vkAllocateCommandBuffers(vkc.device, &ai, p->cb + p->n), "command buffers")) die("command buffers");
        p->n += add;
    }
    VkCommandBuffer cb = p->cb[p->used++];
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vk.vkBeginCommandBuffer(cb, &bi);
    return cb;
}
void vkb_mt_slot_reset(int slot) {   // the slot's previous submission has completed (no thread is recording)
    for (int w = 0; w <= VKB_MAXREC; w++)
        if (g_wp[slot][w].used) { vk.vkResetCommandPool(vkc.device, g_wp[slot][w].pool, 0); g_wp[slot][w].used = 0; }
}

void vkb_pro_begin(void) {
    if (!t_recording || t_pro_depth++) return;
    pthread_mutex_lock(&g_pro_mu);
    t_pro_cb = t_cb; t_pro_trk = vkb_trk_get();
    t_cb = g_pro_cb;
    vkb_trk_set(&g_pro_trk);
}
void vkb_pro_end(void) {
    if (!t_recording || --t_pro_depth) return;
    t_cb = t_pro_cb;
    vkb_trk_set(t_pro_trk);
    pthread_mutex_unlock(&g_pro_mu);
}

// Save decisions by execution occurrence. A submission may replay a single
// handle more than once, with counter reports changing its answer between uses.
static void mt_condition_walk(const p_render_cond *command) {
    mt_chunk *c = &g_ch[g_nch];
    if (c->condition_count == c->condition_capacity) {
        if (c->condition_capacity > SIZE_MAX / 2) die("too many rendering conditions");
        const size_t capacity = c->condition_capacity ? 2 * c->condition_capacity : 16;
        uint8_t *conditions = realloc(c->conditions, capacity);
        if (!conditions) die("rendering conditions");
        c->conditions = conditions;
        c->condition_capacity = capacity;
    }
    g_render_off = !cond_eval(command);
    c->conditions[c->condition_count++] = (uint8_t)g_render_off;
}

static int mt_condition_next(const mt_chunk *c) {
    if (t_condition_next == c->condition_count) die("missing recorded rendering condition");
    return c->conditions[t_condition_next++];
}

static int chunk_end_at(const mt_chunk *c, int hidx, const uint8_t *p) { return hidx == c->h1 && p == c->p1; }
static vkb_cnt g_mt_rec_ns;   // chunk recording time, all threads (the log line)
static void mt_record(mt_chunk *c) {
    uint64_t t0 = runtime_now_ns();
    // Every thread that records part of this submission shares its one write-watch look per pool (nvn_dirty_win.c);
    // without this a worker re-scanned the pools the walk or another worker had already read (4.59 ms a frame on the
    // Deck, 2026-11-24).
    int epoch_saved = nvn_dirty_epoch_join();
    c->cb = wp_get(g_cur, t_worker);
    t_cb = c->cb;
    t_recording = 1;
    vkb_trk_reset(&c->trk);
    vkb_trk_set(&c->trk);
    vkb_rec_begin();
    vkb_state_load(c->state);
    g_rt = c->rt;
    g_render_off = c->render_off;
    vkb_copy_stride(c->stride);
    g_in_pass = 0;
    vkb_stores_take();
    t_seq = c->seq;
    t_condition_next = 0;
    for (int i = c->h0; i < g_mt_n; i++) {
        const uint8_t *p = i == c->h0 ? c->p0 : (const uint8_t *)(uintptr_t)g_mt_h[i];
        if (chunk_end_at(c, i, p) || exec_ops(p, 0, EX_CHUNK, i, c)) break;
    }
    if (t_condition_next != c->condition_count) die("unused recorded rendering condition");
    pass_end_why(PE_SUBMIT);
    vk.vkEndCommandBuffer(c->cb);
    vkb_trk_set(NULL);
    t_recording = 0;
    t_cb = VK_NULL_HANDLE;
    c->ns = runtime_now_ns() - t0;
    vkb_cnt_add(g_mt_rec_ns, c->ns);
    nvn_dirty_epoch_leave(epoch_saved);
}
static int mt_take(void) {   // the next chunk cut and not taken, or -1
    pthread_mutex_lock(&g_mt_mu);
    int k = g_mt_next < g_mt_avail ? g_mt_next++ : -1;
    pthread_mutex_unlock(&g_mt_mu);
    return k;
}
static void mt_recorded(void) {
    pthread_mutex_lock(&g_mt_mu);
    g_mt_done++;
    pthread_cond_broadcast(&g_mt_done_cv);
    pthread_mutex_unlock(&g_mt_mu);
}
static void *mt_thread(void *arg) {
    t_worker = (int)(intptr_t)arg;
    char name[32];
    snprintf(name, sizeof name, "totk-record-%d", t_worker);
    pthread_setname_np(name);
    { void plat_thread_boost(void); plat_thread_boost(); }   // the frame waits for these, as for the translation thread
    for (;;) {
        pthread_mutex_lock(&g_mt_mu);
        while (g_mt_next >= g_mt_avail) pthread_cond_wait(&g_mt_cv, &g_mt_mu);
        int k = g_mt_next++;
        pthread_mutex_unlock(&g_mt_mu);
        mt_record(&g_ch[k]);
        mt_recorded();
    }
    return NULL;
}

// ---- the walk
static void chunk_open(int hidx, const uint8_t *p) {   // a chunk starts at p, in the state the walk is in now
    mt_chunk *c = &g_ch[g_nch];
    c->h0 = hidx; c->p0 = p; c->seq = t_seq;
    if (!c->state && !(c->state = malloc(vkb_state_size()))) die("chunk state");
    vkb_state_save(c->state);
    c->rt = g_rt;
    c->render_off = g_render_off;
    c->stride = vkb_copy_stride_get();
    c->condition_count = 0;
    g_mt_draws = 0;
}
static void chunk_close(int hidx, const uint8_t *p) {   // the open chunk ends before p: recording threads may take it
    mt_chunk *c = &g_ch[g_nch];
    c->h1 = hidx; c->p1 = p;
    c->draws = g_mt_draws;
    pthread_mutex_lock(&g_mt_mu);
    g_mt_avail = ++g_nch;
    pthread_cond_broadcast(&g_mt_cv);
    pthread_mutex_unlock(&g_mt_mu);
}
static int walk_op(const uint8_t *p, int hidx) {   // before a command at depth 0: a new chunk at a render target change
    op_hdr h;
    memcpy(&h, p, sizeof h);
    int nocolor = g_mt_split_nocolor && (g_rt.n <= 0 || (g_rt.n < 0 && g_rt.depth));
    int split = (h.op == OP_DRAW || h.op == OP_DRAW_IDX) && g_mt_draws >= MT_SPLIT && (g_rt.n > 0 || nocolor);   // inside a pass, with colour targets or a non-depth-only segment
    if (((h.op == OP_SET_RT && g_mt_draws >= MT_DRAWS) || split) && g_nch < MT_MAXCH - 1) {
        chunk_close(hidx, p);
        chunk_open(hidx, p);
    }
    return 0;
}
static void walk_command(uint32_t op, const uint8_t *a) {
    switch (op) {
    case OP_SIGNAL_EVENT: {
        volatile uint32_t *val; uint32_t m, v;
        memcpy(&val, a, 8); memcpy(&m, a + 8, 4); memcpy(&v, a + 12, 4);
        mtl_sub_event(val, m, v);
        break;
    }
    case OP_REPORT_COUNTER: { uint64_t t, ad; memcpy(&t, a, 8); memcpy(&ad, a + 8, 8); mtl_sub_counter(ad, (uint32_t)t); break; }
    case OP_COPY_B2B: { uint64_t d, n; memcpy(&d, a + 8, 8); memcpy(&n, a + 16, 8); if (n) vkb_ucap_drop(d, n); break; }   // GPU writes
    case OP_UPDATE_UB: { uint64_t d, n; memcpy(&d, a, 8); memcpy(&n, a + 8, 8); if (n) vkb_ucap_update(d, n, a + 16); break; }
    case OP_COPY_T2B: { uint64_t ad, len; if (vkb_copy_t2b_range((const p_copy_b2t *)a, &ad, &len)) vkb_ucap_drop(ad, len); break; }
    case OP_COPY_STRIDE: vkb_copy_stride(((const p_copy_stride *)a)->stride); break;
    case OP_SET_RT: memcpy(&g_rt, a, sizeof g_rt); break;
    case OP_BIND_PROGRAM: case OP_BIND_STATE: case OP_VIEWPORTS: case OP_SCISSOR: case OP_DEPTH_RANGE: case OP_STENCIL:
    case OP_POLY_OFFSET: case OP_BLEND_COLOR: case OP_BIND_VATTR: case OP_BIND_VSTREAM: case OP_BIND_VBUF: case OP_BIND_UBO:
    case OP_BIND_SSBO: case OP_BIND_TEX: case OP_BIND_IMG: case OP_DEPTH_CLAMP: case OP_RASTER_DISCARD: case OP_PRIM_RESTART:
        vkb_state(op, a);
        break;
    case OP_DRAW: case OP_DRAW_IDX:
        if (!g_render_off) { g_mt_draws++; vkb_draw_prescan(a, op == OP_DRAW_IDX, 0); }
        break;
    case OP_DISPATCH: g_mt_draws++; vkb_draw_prescan(a, 0, 1); break;
    case OP_RENDER_ENABLE: g_render_off = !((const p_flag *)a)->value; break;
    case OP_RENDER_COND: mt_condition_walk((const p_render_cond *)a); break;
    default: break;
    }
}

// Before a chunk: everything earlier is done, and its images move into the layouts it needs first.
static void glue(VkCommandBuffer cb, vkb_trk *t) {
    VkMemoryBarrier2 mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
        .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    VkImageMemoryBarrier2 ib[64];
    int ni = 0, first = 1;
    for (int k = 0; k <= t->n; k++) {
        if (k < t->n) {
            vkb_trk_e *e = &t->e[k];
            if (e->im->layout == e->first) continue;
            VkPipelineStageFlags2 sstage; VkAccessFlags2 saccess;
            vkb_write_scope(e->im->layout, &sstage, &saccess);   // what the earlier chunks can still be doing to it
            ib[ni++] = (VkImageMemoryBarrier2){VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .srcStageMask = sstage,
                .srcAccessMask = saccess, .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT,
                .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT, .oldLayout = e->im->layout, .newLayout = e->first,
                .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = e->im->img,
                .subresourceRange = {e->im->aspect, 0, VK_REMAINING_MIP_LEVELS, 0, VK_REMAINING_ARRAY_LAYERS}};
            if (ni < 64) continue;
        }
        if (ni || first) {
            VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = first ? 1u : 0u, .pMemoryBarriers = &mb,
                                    .imageMemoryBarrierCount = (uint32_t)ni, .pImageMemoryBarriers = ib};
            vk.vkCmdPipelineBarrier2(cb, &dep);
            ni = 0; first = 0;
        }
    }
    for (int k = 0; k < t->n; k++) t->e[k].im->layout = t->e[k].cur;
}

void vkb_mt_submit(const uint64_t *h, int n) {   // after mtl_sub_begin and the uniform capture; commits
    uint64_t t0 = runtime_now_ns();
    static uint64_t walk_ns, wall_ns, subs, chunks, said_at, glue_images, longest_ns, longest_draws;
    static int started;
    if (!started) {
        started = 1;
        for (int w = 1; w < g_mt_threads; w++) {
            pthread_t t;
            if (pthread_create(&t, NULL, mt_thread, (void *)(intptr_t)w) == 0) pthread_detach(t);
            else die("recording thread");
        }
    }
    g_mt_h = h; g_mt_n = n;
    pthread_mutex_lock(&g_mt_mu);
    g_mt_avail = g_mt_next = g_mt_done = 0;
    g_nch = 0;
    pthread_mutex_unlock(&g_mt_mu);
    // the prologue: objects made on first use, the pool copies of the last submissions
    g_pro_cb = wp_get(g_cur, VKB_MAXREC);
    vkb_trk_reset(&g_pro_trk);
    t_recording = 1;
    vkb_pro_begin();
    vkb_draw_mt_init();
    vkb_pro_end();
    shadow_presync();
    t_recording = 0;
    uint64_t tw = runtime_now_ns();
    // the walk, from where the last one ended
    if (g_walk_have) { vkb_state_load(g_walk_state); g_rt = g_walk_rt; g_render_off = g_walk_off; vkb_copy_stride(g_walk_stride); }
    g_in_pass = 0;
    chunk_open(0, n ? (const uint8_t *)(uintptr_t)h[0] : NULL);
    for (int i = 0; i < n; i++) exec_ops((const uint8_t *)(uintptr_t)h[i], 0, EX_WALK, i, NULL);
    chunk_close(n, NULL);
    if (!g_walk_state && !(g_walk_state = malloc(vkb_state_size()))) die("walk state");
    vkb_state_save(g_walk_state);
    g_walk_rt = g_rt; g_walk_off = g_render_off; g_walk_stride = vkb_copy_stride_get(); g_walk_have = 1;
    walk_ns += runtime_now_ns() - tw;
    // this thread records chunks too, then waits for the others
    for (int k; (k = mt_take()) >= 0;) { mt_record(&g_ch[k]); mt_recorded(); }
    pthread_mutex_lock(&g_mt_mu);
    while (g_mt_done < g_nch) pthread_cond_wait(&g_mt_done_cv, &g_mt_mu);
    pthread_mutex_unlock(&g_mt_mu);
    // in order: the slot's command buffer moves images into the prologue's layouts, then each chunk's move and the chunk
    vk.vkEndCommandBuffer(g_pro_cb);
    glue(g_slots[g_cur].cb, &g_pro_trk);
    g_mt_nlist = 0;
    g_mt_list[g_mt_nlist++] = g_pro_cb;
    for (int k = 0; k < g_nch; k++) {
        VkCommandBuffer m = wp_get(g_cur, VKB_MAXREC);
        glue_images += (uint64_t)g_ch[k].trk.n;
        glue(m, &g_ch[k].trk);
        vk.vkEndCommandBuffer(m);
        g_mt_list[g_mt_nlist++] = m;
        g_mt_list[g_mt_nlist++] = g_ch[k].cb;
    }
    g_mt_list[g_mt_nlist++] = wp_get(g_cur, VKB_MAXREC);   // the end
    mtl_sub_tag("frame"); mtl_sub_commit();
    g_mt_nlist = 0;
    wall_ns += runtime_now_ns() - t0;
    subs++; chunks += (uint64_t)g_nch;
    {   // the longest chunk: the submission waits for it
        uint64_t mx = 0, md = 0;
        for (int i = 0; i < g_nch; i++) if (g_ch[i].ns > mx) { mx = g_ch[i].ns; md = g_ch[i].draws; }
        longest_ns += mx; longest_draws += md;
    }
    if (dm_stats() && subs >= said_at + 600) {   // the log line: where a submission's recording time goes
        said_at = subs;
        static uint64_t prev_rec;
        uint64_t rec = vkb_cnt_sum(g_mt_rec_ns);
        VLOG("recording threads: per submission %.1f ms until submitted (walk %.1f ms), chunks %.1f, chunk recording %.1f ms in all "
             "threads, the longest chunk %.1f ms (%.0f draws), images moved between chunks %.0f", wall_ns / 1e6 / 600, walk_ns / 1e6 / 600,
             chunks / 600.0, (rec - prev_rec) / 1e6 / 600, longest_ns / 1e6 / 600, longest_draws / 600.0, glue_images / 600.0);
        prev_rec = rec; wall_ns = walk_ns = chunks = glue_images = longest_ns = longest_draws = 0;
    }
}

uint64_t mtl_last_fence(void) { return g_fence; }
uint64_t mtl_done(void) { pthread_mutex_lock(&g_mu); uint64_t d = g_done; pthread_mutex_unlock(&g_mu); return d; }   // completed by the GPU

int mtl_wait(uint64_t fence, uint64_t timeout_ns) {
    pthread_mutex_lock(&g_mu);
    if (g_done >= fence || !timeout_ns) { int ok = g_done >= fence; pthread_mutex_unlock(&g_mu); return ok; }
    uint64_t end = timeout_ns == UINT64_MAX ? UINT64_MAX : runtime_now_ns() + timeout_ns;
    while (g_done < fence) {
        uint64_t now = runtime_now_ns();
        if (now >= end) break;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        uint64_t wait = end - now > 100000000 ? 100000000 : end - now;   // re-check at least every 100 ms
        ts.tv_nsec += (long)(wait % 1000000000);
        ts.tv_sec += (time_t)(wait / 1000000000) + ts.tv_nsec / 1000000000;
        ts.tv_nsec %= 1000000000;
        pthread_cond_timedwait(&g_cv, &g_mu, &ts);
    }
    int ok = g_done >= fence;
    pthread_mutex_unlock(&g_mu);
    return ok;
}
void mtl_finish(void) { mtl_wait(g_fence, UINT64_MAX); }
void mtl_drain(void) { mtl_finish(); }
