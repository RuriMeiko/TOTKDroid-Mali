# TOTKDroid — OPPO Find X8 Engineering Wiki (`wip/aot-prewarm-v3`)

> Tài liệu wiki tổng hợp liên tục quá trình tối ưu **TOTKDroid** (*The Legend of Zelda: Tears of the Kingdom 1.4.3*, native ARM64 NVN → Vulkan) trên **OPPO Find X8 (CPH2651)**.
> Cập nhật sau mỗi giai đoạn commit để bất kỳ phiên làm việc nào sau này cũng tiếp tục được ngay không mất ngữ cảnh.

---

## 1. Phần cứng & Mục tiêu Chốt

| Hạng mục | Thông số thực tế (OPPO Find X8 `CPH2651`) |
|---|---|
| **OS / ADB** | ColorOS Android 17 (API 37), ADB local USB `856D59B6DAEIKZV8` |
| **SoC / CPU** | MediaTek Dimensity 9400 (`MT6991`): 1× Cortex-X925 (`3.63 GHz`), 3× Cortex-X4 (`3.3 GHz`), 4× Cortex-A720 (`2.4 GHz`) |
| **GPU / Driver** | ARM **Mali-G925-Immortalis MC12**, Vulkan 1.3.278, driver `v1.r49p1-03bet0` |
| **RAM / Heap** | 16 GB RAM, Mali BDA unified heap `2176 MB` (`type 1`, `HOST_CACHED` **non-coherent**, explicit flush+inv, atom 64B) |
| **Màn hình** | `2760×1256` (20:9), 120 Hz LTPO (`8.214 ms` = **`121.74 Hz`** / `16.428 ms` = **`60.87 Hz`**) |
| **Ngưỡng nhiệt HAL ColorOS** | `SKIN` thresholds: `status 1 = 37.0 °C`, **`status 2 = 40.0 °C` (vách cứng hạ xung GPU/CPU!)**, `status 3 = 47.0 °C`. Lưu ý: ColorOS vẫn báo `headroom ≈ 0.50` khi `SKIN` đã qua `40.0 °C` (`status 2`)! |

### Chế độ đồ họa & hiệu năng đã chốt với người dùng
- **FPS mục tiêu (Mode 4 — `40 / 45`):**
  - Màn 120 Hz, máy mát (`SKIN < 40 °C`, Tiết kiệm pin TẮT): **40.58 FPS gốc** (`121.74 Hz ÷ 3 = 24.64 ms/frame`).
  - Bật **Tiết kiệm pin** (`low_power = 1`) hoặc màn khóa 60 Hz: tự lùi **30.43 FPS** (`60.87 Hz ÷ 2 = 32.86 ms`), tự về 40.58 FPS khi tắt.
  - Máy nóng chạm vách ColorOS (`thermal >= 2` / `SKIN >= 40.0 °C` trong 3s hoặc pin `>= 39.5 °C`): tự lùi êm **30.43 FPS** (`121.74 Hz ÷ 4`) để cắt ~35–40% điện năng, tránh bị ColorOS ép xuống 13–20 FPS; tự hồi **40.58 FPS** khi nguội (`status <= 1 && batt <= 38.5 °C`, 20s).
- **Đồ họa (bắt buộc giữ nguyên độ nét, KHÔNG hạ chất lượng):**
  - `scene_scale = 1.20` (`2400×1120` → `2760×1256` qua **SGSR1** `UseEdgeDirection` + hardware `textureLod/textureGather`), `AF >= 8×` (chỉ áp cho sampler `max_aniso > 1.0f`).
  - **TẮT vĩnh viễn:** VRS (`LARECOMP_VRS=0`), ép hạ FP32 xuống FP16 (chỉ chạy đúng half-ops SM53 gốc của Switch qua `LARECOMP_FP16_ALU=1` ở Fragment), LSFG framegen, hạ độ phân giải theo nhiệt (`LARECOMP_THERMAL_RES=0`).

---

## 2. Quy trình Build, Đẩy Hotlib & Sao lưu

```bash
# 1. Build siêu nhanh (~5-8s) chỉ libmain.so bằng ninja:
CXXDIR=/home/ruri-meiko/TOTKDroid/android/totkrecompandroid/app/.cxx/Debug/25161n66/arm64-v8a
~/Android/Sdk/cmake/3.31.6/bin/ninja -C "$CXXDIR" main

# 2. Strip -> android/out/libmain-vXX.so
~/Android/Sdk/ndk/30.0.16248370/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip --strip-unneeded \
  -o /home/ruri-meiko/TOTKDroid/android/out/libmain-v17.so \
  /home/ruri-meiko/TOTKDroid/android/totkrecompandroid/app/build/intermediates/cxx/Debug/25161n66/obj/arm64-v8a/libmain.so

# 3. Đẩy hotlib lên điện thoại (0.02s, không popup, không cài lại APK):
ADB_MODE=local bash /home/ruri-meiko/TOTKDroid/android/autotest_ssh.sh --push-lib /home/ruri-meiko/TOTKDroid/android/out/libmain-v17.so

# 4. Cập nhật bundle sao lưu sau mỗi commit (KHÔNG bao giờ push lên upstream origin!):
cd /home/ruri-meiko/TOTKDroid && git bundle create ~/TOTKDroid_KEEP_wip-aot-prewarm-v3.bundle --all
```

> **Cảnh báo:** Không chạm vào thư mục dự phòng `~/TOTKDroid_KEEP_w14_gemini/` hay tag `w14-gemini-sharp-smooth`. Không tự ý chạy `am start` cướp màn hình khi người dùng đang cầm máy.

---

## 3. Lịch sử Các Giai đoạn Đã Commit (`wip/aot-prewarm-v3`)

