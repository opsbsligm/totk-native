// Mean RGB code value and local contrast are measured independently. Neither metric alone identifies a render pass.
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>

typedef struct {
    double mean, sharp;           // the previous frame's values
    uint64_t hash, hash2;         // its pixel content, and the frame before that
    uint64_t frame;               // 0: nothing measured yet, so the first frame cannot be a jump
    unsigned jumps, sharp_jumps, repeats;
    double max_jump, max_sharp_jump;
} NdProbeCell;

typedef struct {
    NdProbeCell *cells;
    unsigned count;               // cells in `cells`, and the reporting limit
    unsigned cols, rows;
    double threshold;             // fraction of full scale (1.0 = 255 levels)
    double edge_threshold;        // the same, for a cell's edge strength
    uint64_t jump_frame;
    unsigned moving, joint_frames;
    unsigned measured;
    // The largest move of this frame, wherever in the grid it was. Reported once per sampled frame, so the log states
    // what the biggest single-frame change was rather than only what crossed a threshold.
    double frame_jump, frame_edge_jump;
    unsigned frame_jump_cell, frame_edge_cell;
} NdProbeStats;

typedef struct {
    int jumped;                   // the brightness moved
    int sharp_jumped;             // its edges moved, independently of brightness
    int repeated;                 // this frame repeats the one before the previous: the odd frame was the last one
    int joint;                    // this jump made a second cell move on the same frame
    double from, to;
    double sharp_from, sharp_to;
} NdProbeEvent;

// Called only for a frame where something happened to a cell.
typedef void (*NdProbeReporter)(void *context, unsigned cell, const NdProbeEvent *event);

static inline uint64_t nd_probe_pixel_hash(uint64_t hash, const uint8_t *pixel, int bgra) {
    hash = (hash ^ pixel[bgra ? 2 : 0]) * 1099511628211ull;
    hash = (hash ^ pixel[1]) * 1099511628211ull;
    return (hash ^ pixel[bgra ? 0 : 2]) * 1099511628211ull;
}

static inline void nd_probe_cell_step(NdProbeStats *stats, unsigned cell, uint64_t frame, double mean,
                                      double sharp, uint64_t hash, NdProbeEvent *out) {
    NdProbeCell *history = &stats->cells[cell];
    memset(out, 0, sizeof *out);
    out->from = history->mean; out->to = mean;
    out->sharp_from = history->sharp; out->sharp_to = sharp;
    if (history->frame) {
        double brightness = mean - history->mean, edges = sharp - history->sharp;
        if (brightness < 0) brightness = -brightness;
        if (edges < 0) edges = -edges;
        if (brightness > stats->frame_jump) stats->frame_jump = brightness, stats->frame_jump_cell = cell;
        if (edges > stats->frame_edge_jump) stats->frame_edge_jump = edges, stats->frame_edge_cell = cell;
        if (brightness >= stats->threshold) {
            out->jumped = 1;
            history->jumps++;
            if (brightness > history->max_jump) history->max_jump = brightness;
            if (stats->jump_frame == frame) stats->moving++;
            else stats->jump_frame = frame, stats->moving = 1;
            if (stats->moving == 2) { stats->joint_frames++; out->joint = 1; }   // called out once per frame
        }
        if (edges >= stats->edge_threshold) {
            out->sharp_jumped = 1;
            history->sharp_jumps++;
            if (edges > history->max_sharp_jump) history->max_sharp_jump = edges;
        }
        if (history->hash2 && hash == history->hash2 && hash != history->hash) {
            out->repeated = 1;
            history->repeats++;
        }
    }
    history->hash2 = history->hash;
    history->hash = hash;
    history->mean = mean;
    history->sharp = sharp;
    history->frame = frame;
}

/* One grid over one copied frame. The grid divides the copied rectangle evenly, so a mark has a cell to land in
   wherever it is; `step` thins the software scan, not the copy. A neighbour used for an edge is read from the picture
   rather than from the cell, so a cell's edge reading at its own left rim matches its neighbour's. */
static inline void nd_probe_scan(const uint8_t *base, size_t stride, uint32_t width, uint32_t height, int bgra,
                                 unsigned step, NdProbeStats *stats, uint64_t frame, NdProbeReporter report,
                                 void *context) {
    if (step < 1) step = 1;
    stats->frame_jump = stats->frame_edge_jump = 0;
    stats->frame_jump_cell = stats->frame_edge_cell = 0;
    NdProbeEvent event;
    for (unsigned cell = 0; cell < stats->cols * stats->rows && cell < stats->count; cell++) {
        unsigned column = cell % stats->cols, row = cell / stats->cols;
        uint32_t x0 = (uint32_t)((uint64_t)column * width / stats->cols);
        uint32_t x1 = (uint32_t)((uint64_t)(column + 1) * width / stats->cols);
        uint32_t y0 = (uint32_t)((uint64_t)row * height / stats->rows);
        uint32_t y1 = (uint32_t)((uint64_t)(row + 1) * height / stats->rows);
        uint64_t light = 0, edges = 0, hash = 14695981039346656037ull;
        unsigned taken = 0, edges_taken = 0;
        for (uint32_t y = y0; y < y1; y += step) {
            const uint8_t *line = base + (size_t)y * stride;
            const uint8_t *above = y ? base + (size_t)(y - 1) * stride : NULL;
            for (uint32_t x = x0; x < x1; x += step) {
                const uint8_t *pixel = line + (size_t)x * 4;
                uint64_t value = pixel[0] + pixel[1] + pixel[2];
                light += value;
                hash = nd_probe_pixel_hash(hash, pixel, bgra);
                taken++;
                uint64_t difference = 0;
                unsigned counted = 0;
                if (x) {   // the pixel to the left is in the copy, so the comparison is real at a cell's left rim
                    const uint8_t *left = pixel - 4;
                    uint64_t was = left[0] + left[1] + left[2];
                    difference += value > was ? value - was : was - value;
                    counted++;
                }
                if (above) {
                    const uint8_t *up_pixel = above + (size_t)x * 4;
                    uint64_t up = (uint64_t)up_pixel[0] + up_pixel[1] + up_pixel[2];
                    difference += value > up ? value - up : up - value;
                    counted++;
                }
                edges += difference;
                edges_taken += counted;
            }
        }
        if (!taken) continue;
        double mean = light / ((double)taken * 3.0 * 255.0);
        double sharp = edges_taken ? edges / ((double)edges_taken * 3.0 * 255.0) : 0;
        nd_probe_cell_step(stats, cell, frame, mean, sharp, hash, &event);
        if (event.jumped || event.sharp_jumped || event.repeated) report(context, cell, &event);
    }
    stats->measured++;
}
