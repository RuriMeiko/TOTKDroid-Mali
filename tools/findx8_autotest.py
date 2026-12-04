#!/usr/bin/env python3
"""Self-contained CLI autotest runner for TOTKDroid on OPPO Find X8 (CPH2651).

Subcommands:
  host          Compile and run local host regression tests.
  audit-video   Run full-video sky/world pulse, [fd] skip, and eviction audit on a run dir.
  compare-video Render stamp/pose-aligned side-by-side A/B comparison MP4.
  visual-tower  Run Trạm Quan Sát (v89_hn_surface_1796348838) replay & full-video audit.
  visual-water  Run Waterfall + Floating Sky Island replay, state PNGs & full-video audit.
  visual-roa    Run Room of Awakening + Opening Sky-Dive replay & full-video audit.
  perf60        Run a clean performance benchmark using LARECOMP_INPUT_RECORD + telemetry.
  soak          Run a multi-cycle Map/Layer/Inventory/QuickSwitch/Walk stress test.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import statistics
import subprocess as sp
import sys
import tarfile
import tempfile
import time


REPO_ROOT = Path(__file__).resolve().parents[1]
PKG = "com.totkrecompandroid.dev"
ACTIVITY = f"{PKG}/com.totkrecompandroid.TOTKRecompAndroidActivity"
FINDX8_SERIALNO = "856D59B6DAEIKZV8"
FILES_EXT = f"/sdcard/Android/data/{PKG}/files"
FILES_INT = f"/data/user/0/{PKG}/files"
NATIVE60_DIR = REPO_ROOT / "android/out/pr5test/native60"
DEFAULT_OUT_BASE = REPO_ROOT / "android/out/autotest"

START_BAT_MAX = 42.5
START_SKIN_MAX = 46.0
ABORT_BAT_MAX = 43.0
ABORT_SKIN_MAX = 47.0


# ---------------------------------------------------------------------------
# Host Test Suite
# ---------------------------------------------------------------------------

def find_c_compiler(prefer_clang: bool = False) -> str | None:
    if prefer_clang:
        c = shutil.which("clang")
        if c:
            return c
        ndk_clangs = sorted(
            (Path.home() / "Android/Sdk/ndk").glob("*/toolchains/llvm/prebuilt/linux-x86_64/bin/clang")
        )
        if ndk_clangs:
            return str(ndk_clangs[-1])
        return None
    for name in ("cc", "gcc", "clang"):
        c = shutil.which(name)
        if c:
            return c
    return find_c_compiler(prefer_clang=True)


@dataclass
class HostTestResult:
    name: str
    status: str  # PASS, FAIL, SKIP
    detail: str
    elapsed_s: float


def _find_first_existing(rel_paths: list[str]) -> Path | None:
    for rel in rel_paths:
        p = REPO_ROOT / rel
        if p.is_file():
            return p
    return None


def _run_c_host_test(
    name: str,
    rel_candidates: list[str],
    extra_srcs: list[str],
    cflags: list[str],
    ldflags: list[str],
    run_args: list[str],
    tmpdir: Path,
    *,
    require_clang: bool = False,
    strict: bool = False,
) -> HostTestResult:
    t0 = time.monotonic()
    src = _find_first_existing(rel_candidates)
    if src is None:
        return HostTestResult(
            name,
            "FAIL" if strict else "SKIP",
            f"missing source ({', '.join(rel_candidates)})",
            time.monotonic() - t0,
        )
    cc = find_c_compiler(prefer_clang=require_clang)
    if not cc:
        return HostTestResult(
            name,
            "FAIL",
            f"required {'clang' if require_clang else 'C compiler'} not found",
            time.monotonic() - t0,
        )
    out_bin = tmpdir / name
    cmd_cc = [cc, *cflags, str(src), *[str(REPO_ROOT / s) for s in extra_srcs], *ldflags, "-o", str(out_bin)]
    c_proc = sp.run(cmd_cc, cwd=REPO_ROOT, capture_output=True, text=True)
    if c_proc.returncode != 0:
        msg = (c_proc.stderr or c_proc.stdout).strip().splitlines()
        return HostTestResult(name, "FAIL", f"compile error: {msg[-1] if msg else c_proc.returncode}", time.monotonic() - t0)

    r_proc = sp.run([str(out_bin), *run_args], cwd=REPO_ROOT, capture_output=True, text=True)
    dt = time.monotonic() - t0
    primary = r_proc.stdout if r_proc.returncode == 0 and r_proc.stdout.strip() else (r_proc.stdout + "\n" + r_proc.stderr)
    out_lines = [ln.strip() for ln in primary.splitlines() if ln.strip()]
    tail = out_lines[-1] if out_lines else f"rc={r_proc.returncode}"
    return HostTestResult(name, "PASS" if r_proc.returncode == 0 else "FAIL", tail, dt)


def _run_py_host_test(name: str, rel_candidates: list[str], *, strict: bool = False) -> HostTestResult:
    t0 = time.monotonic()
    src = _find_first_existing(rel_candidates)
    if src is None:
        return HostTestResult(
            name,
            "FAIL" if strict else "SKIP",
            f"missing script ({', '.join(rel_candidates)})",
            time.monotonic() - t0,
        )
    proc = sp.run([sys.executable, str(src)], cwd=REPO_ROOT, capture_output=True, text=True)
    dt = time.monotonic() - t0
    primary = proc.stdout if proc.returncode == 0 and proc.stdout.strip() else (proc.stdout + "\n" + proc.stderr)
    lines = [ln.strip() for ln in primary.splitlines() if ln.strip()]
    tail = lines[-1] if lines else f"rc={proc.returncode}"
    return HostTestResult(name, "PASS" if proc.returncode == 0 else "FAIL", tail, dt)


def cmd_host(args: argparse.Namespace) -> int:
    strict = args.strict
    results: list[HostTestResult] = []
    with tempfile.TemporaryDirectory(prefix="totk_host_tests_") as td:
        tmp = Path(td)
        results.append(_run_c_host_test(
            "test_bc1_astc",
            ["tools/test_bc1_astc.c", "tests/test_bc1_astc.c"],
            ["runtime/nvn/bc1_astc.c", "runtime/nvn/astc.c"],
            ["-O2", "-I", str(REPO_ROOT / "runtime/nvn")],
            ["-lm"],
            [str(args.bc1_blocks)],
            tmp,
            strict=strict,
        ))
        results.append(_run_c_host_test(
            "test_async_model_snapshot",
            ["tools/test_async_model_snapshot.c", "tests/test_async_model_snapshot.c"],
            [],
            ["-D_GNU_SOURCE", "-D__ANDROID__", "-std=gnu11", "-O2", "-ffunction-sections", "-fdata-sections"],
            ["-Wl,--gc-sections", "-pthread"],
            [],
            tmp,
            require_clang=True,
            strict=strict,
        ))
        results.append(_run_c_host_test(
            "test_tegra_writeback",
            ["tools/test_tegra_writeback.c", "tests/test_tegra_writeback.c"],
            ["runtime/nvn/tegra.c"],
            ["-O2", "-I", str(REPO_ROOT / "runtime")],
            [],
            [],
            tmp,
            strict=strict,
        ))
        results.append(_run_c_host_test(
            "test_terrain_tile_sync",
            ["tools/test_terrain_tile_sync.c", "tests/test_terrain_tile_sync.c"],
            [],
            ["-O2", "-Wall", "-Wextra"],
            [],
            [],
            tmp,
            strict=strict,
        ))

        for opt_name, c_cands, py_cands in [
            ("test_pool_finalize_safety",
             ["tools/test_pool_finalize_safety.c", "tests/test_pool_finalize_safety.c"],
             ["tools/test_pool_finalize_safety.py", "tests/test_pool_finalize_safety.py"]),
            ("test_tex_cache_race",
             ["tools/test_tex_cache_race.c", "tests/test_tex_cache_race.c"],
             ["tools/test_tex_cache_race.py", "tests/test_tex_cache_race.py"]),
        ]:
            if _find_first_existing(py_cands) is not None:
                results.append(_run_py_host_test(opt_name, py_cands, strict=strict))
            else:
                results.append(_run_c_host_test(
                    opt_name, c_cands, [],
                    ["-D_GNU_SOURCE", "-D__ANDROID__", "-std=gnu11", "-O2",
                     "-I", str(REPO_ROOT / "runtime"), "-I", str(REPO_ROOT / "runtime/nvn")],
                    ["-pthread", "-lm"], [], tmp,
                    require_clang=bool(find_c_compiler(prefer_clang=True)),
                    strict=strict,
                ))

        results.append(_run_py_host_test(
            "test_shader_dispatch.py",
            ["tools/test_shader_dispatch.py", "tests/test_shader_dispatch.py"],
            strict=strict,
        ))
        results.append(_run_py_host_test(
            "test_revz_vertex.py",
            ["tools/test_revz_vertex.py", "tests/test_revz_vertex.py"],
            strict=strict,
        ))
        results.append(_run_py_host_test(
            "test_resident_writeback.py",
            ["tools/test_resident_writeback.py", "tests/test_resident_writeback.py"],
            strict=strict,
        ))

        if args.all:
            results.append(_run_c_host_test(
                "test_nvn_pool_table", ["tools/test_nvn_pool_table.c"], [],
                ["-O2", "-I", str(REPO_ROOT / "runtime")], ["-pthread"], [], tmp, strict=strict,
            ))
            results.append(_run_c_host_test(
                "test_tex_pool_watch", ["tools/test_tex_pool_watch.c"], [],
                ["-O2", "-I", str(REPO_ROOT / "runtime")], ["-pthread"], [], tmp, strict=strict,
            ))
            results.append(_run_c_host_test(
                "test_writeback_policy", ["tools/test_writeback_policy.c"], [],
                ["-O2", "-I", str(REPO_ROOT / "runtime")], [], [], tmp, strict=strict,
            ))
            results.append(_run_py_host_test("test_shader_int32.py", ["tools/test_shader_int32.py"], strict=strict))

    print(f"{'TEST':<28} {'STATUS':<6} {'TIME':>6}  DETAIL")
    print("-" * 80)
    n_fail = 0
    n_skip = 0
    for r in results:
        if r.status == "FAIL":
            n_fail += 1
        elif r.status == "SKIP":
            n_skip += 1
        print(f"{r.name:<28} {r.status:<6} {r.elapsed_s:5.2f}s  {r.detail}")
    print("-" * 80)
    print(f"Summary: {len(results) - n_fail - n_skip} PASS, {n_skip} SKIP, {n_fail} FAIL")
    return 1 if n_fail else 0


# ---------------------------------------------------------------------------
# ADB & Telemetry Helpers
# ---------------------------------------------------------------------------

class AdbDevice:
    def __init__(self, serial: str):
        self.serial = serial
        self.base = ["adb", "-s", serial]

    def run(self, *args: str, check: bool = True, capture: bool = False) -> sp.CompletedProcess:
        return sp.run(self.base + list(args), check=check, capture_output=capture, text=True)

    def sh(self, cmd: str, check: bool = True) -> str:
        res = sp.run(self.base + ["shell", cmd], check=check, capture_output=True, text=True)
        return res.stdout.strip()

    def push(self, src: Path, dst: str) -> None:
        self.run("push", str(src), dst, capture=True)

    def pull(self, src: str, dst: Path) -> None:
        dst.parent.mkdir(parents=True, exist_ok=True)
        self.run("pull", src, str(dst), capture=True)


def discover_findx8(explicit_serial: str | None) -> AdbDevice:
    if explicit_serial:
        dev = AdbDevice(explicit_serial)
        state = dev.run("get-state", check=False, capture=True).stdout.strip()
        if state != "device":
            raise RuntimeError(f"ADB device {explicit_serial!r} is not online (state={state!r})")
        prop = dev.sh("getprop ro.serialno", check=False)
        if prop != FINDX8_SERIALNO:
            raise RuntimeError(f"Device {explicit_serial!r} ro.serialno={prop!r} != {FINDX8_SERIALNO!r}")
        return dev

    out = sp.check_output(["adb", "devices", "-l"], text=True)
    for line in out.splitlines()[1:]:
        parts = line.split()
        if len(parts) >= 2 and parts[1] == "device":
            cand = parts[0]
            dev = AdbDevice(cand)
            prop = dev.sh("getprop ro.serialno", check=False)
            if prop == FINDX8_SERIALNO:
                return dev
    raise RuntimeError(f"No online OPPO Find X8 (ro.serialno={FINDX8_SERIALNO}) found via `adb devices -l`")


def assert_app_stopped(dev: AdbDevice) -> None:
    pid = dev.sh(f"pidof {PKG} || true", check=False).strip()
    if pid:
        raise RuntimeError(f"Refusing to run: {PKG} is already running (pid={pid}). Stop it manually first.")


def get_pid(dev: AdbDevice) -> int | None:
    out = dev.sh(f"pidof {PKG} || true", check=False).strip()
    if not out:
        return None
    tok = out.split()[0]
    return int(tok) if tok.isdigit() else None


def read_telemetry(dev: AdbDevice, pid: int | None = None) -> dict:
    proc_cmd = ""
    if pid is not None:
        proc_cmd = (
            f"echo __RSS__; run-as {PKG} awk '/VmRSS:/{{print $2}}' /proc/{pid}/status 2>/dev/null || true; "
            f"echo __VMA__; run-as {PKG} wc -l /proc/{pid}/maps 2>/dev/null || true; "
        )
    raw = dev.sh(
        "dumpsys battery; echo __THERM__; dumpsys thermalservice; "
        "echo __CUR__; cat /sys/class/power_supply/battery/current_now 2>/dev/null || true; "
        "echo __VOL__; cat /sys/class/power_supply/battery/voltage_now 2>/dev/null || true; "
        + proc_cmd,
        check=False,
    )
    sections = {}
    cur_key = "BAT"
    buf: list[str] = []
    for line in raw.splitlines():
        if line in ("__THERM__", "__CUR__", "__VOL__", "__RSS__", "__VMA__"):
            sections[cur_key] = "\n".join(buf)
            cur_key = line.strip("_")
            buf = []
        else:
            buf.append(line)
    sections[cur_key] = "\n".join(buf)

    bat_m = re.search(r"^\s*temperature:\s*(-?\d+)", sections.get("BAT", ""), re.M)
    bat_c = int(bat_m.group(1)) / 10.0 if bat_m else None

    vol_mv_m = re.search(r"^\s*voltage:\s*(\d+)", sections.get("BAT", ""), re.M)
    therm_text = sections.get("THERM", "")
    skin_vals = [float(v) for v in re.findall(r"Temperature\{mValue=([\d.]+), mType=\d+, mName=SKIN,", therm_text)]
    soc_vals = [float(v) for v in re.findall(r"Temperature\{mValue=([\d.]+), mType=\d+, mName=SOC,", therm_text)]
    skin_c = max(skin_vals) if skin_vals else None
    soc_c = max(soc_vals) if soc_vals else None

    watts = None
    cur_s = sections.get("CUR", "").strip()
    vol_s = sections.get("VOL", "").strip()
    if cur_s.lstrip("-").isdigit():
        cur_ua = abs(int(cur_s))
        if 0 < cur_ua < 20000:
            cur_ua *= 1000
        vol_uv = None
        if vol_s.isdigit():
            v = int(vol_s)
            vol_uv = v if v > 100000 else v * 1000
        elif vol_mv_m:
            vol_uv = int(vol_mv_m.group(1)) * 1000
        if vol_uv is not None:
            watts = (cur_ua / 1e6) * (vol_uv / 1e6)

    rss_kib = None
    rss_s = sections.get("RSS", "").strip()
    if rss_s.isdigit():
        rss_kib = int(rss_s)

    vma_cnt = None
    vma_s = sections.get("VMA", "").strip().split()
    if vma_s and vma_s[0].isdigit():
        vma_cnt = int(vma_s[0])

    return {
        "bat_c": bat_c,
        "skin_c": skin_c,
        "soc_c": soc_c,
        "watts": watts,
        "rss_kib": rss_kib,
        "vma_cnt": vma_cnt,
    }


def check_thermal_guard(tel: dict, *, start: bool) -> tuple[bool, str]:
    bat = tel.get("bat_c")
    skin = tel.get("skin_c")
    if bat is None or skin is None:
        return False, f"unavailable thermal telemetry (BAT={bat}, SKIN={skin})"
    if start:
        ok = bat < START_BAT_MAX and skin < START_SKIN_MAX
        return ok, f"BAT={bat:.1f}°C (limit <{START_BAT_MAX}), SKIN={skin:.1f}°C (limit <{START_SKIN_MAX})"
    ok = bat < ABORT_BAT_MAX and skin < ABORT_SKIN_MAX
    return ok, f"BAT={bat:.1f}°C (abort >={ABORT_BAT_MAX}), SKIN={skin:.1f}°C (abort >={ABORT_SKIN_MAX})"


def ensure_start_thermal(dev: AdbDevice, cool_wait: bool, timeout_s: int = 360) -> dict:
    t0 = time.monotonic()
    while True:
        tel = read_telemetry(dev)
        ok, msg = check_thermal_guard(tel, start=True)
        if ok:
            print(f"[thermal] start OK: {msg}", flush=True)
            return tel
        if not cool_wait or (time.monotonic() - t0) >= timeout_s:
            raise RuntimeError(f"Thermal safety guard blocked start: {msg}")
        print(f"[thermal] waiting to cool ({msg})...", flush=True)
        time.sleep(10)


def snapshot_protected_hashes(dev: AdbDevice, save_name: str) -> dict[str, str]:
    hashes = {}
    out = ""
    for slot in ("slot_00", "slot_02", "slot_01", "slot_03", "slot_04", "slot_05"):
        sav = f"files/{save_name}/save_0/{slot}/progress.sav"
        cand = dev.sh(f"run-as {PKG} sha256sum {shlex.quote(sav)} 2>/dev/null || true", check=False)
        if cand:
            out = cand
            break
    if not out:
        sav_any = dev.sh(
            f"run-as {PKG} sh -c 'ls files/{shlex.quote(save_name)}/save_0/slot_*/progress.sav 2>/dev/null | head -1' || true",
            check=False,
        )
        if sav_any:
            out = dev.sh(f"run-as {PKG} sha256sum {shlex.quote(sav_any)} 2>/dev/null || true", check=False)
    if not out:
        raise RuntimeError(f"Source save missing on device: files/{save_name}/save_0/slot_*/progress.sav")
    hashes["source_save"] = out.split()[0]

    for label, cmd in [
        ("ini_int", f"run-as {PKG} sh -c 'test -f files/totkrecompandroid.ini && sha256sum files/totkrecompandroid.ini || true'"),
        ("ini_ext", f"test -f {FILES_EXT}/totkrecompandroid.ini && sha256sum {FILES_EXT}/totkrecompandroid.ini || true"),
    ]:
        h = dev.sh(cmd, check=False).strip()
        if h:
            hashes[label] = h.split()[0]
    return hashes


def verify_protected_hashes(dev: AdbDevice, save_name: str, before: dict[str, str]) -> None:
    after = snapshot_protected_hashes(dev, save_name)
    for k, old_h in before.items():
        if after.get(k) != old_h:
            raise RuntimeError(f"Protected file {k} changed! before={old_h} after={after.get(k)}")
    print(f"[verify] source save & totkrecompandroid.ini sha256 intact ({before['source_save'][:12]}...)", flush=True)


def deploy_hotlib(dev: AdbDevice, lib_path: Path) -> str:
    if not lib_path.is_file():
        raise FileNotFoundError(f"Hotlib not found: {lib_path}")
    assert_app_stopped(dev)
    want_md5 = hashlib.md5(lib_path.read_bytes()).hexdigest()
    tmp_dev = "/data/local/tmp/libmain.so"
    stage = "code_cache/hotlib/libmain.autotest"
    dest = "code_cache/hotlib/libmain.so"
    dev.push(lib_path, tmp_dev)
    try:
        dev.sh(
            f"run-as {PKG} mkdir -p code_cache/hotlib && "
            f"run-as {PKG} cp {tmp_dev} {stage} && "
            f"run-as {PKG} chmod 0555 {stage}"
        )
        got_stage = dev.sh(f"run-as {PKG} md5sum {stage}").split()[0]
        if got_stage != want_md5:
            raise RuntimeError(f"Stage MD5 mismatch: want={want_md5} got={got_stage}")
        dev.sh(f"run-as {PKG} mv {stage} {dest}")
        mode = dev.sh(f"run-as {PKG} stat -c %a {dest}")
        got = dev.sh(f"run-as {PKG} md5sum {dest}").split()[0]
        if mode != "555" or got != want_md5:
            raise RuntimeError(f"Hotlib verify failed: mode={mode} md5={got} want={want_md5}")
        print(f"[hotlib] MD5_MATCH {want_md5} chmod 0555 ({lib_path.name})", flush=True)
        return want_md5
    finally:
        dev.sh(f"rm -f {tmp_dev}", check=False)


def cleanup_device(dev: AdbDevice, save_copy_rel: str, dbg_dir: str, *, keep_files: bool = False) -> None:
    dev.sh(f"am force-stop {PKG}", check=False)
    dev.sh("rm -f /data/local/tmp/totk_* /data/local/tmp/libmain.so", check=False)
    dev.sh(f"rm -f {FILES_EXT}/env.txt", check=False)
    dev.sh(f"run-as {PKG} rm -f files/env.txt", check=False)
    if not keep_files:
        dev.sh(f"run-as {PKG} rm -rf {shlex.quote(save_copy_rel)}", check=False)
        dev.sh(f"rm -rf {shlex.quote(dbg_dir)}", check=False)


def validate_extra_env(extra_env: str, *, forbid: tuple[str, ...] = ()) -> list[str]:
    if not extra_env.strip():
        return []
    tokens = [tok.strip() for tok in extra_env.split(",") if tok.strip()]
    for tok in tokens:
        key = tok.split("=", 1)[0].strip()
        if key in forbid:
            raise ValueError(f"Forbidden env variable in this suite: {key}")
    return tokens


def parse_vk_windows(log_text: str) -> list[dict]:
    vk_re = re.compile(
        r"\[vk\] t=([\d.]+) frame (\d+) ([\d.]+) fps max (\d+)ms level \S+ "
        r"\((\d+) draws, (\d+) skipped, (\d+) passes, (\d+) dispatches \((\d+) chained\), "
        r"(\d+) flushes, wait (\d+)ms, compile (\d+) \(waited (\d+)ms.*?\), "
        r"fbcopy (\d+) \(read (\d+), breaks (\d+)\).*?gpu mem (\d+)MB"
    )
    rows = []
    prev_frame = 0
    for line in log_text.splitlines():
        m = vk_re.search(line)
        if not m:
            continue
        t_s = float(m.group(1))
        frame = int(m.group(2))
        df = frame - prev_frame
        prev_frame = frame
        if df <= 0:
            continue
        rows.append({
            "t": t_s,
            "frame": frame,
            "df": df,
            "fps": float(m.group(3)),
            "max_ms": int(m.group(4)),
            "draws": int(m.group(5)),
            "draws_f": int(m.group(5)) / df,
            "skipped": int(m.group(6)),
            "passes": int(m.group(7)),
            "passes_f": int(m.group(7)) / df,
            "dispatches": int(m.group(8)),
            "flushes": int(m.group(10)),
            "wait_ms": int(m.group(11)),
            "compile": int(m.group(12)),
            "compile_wait_ms": int(m.group(13)),
            "fbcopy": int(m.group(14)),
            "gpu_mem_mb": int(m.group(18)),
        })
    return rows


# ---------------------------------------------------------------------------
# Subcommand: visual-tower
# ---------------------------------------------------------------------------

def _build_tower_replay(trace_out: Path, variant: str) -> int:
    guided_src = REPO_ROOT / "android/out/pr5test/fix-20261203/guided.txt"
    if not guided_src.is_file():
        raise FileNotFoundError(f"Missing guided input source: {guided_src}")
    data = guided_src.read_text().splitlines()[1:]
    aseq = [(60, 6, 1 << 10), (450, 6, 2), (510, 6, 1 << 10), (750, 6, 2), (810, 120, 1 << 14)]
    prefix = []
    for f in range(1000):
        btn = sum(mask for start, dur, mask in aseq if start <= f < start + dur)
        prefix.append(f"{round(f * 1000 / 30)} {btn:x} 0 0 0 0 0")
    if variant != "baseline":
        rows = data[:5200] if variant == "guidedforward" else data
        for row in rows:
            t_ms, *inputs = row.split()[:7]
            prefix.append(" ".join([str(33333 + int(t_ms)), *inputs]))
    if variant == "guidedforward":
        pose_mod_dir = REPO_ROOT / "android/out/pr5test/route-reference-20261203"
        ref_log = NATIVE60_DIR / "menu89l_ground/game.log"
        if not (pose_mod_dir / "poses.py").is_file() or not ref_log.is_file():
            raise FileNotFoundError(f"Missing pose guidance files under {pose_mod_dir} / {ref_log}")
        sys.path.insert(0, str(pose_mod_dir))
        from poses import load as load_poses  # type: ignore
        poses = load_poses(ref_log)
        for i in range(1000, len(prefix)):
            if i in poses:
                prefix[i] += " " + " ".join(format(a, ".7g") for a in poses[i])
    trace_out.write_text("# totk_input v2\n" + "\n".join(prefix) + "\n")
    return len(prefix)


def _check_weapon003_alpha(icons_tar: Path) -> int | None:
    if not icons_tar.is_file():
        return None
    from PIL import Image
    import numpy as np
    with tarfile.open(icons_tar) as tf:
        for m in tf.getmembers():
            if m.name.endswith("Weapon_003.png"):
                im = np.array(Image.open(io.BytesIO(tf.extractfile(m).read())))
                if im.ndim == 3 and im.shape[2] == 4:
                    return int((im[:, :, 3] > 0).sum())
                return 0
    return None


def _discover_video_parts(run_dir: Path) -> list[Path]:
    parts = sorted(run_dir.glob("part*.mp4"))
    if parts:
        return parts
    return sorted(
        p for p in run_dir.glob("*.mp4")
        if "comparison" not in p.name.lower() and "compare" not in p.name.lower()
    )


def _load_camera_poses(log_path: Path) -> tuple[int | None, dict[int, "np.ndarray"]]:
    """Parse world-camera target + view direction keyed by (frame - replay_origin), matching poses.py."""
    import numpy as np
    if not log_path.is_file():
        return None, {}
    fd_re = re.compile(r"\[fd\] f=(\d+)")
    start_re = re.compile(r"\[input\] (?:recording|replay) started at frame (\d+)")
    near_re = re.compile(r" pos ([-.\d]+) ([-.\d]+) ([-.\d]+) at ([-.\d]+) ([-.\d]+) ([-.\d]+) fovy")
    frame: int | None = None
    anchor: int | None = None
    samples: dict[int, np.ndarray] = {}
    with log_path.open(errors="replace") as fp:
        for line in fp:
            m = fd_re.search(line)
            if m:
                frame = int(m.group(1))
                continue
            m = start_re.search(line)
            if m:
                anchor = int(m.group(1))
                continue
            if anchor is not None and frame is not None:
                m = near_re.search(line)
                if m:
                    v = np.array([float(s) for s in m.groups()], dtype=np.float64)
                    target = v[3:]
                    direction = target - v[:3]
                    norm = float(np.linalg.norm(direction))
                    if frame >= anchor and np.any(target) and norm > 0.1:
                        samples[frame - anchor] = np.r_[target, direction / norm]
    return anchor, samples


def _build_hud_mask_480() -> "np.ndarray":
    """Return (216, 480) boolean mask where True = gameplay area (HUD & touch overlays masked out)."""
    import numpy as np
    m = np.ones((216, 480), dtype=bool)
    # Top-left frame stamp + hearts/stamina + perf bar corner
    m[0:38, 0:155] = False
    # Top perf HUD bar strip
    m[0:12, :] = False
    # Top-right HUD widgets / clock / buttons
    m[0:62, 395:480] = False
    # Bottom-right minimap + clock/temperature/noise gauge
    m[135:216, 380:480] = False
    # Bottom-left touch stick / d-pad / weapon prompts
    m[130:216, 0:115] = False
    # Mid-left & mid-right touch overlay buttons
    m[90:216, 0:75] = False
    m[90:216, 405:480] = False
    # Bottom button-prompt strip
    m[194:216, :] = False
    return m


def _erode3x3_batch(mask: "np.ndarray") -> "np.ndarray":
    """3x3 morphological erosion over (B, H, W) bool array to eliminate 1-2px pan streaks."""
    import numpy as np
    out = np.zeros_like(mask)
    out[:, 1:-1, 1:-1] = (
        mask[:, 0:-2, 0:-2] & mask[:, 0:-2, 1:-1] & mask[:, 0:-2, 2:] &
        mask[:, 1:-1, 0:-2] & mask[:, 1:-1, 1:-1] & mask[:, 1:-1, 2:] &
        mask[:, 2:,   0:-2] & mask[:, 2:,   1:-1] & mask[:, 2:,   2:]
    )
    return out


def _majority3x3_batch(mask: "np.ndarray", min_neighbors: int = 6) -> "np.ndarray":
    """Keep center pixels with at least min_neighbors active in their 3x3 neighborhood."""
    import numpy as np
    c = mask.astype(np.uint8)
    s = (
        c[:, 0:-2, 0:-2] + c[:, 0:-2, 1:-1] + c[:, 0:-2, 2:] +
        c[:, 1:-1, 0:-2] + c[:, 1:-1, 1:-1] + c[:, 1:-1, 2:] +
        c[:, 2:,   0:-2] + c[:, 2:,   1:-1] + c[:, 2:,   2:]
    )
    out = np.zeros_like(mask)
    out[:, 1:-1, 1:-1] = mask[:, 1:-1, 1:-1] & (s >= min_neighbors)
    return out


def _load_tsv_times(mp4_path: Path) -> dict[int, float]:
    import numpy as np
    tab = mp4_path.with_suffix(".tsv")
    if not tab.is_file():
        return {}
    try:
        arr = np.loadtxt(tab, skiprows=1)
    except Exception:
        return {}
    if arr.ndim == 2 and arr.shape[1] >= 3:
        return {int(r[2]): float(r[1]) for r in arr}
    if arr.ndim == 1 and len(arr) >= 3:
        return {int(arr[2]): float(arr[1])}
    return {}


def _extract_stamped_frames(
    parts: list[Path],
    target_frames: set[int],
    *,
    width: int = 480,
    height: int = 216,
    frame_to_part: dict[int, Path] | None = None,
) -> dict[int, "np.ndarray"]:
    """Extract specific stamped frames at (width, height) RGB24 using .tsv seek when available."""
    import numpy as np
    if not target_frames or not parts:
        return {}
    scale = height / 216.0
    xy = (2.6 * scale + (np.arange(18) + 0.5) * 32.0 * height / 1256.0).astype(int)
    y0 = max(0, int(round(2 * scale)))
    y1 = max(y0 + 1, int(round(4 * scale)))
    frame_bytes = width * height * 3

    by_part: dict[Path, set[int]] = {}
    if frame_to_part:
        for f in target_frames:
            mp4 = frame_to_part.get(f)
            if mp4 is not None:
                by_part.setdefault(mp4, set()).add(f)
    if not by_part:
        for mp4 in parts:
            by_part[mp4] = set(target_frames)

    out: dict[int, np.ndarray] = {}
    for mp4, want in by_part.items():
        pending = want - out.keys()
        if not pending:
            continue
        times = _load_tsv_times(mp4)
        if times:
            t_min, t_max = min(times), max(times)
            if max(pending) < t_min - 2 or min(pending) > t_max + 2:
                continue
        # Group contiguous spans (gap <= 180 frames) when .tsv seek is available;
        # without .tsv, decode in a single sequential pass to avoid redundant scans.
        sorted_p = sorted(pending)
        if not times:
            groups: list[list[int]] = [sorted_p]
        else:
            groups = [[sorted_p[0]]]
            for f in sorted_p[1:]:
                if f - groups[-1][-1] <= 180:
                    groups[-1].append(f)
                else:
                    groups.append([f])
        for grp in groups:
            g_want = set(grp)
            g_max = grp[-1]
            cmd = ["ffmpeg", "-loglevel", "fatal", "-threads", "4"]
            if times:
                g_min = grp[0]
                t_start = times.get(g_min)
                if t_start is None:
                    # Find closest earlier timestamp
                    earlier = [times[k] for k in times if k <= g_min]
                    t_start = max(earlier) if earlier else 0.0
                if t_start > 1.2:
                    cmd += ["-ss", f"{max(0.0, t_start - 1.0):.3f}"]
            cmd += [
                "-i", str(mp4),
                "-vf", f"scale={width}:{height}",
                "-fps_mode", "passthrough",
                "-pix_fmt", "rgb24",
                "-f", "rawvideo",
                "-",
            ]
            proc = sp.Popen(cmd, stdout=sp.PIPE)
            assert proc.stdout is not None
            try:
                while raw := proc.stdout.read(frame_bytes):
                    if len(raw) < frame_bytes:
                        break
                    im = np.frombuffer(raw, dtype=np.uint8).reshape(height, width, 3)
                    bits = im[y0:y1, xy].mean((0, 2))
                    if bits[0] < 195 or bits[-1] > 55:
                        continue
                    f = sum(1 << j for j, x in enumerate(bits[1:17]) if x > 127)
                    if f in g_want:
                        out[f] = im.copy()
                        g_want.discard(f)
                        if not g_want:
                            break
                    if f > g_max + 4:
                        break
            finally:
                proc.stdout.close()
                proc.terminate()
                proc.wait()
    return out


def _parse_game_log_fd(game_log: Path) -> dict:
    """Parse [fd] lines, replay origin, world frames, post-warmup skips, and pressure evictions."""
    origin = 0
    has_origin = False
    world_frames: set[int] = set()
    non_world_frames: set[int] = set()
    skip_by_frame: dict[int, tuple[int, int]] = {}
    eviction_count = 0

    if not game_log.is_file():
        return {
            "origin": 0,
            "has_origin": False,
            "world_frames": world_frames,
            "non_world_frames": non_world_frames,
            "skip_by_frame": skip_by_frame,
            "post_warmup_skip_frames": [],
            "eviction_count": 0,
        }

    orig_re = re.compile(r"replay started at frame (\d+)")
    fd_re = re.compile(r"\[fd\] f=(\d+) sub=(\d+) iss=(\d+)")
    evict_re = re.compile(r"\[vk\].*pressure eviction", re.I)

    with game_log.open(errors="replace") as fp:
        for line in fp:
            if not has_origin:
                mo = orig_re.search(line)
                if mo:
                    origin = int(mo.group(1))
                    has_origin = True
            if evict_re.search(line):
                eviction_count += 1
            mf = fd_re.search(line)
            if mf:
                f = int(mf.group(1))
                sub = int(mf.group(2))
                iss = int(mf.group(3))
                # World frames render to 1600x896 or 1280x720 scene targets;
                # pure menu transitions (e.g. f=1613, f=2063) only use 1920x1080/3f.
                is_world = ("1600x896" in line) or ("1280x720" in line)
                if is_world:
                    world_frames.add(f)
                    if sub != iss:
                        skip_by_frame[f] = (sub, iss)
                else:
                    non_world_frames.add(f)

    warmup_cutoff = origin + 600 if has_origin else 600
    post_warmup_skips = [
        {"frame": f, "sub": sub, "iss": iss, "skipped": sub - iss}
        for f, (sub, iss) in sorted(skip_by_frame.items())
        if f >= warmup_cutoff and sub > iss
    ]
    return {
        "origin": origin,
        "has_origin": has_origin,
        "world_frames": world_frames,
        "non_world_frames": non_world_frames,
        "skip_by_frame": skip_by_frame,
        "post_warmup_skip_frames": post_warmup_skips,
        "eviction_count": eviction_count,
    }


def _compute_tower_roi_targets(run_dir: Path, origin: int) -> tuple[set[int], set[int]]:
    """Compute pose-matched frame sets for Trạm Quan Sát Event 1 (road f4664) & Event 2 (grass f7662)."""
    import numpy as np
    ref_log = NATIVE60_DIR / "tower89l_guidedforward/game.log"
    game_log = run_dir / "game.log"
    if not ref_log.is_file() or not game_log.is_file() or origin <= 0:
        return set(), set()
    ref_orig, ref_poses = _load_camera_poses(ref_log)
    run_orig, run_poses = _load_camera_poses(game_log)
    if not ref_poses or not run_poses:
        return set(), set()
    ref_base = ref_orig if ref_orig is not None else 1549
    run_base = run_orig if run_orig is not None else origin
    sets: list[set[int]] = []
    for target_f in (4664, 7662):
        ofs = target_f - ref_base
        if ofs not in ref_poses:
            sets.append(set())
            continue
        v = ref_poses[ofs]
        valid = {
            i + run_base for i, c in run_poses.items()
            if abs(i - ofs) <= 360
            and float(np.linalg.norm(c[:3] - v[:3])) <= 1.0
            and float(v[3:] @ c[3:]) >= float(np.cos(np.radians(3.0)))
        }
        sets.append(valid)
    return sets[0], sets[1]


def _score_roi_crops(crops: dict[int, "np.ndarray"], valid: set[int], *, darker_only: bool) -> list[list[int]]:
    import numpy as np
    scores: list[tuple[int, int, int]] = []
    for f in sorted(valid):
        for n in (1, 2, 3):
            if not all((k in crops) for k in range(f - 1, f + n + 1)):
                continue
            left, right = crops[f - 1], crops[f + n]
            stable = np.max(np.abs(left - right), axis=2) < 9
            for k in range(f, f + n):
                mid = crops[k]
                if darker_only:
                    diff = np.minimum((left - mid).mean(axis=2), (right - mid).mean(axis=2))
                else:
                    diff = np.minimum(
                        np.max(np.abs(mid - left), axis=2),
                        np.max(np.abs(mid - right), axis=2),
                    )
                stable &= diff > 11
            scores.append((int(stable.sum()), f, n))
    selected: list[list[int]] = []
    for px, f, n in sorted(scores, reverse=True):
        if all(abs(f - x[1]) > 5 for x in selected):
            selected.append([px, f, n])
        if len(selected) >= 5:
            break
    return selected


def scan_full_video_pulses(run_dir: Path | str, screenshot_dir: Path | str | None = None) -> dict:
    """Full-video sky + world pulse scanner with HUD mask, [fd] world/skip/eviction audit, and ROI checks."""
    import numpy as np

    run_path = Path(run_dir)
    fd_info = _parse_game_log_fd(run_path / "game.log")
    origin: int = fd_info["origin"]
    world_frames: set[int] = fd_info["world_frames"]
    non_world_frames: set[int] = fd_info["non_world_frames"]
    skip_by_frame: dict[int, tuple[int, int]] = fd_info["skip_by_frame"]
    post_warmup_skips: list[dict] = fd_info["post_warmup_skip_frames"]
    eviction_count: int = fd_info["eviction_count"]
    severe_skips = [row for row in post_warmup_skips if row["skipped"] >= 5]

    parts = _discover_video_parts(run_path)
    valid_road, valid_grass = _compute_tower_roi_targets(run_path, origin)
    road_box = (58, 7, 212, 71)
    grass_box = (310, 38, 404, 92)
    road_need = {k for f in valid_road for k in range(f - 1, f + 4)}
    grass_need = {k for f in valid_grass for k in range(f - 1, f + 4)}

    xy = (2.6 + (np.arange(18) + 0.5) * 32.0 * 216.0 / 1256.0).astype(int)
    binned: dict[int, np.ndarray] = {}
    frame_to_part: dict[int, Path] = {}
    road_crops: dict[int, np.ndarray] = {}
    grass_crops: dict[int, np.ndarray] = {}
    frame_bytes = 480 * 216 * 3

    for mp4 in parts:
        cmd = [
            "ffmpeg", "-loglevel", "fatal", "-threads", "4", "-i", str(mp4),
            "-vf", "scale=480:216", "-fps_mode", "passthrough",
            "-pix_fmt", "rgb24", "-f", "rawvideo", "-",
        ]
        proc = sp.Popen(cmd, stdout=sp.PIPE)
        assert proc.stdout is not None
        try:
            while raw := proc.stdout.read(frame_bytes):
                if len(raw) < frame_bytes:
                    break
                im = np.frombuffer(raw, dtype=np.uint8).reshape(216, 480, 3)
                bits = im[2:4, xy].mean((0, 2))
                if bits[0] < 195 or bits[-1] > 55:
                    continue
                f = sum(1 << j for j, x in enumerate(bits[1:17]) if x > 127)
                frame_to_part[f] = mp4
                if f in road_need:
                    a, b, c, e = road_box
                    road_crops[f] = im[b:e, a:c].astype(np.int16)
                if f in grass_need:
                    a, b, c, e = grass_box
                    grass_crops[f] = im[b:e, a:c].astype(np.int16)
                # Keep only world frames (if [fd] log exists) at or after replay origin
                if f < origin:
                    continue
                if world_frames and f not in world_frames:
                    continue
                im16 = im.astype(np.uint16)
                binned[f] = (
                    (im16[0::2, 0::2] + im16[0::2, 1::2] + im16[1::2, 0::2] + im16[1::2, 1::2]) >> 2
                ).astype(np.uint8)
        finally:
            proc.stdout.close()
            proc.wait()

    mask480 = _build_hud_mask_480()
    mask240 = mask480.reshape(108, 2, 240, 2).all(axis=(1, 3))
    sky_y_240 = int(108 * 0.36)  # top 36% = SKY/UPPER, bottom 64% = WORLD
    sky_m = mask240.copy()
    sky_m[sky_y_240:, :] = False
    wld_m = mask240.copy()
    wld_m[:sky_y_240, :] = False

    sky_raw: list[dict] = []
    wld_raw: list[dict] = []

    f_list = sorted(binned)
    if len(f_list) >= 3:
        arr = np.stack([binned[f] for f in f_list], axis=0).astype(np.int16)
        f_arr = np.array(f_list, dtype=np.int32)
        del binned

        for dur in (1, 2):
            step = dur + 1
            valid_i = np.where((f_arr[step:] - f_arr[:-step]) == step)[0]
            for c0 in range(0, len(valid_i), 256):
                idx = valid_i[c0:c0 + 256]
                L = arr[idx]
                R = arr[idx + step]
                ep = np.max(np.abs(L - R), axis=3)
                ep_mean = ep[:, mask240].mean(axis=1)

                imp_min = np.full(ep.shape, 999, dtype=np.int16)
                for s in range(1, dur + 1):
                    M = arr[idx + s]
                    lin = ((L + R) >> 1) if dur == 1 else ((L * (3 - s) + R * s) // 3)
                    d_lin = np.max(np.abs(M - lin), axis=3)
                    d_end = np.minimum(np.max(np.abs(M - L), axis=3), np.max(np.abs(M - R), axis=3))
                    imp_min = np.minimum(imp_min, np.minimum(d_lin, d_end))

                # 3x3 morphological erosion removes thin-object camera-pan streaks while preserving 2D flickers/dropouts
                er20 = _erode3x3_batch((ep < 12) & (imp_min > 20))
                er35 = _erode3x3_batch((ep < 18) & (imp_min > 35))
                er_any = er20 | er35

                s_er = er_any[:, sky_m].sum(axis=1)
                w_er = er_any[:, wld_m].sum(axis=1)

                # For skipped-draw frames under heavy camera motion, also check relaxed ep bound
                skip_hi_mask = np.array(
                    [
                        (skip_by_frame.get(int(f_arr[i + 1]), (0, 0))[0] - skip_by_frame.get(int(f_arr[i + 1]), (0, 0))[1]) >= 5
                        for i in idx
                    ],
                    dtype=bool,
                )
                s_sk = np.zeros(len(idx), dtype=np.int32)
                w_sk = np.zeros(len(idx), dtype=np.int32)
                if np.any(skip_hi_mask):
                    sub_i = np.where(skip_hi_mask)[0]
                    maj_sk = _majority3x3_batch((ep[sub_i] < 24) & (imp_min[sub_i] > 24), min_neighbors=6)
                    s_sk[sub_i] = maj_sk[:, sky_m].sum(axis=1)
                    w_sk[sub_i] = maj_sk[:, wld_m].sum(axis=1)

                for k in range(len(idx)):
                    f = int(f_arr[idx[k] + 1])
                    em = float(ep_mean[k])
                    sub_d, iss_d = skip_by_frame.get(f, (0, 0))
                    sk = max(0, sub_d - iss_d)
                    se = int(s_er[k])
                    we = int(w_er[k])

                    # Three physically grounded motion tiers:
                    # 1. Static / slow camera (ep_mean <= 8.5): any coherent 2D patch >= 40 sky / >= 60 world
                    # 2. Moderate motion (8.5 < ep_mean <= 18.0): massive patch (>= 220 sky / >= 300 world)
                    #    OR draw-skip confirmed (>= 35 sky / >= 50 world with sk >= 5)
                    # 3. Fast motion (ep_mean > 18.0): skip-confirmed dropout only (sk >= 5 and maj_sk >= 25 sky / >= 40 world)
                    sky_hit_px = 0
                    wld_hit_px = 0
                    if em <= 8.5:
                        if se >= 40:
                            sky_hit_px = se
                        if we >= 60:
                            wld_hit_px = we
                    elif em <= 18.0:
                        if se >= 220 or (sk >= 5 and max(se, int(s_sk[k])) >= 35):
                            sky_hit_px = max(se, int(s_sk[k])) if sk >= 5 else se
                        if we >= 300 or (sk >= 5 and max(we, int(w_sk[k])) >= 50):
                            wld_hit_px = max(we, int(w_sk[k])) if sk >= 5 else we
                    else:
                        if sk >= 5:
                            if int(s_sk[k]) >= 25:
                                sky_hit_px = int(s_sk[k])
                            if int(w_sk[k]) >= 40:
                                wld_hit_px = int(w_sk[k])

                    if sky_hit_px > 0:
                        hit_m = (er_any[k] & sky_m) if se > 0 else ((ep[k] < 24) & (imp_min[k] > 24) & sky_m)
                        mean_i = float(imp_min[k][hit_m].mean()) if np.any(hit_m) else 0.0
                        sky_raw.append({
                            "frame": f,
                            "dur": dur,
                            "px": sky_hit_px,
                            "mean_imp": round(mean_i, 1),
                            "ep_mean": round(em, 1),
                            "skipped_draws": sk,
                        })
                    if wld_hit_px > 0:
                        hit_m = (er_any[k] & wld_m) if we > 0 else ((ep[k] < 24) & (imp_min[k] > 24) & wld_m)
                        mean_i = float(imp_min[k][hit_m].mean()) if np.any(hit_m) else 0.0
                        wld_raw.append({
                            "frame": f,
                            "dur": dur,
                            "px": wld_hit_px,
                            "mean_imp": round(mean_i, 1),
                            "ep_mean": round(em, 1),
                            "skipped_draws": sk,
                        })

    def _dedup_pulses(events: list[dict]) -> list[dict]:
        chosen: list[dict] = []
        for row in sorted(events, key=lambda r: (r["px"], r["skipped_draws"]), reverse=True):
            if all(abs(row["frame"] - x["frame"]) > 5 for x in chosen):
                chosen.append(row)
        return sorted(chosen, key=lambda r: r["frame"])

    sky_pulses = _dedup_pulses(sky_raw)
    world_pulses = _dedup_pulses(wld_raw)

    road_top = _score_roi_crops(road_crops, valid_road, darker_only=True) if valid_road else []
    grass_top = _score_roi_crops(grass_crops, valid_grass, darker_only=False) if valid_grass else []
    road_pulse_px = road_top[0][0] if road_top else 0
    grass_pulse_px = grass_top[0][0] if grass_top else 0

    # 480x216 static-background verification & optional diagnostic PNG export
    saved_screenshots: list[str] = []
    verify_targets: list[tuple[str, int, int]] = []
    for ev in sky_pulses[:6]:
        verify_targets.append(("sky", ev["frame"], ev["dur"]))
    for ev in world_pulses[:6]:
        if all(t[1] != ev["frame"] for t in verify_targets):
            verify_targets.append(("world", ev["frame"], ev["dur"]))
    if road_pulse_px >= 150 and road_top:
        if all(t[1] != road_top[0][1] for t in verify_targets):
            verify_targets.append(("road", road_top[0][1], road_top[0][2]))
    if grass_pulse_px >= 150 and grass_top:
        if all(t[1] != grass_top[0][1] for t in verify_targets):
            verify_targets.append(("grass", grass_top[0][1], grass_top[0][2]))

    if parts and (verify_targets or screenshot_dir is not None):
        need_480: set[int] = set()
        for _, f, dur in verify_targets:
            need_480.update((f - 1, f, f + dur))
        # If clean run & screenshot_dir requested, also grab key checkpoint frames if present
        checkpoints: list[tuple[str, int]] = []
        if screenshot_dir is not None and not verify_targets and f_list:
            for lbl, valid_s in [("road_chk", valid_road), ("grass_chk", valid_grass)]:
                in_vid = sorted(valid_s & set(f_list))
                if in_vid:
                    mid_f = in_vid[len(in_vid) // 2]
                    checkpoints.append((lbl, mid_f))
                    need_480.add(mid_f)
            if not checkpoints:
                mid_f = f_list[len(f_list) // 2]
                checkpoints.append(("world_mid", mid_f))
                need_480.add(mid_f)

        imgs_480 = _extract_stamped_frames(parts, need_480, width=480, height=216, frame_to_part=frame_to_part)
        sky_y_480 = int(216 * 0.36)
        sky480_m = mask480.copy()
        sky480_m[sky_y_480:, :] = False
        wld480_m = mask480.copy()
        wld480_m[:sky_y_480, :] = False

        # Attach 480x216 static-background pixel counts to pulse records
        for plist, rmask in ((sky_pulses, sky480_m), (world_pulses, wld480_m)):
            for ev in plist:
                f, dur = ev["frame"], ev["dur"]
                if all(k in imgs_480 for k in (f - 1, f, f + dur)):
                    L = imgs_480[f - 1].astype(np.int16)
                    M = imgs_480[f].astype(np.int16)
                    R = imgs_480[f + dur].astype(np.int16)
                    ep480 = np.max(np.abs(L - R), axis=2)
                    imp480 = np.minimum(np.max(np.abs(M - L), axis=2), np.max(np.abs(M - R), axis=2))
                    ev["px480"] = int(((ep480 < 14) & (imp480 > 20) & rmask).sum())

        if screenshot_dir is not None:
            from PIL import Image
            sdir = Path(screenshot_dir)
            sdir.mkdir(parents=True, exist_ok=True)
            for tag_kind, f, dur in verify_targets:
                if f in imgs_480:
                    out_single = sdir / f"{tag_kind}_f{f}.png"
                    Image.fromarray(imgs_480[f]).save(out_single)
                    saved_screenshots.append(str(out_single))
                if all(k in imgs_480 for k in (f - 1, f, f + dur)):
                    trip = np.concatenate([imgs_480[f - 1], imgs_480[f], imgs_480[f + dur]], axis=1)
                    out_trip = sdir / f"{tag_kind}_f{f}_triplet.png"
                    Image.fromarray(trip).save(out_trip)
                    saved_screenshots.append(str(out_trip))
            for lbl, f in checkpoints:
                if f in imgs_480:
                    out_chk = sdir / f"{lbl}_f{f}.png"
                    Image.fromarray(imgs_480[f]).save(out_chk)
                    saved_screenshots.append(str(out_chk))

    fail_reasons: list[str] = []
    if not parts:
        fail_reasons.append("no_video_files")
    if eviction_count > 0:
        fail_reasons.append(f"eviction_count={eviction_count}")
    if sky_pulses:
        fail_reasons.append(f"sky_pulses={len(sky_pulses)}")
    if world_pulses:
        fail_reasons.append(f"world_pulses={len(world_pulses)}")
    if road_pulse_px >= 150:
        fail_reasons.append(f"road_pulse_px={road_pulse_px}")
    if grass_pulse_px >= 150:
        fail_reasons.append(f"grass_pulse_px={grass_pulse_px}")
    if severe_skips:
        fail_reasons.append(f"severe_post_warmup_skips={len(severe_skips)}")

    return {
        "run_dir": str(run_path),
        "replay_origin": origin,
        "world_frames": len(world_frames),
        "video_world_frames": len(f_list),
        "non_world_frames": len(non_world_frames),
        "eviction_count": eviction_count,
        "post_warmup_skip_frames": post_warmup_skips,
        "severe_skip_frames": severe_skips,
        "sky_pulses": sky_pulses,
        "world_pulses": world_pulses,
        "road_pulse_px": road_pulse_px,
        "road_pulse_top": road_top,
        "grass_pulse_px": grass_pulse_px,
        "grass_pulse_top": grass_top,
        "saved_screenshots": saved_screenshots,
        "fail_reasons": fail_reasons,
        "verdict": "PASS" if not fail_reasons else "FAIL",
    }


def _print_audit_summary(report: dict) -> None:
    print("\n=== audit-video Summary ===")
    print(f"  run_dir               : {report['run_dir']}")
    print(f"  world_frames          : {report['world_frames']} (video={report['video_world_frames']}, non_world_filtered={report['non_world_frames']})")
    print(f"  eviction_count        : {report['eviction_count']}")
    sk_all = report["post_warmup_skip_frames"]
    sk_sev = report["severe_skip_frames"]
    sk_top = sorted(sk_all, key=lambda r: r["skipped"], reverse=True)[:5]
    print(f"  post_warmup_skips     : {len(sk_all)} frames ({len(sk_sev)} severe >=5), top={[(r['frame'], r['skipped']) for r in sk_top]}")
    print(f"  sky_pulses            : {len(report['sky_pulses'])} -> {[(p['frame'], p['dur'], p['px'], p['skipped_draws']) for p in report['sky_pulses'][:8]]}")
    print(f"  world_pulses          : {len(report['world_pulses'])} -> {[(p['frame'], p['dur'], p['px'], p['skipped_draws']) for p in report['world_pulses'][:8]]}")
    print(f"  road_pulse_px         : {report['road_pulse_px']} (top={report['road_pulse_top'][:3]})")
    print(f"  grass_pulse_px        : {report['grass_pulse_px']} (top={report['grass_pulse_top'][:3]})")
    if report["saved_screenshots"]:
        print(f"  saved_screenshots     : {len(report['saved_screenshots'])} files")
    print(f"  verdict               : {report['verdict']}" + (f" ({', '.join(report['fail_reasons'])})" if report["fail_reasons"] else ""))


def cmd_audit_video(args: argparse.Namespace) -> int:
    report = scan_full_video_pulses(args.run_dir, screenshot_dir=args.screenshot_dir)
    _print_audit_summary(report)
    if args.json_out:
        Path(args.json_out).write_text(json.dumps(report, indent=2))
    print("\n" + json.dumps({
        "world_frames": report["world_frames"],
        "eviction_count": report["eviction_count"],
        "post_warmup_skip_frames": len(report["post_warmup_skip_frames"]),
        "severe_skip_frames": len(report["severe_skip_frames"]),
        "sky_pulses": report["sky_pulses"],
        "world_pulses": report["world_pulses"],
        "road_pulse_px": report["road_pulse_px"],
        "grass_pulse_px": report["grass_pulse_px"],
        "verdict": report["verdict"],
    }, indent=2))
    return 0 if report["verdict"] == "PASS" else 1


# ---------------------------------------------------------------------------
# Subcommand: compare-video (side-by-side A/B aligned MP4)
# ---------------------------------------------------------------------------

def _match_pose_frame(
    f_a: int,
    origin_a: int | None,
    poses_a: dict[int, "np.ndarray"],
    origin_b: int | None,
    poses_b: dict[int, "np.ndarray"],
    search_radius: int = 120,
) -> tuple[int, float | None, float | None]:
    """Map frame f_a in run A to best camera-pose-matched frame f_b in run B."""
    import numpy as np
    oa = origin_a if origin_a is not None else 0
    ob = origin_b if origin_b is not None else 0
    ofs_a = f_a - oa
    fallback_b = ofs_a + ob
    if not poses_a or not poses_b or ofs_a not in poses_a:
        return fallback_b, None, None
    va = poses_a[ofs_a]
    best: tuple[float, int, float, float] | None = None
    for ofs_b in range(ofs_a - search_radius, ofs_a + search_radius + 1):
        vb = poses_b.get(ofs_b)
        if vb is None:
            continue
        dist = float(np.linalg.norm(vb[:3] - va[:3]))
        cos_a = float(np.clip(va[3:] @ vb[3:], -1.0, 1.0))
        ang = float(np.degrees(np.arccos(cos_a)))
        # Score prioritizes spatial match, then view angle, then temporal proximity
        score = dist * 4.0 + ang * 0.25 + abs(ofs_b - ofs_a) * 0.005
        if best is None or score < best[0]:
            best = (score, ofs_b + ob, dist, ang)
    if best is None:
        return fallback_b, None, None
    return best[1], round(best[2], 3), round(best[3], 2)


def _render_labeled_pair(
    im_a: "np.ndarray",
    im_b: "np.ndarray",
    text_a: str,
    text_b: str,
    *,
    highlight: bool = False,
    bar_h: int = 32,
) -> bytes:
    from PIL import Image, ImageDraw
    import numpy as np
    h, w, _ = im_a.shape
    canvas = np.zeros((h + bar_h, w * 2, 3), dtype=np.uint8)
    canvas[bar_h:, :w] = im_a
    canvas[bar_h:, w:] = im_b
    # Subtle top bar & center divider
    bg = (48, 22, 22) if highlight else (20, 24, 30)
    canvas[:bar_h, :] = bg
    canvas[:, w - 1:w + 1] = (220, 220, 220) if highlight else (90, 96, 110)
    pil_im = Image.fromarray(canvas)
    draw = ImageDraw.Draw(pil_im)
    tc = (255, 230, 120) if highlight else (240, 244, 248)
    draw.text((10, max(4, (bar_h - 12) // 2)), text_a, fill=tc)
    draw.text((w + 10, max(4, (bar_h - 12) // 2)), text_b, fill=tc)
    return pil_im.tobytes()


def cmd_compare_video(args: argparse.Namespace) -> int:
    import numpy as np

    dir_a = Path(args.dir_before)
    dir_b = Path(args.dir_after)
    out_mp4 = Path(args.out)
    out_mp4.parent.mkdir(parents=True, exist_ok=True)
    label_a = args.label_a or dir_a.name
    label_b = args.label_b or dir_b.name

    parts_a = _discover_video_parts(dir_a)
    parts_b = _discover_video_parts(dir_b)
    if not parts_a or not parts_b:
        raise FileNotFoundError(f"Missing mp4 files in {dir_a} ({len(parts_a)}) or {dir_b} ({len(parts_b)})")

    orig_a, poses_a = _load_camera_poses(dir_a / "game.log")
    orig_b, poses_b = _load_camera_poses(dir_b / "game.log")

    if args.focus_frame is not None:
        # Focused slow-motion comparison clip around focus_frame +/- span
        focus_a = int(args.focus_frame)
        span = max(1, int(args.span))
        slow = max(1, int(args.slow if args.slow is not None else 6))
        focus_b, gap_m, ang_deg = _match_pose_frame(focus_a, orig_a, poses_a, orig_b, poses_b)
        delta = focus_b - focus_a
        want_a = set(range(focus_a - span, focus_a + span + 1))
        want_b = set(range(focus_b - span, focus_b + span + 1))

        pw, ph, bar_h = 960, 432, 36
        imgs_a = _extract_stamped_frames(parts_a, want_a, width=pw, height=ph)
        imgs_b = _extract_stamped_frames(parts_b, want_b, width=pw, height=ph)

        pairs: list[tuple[int, int]] = []
        for fa in range(focus_a - span, focus_a + span + 1):
            if fa not in imgs_a:
                continue
            fb = fa + delta
            if fb not in imgs_b:
                # Snap within +/- 2 frames if single frame was dropped by screenrecord
                for d_snap in (-1, 1, -2, 2):
                    if (fb + d_snap) in imgs_b:
                        fb = fb + d_snap
                        break
            if fb in imgs_b:
                pairs.append((fa, fb))
        if not pairs:
            raise RuntimeError(f"No overlapping stamped frames around focus A={focus_a} (got {len(imgs_a)}) / B={focus_b} (got {len(imgs_b)})")

        enc_cmd = [
            "ffmpeg", "-y", "-loglevel", "error",
            "-f", "rawvideo", "-pix_fmt", "rgb24",
            "-s", f"{pw * 2}x{ph + bar_h}", "-r", "30", "-i", "-",
            "-c:v", "libx264", "-preset", "fast", "-crf", "18",
            "-pix_fmt", "yuv420p", "-movflags", "+faststart", str(out_mp4),
        ]
        enc = sp.Popen(enc_cmd, stdin=sp.PIPE)
        assert enc.stdin is not None
        try:
            for fa, fb in pairs:
                is_hi = (fa == focus_a)
                ta = f"{label_a} | f={fa}" + ("  [FOCUS]" if is_hi else "")
                tb = f"{label_b} | f={fb} (slow {slow}x)"
                frame_bytes = _render_labeled_pair(imgs_a[fa], imgs_b[fb], ta, tb, highlight=is_hi, bar_h=bar_h)
                for _ in range(slow):
                    enc.stdin.write(frame_bytes)
        finally:
            enc.stdin.close()
            rc = enc.wait()
        if rc != 0:
            raise RuntimeError(f"ffmpeg encode failed with rc={rc}")
        info = {
            "mode": "focus_clip",
            "out": str(out_mp4),
            "focus_a": focus_a,
            "focus_b": focus_b,
            "delta": delta,
            "pose_gap_m": gap_m,
            "pose_angle_deg": ang_deg,
            "matched_frames": len(pairs),
            "slow": slow,
        }
        print(json.dumps(info, indent=2))
        return 0

    # Full-route streaming side-by-side comparison
    slow = max(1, int(args.slow if args.slow is not None else 1))
    step = max(1, int(args.step))
    pw, ph, bar_h = 640, 288, 28
    scale = ph / 216.0
    xy = (2.6 * scale + (np.arange(18) + 0.5) * 32.0 * ph / 1256.0).astype(int)
    y0 = max(0, int(round(2 * scale)))
    y1 = max(y0 + 1, int(round(4 * scale)))
    fbytes = pw * ph * 3

    # Build monotonic median delta from pose anchors across route
    deltas: list[int] = []
    if poses_a and poses_b and orig_a is not None and orig_b is not None:
        for ofs in sorted(poses_a)[::60]:
            fb, gap_m, ang_deg = _match_pose_frame(ofs + orig_a, orig_a, poses_a, orig_b, poses_b, search_radius=90)
            if gap_m is not None and gap_m <= 2.0 and ang_deg is not None and ang_deg <= 6.0:
                deltas.append(fb - (ofs + orig_a))
    if deltas:
        delta = int(round(statistics.median(deltas)))
    elif orig_a is not None and orig_b is not None:
        delta = orig_b - orig_a
    else:
        delta = 0

    def _iter_stamped(parts: list[Path]):
        for mp4 in parts:
            cmd = [
                "ffmpeg", "-loglevel", "fatal", "-threads", "4", "-i", str(mp4),
                "-vf", f"scale={pw}:{ph}", "-fps_mode", "passthrough",
                "-pix_fmt", "rgb24", "-f", "rawvideo", "-",
            ]
            proc = sp.Popen(cmd, stdout=sp.PIPE)
            assert proc.stdout is not None
            try:
                while raw := proc.stdout.read(fbytes):
                    if len(raw) < fbytes:
                        break
                    im = np.frombuffer(raw, dtype=np.uint8).reshape(ph, pw, 3)
                    bits = im[y0:y1, xy].mean((0, 2))
                    if bits[0] < 195 or bits[-1] > 55:
                        continue
                    f = sum(1 << j for j, x in enumerate(bits[1:17]) if x > 127)
                    yield f, im.copy()
            finally:
                proc.stdout.close()
                proc.wait()

    it_b = _iter_stamped(parts_b)
    buf_b: dict[int, np.ndarray] = {}
    b_max = -1
    b_done = False

    def _advance_b(target_fb: int) -> None:
        nonlocal b_max, b_done
        while not b_done and b_max < target_fb + 4:
            try:
                fb, imb = next(it_b)
                buf_b[fb] = imb
                if fb > b_max:
                    b_max = fb
            except StopIteration:
                b_done = True
                break
        # Prune old frames from sliding buffer
        cutoff = target_fb - 12
        for k in [k for k in buf_b if k < cutoff]:
            del buf_b[k]

    enc_cmd = [
        "ffmpeg", "-y", "-loglevel", "error",
        "-f", "rawvideo", "-pix_fmt", "rgb24",
        "-s", f"{pw * 2}x{ph + bar_h}", "-r", "30", "-i", "-",
        "-c:v", "libx264", "-preset", "fast", "-crf", "20",
        "-pix_fmt", "yuv420p", "-movflags", "+faststart", str(out_mp4),
    ]
    enc = sp.Popen(enc_cmd, stdin=sp.PIPE)
    assert enc.stdin is not None
    matched = 0
    last_fa = -1
    try:
        for fa, ima in _iter_stamped(parts_a):
            if fa <= last_fa or (orig_a is not None and fa < orig_a):
                continue
            if step > 1 and (fa % step) != 0:
                continue
            last_fa = fa
            want_fb = fa + delta
            _advance_b(want_fb)
            fb = None
            for d_snap in (0, -1, 1, -2, 2):
                if (want_fb + d_snap) in buf_b:
                    fb = want_fb + d_snap
                    break
            if fb is None:
                continue
            frame_bytes = _render_labeled_pair(
                ima, buf_b[fb], f"{label_a} | f={fa}", f"{label_b} | f={fb}", bar_h=bar_h
            )
            for _ in range(slow):
                enc.stdin.write(frame_bytes)
            matched += 1
    finally:
        enc.stdin.close()
        rc = enc.wait()
    if rc != 0:
        raise RuntimeError(f"ffmpeg encode failed with rc={rc}")
    info = {
        "mode": "full_route",
        "out": str(out_mp4),
        "origin_a": orig_a,
        "origin_b": orig_b,
        "delta": delta,
        "matched_frames": matched,
        "slow": slow,
    }
    print(json.dumps(info, indent=2))
    return 0 if matched > 0 else 1


def _run_stamped_pulses_local(run_dir: Path) -> list[tuple[int, list]]:
    rep = scan_full_video_pulses(run_dir)
    return [(4664, rep["road_pulse_top"]), (7662, rep["grass_pulse_top"])]


def cmd_visual_tower(args: argparse.Namespace) -> int:
    dev = discover_findx8(args.serial)
    assert_app_stopped(dev)
    save_name = args.save
    before_hashes = snapshot_protected_hashes(dev, save_name)
    ensure_start_thermal(dev, cool_wait=args.cool_wait)

    if args.hotlib:
        deploy_hotlib(dev, Path(args.hotlib))

    tag = args.tag or f"autotest_tower_{time.strftime('%Y%m%d_%H%M%S')}"
    if not re.fullmatch(r"[A-Za-z0-9_.-]+", tag):
        raise ValueError(f"Invalid tag: {tag!r}")
    out_dir = Path(args.out_dir) if args.out_dir else (DEFAULT_OUT_BASE / tag)
    out_dir.mkdir(parents=True, exist_ok=True)

    trace_path = out_dir / "replay.txt"
    n_samples = _build_tower_replay(trace_path, args.variant)

    save_copy_rel = f"files/_autotest_{tag}"
    dbg_dev = f"{FILES_EXT}/_autotest_{tag}"
    tmp_dir = f"/data/local/tmp/totk_{tag}"
    extra_tokens = validate_extra_env(args.extra_env)
    revz = args.revz if args.revz is not None else ("0" if args.variant in ("guidedforward", "forward") else "1")

    try:
        dev.sh(f"mkdir -p {dbg_dev} {tmp_dir}")
        dev.sh(f"run-as {PKG} mkdir -p {save_copy_rel} && run-as {PKG} cp -r files/{save_name}/save_0 {save_copy_rel}/")
        dev.push(trace_path, f"{dbg_dev}/guided.txt")
        dev.sh(f"rm -f {FILES_EXT}/totkrecomp.log")

        env_parts = [
            "LARECOMP_NO_LAUNCHER=1",
            f"LARECOMP_SAVE_DIR={FILES_INT}/_autotest_{tag}",
            "LARECOMP_INPUT=240:A:5,330:A:5,420:A:5,510:A:5,600:A:5,690:A:5,780:A:5",
            "LARECOMP_NO_USER_INPUT=1",
            f"LARECOMP_INPUT_REPLAY={dbg_dev}/guided.txt",
            "LARECOMP_INPUT_FRAME_SYNC=1",
            f"LARECOMP_INPUT_GUIDE={'1' if args.variant == 'guidedforward' else '0'}",
            "LARECOMP_TOUCH_DIRECT=0",
            "LARECOMP_MOTION_TEST=0,0,0",
            "LARECOMP_INPUT_START_FRAME=1520",
            "LARECOMP_INPUT_ANCHOR_WORLD=1",
            "LARECOMP_FRAME_STAMP=1",
            "LARECOMP_LOG_FRAMEDRAWS=1",
            "LARECOMP_NEAR_LOG=1",
            "LARECOMP_LOG_PACE=1",
            "LARECOMP_FORCE_FPS_MODE=1",
            "LARECOMP_NATIVE=1",
            f"LARECOMP_REVZ={revz}",
            "LARECOMP_WIDESCREEN=1",
            "LARECOMP_NEAR_MIN=0",
            "LARECOMP_LSFG=0",
            "LARECOMP_GAME_FXAA=0",
            "LARECOMP_VRS=0",
            "LARECOMP_SHADOW_RES=0",
            "LARECOMP_THERMAL_RES=0",
            f"LARECOMP_DEBUG_DIR={dbg_dev}",
            *extra_tokens,
        ]
        env_str = ",".join(env_parts)

        # Device watchdog + segmented screenrecord script
        rec_block = ""
        if not args.skip_video:
            rec_block = f"""
