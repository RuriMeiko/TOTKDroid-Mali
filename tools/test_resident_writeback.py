#!/usr/bin/env python3
"""Exercise the production writeback queue with alternating overlaps and more than 1024 stores."""
from pathlib import Path
import subprocess
import tempfile
root = Path(__file__).resolve().parents[1]
source = (root / 'runtime/nvn/vulkan/exec.c').read_text()
start = source.index('typedef struct { const uint8_t *src; uint64_t addr, len, seq;')
helpers = source[start:source.index('static pthread_mutex_t gc_lock', start)]
harness = '''#include <assert.h>
#include <limits.h>
#include <stdint.h>
#include <stdlib.h>
#define FATAL(...) abort()
''' + helpers + '''
int main(void) {
    uint8_t data[4098] = {0}, shadow[4098] = {0};
    GcBack a = {.src = data, .shadow = shadow, .addr = 1024, .len = 32, .seq = 2};
    GcBack b = {.src = data + 16, .shadow = shadow + 16, .addr = 1040, .len = 32, .seq = 2};
    for (int i = 0; i < 2048; i++) {
        append_resident_writeback(a);
        append_resident_writeback(b);
    }
    assert(gc_nback == 2 && gc_back[0].addr == 1024 && gc_back[1].addr == 1040);
    a.seq++;
    append_resident_writeback(a);
    assert(gc_nback == 3);
    for (int i = 0; i < 4096; i++)
        append_writeback((GcBack){.src = data + i, .addr = 4096u + i, .len = 1, .seq = 4});
    assert(gc_nback == 4099);
    for (int i = 0; i < 4096; i++)
        assert(gc_back[i + 3].src == data + i && gc_back[i + 3].addr == 4096u + i);
    free(gc_back);
}
'''
with tempfile.TemporaryDirectory() as tmp:
    path = Path(tmp) / 'queue.c'
    exe = Path(tmp) / 'queue'
    path.write_text(harness)
    subprocess.run(['cc', '-std=c11', '-fsanitize=address,undefined', str(path), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
