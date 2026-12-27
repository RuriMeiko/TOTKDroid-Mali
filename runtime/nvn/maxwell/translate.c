// Maxwell (SM 5.x) shader binary -> Metal Shading Language, or Vulkan GLSL (key->glsl; contract in shader.h).
//
// The binary is an NVN header (0x30), the shader program header (SPH, 0x50; graphics stages), then
// instructions in groups of four 64-bit words (one scheduling word + three instructions).
// Registers are emitted as `uint` variables; float ops use as_type<> conversions. Shaders with
// branches become a `switch (pc)` state machine with explicit SSY/PBK/PCNT stacks.
//
// GLSL: the instruction body is generated in the MSL spelling and converted by glsl_rewrite() (a token-aware
// pass: as_type<T>() -> as_u/as_f overloads, float4 -> vec4, ulong -> uint64_t, char()/short() casts -> sx8/sx16,
// in.x / out.x stage I/O -> GLSL globals and built-ins), helpers with MSL names (saturate, fmin, clz, mulhi, ...)
// are defined in the GLSL prelude, and the structurally different constructs (texture lookups, global memory,
// half-float packing, subgroup shuffles, barriers, discard, declarations and entry point) are emitted per dialect.
// The MSL text is byte-identical to the MSL-only translator (tools/test_translate.c checks it).
#if defined(_WIN32)
#include <malloc.h>  // alloca
#endif
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "shader.h"

// fragment output kinds (ShaderKey rt_kind): 1 / 2 signed / unsigned integer; 5 / 6 unsigned 16 / 8-bit, 7 / 8 signed
#define RT_SINT(k) ((k) == 1 || (k) == 7 || (k) == 8)
#define RT_UINT(k) ((k) == 2 || (k) == 5 || (k) == 6)

uint64_t maxwell_gmem_base, maxwell_gmem_size;
bool maxwell_gmem_map_all;
bool maxwell_gmem_bda;
bool maxwell_gmem_bda_compute;
int maxwell_gmem_chunk_shift;
bool maxwell_no_int64;
unsigned maxwell_subgroup_stages = ~0u;
bool maxwell_gmem_miss_log;
unsigned maxwell_gmem_miss_stages = ~0u;
#define GMISS_ON(st) (maxwell_gmem_miss_log && (maxwell_gmem_miss_stages >> (st) & 1u))
bool maxwell_brx_window;
bool maxwell_static_stacks;
bool maxwell_structured;
bool maxwell_struct_skips = true;  // (structure: forward jumps out of a region as guarded skips; LARECOMP_NO_STRUCT_SKIPS)
bool maxwell_gfind_cache = true;  // (gfind: the last range found first; LARECOMP_NO_GFIND_CACHE)
bool maxwell_no_switch;
bool maxwell_no_local_struct;
bool maxwell_native_half;
bool maxwell_fast_minmax;
bool maxwell_cb_window;
bool maxwell_cb1_opaque;
bool maxwell_finite_position;
bool maxwell_state_ifchain;  // (exec.c: Mali r49p1 state machines as if / else chains; issue #193)
bool maxwell_state_split;    // (and long straight-line cases split)
bool maxwell_iadd32_plain;   // (IADD32I with neither carry in nor out as a plain 32-bit add; r49p1 only)
const uint8_t *maxwell_dbg_code;
uint32_t maxwell_dbg_pc;
int maxwell_dbg_reg;
const uint8_t *maxwell_dbg_vs;

#define RZ 255
#define LMEM_WORDS 256   // local memory per invocation (1 KB)
#define SMEM_WORDS 4096  // shared memory per workgroup (16 KB)
#define PT 7

typedef struct {
    char *buf;
    size_t len, cap;
} Str;

static void sp(Str *s, const char *fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (s->len + n + 1 > s->cap) {
        s->cap = (s->len + n + 1) * 2;
        s->buf = realloc(s->buf, s->cap);
    }
    vsnprintf(s->buf + s->len, n + 1, fmt, ap2);
    va_end(ap2);
    s->len += n;
}

typedef struct {
    const uint8_t *code;   // first instruction group
    size_t ninsts;         // number of 8-byte words to scan
    int stage;
    const ShaderKey *key;
    ShaderInfo *info;
    Str body;
    uint8_t reg_used[256];
    uint8_t pred_used[8];
    uint32_t in_attr_mask, out_attr_mask;
    uint32_t vs_in_comp[32];
    bool uses_branches, uses_cc, uses_local, uses_vid, uses_iid, uses_frag_coord, uses_front_facing, uses_lane;
    bool uses_rscale;  // resolution-scale table (fragment/compute only)
    uint32_t flat_mask;           // fragment inputs using constant (flat) interpolation
    uint32_t noperspective_mask;  // fragment inputs using pass (linear) interpolation
    uint32_t omap_target, omap_depth;
    int tex_slot[8192];           // texture index -> Metal slot + 1
    bool tex_weak[64];            // slot type only guessed (from a size query): the next sample decides
    bool fail;
    bool branchy;  // program uses the pc state machine
    int ipa_mode;  // interpolation mode of the IPA being translated (-1 for plain loads)
    int ipa_mul;   // its multiplier register (mode 1: the result is the "pass" value attr/w times this register)
    // GLSL (fields kept last: the MSL path's layout, including its out-of-range reg_used writes, is unchanged)
    bool glsl;               // emit Vulkan GLSL: dialect-specific constructs here, the rest via glsl_rewrite()
    bool uses_gmem_store;    // STG present: the gmem buffer is not readonly
    bool uses_shared;        // LDS / STS present: workgroup shared memory array
    bool uses_vote;          // VOTE present: the subgroup vote and ballot extensions
    uint32_t cbuf_need[18];  // highest constant vec4 index + 1 per cbuf (array size of the GLSL block)
    bool static_stacks;      // (maxwell_static_stacks) flow_to holds every SYNC / BRK / CONT target
    int32_t *flow_to;        // per instruction index: its resolved target pc (-1: never reached)
    bool structured;         // (maxwell_structured) the body is if / else / for, not the state machine
    int nbrx;                // jump tables read from cbuf 1 (brx_table): each BRX's possible targets
    struct { uint32_t at; int n; uint32_t t[256]; } brx[4];
    uint32_t lmem_const_words;  // local memory words the LDL / STL at constant addresses reach (lmem_words)
    bool uses_revz_rm;          // GLSL: emits REVZ_RM0/REVZ_RM1 spec-constant texture depth flip guards
    bool lmem_dynamic;          // an LDL / STL at a register's address
    uint32_t lmem_sph_bytes;    // the SPH's local memory size (graphics stages; 0: none given)
    // (MW_PERF_IPA, fragment GLSL) what a register holds at this point of the straight-line code: 1 position w as the
    // IPA of 0x7c gives it (gl_FragCoord.w), 2 its reciprocal (MUFU.RCP of a 1); 0 anything else. ipa_w_mark: the value
    // the instruction being translated leaves in register ipa_w_reg (-1 none). (gu-native 1df350c1)
    uint8_t ipa_w[256];
    int ipa_w_reg, ipa_w_mark;
} Ctx;

// Whether this shader's VOTE / SHFL / lane ids use the subgroup (a warp of lanes) or each invocation is one lane by
// itself: GLSL stages other than the vertex one, where the driver has subgroup operations (maxwell_subgroup_stages)
static bool has_lanes(const Ctx *c) {
    return c->glsl && c->stage != STAGE_VERTEX && (maxwell_subgroup_stages >> c->stage & 1u);
}

// The local memory array's size in words, a power of two (its index is masked to it: lmask_). Every invocation zeroes
// it, and an array that big lives in scratch memory: TOTK's material shaders spill one register (STL / LDL [0x0]) and
// zeroed 256 words a pixel - one draw took 100 ms of GPU on the Adreno 830 (2026-10-26). Constant addresses only: the
// words they reach; else the SPH's size (or the whole LMEM_WORDS without one).
static uint32_t lmem_words(const Ctx *c) {
    uint32_t need = c->lmem_const_words;
    if (c->lmem_dynamic) {
        uint32_t sph = (c->lmem_sph_bytes + 3) / 4;
        need = sph ? (sph > need ? sph : need) : LMEM_WORDS;
    }
    uint32_t n = 1;
    while (n < need && n < LMEM_WORDS) n <<= 1;
    return n;
}

static uint64_t bits(uint64_t w, int lo, int n) { return (w >> lo) & ((n == 64) ? ~0ull : ((1ull << n) - 1)); }
static int64_t sbits(uint64_t w, int lo, int n) {
    int64_t v = (int64_t)bits(w, lo, n);
    return (v & (1ll << (n - 1))) ? v - (1ll << n) : v;
}

static void fail(Ctx *c, const char *fmt, ...) {
    if (c->fail) return;
    c->fail = true;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(c->info->error, sizeof c->info->error, fmt, ap);
    va_end(ap);
}

// Branch targets may point at a scheduling word; execution continues at the next instruction.
static uint32_t norm_target(int64_t t) {
    if (t >= 0 && ((t / 8) % 4) == 0) t += 8;
    return (uint32_t)t;
}

// ------------------------------------------------------------------ operands
static const char *reg(Ctx *c, int r, char *buf) {
    if (r == RZ) return "0u";
    c->reg_used[r] = 1;
    sprintf(buf, "r%d", r);
    return buf;
}

#define R(r) reg(c, (r), alloca(16))
#define F(expr) fmt_f(alloca(512), (expr))
static char *fmt_f(char *b, const char *e) { sprintf(b, "as_type<float>(%s)", e); return b; }

static const char *pred(Ctx *c, int p, bool neg, char *buf) {
    if (p == PT) return neg ? "false" : "true";
    c->pred_used[p] = 1;
    sprintf(buf, "%sp%d", neg ? "!" : "", p);
    return buf;
}
#define P(p, n) pred(c, (p), (n), alloca(16))

static const char *cbuf_ref(Ctx *c, int idx, int64_t off, const char *dyn, char *buf) {
    c->info->cbuf_mask |= 1u << idx;
    if (off + 16 > (int64_t)c->info->cbuf_size[idx]) c->info->cbuf_size[idx] = (uint32_t)((off + 16 + 255) & ~255);
    if (dyn) c->info->cbuf_dynamic |= 1u << idx;
    if (!dyn && idx < 18 && off >= 0 && (uint32_t)(off >> 4) + 1 > c->cbuf_need[idx]) c->cbuf_need[idx] = (uint32_t)(off >> 4) + 1;
    // (maxwell_cb1_opaque: shader.h) n * (n + 1) is even: a zero, but only at run time. In the top bit: as bit 0 a compiler
    // sees that `idx << 2` leaves it clear and that `>> 4` drops it, and folds the pair as before
    const char *z = dyn && idx == 1 && maxwell_cb1_opaque && c->glsl ? " + (((cb1[0][0] * (cb1[0][0] + 1u)) & 1u) << 31)" : "";
    if (dyn && off < 0) sprintf(buf, "cbr(cb%d, (%s) - %lldu%s)", idx, dyn, -(long long)off, z);  // (LDC's signed offsets)
    else if (dyn) sprintf(buf, "cbr(cb%d, (%s) + %lldu%s)", idx, dyn, (long long)off, z);
    else if (off < 0) sprintf(buf, "0u");  // (before the buffer: nothing there)
    else sprintf(buf, "cb%d[%lld][%lld]", idx, (long long)(off >> 4), (long long)((off >> 2) & 3));
    return buf;
}

// Operand B in its register / constant buffer / immediate forms, selected by the opcode class.
typedef enum { B_REG, B_CBUF, B_IMM } BForm;

static BForm b_form(uint64_t w) {
    uint64_t top = w >> 60;
    if (top == 0x5) return B_REG;
    if (top == 0x4) return B_CBUF;
    return B_IMM;
}

static const char *operand_b(Ctx *c, uint64_t w, bool float_imm, char *buf) {
    switch (b_form(w)) {
    case B_REG: return reg(c, (int)bits(w, 20, 8), buf);
    case B_CBUF: return cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, buf);
    default: {
        uint32_t v = (uint32_t)bits(w, 20, 19) | ((uint32_t)bits(w, 56, 1) << 19);
        if (float_imm) v <<= 12;
        else if (v & 0x80000u) v |= 0xFFF00000u;  // sign-extend 20 bits
        sprintf(buf, "0x%08xu", v);
        return buf;
    }
    }
}
#define B(fi) operand_b(c, w, (fi), alloca(128))

// The "C" operand of three-source ops: REG_39, or the cbuf/reg swap form (0x51/0x53/... classes).
static const char *operand_c_for_ffma(Ctx *c, uint64_t w, char *buf, const char **b_out, char *bbuf) {
    uint64_t op8 = w >> 56;
    if ((op8 & 0xF8) == 0x50 && (op8 & 7) != 0) {  // e.g. 0x51: B = REG_39, C = cbuf
        *b_out = reg(c, (int)bits(w, 39, 8), bbuf);
        return cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, buf);
    }
    *b_out = operand_b(c, w, true, bbuf);
    return reg(c, (int)bits(w, 39, 8), buf);
}

static void set_reg(Ctx *c, int r, const char *expr) {
    if (r == RZ) return;
    c->reg_used[r] = 1;
    sp(&c->body, "    r%d = %s;\n", r, expr);
}

static const char *fneg_abs(const char *e, bool neg, bool abs_, char *buf) {
    if (abs_ && neg) sprintf(buf, "(-abs(%s))", e);
    else if (abs_) sprintf(buf, "abs(%s)", e);
    else if (neg) sprintf(buf, "(-%s)", e);
    else return e;
    return buf;
}
#define NA(e, n, a) fneg_abs((e), (n), (a), alloca(600))

// (GLSL: the built-in; the overloaded as_u helper would be a function call per instruction for the driver to inline -
// SavageWindRecomp's)
static const char *fresult(const Ctx *c, const char *e, bool sat, char *buf) {
    const char *cast = c->glsl ? "floatBitsToUint" : "as_type<uint>";
    if (sat) sprintf(buf, "%s(saturate(%s))", cast, e);
    else sprintf(buf, "%s(%s)", cast, e);
    return buf;
}
#define FRES(e, sat) fresult(c, (e), (sat), alloca(700))

static const char *cmp_op(int op) {
    static const char *const ops[] = {"false", "<", "==", "<=", ">", "!=", ">=", "num", "nan",
                                      "<", "==", "<=", ">", "!=", ">=", "true"};
    return ops[op & 15];
}

// float comparison including unordered variants
static void fcmp_expr(char *out, int op, const char *a, const char *b) {
    switch (op) {
    case 0: strcpy(out, "false"); break;
    case 15: strcpy(out, "true"); break;
    case 7: sprintf(out, "(!isnan(%s) && !isnan(%s))", a, b); break;
    case 8: sprintf(out, "(isnan(%s) || isnan(%s))", a, b); break;
    default:
        if (op < 7) sprintf(out, "(%s %s %s)", a, cmp_op(op), b);
        else sprintf(out, "((%s %s %s) || isnan(%s) || isnan(%s))", a, cmp_op(op), b, a, b);
    }
}

static const char *bool_op(int op) { return op == 0 ? "&&" : op == 1 ? "||" : "!="; }

static void icmp_expr(char *out, int op, const char *a, const char *b, bool is_signed) {
    static const char *const ops[] = {"false", "<", "==", "<=", ">", "!=", ">=", "true"};
    if (op == 0) strcpy(out, "false");
    else if (op == 7) strcpy(out, "true");
    else if (is_signed) sprintf(out, "(int(%s) %s int(%s))", a, ops[op], b);
    else sprintf(out, "(%s %s %s)", a, ops[op], b);
}

// A condition-code test (CSETP, BRA CC.xx): the zero / sign flags of the last .CC result (ccz, ccs). Float and
// integer forms map alike (the U variants differ only for NaN, which a flag-setting FSET never yields). NULL: unknown.
static const char *cc_test(int test) {
    switch (test) {
    case 0: return "false";
    case 15: return "true";
    case 2: case 10: return "ccz";
    case 5: case 13: return "!ccz";
    case 1: case 9: return "ccs";
    case 6: case 14: return "!ccs";
    case 4: case 12: return "(!ccz && !ccs)";
    case 3: case 11: return "(ccz || ccs)";
    default: return NULL;
    }
}

// ------------------------------------------------------------------ attributes
// Maxwell attribute space: 0x70 position, 0x80 + 16*i generic attribute i, 0x2F8 instance id,
// 0x2FC vertex id, 0x3FC front facing, 0x6C point size.
static void attr_load(Ctx *c, int dst, uint32_t addr, const char *idx) {
    char e[256];
    if (idx) { fail(c, "indexed attribute load"); return; }
    if (c->stage == STAGE_VERTEX) {
        if (addr >= 0x80 && addr < 0x280) {
            int a = (addr - 0x80) >> 4, comp = (addr >> 2) & 3;
            c->in_attr_mask |= 1u << a;
            c->vs_in_comp[a] |= 1u << comp;
            int kind = c->key ? c->key->attr_kind[a] : 0;
            if (kind == 0) sprintf(e, "as_type<uint>(in.a%d[%d])", a, comp);
            else sprintf(e, "as_type<uint>(in.a%d[%d])", a, comp);
        } else if (addr == 0x2F8) { c->uses_iid = true; strcpy(e, "iid"); }
        else if (addr == 0x2FC) { c->uses_vid = true; strcpy(e, "vid"); }
        else { sprintf(e, "0u /* attr %#x */", addr); }
    } else if (c->stage == STAGE_FRAGMENT) {
        if (addr >= 0x70 && addr < 0x80) {
            c->uses_frag_coord = true;
            int comp = (addr >> 2) & 3;
            if (comp == 0 && c->key && c->key->flip_x) {  // mirror mode's composite: x mirrored (rscale[65].x = width)
                c->uses_rscale = true;
                strcpy(e, "as_type<uint>(rscale[65][0] - (in.pos[0] - rscale[0][2]) / rscale[0][0])");
            } else if (comp < 2) {  // guest pixel units: the render target may be allocated larger
                c->uses_rscale = true;
                sprintf(e, "as_type<uint>((in.pos[%d] - rscale[0][%d]) / rscale[0][%d])", comp, comp + 2, comp);
            } else if (comp == 2) {
                c->info->reads_frag_z = true;
                if (c->glsl && c->key && c->key->revz) {
                    strcpy(e, "as_type<uint>(REVZ_RT != 0u ? (1.0f - in.pos[2]) : in.pos[2])");
                } else {
                    strcpy(e, "as_type<uint>(in.pos[2])");
                }
            } else {
                sprintf(e, "as_type<uint>(in.pos[%d])", comp);
            }
        } else if (addr >= 0x80 && addr < 0x280) {
            int a = (addr - 0x80) >> 4, comp = (addr >> 2) & 3;
            // (MSL: a mask of 0 means unknown. GLSL: the renderer always passes the vertex shader's outputs, and
            // Vulkan requires every fragment input to be a vertex output, so 0 means none.)
            if (c->key && (c->key->vs_out_mask || c->key->glsl) && !(c->key->vs_out_mask & (1u << a))) {
                strcpy(e, comp == 3 ? "0x3f800000u" : "0u");  // not provided by the vertex shader
            } else {
                c->in_attr_mask |= 1u << a;
                // IPA "pass" yields attr/w (the shader multiplies by w itself); Metal gives attr. "multiply" is the
                // pass value times a register - usually w (from the pass of position w: Metal's attr again), but a
                // shader may pass its own (the Mysterious Woods mist: 1/(v4.w * pos.w), a projective screen lookup).
                // An input the SPH interpolates linearly in screen space (declared noperspective) has no 1/w in it:
                // "pass" yields attr itself, "multiply" attr times the register (SavageWindRecomp, MIT: BOTW 1.8.2's
                // UI vertex colors under its perspective camera, w ~ 989 - attr/w left the title screen's dark scrim
                // behind the logo and the menu transparent).
                bool linear = (c->noperspective_mask >> a) & 1;
                if (c->ipa_mode == 0 && linear) sprintf(e, "as_type<uint>(in.v%d[%d])", a, comp);
                else if (c->ipa_mode == 1 && c->ipa_mul != RZ && linear) {
                    char mb[16];
                    sprintf(e, "as_type<uint>(in.v%d[%d] * as_type<float>(%s))", a, comp, reg(c, c->ipa_mul, mb));
                } else if (c->ipa_mode == 0) sprintf(e, "as_type<uint>(in.v%d[%d] * in.pos.w)", a, comp);
                else if (c->ipa_mode == 1 && c->ipa_mul != RZ && c->key && (c->key->perf & MW_PERF_IPA) &&
                         c->ipa_w[c->ipa_mul] == 2)  // (times w, times 1 / w: the varying as interpolated)
                    sprintf(e, "as_type<uint>(in.v%d[%d])", a, comp);
                else if (c->ipa_mode == 1 && c->ipa_mul != RZ) {
                    char mb[16];
                    sprintf(e, "as_type<uint>(in.v%d[%d] * in.pos.w * as_type<float>(%s))", a, comp, reg(c, c->ipa_mul, mb));
                } else sprintf(e, "as_type<uint>(in.v%d[%d])", a, comp);
            }
        } else if (addr == 0x3FC) { c->uses_front_facing = true; strcpy(e, "(front_facing ? 0xFFFFFFFFu : 0u)"); }
        else if (addr == 0x2E0 || addr == 0x2E4) { sprintf(e, "as_type<uint>(point_coord[%d])", (addr >> 2) & 1); }
        else { sprintf(e, "0u /* attr %#x */", addr); }
    } else {
        sprintf(e, "0u /* attr %#x */", addr);
    }
    set_reg(c, dst, e);
}

static void attr_store(Ctx *c, int src, uint32_t addr) {
    char b[16];
    const char *v = reg(c, src, b);
    if (c->glsl && c->stage != STAGE_VERTEX) {  // no vertex outputs in this stage (MSL: undeclared `out`)
        if (addr >= 0x80 && addr < 0x280) c->out_attr_mask |= 1u << ((addr - 0x80) >> 4);
        if (addr == 0x6C) c->info->writes_point_size = true;
        sp(&c->body, "    /* store attr %#x */\n", addr);
        return;
    }
    if (addr >= 0x70 && addr < 0x80) {
        sp(&c->body, "    out.pos[%d] = as_type<float>(%s);\n", (addr >> 2) & 3, v);
    } else if (addr >= 0x80 && addr < 0x280) {
        int a = (addr - 0x80) >> 4;
        c->out_attr_mask |= 1u << a;
        sp(&c->body, "    out.v%d[%d] = as_type<float>(%s);\n", a, (addr >> 2) & 3, v);
    } else if (addr == 0x6C) {
        c->info->writes_point_size = true;
        sp(&c->body, "    out.psize = as_type<float>(%s);\n", v);
    } else {
        if (addr == 0x64 || addr == 0x68) c->info->writes_layer = true;  // (dropped: a layered draw lands in one slice)
        sp(&c->body, "    /* store attr %#x */\n", addr);
    }
}


// ------------------------------------------------------------------ half precision (SM53)
// Swizzle: 0 H1_H0 (both halves), 1 F32 (one f32 used for both lanes), 2 H0_H0, 3 H1_H1.
// Merge: 0 H1_H0 (pack both), 1 F32 (lane 0 as f32), 2 MRG_H0 (replace low half), 3 MRG_H1 (replace high half).
static const char *hsrc(Ctx *c, const char *v, int swz, bool neg, bool abs_, char *buf) {
    (void)c;
    char t[300];
    sprintf(t, "hx(%s, %du)", v, swz);
    if (abs_ && neg) sprintf(buf, "(-abs(%s))", t);
    else if (abs_) sprintf(buf, "abs(%s)", t);
    else if (neg) sprintf(buf, "(-%s)", t);
    else strcpy(buf, t);
    return buf;
}
#define HS(v, sw, n, ab) hsrc(c, (v), (sw), (n), (ab), alloca(400))

static void hstore(Ctx *c, int d, const char *expr, int merge, bool sat) {
    char t[2048], e[1700];
    if (sat) sprintf(e, "saturate(%s)", expr); else strcpy(e, expr);
    if (d == RZ) return;
    c->reg_used[d] = 1;
    sprintf(t, "hpack(%s, %du, r%d)", e, merge, d);
    set_reg(c, d, t);
}

// immediate halves: 9 bits of each half's top (the low 6 mantissa bits are zero) plus separate signs
static uint32_t himm(uint64_t w) {
    uint32_t lo = ((uint32_t)bits(w, 20, 9) << 6) | ((uint32_t)bits(w, 29, 1) << 15);
    uint32_t hi = ((uint32_t)bits(w, 30, 9) << 6) | ((uint32_t)bits(w, 56, 1) << 15);
    return lo | (hi << 16);
}

static bool emit_half(Ctx *c, uint64_t w) {
    int d = (int)bits(w, 0, 8), a = (int)bits(w, 8, 8);
    char t[1800], ib[32], cb[256];
    uint16_t op = (uint16_t)(w >> 48);
    // ---- HADD2 / HMUL2 (reg 5d10/5d08, cbuf 7a8x/788x, imm 7a0x/780x, 32I 2c/2a)
    int kind = -1;  // 0 add, 1 mul
    int form = -1;  // 0 reg, 1 cbuf, 2 imm, 3 32i
    if ((op & 0xfff8) == 0x5d10) { kind = 0; form = 0; }
    else if ((op & 0xfff8) == 0x5d08) { kind = 1; form = 0; }
    else if ((op & 0xfe80) == 0x7a80) { kind = 0; form = 1; }
    else if ((op & 0xfe80) == 0x7a00) { kind = 0; form = 2; }
    else if ((op & 0xfe80) == 0x7880) { kind = 1; form = 1; }
    else if ((op & 0xfe80) == 0x7800) { kind = 1; form = 2; }
    else if ((op & 0xfe00) == 0x2c00) { kind = 0; form = 3; }
    else if ((op & 0xfe00) == 0x2a00) { kind = 1; form = 3; }
    if (kind >= 0) {
        int merge, swa, swb = 0;
        bool sat, nega, absa = false, negb = false, absb = false;
        const char *bv;
        if (form == 3) {
            merge = 0; sat = bits(w, 52, 1); swa = (int)bits(w, 53, 2); nega = kind == 0 ? bits(w, 56, 1) : false;
            sprintf(ib, "0x%08xu", (uint32_t)bits(w, 20, 32)); bv = ib;
        } else {
            // field layout per Ryujinx's InstDecoders (InstHadd2*/InstHmul2*)
            merge = (int)bits(w, 49, 2); swa = (int)bits(w, 47, 2); nega = bits(w, 43, 1); absa = bits(w, 44, 1);
            if (form == 0) {
                sat = bits(w, 32, 1); absb = bits(w, 30, 1); swb = (int)bits(w, 28, 2);
                if (kind == 0) negb = bits(w, 31, 1);
                else { nega = bits(w, 31, 1); negb = false; }  // HMUL2 reg: the negate bit is A's at 31
                bv = R((int)bits(w, 20, 8));
            } else if (form == 1) {
                sat = bits(w, 52, 1); negb = kind == 0 ? bits(w, 56, 1) : false; absb = bits(w, 54, 1); swb = 1;
                bv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb);
            } else {
                sat = bits(w, 52, 1); swb = 0;
                sprintf(ib, "0x%08xu", himm(w)); bv = ib;
            }
        }
        sprintf(t, kind == 0 ? "(%s + %s)" : "(%s * %s)", HS(R(a), swa, nega, absa), HS(bv, swb, negb, absb));
        hstore(c, d, t, merge, sat);
        return true;
    }
    // ---- HFMA2 (reg 5d00, cr 70xx|0x80, rc 60xx|0x80, imm 70xx, 32I 28)
    form = -1;
    if ((op & 0xfff8) == 0x5d00) form = 0;
    else if ((op & 0xf880) == 0x7080) form = 1;  // b = cbuf, c = reg
    else if ((op & 0xf880) == 0x6080) form = 2;  // b = reg, c = cbuf
    else if ((op & 0xf880) == 0x7000) form = 3;  // b = imm, c = reg
    else if ((op & 0xfe00) == 0x2800) form = 4;  // 32I: c = d
    if (form >= 0) {
        int merge, swa = (int)bits(w, 47, 2), swb = 0, swc = 0;
        bool sat, negb, negc;
        const char *bv, *cv;
        char cb2[256];
        switch (form) {  // field layout per Ryujinx's InstDecoders (InstHfma2*); NegA is applied to B (same product)
        case 0:
            merge = (int)bits(w, 49, 2); sat = bits(w, 32, 1); negb = bits(w, 31, 1); negc = bits(w, 30, 1);
            swb = (int)bits(w, 28, 2); swc = (int)bits(w, 35, 2);
            bv = R((int)bits(w, 20, 8)); cv = R((int)bits(w, 39, 8));
            break;
        case 1:  // b = cbuf, c = reg
            merge = (int)bits(w, 49, 2); sat = bits(w, 52, 1); negb = bits(w, 56, 1); negc = bits(w, 51, 1);
            swb = 1; swc = (int)bits(w, 53, 2);
            bv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb); cv = R((int)bits(w, 39, 8));
            break;
        case 2:  // b = reg (field at 39), c = cbuf
            merge = (int)bits(w, 49, 2); sat = bits(w, 52, 1); negb = bits(w, 56, 1); negc = bits(w, 51, 1);
            swb = (int)bits(w, 53, 2); swc = 1;
            bv = R((int)bits(w, 39, 8)); cv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb2);
            break;
        case 3:  // b = imm, c = reg
            merge = (int)bits(w, 49, 2); sat = bits(w, 52, 1); negb = false; negc = bits(w, 51, 1);
            swb = 0; swc = (int)bits(w, 53, 2);
            sprintf(ib, "0x%08xu", himm(w)); bv = ib; cv = R((int)bits(w, 39, 8));
            break;
        default:  // 32I: c = d
            merge = 0; sat = false; negb = false; negc = bits(w, 51, 1);
            swa = (int)bits(w, 47, 2); swb = 0; swc = 0;
            sprintf(ib, "0x%08xu", (uint32_t)bits(w, 20, 32)); bv = ib; cv = R(d);
            break;
        }
        sprintf(t, "fma(%s, %s, %s)", HS(R(a), swa, false, false), HS(bv, swb, negb, false), HS(cv, swc, negc, false));
        hstore(c, d, t, merge, sat);
        return true;
    }
    // ---- HSETP2 / HSET2 (reg forms)
    if ((op & 0xfff8) == 0x5d20 || (op & 0xfff8) == 0x5d18) {
        bool setp = (op & 0xfff8) == 0x5d20;
        const char *x = HS(R(a), (int)bits(w, 47, 2), bits(w, 43, 1), bits(w, 44, 1));
        const char *y = HS(R((int)bits(w, 20, 8)), (int)bits(w, 28, 2), bits(w, 31, 1), bits(w, 30, 1));
        int cop = (int)bits(w, 35, 4), bop = (int)bits(w, 45, 2);
        const char *pp = P((int)bits(w, 39, 3), bits(w, 42, 1));
        char lx[512], ly[512];
        sp(&c->body, "    { float2 hx_ = %s, hy_ = %s; bool pp = %s;\n", x, y, pp);
        fcmp_expr(lx, cop, "hx_.x", "hy_.x");
        fcmp_expr(ly, cop, "hx_.y", "hy_.y");
        sp(&c->body, "      bool l = %s, h = %s;\n", lx, ly);
        if (setp) {
            int pa = (int)bits(w, 3, 3), pb = (int)bits(w, 0, 3);
            if (bits(w, 49, 1)) {  // .H_AND: each half is combined with the predicate first, then they're ANDed
                sp(&c->body, "      l = (l %s pp) && (h %s pp); h = !l;\n", bool_op(bop), bool_op(bop));
                if (pa != PT) { c->pred_used[pa] = 1; sp(&c->body, "      p%d = l;\n", pa); }
                if (pb != PT) { c->pred_used[pb] = 1; sp(&c->body, "      p%d = h;\n", pb); }
            } else {
                if (pa != PT) { c->pred_used[pa] = 1; sp(&c->body, "      p%d = l %s pp;\n", pa, bool_op(bop)); }
                if (pb != PT) { c->pred_used[pb] = 1; sp(&c->body, "      p%d = h %s pp;\n", pb, bool_op(bop)); }
            }
        } else {
            bool bf = bits(w, 49, 1);
            if (d != RZ) {
                c->reg_used[d] = 1;
                sp(&c->body, "      l = l %s pp; h = h %s pp;\n", bool_op(bop), bool_op(bop));
                sp(&c->body, bf ? "      r%d = (l ? 0x3c00u : 0u) | (h ? 0x3c000000u : 0u);\n"
                                : "      r%d = (l ? 0xFFFFu : 0u) | (h ? 0xFFFF0000u : 0u);\n", d);
            }
        }
        sp(&c->body, "    }\n");
        return true;
    }
    return false;
}

// ------------------------------------------------------------------ textures
static int tex_slot(Ctx *c, uint32_t index, int type, bool shadow, bool array) {
    if (index >= 8192) return 0;
    if (c->tex_slot[index]) {
        int s = c->tex_slot[index] - 1;
        if (type >= 0 && c->tex_weak[s]) {
            ShaderTexture *t = &c->info->tex[s];
            t->type = (uint8_t)type;
            t->shadow = shadow;
            t->is_array = array;
            c->tex_weak[s] = false;
        } else if (c->glsl && type >= 0 && (c->info->tex[s].type != type || c->info->tex[s].shadow != shadow)) {
            fail(c, "texture %u used as two types", index);  // one GLSL sampler type per binding
        }
        return s;
    }
    bool weak = type < 0;
    if (weak) type = TEXTYPE_2D;
    int s = c->info->ntex++;
    if (s >= 31) { fail(c, "too many textures"); return 0; }
    c->tex_slot[index] = s + 1;
    c->tex_weak[s] = weak;
    ShaderTexture *t = &c->info->tex[s];
    t->handle_offset = index * 4;
    t->type = (uint8_t)type;
    t->shadow = shadow;
    t->is_array = array;
    return s;
}

static const char *tex_type_name(int t) {
    switch (t) {
    case TEXTYPE_1D: return "1d";
    case TEXTYPE_3D: return "3d";
    case TEXTYPE_CUBE: return "cube";
    case TEXTYPE_2D_ARRAY: return "2d_array";
    case TEXTYPE_CUBE_ARRAY: return "cube_array";
    case TEXTYPE_1D_ARRAY: return "1d_array";
    default: return "2d";
    }
}

// Write texture results: component mask selects which of r,g,b,a go to consecutive registers.
static void write_tex_result(Ctx *c, int slot, const char *call, uint32_t mask, int d0, int d1, bool texs, bool f16) {
    if (slot >= 0 && slot < 64) c->info->tex[slot].sampled = true;
    sp(&c->body, "    { float4 t = %s;\n", call);
    if (c->glsl && c->key && c->key->revz && slot >= 0 && slot < 64 && !c->info->tex[slot].shadow) {
        c->uses_revz_rm = true;
        bool is_gather = strncmp(call, "textureGather(", 14) == 0;
        const char *rm = slot < 32 ? "REVZ_RM0" : "REVZ_RM1";
        uint32_t bit = 1u << (slot & 31);
        if (is_gather) sp(&c->body, "      if ((%s & %uu) != 0u) t = vec4(1.0f) - t;\n", rm, bit);
        else sp(&c->body, "      if ((%s & %uu) != 0u) t.rgb = vec3(1.0f) - t.rgb;\n", rm, bit);
    }
    if (f16) {
        // TEXS/TLDS .F16: components (in mask order) packed as half pairs into d0 (lo, hi) and d1 (lo, hi)
        int comps[4], n = 0;
        for (int comp = 0; comp < 4; comp++) if (mask & (1u << comp)) comps[n++] = comp;
        char v[4][16];
        for (int i = 0; i < 4; i++) { if (i < n) sprintf(v[i], "t[%d]", comps[i]); else strcpy(v[i], "0.0f"); }
        const char *pk = c->glsl ? "      r%d = packHalf2x16(vec2(%s, %s));\n" : "      r%d = as_type<uint>(half2(half(%s), half(%s)));\n";
        if (d0 != RZ) { c->reg_used[d0] = 1; sp(&c->body, pk, d0, v[0], v[1]); }
        if (d1 != RZ) { c->reg_used[d1] = 1; sp(&c->body, pk, d1, v[2], v[3]); }
        sp(&c->body, "    }\n");
        return;
    }
    int regs[4], n = 0;
    if (texs) {
        // TEXS: up to two components in d0/d0+1, two more in d1/d1+1
        int out[4] = {d0, d0 == RZ ? RZ : d0 + 1, d1, d1 == RZ ? RZ : d1 + 1};
        for (int i = 0; i < 4; i++) regs[i] = out[i];
    } else {
        for (int i = 0; i < 4; i++) regs[i] = d0 == RZ ? RZ : d0 + i;
    }
    for (int comp = 0; comp < 4; comp++) {
        if (!(mask & (1u << comp))) continue;
        int r = regs[n++];
        if (r != RZ) { c->reg_used[r] = 1; sp(&c->body, "      r%d = as_type<uint>(t[%d]);\n", r, comp); }
    }
    sp(&c->body, "    }\n");
}

