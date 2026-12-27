// The large draws that sample a colour target they write, on Turnip (exec.c resolve_feedback): which of them read a copy.
// A shrine has about two such draws a frame, its floor, and needs the copies; the open world has at least SNAP_LARGE_MAX
// in every frame, 24 full-screen copies that cost an Adreno 740 its frame rate (#218). So a frame that reaches the
// limit ends the copies, until SNAP_LARGE_CALM frames in a row stay below it.
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum { SNAP_LARGE_MAX = 8, SNAP_LARGE_CALM = 30 };

typedef struct {
    uint64_t frame;  // the frame `draws` counts
    int draws;       // such draws in it, copied or not
    int calm;        // frames in a row below the limit, while busy
    bool busy;       // too many a frame: no copies
} SnapLarge;

// Before each candidate draw: closes the frames since the last one. adapt false: only the limit per frame (as 0.5.6-0.5.8).
// True: this draw may read copies.
static inline bool snap_large_may_copy(SnapLarge *s, uint64_t frame, bool adapt) {
    if (frame != s->frame) {
        uint64_t quiet = frame - s->frame - 1;  // (frames without one)
        if (s->draws >= SNAP_LARGE_MAX) s->busy = true, s->calm = 0;
        else if (s->busy) s->calm++;
        if (s->busy) {
            if (quiet >= (uint64_t)(SNAP_LARGE_CALM - s->calm)) s->calm = SNAP_LARGE_CALM;
            else s->calm += (int)quiet;
            if (s->calm >= SNAP_LARGE_CALM) s->busy = false, s->calm = 0;
        }
        s->frame = frame, s->draws = 0;
    }
    return !(adapt && s->busy) && s->draws < SNAP_LARGE_MAX;
}

// Once for each draw that does sample a colour target it writes
static inline void snap_large_count(SnapLarge *s) { if (s->draws < SNAP_LARGE_MAX) s->draws++; }
