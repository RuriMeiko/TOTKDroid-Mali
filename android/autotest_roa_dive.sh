#!/usr/bin/env bash
# Automated Room of Awakening -> Double Doors -> Opening Sky-Dive -> Great Sky Island benchmark
# Uses an isolated LARECOMP_SAVE_DIR (never touches user's save) and GPU NVDEC video verification.
#
# Modes:
#   1. Capture user route from Room of Awakening (slot_00):
#        bash android/autotest_roa_dive.sh --record [EXTRA_ENV]
#   2. Exact automated replay + GPU video/telemetry analysis:
#        bash android/autotest_roa_dive.sh --replay [TAG] [REC_SECS|auto] [EXTRA_ENV]
#   3. Scripted preset/custom run by save slot (slot_00..slot_05):
#        SAVE_SLOT=slot_04 bash android/autotest_roa_dive.sh [TAG] [EXTRA_ENV] [REC_SECS] [INPUT_SPEC]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
OUTDIR="${WORKDIR:-$REPO_ROOT/android/out/roa_dive}"
mkdir -p "$OUTDIR"

PKG="com.totkrecompandroid.dev"
ACT="$PKG/com.totkrecompandroid.TOTKRecompAndroidActivity"
EXT="/storage/emulated/0/Android/data/$PKG/files"
TRACE_NAME="roa_dive_trace.txt"
TRACE_DEV="$EXT/$TRACE_NAME"
TRACE_HOST="$OUTDIR/$TRACE_NAME"
SAVE_TAR="${SAVE_TAR:-$REPO_ROOT/android/out/findx8-wall-cloud-nr2u/user-save.tar}"
SSH_HOST="${SSH_HOST:-<user>@<host>}"
REMOTE_ADB='$HOME/.local/opt/scrcpy/adb'

RUN_MODE="script"
if [ "${1:-}" = "--record" ]; then
    RUN_MODE="record"
    shift
    TAG="roa_record"
    EXTRA_ENV="${1:-}"
    REC_SECS=0
    CUSTOM_INPUT=""
elif [ "${1:-}" = "--replay" ]; then
    RUN_MODE="replay"
    shift
    TAG="${1:-roa_replay}"
    REC_SECS="${2:-auto}"
    EXTRA_ENV="${3:-}"
    CUSTOM_INPUT=""
else
    TAG="${1:-roa_dive}"
    EXTRA_ENV="${2:-}"
    REC_SECS="${3:-110}"
    CUSTOM_INPUT="${4:-}"
fi

if [ "$RUN_MODE" = "record" ]; then
    SAVE_SLOT="slot_00"
    SDIR="/data/user/0/$PKG/files/roa_dive_rec"
elif [ "$RUN_MODE" = "replay" ]; then
    SAVE_SLOT="slot_00"
    SDIR="/data/user/0/$PKG/files/roa_dive_test"
else
    SAVE_SLOT="${SAVE_SLOT:-slot_04}"
    SDIR="/data/user/0/$PKG/files/roa_dive_test"
fi

# Phase frame boundaries passed to analyzer (overridable via env)
START_FRAME="${START_FRAME:-950}"
DOOR_FRAME="${DOOR_FRAME:-1650}"
DIVE_FRAME="${DIVE_FRAME:-2050}"
LAND_FRAME="${LAND_FRAME:-2650}"

# Title load + per-slot automated route presets (never touch user's real save)
TITLE_INPUT="240:A:5,330:A:5,420:A:5,510:A:5,600:A:5,690:A:5,780:A:5,870:A:5"
case "$SAVE_SLOT" in
    slot_04)
        DEFAULT_INPUT="$TITLE_INPUT,1090:STICK_115:240,1450:STICK_UP:280,1480:X:6,1580:X:6,1780:RSTICK_RIGHT:110,1920:STICK_UP:200,2140:RSTICK_LEFT:130,2300:STICK_UP:200"
        ;;
    slot_01)
        DEFAULT_INPUT="$TITLE_INPUT,1120:A:6,1180:A:6,1240:A:6,1300:A:6,1360:A:6,1420:A:6,1480:STICK_UP:600,1550:A:6,1650:A:6,1750:A:6,1850:A:6,1950:A:6,2050:A:6"
        ;;
    *)
        DEFAULT_INPUT="$TITLE_INPUT"
        ;;
