// One-time RomFS Shader Pre-compiler (.bfsha.zs -> Maxwell -> SPIR-V + .smeta cache)
// Paired with runtime/nvn/vulkan/exec.c AOT graphics+compute pipeline loader to provide
// a Genshin-style startup shader compilation phase.
#ifdef __ANDROID__

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <SDL3/SDL_timer.h>
#include <zstd.h>

#include "../../paths.h"
#include "../../romfs_build.h"
#include "../../settings.h"
#include "vk.h"

#define PRECOMP_STAMP_PATH  "cache/romfs_precomp.stamp"
#define PRECOMP_STAMP_MAGIC 0x50524653u  // "PRFS"
#define PRECOMP_STAMP_VER   2u
#define PRECOMP_MAX_UNZS    (256ull << 20)
#define PRECOMP_SEEN_CAP    (1u << 17)  // 131072 slots

typedef struct {
    uint32_t magic, ver, env_flags, bda_on;
    uint64_t trans_hash, mw_id_hash;
    uint32_t bfsha_count, built_count, skipped_count, failed_count;
} PrecompStamp;

typedef struct {
    char *rel;
    char *host_path;
    uint64_t off, size;
} ShaderArchive;

typedef struct {
    bool is_cs;
    bool early_z;
    uint64_t hash;
    const uint8_t *code0;
    size_t cmax0, cbytes0;
    const uint8_t *code1;
    size_t cmax1, cbytes1;
    size_t cs_skip;
} PrecompJob;

static pthread_mutex_t g_pc_mu = PTHREAD_MUTEX_INITIALIZER;
static VkPrecompProgress g_pc_prog;
static char g_pc_root[1024];
static _Atomic int g_pc_running, g_pc_cancel, g_pc_done;

static inline uint16_t rd_u16(const uint8_t *p) { uint16_t v; memcpy(&v, p, 2); return v; }
static inline uint32_t rd_u32(const uint8_t *p) { uint32_t v; memcpy(&v, p, 4); return v; }
static inline uint64_t rd_u64(const uint8_t *p) { uint64_t v; memcpy(&v, p, 8); return v; }

static uint64_t fnv64_bytes(uint64_t h, const void *data, size_t n) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 0x100000001B3ull;
    }
    return h;
}

static bool ends_with_ci(const char *s, const char *suf) {
    size_t ls = strlen(s), lf = strlen(suf);
    return ls >= lf && strcasecmp(s + ls - lf, suf) == 0;
}

static uint8_t *read_fd_range(int fd, uint64_t off, size_t size) {
    if (!size || size > PRECOMP_MAX_UNZS) return NULL;
    uint8_t *buf = malloc(size);
    if (!buf) return NULL;
    size_t done = 0;
    while (done < size) {
        ssize_t r = pread(fd, buf + done, size - done, (off_t)(off + done));
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) { free(buf); return NULL; }
        done += (size_t)r;
    }
    return buf;
}

static uint8_t *read_host_file(const char *path, size_t *out_sz) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 || (uint64_t)st.st_size > PRECOMP_MAX_UNZS)
        return NULL;
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    size_t sz = (size_t)st.st_size;
    uint8_t *buf = malloc(sz);
    if (!buf || fread(buf, 1, sz, f) != sz) {
        free(buf);
        buf = NULL;
    } else {
        *out_sz = sz;
    }
    fclose(f);
    return buf;
}

