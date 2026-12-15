// Uniform contents as of the submit call (after MacNativeGames' nvn_mtl.m usnap / mtl_sub_capture_ubos, MIT).
// On the console nvnQueueSubmitCommands returns at once and the GPU reads the constants soon after; the game, having
// handed the frame over, rebuilds its per-object and per-frame constant pools on other threads right away. Our replay
// runs later (the translation thread) and the GPU later still, so draws read constants of the next frame or bytes the game
// cleared for refilling: TOTK's light parameters (c13 of its lighting shaders) read as zeros every other frame, and on a
// camera cut of the title menu the scene went black for 4-6 frames (2026-10-24; MacNativeGames saw distant meshes
// drawn in front of the camera from the same race).
// So the uniform ranges a submission binds are copied in the submit call (game thread, mtl_sub_capture_ubos), uploaded
// at the start of its replay into device memory of the submission's slot (mtl_sub_snapshot_ubos_cap), and bindings of
// those ranges read the copy (vkb_ucap_range). An inline update creates a new version where possible. Other GPU writes
// (buffer copy, texture-to-buffer copy, storage buffer store) drop that copy from then on: later readers see the GPU's
// result in memory, as MacNativeGames does. TOTK_UBO_SNAPSHOT=0 reads live memory as before (A/B).
// "From then on" is the position of the command in the submission (vkb_seq): with several recording threads the walk of
// the submission (vkb_mt.c) drops in order and the threads only look, each at its own position.
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "compat/gfx_compat.h"
#include "host/hle.h"
#include "nvn/nvn_mtl.h"
#include "nvn/nvn_obj.h"
#include "vkb.h"
#include "vkb_lock.h"

#define VLOG(...) LOG("[vk] " __VA_ARGS__)
// SSBO_MAX: TOTK binds one 1.4 MB storage buffer (per-object transforms / skinning) to most draws of a frame; read live,
// animated meshes and props tore into wedges (2026-10-28, F9 geom8/f6333).
enum { UBO_MAX = 65536, OTHER_MAX = 1 << 20, SSBO_MAX = 4 << 20, MERGE_MAX = 4 << 20,
       SPARE_MAX_BYTES = 8 << 20 };   // a spare capture's bytes stay mapped up to this: a frame of TOTK needs 3-4 MiB

typedef struct { uint64_t lo, hi; } rng;
typedef struct { int n; rng *r; size_t *off; uint8_t *bytes; uint64_t done;
                 int capr; size_t capoff, capbytes; } ucap;   // ranges sorted by both endpoints; off: into bytes; done: the GPU had completed this submission at the capture; cap*: kept for the next capture

int vkb_ucap_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("TOTK_UBO_SNAPSHOT"); on = !(e && *e == '0'); VLOG("uniform contents as of the submit call: %s", on ? "on" : "off (live memory, A/B)"); }
    return on;
}

static void collect(rng **v, int *n, int *cap, const uint8_t *p, int depth) {
    for (;;) {
        op_hdr h;
        memcpy(&h, p, sizeof h);
        if (h.size < 8 || (h.size & 7) || h.op >= OP_COUNT_) die("corrupt command record at %p while copying uniforms (op %u size %u)", (const void *)p, h.op, h.size);
        if (h.op == OP_END) return;
        if (h.op == OP_JUMP) { memcpy(&p, p + 8, 8); continue; }
        if (h.op == OP_CALL) { uint64_t t; memcpy(&t, p + 8, 8); if (depth < 16) collect(v, n, cap, (const uint8_t *)(uintptr_t)t, depth + 1); }
        else if (h.op == OP_BIND_UBO || h.op == OP_BIND_SSBO || h.op == OP_COPY_B2B) {
            // uniform buffers; storage buffers (TOTK's light list, read by its light shaders) and the sources of buffer
            // copies (its light parameters reach their uniform buffer by a GPU copy every frame): all bytes the game
            // rewrites for the next frame as soon as it has submitted this one
            uint64_t addr, sz;
            if (h.op == OP_COPY_B2B) { memcpy(&addr, p + 8, 8); memcpy(&sz, p + 24, 8); if (sz > OTHER_MAX) sz = 0; }
            else {
                const p_bind_buf *b = (const p_bind_buf *)(p + 8);
                addr = b->addr; sz = b->size;
                if (h.op == OP_BIND_UBO && sz > UBO_MAX) sz = UBO_MAX;
                if (h.op == OP_BIND_SSBO && sz > SSBO_MAX) sz = 0;
            }
            if (addr && sz) {
                if (*n == *cap) { *cap = *cap ? *cap * 2 : 4096; if (!(*v = realloc(*v, sizeof **v * (size_t)*cap))) die("uniform capture ranges"); }
                (*v)[(*n)++] = (rng){addr, addr + sz};
            }
        }
        p += h.size;
    }
}
static int rng_cmp(const void *a, const void *b) { const rng *x = a, *y = b; return x->lo < y->lo ? -1 : x->lo > y->lo; }

