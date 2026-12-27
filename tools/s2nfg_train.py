#!/usr/bin/env python3
"""Trains S2NFG's network (runtime/nvn/vulkan/s2nfg.c, Video > Neural frame generation, on a Snapdragon's NPU) from the
frames LARECOMP_S2NFG_DUMP writes, and writes its weights, for <app files>/npu/s2nfg.nfgw. After Swap2-Native's
s2nfg_train.py (the same author), for the scene without its HUD, which TOTKDroid hands to the network.

The idea (ANVIL, arXiv 2603.26835; the prior here is the game's depth and camera): in a burst of frames 1/60 s apart, the
frames f-2 and f are what the phone has at 30 fps, and f+1 (extrapolation, the default) or f-1 (interpolation, --mode 1)
is the frame it has to make: the truth. The generated camera is the truth frame's own in training (--camera truth): what
is left between the aligned frames and the truth is then what the network is for, what moves by itself and what the move
uncovers. The table is also given with the phone's camera (made from the two frames': s2nfg.c generate).

The model, as the phone runs it:
  GPU (s2/s2nfg.comp PASS 0, here pass01): both frames moved to the generated camera by their depth, 8 channels in 1/255
      steps: N aligned RGB, a mask of what stayed in place (the HUD's test), P aligned RGB, the guard's distrust
  NPU (android/s2nsr/s2nsr_helper.c fg_net): a small U-Net, 4 channels out, uint8 (q - 128) / 255: a residual RGB, a blend
  GPU (PASS 1, here compose): t = clamp(prior + 2 blend, -1, 1): N aligned towards P aligned (t > 0) or towards N in
      place (t < 0), plus the residual; N in place where the guard or the picture's edge asks for it
The last quarter of the epochs runs with the NPU's 8 bits simulated, so the network learns to live with them.

Held out: whole places (folders; whole bursts when there is only one), one in five or those --hold names, never trained on. The table: L1 (1/255), PSNR, L1 where the guard distrusts the
alignment (what moves by itself), the horizontal and vertical differences' L1, and the sharpness (the picture's
differences over the truth's: under 1 is blur). Against the network: the newest frame repeated (what no frame generation
shows), the two real frames around the truth blended, and the alignment alone (S2NFG without the network).
--report writes the table as JSON.

A frame, nfg-<serial>.bin, little-endian: "NFGD", uint32 version 3, uint32 w, h, int32 zero_one, yup, swz, uint32 serial,
double vp[4][4] (row-major), w*h*4 bytes the finished picture (RGBA8), w*h float the depth, w*h*4 half floats the scene
without its HUD, in linear light. The weights: s2nsr_helper.c, "NFGW" 1.

Usage: s2nfg_train.py <folder, or a folder of folders>[,<folder>...] <out.nfgw> [--epochs N] [--hold <folder names>] [--mode 0|1] [--preview <folder>] [--report <json>]
       [--vector <file>]  (a network input and the output expected from the NPU, for tools/npu_parity.c)
Runs on Apple silicon (MPS), CUDA or the CPU; needs torch and numpy, and pillow for --preview. The frames and the weights
come from the game's output: keep them out of this repository.
"""
import argparse, glob, json, os, struct, sys, time
import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F

# s2nsr_helper.c k_fg_shape: op, k, stride, cin, cout, relu, src, add
SHAPE = [(0, 3, 1, 8, 16, 1, 0, 0), (0, 3, 2, 16, 32, 1, 1, 0), (0, 3, 1, 32, 32, 1, 2, 0), (0, 3, 2, 32, 64, 1, 3, 0),
         (0, 3, 1, 64, 64, 1, 4, 0), (0, 3, 1, 64, 64, 1, 5, 0), (0, 1, 1, 64, 32, 1, 6, 0), (1, 0, 0, 32, 32, 1, 7, 3),
         (0, 3, 1, 32, 32, 1, 8, 0), (0, 1, 1, 32, 16, 1, 9, 0), (1, 0, 0, 16, 16, 1, 10, 1), (0, 3, 1, 16, 16, 1, 11, 0),
         (0, 3, 1, 16, 4, 0, 12, 0)]
HID, HOLE, RIM = 1.15, 4.0, 2.0  # s2nfg.comp's


