// Vulkan presentation (see present.h). The functions are loaded through SDL's vkGetInstanceProcAddr, so the exe does
// not link vulkan-1 and starts (without a picture) on a machine with no Vulkan driver.
// The present thread waits for a frame from the game, acquires a swapchain image, fits the newest game frame into it
// (the replayer's output image) and presents it. The game never waits on the display here; its pacing comes from the vsync events (front_win.c).
// Mailbox when the surface offers it (the newest frame wins, no tearing), FIFO otherwise.
#include "present.h"
#include "vk.h"
#include "fsr.h"
#include "../host/control_bar.h"
#include "probe_present.h"
#include "present_trace.h"

#ifdef __linux__
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif
#include <SDL3/SDL.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define LOG(...) (fprintf(stderr, "[totk-vk] " __VA_ARGS__), fputc('\n', stderr))
#define FRAMES 2          // frames in flight
_Static_assert(FRAMES <= ND_PROBE_SLOTS, "the pre-present probe needs a staging slot per present slot");
#define MAX_IMAGES 8

static SDL_Window *g_window;
static int probe_copy_supported;
static VkSwapchainKHR swapchain;
static VkFormat format;
static VkExtent2D extent;
static VkImage images[MAX_IMAGES];
static VkImageView views[MAX_IMAGES];
static uint32_t nimages;
static VkSemaphore image_ready[FRAMES], render_done[MAX_IMAGES];
static VkFence in_flight[FRAMES];
static VkCommandPool pool;
static VkCommandBuffer cmd[FRAMES];
static VkPresentModeKHR mode;

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t cv = PTHREAD_COND_INITIALIZER;
static uint64_t frames_in;           // under mu
static _Atomic uint64_t presented;
static _Atomic int resized;
// Optional diagnostics, set before either thread is started. The default remains latest-only.
static int trace_present, trace_stages;
static int colour_pending;           // under mu, requested only by vkp_frame

// Written by the window thread during initialization, then only by the present thread.
static uint64_t trace_epoch, trace_call;

#ifdef __linux__
_Atomic int nd_present_trace_active;
static pthread_once_t trace_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t trace_mu = PTHREAD_MUTEX_INITIALIZER;
static int trace_fd = -1;
static size_t trace_bytes;
enum { TRACE_LIMIT = 8 * 1024 * 1024 };

static uint64_t trace_clock(clockid_t clock) {
    struct timespec ts;
    if (clock_gettime(clock, &ts)) return 0;
    return (uint64_t)ts.tv_sec * UINT64_C(1000000000) + (uint64_t)ts.tv_nsec;
}

uint64_t nd_trace_ns(void) { return trace_clock(CLOCK_MONOTONIC); }

