#pragma once
// Static 1:1 G-buffer framebuffer-fetch prover for translated Maxwell VS+FS GLSL.
// Included by runtime/nvn/vulkan/exec.c and hashed into AOT_TRANS_SRC_HASH so any change
// here automatically invalidates stale fb_fetch_cand_mask entries in prog_manifest.bin.
#include <ctype.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool fb_parse_lit(const char **pp, const char *lit) {
    size_t n = strlen(lit);
    if (strncmp(*pp, lit, n) != 0) return false;
    *pp += n;
    return true;
}

// Strict bounded ASCII decimal parser: requires >=1 digit, no sign/whitespace, checks max_val without UB.
static bool fb_parse_u32_bound(const char **pp, uint32_t max_val, int *out) {
    const char *p = *pp;
    if (*p < '0' || *p > '9') return false;
    uint32_t v = 0;
    while (*p >= '0' && *p <= '9') {
        uint32_t d = (uint32_t)(*p++ - '0');
        if (d > max_val || v > (max_val - d) / 10u) return false;
        v = v * 10u + d;
    }
    *pp = p;
    if (out) *out = (int)v;
    return true;
}

static bool fb_has_word(const char *line, const char *word) {
    size_t wlen = strlen(word);
    for (const char *p = line; (p = strstr(p, word)) != NULL; p += wlen) {
        bool left_ok = (p == line) || (!isalnum((unsigned char)p[-1]) && p[-1] != '_');
        bool right_ok = (!isalnum((unsigned char)p[wlen]) && p[wlen] != '_');
        if (left_ok && right_ok) return true;
    }
    return false;
}

// Registers a GLSL slice [line, limit) assigns ("rN = ...", not "=="): count, and up to 16 of them in out[].
// Returns 17 (fail-closed kill-all) on integer overflow or register >= 256.
static int line_assigned_regs_prefix(const char *line, const char *limit, uint8_t *out) {
    int n = 0;
    for (const char *q = line; *q && (!limit || q < limit); q++) {
        if (*q != 'r' || (q > line && (isalnum((unsigned char)q[-1]) || q[-1] == '_' || q[-1] == '.'))) continue;
        const char *d = q + 1;
        if ((limit && d >= limit) || *d < '0' || *d > '9') continue;
        uint32_t r = 0;
        bool overflow = false;
        while ((!limit || d < limit) && *d >= '0' && *d <= '9') {
            uint32_t digit = (uint32_t)(*d++ - '0');
            if (r > 255u) overflow = true;
            else r = r * 10u + digit;
        }
        if ((!limit || d < limit) && (isalnum((unsigned char)*d) || *d == '_')) continue;
        while ((!limit || d < limit) && (*d == ' ' || *d == '\t')) d++;
        if ((limit && d >= limit) || d[0] != '=' || ((!limit || d + 1 < limit) && d[1] == '=')) continue;
        if (overflow || r >= 256u) return 17;
        if (n < 16) out[n] = (uint8_t)r;
        n++;
    }
    return n;
}

static int line_assigned_regs(const char *line, uint8_t *out) {
    return line_assigned_regs_prefix(line, NULL, out);
}

// A line opening a loop (the translator's `for (;;)`, the branchy `for (guard ...) switch (pc)` state machine, while).
static bool line_opens_loop(const char *line) {
    return !strncmp(line, "for (", 5) || !strncmp(line, "while (", 7) || !strncmp(line, "switch (", 8);
}

// The registers assigned anywhere in the block that opens on the line at src (up to its matching brace), as a bitset.
static void block_assigned_regs(const char *src, uint8_t set[32]) {
    memset(set, 0, 32);
    int depth = 0;
    for (const char *p = src; *p;) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        char line[1024];
        size_t cl = len < sizeof line - 1 ? len : sizeof line - 1;
        memcpy(line, p, cl); line[cl] = 0;
        if (len >= sizeof line) memset(set, 0xFF, 32);
        uint8_t asg[16] = {0};
        int na = line_assigned_regs(line, asg);
        if (na > 16) memset(set, 0xFF, 32);
        else for (int i = 0; i < na; i++) set[asg[i] >> 3] |= (uint8_t)(1u << (asg[i] & 7));
        for (size_t i = 0; i < len; i++) depth += p[i] == '{' ? 1 : p[i] == '}' ? -1 : 0;
        if (depth <= 0) break;
        p = eol ? eol + 1 : p + len;
    }
}

