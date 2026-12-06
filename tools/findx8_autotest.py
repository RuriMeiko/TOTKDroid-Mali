#!/usr/bin/env python3
"""Self-contained CLI autotest runner for TOTKDroid on OPPO Find X8 (CPH2651).

Subcommands:
  host           Compile and run local host regression tests.
  audit-video    Run full-video sky/world pulse, [fd] skip, and eviction audit on a run dir.
  compare-video  Render stamp/pose-aligned side-by-side A/B comparison MP4.
  visual-tower   Run Trạm Quan Sát (v89_hn_surface_1796348838) replay & full-video audit.
  visual-water   Run Waterfall + Floating Sky Island replay, state PNGs & full-video audit.
  visual-roa     Run Room of Awakening + Opening Sky-Dive replay & full-video audit.
  pull-journey   Pull live user journey trace & game.log from device and summarize coverage.
  visual-journey Deterministically replay a pulled user journey trace & run full-video audit.
  perf60         Run a clean performance benchmark using LARECOMP_INPUT_RECORD + telemetry.
  soak           Run a multi-cycle Map/Layer/Inventory/QuickSwitch/Walk stress test.
"""

from __future__ import annotations

import argparse
import asyncio
import atexit
import base64
import collections
import contextlib
from dataclasses import dataclass
import fcntl
import hashlib
import io
import ipaddress
import json
import math
import os
from pathlib import Path
import posixpath
import re
import resource
import shlex
import shutil
import socket
import statistics
import subprocess as sp
import sys
import tarfile
import tempfile
import threading
import time
import uuid


REPO_ROOT = Path(__file__).resolve().parents[1]
PKG = "com.totkrecompandroid.dev"
ACTIVITY = f"{PKG}/com.totkrecompandroid.TOTKRecompAndroidActivity"
FINDX8_SERIALNO = "856D59B6DAEIKZV8"
DEFAULT_FINDX8_WIFI_IP = "192.168.100.191"
DEFAULT_FINDX8_ADB_RELAY = "rurimeiko@100.117.57.37"
FINDX8_ADB_PORT_MIN = 30000
FINDX8_ADB_PORT_MAX = 46999
FILES_EXT = f"/sdcard/Android/data/{PKG}/files"
FILES_INT = f"/data/user/0/{PKG}/files"
NATIVE60_DIR = REPO_ROOT / "android/out/pr5test/native60"
DEFAULT_OUT_BASE = REPO_ROOT / "android/out/autotest"

START_BAT_MAX = 42.5
START_SKIN_MAX = 46.0
ABORT_BAT_MAX = 43.0
ABORT_SKIN_MAX = 47.0

def _get_writable_tmp_dir() -> Path:
    """Return a writable temporary directory, honoring TMPDIR and falling back to /dev/shm."""
    candidates: list[str] = []
    env_tmp = os.environ.get("TMPDIR", "").strip()
    if env_tmp:
        candidates.append(env_tmp)
    for fallback in ("/tmp", "/dev/shm", tempfile.gettempdir()):
        if fallback and fallback not in candidates:
            candidates.append(fallback)
    for cand in candidates:
        p = Path(cand)
        if p.is_dir() and os.access(p, os.W_OK | os.X_OK):
            return p
    return Path(tempfile.gettempdir())


def _get_video_lock_path() -> Path:
    """Resolve a single canonical shared path for the inter-process GPU video lock file.

    Prefers /dev/shm/findx8_video_gpu_<uid>.lock so processes with different TMPDIR values still serialize
    on the exact same lock file, without colliding across UIDs or failing in read-only /tmp sandboxes.
    """
    override = os.environ.get("FINDX8_VIDEO_LOCK_PATH", "").strip()
    if override:
        return Path(override)
    fname = f"findx8_video_gpu_{os.getuid()}.lock"
    for shared_dir in ("/dev/shm", "/tmp"):
        p = Path(shared_dir)
        if p.is_dir() and os.access(p, os.W_OK | os.X_OK):
            return p / fname
    return _get_writable_tmp_dir() / fname


_VIDEO_LOCK_PATH = _get_video_lock_path()
_VIDEO_THREAD_LOCK = threading.RLock()
_VIDEO_LOCK_LOCAL = threading.local()
_VIDEO_ACTIVE_LOCK_FPS: set[io.IOBase] = set()
_NICE_LOCK = threading.Lock()
_NICE_APPLIED = False
_GPU_VIDEO_CAPS: dict[str, bool] | None = None
_THREAD_CAP_ENV_VARS = (
    "OMP_NUM_THREADS",
    "OPENBLAS_NUM_THREADS",
    "MKL_NUM_THREADS",
    "NUMEXPR_NUM_THREADS",
)


def _reset_video_locks_after_fork() -> None:
    """Close inherited Python lock file objects (avoiding raw-fd EBADF on unwind) and reset threading locks."""
    global _VIDEO_THREAD_LOCK, _VIDEO_LOCK_LOCAL, _NICE_LOCK
    inherited_fps = list(_VIDEO_ACTIVE_LOCK_FPS)
    _VIDEO_ACTIVE_LOCK_FPS.clear()
    for fp in inherited_fps:
        try:
            fp.close()
        except OSError:
            pass
    _VIDEO_THREAD_LOCK = threading.RLock()
    _VIDEO_LOCK_LOCAL = threading.local()
    _NICE_LOCK = threading.Lock()


if hasattr(os, "register_at_fork"):
    os.register_at_fork(after_in_child=_reset_video_locks_after_fork)


def _apply_video_thread_cap(max_threads: int = 2) -> None:
    """Enforce a hard thread ceiling (<= max_threads) before NumPy/BLAS initializes."""
    cap = max(1, int(max_threads))
    for key in _THREAD_CAP_ENV_VARS:
        raw = os.environ.get(key)
        try:
            cur = int(raw) if raw is not None else None
        except ValueError:
            cur = None
        if cur is None or cur <= 0 or cur > cap:
            os.environ[key] = str(cap)


# Apply hard BLAS/OMP thread ceiling at import time BEFORE any NumPy import can occur.
_apply_video_thread_cap(2)


def _apply_video_anti_freeze() -> None:
    """Enforce BLAS/OMP thread ceiling and lower scheduling priority before heavy video work."""
    global _NICE_APPLIED
    _apply_video_thread_cap(2)
    with _NICE_LOCK:
        if not _NICE_APPLIED:
            _NICE_APPLIED = True
            try:
                os.nice(10)
            except OSError:
                pass


@contextlib.contextmanager
def _video_gpu_lock():
    """Serialize heavy host video decode/encode pipelines across threads, processes, and forks."""
    _apply_video_anti_freeze()
    cur_pid = os.getpid()
    with _VIDEO_THREAD_LOCK:
        saved_pid = getattr(_VIDEO_LOCK_LOCAL, "pid", None)
        depth = getattr(_VIDEO_LOCK_LOCAL, "depth", 0) if saved_pid == cur_pid else 0
        if depth > 0:
            _VIDEO_LOCK_LOCAL.depth = depth + 1
            try:
                yield
            finally:
                _VIDEO_LOCK_LOCAL.depth = depth
            return
        lock_path = _get_video_lock_path()
        try:
            lock_fp = lock_path.open("a+")
        except OSError:
            fallback_lock = _get_writable_tmp_dir() / f"findx8_video_gpu_{os.getuid()}.lock"
            lock_fp = fallback_lock.open("a+")
        _VIDEO_ACTIVE_LOCK_FPS.add(lock_fp)
        try:
            fcntl.flock(lock_fp.fileno(), fcntl.LOCK_EX)
            _VIDEO_LOCK_LOCAL.pid = cur_pid
            _VIDEO_LOCK_LOCAL.depth = 1
            try:
                yield
            finally:
                if os.getpid() == cur_pid:
                    _VIDEO_LOCK_LOCAL.depth = 0
                    _VIDEO_LOCK_LOCAL.pid = None
        finally:
            if os.getpid() == cur_pid:
                _VIDEO_ACTIVE_LOCK_FPS.discard(lock_fp)
                if not lock_fp.closed:
                    try:
                        fcntl.flock(lock_fp.fileno(), fcntl.LOCK_UN)
                    except OSError:
                        pass
                    try:
                        lock_fp.close()
                    except OSError:
                        pass


def _detect_gpu_video_caps() -> dict[str, bool]:
    """Probe real H.264 CUDA NVDEC, scale_cuda, and h264_nvenc once per process."""
    global _GPU_VIDEO_CAPS
    if _GPU_VIDEO_CAPS is not None:
        return _GPU_VIDEO_CAPS

    cuda_decode = False
    scale_cuda = False
    nvenc = False

    if shutil.which("ffmpeg"):
        try:
            p_nv = sp.run(
                [
                    "ffmpeg", "-y", "-loglevel", "error",
                    "-f", "lavfi", "-i", "color=c=black:s=160x96:d=0.1:r=30",
                    "-vframes", "1", "-c:v", "h264_nvenc", "-preset", "p4", "-cq", "20",
                    "-pix_fmt", "yuv420p", "-f", "null", "-",
                ],
                capture_output=True, timeout=15,
            )
            nvenc = (p_nv.returncode == 0)
        except Exception:
            nvenc = False

        try:
            hw = sp.run(
                ["ffmpeg", "-hide_banner", "-hwaccels"],
                capture_output=True, text=True, timeout=10,
            )
            has_cuda_hwaccel = hw.returncode == 0 and any(
                ln.strip() == "cuda" for ln in hw.stdout.splitlines()
            )
        except Exception:
            has_cuda_hwaccel = False

        if has_cuda_hwaccel:
            try:
                # Generate a tiny real H.264 MP4 bitstream so we probe actual NVDEC H.264 decode
                # (not merely synthetic lavfi hwupload_cuda).
                with tempfile.TemporaryDirectory(prefix="totk_gpu_probe_", dir=str(_get_writable_tmp_dir())) as td:
                    probe_mp4 = Path(td) / "probe.mp4"
                    enc_choices = [
                        ["-c:v", "libx264", "-preset", "ultrafast", "-threads", "1"],
                    ]
                    if nvenc:
                        enc_choices.append(["-c:v", "h264_nvenc", "-preset", "p4"])
                    created = False
                    for enc_args in enc_choices:
                        mk = sp.run(
                            [
                                "ffmpeg", "-y", "-loglevel", "error",
                                "-f", "lavfi", "-i", "color=c=black:s=64x64:d=0.1:r=30",
                                "-vframes", "2", *enc_args, "-pix_fmt", "yuv420p", str(probe_mp4),
                            ],
                            capture_output=True, timeout=15,
                        )
                        if mk.returncode == 0 and probe_mp4.is_file() and probe_mp4.stat().st_size > 0:
                            created = True
                            break
                    if created:
                        p_sc = sp.run(
                            [
                                "ffmpeg", "-loglevel", "error",
                                "-hwaccel", "cuda", "-hwaccel_output_format", "cuda", "-threads", "1",
                                "-i", str(probe_mp4),
                                "-vf", "scale_cuda=32:32,hwdownload,format=nv12",
                                "-fps_mode", "passthrough", "-pix_fmt", "rgb24", "-f", "rawvideo", "-",
                            ],
                            capture_output=True, timeout=15,
                        )
                        if p_sc.returncode == 0 and len(p_sc.stdout) >= 32 * 32 * 3:
                            cuda_decode = True
                            scale_cuda = True
                        else:
                            p_dec = sp.run(
                                [
                                    "ffmpeg", "-loglevel", "error",
                                    "-hwaccel", "cuda", "-threads", "1",
                                    "-i", str(probe_mp4),
                                    "-fps_mode", "passthrough", "-pix_fmt", "rgb24", "-f", "rawvideo", "-",
                                ],
                                capture_output=True, timeout=15,
                            )
                            cuda_decode = (p_dec.returncode == 0 and len(p_dec.stdout) >= 64 * 64 * 3)
            except Exception:
                pass

    _GPU_VIDEO_CAPS = {
        "cuda_decode": cuda_decode,
        "scale_cuda": scale_cuda,
        "nvenc": nvenc,
    }
    print(
        f"[gpu-video] cuda_decode={cuda_decode} scale_cuda={scale_cuda} h264_nvenc={nvenc}",
        file=sys.stderr,
        flush=True,
    )
    return _GPU_VIDEO_CAPS


def _build_ffmpeg_decode_cmds(
    mp4: Path,
    *,
    width: int | None = None,
    height: int | None = None,
    ss_s: float | None = None,
) -> list[list[str]]:
    """Return ordered ffmpeg decode commands (CUDA GPU preferred, clean fallback)."""
    caps = _detect_gpu_video_caps()
    ss_args = ["-ss", f"{ss_s:.3f}"] if (ss_s is not None and ss_s > 0.5) else []
    tail = ["-fps_mode", "passthrough", "-pix_fmt", "rgb24", "-f", "rawvideo", "-"]
    cmds: list[list[str]] = []

    if width is not None and height is not None:
        if caps["scale_cuda"]:
            cmds.append([
                "ffmpeg", "-loglevel", "fatal",
                "-hwaccel", "cuda", "-hwaccel_output_format", "cuda", "-threads", "1",
                *ss_args, "-i", str(mp4),
                "-vf", f"scale_cuda={width}:{height},hwdownload,format=nv12",
                *tail,
            ])
        if caps["cuda_decode"]:
            cmds.append([
                "ffmpeg", "-loglevel", "fatal",
                "-hwaccel", "cuda", "-threads", "1",
                *ss_args, "-i", str(mp4),
                "-vf", f"scale={width}:{height}",
                *tail,
            ])
        cmds.append([
            "ffmpeg", "-loglevel", "fatal", "-threads", "2",
            *ss_args, "-i", str(mp4),
            "-vf", f"scale={width}:{height}",
            *tail,
        ])
    else:
        if caps["cuda_decode"]:
            cmds.append([
                "ffmpeg", "-loglevel", "fatal",
                "-hwaccel", "cuda", "-threads", "1",
                *ss_args, "-i", str(mp4),
                *tail,
            ])
        cmds.append([
            "ffmpeg", "-loglevel", "fatal", "-threads", "2",
            *ss_args, "-i", str(mp4),
            *tail,
        ])
    return cmds


def _build_ffmpeg_encode_cmd(
    out_mp4: Path,
    width: int,
    height: int,
    *,
    cq: int = 20,
    use_nvenc: bool | None = None,
) -> list[str]:
    """Build ffmpeg H.264 encode command preferring RTX NVENC with libx264 fallback."""
    want_nvenc = _detect_gpu_video_caps()["nvenc"] if use_nvenc is None else use_nvenc
    base = [
        "ffmpeg", "-y", "-loglevel", "error",
        "-f", "rawvideo", "-pix_fmt", "rgb24",
        "-s", f"{width}x{height}", "-r", "30", "-i", "-",
    ]
    if want_nvenc:
        return base + [
            "-c:v", "h264_nvenc", "-preset", "p4", "-cq", str(cq),
            "-pix_fmt", "yuv420p", "-movflags", "+faststart", str(out_mp4),
        ]
    return base + [
        "-c:v", "libx264", "-preset", "fast", "-threads", "2", "-crf", str(cq),
        "-pix_fmt", "yuv420p", "-movflags", "+faststart", str(out_mp4),
    ]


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
    sub_env = os.environ.copy()
    sub_env["TMPDIR"] = str(tmpdir)
    if any("fsanitize=address" in flg for flg in cflags) and "ASAN_OPTIONS" not in sub_env:
        sub_env["ASAN_OPTIONS"] = "detect_leaks=0"
    cmd_cc = [cc, *cflags, str(src), *[str(REPO_ROOT / s) for s in extra_srcs], *ldflags, "-o", str(out_bin)]
    c_proc = sp.run(cmd_cc, cwd=REPO_ROOT, env=sub_env, capture_output=True, text=True)
    if c_proc.returncode != 0:
        msg = (c_proc.stderr or c_proc.stdout).strip().splitlines()
        return HostTestResult(name, "FAIL", f"compile error: {msg[-1] if msg else c_proc.returncode}", time.monotonic() - t0)

    r_proc = sp.run([str(out_bin), *run_args], cwd=REPO_ROOT, env=sub_env, capture_output=True, text=True)
    dt = time.monotonic() - t0
    primary = r_proc.stdout if r_proc.returncode == 0 and r_proc.stdout.strip() else (r_proc.stdout + "\n" + r_proc.stderr)
    out_lines = [ln.strip() for ln in primary.splitlines() if ln.strip()]
    tail = out_lines[-1] if out_lines else f"rc={r_proc.returncode}"
    return HostTestResult(name, "PASS" if r_proc.returncode == 0 else "FAIL", tail, dt)


def _run_py_host_test(
    name: str,
    rel_candidates: list[str],
    *,
    strict: bool = False,
    tmpdir: Path | None = None,
) -> HostTestResult:
    t0 = time.monotonic()
    src = _find_first_existing(rel_candidates)
    if src is None:
        return HostTestResult(
            name,
            "FAIL" if strict else "SKIP",
            f"missing script ({', '.join(rel_candidates)})",
            time.monotonic() - t0,
        )
    sub_env = os.environ.copy()
    if tmpdir is not None:
        sub_env["TMPDIR"] = str(tmpdir)
    proc = sp.run([sys.executable, str(src)], cwd=REPO_ROOT, env=sub_env, capture_output=True, text=True)
    dt = time.monotonic() - t0
    primary = proc.stdout if proc.returncode == 0 and proc.stdout.strip() else (proc.stdout + "\n" + proc.stderr)
    lines = [ln.strip() for ln in primary.splitlines() if ln.strip()]
    tail = lines[-1] if lines else f"rc={proc.returncode}"
    return HostTestResult(name, "PASS" if proc.returncode == 0 else "FAIL", tail, dt)


def _host_temp_dir() -> contextlib.AbstractContextManager:
    """Create a writable temp dir, honoring TMPDIR and falling back to /dev/shm when /tmp is read-only."""
    base = _get_writable_tmp_dir()
    return tempfile.TemporaryDirectory(prefix="totk_host_tests_", dir=str(base))


def cmd_host(args: argparse.Namespace) -> int:
    strict = args.strict
    results: list[HostTestResult] = []
    with _host_temp_dir() as td:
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
                results.append(_run_py_host_test(opt_name, py_cands, strict=strict, tmpdir=tmp))
            else:
                results.append(_run_c_host_test(
                    opt_name, c_cands, [],
                    ["-D_GNU_SOURCE", "-D__ANDROID__", "-std=gnu11", "-O2",
                     "-I", str(REPO_ROOT / "runtime"), "-I", str(REPO_ROOT / "runtime/nvn")],
                    ["-pthread", "-lm"], [], tmp,
                    require_clang=bool(find_c_compiler(prefer_clang=True)),
                    strict=strict,
                ))

        results.append(_run_c_host_test(
            "test_menu_link_speckles",
            ["tools/test_menu_link_speckles.c", "tests/test_menu_link_speckles.c"],
            [],
            ["-O2", "-Wall", "-Wextra", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
             "-I", str(REPO_ROOT / "runtime")],
            ["-fsanitize=address,undefined"],
            [],
            tmp,
            strict=strict,
        ))
        results.append(_run_c_host_test(
            "test_ui_font_snap",
            ["tools/test_ui_font_snap.c", "tests/test_ui_font_snap.c"],
            [],
            ["-O2", "-Wall", "-Wextra", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
             "-I", str(REPO_ROOT / "runtime")],
            ["-fsanitize=address,undefined"],
            [],
            tmp,
            strict=strict,
        ))
        results.append(_run_c_host_test(
            "test_upsample_fix",
            ["tools/test_upsample_fix.c"],
            [],
            ["-O2", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
             "-I", str(REPO_ROOT / "runtime")],
            ["-fsanitize=address,undefined", "-lm"],
            [],
            tmp,
            strict=strict,
        ))
        results.append(_run_c_host_test(
            "test_npu_upscaler",
            ["tools/test_npu_upscaler.c"],
            [],
            ["-O2", "-Wall", "-Wextra", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
             "-I", str(REPO_ROOT / "runtime")],
            ["-fsanitize=address,undefined", "-lm"],
            [],
            tmp,
            strict=strict,
        ))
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
        results.append(_run_c_host_test(
            "test_v98_algorithms", ["tools/test_v98_algorithms.c"], [],
            ["-O2", "-Wall", "-Wextra", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
             "-I", str(REPO_ROOT / "runtime")],
            ["-fsanitize=address,undefined"], [], tmp, strict=strict,
        ))
        results.append(_run_c_host_test(
            "test_fg_engine_mv", ["tools/test_fg_engine_mv.c"],
            ["runtime/npu/npu_framegen.c", "runtime/npu/lsfg_spv_inspect.c"],
            ["-O2", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
             "-DNPU_FG_HOST_SELFTEST", "-DNPU_FG_NO_MAIN", "-I", str(REPO_ROOT / "runtime")],
            ["-fsanitize=address,undefined", "-lm"], [], tmp, strict=strict,
        ))
        results.append(_run_py_host_test(
            "test_shader_dispatch.py",
            ["tools/test_shader_dispatch.py", "tests/test_shader_dispatch.py"],
            strict=strict,
            tmpdir=tmp,
        ))
        results.append(_run_py_host_test(
            "test_revz_vertex.py",
            ["tools/test_revz_vertex.py", "tests/test_revz_vertex.py"],
            strict=strict,
            tmpdir=tmp,
        ))
        results.append(_run_py_host_test(
            "test_resident_writeback.py",
            ["tools/test_resident_writeback.py", "tests/test_resident_writeback.py"],
            strict=strict,
            tmpdir=tmp,
        ))
        results.append(_run_py_host_test(
            "test_autotest_gates.py",
            ["tools/test_autotest_gates.py", "tests/test_autotest_gates.py"],
            strict=strict,
            tmpdir=tmp,
        ))

        if args.all:
            results.append(_run_py_host_test("test_shader_int32.py", ["tools/test_shader_int32.py"], strict=strict, tmpdir=tmp))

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

def _teardown_ssh_sock(sock: Path | None, host: str | None, *, timeout_s: float = 5.0) -> bool:
    """Ask SSH ControlMaster to exit cleanly; unlink control socket ONLY if exit succeeds."""
    if sock is None:
        return True
    exit_ok = False
    if host and timeout_s > 0.05:
        try:
            res = sp.run(
                ["ssh", "-S", str(sock), "-O", "exit", "--", host],
                capture_output=True, text=True, timeout=timeout_s,
            )
            exit_ok = (res.returncode == 0)
        except Exception:
            exit_ok = False
    if exit_ok:
        try:
            if sock.exists():
                sock.unlink()
            parent = sock.parent
            if parent.name.startswith("findx8_adb_tun_") and parent.is_dir():
                parent.rmdir()
        except OSError:
            pass
    else:
        # If SSH failed before creating the control socket, clean up the empty mkdtemp dir.
        try:
            parent = sock.parent
            if not sock.exists() and parent.name.startswith("findx8_adb_tun_") and parent.is_dir():
                parent.rmdir()
        except OSError:
            pass
    return exit_ok


class AdbDevice:
    def __init__(
        self,
        serial: str,
        *,
        relay_ctl_sock: Path | None = None,
        relay_host: str | None = None,
    ):
        self.serial = serial
        self.base = ["adb", "-s", serial]
        self.relay_ctl_sock = relay_ctl_sock
        self.relay_host = relay_host
        if relay_ctl_sock is not None and relay_host:
            atexit.register(self.close_relay)

    def close_relay(self) -> None:
        sock = self.relay_ctl_sock
        host = self.relay_host
        self.relay_ctl_sock = None
        self.relay_host = None
        _teardown_ssh_sock(sock, host, timeout_s=5.0)

    def _try_wifi_reconnect(self) -> bool:
        if ":" not in self.serial:
            return False
        try:
            r = sp.run(["adb", "connect", self.serial], capture_output=True, text=True, timeout=8)
            return r.returncode == 0 and ("connected" in r.stdout.lower() or "already" in r.stdout.lower())
        except Exception:
            return False

    def run(
        self,
        *args: str,
        check: bool = True,
        capture: bool = False,
        timeout: float | None = None,
    ) -> sp.CompletedProcess:
        try:
            return sp.run(self.base + list(args), check=check, capture_output=capture, text=True, timeout=timeout)
        except sp.CalledProcessError:
            if check and ":" in self.serial and self._try_wifi_reconnect():
                return sp.run(self.base + list(args), check=check, capture_output=capture, text=True, timeout=timeout)
            raise

    def sh(self, cmd: str, check: bool = True, timeout: float | None = None) -> str:
        try:
            res = sp.run(self.base + ["shell", cmd], check=check, capture_output=True, text=True, timeout=timeout)
            return res.stdout.strip()
        except sp.CalledProcessError:
            if check and ":" in self.serial and self._try_wifi_reconnect():
                res = sp.run(self.base + ["shell", cmd], check=check, capture_output=True, text=True, timeout=timeout)
                return res.stdout.strip()
            raise

    def run_device_script(self, script_dev: str, tmp_dir: str, timeout_s: float) -> None:
        """Launch long-running on-device shell script via nohup and poll `done` so Wi-Fi ADB idle never drops it."""
        q_script = shlex.quote(script_dev)
        q_tmp = shlex.quote(tmp_dir)
        self.sh(f"nohup sh {q_script} >{q_tmp}/runner.log 2>&1 </dev/null &")
        deadline = time.monotonic() + max(120.0, float(timeout_s) + 120.0)
        last_print = 0.0
        consecutive_errs = 0
        while True:
            time.sleep(4.0)
            try:
                status = self.sh(
                    f"if [ -f {q_tmp}/done ]; then echo DONE; "
                    f"else t=$(tail -n 1 {q_tmp}/thermal.txt 2>/dev/null || true); "
                    f"r=$(tail -n 1 {q_tmp}/rss.txt 2>/dev/null || true); "
                    f"echo \"RUN|$t|$r\"; fi",
                    check=True,
                    timeout=15.0,
                )
                consecutive_errs = 0
            except Exception:
                consecutive_errs += 1
                self._try_wifi_reconnect()
                if consecutive_errs >= 15 or time.monotonic() >= deadline:
                    raise RuntimeError(f"Lost ADB connection to {self.serial} while waiting for {tmp_dir}/done")
                continue
            if status.strip() == "DONE":
                return
            now = time.monotonic()
            if now - last_print >= 20.0:
                last_print = now
                print(f"  [device-poll] {status}", flush=True)
            if now >= deadline:
                raise RuntimeError(f"Timed out waiting for {tmp_dir}/done after {timeout_s:.0f}s")

    def push(self, src: Path, dst: str) -> None:
        self.run("push", str(src), dst, capture=True)

    def pull(self, src: str, dst: Path) -> None:
        dst.parent.mkdir(parents=True, exist_ok=True)
        self.run("pull", src, str(dst), capture=True)