// Never follow a link or overwrite a previous run. Only the harness's private case directory
// may receive the sidecar; the switch is a literal boolean, not an arbitrary output path.
static int trace_create(const char *timing) {
    if (!timing || timing[0] != '/' || strcmp(strrchr(timing, '/'), "/frame-timing.tsv")) return -1;
    char *path = strdup(timing + 1);
    if (!path) return -1;
    int flags = O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW;
    int dir = open("/", flags), fd = -1;
    char *part = path, *slash;
    while (dir >= 0 && (slash = strchr(part, '/'))) {
        *slash = 0;
        if (!*part || !strcmp(part, ".") || !strcmp(part, "..")) goto done;
        int next = openat(dir, part, flags);
        close(dir);
        dir = next;
        part = slash + 1;
    }
    struct stat st;
    if (dir >= 0 && part != path && !fstat(dir, &st) && st.st_uid == geteuid() && !(st.st_mode & 077))
        fd = openat(dir, "present-trace.tsv", O_WRONLY | O_APPEND | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
done:
    if (dir >= 0) close(dir);
    free(path);
    return fd;
}

static size_t trace_append(int fd, const char *data, size_t len) {
    size_t done = 0;
    unsigned interrupted = 0;
    while (done < len) {
        ssize_t n = write(fd, data + done, len - done);
        if (n > 0) done += (size_t)n;
        else if (n < 0 && errno == EINTR && ++interrupted < 3) continue;
        else break;
    }
    return done;
}

static void trace_init(void) {
    const char *enabled = getenv("TOTK_PRESENT_TRACE");
    if (!enabled || strcmp(enabled, "1")) return;
    int fd = trace_create(getenv("DM_NVN_TSV"));
    static const char header[] = "nd-present\t1\tCLOCK_MONOTONIC\tns\n";
    if (fd <= STDERR_FILENO || trace_append(fd, header, sizeof header - 1) != sizeof header - 1) {
        if (fd >= 0) close(fd);
        LOG("present trace unavailable; require a fresh private case");
        return;
    }
    trace_fd = fd;
    trace_bytes = sizeof header - 1;
    atomic_store_explicit(&nd_present_trace_active, 1, memory_order_release);
}

// Process lifetime, like the present thread. No stdio buffering: a stopped run may have no
// footer. Never take this lock or write to disk while holding the output or Vulkan queue lock.
void nd_trace_write(const char *format, ...) {
    int saved = errno, failed = 0;
    char line[384];
    va_list args;
    va_start(args, format);
    int n = vsnprintf(line, sizeof line, format, args);
    va_end(args);
    pthread_mutex_lock(&trace_mu);
    if (trace_fd >= 0) {
        static const char stop[] = "\nstop\tincomplete\n";
        size_t done = 0;
        if (n > 0 && (size_t)n < sizeof line && trace_bytes + (size_t)n + sizeof stop <= TRACE_LIMIT) {
            line[n++] = '\n';
            done = trace_append(trace_fd, line, (size_t)n);
        }
        if (done && done == (size_t)n) trace_bytes += done;
        else {
            atomic_store_explicit(&nd_present_trace_active, 0, memory_order_release);
            // Keep the stop marker on its own line even after a partially written row.
            size_t offset = done ? 0 : 1;
            trace_append(trace_fd, stop + offset, sizeof stop - 1 - offset);
            close(trace_fd);
            trace_fd = -1;
            failed = 1;
        }
    }
    pthread_mutex_unlock(&trace_mu);
    if (failed) LOG("present trace incomplete; budget or write failure");
    errno = saved;
}
#endif

// Command buffers and sync objects of the present thread (the device is vk.c's).
static int create_present_objects(void) {
    VkCommandPoolCreateInfo pi = {VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                  .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = vkc.family};
    if (!vk_check(vk.vkCreateCommandPool(vkc.device, &pi, NULL, &pool), "vkCreateCommandPool")) return 0;
    VkCommandBufferAllocateInfo ai = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = pool,
                                      .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = FRAMES};
    if (!vk_check(vk.vkAllocateCommandBuffers(vkc.device, &ai, cmd), "vkAllocateCommandBuffers")) return 0;
    VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    VkFenceCreateInfo fi = {VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
    for (int i = 0; i < FRAMES; i++)
        if (!vk_check(vk.vkCreateSemaphore(vkc.device, &si, NULL, &image_ready[i]), "vkCreateSemaphore") ||
            !vk_check(vk.vkCreateFence(vkc.device, &fi, NULL, &in_flight[i]), "vkCreateFence")) return 0;
    return 1;
}

static void destroy_swapchain(void) {
    nd_probe_reset();
    probe_copy_supported = 0;
    nd_fsr_shutdown();
    nd_control_device_reset();
    for (uint32_t i=0;i<nimages;i++) {
        if (views[i]) vk.vkDestroyImageView(vkc.device,views[i],NULL);
        views[i]=VK_NULL_HANDLE;
    }
    for (uint32_t i = 0; i < nimages; i++) {
        if(render_done[i]) vk.vkDestroySemaphore(vkc.device, render_done[i], NULL);
        render_done[i]=VK_NULL_HANDLE;
    }
    if (swapchain) vk.vkDestroySwapchainKHR(vkc.device, swapchain, NULL);
    swapchain = VK_NULL_HANDLE;
    nimages = 0;
}

// A failed attempt does not advance the swapchain epoch. Keep API failures distinct
// from zero extent (deferred) and structurally unusable enumeration results.
static int swap_unavailable(const char *reason, int result) {
    ND_TRACE("swap-miss\t%" PRIu64 "\t%s\t%d", trace_epoch, reason, result);
    return 0;
}

static int swap_check(VkResult result, const char *operation) {
    return vk_check(result, operation) || swap_unavailable(operation, result);
}

static int create_swapchain(void) {
    VkSurfaceCapabilitiesKHR caps;
    if (!swap_check(vk.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vkc.gpu, vkc.surface, &caps), "surface capabilities")) return 0;
    extent = caps.currentExtent;
    if (extent.width == UINT32_MAX) {
        int w, h;
        SDL_GetWindowSizeInPixels(g_window, &w, &h);
        extent = (VkExtent2D){(uint32_t)w, (uint32_t)h};
    }
    if (!extent.width || !extent.height) return swap_unavailable("zero-extent", 0);
    uint32_t nf = 0;
    if (!swap_check(vk.vkGetPhysicalDeviceSurfaceFormatsKHR(vkc.gpu, vkc.surface, &nf, NULL), "surface format count")) return 0;
    if (!nf) return swap_unavailable("no-formats", 0);
    VkSurfaceFormatKHR *fm = calloc(nf, sizeof *fm);
    if (!fm) return swap_unavailable("format-allocation", 0);
    if (!swap_check(vk.vkGetPhysicalDeviceSurfaceFormatsKHR(vkc.gpu, vkc.surface, &nf, fm), "surface formats")) { free(fm); return 0; }
    if (!nf) { free(fm); return swap_unavailable("no-formats", 0); }
    VkSurfaceFormatKHR pick = fm[0];
    for (uint32_t i = 0; i < nf; i++)
        if ((fm[i].format == VK_FORMAT_B8G8R8A8_UNORM || fm[i].format == VK_FORMAT_R8G8B8A8_UNORM) &&
            fm[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) { pick = fm[i]; break; }
    free(fm);
    format = pick.format;
    uint32_t nm = 0;
    vk.vkGetPhysicalDeviceSurfacePresentModesKHR(vkc.gpu, vkc.surface, &nm, NULL);
    VkPresentModeKHR modes[16];
    if (nm > 16) nm = 16;
    vk.vkGetPhysicalDeviceSurfacePresentModesKHR(vkc.gpu, vkc.surface, &nm, modes);
    mode = VK_PRESENT_MODE_FIFO_KHR;
    for (uint32_t i = 0; i < nm; i++) if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) mode = VK_PRESENT_MODE_MAILBOX_KHR;
    uint32_t count = caps.minImageCount + 1;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    probe_copy_supported = nd_probe_enable(format, caps.supportedUsageFlags, extent);
    VkSwapchainCreateInfoKHR ci = {VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .surface = vkc.surface,
        .minImageCount = count, .imageFormat = format, .imageColorSpace = pick.colorSpace, .imageExtent = extent,
        .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                      (probe_copy_supported ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0),
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE, .preTransform = caps.currentTransform,
        .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, .presentMode = mode, .clipped = VK_TRUE};
    if (!swap_check(vk.vkCreateSwapchainKHR(vkc.device, &ci, NULL, &swapchain), "vkCreateSwapchainKHR")) return 0;
    uint32_t available=0;
    if (!swap_check(vk.vkGetSwapchainImagesKHR(vkc.device,swapchain,&available,NULL),"swapchain image count")) {destroy_swapchain();return 0;}
    if (!available || available>MAX_IMAGES) {destroy_swapchain();return swap_unavailable("image-count", 0);}
    if (!swap_check(vk.vkGetSwapchainImagesKHR(vkc.device,swapchain,&available,images),"swapchain images")) {destroy_swapchain();return 0;}
    if (!available || available>MAX_IMAGES) {destroy_swapchain();return swap_unavailable("image-count", 0);}
    nimages=available;
    for(uint32_t i=0;i<nimages;i++) {
        VkImageViewCreateInfo view={VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,.image=images[i],
            .viewType=VK_IMAGE_VIEW_TYPE_2D,.format=format,
            .subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
        if(!swap_check(vk.vkCreateImageView(vkc.device,&view,NULL,&views[i]),"control image view")) {destroy_swapchain();return 0;}
    }
    VkSemaphoreCreateInfo si = {VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (uint32_t i = 0; i < nimages; i++)
        if(!swap_check(vk.vkCreateSemaphore(vkc.device,&si,NULL,&render_done[i]),"present semaphore")) {destroy_swapchain();return 0;}
    if (nd_trace_on()) {
        ++trace_epoch;
        nd_trace_write("swap\t%" PRIu64 "\t%u\t%u\t%d\t%d\t%d", trace_epoch,
                       extent.width, extent.height, (int)format, (int)mode, probe_copy_supported);
    }
    LOG("swapchain %ux%u, %u images, %s", extent.width, extent.height, nimages,
        mode == VK_PRESENT_MODE_MAILBOX_KHR ? "mailbox" : "fifo");
    return 1;
}

static void barrier(VkCommandBuffer cb, VkImage img, VkImageLayout from, VkImageLayout to, VkAccessFlags src,
                    VkAccessFlags dst, VkPipelineStageFlags s0, VkPipelineStageFlags s1) {
    VkImageMemoryBarrier b = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, .srcAccessMask = src, .dstAccessMask = dst,
        .oldLayout = from, .newLayout = to, .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .image = img,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    vk.vkCmdPipelineBarrier(cb, s0, s1, 0, 0, NULL, 0, NULL, 1, &b);
}

// Until the first game frame (and for the null device): a colour that cycles with the frame number.
static VkClearColorValue frame_colour(uint64_t n) {
    float t = (float)(n % 240) / 240.0f * 6.2831853f;
    return (VkClearColorValue){{0.15f + 0.1f * sinf(t), 0.15f + 0.1f * sinf(t + 2.094f), 0.2f + 0.1f * sinf(t + 4.188f), 1}};
}

// ---- output images: written by the replay thread, shown by the present thread
#define OUTS 3
enum { OUT_FREE, OUT_PENDING, OUT_SHOWING, OUT_WRITING, OUT_UNAVAILABLE };
typedef struct {
    VkImage img; VkImageView sampled_view; VkDeviceMemory mem; uint32_t w, h;
    int state;
    uint64_t seq;                // when it was written (newest pending wins)
    VkSemaphore timeline; uint64_t value; int crop[4];
    uint64_t game_frame;         // the replayer's own present number, for the pre-present probe
    uint64_t ready_ns;           // host handoff time, not GPU completion
    int lum_sample;
} out_t;
static out_t g_out[OUTS];
static uint64_t g_out_seq;       // under mu

static int tracing(const out_t *o) {
    return trace_present && o && o->game_frame <= 16384;
}

// Caller holds mu. Keep the producer timeline intact until output_copy_done succeeds.
static void discard_pending(out_t *o, const char *reason) {
    if (tracing(o)) fprintf(stderr, "[totk-drop] %llu %s\n", (unsigned long long)o->game_frame, reason);
    o->state = OUT_FREE;
}

static uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags want) {
    for (uint32_t i = 0; i < vkc.memory.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (vkc.memory.memoryTypes[i].propertyFlags & want) == want) return i;
    return UINT32_MAX;
}

int vkp_active(void) { return swapchain != VK_NULL_HANDLE || g_window != NULL; }

// A newer frame can supersede an output before the GPU has finished the copy into it. Neither overwriting
// that image nor destroying it for a new size is safe until its producer retires.
static int output_copy_done(const out_t *o) {
    if (!o->value) return 1;
    VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
                              .pSemaphores = &o->timeline, .pValues = &o->value};
    VkResult r = vk.vkWaitSemaphores(vkc.device, &wi, 0);
    return r != VK_TIMEOUT && vk_check(r, "output copy completion");
}