// Scans shader header declarations (before `void main()`) for `flat` or `noperspective` varyings v0..v31.
// Returns false (fail closed) on malformed/overflowing varying index on a qualified line.
static bool header_collect_non_smooth_varyings(const char *src, uint32_t *bad_mask) {
    const char *mpos = strstr(src, "void main()");
    if (!mpos) return false;
    for (const char *p = src; p < mpos;) {
        const char *eol = strchr(p, '\n');
        if (!eol || eol > mpos) eol = mpos;
        size_t len = (size_t)(eol - p);
        if (len >= 1024) return false;
        char line[1024];
        memcpy(line, p, len);
        line[len] = 0;
        if (fb_has_word(line, "flat") || fb_has_word(line, "noperspective")) {
            bool found_v = false;
            for (const char *q = line; *q; q++) {
                if (*q != 'v' || (q > line && (isalnum((unsigned char)q[-1]) || q[-1] == '_' || q[-1] == '.'))) continue;
                const char *d = q + 1;
                if (*d < '0' || *d > '9') continue;
                int vk = -1;
                if (!fb_parse_u32_bound(&d, 31u, &vk)) return false;
                if (isalnum((unsigned char)*d) || *d == '_') continue;
                *bad_mask |= (1u << vk);
                found_v = true;
            }
            if (!found_v && (fb_has_word(line, "in") || fb_has_word(line, "out"))) return false;
        }
        if (eol >= mpos) break;
        p = eol + 1;
    }
    return true;
}

// Exact parsers for VS statements (zero %d sscanf).
static bool parse_vs_pos_reg(const char *line, int *c_out, int *r0_out) {
    const char *q = line;
    if (!fb_parse_lit(&q, "gl_Position[") || !fb_parse_u32_bound(&q, 3u, c_out) ||
        !fb_parse_lit(&q, "] = uintBitsToFloat(r") || !fb_parse_u32_bound(&q, 255u, r0_out) ||
        !fb_parse_lit(&q, ");") || *q != '\0')
        return false;
    return true;
}
static bool parse_vs_pos_any(const char *line, int *c_out) {
    const char *q = line;
    if (!fb_parse_lit(&q, "gl_Position[") || !fb_parse_u32_bound(&q, 3u, c_out) || !fb_parse_lit(&q, "]"))
        return false;
    while (*q == ' ' || *q == '\t') q++;
    return q[0] == '=' && q[1] != '=';
}
static bool parse_vs_var_reg(const char *line, int *vk_out, int *c_out, int *r0_out) {
    const char *q = line;
    if (!fb_parse_lit(&q, "v") || !fb_parse_u32_bound(&q, 31u, vk_out) ||
        !fb_parse_lit(&q, "[") || !fb_parse_u32_bound(&q, 3u, c_out) ||
        !fb_parse_lit(&q, "] = uintBitsToFloat(r") || !fb_parse_u32_bound(&q, 255u, r0_out) ||
        !fb_parse_lit(&q, ");") || *q != '\0')
        return false;
    return true;
}
static bool parse_vs_var_any(const char *line, int *vk_out, int *c_out) {
    const char *q = line;
    if (!fb_parse_lit(&q, "v") || !fb_parse_u32_bound(&q, 31u, vk_out) ||
        !fb_parse_lit(&q, "[") || !fb_parse_u32_bound(&q, 3u, c_out) || !fb_parse_lit(&q, "]"))
        return false;
    while (*q == ' ' || *q == '\t') q++;
    return q[0] == '=' && q[1] != '=';
}
static bool parse_vs_add(const char *line, int *r0, int *r1, int *r2, bool *neg) {
    const char *q = line;
    if (!fb_parse_lit(&q, "r") || !fb_parse_u32_bound(&q, 255u, r0) ||
        !fb_parse_lit(&q, " = floatBitsToUint((uintBitsToFloat(r") || !fb_parse_u32_bound(&q, 255u, r1))
        return false;
    if (fb_parse_lit(&q, ") + uintBitsToFloat(r")) {
        if (!fb_parse_u32_bound(&q, 255u, r2) || !fb_parse_lit(&q, ")));") || *q != '\0') return false;
        *neg = false;
        return true;
    }
    if (fb_parse_lit(&q, ") + (-uintBitsToFloat(r")) {
        if (!fb_parse_u32_bound(&q, 255u, r2) || !fb_parse_lit(&q, "))));") || *q != '\0') return false;
        *neg = true;
        return true;
    }
    return false;
}
static bool parse_vs_mul_half(const char *line, int *r0, int *r1) {
    const char *q = line;
    if (!fb_parse_lit(&q, "r") || !fb_parse_u32_bound(&q, 255u, r0) ||
        !fb_parse_lit(&q, " = floatBitsToUint((uintBitsToFloat(r") || !fb_parse_u32_bound(&q, 255u, r1) ||
        !fb_parse_lit(&q, ") * uintBitsToFloat(0x3f000000u)));") || *q != '\0')
        return false;
    return true;
}