static uint8_t *decompress_archive(uint8_t *raw, size_t raw_sz, ZSTD_DDict *ddict, size_t *out_sz) {
    if (!raw || raw_sz < 4) return NULL;
    // Plain uncompressed FSHA / BFSHA?
    if (raw_sz >= 4 && memcmp(raw, "FSHA", 4) == 0) {
        *out_sz = raw_sz;
        return raw;
    }
    if (rd_u32(raw) != 0xFD2FB528u) {
        // Not ZSTD magic -> unknown format
        return NULL;
    }
    unsigned long long fsz = ZSTD_getFrameContentSize(raw, raw_sz);
    if (fsz == ZSTD_CONTENTSIZE_ERROR || fsz == ZSTD_CONTENTSIZE_UNKNOWN || fsz == 0 || fsz > PRECOMP_MAX_UNZS)
        return NULL;
    uint8_t *out = malloc((size_t)fsz);
    if (!out) return NULL;
    ZSTD_DCtx *dctx = ZSTD_createDCtx();
    if (!dctx) { free(out); return NULL; }
    unsigned dict_id = ZSTD_getDictID_fromFrame(raw, raw_sz);
    size_t r = (dict_id && ddict) ? ZSTD_decompress_usingDDict(dctx, out, (size_t)fsz, raw, raw_sz, ddict)
                                   : ZSTD_decompressDCtx(dctx, out, (size_t)fsz, raw, raw_sz);
    if (ZSTD_isError(r) && dict_id == 0 && ddict) {
        r = ZSTD_decompress_usingDDict(dctx, out, (size_t)fsz, raw, raw_sz, ddict);
    }
    ZSTD_freeDCtx(dctx);
    if (ZSTD_isError(r) || r != (size_t)fsz) {
        free(out);
        return NULL;
    }
    *out_sz = (size_t)fsz;
    return out;
}

static ZSTD_DDict *load_zs_ddict(const uint8_t *pack_zs, size_t pack_zs_sz) {
    if (!pack_zs || !pack_zs_sz) return NULL;
    size_t pk_sz = 0;
    uint8_t *pk = decompress_archive((uint8_t *)pack_zs, pack_zs_sz, NULL, &pk_sz);
    if (!pk || pk == pack_zs) return NULL;
    ZSTD_DDict *dd = NULL;
    if (pk_sz >= 0x20 && memcmp(pk, "SARC", 4) == 0 && memcmp(pk + 0x14, "SFAT", 4) == 0) {
        uint32_t data_off = rd_u32(pk + 0x0C);
        uint16_t count = rd_u16(pk + 0x14 + 6);
        size_t names = 0x20 + (size_t)count * 16 + 8;
        for (uint32_t i = 0; i < count; i++) {
            size_t node = 0x20 + (size_t)i * 16;
            if (node + 16 > pk_sz) break;
            size_t no = names + (size_t)(rd_u32(pk + node + 4) & 0xFFFFu) * 4;
            uint32_t st = rd_u32(pk + node + 8);
            uint32_t en = rd_u32(pk + node + 12);
            if (no + 9 <= pk_sz && memcmp(pk + no, "zs.zsdic", 9) == 0 && st < en && (uint64_t)data_off + en <= pk_sz) {
                dd = ZSTD_createDDict(pk + data_off + st, en - st);
                break;
            }
        }
    }
    free(pk);
    return dd;
}

static bool seen_insert(uint64_t *tab, uint64_t h) {
    if (!tab || !h) return true;
    uint32_t mask = PRECOMP_SEEN_CAP - 1;
    uint32_t s = (uint32_t)(h ^ (h >> 32)) & mask;
    for (uint32_t i = 0; i < 128; i++, s = (s + 1) & mask) {
        if (!tab[s]) { tab[s] = h; return true; }
        if (tab[s] == h) return false;
    }
    return false;
}

