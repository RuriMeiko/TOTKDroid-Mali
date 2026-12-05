#!/usr/bin/env python3
"""Host regression tests for tools/findx8_autotest.py safety, GPU fallback, and shimmer gates."""

from __future__ import annotations

import argparse
import base64
import fcntl
import io
import json
import os
from pathlib import Path
import subprocess as sp
import sys
import tarfile
import tempfile
import threading
import time
import unittest
from unittest import mock

import numpy as np
from PIL import Image

REPO_ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO_ROOT / "tools"))
import findx8_autotest as fa  # noqa: E402


def _make_stamped_frame(width: int, height: int, frame_no: int, rgb: tuple[int, int, int] = (90, 100, 110)) -> np.ndarray:
    im = np.zeros((height, width, 3), dtype=np.uint8)
    im[:, :] = rgb
    scale = height / 216.0
    xy = (2.6 * scale + (np.arange(18) + 0.5) * 32.0 * height / 1256.0).astype(int)
    y0 = max(0, int(round(2 * scale)))
    y1 = max(y0 + 1, int(round(4 * scale)))
    bits = [1] + [(frame_no >> j) & 1 for j in range(16)] + [0]
    for x, bit in zip(xy, bits):
        val = 255 if bit else 0
        im[y0:y1, max(0, x - 1):min(width, x + 2), :] = val
    return im


def test_p0_save_and_tmp_cleanup_safety() -> None:
    # 1. Tag validation (including perf60/soak paths)
    for bad_tag in ("", "..", "a/b", "bad;rm", "x" * 65):
        try:
            fa._validate_tag(bad_tag)
            raise AssertionError(f"Expected ValueError for tag {bad_tag!r}")
        except ValueError:
            pass
    assert fa._validate_tag("v90e_tower_rz1") == "v90e_tower_rz1"

    # 2. --extra-env must enforce strict allowlist across commas AND whitespace, blocking all file-write/save envs
    for bad_env in (
        "LARECOMP_SAVE_DIR=/data/user/0/foo/files/real",
        "LARECOMP_SAVE_PATH=x",
        "LARECOMP_SETTINGS=1",
        "LARECOMP_INPUT_RECORD=/data/user/0/foo/files/totkrecompandroid.ini",
        "LARECOMP_DEBUG_DIR=/data/real",
        "LARECOMP_SAVE_MSL=1",
        "LARECOMP_FOO=2",
        "LARECOMP_REVZ=0 LARECOMP_SAVE_DIR=/data/real",
        "LARECOMP_REVZ=0\tLARECOMP_SETTINGS=1",
        "LARECOMP_REVZ=0\nLARECOMP_INPUT_RECORD=x",
        "LARECOMP_REVZ=0;rm -rf /",
        "LARECOMP_REVZ='1'",
        "LARECOMP_REVZ=/etc/passwd",
        "=noname",
    ):
        try:
            fa.validate_extra_env(bad_env)
            raise AssertionError(f"Expected ValueError for extra_env {bad_env!r}")
        except ValueError:
            pass
    assert fa.validate_extra_env("LARECOMP_GPUPROF_AT=1500,1750, LARECOMP_REVZ=0") == [
        "LARECOMP_GPUPROF_AT=1500", "1750", "LARECOMP_REVZ=0",
    ]
    # Gate 1f allowlist verification: real runtime knobs accepted, bogus/stale names rejected
    assert fa.validate_extra_env(
        "LARECOMP_SMART_60_PACE=1,LARECOMP_TERRAIN_TILE_SYNC=1,LARECOMP_VK_FB_FETCH=1,LARECOMP_VK_RASTER_ORDER=2"
    ) == [
        "LARECOMP_SMART_60_PACE=1",
        "LARECOMP_TERRAIN_TILE_SYNC=1",
        "LARECOMP_VK_FB_FETCH=1",
        "LARECOMP_VK_RASTER_ORDER=2",
    ]
    for fake_key in ("LARECOMP_MALI_SMART60=1", "LARECOMP_MALI_ROAA=1", "LARECOMP_MALI_FB_FETCH=1"):
        try:
            fa.validate_extra_env(fake_key)
            raise AssertionError(f"Expected ValueError for non-existent runtime key {fake_key!r}")
        except ValueError:
            pass
    # Gate 1g Add-P2-allowlist: lowercase validated key MUST be canonicalized to uppercase!
    assert fa.validate_extra_env("larecomp_smart_60_pace=0, larecomp_revz=1") == [
        "LARECOMP_SMART_60_PACE=0",
        "LARECOMP_REVZ=1",
    ]
    # v90l allowlist additions: texture sharpness & nofrag-fast A/B knobs
    assert fa.validate_extra_env(
        "LARECOMP_BCN_ASTC=0,LARECOMP_BC1_ASTC=0,LARECOMP_MIN_ANISO=8,LARECOMP_SCENE_FXAA=0,"
        "LARECOMP_VK_NOFRAG_FAST=1,LARECOMP_THERMAL_STEP=0,LARECOMP_FEEDBACK_SELF_ALL_COPY=0"
    ) == [
        "LARECOMP_BCN_ASTC=0",
        "LARECOMP_BC1_ASTC=0",
        "LARECOMP_MIN_ANISO=8",
        "LARECOMP_SCENE_FXAA=0",
        "LARECOMP_VK_NOFRAG_FAST=1",
        "LARECOMP_THERMAL_STEP=0",
        "LARECOMP_FEEDBACK_SELF_ALL_COPY=0",
    ]
    # Gate 1g P0-5: _sanitize_scratch_ini_text strips isolation-breaking driver_env entries while keeping driver flags
    dirty_ini = (
        "frame_rate = 60\n"
        "driver_env = TU_DEBUG=nolrz,sysmem LARECOMP_SETTINGS=/sdcard/evil.ini,LARECOMP_SAVE_DIR=/bad LARECOMP_DATA_ROOT=/bad;FD_DEV=1\n"
        "upscaler = sgsr1\n"
    )
    clean_ini = fa._sanitize_scratch_ini_text(dirty_ini)
    assert "TU_DEBUG=nolrz,sysmem" in clean_ini and "FD_DEV=1" in clean_ini and "frame_rate = 60" in clean_ini
    assert "LARECOMP_SETTINGS" not in clean_ini and "LARECOMP_SAVE_DIR" not in clean_ini and "LARECOMP_DATA_ROOT" not in clean_ini

    # 2b. --replay-file path validation (Gate 1d P0-5: reject spaces, commas, traversal, shell chars)
    for bad_rp in (
        "/sdcard/a.txt LARECOMP_SAVE_DIR=/data/real",
        "/sdcard/a.txt,LARECOMP_SETTINGS=1",
        "/sdcard/../files/save",
        "/sdcard/a.txt;id",
        "",
    ):
        try:
            fa._validate_device_path_arg(bad_rp, label="replay-file")
            raise AssertionError(f"Expected ValueError for replay-file {bad_rp!r}")
        except ValueError:
            pass
    assert fa._validate_device_path_arg("/sdcard/Android/data/pkg/files/water-dive-v89.txt", label="replay-file").endswith("water-dive-v89.txt")

    # 3. Identical / unsafe lexical save paths rejected
    for bad_save, bad_copy in [
        ("_autotest_foo", "files/_autotest_foo"),
        ("../escape", "files/_autotest_foo"),
        ("a/b", "files/_autotest_foo"),
        ("real_save", "files/real_save"),
    ]:
        try:
            fa._validate_scratch_save_copy(bad_save, bad_copy)
            raise AssertionError(f"Expected ValueError for {(bad_save, bad_copy)}")
        except ValueError:
            pass

    # 4. Pre-existing scratch dir, canonical symlink collision, nested symlinks, failed readlink, and partial copy cleanup
    HEX64_A = "a" * 64
    HEX64_B = "b" * 64

    class FakeDev:
        def __init__(
            self,
            *,
            exists_reply: str = "FREE",
            src_real: str = "/data/files/real_save",
            src_links: str = "",
            fail_cp: bool = False,
            fail_touch: bool = False,
            ini_int_after: str = "ABSENT",
        ) -> None:
            self.cmds: list[str] = []
            self.exists_reply = exists_reply
            self.src_real = src_real
            self.src_links = src_links
            self.fail_cp = fail_cp
            self.fail_touch = fail_touch
            self.ini_int_state = "__ABSENT__"
            self.ini_int_after = ini_int_after
            self.fail_ini_read = False
            self.manifest_override: str | None = None
            self.ext_ini_body: str | None = None
            self.int_ini_body: str | None = None
            self.written_scratch_ini: str | None = None

        def sh(self, cmd: str, check: bool = True) -> str:
            self.cmds.append(cmd)
            if "echo EXISTS || echo FREE" in cmd:
                return self.exists_reply
            if "readlink -f \"$1\"" in cmd:
                return self.src_real
            if "readlink -f files " in cmd:
                return "/data/files"
            if "__INI_FOUND__" in cmd:
                if fa.FILES_EXT in cmd:
                    return f"__INI_FOUND__\n{self.ext_ini_body}" if self.ext_ini_body is not None else "__INI_NONE__\n"
                return f"__INI_FOUND__\n{self.int_ini_body}" if self.int_ini_body is not None else "__INI_NONE__\n"
            if "base64 -d > \"$2/totkrecompandroid.ini\"" in cmd:
                # Extract base64 payload passed as $1 after ` _ `
                parts_sh = cmd.split(" _ ", 1)[1].split()
                b64_tok = parts_sh[0].strip("'")
                self.written_scratch_ini = base64.b64decode(b64_tok).decode("utf-8")
                return ""
            if "sha256sum" in cmd and "find " in cmd:
                if self.manifest_override is not None:
                    return self.manifest_override
                return f"F {HEX64_A}  files/real_save/save_0/slot_00/progress.sav\n__MANIFEST_OK__\n"
            if "-type l" in cmd and "files/_autotest_" not in cmd:
                return self.src_links
            if "touch " in cmd and ".autotest_owner_" in cmd and self.fail_touch:
                raise RuntimeError("simulated touch EACCES")
            if "cp -RL" in cmd and self.fail_cp:
                raise RuntimeError("simulated cp -RL ENOSPC")
            if "_ files/totkrecompandroid.ini" in cmd and "sha256sum" in cmd:
                return "" if self.fail_ini_read else self.ini_int_state
            if "totkrecompandroid.ini" in cmd and "sha256sum" in cmd:
                return "__ABSENT__"
            return ""

    # Refuse adopting pre-existing dir
    try:
        fa._prepare_scratch_save_copy(FakeDev(exists_reply="EXISTS"), "real_save", "files/_autotest_old")
        raise AssertionError("Expected RuntimeError when adopting pre-existing scratch dir")
    except RuntimeError:
        pass

    # Refuse symlink aliasing files/_autotest_tag
    try:
        fa._prepare_scratch_save_copy(
            FakeDev(exists_reply="FREE", src_real="/data/files/_autotest_alias"),
            "link_save",
            "files/_autotest_alias",
        )
        raise AssertionError("Expected RuntimeError on canonical symlink collision")
    except RuntimeError:
        pass

    # Refuse when canonical readlink -f fails (empty)
    try:
        fa._prepare_scratch_save_copy(
            FakeDev(exists_reply="FREE", src_real=""),
            "real_save",
            "files/_autotest_noreal",
        )
        raise AssertionError("Expected RuntimeError when readlink -f fails")
    except RuntimeError:
        pass

    # Refuse nested symlink inside source save (Gate 1c P0-5)
    try:
        fa._prepare_scratch_save_copy(
            FakeDev(exists_reply="FREE", src_links="files/real_save/save_0/slot_00/evil_link"),
            "real_save",
            "files/_autotest_symlink",
        )
        raise AssertionError("Expected RuntimeError on nested symlink in source save")
    except RuntimeError:
        pass

    # Failed cp -RL after marker creation MUST immediately clean up partial scratch dir (Gate 1c P1-13)
    dev_fail_cp = FakeDev(exists_reply="FREE", fail_cp=True)
    try:
        fa._prepare_scratch_save_copy(dev_fail_cp, "real_save", "files/_autotest_partial")
        raise AssertionError("Expected RuntimeError on failed cp -RL")
    except RuntimeError:
        pass
    rm_cmds = [c for c in dev_fail_cp.cmds if "rm -rf" in c and "files/_autotest_partial" in c]
    assert rm_cmds, f"Partial scratch dir was leaked after cp failure: {dev_fail_cp.cmds}"
    assert all("|| echo" not in c for c in rm_cmds), "Cleanup must NOT fall back to lexical paths when readlink fails"

    # Gate 1f P1-12: Failed touch <marker> after mkdir MUST immediately rmdir newly created scratch dir (no orphan!)
    dev_fail_touch = FakeDev(exists_reply="FREE", fail_touch=True)
    try:
        fa._prepare_scratch_save_copy(dev_fail_touch, "real_save", "files/_autotest_orphan")
        raise AssertionError("Expected RuntimeError on failed marker touch")
    except RuntimeError:
        pass
    assert any("rmdir files/_autotest_orphan" in c for c in dev_fail_touch.cmds), (
        f"Empty scratch dir leaked after marker touch failure: {dev_fail_touch.cmds}"
    )

    # Gate 1f/1g P0-5: Save name with space ("Slot A") uses positional sh -c args cleanly,
    # prefers ACTIVE external INI over stale internal INI, and strips LARECOMP_SETTINGS from driver_env!
    dev_space = FakeDev(exists_reply="FREE", src_real="/data/files/Slot A")
    dev_space.ext_ini_body = "frame_rate = 60\ndriver_env = TU_DEBUG=nolrz LARECOMP_SETTINGS=/sdcard/hijack.ini\n"
    dev_space.int_ini_body = "frame_rate = 30\n"
    space_h = fa.snapshot_protected_hashes(dev_space, "Slot A")
    assert space_h["ini_int"] == "__ABSENT__"
    assert any("_ 'files/Slot A' 'files/Slot A/save_0'" in c for c in dev_space.cmds), (
        f"Expected safe positional sh -c args for 'Slot A', got {dev_space.cmds}"
    )
    src_sp, tok_sp = fa._prepare_scratch_save_copy(dev_space, "Slot A", "files/_autotest_space")
    assert src_sp == "files/Slot A" and len(tok_sp) == 32
    assert dev_space.written_scratch_ini is not None
    assert "frame_rate = 60" in dev_space.written_scratch_ini, f"Must prefer active external INI: {dev_space.written_scratch_ini!r}"
    assert "LARECOMP_SETTINGS" not in dev_space.written_scratch_ini, f"Must strip LARECOMP_SETTINGS from driver_env: {dev_space.written_scratch_ini!r}"
    assert "TU_DEBUG=nolrz" in dev_space.written_scratch_ini
    # Internal fallback when external INI is absent
    dev_int_fb = FakeDev(exists_reply="FREE", src_real="/data/files/real_save")
    dev_int_fb.ext_ini_body = None
    dev_int_fb.int_ini_body = "frame_rate = 45\n"
    fa._prepare_scratch_save_copy(dev_int_fb, "real_save", "files/_autotest_intfb")
    assert dev_int_fb.written_scratch_ini == "frame_rate = 45\n"

    # Gate 1g P1-13: Real POSIX shell probe on unsearchable (chmod 000) parent dir MUST report __INACCESSIBLE__, NEVER __ABSENT__!
    with tempfile.TemporaryDirectory(prefix="totk_inacc_") as td_inacc:
        locked_dir = Path(td_inacc) / "locked"
        locked_dir.mkdir()
        ini_hidden = locked_dir / "totkrecompandroid.ini"
        ini_hidden.write_text("frame_rate = 60\n")
        os.chmod(locked_dir, 0o000)
        try:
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
            probe_out = sp.check_output(["sh", "-c", ini_script, "_", str(ini_hidden)], text=True).strip()
            if os.geteuid() != 0:
                assert probe_out == "__INACCESSIBLE__", f"Unsearchable parent must NOT report __ABSENT__, got {probe_out!r}"
        finally:
            os.chmod(locked_dir, 0o700)

    # Clean creation writes unique owner token and uses cp -RL
    dev_ok = FakeDev(exists_reply="FREE", src_real="/data/files/real_save")
    src_rel, tok = fa._prepare_scratch_save_copy(dev_ok, "real_save", "files/_autotest_run2")
    assert src_rel == "files/real_save"
    assert len(tok) == 32
    assert any(f".autotest_owner_{tok}" in c for c in dev_ok.cmds)
    assert any("cp -RL" in c for c in dev_ok.cmds)

    # 5. Cleanup NEVER deletes unowned scratch/dbg/tmp dirs without matching owner_token,
    #    NEVER calls am force-stop or deletes env.txt when app_launched=False (Gate 1d P1-12),
    #    and NEVER uses lexical fallback.
    dev_no_tok = FakeDev()
    fa.cleanup_device(
        dev_no_tok,
        "files/_autotest_run1",
        f"{fa.FILES_EXT}/_autotest_run1",
        tmp_paths=("/data/local/tmp/totk_run1", "/data/local/tmp/totk_run1.sh"),
        source_save_rel="files/real_save",
        owner_token=None,
        keep_files=False,
        app_launched=False,
    )
    joined = "\n".join(dev_no_tok.cmds)
    assert "am force-stop" not in joined, f"Must not force-stop when app_launched=False: {joined}"
    assert "env.txt" not in joined, f"Must not delete env.txt when app_launched=False: {joined}"
    assert "totk_*" not in joined
    assert "/data/local/tmp/libmain.so" not in joined
    assert "rm -rf files/_autotest_run1" not in joined, f"Deleted unowned scratch dir: {joined}"
    assert f"rm -rf {fa.FILES_EXT}/_autotest_run1" not in joined, f"Deleted unowned dbg dir: {joined}"
    assert "/data/local/tmp/totk_run1" not in joined, f"Deleted unowned tmp dir: {joined}"

    # Partial failure in _prepare_owned_device_dirs (dbg_dir created, tmp_dir collides) MUST clean up dbg_dir (P1-12)
    class PartialDirDev(FakeDev):
        def sh(self, cmd: str, check: bool = True) -> str:
            self.cmds.append(cmd)
            if "/data/local/tmp/" in cmd and "echo EXISTS || echo FREE" in cmd:
                return "EXISTS"
            if "echo EXISTS || echo FREE" in cmd:
                return "FREE"
            return ""

    pdir_dev = PartialDirDev()
    try:
        fa._prepare_owned_device_dirs(
            pdir_dev, f"{fa.FILES_EXT}/_autotest_p1", tok, tmp_dir="/data/local/tmp/totk_p1"
        )
        raise AssertionError("Expected RuntimeError when tmp_dir collides")
    except RuntimeError:
        pass
    assert any("rm -rf" in c and f"{fa.FILES_EXT}/_autotest_p1" in c for c in pdir_dev.cmds), "Leaked partial dbg_dir on tmp_dir collision"

    # Gate 1f P1-12: Failed touch in _prepare_owned_device_dirs MUST rmdir empty dbg_dir (no orphan!)
    pdir_touch = FakeDev(exists_reply="FREE", fail_touch=True)
    try:
        fa._prepare_owned_device_dirs(pdir_touch, f"{fa.FILES_EXT}/_autotest_p2", tok)
        raise AssertionError("Expected RuntimeError on failed dbg marker touch")
    except RuntimeError:
        pass
    assert any(f"rmdir {fa.FILES_EXT}/_autotest_p2" in c for c in pdir_touch.cmds), "Leaked empty dbg_dir on touch failure"

    dev_owned = FakeDev()
    fa.cleanup_device(
        dev_owned,
        "files/_autotest_run2",
        f"{fa.FILES_EXT}/_autotest_run2",
        tmp_paths=("/data/local/tmp/totk_run2", "/data/local/tmp/totk_run2.sh"),
        source_save_rel="files/real_save",
        owner_token=tok,
        keep_files=False,
        app_launched=True,
    )
    joined2 = "\n".join(dev_owned.cmds)
    assert f".autotest_owner_{tok}" in joined2 and "rm -rf" in joined2 and "files/_autotest_run2" in joined2
    assert "am force-stop" in joined2
    assert "env.txt" not in joined2, "cleanup_device must NEVER delete shared env.txt"
    assert "|| echo" not in joined2, "cleanup_device must NEVER fall back to lexical path on readlink failure"

    # 6. Newly created totkrecompandroid.ini caught by verify_protected_hashes, AND bare/malformed hashes rejected (P1-13)!
    dev_ini = FakeDev()
    before_h = fa.snapshot_protected_hashes(dev_ini, "real_save")
    assert before_h["ini_int"] == "__ABSENT__"
    dev_ini.fail_ini_read = True
    try:
        fa.snapshot_protected_hashes(dev_ini, "real_save")
        raise AssertionError("Empty/failed remote INI read MUST raise, never silently return ABSENT")
    except RuntimeError:
        pass
    dev_ini.fail_ini_read = False
    for bad_ini_tok in ("FILE:", "FILE:deadbeef1234", "SYMLINK:/x:", "__OTHER__"):
        dev_ini.ini_int_state = bad_ini_tok
        try:
            fa.snapshot_protected_hashes(dev_ini, "real_save")
            raise AssertionError(f"Malformed INI probe output {bad_ini_tok!r} MUST raise RuntimeError")
        except RuntimeError:
            pass
    dev_ini.ini_int_state = "__ABSENT__"
    dev_ini.manifest_override = "F not64hex  files/real_save/save_0/slot_00/progress.sav\n__MANIFEST_OK__\n"
    try:
        fa.snapshot_protected_hashes(dev_ini, "real_save")
        raise AssertionError("Malformed non-64-hex save manifest entry MUST raise RuntimeError")
    except RuntimeError:
        pass
    dev_ini.manifest_override = None
    dev_ini.ini_int_state = f"FILE:{HEX64_B}"
    try:
        with mock.patch.object(fa, "cleanup_device", side_effect=RuntimeError("simulated cleanup crash")):
            fa._finalize_device_run(dev_ini, "real_save", before_h, "files/_autotest_x", None)
        raise AssertionError("Expected verify_protected_hashes to catch newly created INI even when cleanup raises")
    except RuntimeError as exc:
        assert "Protected file ini_int changed" in str(exc), f"Unexpected error: {exc}"

    # 7. Reused host out_dir with stale artifacts (including generic recording.mp4! Gate 1d P1-14) MUST be refused
    for stale_name in ("icons.tar", "recording.mp4"):
        with tempfile.TemporaryDirectory(prefix="totk_stale_out_") as td:
            p = Path(td)
            (p / stale_name).write_bytes(b"old")
            try:
                fa._prepare_host_out_dir(p)
                raise AssertionError(f"Expected RuntimeError on stale host out_dir containing {stale_name}")
            except RuntimeError:
                pass