| Giai đoạn / Commit | Nội dung chính | Kết quả thực tế trên Find X8 |
|---|---|---|
| `32a17fd` | **Fix 100% mất chữ Warm AOT:** đọc `gheap_.base`/`size` động qua `GHeapAddr` (binding 17) + `AOT_VER=4` (`translate.c`, `exec.c`) | 3/3 lần khởi động warm AOT qua 3 địa chỉ ASLR khác nhau: chữ đầy đủ 100%, warm load 54–100 ms |
| `c12811b` | **Fix nhận diện 120 Hz LTPO:** JNI `plat_display_max_hz()` + re-query `vkGetRefreshCycleDurationGOOGLE()` 1 Hz (`android.c`, `device.c`) | Mode 4 không còn bị tụt về 30 FPS khi màn khởi động ở 60 Hz |
| `215243b` | **SGSR1 Hardware Sampler (`textureLod + textureGather`)** trên Mali-G925 (`shaders.c`, `exec.c`) | `[gpuprof]` upscale `0.832 → 0.652 ms` (**-21.6%**), sạch 100% trên `A2B10G10R10` |
| `3d9d0d7` | **Selective ROAA=2 + `inplace_nobreak` CHỈ cho `ncolor >= 8`** (`vk.h`, `device.c`, `rpcompat.c`, `exec.c`) | `fbbreaks/2s` `740 → 210` (**-71.6%**), GPU G-buffer `7.055 → 5.238 ms` (**-25.8%**), skin peak `-1.8 °C`, CPU/GPU peak `-21 °C` |
| `854a63f` | **Snapshot vcache & UI vertex + sửa `descriptor_plan`** (`exec.c`) | Sửa bug `descriptor_plan` bỏ sót `UNIFORM_BUFFER_DYNAMIC`, bảo vệ vcache dưới `sync_lag=1`, tốn `0.0 MB` copy thừa |
| `8256407` | **SGSR1 `UseEdgeDirection` (Qualcomm) + AF 8× floor** (`shaders.c`, `exec.c`, `textures.c`) | Nét cảnh xa & viền chéo rõ hơn, tổng GPU `[gpuprof]` `29.09 ms` |
| `c282edf` | **Auto-fallback 30.43 ↔ 40.58 FPS theo Tiết kiệm pin / 60 Hz** (`platform.h`, `android.c`, `device.c`, `objects.c`) | Đọc `PowerManager.isPowerSaveMode()` qua C JNI (hotlib 100%), fix lỗi làm tròn 60 Hz & jitter ±2 µs |
| `fb580e6` + `ce9148b` *(v16)* | **Xóa vòng đen bầu trời (`d->max_aniso > 1.0f`) + ADPF `mode_ns = 22.5 ms` + VMA BDA flag** (`textures.c`, `android.c`, `device.c`, `objects.c`, `exec.c`) | Ngoài thế giới giữ cứng **40.5–40.8 FPS suốt 60s** (`max 26 ms`, `305k–405k draws/2s`). Phát hiện 3 vấn đề mới từ log sống `v16_live.log`/`v16_live2.log` → xử lý ở v17 |
| `b992d0f` *(v17)* | **Giai đoạn 1 — Sửa vách nhiệt 40 °C + gỡ sụt 27.5 FPS hội thoại + chẩn đoán `[font-bda]`** (`objects.c`, `framepace.c`, `android.c`, `platform.h`, `exec.c`) | `thermal step 2` kích đúng ở `39.5 °C` (`wt 1226 → 17 ms`, về 30 FPS ngay). Log `[font-bda]` phát hiện lỗi `span = 703 MB` làm `snapped=0` |
| `4830e81` *(v18)* | **Giai đoạn 2 — Hạ sàn `MIN_ANISO 8× → 4×` + kẹp `font_cap` + telemetry `[mali-flush]`** (`exec.c`, `textures.c`) | `[mali-flush]` chứng minh flush chỉ `0.04–0.06 ms/sub` (KHÔNG phải nguyên nhân nóng 100 °C). Hạ AF `8× → 4×` giữ nét mà triệt tiêu lấp lánh mip địa hình xa |
| `af37400` *(v20)* | **Giai đoạn 3 — Diệt 100% nháy chữ `nn::font` (`snapped=1` 8/8 draw) + Full màn hình 20:9 Ống nhòm Purah Pad Scope** (`exec.c`) | `[font-bda]` xác nhận **8/8 `snapped=1`** (`span = 384..1024 B`, `outptr=0`) cho cả `570×105` lẫn `1920×1080`; 423 frame chữ menu `0` nháy; `v20_scope2.png` xác nhận Scope kín 100% 20:9, viền đá Zonai áp sát 2 mép không bị méo, vòng tâm ngắm & nút giữ đúng tỷ lệ 1:1 |
| `1126c2a` *(v22)* | **Giai đoạn 4 — Diệt tận gốc lỗi tụt về 17–21 FPS & SoC vọt 94–100 °C ở 40 °C (`ADPF_GPU=1` mặc định cho Mali + tách `SyncWait` khỏi CPU ADPF + giảm luồng ADPF động 6→4→2 + `GUEST_X4=1` + re-pin `render_main` sau `report2` + `warm1` tại `37 °C` + khử băm trùng trang `vc_flush`)** (`exec.c`, `android.c`, `framepace.c`) | **A/B tại `41.1–41.4 °C` pin:** `SyncWait` rơi **`927 ms → 3 ms` (`-99.7%`)**, FPS tăng **`25.1 → 30.4 FPS`**, `SOC` giảm **`-12.8 °C` (`82.2 → 69.4 °C`)**, `SKIN` mát hơn **`-1.0 °C`**! User test thực chiến 18.5 phút xác nhận chữ hết nháy 100%, bầu trời hết vòng đen 100%, `wt` ổn định `15–30 ms` không còn sụt 17 FPS |
| `cb67d22` *(v23)* | **Giai đoạn 5 — Chống ép 30 FPS nhầm ở phòng lạnh + diệt rung 26–28 FPS + căn 1:1 bóng đổ mờ sau chữ (`fs 7234786660b77508`)** (`framepace.c`, `android.c`, `exec.c`) | Chặn `headroom` ảo ở `status == 0` (`35.9 °C` pin); giữ `crit = p - vsync - gpu_wt` ở mọi mức nhiệt + tối thiểu 2 job worker ADPF; thu hẹp `m[8..11] /= g` cho bóng mờ sau chữ |
| **Giai đoạn 6 (`v24`)** | **Ống nhòm Purah Pad Scope chuẩn native 20:9 KHÔNG scale méo vòng tròn (`vkCmdClearAttachments` tô kín 2 mép ngoài `±960` đúng mã màu `#0B131E` của Scope + giữ nguyên khẩu độ tròn 1:1 + đẩy 2 viền đá Zonai áp sát mép màn hình)** (`exec.c`) | Đã build `libmain-v24.so` và đẩy qua SSH `--push-lib`; vòng tròn ống nhòm tròn xoe 100% nguyên bản Nintendo, viền đá không méo, nền 2 bên liền mạch màu xanh đen `#0B131E` không lộ cảnh 3D |
| `c41ac85` *(v33)* | **Adaptive Near-Plane Push diệt Z-fighting cảnh xa (cả zoom lẫn không zoom):** hook `main+0x628c20` đẩy `near 0.10 → 0.90 m` (9×) khi thường và mượt tới `1.50 m` (15×) khi zoom (`fovy < 34°`), bỏ qua cutscene/hội thoại (`native.c`, `objects.c`) | User xác nhận trên Find X8 hết hẳn Z-fighting đồi/đền/vách đá xa cả khi bật lẫn tắt zoom, 0 lỗi hình ảnh/cutscene |
| **`v34`** | **Tối ưu CPU & giảm khựng khu vực mới (0 giảm đồ họa):** (1) `VK_EXT_vertex_input_dynamic_state` (gỡ vertex layout khỏi `PipeKey`, bật an toàn trên Mali `>= r48`); (2) hàng đợi biên dịch 3 mức ưu tiên FIFO + đánh thức ngay bằng `pthread_cond_wait`/`timedwait` `CLOCK_MONOTONIC` (bỏ `usleep`); (3) `vkUpdateDescriptorSetWithTemplate` (Vulkan 1.1 core) cho `Prog`/`AotProg`/`CsProg`; (4) fix `skin_cliff` không ép 30 FPS sớm khi pin còn mát `36.6 °C / headroom 0.38` (`vk.h`, `device.c`, `replay.h`, `exec.c`, `framepace.c`) | Xác minh sống 2 lần (cold + warm AOT) trên Find X8 trong Hyrule Castle Beneath: **40.6 FPS ổn định** (`max 25–28 ms`, `0` lỗi, `0` skipped), ảnh 3D sắc nét 100%; cold load chỉ **800 compile / 948 ms đợi**; warm AOT nạp **520/520 pipeline trong 507 ms** (~2.05 pipe/program, giảm >55% biến thể pipeline); `sets: driver` giảm còn `33–34 ms / 35.7k misses` (~0.92 µs/template) |

---

## 4. Phân tích Kỹ thuật Chi tiết các Lỗi Trọng điểm

### 4.1. Sụt FPS về 17–21 (thậm chí 13.1 FPS) khi máy đạt 40 °C — **ĐÃ GIẢI QUYẾT TRIỆT ĐỂ (`v22`)!**
- **Nguyên nhân gốc 4 lớp (đã đo bằng `LARECOMP_VK_PROF=1` + `ADPF` + `watts` + `p0/p4/p7` trên Find X8 thật):**
  1. **Lớp 1 (`v17`):** ColorOS HAL báo `SKIN status = 2` tại `40.0 °C` nhưng `headroom` vẫn là `0.50 < 0.85` → code cũ không giảm tốc về 30 FPS.
  2. **Lớp 2 (QUẢ BOM ADPF CPU-OVERBOOST — phát hiện ở `v20_hot_prof`):** `exec.c:620` tính `crit = p - g_present_vsync_wait_ns` **không trừ `SyncWait` (thời gian chờ GPU!)**, trong khi **`LARECOMP_ADPF_GPU` đang TẮT (`no_gpu = 1`)**! Khi máy nóng `40.7 °C` pin / `45.4 °C` vỏ và Mali-G925 bắt đầu chạm trần (`gpu = 2,026 ms`), CPU thực tế chỉ tốn **`15.8 ms/frame`** nhưng `ADPF_PERIOD` báo nhầm **`work = 39.4 ms > 33.3 ms`** cho **9–10 luồng CPU** → MediaTek `fpsgo` đẩy `p4 = 2700 MHz, p7 = 2750 MHz` đốt **`5.56–6.83 W`** (lãng phí ~2.5 W nhiệt CPU!), **cướp thẳng ngân sách nhiệt của Mali-G925** khiến `SyncWait` phình thành `927–1,018 ms` và FPS tụt xuống `25 → 17 FPS`!
  3. **Lớp 3 (`render_main` & `guest` rò lên lõi X925 core 7):** ColorOS ADPF reset `cpus_allowed` về `0..7` sau mỗi lần `report()`, làm `render_main` bị đẩy sang core 7 (X925 — đốt 2.9 GHz lúc ấm và bị ColorOS ép xuống **798 MHz** lúc nóng, khiến `render_ms` tăng gấp đôi `17 → 32 ms`!). Tương tự, `g_guest_x4 = 0` cho phép luồng game đánh thức X925.
  4. **Lớp 4 (`warm1` bị bỏ qua ở `37.0–39.9 °C`):** `framepace.c:367` chỉ kích `tl = 1` khi `headroom >= 0.75` dù ColorOS đã báo `status = 1` từ `37.0 °C`.
