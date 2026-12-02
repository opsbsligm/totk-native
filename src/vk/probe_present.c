#include "probe_present.h"
#include "probe_stats.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PROBE_TAG "[totk-probe] "

// The replay and input threads log to the same file. Write the complete record in one call so its columns stay usable.
static void LOG(const char *format, ...) {
    char line[768] = PROBE_TAG;
    const size_t prefix = sizeof PROBE_TAG - 1;
    const size_t capacity = sizeof line - prefix - 1;
    va_list args;
    va_start(args, format);
    int length = vsnprintf(line + prefix, capacity, format, args);
    va_end(args);
    if (length < 0) return;
    size_t used = prefix + ((size_t)length < capacity ? (size_t)length : capacity - 1);
    line[used++] = '\n';
    (void)write(STDERR_FILENO, line, used);
}

enum { MAX_CELLS = 256, MAX_BYTES = 8 << 20, MAX_FRAMES = 3600, MAX_EVENTS = 8 };

typedef struct {
    VkRect2D source, shown;
    VkDeviceSize offset, bytes;
    uint64_t frame;
} Sample;

static struct {
    NdProbeStats stats;
    NdProbeCell cells[MAX_CELLS];
    Sample pending[ND_PROBE_SLOTS];
    Sample previous;
    unsigned step, remaining, dropped;
    uint64_t from;
    VkDeviceSize capacity, span;
    VkBuffer buffer;
    VkDeviceMemory memory;
    const uint8_t *mapped;
    int coherent, bgra, unavailable, paired;
} probe;

static int positive_uint(const char *str, uint64_t max, uint64_t *value, const char **end) {
    if (*str < '0' || *str > '9') return 0;
    char *tail;
    errno = 0;
    unsigned long long n = strtoull(str, &tail, 10);
    if (errno || !n || n > max) return 0;
    *value = n;
    *end = tail;
    return 1;
}

static int env_uint(const char *name, uint64_t max, uint64_t *value) {
    const char *str = getenv(name), *end;
    return !str || (positive_uint(str, max, value, &end) && !*end);
}

int nd_probe_enable(VkFormat format, VkImageUsageFlags supported, VkExtent2D extent) {
    static int parsed;
    if (!parsed) {
        parsed = 1;
        const char *option = getenv("TOTK_PRESENT_PROBE"), *end;
        if (!option || !*option) return 0;
        uint64_t cols, rows, step = 2, frames = 1200, from = 1;
        const char *jump = getenv("TOTK_PRESENT_PROBE_JUMP");
        const char *start = getenv("TOTK_PRESENT_PROBE_FROM");
        probe.paired = start && !strcmp(start, "paired");
        char *jump_end = NULL;
        double threshold = jump ? strtod(jump, &jump_end) : 0.004;
        if (!positive_uint(option, MAX_CELLS, &cols, &end) || *end != 'x' ||
            !positive_uint(end + 1, MAX_CELLS / cols, &rows, &end) ||
            (*end == ':' && !positive_uint(end + 1, 16, &step, &end)) || *end ||
            !env_uint("TOTK_PRESENT_PROBE_FRAMES", MAX_FRAMES, &frames) ||
            (!probe.paired && !env_uint("TOTK_PRESENT_PROBE_FROM", UINT64_MAX, &from)) ||
            !(threshold > 0 && threshold <= 1) || (jump_end && *jump_end)) {
            LOG("invalid present probe options; disabled");
            return 0;
        }
        probe.step = (unsigned)step;
        probe.remaining = (unsigned)frames;
        probe.from = from;
        probe.stats = (NdProbeStats){.cells = probe.cells, .count = (unsigned)(cols * rows),
                                    .cols = (unsigned)cols, .rows = (unsigned)rows,
                                    .threshold = threshold, .edge_threshold = threshold / 5.0};
        LOG("armed %ux%u step=%u frames=%u paired=%d from=%llu jump=%.6f edge_jump=%.6f", probe.stats.cols,
            probe.stats.rows, probe.step, probe.remaining, probe.paired, (unsigned long long)probe.from, threshold,
            probe.stats.edge_threshold);
    }
    if (!probe.remaining) return 0;
    probe.bgra = format == VK_FORMAT_B8G8R8A8_UNORM || format == VK_FORMAT_B8G8R8A8_SRGB;
    if (!(supported & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) ||
        (!probe.bgra && format != VK_FORMAT_R8G8B8A8_UNORM && format != VK_FORMAT_R8G8B8A8_SRGB)) {
        LOG("swapchain readback unsupported: usage=%#x format=%d", supported, format);
        return 0;
    }
    uint64_t pixels = (uint64_t)extent.width * extent.height;
    probe.capacity = pixels > MAX_BYTES / 4 ? MAX_BYTES : pixels * 4;
    return 1;
}

