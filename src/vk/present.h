// Window presentation through Vulkan: the swapchain and a present thread. The replayer (src/gfx/backend_vk.c) copies
// each frame the game presents into one of three output images; the present thread shows the newest one, scaled to
// the window with the game's aspect ratio. Until the first game frame, a colour cycling per frame shows that frames
// arrive.
#pragma once
#include <stdint.h>

#include "vk.h"

typedef struct SDL_Window SDL_Window;

int vkp_init(SDL_Window *window);   // 1 = ready; on failure logs why and returns 0 (the game runs without a picture)
void vkp_frame(void);               // the game presented a frame without a picture (null device): count it, cycle colour
void vkp_resized(void);             // the window changed size: the swapchain is rebuilt before the next present
uint64_t vkp_presented(void);       // frames shown so far
uint64_t vkp_frames(void);          // frames the game presented so far
int vkp_active(void);               // a window with a swapchain is there (else the replayer skips the copy)

static inline VkRect2D vkp_visible_rect(uint32_t width, uint32_t height, const int crop[4]) {
    if (crop && crop[0] >= 0 && crop[1] >= 0 && crop[2] > 0 && crop[3] > 0 &&
        (uint64_t)crop[0] + crop[2] <= width && (uint64_t)crop[1] + crop[3] <= height)
        return (VkRect2D){{crop[0], crop[1]}, {(uint32_t)crop[2], (uint32_t)crop[3]}};
    return (VkRect2D){{0, 0}, {width, height}};
}

static inline VkRect2D vkp_copy_rect(uint32_t width, uint32_t height, const int crop[4]) {
    VkRect2D rect = vkp_visible_rect(width, height, crop);
    // Keep the original image extent and coordinates. The linear blit and FSR EASU read neighbouring
    // texels outside the visible rectangle. EASU's gather footprint reaches two texels from the
    // floored coordinate, with some extra margin needed for the first output pixel and rounding.
    const uint32_t border = 4;
    uint32_t x = (uint32_t)rect.offset.x, y = (uint32_t)rect.offset.y;
    uint32_t right = width - x - rect.extent.width, bottom = height - y - rect.extent.height;
    uint32_t left_pad = x < border ? x : border, top_pad = y < border ? y : border;
    rect.offset.x -= (int32_t)left_pad;
    rect.offset.y -= (int32_t)top_pad;
    rect.extent.width += left_pad + (right < border ? right : border);
    rect.extent.height += top_pad + (bottom < border ? bottom : border);
    return rect;
}

// Output images (replay thread): acquire one of width x height (B8G8R8A8_UNORM, created / resized here), record the
// copy of the game's frame into it (layout UNDEFINED -> TRANSFER_DST -> TRANSFER_SRC), then hand it over with the
// timeline value after which the copy is done. -1 = none free (the frame is dropped).
int vkp_out_acquire(uint32_t width, uint32_t height, VkImage *image);
// Pass the game's present number and whether it is in the game-side sampling window.
void vkp_out_ready(int slot, VkSemaphore timeline, uint64_t value, const int crop[4], uint64_t game_frame,
                   int lum_sample);
