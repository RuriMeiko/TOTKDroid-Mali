# libmain.so: the TOTKRecompAndroid runtime for Android, with the
# Vulkan backend and the ImGui UI. The game code is not in it: totkgame.so, generated with gen.py --dyn-base and built
# from the player's own game files, is loaded at run time (docs/las/ANDROID-PORT.md).
cmake_minimum_required(VERSION 3.22)
project(totkrecompandroid C CXX ASM)

set(R ${CMAKE_CURRENT_SOURCE_DIR}/../../../../../..)   # the repository
get_filename_component(R ${R} ABSOLUTE)
set(DEPS ${R}/android/deps/out)                        # android/deps/build_deps.sh
if(NOT EXISTS ${DEPS}/lib/libSDL3.so)
    message(FATAL_ERROR "run android/deps/build_deps.sh first")
endif()
if(NOT TOTK_GEN_DIR)
    message(FATAL_ERROR "TOTK_GEN_DIR (the Gradle build's generated files: smaa_hlsl.inc) is not set")
endif()

include(${R}/android/gamelib_id.cmake)  # (GAMELIB_ID: the same as totkgame.so's, android/gamelib)
message(STATUS "GAMELIB_ID ${GAMELIB_ID}")

add_subdirectory(${R}/third_party/libadrenotools ${CMAKE_BINARY_DIR}/adrenotools)
# Qualcomm's custom drivers on Android 15: an API 36 Binder symbol they import, defined in the driver's namespace
# (android/adreno_binder_compat.c; -z global so the driver's libraries find it)
target_sources(hook_impl PRIVATE ${R}/android/adreno_binder_compat.c)
target_link_options(hook_impl PRIVATE -z global)

add_library(SDL3 SHARED IMPORTED)
set_target_properties(SDL3 PROPERTIES IMPORTED_LOCATION ${DEPS}/lib/libSDL3.so)
add_library(shaderc_shared SHARED IMPORTED)
set_target_properties(shaderc_shared PROPERTIES IMPORTED_LOCATION ${DEPS}/lib/libshaderc_shared.so)

