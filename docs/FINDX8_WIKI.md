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
  - **TẮT vĩnh viễn:** VRS (`LARECOMP_VRS=0`), FP16 ALU (`LARECOMP_FP16_ALU=0`), LSFG framegen, hạ độ phân giải theo nhiệt (`LARECOMP_THERMAL_RES=0`).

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
| `b992d0f` *(v17)* | **Giai đoạn 1 — Sửa vách nhiệt 40 °C + gỡ sụt 27.5 FPS hội thoại + chẩn đoán `[font-bda]`** (`objects.c`, `framepace.c`, `android.c`, `platform.h`, `exec.c`) | `thermal step 2` kích đúng ở `39.5 °C` (`wt 1226 → 17 ms`, về 30 FPS ngay). Log `[font-bda]` bắt sống lỗi **703 MB `st.sbuf[0][0]`** làm `snapped=0` và khiến SoC vọt `100.39 °C`! |
| **Giai đoạn 2 (`v18`)** | **Diệt tận gốc bug 703 MB `nn::font` (hết nháy chữ + cắt 703 MB cache flush gây nóng 100 °C) + hạ AF floor `8× → 4×` giảm nhấp nháy địa hình xa** (`exec.c`, `textures.c`) | Đã build `libmain-v18.so`, đẩy `--push-lib`; chờ test xác nhận `snapped=1`, hết nháy chữ, nhiệt SoC giảm mạnh, và rà `[mali-big-sbuf]` / `[mali-flush]` |

---

## 4. Phân tích Kỹ thuật Chi tiết các Lỗi Trọng điểm

### 4.1. Sụt FPS về 17–20 (thậm chí 13.1 FPS) khi máy đạt 40 °C
- **Bằng chứng (`v16_live2.log` + `dumpsys thermalservice`):**
  - `SKIN = 40.323 °C` (`mStatus = 2`), `BATTERY = 39.4 °C`, `SOC peak = 84.1 °C`, đang cắm sạc USB (`charger-cooler = 9`).
  - Tại `00:13:25..00:14:32` (`SKIN < 40 °C`): giữ cứng **40.5–40.6 FPS**, `wt = 24–46 ms`.
  - Tại `00:14:36` (`SKIN >= 40.0 °C`, HAL `status = 2`): `framepace.c:350` bỏ qua `status == 2` vì ColorOS vẫn trả `headroom = 0.50–0.53 < 0.85`. ADPF vẫn tiếp tục đòi `target = 22.5 ms` (40 FPS) → ColorOS ép xung Mali-G925 xuống mức khẩn cấp → FPS rơi thẳng `40.2 → 29.7 → 21.0 → 17.7 → 13.1 FPS` (`wt = 1,432 ms`).
- **Giải pháp (`v17`):**
  - `framepace.c`: theo dõi liên tiếp 3 nhịp (~3s) `thermal >= 2` HOẶC `plat_batt_deci_c() >= 395 && thermal >= 1` → hạ êm xuống `mode 1` (**30.43 FPS**, `121.74 Hz ÷ 4`, ADPF `33.3 ms`) để cắt ~35–40% công suất, dập xoáy tụt xung trước khi chạm mức 13–20 FPS; tự nâng lại **40.58 FPS** sau 20s khi `thermal <= 1 && batt <= 38.5 °C`.
  - `objects.c`: tắt mặc định `LARECOMP_SYNCLAG_UI_SAFE=0` để không làm `wt` vọt lên `1,269 ms` lúc hội thoại / mở ống nhòm.

