# CODEX_SWITCH_PLUS_VISUAL_QUALITY_AUDIT.md

**TOTK 1.4.3 · OPPO Find X8 · Mali-G925 MC12 r49p1 · 16 GB · OLED 2760×1256**

**Quyết định cho agent thực thi:** ưu tiên sửa phép thử thác và xác định các draw bị bỏ ở tháp. Thử `LARECOMP_BCN_ASTC=0` trên cùng hotlib để bảo toàn alpha BC3 và hai kênh BC5. Hồ sơ hình ảnh nên nhắm **2400×1120 → SGSR1 → 2760×1256**, với **AF 4× làm đối chứng, 8× là ứng viên, 16× chỉ bật khi A/B chứng minh có thêm chi tiết**. Giữ bias mip của game. Chưa có phép đo trên v90i chứng minh tổ hợp 1.20 + decode chính xác + AF 8× giữ được nhịp khung hình ở mọi cảnh.

## 1. Những gì ảnh và log thực sự xác nhận

| Phép kiểm | Kết quả trên Find X8 | Quyết định |
|---|---|---|
| Link trong menu, v90i `REVZ=0` | F2234–2236 giữ nguyên đường viền cánh tay và dây quấn. Hai pixel kề nhau trên mép trang bị chuyển màu ở f2235. Màu magenta ở ô thứ tư do detector tô. Đỉnh giảm từ **48 xuống 2 pixel**, cùng 97 khung menu ở mỗi lượt. | Menu đạt ngưỡng hiện hành. Giữ hai pixel làm mẫu kiểm bằng PNG gốc. Chưa có căn cứ quy chúng cho BC3, feedback hoặc shader của Link. |
| Tháp f7600 | Audit trước đếm 429 pixel ứng viên, 416 nằm trên **vải tháp**. Độ sáng vải giảm rồi hồi lại, vệt tối tiếp tục di chuyển ở các khung sau. Beacon xanh còn hiện. Log phát **4.222/4.222 draw**. JSON hiện tại ghi 0 sky pulse. | Gắn nhãn *vệt tối di chuyển trên vải*. Dùng clip này làm đối chứng âm cho detector chớp trời. Nguồn tạo vệt tối chưa xác định. |
| Tháp f5704–5705 | F5704 phát **4.892/4.928**, f5705 phát **5.051/5.096**. Riêng target guest `1600×896/3f` thiếu **35** và **41** draw. Chu kỳ present **63,5 và 83,7 ms**. Cửa sổ kết thúc ở f5707 có 76 compile, 102 ms chờ compile. | **FAIL toàn lượt v90i.** Dữ liệu chứng minh hình được dựng thiếu. Chưa định danh vật thể, shader hay pipeline gây từng skip. |
| Đảo trời ở `v90b_water` | PNG `fall.png` đủ **2760×1256** nhưng đang ở hội thoại Construct. F2283 có `cut=1`, `at=(448.9,1642.5,1312.2)`. Camera gameplay tham chiếu nhìn tới khoảng `(243.8,1404.0,1396.1)`, lệch khoảng **326 m**. | Sửa kết luận Wiki thành **UNOBSERVED đối với đảo và chân thác**. Kết quả quét hội thoại vẫn giữ được giá trị cho cảnh đã quay. |
| Icon vũ khí | v90i có **10/10** PNG đạt kiểm alpha. `Weapon_003.png` có **2.870 pixel alpha > 0**. | Đã xác nhận file sinh ra ở fixture này. Cần kiểm riêng ô hiển thị, Quick Switch, màu RGB và icon trắng/đen có alpha hợp lệ. |
| Độ nét | Hai lượt được cung cấp ghi **2000×896 → SGSR1 hardware + edge-direction → 2760×1256**. Video tháp là 1920×864. Mỗi ô của triplet chỉ còn 480×216. | Hai PNG đủ để phân loại sự kiện trên. Muốn chấm độ nét OLED, viền chữ hoặc ringing ở 1.20 phải lấy capture mới ở kích thước đầu ra. |

Không có P0 đã xác minh trong hai PNG. Lượt v90i còn có **540 khung quan sát ROI đường, đỉnh 5 pixel**, và **371 khung ROI cỏ, đỉnh 39 pixel**. Đây là hai mẫu âm có ích khi hiệu chỉnh detector. Cây nguồn được đọc ở `HEAD e138220` có thay đổi chưa commit. Thư mục lượt v90j lúc kiểm tra mới có `replay.txt` và `device.sh`, chưa có kết quả để thay thế v90i. [Loupe menu](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90i_tower_rz0/audit_pngs/menu_link_4x_loupe.png) · [Triplet tháp](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90i_tower_rz0/audit_pngs/sky_f7600_triplet.png) · [Audit v90i](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90i_tower_rz0/audit_video.json) · [Log f5704](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90i_tower_rz0/game.log:26066) · [PNG hội thoại](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90b_water/fall.png) · [Kết luận Wiki cần đính chính](/home/ruri-meiko/TOTKDroid/docs/FINDX8_WIKI.md:1120)

## 2. BC3/BC5 — lấy lại độ chính xác và tính giá bộ nhớ

### Hành vi của checkout hiện tại

`bcn_astc()` mặc định bật trên vendor ARM khi GPU hỗ trợ ASTC 4×4 UNORM và sRGB với các tính năng cần thiết. `bc1_astc()` là công tắc độc lập. Log v90i xác nhận cả hai đã bật. **Phép thử đầu tiên chỉ cần đổi một biến trước khi khởi động tiến trình.** Các hàm chọn format cache quyết định bằng biến `static`. [Chọn format BC](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/textures.c:230) · [Log thiết bị](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90i_tower_rz0/game.log:691)