int vkp_out_acquire(uint32_t w, uint32_t h, VkImage *image) {
    pthread_mutex_lock(&mu);
    int pick = -1;
    for (int i = 0; i < OUTS && pick < 0; i++)
        if (g_out[i].state == OUT_FREE && output_copy_done(&g_out[i])) pick = i;
    if (pick < 0)   // none free: overwrite the oldest completed pending output that has not been shown
        for (int i = 0; i < OUTS; i++)
            if (g_out[i].state == OUT_PENDING && (pick < 0 || g_out[i].seq < g_out[pick].seq) && output_copy_done(&g_out[i])) pick = i;
    uint64_t replaced = 0;
    if (pick >= 0) {
        if (g_out[pick].state == OUT_PENDING) {
            replaced = g_out[pick].game_frame;
            discard_pending(&g_out[pick], "reuse");
        }
        g_out[pick].state = OUT_WRITING;
        g_out[pick].value = 0;
    }
    pthread_mutex_unlock(&mu);
    if (replaced) ND_TRACE("drop\t%" PRIu64 "\toverwritten", replaced);
    if (pick < 0) return -1;
    out_t *o = &g_out[pick];
    if (o->img && (o->w != w || o->h != h)) {   // free: no present work uses it
        if(o->sampled_view) vk.vkDestroyImageView(vkc.device,o->sampled_view,NULL);
        o->sampled_view=VK_NULL_HANDLE;
        vk.vkDestroyImage(vkc.device, o->img, NULL);
        vk.vkFreeMemory(vkc.device, o->mem, NULL);
        o->img = VK_NULL_HANDLE;
    }
    if (!o->img) {
        VkImageCreateInfo ci = {VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D, .format = VK_FORMAT_B8G8R8A8_UNORM,
            .extent = {w, h, 1}, .mipLevels = 1, .arrayLayers = 1, .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED};
        VkMemoryRequirements req;
        if (!vk_check(vk.vkCreateImage(vkc.device, &ci, NULL, &o->img), "output image")) goto fail;
        vk.vkGetImageMemoryRequirements(vkc.device, o->img, &req);
        VkMemoryAllocateInfo ai = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                                   .memoryTypeIndex = memory_type(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)};
        if (!vk_check(vk.vkAllocateMemory(vkc.device, &ai, NULL, &o->mem), "output memory")) {
            vk.vkDestroyImage(vkc.device, o->img, NULL);
            o->img = VK_NULL_HANDLE;
            goto fail;
        }
        vk.vkBindImageMemory(vkc.device, o->img, o->mem, 0);
        VkImageViewCreateInfo vi={VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,.image=o->img,.viewType=VK_IMAGE_VIEW_TYPE_2D,
            .format=VK_FORMAT_B8G8R8A8_UNORM,.components={VK_COMPONENT_SWIZZLE_IDENTITY,VK_COMPONENT_SWIZZLE_IDENTITY,VK_COMPONENT_SWIZZLE_IDENTITY,VK_COMPONENT_SWIZZLE_ONE},
            .subresourceRange={VK_IMAGE_ASPECT_COLOR_BIT,0,1,0,1}};
        // A failed optional view keeps the original bilinear path usable.
        if(vk.vkCreateImageView(vkc.device,&vi,NULL,&o->sampled_view)!=VK_SUCCESS) o->sampled_view=VK_NULL_HANDLE;
        o->w = w; o->h = h;
    }
    *image = o->img;
    return pick;