// Integer texel coordinates in guest units -> the (possibly larger) allocation of texture slot `slot`.
static const char *RSC2(Ctx *c, int slot, const char *fmt, ...) {
    static char bufs[4][1024];
    static int bi;
    char *o = bufs[bi++ & 3];
    char inner[700];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(inner, sizeof inner, fmt, ap);
    va_end(ap);
    if (c->stage == STAGE_VERTEX && !c->glsl) { snprintf(o, 1024, "%s", inner); return o; }  // (MSL: no table there)
    c->uses_rscale = true;
    snprintf(o, 1024, "rsc(%s, rscale[%d])", inner, slot + 1);
    return o;
}

// Texel offsets are in guest texels: a scaled allocation (render-target scaling) has scale as many per guest texel,
// so an offset moves the coordinates by offset * scale / allocated size (rscale[1 + slot])
static const char *off_scale(Ctx *c, int slot, int comps) {
    static char bufs[4][48];
    static int bi;
    char *o = bufs[bi++ & 3];
    c->uses_rscale = true;
    snprintf(o, 48, " * rscale[%d].%s", slot + 1, comps == 1 ? "x" : "xy");
    return o;
}

// TEXS / TLDS: texture_info selects target and coordinate layout
static const char *alayer(Ctx *c, const char *r, int slot, char *buf) {
    if (c->glsl) sprintf(buf, "min(%s, uint(tsize%d(0).z) - 1u)", r, slot);
    else sprintf(buf, "min(%s, t%d.get_array_size() - 1u)", r, slot);
    return buf;
}
#define ALAYER(r, slot) alayer(c, (r), (slot), alloca(96))

// GLSL texture lookup on slot `slot` (its type is final here: a conflicting use fails in tex_slot).
// co: coordinate expressions (1 for 1D, 2 for 2D, 3 for 3D / cube), layer: uint expression or NULL, dref: depth
// reference or NULL, lod_kind 0 implicit / 1 level / 2 bias (lod), off: ivec2 texel offset or NULL.
// GLSL offsets must be constants, so register offsets move the coordinates by offset / size of the level
// (level 0 for implicit-LOD lookups). Non-fragment stages have no implicit LOD: level 0 (+ bias).
static void glsl_sample(Ctx *c, char *out, int slot, const char *const *co, const char *layer, const char *dref,
                        int lod_kind, const char *lod, const char *off) {
    if (c->fail) { strcpy(out, "vec4(0.0f)"); return; }  // e.g. a type conflict: tex[slot] is not this lookup's type
    const ShaderTexture *t = &c->info->tex[slot];
    int type = t->type;
    bool cube = type == TEXTYPE_CUBE || type == TEXTYPE_CUBE_ARRAY;
    int n = (type == TEXTYPE_1D || type == TEXTYPE_1D_ARRAY) ? 1 : (type == TEXTYPE_2D || type == TEXTYPE_2D_ARRAY) ? 2 : 3;
    if (c->stage != STAGE_FRAGMENT && lod_kind != 1) {
        if (lod_kind == 0) lod = "0.0f";
        lod_kind = 1;
    }
    if (t->shadow && type == TEXTYPE_3D) { fail(c, "3d shadow texture"); strcpy(out, "vec4(0.0f)"); return; }
    if (layer && type != TEXTYPE_1D_ARRAY && type != TEXTYPE_2D_ARRAY && type != TEXTYPE_CUBE_ARRAY) {
        fail(c, "array lookup on a 3d texture");  // TEX .3D with the array bit
        strcpy(out, "vec4(0.0f)");
        return;
    }
    char L[600], xs[1600], P[2000];
    if (lod_kind == 1) snprintf(L, sizeof L, "int(%s)", lod); else strcpy(L, "0");
    if (n == 1) {
        if (off) snprintf(xs, sizeof xs, "(%s + float((%s).x)%s / float(tsize%d(%s).x))", co[0], off, off_scale(c, slot, 1), slot, L);
        else snprintf(xs, sizeof xs, "%s", co[0]);
    } else if (n == 2) {
        if (off) snprintf(xs, sizeof xs, "(vec2(%s, %s) + vec2(%s)%s / vec2(tsize%d(%s).xy))", co[0], co[1], off, off_scale(c, slot, 2), slot, L);
        else snprintf(xs, sizeof xs, "vec2(%s, %s)", co[0], co[1]);
        // Vertex stage: the coordinates rounded to 1/256 of a texel, as the Switch's texture unit weighs a bilinear
        // lookup (8 bits of sub-texel position). The terrain's tiles read their heights at a shared edge each from its
        // own texture, at what is meant to be a texel's centre; a hair off from float rounding, the Switch still gets
        // that texel exactly, while the Adreno's finer weights blended in a trace of the next one - the edges' heights
        // differed and the ground showed a grid of dotted cracks, denser at higher resolutions (issue #21; with nearest
        // filtering they were gone, 2026-10-27). LARECOMP_NO_VS_SNAP=1: not rounded.
        static int snap = -1, fs_snap = -1;
        if (snap < 0) snap = getenv("LARECOMP_NO_VS_SNAP") == NULL;
        if (fs_snap < 0) fs_snap = getenv("LARECOMP_FS_SNAP") != NULL;  // (diagnosis: fragment lookups too, at level 0's texels)
        if ((snap && c->stage == STAGE_VERTEX && !t->shadow && lod_kind == 1) ||
            (fs_snap && c->stage == STAGE_FRAGMENT && !t->shadow)) {
            char raw[1600];
            snprintf(raw, sizeof raw, "%s", xs);
            snprintf(xs, sizeof xs, "(floor((%s) * vec2(tsize%d(%s).xy) * 256.0f + 0.5f) / (vec2(tsize%d(%s).xy) * 256.0f))",
                     raw, slot, L, slot, L);
        }
    } else {
        if (off && !cube) snprintf(xs, sizeof xs, "vec3(vec2(%s, %s) + vec2(%s)%s / vec2(tsize%d(%s).xy), %s)", co[0], co[1], off, off_scale(c, slot, 2), slot, L, co[2]);
        else snprintf(xs, sizeof xs, "vec3(%s, %s, %s)", co[0], co[1], co[2]);  // cube lookups take no offset
    }
    const char *extra = NULL;  // separate compare argument (cube array shadow)
    if (!t->shadow) {
        if (layer) snprintf(P, sizeof P, "vec%d(%s, float(%s))", n + 1, xs, layer);
        else snprintf(P, sizeof P, "%s", xs);
    } else if (type == TEXTYPE_CUBE_ARRAY) {
        snprintf(P, sizeof P, "vec4(%s, float(%s))", xs, layer ? layer : "0u");
        extra = dref;
    } else if (type == TEXTYPE_1D) {
        snprintf(P, sizeof P, "vec3(%s, 0.0f, %s)", xs, dref);
    } else if (layer) {
        // (an array's compare: TOTK's shadow cascades, D16. Maxwell rounds the reference to the texture's precision
        // before comparing; compared in full float, a lit surface narrowly failed its own compare - dark patches,
        // hard-edged blocks at the cascades' borders. MacNativeGames PR #104 does the same for arrays alone, the
        // only compare-sampled D16 textures there)
        snprintf(P, sizeof P, "vec%d(%s, float(%s), round(%s * 65535.0f) / 65535.0f)", n + 2, xs, layer, dref);
    } else {
        snprintf(P, sizeof P, "vec%d(%s, %s)", n + 1, xs, dref);
    }
    char e[2000], ex[300] = "";
    if (extra) snprintf(ex, sizeof ex, ", %s", extra);
    if (lod_kind == 0) snprintf(e, sizeof e, "texture(t%d, %s%s)", slot, P, ex);
    else if (lod_kind == 1) snprintf(e, sizeof e, "textureLod(t%d, %s%s, %s)", slot, P, ex, lod);
    else snprintf(e, sizeof e, "texture(t%d, %s%s, %s)", slot, P, ex, lod);
    if (t->shadow) sprintf(out, "vec4(%s)", e);
    else strcpy(out, e);
}

static void glsl_gather(Ctx *c, char *out, int slot, const char *const *co, const char *layer, const char *dref,
                        const char *off, int comp) {
    if (c->fail) { strcpy(out, "vec4(0.0f)"); return; }
    const ShaderTexture *t = &c->info->tex[slot];
    int type = t->type;
    bool cube = type == TEXTYPE_CUBE || type == TEXTYPE_CUBE_ARRAY;
    int n = cube ? 3 : 2;
    char xs[1600], P[1800];
    if (n == 2) {
        if (off) snprintf(xs, sizeof xs, "(vec2(%s, %s) + vec2(%s)%s / vec2(tsize%d(0).xy))", co[0], co[1], off, off_scale(c, slot, 2), slot);
        else snprintf(xs, sizeof xs, "vec2(%s, %s)", co[0], co[1]);
        // The coordinates rounded to 1/256 of a texel, as the Switch's texture unit takes them, and nudged a quarter of
        // that up: a gather's 2x2 is the texels around the coordinate, so at a texel's centre - a pixel's own, gathered
        // from a target of the same size - which 2x2 it is hangs on the last bit. The Switch rounds it there exactly
        // and keeps the pixel's texel at the 2x2's top left; the Adreno, a hair under from the interpolation, took the
        // 2x2 before it - another pixel's depth. BOTW's half-size ambient occlusion (fs 8c42c9bc) gathers its depth
        // that way: by the blades of grass it shaded dark dots, in rows and columns across the screen where the
        // interpolation's error changes sign (2026-10-28; the dots on grassy ground at more than 50% resolution, in
        // both modes, and also in Switch emulators on Adreno). LARECOMP_NO_GATHER_SNAP=1: not rounded.
        static int snap = -1;
        if (snap < 0) snap = getenv("LARECOMP_NO_GATHER_SNAP") == NULL;
        if (snap) {
            char raw[1600];
            snprintf(raw, sizeof raw, "%s", xs);
            snprintf(xs, sizeof xs, "((floor((%s) * vec2(tsize%d(0).xy) * 256.0f + 0.5f) + 0.25f) / (vec2(tsize%d(0).xy) * 256.0f))",
                     raw, slot, slot);
        }
    } else {
        snprintf(xs, sizeof xs, "vec3(%s, %s, %s)", co[0], co[1], co[2]);
    }
    if (layer) snprintf(P, sizeof P, "vec%d(%s, float(%s))", n + 1, xs, layer);
    else snprintf(P, sizeof P, "%s", xs);
    // (an array's compare rounds its reference to D16 as glsl_sample's does: TOTK's cascades, gathered for their soft
    // edges - left in full float, lit ground failed its own compare in blocks, black squares on the Great Sky Island's
    // grass in a grid around Link, 2026-10-31. LARECOMP_NO_GATHER_DREF_ROUND=1: not rounded)
    static int no_round = -1;
    if (no_round < 0) no_round = getenv("LARECOMP_NO_GATHER_DREF_ROUND") != NULL;
    char dr[200];
    if (t->shadow && layer && dref && !no_round) snprintf(dr, sizeof dr, "round(%s * 65535.0f) / 65535.0f", dref);
    else snprintf(dr, sizeof dr, "%s", dref ? dref : "0.0f");
    if (t->shadow) snprintf(out, 2000, "textureGather(t%d, %s, %s)", slot, P, dr);
    else if (comp != 0) snprintf(out, 2000, "textureGather(t%d, %s, %d)", slot, P, comp);
    else snprintf(out, 2000, "textureGather(t%d, %s)", slot, P);
}

// TEXS / TLDS in GLSL (same slot allocation order and result layout as the MSL switch in emit_texs)
static bool glsl_texs(Ctx *c, uint64_t w, bool fetch, int *slot_out, char *call, const char *A, const char *A1,
                      const char *Bv, const char *B1) {
    uint32_t index = (uint32_t)bits(w, 36, 13);
    int info = (int)bits(w, 53, 4);
    int slot;
    const char *co[3];
    char fa[64], fa1[64], fb[64], fb1[64];
    sprintf(fa, "as_type<float>(%s)", A); sprintf(fa1, "as_type<float>(%s)", A1);
    sprintf(fb, "as_type<float>(%s)", Bv); sprintf(fb1, "as_type<float>(%s)", B1);
    if (!fetch) {
        switch (info) {
        case 0: slot = tex_slot(c, index, TEXTYPE_1D, false, false); co[0] = fa;
            glsl_sample(c, call, slot, co, NULL, NULL, 0, NULL, NULL); break;
        case 1: slot = tex_slot(c, index, TEXTYPE_2D, false, false); co[0] = fa; co[1] = fb;
            glsl_sample(c, call, slot, co, NULL, NULL, 0, NULL, NULL); break;
        case 2: slot = tex_slot(c, index, TEXTYPE_2D, false, false); co[0] = fa; co[1] = fb;
            glsl_sample(c, call, slot, co, NULL, NULL, 1, "0.0f", NULL); break;
        case 3: slot = tex_slot(c, index, TEXTYPE_2D, false, false); co[0] = fa; co[1] = fa1;
            glsl_sample(c, call, slot, co, NULL, NULL, 1, fb, NULL); break;
        case 4: slot = tex_slot(c, index, TEXTYPE_2D, true, false); co[0] = fa; co[1] = fa1;
            glsl_sample(c, call, slot, co, NULL, fb, 0, NULL, NULL); break;
        case 5: slot = tex_slot(c, index, TEXTYPE_2D, true, false); co[0] = fa; co[1] = fa1;
            glsl_sample(c, call, slot, co, NULL, fb1, 1, fb, NULL); break;
        case 6: slot = tex_slot(c, index, TEXTYPE_2D, true, false); co[0] = fa; co[1] = fa1;
            glsl_sample(c, call, slot, co, NULL, fb, 1, "0.0f", NULL); break;
        case 7: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, false, true); co[0] = fa1; co[1] = fb;
            glsl_sample(c, call, slot, co, ALAYER(A, slot), NULL, 0, NULL, NULL); break;
        case 8: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, false, true); co[0] = fa1; co[1] = fb;
            glsl_sample(c, call, slot, co, ALAYER(A, slot), NULL, 1, "0.0f", NULL); break;
        case 9: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, true, true); co[0] = fa1; co[1] = fb;
            glsl_sample(c, call, slot, co, A, fb1, 1, "0.0f", NULL); break;
        case 10: slot = tex_slot(c, index, TEXTYPE_3D, false, false); co[0] = fa; co[1] = fa1; co[2] = fb;
            glsl_sample(c, call, slot, co, NULL, NULL, 0, NULL, NULL); break;
        case 11: slot = tex_slot(c, index, TEXTYPE_3D, false, false); co[0] = fa; co[1] = fa1; co[2] = fb;
            glsl_sample(c, call, slot, co, NULL, NULL, 1, "0.0f", NULL); break;
        case 12: slot = tex_slot(c, index, TEXTYPE_CUBE, false, false); co[0] = fa; co[1] = fa1; co[2] = fb;
            glsl_sample(c, call, slot, co, NULL, NULL, 0, NULL, NULL); break;
        case 13: slot = tex_slot(c, index, TEXTYPE_CUBE, false, false); co[0] = fa; co[1] = fa1; co[2] = fb;
            glsl_sample(c, call, slot, co, NULL, NULL, 1, fb1, NULL); break;
        default: fail(c, "texs info %d", info); return false;
        }
    } else {
        switch (info) {
        case 0: slot = tex_slot(c, index, TEXTYPE_1D, false, false);
            sprintf(call, "texelFetch(t%d, int(%s), 0)", slot, A); break;
        case 1: slot = tex_slot(c, index, TEXTYPE_1D, false, false);
            sprintf(call, "texelFetch(t%d, int(%s), int(%s))", slot, A, Bv); break;
        case 2: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "texelFetch(t%d, ivec2(%s), 0)", slot, RSC2(c, slot, "uint2(%s, %s)", A, Bv)); break;
        case 4: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "texelFetch(t%d, ivec2(%s), 0)", slot, RSC2(c, slot, "uint2(int2(%s, %s) + int2(int(%s << 28) >> 28, int(%s << 24) >> 28))", A, A1, Bv, Bv)); break;
        case 5: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "texelFetch(t%d, ivec2(%s), int(%s))", slot, RSC2(c, slot, "uint2(%s, %s)", A, A1), Bv); break;
        case 7: slot = tex_slot(c, index, TEXTYPE_3D, false, false);
            sprintf(call, "texelFetch(t%d, ivec3(%s, %s, %s), 0)", slot, A, A1, Bv); break;
        case 8: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, false, true);
            sprintf(call, "texelFetch(t%d, ivec3(ivec2(%s), int(%s)), 0)", slot, RSC2(c, slot, "uint2(%s, %s)", A1, Bv), A); break;
        case 12: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "texelFetch(t%d, ivec2(%s), int(%s))", slot, RSC2(c, slot, "uint2(int2(%s, %s) + int2(int(%s << 28) >> 28, int(%s << 24) >> 28))", A, A1, B1, B1), Bv); break;
        default: fail(c, "tlds info %d", info); return false;
        }
    }
    *slot_out = slot;
    return true;
}

static void emit_texs(Ctx *c, uint64_t w, bool fetch) {
    int d0 = (int)bits(w, 0, 8), d1 = (int)bits(w, 28, 8), a = (int)bits(w, 8, 8), b = (int)bits(w, 20, 8);
    uint32_t index = (uint32_t)bits(w, 36, 13);
    int info = (int)bits(w, 53, 4);
    int msel = (int)bits(w, 50, 3);
    uint32_t mask;
    if (d1 == RZ) {
        static const uint32_t m2[] = {1, 2, 4, 8, 3, 9, 10, 12};
        mask = m2[msel];
    } else {
        static const uint32_t m4[] = {7, 11, 13, 14, 15, 15, 15, 15};
        mask = m4[msel];
    }
    char ra[16], ra1[16], rb[16], rb1[16];
    const char *A = reg(c, a, ra), *A1 = reg(c, a == RZ ? RZ : a + 1, ra1), *Bv = reg(c, b, rb),
               *B1 = reg(c, b == RZ ? RZ : b + 1, rb1);
    char call[1024];
    int slot;
    if (c->glsl) {
        char gcall[4096];
        if (!glsl_texs(c, w, fetch, &slot, gcall, A, A1, Bv, B1)) return;
        write_tex_result(c, slot, gcall, mask, d0, d1, true, !bits(w, 59, 1));
        return;
    }
    if (!fetch) {
        switch (info) {
        case 0: slot = tex_slot(c, index, TEXTYPE_1D, false, false);
            sprintf(call, "t%d.sample(s%d, %s)", slot, slot, F(A)); break;
        case 1: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "t%d.sample(s%d, float2(%s, %s))", slot, slot, F(A), F(Bv)); break;
        case 2: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "t%d.sample(s%d, float2(%s, %s), level(0))", slot, slot, F(A), F(Bv)); break;
        case 3: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "t%d.sample(s%d, float2(%s, %s), level(%s))", slot, slot, F(A), F(A1), F(Bv)); break;
        case 4: slot = tex_slot(c, index, TEXTYPE_2D, true, false);
            sprintf(call, "float4(t%d.sample_compare(s%d, float2(%s, %s), %s))", slot, slot, F(A), F(A1), F(Bv)); break;
        case 5: slot = tex_slot(c, index, TEXTYPE_2D, true, false);
            sprintf(call, "float4(t%d.sample_compare(s%d, float2(%s, %s), %s, level(%s)))", slot, slot, F(A), F(A1), F(B1), F(Bv)); break;
        case 6: slot = tex_slot(c, index, TEXTYPE_2D, true, false);
            sprintf(call, "float4(t%d.sample_compare(s%d, float2(%s, %s), %s, level(0)))", slot, slot, F(A), F(A1), F(Bv)); break;
        case 7: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, false, true);
            sprintf(call, "t%d.sample(s%d, float2(%s, %s), %s)", slot, slot, F(A1), F(Bv), ALAYER(A, slot)); break;
        case 8: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, false, true);
            sprintf(call, "t%d.sample(s%d, float2(%s, %s), %s, level(0))", slot, slot, F(A1), F(Bv), ALAYER(A, slot)); break;
        case 9: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, true, true);
            sprintf(call, "float4(t%d.sample_compare(s%d, float2(%s, %s), %s, %s, level(0)))", slot, slot, F(A1), F(Bv), A, F(B1)); break;
        case 10: slot = tex_slot(c, index, TEXTYPE_3D, false, false);
            sprintf(call, "t%d.sample(s%d, float3(%s, %s, %s))", slot, slot, F(A), F(A1), F(Bv)); break;
        case 11: slot = tex_slot(c, index, TEXTYPE_3D, false, false);
            sprintf(call, "t%d.sample(s%d, float3(%s, %s, %s), level(0))", slot, slot, F(A), F(A1), F(Bv)); break;
        case 12: slot = tex_slot(c, index, TEXTYPE_CUBE, false, false);
            sprintf(call, "t%d.sample(s%d, float3(%s, %s, %s))", slot, slot, F(A), F(A1), F(Bv)); break;
        case 13: slot = tex_slot(c, index, TEXTYPE_CUBE, false, false);
            sprintf(call, "t%d.sample(s%d, float3(%s, %s, %s), level(%s))", slot, slot, F(A), F(A1), F(Bv), F(B1)); break;
        default: fail(c, "texs info %d", info); return;
        }
    } else {
        switch (info) {
        case 0: slot = tex_slot(c, index, TEXTYPE_1D, false, false);
            sprintf(call, "t%d.read(uint(%s))", slot, A); break;
        case 1: slot = tex_slot(c, index, TEXTYPE_1D, false, false);
            sprintf(call, "t%d.read(uint(%s), uint(%s))", slot, A, Bv); break;
        case 2: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "t%d.read(%s)", slot, RSC2(c, slot, "uint2(%s, %s)", A, Bv)); break;
        case 4: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "t%d.read(%s)", slot, RSC2(c, slot, "uint2(int2(%s, %s) + int2(int(%s << 28) >> 28, int(%s << 24) >> 28))", A, A1, Bv, Bv)); break;
        case 5: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "t%d.read(%s, uint(%s))", slot, RSC2(c, slot, "uint2(%s, %s)", A, A1), Bv); break;
        case 7: slot = tex_slot(c, index, TEXTYPE_3D, false, false);
            sprintf(call, "t%d.read(uint3(%s, %s, %s))", slot, A, A1, Bv); break;
        case 8: slot = tex_slot(c, index, TEXTYPE_2D_ARRAY, false, true);
            sprintf(call, "t%d.read(%s, uint(%s))", slot, RSC2(c, slot, "uint2(%s, %s)", A1, Bv), A); break;
        case 12: slot = tex_slot(c, index, TEXTYPE_2D, false, false);
            sprintf(call, "t%d.read(%s, uint(%s))", slot, RSC2(c, slot, "uint2(int2(%s, %s) + int2(int(%s << 28) >> 28, int(%s << 24) >> 28))", A, A1, B1, B1), Bv); break;
        default: fail(c, "tlds info %d", info); return;
        }
    }
    write_tex_result(c, slot, call, mask, d0, d1, true, !bits(w, 59, 1));  // 0xd0/0xd2: .F16 results
}

// TEX (full form): coordinates from consecutive registers at gpr8, extra parameters at gpr20.
static void emit_tex(Ctx *c, uint64_t w, bool bindless) {
    int d = (int)bits(w, 0, 8), a = (int)bits(w, 8, 8), b = (int)bits(w, 20, 8);
    uint32_t index = bindless ? 0 : (uint32_t)bits(w, 36, 13);
    int target = (int)bits(w, 29, 2);
    bool array = bits(w, 28, 1), dc = bits(w, 50, 1), aoffi = bindless ? bits(w, 36, 1) : bits(w, 54, 1);
    uint32_t mask = (uint32_t)bits(w, 31, 4);
    int lod_mode = bindless ? (int)bits(w, 37, 3) : (int)bits(w, 55, 3);  // 0 none, 1 lz, 2 lb, 3 ll, 6 lba, 7 lla
    if (bindless) { fail(c, "bindless tex"); return; }
    int type = target == 0 ? (array ? TEXTYPE_1D_ARRAY : TEXTYPE_1D)
             : target == 1 ? (array ? TEXTYPE_2D_ARRAY : TEXTYPE_2D)
             : target == 2 ? TEXTYPE_3D
                           : (array ? TEXTYPE_CUBE_ARRAY : TEXTYPE_CUBE);
    int ncoord = target == 0 ? 1 : target == 1 ? 2 : 3;
    int slot = tex_slot(c, index, type, dc, array);
    if (c->glsl) {  // same register layout as below
        char cs[3][40], lay[96], lodv[48], offv[96], drv[48], gcall[4096];
        const char *co[3], *layp = NULL, *lodp = NULL, *offp = NULL, *drp = NULL;
        int ar2 = a, p2 = b, lk = 0;
        if (array) { sprintf(lay, "min(uint(r%d), uint(tsize%d(0).z) - 1u)", a, slot); c->reg_used[a] = 1; ar2 = a + 1; layp = lay; }
        for (int i = 0; i < ncoord; i++) { sprintf(cs[i], "as_type<float>(r%d)", ar2 + i); c->reg_used[ar2 + i] = 1; co[i] = cs[i]; }
        if (lod_mode == 2 || lod_mode == 3 || lod_mode == 6 || lod_mode == 7) {
            c->reg_used[p2] = 1;
            sprintf(lodv, "as_type<float>(r%d)", p2);
            lodp = lodv;
            lk = lod_mode == 2 || lod_mode == 6 ? 2 : 1;
            p2++;
        } else if (lod_mode == 1) {
            lk = 1;
            lodp = "0.0f";
        }
        if (aoffi) { c->reg_used[p2] = 1; sprintf(offv, "int2(int(r%d << 28) >> 28, int(r%d << 24) >> 28)", p2, p2); offp = offv; p2++; }
        if (dc) { c->reg_used[p2] = 1; sprintf(drv, "as_type<float>(r%d)", p2); drp = drv; p2++; }
        glsl_sample(c, gcall, slot, co, layp, drp, lk, lodp, offp);
        write_tex_result(c, slot, gcall, mask, d, RZ, false, false);
        return;
    }
    char coords[256] = "", layer[64] = "", tmp[64];
    int ar = a;
    // the hardware clamps the array index to the layer count
    if (array) { sprintf(layer, "min(uint(r%d), t%d.get_array_size() - 1u)", a, slot); c->reg_used[a] = 1; ar = a + 1; }
    for (int i = 0; i < ncoord; i++) {
        sprintf(tmp, "%sas_type<float>(r%d)", i ? ", " : "", ar + i);
        c->reg_used[ar + i] = 1;
        strcat(coords, tmp);
    }
    int pr = b;
    char lod[96] = "", dref[64] = "", off[128] = "";
    if (lod_mode == 2 || lod_mode == 3 || lod_mode == 6 || lod_mode == 7) {
        c->reg_used[pr] = 1;
        sprintf(lod, lod_mode == 2 || lod_mode == 6 ? ", bias(as_type<float>(r%d))" : ", level(as_type<float>(r%d))", pr);
        pr++;
    } else if (lod_mode == 1) {
        strcpy(lod, ", level(0)");
    }
    if (aoffi) {
        c->reg_used[pr] = 1;
        sprintf(off, ", int2(int(r%d << 28) >> 28, int(r%d << 24) >> 28)", pr, pr);
        pr++;
    }
    if (dc) { c->reg_used[pr] = 1; sprintf(dref, "as_type<float>(r%d)", pr); pr++; }
    const char *vec = ncoord == 1 ? "" : ncoord == 2 ? "float2" : "float3";
    char call[1024];
    if (dc)
        sprintf(call, "float4(t%d.sample_compare(s%d, %s(%s)%s%s, %s%s%s))", slot, slot, vec, coords, array ? ", " : "",
                layer, dref, lod, off);
    else
        sprintf(call, "t%d.sample(s%d, %s(%s)%s%s%s%s)", slot, slot, vec, coords, array ? ", " : "", layer, lod, off);
    write_tex_result(c, slot, call, mask, d, RZ, false, false);
}

// TXD (0xde38): a lookup with explicit derivatives - coordinates from gpr8, then a register with an array's layer (low
// 16 bits) and the offsets; the derivatives from gpr20 in the order du/dx, du/dy, dv/dx, dv/dy (per coordinate, X then
// Y). Facts from UltraTears' patch 0012 and Ryujinx's EmitTxd (after totk-pc-recomp's findings and yuzu); the code is
// ours. TOTK's surface has a G-buffer shader with TXDs: untranslated, ~11 draws a frame were skipped (2026-11-03).
// 1D, 2D and 2D arrays; no offsets.
static void emit_txd(Ctx *c, uint64_t w) {
    int d = (int)bits(w, 0, 8), a = (int)bits(w, 8, 8), b = (int)bits(w, 20, 8);
    uint32_t index = (uint32_t)bits(w, 36, 13), mask = (uint32_t)bits(w, 31, 4);
    int target = (int)bits(w, 29, 2);
    bool array = bits(w, 28, 1), aoffi = bits(w, 35, 1);
    if (!c->glsl) { fail(c, "TXD (MSL)"); return; }
    if (target > 1 || aoffi || (array && !target)) { fail(c, "TXD %s", aoffi ? "offset" : target ? "3d/cube" : "1d array"); return; }
    int n = target ? 2 : 1;
    int slot = tex_slot(c, index, target ? (array ? TEXTYPE_2D_ARRAY : TEXTYPE_2D) : TEXTYPE_1D, false, array);
    if (c->fail) return;
    for (int i = 0; i < n + array; i++) c->reg_used[a + i] = 1;
    for (int i = 0; i < 2 * n; i++) c->reg_used[b + i] = 1;
    char P[256], dx[128], dy[128], call[1024];
    if (n == 1) snprintf(P, sizeof P, "as_type<float>(r%d)", a);
    else if (!array) snprintf(P, sizeof P, "vec2(as_type<float>(r%d), as_type<float>(r%d))", a, a + 1);
    else snprintf(P, sizeof P, "vec3(as_type<float>(r%d), as_type<float>(r%d), float(min(r%d & 0xffffu, uint(tsize%d(0).z) - 1u)))",
                  a, a + 1, a + 2, slot);
    // (tests: LARECOMP_TXD_ORDER=1 the derivatives as du/dx, dv/dx, du/dy, dv/dy instead; LARECOMP_NO_TXD=1 untranslated,
    // the draws skipped as before 14e824e - the Depths' ceiling drew as streaks, #37 #52)
    static int order = -1, off = -1;
    if (order < 0) order = getenv("LARECOMP_TXD_ORDER") ? atoi(getenv("LARECOMP_TXD_ORDER")) : 0;
    if (off < 0) off = getenv("LARECOMP_NO_TXD") != NULL;
    if (off) { fail(c, "TXD (LARECOMP_NO_TXD)"); return; }
    if (n == 1) { snprintf(dx, sizeof dx, "as_type<float>(r%d)", b); snprintf(dy, sizeof dy, "as_type<float>(r%d)", b + 1); }
    else if (order == 1) {
        snprintf(dx, sizeof dx, "vec2(as_type<float>(r%d), as_type<float>(r%d))", b, b + 1);
        snprintf(dy, sizeof dy, "vec2(as_type<float>(r%d), as_type<float>(r%d))", b + 2, b + 3);
    } else {
        snprintf(dx, sizeof dx, "vec2(as_type<float>(r%d), as_type<float>(r%d))", b, b + 2);
        snprintf(dy, sizeof dy, "vec2(as_type<float>(r%d), as_type<float>(r%d))", b + 1, b + 3);
    }
    snprintf(call, sizeof call, "textureGrad(t%d, %s, %s, %s)", slot, P, dx, dy);
    write_tex_result(c, slot, call, mask, d, RZ, false, false);
}

// TLD (0xdc38, full-form texel fetch): the type in bits 28-30 (1D, 1D array, 2D, 2D array, 3D), the mask in 31-34;
// coordinates from gpr8 - an array's layer first (its low 16 bits), then x, y, z; from gpr20 in order the level (bit 55,
// else level 0), the offsets (bit 35: 4-bit signed x, y, z) and the sample (bit 50, multisample: not here). Layout from
// yuzu's TranslatorVisitor::TLD and Ryujinx's InstTld; the code is ours. Untranslated, a TOTK Depths fragment shader
// failed and its draws were skipped (2026-11-13, #37 #52).
static void emit_tld(Ctx *c, uint64_t w) {
    int d = (int)bits(w, 0, 8), a = (int)bits(w, 8, 8), b = (int)bits(w, 20, 8);
    uint32_t index = (uint32_t)bits(w, 36, 13), mask = (uint32_t)bits(w, 31, 4);
    int type = (int)bits(w, 28, 3);
    bool lod = bits(w, 55, 1), aoffi = bits(w, 35, 1), ms = bits(w, 50, 1), clamp = bits(w, 54, 1);
    if (!c->glsl) { fail(c, "TLD (MSL)"); return; }
    if (ms || clamp || type > 4) { fail(c, "TLD %s", ms ? "multisample" : clamp ? "clamp" : "cube / 3d array"); return; }
    bool array = type == 1 || type == 3;
    int n = type <= 1 ? 1 : type <= 3 ? 2 : 3;
    int tt = type == 0 ? TEXTYPE_1D : type == 1 ? TEXTYPE_1D_ARRAY : type == 2 ? TEXTYPE_2D : type == 3 ? TEXTYPE_2D_ARRAY : TEXTYPE_3D;
    int slot = tex_slot(c, index, tt, false, array);
    if (c->fail) return;
    for (int i = 0; i < n + array; i++) c->reg_used[a + i] = 1;
    int ca = a + array, p = b;
    char L[64] = "0", O[128] = "", ly[96] = "", co[512], call[1024];
    if (lod) { c->reg_used[p] = 1; snprintf(L, sizeof L, "int(r%d)", p); p++; }
    if (aoffi) {
        c->reg_used[p] = 1;
        if (n == 1) snprintf(O, sizeof O, " + (int(r%d << 28) >> 28)", p);
        else if (n == 2) snprintf(O, sizeof O, " + int2(int(r%d << 28) >> 28, int(r%d << 24) >> 28)", p, p);
        else snprintf(O, sizeof O, " + int3(int(r%d << 28) >> 28, int(r%d << 24) >> 28, int(r%d << 20) >> 28)", p, p, p);
        p++;
    }
    if (array) snprintf(ly, sizeof ly, "int(min(r%d & 0xffffu, uint(tsize%d(0).z) - 1u))", a, slot);
    if (n == 1) snprintf(co, sizeof co, "int(r%d)%s", ca, O);
    else if (n == 2) snprintf(co, sizeof co, "ivec2(%s)", RSC2(c, slot, "uint2(int2(int(r%d), int(r%d))%s)", ca, ca + 1, O));
    else snprintf(co, sizeof co, "ivec3(int(r%d), int(r%d), int(r%d))%s", ca, ca + 1, ca + 2, O);
    if (array) snprintf(call, sizeof call, "texelFetch(t%d, %s(%s, %s), %s)", slot, n == 1 ? "ivec2" : "ivec3", co, ly, L);
    else snprintf(call, sizeof call, "texelFetch(t%d, %s, %s)", slot, co, L);
    write_tex_result(c, slot, call, mask, d, RZ, false, false);
}

// TLD4 (full form): 4-texel component gather (0xc838 / mask 0xfc38).
static void emit_tld4(Ctx *c, uint64_t w) {
    int d = (int)bits(w, 0, 8), a = (int)bits(w, 8, 8), b = (int)bits(w, 20, 8);
    uint32_t index = (uint32_t)bits(w, 36, 13);
    int target = (int)bits(w, 29, 2);
    bool array = bits(w, 28, 1), dc = bits(w, 50, 1);
    int off_mode = (int)bits(w, 54, 2);  // 0 none, 1 aoffi, 2 ptp
    int comp = (int)bits(w, 56, 2);
    uint32_t mask = (uint32_t)bits(w, 31, 4);
    int type = target == 1 ? (array ? TEXTYPE_2D_ARRAY : TEXTYPE_2D)
             : target == 3 ? (array ? TEXTYPE_CUBE_ARRAY : TEXTYPE_CUBE)
                           : TEXTYPE_2D;
    int ncoord = target == 3 ? 3 : 2;
    int slot = tex_slot(c, index, type, dc, array);
    if (c->glsl) {
        char cs[3][40], lay[96], offv[128], drv[48], gcall[4096];
        const char *co[3], *layp = NULL, *offp = NULL, *drp = NULL;
        int ar2 = a, p2 = b;
        if (array) { sprintf(lay, "min(uint(r%d), uint(tsize%d(0).z) - 1u)", a, slot); c->reg_used[a] = 1; ar2 = a + 1; layp = lay; }
        for (int i = 0; i < ncoord; i++) { sprintf(cs[i], "as_type<float>(r%d)", ar2 + i); c->reg_used[ar2 + i] = 1; co[i] = cs[i]; }
        if (off_mode == 1) {
            c->reg_used[p2] = 1;
            sprintf(offv, "int2(int(r%d << 26) >> 26, int(r%d << 18) >> 26)", p2, p2);
            offp = offv;
            p2++;
        } else if (off_mode == 2) {
            c->reg_used[p2] = 1;
            c->reg_used[p2 + 1] = 1;
            sprintf(offv, "int2(int(r%d << 26) >> 26, int(r%d << 18) >> 26)", p2, p2);
            offp = offv;
            p2 += 2;
        }
        if (dc) { c->reg_used[p2] = 1; sprintf(drv, "as_type<float>(r%d)", p2); drp = drv; p2++; }
        glsl_gather(c, gcall, slot, co, layp, drp, offp, comp);
        write_tex_result(c, slot, gcall, mask, d, RZ, false, false);
        return;
    }
    char coords[256] = "", layer[64] = "", tmp[64];
    int ar = a;
    if (array) { sprintf(layer, "min(uint(r%d), t%d.get_array_size() - 1u)", a, slot); c->reg_used[a] = 1; ar = a + 1; }
    for (int i = 0; i < ncoord; i++) {
        sprintf(tmp, "%sas_type<float>(r%d)", i ? ", " : "", ar + i);
        c->reg_used[ar + i] = 1;
        strcat(coords, tmp);
    }
    int pr = b;
    char dref[64] = "", off[128] = "";
    if (off_mode == 1) {
        c->reg_used[pr] = 1;
        sprintf(off, ", int2(int(r%d << 26) >> 26, int(r%d << 18) >> 26)", pr, pr);
        pr++;
    } else if (off_mode == 2) {
        c->reg_used[pr] = 1;
        c->reg_used[pr + 1] = 1;
        sprintf(off, ", int2(int(r%d << 26) >> 26, int(r%d << 18) >> 26)", pr, pr);
        pr += 2;
    }
    if (dc) { c->reg_used[pr] = 1; sprintf(dref, "as_type<float>(r%d)", pr); pr++; }
    const char *vec = ncoord == 2 ? "float2" : "float3";
    const char *cname = comp == 1 ? "component::y" : comp == 2 ? "component::z" : comp == 3 ? "component::w" : "component::x";
    char call[1024];
    if (dc)
        sprintf(call, "t%d.gather_compare(s%d, %s(%s)%s%s, %s%s)", slot, slot, vec, coords, array ? ", " : "", layer, dref, off);
    else if (ncoord == 3)
        sprintf(call, "t%d.gather(s%d, %s(%s)%s%s, %s)", slot, slot, vec, coords, array ? ", " : "", layer, cname);
    else
        sprintf(call, "t%d.gather(s%d, %s(%s)%s%s%s, %s)", slot, slot, vec, coords, array ? ", " : "", layer, off[0] ? off : ", int2(0)", cname);
    write_tex_result(c, slot, call, mask, d, RZ, false, false);
}