| Nguồn guest | Mali hiện tại khi `BCN_ASTC=1` | Với `BCN_ASTC=0`, `BC1_ASTC=1` | Tải đích cho 16 texel đầy đủ |
|---|---|---|---|
| BC1 UNORM/sRGB | ASTC 4×4 tương ứng | ASTC 4×4 tương ứng | 16 → 16 B. BC1 nguồn là 8 B/block. |
| BC3 UNORM/sRGB | ASTC 4×4 tương ứng | RGBA8 UNORM/sRGB | **16 → 64 B**, tăng 48 B/block. |
| BC4 UNORM | ASTC 4×4 | R8 UNORM | **16 → 16 B**. Tránh thêm sai số với cùng payload cho block đầy. |
| BC5 UNORM | ASTC 4×4 | RG8 UNORM | **16 → 32 B**, tăng 16 B/block. |
| BC4/BC5 SNORM | R8/RG8 SNORM | R8/RG8 SNORM | Không đổi. Giữ đúng dấu của normal map. |

BC2/BC7 đã dùng RGBA8 thích hợp và BC6H dùng RGBA16F trên đường fallback. Để `LARECOMP_BC5_UNORM` **không tồn tại** trong môi trường. Nhánh xử lý NVN `0x4c` kiểm tra sự tồn tại của biến, nên ghi `=0` cũng đổi cách hiểu texture signed. Giữ đủ mip gốc trong lượt chất lượng. [Mapping guest](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/textures.c:115) · [Chọn mip đầu](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/textures.c:597)

**Sai số đã đo.** Probe lấy tối đa 4.096 block mỗi upload. So với decoder BC tham chiếu, BC3 linear có 244/244.576 texel đổi phía ngưỡng alpha 128, max alpha **25/255**. BC3 sRGB có **22.844/4.032.656**, khoảng **0,566%**, max alpha **45/255**. BC5 UNORM có max **21/255 ở R, 19/255 ở G**. Mẫu có thể chứa mip và tài nguyên nạp lại. Ngưỡng 128 minh họa sự đổi phía của phép cắt alpha. Muốn quy lỗi cho lá cây, icon hay tóc Link phải tìm đúng texture, sampler, shader và cutoff của draw đó. [Kết quả trên block lấy từ game](/home/ruri-meiko/TOTKDroid/android/out/pr5test/upstream-revz/real-errors.txt) · [Phương pháp lấy mẫu](/home/ruri-meiko/TOTKDroid/android/out/pr5test/upstream-revz/comment112.md:5)

“Decode chính xác” ở đây nghĩa là giữ kết quả của decoder BC tham chiếu vào format thích hợp, không thêm một lần lượng tử hóa ASTC. Với BC3 sRGB, RGB dùng view sRGB, alpha vẫn tuyến tính. Với BC5, kiểm từng kênh trước bước shader dựng lại normal Z. BC1 → ASTC vẫn là xấp xỉ màu. Bộ 100.000 block BC1 đã đo max RGB 2/255 ở chế độ bốn màu, 1/255 ở chế độ ba màu, không đổi alpha trong mẫu. Dùng `BC1_ASTC=0` cho lượt đối chứng texture cần so tuyệt đối, giữ BC1 → ASTC trong ứng viên chơi. [Đối chứng BC1](/home/ruri-meiko/TOTKDroid/android/out/pr5test/native60/bc1-host.txt)

### Tính RAM, staging và băng thông

Với mỗi mip `w×h`, `B = ceil(w/4) × ceil(h/4)`. Cộng riêng từng mip, layer, mặt cubemap và lát Z. ASTC đích dùng `16B` byte. Payload logic của ảnh plain là `w*h*bpp`. **Staging của backend hiện tại** dùng `16*B*bpp`, vì decoder ghi đủ hàng block trước khi `VkBufferImageCopy` kẹp extent. Hai con số khác nhau ở mip đuôi và kích thước lẻ. Allocation thực còn phụ thuộc tiling, alignment và allocator. [bc_upload_blocks](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/textures.c:855)

```python
def bc_budget(w, h, depth, layers, levels, plain_bpp):
    """Byte ASTC resident logic, plain resident logic, plain staging cho một upload đủ mip."""
    astc = plain = staging = 0
    for level in range(levels):
        x, y, z = (max(1, n >> level) for n in (w, h, depth))
        blocks = ((x + 3) // 4) * ((y + 3) // 4) * z * layers
        astc += blocks * 16
        plain += x * y * z * layers * plain_bpp
        staging += blocks * 16 * plain_bpp
    return astc, plain, staging
```

