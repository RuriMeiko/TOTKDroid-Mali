# Nghiên cứu Port `Lossless.dll` sang MediaTek NPU 890 (`MT6991`) & Kiến trúc `v92` NPU-LSFG + NPU-SR

> **Mục tiêu:** Giải phẫu chính xác kiến trúc 25 shader SPIR-V / 100 compute dispatch bên trong `Lossless.dll` (`runtime/nvn/vulkan/lsfg/`), xác định phần nào chạy trực tiếp được trên **NPU 890 (`mtk-mdla_shim` FP16)**, phần nào vướng giới hạn phần cứng/NNAPI, và cách `v92` kết hợp cả **3 tầng** (Pre-HUD Scene Separation + SPIR-V Inspector + Single-Pass Distilled MDLA CNN + AI Edge-SR/AA) để đảm bảo **chất lượng cao, không méo HUD, mát máy**.

---

## 1. Giải phẫu `Lossless.dll` từ mã nguồn `lsfg_dll.c` & `lsfg_chain.c`

Theo [lsfg_dll.c](../runtime/nvn/vulkan/lsfg/lsfg_dll.c) và [lsfg_chain.c](../runtime/nvn/vulkan/lsfg/lsfg_chain.c), file `Lossless.dll` do người dùng tự cung cấp (không bao giờ đóng gói vào repo hay APK) là một PE binary chứa **25 module Vulkan SPIR-V 1.x native-FP16** trong bảng tài nguyên `RCDATA` (ID `id + 49`):

| Nhóm Pass | Module IDs | Số Dispatch (`×2`) | Định dạng Tensor | Bản chất Toán học | Khả năng chạy NNAPI `mtk-mdla_shim` (FL 1000008) |
|---|---|---:|---|---|---|
| `mipmaps` | `255` | `1` | `RGBA8 -> 7× R8_UNORM` | Hạ tầng kim tự tháp luma 7 mức | ✅ `AVERAGE_POOL_2D` / Mali pack `0.18 ms` |
| `alpha[0..6]` | `290, 291, 292, 293` | `4 × 7 = 28` | `R8 -> 2× RGBA8` (`8 ch`) | **CNN trích đặc trưng 2D thuần** (downsample 2× + conv 3×3) | ✅ **100% NPU-native (`PURE_CONV_NPU`)** |
| `beta` | `298, 299, 300, 301, 302` | `5` | `6× RGBA8 (24ch) -> 6× R8` | Khớp tương quan 3 khung lịch sử + 3 tầng conv 8→8 (`299..301`) | ✅ **`299..301` thuần CNN**, `298`/`302` ghép tầng |
| `gamma[0..6]` | `280`, `282..284`, `285` | `5 × 7 = 35` | `RGBA8 + RGBA16F -> RGBA16F` | `280` **warp động theo flow thô**; `282..284` **CNN 3 tầng thuần**; `285` cộng dồn flow | ⚠️ `282..284` thuần CNN (**21/35**), `280`/`285` cần **Dynamic UV Warp (`GridSample`)** |
| `delta[0..2]` | `280`, `286..288`, `289`, `281`, `294..296`, `297` | `10 × 3 = 30` | `RGBA8 + RGBA16F -> 2× RGBA16F` | `280`/`281` **warp động**; `286..288` & `294..296` **CNN thuần** (**18/30**); `289`/`297` tinh chỉnh | ⚠️ `286..288, 294..296` thuần CNN, `280`/`281`/`289`/`297` là warp động |
| `generate` | `256` | `1` | `2× RGBA8 + 3× RGBA16F -> RGBA8` | Warp ảnh độ phân giải đầy đủ + pha trộn disocclusion | 🖥️ Giữ trên Mali GPU (`~1.0 ms` ở `2000×896`) |
| **Tổng cộng** | **25 modules** | **100 dispatches** | **~192 ảnh `GENERAL`** | **68/100 dispatch là CNN thuần; 32/100 có warp động** | **Không thể chia 10 mảnh GPU↔NPU (lỗ 7 ms IPC!)** |

---

## 2. Tại sao KHÔNG nên dịch máy móc 1-1 từng shader `Lossless.dll` thành 10 lượt NNAPI?