def test_p1_parse_vk_windows_archived_logs() -> None:
    sample = (
        "17:00:01.000 [vk] t=10.0 frame 100 30.0 fps max 34ms level 0 "
        "(1000 draws, 0 skipped, 50 passes, 10 dispatches (2 chained), "
        "3 flushes, wait 5ms, compile 0 (waited 0ms), "
        "fbcopy 0 (read 0, breaks 0), gpu mem 1842MB)\n"
        "17:00:03.000 [vk] t=12.0 frame 160 30.5 fps max 33ms level 0 "
        "(1200 draws, 1 skipped, 60 passes, 12 dispatches (3 chained), "
        "4 flushes, wait 6ms, compile 0 (waited 0ms), "
        "fbcopy 1 (read 0, breaks 0), gpu mem 1911MB)\n"
    )
    rows = fa.parse_vk_windows(sample)
    assert len(rows) == 2 and rows[0]["gpu_mem_mb"] == 1842 and rows[1]["gpu_mem_mb"] == 1911

    archived = [
        REPO_ROOT / "android/out/autotest/v90a_tower_gf/game.log",
        REPO_ROOT / "android/out/autotest/v90b_tower_rz0/game.log",
        REPO_ROOT / "android/out/autotest/v90b_tower_rz1/game.log",
        REPO_ROOT / "android/out/autotest/v90b_water/game.log",
    ]
    for lp in archived:
        if lp.is_file():
            r = fa.parse_vk_windows(lp.read_text(errors="replace"))
            assert len(r) > 0, f"Expected parsed [vk] windows in {lp}"
            assert max(x["gpu_mem_mb"] for x in r) > 500


def test_p1_joint_rgb_5x5_shimmer_and_navy_mask() -> None:
    H, W = 120, 120
    roi_mask = np.ones((H, W), dtype=bool)
    coords = [(20, 20), (20, 50), (20, 80), (50, 30), (50, 70), (80, 40), (80, 90)]

    # 1. Codex Gate 1 fixture: 7 magenta [255,0,255] on gray [128,128,128] with red & blue neighbors
    A = np.full((H, W, 3), 128, dtype=np.int16)
    for y, x in coords:
        A[y, x - 1] = [255, 0, 0]
        A[y, x + 1] = [0, 0, 255]
    C = A.copy()
    B = A.copy()
    for y, x in coords:
        B[y, x] = [255, 0, 255]
    is_static, hit = fa._detect_menu_link_speckles_triplet(A, B, C, roi_mask)
    assert is_static and int(hit.sum()) == 7, f"Expected 7 magenta hits, got {int(hit.sum())}"

    # 2. Codex Gate 1b fixture: 7 [255,100,255] impulses on [155,0,155] (zero delta channel spread!)
    A_m = np.full((H, W, 3), [155, 0, 155], dtype=np.int16)
    C_m = A_m.copy()
    B_m = A_m.copy()
    for y, x in coords:
        B_m[y, x] = [255, 100, 255]
    _, hit_m = fa._detect_menu_link_speckles_triplet(A_m, B_m, C_m, roi_mask)
    assert int(hit_m.sum()) == 7, f"Expected 7 [255,100,255] hits on [155,0,155], got {int(hit_m.sum())}"

    # 2b. Codex Gate 1c fixture: 7 [250,80,250] impulses on [170,0,170] (+80 equal channel delta!) -> MUST be 7/7!
    A_m2 = np.full((H, W, 3), [170, 0, 170], dtype=np.int16)
    C_m2 = A_m2.copy()
    B_m2 = A_m2.copy()
    for y, x in coords:
        B_m2[y, x] = [250, 80, 250]
    _, hit_m2 = fa._detect_menu_link_speckles_triplet(A_m2, B_m2, C_m2, roi_mask)
    assert int(hit_m2.sum()) == 7, f"Expected 7 [250,80,250] hits on [170,0,170], got {int(hit_m2.sum())}"

    # 2c. Codex Gate 1d fixture: 7 isolated dark-magenta excursions -> MUST be 7/7 TP!
    A_dm = np.full((H, W, 3), [250, 80, 250], dtype=np.int16)
    B_dm = A_dm.copy()
    for y, x in coords:
        B_dm[y, x] = [170, 0, 170]
    _, hit_dm = fa._detect_menu_link_speckles_triplet(A_dm, B_dm, A_dm, roi_mask)
    assert int(hit_dm.sum()) == 7, f"Expected 7 dark-magenta [250,80,250]->[170,0,170] hits, got {int(hit_dm.sum())}"

    A_dm2 = np.full((H, W, 3), [100, 60, 100], dtype=np.int16)
    B_dm2 = A_dm2.copy()
    for y, x in coords:
        B_dm2[y, x] = [20, 0, 20]
    _, hit_dm2 = fa._detect_menu_link_speckles_triplet(A_dm2, B_dm2, A_dm2, roi_mask)
    assert int(hit_dm2.sum()) == 7, f"Expected 7 dark-magenta [100,60,100]->[20,0,20] hits, got {int(hit_dm2.sum())}"

    # 3. Codex Gate 1b fixture: 100 legitimate 0.5px Red/Blue edge blends -> MUST be 0 FP!
    A_rb = np.full((H, W, 3), [255, 0, 0], dtype=np.int16)
    A_rb[:, 60:] = [0, 0, 255]
    C_rb = A_rb.copy()
    B_rb = A_rb.copy()
    B_rb[10:110, 60] = [128, 0, 128]  # 0.5px sub-pixel blend along red/blue edge
    _, hit_rb = fa._detect_menu_link_speckles_triplet(A_rb, B_rb, C_rb, roi_mask)
    assert int(hit_rb.sum()) == 0, f"Expected 0 FP on 0.5px red/blue edge blend, got {int(hit_rb.sum())}"

    # 3b. Codex Gate 1c & Gate 1d fixtures: 4-texel bilinear blends at (0.5,0.5) AND full-image (1.5,1.5) shift -> 0 FP!
    A_q = np.full((H, W, 3), [10, 10, 10], dtype=np.int16)
    uv_tests = [(0.5, 0.5), (0.125, 0.125), (0.37, 0.61), (0.75, 0.25), (0.2, 0.8), (0.63, 0.31), (0.4, 0.4)]
    q00 = np.array([255, 0, 0], dtype=np.float32)
    q01 = np.array([0, 255, 0], dtype=np.float32)
    q10 = np.array([0, 0, 255], dtype=np.float32)
    q11 = np.array([240, 220, 40], dtype=np.float32)
    for (y, x), (u, v) in zip(coords, uv_tests):
        A_q[y, x] = q00.astype(np.int16)
        A_q[y, x + 1] = q01.astype(np.int16)
        A_q[y + 1, x] = q10.astype(np.int16)
        A_q[y + 1, x + 1] = q11.astype(np.int16)
    C_q = A_q.copy()
    B_q = A_q.copy()
    for (y, x), (u, v) in zip(coords, uv_tests):
        blend = (1.0 - u) * (1.0 - v) * q00 + u * (1.0 - v) * q01 + (1.0 - u) * v * q10 + u * v * q11
        B_q[y, x] = np.round(blend).astype(np.int16)
    _, hit_q = fa._detect_menu_link_speckles_triplet(A_q, B_q, C_q, roi_mask)
    assert int(hit_q.sum()) == 0, f"Expected 0 FP on 7 legitimate 4-texel bilinear samples, got {int(hit_q.sum())}"

    # Gate 1d P1-16: Bilinear translation by (1.5, 1.5) pixels of textured patch -> MUST be 0 FP!
    rng = np.random.default_rng(42)
    A_tr = rng.integers(20, 235, size=(H, W, 3), dtype=np.int16)
    B_tr = A_tr.copy()
    # Shift interior by (+1.5, +1.5): exact bilinear average of (y+1,x+1), (y+1,x+2), (y+2,x+1), (y+2,x+2)
    B_tr[10:60, 10:60] = (
        A_tr[11:61, 11:61] + A_tr[11:61, 12:62] + A_tr[12:62, 11:61] + A_tr[12:62, 12:62] + 2
    ) // 4
    _, hit_tr = fa._detect_menu_link_speckles_triplet(A_tr, B_tr, A_tr, roi_mask)
    assert int(hit_tr.sum()) == 0, f"Expected 0 FP on (1.5,1.5) bilinear translation, got {int(hit_tr.sum())}"

    # Gate 1d P1-16: Coherent 20x20 local brightening -> MUST be 0/400 FP!
    A_coh = np.full((H, W, 3), [140, 60, 140], dtype=np.int16)
    B_coh = A_coh.copy()
    B_coh[40:60, 40:60] = [220, 140, 220]
    _, hit_coh = fa._detect_menu_link_speckles_triplet(A_coh, B_coh, A_coh, roi_mask)
    assert int(hit_coh.sum()) == 0, f"Expected 0 FP on coherent 20x20 local brightening, got {int(hit_coh.sum())}"

    # Gate 1f/1g P1-16: Coherent 20x20 2x multiplicative exposure brightening (incl. saturated white) & 0.5x darkening -> 0/400 FP!
    rng_exp = np.random.default_rng(7)
    A_mul = rng_exp.integers(30, 165, size=(H, W, 3), dtype=np.int16)
    B_mul = A_mul.copy()
    B_mul[40:60, 40:60] = np.clip(A_mul[40:60, 40:60] * 2, 0, 255)
    _, hit_mul = fa._detect_menu_link_speckles_triplet(A_mul, B_mul, A_mul, roi_mask)
    assert int(hit_mul.sum()) == 0, f"Expected 0/400 FP on 2x multiplicative textured 20x20 patch, got {int(hit_mul.sum())}"

    A_dim = rng_exp.integers(90, 240, size=(H, W, 3), dtype=np.int16)
    B_dim = A_dim.copy()
    B_dim[40:60, 40:60] = A_dim[40:60, 40:60] // 2
    _, hit_dim = fa._detect_menu_link_speckles_triplet(A_dim, B_dim, A_dim, roi_mask)
    assert int(hit_dim.sum()) == 0, f"Expected 0/400 FP on 0.5x multiplicative textured 20x20 patch, got {int(hit_dim.sum())}"

    # Gate 1g P1-16: Codex counterexample — 8 magenta [255,0,255] impulses on gray [128,128,128] while surrounding
    # gray brightens by +12 ([140,140,140]) MUST STILL detect ALL 8/8 impulses!
    coords8 = coords + [(95, 60)]
    A_bg12 = np.full((H, W, 3), 128, dtype=np.int16)
    B_bg12 = np.full((H, W, 3), 140, dtype=np.int16)
    for y, x in coords8:
        B_bg12[y, x] = [255, 0, 255]
    _, hit_bg12 = fa._detect_menu_link_speckles_triplet(A_bg12, B_bg12, A_bg12, roi_mask)
    assert int(hit_bg12.sum()) == 8, f"Expected 8/8 magenta hits on +12 brightened gray, got {int(hit_bg12.sum())}"

    # Gate 1h P1-16: Clipped bright 2x textured 20x20 patch & clipped uniform +80 shift -> MUST be 0/400 FP!
    A_br = rng_exp.integers(140, 235, size=(H, W, 3), dtype=np.int16)
    B_br2x = A_br.copy()
    B_br2x[40:60, 40:60] = np.clip(A_br[40:60, 40:60] * 2, 0, 255)
    _, hit_br2x = fa._detect_menu_link_speckles_triplet(A_br, B_br2x, A_br, roi_mask)
    assert int(hit_br2x.sum()) == 0, f"Expected 0/400 FP on clipped bright 2x patch, got {int(hit_br2x.sum())}"
    B_br80 = A_br.copy()
    B_br80[40:60, 40:60] = np.clip(A_br[40:60, 40:60] + 80, 0, 255)
    _, hit_br80 = fa._detect_menu_link_speckles_triplet(A_br, B_br80, A_br, roi_mask)
    assert int(hit_br80.sum()) == 0, f"Expected 0/400 FP on clipped uniform +80 patch, got {int(hit_br80.sum())}"

    # 4. Pure gray luminance shift (+90, +90, +90) -> 0 FP
    A_g = np.full((H, W, 3), 128, dtype=np.int16)
    B_g = A_g.copy()
    for y, x in coords:
        B_g[y, x] = [218, 218, 218]
    _, hit_lum = fa._detect_menu_link_speckles_triplet(A_g, B_g, A_g, roi_mask)
    assert int(hit_lum.sum()) == 0, f"Expected 0 luminance hits, got {int(hit_lum.sum())}"

    # 5. Empty ROI must NOT score as clean
    is_valid, _ = fa._detect_menu_link_speckles_triplet(A_g, A_g, A_g, np.zeros((H, W), dtype=bool))
    assert not is_valid, "Empty ROI must return False"

    # 6. Two separated half-width navy bands preserve BOTH middle gap AND adjacent Link columns
    sample = np.full((200, 120, 3), [120, 110, 90], dtype=np.uint8)
    sample[20:40, 0:55] = [18, 25, 48]
    sample[140:160, 0:55] = [18, 25, 48]
    m = np.ones((200, 120), dtype=bool)
    fa._mask_navy_overlay_bands(sample, m, vid_h=864)
    assert not m[25:35, 10:45].any(), "Top navy pill should be masked"
    assert not m[145:155, 10:45].any(), "Bottom navy pill should be masked"
    assert m[60:125, :].all(), "Middle gap between separated navy bands must remain UNMASKED"
    assert m[25:35, 70:115].all(), "Model pixels beside half-width navy pill must remain UNMASKED"


