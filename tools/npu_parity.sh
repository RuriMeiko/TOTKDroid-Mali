#!/bin/sh
# Builds tools/npu_parity.c and runs it on a phone: tools/npu_parity.sh sr|fg <weights> <vector> [adb serial]
# Needs QNN_SDK_ROOT and ANDROID_NDK (a Snapdragon with Hexagon v73, v75, v79 or v81; HEXAGON=79 by default). Everything goes to
# /data/local/tmp/npu_parity: neither the app nor its files are touched. GOT=<file>: the NPU's outputs are saved there.
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
OUT=${OUT:-/tmp/npu_parity}; V=${HEXAGON:-79}; T=/data/local/tmp/npu_parity; ADB="adb${4:+ -s $4}"
mkdir -p "$OUT"
CC=$(ls "$ANDROID_NDK"/toolchains/llvm/prebuilt/*/bin/aarch64-linux-android31-clang)
"$CC" -O2 -Wall -Wno-unused-function -I "$QNN_SDK_ROOT/include/QNN" -I "$HERE/../runtime/nvn/vulkan" -o "$OUT/npu_parity" "$HERE/npu_parity.c" -llog -ldl -lm
[ "$1" = build ] && exit 0
$ADB shell mkdir -p $T/qnn
$ADB push --sync "$QNN_SDK_ROOT/lib/aarch64-android/libQnnHtp.so" "$QNN_SDK_ROOT/lib/aarch64-android/libQnnHtpPrepare.so" \
    "$QNN_SDK_ROOT/lib/aarch64-android/libQnnHtpV${V}Stub.so" "$QNN_SDK_ROOT/lib/hexagon-v$V/unsigned/libQnnHtpV${V}Skel.so" $T/qnn/ > /dev/null
$ADB push "$OUT/npu_parity" "$2" "$3" $T/ > /dev/null
r=0; $ADB shell "cd $T && chmod 755 npu_parity && LD_LIBRARY_PATH=$T/qnn ./npu_parity $1 $T/qnn $(basename "$2") $(basename "$3") ${GOT:+got.bin}" || r=$?
[ -z "${GOT:-}" ] || $ADB pull $T/got.bin "$GOT" > /dev/null
exit $r