- **Giải pháp toàn diện (`v22`):**
  1. **`exec.c` (`LARECOMP_ADPF_GPU` mặc định BẬT trên Mali `0x13B5`):** dùng API 35/37 `APerformanceHint_reportActualWorkDuration2(cpu_ns, gpu_ns)` báo tách bạch CPU vs GPU để MediaTek `ged`/`fpsgo` cấp đúng xung cho Mali-G925 mà không kích ảo CPU.
  2. **`exec.c` (Tách `SyncWait` khỏi `crit` & tắt `ADPF_PERIOD` khi `tl >= 1`):** khi mát (`tl == 0`) trừ cả `g_present_vsync_wait_ns + gpu_wt`; khi ấm/nóng (`tl >= 1`) chỉ báo đúng CPU thực (`max(game_busy, render_cpu)`).
  3. **`android.c` (`g_guest_x4 = 1` mặc định trên SoC 3 tầng + giảm luồng ADPF động `6 → 4 → 2` + re-pin `render_main` sau mỗi `report2`/`report` + kẹp chống xoáy `<= 1.05× target` khi `tl >= 2`):** giữ X925 ngủ yên, chỉ boost đúng 2 luồng (`presenting + render`) khi nóng, giữ `render_main` trên cụm 3× X4.
  4. **`framepace.c` (`warm1` tại `status >= 1` / `37.0 °C`):** vẫn giữ **đủ 40.58 FPS** từ `37.0–39.9 °C` nhưng cắt sớm công suất thừa của CPU để kéo dài thời gian chạy 40 FPS; qua `40.0 °C` lùi êm sang **30.43 FPS** bền bỉ.
  5. **`exec.c` (`vc_page_chk`):** khử băm CRC32 lặp trên cùng trang 4 KB trong cùng 1 đợt `vc_flush()` (giảm tải CPU miễn phí, không ảnh hưởng tính đúng đắn).
- **Bảng đo A/B thực tế trên OPPO Find X8 (`2400×1120 → 2760×1256`, SGSR1, 0 hạ đồ họa):**

| Bài đo | Cấu hình | BAT / SKIN | SOC peak (cuối) | Công suất | GPU `wt` | FPS thực tế |
|---|---|---|---|---|---|---|
| `v20_hot_prof` (nóng, `totk_trace_w2`) | Baseline `v20` | `40.7 / 45.4 °C` | `82.2 °C` (`76.2`) | `5.56 W` | **`592–927 ms`** | `28.0` (**min `25.1`**) ❌ |
| `v20_hot_adpf_clean` (nóng) | `ADPF_PERIOD=0, MAX_EXTRA=0, X4` | `41.1 / 45.1 °C` | `72.5 °C` (`71.4`) | `3.44 W` | `167 ms` | `29.56` (min `28.8`) 🟡 |
| **`v20_hot_adpf_gpu` (nóng)** | **`+ ADPF_GPU=1`** | **`41.4 / 44.4 °C`** | **`69.4 °C`** | **`2.77 W` avg** | **`3–16 ms`!!** | **`30.23–30.40` (min `29.4`)** ✅ |
| `v20_base` (150s liên tục) | Baseline `v20` | `38.2→39.9 / 44.6 °C` | `94.3 °C` (`69.4`) | `4.81 W` (`6.39 W` đầu) | `18–129 ms` | `29.97` (min `28.4`) |
| **`v21_hot_default` (120s nóng, 100% mặc định)** | **Mặc định `v21/v22`** | **`40.5→40.6 / 43.7 °C`** | **`74.0 °C` (`64.9`)** | **`2.83 W` avg** | **`27–36 ms`** | **`29.75–30.6` (`0` lần `<25`)** ✅ |
| **`v21_cool_to_hot_180s` (180s liên tục, mặc định)** | **Mặc định `v21/v22`** | **`39.3→39.9 / 44.5 °C`** | **`80.6 °C` (`68.3`)** | **`3.49 W` avg (`-44%` đầu)** | **`25–34 ms`** | **`30.03` (cuối `30.17`, min `29.4`)** ✅ |
| **`v21_40fps_check` (40 FPS ép ngay lúc 45 °C vỏ)** | **Mặc định `v21/v22`** | **`40.8 / 45.0 °C`** | **`75.0 °C`** | `4.15 W` | **`16–25 ms`** | **Khóa cứng `40.6 FPS` (`max 26 ms`) tới `340k draws/2s`!** ✅ |

