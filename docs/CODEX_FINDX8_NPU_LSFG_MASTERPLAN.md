# Kế hoạch NPU frame generation cho TOTKDroid trên OPPO Find X8

**Phán quyết: đáng làm PoC `30,435 → 60,87 FPS`. Chưa đủ bằng chứng để bật mặc định, để cam kết `40,58 → 121,74 FPS`, hoặc để công bố NPU chạy model trong 1,5–3,5 ms.** Probe cho thấy firmware có một đường ứng viên hoàn chỉnh về mặt API: Neuron Adapter có model, compilation, execution, import `AHardwareBuffer` và sync fence hai chiều. Google cũng liệt kê đích `MT6991` trong backend NeuroPilot của LiteRT. Phép thử quyết định là một convolution cho kết quả đúng, chạy từ **chính tiến trình APK**, đọc tensor do Mali ghi và trả tensor cho Mali qua fence, khi GPU đang có tải. Probe được cung cấp chưa thực hiện phép thử đó. [Google LiteRT cho MediaTek](https://developers.google.com/edge/litert/next/mediatek)

Có ba kết quả ảnh hưởng trực tiếp đến thiết kế:

1. **APK hiện tại target API 36 và manifest nguồn chưa có `<uses-native-library>`.** `run-as` nhìn thấy `/vendor/lib64/libneuron_adapter_mgvi.so` chưa chứng minh `libmain.so` có thể `dlopen` nó. Chỉ đẩy hotlib cũng không thêm được khai báo manifest. NNAPI của NDK là phép đối chứng có thể chạy trước khi đổi APK. [Gradle của app](/home/ruri-meiko/TOTKDroid/android/totkrecompandroid/app/build.gradle.kts:21) · [AndroidManifest.xml](/home/ruri-meiko/TOTKDroid/android/totkrecompandroid/app/src/main/AndroidManifest.xml:24) · [Quy tắc thư viện native của Android](https://developer.android.com/guide/topics/manifest/uses-native-library-element)
2. **Tách HUD là bài toán độc lập với chọn GPU hay NPU.** LSFG cục bộ nhận ảnh cuối của game. Vòng stamina và tên NPC có thể đã được vẽ ngay trong cùng render pass với scene composite. Chuyển model sang NPU mà giữ nguyên điểm lấy ảnh sẽ giữ nguyên nguyên nhân gây rung. [Đường present cục bộ](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/device.c:2037) · [Điều tra draw trong issue #137](https://github.com/mamcjr/TOTKDroid/issues/137)
3. **Mục tiêu khó nhất có thể là warp và phát lại HUD trên Mali, dù CNN chạy đủ nhanh.** Ở `2760×1256`, mỗi ảnh RGBA 4 byte/pixel đã là 13,87 MB. Hai lượt đọc scene và một lượt ghi đích tương ứng 41,60 MB dữ liệu logic cho mỗi ảnh sinh. Hoàn tất lượng công việc đó trong 0,4 ms tương đương 104 GB/s trước flow, HUD và chuyển màu. Cache, nén và tile rendering có thể giảm giao dịch DDR. Phải đo đúng pass trên G925 mới biết giảm được bao nhiêu.

Phạm vi kiểm tra là working tree `exp/reversed-z` tại `e138220`, gồm các sửa đổi cục bộ đang có, Wiki, roadmap, log đã lưu, probe trong câu hỏi và nguồn API gốc. Phiên này không chạy benchmark hay deploy lên điện thoại. File `docs/CODEX_FINDX8_NPU_LSFG_MASTERPLAN.md` hiện dài 0 byte và workspace chỉ cho đọc. Bản kế hoạch đầy đủ nằm dưới đây.

## 1. APK thực sự có thể truy cập những gì?

### 1.1. Thư viện được firmware công bố

Bốn mức cần ghi riêng trong kết quả probe là **có tên trong danh sách public → nạp được trong app → gọi đúng ABI → thực thi đúng trên accelerator đã chọn**. `llvm-nm -D` chứng minh có export. `strings` có thể chỉ là tên mà một thư viện khác định tìm, thông báo lỗi, hoặc code dành cho nền tảng khác. `DT_NEEDED` mô tả phụ thuộc của ELF. Cả ba đều chưa chứng minh inference, zero-copy hay quyền gọi Binder. Android còn áp dụng namespace, nhãn SELinux và quy tắc đóng gói theo target SDK. [AOSP về namespace native](https://source.android.com/docs/core/permissions/namespaces_libraries)

| SONAME trong probe | Chức năng xác định được | Khả năng sử dụng từ `com.totkrecompandroid.dev` |
|---|---|---|
| `libneuron_adapter_mgvi.so` | **Frontend đồ thị NeuroPilot**. Có `NeuronModel_addOperand`, `NeuronModel_addOperation`, `NeuronModel_getSupportedOperationsForDevices`, `NeuronCompilation_createForDevices`, truy vấn padding, `NeuronExecution_setInputFromMemory`, `NeuronExecution_setOutputFromMemory`, `NeuronExecution_startComputeWithDependencies`, `NeuronMemory_createFromAHardwareBuffer` và `NeuronEvent_*SyncFenceFd`. | **Ứng viên chính cho đường fenced trực tiếp.** Public theo probe, symlink đến implementation `mt6991`. Cần manifest tùy chọn, header Android tương thích, rồi kiểm tra device, graph, tensor và fence trong APK. |
| `libneuron_runtime.8.so` | **Runtime cho network đã biên dịch**. `NeuronRuntime_loadNetworkFromBuffer`, `NeuronRuntime_setInput`, `NeuronRuntime_setOutput`, `NeuronRuntime_isFenceSupported`, `NeuronRuntime_inferenceFenced`. Có thêm họ `NeuronRuntimeV2_*` và `NeuronDLAMuxer_*`. Export mang version `VERS_8.0`, một số chức năng mang `VERS_8.2`. | Public theo probe. Hợp lý khi có DLA đúng compiler major, đúng đích, header đúng version và contract I/O. Probe của thư viện này không cho thấy một entry point nhập `AHardwareBuffer*` tương đương Adapter. |
| `libtflite_mtk_vnd.so` | Interpreter TFLite của MediaTek. Các export đáng thử là `ANeuroPilotTFLite_createAdvWithBuffer`, `ANeuroPilotTFLiteOptions_setAcceleratorName`, `ANeuroPilotTFLiteOptions_setDisallowNnApiCpu`, `ANeuroPilotTFLiteOptions_setUseAhwb`, `ANeuroPilotTFLite_setAhwb`, `ANeuroPilotTFLite_isFullyDelegated`, `ANeuroPilotTFLite_invoke`. Export `ANeuroPilotTFLite_bindToDeivce` có đúng lỗi chính tả này. | Ứng viên tốt để thử `.tflite` khi có header khớp. Ghi accelerator, số partition, kết quả `isFullyDelegated` và CPU trace. `setUseAhwb` chỉ là một option. Cần chứng minh interpreter nhận **AHB của app** và trả kết quả trên đó. |
| `libaiboost.so` | Wrapper inference của OPPO, có `AIBoostCreate`, `AIBoostRun`, `AIBoostRunWithGraphName`, `AIBoostGetIOByteSize`, `AIBoostGetInOutInfo`, `AIBoostSetPowLevel`, `AIBoostDestroy`. Chuỗi lỗi cho thấy nhiều backend, pitch/padding, DLA muxer và một đường user DMA-BUF phụ thuộc chế độ. | Public theo probe. Nạp thử được sau khai báo thích hợp. Chỉ gọi khi có header OPPO đúng bản. Chữ ký mangled của `AIBoost_Create(void*&, ModelInfo const&, DeviceInfo const&)` không cung cấp layout của hai struct hoặc prototype wrapper C `AIBoostCreate`. Không đủ căn cứ chọn wrapper này cho đường realtime. |
| `libarmnn_ndk.mtk.vndk.so` | Tên public của runtime Arm NN bản MediaTek. Không có phần export hoặc danh sách backend của thư viện này trong stdin. | Có thể probe loader theo SONAME. Khả năng dispatch tới MDLA, loại tensor và interop với AHB đều chưa xác định. Không tính một lượt Arm NN là lượt NPU nếu chưa biết backend. |
| `libOpenCL.so` | Entry point OpenCL. Có thể dùng header Khronos để resolve `clGetPlatformIDs`, `clGetDeviceIDs`, `clGetDeviceInfo`, kiểm tra loại device và extension thật. | Public theo probe. Nếu enumerator trả Mali GPU thì công việc vẫn cạnh tranh với Vulkan trên Mali. Chỉ ghi nhận NPU nếu có một OpenCL device tương ứng và phép thực thi xác nhận được. |
| `libnir_neon_driver_ndk.mtk.vndk.so`, `libcmdl_ndk.mtk.vndk.so` | Có tên trong danh sách public. Probe không đưa export, header hay mô tả contract ứng dụng. | Kiểm tra nạp được nếu cần hoàn tất inventory. Không có cơ sở dùng trực tiếp làm frontend NPU hoặc gán tốc độ CNN cho hai thư viện này. |
| `libaiboost_llm.so` | Có export session, prompt, token, embedding, batching, ví dụ `AiboostLlmCreateSession`, `AiboostLlmSessionPredict`, `AiboostLlmGetTokenSize`. | Public, phục vụ LLM. API hiện thấy không nhận cặp scene và trả trường chuyển động. |
| Các tên OPPO còn lại | `libsuperNight.oplus.so`, `libAPSClient-cmd-jni-extension.oplus.so`, `libsatellite_audio_jni.oplus.so`, `libortc_so.oplus.so`, `libsoundtouch.oplus.so`, `libsoundtouch_jni.oplus.so`, `libOplusStringJNI-extension.oplus.so`, `libsatellite_ostx_jni.oplus.so`, `libapssuspend-jni.oplus.so`. | Public theo văn bản probe. Không có dump ABI cho từng thư viện trong nhóm này. Chưa thấy contract frame interpolation nào dành cho Vulkan trong dữ liệu đã cung cấp. |

**MGVI được giải mã đến mức nào?** Google thử `libneuron_adapter_mgvi.so` như một biến thể build của **Neuron Adapter**. Trên máy này, các export mô tả toàn bộ vòng đời graph. Chuỗi `APUSysEngine`, `apusysSession_memImport`, `apusysCmd_runFence` và các pass của compiler MDLA giải thích cách implementation có thể đưa graph và buffer xuống APU. Delegate của OPPO cũng tìm chính SONAME này. Đó là đủ để xác định chức năng phần mềm của MGVI. Probe và nguồn chính thức tôi kiểm tra không khai triển bốn chữ cái thành một tên đầy đủ. Cũng không có export nhận hai framebuffer và sinh ảnh nội suy sẵn. Model, flow, HUD và lịch present vẫn do ứng dụng cung cấp. [Loader MediaTek của Google](https://github.com/google-ai-edge/LiteRT/blob/main/litert/vendors/mediatek/neuron_adapter_api.cc)

### 1.2. Implementation riêng của vendor, MFRC và Binder

| Thành phần | Bằng chứng từ Find X8 | Đường tương tác được hỗ trợ |
|---|---|---|
| `libVkLayer_mfrc.so` | `MFRC Vulkan Runtime Version: v3.3.6.15.e`, `VK_LAYER_MFRC`, `VK_MFRC`, `vkInitializeMFRC_MTK`, `vkEnableMFRC_MTK`, `vkGetMFRCStatus_MTK`, `vkUpdateMFRCTexture_MTK`, `vkSetMFRCUIInterpolation_MTK`. Có scene/UI/depth/motion texture, command pool, queue submit và thông báo chỉ quản lý một swapchain cùng lúc. Các tên `vk*` trên nằm trong **strings** của bản trích. | **MediaTek Frame Rate Converter**, một đường vendor riêng có SDK. `ro.vendor.mtk.gpu.game_memc=1` cho biết firmware bật capability. Property trỏ tới `/my_product/etc/extension/mfrc.cfg`, còn `run-as ls` trả `ENOENT`. Chưa biết rule thực, đường fallback, hoặc package có được OEM cho phép. MediaTek công bố color buffer bắt buộc, UI riêng/motion/depth tùy chọn và có quy trình cấp SDK. [FAQ MFRC](https://developer.mediatek.com/MFRC/695150639a8bb35dac3c0609.html) · [Quy trình cấp SDK](https://developer.mediatek.com/MFRC/695151be9a8bb35dac3c060b.html) |
| `libMEOW_mfrc_ext.so` | Có `libGLES_meow.so`, `RecordCmd_gl*`, sửa shader, `MtkGpuMemc::BuildGaussianPyramid`, `LK_TopLayer`, `ForwardWarping`, `MPP_Step0_PreventWarpingIntoGui` và đường `/vendor/etc/memc.cfg`. | Implementation GLES/EGL có dấu hiệu optical flow Lucas–Kanade, warp và bảo vệ GUI. SONAME không nằm trong public list được cung cấp. Các symbol GLES không chứng minh implementation Vulkan dùng cùng thuật toán, và không cung cấp model NPU cho TOTKDroid. |
| `libmagt.so`, service `magt` | `MagtController::magt_set_target_fps`, `magt_predict_workload`, report CPU/GPU/nhiệt, `FO_HINT_FRAME_INTERPOLATION`, `verify_app_license`, `has_feature_permission`, `check_platform_allowed_api`. Có phụ thuộc Binder, thermal, health, private SurfaceFlinger extension. | **MediaTek Adaptive Gaming Technology**. Có SDK cho game và kiểm quyền theo tính năng. `libmagt.so` trong `/system_ext` cho thấy implementation dịch vụ. Hint nội suy chưa chứng minh package được cấp feature hoặc có thể lấy ảnh sinh. [MediaTek MAGT](https://developer.mediatek.com/MAGT) |
| `liboplusAsyncGameEffect.so` | `asyncProcess(... audio_format_t ...)`, `dumpMixedPCM`, `mixDryWetToBuffer`, `processDownsample`, `runNNProcessSync`, phụ thuộc `libaudioprocessing.so`. | Bộ xử lý **âm thanh game**, gồm cả xử lý NN trên luồng audio. Private theo danh sách đã cho. “Async” ở đây mô tả lịch xử lý PCM. |
| `liboplusFastGameEffect.so` | `setGeqGainsAndEnable`, `setVolumeDb`, `isBluetoothDevice`, `process(float*, float*, int)`, profile theo output audio. | Bộ EQ/profile âm thanh game. Không có đầu vào ảnh, flow hoặc swapchain trong dump. |
| `libaiboost_neuron_delegate.so` | Export `TfLiteNeuronDelegateCreate`, `TfLiteNeuronDelegateDelete`, `TfLiteNeuronDelegateOptionsDefault`. Tìm Neuron Adapter, AHB và fence. | SONAME này không có trong public list. Một wrapper vendor có thể nạp nó từ namespace của wrapper. App không tự động có quyền `dlopen` cùng SONAME. |
| `libaiboost_litert.so`, `libaiboost_te.so`, `libneuronusdk_adapter.10.mtk.so` | Bản LiteRT export `LiteRtCreateTensorBufferFromAhwb`, `LiteRtCreateEventFromSyncFenceFd` và dispatch. Bản `_te` mang **SONAME `libaiboost.so`**. Adapter version 10 mang SONAME `libneuronusdk_adapter.so.10` và có các API mới hơn MGVI. | Không có các **tên file này** trong public list được cung cấp. Tên trùng SONAME không xác định được implementation sẽ nạp. Nếu dùng LiteRT, dùng SDK được phân phối cho app và log backend đã chọn. Mẫu chính thức của Google có nhóm runtime v8 nhắm `MT6991`. [Mẫu đóng gói runtime v8](https://github.com/google-ai-edge/litert-samples/blob/main/samples/litert/image_segmentation/kotlin_npu/android/litert_npu_runtime_libraries/mediatek_runtime_v8/src/main/AndroidManifest.xml) |
| `INeuronApusys/default`, `IApuwareUtils/default`, `IGameOptHalService/default` | Service manager thấy tên, `run-as` bị `Permission denied` ở `/dev/apusys`. | Việc service đang chạy không xác lập quyền `find`, `call`, quyền theo UID/package, hoặc contract AIDL cho app. Dùng frontend NNAPI/Neuron/SDK được hỗ trợ. Một lượt inference thành công qua frontend sẽ chứng minh đường đó hoạt động dù app không mở được device node. |
| `IDevice/mtk-mdla_shim`, `IDevice/mtk-neuron_shim`, `IDevice/mtk-dsp_shim` | Cả ba service NN HAL đang hoạt động. | Dùng `ANeuralNetworks_getDeviceCount`, `ANeuralNetworks_getDevice` và `ANeuralNetworksDevice_getName` từ APK. Duyệt tên thực API trả về, sau đó pin **một** device. `mdla`, `neuron` và `dsp` là ba ứng viên logic khác nhau. Không cộng throughput của chúng hoặc mặc định chúng là ba accelerator độc lập. |

**`VK_INSTANCE_LAYERS`, GPU debug layers và `GameManager`.** Phép thử hợp lệ là dùng loader mà TOTKDroid thực sự đã chọn, gọi `vkEnumerateInstanceLayerProperties`, `vkEnumerateInstanceExtensionProperties`, `vkEnumerateDeviceExtensionProperties` và ghi tên/version. Nếu OEM có công bố layer cho tiến trình đó, `ppEnabledLayerNames` có thể yêu cầu layer theo tên đã enumerate. Muốn gọi `vk*MFRC*_MTK` còn cần SDK đúng ABI và quyền do vendor cấp. `VK_INSTANCE_LAYERS` không phải contract Android để mở `/vendor/lib64` hoặc cấp package entitlement. GPU debug layers là cơ chế chẩn đoán cho layer phát triển đủ điều kiện, dùng theo app. `GameManager.getGameMode()` và `setGameState()` trao đổi mode/trạng thái game. Android không cung cấp API `GameManager` để bật MFRC hay cấp quyền vào MAGT. Vì vậy kế hoạch NPU có thể thực hiện độc lập với quyết định của OEM về MFRC. [AOSP về Vulkan loader và layers](https://source.android.com/docs/core/graphics/implement-vulkan) · [Android GameManager](https://developer.android.com/reference/android/app/GameManager)

### 1.3. ABI cụ thể để viết probe

Với APK thử nghiệm, khai báo mỗi thư viện vendor cần thử **bên trong `<application>`**. Ví dụ cho hai đường Neuron:

```xml
<uses-native-library
    android:name="libneuron_adapter_mgvi.so"
    android:required="false" />
<uses-native-library
    android:name="libneuron_runtime.8.so"
    android:required="false" />
```

Dùng cùng mẫu cho `libtflite_mtk_vnd.so`, `libaiboost.so`, `libOpenCL.so` hoặc các SONAME public khác nếu build probe sẽ kiểm tra chúng. `required="false"` cho phép cài APK khi một thư viện vắng mặt. Với `libneuralnetworks.so` của NDK, khai báo vendor này không cần thiết. Kiểm tra **merged manifest của APK cài thực tế**, nhất là khi so bản debug với bản release.

Probe nên chạy từ code native của ứng dụng sau khi được classloader của app nạp. Dùng tên cơ sở, `RTLD_NOW | RTLD_LOCAL` và kiểu hàm lấy từ header. Ví dụ C++ cho đường NNAPI:

```cpp
#include <android/NeuralNetworks.h>
#include <android/hardware_buffer.h>
#include <dlfcn.h>

template<class Fn>
Fn resolve(void* library, const char* name, const char** error) {
    dlerror();
    void* address = dlsym(library, name);
    *error = dlerror();  // Sao chép lỗi vào log trước lần gọi libdl kế tiếp.
    return *error ? nullptr : reinterpret_cast<Fn>(address);
}

struct NnFenceApi {
    decltype(&ANeuralNetworksMemory_createFromAHardwareBuffer) importAhb{};
    decltype(&ANeuralNetworksExecution_setInputFromMemory) bindInput{};
    decltype(&ANeuralNetworksExecution_setOutputFromMemory) bindOutput{};
    decltype(&ANeuralNetworksEvent_createFromSyncFenceFd) importFence{};
    decltype(&ANeuralNetworksExecution_startComputeWithDependencies) submit{};
    decltype(&ANeuralNetworksEvent_getSyncFenceFd) exportFence{};
    decltype(&ANeuralNetworksEvent_wait) wait{};
    decltype(&ANeuralNetworksEvent_free) freeEvent{};
};

// Trong tiến trình APK. Chủ sở hữu giữ handle đến khi worker và mọi event kết thúc.
void* library = dlopen("libneuralnetworks.so", RTLD_NOW | RTLD_LOCAL);
```

Các chữ ký quan trọng phía Android, đã đối chiếu NDK của repo:

```cpp
using NnImportAhb = int (*)(const AHardwareBuffer*, ANeuralNetworksMemory**);
using NnBind = int (*)(ANeuralNetworksExecution*, int32_t,
                       const ANeuralNetworksOperandType*,
                       const ANeuralNetworksMemory*, size_t, size_t);
using NnImportFence = int (*)(int, ANeuralNetworksEvent**);
using NnSubmit = int (*)(ANeuralNetworksExecution*,
                         const ANeuralNetworksEvent* const*,
                         uint32_t, uint64_t, ANeuralNetworksEvent**);
using NnExportFence = int (*)(const ANeuralNetworksEvent*, int*);
```

Với MGVI, biên dịch một translation unit riêng dùng `neuron/api/NeuronAdapter.h` của SDK Android đã khóa phiên bản. Bảng hàm tối thiểu cho PoC:

```cpp
#include <neuron/api/NeuronAdapter.h>

struct NeuronProbeApi {
    decltype(&Neuron_getVersion) version{};
    decltype(&Neuron_getDeviceCount) deviceCount{};
    decltype(&Neuron_getDevice) device{};
    decltype(&NeuronDevice_getName) deviceName{};
    decltype(&NeuronModel_getSupportedOperationsForDevices) supported{};
    decltype(&NeuronCompilation_createForDevices) compileForDevices{};
    decltype(&NeuronCompilation_getInputPaddedSize) inputBytes{};
    decltype(&NeuronCompilation_getOutputPaddedSize) outputBytes{};
    decltype(&NeuronMemory_createFromAHardwareBuffer) importAhb{};
    decltype(&NeuronExecution_setInputFromMemory) bindInput{};
    decltype(&NeuronExecution_setOutputFromMemory) bindOutput{};
    decltype(&NeuronEvent_createFromSyncFenceFd) importFence{};
    decltype(&NeuronExecution_startComputeWithDependencies) submit{};
    decltype(&NeuronEvent_getSyncFenceFd) exportFence{};
    decltype(&NeuronEvent_wait) wait{};
    decltype(&NeuronEvent_free) freeEvent{};
};
```

Resolve tên export cơ sở, ví dụ `dlsym(handle, "Neuron_getVersion")`. Thêm các hàm `create`, `finish`, `free` của model, compilation, memory và execution khi dựng graph. Reference MediaTek cho `Neuron_getVersion(NeuronRuntimeVersion*)`, `Neuron_getDevice(uint32_t, NeuronDevice**)` và `NeuronExecution_startComputeWithDependencies(NeuronExecution*, const NeuronEvent* const*, uint32_t, uint64_t, NeuronEvent**)`, đều trả `int`. Đáng chú ý, reference Adapter ghi **`uint32_t`** cho index của `NeuronExecution_set{Input,Output}FromMemory`, còn NDK NNAPI ghi **`int32_t`**. Dùng `decltype` riêng cho từng backend cũng tránh trộn hai họ opaque handle. [MediaTek API Reference](https://developer.mediatek.com/ai/6423c95ac612745b3a4baa2e.html) · [Cách Google khai báo bảng hàm Adapter](https://github.com/google-ai-edge/LiteRT/blob/main/litert/vendors/mediatek/neuron_adapter_api.h) · [Phiên bản SDK trong LiteRT](https://github.com/google-ai-edge/LiteRT/blob/main/third_party/neuro_pilot/workspace.bzl)

Với **Raw Runtime**, chuỗi gọi trong reference MediaTek là:

```text
NeuronRuntime_create(const EnvOptions*, void**)
→ NeuronRuntime_loadNetworkFromBuffer(void*, const void*, size_t)
→ NeuronRuntime_setInput(void*, uint64_t, const void*, size_t, BufferAttribute)
→ NeuronRuntime_setOutput(void*, uint64_t, void*, size_t, BufferAttribute)
→ NeuronRuntime_isFenceSupported(void*, uint8_t*)
→ NeuronRuntime_inferenceFenced(void*, FenceInfo*)
→ callback hoàn tất → NeuronRuntime_release(void*)
```

`BufferAttribute` truyền **theo giá trị**. Trong reference đã xuất bản, `FenceInfo` có `inputFenceFd`, `fenceFd`, callback, status, thời gian và vùng nội bộ. Sau khi fence báo hiệu, caller phải gọi callback với địa chỉ **chính `FenceInfo` ban đầu** để hoàn tất và đọc kết quả. Lấy layout, kiểu, kích thước và quyền sở hữu FD từ header đúng bản `.8`; không tự dựng struct theo offset `nm`. `@@VERS_8.0` là version của ELF symbol. Probe version dùng `NeuronRuntime_getVersion(NeuronVersion*)`; Adapter có kiểu `NeuronRuntimeVersion` riêng. Hai đường không hoán đổi `FenceInfo` và `NeuronEvent`. [Reference Runtime và Fence của MediaTek](https://developer.mediatek.com/ai/6423c95ac612745b3a4baa2e.html)

Đối với các export OPPO hoặc `vk*MFRC*_MTK` thiếu header phù hợp, kết quả kỹ thuật chính xác nhất là **ghi loader result và symbol presence, để trường `callable_abi` là `unknown`**. Đoán return type của `AIBoostGetVersion`, layout `ModelInfo`, hoặc prototype một lệnh Vulkan riêng có thể làm chính probe crash và cho kết luận sai về quyền truy cập.

## 2. Chi phí LSFG hiện tại và vị trí tách HUD

Đường đang có trong working tree:

```text
TOTK vẽ scene + bloom → vòng stamina/tên NPC → tim/minimap → chuyển màu cuối
                                                                    │
                                                      ảnh game đã có HUD
                                                                    ↓
device.c: vk_present_now → framegen.c: vk_fg_frame → vkCmdBlitImage
      → lsfg_chain_shared → lsfg_chain_generate × số ảnh sinh
      → vk_present_draw → menu_render_again → vkQueuePresentKHR
```

`menu_render_again()` phát lại **ImGui của ứng dụng**. Nó không có draw của vòng stamina, tim hoặc minimap. Build cache Android đang có `TOTK_LSFG=ON`, còn cấu hình chơi Find X8 trong Wiki để LSFG tắt. Backend hiện tại tải shader từ `Lossless.dll` của người dùng. Một CNN phát triển độc lập cần graph và weights có quyền sử dụng riêng. Các module SPIR-V của DLL không phải model `.tflite` hoặc DLA nạp thẳng vào Neuron. [Framegen hiện tại](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/framegen.c:238) · [ImGui overlay](/home/ruri-meiko/TOTKDroid/runtime/ui/menu.mm:1612) · [Cấu hình chơi Find X8](/home/ruri-meiko/TOTKDroid/docs/FINDX8_WIKI.md:27)

**Có thể định lượng số lệnh GPU từ source.** Ở trạng thái warm và có đủ chỗ trên màn, shared stage có `1 + 4×7 + 5 = 34` compute dispatch. Mỗi ảnh sinh thêm `5×7 + 10×3 + 1 = 66` dispatch. Như vậy ×2 có **100**, ×3 có **166** dispatch trên một khoảng giữa hai khung thật, ngoài blit, barriers, draw present và overlay. Dispatch có extent khác nhau. Không thể đổi con số này thành GPU ms bằng một hệ số chung. Tôi chưa thấy timestamp A/B đủ để gán chi phí LSFG hiện hành trên G925. `+0,6–0,9 W` trong roadmap là **ước tính**, không phải số đo NPU hay A/B của backend GPU trên working tree này. [Vòng dispatch thật](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/lsfg/lsfg_chain.c:423) · [Ước tính cũ trong roadmap](/home/ruri-meiko/TOTKDroid/docs/FINDX8_60FPS_ROADMAP.md:61)

**Điểm capture đề xuất:** ngay sau **draw scene+bloom cuối cùng đã thực thi** và trước draw HUD sớm nhất, kể cả khi hai draw cùng pass. `exec.c` có nhận dạng draw phủ màn, ghi RGBA, đọc `RS_SCENE`, ghi `RS_OUT`; `scene_upscale()` có nhận dạng liên quan nhưng phụ thuộc chế độ upscale. Kết hợp shader identity, bound views, extent, viewport, blend và thứ tự draw. Theo dõi ID của draw thật trong **khung hiện tại**. Có đường mở inventory giữ scene cũ mà không chạy lại composite. Không dùng cờ “vừa thấy world”, tên render target hoặc scratch image SGSR làm lifetime của scene history. Log Trạm Quan Sát ghi `2000×896 → 2760×1256`, trong khi Wiki cũng mô tả profile `2400×1120`. Lấy extent, crop và format thực tại runtime. [Nhận dạng draw hiện có](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:17105) · [Trường hợp inventory giữ scene cũ](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/exec.c:3417) · [Log SGSR trên máy](/home/ruri-meiko/TOTKDroid/android/out/pr5test/native60/ground89f_native60/game.log:499)

**PR #149 giải quyết đúng phần nào:** PR nháp phát lại trực tiếp các HUD draw hợp lệ lên scene sinh trong format attachment của game, rồi dùng lại draw chuyển màu cuối. Điều này giữ được chữ, alpha và additive blending tốt hơn cách suy HUD từ hai ảnh nền đen/trắng trong thử nghiệm đầu. Odin 3/Adreno 830 ghi khoảng 59–64 HUD draw, một ảnh sinh, khoảng `30 → 60`, panel 60 Hz. Tác giả báo host wait khoảng 1,5–2,6 ms ở scene boundary và 4,1–5,3 ms ở final output. Hai khoảng chờ này không đo riêng GPU warp và không dự báo G925. [PR #149](https://github.com/mamcjr/TOTKDroid/pull/149)

**Khác biệt quyết định với NPU bất đồng bộ:** PR có thể replay trong khi tài nguyên draw gốc còn hợp lệ. NPU có thể trả flow **sau khi** command list gốc đã submit, descriptor pool đã quay vòng hoặc game đã ghi đè glyph/vertex/UBO. Nên thử theo hai bước:

- Bước đầu, chỉ sinh ảnh khi kết quả đến trong cửa sổ replay hợp lệ. Nếu quá hạn, hiện khung thật, ghi lý do. Cách này đo được cửa sổ thực trước khi đầu tư vào giữ tài nguyên.
- Nếu tỷ lệ bỏ khung cao vì lifetime, giữ một bản mô tả bất biến của **các draw HUD đã xác minh**, snapshot vùng dữ liệu có thể bị ghi đè, giữ reference tới image/view/pipeline/descriptor cho đến GPU fence cuối. Từ chối shader có ghi SSBO, atomic, side effect hoặc texture feedback chưa tái tạo được. HUD có nhân màu, additive hoặc phụ thuộc background cần replay vào scene đích thật. Một texture RGBA premultiplied duy nhất chỉ thích hợp cho nhóm draw đã chứng minh phép blend tương đương.

Kết quả có thể là **HUD sắc nét trên mỗi lần quét 121,74 Hz**. Dữ liệu logic của HUD khách vẫn đổi ở 30,435 hoặc 40,58 Hz. Vòng stamina bám Link có thể hết méo nhưng vẫn nhảy vị trí theo khung thật. Muốn vị trí đó cập nhật thực ở 121,74 Hz cần dữ liệu anchor/camera và xử lý riêng cho widget. PR #149 chưa cung cấp điều đó. [Giới hạn HUD được tác giả ghi nhận](https://github.com/mamcjr/TOTKDroid/issues/137)

## 3. Pipeline đề xuất và contract bộ nhớ

```text
Khung thật N−1 và N
  Scene VkImage ở độ nét gốc, sau scene composite, trước HUD
       ├── giữ scene history đúng format và đúng generation
       └── Mali pack hai scene → tensor NHWC thấp phân giải
                                  │
                       VkBuffer nhập từ AHB BLOB input
                                  │ release → FOREIGN + signal binary semaphore
                                  ↓ sync_fd
                            Neuron / MDLA
                    CNN → flow đến hai nguồn + mask
                                  │
                       AHB BLOB output / VkBuffer
                                  ↓ sync_fd + acquire từ FOREIGN
  Hai scene gốc ───→ Mali sample flow → warp/blend vào attachment màu native
                                      → replay HUD hợp lệ → chuyển màu sRGB của game
                                      → overlay ImGui → acquire/present swapchain

Trong thời gian NPU xử lý cặp (N−1, N), Mali có thể render khung thật N+1.
```

Không thể nội suy cặp `(N, N+1)` trong khi `N+1` chưa tạo xong scene, trừ khi đổi sang **extrapolation**, có đặc tính lỗi và latency khác. Điểm quan trọng của pipeline trên là overlap **đúng cặp** và không chặn queue render của khung thật bằng một fence NPU chưa sẵn sàng.

### 3.1. AHB cho tensor

Đường đầu tiên nên là **`VkImage → shader pack → VkBuffer/AHB BLOB → NPU → AHB BLOB/VkBuffer → shader warp → VkImage`**. Đây là đường chia sẻ allocation giữa GPU và accelerator. Vẫn có lượt GPU pack, đọc/ghi tensor, và có thể có copy nội bộ trong driver. Swapchain image, ảnh optimal-tiled hoặc ảnh AFBC đang có không tự biến thành tensor tuyến tính NHWC.

```cpp
struct SharedTensor {
    AHardwareBuffer* ahb{};
    VkBuffer buffer{VK_NULL_HANDLE};
    VkDeviceMemory memory{VK_NULL_HANDLE};
    uint32_t logicalBytes{};
    uint32_t paddedBytes{};
    uint32_t byteStride[4]{};  // Theo layout compiler/backend đã xác nhận.
};

AHardwareBuffer_Desc makeTensorDesc(uint32_t paddedBytes) {
    AHardwareBuffer_Desc d{};
    d.width = paddedBytes;      // BLOB tính width bằng byte.
    d.height = 1;
    d.layers = 1;
    d.format = AHARDWAREBUFFER_FORMAT_BLOB;
    d.usage = AHARDWAREBUFFER_USAGE_GPU_DATA_BUFFER;
    return d;
}
```

1. Lấy padded size, strides/alignment của backend cho từng input/output. Với NNAPI dùng API alignment/padding khi feature level hỗ trợ; nếu bind cả tail padding, bật chế độ I/O padding đúng contract. Với Adapter dùng `NeuronCompilation_get{Input,Output}PaddedSize` và `...PaddedDimensions`. Cấp phát sau khi biết kết quả compilation. Kiểm overflow trước khi chuyển byte count sang `uint32_t`.
2. Gọi `AHardwareBuffer_isSupported`, `AHardwareBuffer_allocate`, `AHardwareBuffer_describe`. Kiểm tra `vkGetPhysicalDeviceExternalBufferProperties` cho `VK_BUFFER_USAGE_STORAGE_BUFFER_BIT` và `VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID`. Tạo `VkBuffer` với `VkExternalMemoryBufferCreateInfo`, lấy `VkAndroidHardwareBufferPropertiesANDROID`, chọn memory type từ giao `hp.memoryTypeBits & requirements.memoryTypeBits`. Kiểm đủ cả `requirements.size`. Import bằng `VkImportAndroidHardwareBufferInfoANDROID`, dùng `allocationSize = hp.allocationSize`, bind offset 0 và tuân thủ yêu cầu dedicated allocation.
3. Repo có `vk_ahb_import()` cho `VkBuffer`. Tái sử dụng phần import sau khi kiểm hợp đồng size/usage. `device.c` hiện chỉ bật AHB extension khi có biến probe/heap. Thêm điều kiện feature NPU **riêng** ở lúc tạo `VkDevice`, enable `VK_ANDROID_external_memory_android_hardware_buffer`, `VK_EXT_queue_family_foreign` và `VK_KHR_external_semaphore_fd` khi được hỗ trợ. Không cần đổi guest heap BDA của game. [Import hiện có](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/memfd_probe.c:279) · [Điều kiện enable hiện tại](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/device.c:697)
4. Đưa cùng `AHardwareBuffer*` cho `ANeuralNetworksMemory_createFromAHardwareBuffer` hoặc `NeuronMemory_createFromAHardwareBuffer`. Với NNAPI, AHB **non-BLOB** dùng làm I/O phải bind `offset=0, length=0` và driver có quyền từ chối format/usage. Chỉ làm PoC “ảnh AHB trực tiếp” nếu backend công bố contract format cụ thể. Tránh suy DMA-BUF bằng cách lấy `native_handle->data[0]`; AHB là handle opaque, có thể có nhiều FD/plane. `NeuronMemory_createFromFd` chỉ phù hợp khi app thực sự sở hữu một FD có layout và semantics tương thích. [Đặc tả AHB của Khronos](https://docs.vulkan.org/spec/latest/chapters/memory.html#memory-external-android-hardware-buffer) · [Android NNAPI NDK](https://developer.android.com/ndk/reference/group/neural-networks)

### 3.2. Fence và vòng đời slot

| Chặng | Contract cần triển khai |
|---|---|
| Mali bàn giao | Query `vkGetPhysicalDeviceExternalSemaphoreProperties` cho `VK_EXTERNAL_SEMAPHORE_HANDLE_TYPE_SYNC_FD_BIT`, kiểm importable và exportable. Tạo **binary semaphore riêng** với `VkExportSemaphoreCreateInfo`. Sau pack, release ownership các buffer sẽ giao cho accelerator từ queue family Vulkan sang `VK_QUEUE_FAMILY_FOREIGN_EXT`, với scope đúng cho shader writes và lượt dùng trước đó. Submit signal **trước** `vkGetSemaphoreFdKHR`. Export `SYNC_FD` lấy payload một lần; không dùng semaphore WSI `renderFinished` cho việc này. |
| GPU → NN | Với FD hợp lệ, `ANeuralNetworksEvent_createFromSyncFenceFd` nhân đôi FD. App đóng FD của mình sau lời gọi, xử lý lỗi riêng. Reference Neuron Adapter cũng mô tả `NeuronEvent_createFromSyncFenceFd` theo quy tắc dup. Gọi `...Execution_startComputeWithDependencies(exec, deps, count, 0, &done)` trên worker. `duration=0` trong PoC đầu. Static output shape. Đo cả thời gian **lời gọi submit** vì driver có thể thực hiện đồng bộ. |
| NN → GPU | `...Event_getSyncFenceFd(done, &fd)` trả FD thuộc caller khi thành công. Import vào binary semaphore riêng qua `VkImportSemaphoreFdInfoKHR`, `VK_SEMAPHORE_IMPORT_TEMPORARY_BIT`, `SYNC_FD_BIT`. Vulkan nhận quyền sở hữu **khi import thành công**; caller đóng FD khi import thất bại. Submit warp chờ semaphore ở stage đầu tiên đọc flow. Acquire ownership từ `FOREIGN` về đúng queue family trước khi shader truy cập. |
| Thiếu output fence | `ANeuralNetworksEvent_getSyncFenceFd` có thể trả `BAD_DATA` và `-1`. Worker chờ `...Event_wait`, kiểm status, rồi công bố slot ready. **Không import `-1` này vào Vulkan** vì import như vậy biểu diễn payload đã signal. Đường worker vẫn có thể dùng chung bộ nhớ. Báo riêng thời gian host và tỷ lệ deadline miss. |
| Thu hồi | Worker gọi `...Event_wait` cho completion/status và thu hồi tài nguyên execution theo contract. Chỉ tái dùng slot sau khi NPU kết thúc **và** GPU consumer cuối kết thúc. `AHardwareBuffer` phải sống lâu hơn NN memory; NN memory phải sống qua execution. Duy trì `epoch`, `sourceFrameId[2]`, timestep, deadline và GPU retire fence. Khi resize, đổi surface, pause hoặc chuyển mode, bỏ kết quả sai epoch và thu hồi sau fence. |

Nguồn cho quy tắc FD, import và lifetime: [Android NDK Neural Networks](https://developer.android.com/ndk/reference/group/neural-networks) · [Khronos về export semaphore](https://docs.vulkan.org/refpages/latest/refpages/source/VkSemaphoreGetFdInfoKHR.html) · [Khronos về import semaphore](https://docs.vulkan.org/refpages/latest/refpages/source/vkImportSemaphoreFdKHR.html)

Bắt đầu với **ba slot job** để đo overlap, tách khỏi swapchain index và khỏi ba history slot của LSFG cũ. Nếu không còn slot đã retire, bỏ ảnh sinh đến hạn; tiếp tục khung thật. Một worker sở hữu inference handles. Queue Vulkan tiếp tục do chủ sở hữu hiện tại serialize. Đặc biệt, không xếp một `vkQueueSubmit` chờ NPU ở đầu queue duy nhất rồi xếp render `N+1` phía sau nó. Thiết kế đó tự xóa overlap dù không hề gọi `wait` trên CPU.

Nếu chọn **LiteRT MediaTek của Google**, source dispatch đã kiểm tra có AHB registration và gọi `execution_compute` đồng bộ trong `Invoke()`. Phương án thực dụng là worker đợi producer fence, gọi inference, rồi công bố kết quả thành công để render thread submit warp. Chỉ dùng đường fenced hai chiều nếu **backend thực chạy** trả được event/FD tương ứng. Việc `libaiboost_litert.so` export hàm event tổng quát chưa xác nhận MediaTek dispatch bên dưới hỗ trợ nó. [MediaTek Dispatch của LiteRT](https://github.com/google-ai-edge/LiteRT/blob/main/litert/vendors/mediatek/dispatch/dispatch_api.cc) · [Implementation Invoke](https://github.com/google-ai-edge/LiteRT/blob/main/litert/vendors/mediatek/dispatch/litert_dispatch_invocation_context.cc)

## 4. Model, thời gian, băng thông, nhịp màn và điện

### Model đầu tiên

Chọn một **flow-only graph tĩnh** với hai input RGB, hoặc một tensor NHWC 6 kênh. Đầu ra cho timestep `t` gồm bốn thành phần displacement để lấy mẫu từ hai ảnh nguồn và một mask blend/occlusion. Quy định bằng metadata: thứ tự kênh, tọa độ pixel-center, đơn vị displacement, dấu, crop, transfer function, scale và zero-point. Với flow tính bằng pixel ở grid thấp, shader phải đổi riêng trục X/Y theo extent nội dung thật. Một phép thử dịch ảnh ngang và dọc sẽ bắt được lỗi dấu, swap trục và lệch nửa texel trước khi xem gameplay.

Dùng `640×288` cho lượt đầu, `800×360` cho lượt sau. Hai mức chỉ giảm độ phân giải **ước lượng chuyển động**. Ảnh thật, scene dùng để warp, HUD, shadow, `scene_scale` và output giữ profile đồ họa gốc. Canh crop/letterbox theo viewport, không kéo giãn cứ vì model có shape cố định. So INT8 với FP16 trên cùng clip và cùng output resolution. INT8 có ích nếu calibration giữ được chuyển động nhỏ quanh dây cung/cỏ, đồng thời không clip displacement ở cú lia nhanh.

RIFE/IFNet ước lượng **intermediate flow theo timestep**. Graph thực có thể có warp nội bộ, resampling hoặc refinement cần toán tử backend không hỗ trợ. Liệt kê op trước khi chọn model; nếu `GridSample` làm graph rơi về CPU hoặc tách thành nhiều partition, thử graph được huấn luyện cho tập op hỗ trợ. Bỏ một tầng warp của model đã huấn luyện cần kiểm chứng lại chất lượng. Với ×3, một model phụ thuộc `t` thường cần hai lượt ở `1/3` và `2/3`; tái dùng một lượt chỉ đúng nếu thiết kế và huấn luyện model xuất flow phù hợp cho cả hai thời điểm. [Bài báo RIFE của tác giả](https://arxiv.org/abs/2011.06294)

### TOPS và latency

Trang sản phẩm MediaTek xác nhận **NPU 890**. Tôi không có số peak **dense INT8/FP16 TOPS** kèm điều kiện clock, sparsity, cách đếm MAC và sustained power đủ tin cậy để dự báo model này. Probe cũng không chứa số đó. Thước đo có ích hơn là throughput **bắt buộc của graph thực**. [MediaTek Dimensity 9400](https://www.mediatek.com/products/smartphones/mediatek-dimensity-9400)

Ví dụ, nếu graph xuất ra có **2 GMAC** cho một cặp ảnh, quy ước `1 MAC = 2 ops` cho **4 GOP**. Để compute xong trong 3,5 ms cần **1,14 TOPS hữu dụng**; trong 1,5 ms cần **2,67 TOPS hữu dụng**. Với cùng kiến trúc convolution, tăng `640×288 → 800×360` tăng pixel **1,5625×**. Nếu công việc tăng cùng tỷ lệ, yêu cầu lần lượt thành **1,79** và **4,17 TOPS**. Đây là phép tính ngược để chọn graph, chưa phải latency dự đoán của NPU 890. Đo cold compile/load, warm submit, driver/device time nếu có, wall time đến fence, rồi P50/P95/P99 **khi game đang render**.

### I/O tensor và DDR

Giả sử hai RGB input, đầu ra năm kênh FP16 cùng grid, một inference cho một ảnh sinh. Số dưới dùng MB thập phân và chưa tính padding.

| Grid | Hai input INT8 | Hai input FP16 | Flow + mask FP16 | Tổng payload INT8-in / FP16-in |
|---|---:|---:|---:|---:|
| `640×288` | 1,106 MB | 2,212 MB | 1,843 MB | 2,949 / 4,055 MB |
| `800×360` | 1,728 MB | 3,456 MB | 2,880 MB | 4,608 / 6,336 MB |

Ở `640×288`, INT8-in và 40,58 inference/s, payload là **119,7 MB/s**. Đếm GPU ghi input, NPU đọc input, NPU ghi output, GPU đọc output một lần thì khoảng **239,4 MB/s giao dịch logic**. Với hai inference riêng mỗi cặp cho ×3, chi phí tăng tiếp; cache hoặc tái dùng input có thể thay đổi DDR thực. Con số chưa gồm weights, activations tràn SRAM, padding, đọc scene full-res, tile stores, texture filtering và HUD replay. Đo riêng GPU pack, CNN, warp, HUD, final conversion. Chỉ báo “zero-copy nội bộ” nếu backend có trace/counter chứng minh; khi chưa có, cách diễn đạt đúng là **chung AHB, không có CPU readback trong đường ứng dụng**.

### LTPO và input latency

Với chu kỳ panel đã ghi trong Wiki, `T ≈ 8,214 ms`. Dùng số đo của **surface hiện tại**; code đã poll refresh và lấy actual-present feedback. `g_presented_images` đếm present được chấp nhận, chưa đủ chứng minh scanout duy nhất. [Timing của swapchain](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/device.c:1611) · [Số đo panel Find X8](/home/ruri-meiko/TOTKDroid/docs/FINDX8_WIKI.md:14)

| Nguồn thật | Ảnh sinh | Kết quả trên panel `121,74 Hz` |
|---|---:|---|
| `30,435 Hz = panel/4` | 1 mỗi khoảng | `60,87 Hz`, đều **2 tick/ảnh**. Mục tiêu đầu tiên. Với nguồn và panel đúng `30/60`, kết quả là đúng `60`. |
| `40,58 Hz = panel/3` | 1 mỗi khoảng | `81,16` ảnh/s trung bình. **Không có 1,5 tick vật lý**. Ảnh giữ xen kẽ 1 và 2 tick, tức khoảng `8,214/16,428 ms`. Có thể chọn `t` theo tick thật để giảm sai lệch vị trí nhưng khoảng scanout vẫn không đều. |
| `40,58 Hz` | 2 mỗi khoảng | `121,74 Hz`, đều 1 tick/ảnh nếu cả `t=1/3` và `2/3` kịp deadline. Đây là mục tiêu ×3 đáng đo sau ×2. |
| `60,87 Hz = panel/2` | 1 mỗi khoảng | `121,74 Hz`, đều 1 tick/ảnh ở cảnh giữ được native `60,87`. |
| **Đúng `60,00 Hz`** | 1 mỗi khoảng | **`120,00` ảnh/s**. Trên panel cố định `121,74 Hz` còn lệch `1,74` tick/s. Cần pacing/repeat, mode panel phù hợp, hoặc nguồn khóa thực ở `60,87`. |
| `24,48 FPS` ngoài trời đã đo | 1 mỗi khoảng | Trần **48,96 ảnh khác nhau/s** trước chi phí FG. Backend ×2 không thể giữ 60 ảnh/s riêng biệt ở đoạn này. |

Thiết kế interpolation có lookahead. Nếu buffer một khung thật cho nhịp đều, ngân sách độ trễ thêm lần lượt khoảng **32,86 ms** ở `30,435`, **24,64 ms** ở `40,58`, **16,43 ms** ở `60,87`, cộng hoặc trừ phần pipeline hiện có đã che được. SurfaceFlinger, FIFO, queue depth và thời điểm lấy input quyết định input-to-photon thực. Khi chuyển backend, tránh cộng một khung hold mới lên cả delay mà `VK_GOOGLE_display_timing` hiện đã dùng. Đo nút/LED hoặc thao tác cảm ứng có dấu thời gian với camera tốc độ cao. Ảnh sinh không được tick game clock, physics, input hay world frame. [Android về nhịp nội dung và refresh](https://developer.android.com/media/optimize/performance/frame-rate)

### Điện và tính khả thi theo cảnh

Roadmap ghi phép đo ở các lượt cũ khoảng **3,5–4,5 W tại 30,43 native**, **4,6–6,7 W tại 40,58 native**. Mức **7–9 W cho 60 native ngoài trời** là ước tính trong roadmap. Các lượt mới cho thấy v88c đạt **59,28 FPS native** trong Phòng Thức Tỉnh đã ổn định, nhưng chỉ **24,48 FPS**, P95 **47 ms** ở đoạn ngoài trời nặng. Tại Trạm Quan Sát, v89f đạt **43,11 FPS**, P95 **26 ms** khi nhắm 60, và khoảng **30,43–30,44 FPS** ở cửa sổ chế độ 30. Những số này đặt ra ba workload khác nhau để kiểm chứng. [Roadmap và điện đã ghi nhận](/home/ruri-meiko/TOTKDroid/docs/FINDX8_60FPS_ROADMAP.md:34) · [Phòng Thức Tỉnh](/home/ruri-meiko/TOTKDroid/docs/FINDX8_WIKI.md:918) · [Trạm Quan Sát](/home/ruri-meiko/TOTKDroid/docs/FINDX8_WIKI.md:1002)

Điểm hòa vốn cần đo là `P(native30 + pack + NPU + warp + HUD + panel) < P(native60)` **tại cùng cảnh, độ sáng và nhịp hiển thị thực**. Chênh lệch so với `native30` là giá điện của FG. So với `GPU-LSFG ×2` là lợi ích của offload. NPU dùng chung DDR và ngân sách nhiệt SoC, nên một inference 2 ms lúc máy nguội vẫn có thể làm GPU render khung thật chậm đi khi chạy lâu. Ở cảnh vốn giữ native 60, native thường đáng ưu tiên vì lấy input mới trên mỗi khung. Ở cảnh giữ 30 nhưng không giữ 60, NPU ×2 có cơ hội đem lại lợi ích rõ nhất.

## 5. Bốn pha thực thi

### Pha 0 — Chứng minh quyền và backend trong APK

1. Gắn probe opt-in vào đúng entry point native của `com.totkrecompandroid.dev`. Ghi `Build.FINGERPRINT`, Android API, ABI, target SDK, package, build ID hotlib, driver Vulkan đã chọn và merged manifest. Lần đầu thử `libneuralnetworks.so` và enumerate device trên APK hiện tại. Với SONAME vendor, so cùng APK trước/sau bổ sung `<uses-native-library>` bằng bản cập nhật cùng chữ ký.
2. Với mỗi SONAME, ghi `dlopen`, nguyên văn `dlerror`, từng symbol cần dùng và version khi có header. Phân biệt `not visible`, lỗi phụ thuộc, thiếu symbol, thiếu header và `call succeeded`. Với MFRC chỉ enumerate layer/extension qua loader thật và ghi kết quả. Không dựa vào tên file trong `/vendor/lib64`.
3. Dựng graph `CONV_2D` 1×1, shape tĩnh nhỏ, weights khác identity, có nhiều kênh và input không đồng nhất. Tạo kết quả tham chiếu độc lập. Duyệt từng `*-shim`; gọi `ANeuralNetworksModel_getSupportedOperationsForDevices`, `ANeuralNetworksCompilation_createForDevices` với đúng một device, `finish`, execute, so output. Làm phép tương đương với MGVI. Lưu tên device, feature level, loại, version và backend trace nếu lấy được.
4. Kết quả Pha 0 là bảng **APK × backend × graph × numerical result**. Nếu chỉ có CPU hoặc DSP, báo đúng backend đó. Nếu NNAPI chạy trên MDLA nhưng Adapter bị policy/ABI chặn, tiếp tục Pha 1 bằng NNAPI. Nếu cần nhánh dài hạn, LiteRT có tích hợp NeuroPilot chính thức cho MT6991. NNAPI bị deprecate từ API 35 nhưng vẫn là phép thử NDK phù hợp cho máy này. [Android NNAPI](https://developer.android.com/ndk/guides/neuralnetworks) · [LiteRT NeuroPilot](https://developers.google.com/edge/litert/next/mediatek)

**Điều kiện qua pha:** ít nhất một graph cho kết quả đúng trên device được pin, từ tiến trình ứng dụng. `dlopen OK` hoặc `getVersion OK` chưa đạt.

### Pha 1 — PoC AHB + fence, ngoài đường present

1. Tạo các AHB BLOB persistent theo padding thực. Mali ghi pattern khác nhau cho mỗi `{slot, sequence}`; Neuron chạy convolution; Mali đọc output, so với đáp án và ghi về CPU **một checksum hoặc số lỗi nhỏ**. Chỉ trong PoC mới readback dữ liệu chẩn đoán.
2. Đo ba cấu hình cùng graph: host buffer đối chứng, AHB với worker chờ đồng bộ, AHB fenced. Chèn producer delay có kiểm soát và xen kẽ pattern giữa các slot để bắt thiếu fence, đọc frame cũ, lỗi stride và tái dùng output quá sớm. Thử cả lỗi import, app pause, surface recreation và bỏ job quá hạn.
3. Sau warm-up, chạy tối thiểu 1.000 lần ở trạng thái rảnh, rồi cùng một workload Vulkan đại diện game. Ghi P50/P95/P99 cho pack, host submit, inference wall/device, fence-to-consumer, CPU chờ, số FD mở, RSS và allocation. Chạy lại với **graph flow thực**; convolution nhỏ chỉ chứng minh interop.
3. Nếu AHB import được nhưng output sai khi overlap, ưu tiên điều tra stride, quantization, ownership và retirement. Nếu graph đúng nhưng không có output FD, đo worker path riêng. Nếu app không copy nhưng driver có staging, đưa chi phí đó vào ngân sách.

**Điều kiện qua pha:** output đúng trong mọi lượt kiểm tra, không dùng lại slot đang chạy, không tăng FD/RSS theo số frame, và đã có phân bố latency của graph thực dưới tải Mali. Mục tiêu `1,5–3,5 ms` chỉ chuyển thành kết quả sau phép đo này.

### Pha 2 — Flow trên NPU, scene warp và HUD trên Mali

1. Tạo backend thử nghiệm có công tắc riêng, ví dụ **mới đề xuất** `LARECOMP_NPU_FG=0|1`, `LARECOMP_NPU_FG_BACKEND=nnapi|neuron`, `LARECOMP_NPU_FG_MULT=2|3`. Chọn một backend FG tại một thời điểm. Giữ native/off làm mặc định theo Wiki. Không lấy thông số low-res của CNN làm scene resolution.
2. Trước tiên chạy **capture-only** trên TOTK 1.4.3. Đối chiếu ảnh scene ngay sau draw đã xác minh, HUD draw đầu tiên và ảnh cuối. Test world, chạy nhanh, NPC, inventory, map, cutscene, scope và resize. Khi chưa chứng minh scene sạch, trả khung thật.
3. Tích hợp ×2 tại `30,435`. Warp hai scene giữ nguyên độ nét theo flow/mask, khớp color space và sRGB view. Phát lại HUD, dùng lại final color conversion, vẽ ImGui sau cùng. Đánh dấu `real/generated`, source IDs, timestep, desired slot, actual present và nguyên nhân fallback cho từng ảnh.
4. Giữ một scheduler cho WSI. `android_frame_rate()` hiện chọn requested rate dựa vào trạng thái/multiplier của **LSFG cũ**; cho nó đọc backend đang hoạt động. Dùng refresh đo thực, reset lịch và history khi mode đổi. Nếu panel xuống `60,87`, bỏ các synthetic slot không thể quét. [Chỗ yêu cầu frame rate Android](/home/ruri-meiko/TOTKDroid/runtime/nvn/vulkan/device.c:1387)
5. Khi cut, teleport, loading, khoảng giữa khung nguồn quá dài, sai epoch, thiếu HUD resource hoặc miss deadline, trình bày khung thật. Không kéo dài queue để hiện mọi ảnh sinh đã quá hạn. Cho ×3 vào sau khi ×2 có đủ số đo; timestamp riêng **hai** timestep, hai warp và hai lượt HUD replay.
5. Đo GPU query quanh từng hạng mục: capture/tile store, pack, warp, HUD replay, final conversion, host overlay. Đo riêng lần đầu tạo pipeline. Nếu warp đạt `<0,4 ms` nhưng HUD/capture tốn 2 ms, báo tổng chi phí 2+ ms và phần warp riêng.

**Điều kiện qua pha:** actual scanout đạt nhịp dự kiến ở cảnh giữ base rate, khung thật không bị xếp sau job sinh quá hạn, native frame và game clock vẫn đúng, fallback không nội suy HUD cũ.

### Pha 3 — A/B hình ảnh, độ trễ và nhiệt trên Find X8

| Phép đối chiếu | Cần thu |
|---|---|
| Native 30 ↔ GPU-LSFG ×2 ↔ NPU ×2 ↔ native 60 | Cùng save **bản sao**, cùng pose/route, brightness, refresh mode, ambient, trạng thái sạc, cache và đồ họa. Chạy thứ tự A/B/B/A khi có thể. Nếu không có `Lossless.dll` của người dùng, đánh dấu ô GPU-LSFG chưa đo. |
| Shrine nhẹ, Trạm Quan Sát, đường đảo nặng | FPS **thật**, FPS ảnh sinh đúng hạn, số ảnh scanout phân biệt, repeat/drop, P50/P95/P99 actual-present interval, tốc độ mô phỏng. Đối chiếu `VK_GOOGLE_display_timing` với SurfaceFlinger/FrameTimeline khi có track phù hợp. [Perfetto FrameTimeline](https://perfetto.dev/docs/data-sources/frametimeline) |
| Chạy nhanh, lia camera, foreground che nền, cỏ, hạt, nước, sky, inventory | Quay clip đồng bộ. Ưu tiên ROI vòng stamina, tên NPC, HP, chữ và minimap. Đo tách đôi viền, lỗ disocclusion, ghosting, rung vị trí và nhấp nháy. Dùng cảnh native tốc độ cao làm ground truth, bỏ khung giữa rồi tổng hợp lại để so khi có trace cùng thời điểm. |
| Độ trễ và công suất | Input-to-photon, CPU render ms, GPU game ms, GPU FG ms, NPU wall/device ms, passes/draws, `gcopy`, upload, RSS/GPU mem, SOC/SKIN/BAT và W trung bình. Dòng pin × điện áp là ước lượng điện **toàn máy**; ghi chiều dòng, trạng thái sạc và cửa sổ lấy mẫu. |
| Soak và chuyển mode | Chạy qua trạng thái nguội/nóng, battery saver, `121,74 ↔ 60,87 Hz`, pause/resume và recreate swapchain. Theo kỷ luật repo, chỉ khởi chạy khi **BAT < 42,5 °C và SKIN < 46,0 °C**. Ngắt ngay khi **BAT ≥ 43,0 °C hoặc SKIN ≥ 47,0 °C**. Thiếu telemetry thì lượt thermal chưa hợp lệ. [Watchdog trong autotest](/home/ruri-meiko/TOTKDroid/tools/findx8_autotest.py:1227) |

**Tiêu chí chấp nhận đề xuất cho ×2:** đúng tensor và đúng epoch trong toàn bộ bài test; không phát hiện HUD warp ở các ROI đã quan sát; ít nhất 99% slot synthetic đủ điều kiện đến đúng hạn trong cảnh mục tiêu; P95 của **khung thật** không xấu đi quá một tick màn so với native cùng base rate; input-to-photon được công bố; và lợi ích W hoặc GPU headroom so với GPU-LSFG vượt dao động giữa hai lượt đối chứng. Với ×3, áp cùng tiêu chí cho **cả hai** slot. Đây là ngưỡng nghiệm thu tôi đề xuất, chưa phải kết quả Find X8.

Khi có thay đổi native, dùng target `ninja ... main` và strip theo quy trình repo. Thay đổi manifest cần APK cập nhật cùng chữ ký; các vòng native sau đó mới dùng hotlib `code_cache/hotlib/libmain.so`, mode `0555`, xác nhận `MD5_MATCH`. Benchmark dùng cấu hình/save scratch, giữ nguyên save và INI của người chơi. Sau mỗi vòng, ghi version, hàm chạm tới, backend, graph hash, số đo, tác dụng phụ và cờ bật/tắt vào Wiki. Nếu chỉ đo được wall time, ghi `device ms = chưa thu`; nếu phase thất bại, ghi nguyên nhân cụ thể và điều kiện nào phải thay đổi mới đáng thử lại.

**Quyết định đầu tư:** làm **Pha 0 và Pha 1** trước khi port HUD replay. Nếu `640×288` chạy đúng trên MDLA nhưng P95 dưới tải game đã ăn hết thời gian từ scene capture tới synthetic slot đầu, dừng mục tiêu realtime ở graph đó. Nếu graph kịp hạn, phép thử tiếp theo là **`30,435 → 60,87` tại Trạm Quan Sát, có vòng stamina và measured scanout**. Một lượt như vậy trả lời đồng thời bốn câu hỏi quan trọng nhất: APK có dùng được NPU, Mali có thực sự lấy lại thời gian, HUD có hết biến dạng, và điện thoại có giữ được lợi ích sau khi nóng lên.