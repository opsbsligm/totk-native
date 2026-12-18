#pragma once
#include "vk.h"

#define ND_PROBE_SLOTS 2

// Optional measurement after the final scaling blit and before the control bar.
// TOTK_PRESENT_PROBE=<columns>x<rows>[:<pixel step>]
// TOTK_PRESENT_PROBE_FROM=<game present|paired>, TOTK_PRESENT_PROBE_FRAMES=<sample count>
// "paired" uses the game-side TOTK_LUMBOX_ASYNC sampling window.
// TOTK_PRESENT_PROBE_JUMP=<fraction of full scale>
// The per-frame changes map lists cells in row order: brighter +, darker -, edge-only e, repeat-only r.
int nd_probe_enable(VkFormat format, VkImageUsageFlags supported, VkExtent2D extent);
// On success, records the copy and leaves the image in COLOR_ATTACHMENT_OPTIMAL for the overlay.
// Otherwise it leaves the image in TRANSFER_DST_OPTIMAL.
int nd_probe_record(VkCommandBuffer cb, VkImage image, unsigned slot, uint64_t frame, int lum_sample,
                    VkRect2D source, VkRect2D shown);
// Call after the submission fence signals. queued indicates that WSI accepted the image.
// call is the independent WSI invocation serial (zero if tracing is off), not a game ticket.
void nd_probe_finish(unsigned slot, int fsr, int queued, uint64_t call);
void nd_probe_reset(void);
