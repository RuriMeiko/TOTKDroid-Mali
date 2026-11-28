#!/usr/bin/env python3
"""GPU-decoded video timeline + per-phase telemetry analyzer for RoA -> Sky-Dive -> GSI runs."""
import argparse
import re
import subprocess as sp
from pathlib import Path

from PIL import Image, ImageDraw


def parse_log(log_path: Path):
    """Parse [vk], [mali-flush], [totk], [thermal], and write-back stalls from totkrecomp.log."""
    vk_rows = []
    flushes = []
    wb_waits = 0
    restarts_10s = []
    near_msgs = []
    prog_keep_msg = ""

    lines = log_path.read_text(errors="replace").splitlines() if log_path.exists() else []
    re_vk = re.compile(
        r"\[vk\] t=([\d.]+) frame (\d+) ([\d.]+) fps max (\d+)ms level \S+ "
        r"\((\d+) draws, (\d+) skipped, (\d+) passes, (\d+) dispatches \(\d+ chained\), "
        r"(\d+) flushes, wait (\d+)ms, compile (\d+) \(waited (\d+)ms.*?fbcopy (\d+) \(read \d+, breaks (\d+)\).*?"
        r"upload ([\d.]+)MB"
    )
    re_mf = re.compile(r"\[mali-flush\] 600 submits: ([\d.]+) MB total.*?\(([\d.]+) ms/sub\)")
    re_rb = re.compile(r"\[vk\] pass barriers: (\d+) held.*?, (\d+) passes restarted")

    for l in lines:
        m = re_vk.search(l)
        if m:
            vk_rows.append({
                "t": float(m[1]),
                "frame": int(m[2]),
                "fps": float(m[3]),
                "max_ms": int(m[4]),
                "draws": int(m[5]),
                "skipped": int(m[6]),
                "passes": int(m[7]),
                "dispatches": int(m[8]),
                "flushes": int(m[9]),
                "wait_ms": int(m[10]),
                "compile": int(m[11]),
                "waited_ms": int(m[12]),
                "fbcopy": int(m[13]),
                "breaks": int(m[14]),
                "upload_mb": float(m[15]),
            })
            continue
        m = re_mf.search(l)
        if m:
            flushes.append((float(m[1]), float(m[2])))
            continue
        if "write-back slots full" in l:
            wb_waits += 1
        m = re_rb.search(l)
        if m:
            restarts_10s.append((int(m[1]), int(m[2])))
        if "[totk] near plane" in l and len(near_msgs) < 6:
            near_msgs.append(l.split("[totk] ", 1)[1])
        if "[vk] programs kept:" in l:
            prog_keep_msg = l.split("[vk] ", 1)[1]

    return {
        "vk": vk_rows,
        "mali_flush": flushes,
        "wb_waits": wb_waits,
        "restarts": restarts_10s,
        "near": near_msgs,
        "prog_keep": prog_keep_msg,
    }


def summarize_phase(name: str, rows: list[dict]) -> str:
    if not rows:
        return f"  {name:<30s}: (no samples)"
    avg_fps = sum(r["fps"] for r in rows) / len(rows)
    min_fps = min(r["fps"] for r in rows)
    max_ms = max(r["max_ms"] for r in rows)
    avg_wt = sum(r["wait_ms"] for r in rows) / len(rows)
    max_wt = max(r["wait_ms"] for r in rows)
    tot_comp = sum(r["compile"] for r in rows)
    tot_cwait = sum(r["waited_ms"] for r in rows)
    tot_skip = sum(r["skipped"] for r in rows)
    avg_brk = sum(r["breaks"] for r in rows) / len(rows)
    avg_up = sum(r["upload_mb"] for r in rows) / len(rows)
    avg_dr = sum(r["draws"] for r in rows) / len(rows)
    return (
        f"  {name:<30s}: f={rows[0]['frame']}..{rows[-1]['frame']} ({len(rows)}x2s) | "
        f"fps {avg_fps:4.1f} (min {min_fps:4.1f}) | max {max_ms:3d}ms | "
        f"wt {avg_wt:4.0f}/{max_wt:3d}ms | comp {tot_comp} ({tot_cwait}ms) | "
        f"skip {tot_skip} | brk {avg_brk:4.1f} | draws {avg_dr/1e3:5.1f}k | up {avg_up:5.1f}MB"
    )


