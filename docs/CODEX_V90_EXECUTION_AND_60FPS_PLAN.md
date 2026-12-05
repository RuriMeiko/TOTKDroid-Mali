# CODEX_V90_EXECUTION_AND_60FPS_PLAN.md

**VERDICT: FAIL — Gate 1h chưa cho phép chạy USB QA v90j ngay với bộ APK/hotlib hiện có.** Hotlib đúng MD5 `83b8a8816a8ad70aa168c562cf2f1edc`, đúng ARM64, Build ID `e28276470b2057f44e434fb3805f80f25557b069`. Điểm chặn trước lần chạy đầu tiên là **cách ly save và INI ở Android Activity**. DEX của APK debug trong workspace vẫn gọi `copyAssets` và `unpackGen` trước khi đọc biến môi trường của intent. Nếu khởi động lỗi giữa hai bước, migration có thể ghi INI thật. Công cụ `--so` chỉ thay thư viện native. Phiên bản Activity đang cài trên điện thoại chưa được xác minh. [Activity đã sửa trong source](/home/ruri-meiko/TOTKDroid/android/totkrecompandroid/app/src/main/java/com/totkrecompandroid/TOTKRecompAndroidActivity.java:136) · [APK đã kiểm DEX](/home/ruri-meiko/TOTKDroid/android/totkrecompandroid/app/build/outputs/apk/debug/app-debug.apk) · [Migration ghi INI](/home/ruri-meiko/TOTKDroid/runtime/settings.c:454) · [Hotlib deploy](/home/ruri-meiko/TOTKDroid/tools/findx8_autotest.py:1330)

Sau khi xác minh hoặc cập nhật Activity đúng thứ tự, **giữ nguyên hotlib MD5 trên để lấy đường cơ sở v90j qua USB**. Dùng tag mới cho từng lượt. Các lỗi renderer và soak bên dưới chặn ký bản cuối `v90`. Nếu sửa native, dùng mã bản mới và MD5 mới để giữ khả năng truy nguyên kết quả.

Workspace phiên này chỉ cho đọc. Tệp đích [docs/CODEX_V90_EXECUTION_AND_60FPS_PLAN.md](/home/ruri-meiko/TOTKDroid/docs/CODEX_V90_EXECUTION_AND_60FPS_PLAN.md) hiện có kích thước **0 byte**. Nội dung Markdown bàn giao đầy đủ nằm trong phản hồi này. Tôi đã kiểm MD5, Build ID, DEX, log, `git diff --check`, cú pháp ba fixture C và chạy hai kiểm tra Python về parser log và detector menu. Chưa chạy toàn bộ host suite của v90j, build mới, benchmark hay thao tác điện thoại. Kết quả **13 PASS, 1 SKIP** lưu trước đây thuộc v90i.

## 1. Gate 1h trên mã và artifact hiện tại

Các số dòng dưới đây thuộc working tree `exp/reversed-z`, HEAD `e138220`, có thay đổi chưa commit. Khi đối chiếu sau một lần sửa, tìm lại bằng tên hàm.

| Hạng mục | Đã xác minh | Việc phải đóng trước ký v90 |
|---|---|---|
| Self-feedback | Mặc định, trong nhánh in-place, đường copy có đủ điều kiện `draw_writes_target && !uses_fb_fetch && !has_depth && ncolor == 1 && fragment.uses_rscale`. `SELF_RSCALE_COPY` mặc định bật, `SELF_ALL_COPY` mặc định tắt. `uses_rscale` cũng có thể đến từ tọa độ fragment hoặc truy vấn kích thước. Phạm vi này rộng hơn riêng Weapon Menu. | Đếm copy theo pass ở Tower và menu. Tower ngoài trời phải hết loạt copy do chính sách v90i gây ra. Menu phải còn snapshot tại pass đọc texel lân cận và đạt kiểm tra Link. [Policy](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/feedback_policy.h:27) · [Nhánh thực thi](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:9279) |
| `subpassLoad` | `renderer_texture_presented()` đọc cờ của backend texture. `full_vp` cho sai số `0.5f` trên **tọa độ và kích thước guest**. Có kiểm tra view, attachment duy nhất, stretch và centering. Cờ `presented` còn truyền qua copy cùng kích thước. | Guard cuối phải chứng minh mẫu ở đúng tâm texel trên **viewport Vulkan thực và extent ảnh thực**. Ví dụ `x=0.49` với lọc linear được guard guest cho qua nhưng có thể đổi màu. Test offscreen 1920×1080, output đã present, 896×1,2 làm tròn thành 1075, viewport lệch nửa pixel, stretch, swizzle, mip và layer. Chỉ chọn fetch khi chứng minh tương đương. [Cờ presented](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/textures.c:495) · [Guard](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:16787) · [Viewport phát ra](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:17834) |
| `setenv(..., 0)` | Parser `driver_env` gọi `setenv(p, eq + 1, 0)` và bỏ các biến đường dẫn được bảo vệ. Giá trị intent đã đặt, kể cả chuỗi `"0"`, được giữ. | Test INI scratch `SMART_60_PACE=1`, intent `=0` và chiều ngược lại. Ghi **giá trị hiệu lực** qua `getenv()` sau merge. Dòng log hiện tại có thể in giá trị yêu cầu trong INI. Kiểm riêng biến bật theo sự hiện diện như `VK_PROF`. [device.c](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/device.c:2738) |
| P0-3, pool identity | `gres_learn()` tra pool sống, binding thiếu bounds bị loại, merge learned qua gap kiểm đầu và cuối trong một pool. Nhưng `gcopy_ranges()` vẫn gộp vô điều kiện khi hai khoảng chạm nhau. Learned range đứng riêng vẫn được append mà không xác minh lại pool sống. | Dùng cùng kiểm tra `(pool identity, generation, lo, hi)` cho mọi merge và append, kể cả `prev.hi == next.lo`. Bỏ learned generation cũ khi finalize/reuse. Test hai pool tiếp giáp, một gap đã finalize, tái dùng cùng VA, lookup mất giữa enqueue và consume. Lỗi thuộc **resident copy mode**. Một lượt Mali BDA sạch chưa kiểm đường này. [Binding merge](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:13244) · [Learned append](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:13383) |
| P1-1, command buffer sau drain | Compute đã lấy lại `cb = vk_cmd_rp()` sau drain có thể submit. Nhưng compute và graphics chỉ drain khi shader có store. Consumer chỉ load vẫn có thể snapshot RAM trước writeback. | Drain theo **giao giữa range sắp đọc/ghi và writeback đang chờ**. Graphics thực hiện trước `begin_pass`, compute lấy lại CB sau tác vụ có thể submit. Test store→load, store→store, `0→1→0`, `0→1→0x100`, hai byte rời và bind/dispatch trên CB còn recording. [Compute](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:16269) · [Graphics](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:17284) |
| P1-8, clear và snapshot | Color/depth clear flush pending write. Draw flush RT và sampled texture rồi invalidate snapshot. Nhưng `ReadTexels` hoặc copy-to-buffer có thể tiêu thụ pending write trước draw kế tiếp. Snapshot cũ khi đó vẫn có thể được tái sử dụng trong cùng frame. | Đưa invalidation vào đường chung khi **upload thực sự ghi ảnh**, hoặc gắn generation nội dung vào snapshot. Test `copy-feedback → WriteTexels → ReadTexels → copy-feedback` trong cùng frame, rồi thay `ReadTexels` bằng copy-to-buffer. Kiểm rect mới và pixel ngoài rect. [Clear](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:4987) · [Draw](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:17223) · [Readback](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/textures.c:2754) · [Copy](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:18521) |
| P1-10 và P1-9, `WriteTexels` | Producer đọc `t->backend`/`b->image` dưới `pending_lock`, sau đó thả khóa trước khi xếp rect dưới `cw_mu`. Render thread còn đường thay và xóa image ngoài cùng giao thức khóa. Combined depth/stencil có đường dequeue rồi bỏ write. Linear 3D còn đường chỉ stage một slice nhưng copy `nz` slice. | Queue rect theo texture có lifetime/generation xác định, publish khi thay image dưới cùng giao thức, consume trên renderer. Xử lý từng aspect và từng slice với đúng pitch. Khi cấp phát lỗi, giữ pending hoặc drain/retry mà vẫn giữ write. Test cạnh tranh resize/write/destroy, depth và stencil riêng, `z0>0,nz=2` và dữ liệu sentinels ở slice kế bên. [Producer guest](/home/ruri-meiko/TOTKDroid/runtime/nvn/objects.c:1383) · [Producer backend](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/textures.c:2237) · [Reallocation](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/textures.c:1302) · [Dequeue/aspect](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/textures.c:2343) · [3D staging](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/textures.c:2480) |

