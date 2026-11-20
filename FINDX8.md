# TOTKDroid trên OPPO Find X8 (Mali-G925) — nhật ký tối ưu & tiếp tục

> Mục tiêu: chơi TOTK (native ARM64, NVN→Vulkan) ổn định + mát trên Find X8 ở **1x native docked (không hạ SCALE/đồ hoạ)**, tự sửa/tối ưu cho
> cộng đồng (repo gốc mamcjr/TOTKDroid). File này tóm tắt tất cả những gì đã làm/đo để làm tiếp.
> Cập nhật: 2026-11-18 (Wave 1–11 Final, commits `7cc3a3b..d99c2d8` trên `main`).

## 1. Thiết bị & điểm nghẽn

- OPPO Find X8 **CPH2651**, ColorOS Android 17, **Dimensity 9400 (MT6991)**.
- GPU **Mali-G925-Immortalis MC12**, driver **r49p1**. 16 GB RAM, màn 120 Hz.
- adb serial `856D59B6DAEIKZV8`.
- **Nút thắt = GPU + băng thông bộ nhớ**, KHÔNG phải CPU (đợi GPU ít hơn không làm tăng fps).
- Mali **không có host import / placed memory** → bộ nhớ global của shader phải đi qua copy CPU
  (gcopy) + arena 128 MB (gres) + danh sách write-back (gc_back). Đây là chi phí lớn.
- GPU tile-based: chi phí loadOp/storeOp, mỗi lần tách pass là store + reload tile; MUTABLE_FORMAT
  render target làm **mất nén AFBC**; feedback loop (decal shader đọc chính target đang ghi).

## 2. Kết quả đo (autotest, 150 s, cùng cảnh hang, reset save mỗi lần, nhiễu ±2 fps)

| Case | env | fps TB | 2s tệ nhất | Vỏ °C | CPU °C |
|---|---|---|---|---|---|
| base (gốc) | BUFCOPY_WAIT=1 | 24.6 | 22.6 | 42.1 | 79.2 |
| early | — | 22.9 | 20.7 | 42.6 | 76.4 |
| pipekeep3000 | PIPE_KEEP=3000 | 28.4 | 26.9 | 43.5 | 81.5 |
| scale075 | SCALE=0.75 | 29.3 | 27.2 | 43.5 | 79.0 |
| fps30 | ini 30fps | 24.8 | 23.2 | 40.3 | 80.3 |
| inplace | FEEDBACK_INPLACE=1 | 29.5 | 27.9 | 40.6 | 78.3 |
| out720 | OUT_LINES=720 | 23.6 | 21.5 | 39.8 | 77.9 |
| scale066 | SCALE=0.66 | 28.6 | 27.5 | 39.6 | 78.9 |
| nomutable | VK_NO_MUTABLE=1 | 29.9 | 29.3 | 40.1 | 76.5 |
| nomut_s075 | NO_MUTABLE+SCALE0.75 | 29.3 | 27.6 | 39.5 | 74.0 |
| **nosplit** | VK_SPLIT_US=0 | 29.8 | 28.8 | **37.6** | **68.8** |
| nochunk | VK_CHUNK_US=0 | 27.7 | 24.9 | 39.0 | 75.0 |
| r1 inpl_pk3000_s075 | INPLACE+PK3000+SCALE0.75 | 29.9 | 29.0 | 38.7 | 68.6 |
| r2 inpl_pk3000_s075 | (lặp lại) | 28.0 | 26.3 | 38.7 | 68.6 |
| **final_short** (bản cuối, ko env thêm) | ini 45fps | **29.2** | **27.9** | **36.6** | **68.0** |
| final_long15 (❌ nhiễm) | ini 45fps | 23.4 | 17.0 | 39.3 | 71.3 |

Bảng đầy đủ (gpu_peak, bufcopies, mọi lần lặp): `android/out/autotest/results.tsv`.

### Có tác dụng (đã gộp vào bản cuối)
- **FEEDBACK_INPLACE** (23→29.5): decal shader đọc thẳng G-buffer đang ghi (layout GENERAL,
  dynamic rendering) thay vì copy 2 target ra rồi đọc. Hình lệch chỉ 108/1.57M px. *Vulkan coi là
  UB nhưng chạy đúng trên r49p1.*
- **VK_NO_MUTABLE** (→29.9, ổn nhất): image không MUTABLE_FORMAT để giữ nén AFBC; chỉ giữ 1 format
  trong viewFormatList.
- **VK_SPLIT_US=0 (nosplit)** (→29.8, **mát nhất**): không tách pass dài giữa chừng trên Mali
  (tách = store+reload tile tốn băng thông).
- **PIPE_KEEP=3000** (24.6→28.4): giữ 3000 pipeline LRU thay vì 1500 (máy ≥11 GB RAM).
- **SCALE 0.75 / 0.66**: 28–29 fps, mát hơn chút (giảm pixel GPU phải vẽ).
- **bufcopy fix**: CopyBufferToBuffer chỉ chờ ĐÚNG submission tạo dữ liệu (trước đó 304 B cũng chờ
  cả GPU).

### Vô dụng / tệ hơn
- **ini 30 fps**: 23–25 fps, răng cưa (ADPF budget 25 ms không giữ nổi). Chế độ 40/45 mượt hơn.
- **OUT_LINES=720** (xuất 720p): 23.6, kém.
- **nochunk / nosplit_nochunk** (gộp submit — gợi ý Gemini): 27 fps, tệ hơn.
- **early bufcopy wait**: 22.9.

### Kết luận thực chiến
- Các cấu hình tốt đều **~30 fps ổn định** (game pace 30 khi không giữ nổi 25 ms/frame).
- **Khuyến nghị chơi**: chế độ khung hình **40/45**, muốn mát hơn thì **SCALE 0.75**. Tắt tiết kiệm
  pin, dùng sạc thật (cổng USB PC 500 mA làm tụt pin khi chơi).
- Chưa có số **chạy dài 15 phút sạch** (lần đo bị nhiễm vì pin tụt 13→9% + tiết kiệm pin tự bật).
  Đây là việc cần đo lại.

## 3. Bản build cuối

- APK: `android/out/totk-dev-mali.apk` — đã cài trên máy (package `com.totkrecompandroid.dev`,
  versionName `0.3.4-beta-dev`, cài 2026-11-18 00:46). Cài song song bản gốc, chung chữ ký debug.
- Mặc định đã bật cho G925: thermal cap + thermal log, FEEDBACK_INPLACE, VK_NO_MUTABLE, nosplit,
  PIPE_KEEP 3000, bufcopy fix, fix video cắt cảnh méo (giữ pane 16:9), import_save qua intent.
- **Toàn bộ thay đổi code (chưa commit)**: `android/out/mali-findx8.patch` (9 file, +187/−10).

## 4. Cách build

```
# JDK Temurin 21 ở ~/tools/jdk, SDK ~/Android/Sdk (NDK 30.0.16248370, cmake 3.30.4/3.31.6)
# deps 1 lần: bash android/deps/build_deps.sh
#   ffmpeg: ANDROID_NDK_LINUX=~/Android/Sdk/ndk/30.0.16248370 bash android/deps/build_ffmpeg.sh
cd android/totkrecompandroid && JAVA_HOME=~/tools/jdk ANDROID_HOME=~/Android/Sdk \
  bash gradlew assembleDebug --no-daemon
```
- gradlew không có +x → chạy bằng `bash gradlew`. Đổi deps phải xoá `app/.cxx` (cache CMake giữ cờ cũ).

## 5. Autotest qua ADB

`android/autotest.sh <label> [LARECOMP_X=..]` — 1 lần chạy có thể so sánh:
1. chờ nguội (`dumpsys thermalservice` SKIN≤37 CPU≤50, chờ pin≥MIN_BATT, game đã tắt),
2. import lại save `/sdcard/Download/totk_save_old.zip` (để mỗi lần cùng điểm),
3. vào thẳng game (`LARECOMP_NO_LAUNCHER=1`), bấm A tới khi load save, đo 150 s + nhiệt mỗi 5 s,
4. ghi 1 dòng vào `android/out/autotest/results.tsv`.

