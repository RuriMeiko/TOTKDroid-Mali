#!/bin/bash
# android/autotest.sh <label> [LARECOMP_X=1,...]: one measured run on the phone over adb, comparable with the others.
#   1. waits until the phone is cool (dumpsys thermalservice: SKIN <= COOL_SKIN and CPU <= COOL_CPU, the app stopped),
#   2. starts the app (PKG, the debug build by default) straight into the game (LARECOMP_NO_LAUNCHER=1) with the given
#      switches, pressing A on the title screen until the last save loads (LARECOMP_INPUT), then leaving the pad alone,
#   3. records the runtime's log and the temperatures every 5 s for SECS seconds, and a screenshot at the end,
#   4. summarises the frames after WARM seconds (fps mean / median / worst 2 s, GPU waits, buffer copies, peak
#      temperatures) into android/out/autotest/results.tsv, one row per run.
# A first save is put in place with: adb shell am start -n $PKG/com.totkrecompandroid.TOTKRecompAndroidActivity
#   --es import_save /sdcard/Download/<save>.zip (debug builds only).
# Example A/B: android/autotest.sh base LARECOMP_BUFCOPY_WAIT=1; android/autotest.sh early
set -uo pipefail
cd "$(dirname "$0")/.."
LABEL=${1:?usage: android/autotest.sh <label> [LARECOMP_X=1,...]}
EXTRA=${2:-}
PKG=${PKG:-com.totkrecompandroid.dev}
SECS=${SECS:-150}
WARM=${WARM:-60}
COOL_SKIN=${COOL_SKIN:-37}
COOL_CPU=${COOL_CPU:-50}
# the same save before every run (the game autosaves as it plays: Continue would start each run somewhere else)
SAVE_ZIP=${SAVE_ZIP:-/sdcard/Download/totk_save_postintro_bench.zip}
OUT=android/out/autotest
mkdir -p "$OUT"
STAMP=$(date +%Y%m%d-%H%M%S)
RUN=$OUT/$STAMP-$LABEL
ACT=$PKG/com.totkrecompandroid.TOTKRecompAndroidActivity

temps() {  # SKIN CPU GPU BATTERY (degrees C)
    adb shell dumpsys thermalservice 2>/dev/null | sed -n '/Current temperatures from HAL/,/Current cooling/p' |
        awk -F'[=,]' '/mName=SKIN/{s=$2} /mName=CPU/{c=$2} /mName=GPU/{g=$2} /mName=BATTERY/{b=$2} END{printf "%s %s %s %s\n", s, c, g, b}'
}

cleanup() {  # (no game left running between or after runs - a forgotten one kept the phone hot)
    adb shell am force-stop com.totkrecompandroid.dev > /dev/null 2>&1
    adb shell am force-stop com.totkrecompandroid > /dev/null 2>&1
    [ -n "${LC:-}" ] && kill "$LC" 2> /dev/null
}
trap cleanup EXIT
trap 'cleanup; exit 130' INT TERM
cleanup
adb shell am kill-all > /dev/null 2>&1  # (cached background apps)
echo "[$LABEL] busiest on the phone: $(adb shell top -b -n 1 -o %CPU,NAME -s 1 2> /dev/null | sed -n 6,8p | tr -s ' ' | tr '\n' ';')"
echo "[$LABEL] cooling down to SKIN <= $COOL_SKIN, CPU <= $COOL_CPU..."
t0=$(date +%s)
while :; do
    # (no phone - the cable out - reads nothing: wait for it, never "cool")
    adb get-state 2> /dev/null | grep -q device || { echo "  waiting for the phone (adb)..."; adb wait-for-device; }
    lvl=$(adb shell dumpsys battery 2> /dev/null | awk '/  level:/{print $2}')
    if [ -n "$lvl" ] && [ "$lvl" -lt "${MIN_BATT:-30}" ]; then  # (a PC's USB port can't keep up with the game: charge first)
        echo "  battery $lvl% < ${MIN_BATT:-30}%: charging"; sleep 120; continue
    fi
    read -r skin cpu gpu bat < <(temps)
    if [[ $skin =~ ^[0-9.]+$ && $cpu =~ ^[0-9.]+$ ]] &&
        awk -v s="$skin" -v c="$cpu" -v S="$COOL_SKIN" -v C="$COOL_CPU" 'BEGIN{exit !(s <= S && c <= C)}'; then break; fi
    echo "  $(($(date +%s) - t0)) s: SKIN $skin CPU $cpu GPU $gpu BAT $bat"
    sleep 30
