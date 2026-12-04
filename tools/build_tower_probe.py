#!/usr/bin/env python3
"""Out-of-tree builder and analyzer for the Trạm Quan Sát dual-ROI deferred probe.

Builds an out-of-tree diagnostic `probe.so` (never mutating `runtime/` on disk)
that uses `roi_save_done()` (deferred readback after `vk_completed_seq() >= seq`,
no mid-frame `renderer_flush()`) to capture both Trạm Quan Sát flicker ROIs:
  - Event 1 (offset +3115 around f4664): 480x216 box (58, 7, 212, 71)
  - Event 2 (offset +6113..+6114 around f7662-7663): 480x216 box (310, 38, 404, 92)

Also provides `--analyze <pass-crop.tsv> <pass-crop.bin> <frame>` to compare
`frame-1`, `frame`, and `frame+1` per pass and pinpoint the first divergent pass.
"""

from __future__ import annotations

import argparse
from collections import defaultdict
import hashlib
import json
from pathlib import Path
import shlex
import shutil
import subprocess as sp
import sys


REPO_ROOT = Path(__file__).resolve().parents[1]
DEFAULT_CXX_DIR = REPO_ROOT / "android/totkrecompandroid/app/.cxx/Debug/25161n66/arm64-v8a"
DEFAULT_OUT_DIR = REPO_ROOT / "android/out/tower-probe"