- Cờ qua intent: `--es env "LARECOMP_A=1,LARECOMP_B=2"`; chọn file ini: `LARECOMP_SETTINGS=`.
- ini test trên máy: `/sdcard/Download/totk_test45.ini`, `totk_test30.ini`.
- **Luôn force-stop game sau test + dọn tiến trình nền** (từng bỏ sót 1 tiến trình → máy nóng ran).
- MediaTek: counter 13 MHz được scale đúng ở native mode (đã xác minh).

## 6. Dump game / keys

- hactool gốc (SciresM) **không đọc BKTR mới** của 1.4.3 → dùng fork **leolovenet/hactool**
  (`scratchpad/tools/hactool2`). Nó **không tự mkdir thư mục cha** (in "Saving" rồi im) → phải mkdir trước.
- Keys: `~/.local/share/eden/keys` (prod.keys, title.keys). Build id 1.4.3 = `277178b7dba1b6d4`.
- Dump: PC `/run/media/ruri-meiko/DATA/totk_work/TOTK` (romfs.bin 17,052,625,232 B); máy `/sdcard/TOTK`.

## 7. Gemini (qua CDP) — chốt lại đúng/sai

Chrome chính `~/.local/bin/chrome-remote` (CDP 9333), client `~/tools/cdp.mjs`, `gem_ask.sh`.
Dùng Argon/Hydrogen (KHÔNG 3.1 Pro); Argon hay lỗi → Hydrogen.

Gemini **SAI** ở các điểm (đã kiểm chứng trên máy thật):
- Nói r49p1 có `VK_EXT_attachment_feedback_loop_layout` và `graphics_pipeline_library` — **không có**.
  r49p1 thật có: rasterization_order_attachment_access, dynamic_rendering_local_read,
  shader_tile_image, image_compression_control (xem log `nosplit` với `LARECOMP_VK_LIST_EXT=1`).
- Nói pipeline chỉ vài KB — sai (bằng chứng BOTW 5500 pipeline ~2.3 GB).
- Gộp submit (nochunk) → tệ hơn.
- 40 fps trên màn 120 Hz đã được `vk_between_fps` xử lý.
- `LARECOMP_ADPF30_MS` vô nghĩa (ADPF target 16.7 ms, không có logic 25 ms).

## 8. Việc nên làm tiếp (gợi ý)

1. **Đo lại chạy dài 15 phút sạch** (pin≥35%, TẮT tiết kiệm pin, sạc thật) để xác nhận bản cuối
   giữ ổn định — hàng test còn: final_long15b, walk_old vs walk_final (so hình khi đi bộ), final30,
   final_s075_long15 (queue `android/out/queue10.sh`).
2. **Feedback loop đúng chuẩn** thay cho INPLACE (đang là UB): dùng
   `VK_EXT_rasterization_order_attachment_access` hoặc `dynamic_rendering_local_read` (đều có ở r49p1).
3. **Thermal tuning**: cap 30 fps gần như chưa kích hoạt (status 0–1 suốt); cân nhắc hạ ngưỡng
   `LARECOMP_THERMAL_AT` hoặc theo headroom để giữ mát khi chơi lâu/scene nặng.
4. Cân nhắc commit patch + mở issue/PR lên repo gốc cho cộng đồng (hiện **chưa commit** theo ý user).

## 9. Lưu ý môi trường hiện tại

- **Điện thoại đang rút dây (unplugged)**; khi cắm lại qua máy phụ `rurimeiko@100.117.57.37` (adb `~/.local/opt/scrcpy/adb`, serial `856D59B6DAEIKZV8`), dùng `android/autotest_ssh.sh` (`ADB_MODE=auto` tự chọn USB local / wireless `ip:port` / SSH).
- Save mới nhất người chơi: đã backup an toàn tại `android/out/user_postintro_save_SAFE/` và `android/out/totk_save_postintro_SAFE.zip` (`1,293,646` B); bản save trên máy đã được restore sạch từ `SAFE` trước khi rút cáp.
- (Ngoài lề, không liên quan game) Đã dựng sync 19 profile Chrome từ máy phụ về máy này, timer
  `chrome-sync.timer` mỗi giờ — xem memory `totkdroid-findx8.md`.

## 10. Hydrogen Campaign (Wave 1–4): Post-Intro 1x Native, Chống tụt FPS theo thời gian & Zero-Touch Workflow

**Chính sách chất lượng hình ảnh:** Bắt buộc **1x native docked (`2760x1256`)**, cấm mọi hạ cấp đồ họa (`NO SCALE=0.75/0.66`, `NO LOD/shadow drop`).

### 10.1 Kết quả đo trên máy thật (`android/out/autotest/results_ssh.tsv`, 150 s, cảnh post-intro 1x)

| Case | Mô tả / env chính | fps TB | 2s tệ nhất | Max ms | Skin °C | CPU °C | Ghi chú |
|---|---|---|---|---|---|---|---|
| `postintro_base` | Bản dev trước Hydrogen (cảnh post-intro 1x) | 18.5 | 17.3 | 254 | 36.6 | 77.5 | `upload 1669.9 MB/2s`, `fbbreaks 584.7`, `bufcopies` 1489/643/268 |
| `gpu_all_default` | Wave 1 GPU defaults (`LOG_WT=1,LOG_AFBC=1`) | **26.8** | **25.6** | **66** | 42.3 | 96.2 | `upload 439.1 MB/2s`, `status 2` ở `skin ~42°C` |
| `combined_prime` | Wave 1 (`RENDER_AFFINITY=prime`, uclamp cao) | 21.7 | 15.8 | 187 | 45.0 | 83.5 | Nóng nhanh `+1.50 °C/min`, tệ hơn `x4` |
| `replay_w2_synclag1` | Wave 2 replay `totk_trace_w2.txt`, `sync_lag=1` | 20.1 | 11.9 | 449 | 47.0 | 88.3 | `flush 21.1 ms/f`, lỗi cutscene clamp & grain menu |
| `w3_40hz_synclag0` | Wave 3 (`sync_lag=0`, 120 Hz + 40 fps + wt 2-region) | 18.2 | 11.8 | 334 | 41.9 | 74.6 | `SyncWait 15.3 + flush 14.1 ms/f`; 43 lần false cutscene 30fps |
| `w3_bda_heap_probe` | Wave 3 probe `MALI_BDA_HEAP=1` (`totk_w3_crisp.ini`) | 19.0 | 11.7 | 291 | 45.0 | 79.9 | Probe 4KB fail do `64B atom` (đã sửa trong Wave 4) |
| `w3_nobufcopy_crisp` | Wave 3 `MALI_GPU_BUFCOPY=0,VK_UBO_CACHE=0` | 16.2 | 12.2 | 212 | 45.4 | 84.3 | Tắt GPU bufcopy tụt `-24.0 ms/f`; `UBO_CACHE=0` sạch grain/flicker |
| `w3_bda_trust25` | Probe `MALI_BDA_TRUST_PROBE=1,VK_UBO_CACHE=0` | 30.1 | 2.0 | 1921 | 45.7 | 82.9 | Xác nhận heap `0xb` không hardware IO-coherent |

### 10.2 Nguyên nhân tụt FPS dần theo thời gian & kiến trúc Wave 4 (True-Native)

