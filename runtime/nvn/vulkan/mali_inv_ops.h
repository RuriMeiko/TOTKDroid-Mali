#pragma once
// Mali non-coherent heap invalidation ring-buffer & copy-mode GcBack range cancellation helpers.
// Shared between runtime/nvn/vulkan/exec.c and host tests (tools/test_pool_finalize_safety.c).
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t lo, hi, seq;
} MaliInv;

// Computes the inward-aligned range of whole cache-line atoms [cancel_lo, cancel_hi) strictly inside
// [off_lo, off_hi). Rounding INWARD guarantees a sub-atom unaligned pool boundary never discards
// GPU->CPU invalidations belonging to a live neighbor pool sharing the same atom.
static inline void mali_inv_inward_atoms(uint64_t off_lo, uint64_t off_hi, uint64_t atom,
                                         uint64_t *cancel_lo_out, uint64_t *cancel_hi_out) {
    uint64_t a = atom ? atom : 64;
    uint64_t clo = (off_lo > UINT64_MAX - (a - 1)) ? (off_lo & ~(a - 1)) : ((off_lo + a - 1) & ~(a - 1));
    uint64_t chi = off_hi & ~(a - 1);
    *cancel_lo_out = clo;
    *cancel_hi_out = chi;
}

// Removes [cancel_lo, cancel_hi) from every pending entry in ring[0..cap-1] (bounded by *head..*tail).
// Also checks raw [raw_lo, raw_hi) for *max_seq_out so unaligned boundary atoms still contribute to GPU wait.
// Partial overlaps are trimmed; middle overlaps split into two surviving entries [lo, cancel_lo) and
// [cancel_hi, hi) with the original seq so neighboring surviving pools never lose GPU->CPU invalidations.
static inline void mali_inv_cancel_range_ex(
    MaliInv *ring,
    int cap,
    int *head,
    int *tail,
    uint64_t raw_lo,
    uint64_t raw_hi,
    uint64_t cancel_lo,
    uint64_t cancel_hi,
    MaliInv *scratch,
    uint64_t *max_seq_out,
    MaliInv *overflow_out,
    int overflow_cap,
    int *noverflow_out) {
    if (noverflow_out) *noverflow_out = 0;
    if (!ring || cap < 2 || !head || !tail || !scratch || raw_lo >= raw_hi) return;

    int out = 0;
    int ov = 0;
    int max_keep = cap - 1;
    uint64_t max_seq = max_seq_out ? *max_seq_out : 0;

    for (int idx = *head; idx != *tail; idx = (idx + 1) % cap) {
        MaliInv it = ring[idx];
        if (it.lo >= it.hi) continue;
        // Any overlap with the raw finalized pool records seq so GPU work finishes before pool reuse.
        if (it.lo < raw_hi && raw_lo < it.hi && it.seq > max_seq)
            max_seq = it.seq;
        // Only trim/cancel whole atoms strictly inside the finalized pool.
        if (cancel_lo >= cancel_hi || it.lo >= cancel_hi || cancel_lo >= it.hi) {
            if (out < max_keep) scratch[out++] = it;
            else if (overflow_out && ov < overflow_cap) overflow_out[ov++] = it;
            continue;
        }
        if (cancel_lo <= it.lo && cancel_hi >= it.hi) {
            continue;
        } else if (cancel_lo <= it.lo) {
            MaliInv right = {cancel_hi, it.hi, it.seq};
            if (right.lo < right.hi) {
                if (out < max_keep) scratch[out++] = right;
                else if (overflow_out && ov < overflow_cap) overflow_out[ov++] = right;
            }
        } else if (cancel_hi >= it.hi) {
            MaliInv left = {it.lo, cancel_lo, it.seq};
            if (left.lo < left.hi) {
                if (out < max_keep) scratch[out++] = left;
                else if (overflow_out && ov < overflow_cap) overflow_out[ov++] = left;
            }
        } else {
            MaliInv left = {it.lo, cancel_lo, it.seq};
            MaliInv right = {cancel_hi, it.hi, it.seq};
            if (out < max_keep) scratch[out++] = left;
            else if (overflow_out && ov < overflow_cap) overflow_out[ov++] = left;
            if (out < max_keep) scratch[out++] = right;
            else if (overflow_out && ov < overflow_cap) overflow_out[ov++] = right;
        }
    }

    for (int i = 0; i < out; i++) ring[i] = scratch[i];
    *head = 0;
    *tail = out;
    if (max_seq_out) *max_seq_out = max_seq;
    if (noverflow_out) *noverflow_out = ov;
}

static inline void mali_inv_cancel_range(
    MaliInv *ring,
    int cap,
    int *head,
    int *tail,
    uint64_t inv_lo,
    uint64_t inv_hi,
    MaliInv *scratch,
    uint64_t *max_seq_out,
    MaliInv *overflow_out,
    int overflow_cap,
    int *noverflow_out) {
    mali_inv_cancel_range_ex(ring, cap, head, tail, inv_lo, inv_hi, inv_lo, inv_hi,
                             scratch, max_seq_out, overflow_out, overflow_cap, noverflow_out);
}