fail:
    pthread_mutex_lock(&mu);
    o->state = OUT_FREE;
    pthread_mutex_unlock(&mu);
    return -1;
}

void vkp_out_ready(int slot, VkSemaphore timeline, uint64_t value, const int crop[4], uint64_t game_frame,
                   int lum_sample) {
    pthread_mutex_lock(&mu);
    out_t *o = &g_out[slot];
    o->timeline = timeline; o->value = value; o->seq = ++g_out_seq; o->state = OUT_PENDING;
    o->game_frame = game_frame;
    o->ready_ns = tracing(o) ? SDL_GetTicksNS() : 0;
    colour_pending = 0;
    o->lum_sample = lum_sample;
    if (crop) memcpy(o->crop, crop, sizeof o->crop); else memset(o->crop, 0, sizeof o->crop);
    uint64_t skipped[OUTS], seq = o->seq;
    int count = 0;
    for (int i = 0; i < OUTS; i++) {   // older pending frames are never shown
        if (i != slot && g_out[i].state == OUT_PENDING && g_out[i].seq < seq) {
            skipped[count++] = g_out[i].game_frame;
            g_out[i].state = OUT_FREE;
        }
    }
    frames_in++;
    uint64_t ready = nd_trace_on() ? nd_trace_ns() : 0;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mu);
    // Copy all identifiers under mu. The slot may already have been presented or reused here.
    if (nd_trace_on()) {
        nd_trace_write("ready\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%d", game_frame, seq, ready, lum_sample);
        for (int i = 0; i < count; i++) nd_trace_write("drop\t%" PRIu64 "\tsuperseded", skipped[i]);
    }
}

