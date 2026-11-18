# TOTKDroid trên OPPO Find X8 (Mali-G925) — nhật ký tối ưu & tiếp tục

> Mục tiêu: chơi TOTK (native ARM64, NVN→Vulkan) ổn định + mát trên Find X8 ở **1x native docked (không hạ SCALE/đồ hoạ)**, tự sửa/tối ưu cho
> cộng đồng (repo gốc mamcjr/TOTKDroid). File này tóm tắt tất cả những gì đã làm/đo để làm tiếp.
> Cập nhật: 2026-11-18 (Wave 1–4 Hydrogen).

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
- **Full diff snapshot (chưa commit):** `android/out/mali-findx8-hydrogen.patch` (22 files, `+2687/-400`).
- **Pre-Hydrogen backup:** `android/out/pre-hydrogen-backup.patch`.