(
    while [ ! -e "{tmp_dir}/stop" ]; do
        if grep -Fq "{dbg_dev}/guided.txt" "{FILES_EXT}/totkrecomp.log" 2>/dev/null && tail -1000 "{FILES_EXT}/totkrecomp.log" | grep -Eq '\\[fd\\] f=1[34][0-9][0-9] '; then break; fi
        sleep 1
    done
    n=0
    while [ ! -e "{tmp_dir}/stop" ]; do
        n=$((n+1))
        name=$(printf 'part%04d' "$n")
        screenrecord --size 1920x864 --bit-rate 10000000 --time-limit 170 "{tmp_dir}/$name.mp4" &
        rec=$!
        echo "$rec" > "{tmp_dir}/rec.pid"
        wait "$rec"
        rc=$?
        rm -f "{tmp_dir}/rec.pid"
        if [ "$rc" -ne 0 ] || [ ! -s "{tmp_dir}/$name.mp4" ]; then touch "{tmp_dir}/stop"; fi
    done
) &
loop=$!
"""
        dev_sh = out_dir / "device.sh"
        dev_sh.write_text(
            f"""#!/system/bin/sh
set -u
input keyevent KEYCODE_WAKEUP >/dev/null 2>&1 || true
am start -n "{ACTIVITY}" --es env '{env_str}' >/dev/null || touch "{tmp_dir}/stop"
{rec_block}
deadline=$(( $(date +%s) + {args.timeout} ))
while [ ! -e "{tmp_dir}/stop" ]; do
    bat=$(dumpsys battery | awk '/temperature:/{{print $2;exit}}')
    skin=$(dumpsys thermalservice | sed -n 's/.*mValue=\\([0-9.]*\\).*mName=SKIN,.*/\\1/p' | sort -nr | head -1)
    soc=$(dumpsys thermalservice | sed -n 's/.*mValue=\\([0-9.]*\\).*mName=SOC,.*/\\1/p' | sort -nr | head -1)
    echo "$(date +%H:%M:%S) bat_deci=$bat skin=$skin soc=$soc" >> "{tmp_dir}/thermal.txt"
    if [ "$(date +%s)" -ge "$deadline" ]; then echo timeout >> "{tmp_dir}/thermal.txt"; touch "{tmp_dir}/stop"; am force-stop "{PKG}"; break; fi
    if [ -z "$bat" ] || [ -z "$skin" ] || ! awk -v b="$bat" -v s="$skin" 'BEGIN{{exit !(b<430 && s<47)}}'; then
        echo thermal_stop >> "{tmp_dir}/thermal.txt"; touch "{tmp_dir}/stop"; am force-stop "{PKG}"; break
    fi
    if [ "$(pidof "{PKG}")" ] && grep -Fq "{dbg_dev}/guided.txt" "{FILES_EXT}/totkrecomp.log" 2>/dev/null && grep -Fq "[input] replay finished" "{FILES_EXT}/totkrecomp.log" 2>/dev/null; then
        touch "{tmp_dir}/stop"; am force-stop "{PKG}"; break
    fi
    if ! pidof "{PKG}" >/dev/null; then touch "{tmp_dir}/stop"; break; fi
    sleep 3