// Only for exits before a WSI call. A fence error after a call is a separate observation.
static int no_present(const out_t *out, const char *stage, int result) {
    ND_TRACE("skip\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%s\t%d",
             out ? out->game_frame : UINT64_C(0), out ? out->seq : UINT64_C(0), trace_epoch, stage, result);
    return 0;
}

// Caller holds mu. Publishing a frame supersedes all other pending pictures.
static int take_output(void) {
    for (int i = 0; i < OUTS; i++) {
        if (g_out[i].state != OUT_PENDING) continue;
        g_out[i].state = OUT_SHOWING;
        return i;
    }
    return -1;
}

typedef struct {
    uint64_t outstanding, prior_ns, copy_ns;
} stage_times;

// mtl_present puts the output copy in its own submission. Observe the signal just
// before that submission and then its own signal, after releasing the queue lock.
// These are host observations (including wakeup time), not GPU execution timestamps.
// Never retire an output here. The presentation fence still owns the final read.
static int trace_producer(const out_t *out, uint64_t start, stage_times *times) {
    uint64_t done;
    if (!out->value || !out->timeline ||
        vk.vkGetSemaphoreCounterValue(vkc.device, out->timeline, &done) != VK_SUCCESS) return 0;
    uint64_t target = out->value - 1;
    VkSemaphoreWaitInfo wi = {VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1,
                              .pSemaphores = &out->timeline, .pValues = &target};
    times->outstanding = done < out->value ? out->value - done : 0;
    uint64_t prior = start;
    if (done < target) {
        if (vk.vkWaitSemaphores(vkc.device, &wi, 100000000ULL) != VK_SUCCESS) return 0;
        prior = SDL_GetTicksNS();
    }
    times->prior_ns = prior - start;
    target = out->value;
    if (done < target && vk.vkWaitSemaphores(vkc.device, &wi, 100000000ULL) != VK_SUCCESS) return 0;
    times->copy_ns = done < target ? SDL_GetTicksNS() - prior : 0;
    return 1;
}

