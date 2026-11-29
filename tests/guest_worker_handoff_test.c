// SPDX-License-Identifier: MIT
#define _GNU_SOURCE 1
#include <assert.h>
#include "../src/host/threads.c"

_Noreturn void runtime_fail(const char *message) {
    fprintf(stderr, "%s\n", message);
    abort();
}

uint64_t runtime_now_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

static thr_t background = {
    .handle = 0x1002, .prio = 56, .core = 0, .cur_core = 2,
    .mask = 7, .cv = PTHREAD_COND_INITIALIZER,
};
static thr_t foreground = {
    .handle = 0x1001, .prio = 44, .core = 2, .cur_core = -1,
    .mask = 4, .cv = PTHREAD_COND_INITIALIZER,
};
static pthread_cond_t ready = PTHREAD_COND_INITIALIZER;
static int started;

static void *wait_on_core(void *unused) {
    (void)unused;
    pthread_mutex_lock(&G);
    started = 1;
    pthread_cond_signal(&ready);
    core_take(&foreground);
    assert(foreground.cur_core == 2);
    assert(background.cur_core == -1 && !g_core_owner[0]);
    core_put(&foreground);
    pthread_mutex_unlock(&G);
    return NULL;
}

int main(int argc, char **argv) {
    (void)argv;
    const int enabled = argc == 1;
    assert(setenv("TOTK_GUEST_WORKER_HANDOFF", enabled ? "1" : "0", 1) == 0);
    t_self = &background;
    g_core_owner[2] = &background;
    background.preempt = 1;
    runtime_guest_worker_handoff();
    assert(background.preempt == !enabled && runtime_guest_worker_handoff_count() == 0);
    assert(background.cur_core == 2 && g_core_owner[2] == &background);
    if (!enabled) return 0;

    pthread_t waiter;
    assert(pthread_create(&waiter, NULL, wait_on_core, NULL) == 0);
    pthread_mutex_lock(&G);
    while (!started) pthread_cond_wait(&ready, &G);
    assert(g_core_wait == &foreground && background.preempt);
    pthread_mutex_unlock(&G);

    runtime_guest_worker_handoff();
    assert(pthread_join(waiter, NULL) == 0);
    assert(runtime_guest_worker_handoff_count() == 1 && !g_core_wait);
    assert(background.cur_core == 2 && !background.checkpoint_core);
    assert(g_core_owner[2] == &background && !g_core_owner[0]);
    return 0;
}