1. **Nhiệt độ tăng `+1.18..+1.52 °C/min` → ColorOS `status 2` (~41.8–42.0 °C skin)** ép xung Mali-G925 khiến `SyncWait` tăng 10–20× (`0.9 → 15.5 ms/f`). Kết hợp tắt `UBO_CACHE` mặc định (xóa sạch grain/flicker ở `1x`) và sửa bug latch `mali_dchain` để giữ chained dispatches.
2. **Sửa `MALI_BDA_HEAP=1` (`runtime/nvn/vulkan/exec.c`)**: Sửa roundtrip probe alignment (`rng_sz` bội số `atom`), giảm kích thước prealloc mặc định từ `3328 MB` xuống **`2176 MB` / `2144 MB` (`0x88000000` / `0x86000000`)** khớp `SetHeapSize 2144 MB` của TOTK (tiết kiệm **~1.16 GB RAM**, giảm áp lực `kswapd`/ZRAM), cùng decoupled `VC_HEAP_OFF` + 2-region `wt_regs` trong `android.c`.
3. **Loại bỏ flush giả trong `bcopy_sync_cpu` (`exec.c`)**: Thay `renderer_flush()` bằng `renderer_submit(); vk_wait_seq(need); gcopy_retire(need);` và thêm heuristic `bcopy_hot` 64 slot (`LARECOMP_BCOPY_HOT_SKIP=1`) bỏ qua GPU deferral cho `dst` nóng bị CPU đọc ngay.
4. **Sửa kẹp 30 FPS giả do `cutscene` (`runtime/nvn/objects.c`)**: `rt_cutscene_present()` không còn cho `mark 2` tự kích hoạt hold 30 FPS và yêu cầu **hysteresis ≥ 3 frame liên tiếp** (`rt_cutscene_done()` reset `cutscene_streak = 0`).
5. **Tái sử dụng slab `const_cache_get` (`exec.c`)**: Kiểm tra `last_seq <= vk_completed_seq()` để tái sử dụng slot tại chỗ, tránh cạn 64 MB slab khi chơi lâu; sửa format `%u MB` cho `mallinfo()` trong `android.c`.

### 10.3 Zero-Touch Deployment & Offline Verification (Wave 4)

- **Native Hot-Loader (`TOTKRecompAndroidActivity.java` `loadLibraries()`)**: Ở build debuggable (`FLAG_DEBUGGABLE`), nếu có `<code_cache>/hotlib/libmain.so` (không tắt bằng `--es no_hotlib 1` / `LARECOMP_NO_HOTLIB=1`), chuyển read-only (`setReadOnly()`, chuẩn Android 14+ DCL), nạp `SDL3`/`shaderc_shared` trước rồi `System.load()` trực tiếp `hotlib/libmain.so`, lỗi thì fallback sạch về `super.loadLibraries()`.
- **Workflow `android/autotest_ssh.sh`** (chạy qua USB local, wireless `ADB_CONNECT=<ip>:<port>`, hoặc SSH `rurimeiko@100.117.57.37`, mặc định `RESTORE_SAFE=1`):
  - Cài APK 1 lần + tự xóa `hotlib` cũ: `android/autotest_ssh.sh --install-apk android/out/totk-dev-hydrogen-w4.apk`
  - Đẩy `libmain.so` không cần cài lại APK (không hiện popup `InstallGuideActivity`): `android/autotest_ssh.sh --push-lib [path/to/libmain.so]` (và `--clear-lib` để quay về `.so` trong APK)
  - Đồng bộ save bench/SAFE, `totk_w3_crisp.ini`, `totk_trace_w2.txt`: `android/autotest_ssh.sh --sync-files`
  - Khôi phục save gốc: `android/autotest_ssh.sh --restore-safe`
- **Offline ASan + UBSan + LSan Test Suite (`bash android/out/offline_tests/run_suite.sh`)**:
  - Biên dịch & chạy trực tiếp logic C thực tế trên Linux x86_64: `test_buffer_copy`, `test_writeback_policy`, `test_vulkan_compat.py` (16/16), `test_shader_constants.py` (12/12), `test_gpu_timing_trace.py` (8/8), `test_wave4_wt_regions` (2 vùng rời nhau, 10k frame), `test_wave4_cutscene` (3k frame `mark 2` + hysteresis 3 frame + movie), `test_wave4_exec_caches` (`mali_inv_queue` 25k, `bcopy_hot_dst`, `const_cache` 10k trong 1 slab, `vcache_10k` 0 leak), và `test_wave4_shaders` (`translate.c` + `shaders.c` + `libshaderc.so.1`, vertex `-O0` bit-identical + frag/cs `-O` với `NoContraction`).

### 10.4 Build Wave 4 & Patch Snapshot

- **APK:** `android/out/totk-dev-hydrogen-w4.apk` (`24,766,052` B, sha256 `0f7fd4044509918c3370a4737c11bb3a31cb08b34be48672da3f98470342738a`)
- **Hotlib `.so`:** `android/out/libmain-hydrogen-w4.so` (`3,615,160` B, sha256 `9bb7c57eccbffe5b1c8fbb2e042af126aea40ce9d0c8354ea7e596c7a6f149f3`)
- **Full diff snapshot:** `android/out/mali-findx8-hydrogen.patch`.
- **Pre-Hydrogen backup:** `android/out/pre-hydrogen-backup.patch`.

### 10.5 Wave 5–10 & Wave 11 CPU/Platform Verified Achievements

**Mốc chất lượng & hiệu năng hiện tại (`w10_bda_roaa_explicit`, 150 s, `1x` native docked `2760x1256` + `SGSR1`, `out_lines=0`, `COOL_SKIN=38.0`):**
- **FPS & độ ổn định khung hình:** **`26.0` mean / `25.7` median / `19.7` worst-2s** (tăng từ `15.4` ở `w8` và `13.3` ở `w5`), **Early `25.70` → Late `26.28` FPS** (0 suy giảm theo thời gian, **peak `39.6` FPS** ở `t=46.4s`, screenshot `-t15.png` `39.8 FPS` / `-t85.png` `26.4 FPS` / `.png` `25.1 FPS`).
- **0 crash, 0 tile break:** `crash=0`, `fbbreaks_2s=0.0`, `fbcopy_2s=0.0` xuyên suốt `150 s` (`frame 3714`).
- **Hình ảnh & UI:** sắc nét `1x` native (`totk_w3_crisp.ini`), **0 white dots**, **0 menu grain**, **100% font glyphs nguyên vẹn** nhờ `vc_note_heap_dirty()` + full-hash mọi texture linear (`t->flags & 0x10`).
- **Băng thông CPU/GPU & RAM:**
  - Texture CPU check giảm **12.9×** (`14.19 MB/f` hash + `25.83 MB/f` memcmp = `40.02 MB/f` ở `w8` → **`3.09 MB/f` hash + `0.00 MB/f` snapshot** ở `w10` nhờ `texture_snapshots[64]` + `TEX_CALM_MIN_KB=256` / `TEX_DYN_EVERY=8`).
  - Upload giảm **~92% so với đỉnh `w6` / `-61%` vs `w5`** (`466.6` / `333.9` → **`131.3 MB/2s`**, cuối trace chỉ `86–88 MB/2s`), **tiết kiệm ~1.16–1.7 GB RAM** khi prealloc Mali BDA khớp `2176 MB`.
  - CPU driver overhead gần như bằng 0: `submit 0.221 ms/f`, `alloc set 0.162 ms/f` (`MALI_FLUSH_ENTS=4096` coalesced + `MALI_FLUSH_COALESCE=1` + `BCOPY_PEND=64`).
- **Nhiệt độ, an toàn save & tooling:**
  - `skin_peak 42.4°C` (`-2.2°C` mát hơn `44.6°C` của `w8`, `status_max=1`, `1207.5 mA` / `4663.4 mW` mean).
  - Startup save-backup pruner trong `android.c` (`prune_save_backups_once`) **dọn sạch 87 thư mục `save_0.before-import-*` cũ (`failed 0`, giữ 5 bản mới nhất)** tránh lỗi đầy `< 100` slot của Java `importSaveZip`.
  - Triển khai **zero-touch `--push-lib` (`~0.014–0.020 s`)** không bao giờ chạm `InstallGuideActivity` (nhờ `getMainSharedObject()` trong `totk-dev-hydrogen-w5.apk`+) + **`offline_tests/run_suite.sh` (ASan+UBSan+LSan)** chạy trực tiếp trên mã C thật + `logcat -G 16M` chống mất log SSH 150s + telemetry `cur_ma`/`vol_mv`.