// TLD4S (scalar/compact 2D gather, 0xdf00 / mask 0xff40): always writes all 4 gather lanes to d0/d0+1, d1/d1+1.
// Sources (as yuzu's texture_gather_swizzled.cpp): with AOFFI the coordinates are a, a+1, the offset b and the depth
// reference b+1; with DC only the coordinates are a, a+1 and the reference b; else the coordinates are a, b.
static void emit_tld4s(Ctx *c, uint64_t w) {
    int d0 = (int)bits(w, 0, 8), a = (int)bits(w, 8, 8), b = (int)bits(w, 20, 8), d1 = (int)bits(w, 28, 8);
    uint32_t index = (uint32_t)bits(w, 36, 13);
    bool dc = bits(w, 50, 1), aoffi = bits(w, 51, 1);
    int comp = (int)bits(w, 52, 2);
    bool f16 = bits(w, 55, 1);  // 0xdf00 = Tld4s (F32), 0xdf80 = Tld4sF16 (F16)
    char xb[16], yb[16], ob[16], rb[16];
    const char *X = reg(c, a, xb), *Y, *O = NULL, *D = NULL;
    if (aoffi || dc) Y = reg(c, a == RZ ? RZ : a + 1, yb);
    else Y = reg(c, b, yb);
    if (aoffi) {
        O = reg(c, b, ob);
        if (dc) D = reg(c, b == RZ ? RZ : b + 1, rb);
    } else if (dc) {
        D = reg(c, b, rb);
    }
    int slot = tex_slot(c, index, TEXTYPE_2D, dc, false);
    char offv[96] = "", drv[48] = "";
    if (O) snprintf(offv, sizeof offv, "int2(int(%s << 26) >> 26, int(%s << 18) >> 26)", O, O);
    if (D) snprintf(drv, sizeof drv, "as_type<float>(%s)", D);
    if (c->glsl) {
        char cs[2][48], gcall[4096];
        const char *co[2] = {cs[0], cs[1]};
        snprintf(cs[0], sizeof cs[0], "as_type<float>(%s)", X);
        snprintf(cs[1], sizeof cs[1], "as_type<float>(%s)", Y);
        glsl_gather(c, gcall, slot, co, NULL, D ? drv : NULL, O ? offv : NULL, comp);
        write_tex_result(c, slot, gcall, 0xf, d0, d1, true, f16);
        return;
    }
    const char *cname = comp == 1 ? "component::y" : comp == 2 ? "component::z" : comp == 3 ? "component::w" : "component::x";
    char call[1024];
    if (D)
        sprintf(call, "t%d.gather_compare(s%d, float2(as_type<float>(%s), as_type<float>(%s)), %s%s%s)", slot, slot, X, Y, drv,
                O ? ", " : "", offv);
    else
        sprintf(call, "t%d.gather(s%d, float2(as_type<float>(%s), as_type<float>(%s)), %s, %s)", slot, slot, X, Y,
                O ? offv : "int2(0)", cname);
    write_tex_result(c, slot, call, 0xf, d0, d1, true, f16);
}

// The constant buffer word a bindless handle register holds: the MOV c[bank][off] / LDC c[bank][RZ+off] that last
// wrote it before pc (straight-line search). false when something else defines it.
static bool handle_cbuf(const Ctx *c, uint32_t pc, int reg, uint32_t *bank, uint32_t *off) {
    const uint64_t *code = (const uint64_t *)c->code;
    for (size_t i = pc / 8; i-- > 0;) {
        if (i % 4 == 0) continue;
        uint64_t x = code[i];
        if ((int)bits(x, 0, 8) != reg) continue;
        if ((x & 0xfff8000000000000ull) == 0x4c98000000000000ull) {  // MOV cbuf
            *bank = (uint32_t)bits(x, 34, 5), *off = (uint32_t)bits(x, 20, 14) * 4;
            return true;
        }
        if ((x & 0xfff8000000000000ull) == 0xef90000000000000ull && (int)bits(x, 8, 8) == RZ) {  // LDC, absolute
            *bank = (uint32_t)bits(x, 36, 5), *off = (uint32_t)bits(x, 20, 16);
            return true;
        }
        return false;
    }
    return false;
}

// A texture slot for a bindless handle read from c[bank][off] (the runtime reads it there at draw time)
static int bindless_slot(Ctx *c, uint32_t bank, uint32_t off, int type, bool array) {
    for (int s = 0; s < c->info->ntex; s++)
        if (c->info->tex[s].bindless && c->info->tex[s].bindless_cbuf == bank && c->info->tex[s].bindless_offset == off) return s;
    int s = c->info->ntex++;
    if (s >= 31) { fail(c, "too many textures"); return 0; }
    c->tex_weak[s] = false;
    ShaderTexture *t = &c->info->tex[s];
    memset(t, 0, sizeof *t);
    t->type = (uint8_t)type;
    t->is_array = array;
    t->bindless = true;
    t->bindless_cbuf = bank;
    t->bindless_offset = off;
    return s;
}

// TMML (Texture MipMap Level, 0xdf58; TMML.B 0xdf60, the handle in register b): .x the mip level accessed, .y the
// computed LOD (textureQueryLod), as 24.8 fixed point (yuzu: texture_mipmap_level.cpp).
// TMML.B (BOTW: light rays, particles, terrain): the handle comes from a constant buffer (handle_cbuf) - from bank 2,
// NVN's bound texture table, it is a bound texture like a TEX index's (read there, the runtime's bank 2 has no
// handles: a null texture, LOD 0, the effects too sharp and too bright); else the texture of the
// next TEX / TEXS sampling the same coordinate register, the LOD queried being the one that sample uses.
static void emit_tmml(Ctx *c, uint64_t w, bool bindless, uint32_t pc) {
    int d = (int)bits(w, 0, 8), a = (int)bits(w, 8, 8), b = (int)bits(w, 20, 8);
    uint32_t index = bindless ? 0 : (uint32_t)bits(w, 36, 13);
    int target = (int)bits(w, 29, 2);
    bool array = bits(w, 28, 1);
    uint32_t mask = (uint32_t)bits(w, 31, 4);
    int type = target == 0 ? (array ? TEXTYPE_1D_ARRAY : TEXTYPE_1D)
             : target == 1 ? (array ? TEXTYPE_2D_ARRAY : TEXTYPE_2D)
             : target == 2 ? TEXTYPE_3D
                           : (array ? TEXTYPE_CUBE_ARRAY : TEXTYPE_CUBE);
    int slot = -1;
    uint32_t hbank, hoff;
    if (bindless && handle_cbuf(c, pc, b, &hbank, &hoff) && hbank == 2 && !getenv("LARECOMP_NO_BANK2")) {
        index = hoff / 4;  // NVN's bound texture table (c[2][0x20 + 8 * slot]): the same handle a TEX index reads
    } else if (bindless && handle_cbuf(c, pc, b, &hbank, &hoff)) {
        slot = bindless_slot(c, hbank, hoff, type, array);
        if (c->fail) return;
    } else if (bindless) {
        // (the next TEX / TEXS on the same coordinate register, else the last one before: a shader of BOTW 1.8.2 had
        // none after it and failed whole - its draws skipped)
        const uint64_t *code = (const uint64_t *)c->code;
        bool found = false;
        for (int dir = 1; dir >= -1 && !found; dir -= 2)
            for (size_t k = 1; k < 64 && !found; k++) {
                if (dir < 0 && k > pc / 8) break;
                size_t i = dir > 0 ? pc / 8 + k : pc / 8 - k;
                if (i >= c->ninsts) break;
                if (i % 4 == 0) continue;
                uint64_t x = code[i];
                bool tex = (x & 0xfc38000000000000ull) == 0xc038000000000000ull, texs = (x & 0xf600000000000000ull) == 0xd000000000000000ull;
                if ((tex || texs) && (int)bits(x, 8, 8) == a) index = (uint32_t)bits(x, 36, 13), found = true;
            }
        if (!found) {  // no texture to ask: LOD 0 (the finest level) rather than no draw at all
            static int told;
            if (!told++) fprintf(stderr, "[shader] TMML.B with no known texture (pc %#x): LOD 0\n", pc);
            int n = 0;
            for (int i = 0; i < 4; i++)
                if (mask & (1u << i)) {
                    if (d != RZ && d + n < RZ) { c->reg_used[d + n] = 1; sp(&c->body, "    r%d = 0u;\n", d + n); }
                    n++;
                }
            return;
        }
    }
    if (slot < 0) slot = tex_slot(c, index, -1, false, false);
    if (c->tex_weak[slot]) {
        c->info->tex[slot].type = (uint8_t)type;
        c->info->tex[slot].is_array = array;
    }
    int stype = c->info->tex[slot].type;
    int ncoord = (stype == TEXTYPE_1D || stype == TEXTYPE_1D_ARRAY) ? 1
               : (stype == TEXTYPE_2D || stype == TEXTYPE_2D_ARRAY) ? 2 : 3;
    int ar = array ? (a == RZ ? RZ : a + 1) : a;
    if (array && a < RZ) c->reg_used[a] = 1;
    char cs[3][48], coords[192];
    for (int i = 0; i < ncoord; i++) {
        int r = ar == RZ ? RZ : ar + i;
        if (r < RZ) c->reg_used[r] = 1;
        snprintf(cs[i], sizeof cs[i], "as_type<float>(%s)", R(r));
    }
    if (ncoord == 1) snprintf(coords, sizeof coords, "%s", cs[0]);
    else if (ncoord == 2) snprintf(coords, sizeof coords, "float2(%s, %s)", cs[0], cs[1]);
    else snprintf(coords, sizeof coords, "float3(%s, %s, %s)", cs[0], cs[1], cs[2]);
    if (c->glsl && c->stage == STAGE_FRAGMENT) {
        // Both as unsigned 24.8, a negative LOD (a magnified texture) as 0 - yuzu's F2U.32 (2e478a66c, "TOTK flickering
        // clouds"). Through int() a LOD of -0.5 became 0xffffff80, which the shader turns back into a float as unsigned
        // (I2F.U32): a LOD of ~16 million, clamped to the cloud particles' 2 - their noise sampled from the wrong mip
        // wherever the camera is close, the sea of clouds below the Great Sky Island in blocks (2026-10-30).
        sp(&c->body, "    { float2 lod = textureQueryLod(t%d, %s);\n"
                     "      uint4 q = uint4(uint(max(lod.x * 256.0f, 0.0f)), uint(max(lod.y * 256.0f, 0.0f)), 0u, 0u);\n",
           slot, coords);
    } else {
        sp(&c->body, "    { uint4 q = uint4(0u, 0u, 0u, 0u);\n");
    }
    int n = 0;
    for (int i = 0; i < 4; i++) {
        if (mask & (1u << i)) {
            if (d != RZ && d + n < RZ) {
                c->reg_used[d + n] = 1;
                sp(&c->body, "      r%d = q[%d];\n", d + n, i);
            }
            n++;
        }
    }
    sp(&c->body, "    }\n");
}

// ------------------------------------------------------------------ instruction translation
// ------------------------------------------------------------------ doubles (GLSL: in fp32, d2f / f2d in the prelude)
// A double in register pair r:r+1, as a float
static const char *dreg(Ctx *c, int r, char *buf) {
    sprintf(buf, "d2f(%s, %s)", R(r), r == RZ ? "0u" : R(r + 1));
    return buf;
}
// Operand B of a double op: register pair (20), 64-bit constant (cbuf at 34 / 20), or the immediate's top 20 bits of
// the double (as the float immediate's are of a float: its high word)
static const char *dsrc_b(Ctx *c, uint64_t w, char *buf) {
    char lo[128], hi[128];
    switch (b_form(w)) {
    case B_REG: return dreg(c, (int)bits(w, 20, 8), buf);
    case B_CBUF:
        cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, lo);
        cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4 + 4, NULL, hi);
        sprintf(buf, "d2f(%s, %s)", lo, hi);
        return buf;
    default:
        sprintf(buf, "d2f(0u, %s)", operand_b(c, w, true, hi));
        return buf;
    }
}
// DADD, DMUL, DFMA, DMNMX, DSETP (each in its register / constant / immediate forms)
static bool is_double_op(uint64_t w) {
    static const struct { uint64_t val, mask; } ops[] = {
        {0x5c70000000000000ull, 0xfff8000000000000ull}, {0x4c70000000000000ull, 0xfff8000000000000ull},
        {0x3870000000000000ull, 0xfef8000000000000ull}, {0x5c80000000000000ull, 0xfff8000000000000ull},
        {0x4c80000000000000ull, 0xfff8000000000000ull}, {0x3880000000000000ull, 0xfef8000000000000ull},
        {0x5b70000000000000ull, 0xfff0000000000000ull}, {0x5370000000000000ull, 0xfff0000000000000ull},
        {0x4b70000000000000ull, 0xfff0000000000000ull}, {0x3670000000000000ull, 0xfef0000000000000ull},
        {0x5c50000000000000ull, 0xfff8000000000000ull}, {0x4c50000000000000ull, 0xfff8000000000000ull},
        {0x3850000000000000ull, 0xfef8000000000000ull}, {0x5b80000000000000ull, 0xfff0000000000000ull},
        {0x4b80000000000000ull, 0xfff0000000000000ull}, {0x3680000000000000ull, 0xfef0000000000000ull}};
    for (size_t i = 0; i < sizeof ops / sizeof *ops; i++)
        if ((w & ops[i].mask) == ops[i].val) return true;
    return false;
}
// A float into the pair d:d+1 as a double
static void set_dreg(Ctx *c, int d, const char *expr) {
    if (d == RZ) return;
    c->reg_used[d] = 1;
    if (d + 1 < RZ) c->reg_used[d + 1] = 1;
    sp(&c->body, "    { uvec2 dd_ = f2d(%s); r%d = dd_.x;", expr, d);
    if (d + 1 < RZ) sp(&c->body, " r%d = dd_.y;", d + 1);
    sp(&c->body, " }\n");
}

// ------------------------------------------------------------------ global memory (LDG / STG / RED / ATOM)
// Opens a global memory access to [reg a (a + 1 too when wide) + off]: "    { <ga> ...; bool ok = ...;\n", ga its
// offset in the guest heap the gmem buffer maps (uint with maxwell_no_int64, else ulong), ok whether it's inside.
// The caller emits the access and closes the block.
static void gmem_open(Ctx *c, int a, bool wide, int64_t off) {
    c->info->uses_gmem = true;
    char addr[256];
    if (a == RZ) sprintf(addr, "ulong(%lld)", (long long)off);
    else if (wide) sprintf(addr, "((ulong(%s) << 32 | ulong(%s)) + ulong(%lld))", R(a + 1), R(a), (long long)off);
    else sprintf(addr, "(ulong(%s) + ulong(%lld))", R(a), (long long)off);
    if (c->glsl && maxwell_no_int64) {
        // Keep the full high word until after signed offset addition and base subtraction.
        // Only the checked heap-relative offset is 32-bit (the guest heap is at most 3.25 GiB).
        if (maxwell_gmem_size > 0x100000000ull) fail(c, "32-bit shader heap exceeds 4 GiB");
        const char *lo = a == RZ ? "0u" : R(a);
        const char *hi = a != RZ && wide ? R(a + 1) : "0u";
        sp(&c->body, "    { uint ac; uint al = uaddCarry(%s, 0x%08xu, ac); uint ah = %s + 0x%08xu + ac; "
            "uint ga = al - 0x%08xu; uint gh = ah - 0x%08xu - uint(al < 0x%08xu); bool ok = gh == 0u",
            lo, (uint32_t)off, hi, off < 0 ? 0xFFFFFFFFu : 0u,
            (uint32_t)maxwell_gmem_base, (uint32_t)(maxwell_gmem_base >> 32), (uint32_t)maxwell_gmem_base);
        if (maxwell_gmem_bda) sp(&c->body, " && ga < gheap_.limit");
        else if (maxwell_gmem_size < 0x100000000ull) sp(&c->body, " && ga < 0x%08xu", (uint32_t)maxwell_gmem_size);
        sp(&c->body, ";\n");
    } else if (c->glsl && maxwell_gmem_bda) {
        sp(&c->body, "    { ulong ga = %s - 0x%llxul; bool ok = ga < ulong(gheap_.limit);\n", addr,
           (unsigned long long)maxwell_gmem_base);
    } else {
        sp(&c->body, "    { ulong ga = %s - 0x%llxul; bool ok = ga < 0x%llxul;\n", addr,
           (unsigned long long)maxwell_gmem_base, (unsigned long long)maxwell_gmem_size);
    }
}

// The word an atomic op leaves for the old one `o` and the operand `v` (op: 0 ADD, 1 MIN, 2 MAX, 3 INC, 4 DEC, 5 AND,
// 6 OR, 7 XOR, 8 EXCH, 9 SAFEADD; size: 0 U32, 1 S32, 3 F32), into buf; false for one not done (64-bit, F16x2)
static bool atom_new(char *buf, int op, int size, const char *o, const char *v) {
    if (size == 3) return op == 0 && sprintf(buf, "as_u(as_f(%s) + as_f(%s))", o, v) > 0;  // (F32: ADD only)
    if (size > 1) return false;
    switch (op) {
    case 0: case 9: sprintf(buf, "(%s + %s)", o, v); return true;
    case 1: case 2:
        if (size == 1) sprintf(buf, "uint(%s(int(%s), int(%s)))", op == 1 ? "min" : "max", o, v);
        else sprintf(buf, "%s(%s, %s)", op == 1 ? "min" : "max", o, v);
        return true;
    case 3: sprintf(buf, "(%s >= %s ? 0u : %s + 1u)", o, v, o); return true;
    case 4: sprintf(buf, "((%s == 0u || %s > %s) ? %s : %s - 1u)", o, o, v, v, o); return true;
    case 5: sprintf(buf, "(%s & %s)", o, v); return true;
    case 6: sprintf(buf, "(%s | %s)", o, v); return true;
    case 7: sprintf(buf, "(%s ^ %s)", o, v); return true;
    case 8: sprintf(buf, "%s", v); return true;
    }
    return false;
}

// One atomic op on the 32-bit word m (a buffer or shared element), the old value into ao_: GLSL's own atomic where
// there is one, else a compare-and-swap loop. atomic false: a plain read-modify-write (a stage whose smem is a
// private array). False for an op not done.
static bool emit_atomic(Ctx *c, const char *m, int op, int size, const char *v, bool atomic) {
    static const char *const fn[] = {"atomicAdd", "atomicMin", "atomicMax", NULL, NULL, "atomicAnd", "atomicOr",
                                     "atomicXor", "atomicExchange", "atomicAdd"};
    char nv[512];
    if (!atom_new(nv, op, size, "ao_", v)) return false;
    if (!atomic) sp(&c->body, "        ao_ = %s; %s = %s;\n", m, m, nv);
    else if (op < 10 && fn[op] && (size == 0 || (size == 1 && op != 1 && op != 2)))
        sp(&c->body, "        ao_ = %s(%s, %s);\n", fn[op], m, v);
    else
        sp(&c->body, "        ao_ = %s; for (;;) { uint an_ = %s; uint ap_ = atomicCompSwap(%s, ao_, an_); "
           "if (ap_ == ao_) break; ao_ = ap_; }\n", m, nv, m);
    return true;
}

