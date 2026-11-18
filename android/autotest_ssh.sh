#!/bin/bash
# android/autotest_ssh.sh <label> [LARECOMP_X=1,...]: unified local-USB / wireless / SSH+ADB benchmark harness for OPPO Find X8.
#   ADB_MODE=auto (default): uses local `adb` if ADB_SERIAL is attached (or connects if ip:port), else SSH to SSH_HOST.
#   RESTORE_SAFE=1 (default): restores totk_save_postintro_SAFE.zip on exit/interrupt after bench run.
#   --push-lib [path/to/libmain.so]: zero-touch hot-deploy libmain.so into <code_cache>/hotlib/libmain.so (chmod 400).
#   --clear-lib: remove <code_cache>/hotlib/libmain.so so bundled APK libmain.so is used.
#   --install-apk [path/to/app.apk]: install APK (local/SSH) via pm install -r and auto-clear code_cache/hotlib.
#   --sync-files: sync bench/SAFE save zips, user_crisp.ini, and totk_trace_w2_SAFE.txt to phone (local/SSH).
set -uo pipefail
cd "$(dirname "$0")/.."

SSH_HOST=${SSH_HOST:-rurimeiko@100.117.57.37}
ADB_BIN=${ADB_BIN:-'$HOME/.local/opt/scrcpy/adb'}
LOCAL_ADB=${LOCAL_ADB:-adb}
ADB_SERIAL=${ADB_SERIAL:-856D59B6DAEIKZV8}
ADB_CONNECT=${ADB_CONNECT:-}
ADB_MODE=${ADB_MODE:-auto}
PKG=${PKG:-com.totkrecompandroid.dev}
ACT=$PKG/com.totkrecompandroid.TOTKRecompAndroidActivity
SAFE_ZIP=${SAFE_ZIP:-/sdcard/Download/totk_save_postintro_SAFE.zip}
SAVE_ZIP=${SAVE_ZIP:-/sdcard/Download/totk_save_postintro_bench.zip}
RESTORE_SAFE=${RESTORE_SAFE:-1}
HOTLIB=${HOTLIB:-1}
DEFAULT_HOTLIB=android/totkrecompandroid/app/build/intermediates/stripped_native_libs/debug/stripDebugDebugSymbols/out/lib/arm64-v8a/libmain.so
DEFAULT_APK=android/out/totk-dev-hydrogen-w4.apk

resolve_adb_mode() {
    if [ -n "$ADB_CONNECT" ] && [ "$ADB_SERIAL" = "856D59B6DAEIKZV8" ]; then
        ADB_SERIAL="$ADB_CONNECT"
    fi
    if [ "$ADB_MODE" = "local" ] || [ "$ADB_MODE" = "ssh" ]; then
        RESOLVED_MODE="$ADB_MODE"
    elif "$LOCAL_ADB" -s "$ADB_SERIAL" get-state 2>/dev/null | grep -q '^device$'; then
        RESOLVED_MODE=local
    elif [[ "$ADB_SERIAL" == *:* ]] && "$LOCAL_ADB" connect "$ADB_SERIAL" >/dev/null 2>&1 &&
         "$LOCAL_ADB" -s "$ADB_SERIAL" get-state 2>/dev/null | grep -q '^device$'; then
        RESOLVED_MODE=local
    else
        RESOLVED_MODE=ssh
    fi
    if [ "$RESOLVED_MODE" = "ssh" ] && [[ "$ADB_SERIAL" == *:* ]]; then
        ssh -o BatchMode=yes -o ConnectTimeout=10 "$SSH_HOST" "$ADB_BIN connect $ADB_SERIAL" >/dev/null 2>&1 || true
    fi
}

adb_cmd() {
    if [ "${RESOLVED_MODE:-ssh}" = "local" ]; then
        "$LOCAL_ADB" -s "$ADB_SERIAL" "$@"
    else
        local args="" a
        for a in "$@"; do
            printf -v args "%s %q" "$args" "$a"
        done
        ssh -o BatchMode=yes -o ConnectTimeout=10 -o ServerAliveInterval=10 -o ServerAliveCountMax=3 "$SSH_HOST" "$ADB_BIN -s $ADB_SERIAL$args"
    fi
}