static bool extract_bnsh_stage(const uint8_t *bnsh, size_t max_len, uint64_t stage_off, bool is_fs, bool is_cs,
                               const uint8_t **code_out, size_t *cmax_out, size_t *cbytes_out,
                               size_t *cs_skip_out, bool *early_z_out) {
    if (!stage_off || stage_off + 0x20 > max_len) return false;
    const uint8_t *sc = bnsh + stage_off;
    uint64_t ctl_off = rd_u64(sc + 0x08);
    uint64_t code_off = rd_u64(sc + 0x10);
    uint32_t code_sz = rd_u32(sc + 0x18);
    uint32_t ctl_sz = rd_u32(sc + 0x1C);
    if (!code_sz || code_off + code_sz > max_len) return false;
    const uint8_t *code = bnsh + code_off;
    const uint8_t *ctl = (ctl_sz && ctl_off + ctl_sz <= max_len) ? (bnsh + ctl_off) : NULL;
    uint32_t magic = rd_u32(code);
    if (is_cs) {
        size_t skip = (magic == 0x12345679u) ? 0x100 : 0;
        if (code_sz <= skip + 8) return false;
        size_t cmax = code_sz;
        if (ctl && ctl_sz >= 0x704) {
            uint32_t coff = rd_u32(ctl + 0x700);
            if (coff > skip && coff <= code_sz) cmax = coff;
        }
        *code_out = code;
        *cmax_out = cmax;
        *cbytes_out = 0;
        *cs_skip_out = skip;
        return true;
    }
    if (magic != 0x12345678u || code_sz <= 0x80) return false;
    size_t cmax = code_sz, cbytes = 0;
    bool early_z = false;
    if (ctl && ctl_sz >= 0x704) {
        uint32_t csz = rd_u32(ctl + 0x6FC);
        uint32_t coff = rd_u32(ctl + 0x700);
        if (coff > 0x80 && coff <= code_sz) {
            cmax = coff;
            if (coff + csz <= code_sz) cbytes = csz;
        }
    }
    if (is_fs && ctl && ctl_sz >= 0x719) {
        uint32_t hdr_sz = rd_u32(ctl + 0x20);
        early_z = !(hdr_sz >= 0x7CCu && hdr_sz < 0x880u) && ((ctl[0x718] & 1u) != 0);
    }
    *code_out = code;
    *cmax_out = cmax;
    *cbytes_out = cbytes;
    if (early_z_out) *early_z_out = early_z;
    return true;
}

static void collect_bfsha_jobs(const uint8_t *buf, size_t len, uint64_t *seen, PrecompJob **jobs_out, int *njobs_out) {
    int cap = 256, n = 0;
    PrecompJob *jobs = malloc((size_t)cap * sizeof *jobs);
    if (!jobs) { *jobs_out = NULL; *njobs_out = 0; return; }
    for (size_t off = 0; off + 0x80 <= len; off += 4) {
        if (memcmp(buf + off, "BNSH\0\0\0\0", 8) != 0) continue;
        const uint8_t *bnsh = buf + off;
        size_t bmax = len - off;
        uint16_t block_off = rd_u16(bnsh + 0x16);
        if (block_off < 0x40 || (size_t)block_off + 0x38 > bmax) continue;
        if (memcmp(bnsh + block_off, "grsc", 4) != 0) continue;
        uint32_t num_var = rd_u32(bnsh + block_off + 0x1C);
        uint64_t var_off = rd_u64(bnsh + block_off + 0x20);
        if (!num_var || num_var > 65536 || var_off + (uint64_t)num_var * 64 > bmax) continue;
        for (uint32_t v = 0; v < num_var; v++) {
            uint64_t bin_off = rd_u64(bnsh + var_off + (size_t)v * 64 + 0x10);
            if (!bin_off || bin_off + 0x40 > bmax) continue;
            uint64_t vs_off = rd_u64(bnsh + bin_off + 0x08);
            uint64_t fs_off = rd_u64(bnsh + bin_off + 0x28);
            uint64_t cs_off = rd_u64(bnsh + bin_off + 0x30);
            if (vs_off && fs_off) {
                const uint8_t *vc = NULL, *fc = NULL;
                size_t vmax = 0, vcbytes = 0, fmax = 0, fcbytes = 0;
                bool ez = false;
                if (extract_bnsh_stage(bnsh, bmax, vs_off, false, false, &vc, &vmax, &vcbytes, NULL, NULL) &&
                    extract_bnsh_stage(bnsh, bmax, fs_off, true, false, &fc, &fmax, &fcbytes, NULL, &ez)) {
                    uint64_t h = 0xcbf29ce484222325ull;
                    h = fnv64_bytes(h, vc, vmax < 0x10000 ? vmax : 0x10000);
                    h = fnv64_bytes(h, fc, fmax < 0x10000 ? fmax : 0x10000);
                    uint8_t fl = ez ? 1 : 0;
                    h = fnv64_bytes(h, &fl, 1);
                    if (!h) h = 1;
                    if (seen_insert(seen, h)) {
                        if (n == cap) {
                            cap *= 2;
                            PrecompJob *nb = realloc(jobs, (size_t)cap * sizeof *jobs);
                            if (!nb) break;
                            jobs = nb;
                        }
                        jobs[n++] = (PrecompJob){
                            .is_cs = false, .early_z = ez, .hash = h,
                            .code0 = vc, .cmax0 = vmax, .cbytes0 = vcbytes,
                            .code1 = fc, .cmax1 = fmax, .cbytes1 = fcbytes,
                        };
                    }
                }
            }
            if (cs_off) {
                const uint8_t *cc = NULL;
                size_t cmax = 0, cbytes = 0, cskip = 0;
                if (extract_bnsh_stage(bnsh, bmax, cs_off, false, true, &cc, &cmax, &cbytes, &cskip, NULL)) {
                    uint64_t h = 0x517cc1b727220a95ull;
                    h = fnv64_bytes(h, cc + cskip, (cmax - cskip) < 0x10000 ? (cmax - cskip) : 0x10000);
                    if (!h) h = 2;
                    if (seen_insert(seen, h)) {
                        if (n == cap) {
                            cap *= 2;
                            PrecompJob *nb = realloc(jobs, (size_t)cap * sizeof *jobs);
                            if (!nb) break;
                            jobs = nb;
                        }
                        jobs[n++] = (PrecompJob){
                            .is_cs = true, .hash = h,
                            .code0 = cc, .cmax0 = cmax, .cs_skip = cskip,
                        };
                    }
                }
            }
        }
    }
    *jobs_out = jobs;
    *njobs_out = n;
}