static void emit_insn(Ctx *c, uint64_t w, uint32_t pc) {
    char t[2048], u[2048];
    int d = (int)bits(w, 0, 8), a = (int)bits(w, 8, 8);
    int pr = (int)bits(w, 16, 3);
    bool prn = bits(w, 19, 1);
    uint16_t op13 = (uint16_t)(w >> 51);  // top 13 bits
    // predicate guard. SSY/PBK/PCNT/PRET take no predicate: those bits are zero in the encoding,
    // which would otherwise read as @P0.
    uint64_t top12 = w & 0xfff0000000000000ull;
    if (top12 == 0xe290000000000000ull || top12 == 0xe2a0000000000000ull || top12 == 0xe2b0000000000000ull ||
        top12 == 0xe270000000000000ull) {
        pr = PT;
        prn = false;
    }
    bool guarded = !(pr == PT && !prn);
    if (pr == PT && prn) return;  // @!pt: never executes
    if (guarded) sp(&c->body, "  if (%s) {\n", P(pr, prn));

#define OPM(val, mask) ((w & (uint64_t)(mask)) == (uint64_t)(val))
    if (OPM(0xe300000000000000ull, 0xfff0000000000000ull)) {  // EXIT
        sp(&c->body, c->branchy ? "    exit_now = true; break;\n" : "    break;\n");
    } else if (OPM(0xe330000000000000ull, 0xfff0000000000000ull)) {  // KIL
        c->info->uses_discard = true;
        if (getenv("LARECOMP_NO_DISCARD")) {
        } else if (!c->glsl) sp(&c->body, "    discard_fragment();\n");
        else if (c->stage == STAGE_FRAGMENT) sp(&c->body, "    discard;\n");
        else sp(&c->body, "    /* kil */\n");  // GLSL has discard in fragment shaders only
    } else if (OPM(0xe240000000000000ull, 0xfff0000000000020ull)) {  // BRA
        uint32_t target = norm_target((int64_t)pc + 8 + sbits(w, 20, 24));
        c->uses_branches = true;
        int test = (int)bits(w, 0, 5);  // (CC.T: always; anything else tests the flags of the last .CC result)
        if (test != 15) {
            const char *cond = cc_test(test);
            if (!cond) fail(c, "bra cc test %d", test);
            else { c->uses_cc = true; sp(&c->body, "    if (%s) { pc = %uu; continue; }\n", cond, target); }
        } else sp(&c->body, "    pc = %uu; continue;\n", target);
    } else if (c->static_stacks && (OPM(0xe290000000000000ull, 0xfff0000000000020ull) || OPM(0xe2a0000000000000ull, 0xfff0000000000020ull) ||
                                    OPM(0xe2b0000000000000ull, 0xfff0000000000020ull))) {  // SSY / PBK / PCNT, resolved
        c->uses_branches = true;
    } else if (c->static_stacks && (OPM(0xf0f8000000000000ull, 0xfff8000000000000ull) || OPM(0xe340000000000000ull, 0xfff0000000000000ull) ||
                                    OPM(0xe350000000000000ull, 0xfff0000000000000ull))) {  // SYNC / BRK / CONT, resolved
        int32_t t = c->flow_to[pc / 8];
        if (t >= 0) sp(&c->body, "    pc = %uu; continue;\n", (uint32_t)t);
        else sp(&c->body, "    exit_now = true; break;\n");  // (never reached)
    } else if (OPM(0xe290000000000000ull, 0xfff0000000000020ull)) {  // SSY
        c->uses_branches = true;
        sp(&c->body, "    ssy[ssy_n++] = %uu;\n", norm_target((int64_t)pc + 8 + sbits(w, 20, 24)));
    } else if (OPM(0xe2a0000000000000ull, 0xfff0000000000020ull)) {  // PBK
        c->uses_branches = true;
        sp(&c->body, "    pbk[pbk_n++] = %uu;\n", norm_target((int64_t)pc + 8 + sbits(w, 20, 24)));
    } else if (OPM(0xe2b0000000000000ull, 0xfff0000000000020ull)) {  // PCNT
        c->uses_branches = true;
        sp(&c->body, "    pcnt[pcnt_n++] = %uu;\n", norm_target((int64_t)pc + 8 + sbits(w, 20, 24)));
    } else if (OPM(0xf0f8000000000000ull, 0xfff8000000000000ull)) {  // SYNC
        sp(&c->body, "    pc = ssy[--ssy_n]; continue;\n");
    } else if (OPM(0xe340000000000000ull, 0xfff0000000000000ull)) {  // BRK
        sp(&c->body, "    pc = pbk[--pbk_n]; continue;\n");
    } else if (OPM(0xe350000000000000ull, 0xfff0000000000000ull)) {  // CONT
        sp(&c->body, "    pc = pcnt[pcnt_n - 1]; continue;\n");
    } else if (OPM(0xf0f0000000000000ull, 0xfff8000000000000ull) || OPM(0x50b0000000000000ull, 0xfff8000000000000ull) ||
               OPM(0xef98000000000000ull, 0xfff8000000000000ull)) {
        // DEPBAR / NOP / MEMBAR
    } else if (OPM(0xe00000000000ff00ull, 0xff0000400000ff00ull) || OPM(0xe000004000000000ull, 0xff00004000000000ull)) {
        // IPA: interpolate fragment input
        bool idx = bits(w, 38, 1);
        uint32_t addr = (uint32_t)bits(w, 28, 10);
        int mode = (int)bits(w, 54, 2);  // 0 pass, 1 multiply, 2 constant, 3 sc
        if (idx) { fail(c, "ipa idx"); }
        if (addr >= 0x80 && addr < 0x280) {
            int at = (addr - 0x80) >> 4;
            if (mode == 2) c->flat_mask |= 1u << at;
        }
        c->ipa_mode = mode;
        c->ipa_mul = (int)bits(w, 20, 8);
        attr_load(c, d, addr, NULL);
        c->ipa_mode = -1;
        if (bits(w, 51, 1) && d != RZ) sp(&c->body, "    r%d = as_type<uint>(saturate(as_type<float>(r%d)));\n", d, d);
        else if (addr == 0x7C && mode == 0 && !idx && d != RZ && !guarded) c->ipa_w_reg = d, c->ipa_w_mark = 1;
    } else if (OPM(0xefd8000000000000ull, 0xfff8000000000000ull)) {  // LD attribute
        int n = 1 + (int)bits(w, 47, 2);
        uint32_t addr = (uint32_t)bits(w, 20, 10);
        int ia = (int)bits(w, 8, 8);
        if (ia != RZ) { fail(c, "indexed ld a[]"); }
        for (int i = 0; i < n; i++) attr_load(c, d + i, addr + 4 * i, NULL);
    } else if (OPM(0xeff0000000000000ull, 0xfff8000000000000ull)) {  // ST attribute
        int n = 1 + (int)bits(w, 47, 2);
        uint32_t addr = (uint32_t)bits(w, 20, 10);
        for (int i = 0; i < n; i++) attr_store(c, d + i, addr + 4 * i);
    } else if (OPM(0xef90000000000000ull, 0xfff8000000000000ull)) {  // LD c[idx][reg + imm]
        int idx = (int)bits(w, 36, 5);
        // signed (Ryujinx Ldc: Imm16ToSInt(CbufOffset); yuzu's offset field is s64): TOTK's 4-bone skinning keeps a
        // bone's matrix address + 32 and reads its first two rows at -32 / -16. Read unsigned, those went 64 KB on -
        // past the buffer, the last vec4's garbage for two of four bones: Link's torso and Zelda collapsed into rods.
        int64_t off = (int64_t)(int16_t)bits(w, 20, 16);
        int sz = (int)bits(w, 48, 3);
        int n = sz == 5 ? 2 : 1;
        char rb[16];
        const char *dyn = a == RZ ? NULL : reg(c, a, rb);
        // LDC.64 R4, c[i][R4 + x]: the address register is also a destination. Read it once before the writes, or
        // the second word comes from c[i][<first word> + x + 4] (fix from letsgo-recomp)
        bool overlap = dyn && n > 1 && a >= d && a < d + n;
        if (overlap) { sp(&c->body, "    { uint ldc_addr = %s;\n", dyn); dyn = "ldc_addr"; }
        for (int i = 0; i < n; i++) {
            char cb[256];
            cbuf_ref(c, idx, off + 4 * i, dyn, cb);
            if (dyn) c->info->cbuf_size[idx] = 0x10000;
            set_reg(c, d + i, cb);
        }
        if (overlap) sp(&c->body, "    }\n");
    } else if (OPM(0xd000000000000000ull, 0xf600000000000000ull)) {  // TEXS
        emit_texs(c, w, false);
    } else if (OPM(0xd200000000000000ull, 0xf600000000000000ull)) {  // TLDS
        emit_texs(c, w, true);
    } else if (OPM(0xc038000000000000ull, 0xfc38000000000000ull)) {  // TEX
        emit_tex(c, w, false);
    } else if (OPM(0xdeb8000000000000ull, 0xfff8000000000000ull)) {  // TEX.B (bindless)
        emit_tex(c, w, true);
    } else if (OPM(0xde38000000000000ull, 0xfff8000000000000ull)) {  // TXD
        emit_txd(c, w);
    } else if (OPM(0xdc38000000000000ull, 0xfff8000000000000ull)) {  // TLD
        emit_tld(c, w);
    } else if (OPM(0xc838000000000000ull, 0xfc38000000000000ull)) {  // TLD4
        emit_tld4(c, w);
    } else if (OPM(0xdf00000000000000ull, 0xff40000000000000ull)) {  // TLD4S
        emit_tld4s(c, w);
    } else if (OPM(0xdf58000000000000ull, 0xfff8000000000000ull)) {  // TMML
        emit_tmml(c, w, false, pc);
    } else if (OPM(0xdf60000000000000ull, 0xfff8000000000000ull)) {  // TMML.B (bindless)
        emit_tmml(c, w, true, pc);
    } else if (OPM(0xdf48000000000000ull, 0xfff8000000000000ull)) {  // TXQ
        uint32_t index = (uint32_t)bits(w, 36, 13);
        int qt = (int)bits(w, 22, 6);
        uint32_t mask = (uint32_t)bits(w, 31, 4);
        int slot = tex_slot(c, index, -1, false, false);  // the type comes from a sample, if any
        if (qt == 1 && c->glsl) {  // tsize<slot>() is emitted with the slot's final type (the guest size of scaled ones)
            c->uses_rscale = true;
            sp(&c->body, "    { uint lv = %s; uvec4 q = uvec4(uint(floor(float(tsize%d(int(lv)).x) / rscale[%d].x + 0.5f)), "
               "uint(floor(float(tsize%d(int(lv)).y) / rscale[%d].y + 0.5f)), 1u, uint(textureQueryLevels(t%d)));\n",
               R(a), slot, slot + 1, slot, slot + 1, slot);
            int n = 0;
            for (int i = 0; i < 4; i++)
                if (mask & (1u << i)) { c->reg_used[d + n] = 1; sp(&c->body, "      r%d = q[%d];\n", d + n, i); n++; }
            sp(&c->body, "    }\n");
        } else if (qt == 1) {  // dimension
            if (c->stage != STAGE_VERTEX) {  // report the guest size of scaled allocations
                c->uses_rscale = true;
                sp(&c->body, "    { uint lv = %s; uint4 q = uint4(uint(round(float(t%d.get_width(lv)) / rscale[%d].x)), "
                   "uint(round(float(t%d.get_height(lv)) / rscale[%d].y)), 1, t%d.get_num_mip_levels());\n",
                   R(a), slot, slot + 1, slot, slot + 1, slot);
            } else {
                sp(&c->body, "    { uint lv = %s; uint4 q = uint4(t%d.get_width(lv), t%d.get_height(lv), 1, t%d.get_num_mip_levels());\n",
                   R(a), slot, slot, slot);
            }
            int n = 0;
            for (int i = 0; i < 4; i++)
                if (mask & (1u << i)) { c->reg_used[d + n] = 1; sp(&c->body, "      r%d = q[%d];\n", d + n, i); n++; }
            sp(&c->body, "    }\n");
        } else {
            fail(c, "txq type %d", qt);
        }
    } else if (OPM(0x5080000000000000ull, 0xfff8000000000000ull)) {  // MUFU
        int fn = (int)bits(w, 20, 4);
        const char *x = NA(F(R(a)), bits(w, 48, 1), bits(w, 46, 1));
        switch (fn) {
        case 0: sprintf(t, "cos(%s)", x); break;
        case 1: sprintf(t, "sin(%s)", x); break;
        case 2: sprintf(t, "exp2(%s)", x); break;
        case 3: sprintf(t, "log2(%s)", x); break;
        case 4: sprintf(t, "(1.0f / %s)", x); break;
        case 5: sprintf(t, "rsqrt(%s)", x); break;
        case 8: sprintf(t, "sqrt(%s)", x); break;
        default: fail(c, "mufu %d", fn); return;
        }
        set_reg(c, d, FRES(t, bits(w, 50, 1)));
        if (fn == 4 && a != RZ && d != RZ && c->ipa_w[a] == 1 && !bits(w, 48, 1) && !bits(w, 46, 1) && !bits(w, 50, 1) && !guarded)
            c->ipa_w_reg = d, c->ipa_w_mark = 2;  // (1 / gl_FragCoord.w: attr_load)
    } else if (OPM(0x5c90000000000000ull, 0xfff8000000000000ull) || OPM(0x4c90000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3890000000000000ull, 0xfef8000000000000ull)) {  // RRO: range reduction (no-op for us)
        const char *x = NA(F(B(true)), bits(w, 45, 1), bits(w, 49, 1));
        set_reg(c, d, FRES(x, false));
    } else if (OPM(0x5c58000000000000ull, 0xfff8000000000000ull) || OPM(0x4c58000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3858000000000000ull, 0xfef8000000000000ull)) {  // FADD
        sprintf(t, "(%s + %s)", NA(F(R(a)), bits(w, 48, 1), bits(w, 46, 1)), NA(F(B(true)), bits(w, 45, 1), bits(w, 49, 1)));
        set_reg(c, d, FRES(t, bits(w, 50, 1)));
    } else if (OPM(0x0800000000000000ull, 0xfc00000000000000ull)) {  // FADD32I
        sprintf(u, "as_type<float>(0x%08xu)", (uint32_t)bits(w, 20, 32));
        sprintf(t, "(%s + %s)", NA(F(R(a)), bits(w, 56, 1), bits(w, 54, 1)), NA(u, bits(w, 53, 1), bits(w, 57, 1)));
        set_reg(c, d, FRES(t, false));
    } else if (OPM(0x5c68000000000000ull, 0xfff8000000000000ull) || OPM(0x4c68000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3868000000000000ull, 0xfef8000000000000ull)) {  // FMUL
        static const char *const scale[] = {"", " * 0.5f", " * 0.25f", " * 0.125f", " * 8.0f", " * 4.0f", " * 2.0f", ""};
        sprintf(t, "(%s * %s%s)", F(R(a)), NA(F(B(true)), bits(w, 48, 1), false), scale[bits(w, 41, 3)]);
        set_reg(c, d, FRES(t, bits(w, 50, 1)));
    } else if (OPM(0x1e00000000000000ull, 0xff00000000000000ull)) {  // FMUL32I
        sprintf(t, "(%s * as_type<float>(0x%08xu))", F(R(a)), (uint32_t)bits(w, 20, 32));
        set_reg(c, d, FRES(t, bits(w, 55, 1)));
    } else if (OPM(0x5980000000000000ull, 0xff80000000000000ull) || OPM(0x4980000000000000ull, 0xff80000000000000ull) ||
               OPM(0x5180000000000000ull, 0xff80000000000000ull) || OPM(0x3280000000000000ull, 0xfe80000000000000ull)) {  // FFMA
        const char *bv;
        char cbuf_c[256], bbuf[256];
        const char *cv = operand_c_for_ffma(c, w, cbuf_c, &bv, bbuf);
        sprintf(t, "fma(%s, %s, %s)", F(R(a)), NA(F(bv), bits(w, 48, 1), false), NA(F(cv), bits(w, 49, 1), false));
        set_reg(c, d, FRES(t, bits(w, 50, 1)));
    } else if (OPM(0x0c00000000000000ull, 0xfc00000000000000ull)) {  // FFMA32I
        sprintf(u, "as_type<float>(0x%08xu)", (uint32_t)bits(w, 20, 32));
        sprintf(t, "fma(%s, %s, %s)", NA(F(R(a)), bits(w, 56, 1), false), u, NA(F(R(d)), bits(w, 57, 1), false));
        set_reg(c, d, FRES(t, bits(w, 55, 1)));
    } else if (OPM(0x5c60000000000000ull, 0xfff8000000000000ull) || OPM(0x4c60000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3860000000000000ull, 0xfef8000000000000ull)) {  // FMNMX
        const char *x = NA(F(R(a)), bits(w, 48, 1), bits(w, 46, 1)), *y = NA(F(B(true)), bits(w, 45, 1), bits(w, 49, 1));
        sprintf(t, "(%s ? fmin(%s, %s) : fmax(%s, %s))", P((int)bits(w, 39, 3), bits(w, 42, 1)), x, y, x, y);
        set_reg(c, d, FRES(t, false));
    } else if (OPM(0x5bb0000000000000ull, 0xfff0000000000000ull) || OPM(0x4bb0000000000000ull, 0xfff0000000000000ull) ||
               OPM(0x36b0000000000000ull, 0xfef0000000000000ull)) {  // FSETP
        const char *x = NA(F(R(a)), bits(w, 43, 1), bits(w, 7, 1)), *y = NA(F(B(true)), bits(w, 6, 1), bits(w, 44, 1));
        char cmp[512];
        fcmp_expr(cmp, (int)bits(w, 48, 4), x, y);
        int p = (int)bits(w, 3, 3), q = (int)bits(w, 0, 3), bo = (int)bits(w, 45, 2);
        const char *pc_ = P((int)bits(w, 39, 3), bits(w, 42, 1));
        if (p != PT) { c->pred_used[p] = 1; sp(&c->body, "    { bool cmp = %s; bool pp = %s;\n      p%d = cmp %s pp;\n", cmp, pc_, p, bool_op(bo)); }
        else sp(&c->body, "    { bool cmp = %s; bool pp = %s;\n", cmp, pc_);
        if (q != PT) { c->pred_used[q] = 1; sp(&c->body, "      p%d = !cmp %s pp;\n", q, bool_op(bo)); }
        sp(&c->body, "    }\n");
    } else if (OPM(0x5800000000000000ull, 0xff00000000000000ull) || OPM(0x4800000000000000ull, 0xfe00000000000000ull) ||
               OPM(0x3000000000000000ull, 0xfe00000000000000ull)) {  // FSET
        const char *x = NA(F(R(a)), bits(w, 43, 1), bits(w, 54, 1)), *y = NA(F(B(true)), bits(w, 53, 1), bits(w, 44, 1));
        char cmp[512];
        fcmp_expr(cmp, (int)bits(w, 48, 4), x, y);
        sprintf(t, "((%s) %s %s)", cmp, bool_op((int)bits(w, 45, 2)), P((int)bits(w, 39, 3), bits(w, 42, 1)));
        sprintf(u, bits(w, 52, 1) ? "(%s ? 0x3f800000u : 0u)" : "(%s ? 0xFFFFFFFFu : 0u)", t);
        if (bits(w, 47, 1)) {  // .CC (often into RZ, for a following BRA CC.xx: the sky's ground test)
            c->uses_cc = true;
            sp(&c->body, "    { uint ccv = %s; ccz = ccv == 0u; ccs = int(ccv) < 0; }\n", u);
        }
        set_reg(c, d, u);
    } else if (OPM(0x5ba0000000000000ull, 0xfff0000000000000ull) || OPM(0x4ba0000000000000ull, 0xfff0000000000000ull) ||
               OPM(0x36a0000000000000ull, 0xfef0000000000000ull) || OPM(0x53a0000000000000ull, 0xfff0000000000000ull)) {  // FCMP
        char cmp[512], cb[256], bb[256];
        const char *bv, *cv;
        if (OPM(0x53a0000000000000ull, 0xfff0000000000000ull)) {
            bv = R((int)bits(w, 39, 8));
            cv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb);
        } else {
            bv = operand_b(c, w, true, bb);
            cv = R((int)bits(w, 39, 8));
        }
        fcmp_expr(cmp, (int)bits(w, 48, 4), F(cv), "0.0f");
        sprintf(t, "(%s ? %s : %s)", cmp, R(a), bv);
        set_reg(c, d, t);
    } else if (OPM(0x5c98000000000000ull, 0xfff8000000000000ull) || OPM(0x4c98000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3898000000000000ull, 0xfef8000000000000ull)) {  // MOV
        set_reg(c, d, B(false));
    } else if (OPM(0x0100000000000000ull, 0xfff0000000000000ull)) {  // MOV32I
        sprintf(t, "0x%08xu", (uint32_t)bits(w, 20, 32));
        set_reg(c, d, t);
    } else if (OPM(0x5ca0000000000000ull, 0xfff8000000000000ull) || OPM(0x4ca0000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x38a0000000000000ull, 0xfef8000000000000ull)) {  // SEL
        sprintf(t, "(%s ? %s : %s)", P((int)bits(w, 39, 3), bits(w, 42, 1)), R(a), B(false));
        set_reg(c, d, t);
    } else if (OPM(0x5cb0000000000000ull, 0xfff8000000000000ull) || OPM(0x4cb0000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x38b0000000000000ull, 0xfef8000000000000ull)) {  // F2I (src fmt bits 10-11: 1 F16; dst size bits 8-9)
        char srcv[512];
        if (bits(w, 10, 2) == 1 && c->glsl) sprintf(srcv, "h2f((%s >> %du) & 0xFFFFu)", B(false), 16 * (int)bits(w, 41, 1));
        else if (bits(w, 10, 2) == 1) sprintf(srcv, "float(as_type<half2>(%s)[%d])", B(false), (int)bits(w, 41, 1));
        else if (bits(w, 10, 2) == 3 && c->glsl) dsrc_b(c, w, srcv);  // (an F64 source)
        else strcpy(srcv, F(B(true)));
        const char *x = NA(srcv, bits(w, 45, 1), bits(w, 49, 1));
        int rnd = (int)bits(w, 39, 2);
        bool sgn = bits(w, 12, 1), i16 = bits(w, 8, 2) == 1;
        static const char *const rf[] = {"rint", "floor", "ceil", "trunc"};
        if (i16)
            sprintf(t, sgn ? "uint(int(clamp(%s(%s), -32768.0f, 32767.0f)))" : "uint(clamp(%s(%s), 0.0f, 65535.0f))", rf[rnd], x);
        else
            sprintf(t, sgn ? "uint(int(clamp(%s(%s), -2147483648.0f, 2147483520.0f)))" : "uint(clamp(%s(%s), 0.0f, 4294967040.0f))", rf[rnd], x);
        set_reg(c, d, t);
    } else if (OPM(0x5cb8000000000000ull, 0xfff8000000000000ull) || OPM(0x4cb8000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x38b8000000000000ull, 0xfef8000000000000ull)) {  // I2F
        bool sgn = bits(w, 13, 1);
        int sz = (int)bits(w, 10, 2), sel = (int)bits(w, 41, 2);
        char src[256];
        const char *bv = B(false);
        if (sz == 0) sprintf(src, sgn ? "int(char((%s >> %d) & 0xFF))" : "((%s >> %d) & 0xFFu)", bv, sel * 8);
        else if (sz == 1) sprintf(src, sgn ? "int(short((%s >> %d) & 0xFFFF))" : "((%s >> %d) & 0xFFFFu)", bv, sel * 8);
        else sprintf(src, sgn ? "int(%s)" : "%s", bv);
        sprintf(u, "float(%s)", src);
        if (bits(w, 8, 2) == 1) {  // F16 result in the low half
            char h[700];
            snprintf(h, sizeof h, c->glsl ? "(packHalf2x16(vec2(%s, 0.0f)))" : "(uint(as_type<ushort>(half(%s))))",
                     NA(u, bits(w, 45, 1), bits(w, 49, 1)));
            set_reg(c, d, h);
        } else if (bits(w, 8, 2) == 3 && c->glsl) {  // F64 result in d:d+1
            set_dreg(c, d, NA(u, bits(w, 45, 1), bits(w, 49, 1)));
        } else {
            set_reg(c, d, FRES(NA(u, bits(w, 45, 1), bits(w, 49, 1)), false));
        }
    } else if (OPM(0x5ca8000000000000ull, 0xfff8000000000000ull) || OPM(0x4ca8000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x38a8000000000000ull, 0xfef8000000000000ull)) {  // F2F (formats: 1 F16, 2 F32; bit 41 = high half)
        int dfmt = (int)bits(w, 8, 2), sfmt = (int)bits(w, 10, 2);  // (3: F64 - GLSL, through fp32)
        char srcv[512];
        if (sfmt == 1 && c->glsl) sprintf(srcv, "h2f((%s >> %du) & 0xFFFFu)", B(false), 16 * (int)bits(w, 41, 1));
        else if (sfmt == 1) sprintf(srcv, "float(as_type<half2>(%s)[%d])", B(false), (int)bits(w, 41, 1));
        else if (sfmt == 3 && c->glsl) dsrc_b(c, w, srcv);
        else strcpy(srcv, F(B(true)));
        const char *x = NA(srcv, bits(w, 45, 1), bits(w, 49, 1));
        int mode = (int)((bits(w, 39, 2)) | (bits(w, 42, 1) << 2));
        switch (mode) {
        case 4: sprintf(t, "rint(%s)", x); break;
        case 5: sprintf(t, "floor(%s)", x); break;
        case 6: sprintf(t, "ceil(%s)", x); break;
        case 7: sprintf(t, "trunc(%s)", x); break;
        default: sprintf(t, "%s", x);
        }
        if (dfmt == 1) {  // F16 result in the low half, high half zero
            char h[1100];
            snprintf(h, sizeof h, c->glsl ? "(packHalf2x16(vec2(%s, 0.0f)))" : "(uint(as_type<ushort>(half(%s))))",
                     bits(w, 50, 1) ? (sprintf(u, "saturate(%s)", t), u) : t);
            set_reg(c, d, h);
        } else if (dfmt == 3 && c->glsl) {  // F64 result in d:d+1
            set_dreg(c, d, bits(w, 50, 1) ? (sprintf(u, "saturate(%s)", t), u) : t);
        } else {
            set_reg(c, d, FRES(t, bits(w, 50, 1)));
        }
    } else if (OPM(0x5c10000000000000ull, 0xfff8000000000000ull) || OPM(0x4c10000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3810000000000000ull, 0xfef8000000000000ull)) {  // IADD
        if (bits(w, 43, 1) || bits(w, 47, 1)) c->uses_cc = true;
        sprintf(t, "(%s%s + %s%s%s)", bits(w, 49, 1) ? "-" : "", R(a), bits(w, 48, 1) ? "-" : "", B(false),
                bits(w, 43, 1) ? " + cc" : "");
        if (bits(w, 47, 1)) {
            sp(&c->body, "    { uint s = %s%s; uint add_b = %s%s; uint res = s + add_b%s; cc = (res < s) ? 1u : 0u;\n", bits(w, 49, 1) ? "-" : "",
               R(a), bits(w, 48, 1) ? "-" : "", B(false), bits(w, 43, 1) ? " + cc" : "");
            if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = res;\n", d); }
            sp(&c->body, "    }\n");
        } else {
            set_reg(c, d, t);
        }
    } else if (OPM(0x1c00000000000000ull, 0xfe00000000000000ull)) {  // IADD32I (CC bit 52, X bit 53)
        bool wcc = bits(w, 52, 1), x = bits(w, 53, 1);
        if (wcc || x) c->uses_cc = true;
        if (c->glsl && maxwell_no_int64) {
            sp(&c->body, "    { uint ca, cb; uint sum = uaddCarry(%s%s, 0x%08xu, ca); sum = uaddCarry(sum, %s, cb);\n",
                bits(w, 56, 1) ? "-" : "", R(a), (uint32_t)bits(w, 20, 32), x ? "cc" : "0u");
            if (wcc) sp(&c->body, "      cc = (ca + cb) & 1u;\n");
            if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = uint(sum);\n", d); }
            sp(&c->body, "    }\n");
        } else if (c->glsl && !wcc && !x && maxwell_iadd32_plain) {
            // no carry in or out: a plain 32-bit add (the uint64 sum only added a truncation, and r49p1's
            // compiler stalled on those in TOTK's huge state-machine vertex shaders, issue #193). PR #215 review:
            // behind the r49 gate (was every GPU) - other drivers need a regression run before that change.
            if (d != RZ) {
                c->reg_used[d] = 1;
                sp(&c->body, "    r%d = %s%s + 0x%08xu;\n", d, bits(w, 56, 1) ? "-" : "", R(a), (uint32_t)bits(w, 20, 32));
            }
        } else {
            sp(&c->body, "    { ulong sum = ulong(%s%s) + ulong(0x%08xu)%s;%s\n", bits(w, 56, 1) ? "-" : "", R(a), (uint32_t)bits(w, 20, 32),
               x ? " + ulong(cc)" : "", wcc ? " cc = uint(sum >> 32) & 1u;" : "");
            if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = uint(sum);\n", d); }
            sp(&c->body, "    }\n");
        }
    } else if (OPM(0x5cc0000000000000ull, 0xfff0000000000000ull) || OPM(0x4cc0000000000000ull, 0xfff0000000000000ull) ||
               OPM(0x38c0000000000000ull, 0xfef0000000000000ull)) {  // IADD3
        bool wcc3 = bits(w, 47, 1), x3 = bits(w, 48, 1);
        if (wcc3 || x3) {  // carry in/out (64-bit address math)
            c->uses_cc = true;
            if (c->glsl && maxwell_no_int64) {
                sp(&c->body, "    { uint ca, cb, ci; uint sum = uaddCarry(%s%s, %s%s, ca); sum = uaddCarry(sum, %s%s, cb); "
                    "sum = uaddCarry(sum, %s, ci);\n", bits(w, 51, 1) ? "-" : "", R(a),
                    bits(w, 50, 1) ? "-" : "", B(false), bits(w, 49, 1) ? "-" : "", R((int)bits(w, 39, 8)), x3 ? "cc" : "0u");
                if (wcc3) sp(&c->body, "      cc = (ca + cb + ci) & 1u;\n");
            } else {
                sp(&c->body, "    { ulong sum = ulong(%s%s) + ulong(%s%s) + ulong(%s%s)%s;\n", bits(w, 51, 1) ? "-" : "", R(a),
                   bits(w, 50, 1) ? "-" : "", B(false), bits(w, 49, 1) ? "-" : "", R((int)bits(w, 39, 8)), x3 ? " + ulong(cc)" : "");
                if (wcc3) sp(&c->body, "      cc = uint(sum >> 32) & 1u;\n");
            }
            if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = uint(sum);\n", d); }
            sp(&c->body, "    }\n");
        } else if (OPM(0x5cc0000000000000ull, 0xfff0000000000000ull) && bits(w, 31, 8)) {
            // (SavageWindRecomp 7ce70fa, MIT) register form with a shift or half selects: .RS / .LS (bits 37-38) shift
            // the first two operands' sum 16 bits right / left before the third is added; bits 35-36, 33-34, 31-32 pick
            // a / b / c's low or high half (1 low, 2 high). The compiler's division by a constant ends in IADD3.RS:
            // without the shift the quotient was wrong (BOTW's beach shell sprites drawn as huge walls, their #147).
            static const char *const half[4] = {"", " & 0xFFFFu", " >> 16", ""};
            int sh = (int)bits(w, 37, 2);
            char ra[96], rb[96], rc[96];
            snprintf(ra, sizeof ra, "%s(%s%s)", bits(w, 51, 1) ? "-" : "", R(a), half[bits(w, 35, 2)]);  // (half, then negate)
            snprintf(rb, sizeof rb, "%s(%s%s)", bits(w, 50, 1) ? "-" : "", B(false), half[bits(w, 33, 2)]);
            snprintf(rc, sizeof rc, "%s(%s%s)", bits(w, 49, 1) ? "-" : "", R((int)bits(w, 39, 8)), half[bits(w, 31, 2)]);
            sprintf(t, "(((%s + %s)%s) + %s)", ra, rb, sh == 1 ? " >> 16u" : sh == 2 ? " << 16u" : "", rc);
            set_reg(c, d, t);
        } else {
            sprintf(t, "(%s%s + %s%s + %s%s)", bits(w, 51, 1) ? "-" : "", R(a), bits(w, 50, 1) ? "-" : "", B(false),
                    bits(w, 49, 1) ? "-" : "", R((int)bits(w, 39, 8)));
            set_reg(c, d, t);
        }
    } else if (OPM(0x5c18000000000000ull, 0xfff8000000000000ull) || OPM(0x4c18000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3818000000000000ull, 0xfef8000000000000ull)) {  // ISCADD
        sprintf(t, "((%s%s << %du) + %s%s)", bits(w, 49, 1) ? "-" : "", R(a), (int)bits(w, 39, 5), bits(w, 48, 1) ? "-" : "",
                B(false));
        if (bits(w, 47, 1)) {  // .CC: carry out for a following IADD.X (64-bit address math)
            c->uses_cc = true;
            sp(&c->body, "    { uint s = %s%s << %du; uint add_b = %s%s; uint res = s + add_b; cc = (res < s) ? 1u : 0u;\n",
               bits(w, 49, 1) ? "-" : "", R(a), (int)bits(w, 39, 5), bits(w, 48, 1) ? "-" : "", B(false));
            if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = res;\n", d); }
            sp(&c->body, "    }\n");
        } else {
            set_reg(c, d, t);
        }
    } else if (OPM(0x1400000000000000ull, 0xfc00000000000000ull)) {  // ISCADD32I
        sprintf(t, "((%s << %du) + 0x%08xu)", R(a), (int)bits(w, 53, 5), (uint32_t)bits(w, 20, 32));
        set_reg(c, d, t);
    } else if (OPM(0x5b60000000000000ull, 0xfff0000000000000ull) || OPM(0x4b60000000000000ull, 0xfff0000000000000ull) ||
               OPM(0x3660000000000000ull, 0xfef0000000000000ull)) {  // ISETP
        char cmp[512];
        icmp_expr(cmp, (int)bits(w, 49, 3), R(a), B(false), bits(w, 48, 1));
        int p = (int)bits(w, 3, 3), q = (int)bits(w, 0, 3), bo = (int)bits(w, 45, 2);
        const char *pp = P((int)bits(w, 39, 3), bits(w, 42, 1));
        sp(&c->body, "    { bool cmp = %s; bool pp = %s;\n", cmp, pp);
        if (p != PT) { c->pred_used[p] = 1; sp(&c->body, "      p%d = cmp %s pp;\n", p, bool_op(bo)); }
        if (q != PT) { c->pred_used[q] = 1; sp(&c->body, "      p%d = !cmp %s pp;\n", q, bool_op(bo)); }
        sp(&c->body, "    }\n");
    } else if (OPM(0x5b50000000000000ull, 0xfff0000000000000ull) || OPM(0x4b50000000000000ull, 0xfff0000000000000ull) ||
               OPM(0x3650000000000000ull, 0xfef0000000000000ull)) {  // ISET
        char cmp[512];
        icmp_expr(cmp, (int)bits(w, 49, 3), R(a), B(false), bits(w, 48, 1));
        sprintf(t, "((%s) %s %s)", cmp, bool_op((int)bits(w, 45, 2)), P((int)bits(w, 39, 3), bits(w, 42, 1)));
        sprintf(u, bits(w, 44, 1) ? "(%s ? 0x3f800000u : 0u)" : "(%s ? 0xFFFFFFFFu : 0u)", t);
        if (bits(w, 47, 1)) {  // .CC
            c->uses_cc = true;
            sp(&c->body, "    { uint ccv = %s; ccz = ccv == 0u; ccs = int(ccv) < 0; }\n", u);
        }
        set_reg(c, d, u);
    } else if (OPM(0x5c20000000000000ull, 0xfff8000000000000ull) || OPM(0x4c20000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3820000000000000ull, 0xfef8000000000000ull)) {  // IMNMX
        bool sgn = bits(w, 48, 1);
        const char *x = R(a), *y = B(false), *p = P((int)bits(w, 39, 3), bits(w, 42, 1));
        if (sgn) sprintf(t, "uint(%s ? min(int(%s), int(%s)) : max(int(%s), int(%s)))", p, x, y, x, y);
        else sprintf(t, "(%s ? min(%s, %s) : max(%s, %s))", p, x, y, x, y);
        set_reg(c, d, t);
    } else if (OPM(0x5c48000000000000ull, 0xfff8000000000000ull) || OPM(0x4c48000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3848000000000000ull, 0xfef8000000000000ull)) {  // SHL
        const char *bv = B(false);
        if (bits(w, 39, 1)) sprintf(t, "(%s << (%s & 31u))", R(a), bv);
        else sprintf(t, "((%s) >= 32u ? 0u : (%s << (%s)))", bv, R(a), bv);
        set_reg(c, d, t);
    } else if (OPM(0x5c28000000000000ull, 0xfff8000000000000ull) || OPM(0x4c28000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3828000000000000ull, 0xfef8000000000000ull)) {  // SHR
        const char *bv = B(false);
        bool sgn = bits(w, 48, 1);
        if (sgn) sprintf(t, "uint(int(%s) >> min(%s, 31u))", R(a), bv);
        else sprintf(t, "((%s) >= 32u ? 0u : (%s >> (%s)))", bv, R(a), bv);
        set_reg(c, d, t);
    } else if (OPM(0x5c40000000000000ull, 0xfff8000000000000ull) || OPM(0x4c40000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3840000000000000ull, 0xfef8000000000000ull)) {  // LOP
        char x[64], y[256];
        sprintf(x, bits(w, 39, 1) ? "(~%s)" : "%s", R(a));
        sprintf(y, bits(w, 40, 1) ? "(~%s)" : "%s", B(false));
        static const char *const ops[] = {"&", "|", "^", ""};
        int op = (int)bits(w, 41, 2);
        if (op == 3) sprintf(t, "%s", y);
        else sprintf(t, "(%s %s %s)", x, ops[op], y);
        int pd = (int)bits(w, 48, 3);
        if (pd != PT) {
            c->pred_used[pd] = 1;
            int pop = (int)bits(w, 44, 2);
            sp(&c->body, "    { uint res = %s;\n", t);
            if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = res;\n", d); }
            sp(&c->body, "      p%d = %s; }\n", pd, pop == 2 ? "(res == 0u)" : pop == 3 ? "(res != 0u)" : pop == 1 ? "true" : "false");
        } else {
            set_reg(c, d, t);
        }
    } else if (OPM(0x0400000000000000ull, 0xfc00000000000000ull)) {  // LOP32I
        char x[64], y[64];
        sprintf(x, bits(w, 55, 1) ? "(~%s)" : "%s", R(a));
        sprintf(y, bits(w, 56, 1) ? "(~0x%08xu)" : "0x%08xu", (uint32_t)bits(w, 20, 32));
        static const char *const ops[] = {"&", "|", "^", ""};
        int op = (int)bits(w, 53, 2);
        if (op == 3) sprintf(t, "%s", y);
        else sprintf(t, "(%s %s %s)", x, ops[op], y);
        set_reg(c, d, t);
    } else if (OPM(0x5be0000000000000ull, 0xfff8000000000000ull) || OPM(0x3c00000000000000ull, 0xfc00000000000000ull) ||
               OPM(0x0200000000000000ull, 0xfe00000000000000ull)) {  // LOP3
        uint32_t lut;
        const char *bv, *cv;
        char bb[256];
        if ((w >> 56) == 0x5b) { lut = (uint32_t)bits(w, 28, 8); bv = R((int)bits(w, 20, 8)); cv = R((int)bits(w, 39, 8)); }
        else if ((w >> 58) == 0xf) { lut = (uint32_t)bits(w, 48, 8); sprintf(bb, "0x%08xu", (uint32_t)((uint32_t)bits(w, 20, 19) | ((uint32_t)bits(w, 56, 1) << 19) | (bits(w, 56, 1) ? 0xFFF00000u : 0))); bv = bb; cv = R((int)bits(w, 39, 8)); }
        else { lut = (uint32_t)bits(w, 48, 8); bv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, bb); cv = R((int)bits(w, 39, 8)); }
        char e[1024] = "0u";
        // sum of minterms
        int first = 1;
        for (int i = 0; i < 8; i++) {
            if (!(lut & (1u << i))) continue;
            char term[256];
            sprintf(term, "(%s%s & %s%s & %s%s)", (i & 4) ? "" : "~", R(a), (i & 2) ? "" : "~", bv, (i & 1) ? "" : "~", cv);
            if (first) { strcpy(e, term); first = 0; }
            else { strcat(e, " | "); strcat(e, term); }
        }
        sprintf(t, "(%s)", e);
        set_reg(c, d, t);
    } else if (OPM(0x5c00000000000000ull, 0xfff8000000000000ull) || OPM(0x4c00000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3800000000000000ull, 0xfef8000000000000ull)) {  // BFE
        const char *bv = B(false);
        bool sgn = bits(w, 48, 1);
        if (bits(w, 40, 1)) fail(c, "bfe brev");
        sprintf(t, sgn ? "bfe_s(%s, %s)" : "bfe_u(%s, %s)", R(a), bv);
        set_reg(c, d, t);
    } else if (OPM(0x5bf0000000000000ull, 0xfff8000000000000ull) || OPM(0x4bf0000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x36f0000000000000ull, 0xfef8000000000000ull) || OPM(0x53f0000000000000ull, 0xfff8000000000000ull)) {  // BFI
        const char *bv, *cv;
        char cb[256];
        if (OPM(0x53f0000000000000ull, 0xfff8000000000000ull)) {
            bv = R((int)bits(w, 39, 8)); cv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb);
            sprintf(t, "bfi(%s, %s, %s)", R(a), cv, bv);  // insert a into base (cbuf) with b = position/length
            // bfi with cbuf form: B = REG_39 as position/length, C = cbuf as base
            sprintf(t, "bfi(%s, %s, %s)", R(a), bv, cv);
        } else {
            bv = B(false); cv = R((int)bits(w, 39, 8));
            sprintf(t, "bfi(%s, %s, %s)", R(a), bv, cv);
        }
        set_reg(c, d, t);
    } else if (OPM(0x5b00000000000000ull, 0xffc0000000000000ull) || OPM(0x4e00000000000000ull, 0xfe00000000000000ull) ||
               OPM(0x3600000000000000ull, 0xfec0000000000000ull) || OPM(0x5100000000000000ull, 0xff80000000000000ull)) {  // XMAD
        // per Ryujinx's InstXmad* decoders and EmitXmad
        const char *bv, *cv;
        char cb[256], bb[256];
        bool hb, psl, mrg, ext, ha = bits(w, 53, 1);
        int cmode;
        uint64_t top = w >> 56;
        if (top == 0x5b) {  // reg, reg
            bv = R((int)bits(w, 20, 8)); cv = R((int)bits(w, 39, 8));
            hb = bits(w, 35, 1); psl = bits(w, 36, 1); mrg = bits(w, 37, 1); ext = bits(w, 38, 1); cmode = (int)bits(w, 50, 3);
        } else if ((top & 0xfe) == 0x4e) {  // cbuf B
            bv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb); cv = R((int)bits(w, 39, 8));
            hb = bits(w, 52, 1); psl = bits(w, 55, 1); mrg = bits(w, 56, 1); ext = bits(w, 54, 1); cmode = (int)bits(w, 50, 2);
        } else if ((top & 0xfe) == 0x36) {  // imm16 B
            sprintf(bb, "0x%xu", (uint32_t)bits(w, 20, 16)); bv = bb; cv = R((int)bits(w, 39, 8));
            hb = false; psl = bits(w, 36, 1); mrg = bits(w, 37, 1); ext = bits(w, 38, 1); cmode = (int)bits(w, 50, 3);
        } else {  // 0x51: B = reg39, C = cbuf
            bv = R((int)bits(w, 39, 8)); cv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb);
            hb = bits(w, 52, 1); psl = false; mrg = false; ext = bits(w, 54, 1); cmode = (int)bits(w, 50, 2);
        }
        bool sa = bits(w, 48, 1), sb = bits(w, 49, 1), wcc = bits(w, 47, 1);
        if (ext || wcc) c->uses_cc = true;
        sp(&c->body, "    { uint xa = (%s >> %d) & 0xFFFFu; uint xb = (%s >> %d) & 0xFFFFu; uint xbu = %s;\n", R(a), ha ? 16 : 0, bv, hb ? 16 : 0, bv);
        if (sa) sp(&c->body, "      xa = uint(int(short(xa)));\n");
        if (sb) sp(&c->body, "      xb = uint(int(short(xb)));\n");
        sp(&c->body, "      uint prod = xa * xb;%s\n", psl ? " prod <<= 16;" : "");
        switch (cmode) {
        case 1: sp(&c->body, "      uint cc_ = %s & 0xFFFFu;\n", cv); break;                                  // clo
        case 2: sp(&c->body, "      uint cc_ = %s >> 16;\n", cv); break;                                      // chi
        case 3: sp(&c->body, "      uint cc_ = %s - (((xa >> 31) << 16) + ((xb >> 31) << 16));\n", cv); break;  // csfu
        case 4: sp(&c->body, "      uint cc_ = %s + (xbu << 16);\n", cv); break;                              // cbcc
        default: sp(&c->body, "      uint cc_ = %s;\n", cv);                                                  // cfull
        }
        if (ext) sp(&c->body, "      uint res = prod + (cc & 1u);\n");
        else sp(&c->body, "      uint res = prod + cc_;\n");
        if (wcc) sp(&c->body, "      cc = (res < prod) ? 1u : 0u;\n");
        if (mrg) sp(&c->body, "      res = (res & 0xFFFFu) | (xbu << 16);\n");
        if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = res;\n", d); }
        sp(&c->body, "    }\n");
    } else if (OPM(0x5090000000000000ull, 0xfff8000000000000ull)) {  // PSETP
        const char *pa = P((int)bits(w, 12, 3), bits(w, 15, 1)), *pb = P((int)bits(w, 29, 3), bits(w, 32, 1));
        const char *pcc = P((int)bits(w, 39, 3), bits(w, 42, 1));
        int bo1 = (int)bits(w, 24, 2), bo2 = (int)bits(w, 45, 2);
        int p = (int)bits(w, 3, 3), q = (int)bits(w, 0, 3);
        sp(&c->body, "    { bool v = (%s %s %s); bool pp = %s;\n", pa, bool_op(bo1), pb, pcc);
        if (p != PT) { c->pred_used[p] = 1; sp(&c->body, "      p%d = v %s pp;\n", p, bool_op(bo2)); }
        if (q != PT) { c->pred_used[q] = 1; sp(&c->body, "      p%d = !v %s pp;\n", q, bool_op(bo2)); }
        sp(&c->body, "    }\n");
    } else if (OPM(0x5088000000000000ull, 0xfff8000000000000ull)) {  // PSET
        const char *pa = P((int)bits(w, 12, 3), bits(w, 15, 1)), *pb = P((int)bits(w, 29, 3), bits(w, 32, 1));
        sprintf(t, "(((%s %s %s)) %s %s)", pa, bool_op((int)bits(w, 24, 2)), pb, bool_op((int)bits(w, 45, 2)),
                P((int)bits(w, 39, 3), bits(w, 42, 1)));
        sprintf(u, bits(w, 44, 1) ? "(%s ? 0x3f800000u : 0u)" : "(%s ? 0xFFFFFFFFu : 0u)", t);
        set_reg(c, d, u);
    } else if (OPM(0xf0c8000000000000ull, 0xfff8000000000000ull)) {  // S2R
        int sr = (int)bits(w, 20, 8);
        switch (sr) {
        case 0x12: set_reg(c, d, "0xbf800000u"); break;  // y_direction: -1 (lower-left)
        case 0x21: set_reg(c, d, "tid.x"); break;
        case 0x22: set_reg(c, d, "tid.y"); break;
        case 0x23: set_reg(c, d, "tid.z"); break;
        case 0x25: set_reg(c, d, "ctaid.x"); break;
        case 0x26: set_reg(c, d, "ctaid.y"); break;
        case 0x27: set_reg(c, d, "ctaid.z"); break;
        // The lane id and lane masks, as VOTE's ballot sees the warp: where it has lanes (Vulkan fragment and compute
        // shaders), each 32 lanes of the subgroup are one (Adreno's is 64 or 128 wide); elsewhere one lane by itself -
        // lane 0, its own bit (the masks were 0: a leader picked by ballot & EQMASK never counted)
        case 0x00: case 0x38: case 0x39: case 0x3a: case 0x3b: case 0x3c: {
            bool lanes = has_lanes(c);
            static const char *const one[] = {"0u", "1u", "0u", "1u", "0xFFFFFFFEu", "0xFFFFFFFFu"};
            static const char *const many[] = {"(gl_SubgroupInvocationID & 31u)", "(1u << (gl_SubgroupInvocationID & 31u))",
                                               "((1u << (gl_SubgroupInvocationID & 31u)) - 1u)",
                                               "((2u << (gl_SubgroupInvocationID & 31u)) - 1u)",
                                               "~((2u << (gl_SubgroupInvocationID & 31u)) - 1u)",
                                               "~((1u << (gl_SubgroupInvocationID & 31u)) - 1u)"};
            int k = sr == 0 ? 0 : sr - 0x37;
            if (lanes) c->uses_vote = true;
            set_reg(c, d, lanes ? many[k] : one[k]);
            break;
        }
        default: sprintf(t, "0u /* sr %#x */", sr); set_reg(c, d, t);
        }
    } else if (OPM(0x5c30000000000000ull, 0xfff8000000000000ull) || OPM(0x4c30000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3830000000000000ull, 0xfef8000000000000ull)) {  // FLO
        const char *bv = B(false);
        sprintf(t, bits(w, 48, 1) ? "(int(%s) < 0 ? (31u - clz(~%s)) : (31u - clz(%s)))" : "(31u - clz(%s))", bv, bv, bv);
        set_reg(c, d, t);
    } else if (OPM(0x5c08000000000000ull, 0xfff8000000000000ull) || OPM(0x4c08000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3808000000000000ull, 0xfef8000000000000ull)) {  // POPC
        sprintf(t, bits(w, 40, 1) ? "popcount(~%s)" : "popcount(%s)", B(false));
        set_reg(c, d, t);
    } else if (OPM(0x5c38000000000000ull, 0xfff8000000000000ull) || OPM(0x4c38000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3838000000000000ull, 0xfef8000000000000ull)) {  // IMUL
        if (bits(w, 39, 1)) sprintf(t, bits(w, 40, 1) ? "uint(mulhi(int(%s), int(%s)))" : "mulhi(%s, %s)", R(a), B(false));
        else sprintf(t, "(%s * %s)", R(a), B(false));
        set_reg(c, d, t);
    } else if (OPM(0x1f00000000000000ull, 0xff00000000000000ull)) {  // IMUL32I
        sprintf(t, "(%s * 0x%08xu)", R(a), (uint32_t)bits(w, 20, 32));
        set_reg(c, d, t);
    } else if (OPM(0x5ce0000000000000ull, 0xfff8000000000000ull) || OPM(0x4ce0000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x38e0000000000000ull, 0xfef8000000000000ull)) {  // I2I
        int dt = (int)((bits(w, 8, 2)) | (bits(w, 12, 1) << 2)), st = (int)((bits(w, 10, 2)) | (bits(w, 13, 1) << 2));
        int sel = (int)bits(w, 41, 2);
        char src[256];
        const char *bv = B(false);
        int ssz = st & 3;
        bool ssg = st & 4;
        if (ssz == 0) sprintf(src, ssg ? "int(char((%s >> %d) & 0xFFu))" : "int((%s >> %d) & 0xFFu)", bv, sel * 8);
        else if (ssz == 1) sprintf(src, ssg ? "int(short((%s >> %d) & 0xFFFFu))" : "int((%s >> %d) & 0xFFFFu)", bv, sel * 8);
        else sprintf(src, "int(%s)", bv);
        if (bits(w, 49, 1)) { sprintf(u, "abs(%s)", src); strcpy(src, u); }
        if (bits(w, 45, 1)) { sprintf(u, "(-%s)", src); strcpy(src, u); }
        int dsz = dt & 3;
        bool dsg = dt & 4, sat = bits(w, 50, 1);
        if (sat && !ssg) {  // .SAT from an unsigned source: compare unsigned (a U32 value above 0x7FFFFFFF isn't negative)
            static const char *const hi[2][3] = {{"0xFFu", "0xFFFFu", ""}, {"0x7Fu", "0x7FFFu", "0x7FFFFFFFu"}};
            if (dsz < 2 || dsg) sprintf(t, "min(uint(%s), %s)", src, hi[dsg][dsz < 2 ? dsz : 2]);
            else sprintf(t, "uint(%s)", src);
        } else if (dsz == 0) sprintf(t, sat ? (dsg ? "uint(clamp(%s, -128, 127))" : "uint(clamp(%s, 0, 255))") : "(uint(%s) & 0xFFu)", src);
        else if (dsz == 1) sprintf(t, sat ? (dsg ? "uint(clamp(%s, -32768, 32767))" : "uint(clamp(%s, 0, 65535))") : "(uint(%s) & 0xFFFFu)", src);
        else if (sat && !dsg) sprintf(t, "uint(max(%s, 0))", src);  // S32 -> U32 .SAT: negatives become 0
        else sprintf(t, "uint(%s)", src);
        set_reg(c, d, t);
        if (bits(w, 47, 1)) {  // .CC: zero/sign flags of the result
            c->uses_cc = true;
            sp(&c->body, "    { uint ccv = %s; ccz = ccv == 0u; ccs = int(ccv) < 0; }\n", t);
        }
    } else if (OPM(0x5bc0000000000000ull, 0xfff0000000000000ull) || OPM(0x4bc0000000000000ull, 0xfff0000000000000ull) ||
               OPM(0x36c0000000000000ull, 0xfef0000000000000ull) || OPM(0x53c0000000000000ull, 0xfff0000000000000ull)) {  // PRMT
        const char *bv, *cv;
        char cb[256];
        if (OPM(0x53c0000000000000ull, 0xfff0000000000000ull)) { bv = R((int)bits(w, 39, 8)); cv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb); }
        else { bv = B(false); cv = R((int)bits(w, 39, 8)); }
        if (bits(w, 48, 4)) fail(c, "prmt mode");
        sprintf(t, "prmt(%s, %s, %s)", R(a), cv, bv);
        set_reg(c, d, t);
    } else if (OPM(0x5cf8000000000000ull, 0xfff8000000000000ull) || OPM(0x38f8000000000000ull, 0xfef8000000000000ull) ||
               OPM(0x5bf8000000000000ull, 0xfff8000000000000ull) || OPM(0x36f8000000000000ull, 0xfef8000000000000ull)) {  // SHF
        // funnel shift of hi:lo (C:A). .W (bit 50) wraps the shift amount, otherwise it's clamped to the width;
        // bits 37-38: 2 .U64 / 3 .S64 shift the full 64 bits (width 64), else 32. The immediate is 6 bits (20-25:
        // bits 37-38 of the 19-bit B immediate are the width field). .CC / .X / .HI (47-49) aren't modelled.
        bool right = (w >> 56) == 0x5c || (w >> 57) == (0x38 >> 1);
        if (bits(w, 47, 3)) { fail(c, "shf cc/x/hi"); return; }
        char shb[16];
        const char *sh = ((w >> 60) == 3) ? (sprintf(shb, "%uu", (unsigned)bits(w, 20, 6)), shb) : R((int)bits(w, 20, 8));
        const char *hi = R((int)bits(w, 39, 8));
        int width = bits(w, 38, 1) ? 64 : 32;
        bool s64 = bits(w, 37, 2) == 3, wrap = bits(w, 50, 1);
        if (c->glsl && maxwell_no_int64) {  // (the same in 32-bit words: shifts of 0 or of 32 or more taken apart)
            sp(&c->body, wrap ? "    { uint s = %s & %du; uint lo_ = %s, hi_ = %s;\n"
                              : "    { uint s = min(%s, %du); uint lo_ = %s, hi_ = %s;\n",
               sh, wrap ? width - 1 : width, R(a), hi);
            if (right && width == 64)
                sprintf(t, "s >= 64u ? %s : s >= 32u ? %s : s == 0u ? lo_ : (lo_ >> s) | (hi_ << (32u - s))",
                        s64 ? "uint(int(hi_) >> 31)" : "0u", s64 ? "uint(int(hi_) >> (s - 32u))" : "hi_ >> (s - 32u)");
            else if (right) sprintf(t, "s >= 32u ? hi_ : s == 0u ? lo_ : (lo_ >> s) | (hi_ << (32u - s))");
            else if (width == 64)
                sprintf(t, "s >= 64u ? 0u : s >= 32u ? lo_ << (s - 32u) : s == 0u ? hi_ : (hi_ << s) | (lo_ >> (32u - s))");
            else sprintf(t, "s >= 32u ? lo_ : s == 0u ? hi_ : (hi_ << s) | (lo_ >> (32u - s))");
        } else {
            sp(&c->body, wrap ? "    { uint s = %s & %du; ulong v = (ulong(%s) << 32) | ulong(%s);\n"
                              : "    { uint s = min(%s, %du); ulong v = (ulong(%s) << 32) | ulong(%s);\n",
               sh, wrap ? width - 1 : width, hi, R(a));
            if (right && width == 64)
                sprintf(t, "s >= 64u ? %s : uint(%s >> s)", s64 ? "uint(int(v >> 32) >> 31)" : "0u", s64 ? "long(v)" : "v");
            else if (right) sprintf(t, "uint(v >> s)");
            else if (width == 64) sprintf(t, "s >= 64u ? 0u : uint((v << s) >> 32)");
            else sprintf(t, "uint((v << s) >> 32)");
        }
        if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = %s;\n", d, t); }
        sp(&c->body, "    }\n");
    } else if (OPM(0xeed0000000000000ull, 0xfff8000000000000ull) || OPM(0xeed8000000000000ull, 0xfff8000000000000ull)) {  // LDG / STG
        bool store = bits(w, 51, 1);
        bool wide = bits(w, 45, 1);
        int size = (int)bits(w, 48, 3);
        int64_t off = sbits(w, 20, 24);
        gmem_open(c, a, wide, off);
        static const char *const ld_small[] = {"uint(gmem[ga])", "uint(int(char(gmem[ga])))",
                                               "uint(*(device ushort *)(gmem + ga))", "uint(int(*(device short *)(gmem + ga)))"};
        int nw = size == 5 ? 2 : size >= 6 ? 4 : 1;
        if (c->glsl && ((c->stage == STAGE_COMPUTE && !maxwell_gmem_bda_compute) || maxwell_gmem_map_all)) {
            // Compute (Vulkan): the guest heap is host memory across PCIe on a discrete GPU, and a shader storing to
            // it in a loop crawls (the little chain chomps in Madam MeowMeow's house: ~4 ms a dispatch, ~0.07 ms without
            // the heap stores). The dispatch's storage buffers are copied to a device-local buffer (gfast_, address
            // table gmap: exec.c gfast_prepare) and back after it: loads and stores inside them use that copy.
            // Anything outside the table goes to the heap as before.
            c->info->uses_gmem_map = true;
            static const char *const gl_small[] = {
                "(%s >> (uint(ga & 3ul) * 8u)) & 0xFFu", "uint(sx8(%s >> (uint(ga & 3ul) * 8u)))",
                "(%s >> (uint(ga & 2ul) * 8u)) & 0xFFFFu", "uint(sx16(%s >> (uint(ga & 2ul) * 8u)))"};
            sp(&c->body, "      uint fw = ok ? gfind(uint(ga)) : 0xFFFFFFFFu;\n");
            if (!store) {
                if (size < 4) {
                    if (d != RZ) {
                        char fast[160], slow[160];
                        snprintf(fast, sizeof fast, gl_small[size], "gfast_.w[fw]");
                        snprintf(slow, sizeof slow, gl_small[size], GMISS_ON(c->stage) ? "gmiss(ga)" : "gmem_.w[uint(ga >> 2)]");
                        c->reg_used[d] = 1;
                        sp(&c->body, "      r%d = fw != 0xFFFFFFFFu ? %s : ok ? %s : 0u;\n", d, fast, slow);
                    }
                } else {
                    for (int k = 0; k < nw; k++)
                        if (d != RZ && d + k < RZ) {
                            c->reg_used[d + k] = 1;
                            if (GMISS_ON(c->stage))
                                sp(&c->body, "      r%d = fw != 0xFFFFFFFFu ? gfast_.w[fw + %du] : ok ? gmiss(ga) : 0u;\n", d + k, k);
                            else
                                sp(&c->body, "      r%d = fw != 0xFFFFFFFFu ? gfast_.w[fw + %du] : ok ? gmem_.w[uint(ga >> 2) + %du] : 0u;\n",
                                   d + k, k, k);
                        }
                }
            } else {
                c->uses_gmem_store = true;
                c->info->uses_gmem_store = true;
                if (size < 4) {
                    uint32_t m = size < 2 ? 0xFFu : 0xFFFFu;
                    const char *bm = size < 2 ? "3ul" : "2ul";
                    sp(&c->body, "      if (ok) { uint sh = uint(ga & %s) * 8u; uint v = (%s & 0x%xu) << sh;\n", bm, R(d), m);
                    sp(&c->body, "        if (fw != 0xFFFFFFFFu) { atomicAnd(gfast_.w[fw], ~(0x%xu << sh)); atomicOr(gfast_.w[fw], v); }\n", m);
                    sp(&c->body, "        else { atomicAnd(gmem_.w[uint(ga >> 2)], ~(0x%xu << sh)); atomicOr(gmem_.w[uint(ga >> 2)], v); } }\n", m);
                } else {
                    for (int k = 0; k < nw; k++)
                        sp(&c->body, "      if (fw != 0xFFFFFFFFu) gfast_.w[fw + %du] = %s; else if (ok) gmem_.w[uint(ga >> 2) + %du] = %s;\n", k,
                           R(d == RZ ? RZ : d + k), k, R(d == RZ ? RZ : d + k));
                }
            }
        } else if (c->glsl) {  // gmem_.w[]: 32-bit words; sub-word accesses within the containing word
            static const char *const gl_small[] = {
                "(gmem_.w[uint(ga >> 2)] >> (uint(ga & 3ul) * 8u)) & 0xFFu",
                "uint(sx8(gmem_.w[uint(ga >> 2)] >> (uint(ga & 3ul) * 8u)))",
                "(gmem_.w[uint(ga >> 2)] >> (uint(ga & 2ul) * 8u)) & 0xFFFFu",
                "uint(sx16(gmem_.w[uint(ga >> 2)] >> (uint(ga & 2ul) * 8u)))"};
            if (!store) {
                if (size < 4) {
                    if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      if (ok) r%d = %s; else r%d = 0u;\n", d, gl_small[size], d); }
                } else {
                    for (int k = 0; k < nw; k++)
                        if (d != RZ && d + k < RZ) {
                            c->reg_used[d + k] = 1;
                            sp(&c->body, "      if (ok) r%d = gmem_.w[uint(ga >> 2) + %du]; else r%d = 0u;\n", d + k, k, d + k);
                        }
                }
            } else {
                c->uses_gmem_store = true;
                // (and told to the backend, as the compute path and ATOM / RED do: the draw's storage buffers are then
                // GPU-written memory for the sync lag and the vertex cache - TOTK's 1x1 attachment-less draw, which
                // stores the cave's interior ambient coefficients, was a storing draw nobody knew of)
                c->info->uses_gmem_store = true;
                if (size < 4)
                    sp(&c->body, "      if (ok) { uint wi = uint(ga >> 2); uint sh = uint(ga & %s) * 8u; atomicAnd(gmem_.w[wi], ~(0x%xu << sh)); "
                       "atomicOr(gmem_.w[wi], (%s & 0x%xu) << sh); }\n", size < 2 ? "3ul" : "2ul", size < 2 ? 0xFFu : 0xFFFFu, R(d),
                       size < 2 ? 0xFFu : 0xFFFFu);
                else
                    for (int k = 0; k < nw; k++)
                        sp(&c->body, "      if (ok) gmem_.w[uint(ga >> 2) + %du] = %s;\n", k, R(d == RZ ? RZ : d + k));
            }
        } else if (!store) {
            if (size < 4) {
                if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = ok ? %s : 0u;\n", d, ld_small[size]); }
            } else {
                for (int k = 0; k < nw; k++)
                    if (d != RZ && d + k < RZ) { c->reg_used[d + k] = 1; sp(&c->body, "      r%d = ok ? *(device uint *)(gmem + ga + %du) : 0u;\n", d + k, k * 4); }
            }
        } else {
            if (size == 0 || size == 1) sp(&c->body, "      if (ok) gmem[ga] = uchar(%s);\n", R(d));
            else if (size == 2 || size == 3) sp(&c->body, "      if (ok) *(device ushort *)(gmem + ga) = ushort(%s);\n", R(d));
            else
                for (int k = 0; k < nw; k++)
                    sp(&c->body, "      if (ok) *(device uint *)(gmem + ga + %du) = %s;\n", k * 4, R(d == RZ ? RZ : d + k));
        }
        sp(&c->body, "    }\n");
    } else if (emit_half(c, w)) {
    } else if (OPM(0x50f8000000000000ull, 0xfff8000000000000ull)) {  // FSWZADD
        // per quad lane (laneid & 3), 2 bits of the swizzle pick: a+b, b-a, a-b, b
        uint32_t swz = (uint32_t)bits(w, 28, 8);
        if (c->stage != STAGE_FRAGMENT) {
            sprintf(t, "as_type<uint>(%s + %s)", F(R(a)), F(R((int)bits(w, 20, 8))));
        } else {
            c->uses_lane = true;
            sprintf(t, "as_type<uint>(fswzadd(%s, %s, 0x%02xu, lane))", F(R(a)), F(R((int)bits(w, 20, 8))), swz);
        }
        set_reg(c, d, t);
    } else if (OPM(0x5b40000000000000ull, 0xfff0000000000000ull) || OPM(0x4b40000000000000ull, 0xfff0000000000000ull) ||
               OPM(0x3640000000000000ull, 0xfef0000000000000ull) || OPM(0x5340000000000000ull, 0xfff0000000000000ull)) {  // ICMP
        char cmp[512], cb[256], bb[256];
        const char *bv, *cv;
        if (OPM(0x5340000000000000ull, 0xfff0000000000000ull)) {
            bv = R((int)bits(w, 39, 8));
            cv = cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb);
        } else {
            bv = operand_b(c, w, false, bb);
            cv = R((int)bits(w, 39, 8));
        }
        icmp_expr(cmp, (int)bits(w, 49, 3), cv, "0u", bits(w, 48, 1));
        sprintf(t, "(%s ? %s : %s)", cmp, R(a), bv);
        set_reg(c, d, t);
    } else if (OPM(0xef40000000000000ull, 0xfff8000000000000ull) || OPM(0xef50000000000000ull, 0xfff8000000000000ull) ||
               OPM(0xef48000000000000ull, 0xfff8000000000000ull) || OPM(0xef58000000000000ull, 0xfff8000000000000ull)) {  // LDL / STL / LDS / STS
        // thread-private local memory (lmem) or workgroup shared memory (smem), modelled as a word array
        bool shared = bits(w, 51, 1);
        bool store = bits(w, 52, 1);
        int size = (int)bits(w, 48, 3);
        int32_t off = (int32_t)sbits(w, 20, 24);
        int nw = size == 5 ? 2 : size >= 6 ? 4 : 1;
        if (shared) c->uses_shared = true;
        else {
            c->uses_local = true;
            if (a != RZ || off < 0) c->lmem_dynamic = true;
            else if ((uint32_t)off / 4 + (uint32_t)nw > c->lmem_const_words) c->lmem_const_words = (uint32_t)off / 4 + (uint32_t)nw;
        }
        const char *arr = shared ? "smem" : "lmem";
        char wmask[16];  // (local: lmask_, the array's size once every access is known - lmem_words)
        if (shared) sprintf(wmask, "%uu", SMEM_WORDS - 1);
        else strcpy(wmask, "lmask_");
        char addr[128];
        if (a == RZ) sprintf(addr, "%du", off);
        else sprintf(addr, "(%s + %du)", R(a), (uint32_t)off);
        sp(&c->body, "    { uint la = %s;\n", addr);
        if (!store) {
            if (size < 4) {
                static const char *const ext[] = {"(v >> sh) & 0xFFu", "uint(int(char((v >> sh) & 0xFFu)))", "(v >> sh) & 0xFFFFu",
                                                  "uint(int(short((v >> sh) & 0xFFFFu)))"};
                if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      uint v = %s[(la >> 2) & %s]; uint sh = (la & 3u) * 8u; r%d = %s;\n", arr, wmask, d, ext[size]); }
            } else {
                for (int k = 0; k < nw; k++)
                    if (d != RZ && d + k < RZ) { c->reg_used[d + k] = 1; sp(&c->body, "      r%d = %s[((la >> 2) + %du) & %s];\n", d + k, arr, k, wmask); }
            }
        } else {
            if (size < 4) {
                uint32_t m = size < 2 ? 0xFFu : 0xFFFFu;
                sp(&c->body, "      uint sh = (la & 3u) * 8u; uint i = (la >> 2) & %s; %s[i] = (%s[i] & ~(0x%xu << sh)) | ((%s & 0x%xu) << sh);\n",
                   wmask, arr, arr, m, R(d), m);
            } else {
                for (int k = 0; k < nw; k++)
                    sp(&c->body, "      %s[((la >> 2) + %du) & %s] = %s;\n", arr, k, wmask, R(d == RZ ? RZ : d + k));
            }
        }
        sp(&c->body, "    }\n");
    } else if (OPM(0x50d8000000000000ull, 0xfff8000000000000ull)) {  // VOTE
        // VOTE.ALL / ANY / EQ pb, rd, pa: pb whether the lanes' pa agree that way, rd the ballot of pa (TOTK's
        // fragment shaders). The subgroup is the warp here; on a GPU whose subgroup is wider (Adreno: 64 or 128)
        // each 32 lanes are one: the ballot is its own 32 lanes' word (S2R's lane id and masks agree). Vertex shaders
        // and the MSL path: one lane by itself (TOTK's visibility counter: each passing vertex counts itself, the
        // reduction MacNativeGames lowers it to).
        int pa = (int)bits(w, 39, 3), pb = (int)bits(w, 45, 3), mode = (int)bits(w, 48, 2);
        bool lanes = has_lanes(c);
        static const char *const fn[] = {"subgroupAll", "subgroupAny", "subgroupAllEqual", "subgroupAll"};
        if (lanes) c->uses_vote = true;
        sp(&c->body, "    { bool vp_ = %s;\n", P(pa, bits(w, 42, 1)));
        if (d != RZ) {
            c->reg_used[d] = 1;
            sp(&c->body, lanes ? "      r%d = subgroupBallot(vp_)[gl_SubgroupInvocationID >> 5];\n" : "      r%d = vp_ ? 1u : 0u;\n", d);
        }
        if (pb != PT) {
            c->pred_used[pb] = 1;
            if (lanes) sp(&c->body, "      p%d = %s(vp_);\n", pb, fn[mode]);
            else sp(&c->body, "      p%d = %s;\n", pb, mode == 2 ? "true" : "vp_");
        }
        sp(&c->body, "    }\n");
    } else if (OPM(0xebf8000000000000ull, 0xfff8000000000000ull) ||   // RED
               OPM(0xed00000000000000ull, 0xff00000000000000ull)) {  // ATOM
        // RED: an atomic op on global memory, no result (TOTK's fragment shaders: RED.E.MIN / MAX.U32, a min / max
        // over the screen). ATOM: the same, the old value into rd. [ra (ra:ra+1 with .E) + offset]
        bool red = OPM(0xebf8000000000000ull, 0xfff8000000000000ull);
        int src = red ? d : (int)bits(w, 20, 8);
        int size = (int)(red ? bits(w, 20, 3) : bits(w, 49, 3)), op = (int)(red ? bits(w, 23, 3) : bits(w, 52, 4));
        int64_t off = a == RZ ? (int64_t)bits(w, 28, 20) : sbits(w, 28, 20);
        char nv[512];
        if (!c->glsl) {
            fail(c, "%s: GLSL only", red ? "RED" : "ATOM");
        } else if (!atom_new(nv, op, size, "o", "v")) {
            fail(c, "%s op %d size %d", red ? "RED" : "ATOM", op, size);
        } else {
            const char *v = R(src);
            c->uses_gmem_store = true;
            c->info->uses_gmem_store = true;
            gmem_open(c, a, bits(w, 48, 1), off);
            sp(&c->body, "      uint ao_ = 0u;\n");
            if ((c->stage == STAGE_COMPUTE && !maxwell_gmem_bda_compute) || maxwell_gmem_map_all) {  // (the device-local copy first, as LDG / STG)
                c->info->uses_gmem_map = true;
                sp(&c->body, "      uint fw = ok ? gfind(uint(ga)) : 0xFFFFFFFFu;\n      if (fw != 0xFFFFFFFFu) {\n");
                emit_atomic(c, "gfast_.w[fw]", op, size, v, true);
                sp(&c->body, "      } else if (ok) {\n");
            } else {
                sp(&c->body, "      if (ok) {\n");
            }
            emit_atomic(c, "gmem_.w[uint(ga >> 2)]", op, size, v, true);
            sp(&c->body, "      }\n");
            if (!red && d != RZ) {
                c->reg_used[d] = 1;
                sp(&c->body, "      r%d = ao_;\n", d);
            }
            sp(&c->body, "    }\n");
        }
    } else if (OPM(0xec00000000000000ull, 0xff00000000000000ull)) {  // ATOMS
        // an atomic op on workgroup shared memory, the old value into rd: [ra + (offset << 2)]
        int size = (int)bits(w, 28, 2), op = (int)bits(w, 52, 4);
        int32_t off = (int32_t)sbits(w, 30, 22) * 4;
        char nv[512], m[64];
        if (!atom_new(nv, op, size, "o", "v")) {
            fail(c, "ATOMS op %d size %d", op, size);
        } else {
            c->uses_shared = true;
            const char *v = R((int)bits(w, 20, 8));
            if (a == RZ) sp(&c->body, "    { uint ao_ = 0u; uint la = %du;\n", off);
            else sp(&c->body, "    { uint ao_ = 0u; uint la = (%s + %du);\n", R(a), (uint32_t)off);
            sprintf(m, "smem[(la >> 2) & %uu]", SMEM_WORDS - 1);
            emit_atomic(c, m, op, size, v, c->glsl && c->stage == STAGE_COMPUTE);
            if (d != RZ) {
                c->reg_used[d] = 1;
                sp(&c->body, "      r%d = ao_;\n", d);
            }
            sp(&c->body, "    }\n");
        }
    } else if (!c->glsl && is_double_op(w)) {
        fail(c, "double ops: GLSL only");
    } else if (OPM(0x5c70000000000000ull, 0xfff8000000000000ull) || OPM(0x4c70000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3870000000000000ull, 0xfef8000000000000ull)) {  // DADD
        char da[96], db[160];
        const char *x = NA(dreg(c, a, da), bits(w, 48, 1), bits(w, 46, 1)), *y = NA(dsrc_b(c, w, db), bits(w, 45, 1), bits(w, 49, 1));
        sprintf(t, "(%s + %s)", x, y);
        set_dreg(c, d, t);
    } else if (OPM(0x5c80000000000000ull, 0xfff8000000000000ull) || OPM(0x4c80000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3880000000000000ull, 0xfef8000000000000ull)) {  // DMUL (TOTK's vertex shaders: positions in doubles)
        char da[96], db[160];
        sprintf(t, "(%s * %s)", NA(dreg(c, a, da), bits(w, 48, 1), false), dsrc_b(c, w, db));
        set_dreg(c, d, t);
    } else if (OPM(0x5b70000000000000ull, 0xfff0000000000000ull) || OPM(0x5370000000000000ull, 0xfff0000000000000ull) ||
               OPM(0x4b70000000000000ull, 0xfff0000000000000ull) || OPM(0x3670000000000000ull, 0xfef0000000000000ull)) {  // DFMA
        char da[96], db[160], dc[160], cl[128], ch[128];
        const char *bv, *cv;
        if (OPM(0x5370000000000000ull, 0xfff0000000000000ull)) {  // rc: B = pair at 39, C = constant
            bv = dreg(c, (int)bits(w, 39, 8), db);
            cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cl);
            cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4 + 4, NULL, ch);
            sprintf(dc, "d2f(%s, %s)", cl, ch);
            cv = dc;
        } else {
            bv = dsrc_b(c, w, db);
            cv = dreg(c, (int)bits(w, 39, 8), dc);
        }
        sprintf(t, "fma(%s, %s, %s)", dreg(c, a, da), NA(bv, bits(w, 48, 1), false), NA(cv, bits(w, 49, 1), false));
        set_dreg(c, d, t);
    } else if (OPM(0x5c50000000000000ull, 0xfff8000000000000ull) || OPM(0x4c50000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x3850000000000000ull, 0xfef8000000000000ull)) {  // DMNMX (the predicate picks min)
        char da[96], db[160];
        const char *x = NA(dreg(c, a, da), bits(w, 48, 1), bits(w, 46, 1)), *y = NA(dsrc_b(c, w, db), bits(w, 45, 1), bits(w, 49, 1));
        sprintf(t, "(%s ? fmin(%s, %s) : fmax(%s, %s))", P((int)bits(w, 39, 3), bits(w, 42, 1)), x, y, x, y);
        set_dreg(c, d, t);
    } else if (OPM(0x5b80000000000000ull, 0xfff0000000000000ull) || OPM(0x4b80000000000000ull, 0xfff0000000000000ull) ||
               OPM(0x3680000000000000ull, 0xfef0000000000000ull)) {  // DSETP (FSETP's fields)
        char da[96], db[160], cmp[600];
        const char *x = NA(dreg(c, a, da), bits(w, 43, 1), bits(w, 7, 1)), *y = NA(dsrc_b(c, w, db), bits(w, 6, 1), bits(w, 44, 1));
        fcmp_expr(cmp, (int)bits(w, 48, 4), x, y);
        int p = (int)bits(w, 3, 3), q = (int)bits(w, 0, 3), bo = (int)bits(w, 45, 2);
        const char *pc_ = P((int)bits(w, 39, 3), bits(w, 42, 1));
        if (p != PT) { c->pred_used[p] = 1; sp(&c->body, "    { bool cmp = %s; bool pp = %s;\n      p%d = cmp %s pp;\n", cmp, pc_, p, bool_op(bo)); }
        else sp(&c->body, "    { bool cmp = %s; bool pp = %s;\n", cmp, pc_);
        if (q != PT) { c->pred_used[q] = 1; sp(&c->body, "      p%d = !cmp %s pp;\n", q, bool_op(bo)); }
        sp(&c->body, "    }\n");
    } else if (OPM(0x3a00000000000000ull, 0xfe00000000000000ull)) {  // VMNMX
        // VMNMX d = op(min / max(a, b), c): video min / max of a byte, half or word of a and b (formats: 0-3 a byte,
        // 4-5 a half, 6 the word; each signed or not), then with c by op: 0 / 1 merged into its high / low half,
        // 2 / 3 into its byte 0 / 2, 4 added, 5 min, 6 max. TOTK: 3-way min and clamps, all words.
        int fa = (int)bits(w, 36, 3), fb = (int)bits(w, 28, 3), op = (int)bits(w, 51, 3);
        bool sa = bits(w, 48, 1), sb = bits(w, 49, 1), breg = bits(w, 50, 1);
        if (bits(w, 47, 1) || bits(w, 54, 1) || op == 7) {
            fail(c, "VMNMX cc %d sat %d op %d", (int)bits(w, 47, 1), (int)bits(w, 54, 1), op);
        } else {
            char ea[128], eb[128], lhs[512];
            const char *rb = breg ? R((int)bits(w, 20, 8)) : NULL;
            // a byte / half / word of a register, zero- or sign-extended
            #define VOPND(out, r, f, s) do { \
                if ((f) >= 6) sprintf(out, "%s", r); \
                else if ((f) >= 4) sprintf(out, (s) ? "uint(int(%s << %du) >> 16)" : "((%s >> %du) & 0xFFFFu)", r, (s) ? 16 - ((f) - 4) * 16 : ((f) - 4) * 16); \
                else sprintf(out, (s) ? "uint(int(%s << %du) >> 24)" : "((%s >> %du) & 0xFFu)", r, (s) ? 24 - (f) * 8 : (f) * 8); \
            } while (0)
            VOPND(ea, R(a), fa, sa);
            if (breg) VOPND(eb, rb, fb, sb);
            else sprintf(eb, "0x%08xu", sb ? (uint32_t)(int32_t)(int16_t)bits(w, 20, 16) : (uint32_t)bits(w, 20, 16));
            #undef VOPND
            const char *mm = bits(w, 55, 1) ? "max" : "min";
            if (sb) sprintf(lhs, "uint(%s(int(%s), int(%s)))", mm, ea, eb);  // (the first one's sign: b's)
            else sprintf(lhs, "%s(%s, %s)", mm, ea, eb);
            const char *cv = R((int)bits(w, 39, 8));
            switch (op) {
            case 0: sprintf(t, "((%s & 0x0000FFFFu) | (%s << 16))", cv, lhs); break;
            case 1: sprintf(t, "((%s & 0xFFFF0000u) | (%s & 0xFFFFu))", cv, lhs); break;
            case 2: sprintf(t, "((%s & 0xFFFFFF00u) | (%s & 0xFFu))", cv, lhs); break;
            case 3: sprintf(t, "((%s & 0xFF00FFFFu) | ((%s & 0xFFu) << 16))", cv, lhs); break;
            case 4: sprintf(t, "(%s + %s)", lhs, cv); break;
            default:  // (the second one's sign: a's)
                if (sa) sprintf(t, "uint(%s(int(%s), int(%s)))", op == 5 ? "min" : "max", lhs, cv);
                else sprintf(t, "%s(%s, %s)", op == 5 ? "min" : "max", lhs, cv);
            }
            set_reg(c, d, t);
        }
    } else if (OPM(0x5bd0000000000000ull, 0xfff8000000000000ull) || OPM(0x4bd0000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x36d0000000000000ull, 0xfef8000000000000ull) || OPM(0x5bd8000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x1800000000000000ull, 0xfc00000000000000ull)) {  // LEA, LEA.HI
        // LEA d = base + (a << scale); LEA.HI d = base + low word of ((c:a) >> (32 - scale)) - a 64-bit index scaled
        // into an address's high word. .NEG negates a (a:c); .X (carry in) and .CC aren't done.
        bool hi = OPM(0x5bd8000000000000ull, 0xfff8000000000000ull) || OPM(0x1800000000000000ull, 0xfc00000000000000ull);
        bool hcb = OPM(0x1800000000000000ull, 0xfc00000000000000ull);
        int scale = (int)(hcb ? bits(w, 51, 5) : hi ? bits(w, 28, 5) : bits(w, 39, 5));
        bool neg = hcb ? bits(w, 56, 1) : hi ? bits(w, 37, 1) : bits(w, 45, 1);
        bool x = hcb ? bits(w, 57, 1) : hi ? bits(w, 38, 1) : bits(w, 46, 1);
        if (x || bits(w, 47, 1) || bits(w, 48, 3) != PT) {
            fail(c, "LEA x %d cc %d pred %d", (int)x, (int)bits(w, 47, 1), (int)bits(w, 48, 3));
        } else {
            char cb[128];
            const char *base = hcb ? cbuf_ref(c, (int)bits(w, 34, 5), bits(w, 20, 14) * 4, NULL, cb) : B(false);
            if (!hi) {
                sprintf(t, neg ? "(%s + ((0u - %s) << %du))" : "(%s + (%s << %du))", base, R(a), scale);
                set_reg(c, d, t);
            } else {
                const char *lo = R(a), *hw = R((int)bits(w, 39, 8));
                if (neg) sp(&c->body, "    { uint lo_ = 0u - %s; uint hi_ = ~%s + uint(%s == 0u);\n", lo, hw, lo);
                else sp(&c->body, "    { uint lo_ = %s; uint hi_ = %s;\n", lo, hw);
                if (scale == 0) sprintf(t, "hi_");
                else sprintf(t, "((lo_ >> %du) | (hi_ << %du))", 32 - scale, scale);
                if (d != RZ) {
                    c->reg_used[d] = 1;
                    sp(&c->body, "      r%d = %s + %s;\n", d, base, t);
                }
                sp(&c->body, "    }\n");
            }
        }
    } else if (OPM(0xef10000000000000ull, 0xfff8000000000000ull)) {  // SHFL
        int mode = (int)bits(w, 30, 2);
        char bb[32];
        const char *bv = bits(w, 28, 1) ? (sprintf(bb, "%uu", (unsigned)bits(w, 20, 5)), bb) : R((int)bits(w, 20, 8));
        int pd = (int)bits(w, 48, 3);
        if (c->stage == STAGE_VERTEX || (c->glsl && !has_lanes(c))) {
            set_reg(c, d, R(a));  // no SIMD-group functions in vertex functions (or the driver's stage: has_lanes): lane-local value
        } else if (c->glsl) {  // a quad xor (lane mask < 4) is the subgroup xor within the quad
            static const char *const fn[] = {"subgroupShuffle", "subgroupShuffleUp", "subgroupShuffleDown", "subgroupShuffleXor"};
            sprintf(t, "%s(%s, uint(%s))", fn[mode], R(a), bv);
            set_reg(c, d, t);
        } else if (mode == 3) {
            bool quad = bits(w, 28, 1) && bits(w, 20, 5) < 4;
            sprintf(t, quad ? "quad_shuffle_xor(%s, ushort(%s))" : "simd_shuffle_xor(%s, ushort(%s))", R(a), bv);
            set_reg(c, d, t);
        } else {
            static const char *const fn[] = {"simd_shuffle", "simd_shuffle_up", "simd_shuffle_down"};
            sprintf(t, "%s(%s, ushort(%s))", fn[mode], R(a), bv);
            set_reg(c, d, t);
        }
        if (pd != PT) { c->pred_used[pd] = 1; sp(&c->body, "    p%d = true;\n", pd); }
    } else if (OPM(0x38f0000000000000ull, 0xfef8000000000000ull) || OPM(0x5cf0000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x4cf0000000000000ull, 0xfff8000000000000ull)) {  // R2P
        int shift = (int)bits(w, 41, 2) * 8;
        const char *mask = B(false);
        if (bits(w, 40, 1)) {  // .CC: bits 0-3 into the flags Z, S, C, O, as P2R.CC reads them (overflow isn't tracked)
            c->uses_cc = true;  // (#20: a Mali-G57's log, "FS translate failed: r2p cc")
            sp(&c->body, "    { uint rm = %s, rv = %s >> %du;\n", mask, R(a), shift);
            sp(&c->body, "      if ((rm & 1u) != 0u) ccz = (rv & 1u) != 0u;\n");
            sp(&c->body, "      if ((rm & 2u) != 0u) ccs = (rv & 2u) != 0u;\n");
            sp(&c->body, "      if ((rm & 4u) != 0u) cc = (cc & ~1u) | ((rv >> 2) & 1u); }\n");
        } else
        for (int i = 0; i < 7; i++) {
            c->pred_used[i] = 1;
            sp(&c->body, c->glsl ? "    if (((%s >> %du) & 1u) != 0u) p%d = ((%s >> %du) & 1u) != 0u;\n"
                                 : "    if ((%s >> %du) & 1u) p%d = ((%s >> %du) & 1u) != 0u;\n", mask, i, i, R(a), shift + i);
        }
    } else if (OPM(0x38e8000000000000ull, 0xfef8000000000000ull) || OPM(0x5ce8000000000000ull, 0xfff8000000000000ull) ||
               OPM(0x4ce8000000000000ull, 0xfff8000000000000ull)) {  // P2R
        int shift = (int)bits(w, 41, 2) * 8;
        const char *mask = B(false);
        if (bits(w, 40, 1)) {  // .CC: the flags Z, S, C, O as bits 0-3 (overflow isn't tracked: 0)
            c->uses_cc = true;
            sp(&c->body, "    { uint pr = (ccz ? 1u : 0u) | (ccs ? 2u : 0u) | ((cc & 1u) << 2);\n");
            sp(&c->body, "      uint m = (%s & 0xFu) << %du;\n", mask, shift);
            if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = (%s & ~m) | ((pr << %du) & m);\n", d, R(a), shift); }
            sp(&c->body, "    }\n");
            goto p2r_done;
        }
        sp(&c->body, "    { uint pr = 0u;\n");
        for (int i = 0; i < 7; i++) { c->pred_used[i] = 1; sp(&c->body, "      pr |= (p%d ? 1u : 0u) << %du;\n", i, i); }
        sp(&c->body, "      uint m = (%s & 0x7Fu) << %du;\n", mask, shift);
        if (d != RZ) { c->reg_used[d] = 1; sp(&c->body, "      r%d = (%s & ~m) | ((pr << %du) & m);\n", d, R(a), shift); }
        sp(&c->body, "    }\n");
    p2r_done:;
    } else if (OPM(0xe250000000000000ull, 0xfff0000000000020ull)) {  // BRX reg + imm (relative)
        // computed targets can name a scheduling word; execution continues at the next slot (as for BRA)
        sp(&c->body, "    { uint t = %uu + %s + 0x%08xu; if (((t >> 3) & 3u) == 0u) t += 8u; pc = t; continue; }\n", pc + 8, R(a),
           (uint32_t)sbits(w, 20, 24));
    } else if (OPM(0x50a0000000000000ull, 0xfff8000000000000ull)) {  // CSETP (zero/sign flags only)
        int test = (int)bits(w, 8, 5);
        const char *cond = cc_test(test);
        if (!cond) { cond = "false"; fail(c, "csetp test %d", test); }
        c->uses_cc = true;
        int p = (int)bits(w, 3, 3), q = (int)bits(w, 0, 3), bo = (int)bits(w, 45, 2);
        const char *pc_ = P((int)bits(w, 39, 3), bits(w, 42, 1));
        sp(&c->body, "    { bool cmp = %s; bool pp = %s;\n", cond, pc_);
        if (p != PT) { c->pred_used[p] = 1; sp(&c->body, "      p%d = cmp %s pp;\n", p, bool_op(bo)); }
        if (q != PT) { c->pred_used[q] = 1; sp(&c->body, "      p%d = !cmp %s pp;\n", q, bool_op(bo)); }
        sp(&c->body, "    }\n");
    } else if (OPM(0x5098000000000000ull, 0xfff8000000000000ull)) {  // CSET
        fail(c, "cset");
    } else if (OPM(0xf0a8000000000000ull, 0xfff8000000000000ull)) {  // BAR
        if (!c->glsl) sp(&c->body, "    threadgroup_barrier(mem_flags::mem_threadgroup);\n");
        else if (c->stage == STAGE_COMPUTE) sp(&c->body, "    barrier();\n");
        else sp(&c->body, "    /* bar */\n");  // GLSL barrier() is compute / tessellation only
    } else {
        fail(c, "unknown instruction %016llx at %#x", (unsigned long long)w, pc);
    }
    (void)op13;
    if (guarded) sp(&c->body, "  }\n");
}