restore_safe_fn() {
    resolve_adb_mode
    adb_cmd shell "am force-stop $PKG" >/dev/null 2>&1 || true
    adb_cmd logcat -G 16M >/dev/null 2>&1 || true
adb_cmd logcat -c >/dev/null 2>&1 || true
    adb_cmd shell "am start -n '$ACT' --es import_save '$SAFE_ZIP'" >/dev/null
    local ok=0 _
    for _ in $(seq 25); do
        sleep 1
        if adb_cmd logcat -d -s TOTKRecompAndroid:I | grep -q "save imported into"; then
            ok=1; break
        fi
    done
    adb_cmd shell "am force-stop $PKG" >/dev/null 2>&1 || true
    if [ "$ok" = "1" ]; then
        echo "[restore-safe] Restored $PKG save from $SAFE_ZIP and force-stopped ($RESOLVED_MODE)."
        return 0
    else
        echo "[restore-safe] ERROR: save import did not confirm ($RESOLVED_MODE)!" >&2
        return 1
    fi
}

adb_push_file() {
    local src="$1" dst="$2"
    [ -f "$src" ] || { echo "[push] ERROR: missing $src" >&2; return 1; }
    if [ "${RESOLVED_MODE:-ssh}" = "local" ]; then
        "$LOCAL_ADB" -s "$ADB_SERIAL" push "$src" "$dst" >/dev/null
    else
        local stage="/tmp/totk_push_$$_$(basename "$src")"
        scp -q -o BatchMode=yes -o ConnectTimeout=15 "$src" "$SSH_HOST:$stage" || return 1
        adb_cmd push "$stage" "$dst" >/dev/null
        local rc=$?
        ssh -o BatchMode=yes -o ConnectTimeout=10 "$SSH_HOST" "rm -f $stage" >/dev/null 2>&1 || true
        return "$rc"
    fi
}

