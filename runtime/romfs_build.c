// RomFS image builder (romfs_build.h). Layout as the game's own image: a 0x50-byte header, file data
// from 0x200 (each file 16-byte aligned), then the directory hash table, directory entries, file hash table and file
// entries. Entries are found by hash (the game's RomFS code walks the tables itself), so the order inside them only
// has to be consistent: directories and files are sorted by name, children before siblings' children.
#include "romfs_build.h"
#include "romfs_sums.h"

#include "platform.h"  // (Windows: POSIX mkdir)

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __APPLE__
#include <sys/clonefile.h>
#endif
#ifdef _WIN32
#include <windows.h>
#define fseeko _fseeki64
#endif

#define EMPTY 0xFFFFFFFFu
#define DATA_START 0x200u

typedef struct Dir Dir;
typedef struct { uint64_t dev, ino, size; int64_t mtime; } IdxStat;  // a directory's own stat (mtime: ns; the index cache)
typedef struct {
    char *name, *path;  // path: on disk (romfs_build), or relative to the image's root (romfs_build_entries)
    uint64_t size, data_off;
    uint32_t off;  // entry offset in the file table
    int index;     // (romfs_build_entries) the entry's index, for its open callback
    Dir *parent;
} File;
struct Dir {
    char *name, *path;
    Dir *parent;
    Dir **dirs;
    File **files;
    int ndirs, nfiles;
    uint32_t off;  // entry offset in the directory table
    IdxStat st;    // its own stat, taken in scan() before its entries are read (idx_write_dir)
};

static int by_name_dir(const void *a, const void *b) { return strcmp((*(Dir *const *)a)->name, (*(Dir *const *)b)->name); }
static int by_name_file(const void *a, const void *b) { return strcmp((*(File *const *)a)->name, (*(File *const *)b)->name); }

// A directory's mtime in nanoseconds where the OS has them (a file added during the scan, or right after it, may
// fall in the same second): Windows' stat keeps seconds
static int64_t stat_mtime_ns(const struct stat *st) {
#if defined(_WIN32)
    return (int64_t)st->st_mtime * 1000000000ll;
#elif defined(__APPLE__)
    return (int64_t)st->st_mtimespec.tv_sec * 1000000000ll + st->st_mtimespec.tv_nsec;
#else
    return (int64_t)st->st_mtim.tv_sec * 1000000000ll + st->st_mtim.tv_nsec;
#endif
}

// err (may be NULL): a directory, an entry's stat or readdir failed somewhere under this folder - the tree holds
// what could be read, and isn't the folder's index
static Dir *scan(const char *path, const char *name, Dir *parent, int depth, bool *err) {
    if (depth > 32) { if (err) *err = true; return NULL; }
    struct stat st;
    bool st_ok = stat(path, &st) == 0;  // (before the entries are read: a file added since changes the folder's mtime)
    DIR *d = opendir(path);
    if (!d) { if (err) *err = true; return NULL; }
    Dir *dir = calloc(1, sizeof *dir);
    dir->name = strdup(name), dir->path = strdup(path), dir->parent = parent;
    if (st_ok) dir->st = (IdxStat){(uint64_t)st.st_dev, (uint64_t)st.st_ino, (uint64_t)st.st_size, stat_mtime_ns(&st)};
    else if (err) *err = true;
    int cd = 0, cf = 0;
    for (;;) {
        errno = 0;
        struct dirent *e = readdir(d);
        if (!e) {
            if (errno && err) *err = true;
            break;
        }
        if (e->d_name[0] == '.') continue;  // (".", "..", and hidden files such as .DS_Store aren't the game's)
        size_t n = strlen(path) + strlen(e->d_name) + 2;
        char *p = malloc(n);
        snprintf(p, n, "%s/%s", path, e->d_name);
        struct stat ent;
        if (stat(p, &ent) != 0) { free(p); if (err) *err = true; continue; }
        if (S_ISDIR(ent.st_mode)) {
            Dir *c = scan(p, e->d_name, dir, depth + 1, err);
            free(p);
            if (!c) continue;  // (scan set err)
            if (dir->ndirs == cd) dir->dirs = realloc(dir->dirs, sizeof *dir->dirs * (cd = cd ? cd * 2 : 8));
            dir->dirs[dir->ndirs++] = c;
        } else if (S_ISREG(ent.st_mode)) {
            File *f = calloc(1, sizeof *f);
            f->name = strdup(e->d_name), f->path = p, f->size = (uint64_t)ent.st_size, f->parent = dir;
            if (dir->nfiles == cf) dir->files = realloc(dir->files, sizeof *dir->files * (cf = cf ? cf * 2 : 16));
            dir->files[dir->nfiles++] = f;
        } else {
            free(p);
        }
    }
    closedir(d);
    if (dir->ndirs) qsort(dir->dirs, dir->ndirs, sizeof *dir->dirs, by_name_dir);
    if (dir->nfiles) qsort(dir->files, dir->nfiles, sizeof *dir->files, by_name_file);
    return dir;
}

static void free_tree(Dir *d) {
    if (!d) return;
    for (int i = 0; i < d->ndirs; i++) free_tree(d->dirs[i]);
    for (int i = 0; i < d->nfiles; i++) free(d->files[i]->name), free(d->files[i]->path), free(d->files[i]);
    free(d->dirs), free(d->files), free(d->name), free(d->path), free(d);
}

// ---- the index cache of a folder used in place (romfs_virtual_open)
// scan() reads every directory entry and stats every file: a 300,000-file romfs/ on the phone (Android's storage
// layer) took 61-66 s, on every launch. The tree is written to cache/romfs_index.bin after a scan; the next start
// reads it back in a fraction of a second while the folder still looks the same. PR #215 review: every directory's
// own stat (dev, inode, size, mtime) is recorded and checked, not only the root and a few sampled files (files
// added, removed or resized in a subfolder passed the sample and left a stale index); the extraction of the game
// files drops the file. PR #221 review: each directory's stat is taken in scan() before its entries are read (a
// file added during the scan changes the folder's mtime after the recorded one); a file rewritten with another
// size is noticed the first time it's opened (virtual_fd drops the index); a scan that hit an error isn't saved;
// the setup of the game files drops the index too. Measured on Redmi K Pad (r49p1, 304,243 files, 16.6 GB in
// place): cold scan 52-60 s, cache hit 469 ms (its index made in 4.2 s; startup to title 13 s vs 62 s). Off by
// default in this PR: LARECOMP_ROMFS_IDX_CACHE=1 turns it on.
#define ROMFS_IDX_MAGIC "TKRIDX03"  // (02: the directory stats were taken after the scan; PR #221 review)
#define ROMFS_IDX_PATH "cache/romfs_index.bin"
#define ROMFS_IDX_TMP "cache/romfs_index.tmp"

void romfs_index_drop(void) { remove(ROMFS_IDX_PATH); }

