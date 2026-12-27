# tools/mali_ref_analyze.py <run dir>... (tools/mali_ref_runs.sh's): world fps from the [vk] lines (frames >= 1300, the save loaded), present intervals from
# SurfaceFlinger --latency (BLAST layer; only intervals between rows of the same capture; world: from the [vk] line
# where frame 1300 is passed + 5 s), BC shadow / residency totals from [texture-trace] lines when present.
import re, sys, os, glob, statistics
WORLD = 1300
def wall(l):
    m = re.match(r'(\d\d)-(\d\d) (\d\d):(\d\d):(\d\d)\.(\d+)', l)
    return int(m.group(3)) * 3600 + int(m.group(4)) * 60 + int(m.group(5)) + int(m.group(6)) / 1000 if m else None
def pct(v, p):
    v = sorted(v); k = (len(v) - 1) * p / 100; f = int(k); c = min(f + 1, len(v) - 1)
    return v[f] + (v[c] - v[f]) * (k - f)
for d in sys.argv[1:]:
    log = open(os.path.join(d, 'log.txt'), encoding='utf-8', errors='replace').read().splitlines()
    w0 = next((wall(l) for l in log if wall(l) is not None), None)
    pts, ww = [], None
    for l in log:
        m = re.search(r'\[vk\] t=([\d.]+) frame (\d+) ([\d.]+) fps', l)
        if m:
            pts.append((float(m.group(1)), int(m.group(2))))
            if ww is None and int(m.group(2)) >= WORLD: ww = wall(l)
    wp = [p for p in pts if p[1] >= WORLD]
    fps = (wp[-1][1] - wp[0][1]) / (wp[-1][0] - wp[0][0]) if len(wp) > 1 else float('nan')
    # SurfaceFlinger
    caps = []
    for f in sorted(glob.glob(os.path.join(d, 'sf_[0-9]*.txt'))):
        rows, el = [], None
        for l in open(f, encoding='utf-8', errors='replace'):
            p = l.split()
            if len(p) == 2 and p[0] == 't': el = int(p[1])
            elif len(p) == 3:
                a = int(p[1])
                if 0 < a < 9e18: rows.append(a)
        if rows and el is not None: caps.append((el, rows))
    iv, sf_fps = {}, float('nan')
    if caps and ww is not None and w0 is not None:
        off = statistics.median(c[1][-1] / 1e9 - c[0] for c in caps)  # (device clock - script seconds)
        el_world = (ww - w0) + 2 + 5
        for el, rows in caps:
            for a, b in zip(rows, rows[1:]):
                if b > a and a / 1e9 - off >= el_world: iv[a] = (b - a) / 1e6
    v = list(iv.values())
    hitch = sum(1 for x in v if x > 200)
    sh = [l for l in log if '[texture-trace] bc-shadow:' in l]
    res = [l for l in log if '[texture-trace] residency:' in l]
    bcl = {}
    for l in log:
        m = re.search(r'live +([\d.]+)MiB peak +([\d.]+)MiB .*?(bc-native|bc1-astc|bc-expand|bc-shadow) +nvn (0x[0-9a-f]+) (\S+) -> (\S+)', l)
        if m: bcl[(m.group(3), m.group(4), m.group(5), m.group(6))] = (float(m.group(1)), float(m.group(2)))
    name = os.path.basename(d.rstrip('/'))
    if v:
        print('%-4s world fps %.2f (%d fr) | present p50 %.1f p95 %.1f p99 %.1f max %.0f ms, %d intervals (%.2f fps), >200ms %d' %
              (name, fps, wp[-1][1] - wp[0][1] if wp else 0, pct(v, 50), pct(v, 95), pct(v, 99), max(v), len(v), 1000 * len(v) / sum(v), hitch))
    else:
        print('%-4s world fps %.2f | no present data' % (name, fps))
    if sh:
        tot = {'res': 0, 'frames': 0, 'wait': 0.0, 'quiet': None}
        for l in sh:
            m = re.search(r'(\d+) resolves in (\d+) of (\d+) frames.*wait ([\d.]+)ms \(max ([\d.]+)ms, frame max ([\d.]+)ms.*windows without one (\d+) of (\d+)', l)
            if m:
                tot['res'] += int(m.group(1)); tot['frames'] += int(m.group(3)); tot['wait'] += float(m.group(4)); tot['quiet'] = (m.group(7), m.group(8))
        print('     bc-shadow: %d resolves, wait %.1f ms over %d frames (%.3f ms a frame), quiet windows %s of %s' %
              (tot['res'], tot['wait'], tot['frames'], tot['wait'] / max(tot['frames'], 1), *(tot['quiet'] or ('?', '?'))))
    if res: print('     ' + res[-1].split('[texture-trace] ')[1])
    for k, (lv, pk) in sorted(bcl.items(), key=lambda x: -x[1][0]): print('       %-9s %s %s -> %s: live %.1f peak %.1f MiB' % (k[0], k[1], k[2], k[3], lv, pk))

# World-only upload CPU by format pair (LARECOMP_TEXTURE_TRACE tables, printed just before each [vk] line)
    kinds, frames, pend, prev = {}, 0, [], None
    for l in log:
        m = re.search(r'\[texture-trace\]   cpu +([\d.]+)ms max +([\d.]+)ms +(\d+) levels .* staging +([\d.]+)MiB (\S+) +nvn (0x[0-9a-f]+) (\S+) -> (\S+)', l)
        if m: pend.append(m.groups()); continue
        m = re.search(r'\[vk\] t=[\d.]+ frame (\d+)', l)
        if m:
            fr = int(m.group(1))
            if prev is not None and prev >= WORLD + 100:
                frames += fr - prev
                for g in pend:
                    a = kinds.setdefault(g[4:], [0.0, 0, 0.0])
                    a[0] += float(g[0]); a[1] += int(g[2]); a[2] = max(a[2], float(g[1]))
            pend, prev = [], fr
    if kinds:
        tot = sum(a[0] for a in kinds.values())
        print('     world upload CPU %.1f ms over %d frames (%.3f ms a frame)' % (tot, frames, tot / max(frames, 1)))
        for k, a in sorted(kinds.items(), key=lambda x: -x[1][0])[:6]:
            print('       %-9s %s %s -> %s: %.3f ms a frame, %d levels, max level %.2f ms' % (k[0], k[1], k[2], k[3], a[0] / max(frames, 1), a[1], a[2]))