// ------------------------------------------------------------------ program assembly
static bool is_branch_target_op(uint64_t w) {
    return ((w & 0xfff0000000000020ull) == 0xe240000000000000ull);
}

// ------------------------------------------------------------------ GLSL output
static bool id_start(char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || ch == '_'; }
static bool id_char(char ch) { return id_start(ch) || (ch >= '0' && ch <= '9'); }

// Whether p is "(" + a uint operand + ")": a register (rN), a constant buffer word (cbN[i][j]) or a literal ending in u.
static bool uint_operand(const char *p) {
    if (*p++ != '(') return false;
    const char *q = p;
    if (*q == 'r' && q[1] >= '0' && q[1] <= '9') {
        for (q++; *q >= '0' && *q <= '9'; q++) {}
    } else if (!strncmp(q, "cb", 2) && q[2] >= '0' && q[2] <= '9') {
        for (q += 2; *q >= '0' && *q <= '9'; q++) {}
        for (int k = 0; k < 2; k++) {
            if (*q++ != '[') return false;
            if (*q < '0' || *q > '9') return false;
            while (*q >= '0' && *q <= '9') q++;
            if (*q++ != ']') return false;
        }
    } else if (*q >= '0' && *q <= '9') {
        while (id_char(*q)) q++;
        if (q[-1] != 'u') return false;
    } else {
        return false;
    }
    return *q == ')';
}

