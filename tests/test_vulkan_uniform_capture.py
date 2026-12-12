"""Preserve command order and retire copied uniforms across GPU submissions."""

from pathlib import Path
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class UniformCaptureTest(unittest.TestCase):
    @unittest.skipUnless(sys.platform == 'linux', 'Linux Vulkan replayer')
    def test_cpu_and_descriptor_versions_follow_command_order(self):
        with tempfile.TemporaryDirectory(prefix='totk-ucap-versions-') as folder:
            source = Path(folder) / 'versions.c'
            binary = Path(folder) / 'versions'
            source.write_text(r'''
#include <assert.h>
#include "gfx/vkb_ucap.c"

static uint64_t seq;
static int recording;
static uint8_t ring[4][512];
static unsigned uploads;
void plat_fatal_notice(void) { abort(); }
int vkb_worker(void) { return 0; }
int vkb_slot(void) { return 0; }
uint64_t vkb_seq(void) { return seq; }
uint64_t mtl_last_fence(void) { return 7; }
int vkb_mt_recording(void) { return recording; }
void *vkb_ring_alloc(VkDeviceSize n, VkDeviceSize align, VkBuffer *buf, VkDeviceSize *off) {
    assert(uploads < 4 && n <= sizeof ring[0] && align == 256);
    *buf = (VkBuffer)(uintptr_t)(uploads + 1);
    *off = 0;
    return ring[uploads++];
}
static void expect(uint64_t at, const char *want) {
    uint8_t cpu[8];
    VkBuffer buf;
    VkDeviceSize offset;
    seq = at;
    vkb_ucap_read(256, cpu, sizeof cpu);
    assert(!memcmp(cpu, want, sizeof cpu));
    assert(vkb_ucap_range(256, sizeof cpu, &buf, &offset));
    const uint8_t *bytes = buf ? ring[(uintptr_t)buf - 1] : g_ubytes;
    assert(!memcmp(bytes + offset, want, sizeof cpu));
}
int main(int argc, char **argv) {
    unsetenv("TOTK_UBO_SNAPSHOT");
    unsetenv("TOTK_VK_UB_KEEP");
    _Alignas(16) uint8_t live[] = "abcdefgh";
    uint8_t readback[8];
    uint64_t base = (uintptr_t)live;
    seq = 10;
    int enabled = argc == 1;
    if (!enabled) setenv(argv[1], "0", 1);
    assert(!vkb_ucap_update(base, 8, (const uint8_t *)"12345678"));
    seq = 11;
    vkb_ucap_read(base, readback, 8);
    if (!enabled) {
        assert(!memcmp(readback, "abcdefgh", 8));
        assert(!g_ninl);
    } else {
        assert(!memcmp(readback, "12345678", 8));
        // A later GPU store makes only its own bytes unknown. An older inline
        // update must not hide them, even when workers read out of order.
        vkb_ucap_drop(base + 2, 4);
        seq = 12;
        vkb_ucap_read(base, readback, 8);
        assert(!memcmp(readback, "12cdef78", 8));
        assert(!vkb_ucap_update(base, 4, (const uint8_t *)"ABCD"));
        seq = 13;
        vkb_ucap_read(base, readback, 8);
        assert(!memcmp(readback, "ABCDef78", 8));
        seq = 11;
        vkb_ucap_read(base, readback, 8);
        assert(!memcmp(readback, "12345678", 8));
    }
    reconcile_pending(0, 8, NULL, NULL);
    free(g_pend);
    g_pend = NULL; g_cappend = 0;
    if (!enabled) return 0;
    // The first omitted entry must stop old values leaking into later CPU reads.
    seq = 14;
    while (g_ninl < INLINE_MAX)
        assert(inl_add(base + 8, 1, NULL, -1) >= 0);
    assert(inl_add(base, 8, NULL, -1) == -1);
    seq = 15;
    vkb_ucap_read(base, readback, 8);
    assert(!memcmp(readback, "abcdefgh", 8));
    seq = 13;
    vkb_ucap_read(base, readback, 8);
    assert(!memcmp(readback, "ABCDef78", 8));
    g_ninl = 0;
    g_inl_overflow = UINT64_MAX;
    urng ranges[] = {{256, 264, 0, UINT64_MAX, -1}, {260, 272, 0, UINT64_MAX, -1}};
    size_t offset = 0;
    g_u = ranges; g_nu = 1; g_uslot = 0;
    g_uoff = &offset; g_ubytes = (const uint8_t *)"abcdefgh";
    seq = 2;
    assert(vkb_ucap_update(256, 8, (const uint8_t *)"12345678"));
    seq = 4;
    assert(vkb_ucap_update(260, 4, (const uint8_t *)"WXYZ"));
    // Workers can replay out of order after the walk has seen both updates.
    recording = 1;
    expect(5, "1234WXYZ");
    expect(1, "abcdefgh");
    expect(3, "12345678");
    expect(5, "1234WXYZ");
    assert(uploads == 2);
    seq = 2;
    assert(vkb_ucap_update(256, 8, (const uint8_t *)"12345678"));
    assert(g_npend == 2 && g_ninl == 2);
    recording = 0;
    seq = 6;
    assert(!vkb_ucap_update(512, 4, (const uint8_t *)"fall"));
    assert(g_npend == 3 && g_ninl == 3);
    // A split binding cannot be versioned through just one of the overlapping ranges.
    g_nu = 2;
    seq = 7;
    assert(!vkb_ucap_update(260, 4, (const uint8_t *)"both"));
    assert(ranges[0].drop_at == 7 && ranges[1].drop_at == 7);
    reconcile_pending(0, 8, NULL, NULL);
    assert(!g_npend);
    free(g_pend);
    free(t_ver);
}
''')
            flags = shlex.split(subprocess.check_output(['pkg-config', '--cflags', 'vulkan'], text=True))
            includes = [f'-I{ROOT / folder}'
                        for folder in ('src', 'src/gfx', 'src/gfx/nvn/include', 'src/runtime')]
            subprocess.run(['clang', '-std=gnu17', '-D_GNU_SOURCE', '-O1',
                            '-ffunction-sections', '-fdata-sections', *includes, *flags,
                            str(source), '-Wl,--gc-sections', '-pthread', '-o', str(binary)],
                           check=True, timeout=30)
            for switch in (None, 'TOTK_VK_UB_KEEP', 'TOTK_UBO_SNAPSHOT'):
                with self.subTest(disabled=switch):
                    subprocess.run([str(binary)] + ([switch] if switch else []), check=True, timeout=5)

    def test_pending_writes_match_the_overlap_rule(self):
        compiler = os.environ.get('CC', 'cc')
        if not shutil.which(compiler):
            self.skipTest('no C compiler')
        source = (ROOT / 'src/gfx/vkb_ucap.c').read_text()
        helpers = source[source.index('static int first_range_after('):source.index('static int arena_get(')]
        prefix = r'''
#include <assert.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct { uint64_t lo, hi, dev; _Atomic uint64_t drop_at; } urng;
typedef struct { uint64_t lo, hi, fence; uint8_t *data; } pend_t;
static urng ranges[64];
static pend_t writes[96];
static urng *g_u = ranges;
static pend_t *g_pend = writes;
static int g_npend;
static uint64_t g_drops;
'''
        main = r'''
static void check(int count, uint64_t capture_fence) {
    int expected[64] = {0};
    int live = 0;
    for (int j = 0; j < g_npend; j++) live += g_pend[j].fence > capture_fence;
    for (int i = 0; i < count; i++) {
        g_u[i].drop_at = UINT64_MAX;
        for (int j = 0; j < g_npend; j++) {
            if (g_pend[j].fence > capture_fence &&
                g_pend[j].lo < g_u[i].hi && g_u[i].lo < g_pend[j].hi) {
                expected[i] = 1;
                break;
            }
        }
    }
    g_drops = 0;
    reconcile_pending(count, capture_fence, NULL, NULL);
    assert(g_npend == live);
    uint64_t count_dropped = 0;
    for (int i = 0; i < count; i++) {
        assert(g_u[i].drop_at == (expected[i] ? 0 : UINT64_MAX));
        count_dropped += expected[i];
    }
    assert(g_drops == count_dropped);
}

static pend_t known(uint64_t start, const char *data, uint64_t fence) {
    size_t n = strlen(data);
    uint8_t *copy = malloc(n);
    assert(copy);
    memcpy(copy, data, n);
    return (pend_t){start, start + n, fence, copy};
}

static void successive_captures(void) {
    const size_t offsets[] = {1, 5};
    uint8_t bytes[] = "|abcdEFGH|";
    ranges[0] = (urng){10, 14, 0, UINT64_MAX};
    ranges[1] = (urng){16, 20, 0, UINT64_MAX};
    writes[0] = known(10, "OLD!", 1);
    writes[1] = known(12, "123456", 2);
    writes[2] = known(13, "x", 3);
    g_npend = 3;
    reconcile_pending(2, 1, bytes, offsets);
    assert(!memcmp(bytes, "|ab1x56GH|", 10));
    assert(g_npend == 2 && writes[0].fence == 2 && writes[1].fence == 3);
    assert(ranges[0].drop_at == UINT64_MAX && ranges[1].drop_at == UINT64_MAX);

    // Completion must not overwrite newer CPU data, even with an empty submission in between.
    reconcile_pending(0, 2, NULL, NULL);
    assert(g_npend == 1 && writes[0].fence == 3);
    memcpy(bytes, "|abcdefgh|", 10);
    reconcile_pending(2, 2, bytes, offsets);
    assert(!memcmp(bytes, "|abcxefgh|", 10));
    writes[1] = (pend_t){16, 18, 4, NULL};
    writes[2] = known(17, "y", 4);
    g_npend = 3;
    reconcile_pending(2, 3, bytes, offsets);
    assert(ranges[0].drop_at == UINT64_MAX && ranges[1].drop_at == 0);
    assert(!memcmp(bytes, "|abcxefgh|", 10));
    reconcile_pending(0, 4, NULL, NULL);
    assert(!g_npend);
    writes[0] = known(11, "z", 5);
    g_npend = 1;
    reconcile_pending(2, 4, NULL, offsets);   // disabled: read GPU memory
    assert(ranges[0].drop_at == 0 && g_npend == 1);
    reconcile_pending(0, 5, NULL, NULL);
    reconcile_pending(0, 6, NULL, NULL);
    assert(!g_npend);
}

static uint32_t state = 912764u;
static uint32_t random_word(void) {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
}

int main(void) {
    successive_captures();
    ranges[0] = (urng){10, 20, 0, 0};
    ranges[1] = (urng){30, 40, 0, 0};
    ranges[2] = (urng){40, 50, 0, 0};
    writes[0] = (pend_t){20, 30, 3, NULL};        // touches both edges without overlapping
    writes[1] = (pend_t){15, 45, 2, NULL};        // already retired when captured
    writes[2] = (pend_t){33, 47, 4, NULL};        // overlaps two ranges
    writes[3] = (pend_t){31, 50, 5, NULL};        // repeated overlap increments only once
    g_npend = 4;
    check(3, 2);
    check(0, 2);
    ranges[0].hi = 35;                      // ranges can overlap if the merged capture would exceed the cap
    check(3, 2);
    check(3, 5);

    for (int iteration = 0; iteration < 300; iteration++) {
        int count = (int)(random_word() % 65);
        uint64_t end = 0;
        for (int i = 0; i < count; i++) {
            uint64_t start = end + random_word() % 5;
            end = start + 1 + random_word() % 32;
            ranges[i] = (urng){start, end, 0, 0};
        }
        g_npend = (int)(random_word() % 97);
        for (int i = 0; i < g_npend; i++) {
            uint64_t start = random_word() % (end + 32);
            writes[i] = (pend_t){start, start + random_word() % 64, random_word() % 20, NULL};
        }
        check(count, random_word() % 20);
    }
}
'''
        with tempfile.TemporaryDirectory(prefix='totk-ucap-check-') as scratch:
            work = Path(scratch)
            test = work / 'uniform.c'
            binary = work / 'uniform'
            test.write_text(prefix + helpers + main)
            subprocess.run([compiler, '-std=c11', '-O1', '-Wall', '-Wextra', '-Werror',
                            str(test), '-o', str(binary)], check=True, timeout=30)
            subprocess.run([str(binary)], check=True, timeout=5)


if __name__ == '__main__':
    unittest.main()