- **Vì sao `w10_bda_roaa_fast` (không truyền env `LARECOMP_MALI_BDA_HEAP=1`) chỉ đạt `15.5 FPS`:** `runtime/main.c:91,229` kiểm tra `getenv("LARECOMP_MALI_BDA_HEAP")` ở `constructor(101)` trước `exec.c:5681` nên đã fallback về `gcopy` (`buffer -> buffer copy 17.0 ms/f`). **Đã sửa cho MT6991/Android trong commit `4391449` (`#184`/`#185` cleared):** `android_want_mali_bda()` kiểm tra `ro.soc.model`/`ro.board.platform` (`MT6991`) + `/dev/mali0` ngay từ ctor (giữ an toàn cho máy không phải G925), kèm default icon-tap `RENDER_AFFINITY=x4`, `GUEST_AFFINITY=prio`, `C0_PRIO=1`, `C0_YIELD_FAST=1`, `THERMAL_STEP=1`, `fps_mode=4` (`40/45` trên ≥14 GB Mali), chỉ còn bước ghép `exec.c:5961` (`g_vk.props` sau `ui_window_init()`).

| Run | Cấu hình chính | mean / med / worst2s | Peak | SyncWait | Upload MB/2s | Skin °C / mW | Ghi chú |
|---|---|---|---|---|---|---|---|
| `w5_opt_roaa` | `BDA=0,OPT_FRAG_CS=1,ROAA+NOBREAK` | 26.1 / 26.6 / 13.3 | 39.5 | 9.8 | 333.9 | 42.6 / 4830 | `bcopy 7.6 ms/f`; 1x sạch |
| `w6_bda_opt_roaa` | `BDA=1,ROAA+NOBREAK` (Wave 6) | — | 29.8 | 1.6 | — | 39.7 / — | Crash `t=24.8s` `rpcompat.c` + `0x28` |
| `w6_bda_opt` | `BDA=1,dyn_render` (Wave 6) | — | 39.7 | 4.0 | — | 40.4 / — | Crash `t=28.3s` `fs.c` `pread` + `mali_inv` |
| `w7_bda_dyn` | Wave 7 (`fs.c` + `mali_inv=1`, `dyn`) | 10.9 / 10.4 / 6.3 | 14.5 | 40.4 | 40.8 | 42.5 / 3441 | **0 crash**; chậm + mất glyph do `wt[1]` |
| `w7_bda_roaa` | Wave 7 (`BDA=1,ROAA+NOBREAK`) | 10.3 / 10.2 / 7.8 | 17.0 | 44.8 | 36.1 | 42.7 / 3413 | **0 crash, 0 fbbreaks**; chậm + mất glyph `wt[1]` |
| `w7_gcopy_opt_roaa` | Wave 7 (`BDA=0,ROAA+NOBREAK`) | 19.5 / 19.0 / 13.7 | 28.0 | 8.5 | 276.4 | 42.8 / 3738 | Hồi phục `SyncWait 32.4→8.5`; đủ glyph |
| `w8_bda_roaa_hybrid` | `BDA=1,VCACHE=1,UBO_DIRECT=0,FLUSH=bound` | **25.9 / 27.1 / 15.4** | **33.7** | 16.2 | 157.8 | 44.6 / 4915 | **0 crash, 0 fbbreaks, đủ 100% glyph** |
| `w8_bda_roaa_wt` | Wave 8 `FLUSH=wt` (`512 KB`) | — | — | — | — | 40.8 / — | Crash `t=21.4s` `renderer_is_gpu_owned` |
| `w8_gcopy_opt_roaa` | Wave 8 `BDA=0` + `bufcopy_barrier` | 19.8 / 18.4 / 14.3 | 30.5 | 13.5 | 273.7 | 42.5 / 3261 | 1x sạch, glyph đủ |
| `w9_bda_roaa_hybrid` | Wave 9 `FLUSH=hybrid` (`textures.c:1651` fix) | 23.5 / 24.4 / 13.4 | 26.2 | 27.3 | 121.0 | 43.0 / 3664 | `-1.25W` mát hơn; `vc_flush` tăng SyncWait |
| `w9_bda_roaa_wt` | Wave 9 `FLUSH=wt` (`textures.c:1651` fix) | 10.1 / 10.4 / 6.6 | 12.6 | 40.4 | 71.9 | 42.6 / 3824 | **0 crash** (xác nhận hết crash `t=21.4s`) |
| `w10_bda_roaa_fast` | Wave 10 không env `BDA` (chạy `gcopy`) | 15.5 / 15.6 / 11.8 | 39.8 | 18.9 | 291.9 | 41.0 / — | Pruned 87 save backups; lộ bug `main.c:91` |
| **`w10_bda_roaa_explicit`** | **Wave 10 `LARECOMP_MALI_BDA_HEAP=1` + defaults** | **26.0 / 25.7 / 19.7** | **39.6** | 25.7 | **131.3** | **42.4 / 4663** | **`hash 3.09MB, snap 0.00MB`, 0 crash, -2.2°C** |
| `w11_bda_roaa_noenv` | Wave 11 zero-env icon-tap defaults (`ROAA=1,UBO=0`) | 23.0 / 23.6 / 14.4 | 28.1 | 11.5 | 149.9 | 41.8 / 4571 | Auto `BDA+x4+prio`, hết flicker; `hash 13.93MB` |
| **`w11b_ro0_ubo1`** | **`textures.c` `1024KB/8` + `ROAA=0,UBO_DIRECT=1`** | **26.5 / 24.0 / 17.4** | **39.8** | **9.4** | **77.2** | **40.3 / 4596** | **Late `30.09→39.8 FPS`, `SyncWait 0.63ms@150s`, `status=0`** |
| **`w11_final_stability_360s`** | **Wave 11 Final (6 phút, zero override envs)** | **26.8 / 27.7 / 16.9** | **35.6** | 32.7 | **37.2** | **44.0 / 5125** | **`Q1 22.95→Q2 30.21→Q3 29.06→Q4 24.91`, `status_max=1`, 0 crash** |

### 10.6 Các Commit Local Trên `main` (chưa push)

- `7cc3a3b` `nvn/vulkan: Mali-G925 AFBC/nosplit/vcache/const_cache/bcopy_hot, cutscene hysteresis, and Mali BDA heap`
- `1068f11` `hle/native: Dimensity 9400 120Hz/40fps pacing, fast TLS/HLE gate, and scripted input record/replay`
- `a3a36b5` `kernel/platform: relocated Mali BDA heap window, 2-region write tracking, and CPU affinity/ADPF plumbing`
- `d69ef03` `android: zero-touch hotlib loader (getMainSharedObject), SSH/ADB autotest harness, and Find X8 docs`
- `a77d7a2` `autotest_ssh: log battery current_now/voltage_now (mA/mV) telemetry`
- `492d890` `autotest_ssh: resize logcat buffer to 16M before SSH benchmark capture`
- `4840c84` `runtime/fs+nvn: safe short/EFAULT guest read loop, cutscene world_hud gate, and ROAA rpcompat hardening`
- `63bd857` `nvn/vulkan: Mali BDA bound/vcache/coalesced flushes, narrow bufcopy barriers, calm texture hashing, and G925 defaults`
- `4391449` `platform/hle: MT6991 early BDA gate, save-backup startup pruner, and Dimensity 9400 launcher defaults`
- `844cb52` `autotest_ssh: add SSH ServerAlive keepalive and remote adb logcat cleanup`
- `d99c2d8` `nvn/vulkan: fix post-menu scenery flicker, 1024KB/8 calm hash, and G925 RO0+UBO_DIRECT defaults`
- `5e4e704` `docs/FINDX8: log Wave 11 final stability 360s, icon-tap defaults, and final build hashes`
- `8ff8421` `platform/settings: render-thread repin, ADPF fps_mode thermal clamp, and crisp_v2 sync_lag=1 migration`
- `f10e54a` `nvn/vulkan: narrow dchain, vcache page hash, synclag vamm copy, menu drain, and vk profiler`
- `2047ecd` `docs/FINDX8: log Waves 12-14 40fps pipeline, ADPF thermal clamp, and final build hashes`
- `7e07cc5` `platform/adpf: add BatteryManager/sysfs temp telemetry and non-AC headroom backoff`
- `8a697a3` `nvn/vulkan: mitigate menu-close terrain flicker, saw_world close capture, and opt-in synclag ucache`