push_lib_fn() {
    local so_path="${1:-$DEFAULT_HOTLIB}"
    if [ ! -f "$so_path" ]; then
        echo "[push-lib] ERROR: library not found: $so_path" >&2
        return 1
    fi
    local want_sz
    want_sz=$(wc -c < "$so_path" | tr -d ' ')
    resolve_adb_mode
    adb_cmd shell "am force-stop $PKG" >/dev/null 2>&1 || true
    adb_push_file "$so_path" /data/local/tmp/libmain.so || return 1
    local got_sz
    got_sz=$(adb_cmd shell "
        run-as $PKG sh -c 'mkdir -p code_cache/hotlib && rm -f code_cache/hotlib/libmain.so && cp /data/local/tmp/libmain.so code_cache/hotlib/libmain.so && chmod 400 code_cache/hotlib/libmain.so && wc -c < code_cache/hotlib/libmain.so' && rm -f /data/local/tmp/libmain.so
    " | tr -d '\r ')
    if [ "$got_sz" = "$want_sz" ]; then
        echo "[push-lib] Installed hotlib ($got_sz bytes, chmod 400) for $PKG ($RESOLVED_MODE): $so_path"
        return 0
    else
        echo "[push-lib] ERROR: size mismatch (want=$want_sz got=$got_sz) via $RESOLVED_MODE" >&2
        return 1
    fi
}

clear_lib_fn() {
    resolve_adb_mode
    adb_cmd shell "am force-stop $PKG && run-as $PKG rm -rf code_cache/hotlib" >/dev/null
    echo "[clear-lib] Cleared code_cache/hotlib for $PKG ($RESOLVED_MODE); bundled libmain.so active."
}

install_apk_fn() {
    local apk_path="${1:-$DEFAULT_APK}"
    if [ ! -f "$apk_path" ]; then
        echo "[install-apk] ERROR: APK not found: $apk_path" >&2
        return 1
    fi
    resolve_adb_mode
    adb_cmd shell "am force-stop $PKG" >/dev/null 2>&1 || true
    # Always remove older hotlib BEFORE/AFTER full APK install so it never shadows the APK's bundled libmain.so.
    adb_cmd shell "run-as $PKG rm -rf code_cache/hotlib" >/dev/null 2>&1 || true
    adb_push_file "$apk_path" /data/local/tmp/totk_install.apk || return 1
    local res
    res=$(adb_cmd shell "pm install -r /data/local/tmp/totk_install.apk; rc=\$?; rm -f /data/local/tmp/totk_install.apk; exit \$rc" 2>&1)
    local rc=$?
    adb_cmd shell "run-as $PKG rm -rf code_cache/hotlib" >/dev/null 2>&1 || true
    if [ "$rc" -ne 0 ] || ! printf '%s' "$res" | grep -q 'Success'; then
        echo "[install-apk] ERROR ($RESOLVED_MODE, rc=$rc): $res" >&2
        return 1
    fi
    echo "[install-apk] Installed $apk_path and cleared code_cache/hotlib ($RESOLVED_MODE): $res"
}

sync_files_fn() {
    resolve_adb_mode
    local files_dir="/sdcard/Android/data/$PKG/files"
    adb_cmd shell "mkdir -p /sdcard/Download '$files_dir'" >/dev/null 2>&1 || true
    [ -f android/out/totk_save_postintro_SAFE.zip ] && adb_push_file android/out/totk_save_postintro_SAFE.zip "$SAFE_ZIP"
    [ -f android/out/totk_save_postintro_SAFE.zip ] && adb_push_file android/out/totk_save_postintro_SAFE.zip "$SAVE_ZIP"
    [ -f android/out/user_crisp.ini ] && adb_push_file android/out/user_crisp.ini /sdcard/Download/totk_w3_crisp.ini
    [ -f android/out/totk_trace_w2_SAFE.txt ] && adb_push_file android/out/totk_trace_w2_SAFE.txt "$files_dir/totk_trace_w2.txt"
    echo "[sync-files] Synced SAFE/bench saves, totk_w3_crisp.ini, and totk_trace_w2.txt ($RESOLVED_MODE)."
}

if [ "${1:-}" = "--restore-safe" ]; then
    restore_safe_fn
    exit $?
fi
if [ "${1:-}" = "--push-lib" ]; then
    push_lib_fn "${2:-}"
    exit $?
fi
if [ "${1:-}" = "--clear-lib" ]; then
    clear_lib_fn
    exit $?
fi
if [ "${1:-}" = "--install-apk" ]; then
    install_apk_fn "${2:-}"
    exit $?
fi
if [ "${1:-}" = "--sync-files" ]; then
    sync_files_fn
    exit $?
fi

LABEL=${1:?usage: android/autotest_ssh.sh <label> [LARECOMP_X=1,...]}
EXTRA=${2:-}
SECS=${SECS:-150}
WARM=${WARM:-60}
COOL_SKIN=${COOL_SKIN:-39.0}
COOL_CPU=${COOL_CPU:-50}
MIN_BATT=${MIN_BATT:-30}
OUT=android/out/autotest
mkdir -p "$OUT"
STAMP=$(date +%Y%m%d-%H%M%S)
RUN=$OUT/$STAMP-$LABEL
NEED_RESTORE=0

sample_telemetry() {
    # Single adb shell invocation returning:
    # SKIN CPU GPU BAT STATUS HEADROOM P0_KHZ P4_KHZ P7_KHZ CUR_MA VOL_MV
    adb_cmd shell '
        th=$(dumpsys thermalservice 2>/dev/null)
        st=$(printf "%s\n" "$th" | awk -F": " "/Thermal Status:/{print \$2; exit}")
        hr=$(cmd thermalservice headroom 0 2>/dev/null | grep -oE "[0-9]+(\.[0-9]+)?" | head -n1)
        vals=$(printf "%s\n" "$th" | sed -n "/Current temperatures from HAL/,/Current cooling/p" |
            awk -F"[=,]" "/mName=SKIN/{s=\$2} /mName=CPU/{c=\$2} /mName=GPU/{g=\$2} /mName=BATTERY/{b=\$2} END{printf \"%s %s %s %s\", s, c, g, b}")
        p0=$(cat /sys/devices/system/cpu/cpufreq/policy0/scaling_cur_freq 2>/dev/null)
        p4=$(cat /sys/devices/system/cpu/cpufreq/policy4/scaling_cur_freq 2>/dev/null)
        p7=$(cat /sys/devices/system/cpu/cpufreq/policy7/scaling_cur_freq 2>/dev/null)
        cma=$(cat /sys/class/power_supply/battery/current_now 2>/dev/null)
        vmv=$(cat /sys/class/power_supply/battery/voltage_now 2>/dev/null)
        printf "%s %s %s %s %s %s %s %s\n" "${vals:-- - - -}" "${st:--}" "${hr:--}" "${p0:--}" "${p4:--}" "${p7:--}" "${cma:--}" "${vmv:--}"
    ' 2>/dev/null
}

sample_threads() {
    local t="$1"
    adb_cmd shell "
        pid=\$(pidof $PKG 2>/dev/null | awk '{print \$1}')
        if [ -n \"\$pid\" ]; then
            echo \"=== t=$t pid=\$pid (ps -T) ===\"
            ps -T -o TID,PSR,%CPU,COMM -p \$pid 2>/dev/null
            echo \"=== t=$t pid=\$pid (top -H) ===\"
            top -H -b -n 1 -p \$pid 2>/dev/null | head -n 30
        else
            echo \"=== t=$t pid=NONE ===\"
        fi
    " >> "$RUN.threads" 2>/dev/null
}

stop_remote_logcat() {
    [ "${RESOLVED_MODE:-ssh}" = "ssh" ] || return 0
    ssh -o BatchMode=yes -o ConnectTimeout=5 "$SSH_HOST" "pkill -f '[a]db -s $ADB_SERIAL logcat' >/dev/null 2>&1 || true" >/dev/null 2>&1 || true
}

cleanup() {
    adb_cmd shell "am force-stop com.totkrecompandroid.dev; am force-stop com.totkrecompandroid" >/dev/null 2>&1 || true
    [ -n "${LC:-}" ] && kill "$LC" 2>/dev/null || true
    stop_remote_logcat
    if [ "$RESTORE_SAFE" = "1" ] && [ "$NEED_RESTORE" = "1" ]; then
        NEED_RESTORE=0
        restore_safe_fn || true
    fi
}
trap cleanup EXIT
trap 'cleanup; exit 130' INT TERM

resolve_adb_mode
cleanup
adb_cmd shell "am kill-all" >/dev/null 2>&1 || true
echo "[$LABEL] adb_mode=$RESOLVED_MODE serial=$ADB_SERIAL pkg=$PKG secs=$SECS warm=$WARM"
echo "[$LABEL] busiest on phone: $(adb_cmd shell 'top -b -n 1 -o %CPU,NAME -s 1 2>/dev/null | sed -n 6,8p | tr -s " " | tr "\n" ";"' 2>/dev/null)"
echo "[$LABEL] cooling down to SKIN <= $COOL_SKIN, CPU <= $COOL_CPU (MIN_BATT=$MIN_BATT%)..."

t0=$(date +%s)
while :; do
    resolve_adb_mode
    if ! adb_cmd get-state 2>/dev/null | grep -q '^device$'; then
        echo "  waiting for phone (ADB_MODE=$ADB_MODE)..."
        sleep 5
        continue
    fi
    batt=$(adb_cmd shell "dumpsys battery 2>/dev/null" | awk '
        /  level:/{lvl=$2}
        /AC powered:/{ac=$3}
        /USB powered:/{usb=$3}
        /Max charging current:/{cur=$4}
        END{printf "%s %s %s %s", lvl, ac, usb, cur}')
    read -r lvl ac usb cur <<< "$batt"
    if [ -n "$lvl" ] && [ "$lvl" -lt "$MIN_BATT" ]; then
        echo "  battery $lvl% < $MIN_BATT%: charging (ac=$ac usb=$usb cur=$cur)"; sleep 60; continue
    fi
    read -r skin cpu gpu bat tstat hr p0 p4 p7 cur_ma vol_mv < <(sample_telemetry)
    if [[ $skin =~ ^[0-9.]+$ && $cpu =~ ^[0-9.]+$ ]] &&
        awk -v s="$skin" -v c="$cpu" -v S="$COOL_SKIN" -v C="$COOL_CPU" 'BEGIN{exit !(s <= S && c <= C)}'; then
        break
    fi
    echo "  $(($(date +%s) - t0))s: SKIN $skin CPU $cpu GPU $gpu BAT $bat (hr=$hr)"
    sleep 20
done

saver=$(adb_cmd shell "settings get global low_power" 2>/dev/null | tr -d '\r')
echo "[$LABEL] cool (SKIN=$skin CPU=$cpu GPU=$gpu BAT=$bat hr=$hr batt=$lvl% ac=$ac usb=$usb cur=$cur saver=$saver mode=$RESOLVED_MODE): starting"

if [ -n "$SAVE_ZIP" ]; then
    NEED_RESTORE=1
    adb_cmd logcat -G 16M >/dev/null 2>&1 || true
adb_cmd logcat -c
    adb_cmd shell "am start -n '$ACT' --es import_save '$SAVE_ZIP'" >/dev/null
    ok=0
    for _ in $(seq 25); do
        sleep 1
        if adb_cmd logcat -d -s TOTKRecompAndroid:I | grep -q "save imported into"; then
            ok=1; break
        fi
    done
    if [ "$ok" = "1" ]; then
        echo "[$LABEL] save reset from $SAVE_ZIP"
    else
        echo "[$LABEL] WARNING: save import didn't confirm"
    fi
    adb_cmd shell "am force-stop '$PKG'" >/dev/null
    sleep 2
fi

INPUT_SEQ=${INPUT_SEQ:-$(awk 'BEGIN{for (f = 240; f <= 1400; f += 90) printf "%s%d:A:6", (f > 240 ? "," : ""), f}')}
ENV="LARECOMP_NO_LAUNCHER=1,LARECOMP_DRV_TIMES=1,LARECOMP_INPUT=$INPUT_SEQ${EXTRA:+,$EXTRA}"

adb_cmd logcat -G 16M >/dev/null 2>&1 || true
adb_cmd logcat -c
adb_cmd logcat -v time -s TOTKRecompAndroid:I DEBUG:V libc:F > "$RUN.log" &
LC=$!

HOTLIB_ARG=""
if [ "$HOTLIB" = "0" ]; then
    HOTLIB_ARG="--es no_hotlib 1"
fi

adb_cmd shell "input keyevent KEYCODE_WAKEUP; wm dismiss-keyguard" >/dev/null 2>&1 || true
adb_cmd shell "am start -n '$ACT' --es env '$ENV' $HOTLIB_ARG" >/dev/null
echo "t skin cpu gpu bat status headroom p0_khz p4_khz p7_khz cur_ma vol_mv" > "$RUN.thermal"
: > "$RUN.threads"

start_s=$(date +%s)
next_s=$start_s
seen_pid=0
SHOT_TS=${SHOT_TS:-"15 20 85"}
for ((t = 0; t < SECS; t += 5)); do
    line=$(sample_telemetry)
    echo "$t $line" >> "$RUN.thermal"
    pid_now=$(adb_cmd shell "pidof $PKG" 2>/dev/null | awk '{print $1}' | tr -d '\r')
    if [ -n "$pid_now" ]; then
        seen_pid=1
    elif [ "$seen_pid" = "1" ] && [ "$t" -ge 10 ]; then
        echo "[$LABEL] WARNING: $PKG exited early at t=${t}s; stopping run."
        break
    fi
    for st in $SHOT_TS; do
        if [ "$t" -eq "$st" ]; then
            adb_cmd exec-out screencap -p > "${RUN}-t${t}.png" 2>/dev/null || true
        fi
    done
    if [ "$t" -eq "$WARM" ] || [ "$t" -eq "$((WARM + 30))" ] || [ "$t" -eq "$((SECS - 15))" ]; then
        sample_threads "$t"
    fi
    next_s=$((next_s + 5))
    now_s=$(date +%s)
    rem=$((next_s - now_s))
    [ "$rem" -gt 0 ] && sleep "$rem"
done

adb_cmd exec-out screencap -p > "$RUN.png"
adb_cmd shell "am force-stop '$PKG'" >/dev/null
kill "$LC" 2>/dev/null || true
wait "$LC" 2>/dev/null || true
stop_remote_logcat
LC=""

if [ "$RESTORE_SAFE" = "1" ] && [ "$NEED_RESTORE" = "1" ]; then
    NEED_RESTORE=0
    restore_safe_fn || true
fi

python3 -I - "$RUN" "$LABEL" "$WARM" "$EXTRA" "$OUT/results_ssh.tsv" << 'PY'
import os, re, statistics, sys

run, label, warm, extra, table = sys.argv[1], sys.argv[2], float(sys.argv[3]), sys.argv[4], sys.argv[5]
fps, max_ms, draws, passes, dispatches, chained, flushes, vk_wait, upload_mb, fbcopy, fbread, fbbreaks = (
    [] for _ in range(12)
)
waits, bc = {}, ''
first_world_t = None

vk_re = re.compile(
    r'\[vk\] t=([\d.]+) frame (\d+) ([\d.]+) fps max (\d+)ms level \S+ '
    r'\((\d+) draws, (\d+) skipped, (\d+) passes, (\d+) dispatches \((\d+) chained\), '
    r'(\d+) flushes, wait (\d+)ms, compile \d+ \(waited \d+ms\), '
    r'fbcopy (\d+) \(read (\d+), breaks (\d+)\), upload ([\d.]+)MB'
)

for line in open(run + '.log', errors='replace'):
    m = vk_re.search(line)
    if m:
        t = float(m.group(1))
        d = int(m.group(5))
        if first_world_t is None and d >= 30000:
            first_world_t = (t, int(m.group(2)), d)
        if t >= warm:
            fps.append(float(m.group(3)))
            max_ms.append(int(m.group(4)))
            draws.append(d)
            passes.append(int(m.group(7)))
            dispatches.append(int(m.group(8)))
            chained.append(int(m.group(9)))
            flushes.append(int(m.group(10)))
            vk_wait.append(int(m.group(11)))
            fbcopy.append(int(m.group(12)))
            fbread.append(int(m.group(13)))
            fbbreaks.append(int(m.group(14)))
            upload_mb.append(float(m.group(15)))
    m = re.search(r'GPU waits a frame: (.*)', line)
    if m:
        for name, n, ms in re.findall(r'(.+?)\s+(\d+(?:\.\d+)?)/(\d+(?:\.\d+)?)ms(?:\s+|$)', m.group(1)):
            waits.setdefault(name.strip(), []).append(float(ms))
    if 'buffer copies on the CPU: ' in line:
        bc = line.split('buffer copies on the CPU: ')[1].strip()

crash = sum(1 for l in open(run + '.log', errors='replace') if 'Fatal signal' in l or 'FATAL' in l)

th_rows = []
for l in open(run + '.thermal').read().splitlines()[1:]:
    cols = l.split()
    if len(cols) >= 10:
        th_rows.append(cols)

def fvals(idx, min_t=0):
    out = []
    for r in th_rows:
        if float(r[0]) >= min_t:
            try:
                out.append(float(r[idx]))
            except ValueError:
                pass
    return out

skin_v = fvals(1)
cpu_v = fvals(2)
gpu_v = fvals(3)
hr_v = fvals(6)
p0_v = [x / 1000.0 for x in fvals(7, warm)]
p4_v = [x / 1000.0 for x in fvals(8, warm)]
p7_v = [x / 1000.0 for x in fvals(9, warm)]

top = sorted(((statistics.mean(v[-5:]), k) for k, v in waits.items()), reverse=True)[:3]

row = {
    'run': os.path.basename(run),
    'label': label,
    'env': extra or '-',
    'fps_mean': f'{statistics.mean(fps):.1f}' if fps else '-',
    'fps_median': f'{statistics.median(fps):.1f}' if fps else '-',
    'fps_worst2s': f'{min(fps):.1f}' if fps else '-',
    'max_ms_peak': f'{max(max_ms)}' if max_ms else '-',
    'max_ms_mean': f'{statistics.mean(max_ms):.1f}' if max_ms else '-',
    'draws_2s': f'{statistics.mean(draws):.0f}' if draws else '-',
    'passes_2s': f'{statistics.mean(passes):.0f}' if passes else '-',
    'dispatches_2s': f'{statistics.mean(dispatches):.0f}' if dispatches else '-',
    'upload_mb_2s': f'{statistics.mean(upload_mb):.1f}' if upload_mb else '-',
    'fbcopy_2s': f'{statistics.mean(fbcopy):.1f}' if fbcopy else '-',
    'fbbreaks_2s': f'{statistics.mean(fbbreaks):.1f}' if fbbreaks else '-',
    'vk_wait_ms_2s': f'{statistics.mean(vk_wait):.1f}' if vk_wait else '-',
    'top_waits_ms_frame': '; '.join(f'{k} {v:.1f}' for v, k in top) or '-',
    'skin_peak': f'{max(skin_v):.1f}' if skin_v else '-',
    'cpu_peak': f'{max(cpu_v):.1f}' if cpu_v else '-',
    'gpu_peak': f'{max(gpu_v):.1f}' if gpu_v else '-',
    'headroom_peak': f'{max(hr_v):.2f}' if hr_v else '-',
    'p0_p4_p7_mhz': f'{statistics.mean(p0_v):.0f}/{statistics.mean(p4_v):.0f}/{statistics.mean(p7_v):.0f}' if p0_v and p4_v and p7_v else '-',
    'crash': str(crash),
    'bufcopies': bc or '-',
}

new = not os.path.exists(table)
with open(table, 'a') as f:
    if new:
        f.write('\t'.join(row) + '\n')
    f.write('\t'.join(row.values()) + '\n')

if first_world_t:
    print(f'first_world_entry    t={first_world_t[0]}s frame={first_world_t[1]} draws_2s={first_world_t[2]}')
for k, v in row.items():
    print(f'{k:20} {v}')
PY
