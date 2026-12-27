#!/usr/bin/env python3
"""Trains S2NSR's network (runtime/nvn/vulkan/s2nsr.c, Video > Upscaler) from the pairs LARECOMP_S2NSR_DUMP writes
(runtime/nvn/vulkan/s2nsr_dump.c: one moment of the game with its scene small, and at twice the final image's size brought
down to it) and writes its weights, for <app files>/npu/s2nsr.ndsw.

The model, as the phone runs it, in the scene's display values, or, for a scene in linear light (B10G11R11F, TOTK's), in its square root:
  NPU (android/s2nsr/s2nsr_helper.c): the input, RGBA in 1/255 steps -> 3x3 convolutions (ReLU between) at the input's size
       -> 16 channels: for each of 4 colour channels c the correction of a 2x2 sub-pixel grid (channel c*4 + i*2 + j is row i,
       column j), as uint8 (q - 128) / 255. Weights and activations are 8 bits, one scale a tensor
  GPU (s2/s2nsr.comp PASS 2): bicubic of the input to the output size (A = -0.75) plus the correction, sampled bilinearly
It trains on batches of random crops, which must keep the resize's sample positions: only sizes in a simple ratio (1/2, 2/3, 3/4)
are used. (The game draws 1608x723.6 of a 1608x724 target: half a texel off by the last line, which taught blur.)
The last quarter of the training runs with those 8 bits simulated (straight-through gradients), so the network learns to live
with them. The loss: L1, plus L1 on the horizontal and vertical differences (a jagged or a blurred edge).

Held out: whole places. A pair file's frames far apart are another place (the load between), and every fifth place is never
trained on. What moved between a pair's two small pictures is left out of the loss and the table. The table: L1 (1/255), PSNR, the differences' L1 and the sharpness (the picture's differences over the truth's: under
1 is blur, over 1 jagged or sharpened), for bicubic, FSR 1 as the app has it (its lighter EASU, then RCAS) and the network, in floats
and in 8 bits.

The weights file (little-endian), Swap2-Native's: "NDSW", uint32 version 1, uint32 layers; per layer: uint32 k, cin, cout,
relu; float the output's scale; float weights[k][k][cin][cout]; float bias[cout].

Usage: s2nsr_train.py <folder of pairs, or of folders of them>[,<folder>...] <out.ndsw> [--steps N] [--width C] [--depth D]
       [--hold <folder names>] [--preview <folder>]
       [--report <json>]  (the held-out table)  [--vector <file>]  (inputs and the outputs expected of the NPU: tools/npu_parity.c)
Runs on Apple silicon (MPS), CUDA or the CPU; needs torch and numpy, and pillow for --preview. The pairs and the weights
come from the game's output: keep them out of this repository.
"""
import argparse, glob, json, os, struct, sys, time
from math import gcd
import numpy as np
import torch
import torch.nn as nn
import torch.nn.functional as F

RMIN, RMAX = -128 / 255, 127 / 255


# ---------- the pairs: kept as uint32 texels, 10 or 8 bits a channel
def load(path):
    with open(path, 'rb') as f:
        d = f.read()
    if d[:4] != b'NDSD' or struct.unpack_from('<I', d, 4)[0] != 1:
        raise ValueError(f'{path}: not a pair (NDSD 1)')
    iw, ih, ifmt, ow, oh, ofmt, enc, frame = struct.unpack_from('<8I', d, 8)
    if enc != 2 or ifmt != ofmt or ifmt not in (37, 64, 122) or len(d) != 44 + 4 * (2 * iw * ih + ow * oh):
        raise ValueError(f'{path}: encoding {enc}, formats {ifmt} {ofmt}, {len(d)} bytes: not one this reads')
    x = np.frombuffer(d, np.uint32, iw * ih, 44).reshape(ih, iw)
    y = np.frombuffer(d, np.uint32, ow * oh, 44 + 4 * iw * ih).reshape(oh, ow)
    z = np.frombuffer(d, np.uint32, iw * ih, 44 + 4 * (iw * ih + ow * oh)).reshape(ih, iw)
    return dict(path=path, frame=frame, fmt=ifmt, x=torch.from_numpy(x.astype(np.int32)), y=torch.from_numpy(y.astype(np.int32)),
                z=torch.from_numpy(z.astype(np.int32)))