### 10.7 Wave 12–14: Pipeline 40 FPS Ổn Định 360 s Ở 1x Native (`8ff8421`, `f10e54a`)

| Run | Cấu hình nổi bật | Mean | Median | Worst 2s | Peak | SyncWait | Skin Peak | Crash | Kết quả / Ghi chú |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| `20261118-164249-w12_vk_prof_vista` | `LARECOMP_VK_PROF=1` | `22.5` | `23.1` | `13.4` | — | `3.3 ms/f` | `40.3°C` | `0` | Định vị `sets/cbuf 7.1`, `pre 4.2`, `vcache 2.65 GB/2s`, `gpu 23.2 ms/f` |
| `20261118-164757-w12_bound_novcache` | `MALI_BDA_VCACHE=0` | `25.7` | `26.2` | `16.6` | — | `23.7 ms/f` | `42.8°C` | `0` | Khẳng định `VCACHE=1` cần cho pha `39.8 FPS` |
| `20261118-165740-w12_narrow_dchain` | Narrow `rpMemBarrier` + `dchain` + `vc_page_hash` | `25.4` | `26.8` | `15.6` | — | `22.7 ms/f` | `40.6°C` | `0` | `448–645` chained dispatches (`+4.0 FPS` frame-aligned) |
| `20261118-170049-w12_synclag1_pipe` | `SYNC_LAG=1` | `37.7` | `39.7` | `27.0` | `40.2` | **`0.0 ms/f`** | `43.5°C` | `0` | Phơi bày 3 ribbon kéo giãn, ADPF demote `Thread-5`, glitch menu `+0.1s` |
| `20261118-170616-w12_synclag2_replay` | `SYNC_LAG=2,VK_REPLAY=1,CHUNK_US=5000` | `25.9` | `28.2` | `13.9` | — | `16.0 ms/f` | `43.9°C` | `0` | 0 ribbon, replay tách CPU tốt nhưng `cpu_peak 100.0°C` |
| `20261118-172413-w13_40fps_clean` | `SYNC_LAG=1,GUARDS=1,RENDER_REPIN=1` + `MENU_SHOT_DIR` | `23.1` | `21.2` | `16.4` | — | `14.6 ms/f` | `42.1°C` | `0` | `menu_shots_w13/menu_02_p0..p5` (6 frame `0.00..+0.15s`) sạch 100%, `REPIN` x12 |
| `20261118-172858-w13b_guards0` | `SYNC_LAG=1,SYNCLAG_GUARDS=0,RENDER_REPIN=1` | **`35.9`** | **`39.6`** | `22.4` | `40.0` | `0.1 ms/f` | `44.1°C` | `0` | `Late 39.60` (`39.8/39.7/39.8`), **0 ribbon**, `Thread-5 50.0%` |
| `20261118-173920-w13_final_stability_360s` | Zero-env 360 s, BAT khởi điểm `37.2°C`, ADPF margin=20 | `27.3` | `27.7` | `18.0` | `40.1` | `33.9 ms/f` | `46.2°C` | `0` | `Q1 30.67 -> Q2 35.83 -> Q3 22.77 -> Q4 20.07` (CLIFF ColorOS tại `BAT>=38.8°C/SKIN>=45°C`) |
| `20261118-175618-w14_cool_40fps_360s` | **Final Wave 14:** zero-env 360 s, ADPF `fps_mode` clamp (`25 ms`) + thermal floor | **`38.3`** | **`39.6`** | `19.2` | **`40.2`** | **`0.0 ms/f`** | **`42.2°C`** | **`0`** | **`Q1 32.70 -> Q2 39.20 -> Q3 39.49 -> Q4 39.49`** (`118/165 >= 39.0`), `BAT 32.1->37.1°C`, `status_max=0` |

## 11. Trạng Thái Cuối Wave 14 (Sẵn Sàng Tap Icon Trên Find X8)

1. **Đã chốt tối ưu Wave 12–14 (`8ff8421`, `f10e54a`):**
   - **Icon-tap zero-env mặc định 100% crisp 1x (`settings.c` + `android.c`):** Migration sentinel `.findx8_crisp_v2` tự chuyển `totkrecompandroid.ini` trên máy (`shadow_res=0`, `far_clip=0`, `frame_rate=45`, `sync_lag=1`, `upscaler=sgsr1`, `antialias=off`, `resolution=1x`).
   - **Pipeline 40 FPS không ribbon & không glitch pause-menu (`objects.c` + `exec.c` + `device.c`):** `SYNC_LAG=1` kèm `synclag_vamm_copy=1` + drain `!world` (`LARECOMP_LAG_SETTLE=15`) + mặc định `LARECOMP_SYNCLAG_GUARDS=0` loại bỏ hoàn toàn ribbon kéo giãn và giữ burst pause-menu (`menu_shots_w13/menu_02_p0_f974..p5_f979.png`) sạch 100%, cùng `RENDER_REPIN=1` chống ADPF đẩy render thread khỏi P-cores.
   - **Sửa tụt FPS nhiệt Q3/Q4 (`android.c` ADPF `fps_mode` thermal clamp):** Trước Wave 14, ADPF yêu cầu `13.3 ms` (`75 FPS`) khiến `p4=2700 / p7=2900` đẩy `BAT` lên `38.8–41.4°C` / `SKIN 46.2°C` rồi sập GPU xuống `~20 FPS`. Wave 14 clamp `target_ns >= 25.0 ms` cho `fps_mode=4` (`MARGIN=0` trên `g_topo.hetero`) và `LARECOMP_ADPF_THERMAL=2` (`27.5 / 30.0 / 33.33 ms` theo headroom), giúp **`w14_cool_40fps_360s`** giữ **`Q3=39.49` & `Q4=39.49 FPS` (kết thúc `40.0 FPS` ở `t=360.8s`)**, `4810.0 mW` mean, `BAT 37.1°C`, `SKIN 42.2°C`, **`status_max=0`**, **0 crash**.
2. **Đã chuẩn bị Offline Wave 15 (`7e07cc5`, `8a697a3`, chờ cắm USB trực tiếp để verify trên máy):**
   - **Menu-Close Terrain Flicker (`exec.c` + `textures.c`, mặc định `LARECOMP_MENU_CLOSE_FIX=1`, hỗ trợ `=0` A/B):** Track `vk_world_frame()` (yêu cầu `RS_SCENE` + `>= 500` draws + `>= 1` dispatch, loại màn save/load) và mở cửa sổ 30 frame `vk_menu_close_warm_active()` khi quay lại thế giới (`> 5` frame away): ép `gpu_nonraster_pending = true` 3 frame đầu (`f+0..f+2`), thêm `VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT` trong `begin_pass()` cho terrain CDLOD vertex texture reads, và bỏ qua `calm` sparse texture sampling suốt 30 frame resume (`0` overhead ở trạng thái ổn định).
   - **Menu-Close 16-Frame Diagnostic Capture (`device.c`):** `menu_shot_path()` dùng `vk_world_frame()` + `saw_world` guard và chụp 16 frame liên tiếp `close_%02d_p%02d_f%llu.png` (`0.00..0.40s`) khi bấm `B`/`PLUS` thoát menu hoặc quay lại thế giới. (`w15_close_before` xác nhận `START_FRAME=850` chạy trước `first_world_entry f895`; khi test USB local dùng `LARECOMP_INPUT_START_FRAME=920`).
   - **Non-AC Battery-Temp ADPF Protection (`android.c`):** Đọc `g_batt_deci_c` từ `nativeDeviceStats` (kèm fallback `/sys/class/power_supply/battery/temp` 2s/lần) và lùi mượt `25.0 -> 27.5` (`>=36.2°C` / `hr>=0.34`) `-> 30.0` (`>=37.5°C` / `hr>=0.45`) `-> 33.33 ms` (`>=38.3°C` / `hr>=0.58`) trước ngưỡng DVFS `38.8°C BAT` của ColorOS.
   - **Opt-in `sync_lag=1` UBO Cache (`exec.c`):** `LARECOMP_VK_UBO_CACHE=1` mở cho static UBO (`!dk`) — giữ mặc định `0` (cần snapshot transient UBO trước khi bật mặc định dưới `SYNC_LAG=1`).