Từ số đo silicon thực tế trên OPPO Find X8 ([FINDX8_NPU_LIVE_SILICON_REPORT.md](FINDX8_NPU_LIVE_SILICON_REPORT.md)):
1. **Khoảng trống toán tử `GridSample` (Dynamic UV Warp) ở NNAPI FL8:** Android NNAPI (`1000008` trên `mtk-mdla_shim`) hỗ trợ cực nhanh `CONV_2D`, `DEPTHWISE_CONV_2D`, `AVERAGE_POOL_2D`, `RESIZE_BILINEAR`, `CONCATENATION`, `ADD`, `MUL`, `RELU`, `LOGISTIC` (**`0.20–0.45 ms` HW**), nhưng **không có op lấy mẫu tọa độ động `(u + vx(x,y), v + vy(x,y))`** như shader `280`, `281`, `256`.
2. **Chi phí IPC cố định `~0.70 ms` mỗi lần bàn giao GPU ↔ NPU:** Nếu tách `gamma[0..6]` + `delta[0..2]` thành 10 chặng xen kẽ `GPU warp -> NPU conv -> GPU warp`, riêng tiền đồng bộ Binder/sync fence đã tốn **`10 × 0.70 ms = 7.0 ms`** — chậm hơn cả chạy thẳng!

---

## 3. Giải pháp 3 Tầng trong `v92` (Đảm bảo cả Chất lượng lẫn Hiệu năng & Nhiệt)

### Tầng 1 — Nâng cấp tức thì cho chính `Lossless.dll` bằng **Pre-HUD Scene Separation (`LARECOMP_LSFG_PRE_HUD=1`)**
- Trước `v92`, [framegen.c](../runtime/nvn/vulkan/framegen.c) copy ảnh xuất cuối (`2760×1256` đã dính Tim, Vòng Stamina, Minimap, chữ `"Ma Trơi"`).
- Từ `v92`, khi bật `Lossless.dll`:
  1. `exec.c` chụp ảnh cảnh 3D sạch ngay sau draw composite `0dcc1cad` (trước draw HUD đầu tiên trên `keep_screen_rt`) ở độ phân giải nội bộ (`2000×896` khi `1.00x`).
  2. Chạy `lsfg_chain` trên ảnh cảnh sạch này (**giảm ~48–59% lượng pixel & băng thông DDR** so với `2760×1256`, hết 100% lỗi nhòe/gợn chữ & stamina!).
  3. Sau đó ghép đè lại lớp HUD gốc từ `Final_N` + tùy chọn **NPU AI Edge-SR/AA** ở đúng nhịp `60.87 Hz`.
- Khi `Lossless.dll` nạp lên, [lsfg_spv_inspect.c](../runtime/npu/lsfg_spv_inspect.c) tự động kiểm toán toàn bộ 25 SPIR-V module (`[lsfg-npu]`), ghi số lượng hằng số FP16/FP32 và phân loại `PURE_CONV_NPU` vs `DYNAMIC_WARP_GPU`. Có thể chạy độc lập trên PC bằng [tools/inspect_lossless_dll.c](../tools/inspect_lossless_dll.c).

### Tầng 2 — Mạng **Single-Pass Joint NPU 890 (`NpuJointNet v1`, 1-Frame-Pipelined `NNAPI:mtk-mdla_shim` FP16, 0 `Lossless.dll` vẫn chạy mượt 60 FPS!)**
- Gộp toàn bộ ước lượng chuyển động đa tầng (**2-scale coarse-to-fine pyramid** `480×270` + `240×135`) + mặt nạ che khuất + **AI Edge-AA Tangent & Super-Resolution Detail Gain** vào **1 lượt gọi NPU duy nhất** (`6.400` trọng số FP16 = `12.5 KiB` nằm gọn trong 7 MiB L1 SRAM của MDLA 5.5 4 lõi).
- **Đã đo trực tiếp trên silicon Find X8 (`v92b`):** `NNAPI:mtk-mdla_shim` chạy trọn bộ 10/10 ops trong **`hw_avg = 0,90–1,22 ms`** (tốt nhất **`0,61 ms`**), kết hợp đường ống 1-khung bất đồng bộ (`NPU_FG_SLOTS=4`, `clean[4]`/`final_hist[4]`) đạt **`0 / 3.720` missed deadlines (`100%` hit rate)**, chỉ tốn **`+0,38 W`** (`4,32 → 4,70 W`) và giữ trình chiếu **`59,3–62,8 FPS`** với HUD tách sạch tuyệt đối (`hud_hearts_MAD = 0,34`). *(Lưu ý: gọi biên dịch in-process qua `libneuron_adapter_mgvi.so` bị SELinux `untrusted_app` chặn dẫn đến `abort()`, nên mặc định dùng NDK `libneuralnetworks.so` → privileged HAL `mtk-mdla_shim` / `mtk-neuron_shim`.)*
- Dùng bộ trọng số **tương quan Scharr/Gaussian phân mảnh tuyến tính ReLU** đã hiệu chuẩn toán học (median EPE `< 0.20 px`, `0` chuyển động giả trên nền tĩnh, `0` nhiễu trên bầu trời phẳng) ngay khi không có `Lossless.dll`.