def rgb(t, fmt, dev):
    t = t.to(dev)
    if fmt == 122:  # B10G11R11 floats, linear light: its square root (s2nsr.comp enc 0)
        c = torch.stack([t & 2047, (t >> 11) & 2047, ((t >> 22) & 1023) << 1])[None]
        e, m = c >> 6, (c & 63).float() / 64
        return torch.where(e > 0, torch.exp2(e.float() - 15) * (1 + m), m * 2.0 ** -14).sqrt().clamp(0, 1)
    bits, top = (10, 1023) if fmt == 64 else (8, 255)
    return torch.stack([(t >> (bits * c)) & top for c in range(3)])[None].float() / top


def picture(d, dev, window=16):
    """d's pictures as they are trained on, kept as half floats. The game's glow and fog depend on the resolution: whole parts of the large
    picture were up to 8/255 brighter (a dark forest, TOTK). That is no detail to add, and no network can foretell it: the slow part of
    the difference, over <window> of the output's pixels, is taken out of the truth. 'raw' stays the picture as the game drew it"""
    x, y, z = (rgb(d[k], d['fmt'], dev) for k in 'xyz')
    oh, ow = y.shape[2:]
    m = still(x, z, oh, ow)  # (only over what stood still: a moved arm's difference spread around it as a halo)
    k = window // 2
    pool = lambda t: F.avg_pool2d(F.pad(t, (k, k, k, k)), 2 * k + 1, 1)
    lo = pool((y - bicubic(x, oh, ow)) * m) / pool(m).clamp(min=0.02)
    d['raw'] = y.half().cpu()
    y = (y - lo).clamp(0, 1)
    d.update(x=x.half(), y=y.half(), z=z.half())
    return d


def places(files, gap):
    """The pairs in order, a new place where the frames jump (or another folder)."""
    out, last = [], None
    for p in files:
        d = load(p)
        key = os.path.dirname(p)
        if last is None or key != last[0] or not 0 <= d['frame'] - last[1] <= gap:
            out.append([])
        out[-1].append(d)
        last = key, d['frame']
    return out