done
if [ -s "{tmp_dir}/rec.pid" ]; then kill -INT "$(cat "{tmp_dir}/rec.pid")" 2>/dev/null || true; fi
{"wait $loop 2>/dev/null || true" if rec_block else ""}
am force-stop "{PKG}" >/dev/null 2>&1 || true
touch "{tmp_dir}/done"
"""
        )
        dev.push(dev_sh, f"{tmp_dir}.sh")
        print(f"[visual-tower] running variant={args.variant} revz={revz} tag={tag}...", flush=True)
        dev.sh(f"sh {tmp_dir}.sh")

        dev.pull(f"{FILES_EXT}/totkrecomp.log", out_dir / "game.log")
        dev.pull(f"{tmp_dir}/.", out_dir)
        for pext in ("tsv", "bin"):
            has_pc = dev.sh(f"test -s {shlex.quote(dbg_dev)}/pass-crop.{pext} && echo 1 || true", check=False)
            if has_pc == "1":
                dev.pull(f"{dbg_dev}/pass-crop.{pext}", out_dir / f"pass-crop.{pext}")
        has_icon = dev.sh(f"run-as {PKG} ls {save_copy_rel}/save_0 | grep -x icon || true", check=False)
        if has_icon == "icon":
            tar_bytes = sp.check_output(dev.base + ["exec-out", f"run-as {PKG} tar -C {save_copy_rel}/save_0 -cf - icon"])
            (out_dir / "icons.tar").write_bytes(tar_bytes)
    finally:
        cleanup_device(dev, save_copy_rel, dbg_dev, keep_files=args.keep_device_files)

    verify_protected_hashes(dev, save_name, before_hashes)

    log_txt = (out_dir / "game.log").read_text(errors="replace")
    replay_ok = f"({n_samples} samples" in log_txt and "[input] replay finished at frame" in log_txt
    print(f"[visual-tower] replay_ok={replay_ok} samples={n_samples}")

    alpha_cnt = _check_weapon003_alpha(out_dir / "icons.tar")
    alpha_ok = (alpha_cnt is None) or (alpha_cnt >= 2800)
    if alpha_cnt is not None:
        print(f"[visual-tower] Weapon_003.png nonzero_alpha={alpha_cnt} ({'OK' if alpha_ok else 'FAIL <2800'})")

    audit_ok = True
    if not args.skip_video:
        report = scan_full_video_pulses(out_dir, screenshot_dir=out_dir / "audit_pngs")
        (out_dir / "audit_video.json").write_text(json.dumps(report, indent=2))
        _print_audit_summary(report)
        audit_ok = (report["verdict"] == "PASS")
        pulse_script = NATIVE60_DIR / "tower-stamped-pulses.py"
        if pulse_script.is_file() and out_dir.resolve().parent == NATIVE60_DIR.resolve():
            sp.run([sys.executable, str(pulse_script), out_dir.name], cwd=REPO_ROOT, check=False)
    else:
        fd_info = _parse_game_log_fd(out_dir / "game.log")
        sev = [r for r in fd_info["post_warmup_skip_frames"] if r["skipped"] >= 5]
        audit_ok = (fd_info["eviction_count"] == 0) and (len(sev) == 0)
        print(f"[visual-tower] log-only audit: evictions={fd_info['eviction_count']} severe_skips={len(sev)}")

    return 0 if (replay_ok and alpha_ok and audit_ok) else 1


# ---------------------------------------------------------------------------
# Subcommand: visual-water (Waterfall + Floating Sky Island replay)
# ---------------------------------------------------------------------------

def _detect_water_save(dev: AdbDevice, explicit_save: str | None) -> str:
    if explicit_save:
        return explicit_save
    # Prefer device files/ matching ui89_water_vantage_* or *water*
    raw = dev.sh(f"run-as {PKG} ls -1t files/ 2>/dev/null || true", check=False)
    dirs = [ln.strip() for ln in raw.splitlines() if ln.strip()]
    for pat in (lambda s: s.startswith("ui89_water_vantage_"), lambda s: "water" in s.lower() and not s.startswith("_")):
        for d in dirs:
            if pat(d):
                has_sav = dev.sh(
                    f"run-as {PKG} sh -c 'ls files/{shlex.quote(d)}/save_0/slot_*/progress.sav 2>/dev/null | head -1' || true",
                    check=False,
                )
                if has_sav:
                    print(f"[visual-water] auto-detected device save: {d}", flush=True)
                    return d
    name_file = NATIVE60_DIR / "water-vantage-name.txt"
    if name_file.is_file():
        cand = name_file.read_text().strip()
        if cand:
            return cand
    raise RuntimeError("Could not auto-detect water save dir under files/; pass --save <name>")


def cmd_visual_water(args: argparse.Namespace) -> int:
    dev = discover_findx8(args.serial)
    assert_app_stopped(dev)
    save_name = _detect_water_save(dev, args.save)
    before_hashes = snapshot_protected_hashes(dev, save_name)
    ensure_start_thermal(dev, cool_wait=args.cool_wait)

    if args.hotlib:
        deploy_hotlib(dev, Path(args.hotlib))

    tag = args.tag or f"autotest_water_{time.strftime('%Y%m%d_%H%M%S')}"
    if not re.fullmatch(r"[A-Za-z0-9_.-]+", tag):
        raise ValueError(f"Invalid tag: {tag!r}")
    out_dir = Path(args.out_dir) if args.out_dir else (DEFAULT_OUT_BASE / tag)
    out_dir.mkdir(parents=True, exist_ok=True)

    save_copy_rel = f"files/_autotest_{tag}"
    dbg_dev = f"{FILES_EXT}/_autotest_{tag}"
    extra_tokens = validate_extra_env(args.extra_env)
    revz = args.revz if args.revz is not None else "1"
    replay_dev = args.replay_file or f"{FILES_EXT}/water-dive-v89.txt"
    shots = {1440: "initial", 1970: "aim", 2280: "fall"}
    rec_proc: sp.Popen | None = None
    aborted_reason: str | None = None

    try:
        dev.sh(f"mkdir -p {dbg_dev} && rm -f {FILES_EXT}/totkrecomp.log")
        dev.sh(f"run-as {PKG} mkdir -p {save_copy_rel} && run-as {PKG} cp -r files/{save_name}/save_0 {save_copy_rel}/")

        env_parts = [
            "LARECOMP_NO_LAUNCHER=1",
            f"LARECOMP_SAVE_DIR={FILES_INT}/_autotest_{tag}",
            "LARECOMP_INPUT=240:A:5,330:A:5,420:A:5,510:A:5,600:A:5,690:A:5,780:A:5",
            "LARECOMP_NO_USER_INPUT=1",
            f"LARECOMP_INPUT_REPLAY={replay_dev}",
            "LARECOMP_INPUT_FRAME_SYNC=1",
            "LARECOMP_INPUT_START_FRAME=1560",
            "LARECOMP_TOUCH_DIRECT=0",
            "LARECOMP_MOTION_TEST=0,0,0",
            "LARECOMP_FRAME_STAMP=1",
            "LARECOMP_LOG_FRAMEDRAWS=1",
            "LARECOMP_NEAR_LOG=1",
            "LARECOMP_LOG_PACE=1",
            "LARECOMP_FORCE_FPS_MODE=1",
            "LARECOMP_NATIVE=1",
            f"LARECOMP_REVZ={revz}",
            "LARECOMP_WIDESCREEN=1",
            "LARECOMP_NEAR_MIN=0",
            "LARECOMP_LSFG=0",
            "LARECOMP_GAME_FXAA=0",
            "LARECOMP_VRS=0",
            "LARECOMP_SHADOW_RES=0",
            "LARECOMP_THERMAL_RES=0",
            f"LARECOMP_DEBUG_DIR={dbg_dev}",
            *extra_tokens,
        ]
        env_str = ",".join(env_parts)

        dev.sh("input keyevent KEYCODE_WAKEUP >/dev/null 2>&1 || true")
        print(f"[visual-water] running save={save_name} revz={revz} tag={tag}...", flush=True)
        dev.sh(f"am start -n {ACTIVITY} --es env {shlex.quote(env_str)} >/dev/null")

        pid = None
        for _ in range(40):
            pid = get_pid(dev)
            if pid is not None:
                break
            time.sleep(0.25)
        if pid is None:
            raise RuntimeError("App failed to start (no pidof)")

        t0 = time.monotonic()
        frame = 0
        fresh = False
        thermal_rows: list[str] = []
        while (elapsed := time.monotonic() - t0) < args.timeout:
            tel = read_telemetry(dev, pid=pid)
            thermal_rows.append(f"{elapsed:.1f}\t{frame}\t{tel['bat_c']}\t{tel['skin_c']}\t{tel['soc_c']}")
            ok, msg = check_thermal_guard(tel, start=False)
            if not ok:
                aborted_reason = f"thermal abort: {msg}"
                break
            if not fresh:
                chk = dev.sh(f"grep -Fq {shlex.quote(save_copy_rel)} {FILES_EXT}/totkrecomp.log 2>/dev/null && echo 1 || true", check=False)
                fresh = (chk == "1")
            if fresh:
                tail_fd = dev.sh(
                    f"tail -n 300 {FILES_EXT}/totkrecomp.log 2>/dev/null | grep -E '\\[fd\\] f=|\\[vk\\] t=' | tail -1 || true",
                    check=False,
                )
                mf = re.search(r"(?:\[fd\] f=|frame )(\d+)", tail_fd)
                if mf:
                    frame = int(mf.group(1))
                if not args.skip_video and frame >= 1520 and rec_proc is None:
                    rec_proc = sp.Popen(
                        dev.base + [
                            "shell", "screenrecord", "--size", "1920x864",
                            "--bit-rate", "14000000", "--time-limit", "90",
                            f"{dbg_dev}/part0001.mp4",
                        ]
                    )
                for thresh in sorted(list(shots)):
                    if frame >= thresh:
                        sname = shots.pop(thresh)
                        dev.sh(f"screencap -p {dbg_dev}/{sname}.png", check=False)
                        print(f"[visual-water] captured {sname}.png at frame {frame}", flush=True)
                if not shots and frame >= 2420:
                    break
            if elapsed > 7.0 and get_pid(dev) is None:
                aborted_reason = f"process exited early at t={elapsed:.1f}s (frame={frame})"
                break
            time.sleep(1.0)

        (out_dir / "thermal.tsv").write_text("\n".join(thermal_rows) + "\n")
        dev.sh(f"screencap -p {dbg_dev}/end.png", check=False)
        dev.sh(f"am force-stop {PKG}", check=False)
        if rec_proc is not None:
            rec_pid = dev.sh("pidof screenrecord || true", check=False).strip()
            if rec_pid:
                dev.sh(f"kill -2 {rec_pid.split()[0]} || true", check=False)
            try:
                rec_proc.wait(timeout=25)
            except sp.TimeoutExpired:
                rec_proc.kill()
        dev.pull(f"{FILES_EXT}/totkrecomp.log", out_dir / "game.log")
        dev.pull(f"{dbg_dev}/.", out_dir)
    finally:
        cleanup_device(dev, save_copy_rel, dbg_dev, keep_files=args.keep_device_files)

    verify_protected_hashes(dev, save_name, before_hashes)

    log_txt = (out_dir / "game.log").read_text(errors="replace")
    replay_ok = "replay started at frame 1560" in log_txt
    shots_ok = (len(shots) == 0) and all((out_dir / f"{s}.png").is_file() for s in ("initial", "aim", "fall"))
    print(f"[visual-water] replay_ok={replay_ok} shots_ok={shots_ok} aborted={aborted_reason}")

    audit_ok = True
    if not args.skip_video:
        report = scan_full_video_pulses(out_dir, screenshot_dir=out_dir / "audit_pngs")
        (out_dir / "audit_video.json").write_text(json.dumps(report, indent=2))
        _print_audit_summary(report)
        audit_ok = (report["verdict"] == "PASS")
    return 0 if (aborted_reason is None and replay_ok and shots_ok and audit_ok) else 1


# ---------------------------------------------------------------------------
# Subcommand: visual-roa (Room of Awakening + Opening Sky-Dive replay)
# ---------------------------------------------------------------------------

def cmd_visual_roa(args: argparse.Namespace) -> int:
    dev = discover_findx8(args.serial)
    assert_app_stopped(dev)
    save_name = args.save
    before_hashes = snapshot_protected_hashes(dev, save_name)
    ensure_start_thermal(dev, cool_wait=args.cool_wait)

    if args.hotlib:
        deploy_hotlib(dev, Path(args.hotlib))

    tag = args.tag or f"autotest_roa_{time.strftime('%Y%m%d_%H%M%S')}"
    if not re.fullmatch(r"[A-Za-z0-9_.-]+", tag):
        raise ValueError(f"Invalid tag: {tag!r}")
    out_dir = Path(args.out_dir) if args.out_dir else (DEFAULT_OUT_BASE / tag)
    out_dir.mkdir(parents=True, exist_ok=True)

    save_copy_rel = f"files/_autotest_{tag}"
    dbg_dev = f"{FILES_EXT}/_autotest_{tag}"
    tmp_dir = f"/data/local/tmp/totk_{tag}"
    extra_tokens = validate_extra_env(args.extra_env)
    revz = args.revz if args.revz is not None else "1"
    fps_mode = args.fps_mode if args.fps_mode is not None else 1
    replay_src = args.replay_file or f"{FILES_EXT}/big_1731/guided.txt"

    try:
        dev.sh(f"mkdir -p {dbg_dev} {tmp_dir}")
        dev.sh(f"run-as {PKG} mkdir -p {save_copy_rel} && run-as {PKG} cp -r files/{save_name}/save_0 {save_copy_rel}/")
        dev.sh(f"head -n 7428 {shlex.quote(replay_src)} > {dbg_dev}/guided.txt")
        dev.sh(f"rm -f {FILES_EXT}/totkrecomp.log")

        env_parts = [
            "LARECOMP_NO_LAUNCHER=1",
            f"LARECOMP_SAVE_DIR={FILES_INT}/_autotest_{tag}",
            "LARECOMP_INPUT=240:A:5,330:A:5,420:A:5,510:A:5,600:A:5,690:A:5,780:A:5",
            "LARECOMP_NO_USER_INPUT=1",
            f"LARECOMP_INPUT_REPLAY={dbg_dev}/guided.txt",
            "LARECOMP_INPUT_FRAME_SYNC=1",
            "LARECOMP_INPUT_GUIDE=1",
            "LARECOMP_TOUCH_DIRECT=0",
            "LARECOMP_MOTION_TEST=0,0,0",
            "LARECOMP_INPUT_START_FRAME=850",
            "LARECOMP_INPUT_ANCHOR_WORLD=1",
            "LARECOMP_FRAME_STAMP=1",
            "LARECOMP_LOG_FRAMEDRAWS=1",
            "LARECOMP_NEAR_LOG=1",
            "LARECOMP_LOG_PACE=1",
            f"LARECOMP_FORCE_FPS_MODE={fps_mode}",
            "LARECOMP_NATIVE=1",
            f"LARECOMP_REVZ={revz}",
            "LARECOMP_WIDESCREEN=1",
            "LARECOMP_NEAR_MIN=0",
            "LARECOMP_LSFG=0",
            "LARECOMP_GAME_FXAA=0",
            "LARECOMP_VRS=0",
            "LARECOMP_SHADOW_RES=0",
            "LARECOMP_THERMAL_RES=0",
            f"LARECOMP_DEBUG_DIR={dbg_dev}",
            *extra_tokens,
        ]
        env_str = ",".join(env_parts)

        rec_block = ""
        if not args.skip_video:
            rec_block = f"""