# ---------- the frames
def to_srgb(c):
    return np.where(c < 0.0031308, 12.92 * c, 1.055 * np.maximum(c, 0.0031308) ** (1 / 2.4) - 0.055)


def to_linear(c):
    return np.where(c < 0.04045, c / 12.92, ((c + 0.055) / 1.055) ** 2.4)


def measure_gain(scene, full):
    """s2nfg.comp PASS 2: finished picture = sRGB(gain x scene), the ratio most texels agree on; None: no agreement"""
    s, f = scene[::4, ::4].reshape(-1), full[::4, ::4].reshape(-1)
    k = (s > 0.03) & (s < 0.97)
    r = to_linear(f[k]) / s[k]
    r = r[r < 2]
    if len(r) < 200:
        return None
    n = np.convolve(np.histogram(r, 256, (0, 2))[0], np.ones(5), 'same')
    at = int(n.argmax())
    if n[at] * 3 < len(r):
        return None
    near = r[(r >= (at - 2) / 128) & (r < (at + 3) / 128)]
    return float(near.mean())


def load_frame(path):
    with open(path, 'rb') as f:
        d = f.read()
    if d[:4] != b'NFGD' or struct.unpack_from('<I', d, 4)[0] != 3:
        raise ValueError(f'{path}: not a frame with its scene apart (NFGD 3)')
    w, h, zo, yup, swz, serial = struct.unpack_from('<IIiiiI', d, 8)
    n, o = w * h, 160
    if len(d) != o + 16 * n:
        raise ValueError(f'{path}: {len(d)} bytes')
    vp = np.array(struct.unpack_from('<16d', d, 32)).reshape(4, 4)
    full = np.frombuffer(d, np.uint8, n * 4, o).reshape(h, w, 4)[..., :3].astype(np.float32) / 255
    z = np.frombuffer(d, np.float32, n, o + 4 * n).reshape(h, w).copy()
    scene = np.frombuffer(d, np.float16, n * 4, o + 8 * n).reshape(h, w, 4)[..., :3].astype(np.float32)
    return dict(w=w, h=h, zo=zo, yup=yup, serial=serial, vp=vp, full=full, scene=scene, z=z, gain=measure_gain(scene, full))


def reproj(vp, g, zo):  # scene_cam.h cam_reproj
    r = g @ np.linalg.inv(vp)
    if not zo:
        r[:, 3] -= r[:, 2]
        r[:, 2] *= 2
    return r


def cut(a, b):
    """cam_cut: 8 m or 0.6 rad between two frames is another place (measured on the camera: the matrices grow with the map's coordinates)"""
    at = lambda m: np.linalg.solve(m[[0, 1, 3], :3], -m[[0, 1, 3], 3])
    d = lambda m: m[3, :3] / np.linalg.norm(m[3, :3])
    return np.linalg.norm(at(a) - at(b)) > 8 or d(a) @ d(b) < np.cos(0.6)


def z_inf(vp, zo):  # cam_depth_inf
    a, w = vp[2, :3], vp[3, :3]
    al = float(a @ w) / float(w @ w)
    return al if zo else 0.5 * al + 0.5


# ---------- PASS 0 and PASS 1 at the work size (s2/s2nfg.comp)
def ndc(uv, yup):
    return torch.stack([2 * uv[..., 0] - 1, (1 - 2 * uv[..., 1]) if yup else (2 * uv[..., 1] - 1)], -1)


def uv_of(n, yup):
    return torch.stack([0.5 * n[..., 0] + 0.5, (0.5 - 0.5 * n[..., 1]) if yup else (0.5 * n[..., 1] + 0.5)], -1)


def sample(img, uv, mode='bilinear'):
    return F.grid_sample(img[None], (uv * 2 - 1)[None], mode=mode, padding_mode='border', align_corners=False)[0]


def at(img, uv):
    return sample(img[None], uv, 'nearest')[0]


def smoothstep(a, b, x):
    t = ((x - a) / (b - a)).clamp(0, 1)
    return t * t * (3 - 2 * t)


def dif(a, b):
    return (a - b).abs().amax(0)


def q8(t):
    return (t.clamp(0, 1) * 255).round() / 255