// Statically proves which fragment texture slots (0..15) sample ONLY the exact 1:1 current fragment pixel:
// VS must compute vK.w = gl_Position.w, vK.x = (w + pos.x) * 0.5, vK.y = (w - pos.y) * 0.5 (smooth perspective-correct
// varying with negative-height Vulkan viewport and no post-body flip_y/flip_x);
// FS must sample tS ONLY with vec2(vK.x * (1/vK.w), vK.y * (1/vK.w)) (no offset, refraction, gather, or tsize).
static uint16_t analyze_1to1_gbuf_slots(const char *vs, const char *fs, bool flip_y, bool flip_x) {
    if (!vs || !fs || flip_y || flip_x) return 0;
    uint32_t non_smooth_v = 0;
    if (!header_collect_non_smooth_varyings(vs, &non_smooth_v)) return 0;
    if (!header_collect_non_smooth_varyings(fs, &non_smooth_v)) return 0;

    // ---- vertex shader: value ids
    int32_t val[256];
    for (int i = 0; i < 256; i++) val[i] = i + 1;
    int32_t next_id = 1000;
    int32_t add_res[256], add_a[256], add_b[256], mh_res[256], mh_a[256], mh_b[256];
    uint8_t add_neg[256], mh_neg[256];
    int32_t pos_v[4] = {-1, -1, -1, -1};
    int32_t v_w[32], vx_a[32], vx_b[32], vy_a[32], vy_b[32];
    uint8_t vx_neg[32], vy_neg[32];
    memset(add_res, 0, sizeof add_res); memset(mh_res, 0, sizeof mh_res);
    memset(v_w, -1, sizeof v_w);
    memset(vx_a, -1, sizeof vx_a); memset(vx_b, -1, sizeof vx_b);
    memset(vy_a, -1, sizeof vy_a); memset(vy_b, -1, sizeof vy_b);
    memset(vx_neg, 0, sizeof vx_neg); memset(vy_neg, 0, sizeof vy_neg);
    uint8_t vblk_if[32] = {0}, vblk_loop[32] = {0}, vblk_set[32][32], vloop_set[32][32];
    int vdepth = 0, vif = 0, vloop = 0;

    for (const char *p = vs; *p;) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        const char *s = p;
        while (len && (*s == ' ' || *s == '\t')) s++, len--;
        if (len > 0) {
            if (len >= 1024) return 0;  // conservatively bail on unexpectedly huge line
            char line[1024];
            memcpy(line, s, len); line[len] = 0;
            bool has_open = strchr(line, '{') != NULL, has_close = strchr(line, '}') != NULL;
            if (!strncmp(line, "} else", 6)) {
                // (same `if` block continues: its assigned set keeps growing)
            } else if (has_open && !has_close) {
                if (vdepth == 32) return 0;
                vblk_if[vdepth] = !strncmp(line, "if (", 4);
                vblk_loop[vdepth] = line_opens_loop(line);
                memset(vblk_set[vdepth], 0, 32);
                if (vblk_loop[vdepth]) {
                    block_assigned_regs(s, vloop_set[vdepth]);
                    for (int r = 0; r < 256; r++)
                        if (vloop_set[vdepth][r >> 3] & (1u << (r & 7))) val[r] = next_id++;
                }
                vif += vblk_if[vdepth];
                vloop += vblk_loop[vdepth];
                vdepth++;
            } else if (has_close && !has_open && vdepth > 0) {
                vdepth--;
                vif -= vblk_if[vdepth];
                vloop -= vblk_loop[vdepth];
                for (int r = 0; r < 256; r++) {
                    if (!(vblk_set[vdepth][r >> 3] & (1u << (r & 7)))) continue;
                    if (vblk_if[vdepth] || vblk_loop[vdepth]) val[r] = next_id++;
                    if (vdepth > 0) vblk_set[vdepth - 1][r >> 3] |= (uint8_t)(1u << (r & 7));
                }
            }
            if (!strncmp(line, "case ", 5) || !strncmp(line, "default:", 8)) {
                for (int d = 0; d < vdepth; d++)
                    if (vblk_loop[d])
                        for (int r = 0; r < 256; r++)
                            if (vloop_set[d][r >> 3] & (1u << (r & 7))) val[r] = next_id++;
            }
            if (vif > 0 && !vloop && (strstr(line, "break;") || strstr(line, "exit_now") || strstr(line, "return"))) return 0;
            uint8_t asg[16] = {0};
            int na = line_assigned_regs(line, asg);
            int c = -1, r0 = -1, r1 = -1, r2 = -1, vk = -1;
            bool add_is_neg = false;
            int32_t nres_kind = 0, na_v = -1, nb_v = -1; uint8_t nneg = 0;  // 1 add, 2 mul-half
            int lead = -1;
            if (parse_vs_pos_reg(line, &c, &r0)) {
                pos_v[c] = vif || vloop ? -1 : val[r0];
            } else if (parse_vs_pos_any(line, &c)) {
                pos_v[c] = -1;
            } else if (parse_vs_var_reg(line, &vk, &c, &r0)) {
                bool mh = !vif && !vloop && mh_res[r0] == val[r0];
                if (c == 3) v_w[vk] = vif || vloop ? -1 : val[r0];
                else if (c == 0) { vx_a[vk] = mh ? mh_a[r0] : -1; vx_b[vk] = mh ? mh_b[r0] : -1; vx_neg[vk] = mh_neg[r0]; }
                else if (c == 1) { vy_a[vk] = mh ? mh_a[r0] : -1; vy_b[vk] = mh ? mh_b[r0] : -1; vy_neg[vk] = mh_neg[r0]; }
            } else if (parse_vs_var_any(line, &vk, &c)) {
                if (c == 3) v_w[vk] = -1;
                else if (c == 0) { vx_a[vk] = -1; vx_b[vk] = -1; vx_neg[vk] = 0; }
                else if (c == 1) { vy_a[vk] = -1; vy_b[vk] = -1; vy_neg[vk] = 0; }
            } else if (na == 1 && parse_vs_add(line, &r0, &r1, &r2, &add_is_neg)) {
                lead = r0, nres_kind = 1, na_v = val[r1], nb_v = val[r2], nneg = add_is_neg ? 1 : 0;
            } else if (na == 1 && parse_vs_mul_half(line, &r0, &r1) && add_res[r1] == val[r1]) {
                lead = r0, nres_kind = 2, na_v = add_a[r1], nb_v = add_b[r1], nneg = add_neg[r1];
            }
            if (na > 16) {
                for (int r = 0; r < 256; r++) val[r] = next_id++;
                if (vdepth > 0) memset(vblk_set[vdepth - 1], 0xFF, 32);
            } else {
                for (int i = 0; i < na; i++) {
                    val[asg[i]] = next_id++;
                    if (vdepth > 0) vblk_set[vdepth - 1][asg[i] >> 3] |= (uint8_t)(1u << (asg[i] & 7));
                }
            }
            if (lead >= 0 && nres_kind == 1) add_res[lead] = val[lead], add_a[lead] = na_v, add_b[lead] = nb_v, add_neg[lead] = nneg;
            if (lead >= 0 && nres_kind == 2) mh_res[lead] = val[lead], mh_a[lead] = na_v, mh_b[lead] = nb_v, mh_neg[lead] = nneg;
        }
        p = eol ? eol + 1 : p + strlen(p);
    }
    if (pos_v[0] < 0 || pos_v[1] < 0 || pos_v[3] < 0) return 0;
    uint32_t sv_mask = 0;
    for (int k = 0; k < 32; k++) {
        if (non_smooth_v & (1u << k)) continue;  // flat / noperspective varying cannot prove per-pixel perspective UV!
        if (v_w[k] < 0 || v_w[k] != pos_v[3]) continue;
        bool xok = vx_a[k] >= 0 && !vx_neg[k] &&
                   ((vx_a[k] == pos_v[3] && vx_b[k] == pos_v[0]) || (vx_a[k] == pos_v[0] && vx_b[k] == pos_v[3]));
        bool yok = vy_a[k] >= 0 && vy_neg[k] && vy_a[k] == pos_v[3] && vy_b[k] == pos_v[1];
        if (xok && yok) sv_mask |= 1u << k;
    }
    if (!sv_mask) return 0;

    // ---- fragment shader: register state, merged over if/else.
    const char *mpos = strstr(fs, "void main()");
    if (!mpos) return 0;
    typedef struct { uint8_t kind[256], var[256], fw[256]; int32_t mv[256]; } FsRegs;  // kind 1=vx 2=vy 3=vw 4=invw 5=uvx 6=uvy
    typedef struct { FsRegs cur, snap[16]; uint8_t dirty[16][256]; int32_t fval[256]; } FsState;
    FsState *F = calloc(1, sizeof *F);
    if (!F) return 0;
    for (int i = 0; i < 256; i++) F->fval[i] = i + 1;
    int32_t fnext = 1000;
    uint8_t sis_if[16] = {0}, sis_loop[16] = {0}, sloop_set[16][32];
    int sp_d = 0;
    uint32_t proven = 0, bad = 0;
    bool fail = false;