(
    while [ ! -e "{tmp_dir}/stop" ]; do
        if grep -Fq "{dbg_dev}/guided.txt" "{FILES_EXT}/totkrecomp.log" 2>/dev/null && tail -1000 "{FILES_EXT}/totkrecomp.log" | grep -Eq '\\[fd\\] f=[89][0-9][0-9] |\\[fd\\] f=[12][0-9][0-9][0-9] '; then break; fi
        sleep 1
    done
    n=0
    while [ ! -e "{tmp_dir}/stop" ]; do
        n=$((n+1))
        name=$(printf 'part%04d' "$n")
        date "+%T $name" >> "{tmp_dir}/parts.txt"
        screenrecord --size 1920x864 --bit-rate 14000000 --time-limit 170 "{tmp_dir}/$name.mp4" &
        rec=$!
        echo "$rec" > "{tmp_dir}/rec.pid"
        wait "$rec"
        rc=$?
        rm -f "{tmp_dir}/rec.pid"
        if [ "$rc" -ne 0 ] || [ ! -s "{tmp_dir}/$name.mp4" ]; then touch "{tmp_dir}/stop"; fi
    done
) &
loop=$!
"""
        dev_sh = out_dir / "device.sh"
        dev_sh.write_text(
            f"""#!/system/bin/sh