class View:
    """what both passes share: the picture's grid, its sizes and the depth's sense"""
    def __init__(self, h, w, full_w, yup, zo, inf, dev):
        ys, xs = torch.meshgrid(torch.arange(h, device=dev), torch.arange(w, device=dev), indexing='ij')
        self.g = torch.stack([(xs + 0.5) / w, (ys + 0.5) / h], -1).float()
        self.wsz = torch.tensor([w, h], device=dev).float()
        self.fsz = torch.tensor([full_w, full_w * h / w], device=dev).float()
        self.yup, self.zo, self.inf = yup, zo, inf

    def near(self, z):
        return (z - self.inf).abs()

    def moved(self, s, z, r):
        n = ndc(s, self.yup)
        p = torch.stack([n[..., 0], n[..., 1], z, torch.ones_like(z)], -1) @ r.T
        ok = p[..., 3] > 1e-6
        m = uv_of(p[..., :2] / p[..., 3:4].clamp(min=1e-6), self.yup)
        ze = p[..., 2] / p[..., 3].clamp(min=1e-6)
        return torch.where(ok[..., None], m, s), ok, ze if self.zo else 0.5 * ze + 0.5

    def source(self, g, dep, r):
        s, okall = g, torch.ones(g.shape[:2], dtype=torch.bool, device=g.device)
        for _ in range(3):
            m, ok, _z = self.moved(s, at(dep, s), r)
            okall = okall & ok
            s = torch.where(okall[..., None], (s - (m - g)).clamp(0, 1), s)
        m, ok, _z = self.moved(s, at(dep, s), r)
        return s, torch.where(ok, ((m - g) * self.fsz).norm(dim=-1), torch.full_like(m[..., 0], 1e6))


def still_mask(v, cN, zN, cP, zP, rnp, hp):
    """PASS 0's HUD test, kept from frame to frame: with the scene apart it only tells the network what stayed in place"""
    qm, ok, ze = v.moved(v.g, zN, rnp)
    mv = torch.where(ok, ((qm - v.g) * v.fsz).norm(dim=-1), torch.zeros_like(zN))
    es, em = dif(cN, cP), dif(cN, sample(cP, qm))
    moving = mv > 2.0
    seen = ok & ((qm >= 0) & (qm <= 1)).all(-1) & (v.near(at(zP, qm)) <= HID * v.near(ze))
    now = moving & seen & (es < 0.02) & (em > es + 0.08)
    scene = moving & (es > 0.04) & (em < es)
    return q8(torch.where(now, (hp + 48 / 255).clamp(max=1), torch.where(scene, torch.zeros_like(hp),
              torch.where(moving, (hp - 6 / 255).clamp(min=0), hp))))