static uint32_t memory_type(uint32_t bits, VkMemoryPropertyFlags flags) {
    for (uint32_t i = 0; i < vkc.memory.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (vkc.memory.memoryTypes[i].propertyFlags & flags) == flags) return i;
    return UINT32_MAX;
}

static int allocate(void) {
    const VkDeviceSize atom = vkc.props.limits.nonCoherentAtomSize;
    probe.span = (probe.capacity + atom - 1) / atom * atom;
    VkBufferCreateInfo info = {VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = probe.span * ND_PROBE_SLOTS,
                               .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    if (vk.vkCreateBuffer(vkc.device, &info, NULL, &probe.buffer) != VK_SUCCESS) return 0;
    VkMemoryRequirements req;
    vk.vkGetBufferMemoryRequirements(vkc.device, probe.buffer, &req);
    const VkMemoryPropertyFlags cached = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    uint32_t type = memory_type(req.memoryTypeBits, cached | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (type == UINT32_MAX) type = memory_type(req.memoryTypeBits, cached);
    if (type == UINT32_MAX) return 0;
    probe.coherent = !!(vkc.memory.memoryTypes[type].propertyFlags & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    VkMemoryAllocateInfo alloc = {VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
                                  .memoryTypeIndex = type};
    void *mapped;
    if (vk.vkAllocateMemory(vkc.device, &alloc, NULL, &probe.memory) != VK_SUCCESS ||
        vk.vkBindBufferMemory(vkc.device, probe.buffer, probe.memory, 0) != VK_SUCCESS ||
        vk.vkMapMemory(vkc.device, probe.memory, 0, VK_WHOLE_SIZE, 0, &mapped) != VK_SUCCESS) return 0;
    probe.mapped = mapped;
    LOG("staging %llu KiB per slot (%s)", (unsigned long long)(probe.span / 1024),
        probe.coherent ? "coherent" : "non-coherent");
    return 1;
}

static void free_staging(void) {
    if (probe.mapped) vk.vkUnmapMemory(vkc.device, probe.memory);
    if (probe.buffer) vk.vkDestroyBuffer(vkc.device, probe.buffer, NULL);
    if (probe.memory) vk.vkFreeMemory(vkc.device, probe.memory, NULL);
    probe.mapped = NULL;
    probe.buffer = VK_NULL_HANDLE;
    probe.memory = VK_NULL_HANDLE;
}

int nd_probe_record(VkCommandBuffer cb, VkImage image, unsigned slot, uint64_t frame, int lum_sample,
                    VkRect2D source, VkRect2D shown) {
    if (!probe.remaining || probe.unavailable || frame < probe.from || (probe.paired && !lum_sample) ||
        slot >= ND_PROBE_SLOTS) return 0;
    probe.pending[slot].frame = 0;
    if (!shown.extent.width || !shown.extent.height) return 0;
    uint64_t pixels = (uint64_t)shown.extent.width * shown.extent.height;
    if (pixels > probe.capacity / 4) {
        if (!probe.dropped++) LOG("picture %ux%u exceeds readback budget", shown.extent.width, shown.extent.height);
        probe.previous.frame = 0;
        return 0;
    }
    if (!probe.mapped && !allocate()) {
        free_staging();
        probe.unavailable = 1;
        LOG("cached staging allocation failed; readback disabled for this swapchain");
        return 0;
    }

    Sample sample = {.source = source, .shown = shown, .frame = frame,
                     .offset = slot * probe.span, .bytes = pixels * 4};
    VkImageMemoryBarrier2 change = {
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT, .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1},
    };
    VkDependencyInfo order = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1,
                              .pImageMemoryBarriers = &change};
    vk.vkCmdPipelineBarrier2(cb, &order);

    VkBufferImageCopy copy = {
        .bufferOffset = sample.offset, .imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1},
        .imageOffset = {shown.offset.x, shown.offset.y, 0},
        .imageExtent = {shown.extent.width, shown.extent.height, 1},
    };
    vk.vkCmdCopyImageToBuffer(cb, image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, probe.buffer, 1, &copy);

    VkBufferMemoryBarrier2 ready = {
        .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COPY_BIT, .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED, .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .buffer = probe.buffer, .offset = sample.offset, .size = sample.bytes,
    };
    change.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    change.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT | VK_ACCESS_2_TRANSFER_READ_BIT;
    change.dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
    change.dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    change.oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    change.newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    order.bufferMemoryBarrierCount = 1;
    order.pBufferMemoryBarriers = &ready;
    vk.vkCmdPipelineBarrier2(cb, &order);
    probe.pending[slot] = sample;
    probe.remaining--;
    return 1;
}