set -u
input keyevent KEYCODE_WAKEUP >/dev/null 2>&1 || true
am start -n "{ACTIVITY}" --es env '{env_str}' >/dev/null || touch "{tmp_dir}/stop"
{rec_block}
deadline=$(( $(date +%s) + {args.timeout} ))
while [ ! -e "{tmp_dir}/stop" ]; do
    bat=$(dumpsys battery | awk '/temperature:/{{print $2;exit}}')
    skin=$(dumpsys thermalservice | sed -n 's/.*mValue=\\([0-9.]*\\).*mName=SKIN,.*/\\1/p' | sort -nr | head -1)
    soc=$(dumpsys thermalservice | sed -n 's/.*mValue=\\([0-9.]*\\).*mName=SOC,.*/\\1/p' | sort -nr | head -1)
    echo "$(date +%H:%M:%S) bat_deci=$bat skin=$skin soc=$soc" >> "{tmp_dir}/thermal.txt"
    if [ "$(date +%s)" -ge "$deadline" ]; then echo timeout >> "{tmp_dir}/thermal.txt"; touch "{tmp_dir}/stop"; am force-stop "{PKG}"; break; fi
    if [ -z "$bat" ] || [ -z "$skin" ] || ! awk -v b="$bat" -v s="$skin" 'BEGIN{{exit !(b<430 && s<47)}}'; then
        echo thermal_stop >> "{tmp_dir}/thermal.txt"; touch "{tmp_dir}/stop"; am force-stop "{PKG}"; break
    fi
    if [ "$(pidof "{PKG}")" ] && grep -Fq "{dbg_dev}/guided.txt" "{FILES_EXT}/totkrecomp.log" 2>/dev/null && grep -Fq "[input] replay finished" "{FILES_EXT}/totkrecomp.log" 2>/dev/null; then
        touch "{tmp_dir}/stop"; am force-stop "{PKG}"; break
    fi
    if ! pidof "{PKG}" >/dev/null; then touch "{tmp_dir}/stop"; break; fi
    pid=$(pidof "{PKG}")
    if [ -n "$pid" ]; then
        f=$(tail -150 "{FILES_EXT}/totkrecomp.log" 2>/dev/null | sed -n 's/.*\\[fd\\] f=\\([0-9]*\\) .*/\\1/p' | tail -1)
        if [ -n "$f" ]; then
            run-as "{PKG}" cat "/proc/$pid/status" 2>/dev/null | awk -v f="$f" '/VmRSS:/{{print f,$2}}' >> "{tmp_dir}/rss.txt"
        fi
    fi
    sleep 3