ROI_C_TEMPLATE = r"""
#define ROI_SLOTS 8
#define ROI_SLOT_SIZE (24u << 20)

typedef struct {
    TexBackend *b;
    uint32_t layer, lvl;
} RoiAtt;

typedef struct {
    VkBuffer buf;
    VmaAllocation mem;
    char *ptr;
    uint32_t used;
    uint64_t seq;
    uint64_t file_base;
} RoiSlot;

static RoiAtt roi_att[3];
static uint64_t roi_frame = UINT64_MAX;
static uint32_t roi_no;
static RoiSlot roi_slots[ROI_SLOTS];
static int roi_cur_slot;
static int roi_drain_slot;
static uint64_t roi_stream_base;
static uint64_t roi_written_bytes;
static FILE *roi_meta, *roi_data;
static bool roi_init_tried;
static uint64_t roi_w1_a = __WIN1_A__ULL, roi_w1_b = __WIN1_B__ULL;
static uint64_t roi_w2_a = __WIN2_A__ULL, roi_w2_b = __WIN2_B__ULL;
static bool roi_wins_parsed;

static void roi_parse_win_env(const char *name, uint64_t *a, uint64_t *b) {
    const char *v = getenv(name);
    if (!v || !*v) return;
    unsigned long long x = 0, y = 0;
    if (sscanf(v, "%llu-%llu", &x, &y) == 2 && x <= y) {
        *a = (uint64_t)x;
        *b = (uint64_t)y;
    } else if (sscanf(v, "%llu", &x) == 1) {
        *a = (uint64_t)x;
        *b = (uint64_t)x;
    }
}

static void roi_ensure_wins(void) {
    if (roi_wins_parsed) return;
    roi_wins_parsed = true;
    roi_parse_win_env("LARECOMP_PROBE_WIN1", &roi_w1_a, &roi_w1_b);
    roi_parse_win_env("LARECOMP_PROBE_WIN2", &roi_w2_a, &roi_w2_b);
}

static int roi_frame_event(uint64_t frame) {
    roi_ensure_wins();
    if (frame >= roi_w1_a && frame <= roi_w1_b) return 1;
    if (frame >= roi_w2_a && frame <= roi_w2_b) return 2;
    return 0;
}

static bool roi_should_drain(uint64_t frame) {
    roi_ensure_wins();
    if (roi_frame_event(frame)) return true;
    if (frame > roi_w1_b && frame <= roi_w1_b + 300) return true;
    if (frame > roi_w2_b && frame <= roi_w2_b + 300) return true;
    return false;
}

static void roi_ensure_init(void) {
    if (roi_init_tried) return;
    roi_init_tried = true;
    const char *dbg = getenv("LARECOMP_DEBUG_DIR");
    if (!dbg || !*dbg) return;
    char path[1024];
    snprintf(path, sizeof path, "%s/pass-crop.tsv", dbg);
    roi_meta = fopen(path, "wb");
    snprintf(path, sizeof path, "%s/pass-crop.bin", dbg);
    roi_data = fopen(path, "wb");
    if (!roi_meta || !roi_data) return;
    for (int i = 0; i < ROI_SLOTS; i++) {
        VkBufferCreateInfo bi = {.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                               .size = ROI_SLOT_SIZE,
                               .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
        VmaAllocationCreateInfo ai = {
            .usage = VMA_MEMORY_USAGE_AUTO_PREFER_HOST,
            .flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT,
            .requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT};
        VmaAllocationInfo info;
        VK_CHECK(vmaCreateBuffer(g_vk.vma, &bi, &ai, &roi_slots[i].buf, &roi_slots[i].mem, &info));
        roi_slots[i].ptr = (char *)info.pMappedData;
    }
    roi_ensure_wins();
    LOG("[probe] dual-ROI deferred probe ready: win1=%llu-%llu win2=%llu-%llu slots=%d (%u MiB)\n",
        (unsigned long long)roi_w1_a, (unsigned long long)roi_w1_b,
        (unsigned long long)roi_w2_a, (unsigned long long)roi_w2_b,
        ROI_SLOTS, (unsigned)(ROI_SLOT_SIZE >> 20));
}

static void roi_drain_completed(void) {
    if (!roi_data || !roi_meta) return;
    uint64_t done = vk_completed_seq();
    uint64_t flushed_bytes = 0;
    int flushed_slots = 0;
    while (roi_slots[roi_drain_slot].used > 0 && roi_slots[roi_drain_slot].seq > 0 &&
           done >= roi_slots[roi_drain_slot].seq) {
        RoiSlot *s = &roi_slots[roi_drain_slot];
        fwrite(s->ptr, 1, s->used, roi_data);
        roi_written_bytes += s->used;
        flushed_bytes += s->used;
        flushed_slots++;
        s->used = 0;
        s->seq = 0;
        s->file_base = 0;
        roi_drain_slot = (roi_drain_slot + 1) % ROI_SLOTS;
    }
    if (flushed_slots) {
        fflush(roi_data);
        fflush(roi_meta);
        LOG("[probe] roi_save_done: slots=%d bytes=%llu total=%llu done_seq=%llu\n",
            flushed_slots, (unsigned long long)flushed_bytes,
            (unsigned long long)roi_written_bytes, (unsigned long long)done);
    }
}

static void roi_seal_active_slot(void) {
    RoiSlot *s = &roi_slots[roi_cur_slot];
    if (s->used == 0) return;
    if (s->seq == 0) s->seq = vk_pending_seq();
    roi_stream_base += s->used;
    int next = (roi_cur_slot + 1) % ROI_SLOTS;
    if (roi_slots[next].used == 0) {
        roi_cur_slot = next;
        roi_slots[roi_cur_slot].file_base = roi_stream_base;
    }
}

static void roi_save_done(void) {
    if (!roi_init_tried) return;
    roi_seal_active_slot();
    roi_drain_completed();
}

static void roi_begin_frame(uint64_t frame) {
    if (roi_frame == frame) return;
    roi_no = 0;
    roi_frame = frame;
}

static void roi_compute_box(int evt, uint32_t w, uint32_t h,
                            uint32_t *ox, uint32_t *oy, uint32_t *ow, uint32_t *oh) {
    uint32_t x0, y0, x1, y1;
    if (evt == 1) {
        x0 = (w * 58u) / 480u;
        y0 = (h * 7u) / 216u;
        x1 = (w * 212u) / 480u;
        y1 = (h * 71u) / 216u;
    } else {
        x0 = (w * 310u) / 480u;
        y0 = (h * 38u) / 216u;
        x1 = (w * 404u) / 480u;
        y1 = (h * 92u) / 216u;
    }
    if (x0 >= w) x0 = w ? w - 1 : 0;
    if (y0 >= h) y0 = h ? h - 1 : 0;
    if (x1 > w) x1 = w;
    if (y1 > h) y1 = h;
    if (x1 <= x0) x1 = x0 + 1 <= w ? x0 + 1 : x0;
    if (y1 <= y0) y1 = y0 + 1 <= h ? y0 + 1 : y0;
    *ox = x0;
    *oy = y0;
    *ow = x1 - x0;
    *oh = y1 - y0;
}

static void roi_copy(void) {
    int evt = roi_frame_event(roi_frame);
    if (!evt) {
        roi_att[0].b = roi_att[1].b = roi_att[2].b = NULL;
        roi_no++;
        return;
    }
    roi_ensure_init();
    if (!roi_meta || !roi_data) {
        roi_att[0].b = roi_att[1].b = roi_att[2].b = NULL;
        roi_no++;
        return;
    }
    for (int k = 0; k < 3; k++) {
        TexBackend *b = roi_att[k].b;
        roi_att[k].b = NULL;
        if (!b || b->samples > 1) continue;
        uint32_t lv = roi_att[k].lvl, layer = roi_att[k].layer;
        uint32_t w = level_extent(b->width, lv), h = level_extent(b->height, lv);
        if ((uint64_t)w * 10 < 15ull * h || w < 240 || w > 3000 || h > 1400 || layer >= b->layers) continue;
        uint32_t stride = 0;
        switch (b->format) {
        case VK_FORMAT_D32_SFLOAT:
        case VK_FORMAT_R32_SFLOAT:
        case VK_FORMAT_R16G16_SFLOAT:
        case VK_FORMAT_B10G11R11_UFLOAT_PACK32:
        case VK_FORMAT_A2B10G10R10_UNORM_PACK32:
        case VK_FORMAT_R8G8B8A8_UNORM:
        case VK_FORMAT_R8G8B8A8_SRGB:
        case VK_FORMAT_B8G8R8A8_UNORM:
            stride = 4;
            break;
        case VK_FORMAT_R16G16B16A16_SFLOAT:
            stride = 8;
            break;
        case VK_FORMAT_D16_UNORM:
        case VK_FORMAT_R16_SFLOAT:
        case VK_FORMAT_R8G8_UNORM:
            stride = 2;
            break;
        case VK_FORMAT_R8_UNORM:
            stride = 1;
            break;
        default:
            continue;
        }
        uint32_t x, y, r, t;
        roi_compute_box(evt, w, h, &x, &y, &r, &t);
        uint32_t len = r * t * stride;
        if (!len || len > ROI_SLOT_SIZE) continue;

        RoiSlot *s = &roi_slots[roi_cur_slot];
        uint32_t off = (s->used + 15u) & ~15u;
        if (off + len > ROI_SLOT_SIZE) {
            roi_drain_completed();
            roi_seal_active_slot();
            s = &roi_slots[roi_cur_slot];
            off = (s->used + 15u) & ~15u;
            if (s->seq > 0 || off + len > ROI_SLOT_SIZE) {
                static int full_warn;
                if (full_warn++ < 16) {
                    LOG("[probe] WARNING: staging ring full at frame=%llu pass=%u (drop len=%u)\n",
                        (unsigned long long)roi_frame, roi_no, len);
                }
                continue;
            }
        }
        if (!s->buf) continue;
        VkCommandBuffer cb = vk_cmd();
        vk_full_barrier(cb);
        note_nonraster_write();
        VkBufferImageCopy c = {
            .bufferOffset = off,
            .imageSubresource = {k == 2 ? VK_IMAGE_ASPECT_DEPTH_BIT : VK_IMAGE_ASPECT_COLOR_BIT, lv, layer, 1},
            .imageOffset = {(int32_t)x, (int32_t)y, 0},
            .imageExtent = {r, t, 1},
        };
        vkCmdCopyImageToBuffer(cb, b->image, VK_IMAGE_LAYOUT_GENERAL, s->buf, 1, &c);
        vk_full_barrier(cb);
        uint64_t foff = s->file_base + off;
        uint64_t pseq = vk_pending_seq();
        if (pseq > s->seq) s->seq = pseq;
        s->used = off + len;
        fprintf(roi_meta, "%llu %u %d %p %u %u %u %u %u %u %u %llu %u %u\n",
                (unsigned long long)roi_frame, roi_no, k, (void *)b->image,
                (unsigned)b->format, w, h, x, y, r, t,
                (unsigned long long)foff, len, stride);
    }
    roi_no++;
}
"""


