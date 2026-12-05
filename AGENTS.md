# AGENTS.md — Quy tắc làm việc cho mọi AI Agent trong `TOTKDroid`

## 1. Bắt buộc đọc Wiki trước khi tìm kiếm / thử nghiệm (Tiết kiệm token)
Trước khi reverse-engineer `main.bin`, tìm tối ưu Mali-G925/CPU, hoặc chạy benchmark:
1. **Đọc trước** [docs/FINDX8_WIKI.md](docs/FINDX8_WIKI.md) (đặc biệt **Mục 6** — bảng các tối ưu đã áp dụng, opt-in, và danh sách **DO NOT RETRY**) và [docs/FINDX8_60FPS_ROADMAP.md](docs/FINDX8_60FPS_ROADMAP.md).
2. Nếu đụng tới `UniformBlock` / memory pool / ring buffer của TOTK 1.4.3, đọc thêm [android/out/re/allocator_re.md](android/out/re/allocator_re.md).
3. **KHÔNG thử lại** các hướng đã bác bỏ (ví dụ: in-place 3-slot UBO ring patch, `VK_REPLAY=1`, `UBO_DIRECT_STATIC=1`, `VK_OPT_VS=1`, `VK_UBO_CACHE=1`, `MALI_VCACHE_WP=1`, `ROAA ncolor==6`, gộp G-buffer->Lighting bằng `local_read`, hay tối ưu shader `bcaf82b3fe3a4e1e` vốn chỉ là GPU idle bubble).

## 2. Bắt buộc cập nhật Wiki sau mỗi tối ưu / sửa lỗi / A/B test
Sau **mỗi** vòng sửa code, sửa lỗi đồ họa, phát hiện RE, hoặc benchmark (dù **giữ lại** hay **bỏ/revert**):
- Cập nhật ngay [docs/FINDX8_WIKI.md](docs/FINDX8_WIKI.md) với đầy đủ:
  - Phiên bản (`vXX`), file/địa chỉ hook (`main+0x...` hoặc hàm trong `runtime/`).
  - Kết quả đo thực tế trên OPPO Find X8 (`FPS`, `gpu/cpu ms`, `passes/draws`, `gcopy`, `RAM`, `SOC/SKIN/BAT`).
  - **Pros / Cons**, tác dụng phụ nếu có, và biến môi trường bật/tắt (`LARECOMP_*`).
  - Nếu thử nghiệm thất bại hoặc không làm: ghi rõ lý do vào mục **DO NOT RETRY** để phiên sau không tốn token lặp lại.

## 3. Chuẩn chất lượng hình ảnh & đồ họa
- **Giữ độ nét 100%:** KHÔNG âm thầm giảm chất lượng hình ảnh (`LARECOMP_GAME_FXAA=0`, `LARECOMP_SHADOW_RES=0`, `LARECOMP_VRS=0`, `LARECOMP_THERMAL_RES=0`). Các hook làm giảm shadow/far-plane trong `runtime/native.c` giữ ở trạng thái opt-in.
- Với TOTK 1.4.3, luôn ưu tiên hook native ARM64 (`runtime/native.c` kèm `guards[]`) nếu an toàn và sạch hơn trick ở tầng dịch Vulkan.

## 4. Kỷ luật Build, Deploy Hotlib, Nhiệt độ & Git
- Build nhanh: `ninja -C /home/ruri-meiko/TOTKDroid/android/totkrecompandroid/app/.cxx/Debug/25161n66/arm64-v8a main` + `llvm-strip` ra `android/out/libmain-vXX-native-mali9400.so`.
- Deploy hotlib qua `code_cache/hotlib/libmain.so` với `chmod 0555` và bắt buộc kiểm tra `MD5_MATCH`. Luôn dọn `/data/local/tmp/libmain.so`, `files/env.txt` và file tạm ở `/tmp/`.
- **Quyền ưu tiên cao nhất từ Chat:** Chỉ thị trực tiếp của người dùng trong chat có quyền cao nhất — **được phép ghi đè `files/totkrecompandroid.ini`**, đổi cấu hình trực tiếp, hoặc chạy `am force-stop` / `am start` ngay khi người dùng yêu cầu. Khi người dùng **không** yêu cầu trong chat, không tự ý sửa `files/totkrecompandroid.ini` hay `am force-stop` / `am start` lúc đang chơi.
- **Bảo vệ Save Game:** **Tuyệt đối không** sửa/xóa save game chính (`files/save/`) trừ khi người dùng chỉ định đích danh thao tác save đó trong chat.
- An toàn nhiệt khi benchmark: chỉ chạy khi `BAT < 42.5 °C && SKIN < 46.0 °C`; ngắt ngay nếu `BAT >= 43.0 °C || SKIN >= 47.0 °C`.
- **Git & Bản quyền:** Tuyệt đối không `git push` lên `origin` khi chưa được yêu cầu; tuyệt đối không commit dump game (`main.bin`, `main.nso`, RomFS, keys, save) lên Git.