## 12. Đường Dẫn Quan Trọng & Lệnh Tái Hiện

- **Thiết bị & kết nối:** OPPO Find X8 `CPH2651` (`856D59B6DAEIKZV8`), qua USB trực tiếp (`ADB_MODE=local`, `/usr/bin/adb` `37.0.1`) hoặc SSH `rurimeiko@100.117.57.37`.
- **File an toàn (KHÔNG ghi đè):**
  - Save gốc post-intro: `/home/ruri-meiko/TOTKDroid/android/out/totk_save_postintro_SAFE.zip` (`1,293,646` B, sha256 `4ad8450927e13347236b22d8e4f00026b220a8e204c1802`), bản giải nén `/home/ruri-meiko/TOTKDroid/android/out/user_postintro_save_SAFE/`, trên máy `/sdcard/Download/totk_save_postintro_SAFE.zip`.
  - Input trace & Crisp INI: `/home/ruri-meiko/TOTKDroid/android/out/totk_trace_w2_SAFE.txt` (sha256 `5015cc1e89b45fdad52ffaafba81cac45692d914969c2a4a7e4cbd32d09979b3`), `/home/ruri-meiko/TOTKDroid/android/out/user_crisp.ini` (`sync_lag = 1`, `/sdcard/Download/totk_w3_crisp.ini`).
  - **Build Wave 14 (live gần nhất trên máy trước khi rút USB):**
    - `android/out/libmain-hydrogen-final.so` (`3,635,008` B, sha256 `3c28efd51a13fd06fe2281e46fe637c557f60980bc9e5977d588873134c4ebe6`)
    - `android/out/totk-dev-hydrogen-final.apk` (`24,777,299` B, sha256 `6d7ef0e6a3d9c1b8efa5685e7898a13f2c63584fdfb2bf003f9767d9bd813cbb`)
  - **Build Wave 15 Offline Ready (chờ `--push-lib` khi cắm USB trực tiếp):**
    - `android/out/libmain-hydrogen-w15.so` (`3,637,200` B, sha256 `7d74c596bb89550491a2b83512ca736407e204070e47842f39f7e5f3472cca48`)
    - `android/out/totk-dev-hydrogen-w15.apk` (`24,778,178` B, sha256 `1a5083d2942e74d081afe5c91cab18079f35153af0b24857b3d605d1fc11fe10`)
- **Lệnh build, test & verify khi cắm USB trực tiếp (`ADB_MODE=local`):**
```bash
# 1. Build APK + stripped libmain.so
export JAVA_HOME=~/tools/jdk ANDROID_HOME=~/Android/Sdk
cd /home/ruri-meiko/TOTKDroid/android/totkrecompandroid && bash gradlew assembleDebug --no-daemon

# 2. Chạy toàn bộ test offline ASan+UBSan+LSan (gồm test_wave15_invariants)
cd /home/ruri-meiko/TOTKDroid && bash android/out/offline_tests/run_suite.sh

# 3. Đẩy Wave 15 libmain.so qua USB trực tiếp
ADB_MODE=local bash android/autotest_ssh.sh --push-lib android/out/libmain-hydrogen-w15.so

# 4. A/B Menu-Close Flicker (BEFORE FIX=0 -> AFTER FIX=1), kéo close_*.png từ /sdcard/Android/data/...
ADB_MODE=local SECS=60 WARM=35 COOL_SKIN=41.0 COOL_CPU=65 SHOT_TS="45 55" \
  bash android/autotest_ssh.sh w15_close_fix1 \
  "LARECOMP_MENU_CLOSE_FIX=1,LARECOMP_MENU_SHOT_DIR=/sdcard/Android/data/com.totkrecompandroid.dev/files/menu_close_after,LARECOMP_INPUT_REPLAY=/sdcard/Android/data/com.totkrecompandroid.dev/files/totk_trace_w2.txt,LARECOMP_INPUT_START_FRAME=920"

# 5. Benchmark 360s stability zero-env non-AC (luôn RESTORE_SAFE=1 ở lượt cuối)
ADB_MODE=local RESTORE_SAFE=1 SECS=360 COOL_SKIN=37.5 COOL_CPU=65 SHOT_TS="15 85 200 320" \
  bash android/autotest_ssh.sh w15_home_40fps_360s \
  "LARECOMP_INPUT_REPLAY=/sdcard/Android/data/com.totkrecompandroid.dev/files/totk_trace_w2.txt,LARECOMP_INPUT_START_FRAME=920"

# 6. Khôi phục save gốc nếu dừng giữa chừng
ADB_MODE=local bash android/autotest_ssh.sh --restore-safe
```

## 13. Wave 16 (Claude, 2026-11-18 tối, ở nhà không máy lạnh, USB local)

Kiểm chứng trên máy (screenrecord + simpleperf + PNG lossless), mọi số đo dưới đây đều đo thật:

| Vấn đề | Nguyên nhân (đo được) | Sửa | Kết quả |
|---|---|---|---|
| Nháy địa hình khi đóng kho đồ | Frame đầu sau menu bỏ ~2600 draw (pipeline đang build) → chỉ còn địa hình xa; frame đó bị giữ 820 ms do `bc1_to_astc` (75% thời gian khựng, simpleperf) chạy từng bit trên render thread | `70cb5d2` bc1_to_astc word-at-a-time (10–12×, bit-exact x86 + trên máy, `tests/test_bc1_astc_fast.c`); `8b46d0e` chờ pipeline 3 frame đầu sau menu (`LARECOMP_MENU_CLOSE_WAIT`) | Khựng 820 → 123 ms; frame thiếu vật thể bị loại |
| `LARECOMP_MENU_CLOSE_FIX` (W15 Gemini) | — | giữ nguyên | A/B screenrecord: không có tác dụng (0,97 s vs 0,82 s) |
| Hạt/đốm màu ở kho đồ | `output = auto` (1080 dòng scale lên 1256). Không phải sync_lag, không phải tối ưu W14, không phải bc1 (đã A/B từng cái) | `8d5890f` migration `.findx8_output_v3` → `output = screen` | 294–664 px đốm/frame → **0** |

- Bench `w16d_home_360s` (không máy lạnh, BAT khởi điểm 39,9 °C, mặc định icon-tap): **fps mean 39,1 / median 39,6 / worst2s 34,8**, max_ms 90, SKIN peak 44,7 °C (giảm dần về 39,5), crash 0. (W14 phòng lạnh: 38,3 / 39,6 / 19,2.)
- Bẫy đo: `framepace_in_menu()` chỉ có cho BOTW 1.8.2 → luôn false ở TOTK; burst menu giờ theo phím PLUS/B. MENU_SHOT_DIR encode PNG ~300 ms/frame (game khựng, replay lệch) → quay lỗi bằng `adb shell screenrecord` (`android/autotest_abrec.sh`), profile bằng `android/autotest_perfrec.sh` (simpleperf `--app`). Đừng pipe autotest vào `tail` (logcat nền giữ pipe).
- Còn lại: trace replay hầu như không xoay camera → chưa đo tụt FPS theo góc camera (user báo). Cần trace có xoay camera 360° ở cảnh rộng + simpleperf/GPU counters ở góc tệ.
- Lib: `android/out/libmain-w16d.so` (đang chạy trên máy). Bản W14 Gemini giữ ở `~/TOTKDroid_KEEP_w14_gemini/` + tag `w14-gemini-sharp-smooth`.

## 14. Gói 1/2 + v3 của Gemini (agy 806e2e9c) → chuẩn hoá (Claude, 2026-11-19 tối, nhánh `wip/aot-prewarm-v3`)

Gemini thêm cùng lúc nhiều tính năng rủi ro, không A/B từng cái. Khi lỗi xuất hiện (mờ, nứt đất, vỡ, mất chữ) thì không biết tính năng nào gây ra. Bảng dưới là trạng thái sau khi rà lại. Cờ đọc qua `env_flag()` (settings.h): không đặt → mặc định; đặt → số ≠ 0.

