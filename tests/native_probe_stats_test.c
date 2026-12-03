/* The pre-present probe's measurement math: a one-frame dimming, a pure re-sharpen, and the grid that has to catch a
   mark wherever it lands. Fed pictures made here, so the reporting is pinned without a GPU, a window, or a game. */
#include "probe_stats.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

enum { W = 64, H = 64, CELLS = 16 };
static uint8_t picture[W * H * 4];
static NdProbeCell history[CELLS];
static NdProbeStats stats;

/* The log lines, counted rather than compared: what matters here is which event fired, and for which cell. */
static struct {
    unsigned jumps, sharp_jumps, repeats, joint;
    int darker;
} seen;

static void reporter(void *context, unsigned cell, const NdProbeEvent *event) {
    (void)context;
    assert(cell < stats.cols * stats.rows);
    seen.jumps += event->jumped != 0;
    seen.sharp_jumps += event->sharp_jumped != 0;
    seen.repeats += event->repeated != 0;
    seen.joint += event->joint != 0;
    seen.darker = event->jumped && event->to < event->from;
}

static void run(uint64_t frame) {
    memset(&seen, 0, sizeof seen);
    nd_probe_scan(picture, W * 4, W, H, 0, 1, &stats, frame, reporter, NULL);
}

static void fill(int level) {
    for (size_t i = 0; i < sizeof picture; i += 4)
        picture[i] = picture[i + 1] = picture[i + 2] = (uint8_t)level, picture[i + 3] = 255;
}

/* Half the picture at another level: a whole cell of a 2x2 grid, and the left half of a 4x4 one. */
static void shade(int level) {
    for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W / 2; x++) {
        uint8_t *pixel = picture + ((size_t)y * W + x) * 4;
        pixel[0] = pixel[1] = pixel[2] = (uint8_t)level;
    }
}

/* Rows alternating between two levels: the mean of their midpoint, with the strongest edges a byte picture can hold. */
static void striped(int level) {
    for (uint32_t y = 0; y < H; y++) for (uint32_t x = 0; x < W; x++) {
        uint8_t *pixel = picture + ((size_t)y * W + x) * 4;
        uint8_t value = (uint8_t)((y + x) & 1 ? level : 0);
        pixel[0] = pixel[1] = pixel[2] = value;
        pixel[3] = 255;
    }
}

int main(void) {
    stats = (NdProbeStats){ .cells = history, .count = CELLS, .cols = 2, .rows = 2,
                            .threshold = 0.02, .edge_threshold = 0.02 };

    /* The first frame can never be a jump: there is nothing to compare it against. */
    fill(128);
    run(10);
    assert(!seen.jumps && !seen.sharp_jumps && !seen.repeats && !seen.joint);
    assert(stats.measured == 1 && stats.frame_jump == 0 && stats.frame_edge_jump == 0);

    /* A one-frame dimming affects two cells on the same measured frame. */
    shade(64);
    run(11);
    assert(seen.jumps == 2 && seen.darker && seen.joint == 1);
    assert(history[0].jumps == 1 && history[2].jumps == 1);
    assert(history[1].jumps == 0 && history[3].jumps == 0);
    assert(stats.joint_frames == 1);
    /* The greatest change in any cell is 64 of 255 code values. */
    assert(stats.frame_jump > 0.250 && stats.frame_jump < 0.252);

    /* Back to the steady picture: this frame is the one from before the previous, which is what a single bad frame
       leaves behind, and the same two cells move again. */
    fill(128);
    run(12);
    assert(seen.jumps == 2 && seen.repeats == 2);
    assert(history[0].repeats == 1 && history[2].repeats == 1 && history[1].repeats == 0);

    /* Nothing to report while the picture holds. */
    run(13);
    assert(!seen.jumps && !seen.sharp_jumps && !seen.repeats);

    /* A different edge pattern with the same mean must trigger only the edge metric. */
    striped(255);
    run(14);
    assert(!seen.jumps);
    assert(seen.sharp_jumps == 4);
    assert(stats.frame_jump < 0.005 && stats.frame_edge_jump > 0.1);
    run(15);
    assert(!seen.jumps && !seen.sharp_jumps && !seen.repeats);

    /* Flat again: the edges go away, which is the same finding the other way round. */
    fill(128);
    run(16);
    assert(!seen.jumps && seen.sharp_jumps == 4);

    /* A change under both thresholds is not an event, but the frame line still carries how close it came, so a clean
       run states how clean rather than only that nothing crossed a number. */
    fill(130);
    run(17);
    assert(!seen.jumps && !seen.sharp_jumps && !seen.repeats);
    assert(stats.frame_jump > 0.005 && stats.frame_jump < 0.02);
    assert(stats.measured == 8);

    /* A non-square grid must map the left half to two columns across all rows. */
    memset(history, 0, sizeof history);
    stats.cols = 4;
    stats.rows = 3;
    stats.joint_frames = 0;
    fill(200);
    nd_probe_scan(picture, W * 4, W, H, 0, 1, &stats, 20, reporter, NULL);
    shade(0);
    memset(&seen, 0, sizeof seen);
    nd_probe_scan(picture, W * 4, W, H, 0, 1, &stats, 21, reporter, NULL);
    assert(seen.jumps == 6 && seen.joint == 1);
    for (unsigned cell = 0; cell < CELLS; cell++)
        assert(history[cell].jumps == (cell < 12 && cell % 4 < 2 ? 1u : 0u));

    puts("pre-present probe math: single-frame dimming, A,B,A repeat, edges without brightness, grid coverage");
    return 0;
}