def test_p1_no_pass_without_evidence_and_partial_fallback() -> None:
    with tempfile.TemporaryDirectory(prefix="totk_gate_test_") as td:
        run_dir = Path(td)
        mp4 = run_dir / "part0001.mp4"
        mp4.write_bytes(b"fake-mp4")
        log_lines = ["replay started at frame 1549"]
        for f in range(1549, 1555):
            log_lines.append(f"[fd] f={f} sub=100 iss=100 1600x896/3f")
        for f in range(2084, 2100):
            log_lines.append(f"[fd] f={f} sub=100 iss=100 898x984/3f")
        (run_dir / "game.log").write_text("\n".join(log_lines) + "\n")

        # Case A: 0-frame decode error -> FAIL
        class FailProc:
            def __init__(self) -> None:
                self.stdout = io.BytesIO(b"")

            def terminate(self) -> None:
                pass

            def wait(self) -> int:
                return 1

        with mock.patch.object(fa, "_probe_video_meta", return_value=(1920, 864, 10.0, 100)), \
             mock.patch.object(fa, "_probe_video_info", return_value=(1920, 864, 10.0)), \
             mock.patch.object(fa, "_build_ffmpeg_decode_cmds", return_value=[["fake_gpu"], ["fake_cpu"]]), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda *a, **kw: FailProc()):
            rep = fa.scan_full_video_pulses(run_dir)
            assert rep["verdict"] == "FAIL", f"0-frame decode must FAIL, got {rep}"
            assert any(r.startswith("video_decode_failed=") for r in rep["fail_reasons"])
            assert rep["menu_link_status"] == "unobserved_fail"

        # Case B: Codex Gate 1b counterexample — 1 single decoded stamped frame MUST FAIL (never PASS!)
        run_one = Path(td) / "one_frame_run"
        run_one.mkdir()
        (run_one / "part0001.mp4").write_bytes(b"fake-mp4")
        (run_one / "game.log").write_text("replay started at frame 1560\n[fd] f=1560 sub=100 iss=100 1600x896/3f\n")
        one_bytes = _make_stamped_frame(480, 216, 1560).tobytes()

        class FakeDecodeProc:
            def __init__(self, payload: bytes, rc: int) -> None:
                self.stdout = io.BytesIO(payload)
                self._rc = rc

            def terminate(self) -> None:
                pass

            def wait(self) -> int:
                return self._rc

        with mock.patch.object(fa, "_probe_video_meta", return_value=(1920, 864, 1.0, 60)), \
             mock.patch.object(fa, "_probe_video_info", return_value=(1920, 864, 1.0)), \
             mock.patch.object(fa, "_build_ffmpeg_decode_cmds", return_value=[["fake_cpu"]]), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda *a, **kw: FakeDecodeProc(one_bytes, rc=0)):
            rep1 = fa.scan_full_video_pulses(run_one)
            assert rep1["verdict"] == "FAIL", f"1-frame video MUST FAIL, got {rep1}"
            assert any("insufficient_decoded_frames" in r for r in rep1["fail_reasons"])

        # Case B2 (Gate 1d P1-14): 60 frames explicitly logged as non-world (0 logged world frames!) MUST FAIL!
        run_nw = Path(td) / "non_world_only"
        run_nw.mkdir()
        (run_nw / "part0001.mp4").write_bytes(b"nw")
        nw_log = ["replay started at frame 1560"] + [
            f"[fd] f={f} sub=50 iss=50 1920x1080/3f" for f in range(1560, 1625)
        ]
        (run_nw / "game.log").write_text("\n".join(nw_log) + "\n")
        nw_bytes = b"".join(_make_stamped_frame(480, 216, f).tobytes() for f in range(1560, 1625))
        with mock.patch.object(fa, "_probe_video_meta", return_value=(1920, 864, 2.2, 65)), \
             mock.patch.object(fa, "_probe_video_info", return_value=(1920, 864, 2.2)), \
             mock.patch.object(fa, "_build_ffmpeg_decode_cmds", return_value=[["fake_cpu"]]), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda *a, **kw: FakeDecodeProc(nw_bytes, rc=0)):
            rep_nw = fa.scan_full_video_pulses(run_nw)
            assert rep_nw["verdict"] == "FAIL", f"0 logged world frames MUST FAIL, got {rep_nw}"
            assert rep_nw["video_world_frames"] == 0
            assert any("insufficient_logged_world_frames=0" in r for r in rep_nw["fail_reasons"])

        # Case B3 (Gate 1d P2-6): 15 decoded of 17 expected (88.2% < ceil(17*0.90)=16) MUST FAIL!
        run_ceil = Path(td) / "ceil_17"
        run_ceil.mkdir()
        (run_ceil / "part0001.mp4").write_bytes(b"c17")
        (run_ceil / "game.log").write_text("replay started at frame 1560\n" + "\n".join(
            f"[fd] f={f} sub=50 iss=50 1600x896/3f" for f in range(1560, 1620)
        ) + "\n")
        b15 = b"".join(_make_stamped_frame(480, 216, f).tobytes() for f in range(1560, 1575))
        with mock.patch.object(fa, "_probe_video_meta", return_value=(1920, 864, 1.0, 17)), \
             mock.patch.object(fa, "_probe_video_info", return_value=(1920, 864, 1.0)), \
             mock.patch.object(fa, "_build_ffmpeg_decode_cmds", return_value=[["fake_cpu"]]), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda *a, **kw: FakeDecodeProc(b15, rc=0)):
            rep_c17 = fa.scan_full_video_pulses(run_ceil)
            assert rep_c17["verdict"] == "FAIL" and any("video_decode_failed=1" in r for r in rep_c17["fail_reasons"])

        # Case F (Gate 1d P1-17): Splitting continuous 42-frame menu clip right after impulse MUST still FAIL with identical count!
        run_split = Path(td) / "menu_split"
        run_split.mkdir()
        p_s1 = run_split / "part0001.mp4"
        p_s2 = run_split / "part0002.mp4"
        p_s1.write_bytes(b"s1")
        p_s2.write_bytes(b"s2")
        s_log = ["replay started at frame 1549"] + [
            f"[fd] f={f} sub=100 iss=100 898x984/3f" for f in range(2084, 2126)
        ]
        (run_split / "game.log").write_text("\n".join(s_log) + "\n")
        # Build tiny 480x216 frames (ROI = x[298..432], y[13..186] -> 134x173 = 23182 px > 5000) with 8 magenta impulses on f=2105!
        split_frames: dict[int, bytes] = {}
        for f in range(2084, 2126):
            im = _make_stamped_frame(480, 216, f, rgb=(128, 128, 128))
            if f == 2105:
                for k in range(8):
                    im[50 + k * 8, 340 + k * 4] = [255, 0, 255]
            split_frames[f] = im.tobytes()
        s1_bytes = b"".join(split_frames[f] for f in range(2084, 2106))  # ends ON impulse frame 2105!
        s2_bytes = b"".join(split_frames[f] for f in range(2106, 2126))  # starts immediately after 2105!
        f2p = {f: (p_s1 if f <= 2105 else p_s2) for f in range(2084, 2126)}
        with mock.patch.object(fa, "_probe_video_info", return_value=(480, 216, 2.0)), \
             mock.patch.object(fa, "_build_ffmpeg_decode_cmds", side_effect=lambda mp4, **kw: [[str(mp4)]]), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda cmd, **kw: FakeDecodeProc(s1_bytes if "part0001" in cmd[0] else s2_bytes, rc=0)):
            r_split = fa.audit_menu_link_shimmer(run_split, parts=[p_s1, p_s2], frame_to_part=f2p, expect_menu=True)
            assert r_split["menu_link_checked_frames"] == 40, f"Expected 40 checked across split, got {r_split}"
            assert r_split["menu_link_rainbow_px_max"] == 8, f"Expected 8 impulses at split boundary f=2105, got {r_split}"
            assert r_split["menu_link_status"] == "fail"

        # Case F2 (Gate 1f Additional P1): GPU drops f=2105 on 42-frame 8-impulse fixture -> clean full CPU retry MUST report 40 checked, 8 impulses, FAIL!
        all_gpu_missing_2105 = b"".join(split_frames[f] for f in range(2084, 2126) if f != 2105)
        all_cpu_full = b"".join(split_frames[f] for f in range(2084, 2126))
        f2p_single = {f: p_s1 for f in range(2084, 2126)}
        menu_dec_calls: list[str] = []

        def fake_popen_menu_gpu_drop(cmd, **kw):
            is_cuda = "cuda" in cmd
            menu_dec_calls.append("gpu" if is_cuda else "cpu")
            return FakeDecodeProc(all_gpu_missing_2105 if is_cuda else all_cpu_full, rc=0)

        with mock.patch.object(fa, "_probe_video_info", return_value=(480, 216, 2.0)), \
             mock.patch.object(fa, "_build_ffmpeg_decode_cmds", side_effect=lambda mp4, **kw: [["ffmpeg", "-hwaccel", "cuda", str(mp4)], ["ffmpeg", str(mp4)]]), \
             mock.patch.object(fa.sp, "Popen", side_effect=fake_popen_menu_gpu_drop):
            r_fb = fa.audit_menu_link_shimmer(run_split, parts=[p_s1], frame_to_part=f2p_single, expect_menu=True)
            assert menu_dec_calls == ["gpu", "cpu"], f"Expected GPU->CPU full fallback, got {menu_dec_calls}"
            assert r_fb["menu_link_checked_frames"] == 40, f"Expected 40 checked after CPU fallback, got {r_fb}"
            assert r_fb["menu_link_rainbow_px_max"] == 8, f"Expected 8 impulses recovered on CPU fallback, got {r_fb}"
            assert r_fb["menu_link_status"] == "fail" and r_fb["menu_link_decoder"] == "cpu"

        # Case F3 (Gate 1g Add-P1-menu-fb): Dropping f=2105 from earlier low-res frame_to_part MUST NOT drop its triplets!
        f2p_missing_2105 = {f: p_s1 for f in range(2084, 2126) if f != 2105}
        with mock.patch.object(fa, "_probe_video_info", return_value=(480, 216, 2.0)), \
             mock.patch.object(fa, "_build_ffmpeg_decode_cmds", side_effect=lambda mp4, **kw: [["ffmpeg", str(mp4)]]), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda cmd, **kw: FakeDecodeProc(all_cpu_full, rc=0)):
            r_lowdrop = fa.audit_menu_link_shimmer(run_split, parts=[p_s1], frame_to_part=f2p_missing_2105, expect_menu=True)
            assert r_lowdrop["menu_link_checked_frames"] == 40, f"Low-res map drop must still check all 40 centers: {r_lowdrop}"
            assert r_lowdrop["menu_link_rainbow_px_max"] == 8 and r_lowdrop["menu_link_status"] == "fail"

        # Case F4 (Gate 1g Add-P1-menu-fb): Missing f=2105 in BOTH GPU and CPU MUST FAIL (unobserved_fail), NEVER PASS!
        with mock.patch.object(fa, "_probe_video_info", return_value=(480, 216, 2.0)), \
             mock.patch.object(fa, "_build_ffmpeg_decode_cmds", side_effect=lambda mp4, **kw: [["ffmpeg", "-hwaccel", "cuda", str(mp4)], ["ffmpeg", str(mp4)]]), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda cmd, **kw: FakeDecodeProc(all_gpu_missing_2105, rc=0)):
            r_bothmiss = fa.audit_menu_link_shimmer(run_split, parts=[p_s1], frame_to_part=f2p_single, expect_menu=True)
            assert r_bothmiss["menu_link_status"] == "unobserved_fail", f"Unresolved menu center must FAIL: {r_bothmiss}"

        # Case F5 (Gate 1h Add-P1-menu-fb): +20 shifted replay origin (1569) with 8 impulses at f=2155 MUST FAIL!
        run_sh20 = Path(td) / "menu_shift20"
        run_sh20.mkdir()
        p_sh20 = run_sh20 / "part0001.mp4"
        p_sh20.write_bytes(b"sh20")
        (run_sh20 / "game.log").write_text(
            "replay started at frame 1569\n"
            + "\n".join(f"[fd] f={f} sub=100 iss=100 898x984/3f" for f in range(2104, 2162))
            + "\n"
        )
        sh20_bytes = b"".join(
            (
                (lambda im: (im.__setitem__((slice(50, 58), 340), [255, 0, 255]) or im))(
                    _make_stamped_frame(480, 216, f, rgb=(128, 128, 128))
                )
                if f == 2155
                else _make_stamped_frame(480, 216, f, rgb=(128, 128, 128))
            ).tobytes()
            for f in range(2104, 2162)
        )
        with mock.patch.object(fa, "_probe_video_info", return_value=(480, 216, 2.0)), \
             mock.patch.object(fa, "_build_ffmpeg_decode_cmds", side_effect=lambda mp4, **kw: [["ffmpeg", str(mp4)]]), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda cmd, **kw: FakeDecodeProc(sh20_bytes, rc=0)):
            r_sh20 = fa.audit_menu_link_shimmer(run_sh20, parts=[p_sh20], expect_menu=True)
            assert r_sh20["menu_link_status"] == "fail" and r_sh20["menu_link_rainbow_px_max"] >= 8, (
                f"Shifted +20 origin impulses at f=2155 must FAIL: {r_sh20}"
            )

        # Case G (Gate 1f P1-14): Standalone audit without game.log, empty tower poses, and 80-frame unreadable-stamp part MUST ALL FAIL!
        # G1: No game.log -> missing_game_log_fd
        run_nolog = Path(td) / "water_nolog"
        run_nolog.mkdir()
        (run_nolog / "part0001.mp4").write_bytes(b"nl")
        good60 = b"".join(_make_stamped_frame(480, 216, f).tobytes() for f in range(1560, 1625))
        with mock.patch.object(fa, "_probe_video_meta", return_value=(1920, 864, 2.2, 65)), \
             mock.patch.object(fa, "_probe_video_info", return_value=(1920, 864, 2.2)), \
             mock.patch.object(fa, "_build_ffmpeg_decode_cmds", return_value=[["fake_cpu"]]), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda *a, **kw: FakeDecodeProc(good60, rc=0)):
            rep_nl = fa.scan_full_video_pulses(run_nolog)
            assert rep_nl["verdict"] == "FAIL" and "missing_game_log_fd" in rep_nl["fail_reasons"], f"Missing game.log must FAIL: {rep_nl}"

        # G2: Synthetic 60-frame tower with empty road/grass poses -> MUST FAIL with road_roi_unobserved=0 & grass_roi_unobserved=0!
        run_tp = Path(td) / "tower_empty_poses"
        run_tp.mkdir()
        (run_tp / "part0001.mp4").write_bytes(b"tp")
        (run_tp / "game.log").write_text(
            "replay started at frame 1549\n"
            + "\n".join(f"[fd] f={f} sub=100 iss=100 1600x896/3f" for f in range(1549, 1615))
            + "\n"
        )
        # Valid 10 distinct icons so icons check passes, isolating the road/grass unobserved gate
        icon_img = Image.new("RGBA", (64, 64), (255, 200, 100, 255))
        ibuf = io.BytesIO()
        icon_img.save(ibuf, format="PNG")
        ipng = ibuf.getvalue()
        with tarfile.open(run_tp / "icons.tar", "w") as tf:
            for idx in range(10):
                ti = tarfile.TarInfo(name=f"icon/Weapon_{idx:03d}.png")
                ti.size = len(ipng)
                tf.addfile(ti, io.BytesIO(ipng))
        tp66 = b"".join(_make_stamped_frame(480, 216, f).tobytes() for f in range(1549, 1615))
        with mock.patch.object(fa, "_probe_video_meta", return_value=(1920, 864, 2.2, 66)), \
             mock.patch.object(fa, "_probe_video_info", return_value=(1920, 864, 2.2)), \
             mock.patch.object(fa, "_build_ffmpeg_decode_cmds", return_value=[["fake_cpu"]]), \
             mock.patch.object(fa, "audit_menu_link_shimmer", return_value={
                 "menu_link_status": "pass", "menu_link_checked_frames": 40,
                 "menu_link_rainbow_px_max": 0, "menu_link_rainbow_top": [], "menu_link_loupe": None,
                 "menu_link_decoder": "cpu", "menu_link_seek_mode": "no_seek",
             }), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda *a, **kw: FakeDecodeProc(tp66, rc=0)):
            rep_tp = fa.scan_full_video_pulses(run_tp)
            assert rep_tp["verdict"] == "FAIL", f"Empty tower pose set must FAIL: {rep_tp}"
            assert "road_roi_unobserved=0" in rep_tp["fail_reasons"] and "grass_roi_unobserved=0" in rep_tp["fail_reasons"]

        # G3: 80-frame companion part with unreadable, frozen, OR out-of-log stamps after a clean part -> ALL MUST FAIL!
        run_unst = Path(td) / "water_unreadable_part2"
        run_unst.mkdir()
        (run_unst / "part0001.mp4").write_bytes(b"u1")
        (run_unst / "part0002.mp4").write_bytes(b"u2")
        (run_unst / "game.log").write_text(
            "replay started at frame 1560\n"
            + "\n".join(f"[fd] f={f} sub=100 iss=100 1600x896/3f" for f in range(1560, 1640))
            + "\n"
        )
        u1_bytes = b"".join(_make_stamped_frame(480, 216, f).tobytes() for f in range(1560, 1640))
        bad_part2_cases = [
            ("unreadable", np.zeros((216, 480, 3), dtype=np.uint8).tobytes() * 80),
            ("frozen_repeat", _make_stamped_frame(480, 216, 1639).tobytes() * 80),
            ("out_of_log", b"".join(_make_stamped_frame(480, 216, f).tobytes() for f in range(9000, 9080))),
            ("duplicate_part1", u1_bytes),
        ]
        for bad_label, u2_bytes in bad_part2_cases:
            with mock.patch.object(fa, "_probe_video_meta", return_value=(1920, 864, 2.7, 80)), \
                 mock.patch.object(fa, "_probe_video_info", return_value=(1920, 864, 2.7)), \
                 mock.patch.object(fa, "_build_ffmpeg_decode_cmds", side_effect=lambda mp4, **kw: [[str(mp4)]]), \
                 mock.patch.object(fa.sp, "Popen", side_effect=lambda cmd, **kw: FakeDecodeProc(u1_bytes if "part0001" in cmd[0] else u2_bytes, rc=0)):
                rep_u = fa.scan_full_video_pulses(run_unst)
                assert rep_u["verdict"] == "FAIL" and "video_decode_failed=1" in rep_u["fail_reasons"], (
                    f"{bad_label} part0002 must FAIL: {rep_u}"
                )

        # Case C: Clean-exit GPU decoder missing 1 of 2 requested stamps MUST fall back to CPU decoder,
        # AND a single early corrupt high stamp (f=60000) MUST NOT abort targeted extraction early!
        f_bogus = _make_stamped_frame(480, 216, 60000).tobytes()
        f_a = _make_stamped_frame(480, 216, 1549).tobytes()
        f_b = _make_stamped_frame(480, 216, 1550).tobytes()
        calls: list[list[str]] = []

        def fake_popen_missing(cmd, **kw):
            calls.append(cmd)
            if cmd == ["fake_gpu"]:
                return FakeDecodeProc(f_bogus + f_a, rc=0)  # bogus outlier + missed 1550
            return FakeDecodeProc(f_bogus + f_a + f_b, rc=0)

        with mock.patch.object(fa, "_build_ffmpeg_decode_cmds", return_value=[["fake_gpu"], ["fake_cpu"]]), \
             mock.patch.object(fa.sp, "Popen", side_effect=fake_popen_missing):
            got = fa._extract_stamped_frames([mp4], {1549, 1550}, width=480, height=216)
            assert sorted(got.keys()) == [1549, 1550], f"Expected CPU fallback + outlier survival, got {sorted(got.keys())}"
            assert calls == [["fake_gpu"], ["fake_cpu"]]

        # Case D (Gate 1c P1-14): Duplicate Weapon_003.png in icons.tar must NOT satisfy 10-icon count!
        dup_tar = Path(td) / "dup_icons.tar"
        img = Image.new("RGBA", (64, 64), (255, 200, 100, 255))
        buf = io.BytesIO()
        img.save(buf, format="PNG")
        png_bytes = buf.getvalue()
        with tarfile.open(dup_tar, "w") as tf:
            for idx in range(12):
                ti = tarfile.TarInfo(name=f"icon/dir{idx}/Weapon_003.png")
                ti.size = len(png_bytes)
                tf.addfile(ti, io.BytesIO(png_bytes))
        tot_i, val_i, w3 = fa._check_fused_weapon_icons(dup_tar)
        assert tot_i == 1 and val_i == 1 and w3 == 4096, f"Expected deduplicated total=1, got {(tot_i, val_i, w3)}"

        # Case E (Gate 1c P1-14): 1-frame companion part + menu frames waiving world floor MUST FAIL!
        run_multi = Path(td) / "custom_run"
        run_multi.mkdir()
        (run_multi / "part0001.mp4").write_bytes(b"p1")
        (run_multi / "part0002.mp4").write_bytes(b"p2")
        log_m = ["replay started at frame 1549"]
        log_m.extend(f"[fd] f={f} sub=100 iss=100 1600x896/3f" for f in range(1549, 1560))  # only 11 world frames
        log_m.extend(f"[fd] f={f} sub=100 iss=100 898x984/3f" for f in range(2084, 2130))  # 46 menu frames
        (run_multi / "game.log").write_text("\n".join(log_m) + "\n")
        p1_bytes = b"".join(_make_stamped_frame(480, 216, f).tobytes() for f in range(1549, 1560)) + b"".join(
            _make_stamped_frame(480, 216, f).tobytes() for f in range(2084, 2130)
        )
        p2_bytes = _make_stamped_frame(480, 216, 2131).tobytes()  # 1-frame companion part!

        def fake_popen_multi(cmd, **kw):
            return FakeDecodeProc(p1_bytes if "part0001" in cmd[0] else p2_bytes, rc=0)

        with mock.patch.object(fa, "_probe_video_meta", return_value=(1920, 864, 5.0, 50)), \
             mock.patch.object(fa, "_probe_video_info", return_value=(1920, 864, 5.0)), \
             mock.patch.object(fa, "_build_ffmpeg_decode_cmds", side_effect=lambda mp4, **kw: [[str(mp4)]]), \
             mock.patch.object(fa, "audit_menu_link_shimmer", return_value={
                 "menu_link_status": "pass", "menu_link_checked_frames": 40,
                 "menu_link_rainbow_px_max": 0, "menu_link_rainbow_top": [], "menu_link_loupe": None,
             }), \
             mock.patch.object(fa.sp, "Popen", side_effect=fake_popen_multi):
            rep_m = fa.scan_full_video_pulses(run_multi)
            assert rep_m["verdict"] == "FAIL", f"Expected FAIL on 1-frame part + <30 world frames + missing icons.tar: {rep_m}"
            assert any("video_decode_failed=" in r for r in rep_m["fail_reasons"])
            assert any("insufficient_world_frames=" in r for r in rep_m["fail_reasons"])
            assert any("insufficient_world_triplets=" in r for r in rep_m["fail_reasons"])
            assert "missing_icons_tar" in rep_m["fail_reasons"]