- **Một ảnh 1024², mip 0** dùng 1 MiB ở ASTC4×4, 4 MiB ở RGBA8, 2 MiB ở RG8. Đủ mip 2D xấp xỉ **1,33 / 5,33 / 2,67 MiB**. Một ảnh BC3 như vậy tăng khoảng 4 MiB resident, một ảnh BC5 tăng khoảng 1,33 MiB.
- **Ví dụ working set**, nếu các mip đang resident chiếm 128 MiB ASTC của BC3 và 64 MiB ASTC của BC5, phần tăng xấp xỉ `3×128 + 1×64 = 448 MiB`. Nếu chỉ nạp lại 32 MiB BC3 và 16 MiB BC5 trong 2 giây, staging tăng khoảng `3×32 + 16 = 112 MiB/2s`, tức **56 MiB/s**. Đây là hai ví dụ tính toán. Đọc texture khi shading còn phụ thuộc cache, mip, AF, locality và driver.
- **16 GB là RAM chia sẻ với Android.** Log BDA ghi vùng guest 2.176 MB. Cửa sổ tháp f5707 ghi `gpu mem 2201MB` và `upload 146.7MB/2s`. Không cộng máy móc RSS, vùng BDA và `gpu mem` thành “VRAM đã dùng”. Wiki v46 ghi bật nhóm transcode giúp upload tổng **295 → 164 MB/2s**, GPU memory **2.464 → 2.083 MB**. Số này gộp nhiều format, cảnh và cache khác, không suy ra tắt riêng BC3/5 sẽ tốn đúng 381 MB. [Heap trong log](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90i_tower_rz0/game.log:32) · [Cửa sổ f5707](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90i_tower_rz0/game.log:26078) · [Số đo v46](/home/ruri-meiko/TOTKDroid/docs/FINDX8_WIKI.md:213)
- **Đo trước khi đổi mặc định.** Mở rộng `texture_trace_record()` theo `source VkFormat`, format đích, mip/layer, byte staging và CPU decode. Đếm resident theo allocation đang sống, tách cache, ảnh retired đang chờ fence và peak transient. Lấy `MemAvailable`, RSS/PSS, số VMA, Vulkan heap usage/budget nếu driver cung cấp, cache hit/evict, upload MiB/s, GPU ms và P99 lúc streaming. Trên cấu hình RAM lớn, mã pressure hiện kiểm VMA ≥48.000, `MemAvailable <650 MiB` hoặc RSS ≥11.500 MiB. Đây là ngưỡng can thiệp; cần đo khoảng trống trước khi chạm ngưỡng. [Trace upload](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/textures.c:1583) · [Điều kiện pressure](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:6207) · [Vulkan memory budget]‌(https://docs.vulkan.org/refpages/latest/refpages/source/VkPhysicalDeviceMemoryBudgetPropertiesEXT.html)

**Thay đổi đề xuất sau A/B.** Nếu bộ nhớ và frametime đạt tiêu chí mục 7, chọn mặc định decode tham chiếu cho nhóm BCn trên Find X8 bằng cách đổi default trong `bcn_astc()`, giữ override rõ ràng và công tắc BC1 riêng. Chính sách theo format này hoạt động ngay cả khi cùng một texture được dùng bởi nhiều material. Cho tới khi có số đo, dùng `BCN_ASTC=0` làm hồ sơ chất lượng có thể chọn. Khi kiểm code phải đi qua tạo image, upload đầy đủ, `WriteTexels` từng vùng, chọn view UNORM/sRGB, cache tái sử dụng và BC4 volume sinh bởi GPU khi fast travel. Test host so từng byte với `bcdec`, thêm mip 1×1, ảnh lẻ, array/cube và signed endpoints. Đặc biệt test alpha hai phía của cutoff thực. Test encoder hiện tại ở một số nhánh chỉ fail vì block bất hợp lệ, có thể PASS dù giá trị texel sai. [Test BCn](/home/ruri-meiko/TOTKDroid/tools/test_bcn_astc.c:178) · [View cho BC đã decode](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/textures.c:2980) · [BC4 dissolve](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/textures.c:3353)

## 3. Reversed-Z, bóng và các nguy cơ trong renderer

**Giữ ứng viên `LARECOMP_REVZ=1,LARECOMP_NEAR_MIN=0`.** Với near `n`, far `f` và khoảng cách camera `z`, depth reverse phối cảnh lý tưởng là `n*(f/z - 1)/(f-n)`. Near ánh xạ tới 1, far tới 0. D32 float dành độ phân giải hữu ích hơn cho vật ở xa. Nếu clip Z và W đã làm tròn riêng thành gần cùng một số, việc trừ sau cùng vẫn có thể mất thông tin. `reverse_affine_body()` nhận diện hai hàng ma trận đã chứng minh dùng cùng đầu vào và cho phép tính từ `(rowW-rowZ)/2`; các shader ngoài mẫu dùng đường fallback. Giữ offset clip của guest và vertex được ghim ở far plane. [Translator](/home/ruri-meiko/TOTKDroid/runtime/nvn/maxwell/translate.c:3370) · [Xuất clip Z](/home/ruri-meiko/TOTKDroid/runtime/nvn/maxwell/translate.c:3740) · [Phân tích độ chính xác depth]‌(https://developer.nvidia.com/blog/visualizing-depth-precision/)

| Nguy cơ | Việc cần kiểm trên đúng draw | Điều kiện xử lý |
|---|---|---|
| D32 bị đọc sai chiều | Theo dõi NVN `0x34` từ lần dùng đầu, kể cả target downsample nhỏ. Kiểm clear, viewport range, LESS↔GREATER, LEQUAL↔GEQUAL, EQUAL, dấu bias, `gl_FragCoord.z`, `gl_FragDepth`, raw sample và gather ở VS/FS/CS. | Test đã biết kết quả cho near, middle, far, depth range con, copy/alias và partial overwrite. Mọi `[revz] WARN` về compare sampler hoặc copy giữa hai quy ước phải được gắn với resource và frame. |
| Shadow cascade và material-ID | D16 guest shadow và material-ID giữ quy ước forward. Một số D16 toàn cảnh có backing D32F để biểu diễn lớp material chính xác. Phân loại theo guest format và nội dung, không suy từ host format. Kiểm PCF, compare reference, wrap/border của từng cascade và EQUAL ở lighting. | Quay tường đá, bóng lá gần/xa, chân cây qua ranh cascade, lúc lia camera và mở scope. Giữ `SHADOW_RES=0`, cull/stagger/split ép ngoài cấu hình chất lượng đều tắt. `SHADOW_QUALITY=0` dùng riêng để lấy đối chứng co động của game với floor 896 trong hồ sơ nâng chất lượng. |
| Bọt nước và đảo bị mất | Tách lớp bọt sát hồ khỏi silhouette đảo giữa mây. V89i → v89k đã có cặp đúng pose, near **0,10 m**, đủ draw, vách khớp **0,947**. Bọt từ **5/26 khung, đỉnh 21,83% ROI** xuống **0/26, đỉnh 0,08%**. Đảo f2283 là sự kiện khác. | Bọt phải còn nhìn thấy, có tương phản và bị vách che đúng. Với đảo, theo dõi đường biên hình học và số draw của pass. Giữ near gốc. `REVZ_KEEP_NEAR=1,NEAR_MIN=1.50` chỉ dùng cho đối chứng độ nhạy đã biết nếu cần phân biệt lỗi mới. Near 1,50 m có thể cắt mặt Link, vũ khí và camera sát tường. |
| Foliage alpha và A2C | Ghi alpha sau sampling, shader discard/cutoff, `k.a2c`, `pass_samples`, depth write và resolve. Phân biệt cutout từng fragment, phủ mẫu MSAA và blend trong suốt. | Cùng bụi lá, camera tĩnh, lia chậm, nắng ngược, bóng đổ lên đất. So cả silhouette và bóng lá với `BCN_ASTC=0/1`, sau đó mới tách AF hoặc REVZ. Với target một sample, diện tích ROI không đo được mẫu phủ MSAA nhiều mức. |
| Draw bị bỏ trong lúc compile | Tại `skip_note("shader")` và `skip_note("pipeline")`, ghi một dòng cho mỗi key mới gồm stamp, VS/FS hash, pipeline key, target, reason, trạng thái job, AOT hit/miss và thời điểm ready. Đối chiếu `sub/iss` từng target. | Ưu tiên prewarm đúng biến thể đã thấy hoặc sửa khóa/invalidation nếu trace chứng minh cache miss giả. Đo lại cold và warm. `PIPE_WAIT_MS` hiện mặc định 12 ms dùng chung mỗi frame trên G925. Nâng thời gian chờ toàn cục có thể đổi draw thiếu thành hitch dài. |
| Feedback cùng attachment | `subpassLoad` chỉ tương đương khi đọc đúng pixel hiện hành, đúng view/layer/mip, single-sample và điều kiện viewport thỏa mãn. Lấy mẫu hàng xóm, LOD khác hoặc qua swizzle cần đường đọc phù hợp. Theo dõi write mask, pass break, snapshot generation, barrier producer→consumer và staging lifetime. | Kiểm chuyển `in-place → copy → in-place`, DS/MRT, scale 1.00/1.20 và ảnh đổi view. Chính sách v90j trong cây hiện tại giới hạn copy mặc định hẹp hơn v90i. Cần đo lại **cả** speckle menu, skip và frametime trước khi chấp nhận. |

Nguồn thực thi cho các phép kiểm trên nằm ở [phân loại depth](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:9077), [copy depth](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:18580), [D16 backing](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/textures.c:654), [near hook `main+0x628c20`](/home/ruri-meiko/TOTKDroid/runtime/native.c:728), [cặp góc thác đã đo](/home/ruri-meiko/TOTKDroid/docs/FINDX8_WIKI.md:1062), [alpha-to-coverage](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:6533), [ngân sách chờ pipeline](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:2987) và [chính sách snapshot](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/feedback_policy.h:20).

### Ba nhánh kiểm tra dễ bỏ sót

1. **Sampler fallback đã thực sự xảy ra.** V90i ghi `format 77 (nvn 0x12, 500x400) has no linear filtering` rồi chuyển nearest. NVN `0x12` ở đây là `R16G16_UNORM`. Đây là chênh lệch ngữ nghĩa đáng truy vết. Ghi texture/view ID, sampler guest, shader và pass sử dụng. Nếu guest yêu cầu linear và phép so chứng minh banding, thử nội suy thủ công cho đúng thao tác 2D hoặc format filterable đủ chính xác. Test wrap, border, mip và rounding trước khi áp dụng. [Log fallback](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90i_tower_rz0/game.log:747) · [Đường chọn nearest](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/textures.c:3464)
2. **Maxwell → GLSL → SPIR-V.** Với shader đầu tiên cho output sai, test fixture cho thứ tự bốn lane gather, component, signed offset, explicit gradients/LOD, array layer, compare reference, `flat`/`noperspective`, discard, packed-half, NaN và depth output. V90i ghi `fp16_alu=1` cho half-op gốc. Dùng cùng input cho hai biến thể và so buffer số trước lighting. Một điểm cụ thể để test trên host là cache SPIR-V ở chế độ Frag/CS không tối ưu. Mã tạo hash chỉ phân biệt `use_nc` trong một nhánh có `optimized`, còn bước thêm `NoContraction` phụ thuộc `use_nc`. So cold/warm khi đổi `VK_FRAG_NC`, disassemble module và sửa cache key nếu xác nhận đụng khóa. [Gather và depth remap](/home/ruri-meiko/TOTKDroid/runtime/nvn/maxwell/translate.c:603) · [Texture gradients](/home/ruri-meiko/TOTKDroid/runtime/nvn/maxwell/translate.c:1062) · [Material depth](/home/ruri-meiko/TOTKDroid/runtime/nvn/maxwell/translate.c:3676) · [Cache shaderc](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/shaders.c:152)
3. **sRGB/HDR và banding.** Log upscale dùng format Vulkan **122**, `B10G11R11_UFLOAT_PACK32`. Shader SGSR giữ sáng trên 1, bảo toàn alpha khi format có alpha, dùng green gather và giới hạn delta sharpen. Swapchain Android ưu tiên BGRA8 UNORM với `SRGB_NONLINEAR`; kiểm format/colorspace thực chọn trước khi nhận định. Thu ROI trời sương, cửa hang, đèn Shrine và Gloom ở ba điểm: attachment float trước tone map, sau composite, PNG cuối. Kiểm NaN/Inf, histogram sáng tối, clip highlight, ứng dụng transfer RGB đúng một lần và alpha tuyến tính. PNG SDR có thể che sai số float >1. Khả năng HDR của OLED tự nó chưa xác nhận game xuất HDR10. [Shader SGSR1](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/shaders.c:669) · [Chọn swapchain](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/device.c:1292) · [Giới hạn PNG debug](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:19137)

Khi thật sự bắt được pixel sai, đọc **ROI nhỏ sau ranh giới pass tự nhiên**, chờ fence sau đoạn đo. Lần theo texture đầu vào → G-buffer/material-ID → shadow/lighting → transparent/fog → upscale → HUD/present. Giữ stamp và số draw ở từng bước. Nếu probe làm tách pass hoặc phát thiếu draw, đánh dấu lượt chẩn đoán bị nhiễu. Cách này đã phân biệt được bọt mất do depth compare với lỗi lighting ở các lượt lịch sử. [Đối chứng probe chân thác](/home/ruri-meiko/TOTKDroid/docs/FINDX8_WIKI.md:1022)

## 4. Hồ sơ sắc nét trên OLED

| Thông số | `scene_scale=1.00` | `scene_scale=1.20` |
|---|---:|---:|
| Scale sau snap X/Y trên target guest `1600×896` | 1,25 × 1,00 | 1,50 × 1,25 |
| Kích thước scene | 2000×896 | 2400×1120 |
| Mẫu scene mỗi khung | 1.792.000 | **2.688.000**, tăng **50%** |
| Tỷ lệ mẫu scene / 3.466.560 pixel đầu ra | 51,69% | 77,54% |
| Hệ số SGSR ra panel, X/Y | 1,380 / 1,402 | **1,150 / 1,121** |
| Thêm payload của một attachment scene 4 B/pixel | — | **3,42 MiB** mỗi ảnh toàn kích thước |

Đường dẫn đúng trong checkout là **`runtime/nvn/output_scale.c`**. `shape=(2760/1256)/(16/9)=1,23607`. Hai trục snap riêng theo bước 0,25 để các target trong chuỗi scene và phép lấy mẫu theo ô còn khớp nhau. Giữ `SCENE_SNAP=1`, `aspect=unlocked`, output ở kích thước màn hình và `resolution=1x`. Dùng `LARECOMP_SCALE` cho A/B. Kiểm **dòng `[post] scene …`** sau khi khởi động để phát hiện output cap, override X/Y hoặc notch nhiệt ngoài ý muốn. Ở 1.00, phần lớn độ rộng thêm so với bố cục docked phục vụ góc nhìn rộng. Ở 1.20, chiều cao scene thực tăng từ 896 lên 1120. Đây là lợi ích lấy mẫu có thể kiểm ở cùng góc nhìn trung tâm. [Tính và snap scale](/home/ruri-meiko/TOTKDroid/runtime/nvn/output_scale.c:122) · [Upscale scene](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:19037)

**AF.** `make_sampler()` mặc định **4×** trên G925. Sàn nâng chỉ áp khi guest đã có `max_aniso > 1`, `min_filter >= 3` và `!compare_mode`, sau đó kẹp theo giới hạn thiết bị và 16. Tài liệu đầu Wiki ghi mục tiêu 8×, nhưng lịch sử v18 ghi hạ 8× xuống 4× vì shimmer địa hình xa. Chạy **4 → 8 → 16** với cùng góc nhìn mặt đường xiên, mái ngói, chữ trên biển xa và lia camera tốc độ cố định. Chọn 8× nếu đọc rõ chi tiết hơn 4× mà năng lượng nhấp nháy theo thời gian và GPU P95 đạt tiêu chí. Chỉ giữ 16× nếu thắng cả phép so với 8×. Giữ sampler sky/LUT, shadow compare, HUD và các sampler point theo guest. [Điều kiện AF thực tế](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/textures.c:3513) · [Lịch sử shimmer và vòng trời](/home/ruri-meiko/TOTKDroid/docs/FINDX8_WIKI.md:123)

**Mip bias.** Giữ `si.mipLodBias = d->lod_bias` làm mặc định. Cùng hình học và camera, tăng scene từ 2000×896 lên 2400×1120 đã làm implicit LOD chi tiết hơn khoảng **0,263 mip theo X, 0,322 theo Y** tùy hướng footprint. Cộng một bias âm giống vậy lần nữa dễ đẩy cây và dây cáp vào alias. Nếu muốn thử bù cho phần upscale còn lại tới panel, độ lệch lý thuyết `log2(scene_axis/output_axis)` là **−0,465/−0,487** tại 1.00 và **−0,202/−0,165** tại 1.20. Đó là biên tham khảo cho thí nghiệm, không phải bias toàn game. Chỉ thử sau khi xác nhận vật liệu thiếu chi tiết, ví dụ `−0,125` rồi `−0,25` trên texture vật liệu có mip, đường **implicit LOD**. Với sampler dùng chung nhiều loại draw, tạo biến thể có khóa đầy đủ. Giữ nguyên explicit LOD/gradient, fetch, PCF, LUT, normal/cutout nhạy alias và UI trong lượt đó. [Sampler của backend](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/textures.c:3509) · [Quy tắc sampling Vulkan]‌(https://docs.vulkan.org/spec/latest/chapters/textures.html)

**AA và Link.** Hồ sơ đầu dùng `antialias=off`, `GAME_FXAA=0`, `SCENE_FXAA=0`, SGSR1 hardware + edge-direction. Nhánh hiện tại dùng `EdgeSharpness=1.35`, `EdgeThreshold=14/255`. Với dây cáp hoặc tán lá bị shimmer đã xác minh, thử riêng `SCENE_FXAA=1`. Mã chỉ chạy pass này **trước SGSR**, khi dùng SGSR1 và AA cuối khung đang off. FXAA/SMAA ở `post_process()` tác động lên cả composite, gồm HUD. Đối với Link, xác định kích thước target dựng nhân vật trong menu và đường composite riêng. Chụp cùng pose ba khung ở kích thước gốc, so vải, dây quấn và viền vũ khí, đánh giá cả độ rộng mép lẫn chroma. Hai pixel residual chưa đủ lý do để thêm blur hoặc sharpen toàn menu. [FXAA scene](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:19074) · [AA sau composite](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:18955)

**Phép chứng minh “nét hơn Switch docked”.** Chụp PNG 2760×1256 của cả hai scale ở cùng pose, FOV dọc, thời tiết và pha animation. Lấy thêm capture docked cùng phiên bản và cảnh, ở aspect gốc, rồi đăng ký **vùng nhìn chung**. Đo mép xiên qua bề rộng chuyển tiếp 10–90%, overshoot/undershoot quanh mép, khả năng phân giải hai dây hoặc hai nét chữ gần nhau, và độ biến thiên khi lia máy. Xem ảnh ở tỷ lệ 1:1. Ghi riêng HUD và scene. Nếu thiếu capture Switch, kết luận có thể là “1.20 phân giải thêm chi tiết so với 1.00 trên Find X8”. Để kết luận màu và độ sáng thực trên OLED, cần thêm quan sát trên panel với cùng chế độ hiển thị.

## 5. Sửa `visual-water` trước khi nghiệm thu

Checkout đã ưu tiên save trong `water-vantage-name.txt`, tránh tên save hội thoại đã biết, kiểm marker replay, PNG và pose. Điểm yếu còn lại là `_check_water_waterfall_pose()` chỉ cần **một** camera `cut=0` trong f2240–2320 có **eye cách mốc ≤120 m**. Phép này bỏ qua hướng mắt, FOV, độ phủ đảo và toàn bộ cửa sổ chân thác. `compare-video` vẫn có thể xuất clip khi hai góc lệch lớn. [Chọn save và kiểm pose](/home/ruri-meiko/TOTKDroid/tools/findx8_autotest.py:4449) · [Camera thác tham chiếu](/home/ruri-meiko/TOTKDroid/android/out/pr5test/native60/water89k_matched/game.log:8605)

1. **Khóa fixture.** Chỉ định `--save v89_water_pad_1796348689`. Ghi hash save nguồn, replay, MD5 hotlib và phiên bản translator vào manifest. Chạy trên bản sao scratch, xác nhận world spawn và camera ở mép đảo trước khi phát chuỗi rơi. Nếu archive save thiếu hoặc đang ở Construct, trả `UNOBSERVED_WRONG_SCENE` trước khi chấm hình.
2. **Dẫn replay theo camera tham chiếu.** Dùng `water-dive-input.txt` và pose từ `water89k_matched/game.log`, ghép theo offset từ **replay origin thật**. Trace v1 có sáu cột. Ghi bản v2 dạng `ms buttons lx ly rx ry world_step at_x at_y at_z dir_x dir_y dir_z`, với `world_step` hợp lệ hoặc 0, rồi bật `LARECOMP_INPUT_GUIDE=1`. `guide_sticks()` hiệu chỉnh cần analog. Vẫn phải kiểm pose thu được. Lọc camera giả `pos=(0,0,10)`, ghép camera thật theo vai trò, FOV và tính liên tục giữa các frame. [Điều khiển replay](/home/ruri-meiko/TOTKDroid/runtime/hle/input.c:437)
3. **Chấm riêng hai sự kiện.** Với bọt, lấy 26 tâm khung tương ứng f2159–2184 cùng hai khung lân cận, căn theo pose độc lập với độ sáng bọt. Đăng ký vách theo mẫu đã có, yêu cầu score ≥0,83, ROI bọt và ROI đá đều hiện. Với đảo, lấy chuỗi quanh f2283 và đăng ký trên **mốc ổn định bên cạnh đảo**. So silhouette và sự hiện diện của đảo ở từng khung. Nếu dùng chính đảo làm mốc đăng ký, một đảo biến mất thật dễ bị phân loại nhầm thành “sai pose”. [Đăng ký vách và phép đo xung](/home/ruri-meiko/TOTKDroid/android/out/pr5test/native60/pose-water-track.py:18)
4. **Ghi camera, video và JSON cùng điều kiện.** Với đảo, bắt đầu bằng tolerance **≤1 m ở điểm ngắm, ≤3° ở hướng nhìn**, FOV đúng vai trò camera, `cut=0`, không hội thoại, đủ stamp và thấy các mốc chung. Với bọt đang rơi, kiểm độ lệch trên **toàn quỹ đạo 26 khung**, score vách, optical-flow inliers và khả năng nhìn thấy bọt. Ghi sai số tối đa/trung vị. Kết quả quá tolerance trở thành `UNOBSERVED`; thu lại tuyến thay vì chọn frame có màu giống nhất.
5. **Giữ bằng chứng về draw thiếu.** Nếu đúng pose và đảo mất cùng các draw bị bỏ, trả `FAIL_RENDER` và lưu nguyên triplet/log. Khi đánh giá **thuật toán depth** ở bọt, dùng lượt đủ draw để cô lập nguyên nhân. Chạy `v90b_water` qua oracle mới phải cho `UNOBSERVED`. Chạy `water89k_matched` phải nhận đúng vách, thấy bọt ổn định, đồng thời vẫn bắt được sự kiện đảo trong cửa sổ riêng. `fall.png` do polling chỉ mang nghĩa checkpoint; dùng stamp pixel để xác định frame thực.

```python
# Logic cần tích hợp vào JSON của visual-water, audit-video và compare-video.
def verdict(evidence):
    if not evidence.fixture_ok or not evidence.pose_ok or not evidence.stamps_complete:
        return "UNOBSERVED"
    if not evidence.control_landmarks_visible:
        return "UNOBSERVED"
    if evidence.missing_expected_draws or evidence.confirmed_visual_defect:
        return "FAIL_RENDER"
    if not evidence.required_roi_evaluated:
        return "UNOBSERVED"
    return "PASS"
```

Ghi riêng `foam_verdict`, `island_verdict`, mẫu số frame quan sát được, khoảng stamp thiếu, camera match, draw thiếu và đường dẫn PNG/video. Chỉ nhận PASS toàn fixture khi cả hai sự kiện đều PASS.

## 6. Ma trận xác minh cho các vùng còn lại

| Cảnh phải trực tiếp quan sát | Thao tác và ROI | Oracle |
|---|---|---|
| Overworld / tháp | Replay đường giữa hai đuốc f4664, cỏ f7662–7663, vải f7600 và đoạn f5704–5705. Giữ ≥10 khung đúng pose cho mỗi ROI đường/cỏ. | Dùng `tower89l_guidedforward` làm mẫu dương đường/cỏ, v90i làm mẫu âm tương ứng. Mốc lịch sử là 3.383 pixel đường và 1.508 pixel cỏ ở kích thước audit. Không gọi phần trên 36% ảnh là “bầu trời thật”. |
| Sky / RoA | Đứng ở mép đảo, lia ngang dây và lá, nhảy qua mây, rơi trước đảo, chạm hồ. Thêm đoạn đứng yên rồi lia chậm dưới nắng. | Đường viền đảo liên tục trừ occlusion thực, mây che theo thời gian, bọt/đá đúng thứ tự, cáp và lá còn chi tiết khi camera dừng. Kiểm riêng bóng tại chỗ tiếp giáp. |
| **Depths #128** | Đi **Iyasus Root → Oniogio Root**, rời khu vực rồi quay lại. Làm một lượt cache lạnh, hai lượt nóng, trong đó có lượt không screenrecord. Giữ capture theo mốc terrain và lightroot trên đúng backend BDA. | Báo cáo upstream tái hiện cả ba lượt trên **Redmi K80 Ultra, copy mode**; mảng lỗi đổi vị trí, màu đỏ Gloom thuộc art của game. So terrain, fog, blend/stencil và thứ tự transparent ở pass đầu sai. Không đóng lỗi chỉ vì hết log upload miss. Map chuyển sang layer Depths không thay cho hành trình dưới lòng đất. [Báo cáo tái hiện #128](https://github.com/mamcjr/TOTKDroid/issues/128#issuecomment-7337601250) |
| Shrine / Cave | Vào Shrine từ ngoài trời, nhìn vách chắn ánh sáng, quay qua đèn, vật kim loại, nước và cửa ra. Trong hang đi từ tối tới sáng, áp sát tường rồi xoay về Link. | Không xuất hiện rò sáng qua vách, bước sáng cố định theo tile, bóng nhảy cascade hoặc đầu/vũ khí bị near clip. So gradient trước/sau tone map và kiểm D16 material-ID ở pass đầu sai. |
| Menu / Icons | Mở túi lần đầu sau load, mở lại, mở Quick Switch, đổi món, tạo một fused weapon mới trong scratch. Giữ riêng ca icon cũ đã lưu trắng và icon mới sinh. Quay Link đứng yên rồi xoay. | Với fixture tháp, kiểm danh sách tên mong đợi, kích thước 144² của icon tham chiếu, alpha, RGB trong silhouette, vị trí ô và thời gian hiện đủ lưới. `Weapon_003` tham chiếu 2.870 pixel, gate hiện ≥2.800. Test icon đen đặc có alpha hợp lệ phải bị phát hiện. Kiểm ảnh lưu và ô trên màn ở cả hai lần mở. [Oracle alpha hiện tại](/home/ruri-meiko/TOTKDroid/tools/findx8_autotest.py:1899) |
| HUD / Map / Scope / Cutscene | Boot riêng 16:9 và `aspect=unlocked`. Thử HUD với touch controls hiện/ẩn, trước/sau mở map, zoom/pan cả ba layer, pin sát mép, scope từng nấc, mở/đóng nhanh, thoại, phim prerender và cutscene realtime. | Ở 2760×1256, khung 16:9 cùng chiều cao rộng khoảng 2.233 px, còn khoảng 264 px mỗi bên. Camera gameplay mở rộng FOV ngang; reticle tròn, pin đúng điểm thế giới, scissor khớp pane. So vector glyph→shadow của clock #138, forecast và minimap ở cả hai chế độ touch. Phim prerender giữ tỷ lệ gốc, phụ đề đủ nét và không bị cắt. Kiểm shadow trong hai dải mới lộ ra ở rìa màn hình. [Hook aspect](/home/ruri-meiko/TOTKDroid/runtime/hle/widescreen.c:104) · [Anchor minimap](/home/ruri-meiko/TOTKDroid/runtime/hle/widescreen.c:209) · [Movie và scope](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:10165) |

**Kỷ luật detector.** Giải mã video VFR tuần tự, lưu `part + PTS + frame_stamp`, không nội suy qua stamp thiếu hoặc nối hai part thành một triplet giả. Giữ PNG nguồn và mask riêng. Với cảnh chuyển động, đăng ký theo mốc tĩnh rồi kiểm flow, exposure, HUD, occlusion và thời gian tồn tại. Có cả detector xung 1–3 frame **và** đối chứng theo ảnh chuẩn cho lỗi kéo dài như terrain sai màu hay icon đen. Detector chỉ so hai khung kề sẽ bỏ sót lỗi kéo dài nhiều giây.

Hiệu chuẩn bằng mẫu dương thật và mẫu âm thật, sau đó thêm fixture có lỗi chủ động ở **bản sao ảnh host**: mất đảo một khung, mảng đường hai khung, icon đen còn alpha, sai gamma kéo dài và một stamp bị thiếu. Dành một tập clip chưa dùng chọn threshold để nghiệm thu. Báo số TP/FP/FN trên từng loại lỗi, số vùng thực sự quan sát được và danh sách cần người xem. Không có detector nào chứng minh tuyệt đối không còn false positive/negative ngoài tập đã kiểm. Giữ trạng thái **UNOBSERVED** là điều kiện quan trọng nhất để agent không đổi “thiếu bằng chứng” thành PASS.

## 7. Trình tự chạy và tiêu chí phát hành

**Bước 1 — Host.** Chạy suite hiện có và lưu báo cáo vào thư mục lượt mới. Xác nhận bộ dữ liệu lịch sử vẫn phân biệt đúng lỗi thật, vải tháp và hội thoại. Bổ sung test decode chính xác, audit sai pose, icon đen và cache shader nêu trên. `audit-video` trên v90i được kỳ vọng trả FAIL vì draw thiếu.

```bash
qa=tools/findx8_autotest.py
python3 "$qa" host --strict --all
python3 tools/test_revz_vertex.py
python3 "$qa" audit-video android/out/autotest/v90i_tower_rz0 --expect-menu
```

**Bước 2 — Cho harness nhận đúng cờ chất lượng.** `_ALLOWED_EXTRA_ENV` có `LARECOMP_SCALE` nhưng hiện chưa có `BCN_ASTC`, `BC1_ASTC`, `MIN_ANISO`, `SCENE_FXAA` và `TEXTURE_TRACE`. Thêm các tên đầy đủ cần dùng, xác thực boolean hoặc giá trị AF của ma trận, giữ kiểm tra key/path hiện có. In profile thực tế ngay sau khi tạo image/sampler đầu tiên. Đọc lại `game.log` để xác nhận format, AF, kích thước scene, SGSR, REVZ và backend. Host env đơn thuần không đặt các biến này vào Android Activity. [Allowlist của harness](/home/ruri-meiko/TOTKDroid/tools/findx8_autotest.py:1724)

**Bước 3 — Chạy hình trên cáp USB** sau khi oracle nước đã sửa, hotlib đã build và app đang dừng cho phiên QA. Mỗi lệnh dùng thư mục kết quả riêng. `LIB` là đường dẫn hotlib ứng viên đã strip. Dùng `visual-tower` cả hai chế độ depth, chạy `visual-water` với guided replay đã tích hợp ở bước 5 và kiểm marker kích hoạt guide trong log.

```bash
qa=tools/findx8_autotest.py
: "${LIB:?Cần đường dẫn hotlib ứng viên đã strip}"
quality='LARECOMP_SCALE=1.20,LARECOMP_BCN_ASTC=0,LARECOMP_BC1_ASTC=1,LARECOMP_MIN_ANISO=4,LARECOMP_SCENE_FXAA=0'

for rz in 0 1; do
    python3 "$qa" visual-tower --hotlib "$LIB" --cool-wait \
        --save v89_hn_surface_1796348838 --variant guidedforward \
        --revz "$rz" --extra-env "$quality" || break
done

python3 "$qa" visual-water --hotlib "$LIB" --cool-wait \
    --save v89_water_pad_1796348689 --revz 1 --extra-env "$quality"

python3 "$qa" visual-roa --hotlib "$LIB" --cool-wait \
    --save roa_scene --revz 1 --fps-mode 1 --extra-env "$quality"
```

Thêm fixture hành trình cho Depths, Shrine và Cave theo mẫu scratch của `visual-water`; CLI hiện chưa có `visual-depths`. Mỗi fixture cần save đối chứng, replay hoặc thao tác có checkpoint, camera tham chiếu, landmark và oracle riê‌ng. Nếu lượt tower đầu FAIL, giữ bằng chứng và vẫn thu các cảnh độc lập còn lại sau khi xác nhận đây là lỗi hình chứ không phải thermal abort.

**Bước 4 — A/B từng biến.** Bắt đầu ở `1.00 / BCn ASTC on / AF4 / scene FXAA off`. Lần lượt đổi BCn off; `1.00 → 1.20`; AF `4 → 8 → 16`; cuối cùng mới thử scene FXAA hoặc bias có phạm vi. Với mỗi quyết định phát hành, chạy **A–B–B–A** cùng save, hotlib, thời tiết, camera, trạng thái cache, brightness, refresh rate và chế độ nguồn. Đo cold entry riêng, warm steady riêng. Chạy timing không screenrecord, không replay đồng bộ 30 FPS, không profiler từng draw. Có thể dùng `perf60` với `--duration 120 --warmup 30 --fps-mode 4` cho hồ sơ chơi, rồi thêm lượt mode mục tiêu 60 để thấy headroom; chỉ lấy đoạn đã vào đúng scene. Đo profiler theo pass trong lượt chẩn đoán riêng. [Lệnh perf60](/home/ruri-meiko/TOTKDroid/tools/findx8_autotest.py:4871)

**Bước 5 — Điều kiện “không tụt FPS thành bậc”.** Mục tiêu Mode 4 khi mát là **40,58 FPS / 24,64 ms**, bậc nóng **30,43 FPS / 32,86 ms**. Ở 1.20, lịch sử đã có cảnh nặng khoảng **25,2 ms GPU**. Tăng scale có thể vượt ngân sách 40,58 ngay cả khi ảnh đẹp hơn. Ngưỡng nghiệm thu đề xuất cho **cùng cảnh và bậc nhiệt** là median FPS không giảm quá 3%, P95 frametime không tăng quá 1 ms, P99/hitch >50 ms không xấu lặp lại, không xuất hiện pressure/eviction mới, không xuống 30 sớm hơn đối chứng và không bỏ draw cần thiết trong cửa sổ hình được chấm. Nếu độ phân tán A/A lớn hơn ngưỡng, ghi **chưa phân giải được chênh lệch** và lặp cặp đo. Khi 1.20 đạt chất lượng nhưng vượt ngân sách một tuyến, công bố rõ tuyến và số đo cho hai hồ sơ cố định. [Mode và ngưỡng nhiệt](/home/ruri-meiko/TOTKDroid/docs/FINDX8_WIKI.md:20) · [A/B scale lịch sử](/home/ruri-meiko/TOTKDroid/docs/FINDX8_WIKI.md:225)

**Bước 6 — Soak và bàn giao.** Lặp fast travel, đổi layer map, inventory, Quick Switch, vào/ra Shrine, trở lại Depths và quay camera trên trời. Lưu `build/MD5`, hash fixture, env hiệu lực, draw submitted/issued, pass, compile/skip, CPU/GPU ms, P50/P95/P99, native FPS, tốc độ mô phỏng, upload/gcopy, RSS/PSS, heap, SOC/SKIN/BAT, ROI/pose/stamp và verdict từng cảnh. Ô không đo ghi **N/A**. Chạy khi **BAT <42,5°C và SKIN <46°C**, ngắt khi **BAT ≥43°C hoặc SKIN ≥47°C**. Hotlib dùng `code_cache/hotlib/libmain.so`, mode `0555`, xác minh `MD5_MATCH`, dọn file tạm thuộc lượt test. Bảo toàn save và INI gốc. Cập nhật Wiki ngay sau mỗi A/B với pros/cons, số đo và lý do giữ hoặc loại. Giữ các hướng đã bác bỏ ở mục 6 của Wiki ngoài ma trận này. [Quy trình hotlib](/home/ruri-meiko/TOTKDroid/docs/FINDX8_WIKI.md:31) · [DO NOT RETRY](/home/ruri-meiko/TOTKDroid/docs/FINDX8_WIKI.md:266)

**Trạng thái bàn giao.** Đây là toàn văn cho `docs/CODEX_SWITCH_PLUS_VISUAL_QUALITY_AUDIT.md`. Workspace của phiên chỉ cho đọc, nên tệp đích vẫn là placeholder 0 byte. Các kết quả thực nghiệm nêu trên đến từ capture và log đã lưu. Phiên này chưa chạy benchmark mới, sửa Wiki hay triển khai hotlib.