typedef struct {
    PrecompJob *jobs;
    int njobs;
    _Atomic int next_idx;
    _Atomic int built, skipped, failed;
    _Atomic int done_jobs;
} PrecompBatch;

static int read_batt_temp_dc(void) {
    FILE *f = fopen("/sys/class/power_supply/battery/temp", "r");
    if (!f) return 0;
    int t = 0;
    if (fscanf(f, "%d", &t) != 1) t = 0;
    fclose(f);
    return t;
}

static void *precomp_worker(void *arg) {
    PrecompBatch *b = arg;
    for (;;) {
        if (atomic_load_explicit(&g_pc_cancel, memory_order_acquire)) break;
        int i = atomic_fetch_add_explicit(&b->next_idx, 1, memory_order_relaxed);
        if (i >= b->njobs) break;
        if ((i & 63) == 63 && read_batt_temp_dc() >= 420) usleep(250000);
        const PrecompJob *j = &b->jobs[i];
        int rc = j->is_cs ? vk_precomp_translate_cs(j->code0, j->cmax0, j->cs_skip)
                          : vk_precomp_translate_gfx(j->code0, j->cmax0, j->cbytes0, j->code1, j->cmax1, j->cbytes1, j->early_z);
        if (rc > 0) atomic_fetch_add_explicit(&b->built, 1, memory_order_relaxed);
        else if (rc == 0) atomic_fetch_add_explicit(&b->skipped, 1, memory_order_relaxed);
        else atomic_fetch_add_explicit(&b->failed, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&b->done_jobs, 1, memory_order_relaxed);
    }
    return NULL;
}

typedef struct {
    ShaderArchive *arcs;
    int narcs, cap;
    uint64_t zsdic_off, zsdic_sz;
    bool have_zsdic;
} RomScanCtx;

