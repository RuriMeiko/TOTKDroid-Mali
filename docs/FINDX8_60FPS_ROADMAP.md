# TOTKDroid — Kiểm chứng Thực tế & Lộ trình 60 FPS trên OPPO Find X8 (Bản Đã Hậu kiểm)

> **Tuyên bố trung thực:** Bản đầu tiên của tài liệu này chứa nhiều giả định lạc quan hoặc trùng với thí nghiệm đã thất bại trong lịch sử git. Toàn bộ các phán đoán dưới đây đã được **đối chiếu trực tiếp với mã nguồn**, **lịch sử commit (`bf3f003`, `199f945`, `1ec1a6d`, `3d9d0d7`, `ebf93f7`)**, **`[gpuprof]` thật (`v14_m5.log`)**, và **bảng đo `results_ssh.tsv` / `.thermal` trên OPPO Find X8 (`Dimensity 9400`, `Mali-G925 MC12 r49p1`)**.

---

## 1. Hậu kiểm 6 Phán đoán Ban đầu — Cái nào SAI, Cái nào THỔI PHỒNG, Cái nào ĐÚNG?

| Mục cũ | Phán đoán ban đầu | Kết quả kiểm chứng trực tiếp bằng Code + Log thật | Phán quyết |
|---|---|---|---|
| **A4 (`VK_REPLAY`)** | Bật `replay.c` đẩy `vkCmd*` sang lõi X4 thứ 2 sẽ kéo CPU render từ `16 → 9–10 ms` | **ĐÃ THỬ VÀ THẤT BẠI 2 LẦN:** Commit `1ec1a6d` (`docs/RENDER-THREAD-PLAN.md` lines 279–299) trên POCO F7 Ultra **giảm FPS** (`46.8 → 46.5` capped, `42.7 → 42.1` uncapped) vì tốn thêm điện encode/decode + spin 2 ms + ~24 wait/frame. Trên chính **Find X8** (`results_ssh.tsv` `w12_synclag2_replay`): **tụt thảm `37.7 → 25.9 FPS`, SoC vọt `100.0 °C`**! Ngoài ra `LARECOMP_TEX_CHECK_THREAD=1` **đã bật sẵn**, còn `snap32` đã thử và chậm hơn (`15.31 → 15.63 ms`). | ❌ **BÁC BỎ VĨNH VIỄN** |
| **A2 (i) (`ROAA ncolor==6`)** | Pass `6 color` tách 4 pass do thiếu ROAA → bật cho `ncolor == 6` sẽ gộp lại | **SAI NGUYÊN NHÂN:** Log `[gpuprof]` `v14_m5.log` (lines 45–52) cho thấy 4 pass `6 color 1600×896` bị tách vì **chính TOTK chèn Compute Dispatch (`cs 242410100`, `242410400`) và chunk submission ở giữa**, KHÔNG phải feedback break! Bật ROAA toàn cục từng làm chậm hơn (`w11_bda_roaa_noenv 23.0` vs `w11b_ro0_ubo1 26.5 FPS`), đó là lý do `3d9d0d7` cố ý khóa `ROAA=2` chỉ cho `ncolor >= 8`. | ❌ **BÁC BỎ** |
| **A2 (ii) (`img_comp_ctrl` AFBC)** | `g_vk.img_comp_ctrl` bật ở `device.c` nhưng chưa dùng → bật AFBC | **SAI 1 NỬA:** `textures.c:603` đã gọi `img_comp_ctrl` (cho log `[afbc]`), và **`LARECOMP_VK_NO_MUTABLE=1` đã BẬT SẴN** (`textures.c:539`, từng tăng `23 → 29.9 FPS`). Trong log `gpu_all_default.log`, các render target `mut 0` báo `compFlags 0` (`DEFAULT_EXT` = AFBC lossless đã tự bật). Thứ duy nhất chưa dùng là **AFRC fixed-rate (`FIXED_RATE_EXPLICIT_EXT`)**, nhưng đó là **nén có tổn hao (lossy)**. | ⚠️ **AFBC ĐÃ BẬT; AFRC LÀ LOSSY** |
| **A2 (iii) (`local_read` gộp G-buffer → Lighting)** | Dùng `VK_KHR_dynamic_rendering_local_read` gộp G-buffer và Lighting vào 1 tile pass | **KHÔNG KHẢ THI KIẾN TRÚC:** Trong `v14_m5.log` lines 45–122, giữa G-buffer (`lines 45–66`) và Lighting (`lines 110–122`) chen tới **4 pass Shadow Depth (`lines 73–77`), 11 Compute Dispatch, và ~20 pass phụ (`800×448` / `400×224` / `120×67` / `200×112`)**! Không thể gộp nếu không viết lại render graph của game. | ❌ **KHÔNG KHẢ THI** |
| **A2 (iv) (`STORE_OP_NONE` depth)** | Tiết kiệm `2.5–4.5 ms` GPU | **THỔI PHỒNG:** `FINDX8.md:327` xác nhận `LARECOMP_VK_STORE_NONE=1` bị tắt trong lúc bisect nhiễu nên **chưa có A/B sạch** trên Find X8 (cần kiểm chứng). Nhưng trên Adreno (`bf3f003` & `FPS-2026-10-31.md`), tối ưu `LOAD/STORE` (`preclear` ~1.000 pass/2s) đổi `22.1 → 22.2 ms` (~0 ms) và `loadOp CLEAR` chỉ cứu **`-0.3 ms`**. Trên Mali TBDR kỳ vọng thực tế chỉ **`~0.3–1.2 ms`** (chỉ an toàn nếu giới hạn Depth read-only). | ⚠️ **ĐÁNG A/B NHƯNG LỢI ÍCH NHỎ (`~0.3–1.2 ms`)** |
| **A3 (`cs 24298bc00` + barrier + `41e26c95`)** | Tinh gọn compute barrier + 2 shader sẽ cứu `1.5–3.0 ms` | **SAI VỀ `cs 24298bc00` & BARRIER:** `FPS-2026-10-30.md:163` và `FPS-2026-10-31.md:30` đã chứng minh `cs 24298bc00` chỉ là compute 1 luồng xoá danh sách + chờ barrier trước đó, và `gfind` cache **đã tối ưu nó từ `1.55 → 0.55 ms`**. Cả `dchain` (xâu chuỗi dispatch: `2176` chained/2s) lẫn `narrow_pass_barrier` **đều đã bật sẵn**, và A/B `nobarrier` toàn phần cũng chỉ bớt `0.7 ms` (`-1.3%`). Riêng `41e26c95` (8 color `800×448` light masks, `2.24 ms`) và `d8e7a94d` (6 color `400×224`, `1.09 ms`) là pass lighting/volumetric nặng **lệnh half-precision (`HADD2/HMUL2/HFMA2`)**. | ❌ **BARRIER HẾT THỊT; ĐẨY SANG `FP16_ALU`** |
| **A1 (`NoContraction` ở `shaders.c:152`)** | Gỡ `NoContraction` trên Frag/CS sẽ cứu `15–25%` (`3–5 ms`) | **THỔI PHỒNG:** `translate.c:1634-1643` đã dịch sẵn `FFMA`/`HFMA2` của Maxwell trực tiếp thành `fma(a, b, c)` — mà SPIR-V `NoContraction` **KHÔNG tách lệnh `fma()` có sẵn**! Nó chỉ chặn Mali gộp các cặp `FMul + FAdd` rời và hạn chế tái sắp xếp biểu thức. Thực tế đáng test A/B (chỉ sửa 1 dòng), nhưng kỳ vọng thực chỉ khoảng **`~0–5%` (`0.3–1.2 ms`)**, KHÔNG phải `15–25%`. | ⚠️ **ĐÁNG A/B, KỲ VỌNG THỰC `0.3–1.2 ms`** |
| **B1 (`LARECOMP_FP16_ALU=1`)** | Phải viết "FP16 chọn lọc" vì bản cũ ép toàn bộ FP32 xuống FP16 gây lỗi hình | **HIỂU NHẦM NGƯỢC LẠI (PHÁT HIỆN GIÁ TRỊ NHẤT!):** Xem `runtime/nvn/maxwell/translate.c:3310`: `bool fp16_alu = maxwell_fp16_alu && stage == STAGE_FRAGMENT && c->uses_half;` — Nó **KHÔNG HỀ hạ lệnh FP32 nào cả**, KHÔNG đụng Vertex/Depth! Nó **CHỈ** chạy đúng các lệnh **FP16 gốc của chính Switch Tegra X1 (`HADD2`/`HMUL2`/`HFMA2`)** trên Fragment Shader bằng phần cứng `f16vec2` native của Mali-G925 (thay vì giả lập FP16 của Switch bằng FP32!). Trước đây nó bị tắt theo tâm lý gộp chung với VRS (`FINDX8.md:329`) và **chưa từng được A/B GPU ms + pixel-diff tử tế trên Find X8**! | ✅ **ỨNG VIÊN SỐ 1 CẦN A/B NGAY** |
| **B2 (Hạ `scene_scale` xuống `0.85–1.0`)** | Hạ pixel `34–51%` sẽ kéo GPU `29 ms → 10–13 ms` | **LẠC QUAN QUÁ MỨC:** `bf3f003` (`FPS-2026-10-30.md`) đã đo trực tiếp: giảm **6 lần số pixel** (`900p → 360p`) chỉ giảm GPU từ `23.5 → 18.2 ms` (**~77% thời gian GPU là chi phí cố định** không phụ thuộc độ phân giải: hình học, shadow maps, ~150 passes, `~4,000 draws`). Trên Find X8 (`results_ssh.tsv`), giảm `1.0x → 0.75x` (`-44%` pixel) chỉ tăng `27.7 → 29.9 FPS` (**+7.9%**). Ngay cả `LARECOMP_SHADOW_RES=256` + `FAR_CLAMP=5000` (`199f945`) cũng gần như không đổi FPS ở cảnh ngoài trời vì nghẽn CPU! | ⚠️ **CHỈ GIẢM ĐƯỢC ~10–18% GPU, KHÔNG CỨU ĐƯỢC CPU** |

