// The game files against a whole dump's: runtime/romfs_sums.h.
#include "romfs_sums.h"
#include "romfs_build.h"
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__aarch64__)
#include <arm_acle.h>
#ifdef __linux__
#include <asm/hwcap.h>
#include <sys/auxv.h>
#endif
#endif
#ifndef O_BINARY
#define O_BINARY 0
#endif

// ------------------------------------------------------------------ the sum
static uint32_t crc_soft(uint32_t c, const uint8_t *p, size_t n) {
    static uint32_t t[256];
    if (!t[1])
        for (uint32_t i = 256; i-- > 0;) {  // (t[1] last: another thread sees the table whole or makes it too)
            uint32_t v = i;
            for (int k = 0; k < 8; k++) v = v & 1 ? v >> 1 ^ 0x82F63B78u : v >> 1;
            __atomic_store_n(&t[i], v, __ATOMIC_RELEASE);
        }
    while (n--) c = c >> 8 ^ t[(c ^ *p++) & 255];
    return c;
}

#if defined(__aarch64__)
__attribute__((target("crc"))) static uint32_t crc_arm(uint32_t c, const uint8_t *p, size_t n) {
    for (; n >= 8; p += 8, n -= 8) {
        uint64_t v;
        memcpy(&v, p, 8);
        c = __crc32cd(c, v);
    }
    while (n--) c = __crc32cb(c, *p++);
    return c;
}
static bool has_crc(void) {
#ifdef __linux__
    return (getauxval(AT_HWCAP) & HWCAP_CRC32) != 0;
#else
    return true;  // (Apple's ARM64)
#endif
}
#endif

uint32_t romfs_sum_bytes(uint32_t sum, const void *p, size_t n) {
#if defined(__aarch64__)
    if (has_crc()) return ~crc_arm(~sum, p, n);
#endif
    return ~crc_soft(~sum, p, n);
}

uint32_t romfs_sum_end(uint32_t sum, uint64_t size) {
    uint8_t b[8];
    for (int i = 0; i < 8; i++) b[i] = (uint8_t)(size >> 8 * i);
    return romfs_sum_bytes(sum, b, 8);
}

uint32_t romfs_sum_key(const char *path) { return romfs_sum_bytes(0, path, strlen(path)); }

// ------------------------------------------------------------------ the table: "TOTKSUM1", version, count, then the sums
// sorted by key (little-endian; two paths of one key are two entries in a row)
static int by_key(const void *a, const void *b) {
    const RomfsSum *x = a, *y = b;
    if (x->key != y->key) return x->key < y->key ? -1 : 1;
    return x->sum < y->sum ? -1 : x->sum > y->sum;
}

bool romfs_sums_write(const char *out, int version, RomfsSum *s, int n) {
    qsort(s, (size_t)n, sizeof *s, by_key);
    FILE *f = fopen(out, "wb");
    if (!f) return false;
    uint32_t h[2] = {(uint32_t)version, (uint32_t)n};
    bool ok = fwrite("TOTKSUM1", 1, 8, f) == 8 && fwrite(h, 4, 2, f) == 2 && fwrite(s, sizeof *s, (size_t)n, f) == (size_t)n;
    return fclose(f) == 0 && ok;
}

struct RomfsCheck {
    RomfsSum *s;
    bool *seen;
    int n;
    RomfsCheckResult r;
    void (*bad)(void *ud, const char *path);
    void *ud;
};

RomfsCheck *romfs_check_new(const char *table, int version, void (*bad)(void *ud, const char *path), void *ud) {
    FILE *f = fopen(table, "rb");
    if (!f) return NULL;
    char magic[8];
    uint32_t h[2];
    RomfsCheck *c = NULL;
    if (fread(magic, 1, 8, f) == 8 && !memcmp(magic, "TOTKSUM1", 8) && fread(h, 4, 2, f) == 2 && h[0] == (uint32_t)version &&
        h[1] && h[1] < (1u << 22) && (c = calloc(1, sizeof *c))) {
        c->n = (int)h[1], c->bad = bad, c->ud = ud, c->r.whole = c->n;
        c->s = malloc(sizeof *c->s * h[1]);
        c->seen = calloc(h[1], 1);
        if (!c->s || !c->seen || fread(c->s, sizeof *c->s, h[1], f) != h[1]) {
            free(c->s), free(c->seen), free(c);
            c = NULL;
        }
    }
    fclose(f);
    return c;
}