### 4.2. Chữ hội thoại / nhiệm vụ nháy (`nn::font` — ĐÃ XỬ LÝ 100% ở `v20`!)
- **Nguyên nhân gốc (`v19_scope.log`):**
  ```
  [font-bda] stage 0 out=0 rt=570x105   cb0=512 ns=15 s0=5fb0fa2100+1024 span=5fb0fa2100+737175296 outptr=0 snapped=0
  [font-bda] stage 0 out=1 rt=1920x1080 cb0=512 ns=15 s0=5fb0fa2600+512  span=5fb0fa2600+737167872 outptr=0 snapped=0
  ```
  - Thực tế `st.sbuf[0][0]` (`s0`) của `nn::font` chỉ rất nhỏ (`384..1024 byte`), nhưng `si->cbuf_size[0] == 512` làm `ui_gmem_prepare()` quét luôn `st.sbuf[0][1..14]` và vướng địa chỉ SSBO 3D cũ nằm cách đó **737 MB** trong `HEAP_BASE`, kéo `span` vượt ngưỡng `max_snap` → `snapped = 0`!
  - Phân tích SPIR-V ([17f67c393cfbdef2.spv](file:///home/ruri-meiko/.gemini/antigravity-cli/brain/806e2e9c-f267-4849-b37f-f41d2e7be80a/scratch/17f67c393cfbdef2.spv)) xác nhận shader đỉnh `nn::font` **CHỈ đọc `cb0[17]` = `st.sbuf[0][0]` (slot 0)**.
- **Giải pháp (`v20`):**
  - `exec.c` (`ui_gmem_prepare`): với `font_draw && stage == 0`, đặt `max_slot = st.sbuf[0][0].addr ? 1 : 0`.
  - **Kết quả xác minh (`v20_verify2.log`):** **8/8 draw `snapped=1`** (`span = 384..1024 B`, `outptr=0`) cho cả off-screen `570×105` (`out=0`) lẫn full-screen `1920×1080` (`out=1`); quét 423 frame video chữ menu `0` frame mất/nháy chữ.

### 4.3. Ống nhòm / Zoom Purah Pad của Link lộ viền 2 bên trên màn 20:9 (`v20` — ĐÃ XỬ LÝ 100%!)
- **Nguyên nhân gốc (`v19_scope.log`, `frame 1050`):**
  - Purah Pad Scope dựng lớp che tối quanh khẩu độ tròn bằng 4 mảnh góc (`1364×540` + `556×540`, `x = 0`) và 4 mảnh viền ngoài (`1557×243` + `363×837`, `x = 0`), cộng thêm 2 dải chạm khắc đá Zonai trái/phải neo tại `x = ±960` (`h = 1080`, `w = 201/228` trái, `w = 149/173` phải). Không có mảnh nào thỏa điều kiện `f[132] >= 1919.5` ở `exec.c:5842`, nên 2 dải ảnh 3D bị lộ ở `x < -960` và `x > +960`.
- **Giải pháp (`v20`):**
  - `exec.c:5853`: phát hiện đúng 8 mảnh mask của Scope (`m[16..19] *= g`) và chỉ khi đang vẽ Scope trong frame đó (`scope_frame == pf`), đẩy 2 dải viền đá Zonai ra `m[19] *= g` (áp sát mép trái/phải màn 20:9 mà **không làm méo** họa tiết đá, tâm ngắm tròn, icon pin hay chữ!).
  - **Kết quả xác minh (`v20_scope2.png`):** Kín 100% màn hình 20:9, không lộ viền, không ảnh hưởng màn hình Loading hay HUD thường.

### 4.4. Địa hình ở xa bị nhấp nháy & các hiện tượng đồ họa đã kiểm chứng
- **Địa hình xa:** Đã hạ sàn `LARECOMP_MIN_ANISO` từ `8.0 → 4.0` (`textures.c:2312`, `v18`). Kiểm tra 3 frame lia camera liên tiếp (`v20_pan_3frames_distant.png`) và frame tĩnh (`v20_still_flicker_270.png`) xác nhận đảo trời, dãy núi xa, mây, thác nước hoàn toàn ổn định.
- **Đổ bóng mờ sau chữ (`fs 7234786660b77508`, màn Loading / Scope / Menu — ĐÃ SỬA Ở `v23`!):** Phân tích `frame 600` & `frame 1050` trong `v19_scope.log` phát hiện lớp bóng mờ phía sau chữ dùng shader `fs 7234786660b77508` (`size 0x100`) đặt ma trận NDC 4×4 ở **`f[8..23]`** (thay vì `f[0..15]`) nên trượt qua nhánh thu hẹp widescreen `exec.c:5816`, bị kéo giãn `× 1.236` lệch sang trái/phải so với dòng chữ thật (`No Stone Unturned`, `Next tip`, `Scope`, `Place pin`). Đã sửa ở `exec.c` (`m[8..11] /= g`) để bóng mờ khớp chính xác 1:1 sau chữ!
- **Vòng tròn tối đồng tâm trên bầu trời (`sky_ring_t16.png`):** Do ép AF 8× lên sampler `max_aniso == 1` của sky dome / atmosphere LUT. Đã sửa ở `v16` (`textures.c:2305`, chặn `d->max_aniso > 1.0f`) và xác minh biến mất 100% ở `v18_t36.png` & `v20_overworld2.png`.
- **Viền sáng trên trụ đá (`pillar_edge_zoom4x.png`, `pillar_diff_map.png`):** Kiểm tra zoom 4× và diff 90 frame tĩnh xác nhận `0` pixel nhấp nháy — đó là hiệu ứng cel-rim lighting + half-res bloom nguyên bản của TOTK.

---

## 5. Trạng thái Triển khai Hiện tại (2026-11-21)

- **Hotlib đang chạy sẵn trên Find X8 (giữ nguyên save gốc của bạn):** `android/out/libmain-v33.so` (`3.54 MB`).
- **Kết quả thực tế Giai đoạn 13 (`v33` — Adaptive Near-Plane Push triệt sọc Z-fighting ở xa trên Mali-G925):**
  - **Đo trực tiếp pipeline depth & ma trận chiếu thực tế của TOTK (`depth_probe.log` / `proj_probe.log`):**
    - G-buffer depth là `0x34` = `VK_FORMAT_D32_SFLOAT`, dùng **Standard-Z** (`LESS` / `LESS_OR_EQUAL`), `depthBias = 0`, `near = 0.10 m` (`0x3dcccccd`), `far = 25,000 m` (`0x46c35000`) → tỉ lệ `250,000 : 1` khiến 1 ULP ở 250 m là **`3.73 cm`** (khớp chính xác độ rộng sọc ngang trên bọt thác nước & phiến đá!).
    - Mali-G925 `r49p1` không có `VK_EXT_depth_clip_control` / `VK_EXT_depth_bias_control`, và trong Standard-Z kể cả có `depth_clip_control` cũng chỉ cứu ≤0.5 ULP; giảm `far` cũng vô tác dụng.
  - **Giải pháp `fix_near_plane` (`runtime/native.c`, `runtime/nvn/objects.c`):**
    - Hook chính xác lệnh `ldr s0, [x19, #0x134]` tại `main+0x628c20` (`0xbd413660`) ngay trước khi TOTK lưu vào `sead::PerspectiveProjection::mNear` (`[x20 + 0x98]`) và tự dựng lại `P`, `invP`, `cbuf 0` (đồng bộ 100% sương mù, nước, SSAO, DOF, ánh sáng, đổ bóng, `0.00 ms` GPU, giữ nguyên AOT v5).
    - **Chơi thường:** đẩy `near` `0.10 → 0.90 m` (**9×** độ chính xác độ sâu, `4.1 mm/ULP` ở 250 m, gần bằng chuẩn `1.00 m` của BOTW gốc); **khi zoom Scope (`fovy < 34°`)**: nâng mượt lên **`1.50 m`** (**15×**, `2.5 mm/ULP` ở 250 m). Tự nhả về mặc định khi vào cutscene hoặc hội thoại cận mặt (`rt_in_cutscene() || widescreen_talk()`), không ghi đè `[x19 + 0x134]` trong RAM. Đây là hành vi của v33. Bản sửa trên Find X8 mặc định giữ near plane của game (thường là `0.10 m`) vì camera sát tường có thể cắt qua người Link. Đặt `LARECOMP_NEAR_MIN=0.90` để thử lại cấu hình v33, với `LARECOMP_NEAR_ZOOM` mặc định `1.50` khi bật thử nghiệm.
  - **Kết quả trong cảnh thử v33 trên Find X8 (`v33_verify.log` + test người dùng):** Hết sạch sọc Z-fighting ở cả khi mở zoom lẫn khi tắt zoom, không lỗi đồ họa, không cắt gần bất thường, `fbcopy = 0`, `breaks = 0`.
- **Kết quả thực tế Giai đoạn 12 (`v32` — Port hoàn chỉnh `4fd9095` + Đối chiếu chuẩn vàng `gold_ref` 2760×1256 + PR #80):**
  - **Mở PR #80 lên `mamcjr/TOTKDroid`** (`RuriMeiko:pr/mali-gpu-cpu-optimizations`, đóng PR #79 cũ): gộp sạch 4 commit trên `main` (`85dbbf0`): ADPF Mali GPU/SyncWait/repin, 4-way DS cache + intra-list `gcopy` + WC staging, `STORE_OP_NONE`, và `subpassLoad` tự động 1:1 + selective ROAA.
  - **Đối chiếu video `v31` vs chuẩn vàng `gold_ref` (`2760×1256` @ 16 Mbps, `fbcopy = 2,640–2,706`, `breaks = 0`, `snone = 0`, tắt toàn bộ tối ưu Mali):** xác nhận dải sọc ngang 1-pixel ở bọt thác nước và phiến đá xa ~250m khi zoom Scope xuất hiện **giống hệt 100% trong `gold_ref`** (Z-fighting độ sâu đồng phẳng ở cự ly xa khi `near=1m, far=25000m`, không phải lỗi của tối ưu Mali; đã dò extension Mali-G925 `r49p1` xác nhận driver chưa hỗ trợ `VK_EXT_depth_clip_control`).
  - **Port bổ sung các bản vá ổn định từ upstream `4fd9095` vào `v32` (`objects.c`, `textures.c`, `async.c`, `exec.c`):**
    1. `vk_texture_read_texels()` (`LARECOMP_READTEXELS_GPU=1`): `ReadTexels` trên texture do GPU vẽ đọc trực tiếp từ ảnh Vulkan thay vì RAM CPU cũ (giảm lỗi icon/minimap trống).
    2. `BOOT_SETTLE = 30` (thay vì `150`, từ `BOTWRecomp eefafaf`): `sync_lag` bật lại chỉ sau <1s sau khi tải save.
    3. `async.c`: nhả Core 0 (`kernel_blocking_begin/end`) khi chờ `vk_async_wait_id` / `vk_async_drain`, sửa `Snap.deep` cho `CMD_CALL` lồng sâu > 8 không bị sót fence, cache `LARECOMP_NO_LIST_COPY`.
    4. `exec.c`: `CMD_CLEAR_TEXTURE` hỗ trợ xóa đúng nhiều lớp (`z`, `depth`) trên texture array.
- **Kết quả thực tế Giai đoạn 11 (`v31` — Chặn tụt 12.6 FPS do ColorOS Game Mode & Port tối ưu upstream `03c8c07` + `4fd9095`):**
  - **Chẩn đoán log phiên chơi dài 15 phút (`v30_longplay.log`):**
    - Ở phút 14–15, **ColorOS Game Mode** đẩy ngưỡng `ThermalHAL` `SKIN` lên **`[53, 54, 55] °C`** khiến `PowerManager.getCurrentThermalStatus()` vẫn báo **`0`** (`headroom ~0.54`) dù `SKIN` thực đạt **`46.9 °C`** (`PhoneTemp 46.0 °C`).
    - Cùng lúc đó `BatteryManager` cập nhật theo bước `~0.9 °C` (`37.6 → 38.5 → 39.4 → 40.3 °C`) và đứng ở **`39.4 °C`** — thiếu đúng `0.1 °C` so với ngưỡng `batt_hot_at = 395` (`39.5 °C`) của `v30` suốt >70 giây → ColorOS ép xung sàn Mali-G925 (`gpu = 2002–2051 ms/2s`, tụt **`12.6 FPS`**).
    - Toàn bộ hệ thống render của `v30` trong 15 phút chơi hoạt động rất tốt: `breaks = 26` (`0` break trên pass 8-color & 6-color), `0` skipped, `0` compile, descriptor cache hit **`90.9%`**, `gcopy` reuse **`89.2%`** (`550.8 MB` tái sử dụng). Màn hình Title/Menu khóa ~30 FPS là do `[totk] cutscene: presents held at 30 fps (mask 0x8)` khi chưa vào world HUD.
  - **Bản vá & tối ưu trong `v31` (`vk_fpenv.h`, `device.c`, `async.c`, `shaders.c`, `exec.c`, `kernel.c`, `android.c`, `framepace.c`):**
    1. **Chặn tụt 12.6 FPS trên ColorOS (`framepace.c`, `device.c`, `exec.c`):** căn lại ngưỡng pin theo bước nhảy thật của ColorOS (`batt_warm_at = 38.3 °C`, `batt_hot_at = 39.0 °C` bắt ngay mức `39.4 °C`, `batt_cool_at = 38.0 °C`), kèm lớp bảo vệ phụ `framepace_gpu_sat_sample()` (atomic latch từ render thread: nếu Mode 4 bão hòa GPU `≥ 24.5 ms/frame` & `< 35 FPS` liên tiếp 6s khi pin `≥ 38.0 °C` → lùi êm về `30.43 FPS`).
    2. **Port `vk_fpenv.h` từ upstream `03c8c07`:** đặt `FPCR = 0` trên mọi luồng Vulkan/shaderc/compiler (`vk-render`, `seq_waiter`, `worker`, `translator`, `aot_loader`, `vkCreateDevice`, `shaderc_compile_into_spv`, `vkCreateShaderModule`, `vkCreate*Pipelines`) tránh kế thừa flush-to-zero từ luồng game.
    3. **Port tối ưu upstream `4fd9095`:** `LARECOMP_WT_FAULT_RUN_KB` (mặc định `1024 KB` gộp `mprotect` theo dải liên tiếp trong `wt_fault()`), `g_exec_ns` per-submit timestamp (`BOTWRecomp fd7ec98` bỏ đọc đồng hồ trên từng `draw_()`), và `kernel.c` `CLOCK_MONOTONIC` + `blocking_depth` lồng nhau.
  - **Xác minh thực tế `v31` trên Find X8 (`v31_verify.log`, pin đang nóng `41.9 °C` / `SKIN 44.5 °C`):**
    - **AOT v5 sống sót 100% qua rebuild `v30 → v31`:** `[aot] pre-warmed 2246 / 2246 pipelines (804 programs, 817 prog-meta) in 1094 ms` (`compile 0`, `waited 0ms`, `skipped 0`).
    - **Thermal governor phản ứng trong 2s:** hạ êm `lvl 0 → 1 → 2`, giữ phẳng **`30.2–30.8 FPS`** (`wait 92–148 ms`, **`breaks 0`**, `snone 1647`) — không còn tụt 12.6 FPS.
- **Kết quả thực tế Giai đoạn 10 (`v30` — Sửa triệt để `fetch_entry_exact` cho format 1/2/3 kênh + Sửa mù nhiệt ColorOS Android 17 `status == 0` + AOT Cache sống vĩnh viễn qua các bản build):**
  - **Sửa `breaks/2s` `902–914 → 82` (`-91%`) & `0` lỗi từ chối `fb fetch` (`textures.c`, `vk.h`, `exec.c`, `fb_fetch_analyze.h`):** thêm `vk_format_components()` để `fetch_entry_exact()` chấp nhận swizzle mặc định Vulkan cho các kênh không tồn tại (`0x3F` `B10G11R11_UFLOAT` `{R,G,B,1}` và `0x0A` `R32_SFLOAT` `{R,0,0,1}`); tách bộ chứng minh 1:1 ra `fb_fetch_analyze.h` (nâng buffer dòng `1024`, xử lý `na > 16`, chặn `flip_y/flip_x`). Xác minh trên 254 cặp shader thật của TOTK (`35` proven 1:1) và test sống trên Find X8: `0` lỗi `not exact`, `breaks/2s = 81–82` (`0` break toàn bộ pass 8-color & 6-color), khóa cứng `40.6 FPS` (`24.6 ms`, `wait 20 ms`).
  - **Sửa mù bộ điều nhiệt ColorOS Android 17 (`hle/framepace.c`):** khi `PowerManager.getCurrentThermalStatus()` bị kẹt `0` dù `SKIN >= 41 °C` / pin `39.5–41.4 °C`, vẫn giữ chặn `thermal >= 1` cho `headroom` ảo phòng lạnh, nhưng tin nhiệt pin vật lý `>= 38.8 °C` (`warm1`) và `>= 39.5 °C` (`hot2`, 3s) để tự lùi êm `40.58 → 30.43 FPS` (KHÔNG hạ `scene_scale`).
  - **AOT Cache bền vững qua rebuild & nâng trần toàn game (`CMakeLists.txt`, `gen_trans_hash.cmake`, `exec.c`, `device_compat.h`):** thay `__DATE__ __TIME__` bằng SHA-256 build-time của 4 file dịch shader (`AOT_TRANS_SRC_HASH`), `AOT_VER=5`, nâng `AOT_CAP=16384`, `AOT_PROG_CAP=8192`, `LARECOMP_AOT_MAX=16384`, `pipe_keep=10000` (14 GB+), `VK_BACKEND_PIPELINE_CACHE_MAX=256 MiB`, đổi `aot_record()` sang hash `O(1)`, mở `aot_progs_ready` trước vòng chờ pipeline worker. Kết quả A/B Lượt 1 → Lượt 2: `compile` `-98.7%` (`1,130 → 15`), `skipped` `-99.7%` (`7,339 → 23`), `waited` `-97.6%` (`577 → 14 ms`).
- **Kết quả A/B thực tế Giai đoạn 9 (`v29` — Diệt tận gốc lỗi 2 texture nháy đè nhau trên Mali-G925 bằng Hardware Framebuffer Fetch `subpassLoad` tự động + ROAA chọn lọc + `STORE_OP_NONE=2`):**
  - **Nguyên nhân gốc (xác nhận qua code audit với Claude Opus 5.5 + đo thực tế trên `user_cam_trace.txt`):**
    - `INPLACE_NOBREAK=1` (mặc định ở `8817b0c`) gộp pass 8-color G-buffer nhưng shader vẫn đọc qua `sampler2D` (không phải `subpassInput`). ROAA chỉ đồng bộ truy cập attachment, nên texture unit của Mali-G925 đọc nhầm **bản G-buffer khung trước còn nằm trong DRAM** trong khi khung mới đang ở tile memory → gây hiện tượng **2 texture nháy đè lên nhau theo mảng chữ nhật 16×16** dọc đập bờ hồ, thác nước, vách đá ven hồ và hồ nhỏ mỗi khi xoay cam.
    - Ngược lại, tắt thô `INPLACE_NOBREAK=0` khiến pass 8-color tách thành **16 pass/frame (`896 breaks/2s`, `+1.42 ms` GPU)** và nóng máy tụt 20 FPS sau 2.5 phút.
    - Ngoài ra, bật cờ ROAA lên **mọi** pipeline 8-color (kể cả ~1,100 draw địa hình/vật thể không đọc G-buffer) làm tắt **Mali Forward Pixel Kill (FPK)**, tốn oan **`+0.68 ms/frame`** (`8.35 → 7.67 ms` khi tắt ROAA trên pass thường).
  - **Giải pháp kiến trúc chuẩn Vulkan/Mali (`shader.h`, `translate.c`, `rpcompat.c`, `textures.c`, `device.c`, `shaders.c`, `exec.c`):**
    1. **Bộ chứng minh tĩnh 1:1 tự động (`analyze_1to1_gbuf_slots`) + Hardware `subpassLoad`:** lúc dịch shader, tự chứng minh cả VS (`vK.w == gl_Position.w`, `vK.xy == (w ± pos.xy) * 0.5`) lẫn FS (`texture(tS, vec2(vK.x/vK.w, vK.y/vK.w))` không có offset/khúc xạ/gather/tsize) → tự sinh `layout(input_attachment_index=k) uniform subpassInput` + `subpassLoad()` đọc thẳng từ tile on-chip có ROAA đồng bộ (**không hardcode hash**, tự hoạt động toàn game, lưu sẵn `fb_fetch_cand_mask` trong AOT `prog_manifest.bin`, không skip draw khung đầu). Mọi đọc feedback khác dùng `INPLACE_NOBREAK=0` an toàn tuyệt đối.
    2. **ROAA chọn lọc (`PipeKey.roaa_color`):** chỉ bật `VK_PIPELINE_COLOR_BLEND_STATE_CREATE_RASTERIZATION_ORDER_ATTACHMENT_ACCESS_BIT_EXT` cho đúng các pipeline `subpassLoad`, mở lại hoàn toàn **Mali Forward Pixel Kill** cho toàn bộ draw địa hình/vật thể còn lại.
    3. **`STORE_OP_NONE=2` (color+depth)** mặc định trên Mali-G925 (`snone` tăng `1,275 → 2,113/2s`).
    4. **Sửa 2 lỗi post-process không làm mờ (`shaders.c`):** giữ alpha gốc `cM4.a` trong cả 2 biến thể `fxaa.frag`; thay cổng bật/tắt cứng `edgeVote > T` trong SGSR1 bằng `smoothstep(0.5*T, 1.5*T, edgeVote)` và đổi `clamp(..., 0.0, 1.0)` sang `max(..., vec3(0.0))` tránh cắt sáng HDR `> 1.0` trên `B10G11R11_UFLOAT` (`format 122`).
  - **Kết quả xác minh thực tế trên Find X8 (`v29_auto2`, `v29_static_fetch` vs `FEEDBACK_COPY=1`, `v29_soak3m`):**
    - **`breaks/2s`:** **`896` (`NOBREAK=0`) / `164` (`8817b0c`) → `80`** (**0 break trên toàn bộ pass 8-color & 6-color**, chỉ còn 1 pass 1-color `80×36` tốn `0.041 ms`!).
    - **GPU 8-color pass (`[gpuprof]`):** **`6.59 ms` (7 passes)** — **nhanh hơn `-0.34 ms` so với cả bản lỗi `8817b0c` (`6.93 ms`)** và **nhanh hơn `-1.76 ms` so với `NOBREAK=0` (`8.35 ms`)**!
    - **Chất lượng hình ảnh:** zoom 1:1 đập bờ hồ, thác nước, vách đá, hồ nhỏ **sạch 100% mảng nháy đè nhau**; đối chiếu tĩnh với chuẩn vàng `LARECOMP_FEEDBACK_COPY=1` (`2,496` copies/2s, `31.7 FPS`) giống hệt 100% trong khi `v29` đạt `35.3–40.9 FPS` (`0` fbcopy).
    - **Soak nhiệt 3 phút liên tục (`v29_soak3m`, khởi điểm đã ấm `35.4 °C`):** `40.6 FPS` ổn định 2 phút đầu, chuyển êm sang `30.0–31.8 FPS` ở phút thứ 3 (`min 29.4`, `avg 37.09 FPS`, pin `35.4 → 37.3 °C`, **0 tụt 20 FPS**).
- **Kết quả A/B thực tế Giai đoạn 8 (`v28` — Triệt nháy xa + Tối ưu băng thông/CPU ARM64 & Mali-G925):**
  - **Diệt hiện tượng *"xa xa còn nháy nháy"* (cả đứng yên lẫn lia camera, KHÔNG làm mờ chữ/UI):**
    - Nguyên nhân gốc sau khi khoanh vùng video 300 frame trên vách đá Great Sky Island (`v26` vs `Stage 7/8 OFF`): Stage 7/8 **không gây nháy** (`0` Z-fighting/shadow lỗi); thủ phạm là **răng cưa sub-pixel (aliasing)** trên cây vàng xa, dây cáp cầu mảnh, mép vách đá và đền đổ nát khi `antialias = off`, bị phóng đại bởi sharpening kép (`SGSR1 EdgeSharpness = 2.0, EdgeThreshold = 8/255`).
    - Giải pháp 2 lớp (`exec.c`, `shaders.c`): (1) chạy **`fxaa.frag` (mediump FP16) CHỈ trên cảnh 3D `2400×1120` bên trong `scene_upscale()` TRƯỚC `sgsr1`** (`LARECOMP_SCENE_FXAA=1` mặc định trên Mali-G925 khi `antialias == off`, chỉ tốn **`0.288 ms`** GPU ở 40 FPS / `1.1%` frame, **0 chạm vào HUD/chữ** vì UI vẽ sau ở 1:1 `2760×1256`); (2) tinh chỉnh `SGSR1` sang `EdgeThreshold = 14/255, EdgeSharpness = 1.35` (`0.420 ms`).
    - Xác minh zoom 3× (`exact4_bridge.png`, `exact4_temple.png`, `exact4_trees.png`, `exact4_ui_text.png`, `d2_FXAA+SGSR_pan.png`, `v28_final_scope.png`): cáp cầu xa liền mạch, mép vách đá/đền mượt không còn răng cưa nhấp nháy khi đứng yên hay lia camera, chữ `"A Climb down"` / `"Scope"` sắc nét 1:1 y hệt bản gốc, Ống nhòm 1:1 liền mạch `RGB(7,14,23)`.
  - **Tối ưu băng thông & CPU mức chip đã xác minh A/B (`exec.c`):**
    - `LARECOMP_VK_GCOPY_LIST=1` (mặc định trên Mali-G925, bảo vệ vòng đời bằng `Chunk.gen` + epoch `gcopy_list_seq`): giảm **`-20%`** copy UBO/frame (`0.782 → 0.632 MB/frame`), giảm `cbuf` CPU **`-26%`** (`1.33 → 0.99 ms/frame`) và `exec` CPU **`-27%`** (`15.0 → 11.0 ms/frame`).
    - Nâng descriptor set cache từ direct-mapped `cache[4096]` → **4-way set-associative `cache[1024][4]`** (tỉ lệ hit đạt `78.5–87.3%`, không tăng RAM).
    - Sửa lỗi đọc-sửa-ghi trực tiếp trên bộ nhớ **ARM64 Write-Combined (`memory type 0`)** trong `cbuf_info()` bằng stack buffer L1 trước khi copy 1 lần.
    - Bỏ lệnh gọi `plat_written_pages()` vô ích trên vùng Mali BDA heap trong `vc_flush()`.
  - **Hậu kiểm trung thực — các thử nghiệm ĐÃ LOẠI BỎ vì A/B không đạt:** `LARECOMP_VK_OPT_VS=1` (treo/stall >20s khi tối ưu VS trên Mali), `LARECOMP_VK_UBO_CACHE=1` (tăng `+134 ms/2s` CPU overhead dù chỉ giảm `0.22 MB/frame`), `LARECOMP_MALI_VCACHE_WP=1` (`vc_epoch` tăng mỗi frame khi compute dispatch chạy khiến re-protect lặp lại, 0 lợi ích thực).
- **Kết quả A/B thực tế Giai đoạn 7 (`v25`/`v26`) so với `v24` trên Find X8 (cùng khóa 40.6 FPS, 0 lỗi hình, 0 nháy):**
  - **`fs d8e7a94dd378aa1a` (volumetric/lighting 6-color):** `0.960 → 0.428 ms` (**-55.4%**)
  - **`fs 3ff709fcfa6e5343` (1080p post/composite):** `1.033 → 0.697 ms` (**-32.5%**)
  - **`SGSR1 upscale` (`2400×1120 → 2760×1256`):** `0.698 → 0.486 ms` (**-30.4%**)
  - **`fs 13fe41b7645b246c` (deferred lighting):** `1.182 → 0.841 ms` (**-28.8%**)
  - **`fs 41e26c95606e5dcb` (8-color light masks):** `1.427 → 1.227 ms` (**-14.0%**)
  - **Depth/Stencil `STORE_OP_NONE` (mode 1 — chỉ Depth/Stencil read-only):** bỏ **`~1,230–1,328` lần ghi ngược depth/2s** (~16 pass/frame); tổng GPU giảm **`22.16 → 20.90 ms`** dù cảnh nhiều draw hơn (`364k` vs `229k`), nhiệt SoC trung bình giảm **`78.1 → 73.0 °C`** (`-5.1 °C`).
- **Ống nhòm Purah Pad Scope (`v26`) — Sửa triệt để lỗi 2 dải viền bị sáng xanh xám:**
  - Nguyên nhân `v24`: target `1920×1080` của TOTK (`fmt 0x3f` → `B10G11R11_UFLOAT`) dùng **không gian màu tuyến tính (linear)** nên xóa bằng byte sRGB `11/255, 19/255, 30/255` bị gamma sáng lên thành `RGB(59, 77, 96)`.
  - Sửa ở `v26` (`exec.c:5915`): dùng hệ số linear chính xác `{0.002125f, 0.004391f, 0.008568f}` → ảnh chụp `v26_scope_verify.png` xác nhận khẩu độ tròn 1:1 tuyệt đối, dải viền khớp **`RGB(7, 14, 23)` = `RGB(7, 14, 23)`** (lệch **`0/255`**, không thấy đường cắt), viền đá Zonai áp sát 2 mép 20:9.
- **Tài liệu nghiên cứu 60 FPS & hậu kiểm phần cứng:** xem [FINDX8_60FPS_ROADMAP.md](FINDX8_60FPS_ROADMAP.md).
- **Cài đặt đồ họa đang áp dụng (`totkrecompandroid.ini`):** `frame_rate = 45` (Mode 4: **40.58 FPS** khi mát / **30.43 FPS** khi nóng ≥40 °C hoặc bật Tiết kiệm pin), `scene_scale = 1.20` (`2400×1120 → 2760×1256`), `upscaler = sgsr1` (`UseEdgeDirection` + HW sampler), `antialias = off`, `resolution = 1x`, `aspect = unlocked`. VRS / thermal_res TẮT.
- **Công tắc A/B & chẩn đoán:** `LARECOMP_VK_FB_FETCH=0/1`, `LARECOMP_VK_SELECTIVE_ROAA=0/1`, `LARECOMP_LOG_BREAKS=1`, `LARECOMP_SCENE_FXAA=0/1`, `LARECOMP_VK_GCOPY_LIST=0/1`, `LARECOMP_FP16_ALU=0/1`, `LARECOMP_VK_FRAG_NC=0/1`, `LARECOMP_VK_STORE_NONE=0/1/2`, `LARECOMP_GAME_FXAA=0/1`, `LARECOMP_GPUPROF_AT=960`, `LARECOMP_VK_DYN_VTX=0/1`, `LARECOMP_VK_DESC_TEMPLATE=0/1`.

---

## 6. Chuỗi tối ưu Native ARM64 & Mali-G925 (`v45 → v58`, cập nhật 2026-11-28)

### A. Toàn bộ các tối ưu ĐÃ ÁP DỤNG mặc định trên Find X8 (Native `runtime/native.c` + Vulkan/Mali)

| Nhóm / Hạng mục | Vị trí & Cơ chế | Kết quả đo thật (Find X8) | Pros | Cons / Lưu ý & Công tắc |
|---|---|---|---|---|
| **H1: ASTC 4×4 phần cứng (`v46`)** | `runtime/nvn/bc1_astc.c` (BC1/BC3/BC4/BC5 → ASTC 4×4) | Upload `-44%` (`295 → 164 MB/2s`), GPU mem `-381 MB` (`2464 → 2083 MB`) | Tiết kiệm mạnh VRAM & băng thông DDR, `0` illegal block | Tốn CPU lúc load texture lần đầu (`bc1_astc` ~4–5 ms lúc load save) |
| **H2: Pool watch CPU_CACHED (`v46`)** | `nvn_pool_table.h`, `tex_pool_watch.h`, `VcEnt.pool_flags` (`exec.c`) | `vc_flush` **`-88.5%`** (`130.2 → 15.0 ms/2s`), CPU exec `-4.48 ms/f` | Bỏ scan hash trang CPU không bị guest flush | Phụ thuộc `nvnMemoryPoolFlushMappedRange` tracking (`LARECOMP_TEX_POOL_WATCH`) |
| **H3: Mali Tile (`v46+`)** | `det_with_fbfetch_on()`, `LOAD_OP_DONT_CARE`, `STORE_OP_DONT_CARE`/`NONE=1` | Gỡ `~7–9k` color slot thừa/10s, `18–23k load_dc/10s`, `6–7.8k store_none/10s` | Cắt đọc/ghi DRAM tile TBDR, mát SoC hơn | Yêu cầu guard chặt (`v56` vá thêm `det_miss` & `render_off` tránh nháy) (`LARECOMP_VK_LOAD_DONT_CARE`, `LARECOMP_VK_DISCARD_DONT_CARE`, `LARECOMP_VK_STORE_NONE`) |
| **`fix_cubemap_throttle` (`v47+`)** | `runtime/native.c` (`main+0x0bf360`, xóa bit 2 `CubeMapMgr`) | Chạy 1/4 ở steady-state (boot warmup 180, gap warmup 48) | Bỏ ~75% pass `64×64` + chuỗi lọc IBL 145 pass ở cảnh tĩnh | Ánh sáng IBL/sky-probe đổi chậm hơn 4 frame khi thời tiết chuyển cực gắt (`LARECOMP_CUBEMAP_DIV=4`, `<=1` để tắt) |
| **`rt_totk_dyn_ubo_ring_safe` (`v48+`)** | `runtime/native.c` (`*0x3accff8` `DynamicUniformBlockAllocator` 4 MiB linear ring) | ~8.8–10.7k UBO binds zero-copy/10s ngay dưới `sync_lag=1` | Giảm copy UBO ring an toàn 100% khi 3 frame `< 1/3` ring & head `< 1/2` | Tốn check range nhỏ mỗi lần bind (`LARECOMP_UBO_RING_DIRECT=1`) |
| **`fix_near_plane` (`v49/v51`)** | `runtime/native.c` (`main+0x628c20`) | Near `0.10 → 0.45 m` (zoom `0.65 m`, nhả ở cutscene/talk/`fovy < 0.42`) | Tăng 4.5×–6.5× độ chính xác D32, giảm sọc Z-fighting xa | Nếu đẩy lên `0.90 m` dễ cắt đầu Link khi đứng sát tường (`LARECOMP_NEAR_MIN=0.45`) |
| **CPU Fastpath (`v52`)** | `NvnTexture.rt_bind_gen` O(1), `fsh[1024].seq`, single-pass `frag_h/e`, `if (snap_any)`, 8-way MRU `set_memo[2][8]` (`nvn.h`, `exec.c`) | Giảm duyệt `O(n)` ở `draw_()` khi bind RT & texture | Mở CPU headroom trên X4 cho 50–60 FPS | Chiếm thêm ít BSS static cho cache (`LARECOMP_SET_MEMO=1`) |
| **`fix_shadow_cull_far` (`v53`)** | `runtime/native.c` (`main+0x683700`, `c1=0.35, c2=1.40, c3=4.00 m`) | Shadow draws/pass **`-66%`** (`294.2 → 99.5`), cascade 0 cận cảnh giữ nguyên 100% | Cắt gần 2/3 lượng draw & vertex shadow xa mà bóng gần vẫn sắc nét | Vật thể cực mảnh ở cự ly rất xa (cascade 2–3) bỏ đổ bóng sớm (`LARECOMP_SHADOW_CULL_SCALE=1`, `0` để tắt) |
| **Compact `SetMemoKey` (`v53`)** | `exec.c` (`~2.6 KB → ~600 B`, hash kép 128-bit cho UBO/Tex) | So sánh 8-way nhanh gọn trong L1 cache | Giảm thời gian `sets` hash | Cần `ubuf[]`/`sbuf[]` song song để invalidate đúng lúc `CMD_UPDATE_UNIFORM_BUFFER` |
| **Native 20:9 Quick Switch + Sort (`v54–v55`)** | `fix_capture_pane_uv_wide` (`main+0x001c030c`) + `fix_capture_pane_wide` (`main+0x028fbc04`) + left-dock banner trong `exec.c:cbuf_info` | Hết 100% 2 dải blur hai bên khi đổi vũ khí/vật liệu/cung/khiên; thanh `By type / Sort (Y)` kéo sát mép trái 20:9 | Chuẩn pixel theo framebuffer 20:9, không che chữ Sort | Có thể tắt riêng phần Capture UV qua `LARECOMP_NO_NATIVE_CAPTURE_WIDE=1` |
| **Sửa 3 lỗi nháy thế giới (`v56`)** | `exec.c`: (1) `det_miss` đặt `st.rt_dirty = true`; (2) `set_memo_invalidate_range()` gọi trong mọi `guest_copy_invalidate()`; (3) chặn `begin_pass_load_dont_care()` khi `render_off` | Dứt điểm các nguyên nhân mất 1 draw ở target phụ, DS giữ UBO cũ sau writeback/copy, và xóa nhầm tile khi `render_enable=0` | Loại bỏ 3 nguồn nháy khung hình khi di chuyển/xoay cam | (1) pass nào mới học target tách sẽ restart đúng 1 lần đầu tiên; (3) bỏ qua `load_dc` ở draw bị conditional render tắt |
| **`TexContentCache` + $O(1)$ `views_forget` (`v58`)** | `runtime/nvn/vulkan/vk.h` (`TexBackend.view_slots[4]`), `runtime/nvn/vulkan/textures.c` (`tex_cache_put`/`take`, `views_forget`, `vk_image_view`) | `v58_prof` / `v58_60fps` vs `v57_60fps`: `tex (upload)` `235–321 (180–267) → 105–144 (53–92) ms/2s` (`-67%` đến `-76%`), `[hitch]` steady-state `>50 ms` `19 → 3` (`max 31–46 ms` nhiều cửa sổ), `views created/2s` `164–201 → 75–84` (`-56%`), `upload/2s` `288–304 → 197–228 MB` (`-30%`), `[tex-cache]` hit ~`50–57%` (`203–219 hits`, cứu `98.8–109.4 MB/10s` ở `v58_prof`; `336–350 hits`, cứu `188.8–196.6 MB/10s` ở `v58_60fps`), FPS Unlocked `42.5–43.7 → 44.5–47.5 FPS` (`gpu 1943–1966 > cpu exec 1750–1764 ms`, `0` skipped, `det_miss=0`, `RAM ~5674 MB`, `v58_60fps` `BAT 37.0→37.1 °C / SKIN 37.8→42.4 °C`, `v58_prof` `BAT 37.9→38.3 °C / SKIN 39.9→44.4 °C / SOC 94.9 °C`) | Cắt mạnh khựng streaming BC→ASTC trên Mali-G925 khi TexToGo đẩy/nạp lại tài nguyên; loại bỏ quét tuyến tính `16,384` slot `view_tab` + bump `vk_view_gen++` thừa | Giữ thêm tối đa `256 MB` VRAM trên máy ≥8 GB (tự tắt `0 MB` khi `vk_low_ram()`); khi game tạo 2 bản sao giống nhau cùng lúc chỉ 1 bản vào cache (`hits ≈ misses`). Tắt/điều chỉnh bằng `LARECOMP_TEX_CACHE_MB=<0..1024>` |

### A2. Phân tích tụt FPS phiên chơi thực tế (`user_play_recent.log`) & Benchmark khóa cứng 30 FPS (`v58_lock30`)
- **Phiên chơi thực tế trên OPPO Find X8 (`android/out/hydrogen/user_play_recent.log`, `v58`, `12.3 phút`, `t=8.1..737.7s`, `22,532 frames`, `frame_rate = unlocked` / mode 5, `scene_scale = 1.20`, `game_fxaa = 1`, `sgsr1`):**
  - **Nguyên nhân chính — Thermal governor bỏ sót `fps_mode == 5` (`runtime/hle/framepace.c:403, 425, 460`):** `framepace_thermal_sample()` chỉ hạ nhịp ở các mode `{0, 2, 4}`, nên dù HAL báo `status 2` và `batt 38.5 → 39.4 → 40.6 °C`, app vẫn ghi `[framepace] thermal step 2 ...: CPU/ADPF backoff (keeping mode 5)`. Đến `t=625..740s` (`lvl 2 → lvl 3`), ColorOS bóp xung phần cứng khiến FPS ngoài thế giới sập còn **`18.16 avg / 10.9 min`** (`max 69–260 ms`, `[kernel] core 0` wait tăng lên **`7,673–12,900 ms / 30s`**, giữ lock `42–51%`, ngay cả menu/pause cũng chỉ còn `17.5–22.6 FPS`).
  - **Bùng nổ draw/streaming & đẩy `[tex-cache]` (`256 MB`):** Lúc chuyển vùng/bờ nước có pha `338k–417k draws/2s`, `upload 202–463 MB/2s`, `tex=2541`, `[tex-cache] cached=600 (255.8 MB), evicts=128–178 (10s)`.
  - **Biên dịch shader rải rác:** các gai khựng đầu phiên / vào vùng mới (`comp=19(336ms)`, `comp=12(303ms)`, `comp=23(219ms)`, `comp=3(239ms)`, `comp=24(215ms)`).
  - **Các quãng 30.0 FPS bình thường + pause nền:** game tự giữ `30 fps` ở cutscene/menu/hội thoại (`[totk] cutscene: presents held at 30 fps`) và có 1 lần treo nền ~`45.5 s` (`t=419..464.8s`).
- **Benchmark khóa cứng 30 FPS trên chính save của người dùng (`android/out/hydrogen/v58_lock30.{log,thermal,png}`, `105s`, `LARECOMP_FORCE_FPS_MODE=1,LARECOMP_FPS=30,LARECOMP_VK_PROF=1,LARECOMP_DRV_TIMES=1`, `scene_scale=1.20`, `2760x1256`, không đụng save/INI):**
  - **Steady world (`t=46.6..109.2s`, 32 cửa sổ, frame `1266..3124`):** FPS **`mean 29.65 / med 30.00 / min 27.3 / max 30.8`**, `0` skipped, **`pace 30, 0 frames over`**, `draws mean 175,363/2s` (peak `268,996`), `passes mean 7,275/2s`, `gpu mean 1,764 ms/2s` (~`29.4 ms/frame`), `cpu exec mean 1,570 ms/2s` (~`26.2 ms/frame`), `tex mean 87.5 ms` (`upload 51.9 ms`), `upload mean 118.4 MB/2s`, `RAM 5537 MB`.
  - **Nhiệt độ (`v58_lock30.thermal`):** `SKIN 34.49 → 39.75 °C`, `BAT 33.2 → 34.4 °C`, **`Thermal Status 0`** (`headroom 0`), không bị ColorOS bóp nhiệt trong suốt `105s`.
  - **Pros:** Triệt tiêu hoàn toàn tụt áp nhiệt về `10.9–22.6 FPS`; giữ nhịp `~30.0 FPS` rất ổn định và mát hơn hẳn (`SKIN < 40 °C`, `BAT ~34.4 °C`).
  - **Cons:** Vẫn xuất hiện micro-hitch `>50 ms` (`max_ms mean 63.75 ms, med 64.50 ms, peak 155 ms` ở frame `2451`) vì cảnh bờ nước + `scene_scale=1.20` đẩy tải GPU lên ~`29.4 ms/frame` (chiếm ~88% quỹ `33.3 ms`) và DVFS Android hạ xung cụm `P4/P7` xuống `622–798 MHz` giữa các frame 30 FPS khiến `backend exec` thỉnh thoảng vọt `50–68 ms` ở các frame `3,500–7,126 draws`.
  - **Biến ép test:** `LARECOMP_FORCE_FPS_MODE=1,LARECOMP_FPS=30` (khuyến nghị chơi dài lâu chọn `30` hoặc `40 / 45` Mode 4 trong Settings thay cho `Unlocked`, hoặc bổ sung step-down cho `fps_mode == 5` trong `framepace.c`).

### B. Hook Native có sẵn nhưng TẮT mặc định (Opt-in vì ưu tiên độ nét 100%)
- `fix_shadow_size` (`main+0x6835a4`, `LARECOMP_SHADOW_RES=0`): có thể ép shadow `288`/`512`, **KHÔNG bật** vì làm bóng nhân vật/cỏ rỗ răng cưa.
- `fix_shadow_cascades` (`main+0x683500`, `LARECOMP_SHADOW_CASCADES`): giảm số tầng bóng, **KHÔNG bật** vì mất bóng địa hình trung cảnh.
- `fix_point_shadows` (`main+0xb866b4`, `LARECOMP_POINT_SHADOWS`): giới hạn đèn có bóng, **KHÔNG bật** vì thiếu bóng trong đền/hang.
- `fix_far_clamp` (`main+0x628c30`, `LARECOMP_FAR_CLAMP`): cắt far plane < 25000 m, **KHÔNG bật** vì dễ cụt núi xa.
- `fix_cooldown` (`main+0x2b036c`): bỏ khóa cooldown đổi vũ khí dưới step real-time (chỉ kích khi `rt_realtime()`).

### C. Danh sách ĐÃ NGHIÊN CỨU / ĐÃ THỬ & LOẠI BỎ (DO NOT RETRY — Tránh lãng phí token!)
1. **Patch nhị phân 2-slot → 3-slot UBO ring (`android/out/re/allocator_re.md`):** Bất khả thi an toàn bằng hook in-place vì `mRingMarks[2]`/`+0xa48`/`+0xb8` nhúng cứng trước offset sau, `35` chỗ inline `bfi` flip `1-idx`, `34/124` `agl::UniformBlock` dùng 1-slot (`w2=1`), và `detail::DynamicUniformBlock` chỉ là 1 buffer 64 KiB duy nhất. Thay bằng `rt_totk_dyn_ubo_ring_safe` + HW-CRC32 dedup.
2. **`LARECOMP_UBO_DIRECT_STATIC=1`:** TOTK đặt **0 UBO** trong `CPU_NO_ACCESS` (`ubo_static_hits=0`), bật lên gây thrash memo `256` slot và chậm `+400 ms/2s` CPU.
3. **`VK_REPLAY=1` / `LARECOMP_VK_OPT_VS=1` / `LARECOMP_VK_UBO_CACHE=1` / `LARECOMP_MALI_VCACHE_WP=1`:** Đều đã A/B thất bại trên Find X8 (xem bảng mục 4.4 / `FINDX8_60FPS_ROADMAP.md`).
4. **Hợp nhất G-buffer → Lighting bằng `VK_KHR_dynamic_rendering_local_read` hoặc `ROAA ncolor==6`:** Bị xen bởi 4 pass shadow + 11 compute dispatch + ~20 pass phụ; pass 6-color tách do dispatch ở giữa, không phải feedback break.
5. **Giải thích bọt khí `[gpuprof]` trên `fs bcaf82b3fe3a4e1e` (`256×256`, 6 draws):** Thực chất chỉ mất **`0.093 ms`** (frame 1250), hai frame 1350/1450 báo `2.164 ms` / `1.147 ms` là do kẹp ở mốc `submission start` nên gom cả thời gian GPU ngồi chờ CPU đẩy Submit #2 (`first-to-last` bao gồm GPU idle gap). **Không phải shader GPU nặng cần tối ưu.**
6. **`main+0x028fbc04` (`FrameBufferMultiFilter`) cho Quick Weapon Switch:** Đường render thực tế của Quick Switch capture mask là `nn::ui2d::CapturePane` tại `main+0x001c030c` (đã log xác nhận ở `v55`).
7. **Loading chưa chạy hết thanh đã vào game:** Không phải lỗi — UFS 4.0 + ARM64 native load tài nguyên xong trước khi animation thanh tiến độ lerp tới 100% (`0 skipped`, `0` lỗi log).
8. **`GC_DEDUP_MAX=32768 + LARECOMP_GC_DEDUP_FRAME=1` (`v55`, đã revert ở `v57`):** Đo A/B sạch `v56` vs `v57` ngoài thế giới cho thấy tiết kiệm `0.000 KB/draw` (`0.528 vs 0.528 KB/draw`) nhưng tốn thêm `+0.22 ms/frame` ở `cbuf` và `+0.49 ms/frame` ở `sets` (`v57` trả về `GC_DEDUP_MAX=8192`, `LARECOMP_GC_DEDUP_FRAME=0` đã phục hồi ngay tốc độ `v54`).

### D. Ghi chú Packaging & Git
- Toàn bộ hook trong `runtime/native.c` **chỉ patch trong RAM khi boot** sau khi kiểm tra đúng word tại `guards[]`/`fixes[]` của TOTK `1.4.3` (`build_id 277178b7dba1b6d4949a84778d4abc58b31b34f5`). Người dùng **không cần sửa file RomFS/ExeFS**, chỉ cần cài APK + có file game sạch.
- **Tuyệt đối không commit** file game (`main.bin`, `main.nso`, RomFS, keys, save) lên Git; chỉ commit mã nguồn C/Android của repo.

---

### Quy tắc Bắt buộc cho Agent (`AGENTS.md` / `CLAUDE.md`)
1. **Đọc `docs/FINDX8_WIKI.md` TRƯỚC khi dò mã nguồn hay thử tối ưu mới** để không lặp lại các hướng đã bác bỏ trong Mục C.
2. **Cập nhật `docs/FINDX8_WIKI.md` NGAY SAU mỗi đợt sửa code hoặc thí nghiệm A/B** (kể cả khi thất bại/revert: ghi rõ file/địa chỉ, số đo trước/sau, Pros/Cons, lý do bỏ).
3. Không bao giờ `git push` lên `origin`, không đụng save/`totkrecompandroid.ini`, không cướp màn hình (`am start`) khi người dùng đang chơi.