#define FS_SAME(A, B, q) ((A).kind[q] == (B).kind[q] && (A).var[q] == (B).var[q] && (A).fw[q] == (B).fw[q] && (A).mv[q] == (B).mv[q])
#define FS_CLR(R, q) ((R).kind[q] = 0, (R).var[q] = 0, (R).fw[q] = 0, (R).mv[q] = 0)

    for (const char *p = mpos; *p && !fail;) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p) : strlen(p);
        const char *s = p;
        while (len && (*s == ' ' || *s == '\t')) s++, len--;
        if (len > 0) {
            if (len >= 1024) { fail = true; break; }
            char line[1024];
            memcpy(line, s, len); line[len] = 0;
            FsRegs *K = &F->cur;
            if (!strncmp(line, "} else {", 8)) {
                if (sp_d > 0 && sis_if[sp_d - 1]) {
                    int t = sp_d - 1;
                    for (int q = 0; q < 256; q++)
                        if (!FS_SAME(*K, F->snap[t], q)) F->dirty[t][q] = 1;
                    *K = F->snap[t];
                }
            } else {
                bool has_open = strchr(line, '{') != NULL;
                bool has_close = strchr(line, '}') != NULL;
                if (has_open && !has_close) {
                    if (sp_d == 16) { fail = true; break; }
                    bool is_if = !strncmp(line, "if (", 4);
                    sis_if[sp_d] = is_if ? 1 : 0;
                    sis_loop[sp_d] = line_opens_loop(line);
                    if (is_if) {
                        F->snap[sp_d] = *K;
                        memset(F->dirty[sp_d], 0, sizeof F->dirty[sp_d]);
                    }
                    if (sis_loop[sp_d]) {
                        block_assigned_regs(s, sloop_set[sp_d]);
                        for (int q = 0; q < 256; q++)
                            if (sloop_set[sp_d][q >> 3] & (1u << (q & 7))) FS_CLR(*K, q);
                    }
                    sp_d++;
                } else if (has_close && !has_open) {
                    if (sp_d > 0) {
                        sp_d--;
                        if (sis_if[sp_d]) {
                            for (int q = 0; q < 256; q++)
                                if (F->dirty[sp_d][q] || !FS_SAME(*K, F->snap[sp_d], q)) FS_CLR(*K, q);
                        }
                        if (sis_loop[sp_d])
                            for (int q = 0; q < 256; q++)
                                if (sloop_set[sp_d][q >> 3] & (1u << (q & 7))) FS_CLR(*K, q);
                    }
                }
                if (!strncmp(line, "case ", 5) || !strncmp(line, "default:", 8)) {
                    for (int d = 0; d < sp_d; d++)
                        if (sis_loop[d])
                            for (int q = 0; q < 256; q++)
                                if (sloop_set[d][q >> 3] & (1u << (q & 7))) FS_CLR(*K, q);
                }
            }
            // Scan EVERY texture / tsize reference on the line (handles multiple calls per line & all offset/proj forms).
            for (const char *scan = line; *scan && !fail; ) {
                const char *tp = NULL;
                int kind = 0;  // 1=texture, 2=textureLod, 3=bad texture op, 4=tsize
                static const struct { const char *pat; int kind; } k_ops[] = {
                    {"texture(t", 1}, {"textureLod(t", 2},
                    {"texelFetchOffset(t", 3}, {"textureOffset(t", 3}, {"textureLodOffset(t", 3},
                    {"textureGradOffset(t", 3}, {"textureProj(t", 3}, {"textureProjLod(t", 3},
                    {"textureGatherOffset(t", 3}, {"textureGather(t", 3}, {"texelFetch(t", 3},
                    {"textureGrad(t", 3}, {"textureQueryLod(t", 3}, {"tsize", 4},
                };
                for (size_t oi = 0; oi < sizeof k_ops / sizeof k_ops[0]; oi++) {
                    const char *m = strstr(scan, k_ops[oi].pat);
                    if (m && (!tp || m < tp)) {
                        if (m == line || (!isalnum((unsigned char)m[-1]) && m[-1] != '_')) {
                            tp = m;
                            kind = k_ops[oi].kind;
                        }
                    }
                }
                if (!tp) break;
                if (kind == 1 || kind == 2) {
                    const char *tnum = strchr(tp, '(');
                    if (tnum) tnum++;
                    int slot = -1, ru = -1, rv = -1;
                    bool exact_call = false;
                    if (tnum) {
                        const char *q = tnum;
                        if (fb_parse_lit(&q, "t") && fb_parse_u32_bound(&q, 63u, &slot)) {
                            if (fb_parse_lit(&q, ", vec2(uintBitsToFloat(r") &&
                                fb_parse_u32_bound(&q, 255u, &ru) &&
                                fb_parse_lit(&q, "), uintBitsToFloat(r") &&
                                fb_parse_u32_bound(&q, 255u, &rv)) {
                                if (kind == 1) {
                                    exact_call = fb_parse_lit(&q, ")))");
                                } else {
                                    const char *q2 = q;
                                    exact_call = fb_parse_lit(&q, ")), 0.0f)") || fb_parse_lit(&q2, ")), 0.0)");
                                }
                            }
                        } else if (tnum[0] == 't' && tnum[1] >= '0' && tnum[1] <= '9') {
                            fail = true;  // oversized/overflowing sampler number: fail closed!
                            break;
                        }
                    }
                    if (exact_call) {
                        if (slot >= 0 && slot < 16) {
                            // Reject if ANY assignment earlier on the SAME line clobbered ru or rv (or overflowed)!
                            uint8_t pre_asg[16] = {0};
                            int na_pre = line_assigned_regs_prefix(line, tp, pre_asg);
                            bool clobbered = (na_pre > 16);
                            for (int pi = 0; !clobbered && pi < na_pre; pi++)
                                if (pre_asg[pi] == (uint8_t)ru || pre_asg[pi] == (uint8_t)rv) clobbered = true;
                            if (!clobbered && K->kind[ru] == 5 && K->kind[rv] == 6 && K->var[ru] == K->var[rv])
                                proven |= 1u << slot;
                            else
                                bad |= 1u << slot;
                        }
                    } else if (slot >= 0 && slot < 16) {
                        bad |= 1u << slot;
                    }
                } else {
                    const char *d = tp;
                    while (*d && (*d < '0' || *d > '9')) d++;
                    int slot = -1;
                    if (*d) {
                        if (!fb_parse_u32_bound(&d, 63u, &slot)) { fail = true; break; }
                        if (slot >= 0 && slot < 16) bad |= 1u << slot;
                    }
                }
                scan = tp + 1;
            }
            if (fail) break;
            // Track register assignments: leading `rD = <pattern>` (only when it is the line's one assignment).
            uint8_t asg[16] = {0};
            int na = line_assigned_regs(line, asg);
            int rd = -1, ra = -1, rb = -1, vk = -1, vc = -1, mr = -1;
            uint8_t nk = 0, nv = 0, nfw = 0;
            int32_t nmv = 0;
            const char *lhs = line;
            if (na == 1 && fb_parse_lit(&lhs, "r") && fb_parse_u32_bound(&lhs, 255u, &rd) && fb_parse_lit(&lhs, " = ")) {
                const char *rhs = lhs;
                const char *q = rhs;
                if (fb_parse_lit(&q, "as_u(v") && fb_parse_u32_bound(&q, 31u, &vk) &&
                    fb_parse_lit(&q, "[") && fb_parse_u32_bound(&q, 3u, &vc) &&
                    fb_parse_lit(&q, "]") && (sv_mask & (1u << vk)) && (vc == 0 || vc == 1 || vc == 3)) {
                    bool ok = false;
                    const char *t1 = q, *t2 = q, *t3 = q, *t4 = q;
                    if (fb_parse_lit(&t1, ");") && *t1 == '\0') {
                        ok = true;
                    } else if (fb_parse_lit(&t2, " * gl_FragCoord.w);") && *t2 == '\0') {
                        ok = true; nfw = 1;
                    } else if (fb_parse_lit(&t3, " * uintBitsToFloat(r") && fb_parse_u32_bound(&t3, 255u, &mr) &&
                               fb_parse_lit(&t3, "));") && *t3 == '\0') {
                        ok = true; nmv = F->fval[mr];
                    } else if (fb_parse_lit(&t4, " * gl_FragCoord.w * uintBitsToFloat(r") &&
                               fb_parse_u32_bound(&t4, 255u, &mr) && fb_parse_lit(&t4, "));") && *t4 == '\0') {
                        ok = true; nfw = 1; nmv = F->fval[mr];
                    }
                    if (ok) nk = vc == 0 ? 1 : vc == 1 ? 2 : 3, nv = (uint8_t)vk;
                    else nfw = 0, nmv = 0;
                } else {
                    q = rhs;
                    if (fb_parse_lit(&q, "floatBitsToUint((1.0f / uintBitsToFloat(r") &&
                        fb_parse_u32_bound(&q, 255u, &ra) && fb_parse_lit(&q, ")));") && *q == '\0' &&
                        K->kind[ra] == 3) {
                        nk = 4, nv = K->var[ra], nfw = K->fw[ra], nmv = K->mv[ra];
                    } else {
                        q = rhs;
                        if (fb_parse_lit(&q, "floatBitsToUint((uintBitsToFloat(r") &&
                            fb_parse_u32_bound(&q, 255u, &ra) &&
                            fb_parse_lit(&q, ") * uintBitsToFloat(r") &&
                            fb_parse_u32_bound(&q, 255u, &rb) && fb_parse_lit(&q, ")));") && *q == '\0' &&
                            K->kind[ra] && K->kind[rb] && K->var[ra] == K->var[rb] &&
                            K->fw[ra] == K->fw[rb] && K->mv[ra] == K->mv[rb]) {
                            if ((K->kind[ra] == 1 && K->kind[rb] == 4) || (K->kind[rb] == 1 && K->kind[ra] == 4)) nk = 5;
                            else if ((K->kind[ra] == 2 && K->kind[rb] == 4) || (K->kind[rb] == 2 && K->kind[ra] == 4)) nk = 6;
                            if (nk) nv = K->var[ra], nfw = K->fw[ra], nmv = K->mv[ra];
                        } else {
                            q = rhs;
                            if (fb_parse_lit(&q, "r") && fb_parse_u32_bound(&q, 255u, &ra) &&
                                fb_parse_lit(&q, ";") && *q == '\0') {
                                nk = K->kind[ra], nv = K->var[ra], nfw = K->fw[ra], nmv = K->mv[ra];
                            }
                        }
                    }
                }
            } else {
                rd = -1;
            }
            if (na > 16) {
                for (int q = 0; q < 256; q++) FS_CLR(*K, q), F->fval[q] = fnext++;
            } else {
                for (int i = 0; i < na; i++) FS_CLR(*K, asg[i]), F->fval[asg[i]] = fnext++;
            }
            if (rd >= 0) K->kind[rd] = nk, K->var[rd] = nv, K->fw[rd] = nfw, K->mv[rd] = nmv;
        }
        p = eol ? eol + 1 : p + strlen(p);
    }
#undef FS_SAME
#undef FS_CLR
    free(F);
    return fail ? 0 : (uint16_t)(proven & ~bad);
}