def test_p1_full_route_nvenc_retry_and_close_error() -> None:
    with tempfile.TemporaryDirectory(prefix="totk_cmp_test_") as td:
        root = Path(td)
        da, db = root / "a", root / "b"
        da.mkdir()
        db.mkdir()
        (da / "part0001.mp4").write_bytes(b"a")
        (db / "part0001.mp4").write_bytes(b"b")
        (da / "game.log").write_text("[input] replay started at frame 100\n")
        (db / "game.log").write_text("[input] replay started at frame 100\n")
        out_mp4 = root / "out.mp4"

        # Include a corrupt leading stamp (32000) AND an interior corrupt stamp (65000) -> MUST match all 35 frames!
        frames_a = [32000] + list(range(100, 115)) + [65000] + list(range(115, 135))
        frames_b = list(range(100, 135))
        stream_a = b"".join(_make_stamped_frame(640, 288, f).tobytes() for f in frames_a)
        stream_b = b"".join(_make_stamped_frame(640, 288, f).tobytes() for f in frames_b)

        class FakeDec:
            def __init__(self, payload: bytes) -> None:
                self.stdout = io.BytesIO(payload)

            def terminate(self) -> None:
                pass

            def wait(self) -> int:
                return 0

        class BrokenPipeStream:
            def write(self, _data: bytes) -> int:
                raise BrokenPipeError("simulated NVENC broken pipe")

            def close(self) -> None:
                pass

        class CloseFailStream:
            def __init__(self, target: Path) -> None:
                self.target = target

            def write(self, data: bytes) -> int:
                self.target.write_bytes(b"partial")
                return len(data)

            def close(self) -> None:
                raise OSError("simulated flush/close failure")

        class GoodSinkStream:
            def __init__(self, target: Path) -> None:
                self.target = target

            def write(self, data: bytes) -> int:
                return len(data)

            def close(self) -> None:
                self.target.write_bytes(b"ok-mp4")

        class FakeEnc:
            def __init__(self, stream, rc: int) -> None:
                self.stdin = stream
                self._rc = rc

            def wait(self) -> int:
                return self._rc

        enc_codecs: list[str] = []

        def fake_popen_recover(cmd, **kw):
            if kw.get("stdin") is sp.PIPE:
                codec = cmd[cmd.index("-c:v") + 1]
                enc_codecs.append(codec)
                if codec == "h264_nvenc":
                    return FakeEnc(BrokenPipeStream(), rc=1)
                return FakeEnc(GoodSinkStream(out_mp4), rc=0)
            is_a = str(da / "part0001.mp4") in cmd
            return FakeDec(stream_a if is_a else stream_b)

        args = argparse.Namespace(
            dir_before=str(da), dir_after=str(db), out=str(out_mp4),
            focus_frame=None, span=20, slow=1, step=1, label_a="A", label_b="B",
        )
        with mock.patch.object(fa, "_detect_gpu_video_caps", return_value={"cuda_decode": False, "scale_cuda": False, "nvenc": True}), \
             mock.patch.object(fa, "_probe_video_meta", return_value=(1920, 864, 2.0, 35)), \
             mock.patch.object(fa.sp, "Popen", side_effect=fake_popen_recover):
            rc = fa.cmd_compare_video(args)
        assert rc == 0 and enc_codecs == ["h264_nvenc", "libx264"]
        assert out_mp4.is_file() and out_mp4.read_bytes() == b"ok-mp4"

        # 1-frame match MUST FAIL (Gate 1c P1-15: single matched pair cannot satisfy full-route!)
        out_mp4.unlink()
        one_s = _make_stamped_frame(640, 288, 100).tobytes()
        with mock.patch.object(fa, "_detect_gpu_video_caps", return_value={"cuda_decode": False, "scale_cuda": False, "nvenc": False}), \
             mock.patch.object(fa, "_probe_video_meta", return_value=(1920, 864, 0.1, 1)), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda cmd, **kw: FakeEnc(GoodSinkStream(out_mp4), rc=0) if kw.get("stdin") is sp.PIPE else FakeDec(one_s)):
            try:
                fa.cmd_compare_video(args)
                raise AssertionError("Expected RuntimeError on 1-frame full-route match")
            except RuntimeError:
                pass

        # 16-bit stamp wraparound (65530..65535 -> 0..29) MUST match continuously (>=30 frames)!
        wrap_frames = list(range(65530, 65536)) + list(range(0, 30))
        wrap_stream = b"".join(_make_stamped_frame(640, 288, f).tobytes() for f in wrap_frames)
        (da / "game.log").write_text("[input] replay started at frame 65530\n")
        (db / "game.log").write_text("[input] replay started at frame 65530\n")
        with mock.patch.object(fa, "_detect_gpu_video_caps", return_value={"cuda_decode": False, "scale_cuda": False, "nvenc": False}), \
             mock.patch.object(fa, "_probe_video_meta", return_value=(1920, 864, 2.0, len(wrap_frames))), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda cmd, **kw: FakeEnc(GoodSinkStream(out_mp4), rc=0) if kw.get("stdin") is sp.PIPE else FakeDec(wrap_stream)):
            rc_wrap = fa.cmd_compare_video(args)
        assert rc_wrap == 0 and out_mp4.is_file()

        # Gate 1d P1-15: 70% unreadable GPU stamps MUST retry CPU from frame 0 and match cleanly!
        out_mp4.unlink()
        (da / "game.log").write_text("[input] replay started at frame 100\n")
        (db / "game.log").write_text("[input] replay started at frame 100\n")
        blank_frame = np.zeros((288, 640, 3), dtype=np.uint8).tobytes()
        gpu_bad = b"".join(_make_stamped_frame(640, 288, f).tobytes() for f in range(100, 130)) + blank_frame * 70
        cpu_good = b"".join(_make_stamped_frame(640, 288, f).tobytes() for f in range(100, 200))
        dec_seen: list[str] = []

        def fake_popen_gpu_unreadable(cmd, **kw):
            if kw.get("stdin") is sp.PIPE:
                return FakeEnc(GoodSinkStream(out_mp4), rc=0)
            is_gpu = "cuda" in cmd
            dec_seen.append("gpu" if is_gpu else "cpu")
            return FakeDec(gpu_bad if is_gpu else cpu_good)

        with mock.patch.object(fa, "_detect_gpu_video_caps", return_value={"cuda_decode": True, "scale_cuda": False, "nvenc": False}), \
             mock.patch.object(fa, "_probe_video_meta", return_value=(1920, 864, 3.3, 100)), \
             mock.patch.object(fa.sp, "Popen", side_effect=fake_popen_gpu_unreadable):
            rc_rec = fa.cmd_compare_video(args)
        assert rc_rec == 0 and "gpu" in dec_seen and "cpu" in dec_seen, f"Expected GPU->CPU full retry, saw {dec_seen}"

        # Gate 1d P1-15: Disjoint tails on a 35-frame shared prefix MUST FAIL (<80% route span)!
        out_mp4.unlink()
        dis_a = b"".join(_make_stamped_frame(640, 288, f).tobytes() for f in list(range(100, 135)) + list(range(500, 600)))
        dis_b = b"".join(_make_stamped_frame(640, 288, f).tobytes() for f in list(range(100, 135)) + list(range(900, 1000)))
        with mock.patch.object(fa, "_detect_gpu_video_caps", return_value={"cuda_decode": False, "scale_cuda": False, "nvenc": False}), \
             mock.patch.object(fa, "_probe_video_meta", return_value=(1920, 864, 4.5, 135)), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda cmd, **kw: FakeEnc(GoodSinkStream(out_mp4), rc=0) if kw.get("stdin") is sp.PIPE else FakeDec(dis_a if str(da / "part0001.mp4") in cmd else dis_b)):
            try:
                fa.cmd_compare_video(args)
                raise AssertionError("Expected RuntimeError on disjoint tails")
            except RuntimeError:
                pass

        # Gate 1f P1-15 (a): 20 distinct B frames reused 5x via +/-2 snap against 100 A frames MUST FAIL!
        out_mp4.unlink(missing_ok=True)
        sparse_a = b"".join(_make_stamped_frame(640, 288, f).tobytes() for f in range(100, 200))
        sparse_b = b"".join(_make_stamped_frame(640, 288, f).tobytes() for f in range(100, 200, 5))  # only 20 B frames!

        def _probe_sparse(mp4: Path):
            return (1920, 864, 3.3, 100 if str(da) in str(mp4) else 20)

        with mock.patch.object(fa, "_detect_gpu_video_caps", return_value={"cuda_decode": False, "scale_cuda": False, "nvenc": False}), \
             mock.patch.object(fa, "_probe_video_meta", side_effect=_probe_sparse), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda cmd, **kw: FakeEnc(GoodSinkStream(out_mp4), rc=0) if kw.get("stdin") is sp.PIPE else FakeDec(sparse_a if str(da / "part0001.mp4") in cmd else sparse_b)):
            try:
                fa.cmd_compare_video(args)
                raise AssertionError("Expected RuntimeError when 20 B frames try to match 100 A frames via +/-2 snap")
            except RuntimeError:
                pass

        # Gate 1f P1-15 (b): Corrupt leading stamp 65530 before 100..199 MUST be dropped without false wrap -> rc == 0!
        out_mp4.unlink(missing_ok=True)
        lead_bad_a = b"".join(_make_stamped_frame(640, 288, f).tobytes() for f in [65530] + list(range(100, 200)))
        lead_ok_b = b"".join(_make_stamped_frame(640, 288, f).tobytes() for f in range(100, 200))

        def _probe_lead(mp4: Path):
            return (1920, 864, 3.3, 101 if str(da) in str(mp4) else 100)

        with mock.patch.object(fa, "_detect_gpu_video_caps", return_value={"cuda_decode": False, "scale_cuda": False, "nvenc": False}), \
             mock.patch.object(fa, "_probe_video_meta", side_effect=_probe_lead), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda cmd, **kw: FakeEnc(GoodSinkStream(out_mp4), rc=0) if kw.get("stdin") is sp.PIPE else FakeDec(lead_bad_a if str(da / "part0001.mp4") in cmd else lead_ok_b)):
            rc_lead = fa.cmd_compare_video(args)
        assert rc_lead == 0 and out_mp4.is_file(), "Corrupt leading 65530 before 100..199 must not trigger bogus wrap"

        # Gate 1g P1-15 (c): 1-bit corrupt leading stamp 128->192 before 129..227 MUST drop 192 and match 99/100 (rc == 0)!
        out_mp4.unlink(missing_ok=True)
        (da / "game.log").write_text("[input] replay started at frame 128\n")
        (db / "game.log").write_text("[input] replay started at frame 128\n")
        flip_a = b"".join(_make_stamped_frame(640, 288, f).tobytes() for f in [192] + list(range(129, 228)))
        clean_b = b"".join(_make_stamped_frame(640, 288, f).tobytes() for f in range(128, 228))
        with mock.patch.object(fa, "_detect_gpu_video_caps", return_value={"cuda_decode": False, "scale_cuda": False, "nvenc": False}), \
             mock.patch.object(fa, "_probe_video_meta", return_value=(1920, 864, 3.3, 100)), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda cmd, **kw: FakeEnc(GoodSinkStream(out_mp4), rc=0) if kw.get("stdin") is sp.PIPE else FakeDec(flip_a if str(da / "part0001.mp4") in cmd else clean_b)):
            rc_flip = fa.cmd_compare_video(args)
        assert rc_flip == 0 and out_mp4.is_file(), "1-bit corrupt leading stamp 128->192 before 129..227 must match 99/100"

        # Gate 1g P1-15 (d): --step=4 with 40 matching B frames + 120 disjoint B frames MUST FAIL, while 160 vs 160 PASSES!
        out_mp4.unlink(missing_ok=True)
        (da / "game.log").write_text("[input] replay started at frame 100\n")
        (db / "game.log").write_text("[input] replay started at frame 100\n")
        step4_args = argparse.Namespace(
            dir_before=str(da), dir_after=str(db), out=str(out_mp4),
            focus_frame=None, span=20, slow=1, step=4, label_a="A", label_b="B",
        )
        s4_a = b"".join(_make_stamped_frame(640, 288, f).tobytes() for f in range(100, 260))  # 160 dense frames -> 40 stepped
        s4_b_disjoint = b"".join(
            _make_stamped_frame(640, 288, f).tobytes()
            for f in list(range(100, 260, 4)) + list(range(500, 620))  # 40 matching + 120 disjoint = 160!
        )
        with mock.patch.object(fa, "_detect_gpu_video_caps", return_value={"cuda_decode": False, "scale_cuda": False, "nvenc": False}), \
             mock.patch.object(fa, "_probe_video_meta", return_value=(1920, 864, 5.3, 160)), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda cmd, **kw: FakeEnc(GoodSinkStream(out_mp4), rc=0) if kw.get("stdin") is sp.PIPE else FakeDec(s4_a if str(da / "part0001.mp4") in cmd else s4_b_disjoint)):
            try:
                fa.cmd_compare_video(step4_args)
                raise AssertionError("Expected RuntimeError for --step=4 with 40 matching + 120 disjoint B stamps")
            except RuntimeError:
                pass
        # Full-route --step=4 (160 dense vs 160 dense) MUST PASS!
        out_mp4.unlink(missing_ok=True)
        with mock.patch.object(fa, "_detect_gpu_video_caps", return_value={"cuda_decode": False, "scale_cuda": False, "nvenc": False}), \
             mock.patch.object(fa, "_probe_video_meta", return_value=(1920, 864, 5.3, 160)), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda cmd, **kw: FakeEnc(GoodSinkStream(out_mp4), rc=0) if kw.get("stdin") is sp.PIPE else FakeDec(s4_a)):
            rc_s4_ok = fa.cmd_compare_video(step4_args)
        assert rc_s4_ok == 0 and out_mp4.is_file()

        # Gate 1h P1-15: Repeated clean 129 after corrupt 192 -> rc == 0; off-modulo disjoint A tail on --step=4 -> FAIL!
        out_mp4.unlink(missing_ok=True)
        (da / "game.log").write_text("[input] replay started at frame 128\n")
        (db / "game.log").write_text("[input] replay started at frame 128\n")
        flip_rep_a = b"".join(_make_stamped_frame(640, 288, f).tobytes() for f in [192, 129, 129] + list(range(130, 228)))
        with mock.patch.object(fa, "_detect_gpu_video_caps", return_value={"cuda_decode": False, "scale_cuda": False, "nvenc": False}), \
             mock.patch.object(fa, "_probe_video_meta", side_effect=lambda mp4: (1920, 864, 3.3, 101 if str(da) in str(mp4) else 100)), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda cmd, **kw: FakeEnc(GoodSinkStream(out_mp4), rc=0) if kw.get("stdin") is sp.PIPE else FakeDec(flip_rep_a if str(da / "part0001.mp4") in cmd else clean_b)):
            rc_frep = fa.cmd_compare_video(args)
        assert rc_frep == 0 and out_mp4.is_file()
        out_mp4.unlink(missing_ok=True)
        (da / "game.log").write_text("[input] replay started at frame 100\n")
        (db / "game.log").write_text("[input] replay started at frame 100\n")
        s4_a_offmod = b"".join(
            _make_stamped_frame(640, 288, f).tobytes()
            for f in list(range(100, 260, 4)) + [501 + 4 * i for i in range(120)]
        )
        s4_b_short = b"".join(_make_stamped_frame(640, 288, f).tobytes() for f in range(100, 260))
        with mock.patch.object(fa, "_detect_gpu_video_caps", return_value={"cuda_decode": False, "scale_cuda": False, "nvenc": False}), \
             mock.patch.object(fa, "_probe_video_meta", return_value=(1920, 864, 5.3, 160)), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda cmd, **kw: FakeEnc(GoodSinkStream(out_mp4), rc=0) if kw.get("stdin") is sp.PIPE else FakeDec(s4_a_offmod if str(da / "part0001.mp4") in cmd else s4_b_short)):
            try:
                fa.cmd_compare_video(step4_args)
                raise AssertionError("Expected RuntimeError for --step=4 off-modulo disjoint A tail")
            except RuntimeError:
                pass

        # Final attempt fails on stdin.close() even with rc=0 -> MUST raise RuntimeError!
        out_mp4.unlink(missing_ok=True)
        (da / "game.log").write_text("[input] replay started at frame 100\n")
        (db / "game.log").write_text("[input] replay started at frame 100\n")
        with mock.patch.object(fa, "_detect_gpu_video_caps", return_value={"cuda_decode": False, "scale_cuda": False, "nvenc": False}), \
             mock.patch.object(fa, "_probe_video_meta", return_value=(1920, 864, 2.0, 35)), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda cmd, **kw: FakeEnc(CloseFailStream(out_mp4), rc=0) if kw.get("stdin") is sp.PIPE else FakeDec(stream_b)):
            try:
                fa.cmd_compare_video(args)
                raise AssertionError("Expected RuntimeError when final stdin.close() fails")
            except RuntimeError:
                pass
        assert not out_mp4.exists()