**Hai cặp số cần ghi đúng nguồn.** V90i có cửa sổ `fbcopy 1003`; ở menu f2189 có `fbcopy 793 (read 183)`. V90b có cửa sổ f2123 `fbcopy 0 (read 1112, breaks 61)`. `read` cộng cả đọc attachment không ghi, hardware fetch và các nhánh in-place khác. Thư mục v90j Tower tại thời điểm kiểm chỉ có `device.sh` và `replay.txt`. Vì vậy **`1.003→0` là mục tiêu cần đo lại trên v90j; `183→1.112` chưa phải số lệnh `subpassLoad` đã đo trên v90j**. Thêm bộ đếm riêng ngay trong nhánh `uses_fb_fetch`, tách theo pass/frame và báo số snapshot, số mip copy. [v90i ngoài trời](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90i_tower_rz0/game.log:6606) · [v90i menu](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90i_tower_rz0/game.log:8900) · [v90b menu](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90b_tower_rz0/game.log:8599) · [Các nhánh tăng counter](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:9245)

**Các mục chặn ký còn lại** gồm P0 reboot texture, P1 FD, host visibility, timeout, churn sampler và ngân sách pipeline ở phần 3. Với OOM compute, `vkCreatePipelineLayout` còn qua `VK_CHECK`. Cho layout allocation dùng cùng đường thất bại có phân loại, dọn handle đã tạo và retry có giới hạn như module/pipeline. Test fault injection sau khi tạo shader module và trước khi publish layout. [Layout allocation](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:5234)

## 2. Mở Gate USB mà bảo toàn dữ liệu người chơi

Các block lệnh dưới đây dùng **Bash**, chạy từ repo trong phiên có quyền ghi. Chỉ chạy phần thiết bị trong phiên USB QA đã dành riêng. Nếu người dùng đang chơi, chờ họ thoát. Không force-stop phiên chơi, không gỡ app, không dùng `pm clear`, không ghi save nguồn hoặc INI thật.

```bash
set -euo pipefail
cd /home/ruri-meiko/TOTKDroid

serial=856D59B6DAEIKZV8
pkg=com.totkrecompandroid.dev
sdk="${ANDROID_SDK_ROOT:-$HOME/Android/Sdk}"
j=android/out/libmain-v90j-native-mali9400.so
runs=android/out/autotest
ref=android/out/pr5test/native60
run_id=$(date +%Y%m%d_%H%M%S)
evidence="$runs/gate1h_$run_id"
mkdir -p "$evidence"
export FINDX8_WIFI_RECONNECT=0

printf '%s  %s\n' 83b8a8816a8ad70aa168c562cf2f1edc "$j" | md5sum -c -
readelf -n "$j" | rg 'Build ID'
git diff --check
python3 tools/findx8_autotest.py host | tee "$evidence/host.txt"
adb devices -l | tee "$evidence/adb.txt"
adb devices -l | awk -v s="$serial" '$1==s && $2=="device" && /usb:/ {ok=1} END {exit !ok}'
test -z "$(adb -s "$serial" shell pidof "$pkg" | tr -d '\r')"

remote_apk=$(adb -s "$serial" shell pm path "$pkg" |
             tr -d '\r' | sed -n 's/^package:\(.*\/base\.apk\)$/\1/p')
test -n "$remote_apk"
adb -s "$serial" pull "$remote_apk" "$evidence/installed.apk"
sha256sum "$evidence/installed.apk" | tee "$evidence/installed.sha256"

"$sdk/build-tools/36.0.0/dexdump" -d "$evidence/installed.apk" |
  awk '/\] com.totkrecompandroid.TOTKRecompAndroidActivity.onCreate:/ {inside=1; next}
       inside && /^[[:xdigit:]]+:.*\|\[[[:xdigit:]]+\]/ {inside=0}
       inside && /getStringExtra|setenv|copyAssets|unpackGen|super.*onCreate/ {print}' \
  > "$evidence/activity-order.txt"
cat "$evidence/activity-order.txt"
```

1. APK cũ trong workspace có SHA256 `1ace31a23958a6e7fc31fef86eaedfcb4c16529ccf86ce5df5d40fe4c0e660ea`. DEX cũ có `copyAssets@0014`, `unpackGen@0065`, `getStringExtra@00a9`, `setenv@00fa`. Chỉ đi tiếp khi **DEX đã cài** parse và đặt `LARECOMP_SETTINGS`/`LARECOMP_SAVE_DIR` trước bước asset có thể lỗi. Hash khác tự nó chưa đủ.
2. Nếu APK đã cài có thứ tự cũ, build `:app:assembleDebug` bằng `bash gradlew` trong `android/totkrecompandroid`. Kiểm DEX mới trước. Trong phiên được phép cập nhật APK, dùng `adb -s "$serial" install -r -t …/app-debug.apk` với cùng package/chữ ký, rồi pull và kiểm lại. Nếu chữ ký không khớp, giữ nguyên app và dữ liệu. Nếu thiết bị đã có Activity đúng, bỏ bước cài APK.
3. Kiểm tra lỗi khởi động bằng fixture Activity/thư mục scratch. Khi không đặt được biến cách ly, launcher QA phải dừng trước native migration. Đối chiếu hash INI internal/external và manifest save trước/sau. Symlink không đọc được đích phải báo **không xác minh được**. Seeder hiện có thể xem symlink external là INI vắng mặt. [Seeder](/home/ruri-meiko/TOTKDroid/tools/findx8_autotest.py:1465) · [Protected hash](/home/ruri-meiko/TOTKDroid/tools/findx8_autotest.py:1290)
4. Dùng `--so "$j"` trong lượt QA. Runner ghi vào staging có nonce, kiểm `MD5_MATCH`, mode `0555`, rồi dọn staging. Bắt buộc thấy log load INI `_autotest_<run_id>`. Kiểm không còn file tạm của lượt chạy ở `/data/local/tmp`, `files/env.txt` hoặc `/tmp` host. Dọn đúng file của lượt mình. Không `git push`, không đưa dump, RomFS, keys, APK riêng hoặc save vào Git. [Deploy và cleanup](/home/ruri-meiko/TOTKDroid/tools/findx8_autotest.py:1333)

## 3. Thứ tự triển khai v91

**Ngân sách thực trên Tower.** Từ f2149, audit ghi trung vị render wall/GPU là **26,94/22,31 ms** ở v90b và **27,98/23,24 ms** ở v90i. Với hai refresh danh định **16,429 ms**, phần cần giảm ở v90i là **11,55 ms render wall và 6,81 ms GPU**. Hai thời gian chồng lấp. Captures dùng mode 30, cache khởi đầu khác nhau. Lượt v90i thực tế còn báo panel **121,80 Hz**, nên mọi phép pacing phải lấy chu kỳ đang đo trên máy. [Log panel và heap](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90i_tower_rz0/game.log:28) · [Lộ trình và kết quả 60 FPS theo cảnh](/home/ruri-meiko/TOTKDroid/docs/FINDX8_60FPS_ROADMAP.md)

Triển khai theo thứ tự **lifetime/visibility → công việc CPU thừa → cache/compile → pacing/thermal**. Mỗi thay đổi hiệu năng có bản đối chứng chỉ khác một biến. Các đoạn C dưới đây là sketch tích hợp. Tên helper mới diễn tả hợp đồng cần triển khai. Khoản lợi có đơn vị tự nhiên như FD/open, µs/draw hoặc byte/save được nêu trực tiếp. FPS, W, °C và RSS chưa đo được ghi là chưa đo.

### 3.1. P0 — Khởi động lại trong cùng tiến trình và tuổi thọ descriptor pool

