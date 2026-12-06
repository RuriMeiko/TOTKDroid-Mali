// SPIR-V Analyzer for Lossless.dll FP16 compute shaders + .npuflow v1 weight I/O.
#include "lsfg_spv_inspect.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define SPV_MAGIC                  0x07230203u
#define SPV_OP_EXECUTION_MODE      16u
#define SPV_OP_CAPABILITY          17u
#define SPV_OP_TYPE_FLOAT          22u
#define SPV_OP_TYPE_VECTOR         23u
#define SPV_OP_TYPE_IMAGE          25u
#define SPV_OP_TYPE_SAMPLER        26u
#define SPV_OP_TYPE_SAMPLED_IMAGE  27u
#define SPV_OP_TYPE_STRUCT         30u
#define SPV_OP_TYPE_POINTER        32u
#define SPV_OP_CONSTANT            43u
#define SPV_OP_CONSTANT_COMPOSITE  44u
#define SPV_OP_VARIABLE            59u
#define SPV_OP_DECORATE            71u
#define SPV_OP_IMAGE_SAMPLE_IMPL   87u
#define SPV_OP_IMAGE_SAMPLE_EXPL   88u
#define SPV_OP_IMAGE_FETCH         95u
#define SPV_OP_IMAGE_GATHER        96u
#define SPV_OP_IMAGE_READ          98u
#define SPV_OP_IMAGE_WRITE         99u
#define SPV_OP_FADD                129u
#define SPV_OP_FMUL                133u
#define SPV_OP_DOT                 148u
#define SPV_OP_EXT_INST            12u
#define SPV_OP_GROUP_NON_UNIFORM_0 332u
#define SPV_OP_GROUP_NON_UNIFORM_1 364u

#define SPV_CAP_FLOAT16            9u
#define SPV_EXEC_LOCAL_SIZE        17u
#define SPV_STORAGE_UNIFORM_CONST  0u
#define SPV_STORAGE_UNIFORM        2u