| Tính năng | Mặc định | Cờ | Trạng thái |
|---|---|---|---|
| Lưới pacing theo refresh thật (objects.c) | bật | `LARECOMP_PACE_GRID=0` | đúng |
| VK_GOOGLE_display_timing | bật | `LARECOMP_PRESENT_TIMING=0` | sửa `1fb938e`: khoá slot vsync; tiêu chí "trễ" cũ đếm ~½ frame đúng giờ → delay leo 33→66 ms. A/B 30 fps (v7): 33 ms 94,3% (bật) vs 85,1% (tắt) |
| AOT program + pipeline cache | bật (≥11 GB RAM) | `LARECOMP_AOT_PIPELINES=0/1` | sửa `7e3d6b2` + `8d879d4`: khoá thiếu vùng hằng số, build id, chế độ gmem → nạp shader sai từ cache |
| 4 luồng dịch song song | bật | — | **lỗi gốc mất chữ / ánh sáng sai** (`8d879d4`): cờ bộ dịch chốt 1 lần ở shader đầu, trước khi heap Mali BDA được đặt (gcopy→bda) → shader sau sai chế độ gmem; ngẫu nhiên theo lần mở game |
| vcache hash CRC32C | bật | `LARECOMP_MALI_VCACHE_CRC=0` | sửa `3fe6d1e`: gộp lane bằng XOR (CRC tuyến tính) có thể triệt tiêu |
| vcache calm skip | tắt | `LARECOMP_MALI_VCACHE_CALM=1` | không an toàn: bỏ kiểm tra buffer ghi giữa frame |
| STORE_OP_NONE look-ahead | tắt | `LARECOMP_VK_STORE_NONE=1` | chưa kiểm chứng (bị tắt lúc bisect nhiễu) — cần A/B |
| ASTC decode mode UNORM8 | bật | `LARECOMP_VK_NO_ASTC_UNORM=1` | chưa thấy lỗi |
| FP16 ALU, VRS, hạ res theo nhiệt | tắt | `LARECOMP_FP16_ALU`, `LARECOMP_VRS`, `LARECOMP_THERMAL_RES` | user muốn đồ hoạ cao; VRS từng làm bóng đổ thành khối |

Bài học:
- Lỗi phụ thuộc thời điểm (lần mở game) làm bisect bằng mắt user bị nhiễu: kết luận "display timing gây nháy" (`a868294`) là sai, đo lại bằng SF timestats thì display timing giúp. Bisect phải lặp ≥2 lần/biến thể hoặc dùng số đo khách quan.
- Ảnh chụp autotest không có chữ / UI → không bắt được lỗi mất chữ. Cần một ảnh chụp ở màn có HUD / hội thoại.
- Đổi đồng thời hoá (bỏ lock) phải rà cả trạng thái mà lock đó bảo vệ, không chỉ biến static.
- Cache lưu kết quả dịch phải băm mọi thứ ảnh hưởng tới kết quả (input, cài đặt runtime, phiên bản bộ dịch).

## 15. Wave 17 / v14–v15 (2026-11-19 đêm, nhánh `wip/aot-prewarm-v3`, mục tiêu 40.58 FPS gốc + đồ hoạ sắc nét)

Mọi thay đổi đều được A/B đo thực tế trên OPPO Find X8 (`Mali-G925 r49p1`, `2400x1120 -> 2760x1256`, `scene_scale=1.20`, `sgsr1`, VRS/FP16/thermal_res TẮT), kiểm tra ảnh chụp thực tế và commit từng bước:

| Commit | Thay đổi | Kết quả đo thực tế trên Find X8 |
|---|---|---|
| `32a17fd` | **Sửa gốc 100% lỗi mất chữ Warm AOT:** đọc động `gheap_.base`/`gheap_.size` qua `GHeapAddr` (binding 17) thay vì đóng cứng `HEAP_BASE` trong SPIR-V + `AOT_VER=4` | 3/3 lần mở lại warm AOT qua 3 địa chỉ ASLR khác nhau (`0x5f01200000` / `0x5f01c00000` / `0x5f01800000`): chữ Title Screen sắc nét 100%, warm pre-warm 54–100 ms |
| `c12811b` | **Sửa nhận diện 120 Hz LTPO** qua JNI `plat_display_max_hz()` + re-query `vkGetRefreshCycleDurationGOOGLE()` mỗi 1s | Khắc phục `SDL_GetFullscreenDisplayModes() = 0 modes` khiến mode 4 bị tụt về 30 fps khi màn khởi động ở 60 Hz |
| `215243b` | **SGSR1 hardware sampler (`textureLod + textureGather`)** trên Mali-G925 (`LARECOMP_SGSR1_HW`, mặc định bật trên G925) | `[gpuprof]` upscale `2400x1120 -> 2760x1256` (`A2B10G10R10`): `0.832 → 0.652 ms` (**-21.6%**), nét 100% không lấm tấm |
| `3d9d0d7` | **ROAA=2 + `inplace_nobreak` chọn lọc CHỈ cho pass `ncolor >= 8`** trên Mali-G925 (`LARECOMP_VK_RASTER_ORDER=2`) | `fbbreaks/2s`: `740 → 210` (**-71.6%**); GPU pass 8-color: `7.055 → 5.238 ms` (**-1.82 ms / -25.8%**); skin peak `42.9 → 41.1 °C` (**-1.8 °C**), CPU/GPU peak `89 → 68 °C` (**-21 °C**); đồ họa overworld sạch 100% |
| `854a63f` | **Sửa lỗi chữ giật giật hội thoại + mission** (`vc_flush` snapshot CPU khi `sync_lag=1` + snapshot vertex/index UI ngay tại `draw()` trong `pass_is_out`) + sửa bug `descriptor_plan` bỏ sót `UNIFORM_BUFFER_DYNAMIC` + bỏ `memset(cbw_patch)` thừa mỗi draw | Snapshot UI tốn `0.0 MB` copy phụ; tổng CPU render thread `~16.5 ms/frame` (dư cho `24.64 ms` của 40.58 FPS); `skin_peak 40.8 °C`, crash 0 |
| `8256407` | **SGSR1 `UseEdgeDirection` (Qualcomm) + nâng sàn AF 8×** trên Mali-G925 (`LARECOMP_SGSR1_EDGE`, `LARECOMP_MIN_ANISO=8`) | Viền chéo công trình/cây cối ở xa mượt hơn, giảm răng cưa, mặt đất/vách đá góc nghiêng sắc nét hơn; tổng GPU frame `[gpuprof]` `29.09 ms`, không mờ HUD |
| `c282edf` | **Tự động lùi 30.43 FPS (`60 ÷ 2`) khi bật Tiết kiệm pin (`PowerManager.isPowerSaveMode()`) hoặc màn khóa 60 Hz ↔ tự lên 40.58 FPS (`120 ÷ 3`) khi màn 120 Hz** (`platform/android.c`, `device.c`, `objects.c`) | Không cần build lại APK (`hotlib` 100%), ADPF tự hạ target về `33.3 ms` khi tiết kiệm pin, loại bỏ bug làm tròn `mult=1` ở 60.00 Hz và bug jitter ±2 µs reset grid |
| `fb580e6` + `ce9148b` *(v16)* | **Sửa vòng đen bầu trời + ADPF 40 FPS + VMA BDA:** (1) `textures.c`: chỉ nâng AF 8× khi `d->max_aniso > 1.0f`; (2) `android.c`: `mode_ns = 22.5 ms` cho 40 FPS; (3) `device.c`: thêm `VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT`. (Ghi nhận từ log sống `v16_live.log` + `v16_live2.log`: ngoài map giữ cứng **40.5–40.8 FPS suốt 60 giây**, nhưng `SYNCLAG_UI_SAFE=1` kéo hội thoại xuống `27.5 FPS` (`wt=1269ms`), `SKIN >= 40°C` kích hoạt thermal HAL `status 2` của ColorOS khiến máy tụt `13–20 FPS` vì `headroom=0.50` che mất `status 2`, và `ui_gmem_prepare` chạy trước `begin_pass()` + chỉ lọc `pass_is_out` nên trượt draw chữ off-screen) | Ngoài thế giới giữ cứng **40.5–40.8 FPS** (`max 26 ms`, `305k–405k draws/2s`) khi `SKIN < 40 °C` |
| `b992d0f` *(v17)* | **Giai đoạn 1 — Chặn vách nhiệt 40 °C + gỡ sụt 27.5 FPS hội thoại + thêm log `[font-bda]`** (`objects.c`, `framepace.c`, `android.c`, `platform.h`, `exec.c`) | `thermal step 2` kích đúng tại `batt 39.5 °C` (`wt 1226 → 17 ms`, giữ 30 FPS ngay!). Log `[font-bda]` bắt sống thủ phạm: TOTK bind `st.sbuf[0][0].size = 737,022,208 B` (**703 MB** = phần còn lại của NVN pool!) cho mỗi draw chữ chỉ ~1 KB → vừa làm `ui_gmem_prepare` trượt (`snapped=0`), vừa khiến `mali_note_sbufs(0)` flush **703 MB CPU cache** mỗi submission làm SoC vọt `100.39 °C`! |
| `4830e81` *(v18)* | **Giai đoạn 2 — Hạ sàn AF `8× → 4×` + kẹp `font_cap` + `[mali-flush]` telemetry** (`exec.c`, `textures.c`) | `[mali-flush]` chỉ tốn `0.04–0.06 ms/sub`; hạ AF floor về `4.0` triệt tiêu lấp lánh mip địa hình xa mà vẫn giữ nét |
| `af37400` *(v20)* | **Giai đoạn 3 — Diệt 100% nháy chữ `nn::font` (`max_slot = 1`) + Full 20:9 Ống nhòm Purah Pad Scope** (`exec.c`) | `[font-bda]` xác nhận **8/8 `snapped=1`** (`384..1024 B`, `outptr=0`) cả off-screen lẫn 1080p; 423 frame menu `0` nháy; Purah Pad Scope kín 100% 20:9, viền đá Zonai áp sát 2 mép không méo |
| `1126c2a` *(v22)* | **Giai đoạn 4 — Diệt triệt để lỗi 40 °C → 17–21 FPS & SoC 100 °C:** `ADPF_GPU=1` mặc định cho Mali + trừ `SyncWait` + `GUEST_X4=1` + re-pin `render_main` + `vc_flush` dedup (`exec.c`, `android.c`, `framepace.c`) | A/B tại `41.4 °C` pin: `SyncWait` `927 → 3 ms`, FPS `25.1 → 30.4`, `SOC -12.8 °C`. User test 18.5 phút: chữ hết nháy 100%, bầu trời hết vòng đen 100%, không còn sụt 17 FPS |
| `cb67d22` *(v23)* | **Giai đoạn 5 — Chống ép 30 FPS nhầm ở phòng lạnh + diệt rung 26–28 FPS + căn 1:1 bóng đổ mờ sau chữ (`fs 7234786660b77508`)** (`framepace.c`, `android.c`, `exec.c`) | Chặn `headroom` ảo ở `status == 0`; giữ `crit - gpu_wt` mọi mức nhiệt + `8→6→4` luồng ADPF; căn 1:1 bóng mờ chữ |
| `a5bb869` *(v24)* | **Giai đoạn 6 — Ống nhòm Purah Pad Scope chuẩn native 20:9 không scale méo vòng tròn:** giữ nguyên khẩu độ tròn 1:1 (không nhân `g`), xóa kín 2 dải ngoài `±960` bằng `vkCmdClearAttachments` đúng màu xanh đen `#0B131E` của Scope (`sRGB`/`UNORM` tự nhận diện), đẩy 2 viền đá Zonai áp sát mép `±960×g` không méo (`exec.c`) | Đã build `android/out/libmain-v24.so` và đẩy qua SSH `--push-lib` |
| `cd2743c` *(v25)* | **Giai đoạn 7 — Tối ưu GPU/nhiệt Mali-G925 đã hậu kiểm (0 giảm độ nét, có công tắc A/B riêng):** (1) `FP16_ALU` mặc định trên G925 CHỈ cho lệnh half gốc của Switch (`HADD2/HMUL2/HFMA2`, Fragment only) + khóa vào `translator_mode_word`/`aot_env_flags`; (2) gỡ `NoContraction` phòng thủ trên Frag/CS (`LARECOMP_VK_FRAG_NC=0`, giữ bắt buộc cho `STAGE_VERTEX`, tách khóa SPIR-V/AOT cache); (3) `STORE_OP_NONE` chế độ `1` CHỈ cho Depth/Stencil read-only (`exec.c`, `shaders.c`) + tài liệu hậu kiểm `docs/FINDX8_60FPS_ROADMAP.md` | A/B `[gpuprof]` trên Find X8 (khóa 40.6 FPS): `d8e7a94d` **-55.4%** (`0.960→0.428 ms`), `3ff709fc` **-32.5%**, `sgsr1` **-30.4%**, `13fe41b7` **-28.8%**, `41e26c95` **-14.0%**, `snone 1328/2s`; tổng GPU `22.16→20.90 ms` dù nhiều draw hơn (`364k` vs `229k`), SoC trung bình **`78.1→73.0 °C`** (`-5.1 °C`), 0 lỗi hình |
| `cb2ba83` *(v26)* | **Giai đoạn 7b — Sửa màu tuyến tính (linear) 2 dải viền Ống nhòm Purah Pad Scope (`exec.c:5915`):** target `1920×1080` (`fmt 0x3f` → `B10G11R11_UFLOAT`) là không gian linear, sửa `vkCmdClearAttachments` sang hệ số linear `{0.002125, 0.004391, 0.008568}` khớp `RGB(7, 14, 23)` | Xác minh ảnh `v26_scope_verify.png`: khẩu độ tròn 1:1, 2 dải viền khớp **`RGB(7, 14, 23)` = `RGB(7, 14, 23)`** (`0` đường cắt), 40.6 FPS cứng (`max 26–28 ms`) |
| *(v28)* | **Giai đoạn 8 — Triệt nháy xa + Tối ưu băng thông/CPU ARM64 & Mali-G925 (`exec.c`, `shaders.c`):** (1) **3D-scene-only mediump FP16 FXAA** (`LARECOMP_SCENE_FXAA=1` mặc định G925 khi `antialias==off`) chạy trong `scene_upscale()` TRƯỚC `sgsr1` + hạ `SGSR1` `EdgeThreshold 8→14/255, EdgeSharpness 2.0→1.35`; (2) `LARECOMP_VK_GCOPY_LIST=1` (giữ `guest_copy` qua chunk submit cùng list, khóa `Chunk.gen`); (3) **4-way set-associative descriptor cache `cache[1024][4]`**; (4) **L1 stack staging** tránh stall ARM64 Write-Combined RMW trong `cbuf_info()`; (5) bỏ `plat_written_pages()` thừa trên Mali BDA heap. *(Đã A/B & loại bỏ `OPT_VS`, `UBO_CACHE`, `VCACHE_WP` vì không đạt)* | A/B Find X8: `scene fxaa` chỉ **`0.288 ms`** + `sgsr1` **`0.420 ms`** (tổng `0.708 ms`), UI/text nét 1:1 không mờ, cáp cầu/vách đá/đền xa hết nháy răng cưa cả đứng yên & lia camera; `GCOPY_LIST=1` giảm **-20%** copy UBO & **-26%** `cbuf` CPU; `40.0–40.6 FPS`, pin `35.7 °C`, AOT warm `1337/1337` trong `366 ms`, Scope 1:1 hoàn hảo (`v28_final_scope.png`) |

- Lib triển khai trên máy: `android/out/libmain-v28.so` (`20057f47e9c05bb6`). Bundle dự phòng: `~/TOTKDroid_KEEP_wip-aot-prewarm-v3.bundle`. Wiki tổng hợp: `docs/FINDX8_WIKI.md`.