static bool idx_write_dir(FILE *f, const Dir *d, uint64_t *nf, uint64_t *bytes) {
    uint32_t nl = (uint32_t)strlen(d->name), nd = (uint32_t)d->ndirs, nfi = (uint32_t)d->nfiles;
    IdxStat ds = d->st;  // (taken in scan() before its entries were read)
    if (fwrite(&ds, sizeof ds, 1, f) != 1 || fwrite(&nl, 4, 1, f) != 1 || (nl && fwrite(d->name, 1, nl, f) != nl) ||
        fwrite(&nd, 4, 1, f) != 1 || fwrite(&nfi, 4, 1, f) != 1)
        return false;
    for (int i = 0; i < d->nfiles; i++) {
        const File *fi = d->files[i];
        uint32_t l = (uint32_t)strlen(fi->name);
        if (fwrite(&l, 4, 1, f) != 1 || fwrite(fi->name, 1, l, f) != l || fwrite(&fi->size, 8, 1, f) != 1) return false;
        (*nf)++;
        *bytes += fi->size;
    }
    for (int i = 0; i < d->ndirs; i++)
        if (!idx_write_dir(f, d->dirs[i], nf, bytes)) return false;
    return true;
}

static void idx_save(const char *dir, const IdxStat *ss, const Dir *root) {
    static int told;
    mkdir("cache", 0755);
    FILE *f = fopen(ROMFS_IDX_TMP, "wb");
    if (!f) return;
    uint32_t dl = (uint32_t)strlen(dir);
    uint64_t nf = 0, bytes = 0;
    long at = 0;
    bool ok = fwrite(ROMFS_IDX_MAGIC, 1, 8, f) == 8 && fwrite(&dl, 4, 1, f) == 1 && fwrite(dir, 1, dl, f) == dl &&
              fwrite(ss, sizeof *ss, 1, f) == 1;
    if (ok) {
        uint64_t zero = 0;
        ok = fwrite(&zero, 8, 1, f) == 1 && fwrite(&zero, 8, 1, f) == 1;
        uint32_t tsz = 0;
        ok = ok && fwrite(&tsz, 4, 1, f) == 1;
        at = ftell(f);
        ok = ok && idx_write_dir(f, root, &nf, &bytes);
    }
    if (ok) {
        long end = ftell(f);
        uint32_t tsz = end >= at ? (uint32_t)(end - at) : 0;
        ok = end >= at && fseek(f, at - 20, SEEK_SET) == 0 && fwrite(&nf, 8, 1, f) == 1 && fwrite(&bytes, 8, 1, f) == 1 &&
             fwrite(&tsz, 4, 1, f) == 1;
    }
    if (fclose(f) != 0) ok = false;
    if (ok) remove(ROMFS_IDX_PATH);  // (PR #215 review: rename() over an existing file fails on Windows)
    if (ok && rename(ROMFS_IDX_TMP, ROMFS_IDX_PATH) != 0) ok = false;
    if (!ok) remove(ROMFS_IDX_TMP);
    if (!told || !ok) fprintf(stderr, "[fs] romfs index cache: %s (%llu files, %llu KB)\n", ok ? "written" : "not written",
                              (unsigned long long)nf, (unsigned long long)(bytes >> 10));
    told = 1;
}

typedef struct { const uint8_t *p; size_t n, at; bool ok; } IdxIn;
static bool idx_get(IdxIn *in, void *dst, size_t n) {
    if (!in->ok || n > in->n - in->at) { in->ok = false; return false; }
    memcpy(dst, in->p + in->at, n);
    in->at += n;
    return true;
}
static char *idx_get_name(IdxIn *in, uint32_t *len) {
    uint32_t l;
    if (!idx_get(in, &l, 4) || l > 4095 || l > in->n - in->at) { in->ok = false; return NULL; }
    char *s = malloc((size_t)l + 1);
    if (!s) { in->ok = false; return NULL; }
    memcpy(s, in->p + in->at, l);
    s[l] = 0;
    in->at += l;
    *len = l;
    return s;
}
static Dir *idx_read_dir(IdxIn *in, const char *base, Dir *parent, int depth) {
    if (!in->ok || depth > 32) { in->ok = false; return NULL; }
    IdxStat ds;  // (written before the name: idx_write_dir)
    if (!idx_get(in, &ds, sizeof ds)) { in->ok = false; return NULL; }
    uint32_t nl, nd, nfi;
    char *name = idx_get_name(in, &nl);
    if (!name) return NULL;
    Dir *d = calloc(1, sizeof *d);
    if (!d) { free(name); in->ok = false; return NULL; }
    d->name = name;
    d->parent = parent;
    d->st = ds;
    size_t bl = strlen(base), pl = bl + nl + 2;
    d->path = malloc(pl);
    if (!d->path) { in->ok = false; free_tree(d); return NULL; }
    if (nl) snprintf(d->path, pl, "%s/%s", base, name);
    else snprintf(d->path, pl, "%s", base);
    struct stat dst;
    if (stat(d->path, &dst) != 0 || ds.dev != (uint64_t)dst.st_dev || ds.ino != (uint64_t)dst.st_ino ||
        ds.size != (uint64_t)dst.st_size || ds.mtime != stat_mtime_ns(&dst)) {
        in->ok = false; free_tree(d); return NULL;  // (PR #215 review: any directory changed: stale index)
    }
    if (!idx_get(in, &nd, 4) || !idx_get(in, &nfi, 4) || nd > 100000u || nfi > 1000000u) { in->ok = false; free_tree(d); return NULL; }
    if (nfi) {
        d->files = calloc(nfi, sizeof *d->files);
        if (!d->files) { in->ok = false; free_tree(d); return NULL; }
    }
    for (uint32_t i = 0; i < nfi; i++) {
        uint32_t l;
        char *fn = idx_get_name(in, &l);
        uint64_t sz;
        if (!fn || !idx_get(in, &sz, 8)) { free(fn); in->ok = false; free_tree(d); return NULL; }
        File *fi = calloc(1, sizeof *fi);
        if (!fi) { free(fn); in->ok = false; free_tree(d); return NULL; }
        size_t fl = strlen(d->path) + l + 2;
        fi->name = fn;
        fi->size = sz;
        fi->parent = d;
        fi->path = malloc(fl);
        if (!fi->path) { free(fi); free(fn); in->ok = false; free_tree(d); return NULL; }
        snprintf(fi->path, fl, "%s/%s", d->path, fn);
        d->files[d->nfiles++] = fi;
    }
    if (nd) {
        d->dirs = calloc(nd, sizeof *d->dirs);
        if (!d->dirs) { in->ok = false; free_tree(d); return NULL; }
    }
    for (uint32_t i = 0; i < nd; i++) {
        Dir *c = idx_read_dir(in, d->path, d, depth + 1);
        if (!c) { in->ok = false; free_tree(d); return NULL; }
        d->dirs[d->ndirs++] = c;
    }
    return d;
}
static void idx_count(const Dir *d, uint64_t *nf, uint64_t *bytes) {
    for (int i = 0; i < d->nfiles; i++) (*nf)++, *bytes += d->files[i]->size;
    for (int i = 0; i < d->ndirs; i++) idx_count(d->dirs[i], nf, bytes);
}
static void idx_spot(const Dir *d, uint64_t stride, uint64_t *seen, bool *ok) {
    for (int i = 0; i < d->nfiles && *ok; i++, (*seen)++) {
        if (*seen % stride) continue;
        struct stat st;
        if (stat(d->files[i]->path, &st) != 0 || !S_ISREG(st.st_mode) || (uint64_t)st.st_size != d->files[i]->size) *ok = false;
    }
    for (int i = 0; i < d->ndirs && *ok; i++) idx_spot(d->dirs[i], stride, seen, ok);
}
static Dir *scan_cached(const char *dir, bool *hit) {
    *hit = false;
    static int on = -1;
    if (on < 0) {
        // (off by default in this PR: LARECOMP_ROMFS_IDX_CACHE=1 turns it on; see the timings above)
        const char *e = getenv("LARECOMP_ROMFS_IDX_CACHE");
        on = e && atoi(e) != 0;
    }
    if (!on) return scan(dir, "", NULL, 0, NULL);
    struct stat st;
    bool st_ok = stat(dir, &st) == 0;
    uint32_t dl = (uint32_t)strlen(dir);
    FILE *f = st_ok ? fopen(ROMFS_IDX_PATH, "rb") : NULL;
    uint8_t *blob = NULL;
    Dir *root = NULL;
    if (f) {
        char magic[8] = {0};
        uint32_t fdl = 0, tsz = 0;
        IdxStat ss;
        uint64_t nf = 0, bytes = 0;
        bool ok = fread(magic, 1, 8, f) == 8 && !memcmp(magic, ROMFS_IDX_MAGIC, 8) && fread(&fdl, 4, 1, f) == 1 && fdl == dl;
        if (ok) {
            char *drec = malloc((size_t)dl + 1);
            ok = drec && fread(drec, 1, dl, f) == dl && !memcmp(drec, dir, dl);
            free(drec);
        }
        ok = ok && fread(&ss, sizeof ss, 1, f) == 1 && fread(&nf, 8, 1, f) == 1 && fread(&bytes, 8, 1, f) == 1 &&
             fread(&tsz, 4, 1, f) == 1;
        ok = ok && ss.dev == (uint64_t)st.st_dev && ss.ino == (uint64_t)st.st_ino && ss.size == (uint64_t)st.st_size &&
             ss.mtime == stat_mtime_ns(&st) && tsz > 0 && tsz < (512u << 20) && nf > 0;
        if (ok) {
            blob = malloc(tsz);
            ok = blob && fread(blob, 1, tsz, f) == tsz;
        }
        fclose(f);
        if (ok) {
            IdxIn in = {blob, tsz, 0, true};
            root = idx_read_dir(&in, dir, NULL, 0);
            uint64_t nf2 = 0, b2 = 0, seen = 0;
            bool spot = true;
            if (root && in.ok && in.at == in.n) idx_count(root, &nf2, &b2);
            if (root && in.ok && in.at == in.n && nf2 == nf && b2 == bytes) {
                idx_spot(root, nf / 8 ? nf / 8 : 1, &seen, &spot);
                if (spot) *hit = true;
            }
            if (!*hit) { free_tree(root); root = NULL; }
        }
        free(blob);
    }
    if (root) return root;
    bool scan_err = false;
    root = scan(dir, "", NULL, 0, &scan_err);
    if (root && !scan_err) idx_save(dir, &root->st, root);  // (not after a scan that hit an error: an incomplete index)
    return root;
}