def parse_window(spec: str) -> tuple[int, int]:
    parts = spec.strip().split("-")
    if len(parts) == 1:
        a = int(parts[0])
        return a, a
    if len(parts) == 2:
        a, b = int(parts[0]), int(parts[1])
        if a > b:
            raise ValueError(f"Invalid window {spec!r}: start > end")
        return a, b
    raise ValueError(f"Invalid window {spec!r}: expected A-B")


def find_ninja() -> Path:
    found = shutil.which("ninja")
    if found:
        return Path(found)
    candidates = sorted((Path.home() / "Android/Sdk/cmake").glob("*/bin/ninja"))
    if candidates:
        return candidates[-1]
    raise FileNotFoundError("ninja binary not found in PATH or ~/Android/Sdk/cmake/*/bin/ninja")


def inject_once(source: str, anchor: str, insertion: str, *, after: bool = False) -> str:
    idx = source.find(anchor)
    if idx < 0:
        raise RuntimeError(f"Anchor not found in exec.c: {anchor!r}")
    if after:
        pos = idx + len(anchor)
    else:
        pos = idx
    return source[:pos] + insertion + source[pos:]


def generate_exec_probe(exec_src: Path, out_c: Path, win1: tuple[int, int], win2: tuple[int, int]) -> None:
    s = exec_src.read_text()
    roi_c = (
        ROI_C_TEMPLATE
        .replace("__WIN1_A__", str(win1[0]))
        .replace("__WIN1_B__", str(win1[1]))
        .replace("__WIN2_A__", str(win2[0]))
        .replace("__WIN2_B__", str(win2[1]))
    )

    s = inject_once(
        s,
        "static void vk_end_pass_at(int line);",
        "static uint32_t level_extent(uint32_t, uint32_t);\n" + roi_c + "\n",
    )

    end_pass_fn = s.index("static void vk_end_pass_at(int line) {")
    idx_out = s.index("    pass_is_out = false;", end_pass_fn)
    s = s[:idx_out] + "    if (roi_frame_event(roi_frame)) roi_copy();\n" + s[idx_out:]

    rec_pass_idx = s.index("    rec_pass((uint32_t)nlclear);")
    ri_idx = s.index("    VkRenderingInfo ri =", rec_pass_idx)
    begin_pass_hook = """    {
        uint64_t frame = renderer_present_count();
        if (roi_frame_event(frame)) {
            roi_begin_frame(frame);
            roi_ensure_init();
            for (int k = 0; k < 3; k++) {
                bool depth = k == 2;
                NvnTexture *t = depth ? st.rt.depth : (k < st.rt.ncolor ? st.rt.color[k] : NULL);
                const NvnTextureView *v = depth ? &st.rt.dview : &st.rt.cview[k];
                bool has = depth ? st.rt.has_dview : st.rt.has_cview[k];
                if (t && (depth ? (has_d && da.storeOp == VK_ATTACHMENT_STORE_OP_STORE)
                                : (k < pass_ncolor && ca[k].imageView && ca[k].storeOp == VK_ATTACHMENT_STORE_OP_STORE))) {
                    roi_att[k].b = t->backend;
                    roi_att[k].layer = (has && (v->setmask & 2)) ? v->min_layer : 0;
                    roi_att[k].lvl = (has && (v->setmask & 1)) ? v->base_level : 0;
                }
            }
        }
    }
"""
    s = s[:ri_idx] + begin_pass_hook + s[ri_idx:]

    draw_idx = s.index("    if (!use_index) rpCmdDraw(")
    draw_hook = """    if (roi_meta && roi_frame_event(roi_frame)) {
        static uint64_t prev_id, prev_frame;
        static uint32_t prev_no;
        if (prev_id != last_hash || prev_frame != roi_frame || prev_no != roi_no) {
            uint64_t vs_addr = st.program ? st.program->stages[0].code_addr : 0;
            fprintf(roi_meta, "S %llu %u %llx %llx %u %u %u %u %g %g %u\\n",
                    (unsigned long long)roi_frame, roi_no,
                    (unsigned long long)vs_addr, (unsigned long long)last_hash,
                    st.ds[0], st.ds[1], st.ds[2], !!(st.poly[3] & 4),
                    st.poly_offset[0], st.poly_offset[1], st.color_state[0]);
            prev_id = last_hash;
            prev_frame = roi_frame;
            prev_no = roi_no;
        }
    }
"""
    s = s[:draw_idx] + draw_hook + s[draw_idx:]

    s = inject_once(
        s,
        "void vk_prof_frame(uint64_t frame, uint64_t present_ns) {",
        "static bool roi_should_drain(uint64_t frame);\nstatic void roi_begin_frame(uint64_t frame);\nstatic void roi_save_done(void);\n",
    )
    s = inject_once(
        s,
        "void vk_prof_frame(uint64_t frame, uint64_t present_ns) {",
        "\n    if (roi_should_drain(frame)) roi_save_done();\n    roi_begin_frame(UINT64_MAX);\n",
        after=True,
    )
    out_c.write_text(s)