static void on_romfs_file(void *ud, const char *path, uint64_t off, uint64_t size) {
    RomScanCtx *c = ud;
    if (strcmp(path, "Pack/ZsDic.pack.zs") == 0) {
        c->zsdic_off = off;
        c->zsdic_sz = size;
        c->have_zsdic = true;
        return;
    }
    if (strncmp(path, "Shader/", 7) != 0) return;
    if (!ends_with_ci(path, ".bfsha.zs") && !ends_with_ci(path, ".bfsha")) return;
    if (c->narcs == c->cap) {
        int ncap = c->cap ? c->cap * 2 : 32;
        ShaderArchive *na = realloc(c->arcs, (size_t)ncap * sizeof *na);
        if (!na) return;
        c->arcs = na;
        c->cap = ncap;
    }
    c->arcs[c->narcs++] = (ShaderArchive){strdup(path), NULL, off, size};
}

static void scan_dir_shaders(const char *dir, RomScanCtx *c) {
    char sp[1200];
    snprintf(sp, sizeof sp, "%s/Shader", dir);
    DIR *d = opendir(sp);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (e->d_name[0] == '.') continue;
        if (!ends_with_ci(e->d_name, ".bfsha.zs") && !ends_with_ci(e->d_name, ".bfsha")) continue;
        char rel[512], host[1200];
        snprintf(rel, sizeof rel, "Shader/%s", e->d_name);
        snprintf(host, sizeof host, "%s/%s", sp, e->d_name);
        struct stat st;
        if (stat(host, &st) != 0 || !S_ISREG(st.st_mode)) continue;
        if (c->narcs == c->cap) {
            int ncap = c->cap ? c->cap * 2 : 32;
            ShaderArchive *na = realloc(c->arcs, (size_t)ncap * sizeof *na);
            if (!na) break;
            c->arcs = na;
            c->cap = ncap;
        }
        c->arcs[c->narcs++] = (ShaderArchive){strdup(rel), strdup(host), 0, (uint64_t)st.st_size};
    }
    closedir(d);
}

static int cmp_archive(const void *a, const void *b) {
    return strcmp(((const ShaderArchive *)a)->rel, ((const ShaderArchive *)b)->rel);
}

// (one stamp per translator build, as the AOT manifests: switching between builds doesn't redo the whole pass)
static const char *stamp_path(char *buf, size_t n, uint64_t trans_hash) {
    snprintf(buf, n, "cache/romfs_precomp_%016llx.stamp", (unsigned long long)trans_hash);
    return buf;
}

static bool stamp_matches(uint32_t env_flags, uint64_t trans_hash, uint64_t mw_id_hash, bool bda_on) {
    if (getenv("LARECOMP_ROMFS_PRECOMP_FORCE")) return false;
    char sp[96];
    FILE *f = fopen(stamp_path(sp, sizeof sp, trans_hash), "rb");
    if (!f) f = fopen(PRECOMP_STAMP_PATH, "rb");
    if (!f) return false;
    PrecompStamp s;
    bool ok = fread(&s, sizeof s, 1, f) == 1 &&
              s.magic == PRECOMP_STAMP_MAGIC && s.ver == PRECOMP_STAMP_VER &&
              s.env_flags == env_flags && s.bda_on == (uint32_t)(bda_on ? 1 : 0) &&
              s.trans_hash == trans_hash && s.mw_id_hash == mw_id_hash;
    fclose(f);
    return ok;
}

static void write_stamp(uint32_t env_flags, uint64_t trans_hash, uint64_t mw_id_hash, bool bda_on,
                        uint32_t bfsha_count, uint32_t built, uint32_t skipped, uint32_t failed) {
    mkdir("cache", 0755);
    char tmp[128], sp[96];
    stamp_path(sp, sizeof sp, trans_hash);
    snprintf(tmp, sizeof tmp, "%s.tmp", sp);
    FILE *f = fopen(tmp, "wb");
    if (!f) return;
    PrecompStamp s = {PRECOMP_STAMP_MAGIC, PRECOMP_STAMP_VER, env_flags, bda_on ? 1u : 0u,
                      trans_hash, mw_id_hash, bfsha_count, built, skipped, failed};
    bool ok = fwrite(&s, sizeof s, 1, f) == 1 && fclose(f) == 0;
    if (ok) { remove(sp); rename(tmp, sp); }
    else remove(tmp);
}