def ratio(d):
    """(input step, output step) of the sample grid, or None when it isn't a simple one"""
    (ih, iw), (oh, ow) = d['x'].shape[-2:], d['y'].shape[-2:]
    g, h = gcd(iw, ow), gcd(ih, oh)
    a, b = (iw // g, ow // g), (ih // h, oh // h)
    return a if a == b and a[0] <= 4 else None


# ---------- the model
def fake(x, scale, lo, hi):
    """x in steps of scale, lo..hi of them, the gradient as if it weren't"""
    q = (x / scale).round().clamp(lo, hi) * scale
    return x.clamp(lo * scale, hi * scale) + (q - x.clamp(lo * scale, hi * scale)).detach()


class Net(nn.Module):
    def __init__(self, width, depth):
        super().__init__()
        ch = [4] + [width] * depth
        self.body = nn.ModuleList(nn.Conv2d(a, b, 3, padding=1) for a, b in zip(ch[:-1], ch[1:]))
        for c in self.body:
            nn.init.kaiming_normal_(c.weight, nonlinearity='relu')
            nn.init.zeros_(c.bias)
        self.last = nn.Conv2d(width, 16, 3, padding=1)
        nn.init.zeros_(self.last.weight)
        nn.init.zeros_(self.last.bias)
        self.scales = None  # (set: 8 bits)

    def conv(self, c, h):
        if self.scales is None:
            return c(h)
        ws = c.weight.detach().abs().max().clamp(min=1e-6) / 127
        return F.conv2d(h, fake(c.weight, ws, -127, 127), c.bias, padding=1)

    def forward(self, x3, keep=None):
        x3 = (x3 * 255).round() / 255  # (PASS 0 packs RGBA8)
        h = torch.cat([x3, torch.ones_like(x3[:, :1])], 1)
        for i, c in enumerate(self.body):
            h = F.relu(self.conv(c, h))
            if keep is not None:
                keep.append(h)
            if self.scales is not None:
                h = fake(h, self.scales[i], 0, 255)
        r = self.conv(self.last, h)
        return fake(r, 1 / 255, -128, 127) if self.scales is not None else r.clamp(RMIN, RMAX)


def bicubic(x, oh, ow):
    return F.interpolate(x, size=(oh, ow), mode='bicubic', align_corners=False)


def compose(x, r16, oh, ow):
    r = F.pixel_shuffle(r16, 2)[:, :3]
    return bicubic(x, oh, ow) + F.interpolate(r, size=(oh, ow), mode='bilinear', align_corners=False)


def nearest4(x, oh, ow):
    """The range of each output pixel's 4 nearest texels"""
    h, w = x.shape[2:]
    iy = ((torch.arange(oh, device=x.device) + 0.5) * h / oh - 0.5).floor().long()
    ix = ((torch.arange(ow, device=x.device) + 0.5) * w / ow - 0.5).floor().long()
    t = torch.stack([x[:, :, (iy + a).clamp(0, h - 1)][:, :, :, (ix + b).clamp(0, w - 1)] for a in (0, 1) for b in (0, 1)])
    return t.amin(0), t.amax(0)


def shown(x, r16, oh, ow):
    """compose as the app shows it (s2nsr.comp PASS 2): at most a tenth beyond the 4 nearest texels, or the bicubic leaves black dots"""
    lo, hi = nearest4(x, oh, ow)
    return torch.minimum(torch.maximum(compose(x, r16, oh, ow), 0.9 * lo), 1 - 0.9 * (1 - hi))


# ---------- FSR 1 as the app has it (runtime/nvn/vulkan/shaders.c easu.frag, the lighter one, and rcas.frag at 0.2 stops)
def fsr1(x, oh, ow):
    _, _, ih, iw = x.shape
    dev = x.device
    px = (torch.arange(ow, device=dev) + 0.5) * iw / ow - 0.5
    py = (torch.arange(oh, device=dev) + 0.5) * ih / oh - 0.5
    fx, fy = px.floor(), py.floor()
    ax, ay = (px - fx)[None, :], (py - fy)[:, None]
    ix, iy = fx.long(), fy.long()
    img = x[0]

    def tap(dx, dy):
        return img[:, (iy + dy).clamp(0, ih - 1)][:, :, (ix + dx).clamp(0, iw - 1)]
    pos = dict(b=(0, -1), c=(1, -1), e=(-1, 0), f=(0, 0), g=(1, 0), h=(2, 0), i=(-1, 1), j=(0, 1), k=(1, 1), l=(2, 1), n=(0, 2), o=(1, 2))
    C = {n: tap(*p) for n, p in pos.items()}
    L = {n: c[1] + 0.5 * (c[0] + c[2]) for n, c in C.items()}
    w = [(1 - ax) * (1 - ay), ax * (1 - ay), (1 - ax) * ay, ax * ay]
    mixl = lambda s: sum(a * L[n] for a, n in zip(w, s))
    xU, xL, xM, xR, xD = mixl('bcfg'), mixl('efij'), mixl('fgjk'), mixl('ghkl'), mixl('jkno')
    dx, dy = xR - xL, xD - xU
    dr = dx * dx + dy * dy
    bil = sum(a * C[n] for a, n in zip(w, 'fgjk'))
    lx = (dx.abs() / torch.maximum((xR - xM).abs(), (xM - xL).abs()).clamp(min=1 / 1024)).clamp(0, 1)
    ly = (dy.abs() / torch.maximum((xD - xM).abs(), (xM - xU).abs()).clamp(min=1 / 1024)).clamp(0, 1)
    ln = ((lx * lx + ly * ly) * 0.5) ** 2
    inv = dr.clamp(min=1e-12).rsqrt()
    dx, dy = dx * inv, dy * inv
    st = 1 / torch.maximum(dx.abs(), dy.abs()).clamp(min=1e-6)
    l2x, l2y, lob = 1 + (st - 1) * ln, 1 - 0.5 * ln, 0.5 - 0.29 * ln
    ac, aw = 0, 0
    for n, (ox, oy) in pos.items():
        qx, qy = ox - ax, oy - ay
        vx, vy = (qx * dx + qy * dy) * l2x, (qy * dx - qx * dy) * l2y
        d2 = torch.minimum(vx * vx + vy * vy, 1 / lob)
        k = (1.5625 * (0.4 * d2 - 1) ** 2 - 0.5625) * (lob * d2 - 1) ** 2
        ac, aw = ac + C[n] * k, aw + k
    near = torch.stack([C[n] for n in 'fgjk'])
    e = torch.where(aw > 1 / 1024, torch.minimum(near.amax(0), torch.maximum(near.amin(0), ac / aw.clamp(min=1 / 1024))), bil)
    e = torch.where(dr < 1 / 128, bil, e)[None]
    # RCAS
    p = F.pad(e, (1, 1, 1, 1), mode='replicate')
    b, d, f, h = p[:, :, :-2, 1:-1], p[:, :, 1:-1, :-2], p[:, :, 1:-1, 2:], p[:, :, 2:, 1:-1]
    mn = torch.minimum(torch.minimum(b, d), torch.minimum(f, h))
    mx = torch.maximum(torch.maximum(b, d), torch.maximum(f, h))
    lo = torch.minimum(mn, e) / (4 * mx).clamp(min=1e-5)
    hi = (1 - torch.maximum(mx, e)) / (4 * mn - 4).clamp(max=-1e-5)
    lobe = torch.maximum(-lo, hi).amax(1, keepdim=True).clamp(-(0.25 - 1 / 16), 0) * 2 ** -0.2
    return (lobe * (b + d + f + h) + e) / (4 * lobe + 1)


# ---------- the measures
def still(x, z, oh, ow):
    """1 where the two small pictures of a pair agree, a few texels around included: what moved between them (grass, hair) has no truth"""
    m = ((x - z).abs().amax(1, keepdim=True) > 4 / 255).float()
    m = F.max_pool2d(m, 5, 1, 2)
    return (F.interpolate(m, size=(oh, ow), mode='nearest') == 0).float()


def mean(e, m):
    return (e * m).sum() / (m.sum() * e.shape[1]).clamp(min=1)


def grads(a):
    return a[..., :, 1:] - a[..., :, :-1], a[..., 1:, :] - a[..., :-1, :]


def loss_of(p, y, m, edge, soft, detail=0):
    """in 1/255. soft: under this error (1/255) the loss is quadratic (Charbonnier), so that the flat parts, most of the picture, don't
    pull the whole network to an output of nothing, as a plain L1 did (every ReLU dead after 200 steps)"""
    e = lambda d: ((d * 255) ** 2 + soft * soft).sqrt() - soft
    (px, py), (yx, yy) = grads(p), grads(y)
    return mean(e(p - y), m) + edge * (mean(e(px - yx), m[..., :, 1:]) + mean(e(py - yy), m[..., 1:, :])) + (detail * detail_of(p, y, m) if detail else 0)


def detail_of(p, y, m):
    """how much detail each 8x8 block has, whatever its places: what a network can't foretell (which leaf is where) it averages, a blur; this asks
    for as much of it as the truth has"""
    def amount(a):
        gx, gy = grads(a)
        k = m[..., 1:, 1:]
        return [F.avg_pool2d(g * k * 255, 8, 4) for g in (gx[..., 1:, :].abs(), gy[..., :, 1:].abs())]
    return sum((u - v).abs().mean() for u, v in zip(amount(p), amount(y)))


def table(name, pics, quiet=False):
    """pics: (picture, truth, mask) triples"""
    m = np.zeros(4)
    n = 0
    for p, y, k in pics:
        p = p.clamp(0, 1)
        (px, py), (yx, yy) = grads(p), grads(y)
        kx, ky = k[..., :, 1:], k[..., 1:, :]
        m += [mean((p - y).abs(), k).item() * 255, -10 * torch.log10(mean((p - y) ** 2, k)).item(),
              (mean((px - yx).abs(), kx) + mean((py - yy).abs(), ky)).item() * 127.5,
              ((mean(px.abs(), kx) + mean(py.abs(), ky)) / (mean(yx.abs(), kx) + mean(yy.abs(), ky))).item()]
        n += 1
    m /= max(n, 1)
    if not quiet:
        print(f'  {name:22s} L1 {m[0]:6.3f}/255   PSNR {m[1]:6.2f} dB   edges {m[2]:6.3f}/255   sharpness {m[3]:5.3f}', flush=True)
    return m


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('pairs')
    ap.add_argument('out')
    ap.add_argument('--steps', type=int, default=4000)
    ap.add_argument('--batch', type=int, default=16)
    ap.add_argument('--crop', type=int, default=96, help='of the input, a multiple of 12')
    ap.add_argument('--width', type=int, default=32)
    ap.add_argument('--depth', type=int, default=4)
    ap.add_argument('--lr', type=float, default=5e-4)
    ap.add_argument('--edge', type=float, default=0.5, help='the weight of the differences\' L1')
    ap.add_argument('--clip', type=float, default=50)
    ap.add_argument('--detail', type=float, default=2.0, help='the weight of the amount of detail (0: the softest, closest picture)')
    ap.add_argument('--soft', type=float, default=4)
    ap.add_argument('--window', type=int, default=16, help='what differs over more of the output\'s pixels than this is no detail (picture())')
    ap.add_argument('--gap', type=int, default=600, help='frames between two pairs that make another place')
    ap.add_argument('--hold', help='the folders held out, by name (else every fifth place)')
    ap.add_argument('--test', help='folders neither trained on nor shown before the end: the final table is theirs')
    ap.add_argument('--preview')
    ap.add_argument('--report')
    ap.add_argument('--vector')
    ap.add_argument('--seed', type=int, default=1)
    a = ap.parse_args()
    folders = [e for d in a.pairs.split(',') for e in [d] + sorted(glob.glob(os.path.join(d, '*/')))]
    files = [f for d in folders for f in sorted(glob.glob(os.path.join(d, 'pair-*.bin')))]
    if not files:
        sys.exit(f'no pair-*.bin in {a.pairs}')
    dev = 'mps' if torch.backends.mps.is_available() else 'cuda' if torch.cuda.is_available() else 'cpu'
    torch.manual_seed(a.seed)
    rng = np.random.default_rng(a.seed)
    pl = places(files, a.gap)
    odd = sum(ratio(d) is None for p in pl for d in p)
    if odd:
        print(f'{odd} pairs of an odd ratio left out')
    pl = [[d for d in p if ratio(d)] for p in pl]
    where = lambda d: os.path.basename(os.path.dirname(d['path']))
    names = a.hold.split(',') if a.hold else None
    held = lambda i, p: where(p[0]) in names if names else i % 5 == 2
    pl = [p for p in pl if p]
    test = [d for p in pl if a.test and where(p[0]) in a.test.split(',') for d in p]
    pl = [p for p in pl if not (a.test and where(p[0]) in a.test.split(','))]
    val = [d for i, p in enumerate(pl) if held(i, p) for d in p]
    train = [d for i, p in enumerate(pl) if not held(i, p) for d in p]
    if not val:
        val, train = train[::8], [d for i, d in enumerate(train) if i % 8]
    print(f'{len(files)} pairs in {len(pl)} places ({", ".join(str(len(p)) for p in pl)}); {len(train)} to train, {len(val)} held out; on {dev}')
    print('sizes', sorted({(d['x'].shape[1], d['x'].shape[0], d['y'].shape[1], d['y'].shape[0]) for d in train + val}), flush=True)

    with torch.no_grad():
        for d in train + val + test:
            picture(d, dev, a.window)

    def get(d):
        x, y = d['x'].float(), d['y'].float()
        return x, y, still(x, d['z'].float(), *y.shape[2:])
    net = Net(a.width, a.depth).to(dev)
    opt = torch.optim.Adam(net.parameters(), lr=a.lr)
    sched = torch.optim.lr_scheduler.OneCycleLR(opt, a.lr, total_steps=a.steps, pct_start=0.05)

    @torch.no_grad()
    def show(name, f, quiet=False, raw=False, place=None):
        def each():
            for d in val:
                if place and where(d) != place:
                    continue
                x, y, m = get(d)
                yield f(x, *y.shape[2:]), d['raw'].to(dev).float() if raw else y, m
        return table(name, each(), quiet)

    def run(x, oh, ow):
        return shown(x, net(x), oh, ow)
    print('held out, before:')
    show('bicubic', bicubic)
    # (the app runs FSR 1 on the scene's values as they are, linear light included: exec.c scene_upscale)
    linear = val[0]['fmt'] == 122
    fsr = (lambda x, oh, ow: fsr1(x * x, oh, ow).clamp(0, 1).sqrt()) if linear else fsr1
    show('FSR 1', fsr)

    @torch.no_grad()
    def measure_scales():
        s, net.scales = net.scales, None
        acts = [[] for _ in net.body]
        for d in train[::max(1, len(train) // 40)]:
            keep = []
            net(get(d)[0], keep)
            for i, h in enumerate(keep):
                v = h.flatten()[::97].cpu().numpy()
                acts[i].append(np.quantile(v, 0.9999))
        net.scales = s
        return [max(float(np.mean(v)), 1e-3) / 255 for v in acts]
    # The crops: the pictures stay on the GPU; a batch is of one ratio, its crops from different pictures
    groups = {}
    for d in train:
        groups.setdefault(ratio(d), []).append(d)
    keys = sorted(groups)
    share = np.array([len(groups[k]) for k in keys], float)
    share /= share.sum()
    edge = 12  # (texels at a crop's border whose surroundings are cut off: no loss there)

    def batch():
        k = keys[rng.choice(len(keys), p=share)]
        n, m = k
        c, C = a.crop, a.crop * m // n
        xs, ys, zs = [], [], []
        for i in rng.integers(0, len(groups[k]), a.batch):
            d = groups[k][i]
            h, w = d['x'].shape[2:]
            cy, cx = (int(rng.integers(0, (v - c) // n + 1)) * n for v in (h, w))
            oy, ox = cy * m // n, cx * m // n
            xs.append(d['x'][:, :, cy:cy + c, cx:cx + c].float())
            zs.append(d['z'][:, :, cy:cy + c, cx:cx + c].float())
            ys.append(d['y'][:, :, oy:oy + C, ox:ox + C].float())
        x, y, z = torch.cat(xs), torch.cat(ys), torch.cat(zs)
        mask = still(x, z, C, C)
        e = edge * m // n
        mask[:, :, :e] = mask[:, :, -e:] = 0
        mask[:, :, :, :e] = mask[:, :, :, -e:] = 0
        if rng.integers(0, 2):
            x, y, mask = x.flip(3), y.flip(3), mask.flip(3)
        return x, y, mask
    qat = a.steps * 3 // 4
    every = max(1, a.steps // 20)
    t0, tl, tb = time.time(), 0, 0
    for st in range(a.steps):
        if st == qat:
            net.scales = measure_scales()
            print('8 bits from here')
        x, y, m = batch()
        C = y.shape[2]
        loss = loss_of(compose(x, net(x), C, C), y, m, a.edge, a.soft, a.detail)
        opt.zero_grad()
        loss.backward()
        nn.utils.clip_grad_norm_(net.parameters(), a.clip)
        opt.step()
        sched.step()
        if st % 10 == 0:
            with torch.no_grad():
                tl += loss.item()
                tb += loss_of(bicubic(x, C, C), y, m, a.edge, a.soft, a.detail).item()
        if (st + 1) % every == 0:
            m4 = show('', run, quiet=True)
            print(f'step {st + 1}/{a.steps}, {time.time() - t0:.0f} s: loss {tl / tb:.4f} of bicubic\'s; held out L1 {m4[0]:.3f} PSNR {m4[1]:.2f} edges {m4[2]:.3f} '
                  f'sharpness {m4[3]:.3f}', flush=True)
            if not np.isfinite(tl):
                sys.exit('the loss is not a number')
            tl = tb = 0
    if test:  # (looked at once, at the end: the choices are made on the held out ones)
        val = test
    print('held out, after:' if not test else 'the test places, after:')
    rows = dict(bicubic=show('bicubic', bicubic), fsr1=show('FSR 1', fsr), net=show('the network, 8 bits', run))
    scales, net.scales = net.scales, None
    rows['net_floats'] = show('the network, floats', run)
    net.scales = scales
    print('held out, against the large picture as the game drew it, its light included:')
    rows['raw_bicubic'], rows['raw_fsr1'], rows['raw_net'] = show('bicubic', bicubic, raw=True), show('FSR 1', fsr, raw=True), show('the network, 8 bits', run, raw=True)
    for w in sorted({where(d) for d in val}):
        print(f'held out, {w}:')
        for k, n, f in (('bicubic', 'bicubic', bicubic), ('fsr1', 'FSR 1', fsr), ('net', 'the network, 8 bits', run)):
            rows[f'{w}_{k}'] = show(n, f, place=w)
    if a.report:
        with open(a.report, 'w') as f:
            json.dump(dict(held_out=len(val), train=len(train), places=len(pl), detail=a.detail,
                           rows={k: dict(zip(('l1', 'psnr', 'edges', 'sharpness'), map(float, v))) for k, v in rows.items()}), f, indent=1)
    layers = list(net.body) + [net.last]
    with open(a.out, 'wb') as f:
        f.write(b'NDSW' + struct.pack('<II', 1, len(layers)))
        for i, c in enumerate(layers):
            relu = i < len(net.body)
            w = c.weight.detach().cpu().numpy()  # [cout, cin, k, k]
            f.write(struct.pack('<IIIIf', w.shape[2], w.shape[1], w.shape[0], int(relu), scales[i] if relu else 1 / 255))
            f.write(np.ascontiguousarray(w.transpose(2, 3, 1, 0), dtype='<f4').tobytes())
            f.write(c.bias.detach().cpu().numpy().astype('<f4').tobytes())
    gmac = sum(c.weight.numel() for c in layers) * 1600 * 720 / 1e9
    print(f'weights: {a.out} ({os.path.getsize(a.out)} bytes), {gmac:.1f} GMAC at 1600x720; scales {", ".join(f"{s:.5f}" for s in scales)}')
    if a.vector:  # "NPUV", uint32 count, w, h, cin, cout, then each input's bytes (NHWC) and its expected output's
        same = [d for d in val if d['x'].shape == val[0]['x'].shape]
        with torch.no_grad(), open(a.vector, 'wb') as f:
            pick = same[::max(1, len(same) // 4)][:4]
            f.write(b'NPUV' + struct.pack('<5I', len(pick), pick[0]['x'].shape[3], pick[0]['x'].shape[2], 4, 16))
            for d in pick:
                x = d['x'].float()
                b = torch.cat([x, torch.ones_like(x[:, :1])], 1)
                for t in ((b[0] * 255).round(), (net(x)[0] * 255 + 128).round()):
                    f.write(t.clamp(0, 255).to(torch.uint8).permute(1, 2, 0).contiguous().cpu().numpy().tobytes())
    if a.preview:
        from PIL import Image
        os.makedirs(a.preview, exist_ok=True)
        with torch.no_grad():
            for k, d in enumerate(val[::max(1, len(val) // 8)][:8]):
                x, y, _ = get(d)
                oh, ow = y.shape[2:]
                for n, t in (('0-bicubic', bicubic(x, oh, ow)), ('1-fsr1', fsr1(x, oh, ow)), ('2-net', run(x, oh, ow)), ('3-truth', y)):
                    im = (t[0].clamp(0, 1).permute(1, 2, 0).cpu().numpy() * 255 + 0.5).astype(np.uint8)
                    Image.fromarray(im).save(os.path.join(a.preview, f'{k}-{n}.png'))


if __name__ == '__main__':
    main()