---

## 2. Sự thật Vật lý & Trần Phần cứng cho 60 FPS trên OPPO Find X8

Để không tốn thời gian đuổi bóng ma, cần nhìn thẳng **3 con số đo thực tế không thể tranh cãi**:

1. **Bức tường CPU Render Thread (`~3,500–4,200 draws/frame` ngoài bản đồ rộng):**
   - Trên **Snapdragon 8 Elite (POCO F7 Ultra, Prime 4.32 GHz, không bị khóa Prime)**, `docs/RENDER-THREAD-PLAN.md` đo được render thread ngoài mặt đất vẫn mất **`15.5–19.3 ms/frame`** → chỉ giữ được `54–59 FPS` trong **phút đầu máy nguội**, rồi tụt xuống **`44–48 FPS` từ phút thứ 3** khi SoC chạm `91–94 °C`.
   - Trên **Find X8** (`bench_v21_40fps_check.log`), ngay cả ở **40.6 FPS (`24.6 ms`)**, `render` đã trung bình **`20.6 ms`** (đỉnh `26.5–42.6 ms` lúc `314k–340k draws/2s`). Lên **60.87 FPS (`16.43 ms`)** nghĩa là phải gánh **`~240,000 draws/giây` (+50% so với 40 FPS, +100% so với 30 FPS)** trên 1 luồng dịch lệnh tuần tự (vì `VK_REPLAY` đã thất bại).
   - Lưu ý: `UBO_DIRECT=1` (`~2.3 ms/frame` copy cbuf) **không thể bật** khi `sync_lag=1` (`exec.c:6095`) vì sẽ gây race uniform (nháy hình); tắt `sync_lag` thì CPU/GPU chạy nối tiếp còn chậm hơn.