def test_p1_thread_cap_and_p2_fork_safe_lock() -> None:
    env = os.environ.copy()
    env["OPENBLAS_NUM_THREADS"] = "32"
    env["OMP_NUM_THREADS"] = "16"
    env["MKL_NUM_THREADS"] = "8"
    out = sp.check_output(
        [
            sys.executable, "-c",
            "import os, sys; sys.path.insert(0, 'tools'); import findx8_autotest; "
            "print(os.environ['OMP_NUM_THREADS'], os.environ['OPENBLAS_NUM_THREADS'], os.environ['MKL_NUM_THREADS'])",
        ],
        cwd=REPO_ROOT, env=env, text=True,
    ).strip()
    assert out == "2 2 2", f"Expected hard thread ceiling '2 2 2', got {out!r}"

    # Multi-thread mutual exclusion + same-thread re-entrancy
    active = 0
    max_active = 0
    guard = threading.Lock()

    def worker() -> None:
        nonlocal active, max_active
        with fa._video_gpu_lock():
            with fa._video_gpu_lock():
                with guard:
                    active += 1
                    max_active = max(max_active, active)
                time.sleep(0.05)
                with guard:
                    active -= 1

    threads = [threading.Thread(target=worker) for _ in range(3)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    assert max_active == 1

    # Gate 1d P2-9: Cross-TMPDIR processes MUST resolve the exact same canonical shared lock path!
    with mock.patch.dict(os.environ, {"TMPDIR": "/tmp"}, clear=False):
        p_tmp = fa._get_video_lock_path()
    with mock.patch.dict(os.environ, {"TMPDIR": "/dev/shm"}, clear=False):
        p_shm = fa._get_video_lock_path()
    assert p_tmp == p_shm, f"Cross-TMPDIR lock split! /tmp->{p_tmp} vs /dev/shm->{p_shm}"

    # Real fork-while-other-thread-holds-_video_gpu_lock() (BOTH Python RLock AND OS flock FD!)
    # Child closes inherited lock FD in after_in_child, parent releases, and child acquires without self-deadlock.
    fork_code = (
        "import os, sys, threading, time; sys.path.insert(0, 'tools'); import findx8_autotest as fa; "
        "held = threading.Event(); release = threading.Event()\n"
        "def holder():\n"
        "    with fa._video_gpu_lock():\n"
        "        held.set(); release.wait(5)\n"
        "t = threading.Thread(target=holder, daemon=True); t.start(); assert held.wait(2)\n"
        "pid = os.fork()\n"
        "if pid == 0:\n"
        "    with fa._video_gpu_lock():\n"
        "        os._exit(0)\n"
        "time.sleep(0.1); release.set(); t.join(2)\n"
        "_, st = os.waitpid(pid, 0); sys.exit(0 if os.WIFEXITED(st) and os.WEXITSTATUS(st) == 0 else 1)\n"
    )
    fork_res = sp.run([sys.executable, "-c", fork_code], cwd=REPO_ROOT, timeout=5, capture_output=True, text=True)
    assert fork_res.returncode == 0, f"Fork-while-locked child deadlocked or failed: {fork_res.stderr}"

    # Gate 1f P2-9: Fork INSIDE `with fa._video_gpu_lock():` -> child opens unrelated file reusing the closed fd,
    # lets inherited lock context unwind cleanly, and verifies os.fstat(new_fd) succeeds (NO EBADF double-close!).
    fork_fd_reuse_code = (
        "import os, sys, tempfile; sys.path.insert(0, 'tools'); import findx8_autotest as fa\n"
        "new_fd = None\n"
        "is_child = False\n"
        "with fa._video_gpu_lock():\n"
        "    pid = os.fork()\n"
        "    if pid == 0:\n"
        "        is_child = True\n"
        "        new_fd = os.open('/dev/null', os.O_RDONLY)\n"
        "if is_child:\n"
        "    st = os.fstat(new_fd)\n"
        "    os.close(new_fd)\n"
        "    os._exit(0 if st is not None else 2)\n"
        "_, wst = os.waitpid(pid, 0)\n"
        "sys.exit(0 if os.WIFEXITED(wst) and os.WEXITSTATUS(wst) == 0 else 1)\n"
    )
    reuse_res = sp.run([sys.executable, "-c", fork_fd_reuse_code], cwd=REPO_ROOT, timeout=5, capture_output=True, text=True)
    assert reuse_res.returncode == 0, f"Forked child closed reused fd (EBADF regression): {reuse_res.stderr}"


def test_p2_pressure_vs_eviction_observability() -> None:
    with tempfile.TemporaryDirectory(prefix="totk_log_test_") as td:
        p1 = Path(td) / "pressure_only.log"
        p1.write_text(
            "[vk] memory/VMA pressure trigger: vma=49000 avail=500MB\n"
            "[vk] pressure-trigger: vma=49500 avail=480MB\n"
        )
        info1 = fa._parse_game_log_fd(p1)
        assert info1["pressure_events"] == 2 and info1["eviction_count"] == 0

        # Interleaved unrelated log lines (>50 lines!) between legacy pressure reclaim & generic summary must NOT
        # double-count, AND exact v90e/v90f tokens ([vk] pressure-trigger:, [vk] pipe-evict: count=..., [vk] prog-evict: count=...) must match!
        p2 = Path(td) / "interleaved_reclaim.log"
        gap = "".join(f"[audio] unrelated thread log line {i}\n" for i in range(55))
        p2.write_text(
            "[vk] pressure-trigger: vma=49000 avail=500MB rss=6100MB\n"
            "[vk] pressure reclaim: destroyed=9 pipelines kept=233 vma=49000 avail=500MB\n"
            + gap +
            "[vk] pipelines: 9 unused ones destroyed, 233 kept\n"
            "[vk] pipe-evict: count=4 kept=229 reason=pressure\n"
            "[vk] prog-evict: count=3 pipe_keys=5 kept=618 reason=pressure\n"
        )
        info2 = fa._parse_game_log_fd(p2)
        assert info2["pressure_events"] == 1
        assert info2["eviction_count"] == 3, f"Expected 3 non-double-counted evictions, got {info2}"
        assert info2["evicted_pipelines"] == 13
        assert info2["evicted_programs"] == 3

        # Gate 1d P2-12: 65 distinct legacy reclaim records followed by 65 matching summaries -> exact 65 (NOT 66!)
        p3 = Path(td) / "legacy_65.log"
        lines_65 = [f"[vk] pressure reclaim: destroyed={i + 1} pipelines kept=100" for i in range(65)]
        lines_65 += [f"[vk] pipelines: {i + 1} unused ones destroyed, 100 kept" for i in range(65)]
        p3.write_text("\n".join(lines_65) + "\n")
        info3 = fa._parse_game_log_fd(p3)
        assert info3["eviction_count"] == 65, f"Expected exact 65 deduplicated legacy evictions, got {info3['eviction_count']}"


def test_wifi_adb_auto_reconnect() -> None:
    # 1. Default mode (FINDX8_WIFI_RECONNECT=0): STRICT USB-only (`usb:` token required).
    #    Already-online TCP AND colonless wireless mDNS MUST be rejected when no `usb:` device exists!
    devices_net_only = (
        "List of devices attached\n"
        "127.0.0.1:42519        device product:CPH2651 transport_id:2\n"
        "adb-856D59B6-abc._adb-tls-connect._tcp  device product:CPH2651 transport_id:3\n"
    )
    devices_usb_and_net = (
        devices_net_only
        + f"{fa.FINDX8_SERIALNO}  device usb:1-2 product:CPH2651 transport_id:4\n"
    )

    def fake_run_usb(cmd, **kw):
        if "getprop ro.serialno" in cmd:
            return sp.CompletedProcess(cmd, 0, stdout=f"{fa.FINDX8_SERIALNO}\n", stderr="")
        if "get-state" in cmd:
            return sp.CompletedProcess(cmd, 1, stdout="offline\n", stderr="")
        return sp.CompletedProcess(cmd, 0, stdout="", stderr="")

    with mock.patch.dict(os.environ, {"FINDX8_WIFI_RECONNECT": "0"}), \
         mock.patch.object(fa.sp, "check_output", return_value=devices_net_only), \
         mock.patch.object(fa.sp, "run", side_effect=fake_run_usb), \
         mock.patch.object(fa, "_reconnect_findx8_wifi_adb", side_effect=AssertionError("Must not scan Wi-Fi")):
        try:
            fa.discover_findx8(None)
            raise AssertionError("Default USB-only mode must NOT select TCP or mDNS endpoints")
        except RuntimeError:
            pass

    with mock.patch.dict(os.environ, {"FINDX8_WIFI_RECONNECT": "0"}), \
         mock.patch.object(fa.sp, "check_output", return_value=devices_usb_and_net), \
         mock.patch.object(fa.sp, "run", side_effect=fake_run_usb), \
         mock.patch.object(fa, "_reconnect_findx8_wifi_adb", side_effect=AssertionError("Must not scan Wi-Fi")):
        dev_usb = fa.discover_findx8(None)
        assert dev_usb.serial == fa.FINDX8_SERIALNO

    # 2. Option-like relay string rejected against SSH option injection
    try:
        fa._validate_ssh_relay("-oProxyCommand=id")
        raise AssertionError("Expected ValueError on option-like relay")
    except ValueError:
        pass

    # 3. Opt-in mode (FINDX8_WIFI_RECONNECT=1): uses ephemeral local port, recovers offline endpoint,
    #    tears down non-ADB SSH tunnel even if adb disconnect raises, and tracks ctl_sock on returned AdbDevice!
    seen_cmds: list[list[str]] = []
    ephemeral_ports = iter([41111, 42222])

    def fake_run(cmd, **kw):
        seen_cmds.append(list(cmd))
        if cmd[:2] == ["adb", "disconnect"]:
            if cmd[2] == "127.0.0.1:41111":
                raise OSError("simulated adb disconnect failure")
            return sp.CompletedProcess(cmd, 0, stdout="disconnected\n", stderr="")
        if cmd[:2] == ["adb", "connect"]:
            return sp.CompletedProcess(cmd, 0, stdout=f"connected to {cmd[2]}\n", stderr="")
        if cmd[0] == "ssh":
            return sp.CompletedProcess(cmd, 0, stdout="", stderr="")
        if cmd[:3] == ["adb", "-s", "127.0.0.1:41111"] and "get-state" in cmd:
            return sp.CompletedProcess(cmd, 1, stdout="offline\n", stderr="")
        if cmd[:3] == ["adb", "-s", "127.0.0.1:42222"] and "get-state" in cmd:
            return sp.CompletedProcess(cmd, 0, stdout="device\n", stderr="")
        if cmd[:3] == ["adb", "-s", "127.0.0.1:42222"] and "getprop ro.serialno" in cmd:
            return sp.CompletedProcess(cmd, 0, stdout=f"{fa.FINDX8_SERIALNO}\n", stderr="")
        if cmd[:3] == ["adb", "-s", "127.0.0.1:36939"] and "get-state" in cmd:
            return sp.CompletedProcess(cmd, 1, stdout="offline\n", stderr="")
        return sp.CompletedProcess(cmd, 0, stdout="", stderr="")

    devices_offline = "List of devices attached\n127.0.0.1:36939        offline transport_id:1\n"
    with mock.patch.dict(os.environ, {"FINDX8_WIFI_RECONNECT": "1"}), \
         mock.patch.object(fa.sp, "check_output", return_value=devices_offline), \
         mock.patch.object(fa.sp, "run", side_effect=fake_run), \
         mock.patch.object(fa, "_is_direct_host_reachable", return_value=False), \
         mock.patch.object(fa, "_alloc_local_ephemeral_port", side_effect=lambda: next(ephemeral_ports)), \
         mock.patch.object(fa, "_scan_tcp_ports_via_relay", return_value=[37111, 39888]):
        dev = fa.discover_findx8(None)
        assert dev.serial == "127.0.0.1:42222"
        assert dev.relay_ctl_sock is not None
        assert ["adb", "disconnect", "127.0.0.1:36939"] in seen_cmds
        assert any(c[0] == "ssh" and "-O" in c and "exit" in c for c in seen_cmds), "Must tear down non-ADB SSH tunnel even if adb disconnect raises"
        dev.close_relay()
        assert dev.relay_ctl_sock is None

    # 4. Gate 1f P2-10: _teardown_ssh_sock must NOT unlink live socket if ssh -O exit fails, AND must unlink on rc=0!
    with tempfile.TemporaryDirectory(prefix="totk_sock_") as td:
        sock = Path(td) / "ctl.sock"
        sock.write_bytes(b"live")
        with mock.patch.object(fa.sp, "run", return_value=sp.CompletedProcess(["ssh"], 1, stdout="", stderr="busy")):
            fa._teardown_ssh_sock(sock, "user@host")
        assert sock.exists(), "Live SSH control socket must NOT be unlinked when ssh -O exit fails"
        with mock.patch.object(fa.sp, "run", return_value=sp.CompletedProcess(["ssh"], 0, stdout="", stderr="")):
            fa._teardown_ssh_sock(sock, "user@host")
        assert not sock.exists(), "SSH control socket should be unlinked once ssh -O exit succeeds"

    # 5. Gate 1f P2-10: Strict <=15.0s deadline across direct scan + relay scan + connect + disconnect + teardown!
    clock = [0.0]

    def fake_mono() -> float:
        return clock[0]

    def fake_run_slow(cmd, **kw):
        tmo = kw.get("timeout") or 1.0
        clock[0] += min(float(tmo), 2.5)
        if cmd[:2] == ["adb", "connect"]:
            return sp.CompletedProcess(cmd, 0, stdout="connected", stderr="")
        if "get-state" in cmd:
            return sp.CompletedProcess(cmd, 1, stdout="offline", stderr="")
        return sp.CompletedProcess(cmd, 0, stdout="", stderr="")

    with mock.patch.object(fa.time, "monotonic", side_effect=fake_mono), \
         mock.patch.object(fa, "_is_direct_host_reachable", return_value=False), \
         mock.patch.object(fa, "_scan_tcp_ports_via_relay", side_effect=lambda *a, **kw: (clock.__setitem__(0, clock[0] + 6.0) or [37111, 37222, 37333, 37444])), \
         mock.patch.object(fa, "_alloc_local_ephemeral_port", side_effect=iter([41001, 41002, 41003, 41004])), \
         mock.patch.object(fa.sp, "run", side_effect=fake_run_slow):
        res_dead = fa._reconnect_findx8_wifi_adb(deadline_s=15.0)
        assert res_dead is None
        assert clock[0] <= 15.0, f"Wi-Fi reconnect exceeded 15.0s deadline: {clock[0]:.2f}s"

    # 6. Gate 1g P2-10: Stalled DNS resolver in _scan_tcp_ports_local MUST return promptly at deadline without waiting for executor!
    t0_dns = time.monotonic()
    with mock.patch.object(fa.socket, "getaddrinfo", side_effect=lambda *a, **kw: time.sleep(4.0)):
        ports_dns = fa._scan_tcp_ports_local("slow-dns.invalid", 37000, 37002, deadline=t0_dns + 0.25)
    dt_dns = time.monotonic() - t0_dns
    assert ports_dns == [] and dt_dns < 1.0, f"Stalled DNS resolver outlived deadline ({dt_dns:.2f}s)"


def test_p1_perf60_soak_and_thermal_gates() -> None:
    # 1. _check_device_thermal_file catches thermal_stop, timeout, empty file, AND over-limit samples without marker (P2-7)
    with tempfile.TemporaryDirectory(prefix="totk_therm_") as td:
        tp = Path(td) / "thermal.txt"
        tp.write_text("17:00:00 bat_deci=350 skin=38.0 soc=80.0\n")
        assert fa._check_device_thermal_file(tp) == (True, None)
        tp.write_text("")
        assert fa._check_device_thermal_file(tp) == (False, "empty_thermal_log")
        tp.write_text("17:00:00 bat_deci=431 skin=47.8 soc=95.0\n")
        ok_hi, err_hi = fa._check_device_thermal_file(tp)
        assert not ok_hi and err_hi and "thermal_limit_exceeded" in err_hi
        tp.write_text("17:00:00 bat_deci=435 skin=47.5 soc=94.0\nthermal_stop\n")
        assert fa._check_device_thermal_file(tp) == (False, "thermal_stop")
        tp.write_text("17:00:00 bat_deci=350 skin=38.0 soc=80.0\ntimeout\n")
        assert fa._check_device_thermal_file(tp) == (False, "timeout")
        # Gate 1f P2-7: single-field hot OR truncated/malformed rows MUST FAIL!
        tp.write_text("17:00:00 bat_deci=431 skin=\n")
        ok_b, err_b = fa._check_device_thermal_file(tp)
        assert not ok_b and err_b and "thermal_limit_exceeded" in err_b, f"Hot bat_deci with empty skin must fail: {(ok_b, err_b)}"
        tp.write_text("17:00:00 bat_deci= skin=48.0\n")
        ok_s, err_s = fa._check_device_thermal_file(tp)
        assert not ok_s and err_s and "thermal_limit_exceeded" in err_s, f"Hot skin with empty bat_deci must fail: {(ok_s, err_s)}"
        tp.write_text("17:00:00 bat_deci=350 skin=\n")
        ok_tr, err_tr = fa._check_device_thermal_file(tp)
        assert not ok_tr and err_tr and "malformed_thermal_sample" in err_tr, f"Truncated safe row must fail: {(ok_tr, err_tr)}"

    # 2. perf60 with 0 [vk] windows OR warmup-only [vk] windows (Gate 1d P2-8) MUST return 1 (never 0!),
    #    must pass LARECOMP_SETTINGS pointing to scratch dir (Gate 1f P0-5), and failed am start must NOT force-stop (P1-12)!
    HEX64 = "c" * 64

    class DummyDev:
        def __init__(self, out_log: str = "", fail_am_start: bool = False) -> None:
            self.out_log = out_log
            self.fail_am_start = fail_am_start
            self.cmds: list[str] = []

        def sh(self, cmd: str, check: bool = True, timeout: float | None = None) -> str:
            self.cmds.append(cmd)
            if "am start" in cmd and self.fail_am_start:
                raise RuntimeError("simulated am start failure")
            if "echo EXISTS || echo FREE" in cmd:
                return "FREE"
            if "__INI_FOUND__" in cmd:
                return "__INI_NONE__\n"
            if "readlink -f \"$1\"" in cmd:
                return "/data/files/real_save"
            if "readlink -f files " in cmd:
                return "/data/files"
            if "sha256sum" in cmd and "find " in cmd:
                return f"F {HEX64}  files/real_save/save_0/slot_00/progress.sav\n__MANIFEST_OK__\n"
            if "totkrecompandroid.ini" in cmd and "sha256sum" in cmd:
                return "__ABSENT__"
            return ""

        def pull(self, src: str, dst: Path) -> None:
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_text(self.out_log)

    for tag_n, log_content in [
        ("p60_empty", "just boot log, zero vk windows\n"),
        (
            "p60_warmup_only",
            "17:00:01.000 [vk] t=10.0 frame 100 30.0 fps max 34ms level 0 "
            "(1000 draws, 0 skipped, 50 passes, 10 dispatches (2 chained), "
            "3 flushes, wait 5ms, compile 0 (waited 0ms), "
            "fbcopy 0 (read 0, breaks 0), gpu mem 1842MB)\n",
        ),
    ]:
        with tempfile.TemporaryDirectory(prefix="totk_perf60_gate_") as td:
            p60_args = argparse.Namespace(
                serial=None, hotlib=None, extra_env="", tag=tag_n, out_dir=str(Path(td) / "out"),
                cool_wait=False, keep_device_files=False, save="real_save", duration=0, warmup=30.0,
                input_start_frame=850, fps_mode=None,
            )
            ddev = DummyDev(out_log=log_content)
            with mock.patch.object(fa, "discover_findx8", return_value=ddev), \
                 mock.patch.object(fa, "assert_app_stopped"), \
                 mock.patch.object(fa, "ensure_start_thermal"), \
                 mock.patch.object(fa, "get_pid", return_value=1234):
                rc = fa.cmd_perf60(p60_args)
                assert rc == 1, f"perf60 ({tag_n}) MUST fail (rc=1), got {rc}"
                am_cmds = [c for c in ddev.cmds if "am start" in c]
                assert am_cmds and f"LARECOMP_SETTINGS={fa.FILES_INT}/_autotest_" in am_cmds[0], (
                    f"perf60 must isolate totkrecompandroid.ini via LARECOMP_SETTINGS: {am_cmds}"
                )
                stop_cmds = [c for c in ddev.cmds if "am force-stop" in c]
                assert len(stop_cmds) == 1, f"perf60 must NOT fire a second am force-stop after pull: {stop_cmds}"

    # Gate 1f P1-12: failed am start in perf60 MUST NOT call am force-stop in cleanup!
    with tempfile.TemporaryDirectory(prefix="totk_perf60_amfail_") as td:
        p60_fail_args = argparse.Namespace(
            serial=None, hotlib=None, extra_env="", tag="p60_amfail", out_dir=str(Path(td) / "out"),
            cool_wait=False, keep_device_files=False, save="real_save", duration=0, warmup=30.0,
            input_start_frame=850, fps_mode=None,
        )
        ddev_fail = DummyDev(fail_am_start=True)
        with mock.patch.object(fa, "discover_findx8", return_value=ddev_fail), \
             mock.patch.object(fa, "assert_app_stopped"), \
             mock.patch.object(fa, "ensure_start_thermal"):
            try:
                fa.cmd_perf60(p60_fail_args)
                raise AssertionError("Expected RuntimeError when am start fails")
            except RuntimeError:
                pass
        assert not any("am force-stop" in c for c in ddev_fail.cmds), (
            f"Must NOT call am force-stop when am start failed: {ddev_fail.cmds}"
        )

    # Gate 1g P2 spaced default --tag in perf60 with save="Slot A" + tag=None must sanitize cleanly (no ValueError)!
    with tempfile.TemporaryDirectory(prefix="totk_perf60_spacetag_") as td:
        p60_space_args = argparse.Namespace(
            serial=None, hotlib=None, extra_env="", tag=None, out_dir=str(Path(td) / "out"),
            cool_wait=False, keep_device_files=False, save="Slot A", duration=0, warmup=30.0,
            input_start_frame=850, fps_mode=None,
        )
        ddev_sp = DummyDev(out_log="")
        with mock.patch.object(fa, "discover_findx8", return_value=ddev_sp), \
             mock.patch.object(fa, "assert_app_stopped"), \
             mock.patch.object(fa, "ensure_start_thermal"), \
             mock.patch.object(fa, "get_pid", return_value=1234):
            rc_sp = fa.cmd_perf60(p60_space_args)
            assert rc_sp == 1  # expected fail on empty log, NOT ValueError on spaced default tag!

    # Gate 1g P1-12: Verify ALL 3 generated device.sh scripts (tower, ROA, journey) guard bottom am force-stop behind `{tmp_dir}/started`
    src_at = (REPO_ROOT / "tools/findx8_autotest.py").read_text()
    assert src_at.count('if [ -f "{tmp_dir}/started" ]; then am force-stop "{PKG}"') == 3, (
        "All three device.sh scripts (tower, ROA, journey) must guard bottom am force-stop behind started marker"
    )

    # Visual-water save detection & waterfall pose gate:
    # 1. Must prefer v89_water_pad_1796348689 over Construct dialogue save ui89_water_vantage_*
    class WaterSaveDev:
        def sh(self, cmd: str, check: bool = True) -> str:
            if "ls -1t files/" in cmd:
                return "ui89_water_vantage_999\nv89_water_pad_1796348689\n"
            if "v89_water_pad_1796348689" in cmd and "progress.sav" in cmd:
                return "files/v89_water_pad_1796348689/save_0/slot_03/progress.sav"
            if "ui89_water_vantage_" in cmd and "progress.sav" in cmd:
                return "files/ui89_water_vantage_999/save_0/slot_02/progress.sav"
            return ""

    assert fa._detect_water_save(WaterSaveDev(), None) == "v89_water_pad_1796348689"
    # 2. Verify archived real waterfall log passes while wrong Construct dialogue log fails
    w_ref = REPO_ROOT / "android/out/pr5test/native60/water89k_matched/game.log"
    w_bad = REPO_ROOT / "android/out/autotest/v90b_water/game.log"
    if w_ref.is_file():
        ok_w, det_w = fa._check_water_waterfall_pose(w_ref)
        assert ok_w, f"Expected real waterfall log to pass pose check: {det_w}"
    if w_bad.is_file():
        ok_wb, det_wb = fa._check_water_waterfall_pose(w_bad)
        assert not ok_wb, f"Expected Construct dialogue log v90b_water to FAIL waterfall pose check: {det_wb}"

    # 3. soak with thermal violation on target-frame sample MUST fail (rc=1)!
    with tempfile.TemporaryDirectory(prefix="totk_soak_gate_") as td:
        soak_args = argparse.Namespace(
            serial=None, hotlib=None, extra_env="", tag="soak_therm", out_dir=str(Path(td) / "out"),
            cool_wait=False, keep_device_files=False, save="real_save", cycles=1, cycle_secs=25,
        )

        class SoakDev(DummyDev):
            def sh(self, cmd: str, check: bool = True, timeout: float | None = None) -> str:
                if "grep -F '[vk] t='" in cmd:
                    return "[vk] t=30.0 frame 99999 30.0 fps max 33ms level 0 (1000 draws, 0 skipped, 50 passes)"
                return super().sh(cmd, check=check, timeout=timeout)

        sdev = SoakDev(out_log="")
        hot_tel = {"bat_c": 44.0, "skin_c": 48.0, "soc_c": 95.0, "rss_kib": 100000, "vma_cnt": 1000, "watts": 6.0}
        with mock.patch.object(fa, "discover_findx8", return_value=sdev), \
             mock.patch.object(fa, "assert_app_stopped"), \
             mock.patch.object(fa, "ensure_start_thermal"), \
             mock.patch.object(fa, "get_pid", return_value=1234), \
             mock.patch.object(fa, "read_telemetry", return_value=hot_tel):
            rc_s = fa.cmd_soak(soak_args)
            assert rc_s == 1, f"soak with thermal abort on target frame MUST fail (rc=1), got {rc_s}"


def test_p1_pull_and_visual_journey() -> None:
    """Host-only unit tests for pull-journey, visual-journey, 13-col trace parsing, and dynamic menu windows."""
    with tempfile.TemporaryDirectory(prefix="totk_journey_") as td:
        root = Path(td)
        trace_file = root / "user_journey_record.txt"
        # Build realistic 13-col `# totk_input v2` trace spanning Surface, Depths (at_y<-100), Sky (at_y>400),
        # Menu open (Plus=1<<10, Minus=1<<11), and Combat (Y=1<<3, ZL=1<<8, ZR=1<<9)
        rows = [
            "# totk_input v2  ms buttons lx ly rx ry world_step_seconds at_x at_y at_z dir_x dir_y dir_z",
        ]
        for i in range(60):
            ms = i * 33
            if i < 20:
                at_y, dx, dy, dz = 140.0, 0.0, -0.1, 0.99  # Surface
            elif i < 40:
                at_y, dx, dy, dz = -520.5, 0.7, -0.2, 0.68  # Depths
            else:
                at_y, dx, dy, dz = 1150.0, -0.5, 0.0, 0.86  # Sky
            btn = 0
            if i in (5, 6):
                btn = 1 << 10  # Plus (1 rising edge)
            elif i == 12:
                btn = 1 << 11  # Minus (1 rising edge)
            elif i == 25:
                btn = (1 << 3) | (1 << 8)  # Y + ZL (2 combat presses)
            elif i == 45:
                btn = 1 << 9  # ZR (1 combat press)
            # Zero camera on menu frames 5..6
            if i in (5, 6):
                dx = dy = dz = 0.0
            rows.append(f"{ms} {hex(btn)} 0 0 0 0 0.0333333 10.000 {at_y:.3f} -20.000 {dx:.5f} {dy:.5f} {dz:.5f}")
        trace_file.write_text("\n".join(rows) + "\n")

        # 1. parse_journey_trace exact region / button accounting
        meta = fa.parse_journey_trace(trace_file, strict=True)
        assert meta["frames"] == 60 and meta["invalid_rows"] == 0
        assert meta["guided_camera_frames"] == 58
        assert meta["regions"]["surface"]["frames"] == 18
        assert meta["regions"]["depths"]["frames"] == 20 and meta["regions"]["depths"]["spans"] == [[20, 39]]
        assert meta["regions"]["sky"]["frames"] == 20 and meta["regions"]["sky"]["spans"] == [[40, 59]]
        assert meta["menu_opens"]["total"] == 2 and meta["menu_opens"]["plus"] == 1 and meta["menu_opens"]["minus"] == 1
        assert meta["combat_presses"]["total"] == 3 and meta["combat_presses"]["y"] == 1 and meta["combat_presses"]["zl"] == 1 and meta["combat_presses"]["zr"] == 1

        # Invalid header rejected
        bad_trace = root / "bad.txt"
        bad_trace.write_text("not a trace\n0 0x0 0 0 0 0 0.033\n")
        try:
            fa.parse_journey_trace(bad_trace, strict=True)
            raise AssertionError("Expected ValueError on bad trace header")
        except ValueError:
            pass

        # 2. pull-journey pulls trace + totkrecomp.log and writes journey_summary.json (ZERO real ADB)
        bundle_dir = root / "bundle"

        class PullDev:
            def __init__(self) -> None:
                self.pulled: list[tuple[str, Path]] = []

            def pull(self, src: str, dst: Path) -> None:
                self.pulled.append((src, dst))
                dst.parent.mkdir(parents=True, exist_ok=True)
                if src.endswith("user_journey_record.txt"):
                    dst.write_text(trace_file.read_text())
                else:
                    dst.write_text("[input] record -> user_journey_record.txt\n")

        pdev = PullDev()
        pargs = argparse.Namespace(serial=None, record_file=None, out_dir=str(bundle_dir))
        with mock.patch.object(fa, "discover_findx8", return_value=pdev):
            rc_p = fa.cmd_pull_journey(pargs)
        assert rc_p == 0
        assert (bundle_dir / "journey_summary.json").is_file()
        pulled_meta = json.loads((bundle_dir / "journey_summary.json").read_text())
        assert pulled_meta["frames"] == 60 and pulled_meta["regions"]["depths"]["frames"] == 20
        assert len(pdev.pulled) == 2

        # 3a. visual-journey Surface-save defaults via build_parser() (v89_hn_surface_1796348838, boot-input, 1520, anchor=1)
        HEX64 = "d" * 64
        vj_out = root / "vj_out"
        parser = fa.build_parser()
        vj_default_args = parser.parse_args([
            "visual-journey",
            "--trace", str(trace_file),
            "--tag", "vj_surface_def",
            "--out-dir", str(vj_out),
            "--extra-env", "LARECOMP_VK_NOFRAG_FAST=1",
            "--skip-video",
        ])
        assert vj_default_args.save == "v89_hn_surface_1796348838"
        assert vj_default_args.boot_input == fa._DEFAULT_SURFACE_BOOT_INPUT
        assert vj_default_args.start_frame == 1520
        assert vj_default_args.anchor_world == "1"

        class JourneyDev:
            def __init__(self, save_dir_name: str) -> None:
                self.save_dir_name = save_dir_name
                self.cmds: list[str] = []
                self.pushed: list[tuple[Path, str]] = []

            def sh(self, cmd: str, check: bool = True, timeout: float | None = None) -> str:
                self.cmds.append(cmd)
                if "echo EXISTS || echo FREE" in cmd:
                    return "FREE"
                if "__INI_FOUND__" in cmd:
                    return "__INI_NONE__\n"
                if "readlink -f \"$1\"" in cmd:
                    return f"/data/files/{self.save_dir_name}"
                if "readlink -f files " in cmd:
                    return "/data/files"
                if "sha256sum" in cmd and "find " in cmd:
                    return f"F {HEX64}  files/{self.save_dir_name}/save_0/slot_00/progress.sav\n__MANIFEST_OK__\n"
                if "totkrecompandroid.ini" in cmd and "sha256sum" in cmd:
                    return "__ABSENT__"
                return ""

            def push(self, src: Path, dst: str) -> None:
                self.pushed.append((src, dst))

            def pull(self, src: str, dst: Path) -> None:
                if src.endswith("totkrecomp.log"):
                    dst.write_text(
                        "[input] replay <- journey.txt (60 samples, start frame 1520)\n"
                        "[fd] f=1530 sub=100 iss=100 1600x896/25\n"
                        "[input] replay finished at frame 1581\n"
                    )
                else:
                    (dst / "thermal.txt").write_text("23:00:00 bat_deci=360 skin=38.0 soc=75.0\n")

        jdev = JourneyDev("v89_hn_surface_1796348838")
        with mock.patch.object(fa, "discover_findx8", return_value=jdev), \
             mock.patch.object(fa, "assert_app_stopped"), \
             mock.patch.object(fa, "ensure_start_thermal"):
            rc_vj = fa.cmd_visual_journey(vj_default_args)
        assert rc_vj == 0, f"Expected visual-journey default surface smoke to PASS, got rc={rc_vj}"
        dev_sh_txt = (vj_out / "device.sh").read_text()
        for req_kv in (
            f"LARECOMP_INPUT={fa._DEFAULT_SURFACE_BOOT_INPUT}",
            "LARECOMP_INPUT_FRAME_SYNC=1",
            "LARECOMP_INPUT_GUIDE=1",
            "LARECOMP_INPUT_START_FRAME=1520",
            "LARECOMP_INPUT_ANCHOR_WORLD=1",
            "LARECOMP_TOUCH_DIRECT=0",
            "LARECOMP_MOTION_TEST=0,0,0",
            "LARECOMP_FRAME_STAMP=1",
            "LARECOMP_NO_USER_INPUT=1",
            "LARECOMP_VK_NOFRAG_FAST=1",
            f"LARECOMP_SETTINGS={fa.FILES_INT}/_autotest_",
        ):
            assert req_kv in dev_sh_txt, f"Missing {req_kv} in visual-journey device.sh"
        assert 'if [ -f "' in dev_sh_txt and 'started" ]; then am force-stop' in dev_sh_txt

        # 3b. visual-journey custom overrides (--boot-input "" omits LARECOMP_INPUT, --start-frame 1, --anchor-world 0)
        vj_out_title = root / "vj_out_title"
        vj_title_args = parser.parse_args([
            "visual-journey",
            "--trace", str(trace_file),
            "--save", "v90_user_journey_origin",
            "--boot-input", "",
            "--start-frame", "1",
            "--anchor-world", "0",
            "--tag", "vj_title",
            "--out-dir", str(vj_out_title),
            "--skip-video",
        ])
        jdev_title = JourneyDev("v90_user_journey_origin")
        with mock.patch.object(fa, "discover_findx8", return_value=jdev_title), \
             mock.patch.object(fa, "assert_app_stopped"), \
             mock.patch.object(fa, "ensure_start_thermal"):
            rc_vjt = fa.cmd_visual_journey(vj_title_args)
        assert rc_vjt == 0
        dev_sh_title = (vj_out_title / "device.sh").read_text()
        assert "LARECOMP_INPUT=" not in dev_sh_title, "Empty --boot-input must omit LARECOMP_INPUT"
        assert "LARECOMP_INPUT_START_FRAME=1," in dev_sh_title
        assert "LARECOMP_INPUT_ANCHOR_WORLD=0," in dev_sh_title

        # 3c. Reject unsafe --boot-input BEFORE touching ADB
        for bad_bi in (
            "240:A:5,LARECOMP_SETTINGS=/bad",
            "240:A:5 LARECOMP_SAVE_DIR=/bad",
            "240:A:5;id",
            "240:A:5\nLARECOMP_NO_LAUNCHER=0",
            "240:A:'5'",
            "not_valid",
        ):
            try:
                fa._validate_boot_input(bad_bi)
                raise AssertionError(f"Expected ValueError for unsafe --boot-input {bad_bi!r}")
            except ValueError:
                pass

        # 4. Dynamic user-journey menu window detection (Weapon Menu opened at f=5100..5125, outside tower 2085..2260!)
        dyn_dir = root / "dyn_menu"
        dyn_dir.mkdir()
        p_dm = dyn_dir / "part0001.mp4"
        p_dm.write_bytes(b"dm")
        (dyn_dir / "game.log").write_text(
            "replay started at frame 1\n"
            + "\n".join(f"[fd] f={f} sub=100 iss=100 898x984/3f" for f in range(5100, 5126))
            + "\n"
        )
        dm_frames = []
        for f in range(5100, 5126):
            im = _make_stamped_frame(480, 216, f, rgb=(128, 128, 128))
            if f == 5112:
                for k in range(8):
                    im[50 + k * 8, 340 + k * 4] = [255, 0, 255]
            dm_frames.append(im.tobytes())
        dm_bytes = b"".join(dm_frames)

        class FakeDynProc:
            def __init__(self, payload: bytes) -> None:
                self.stdout = io.BytesIO(payload)

            def terminate(self) -> None:
                pass

            def wait(self) -> int:
                return 0

        with mock.patch.object(fa, "_probe_video_info", return_value=(480, 216, 1.0)), \
             mock.patch.object(fa, "_build_ffmpeg_decode_cmds", side_effect=lambda mp4, **kw: [["ffmpeg", str(mp4)]]), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda cmd, **kw: FakeDynProc(dm_bytes)):
            r_dyn = fa.audit_menu_link_shimmer(dyn_dir, parts=[p_dm], expect_menu=False, dynamic_menu_windows=True)
            assert r_dyn["menu_link_status"] == "fail" and r_dyn["menu_link_rainbow_px_max"] == 8, (
                f"Dynamic user-journey menu window at f=5100..5125 must detect 8 impulses: {r_dyn}"
            )


