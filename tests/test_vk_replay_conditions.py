"""Exercise the Vulkan walk's saved decisions without a graphics device."""

from pathlib import Path
import subprocess
import tempfile
import unittest


ROOT = Path(__file__).resolve().parents[1]


class ReplayConditions(unittest.TestCase):
    def test_reused_command_keeps_each_occurrence_and_chunk(self):
        backend = (ROOT / 'src/gfx/backend_vk.c').read_text()
        struct_start = backend.index('struct mt_chunk {')
        chunk_type = backend[struct_start:backend.index('\n};', struct_start) + 3]
        helpers_start = backend.index('static void mt_condition_walk(')
        helpers = backend[helpers_start:backend.index('static int chunk_end_at(', helpers_start)]
        source = r'''
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
typedef struct mt_chunk mt_chunk;
typedef int p_set_rt, VkCommandBuffer, vkb_trk;
typedef struct { int32_t mode; int32_t pad; uint64_t addr; } p_render_cond;
#define die(...) abort()
''' + chunk_type + r'''
static mt_chunk g_ch[2];
static int g_nch, g_render_off, counter_nonzero;
static size_t t_condition_next;
static int cond_eval(const p_render_cond *command) {
    assert(command->mode == 1);
    return counter_nonzero;
}
''' + helpers + r'''
int main(void) {
    const p_render_cond reused = {.mode = 1, .pad = 0, .addr = 32};
    // The same command requests a clear on its first execution. A report
    // between executions resets the counter, so subsequent clears are skipped.
    counter_nonzero = 1;
    mt_condition_walk(&reused);
    assert(g_render_off == 0);
    counter_nonzero = 0;
    for (int i = 0; i < 20; i++) mt_condition_walk(&reused);
    assert(g_render_off == 1);
    assert(g_ch[0].condition_count == 21);

    // A later chunk can finish walking before a worker reads the first one.
    g_nch = 1;
    counter_nonzero = 1;
    mt_condition_walk(&reused);
    assert(g_ch[1].condition_count == 1 && reused.pad == 0);
    assert(mt_condition_next(&g_ch[0]) == 0);
    for (int i = 0; i < 20; i++) assert(mt_condition_next(&g_ch[0]) == 1);
    assert(t_condition_next == g_ch[0].condition_count);
    t_condition_next = 0;
    assert(mt_condition_next(&g_ch[1]) == 0);
    assert(t_condition_next == g_ch[1].condition_count);
    free(g_ch[0].conditions);
    free(g_ch[1].conditions);
    return 0;
}
'''
        with tempfile.TemporaryDirectory(dir=Path.cwd()) as directory:
            program = Path(directory) / 'replay_conditions.c'
            binary = program.with_suffix('')
            program.write_text(source)
            subprocess.run(['cc', '-std=c11', '-Wall', '-Wextra', '-Werror',
                            str(program), '-o', str(binary)], check=True, timeout=30)
            subprocess.run([str(binary)], check=True, timeout=5)