esac
INPUT_SPEC="${CUSTOM_INPUT:-$DEFAULT_INPUT}"

if [ ! -f "$SAVE_TAR" ]; then
    echo "ERROR: missing Room of Awakening save tar: $SAVE_TAR"
    exit 2
fi

# Auto-detect local USB ADB vs SSH wireless ADB for the Find X8 (FINDX8_SERIAL: its adb serial)
FINDX8_SERIAL=${FINDX8_SERIAL:?set FINDX8_SERIAL to the phone's adb serial}
if adb -s "$FINDX8_SERIAL" get-state >/dev/null 2>&1; then
    MODE=local
    SERIAL=$FINDX8_SERIAL
else
    MODE=ssh
    SERIAL=$(ssh -o BatchMode=yes -o ConnectTimeout=10 "$SSH_HOST" "$REMOTE_ADB devices" | awk -v s="$FINDX8_SERIAL" '$1==s && $2=="device"{print $1; exit}' | tr -d '\r')
    if [ -z "$SERIAL" ]; then
        echo "ABORT: Find X8 ($FINDX8_SERIAL) not attached locally or via SSH ($SSH_HOST)"
        exit 44
    fi
fi

adb_do() {
    if [ "$MODE" = local ]; then
        adb -s "$SERIAL" "$@"
    else
        local args="" a
        for a in "$@"; do
            printf -v args "%s %q" "$args" "$a"
        done
        ssh -o BatchMode=yes -o ConnectTimeout=15 -o ServerAliveInterval=10 "$SSH_HOST" "$REMOTE_ADB -s $(printf %q "$SERIAL")$args"
    fi
}

pull_file() {
    local dev_path="$1" host_path="$2"
    if [ "$MODE" = local ]; then
        adb -s "$SERIAL" pull "$dev_path" "$host_path" >/dev/null
    else
        local base
        base="roa_pull_$(basename "$host_path")_$$"
        ssh -o BatchMode=yes "$SSH_HOST" "$REMOTE_ADB -s $(printf %q "$SERIAL") pull $(printf %q "$dev_path") /tmp/$base >/dev/null"
        scp -q -o BatchMode=yes "$SSH_HOST:/tmp/$base" "$host_path"
        ssh -o BatchMode=yes "$SSH_HOST" "rm -f /tmp/$base" || true
    fi
}

push_file() {
    local host_path="$1" dev_path="$2"
    if [ "$MODE" = local ]; then
        adb -s "$SERIAL" push "$host_path" "$dev_path" >/dev/null
    else
        local base
        base="roa_push_$(basename "$host_path")_$$"
        scp -q -o BatchMode=yes "$host_path" "$SSH_HOST:/tmp/$base"
        ssh -o BatchMode=yes "$SSH_HOST" "$REMOTE_ADB -s $(printf %q "$SERIAL") push /tmp/$base $(printf %q "$dev_path") >/dev/null && rm -f /tmp/$base"
    fi
}

# Safety check: unlock + wake + don't hijack other active apps
STATE=$(adb_do shell "dumpsys trust | awk '/deviceLocked=/{if(!f){print; f=1}}'; dumpsys window policy | awk '/showing=/{if(!f){print; f=1}}'; dumpsys power | awk '/mWakefulness=/{if(!f){print; f=1}}'; dumpsys activity activities | awk '/topResumedActivity=/{if(!f){print; f=1}}'" | tr -d '\r' || true)
echo "[$TAG] ($MODE:$SERIAL) mode=$RUN_MODE slot=$SAVE_SLOT pre-check:"
echo "$STATE" | sed 's/^/  /'
if echo "$STATE" | grep -q "deviceLocked=1" || echo "$STATE" | grep -q "showing=true"; then
    echo "ABORT: Device is locked"
    exit 43
fi
if echo "$STATE" | grep -q "mWakefulness=Awake" && echo "$STATE" | grep -q "topResumedActivity="; then
    TOP=$(echo "$STATE" | grep "topResumedActivity=" | head -n 1)
    if [[ "$TOP" != *"Launcher"* ]] && [[ "$TOP" != *"totkrecomp"* ]] && [[ "$TOP" != *"Keyguard"* ]]; then
        echo "ABORT: User is actively using another app: $TOP"
        exit 42
    fi
fi
if ! echo "$STATE" | grep -q "mWakefulness=Awake"; then
    adb_do shell "input keyevent KEYCODE_WAKEUP; sleep 0.5"
fi

# Stage isolated save slot into $SDIR/save_0/slot_00 (never touch user's real save)
TMP_STAGE=$(mktemp -d)
tar xf "$SAVE_TAR" -C "$TMP_STAGE" "save_0/$SAVE_SLOT" "save_0/option.sav"
if [ "$SAVE_SLOT" != "slot_00" ]; then
    mv "$TMP_STAGE/save_0/$SAVE_SLOT" "$TMP_STAGE/save_0/slot_00"
fi
tar -cf "$TMP_STAGE/stage.tar" -C "$TMP_STAGE" save_0/slot_00 save_0/option.sav

adb_do shell "am force-stop $PKG; rm -f $EXT/totkrecomp.log; run-as $PKG rm -rf $SDIR; run-as $PKG mkdir -p $SDIR"
if [ "$MODE" = local ]; then
    adb -s "$SERIAL" shell -T "run-as $PKG tar xf - -C $SDIR save_0/slot_00 save_0/option.sav" < "$TMP_STAGE/stage.tar"
else
    scp -q -o BatchMode=yes "$TMP_STAGE/stage.tar" "$SSH_HOST:/tmp/roa_dive_save.tar"
    ssh -o BatchMode=yes "$SSH_HOST" "$REMOTE_ADB -s $(printf %q "$SERIAL") shell -T 'run-as $PKG tar xf - -C $SDIR save_0/slot_00 save_0/option.sav' < /tmp/roa_dive_save.tar && rm -f /tmp/roa_dive_save.tar"
fi
rm -rf "$TMP_STAGE"

if [ "$RUN_MODE" = "record" ]; then
    adb_do shell "rm -f $TRACE_DEV"
    ENV_STR="LARECOMP_NO_LAUNCHER=1,LARECOMP_NO_USER_INPUT=0,LARECOMP_FPS=30,LARECOMP_SAVE_DIR=$SDIR,LARECOMP_LOG_MALI_FLUSH=1,LARECOMP_INPUT=$TITLE_INPUT,LARECOMP_INPUT_RECORD=$TRACE_DEV,LARECOMP_INPUT_START_FRAME=$START_FRAME,LARECOMP_INPUT_ANCHOR_WORLD=1,LARECOMP_MOTION_TEST=0,0,0"
    [ -n "$EXTRA_ENV" ] && ENV_STR="$ENV_STR,$EXTRA_ENV"
    adb_do shell "am start -n $ACT --es env '$ENV_STR'"
    READY=0
    for i in $(seq 1 90); do
        if adb_do shell "grep -q '\[input\] recording started at frame' $EXT/totkrecomp.log 2>/dev/null"; then
            READY=1
            echo "[$TAG] recording started (t=${i}s)"
            break
        fi
        sleep 1
    done
    if [ "$READY" -ne 1 ]; then
        echo "[$TAG] ERROR: timed out waiting for recording start"
        pull_file "$EXT/totkrecomp.log" "$OUTDIR/${TAG}.log" || true
        exit 1
    fi
    sleep 2
    adb_do shell "ls -lh $TRACE_DEV; tail -n 5 $TRACE_DEV 2>/dev/null || true; grep -E '\[input\]' $EXT/totkrecomp.log | head -n 10"
    echo "[$TAG] READY FOR USER PLAYBACK -> isolated save=$SDIR trace=$TRACE_DEV"
    exit 0
fi

REPLAY_FPS="${REPLAY_FPS:-30}"
if [ "$RUN_MODE" = "replay" ]; then
    if [ -s "$TRACE_HOST" ]; then
        push_file "$TRACE_HOST" "$TRACE_DEV"
    else
        HAS_DEV=$(adb_do shell "[ -s $TRACE_DEV ] && echo YES || echo NO" | tr -d '\r')
        if [ "$HAS_DEV" = "YES" ]; then
            pull_file "$TRACE_DEV" "$TRACE_HOST"
        else
            echo "ERROR: no input trace at $TRACE_HOST or $TRACE_DEV (run --record first)"
            exit 3
        fi
    fi
    if [ "$REPLAY_FPS" = "0" ]; then
        if [ "$REC_SECS" = "auto" ]; then
            ACTIVE_GMS=$(awk '/^[0-9]/{ms=$1; if(n>0){dt=ms-prev; if(dt<0)dt=0; if(dt>50)dt=50; gms+=dt} prev=ms; n++; if(($2!="0x0" && $2!="0") || $3!=0 || $4!=0 || $5!=0 || $6!=0) last_gms=gms} END{print int(last_gms+0)}' "$TRACE_HOST")
            [ "$ACTIVE_GMS" -lt 15000 ] && ACTIVE_GMS=$(awk '/^[0-9]/{ms=$1; if(n>0){dt=ms-prev; if(dt<0)dt=0; if(dt>50)dt=50; gms+=dt} prev=ms; n++} END{print int(gms+0)}' "$TRACE_HOST")
            REC_SECS=$(( ACTIVE_GMS / 1000 + 18 ))
            [ "$REC_SECS" -lt 30 ] && REC_SECS=30
            [ "$REC_SECS" -gt 340 ] && REC_SECS=340
            echo "[$TAG] active game_time=${ACTIVE_GMS}ms -> screenrecord ${REC_SECS}s"
        fi
        ENV_STR="LARECOMP_NO_LAUNCHER=1,LARECOMP_SAVE_DIR=$SDIR,LARECOMP_LOG_MALI_FLUSH=1,LARECOMP_INPUT=$TITLE_INPUT,LARECOMP_INPUT_REPLAY=$TRACE_DEV,LARECOMP_INPUT_START_FRAME=$START_FRAME,LARECOMP_INPUT_ANCHOR_WORLD=1,LARECOMP_INPUT_GAME_SYNC=1,LARECOMP_MOTION_TEST=0,0,0"
    else
        if [ "$REC_SECS" = "auto" ]; then
            ACTIVE_SAMPLES=$(awk '/^[0-9]/{n++; if(($2!="0x0" && $2!="0") || $3!=0 || $4!=0 || $5!=0 || $6!=0) last=n} END{print int(last+0)}' "$TRACE_HOST")
            TOTAL_SAMPLES=$(awk '/^[0-9]/{n++} END{print int(n+0)}' "$TRACE_HOST")
            [ "$ACTIVE_SAMPLES" -lt 450 ] && ACTIVE_SAMPLES="$TOTAL_SAMPLES"
            REC_SECS=$(( ACTIVE_SAMPLES / REPLAY_FPS + 25 ))
            [ "$REC_SECS" -lt 30 ] && REC_SECS=30
            [ "$REC_SECS" -gt 340 ] && REC_SECS=340
            echo "[$TAG] active samples=${ACTIVE_SAMPLES} @ ${REPLAY_FPS}fps (frame-sync) -> screenrecord ${REC_SECS}s"
        fi
        ENV_STR="LARECOMP_NO_LAUNCHER=1,LARECOMP_FPS=$REPLAY_FPS,LARECOMP_SAVE_DIR=$SDIR,LARECOMP_LOG_MALI_FLUSH=1,LARECOMP_INPUT=$TITLE_INPUT,LARECOMP_INPUT_REPLAY=$TRACE_DEV,LARECOMP_INPUT_START_FRAME=$START_FRAME,LARECOMP_INPUT_ANCHOR_WORLD=1,LARECOMP_INPUT_FRAME_SYNC=1,LARECOMP_MOTION_TEST=0,0,0"
    fi
else
    ENV_STR="LARECOMP_NO_LAUNCHER=1,LARECOMP_SAVE_DIR=$SDIR,LARECOMP_LOG_MALI_FLUSH=1,LARECOMP_INPUT=$INPUT_SPEC"
fi
[ -n "$EXTRA_ENV" ] && ENV_STR="$ENV_STR,$EXTRA_ENV"

adb_do shell "am start -n $ACT --es env '$ENV_STR'"

# Wait until world entry / replay start
READY=0
for i in $(seq 1 90); do
    if [ "$RUN_MODE" = "replay" ]; then
        if adb_do shell "grep -q '\[input\] replay started at frame' $EXT/totkrecomp.log 2>/dev/null"; then
            FR=$(adb_do shell "sed -nE 's/.*\[input\] replay started at frame ([0-9]+).*/\1/p' $EXT/totkrecomp.log 2>/dev/null | tail -1" || true)
            READY=1
            echo "[$TAG] replay started at frame ${FR:-?} (t=${i}s)"
            break
        fi
    else
        FR=$(adb_do shell "tail -n 120 $EXT/totkrecomp.log 2>/dev/null" | sed -nE 's/.*\[vk\] t=[0-9.]+ frame ([0-9]+) .*/\1/p' | tail -1 || true)
        if [ -n "$FR" ] && [ "$FR" -ge "$START_FRAME" ]; then
            READY=1
            echo "[$TAG] world ready at frame $FR (t=${i}s)"
            break
        fi
    fi
    sleep 1
done
if [ "$READY" -ne 1 ]; then
    echo "[$TAG] ERROR: timed out waiting for frame $START_FRAME"
    pull_file "$EXT/totkrecomp.log" "$OUTDIR/${TAG}.log" || true
    adb_do shell "am force-stop $PKG; run-as $PKG rm -rf $SDIR" || true
    exit 1
fi

# Sample CPU freqs & thermals every 10s while screenrecord captures video
TELE_FILE="$OUTDIR/${TAG}_telemetry.txt"
: > "$TELE_FILE"
(
    ELAPSED=0
    while [ "$ELAPSED" -lt "$REC_SECS" ]; do
        sleep 10
        ELAPSED=$((ELAPSED + 10))
        SNAP=$(adb_do shell "printf 't+%ds ' $ELAPSED; for p in 0 4 7; do printf 'p%d=%s ' \$p \$(cat /sys/devices/system/cpu/cpufreq/policy\${p}/scaling_cur_freq 2>/dev/null || echo -); done; dumpsys battery | awk '/temperature:/{printf \"bat=%.1fC \", \$2/10}'; dumpsys thermalservice | awk '/Current temperatures from HAL:/{f=1;next} /Current cooling/{f=0} f && /mName=SKIN/{gsub(/.*mValue=/,\"\"); gsub(/,.*/,\"\"); s=\$0} f && /mName=SOC/{gsub(/.*mValue=/,\"\"); gsub(/,.*/,\"\"); c=\$0} END{printf \"skin=%sC soc=%sC\n\", s, c}'" | tr -d '\r' || true)
        echo "$SNAP" >> "$TELE_FILE"
    done
) &
TELE_PID=$!

# Segmented screenrecord (Android caps single recording at 180s)
SEG_LIST="$OUTDIR/${TAG}_segs.txt"
: > "$SEG_LIST"
REMAINING="$REC_SECS"
SEG_IDX=0
while [ "$REMAINING" -gt 0 ]; do
    SEG_LEN="$REMAINING"
    [ "$SEG_LEN" -gt 170 ] && SEG_LEN=170
    SEG_DEV="/data/local/tmp/roa_dive_${TAG}_seg${SEG_IDX}.mp4"
    SEG_HOST="$OUTDIR/${TAG}_seg${SEG_IDX}.mp4"
    adb_do shell "screenrecord --time-limit $SEG_LEN --size 1280x582 --bit-rate 5000000 $SEG_DEV"
    pull_file "$SEG_DEV" "$SEG_HOST"
    adb_do shell "rm -f $SEG_DEV" || true
    echo "file '$SEG_HOST'" >> "$SEG_LIST"
    REMAINING=$((REMAINING - SEG_LEN))
    SEG_IDX=$((SEG_IDX + 1))
done
wait "$TELE_PID" || true

if [ "$SEG_IDX" -eq 1 ]; then
    mv -f "$OUTDIR/${TAG}_seg0.mp4" "$OUTDIR/${TAG}.mp4"
else
    ffmpeg -y -v error -f concat -safe 0 -i "$SEG_LIST" -c copy "$OUTDIR/${TAG}.mp4"
    rm -f "$OUTDIR/${TAG}_seg"*.mp4
fi
rm -f "$SEG_LIST"

# Pull log & clean up phone completely
pull_file "$EXT/totkrecomp.log" "$OUTDIR/${TAG}.log"
adb_do shell "am force-stop $PKG; run-as $PKG rm -rf $SDIR"

python3 "$SCRIPT_DIR/analyze_roa_dive_gpu.py" \
    "$OUTDIR/${TAG}.mp4" "$OUTDIR/${TAG}.log" "$OUTDIR/${TAG}_timeline.jpg" \
    --tele "$TELE_FILE" --postdive-sheet "$OUTDIR/${TAG}_postdive.jpg" \
    --rec-start-frame "$START_FRAME" --door-frame "$DOOR_FRAME" \
    --dive-frame "$DIVE_FRAME" --land-frame "$LAND_FRAME"