### 4.2. Chữ hội thoại / nhiệm vụ nháy + Quả bom nhiệt 703 MB (`nn::font` — đã bắt sống 100% ở `v17_live.log`!)
- **Bằng chứng `[font-bda]` trong `v17_live.log`:**
  ```
  [font-bda] stage 0 out=0 rt=570x105   sbuf=5f4a9e2100+737022208 outside=0 snapped=0
  [font-bda] stage 0 out=1 rt=1920x1080 sbuf=5f4a9e2600+737020928 outside=0 snapped=0
  [font-bda] stage 0 out=0 rt=570x105   sbuf=5f4a9e2900+737020160 outside=0 snapped=0
  [font-bda] stage 0 out=1 rt=1920x1080 sbuf=5f4a9e2e00+737018880 outside=0 snapped=0
  ```
  - Shader đỉnh `nn::font` ([17f67c393cfbdef2.spv](file:///home/ruri-meiko/.gemini/antigravity-cli/brain/806e2e9c-f267-4849-b37f-f41d2e7be80a/scratch/17f67c393cfbdef2.spv)) đọc 13 uint32/glyph từ `st.sbuf[0][0]` qua BDA `GHeapAddr`, vẽ xen kẽ vào target off-screen `570×105` (`out=0`) và `1920×1080` (`out=1`).
  - **Phát hiện chấn động:** Mỗi draw chữ chỉ đọc `0x300..0x500` byte (~1 KB), **NHƯNG TOTK truyền `st.sbuf[0][0].size = pool_end - addr = 737,022,208 byte` (703 MB!!)**. Hậu quả kép:
    1. `ui_gmem_prepare()` thấy `703 MB > 2 MB` nên **luôn bỏ qua (`snapped=0`)** → chữ vẫn nháy!
    2. `mali_note_sbufs(0)` ghi nhận nguyên **703 MB** vào `vkFlushMappedMemoryRanges()` **trên mọi submission** (~200 lần/giây!) → CPU/SLC phải chạy `DC CVAC` hàng trăm GB/giây, đẩy SoC lên tới **`100.39 °C` (`mStatus = 5`)** khiến FPS rơi về 18–21 FPS dù đã hạ 30 FPS!
- **Giải pháp (`v18`):**
  - `exec.c` (`ui_gmem_prepare`): với `font_draw`, kẹp vùng snapshot vào đúng kích thước thực tế `(draw_count + 16) * inst * 64` (giới hạn `16–128 KB`) → **100% draw chữ `snapped=1`** vào `vk_transient` coherent (diệt triệt để race `sync_lag=1` lẫn non-coherent DRAM).
  - `exec.c` (`draw`): dời `mali_note_sbufs(0/1)` **sau** `ui_gmem_prepare(0/1)` và **không gọi** khi đã có `ui_gaddr` → cắt đứt ngay 703 MB cache flush mỗi submission! Kèm log `[mali-big-sbuf]` & `[mali-flush]` để phát hiện nếu còn shader khác bind pool lớn tương tự.

### 4.3. Địa hình ở xa bị nhấp nháy (`v18`)
- Nghi phạm #1: `LARECOMP_MIN_ANISO = 8.0` ở `textures.c:2312` ép lọc bất đẳng hướng 8× lên terrain tile atlas `5120×5120` (chỉ có viền 4-texel, cộng thêm SGSR1 EdgeDirection sharpening khi tắt AA) → gây nhấp nháy / lấp lánh mip ở góc nghiêng xa.
- Đã hạ sàn `LARECOMP_MIN_ANISO` xuống **`4.0`** trong `v18`. Nếu sau `v18` địa hình xa vẫn còn chớp mảng lớn (khác với lấp lánh mip), nghi phạm #2 là `ROAA=2` (`inplace_nobreak` trên pass 8-color G-buffer khi `texture()` đọc lại attachment mà không có `inplace_barrier`).

### 4.3. Các hiện tượng đồ họa đã kiểm chứng
- **Vòng tròn tối đồng tâm trên bầu trời (`sky_ring_t16.png`):** Do ép AF 8× lên sampler `max_aniso == 1` của sky dome / atmosphere LUT. Đã sửa ở `v16` (`textures.c:2305`, chặn `d->max_aniso > 1.0f`).
- **Viền sáng trên trụ đá (`pillar_edge_zoom4x.png`, `pillar_diff_map.png`):** Kiểm tra zoom 4× và diff 90 frame tĩnh xác nhận `0` pixel nhấp nháy — đó là hiệu ứng cel-rim lighting + half-res bloom nguyên bản của TOTK (chỉ vệt xéo bầu trời phía sau là do lỗi AF 8× đã sửa ở `v16`).

---

## 5. Hàng đợi Giai đoạn Tiếp theo (Open Items)

1. **Xác minh thực tế `v17` trên Find X8:**
   - Kiểm tra log `[font-bda]` + xem chữ hội thoại/mission còn nháy không.
   - Kiểm tra khi máy chạm `SKIN 40 °C` có lùi êm về `30.4 FPS` thay vì tụt `17–20 FPS` không.
   - Xác nhận vòng đen bầu trời đã hết 100%.
2. **Giai đoạn 2 (`v18`) — Sửa viền lộ 2 bên khi mở Ống nhòm / Zoom Purah Pad của Link:**
   - Nguyên nhân: `exec.c:5842` chỉ giãn `m[16..19] *= g` cho các pane `size >= 0x230 && f[132] >= 1919.5f && fabsf(f[19]) < 1.0f`. Khung viền tối của Purah Pad Scope dùng pane/mask khác điều kiện này nên bị giữ 16:9 ở giữa, để lộ cảnh 3D 20:9 ở 2 mép trái/phải.
   - Cách xử lý: Bật `LARECOMP_LOG_UIPANE=1` / `LARECOMP_LOG_PANES=1` khi mở Scope để lấy chính xác `fs_hash` + kích thước pane viền đen → chỉ giãn lớp nền/vignette đen ra `g`, giữ nguyên vòng tâm ngắm tròn đều.
3. **Giai đoạn 2 (`v18`) — Kiểm tra & sửa bóng chữ (drop shadow) ở màn hình Loading bị lệch:**
   - Nguyên nhân nghi ngờ: `exec.c:5816` kiểm tra `f[1] == 0 && f[4] == 0 && size >= 0x80 && f[15] == 1.0f` khi thu hẹp UI 16:9 (`m[0..3] /= g`). Nếu chữ loading (nghiêng/italic hoặc `nn::font` `f[15] > 1.0f`) và bóng đổ đi qua 2 nhánh khác nhau (1 nhánh chia `g`, 1 nhánh không chia hoặc lệch offset theo `g`), bóng chữ sẽ bị đẩy lệch ngang so với chữ gốc.
   - Cách xử lý: Chụp 1 frame loading + dump `LARECOMP_LOG_UIPANE=1` để đối chiếu ma trận chữ vs bóng chữ và căn khớp 100%.