def build_probe(cxx_dir: Path, out_dir: Path, win1: tuple[int, int], win2: tuple[int, int],
                compile_only: bool = False, skip_ninja: bool = False) -> Path:
    exec_src = REPO_ROOT / "runtime/nvn/vulkan/exec.c"
    cc_db_path = cxx_dir / "compile_commands.json"
    if not cc_db_path.is_file():
        raise FileNotFoundError(f"Missing compile_commands.json at {cc_db_path}")

    ninja = find_ninja()
    if not compile_only and not skip_ninja:
        print(f"[build] updating base objects via ninja -C {cxx_dir} main")
        sp.run([str(ninja), "-C", str(cxx_dir), "main"], check=True)

    cc_db = json.loads(cc_db_path.read_text())
    entry = next((e for e in cc_db if Path(e["file"]).resolve() == exec_src.resolve()), None)
    if entry is None:
        raise RuntimeError(f"{exec_src} not found in {cc_db_path}")

    cc = shlex.split(entry["command"])
    orig_obj = cc[cc.index("-o") + 1]

    out_dir.mkdir(parents=True, exist_ok=True)
    probe_c = out_dir / "exec-probe.c"
    probe_o = out_dir / "exec-probe.o"
    probe_so = out_dir / "probe.so"

    generate_exec_probe(exec_src, probe_c, win1, win2)

    cc[cc.index("-c") + 1] = str(probe_c)
    cc[cc.index("-o") + 1] = str(probe_o)
    cc.extend(["-iquote", str(exec_src.parent)])
    print(f"[build] compiling {probe_c} -> {probe_o} (win1={win1[0]}-{win1[1]}, win2={win2[0]}-{win2[1]})")
    sp.run(cc, cwd=cxx_dir, check=True)

    if compile_only:
        print(f"[build] compile-only complete: {probe_o}")
        return probe_o

    link_lines = sp.check_output([str(ninja), "-C", str(cxx_dir), "-t", "commands", "main"], text=True).splitlines()
    link = link_lines[-1]
    if not (link.startswith(": && ") and link.endswith(" && :")):
        raise RuntimeError(f"Unexpected ninja link command format: {link[:120]}")
    ld = shlex.split(link[5:-5])
    if orig_obj not in ld:
        raise RuntimeError(f"Object {orig_obj} not found in link command")
    ld[ld.index(orig_obj)] = str(probe_o)
    ld[ld.index("-o") + 1] = str(probe_so)

    print(f"[build] linking -> {probe_so}")
    sp.run(ld, cwd=cxx_dir, check=True)

    strip = Path(cc[0]).with_name("llvm-strip")
    if strip.exists():
        sp.run([str(strip), "--strip-unneeded", str(probe_so)], check=True)

    md5 = hashlib.md5(probe_so.read_bytes()).hexdigest()
    print(f"[build] OK: {probe_so} ({probe_so.stat().st_size} bytes, md5={md5})")
    return probe_so