static _Atomic uint64_t g_cap_bytes, g_cap_ns, g_caps, g_scan_ns, g_copy_ns, g_ranges;

// One capture per submission, and the replay of the next submission is what stops the bytes of the previous one being
// read (mtl_sub_snapshot_ubos_cap), so the buffers of a finished capture go to a spare list and are reused: glibc maps a
// malloc of this size with mmap and unmaps it at free, which costs a page fault per 4 KiB copied and a TLB shootdown
// every frame (the Deck: 3.44 MiB and 2.43 ms a frame in this call, 2026-11-26).
static pthread_mutex_t g_spare_mu = PTHREAD_MUTEX_INITIALIZER;
static ucap *g_spare[3];   // a few, so the memory held here stays above a frame's need and below a tenth of it
static int g_nspare;

static ucap *ucap_take(void) {
    pthread_mutex_lock(&g_spare_mu);
    ucap *c = g_nspare ? g_spare[--g_nspare] : NULL;
    pthread_mutex_unlock(&g_spare_mu);
    if (!c) {
        if (!(c = calloc(1, sizeof *c))) die("uniform capture");
    }
    c->n = 0;
    c->done = 0;
    return c;
}
static void ucap_free(ucap *c) {
    free(c->r); free(c->off); free(c->bytes); free(c);
}
static void ucap_give(ucap *c) {   // its bytes are no longer read: keep them for the next capture
    if (!c) return;
    if (c->capbytes > SPARE_MAX_BYTES) { ucap_free(c); return; }   // far above a frame's: do not hold it
    pthread_mutex_lock(&g_spare_mu);
    int keep = g_nspare < (int)(sizeof g_spare / sizeof *g_spare);
    if (keep) g_spare[g_nspare++] = c;
    pthread_mutex_unlock(&g_spare_mu);
    if (!keep) ucap_free(c);
}

void *mtl_sub_capture_ubos(const uint64_t *h, int n) {   // game thread, in the submit call
    if (!vkb_ucap_on()) return NULL;
    uint64_t t0 = runtime_now_ns();
    ucap *c = ucap_take();
    rng *v = c->r;
    int nv = 0, cv = c->capr;
    for (int i = 0; i < n; i++) collect(&v, &nv, &cv, (const uint8_t *)(uintptr_t)h[i], 0);
    uint64_t t_walk = runtime_now_ns();
    c->done = mtl_done();   // before the bytes: a submission completing meanwhile only makes this conservative
    if (nv) {
        qsort(v, (size_t)nv, sizeof *v, rng_cmp);
        int k = -1;   // overlapping / touching bindings merged (up to MERGE_MAX); ranges outside every imported pool dropped
        for (int i = 0; i < nv; i++) {
            void *mb; uint64_t mo;
            if (k >= 0 && v[i].lo <= v[k].hi) {
                if (v[i].hi <= v[k].hi) continue;
                if (v[i].hi - v[k].lo <= MERGE_MAX && mtl_addr(v[k].lo, v[i].hi - v[k].lo, &mb, &mo)) { v[k].hi = v[i].hi; continue; }
            }
            if (!mtl_addr(v[i].lo, v[i].hi - v[i].lo, &mb, &mo)) continue;
            v[++k] = v[i];
        }
        c->n = k + 1;
        if ((size_t)c->n > c->capoff) {
            if (!(c->off = realloc(c->off, sizeof *c->off * (size_t)c->n))) die("uniform capture");
            c->capoff = (size_t)c->n;
        }
        size_t total = 0;
        for (int i = 0; i < c->n; i++) { c->off[i] = total; total += (size_t)(v[i].hi - v[i].lo); }
        if (total > c->capbytes) {
            if (!(c->bytes = realloc(c->bytes, total))) die("uniform capture bytes");
            c->capbytes = total;
        }
        for (int i = 0; i < c->n; i++) memcpy(c->bytes + c->off[i], (const void *)(uintptr_t)v[i].lo, (size_t)(v[i].hi - v[i].lo));
        c->r = v; v = NULL;
        c->capr = cv;
        atomic_fetch_add(&g_ranges, (uint64_t)c->n);
        atomic_fetch_add(&g_cap_bytes, total);
        atomic_fetch_add(&g_copy_ns, runtime_now_ns() - t_walk);
    } else {
        c->capr = cv;
    }
    atomic_fetch_add(&g_scan_ns, t_walk - t0);
    atomic_fetch_add(&g_cap_ns, runtime_now_ns() - t0);
    atomic_fetch_add(&g_caps, 1);
    return c;
}

