// Private, bounded Linux diagnostics. No extra GPU work and no change to the frame timing TSV.
#pragma once
#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __linux__
#include <stdatomic.h>
extern _Atomic int nd_present_trace_active;
static inline int nd_trace_on(void) {
    return atomic_load_explicit(&nd_present_trace_active, memory_order_acquire);
}
uint64_t nd_trace_ns(void); // CLOCK_MONOTONIC; zero is invalid, never substitute another clock
void nd_trace_write(const char *format, ...) __attribute__((format(printf, 1, 2)));
#else
static inline int nd_trace_on(void) { return 0; }
static inline uint64_t nd_trace_ns(void) { return 0; }
static inline void nd_trace_write(const char *format, ...) { (void)format; }
#endif

#define ND_TRACE(...) do { if (nd_trace_on()) nd_trace_write(__VA_ARGS__); } while (0)

// Both observations use the same units. Keep the integer numerator: mean = sum / (765 * w * h).
// Both RGBA8 and BGRA8 put alpha last. The caller bounds the rectangle to its mapped copy.
static inline uint64_t nd_trace_rgb(const uint8_t *p, size_t stride, uint32_t w, uint32_t h) {
    uint64_t sum = 0;
    for (uint32_t y = 0; y < h; y++) {
        const uint8_t *q = p + y * stride;
        for (uint32_t x = 0; x < w; x++, q += 4) sum += q[0] + q[1] + q[2];
    }
    return sum;
}