// flat lists, in table order
typedef struct { Dir **dirs; File **files; int nd, nf, cd, cf; } Lists;
static void flatten(Dir *d, Lists *l) {
    for (int i = 0; i < d->nfiles; i++) {
        if (l->nf == l->cf) l->files = realloc(l->files, sizeof *l->files * (l->cf = l->cf ? l->cf * 2 : 256));
        l->files[l->nf++] = d->files[i];
    }
    for (int i = 0; i < d->ndirs; i++) {
        if (l->nd == l->cd) l->dirs = realloc(l->dirs, sizeof *l->dirs * (l->cd = l->cd ? l->cd * 2 : 64));
        l->dirs[l->nd++] = d->dirs[i];
    }
    for (int i = 0; i < d->ndirs; i++) flatten(d->dirs[i], l);
}

// the RomFS name hash and bucket count (as the game's RomFS code computes them)
static uint32_t name_hash(uint32_t parent, const char *name) {
    uint32_t h = parent ^ 123456789u;
    for (const unsigned char *p = (const unsigned char *)name; *p; p++) h = ((h >> 5) | (h << 27)) ^ *p;
    return h;
}
static uint32_t bucket_count(uint32_t n) {
    if (n < 3) return 3;
    if (n < 19) return n | 1;
    uint32_t c = n;
    while (c % 2 == 0 || c % 3 == 0 || c % 5 == 0 || c % 7 == 0 || c % 11 == 0 || c % 13 == 0 || c % 17 == 0) c++;
    return c;
}

static uint32_t align4(uint32_t x) { return (x + 3) & ~3u; }
static uint64_t align16(uint64_t x) { return (x + 15) & ~15ull; }
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(uint8_t *p, uint64_t v) { memcpy(p, &v, 8); }

bool romfs_dir_files(const char *dir, void (*each)(void *ud, const char *path, uint64_t off, uint64_t size), void *ud) {
    Dir *t = scan(dir, "", NULL, 0, NULL);
    if (!t) return false;
    Lists l = {0};
    flatten(t, &l);
    size_t skip = strlen(dir) + 1;  // (scan's paths: dir/rel)
    for (int i = 0; i < l.nf; i++) each(ud, l.files[i]->path + skip, 0, l.files[i]->size);
    free(l.dirs), free(l.files);
    free_tree(t);
    return true;
}

uint64_t romfs_dir_bytes(const char *dir) {
    Dir *t = scan(dir, "", NULL, 0, NULL);
    if (!t) return 0;
    Lists l = {0};
    flatten(t, &l);
    uint64_t n = 0;
    for (int i = 0; i < l.nf; i++) n += l.files[i]->size;
    free(l.dirs), free(l.files);
    free_tree(t);
    return n;
}

// The whole romfs/ of each version this app runs (a dump that boots), and files the game can't start without, named
// when they're among the missing (BOTWRecompAndroid 1b10682: its players set up a romfs of another version, and one a
// file short - both went through, then failed in the game). TOTK's romfs has no System/Version.txt: only the count.
static const struct { int version, files; const char *name; } k_whole[] = {{143, 304243, "1.4.3"}};
static const char *const k_key_files[] = {"Pack/Bootup.Nin_NX_NVN.pack.zs",
                                         "System/AddressTable/Product.143.Nin_NX_NVN.atbl.byml.zs",
                                         "System/RegionLangMask.txt"};