// The replay's table: the captured ranges in device memory of the slot (per-slot buffer, grown as needed).
// drop_at: the first position not served (UINT64_MAX: none); last: its newest kept inline update (g_inl, -1: none)
typedef struct { uint64_t lo, hi; VkDeviceSize dev; _Atomic uint64_t drop_at; _Atomic int last; } urng;
static urng *g_u;
static int g_nu, g_capu, g_uslot = -1;
static const uint8_t *g_ubytes;   // the captured bytes (CPU reads of pointers kept in uniform buffers)
static size_t *g_uoff;
static ucap *g_cur;
typedef struct { VkBuffer buf; VkDeviceMemory mem; VkDeviceSize cap; } arena_t;
static arena_t g_arena[VKB_SLOTS];
static vkb_cnt g_hits, g_versions, g_ver_hits, g_hazards;
static uint64_t g_drops, g_kept;
static _Atomic uint64_t g_ugen;   // submissions snapshotted (keys the readers' version caches)
static _Atomic int g_ninl;
static _Atomic uint64_t g_inl_overflow = UINT64_MAX;   // first write without an overlay record
// GPU writes of submissions recorded so far (inline updates, copies, stores), kept until the GPU has completed them: a
// capture taken before that holds the bytes from before the write, so ranges such a write overlaps read memory (the GPU
// timeline) instead of the copy. An inline update's bytes are known: it is applied to the capture instead (data: its
// own copy; the command memory is the game's again after the submission). TOTK updates the same uniform buffers every
// frame and the GPU runs a frame behind, so nearly all updates found their range dropped this way.
typedef struct { uint64_t lo, hi, fence; uint8_t *data; } pend_t;
static pend_t *g_pend;
static int g_npend, g_cappend;
static void pend_add(uint64_t lo, uint64_t hi, const uint8_t *data) {   // data: an inline update's bytes, or NULL
    if (g_npend == g_cappend) { g_cappend = g_cappend ? g_cappend * 2 : 1024; if (!(g_pend = realloc(g_pend, sizeof *g_pend * (size_t)g_cappend))) die("pending GPU writes"); }
    uint8_t *d = NULL;
    if (data && hi - lo <= (64u << 10) && (d = malloc((size_t)(hi - lo)))) memcpy(d, data, (size_t)(hi - lo));
    g_pend[g_npend++] = (pend_t){lo, hi, mtl_last_fence() + 1, d};
}
static int keep_on(void);