`runtime/main.c:195`, `runtime/nvn/vulkan/device.c:2933`, `runtime/nvn/objects.c:1024,1125,1556,1590,1620,1663,1673,1709,1797`. Sau khi thay slot, `g_texreg_out` còn con trỏ texture cũ. Reset giải phóng `g_all_tex`. Boot sau có thể retire con trỏ đã giải phóng. `desc_pools_reset` giải phóng `entries` nhưng thiếu `latest`.

```c
/* Guest producers stopped. Renderer queue drained and GPU idle. */
pthread_mutex_lock(&g_texreg_lock);
free(g_texreg_out);             /* g_all_tex still owns the live wrappers */
g_texreg_out = NULL;
g_texreg_nout = g_texreg_capout = 0;
pthread_mutex_unlock(&g_texreg_lock);

/* Inside the existing descriptor-pool reset, before free(pool). */
free(pool->latest);
pool->latest = NULL;
```

Đặt helper reset registry **trước** vòng bulk-free texture. Drain/apply registration còn pending khi slot array còn sống. Xử lý danh sách `dead` đã unlink theo chủ sở hữu của nó. Reset pointer/count/cap của từng vector đúng một lần. Với finalize trong gameplay, recorded command list và queue có thể còn giữ pool. Chỉ thu hồi `entries/latest` sau khi hết cả tham chiếu recorded và queued.

**Host:** ASan+LSan, thay một slot đang dùng → Return to Start → boot lần hai cùng PID → đăng ký texture → chạy ít nhất năm present. Lặp 100 lần, thêm render queue đang có việc và trường hợp chưa materialize backend. **USB:** 10 lần chuyển start/game cùng PID, kiểm ảnh menu, số wrapper/descriptor array trở về mức sau warmup. **Lợi:** bỏ UAF và khoảng **1,01 MiB `latest`/texture pool cỡ Tower** bị giữ sau reset; khoảng **2,30 MiB/pair** là tổng array có thể thu hồi sau khi hết owner. FPS ổn định không phải tiêu chí cho sửa này. [Reset hiện tại](/home/ruri-meiko/TOTKDroid/runtime/nvn/objects.c:1125) · [Retire qua boot](/home/ruri-meiko/TOTKDroid/runtime/nvn/objects.c:1673)

### 3.2. P1 — Đóng FD và `DIR *` ở lần nhả IPC cuối

`runtime/services/fs.c:744,755`, `runtime/ipc.c:52,62,181,202`, `runtime/kernel.c:60`. Gắn destructor cho hai kiểu trả về. Xử lý thất bại giữa `open/opendir`, `calloc`, tạo service và publish handle.

```c
static void file_closed(Service *s) {
    HostFile *f = s->state;
    s->state = NULL;
    if (f) {
        if (f->fd >= 0) close(f->fd);
        free(f);
    }
}

static void dir_closed(Service *s) {
    HostDir *d = s->state;
    s->state = NULL;
    if (d) {
        if (d->d) closedir(d->d);
        free(d);
    }
}

/* Before publishing the newly allocated object. */
Service *obj = service_new("IFile", file, f);
obj->on_close = file_closed;
ipc_return_object(resp, obj);
```

Làm tương tự cho `IDirectory`. Service wrapper/name có ownership riêng. Kiểm direct handle close, domain close, clone session và reset. Giữ transient reference khi handler đang chạy. Dưới khóa, tách reference đúng một lần; gọi callback ngoài khóa. FD RomFS dùng chung thuộc owner RomFS.

**Host:** 1.000 lượt mở/đóng file và 1.000 lượt directory trong thư mục scratch, clone một handle giữ sống qua lần close đầu, inject lỗi cấp phát, dùng LSan. **USB:** đếm FD ở cùng điểm sau mỗi vòng, mở lại scratch file ở cuối. **Lợi:** tránh 1 FD/lần mở thành công và khoảng 1,06 MiB record cho 1.000 `HostFile`. Thời gian thực tới cạn FD phụ thuộc workload và limit. [OpenFile/OpenDirectory](/home/ruri-meiko/TOTKDroid/runtime/services/fs.c:744) · [Last-reference callback](/home/ruri-meiko/TOTKDroid/runtime/ipc.c:62)

### 3.3. P1 — Copy placed heap tới 64 KiB và ownership của atom 64 byte

`runtime/nvn/vulkan/exec.c:638,10541,10549,10555,10562,11530,13650,14836`. Sau `vkCmdCopyBuffer`, giữ dependencies cho GPU consumers đang có. Với destination CPU-visible, thêm `HOST/HOST_READ` vào dependency **trước khi signal**. Với buffer barrier, dùng buffer/offset Vulkan thực `db/dof`.

```c
VkBufferMemoryBarrier2 host_read = {
    .sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2,
    .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
    .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
    .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT,
    .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT,
    .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
    .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
    .buffer = db, .offset = dof, .size = size,
};
```