// MSL-spelled instruction body -> GLSL (token-aware; comments and numbers are copied as they are).
static void glsl_rewrite(Ctx *c, Str *o, const char *src) {
    static const char *const map[][2] = {
        {"float2", "vec2"}, {"float3", "vec3"}, {"float4", "vec4"}, {"int2", "ivec2"}, {"int3", "ivec3"},
        {"int4", "ivec4"}, {"uint2", "uvec2"}, {"uint3", "uvec3"}, {"uint4", "uvec4"}, {"bool2", "bvec2"},
        {"ulong", "uint64_t"}, {"long", "int64_t"}, {"rsqrt", "inversesqrt"}, {"rint", "roundEven"},
        {"front_facing", "gl_FrontFacing"}, {"point_coord", "gl_PointCoord"}, {"lane", "gl_SubgroupInvocationID"},
        {"vid", "uint(gl_VertexIndex)"}, {"iid", "uint(gl_InstanceIndex)"},
    };
    const char *p = src;
    while (*p) {
        if (p[0] == '/' && p[1] == '*') {
            const char *e = strstr(p + 2, "*/");
            e = e ? e + 2 : p + strlen(p);
            sp(o, "%.*s", (int)(e - p), p);
            p = e;
            continue;
        }
        if (p[0] == '/' && p[1] == '/') {
            const char *e = strchr(p, '\n');
            if (!e) e = p + strlen(p);
            sp(o, "%.*s", (int)(e - p), p);
            p = e;
            continue;
        }
        if (*p >= '0' && *p <= '9') {  // number (0x..u, 1.0f, ...)
            const char *e = p;
            while (id_char(*e) || *e == '.') e++;
            if (maxwell_no_int64 && e - p >= 2 && e[-2] == 'u' && e[-1] == 'l') {
                if (strtoull(p, NULL, 0) > 0xFFFFFFFFull) { fail(c, "64-bit literal in 32-bit shader"); return; }
                sp(o, "%.*su", (int)(e - p - 2), p);
            } else sp(o, "%.*s", (int)(e - p), p);
            p = e;
            continue;
        }
        if (!id_start(*p)) { sp(o, "%c", *p); p++; continue; }
        const char *e = p;
        while (id_char(*e)) e++;
        int n = (int)(e - p);
        char id[64];
        if (n >= (int)sizeof id || (p > src && p[-1] == '.')) {  // member / swizzle
            sp(o, "%.*s", n, p);
            p = e;
            continue;
        }
        memcpy(id, p, n);
        id[n] = 0;
        p = e;
        if (!strcmp(id, "as_type") && *p == '<') {
            const char *gt = strchr(p, '>');
            if (!gt) { fail(c, "glsl: bad as_type"); return; }
            int tn = (int)(gt - p - 1);
            // a register, a constant buffer word or an unsigned literal is a uint: the built-in, not the overloaded
            // helper (a function call per use, which the driver then inlines: thousands in a big shader)
            if (tn == 5 && !strncmp(p + 1, "float", 5) && uint_operand(gt + 1)) sp(o, "uintBitsToFloat");
            else if (tn == 5 && !strncmp(p + 1, "float", 5)) sp(o, "as_f");
            else if (tn == 4 && !strncmp(p + 1, "uint", 4)) sp(o, "as_u");
            else if (tn == 3 && !strncmp(p + 1, "int", 3)) sp(o, "as_i");
            else if (tn == 5 && !strncmp(p + 1, "half2", 5)) sp(o, "unpack_h2");
            else { fail(c, "glsl: as_type<%.*s>", tn, p + 1); return; }
            p = gt + 1;
            continue;
        }
        if ((!strcmp(id, "in") || !strcmp(id, "out")) && *p == '.') {  // stage I/O struct members
            const char *m = p + 1, *me = m;
            while (id_char(*me)) me++;
            char mem[32];
            snprintf(mem, sizeof mem, "%.*s", (int)(me - m), m);
            if (!strcmp(mem, "pos")) sp(o, c->stage == STAGE_FRAGMENT ? "gl_FragCoord" : "gl_Position");
            else if (!strcmp(mem, "psize")) sp(o, "gl_PointSize");
            else sp(o, "%s", mem);  // a<i> (vertex input), v<i> (varying)
            p = me;
            continue;
        }
        if ((!strcmp(id, "char") || !strcmp(id, "short")) && *p == '(') { sp(o, id[0] == 'c' ? "sx8" : "sx16"); continue; }
        if (!strcmp(id, "tid") || !strcmp(id, "ctaid")) {
            sp(o, c->stage != STAGE_COMPUTE ? "uvec3(0u)" : id[0] == 't' ? "gl_LocalInvocationID" : "gl_WorkGroupID");
            continue;
        }
        if (id[0] == 'r' && n > 1 && n < 6) {  // registers beyond r255 (RZ) come from out-of-range encodings
            bool num = true;
            for (int i = 1; i < n; i++) num = num && id[i] >= '0' && id[i] <= '9';
            if (num && atoi(id + 1) > 255) { fail(c, "register %s out of range", id); return; }
        }
        if (c->info->cbwin_mask && id[0] == 'c' && id[1] == 'b') {  // (maxwell_cb_window) cbW[v] -> cbwW(vu), cbr(cbW, -> cbrwW(
            const char *q = p;
            bool r = !strcmp(id, "cbr") && *q == '(' && !strncmp(q + 1, "cb", 2);
            if (r) q += 3;
            else q = id + 2;
            int k = 0, nd = 0;
            for (; *q >= '0' && *q <= '9' && nd < 3; q++, nd++) k = k * 10 + (*q - '0');
            if (nd && k < 32 && (c->info->cbwin_mask >> k & 1u)) {
                if (r && *q == ',') {
                    sp(o, "cbrw%d(", k);
                    for (p = q + 1; *p == ' '; p++) {}
                    continue;
                }
                if (!r && !*q && *p == '[') {
                    const char *v = p + 1, *ve = v;
                    while (*ve >= '0' && *ve <= '9') ve++;
                    if (ve > v && *ve == ']') {
                        sp(o, "cbw%d(%.*su)", k, (int)(ve - v), v);
                        p = ve + 1;
                        continue;
                    }
                }
            }
        }
        const char *rep = id;
        if (maxwell_no_int64 && !strcmp(id, "ulong")) { fail(c, "unlowered 64-bit shader operation"); return; }
        for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
            if (!strcmp(id, map[i][0])) { rep = map[i][1]; break; }
        sp(o, "%s", rep);
    }
}

static const char glsl_int32_helpers[] =
    "uint shfr32(uint lo, uint hi, uint n) { n &= 31u; return n == 0u ? lo : (lo >> n) | (hi << (32u - n)); }\n"
    "uint shfl32(uint lo, uint hi, uint n) { n &= 31u; return n == 0u ? hi : (hi << n) | (lo >> (32u - n)); }\n";

static const char glsl_prelude[] =
    "#extension GL_KHR_shader_subgroup_basic : require\n"
    "#extension GL_KHR_shader_subgroup_shuffle : require\n"
    "#extension GL_KHR_shader_subgroup_shuffle_relative : require\n"
    "#extension GL_EXT_texture_shadow_lod : require\n"
    "#define cbr(cb, off) cb[min((off) >> 4, uint(cb.length() - 1))][((off) >> 2) & 3u]\n"
    "uint as_u(float x) { return floatBitsToUint(x); }\n"
    "uint as_u(uint x) { return x; }\n"
    "uint as_u(int x) { return uint(x); }\n"
    "float as_f(uint x) { return uintBitsToFloat(x); }\n"
    "float as_f(int x) { return intBitsToFloat(x); }\n"
    "float as_f(float x) { return x; }\n"
    "int as_i(uint x) { return int(x); }\n"
    "int as_i(float x) { return floatBitsToInt(x); }\n"
    "int sx8(uint v) { return bitfieldExtract(int(v), 0, 8); }\n"
    "int sx8(int v) { return bitfieldExtract(v, 0, 8); }\n"
    "int sx16(uint v) { return bitfieldExtract(int(v), 0, 16); }\n"
    "int sx16(int v) { return bitfieldExtract(v, 0, 16); }\n"
    // MSL semantics: saturate(NaN) = 0, fmin/fmax return the non-NaN operand
    "float saturate(float x) { return isnan(x) ? 0.0f : clamp(x, 0.0f, 1.0f); }\n"
    "vec2 saturate(vec2 x) { return vec2(saturate(x.x), saturate(x.y)); }\n"
    "float fmin(float a, float b) { return isnan(a) ? b : (isnan(b) ? a : min(a, b)); }\n"
    "float fmax(float a, float b) { return isnan(a) ? b : (isnan(b) ? a : max(a, b)); }\n"
    "uint clz(uint v) { return v == 0u ? 32u : uint(31 - findMSB(v)); }\n"
    "uint popcount(uint v) { return uint(bitCount(v)); }\n"
    "uint mulhi(uint a, uint b) { uint hi, lo; umulExtended(a, b, hi, lo); return hi; }\n"
    "int mulhi(int a, int b) { int hi, lo; imulExtended(a, b, hi, lo); return hi; }\n"
    "uint bfe_u(uint v, uint ctl) { uint pos = ctl & 0xFFu, len = (ctl >> 8) & 0xFFu; if (len == 0u) return 0u; if (pos >= 32u) return 0u; return bitfieldExtract(v, int(pos), int(min(len, 32u - pos))); }\n"
    "uint bfe_s(uint v, uint ctl) { uint pos = ctl & 0xFFu, len = (ctl >> 8) & 0xFFu; if (len == 0u) return 0u; if (pos >= 32u) return (int(v) < 0) ? 0xFFFFFFFFu : 0u; return uint(bitfieldExtract(int(v), int(pos), int(min(len, 32u - pos)))); }\n"
    "uint bfi(uint ins, uint ctl, uint base) { uint pos = ctl & 0xFFu, len = (ctl >> 8) & 0xFFu; if (len == 0u || pos >= 32u) return base; return bitfieldInsert(base, ins, int(pos), int(min(len, 32u - pos))); }\n"
    "float fswzadd(float a, float b, uint swz, uint lane) { uint m = (swz >> ((lane & 3u) * 2u)) & 3u; float ma = m == 1u ? -1.0f : (m == 3u ? 0.0f : 1.0f); float mb = m == 2u ? -1.0f : 1.0f; return a * ma + b * mb; }\n"
    "uvec2 rsc(uvec2 c, vec4 s) { return (s.x == 1.0f && s.y == 1.0f) ? c : uvec2(floor((vec2(c) + 0.5f) * s.xy)); }\n"
    // half -> float by bits, not unpackHalf2x16: NVIDIA's driver recognises unpacked halves and runs some of the
    // fp32 math after them in native fp16, differently per shader, so a depth pre-pass and its colour pass (EQUAL
    // test) placed wind-animated foliage apart: black slashes / flicker (tools: notes/PLAN.md 2026-10-08)
    "float h2f(uint h) { uint s = (h & 0x8000u) << 16, e = (h >> 10) & 0x1Fu, m = h & 0x3FFu;"
    " if (e == 0u) { float d = float(m) * 5.9604644775390625e-8; return s != 0u ? -d : d; }"
    " if (e == 31u) return uintBitsToFloat(s | 0x7F800000u | (m << 13));"
    " return uintBitsToFloat(s | ((e + 112u) << 23) | (m << 13)); }\n"
    "vec2 unpack_h2(uint v) { return vec2(h2f(v & 0xFFFFu), h2f(v >> 16)); }\n"
    "vec2 hx(uint v, uint swz) { if (swz == 1u) return vec2(uintBitsToFloat(v)); vec2 h = unpack_h2(v); return swz == 2u ? h.xx : (swz == 3u ? h.yy : h); }\n"
    "uint hpack(vec2 r, uint merge, uint old) { if (merge == 1u) return floatBitsToUint(r.x); uint lo = packHalf2x16(vec2(r.x, 0.0f)), hi = packHalf2x16(vec2(r.y, 0.0f)); if (merge == 2u) return (old & 0xFFFF0000u) | lo; if (merge == 3u) return (old & 0xFFFFu) | (hi << 16); return lo | (hi << 16); }\n"
    // doubles (DADD / DMUL / DFMA / ... and F64 conversions) in fp32: a register pair's bits to a float and back.
    // Mobile GPUs have no shaderFloat64 (Adreno: none); the results keep fp32's 24-bit mantissa.
    "float d2f(uint lo, uint hi) { uint s = hi & 0x80000000u; int e = int((hi >> 20) & 0x7FFu);"
    " if (e == 0x7FF) return uintBitsToFloat(s | 0x7F800000u | ((((hi & 0xFFFFFu) | lo) != 0u) ? 0x400000u : 0u));"
    " int fe = e - 896; if (fe >= 255) return uintBitsToFloat(s | 0x7F800000u); if (fe <= 0) return uintBitsToFloat(s);"
    " return uintBitsToFloat(s | (uint(fe) << 23) | ((hi & 0xFFFFFu) << 3) | (lo >> 29)); }\n"
    "uvec2 f2d(float f) { uint b = floatBitsToUint(f), s = b & 0x80000000u, e = (b >> 23) & 0xFFu, m = b & 0x7FFFFFu;"
    " if (e == 0u) return uvec2(0u, s); if (e == 255u) return uvec2(0u, s | 0x7FF00000u | (m >> 3) | (m != 0u ? 0x80000u : 0u));"
    " return uvec2(m << 29, s | ((e + 896u) << 20) | (m >> 3)); }\n"
    "uint prmt(uint a, uint b, uint sel) { uint r = 0u; for (uint i = 0u; i < 4u; i++) { uint s = (sel >> (i * 4u)) & 7u; uint bt = s < 4u ? (a >> (s * 8u)) & 0xFFu : (b >> ((s - 4u) * 8u)) & 0xFFu; r |= bt << (i * 8u); } return r; }\n";

// The prelude, a line each: directives (kept) and helpers by name (kept when called).
enum { PRELUDE_MAX = 64 };
typedef struct {
    const char *line[PRELUDE_MAX];
    size_t len[PRELUDE_MAX];
    char name[PRELUDE_MAX][24];  // "" for directives
    bool keep[PRELUDE_MAX];
    int n;
} Prelude;

// Marks the helpers text calls: identifiers followed by '(' that name one (every overload of that name). A name a
// #define of the shader maps elsewhere (h2f -> h2fn, fmin -> min) still counts as a call: kept, unused - harmless.
static void prelude_mark_calls(Prelude *pr, const char *text, const char *end) {
    for (const char *t = text; t < end;) {
        if (!id_start(*t) || (t > text && id_char(t[-1]))) { t++; continue; }
        const char *u = t;
        while (u < end && id_char(*u)) u++;
        if (u < end && *u == '(')
            for (int i = 0; i < pr->n; i++)
                if (!pr->keep[i] && pr->name[i][0] && (size_t)(u - t) == strlen(pr->name[i]) && !memcmp(t, pr->name[i], u - t))
                    for (int j = i; j < pr->n; j++) if (!strcmp(pr->name[j], pr->name[i])) pr->keep[j] = true;
        t = u;
    }
}

// The shader's GLSL with only the prelude's directives and the helpers the rest calls, directly or through another
// helper or a directive: glslang parses every function it is given, ~2 ms a shader for all of them (a quarter of an
// average shader's GLSL -> SPIR-V time; SavageWindRecomp's measure). src holds glsl_prelude once, as written.
static char *glsl_with_prelude(char *src) {
    char *at = strstr(src, glsl_prelude);
    if (!at) return src;
    const char *rest = at + strlen(glsl_prelude);
    Prelude pr = {0};
    for (const char *p = glsl_prelude; *p && pr.n < PRELUDE_MAX; pr.n++) {
        int i = pr.n;
        const char *e = strchr(p, '\n');
        pr.line[i] = p;
        pr.len[i] = e ? (size_t)(e - p + 1) : strlen(p);
        p += pr.len[i];
        const char *par = pr.line[i][0] == '#' ? NULL : memchr(pr.line[i], '(', pr.len[i]);
        if (!par) { pr.keep[i] = true; continue; }  // (directives, and the #define everything uses)
        const char *q = par;
        while (q > pr.line[i] && id_char(q[-1])) q--;
        snprintf(pr.name[i], sizeof pr.name[i], "%.*s", (int)(par - q), q);
    }
    if (pr.n >= PRELUDE_MAX) return src;  // (a prelude grown past the table: all of it, as before)
    prelude_mark_calls(&pr, rest, rest + strlen(rest));
    for (bool more = true; more;) {  // helpers (and directives) that call helpers
        bool before[PRELUDE_MAX];
        memcpy(before, pr.keep, sizeof before);
        for (int i = 0; i < pr.n; i++)
            if (pr.keep[i]) prelude_mark_calls(&pr, pr.line[i], pr.line[i] + pr.len[i]);
        more = memcmp(before, pr.keep, sizeof before) != 0;
    }
    Str s = {0};
    sp(&s, "%.*s", (int)(at - src), src);
    for (int i = 0; i < pr.n; i++) if (pr.keep[i]) sp(&s, "%.*s", (int)pr.len[i], pr.line[i]);
    sp(&s, "%s", rest);
    free(src);
    return s.buf;
}

static const char *glsl_sampler_type(const ShaderTexture *t) {
    static const char *const names[][2] = {
        {"sampler1D", "sampler1DShadow"}, {"sampler2D", "sampler2DShadow"}, {"sampler3D", "sampler3D"},
        {"samplerCube", "samplerCubeShadow"}, {"sampler2DArray", "sampler2DArrayShadow"},
        {"samplerCubeArray", "samplerCubeArrayShadow"}, {"sampler1DArray", "sampler1DArrayShadow"}};
    int ty = t->type <= TEXTYPE_1D_ARRAY ? t->type : TEXTYPE_2D;
    return names[ty][t->shadow ? 1 : 0];
}

// Declarations + entry point around the (rewritten) body; mirrors the MSL assembly in maxwell_translate.
// (maxwell_static_stacks) Follows every path from the entry with the SSY / PBK / PCNT stacks' contents, as the state
// machine runs them per invocation: a SYNC / BRK goes to the target it pops, a CONT to its top (kept), and their
// guarded forms may also fall through with the stack as it was. flow_to[i]: the target of the SYNC / BRK / CONT at i.
// False (keep the stacks) when an instruction is reached with two different stacks, a stack under- or overflows, or
// the program has a jump table or call / return.
// (maxwell_brx_window) A BRX whose register was just loaded from cbuf 1 - the compiler's constants, stored after the
// shader code (blob + max_size) - jumps through a table in it: every target is pc + 8 + imm + one of its words. All
// its words that land on an instruction after the BRX become labels (a superset of the table's), and the list goes to
// resolve_stacks / structure(). Without it every instruction is a label (the light list's compute shader: 354 blocks).
static bool brx_table(Ctx *c, const uint64_t *code, size_t i, size_t end, const uint32_t *cb1, size_t cb_bytes, uint8_t *label) {
    if (!cb1 || cb_bytes < sizeof *cb1 || c->nbrx == 4) return false;
    uint64_t w = code[i];
    int ra = (int)bits(w, 8, 8);
    if (ra == RZ) return false;
    bool from_cb1 = false;
    for (size_t k = i; k-- > 0;) {  // the nearest earlier write of ra, in straight code
        if (k % 4 == 0) continue;
        uint64_t wk = code[k];
        uint32_t top = (uint32_t)(wk >> 52);
        if ((top >= 0xe20 && top <= 0xe3f) || (wk & 0xfff8000000000000ull) == 0xf0f8000000000000ull) break;
        if ((int)bits(wk, 0, 8) != ra) continue;
        from_cb1 = (wk & 0xfff8000000000000ull) == 0xef90000000000000ull && bits(wk, 36, 5) == 1;
        break;
    }
    if (!from_cb1) return false;
    int64_t imm = sbits(w, 20, 24);
    int n = 0;
    uint32_t *t = c->brx[c->nbrx].t;
    size_t words = cb_bytes / sizeof *cb1;
    if (words > 1024) words = 1024;
    for (size_t j = 0; j < words; j++) {
        uint32_t tt = (uint32_t)((int64_t)i * 8 + 8 + (int64_t)cb1[j] + imm);
        if (((tt >> 3) & 3u) == 0u) tt += 8u;
        if (tt & 7u || tt <= i * 8 || tt / 8 >= end) continue;
        bool dup = false;
        for (int q = 0; q < n && !dup; q++) dup = t[q] == tt;
        if (dup) continue;
        if (n == 256) return false;
        int q = n++;
        while (q > 0 && t[q - 1] > tt) { t[q] = t[q - 1]; q--; }  // (ascending)
        t[q] = tt;
    }
    if (!n) return false;
    c->brx[c->nbrx].at = (uint32_t)i, c->brx[c->nbrx].n = n;
    c->nbrx++;
    for (int q = 0; q < n; q++) label[t[q] / 8] = 1;
    return true;
}

static int brx_of(const Ctx *c, size_t i) {
    for (int b = 0; b < c->nbrx; b++) if (c->brx[b].at == i) return b;
    return -1;
}

typedef struct { uint8_t n[3], seen; uint32_t v[3][16]; } FlowSt;
static bool resolve_stacks(const Ctx *c, const uint64_t *code, size_t end, int32_t *flow_to) {
    FlowSt *st = calloc(end, sizeof *st);
    uint32_t *work = malloc(end * 2 * sizeof *work + 16);
    size_t nwork = 0;
    bool ok = true;
    for (size_t i = 0; i < end; i++) flow_to[i] = -1;
#define FLOW_NEXT(i) ((i) + 1 + (((i) + 1) % 4 == 0))
#define FLOW_GO(j, S) do { size_t j_ = (j); if (j_ >= end) break; \
        if (!st[j_].seen) { st[j_] = (S); st[j_].seen = 1; work[nwork++] = (uint32_t)j_; } \
        else if (memcmp(st[j_].n, (S).n, 3) || memcmp(st[j_].v, (S).v, sizeof (S).v)) ok = false; } while (0)
    if (end > 1) { FlowSt e = {{0}}; FLOW_GO(1, e); }
    while (nwork && ok) {
        size_t i = work[--nwork];
        FlowSt S = st[i];
        uint64_t w = code[i];
        uint32_t pc = (uint32_t)(i * 8);
        uint32_t top = (uint32_t)(w >> 52);
        int pr = (int)bits(w, 16, 3);
        bool prn = bits(w, 19, 1);
        bool push = (w & 0xfff0000000000020ull) == 0xe290000000000000ull || (w & 0xfff0000000000020ull) == 0xe2a0000000000000ull ||
                    (w & 0xfff0000000000020ull) == 0xe2b0000000000000ull;
        if (push || (w & 0xfff0000000000000ull) == 0xe270000000000000ull) pr = PT, prn = false;  // (as emit_insn)
        if (pr == PT && prn) { FLOW_GO(FLOW_NEXT(i), S); continue; }  // (never executes)
        bool cond = !(pr == PT && !prn) || ((w & 0xfff0000000000020ull) == 0xe240000000000000ull && bits(w, 0, 5) != 15);
        int64_t t = norm_target((int64_t)pc + 8 + sbits(w, 20, 24));
        if ((w & 0xfff0000000000020ull) == 0xe240000000000000ull) {  // BRA
            if (t >= 0) FLOW_GO((size_t)t / 8, S);
            if (cond) FLOW_GO(FLOW_NEXT(i), S);
        } else if (push) {  // SSY / PBK / PCNT
            int k = top == 0xe29 ? 0 : top == 0xe2a ? 1 : 2;
            if (S.n[k] == 16 || t < 0) { ok = false; break; }
            S.v[k][S.n[k]++] = (uint32_t)t;
            FLOW_GO(FLOW_NEXT(i), S);
        } else if ((w & 0xfff8000000000000ull) == 0xf0f8000000000000ull || top == 0xe34 || top == 0xe35) {  // SYNC BRK CONT
            int k = top == 0xe34 ? 1 : top == 0xe35 ? 2 : 0;
            if (!S.n[k]) { ok = false; break; }
            uint32_t to = S.v[k][S.n[k] - 1];
            flow_to[i] = (int32_t)to;
            if (cond) FLOW_GO(FLOW_NEXT(i), S);
            if (k != 2) S.v[k][--S.n[k]] = 0;  // (cleared: states are compared whole)
            FLOW_GO(to / 8, S);
        } else if (top == 0xe30) {  // EXIT
            if (cond) FLOW_GO(FLOW_NEXT(i), S);
        } else if (top == 0xe25 && brx_of(c, i) >= 0) {  // BRX through a table: each target, with this stack
            int b = brx_of(c, i);
            for (int q = 0; q < c->brx[b].n; q++) FLOW_GO(c->brx[b].t[q] / 8, S);
            if (cond) FLOW_GO(FLOW_NEXT(i), S);
        } else if (top >= 0xe20 && top <= 0xe3f && top != 0xe33) {  // BRX, CAL, RET, PRET, ... (KIL: 0xe33)
            ok = false;
        } else {
            FLOW_GO(FLOW_NEXT(i), S);
        }
    }
#undef FLOW_GO
#undef FLOW_NEXT
    free(work);
    free(st);
    return ok;
}

// (maxwell_structured) The state machine's blocks as if / else / for, once the stacks are resolved: the compiler of a
// mobile GPU keeps every value live across a `for (guard) switch (pc)` (the overworld's lit pass: 24 registers and 8
// waves, structured: 16 and 12). Program order is the structure the shader compiler emitted: a conditional forward
// branch over code is an if (with an else when the skipped part ends by jumping over what follows), a backward
// branch closes a loop, and jumps to a loop's header or exit are continue / break. Anything else (a jump out of
// nested ifs, out of two loops, into the middle of a region) fails, and the shader keeps the state machine.
unsigned maxwell_loop_guard;  // (exec.c trans_cfg_get: the most turns of a structured loop, 0 no limit)
static __thread int g_sfail_line;  // (LARECOMP_SAVE_MSL) the first check that kept the state machine: a comment in the source
#define SFAIL(x) ((x)->fail = true, g_sfail_line = g_sfail_line ? g_sfail_line : __LINE__)
#define SFAIL_OK(ok) ((ok) = false, g_sfail_line = g_sfail_line ? g_sfail_line : __LINE__)
typedef struct { uint32_t s, e; int term, tgt, brx; bool code; char cond[40]; } SBlk;  // term: 0 none, 1 jump, 2 exit, 3 BRX
typedef struct {
    const Ctx *c;
    const char *src;
    const uint32_t *us, *ue;
    const uint64_t *w;
    uint8_t *skip;  // per instruction: no code of its own here (flow, SSY / PBK / PCNT)
    SBlk *b;
    int nb, *latch, nloops, loops[32][2];
    int nsw, sw_loops[16];  // open GLSL switches (st_switch), each with the loop count when it opened
    uint8_t *consumed;
    Str out;
    bool fail, exit_used;
    // Skips: a forward jump past the region it sits in (or over code inside it) sets sk<id>; the code after it is
    // guarded by `if (!sk<id>)` at each level up to the target block, where the flag drops again.
    int nsk, sk_t[16], sk_id[16], sk_depth[16], nskv;  // pending: target block, flag, depth it was made at; flags made
    int ngd, gd_id[64];                                  // open guards (innermost last), each a flag
} SCtx;

static int st_thread(SCtx *x, int b) {  // through blocks that are only an unconditional jump
    for (int n = 0; b >= 0 && b < x->nb && n < x->nb; n++) {
        SBlk *k = &x->b[b];
        if (k->code || k->term != 1 || strcmp(k->cond, "true")) break;
        b = k->tgt;
    }
    return b;
}

// The statement for a jump to block t (-1: EXIT) inside the current loops, or NULL when t is no loop target.
static const char *st_jump(SCtx *x, int t) {
    if (t < 0) {
        x->exit_used = true;
        return x->nloops || x->nsw ? "exit_now = true; break;" : "break;";
    }
    for (int l = x->nloops - 1; l >= 0; l--) {
        int h = x->loops[l][0], e = x->loops[l][1];
        bool cont = t == h, brk = t == e || st_thread(x, t) == st_thread(x, e);
        if (!cont && !brk) continue;
        if (l != x->nloops - 1) { SFAIL(x); return NULL; }  // (out of two loops)
        if (brk && x->nsw && x->sw_loops[x->nsw - 1] > l) { SFAIL(x); return NULL; }  // (break: the switch's)
        return cont ? "continue;" : "break;";
    }
    return NULL;
}

static void st_code(SCtx *x, int k) {
    for (uint32_t i = x->b[k].s; i < x->b[k].e; i++)
        if (i % 4 && !x->skip[i]) sp(&x->out, "%.*s", (int)(x->ue[i] - x->us[i]), x->src + x->us[i]);
}

static int st_switch(SCtx *x, int k, int end, int depth);

static void st_range_alt(SCtx *x, int a, int end, int opened, int depth, int alt);
static void st_range(SCtx *x, int a, int end, int opened, int depth) { st_range_alt(x, a, end, opened, depth, -1); }
static void st_range_body(SCtx *x, int a, int end, int opened, int depth, int alt, int g0);
static void st_range_alt(SCtx *x, int a, int end, int opened, int depth, int alt) {
    int g0 = x->ngd;
    st_range_body(x, a, end, opened, depth, alt, g0);
    for (; x->ngd > g0; x->ngd--) sp(&x->out, "  }\n");  // (this level's guards end with its region)
}
// A construct over blocks (k, e) - a loop, an if / else - can't hold a pending skip's target: a jump into it.
static bool st_skip_inside(const SCtx *x, int k, int e) {
    for (int i = 0; i < x->nsk; i++)
        if (x->sk_t[i] > k && x->sk_t[i] < e) return true;
    return false;
}
// Block k reached: skips that end here drop their flag (after closing this level's guards down to theirs), and the
// pending ones made at this depth or deeper get a guard here.
static void st_skip_at(SCtx *x, int k, int depth, int g0) {
    for (int i = 0; i < x->nsk;) {
        if (x->sk_t[i] != k) { i++; continue; }
        int id = x->sk_id[i];
        for (int g = g0; g < x->ngd; g++)
            if (x->gd_id[g] == id) {
                for (; x->ngd > g; x->ngd--) sp(&x->out, "  }\n");
                break;
            }
        sp(&x->out, "  sk%d = false;\n", id);
        x->nsk--;
        for (int j = i; j < x->nsk; j++) x->sk_t[j] = x->sk_t[j + 1], x->sk_id[j] = x->sk_id[j + 1], x->sk_depth[j] = x->sk_depth[j + 1];
    }
    for (int i = 0; i < x->nsk; i++) {
        if (x->sk_depth[i] < depth || x->sk_t[i] <= k) continue;
        bool open = false;
        for (int g = g0; g < x->ngd && !open; g++) open = x->gd_id[g] == x->sk_id[i];
        if (open) continue;
        if (x->ngd == 64) { SFAIL(x); return; }
        x->gd_id[x->ngd++] = x->sk_id[i];
        sp(&x->out, "  if (!sk%d) {\n", x->sk_id[i]);
    }
}
static void st_range_body(SCtx *x, int a, int end, int opened, int depth, int alt, int g0) {
    if (depth > 64) { SFAIL(x); return; }
    for (int k = a; k < end && !x->fail;) {
        if (x->nsk) { st_skip_at(x, k, depth, g0); if (x->fail) return; }
        if (x->latch[k] >= 0 && k != opened) {  // a loop: [k, its last back edge]
            int le = x->latch[k] + 1;
            if (le > end || x->nloops == 32 || st_skip_inside(x, k, le)) { SFAIL(x); return; }
            // (the state machine's loop stops after 100000 turns; a structured one had no end: a loop over bytes the
            // shader isn't meant to see - copy mode's stale or missing ones - never finished, and the GPU with it)
            if (maxwell_loop_guard) sp(&x->out, "  for (; lg_ < %uu; lg_++) {\n", maxwell_loop_guard);  // (one count for all of them)
            else sp(&x->out, "  for (;;) {\n");
            x->loops[x->nloops][0] = k, x->loops[x->nloops][1] = le, x->nloops++;
            st_range(x, k, le, k, depth + 1);
            x->nloops--;
            sp(&x->out, "  break;\n  }\n");
            if (x->exit_used) sp(&x->out, "  if (exit_now) break;\n");
            k = le;
            continue;
        }
        SBlk *b = &x->b[k];
        st_code(x, k);
        if (!b->term || x->consumed[k]) { k++; continue; }
        if (b->term == 3) {
            if (x->nsk) { SFAIL(x); return; }
            k = st_switch(x, k, end, depth);
            if (k < 0 || x->fail) return;
            continue;
        }
        bool always = !strcmp(b->cond, "true");
        const char *j = st_jump(x, b->term == 2 ? -1 : b->tgt);
        if (x->fail) return;
        if (j) {
            if (always) sp(&x->out, "  %s\n", j);
            else sp(&x->out, "  if (%s) { %s }\n", b->cond, j);
            k++;
            continue;
        }
        int t = b->tgt;
        if (t == end || (alt >= 0 && t == alt)) {  // the rest of the region, when not taken
            if (always) {
                if (k + 1 < end) SFAIL(x);
                return;
            }
            if (st_skip_inside(x, k, end)) { SFAIL(x); return; }
            sp(&x->out, "  if (!(%s)) {\n", b->cond);
            st_range(x, k + 1, end, -1, depth + 1);
            sp(&x->out, "  }\n");
            return;
        }
        if (t > k && (t > end || always) && !x->nsw && x->nsk < 16 && maxwell_struct_skips &&
            (!x->nloops || t < x->loops[x->nloops - 1][1])) {  // past the region (or over code in it): a skip
            int id = x->nskv++;
            if (always) sp(&x->out, "  sk%d = true;\n", id);
            else sp(&x->out, "  if (%s) sk%d = true;\n", b->cond, id);
            x->sk_t[x->nsk] = t, x->sk_id[x->nsk] = id, x->sk_depth[x->nsk] = depth, x->nsk++;
            k++;
            continue;
        }
        if (t <= k || t > end || always) { SFAIL(x); return; }
        SBlk *last = &x->b[t - 1];
        int J = last->tgt;
        bool els = t - 1 > k && last->term == 1 && !strcmp(last->cond, "true") && J > t && J <= end && !x->consumed[t - 1];
        if (els) {
            int nl = x->nloops;  // (J must be no loop target: those stay jumps)
            bool ex = x->exit_used;
            const char *jj = st_jump(x, J);
            x->exit_used = ex;
            if (x->fail || jj) { x->fail = false; els = false; }
            x->nloops = nl;
        }
        if (!els && alt >= 0 && t - 1 > k && last->term == 1 && !strcmp(last->cond, "true") && J == alt && !x->consumed[t - 1]) {
            if (st_skip_inside(x, k, end)) { SFAIL(x); return; }
            x->consumed[t - 1] = 1;
            sp(&x->out, "  if (!(%s)) {\n", b->cond);
            st_range_alt(x, k + 1, t, -1, depth + 1, alt);
            sp(&x->out, "  } else {\n");
            st_range_alt(x, t, end, -1, depth + 1, alt);
            sp(&x->out, "  }\n");
            return;
        }
        if (st_skip_inside(x, k, els ? J : t)) { SFAIL(x); return; }
        sp(&x->out, "  if (!(%s)) {\n", b->cond);
        if (els) {
            x->consumed[t - 1] = 1;
            st_range_alt(x, k + 1, t, -1, depth + 1, J);
            sp(&x->out, "  } else {\n");
            st_range(x, t, J, -1, depth + 1);
            sp(&x->out, "  }\n");
            k = J;
        } else {
            st_range(x, k + 1, t, -1, depth + 1);
            sp(&x->out, "  }\n");
            k = t;
        }
    }
}

