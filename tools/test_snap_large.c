// Which large draws read copies of their own targets (runtime/nvn/vulkan/snap_large.h, #218), without a GPU:
//   cc -std=gnu11 -Wall -Wextra tools/test_snap_large.c -o test_snap_large && ./test_snap_large
#include <stdio.h>
#include "../runtime/nvn/vulkan/snap_large.h"

static int fails, checks;
#define CHECK(c, ...) do { checks++; if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static int frame(SnapLarge *s, uint64_t f, int draws, bool adapt) {  // copies made in a frame of that many draws
    int copies = 0;
    for (int i = 0; i < draws; i++) {
        copies += snap_large_may_copy(s, f, adapt);
        snap_large_count(s);
    }
    return copies;
}

int main(void) {
    SnapLarge s = {0};
    uint64_t f = 1;
    // a shrine: every draw copied, in every frame
    for (; f < 200; f++) { int n = frame(&s, f, 2, true); CHECK(n == 2, "shrine frame %llu: %d", (unsigned long long)f, n); }
    // one below the limit: still all of them
    for (; f < 300; f++) { int n = frame(&s, f, 7, true); CHECK(n == 7, "7 draws, frame %llu: %d", (unsigned long long)f, n); }
    // the open world: one frame of copies, then none
    CHECK(frame(&s, f++, 40, true) == 8, "first world frame");
    for (; f < 500; f++) { int n = frame(&s, f, 40, true); CHECK(n == 0, "world frame %llu: %d", (unsigned long long)f, n); }
    // the camera at the sky for less than CALM frames: no copies come back
    for (int i = 0; i < SNAP_LARGE_CALM - 1; i++) CHECK(frame(&s, f++, 3, true) == 0, "short calm %d", i);
    CHECK(frame(&s, f++, 40, true) == 0, "world again");
    // exactly the limit in the world keeps it off
    for (int i = 0; i < 50; i++) CHECK(frame(&s, f++, 8, true) == 0, "8 draws %d", i);
    // into a shrine: copies back after CALM frames, for good
    int back = 0;
    while (back < 100 && !frame(&s, f, 2, true)) back++, f++;
    CHECK(back == SNAP_LARGE_CALM, "back after %d frames", back);
    for (int i = 0; i < 50; i++) CHECK(frame(&s, ++f, 2, true) == 2, "shrine after the world %d", i);
    // a loading screen (no such draw for long) does it too, whatever its length
    for (uint64_t gap = 1; gap < 5000000000ull; gap = gap * 3 + 1) {
        s = (SnapLarge){0}, f = 10;
        frame(&s, f, 40, true), frame(&s, f + 1, 40, true);
        int n = frame(&s, f + 2 + gap, 2, true);
        CHECK(n == (gap >= SNAP_LARGE_CALM ? 2 : 0), "gap %llu: %d", (unsigned long long)gap, n);
    }
    // =1: eight a frame, always
    s = (SnapLarge){0};
    for (f = 1; f < 100; f++) { int n = frame(&s, f, 40, false); CHECK(n == 8, "forced, frame %llu: %d", (unsigned long long)f, n); }
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