def test_p1_dive_black_flash_gate() -> None:
    """Verify transient 1..4 frame full-black dive flashes FAIL while gradual 12-frame dark fades PASS."""
    class FakeVidProc:
        def __init__(self, payload: bytes) -> None:
            self.stdout = io.BytesIO(payload)

        def terminate(self) -> None:
            pass

        def wait(self) -> int:
            return 0

    with tempfile.TemporaryDirectory(prefix="totk_dive_black_") as td:
        root = Path(td)

        # Case A: 1-frame black flash at f=1600 + 2-frame black flash at f=1620..1621 -> MUST FAIL & save triplets!
        run_hit = root / "dive_flash_hit"
        run_hit.mkdir()
        (run_hit / "part0001.mp4").write_bytes(b"hit")
        frames_range = list(range(1580, 1650))
        (run_hit / "game.log").write_text(
            "replay started at frame 1580\n"
            + "\n".join(f"[fd] f={f} sub=100 iss=100 1600x896/25" for f in frames_range)
            + "\n"
        )
        hit_frames = []
        for f in frames_range:
            rgb = (2, 2, 2) if f in (1600, 1620, 1621) else (90, 100, 110)
            hit_frames.append(_make_stamped_frame(480, 216, f, rgb=rgb).tobytes())
        hit_bytes = b"".join(hit_frames)
        shot_dir = run_hit / "audit_pngs"
        with mock.patch.object(fa, "_probe_video_meta", return_value=(1920, 864, 2.5, len(frames_range))), \
             mock.patch.object(fa, "_probe_video_info", return_value=(1920, 864, 2.5)), \
             mock.patch.object(fa, "_build_ffmpeg_decode_cmds", return_value=[["fake_cpu"]]), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda *a, **kw: FakeVidProc(hit_bytes)):
            rep_hit = fa.scan_full_video_pulses(run_hit, screenshot_dir=shot_dir, require_tower_rois=False)
        assert rep_hit["verdict"] == "FAIL", f"Expected FAIL on 1f+2f black flashes, got {rep_hit}"
        assert rep_hit["dive_black_flash_count"] == 2, f"Expected 2 dive_black_flashes, got {rep_hit['dive_black_flashes']}"
        assert [(e["frame"], e["dur"]) for e in rep_hit["dive_black_flashes"]] == [(1600, 1), (1620, 2)]
        assert "dive_black_flashes=2" in rep_hit["fail_reasons"]
        assert (shot_dir / "dive_black_f1600_triplet.png").is_file()
        assert (shot_dir / "dive_black_f1620_triplet.png").is_file()

        # Case B: Gradual 12-frame dark fade (Chasm darkness / loading fade) -> MUST NOT false-positive (0 flashes, PASS)!
        run_fade = root / "dive_gradual_fade"
        run_fade.mkdir()
        (run_fade / "part0001.mp4").write_bytes(b"fade")
        fade_range = list(range(1580, 1660))
        (run_fade / "game.log").write_text(
            "replay started at frame 1580\n"
            + "\n".join(f"[fd] f={f} sub=100 iss=100 1600x896/25" for f in fade_range)
            + "\n"
        )
        # Smooth ramp down over 4 frames, 12 dark frames (<10 luma), smooth ramp up over 4 frames
        fade_luma = {
            1600: 70, 1601: 50, 1602: 32, 1603: 18,
            **{f: 3 for f in range(1604, 1616)},
            1616: 18, 1617: 32, 1618: 50, 1619: 70,
        }
        fade_frames = []
        for f in fade_range:
            v = fade_luma.get(f, 90)
            fade_frames.append(_make_stamped_frame(480, 216, f, rgb=(v, v, v)).tobytes())
        fade_bytes = b"".join(fade_frames)
        with mock.patch.object(fa, "_probe_video_meta", return_value=(1920, 864, 2.7, len(fade_range))), \
             mock.patch.object(fa, "_probe_video_info", return_value=(1920, 864, 2.7)), \
             mock.patch.object(fa, "_build_ffmpeg_decode_cmds", return_value=[["fake_cpu"]]), \
             mock.patch.object(fa.sp, "Popen", side_effect=lambda *a, **kw: FakeVidProc(fade_bytes)):
            rep_fade = fa.scan_full_video_pulses(run_fade, require_tower_rois=False)
        assert rep_fade["dive_black_flash_count"] == 0, f"Gradual 12-frame dark fade must NOT false-positive: {rep_fade}"
        assert rep_fade["verdict"] == "PASS", f"Expected clean PASS on gradual dark fade, got {rep_fade}"