// A BRX through a table (block k): `bt` is its computed target, and each target starts a case running to the next
// one (the last: to the region's end); a case must end in a jump or an EXIT, not run into the next. A target that is
// none of them exits, as the state machine's default does.
static int st_switch(SCtx *x, int k, int end, int depth) {
    const Ctx *c = x->c;
    if (maxwell_no_switch) { SFAIL(x); return -1; }  // (the whole shader keeps its state machine)
    int bx = x->b[k].brx;
    uint64_t w = x->w[x->c->brx[bx].at];
    int ra = (int)bits(w, 8, 8), n = 0;
    int tb[256];
    for (int q = 0; q < c->brx[bx].n; q++) {  // (blocks; the list is a superset: words of cbuf 1 that land on code)
        int ti = (int)(c->brx[bx].t[q] / 8), b = 0;
        while (b < x->nb && x->b[b].s != (uint32_t)ti) b++;
        if (b <= k || b >= x->nb) { SFAIL(x); return -1; }
        tb[n++] = b;
    }
    if (!n || tb[0] != k + 1 || x->nsw == 16) { SFAIL(x); return -1; }  // (code between the BRX and its first case)
    // the join: where most cases that end in a jump go, forward past their own start; the table's words past it are
    // no cases (nor past the region's end)
    int J = -1, best = 0;
    for (int q = 0; q + 1 < n; q++) {
        SBlk *last = &x->b[tb[q + 1] - 1];
        if (last->term != 1 || strcmp(last->cond, "true") || last->tgt <= tb[q + 1] - 1) continue;
        int cnt = 0;
        for (int r = 0; r + 1 < n; r++) {
            SBlk *l2 = &x->b[tb[r + 1] - 1];
            cnt += l2->term == 1 && !strcmp(l2->cond, "true") && l2->tgt == last->tgt;
        }
        if (cnt > best) best = cnt, J = last->tgt;
    }
    if (J > end) J = -1;
    int stop = J >= 0 ? J : end;
    while (n && tb[n - 1] >= stop) n--;
    if (!n) { SFAIL(x); return -1; }
    char r[8];
    if (ra == RZ) strcpy(r, "0u"); else snprintf(r, sizeof r, "r%d", ra);
    sp(&x->out, "  { uint bt = %uu + %s + 0x%08xu; if (((bt >> 3) & 3u) == 0u) bt += 8u;\n  switch (bt) {\n",
       x->c->brx[bx].at * 8 + 8, r, (uint32_t)sbits(w, 20, 24));
    x->sw_loops[x->nsw++] = x->nloops;
    bool ex0 = x->exit_used;
    for (int q = 0; q < n && !x->fail; q++) {
        int e = q + 1 < n ? tb[q + 1] : stop;
        SBlk *last = &x->b[e - 1];
        // ends in a jump to the join or an EXIT: a break after it (and a jump to the join inside skips the rest);
        // else it runs into the next case (one of the table's extra words: never a value of bt)
        bool to_join = last->term == 1 && !strcmp(last->cond, "true") && last->tgt == stop;
        bool ends = to_join || (last->term == 2 && !strcmp(last->cond, "true")) || (last->term == 1 && !strcmp(last->cond, "true"));
        // the last case runs up to the join: running off its end reaches it, as a break does (it fell into default -
        // exit_now - and skipped the rest of the shader: an alpha test's discard, the outputs; and Qualcomm's compiler
        // crashed on that fall into default)
        if (q == n - 1) ends = true;
        sp(&x->out, "  case %uu: {\n", x->b[tb[q]].s * 8);
        st_range_alt(x, tb[q], e, -1, depth + 1, ends ? stop : -1);
        sp(&x->out, ends ? "  break; }\n" : "  }\n");
    }
    x->nsw--;
    x->exit_used = true;
    sp(&x->out, "  default: exit_now = true; break;\n  }\n  if (exit_now) break;\n  }\n");
    (void)ex0;
    return J;
}

// Rewrites c->body (the state machine's, with per-instruction text in [us[i], ue[i])) as structured code.
static bool structure(Ctx *c, const uint64_t *code, size_t end, const uint8_t *label, const uint32_t *us, const uint32_t *ue) {
    SCtx x = {.c = c, .src = c->body.buf, .us = us, .ue = ue, .w = code};
    x.skip = calloc(end + 1, 1);
    int *blk = malloc((end + 1) * sizeof *blk);
    x.b = calloc(end + 1, sizeof *x.b);
    x.latch = malloc((end + 1) * sizeof *x.latch);
    x.consumed = calloc(end + 1, 1);
    bool ok = x.skip && blk && x.b && x.latch && x.consumed && c->body.buf;
    int nb = 0;
    bool prev_flow = false;
    for (size_t i = 0; ok && i < end; i++) {
        blk[i] = -1;
        if (i % 4 == 0) continue;
        uint64_t w = code[i];
        uint32_t top = (uint32_t)(w >> 52);
        if (nb == 0 || label[i] || prev_flow) {
            if (nb) x.b[nb - 1].e = (uint32_t)i;
            x.b[nb] = (SBlk){.s = (uint32_t)i, .e = (uint32_t)end};
            nb++;
        }
        blk[i] = nb - 1;
        SBlk *b = &x.b[nb - 1];
        int pr = (int)bits(w, 16, 3);
        bool prn = bits(w, 19, 1);
        bool push = (w & 0xfff0000000000020ull) == 0xe290000000000000ull || (w & 0xfff0000000000020ull) == 0xe2a0000000000000ull ||
                    (w & 0xfff0000000000020ull) == 0xe2b0000000000000ull;
        bool bra = (w & 0xfff0000000000020ull) == 0xe240000000000000ull;
        bool pop = (w & 0xfff8000000000000ull) == 0xf0f8000000000000ull || top == 0xe34 || top == 0xe35;
        bool ex = top == 0xe30;
        int bx = top == 0xe25 ? brx_of(c, i) : -1;
        prev_flow = false;
        if (push) { x.skip[i] = 1; continue; }
        if (bx >= 0 && !(pr == PT && prn)) {
            x.skip[i] = 1;
            prev_flow = true;
            if (pr != PT || prn) SFAIL_OK(ok);  // (a guarded one: not handled)
            b->term = 3, b->brx = bx, b->tgt = -1;
            strcpy(b->cond, "true");
            continue;
        }
        if (!(bra || pop || ex) || (pr == PT && prn)) { b->code |= ue[i] > us[i]; continue; }  // (@!PT: never runs)
        x.skip[i] = 1;
        prev_flow = true;
        if (pr == PT) strcpy(b->cond, "true");
        else snprintf(b->cond, sizeof b->cond, "%sp%d", prn ? "!" : "", pr);
        if (bra && bits(w, 0, 5) != 15) {  // BRA CC.xx: the flags' test too (emit_insn checked it is a known one)
            const char *cc = cc_test((int)bits(w, 0, 5));
            char t2[40];
            snprintf(t2, sizeof t2, "(%s && %s)", b->cond, cc ? cc : "false");
            strcpy(b->cond, t2);
        }
        int64_t t = bra ? (int64_t)norm_target((int64_t)i * 8 + 8 + sbits(w, 20, 24)) : ex ? -1 : c->flow_to[i];
        b->term = t < 0 || (size_t)(t / 8) >= end ? 2 : 1;  // (past the end, or a SYNC never reached: the default's exit)
        b->tgt = b->term == 1 ? (int)(t / 8) : -1;  // (instruction index for now)
    }
    x.nb = nb;
    for (int k = 0; ok && k < nb; k++) {
        x.latch[k] = -1;
        if (x.b[k].term != 1) continue;
        int ti = x.b[k].tgt;
        if (blk[ti] < 0 || x.b[blk[ti]].s != (uint32_t)ti) SFAIL_OK(ok);  // (into the middle of a block)
        else x.b[k].tgt = blk[ti];
    }
    for (int k = 0; ok && k < nb; k++) {  // (a table's targets: block starts too)
        if (x.b[k].term != 3) continue;
        const uint32_t *t = c->brx[x.b[k].brx].t;
        for (int q = 0; q < c->brx[x.b[k].brx].n && ok; q++) {
            size_t ti = t[q] / 8;
            if (blk[ti] < 0 || x.b[blk[ti]].s != (uint32_t)ti) SFAIL_OK(ok);
        }
    }
    for (int k = 0; ok && k < nb; k++)
        if (x.b[k].term == 1 && x.b[k].tgt <= k && k > x.latch[x.b[k].tgt]) x.latch[x.b[k].tgt] = k;
    if (ok) st_range(&x, 0, nb, -1, 0);
    ok = ok && !x.fail && !x.nsk;
    if (ok) {
        free(c->body.buf);
        Str body = {0};
        for (int i = 0; i < x.nskv; i++) sp(&body, "  bool sk%d = false;\n", i);
        sp(&body, "%s", x.out.buf ? x.out.buf : "");
        free(x.out.buf);
        c->body = body;
    } else free(x.out.buf);
    free(x.skip); free(blk); free(x.b); free(x.latch); free(x.consumed);
    return ok;
}

// Recognize two complete affine rows on identical input values. The guest
// computes Z and W separately; subtracting their rounded results loses the
// separation between distant surfaces. Subtract the coefficients first.
typedef struct {
    int bank, row, terms, reg[3];
    const char *definition[3], *use[3];
} ClipRow;

static bool reverse_affine_body(Str *body, ClipRow *z, ClipRow *w) {
    ClipRow regs[256] = {0};
    const char *definition[256] = {0};
    const char *start = body->buf;
    if (!start || !strstr(start, "gl_Position[2]") || !strstr(start, "gl_Position[3]")) return false;
    for (const char *p = start; *p;) {
        const char *end = strchr(p, '\n');
        if (!end) return false;
        const char *line = p;
        while (line < end && *line == ' ') line++;
        size_t len = (size_t)(end - line);
        const char *next = end + 1;
        if (!len || (p == start && len == 8 && !memcmp(line, "case 8u:", 8))) {
            p = next;
            continue;
        }
        if ((len == 23 && !memcmp(line, "exit_now = true; break;", len)) ||
            (len == 6 && !memcmp(line, "break;", len))) break;
        // An unrecognized control-flow edge, predicate or multi-output
        // instruction invalidates this straight-line proof.
        if (line[len - 1] != ';' || memchr(line, ';', len - 1) || memchr(line, '{', len)) return false;
        // sscanf may call strlen on the input. Bound it to one statement,
        // independently of the total shader size.
        char statement[256];
        if (len >= sizeof statement) return false;
        memcpy(statement, line, len);
        statement[len] = 0;
        line = statement;
        int reg, input, bank, row, col, acc, n = 0;
        if (sscanf(line, "gl_Position[%d] = uintBitsToFloat(r%d);%n", &col, &reg, &n) == 2 && n == (int)len) {
            if ((unsigned)reg >= 256 || (unsigned)col >= 4) return false;
            if (col >= 2) {
                ClipRow *out = col == 2 ? z : w;
                if (out->terms || regs[reg].terms != 4) return false;
                *out = regs[reg];
            }
        } else if (sscanf(line, "v%d[%d] = %n", &reg, &col, &n) == 2 && n) {
            // Varying store; does not define a register.
        } else {
            n = 0;
            if (sscanf(line, "r%d = %n", &reg, &n) != 1 || !n || (unsigned)reg >= 256) return false;
            const char *rhs = line + n;
            size_t rhs_len = len - (size_t)n;
            ClipRow expr = {0};
            int used = 0;
            if (sscanf(rhs, "floatBitsToUint((uintBitsToFloat(r%d) * uintBitsToFloat(cb%d[%d][0])));%n",
                       &input, &bank, &row, &used) == 3 && (size_t)used == rhs_len && (unsigned)input < 256) {
                expr.bank = bank;
                expr.row = row;
                expr.terms = 1;
                expr.reg[0] = input;
                expr.definition[0] = definition[input];
                expr.use[0] = p;
            } else if (sscanf(rhs, "floatBitsToUint(fma(uintBitsToFloat(r%d), uintBitsToFloat(cb%d[%d][%d]), uintBitsToFloat(r%d)));%n",
                              &input, &bank, &row, &col, &acc, &used) == 5 && (size_t)used == rhs_len &&
                       (unsigned)acc < 256 && (unsigned)input < 256 && (col == 1 || col == 2) &&
                       regs[acc].terms == col && regs[acc].bank == bank && regs[acc].row == row) {
                expr = regs[acc];
                expr.terms++;
                expr.reg[col] = input;
                expr.definition[col] = definition[input];
                expr.use[col] = p;
            } else if (sscanf(rhs, "floatBitsToUint((uintBitsToFloat(r%d) + uintBitsToFloat(cb%d[%d][3])));%n",
                              &acc, &bank, &row, &used) == 3 && (size_t)used == rhs_len && (unsigned)acc < 256 &&
                       regs[acc].terms == 3 && regs[acc].bank == bank && regs[acc].row == row) {
                expr = regs[acc];
                expr.terms = 4;
            }
            regs[reg] = expr;
            definition[reg] = p;
        }
        p = next;
    }
    if (z->terms != 4 || w->terms != 4 || z->bank != w->bank || z->row + 1 != w->row ||
        memcmp(z->reg, w->reg, sizeof z->reg) || memcmp(z->definition, w->definition, sizeof z->definition)) return false;
    Str captured = {0};
    const char *p = start;
    for (int i = 0; i < 3; i++) {
        sp(&captured, "%.*s    revz_pos_[%d] = uintBitsToFloat(r%d);\n", (int)(w->use[i] - p), p, i, w->reg[i]);
        p = w->use[i];
    }
    sp(&captured, "%s", p);
    free(body->buf);
    *body = captured;
    return true;
}

typedef struct { uint32_t *labels; int nl; Str body; int ncode; } SmBlk;

static bool sm_is_code(const char *l, size_t n) {
    size_t i = 0;
    while (i < n && (l[i] == ' ' || l[i] == '\t' || l[i] == '\r')) i++;
    return i < n && !(n - i >= 2 && l[i] == '/' && l[i + 1] == '/');
}
static int sm_trimmed_eq(const char *l, size_t n, const char *s) {
    size_t a = 0, b = n;
    while (a < b && (l[a] == ' ' || l[a] == '\t' || l[a] == '\r')) a++;
    while (b > a && (l[b - 1] == ' ' || l[b - 1] == '\t' || l[b - 1] == '\r')) b--;
    size_t m = strlen(s);
    return b - a == m && !memcmp(l + a, s, m);
}
static int sm_ends_with(const char *l, size_t n, const char *suf) {
    size_t b = n;
    while (b && (l[b - 1] == ' ' || l[b - 1] == '\t' || l[b - 1] == '\r' || l[b - 1] == '\n')) b--;
    size_t m = strlen(suf);
    return b >= m && !memcmp(l + b - m, suf, m);
}
static int sm_starts_with(const char *l, size_t n, const char *pre) {
    size_t a = 0;
    while (a < n && (l[a] == ' ' || l[a] == '\t')) a++;
    size_t m = strlen(pre);
    return n - a >= m && !memcmp(l + a, pre, m);
}
static void sm_cond(Str *d, const uint32_t *labels, int n) {
    for (int q = 0; q < n; q++) {
        if (q) sp(d, " || ");
        if (labels[q] >= 0x10000000u) sp(d, "pc == 0x%08xu", labels[q]);
        else sp(d, "pc == %uu", labels[q]);
    }
}

static void state_machine_fix(Str *s) {
    char *src = s->buf;
    char *sw = strstr(src, "  switch (pc) {\n");
    if (!sw) return;
    static const char fallback[] = "    exit_now = true; break;\n";
    char *tm = strstr(sw, "    exit_now = true; break;\n  default: exit_now = true; break;\n  }\n  if (exit_now) break;\n  }\n");
    if (!tm) return;
    char *body_start = sw + strlen("  switch (pc) {\n");
    char *body_end = tm + strlen(fallback);
    SmBlk *bl = NULL;
    int nb = 0, cb = 0;
    Str cur = {0};
    uint32_t *labels = NULL;
    int nl = 0, cl = 0, cur_code = 0, cur_open = 0;
    for (char *p = body_start; p < body_end;) {
        char *e = memchr(p, '\n', (size_t)(body_end - p));
        size_t n = e ? (size_t)(e - p + 1) : (size_t)(body_end - p);
        int is_case = 0;
        uint32_t cas = 0;
        if (n > 8 && !memcmp(p, "  case ", 7) && p[n - 1] == '\n' && p[n - 2] == ':' && p[n - 3] == 'u') {
            size_t k = 7;
            uint32_t v = 0;
            int digs = 0;
            while (k + 3 < n && p[k] >= '0' && p[k] <= '9') v = v * 10 + (uint32_t)(p[k++] - '0'), digs++;
            if (digs && p[k] == 'u' && p[k + 1] == ':' && k + 2 == n - 1) is_case = 1, cas = v;
        }
        if (is_case) {
            if (cur_open && cur_code) {
                if (nb == cb) bl = realloc(bl, sizeof *bl * (size_t)(cb = cb ? cb * 2 : 32));
                bl[nb++] = (SmBlk){labels, nl, cur, cur_code};
                labels = NULL, nl = cl = 0, cur = (Str){0}, cur_code = 0;
            }
            cur_open = 1;
            if (nl == cl) labels = realloc(labels, sizeof *labels * (size_t)(cl = cl ? cl * 2 : 4));
            labels[nl++] = cas;
        } else if (cur_open) {
            sp(&cur, "%.*s", (int)n, p);
            if (sm_is_code(p, n)) cur_code++;
        }
        p += n;
    }
    if (cur_open && cur_code) {
        if (nb == cb) bl = realloc(bl, sizeof *bl * (size_t)(cb = cb ? cb * 2 : 32));
        bl[nb++] = (SmBlk){labels, nl, cur, cur_code};
        labels = NULL;
    }
    free(labels);
    if (!nb) return;
    // PR #215 review: only large state machines (the ~100 KB ones r49p1 stalled on): small shaders keep the
    // switch, where falling through to the next case is free and every state costs one table dispatch.
    if (s->len < (32u << 10) && nb < 32) {
        for (int i = 0; i < nb; i++) free(bl[i].labels), free(bl[i].body.buf);
        free(bl);
        return;
    }
    // PR #215 review: the original bound stays. A split point or fall-through gives its turn of the guard loop back
    // (`guard--;` where it continues), so those forward-only moves can't use up the bound: real jumps still count.
    uint64_t glim = 100000ull;

    Str out = {0};
    {
        const char *gs = strstr(src, "guard < 100000u");
        if (gs && gs < sw) {
            sp(&out, "%.*sguard < %lluu", (int)(gs - src), src, (unsigned long long)glim);
            const char *af = gs + sizeof("guard < 100000u") - 1;
            sp(&out, "%.*s", (int)(sw - af), af);
        } else {
            sp(&out, "%.*s", (int)(sw - src), src);
        }
    }
    sp(&out, "  do {\n");
    uint32_t syn = 0xffff0001u;
    bool first_branch = true;
    for (int bi = 0; bi < nb; bi++) {
        SmBlk *b = &bl[bi];
        uint32_t nxt = bi + 1 < nb ? bl[bi + 1].labels[0] : 0;
        const char *tp = b->body.buf;
        size_t tlen = b->body.len;
        typedef struct { const char *p; size_t n; } Ln;
        Ln *ln = NULL;
        int nln = 0, cln = 0;
        for (const char *p = tp; p < tp + tlen;) {
            const char *e = memchr(p, '\n', (size_t)(tp + tlen - p));
            size_t n = e ? (size_t)(e - p + 1) : (size_t)(tp + tlen - p);
            if (nln == cln) ln = realloc(ln, sizeof *ln * (size_t)(cln = cln ? cln * 2 : 64));
            ln[nln++] = (Ln){p, n};
            p += n;
        }
        int *cut = NULL, ncut = 0, ccut = 0;
        uint32_t *cutid = NULL;
        if (maxwell_state_split && b->ncode > 360) {
            int depth = 0, code = 0, last_cut_code = 0;
            const char *prev_code = NULL;
            size_t prev_len = 0;
            for (int i = 0; i < nln; i++) {
                const char *l = ln[i].p;
                size_t n = ln[i].n;
                bool isc = sm_is_code(l, n);
                if (isc && depth == 0 && prev_code && code - last_cut_code >= 120 &&
                    (sm_ends_with(prev_code, prev_len, ";") || sm_ends_with(prev_code, prev_len, "}")) &&
                    !sm_starts_with(l, n, "}") && !sm_starts_with(l, n, "else")) {
                    if (ncut == ccut) {
                        cut = realloc(cut, sizeof *cut * (size_t)(ccut = ccut ? ccut * 2 : 8));
                        cutid = realloc(cutid, sizeof *cutid * (size_t)ccut);
                    }
                    cut[ncut] = i;
                    cutid[ncut] = syn++;
                    ncut++;
                    last_cut_code = code;
                }
                if (isc) {
                    prev_code = l, prev_len = n, code++;
                    for (size_t k = 0; k < n; k++) {
                        if (k + 1 < n && l[k] == '/' && l[k + 1] == '/') break;
                        if (l[k] == '{') depth++;
                        else if (l[k] == '}') depth--;
                    }
                }
            }
        }
        int nparts = ncut + 1;
        for (int pi = 0; pi < nparts; pi++) {
            int a = pi == 0 ? 0 : cut[pi - 1];
            int e = pi == nparts - 1 ? nln : cut[pi];
            sp(&out, first_branch ? "  if (" : "  } else if (");
            first_branch = false;
            if (pi == 0) sm_cond(&out, b->labels, b->nl);
            else sm_cond(&out, &cutid[pi - 1], 1);
            sp(&out, ") {\n");
            for (int i = a; i < e; i++) sp(&out, "%.*s", (int)ln[i].n, ln[i].p);
            if (pi + 1 < nparts) {
                sp(&out, "    guard--; pc = 0x%08xu; continue;\n", cutid[pi]);
            } else {
                const char *lastp = NULL;
                size_t lastn = 0;
                for (int i = e - 1; i >= a; i--)
                    if (sm_is_code(ln[i].p, ln[i].n)) { lastp = ln[i].p, lastn = ln[i].n; break; }
                bool term = lastp && ((sm_ends_with(lastp, lastn, "continue;") && !sm_starts_with(lastp, lastn, "if")) ||
                                      sm_trimmed_eq(lastp, lastn, "break;") || sm_ends_with(lastp, lastn, "return;") ||
                                      sm_ends_with(lastp, lastn, "exit_now = true; break;"));
                if (!term && nxt) sp(&out, "    guard--; pc = %uu; continue;\n", nxt);
            }
        }
        free(ln), free(cut), free(cutid);
    }
    sp(&out, "  } else {\n    exit_now = true; break;\n  }\n  } while (false);\n");
    char *tail2 = strstr(body_end, "  if (exit_now) break;\n");
    if (tail2) sp(&out, "%s", tail2);
    for (int i = 0; i < nb; i++) free(bl[i].labels), free(bl[i].body.buf);
    free(bl);
    free(s->buf);
    s->buf = out.buf, s->len = out.len, s->cap = out.cap;
}

static ShaderInfo *glsl_finish(Ctx *c, bool any_branch, bool dbg) {
    ShaderInfo *info = c->info;
    const ShaderKey *key = c->key;
    int stage = c->stage;
    Str body = {0};
    info->cbwin_mask = 0;
    if (maxwell_cb_window && (stage == STAGE_VERTEX || stage == STAGE_FRAGMENT))
        info->cbwin_mask = info->cbuf_dynamic & info->cbuf_mask & 0x1FFF8u;  // (the game's: 3..16)
    glsl_rewrite(c, &body, c->body.buf ? c->body.buf : "");
    ClipRow clip_z = {0}, clip_w = {0};
    bool affine_depth = stage == STAGE_VERTEX && key && key->revz && key->depth_minus_one && !dbg &&
                        reverse_affine_body(&body, &clip_z, &clip_w);
    if (info->uses_gmem && maxwell_gmem_bda && body.buf) {
        // (BDA: single-buffer or chunked) every gmem_.w[i] becomes gmem_w(i), which computes the 64-bit GPU address with
        // unsigned uaddCarry (avoiding 32-bit signed OpAccessChain offset overflow past 2 GiB on Turnip Adreno 7xx)
        Str nb = {0};
        const char *p = body.buf, *q;
        while ((q = strstr(p, "gmem_.w["))) {
            sp(&nb, "%.*sgmem_w(", (int)(q - p), p);
            const char *e = q + 8;
            int depth = 1;
            for (; *e && depth; e++) {
                if (*e == '[') depth++;
                else if (*e == ']' && !--depth) break;
            }
            if (!*e) { fail(c, "unbalanced gmem_.w["); break; }
            sp(&nb, "%.*s)", (int)(e - (q + 8)), q + 8);
            p = e + 1;
        }
        sp(&nb, "%s", p);
        free(body.buf);
        body = nb;
    }
    if (info->uses_gmem && (info->cbuf_mask & (1u << GMEM_BUFFER_INDEX))) fail(c, "cbuf %d clashes with gmem", GMEM_BUFFER_INDEX);
    if (info->cbuf_mask >> 18) fail(c, "cbuf index out of range");
    for (int i = 0; i < info->ntex; i++)
        if (info->tex[i].shadow && info->tex[i].type == TEXTYPE_3D) fail(c, "3d shadow texture");
    if (c->fail) { free(body.buf); free(c->body.buf); free(c); return info; }
    int set = stage == STAGE_FRAGMENT ? 1 : 0;
    Str s = {0};
    sp(&s, "#version 460\n");
    if (!maxwell_no_int64) sp(&s, "#extension GL_EXT_shader_explicit_arithmetic_types_int64 : require\n");
    if (c->uses_vote) sp(&s, "#extension GL_KHR_shader_subgroup_vote : require\n#extension GL_KHR_shader_subgroup_ballot : require\n");
    if (c->key && (c->key->perf & MW_PERF_NMINMAX)) sp(&s, "#extension GL_EXT_spirv_intrinsics : require\n");
    if (info->uses_gmem && maxwell_gmem_bda)
        sp(&s, "#extension GL_EXT_buffer_reference : require\n#extension GL_EXT_buffer_reference_uvec2 : require\n");
    sp(&s, "%s", glsl_prelude);
    if (maxwell_no_int64) sp(&s, "%s", glsl_int32_helpers);
    if (maxwell_native_half && stage != STAGE_VERTEX) {
        // (maxwell_native_half) halves by the GPU's own conversion outside vertex shaders: the bitwise h2f (kept for
        // the positions a depth pre-pass and its colour pass must agree on) is a dozen operations with branches per
        // half, and the overworld's lit pass converts ~300 of them, half inside its light loop. For the code after
        // here only (the prelude's own functions keep theirs).
        sp(&s, "float h2fn(uint h) { return unpackHalf2x16(h).x; }\n"
               "vec2 hxn(uint v, uint swz) { if (swz == 1u) return vec2(uintBitsToFloat(v)); vec2 h = unpackHalf2x16(v); "
               "return swz == 2u ? h.xx : (swz == 3u ? h.yy : h); }\n"
               "#define h2f h2fn\n#define unpack_h2 unpackHalf2x16\n#define hx hxn\n");
    }
    if (maxwell_fast_minmax) {
        // (maxwell_fast_minmax) the GPU's own min / max / saturation: on Adreno, as in D3D, min and max return the
        // operand that isn't NaN and a clamp to [0, 1] is the saturate modifier (NaN to 0) - the Maxwell semantics
        // the helpers spell out with NaN tests (two tests and selects per fmin / fmax, ~40 in the lit pass's light
        // loop). For the code after here only.
        if (!(c->key && (c->key->perf & MW_PERF_NMINMAX)))
            sp(&s, "#define fmin min\n#define fmax max\n#define saturate(x) clamp((x), 0.0f, 1.0f)\n");
    }
    if (c->key && (c->key->perf & MW_PERF_NMINMAX)) {
        // (MW_PERF_NMINMAX, gu-native 1df350c1) one instruction each with the NaN rules kept: GLSL.std.450's NMin and
        // NMax (79, 80) give the operand that isn't NaN, NClamp (81) is NMin(NMax(x, 0), 1) - NaN saturates to 0. GLSL
        // has no names for them: GL_EXT_spirv_intrinsics. For the code after here only (the prelude's own helpers keep
        // theirs).
        sp(&s, "spirv_instruction(set = \"GLSL.std.450\", id = 79) float nmin_(float a, float b);\n"
               "spirv_instruction(set = \"GLSL.std.450\", id = 80) float nmax_(float a, float b);\n"
               "spirv_instruction(set = \"GLSL.std.450\", id = 81) float nclamp_(float x, float lo, float hi);\n"
               "#define fmin nmin_\n#define fmax nmax_\n#define saturate(x) nclamp_((x), 0.0f, 1.0f)\n");
    }
    for (int i = 0; i < 18; i++) {
        if (!(info->cbuf_mask & (1u << i))) continue;
        uint32_t n = info->cbuf_size[i] / 16;
        if (c->cbuf_need[i] > n) n = c->cbuf_need[i];
        if ((info->cbuf_dynamic & (1u << i)) && n < 4096) n = 4096;
        if (!n) n = 1;
        sp(&s, "layout(std140, set = %d, binding = %d) uniform CB%d { uvec4 cb%d[%u]; };\n", set, i, i, i, n);
        if (info->cbwin_mask >> i & 1u) {  // (maxwell_cb_window: shader.h)
            if (!(info->cbwin_mask & ((1u << i) - 1u)))
                sp(&s, "layout(std140, set = %d, binding = %d) uniform CBP { uvec4 cbp_m; uvec4 cbp[64]; };\n", set,
                   CBPATCH_BUFFER_INDEX);
            sp(&s, "uvec4 cbw%d(uint i) { uint j = i - cbp_m.y; return cbp_m.x == %du && j < cbp_m.z ? cbp[min(j, 63u)] : cb%d[i]; }\n",
               i, i + 1, i);
            sp(&s, "#define cbrw%d(off) cbw%d(min((off) >> 4, %uu))[((off) >> 2) & 3u]\n", i, i, n - 1);
        }
    }
    if (info->uses_gmem && maxwell_gmem_bda) {  // (scalar GWord + uaddCarry: safe past 2 GiB, bounded by gheap_.limit)
        info->gmem_bda = true;
        sp(&s, "layout(buffer_reference, std430, buffer_reference_align = 4) %sbuffer GWord { uint v; };\n",
           c->uses_gmem_store ? "" : "readonly ");
        if (maxwell_gmem_chunk_shift) {  // (the heap in blocks: each block holds its true base address; maxwell_gmem_chunk_shift)
            sp(&s, "layout(std430, set = %d, binding = %d) readonly buffer GHeapAddr { uvec2 a[16]; uint limit; uint pad_; } gheap_;\n", set,
               GMEM_BUFFER_INDEX);
            sp(&s, "uvec2 gheap_ptr(uint wi) { uvec2 b = gheap_.a[min(wi >> %du, 15u)]; uint c; uint lo = uaddCarry(b.x, (wi & %uu) << 2, c); return uvec2(lo, b.y + c); }\n",
               maxwell_gmem_chunk_shift, (1u << maxwell_gmem_chunk_shift) - 1u);
            sp(&s, "#define gmem_w(i) GWord(gheap_ptr(i)).v\n");
        } else {
            sp(&s, "layout(std430, set = %d, binding = %d) readonly buffer GHeapAddr { uvec2 a; uint limit; uint pad_; } gheap_;\n", set,
               GMEM_BUFFER_INDEX);
            sp(&s, "uvec2 gheap_ptr(uint wi) { uint c; uint lo = uaddCarry(gheap_.a.x, wi << 2, c); return uvec2(lo, gheap_.a.y + c); }\n");
            sp(&s, "#define gmem_w(i) GWord(gheap_ptr(i)).v\n");
        }
    } else if (info->uses_gmem)
        sp(&s, "layout(std430, set = %d, binding = %d) %sbuffer GMem { uint w[]; } gmem_;\n", set, GMEM_BUFFER_INDEX,
           c->uses_gmem_store ? "" : "readonly ");
    if (info->uses_gmem_map) {  // (compute) the dispatch's storage buffers, device-local: gmap[i] = heap offset, size, word
        sp(&s, "layout(std140, set = %d, binding = %d) uniform GMap { uvec4 gmap[%d]; };\n", set, GMAP_BUFFER_INDEX, GMAP_MAX + 1);
        sp(&s, "layout(std430, set = %d, binding = %d) %sbuffer GFast { uint w[]; } gfast_;\n", set, GFAST_BUFFER_INDEX,
           c->uses_gmem_store ? "" : "readonly ");
        if (maxwell_gmem_map_all) {  // (Android's copy mode: the tables are sorted by address and grew with the ranges
                                   // learned from misses - a binary search: the lighting reads the light list in its
                                   // inner loop, every read through here)
            sp(&s, "uvec3 gc_ = uvec3(0u, 0u, 0u);\n"  // (the entry last found: the next read nearly always hits it - the
                                                        // lighting's loop over the light list; the copy mode's lit pass ran
                                                        // ~9x slower per pixel than Turnip's, every read searching the table)
                   "uint gfind(uint g) { uint o = g - gc_.x; if (o < gc_.y) return gc_.z + (o >> 2); ");
            // Qualcomm's compiler rejects BOTW's large compute shader with the binary-search loop (-13).
            // Both searches resolve the same disjoint GMap ranges; retain the last-hit cache for repeated loads.
            if (key && key->gmem_linear_lookup)
                sp(&s, "for (uint i = 0u; i < gmap[%d].x; i++) { uvec4 e = gmap[i]; o = g - e.x; "
                       "if (g >= e.x && o < e.y) { gc_ = e.xyz; return e.z + (o >> 2); } } return 0xFFFFFFFFu; }\n", GMAP_MAX);
            else sp(&s,
                   "uint lo = 0u, hi = gmap[%d].x; while (lo < hi) { uint m = (lo + hi) >> 1; "
                   "if (gmap[m].x <= g) lo = m + 1u; else hi = m; } if (lo == 0u) return 0xFFFFFFFFu; uvec4 e = gmap[lo - 1u]; "
                   "o = g - e.x; if (o >= e.y) return 0xFFFFFFFFu; gc_ = e.xyz; return e.z + (o >> 2); }\n", GMAP_MAX);
        } else if (!maxwell_gfind_cache)
        sp(&s, "uint gfind(uint g) { uint n = gmap[%d].x; for (uint i = 0u; i < n; i++) { uint o = g - gmap[i].x; "
               "if (g >= gmap[i].x && o < gmap[i].y) return gmap[i].z + (o >> 2); } return 0xFFFFFFFFu; }\n", GMAP_MAX);
        else  // (the entry last found first, as above: TOTK's single-invocation list clears store through here in a
              // loop - cs 24298bc00, 1.5 ms of the GPU's frame searching the table for every word; LARECOMP_NO_GFIND_CACHE)
        sp(&s, "uvec3 gc_ = uvec3(0u, 0u, 0u);\n"
               "uint gfind(uint g) { uint o = g - gc_.x; if (o < gc_.y) return gc_.z + (o >> 2); "
               "uint n = gmap[%d].x; for (uint i = 0u; i < n; i++) { uvec4 e = gmap[i]; o = g - e.x; "
               "if (g >= e.x && o < e.y) { gc_ = e.xyz; return e.z + (o >> 2); } } return 0xFFFFFFFFu; }\n", GMAP_MAX);
        if (GMISS_ON(stage)) {
            sp(&s, "layout(std430, set = %d, binding = %d) buffer GMiss { uint w[]; } gmiss_;\n", set, GMISS_BUFFER_INDEX);
            sp(&s, "uint gmiss(%s ga) { uint k = atomicAdd(gmiss_.w[0], 1u); if (k < 64u) gmiss_.w[1u + k] = uint(ga); "
                   "return 0u; }\n", maxwell_no_int64 ? "uint" : "uint64_t");
        }
    }
    if (c->uses_rscale) {  // (vertex shaders too: texel fetches from scaled targets)
        sp(&s, "layout(std140, set = %d, binding = 18) uniform RScale { vec4 rscale[%d]; };\n", set,
           (key && key->flip_x) ? 66 : 65);  // ([65].x mirror width when flip_x)
        info->uses_rscale = true;
    }
    if (key && key->revz && stage == STAGE_VERTEX) {
        sp(&s, "layout(constant_id = 3) const uint REVZ_RT = 0u;\n");
        if (c->uses_revz_rm)
            sp(&s, "layout(constant_id = 4) const uint REVZ_RM0 = 0u;\n"
                   "layout(constant_id = 5) const uint REVZ_RM1 = 0u;\n");
        sp(&s, "layout(push_constant) uniform RevzPC { vec4 revz_view[4]; };\n");
    } else if (key && key->revz && stage == STAGE_FRAGMENT) {
        if (c->omap_depth || info->reads_frag_z)
            sp(&s, "layout(constant_id = 3) const uint REVZ_RT = 0u;\n");
        if (c->uses_revz_rm)
            sp(&s, "layout(constant_id = 4) const uint REVZ_RM0 = 0u;\n"
                   "layout(constant_id = 5) const uint REVZ_RM1 = 0u;\n");
    } else if (key && key->revz && stage == STAGE_COMPUTE) {
        if (c->uses_revz_rm)
            sp(&s, "layout(constant_id = 3) const uint REVZ_RM0 = 0u;\n"
                   "layout(constant_id = 4) const uint REVZ_RM1 = 0u;\n");
    }
    bool tint = stage == STAGE_FRAGMENT && !dbg && (c->omap_target & 0x7) == 0x7 && (!key || key->rt_kind[0] == 0);
    if (tint) {
        sp(&s, "layout(std140, set = %d, binding = 19) uniform Tint { vec4 ltint[2]; };\n", set);
        info->uses_tint = true;
    }
    for (int i = 0; i < info->ntex; i++) {
        ShaderTexture *t = &info->tex[i];
        sp(&s, "layout(set = %d, binding = %d) uniform %s t%d;\n", set, 32 + i, glsl_sampler_type(t), i);
        // size of level l as (width, height, depth or layers)
        switch (t->type) {
        case TEXTYPE_1D: sp(&s, "ivec3 tsize%d(int l) { return ivec3(textureSize(t%d, l), 1, 1); }\n", i, i); break;
        case TEXTYPE_1D_ARRAY: sp(&s, "ivec3 tsize%d(int l) { ivec2 s = textureSize(t%d, l); return ivec3(s.x, 1, s.y); }\n", i, i); break;
        case TEXTYPE_3D: case TEXTYPE_2D_ARRAY: case TEXTYPE_CUBE_ARRAY:
            sp(&s, "ivec3 tsize%d(int l) { return textureSize(t%d, l); }\n", i, i); break;
        default: sp(&s, "ivec3 tsize%d(int l) { return ivec3(textureSize(t%d, l), 1); }\n", i, i);
        }
    }
    if (stage == STAGE_VERTEX) {
        for (int i = 0; i < 32; i++) {
            if (!(c->in_attr_mask & (1u << i))) continue;
            int kind = key ? key->attr_kind[i] : 0;
            sp(&s, "layout(location = %d) in %s a%d;\n", i, kind == 1 ? "ivec4" : kind == 2 ? "uvec4" : "vec4", i);
        }
        // depth pre-pass + EQUAL test needs identical positions from different shaders: invariant, and precise so no
        // compiler fuses or reorders the math feeding it (MSL gets this from preserveInvariance; without it foliage
        // drawn twice flickered black)
        sp(&s, "invariant gl_Position;\nprecise gl_Position;\n");
        for (int i = 0; i < 32; i++)
            if (c->out_attr_mask & (1u << i)) sp(&s, "layout(location = %d) out vec4 v%d;\n", i, i);
    } else if (stage == STAGE_FRAGMENT) {
        for (int i = 0; i < 32; i++) {
            if (!(c->in_attr_mask & (1u << i))) continue;
            const char *interp = (c->flat_mask & (1u << i)) ? "flat " : (c->noperspective_mask & (1u << i)) ? "noperspective " : "";
            sp(&s, "layout(location = %d) %sin vec4 v%d;\n", i, interp, i);
        }
        for (int rt = 0; rt < 8; rt++) {
            if (!((c->omap_target >> (rt * 4)) & 0xF)) continue;
            int kind = key ? key->rt_kind[rt] : 0;
            sp(&s, "layout(location = %d) out %s c%d;\n", rt, RT_SINT(kind) ? "ivec4" : RT_UINT(kind) ? "uvec4" : "vec4", rt);
        }
        // a written depth is compared EQUAL against other shaders' positions too - TOTK's light classifier writes a
        // material id as depth, its lighting passes draw quads at that z: precise, as gl_Position, so the driver keeps
        // the shader's fma chain. Contracted (Turnip: fma(a,-k,a)+k reassociated), it came out an ulp apart from the
        // vertex shader's; on D16 every class sits at a .5 rounding step, so an ulp flipped it - the water's class
        // (0x32) never matched its light pass: the lakes black
        if (c->omap_depth) {
            info->writes_depth = true;
            sp(&s, "precise gl_FragDepth;\n");
        }
        // (Android's copy mode: the miss log's store, even never run, made the depth test late - every hidden pixel
        // shaded, the lit pass ~2x slower; with no discard, depth write or store of its own the shader's depth test
        // is early anyway - and with a discard too when the draw writes no depth / stencil: the alpha-tested lit
        // shaders, after the depth prepass)
        // (and the shaders whose NVN control asks for it: ShaderKey early_z)
        if ((key && key->early_z && !c->omap_depth) ||
            (GMISS_ON(stage) && info->uses_gmem_map && !c->uses_gmem_store && !c->omap_depth &&
             (!info->uses_discard || (key && key->no_ds_write))))
            sp(&s, "layout(early_fragment_tests) in;\n");
    } else {
        sp(&s, "layout(local_size_x_id = 0, local_size_y_id = 1, local_size_z_id = 2) in;\n");
        if (c->uses_shared) sp(&s, "shared uint smem[%d];\n", SMEM_WORDS);
    }
    sp(&s, "void main() {\n");
    if (affine_depth) sp(&s, "  vec3 revz_pos_;\n");
    if (stage == STAGE_VERTEX) {
        sp(&s, "  gl_Position = vec4(0, 0, 0, 1);\n");
        for (int i = 0; i < 32; i++)
            if (c->out_attr_mask & (1u << i)) sp(&s, "  v%d = vec4(0, 0, 0, 1);\n", i);
        if (info->writes_point_size) sp(&s, "  gl_PointSize = 0.0f;\n");
    }
    for (int i = 0; i < 256; i++)
        if (c->reg_used[i]) sp(&s, "  uint r%d = 0u;\n", i);
    for (int i = 0; i < 7; i++)
        if (c->pred_used[i]) sp(&s, "  bool p%d = false;\n", i);
    if (c->uses_cc) sp(&s, "  uint cc = 0u; bool ccz = false, ccs = false;\n");
    if (c->uses_local)
        sp(&s, "  const uint lmask_ = %uu; uint lmem[%u]; for (int li_ = 0; li_ < %u; li_++) lmem[li_] = 0u;\n",
           lmem_words(c) - 1, lmem_words(c), lmem_words(c));
    if (c->uses_shared && stage != STAGE_COMPUTE) sp(&s, "  uint smem[%d];\n", SMEM_WORDS);
    if (dbg) sp(&s, maxwell_dbg_pc == 0xffffffffu ? "  float dbgv = 1.0f;\n" : "  float dbgv = -1.0f;\n");
    if (any_branch && c->structured) {
        sp(&s, "  bool exit_now = false;%s\n  do {\n%s  } while (false);\n", maxwell_loop_guard ? " uint lg_ = 0u;" : "", body.buf ? body.buf : "");
    } else if (any_branch) {
        if (c->static_stacks) sp(&s, "  uint pc = 8u;\n");
        else sp(&s, "  uint pc = 8u; uint ssy[16]; uint ssy_n = 0u; uint pbk[16]; uint pbk_n = 0u; uint pcnt[16]; uint pcnt_n = 0u;\n");
        sp(&s, "  bool exit_now = false;\n");
        sp(&s, "  for (uint guard = 0u; guard < 100000u; guard++) {\n  switch (pc) {\n");
        sp(&s, "%s", body.buf ? body.buf : "");
        sp(&s, "    exit_now = true; break;\n  default: exit_now = true; break;\n  }\n  if (exit_now) break;\n  }\n");
    } else {
        sp(&s, "  do {\n%s  } while (false);\n", body.buf ? body.buf : "");
    }
    free(body.buf);
    if (stage == STAGE_VERTEX) {
        if (maxwell_finite_position && c->glsl)
            sp(&s, "  if (any(greaterThan(floatBitsToUint(gl_Position) & 0x7FFFFFFFu, uvec4(0x7F800000u)))) "
                   "gl_Position = vec4(1e30, 1e30, 0.0, 1.0);\n");
        if (key && key->flip_y) sp(&s, "  gl_Position.y = -gl_Position.y;\n");
        if (key && key->flip_x) sp(&s, "  gl_Position.x = -gl_Position.x;\n");
        if (!key || !key->revz) {
            if (key && key->depth_minus_one) sp(&s, "  gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;\n");
        } else if (key->depth_minus_one) {
            // Reversed-Z into a [1, 0] target (exec.c), specialized via REVZ_RT so standard and rev-Z share one
            // SPIR-V/AOT cache and non-rev-Z passes dead-code-eliminate this block. When on: best-match published
            // perspective view (push constant revz_view[0..3], sorted far DESC so main cam is slot 0; uniform-skip
            // slots 1..3 in single-view frames) with explicit fma() for EQUAL invariance.
            // Preserve guest clip offsets and pinned far-plane vertices. Refine within the guest FP32 rounding cell.
            if (affine_depth) {
                sp(&s, "  if (REVZ_RT != 0u && gl_Position.w > 20.0 && abs(gl_Position.z) < gl_Position.w) {\n"
                       "    precise vec4 row_ = (uintBitsToFloat(cb%d[%d]) - uintBitsToFloat(cb%d[%d])) * 0.5;\n"
                       "    precise float z_ = fma(revz_pos_.z, row_.z, fma(revz_pos_.y, row_.y, revz_pos_.x * row_.x)) + row_.w;\n"
                       "    gl_Position.z = z_ > 0.0 && z_ < gl_Position.w ? z_ : (gl_Position.w - gl_Position.z) * 0.5;\n"
                       "  } else\n", clip_w.bank, clip_w.row, clip_z.bank, clip_z.row);
            }
            sp(&s, "  if (REVZ_RT != 0u) {\n"
                   "    float rw_ = gl_Position.w, rz_ = gl_Position.z, ro_ = (rw_ - rz_) * 0.5f;\n"
                   "    if (rw_ > 20.0f && rz_ < rw_ && rz_ > -rw_ && revz_view[0].w > 0.0f) {\n"
                   "      float rt_ = rw_ * 5e-6f;\n"
                   "      float err_ = rz_ - fma(revz_view[0].x, rw_, revz_view[0].y);\n"
                   "      float bC_ = revz_view[0].z, bD_ = revz_view[0].w;\n"
                   "      if (revz_view[1].w > 0.0f) {\n"
                   "        float e1_ = rz_ - fma(revz_view[1].x, rw_, revz_view[1].y);\n"
                   "        if (abs(e1_) < abs(err_)) { err_ = e1_; bC_ = revz_view[1].z; bD_ = revz_view[1].w; }\n"
                   "        if (revz_view[2].w > 0.0f) {\n"
                   "          float e2_ = rz_ - fma(revz_view[2].x, rw_, revz_view[2].y);\n"
                   "          if (abs(e2_) < abs(err_)) { err_ = e2_; bC_ = revz_view[2].z; bD_ = revz_view[2].w; }\n"
                   "        }\n"
                   "        if (revz_view[3].w > 0.0f) {\n"
                   "          float e3_ = rz_ - fma(revz_view[3].x, rw_, revz_view[3].y);\n"
                   "          if (abs(e3_) < abs(err_)) { err_ = e3_; bC_ = revz_view[3].z; bD_ = revz_view[3].w; }\n"
                   "        }\n"
                   "      }\n"
                   "      if (abs(err_) <= rt_) {\n"
                   "        float refined_ = fma(-0.5f, err_, fma(-bD_, rw_, bC_));\n"
                   "        if (refined_ > 0.0f && fma(-2.0f, refined_, rw_) == rz_) ro_ = refined_;\n"
                   "      }\n"
                   "    }\n"
                   "    gl_Position.z = ro_;\n"
                   "  } else {\n"
                   "    gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;\n"
                   "  }\n");
        } else {
            sp(&s, "  if (REVZ_RT != 0u) gl_Position.z = gl_Position.w - gl_Position.z;\n");
        }
    } else if (stage == STAGE_FRAGMENT) {
        int r = 0;
        for (int rt = 0; rt < 8; rt++) {
            uint32_t m = (c->omap_target >> (rt * 4)) & 0xF;
            if (!m) continue;
            int kind = key ? key->rt_kind[rt] : 0;
            const char *cv = RT_SINT(kind) ? "int" : RT_UINT(kind) ? "uint" : "";
            for (int comp = 0; comp < 4; comp++) {
                if (!(m & (1u << comp))) continue;
                if (dbg) {
                    if (comp == 3) sp(&s, "  c%d[%d] = %s(1.0f);\n", rt, comp, cv);
                    else sp(&s, "  c%d[%d] = %s(dbgv);\n", rt, comp, cv);
                } else if (r < 256 && c->reg_used[r]) {
                    if (kind == 0) sp(&s, "  c%d[%d] = as_f(r%d);\n", rt, comp, r);
                    // (narrow integer targets: the register's low bits, as NVIDIA's hardware stores them; Mali
                    // saturates wider values - the BC4 blocks drawn through RGBA16_UINT, SavageWindRecomp 9950b9e)
                    else if (kind == 5) sp(&s, "  c%d[%d] = r%d & 0xFFFFu;\n", rt, comp, r);
                    else if (kind == 6) sp(&s, "  c%d[%d] = r%d & 0xFFu;\n", rt, comp, r);
                    else if (kind == 7) sp(&s, "  c%d[%d] = int(r%d << 16) >> 16;\n", rt, comp, r);
                    else if (kind == 8) sp(&s, "  c%d[%d] = int(r%d << 24) >> 24;\n", rt, comp, r);
                    else sp(&s, "  c%d[%d] = %s(r%d);\n", rt, comp, cv, r);
                } else {
                    sp(&s, "  c%d[%d] = 0;\n", rt, comp);
                }
                r++;
            }
        }
        if (tint)
            sp(&s, "  if (ltint[0].w > 0.0f) { vec3 g = c0.rgb; float l = dot(g, vec3(0.299f, 0.587f, 0.114f));\n"
                   "    c0.rgb = mix(g, ltint[0].rgb * pow(l, ltint[1].w) + ltint[1].rgb * l, ltint[0].w); }\n");
        if (c->omap_depth) {
            if (c->reg_used[r + 1]) {
                if (!key || !key->revz) {
                    sp(&s, "  gl_FragDepth = as_f(r%d);\n", r + 1);
                } else if (info->reads_frag_z) {
                    sp(&s, "  if (REVZ_RT != 0u) { float d_ = as_f(r%d); gl_FragDepth = (d_ == (1.0f - gl_FragCoord.z)) ? gl_FragCoord.z : (1.0f - d_); } else { gl_FragDepth = as_f(r%d); }\n", r + 1, r + 1);
                } else {
                    sp(&s, "  gl_FragDepth = REVZ_RT != 0u ? (1.0f - as_f(r%d)) : as_f(r%d);\n", r + 1, r + 1);
                }
            } else {
                sp(&s, "  gl_FragDepth = gl_FragCoord.z;\n");
            }
        }
    }
    sp(&s, "}\n");
    if (any_branch && !c->structured && maxwell_state_ifchain) state_machine_fix(&s);
    info->msl = glsl_with_prelude(s.buf);  // (only the helpers it calls)
    info->attr_mask = c->in_attr_mask;
    info->out_mask = stage == STAGE_FRAGMENT ? c->omap_target : c->out_attr_mask;
    free(c->body.buf);
    free(c);
    return info;
}