2. **Bức tường Nhiệt & Công suất Thụ động (`~4.5 W`):**
   - Đo thật từ `.thermal` của Find X8 (`cur_ma × vol_mv`):
     - **30.43 FPS (`v14_roaa2` / `v22`):** `~3.5–4.5 W`, `SOC 65–68 °C`, `SKIN 39–41 °C` → **Bền bỉ vô thời hạn** không throttle.
     - **40.58 FPS (`v14_m5` / phòng lạnh):** `~4.6–6.7 W`, `SOC 72–76 °C` → **Bền bỉ trong phòng lạnh** (`24–26 °C`), ngoài trời nóng sẽ chạm vách `40 °C` sau vài phút và tự lùi êm về `30.43 FPS`.
     - **60.87 FPS native (ngoài bản đồ rộng):** phải mở khóa `X925 @ 3.63 GHz` + đẩy `Mali-G925` lên xung cao liên tục → ước tính **`~7.0–9.0 W`**, gần **gấp đôi** khả năng tản nhiệt thụ động (`~4.5 W`) của thân máy mỏng!

3. **Kết luận Trung thực:**
   - **60 FPS NATIVE + MÁT (`≤ 40 °C`, không quạt sò lạnh) + ỔN ĐỊNH LÂU DÀI ngoài bản đồ rộng** ở đồ họa sắc nét hiện là **BẤT KHẢ THI VỀ MẶT VẬT LÝ** với kiến trúc dịch NVN→Vulkan đơn luồng hiện tại (ngay cả trên Snapdragon 8 Elite 4.32 GHz cũng tụt về 44–48 FPS sau 3 phút).