### Tầng 3 — Chưng cất trọng số từ `Lossless.dll` sang `.npuflow` (`tools/distill_lossless_to_npu.py`)
- Người dùng có thể dùng [tools/distill_lossless_to_npu.py](../tools/distill_lossless_to_npu.py) để hiệu chuẩn / chưng cất (teacher-student distillation) chuyển động của `Lossless.dll` trên chính các đoạn clip TOTK thành file **`npu_flow_fp16.bin`** (`magic = "NPUF"`, kiểm tra `CRC32`, `12.8 KB`).
- Khi đặt file này vào thư mục dữ liệu app (`files/npu_flow_fp16.bin` hoặc biến `LARECOMP_NPU_WEIGHTS`), [npu_framegen.c](../runtime/npu/npu_framegen.c) tự nạp thẳng trọng số FP16 lên `mtk-mdla_shim` — đạt **tốc độ `~1.0 ms` 1-pass của NPU 890** mà hưởng lợi chất lượng chuyển động đã tinh chỉnh theo `Lossless.dll`!

---

## 4. Kết quả Kiểm toán File `Lossless.dll` Thật (`7,1 MB`) & A/B 4 Chiều trên OPPO Find X8 (`05/12/2026`)

- **Kiểm toán trực tiếp SPIR-V từ `Lossless.dll` thật của người dùng** (nạp qua `files/Lossless.dll`, `0` bản sao trong repo):
  - `25` module SPIR-V = **`19/25 PURE_CONV_NPU`** (`255`, `282..284`, `286..288`, `290..296`, `298..302`; **`7.861` hằng số FP16**, `234` MAC ops) và **`6/25 DYNAMIC_WARP_GPU`** (`256`, `280`, `281`, `285`, `289`, `297` lấy mẫu UV động).
  - Trên Mali-G925 (`2760×1256`), `lsfg_chain` tạo **`153` ảnh trung gian** (flow `2070×942` @ 75%), tốn **`390 + 380 ms = ~770 ms`** khựng khi dựng/resize.
- **Bảng đối đầu trực tiếp 4 chiều trên cùng góc nặng Trạm Quan Sát (`v89_hn_surface_1796348838`, ~4.700–5.000 draws/khung, 75s):**

| Cấu hình (`libmain-v92b`, MD5 `167ef857...`) | Game FPS thế giới | Trình chiếu thật | Rớt pacer / `fbcopy` / `max_ms` | Công suất TB (`W`) | VRAM / RSS | HUD & Nhận xét |
|---|---:|---:|---|---:|---:|---|
| **Native 30** (`v92b_ab_native30_ctrl2`) | `27,69` | `27,69 FPS` | `0/19` · `fb=3` · `97 ms` | **`4,32 W`** | `2.303 MB` / `7.036 MiB` | Chuẩn đối chứng |
| **`Lossless.dll` Gốc** (`PRE_HUD=0`, `v92c_ab_dll_stock`) | `21,65` | **`28,74 FPS`** ❌ | **Rớt `13/22` (`28` lần `waiting`)** · `fb=129` · `302 ms` ❌ | **`4,92 W`** (`+0,60 W`) | `2.337 MB` / `6.996 MiB` | Tranh chấp GPU khiến pacer rớt liên tục; **HUD/chữ bị méo** |
| **`Lossless.dll` + Pre-HUD** (`PRE_HUD=1`, `v92c_ab_dll_prehud`) | `22,58` | `44,29 FPS` | `0/22` · `fb=0` · `191 ms` | **`5,74 W`** (`+1,42 W`) ❌ | **`2.673 MB` / `7.410 MiB`** ❌ | Hết méo HUD & hết rớt pacer, nhưng **đốt thêm `+1,04 W` & `+195 MB` VRAM** so với NPU |
| **`MediaTek NPU 890`** (`NPU-LSFG 2× + HUD-Sep + SR`, `v92b_ab_npufg_pipe`) | **`23,73`** ✅ | **`47,42 FPS`** ✅ (`59,3–62,8` ở `visual-tower`) | **`0/19` (`0` wait)** · `fb=0` · `130 ms` · **`0/3.720` NPU missed** (`0,90–1,22 ms`) ✅ | **`4,70 W`** (`+0,38 W`) ✅ | **`2.478 MB` / `7.136 MiB`** ✅ | **Thắng toàn diện:** nhanh hơn, mát hơn `-1,04 W`, HUD 0% bóng ma + thêm AI Edge-SR! |