// One window frame: the selected game frame (out, may be NULL: the cycling colour).
static int present_one(uint64_t n, unsigned slot, out_t *out) {
    int trace = tracing(out);
    uint64_t frame_begin = trace ? SDL_GetTicksNS() : 0;
    if (atomic_exchange(&resized, 0) || !swapchain) {
        VkResult retire = vk.vkWaitForFences(vkc.device, FRAMES, in_flight, VK_TRUE, UINT64_MAX);
        if (!vk_check(retire, "swapchain retirement")) return no_present(out, "swap-retire", retire);
        destroy_swapchain();
        if (!create_swapchain()) return no_present(out, "no-swapchain", 0);
    }
    VkResult retire = vk.vkWaitForFences(vkc.device, 1, &in_flight[slot], VK_TRUE, UINT64_MAX);
    if (!vk_check(retire, "present slot retirement")) return no_present(out, "slot-retire", retire);
    uint32_t idx;
    uint64_t acquire = trace ? SDL_GetTicksNS() : 0;
    VkResult acquire_result = vk.vkAcquireNextImageKHR(vkc.device, swapchain, UINT64_MAX, image_ready[slot], VK_NULL_HANDLE, &idx);
    uint64_t acquired = trace ? SDL_GetTicksNS() : 0;
    if (acquire_result != VK_SUCCESS && acquire_result != VK_SUBOPTIMAL_KHR) {
        if (acquire_result == VK_ERROR_OUT_OF_DATE_KHR) atomic_store(&resized, 1);
        else vk_check(acquire_result, "vkAcquireNextImageKHR");
        return no_present(out, "acquire", acquire_result);
    }
    VkResult r = acquire_result;
    vk.vkResetFences(vkc.device, 1, &in_flight[slot]);
    VkCommandBuffer cb = cmd[slot];
    vk.vkResetCommandBuffer(cb, 0);
    VkCommandBufferBeginInfo bi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                   .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vk.vkBeginCommandBuffer(cb, &bi);
    barrier(cb, images[idx], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0,
            VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkClearColorValue c = out ? (VkClearColorValue){{0, 0, 0, 1}} : frame_colour(n);   // bars around the game picture
    VkImageSubresourceRange range = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vk.vkCmdClearColorImage(cb, images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &range);
    int via_fsr = 0, probed = 0;
    if (out) {
        // source rectangle: the game's crop (NVN WindowCrop; 0 size = the whole texture)
        VkRect2D visible = vkp_visible_rect(out->w, out->h, out->crop);
        int sx = visible.offset.x, sy = visible.offset.y;
        int sw = (int)visible.extent.width, sh = (int)visible.extent.height;
        double scale = (double)extent.width / sw < (double)extent.height / sh ? (double)extent.width / sw : (double)extent.height / sh;
        int dw = (int)(sw * scale + 0.5), dh = (int)(sh * scale + 0.5);
        int dx = ((int)extent.width - dw) / 2, dy = ((int)extent.height - dh) / 2;
        barrier(cb, images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
        VkImageBlit b = {{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{sx, sy, 0}, {sx + sw, sy + sh, 1}},
                         {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{dx, dy, 0}, {dx + dw, dy + dh, 1}}};
        int crop[4]={sx,sy,sw,sh};
        via_fsr = nd_fsr_record(cb,out->img,out->sampled_view,out->w,out->h,crop,images[idx],dx,dy,(uint32_t)dw,(uint32_t)dh);
        if (!via_fsr)
            vk.vkCmdBlitImage(cb, out->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, images[idx],
                             VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &b, VK_FILTER_LINEAR);
        if (probe_copy_supported) {
            VkRect2D shown = {{dx, dy}, {(uint32_t)dw, (uint32_t)dh}};
            probed = nd_probe_record(cb, images[idx], slot, out->game_frame, out->lum_sample, visible, shown);
        }
    }
    if (!probed)
        barrier(cb, images[idx], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    nd_control_draw(cb,views[idx],format,extent.width,extent.height);
    barrier(cb, images[idx], VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, 0, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT);
    vk.vkEndCommandBuffer(cb);
    // wait for the swapchain image and, with a game frame, for the replayer's copy into the output image
    VkSemaphoreSubmitInfo waits[2] = {
        {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = image_ready[slot], .stageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT},
        {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = out ? out->timeline : VK_NULL_HANDLE, .value = out ? out->value : 0,
         .stageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT}};
    VkSemaphoreSubmitInfo sig = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = render_done[idx],
                                 .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT};
    VkCommandBufferSubmitInfo cbi = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = cb};
    VkSubmitInfo2 si = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .waitSemaphoreInfoCount = out ? 2u : 1u, .pWaitSemaphoreInfos = waits,
                        .commandBufferInfoCount = 1, .pCommandBufferInfos = &cbi, .signalSemaphoreInfoCount = 1,
                        .pSignalSemaphoreInfos = &sig};
    VkPresentInfoKHR pi = {VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .waitSemaphoreCount = 1,
                           .pWaitSemaphores = &render_done[idx], .swapchainCount = 1, .pSwapchains = &swapchain,
                           .pImageIndices = &idx};
    int trace_wsi = nd_trace_on();
    uint64_t call = 0, end = 0;
    uint64_t lock = trace ? SDL_GetTicksNS() : 0;
    vk_queue_lock();   // the replayer submits on the same queue
    uint64_t locked = trace ? SDL_GetTicksNS() : 0;
    VkResult s = vk.vkQueueSubmit2(vkc.queue, 1, &si, in_flight[slot]);
    if (s == VK_SUCCESS) {
        if (trace_wsi) {
            call = ++trace_call;
            frame_begin = nd_trace_ns();
        }
        r = vk.vkQueuePresentKHR(vkc.queue, &pi);
        if (trace_wsi) end = nd_trace_ns();
    }
    vk_queue_unlock();
    if (!vk_check(s, "vkQueueSubmit2")) return no_present(out, "submit", s);
    uint64_t queued_ns = trace ? SDL_GetTicksNS() : 0;
    stage_times stages = {0};
    int measured = trace && trace_stages && trace_producer(out, queued_ns, &stages);
    int queued = r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR;
    if (call) {
        // These bound the host API call, not the scanout or even the time of acceptance.
        uint64_t ticket = out ? out->game_frame : 0, seq = out ? out->seq : 0;
#ifdef __linux__
        static int anchored;
        if (ticket && !anchored) {
            uint64_t before = nd_trace_ns();
            uint64_t wall = trace_clock(CLOCK_REALTIME);
            uint64_t after = nd_trace_ns();
            if (before && wall && after >= before) {
                nd_trace_write("anchor\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64,
                               call, ticket, before, wall, after);
                anchored = 1;
            } else {
                nd_trace_write("anchor-miss\t%" PRIu64 "\t%" PRIu64, call, ticket);
            }
        }
#endif
        nd_trace_write("wsi\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%" PRIu64 "\t%u\t%d\t%" PRIu64
                       "\t%" PRIu64 "\t%d\t%d\t%d\t%d", call, trace_epoch, seq, ticket, idx,
                       (int)acquire_result, frame_begin, end, (int)r, queued, via_fsr, probed);
    }
    // The graphics submit can still be reading the output even if queuing the present failed.
    if (out) {
        VkResult complete = vk.vkWaitForFences(vkc.device, 1, &in_flight[slot], VK_TRUE, UINT64_MAX);
        if (!vk_check(complete, "output presentation completion")) {
            pthread_mutex_lock(&mu);
            out->state = OUT_UNAVAILABLE;
            pthread_mutex_unlock(&mu);
            ND_TRACE("fence-error\t%" PRIu64 "\t%d", call, (int)complete);
            return 0;
        }
        out->value = 0;   // this submit waited for the producer, and the consumer has now retired too
    }
    if (trace) {
        uint64_t elapsed = SDL_GetTicksNS() - queued_ns;
        // Ticket, present result, queue-return time, pending age, acquire, queue lock,
        // submit+present and completion wait (microseconds). Not panel scan-out times.
        fprintf(stderr, "[totk-flow] %llu %d %llu %llu %llu %llu %llu %llu\n",
                (unsigned long long)out->game_frame, (int)r, queued_ns / 1000ULL,
                out->ready_ns ? (frame_begin - out->ready_ns) / 1000ULL : 0,
                (acquired - acquire) / 1000ULL, (locked - lock) / 1000ULL,
                (queued_ns - locked) / 1000ULL, elapsed / 1000ULL);
        if (trace_stages)
            fprintf(stderr, "[totk-stage] %llu %d %llu %llu %llu\n",
                    (unsigned long long)out->game_frame, measured, (unsigned long long)stages.outstanding,
                    stages.prior_ns / 1000ULL, stages.copy_ns / 1000ULL);
    }
    if (probed) nd_probe_finish(slot, via_fsr, queued, call);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) atomic_store(&resized, 1);
    else if (r != VK_SUCCESS) { vk_check(r, "vkQueuePresentKHR"); return 0; }
    atomic_fetch_add(&presented, 1);
    return 1;
}