done
echo "[$LABEL] cool (SKIN $skin CPU $cpu, battery $lvl%, saver $(adb shell settings get global low_power 2> /dev/null)): starting"
if [ -n "$SAVE_ZIP" ]; then  # (the start screen only - LARECOMP_NO_LAUNCHER would load the game before it lands)
    adb logcat -c
    adb shell am start -n "$ACT" --es import_save "$SAVE_ZIP" > /dev/null
    for _ in $(seq 20); do
        sleep 1
        adb logcat -d -s TOTKRecompAndroid:I | grep -q "save imported into" && break
    done
    adb logcat -d -s TOTKRecompAndroid:I | grep -q "save imported into" && echo "[$LABEL] save reset from $SAVE_ZIP" ||
        echo "[$LABEL] WARNING: the save import didn't confirm"
    adb shell am force-stop "$PKG"
    sleep 2
fi

# A on the title screen and at Continue, every 1.5 s from frame 240 to 1100 (the cave save is in the world by ~900)
INPUT=$(awk 'BEGIN{for (f = 240; f <= 1100; f += 90) printf "%s%d:A:6", (f > 240 ? "," : ""), f}')
ENV="LARECOMP_NO_LAUNCHER=1,LARECOMP_DRV_TIMES=1,LARECOMP_INPUT=$INPUT${EXTRA:+,$EXTRA}"
adb logcat -c
adb logcat -v time -s TOTKRecompAndroid:I DEBUG:V libc:F > "$RUN.log" &
LC=$!
adb shell am start -n "$ACT" --es env "$ENV" > /dev/null
echo "t skin cpu gpu bat" > "$RUN.thermal"
for ((t = 0; t < SECS; t += 5)); do
    echo "$t $(temps)" >> "$RUN.thermal"
    sleep 5
done
adb exec-out screencap -p > "$RUN.png"
adb shell am force-stop "$PKG"
kill $LC 2> /dev/null
wait $LC 2> /dev/null

python3 -I - "$RUN" "$LABEL" "$WARM" "$EXTRA" "$OUT/results.tsv" << 'PY'
import os, re, statistics, sys
run, label, warm, extra, table = sys.argv[1], sys.argv[2], float(sys.argv[3]), sys.argv[4], sys.argv[5]
fps, draws, waits, bc = [], [], {}, ''
for line in open(run + '.log', errors='replace'):
    m = re.search(r'\[vk\] t=([\d.]+) frame \d+ ([\d.]+) fps .*?\((\d+) draws', line)
    if m and float(m.group(1)) >= warm:
        fps.append(float(m.group(2))); draws.append(int(m.group(3)))
    m = re.search(r'GPU waits a frame: (.*)', line)
    if m:
        for name, n, ms in re.findall(r'([a-z>() -]+?) ([\d.]+)/([\d.]+)ms', m.group(1)):
            waits.setdefault(name.strip(), []).append(float(ms))
    if 'buffer copies on the CPU' in line:
        bc = line.split('buffer copies on the CPU: ')[1].strip()
crash = sum(1 for l in open(run + '.log', errors='replace') if 'Fatal signal' in l or 'FATAL' in l)
th = [l.split() for l in open(run + '.thermal').read().splitlines()[1:]]
th = [[float(x) for x in r[1:5]] for r in th if len(r) == 5]
peak = [max(r[i] for r in th) for i in range(4)] if th else [0] * 4
top = sorted(((statistics.mean(v[-5:]), k) for k, v in waits.items()), reverse=True)[:2]
row = {
    'run': os.path.basename(run), 'label': label, 'env': extra or '-',
    'fps_mean': f'{statistics.mean(fps):.1f}' if fps else '-', 'fps_median': f'{statistics.median(fps):.1f}' if fps else '-',
    'fps_worst2s': f'{min(fps):.1f}' if fps else '-', 'draws_2s': f'{statistics.mean(draws):.0f}' if draws else '-',
    'top_waits_ms_frame': '; '.join(f'{k} {v:.1f}' for v, k in top) or '-',
    'skin_peak': f'{peak[0]:.1f}', 'cpu_peak': f'{peak[1]:.1f}', 'gpu_peak': f'{peak[2]:.1f}', 'crash': str(crash),
    'bufcopies': bc or '-',
}
new = not os.path.exists(table)
with open(table, 'a') as f:
    if new: f.write('\t'.join(row) + '\n')
    f.write('\t'.join(row.values()) + '\n')
for k, v in row.items(): print(f'{k:20} {v}')
PY