def _decode_b11g11r10f(bits, frac_bits: int):
    import numpy as np
    exp = (bits >> frac_bits) & 31
    mant = (bits & ((1 << frac_bits) - 1)) / float(1 << frac_bits)
    return np.where(exp > 0, (1.0 + mant) * np.exp2(exp.astype("f4") - 15.0), mant * (2.0 ** -14))


def decode_crop(raw, fmt: int, r: int, t: int):
    import numpy as np
    if fmt in (126, 100):  # D32_SFLOAT / R32_SFLOAT
        return raw.view("<f4").reshape(t, r).astype("f4")
    if fmt == 124:  # D16_UNORM
        return raw.view("<u2").reshape(t, r).astype("f4") / 65535.0
    if fmt in (76, 83, 97):  # R16F / RG16F / RGBA16F
        arr = raw.view("<f2").reshape(t, r, -1).astype("f4")
        return arr[:, :, :3].mean(axis=2) if arr.shape[2] >= 3 else arr[:, :, 0]
    if fmt in (37, 43, 44):  # RGBA8 / SRGB8 / BGRA8
        return raw.reshape(t, r, 4)[:, :, :3].mean(axis=2).astype("f4") / 255.0
    if fmt == 122:  # B10G11R11_UFLOAT_PACK32
        a = raw.view("<u4").reshape(t, r)
        return (_decode_b11g11r10f(a, 6) + 2.0 * _decode_b11g11r10f(a >> 11, 6) + _decode_b11g11r10f(a >> 22, 5)) / 4.0
    if fmt == 64:  # A2B10G10R10_UNORM_PACK32
        a = raw.view("<u4").reshape(t, r)
        return ((a & 1023) + ((a >> 10) & 1023) + ((a >> 20) & 1023)).astype("f4") / 3069.0
    if fmt == 16:  # R8G8_UNORM
        return raw.reshape(t, r, 2).mean(axis=2).astype("f4") / 255.0
    return raw.reshape(t, r, -1)[:, :, 0].astype("f4") / 255.0


