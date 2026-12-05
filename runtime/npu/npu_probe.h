// Opt-in OPPO Find X8 (MT6991 / MediaTek NPU 890) Live Silicon Probe &
// Zero-Copy Optical-Flow CNN Micro-Benchmark.
//
// Activated strictly by LARECOMP_NPU_PROBE=1 (zero runtime overhead when unset).
// Runs in a detached one-shot worker thread concurrently with live Mali-G925
// TOTK rendering, logging structured [npu-probe] lines to stderr / game.log.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// One-shot trigger: if LARECOMP_NPU_PROBE=1, spawns the detached probe thread
// once and returns immediately. Zero overhead after the first check when unset.
void npu_probe_maybe_run(void);

// Per-frame convenience hook: calls npu_probe_maybe_run() once when
// frame >= trigger_frame (default 1600, overridable via LARECOMP_NPU_PROBE_FRAME).
void npu_probe_on_frame(uint64_t frame);

#ifdef __cplusplus
}
#endif