static void set_prog(int phase, int done, int total, int built, int skipped, int failed, bool finished, const char *detail) {
    pthread_mutex_lock(&g_pc_mu);
    g_pc_prog.phase = phase;
    g_pc_prog.done = done;
    g_pc_prog.total = total;
    g_pc_prog.built = built;
    g_pc_prog.skipped = skipped;
    g_pc_prog.failed = failed;
    g_pc_prog.finished = finished;
    if (detail) snprintf(g_pc_prog.detail, sizeof g_pc_prog.detail, "%s", detail);
    else g_pc_prog.detail[0] = 0;
    pthread_mutex_unlock(&g_pc_mu);
}

static void *precomp_thread(void *arg) {
    (void)arg;
    uint64_t t0 = SDL_GetTicksNS();

    // Phase 1: Wait for graphics + compute AOT pre-warm queue
    for (;;) {
        int d = 0, tot = 0;
        bool aot_done = false;
        vk_aot_progress(&d, &tot, &aot_done);
        set_prog(1, d, tot, d, 0, 0, false, "Pre-warming known pipelines...");
        if (aot_done) break;
        usleep(16000);
    }

    if (!env_flag("LARECOMP_ROMFS_PRECOMP", true) || atomic_load_explicit(&g_pc_cancel, memory_order_acquire)) {
        set_prog(4, 1, 1, 0, 0, 0, true, "");
        atomic_store_explicit(&g_pc_done, 1, memory_order_release);
        atomic_store_explicit(&g_pc_running, 0, memory_order_release);
        return NULL;
    }

    uint32_t env_flags = 0;
    uint64_t trans_hash = 0, mw_id_hash = 0;
    bool bda_on = false;
    vk_precomp_env_info(&env_flags, &trans_hash, &mw_id_hash, &bda_on);

    if (stamp_matches(env_flags, trans_hash, mw_id_hash, bda_on)) {
        set_prog(4, 1, 1, 0, 0, 0, true, "");
        atomic_store_explicit(&g_pc_done, 1, memory_order_release);
        atomic_store_explicit(&g_pc_running, 0, memory_order_release);
        return NULL;
    }

    // Phase 2: Resolve RomFS & locate ZsDic + Shader/*.bfsha.zs
    set_prog(2, 0, 1, 0, 0, 0, false, "Scanning RomFS shader archives...");
    char root[1024];
    pthread_mutex_lock(&g_pc_mu);
    snprintf(root, sizeof root, "%s", g_pc_root);
    pthread_mutex_unlock(&g_pc_mu);

    char link_target[1024] = "";
    char link_path[1100], romfs_bin_path[1100];
    snprintf(link_path, sizeof link_path, "%s/romfs.link", root);
    FILE *lf = fopen(link_path, "rb");
    if (lf) {
        size_t rn = fread(link_target, 1, sizeof link_target - 1, lf);
        fclose(lf);
        link_target[rn] = 0;
        while (rn && (link_target[rn - 1] == '\n' || link_target[rn - 1] == '\r')) link_target[--rn] = 0;
    }
    struct stat lst;
    bool dir_mode = link_target[0] && stat(link_target, &lst) == 0 && S_ISDIR(lst.st_mode);
    if (link_target[0] && !dir_mode) snprintf(romfs_bin_path, sizeof romfs_bin_path, "%s", link_target);
    else snprintf(romfs_bin_path, sizeof romfs_bin_path, "%s/romfs.bin", root);

    RomScanCtx scan = {0};
    int img_fd = -1;
    ZSTD_DDict *ddict = NULL;
    if (dir_mode) {
        scan_dir_shaders(link_target, &scan);
        char zp[1200];
        snprintf(zp, sizeof zp, "%s/Pack/ZsDic.pack.zs", link_target);
        size_t zsz = 0;
        uint8_t *zr = read_host_file(zp, &zsz);
        if (zr) { ddict = load_zs_ddict(zr, zsz); free(zr); }
    } else {
        img_fd = open(romfs_bin_path, O_RDONLY);
        if (img_fd >= 0) {
            char why[128];
            if (!romfs_image_files(img_fd, on_romfs_file, &scan, why, sizeof why))
                LOG("[precomp] romfs scan failed: %s\n", why);
            if (scan.have_zsdic && scan.zsdic_sz) {
                uint8_t *zr = read_fd_range(img_fd, scan.zsdic_off, (size_t)scan.zsdic_sz);
                if (zr) { ddict = load_zs_ddict(zr, (size_t)scan.zsdic_sz); free(zr); }
            }
        }
    }

    if (scan.narcs > 1) qsort(scan.arcs, (size_t)scan.narcs, sizeof *scan.arcs, cmp_archive);

    uint64_t total_kb = 0;
    for (int i = 0; i < scan.narcs; i++) {
        uint64_t kb = (scan.arcs[i].size + 1023) / 1024;
        total_kb += kb ? kb : 1;
    }
    int total_units = total_kb > 0x3FFFFFFFull ? 0x3FFFFFFF : (int)(total_kb ? total_kb : 1);

    const char *te = getenv("LARECOMP_PRECOMP_THREADS");
    int nthreads = te ? atoi(te) : 4;
    if (nthreads < 1) nthreads = 1;
    if (nthreads > 6) nthreads = 6;

    uint64_t *seen = calloc(PRECOMP_SEEN_CAP, sizeof *seen);
    int total_built = 0, total_skipped = 0, total_failed = 0;
    uint64_t done_kb = 0;

    for (int i = 0; i < scan.narcs && !atomic_load_explicit(&g_pc_cancel, memory_order_acquire); i++) {
        const ShaderArchive *a = &scan.arcs[i];
        const char *slash = strrchr(a->rel, '/');
        const char *short_name = slash ? slash + 1 : a->rel;
        uint64_t arc_kb = (a->size + 1023) / 1024;
        if (!arc_kb) arc_kb = 1;

        char detail[128];
        snprintf(detail, sizeof detail, "(%d/%d) %.64s", i + 1, scan.narcs, short_name);
        set_prog(3, (int)done_kb, total_units, total_built, total_skipped, total_failed, false, detail);

        size_t raw_sz = 0;
        uint8_t *raw = a->host_path ? read_host_file(a->host_path, &raw_sz)
                                    : (raw_sz = (size_t)a->size, read_fd_range(img_fd, a->off, raw_sz));
        if (!raw) { done_kb += arc_kb; continue; }

        size_t dec_sz = 0;
        uint8_t *dec = decompress_archive(raw, raw_sz, ddict, &dec_sz);
        if (dec != raw) free(raw);
        if (!dec) { done_kb += arc_kb; continue; }

        PrecompJob *jobs = NULL;
        int njobs = 0;
        collect_bfsha_jobs(dec, dec_sz, seen, &jobs, &njobs);
        if (njobs > 0 && seen) {
            PrecompBatch batch = {.jobs = jobs, .njobs = njobs};
            int nt = nthreads < njobs ? nthreads : njobs;
            pthread_t ths[6];
            int started = 0;
            for (int t = 0; t < nt; t++) {
                if (pthread_create(&ths[started], NULL, precomp_worker, &batch) == 0) started++;
            }
            if (started == 0) precomp_worker(&batch);
            else {
                // Poll progress smoothly while workers run
                while (atomic_load_explicit(&batch.done_jobs, memory_order_relaxed) < njobs) {
                    int dj = atomic_load_explicit(&batch.done_jobs, memory_order_relaxed);
                    int b = atomic_load_explicit(&batch.built, memory_order_relaxed);
                    int sk = atomic_load_explicit(&batch.skipped, memory_order_relaxed);
                    int fl = atomic_load_explicit(&batch.failed, memory_order_relaxed);
                    uint64_t cur_kb = done_kb + (arc_kb * (uint64_t)dj) / (uint64_t)njobs;
                    snprintf(detail, sizeof detail, "(%d/%d) %.48s [%d/%d]", i + 1, scan.narcs, short_name, dj, njobs);
                    set_prog(3, (int)cur_kb, total_units, total_built + b, total_skipped + sk, total_failed + fl, false, detail);
                    if (atomic_load_explicit(&g_pc_cancel, memory_order_acquire) && dj >= njobs) break;
                    usleep(40000);
                    bool all_done = true;
                    // Re-check if cancel left workers exiting early
                    if (atomic_load_explicit(&g_pc_cancel, memory_order_acquire)) break;
                    (void)all_done;
                }
                for (int t = 0; t < started; t++) pthread_join(ths[t], NULL);
            }
            total_built += atomic_load_explicit(&batch.built, memory_order_relaxed);
            total_skipped += atomic_load_explicit(&batch.skipped, memory_order_relaxed);
            total_failed += atomic_load_explicit(&batch.failed, memory_order_relaxed);
        }
        free(jobs);
        free(dec);
        done_kb += arc_kb;
    }

    bool cancelled = atomic_load_explicit(&g_pc_cancel, memory_order_acquire) != 0;
    if (!cancelled && scan.narcs > 0) {
        write_stamp(env_flags, trans_hash, mw_id_hash, bda_on, (uint32_t)scan.narcs,
                    (uint32_t)total_built, (uint32_t)total_skipped, (uint32_t)total_failed);
    }
    LOG("[precomp] RomFS pre-compile %s: %d compiled, %d cached, %d failed (%d archives) in %.1fs\n",
        cancelled ? "skipped" : "complete", total_built, total_skipped, total_failed, scan.narcs,
        (SDL_GetTicksNS() - t0) / 1e9);

    free(seen);
    if (ddict) ZSTD_freeDDict(ddict);
    if (img_fd >= 0) close(img_fd);
    for (int i = 0; i < scan.narcs; i++) { free(scan.arcs[i].rel); free(scan.arcs[i].host_path); }
    free(scan.arcs);

    set_prog(4, total_units, total_units, total_built, total_skipped, total_failed, true, "");
    atomic_store_explicit(&g_pc_done, 1, memory_order_release);
    atomic_store_explicit(&g_pc_running, 0, memory_order_release);
    return NULL;
}

