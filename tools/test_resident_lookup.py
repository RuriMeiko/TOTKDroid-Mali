#!/usr/bin/env python3
"""Compare actual resident lookups against a scan, including hits, gaps, and invalidation."""
from pathlib import Path
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'runtime/nvn/vulkan/exec.c').read_text()
start = source.index('typedef struct { uint64_t at, end, gen;')
end = source.index('static bool gres_prepare(', start)
lookup = source[start:end]
harness = """#include <assert.h>
#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>
typedef struct { uint64_t lo, hi; bool live; } GaRes;
static GaRes ga_res[48];
static int ga_nres = 48;
static uint64_t gres_gen = 1;
static bool enabled;
static bool resident_lookup_cache_on(void) { return enabled; }
""" + lookup + """
static uint32_t seed = 525;
static uint32_t next(void) { seed = seed * 1664525 + 1013904223; return seed; }
int main(void) {
    for (int mode = 0; mode <= 1; mode++) {
        enabled = mode;
        for (int round = 0; round < 128; round++) {
            for (int i = 0; i < ga_nres; i++) {
                ga_res[i] = (GaRes){i * 4096u, i * 4096u + 256 + next() % 3839, next() % 7 != 0};
            }
            gres_gen++;
            for (int j = 0; j < 2048; j++) {
                uint64_t at = j < 48 ? ga_res[j].lo : next() % 220000;
                const GaRes *found = NULL;
                uint64_t end = UINT64_MAX;
                for (int i = 0; i < ga_nres; i++) {
                    const GaRes *slot = &ga_res[i];
                    if (!slot->live) continue;
                    if (slot->lo <= at && at < slot->hi) { found = slot; end = slot->hi; break; }
                    if (slot->lo > at && slot->lo < end) end = slot->lo;
                }
                for (int hit = 0; hit < 2; hit++) {
                    const GaLookup *v = gres_lookup(at);
                    assert(v->slot == found && v->end == end);
                }
            }
        }
    }
}
"""
with tempfile.TemporaryDirectory() as tmp:
    f = Path(tmp) / 'range.c'
    exe = Path(tmp) / 'range'
    f.write_text(harness)
    subprocess.run(['cc', '-O2', '-fsanitize=address,undefined', str(f), '-o', str(exe)], check=True)
    subprocess.run([str(exe)], check=True)