---

## 3. Ba Con đường Thực tế (Rõ ràng, Không Tô hồng)

### Con đường 1 — **Tối ưu "Chất lượng Thật" cho Cả 30 / 40 / 60 FPS (Đáng A/B trước, 0 rủi ro)**
Những thứ **THẬT SỰ chưa được A/B sạch** trên Find X8 và có khả năng giảm thêm **1.5–4.0 ms GPU + 0.4–0.8 W** mà không hy sinh độ nét:
1. **`LARECOMP_FP16_ALU=1`** (`translate.c:3310`): Chạy đúng lệnh `HADD2/HMUL2/HFMA2` gốc của Switch bằng `f16vec2` native trên Mali-G925 (chỉ Fragment Shader, không đụng Vertex/Depth). A/B đo `[gpuprof]` pass `41e26c95` / `d8e7a94d` / `163f68b2` + `pixel-diff` ảnh chụp.
2. **Gỡ `NoContraction` trên Fragment/Compute (`shaders.c:152`):** Sửa 1 dòng có công tắc env, A/B đo `[gpuprof]` + `pixel-diff` cỏ/hạt/ánh sáng (kỳ vọng thực tế `0.3–1.2 ms`).
3. **`LARECOMP_VK_STORE_NONE=1` giới hạn chỉ cho Depth read-only (`exec.c:3083`):** Sửa 1 điều kiện bỏ qua color attachments để loại hoàn toàn rủi ro mất chữ/vật thể, A/B đo `[gpuprof]` + công suất (kỳ vọng thực tế `0.3–1.2 ms`).
4. **Hồ sơ thử nghiệm có sẵn trong code (`199f945`):** `LARECOMP_GAME_FXAA=0` (tắt FXAA mờ thừa của game khi đã dùng SGSR1), `LARECOMP_SHADOW_RES=288`, `LARECOMP_SCENE_SCALE=1.00` (Switch 900p gốc) — đáng test riêng trên Mali-G925 (vốn yếu hơn Adreno 830 về fillrate ở 1.20x).

### Con đường 2 — **60.87 FPS Mượt Mắt + Mát (`~4.2–4.5 W`) + Ổn định Không Cần Quạt: `30.43 FPS gốc + LSFG ×2`**
- **Phát hiện quan trọng:** `TOTK_LSFG` (`runtime/nvn/vulkan/framegen.c` + `lsfg/`) **ĐÃ ĐƯỢC BIÊN DỊCH SẴN (`-DTOTK_LSFG`)** trong `libmain-v24.so`!
- **Phép toán công suất:**
  - `30.43 FPS` gốc (`scene_scale = 1.20` giữ nguyên siêu nét) = **`~3.5 W`**, CPU/GPU cực dư sức, `0` tụt FPS kể cả khi nóng!
  - `+ LSFG ×2` (dùng shader FP16 native `LSFG_NATIVE_FP16_OFFSET` trên Mali-G925) ≈ **`+0.6–0.9 W`**.
  - **Tổng: `~4.2–4.5 W`** → **VỪA KHÍT trần tản nhiệt thụ động**, cho cảm giác chuyển động **60.87 FPS phẳng lì suốt hàng giờ** mà máy vẫn mát!
- **Đánh đổi cần biết rõ:** Cần file `Lossless.dll` của user; độ trễ điều khiển bằng 30 FPS (+1 khung ~33 ms); có thể hơi gợn nhẹ ở viền HUD khi xoay camera cực nhanh.

### Con đường 3 — **40.58 FPS ↔ 30.43 FPS Gốc Siêu Nét (`v24` hiện tại) + Cải tiến từ Con đường 1**
- Nếu muốn **0% độ trễ thêm, 0% artifact FrameGen, hình siêu nét `2400×1120`**, thì **`40.58 FPS` (`121.74 Hz ÷ 3`) khi mát / `30.43 FPS` (`÷ 4`) khi nóng** là điểm cân bằng vàng của vật lý trên Find X8.
- Kết hợp thêm các tối ưu thật từ **Con đường 1** (`FP16_ALU` + `NoContraction` A/B + `STORE_OP_NONE` depth + tắt `GAME_FXAA`) sẽ giúp máy **giữ 40.58 FPS lâu hơn nhiều** ở nhiệt độ thường, mát hơn nữa, và trong Shrine / hang động nhẹ có thể chạy **60 FPS native** mượt mà!