static int first_range_after(uint64_t address, int count) {
    int lo = 0, hi = count;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (g_u[mid].hi <= address) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

// A completed write is already reflected in the capture (and may have been superseded by the CPU).
// Keep the other writes in submission order. Unknown writes invalidate the entire overlapping range.
static void reconcile_pending(int count, uint64_t capture_fence, uint8_t *bytes, const size_t *offsets) {
    int live = 0;
    for (int i = 0; i < g_npend; i++) {
        const pend_t *p = &g_pend[i];
        if (p->fence <= capture_fence) { free(p->data); continue; }
        for (int j = first_range_after(p->lo, count); j < count && g_u[j].lo < p->hi; j++) {
            if (atomic_load_explicit(&g_u[j].drop_at, memory_order_relaxed) == 0) continue;
            if (p->data && bytes) {
                uint64_t lo = p->lo > g_u[j].lo ? p->lo : g_u[j].lo;
                uint64_t hi = p->hi < g_u[j].hi ? p->hi : g_u[j].hi;
                memcpy(bytes + offsets[j] + (lo - g_u[j].lo), p->data + (lo - p->lo), (size_t)(hi - lo));
                continue;
            }
            atomic_store_explicit(&g_u[j].drop_at, 0, memory_order_relaxed);
            g_drops++;
        }
        g_pend[live++] = *p;
    }
    g_npend = live;
}

static int arena_get(int slot, VkDeviceSize need) {
    arena_t *a = &g_arena[slot];
    if (a->cap >= need) return 1;
    if (a->buf) { vk.vkDestroyBuffer(vkc.device, a->buf, NULL); vk.vkFreeMemory(vkc.device, a->mem, NULL); }   // the slot's last submission is done
    *a = (arena_t){0};
    VkDeviceSize cap = 1u << 20;
    while (cap < need) cap *= 2;
    VkBufferCreateInfo bi = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = cap,
        .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                 VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT};
    if (!vk_check(vk.vkCreateBuffer(vkc.device, &bi, NULL, &a->buf), "uniform copy buffer")) return 0;
    VkMemoryRequirements req;
    vk.vkGetBufferMemoryRequirements(vkc.device, a->buf, &req);
    uint32_t type = UINT32_MAX;
    for (uint32_t i = 0; i < vkc.memory.memoryTypeCount && type == UINT32_MAX; i++)
        if ((req.memoryTypeBits & (1u << i)) && (vkc.memory.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) type = i;
    VkMemoryAllocateFlagsInfo fl = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO, .flags = VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT};
    VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, &fl, .allocationSize = req.size, .memoryTypeIndex = type};
    vkb_mtag = MT_UCAP;
    if (type == UINT32_MAX || !vk_check(vk.vkAllocateMemory(vkc.device, &ai, NULL, &a->mem), "uniform copy memory")) {
        vk.vkDestroyBuffer(vkc.device, a->buf, NULL); *a = (arena_t){0}; return 0;
    }
    vk.vkBindBufferMemory(vkc.device, a->buf, a->mem, 0);
    a->cap = cap;
    return 1;
}

void mtl_sub_snapshot_ubos_cap(const uint64_t *h, int n, void *capv) {   // replay thread, the submission just begun
    ucap *c = capv ? capv : mtl_sub_capture_ubos(h, n);   // without the translation thread: the replay is in the submit call
    ucap_give(g_cur);   // the replay above read its bytes: kept for the next capture
    g_cur = NULL;
    g_nu = 0; g_uslot = -1; g_ubytes = NULL; g_uoff = NULL;
    atomic_store_explicit(&g_ninl, 0, memory_order_release);   // a new submission: its own inline updates
    atomic_store_explicit(&g_inl_overflow, UINT64_MAX, memory_order_release);
    if (!c) return;
    g_cur = c;
    if (!c->n || vkb_slot() < 0) {
        reconcile_pending(0, c->done, NULL, NULL);
        return;
    }
    atomic_fetch_add_explicit(&g_ugen, 1, memory_order_release);
    if (g_capu < c->n) { g_capu = c->n; if (!(g_u = realloc(g_u, sizeof *g_u * (size_t)g_capu))) die("uniform copy table"); }
    VkDeviceSize at = 0;   // each range keeps its address's position within 256 bytes: bindings stay aligned as in the pool
    for (int i = 0; i < c->n; i++) {
        at = ((at + 255) & ~(VkDeviceSize)255) + (c->r[i].lo & 255);
        g_u[i] = (urng){c->r[i].lo, c->r[i].hi, at, UINT64_MAX, -1};
        at += c->r[i].hi - c->r[i].lo;
    }
    reconcile_pending(c->n, c->done, keep_on() ? c->bytes : NULL, c->off);
    int slot = vkb_slot();
    if (!arena_get(slot, at)) return;
    VkBuffer rb;
    VkDeviceSize ro;
    uint8_t *p = vkb_ring_alloc(at, 256, &rb, &ro);
    for (int i = 0; i < c->n; i++) memcpy(p + g_u[i].dev, c->bytes + c->off[i], (size_t)(c->r[i].hi - c->r[i].lo));
    VkCommandBuffer cb = vkb_cmd();
    VkBufferCopy r = {ro, 0, at};
    vk.vkCmdCopyBuffer(cb, rb, g_arena[slot].buf, 1, &r);
    VkMemoryBarrier2 mb = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           .dstStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .dstAccessMask = VK_ACCESS_2_MEMORY_READ_BIT};
    VkDependencyInfo dep = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &mb};
    vk.vkCmdPipelineBarrier2(cb, &dep);
    g_nu = c->n; g_uslot = slot; g_ubytes = c->bytes; g_uoff = c->off;
}