def analyze_crops(tsv_path: Path, bin_path: Path, center_frame: int) -> int:
    import numpy as np

    if not tsv_path.is_file():
        raise FileNotFoundError(f"Missing TSV: {tsv_path}")
    if not bin_path.is_file():
        raise FileNotFoundError(f"Missing BIN: {bin_path}")

    data = np.memmap(bin_path, dtype="u1", mode="r")
    rows: dict[int, list[tuple]] = defaultdict(list)
    shaders: dict[tuple[int, int], list[list[str]]] = defaultdict(list)

    for line in tsv_path.read_text().splitlines():
        a = line.split()
        if not a:
            continue
        if a[0] == "S":
            f, n = int(a[1]), int(a[2])
            shaders[(f, n)].append(a[3:])
            continue
        f, n, k = int(a[0]), int(a[1]), int(a[2])
        img = a[3]
        fmt, w, h, x, y, r, t, off, length, stride = map(int, a[4:])
        rows[f].append((n, k, img, fmt, w, h, x, y, r, t, off, length, stride))

    ids = (center_frame - 1, center_frame, center_frame + 1)
    for f in ids:
        if f not in rows:
            raise ValueError(f"Frame {f} missing in {tsv_path} (available: {min(rows) if rows else '?'}..{max(rows) if rows else '?'})")

    def pass_sig(f: int, row: tuple) -> tuple:
        ss = shaders.get((f, row[0]), [])
        fs_first = ss[0][1] if ss else "-"
        fs_last = ss[-1][1] if ss else "-"
        return (row[1], row[3], row[4], row[5], fs_first, fs_last)

    neighbor_maps: list[dict[tuple, list[tuple]]] = []
    for f in (center_frame - 1, center_frame + 1):
        grp: dict[tuple, list[tuple]] = defaultdict(list)
        for r in rows[f]:
            grp[pass_sig(f, r)].append(r)
        neighbor_maps.append(grp)

    print(f"=== Pass Divergence Analysis: frames {ids[0]} / {ids[1]} / {ids[2]} ===")
    print(f"{'pass':>5} {'k':>2} {'size':>10} {'fmt':>4} {'fs_first..last':<33} "
          f"{'mean(f-1,f,f+1)':<27} {'d(f-1,f)':>9} {'d(f,f+1)':>9} {'pulse':>10} {'chg%':>6} {'nan':>4}")

    first_pulse = None
    first_step = None
    ranked = []

    for r_mid in rows[center_frame]:
        sig = pass_sig(center_frame, r_mid)
        if not all(sig in gm for gm in neighbor_maps):
            continue
        r_prev, r_next = [
            min(gm[sig], key=lambda t: (t[2] != r_mid[2], abs(t[0] - r_mid[0])))
            for gm in neighbor_maps
        ]
        if (r_prev[8], r_prev[9]) != (r_mid[8], r_mid[9]) or (r_next[8], r_next[9]) != (r_mid[8], r_mid[9]):
            continue

        arrs = [
            decode_crop(data[row[10]:row[10] + row[11]], row[3], row[8], row[9])
            for row in (r_prev, r_mid, r_next)
        ]
        a, b, c = arrs
        finite = np.isfinite(a) & np.isfinite(b) & np.isfinite(c)
        nan_cnt = int((~finite).sum())
        if not finite.any():
            continue

        ab = np.abs(b[finite] - a[finite])
        bc = np.abs(b[finite] - c[finite])
        ac = np.abs(a[finite] - c[finite])
        pulse_map = np.maximum(0.0, np.minimum(ab, bc) - 1.2 * ac)
        pulse = float(pulse_map.mean())
        d_prev = float(ab.mean())
        d_next = float(bc.mean())
        is_depth = r_mid[1] == 2 or r_mid[3] in (124, 126)
        eps = 1e-6 if is_depth else (1.0 / 255.0)
        chg_pct = 100.0 * float((pulse_map > eps).mean())
        step_pct = 100.0 * float((ab > eps).mean())

        means = [float(np.nanmean(x)) for x in arrs]
        fs_label = f"{sig[4][:16]}..{sig[5][:16]}" if sig[4] != sig[5] else f"{sig[4][:16]}"
        print(
            f"{r_mid[0]:5d} {r_mid[1]:2d} {r_mid[4]:4d}x{r_mid[5]:<5d} {r_mid[3]:4d} "
            f"{fs_label:<33} {means[0]:8.5f} {means[1]:8.5f} {means[2]:8.5f}  "
            f"{d_prev:9.6f} {d_next:9.6f} {pulse:10.7f} {chg_pct:5.2f}% {nan_cnt:4d}"
        )
        rec = (pulse, d_prev, chg_pct, step_pct, r_mid, sig, means, nan_cnt)
        ranked.append(rec)

        if first_pulse is None and pulse > (1e-6 if is_depth else 1e-4) and chg_pct > 0.05:
            first_pulse = rec
        if first_step is None and d_prev > (1e-5 if is_depth else 5e-4) and step_pct > 0.1:
            first_step = rec

    print("\n--- Pinpoint Summary ---")
    if first_pulse:
        p, dp, cp, spct, row, sig, means, nan_cnt = first_pulse
        print(f"FIRST_PULSE_PASS: pass={row[0]} k={row[1]} {row[4]}x{row[5]} fmt={row[3]} "
              f"fs={sig[4]}..{sig[5]} pulse={p:.7f} chg={cp:.2f}% means={means}")
    else:
        print("FIRST_PULSE_PASS: none above threshold (try adjacent frame or inspect top pulse)")

    if first_step:
        p, dp, cp, spct, row, sig, means, nan_cnt = first_step
        print(f"FIRST_STEP_PASS (f-1 vs f): pass={row[0]} k={row[1]} {row[4]}x{row[5]} fmt={row[3]} "
              f"fs={sig[4]}..{sig[5]} d_prev={dp:.6f} step_chg={spct:.2f}%")

    top5 = sorted(ranked, key=lambda x: x[0], reverse=True)[:5]
    if top5:
        print("TOP_PULSE_PASSES:")
        for p, dp, cp, spct, row, sig, means, nan_cnt in top5:
            print(f"  pass={row[0]} k={row[1]} {row[4]}x{row[5]} fmt={row[3]} fs={sig[5]} pulse={p:.7f} chg={cp:.2f}%")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--cxx-dir", type=Path, default=DEFAULT_CXX_DIR,
                        help=f"CMake/Ninja arm64-v8a build dir (default: {DEFAULT_CXX_DIR})")
    parser.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR,
                        help=f"Scratch output directory for exec-probe.c/.o and probe.so (default: {DEFAULT_OUT_DIR})")
    parser.add_argument("--win1", default="4580-4760",
                        help="Frame window A-B for Event 1 ROI (58,7,212,71)@480x216 (default: 4580-4760)")
    parser.add_argument("--win2", default="7580-7760",
                        help="Frame window C-D for Event 2 ROI (310,38,404,92)@480x216 (default: 7580-7760)")
    parser.add_argument("--compile-only", action="store_true",
                        help="Compile exec-probe.o only without linking probe.so")
    parser.add_argument("--skip-ninja", action="store_true",
                        help="Skip running `ninja -C <cxx-dir> main` before linking probe.so")
    parser.add_argument("--analyze", nargs=3, metavar=("PASS_CROP_TSV", "PASS_CROP_BIN", "FRAME"),
                        help="Analyze pass-crop.tsv + pass-crop.bin at FRAME (compare frame-1, frame, frame+1)")
    args = parser.parse_args(argv)

    if args.analyze:
        tsv_p, bin_p, frame_s = args.analyze
        return analyze_crops(Path(tsv_p), Path(bin_p), int(frame_s))

    win1 = parse_window(args.win1)
    win2 = parse_window(args.win2)
    build_probe(args.cxx_dir, args.out_dir, win1, win2,
                compile_only=args.compile_only, skip_ninja=args.skip_ninja)
    return 0


if __name__ == "__main__":
    sys.exit(main())
