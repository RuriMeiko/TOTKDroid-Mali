#!/usr/bin/env python3
"""The learned memory windows (gres_learn, gl_join): every miss is covered, the windows stay apart and within the
limits, and areas visited in turn stay known. With log files as arguments: their misses replayed, the counts printed."""
from pathlib import Path
import re
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
source = (root / 'runtime/nvn/vulkan/exec.c').read_text()
start = source.index('#define GL_MAX ')
end = source.index('// Load-only arena copies are immutable', start)
harness = """#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define HEAP_MAX (3ull << 30)
#define AB(what) ab_side
#define LOG(...) learns++
static int ab_side = -1, learns;
typedef struct { uint64_t lo, hi; bool store, learned; } GcRange;
typedef struct { uint64_t lo, hi; bool live, learned, stored, spare; } GaRes;
static GaRes ga_res[4096];
static int ga_nres;
// (the arena without its memory: a slot covering [lo, hi), any it overlaps let go)
static GaRes *gres_get_(uint64_t lo, uint64_t hi, bool create, bool fresh) {
    (void)fresh;
    for (int i = 0; i < ga_nres; i++) if (ga_res[i].live && ga_res[i].lo <= lo && hi <= ga_res[i].hi) return &ga_res[i];
    if (!create) return NULL;
    for (int i = 0; i < ga_nres; i++) if (ga_res[i].live && ga_res[i].hi > lo && ga_res[i].lo < hi) ga_res[i].live = false;
    int k = 0;
    while (k < ga_nres && (ga_res[k].live)) k++;
    assert(k < 4096);
    if (k == ga_nres) ga_nres++;
    ga_res[k] = (GaRes){.lo = lo, .hi = hi, .live = true};
    return &ga_res[k];
}
static GaRes *gres_get(uint64_t lo, uint64_t hi, bool create) { return gres_get_(lo, hi, create, false); }
""" + source[start:end] + """
static void release_spares(void) {  // (what ga_res_alloc does out of room)
    for (int i = 0; i < ga_nres; i++) if (ga_res[i].live && ga_res[i].spare) ga_res[i].live = false;
}
static bool known(uint32_t off) {
    for (int i = 0; i < gl_n; i++) if (gl_learned[i].lo <= off && off < gl_learned[i].hi) return true;
    return false;
}
static void check(uint32_t off) {
    assert(gl_n > 0 && gl_n <= gl_max() && known(off));
    for (int i = 0; i < gl_n; i++) {
        assert(gl_learned[i].lo < gl_learned[i].hi && gl_learned[i].hi - gl_learned[i].lo <= 1024u << 10);
        for (int k = 0; k < i; k++) assert(gl_learned[i].hi <= gl_learned[k].lo || gl_learned[k].hi <= gl_learned[i].lo);
    }
}
static void reset(void) { gl_n = ga_nres = learns = 0; memset(ga_res, 0, sizeof ga_res); }
static uint32_t seed = 243;
static uint32_t next(void) { seed = seed * 1664525 + 1013904223; return seed >> 4; }
int main(int argc, char **argv) {
    if (argc > 1) {  // (addresses on stdin; =0: the limits before)
        ab_side = atoi(argv[1]);
        unsigned off;
        int again = 0;
        static uint8_t seen[HEAP_MAX >> 16];
        while (scanf("%x", &off) == 1) {
            if (known(off)) continue;
            again += seen[off >> 16], seen[off >> 16] = 1;
            gres_learn(off);
            release_spares();
        }
        double mb = 0;
        for (int i = 0; i < gl_n; i++) mb += (gl_learned[i].hi - gl_learned[i].lo) / 1048576.0;
        printf("%d learned, %d of them again, %d windows, %.1f MB at the end\\n", learns, again, gl_n, mb);
        return 0;
    }
    for (int round = 0; round < 64; round++) {
        reset();
        for (int i = 0; i < 4000; i++) {
            uint32_t off = 0xa000000u + next() % (round < 32 ? 24u << 20 : 512u << 20);
            gres_learn(off);
            check(off);
            if (next() % 3 == 0) release_spares();
        }
    }
    // 38 areas apart from each other, visited in turn: learned once each with the new limits, over and over with 32
    int count[2];
    for (ab_side = 0; ab_side < 2; ab_side++) {
        reset();
        for (int lap = 0; lap < 5; lap++)
            for (uint32_t a = 0; a < 38; a++)
                if (!known(0xa000000u + a * 0x200000u)) gres_learn(0xa000000u + a * 0x200000u), release_spares();
        count[ab_side] = learns;
    }
    assert(count[0] == 5 * 38 && count[1] == 38);
}
"""
with tempfile.TemporaryDirectory() as tmp:
    f = Path(tmp) / 'learned.c'
    exe = Path(tmp) / 'learned'
    f.write_text(harness)
    subprocess.run(['cc', '-O2', '-fsanitize=address,undefined', str(f), '-o', str(exe)], check=True)
    if len(sys.argv) == 1:
        subprocess.run([str(exe)], check=True)
    for log in sys.argv[1:]:
        misses = '\n'.join(re.findall(r'shaders reach heap ([0-9a-f]+) outside their tables', Path(log).read_text(errors='replace')))
        for side, name in (('0', 'before'), ('1', 'now')):
            out = subprocess.run([str(exe), side], input=misses, text=True, capture_output=True, check=True).stdout
            print(f'{Path(log).name} {name}: {out}', end='')