def behind(v, cN, zN, cP, zP, s0, e0, s1, e1, c, r0):
    """the holes' fill: what is behind the near thing that moved off (s2nfg.comp behind)"""
    g = v.g
    zs = at(zN, s0)
    zn = torch.where(v.near(zs) > v.near(zN), zs, zN)
    o = v.near(zn) / HID
    hole = (e0 >= HOLE) & ((s0 > 0) & (s0 < 1)).all(-1)
    if not hole.any():
        return c, hole
    far = lambda u, e: (e < HOLE) & (v.near(at(zN, u)) < o)
    u = (v.moved(g, v.inf + (zn - v.inf) * 1e-3, r0)[0] - v.moved(g, zn, r0)[0]) * v.wsz
    L = u.norm(dim=-1)
    u = u / L.clamp(min=1e-3)[..., None]
    step = lambda d: v.source((g + u * d[..., None] / v.wsz).clamp(0, 1), zN, r0)
    lo, hi, r = torch.zeros_like(L), torch.zeros_like(L), g
    found = torch.zeros_like(hole)
    for j in range(1, 9):
        h = L * j / 6 + 1
        q, e = step(h)
        new = ~found & far(q, e)
        hi, r = torch.where(new, h, hi), torch.where(new[..., None], q, r)
        found = found | new
        lo = torch.where(found, lo, h)
    for _ in range(5):
        md = 0.5 * (lo + hi)
        q, e = step(md)
        k = found & far(q, e)
        hi, r = torch.where(k, md, hi), torch.where(k[..., None], q, r)
        lo = torch.where(k, lo, md)
    got = torch.zeros_like(found)
    for d in (2 * hi + RIM, hi + RIM):
        q, e = step(d)
        k = found & ~got & far(q, e)
        r = torch.where(k[..., None], q, r)
        got = got | k
    tot, n = sample(cN, r), torch.ones_like(L)
    for i in range(8):
        a = np.pi * i / 4
        p = r + torch.tensor([np.cos(a), np.sin(a)], device=g.device, dtype=torch.float32) * (1.25 if i & 1 else 2.5) / v.wsz
        k = ((p >= 0) & (p <= 1)).all(-1) & (v.near(at(zN, p)) < o)
        tot, n = tot + sample(cN, p) * k, n + k
    out, done, R = torch.where(hole & found, tot / n, c), ~hole | found, 3.0
    for _ in range(6):
        if done.all():
            break
        tot, n = torch.zeros_like(c), torch.zeros_like(L)
        for i in range(8):
            a = np.pi * i / 4
            d = torch.tensor([np.cos(a) * R, np.sin(a) * R], device=g.device, dtype=torch.float32) / v.wsz
            q, e = v.source((g + d).clamp(0, 1), zN, r0)
            m, em = v.source((g + 2 * d).clamp(0, 1), zN, r0)
            ok = far(q, e)
            q = torch.where(far(m, em)[..., None], m, q)
            tot, n = tot + sample(cN, q) * ok, n + ok
        new = ~done & (n > 0)
        fp = (e1 < HOLE) & (v.near(at(zP, s1)) < o)
        out = torch.where(new, torch.where(fp, sample(cP, s1), tot / n.clamp(min=1)), out)
        done, R = done | new, R * 1.6
    return out, hole & done


def pass01(v, cN, zN, cP, zP, mask, r0, r1, rnp, prior):
    """(the network's input [8,h,w]; N aligned, P aligned, N in place and that one's weight [10,h,w])"""
    g = v.g
    s0, e0 = v.source(g, zN, r0)
    s1, e1 = v.source(g, zP, r1)
    c0, c1 = sample(cN, s0), sample(cP, s1)

    def stays(x):
        q, ok, ze = v.moved(x, at(zN, x), rnp)
        seen = ((q >= 0) & (q <= 1)).all(-1) & (v.near(at(zP, q)) <= HID * v.near(ze))
        c = sample(cN, x)
        same = dif(c, sample(cP, x))
        moved = torch.where(seen, (dif(c, sample(cP, q)) - same).clamp(min=0), torch.zeros_like(same))
        return torch.where(ok, moved, 1 - same)
    k = smoothstep(0.08, 0.2, torch.maximum(stays(s0), stays(g)))
    if prior > 0:
        k = torch.maximum(k, smoothstep(0.06, 0.18, dif(c0, c1)))
    x = torch.cat([q8(c0), mask[None], q8(c1), q8(k)[None]], 0)
    if prior == 0:
        c0, fill = behind(v, cN, zN, cP, zP, s0, e0, s1, e1, c0, r0)
        k = torch.where(fill, torch.zeros_like(k), k)
    edge = (e0 >= HOLE) & ((s0 <= 0) | (s0 >= 1)).any(-1)
    k = torch.where(edge, torch.ones_like(k), k)
    return x, torch.cat([c0, c1, cN, k[None]], 0)


def compose(e, r, prior):
    t = (prior + 2 * r[:, 3:4]).clamp(-1, 1)
    c0 = e[:, 0:3]
    # (each side's weight is t itself, not t clamped at 0: at prior 0 a clamp's edge passes no gradient)
    c = torch.where(t >= 0, c0 + (e[:, 3:6] - c0) * t, c0 - (e[:, 6:9] - c0) * t) + r[:, 0:3]
    return torch.lerp(c.clamp(0, 1), e[:, 6:9], e[:, 9:10])


# ---------- the network
def fake(x, scale, lo, hi):
    """x in steps of scale, lo..hi of them, the gradient as if it weren't"""
    y = x.clamp(lo * scale, hi * scale)
    return y + ((x / scale).round().clamp(lo, hi) * scale - y).detach()