static int dropped(const urng *u) { return atomic_load_explicit(&u->drop_at, memory_order_acquire) <= vkb_seq(); }
// Inline uniform updates of the submission being replayed, in command order: CPU reads of uniform memory (pointers to
// storage buffers) see the ones before their own position. Appended by the walk of the submission (or by the replay on
// one thread) before any reader at a later position runs; a fixed array, so readers on other threads never see it move.
enum { INLINE_MAX = 1 << 16 };
typedef struct { uint64_t seq, addr, n; const uint8_t *data; int prev; } inl_t;   // prev: the range's older kept update
static inl_t g_inl[INLINE_MAX];   // fixed storage: even first-use CPU readers never allocate or replace the table
static int inl_add(uint64_t addr, uint64_t n, const uint8_t *data, int prev) {   // its index, -1 when the list is full
    int k = atomic_load_explicit(&g_ninl, memory_order_relaxed);
    if (k == INLINE_MAX) {
        if (atomic_load_explicit(&g_inl_overflow, memory_order_relaxed) == UINT64_MAX) {
            atomic_store_explicit(&g_inl_overflow, vkb_seq(), memory_order_release);
            static int said;
            if (!said++) VLOG("inline write table full: later CPU reads fall back to memory");
        }
        return -1;
    }
    g_inl[k] = (inl_t){vkb_seq(), addr, n, data, prev};
    atomic_store_explicit(&g_ninl, k + 1, memory_order_release);
    return k;
}
// A null entry marks bytes overwritten by a later GPU store. Keep the live value
// of those bytes instead of overlaying an older inline value on top of them.
static void inline_overlay(uint64_t addr, uint8_t *out, size_t n) {
    int cnt = atomic_load_explicit(&g_ninl, memory_order_acquire);
    uint64_t at = vkb_seq();
    if (!cnt || at > atomic_load_explicit(&g_inl_overflow, memory_order_acquire)) return;
    int lo = 0, hi = cnt;   // the first update at or after this position
    while (lo < hi) { int m = (lo + hi) / 2; if (g_inl[m].seq < at) lo = m + 1; else hi = m; }
    uint64_t need = n;   // bytes not yet decided, newest update first
    uint8_t got[4096];
    if (n > sizeof got) return;
    memset(got, 0, n);
    for (int i = lo - 1; i >= 0 && need; i--) {
        const inl_t *u = &g_inl[i];
        if (u->addr >= addr + n || addr >= u->addr + u->n) continue;
        for (uint64_t b = 0; b < n; b++)
            if (!got[b] && addr + b >= u->addr && addr + b < u->addr + u->n) {
                if (u->data) out[b] = u->data[addr + b - u->addr];
                got[b] = 1;
                need--;
            }
    }
}
// Inline uniform updates kept in the copy. TOTK updates uniform buffers between the draws of a pass hundreds of times a
// frame; vkCmdUpdateBuffer cannot be recorded in a render pass, so each one ended the pass and began it again (two
// thirds of all passes, 2026-11-02), and beginning passes was the driver's largest share of recording. An update that
// lies inside a range of the copy (not dropped) is kept instead: readers after it bind a version of their range with it
// applied (built once per range and newest update, in the upload ring), CPU reads see it (inline_overlay), and the
// write to memory waits for the end of the pass (backend_vk.c ub_flush), where later submissions and other readers need
// it. TOTK_VK_UB_KEEP=0: every update ends the pass, as before.
static int keep_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("TOTK_VK_UB_KEEP"); on = !(e && *e == '0'); VLOG("inline uniform updates inside a pass: %s", on ? "kept in the copy" : "end the pass (A/B)"); }
    return on;
}
static int keep_range(uint64_t addr, uint64_t n) {   // the range of the copy that takes this update at this position, or -1
    if (!g_nu || g_uslot != vkb_slot() || (addr & 3) || (n & 3)) return -1;
    int i = first_range_after(addr, g_nu);
    // A binding split at the merge limit can overlap two ranges. A version of just one would leave the other stale.
    if (i + 1 < g_nu && g_u[i + 1].lo < addr + n) return -1;
    return i < g_nu && addr >= g_u[i].lo && addr + n <= g_u[i].hi && !dropped(&g_u[i]) ? i : -1;
}
int vkb_ucap_update(uint64_t addr, uint64_t n, const uint8_t *data) {
    // The walk of the submission (or the replay on one thread) decides at the update's position; a recording thread at
    // the same position later finds the same answer: a range the walk did not keep was dropped there.
    if (!keep_on() || !vkb_ucap_on()) {
        vkb_ucap_drop(addr, n);   // original path, including CPU reads
        return 0;
    }
    int i = keep_range(addr, n);
    if (vkb_mt_recording()) return i >= 0;
    int k = i >= 0 ? inl_add(addr, n, data, atomic_load_explicit(&g_u[i].last, memory_order_relaxed)) : -1;
    if (k < 0) {   // memory from here on; later submissions apply it to their capture
        uint64_t at = vkb_seq();
        for (int j = first_range_after(addr, g_nu); j < g_nu && g_u[j].lo < addr + n; j++)
            if (atomic_load(&g_u[j].drop_at) > at) { atomic_store_explicit(&g_u[j].drop_at, at, memory_order_release); g_drops++; }
        const uint8_t *known = (addr & 3) || (n & 3) ? NULL : data;
        pend_add(addr, addr + n, known);
        if (i < 0) inl_add(addr, n, known, -1);
        return 0;
    }
    atomic_store_explicit(&g_u[i].last, k, memory_order_release);
    g_kept++;
    pend_add(addr, addr + n, data);   // later submissions: applied to their capture until the GPU wrote it
    return 1;
}
void vkb_ucap_hazard(void) { vkb_cnt_add(g_hazards, 1); }