static float spv_f16_to_f32(uint16_t h) {
    uint32_t sign = ((uint32_t)(h & 0x8000u)) << 16;
    uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x03FFu;
    uint32_t u;
    if (exp == 0) {
        if (mant == 0) {
            u = sign;
        } else {
            exp = 127 - 14;
            while ((mant & 0x0400u) == 0) { mant <<= 1; exp--; }
            mant &= 0x03FFu;
            u = sign | (exp << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        u = sign | 0x7F800000u | (mant << 13);
    } else {
        u = sign | ((exp + 127 - 15) << 23) | (mant << 13);
    }
    float f;
    memcpy(&f, &u, sizeof f);
    return f;
}

enum {
    TY_NONE = 0,
    TY_F16 = 1,
    TY_F32 = 2,
    TY_SAMPLED_IMAGE = 3,
    TY_STORAGE_IMAGE = 4,
    TY_SAMPLER = 5,
    TY_STRUCT = 6,
    TY_PTR_SAMPLED_IMG = 7,
    TY_PTR_STORAGE_IMG = 8,
    TY_PTR_SAMPLER = 9,
    TY_PTR_UBO = 10,
};

static bool is_known_warp_module_id(uint32_t id) {
    // From runtime/nvn/vulkan/lsfg/lsfg_chain.c:
    // 256: generate (full-res flow warp + synthesis)
    // 280: gamma[0] & delta[0] (warps feature history by coarse prev motion)
    // 281: delta[5] (warps features by prev gamma + delta motion)
    // 285, 289, 297: motion refinement/accumulation reading coarse flow + edge sampler
    return id == 256u || id == 280u || id == 281u || id == 285u || id == 289u || id == 297u;
}

bool lsfg_spv_analyze_module(uint32_t module_id, const uint32_t *words, size_t nwords, LsfgSpvReport *out) {
    if (!out) return false;
    memset(out, 0, sizeof *out);
    out->module_id = module_id;
    out->classification = LSFG_MOD_INVALID;
    if (!words || nwords < 5 || words[0] != SPV_MAGIC) {
        snprintf(out->reason, sizeof out->reason, "invalid SPIR-V header");
        return false;
    }
    out->spirv_version = words[1];
    out->bound = words[3];

    // Track basic type IDs & image-sample-derived value IDs (for dynamic UV warp detection).
    uint32_t cap = out->bound;
    if (cap > 65536u) cap = 65536u;
    uint8_t *ty_kind = cap ? (uint8_t *)calloc(cap, 1) : NULL;
    uint8_t *from_img = cap ? (uint8_t *)calloc(cap, 1) : NULL;
    if (cap && (!ty_kind || !from_img)) {
        free(ty_kind);
        free(from_img);
        snprintf(out->reason, sizeof out->reason, "oom");
        return false;
    }

    size_t pos = 5;
    while (pos < nwords) {
        uint32_t w0 = words[pos];
        uint32_t len = w0 >> 16;
        uint32_t op = w0 & 0xFFFFu;
        if (len == 0 || pos + len > nwords) {
            free(ty_kind);
            free(from_img);
            snprintf(out->reason, sizeof out->reason, "truncated instruction at word %zu", pos);
            return false;
        }
        const uint32_t *inst = words + pos;

        switch (op) {
        case SPV_OP_CAPABILITY:
            if (len >= 2 && inst[1] == SPV_CAP_FLOAT16) out->has_fp16_cap = true;
            break;
        case SPV_OP_EXECUTION_MODE:
            if (len >= 6 && inst[2] == SPV_EXEC_LOCAL_SIZE) {
                out->local_size[0] = inst[3];
                out->local_size[1] = inst[4];
                out->local_size[2] = inst[5];
            }
            break;
        case SPV_OP_TYPE_FLOAT:
            if (len >= 3 && inst[1] < cap) {
                if (inst[2] == 16u) ty_kind[inst[1]] = TY_F16;
                else if (inst[2] == 32u) ty_kind[inst[1]] = TY_F32;
            }
            break;
        case SPV_OP_TYPE_IMAGE:
            if (len >= 8 && inst[1] < cap) {
                // OpTypeImage ResultId SampledType Dim Depth Arrayed MS Sampled ImageFormat
                // Sampled == 1 -> sampled image, Sampled == 2 -> storage image
                if (inst[7] == 1u) ty_kind[inst[1]] = TY_SAMPLED_IMAGE;
                else if (inst[7] == 2u) ty_kind[inst[1]] = TY_STORAGE_IMAGE;
            }
            break;
        case SPV_OP_TYPE_SAMPLER:
            if (len >= 2 && inst[1] < cap) ty_kind[inst[1]] = TY_SAMPLER;
            break;
        case SPV_OP_TYPE_SAMPLED_IMAGE:
            if (len >= 3 && inst[1] < cap) ty_kind[inst[1]] = TY_SAMPLED_IMAGE;
            break;
        case SPV_OP_TYPE_STRUCT:
            if (len >= 2 && inst[1] < cap) ty_kind[inst[1]] = TY_STRUCT;
            break;
        case SPV_OP_TYPE_POINTER:
            if (len >= 4 && inst[1] < cap && inst[3] < cap) {
                uint32_t sc = inst[2];
                uint8_t base = ty_kind[inst[3]];
                if (sc == SPV_STORAGE_UNIFORM_CONST) {
                    if (base == TY_SAMPLED_IMAGE) ty_kind[inst[1]] = TY_PTR_SAMPLED_IMG;
                    else if (base == TY_STORAGE_IMAGE) ty_kind[inst[1]] = TY_PTR_STORAGE_IMG;
                    else if (base == TY_SAMPLER) ty_kind[inst[1]] = TY_PTR_SAMPLER;
                } else if (sc == SPV_STORAGE_UNIFORM && base == TY_STRUCT) {
                    ty_kind[inst[1]] = TY_PTR_UBO;
                }
            }
            break;
        case SPV_OP_VARIABLE:
            if (len >= 4 && inst[1] < cap) {
                uint8_t pk = ty_kind[inst[1]];
                if (pk == TY_PTR_SAMPLED_IMG) out->n_sampled_images++;
                else if (pk == TY_PTR_STORAGE_IMG) out->n_storage_images++;
                else if (pk == TY_PTR_SAMPLER) out->n_samplers++;
                else if (pk == TY_PTR_UBO) out->n_ubos++;
            }
            break;
        case SPV_OP_CONSTANT:
            if (len >= 4 && inst[1] < cap) {
                uint8_t tk = ty_kind[inst[1]];
                if (tk == TY_F16) {
                    out->n_const_f16++;
                    float v = fabsf(spv_f16_to_f32((uint16_t)(inst[3] & 0xFFFFu)));
                    if (isfinite(v)) {
                        if (v > out->weight_abs_max) out->weight_abs_max = v;
                        out->weight_l1_sum += (double)v;
                    }
                } else if (tk == TY_F32) {
                    out->n_const_f32++;
                    float vf;
                    memcpy(&vf, &inst[3], sizeof vf);
                    float v = fabsf(vf);
                    if (isfinite(v)) {
                        if (v > out->weight_abs_max) out->weight_abs_max = v;
                        out->weight_l1_sum += (double)v;
                    }
                }
            }
            break;
        case SPV_OP_CONSTANT_COMPOSITE:
            out->n_const_composites++;
            break;
        case SPV_OP_IMAGE_SAMPLE_IMPL:
        case SPV_OP_IMAGE_SAMPLE_EXPL:
            out->n_image_sample++;
            // OpImageSample* ResultType ResultId SampledImage Coordinate ...
            if (len >= 5) {
                if (inst[4] < cap && from_img[inst[4]]) out->uses_dynamic_uv_warp = true;
                if (inst[2] < cap) from_img[inst[2]] = 1u;
            }
            break;
        case SPV_OP_IMAGE_FETCH:
        case SPV_OP_IMAGE_READ:
            out->n_image_fetch++;
            if (len >= 5) {
                if (inst[4] < cap && from_img[inst[4]]) out->uses_dynamic_uv_warp = true;
                if (inst[2] < cap) from_img[inst[2]] = 1u;
            }
            break;
        case SPV_OP_IMAGE_GATHER:
            out->n_image_gather++;
            if (len >= 5) {
                if (inst[4] < cap && from_img[inst[4]]) out->uses_dynamic_uv_warp = true;
                if (inst[2] < cap) from_img[inst[2]] = 1u;
            }
            break;
        case SPV_OP_IMAGE_WRITE:
            out->n_image_write++;
            break;
        case SPV_OP_FMUL:
            out->n_fmul++;
            goto propagate_taint;
        case SPV_OP_FADD:
            out->n_fadd++;
            goto propagate_taint;
        case SPV_OP_DOT:
            out->n_dot++;
            goto propagate_taint;
        case SPV_OP_EXT_INST:
            out->n_ext_inst++;
            goto propagate_taint;
        default:
            if (op >= SPV_OP_GROUP_NON_UNIFORM_0 && op <= SPV_OP_GROUP_NON_UNIFORM_1) {
                out->n_subgroup_ops++;
            }
        propagate_taint:
            // Conservative dataflow taint from image sample/fetch results to coordinates (catches dependent texture warps).
            if (len >= 4 && op >= 60u && op != SPV_OP_DECORATE && op != SPV_OP_IMAGE_WRITE) {
                uint32_t res_id = inst[2];
                if (res_id < cap) {
                    for (uint32_t k = 3; k < len; k++) {
                        if (inst[k] < cap && from_img[inst[k]]) {
                            from_img[res_id] = 1u;
                            break;
                        }
                    }
                }
            }
            break;
        }
        pos += len;
    }

    free(ty_kind);
    free(from_img);

    if (out->uses_dynamic_uv_warp || is_known_warp_module_id(module_id) || out->n_subgroup_ops > 0) {
        out->classification = LSFG_MOD_DYNAMIC_WARP_GPU;
        if (out->uses_dynamic_uv_warp)
            snprintf(out->reason, sizeof out->reason, "dependent UV sample (GridSample warp, not in NNAPI FL8)");
        else if (out->n_subgroup_ops > 0)
            snprintf(out->reason, sizeof out->reason, "uses %u subgroup ops", out->n_subgroup_ops);
        else
            snprintf(out->reason, sizeof out->reason, "LSFG warp/motion-refinement pass (id %u)", module_id);
    } else {
        out->classification = LSFG_MOD_PURE_CONV_NPU;
        snprintf(out->reason, sizeof out->reason, "pure static-offset CNN (%u f16 + %u f32 consts, %u MAC ops)",
                 out->n_const_f16, out->n_const_f32, out->n_fmul + out->n_dot);
    }
    return true;
}

const char *lsfg_spv_class_name(LsfgModClass c) {
    switch (c) {
    case LSFG_MOD_PURE_CONV_NPU: return "PURE_CONV_NPU";
    case LSFG_MOD_DYNAMIC_WARP_GPU: return "DYNAMIC_WARP_GPU";
    default: return "INVALID";
    }
}

uint32_t npu_flow_crc32(const void *data, size_t len) {
    const uint8_t *p = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) {
        crc ^= (uint32_t)p[i];
        for (int b = 0; b < 8; b++) {
            uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
            crc = (crc >> 1) ^ (0xEDB88320u & mask);
        }
    }
    return ~crc;
}

bool npu_flow_weights_save(const char *path, const NpuFlowHeader *hdr, const uint16_t *fp16_weights, size_t count) {
    if (!path || !hdr || !fp16_weights || count == 0) return false;
    NpuFlowHeader h = *hdr;
    h.magic = NPU_FLOW_MAGIC;
    h.version = NPU_FLOW_VERSION;
    h.num_fp16_weights = (uint32_t)count;
    h.crc32 = npu_flow_crc32(fp16_weights, count * sizeof(uint16_t));
    FILE *f = fopen(path, "wb");
    if (!f) return false;
    bool ok = fwrite(&h, sizeof h, 1, f) == 1 &&
              fwrite(fp16_weights, sizeof(uint16_t), count, f) == count;
    if (fclose(f) != 0) ok = false;
    return ok;
}

bool npu_flow_weights_load(const char *path, NpuFlowHeader *hdr_out, uint16_t *fp16_out, size_t expected_count,
                           char *err, size_t err_sz) {
    if (err && err_sz) err[0] = 0;
    if (!path || !hdr_out || !fp16_out || expected_count == 0) {
        if (err && err_sz) snprintf(err, err_sz, "invalid arguments");
        return false;
    }
    FILE *f = fopen(path, "rb");
    if (!f) {
        if (err && err_sz) snprintf(err, err_sz, "cannot open %s", path);
        return false;
    }
    NpuFlowHeader h;
    if (fread(&h, sizeof h, 1, f) != 1) {
        fclose(f);
        if (err && err_sz) snprintf(err, err_sz, "truncated header");
        return false;
    }
    if (h.magic != NPU_FLOW_MAGIC || h.version != NPU_FLOW_VERSION ||
        (h.arch_id != NPU_JOINT_ARCH_V1 && h.arch_id != NPU_JOINT_ARCH_V2)) {
        fclose(f);
        if (err && err_sz) snprintf(err, err_sz, "bad magic/version/arch (0x%x v%u a%u)", h.magic, h.version, h.arch_id);
        return false;
    }
    if (h.num_fp16_weights != expected_count) {
        fclose(f);
        if (err && err_sz) snprintf(err, err_sz, "weight count mismatch (%u vs %zu)", h.num_fp16_weights, expected_count);
        return false;
    }
    if (fread(fp16_out, sizeof(uint16_t), expected_count, f) != expected_count) {
        fclose(f);
        if (err && err_sz) snprintf(err, err_sz, "truncated weight payload");
        return false;
    }
    fclose(f);
    uint32_t got_crc = npu_flow_crc32(fp16_out, expected_count * sizeof(uint16_t));
    if (got_crc != h.crc32) {
        if (err && err_sz) snprintf(err, err_sz, "CRC32 mismatch (0x%08x vs 0x%08x)", got_crc, h.crc32);
        return false;
    }
    *hdr_out = h;
    return true;
}
