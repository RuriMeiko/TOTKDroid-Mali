// The table runtime/romfs_sums.c checks the player's game files against (assets/romfs-143.sums), made from a dump known
// to be whole; and that check from the command line.
//   cc -O2 -Iruntime -o romfs_sums tools/romfs_sums.c runtime/romfs_sums.c runtime/romfs_build.c
//   romfs_sums make <romfs.bin or romfs/> <out.sums>
//   romfs_sums check <romfs.bin or romfs/> <table.sums>
#include "romfs_sums.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { RomfsSum *s; int n, cap, unread; RomfsCheck *c; } Ctx;
static void each(void *ud, const char *path, uint64_t size, uint32_t sum, bool ok) {
    Ctx *x = ud;
    if (!ok) { printf("can't read: %s\n", path); x->unread++; sum = ~sum; }
    if (x->c) { romfs_check_file(x->c, path, size, sum); return; }
    if (x->n == x->cap) x->s = realloc(x->s, sizeof *x->s * (size_t)(x->cap = x->cap ? x->cap * 2 : 4096));
    x->s[x->n++] = (RomfsSum){romfs_sum_key(path), sum};
}
static void bad(void *ud, const char *path) { (void)ud; printf("differs: %s\n", path); }

int main(int argc, char **argv) {
    bool make = argc == 4 && !strcmp(argv[1], "make"), check = argc == 4 && !strcmp(argv[1], "check");
    if (!make && !check) { fprintf(stderr, "romfs_sums make|check <romfs.bin or romfs/> <table.sums>\n"); return 2; }
    Ctx x = {0};
    char why[256];
    if (check && !(x.c = romfs_check_new(argv[3], 143, bad, NULL))) { fprintf(stderr, "can't read %s\n", argv[3]); return 1; }
    if (!romfs_sum_all(argv[2], each, &x, NULL, why, sizeof why)) { fprintf(stderr, "%s\n", why); return 1; }
    if (check) {
        RomfsCheckResult r;
        romfs_check_end(x.c, &r);
        printf("%d files of %d: %d differ, %d missing, %d extra\n", r.checked, r.whole, r.differ, r.missing, r.extra);
        return r.differ || r.missing ? 1 : 0;
    }
    if (x.unread || !romfs_sums_write(argv[3], 143, x.s, x.n)) { fprintf(stderr, "no table made\n"); return 1; }
    printf("%d files\n", x.n);
    return 0;
}
