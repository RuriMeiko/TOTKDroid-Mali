// SPIR-V Inspector for Lossless.dll compute modules + .npuflow v1 FP16 weight container.
// Pure C, zero external dependencies, safe for both Android ARM64 runtime and Linux host CLI.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// ---- Lossless.dll SPIR-V classification ----
typedef enum {
    LSFG_MOD_INVALID = 0,
    LSFG_MOD_PURE_CONV_NPU = 1,    // Pure spatial/temporal 2D conv / pooling -> 100% MDLA NNAPI compatible
    LSFG_MOD_DYNAMIC_WARP_GPU = 2, // Dynamic UV warp / GridSample or subgroup-dependent -> keep on Mali GPU
} LsfgModClass;

typedef struct {
    uint32_t module_id;
    uint32_t spirv_version;
    uint32_t bound;
    uint32_t local_size[3];
    uint32_t n_sampled_images;
    uint32_t n_storage_images;
    uint32_t n_samplers;
    uint32_t n_ubos;
    uint32_t n_const_f16;
    uint32_t n_const_f32;
    uint32_t n_const_composites;
    uint32_t n_image_sample;
    uint32_t n_image_fetch;
    uint32_t n_image_gather;
    uint32_t n_image_write;
    uint32_t n_fmul;
    uint32_t n_fadd;
    uint32_t n_dot;
    uint32_t n_ext_inst;
    uint32_t n_subgroup_ops;
    bool has_fp16_cap;
    bool uses_dynamic_uv_warp;
    float weight_abs_max;
    double weight_l1_sum;
    LsfgModClass classification;
    char reason[96];
} LsfgSpvReport;

bool lsfg_spv_analyze_module(uint32_t module_id, const uint32_t *words, size_t nwords, LsfgSpvReport *out);
const char *lsfg_spv_class_name(LsfgModClass c);

// ---- .npuflow v1 FP16 weight blob contract (shared by C runtime & Python distiller) ----
#define NPU_FLOW_MAGIC          0x4655504Eu  // "NPUF" little-endian
#define NPU_FLOW_VERSION        1u
#define NPU_JOINT_ARCH_V1       1u

// Exact layer dimensions for NpuJointNet v1 (all MDLA-native FP16 ops):
//   Fine stem  : f_conv1 (8->16 3x3), f_dw1 (16 3x3)
//   Coarse pyr : avgpool2x2 -> c_conv1 (8->16 3x3), c_dw1 (16 3x3), c_proj (16->8 1x1) -> resize_bilinear
//   Fusion/head: concat(16+8=24) -> fuse_conv (24->16 3x3), head_conv (16->8 1x1)
#define NPU_J1_IN_C             8u
#define NPU_J1_MID_C            16u
#define NPU_J1_COARSE_OUT_C     8u
#define NPU_J1_FUSE_IN_C        24u
#define NPU_J1_OUT_C            8u

#define NPU_J1_F_CONV1_W        (NPU_J1_MID_C * 3u * 3u * NPU_J1_IN_C)        // 1152
#define NPU_J1_F_CONV1_B        (NPU_J1_MID_C)                                // 16
#define NPU_J1_F_DW1_W          (1u * 3u * 3u * NPU_J1_MID_C)                 // 144
#define NPU_J1_F_DW1_B          (NPU_J1_MID_C)                                // 16
#define NPU_J1_C_CONV1_W        (NPU_J1_MID_C * 3u * 3u * NPU_J1_IN_C)        // 1152
#define NPU_J1_C_CONV1_B        (NPU_J1_MID_C)                                // 16
#define NPU_J1_C_DW1_W          (1u * 3u * 3u * NPU_J1_MID_C)                 // 144
#define NPU_J1_C_DW1_B          (NPU_J1_MID_C)                                // 16
#define NPU_J1_C_PROJ_W         (NPU_J1_COARSE_OUT_C * 1u * 1u * NPU_J1_MID_C)// 128
#define NPU_J1_C_PROJ_B         (NPU_J1_COARSE_OUT_C)                         // 8
#define NPU_J1_FUSE_W           (NPU_J1_MID_C * 3u * 3u * NPU_J1_FUSE_IN_C)   // 3456
#define NPU_J1_FUSE_B           (NPU_J1_MID_C)                                // 16
#define NPU_J1_HEAD_W           (NPU_J1_OUT_C * 1u * 1u * NPU_J1_MID_C)       // 128
#define NPU_J1_HEAD_B           (NPU_J1_OUT_C)                                // 8

#define NPU_JOINT_V1_TOTAL_FP16 ( \
    NPU_J1_F_CONV1_W + NPU_J1_F_CONV1_B + \
    NPU_J1_F_DW1_W   + NPU_J1_F_DW1_B   + \
    NPU_J1_C_CONV1_W + NPU_J1_C_CONV1_B + \
    NPU_J1_C_DW1_W   + NPU_J1_C_DW1_B   + \
    NPU_J1_C_PROJ_W  + NPU_J1_C_PROJ_B  + \
    NPU_J1_FUSE_W    + NPU_J1_FUSE_B    + \
    NPU_J1_HEAD_W    + NPU_J1_HEAD_B)  // 6400 FP16 values = 12800 bytes

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t arch_id;
    uint32_t num_fp16_weights;
    uint32_t crc32;
    uint32_t flags;        // bit 0: distilled from Lossless.dll, bit 1: analytical calibrated
    float flow_gain;       // scale multiplier applied to output flow channels in shader
    float sr_gain;         // default NPU-SR detail gain
} NpuFlowHeader;

uint32_t npu_flow_crc32(const void *data, size_t len);
bool npu_flow_weights_save(const char *path, const NpuFlowHeader *hdr, const uint16_t *fp16_weights, size_t count);
bool npu_flow_weights_load(const char *path, NpuFlowHeader *hdr_out, uint16_t *fp16_out, size_t expected_count,
                           char *err, size_t err_sz);

#ifdef __cplusplus
}
#endif