done
if [ -s "{tmp_dir}/rec.pid" ]; then kill -INT "$(cat "{tmp_dir}/rec.pid")" 2>/dev/null || true; fi
{"wait $loop 2>/dev/null || true" if rec_block else ""}
am force-stop "{PKG}" >/dev/null 2>&1 || true
touch "{tmp_dir}/done"
"""
        )
        dev.push(dev_sh, f"{tmp_dir}.sh")
        print(f"[visual-roa] running save={save_name} revz={revz} fps_mode={fps_mode} tag={tag}...", flush=True)
        dev.sh(f"sh {tmp_dir}.sh")
        dev.pull(f"{FILES_EXT}/totkrecomp.log", out_dir / "game.log")
        dev.pull(f"{tmp_dir}/.", out_dir)
    finally:
        cleanup_device(dev, save_copy_rel, dbg_dev, keep_files=args.keep_device_files)

    verify_protected_hashes(dev, save_name, before_hashes)

    log_txt = (out_dir / "game.log").read_text(errors="replace")
    replay_ok = "[input] replay finished at frame" in log_txt
    print(f"[visual-roa] replay_ok={replay_ok}")

    audit_ok = True
    if not args.skip_video:
        report = scan_full_video_pulses(out_dir, screenshot_dir=out_dir / "audit_pngs")
        (out_dir / "audit_video.json").write_text(json.dumps(report, indent=2))
        _print_audit_summary(report)
        audit_ok = (report["verdict"] == "PASS")
    return 0 if (replay_ok and audit_ok) else 1


# ---------------------------------------------------------------------------
# Subcommand: perf60
# ---------------------------------------------------------------------------

def cmd_perf60(args: argparse.Namespace) -> int:
    extra_tokens = validate_extra_env(args.extra_env, forbid=("LARECOMP_VK_PROF", "LARECOMP_INPUT_REPLAY"))
    dev = discover_findx8(args.serial)
    assert_app_stopped(dev)

    save_name = args.save
    before_hashes = snapshot_protected_hashes(dev, save_name)
    ensure_start_thermal(dev, cool_wait=args.cool_wait)

    if args.hotlib:
        deploy_hotlib(dev, Path(args.hotlib))

    tag = args.tag or f"perf60_{save_name}_{time.strftime('%Y%m%d_%H%M%S')}"
    out_dir = Path(args.out_dir) if args.out_dir else (DEFAULT_OUT_BASE / tag)
    out_dir.mkdir(parents=True, exist_ok=True)

    save_copy_rel = f"files/_autotest_{tag}"
    dbg_dev = f"{FILES_EXT}/_autotest_{tag}"
    clock_dev = f"{dbg_dev}/clock.tsv"
    input_seq = "240:A:5,330:A:5,420:A:5,510:A:5,600:A:5,690:A:5,780:A:5"

    env_parts = [
        "LARECOMP_NO_LAUNCHER=1",
        f"LARECOMP_SAVE_DIR={FILES_INT}/_autotest_{tag}",
        f"LARECOMP_INPUT={input_seq}",
        "LARECOMP_NO_USER_INPUT=1",
        f"LARECOMP_INPUT_RECORD={clock_dev}",
        f"LARECOMP_INPUT_START_FRAME={args.input_start_frame}",
        "LARECOMP_INPUT_ANCHOR_WORLD=1",
        "LARECOMP_NATIVE=1",
        "LARECOMP_LSFG=0",
        "LARECOMP_GAME_FXAA=0",
        "LARECOMP_SHADOW_RES=0",
        "LARECOMP_VRS=0",
        "LARECOMP_THERMAL_RES=0",
        f"LARECOMP_DEBUG_DIR={dbg_dev}",
    ]
    if args.fps_mode is not None:
        env_parts.append(f"LARECOMP_FORCE_FPS_MODE={args.fps_mode}")
    env_parts.extend(extra_tokens)
    env_str = ",".join(env_parts)

    samples = []
    aborted_reason = None
    try:
        dev.sh(f"mkdir -p {dbg_dev} && rm -f {FILES_EXT}/totkrecomp.log")
        dev.sh(f"run-as {PKG} mkdir -p {save_copy_rel} && run-as {PKG} cp -r files/{save_name}/save_0 {save_copy_rel}/")
        dev.sh("input keyevent KEYCODE_WAKEUP >/dev/null 2>&1 || true")
        dev.sh(f"am start -n {ACTIVITY} --es env {shlex.quote(env_str)} >/dev/null")

        pid = None
        for _ in range(40):
            pid = get_pid(dev)
            if pid is not None:
                break
            time.sleep(0.25)
        if pid is None:
            raise RuntimeError("App failed to start (no pidof)")

        t_start = time.monotonic()
        while (elapsed := time.monotonic() - t_start) < args.duration:
            cur_pid = get_pid(dev)
            if cur_pid is None:
                aborted_reason = f"process exited early at t={elapsed:.1f}s"
                break
            tel = read_telemetry(dev, pid=cur_pid)
            tel["t"] = round(elapsed, 2)
            samples.append(tel)
            ok, msg = check_thermal_guard(tel, start=False)
            if not ok:
                aborted_reason = f"thermal abort at t={elapsed:.1f}s: {msg}"
                break
            time.sleep(min(3.0, max(0.2, args.duration - (time.monotonic() - t_start))))

        dev.sh(f"am force-stop {PKG}")
        dev.pull(f"{FILES_EXT}/totkrecomp.log", out_dir / "game.log")
        has_clock = dev.sh(f"test -s {clock_dev} && echo OK || true", check=False)
        if has_clock == "OK":
            dev.pull(clock_dev, out_dir / "clock.tsv")
    finally:
        cleanup_device(dev, save_copy_rel, dbg_dev, keep_files=args.keep_device_files)

    verify_protected_hashes(dev, save_name, before_hashes)

    (out_dir / "telemetry.json").write_text(json.dumps(samples, indent=2))
    log_text = (out_dir / "game.log").read_text(errors="replace")
    vk_rows = parse_vk_windows(log_text)
    warm_vk = [r for r in vk_rows if r["t"] >= args.warmup] or vk_rows

    clock_stats = None
    clock_path = out_dir / "clock.tsv"
    if clock_path.is_file():
        m_start = re.search(r"\[input\] recording started at frame (\d+)", log_text)
        rows = [ln for ln in clock_path.read_text().splitlines() if ln and not ln.startswith("#")]
        if m_start and len(rows) >= 4:
            rec_start = int(m_start.group(1))
            ms0 = int(rows[0].split()[0])
            warm_idx = next(
                (i for i, row in enumerate(rows) if int(row.split()[0]) - ms0 >= args.warmup * 1000),
                max(0, len(rows) // 10),
            )
            if warm_idx >= len(rows) - 2:
                warm_idx = 0
            first_f = rec_start + warm_idx
            last_f = rec_start + len(rows) - 1
            proc = sp.run(
                [sys.executable, str(REPO_ROOT / "tools/analyze_present_clock.py"),
                 str(out_dir / "game.log"), str(clock_path), str(first_f), str(last_f)],
                capture_output=True, text=True, check=False,
            )
            if proc.returncode == 0:
                out_p = proc.stdout.strip()
                m_c = re.search(r"([\d.]+) FPS, ([\d.]+) simulated seconds", out_p)
                m_p = re.search(r"P50 (\d+), P95 (\d+), P99 (\d+)", out_p)
                if m_c and m_p:
                    clock_stats = {
                        "first": first_f,
                        "last": last_f,
                        "fps": float(m_c.group(1)),
                        "sim_ratio": float(m_c.group(2)),
                        "p50_ms": int(m_p.group(1)),
                        "p95_ms": int(m_p.group(2)),
                        "p99_ms": int(m_p.group(3)),
                    }

    rss_vals = [s["rss_kib"] / 1024.0 for s in samples if s["rss_kib"] is not None]
    vma_vals = [s["vma_cnt"] for s in samples if s["vma_cnt"] is not None]
    bat_vals = [s["bat_c"] for s in samples if s["bat_c"] is not None]
    skin_vals = [s["skin_c"] for s in samples if s["skin_c"] is not None]
    soc_vals = [s["soc_c"] for s in samples if s["soc_c"] is not None]
    watt_vals = [s["watts"] for s in samples if s["watts"] is not None]

    summary = {
        "tag": tag,
        "save": save_name,
        "aborted": aborted_reason,
        "clock": clock_stats,
        "vk_windows": len(warm_vk),
        "vk_fps_mean": round(statistics.mean(r["fps"] for r in warm_vk), 2) if warm_vk else None,
        "vk_fps_min": round(min(r["fps"] for r in warm_vk), 2) if warm_vk else None,
        "draws_per_frame": round(statistics.mean(r["draws_f"] for r in warm_vk), 1) if warm_vk else None,
        "passes_per_frame": round(statistics.mean(r["passes_f"] for r in warm_vk), 1) if warm_vk else None,
        "skipped_sum": sum(r["skipped"] for r in warm_vk) if warm_vk else 0,
        "compile_sum": sum(r["compile"] for r in warm_vk) if warm_vk else 0,
        "gpu_mem_max_mb": max(r["gpu_mem_mb"] for r in warm_vk) if warm_vk else None,
        "rss_max_mib": round(max(rss_vals), 1) if rss_vals else None,
        "vma_max": max(vma_vals) if vma_vals else None,
        "bat_max_c": max(bat_vals) if bat_vals else None,
        "skin_max_c": max(skin_vals) if skin_vals else None,
        "soc_max_c": max(soc_vals) if soc_vals else None,
        "watts_mean": round(statistics.mean(watt_vals), 2) if watt_vals else None,
        "watts_max": round(max(watt_vals), 2) if watt_vals else None,
    }
    (out_dir / "summary.json").write_text(json.dumps(summary, indent=2))

    print("\n=== perf60 Summary ===")
    for k, v in summary.items():
        print(f"  {k:<18}: {v}")
    return 1 if aborted_reason else 0


# ---------------------------------------------------------------------------
# Subcommand: soak
# ---------------------------------------------------------------------------

def _build_soak_input(cycles: int, cycle_frames: int, start_frame: int = 1050) -> tuple[str, int]:
    """Build multi-cycle LARECOMP_INPUT covering Map+Layers, Inventory, QuickSwitch, Walk/Camera."""
    tokens = ["240:A:5", "330:A:5", "420:A:5", "510:A:5", "600:A:5", "690:A:5", "780:A:5"]
    f = start_frame
    for _ in range(cycles):
        # 1. Open Map -> cycle Sky/Surface/Depths -> Close Map
        tokens.extend([
            f"{f}:MINUS:6",
            f"{f + 45}:UP:6",
            f"{f + 75}:UP:6",
            f"{f + 105}:DOWN:6",
            f"{f + 135}:DOWN:6",
            f"{f + 165}:B:6",
        ])
        # 2. Open Inventory -> L/R tabs -> Close Inventory
        tokens.extend([
            f"{f + 210}:PLUS:6",
            f"{f + 260}:R:6",
            f"{f + 290}:L:6",
            f"{f + 320}:B:6",
        ])
        # 3. Quick Switch weapon/item wheel + camera nudge
        tokens.extend([
            f"{f + 360}:RIGHT:45",
            f"{f + 375}:RSTICK_RIGHT:12",
            f"{f + 392}:RSTICK_LEFT:12",
        ])
        # 4. Walk + Camera orbit
        tokens.extend([
            f"{f + 430}:STICK_UP:120",
            f"{f + 430}:RSTICK_RIGHT:120",
            f"{f + 560}:STICK_DOWN:90",
            f"{f + 560}:RSTICK_LEFT:90",
        ])
        f += cycle_frames
    spec = ",".join(tokens)
    if len(spec) >= 15000:
        raise ValueError(f"Soak LARECOMP_INPUT exceeded 15KB limit ({len(spec)} bytes); reduce --cycles")
    return spec, f


def cmd_soak(args: argparse.Namespace) -> int:
    dev = discover_findx8(args.serial)
    assert_app_stopped(dev)

    save_name = args.save
    before_hashes = snapshot_protected_hashes(dev, save_name)
    ensure_start_thermal(dev, cool_wait=args.cool_wait)

    if args.hotlib:
        deploy_hotlib(dev, Path(args.hotlib))

    tag = args.tag or f"soak_{save_name}_{time.strftime('%Y%m%d_%H%M%S')}"
    out_dir = Path(args.out_dir) if args.out_dir else (DEFAULT_OUT_BASE / tag)
    out_dir.mkdir(parents=True, exist_ok=True)

    cycle_frames = max(700, int(args.cycle_secs * 30))
    input_spec, end_frame = _build_soak_input(args.cycles, cycle_frames)
    total_timeout = max(60, args.cycles * args.cycle_secs + 60)

    save_copy_rel = f"files/_autotest_{tag}"
    dbg_dev = f"{FILES_EXT}/_autotest_{tag}"
    extra_tokens = validate_extra_env(args.extra_env)

    env_parts = [
        "LARECOMP_NO_LAUNCHER=1",
        f"LARECOMP_SAVE_DIR={FILES_INT}/_autotest_{tag}",
        f"LARECOMP_INPUT={input_spec}",
        "LARECOMP_NO_USER_INPUT=1",
        "LARECOMP_NATIVE=1",
        "LARECOMP_LSFG=0",
        "LARECOMP_GAME_FXAA=0",
        "LARECOMP_SHADOW_RES=0",
        "LARECOMP_VRS=0",
        "LARECOMP_THERMAL_RES=0",
        f"LARECOMP_DEBUG_DIR={dbg_dev}",
        *extra_tokens,
    ]
    env_str = ",".join(env_parts)

    samples = []
    failure = None
    last_frame = -1
    last_frame_advance_t = time.monotonic()

    try:
        dev.sh(f"mkdir -p {dbg_dev} && rm -f {FILES_EXT}/totkrecomp.log")
        dev.sh(f"run-as {PKG} mkdir -p {save_copy_rel} && run-as {PKG} cp -r files/{save_name}/save_0 {save_copy_rel}/")
        dev.sh("input keyevent KEYCODE_WAKEUP >/dev/null 2>&1 || true")
        dev.sh(f"am start -n {ACTIVITY} --es env {shlex.quote(env_str)} >/dev/null")

        pid = None
        for _ in range(40):
            pid = get_pid(dev)
            if pid is not None:
                break
            time.sleep(0.25)
        if pid is None:
            raise RuntimeError("App failed to start (no pidof)")

        t0 = time.monotonic()
        print(f"[soak] started pid={pid} cycles={args.cycles} (~{total_timeout}s max, target frame ~{end_frame})", flush=True)
        while (elapsed := time.monotonic() - t0) < total_timeout:
            cur_pid = get_pid(dev)
            if cur_pid is None:
                failure = f"crash/exit at t={elapsed:.1f}s"
                break
            tel = read_telemetry(dev, pid=cur_pid)
            tel["t"] = round(elapsed, 2)

            tail_vk = dev.sh(f"tail -n 120 {FILES_EXT}/totkrecomp.log 2>/dev/null | grep -F '[vk] t=' | tail -1 || true", check=False)
            m_f = re.search(r"frame (\d+) ([\d.]+) fps.*?\(\d+ draws, (\d+) skipped", tail_vk)
            if m_f:
                fr = int(m_f.group(1))
                tel["frame"] = fr
                tel["fps"] = float(m_f.group(2))
                tel["skipped"] = int(m_f.group(3))
                if fr > last_frame:
                    last_frame = fr
                    last_frame_advance_t = time.monotonic()
                elif (time.monotonic() - last_frame_advance_t) > 45.0:
                    failure = f"hang detected: frame stuck at {last_frame} for >45s"
                    samples.append(tel)
                    break
                if fr >= end_frame + 60:
                    samples.append(tel)
                    break
            samples.append(tel)

            ok, msg = check_thermal_guard(tel, start=False)
            if not ok:
                failure = f"thermal abort at t={elapsed:.1f}s: {msg}"
                break

            rss_m = f"{tel['rss_kib']/1024:.0f}MiB" if tel["rss_kib"] else "?"
            w_s = f"{tel['watts']:.2f}W" if tel["watts"] is not None else "?W"
            print(
                f"  t={elapsed:5.1f}s f={tel.get('frame','?')} fps={tel.get('fps','?')} "
                f"RSS={rss_m} VMA={tel.get('vma_cnt','?')} BAT={tel['bat_c']} SKIN={tel['skin_c']} {w_s}",
                flush=True,
            )
            time.sleep(5.0)

        dev.sh(f"am force-stop {PKG}")
        dev.pull(f"{FILES_EXT}/totkrecomp.log", out_dir / "game.log")
    finally:
        cleanup_device(dev, save_copy_rel, dbg_dev, keep_files=args.keep_device_files)

    verify_protected_hashes(dev, save_name, before_hashes)

    log_txt = (out_dir / "game.log").read_text(errors="replace")
    crashes = sum(1 for ln in log_txt.splitlines() if "Fatal signal" in ln or "FATAL" in ln)
    if crashes and not failure:
        failure = f"detected {crashes} FATAL/Fatal signal lines in log"

    vk_rows = parse_vk_windows(log_txt)
    rss_vals = [s["rss_kib"] / 1024.0 for s in samples if s["rss_kib"] is not None]
    vma_vals = [s["vma_cnt"] for s in samples if s["vma_cnt"] is not None]
    watt_vals = [s["watts"] for s in samples if s["watts"] is not None]

    summary = {
        "tag": tag,
        "save": save_name,
        "cycles": args.cycles,
        "last_frame": last_frame,
        "failure": failure,
        "fps_mean": round(statistics.mean(r["fps"] for r in vk_rows), 2) if vk_rows else None,
        "skipped_sum": sum(r["skipped"] for r in vk_rows) if vk_rows else 0,
        "rss_start_mib": round(rss_vals[0], 1) if rss_vals else None,
        "rss_max_mib": round(max(rss_vals), 1) if rss_vals else None,
        "vma_start": vma_vals[0] if vma_vals else None,
        "vma_max": max(vma_vals) if vma_vals else None,
        "watts_mean": round(statistics.mean(watt_vals), 2) if watt_vals else None,
    }
    (out_dir / "soak_summary.json").write_text(json.dumps({"summary": summary, "samples": samples}, indent=2))
    print("\n=== soak Summary ===")
    for k, v in summary.items():
        print(f"  {k:<18}: {v}")
    return 1 if failure else 0


# ---------------------------------------------------------------------------
# CLI Entrypoint
# ---------------------------------------------------------------------------

def _add_device_common_args(p: argparse.ArgumentParser) -> None:
    p.add_argument("--serial", help="ADB serial (auto-discovers OPPO Find X8 if omitted)")
    p.add_argument("--hotlib", "--so", dest="hotlib", help="Optional path to libmain.so to hot-deploy with MD5_MATCH")
    p.add_argument("--extra-env", default="", help="Comma-separated LARECOMP_* overrides")
    p.add_argument("--tag", help="Run label")
    p.add_argument("--out-dir", help="Host output directory")
    p.add_argument("--cool-wait", action="store_true", help="Wait for BAT < 42.5C & SKIN < 46.0C before starting")
    p.add_argument("--keep-device-files", action="store_true", help="Keep _autotest_* scratch dirs on device")


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_host = sub.add_parser("host", help="Run local host unit & regression tests")
    p_host.add_argument("--strict", action="store_true", help="Fail if any test source is missing")
    p_host.add_argument("--all", action="store_true", help="Also run additional repo host tests")
    p_host.add_argument("--bc1-blocks", type=int, default=100000, help="Block count for test_bc1_astc (default: 100000)")
    p_host.set_defaults(func=cmd_host)

    p_aud = sub.add_parser("audit-video", help="Run full-video sky/world pulse, [fd] skip, and eviction audit")
    p_aud.add_argument("run_dir", help="Run directory containing game.log and part*.mp4")
    p_aud.add_argument("--screenshot-dir", help="Optional directory to save clean diagnostic PNGs")
    p_aud.add_argument("--json-out", help="Optional path to write full JSON report")
    p_aud.set_defaults(func=cmd_audit_video)

    p_cmp = sub.add_parser("compare-video", help="Render stamp/pose-aligned side-by-side A/B comparison MP4")
    p_cmp.add_argument("dir_before", help="Baseline / before run directory")
    p_cmp.add_argument("dir_after", help="Candidate / after run directory")
    p_cmp.add_argument("--out", required=True, help="Output MP4 path")
    p_cmp.add_argument("--focus-frame", type=int, help="Optional before-run frame for focused slow-motion clip")
    p_cmp.add_argument("--span", type=int, default=20, help="Frames before/after --focus-frame (default: 20)")
    p_cmp.add_argument("--slow", type=int, help="Slow-motion repeat factor (default: 6 with --focus-frame, 1 full route)")
    p_cmp.add_argument("--step", type=int, default=1, help="Frame stride for full-route mode (default: 1)")
    p_cmp.add_argument("--label-a", help="Label for left (before) panel")
    p_cmp.add_argument("--label-b", help="Label for right (after) panel")
    p_cmp.set_defaults(func=cmd_compare_video)

    p_vt = sub.add_parser("visual-tower", help="Run Trạm Quan Sát replay + full-video audit + Weapon_003 check")
    _add_device_common_args(p_vt)
    p_vt.add_argument("--save", default="v89_hn_surface_1796348838", help="Source save dir under files/")
    p_vt.add_argument("--variant", choices=("guidedforward", "forward", "candidate", "baseline"), default="guidedforward")
    p_vt.add_argument("--revz", choices=("0", "1"), help="Override LARECOMP_REVZ")
    p_vt.add_argument("--timeout", type=int, default=520, help="Max device run timeout seconds (default: 520)")
    p_vt.add_argument("--skip-video", action="store_true", help="Skip screenrecord & pulse scan")
    p_vt.set_defaults(func=cmd_visual_tower)

    p_vw = sub.add_parser("visual-water", help="Run Waterfall + Floating Sky Island replay, state PNGs & audit")
    _add_device_common_args(p_vw)
    p_vw.add_argument("--save", help="Source save dir under files/ (auto-detects water save if omitted)")
    p_vw.add_argument("--replay-file", help="Device replay path (default: files/water-dive-v89.txt)")
    p_vw.add_argument("--revz", choices=("0", "1"), help="Override LARECOMP_REVZ (default: 1)")
    p_vw.add_argument("--timeout", type=int, default=160, help="Max device run timeout seconds (default: 160)")
    p_vw.add_argument("--skip-video", action="store_true", help="Skip screenrecord & pulse scan")
    p_vw.set_defaults(func=cmd_visual_water)

    p_vr = sub.add_parser("visual-roa", help="Run Room of Awakening + Opening Sky-Dive replay & audit")
    _add_device_common_args(p_vr)
    p_vr.add_argument("--save", default="roa_scene", help="Source save dir under files/ (default: roa_scene)")
    p_vr.add_argument("--replay-file", help="Device replay path (default: files/big_1731/guided.txt)")
    p_vr.add_argument("--revz", choices=("0", "1"), help="Override LARECOMP_REVZ (default: 1)")
    p_vr.add_argument("--fps-mode", type=int, help="Override LARECOMP_FORCE_FPS_MODE (default: 1)")
    p_vr.add_argument("--timeout", type=int, default=540, help="Max device run timeout seconds (default: 540)")
    p_vr.add_argument("--skip-video", action="store_true", help="Skip screenrecord & pulse scan")
    p_vr.set_defaults(func=cmd_visual_roa)

    p_p60 = sub.add_parser("perf60", help="Run clean benchmark with LARECOMP_INPUT_RECORD and full telemetry")
    _add_device_common_args(p_p60)
    p_p60.add_argument("--save", default="grass_1795626041", help="Source save dir under files/")
    p_p60.add_argument("--duration", type=int, default=120, help="Run duration in seconds (default: 120)")
    p_p60.add_argument("--warmup", type=float, default=30.0, help="Warmup seconds excluded from steady metrics (default: 30)")
    p_p60.add_argument("--input-start-frame", type=int, default=850, help="LARECOMP_INPUT_START_FRAME (default: 850)")
    p_p60.add_argument("--fps-mode", type=int, help="Optional LARECOMP_FORCE_FPS_MODE")
    p_p60.set_defaults(func=cmd_perf60)

    p_soak = sub.add_parser("soak", help="Run multi-cycle Map/Layer/Inventory/QuickSwitch/Walk stress test")
    _add_device_common_args(p_soak)
    p_soak.add_argument("--save", default="grass_1795626041", help="Source save dir under files/")
    p_soak.add_argument("--cycles", type=int, default=5, help="Number of stress cycles (default: 5)")
    p_soak.add_argument("--cycle-secs", type=int, default=25, help="Seconds per cycle (default: 25)")
    p_soak.set_defaults(func=cmd_soak)

    return parser


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())