typedef struct {
    uint64_t frame;
    unsigned events;
    char changes[MAX_CELLS + 1];
} Report;

static void report_event(void *context, unsigned cell, const NdProbeEvent *event) {
    Report *report = context;
    report->changes[cell] = event->jumped ? (event->to > event->from ? '+' : '-') :
                            event->sharp_jumped ? 'e' : 'r';
    if (report->events++ >= MAX_EVENTS) return;
    LOG("game=%llu cell=%u/%u rgb=%.6f->%.6f edge=%.6f->%.6f jump=%d edge_jump=%d repeat=%d",
        (unsigned long long)report->frame, cell % probe.stats.cols, cell / probe.stats.cols,
        event->from, event->to, event->sharp_from, event->sharp_to, event->jumped, event->sharp_jumped, event->repeated);
}

static int equal_rect(VkRect2D a, VkRect2D b) {
    return a.offset.x == b.offset.x && a.offset.y == b.offset.y &&
           a.extent.width == b.extent.width && a.extent.height == b.extent.height;
}

static void finish_budget(void) {
    if (!probe.remaining)
        LOG("budget complete: sampled=%u dropped=%u multi_cell_frames=%u",
            probe.stats.measured, probe.dropped, probe.stats.joint_frames);
}

void nd_probe_finish(unsigned slot, int fsr, int queued) {
    Sample sample = probe.pending[slot];
    probe.pending[slot].frame = 0;
    if (!sample.frame) return;
    if (!queued) {
        probe.dropped++;
        probe.previous.frame = 0;
        finish_budget();
        return;
    }
    if (!probe.coherent) {
        VkDeviceSize atom = vkc.props.limits.nonCoherentAtomSize;
        VkMappedMemoryRange range = {VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE, .memory = probe.memory,
                                     .offset = sample.offset, .size = (sample.bytes + atom - 1) / atom * atom};
        VkResult result = vk.vkInvalidateMappedMemoryRanges(vkc.device, 1, &range);
        if (result != VK_SUCCESS) {
            if (!probe.dropped) LOG("invalidate staging failed: %d", result);
            probe.dropped++;
            probe.previous.frame = 0;
            finish_budget();
            return;
        }
    }
    uint64_t previous = probe.previous.frame;
    if (!previous || !equal_rect(sample.source, probe.previous.source) || !equal_rect(sample.shown, probe.previous.shown)) {
        memset(probe.cells, 0, sizeof probe.cells);
        previous = 0;
        LOG("game=%llu crop=%d:%d:%u:%u shown=%d:%d:%u:%u", (unsigned long long)sample.frame,
            sample.source.offset.x, sample.source.offset.y, sample.source.extent.width, sample.source.extent.height,
            sample.shown.offset.x, sample.shown.offset.y, sample.shown.extent.width, sample.shown.extent.height);
    }
    Report report = {.frame = sample.frame};
    memset(report.changes, '.', probe.stats.count);
    uint32_t width = sample.shown.extent.width, height = sample.shown.extent.height;
    nd_probe_scan(probe.mapped + sample.offset, (size_t)width * 4, width, height, probe.bgra, probe.step,
                  &probe.stats, sample.frame, report_event, &report);
    LOG("game=%llu previous=%llu path=%s max_rgb=%.6f cell=%u max_edge=%.6f cell=%u events=%u changes=%s",
        (unsigned long long)sample.frame, (unsigned long long)previous, fsr ? "fsr" : "blit", probe.stats.frame_jump,
        probe.stats.frame_jump_cell, probe.stats.frame_edge_jump, probe.stats.frame_edge_cell, report.events,
        report.changes);
    probe.previous = sample;
    finish_budget();
}

void nd_probe_reset(void) {
    free_staging();
    memset(probe.pending, 0, sizeof probe.pending);
    probe.previous.frame = 0;
    probe.unavailable = 0;
}