void vk_precomp_start(const char *root) {
    if (atomic_exchange(&g_pc_running, 1)) return;
    atomic_store_explicit(&g_pc_cancel, 0, memory_order_release);
    atomic_store_explicit(&g_pc_done, 0, memory_order_release);
    pthread_mutex_lock(&g_pc_mu);
    memset(&g_pc_prog, 0, sizeof g_pc_prog);
    g_pc_prog.phase = 1;
    snprintf(g_pc_root, sizeof g_pc_root, "%s", (root && *root) ? root : "extracted");
    pthread_mutex_unlock(&g_pc_mu);
    pthread_t t;
    if (pthread_create(&t, NULL, precomp_thread, NULL) == 0) {
        pthread_detach(t);
    } else {
        set_prog(4, 1, 1, 0, 0, 0, true, "");
        atomic_store_explicit(&g_pc_done, 1, memory_order_release);
        atomic_store_explicit(&g_pc_running, 0, memory_order_release);
    }
}

void vk_precomp_cancel(void) {
    atomic_store_explicit(&g_pc_cancel, 1, memory_order_release);
}

void vk_precomp_progress(VkPrecompProgress *out) {
    if (!out) return;
    pthread_mutex_lock(&g_pc_mu);
    *out = g_pc_prog;
    pthread_mutex_unlock(&g_pc_mu);
}

bool vk_precomp_done(void) {
    return atomic_load_explicit(&g_pc_done, memory_order_acquire) != 0;
}

#endif  // __ANDROID__