def _is_tcp_listening(host: str, port: int, timeout: float = 0.25) -> bool:
    try:
        with socket.create_connection((host, port), timeout=timeout):
            return True
    except OSError:
        return False


def _resolve_host_bounded(host: str, deadline: float | None) -> str | None:
    """Resolve host to an IP literal on a daemon thread without blocking past deadline or process exit."""
    try:
        ipaddress.ip_address(host)
        return host
    except ValueError:
        pass
    rem = 2.0 if deadline is None else (deadline - time.monotonic())
    if rem <= 0.05:
        return None
    out: list[str] = []
    done = threading.Event()

    def _worker() -> None:
        try:
            infos = socket.getaddrinfo(host, None, 0, socket.SOCK_STREAM)
            if infos:
                out.append(str(infos[0][4][0]))
        except Exception:
            pass
        finally:
            done.set()

    t = threading.Thread(target=_worker, daemon=True)
    t.start()
    done.wait(timeout=rem)
    return out[0] if out else None


def _scan_tcp_ports_local(
    host: str,
    port_start: int = FINDX8_ADB_PORT_MIN,
    port_end: int = FINDX8_ADB_PORT_MAX,
    *,
    concurrency: int = 512,
    timeout: float = 0.35,
    deadline: float | None = None,
) -> list[int]:
    """Async TCP connect scan on host:[port_start..port_end] bounded by optional monotonic deadline."""
    resolved_ip = _resolve_host_bounded(host, deadline)
    if not resolved_ip:
        return []
    if deadline is not None and time.monotonic() >= deadline - 0.05:
        return []
    try:
        soft_nofile, _ = resource.getrlimit(resource.RLIMIT_NOFILE)
        eff_conc = max(64, min(concurrency, soft_nofile // 2))
    except Exception:
        eff_conc = min(concurrency, 256)

    async def _run() -> list[int]:
        sem = asyncio.Semaphore(eff_conc)
        found: list[int] = []

        async def _probe(port: int) -> None:
            if deadline is not None and time.monotonic() >= deadline:
                return
            async with sem:
                if deadline is not None and time.monotonic() >= deadline:
                    return
                try:
                    p_to = timeout if deadline is None else min(timeout, max(0.05, deadline - time.monotonic()))
                    _, writer = await asyncio.wait_for(asyncio.open_connection(resolved_ip, port), timeout=p_to)
                    found.append(port)
                    writer.close()
                    try:
                        await asyncio.wait_for(writer.wait_closed(), timeout=0.15)
                    except Exception:
                        pass
                except Exception:
                    pass

        tasks = [asyncio.create_task(_probe(p)) for p in range(port_start, port_end + 1)]
        try:
            if deadline is None:
                await asyncio.gather(*tasks)
            else:
                rem = max(0.05, deadline - time.monotonic())
                await asyncio.wait_for(asyncio.gather(*tasks), timeout=rem)
        except asyncio.TimeoutError:
            for t in tasks:
                t.cancel()
            await asyncio.gather(*tasks, return_exceptions=True)
        return sorted(found)

    return asyncio.run(_run())


def _alloc_local_ephemeral_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return int(s.getsockname()[1])


def _scan_tcp_ports_via_relay(
    relay: str,
    host: str,
    port_start: int = FINDX8_ADB_PORT_MIN,
    port_end: int = FINDX8_ADB_PORT_MAX,
    *,
    concurrency: int = 512,
    timeout: float = 0.35,
    cmd_timeout_s: float = 8.0,
) -> list[int]:
    """Run async TCP connect scan on host:[port_start..port_end] over SSH relay within cmd_timeout_s."""
    remote_py = (
        "import asyncio, resource, sys\n"
        "host, p0, p1, conc, to = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4]), float(sys.argv[5])\n"
        "try:\n"
        "    soft, _ = resource.getrlimit(resource.RLIMIT_NOFILE)\n"
        "    conc = max(64, min(conc, soft // 2))\n"
        "except Exception:\n"
        "    conc = min(conc, 256)\n"
        "async def main():\n"
        "    sem = asyncio.Semaphore(conc)\n"
        "    found = []\n"
        "    async def probe(p):\n"
        "        async with sem:\n"
        "            try:\n"
        "                _, w = await asyncio.wait_for(asyncio.open_connection(host, p), timeout=to)\n"
        "                found.append(p)\n"
        "                w.close()\n"
        "                try:\n"
        "                    await asyncio.wait_for(w.wait_closed(), timeout=0.2)\n"
        "                except Exception:\n"
        "                    pass\n"
        "            except Exception:\n"
        "                pass\n"
        "    await asyncio.gather(*(probe(p) for p in range(p0, p1 + 1)))\n"
        "    for p in sorted(found):\n"
        "        print(p)\n"
        "asyncio.run(main())\n"
    )
    eff_timeout = max(1.0, float(cmd_timeout_s))
    conn_to = max(1, min(5, int(eff_timeout)))
    res = sp.run(
        [
            "ssh", "-o", "BatchMode=yes", "-o", f"ConnectTimeout={conn_to}",
            "--", _validate_ssh_relay(relay), "python3", "-", host,
            str(port_start), str(port_end), str(concurrency), str(timeout),
        ],
        input=remote_py,
        capture_output=True,
        text=True,
        timeout=eff_timeout,
    )
    if res.returncode != 0:
        raise RuntimeError(f"SSH relay scan failed on {relay}: {(res.stderr or res.stdout).strip()}")
    ports: list[int] = []
    for ln in res.stdout.splitlines():
        tok = ln.strip()
        if tok.isdigit():
            p = int(tok)
            if port_start <= p <= port_end:
                ports.append(p)
    return sorted(set(ports))


def _is_direct_host_reachable(host: str, *, timeout_s: float = 2.0) -> bool:
    try:
        res = sp.run(["ping", "-c", "1", "-W", "1", host], capture_output=True, text=True, timeout=max(1.0, timeout_s))
        return res.returncode == 0
    except Exception:
        return False


def _disconnect_stale_adb_endpoints(
    wifi_ip: str,
    extra_serial: str | None = None,
    *,
    deadline: float | None = None,
) -> None:
    def _rem(cap: float) -> float:
        if deadline is None:
            return cap
        return max(0.5, min(cap, deadline - time.monotonic()))

    try:
        if deadline is not None and time.monotonic() >= deadline:
            return
        out = sp.check_output(["adb", "devices", "-l"], text=True, timeout=_rem(4.0))
    except Exception:
        return
    to_drop: list[str] = []
    for line in out.splitlines()[1:]:
        parts = line.split()
        if len(parts) < 2:
            continue
        ep, state = parts[0], parts[1]
        if state != "device" and (
            ep.startswith("127.0.0.1:") or ep.startswith(f"{wifi_ip}:") or (extra_serial and ep == extra_serial)
        ):
            to_drop.append(ep)
    for ep in to_drop:
        if deadline is not None and time.monotonic() >= deadline:
            break
        try:
            sp.run(["adb", "disconnect", ep], capture_output=True, text=True, timeout=_rem(2.5))
        except Exception:
            pass


def _validate_ssh_relay(relay: str) -> str:
    """Validate SSH relay host/user@host against option injection and shell metacharacters."""
    r = relay.strip()
    if not r:
        return ""
    if r.startswith("-") or not re.fullmatch(r"[A-Za-z0-9._-]+(?:@[A-Za-z0-9._-]+)?", r):
        raise ValueError(f"Unsafe FINDX8_ADB_RELAY value: {relay!r}")
    return r


def _is_usb_adb_device_line(serial: str, line: str) -> bool:
    """Return True iff `adb devices -l` line represents a direct USB device (`usb:` transport token)."""
    if ":" in serial:
        return False
    low_s = serial.lower()
    if "._adb-tls-" in low_s or low_s.startswith("adb-") or "._tcp" in low_s:
        return False
    tokens = line.split()[2:]
    return any(tok.startswith("usb:") for tok in tokens)


def _reconnect_findx8_wifi_adb(
    extra_stale_serial: str | None = None,
    *,
    deadline_s: float = 15.0,
) -> AdbDevice | None:
    """Auto-scan Find X8 Wi-Fi ADB ports (30000..46999), open owned SSH tunnel if via relay, and verify serialno."""
    wifi_ip = os.environ.get("FINDX8_WIFI_IP", DEFAULT_FINDX8_WIFI_IP).strip()
    relay_raw = os.environ.get("FINDX8_ADB_RELAY", DEFAULT_FINDX8_ADB_RELAY).strip()
    if not wifi_ip or wifi_ip.startswith("-") or not re.fullmatch(r"[A-Za-z0-9._-]+", wifi_ip):
        return None
    relay = _validate_ssh_relay(relay_raw) if relay_raw else ""

    deadline = time.monotonic() + max(2.0, float(deadline_s))
    # Reserve final 1.2s strictly inside deadline_s for disconnect/SSH teardown so total elapsed never exceeds deadline_s.
    teardown_reserve_s = 1.2
    work_deadline = deadline - teardown_reserve_s

    def _remaining(cap: float, *, for_teardown: bool = False) -> float | None:
        limit = deadline if for_teardown else work_deadline
        rem = limit - time.monotonic()
        if rem <= 0.05:
            return None
        return min(cap, rem)

    _disconnect_stale_adb_endpoints(wifi_ip, extra_serial=extra_stale_serial, deadline=work_deadline)
    if _remaining(1.0) is None:
        return None

    def _close_sock(sock: Path | None) -> None:
        exit_to = _remaining(0.6, for_teardown=True)
        if exit_to is not None:
            _teardown_ssh_sock(sock, relay, timeout_s=exit_to)

    ping_rem = _remaining(2.0)
    direct = (not relay) or (ping_rem is not None and _is_direct_host_reachable(wifi_ip, timeout_s=ping_rem))
    scan_rem = _remaining(8.0)
    if scan_rem is None or scan_rem < 0.5:
        return None
    try:
        if direct:
            open_ports = _scan_tcp_ports_local(wifi_ip, deadline=min(work_deadline, time.monotonic() + scan_rem))
        else:
            open_ports = _scan_tcp_ports_via_relay(relay, wifi_ip, cmd_timeout_s=scan_rem)
    except Exception:
        return None

    if not open_ports or _remaining(0.5) is None:
        return None

    sock_dir = _get_writable_tmp_dir()
    for port in open_ports:
        tun_rem = _remaining(4.0)
        if tun_rem is None:
            break
        ctl_sock: Path | None = None
        if direct:
            endpoint = f"{wifi_ip}:{port}"
        else:
            # Always bind a fresh ephemeral local port inside a fresh mkdtemp dir (never unlink pre-existing sockets).
            local_port = _alloc_local_ephemeral_port()
            endpoint = f"127.0.0.1:{local_port}"
            tun_dir = Path(tempfile.mkdtemp(prefix="findx8_adb_tun_", dir=str(sock_dir)))
            ctl_sock = tun_dir / f"ctl_{port}.sock"
            conn_to = max(1, min(4, int(tun_rem)))
            try:
                tun = sp.run(
                    [
                        "ssh",
                        "-o", "BatchMode=yes",
                        "-o", f"ConnectTimeout={conn_to}",
                        "-o", "ExitOnForwardFailure=yes",
                        "-o", "ServerAliveInterval=30",
                        "-M", "-S", str(ctl_sock),
                        "-fNT",
                        "-L", f"127.0.0.1:{local_port}:{wifi_ip}:{port}",
                        "--",
                        relay,
                    ],
                    capture_output=True,
                    text=True,
                    timeout=tun_rem,
                )
            except Exception:
                _close_sock(ctl_sock)
                continue
            if tun.returncode != 0:
                _close_sock(ctl_sock)
                continue
        connected = False
        try:
            c_rem = _remaining(2.5)
            if c_rem is not None:
                sp.run(["adb", "connect", endpoint], capture_output=True, text=True, timeout=c_rem)
            s_rem = _remaining(2.0)
            if s_rem is not None:
                dev = AdbDevice(endpoint, relay_ctl_sock=ctl_sock, relay_host=relay if ctl_sock else None)
                state = dev.run("get-state", check=False, capture=True, timeout=s_rem).stdout.strip()
                if state == "device":
                    p_rem = _remaining(2.0)
                    if p_rem is not None:
                        prop = dev.sh("getprop ro.serialno", check=False, timeout=p_rem)
                        if prop == FINDX8_SERIALNO:
                            via = "direct" if direct else f"relay {relay}"
                            print(f"[adb] auto-reconnected OPPO Find X8 at {endpoint} ({via}, ip={wifi_ip})", flush=True)
                            connected = True
                            return dev
        except Exception:
            pass
        finally:
            if not connected:
                dc_to = _remaining(0.6, for_teardown=True)
                if dc_to is not None:
                    try:
                        sp.run(["adb", "disconnect", endpoint], capture_output=True, text=True, timeout=dc_to)
                    except Exception:
                        pass
                _close_sock(ctl_sock)
    return None


def _wifi_reconnect_enabled() -> bool:
    return os.environ.get("FINDX8_WIFI_RECONNECT", "0").strip().lower() in ("1", "true", "yes", "on")


def discover_findx8(explicit_serial: str | None) -> AdbDevice:
    wifi_opt_in = _wifi_reconnect_enabled()
    if explicit_serial:
        dev = AdbDevice(explicit_serial)
        try:
            state = dev.run("get-state", check=False, capture=True, timeout=6).stdout.strip()
        except sp.TimeoutExpired:
            state = "offline"
        if state == "device":
            prop = dev.sh("getprop ro.serialno", check=False, timeout=6)
            if prop != FINDX8_SERIALNO:
                raise RuntimeError(f"Device {explicit_serial!r} ro.serialno={prop!r} != {FINDX8_SERIALNO!r}")
            return dev
        if wifi_opt_in:
            reconnected = _reconnect_findx8_wifi_adb(extra_stale_serial=explicit_serial)
            if reconnected is not None:
                return reconnected
            raise RuntimeError(
                f"ADB device {explicit_serial!r} is not online (state={state!r}) and Wi-Fi auto-reconnect failed"
            )
        raise RuntimeError(
            f"ADB device {explicit_serial!r} is not online (state={state!r}); "
            "plug local USB ADB or set FINDX8_WIFI_RECONNECT=1 for Wi-Fi port-scan"
        )

    out = sp.check_output(["adb", "devices", "-l"], text=True, timeout=8)
    online_usb: list[str] = []
    online_net: list[str] = []
    for line in out.splitlines()[1:]:
        parts = line.split()
        if len(parts) >= 2 and parts[1] == "device":
            cand = parts[0]
            if _is_usb_adb_device_line(cand, line):
                online_usb.append(cand)
            else:
                online_net.append(cand)

    # In default USB-only mode (FINDX8_WIFI_RECONNECT=0), NEVER fall back to TCP/mDNS wireless endpoints.
    candidates = (online_usb + online_net) if wifi_opt_in else online_usb
    for cand in candidates:
        dev = AdbDevice(cand)
        try:
            prop = dev.sh("getprop ro.serialno", check=False, timeout=6)
        except sp.TimeoutExpired:
            continue
        if prop == FINDX8_SERIALNO:
            return dev

    if wifi_opt_in:
        reconnected = _reconnect_findx8_wifi_adb()
        if reconnected is not None:
            return reconnected
        raise RuntimeError(
            f"No online OPPO Find X8 (ro.serialno={FINDX8_SERIALNO}) found via `adb devices -l` or Wi-Fi ADB auto-reconnect"
        )
    raise RuntimeError(
        f"No online local USB OPPO Find X8 (ro.serialno={FINDX8_SERIALNO}) found via `adb devices -l` "
        "(plug local USB ADB or set FINDX8_WIFI_RECONNECT=1 for Wi-Fi ADB)"
    )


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
    """Snapshot SHA-256 of ALL files & symlinks under files/<save_name> plus totkrecompandroid.ini.

    Passes paths as positional args to `sh -c '...' _` (safe even for names containing spaces), avoids
    pipelines that mask `find`/`sha256sum` exit codes, and validates strict 64-hex SHA-256 or `__ABSENT__`.
    """
    if not save_name or "/" in save_name or "\\" in save_name or save_name in (".", "..") or "\n" in save_name or "\r" in save_name:
        raise ValueError(f"Unsafe source save name: {save_name!r}")
    hashes: dict[str, str] = {}
    save_dir = f"files/{save_name}"
    save_root = f"{save_dir}/save_0"
    manifest = dev.sh(
        f"run-as {PKG} sh -c 'set -e; test -d \"$2\"; "
        f"raw=$(find \"$1\" \\( -type f -o -type l \\)); "
        f"sorted=$(printf \"%s\\n\" \"$raw\" | sort); "
        f"printf \"%s\\n\" \"$sorted\" | while IFS= read -r p; do "
        f"[ -z \"$p\" ] && continue; "
        f"if [ -L \"$p\" ]; then "
        f"tgt=$(readlink \"$p\"); "
        f"if [ -f \"$p\" ]; then hl=$(sha256sum \"$p\"); h=${{hl%% *}}; [ -n \"$h\" ]; else h=BROKEN; fi; "
        f"printf \"L %s -> %s %s\\n\" \"$p\" \"$tgt\" \"$h\"; "
        f"else hl=$(sha256sum \"$p\"); [ -n \"$hl\" ]; printf \"F %s\\n\" \"$hl\"; fi; "
        f"done; echo __MANIFEST_OK__' _ {shlex.quote(save_dir)} {shlex.quote(save_root)}",
        check=True,
    )
    lines = [ln.strip() for ln in manifest.splitlines() if ln.strip()]
    if not lines or lines[-1] != "__MANIFEST_OK__":
        raise RuntimeError(f"Failed to read complete protected save manifest for {save_root!r}")
    entries = lines[:-1]
    if not entries or not any("progress.sav" in ln for ln in entries):
        raise RuntimeError(f"Source save missing on device: {save_root}/slot_*/progress.sav")
    for ln in entries:
        ok_entry = (
            re.fullmatch(r"F [0-9a-fA-F]{64}\s+.+", ln) is not None
            or re.fullmatch(r"L .+ -> .+ (?:[0-9a-fA-F]{64}|BROKEN)", ln) is not None
        )
        if not ok_entry:
            raise RuntimeError(f"Malformed protected save manifest entry: {ln!r}")
    hashes["source_save_manifest"] = hashlib.sha256("\n".join(entries).encode("utf-8")).hexdigest()
    hashes["source_save_files"] = str(len(entries))

    ini_script = (
        'set -e; p="$1"; d=$(dirname "$p"); '
        'if [ -L "$p" ]; then tgt=$(readlink "$p"); '
        'if [ -f "$p" ]; then hl=$(sha256sum "$p"); h=${hl%% *}; [ -n "$h" ]; else h=BROKEN; fi; '
        'printf "SYMLINK:%s:%s\\n" "$tgt" "$h"; '
        'elif [ -f "$p" ]; then hl=$(sha256sum "$p"); h=${hl%% *}; [ -n "$h" ]; printf "FILE:%s\\n" "$h"; '
        'elif [ -d "$d" ] && [ -x "$d" ] && ls "$d" >/dev/null 2>&1 && [ ! -e "$p" ] && [ ! -L "$p" ]; then echo __ABSENT__; '
        'elif [ ! -e "$d" ] && [ ! -L "$d" ]; then p2=$(dirname "$d"); '
        'if [ -d "$p2" ] && [ -x "$p2" ] && ls "$p2" >/dev/null 2>&1; then echo __ABSENT__; else echo __INACCESSIBLE__; fi; '
        'else echo __INACCESSIBLE__; fi'
    )
    for label, cmd in [
        ("ini_int", f"run-as {PKG} sh -c {shlex.quote(ini_script)} _ files/totkrecompandroid.ini"),
        ("ini_ext", f"sh -c {shlex.quote(ini_script)} _ {shlex.quote(FILES_EXT + '/totkrecompandroid.ini')}"),
    ]:
        h = dev.sh(cmd, check=True).strip()
        tok = h.splitlines()[0].strip() if h else ""
        valid_tok = (
            tok == "__ABSENT__"
            or re.fullmatch(r"FILE:[0-9a-fA-F]{64}", tok) is not None
            or re.fullmatch(r"SYMLINK:.+:(?:[0-9a-fA-F]{64}|BROKEN)", tok) is not None
        )
        if not valid_tok:
            raise RuntimeError(f"Unexpected protected-file probe output for {label}: {h!r}")
        hashes[label] = tok
    return hashes


def verify_protected_hashes(dev: AdbDevice, save_name: str, before: dict[str, str]) -> None:
    after = snapshot_protected_hashes(dev, save_name)
    for k in sorted(set(before.keys()) | set(after.keys())):
        if after.get(k) != before.get(k):
            raise RuntimeError(f"Protected file {k} changed! before={before.get(k)} after={after.get(k)}")
    print(
        f"[verify] source save ({before.get('source_save_files', '?')} entries) & totkrecompandroid.ini sha256 intact "
        f"({before['source_save_manifest'][:12]}...)",
        flush=True,
    )


def deploy_hotlib(dev: AdbDevice, lib_path: Path) -> str:
    if not lib_path.is_file():
        raise FileNotFoundError(f"Hotlib not found: {lib_path}")
    assert_app_stopped(dev)
    want_md5 = hashlib.md5(lib_path.read_bytes()).hexdigest()
    nonce = uuid.uuid4().hex[:12]
    tmp_dev = f"/data/local/tmp/libmain_{nonce}.so"
    stage = f"code_cache/hotlib/libmain_{nonce}.so"
    dest = "code_cache/hotlib/libmain.so"
    try:
        dev.push(lib_path, tmp_dev)
        dev.sh(
            f"run-as {PKG} mkdir -p code_cache/hotlib && "
            f"run-as {PKG} cp {shlex.quote(tmp_dev)} {shlex.quote(stage)} && "
            f"run-as {PKG} chmod 0555 {shlex.quote(stage)}"
        )
        got_stage = dev.sh(f"run-as {PKG} md5sum {shlex.quote(stage)}").split()[0]
        if got_stage != want_md5:
            raise RuntimeError(f"Stage MD5 mismatch: want={want_md5} got={got_stage}")
        dev.sh(f"run-as {PKG} mv -f {shlex.quote(stage)} {dest}")
        mode = dev.sh(f"run-as {PKG} stat -c %a {dest}")
        got = dev.sh(f"run-as {PKG} md5sum {dest}").split()[0]
        if mode != "555" or got != want_md5:
            raise RuntimeError(f"Hotlib verify failed: mode={mode} md5={got} want={want_md5}")
        print(f"[hotlib] MD5_MATCH {want_md5} chmod 0555 ({lib_path.name})", flush=True)
        return want_md5
    finally:
        dev.sh(f"rm -f {shlex.quote(tmp_dev)}", check=False)
        dev.sh(f"run-as {PKG} rm -f {shlex.quote(stage)}", check=False)


def _validate_tag(tag: str) -> str:
    if not tag or tag in (".", "..") or not re.fullmatch(r"[A-Za-z0-9_.-]{1,64}", tag):
        raise ValueError(f"Invalid tag: {tag!r}")
    return tag


def _prepare_host_out_dir(out_dir: Path) -> None:
    """Ensure host output directory exists and contains no stale evidence from an earlier run."""
    out_dir.mkdir(parents=True, exist_ok=True)
    stale_exact = (
        "game.log",
        "icons.tar",
        "thermal.txt",
        "thermal.tsv",
        "clock.tsv",
        "audit_video.json",
        "summary.json",
        "soak_summary.json",
        "initial.png",
        "aim.png",
        "fall.png",
        "end.png",
    )
    stale = [name for name in stale_exact if (out_dir / name).exists()]
    stale.extend(sorted(p.name for p in out_dir.glob("*.mp4")))
    if stale:
        raise RuntimeError(
            f"Refusing to reuse host output dir {out_dir} containing stale run artifacts ({', '.join(stale[:6])}); "
            "choose a fresh --out-dir or --tag"
        )


def _validate_scratch_save_copy(save_name: str, save_copy_rel: str) -> str:
    """Validate that scratch save copy path is strictly isolated from source save dir."""
    if not save_name or "/" in save_name or "\\" in save_name or save_name in (".", ".."):
        raise ValueError(f"Unsafe source save name: {save_name!r}")
    norm_src = posixpath.normpath(f"files/{save_name}").rstrip("/")
    norm_copy = posixpath.normpath(save_copy_rel).rstrip("/")
    if not norm_copy.startswith("files/_autotest_") or norm_copy == "files/_autotest_":
        raise ValueError(f"Refusing non-scratch save_copy_rel: {save_copy_rel!r}")
    if norm_copy == norm_src or norm_copy.startswith(norm_src + "/") or norm_src.startswith(norm_copy + "/"):
        raise ValueError(
            f"Scratch save dir {norm_copy!r} collides with source save dir {norm_src!r}; "
            "pick a distinct --tag so cleanup cannot delete the source save"
        )
    return norm_src


def _remove_owned_save_dir(dev: AdbDevice, norm_copy: str, norm_src: str | None, owner_token: str) -> None:
    """Delete an owned scratch save dir ONLY if marker exists AND canonical realpaths strictly succeed and differ."""
    marker = f"{norm_copy}/.autotest_owner_{owner_token}"
    if norm_src:
        rm_script = (
            'test -f "$1" && '
            's=$(readlink -f "$2" 2>/dev/null) && [ -n "$s" ] && '
            'c=$(readlink -f "$3" 2>/dev/null) && [ -n "$c" ] && '
            '[ "$s" != "$c" ] && '
            'case "$c" in "$s"/*) false;; *) true;; esac && '
            'case "$s" in "$c"/*) false;; *) true;; esac && '
            'rm -rf "$3" || true'
        )
        dev.sh(
            f"run-as {PKG} sh -c {shlex.quote(rm_script)} _ {shlex.quote(marker)} {shlex.quote(norm_src)} {shlex.quote(norm_copy)}",
            check=False,
        )
    else:
        rm_script = 'test -f "$1" && c=$(readlink -f "$2" 2>/dev/null) && [ -n "$c" ] && rm -rf "$2" || true'
        dev.sh(
            f"run-as {PKG} sh -c {shlex.quote(rm_script)} _ {shlex.quote(marker)} {shlex.quote(norm_copy)}",
            check=False,
        )


def _sanitize_scratch_ini_text(text: str) -> str:
    """Strip isolation-breaking env overrides from `driver_env = ...` inside a scratch INI copy."""
    forbidden_exact = {"LARECOMP_SETTINGS", "LARECOMP_DATA_ROOT", "LARECOMP_DEBUG_DIR", "LARECOMP_INPUT_RECORD"}
    out_lines: list[str] = []
    for ln in text.splitlines():
        m = re.match(r"^(\s*driver_env\s*=\s*)(.*)$", ln, flags=re.IGNORECASE)
        if not m:
            out_lines.append(ln)
            continue
        prefix, val = m.group(1), m.group(2)
        # Match device.c:2729-2735 splitting on commas before NAME= as well as whitespace / semicolons.
        norm = re.sub(r",(?=[A-Za-z_][A-Za-z0-9_]*=)", " ", val)
        kept: list[str] = []
        for tok in re.split(r"[\s;]+", norm.strip()):
            if not tok:
                continue
            if "=" in tok:
                k = tok.split("=", 1)[0].strip().upper()
                if k in forbidden_exact or k.startswith("LARECOMP_SAVE"):
                    continue
            kept.append(tok)
        out_lines.append(prefix + " ".join(kept))
    return ("\n".join(out_lines) + ("\n" if text.endswith("\n") or out_lines else ""))


def _seed_scratch_ini_from_device(dev: AdbDevice, norm_copy: str) -> str | None:
    """Seed scratch totkrecompandroid.ini preferring active external data root, then internal fallback.

    Returns source label ('external', 'internal', or None if neither exists). Strips LARECOMP_SETTINGS /
    LARECOMP_SAVE* / LARECOMP_DATA_ROOT from `driver_env` so device.c cannot override test isolation.
    """
    ext_ini = f"{FILES_EXT}/totkrecompandroid.ini"
    ext_probe = dev.sh(
        f"sh -c 'if [ -f \"$1\" ] && [ ! -L \"$1\" ]; then printf \"__INI_FOUND__\\n\"; cat \"$1\"; "
        f"else printf \"__INI_NONE__\\n\"; fi' _ {shlex.quote(ext_ini)}",
        check=True,
    )
    src_kind: str | None = None
    raw_ini: str | None = None
    if ext_probe.startswith("__INI_FOUND__"):
        src_kind = "external"
        raw_ini = ext_probe[len("__INI_FOUND__"):].lstrip("\r\n")
    else:
        int_probe = dev.sh(
            f"run-as {PKG} sh -c 'if [ -f files/totkrecompandroid.ini ] && [ ! -L files/totkrecompandroid.ini ]; "
            f"then printf \"__INI_FOUND__\\n\"; cat files/totkrecompandroid.ini; else printf \"__INI_NONE__\\n\"; fi'",
            check=True,
        )
        if int_probe.startswith("__INI_FOUND__"):
            src_kind = "internal"
            raw_ini = int_probe[len("__INI_FOUND__"):].lstrip("\r\n")
    if raw_ini is not None:
        sanitized = _sanitize_scratch_ini_text(raw_ini)
        b64 = base64.b64encode(sanitized.encode("utf-8")).decode("ascii")
        dev.sh(
            f"run-as {PKG} sh -c 'printf \"%s\" \"$1\" | base64 -d > \"$2/totkrecompandroid.ini\"' "
            f"_ {shlex.quote(b64)} {shlex.quote(norm_copy)}",
            check=True,
        )
    return src_kind


def _prepare_scratch_save_copy(dev: AdbDevice, save_name: str, save_copy_rel: str) -> tuple[str, str]:
    """Verify canonical device paths, refuse pre-existing/symlink collisions, copy save_0 + scratch INI, and write owner token.

    Returns (canonical_src_rel, owner_token).
    """
    norm_src = _validate_scratch_save_copy(save_name, save_copy_rel)
    norm_copy = posixpath.normpath(save_copy_rel).rstrip("/")

    # Refuse adopting a pre-existing scratch dir (or symlink) so cleanup only ever deletes dirs we created.
    exists_copy = dev.sh(
        f"run-as {PKG} sh -c '(test -e \"$1\" || test -L \"$1\") && echo EXISTS || echo FREE' _ {shlex.quote(norm_copy)}",
        check=False,
    ).strip()
    if exists_copy != "FREE":
        raise RuntimeError(
            f"Refusing to adopt pre-existing scratch save dir {norm_copy!r} on device; pick a unique --tag"
        )

    # Resolve canonical realpath of source save AND files root — NEVER proceed if canonical resolution fails.
    src_real = dev.sh(
        f"run-as {PKG} sh -c 'readlink -f \"$1\" 2>/dev/null || true' _ {shlex.quote(norm_src)}",
        check=False,
    ).strip().rstrip("/")
    files_real = dev.sh(
        f"run-as {PKG} sh -c 'readlink -f files 2>/dev/null || true'",
        check=False,
    ).strip().rstrip("/")
    if not src_real or not files_real:
        raise RuntimeError(
            f"Failed to resolve canonical realpath on device (src_real={src_real!r}, files_real={files_real!r})"
        )
    copy_real = posixpath.normpath(f"{files_real}/{norm_copy[len('files/'):]}").rstrip("/")
    if copy_real == src_real or copy_real.startswith(src_real + "/") or src_real.startswith(copy_real + "/"):
        raise RuntimeError(
            f"Canonical source save path {src_real!r} collides with scratch dir {copy_real!r}"
        )

    # Refuse source saves containing any nested symlink so copied slots can never redirect writes into protected storage.
    src_links = dev.sh(
        f"run-as {PKG} sh -c 'find \"$1\" -type l 2>/dev/null | head -5 || true' _ {shlex.quote(norm_src)}",
        check=False,
    ).strip()
    if src_links:
        raise RuntimeError(
            f"Refusing to copy source save {norm_src!r} containing nested symlink(s): {src_links.splitlines()[0]!r}"
        )

    owner_token = uuid.uuid4().hex
    marker = f"{norm_copy}/.autotest_owner_{owner_token}"
    dir_created = False
    marker_created = False
    try:
        dev.sh(f"run-as {PKG} mkdir {shlex.quote(norm_copy)}")
        dir_created = True
        dev.sh(f"run-as {PKG} touch {shlex.quote(marker)}")
        marker_created = True
        dev.sh(f"run-as {PKG} cp -RL {shlex.quote(norm_src + '/save_0')} {shlex.quote(norm_copy + '/')}")
        # Seed scratch totkrecompandroid.ini preferring active external data root (paths.c:198) over internal,
        # stripping isolation-breaking driver_env overrides so LARECOMP_SETTINGS stays airtight.
        _seed_scratch_ini_from_device(dev, norm_copy)
        dst_links = dev.sh(
            f"run-as {PKG} sh -c 'find \"$1\" -type l 2>/dev/null | head -5 || true' _ {shlex.quote(norm_copy)}",
            check=False,
        ).strip()
        if dst_links:
            raise RuntimeError(
                f"Scratch save copy {norm_copy!r} contains unexpected symlink(s): {dst_links.splitlines()[0]!r}"
            )
    except Exception:
        if marker_created:
            _remove_owned_save_dir(dev, norm_copy, norm_src, owner_token)
        elif dir_created:
            dev.sh(f"run-as {PKG} rmdir {shlex.quote(norm_copy)} 2>/dev/null || true", check=False)
        raise
    return norm_src, owner_token


def _prepare_owned_device_dirs(
    dev: AdbDevice,
    dbg_dir: str,
    owner_token: str,
    *,
    tmp_dir: str | None = None,
) -> tuple[str, tuple[str, ...]]:
    """Exclusively create external debug dir (and optional tmp dir) stamped with owner_token; clean up on partial failure."""
    norm_dbg = posixpath.normpath(dbg_dir).rstrip("/")
    if not norm_dbg.startswith(f"{FILES_EXT}/_autotest_") or norm_dbg == f"{FILES_EXT}/_autotest_":
        raise ValueError(f"Unsafe dbg_dir: {dbg_dir!r}")
    ex_dbg = dev.sh(
        f"sh -c '(test -e \"$1\" || test -L \"$1\") && echo EXISTS || echo FREE' _ {shlex.quote(norm_dbg)}",
        check=False,
    ).strip()
    if ex_dbg != "FREE":
        raise RuntimeError(f"Refusing to adopt pre-existing debug dir {norm_dbg!r}; pick a unique --tag")
    dbg_marker = f"{norm_dbg}/.autotest_owner_{owner_token}"
    dbg_dir_created = False
    dbg_marker_created = False
    tmp_dir_created = False
    tmp_marker_created = False
    norm_tmp: str | None = None
    tmp_marker = ""
    owned_tmp: list[str] = []
    try:
        dev.sh(f"mkdir {shlex.quote(norm_dbg)}")
        dbg_dir_created = True
        dev.sh(f"touch {shlex.quote(dbg_marker)}")
        dbg_marker_created = True
        if tmp_dir is not None:
            norm_tmp = posixpath.normpath(tmp_dir).rstrip("/")
            if not norm_tmp.startswith("/data/local/tmp/") or norm_tmp == "/data/local/tmp":
                raise ValueError(f"Unsafe tmp_dir: {tmp_dir!r}")
            sh_path = f"{norm_tmp}.sh"
            ex_tmp = dev.sh(
                f"sh -c '(test -e \"$1\" || test -L \"$1\" || test -e \"$2\" || test -L \"$2\") && echo EXISTS || echo FREE' "
                f"_ {shlex.quote(norm_tmp)} {shlex.quote(sh_path)}",
                check=False,
            ).strip()
            if ex_tmp != "FREE":
                raise RuntimeError(f"Refusing to adopt pre-existing tmp path {norm_tmp!r}; pick a unique --tag")
            tmp_marker = f"{norm_tmp}/.autotest_owner_{owner_token}"
            dev.sh(f"mkdir {shlex.quote(norm_tmp)}")
            tmp_dir_created = True
            dev.sh(f"touch {shlex.quote(tmp_marker)}")
            tmp_marker_created = True
            owned_tmp.extend([norm_tmp, sh_path])
    except Exception:
        if tmp_marker_created and norm_tmp:
            dev.sh(f"sh -c 'test -f \"$1\" && rm -rf \"$2\" || true' _ {shlex.quote(tmp_marker)} {shlex.quote(norm_tmp)}", check=False)
        elif tmp_dir_created and norm_tmp:
            dev.sh(f"rmdir {shlex.quote(norm_tmp)} 2>/dev/null || true", check=False)
        if dbg_marker_created:
            dev.sh(f"sh -c 'test -f \"$1\" && rm -rf \"$2\" || true' _ {shlex.quote(dbg_marker)} {shlex.quote(norm_dbg)}", check=False)
        elif dbg_dir_created:
            dev.sh(f"rmdir {shlex.quote(norm_dbg)} 2>/dev/null || true", check=False)
        raise
    return norm_dbg, tuple(owned_tmp)


def cleanup_device(
    dev: AdbDevice,
    save_copy_rel: str,
    dbg_dir: str | None,
    *,
    tmp_paths: tuple[str, ...] = (),
    source_save_rel: str | None = None,
    owner_token: str | None = None,
    keep_files: bool = False,
    app_launched: bool = False,
) -> None:
    if app_launched:
        dev.sh(f"am force-stop {PKG}", check=False)
    valid_token = bool(owner_token) and re.fullmatch(r"[0-9a-f]{32}", owner_token or "") is not None
    # Remove ONLY explicit paths owned by this run (never wildcard /data/local/tmp/totk_* or shared libmain.so).
    if valid_token:
        for tp in tmp_paths:
            norm_tp = posixpath.normpath(tp).rstrip("/")
            if not (norm_tp.startswith("/data/local/tmp/") and norm_tp != "/data/local/tmp"):
                continue
            if norm_tp.endswith(".sh"):
                dev.sh(f"rm -f {shlex.quote(norm_tp)}", check=False)
            else:
                t_marker = f"{norm_tp}/.autotest_owner_{owner_token}"
                dev.sh(
                    f"sh -c 'test -f \"$1\" && rm -rf \"$2\" || true' _ {shlex.quote(t_marker)} {shlex.quote(norm_tp)}",
                    check=False,
                )
    if not keep_files and valid_token:
        assert owner_token is not None
        norm_copy = posixpath.normpath(save_copy_rel).rstrip("/")
        norm_src = posixpath.normpath(source_save_rel).rstrip("/") if source_save_rel else None
        safe_save_rm = (
            norm_copy.startswith("files/_autotest_")
            and norm_copy != "files/_autotest_"
            and (
                norm_src is None
                or (
                    norm_copy != norm_src
                    and not norm_copy.startswith(norm_src + "/")
                    and not norm_src.startswith(norm_copy + "/")
                )
            )
        )
        if safe_save_rm:
            _remove_owned_save_dir(dev, norm_copy, norm_src, owner_token)
        if dbg_dir:
            norm_dbg = posixpath.normpath(dbg_dir).rstrip("/")
            if norm_dbg.startswith(f"{FILES_EXT}/_autotest_") and norm_dbg != f"{FILES_EXT}/_autotest_":
                d_marker = f"{norm_dbg}/.autotest_owner_{owner_token}"
                dev.sh(
                    f"sh -c 'test -f \"$1\" && rm -rf \"$2\" || true' _ {shlex.quote(d_marker)} {shlex.quote(norm_dbg)}",
                    check=False,
                )


def _finalize_device_run(
    dev: AdbDevice,
    save_name: str,
    before_hashes: dict[str, str],
    save_copy_rel: str,
    owned_dbg_dir: str | None,
    *,
    owned_tmp_paths: tuple[str, ...] = (),
    source_save_rel: str | None = None,
    owner_token: str | None = None,
    keep_files: bool = False,
    app_launched: bool = False,
) -> None:
    """Always run verify_protected_hashes even if cleanup_device raises."""
    cleanup_err: Exception | None = None
    try:
        cleanup_device(
            dev,
            save_copy_rel,
            owned_dbg_dir,
            tmp_paths=owned_tmp_paths,
            source_save_rel=source_save_rel,
            owner_token=owner_token,
            keep_files=keep_files,
            app_launched=app_launched,
        )
    except Exception as exc:
        cleanup_err = exc
    verify_protected_hashes(dev, save_name, before_hashes)
    if cleanup_err is not None:
        raise cleanup_err


# Strict allowlist of safe read-only tuning/diagnostic env vars permitted via --extra-env.
# Any file-output, path, save, settings, or unknown env key is rejected before Activity launch.
_ALLOWED_EXTRA_ENV = frozenset({
    "LARECOMP_REVZ",
    "LARECOMP_FORCE_FPS_MODE",
    "LARECOMP_FPS_MODE",
    "LARECOMP_DEFAULT_FPS_MODE",
    "LARECOMP_DEFAULT_SYNC_LAG",
    "LARECOMP_LAG_SETTLE",
    "LARECOMP_NATIVE",
    "LARECOMP_WIDESCREEN",
    "LARECOMP_NEAR_MIN",
    "LARECOMP_LSFG",
    "LARECOMP_GAME_FXAA",
    "LARECOMP_VRS",
    "LARECOMP_SHADOW_RES",
    "LARECOMP_THERMAL_RES",
    "LARECOMP_THERMAL_STEP",
    "LARECOMP_BCN_ASTC",
    "LARECOMP_BC1_ASTC",
    "LARECOMP_MIN_ANISO",
    "LARECOMP_SCENE_FXAA",
    "LARECOMP_VK_NOFRAG_FAST",
    "LARECOMP_VK_KEEP_FULLSCREEN",
    "LARECOMP_NPU_PROBE",
    "LARECOMP_NPU_PROBE_FRAME",
    "LARECOMP_NPU_FG",
    "LARECOMP_NPU_API",
    "LARECOMP_NPU_FG_GRID",
    "LARECOMP_NPU_SR",
    "LARECOMP_NPU_WAIT_MS",
    "LARECOMP_FG_BACKEND",
    "LARECOMP_LSFG_PRE_HUD",
    "LARECOMP_LSFG_MULT",
    "LARECOMP_FEEDBACK_SELF_ALL_COPY",
    "LARECOMP_VK_ASYNC",
    "LARECOMP_TEXREG_QUEUE",
    "LARECOMP_SMART_60_PACE",
    "LARECOMP_TERRAIN_TILE_SYNC",
    "LARECOMP_VK_RASTER_ORDER",
    "LARECOMP_VK_SELECTIVE_ROAA",
    "LARECOMP_VK_NO_ROAA",
    "LARECOMP_VK_FB_FETCH",
    "LARECOMP_TEX_SNAPSHOTS",
    "LARECOMP_GPUPROF_AT",
    "LARECOMP_VK_PROF",
    "LARECOMP_LOG_FRAMEDRAWS",
    "LARECOMP_NEAR_LOG",
    "LARECOMP_LOG_PACE",
    "LARECOMP_LOG_SYNC",
    "LARECOMP_LOG_SYNC_LAG",
    "LARECOMP_LOG_CUTSCENE",
    "LARECOMP_LOG_GPU_FLOOR",
    "LARECOMP_LOG_FONT_BDA",
    "LARECOMP_FRAME_STAMP",
    "LARECOMP_NO_LAUNCHER",
    "LARECOMP_NO_USER_INPUT",
    "LARECOMP_TOUCH_DIRECT",
    "LARECOMP_MOTION_TEST",
    "LARECOMP_INPUT_START_FRAME",
    "LARECOMP_INPUT_ANCHOR_WORLD",
    "LARECOMP_INPUT_FRAME_SYNC",
    "LARECOMP_INPUT_GUIDE",
    "LARECOMP_SYNC_FLUSH",
    "LARECOMP_VK_NO_PIPELINE_CACHE",
    "LARECOMP_VK_NO_SPIRV_CACHE",
    "LARECOMP_VK_NO_PLACED",
    "LARECOMP_SCALE",
    "LARECOMP_SCENE_SNAP",
    "LARECOMP_SCENE_SXY",
    "LARECOMP_POWER_SAVE",
    "LARECOMP_SAFE_INSETS",
    "LARECOMP_CRISP_MIGRATE",
    "LARECOMP_GAME_STATE",
    "LARECOMP_UPSCALER",
    "LARECOMP_NPU_SR_WAIT_MS",
    "LARECOMP_NPU_SR_SHARP",
    "LARECOMP_NPU_SR_AA",
    "LARECOMP_FG_ENGINE_MV",
    "LARECOMP_FG_CAM_LAG",
    "LARECOMP_FG_CAM_LOG",
    "LARECOMP_FG_CAM_VERIFY",
    "LARECOMP_NPU_V2",
})


def _validate_device_path_arg(path: str, *, label: str = "path") -> str:
    """Validate a device file path passed into Activity env/shell (no whitespace, commas, traversal, or shell chars)."""
    p = path.strip()
    if not p or p != path or not re.fullmatch(r"[A-Za-z0-9_./+-]+", p):
        raise ValueError(f"Unsafe device {label}: {path!r}")
    parts = p.split("/")
    if ".." in parts:
        raise ValueError(f"Path traversal forbidden in device {label}: {path!r}")
    return p


def validate_extra_env(extra_env: str, *, forbid: tuple[str, ...] = ()) -> list[str]:
    """Validate --extra-env matching TOTKRecompAndroidActivity's [,\\s]+ separator semantics against a strict allowlist."""
    if not extra_env.strip():
        return []
    if re.search(r"['\"`$;&|<>\\\x00-\x1f\x7f]", extra_env):
        raise ValueError(f"Unsafe shell/control character in --extra-env: {extra_env!r}")
    blocked = {k.upper() for k in forbid}
    tokens = [tok for tok in re.split(r"[\s,]+", extra_env.strip()) if tok]
    if not tokens:
        return []
    if "=" not in tokens[0]:
        raise ValueError(f"Malformed leading --extra-env token (missing '='): {tokens[0]!r}")
    out_tokens: list[str] = []
    for tok in tokens:
        if "=" in tok:
            key, val = tok.split("=", 1)
            if not re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", key):
                raise ValueError(f"Malformed env key in --extra-env: {tok!r}")
            ku = key.upper()
            if ku in blocked or ku not in _ALLOWED_EXTRA_ENV:
                raise ValueError(f"Forbidden or unallowlisted env variable in this suite: {key}")
            if not re.fullmatch(r"[A-Za-z0-9_.:+-]*", val):
                raise ValueError(f"Unsafe value in --extra-env: {tok!r}")
            out_tokens.append(f"{ku}={val}")
        else:
            # Continuation value for multi-value comma lists (e.g., LARECOMP_GPUPROF_AT=1500,1750)
            if not re.fullmatch(r"[A-Za-z0-9_.:+-]+", tok):
                raise ValueError(f"Malformed continuation token in --extra-env: {tok!r}")
            out_tokens.append(tok)
    return out_tokens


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
            "gpu_mem_mb": int(m.group(17)),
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


def _check_fused_weapon_icons(icons_tar: Path) -> tuple[int, int, int | None]:
    """Return (unique_weapon_icons, valid_unique_weapon_icons, weapon003_alpha) from icons.tar."""
    if not icons_tar.is_file():
        return 0, 0, None
    from PIL import Image
    import numpy as np
    by_name: dict[str, int] = {}
    with tarfile.open(icons_tar) as tf:
        for m in tf.getmembers():
            if not m.isfile():
                continue
            name = Path(m.name).name
            if not (name.startswith("Weapon_") and name.endswith(".png")):
                continue
            fobj = tf.extractfile(m)
            if fobj is None:
                continue
            im = np.array(Image.open(io.BytesIO(fobj.read())))
            nz = int((im[:, :, 3] > 0).sum()) if (im.ndim == 3 and im.shape[2] == 4) else 0
            # Deduplicate by basename taking min alpha across duplicate archive members so duplicates cannot inflate counts.
            if name in by_name:
                by_name[name] = min(by_name[name], nz)
            else:
                by_name[name] = nz
    total = len(by_name)
    valid = sum(1 for nz in by_name.values() if nz >= 1000)
    w003 = by_name.get("Weapon_003.png")
    return total, valid, w003


def _check_weapon003_alpha(icons_tar: Path) -> int | None:
    _, _, w003 = _check_fused_weapon_icons(icons_tar)
    return w003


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
    # Link character / glowing back-weapon zone (preserves upper sky y=0..72, road ROI, grass ROI)
    m[72:150, 115:185] = False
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
            ss_s: float | None = None
            if times:
                g_min = grp[0]
                t_start = times.get(g_min)
                if t_start is None:
                    # Find closest earlier timestamp
                    earlier = [times[k] for k in times if k <= g_min]
                    t_start = max(earlier) if earlier else 0.0
                if t_start > 1.2:
                    ss_s = max(0.0, t_start - 1.0)
            cmds = _build_ffmpeg_decode_cmds(mp4, width=width, height=height, ss_s=ss_s)
            if ss_s is not None and ss_s > 0.5:
                # If fast seek overshoots or misses a stamp, also allow full-pass CPU fallback.
                cmds.append(_build_ffmpeg_decode_cmds(mp4, width=width, height=height, ss_s=None)[-1])
            for cmd in cmds:
                if not g_want:
                    break
                proc = sp.Popen(cmd, stdout=sp.PIPE)
                assert proc.stdout is not None
                frames_read = 0
                stopped_early = False
                high_streak = 0
                attempt_want = set(g_want)
                attempt_out: dict[int, np.ndarray] = {}
                try:
                    while raw := proc.stdout.read(frame_bytes):
                        if len(raw) < frame_bytes:
                            break
                        frames_read += 1
                        im = np.frombuffer(raw, dtype=np.uint8).reshape(height, width, 3)
                        bits = im[y0:y1, xy].mean((0, 2))
                        if bits[0] < 195 or bits[-1] > 55:
                            continue
                        f = sum(1 << j for j, x in enumerate(bits[1:17]) if x > 127)
                        if f in attempt_want:
                            attempt_out[f] = im.copy()
                            attempt_want.discard(f)
                            high_streak = 0
                            if not attempt_want:
                                stopped_early = True
                                break
                        if f > g_max + 4:
                            high_streak += 1
                            if high_streak >= 3:
                                stopped_early = True
                                break
                        else:
                            high_streak = 0
                finally:
                    proc.stdout.close()
                    if stopped_early:
                        proc.terminate()
                    rc = proc.wait()
                if frames_read > 0 and (stopped_early or rc == 0):
                    out.update(attempt_out)
                    g_want.difference_update(attempt_out.keys())
                    if not g_want:
                        break
    return out


def _parse_game_log_fd(game_log: Path) -> dict:
    """Parse [fd] lines, replay origin/end, world/menu frames, post-warmup skips, and pressure/evictions."""
    origin = 0
    has_origin = False
    replay_end: int | None = None
    world_frames: set[int] = set()
    non_world_frames: set[int] = set()
    menu_3d_frames: set[int] = set()
    downward_cam_frames: set[int] = set()
    skip_by_frame: dict[int, tuple[int, int]] = {}
    pressure_events = 0
    eviction_count = 0
    evicted_pipelines = 0
    evicted_programs = 0

    if not game_log.is_file():
        return {
            "origin": 0,
            "has_origin": False,
            "replay_end": None,
            "world_frames": world_frames,
            "non_world_frames": non_world_frames,
            "menu_3d_frames": menu_3d_frames,
            "downward_cam_frames": downward_cam_frames,
            "skip_by_frame": skip_by_frame,
            "post_warmup_skip_frames": [],
            "pressure_events": 0,
            "eviction_count": 0,
            "evicted_pipelines": 0,
            "evicted_programs": 0,
        }

    orig_re = re.compile(r"replay started at frame (\d+)")
    end_re = re.compile(r"replay finished at frame (\d+)")
    fd_re = re.compile(r"\[fd\] f=(\d+) sub=(\d+) iss=(\d+)")
    near_re = re.compile(r"\[near\].* pos ([-.\d]+) ([-.\d]+) ([-.\d]+) at ([-.\d]+) ([-.\d]+) ([-.\d]+) fovy")
    cur_downward = False
    pressure_re = re.compile(r"\[vk\].*(?:memory/VMA pressure|pressure-trigger:|pressure (?:trigger|event|eviction))", re.I)
    legacy_reclaim_pipe_re = re.compile(r"\[vk\]\s+pressure reclaim:\s+destroyed=(\d+)\s+pipelines", re.I)
    legacy_reclaim_prog_re = re.compile(r"\[vk\]\s+pressure reclaim:\s+freed=(\d+)\s+programs", re.I)
    current_pipe_evict_re = re.compile(r"\[vk\]\s+pipe-evict:\s+(?:count=|destroyed=)?(\d+)", re.I)
    current_prog_evict_re = re.compile(r"\[vk\]\s+prog-evict:\s+(?:count=|freed=)?(\d+)", re.I)
    pipe_evict_re = re.compile(r"\[vk\]\s+pipelines:\s+(\d+)\s+unused ones destroyed", re.I)
    prog_evict_re = re.compile(r"\[vk\]\s+programs:\s+(\d+)\s+unused ones freed", re.I)
    # Track ONLY legacy `pressure reclaim:` lines using unbounded Counters so arbitrarily many interleaved
    # legacy reclaim + generic summary pairs deduplicate accurately, while current v90e+ `pipe-evict:`/`prog-evict:`
    # lines never touch pending maps.
    pending_reclaim_pipes: collections.Counter[int] = collections.Counter()
    pending_reclaim_progs: collections.Counter[int] = collections.Counter()

    with game_log.open(errors="replace") as fp:
        for line in fp:
            if not has_origin:
                mo = orig_re.search(line)
                if mo:
                    origin = int(mo.group(1))
                    has_origin = True
            if replay_end is None:
                me = end_re.search(line)
                if me:
                    replay_end = int(me.group(1))
            if pressure_re.search(line):
                pressure_events += 1
            mcp = current_pipe_evict_re.search(line)
            if mcp:
                n_pipe = int(mcp.group(1))
                if n_pipe > 0:
                    eviction_count += 1
                    evicted_pipelines += n_pipe
                continue
            mcg = current_prog_evict_re.search(line)
            if mcg:
                n_prog = int(mcg.group(1))
                if n_prog > 0:
                    eviction_count += 1
                    evicted_programs += n_prog
                continue
            mrp = legacy_reclaim_pipe_re.search(line)
            if mrp:
                n_pipe = int(mrp.group(1))
                if n_pipe > 0:
                    eviction_count += 1
                    evicted_pipelines += n_pipe
                    pending_reclaim_pipes[n_pipe] += 1
                continue
            mrg = legacy_reclaim_prog_re.search(line)
            if mrg:
                n_prog = int(mrg.group(1))
                if n_prog > 0:
                    eviction_count += 1
                    evicted_programs += n_prog
                    pending_reclaim_progs[n_prog] += 1
                continue
            mp = pipe_evict_re.search(line)
            if mp:
                n_pipe = int(mp.group(1))
                if pending_reclaim_pipes[n_pipe] > 0:
                    pending_reclaim_pipes[n_pipe] -= 1
                elif n_pipe > 0:
                    eviction_count += 1
                    evicted_pipelines += n_pipe
                continue
            mpr = prog_evict_re.search(line)
            if mpr:
                n_prog = int(mpr.group(1))
                if pending_reclaim_progs[n_prog] > 0:
                    pending_reclaim_progs[n_prog] -= 1
                elif n_prog > 0:
                    eviction_count += 1
                    evicted_programs += n_prog
                continue
            mn = near_re.search(line)
            if mn:
                px, py, pz, ax, ay, az = (float(g) for g in mn.groups())
                if not (px == 0.0 and py == 0.0 and ax == 0.0 and ay == 0.0):
                    dx, dy, dz = ax - px, ay - py, az - pz
                    dist = math.sqrt(dx * dx + dy * dy + dz * dz)
                    if dist > 0.1:
                        cur_downward = (dy / dist) < -0.35
                continue
            mf = fd_re.search(line)
            if mf:
                f = int(mf.group(1))
                sub = int(mf.group(2))
                iss = int(mf.group(3))
                if cur_downward:
                    downward_cam_frames.add(f)
                if "898x984" in line:
                    menu_3d_frames.add(f)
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
        if f >= warmup_cutoff and (replay_end is None or f <= replay_end) and sub > iss
    ]
    return {
        "origin": origin,
        "has_origin": has_origin,
        "replay_end": replay_end,
        "world_frames": world_frames,
        "non_world_frames": non_world_frames,
        "menu_3d_frames": menu_3d_frames,
        "downward_cam_frames": downward_cam_frames,
        "skip_by_frame": skip_by_frame,
        "post_warmup_skip_frames": post_warmup_skips,
        "pressure_events": pressure_events,
        "eviction_count": eviction_count,
        "evicted_pipelines": evicted_pipelines,
        "evicted_programs": evicted_programs,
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


def _score_roi_crops(crops: dict[int, "np.ndarray"], valid: set[int], *, darker_only: bool) -> tuple[list[list[int]], int]:
    """Return (top_pulse_list, observed_target_frames) for a pose-matched ROI target window."""
    import numpy as np
    scores: list[tuple[int, int, int]] = []
    observed_frames: set[int] = set()
    for f in sorted(valid):
        for n in (1, 2, 3):
            if not all((k in crops) for k in range(f - 1, f + n + 1)):
                continue
            observed_frames.add(f)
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
    return selected, len(observed_frames)


def _probe_video_info(mp4: Path) -> tuple[int, int, float]:
    """Return (width, height, duration_s) for an MP4 via ffprobe."""
    w, h, dur, _ = _probe_video_meta(mp4)
    return w, h, dur


def _probe_video_meta(mp4: Path) -> tuple[int, int, float, int]:
    """Return (width, height, duration_s, expected_frames) for an MP4 via ffprobe."""
    try:
        out = sp.check_output(
            [
                "ffprobe", "-v", "error", "-select_streams", "v:0",
                "-show_entries", "stream=width,height,nb_frames,avg_frame_rate:format=duration",
                "-of", "json", str(mp4),
            ],
            text=True,
        )
        data = json.loads(out)
        streams = data.get("streams") or []
        s0 = streams[0] if streams else {}
        w = int(s0.get("width") or 1920)
        h = int(s0.get("height") or 864)
        dur = float((data.get("format") or {}).get("duration") or 0.0)
        exp_frames = 0
        raw_nb = s0.get("nb_frames")
        if raw_nb is not None and str(raw_nb).isdigit():
            exp_frames = int(raw_nb)
        if exp_frames <= 0 and dur > 0.0:
            afr = str(s0.get("avg_frame_rate") or "")
            if "/" in afr:
                num_s, den_s = afr.split("/", 1)
                try:
                    num, den = float(num_s), float(den_s)
                    if num > 0 and den > 0:
                        exp_frames = int(round(dur * (num / den)))
                except ValueError:
                    pass
        return w, h, dur, exp_frames
    except Exception:
        return 1920, 864, 0.0, 0


def _extract_native_stamped_frames(
    mp4: Path,
    target_frames: set[int],
    *,
    width: int,
    height: int,
    seek_hint_s: float | None = None,
    crop_box: tuple[int, int, int, int] | None = None,
) -> dict[int, "np.ndarray"]:
    """Extract target stamped frames (or ROI crops) at native resolution with fast seek + complete fallback."""
    import numpy as np
    if not target_frames:
        return {}
    scale = height / 216.0
    xy = (2.6 * scale + (np.arange(18) + 0.5) * 32.0 * height / 1256.0).astype(int)
    fy0 = max(0, int(round(2 * scale)))
    fy1 = max(fy0 + 1, int(round(4 * scale)))
    frame_bytes = width * height * 3
    f_min = min(target_frames)
    f_max = max(target_frames)

    def _run_pass(ss_s: float, remaining: set[int]) -> tuple[dict[int, "np.ndarray"], int | None]:
        merged: dict[int, np.ndarray] = {}
        first_seen_f: int | None = None
        want_now = set(remaining)
        for cmd in _build_ffmpeg_decode_cmds(mp4, ss_s=ss_s):
            if not want_now:
                break
            proc = sp.Popen(cmd, stdout=sp.PIPE)
            assert proc.stdout is not None
            frames_read = 0
            stopped_early = False
            high_streak = 0
            overshoot_streak = 0
            attempt_got: dict[int, np.ndarray] = {}
            attempt_first_f: int | None = None
            try:
                while raw := proc.stdout.read(frame_bytes):
                    if len(raw) < frame_bytes:
                        break
                    frames_read += 1
                    im = np.frombuffer(raw, dtype=np.uint8).reshape(height, width, 3)
                    bits = im[fy0:fy1, xy].mean((0, 2))
                    if bits[0] < 195 or bits[-1] > 55:
                        continue
                    f = sum(1 << j for j, x in enumerate(bits[1:17]) if x > 127)
                    if attempt_first_f is None:
                        attempt_first_f = f
                    if ss_s > 0.5 and not attempt_got and f > f_min:
                        overshoot_streak += 1
                        if overshoot_streak >= 3:
                            stopped_early = True
                            break
                    else:
                        overshoot_streak = 0
                    if f in want_now:
                        if crop_box is not None:
                            cx0, cy0, cx1, cy1 = crop_box
                            attempt_got[f] = im[cy0:cy1, cx0:cx1].copy()
                        else:
                            attempt_got[f] = im.copy()
                        high_streak = 0
                        if len(attempt_got) == len(want_now):
                            stopped_early = True
                            break
                    if f > f_max + 4:
                        high_streak += 1
                        if high_streak >= 3:
                            stopped_early = True
                            break
                    else:
                        high_streak = 0
            finally:
                proc.stdout.close()
                if stopped_early:
                    proc.terminate()
                rc = proc.wait()
            if frames_read > 0 and (stopped_early or rc == 0):
                if first_seen_f is None:
                    first_seen_f = attempt_first_f
                merged.update(attempt_got)
                want_now.difference_update(attempt_got.keys())
                if not want_now:
                    break
        return merged, first_seen_f

    ss_try = max(0.0, seek_hint_s - 2.5) if (seek_hint_s is not None and seek_hint_s > 2.5) else 0.0
    out, first_f = _run_pass(ss_try, target_frames)
    missing = target_frames - out.keys()
    if ss_try > 0.5 and (first_f is None or first_f > f_min or missing):
        extra, _ = _run_pass(0.0, missing or target_frames)
        out.update(extra)
    return out


def _mask_navy_overlay_bands(sample_im: "np.ndarray", roi_mask: "np.ndarray", vid_h: int) -> None:
    """Mask ONLY individual contiguous dark-navy HUD/FPS overlay pill rectangles (preserving adjacent model px)."""
    import numpy as np
    roi_h, roi_w = roi_mask.shape
    pill = (
        (sample_im[:, :, 0] < 38)
        & (sample_im[:, :, 1] < 48)
        & (sample_im[:, :, 2] > sample_im[:, :, 0] + 5)
        & (sample_im[:, :, 2] < 95)
    )
    pill_rows = np.where(pill.mean(axis=1) > 0.35)[0]
    if len(pill_rows) < 12:
        return
    # Split into contiguous vertical runs (gap <= 2 rows) and mask ONLY the pill's horizontal span.
    max_band_h = max(24, int(round(0.14 * vid_h)))
    min_pill_w = min(roi_w, max(32, int(round(0.25 * roi_w))))
    splits = np.where(np.diff(pill_rows) > 2)[0] + 1
    for run in np.split(pill_rows, splits):
        r0, r1 = int(run[0]), int(run[-1])
        run_h = r1 - r0 + 1
        if not (12 <= run_h <= max_band_h):
            continue
        col_hits = np.where(pill[r0:r1 + 1, :].mean(axis=0) > 0.45)[0]
        if len(col_hits) < min_pill_w:
            continue
        c_splits = np.where(np.diff(col_hits) > 8)[0] + 1
        py0 = max(0, r0 - 4)
        py1 = min(roi_h, r1 + 5)
        for crun in np.split(col_hits, c_splits):
            c0, c1 = int(crun[0]), int(crun[-1])
            if (c1 - c0 + 1) >= min_pill_w:
                px0 = max(0, c0 - 4)
                px1 = min(roi_w, c1 + 5)
                roi_mask[py0:py1, px0:px1] = False


# Adjacent 3x3 index pairs for linear sub-pixel edge-blend distance (24 pairs per endpoint frame).
_ADJ3X3_PAIRS: tuple[tuple[int, int], ...] = (
    # Center (idx 4) to all 8 neighbors
    (4, 0), (4, 1), (4, 2), (4, 3), (4, 5), (4, 6), (4, 7), (4, 8),
    # Pairs straddling center
    (1, 7), (3, 5), (0, 8), (2, 6),
    # Remaining horizontal & vertical adjacent pairs in 3x3
    (0, 1), (1, 2), (6, 7), (7, 8),
    (0, 3), (3, 6), (2, 5), (5, 8),
    (1, 3), (1, 5), (3, 7), (5, 7),
)


# All 16 contiguous 2x2 texel quads in a 5x5 neighborhood (row-major indices 0..24) for full bilinear shift rejection
# up to [-2.0, +2.0] px in X and Y (e.g. (0.5, 0.5) and (1.5, 1.5)).
_QUAD5X5_CORNERS: tuple[tuple[int, int, int, int], ...] = tuple(
    (r * 5 + c, r * 5 + c + 1, (r + 1) * 5 + c, (r + 1) * 5 + c + 1)
    for r in range(4)
    for c in range(4)
)


def _detect_menu_link_speckles_triplet(
    A: "np.ndarray",
    B: "np.ndarray",
    C: "np.ndarray",
    roi_mask: "np.ndarray",
) -> tuple[bool, "np.ndarray"]:
    """Detect transient 1-frame chromatic rainbow speckles via joint 3D RGB 5x5 + 3x3 edge-segment + full 5x5 2x2 bilinear quads.

    Returns (is_static_and_valid, hit_mask). Rejects pure luminance shifts, coherent multi-pixel brightening patches,
    2-texel sub-pixel edge blends, and 4-texel bilinear shifts up to +/-2px while catching both bright and dark
    isolated out-of-gamut chromatic impulses.
    """
    import numpy as np
    if not np.any(roi_mask):
        return False, np.zeros(roi_mask.shape, dtype=bool)
    max_ac = np.abs(C - A).max(axis=2)
    if float(max_ac[roi_mask].mean()) > 6.0:
        return False, np.zeros(roi_mask.shape, dtype=bool)

    d_ba_s = B - A
    d_bc_s = B - C
    max_ba = np.abs(d_ba_s).max(axis=2)
    max_bc = np.abs(d_bc_s).max(axis=2)
    spread_ba = d_ba_s.max(axis=2) - d_ba_s.min(axis=2)
    spread_bc = d_bc_s.max(axis=2) - d_bc_s.min(axis=2)
    min_side = np.minimum(max_ba, max_bc)
    reverts = max_ac <= ((min_side * 3) // 5)

    # Criterion 1: max_c |B[t] - 0.5*(B[t-1]+B[t+1])| >= 35 AND (signed chroma spread >= 22.5
    # OR bright/dark chromatic impulse >= 40 where either B or endpoints are chromatic, catching both
    # [170,0,170]->[250,80,250] and dark-magenta excursions while excluding pure gray luminance shifts).
    d_mid2_s = (B << 1) - (A + C)
    max_mid2 = np.abs(d_mid2_s).max(axis=2)
    spread_mid2 = d_mid2_s.max(axis=2) - d_mid2_s.min(axis=2)
    b_chroma = B.max(axis=2) - B.min(axis=2)
    a_chroma = A.max(axis=2) - A.min(axis=2)
    c_chroma = C.max(axis=2) - C.min(axis=2)
    end_chroma = np.maximum(a_chroma, c_chroma)
    any_chroma = np.maximum(b_chroma, end_chroma)
    chroma_imp = (max_mid2 >= 80) & ((any_chroma >= 30) | (np.abs(b_chroma - end_chroma) >= 30))
    c1 = (max_mid2 >= 70) & ((spread_mid2 >= 45) | chroma_imp) & (min_side >= 30) & reverts

    # Criterion 2: frame-pair max_c|d| >= 45 & signed chromatic spread >= 30 that revert on t+1
    c2 = (
        (max_ba >= 45) & (spread_ba >= 30)
        & (max_bc >= 45) & (spread_bc >= 30)
        & reverts
    )

    cand = (c1 | c2) & roi_mask
    ys, xs = np.where(cand)
    hit = np.zeros(roi_mask.shape, dtype=bool)
    if len(ys) == 0:
        return True, hit

    # Process candidates in bounded chunks (<=2048 px) to keep peak temporary memory bounded.
    a_pad = np.pad(A, ((2, 2), (2, 2), (0, 0)), mode="edge")
    b_pad = np.pad(B, ((2, 2), (2, 2), (0, 0)), mode="edge")
    c_pad = np.pad(C, ((2, 2), (2, 2), (0, 0)), mode="edge")
    dba_pad = np.pad(d_ba_s, ((2, 2), (2, 2), (0, 0)), mode="constant", constant_values=0)
    dy5, dx5 = np.meshgrid(np.arange(5), np.arange(5), indexing="ij")
    dy5_f = dy5.ravel()[None, :]
    dx5_f = dx5.ravel()[None, :]
    dy3, dx3 = np.meshgrid(np.arange(1, 4), np.arange(1, 4), indexing="ij")
    dy3_f = dy3.ravel()[None, :]
    dx3_f = dx3.ravel()[None, :]
    seg_i1 = np.array([p[0] for p in _ADJ3X3_PAIRS], dtype=np.int32)
    seg_i2 = np.array([p[1] for p in _ADJ3X3_PAIRS], dtype=np.int32)
    q5_idx = np.array(_QUAD5X5_CORNERS, dtype=np.int32)  # (16, 4)
    grid_vals = np.array([0.0, 0.25, 0.5, 0.75, 1.0], dtype=np.float32)
    gu, gv = np.meshgrid(grid_vals, grid_vals, indexing="ij")
    gu_f = gu.ravel()  # (25,)
    gv_f = gv.ravel()  # (25,)
    grid_w = np.stack(
        [(1.0 - gu_f) * (1.0 - gv_f), gu_f * (1.0 - gv_f), (1.0 - gu_f) * gv_f, gu_f * gv_f],
        axis=1,
    )  # (25, 4)

    chunk_sz = 2048
    for s0 in range(0, len(ys), chunk_sz):
        cy = ys[s0:s0 + chunk_sz]
        cx = xs[s0:s0 + chunk_sz]
        b_vec = B[cy, cx]  # (K, 3) int16
        iy5 = cy[:, None] + dy5_f
        ix5 = cx[:, None] + dx5_f

        # 0. Reject spatially coherent local brightening/darkening/exposure patches in 5x5:
        #    (a) uniform additive shift: >=9/25 neighbors match center 3D delta within <=15/ch;
        #    (b) coherent scalar multiplicative exposure scaling B ~= clip(k * A, 0, 255): center pixel
        #        itself fits scalar gain k (residual <= 20/ch, |k - 1| >= 0.15) AND >=9/25 changing neighbors
        #        match that same scalar gain k within <= 18/ch.
        #    Chromatic rainbow impulses (e.g. magenta on +12 brightened gray) have huge scalar residual and
        #    mismatching delta vector so they are NEVER suppressed; 20x20 2x/0.5x textured exposure -> 0/400 FP.
        d_center = d_ba_s[cy, cx]  # (K, 3) int16
        d_nb5 = dba_pad[iy5, ix5]  # (K, 25, 3) int16
        n5_a_all = a_pad[iy5, ix5]  # (K, 25, 3) int16
        n5_b_all = b_pad[iy5, ix5]  # (K, 25, 3) int16
        n5_af = n5_a_all.astype(np.float32)
        n5_bf = n5_b_all.astype(np.float32)
        a_cf = A[cy, cx].astype(np.float32)  # (K, 3)
        b_cf = b_vec.astype(np.float32)      # (K, 3)
        # Uniform additive shift (accounting for [0, 255] clipping!)
        add_pred = np.clip(n5_af + d_center[:, None, :].astype(np.float32), 0.0, 255.0)
        same_delta_cnt = (
            (np.abs(d_nb5 - d_center[:, None, :]).max(axis=2) <= 15)
            | ((np.abs(n5_bf - add_pred).max(axis=2) <= 15.0) & (np.abs(d_nb5).max(axis=2) >= 15))
        ).sum(axis=1)

        unclipped_c = (b_cf < 252.0) & (a_cf > 5.0)
        has_unclipped_c = unclipped_c.any(axis=1)
        w_a = np.where(has_unclipped_c[:, None], np.where(unclipped_c, a_cf, 0.0), a_cf)
        w_b = np.where(has_unclipped_c[:, None], np.where(unclipped_c, b_cf, 0.0), b_cf)
        denom_c = np.sum(w_a * w_a, axis=1)
        k_c = np.where(denom_c > 1.0, np.sum(w_a * w_b, axis=1) / np.maximum(denom_c, 1.0), 1.0)
        # Refine scalar gain from unclipped changing neighbors in 5x5 when center channels clip to white.
        mag_nb5 = np.abs(d_nb5).max(axis=2)  # (K, 25)
        uncl_nb = (n5_bf < 252.0) & (n5_af > 5.0) & (mag_nb5[:, :, None] >= 10)
        nb_wa = np.where(uncl_nb, n5_af, 0.0)
        nb_wb = np.where(uncl_nb, n5_bf, 0.0)
        denom_nb = np.sum(nb_wa * nb_wa, axis=(1, 2))
        k_nb = np.where(denom_nb > 1.0, np.sum(nb_wa * nb_wb, axis=(1, 2)) / np.maximum(denom_nb, 1.0), k_c)
        k_eff = np.clip(np.where(has_unclipped_c, k_c, np.maximum(k_c, k_nb)), 0.1, 8.0)

        center_exp_res = np.abs(b_cf - np.clip(k_eff[:, None] * a_cf, 0.0, 255.0)).max(axis=1)
        pred_nb5 = np.clip(k_eff[:, None, None] * n5_af, 0.0, 255.0)
        nb_exp_err = np.abs(n5_bf - pred_nb5).max(axis=2)
        same_exp_cnt = ((nb_exp_err <= 18.0) & (mag_nb5 >= 10)).sum(axis=1)
        # Also suppress fully saturated bright-white 20x20 exposure blowouts (center & >=9/25 neighbors clipped >=252).
        all_white_nb = ((n5_bf >= 252.0).all(axis=2) & (mag_nb5 >= 10)).sum(axis=1)
        is_white_blowout = (b_cf >= 252.0).all(axis=1) & (all_white_nb >= 9)
        is_coherent_exp = ((center_exp_res <= 20.0) & (np.abs(k_eff - 1.0) >= 0.15) & (same_exp_cnt >= 9)) | is_white_blowout
        keep0 = (same_delta_cnt < 9) & (~is_coherent_exp)
        if not np.any(keep0):
            continue
        cy = cy[keep0]
        cx = cx[keep0]
        b_vec = b_vec[keep0]
        iy5 = iy5[keep0]
        ix5 = ix5[keep0]

        # 1. Exact joint 3D RGB L_inf distance to all 50 real pixels in 5x5(A) U 5x5(C)
        n5_a = n5_a_all[keep0]  # (K0, 25, 3)
        n5_c = c_pad[iy5, ix5]  # (K0, 25, 3)
        neigh5 = np.concatenate([n5_a, n5_c], axis=1)  # (K0, 50, 3)
        dist5 = np.abs(b_vec[:, None, :] - neigh5).max(axis=2).min(axis=1)  # (K0,)
        keep = dist5 >= 26
        if not np.any(keep):
            continue

        # 2. Exact 3D RGB line-segment distance to adjacent 3x3 edge pairs in A & C (rejects 0.5px edge blends)
        ky = cy[keep]
        kx = cx[keep]
        bf = b_vec[keep].astype(np.float32)[:, None, :]  # (M, 1, 3)
        iy3 = ky[:, None] + dy3_f
        ix3 = kx[:, None] + dx3_f
        n3_a = a_pad[iy3, ix3].astype(np.float32)  # (M, 9, 3)
        n3_c = c_pad[iy3, ix3].astype(np.float32)  # (M, 9, 3)
        p1 = np.concatenate([n3_a[:, seg_i1, :], n3_c[:, seg_i1, :]], axis=1)  # (M, 48, 3)
        p2 = np.concatenate([n3_a[:, seg_i2, :], n3_c[:, seg_i2, :]], axis=1)  # (M, 48, 3)
        v = p2 - p1
        vv = np.sum(v * v, axis=2)  # (M, 48)
        t = np.where(vv > 1e-6, np.sum((bf - p1) * v, axis=2) / np.maximum(vv, 1e-6), 0.0)
        t = np.clip(t, 0.0, 1.0)[:, :, None]
        proj = p1 + t * v
        seg_dist = np.abs(bf - proj).max(axis=2).min(axis=1)  # (M,)
        keep2 = seg_dist >= 26.0
        if not np.any(keep2):
            continue

        # 3. Exact 3D RGB distance to ALL 32 contiguous 2x2 bilinear quads across 5x5(A) U 5x5(C)
        #    (rejects legitimate 4-texel bilinear translations up to +/-2px such as (0.5,0.5) and (1.5,1.5)).
        ky2 = ky[keep2]
        kx2 = kx[keep2]
        bf2 = bf[keep2]  # (P, 1, 3)
        n5_a_k = n5_a[keep][keep2].astype(np.float32)  # (P, 25, 3)
        n5_c_k = n5_c[keep][keep2].astype(np.float32)  # (P, 25, 3)
        q_a = n5_a_k[:, q5_idx, :]  # (P, 16, 4, 3)
        q_c = n5_c_k[:, q5_idx, :]  # (P, 16, 4, 3)
        quads = np.concatenate([q_a, q_c], axis=1)  # (P, 32, 4, 3)
        # Coarse 5x5 grid evaluation on (u,v) in {0, 0.25, 0.5, 0.75, 1.0}^2
        grid_pts = np.einsum("gc,mqcd->mqgd", grid_w, quads)  # (P, 32, 25, 3)
        grid_d = np.abs(bf2[:, :, None, :] - grid_pts).max(axis=3)  # (P, 32, 25)
        best_g = np.argmin(grid_d, axis=2)  # (P, 32)
        min_grid_d = np.take_along_axis(grid_d, best_g[:, :, None], axis=2)[:, :, 0]  # (P, 32)
        u = gu_f[best_g][:, :, None]  # (P, 32, 1)
        v_par = gv_f[best_g][:, :, None]  # (P, 32, 1)
        q00, q01, q10, q11 = quads[:, :, 0, :], quads[:, :, 1, :], quads[:, :, 2, :], quads[:, :, 3, :]
        # 4 iterations of exact alternating linear projection onto bilinear rulings
        for _ in range(4):
            a_u = (1.0 - u) * q00 + u * q01
            b_u = (1.0 - u) * q10 + u * q11
            dv = b_u - a_u
            dv2 = np.sum(dv * dv, axis=2, keepdims=True)
            v_par = np.where(dv2 > 1e-6, np.sum((bf2 - a_u) * dv, axis=2, keepdims=True) / np.maximum(dv2, 1e-6), v_par)
            v_par = np.clip(v_par, 0.0, 1.0)

            c_v = (1.0 - v_par) * q00 + v_par * q10
            d_v = (1.0 - v_par) * q01 + v_par * q11
            du = d_v - c_v
            du2 = np.sum(du * du, axis=2, keepdims=True)
            u = np.where(du2 > 1e-6, np.sum((bf2 - c_v) * du, axis=2, keepdims=True) / np.maximum(du2, 1e-6), u)
            u = np.clip(u, 0.0, 1.0)

        p_uv = (1.0 - v_par) * ((1.0 - u) * q00 + u * q01) + v_par * ((1.0 - u) * q10 + u * q11)
        ref_d = np.abs(bf2 - p_uv).max(axis=2)  # (P, 32)
        quad_dist = np.minimum(min_grid_d, ref_d).min(axis=1)  # (P,)
        final_hit = quad_dist >= 26.0
        if np.any(final_hit):
            hit[ky2[final_hit], kx2[final_hit]] = True

    return True, hit


def audit_menu_link_shimmer(
    run_dir: Path | str,
    *,
    parts: list[Path] | None = None,
    fd_info: dict | None = None,
    frame_to_part: dict[int, Path] | None = None,
    frame_time_hints: dict[int, float] | None = None,
    screenshot_dir: Path | str | None = None,
    expect_menu: bool = False,
    dynamic_menu_windows: bool = False,
) -> dict:
    """Detect transient 1-frame chromatic rainbow speckles on Link's 3D Weapon Menu model."""
    with _video_gpu_lock():
        return _audit_menu_link_shimmer_locked(
            run_dir,
            parts=parts,
            fd_info=fd_info,
            frame_to_part=frame_to_part,
            frame_time_hints=frame_time_hints,
            screenshot_dir=screenshot_dir,
            expect_menu=expect_menu,
            dynamic_menu_windows=dynamic_menu_windows,
        )


def _audit_menu_link_shimmer_locked(
    run_dir: Path | str,
    *,
    parts: list[Path] | None = None,
    fd_info: dict | None = None,
    frame_to_part: dict[int, Path] | None = None,
    frame_time_hints: dict[int, float] | None = None,
    screenshot_dir: Path | str | None = None,
    expect_menu: bool = False,
    dynamic_menu_windows: bool = False,
) -> dict:
    import numpy as np
    from PIL import Image, ImageDraw

    run_path = Path(run_dir)
    if parts is None:
        parts = _discover_video_parts(run_path)
    if fd_info is None:
        fd_info = _parse_game_log_fd(run_path / "game.log")

    def _result(
        status: str,
        checked: int = 0,
        px_max: int = 0,
        top: list[dict] | None = None,
        loupe: str | None = None,
        decoder_used: str = "none",
        seek_mode: str = "none",
    ) -> dict:
        return {
            "menu_link_status": status,
            "menu_link_checked_frames": checked,
            "menu_link_rainbow_px_max": px_max,
            "menu_link_rainbow_top": top or [],
            "menu_link_loupe": loupe,
            "menu_link_decoder": decoder_used,
            "menu_link_seek_mode": seek_mode,
        }

    menu_3d_frames: set[int] = fd_info.get("menu_3d_frames", set())
    has_fd_log = bool(fd_info.get("world_frames") or fd_info.get("non_world_frames") or menu_3d_frames)
    origin: int = int(fd_info.get("origin", 0))

    # Weapon-menu static windows in visual-tower (f=2085..2140 and f=2220..2260)
    base_windows = [(2085, 2140), (2220, 2260)]
    if has_fd_log:
        if not menu_3d_frames:
            return _result("unobserved_fail" if expect_menu else "not_applicable")
        windows = base_windows
        if origin > 0 and origin != 1549:
            delta = origin - 1549
            shifted = [(lo + delta, hi + delta) for lo, hi in base_windows]
            if any(any(f in menu_3d_frames for f in range(lo, hi + 1)) for lo, hi in shifted):
                windows = shifted
        expected_menu_frames = [
            f
            for lo, hi in windows
            for f in range(lo, hi + 1)
            if (f - 1) in menu_3d_frames and f in menu_3d_frames and (f + 1) in menu_3d_frames
        ]
        if dynamic_menu_windows and menu_3d_frames:
            # User-journey mode: automatically inspect every contiguous 3D Weapon Menu run (>=5 frames)
            # anywhere in the replay, trimming open/close fade transition edges.
            sorted_m = sorted(menu_3d_frames)
            runs: list[tuple[int, int]] = []
            r_lo = r_hi = sorted_m[0]
            for mf in sorted_m[1:]:
                if mf <= r_hi + 1:
                    r_hi = mf
                else:
                    runs.append((r_lo, r_hi))
                    r_lo = r_hi = mf
            runs.append((r_lo, r_hi))
            dyn_frames: list[int] = []
            for r_lo, r_hi in runs:
                r_len = r_hi - r_lo + 1
                if r_len < 5:
                    continue
                trim = 4 if r_len >= 15 else 1
                for f in range(r_lo + trim, r_hi - trim + 1):
                    if (f - 1) in menu_3d_frames and f in menu_3d_frames and (f + 1) in menu_3d_frames:
                        dyn_frames.append(f)
            if dyn_frames:
                expected_menu_frames = dyn_frames
        if not expected_menu_frames:
            return _result("unobserved_fail" if expect_menu else "not_applicable")
        if not parts:
            return _result("unobserved_fail")
        # Never drop expected menu centers just because an earlier low-res map missed a stamp!
        eval_frames = list(expected_menu_frames)
    else:
        if not parts:
            return _result("unobserved_fail" if expect_menu else "not_applicable")
        eval_frames = [
            f
            for lo, hi in base_windows
            for f in range(lo, hi + 1)
        ]

    need_frames = {k for f in eval_frames for k in (f - 1, f, f + 1)}
    all_mapped = bool(frame_to_part) and all(f in frame_to_part for f in need_frames)
    mapped_plan: list[tuple[Path, set[int]]] = []
    if all_mapped and frame_to_part is not None:
        by_part: dict[Path, set[int]] = {}
        for f in need_frames:
            mp4 = frame_to_part[f]
            by_part.setdefault(mp4, set()).add(f)
        mapped_plan = sorted(by_part.items(), key=lambda kv: min(kv[1]))
    raw_part_plan: list[tuple[Path, set[int]]] = [(mp4, set(need_frames)) for mp4 in parts]

    # Stream ONLY Link's right-side 3D preview ROI crops through ONE shared 3-frame deque across consecutive parts
    # so boundary triplets straddling a part split are NEVER lost.
    # If low-res map missed ANY expected menu stamp OR GPU/seek decode drops/fails ANY stamp inside the menu window,
    # discard partial state completely and re-decode the ENTIRE menu window cleanly on CPU (no seek) across raw parts.
    eval_set = set(eval_frames)
    require_min_30 = bool(expect_menu or (menu_3d_frames and not dynamic_menu_windows))

    def _run_menu_scan(*, force_cpu: bool, allow_seek: bool, use_part_map: bool) -> dict:
        part_plan = mapped_plan if (use_part_map and mapped_plan) else raw_part_plan
        pending_eval = set(eval_frames)
        vid_w, vid_h = 0, 0
        roi_box: tuple[int, int, int, int] | None = None
        roi_mask: np.ndarray | None = None
        roi_h, roi_w = 0, 0
        scored: list[tuple[int, int]] = []
        peak_px = -1
        peak_frame: int | None = None
        peak_hit_mask: np.ndarray | None = None
        peak_triplet: tuple[np.ndarray, np.ndarray, np.ndarray] | None = None
        mid_triplet: tuple[int, np.ndarray, np.ndarray, np.ndarray] | None = None
        checked = 0
        any_roi_seen = False
        mask_ok_all = True
        had_gap_or_error = False
        shared_ring: collections.deque[tuple[int, np.ndarray]] = collections.deque(maxlen=3)
        decoders_used: set[str] = set()
        seek_modes_used: set[str] = set()

        def _consume_roi_frame(f: int, crop: np.ndarray, part_vid_h: int) -> bool:
            nonlocal roi_mask, checked, peak_px, peak_frame, peak_hit_mask, peak_triplet, mid_triplet, any_roi_seen
            any_roi_seen = True
            if roi_mask is None:
                roi_mask = np.ones((crop.shape[0], crop.shape[1]), dtype=bool)
                # Rely strictly on horizontal-bounded dark-navy overlay pill detection (no blind full-width row mask).
                _mask_navy_overlay_bands(crop, roi_mask, part_vid_h)
                if int(roi_mask.sum()) < 5000:
                    return False
            if shared_ring and shared_ring[-1][0] == f:
                return True
            shared_ring.append((f, crop))
            if len(shared_ring) == 3:
                (f0, rA), (f1, rB), (f2, rC) = shared_ring[0], shared_ring[1], shared_ring[2]
                if f0 + 1 == f1 and f1 + 1 == f2 and f1 in pending_eval:
                    pending_eval.discard(f1)
                    is_static, hit = _detect_menu_link_speckles_triplet(
                        rA.astype(np.int16), rB.astype(np.int16), rC.astype(np.int16), roi_mask
                    )
                    if is_static:
                        checked += 1
                        cnt = int(hit.sum())
                        scored.append((cnt, f1))
                        if mid_triplet is None or checked == max(1, len(eval_set) // 2):
                            mid_triplet = (f1, rA.copy(), rB.copy(), rC.copy())
                        if cnt > peak_px:
                            peak_px = cnt
                            peak_frame = f1
                            peak_hit_mask = hit
                            peak_triplet = (rA.copy(), rB.copy(), rC.copy())
            return True

        for mp4, want in part_plan:
            if not pending_eval:
                break
            w, h, _ = _probe_video_info(mp4)
            vid_w, vid_h = w, h
            x0, x1 = int(round(0.62 * vid_w)), int(round(0.90 * vid_w))
            y0, y1 = int(round(0.06 * vid_h)), int(round(0.86 * vid_h))
            roi_box = (x0, y0, x1, y1)
            roi_h, roi_w = y1 - y0, x1 - x0
            tsv_times = _load_tsv_times(mp4)
            f_first = min(want)
            seek_hint: float | None = None
            if allow_seek:
                if tsv_times:
                    earlier = [tsv_times[k] for k in tsv_times if k <= f_first]
                    if earlier:
                        seek_hint = max(earlier)
                elif frame_time_hints:
                    earlier = [frame_time_hints[k] for k in frame_time_hints if k <= f_first]
                    if earlier:
                        seek_hint = max(earlier)
            ss_s = max(0.0, seek_hint - 2.5) if (allow_seek and seek_hint is not None and seek_hint > 2.5) else 0.0
            cmds = _build_ffmpeg_decode_cmds(mp4, ss_s=ss_s)
            cmd = cmds[-1] if force_cpu else cmds[0]
            dec_tag = "cuda_nvdec" if "cuda" in cmd else "cpu"
            seek_tag = "fast_seek" if ss_s > 0.5 else "no_seek"
            decoders_used.add(dec_tag)
            seek_modes_used.add(seek_tag)

            cx0, cy0, cx1, cy1 = roi_box
            scale = h / 216.0
            xy = (2.6 * scale + (np.arange(18) + 0.5) * 32.0 * h / 1256.0).astype(int)
            fy0 = max(0, int(round(2 * scale)))
            fy1 = max(fy0 + 1, int(round(4 * scale)))
            frame_bytes = w * h * 3
            need_part = {k for fe in pending_eval for k in (fe - 1, fe, fe + 1) if k in want}
            if not need_part:
                continue
            f_min = min(need_part)
            f_max = max(need_part)
            seen_part: set[int] = set()

            proc = sp.Popen(cmd, stdout=sp.PIPE)
            assert proc.stdout is not None
            stopped_early = False
            high_streak = 0
            overshoot_streak = 0
            matched_any = False
            last_f = -1
            try:
                while raw := proc.stdout.read(frame_bytes):
                    if len(raw) < frame_bytes:
                        break
                    im = np.frombuffer(raw, dtype=np.uint8).reshape(h, w, 3)
                    bits = im[fy0:fy1, xy].mean((0, 2))
                    if bits[0] < 195 or bits[-1] > 55:
                        if matched_any and last_f < f_max:
                            had_gap_or_error = True
                        continue
                    f = sum(1 << j for j, x in enumerate(bits[1:17]) if x > 127)
                    last_f = f
                    if ss_s > 0.5 and not matched_any and f > f_min:
                        overshoot_streak += 1
                        if overshoot_streak >= 3:
                            had_gap_or_error = True
                            stopped_early = True
                            break
                    else:
                        overshoot_streak = 0
                    if f in need_part:
                        matched_any = True
                        seen_part.add(f)
                        high_streak = 0
                        if not _consume_roi_frame(f, im[cy0:cy1, cx0:cx1].copy(), h):
                            mask_ok_all = False
                            had_gap_or_error = True
                            stopped_early = True
                            break
                        rem_part = {k for fe in pending_eval for k in (fe - 1, fe, fe + 1) if k in want}
                        if not rem_part:
                            stopped_early = True
                            break
                    if f > f_max + 4:
                        high_streak += 1
                        if high_streak >= 3:
                            stopped_early = True
                            break
                    else:
                        high_streak = 0
            finally:
                proc.stdout.close()
                if stopped_early:
                    proc.terminate()
                rc = proc.wait()
            if not stopped_early and rc != 0:
                had_gap_or_error = True
            if not mask_ok_all:
                break
            if use_part_map and (need_part - seen_part):
                had_gap_or_error = True

        return {
            "pending_eval": pending_eval,
            "vid_w": vid_w,
            "vid_h": vid_h,
            "roi_box": roi_box,
            "roi_mask": roi_mask,
            "roi_h": roi_h,
            "roi_w": roi_w,
            "scored": scored,
            "peak_px": peak_px,
            "peak_frame": peak_frame,
            "peak_hit_mask": peak_hit_mask,
            "peak_triplet": peak_triplet,
            "mid_triplet": mid_triplet,
            "checked": checked,
            "any_roi_seen": any_roi_seen,
            "mask_ok_all": mask_ok_all,
            "had_gap_or_error": had_gap_or_error,
            "decoders_used": decoders_used,
            "seek_modes_used": seek_modes_used,
        }

    scan = _run_menu_scan(force_cpu=False, allow_seek=all_mapped, use_part_map=all_mapped)
    used_gpu_or_seek_or_map = (
        ("cuda_nvdec" in scan["decoders_used"])
        or ("fast_seek" in scan["seek_modes_used"])
        or all_mapped
    )
    if used_gpu_or_seek_or_map and (
        scan["had_gap_or_error"]
        or bool(scan["pending_eval"])
        or not scan["mask_ok_all"]
        or scan["checked"] == 0
        or (require_min_30 and scan["checked"] < 30)
    ):
        scan = _run_menu_scan(force_cpu=True, allow_seek=False, use_part_map=False)

    vid_w, vid_h = scan["vid_w"], scan["vid_h"]
    roi_box = scan["roi_box"]
    roi_mask = scan["roi_mask"]
    roi_h, roi_w = scan["roi_h"], scan["roi_w"]
    scored = scan["scored"]
    peak_px = scan["peak_px"]
    peak_frame = scan["peak_frame"]
    peak_hit_mask = scan["peak_hit_mask"]
    peak_triplet = scan["peak_triplet"]
    mid_triplet = scan["mid_triplet"]
    checked = scan["checked"]
    any_roi_seen = scan["any_roi_seen"]
    dec_label = "+".join(sorted(scan["decoders_used"])) if scan["decoders_used"] else "none"
    seek_label = "+".join(sorted(scan["seek_modes_used"])) if scan["seek_modes_used"] else "none"

    if not scan["mask_ok_all"]:
        return _result("unobserved_fail", decoder_used=dec_label, seek_mode=seek_label)

    if not any_roi_seen or vid_w <= 0 or vid_h <= 0 or roi_box is None:
        return _result(
            "unobserved_fail" if (has_fd_log or require_min_30) else "not_applicable",
            decoder_used=dec_label,
            seek_mode=seek_label,
        )

    # Require ALL game.log-expected menu centers to be decoded AND statically scored (unscored or missing frames
    # must NEVER silently pass just because >=30 other centers survived). In dynamic user-journey windows where
    # Link may rotate/equip briefly, require all frames decoded and >=50% (at least 3) statically scored.
    dyn_unscored = dynamic_menu_windows and (bool(scan["pending_eval"]) or checked < max(3, math.ceil(len(eval_frames) * 0.50)))
    strict_unscored = (not dynamic_menu_windows) and (bool(scan["pending_eval"]) or checked < len(eval_frames))
    if checked == 0 or (require_min_30 and checked < 30) or (has_fd_log and (dyn_unscored or strict_unscored)):
        return _result(
            "unobserved_fail" if (has_fd_log or require_min_30) else "not_applicable",
            checked=checked,
            decoder_used=dec_label,
            seek_mode=seek_label,
        )

    scored.sort(key=lambda r: (-r[0], r[1]))
    top_list = [{"frame": f, "px": px} for px, f in scored[:5]]
    px_max = scored[0][0] if scored else 0

    # Save 4x nearest-neighbor loupe PNG into <screenshot_dir> or <run_dir>/audit_pngs
    loupe_dir = Path(screenshot_dir) if screenshot_dir is not None else (run_path / "audit_pngs")
    loupe_dir.mkdir(parents=True, exist_ok=True)
    loupe_path = loupe_dir / "menu_link_4x_loupe.png"

    if peak_frame is not None and px_max > 0 and peak_triplet is not None:
        f_vis = peak_frame
        vis_A, vis_B, vis_C = peak_triplet
    else:
        assert mid_triplet is not None
        f_vis, vis_A, vis_B, vis_C = mid_triplet

    crop_sz = 120
    if peak_hit_mask is not None and px_max > 0:
        ys, xs = np.where(peak_hit_mask)
        cy = int(np.median(ys))
        cx = int(np.median(xs))
    else:
        cy = int(roi_h * 0.56)
        cx = int(roi_w * 0.50)
    cy0 = max(0, min(roi_h - crop_sz, cy - crop_sz // 2))
    cx0 = max(0, min(roi_w - crop_sz, cx - crop_sz // 2))
    cy1 = min(roi_h, cy0 + crop_sz)
    cx1 = min(roi_w, cx0 + crop_sz)

    pA = vis_A[cy0:cy1, cx0:cx1]
    pB = vis_B[cy0:cy1, cx0:cx1]
    pC = vis_C[cy0:cy1, cx0:cx1]
    diff_vis = np.clip(
        np.abs(pB.astype(np.int16) * 2 - pA.astype(np.int16) - pC.astype(np.int16)) * 2,
        0,
        255,
    ).astype(np.uint8)
    if peak_hit_mask is not None and px_max > 0:
        sub_hit = peak_hit_mask[cy0:cy1, cx0:cx1]
        diff_vis[sub_hit] = np.maximum(diff_vis[sub_hit], np.array([255, 0, 255], dtype=np.uint8))

    zoom = 4
    pw, ph = (cx1 - cx0) * zoom, (cy1 - cy0) * zoom
    bar_h = 32
    panels = [
        (pA, f"f={f_vis - 1} (prev) 4x"),
        (pB, f"f={f_vis} (peak={px_max} px) 4x"),
        (pC, f"f={f_vis + 1} (next) 4x"),
        (diff_vis, f"chroma speckle diff*4 (roi+{cx0},{cy0})"),
    ]
    canvas = Image.new("RGB", (pw * len(panels), ph + bar_h), (20, 24, 30))
    draw = ImageDraw.Draw(canvas)
    for idx_p, (arr_p, label) in enumerate(panels):
        up = Image.fromarray(arr_p).resize((pw, ph), Image.Resampling.NEAREST)
        canvas.paste(up, (idx_p * pw, bar_h))
        if idx_p > 0:
            draw.line([(idx_p * pw, 0), (idx_p * pw, ph + bar_h)], fill=(90, 96, 110), width=2)
        tc = (255, 130, 130) if (idx_p == 1 and px_max > 5) else (240, 244, 248)
        draw.text((idx_p * pw + 10, 8), label, fill=tc)
    canvas.save(loupe_path)

    status = "fail" if px_max > 5 else "pass"
    return _result(
        status,
        checked=checked,
        px_max=px_max,
        top=top_list,
        loupe=str(loupe_path),
        decoder_used=dec_label,
        seek_mode=seek_label,
    )


def scan_full_video_pulses(
    run_dir: Path | str,
    screenshot_dir: Path | str | None = None,
    *,
    expect_menu: bool | None = None,
    require_tower_rois: bool = True,
    dynamic_menu_windows: bool = False,
) -> dict:
    """Full-video sky + world pulse scanner with HUD mask, [fd] world/skip/eviction audit, and ROI checks."""
    with _video_gpu_lock():
        return _scan_full_video_pulses_locked(
            run_dir,
            screenshot_dir=screenshot_dir,
            expect_menu_override=expect_menu,
            require_tower_rois=require_tower_rois,
            dynamic_menu_windows=dynamic_menu_windows,
        )


def _scan_full_video_pulses_locked(
    run_dir: Path | str,
    screenshot_dir: Path | str | None = None,
    *,
    expect_menu_override: bool | None = None,
    require_tower_rois: bool = True,
    dynamic_menu_windows: bool = False,
) -> dict:
    import numpy as np

    run_path = Path(run_dir)
    fd_info = _parse_game_log_fd(run_path / "game.log")
    origin: int = fd_info["origin"]
    replay_end: int | None = fd_info["replay_end"]
    world_frames: set[int] = fd_info["world_frames"]
    non_world_frames: set[int] = fd_info["non_world_frames"]
    skip_by_frame: dict[int, tuple[int, int]] = fd_info["skip_by_frame"]
    post_warmup_skips: list[dict] = fd_info["post_warmup_skip_frames"]
    pressure_events: int = fd_info.get("pressure_events", 0)
    eviction_count: int = fd_info["eviction_count"]
    evicted_pipelines: int = fd_info.get("evicted_pipelines", 0)
    evicted_programs: int = fd_info.get("evicted_programs", 0)
    severe_skips = [row for row in post_warmup_skips if row["skipped"] >= 25]

    parts = _discover_video_parts(run_path)
    valid_road, valid_grass = _compute_tower_roi_targets(run_path, origin)
    road_box = (58, 7, 212, 71)
    grass_box = (310, 38, 404, 92)
    road_need = {k for f in valid_road for k in range(f - 1, f + 4)}
    grass_need = {k for f in valid_grass for k in range(f - 1, f + 4)}

    xy = (2.6 + (np.arange(18) + 0.5) * 32.0 * 216.0 / 1256.0).astype(int)
    binned: dict[int, np.ndarray] = {}
    frame_to_part: dict[int, Path] = {}
    frame_time_hints: dict[int, float] = {}
    road_crops: dict[int, np.ndarray] = {}
    grass_crops: dict[int, np.ndarray] = {}
    frame_bytes = 480 * 216 * 3
    total_decoded_frames = 0
    total_stamped_frames = 0
    decode_errors: list[str] = []
    video_decoders_used: set[str] = set()
    all_logged_frames: set[int] = world_frames | non_world_frames | fd_info.get("menu_3d_frames", set())
    downward_cam_frames: set[int] = fd_info.get("downward_cam_frames", set())
    has_fd_log = bool(all_logged_frames)
    # Track distinct monotonic valid stamps GLOBALLY across parts so duplicate/out-of-order parts or forged
    # trailing duplicate stamps can neither pass the 90% floor nor overwrite already-captured pulse frames.
    global_seen_valid: set[int] = set()
    global_last_valid_f: int | None = None

    for idx_part, mp4 in enumerate(parts):
        _, _, part_dur, exp_frames = _probe_video_meta(mp4)
        if exp_frames <= 0:
            decode_errors.append(f"{mp4.name}:missing_video_metadata")
            continue
        min_part_frames = max(15, math.ceil(exp_frames * 0.90))
        part_ok = False
        last_rc = 0
        last_v_count = 0
        last_stamped = 0
        last_valid_stamps = 0
        for cmd in _build_ffmpeg_decode_cmds(mp4, width=480, height=216):
            attempt_vidx: list[tuple[int, int]] = []
            attempt_f2p: dict[int, Path] = {}
            attempt_road: dict[int, np.ndarray] = {}
            attempt_grass: dict[int, np.ndarray] = {}
            attempt_binned: dict[int, np.ndarray] = {}
            seen_valid_part: set[int] = set(global_seen_valid)
            last_valid_f: int | None = global_last_valid_f
            valid_part_stamps = 0
            v_count = 0
            proc = sp.Popen(cmd, stdout=sp.PIPE)
            assert proc.stdout is not None
            try:
                while raw := proc.stdout.read(frame_bytes):
                    if len(raw) < frame_bytes:
                        break
                    v_idx = v_count
                    v_count += 1
                    im = np.frombuffer(raw, dtype=np.uint8).reshape(216, 480, 3)
                    bits = im[2:4, xy].mean((0, 2))
                    if bits[0] < 195 or bits[-1] > 55:
                        continue
                    f = sum(1 << j for j, x in enumerate(bits[1:17]) if x > 127)
                    # Accept ONLY distinct, monotonically advancing stamps present in game.log [fd] into image maps.
                    is_valid_stamp = (
                        ((not has_fd_log) or (f in all_logged_frames))
                        and (f not in seen_valid_part)
                        and (last_valid_f is None or f > last_valid_f or (last_valid_f >= 65500 and f <= 35))
                    )
                    if not is_valid_stamp:
                        continue
                    seen_valid_part.add(f)
                    last_valid_f = f
                    valid_part_stamps += 1
                    attempt_f2p[f] = mp4
                    attempt_vidx.append((f, v_idx))
                    if f in road_need:
                        a, b, c, e = road_box
                        attempt_road[f] = im[b:e, a:c].astype(np.int16)
                    if f in grass_need:
                        a, b, c, e = grass_box
                        attempt_grass[f] = im[b:e, a:c].astype(np.int16)
                    # Keep ONLY genuine world frames when [fd] log exists (empty world_frames must NOT admit non-world frames!).
                    if f < origin:
                        continue
                    if replay_end is not None and f > replay_end:
                        continue
                    if has_fd_log and f not in world_frames:
                        continue
                    im16 = im.astype(np.uint16)
                    attempt_binned[f] = (
                        (im16[0::2, 0::2] + im16[0::2, 1::2] + im16[1::2, 0::2] + im16[1::2, 1::2]) >> 2
                    ).astype(np.uint8)
            finally:
                proc.stdout.close()
                rc = proc.wait()
            last_rc = rc
            last_v_count = v_count
            last_stamped = len(attempt_vidx)
            last_valid_stamps = valid_part_stamps
            min_part_stamped = math.ceil(v_count * 0.90) if v_count > 0 else 1
            if rc == 0 and v_count >= min_part_frames and valid_part_stamps >= min_part_stamped:
                part_ok = True
                video_decoders_used.add("cuda_nvdec" if "cuda" in cmd else "cpu")
                global_seen_valid = seen_valid_part
                global_last_valid_f = last_valid_f
                total_decoded_frames += v_count
                total_stamped_frames += last_stamped
                frame_to_part.update(attempt_f2p)
                road_crops.update(attempt_road)
                grass_crops.update(attempt_grass)
                binned.update(attempt_binned)
                if part_dur > 0.0:
                    for f_seen, vi in attempt_vidx:
                        frame_time_hints[f_seen] = (vi / v_count) * part_dur
                break
        if not part_ok:
            decode_errors.append(
                f"{mp4.name}:rc={last_rc},frames={last_v_count},min={min_part_frames},"
                f"stamped={last_stamped},valid={last_valid_stamps}"
            )

    mask480 = _build_hud_mask_480()
    mask240 = mask480.reshape(108, 2, 240, 2).all(axis=(1, 3))
    sky_y_240 = int(108 * 0.36)  # top 36% = SKY/UPPER, bottom 64% = WORLD
    sky_m = mask240.copy()
    sky_m[sky_y_240:, :] = False
    wld_m = mask240.copy()
    wld_m[:sky_y_240, :] = False

    sky_raw: list[dict] = []
    wld_raw: list[dict] = []
    dive_black_flashes: list[dict] = []
    evaluated_triplets = 0
    evaluated_quads = 0

    f_list = sorted(binned)
    if len(f_list) >= 3:
        arr = np.stack([binned[f] for f in f_list], axis=0).astype(np.int16)
        f_arr = np.array(f_list, dtype=np.int32)
        del binned

        for dur in (1, 2):
            step = dur + 1
            valid_i = np.where((f_arr[step:] - f_arr[:-step]) == step)[0]
            if dur == 1:
                evaluated_triplets += int(len(valid_i))
            else:
                evaluated_quads += int(len(valid_i))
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

                # For severely skipped-draw frames (>=25) under camera motion, also check relaxed ep bound
                skip_hi_mask = np.array(
                    [
                        (skip_by_frame.get(int(f_arr[i + 1]), (0, 0))[0] - skip_by_frame.get(int(f_arr[i + 1]), (0, 0))[1]) >= 25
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
                    # 2. Gentle camera motion (8.5 < ep_mean < 12.0): large patch (>= 220 sky / >= 300 world)
                    #    OR severe draw-skip confirmed (sk >= 25 with >= 35 sky / >= 50 world)
                    # 3. Fast camera motion (ep_mean >= 12.0): severe draw-skip confirmed (sk >= 25)
                    #    OR catastrophic whole-sky/world flash (ep_mean < 16.0 and se >= 400 / we >= 500)
                    sky_hit_px = 0
                    wld_hit_px = 0
                    if em <= 8.5:
                        # Exclude small animated ground/tower-grate pulses at top edge when camera is pitched steeply down.
                        if se >= 40 and (f not in downward_cam_frames or sk >= 25 or se >= 150):
                            sky_hit_px = se
                        if we >= 60:
                            wld_hit_px = we
                    elif em < 12.0:
                        if se >= 220 or (sk >= 25 and max(se, int(s_sk[k])) >= 35):
                            sky_hit_px = max(se, int(s_sk[k])) if sk >= 25 else se
                        if we >= 300 or (sk >= 25 and max(we, int(w_sk[k])) >= 50):
                            wld_hit_px = max(we, int(w_sk[k])) if sk >= 25 else we
                    else:
                        if sk >= 25:
                            if int(s_sk[k]) >= 25:
                                sky_hit_px = int(s_sk[k])
                            if int(w_sk[k]) >= 40:
                                wld_hit_px = int(w_sk[k])
                        elif em < 16.0:
                            if se >= 400:
                                sky_hit_px = se
                            if we >= 500:
                                wld_hit_px = we

                    def _is_temporally_isolated(hit_mask: "np.ndarray") -> bool:
                        arr_i = int(idx[k])
                        if arr_i < 1 or (arr_i + step + 1) >= len(arr):
                            return True
                        if f_arr[arr_i] - f_arr[arr_i - 1] != 1 or f_arr[arr_i + step + 1] - f_arr[arr_i + step] != 1:
                            return True
                        ys, xs = np.where(hit_mask)
                        if len(ys) == 0:
                            return False
                        pad = 12
                        y0, y1 = max(0, int(ys.min()) - pad), min(108, int(ys.max()) + pad + 1)
                        x0, x1 = max(0, int(xs.min()) - pad), min(240, int(xs.max()) + pad + 1)
                        LL = arr[arr_i - 1, y0:y1, x0:x1]
                        Lc = arr[arr_i, y0:y1, x0:x1]
                        Mc = arr[arr_i + 1, y0:y1, x0:x1]
                        Rc = arr[arr_i + step, y0:y1, x0:x1]
                        RR = arr[arr_i + step + 1, y0:y1, x0:x1]
                        n_prev = int((np.max(np.abs(Lc - LL), axis=2) > 20).sum())
                        n_cur_l = int((np.max(np.abs(Mc - Lc), axis=2) > 20).sum())
                        n_cur_r = int((np.max(np.abs(Mc - Rc), axis=2) > 20).sum())
                        n_next = int((np.max(np.abs(RR - Rc), axis=2) > 20).sum())
                        return (min(n_cur_l, n_cur_r) / max(1, max(n_prev, n_next))) >= 2.5

                    if sky_hit_px > 0:
                        hit_m = (er_any[k] & sky_m) if se > 0 else ((ep[k] < 24) & (imp_min[k] > 24) & sky_m)
                        if sk >= 25 or sky_hit_px >= 220 or _is_temporally_isolated(hit_m):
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
                        if sk >= 25 or wld_hit_px >= 300 or _is_temporally_isolated(hit_m):
                            mean_i = float(imp_min[k][hit_m].mean()) if np.any(hit_m) else 0.0
                            wld_raw.append({
                                "frame": f,
                                "dur": dur,
                                "px": wld_hit_px,
                                "mean_imp": round(mean_i, 1),
                                "ep_mean": round(em, 1),
                                "skipped_draws": sk,
                            })

        # Detect transient full-frame black flashes (1..4 consecutive world frames with mean gameplay luma < 10.0
        # bounded immediately on both sides by normal world frames with mean luma >= 28.0; excludes >=5-frame fades).
        luma_arr = (
            0.299 * arr[:, :, :, 0]
            + 0.587 * arr[:, :, :, 1]
            + 0.114 * arr[:, :, :, 2]
        )[:, mask240].mean(axis=1)
        i_run = 0
        n_f = len(f_arr)
        while i_run < n_f:
            if luma_arr[i_run] >= 10.0:
                i_run += 1
                continue
            j_run = i_run
            while (
                (j_run + 1) < n_f
                and luma_arr[j_run + 1] < 10.0
                and f_arr[j_run + 1] == f_arr[j_run] + 1
            ):
                j_run += 1
            run_len = j_run - i_run + 1
            if (
                1 <= run_len <= 4
                and i_run > 0
                and (j_run + 1) < n_f
                and f_arr[i_run] - f_arr[i_run - 1] == 1
                and f_arr[j_run + 1] - f_arr[j_run] == 1
            ):
                prev_l = float(luma_arr[i_run - 1])
                next_l = float(luma_arr[j_run + 1])
                if prev_l >= 28.0 and next_l >= 28.0:
                    f0 = int(f_arr[i_run])
                    sk_max = max(
                        max(0, skip_by_frame.get(int(f_arr[m]), (0, 0))[0] - skip_by_frame.get(int(f_arr[m]), (0, 0))[1])
                        for m in range(i_run, j_run + 1)
                    )
                    dive_black_flashes.append({
                        "frame": f0,
                        "dur": int(run_len),
                        "min_luma": round(float(luma_arr[i_run:j_run + 1].min()), 2),
                        "prev_luma": round(prev_l, 1),
                        "next_luma": round(next_l, 1),
                        "skipped_draws": int(sk_max),
                    })
            i_run = j_run + 1

    def _dedup_pulses(events: list[dict]) -> list[dict]:
        chosen: list[dict] = []
        for row in sorted(events, key=lambda r: (r["px"], r["skipped_draws"]), reverse=True):
            if all(abs(row["frame"] - x["frame"]) > 5 for x in chosen):
                chosen.append(row)
        return sorted(chosen, key=lambda r: r["frame"])

    sky_pulses = _dedup_pulses(sky_raw)
    world_pulses = _dedup_pulses(wld_raw)

    road_top, road_obs = _score_roi_crops(road_crops, valid_road, darker_only=True) if valid_road else ([], 0)
    grass_top, grass_obs = _score_roi_crops(grass_crops, valid_grass, darker_only=False) if valid_grass else ([], 0)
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
    for ev in dive_black_flashes[:6]:
        verify_targets.append(("dive_black", ev["frame"], ev["dur"]))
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

    icons_tar = run_path / "icons.tar"
    expect_tower_gate = bool(
        require_tower_rois
        and (
            expect_menu_override
            or valid_road
            or valid_grass
            or "tower" in run_path.name.lower()
            or fd_info.get("menu_3d_frames")
            or icons_tar.is_file()
        )
    )
    expect_menu = bool(expect_tower_gate or (expect_menu_override is True))
    menu_shimmer = audit_menu_link_shimmer(
        run_path,
        parts=parts,
        fd_info=fd_info,
        frame_to_part=frame_to_part,
        frame_time_hints=frame_time_hints,
        screenshot_dir=screenshot_dir,
        expect_menu=expect_menu,
        dynamic_menu_windows=dynamic_menu_windows,
    )
    menu_link_status: str = menu_shimmer["menu_link_status"]
    menu_link_rainbow_px_max: int = menu_shimmer["menu_link_rainbow_px_max"]
    menu_link_rainbow_top: list[dict] = menu_shimmer["menu_link_rainbow_top"]
    if menu_shimmer["menu_link_loupe"]:
        saved_screenshots.append(menu_shimmer["menu_link_loupe"])

    fail_reasons: list[str] = []
    if not parts:
        fail_reasons.append("no_video_files")
    if not (run_path / "game.log").is_file() or not has_fd_log:
        fail_reasons.append("missing_game_log_fd")
    if decode_errors:
        fail_reasons.append(f"video_decode_failed={len(decode_errors)}")
    if parts and total_decoded_frames < 60:
        fail_reasons.append(f"insufficient_decoded_frames={total_decoded_frames}")
    if parts and total_stamped_frames == 0:
        fail_reasons.append("no_stamped_video_frames")
    if has_fd_log and len(world_frames) < 30:
        fail_reasons.append(f"insufficient_logged_world_frames={len(world_frames)}")
    if parts and len(f_list) < 30:
        fail_reasons.append(f"insufficient_world_frames={len(f_list)}")
    if parts and evaluated_triplets < 15:
        fail_reasons.append(f"insufficient_world_triplets={evaluated_triplets}")
    if eviction_count > 0:
        fail_reasons.append(f"eviction_count={eviction_count}")
    if pressure_events > 0 and eviction_count == 0:
        fail_reasons.append(f"pressure_events={pressure_events}")
    if sky_pulses:
        fail_reasons.append(f"sky_pulses={len(sky_pulses)}")
    if world_pulses:
        fail_reasons.append(f"world_pulses={len(world_pulses)}")
    if dive_black_flashes:
        fail_reasons.append(f"dive_black_flashes={len(dive_black_flashes)}")
    if require_tower_rois and (expect_tower_gate or valid_road) and road_obs < 10:
        fail_reasons.append(f"road_roi_unobserved={road_obs}")
    if require_tower_rois and (expect_tower_gate or valid_grass) and grass_obs < 10:
        fail_reasons.append(f"grass_roi_unobserved={grass_obs}")
    if road_pulse_px >= 150:
        fail_reasons.append(f"road_pulse_px={road_pulse_px}")
    if grass_pulse_px >= 150:
        fail_reasons.append(f"grass_pulse_px={grass_pulse_px}")
    if severe_skips:
        fail_reasons.append(f"severe_post_warmup_skips={len(severe_skips)}")
    if menu_link_status == "unobserved_fail":
        fail_reasons.append("menu_link_unobserved")
    elif menu_link_rainbow_px_max > 5:
        fail_reasons.append(f"menu_link_rainbow_speckles={menu_link_rainbow_px_max}")
    elif expect_menu and menu_link_status != "pass":
        fail_reasons.append(f"menu_link_status={menu_link_status}")

    icons_total, icons_valid, weapon003_alpha = (
        _check_fused_weapon_icons(icons_tar) if icons_tar.is_file() else (0, 0, None)
    )
    if expect_tower_gate and not icons_tar.is_file():
        fail_reasons.append("missing_icons_tar")
    elif icons_tar.is_file() and (icons_total < 10 or icons_valid != icons_total or (weapon003_alpha or 0) < 2800):
        fail_reasons.append(f"fused_icons_invalid={icons_valid}/{icons_total},w003={weapon003_alpha}")

    return {
        "run_dir": str(run_path),
        "replay_origin": origin,
        "world_frames": len(world_frames),
        "decoded_video_frames": total_decoded_frames,
        "stamped_video_frames": total_stamped_frames,
        "video_world_frames": len(f_list),
        "evaluated_triplets": evaluated_triplets,
        "evaluated_quads": evaluated_quads,
        "road_obs_frames": road_obs,
        "grass_obs_frames": grass_obs,
        "decoder_provenance": {
            "video_decoder": "+".join(sorted(video_decoders_used)) if video_decoders_used else "none",
            "menu_decoder": menu_shimmer.get("menu_link_decoder", "none"),
            "menu_seek": menu_shimmer.get("menu_link_seek_mode", "none"),
        },
        "decode_errors": decode_errors,
        "non_world_frames": len(non_world_frames),
        "pressure_events": pressure_events,
        "eviction_count": eviction_count,
        "evicted_pipelines": evicted_pipelines,
        "evicted_programs": evicted_programs,
        "post_warmup_skip_frames": post_warmup_skips,
        "severe_skip_frames": severe_skips,
        "sky_pulses": sky_pulses,
        "world_pulses": world_pulses,
        "dive_black_flashes": dive_black_flashes,
        "dive_black_flash_count": len(dive_black_flashes),
        "road_pulse_px": road_pulse_px,
        "road_pulse_top": road_top,
        "grass_pulse_px": grass_pulse_px,
        "grass_pulse_top": grass_top,
        "menu_link_status": menu_link_status,
        "menu_link_checked_frames": menu_shimmer["menu_link_checked_frames"],
        "menu_link_rainbow_px_max": menu_link_rainbow_px_max,
        "menu_link_rainbow_top": menu_link_rainbow_top,
        "fused_weapon_icons": f"{icons_valid}/{icons_total}" if icons_tar.is_file() else None,
        "weapon003_alpha": weapon003_alpha,
        "saved_screenshots": saved_screenshots,
        "fail_reasons": fail_reasons,
        "verdict": "PASS" if not fail_reasons else "FAIL",
    }


def _print_audit_summary(report: dict) -> None:
    print("\n=== audit-video Summary ===")
    print(f"  run_dir               : {report['run_dir']}")
    print(
        f"  world_frames          : {report['world_frames']} "
        f"(video={report['video_world_frames']}, decoded={report.get('decoded_video_frames', '?')}, "
        f"non_world_filtered={report['non_world_frames']})"
    )
    print(
        f"  pressure / evictions  : pressure_events={report.get('pressure_events', 0)}, "
        f"eviction_count={report['eviction_count']} "
        f"(pipes={report.get('evicted_pipelines', 0)}, progs={report.get('evicted_programs', 0)})"
    )
    sk_all = report["post_warmup_skip_frames"]
    sk_sev = report["severe_skip_frames"]
    sk_top = sorted(sk_all, key=lambda r: r["skipped"], reverse=True)[:5]
    print(f"  post_warmup_skips     : {len(sk_all)} frames ({len(sk_sev)} severe >=25), top={[(r['frame'], r['skipped']) for r in sk_top]}")
    print(f"  sky_pulses            : {len(report['sky_pulses'])} -> {[(p['frame'], p['dur'], p['px'], p['skipped_draws']) for p in report['sky_pulses'][:8]]}")
    print(f"  world_pulses          : {len(report['world_pulses'])} -> {[(p['frame'], p['dur'], p['px'], p['skipped_draws']) for p in report['world_pulses'][:8]]}")
    dbf = report.get("dive_black_flashes", [])
    print(f"  dive_black_flashes    : {len(dbf)} -> {[(p['frame'], p['dur'], p['min_luma'], p['skipped_draws']) for p in dbf[:8]]}")
    print(f"  road_pulse_px         : {report['road_pulse_px']} (top={report['road_pulse_top'][:3]})")
    print(f"  grass_pulse_px        : {report['grass_pulse_px']} (top={report['grass_pulse_top'][:3]})")
    ml_top = [(r["frame"], r["px"]) for r in report.get("menu_link_rainbow_top", [])[:5]]
    print(
        f"  menu_link_rainbow_px  : {report.get('menu_link_rainbow_px_max', 0)} "
        f"(status={report.get('menu_link_status', 'unknown')}, checked={report.get('menu_link_checked_frames', 0)}, top={ml_top})"
    )
    if report.get("decode_errors"):
        print(f"  decode_errors         : {report['decode_errors']}")
    if report["saved_screenshots"]:
        print(f"  saved_screenshots     : {len(report['saved_screenshots'])} files")
    print(f"  verdict               : {report['verdict']}" + (f" ({', '.join(report['fail_reasons'])})" if report["fail_reasons"] else ""))


def cmd_audit_video(args: argparse.Namespace) -> int:
    report = scan_full_video_pulses(
        args.run_dir,
        screenshot_dir=args.screenshot_dir,
        expect_menu=True if getattr(args, "expect_menu", False) else None,
    )
    _print_audit_summary(report)
    if args.json_out:
        Path(args.json_out).write_text(json.dumps(report, indent=2))
    print("\n" + json.dumps({
        "world_frames": report["world_frames"],
        "decoded_video_frames": report["decoded_video_frames"],
        "video_world_frames": report["video_world_frames"],
        "pressure_events": report["pressure_events"],
        "eviction_count": report["eviction_count"],
        "post_warmup_skip_frames": len(report["post_warmup_skip_frames"]),
        "severe_skip_frames": len(report["severe_skip_frames"]),
        "sky_pulses": report["sky_pulses"],
        "world_pulses": report["world_pulses"],
        "dive_black_flashes": report.get("dive_black_flashes", []),
        "dive_black_flash_count": report.get("dive_black_flash_count", 0),
        "road_pulse_px": report["road_pulse_px"],
        "grass_pulse_px": report["grass_pulse_px"],
        "menu_link_status": report["menu_link_status"],
        "menu_link_checked_frames": report["menu_link_checked_frames"],
        "menu_link_rainbow_px_max": report["menu_link_rainbow_px_max"],
        "menu_link_rainbow_top": report["menu_link_rainbow_top"],
        "decoder_provenance": report.get("decoder_provenance"),
        "fail_reasons": report["fail_reasons"],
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
    with _video_gpu_lock():
        return _cmd_compare_video_locked(args)


def _cmd_compare_video_locked(args: argparse.Namespace) -> int:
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

        caps = _detect_gpu_video_caps()
        enc_attempts = [True, False] if caps["nvenc"] else [False]
        rc = 1
        attempt_ok = False
        for use_nv in enc_attempts:
            enc_cmd = _build_ffmpeg_encode_cmd(out_mp4, pw * 2, ph + bar_h, cq=20, use_nvenc=use_nv)
            enc = sp.Popen(enc_cmd, stdin=sp.PIPE)
            assert enc.stdin is not None
            pipe_failed = False
            try:
                for fa, fb in pairs:
                    is_hi = (fa == focus_a)
                    ta = f"{label_a} | f={fa}" + ("  [FOCUS]" if is_hi else "")
                    tb = f"{label_b} | f={fb} (slow {slow}x)"
                    frame_bytes = _render_labeled_pair(imgs_a[fa], imgs_b[fb], ta, tb, highlight=is_hi, bar_h=bar_h)
                    for _ in range(slow):
                        enc.stdin.write(frame_bytes)
            except (BrokenPipeError, OSError):
                pipe_failed = True
            finally:
                try:
                    enc.stdin.close()
                except OSError:
                    pipe_failed = True
                rc = enc.wait()
            if not pipe_failed and rc == 0 and out_mp4.is_file() and out_mp4.stat().st_size > 0:
                attempt_ok = True
                break
            try:
                if out_mp4.is_file():
                    out_mp4.unlink()
            except OSError:
                pass
        if not attempt_ok:
            raise RuntimeError(f"ffmpeg encode failed (rc={rc})")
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

    def _iter_stamped(parts: list[Path], *, prefer_gpu: bool):
        """Stream chronologically ordered stamped frames using a single coherent decoder backend per attempt.

        Requires valid ffprobe metadata, >= ceil(0.90 * exp_frames) decoded frames, AND >= ceil(0.85 * raw_idx)
        readable stamps per part; otherwise raises RuntimeError so the caller retries cleanly from frame 0 on CPU.
        """
        for mp4 in parts:
            _, _, _, exp_frames = _probe_video_meta(mp4)
            if exp_frames <= 0:
                raise RuntimeError(f"Missing ffprobe expected frame count for {mp4}")
            min_expected = max(1, math.ceil(exp_frames * 0.90))
            cmds = _build_ffmpeg_decode_cmds(mp4, width=pw, height=ph)
            cmd = cmds[0] if prefer_gpu else cmds[-1]
            proc = sp.Popen(cmd, stdout=sp.PIPE)
            assert proc.stdout is not None
            raw_idx = 0
            stamped_cnt = 0
            aborted_by_caller = False
            try:
                while raw := proc.stdout.read(fbytes):
                    if len(raw) < fbytes:
                        break
                    raw_idx += 1
                    im = np.frombuffer(raw, dtype=np.uint8).reshape(ph, pw, 3)
                    bits = im[y0:y1, xy].mean((0, 2))
                    if bits[0] < 195 or bits[-1] > 55:
                        continue
                    f = sum(1 << j for j, x in enumerate(bits[1:17]) if x > 127)
                    stamped_cnt += 1
                    yield f, im.copy()
            except GeneratorExit:
                aborted_by_caller = True
                raise
            finally:
                proc.stdout.close()
                if aborted_by_caller:
                    proc.terminate()
                rc = proc.wait()
            min_stamped = math.ceil(raw_idx * 0.85) if raw_idx > 0 else 1
            if rc != 0 or raw_idx < min_expected or stamped_cnt < min_stamped:
                raise RuntimeError(
                    f"ffmpeg decode incomplete/unreadable for {mp4} "
                    f"(rc={rc}, decoded={raw_idx}/{exp_frames}, stamped={stamped_cnt}/{min_stamped})"
                )

    def _filter_and_unwrap_stamps(raw_it):
        """Unwrap 16-bit frame wraps and reject isolated leading or interior corrupt stamp spikes via 5-frame lookahead."""
        wrap_offset = 0
        last_good: int | None = None
        buf: collections.deque[tuple[int, np.ndarray]] = collections.deque()

        def _fill() -> None:
            while len(buf) < 5:
                try:
                    buf.append(next(raw_it))
                except StopIteration:
                    break

        def _is_forward(a: int, b: int) -> bool:
            return (0 < (b - a) <= 60) or (a >= 65520 and b <= 15 and ((b - a) % 65536) <= 16)

        def _is_nondec(a: int, b: int) -> bool:
            return (0 <= (b - a) <= 60) or (a >= 65520 and b <= 15 and ((b - a) % 65536) <= 16)

        _fill()
        try:
            while buf:
                raw_f, im = buf.popleft()
                _fill()
                cand = raw_f + wrap_offset
                if last_good is None:
                    # Drop an isolated corrupt leading stamp (e.g. 32000, 65530, or 1-bit flip 128->192 before 129,129..227)
                    # by requiring subsequent lookahead frames to advance forward from raw_f.
                    if len(buf) >= 2:
                        nxt_vals = [b[0] for b in buf]
                        agree_with_cand = sum(1 for v in nxt_vals if _is_forward(raw_f, v))
                        if agree_with_cand == 0:
                            # Confirm lookahead forms a coherent non-decreasing sequence (tolerating repeated clean frames)
                            if _is_nondec(nxt_vals[0], nxt_vals[1]):
                                continue
                    last_good = cand
                    yield cand, im
                    continue
                # Detect genuine 16-bit wraparound (near 65535 -> near 0, within 120 frames modulo 65536).
                if (last_good - cand) > 55000 and raw_f < 8192 and ((raw_f - (last_good & 0xFFFF)) % 65536) <= 120:
                    next_confirms = (not buf) or (buf[0][0] < 8192)
                    if next_confirms:
                        wrap_offset += 65536
                        cand = raw_f + wrap_offset
                # Reject isolated high/low spike outlier (including 1-bit high flip like +64) when lookahead returns near last_good.
                if abs(cand - last_good) > 120:
                    if buf:
                        nxt_close = any(
                            abs((b[0] + wrap_offset) - last_good) <= 120
                            for b in list(buf)[:2]
                        )
                        if nxt_close:
                            continue
                    elif cand < last_good - 120:
                        continue
                elif cand > last_good + 10 and buf:
                    if any(last_good < (b[0] + wrap_offset) < cand and ((b[0] + wrap_offset) - last_good) <= 16 for b in list(buf)[:2]):
                        continue
                if cand <= last_good:
                    continue
                last_good = cand
                yield cand, im
        finally:
            raw_it.close()

    caps = _detect_gpu_video_caps()
    # Try GPU decode+NVENC first when available, falling back cleanly to full CPU decode / libx264 on any error
    # or low stamp readability so every frame arrives in exact chronological order.
    attempt_modes: list[tuple[bool, bool]] = []
    if caps["cuda_decode"] and caps["nvenc"]:
        attempt_modes.append((True, True))
    if caps["nvenc"]:
        attempt_modes.append((False, True))
    elif caps["cuda_decode"]:
        attempt_modes.append((True, False))
    attempt_modes.append((False, False))
    # Deduplicate preserving order
    seen_modes: set[tuple[bool, bool]] = set()
    ordered_modes = [m for m in attempt_modes if not (m in seen_modes or seen_modes.add(m))]

    rc = 1
    matched = 0
    eligible_a = 0
    eligible_b = 0
    attempt_ok = False
    min_required_matches = 30
    last_err = ""
    for use_gpu_dec, use_nv in ordered_modes:
        it_a = _filter_and_unwrap_stamps(_iter_stamped(parts_a, prefer_gpu=use_gpu_dec))
        it_b = _filter_and_unwrap_stamps(_iter_stamped(parts_b, prefer_gpu=use_gpu_dec))
        buf_b: dict[int, np.ndarray] = {}
        b_tail = -1
        b_done = False
        eligible_a = 0
        eligible_b = 0
        a_stride_bins: set[int] = set()
        b_stride_bins: set[int] = set()

        def _advance_b(target_fb: int) -> None:
            nonlocal b_tail, b_done, eligible_b
            while not b_done and b_tail < target_fb + 4:
                try:
                    fb, imb = next(it_b)
                    if orig_b is None or fb >= orig_b:
                        eligible_b += 1
                        b_stride_bins.add((fb - delta) // step)
                    buf_b[fb] = imb
                    b_tail = fb
                except StopIteration:
                    b_done = True
                    break
            # Prune old frames from sliding buffer
            cutoff = target_fb - 12
            for k in [k for k in buf_b if k < cutoff]:
                del buf_b[k]

        enc_cmd = _build_ffmpeg_encode_cmd(out_mp4, pw * 2, ph + bar_h, cq=20, use_nvenc=use_nv)
        enc = sp.Popen(enc_cmd, stdin=sp.PIPE)
        assert enc.stdin is not None
        matched = 0
        matched_b_frames: set[int] = set()
        last_matched_fb: int | None = None
        pipe_failed = False
        try:
            for fa, ima in it_a:
                if orig_a is not None and fa < orig_a:
                    continue
                a_stride_bins.add(fa // step)
                if step > 1 and (fa % step) != 0:
                    continue
                eligible_a += 1
                want_fb = fa + delta
                _advance_b(want_fb)
                fb = None
                for d_snap in (0, -1, 1, -2, 2):
                    cand_fb = want_fb + d_snap
                    if cand_fb in buf_b and (last_matched_fb is None or cand_fb > last_matched_fb):
                        fb = cand_fb
                        break
                if fb is None:
                    continue
                last_matched_fb = fb
                matched_b_frames.add(fb)
                frame_bytes = _render_labeled_pair(
                    ima, buf_b[fb], f"{label_a} | f={fa}", f"{label_b} | f={fb}", bar_h=bar_h
                )
                for _ in range(slow):
                    enc.stdin.write(frame_bytes)
                matched += 1
            # Drain remaining frames of B to verify full-route B coverage (rejects disjoint tails on shared prefix).
            while not b_done:
                try:
                    fb, _imb = next(it_b)
                    if orig_b is None or fb >= orig_b:
                        eligible_b += 1
                        b_stride_bins.add((fb - delta) // step)
                except StopIteration:
                    b_done = True
        except (BrokenPipeError, OSError, RuntimeError) as exc:
            pipe_failed = True
            last_err = str(exc)
        finally:
            it_a.close()
            it_b.close()
            try:
                enc.stdin.close()
            except OSError:
                pipe_failed = True
            rc = enc.wait()
        # Require 1-to-1 monotonic matches to cover >=80% of BOTH routes' valid stride-binned spans.
        a_span = max(eligible_a, len(a_stride_bins)) if eligible_a > 0 else len(a_stride_bins)
        b_span = max(len(b_stride_bins), math.ceil(eligible_b / step)) if eligible_b > 0 else 0
        req_a = max(min_required_matches, math.ceil(0.80 * a_span)) if a_span > 0 else min_required_matches
        req_b = max(min_required_matches, math.ceil(0.80 * b_span)) if b_span > 0 else min_required_matches
        distinct_b = len(matched_b_frames)
        if (
            not pipe_failed
            and rc == 0
            and matched >= req_a
            and distinct_b >= req_b
            and out_mp4.is_file()
            and out_mp4.stat().st_size > 0
        ):
            attempt_ok = True
            break
        try:
            if out_mp4.is_file():
                out_mp4.unlink()
        except OSError:
            pass
    if not attempt_ok:
        raise RuntimeError(
            f"ffmpeg encode failed or insufficient full-route coverage "
            f"(rc={rc}, matched={matched}, distinct_b={len(matched_b_frames)}, "
            f"eligible_a={eligible_a}, eligible_b={eligible_b}, err={last_err})"
        )
    info = {
        "mode": "full_route",
        "out": str(out_mp4),
        "origin_a": orig_a,
        "origin_b": orig_b,
        "delta": delta,
        "matched_frames": matched,
        "distinct_matched_b": len(matched_b_frames),
        "eligible_a": eligible_a,
        "eligible_b": eligible_b,
        "slow": slow,
    }
    print(json.dumps(info, indent=2))
    return 0 if matched >= min_required_matches else 1


def _run_stamped_pulses_local(run_dir: Path) -> list[tuple[int, list]]:
    rep = scan_full_video_pulses(run_dir)
    return [(4664, rep["road_pulse_top"]), (7662, rep["grass_pulse_top"])]


def _check_device_thermal_file(thermal_path: Path) -> tuple[bool, str | None]:
    """Return (ok, abort_reason) for a device-recorded thermal.txt file, checking fields independently."""
    if not thermal_path.is_file():
        return False, "missing_thermal_log"
    txt = thermal_path.read_text(errors="replace")
    lines = [ln.strip() for ln in txt.splitlines() if ln.strip()]
    if any(ln == "thermal_stop" for ln in lines):
        return False, "thermal_stop"
    if any(ln == "timeout" for ln in lines):
        return False, "timeout"
    bat_re = re.compile(r"\bbat_deci=([^\s]*)")
    skin_re = re.compile(r"\bskin=([^\s]*)")
    n_samples = 0
    for ln in lines:
        mb = bat_re.search(ln)
        ms = skin_re.search(ln)
        bat_c: float | None = None
        skin_c: float | None = None
        if mb and re.fullmatch(r"\d+", mb.group(1)):
            bat_c = int(mb.group(1)) / 10.0
            if bat_c >= ABORT_BAT_MAX:
                return False, f"thermal_limit_exceeded(BAT={bat_c:.1f}C)"
        if ms and re.fullmatch(r"\d+(?:\.\d+)?", ms.group(1)):
            skin_c = float(ms.group(1))
            if skin_c >= ABORT_SKIN_MAX:
                return False, f"thermal_limit_exceeded(SKIN={skin_c:.1f}C)"
        if bat_c is None or skin_c is None:
            return False, f"malformed_thermal_sample:{ln[:64]}"
        n_samples += 1
    if n_samples == 0:
        return False, "empty_thermal_log"
    return True, None


def cmd_visual_tower(args: argparse.Namespace) -> int:
    dev = discover_findx8(args.serial)
    assert_app_stopped(dev)
    save_name = args.save
    before_hashes = snapshot_protected_hashes(dev, save_name)
    ensure_start_thermal(dev, cool_wait=args.cool_wait)

    if args.hotlib:
        deploy_hotlib(dev, Path(args.hotlib))

    tag = _validate_tag(args.tag or f"autotest_tower_{time.strftime('%Y%m%d_%H%M%S')}")
    out_dir = Path(args.out_dir) if args.out_dir else (DEFAULT_OUT_BASE / tag)
    _prepare_host_out_dir(out_dir)

    trace_path = out_dir / "replay.txt"
    n_samples = _build_tower_replay(trace_path, args.variant)

    run_nonce = uuid.uuid4().hex[:8]
    run_id = f"{tag}_{run_nonce}"
    save_copy_rel = f"files/_autotest_{run_id}"
    src_save_rel = _validate_scratch_save_copy(save_name, save_copy_rel)
    dbg_dev = f"{FILES_EXT}/_autotest_{run_id}"
    tmp_dir = f"/data/local/tmp/totk_{run_id}"
    extra_tokens = validate_extra_env(args.extra_env)
    revz = args.revz if args.revz is not None else ("0" if args.variant in ("guidedforward", "forward") else "1")
    owner_token: str | None = None
    owned_dbg_dir: str | None = None
    owned_tmp_paths: tuple[str, ...] = ()
    app_launched = False

    try:
        src_save_rel, owner_token = _prepare_scratch_save_copy(dev, save_name, save_copy_rel)
        owned_dbg_dir, owned_tmp_paths = _prepare_owned_device_dirs(dev, dbg_dev, owner_token, tmp_dir=tmp_dir)
        dev.push(trace_path, f"{dbg_dev}/guided.txt")
        dev.sh(f"rm -f {FILES_EXT}/totkrecomp.log")

        env_parts = [
            "LARECOMP_NO_LAUNCHER=1",
            f"LARECOMP_SAVE_DIR={FILES_INT}/_autotest_{run_id}",
            f"LARECOMP_SETTINGS={FILES_INT}/_autotest_{run_id}/totkrecompandroid.ini",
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
        if grep -Fq "{dbg_dev}/guided.txt" "{FILES_EXT}/totkrecomp.log" 2>/dev/null && tail -1000 "{FILES_EXT}/totkrecomp.log" | grep -Eq '\\[fd\\] f=15[3-9][0-9] |\\[fd\\] f=16[0-9][0-9] '; then break; fi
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
if am start -n "{ACTIVITY}" --es env '{env_str}' >/dev/null; then touch "{tmp_dir}/started"; else touch "{tmp_dir}/stop"; fi
{rec_block}
deadline=$(( $(date +%s) + {args.timeout} ))
while [ ! -e "{tmp_dir}/stop" ]; do
    bat=$(dumpsys battery | awk '/temperature:/{{print $2;exit}}')
    skin=$(dumpsys thermalservice | sed -n 's/.*mValue=\\([0-9.]*\\).*mName=SKIN,.*/\\1/p' | sort -nr | head -1)
    soc=$(dumpsys thermalservice | sed -n 's/.*mValue=\\([0-9.]*\\).*mName=SOC,.*/\\1/p' | sort -nr | head -1)
    echo "$(date +%H:%M:%S) bat_deci=$bat skin=$skin soc=$soc" >> "{tmp_dir}/thermal.txt"
    if [ "$(date +%s)" -ge "$deadline" ]; then echo timeout >> "{tmp_dir}/thermal.txt"; touch "{tmp_dir}/stop"; break; fi
    if [ -z "$bat" ] || [ -z "$skin" ] || ! awk -v b="$bat" -v s="$skin" 'BEGIN{{exit !(b<430 && s<47)}}'; then
        echo thermal_stop >> "{tmp_dir}/thermal.txt"; touch "{tmp_dir}/stop"; break
    fi
    if [ "$(pidof "{PKG}")" ] && grep -Fq "{dbg_dev}/guided.txt" "{FILES_EXT}/totkrecomp.log" 2>/dev/null && grep -Fq "[input] replay finished" "{FILES_EXT}/totkrecomp.log" 2>/dev/null; then
        touch "{tmp_dir}/stop"; break
    fi
    if ! pidof "{PKG}" >/dev/null; then touch "{tmp_dir}/stop"; break; fi
    sleep 3
done
if [ -s "{tmp_dir}/rec.pid" ]; then kill -INT "$(cat "{tmp_dir}/rec.pid")" 2>/dev/null || true; fi
{"wait $loop 2>/dev/null || true" if rec_block else ""}
if [ -f "{tmp_dir}/started" ]; then am force-stop "{PKG}" >/dev/null 2>&1 || true; fi
touch "{tmp_dir}/done"
"""
        )
        dev.push(dev_sh, f"{tmp_dir}.sh")
        print(f"[visual-tower] running variant={args.variant} revz={revz} tag={tag}...", flush=True)
        try:
            if hasattr(dev, "run_device_script"):
                dev.run_device_script(f"{tmp_dir}.sh", tmp_dir, args.timeout)
            else:
                dev.sh(f"sh {tmp_dir}.sh")
        except Exception:
            if dev.sh(
                f"test -f {shlex.quote(tmp_dir)}/started && test ! -f {shlex.quote(tmp_dir)}/done && echo 1 || true",
                check=False,
            ) == "1":
                app_launched = True
            raise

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
        _finalize_device_run(
            dev, save_name, before_hashes, save_copy_rel, owned_dbg_dir,
            owned_tmp_paths=owned_tmp_paths,
            source_save_rel=src_save_rel,
            owner_token=owner_token,
            keep_files=args.keep_device_files,
            app_launched=app_launched,
        )

    log_txt = (out_dir / "game.log").read_text(errors="replace")
    replay_ok = f"({n_samples} samples" in log_txt and "[input] replay finished at frame" in log_txt
    thermal_ok, thermal_err = _check_device_thermal_file(out_dir / "thermal.txt")
    print(f"[visual-tower] replay_ok={replay_ok} samples={n_samples} thermal_ok={thermal_ok} ({thermal_err or 'OK'})")

    tot_icons, valid_icons, alpha_cnt = _check_fused_weapon_icons(out_dir / "icons.tar")
    alpha_ok = (alpha_cnt is not None) and (alpha_cnt >= 2800) and (tot_icons >= 10) and (valid_icons == tot_icons)
    print(
        f"[visual-tower] fused icons={valid_icons}/{tot_icons} Weapon_003.png nonzero_alpha={alpha_cnt} "
        f"({'OK' if alpha_ok else 'FAIL'})"
    )

    audit_ok = True
    if not args.skip_video:
        report = scan_full_video_pulses(out_dir, screenshot_dir=out_dir / "audit_pngs", expect_menu=True)
        (out_dir / "audit_video.json").write_text(json.dumps(report, indent=2))
        _print_audit_summary(report)
        audit_ok = (report["verdict"] == "PASS") and (report.get("menu_link_status") == "pass")
        pulse_script = NATIVE60_DIR / "tower-stamped-pulses.py"
        if pulse_script.is_file() and out_dir.resolve().parent == NATIVE60_DIR.resolve():
            sp.run([sys.executable, str(pulse_script), out_dir.name], cwd=REPO_ROOT, check=False)
    else:
        fd_info = _parse_game_log_fd(out_dir / "game.log")
        sev = [r for r in fd_info["post_warmup_skip_frames"] if r["skipped"] >= 25]
        audit_ok = (fd_info["eviction_count"] == 0) and (len(sev) == 0)
        print(f"[visual-tower] log-only audit: evictions={fd_info['eviction_count']} severe_skips={len(sev)}")

    return 0 if (replay_ok and thermal_ok and alpha_ok and audit_ok) else 1


# ---------------------------------------------------------------------------
# Subcommand: visual-water (Waterfall + Floating Sky Island replay)
# ---------------------------------------------------------------------------

def _detect_water_save(dev: AdbDevice, explicit_save: str | None) -> str:
    if explicit_save:
        return explicit_save

    def _has_sav(d: str) -> bool:
        return bool(
            dev.sh(
                f"run-as {PKG} sh -c 'ls \"files/$1\"/save_0/slot_*/progress.sav 2>/dev/null | head -1' _ {shlex.quote(d)} || true",
                check=False,
            )
        )

    # 1. Prefer the verified waterfall-dive vantage save recorded in water-vantage-name.txt (v89_water_pad_1796348689).
    name_file = NATIVE60_DIR / "water-vantage-name.txt"
    if name_file.is_file():
        cand = name_file.read_text().strip()
        if cand and _has_sav(cand):
            print(f"[visual-water] auto-detected reference water save: {cand}", flush=True)
            return cand

    # 2. Otherwise search device files/ preferring v89_water_pad_* (NOT ui89_water_vantage_* Construct dialogue save!).
    raw = dev.sh(f"run-as {PKG} ls -1t files/ 2>/dev/null || true", check=False)
    dirs = [ln.strip() for ln in raw.splitlines() if ln.strip()]
    for pat in (
        lambda s: s.startswith("v89_water_pad_"),
        lambda s: "water" in s.lower() and not s.startswith("_") and not s.startswith("ui89_water_vantage_"),
    ):
        for d in dirs:
            if pat(d) and _has_sav(d):
                print(f"[visual-water] auto-detected device save: {d}", flush=True)
                return d
    raise RuntimeError(
        "Could not auto-detect waterfall vantage save (expected v89_water_pad_1796348689 under files/); pass --save <name>"
    )


def _check_water_waterfall_pose(log_path: Path) -> tuple[bool, str]:
    """Verify visual-water actually reached the waterfall/floating-island dive pose (~(248,1406,1400), cut=0) around f=2240..2320."""
    if not log_path.is_file():
        return False, "missing_game_log"
    fd_re = re.compile(r"\[fd\] f=(\d+)")
    near_re = re.compile(r"\[near\].* pos ([-.\d]+) ([-.\d]+) ([-.\d]+) at ([-.\d]+) ([-.\d]+) ([-.\d]+) fovy .*? cut (\d+)")
    ref = (248.0, 1406.2, 1399.8)
    cur_pose: tuple[float, float, float, int] | None = None
    best_dist: float | None = None
    saw_cut1 = False
    with log_path.open(errors="replace") as fp:
        for line in fp:
            mn = near_re.search(line)
            if mn:
                px, py, pz = float(mn.group(1)), float(mn.group(2)), float(mn.group(3))
                cut = int(mn.group(7))
                if not (px == 0.0 and py == 0.0 and abs(pz - 10.0) < 0.01):
                    cur_pose = (px, py, pz, cut)
                continue
            mf = fd_re.search(line)
            if mf and cur_pose is not None:
                f = int(mf.group(1))
                if 2240 <= f <= 2320:
                    px, py, pz, cut = cur_pose
                    d = math.sqrt((px - ref[0]) ** 2 + (py - ref[1]) ** 2 + (pz - ref[2]) ** 2)
                    if cut == 0:
                        if best_dist is None or d < best_dist:
                            best_dist = d
                    else:
                        saw_cut1 = True
    if best_dist is not None and best_dist <= 120.0:
        return True, f"waterfall_pose_ok(dist={best_dist:.1f}m,cut=0)"
    return False, f"wrong_waterfall_pose(best_cut0_dist={best_dist},saw_cut1={saw_cut1})"


def cmd_visual_water(args: argparse.Namespace) -> int:
    dev = discover_findx8(args.serial)
    assert_app_stopped(dev)
    save_name = _detect_water_save(dev, args.save)
    before_hashes = snapshot_protected_hashes(dev, save_name)
    ensure_start_thermal(dev, cool_wait=args.cool_wait)

    if args.hotlib:
        deploy_hotlib(dev, Path(args.hotlib))

    tag = _validate_tag(args.tag or f"autotest_water_{time.strftime('%Y%m%d_%H%M%S')}")
    out_dir = Path(args.out_dir) if args.out_dir else (DEFAULT_OUT_BASE / tag)
    _prepare_host_out_dir(out_dir)

    run_nonce = uuid.uuid4().hex[:8]
    run_id = f"{tag}_{run_nonce}"
    save_copy_rel = f"files/_autotest_{run_id}"
    src_save_rel = _validate_scratch_save_copy(save_name, save_copy_rel)
    dbg_dev = f"{FILES_EXT}/_autotest_{run_id}"
    extra_tokens = validate_extra_env(args.extra_env)
    revz = args.revz if args.revz is not None else "1"
    replay_dev = _validate_device_path_arg(
        args.replay_file or f"{FILES_EXT}/water-dive-v89.txt",
        label="replay-file",
    )
    shots = {1440: "initial", 1970: "aim", 2280: "fall"}
    rec_proc: sp.Popen | None = None
    aborted_reason: str | None = None
    owner_token: str | None = None
    owned_dbg_dir: str | None = None
    app_launched = False
    frame = 0

    try:
        src_save_rel, owner_token = _prepare_scratch_save_copy(dev, save_name, save_copy_rel)
        owned_dbg_dir, _ = _prepare_owned_device_dirs(dev, dbg_dev, owner_token)
        dev.sh(f"rm -f {FILES_EXT}/totkrecomp.log")

        env_parts = [
            "LARECOMP_NO_LAUNCHER=1",
            f"LARECOMP_SAVE_DIR={FILES_INT}/_autotest_{run_id}",
            f"LARECOMP_SETTINGS={FILES_INT}/_autotest_{run_id}/totkrecompandroid.ini",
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
        app_launched = True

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
                finished = dev.sh(
                    f"grep -Fq '[input] replay finished at frame' {FILES_EXT}/totkrecomp.log 2>/dev/null && echo 1 || true",
                    check=False,
                )
                if not shots and finished == "1":
                    break
            if elapsed > 7.0 and get_pid(dev) is None:
                aborted_reason = f"process exited early at t={elapsed:.1f}s (frame={frame})"
                break
            time.sleep(1.0)

        (out_dir / "thermal.tsv").write_text("\n".join(thermal_rows) + "\n")
        dev.sh(f"screencap -p {dbg_dev}/end.png", check=False)
        dev.sh(f"am force-stop {PKG}", check=False)
        app_launched = False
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
        _finalize_device_run(
            dev, save_name, before_hashes, save_copy_rel, owned_dbg_dir,
            source_save_rel=src_save_rel,
            owner_token=owner_token,
            keep_files=args.keep_device_files,
            app_launched=app_launched,
        )

    log_txt = (out_dir / "game.log").read_text(errors="replace")
    fd_w = _parse_game_log_fd(out_dir / "game.log")
    last_w = max(fd_w["world_frames"]) if fd_w["world_frames"] else 0
    replay_ok = (
        ("replay started at frame 1560" in log_txt)
        and ("[input] replay finished at frame" in log_txt)
        and len(fd_w["world_frames"]) >= 1200
    )
    shots_ok = (len(shots) == 0) and all((out_dir / f"{s}.png").is_file() for s in ("initial", "aim", "fall", "end"))
    pose_ok, pose_detail = _check_water_waterfall_pose(out_dir / "game.log")
    print(
        f"[visual-water] replay_ok={replay_ok} last_world={last_w} shots_ok={shots_ok} "
        f"pose_ok={pose_ok} ({pose_detail}) aborted={aborted_reason}"
    )

    audit_ok = True
    if not args.skip_video:
        report = scan_full_video_pulses(out_dir, screenshot_dir=out_dir / "audit_pngs")
        (out_dir / "audit_video.json").write_text(json.dumps(report, indent=2))
        _print_audit_summary(report)
        audit_ok = (report["verdict"] == "PASS")
    return 0 if (aborted_reason is None and replay_ok and shots_ok and pose_ok and audit_ok) else 1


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

    tag = _validate_tag(args.tag or f"autotest_roa_{time.strftime('%Y%m%d_%H%M%S')}")
    out_dir = Path(args.out_dir) if args.out_dir else (DEFAULT_OUT_BASE / tag)
    _prepare_host_out_dir(out_dir)

    run_nonce = uuid.uuid4().hex[:8]
    run_id = f"{tag}_{run_nonce}"
    save_copy_rel = f"files/_autotest_{run_id}"
    src_save_rel = _validate_scratch_save_copy(save_name, save_copy_rel)
    dbg_dev = f"{FILES_EXT}/_autotest_{run_id}"
    tmp_dir = f"/data/local/tmp/totk_{run_id}"
    extra_tokens = validate_extra_env(args.extra_env)
    revz = args.revz if args.revz is not None else "1"
    fps_mode = args.fps_mode if args.fps_mode is not None else 1
    replay_src = _validate_device_path_arg(
        args.replay_file or f"{FILES_EXT}/big_1731/guided.txt",
        label="replay-file",
    )
    owner_token: str | None = None
    owned_dbg_dir: str | None = None
    owned_tmp_paths: tuple[str, ...] = ()
    app_launched = False

    try:
        src_save_rel, owner_token = _prepare_scratch_save_copy(dev, save_name, save_copy_rel)
        owned_dbg_dir, owned_tmp_paths = _prepare_owned_device_dirs(dev, dbg_dev, owner_token, tmp_dir=tmp_dir)
        dev.sh(f"head -n 7428 {shlex.quote(replay_src)} > {dbg_dev}/guided.txt")
        dev.sh(f"rm -f {FILES_EXT}/totkrecomp.log")

        env_parts = [
            "LARECOMP_NO_LAUNCHER=1",
            f"LARECOMP_SAVE_DIR={FILES_INT}/_autotest_{run_id}",
            f"LARECOMP_SETTINGS={FILES_INT}/_autotest_{run_id}/totkrecompandroid.ini",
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
if am start -n "{ACTIVITY}" --es env '{env_str}' >/dev/null; then touch "{tmp_dir}/started"; else touch "{tmp_dir}/stop"; fi
{rec_block}
deadline=$(( $(date +%s) + {args.timeout} ))
while [ ! -e "{tmp_dir}/stop" ]; do
    bat=$(dumpsys battery | awk '/temperature:/{{print $2;exit}}')
    skin=$(dumpsys thermalservice | sed -n 's/.*mValue=\\([0-9.]*\\).*mName=SKIN,.*/\\1/p' | sort -nr | head -1)
    soc=$(dumpsys thermalservice | sed -n 's/.*mValue=\\([0-9.]*\\).*mName=SOC,.*/\\1/p' | sort -nr | head -1)
    echo "$(date +%H:%M:%S) bat_deci=$bat skin=$skin soc=$soc" >> "{tmp_dir}/thermal.txt"
    if [ "$(date +%s)" -ge "$deadline" ]; then echo timeout >> "{tmp_dir}/thermal.txt"; touch "{tmp_dir}/stop"; break; fi
    if [ -z "$bat" ] || [ -z "$skin" ] || ! awk -v b="$bat" -v s="$skin" 'BEGIN{{exit !(b<430 && s<47)}}'; then
        echo thermal_stop >> "{tmp_dir}/thermal.txt"; touch "{tmp_dir}/stop"; break
    fi
    if [ "$(pidof "{PKG}")" ] && grep -Fq "{dbg_dev}/guided.txt" "{FILES_EXT}/totkrecomp.log" 2>/dev/null && grep -Fq "[input] replay finished" "{FILES_EXT}/totkrecomp.log" 2>/dev/null; then
        touch "{tmp_dir}/stop"; break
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
if [ -f "{tmp_dir}/started" ]; then am force-stop "{PKG}" >/dev/null 2>&1 || true; fi
touch "{tmp_dir}/done"
"""
        )
        dev.push(dev_sh, f"{tmp_dir}.sh")
        print(f"[visual-roa] running save={save_name} revz={revz} fps_mode={fps_mode} tag={tag}...", flush=True)
        try:
            if hasattr(dev, "run_device_script"):
                dev.run_device_script(f"{tmp_dir}.sh", tmp_dir, args.timeout)
            else:
                dev.sh(f"sh {tmp_dir}.sh")
        except Exception:
            if dev.sh(
                f"test -f {shlex.quote(tmp_dir)}/started && test ! -f {shlex.quote(tmp_dir)}/done && echo 1 || true",
                check=False,
            ) == "1":
                app_launched = True
            raise
        dev.pull(f"{FILES_EXT}/totkrecomp.log", out_dir / "game.log")
        dev.pull(f"{tmp_dir}/.", out_dir)
    finally:
        _finalize_device_run(
            dev, save_name, before_hashes, save_copy_rel, owned_dbg_dir,
            owned_tmp_paths=owned_tmp_paths,
            source_save_rel=src_save_rel,
            owner_token=owner_token,
            keep_files=args.keep_device_files,
            app_launched=app_launched,
        )

    log_txt = (out_dir / "game.log").read_text(errors="replace")
    fd_r = _parse_game_log_fd(out_dir / "game.log")
    replay_ok = ("[input] replay finished at frame" in log_txt) and (len(fd_r["world_frames"]) >= 3000)
    thermal_ok, thermal_err = _check_device_thermal_file(out_dir / "thermal.txt")
    print(f"[visual-roa] replay_ok={replay_ok} world_frames={len(fd_r['world_frames'])} thermal_ok={thermal_ok} ({thermal_err or 'OK'})")

    audit_ok = True
    if not args.skip_video:
        report = scan_full_video_pulses(out_dir, screenshot_dir=out_dir / "audit_pngs")
        (out_dir / "audit_video.json").write_text(json.dumps(report, indent=2))
        _print_audit_summary(report)
        audit_ok = (report["verdict"] == "PASS")
    return 0 if (replay_ok and thermal_ok and audit_ok) else 1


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

    safe_save_tag = re.sub(r"[^A-Za-z0-9_.-]+", "_", save_name).strip("_") or "save"
    tag = _validate_tag(args.tag or f"perf60_{safe_save_tag[:32]}_{time.strftime('%Y%m%d_%H%M%S')}")
    out_dir = Path(args.out_dir) if args.out_dir else (DEFAULT_OUT_BASE / tag)
    _prepare_host_out_dir(out_dir)

    run_nonce = uuid.uuid4().hex[:8]
    run_id = f"{tag}_{run_nonce}"
    save_copy_rel = f"files/_autotest_{run_id}"
    src_save_rel = _validate_scratch_save_copy(save_name, save_copy_rel)
    dbg_dev = f"{FILES_EXT}/_autotest_{run_id}"
    clock_dev = f"{dbg_dev}/clock.tsv"
    input_seq = "240:A:5,330:A:5,420:A:5,510:A:5,600:A:5,690:A:5,780:A:5"

    env_parts = [
        "LARECOMP_NO_LAUNCHER=1",
        f"LARECOMP_SAVE_DIR={FILES_INT}/_autotest_{run_id}",
        f"LARECOMP_SETTINGS={FILES_INT}/_autotest_{run_id}/totkrecompandroid.ini",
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
    owner_token: str | None = None
    owned_dbg_dir: str | None = None
    app_launched = False
    try:
        src_save_rel, owner_token = _prepare_scratch_save_copy(dev, save_name, save_copy_rel)
        owned_dbg_dir, _ = _prepare_owned_device_dirs(dev, dbg_dev, owner_token)
        dev.sh(f"rm -f {FILES_EXT}/totkrecomp.log")
        dev.sh("input keyevent KEYCODE_WAKEUP >/dev/null 2>&1 || true")
        dev.sh(f"am start -n {ACTIVITY} --es env {shlex.quote(env_str)} >/dev/null")
        app_launched = True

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
        app_launched = False
        dev.pull(f"{FILES_EXT}/totkrecomp.log", out_dir / "game.log")
        has_clock = dev.sh(f"test -s {clock_dev} && echo OK || true", check=False)
        if has_clock == "OK":
            dev.pull(clock_dev, out_dir / "clock.tsv")
    finally:
        _finalize_device_run(
            dev, save_name, before_hashes, save_copy_rel, owned_dbg_dir,
            source_save_rel=src_save_rel,
            owner_token=owner_token,
            keep_files=args.keep_device_files,
            app_launched=app_launched,
        )

    (out_dir / "telemetry.json").write_text(json.dumps(samples, indent=2))
    log_text = (out_dir / "game.log").read_text(errors="replace")
    vk_rows = parse_vk_windows(log_text)
    warm_vk = [r for r in vk_rows if r["t"] >= args.warmup]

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
                None,
            )
            if warm_idx is not None and (len(rows) - warm_idx) >= 4:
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

    if not aborted_reason:
        if not warm_vk:
            aborted_reason = "no_vk_windows_recorded"
        elif clock_stats is None:
            aborted_reason = "no_clock_measurement_recorded"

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
    return 1 if (aborted_reason or not warm_vk or clock_stats is None) else 0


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

    safe_save_tag = re.sub(r"[^A-Za-z0-9_.-]+", "_", save_name).strip("_") or "save"
    tag = _validate_tag(args.tag or f"soak_{safe_save_tag[:32]}_{time.strftime('%Y%m%d_%H%M%S')}")
    out_dir = Path(args.out_dir) if args.out_dir else (DEFAULT_OUT_BASE / tag)
    _prepare_host_out_dir(out_dir)

    cycle_frames = max(700, int(args.cycle_secs * 30))
    input_spec, end_frame = _build_soak_input(args.cycles, cycle_frames)
    total_timeout = max(60, args.cycles * args.cycle_secs + 60)

    run_nonce = uuid.uuid4().hex[:8]
    run_id = f"{tag}_{run_nonce}"
    save_copy_rel = f"files/_autotest_{run_id}"
    src_save_rel = _validate_scratch_save_copy(save_name, save_copy_rel)
    dbg_dev = f"{FILES_EXT}/_autotest_{run_id}"
    extra_tokens = validate_extra_env(args.extra_env)

    env_parts = [
        "LARECOMP_NO_LAUNCHER=1",
        f"LARECOMP_SAVE_DIR={FILES_INT}/_autotest_{run_id}",
        f"LARECOMP_SETTINGS={FILES_INT}/_autotest_{run_id}/totkrecompandroid.ini",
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
    owner_token: str | None = None
    owned_dbg_dir: str | None = None
    app_launched = False

    try:
        src_save_rel, owner_token = _prepare_scratch_save_copy(dev, save_name, save_copy_rel)
        owned_dbg_dir, _ = _prepare_owned_device_dirs(dev, dbg_dev, owner_token)
        dev.sh(f"rm -f {FILES_EXT}/totkrecomp.log")
        dev.sh("input keyevent KEYCODE_WAKEUP >/dev/null 2>&1 || true")
        dev.sh(f"am start -n {ACTIVITY} --es env {shlex.quote(env_str)} >/dev/null")
        app_launched = True

        pid = None
        for _ in range(40):
            pid = get_pid(dev)
            if pid is not None:
                break
            time.sleep(0.25)
        if pid is None:
            raise RuntimeError("App failed to start (no pidof)")

        t0 = time.monotonic()
        last_frame_advance_t = t0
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
            fr: int | None = None
            if m_f:
                fr = int(m_f.group(1))
                tel["frame"] = fr
                tel["fps"] = float(m_f.group(2))
                tel["skipped"] = int(m_f.group(3))
                if fr > last_frame:
                    last_frame = fr
                    last_frame_advance_t = time.monotonic()
            samples.append(tel)

            # Enforce thermal safety BEFORE checking target-frame completion so thermal violations never exit 0.
            ok, msg = check_thermal_guard(tel, start=False)
            if not ok:
                failure = f"thermal abort at t={elapsed:.1f}s: {msg}"
                break

            if (time.monotonic() - last_frame_advance_t) > 45.0:
                failure = f"hang detected: no frame advance past {last_frame} for >45s"
                break

            if fr is not None and fr >= end_frame + 60:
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
        app_launched = False
        dev.pull(f"{FILES_EXT}/totkrecomp.log", out_dir / "game.log")
    finally:
        _finalize_device_run(
            dev, save_name, before_hashes, save_copy_rel, owned_dbg_dir,
            source_save_rel=src_save_rel,
            owner_token=owner_token,
            keep_files=args.keep_device_files,
            app_launched=app_launched,
        )

    log_txt = (out_dir / "game.log").read_text(errors="replace")
    crashes = sum(1 for ln in log_txt.splitlines() if "Fatal signal" in ln or "FATAL" in ln)
    if crashes and not failure:
        failure = f"detected {crashes} FATAL/Fatal signal lines in log"

    vk_rows = parse_vk_windows(log_txt)
    if not failure:
        if last_frame < 0:
            failure = "no_frames_parsed"
        elif not vk_rows:
            failure = "no_vk_windows_parsed"
        elif last_frame < end_frame + 60:
            failure = f"soak_incomplete: reached frame {last_frame} < target {end_frame + 60}"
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
# Subcommands: pull-journey & visual-journey (Live User Journey Recording & Replay)
# ---------------------------------------------------------------------------

def _coalesce_frame_spans(indices: list[int], max_gap: int = 5) -> list[list[int]]:
    if not indices:
        return []
    spans: list[list[int]] = [[indices[0], indices[0]]]
    for idx in indices[1:]:
        if idx <= spans[-1][1] + max_gap:
            spans[-1][1] = idx
        else:
            spans.append([idx, idx])
    return spans


def parse_journey_trace(trace_path: Path, *, strict: bool = False) -> dict:
    """Parse and validate a 13-column `# totk_input v2` guided journey trace (or 7-column fallback)."""
    if not trace_path.is_file():
        raise FileNotFoundError(f"Journey trace not found: {trace_path}")
    raw_bytes = trace_path.read_bytes()
    trace_sha256 = hashlib.sha256(raw_bytes).hexdigest()
    lines = raw_bytes.decode("utf-8", errors="replace").splitlines()

    header_line = ""
    for ln in lines:
        s = ln.strip()
        if s:
            header_line = s
            break
    if not header_line.startswith("# totk_input v2"):
        raise ValueError(f"Invalid journey trace header (expected '# totk_input v2...'): {header_line!r}")

    # Switch button bits from runtime/hle/input.c:22-25
    BTN_Y = 1 << 3
    BTN_R = 1 << 7
    BTN_ZL = 1 << 8
    BTN_ZR = 1 << 9
    BTN_PLUS = 1 << 10
    BTN_MINUS = 1 << 11
    BTN_LEFT = 1 << 12
    BTN_UP = 1 << 13
    BTN_RIGHT = 1 << 14

    frames = 0
    invalid_rows = 0
    guided_camera_frames = 0
    first_ms: int | None = None
    last_ms: int | None = None
    surface_idx: list[int] = []
    depths_idx: list[int] = []
    sky_idx: list[int] = []
    min_at_y: float | None = None
    max_at_y: float | None = None

    prev_b = 0
    plus_presses = 0
    minus_presses = 0
    quick_menu_presses = 0
    combat_counts = {"y": 0, "r": 0, "zl": 0, "zr": 0}

    for ln in lines:
        s = ln.strip()
        if not s or s.startswith("#"):
            continue
        cols = s.split()
        if len(cols) not in (7, 13):
            invalid_rows += 1
            continue
        try:
            ms = int(cols[0])
            b = int(cols[1], 16)
            _lx, _ly, _rx, _ry = int(cols[2]), int(cols[3]), int(cols[4]), int(cols[5])
            _dt = float(cols[6])
            if not math.isfinite(_dt):
                raise ValueError("non-finite dt")
            at_x = at_y = at_z = dir_x = dir_y = dir_z = 0.0
            has_13 = (len(cols) == 13)
            if has_13:
                at_x, at_y, at_z = float(cols[7]), float(cols[8]), float(cols[9])
                dir_x, dir_y, dir_z = float(cols[10]), float(cols[11]), float(cols[12])
                if not all(math.isfinite(v) for v in (at_x, at_y, at_z, dir_x, dir_y, dir_z)):
                    raise ValueError("non-finite camera vector")
        except ValueError:
            invalid_rows += 1
            continue

        f_idx = frames
        frames += 1
        if first_ms is None:
            first_ms = ms
        last_ms = ms

        rising = b & ~prev_b
        if rising & BTN_PLUS:
            plus_presses += 1
        if rising & BTN_MINUS:
            minus_presses += 1
        if rising & (BTN_LEFT | BTN_UP | BTN_RIGHT):
            quick_menu_presses += 1
        if rising & BTN_Y:
            combat_counts["y"] += 1
        if rising & BTN_R:
            combat_counts["r"] += 1
        if rising & BTN_ZL:
            combat_counts["zl"] += 1
        if rising & BTN_ZR:
            combat_counts["zr"] += 1
        prev_b = b

        if has_13 and math.hypot(dir_x, dir_z) >= 0.08:
            guided_camera_frames += 1
            if min_at_y is None or at_y < min_at_y:
                min_at_y = at_y
            if max_at_y is None or at_y > max_at_y:
                max_at_y = at_y
            if at_y < -100.0:
                depths_idx.append(f_idx)
            elif at_y > 400.0:
                sky_idx.append(f_idx)
            else:
                surface_idx.append(f_idx)

    if strict and (frames == 0 or invalid_rows > 0):
        raise ValueError(f"Journey trace validation failed: frames={frames}, invalid_rows={invalid_rows}")

    if first_ms is not None and last_ms is not None and last_ms > first_ms:
        duration_s = round((last_ms - first_ms) / 1000.0, 2)
    else:
        duration_s = round(frames / 30.0, 2)

    return {
        "trace_path": str(trace_path),
        "trace_sha256": trace_sha256,
        "header": header_line,
        "frames": frames,
        "duration_s": duration_s,
        "guided_camera_frames": guided_camera_frames,
        "invalid_rows": invalid_rows,
        "min_at_y": round(min_at_y, 2) if min_at_y is not None else None,
        "max_at_y": round(max_at_y, 2) if max_at_y is not None else None,
        "regions": {
            "surface": {
                "frames": len(surface_idx),
                "spans": _coalesce_frame_spans(surface_idx),
            },
            "depths": {
                "frames": len(depths_idx),
                "spans": _coalesce_frame_spans(depths_idx),
            },
            "sky": {
                "frames": len(sky_idx),
                "spans": _coalesce_frame_spans(sky_idx),
            },
        },
        "menu_opens": {
            "total": plus_presses + minus_presses,
            "plus": plus_presses,
            "minus": minus_presses,
            "quick_menu": quick_menu_presses,
        },
        "combat_presses": {
            "total": sum(combat_counts.values()),
            **combat_counts,
        },
    }


def cmd_pull_journey(args: argparse.Namespace) -> int:
    """Pull live user journey trace & game.log from device and validate/summarize coverage."""
    dev = discover_findx8(args.serial)
    rec_dev = _validate_device_path_arg(
        args.record_file or f"{FILES_EXT}/user_journey_record.txt",
        label="record-file",
    )
    out_dir = Path(args.out_dir) if args.out_dir else (DEFAULT_OUT_BASE / "user_journey_bundle")
    out_dir.mkdir(parents=True, exist_ok=True)

    trace_local = out_dir / "user_journey_record.txt"
    log_local = out_dir / "totkrecomp.log"
    dev.pull(rec_dev, trace_local)
    dev.pull(f"{FILES_EXT}/totkrecomp.log", log_local)

    summary = parse_journey_trace(trace_local, strict=False)
    summary["device_record_path"] = rec_dev
    summary["log_path"] = str(log_local)
    summary["log_bytes"] = log_local.stat().st_size if log_local.is_file() else 0
    (out_dir / "journey_summary.json").write_text(json.dumps(summary, indent=2))
    print(json.dumps(summary, indent=2))
    return 0 if (summary["frames"] > 0 and summary["invalid_rows"] == 0) else 1


_DEFAULT_SURFACE_BOOT_INPUT = "240:A:5,330:A:5,420:A:5,510:A:5,600:A:5,690:A:5,780:A:5"


def _validate_boot_input(boot_input: str) -> str:
    """Validate optional LARECOMP_INPUT boot sequence (empty or strict comma-separated `frame:BTN:dur` tokens)."""
    if boot_input == "":
        return ""
    if (
        boot_input != boot_input.strip()
        or "LARECOMP_" in boot_input.upper()
        or "=" in boot_input
        or re.search(r"['\"`$;&|<>\\\s\x00-\x1f\x7f]", boot_input)
        or not re.fullmatch(r"\d+:[A-Za-z0-9_]+:\d+(?:,\d+:[A-Za-z0-9_]+:\d+)*", boot_input)
    ):
        raise ValueError(f"Unsafe or malformed --boot-input: {boot_input!r}")
    return boot_input


def cmd_visual_journey(args: argparse.Namespace) -> int:
    """Deterministically replay a pulled user journey trace against scratch save & run full-video audit."""
    boot_input = _validate_boot_input(
        _DEFAULT_SURFACE_BOOT_INPUT if getattr(args, "boot_input", None) is None else str(args.boot_input)
    )
    start_frame = int(getattr(args, "start_frame", 1520))
    if start_frame < 1:
        raise ValueError(f"Invalid --start-frame (must be >= 1): {start_frame}")
    anchor_world = str(getattr(args, "anchor_world", "1"))
    if anchor_world not in ("0", "1"):
        raise ValueError(f"Invalid --anchor-world (must be '0' or '1'): {anchor_world!r}")
    extra_tokens = validate_extra_env(args.extra_env)

    trace_path = Path(args.trace) if args.trace else (DEFAULT_OUT_BASE / "user_journey_bundle/user_journey_record.txt")
    journey_meta = parse_journey_trace(trace_path, strict=True)
    n_samples = int(journey_meta["frames"])

    dev = discover_findx8(args.serial)
    assert_app_stopped(dev)
    save_name = args.save
    before_hashes = snapshot_protected_hashes(dev, save_name)
    ensure_start_thermal(dev, cool_wait=args.cool_wait)

    if args.hotlib:
        deploy_hotlib(dev, Path(args.hotlib))

    tag = _validate_tag(args.tag or f"visual_journey_{time.strftime('%Y%m%d_%H%M%S')}")
    out_dir = Path(args.out_dir) if args.out_dir else (DEFAULT_OUT_BASE / tag)
    _prepare_host_out_dir(out_dir)

    run_nonce = uuid.uuid4().hex[:8]
    run_id = f"{tag}_{run_nonce}"
    save_copy_rel = f"files/_autotest_{run_id}"
    src_save_rel = _validate_scratch_save_copy(save_name, save_copy_rel)
    dbg_dev = f"{FILES_EXT}/_autotest_{run_id}"
    tmp_dir = f"/data/local/tmp/totk_{run_id}"
    timeout_s = args.timeout if args.timeout is not None else max(300, int(journey_meta["duration_s"] * 2.0 + 180))

    owner_token: str | None = None
    owned_dbg_dir: str | None = None
    owned_tmp_paths: tuple[str, ...] = ()
    app_launched = False

    try:
        src_save_rel, owner_token = _prepare_scratch_save_copy(dev, save_name, save_copy_rel)
        owned_dbg_dir, owned_tmp_paths = _prepare_owned_device_dirs(dev, dbg_dev, owner_token, tmp_dir=tmp_dir)
        dev.push(trace_path, f"{dbg_dev}/journey.txt")
        dev.sh(f"rm -f {FILES_EXT}/totkrecomp.log")

        env_parts = [
            "LARECOMP_NO_LAUNCHER=1",
            f"LARECOMP_SAVE_DIR={FILES_INT}/_autotest_{run_id}",
            f"LARECOMP_SETTINGS={FILES_INT}/_autotest_{run_id}/totkrecompandroid.ini",
        ]
        if boot_input:
            env_parts.append(f"LARECOMP_INPUT={boot_input}")
        env_parts.extend([
            "LARECOMP_NO_USER_INPUT=1",
            f"LARECOMP_INPUT_REPLAY={dbg_dev}/journey.txt",
            "LARECOMP_INPUT_FRAME_SYNC=1",
            "LARECOMP_INPUT_GUIDE=1",
            f"LARECOMP_INPUT_START_FRAME={start_frame}",
            f"LARECOMP_INPUT_ANCHOR_WORLD={anchor_world}",
            "LARECOMP_TOUCH_DIRECT=0",
            "LARECOMP_MOTION_TEST=0,0,0",
            "LARECOMP_FRAME_STAMP=1",
            "LARECOMP_LOG_FRAMEDRAWS=1",
            "LARECOMP_NEAR_LOG=1",
            "LARECOMP_LOG_PACE=1",
            "LARECOMP_NATIVE=1",
            "LARECOMP_WIDESCREEN=1",
            "LARECOMP_NEAR_MIN=0",
            "LARECOMP_LSFG=0",
            "LARECOMP_GAME_FXAA=0",
            "LARECOMP_VRS=0",
            "LARECOMP_SHADOW_RES=0",
            "LARECOMP_THERMAL_RES=0",
            f"LARECOMP_DEBUG_DIR={dbg_dev}",
        ])
        if args.revz is not None:
            env_parts.append(f"LARECOMP_REVZ={args.revz}")
        if args.fps_mode is not None:
            env_parts.append(f"LARECOMP_FORCE_FPS_MODE={args.fps_mode}")
        env_parts.extend(extra_tokens)
        env_str = ",".join(env_parts)

        rec_block = ""
        if not args.skip_video:
            rec_block = f"""
(
    while [ ! -e "{tmp_dir}/stop" ]; do
        if grep -Fq "{dbg_dev}/journey.txt" "{FILES_EXT}/totkrecomp.log" 2>/dev/null && tail -1000 "{FILES_EXT}/totkrecomp.log" | grep -Eq '\\[fd\\] f=[0-9]+ '; then break; fi
        sleep 1
    done
    n=0
    while [ ! -e "{tmp_dir}/stop" ]; do
        n=$((n+1))
        name=$(printf 'part%04d' "$n")
        date "+%T $name" >> "{tmp_dir}/parts.txt"
        screenrecord --size 1920x864 --bit-rate 12000000 --time-limit 170 "{tmp_dir}/$name.mp4" &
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
if am start -n "{ACTIVITY}" --es env '{env_str}' >/dev/null; then touch "{tmp_dir}/started"; else touch "{tmp_dir}/stop"; fi
{rec_block}
deadline=$(( $(date +%s) + {timeout_s} ))
while [ ! -e "{tmp_dir}/stop" ]; do
    bat=$(dumpsys battery | awk '/temperature:/{{print $2;exit}}')
    skin=$(dumpsys thermalservice | sed -n 's/.*mValue=\\([0-9.]*\\).*mName=SKIN,.*/\\1/p' | sort -nr | head -1)
    soc=$(dumpsys thermalservice | sed -n 's/.*mValue=\\([0-9.]*\\).*mName=SOC,.*/\\1/p' | sort -nr | head -1)
    echo "$(date +%H:%M:%S) bat_deci=$bat skin=$skin soc=$soc" >> "{tmp_dir}/thermal.txt"
    if [ "$(date +%s)" -ge "$deadline" ]; then echo timeout >> "{tmp_dir}/thermal.txt"; touch "{tmp_dir}/stop"; break; fi
    if [ -z "$bat" ] || [ -z "$skin" ] || ! awk -v b="$bat" -v s="$skin" 'BEGIN{{exit !(b<430 && s<47)}}'; then
        echo thermal_stop >> "{tmp_dir}/thermal.txt"; touch "{tmp_dir}/stop"; break
    fi
    if [ "$(pidof "{PKG}")" ] && grep -Fq "{dbg_dev}/journey.txt" "{FILES_EXT}/totkrecomp.log" 2>/dev/null && grep -Fq "[input] replay finished" "{FILES_EXT}/totkrecomp.log" 2>/dev/null; then
        touch "{tmp_dir}/stop"; break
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
if [ -f "{tmp_dir}/started" ]; then am force-stop "{PKG}" >/dev/null 2>&1 || true; fi
touch "{tmp_dir}/done"
"""
        )
        dev.push(dev_sh, f"{tmp_dir}.sh")
        print(
            f"[visual-journey] replaying {n_samples} frames ({journey_meta['duration_s']}s) "
            f"save={save_name} tag={tag}...",
            flush=True,
        )
        try:
            if hasattr(dev, "run_device_script"):
                dev.run_device_script(f"{tmp_dir}.sh", tmp_dir, timeout_s)
            else:
                dev.sh(f"sh {tmp_dir}.sh")
        except Exception:
            if dev.sh(
                f"test -f {shlex.quote(tmp_dir)}/started && test ! -f {shlex.quote(tmp_dir)}/done && echo 1 || true",
                check=False,
            ) == "1":
                app_launched = True
            raise

        dev.pull(f"{FILES_EXT}/totkrecomp.log", out_dir / "game.log")
        dev.pull(f"{tmp_dir}/.", out_dir)
    finally:
        _finalize_device_run(
            dev, save_name, before_hashes, save_copy_rel, owned_dbg_dir,
            owned_tmp_paths=owned_tmp_paths,
            source_save_rel=src_save_rel,
            owner_token=owner_token,
            keep_files=args.keep_device_files,
            app_launched=app_launched,
        )

    log_txt = (out_dir / "game.log").read_text(errors="replace")
    crashes = sum(1 for ln in log_txt.splitlines() if "Fatal signal" in ln or "FATAL" in ln)
    replay_ok = f"({n_samples} samples" in log_txt and "[input] replay finished at frame" in log_txt
    thermal_ok, thermal_err = _check_device_thermal_file(out_dir / "thermal.txt")
    print(
        f"[visual-journey] replay_ok={replay_ok} samples={n_samples} crashes={crashes} "
        f"thermal_ok={thermal_ok} ({thermal_err or 'OK'})"
    )

    audit_ok = True
    if not args.skip_video:
        report = scan_full_video_pulses(
            out_dir,
            screenshot_dir=out_dir / "audit_pngs",
            expect_menu=False,
            require_tower_rois=False,
            dynamic_menu_windows=True,
        )
        report["journey_summary"] = journey_meta
        report["crashes"] = crashes
        if crashes > 0:
            report["fail_reasons"].append(f"crashes={crashes}")
            report["verdict"] = "FAIL"
        (out_dir / "audit_video.json").write_text(json.dumps(report, indent=2))
        _print_audit_summary(report)
        audit_ok = (report["verdict"] == "PASS")
    else:
        fd_info = _parse_game_log_fd(out_dir / "game.log")
        sev = [r for r in fd_info["post_warmup_skip_frames"] if r["skipped"] >= 25]
        audit_ok = (fd_info["eviction_count"] == 0) and (len(sev) == 0) and (crashes == 0)
        print(f"[visual-journey] log-only audit: evictions={fd_info['eviction_count']} severe_skips={len(sev)} crashes={crashes}")
    return 0 if (replay_ok and thermal_ok and crashes == 0 and audit_ok) else 1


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
    p_aud.add_argument("--expect-menu", action="store_true", help="Require >=30 checked Weapon Menu frames and valid icons.tar")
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

    p_pj = sub.add_parser("pull-journey", help="Pull live user journey trace & game.log and summarize coverage")
    p_pj.add_argument("--serial", help="ADB serial (auto-discovers OPPO Find X8 if omitted)")
    p_pj.add_argument(
        "--record-file",
        help="Device path to recorded trace (default: /sdcard/Android/data/com.totkrecompandroid.dev/files/user_journey_record.txt)",
    )
    p_pj.add_argument("--out-dir", help="Host output bundle directory (default: android/out/autotest/user_journey_bundle)")
    p_pj.set_defaults(func=cmd_pull_journey)

    p_vj = sub.add_parser("visual-journey", help="Replay pulled user journey trace against scratch save & run full-video audit")
    _add_device_common_args(p_vj)
    p_vj.add_argument(
        "--trace",
        help="Host path to user_journey_record.txt (default: android/out/autotest/user_journey_bundle/user_journey_record.txt)",
    )
    p_vj.add_argument(
        "--save",
        default="v89_hn_surface_1796348838",
        help="Source save dir under files/ (default: v89_hn_surface_1796348838)",
    )
    p_vj.add_argument(
        "--boot-input",
        default=_DEFAULT_SURFACE_BOOT_INPUT,
        help="Optional LARECOMP_INPUT boot sequence to load save (pass '' for Title-Screen-origin traces)",
    )
    p_vj.add_argument(
        "--start-frame",
        type=int,
        default=1520,
        help="LARECOMP_INPUT_START_FRAME for journey replay (default: 1520)",
    )
    p_vj.add_argument(
        "--anchor-world",
        choices=("0", "1"),
        default="1",
        help="LARECOMP_INPUT_ANCHOR_WORLD for journey replay (default: 1)",
    )
    p_vj.add_argument("--revz", choices=("0", "1"), help="Optional LARECOMP_REVZ override")
    p_vj.add_argument("--fps-mode", type=int, help="Optional LARECOMP_FORCE_FPS_MODE override")
    p_vj.add_argument("--timeout", type=int, help="Optional max device run timeout seconds (auto-scaled from trace if omitted)")
    p_vj.add_argument("--skip-video", action="store_true", help="Skip screenrecord & pulse scan")
    p_vj.set_defaults(func=cmd_visual_journey)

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