def test_p1_npu_fg_env_allowlist() -> None:
    """v92 NPU FrameGen/SR env vars are allowlisted while path vars stay rejected."""
    ok = fa.validate_extra_env("LARECOMP_NPU_FG=1,LARECOMP_NPU_API=auto,LARECOMP_NPU_SR=1,LARECOMP_FG_BACKEND=npu,LARECOMP_LSFG_PRE_HUD=1,LARECOMP_NPU_FG_GRID=480x270")
    assert len(ok) == 6 and "LARECOMP_NPU_FG=1" in ok and "LARECOMP_NPU_API=auto" in ok and "LARECOMP_NPU_SR=1" in ok, f"Unexpected tokens: {ok}"
    rejected = False
    try:
        fa.validate_extra_env("LARECOMP_NPU_WEIGHTS=/tmp/x")
    except ValueError:
        rejected = True
    assert rejected, "Path env var LARECOMP_NPU_WEIGHTS must remain blocked in validate_extra_env"


class AutotestGatesTest(unittest.TestCase):
    def test_p0_save_and_tmp_cleanup_safety(self) -> None:
        test_p0_save_and_tmp_cleanup_safety()

    def test_p1_parse_vk_windows_archived_logs(self) -> None:
        test_p1_parse_vk_windows_archived_logs()

    def test_p1_joint_rgb_5x5_shimmer_and_navy_mask(self) -> None:
        test_p1_joint_rgb_5x5_shimmer_and_navy_mask()

    def test_p1_no_pass_without_evidence_and_partial_fallback(self) -> None:
        test_p1_no_pass_without_evidence_and_partial_fallback()

    def test_p1_full_route_nvenc_retry_and_close_error(self) -> None:
        test_p1_full_route_nvenc_retry_and_close_error()

    def test_p1_thread_cap_and_p2_fork_safe_lock(self) -> None:
        test_p1_thread_cap_and_p2_fork_safe_lock()

    def test_p2_pressure_vs_eviction_observability(self) -> None:
        test_p2_pressure_vs_eviction_observability()

    def test_wifi_adb_auto_reconnect(self) -> None:
        test_wifi_adb_auto_reconnect()

    def test_p1_perf60_soak_and_thermal_gates(self) -> None:
        test_p1_perf60_soak_and_thermal_gates()

    def test_p1_pull_and_visual_journey(self) -> None:
        test_p1_pull_and_visual_journey()

    def test_p1_dive_black_flash_gate(self) -> None:
        test_p1_dive_black_flash_gate()

    def test_p1_npu_fg_env_allowlist(self) -> None:
        test_p1_npu_fg_env_allowlist()


def main() -> int:
    tests = [
        test_p0_save_and_tmp_cleanup_safety,
        test_p1_parse_vk_windows_archived_logs,
        test_p1_joint_rgb_5x5_shimmer_and_navy_mask,
        test_p1_no_pass_without_evidence_and_partial_fallback,
        test_p1_full_route_nvenc_retry_and_close_error,
        test_p1_thread_cap_and_p2_fork_safe_lock,
        test_p2_pressure_vs_eviction_observability,
        test_wifi_adb_auto_reconnect,
        test_p1_perf60_soak_and_thermal_gates,
        test_p1_pull_and_visual_journey,
        test_p1_dive_black_flash_gate,
        test_p1_npu_fg_env_allowlist,
    ]
    for fn in tests:
        fn()
    print(f"test_autotest_gates: {len(tests)}/{len(tests)} PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