file(GLOB RT_SRC CONFIGURE_DEPENDS ${R}/runtime/*.c ${R}/runtime/hle/*.c ${R}/runtime/services/*.c ${R}/runtime/nvn/*.c
     ${R}/runtime/nvn/maxwell/*.c)
# FFmpeg (android/deps/build_ffmpeg.sh): the game's movies and the start screen's background; without it, neither.
# android/deps/ffmpeg's when it's built (with the Opus decoder: the voices), else android/deps/out's (LASRecompAndroid's)
set(FFMPEG ${R}/android/deps/ffmpeg)
if(NOT EXISTS ${FFMPEG}/lib/libswresample.so)
    set(FFMPEG ${DEPS})
endif()
set(HAVE_FFMPEG FALSE)
if(EXISTS ${FFMPEG}/lib/libavformat.so)
    set(HAVE_FFMPEG TRUE)
    foreach(l avcodec avformat avutil swscale)
        add_library(${l} SHARED IMPORTED)
        set_target_properties(${l} PROPERTIES IMPORTED_LOCATION ${FFMPEG}/lib/lib${l}.so)
    endforeach()
else()
    list(REMOVE_ITEM RT_SRC ${R}/runtime/hle/movie.c)
endif()
file(GLOB VK_SRC CONFIGURE_DEPENDS ${R}/runtime/nvn/vulkan/*.c ${R}/runtime/nvn/vulkan/*.cpp)
# Lossless Scaling frame generation (runtime/nvn/vulkan/lsfg, ported from Eden through Swap2-Native): GPL-3.0-or-later, so a
# libmain.so built with it (the default) is GPL-3.0-or-later as a whole (NOTICE.md). -DTOTK_LSFG=OFF (Gradle
# -PtotkLsfg=false) leaves it out: the rest of TOTKDroid is MIT, and vulkan/framegen.c then reports "not in this build"
option(TOTK_LSFG "Lossless Scaling frame generation (GPL-3.0-or-later)" ON)
if(TOTK_LSFG)
    file(GLOB LSFG_SRC CONFIGURE_DEPENDS ${R}/runtime/nvn/vulkan/lsfg/*.c)
    list(APPEND VK_SRC ${LSFG_SRC})
endif()
file(GLOB UI_SRC CONFIGURE_DEPENDS ${R}/runtime/ui/*.mm)
set(IMGUI ${R}/third_party/imgui)
set(IMGUI_SRC ${IMGUI}/imgui.cpp ${IMGUI}/imgui_draw.cpp ${IMGUI}/imgui_tables.cpp ${IMGUI}/imgui_widgets.cpp
    ${IMGUI}/backends/imgui_impl_sdl3.cpp ${IMGUI}/backends/imgui_impl_vulkan.cpp)

add_library(main SHARED ${RT_SRC} ${R}/runtime/platform/android.c ${VK_SRC} ${UI_SRC} ${IMGUI_SRC}
            ${DEPS}/volk/volk.c ${R}/android/common/guest_window.c ${R}/runtime/native_gate.S
            ${R}/third_party/zstd/zstddeclib.c)  # (zstd: the game's .zs files, ui/touch_controls.mm)
# the UI sources are plain C++ apart from __APPLE__ blocks (compiled as C++ on Android)
set_source_files_properties(${UI_SRC} PROPERTIES LANGUAGE CXX COMPILE_OPTIONS "-xc++")
set_source_files_properties(${R}/runtime/gamelib.c PROPERTIES COMPILE_DEFINITIONS "GAMELIB_ID=\"${GAMELIB_ID}\"")
set_source_files_properties(${R}/runtime/gamebuild.c PROPERTIES COMPILE_DEFINITIONS "GAMELIB_ID=\"${GAMELIB_ID}\"")

target_include_directories(main PRIVATE ${R}/runtime ${R}/runtime/nvn ${IMGUI} ${IMGUI}/backends ${FFMPEG}/include ${DEPS}/include
                           ${DEPS}/volk ${TOTK_GEN_DIR} ${R}/third_party/smaa/Textures ${R}/android/common
                           ${R}/third_party/zstd)
target_compile_definitions(main PRIVATE
    VK_NO_PROTOTYPES VK_USE_PLATFORM_ANDROID_KHR IMGUI_IMPL_VULKAN_USE_VOLK   # Vulkan from the loaded driver (volk)
    VMA_STATIC_VULKAN_FUNCTIONS=0 VMA_DYNAMIC_VULKAN_FUNCTIONS=1
    $<$<BOOL:${TOTK_LSFG}>:TOTK_LSFG>)
if(HAVE_FFMPEG)
    target_link_libraries(main PRIVATE avcodec avformat avutil swscale)
else()
    target_compile_definitions(main PRIVATE LARECOMP_NO_FFMPEG)
endif()
# -O2 -g whatever the Gradle build type (the Android runtime optimization flags): a debug build left the runtime at -O0, about half of the
# game thread's time
target_compile_options(main PRIVATE -O2 -g -fno-strict-aliasing -Wall -Wno-unused-function -Wno-format  # (as on Linux: %llx for uint64_t)
    $<$<COMPILE_LANGUAGE:CXX>:-std=c++17>)
target_link_libraries(main PRIVATE SDL3 shaderc_shared adrenotools android nativewindow log dl m)
# libs2nsr.so: S2NSR / S2NFG's NPU helper (android/s2nsr), loaded only in the app's :npu process (S2nsrService), the one
# program that opens Qualcomm's QNN runtime; the game talks to it over a socket. Only with the SDK (its headers):
# -DQNN_SDK_ROOT (Gradle -PtotkQnn)
if(QNN_SDK_ROOT)
    if(NOT EXISTS "${QNN_SDK_ROOT}/include/QNN/QnnInterface.h")
        message(FATAL_ERROR "QNN_SDK_ROOT=${QNN_SDK_ROOT} has no include/QNN/QnnInterface.h")
    endif()
    add_library(s2nsr SHARED ${R}/android/s2nsr/s2nsr_helper.c)
    target_include_directories(s2nsr PRIVATE "${QNN_SDK_ROOT}/include/QNN" ${R}/runtime/nvn/vulkan)
    target_compile_options(s2nsr PRIVATE -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers)
    target_link_options(s2nsr PRIVATE -Wl,--no-undefined)
    target_link_libraries(s2nsr PRIVATE log dl m)
endif()
# (runtime/hle.h, ipc.h, main.c: tables in named sections found through __start_ / __stop_ symbols)
target_link_options(main PRIVATE -Wl,-z,nostart-stop-gc)
# MW_TRANSLATOR_ID (the translator's sources hashed; runtime/nvn/vulkan/exec.c keys its .smeta files with it), asked on every
# build (mw_translator_id.cmake; from BOTWRecomp b4e80e7)
add_custom_target(mw_translator_id BYPRODUCTS ${CMAKE_BINARY_DIR}/mw/mw_translator_id.h
    COMMAND ${CMAKE_COMMAND} -DR=${R} -DOUT=${CMAKE_BINARY_DIR}/mw/mw_translator_id.h -P ${CMAKE_CURRENT_LIST_DIR}/mw_translator_id.cmake VERBATIM)
add_dependencies(main mw_translator_id)
target_include_directories(main PRIVATE ${CMAKE_BINARY_DIR}/mw)
