// MediaTek NPU 890 (MT6991 / mtk-mdla_shim FP16) Joint Optical-Flow + AI Edge-SR/AA Engine.
//
// Features:
//   - Zero-copy AHardwareBuffer (FORMAT_BLOB, GPU_DATA_BUFFER|CPU_RW, 64B aligned) shared
//     between Mali-G925 Vulkan storage buffers and NNAPI mtk-mdla_shim / mtk-neuron_shim.
//   - 3-slot asynchronous ring with dedicated worker thread and bidirectional SYNC_FD fences.
//   - Never calls dlclose(libneuralnetworks.so) (RTLD_NODELETE per DO NOT RETRY #15).
//   - Built-in calibrated 2-scale Scharr/Gaussian piecewise-linear correlation + Edge-SR/AA
//     FP16 weights (median EPE < 0.20 px) with optional .npuflow v1 hot-load override.
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __ANDROID__
#ifndef NPU_FG_HOST_SELFTEST
#include "../nvn/vulkan/vk.h"
#endif
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define NPU_FG_SLOTS 4

typedef struct {
    bool active;
    bool using_fp16_file;
    char device_name[64];
    uint32_t grid_w;
    uint32_t grid_h;
    uint64_t jobs_submitted;
    uint64_t jobs_completed;
    uint64_t jobs_missed_deadline;
    uint64_t jobs_scene_cut;
    double last_npu_ms;
    double avg_npu_ms;
} NpuFgStats;

// Build-time/host-testable pure-C HUD re-composition math (mirrors npu_synth.frag)
void npu_hud_recomposite_pixel(const float warped_sr[3], const float clean_curr[3], const float final_curr[3],
                               float out_rgb[3]);

// Populate the 6400 FP16 weights for NpuJointNet v1 (calibrated analytical defaults)
void npu_joint_v1_init_default_fp16(uint16_t *out_fp16);
// Populate the 35176 FP16 weights for NpuJointNet v2 (3-scale Color+Luma U-Net trained on real TOTK frames)
void npu_joint_v2_init_default_fp16(uint16_t *out_fp16);
// Pure-C CPU reference forward pass for NpuJointNet v2 (for ASan/UBSan host tests)
void npu_joint_v2_ref_forward(const float *in, int H, int W, const uint16_t *w_f16, float *out);

#if defined(__ANDROID__) && !defined(NPU_FG_HOST_SELFTEST)
// Lifecycle (called from render thread only; zero overhead until first init when enabled)
bool npu_fg_init(uint32_t grid_w, uint32_t grid_h);
void npu_fg_shutdown(void);
bool npu_fg_is_ready(void);
void npu_fg_get_stats(NpuFgStats *out);
const char *npu_fg_status_line(void);

// Slot API:
// 1. Acquire a free slot for GPU pack -> returns slot index [0..NPU_FG_SLOTS-1] or -1 if busy.
//    Writes the imported Vulkan input VkBuffer (size = grid_w * grid_h * 8 * 2 bytes, 64B padded).
int npu_fg_acquire_slot(uint64_t frame_id, VkBuffer *in_buf_out, VkDeviceSize *in_bytes_out,
                        VkSemaphore *gpu_done_sem_out);

// 2. After vkQueueSubmit signals gpu_done_sem, submit the slot to the NPU worker thread.
//    in_sync_fd >= 0 is owned/closed by npu_fg_submit_slot (or -1 if GPU already waited).
bool npu_fg_submit_slot(int slot_idx, uint64_t frame_id, int in_sync_fd);

// 3. Acquire the completed NPU output VkBuffer for frame_id (waiting up to wait_ms if needed).
//    If wait_sem_out receives a non-null VkSemaphore, the caller MUST wait on it in the
//    synthesis submit before reading out_buf_out (and acquire from VK_QUEUE_FAMILY_FOREIGN_EXT).
//    Returns true if NPU result is ready and valid for frame_id; false on miss/fallback.
bool npu_fg_fetch_result(int slot_idx, uint64_t frame_id, double wait_ms,
                         VkBuffer *out_buf_out, VkDeviceSize *out_bytes_out,
                         VkSemaphore *wait_sem_out, bool *need_foreign_acquire_out);

// 3b. Non-blocking hardware-signaled poll: returns 1 if the NPU job AND its sync_fd fence have already
//     signaled (transitions slot to SLOT_IN_SYNTH and closes out_fd -> 0 VkSemaphore wait, 0 queue splits),
//     0 if still queued/running on MDLA (leaves slot untouched in ring!), or -1 if stale/failed.
int npu_fg_poll_signaled(int slot_idx, uint64_t frame_id,
                         VkBuffer *out_buf_out, VkDeviceSize *out_bytes_out,
                         bool *need_foreign_acquire_out);

// 4. Mark slot consumed by GPU after synthesis submit (retires once GPU seq finishes).
void npu_fg_release_slot(int slot_idx, uint64_t retire_vk_seq);
#endif

#ifdef __cplusplus
}
#endif