static void *present_thread(void *unused) {
    (void)unused;
    unsigned slot = 0;
    for (;;) {
        pthread_mutex_lock(&mu);
        // A pending image can be reclaimed by the writer before we wake. A notification
        // alone must never turn into a blank frame.
        int pick;
        while ((pick = take_output()) < 0 && !colour_pending)
            pthread_cond_wait(&cv, &mu);
        uint64_t shown = frames_in;
        colour_pending = 0;
        pthread_mutex_unlock(&mu);
        if (present_one(shown, slot, pick >= 0 ? &g_out[pick] : NULL)) slot = (slot + 1) % FRAMES;
        else if (pick >= 0 && tracing(&g_out[pick]))
            fprintf(stderr, "[totk-drop] %llu error\n", (unsigned long long)g_out[pick].game_frame);
        if (pick >= 0) {
            pthread_mutex_lock(&mu);
            if (g_out[pick].state == OUT_SHOWING) g_out[pick].state = OUT_FREE;
            pthread_mutex_unlock(&mu);
        }
    }
    return NULL;
}

int vkp_init(SDL_Window *window) {
    g_window = window;
    if (!vk_init(window) || !vkc.surface || !create_present_objects()) return 0;
#ifdef __linux__
    pthread_once(&trace_once, trace_init);
#endif
    if (!create_swapchain()) LOG("window has no area yet; swapchain deferred");
    const char *trace = getenv("TOTK_PRESENT_TRACE");
    trace_stages = trace && !strcmp(trace, "stages");
    trace_present = trace_stages || (trace && !strcmp(trace, "1"));
    if (trace_present) LOG("present trace stages=%d limit=16384", trace_stages);
    pthread_t t;
    if (pthread_create(&t, NULL, present_thread, NULL)) { LOG("present thread"); return 0; }
    return 1;
}

void vkp_frame(void) {
    pthread_mutex_lock(&mu);
    colour_pending = 1;
    frames_in++;
    pthread_cond_signal(&cv);
    pthread_mutex_unlock(&mu);
}

void vkp_resized(void) { atomic_store(&resized, 1); }
uint64_t vkp_presented(void) { return atomic_load(&presented); }
uint64_t vkp_frames(void) {
    pthread_mutex_lock(&mu);
    uint64_t n = frames_in;
    pthread_mutex_unlock(&mu);
    return n;
}