// (MW_PERF_IPA) After an instruction's text (from at): a register it assigns, under any condition, no longer holds what
// ipa_w says; then the instruction's own mark. Every register write is spelled "r<n> = ..." (or a compound assignment)
// in the body. (gu-native 1df350c1)
static void ipa_w_track(Ctx *c, size_t at) {
    const char *b = c->body.buf, *e = b + c->body.len;
    for (const char *p = b + at; p < e; p++) {
        if (*p != 'r' || (p > b && id_char(p[-1]))) continue;
        const char *q = p + 1;
        int r = 0;
        while (q < e && *q >= '0' && *q <= '9' && r < 1000) r = r * 10 + (*q++ - '0');
        if (q == p + 1 || (q < e && id_char(*q))) continue;
        while (q < e && *q == ' ') q++;
        if (e - q < 3) continue;
        bool set = (q[0] == '=' && q[1] != '=') || (q[0] && strchr("+-*/%&|^", q[0]) && q[1] == '=') ||
                   ((q[0] == '<' || q[0] == '>') && q[1] == q[0] && q[2] == '=') || (q[0] == '+' && q[1] == '+') ||
                   (q[0] == '-' && q[1] == '-');
        if (set && r < 256) c->ipa_w[r] = 0;
    }
    if (c->ipa_w_reg >= 0) c->ipa_w[c->ipa_w_reg] = (uint8_t)c->ipa_w_mark;
}

// (MW_PERF_VSTRIM, gu-native 1df350c1) A GLSL vertex shader's outputs not in keep (its fragment shader's attr_mask)
// become plain variables: their math and stores are then dead code to the driver's compiler (and the tiler stores
// fewer varyings a vertex). Only those declarations change.
void maxwell_trim_outputs(ShaderInfo *vs, uint32_t keep) {
    if (!vs || !vs->msl || vs->stage != STAGE_VERTEX) return;
    for (int i = 0; i < 32; i++) {
        if (!(vs->out_mask & ~keep & (1u << i))) continue;
        char decl[64], var[24];
        int n = snprintf(decl, sizeof decl, "layout(location = %d) out vec4 v%d;\n", i, i);
        int m = snprintf(var, sizeof var, "vec4 v%d;\n", i);
        char *at = strstr(vs->msl, decl);
        if (!at) continue;
        memcpy(at, var, (size_t)m);
        memmove(at + m, at + n, strlen(at + n) + 1);
    }
}

ShaderInfo *maxwell_translate(const uint8_t *blob, size_t max_size, int stage, const ShaderKey *key) {
    return maxwell_translate_bounded(blob, max_size, 0, stage, key);
}

ShaderInfo *maxwell_translate_bounded(const uint8_t *blob, size_t max_size, size_t const_size, int stage, const ShaderKey *key) {
    ShaderInfo *info = calloc(1, sizeof *info);
    info->stage = stage;
    Ctx *c = calloc(1, sizeof *c);
    c->info = info;
    c->key = key;
    c->stage = stage;
    c->ipa_mode = -1;
    c->glsl = key && key->glsl;
    const uint8_t *sph = blob + 0x30;
    const uint8_t *code = blob + 0x80;
    if (stage != STAGE_COMPUTE)  // (CommonWord1 / 2: ShaderLocalMemoryLowSize / HighSize, bytes, 24 bits each)
        c->lmem_sph_bytes = (*(const uint32_t *)(sph + 4) & 0xFFFFFFu) + (*(const uint32_t *)(sph + 8) & 0xFFFFFFu);
    // compute programs have neither the 0x30-byte NVN header nor an SPH: code starts at the blob
    if (stage == STAGE_COMPUTE) code = blob;
    if (stage == STAGE_FRAGMENT) {
        c->omap_target = *(const uint32_t *)(sph + 0x48);
        c->omap_depth = (*(const uint32_t *)(sph + 0x4C) >> 1) & 1;
        // ImapGenericVector[32] (SPH 0x18): 2 bits per component of each generic input, 1 constant, 2 perspective,
        // 3 screen-linear. An input with a screen-linear component is noperspective (in practice all its used
        // components agree).
        for (int i = 0; i < 32; i++)
            for (int k = 0; k < 4; k++)
                if (((sph[0x18 + i] >> (k * 2)) & 3) == 3) c->noperspective_mask |= 1u << i;
    }
    // find the end: the last EXIT followed by self-branch padding, or max_size
    size_t n = (max_size - (code - blob)) / 8;
    if (n > 65536) n = 65536;
    size_t end = 0;
    for (size_t i = 0; i < n; i++) {
        uint64_t w = ((const uint64_t *)code)[i];
        if (i % 4 == 0) continue;
        if ((w & 0xfff0000000000000ull) == 0xe240000000000000ull && sbits(w, 20, 24) == -8 && end) break;  // bra self
        if (w == 0 && i > 4) break;
        end = i + 1;
    }
    c->code = code;
    c->ninsts = end;
    // collect branch targets (labels)
    uint8_t *label = calloc(end + 4, 1);
    label[1] = 1;
    bool any_branch = false;
    for (size_t i = 0; i < end; i++) {
        if (i % 4 == 0) continue;
        uint64_t w = ((const uint64_t *)code)[i];
        uint32_t pc = (uint32_t)(i * 8);
        bool is_flow = (w & 0xfff0000000000020ull) == 0xe240000000000000ull ||
                       (w & 0xfff0000000000020ull) == 0xe290000000000000ull ||
                       (w & 0xfff0000000000020ull) == 0xe2a0000000000000ull ||
                       (w & 0xfff0000000000020ull) == 0xe2b0000000000000ull;
        if (is_flow) {
            int64_t t = norm_target((int64_t)pc + 8 + sbits(w, 20, 24));
            if (t >= 0 && (size_t)(t / 8) < end) label[t / 8] = 1;
            any_branch = true;
        }
        if ((w & 0xfff0000000000000ull) == 0xe250000000000000ull) {  // BRX: any instruction may be a target
            any_branch = true;
            size_t hi = 0;
            // (maxwell_brx_window) a jump table's targets lie between the BRX and the join of the PBK / SSY pushed
            // before it - how the compiler emits switches. Labels everywhere else split the straight code that
            // follows into blocks the GPU's compiler can't schedule (Adreno: an SSAO pass 20 ms instead of ~1)
            bool table = maxwell_brx_window && c->glsl && max_size < 0x10000 &&
                         brx_table(c, (const uint64_t *)code, i, end, (const uint32_t *)(blob + max_size), const_size, label);
            if (maxwell_brx_window && !table)
                for (size_t k = i; k-- > 0;) {
                    if (k % 4 == 0) continue;
                    uint64_t wk = ((const uint64_t *)code)[k];
                    if ((wk & 0xfff0000000000020ull) != 0xe2a0000000000000ull && (wk & 0xfff0000000000020ull) != 0xe290000000000000ull)
                        continue;
                    int64_t t = norm_target((int64_t)k * 8 + 8 + sbits(wk, 20, 24));
                    if (t > (int64_t)pc && (size_t)(t / 8) < end) { hi = (size_t)(t / 8); break; }
                }
            if (table) {}
            else if (hi) for (size_t k = i + 1; k <= hi; k++) label[k] = 1;
            else memset(label, 1, end);
        }
        if ((w & 0xfff8000000000000ull) == 0xf0f8000000000000ull || (w & 0xfff0000000000000ull) == 0xe340000000000000ull ||
            (w & 0xfff0000000000000ull) == 0xe350000000000000ull)
            any_branch = true;
        (void)is_branch_target_op;
    }
    // translate
    bool dbg = maxwell_dbg_code && blob == maxwell_dbg_code && stage == STAGE_FRAGMENT;
    static int annotate = -1;
    if (annotate < 0) annotate = getenv("LARECOMP_SAVE_MSL") != NULL;
    c->branchy = any_branch;
    if (c->glsl && any_branch && maxwell_static_stacks) {
        c->flow_to = malloc(end * sizeof *c->flow_to + 4);
        c->static_stacks = c->flow_to && resolve_stacks(c, (const uint64_t *)code, end, c->flow_to);
    }
    uint32_t *us = NULL, *ue = NULL;  // (maxwell_structured) each instruction's text in the body
    if (c->static_stacks && maxwell_structured) {
        us = calloc(end + 1, sizeof *us);
        ue = calloc(end + 1, sizeof *ue);
    }
    bool ipa_fold = c->glsl && stage == STAGE_FRAGMENT && key && (key->perf & MW_PERF_IPA);
    for (size_t i = 0; i < end && !c->fail; i++) {
        if (i % 4 == 0) continue;
        uint32_t pc = (uint32_t)(i * 8);
        if (any_branch && label[i]) sp(&c->body, "  case %uu:\n", pc);
        if (label[i]) memset(c->ipa_w, 0, sizeof c->ipa_w);  // (reached from elsewhere too)
        if (us) us[i] = (uint32_t)c->body.len;
        if (annotate) sp(&c->body, "    // pc %x: %016llx\n", pc, (unsigned long long)((const uint64_t *)code)[i]);
        size_t ipa_at = c->body.len;
        c->ipa_w_reg = -1;
        emit_insn(c, ((const uint64_t *)code)[i], pc);
        if (ipa_fold) ipa_w_track(c, ipa_at);
        if (dbg && pc == maxwell_dbg_pc) {
            int rr = maxwell_dbg_reg % 1000, half = maxwell_dbg_reg / 1000;  // +1000: low f16, +2000: high f16
            c->reg_used[rr] = 1;
            if (half) sp(&c->body, c->glsl ? "    dbgv = unpackHalf2x16(r%d)[%d];\n" : "    dbgv = float(as_type<half2>(r%d)[%d]);\n", rr, half - 1);
            else sp(&c->body, "    dbgv = as_type<float>(r%d);\n", rr);
        }
        info->num_insts++;
        if (ue) ue[i] = (uint32_t)c->body.len;
    }
    g_sfail_line = 0;
    if (us && ue && !c->fail && !(maxwell_no_local_struct && c->uses_local))
        c->structured = structure(c, (const uint64_t *)code, end, label, us, ue);
    if (annotate && any_branch && c->glsl && !c->structured)
        sp(&c->body, "  // state machine: %s %d\n", !c->static_stacks ? "stacks unresolved" : !us ? "structuring off" :
           g_sfail_line ? "translate.c line" : "local memory", g_sfail_line);
    free(us);
    free(ue);
    free(label);
    free(c->flow_to);
    c->flow_to = NULL;
    if (c->fail) { free(c->body.buf); free(c); return info; }
    if (c->glsl) return glsl_finish(c, any_branch, dbg);

    // ---------------------------------------------------------- MSL source
    Str s = {0};
    sp(&s, "#include <metal_stdlib>\nusing namespace metal;\n");
    sp(&s, "static inline uint cbr(constant uint4 *cb, uint off) { return cb[off >> 4][(off >> 2) & 3]; }\n");
    sp(&s, "static inline uint bfe_u(uint v, uint ctl) { uint pos = ctl & 0xFFu, len = (ctl >> 8) & 0xFFu; if (len == 0u) return 0u; if (pos >= 32u) return 0u; return extract_bits(v, pos, min(len, 32u - pos)); }\n");
    sp(&s, "static inline uint bfe_s(uint v, uint ctl) { uint pos = ctl & 0xFFu, len = (ctl >> 8) & 0xFFu; if (len == 0u) return 0u; if (pos >= 32u) return (int(v) < 0) ? 0xFFFFFFFFu : 0u; return uint(extract_bits(int(v), pos, min(len, 32u - pos))); }\n");
    sp(&s, "static inline uint bfi(uint ins, uint ctl, uint base) { uint pos = ctl & 0xFFu, len = (ctl >> 8) & 0xFFu; if (len == 0u || pos >= 32u) return base; return insert_bits(base, ins, pos, min(len, 32u - pos)); }\n");
    sp(&s, "static inline float fswzadd(float a, float b, uint swz, uint lane) { uint m = (swz >> ((lane & 3u) * 2u)) & 3u; float ma = m == 1u ? -1.0f : (m == 3u ? 0.0f : 1.0f); float mb = m == 2u ? -1.0f : 1.0f; return a * ma + b * mb; }\n");
    sp(&s, "static inline uint2 rsc(uint2 c, float4 s) { return (s.x == 1.0f && s.y == 1.0f) ? c : uint2(floor((float2(c) + 0.5f) * s.xy)); }\n");
    sp(&s, "static inline float2 hx(uint v, uint swz) { if (swz == 1u) return float2(as_type<float>(v)); float2 h = float2(as_type<half2>(v)); return swz == 2u ? h.xx : swz == 3u ? h.yy : h; }\n");
    // merges on half2 lanes rather than with integer masks: on an M1 (macOS 15.0.1) the Metal compiler miscompiled
    // (old & 0xFFFF0000u) | lo in Link's body shader - the merged low half read back as a constant 512.0 and Link
    // rendered white. Same bits either way.
    sp(&s, "static inline uint hpack(float2 r, uint merge, uint old) { if (merge == 1u) return as_type<uint>(r.x); half2 o = as_type<half2>(old), n = half2(r); if (merge == 2u) o.x = n.x; else if (merge == 3u) o.y = n.y; else o = n; return as_type<uint>(o); }\n");
    sp(&s, "static inline uint prmt(uint a, uint b, uint sel) { uint r = 0; for (uint i = 0; i < 4; i++) { uint s = (sel >> (i * 4)) & 7u; uint byte = s < 4 ? (a >> (s * 8)) & 0xFFu : (b >> ((s - 4) * 8)) & 0xFFu; r |= byte << (i * 8); } return r; }\n");

    // inputs/outputs
    if (stage == STAGE_VERTEX) {
        sp(&s, "struct VIn {\n");
        for (int i = 0; i < 32; i++) {
            if (!(c->in_attr_mask & (1u << i))) continue;
            int kind = key ? key->attr_kind[i] : 0;
            sp(&s, "  %s4 a%d [[attribute(%d)]];\n", kind == 1 ? "int" : kind == 2 ? "uint" : "float", i, i);
        }
        sp(&s, "};\n");
        sp(&s, "struct VOut {\n  float4 pos [[position, invariant]];\n");  // depth pre-pass + EQUAL test needs identical positions
        for (int i = 0; i < 32; i++)
            if (c->out_attr_mask & (1u << i)) sp(&s, "  float4 v%d [[user(locn%d)]];\n", i, i);
        if (info->writes_point_size) sp(&s, "  float psize [[point_size]];\n");
        sp(&s, "};\n");
    } else if (stage == STAGE_FRAGMENT) {
        sp(&s, "struct FIn {\n  float4 pos [[position]];\n");
        for (int i = 0; i < 32; i++) {
            if (!(c->in_attr_mask & (1u << i))) continue;
            const char *interp = (c->flat_mask & (1u << i)) ? " [[flat]]" : (c->noperspective_mask & (1u << i)) ? " [[center_no_perspective]]" : "";
            sp(&s, "  float4 v%d [[user(locn%d)]]%s;\n", i, i, interp);
        }
        sp(&s, "};\n");
        sp(&s, "struct FOut {\n");
        for (int rt = 0; rt < 8; rt++) {
            if (!((c->omap_target >> (rt * 4)) & 0xF)) continue;
            int kind = key ? key->rt_kind[rt] : 0;
            sp(&s, "  %s4 c%d [[color(%d)]];\n", RT_SINT(kind) ? "int" : RT_UINT(kind) ? "uint" : "float", rt, rt);
        }
        if (c->omap_depth) { sp(&s, "  float depth [[depth(any)]];\n"); info->writes_depth = true; }
        sp(&s, "};\n");
    }

    // entry point
    Str args = {0};
    for (int i = 0; i < 18; i++)
        if (info->cbuf_mask & (1u << i)) sp(&args, ", constant uint4 *cb%d [[buffer(%d)]]", i, i);
    if (info->uses_gmem) {
        if (info->cbuf_mask & (1u << GMEM_BUFFER_INDEX)) {
            free(args.buf);
            args = (Str){0};  // (was a use after free + double free of args.buf)
            fail(c, "cbuf %d clashes with gmem", GMEM_BUFFER_INDEX);
        }
        sp(&args, ", device uchar *gmem [[buffer(%d)]]", GMEM_BUFFER_INDEX);
    }
    if (c->uses_rscale && stage != STAGE_VERTEX) {
        sp(&args, ", constant float4 *rscale [[buffer(18)]]");
        info->uses_rscale = true;
    }
    // Runtime highlight (e.g. golden unchecked pots): fragment shaders writing a float color target 0 get a
    // per-draw tint, float4 [0] = colour.rgb + strength, [1] = added glow.rgb (strength 0 = untouched).
    bool tint = stage == STAGE_FRAGMENT && !dbg && (c->omap_target & 0x7) == 0x7 && (!key || key->rt_kind[0] == 0);
    if (tint) {
        sp(&args, ", constant float4 *ltint [[buffer(19)]]");
        info->uses_tint = true;
    }
    for (int i = 0; i < info->ntex; i++) {
        ShaderTexture *t = &info->tex[i];
        const char *tn = tex_type_name(t->type);
        if (t->shadow) sp(&args, ", depth%s<float> t%d [[texture(%d)]], sampler s%d [[sampler(%d)]]", tn, i, i, i, i);
        else sp(&args, ", texture%s<float> t%d [[texture(%d)]], sampler s%d [[sampler(%d)]]", tn, i, i, i, i);
    }
    if (stage == STAGE_VERTEX) {
        sp(&s, "vertex VOut main0(VIn in [[stage_in]], uint vid [[vertex_id]], uint iid [[instance_id]]%s%s) {\n",
           (maxwell_dbg_vs && blob == maxwell_dbg_vs) ? ", device float4 *dbgout [[buffer(29)]]" : "",
           args.buf ? args.buf : "");
        sp(&s, "  VOut out = {};\n  out.pos = float4(0, 0, 0, 1);\n");
        for (int i = 0; i < 32; i++)
            if (c->out_attr_mask & (1u << i)) sp(&s, "  out.v%d = float4(0, 0, 0, 1);\n", i);
    } else if (stage == STAGE_FRAGMENT) {
        sp(&s, "fragment FOut main0(FIn in [[stage_in]], bool front_facing [[front_facing]]%s%s) {\n",
           c->uses_lane ? ", uint lane [[thread_index_in_simdgroup]]" : "", args.buf ? args.buf : "");
    } else {
        sp(&s, "kernel void main0(uint3 tid [[thread_position_in_threadgroup]], uint3 ctaid [[threadgroup_position_in_grid]]%s) {\n",
           args.buf ? args.buf : "");
    }
    free(args.buf);
    for (int i = 0; i < 256; i++)
        if (c->reg_used[i]) sp(&s, "  uint r%d = 0;\n", i);
    for (int i = 0; i < 7; i++)
        if (c->pred_used[i]) sp(&s, "  bool p%d = false;\n", i);
    if (c->uses_cc) sp(&s, "  uint cc = 0; bool ccz = false, ccs = false;\n");
    if (c->uses_local) sp(&s, "  const uint lmask_ = %uu; uint lmem[%u] = {};\n", lmem_words(c) - 1, lmem_words(c));
    if (c->uses_shared) sp(&s, "  threadgroup uint smem[%d];\n", SMEM_WORDS);
    if (dbg) sp(&s, maxwell_dbg_pc == 0xffffffffu ? "  float dbgv = 1.0f;\n" : "  float dbgv = -1.0f;\n");
    if (any_branch) {
        sp(&s, "  uint pc = 8u; uint ssy[16]; uint ssy_n = 0; uint pbk[16]; uint pbk_n = 0; uint pcnt[16]; uint pcnt_n = 0;\n");
        sp(&s, "  bool exit_now = false;\n");
        sp(&s, "  for (uint guard = 0; guard < 100000u; guard++) {\n  switch (pc) {\n");
        sp(&s, "%s", c->body.buf ? c->body.buf : "");
        sp(&s, "    exit_now = true; break;\n  default: exit_now = true; break;\n  }\n  if (exit_now) break;\n  }\n");
    } else {
        sp(&s, "  do {\n%s  } while (false);\n", c->body.buf ? c->body.buf : "");
    }
    if (stage == STAGE_VERTEX) {
        if (key && key->flip_y) sp(&s, "  out.pos.y = -out.pos.y;\n");
        if (key && key->flip_x) sp(&s, "  out.pos.x = -out.pos.x;\n");
        if (key && key->depth_minus_one) sp(&s, "  out.pos.z = (out.pos.z + out.pos.w) * 0.5f;\n");
        if (maxwell_dbg_vs && blob == maxwell_dbg_vs) sp(&s, "  if (iid < 64u && vid < 8u) { dbgout[iid * 8u + vid] = out.pos; dbgout[512u + iid * 8u + vid] = %s; }\n", (c->out_attr_mask & 2u) ? "out.v1" : "float4(0)");
        sp(&s, "  return out;\n}\n");
    } else if (stage == STAGE_FRAGMENT) {
        sp(&s, "  FOut o;\n");
        int r = 0;
        for (int rt = 0; rt < 8; rt++) {
            uint32_t m = (c->omap_target >> (rt * 4)) & 0xF;
            if (!m) continue;
            int kind = key ? key->rt_kind[rt] : 0;
            for (int comp = 0; comp < 4; comp++) {
                if (!(m & (1u << comp))) continue;
                if (dbg) {
                    sp(&s, comp == 3 ? "  o.c%d[%d] = 1.0f;\n" : "  o.c%d[%d] = dbgv;\n", rt, comp);
                } else if (r < 256 && c->reg_used[r]) {
                    if (kind == 0) sp(&s, "  o.c%d[%d] = as_type<float>(r%d);\n", rt, comp, r);
                    else sp(&s, "  o.c%d[%d] = r%d;\n", rt, comp, r);
                } else {
                    sp(&s, "  o.c%d[%d] = 0;\n", rt, comp);
                }
                r++;
            }
        }
        if (tint)
            sp(&s, "  if (ltint[0].w > 0.0f) { float3 g = o.c0.rgb; float l = dot(g, float3(0.299f, 0.587f, 0.114f));\n"
                   "    o.c0.rgb = mix(g, ltint[0].rgb * pow(l, ltint[1].w) + ltint[1].rgb * l, ltint[0].w); }\n");
        if (c->omap_depth) {
            if (c->reg_used[r + 1]) sp(&s, "  o.depth = as_type<float>(r%d);\n", r + 1);
            else sp(&s, "  o.depth = in.pos.z;\n");
        }
        sp(&s, "  return o;\n}\n");
    } else {
        sp(&s, "  return;\n}\n");
    }
    info->msl = s.buf;
    info->attr_mask = c->in_attr_mask;
    info->out_mask = stage == STAGE_FRAGMENT ? c->omap_target : c->out_attr_mask;
    free(c->body.buf);
    free(c);
    return info;
}

void maxwell_free(ShaderInfo *s) {
    if (!s) return;
    free(s->msl);
    free(s);
}

void maxwell_disassemble(const uint8_t *code, size_t max_size, int stage, void *file) {
    (void)code; (void)max_size; (void)stage; (void)file;
}
