// Host CLI & ASan/UBSan self-test for inspecting Lossless.dll SPIR-V modules
// and testing .npuflow v1 FP16 weight files.
//
// Build:
//   gcc -O2 -Wall -Wextra -Werror -fsanitize=address,undefined tools/inspect_lossless_dll.c
//       runtime/nvn/vulkan/lsfg/lsfg_dll.c runtime/npu/lsfg_spv_inspect.c -lm -o /dev/shm/inspect_dll_test
// Usage:
//   inspect_dll_test --selftest
//   inspect_dll_test /path/to/Lossless.dll
#include "../runtime/npu/lsfg_spv_inspect.h"
#include "../runtime/nvn/vulkan/lsfg/lsfg.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int emit(uint32_t *buf, int n, uint32_t op, int count, const uint32_t *args) {
    buf[n++] = ((uint32_t)(count + 1) << 16) | (op & 0xFFFFu);
    for (int i = 0; i < count; i++) buf[n++] = args[i];
    return n;
}

static int run_selftest(void) {
    // 1. Construct a synthetic pure-CNN FP16 SPIR-V shader (alpha-like)
    uint32_t spv_conv[128];
    int n = 0;
    spv_conv[n++] = 0x07230203u; // SPIR-V magic
    spv_conv[n++] = 0x00010300u; // v1.3
    spv_conv[n++] = 0;
    spv_conv[n++] = 32;          // bound
    spv_conv[n++] = 0;
    { uint32_t a[] = {9}; n = emit(spv_conv, n, 17, 1, a); }             // OpCapability Float16
    { uint32_t a[] = {1, 17, 8, 8, 1}; n = emit(spv_conv, n, 16, 5, a); } // LocalSize 8x8x1
    { uint32_t a[] = {2, 16}; n = emit(spv_conv, n, 22, 2, a); }          // %2 = OpTypeFloat 16
    { uint32_t a[] = {3, 2, 1, 0, 0, 0, 1, 0}; n = emit(spv_conv, n, 25, 8, a); } // %3 = SampledImage
    { uint32_t a[] = {4, 2, 1, 0, 0, 0, 2, 0}; n = emit(spv_conv, n, 25, 8, a); } // %4 = StorageImage
    { uint32_t a[] = {5, 0, 3}; n = emit(spv_conv, n, 32, 3, a); }        // %5 = Ptr UniformConstant SampledImage
    { uint32_t a[] = {6, 0, 4}; n = emit(spv_conv, n, 32, 3, a); }        // %6 = Ptr UniformConstant StorageImage
    { uint32_t a[] = {5, 7, 0}; n = emit(spv_conv, n, 59, 3, a); }        // %7 = Var SampledImage
    { uint32_t a[] = {6, 8, 0}; n = emit(spv_conv, n, 59, 3, a); }        // %8 = Var StorageImage
    { uint32_t a[] = {2, 9, 0x3C00u}; n = emit(spv_conv, n, 43, 3, a); }  // %9 = 1.0hf
    { uint32_t a[] = {2, 10, 0xB800u}; n = emit(spv_conv, n, 43, 3, a); } // %10 = -0.5hf
    { uint32_t a[] = {2, 12, 7, 11}; n = emit(spv_conv, n, 88, 4, a); }   // %12 = OpImageSampleExplicitLod(%7, %11)
    { uint32_t a[] = {2, 13, 12, 9}; n = emit(spv_conv, n, 133, 4, a); }  // %13 = FMul(%12, %9)
    { uint32_t a[] = {2, 14, 13, 10}; n = emit(spv_conv, n, 129, 4, a); } // %14 = FAdd(%13, %10)
    { uint32_t a[] = {8, 11, 14}; n = emit(spv_conv, n, 99, 3, a); }      // OpImageWrite

    LsfgSpvReport r_conv;
    if (!lsfg_spv_analyze_module(290, spv_conv, (size_t)n, &r_conv)) {
        fprintf(stderr, "FAIL: pure conv parse failed\n");
        return 1;
    }
    if (r_conv.classification != LSFG_MOD_PURE_CONV_NPU || !r_conv.has_fp16_cap ||
        r_conv.n_const_f16 != 2 || r_conv.n_sampled_images != 1 || r_conv.n_storage_images != 1 ||
        r_conv.local_size[0] != 8 || r_conv.local_size[1] != 8 ||
        r_conv.weight_abs_max < 0.99f || r_conv.weight_abs_max > 1.01f) {
        fprintf(stderr, "FAIL: unexpected pure conv report (cls=%d f16=%u max=%.3f)\n",
                (int)r_conv.classification, r_conv.n_const_f16, r_conv.weight_abs_max);
        return 1;
    }

    // 2. Construct a synthetic dynamic UV warp shader (samples motion, adds to UV, samples again!)
    uint32_t spv_warp[128];
    memcpy(spv_warp, spv_conv, (size_t)n * sizeof(uint32_t));
    int nw = n;
    { uint32_t a[] = {2, 15, 7, 14}; nw = emit(spv_warp, nw, 88, 4, a); } // %15 = Sample(%7, uv=%14 derived from %12!)
    LsfgSpvReport r_warp;
    if (!lsfg_spv_analyze_module(291, spv_warp, (size_t)nw, &r_warp)) {
        fprintf(stderr, "FAIL: warp parse failed\n");
        return 1;
    }
    if (r_warp.classification != LSFG_MOD_DYNAMIC_WARP_GPU || !r_warp.uses_dynamic_uv_warp) {
        fprintf(stderr, "FAIL: warp shader not classified as DYNAMIC_WARP_GPU\n");
        return 1;
    }

    // 3. Reject corrupted SPIR-V
    uint32_t bad[4] = {0x12345678u, 0, 0, 0};
    LsfgSpvReport r_bad;
    if (lsfg_spv_analyze_module(999, bad, 4, &r_bad)) {
        fprintf(stderr, "FAIL: bad SPIR-V accepted\n");
        return 1;
    }

    // 4. Test .npuflow save/load & CRC tamper rejection
    uint16_t *w = (uint16_t *)calloc(NPU_JOINT_V1_TOTAL_FP16, sizeof(uint16_t));
    uint16_t *w2 = (uint16_t *)calloc(NPU_JOINT_V1_TOTAL_FP16, sizeof(uint16_t));
    if (!w || !w2) return 1;
    for (size_t i = 0; i < NPU_JOINT_V1_TOTAL_FP16; i++) w[i] = (uint16_t)(0x3800u ^ (i * 17u & 0x03FFu));

    const char *tmp = "/dev/shm/npu_flow_selftest.bin";
    NpuFlowHeader hdr = {
        .magic = NPU_FLOW_MAGIC, .version = NPU_FLOW_VERSION, .arch_id = NPU_JOINT_ARCH_V1,
        .num_fp16_weights = NPU_JOINT_V1_TOTAL_FP16, .flags = 2u, .flow_gain = 1.0f, .sr_gain = 0.35f,
    };
    if (!npu_flow_weights_save(tmp, &hdr, w, NPU_JOINT_V1_TOTAL_FP16)) {
        fprintf(stderr, "FAIL: save .npuflow failed\n");
        free(w); free(w2);
        return 1;
    }
    NpuFlowHeader hdr2;
    char err[128];
    if (!npu_flow_weights_load(tmp, &hdr2, w2, NPU_JOINT_V1_TOTAL_FP16, err, sizeof err) ||
        memcmp(w, w2, NPU_JOINT_V1_TOTAL_FP16 * sizeof(uint16_t)) != 0) {
        fprintf(stderr, "FAIL: load .npuflow failed: %s\n", err);
        remove(tmp); free(w); free(w2);
        return 1;
    }
    // Flip 1 byte in weight payload -> must reject via CRC32!
    FILE *f = fopen(tmp, "r+b");
    if (f) {
        fseek(f, (long)sizeof(NpuFlowHeader) + 10, SEEK_SET);
        uint8_t b = 0;
        if (fread(&b, 1, 1, f) == 1) {
            fseek(f, (long)sizeof(NpuFlowHeader) + 10, SEEK_SET);
            b ^= 0xFFu;
            fwrite(&b, 1, 1, f);
        }
        fclose(f);
    }
    if (npu_flow_weights_load(tmp, &hdr2, w2, NPU_JOINT_V1_TOTAL_FP16, err, sizeof err)) {
        fprintf(stderr, "FAIL: tampered .npuflow was not rejected!\n");
        remove(tmp); free(w); free(w2);
        return 1;
    }
    remove(tmp);
    free(w);
    free(w2);
    printf("[inspect-lossless-dll selftest] ALL PASS (pure_conv=NPU, warp=GPU, npuflow_crc=OK)\n");
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s --selftest | <path/to/Lossless.dll>\n", argv[0]);
        return 2;
    }
    if (!strcmp(argv[1], "--selftest")) return run_selftest();

    lsfg_modules mods;
    int r = lsfg_dll_load(argv[1], &mods);
    if (r != LSFG_OK) {
        fprintf(stderr, "Failed to load %s: %s\n", argv[1], lsfg_status_name(r));
        return 1;
    }
    int n_npu = 0, n_gpu = 0;
    printf("ID   Class             Local     TEX STO UBO  F16C  F32C  SMP  MAC  Note\n");
    for (int i = 0; i < mods.n; i++) {
        LsfgSpvReport rep;
        lsfg_spv_analyze_module(mods.m[i].id, mods.m[i].words, mods.m[i].nwords, &rep);
        if (rep.classification == LSFG_MOD_PURE_CONV_NPU) n_npu++;
        else n_gpu++;
        printf("%-4u %-17s %2ux%-2ux%-2u  %2u  %2u  %2u  %4u  %4u  %3u  %4u %s\n",
               rep.module_id, lsfg_spv_class_name(rep.classification),
               rep.local_size[0], rep.local_size[1], rep.local_size[2],
               rep.n_sampled_images, rep.n_storage_images, rep.n_ubos,
               rep.n_const_f16, rep.n_const_f32, rep.n_image_sample,
               rep.n_fmul + rep.n_dot, rep.reason);
    }
    printf("\nSummary: %d/%d modules PURE_CONV_NPU, %d/%d DYNAMIC_WARP_GPU\n",
           n_npu, mods.n, n_gpu, mods.n);
    lsfg_modules_free(&mods);
    return 0;
}