Phát barrier bằng `vkCmdPipelineBarrier2` ngoài render pass. Chuỗi CPU là **barrier → signal đúng seq → wait thành công → invalidate vùng atom-aligned → đọc**. Ở đầu/cuối không align, flush host dirty bytes **trước** GPU write khi chứng minh được ownership, rồi chặn CPU ghi cạnh tranh. Nếu atom còn mixed owner, dùng staging/merge dưới synchronization hoặc đường copy CPU đã đồng bộ. Bỏ post-write flush nguyên atom cũ. Kiểm cả source GPU-owned để không flush stale host bytes lên nguồn. [Chuỗi đồng bộ Vulkan](
https://docs.vulkan.org/refpages/latest/refpages/source/vkInvalidateMappedMemoryRanges.html)

**Host:** test mô hình ownership với sentinel ở cả hai phía, hai đầu cùng atom, CPU ghi sau submit, range kết thúc ở cuối allocation, `65536` và `65537` byte. **USB:** GPU ghi pattern rồi CPU đọc, kiểm từng byte trong vùng và sentinels; chạy cả nguồn vừa do GPU tạo. **Lợi:** chính xác readback/writeback; barrier có thể tăng chi phí. Đo GPU/CPU ms và số fallback ở đúng path trước khi bật mặc định. [Copy](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:10541) · [Boundary flush hiện tại](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:14836)

### 3.4. P1 — `nvnSyncWait` mang một deadline từ guest đến GPU

`runtime/nvn/objects.c:267,284,304,406,496,520,2359`, `runtime/nvn/vulkan/async.c:251,265`, `runtime/nvn/vulkan/exec.c:481,673,684,695,1874`. Hiện tại timeout `A(1)` không giới hạn đợi translation. Đợi trực tiếp semaphore dùng 10 s, timeout trên Android có thể vào `FATAL`, rồi guest path bình thường luôn `RET(0)`.

```c
uint64_t budget = A(1);
uint64_t deadline = saturating_deadline_ns(plat_now_ns(), budget);
FenceTicket ticket = snapshot_fence_generation(A(0));

if (!ticket.valid) RET(NVN_SYNC_WAIT_RESULT_FAILED);
if (poll_visible(ticket)) RET(NVN_SYNC_WAIT_RESULT_ALREADY_SIGNALED);
if (budget == 0) RET(NVN_SYNC_WAIT_RESULT_TIMEOUT_EXPIRED);

WaitResult r = wait_translation_until(ticket, deadline);
if (r == WAIT_OK) r = wait_gpu_and_retire_until(ticket, deadline);
RET(r == WAIT_OK ? NVN_SYNC_WAIT_RESULT_CONDITION_SATISFIED :
    r == WAIT_TIMEOUT ? NVN_SYNC_WAIT_RESULT_TIMEOUT_EXPIRED :
                        NVN_SYNC_WAIT_RESULT_FAILED);
```

Dùng condvar monotonic và tính lại thời gian **còn lại** sau mỗi wakeup, kể cả spurious wake. Phân biệt fence chưa đặt, host-complete từ acquire, fence đang dịch và fence GPU chưa submit. Chống stale callback khi guest dùng lại sync object. Đường poll/finite timeout phải báo trạng thái fence được hỏi. Giữ chính sách sync-lag cho đường tương thích hiện hữu với guard writeback; timeout không được advance lịch sử lag hoặc retire seq chưa xong. Internal watchdog và device-lost có đường xử lý riêng. [Giá trị enum NVN 0/1/2/3](https://code.botw.link/uking/uking/lib/NintendoSDK/include/nvn/nvn.h.html#1042)

**Host:** fake clock cho poll 0, timeout 1 ms bị chia giữa hai wait, spurious wake, complete trước/sau entry, fence rearm, infinite và device-lost. Kiểm cân bằng `kernel_blocking_begin/end` và watchdog ở mọi exit. **USB:** menu, cutscene, map và readback vừa submit; ghi phân bố wait. **Lợi:** poll pending thoát ngay, finite wait bị chặn theo budget; chưa có số FPS hoặc °C.

### 3.5. P1 — Intern `VkSampler`, quản lý các variant cùng owner

`runtime/nvn/objects.c:1503,1805`, `runtime/nvn/vulkan/textures.c:3408,3417,3433,3470,3486`. Đổi sampler slot làm mất backend handle. Các bảng plain/point/nearest 256 entry cũng có thể thay entry mà không destroy handle.

```c
SamplerKey key = effective_sampler_key(desc, variant, device_caps);
SamplerEntry *entry = sampler_intern(key);  /* field-wise canonical key */
descriptor_hold_sampler(set_entry, entry);
entry->last_use_seq = max_u64(entry->last_use_seq, vk_pending_seq());
```

Key gồm filter, wrap, LOD, compare, anisotropy hiệu lực, border/reduction khi hỗ trợ. Loại pointer `backend` và padding khỏi key. Slot, descriptor cache và recorded submit phải có hợp đồng ownership. Chỉ `vkDestroySampler` khi refs bằng 0 **và** `last_use_seq <= completed_seq`. Reset cache/generation trước khi handle cũ có thể được dùng lại.

**Host:** xen kẽ hai mô tả 10.000 lần, tạo trên 256 variant, giữ một descriptor đang bay qua lần eviction, kiểm mỗi handle destroy đúng một lần. **USB:** Inventory/Quick Switch, log `created/live/retired/destroyed`. **Lợi:** workload hai mô tả hội tụ về số handle hữu hạn theo số variant; giảm driver RAM/VMA và create calls. Số byte/handle và FPS phải đo trên r49p1.

### 3.6. P1 — Bỏ chuẩn bị fragment khi pipeline thực đã bỏ fragment stage

`runtime/nvn/vulkan/exec.c:6458,6578,16904,17247,17338,17438,17495,17708,17753,17757,17846,17857`. Ở f4664 và f7662, target 896×896 nhận **1.555 và 1.929 draw**, mang khoảng **69% và 74% vertices**. Đây là trần ứng viên cho hai frame. **Phần tiết kiệm là fragment preparation trên draw đủ điều kiện; GPU vẫn phải vẽ depth.** [f4664](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90i_tower_rz0/game.log:20727) · [f7662](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90i_tower_rz0/game.log:36053)

1. Bản đầu chỉ dùng pipeline thực đã ready, kể cả last-pipeline cache hit và AOT adoption. Gate `pp->k.no_fragment && pass_ncolor == 0`. Giữ VS, depth/stencil, viewport/scissor, index, draw, flush attachment và bookkeeping cần thiết.
2. Bỏ `texture_info_resolved(1,…)`, fragment `stage_set`, FS BDA notes và dynamic offsets **của fragment**. Dùng `ndv` từ VS. Ghi số set bound vào state cache để draw hai stage kế tiếp luôn so/bind lại set 1.
3. `frag_e`, alias resolution và `resolve_feedback()` hiện chạy **trước** khi build `PipeKey`. Chỉ chuyển phần đó sang fast path sau khi có predicate chung với `fs_elide`, chứng minh được từ state trước pass. Khi chưa chắc thì dùng đường cũ. Chạy một lượt shadow-check đối chiếu với `pp->k.no_fragment`. Giữ các nhánh đọc metadata cho viewport, Reversed-Z và alias.

```c
bool depth_vs_only = pp->k.no_fragment && pass_ncolor == 0;
VkDescriptorSet sets[2] = {vset, VK_NULL_HANDLE};
uint32_t count = 1, nd = ndv;
if (!depth_vs_only) {
    resolve_fragment_images_for_this_draw();
    sets[1] = stage_set(pr, pr->set_layout[1], 1, 1, pr->fi, rs0,
                        NULL, 0, 0, 0, fii, dyn + ndv, &ndf);
    count = 2;
    nd += ndf;
}
bind_if_changed(cb, pr->layout, count, sets, nd, dyn);
```

**Host:** depth→color có cùng VS/layout, cache hit, AOT, alpha discard, alpha-to-coverage, MSAA, depth export và storage image. Chạy validation, so offsets và ảnh/depth. **USB:** đếm `eligible_draws`, `fs_sets_skipped`, `fs_tex_resolves_skipped`, đo render thread active CPU, wall và timestamp riêng depth pass. `sub/iss`, vertices, silhouette, bóng cây alpha và cascades phải khớp. **Ước lượng có điều kiện:** nếu đo được 0,5 µs/preparation và mọi draw trong hai mẫu đều đủ điều kiện, thu được **0,78–0,96 ms/frame CPU**. Điền tỷ lệ đủ điều kiện và chi phí thật trước khi suy ra FPS. GPU đã chạy pipeline một stage, nên chưa có cơ sở hứa giảm 5–7 ms GPU.

### 3.7. P1 — Sửa scanner Maxwell bank `k` và guest slot `k−3`

`runtime/nvn/maxwell/shader.h:69`, `runtime/nvn/vulkan/exec.c:9870,11619,11670,11683,11712,13554,19410,19642`. Descriptor đọc bank 7 từ guest slot 4. Scanner lại đọc slot 7. Sau lần scan ngắn, dirty bit bị xóa; shader kế đọc prefix dài hơn của cùng binding có thể bị bỏ sót.

```c
for (unsigned k = 3; k < ARRAY_SIZE(si->cbuf_size); ++k) {
    if (!bank_used(si, k)) continue;
    unsigned slot = k - 3;
    Range r = st.ubuf[stage][slot];
    size_t lim = bounded_scan_size(si, k, r); /* shader/binding cap, currently 4 KiB */
    ScanPrefix *p = prefix_for(stage, slot, r, submit_seq, write_generation);
    size_t start = p->next_candidate_offset;
    if (lim >= 8 && start <= lim - 8 && rt_in_guest(r.addr, lim)) {
        mali_note_inline_ptrs((const uint8_t *)(uintptr_t)r.addr, lim, start);
        p->next_candidate_offset = ((lim - 8) / 4 + 1) * 4;
    }
}
```

Scan cửa sổ **8 byte, bước 4 byte**. Lưu vị trí candidate kế tiếp để không bỏ pointer nằm vắt qua ranh giới prefix cũ. Dùng giới hạn bank thực của metadata, xử lý bank 0/1 đặc biệt như descriptor và giữ fallback bảo thủ khi metadata thiếu. Rebind, đổi kích thước, đổi nội dung cùng VA, inline write kể cả dưới 8 byte, pool reuse, submit/flush epoch và reset phải invalidate coverage liên quan. Đừng dùng memo chỉ dựa vào VA khi guest có thể ghi trực tiếp. Giữ riêng logic `ui_gmem_prepare()` kiểm pointer ngoài snapshot.

**Host:** bank 7/slot 4 có pointer thật, slot 7 chứa decoy; shader A đọc 16 byte rồi shader B đọc 128 byte cùng submission; pointer lệch 4 mod 8, split update, dynamic bank, ghi lại cùng VA, pool tái sử dụng. Oracle so danh sách pointee cần flush và kết quả GPU/CPU. **USB:** đếm candidate, range/byte trước và sau merge, thời gian discovery, sort và driver flush. Baseline **4.134,97 MiB/10 s** đến từ `stat_nvn_pool_flush_bytes`, tức số byte guest yêu cầu; mỗi pointer-like candidate chỉ có thể đề cử tối đa 512 KiB. Không ghi 4.135 MiB thành bandwidth tiết kiệm. **Lợi:** sửa thiếu visibility của pointer thật, có thể giảm discovery/merge ở slot sai, cũng có thể thêm flush đúng. [Counter guest](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:13554) · [Counter driver](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:11619) · [Log 10 s](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90i_tower_rz0/game.log:2400)

### 3.8. P1 — Ngân sách pipeline parked và thứ tự prewarm

`runtime/nvn/vulkan/exec.c:6199,6278,6604,6884,7156,7174,7255,17531,17566`. `AOT_CAP=16384` giới hạn records; bảng hash có 32768 slot. Find X8 giữ khoảng 8.000 pipeline theo quota live. Handle parked chưa vào `pipe_cache` nên chưa chịu cùng quota.

```c
/* Under a single park/adopt accounting protocol. */
if (active_gfx + parked_gfx + reserved_builds >= pipe_keep())
    trim_or_defer_unclaimed_parked_build();
reserve_before_build();
publish_parked_or_release_reservation();

/* Adoption transfers ownership and leaves the hash probe chain intact. */
active_gfx++;
parked_gfx--;
```

Ưu tiên trim parked chưa từng giao cho command buffer, detach dưới `aot_lock`, destroy ngoài khóa. Giữ probe chain khi entry rỗng handle. Active hoặc in-flight chỉ retire theo completion. Nếu tất cả đang bận, hoãn prewarm. Giữ ngưỡng pressure hiện hành, tuổi giữ program và kiểm `AOT_VER`, flags, translator ID, driver/UUID. Ưu tiên first-visible pipeline của **manifest tương thích** theo thứ tự lần đầu sử dụng; tách telemetry compile-miss được chờ và draw bị skip.

**Host:** loader/adoption/trim song song, hai key hash collision, quota nhỏ, OOM và reset; không double-destroy, không vượt quota bởi nhiều worker reserve cùng lúc. **USB:** đo cold và warm riêng. V90i cold reject manifest, một cửa sổ có **539 compile, 1.181 skip, 1.290 ms build wait, gap 1.287 ms**. V90b warm nạp **1.224 gfx + 31 compute**. Mục tiêu là giảm miss/skip/hitch ở first-visible, giữ số handle trong quota và tránh eviction bầu trời. **1.798 driver mappings** không quy đổi trực tiếp thành số pipeline hoặc MiB. [Cold](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90i_tower_rz0/game.log:3304) · [Warm](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90b_tower_rz0/game.log:188)

### 3.9. P2 — Checkpoint pipeline cache ngoài UI thread

`runtime/nvn/vulkan/device.c:1165,1206,2547,2981,3007`, `runtime/nvn/vulkan/exec.c:3197,6922`. V90b ghi **59.135 rồi 59.293 KiB**. Tăng 158 KiB kích ghi lại khoảng **57,9 MiB**, xấp xỉ 375 lần phần tăng. Writer hiện xóa cache cũ trước `rename` và cập nhật `saved` dù ghi thất bại.

```c
/* UI/lifecycle only publishes a coalesced request. */
cache_checkpoint_request(background_transition);

/* Single worker, one bounded blob outstanding. */
if (forced_dirty || growth >= max_size(1 * MiB, saved_size / 20)) {
    if (snapshot_cache_checked(&blob) && write_temp_close_rename(&blob))
        saved_size = blob.size;
}
```

Ngưỡng `max(1 MiB,5%)` là điểm bắt đầu cho A/B. Khởi tạo `saved_size` từ cache đã load hợp lệ. Giới hạn kích thước, kiểm malloc, retry `VK_INCOMPLETE` có giới hạn, kiểm short write/flush/close, atomic rename trong cùng thư mục, giữ file cũ khi lỗi. Dùng một writer cho cả yêu cầu định kỳ, background và exit. Quản lý lifetime của `VkDevice`/pipeline cache; join hoặc hủy có kiểm soát trước destroy. Manifest AOT cũng chỉ advance saved generation sau ghi thành công.

**Host:** inject ENOSPC, short write, rename fail, thay kích thước giữa hai lần query, hai checkpoint trùng nhau; boot lại đọc được cache cuối hoàn chỉnh. **USB:** chuyển nền/foreground lúc compile, theo dõi UI gaps, warm hits và RSS peak. **Lợi:** tránh một lần I/O ~57,9 MiB trong ví dụ, bỏ cấp phát blob và ghi file khỏi UI thread. Worker vẫn cần RAM cho blob trong lúc checkpoint. [Hai lần lưu](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90b_tower_rz0/game.log:3417) · [Lần ghi kế tiếp](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90b_tower_rz0/game.log:28481)

### 3.10. P1 — Mode 2 theo chu kỳ panel đang chạy

`runtime/hle/vi.c:19`, `runtime/nvn/objects.c:2495,2514,2528,2532,2536,2564`, `runtime/nvn/vulkan/device.c:1677,1776`. Mode 2 hiện đợi timer guest **16,667 ms**, poll mỗi **500 µs**. Hai refresh ở 121,74 Hz là **16,429 ms**. Khi render kịp, lệch khoảng 0,238 ms/frame, tích thành một refresh sau khoảng **35 frame, 0,57 s**.

```c
bool grid_mode = mode == 1 || mode == 2 || mode == 4;
int target = in_cutscene || mode == 1 ? 30 :
             mode == 2 ? 60 : vk_between_fps();
uint64_t period = measured_refresh_valid
    ? measured_refresh_ns * nearest_positive_refresh_multiple(target, measured_refresh_ns)
    : UINT64_C(1000000000) / target;
```

Đưa Mode 2 vào nhánh bỏ VI wait **và** nhánh phát grid, giữ `PRESENT_WAIT`/`PACE_GRID` opt-out. Mode 2 gameplay dùng 2 refresh và cutscene 4 trên panel 121,74 Hz; panel ~60 Hz dùng 1/2 tương ứng. Dùng actual refresh thay đổi theo LTPO, re-anchor khi đổi period/mode, resume hay hitch. Giữ clock VI cho guest khác và ghi `g_present_vsync_wait_ns` đúng một lần.

**Host:** fake 121,74/120/60 Hz, late frame, cutscene→gameplay, power-save và resume. **USB:** đo `actualPresentTime` theo present ID, phân bố số refresh giữa hai ảnh, missed slots và simulation ratio. **Lợi:** loại drift tuần hoàn; cảnh đủ nhẹ có cadence ~60,87 FPS. Tower GPU 23 ms vẫn lỡ slot 16,43 ms dù pacer đúng.

### 3.11. P1 — Smart-60 hồi theo thời gian và headroom thật

`runtime/hle/smart60_policy.h:58,85,95`, `runtime/hle/framepace.c:563,593,601`, `runtime/nvn/vulkan/device.c:2499,2525`, `tools/test_terrain_tile_sync.c:301`. `800 + 6` cửa sổ đủ điều kiện cho **26m52s** ở interval 2 s và **2h14m20s** ở interval 10 s.

```c
/* Independent 2 s control sampler. Logging has its own counters. */
if (now_ns >= next_control_ns) {
    next_control_ns = now_ns + 2 * NS_PER_SEC;
    sample_control_deltas_and_step(now_ns);
}

/* On downshift. Durations below are candidate values. */
hold_until_ns = now_ns + hold_seconds[backoff] * NS_PER_SEC;
/* Example hold_seconds = {30, 45, 60, 90}. */
```

Tách control counters khỏi `LARECOMP_FPS_INTERVAL`. Hết hold chỉ **đủ điều kiện thử**. Sau bounce, yêu cầu cải thiện CPU/GPU hoặc workload so với lần thử thất bại, cùng nhiều cửa sổ headroom liên tiếp; không tự thử lại mỗi 90 s khi vẫn ở cùng tải biên. Cho phép probe sớm sau chuyển cảnh thật. Reset/rebase sample khi suspend, cutscene, mất telemetry hoặc đổi phiên. Giữ các ngưỡng bảo vệ nhiệt.

**Host:** giữ test ≤3 lần đổi/100 cửa sổ và ≤5/1.000 cho workload dao động; thêm Tower→interior có cùng GPU nhưng CPU 11→6 ms, GPU 12 ms ổn định, pause dài và logging 2/10 s. **USB:** đo thời gian từ lúc headroom phục hồi đến lần thử 60, thời gian cư trú từng tier và bounce. **Lợi:** đưa recovery từ hàng chục phút xuống khoảng **60–90 s cộng streak xác nhận** ở cảnh đã nhẹ; không cam kết 60 ở cảnh vẫn nặng.

### 3.12. P1 — ADPF rebase sau hitch và dùng chung target

`runtime/nvn/vulkan/exec.c:955,989,1026,1249`, `runtime/nvn/vulkan/async.c:168,178`, `runtime/platform/android.c:1848,1852,2024`. Mẫu v90i ghi **GPU 310,94 ms cho frame 59,16 ms**. Nhánh reject hitch trên 100 ms rebase CPU nhưng bỏ lại baseline GPU busy/wait.

```c
uint64_t gpu_now = vk_gpu_busy_total_ns();
uint64_t wait_now = atomic_load_explicit(&cum_wait, memory_order_relaxed);
uint64_t gpu_delta = delta_nonnegative(gpu_now, last_gpu);
uint64_t wait_delta = delta_nonnegative(wait_now, last_wait);
last_gpu = gpu_now;
last_wait = wait_now;
if (!period_valid || period_ns > 100 * NS_PER_MS) {
    rebase_cpu_sample_and_epoch();
    return;
}
```

Rebase cả boot/resume/reset. GPU completion đến muộn cần gắn submission với frame/epoch tạo ra nó và retire theo ID, tránh dồn một batch vào frame hợp lệ đầu tiên. CPU worker check epoch và publish tổng phải thống nhất để sample cũ không lọt qua. Dùng cùng helper chọn base target cho presenting/render thread: fixed-30 mát **29 ms**, cutscene hoặc guest-30 ở chế độ nhanh **31 ms**, Mode 4 ~**22,5 ms** khi target 40, Mode 2 theo cấu hình thực. Giữ margin, override và cap nhiệt hiện có.

**Host:** tạo hitch 150 ms, delayed completion từ frame cũ, counter reset và race publication; fixed-30 interval 2 phải chọn cùng target ở hai thread. **USB:** đo raw CPU/GPU trước HAL clamp, seq/frame, clocks, W, SKIN. **Lợi:** bỏ misattribution và sai base target 31/29 ms (~6,9%); mức giảm điện hoặc nhiệt chưa đo. [Mẫu lỗi](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90i_tower_rz0/game.log:3338)

### 3.13. P2 — Affinity dùng topology đã tìm

`runtime/platform/android.c:1071,1225,1556,1567,1571,1648`, `runtime/nvn/vulkan/async.c:183`.

```c
pthread_once(&g_topo_once, topo_init);
for (int c = 0; c < g_topo.n; ++c) {
    if (!CPU_ISSET(c, &g_topo.all)) continue;
    mx[c] = read_cached_policy_cap_or_topology(c);
}
```

Đọc tối đa một lần mỗi cpufreq policy nếu các core dùng chung. Cache `ENOENT/EACCES`; với lỗi tạm hoặc hotplug, rediscover theo backoff. Giữ fallback `g_topo.max_khz`, kiểm affinity mask khác rỗng, giữ hành vi repin sau ADPF. Chuyển I/O định kỳ sang sampler, publish snapshot mask cho render thread.

**Host:** topology 8 core, sparse IDs, denied policy, hotplug; đếm `open`. **USB:** ở nhánh đang hoạt động, giảm từ 64 probe/s xuống ≤8, hoặc khoảng 3 policy read/s. **Lợi:** loại **56 failed open/s, khoảng 201.600/h** ở workload này; đo CPU µs/poll để quy ra thời gian. Không đặt chỉ tiêu FPS cho thay đổi nhỏ này.

### 3.14. P2 — SKIN thật và fallback khi app không đọc được sensor

`runtime/platform/android.c:1003,1024,1069,1087`, `runtime/hle/framepace.c:270,321,411,415,428`. Sidecar v90i ghi **SKIN ≥40,046 °C trong 112 s, đỉnh 42,313 °C**, dù app còn báo status/level 0. Nguồn `g_tzone` hiện ưu tiên CPU/SoC.

```c
bool skin_valid = skin.source == SENSOR_SKIN && skin.fresh && isfinite(skin.c);
bool skin_warm = skin_valid && skin.c >= calibrated_warm_c;
bool may_probe_60 = cpu_light && gpu_light && !thermal_cap &&
                    (skin_valid ? skin.cool_and_stable : fallback_cool_evidence);
```

Tìm sensor **được phép đọc ở UID app**, đúng tên/type SKIN và đơn vị; cache đường dẫn hoặc API hợp lệ. Ghi nguồn, tuổi mẫu và trạng thái unavailable. `dumpsys thermalservice` của ADB shell là đối chứng QA. Nếu UID app bị từ chối, hiệu chỉnh fallback từ trend headroom, status, battery và frame time bằng các lượt ghép timestamp; không gán nhiệt SoC hoặc pin cho SKIN. Dùng hysteresis và thời gian xác nhận ở cả lên/xuống tier. Android định nghĩa headroom là tỷ lệ thermal envelope; `NaN` có thể xuất hiện. [Thermal sidecar](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90i_tower_rz0/thermal.txt:52) · [Android PowerManager](https://developer.android.com/reference/android/os/PowerManager#getThermalHeadroom(int))

**Host:** phát lại trace 112 s, sensor vắng, stale, thiếu quyền, `NaN`, pin mát nhưng skin tăng. **USB:** cooler start, steady gameplay, chuyển cảnh nhẹ, cooldown; báo thời gian trên 40 °C, peak BAT/SKIN/SOC, FPS từng tier. **Lợi:** tránh cấp phép upshift kéo dài khi vỏ đã nóng. FPS có thể hạ có chủ đích. Chỉ công bố giảm W/°C sau A/B cùng mức tải.

### 3.15. Chỉ thu hẹp pool-finalize wait sau khi đo được chi phí

`runtime/nvn/vulkan/exec.c:14698,14714,15715`, `runtime/nvn/vulkan/async.c:309`. Đo riêng thời gian xếp queue, chờ translator, submit và GPU completion. Hiện `need_seq` tồn tại nhưng code bảo thủ vẫn chờ ít nhất `submit_seq`, kể cả translator job không có trong program cache.

```c
uint64_t target = pool->last_gpu_use_seq;
if (pool->has_unresolved_bda_alias || jobs_have_unknown_source())
    target = global_drain_target();
wait_pool_jobs_by_generation(pool);
wait_and_retire_through_confirmed_seq(target);
```

Chỉ dùng nhánh per-pool khi theo dõi được cả read/write của vertex, index, uniform, indirect, upload, compiler source và pointer BDA. Giữ full drain khi một nguồn chưa phân loại được. **Host:** finalize đồng thời với compile, BDA alias và tái dùng cùng địa chỉ. **USB:** so P95/P99 finalize, giữ nguyên hình, không stale read. **Lợi:** có thể giảm hitch ở pool churn. Hai archive chưa đo latency; chưa có lý do bật nhánh hẹp mặc định.

## 4. USB QA hình ảnh

Giữ native ARM64, LSFG=0, scene scale/upscale/AF theo cùng profile, `GAME_FXAA=0`, `SHADOW_RES=0`, `VRS=0`, `THERMAL_RES=0`. Giữ near và hai chế độ Reversed-Z theo từng phép đo. Không thử lại ring UBO 3-slot, `VK_REPLAY`, `UBO_DIRECT_STATIC`, `VK_OPT_VS`, `VK_UBO_CACHE`, `MALI_VCACHE_WP`, ROAA 6-color, merge G-buffer→Lighting bằng `local_read`, shader idle bubble `bcaf82b3fe3a4e1e`, hay ngưỡng pressure cũ 2200 MB. [Wiki mục 6C](/home/ruri-meiko/TOTKDroid/docs/FINDX8_WIKI.md:266) · [Pressure regression](/home/ruri-meiko/TOTKDroid/docs/FINDX8_WIKI.md:1105)

**Nhiệt bắt buộc:** chỉ khởi động khi `BAT < 42,5 °C` **và** `SKIN < 46,0 °C`. Dừng lượt ngay khi `BAT >= 43,0 °C` **hoặc** `SKIN >= 47,0 °C`. Mất telemetry an toàn thì dừng; đánh dấu lượt incomplete. Đây là giới hạn bảo vệ thiết bị. Tiêu chí “chạy mát” phải thấp hơn và được báo riêng.

```bash
qa() { python3 tools/findx8_autotest.py "$@"; }
usb=(--serial "$serial" --so "$j" --cool-wait)
tower0="v90j_tower_rz0_$run_id"
tower1="v90j_tower_rz1_$run_id"
water="v90j_water_$run_id"
roa="v90j_roa_$run_id"

qa visual-tower "${usb[@]}" --save v89_hn_surface_1796348838 \
   --variant guidedforward --revz 0 --tag "$tower0"
qa visual-tower "${usb[@]}" --save v89_hn_surface_1796348838 \
   --variant guidedforward --revz 1 --tag "$tower1"
qa visual-water "${usb[@]}" --save v89_water_pad_1796348689 \
   --revz 1 --tag "$water"
qa visual-roa "${usb[@]}" --save roa_scene --revz 1 --fps-mode 1 \
   --tag "$roa"
```

Chạy từng lệnh riêng khi cần giữ nguyên chứng cứ của một lượt FAIL. Không thêm `--skip-video`.

**Tower RZ0 và RZ1.** Phải có replay đủ 6.200 mẫu, origin thực trong log, `part*.mp4`, `audit_video.json`, `icons.tar`, `thermal.txt`, decoder provenance và hash bảo vệ. Chấm theo **offset từ origin thực**. Với origin 1549, xem sky f2701/f5049, road f4664, grass f7662, Weapon Menu, cộng f5704–5705 từng skip 36/45 draw ở v90i. Yêu cầu 0 sky/world pulse, 0 severe skip `>=25`, 0 pressure/eviction ở route này, road/grass mỗi ROI ≥10 frame quan sát và peak <150 px, menu chấm đủ các center dự kiến, ít nhất 30 center, peak ≤5 px, 10/10 fused icons có alpha và `Weapon_003` có hình. JSON hiện lưu của v90i có **2 px/97 center, Tower vẫn FAIL vì hai severe skip**. [Gate của runner](/home/ruri-meiko/TOTKDroid/tools/findx8_autotest.py:3629) · [Verdict v90i](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90i_tower_rz0/audit_video.json:487)

**Water f2283.** Đính chính Wiki: `v90b_water` ở hội thoại Construct. Cùng dấu 2283, nó ghi `(444,7; 1644,4; 1313,6), cut=1`; tham chiếu thật có camera chính FOV 50° tại `(248,0; 1406,2; 1399,8), cut=0`. Điểm ngắm lệch **324,4 m**, hướng lệch **84,7°**. Cả hai log đã đọc replay 1.900 mẫu với origin 1560. Vì vậy chỉ kiểm tên replay và dấu frame sẽ chấm nhầm cảnh. [v90b sai cảnh](/home/ruri-meiko/TOTKDroid/android/out/autotest/v90b_water/game.log:10975) · [Camera thác tham chiếu](/home/ruri-meiko/TOTKDroid/android/out/pr5test/native60/water89k_matched/game.log:8603) · [Dòng Wiki cần sửa](/home/ruri-meiko/TOTKDroid/docs/FINDX8_WIKI.md:1120)

- Dùng đúng save `v89_water_pad_1796348689` và replay mặc định external `water-dive-v89.txt`, ghi hash hai nguồn. Kiểm `replay started at frame 1560`, đủ 1.900 mẫu và `replay finished`. Không dùng `ui89_water_vantage_*`.
- Tăng cường `_check_water_waterfall_pose()`. Hiện helper nhận chỉ **một** mẫu `cut=0` trong f2240–2320 và bán kính 120 m. Ghép **đúng camera chính** tại f2282/2283/2284; bỏ camera phụ và pose UI giả. Kiểm `cut=0`, target lệch ≤1 m, góc ≤3°, đúng FOV và nhìn thấy đảo/vách/thác. Dùng khung video theo stamp; `fall.png` do vòng poll chụp sau ngưỡng 2280 chỉ là ảnh hỗ trợ. Khi lệch, đánh `INVALID_SCENE`, kiểm save/replay/pose ban đầu rồi chạy tag mới. [Chọn save](/home/ruri-meiko/TOTKDroid/tools/findx8_autotest.py:4461) · [Pose guard hiện tại](/home/ruri-meiko/TOTKDroid/tools/findx8_autotest.py:4485)
- Kiểm riêng đảo không mất một frame tại 2283 và vùng tiếp giáp bọt/vách ở f2159–2184. Lưu triplet raw, ROI đảo, ROI bọt và ROI đá đối chứng. `water89k_matched` là nguồn **pose** đúng và có lỗi lịch sử dùng làm đối chứng cho sự kiện đảo; danh hiệu reference không biến mọi pixel trong đó thành đáp án đúng.

**RoA.** Phải hoàn tất route, ít nhất 3.000 world frames và thực sự đi qua hai mốc đảo cùng mốc hồ. So pose, stamp liên tiếp, đảo xa, đường chân trời, menu/HUD và chuyển cảnh. [Gate RoA](/home/ruri-meiko/TOTKDroid/tools/findx8_autotest.py:4852) · [Pose đối chứng](/home/ruri-meiko/TOTKDroid/android/out/pr5test/native60/vis88e_wifi/pose.txt:5)

```bash
qa compare-video "$runs/v90a_tower_gf" "$runs/$tower0" \
   --focus-frame 2701 --span 20 --slow 6 --out "$evidence/sky.mp4"
for f in 4664 7662; do
  qa compare-video "$ref/tower89l_guidedforward" "$runs/$tower0" \
     --focus-frame "$f" --span 20 --slow 6 --out "$evidence/tower_$f.mp4"
done
qa compare-video "$ref/water89k_matched" "$runs/$water" \
   --focus-frame 2283 --span 20 --slow 6 --out "$evidence/island_2283.mp4"
qa compare-video "$ref/tower89l_guidedforward" "$runs/$tower0" \
   --out "$evidence/tower_full.mp4"
qa compare-video "$ref/water89k_matched" "$runs/$water" \
   --out "$evidence/water_full.mp4"
```

**Đóng lỗi của công cụ chấm trước khi dùng làm cổng phát hành.** `compare-video --focus-frame` có thể tìm frame lân cận ±2 và trả thành công với một cặp. Phải có đúng event và hai frame kề ở cả A/B. Với full-route, giữ coverage hai phía ≥80%, tối thiểu 30 cặp. Fixture đầu stream `192,192,129,129,130…227` hiện chỉ khôi phục 36 frame; sửa lookahead để xử lý cả stamp hỏng lặp. Detector menu hiện còn cho **158/400 false positives** với patch sáng đồng nhất cộng 80 rồi clip trên nền nhiều mức sáng. Thêm fixture `default_rng(7)`, RGB int16 `[50,249)`, ảnh 80×80, patch `[30:50,30:50]`, hai endpoint giống nhau. Ước lượng offset/gain từ các kênh chưa clip, giữ fixture các chấm tím thật. Chạy lại archive với detector mới và lưu JSON khác tên, giữ nguyên JSON cũ. [Exposure](/home/ruri-meiko/TOTKDroid/tools/findx8_autotest.py:2677) · [Stamp filter](/home/ruri-meiko/TOTKDroid/tools/findx8_autotest.py:4011) · [Bilateral coverage](/home/ruri-meiko/TOTKDroid/tools/findx8_autotest.py:4183)

## 5. `perf60` A/B sạch

Dùng **A/B/B/A**, cùng save, góc nhìn tĩnh, display/power mode, độ sáng, sạc, ambient, profile hình và cache warm tương thích. Mục tiêu ghép đầu lượt đề xuất là BAT lệch ≤0,5 °C, SKIN lệch ≤1 °C. Đo riêng grass và Tower. `perf60` tự dùng `INPUT_RECORD` và world anchor để lấy clock. **Bỏ hẳn `LARECOMP_VK_PROF` khỏi environment**, kể cả trong bản sao `driver_env`; chuỗi `VK_PROF=0` vẫn bật instrument trong renderer. Bỏ input replay, frame-sync, video, GPUPROF và log từng draw khỏi lượt lấy kết quả. Chỉ chỉnh bản sao scratch. [Benchmark setup](/home/ruri-meiko/TOTKDroid/tools/findx8_autotest.py:4871) · [Profiler bật theo sự hiện diện](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:3366)

```bash
# A/B này so build. Cùng một chính sách pacing ở cả bốn lượt.
a=android/out/libmain-v90b-native-mali9400.so
b="$j"
for save in grass_1795626041 v89_hn_surface_1796348838; do
  n=0
  for arm in A B B A; do
    n=$((n + 1))
    lib="$a"
    if [[ "$arm" == B ]]; then lib="$b"; fi
    qa perf60 --serial "$serial" --so "$lib" --cool-wait \
       --save "$save" --fps-mode 2 --duration 180 --warmup 45 \
       --extra-env LARECOMP_SMART_60_PACE=0 \
       --tag "p60_${save}_${arm}${n}_$run_id"
  done
done
```

- Warm từng build/save cho tới khi xác nhận manifest đúng và steady window không còn batch cold compile. Nếu đổi build làm manifest bị reject, warm lại trước lượt tính điểm. Giữ riêng lượt cold để chấm startup omissions. Với mỗi patch v91, thay A bằng parent và B bằng candidate. Để đo **riêng Smart-60**, dùng cùng một `.so`, đổi duy nhất `SMART_60_PACE=0,1,1,0`. Giữ thermal protection hoạt động.
- Đối chiếu `summary.json`, `telemetry.json`, `clock.tsv`, `game.log`. Runner cắt warmup của `[vk]` theo thời gian từ launch nhưng cắt clock theo thời gian từ khi bắt đầu record. Chọn **cùng cửa sổ world-relative** cho mọi metric. Báo native FPS, P50/P95/P99 frame interval, simulation ratio, draw/pass per frame, compile/skip, GPU memory, RSS, VMA, BAT/SKIN/SOC và W nếu sensor phục vụ được. CPU active, render wall, GPU busy và gcopy chưa thu bằng lượt sạch thì ghi `N/A` và chạy lượt diagnostic riêng. [Hai mốc warmup](/home/ruri-meiko/TOTKDroid/tools/findx8_autotest.py:4973)
- **Quyết định giữ patch:** draw/pass và pose phải tương đương; một tiết kiệm CPU phải hiện ở active CPU hoặc wall tương ứng; một tiết kiệm GPU phải hiện ở timestamp GPU. Nếu chênh A/B nhỏ hơn độ dao động giữa hai lượt A, báo chưa phân biệt được và lặp block. Không cộng ms CPU với ms GPU.
- **Tiêu chí đề xuất cho tuyên bố “60 FPS native, mát” trên một cảnh:** quay ít nhất 30 phút gameplay cùng cảnh ở mode 2, đo clock thật, native FPS ≥59, simulation ratio 0,98–1,02, không có severe skips, báo tỷ lệ present đúng hai refresh cùng P95/P99 và thời gian ở mỗi tier. Dùng **SKIN ≤40 °C sau warmup** làm mục tiêu “mát” đề xuất cho Find X8. Ghi ambient và phương thức làm mát. Kết quả 60 trong RoA không cấp chứng nhận 60 cho Tower; lượt rơi về 40/30 vẫn có thể đạt mục tiêu ổn định nhiệt.

## 6. Soak và ký bản

Runner hiện tạo 17 thao tác/cycle, giới hạn `LARECOMP_INPUT` dưới 15 KB, và dừng theo **frame**. Cộng wall time của nhiều lần mở app sẽ che mất leak theo session. Một cấu hình chạy được trong cùng tiến trình là **48 cycle × 155 s**, input khoảng 12.751 byte, frame đích gồm đệm cuối **224.310**. [Sinh input](/home/ruri-meiko/TOTKDroid/tools/findx8_autotest.py:5056) · [Điều kiện dừng](/home/ruri-meiko/TOTKDroid/tools/findx8_autotest.py:5190)

```bash
qa soak --serial "$serial" --so "$j" --cool-wait \
   --save grass_1795626041 --cycles 5 --cycle-secs 25 \
   --extra-env LARECOMP_FORCE_FPS_MODE=1 --tag "soak_smoke_$run_id"

qa soak --serial "$serial" --so "$j" --cool-wait \
   --save grass_1795626041 --cycles 48 --cycle-secs 155 \
   --extra-env LARECOMP_FORCE_FPS_MODE=1 --tag "soak_2h_$run_id"
```

Trước lượt dài, bổ sung vào `read_telemetry` và vòng soak `tools/findx8_autotest.py:5169` các trường `pid`, process start time, elapsed monotonic, FD, RSS, VMA, GPU memory, số sampler/pipeline active/parked, queue depth, completed seq và mode. Thu FD/maps qua `run-as` hoặc counter của chính process nếu Android hạn chế `/proc`. Kiểm PID **và** start time còn khớp. Ghi lần mở map/layer, inventory, quick switch và trở về gameplay để chứng minh input thực sự tác động.

**Soak PASS khi thỏa đồng thời:**

1. PID/start time không đổi, elapsed đo được **≥7.200 s**, đủ cycle, đạt frame đích, không `FATAL`, crash, device-lost, ANR hoặc đoạn không tiến frame >45 s. Thu exit reason/logcat khi có lỗi. Một lượt dừng vì nhiệt là incomplete.
2. BAT/SKIN có mẫu hợp lệ xuyên suốt, không chạm ngưỡng dừng. Báo peak SOC/SKIN/BAT, W nếu có, RSS/VMA theo thời gian và FPS từng tier. Soak fixed-30 dùng để chứng minh lifetime; chạy thêm soak mode thực tế của candidate khi đánh giá Smart-60, với điều kiện dừng dựa cả **wall time lẫn cycle**.
3. Ở cùng điểm sau warmup trong mỗi cycle, FD quay về baseline sau close; số sampler/pipeline live nằm trong ownership/quota. RSS/VMA có plateau qua các lần lặp cùng workload. Nếu liên tục tăng, ghi slope MiB/h, FD/cycle, VMA/h, object type và điểm không retire. Peak đơn lẻ chưa đủ để quy leak.
3. Kiểm riêng **reboot cùng PID** ở mục 3.1 và GPU readback ở mục 3.3. Soak chỉ mở menu/đi bộ không kích đủ hai lỗi này. Hash save nguồn và hai INI khớp trước/sau; dọn scratch theo nonce.
4. Với mỗi patch hoặc A/B, cập nhật ngay `docs/FINDX8_WIKI.md`: version/MD5, file/hàm/dòng, env, route/pose/cửa sổ, cache state, FPS/P95/P99/sim ratio, CPU/GPU ms, pass/draw, gcopy, RSS/VMA/FD, SOC/SKIN/BAT, ưu/nhược và quyết định giữ/revert. Đính chính dòng Water v90b và bổ sung kết quả Tower v90i hiện lưu. Ghi `N/A` cho trường chưa đo. Đồng bộ roadmap và handoff sau khi hoàn tất QA.

**Chỉ đặt tên bản chốt sau khi đóng P0/P1 và đủ bằng chứng.** Build từ source đã chốt, định danh binary, deploy đúng binary đó, rồi smoke lại trên USB. Nếu binary khác artifact đã qua visual/perf/soak thì chạy lại các gate bị ảnh hưởng.

```bash
cxx=android/totkrecompandroid/app/.cxx/Debug/25161n66/arm64-v8a
obj=android/totkrecompandroid/app/build/intermediates/cxx/Debug/25161n66/obj/arm64-v8a/libmain.so
final=android/out/libmain-v90-native-mali9400.so

"$sdk/cmake/3.31.6/bin/ninja" -C "$cxx" main
"$sdk/ndk/30.0.16248370/toolchains/llvm/prebuilt/linux-x86_64/bin/llvm-strip" \
  --strip-unneeded -o "$final" "$obj"
md5sum "$final"
readelf -n "$final" | rg 'Build ID'
```

**Trạng thái bàn giao hiện tại:** hotlib v90j đã xác minh danh tính. USB Gate 1h còn chặn ở provenance/cách ly Activity. Water v90b là sai cảnh. Tower v90j, `perf60` v90j, soak nhiều giờ và nhiệt ở 60 FPS ngoài trời đều chưa có kết quả đủ để ký `v90`.