- Người dùng có thể tự so sánh trực tiếp trong game bằng mục **`Settings → Video → FG engine`** (`Auto (NPU 890)` / `MediaTek NPU 890` / `Lossless.dll (GPU)`).

---

## 5. Mở rộng `v93` — `Upscaler: MediaTek NPU SR` Thay thế Trực tiếp `SGSR1` trên Cảnh 10-bit HDR Gốc `1x`

- Trong `v93` ([libmain-v93-native-mali9400.so](../android/out/libmain-v93-native-mali9400.so) MD5 `d0779537b28e018397f27ec3366868ab`, [TOTKDroid-v93-findx8-npusr-dev.apk](../android/out/TOTKDroid-v93-findx8-npusr-dev.apk) MD5 `1c53cf15613991316477befa1cf0f300`), NPU 890 không còn chỉ chạy hậu kỳ sau `SGSR1` mà đã được nối trực tiếp vào `exec.c:scene_upscale()` (`UPSCALE_NPU_SR = 4`) để phóng thẳng cảnh 3D 10-bit HDR gốc (`1x` `2000×896` khi chọn `1x scene scale = 1.0x (Native 900p)` → `2760×1256` trước HUD), dùng chung đúng **1 lượt NPU/khung** với `NPU-LSFG 2×` (không làm nét kép, bỏ qua pass `sr_out` thừa).
- Kiểm định host ASan/UBSan ([tools/test_npu_upscaler.c](../tools/test_npu_upscaler.c), `glslc rc=0`, `15 PASS, 1 SKIP, 0 FAIL`): Depths tối `41,40` vs `SGSR1 40,80 dB` (`+0,60 dB`), HDR sáng `20,38` vs `SGSR1 20,13 dB` (`max=6,20`), cáp nghiêng `39,17` vs `Bilinear 35,90 dB` (`+3,27 dB`), `0` ghosting khi cắt cảnh, `0` slot leak sau `1.000` khung.
- **Đo sống trên OPPO Find X8 (`05/12/2026`, góc nặng 5k draws `v89_hn_surface`):**
  - Chạy lẻ `1x (2000×896) + MediaTek NPU SR` (`v93_ab_1x_npusr_60`): `fmt 122` (10-bit HDR), `hw_avg = 0,65–0,78 ms` (`1.200/0 missed`), `28,4–30,4 FPS` ngang `1x SGSR1` (`27,7–30,3 FPS`) trước ngưỡng nhiệt, giảm `-240 MB` VRAM (`2.314` vs `2.554 MB`).
  - Combo **`1x (2000×896) + MediaTek NPU SR + NPU-LSFG 2×`** (`v93_ab_1x_npusr_npufg`): **`49,55 FPS` steady (đỉnh `53,6 FPS`, `+2,13 FPS` hơn `v92b`)**, `hw_avg = 0,52–0,80 ms` (`960/0 missed`, dùng chung 1 job NPU/khung), và công suất rơi xuống chỉ **`3,78 W` (`-0,92 W` mát hơn `v92b` `4,70 W`, `-1,96 W` mát hơn `Lossless.dll+Pre-HUD` `5,74 W` và mát hơn cả Native 30 `1.2x` `4,32 W`!)**.
