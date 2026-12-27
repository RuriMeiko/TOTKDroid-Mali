#include <math.h>
#include <stdio.h>
#include <string.h>

#include "nvn/vulkan/ui_shadow_align.h"

static int g_checks;
#define CHECK(cond) do { g_checks++; if (!(cond)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #cond); return 1; } } while (0)

int main(void) {
    const float g = 1.2361f;
    UiTextShadowRing ring = {0};

    float sh_f[64];
    memset(sh_f, 0, sizeof sh_f);
    sh_f[8] = 0.25f;
    sh_f[11] = 0.30f;
    sh_f[13] = 0.17f;
    sh_f[15] = -0.4259f;
    sh_f[23] = 1.0f;
    CHECK(ui_text_shadow_match_cbuf(0x100, sh_f));
    CHECK(!ui_text_shadow_match_cbuf(0x80, sh_f));
    CHECK(!ui_text_shadow_match_cbuf(0x200, sh_f));
    sh_f[13] = -0.17f;
    CHECK(!ui_text_shadow_match_cbuf(0x100, sh_f));
    sh_f[13] = 0.17f;
    CHECK(ui_text_shadow_fs(0xa8f8133c589f63d1ull) && ui_text_shadow_fs(0x71e00f0f7ae905c2ull));
    CHECK(!ui_text_shadow_fs(0xaa23c00593bd3652ull) && !ui_text_shadow_fs(0x7234786660b77508ull));

    // (a) The shadow's centre past a HUD limit, its text's origin not: the shadow comes back to its text
    float gpu_ubo1[64];
    memcpy(gpu_ubo1, sh_f, sizeof gpu_ubo1);
    for (int i = 8; i < 12; i++) gpu_ubo1[i] /= g;
    gpu_ubo1[11] += (g - 1.0f) / g;
    ui_text_shadow_record(&ring, 900, 10, 50, gpu_ubo1, sh_f, gpu_ubo1[11], gpu_ubo1[15], g);
    int n = ui_text_shadow_reconcile(&ring, 900, 10, 51, 0.1510f, -0.4259f, 0.1510f / g, -0.4259f, g);
    CHECK(n == 1);
    CHECK(fabsf(gpu_ubo1[11] - (sh_f[11] / g)) < 1e-5f);
    CHECK(fabsf(gpu_ubo1[15] - sh_f[15]) < 1e-5f);

    // (b) A wide text at the top left: its origin moved to the edge, its shadow's centre still inside the middle
    float sh_hud[64];
    memset(sh_hud, 0, sizeof sh_hud);
    sh_hud[8] = 0.80f;
    sh_hud[11] = -0.507f;
    sh_hud[13] = 0.193f;
    sh_hud[15] = 0.7241f;
    sh_hud[23] = 1.0f;
    float gpu_ubo2[64];
    memcpy(gpu_ubo2, sh_hud, sizeof gpu_ubo2);
    for (int i = 8; i < 12; i++) gpu_ubo2[i] /= g;
    ui_text_shadow_record(&ring, 1320, 20, 100, gpu_ubo2, sh_hud, gpu_ubo2[11], gpu_ubo2[15], g);
    float dx_hud = -960.0f * (g - 1.0f);
    float m3_hud = (-0.9240f / g) + dx_hud / (960.0f * g);
    n = ui_text_shadow_reconcile(&ring, 1320, 20, 101, -0.9240f, 0.7241f, m3_hud, 0.7241f, g);
    CHECK(n == 1);
    CHECK(fabsf(gpu_ubo2[11] - (sh_hud[11] / g + dx_hud / (960.0f * g))) < 1e-5f);

    // (c) A shadow drawn in two passes at one place: both go up (740 units) and right with the text
    float sh_clk[64];
    memset(sh_clk, 0, sizeof sh_clk);
    sh_clk[8] = 0.16f;
    sh_clk[11] = 0.43f;
    sh_clk[13] = 0.11f;
    sh_clk[15] = -0.7685f;
    sh_clk[23] = 1.0f;
    float gpu_c1[64], gpu_c2[64];
    memcpy(gpu_c1, sh_clk, sizeof gpu_c1);
    memcpy(gpu_c2, sh_clk, sizeof gpu_c2);
    for (int i = 8; i < 12; i++) { gpu_c1[i] /= g; gpu_c2[i] /= g; }
    ui_text_shadow_record(&ring, 1320, 20, 120, gpu_c1, sh_clk, gpu_c1[11], gpu_c1[15], g);
    ui_text_shadow_record(&ring, 1320, 20, 121, gpu_c2, sh_clk, gpu_c2[11], gpu_c2[15], g);
    float dx_r = 960.0f * (g - 1.0f), dy_top = 740.0f;
    float m3_clk = (0.4875f / g) + dx_r / (960.0f * g);
    float m7_clk = -0.7685f + dy_top / 540.0f;
    n = ui_text_shadow_reconcile(&ring, 1320, 20, 122, 0.4875f, -0.7685f, m3_clk, m7_clk, g);
    CHECK(n == 2);
    CHECK(fabsf(gpu_c1[11] - (sh_clk[11] / g + dx_r / (960.0f * g))) < 1e-5f);
    CHECK(fabsf(gpu_c1[15] - (sh_clk[15] + dy_top / 540.0f)) < 1e-5f);
    CHECK(fabsf(gpu_c2[11] - gpu_c1[11]) < 1e-5f && fabsf(gpu_c2[15] - gpu_c1[15]) < 1e-5f);

    // (c2) shadow A, shadow B, text A, text B (the clock and the temperature, in reach of each other): each text takes
    // its own shadow only
    float sh_a[64], sh_b[64], gpu_a[64], gpu_b[64];
    memset(sh_a, 0, sizeof sh_a);
    sh_a[8] = 0.10f; sh_a[11] = 0.55f; sh_a[13] = 0.08f; sh_a[15] = -0.7685f; sh_a[23] = 1.0f;
    memcpy(sh_b, sh_a, sizeof sh_b);
    sh_b[11] = 0.70f;
    memcpy(gpu_a, sh_a, sizeof gpu_a);
    memcpy(gpu_b, sh_b, sizeof gpu_b);
    ui_text_shadow_record(&ring, 1330, 21, 130, gpu_a, sh_a, gpu_a[11], gpu_a[15], 1.0f);
    ui_text_shadow_record(&ring, 1330, 21, 131, gpu_b, sh_b, gpu_b[11], gpu_b[15], 1.0f);
    CHECK(ui_text_shadow_reconcile(&ring, 1330, 21, 132, 0.52f, -0.7685f, 0.52f, -0.7685f + 1.0f, 1.0f) == 1);
    CHECK(fabsf(gpu_a[15] - (sh_a[15] + 1.0f)) < 1e-5f && gpu_b[15] == sh_b[15]);
    CHECK(ui_text_shadow_reconcile(&ring, 1330, 21, 133, 0.67f, -0.7685f, 0.67f, -0.7685f + 0.5f, 1.0f) == 1);
    CHECK(fabsf(gpu_b[15] - (sh_b[15] + 0.5f)) < 1e-5f && fabsf(gpu_a[15] - (sh_a[15] + 1.0f)) < 1e-5f);

    // (c3) 16:9 with the touch controls: the shadow's centre left of HUD_TOP_X (430) and not moved, its text right of it
    // and moved up 740 units
    float sh_t[64], gpu_t[64];
    memset(sh_t, 0, sizeof sh_t);
    sh_t[8] = 0.12f; sh_t[11] = 420.0f / 960.0f; sh_t[13] = 0.08f; sh_t[15] = -415.0f / 540.0f; sh_t[23] = 1.0f;
    memcpy(gpu_t, sh_t, sizeof gpu_t);
    ui_text_shadow_record(&ring, 1340, 22, 140, gpu_t, sh_t, gpu_t[11], gpu_t[15], 1.0f);
    float ty = -415.0f / 540.0f;
    CHECK(ui_text_shadow_reconcile(&ring, 1340, 22, 141, 440.0f / 960.0f, ty, 440.0f / 960.0f, ty + 740.0f / 540.0f, 1.0f) == 1);
    CHECK(fabsf(gpu_t[15] - (sh_t[15] + 740.0f / 540.0f)) < 1e-5f && gpu_t[11] == sh_t[11]);

    // (d) wide_map_on() (m[3] = f[3]): shadow narrows around f[3], not around 0
    float sh_map[64], gpu_map[64];
    memset(sh_map, 0, sizeof sh_map);
    sh_map[8] = 0.20f; sh_map[11] = 0.60f; sh_map[13] = 0.10f; sh_map[15] = 0.20f; sh_map[23] = 1.0f;
    memcpy(gpu_map, sh_map, sizeof gpu_map);
    for (int i = 8; i < 12; i++) gpu_map[i] /= g;
    ui_text_shadow_record(&ring, 1400, 30, 200, gpu_map, sh_map, gpu_map[11], gpu_map[15], g);
    n = ui_text_shadow_reconcile(&ring, 1400, 30, 201, 0.50f, 0.20f, 0.50f, 0.20f, g);
    CHECK(n == 1);
    float expect_map_m11 = 0.50f + (0.60f - 0.50f) / g;
    CHECK(fabsf(gpu_map[11] - expect_map_m11) < 1e-5f);

    // (e) Stale pending_seq / frame / draw gap / spatially far text must not touch shadow
    float gpu_stale[64];
    memcpy(gpu_stale, sh_map, sizeof gpu_stale);
    float orig11 = gpu_stale[11];
    ui_text_shadow_record(&ring, 1500, 40, 300, gpu_stale, sh_map, orig11, gpu_stale[15], g);
    CHECK(ui_text_shadow_reconcile(&ring, 1500, 41, 301, 0.50f, 0.20f, 0.90f, 0.20f, g) == 0);
    CHECK(ui_text_shadow_reconcile(&ring, 1501, 40, 301, 0.50f, 0.20f, 0.90f, 0.20f, g) == 0);
    CHECK(ui_text_shadow_reconcile(&ring, 1500, 40, 310, 0.50f, 0.20f, 0.90f, 0.20f, g) == 0);
    CHECK(ui_text_shadow_reconcile(&ring, 1500, 40, 301, -0.80f, -0.80f, -0.80f, -0.80f, g) == 0);
    CHECK(gpu_stale[11] == orig11);

    printf("test_ui_shadow_align: PASS (%d checks)\n", g_checks);
    return 0;
}
