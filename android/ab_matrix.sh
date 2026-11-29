#!/bin/bash
# A/B test matrix on the Find X8 (TOTKDroid for Mali): every (variant x save scene) gets a cooled-down start, a screen recording,
# a detailed log and temperature samples. Saves are copied to a scratch folder per run so the originals stay intact.
#   matrix.sh <out_dir> <secs> "<variant>=<env,...>;..." "<scene> <scene> ..."
# Example: matrix.sh out 120 "base=LARECOMP_MALI_BDA_HEAP=0;bda=LARECOMP_MALI_BDA_HEAP=1" "op_test_save grass_1795626041"
SERIAL=${SERIAL:-$(adb get-serialno)}; PKG=com.totkrecompandroid.dev; ACT=$PKG/com.totkrecompandroid.TOTKRecompAndroidActivity
FILES=/data/user/0/$PKG/files
OUT=$1; SECS=${2:-120}; VARIANTS=$3; SCENES=$4
mkdir -p "$OUT"
A() { adb -s $SERIAL "$@"; }
DISP=$(A shell dumpsys SurfaceFlinger --display-id | awk '/^Display/{print $2; exit}')
COMMON="LARECOMP_NO_LAUNCHER=1,LARECOMP_VK_PROF=1,LARECOMP_INPUT=240:A:6,330:A:6,420:A:6,510:A:6,600:A:6,690:A:6,780:A:6"
temps() {
    local o; o=$(A shell "dumpsys battery | grep temperature; dumpsys thermalservice | grep -oE 'mValue=[0-9.]+, mType=[0-9]+, mName=(SOC|SKIN)' | head -n 2")
    local b s k
    b=$(echo "$o" | awk '/temperature:/{printf "%.1f", $2/10; exit}')
    s=$(echo "$o" | grep -oE 'mValue=[0-9.]+, mType=[0-9]+, mName=SOC' | head -1 | sed 's/mValue=\([0-9.]*\).*/\1/')
    k=$(echo "$o" | grep -oE 'mValue=[0-9.]+, mType=[0-9]+, mName=SKIN' | head -1 | sed 's/mValue=\([0-9.]*\).*/\1/')
    echo "bat=$b soc=$s skin=$k"
}
cool() {  # until the battery is under 36 C and the skin under 38 C (max 6 min; the SOC sensor reads a fixed 93.7 here)
    for i in $(seq 1 36); do
        t=$(temps); b=$(echo "$t" | sed 's/.*bat=\([0-9.]*\).*/\1/'); k=$(echo "$t" | sed 's/.*skin=\([0-9.]*\).*/\1/')
        awk -v b="$b" -v k="${k:-0}" 'BEGIN{exit !(b < 36 && k < 38)}' && return
        sleep 10
    done
}
IFS=';' read -ra VS <<< "$VARIANTS"
REPS=${REPS:-1}
A shell "svc power stayon usb; input keyevent KEYCODE_WAKEUP; settings put system screen_off_timeout 1800000"
for rep in $(seq 1 $REPS); do for scene in $SCENES; do
  # (alternate the variant order each rep: A B C, then C B A - drift over the session doesn't favour one)
  if [ $((rep % 2)) -eq 0 ]; then ORDER=$(printf '%s\n' "${VS[@]}" | tac); else ORDER=$(printf '%s\n' "${VS[@]}"); fi
  mapfile -t ORD <<< "$ORDER"   # (an array, not a read loop: adb would eat the loop's stdin)
  for v in "${ORD[@]}"; do
    name=${v%%=*}; env=${v#*=}; tag="${scene}__${name}__r${rep}"
    A shell am force-stop $PKG; cool; A shell input keyevent KEYCODE_WAKEUP
    A shell "run-as $PKG sh -c 'rm -rf files/_run && cp -r files/$scene files/_run'"
    A logcat -c
    adb -s $SERIAL logcat -v time -s TOTKRecompAndroid:I DEBUG:V libc:F AndroidRuntime:E > "$OUT/$tag.log" & LC=$!
    echo "$(date +%T) START $tag $(temps)" | tee -a "$OUT/summary.txt"
    A shell "pkill -INT screenrecord" 2>/dev/null; sleep 2
    adb -s $SERIAL shell "screenrecord --display-id $DISP --time-limit $SECS --bit-rate 8000000 /sdcard/Movies/$tag.mp4" > "$OUT/$tag.sr.txt" 2>&1 & SR=$!
    sleep 2
    A shell am start -n $ACT --es env "$COMMON,LARECOMP_SAVE_DIR=$FILES/_run,$env" >/dev/null
    R=done; : > "$OUT/$tag.temps"
    for i in $(seq 1 $((SECS / 10))); do
        sleep 10; echo "t=$((i * 10)) $(temps)" >> "$OUT/$tag.temps"
        grep -qE "Fatal signal|FATAL |FATAL EXCEPTION" "$OUT/$tag.log" && { R=crash; break; }
        A shell pidof $PKG > /dev/null || { R=exited; break; }
    done
    [ "$R" != done ] && sleep 6   # (a crash: let debuggerd's tombstone reach the log before it stops)
    wait $SR 2>/dev/null; sleep 2; A shell am force-stop $PKG; sleep 1; kill $LC 2>/dev/null; wait $LC 2>/dev/null
    A pull /sdcard/Movies/$tag.mp4 "$OUT/$tag.mp4" > /dev/null 2>&1; A shell rm -f /sdcard/Movies/$tag.mp4
    echo "$(date +%T) END   $tag reason=$R $(temps)" | tee -a "$OUT/summary.txt"
  done
done; done
A shell "run-as $PKG rm -rf files/_run"
echo ALL_DONE | tee -a "$OUT/summary.txt"