// A reader's version of [addr, addr+size) in range i with the kept updates before its position, newest top.
typedef struct { uint64_t addr, size, gen; int top; VkBuffer b; VkDeviceSize off; } ver_t;
static __thread ver_t *t_ver;
static int version(int i, uint64_t addr, uint64_t size, int top, VkBuffer *buf, VkDeviceSize *off) {
    enum { NV = 1024, NUP = 4096 };
    if (!t_ver && !(t_ver = calloc(NV, sizeof *t_ver))) die("uniform versions");
    uint64_t gen = atomic_load_explicit(&g_ugen, memory_order_acquire);
    ver_t *v = &t_ver[((addr >> 4) ^ (size * 0x9E3779B1u) ^ ((uint64_t)top * 0x85EBCA6Bu)) & (NV - 1)];
    if (v->gen == gen && v->addr == addr && v->size == size && v->top == top) { *buf = v->b; *off = v->off; vkb_cnt_add(g_ver_hits, 1); return 1; }
    int ups[NUP], nup = 0;   // the overlapping kept updates, newest first
    for (int k = top; k >= 0; k = g_inl[k].prev) {
        if (g_inl[k].addr >= addr + size || addr >= g_inl[k].addr + g_inl[k].n) continue;
        if (nup == NUP) return 0;
        ups[nup++] = k;
    }
    VkBuffer rb;
    VkDeviceSize ro;
    uint8_t *p = (uint8_t *)vkb_ring_alloc(size + 256, 256, &rb, &ro) + (addr & 255);   // the address's place within 256 bytes, as in the copy
    ro += addr & 255;
    memcpy(p, g_ubytes + g_uoff[i] + (addr - g_u[i].lo), size);
    for (int j = nup - 1; j >= 0; j--) {
        const inl_t *u = &g_inl[ups[j]];
        uint64_t lo = u->addr > addr ? u->addr : addr, hi = u->addr + u->n < addr + size ? u->addr + u->n : addr + size;
        memcpy(p + (lo - addr), u->data + (lo - u->addr), (size_t)(hi - lo));
    }
    *v = (ver_t){addr, size, gen, top, rb, ro};
    *buf = rb; *off = ro;
    vkb_cnt_add(g_versions, 1);
    return 1;
}