int romfs_check_set(int version, const char *const *paths, int n, const char *version_txt, char *why, size_t why_size) {
    const char *name = NULL;
    int whole = 0;
    for (size_t i = 0; i < sizeof k_whole / sizeof *k_whole; i++)
        if (k_whole[i].version == version) name = k_whole[i].name, whole = k_whole[i].files;
    if (!name) return ROMFS_SET_OK;
    // Version.txt's first word ("1.8.2"; a byte order mark, spaces and line ends left out)
    const char *s = version_txt ? version_txt : "";
    if (!strncmp(s, "\xEF\xBB\xBF", 3)) s += 3;
    while (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n') s++;
    char said[32];
    size_t k = 0;
    while (s[k] && s[k] != ' ' && s[k] != '\t' && s[k] != '\r' && s[k] != '\n' && k < sizeof said - 1) said[k] = s[k], k++;
    said[k] = 0;
    if (said[0] && strcmp(said, name)) {
        snprintf(why, why_size, "romfs/System/Version.txt says %s, exefs/main is %s", said, name);
        return ROMFS_SET_OTHER_VERSION;
    }
    if (n >= whole) return ROMFS_SET_OK;
    char absent[256] = "";
    for (size_t i = 0; i < sizeof k_key_files / sizeof *k_key_files; i++) {
        bool found = false;
        for (int j = 0; j < n && !found; j++) found = !strcmp(paths[j], k_key_files[i]);
        size_t used = strlen(absent);
        if (!found) snprintf(absent + used, sizeof absent - used, "%s%s", used ? ", " : "", k_key_files[i]);
    }
    snprintf(why, why_size, "romfs/ has %d files, a whole %s has %d: %d missing%s%s", n, name, whole, whole - n,
             absent[0] ? ", among them " : "", absent);
    return ROMFS_SET_MISSING;
}

int romfs_check_dir(int version, const char *dir, char *why, size_t why_size) {
    Dir *t = scan(dir, "", NULL, 0, NULL);
    if (!t) return ROMFS_SET_OK;  // (an unreadable folder: the image build says so)
    Lists l = {0};
    flatten(t, &l);
    const char **paths = malloc(sizeof *paths * (size_t)(l.nf ? l.nf : 1));
    size_t skip = strlen(dir) + 1;  // (scan's paths: dir/rel)
    for (int i = 0; i < l.nf; i++) paths[i] = l.files[i]->path + skip;
    char txt[64] = "", p[4096];
    snprintf(p, sizeof p, "%s/System/Version.txt", dir);
    FILE *f = fopen(p, "rb");
    if (f) {
        txt[fread(txt, 1, sizeof txt - 1, f)] = 0;
        fclose(f);
    }
    int r = romfs_check_set(version, paths, l.nf, txt, why, why_size);
    free(paths);
    free(l.dirs), free(l.files);
    free_tree(t);
    return r;
}

// Where the file data comes from (romfs_build: paths on disk; romfs_build_entries: descriptors from a callback), and
// which files also get a loose copy under keep_dir.
typedef struct {
    int (*open_fd)(void *ctx, int index);  // NULL: fopen(File.path)
    void *ctx;
    const char *keep_dir;
    bool (*keep)(const char *rel);
} Source;

static bool mkdirs_for(const char *file) {  // the folders a file's path needs
    char p[2048];
    snprintf(p, sizeof p, "%s", file);
    for (char *s = p + 1; *s; s++)
        if (*s == '/') { *s = 0; mkdir(p, 0755); *s = '/'; }
    return true;
}

static RomfsCheck *build_check;  // (romfs_build_check)
void romfs_build_check(RomfsCheck *c) { build_check = c; }

// One file's data into the image; false with err saying what went wrong (the image's write failing: write_failed)
static bool copy_data(FILE *out, const File *f, const Source *src, uint8_t *buf, size_t bufsize, uint64_t *done,
                      uint64_t total, void (*progress)(uint64_t, uint64_t), char *err, size_t err_size,
                      bool *write_failed) {
    FILE *in = NULL;
    *write_failed = false;
    if (src && src->open_fd) {
        int fd = src->open_fd(src->ctx, f->index);
        in = fd >= 0 ? fdopen(fd, "rb") : NULL;
        if (!in && fd >= 0) close(fd);
    } else {
        in = fopen(f->path, "rb");
    }
    if (!in) { snprintf(err, err_size, "can't open it"); return false; }
    FILE *copy = NULL;
    if (src && src->keep && src->keep(f->path)) {
        char p[2048];
        snprintf(p, sizeof p, "%s/%s", src->keep_dir, f->path);
        mkdirs_for(p);
        if (!(copy = fopen(p, "wb"))) { fclose(in); snprintf(err, err_size, "can't write its copy"); return false; }
    }
    uint64_t left = f->size;
    uint32_t sum = 0;
    bool ok = true, check = build_check && src && src->open_fd;  // (File.path is the path in the romfs only then)
    while (left && ok) {
        size_t want = left < bufsize ? (size_t)left : bufsize;
        size_t got = fread(buf, 1, want, in);
        if (got != want) {  // (an error, or the file shorter than the folder listing said)
            if (ferror(in)) snprintf(err, err_size, "read error (%s)", strerror(errno));
            else snprintf(err, err_size, "it ended at %llu of %llu bytes", (unsigned long long)(f->size - left + got),
                          (unsigned long long)f->size);
            ok = false;
        } else if (fwrite(buf, 1, got, out) != got || (copy && fwrite(buf, 1, got, copy) != got)) {
            *write_failed = true;
            ok = false;
        }
        if (check) sum = romfs_sum_bytes(sum, buf, got);
        left -= got;
        *done += got;
        if (progress) progress(*done, total);
    }
    if (ok && src && src->open_fd && fgetc(in) != EOF) {  // (larger than listed: not the file it was)
        snprintf(err, err_size, "it's larger than the folder listing said");
        ok = false;
    }
    fclose(in);
    if (copy && fclose(copy) != 0 && ok) *write_failed = true, ok = false;
    if (ok && check) romfs_check_file(build_check, f->path, f->size, romfs_sum_end(sum, f->size));
    return ok;
}

static bool write_image(Dir *root, const Source *src, const char *out_path, void (*progress)(uint64_t, uint64_t),
                        char *why, size_t why_size);

// (an image cut short - a copy that stopped - kept its header, and the game's SDK aborted at start with FS 2002-4281:
// svcBreak, no word of the game data; RedMagic 11 Air, 2026-10-24)
bool romfs_image_ok(const char *path, char *why, size_t why_size) {
    struct stat st;
    uint64_t h[10];  // size, dir hash, dir meta, file hash, file meta (offset, size each), data offset
    FILE *f = fopen(path, "rb");
    bool read = f && fread(h, sizeof h, 1, f) == 1;
    if (f) fclose(f);
    if (!f || stat(path, &st) != 0) {
        if (why) snprintf(why, why_size, "can't open it (%s)", strerror(errno));
        return false;
    }
    if (!read || h[0] != 0x50) {
        if (why) snprintf(why, why_size, "its header is damaged");
        return false;
    }
    uint64_t end = h[9];
    for (int i = 1; i < 9; i += 2) {
        if (h[i] > (1ull << 40) || h[i + 1] > (1ull << 40)) {
            if (why) snprintf(why, why_size, "its header is damaged");
            return false;
        }
        if (h[i] + h[i + 1] > end) end = h[i] + h[i + 1];
    }
    if ((uint64_t)st.st_size < end) {
        if (why) snprintf(why, why_size, "it has %.2f of its %.2f GB", st.st_size / 1e9, end / 1e9);
        return false;
    }
    return true;
}

// ---- an image made elsewhere (a romfs.bin the player brings: hactool's --romfs, or ours from another phone)
// Its file tables walked from the root directory: each file's path ("a/b/c"), offset in the image and size.
static bool read_full(int fd, void *dst, uint64_t n, uint64_t off) {
    for (uint64_t done = 0; done < n;) {
        ssize_t r = pread(fd, (uint8_t *)dst + done, n - done, (off_t)(off + done));
        if (r <= 0) return false;
        done += (uint64_t)r;
    }
    return true;
}

typedef struct {
    const uint8_t *dt, *ft;  // directory and file entry tables
    uint32_t dsize, fsize;
    uint64_t data;  // where file data starts
    void (*each)(void *ud, const char *path, uint64_t off, uint64_t size);
    void *ud;
    long budget;  // (entries left to visit: a damaged table's loop ends)
} Walk;

static uint32_t get32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static uint64_t get64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static bool walk_dir(Walk *w, uint32_t doff, char *path, size_t len, int depth) {
    if (depth > 64 || doff > w->dsize - 0x18) return false;
    const uint8_t *d = w->dt + doff;
    for (uint32_t f = get32(d + 12); f != EMPTY; ) {  // its files
        if (--w->budget < 0 || f > w->fsize - 0x20) return false;
        const uint8_t *e = w->ft + f;
        uint32_t nl = get32(e + 28);
        if (nl > w->fsize - f - 0x20 || len + nl + 2 > 4096) return false;
        memcpy(path + len, e + 0x20, nl);
        path[len + nl] = 0;
        w->each(w->ud, path, w->data + get64(e + 8), get64(e + 16));
        f = get32(e + 4);
    }
    for (uint32_t c = get32(d + 8); c != EMPTY; ) {  // its folders
        if (--w->budget < 0 || c > w->dsize - 0x18) return false;
        const uint8_t *e = w->dt + c;
        uint32_t nl = get32(e + 20);
        if (nl > w->dsize - c - 0x18 || len + nl + 2 > 4096) return false;
        memcpy(path + len, e + 0x18, nl);
        path[len + nl] = '/';
        if (!walk_dir(w, c, path, len + nl + 1, depth + 1)) return false;
        c = get32(e + 4);
    }
    return true;
}

bool romfs_image_fd_ok(int fd, char *why, size_t why_size) {
    uint64_t h[10];
    struct stat st;
    if (!read_full(fd, h, sizeof h, 0) || fstat(fd, &st) != 0 || h[0] != 0x50) {
        if (why) snprintf(why, why_size, "it isn't a RomFS image (no 0x50 header)");
        return false;
    }
    uint64_t end = h[9];
    for (int i = 1; i < 9; i += 2) {
        if (h[i] > (1ull << 40) || h[i + 1] > (1ull << 40)) {
            if (why) snprintf(why, why_size, "its header is damaged");
            return false;
        }
        if (h[i] + h[i + 1] > end) end = h[i] + h[i + 1];
    }
    if ((uint64_t)st.st_size < end) {
        if (why) snprintf(why, why_size, "it has %.2f of its %.2f GB", st.st_size / 1e9, end / 1e9);
        return false;
    }
    return true;
}

bool romfs_image_files(int fd, void (*each)(void *ud, const char *path, uint64_t off, uint64_t size), void *ud,
                       char *why, size_t why_size) {
    uint64_t h[10];
    if (!romfs_image_fd_ok(fd, why, why_size) || !read_full(fd, h, sizeof h, 0)) return false;
    if (h[4] < 0x18 || h[8] < 0x20 || h[4] > (256u << 20) || h[8] > (256u << 20)) {
        if (why) snprintf(why, why_size, "its tables are damaged");
        return false;
    }
    uint8_t *dt = malloc(h[4]), *ft = malloc(h[8]);
    bool ok = dt && ft && read_full(fd, dt, h[4], h[3]) && read_full(fd, ft, h[8], h[7]);
    if (ok) {
        Walk w = {dt, ft, (uint32_t)h[4], (uint32_t)h[8], h[9], each, ud, (long)(h[4] / 0x18 + h[8] / 0x20)};
        char path[4096];
        ok = walk_dir(&w, 0, path, 0, 0);
    }
    if (!ok && why) snprintf(why, why_size, "its file tables can't be read");
    free(dt), free(ft);
    return ok;
}

// romfs_check_set for an image: its file list and System/Version.txt from inside it
typedef struct { char **paths; int n, cap; uint64_t vt_off, vt_size; } ImgList;
static void img_list_add(void *ud, const char *path, uint64_t off, uint64_t size) {
    ImgList *l = ud;
    if (l->n == l->cap) l->paths = realloc(l->paths, sizeof *l->paths * (size_t)(l->cap = l->cap ? l->cap * 2 : 4096));
    l->paths[l->n++] = strdup(path);
    if (!strcmp(path, "System/Version.txt")) l->vt_off = off, l->vt_size = size;
}

int romfs_check_image(int version, int fd, char *why, size_t why_size) {
    ImgList l = {0};
    if (!romfs_image_files(fd, img_list_add, &l, why, why_size)) {
        for (int i = 0; i < l.n; i++) free(l.paths[i]);
        free(l.paths);
        return ROMFS_SET_DAMAGED;
    }
    char txt[64] = "";
    if (l.vt_size) read_full(fd, txt, l.vt_size < sizeof txt - 1 ? l.vt_size : sizeof txt - 1, l.vt_off);
    int r = romfs_check_set(version, (const char *const *)l.paths, l.n, txt, why, why_size);
    for (int i = 0; i < l.n; i++) free(l.paths[i]);
    free(l.paths);
    return r;
}

// The files keep(path) picks, out of the image into keep_dir/path (the movies, opened by path: hle/movie.c)
typedef struct { int fd; const char *dir; bool (*keep)(const char *); bool ok; char *why; size_t why_size; } ImgOut;
static void img_out_one(void *ud, const char *path, uint64_t off, uint64_t size) {
    ImgOut *o = ud;
    if (!o->ok || !o->keep(path)) return;
    char dst[4096];
    snprintf(dst, sizeof dst, "%s/%s", o->dir, path);
    mkdirs_for(dst);
    FILE *f = fopen(dst, "wb");
    static uint8_t buf[1 << 20];  // (the setup's one thread)
    bool good = f != NULL;
    for (uint64_t done = 0; good && done < size;) {
        uint64_t k = size - done < sizeof buf ? size - done : sizeof buf;
        good = read_full(o->fd, buf, k, off + done) && fwrite(buf, 1, k, f) == k;
        done += k;
    }
    if (f && fclose(f) != 0) good = false;
    if (good) return;
    o->ok = false;
    if (o->why) snprintf(o->why, o->why_size, "can't write %s", dst);
}

bool romfs_image_extract(int fd, const char *keep_dir, bool (*keep)(const char *rel), char *why, size_t why_size) {
    romfs_index_drop();  // (PR #215 review: the game files are set up again: drop the index of the folder)
    ImgOut o = {fd, keep_dir, keep, true, why, why_size};
    return romfs_image_files(fd, img_out_one, &o, why, why_size) && o.ok;
}

bool romfs_build(const char *dir, const char *out_path, void (*progress)(uint64_t, uint64_t), char *why, size_t why_size) {
    Dir *root = scan(dir, "", NULL, 0, NULL);
    if (!root) {
        if (why) snprintf(why, why_size, "can't read %s", dir);
        return false;
    }
    bool ok = write_image(root, NULL, out_path, progress, why, why_size);
    free_tree(root);
    return ok;
}

// The tree of romfs_build_entries' relative paths ("a/b/c"), sorted as scan() sorts a folder.
static Dir *tree_child(Dir *d, const char *name) {
    for (int i = 0; i < d->ndirs; i++)
        if (!strcmp(d->dirs[i]->name, name)) return d->dirs[i];
    Dir *c = calloc(1, sizeof *c);
    c->name = strdup(name), c->path = strdup(""), c->parent = d;
    d->dirs = realloc(d->dirs, sizeof *d->dirs * (d->ndirs + 1));
    d->dirs[d->ndirs++] = c;
    return c;
}
static void tree_sort(Dir *d) {
    if (d->ndirs) qsort(d->dirs, d->ndirs, sizeof *d->dirs, by_name_dir);
    if (d->nfiles) qsort(d->files, d->nfiles, sizeof *d->files, by_name_file);
    for (int i = 0; i < d->ndirs; i++) tree_sort(d->dirs[i]);
}

bool romfs_build_entries(const RomfsEntry *entries, int n, int (*open_fd)(void *ctx, int index), void *ctx,
                         const char *out_path, const char *keep_dir, bool (*keep)(const char *rel),
                         void (*progress)(uint64_t, uint64_t), char *why, size_t why_size) {
    Dir *root = calloc(1, sizeof *root);
    root->name = strdup(""), root->path = strdup("");
    for (int i = 0; i < n; i++) {
        char rel[1024];
        snprintf(rel, sizeof rel, "%s", entries[i].path);
        Dir *d = root;
        char *part = rel, *slash;
        bool hidden = false;
        for (char *s = rel; *s; s++)  // (as scan(): hidden files and folders aren't the game's - nor their folders)
            if ((s == rel || s[-1] == '/') && *s == '.') hidden = true;
        if (hidden) continue;
        while ((slash = strchr(part, '/'))) {
            *slash = 0;
            if (*part) d = tree_child(d, part);
            part = slash + 1;
        }
        if (!*part) continue;
        File *f = calloc(1, sizeof *f);
        f->name = strdup(part), f->path = strdup(entries[i].path), f->size = entries[i].size, f->index = i, f->parent = d;
        d->files = realloc(d->files, sizeof *d->files * (d->nfiles + 1));
        d->files[d->nfiles++] = f;
    }
    tree_sort(root);
    Source src = {open_fd, ctx, keep_dir, keep};
    bool ok = write_image(root, &src, out_path, progress, why, why_size);
    free_tree(root);
    return ok;
}

// An image's tables (write_image writes them, romfs_virtual_open keeps them): l lists the directories and files in table
// order, each file with its data_off (from DATA_START); the header's offsets go to hv
typedef struct {
    Lists l;
    uint32_t dsize, fsize, nbd, nbf;
    uint8_t *dtab, *ftab;
    uint32_t *dbuckets, *fbuckets;
    uint64_t data, total, hv[10];
} Tables;

static void tables_free(Tables *t) {
    free(t->dtab), free(t->ftab), free(t->dbuckets), free(t->fbuckets), free(t->l.dirs), free(t->l.files);
    memset(t, 0, sizeof *t);
}

static bool make_tables(Dir *root, Tables *t) {
    memset(t, 0, sizeof *t);
    Lists l = {0};
    // table order: root, then each directory's subdirectories as flatten() lists them; files likewise
    l.dirs = realloc(l.dirs, sizeof *l.dirs * (l.cd = 64));
    l.dirs[l.nd++] = root;
    flatten(root, &l);
    t->l = l;
    if (!l.nf) return false;

    // entry offsets
    uint32_t dsize = 0, fsize = 0;
    for (int i = 0; i < l.nd; i++) l.dirs[i]->off = dsize, dsize += 0x18 + align4((uint32_t)strlen(l.dirs[i]->name));
    for (int i = 0; i < l.nf; i++) l.files[i]->off = fsize, fsize += 0x20 + align4((uint32_t)strlen(l.files[i]->name));
    // file data offsets (relative to the data start), each 16-byte aligned
    uint64_t data = 0, total = 0;
    for (int i = 0; i < l.nf; i++) {
        data = align16(data);
        l.files[i]->data_off = data;
        data += l.files[i]->size;
        total += l.files[i]->size;
    }

    uint32_t nbd = bucket_count((uint32_t)l.nd), nbf = bucket_count((uint32_t)l.nf);
    uint32_t *dbuckets = malloc(4 * nbd), *fbuckets = malloc(4 * nbf);
    uint8_t *dtab, *ftab;
    for (uint32_t i = 0; i < nbd; i++) dbuckets[i] = EMPTY;
    for (uint32_t i = 0; i < nbf; i++) fbuckets[i] = EMPTY;
    dtab = calloc(1, dsize), ftab = calloc(1, fsize);
    for (int i = 0; i < l.nd; i++) {
        Dir *d = l.dirs[i];
        uint8_t *e = dtab + d->off;
        uint32_t parent = d->parent ? d->parent->off : 0, nl = (uint32_t)strlen(d->name);
        uint32_t sib = EMPTY;
        if (d->parent)
            for (int k = 0; k + 1 < d->parent->ndirs; k++)
                if (d->parent->dirs[k] == d) sib = d->parent->dirs[k + 1]->off;
        uint32_t h = name_hash(parent, d->name) % nbd;
        put32(e, parent);
        put32(e + 4, sib);
        put32(e + 8, d->ndirs ? d->dirs[0]->off : EMPTY);
        put32(e + 12, d->nfiles ? d->files[0]->off : EMPTY);
        put32(e + 16, dbuckets[h]);
        put32(e + 20, nl);
        memcpy(e + 0x18, d->name, nl);
        dbuckets[h] = d->off;
    }
    for (int i = 0; i < l.nf; i++) {
        File *f = l.files[i];
        uint8_t *e = ftab + f->off;
        uint32_t nl = (uint32_t)strlen(f->name), sib = EMPTY;
        for (int k = 0; k + 1 < f->parent->nfiles; k++)
            if (f->parent->files[k] == f) sib = f->parent->files[k + 1]->off;
        uint32_t h = name_hash(f->parent->off, f->name) % nbf;
        put32(e, f->parent->off);
        put32(e + 4, sib);
        put64(e + 8, f->data_off);
        put64(e + 16, f->size);
        put32(e + 24, fbuckets[h]);
        put32(e + 28, nl);
        memcpy(e + 0x20, f->name, nl);
        fbuckets[h] = f->off;
    }

    // header: tables after the file data (4-byte aligned)
    uint64_t dhash_off = (DATA_START + data + 3) & ~3ull;
    uint64_t dmeta_off = dhash_off + 4ull * nbd, fhash_off = dmeta_off + dsize, fmeta_off = fhash_off + 4ull * nbf;
    uint64_t hv[10] = {0x50, dhash_off, 4ull * nbd, dmeta_off, dsize, fhash_off, 4ull * nbf, fmeta_off, fsize, DATA_START};
    memcpy(t->hv, hv, sizeof hv);
    t->dsize = dsize, t->fsize = fsize, t->nbd = nbd, t->nbf = nbf, t->dtab = dtab, t->ftab = ftab;
    t->dbuckets = dbuckets, t->fbuckets = fbuckets, t->data = data, t->total = total;
    return true;
}

static bool write_image(Dir *root, const Source *src, const char *out_path, void (*progress)(uint64_t, uint64_t),
                        char *why, size_t why_size) {
    #define FAIL(...) do { if (why) snprintf(why, why_size, __VA_ARGS__); goto fail; } while (0)
    bool ok = false;
    FILE *out = NULL;
    uint8_t *buf = NULL;
    Tables t;
    if (!make_tables(root, &t)) FAIL("no game files found");
    Lists l = t.l;
    uint64_t total = t.total, dhash_off = t.hv[1];
    uint32_t nbd = t.nbd, nbf = t.nbf, dsize = t.dsize, fsize = t.fsize;
    uint8_t hdr[DATA_START] = {0};
    memcpy(hdr, t.hv, sizeof t.hv);

    out = fopen(out_path, "wb");
    if (!out) FAIL("can't write %s", out_path);
    if (fwrite(hdr, 1, DATA_START, out) != DATA_START) FAIL("write failed (disk full?)");
    size_t bufsize = 4u << 20;
    buf = malloc(bufsize);
    uint64_t pos = 0, done = 0;
    static const uint8_t zero[16];
    for (int i = 0; i < l.nf; i++) {
        File *f = l.files[i];
        if (f->data_off > pos && fwrite(zero, 1, (size_t)(f->data_off - pos), out) != f->data_off - pos)
            FAIL("write failed (disk full?)");
        // (a read that failed is tried twice more from the file's start, over what it wrote: setups through Android's
        // file provider stopped with "can't read" on one file of ~41000, issue #17)
        uint64_t done_before = done;
        char err[96] = "";
        bool write_failed;
        for (int attempt = 1; !copy_data(out, f, src, buf, bufsize, &done, total, progress, err, sizeof err, &write_failed);
             attempt++) {
            if (write_failed) FAIL("write failed (disk full?)");
            if (attempt == 3 || fseeko(out, (long long)(DATA_START + f->data_off), SEEK_SET) != 0)
                FAIL("can't read %s: %s", f->path, err);
            fprintf(stderr, "[romfs] %s: %s, trying again\n", f->path, err);
            done = done_before;
        }
        pos = f->data_off + f->size;
    }
    uint64_t tail = dhash_off - DATA_START - pos;
    if (tail && fwrite(zero, 1, (size_t)tail, out) != tail) FAIL("write failed (disk full?)");
    if (fwrite(t.dbuckets, 4, nbd, out) != nbd || fwrite(t.dtab, 1, dsize, out) != dsize ||
        fwrite(t.fbuckets, 4, nbf, out) != nbf || fwrite(t.ftab, 1, fsize, out) != fsize)
        FAIL("write failed (disk full?)");
    if (fclose(out) != 0) { out = NULL; FAIL("write failed (disk full?)"); }
    out = NULL;
    ok = true;
fail:
    if (out) fclose(out);
    if (!ok) remove(out_path);
    free(buf);
    tables_free(&t);
    return ok;
    #undef FAIL
}

// ------------------------------------------------------------------ the image of a folder, unwritten (romfs_build.h)
#define VFD_SLOTS 16
struct RomfsVirtual {
    Dir *root;
    Tables t;
    uint8_t *head, *tail;  // [0, DATA_START) and the tables, [hv[1], size)
    uint64_t size;
    struct { int file, fd; uint64_t used; } fds[VFD_SLOTS];  // (the files open lately)
    uint64_t clock;
    pthread_mutex_t lock;  // (reads from several threads: the open files are shared)
};

RomfsVirtual *romfs_virtual_open(const char *dir, bool *cache_hit, char *why, size_t why_size) {
    bool hit = false;
    Dir *root = scan_cached(dir, &hit);
    if (cache_hit) *cache_hit = hit;
    if (!root) {
        if (why) snprintf(why, why_size, "can't read %s", dir);
        return NULL;
    }
    RomfsVirtual *v = calloc(1, sizeof *v);
    v->root = root;
    if (!make_tables(root, &v->t)) {
        if (why) snprintf(why, why_size, "no game files found in %s", dir);
        romfs_virtual_close(v);
        return NULL;
    }
    const uint64_t *hv = v->t.hv;
    v->head = calloc(1, DATA_START);
    memcpy(v->head, hv, sizeof v->t.hv);
    v->size = hv[7] + hv[8];
    uint64_t tl = v->size - hv[1];
    v->tail = calloc(1, tl);
    memcpy(v->tail, v->t.dbuckets, 4ull * v->t.nbd);
    memcpy(v->tail + (hv[3] - hv[1]), v->t.dtab, v->t.dsize);
    memcpy(v->tail + (hv[5] - hv[1]), v->t.fbuckets, 4ull * v->t.nbf);
    memcpy(v->tail + (hv[7] - hv[1]), v->t.ftab, v->t.fsize);
    for (int i = 0; i < VFD_SLOTS; i++) v->fds[i].file = -1, v->fds[i].fd = -1;
    pthread_mutex_init(&v->lock, NULL);
    return v;
}

uint64_t romfs_virtual_size(const RomfsVirtual *v) { return v->size; }

void romfs_virtual_close(RomfsVirtual *v) {
    if (!v) return;
    for (int i = 0; i < VFD_SLOTS; i++)
        if (v->fds[i].fd >= 0) close(v->fds[i].fd);
    tables_free(&v->t);
    free_tree(v->root);
    free(v->head), free(v->tail), free(v);
}

// The index's size for a file that now differs (a file rewritten doesn't change its folder's mtime, and the few
// sampled files can miss it): the index can't be trusted - drop it, the next start scans the folder again (PR #221
// review: "report it in the log")
static void idx_drop_changed(const File *f, long long now) {
    static bool told;
    remove(ROMFS_IDX_PATH);
    if (told) return;
    told = true;
    if (now < 0) fprintf(stderr, "[fs] romfs index cache: dropped (%s can't be read)\n", f->path);
    else fprintf(stderr, "[fs] romfs index cache: dropped (%s is %lld bytes, the index has %llu; the next start scans the folder again)\n",
                 f->path, now, (unsigned long long)f->size);
}

static int virtual_fd(RomfsVirtual *v, int file) {
    int lru = 0;
    for (int i = 0; i < VFD_SLOTS; i++) {
        if (v->fds[i].file == file) { v->fds[i].used = ++v->clock; return v->fds[i].fd; }
        if (v->fds[i].used < v->fds[lru].used) lru = i;
    }
    if (v->fds[lru].fd >= 0) close(v->fds[lru].fd);
    File *f = v->t.l.files[file];
    v->fds[lru].file = file;
    v->fds[lru].fd = open(f->path, O_RDONLY);
    v->fds[lru].used = ++v->clock;
    if (v->fds[lru].fd >= 0) {  // (the real size the index was built from, compared when the file is first opened)
        struct stat st;
        if (fstat(v->fds[lru].fd, &st) != 0 || !S_ISREG(st.st_mode)) idx_drop_changed(f, -1);
        else if ((uint64_t)st.st_size != f->size) idx_drop_changed(f, (long long)st.st_size);
    }
    return v->fds[lru].fd;
}

static int64_t virtual_read(RomfsVirtual *v, void *dst, uint64_t n, uint64_t off);
int64_t romfs_virtual_read(RomfsVirtual *v, void *dst, uint64_t n, uint64_t off) {
    pthread_mutex_lock(&v->lock);
    int64_t r = virtual_read(v, dst, n, off);
    pthread_mutex_unlock(&v->lock);
    return r;
}

static int64_t virtual_read(RomfsVirtual *v, void *dst, uint64_t n, uint64_t off) {
    uint8_t *d = dst;
    uint64_t done = 0, tables = v->t.hv[1];
    while (done < n) {
        uint64_t o = off + done, left = n - done;
        if (o >= v->size) { memset(d + done, 0, left); break; }
        if (o < DATA_START) {
            uint64_t k = DATA_START - o < left ? DATA_START - o : left;
            memcpy(d + done, v->head + o, k);
            done += k;
            continue;
        }
        if (o >= tables) {
            uint64_t k = v->size - o < left ? v->size - o : left;
            memcpy(d + done, v->tail + (o - tables), k);
            done += k;
            continue;
        }
        // file data: the last file starting at or before o (files are in data order)
        uint64_t rel = o - DATA_START;
        int lo = 0, hi = v->t.l.nf - 1, at = -1;
        while (lo <= hi) {
            int mid = (lo + hi) / 2;
            if (v->t.l.files[mid]->data_off <= rel) at = mid, lo = mid + 1;
            else hi = mid - 1;
        }
        File *f = at >= 0 ? v->t.l.files[at] : NULL;
        uint64_t next = at + 1 < v->t.l.nf ? DATA_START + v->t.l.files[at + 1]->data_off : tables;
        if (!f || rel >= f->data_off + f->size) {  // (alignment padding between files)
            uint64_t k = next - o < left ? next - o : left;
            memset(d + done, 0, k);
            done += k;
            continue;
        }
        uint64_t in = rel - f->data_off, k = f->size - in < left ? f->size - in : left;
        int fd = virtual_fd(v, at);
        ssize_t r = fd >= 0 ? pread(fd, d + done, k, (off_t)in) : -1;
        if (r <= 0) return -1;
        done += (uint64_t)r;
    }
    return (int64_t)done;
}

// ------------------------------------------------------------------ copying the player's folder
static bool copy_file(const char *src, const char *dst, uint64_t size, uint64_t *done, uint64_t total,
                      void (*progress)(uint64_t, uint64_t)) {
    remove(dst);
#ifdef __APPLE__
    if (clonefile(src, dst, 0) == 0) goto linked;  // (APFS: a copy-on-write clone, instant)
#endif
#ifdef _WIN32
    if (CreateHardLinkA(dst, src, NULL)) goto linked;  // (same NTFS volume: a hard link)
#else
    if (link(src, dst) == 0) goto linked;  // (same volume: a hard link)
#endif
    {
        FILE *in = fopen(src, "rb"), *out = in ? fopen(dst, "wb") : NULL;
        bool ok = in && out;
        static uint8_t buf[1 << 20];
        while (ok) {
            size_t n = fread(buf, 1, sizeof buf, in);
            if (!n) break;
            if (fwrite(buf, 1, n, out) != n) ok = false;
            *done += n;
            if (progress) progress(*done, total);
        }
        if (in) fclose(in);
        if (out && fclose(out) != 0) ok = false;
        return ok;
    }
linked:
    *done += size;
    if (progress) progress(*done, total);
    return true;
}

static bool copy_dir(Dir *d, const char *dst, uint64_t *done, uint64_t total, void (*progress)(uint64_t, uint64_t)) {
    mkdir(dst, 0755);
    for (int i = 0; i < d->nfiles; i++) {
        size_t n = strlen(dst) + strlen(d->files[i]->name) + 2;
        char *p = malloc(n);
        snprintf(p, n, "%s/%s", dst, d->files[i]->name);
        bool ok = copy_file(d->files[i]->path, p, d->files[i]->size, done, total, progress);
        free(p);
        if (!ok) return false;
    }
    for (int i = 0; i < d->ndirs; i++) {
        size_t n = strlen(dst) + strlen(d->dirs[i]->name) + 2;
        char *p = malloc(n);
        snprintf(p, n, "%s/%s", dst, d->dirs[i]->name);
        bool ok = copy_dir(d->dirs[i], p, done, total, progress);
        free(p);
        if (!ok) return false;
    }
    return true;
}

bool romfs_copy_tree(const char *src, const char *dst, void (*progress)(uint64_t, uint64_t)) {
    Dir *t = scan(src, "", NULL, 0, NULL);
    if (!t) return false;
    Lists l = {0};
    flatten(t, &l);
    uint64_t total = 0, done = 0;
    for (int i = 0; i < l.nf; i++) total += l.files[i]->size;
    bool ok = copy_dir(t, dst, &done, total, progress);
    free(l.dirs), free(l.files);
    free_tree(t);
    return ok;
}
