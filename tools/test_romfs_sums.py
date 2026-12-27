#!/usr/bin/env python3
"""runtime/romfs_sums.c on a synthetic game folder: a table made from it finds it whole - as a folder, as its image and
as the setup copies it (romfs_build_entries) -, and a changed byte, a file cut short, one missing and an extra one each
counted as such. Usage: test_romfs_sums.py [--cc cc]"""
import argparse
import hashlib
import shutil
import subprocess
import tempfile
from pathlib import Path

root = Path(__file__).resolve().parents[1]
p = argparse.ArgumentParser(description=__doc__)
p.add_argument('--cc', default='cc')
args = p.parse_args()
out = Path(tempfile.mkdtemp(prefix='romfs-sums-'))
src = [str(root / f) for f in ('runtime/romfs_sums.c', 'runtime/romfs_build.c')]
cc = [args.cc, '-O2', '-Wall', '-Wextra', '-I' + str(root / 'runtime')]
tool, build = out / 'romfs_sums', out / 'build'
subprocess.run(cc + ['-o', str(tool), str(root / 'tools/romfs_sums.c')] + src, check=True)
(out / 'build.c').write_text(r'''
#include "romfs_build.h"
#include "romfs_sums.h"
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
static RomfsEntry e[64]; static char path[64][256]; static int n; static const char *dir;
static void add(void *ud, const char *p, uint64_t off, uint64_t size) { (void)ud; (void)off; strcpy(path[n], p); e[n].path = path[n]; e[n++].size = size; }
static int tries;
static int open_fd(void *ctx, int i) {
    (void)ctx;
    if (i == 1 && !tries++) return -1;  // (a failed open tried again: the file checked once)
    char p[512]; snprintf(p, sizeof p, "%s/%s", dir, e[i].path); return open(p, O_RDONLY);
}
static void bad(void *ud, const char *p) { (void)ud; printf("differs: %s\n", p); }
int main(int argc, char **argv) {
    char why[256] = "";
    if (argc == 3) { if (!romfs_build(argv[1], argv[2], NULL, why, sizeof why)) { puts(why); return 1; } return 0; }
    dir = argv[1];
    romfs_dir_files(dir, add, NULL);
    RomfsCheck *c = romfs_check_new(argv[3], 143, bad, NULL);
    if (!c || romfs_check_new(argv[3], 142, bad, NULL)) { puts("table"); return 1; }
    romfs_build_check(c);
    if (!romfs_build_entries(e, n, open_fd, NULL, argv[2], NULL, NULL, NULL, why, sizeof why)) { puts(why); return 1; }
    romfs_build_check(NULL);
    RomfsCheckResult r;
    romfs_check_end(c, &r);
    printf("%d files of %d: %d differ, %d missing, %d extra\n", r.checked, r.whole, r.differ, r.missing, r.extra);
    return 0;
}''')
subprocess.run(cc + ['-o', str(build), str(out / 'build.c')] + src, check=True)

game = out / 'game'
sizes = {'Pack/a.pack.zs': 100, 'Pack/b.pack.zs': 4097, 'System/RegionLangMask.txt': 9, 'TexToGo/t.txtg': 5 << 20, 'empty.bin': 0, 'z/y/x.bin': 17}
for rel, size in sizes.items():
    f = game / rel
    f.parent.mkdir(parents=True, exist_ok=True)
    f.write_bytes((hashlib.sha256(rel.encode()).digest() * (size // 32 + 1))[:size])
table = out / 't.sums'


def run(*a):
    r = subprocess.run([str(x) for x in a], capture_output=True, text=True)
    return r.stdout.strip().splitlines()


def every(folder):  # the three ways: the folder, its image, copied with the check on
    img = out / 'img.bin'
    assert run(build, folder, img) == []
    ways = [run(tool, 'check', folder, table), run(tool, 'check', img, table), run(build, folder, out / 'img2.bin', table)]
    assert ways[0] and all(sorted(w) == sorted(ways[0]) for w in ways), ways
    assert img.read_bytes() == (out / 'img2.bin').read_bytes()
    return ways[0]


assert run(tool, 'make', game, table) == ['6 files']
# CRC-32C as published ("123456789": e3069283), so the table is the same whatever computes it
ck = out / 'ck.c'
ck.write_text('#include "romfs_sums.h"\n#include <stdio.h>\nint main(void) { printf("%08x", romfs_sum_bytes(romfs_sum_bytes(0, "1234", 4), "56789", 5)); }')
subprocess.run(cc + ['-o', str(out / 'ck'), str(ck)] + src, check=True)
assert run(out / 'ck') == ['e3069283']
assert every(game) == ['6 files of 6: 0 differ, 0 missing, 0 extra']
hurt = out / 'hurt'
shutil.copytree(game, hurt)
d = bytearray((hurt / 'TexToGo/t.txtg').read_bytes())
d[(4 << 20) + 5] ^= 1
(hurt / 'TexToGo/t.txtg').write_bytes(d)
(hurt / 'Pack/b.pack.zs').write_bytes((game / 'Pack/b.pack.zs').read_bytes()[:4096])
shutil.rmtree(hurt / 'z')  # (an empty folder left would go into the folder's image only)
(hurt / 'mod.bin').write_bytes(b'mod')
got = every(hurt)
assert sorted(got[:-1]) == ['differs: Pack/b.pack.zs', 'differs: TexToGo/t.txtg'], got
assert got[-1] == '6 files of 6: 2 differ, 1 missing, 1 extra', got
shutil.rmtree(out)
print('ok')