int vkb_ucap_range(uint64_t addr, uint64_t size, VkBuffer *buf, VkDeviceSize *off) {
    if (!g_nu || g_uslot != vkb_slot()) return 0;   // another slot (a split submission): its copy is not this one's
    int i = first_range_after(addr, g_nu);
    if (i >= g_nu || addr < g_u[i].lo || addr + size > g_u[i].hi || dropped(&g_u[i])) return 0;
    uint64_t at = vkb_seq();
    for (int k = atomic_load_explicit(&g_u[i].last, memory_order_acquire); k >= 0; k = g_inl[k].prev)   // newest first
        if (g_inl[k].seq < at && g_inl[k].addr < addr + size && addr < g_inl[k].addr + g_inl[k].n) {
            if (size > (64u << 10) || !version(i, addr, size, k, buf, off)) return 0;   // memory (guest_range counts it if not yet written)
            vkb_cnt_add(g_hits, 1);
            return 1;
        }
    *buf = g_arena[g_uslot].buf;
    *off = g_u[i].dev + (addr - g_u[i].lo);
    vkb_cnt_add(g_hits, 1);
    return 1;
}
int vkb_ucap_why(uint64_t addr, uint64_t size) {   // development: 0 in the copy, 1 not captured, 2 dropped by a GPU write, 3 other slot
    if (!g_nu) return 1;
    if (g_uslot != vkb_slot()) return 3;
    int i = first_range_after(addr, g_nu);
    if (i >= g_nu || addr < g_u[i].lo || addr + size > g_u[i].hi) return 1;
    return dropped(&g_u[i]) ? 2 : 0;
}
void vkb_ucap_read(uint64_t addr, void *out, size_t n) {   // CPU reads of uniform memory (pointers in uniform buffers)
    if (g_nu && vkb_seq() <= atomic_load_explicit(&g_inl_overflow, memory_order_acquire)) {
        int i = first_range_after(addr, g_nu);
        if (i < g_nu && addr >= g_u[i].lo && addr + n <= g_u[i].hi && !dropped(&g_u[i])) {
            memcpy(out, g_ubytes + g_uoff[i] + (addr - g_u[i].lo), n);
            // Untouched bindings need no search through unrelated writes.
            if (atomic_load_explicit(&g_u[i].last, memory_order_acquire) >= 0)
                inline_overlay(addr, out, n);
            return;
        }
    }
    memcpy(out, (const void *)(uintptr_t)addr, n);
    inline_overlay(addr, out, n);
}
void vkb_ucap_drop(uint64_t addr, uint64_t len) {   // a GPU write to [addr, addr+len): copies it overlaps are dropped
    if (vkb_mt_recording()) return;   // the walk of the submission dropped it already (vkb_mt.c)
    uint64_t at = vkb_seq();
    for (int i = first_range_after(addr, g_nu); i < g_nu && g_u[i].lo < addr + len; i++)
        if (atomic_load(&g_u[i].drop_at) > at) { atomic_store_explicit(&g_u[i].drop_at, at, memory_order_release); g_drops++; }
    if (!vkb_ucap_on()) return;
    if (atomic_load_explicit(&g_ninl, memory_order_relaxed)) inl_add(addr, len, NULL, -1);
    pend_add(addr, addr + len, NULL);
}
void vkb_ucap_stats(uint64_t *caps, uint64_t *bytes, uint64_t *ns, uint64_t *hits, uint64_t *drops,
                    uint64_t *walk_ns, uint64_t *copy_ns, uint64_t *ranges) {
    *caps = g_caps; *bytes = g_cap_bytes; *ns = g_cap_ns; *hits = vkb_cnt_sum(g_hits); *drops = g_drops;
    *walk_ns = g_scan_ns; *copy_ns = g_copy_ns; *ranges = g_ranges;
}
void vkb_ucap_keep_stats(uint64_t *kept, uint64_t *versions, uint64_t *ver_hits, uint64_t *hazards) {
    *kept = g_kept; *versions = vkb_cnt_sum(g_versions); *ver_hits = vkb_cnt_sum(g_ver_hits); *hazards = vkb_cnt_sum(g_hazards);
}