void romfs_check_file(RomfsCheck *c, const char *path, uint64_t size, uint32_t sum) {
    (void)size;
    uint32_t key = romfs_sum_key(path);
    int lo = 0, hi = c->n;
    while (lo < hi) {  // the first entry of that key
        int mid = (lo + hi) / 2;
        if (c->s[mid].key < key) lo = mid + 1; else hi = mid;
    }
    c->r.checked++;
    int other = -1;
    for (int i = lo; i < c->n && c->s[i].key == key; i++) {
        if (c->seen[i]) continue;
        if (c->s[i].sum == sum) { c->seen[i] = true; return; }
        if (other < 0) other = i;
    }
    if (other < 0) { c->r.extra++; return; }
    c->seen[other] = true;
    c->r.differ++;
    if (c->bad) c->bad(c->ud, path);
}

void romfs_check_end(RomfsCheck *c, RomfsCheckResult *r) {
    if (!c) return;
    for (int i = 0; i < c->n; i++) c->r.missing += !c->seen[i];
    if (r) *r = c->r;
    free(c->s), free(c->seen), free(c);
}

// ------------------------------------------------------------------ a romfs read whole
typedef struct { char *path; uint64_t off, size; } Entry;
typedef struct { Entry *e; int n, cap; bool oom; } List;
static void add(void *ud, const char *path, uint64_t off, uint64_t size) {
    List *l = ud;
    if (l->n == l->cap) {
        Entry *ne = realloc(l->e, sizeof *ne * (size_t)(l->cap ? l->cap * 2 : 4096));
        if (!ne) { l->oom = true; return; }
        l->e = ne, l->cap = l->cap ? l->cap * 2 : 4096;
    }
    char *p = strdup(path);
    if (!p) { l->oom = true; return; }
    l->e[l->n++] = (Entry){p, off, size};
}
static int by_off(const void *a, const void *b) {
    uint64_t x = ((const Entry *)a)->off, y = ((const Entry *)b)->off;
    return x < y ? -1 : x > y;
}

bool romfs_sum_all(const char *at, void (*each)(void *ud, const char *path, uint64_t size, uint32_t sum, bool ok), void *ud,
                   bool (*progress)(void *ud, uint64_t done, uint64_t total), char *why, size_t why_size) {
    if (why && why_size) *why = 0;
    struct stat st;
    if (stat(at, &st) != 0) { if (why) snprintf(why, why_size, "can't open %s", at); return false; }
    bool folder = S_ISDIR(st.st_mode), going = false;
    int img = -1;
    List l = {0};
    if (folder) {
        if (!romfs_dir_files(at, add, &l)) { if (why) snprintf(why, why_size, "can't read %s", at); goto out; }
    } else {
        img = open(at, O_RDONLY | O_BINARY);
        if (img < 0) { if (why) snprintf(why, why_size, "can't open %s", at); goto out; }
        if (!romfs_image_files(img, add, &l, why, why_size)) goto out;
        qsort(l.e, (size_t)l.n, sizeof *l.e, by_off);  // (as they lie: the storage's fastest way through them)
#ifdef __linux__
        posix_fadvise(img, 0, 0, POSIX_FADV_SEQUENTIAL);
#endif
    }
    size_t cap = 4u << 20;
    uint8_t *buf = malloc(cap);
    if (l.oom || !buf) { if (why) snprintf(why, why_size, "out of memory"); free(buf); goto out; }
    uint64_t total = 0, done = 0, told = 0;
    for (int i = 0; i < l.n; i++) total += l.e[i].size;
    going = !progress || progress(ud, 0, total);
    for (int i = 0; i < l.n && going; i++) {
        const Entry *e = &l.e[i];
        int fd = img;
        if (folder) {
            char p[4096];
            fd = snprintf(p, sizeof p, "%s/%s", at, e->path) < (int)sizeof p ? open(p, O_RDONLY | O_BINARY) : -1;
        }
        uint32_t sum = 0;
        uint64_t got = 0;
        while (fd >= 0 && got < e->size && going) {
            ssize_t r = pread(fd, buf, e->size - got < cap ? (size_t)(e->size - got) : cap, (off_t)(e->off + got));
            if (r <= 0) break;
            sum = romfs_sum_bytes(sum, buf, (size_t)r);
            got += (uint64_t)r;
            if (progress && done + got - told >= (64u << 20)) told = done + got, going = progress(ud, told, total);
        }
        bool ok = fd >= 0 && got == e->size;
        if (folder && fd >= 0) close(fd);
        if (!going) break;
        done += e->size;
        each(ud, e->path, e->size, romfs_sum_end(sum, e->size), ok);
    }
    free(buf);
out:
    if (img >= 0) close(img);
    for (int i = 0; i < l.n; i++) free(l.e[i].path);
    free(l.e);
    return going;
}
