# TOTKDroid — OPPO Find X8 Engineering Wiki (`mali-shared`, synced `7be5131` / `v75`)

> Tài liệu wiki tổng hợp liên tục quá trình tối ưu **TOTKDroid** (*The Legend of Zelda: Tears of the Kingdom 1.4.3*, native ARM64 NVN → Vulkan) trên **OPPO Find X8 (CPH2651)**.
> Cập nhật sau mỗi giai đoạn commit để bất kỳ phiên làm việc nào sau này cũng tiếp tục được ngay không mất ngữ cảnh.

---

## 1. Phần cứng & Mục tiêu Chốt

| Hạng mục | Thông số thực tế (OPPO Find X8 `CPH2651`) |
|---|---|
| **OS / ADB** | ColorOS Android 17 (API 37), ADB local USB `<serial>` |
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

## 6. Chuỗi tối ưu Native ARM64 & Mali-G925 (`v45 → v75`, cập nhật 2026-11-29)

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
| **`fix_shadow_cull_far` (`v53`, đã chuyển thành opt-in ở `v60`)** | `runtime/native.c` (`main+0x683700`) | Khi bật `=1`: Shadow draws/pass `-66%`, nhưng với `0.35/1.40/4.00` làm mất bóng cây tầm trung/xa (chỉ hiện bóng vòng quanh Link) | Tắt mặc định (`LARECOMP_SHADOW_CULL_SCALE=0`) ở `v60` để giữ 100% bóng gốc như Switch | Có thể bật lại bằng `LARECOMP_SHADOW_CULL_SCALE=1` nếu muốn nhẹ draw hơn |
| **Compact `SetMemoKey` (`v53`)** | `exec.c` (`~2.6 KB → ~600 B`, hash kép 128-bit cho UBO/Tex) | So sánh 8-way nhanh gọn trong L1 cache | Giảm thời gian `sets` hash | Cần `ubuf[]`/`sbuf[]` song song để invalidate đúng lúc `CMD_UPDATE_UNIFORM_BUFFER` |
| **Native 20:9 Quick Switch + Sort (`v54–v55`)** | `fix_capture_pane_uv_wide` (`main+0x001c030c`) + `fix_capture_pane_wide` (`main+0x028fbc04`) + left-dock banner trong `exec.c:cbuf_info` | Hết 100% 2 dải blur hai bên khi đổi vũ khí/vật liệu/cung/khiên; thanh `By type / Sort (Y)` kéo sát mép trái 20:9 | Chuẩn pixel theo framebuffer 20:9, không che chữ Sort | Có thể tắt riêng phần Capture UV qua `LARECOMP_NO_NATIVE_CAPTURE_WIDE=1` |
| **Sửa 3 lỗi nháy thế giới (`v56`)** | `exec.c`: (1) `det_miss` đặt `st.rt_dirty = true`; (2) `set_memo_invalidate_range()` gọi trong mọi `guest_copy_invalidate()`; (3) chặn `begin_pass_load_dont_care()` khi `render_off` | Dứt điểm các nguyên nhân mất 1 draw ở target phụ, DS giữ UBO cũ sau writeback/copy, và xóa nhầm tile khi `render_enable=0` | Loại bỏ 3 nguồn nháy khung hình khi di chuyển/xoay cam | (1) pass nào mới học target tách sẽ restart đúng 1 lần đầu tiên; (3) bỏ qua `load_dc` ở draw bị conditional render tắt |
| **`TexContentCache` + $O(1)$ `views_forget` (`v58`)** | `runtime/nvn/vulkan/vk.h` (`TexBackend.view_slots[4]`), `runtime/nvn/vulkan/textures.c` (`tex_cache_put`/`take`, `views_forget`, `vk_image_view`) | `v58_prof` / `v58_60fps` vs `v57_60fps`: `tex (upload)` `235–321 (180–267) → 105–144 (53–92) ms/2s` (`-67%` đến `-76%`), `[hitch]` steady-state `>50 ms` `19 → 3` (`max 31–46 ms` nhiều cửa sổ), `views created/2s` `164–201 → 75–84` (`-56%`), `upload/2s` `288–304 → 197–228 MB` (`-30%`), `[tex-cache]` hit ~`50–57%` (`203–219 hits`, cứu `98.8–109.4 MB/10s` ở `v58_prof`; `336–350 hits`, cứu `188.8–196.6 MB/10s` ở `v58_60fps`), FPS Unlocked `42.5–43.7 → 44.5–47.5 FPS` (`gpu 1943–1966 > cpu exec 1750–1764 ms`, `0` skipped, `det_miss=0`, `RAM ~5674 MB`, `v58_60fps` `BAT 37.0→37.1 °C / SKIN 37.8→42.4 °C`, `v58_prof` `BAT 37.9→38.3 °C / SKIN 39.9→44.4 °C / SOC 94.9 °C`) | Cắt mạnh khựng streaming BC→ASTC trên Mali-G925 khi TexToGo đẩy/nạp lại tài nguyên; loại bỏ quét tuyến tính `16,384` slot `view_tab` + bump `vk_view_gen++` thừa | Giữ thêm tối đa `256 MB` VRAM trên máy ≥8 GB (tự tắt `0 MB` khi `vk_low_ram()`); khi game tạo 2 bản sao giống nhau cùng lúc chỉ 1 bản vào cache (`hits ≈ misses`). Tắt/điều chỉnh bằng `LARECOMP_TEX_CACHE_MB=<0..1024>` |
| **Distance-aware `fix_near_plane` + sửa thermal `Unlocked` + ADPF 30 FPS + `set_memo` vtex/fb + Terrain 0-frame flush (`v59`, đã deploy & đo máy thật)** | `runtime/native.c` (`main+0x628c20` + `sead::LookAtCamera` `[[x19+0x18]+8]+0x38/0x44` + 7 `guards[]`), `runtime/hle/framepace.c` (`fps_mode == 5`), `runtime/platform/android.c` (`fm == 1`), `runtime/nvn/vulkan/exec.c` (`stage_set`/`draw_` `vii[16]` & `vk_pool_flush_seq()`), `runtime/nvn/vulkan/textures.c` (`upload_texture_ex`) | `v59_40fps` trên Find X8 (Mode 4 `40/45`, `302,808 draws/2s`, `scene_scale=1.20`, `SKIN 39.3→45.2 °C / BAT 37.9→38.7 °C`, `MD5 30ec23289f237864d26d689562cf8721`): steady `37.55 mean / 38.15 med FPS` (`40.4–41.2 FPS` khi `SKIN ≤ 43.8 °C`), `2` `[hitch] >50 ms`, `tex (upload)` `64.7 (23.4) ms/2s` (`0.86 ms/f`); **`v59_40fps_s100` (`LARECOMP_SCALE=1.00`, `1.25×1.00` = `2000×896`, `SKIN 37.2→41.9 °C / BAT 35.9→36.7 °C`)**: **`39.82 mean / 40.50 med FPS`**, **`gpu 22.67 ms/f`**, **`cpu_exec 17.54 ms/f`**, `7` `[hitch]`, `0` skipped, `RAM 5387 MB`, `SKIN` mát hơn `-3.3 °C` (`SOC ~75–77 °C`) | Scale `1.00` + `SGSR1` + HUD `2760×1256` kéo `gpu` xuống dưới trần `24.6 ms` giữ `40.5 FPS` phẳng & mát hơn rõ rệt; giữ `near 0.10 m` khi `cam_dist ≤ 1.75 m` và `0.85 m` khi cam xa | Ở cảnh >`300k draws/2s` với `scene_scale=1.20` (`2400×1120`), Mali-G925 mất `~25.2 ms/f` GPU nên khi `SKIN > 44 °C` vẫn hạ xung |
| **Tắt mặc định `fix_shadow_cull_far` trả 100% bóng cây xa (`v60`, đã deploy & kiểm chứng)** | `runtime/native.c` (`fix_shadow_cull_far`: default `scale = 0.0f` opt-in) | `v60_40fps_s100` (`LARECOMP_SCALE=1.00`, `MD5 9003ebe4744c4d5b3fa0968acd0852c1`, chạy nối tiếp lúc máy ấm `SKIN 40.1→43.3 °C / BAT 38.0→38.8 °C`, HAL `status 2` nên `framepace` step 2 xuống `30 fps` từ `t=73s`): steady `33.03 mean / 30.30 med FPS`, `draws 306,800/2s` (`4,644 draws/f` vs `3,404 draws/f` khi cull), `gpu 1718 ms/2s`, `cpu_exec 1764 ms/2s`, `0` skipped, `RAM 6423 MB`; ảnh `v60_40fps_s100.png` khôi phục 100% bóng tán cây tầm trung/xa trên cỏ và bậc thềm đền | Hết hoàn toàn lỗi "bóng chỉ render theo vòng tròn quanh Link"; giữ chuẩn đồ họa 100% giống Switch | Tốn thêm `~36%` `draws/frame` cho bóng cây tầm trung/xa so với `v59` (`LARECOMP_SHADOW_CULL_SCALE=1` để bật lại nếu cần nhẹ CPU/GPU) |
| **Sửa bóng ma cutscene (`up_fix`) (`v61`, giữ nguyên ở `v62`)** | `runtime/nvn/vulkan/exec.c` (`up_fix` tại dòng `14532–14541`: đòi `gt->width < st.rt.color[0]->width && gt->height < st.rt.color[0]->height`) | `v61_testA` (`scene_scale=1.20`): hết hoàn toàn `[upsample]` vá nhầm UBO cùng kích thước `1600×896` (`word 150 = 1/1600, 1/896`), giữ nguyên `[upsample] 800×448 → 1600×896` (`40.6 FPS / 24.7 ms`, `v61_testA_26s.png`, `v61_testA_32s.png`) | Xóa bóng ma Link phóng `(1.50×, 1.25×)` trong cutscene do `gl_FragCoord` bị chia 2 lần | Không ảnh hưởng các pass upsample bán phân giải thật |
| **Tắt mặc định `fix_shadow_stagger` + nâng cấp `fix_near_plane` Scope `1.50 m` (`v62`, đã deploy & xác minh NVDEC)** | `runtime/native.c` (`shadow_stagger_init()` mặc định `0` opt-in; `fix_near_plane()` thêm `widescreen_in_scope()` → `near 1.50 m`, `near_far 0.95 m`, `near_zoom 1.35 m`, `dist 1.05..2.20 m`), `runtime/hle/widescreen.c` (`widescreen_in_scope()` `<= 1` frame) | `v62_verify` qua Wi-Fi ADB (`MD5 73fd2494031987b5efca6ea162f3a250`, `50 fixes`, `0` guard error, `LARECOMP_SCALE=1.00`, Mode 4 `40/45`): **đứng yên 230 frame (`v62_pure_stand_check.jpg`) `mean_d1=0.326, max_p99.5=33.0`** (vượt xa `v61` `max_p99.5=103.0`, `DIFF x5` nền cảnh/bóng cây đen tuyệt đối = **0 nháy**), đi bộ (`v62_walk_shadow_check.jpg`) hết sạch 1 đường cắt nét cứng ranh `c1/c2`, `[totk] near plane 0.10 -> 1.50 m (scope)` (15× chính xác D32) và `0.95 m` ngoài thế giới, `37.87 mean / 39.85 med FPS` (`40.6 FPS` lúc đứng & trong Scope), `0` skipped, `fbcopy=0`, `BAT 33.6 °C` | Dứt điểm đồng thời cả 3 lỗi trong `user_show_v61.mp4`: (1) nháy bóng khi đứng & đóng/mở Purah Pad, (2) 1 đường cắt bóng khi đi tới cây, (3) nháy Z-index vật xa trong Scope / sát vách | Trả `c2/c3` về 1/1 đồng bộ với `ShadowMapPool` như Switch gốc (tốn thêm ~15–20% draw ở cảnh rừng so với stagger, `40.6 FPS` vẫn giữ ổn ở `scene_scale=1.00`); **đã phát hiện 2 nhược điểm ở phiên chơi thật 76 phút `user_long_v62.log` → xử lý ở `v63`:** (a) `0.95 m` near plane khiến góc frustum 20:9 nhô `1.43 m > ~0.35 m` gây clip tường khi đứng gần tường; (b) ngưỡng `batt_hot_at=40.0 °C` + `tl_cap=0` + `s_repin_disabled` + `cap_pct 112%` làm kẹt `horae 45.18 °C / 16–22 FPS` |
| **Chặn tụt 16–22 FPS phiên dài (`horae`) + Sửa clip tường 20:9 (`v63`, đã đo sống `user_v63_test.log`)** | `runtime/hle/framepace.c` (`batt_warm/hot/cool_at = 383/390/378`, `LARECOMP_THERMAL_RES=0` mặc định, `framepace_gpu_sat_sample` mở từ `38.3 °C`); `runtime/platform/android.c` (bỏ khóa chết `s_repin_disabled` sang backoff 2s + self-repin `tid=0`, `batt_warm/hot/crit_dc = 383/390/402`, `tl_cap = 2/3/4` giữ top-2 worker game trong ADPF ở `tl>=2`, `cap_pct = 100%/105%` ở `tl>=3/tl==2`); `runtime/native.c` (`fix_near_plane` theo hình học góc frustum 20:9: `near_far 0.95→0.22 m`, `near_zoom 1.35→0.40 m`, `near_scope 1.50→1.20 m`, `dist 2.40..3.80 m`) | **Chẩn đoán & kết quả đo sống trên OPPO Find X8 (`user_v63_test.log`, `311 KB`, `0..24,935` frames):** phần chơi chủ động (`t=0..448s`): **`33.7 mean / 32.5 med / 41.3 max / 16.9 min FPS`**, `0` fbcopy, `0` breaks chính, chỉ `2` draws skipped ở `frame 670`; biên độ theo cảnh: Boot `18.3–41.0 FPS`, Room of Awakening `25.2–40.4 FPS`, chạy ra vách đá `30.4–40.9 FPS` (`med 39.4`), nhảy xuống & load mở đầu (`5.6k–7k draws/f`) `28.3–40.7 FPS` (`med 30.4`), đáp xuống đảo `29.1–41.3 FPS` (`med 38.9`, giữ `38–40.6 FPS` >2 phút lúc `BAT 35.7→37.7 °C`), `near 0.22 m` hết kẹt tường và 4 luồng ADPF chạy đúng (`v62` `user_long_v62.log` lưu kèm) | Khôi phục ổn định đầu game & mở lại ADPF đa luồng, giữ 100% độ nét gốc (`LARECOMP_THERMAL_RES=0`) | **3 vấn đề còn sót từ test `v63` (đã xử lý ở `v64`):** (1) bóng hơi rung rinh/mờ + mặt cắt ngang khi đi ngang do `LiSPSM (mode 0)` ở `c0` lệch `Ortho (mode 1)` ở `c1..c3`, kích thước shadow bị co động theo độ cao camera và chưa snap texel; (2) 2 draw `1600×896 with depth` bị skip ở `frame 670` (`comp=32 / 280ms > 200ms`) + `det_miss=7` gây nháy khung khi load cảnh; (3) `BatteryManager` trễ ở `37.7 °C` khiến `framepace_gpu_sat_sample` bỏ qua 20s tụt `33.6→27.9 FPS` trước khi `SKIN 46.2 °C` (`horae` bóp xuống `10.4–15.8 FPS` khi treo máy) |
| **Bóng nét & ổn định native + Diệt nháy khung lúc load + Lùi nhiệt `SKIN`-lag (`v64`, đã build & stage `hotlib`)** | `runtime/native.c`: RE `main.bin` (`0x6835a4`, `0x6836a8`, `0x683724`, `0x0c40f0..0x0c4568` `DepthShadow::calcCascade`), nâng cấp `fix_shadow_size` (`LARECOMP_SHADOW_QUALITY=1024`, bỏ co theo độ cao camera), thêm `fix_shadow_mode_c0`/`fix_shadow_mode_cn` (ép đồng nhất `Ortho=1` trên mọi cascade `c0..c3`), thêm `fix_shadow_snap` (khóa cạnh vuông đẳng hướng theo từng cascade với hysteresis `8%` + snap tâm lên lưới texel `D/W`, +3 fixes & +8 `guards[]`); `runtime/nvn/vulkan/exec.c`: tăng `wait_built_budget` Mali-G925 `200 → 500 ms` & `LARECOMP_MENU_CLOSE_WAIT` `3 → 6` khung; `runtime/hle/framepace.c`: hạ ngưỡng `LARECOMP_GPU_SAT_BATT_DC` `383 → 365` (`36.5 °C`) | **`MD5 v64: a98a5671b719a604aa11b42fb40426fe`** (`3.7 MB`, đã thay bằng `v65`) | Cố định shadow map sắc nét; đồng nhất `c0..c3` Ortho + snap texel; cắt nháy skip draw; lùi `30.4 FPS` sớm hơn | Tải GPU/nhiệt của `1024×1024` + `STORE_OP_NONE=1` + `chunk=2000 us` còn tối ưu tiếp được ở `v65` và `fix_near_plane` cần tầng mở rộng cho cảnh nhảy đảo xa (`Z-fighting`) |
| **Triệt nháy load nặng + Hết Z-fighting rơi đảo xa + Giảm nhiệt GPU/Native không mất nét (`v65`, đã build & deploy `hotlib`)** | `runtime/native.c`: thêm tầng 3 `fix_near_plane` (`LARECOMP_NEAR_SKY=0.90 m` ở `cam_dist 5.0..7.5 m` & cutscene rơi đảo `5.5..8.5 m`, giữ `0.10–0.22 m` khi đi sát tường); chỉnh `LARECOMP_SHADOW_QUALITY` `1024 → 896` (`-23.4%` fillrate/băng thông bóng, vẫn nét hơn Switch co động); tăng `LARECOMP_CUBEMAP_DIV` `4 → 8` (bỏ thêm 50% pass IBL steady-state); `runtime/nvn/vulkan/exec.c`: khôi phục `LARECOMP_VK_STORE_NONE=2` (`color+depth` không mất nét, bỏ ~`800+` color writeback/2s), `LARECOMP_VK_CHUNK_US` `2000 → 3500 us` giảm ~50% submit/flush giữa khung trên Mali-G925, thêm `LARECOMP_WAIT_COMPUTE=1` đợi đồng bộ compute shader thay vì skip lúc streaming nặng, hạ ngưỡng `begin_pass` chuyển cảnh `wf + 5 → wf + 2`, thêm `896×896`/`1024×1024` vào `kurg`; `runtime/hle/framepace.c` & `runtime/platform/android.c`: chỉnh ngưỡng sớm `batt_warm/hot/cool = 376/385/370` & ADPF `376/385/398` | **`MD5 v65: cf006842e23c0e34471835311b57e2aa`** (`3.7 MB`, đã thay bằng `v66`) | Diệt cả nháy do skip compute/chuyển cảnh ngắn khi load nặng; nâng `9×` độ chính xác D32 cho đảo xa khi nhảy dù/cắt cảnh mở đầu mà không clip tường gần; cắt rõ rệt nhiệt GPU (`-23%` shadow pixels, `STORE_OP_NONE=2`, `chunk 3500 us`, `IBL 1/8`) và hạ nhịp êm trước vách `horae` | `cubemap 1/8` làm đổi IBL chậm hơn ở cảnh tĩnh (vẫn `1/1` khi load/chuyển vùng); tăng đợi `WAIT_COMPUTE=1` + `wf+2` có thể thêm vài ms trong 1 khung đầu khi vừa vào vùng mới thay cho khung nháy đen. Công tắc mới: `LARECOMP_NEAR_SKY=0.90`, `LARECOMP_NEAR_SKY_LO/HI=5.00/7.50`, `LARECOMP_SHADOW_QUALITY=896`, `LARECOMP_CUBEMAP_DIV=8`, `LARECOMP_VK_STORE_NONE=2`, `LARECOMP_VK_CHUNK_US=3500`, `LARECOMP_WAIT_COMPUTE=1` |
| **Pre-compile trước khi vào game kiểu Genshin: Compute AOT + RomFS `.bfsha.zs` Maxwell→SPIR-V + Màn hình tiến trình (`v66`, đã thay bằng `v67`)** | **Hướng A (`runtime/nvn/vulkan/exec.c`, `vk.h`):** thêm persistent Compute AOT (`cache/compute_manifest.bin`, `AOT_CS_MAGIC` `0x53434F41`, `AOT_CS_CAP=512`) và `vk_aot_progress()` theo dõi cả đồ họa lẫn compute trước khi boot; thêm `vk_precomp_env_info`, `vk_precomp_translate_gfx`, `vk_precomp_translate_cs`. **Hướng B (`runtime/nvn/vulkan/romfs_precomp.c`):** quét 1 lần `Pack/ZsDic.pack.zs` + 11 archive `Shader/*.bfsha.zs` trong RomFS (`romfs.bin`/`romfs.link`, hỗ trợ `material.bfsha.zs` giải nén `94.5 MB` với giới hạn `256 MB`), trích `BNSH`/`grsc` (`0x12345678`/`0x12345679`, dùng đúng `flip_y=0, depth_minus_one=1` của TOTK 1.4.3), dịch đa luồng (4 worker, tự nghỉ 250 ms nếu `BAT >= 42.0 °C`) ra `cache/spirv/*.spv` + `*.smeta` và lưu `cache/romfs_precomp.stamp`. **UI (`runtime/ui/launcher.mm`):** thêm trang `PRECOMPILE` thanh tiến trình vàng Zonai + nút `Skip` trước `boot()`. **Ghi chú RE 1.4.3 `romfs.bin` (máy thật):** `Mals/*.Product.142.sarc.zs` vẫn mang số `142` trong bản 1.4.3 (chỉ `System/Resource/ResourceSizeTable.Product.143.Nin_NX_NVN.rsizetable.zs` là `.143.`), và có đủ `2,562` file `JPja` voice/language trong RomFS | **`MD5 v66: 0002107013707340e9192e4979988e62`** (lần mở đầu chạy thành công `pre-warmed 1924/1924 gfx` + `6519 compiled, 1613 cached, 0 failed` / `34,509` file `cache/spirv/`, nhưng crash `SIGSEGV` khi vào `SetHeapSize` do `v67` mới vá) | (1) Chặn gọn AOT `pipeline_manifest` + `compute_manifest` xong 100% trước khung hình đầu tiên, hết tranh chấp CPU/GPU lúc load menu/save; (2) Dịch trước toàn bộ `.bfsha.zs` của TOTK sang `.smeta` + `.spv` giúp lần đầu qua khu vực mới cắt ~50–60% khựng CPU dịch shader + `glslang`/`spirv-opt`; (3) Lần sau khởi động qua `stamp` tức thì (`~1.5 s`), có nút `Skip` và tự nối tiếp được | Bước cuối driver Mali `vkCreateGraphicsPipelines` cho tổ hợp render-state chưa từng thấy vẫn chạy 1 lần lúc vẽ vật thể đó lần đầu (vì `.bfsha` không chứa `VkPipeline` state); giữ đồ họa 100%. Công tắc: `LARECOMP_AOT_COMPUTE=1`, `LARECOMP_ROMFS_PRECOMP=1`, `LARECOMP_ROMFS_PRECOMP_FORCE=1`, `LARECOMP_PRECOMP_UI=1`, `LARECOMP_PRECOMP_THREADS=4` |
| **Vá crash boot `v66` (`g_heap_base` bị ghi đè) + Fix `.smeta` miss theo ASLR trên Mali BDA (`v67`, đã thay bằng `v68`)** | **Lỗi 1 (`runtime/nvn/vulkan/exec.c`, `vk_prealloc_mali_heap`):** `launcher.mm` (`trigger_play`) gọi `vk_prealloc_mali_heap()` trước khi vào `PRECOMPILE`, map 2176 MB tại địa chỉ ASLR (`0x5f00800000`). Sau đó `main.c:248` reset `g_heap_base = 0x340000000` (`HEAP_BASE_DEFAULT`) rồi gọi lại `vk_prealloc_mali_heap()`, nhưng nhánh `if (gmem_buf && gmem_mali_bda)` lại trả về chính `HEAP_BASE` (`0x340000000` chưa map) gây `SIGSEGV` ngay tại `SetHeapSize`. Đã lưu riêng `static uint64_t gmem_mali_base` và khôi phục `g_heap_base`/`g_heap_max`/`g_heap_relocated`. *(Mod `VietHoa_TOTK_143` KHÔNG liên quan — crash xảy ra trước khi mount RomFS).* **Lỗi 2 (`exec.c:trans_cfg_get/apply` + `romfs_precomp.c` `PRECOMP_STAMP_VER=2`):** dưới `gmem_bda`, GLSL đọc `gheap_.base/.size` động qua binding 17 (`GHeapAddr`), không bao giờ nhúng `maxwell_gmem_base` vào SPIR-V, nhưng `trans_cfg_get()` lại hash `HEAP_BASE`/`HEAP_MAX` vào `MwTransCfg` (`.smeta` key) khiến `.smeta` miss mỗi lần mở lại do ASLR `vkMapMemory`. Đặt `c->gmem_base = 0, c->gmem_size = 0` khi `gmem_bda != 0` và nâng `PRECOMP_STAMP_VER 1 → 2` để tái lập `.smeta` dùng lại ngay `34,509` file `.spv` sẵn trên đĩa | **`MD5 v67: 4749fcee77a278b6646993a2c1b3c139`** (`3,853,576 B` = `3.68 MB`). **Đo boot thật trên máy (`totkrecomp.log` 00:15:39–50):** `pre-warmed 1924 / 1924 gfx` trong **`579 ms`**, `[precomp] RomFS pre-compile complete: 6551 compiled, 1581 cached, 0 failed (11 archives) in 8.5s`, `[main] Mali BDA heap at 0x5effa00000 (2176 MB)`. Chơi 11 phút ổn định `30 FPS` (`det_miss=0, 0 skipped, fbcopy=0`), nhưng lộ 3 lỗi hình ảnh đã vá ở `v68` | Dứt điểm `SIGSEGV 0x340000010` khi vào `SetHeapSize`; giúp 100% cache `.smeta` + `.spv` hit xuyên qua mọi lần reboot/ASLR | `v67` để `wide_map_on=1`, hồi quy `!pass_is_out` ở `font_draw`, và ép `c1..c3` về Ortho → đã sửa hết ở `v68` |
| **Sửa Map kéo giãn 20:9 + Hết nháy chữ hội thoại/nhiệm vụ (`pass_is_out` `nn::font`) + Xóa đường cắt bóng nét/mờ chạy theo Link (`v68`, đã thay bằng `v69`)** | **1. Map chuẩn tỷ lệ 1:1 (`runtime/nvn/vulkan/exec.c`, `wide_map_on`, `cbuf_info`):** đặt mặc định `LARECOMP_WIDE_MAP=0` (opt-in `=1`), tách `is_map_terrain` (`2250×1080` tại `x=0`) khỏi nhánh `full` stretch và xóa dải đen mỏng `~72 px` hai mép ngoài bằng `vkCmdClearAttachments` thay vì kéo ngang `+23.6%`. **2. Hết nháy chữ hội thoại & nhiệm vụ (`exec.c:14948` & `ui_gmem_prepare`):** bỏ điều kiện `!pass_is_out &&` khỏi `font_draw` để mọi draw `nn::font` vẽ thẳng ra output (`1920×1080`) vẫn dùng `font_cap` + `max_slot=1` snapshot đúng vùng chữ `16–128 KB` vào `vk_transient` thay vì trượt `max_snap` về đọc heap không đồng bộ của Mali; thêm `font_like` & bỏ qua `memo` cho `font_like` để tránh đọc nhầm snapshot cũ trong cùng submit. **3. Bóng chuyển tiếp mượt `c0 → c1` (`runtime/native.c:fix_shadow_mode_cn`):** giữ nguyên **`c1..c3 = LiSPSM (mode 0)`** gốc của TOTK 1.4.3 (tắt ép Ortho mặc định, opt-in `LARECOMP_SHADOW_FORCE_ORTHO=1`), chỉ giữ `fix_shadow_size` (`896×896`) và `fix_shadow_snap` cho `c0` (`Ortho` gốc) | **`MD5 v68: 0f756290bed2c4244cb948814d5ac663`** (`3,853,992 B` = `3.68 MB`; chạm lỗi Compute AOT kế thừa từ `v66` ngay dispatch compute đầu tiên khi `compute_manifest.bin` đã có `54` pipeline → đã sửa dứt điểm ở `v69`) | (1) Map chuẩn 1:1 không bị dẹt/kéo giãn và 100% icon/chữ khớp tọa độ (phủ `94.8%` chiều ngang 20:9); (2) Chữ hội thoại & nhiệm vụ `1920×1080` snapshot 100% an toàn chống nháy dưới `sync_lag=1`; (3) Xóa vạch chênh lệch độ nét `7×` (`0.008 → 0.056 m/texel`) cắt ngang trước mặt Link mỗi khi chạy/xoay cam | (1) Mép ngoài cùng `~72 px` mỗi bên màn hình Map là viền đen sạch nếu giữ mặc định `LARECOMP_WIDE_MAP=0` (bật `=1` nếu muốn phủ tràn 100% chấp nhận kéo ngang); (2) `c1..c3` ở `LiSPSM` không dùng `fix_shadow_snap` (`c->x[25]==1` chỉ giữ cho `c0`) |
| **Vá crash Compute AOT (`make_desc_templates` ghi đè OOB `cj->nbinds=0` + sai `UNIFORM_BUFFER_DYNAMIC`) (`v69`, đã thay bằng `v70`)** | **Lỗi 1 (`runtime/nvn/vulkan/exec.c`, `make_desc_templates:4556` & `aot_loader:6544`):** `make_desc_templates` nhận `out[2]` và ghi cả `out[0] = out[1] = VK_NULL_HANDLE`, nhưng `aot_loader` gọi với `nsets=1` và `&cj->desc_tpl` (ngay trước `int nbinds` trong `AotCsJob`) làm `cj->nbinds` bị ghi đè thành `0` → mọi pipeline compute nạp từ `cache/compute_manifest.bin` (`54` cs) rỗng descriptor, gây `SIGSEGV` truy cập `0` trong `libGLES_mali.so` ngay tại `dispatch_compute -> stage_set_build (vkUpdateDescriptorSetWithTemplate)`. Sửa vòng `for (int s = 0; s < nsets && s < 2; s++) out[s] = VK_NULL_HANDLE;` và truyền mảng `tmp_tpl[2]`. **Lỗi 2 (`aot_loader:6526-6534`):** bỏ vòng ép nhầm compute `UNIFORM_BUFFER → UNIFORM_BUFFER_DYNAMIC` vì `build_compute`/`make_layout`/`dispatch_compute` không dùng dynamic UBO cho compute | **`MD5 v69: 7142b6dd3b4a65195af99da772939f87`** (`3,853,768 B`). **Đo thực tế trên Find X8 (`totkrecomp.log` 09:12–09:16, `1,075` dòng):** `[aot] pre-warmed 1962 / 1962 gfx + 39 / 39 cs pipelines in 1769 ms`, `shader-meta: 46 from .smeta / 0 translated`, **`0` skipped**, **`0` hitch**, `30.0–40.7 FPS`, `BAT 34.8–35.5 °C` | Giữ nguyên Compute AOT warm + bản vá Map/Chữ/Bóng, hết hẳn crash, `.smeta` hit `100%` | Vẫn còn 2 hiện tượng nhỏ đã xử lý ở `v70`: (1) `c0` gốc chỉ dài `6.8 m` (`~2.5 m` trước Link) nên vẫn thấy mờ nhẹ ranh `c0/c1`; (2) `check_mask` + helper thread làm clipmap địa hình trễ 2–8 khung khi streaming |
| **PSSM Cascade Split Rebalancing (`main+0x683458`) + Cập nhật 0-frame Terrain Clipmap (`v70`, đã build & stage `hotlib`)** | **1. Thuật toán PSSM mới (`runtime/native.c:fix_shadow_splits` tại `main+0x683458`, `stp s17, s22, [x29, #-0x40]` + siết `fix_shadow_snap` `1.04×`/`0.72`):** đẩy điểm ngắt `c0` (`s22`) từ `~6.8 m` (chỉ `~2.5 m` trước Link) lên `min(16.5 m, c0*2.6, c2*0.35)` ngoài trời (`w15 == 4 && !rt_in_cutscene()`, biến `LARECOMP_SHADOW_C0_FAR=16.5`) — toàn bộ vùng `0..12.5 m` quanh Link nằm trong 1 tầng `c0` Ortho duy nhất (`~1.85 cm/texel` @ `896×896`, snap texel), đồng thời co tỉ lệ chiều sâu `c1` từ `6.8× → 3.3×` đưa vạch chuyển tiếp ra xa `~12.5 m` với độ lệch chỉ **`~1.15×`** (thay vì `3.1×` ngay sát chân Link). **2. Diệt nháy địa hình 2–8 khung khi load (`runtime/nvn/vulkan/textures.c`, `exec.c`):** đặt `check_mask = 0` + kiểm tra đồng bộ không đẩy qua `tex_check_queue` cho `is_array` (`target==4 \|\| layers>1`, clipmap địa hình), giảm `check_mask` xuống `1` cho `CPU_UNCACHED` (vốn không gọi `FlushMappedRange`), và thêm `!vc_page_gpu[p]` vào nhánh `trust_entry` trong `vc_flush()` (`exec.c:12853`) | **`MD5 v70: d8452cb77def129e874a50fc0c2155ae`** (`3,854,488 B` = `3.68 MB`, đã thay bằng `v71`) | Xóa ranh giới nét/mờ trước mặt Link bằng cách gộp vùng gần thành 1 tầng `c0` thống nhất và triệt chênh lệch độ nét `c0/c1`; cập nhật mảng texture clipmap địa hình ngay trong khung `0` | Nới rộng `c0` `6.8 → 16.5 m` trên cùng map `896×896` làm cỡ texel cận chân Link từ `0.8 → ~1.85 cm` (vẫn sắc nét, giữ nguyên `0.8 cm` trong cutscene cận cảnh); tắt đồng bộ mảng texture bằng `LARECOMP_SHADOW_C0_FAR=0` nếu muốn về split gốc |
| **Giảm nhiệt phiên dài & chống tụt 25 FPS (`v71`, đã deploy & đo `[gpuprof]` thực tế trên Find X8, 0 giảm đồ họa)** | **Hậu kiểm log 19.4 phút `v69` (`09:12–09:31`, `BAT 33.5→41.8 °C`, cắm sạc USB, đứng ở Game Over vẫn render 3D `146k draws/2s` phía sau):** tìm ra 4 lỗi đốt điện/kìm xung và vá toàn bộ ở `v71`: **1. Vá điểm mù ADPF PID tại `tl >= 3` (`runtime/platform/android.c:2017`):** `cap_pct` ở `tl==3` trước đó bị khóa `100%` (`= target_ns 33.33 ms`) khiến khi FPS chớm hụt `< 30` (`34–42 ms`), ADPF thấy sai số `0 ms` nên không tăng xung lại, gây tụt dây chuyền `29.9 → 24.5 FPS` dù `SKIN 40.8 °C / headroom 0.49`; nâng `cap_pct` `100→106%` (`tl>=3`) & `105→108%` (`tl==2`). **2. ADPF & `gpu_sat` theo nhịp game 30 FPS (`android.c:1843-1891`, `runtime/hle/framepace.c:518`):** khi `rt_in_cutscene() \|\| g_present_interval >= 2` (cutscene, menu, Game Over), đặt `mode_ns = 31.0 ms` thay vì `22.5 ms`, co luồng ADPF `6 → 3` (`tl_cap = 1`, chỉ giữ `presenting + render + top-1 worker` tương tự `tl >= 2` / Mode 30 `tl >= 1`), và bỏ qua `framepace_gpu_sat_sample` để tránh kích nhầm `thermal step 2`. **3. Diệt `TexContentCache` miss khi quay vòng (`runtime/nvn/vulkan/textures.c:1089, 2181`):** tăng trần giữ tối đa `2` bản sao giống nhau trong `tex_cache_put()` (vượt `RETIRE_FRAMES=4`) + thêm `tex_live_clone()` (`vkCmdCopyImage` GPU→GPU từ texture bất biến đang sống thay vì giải mã CPU BC→ASTC + `vk_transient` lại `~30–45 MB/10s`). **4. Giảm submit giữa khung ở 30 FPS (`runtime/nvn/vulkan/exec.c:3715`):** nâng tự động `chunk` `3500 → 6500 us` trên Mali-G925 khi đang ở 30 FPS (`tl >= 2 \|\| fps_mode == 1 \|\| rt_in_cutscene()`) giảm ~40% số lần `vkQueueSubmit` thừa | **`MD5 v71: 469a3373a909006010c9cf19ed4eb4ac`** (`3,856,784 B`, đã deploy `code_cache/hotlib/libmain.so` `0555`). **Đo `[gpuprof]` + `[upload]` trên Find X8 (`v71_gpuprof.log`, 50s, `BAT 32.7→32.8 °C / SKIN 33.6→36.1 °C`):** `[aot] 1965/1965 gfx + 39/39 cs` (`1660 ms`), `38/0 .smeta`, **`40.6 FPS` phẳng lì** (`165k–168k draws/2s`, `0` skipped, `fbcopy=0`, `det_miss=0`, `snone=1395/2s`), **`[tex-cache] hits=411 clones=96 misses=0 saved=295.5MB (10s)`** (diệt **100% miss**!). **`[gpuprof]` (`f1400/1500/1600` = `25.04 / 22.55 / 24.79 ms`, avg `24.13 ms/f`, `0.00 ms` gap):** Half/Quarter Post+Light **`5.59 ms` (23.2%)**, G-buf 6-color **`3.11 ms` (12.9%)**, Cubemap/IBL/Small **`2.56 ms` (10.6% — spike `3.3 ms` ở nhịp IBL `64×64`)**, Lighting/AA `1600×896` **`2.33 ms` (9.6%)**, Misc/Small **`2.25 ms`**, Compute **`2.18 ms` (9.0%)**, Post/UI `1920×1080` **`1.86 ms` (`fs 3ff709fc` = `1.23 ms`)**, G-buf 8-color **`1.85 ms`**, Shadow 4-cascade `896×896` **`1.41 ms`**, SGSR1 **`0.75 ms`**. **`[upload]` (`~99 MB/2s`):** `71%` (`70.7 MB`, `90k` calls) là UBO per-draw (`ubo_span`), `16%` (`15.9 MB`) `vc_flush` | Giữ nguyên **100% độ nét & chất lượng hình ảnh**, `TexContentCache + live clone` giảm miss về **`0`**, `40.6 FPS` sạch nháy | `vkCmdCopyImage` dùng 1 lệnh copy VRAM GPU; bảng `[gpuprof]` lộ 3 hướng tối ưu GPU không mất nét tiếp theo: (1) Cubemap/IBL vẫn còn pass `16×16`/`64×64` ~1 ms chạy mỗi frame + spike `2.37 ms` ở khung `1/8`, (2) `ubo_span` chiếm 71% `upload`, (3) cụm Post/Light `5.59 + 1.86 ms` (`fs 3ff709fc`, `9d6cd990`, `41e26c95`) |
| **Tắt Game FXAA dưới SGSR1 + Cubemap `1/12` + Atmosphere LUT Throttle (`v72`, đã deploy `MD5_MATCH` & A/B `[gpuprof]`)** | **1. Bỏ Game FXAA trùng khi dùng SGSR1 (`runtime/nvn/objects.c:2007`):** khi `g_settings.upscaler == UPSCALE_SGSR1` và chưa đặt `LARECOMP_GAME_FXAA`, mặc định `game_fxaa = 0`. **2. Nới `fix_cubemap_throttle` (`runtime/native.c:1010`):** tăng `LARECOMP_CUBEMAP_DIV` mặc định `8 → 12` (cap `24`). **3. `fix_atmo_throttle` (`runtime/native.c:1045`, hook `main+0x760cc0` + 5 `guards[]`):** chặn bit `0x40000` (`0x760ec4`/`0x766090`) xuống `1/6` ở steady-state (boot 180, gap 48, cutscene `1/1`, `LARECOMP_ATMO_DIV=6`). *(Ghi chú RE trung thực: `ef5a2a9fd5de6e60` ×12 `16×16` + `19450c13dcc91797` ×10 `64×64` vẫn chạy mỗi frame dù `fix_atmo_throttle` hoạt động với 0 lỗi guard → 22 pass đó không do bit `0x40000` tại `0x760cc0` điều khiển.)* | **`MD5 v72: 88adc6b0e5d645b375d076370ca476eb`** (`3,857,520 B`, `55 fixes`, `0` guard fail, `0` skipped, `the game's FXAA off`). Đo `[gpuprof]` trên Find X8 (`t=50s`, `BAT 34.5→34.8 °C`, `SKIN 36.7→38.6 °C`, ấm hơn baseline `v71` ~4 °C; lưu ý lúc `t=47.7s` chuỗi input kịch bản vào `cutscene mark 1` sau khi 3 frame `gpuprof` đã xong): `f1400/1500/1600` = **`23.27 / 23.63 / 22.52 ms`** (**TB `23.14 ms/f` vs `24.13 ms/f` `v71`**, `-0.99 ms/f`). Steady `[vk]` `t=37.6..45.7s`: **`40.6 FPS`**, tổng passes/2s giảm từ **`11,133 / 10,999` (`~135.8 p/f`) → `10,760–10,772` (`~131.3 p/f`, `-4.5 passes/f`)**. Cụm FXAA/post (`6dc50113` `0.209ms` + `3ff709fc` `1.234ms` + `0dcc1cad` `0.283ms` + `sgsr1` `0.751ms` = `2.477 ms/f`) thu gọn còn `sgsr1` `0.960ms` + `0dcc1cad` `0.470ms` = **`1.430 ms/f`** (**tiết kiệm ròng `-1.047 ms/f` & 2 pass full-screen/f**) | Cắt bỏ hoàn toàn 2 pass FXAA nội bộ (`6dc50113` + `3ff709fc`), giảm ~4.5 pass/frame trong steady-state, hình ảnh qua SGSR1 sắc nét hơn không bị làm mềm 2 lần; `cubemap 1/12` giảm 33% tần suất spike `eb8fe96c` | `game_fxaa=0` chỉ mặc định khi chọn `SGSR1` (`LARECOMP_GAME_FXAA=1` để bật lại); `fix_atmo_throttle` chưa cắt được cụm `ef5a2a9f` (`12×16×16`, `0.418 ms/f`) & `19450c13` (`10×64×64`, `0.390 ms/f`) |
| **Tối ưu GPU Barrier trên Mali-G925 (`v73`, đã build & stage)** | **1. Bỏ barrier `COMPUTE → COMPUTE` giữa chuỗi compute (`runtime/nvn/vulkan/exec.c`, `dispatch_compute`):** chỉ giữ 1 `dchain_after` ở cuối chuỗi (`LARECOMP_VK_DCHAIN_INTER_BARRIER=0`). **2. Bật mặc định `LARECOMP_BARRIER_FRAG=1` cho Mali-G925 kèm dự đoán `det_tab` (`DET_F_VS_READS`) + lọc VS `gpu_owned`:** cho Vertex/Tiler pass sau chạy gối Fragment pass trước mà không làm tách pass giữa chừng. **3. Bỏ barrier giữa các pass ghi render target không chồng lấn (`LARECOMP_BARRIER_ELIDE=1`, theo `(VkImage, layer, level, addr)` + `DET_F_READS_DIRTY`):** cho phép 4 tầng shadow / pass nhỏ độc lập chạy song song | **`MD5 v73: 817222b844cb52c373c4e46c904f45e6`** (`3,861,608 B`, 0 lỗi/warning `exec.c`; đã gộp tiếp thành `v74` cùng upstream `7be5131` trước khi đo `[gpuprof]` vì người dùng đang chơi ở phiên `PID=1631`) | Giảm tuần tự hóa `COMPUTE → COMPUTE` và barrier full giữa các pass rời rạc trên Mali-G925 mà giữ nguyên 100% độ nét | Tắt từng phần qua `LARECOMP_VK_DCHAIN_INTER_BARRIER=1`, `LARECOMP_BARRIER_FRAG=0`, `LARECOMP_BARRIER_ELIDE=0` nếu cần A/B cô lập |
| **Đồng bộ Upstream `mamcjr/TOTKDroid` (`7be5131`) trên nhánh `mali-shared` + 8 PR nhỏ Đợt 1 (`v74`, đã push `fork/mali-shared` & stage `hotlib`)** | **1. Hợp nhất sạch `origin/main` (`7be5131`, `0.5.0-beta+`):** nhận toàn bộ **Zonai Mobile UI** (`launcher.mm`, `ui_theme.*`, `option_rows.*`), **amiibo** (`nfp.c`), bản vá **kiểm tra CPU linear texture mỗi frame chống nháy/mất địa hình (`264e7fb` + `check_mask` 0-frame clipmap)**, `1a89026` HUD toàn màn hình 1.4.3 (kết hợp cùng Purah Pad Scope 20:9 & Quick Switch banner của Find X8), pipeline OOM retry & prewarm. **2. Đóng PR #80 cũ & tách 8 PR nhỏ sạch theo góp ý `mamcjr` từ `7be5131` (Đợt 1):** **PR #104** (`pr/mali-adpf-gpu-duration`), **PR #105** (`pr/cbuf-wc-stack-staging`), **PR #106** (`pr/mali-color-store-op-none`, opt-in mặc định tắt), **PR #107** (`pr/tegra-gob-4sector-copy`), **PR #108** (`pr/mali-native-fp16-alu`, Mali-G925 mặc định bật, Adreno tắt), **PR #109** (`pr/mali-tex-cache-and-views-o1`, `TexContentCache` 256 MB Mali + $O(1)$ `views_forget`), **PR #110** (`pr/mali-det-frag-barriers`, `det_tab` VS hazard + opt-in `LARECOMP_BARRIER_ELIDE=1` mặc định tắt), **PR #111** (`pr/widescreen-143-scope-movie-fixes`, Purah Pad Scope 1:1 + mở đầu 16:9 + Quick Switch + drop-shadow). **Đợt 2** (BDA `r49p1`, `BCn->ASTC fast`, `framepace` thermal governor, `native.c` hooks) giữ lại trên `fork/mali-shared` chờ Đợt 1 merge | **`MD5 v74: e1cff445e24e38d3575c06fa9fd87487`** (`3,936,184 B` ở `android/out/libmain-v74-mali-upstream.so`, build 0 lỗi, đã push `fork/mali-shared`, stage sẵn `code_cache/hotlib/libmain.so` `MD5_MATCH` không cướp màn hình). Trên GitHub: cả **8 PR (#104–#111) đều `OPEN`**; **PR #80 `CLOSED`** kèm phản hồi | Nhánh `mali-shared` đồng bộ đầy đủ code mới nhất của tác giả + vá nháy linear texture `264e7fb` + giữ nguyên toàn bộ tối ưu Find X8/Mali-G925 (`v59–v73`), các phần dùng chung đã tách sạch thành 8 PR nhỏ độc lập | Còn chờ test dài thực tế trên Find X8 (lần đóng/mở app kế tiếp sẽ tự nạp `v74`) |
| **Diệt sọc bóng Shadow Acne + Khôi phục full Preload `romfs_precomp` trên Zonai UI (`v75`, đã build & push `fork/mali-shared`)** | **1. Sửa lỗi sọc kẻ lưới Shadow Acne (`runtime/native.c:fix_shadow_splits`):** chuyển mặc định `LARECOMP_SHADOW_C0_FAR=0` (opt-in nếu muốn thử lại) để trả mặt cắt `c0` về `~6.8 m` gốc thay vì `16.5 m` (~4–5× texel to trên 20:9 gây sọc tự đổ bóng trên mặt đá/tường). **2. Khóa an toàn Mali barrier (`runtime/nvn/vulkan/exec.c`):** đặt mặc định `LARECOMP_BARRIER_ELIDE=0` (opt-in, đồng bộ PR #110) và `LARECOMP_VK_DCHAIN_INTER_BARRIER=1` (giữ barrier hẹp `COMPUTE -> COMPUTE` trong chuỗi dispatch BDA). **3. Khôi phục full Preload (`runtime/nvn/vulkan/romfs_precomp.c` + `runtime/ui/launcher.mm`):** đưa lại `.bfsha.zs` RomFS pre-compiler (4 luồng, `.spv` + `.smeta` qua `gmem_bda`) cùng màn hình `PRECOMPILE` (thanh tiến trình vàng Zonai + nút `Skip`) ngay trên Zonai Mobile UI `7be5131` và giữ nguyên Gfx/Compute AOT | **`MD5 v75: 788c7d5aa32537192e9ab8efa19968fb`** (`~3.8 MB` ở `android/out/libmain-v75-mali-full.so`, build `ninja main` 0 lỗi, 0 warning mới ở `romfs_precomp.c`/`launcher.mm`; nhánh `mali-shared` gom đầy đủ toàn bộ từ preload đến native + upstream `7be5131`) | Xóa nguyên nhân gây Shadow Acne kẻ lưới trong video test `v74`; ngăn thiếu barrier chéo pass/compute; khôi phục đầy đủ màn hình `PRECOMPILE` trước boot mà vẫn giữ Zonai UI mới | Chưa test lại trên máy thật vì ADB đang ngắt (`android/out/libmain-v75-mali-full.so` sẵn sàng đẩy khi cắm cáp); bật lại barrier elide nếu muốn A/B qua `LARECOMP_BARRIER_ELIDE=1` |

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
- `fix_shadow_stagger` (`main+0x0b3794` / `0x0c6608` / `0x0f5bb8`, `LARECOMP_SHADOW_STAGGER=0`): đã tắt mặc định ở `v62` (opt-in nếu muốn thử với `=1`) vì gây nháy bóng lúc đứng yên/mở Purah Pad và đường cắt nét `c1/c2` khi đi bộ tới cây.
- `fix_shadow_cull_far` (`main+0x683700`, `LARECOMP_SHADOW_CULL_SCALE=0`): đã tắt mặc định từ `v60` vì `[x8+0xd50+ci*4]` vốn là tỉ lệ cull `0.0100` theo từng cascade — đẩy lên `0.35/1.40/4.00` gây rớt bóng cây tầm trung/xa tạo "vòng bóng" chạy theo Link.
- `fix_shadow_size` (`main+0x6835a4`, `LARECOMP_SHADOW_RES=0`, `LARECOMP_SHADOW_QUALITY=896`): từ `v64/v65` mặc định khóa floor `896×896` chống co độ phân giải bóng theo độ cao camera (giữ nét hơn gốc, nhẹ hơn `1024` `-23.4%` pixel); `LARECOMP_SHADOW_QUALITY=0` trả về co động của game; `LARECOMP_SHADOW_RES=288/256` hạ độ phân giải thấp nếu muốn (KHÔNG bật mặc định).
- `fix_shadow_mode_c0` / `fix_shadow_mode_cn` / `fix_shadow_snap` (`main+0x6836a8`, `0x683724`, `0x0c40f0`, `LARECOMP_SHADOW_STABLE=1`, `LARECOMP_SHADOW_FORCE_ORTHO=0`): giữ `c0` ở `Ortho` gốc + snap lưới texel ổn định, giữ nguyên `c1..c3` ở `LiSPSM (mode 0)` gốc tránh đường cắt nét/mờ (chỉ ép `c1..c3` về Ortho nếu bật `LARECOMP_SHADOW_FORCE_ORTHO=1`); đặt `LARECOMP_SHADOW_STABLE=0` nếu muốn tắt snap `c0`.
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
9. **Bật mặc định `fix_shadow_stagger` (`c2=1/2, c3=1/4`, thử ở `v61`, chuyển về opt-in `0` ở `v62`):** Bằng chứng giải mã GPU `user_show_v61.mp4` (`5,984` frames) cho thấy TOTK giải phóng/cấp phát lại `shadow_map_depth` qua `RenderBufferPool` mỗi frame (`0x000fca60`/`0x000d8434`), nên khi skip clear+draw `c2/c3` xuất hiện: (1) nháy sáng/bóng đổ trắng xóa ngay cả khi đứng yên và ở frame đóng/mở Purah Pad (`f#3342`, `bug1_stand_still_check.jpg`, `max_p99.5=103.0`), và (2) **1 đường cắt nét cứng** giữa ranh `c1` (1/1) với `c2` (đứng im) khi Link bước tới gần cây (`bug2_walk_shadow_check.jpg`, `f3783_close2.jpg`). **KHÔNG bật mặc định lại** trừ khi khóa cứng persistent depth texture riêng không quay vòng pool.
10. **Ép trực tiếp `w25 = 2` trong `DepthShadow::calcCascade` (`main+0x0c40f0`):** Nhánh có sẵn của Nintendo tại `0x0c4498` đọc `[x19 + 0x124]` (đường kính bounding sphere) vốn **chưa từng được TOTK 1.4.3 khởi tạo** (`bic` tại `0x6836a4`/`0x683714` chỉ ghi `0/1` vào `+0x68`, nên `[x19+0x124]` bằng `0` → chia cho `0`). Phải dùng `fix_shadow_snap` trên mode `1` để tính cạnh vuông `D` + snap texel an toàn 100%.
11. **Ép `c1..c3` từ `LiSPSM (mode 0)` về `Ortho (mode 1)` (`fix_shadow_mode_cn`, thử ở `v64–v67`, tắt mặc định ở `v68`):** TOTK 1.4.3 mặc định dùng `Ortho (1)` chỉ cho `c0` và `LiSPSM (0)` cho `c1..c3`. Khi ép `c1` thành Ortho đều kèm khóa vuông `49.8 m`, mật độ texel nhảy đột ngột **`7×`** từ `c0` (`0.008 m/texel`) sang `c1` (`0.056 m/texel`) → tạo **1 vạch cắt ngang ranh giới bóng nét / bóng mờ quét theo Link** khi di chuyển/xoay cam. Không bật mặc định `LARECOMP_SHADOW_FORCE_ORTHO=1`.
12. **Kéo mặt cắt `c0` lên `16.5 m` (`fix_shadow_splits`, `LARECOMP_SHADOW_C0_FAR=16.5` mặc định từ `v70–v74`, đã tắt ở `v75`):** Trên khung hình 20:9 ultrawide, đẩy `c0` từ `~6.8 m` lên `16.5 m` khiến hộp Ortho `D` trong `fix_shadow_snap` phình lên `~35–42 m` (`~4 cm/texel`, thô gấp 4–5× gốc `0.8 cm`), trong khi depth bias của TOTK chỉ chỉnh cho `~0.8 cm` → sinh **sọc kẻ lưới / sọc chéo Shadow Acne** phủ kín nền đá vàng, tường và bậc thềm (đã xác nhận qua video máy thật). **KHÔNG bật mặc định `LARECOMP_SHADOW_C0_FAR`**.

### D. Ghi chú Packaging, Mod Việt Hóa & Git
- Toàn bộ hook trong `runtime/native.c` **chỉ patch trong RAM khi boot** sau khi kiểm tra đúng word tại `guards[]`/`fixes[]` của TOTK `1.4.3` (`build_id 277178b7dba1b6d4949a84778d4abc58b31b34f5`). Người dùng **không cần sửa file RomFS/ExeFS**, chỉ cần cài APK + có file game sạch.
- **Mod Việt hóa chuẩn 1.4.3 trên máy (`files/mods/VietHoa_TOTK_143/romfs/`):** Lấy `Mals/USen.Product.142.sarc.zs` (`dict_id=1`, `1,511` MSBT / `47,800` dòng trùng 100% với 1.4.3, `0` thiếu / `0` dư, `0` lỗi tag `0x000E`; đã tinh chỉnh `13` dòng UI/ngữ cảnh: khôi phục 3 nhãn `amiibo`, `Pro → Tối Giản (Pro)`, `Độ Nhạy Máy Quay → Độ Nhạy Camera`, `Kỹ Năng Cơ Giáp Mineru`, sửa đại từ Zelda đoạn mở đầu `Anh → Cậu`, thay slang `toang`/`xịn xò`, vá thiếu câu `khu rừng phía sau.` ở `Hateno_FreshMilk`) + `Font/Font.Nin_NX_NVN.bfarc.zs` (`dict_id=1`) từ gói 98Team 1.4.2, và **vá trực tiếp `System/Resource/ResourceSizeTable.Product.143.Nin_NX_NVN.rsizetable.zs`** gốc 1.4.3 (`379,283` CRC entries, cập nhật đúng 2 CRC `0x87d00073` `6,739,040→1,224,704` và `0xff9fac9b` `11,443,488→11,894,272`, `MD5 3aa39b1ce0033100f759415f6301062c`), không đè `.142.rsizetable.zs`.
  - **Phát hiện RE quan trọng về RSTB (`main+0x5f51e0`, `main+0x27cefac` `ZstdDecompressor::findDict`):** TOTK 1.4.3 giải nén `ResourceSizeTable.Product.143.Nin_NX_NVN.rsizetable.zs` **trước khi** nạp `Pack/ZsDic.pack.zs`, nên bản gốc nén **ZSTD thuần `dict_id=0` (`fhd=0xa0`, `single_seg=1`, không dict)**. Nếu nén nhầm RSTB bằng `zs.zsdic` (`dict_id=1`), `findDict(1)` đọc con trỏ `NULL` (`[x0+0x70]`, log `[android] the game's code read address 0x8/0x18: zero`) và **treo vòng lặp vô hạn (`103% CPU` trên `Thread-4`) ngay tại màn hình "Starting game"**. Đã nén lại đúng ZSTD thuần `dict_id=0` (`fhd=0xa0`).
- **Tuyệt đối không commit** file game (`main.bin`, `main.nso`, RomFS, keys, save) lên Git; chỉ commit mã nguồn C/Android của repo.

---

### E. Thử gộp upstream main `13fcc8e` (PR #100) — `v76` / `v76b` (A/B 2026-11-30, CHƯA nhận)
Ma trận `android/out/pr5test/matrix2.sh` (`v75v76_clean`, `v76b`+`v76b_b`): mỗi lượt 120 s, nguội `bat<36/skin<38`, video đầy đủ, 3 lần lặp đảo thứ tự, số đo từ `t>=40 s` (`[vk] t=`), không chạm máy. Cả hai bản kẹt trần `40.6 fps` (LTPO ÷3) nên so `p10 fps`, `max ms` và `cpu exec`.

| Cảnh | Bản | p10 fps | max ms TB / tệ nhất | gpu ms/2s | cpu exec ms/2s |
|---|---|---|---|---|---|
| op_test_save | v75 / v76 | 40.6 / 40.6 | 26.4/30 · 26.1/30 | 1107 / 1148 | 526 / 499 |
| distance | v75 / v76 / v76b | 40.6 / 40.4 / 40.6 | 28.1/94 · 29.4/71 · 27.0/51 | 1332 / 1343 / 1344 | 1070 / 1124 / 1030 |
| grass | v75 / v76 / v76b | **40.6** / 38.5 / 39.7 | **29.8/141** · 36.3/198 · 33.7/185 | 1326 / 1352 / 1352 | **1477** / 1616 / 1556 |

- `v76` = merge `origin/main` vào `totk-mali` (commit `98f56e4`). Chậm hơn ở grass (+9% CPU đều ở `draw/pre/sets`).
- `v76b` (`10febc0`): heap BDA bỏ qua `gmem_note_read/write/sbuf_reads` của host-import (#100) vì `mali_gpu_read_note*`/`mali_inv_queue` đã lo — mỗi draw bị ghi chú/flush 2 lần. Lấy lại ~60 ms/2s CPU, vẫn kém v75 ~4% ở grass.
- `LARECOMP_DEPTH_NONE=0` trên v76b: #100 bật depth STORE_NONE cho cả render pass cổ điển (v75: tắt) → +260 pass/2s ở grass. Tắt đi không giúp rõ (p10 40.4, max 33.9 ms).
- Kết luận: **giữ v75**. Việc tiếp: simpleperf v75 vs v76b ở grass để tìm phần CPU còn lại. Không lỗi crash trong 36 lượt.
- PR #117 (never-stock, gate 1 s + bump skipped draws): bản này **0 skipped draws** (đợi pipeline, ~1 ms/compile) nên chỉ phần gate có thể giúp; đã build `v75p` (nhánh `v75p`) chờ đo. PR #116 = `LARECOMP_BC_THREADS=0` trên máy này (4 lõi A720 `cpu_capacity` 494–509 < 512).

### F. Ma trận các PR upstream mở (từng PR trên upstream `main`, không phải v75) — 2026-11-30
`android/out/pr5test/prs_all` (+`prs_d` = lần lặp 2), grass, 120 s, 2 lần lặp, nguội trước mỗi lượt. Lib ở `android/out/prlibs/*.so`. Upstream `main` trên r49p1 **không có heap BDA/host-import** nên chỉ ~21–25 fps (v75: 40.6) → đây là trần chung, không phải do PR.

| Bản | fps r1 / r2 | p10 TB | max ms TB / tệ nhất |
|---|---|---|---|
| main | 21.5 / 25.2 | 21.7 | 77.8 / 150 |
| texc109 (`TEX_CACHE_MB=256`) | 26.5 / 25.7 | **25.5** | **52.1 / 78** |
| bc1 (BC1→ASTC nhanh) | 26.4 / 25.5 | **25.4** | **52.8 / 69** |
| cbuf105 | 26.0 / 26.4 | 25.1 | 55.3 / 124 |
| tegra107 | 26.8 / 24.0 | 24.9 | 66.3 / 129 |
| adpf104 | 25.9 / 25.2 | 23.1 | 58.4 / 120 |
| views (forget O(1)) | 25.5 / 25.2 | 22.0 | 58.9 / 145 |
| cstore106 (`VK_COLOR_STORE_NONE=1`) | 25.4 / 23.0 | 21.9 | 64.2 / 122 |
| native115 (`FAST_TLS+FAST_GATE`) | 24.3 / 22.5 | 21.6 | 69.1 / 119 |
| fp16_108 | 24.7 / 22.5 | 22.9 | 82.2 / 143 |
| detfrag110 (`VS_HAZARD_GPU_OWNED=1`) | 20.6 / 26.3 | 22.0 | 84.9 / 158 |

- Nhiễu giữa 2 lượt cùng bản tới ±3 fps (main 21.5↔25.2, detfrag 20.6↔26.3) → 2 lần lặp **chưa đủ** để kết luận PR nào nhanh hơn main. Ổn định nhất cả 2 lượt: `texc109`, `bc1` (worst ≤ 78 ms, p10 ≥ 24.8). Không crash ở 22 lượt.
- `cpu exec` ~1870–1900 ms/2s ở mọi bản → không PR nào đổi được nút cổ chai CPU của upstream; chênh lệch nằm ở GPU/upload.
- `bc1` (encoder word-at-a-time) và `texc109` (TexContentCache, `LARECOMP_TEX_CACHE_MB`) **đã có sẵn trong totk-mali/v75** (hai PR được tách ra từ bản này) → không cần port.

### G. `v76d` (0x40 linear RT dynamic tắt được) & `v75p` (PR #117) — A/B 2026-12-01
`android/out/pr5test/own_all` (r1 từ `own76d`, r2/r3 từ `own76d_b`), grass, 120 s, 3 lần lặp đảo thứ tự. Lần lặp 2 đầu tiên bị loại (`own76d_hot`): pin không xuống <36 °C trong 6 phút → app tự hạ trần 30 fps (`[framepace] thermal step 2`), bản chạy sau càng tệ. `matrix2.sh` nay có `COOL_N` (số lần ×10 s, mặc định 36); chạy lại với `COOL_N=150` → mọi lượt bắt đầu ở bat<36/skin<38, không lượt nào bị hạ trần.

| Bản | p10 fps | max ms TB / tệ nhất | gpu ms/2s | cpu exec ms/2s |
|---|---|---|---|---|
| v75 | 40.6 | 29.5 / 49 | 1336 | 1518 |
| v75p (#117: gate 1 s, bump skipped) | 40.6 | 28.8 / 53 | 1330 | 1503 |
| v76d (merge #100 + v76b, 0x40 linear RT dynamic) | 40.4 | 29.8 / **114** | 1359 | 1525 |
| v76d `LARECOMP_LINRT_DYNAMIC=0` | 40.4 | 29.2 / 66 | 1377 | 1496 |

- Cả 4 bản nằm trong nhiễu (±1 ms max TB, ±40 ms/2s CPU). Khoảng cách v76 kém v75 ở mục E (p10 38.5, cpu 1616) **đã hết** sau `v76b` + lần đo nguội kỹ hơn; một phần chênh lệch cũ ở mục E có thể do nhiệt.
- `LINRT_DYNAMIC=0` cắt gai 114 ms của v76d (1/3 lượt) nhưng không đổi trung bình.
- `v75p`: 0 skipped draws nên #117 không có tác dụng ở bản này; không lợi không hại.
- Kết luận: **giữ v75**. Không bản nào mượt hơn rõ; v76d_lin0 là ứng viên nếu cần tính năng của #100 (pre-rotation, dyn-res theo GPU time). 0 crash / 12 lượt.

### H. Hồ sơ GPU theo pass của v75 ở grass (`LARECOMP_GPUPROF_AT=2400,3000,3600`, 2026-12-01)
`android/out/pr5test/gprof/v75_grass_pass.log`. **Đừng dùng `LARECOMP_GPUPROF_DRAWS=1` cùng nhiều khung**: ~3.900 dòng/khung, logd bỏ phần lớn (chỉ còn ~300 dòng). Một hàng ngay trước `(submission start…)` gồm cả thời gian GPU rảnh chờ lần submit sau, ví dụ hàng 16x16 = 3,9 ms ở khung 1, không phải việc thật. Mỗi khung khoảng 22–23 ms GPU (first→last) ở 40,6 fps (24,6 ms).

| ms/khung | Pass |
|---|---|
| 3,9 | G-buffer 6 màu 1600x896 (fs `e6fb52b5…`, ~2.070 draw: cỏ) |
| ~2,4 | 4 pass bóng chỉ có depth (fs `809179c5…`, 110–508 draw) |
| 1,2 | 8 màu 800x448 (fs `41e26c95…`, 6 draw: full-screen nặng) |
| 1,0 | SGSR 2000x896 → 2760x1256 |
| 0,9 | 8 màu 1600x896 (fs `07bf083e…`, 143 draw) |
| 0,8 | 1 màu 1600x896 fmt 0x3f (fs `13fe41b7…`, 12 draw) |
| 0,75 / 0,48 | G-buffer phụ 6 màu (fs `588a7e48…` / `9162a920…`) |
| 0,5 | `dispatch 1x1x1 (local 1x1x1)` cs `24298bc00`: một luồng chạy nối tiếp sau pass 128x128 |

### I. ADPF: báo thời gian GPU (`LARECOMP_ADPF_GPU`) — A/B 2026-12-01
grass, 300 s/lượt, nguội trước mỗi lượt, 2 lần lặp đảo thứ tự. Thư mục: `android/out/pr5test/v75adpf`, và `adpf_all` cho PR #104 trên upstream.

| Bản | fps | p10 | max ms TB / tệ nhất | cpu exec | skin cuối |
|---|---|---|---|---|---|
| v75, GPU hint bật (mặc định Mali) | 40.6 | 40.5 | 30.3 / 52 | 1577 | 39.9 / 41.4 |
| v75, `LARECOMP_ADPF_GPU=0` | 40.5 | 40.5 | 30.4 / 144 | 1538 | 40.0 / 41.7 |
| upstream + #104, bật (chạy pin) | 27.3 | 24.9 | 91.5 / 182 | 1887 | 40.5 / 41.2 |
| upstream + #104, `=0` (chạy pin) | 32.2 | 30.7 | 38.8 / 163 | 1866 | 41.8 / 41.5 |

- Trên v75 GPU hint **trung tính**: fps, frame time và nhiệt đều như nhau. Giữ mặc định bật. v75 trừ cả thời gian chờ vsync lẫn thời gian chờ fence GPU (`cum_wait`) khỏi thời lượng CPU.
- #104 trên upstream không trừ thời gian chờ GPU, nên khi báo thêm thời gian GPU thì máy chậm khoảng 5 fps. Đã đề xuất tác giả đóng #104.
- Test `tools/test_tegra_copy` (PR #107) trên arm64 của máy: block→linear 3,30 → 2,65 ms, linear→block 3,87 → 3,89 ms.

### J. PR #116 (`LARECOMP_BC_THREADS=0`) và v77 (= v75 + camera cảm ứng của upstream 0.5.2) — A/B 2026-12-01
grass, 120 s, nguội trước mỗi lượt. Thư mục: `android/out/pr5test/v75bc` (3 lần lặp) và `v77ab` (2 lần lặp).

| Bản | fps | p10 | max ms TB / tệ nhất | cpu exec |
|---|---|---|---|---|
| v75 | 40.2 | 39.3 | 30.6 / 58 | 1537 |
| v75 `LARECOMP_BC_THREADS=0` (≈ #116) | 40.1 | 38.9 | 30.7 / 106 | 1524 |
| v75 (lượt A/B v77) | 40.2 | 38.9 | 30.5 / 94 | 1543 |
| v77 | 40.6 | 40.6 | 28.3 / 41 | 1491 |

- `BC_THREADS=0` không đổi gì, kể cả lúc load: **giữ mặc định**.
- v77 (nhánh `v77-touchcam`, cherry-pick 11e5108): `runtime/hle/cam_direct.c` gắn 72 hook, không trùng vị trí nào với hook của fork. Hiệu năng ngang v75 (lượt v75 thứ 2 bị nhiễu). Camera cảm ứng hoạt động: vuốt giả lập trên nửa phải màn hình thì log ra `[cam] finger … direct 1` và camera xoay. Cách vuốt kiểm tra: `input swipe 1700 350 2200 350 500` (tránh cần analog ảo). Tắt camera cảm ứng: Settings > Controls > "Direct camera", hoặc `LARECOMP_TOUCH_DIRECT=0`.
- Compute shader chạy 1 luồng 0,48 ms/khung (cs `24298bc00`, dump bằng `LARECOMP_SAVE_MSL=1,LARECOMP_AOT_COMPUTE=0`): một vòng lặp xóa `2·cb4[146][2]·cb4[146][3]` ô 16 byte tại `cb0[49]+0x1c0`, rồi ghi vài trường header. Có thể song song hóa (chạy nhiều luồng hơn, vòng lặp chia bước). Chưa làm.
- Quét nháy tự động trên 18 video v75/v75p/v76d (`flicker.py`: tìm khung khác cả hai khung kề trong khi hai khung kề giống nhau): chỉ bắt được cỏ đung đưa và mặt nước, chưa thấy lỗi render.

### K. v78: sửa nháy đảo trời ở xa (bộ đệm đỉnh dùng dữ liệu cũ), 2026-12-01
- **Hiện tượng:** người dùng chơi bằng v77. Sau cutscene đầu đảo trời, lúc chạy qua cầu đá (giây 52–56 trong `android/out/pr5test/userplay2_1319/mov/play_01.mp4`), một hòn đảo trời ở xa bị vẽ bẹp thành một vệt trong 4 khung rồi biến mất, dù camera đứng yên. Tìm ra bằng cách giải mã video trên GPU (`ffmpeg -hwaccel cuda`, xám, nửa độ phân giải) và dò điểm ảnh "khác cả hai khung kề trong khi hai khung kề giống nhau", đã che HUD.
- **Nguyên nhân:** hình học sai nhưng texture vẫn đúng, tức GPU đọc đỉnh cũ từ bộ đệm đỉnh của Mali (BDA heap, `exec.c` ~13155). Hai đường tắt có thể bỏ sót việc game ghi lại đỉnh của LOD đảo đang được stream:
  1. **Bỏ qua kiểm tra khi vùng đã "yên"** (`ve->calm >= 16 && same_frame`): vùng không đổi suốt 16 khung thì không hash lại trong cùng khung. Bỏ sót các lần ghi xảy ra giữa hai lần flush trong cùng một khung.
  2. **Tin pool CPU_CACHED** (`trust_cached`): pool CPU_CACHED được coi là không đổi nếu game chưa flush.

  Đây cũng chính là các lỗ mamcjr đã chỉ ra ở #114.
- **Sửa (commit `48f4151`, nhánh `v78-diag`):** cả hai đường tắt giờ tắt mặc định. Bật lại bằng `LARECOMP_MALI_VCACHE_CALM=1` và `LARECOMP_NVN_POOL_TRUST_CACHED=1`. Giữ nguyên tin pool NO_ACCESS (`LARECOMP_NVN_POOL_TRUST`, mặc định bật) và phía texture (`LARECOMP_TEX_NVN_POOL`). Log in ra `[vk] vertex cache: calm skip off, CPU_CACHED pool trust off`.
- **Kiểm chứng:** người dùng chơi lại bằng v78 (`android/out/libmain-v78.so`, MD5 `4c802b86fe14f7be9f6b88d17bfc82c4`) và báo **hết nháy**.
- **Phiên chơi của người dùng (88 s, `android/out/pr5test/userplay3_v78`):** fps trung bình 36.2, trung vị 38.5, p10 29.5. Phiên v77 (`userplay_1201_1313`) là 36.0 / 38.5 / 29.5, nên chưa thấy tốn thêm. Đây chưa phải A/B có kiểm soát: vẫn cần chạy grass v77 và v78 (`matrix2.sh`). Đã báo trên #114: https://github.com/mamcjr/TOTKDroid/pull/114#issuecomment-7304836820
- v78 còn kèm `LARECOMP_NEAR_LOG=1` (commit `5bb3fc5`), chỉ để chẩn đoán. Biến này ghi near plane và khoảng cách camera mỗi khi chúng đổi, dùng để điều tra hiện tượng camera rung hoặc cắt hình khi áp sát đá (giây ~164 của cùng video, chưa rõ nguyên nhân). Mặc định không chạy.
- Bản chơi của người dùng: v78, sau đó thay bằng v79 (xem mục L).

### L. v79: tắt hẳn pool trust (quyết định cho #114), A/B 2026-12-01
grass, 300 s/lượt, 2 lần lặp xen kẽ, cùng binary v78. Thư mục: `android/out/pr5test/v114ab` (`v114ab_chain.sh`).

| Biến thể | fps | p10 | max ms TB / tệ nhất | gpu | cpu exec | pin TB / skin TB (°C) |
|---|---|---|---|---|---|---|
| v78 (tin pool NO_ACCESS + texture) | 40.4 (40.2 / 40.5) | 39.5 | 31.6 / 103 | 1448 | 1710 | 33.5 / 36.0 |
| tắt hết (`LARECOMP_NVN_POOL_TRUST=0,LARECOMP_TEX_NVN_POOL=0`) | 40.0 (40.0 / 40.0) | 39.0 | 33.6 / 135 | 1488 | 1792 | 34.6 / 37.4 |

- Tắt hết thì mất khoảng 1% fps, CPU tăng khoảng 5%. Nhiệt độ cao hơn khoảng 1 °C, nhưng lượt v78 r1 khởi đầu nguội nhất nên không tách được khỏi thứ tự chạy. Ở mức khóa 40 fps cả CPU và GPU đều còn dư, nên phần CPU tiết kiệm được hầu như không thành fps (xem mục M).
- **Quyết định:** v79 tắt mặc định `LARECOMP_NVN_POOL_TRUST` và `LARECOMP_TEX_NVN_POOL` (trước đây bật). Hai biến này vẫn bật lại được. Đánh đổi khoảng 1% fps lấy độ đúng: không còn chỗ nào tin vùng nhớ chưa đổi. Log in ra `[vk] vertex cache: calm skip off, pool trust off, CPU_CACHED pool trust off`.
- Bản chơi của người dùng giờ là **v79**: `android/out/libmain-v79.so`, MD5 `be761b0ab27c7a47d585b05d8d21dd14`. Lượt smoke 120 s (`v79smoke`, chưa nguội hẳn) được 38.1 fps, không crash.
- **#114:** đóng PR kèm số đo. Ở mức khóa 40 fps nó chỉ đem lại khoảng 1% fps nên không đáng giữ, và upstream đang hash là cách đúng. (Comment đính chính trên #114 nói luồng render nghẽn trước; số đó bị VK_PROF thổi phồng, xem mục M.)

### M. Điểm nghẽn thực sự ở grass (đính chính 2 lần, 2026-12-01)
**`LARECOMP_VK_PROF` làm số CPU của luồng render bị thổi phồng.** Nó gọi `SDL_GetTicksNS`/`plat_now_ns` quanh từng lệnh vẽ, và simpleperf cho thấy 21–24% thời gian luồng render nằm trong `__kernel_clock_gettime`. Vì vậy `cpu exec` trong log `[vk] t=` chỉ dùng để so tương đối, không phải thời gian thật. Lưu ý thêm: `LARECOMP_VK_PROF=0` vẫn tính là bật, vì code chỉ kiểm tra `getenv != NULL`.

Đo thật bằng simpleperf khi không bật VK_PROF (`android/out/pr5test/perf2.sh`, 30 s ở grass, phân tích trên máy tính với lib còn symbol; thư mục `perf79/`):

| Luồng | v79 (ms/khung ở 40,6 fps) | Mức bận |
|---|---|---|
| render (Thread-5) | **14,8** | 60% |
| luồng khách bận nhất (Thread-3) | ~6 | 24% |
| GPU (timestamp, không bị VK_PROF ảnh hưởng) | **18,0** | 73% |

- **Kết luận cuối:** GPU gần trần nhất. Ở mức khóa 40 fps cả hai đều còn dư. Kết luận trước đó (mục M bản cũ: luồng render 20,2 ms nghẽn trước) là sai, do số bị VK_PROF thổi phồng.
- **Điểm nóng của luồng render (v79):** `guest_copy_invalidate` 10% (quét tuyến tính tới 8192 bản copy UBO đang hoạt động, cho mỗi storage buffer, ở mỗi lệnh vẽ có ghi), `vc_hash_page_crc32` 9% (đã dùng CRC phần cứng, nghẽn ở đọc bộ nhớ), `draw_` 7%, `stage_set` 5%, `guest_copy` 5%, driver Mali `stdlibp_neon_f32x16_to_f16x16` 5% (không truy được nơi gọi vì driver không có frame pointer), `memmove` 4%, `vcache_lookup` 4%.
- **Cách đo:** `run-as simpleperf` hỏng trên máy này vì không đặt được `debug.perf_event_max_sample_rate`. Phải chạy `simpleperf record --app` qua adb shell, kéo file `.data` về, rồi phân tích với `--symfs` trỏ tới lib còn symbol.
- **Bộ đếm pool trust ở v78:** phía vertex, tin pool NO_ACCESS không bỏ qua trang nào (`vc_skip_noaccess=0`). Phía texture, tin pool CPU_CACHED bỏ qua khoảng 21.000 lần kiểm tra mỗi giây.

### N. v80: bộ lọc trước vòng quét của `guest_copy_invalidate`, A/B 2026-12-01
Thêm một bitmap 4096 bit, mỗi bit ứng với một khối 64 KB (băm theo địa chỉ), đánh dấu các khối mà bản copy UBO đang hoạt động chạm tới. Khi vùng cần vô hiệu hóa không chạm bit nào thì bỏ qua cả vòng quét. Bộ lọc chỉ có thể báo nhầm là "có" (lúc đó vẫn quét như cũ), không bao giờ bỏ sót. Bitmap được xóa cùng lúc với `gcopy_nactive`. Tắt bằng `LARECOMP_GCOPY_FILTER=0`.
- **simpleperf (không bật VK_PROF):** luồng render giảm từ 18.069 xuống 15.084 mẫu/30 s (khoảng −16%, tức 14,8 → 12,4 ms/khung). Riêng `guest_copy_invalidate` giảm từ 1.838 xuống 553 mẫu.
- **A/B grass, 2 × 300 s** (`v80ab`):

| Bản | fps | p10 | gpu | cpu exec (VK_PROF) |
|---|---|---|---|---|
| v79 | 39,5 (38,6 / 40,4) | 38,2 | 1463 | 1791 |
| v80 | 40,2 (40,2 / 40,3) | 39,2 | 1441 | 1690 (−5,6%) |

  Lượt v79 r1 bị nhiễu nhiệt.
- **Quét nháy** (`flicker.py`): v79 bắt được 125 và 252 chỗ, v80 được 207 và 251. Cùng một khoảng, đều là cỏ đung đưa, không có lỗi mới. Không crash.
- Fps ở mức khóa 40 gần như không đổi (máy bị GPU giới hạn). Lợi ích là CPU làm ít hơn, nên mát hơn và ít khung giật hơn.
- **Bản chơi của người dùng giờ là v80:** `android/out/libmain-v80.so`, MD5 `7413d0af58f51bdca501b1a645a80a18`.

### O. Thử thêm phía CPU sau v80 (2026-12-01): KHÔNG có lợi, đã bỏ
- **Mảng thẻ (tag) cho `vcache_lookup` và `guest_copy` (v81, không commit):** mỗi slot có thêm một thẻ 32 bit, dò thẻ trước rồi mới đọc mục đầy đủ. simpleperf: luồng render 26,92% → 26,83% tổng mẫu, `vcache_lookup` 4,67% → 4,79%, `guest_copy` 6,35% → 5,50%. Coi như không đổi. Chi phí nằm ở việc đọc từ RAM chính mục trúng (cache miss), không phải ở số lần dò. **Không thử lại.**
- **`stdlibp_neon_f32x16_to_f16x16` (5% luồng render) không phải phép đổi f32→f16 thật.** Driver Mali đã bị strip, nên simpleperf gán mọi mẫu trong driver cho symbol export gần nhất. Call graph dwarf cho thấy đó là toàn bộ thời gian driver xử lý `vkCmdDraw*`/bind (`draw_`) và `vkCmdBeginRendering` (`begin_pass`/`clear`). Không có gì riêng để sửa.
- **`vc_hash_page_crc32` (khoảng 10%):** đã dùng CRC32C phần cứng 4 làn, nghẽn ở đọc bộ nhớ heap của game. Muốn giảm thì phải hash ít trang hơn, tức là quay lại các đường tắt "tin vùng nhớ" đã bỏ ở v78/v79 vì gây nháy. **Không làm.**
- **`stage_set` (khoảng 6%):** nóng nhất ở dòng dò cache descriptor set (`cache[2048][4]`), cũng là cache miss. Bảng đã gọn sẵn (4 way × 32 B).
- **Kết luận:** phía CPU, phần dễ đã lấy xong ở v80. Phần còn lại là độ trễ bộ nhớ, sửa được thì cũng chỉ vài phần trăm của một luồng đang bận khoảng 50%.

### P. Rà phía GPU ở v80 (2026-12-01): các mẹo không giảm chất lượng đã có sẵn
- **Hồ sơ GPU theo pass** (`LARECOMP_GPUPROF_AT=3000`, grass, thư mục `gpu80b/`):
  - G-buffer cỏ (fs `e6fb52b5…`, khoảng 2.030 draw): 2,4 ms.
  - Pass bóng chỉ có depth (fs `809179c5…`, 541 draw): 1,75 ms, cộng 3 pass bóng nhỏ khoảng 1,1 ms.
  - Pass 1 màu fmt 0xa (fs `0c672b44…`): 1,0 ms.
  - Pass 8 màu 800x448 (fs `41e26c95…`): 0,78 ms. Pass 8 màu 1600x896: 0,64 ms.
  - SGSR: 0,6 ms. Compute 1x1x1 (local 8x8) cs `2429c4800`: 0,58 ms. Compute 1 luồng cs `24298bc00`: 0,27 ms.
  - Các hàng ngay trước `(submission start…)` (6,3 / 6,6 / 1,0 ms) gồm cả thời gian GPU rảnh, không phải việc thật.
- **AFBC:** `LARECOMP_LOG_AFBC=1` cho thấy 120/120 render target có `compFlags 0` (nén mặc định, không mất dữ liệu). Không còn target nào thiếu AFBC.
- **Bỏ fragment shader ở pass chỉ có depth** (`fs_elide`, `LARECOMP_FS_ELIDE`) đã bật mặc định trên Mali. Các FS của pass depth trong dump đều rỗng (`do { break; }`), nên pass bóng đã chạy không có FS.
- **Tối ưu load/store của tile** (`[mali-tile] load_dont_care` / `store_none`) đã bật sẵn.
- **Ghép hash fs của gpuprof với tên file dump** (`LARECOMP_SAVE_MSL=1`, tên file theo địa chỉ) bằng FNV của `vk_shader_source_hash` không khớp, kể cả với bản dump mới. Có thể GLSL còn được biến đổi trước khi biên dịch. Muốn ghép thì thêm log địa chỉ ↔ `fs_spv_hash` vào gpuprof.
- **Còn lại, không giảm chất lượng:** song song hóa 2 compute shader chạy 1 workgroup (khoảng 0,3 + 0,6 ms, tức 2–4% GPU). Cần viết lại shader của game theo địa chỉ, rủi ro vừa phải. Mọi hướng khác (độ phân giải, độ phân giải bóng, VRS, FP16) đều giảm chất lượng, đã bị người dùng cấm.

### Q. Khóa 30 fps theo yêu cầu người dùng (2026-12-01)
- **Cách làm:** đổi `frame_rate = 45` thành `30` trong `totkrecompandroid.ini` (mode 1). Bản sao lưu ở `totkrecompandroid.ini.bak_before30`. Người dùng chủ động yêu cầu để chơi ổn định.
- **Chia đều theo màn hình:** khung được xếp trên lưới các lần quét nguyên của màn hình (`device.c`, VK_GOOGLE_display_timing):
  - 121,7 Hz: 4 × 8,22 ms = 32,88 ms (30,43 fps).
  - 60 Hz (Tiết kiệm pin): 2 × 16,4 ms.
  - Ở mode 1 app không xin tần số quét cố định (`want = 0`), ColorOS tự chọn.
- **Đo trên grass, 240 s** (`lock30/`, `LARECOMP_FORCE_FPS_MODE=1`, v80):
  - 105 cửa sổ đo, đều 30,4 fps.
  - Khung dài nhất mỗi cửa sổ: 34 ms (55 cửa sổ), 35 ms (21), 36–40 ms (9). Có vài gai 49–70 ms, worst 120 ms.
  - 0 khung trễ nhịp.
  - GPU 1280 ms/2 s (khoảng 21 ms/khung trên 32,9 ms), CPU exec 906 (so với khoảng 1700 ở mức 40 fps).
  - Pin 30,7 → 33,1 °C sau 4 phút.

### R. v81: phiên chơi có quay video + log chi tiết (2026-12-01)
Người dùng chơi 8 phút (video `android/out/pr5test/userrec1/all.mp4`, log `LARECOMP_LOG_HUDSHIFT=1`), chỉ ra từng giây lỗi.
- **HUD 20:9 tách rời (Quick Switch, banner "Nhiệm Vụ Chính", khung đầu tiên của túi đồ) — ĐÃ SỬA.** `widescreen_hud_shift_143` (upstream `1a89026`) đẩy mọi mảnh có tâm `|x| ≥ 200` ra mép thêm `960·(g−1) = 226`. Log cho thấy: ô trái của Quick Switch `168x72` ở `x=-340` trượt vào → bị đẩy rồi nhảy về khi qua mốc 200; thanh header banner `600x60` ở `x=-320` (rect `-620..-20`); lưới ô `148x148` ở `x=-420/-280`; khung túi đồ `786x872`/`800x768` ở frame đầu. Sửa (`exec.c hud_dx_143`): chỉ mảnh có **mép trong** `≥ 400` (`LARECOMP_TOTK_HUD_INNER`, `0` = như cũ) mới bắt đầu một hàng bị đẩy; hàng tim vẫn theo mảnh đầu; chữ có gốc nằm trong một mảnh vừa vẽ thì đi theo mảnh đó (`hud_text_dx_143`). Log chẩn đoán: `LARECOMP_LOG_HUDSHIFT=1`.
- **Ánh sáng vào game tối/xanh ngọc vài giây (và lúc vào/ra hang) — ĐÃ SỬA.** Do `fix_cubemap_throttle` (1/12) + `fix_atmo_throttle` (1/6): warmup 180 lần gọi đã hết từ màn tiêu đề, nên IBL hội tụ chậm 12×. Save `roa_scene`, độ sáng trung bình theo giây sau khi chạy: mặc định `69 68 62 71 73` (tụt ở ~30 s), `LARECOMP_CUBEMAP_DIV=1,LARECOMP_ATMO_DIV=1`: `69 70 73 72 72`; người dùng xem trực tiếp xác nhận bản 2 hết lỗi. **v81: cả hai mặc định 1 (tắt)**; vẫn bật lại được bằng env. 30.4 fps giữ nguyên ở `roa_scene`.
- **Bóng mất gần camera / sọc bóng — `fix_shadow_snap` thành opt-in.** Ảnh `grass` 55 s: `LARECOMP_SHADOW_STABLE=1` (mặc định cũ) làm mất bóng cột đổ lên bậc thang, `=0` (cascade gốc của game) có bóng. Video người dùng (`287 s`, `329 s`) có sọc chéo dày trên nền đá/cỏ sau cutscene — khớp với hộp `D` bị khóa to (hysteresis chỉ co khi `< 0.72×` trong 45 khung). **v81: `LARECOMP_SHADOW_STABLE` mặc định 0.** Chưa có cảnh test tự động tái hiện sọc → chờ người dùng xác nhận.
- **Chưa giải quyết: mất cả cụm draw trong 1 khung** (mặt nước biến mất lộ đáy hồ ở 392.3/393.0 s, mảng mây/đảo ở 67.3 s). Không trùng sự kiện nào trong log (compile, hitch, DRS). Test tự động: replay `roa_dive_trace.txt` bị lệch (Link đi vào tường); kịch bản xoay camera trên `grass` (`android/out/pr5test/motion.sh` + `bigflk2.py`) toàn báo nhầm do lá cây, và biến thể tắt `BARRIER_FRAG/DETACH/GCOPY_FILTER` tụt ~10 fps nên không so được. Đã soát lại bộ lọc v80: `set_memo_invalidate_range` vẫn chạy trước khi thoát sớm, mọi slot đều qua `gcopy_record_slot` → tương đương logic. Hướng tiếp theo: người dùng chơi cùng đoạn với từng công tắc, đếm số lần mất mặt nước.
- **Loại trừ có người chơi (2026-12-01 tối, save `roa_scene` = Phòng Thức Tỉnh → nhảy dù qua mây xuống hồ, `android/out/pr5test/wt1..wt7`).** Lỗi xác định trên video: trong **1 khung** một mảng mây bị khoét lộ biển mây, đá/đảo hiện-mất, có khung sai hẳn (nền xanh lá, trời nâu); chỉ khi rơi nhanh, nặng hơn khi fps thấp → nghi một phần cảnh dùng dữ liệu camera của khung khác. Người dùng báo **vẫn nháy** với từng biến thể: `LARECOMP_BARRIER_FRAG=0`; `LARECOMP_VK_DISPATCH_CHAIN=0`; **bản upstream `prlibs/main.so` (30/11) — nháy nặng hơn**; `TEX_CACHE_MB=0,TEX_LIVE_CLONE=0,GC_DEDUP=0,GCOPY_FILTER=0`; `LARECOMP_SYNC_LAG=0` (log xác nhận không bật, ~20 fps); `LARECOMP_MALI_BDA_HEAP=0` (log không có BDA heap); `LARECOMP_VK_ASYNC=0` (~16 fps). DRS: 2 lượt có 0 lần đổi mà vẫn nháy. `SAMPLES_PASSED` luôn trả "thấy" → không phải occlusion. ⇒ Không phải các tối ưu Mali, không phải bộ đệm nội dung, không phải độ trễ CPU↔GPU. Thêm: **bản phát hành upstream 0.5.2** (libmain từ APK, MD5 `5dcdd67d`, có đủ sửa Mali của 0.5.1) — người dùng: "nháy nhiều, tệ hơn nhiều"; log 90,731 draw bị bỏ vì pipeline đang dựng (`pipewait: 108 built in time, 404 skipped past the budget`), bản fork 0 draw bị bỏ. ⇒ gộp upstream (35 commit, 34 xung đột) KHÔNG sửa được lỗi này; đã hủy merge, giữ v81. Hướng tiếp: bắt nguyên khung lỗi (dump lệnh/hằng số camera của khung đó) hoặc soi phía game (luồng chuẩn bị cảnh, đồng hồ giả lập).
- `v81` = v80 + 3 sửa trên, `android/out/libmain-v81.so` MD5 `9d956ae8d5e4d29590cedd6505203b3c`, đã cài hotlib.
- **Bắt nguyên khung lỗi (2026-12-02, `android/out/pr5test/fs1`).** Hai công cụ chẩn đoán mới:
  - `LARECOMP_LOG_FRAMEDRAWS=1` (`exec.c fd_note/fd_flush`) ghi mỗi khung 1 dòng `[fd] f=<khung> sub iss v cs | WxH/fmt:draws/issued/verts`, chia theo render target.
  - `LARECOMP_FRAME_STAMP=1` (`device.c`, trước `vk_frame_end`) vẽ số khung thành một hàng 18 ô 32 px ở góc trên trái cửa sổ: trắng, 16 bit (LSB trước), đen.
  - Giải mã từ video bằng `crop=270:10:0:1094`, hệ số scale `1256/2760`. Đã khớp được 4828/4938 khung video với log; khung liền nhau và không mất khung nào.
  - Cần `adb logcat -G 64M` và bắt log về host trước khi mở game, nếu không bộ đệm sẽ tràn.
- **Kết quả:** bắt được 2 khung mây lỗi (f=4251 và f=4272): mảng mây ở mép trái bị cắt thành dải có cạnh ngang thẳng trong 1 khung. Ở cả hai khung, **mọi pass có số draw/đỉnh giống hệt khung bên cạnh** (cảnh chính 1600x896 có 4314 draw so với 4343 và 4087). ⇒ Game không bỏ bớt draw. Cùng các draw đó lại cho ra kết quả sai, nghi texture hoặc buffer bị đọc khi đang ghi dở.
- **Lưu ý cho máy dò:** các vệt sáng dọc hoặc chéo trong 1 khung trên mặt nước là hạt mưa thật (`bigflk2` báo nhầm).
- **`LARECOMP_SYNC_SUBMIT=1` (CPU chờ GPU sau mỗi command list, `android/out/pr5test/ss1`): VẪN NHÁY.** fps 25–26.
  - Người dùng: nháy mạnh lúc vừa nhảy khỏi đảo, lúc rơi ít hơn; đa số là vật ở xa bị sai thứ tự trước/sau ("z-index").
  - Video f=2602: một mảng vách đá tối đè lên mây ở góc dưới phải trong 1 khung. Đó là khung chuyển cảnh: pass 800x448 đổi từ màu `3f` sang chỉ depth `d32` trong 3 khung, pass mây 1600x896/3f tăng từ 220 lên 1172 draw, shadow 896x896 giảm từ 600k xuống 400k đỉnh.
  - ⇒ Loại trừ race CPU↔GPU (CPU ghi đè dữ liệu khi GPU đang đọc). Nghi phía GPU: depth hoặc thứ tự vẽ của LOD xa, hoặc pass depth-only 800x448 được dùng khi chuyển cảnh.
  - ~~Depth D24S8 là định dạng gốc trên Mali~~ **Sai, đính chính 2026-12-02:** depth của các pass chính 1600x896 là guest `0x34` (DEPTH32F) → `VK_FORMAT_D32_SFLOAT` (`textures.c` case `0x34`; `android/out/depth_probe.log`: 14/14 draw 1600x896 có `d0x34`), khớp mục 13 ở trên. D24S8 (`0x35`, `LARECOMP_VK_D24`) không dính tới depth chính.
- **Dump từng pass quanh cú nhảy (`LARECOMP_PASSDUMP_WH=800x448:1600x896`, `LARECOMP_PASSDUMP_N`, trigger `<LARECOMP_DEBUG_DIR>/pdump_now`; `android/out/pr5test/pd3`).**
  - Khoảng 21 pass mỗi khung, ~5 s mỗi khung (0,2 fps). Phải giữ nút thì game mới nhận input.
  - Bắt được khung lỗi **f=2730**: một **khối đa giác lớn, phẳng màu** (trông như mesh LOD núi hoặc đảo ở xa) chiếm nửa dưới màn hình, lòi qua mây, kèm một dải tối ngang ở đáy.
  - Khối này đã có từ **pass 006 (1000x448 thật, tức RT 800x448/3f nửa độ phân giải)**, và có cả ở pass cảnh chính 020 lẫn ảnh cuối 026.
  - Số draw của pass 800x448/3f gần như không đổi (194 so với 195). Nhưng shadow/depth 896x896 tăng từ 386k lên 430k đỉnh **đúng ở khung 2730** và giữ nguyên sau đó ⇒ **có mesh mới vừa được stream vào, và lần vẽ đầu tiên của nó sai**.
  - Cùng loại lỗi với ghi chú v78 trong `vcache_lookup`: "đảo xa bị dẹt thành vệt 4 khung" do vertex cache dùng bản cũ của buffer mà game ghi lại (LOD stream vào bộ nhớ pool tái sử dụng).
  - Upstream cũng có vertex cache này nên cũng nháy.
  - **`LARECOMP_VK_VCACHE=0` (`pr5test/vc1`): VẪN NHÁY** (người dùng xác nhận). fps vẫn 30,5; log không còn dòng `vertex cache:` nên cache đúng là đã tắt. ⇒ Không phải vertex cache.
  - Các nghi phạm còn lại: hằng số biến đổi (cbuf/UBO, ma trận) của mesh mới trong khung đầu tiên, hoặc dữ liệu do compute/GPU ghi (instance, indirect) mà draw đọc. Hai đường UBO direct/BDA đã bị loại bởi test `MALI_BDA_HEAP=0`.
  - Hướng tiếp: ghi tóm tắt từng draw của pass 800x448 mỗi khung (địa chỉ VS, instance, hash nội dung cbuf), rồi so khung lỗi (tìm từ video qua stamp) với khung kề.
- **Chữ ký từng draw (`LARECOMP_DRAWSIG_WH=800x448` + `LARECOMP_DEBUG_DIR` → `drawsig.txt`; `pr5test/ds1`).** Ghi được 232k draw, game vẫn 30 fps.
  - Người dùng thấy "đảo xa nháy nháy lúc nhảy xuống". Máy dò video không bắt được (vùng đổi nhỏ, khoảng 1,2k px).
  - Ở f=2593–2603, game tự đổi số draw của cặp shader `vs=…24251fc00` / `…242a66000` (cùng 1 draw `…242542e00`) theo nhịp **11 → 8 → 11 → 11 → 8 → 11 → 11 → 8 → 10 → 8 → 10 → 8**, rồi ổn định ở 8.
  - ⇒ Có một loại nháy **do chính game quyết định không vẽ** 3 vật trong từng khung lẻ. Đây không phải lỗi "cùng draw mà kết quả sai".
  - Nghi: phản hồi hiển thị từ GPU mà game đọc lại (query hoặc buffer kết quả culling do compute ghi) bị trễ hoặc cũ trong emulator, nên quyết định LOD/culling lật qua lật lại; fps càng thấp thì càng nặng. `SAMPLES_PASSED` trả "thấy" nên nếu có thì là đường khác.
  - **`LARECOMP_DRAWSIG_VS` (`pr5test/ds2`)**:
    - Địa chỉ shader giữ nguyên giữa các lần chạy. Có 16 khung mà số draw của chúng tụt trong 1 khung.
    - `c3` (64 B) là view-projection dùng chung. `c4` (256 B) là dữ liệu riêng từng vật: `xyz` + bán kính.
    - Vật bị mất trong khung lẻ: nhóm 3 vật ở khoảng (260, 1473, 1598), bán kính ~1,6 và **tăng đều mỗi khung** (1,604 → 1,617 → … → 1,69). Đó là hiệu ứng nhỏ đang lớn dần (particle/khói/mây con), vẽ vào pass trong suốt nửa độ phân giải. **Không phải đảo.**
    - Các vật còn lại trong cùng danh sách ở (775, 1686, 1264) bán kính 9,4 và (243, 1471, 1567) bán kính 1,9.
    - ⇒ Nhiều khả năng đây là LOD/culling particle của chính game, chưa chắc là thứ người dùng thấy.
  - Hướng tiếp: `LARECOMP_SKIP_VS=24251fc00:242a66000` (bỏ hẳn 2 shader này). Nếu đảo xa vẫn nháy thì loại 2 không phải nguồn.
  - **Kết quả `SKIP_VS` (`pr5test/skip1`, người dùng xem bằng mắt):** vẫn nháy nhẹ, khó nhận ra; chủ yếu là **thứ tự độ sâu (z) của vật ở xa chớp chớp**. ⇒ 3 particle kia không phải nguồn.
  - Manh mối mới trong log cùng lượt: `fix_near_plane` (`runtime/native.c`) trả near **khác nhau cho 2 lần gọi trong cùng khung**: `0.90 m` (cam_dist 10,0) rồi `0.25 m` (cam_dist 5,3) cách nhau ~2 ms, lặp mỗi khung. Nếu 2 camera này là các pass có độ sâu được so với nhau (vd. pass nửa độ phân giải 800x448 và depth chính), near lệch nhau sẽ làm phép thử độ sâu sai ở xa. Lúc nhảy, cam_dist cũng đi qua dải 5–7,5 m nên near trượt liên tục.
  - A/B tiếp: `LARECOMP_NEAR_MIN=0` (tắt hẳn fix, near Switch 0,10 m) + `LARECOMP_NEAR_LOG=1`.
  - **Kết quả `NEAR_MIN=0` (`pr5test/near0`):** nháy **nhiều hơn** (người dùng xem bằng mắt). ⇒ Lệch near giữa 2 camera không phải nguyên nhân. Nháy là **thiếu độ chính xác độ sâu ở xa** (z-fighting lung linh khi camera di chuyển), và near càng lớn càng đỡ.
  - `NEAR_LOG` cho thấy có 2 camera thế giới chạy song song: `…4e74f8` và `…4daa50`, cùng vị trí nhưng khác điểm nhìn. Lúc rơi, camera `…4e74f8` có cam_dist chỉ **4–5 m**, dưới `NEAR_SKY_LO=5`, nên v81 chỉ cho nó near 0,22–0,25 m; camera kia có cam_dist 12 m nên được 0,90 m. ⇒ Tầng "sky" của `fix_near_plane` gần như không chạm tới camera chính khi rơi tự do.
  - A/B tiếp: near lớn đồng đều lúc rơi (`LARECOMP_NEAR_SKY=1.5,LARECOMP_NEAR_SKY_LO=3.5,LARECOMP_NEAR_SKY_HI=4.0`). Chỉ để thử, vì đi bộ cũng sẽ bị near 1,5 m. Nếu đỡ hẳn thì làm điều kiện riêng cho lúc rơi (trạng thái rơi/độ cao) thay vì dựa vào cam_dist.
  - **Kết quả lượt `pr5test/nsky15`: thử hỏng.** Người dùng vẫn thấy nháy nhiều, nhưng `NEAR_LOG` cho thấy **cảnh rơi từ Room of Awakening bị tính là cutscene (`cut 1`)**. Nhánh cutscene của `fix_near_plane` chỉ đẩy near khi cam_dist ≥ 5,5 m (cứng trong code), còn camera rơi chỉ cách 4–5 m. ⇒ Suốt cảnh rơi, near vẫn là **0,10 m** (mặc định Switch), ở cả v81 lẫn lượt này. Phần chống z-fighting cho lúc nhảy chưa từng có tác dụng ở cảnh này.
  - Sửa: thêm `LARECOMP_NEAR_CUT_LO/HI` (mặc định 5,5/8,5, giữ nguyên hành vi cũ) cho dốc cam_dist trong cutscene. Bản build: `android/out/libmain-v81nc.so`, MD5 `919aae284ae8ce382b0293e13b48e215`.
  - Lượt thử tiếp: `LARECOMP_NEAR_SKY=1.5,LARECOMP_NEAR_CUT_LO=3.5,LARECOMP_NEAR_CUT_HI=4.0`.
  - **Đính chính:** tính lại near của camera thật sự dùng để vẽ, từ ma trận view-projection `c3` trong `ds2/drawsig.txt` (hàng z và hàng w: `a = z0/w0`, `b = z3 − a·w3`, near ≈ −b/2; f ≈ 26 000 m khớp).
    - Đi bộ trước khi nhảy (khung 2300–3400): near 0,87–0,90.
    - Từ lúc nhảy (khung ~3450 trở đi): near **0,10**.
    - ⇒ Camera vẽ cảnh rơi là camera cách Link 4–5 m. Camera 12 m được 0,90 m chỉ là camera phụ.
    - ⇒ Trong cảnh rơi, `skip1`, `near0` và `nsky15` đều vẽ với **cùng near 0,10**. Câu "`NEAR_MIN=0` nháy nhiều hơn" chỉ là khác biệt do 3 particle được vẽ lại hoặc do cảm nhận, **không chứng minh** được nguyên nhân là độ chính xác độ sâu. Lượt `NEAR_CUT` sẽ là phép thử thật đầu tiên.
  - **Lý thuyết độ chính xác:** depth chính là D32F (`0x34`) cả trên Switch lẫn Mali (câu cũ ghi D24S8 là sai). Giới hạn thật nằm ở z clip-space mà VS của game tính bằng fp32: z ≈ w − 2n, nên sai số ~ulp(w)/w ≈ 2⁻²³, như nhau trên cả hai máy. Phép `(z+w)/2` của mình chỉ thêm ≤ 1 ulp. ⇒ Theo lý thuyết, độ chính xác ngang Switch. `LARECOMP_VK_D24=0` không đụng tới depth chính.
  - **Đổi quy ước độ sâu sang chuẩn Mali** (người dùng hỏi): game dùng độ sâu kiểu GL [-1,1]. Mali-G925 r49p1 không có `VK_EXT_depth_clip_control`, nên đổi trong shader `z' = (z+w)/2` đã là cách chuẩn duy nhất. Sai số làm tròn của bước này cỡ 1 ulp fp32, không phải nguồn chính. Muốn tăng độ chính xác thật thì phải dùng reversed-Z + D32F: viết lại phép chiếu của game, đảo mọi phép so độ sâu và giá trị clear, đảo cả mọi shader đọc depth (SSAO, sương mù, …). Việc rất lớn và rủi ro, để sau nếu near không đủ.

- **Tách 2 lỗi (theo yêu cầu người dùng 2026-12-02).** Lỗi A: hỏng hình trong 1 khung (mất nước, mây cắt ngang, khối đa giác pd3 f=2730, khung sai màu wt4). Lỗi B: z-fighting đảo xa. Không gộp chung nữa.
- **Bước 1: đọc lại pd3 f=2730, không mở game.** Công cụ: `scratchpad/depth2730*.png`, `color2730.png`.
  - **Giới hạn dữ liệu:** PNG depth của PASSDUMP chỉ có 8 bit (kênh R). Toàn bộ cảnh xa đều ra 255, mỗi ảnh chỉ có 1–6 mức. Không thể thấy một vật ở xa có nằm trong depth hay không.
  - **Khối đa giác:**
    - Không có trong color của pass 000–005: chỉ có vùng Link thay đổi, pass 004 thay đổi toàn màn hình nhưng không có hình khối.
    - Xuất hiện lần đầu ở **color pass 006** (1000x448, chỉ kênh R, trông như depth tuyến tính nửa độ phân giải; giá trị trong vùng khối tụt từ ~33 xuống ~17, tức "gần hơn"). Sau đó mang sang pass 015, 020 và 026.
    - Depth pass 006 (8 bit): **không thấy** khối. Nhưng với 8 bit thì không phân biệt được, nên **chưa kết luận được** khối có nằm trong depth hay chỉ ở color.
  - **Dải tối ngang ở đáy màn hình (khung 2730):**
    - **Có trong depth.** Không có ở depth pass 002/003 (pass 004 không có depth). Xuất hiện từ **depth pass 005** và mọi depth attachment sau đó: 006, 007, 012, 015, 017, 019, 021, 022, 026. Chiếm 63% của 7% đáy ảnh, giá trị 254 (gần camera hơn cảnh).
    - Khung 2728/2729: 0%.
    - ⇒ Một mesh thật được raster vào depth chính trong pass 005, dạng tam giác kéo dài bẹt phủ ngang màn hình. Hợp với giả thuyết vertex/ma trận rác ở khung đầu của mesh mới tải.
  - **Định dạng depth chính:** D32F (xem đính chính ở trên).
  - Cần thêm (lần sau mở game): dump depth dạng float thô (32 bit) cho PASSDUMP thì mới trả lời được câu hỏi khối đa giác có trong depth không.

- **Bước 2: lượt "safe nuke" (`pr5test/nuke1`, build v81nc, cờ đầy đủ trong `nuke1/env.txt`).**
  - Cờ: `NO_DYNAMIC_RENDERING=0`, `VK_STORE_NONE=0`, `VK_LOAD_DONT_CARE=0`, `VK_DISCARD_DONT_CARE=0`, `VK_FB_FETCH=0`, `VK_SELECTIVE_ROAA=0`, **`VK_RASTER_ORDER=0`**, `DET_WITH_FBFETCH=0`, `FEEDBACK_COPY=1`, `UBO_RING_DIRECT=0`, `VK_GCOPY_LIST=0`, `FP16_ALU=0`, `VK_D24=0`, `TEX_DYN_EVERY=1` (tắt texcalm), `SET_MEMO=0`, `VK_DYN_VTX=0`, `PIPE_WAIT_MS=100000`, `FRAME_STAMP=1`.
  - **Lưu ý:** `VK_SELECTIVE_ROAA=0` **không** tắt ROAA, mà bật ROAA cho mọi pipeline có color (`exec.c:6047`). Cờ tắt hẳn là `LARECOMP_VK_RASTER_ORDER=0`; log xác nhận `raster-order … (use 0)`.
  - Log: **0 skipped** suốt lượt chạy, 30,5 fps lúc đứng yên.
  - **Kết quả: Lỗi A VẪN CÒN.**
    - Video khung 3674 (stamp **f=3264**), ~2,5 s sau khi nhảy: một mặt phẳng xanh lá khổng lồ đè lên mây ở góc trái dưới trong đúng 1 khung. Cùng kiểu với khối đa giác pd3 f=2730.
    - Ảnh: `nuke1/jump/f3264_bad_vs_next.png`, `strip_3674.png`.
    - Cửa sổ thống kê chứa f=3264 (khung 3259–3303): khung dài nhất **203 ms**, compile 74→200 pipeline (chờ 414 ms), 0 skipped, upload 355 MB. Khung hỏng rơi đúng lúc đang tải vùng mới và build pipeline dồn dập.
  - ⇒ Cụm tối ưu Mali (tile/render pass/ROAA/FB fetch/UBO ring/FP16/memo/dyn vertex/texcalm) **không phải nguồn** của Lỗi A. Không cần binary search.
  - Ghi chú công cụ: lượt này video quay **ngang** 2760x1256 (game toàn màn hình). Stamp nằm ở (0,0), mỗi ô 32 px → `scratchpad/stampsL.py`; bigflk3 dùng `CROP=crop=2760:1180:0:40`.
  - Bước kế (theo kế hoạch người dùng): (a) build thử chèn full `vkCmdPipelineBarrier` ALL_COMMANDS→ALL_COMMANDS (MEMORY_WRITE → MEMORY_READ|WRITE) trước mỗi begin_pass/dispatch_compute; (b) tắt đồng thời `MALI_BDA_HEAP=0` + `VK_VCACHE=0`.

- **Lượt (a)+(b) gộp (`pr5test/sync1`, build `android/out/libmain-v81sync.so` MD5 `1199542fef3f4a32914bcb669b7f5a59`; cờ trong `sync1/env.txt`).**
  - (a) **`LARECOMP_FULL_SYNC=1`** (mới, `device.c` `vk_full_sync_install`): đặt wrapper trước con trỏ volk cho 21 loại lệnh. Có full barrier sync2 (`ALL_COMMANDS→ALL_COMMANDS`, `MEMORY_WRITE → MEMORY_READ|MEMORY_WRITE`):
    - **trước và sau** mọi copy/fill/update buffer, copy/blit/resolve/clear image và dispatch (cả các bản `*2`, `DispatchIndirect`, `DispatchBase`);
    - **trước** mọi `BeginRenderPass(2)` và `BeginRendering`.
    - Dòng `[vk] t=` có thêm `fullsync <n>`. Lúc chạy: ~19 600 barrier / 2 s, vẫn 30,4 fps.
  - (b) `MALI_BDA_HEAP=0` + `VK_VCACHE=0`. Log mới xác nhận cả hai: `[main] Mali BDA heap off`, `[vk] vertex cache off (LARECOMP_VK_VCACHE=0)`.
  - Rà thêm các đường cache/reuse khác cho vertex/index/SSBO/staging trong `exec.c`, và tắt luôn trong lượt này:
    - `VK_NO_GRES_VTX=1`: vertex đọc từ slot GPU-resident.
    - `VK_GPU_BUFCOPY=0` + `MALI_GPU_BUFCOPY=0`: CopyBufferToBuffer chạy trên GPU vào slot gres, còn RAM khách chỉ được cập nhật sau.
    - `GCOPY_REUSE=0` + `GCOPY_MEMO=0`: tái dùng bản copy global memory (SSBO).
    - `VK_CONST_MEMO=0` + `VK_PERSIST_CONST=0`: cache constant buffer.
    - `VK_UBO_CACHE` mặc định đã tắt.
    - Index/vertex đi qua `guest_direct`; Mali không import heap nên vốn đã copy.
  - 0 skipped (`PIPE_WAIT_MS=100000`).
  - Ghi chú: lúc build mình lỡ ghi đè `android/out/libmain-v81fs.so` (bản chẩn đoán frame stamp cũ, đã lỗi thời).
  - **Rà code nghi phạm dự phòng:**
    - `CMD_REPORT_COUNTER` (`exec.c` ~17506): CPU ghi 16 byte (giá trị + timestamp) vào đích báo cáo của game ngay lúc render thread xử lý lệnh, trước khi GPU chạy (mode 2 ghi đè timestamp sau, ở `cq_resolve`). Chỉ ghi đúng 16 byte vào buffer báo cáo. Đích không phải RAM khách thì bỏ qua. ⇒ Không thể đè lên mesh hay ma trận. Tác động duy nhất là giá trị đến sớm, có thể làm sai frame pacing hoặc dynamic resolution.
    - `nvnQueueFenceSync` / `CMD_FENCE_SYNC`: fence được đánh dấu `signaled=1` ngay khi game gọi, gắn seq submission. `nvnSyncWait` có chờ, nhưng **sync lag mặc định cho game chạy trước 1 khung**; với `VK_ASYNC`, nó chờ render thread chứ không chờ GPU.
      - **Nghi phạm mạnh nhất còn lại:** render thread copy RAM khách (vertex/cbuf, vì Mali không import heap) *lúc ghi lệnh*. Nếu game đã được thả qua SyncWait và luồng streaming ghi mesh/ma trận mới vào vùng đó trong khi render thread còn đang khựng (203 ms build pipeline), thì khung cũ sẽ đọc phải dữ liệu mới hoặc dở dang.
      - `SYNC_LAG=0` và `VK_ASYNC=0` mới chỉ được thử **riêng lẻ**, chưa bao giờ thử cùng nhau. Có thể thêm `LARECOMP_SYNC_ALL=1` (chờ toàn bộ việc đã submit).
    - `CMD_COPY_BUFFER_TO_BUFFER` (~17583): trên Mali mặc định là `mali_gpu_buffer_copy`, copy trên GPU vào slot gres, còn RAM khách ở `dst` chỉ được cập nhật sau. Draw đọc `dst` qua `gres_vertex` thì đúng. Còn đường nào đọc thẳng RAM CPU (const cache, copy cbuf) thì dựa vào `guest_copy_invalidate`. Lượt này đã tắt hẳn GPU bufcopy để loại trừ.

  - **Kết quả lượt (a)+(b) (`sync1`): Lỗi A VẪN CÒN, còn NẶNG HƠN.** 0 skipped suốt lượt.
    - Video `sy1_01` khung 4160 (stamp f=4058) và 4970 (f=4868); `sy1_02` khung 76 (f=4985) và 103 (f=5012).
    - Có những khung trong đó cả nền trời/biển mây bị thay bằng một mặt phẳng xanh/nâu khổng lồ. Có khung một vách tối phẳng chiếm nửa màn hình. Có khung cả bầu trời thành màu xanh ngọc phẳng.
    - Ảnh: `sync1/flk_sy1_01.png`, `flk_sy1_02.png`.
  - Các khung hỏng nặng nhất đều rơi vào lúc rơi tự do với fps tụt 10,8–15,9: cửa sổ khung 4872–5050, khung dài nhất 123–187 ms, compile 30–72. Lý do là barrier toàn phần cộng thêm việc copy mọi thứ bằng CPU.
  - ⇒ **Loại trừ hazard GPU↔GPU** (barrier đầy đủ quanh mọi pass/dispatch/transfer không giúp gì), **loại trừ các cache/reuse** (vcache, BDA heap, gres, GPU bufcopy, gcopy, const memo).
  - ⇒ **Lỗi tệ hơn khi render thread chậm hơn.** Rất khớp với một race **phía CPU**: luồng game (sync lag) đi trước và ghi mesh/ma trận mới vào RAM khách, trong khi render thread hoặc GPU còn chưa đọc xong dữ liệu của khung cũ. Render thread chậm thì cửa sổ race rộng ra.
  - Bước kế đề xuất: `SYNC_LAG=0` + `VK_ASYNC=0` + `SYNC_ALL=1` cùng lúc, trên cờ mặc định (không FULL_SYNC), để game không được chạy trước GPU.

- **Lỗi B (z-fighting đảo xa): rà code trước lượt chốt (2026-12-02).**
  - `maxwell/translate.c:3492`: VS đã xuất **`invariant gl_Position; precise gl_Position;`** cho mọi shader.
  - Đổi depth ở `translate.c:3561`, chạy cuối VS: `gl_Position.z = (gl_Position.z + gl_Position.w) * 0.5f;`. `precise` phủ luôn phép này. Đây là công thức chuẩn và không có `-1`/`+1` thừa.
  - Depth bias (`exec.c` ~15572): NVN `SetPolygonOffsetClamp(factor, units, clamp)` → `r->f = {slope, units, clamp}` → `vkCmdSetDepthBias(constant = units, clamp, slope = factor)`. **Đúng thứ tự.** Riêng dòng log `[depthbias]` in nhãn slope/clamp bị tráo (chỉ là hiển thị). Đơn vị `units` cho D32F theo Vulkan và GL/NVN như nhau (2^(e−23)). Probe cũ đo được bias của 0x34 = 0.
  - `depthClampEnable` map thẳng từ `nvnCommandBufferSetDepthClamp`. ⇒ Không thấy lệch chuẩn NVN, nên **không có bản sửa `invariant`/`depthBias` nào để áp**.
  - **Reversed-Z, ước lượng độ lớn:**
    - Đảo bằng shader `(w − z)/2` **không tăng độ chính xác**. Sai số đã nằm sẵn trong `z_clip` fp32 do ma trận của game tính ra (|w − z| ≈ 2n bị triệt tiêu: sai số tuyệt đối vẫn ~2⁻²⁴, như Z thường).
    - Muốn có lợi thật thì phải **đổi chính ma trận chiếu của game** (hook ở `main+0x628c20` đã có chỗ dựng lại P/invP/cbuf0), rồi đảo mọi phép so sánh depth (LESS↔GREATER), giá trị clear 1↔0, depth bounds, và mọi shader đọc depth 0x34. Những shader đọc depth gồm: deferred lighting (dựng lại vị trí), SSAO, sương mù/khí quyển, DOF, SSR, nước/khúc xạ, soft particle (rất nhiều material), decal, pass linear-depth nửa độ phân giải, HiZ/occlusion compute, và 2 lần copy depth mỗi khung.
    - Shader nào tuyến tính hoá depth bằng invP thì tự đúng. Shader nào dùng hằng near/far thì sai. ⇒ Ước lượng **hàng chục shader / hàng trăm biến thể material**. Rất rủi ro.
- **Lượt chốt Lỗi B (`pr5test/nearcut1`, v81nc):** `NEAR_SKY=1.5, NEAR_CUT_LO=3.5, NEAR_CUT_HI=4.0, NEAR_LOG=1`. Không quay video.

  - **Kết quả `nearcut1`: "ít nháy cực kì, gần như ổn định"** (người dùng xem bằng mắt).
    - `NEAR_LOG` xác nhận camera rơi (`cut 1`, cam_dist 4–5 m) nhận **near 1,50 m** (4712 lần gọi trong cutscene ra 1,50, 260 lần ra 0,10).
    - ⇒ **Lỗi B là độ chính xác depth ở xa trong cảnh rơi**, do tầng cutscene của `fix_near_plane` không bao giờ chạm tới camera rơi (ngưỡng cứng 5,5 m). Không cần Reversed-Z.
  - Hướng sửa gọn đề xuất: đổi mặc định cho riêng nhánh cutscene sang `NEAR_CUT_LO=3.5`, `NEAR_CUT_HI=4.0`, near đích 1,5 m (một biến riêng, ví dụ `LARECOMP_NEAR_CUT`). Giữ nguyên tầng sky lúc đi bộ (0,9 m, 5–7,5 m), để không đổi hành vi ngoài cảnh rơi.

- **v82 (bản chơi, 2026-12-02): near plane riêng cho lúc rơi** (`runtime/native.c` `fix_near_plane`). Build `android/out/libmain-v82.so`, MD5 `1054063261b6012aa1874b90af367da4`. Đã cài hotlib, thay v81.
  - Camera nào **rơi nhanh hơn 8 m/s** được near **1,50 m**, dốc mượt theo cam_dist 3,5 → 4,0 m. Áp cho cả chơi thường lẫn cutscene.
    - Tốc độ là vy của từng camera, lọc EMA, đo trên khoảng ≥ 10 ms.
    - Thôi rơi khi chậm lại dưới 3 m/s trong 0,5 s. Bỏ qua bước nhảy > 500 m/s và khoảng nghỉ > 0,5 s (teleport, load).
  - **Chốt (latch):** cú rơi chạy vào cutscene thì giữ trạng thái rơi tới hết cutscene đó. Cutscene rơi của Room of Awakening giữ camera ở y ≈ 1965 suốt ~30 s nên tốc độ về 0.
  - **Không dùng ngưỡng độ cao `cam_pos.y > 500`** (đề xuất của người dùng). Log `nearcut1` cho thấy Room of Awakening ở y ≈ 2335–2400 và mặt đất Great Sky Island ở y ≈ 1655. Ngưỡng đó sẽ áp 1,5 m cả khi đi bộ trong phòng.
  - Mô phỏng trên log `nearcut1` (camera rơi `…d30f8`):
    - Đi bộ trong phòng: không bật.
    - Từ lúc nhảy (14:34:20) qua hết cutscene rơi tới lúc tiếp đất (14:35:20): bật.
    - Sau tiếp đất: tắt.
  - Mặt đất / không rơi: giữ nguyên hành vi v81 (cutscene `5,5 → 8,5 m` lên 0,90 m, đi bộ 0,22 m, zoom, scope).
  - Cờ: `LARECOMP_NEAR_DIVE` (1,50; `0` tắt), `LARECOMP_NEAR_DIVE_LO/HI` (3,5/4,0), `LARECOMP_NEAR_DIVE_VY` (8). `LARECOMP_NEAR_LOG=1` in thêm `vy` và `fall` mỗi camera. Mọi cờ chẩn đoán (`FULL_SYNC`, `DRAWSIG_*`, `PASSDUMP_*`, `SKIP_VS`, `FRAME_STAMP`, `LOG_FRAMEDRAWS`) mặc định tắt.
  - Chưa kiểm trên máy (cần 1 lần chơi để xác nhận bằng mắt).

- **Reversed-Z, Pha 1 → 1.5: RE tĩnh `main.bin` & Thiết kế zero-cost (nhánh `exp/reversed-z`).**
  - **RE `main.bin` (TOTK 1.4.3), `sead::PerspectiveProjection` (ghi nhận từ `2413c2b`):**
    - vtable ở `0x39023e0`. Hook near cũ ở `0x628c20` chỉ ghi near/far/fovy (`+0x98/+0x9c/+0xa0`) rồi bật cờ dirty `+0x08`.
    - `doUpdateMatrix` @ **`0x27d5438`** (slot 11) dựng ma trận GL `[-1,1]` ở `[+0x0c]` (`[0x28] = −(f+n)/(f−n)`, `[0x2c] = −2fn/(f−n)`, hàng 3 = `(0,0,−1,0)`).
    - `doUpdateDeviceMatrix` @ **`0x27d524c`** (slot 12) chép ma trận CPU sang `mDeviceMatrix` (`+0x4c`) rồi nhân `devZScale` (`+0x90`) / `devZOffset` (`+0x94`).
  - **Phát hiện RE quyết định trên luồng camera 3D chính (`main.bin`, cập nhật 2026-12-02):**
    - **Sửa lại giả thuyết `+0x90/+0x94`:** Quét toàn bộ `0x0..0x2bc0000` cho thấy `getDeviceProjectionMatrix` (`0x27d5014`) chỉ có **6 caller** (`0x10ac750`, `0x1ef3994`, `0x27bf468`, `0x27bfea0`, `0x27c26b8`, `0x2b78124` — PrimitiveRenderer/UI/helper) và chỉ có 1 chỗ đọc inline `+0x4c..+0x7c` (`0x2903a00`, biến stack cục bộ).
    - Luồng camera cảnh 3D chính (`0x628c20` → `0x684f8c`/`0x63e108` → **`ViewInfo::set` @ `main+0x649ed0`** → `0x63e3c8`) cập nhật `sead::Projection` tại `0x64a0ec..0x64a104`, **sau đó bỏ qua hoàn toàn `+0x4c` (`mDeviceMatrix`)** và chép **`[x20 + 0x0c]` (`mMatrix`, GL `[-1,1]`)** sang **`[x19 + 0x148]` (`P`)** tại `0x64a170..0x64a1d8`!
    - `invP` (`[x19 + 0x188..0x1c7]`) được tính trực tiếp từ `[x20 + 0x0c]` tại `0x64a1ec..0x64a494`. 8 góc frustum & 6 mặt phẳng culling CPU (`0x64a498..0x64ae64`) được tính từ `near/far/fovy/aspect` (`[x19 + 0x1c8..0x1d4]`), **không** đọc từ `P`.
    - **Vị trí hook chuẩn xác:** **`main+0x64a498`** (`0xbd400fe0` `ldr s0, [sp, #0xc]`), kèm 5 guard word (`0x64a48c`, `0x64a494`, `0x64a49c`, `0x64a4a8`, `0x64a4ac`). Trong ma trận row-major `P` (`+0x148`): `P22` ở `[x19 + 0x170]`, `P23` ở `[x19 + 0x174]`, `P32 = -1.0f` ở `[x19 + 0x180]`, `P33 = 0.0f` ở `[x19 + 0x184]`. Sửa **chỉ `P22/P23` ngay tại `0x64a498`** giữ nguyên 100% `invP`, `cNearFar`, và frustum culling CPU ở Standard-Z.
  - **Xác nhận GLSL (`android/out/caro/glsl/`):**
    - `fs_0c672b44543e6d71_vs242401b00.glsl` (pass linear-depth) đọc `d = texture(t0, uv).r` và tính theo công thức Standard-Z `1.0 - d * cb3[0][3]`.
    - `fs_1bff0339d2f50424_vs24251fc00.glsl` (VS 3D thế giới) nhân tọa độ với `VP` row-major ở `cb3[0..3]` rồi xuất `(z + w) * 0.5`.
    - ⇒ Kiến trúc Reversed-Z **0,00 ms GPU / 0 MB VRAM**: đảo trực tiếp `1.0 - texel` inline trong translator khi sample texture đánh dấu `is_revz` (thay cho đề xuất pass copy ảnh đi kèm vốn tốn băng thông/nhiệt).
  - **Pha 1.5 (`v83-revz-probe`, nhánh `exp/reversed-z` @ `35ec103`, đã đo thực tế trên OPPO Find X8 tại `android/out/re/revz_probe_v83.log`):**
    - `runtime/native.c`: `fix_viewinfo_proj` tại `0x700064a498` (5 guard words, mặc định tắt sau `LARECOMP_REVZ_PROBE=1`) cài đặt sạch (`56 fixes`, **0** guard mismatch; `BAT 34.8→34.9 °C`, `SKIN 36.1→37.1 °C`; đã trả ngay về `v82` `1054063261b6012aa1874b90af367da4` sau đo).
    - **Tổng hợp 120 khung (`frames 153..273`, `88` entry depth, `22` entry sampler):**
      - `TOTALS`: `draws = 14,209` (`marked = 6,308`, `orig = 2,165`, `other = 339`, `novp = 5,397`).
      - **Cảnh 3D chính `1600×896` (`fmt=0x34`) & target `fmt=0x32` (`800×448` / `1600×896`) & depth giảm bậc (`320×180`, `256×144`):** Toàn bộ hình học 3D chính **đều `M = cnt, O = 0`** (`b = -0.2010` và `-0.4422` khớp 100% dấu từ `0x64a498`!). Đặc biệt các pass `fmt=0x32` (800×448 / 1600×896, `fdepth=0`) cũng tiêu thụ chung ma trận `ViewInfo +0x148`.
      - **Các ngoại lệ tìm ra nhờ probe (cần xử lý trong Pha 2):**
        1. `vs=242a66000` (`fs=4856ba63d40c6932` / `7b65cf2864a0939f`, `166 draws`, `fmt=0x34 800×448 nc=3`, `ds=1/0/5` `GREATER`): **`O=166` (`cb3+0x0`, `b=-0.2000`)** — vẽ vào chung depth `800×448` nhưng ma trận `VP` không đi qua `0x64a498`.
        2. `64×64` (`fmt=0x34`, `1,972 draws` của `2478f7a00`/`245f6a000`/`245f3d100`/`242542e00`, `O=1972`) và `200×112` (`242542e00`, `27 draws`, `O=27`): pass phụ/cubemap riêng (bộ target khác với `1600×896`/`800×448`).
        3. `vs=241c45400` (`fs=de65b7d753ef6752`, `96 draws`, `1600×896 nc=1 ds=1/0/2` `LESS`, `N=96`) và `vs=24298db00` (`fs=ab83c66f86f2d591`, `105 draws`, `1600×896 nc=8 ds=1/0/3` `EQUAL`, `N=105`): pass sky/quad trên `1600×896` không mang VP 3D thông thường.
        4. **Pass `fdepth=1` (`gl_FragDepth`) & shadow maps:** `242401b00` (`800×448`, `400×224`) và `242530f00` (`200×112`, `100×56`) với `ds=1/1/8` (`ALWAYS`) ghi `gl_FragDepth` vào `fmt=0x34`; `242900000`/`242901000`/`242901e00` ghi `gl_FragDepth` (`b=-0.5000`) vào `fmt=0x32`; shadow map `fmt=0x32 896×896` (`clamp=1`, `ds=1/1/2`, `N=4,662`) tách biệt hoàn toàn (`shdw=1`).
      - **Tập shader sample depth (`22` entry duy nhất):** `0` `sampler2DShadow` trên `0x34` (chỉ shadow `0x32 896×896` dùng `shdw=1`). Chỉ có **3 Compute Shader** (`242410100`, `242410400`, `242410700`) và **9 Fragment Shader** (`dc3319ce46bd00ac`, `0c672b44543e6d71`, `0687f5dae8c5af45`, `d44a2043b939a05f`, `9d6cd9902ace324a`, `e3726562d6267f37`, `fe2af74db736e61b`, `c5954fa604f5e656`, `4aaf92234cacc933`) sample `fmt=0x34` (`shdw=0`, `img=0`).

- **Lỗi A: thu hẹp về race phía CPU (2026-12-02).**
  - `race1` (v82, `SYNC_LAG=0 + VK_ASYNC=0 + SYNC_ALL=1`, 0 skipped):
    - Dò video cả 3 đoạn **không thấy khung nào có vật bị đặt sai chỗ hay mặt phẳng khổng lồ**. Chỉ còn bọt nước, mưa, vòng sóng.
    - Cái giá: fps trung bình 26,1 (115/248 cửa sổ dưới 25 fps).
  - `skipnear1` (v82, `SKIP_VS=24251fc00:242a66000`, sync mặc định):
    - Người dùng thấy cảnh rơi đỡ hẳn. Nhưng video vẫn có Lỗi A: khung **3890** và **3896** vẽ mesh rễ cây treo trong phòng nước Room of Awakening **lệch vị trí/biến dạng** đúng 1 khung; khung **4072** có một "que" tối chéo màn hình.
    - ⇒ 2 shader bị SKIP_VS không phải nguồn Lỗi A. c4 của `24251fc00` trong `ds2` đều hợp lệ (5369 draw, bán kính 0,2–76,7 m ổn định).
  - ⇒ Lỗi A = **mesh vẽ bằng ma trận/dữ liệu của khung khác trong 1 khung**. Mất khi CPU đồng bộ chặt, nặng hơn khi render thread chậm (`sync1`).
    - Nghi: sync lag cho `nvnSyncWait` trả về sớm 1 khung. Game tưởng GPU xong nên ghi đè buffer ma trận/cbuf của khung trước, trong khi render thread (async) hoặc GPU chưa đọc xong.
  - Đang bisect: lượt `lag0` chỉ có `SYNC_LAG=0`.
  - Ghi chú công cụ: `rec_loop.sh` từng chạy vòng lặp tạo ~5000 file rỗng khi app đóng. Đã sửa: phần nào kết thúc dưới 5 s thì dừng vòng lặp.

### Quy tắc Bắt buộc cho Agent (`AGENTS.md` / `CLAUDE.md`)
1. **Đọc `docs/FINDX8_WIKI.md` TRƯỚC khi dò mã nguồn hay thử tối ưu mới** để không lặp lại các hướng đã bác bỏ trong Mục C.
2. **Cập nhật `docs/FINDX8_WIKI.md` NGAY SAU mỗi đợt sửa code hoặc thí nghiệm A/B** (kể cả khi thất bại/revert: ghi rõ file/địa chỉ, số đo trước/sau, Pros/Cons, lý do bỏ).
3. Không bao giờ `git push` lên `origin`, không đụng save/`totkrecompandroid.ini`, không cướp màn hình (`am start`) khi người dùng đang chơi.