class Net(nn.Module):
    def __init__(self):
        super().__init__()
        self.convs = nn.ModuleList([nn.Conv2d(ci, co, k, s, k // 2) if op == 0 else nn.Identity() for op, k, s, ci, co, *_ in SHAPE])
        nn.init.zeros_(self.convs[-1].weight)
        nn.init.zeros_(self.convs[-1].bias)
        self.scales = None  # (set: 8 bits, as fg_net has them)
        self.noise = 0.0    # (the share of the layers' values that come out one step off, as another machine's rounding has them)

    def forward(self, x, keep=None):
        t, S = [x], self.scales
        for l, (op, k, s, ci, co, relu, src, add) in enumerate(SHAPE):
            if op == 0:
                c = self.convs[l]
                w, b = c.weight, c.bias
                if S:
                    ws = w.detach().abs().max().clamp(min=1e-8) / 127
                    w = fake(w, ws, -127, 127)
                y = F.conv2d(t[src], w, b, s, k // 2)
                y = F.relu(y) if relu else y
            else:
                u = F.interpolate(t[src], size=t[add].shape[-2:], mode='bilinear', align_corners=False)
                y = (fake(u, S[src - 1], 0, 255) if S else u) + t[add]
            if keep is not None:
                keep.append(y)
            if S:
                y = fake(y, S[l], 0, 255) if relu else fake(y, 1 / 255, -128, 127)
                if self.noise and relu:
                    r = torch.rand_like(y)
                    y = (y + S[l] * ((r < self.noise / 2).float() - (r > 1 - self.noise / 2).float())).clamp(0, 255 * S[l])
            t.append(y)
        return t[-1].clamp(-128 / 255, 127 / 255)


# ---------- the samples
class Samples:
    """every sample's passes, made once and kept in 8 bits: P = f-2, N = f, the truth f+1 (or f-1)"""
    def __init__(self, folders, hold, mode, full_w, stride, dev):
        self.dev, self.prior, self.x, self.e, self.y, self.ph, self.mix, self.burst = dev, 0.0 if mode == 0 else 0.5, [], [], [], [], [], []
        files, burst, skipped = [], 0, {'gain': 0, 'cut': 0}
        folders = [e for d in folders for e in [d.rstrip('/')] + sorted(p.rstrip('/') for p in glob.glob(os.path.join(d, '*/')))]
        folders = [d for d in folders if glob.glob(os.path.join(d, 'nfg-*.bin'))]
        self.val = []
        for fo in folders:
            files += [(fo, int(os.path.basename(p)[4:-4]), p) for p in glob.glob(os.path.join(fo, 'nfg-*.bin'))]
        files.sort()
        if not files:
            sys.exit('no frames (nfg-*.bin) in ' + ','.join(folders))
        run, last = [], None
        for key in files + [None]:
            if key and last and key[0] == last[0] and key[1] == last[1] + 1:
                run.append(key[2])
            else:
                if len(run) >= 12:
                    held = os.path.basename(last[0]) in hold if hold else (folders.index(last[0]) if len(folders) > 4 else burst) % 5 == 2
                    at = len(self.x)
                    self.add(run, burst, mode, full_w, skipped, held, stride)
                    if held:
                        self.val += range(at, len(self.x))
                    burst += 1
                run = [key[2]] if key else []
            last = key
        self.frames, self.skipped, self.nburst = len(files), skipped, burst

    def add(self, run, burst, mode, full_w, skipped, held, stride):
        dev, fr = self.dev, []
        g = None
        for p in run:
            f = load_frame(p)
            g = f['gain'] or g  # (as on the phone: no agreement, the last one stays)
            if g is None:
                skipped['gain'] += 1
                fr.append(None)
                continue
            c = to_srgb(np.minimum(np.maximum(f['scene'], 0) * g, 1)).astype(np.float32)
            fr.append(dict(c=torch.from_numpy(c).permute(2, 0, 1).to(dev), z=torch.from_numpy(f['z']).to(dev), vp=f['vp'], zo=f['zo'], yup=f['yup'], size=(f['h'], f['w'])))
        mats = lambda *m: [torch.from_numpy(k).float().to(dev) for k in m]
        # The mask runs over the phone's pairs, two frames apart: one run for the even frames, one for the odd
        for i, f in enumerate(fr):
            if f is None:
                continue
            o = fr[i - 2] if i >= 2 else None
            v = View(*f['size'], full_w, f['yup'], f['zo'], z_inf(f['vp'], f['zo']), dev)
            f['v'] = v
            f['m'] = still_mask(v, f['c'], f['z'], o['c'], o['z'], mats(reproj(f['vp'], o['vp'], f['zo']))[0], o['m']) if o and 'm' in o \
                else torch.zeros(f['size'], device=dev)
        for i in range(8, len(fr) - (2 if mode == 0 else 0), stride):
            N, P, T = fr[i], fr[i - 2], fr[i + 1 if mode == 0 else i - 1]
            after = fr[i + 2] if mode == 0 else N
            if N is None or P is None or T is None or after is None:
                continue
            if cut(N['vp'], P['vp']) or cut(N['vp'], T['vp']) or dif(N['c'], T['c']).mean() > 0.35:
                skipped['cut'] += 1
                continue
            phone = N['vp'] + 0.5 * (N['vp'] - P['vp']) if mode == 0 else 0.5 * (N['vp'] + P['vp'])
            made = []
            for cam in (T['vp'], phone) if held else (T['vp'],):
                r0, r1, rnp = mats(reproj(N['vp'], cam, N['zo']), reproj(P['vp'], cam, P['zo']), reproj(N['vp'], P['vp'], N['zo']))
                made += [(t * 255).round().clamp(0, 255).to(torch.uint8) for t in pass01(N['v'], N['c'], N['z'], P['c'], P['z'], N['m'], r0, r1, rnp, self.prior)]
            u8 = lambda t: (t * 255).round().clamp(0, 255).to(torch.uint8)
            self.x.append(made[0]), self.e.append(made[1]), self.ph.append(made[2:]), self.y.append(u8(T['c']))
            self.mix.append(None if not held else u8(0.5 * (N['c'] + after['c'])) if mode == 0 else u8(0.5 * (N['c'] + P['c'])))
            self.burst.append(burst)

    def get(self, idx, phone=False):
        st = lambda ts: torch.stack(ts).float() / 255
        return (st([self.ph[i][0] if phone else self.x[i] for i in idx]), st([self.ph[i][1] if phone else self.e[i] for i in idx]),
                st([self.y[i] for i in idx]))


def grads(c):
    return c[..., :, 1:] - c[..., :, :-1], c[..., 1:, :] - c[..., :-1, :]


def loss_of(c, y, k):
    (cx, cy), (yx, yy) = grads(c), grads(y)
    return ((c - y).abs() * (1 + 3 * k)).mean() + (cx - yx).abs().mean() + (cy - yy).abs().mean()


def score(c, y, k):
    d = (c - y).abs().mean(1, keepdim=True)
    m = (k > 0.5).float()
    (cx, cy), (yx, yy) = grads(c), grads(y)
    return torch.stack([d.mean(), ((c - y) ** 2).mean().clamp(min=1e-9).log10() * -10, (d * m).sum(), m.sum(), (cx - yx).abs().mean() + (cy - yy).abs().mean(),
                        cx.abs().mean() + cy.abs().mean(), yx.abs().mean() + yy.abs().mean()])


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('frames'), ap.add_argument('out')
    ap.add_argument('--mode', type=int, default=0, help='as LARECOMP_S2NFG_MODE: 0 extrapolation, 1 interpolation')
    ap.add_argument('--epochs', type=int, default=40)
    ap.add_argument('--batch', type=int, default=4)
    ap.add_argument('--lr', type=float, default=5e-4)
    ap.add_argument('--full-width', type=int, default=2400, help="the final image's width (the distances' pixels)")
    ap.add_argument('--stride', type=int, default=2, help="a sample every so many of a burst's frames")
    ap.add_argument('--seed', type=int, default=1)
    ap.add_argument('--steady', type=float, default=0.02, help='the weight of the same output whatever the rounding, in the 8-bit part')
    ap.add_argument('--cache', help='the samples, kept in this file for another run on the same frames')
    ap.add_argument('--hold', help='the folders held out, by name (else every fifth)')
    ap.add_argument('--preview'), ap.add_argument('--report'), ap.add_argument('--vector')
    a = ap.parse_args()
    torch.manual_seed(a.seed)
    rng = np.random.default_rng(a.seed)
    dev = 'cuda' if torch.cuda.is_available() else 'mps' if torch.backends.mps.is_available() else 'cpu'
    t0 = time.time()
    with torch.no_grad():
        D, key = None, [a.frames, a.hold, a.mode, a.full_width, a.stride]
        if a.cache and os.path.exists(a.cache):
            k, state = torch.load(a.cache, map_location=dev, weights_only=False)
            if k == key:
                D = Samples.__new__(Samples)
                D.__dict__.update(state)
        if D is None:
            D = Samples(a.frames.split(','), a.hold.split(',') if a.hold else None, a.mode, a.full_width, a.stride, dev)
            if a.cache:
                torch.save([key, D.__dict__], a.cache)
    n, prior = len(D.x), D.prior
    val, held = D.val, set(D.val)
    train = [i for i in range(n) if i not in held]
    print(f'{D.frames} frames in {D.nburst} bursts, {n} samples ({len(train)} to train, {len(val)} held out) made in {time.time() - t0:.0f} s; left out {D.skipped}; on {dev}', flush=True)
    if not val or not train:
        sys.exit('too few bursts: at least 3 of 12 frames or more')
    net = Net().to(dev)

    @torch.no_grad()
    def table(name, f, phone=False, quiet=False):
        v = torch.stack([score(f(x, e, i), y, x[:, 7:8]) for i in val for x, e, y in [D.get([i], phone)]]).cpu().double()
        r = dict(l1=float(v[:, 0].mean() * 255), psnr=float(v[:, 1].mean()), moving=float(v[:, 2].sum() / v[:, 3].sum().clamp(min=1) * 255),
                 edges=float(v[:, 4].mean() * 255), sharpness=float(v[:, 5].sum() / v[:, 6].sum()))
        if not quiet:
            print(f"  {name:38s} L1 {r['l1']:6.3f}/255  PSNR {r['psnr']:6.2f} dB  moving {r['moving']:6.3f}  edges {r['edges']:6.3f}  sharpness {r['sharpness']:.3f}", flush=True)
        return r

    zero = torch.zeros(1, 4, *D.y[0].shape[1:], device=dev)
    run = lambda x, e, i: compose(e, net(x), prior)
    alone = lambda x, e, i: compose(e, zero, prior)
    report = dict(samples=n, held_out=len(val), bursts=D.nburst, mode=a.mode)
    print('held out:')
    report['repeat'] = table('the newest frame repeated', lambda x, e, i: e[:, 6:9])
    report['blend'] = table('the two real frames blended', lambda x, e, i: D.mix[i][None].float() / 255)
    report['align_truth'] = table("the alignment alone, the truth's camera", alone)
    report['align_phone'] = table("the alignment alone, the phone's camera", alone, True)

    @torch.no_grad()
    def measure_scales():
        s, net.scales, acts = net.scales, None, [[] for _ in SHAPE]
        for i in train[::max(1, len(train) // 40)]:
            keep = []
            net(D.get([i])[0], keep)
            for l, y in enumerate(keep):
                acts[l].append(y.flatten()[::7].cpu().numpy())
        net.scales = s
        return [max(float(np.percentile(np.concatenate(v), 99.99)), 1e-3) / 255 for v in acts[:-1]] + [1 / 255]
    steps = a.epochs * max(1, len(train) // a.batch)
    warm, qat = min(200, steps // 10 + 1), a.epochs * 3 // 4
    opt = torch.optim.Adam(net.parameters(), a.lr)
    sched = torch.optim.lr_scheduler.LambdaLR(opt, lambda t: min((t + 1) / warm, 0.5 * (1 + np.cos(np.pi * min(t / steps, 1))) + 0.01))
    for ep in range(a.epochs):
        if ep == qat:
            net.scales = measure_scales()
            print('8 bits from here')
        perm, tl = rng.permutation(train), 0.0
        for b in range(0, len(perm) - a.batch + 1, a.batch):
            x, e, y = D.get(perm[b:b + a.batch])
            if rng.integers(0, 2):
                x, e, y = x.flip(3), e.flip(3), y.flip(3)
            r = net(x)
            l = loss_of(compose(e, r, prior), y, x[:, 7:8])
            if net.scales and a.steady:
                # (the NPU rounds a half its own way: one step off in a few of a layer's values grew to 6/255 in the output)
                net.noise = 0.2
                d = (net(x) - r).abs() * 255
                net.noise = 0.0
                l = l + a.steady * ((d * d).mean() + 20 * F.relu(d - 1).pow(2).mean())
            opt.zero_grad()
            l.backward()
            nn.utils.clip_grad_norm_(net.parameters(), 1.0)
            opt.step()
            sched.step()
            tl += l.detach()
        if ep % 5 == 4 or ep + 1 == a.epochs:
            keep = []
            with torch.no_grad():
                net(D.get([val[len(val) // 2]])[0], keep)
            alive = min(int((y.amax((0, 2, 3)) > 1e-6).sum()) for y in keep[:-1])
            r = table('', run, quiet=True)
            print(f"epoch {ep + 1}/{a.epochs}, {time.time() - t0:.0f} s: loss {float(tl) / (len(perm) // a.batch):.4f}; held out L1 {r['l1']:.3f} PSNR {r['psnr']:.2f} "
                  f"moving {r['moving']:.3f} edges {r['edges']:.3f} sharpness {r['sharpness']:.3f}; channels alive {alive}+", flush=True)
            if not alive or not np.isfinite(r['l1']):
                sys.exit('a layer of the network died: lower --lr')
    print('held out, after:')
    report['net_truth'] = table("the network, 8 bits, the truth's camera", run)
    report['net_phone'] = table("the network, 8 bits, the phone's camera", run, True)
    scales, net.scales = net.scales, None
    report['net_floats'] = table("the network, floats, the truth's camera", run)
    net.scales = scales
    with open(a.out, 'wb') as f:
        f.write(b'NFGW' + struct.pack('<II', 1, len(SHAPE)))
        for l, sh in enumerate(SHAPE):
            f.write(struct.pack('<8If', *sh, scales[l]))
            if sh[0] == 0:
                c = net.convs[l]
                f.write(c.weight.detach().cpu().permute(2, 3, 1, 0).contiguous().numpy().astype('<f4').tobytes())
                f.write(c.bias.detach().cpu().numpy().astype('<f4').tobytes())
    print(f'weights: {a.out} ({os.path.getsize(a.out)} bytes)')
    if a.report:
        with open(a.report, 'w') as f:
            json.dump(report, f, indent=1)
    if a.vector:
        write_vector(a.vector, net, [D.get([i], True)[0] for i in val[::max(1, len(val) // 4)][:4]])
    if a.preview:
        from PIL import Image
        os.makedirs(a.preview, exist_ok=True)
        with torch.no_grad():
            for j, i in enumerate(val[::max(1, len(val) // 8)][:8]):
                x, e, y = D.get([i], True)
                row = torch.cat([e[0, 6:9], alone(x, e, i)[0], run(x, e, i)[0], y[0]], 2)
                Image.fromarray((row.permute(1, 2, 0).cpu().numpy() * 255).round().astype(np.uint8)).save(os.path.join(a.preview, f's2nfg-{j}.png'))
        print(f'previews (the newest frame, the alignment alone, with the network, the truth) in {a.preview}')


def write_vector(path, net, xs):
    """for tools/npu_parity.c: "NPUV", uint32 count, w, h, cin, cout, then each input's bytes (NHWC) and its expected output's"""
    with torch.no_grad(), open(path, 'wb') as f:
        ys = [net(x) for x in xs]
        f.write(b'NPUV' + struct.pack('<5I', len(xs), xs[0].shape[3], xs[0].shape[2], xs[0].shape[1], ys[0].shape[1]))
        for x, y in zip(xs, ys):
            f.write((x[0] * 255).round().to(torch.uint8).permute(1, 2, 0).contiguous().cpu().numpy().tobytes())
            f.write((y[0] * 255 + 128).round().clamp(0, 255).to(torch.uint8).permute(1, 2, 0).contiguous().cpu().numpy().tobytes())


if __name__ == '__main__':
    main()