def extract_gpu_contact_sheet(
    mp4_path: Path,
    out_sheet: Path,
    out_postdive: Path | None,
    vk_rows: list[dict],
    rec_start_frame: int,
    dive_frame: int,
    land_frame: int,
):
    if not mp4_path.exists() or mp4_path.stat().st_size < 10000:
        print(f"WARN: missing or tiny video {mp4_path}")
        return
    dur_s = float(
        sp.check_output([
            "ffprobe", "-v", "error", "-show_entries", "format=duration",
            "-of", "default=noprint_wrappers=1:nokey=1", str(mp4_path),
        ]).decode().strip()
    )
    n_tiles = 20
    # Use GPU NVDEC to sample 20 frames across duration directly
    fps_expr = f"{n_tiles}/{max(dur_s, 1.0):.4f}"
    raw = sp.check_output([
        "ffmpeg", "-v", "error", "-hwaccel", "cuda", "-i", str(mp4_path),
        "-vf", f"fps={fps_expr},scale=480:218,format=rgb24",
        "-fps_mode", "passthrough", "-frames:v", str(n_tiles), "-f", "rawvideo", "-",
    ], stderr=sp.DEVNULL)
    frame_bytes = 480 * 218 * 3
    got = len(raw) // frame_bytes
    if got == 0:
        return
    cols, rows = 4, (got + 3) // 4
    canvas = Image.new("RGB", (cols * 480, rows * 240), (0, 0, 0))
    dr = ImageDraw.Draw(canvas)

    t0_vk = vk_rows[0]["t"] if vk_rows else 0.0
    # Map video time -> closest logged frame using rec_start_frame anchor
    t_anchor = next((r["t"] for r in vk_rows if r["frame"] >= rec_start_frame), t0_vk)
    for idx in range(got):
        t_vid = (idx + 0.5) * dur_s / got
        t_log = t_anchor + t_vid
        est_row = min(vk_rows, key=lambda r: abs(r["t"] - t_log)) if vk_rows else None
        lbl = f"t={t_vid:4.1f}s"
        if est_row:
            lbl += f" ~f={est_row['frame']} {est_row['fps']:.0f}fps"
        im = Image.frombytes("RGB", (480, 218), raw[idx * frame_bytes : (idx + 1) * frame_bytes])
        r, c = divmod(idx, cols)
        canvas.paste(im, (c * 480, r * 240 + 22))
        dr.text((c * 480 + 6, r * 240 + 4), lbl, fill=(255, 255, 0))
    canvas.save(out_sheet, quality=90)

    if out_postdive and vk_rows and land_frame > dive_frame:
        # Extract 6 frames from land_frame onward
        t_land = next((r["t"] for r in vk_rows if r["frame"] >= land_frame), None)
        if t_land is not None:
            ss = max(0.0, t_land - t_anchor)
            rem = max(1.0, dur_s - ss)
            raw_pd = sp.check_output([
                "ffmpeg", "-v", "error", "-hwaccel", "cuda", "-ss", f"{ss:.2f}", "-i", str(mp4_path),
                "-vf", f"fps=6/{rem:.4f},scale=640:290,format=rgb24",
                "-fps_mode", "passthrough", "-frames:v", "6", "-f", "rawvideo", "-",
            ], stderr=sp.DEVNULL)
            pb = 640 * 290 * 3
            ngot = len(raw_pd) // pb
            if ngot > 0:
                pcanv = Image.new("RGB", (3 * 640, ((ngot + 2) // 3) * 314), (0, 0, 0))
                pdr = ImageDraw.Draw(pcanv)
                for idx in range(ngot):
                    tv = ss + (idx + 0.5) * rem / ngot
                    er = min(vk_rows, key=lambda r: abs(r["t"] - (t_anchor + tv)))
                    im = Image.frombytes("RGB", (640, 290), raw_pd[idx * pb : (idx + 1) * pb])
                    rr, cc = divmod(idx, 3)
                    pcanv.paste(im, (cc * 640, rr * 314 + 24))
                    pdr.text((cc * 640 + 8, rr * 314 + 5), f"PostDive t={tv:4.1f}s ~f={er['frame']} {er['fps']:.1f}fps", fill=(120, 255, 160))
                pcanv.save(out_postdive, quality=92)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("mp4", type=Path)
    ap.add_argument("log", type=Path)
    ap.add_argument("sheet", type=Path)
    ap.add_argument("--tele", type=Path, default=None)
    ap.add_argument("--postdive-sheet", type=Path, default=None)
    ap.add_argument("--rec-start-frame", type=int, default=1060)
    ap.add_argument("--door-frame", type=int, default=1650)
    ap.add_argument("--dive-frame", type=int, default=2050)
    ap.add_argument("--land-frame", type=int, default=2650)
    args = ap.parse_args()

    info = parse_log(args.log)
    vk = info["vk"]
    p1 = [r for r in vk if args.rec_start_frame <= r["frame"] < args.door_frame]
    p2 = [r for r in vk if args.door_frame <= r["frame"] < args.dive_frame]
    p3 = [r for r in vk if args.dive_frame <= r["frame"] < args.land_frame]
    p4 = [r for r in vk if r["frame"] >= args.land_frame]

    print(f"=== ROA->DIVE REPORT: {args.mp4.stem} ===")
    print(summarize_phase("Phase 1: Room of Awakening", p1))
    print(summarize_phase("Phase 2: Door & Cliff Exit", p2))
    print(summarize_phase("Phase 3: Opening Sky-Dive", p3))
    print(summarize_phase("Phase 4: Post-Dive GSI", p4))
    if info["mali_flush"]:
        ms_list = [x[1] for x in info["mali_flush"]]
        mb_list = [x[0] for x in info["mali_flush"]]
        print(f"  mali-flush: {len(ms_list)} batches, avg {sum(ms_list)/len(ms_list):.3f} ms/sub (max {max(ms_list):.3f}), avg {sum(mb_list)/len(mb_list):.1f} MB/600sub")
    print(f"  write-back waits={info['wb_waits']} | pass-barrier-restarts={sum(x[1] for x in info['restarts'])} | {info['prog_keep']}")
    if info["near"]:
        print(f"  near plane: {info['near'][0]}")
    if args.tele and args.tele.exists():
        print("  telemetry samples:")
        for line in args.tele.read_text(errors="replace").splitlines():
            if line.strip():
                print(f"    {line}")

    extract_gpu_contact_sheet(
        args.mp4, args.sheet, args.postdive_sheet, vk,
        args.rec_start_frame, args.dive_frame, args.land_frame,
    )


if __name__ == "__main__":
    main()
