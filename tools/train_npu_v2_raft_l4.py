#!/usr/bin/env python3
"""Colab NVIDIA L4 SOTA Training: Foldable-BN + Multi-Scale Aux + FlyingTOTK + RAFT-Large Distillation
-> NpuJointNet v2 (147,080 FP16 params, 26 MDLA 5.5 native NNAPI ops, 0 extra inference ops!).

Two-Phase Re-parameterized Pipeline (~5-6 min on NVIDIA L4 24 GB):
  Stage 0 (~18s or instant cache): Runs torchvision `raft_large(weights=DEFAULT)` bidirectionally on ALL 263
      real TOTK 1.4.3 Find X8 gameplay triplets (Lookout/Sky/Chasm/Cave/Depths) to extract exact midpoint
      flow V_mid, disocclusion mask occ_gt, and midpoint-aligned Engine-MV camera-warped triplets
      (WarpedPrev, MidWp, Curr, V_res, occ_wp).
  Phase 1 (3,000 steps, ~3.5 min): Trains `NpuJointNetV2Train` with:
      - Foldable `BatchNorm2d(eps=1e-3)` on all 16 conv/dw layers (eliminates ReLU death completely!)
      - Auxiliary multi-scale flow heads on s3 (1/8), d2 (1/4), d1 (1/2) (direct coarse-to-fine gradients!)
      - Infinite GPU-vectorized `FlyingTOTK` (real TOTK textures + pan/zoom/roll/still-bg + moving ellipses/bars)
      - Real TOTK RAFT-Large raw + Engine-MV camera-warped residual distillation + RIFE Laplacian warp loss
      - Structure-Tensor Edge-SR supervision + static zero-flow + hard scene-cut + exact +1.0px canary!
  Phase 2 (1,000 steps, ~2.0 min): Mathematically folds EVERY BatchNorm2d into Conv2d/DWConv2d weights+bias,
      discards aux heads -> exact 26-op `NpuJointNetV2`, and runs full 270x480 FP16 QAT fine-tuning + exact
      NumPy NHWC FP16 parity check (< 0.05) -> saves CRC32 `.npuflow v2` binary (`294,192 B`).
"""

from __future__ import annotations

import argparse
import io
import math
import struct
import time
import zipfile
import zlib
from pathlib import Path
from typing import Dict, List, Tuple

import numpy as np
from PIL import Image
import torch
import torch.nn as nn
import torch.nn.functional as F
from torchvision.models.optical_flow import Raft_Large_Weights, raft_large

TOTAL_V2_FP16 = 147080
NPU_FLOW_MAGIC = 0x4655504E
NPU_FLOW_VERSION = 1
NPU_JOINT_ARCH_V2 = 2


def nnapi_resize_bilinear(x: torch.Tensor, out_h: int, out_w: int) -> torch.Tensor:
    B, C, in_h, in_w = x.shape
    dev = x.device
    fy = torch.clamp(torch.arange(out_h, device=dev, dtype=torch.float32) * (float(in_h) / float(out_h)),
                     max=float(in_h - 1))
    fx = torch.clamp(torch.arange(out_w, device=dev, dtype=torch.float32) * (float(in_w) / float(out_w)),
                     max=float(in_w - 1))
    gy = 2.0 * (fy / max(in_h - 1, 1)) - 1.0
    gx = 2.0 * (fx / max(in_w - 1, 1)) - 1.0
    yy, xx = torch.meshgrid(gy, gx, indexing="ij")
    grid = torch.stack([xx, yy], dim=-1).unsqueeze(0).expand(B, out_h, out_w, 2).to(x.dtype)
    return F.grid_sample(x, grid, mode="bilinear", padding_mode="border", align_corners=True)


def fp16_ste(t: torch.Tensor) -> torch.Tensor:
    q = t.clamp(-12.0, 12.0).half().float()
    return t + (q - t).detach()


class QConv2d(nn.Conv2d):
    def forward(self, x: torch.Tensor, quant: bool = False) -> torch.Tensor:
        if quant:
            w = fp16_ste(self.weight)
            b = fp16_ste(self.bias) if self.bias is not None else None
            return F.conv2d(x, w, b, self.stride, self.padding, self.dilation, self.groups)
        return F.conv2d(x, self.weight, self.bias, self.stride, self.padding, self.dilation, self.groups)


class BNConv2d(nn.Module):
    """Training-only Conv2d + BatchNorm2d that folds mathematically into a single QConv2d with 0 extra ops."""
    def __init__(self, ci: int, co: int, k: int, p: int = 0, g: int = 1) -> None:
        super().__init__()
        self.conv = nn.Conv2d(ci, co, k, padding=p, groups=g, bias=False)
        self.bn = nn.BatchNorm2d(co, eps=1e-3, momentum=0.05)

    def forward(self, x: torch.Tensor) -> torch.Tensor:
        return self.bn(self.conv(x))

    @torch.no_grad()
    def fold_into(self, dst: QConv2d) -> None:
        w = self.conv.weight.detach().float()
        gamma = self.bn.weight.detach().float()
        beta = self.bn.bias.detach().float()
        mean = self.bn.running_mean.detach().float()
        var = self.bn.running_var.detach().float()
        inv_std = gamma / torch.sqrt(var + self.bn.eps)
        w_f = w * inv_std.view(-1, 1, 1, 1)
        b_f = beta - mean * inv_std
        dst.weight.copy_(w_f.clamp(-11.5, 11.5).to(dst.weight.dtype))
        dst.bias.copy_(b_f.clamp(-11.5, 11.5).to(dst.bias.dtype))


class NpuJointNetV2(nn.Module):
    """Exact 26-op MDLA 5.5 NNAPI architecture (147,080 FP16 params, 0 BatchNorm ops)."""
    def __init__(self) -> None:
        super().__init__()
        self.s0_c1 = QConv2d(8, 24, 3, padding=1)
        self.s0_dw = QConv2d(24, 24, 3, padding=1, groups=24)
        self.s0_c2 = QConv2d(24, 24, 1, padding=0)
        self.s1_c1 = QConv2d(8, 32, 3, padding=1)
        self.s1_dw = QConv2d(32, 32, 3, padding=1, groups=32)
        self.s1_c2 = QConv2d(32, 32, 3, padding=1)
        self.s2_c1 = QConv2d(8, 48, 3, padding=1)
        self.s2_dw = QConv2d(48, 48, 3, padding=1, groups=48)
        self.s2_c2 = QConv2d(48, 48, 3, padding=1)
        self.s3_c1 = QConv2d(8, 64, 3, padding=1)
        self.s3_c2 = QConv2d(64, 64, 3, padding=1)
        self.s3_c3 = QConv2d(64, 32, 3, padding=1)
        self.d2_c1 = QConv2d(80, 32, 3, padding=1)
        self.d1_c1 = QConv2d(64, 24, 3, padding=1)
        self.d0_c1 = QConv2d(48, 24, 3, padding=1)
        self.d0_dw = QConv2d(24, 24, 3, padding=1, groups=24)
        self.head  = QConv2d(24, 8, 1, padding=0)

    def forward(self, x: torch.Tensor, quant: bool = False) -> torch.Tensor:
        _, _, H, W = x.shape
        H1, W1 = (H + 1) // 2, (W + 1) // 2
        H2, W2 = (H1 + 1) // 2, (W1 + 1) // 2
        s0 = F.relu(self.s0_c2(F.relu(self.s0_dw(F.relu(self.s0_c1(x, quant)), quant)), quant))
        p1 = F.avg_pool2d(x, 2, stride=2, ceil_mode=True, count_include_pad=False)
        s1 = F.relu(self.s1_c2(F.relu(self.s1_dw(F.relu(self.s1_c1(p1, quant)), quant)), quant))
        p2 = F.avg_pool2d(p1, 2, stride=2, ceil_mode=True, count_include_pad=False)
        s2 = F.relu(self.s2_c2(F.relu(self.s2_dw(F.relu(self.s2_c1(p2, quant)), quant)), quant))
        p3 = F.avg_pool2d(p2, 2, stride=2, ceil_mode=True, count_include_pad=False)
        s3 = F.relu(self.s3_c3(F.relu(self.s3_c2(F.relu(self.s3_c1(p3, quant)), quant)), quant))
        u3 = nnapi_resize_bilinear(s3, H2, W2)
        d2 = F.relu(self.d2_c1(torch.cat([s2, u3], dim=1), quant))
        u2 = nnapi_resize_bilinear(d2, H1, W1)
        d1 = F.relu(self.d1_c1(torch.cat([s1, u2], dim=1), quant))
        u1 = nnapi_resize_bilinear(d1, H, W)
        d0 = F.relu(self.d0_dw(F.relu(self.d0_c1(torch.cat([s0, u1], dim=1), quant)), quant))
        return self.head(d0, quant)

    def ordered_layers(self):
        return [
            ("s0_c1", self.s0_c1, False), ("s0_dw", self.s0_dw, True),  ("s0_c2", self.s0_c2, False),
            ("s1_c1", self.s1_c1, False), ("s1_dw", self.s1_dw, True),  ("s1_c2", self.s1_c2, False),
            ("s2_c1", self.s2_c1, False), ("s2_dw", self.s2_dw, True),  ("s2_c2", self.s2_c2, False),
            ("s3_c1", self.s3_c1, False), ("s3_c2", self.s3_c2, False), ("s3_c3", self.s3_c3, False),
            ("d2_c1", self.d2_c1, False), ("d1_c1", self.d1_c1, False),
            ("d0_c1", self.d0_c1, False), ("d0_dw", self.d0_dw, True),  ("head",  self.head,  False),
        ]

    def export_flat_fp16(self) -> np.ndarray:
        chunks = []
        for _, layer, is_dw in self.ordered_layers():
            w = layer.weight.detach().float().cpu().clamp(-12.0, 12.0)
            b = layer.bias.detach().float().cpu().clamp(-12.0, 12.0)
            w_nn = w.permute(1, 2, 3, 0).contiguous().numpy() if is_dw else w.permute(0, 2, 3, 1).contiguous().numpy()
            chunks.append(w_nn.astype(np.float16).ravel())
            chunks.append(b.numpy().astype(np.float16).ravel())
        flat = np.concatenate(chunks)
        assert flat.size == TOTAL_V2_FP16
        return flat


class NpuJointNetV2Train(nn.Module):
    """Phase-1 Foldable-BN + Multi-Scale Auxiliary Supervision wrapper around NpuJointNetV2."""
    def __init__(self) -> None:
        super().__init__()
        self.s0_c1 = BNConv2d(8, 24, 3, 1)
        self.s0_dw = BNConv2d(24, 24, 3, 1, 24)
        self.s0_c2 = BNConv2d(24, 24, 1, 0)
        self.s1_c1 = BNConv2d(8, 32, 3, 1)
        self.s1_dw = BNConv2d(32, 32, 3, 1, 32)
        self.s1_c2 = BNConv2d(32, 32, 3, 1)
        self.s2_c1 = BNConv2d(8, 48, 3, 1)
        self.s2_dw = BNConv2d(48, 48, 3, 1, 48)
        self.s2_c2 = BNConv2d(48, 48, 3, 1)
        self.s3_c1 = BNConv2d(8, 64, 3, 1)
        self.s3_c2 = BNConv2d(64, 64, 3, 1)
        self.s3_c3 = BNConv2d(64, 32, 3, 1)
        self.d2_c1 = BNConv2d(80, 32, 3, 1)
        self.d1_c1 = BNConv2d(64, 24, 3, 1)
        self.d0_c1 = BNConv2d(48, 24, 3, 1)
        self.d0_dw = BNConv2d(24, 24, 3, 1, 24)
        self.head  = nn.Conv2d(24, 8, 1, padding=0)
        # Training-only multi-scale auxiliary flow heads (discarded on fold!)
        self.aux_s3 = nn.Conv2d(32, 2, 1)
        self.aux_d2 = nn.Conv2d(32, 2, 1)
        self.aux_d1 = nn.Conv2d(24, 2, 1)
        nn.init.normal_(self.head.weight, std=0.05)
        nn.init.zeros_(self.head.bias)

    def forward(self, x: torch.Tensor, return_aux: bool = False):
        _, _, H, W = x.shape
        H1, W1 = (H + 1) // 2, (W + 1) // 2
        H2, W2 = (H1 + 1) // 2, (W1 + 1) // 2
        s0 = F.relu(self.s0_c2(F.relu(self.s0_dw(F.relu(self.s0_c1(x))))))
        p1 = F.avg_pool2d(x, 2, stride=2, ceil_mode=True, count_include_pad=False)
        s1 = F.relu(self.s1_c2(F.relu(self.s1_dw(F.relu(self.s1_c1(p1))))))
        p2 = F.avg_pool2d(p1, 2, stride=2, ceil_mode=True, count_include_pad=False)
        s2 = F.relu(self.s2_c2(F.relu(self.s2_dw(F.relu(self.s2_c1(p2))))))
        p3 = F.avg_pool2d(p2, 2, stride=2, ceil_mode=True, count_include_pad=False)
        s3 = F.relu(self.s3_c3(F.relu(self.s3_c2(F.relu(self.s3_c1(p3))))))
        u3 = nnapi_resize_bilinear(s3, H2, W2)
        d2 = F.relu(self.d2_c1(torch.cat([s2, u3], dim=1)))
        u2 = nnapi_resize_bilinear(d2, H1, W1)
        d1 = F.relu(self.d1_c1(torch.cat([s1, u2], dim=1)))
        u1 = nnapi_resize_bilinear(d1, H, W)
        d0 = F.relu(self.d0_dw(F.relu(self.d0_c1(torch.cat([s0, u1], dim=1)))))
        out = self.head(d0)
        if return_aux:
            return out, (self.aux_s3(s3), self.aux_d2(d2), self.aux_d1(d1))
        return out

    @torch.no_grad()
    def fold_to_deploy(self) -> NpuJointNetV2:
        self.eval()
        dep = NpuJointNetV2().to(next(self.parameters()).device)
        names = [
            "s0_c1", "s0_dw", "s0_c2", "s1_c1", "s1_dw", "s1_c2",
            "s2_c1", "s2_dw", "s2_c2", "s3_c1", "s3_c2", "s3_c3",
            "d2_c1", "d1_c1", "d0_c1", "d0_dw",
        ]
        for nm in names:
            getattr(self, nm).fold_into(getattr(dep, nm))
        dep.head.weight.copy_(self.head.weight.detach().float().clamp(-11.5, 11.5))
        dep.head.bias.copy_(self.head.bias.detach().float().clamp(-11.5, 11.5))
        return dep


def rgb_to_luma(rgb: torch.Tensor) -> torch.Tensor:
    return 0.299 * rgb[:, 0:1] + 0.587 * rgb[:, 1:2] + 0.114 * rgb[:, 2:3]


def pack_rgbl(i0: torch.Tensor, i1: torch.Tensor) -> torch.Tensor:
    return torch.cat([i0, rgb_to_luma(i0), i1, rgb_to_luma(i1)], dim=1)


def warp_image(img: torch.Tensor, dx: torch.Tensor, dy: torch.Tensor) -> torch.Tensor:
    B, C, H, W = img.shape
    yy, xx = torch.meshgrid(
        torch.arange(H, device=img.device, dtype=torch.float32),
        torch.arange(W, device=img.device, dtype=torch.float32),
        indexing="ij",
    )
    gx = 2.0 * ((xx.unsqueeze(0) + dx) / max(W - 1, 1)) - 1.0
    gy = 2.0 * ((yy.unsqueeze(0) + dy) / max(H - 1, 1)) - 1.0
    return F.grid_sample(img, torch.stack([gx, gy], dim=-1).to(img.dtype),
                         mode="bilinear", padding_mode="border", align_corners=True)


def charbonnier(a: torch.Tensor, b: torch.Tensor, eps: float = 1e-3) -> torch.Tensor:
    d = a - b
    return torch.sqrt(d * d + eps * eps)


def sobel_grads(img: torch.Tensor) -> Tuple[torch.Tensor, torch.Tensor]:
    C = img.shape[1]
    kx = torch.tensor([[-3.0, 0.0, 3.0], [-10.0, 0.0, 10.0], [-3.0, 0.0, 3.0]],
                      device=img.device, dtype=img.dtype).view(1, 1, 3, 3) / 32.0
    ky = kx.transpose(2, 3)
    return F.conv2d(img, kx.expand(C, 1, 3, 3), padding=1, groups=C), \
           F.conv2d(img, ky.expand(C, 1, 3, 3), padding=1, groups=C)


def laplacian_pyramid_loss(pred: torch.Tensor, target: torch.Tensor, levels: int = 3) -> torch.Tensor:
    loss = pred.new_tensor(0.0)
    p, t = pred, target
    for lv in range(levels):
        p_dn = F.avg_pool2d(p, 2, 2)
        t_dn = F.avg_pool2d(t, 2, 2)
        p_up = F.interpolate(p_dn, size=p.shape[-2:], mode="bilinear", align_corners=False)
        t_up = F.interpolate(t_dn, size=t.shape[-2:], mode="bilinear", align_corners=False)
        loss = loss + charbonnier(p - p_up, t - t_up, 1e-3).mean() * (1.0 + 0.5 * lv)
        p, t = p_dn, t_dn
    return loss + charbonnier(p, t, 1e-3).mean()


def structure_tensor_targets(curr_rgb: torch.Tensor):
    lum = rgb_to_luma(curr_rgb)
    gx, gy = sobel_grads(lum)
    rgx, rgy = sobel_grads(curr_rgb[:, 0:1] - curr_rgb[:, 1:2])
    bgx, bgy = sobel_grads(curr_rgb[:, 2:3] - curr_rgb[:, 1:2])
    jxx = gx * gx + 0.12 * (rgx * rgx + bgx * bgx)
    jyy = gy * gy + 0.12 * (rgy * rgy + bgy * bgy)
    jxy = gx * gy + 0.12 * (rgx * rgy + bgx * bgy)
    g1 = torch.tensor([1.0, 4.0, 6.0, 4.0, 1.0], device=curr_rgb.device, dtype=curr_rgb.dtype) / 16.0
    g2 = (g1[:, None] * g1[None, :]).view(1, 1, 5, 5)
    sxx = F.conv2d(jxx, g2, padding=2)
    syy = F.conv2d(jyy, g2, padding=2)
    sxy = F.conv2d(jxy, g2, padding=2)
    theta = 0.5 * torch.atan2(2.0 * sxy, sxx - syy + 1e-8)
    tx, ty = -torch.sin(theta), torch.cos(theta)
    sgn = torch.where((tx * (-gy) + ty * gx) >= 0.0, 1.0, -1.0)
    gmag = torch.sqrt(gx * gx + gy * gy + 0.10 * (rgx * rgx + rgy * rgy + bgx * bgx + bgy * bgy) + 1e-8)
    weber_g = gmag / torch.clamp(lum + 0.12, min=0.16)
    edge_str = torch.tanh(2.4 * weber_g)
    tgt_tx = tx * sgn * edge_str
    tgt_ty = ty * sgn * edge_str
    lap_k = torch.tensor([[-1.0, -1.0, -1.0], [-1.0, 8.0, -1.0], [-1.0, -1.0, -1.0]],
                         device=curr_rgb.device, dtype=curr_rgb.dtype).view(1, 1, 3, 3) / 8.0
    lap = torch.abs(F.conv2d(lum, lap_k, padding=1))
    sr_gain = torch.clamp(lap * 4.0 / torch.clamp(lum + 0.18, min=0.22), 0.0, 1.0) * edge_str
    return tgt_tx, tgt_ty, sr_gain, edge_str


def load_zip_triplets(zip_path: Path, dev: torch.device) -> torch.Tensor:
    trips = []
    with zipfile.ZipFile(zip_path, "r") as zf:
        n = len(zf.namelist()) // 3
        for i in range(n):
            imgs = [np.asarray(Image.open(io.BytesIO(zf.read(f"t{i:04d}_{k}.jpg"))).convert("RGB"), dtype=np.uint8)
                    for k in range(3)]
            trips.append(np.stack(imgs, axis=0))
    arr = np.stack(trips, axis=0)
    return torch.from_numpy(arr).permute(0, 1, 4, 2, 3).contiguous().to(dev)


@torch.no_grad()
def run_raft_teacher(pool_u8: torch.Tensor, dev: torch.device, cache_path: Path | None = None):
    if cache_path is not None and cache_path.exists():
        d = torch.load(cache_path, map_location=dev)
        print(f"[raft-teacher] loaded cached RAFT labels from {cache_path}", flush=True)
        return d["vmid"], d["occ"], d["wp"], d["mwp"], d["vres"], d["occ_wp"]

    t0 = time.time()
    raft = raft_large(weights=Raft_Large_Weights.DEFAULT).to(dev).eval()
    N, _, _, H, W = pool_u8.shape
    pad_h = (8 - (H % 8)) % 8
    pad_w = (8 - (W % 8)) % 8

    def raft_pair(a: torch.Tensor, b: torch.Tensor) -> torch.Tensor:
        a_n = F.pad(a * 2.0 - 1.0, (0, pad_w, 0, pad_h), mode="replicate")
        b_n = F.pad(b * 2.0 - 1.0, (0, pad_w, 0, pad_h), mode="replicate")
        fl = raft(a_n, b_n, num_flow_updates=16)[-1]
        return fl[:, :, :H, :W]

    gt_vmid = torch.empty((N, 2, H, W), dtype=torch.float16, device=dev)
    gt_occ = torch.empty((N, 1, H, W), dtype=torch.float16, device=dev)
    warped_i0 = torch.empty((N, 3, H, W), dtype=torch.uint8, device=dev)
    mid_wp = torch.empty((N, 3, H, W), dtype=torch.uint8, device=dev)
    gt_vres = torch.empty((N, 2, H, W), dtype=torch.float16, device=dev)
    gt_occ_wp = torch.empty((N, 1, H, W), dtype=torch.float16, device=dev)

    raft_mse_sum, blend_mse_sum = 0.0, 0.0
    bs = 12
    for s in range(0, N, bs):
        e = min(N, s + bs)
        i0 = pool_u8[s:e, 0].float() / 255.0
        i1 = pool_u8[s:e, 1].float() / 255.0
        i2 = pool_u8[s:e, 2].float() / 255.0

        f_m0 = raft_pair(i1, i0)
        f_m2 = raft_pair(i1, i2)
        w0 = warp_image(i0, f_m0[:, 0], f_m0[:, 1])
        w2 = warp_image(i2, f_m2[:, 0], f_m2[:, 1])
        e0 = (w0 - i1).abs().mean(dim=1, keepdim=True)
        e2 = (w2 - i1).abs().mean(dim=1, keepdim=True)
        occ = torch.tanh((e0 - e2) * 14.0)
        w_occ = 0.5 + 0.5 * occ
        vmid = ((1.0 - w_occ) * (-2.0 * f_m0) + w_occ * (+2.0 * f_m2)).clamp(-22.0, 22.0)

        tw0 = warp_image(i0, -0.5 * vmid[:, 0], -0.5 * vmid[:, 1])
        tw2 = warp_image(i2, +0.5 * vmid[:, 0], +0.5 * vmid[:, 1])
        tpred = (1.0 - w_occ) * tw0 + w_occ * tw2
        raft_mse_sum += F.mse_loss(tpred[:, :, 16:-16, 16:-16], i1[:, :, 16:-16, 16:-16]).item() * (e - s)
        blend_mse_sum += F.mse_loss(0.5 * (i0 + i2)[:, :, 16:-16, 16:-16], i1[:, :, 16:-16, 16:-16]).item() * (e - s)

        med_vx = vmid[:, 0].flatten(1).median(dim=1).values.view(-1, 1, 1)
        med_vy = vmid[:, 1].flatten(1).median(dim=1).values.view(-1, 1, 1)
        dx_full = (-med_vx).expand(-1, H, W)
        dy_full = (-med_vy).expand(-1, H, W)
        dx_half = (-0.5 * med_vx).expand(-1, H, W)
        dy_half = (-0.5 * med_vy).expand(-1, H, W)
        wp0 = warp_image(i0, dx_full, dy_full)
        mwp = warp_image(i1, dx_half, dy_half)
        vres_raw = torch.stack([vmid[:, 0] - med_vx, vmid[:, 1] - med_vy], dim=1)
        vres = warp_image(vres_raw, dx_half, dy_half).clamp(-18.0, 18.0)
        occ_wp = warp_image(occ, dx_half, dy_half).clamp(-1.0, 1.0)

        gt_vmid[s:e] = vmid.half()
        gt_occ[s:e] = occ.half()
        warped_i0[s:e] = (wp0 * 255.0).round().clamp(0, 255).to(torch.uint8)
        mid_wp[s:e] = (mwp * 255.0).round().clamp(0, 255).to(torch.uint8)
        gt_vres[s:e] = vres.half()
        gt_occ_wp[s:e] = occ_wp.half()

    del raft
    torch.cuda.empty_cache()
    if cache_path is not None:
        torch.save({
            "vmid": gt_vmid.cpu(), "occ": gt_occ.cpu(), "wp": warped_i0.cpu(),
            "mwp": mid_wp.cpu(), "vres": gt_vres.cpu(), "occ_wp": gt_occ_wp.cpu(),
        }, cache_path)
    r_psnr = -10.0 * math.log10(max(raft_mse_sum / N, 1e-8))
    b_psnr = -10.0 * math.log10(max(blend_mse_sum / N, 1e-8))
    print(f"[raft-teacher] labeled {N} real TOTK 480x270 triplets in {time.time()-t0:.1f}s | "
          f"RAFT ceiling PSNR={r_psnr:.2f} dB vs linear blend={b_psnr:.2f} dB (+{r_psnr-b_psnr:.2f} dB!)", flush=True)
    return gt_vmid, gt_occ, warped_i0, mid_wp, gt_vres, gt_occ_wp


def gen_flying_totk(pool_u8: torch.Tensor, tr_idx: torch.Tensor, B: int, Hc: int, Wc: int):
    """Pure GPU-vectorized FlyingTOTK generator (0 Python loops): real TOTK cel-shaded backgrounds +
    moving foreground cutouts (ellipses + thin rotated swords/pillars) with exact midpoint flow & disocclusion."""
    _, _, _, H, W = pool_u8.shape
    dev = pool_u8.device
    idx_b = tr_idx[torch.randint(0, len(tr_idx), (B,), device=dev)]
    idx_f = tr_idx[torch.randint(0, len(tr_idx), (B,), device=dev)]
    fr_b = torch.randint(0, 3, (B,), device=dev)
    fr_f = torch.randint(0, 3, (B,), device=dev)
    bg_src = pool_u8[idx_b, fr_b].float() / 255.0
    fg_src = pool_u8[idx_f, fr_f].float() / 255.0
    # Random dark-cave/daylight brightness & mild chroma jitter so zero memorization!
    bg_src = (bg_src * torch.empty(B, 3, 1, 1, device=dev).uniform_(0.38, 1.12)).clamp(0.0, 1.0)
    fg_src = (fg_src * torch.empty(B, 3, 1, 1, device=dev).uniform_(0.38, 1.12)).clamp(0.0, 1.0)
    # Random horizontal flip on sources
    flp = (torch.rand(B, device=dev) < 0.5)
    bg_src[flp] = bg_src[flp].flip(3)
    fg_src[flp] = fg_src[flp].flip(3)

    yy_g, xx_g = torch.meshgrid(
        torch.linspace(-1.0, 1.0, Hc, device=dev),
        torch.linspace(-1.0, 1.0, Wc, device=dev),
        indexing="ij",
    )
    # 40% zero-background (exact Engine-MV camera-warped mode!), 60% pan/zoom/roll!
    still_bg = (torch.rand(B, 1, 1, device=dev) < 0.40).float()
    tx = (1.0 - still_bg) * torch.empty(B, 1, 1, device=dev).uniform_(-13.0, 13.0)
    ty = (1.0 - still_bg) * torch.empty(B, 1, 1, device=dev).uniform_(-8.5, 8.5)
    zx = (1.0 - still_bg) * torch.empty(B, 1, 1, device=dev).uniform_(-5.0, 5.0)
    zy = (1.0 - still_bg) * torch.empty(B, 1, 1, device=dev).uniform_(-3.5, 3.5)
    rot = (1.0 - still_bg) * torch.empty(B, 1, 1, device=dev).uniform_(-3.5, 3.5)
    bvx = tx + zx * xx_g.unsqueeze(0) - rot * yy_g.unsqueeze(0)
    bvy = ty + rot * xx_g.unsqueeze(0) + zy * yy_g.unsqueeze(0)

    fg_m = torch.zeros(B, Hc, Wc, device=dev)
    fvx = torch.zeros(B, Hc, Wc, device=dev)
    fvy = torch.zeros(B, Hc, Wc, device=dev)
    # 3 random foreground sprites (mix of rounded character silhouettes & thin sword/pillar bars)
    for k in range(3):
        cx = torch.empty(B, 1, 1, device=dev).uniform_(-0.78, 0.78)
        cy = torch.empty(B, 1, 1, device=dev).uniform_(-0.78, 0.78)
        ang = torch.empty(B, 1, 1, device=dev).uniform_(0.0, math.pi)
        ca, sa = torch.cos(ang), torch.sin(ang)
        xr = (xx_g.unsqueeze(0) - cx) * ca + (yy_g.unsqueeze(0) - cy) * sa
        yr = -(xx_g.unsqueeze(0) - cx) * sa + (yy_g.unsqueeze(0) - cy) * ca
        if k == 2:
            # Thin rotated sword/pillar/limb bar
            rx = torch.empty(B, 1, 1, device=dev).uniform_(0.025, 0.09)
            ry = torch.empty(B, 1, 1, device=dev).uniform_(0.18, 0.55)
            obj = ((xr.abs() <= rx) & (yr.abs() <= ry)).float()
        else:
            rx = torch.empty(B, 1, 1, device=dev).uniform_(0.06, 0.34)
            ry = torch.empty(B, 1, 1, device=dev).uniform_(0.08, 0.42)
            obj = (((xr / rx) ** 2 + (yr / ry) ** 2) <= 1.0).float()
        ovx = torch.empty(B, 1, 1, device=dev).uniform_(-15.0, 15.0)
        ovy = torch.empty(B, 1, 1, device=dev).uniform_(-10.0, 10.0)
        fvx = torch.where(obj > 0.5, ovx.expand_as(fvx), fvx)
        fvy = torch.where(obj > 0.5, ovy.expand_as(fvy), fvy)
        fg_m = torch.maximum(fg_m, obj)

    max_oy = max(H - Hc - 18, 19)
    max_ox = max(W - Wc - 18, 19)
    oy = torch.empty(B, 1, 1, device=dev).uniform_(18.0, float(max_oy)) if H > Hc + 36 else torch.full((B, 1, 1), 0.5 * (H - Hc), device=dev)
    ox = torch.empty(B, 1, 1, device=dev).uniform_(18.0, float(max_ox)) if W > Wc + 36 else torch.full((B, 1, 1), 0.5 * (W - Wc), device=dev)
    py = (torch.arange(Hc, device=dev, dtype=torch.float32).view(1, Hc, 1) + oy).expand(B, Hc, Wc)
    px = (torch.arange(Wc, device=dev, dtype=torch.float32).view(1, 1, Wc) + ox).expand(B, Hc, Wc)

    def sample_src(src, sx, sy):
        gx = 2.0 * (sx / max(W - 1, 1)) - 1.0
        gy = 2.0 * (sy / max(H - 1, 1)) - 1.0
        return F.grid_sample(src, torch.stack([gx, gy], dim=-1), mode="bilinear", padding_mode="border", align_corners=True)

    bg0 = sample_src(bg_src, px + 0.5 * bvx, py + 0.5 * bvy)
    bgm = sample_src(bg_src, px,             py)
    bg2 = sample_src(bg_src, px - 0.5 * bvx, py - 0.5 * bvy)
    fg0 = sample_src(fg_src, px + 0.5 * fvx, py + 0.5 * fvy)
    fgm = sample_src(fg_src, px,             py)
    fg2 = sample_src(fg_src, px - 0.5 * fvx, py - 0.5 * fvy)

    m_mid = fg_m.unsqueeze(1)
    m0 = warp_image(m_mid, +0.5 * fvx, +0.5 * fvy)
    m2 = warp_image(m_mid, -0.5 * fvx, -0.5 * fvy)

    i0 = bg0 * (1.0 - m0) + fg0 * m0
    im = bgm * (1.0 - m_mid) + fgm * m_mid
    i2 = bg2 * (1.0 - m2) + fg2 * m2

    gvx = (m_mid * fvx.unsqueeze(1) + (1.0 - m_mid) * bvx.unsqueeze(1)).clamp(-18.0, 18.0)
    gvy = (m_mid * fvy.unsqueeze(1) + (1.0 - m_mid) * bvy.unsqueeze(1)).clamp(-18.0, 18.0)
    m0_bg = warp_image(m0, -0.5 * bvx, -0.5 * bvy)
    m2_bg = warp_image(m2, +0.5 * bvx, +0.5 * bvy)
    gocc = (1.0 - m_mid) * (m0_bg * (1.0 - m2_bg) - m2_bg * (1.0 - m0_bg))
    return i0, im, i2, torch.cat([gvx, gvy], dim=1), gocc


def aux_flow_loss(aux_preds, gt_flow: torch.Tensor) -> torch.Tensor:
    s3_p, d2_p, d1_p = aux_preds
    gt_s3 = F.interpolate(gt_flow, size=s3_p.shape[-2:], mode="area")
    gt_d2 = F.interpolate(gt_flow, size=d2_p.shape[-2:], mode="area")
    gt_d1 = F.interpolate(gt_flow, size=d1_p.shape[-2:], mode="area")
    return (0.25 * F.smooth_l1_loss(s3_p, gt_s3, beta=1.0) +
            0.35 * F.smooth_l1_loss(d2_p, gt_d2, beta=1.0) +
            0.45 * F.smooth_l1_loss(d1_p, gt_d1, beta=1.0))


def verify_numpy_nhwc_parity(model: NpuJointNetV2, flat_fp16: np.ndarray) -> float:
    model.eval()
    H, W = 34, 48
    rng = np.random.default_rng(42)
    inp_nhwc = rng.uniform(0.05, 0.95, size=(H, W, 8)).astype(np.float16).astype(np.float32)
    with torch.no_grad():
        x_pt = torch.from_numpy(inp_nhwc).permute(2, 0, 1).unsqueeze(0).to(next(model.parameters()).device)
        out_pt = model(x_pt, quant=True)[0].permute(1, 2, 0).cpu().numpy().astype(np.float16).astype(np.float32)

    wf = flat_fp16.astype(np.float32)
    off = 0
    def take(shape):
        nonlocal off
        n = int(np.prod(shape))
        a = wf[off:off + n].reshape(shape)
        off += n
        return a
    def conv(x, Cout, K, relu=True):
        Cin = x.shape[2]; w = take((Cout, K, K, Cin)); b = take((Cout,))
        h, wid, _ = x.shape
        if K == 1: y = np.tensordot(x, w[:, 0, 0, :], axes=([2], [1])) + b
        else:
            xp = np.pad(x, ((1, 1), (1, 1), (0, 0)))
            cols = np.concatenate([xp[kr:kr + h, kc:kc + wid, :] for kr in range(3) for kc in range(3)], axis=2)
            y = (cols.reshape(h * wid, 9 * Cin) @ w.reshape(Cout, 9 * Cin).T).reshape(h, wid, Cout) + b
        return np.maximum(y, 0.0) if relu else y
    def dw(x):
        C = x.shape[2]; w = take((1, 3, 3, C)); b = take((C,))
        h, wid, _ = x.shape; xp = np.pad(x, ((1, 1), (1, 1), (0, 0)))
        y = np.broadcast_to(b, (h, wid, C)).copy()
        for kr in range(3):
            for kc in range(3): y += xp[kr:kr + h, kc:kc + wid, :] * w[0, kr, kc, :]
        return np.maximum(y, 0.0)
    def pool(x):
        h, wid, c = x.shape; ho, wo = (h + 1) // 2, (wid + 1) // 2; ph, pw = ho * 2 - h, wo * 2 - wid
        xp = np.pad(x, ((0, ph), (0, pw), (0, 0)))
        mp = np.pad(np.ones((h, wid, 1), dtype=np.float32), ((0, ph), (0, pw), (0, 0)))
        return xp.reshape(ho, 2, wo, 2, c).sum((1, 3)) / np.maximum(mp.reshape(ho, 2, wo, 2, 1).sum((1, 3)), 1.0)
    def up(x, oh, ow):
        ih, iw, _ = x.shape
        fy = np.arange(oh, dtype=np.float32) * (ih / oh); fx = np.arange(ow, dtype=np.float32) * (iw / ow)
        y0 = np.floor(fy).astype(np.int32); x0 = np.floor(fx).astype(np.int32)
        y1 = np.minimum(y0 + 1, ih - 1); x1 = np.minimum(x0 + 1, iw - 1)
        wy = (fy - y0)[:, None, None]; wx = (fx - x0)[None, :, None]
        return (x[y0][:, x0] * (1 - wx) + x[y0][:, x1] * wx) * (1 - wy) + \
               (x[y1][:, x0] * (1 - wx) + x[y1][:, x1] * wx) * wy
    H1, W1 = (H + 1) // 2, (W + 1) // 2; H2, W2 = (H1 + 1) // 2, (W1 + 1) // 2
    s0 = conv(dw(conv(inp_nhwc, 24, 3)), 24, 1)
    p1 = pool(inp_nhwc); s1 = conv(dw(conv(p1, 32, 3)), 32, 3)
    p2 = pool(p1); s2 = conv(dw(conv(p2, 48, 3)), 48, 3)
    p3 = pool(p2); s3 = conv(conv(conv(p3, 64, 3), 64, 3), 32, 3)
    d2 = conv(np.concatenate([s2, up(s3, H2, W2)], axis=2), 32, 3)
    d1 = conv(np.concatenate([s1, up(d2, H1, W1)], axis=2), 24, 3)
    d0 = dw(conv(np.concatenate([s0, up(d1, H, W)], axis=2), 24, 3))
    out_np = conv(d0, 8, 1, relu=False).astype(np.float16).astype(np.float32)
    assert off == TOTAL_V2_FP16
    return float(np.max(np.abs(out_pt - out_np)))


def save_npuflow_v2(path: Path, flat_fp16: np.ndarray) -> None:
    payload = flat_fp16.tobytes()
    crc = zlib.crc32(payload) & 0xFFFFFFFF
    hdr = struct.pack("<IIIIIIff", NPU_FLOW_MAGIC, NPU_FLOW_VERSION, NPU_JOINT_ARCH_V2,
                      TOTAL_V2_FP16, crc, 5, 1.0, 0.35)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(hdr + payload)


@torch.no_grad()
def evaluate_model(model, pool_u8, va_idx, gt_vmid, warped_i0, mid_wp, gt_vres,
                   canary_inp, canary_full, quant: bool = False):
    model.eval()
    mse_s, bmse_s, rm_s, epe_raw_s, epe_res_s, nv = 0.0, 0.0, 0.0, 0.0, 0.0, 0
    for st_i in range(0, len(va_idx), 11):
        ids = va_idx[st_i:st_i + 11]
        vi0 = pool_u8[ids, 0].float() / 255.0
        vi1 = pool_u8[ids, 1].float() / 255.0
        vi2 = pool_u8[ids, 2].float() / 255.0
        vgt = gt_vmid[ids].float()
        vwp = warped_i0[ids].float() / 255.0
        vmw = mid_wp[ids].float() / 255.0
        vrg = gt_vres[ids].float()
        vo = model(pack_rgbl(vi0, vi2), quant=quant) if quant else model(pack_rgbl(vi0, vi2))
        vr = model(pack_rgbl(vwp, vi2), quant=quant) if quant else model(pack_rgbl(vwp, vi2))
        vw0 = warp_image(vi0, -0.5 * vo[:, 0], -0.5 * vo[:, 1])
        vw2 = warp_image(vi2, +0.5 * vo[:, 0], +0.5 * vo[:, 1])
        va = torch.sigmoid(vo[:, 2:3] * 3.0)
        vpred = (1.0 - va) * vw0 + va * vw2
        rw0 = warp_image(vwp, -0.5 * vr[:, 0], -0.5 * vr[:, 1])
        rw2 = warp_image(vi2, +0.5 * vr[:, 0], +0.5 * vr[:, 1])
        ra = torch.sigmoid(vr[:, 2:3] * 3.0)
        rpred = (1.0 - ra) * rw0 + ra * rw2
        k_n = len(ids)
        mse_s += F.mse_loss(vpred[:, :, 16:-16, 16:-16], vi1[:, :, 16:-16, 16:-16]).item() * k_n
        bmse_s += F.mse_loss(0.5 * (vi0 + vi2)[:, :, 16:-16, 16:-16], vi1[:, :, 16:-16, 16:-16]).item() * k_n
        rm_s += F.mse_loss(rpred[:, :, 16:-16, 16:-16], vmw[:, :, 16:-16, 16:-16]).item() * k_n
        epe_raw_s += torch.sqrt((vo[:, 0:1, 16:-16, 16:-16] - vgt[:, 0:1, 16:-16, 16:-16]) ** 2 +
                                (vo[:, 1:2, 16:-16, 16:-16] - vgt[:, 1:2, 16:-16, 16:-16]) ** 2).mean().item() * k_n
        epe_res_s += torch.sqrt((vr[:, 0:1, 16:-16, 16:-16] - vrg[:, 0:1, 16:-16, 16:-16]) ** 2 +
                                (vr[:, 1:2, 16:-16, 16:-16] - vrg[:, 1:2, 16:-16, 16:-16]) ** 2).mean().item() * k_n
        nv += k_n
    psnr = -10.0 * math.log10(max(mse_s / nv, 1e-8))
    bpsnr = -10.0 * math.log10(max(bmse_s / nv, 1e-8))
    rpsnr = -10.0 * math.log10(max(rm_s / nv, 1e-8))
    epe_raw = epe_raw_s / nv
    epe_res = epe_res_s / nv
    st_in = pack_rgbl(vi2[:2], vi2[:2])
    v_st = (model(st_in, quant=quant) if quant else model(st_in))[:, 0:2].abs().mean().item()
    vc = (model(canary_inp, quant=quant) if quant else model(canary_inp))[0, :, canary_inp.shape[2] // 2, canary_inp.shape[3] // 2]
    vcf = (model(canary_full, quant=quant) if quant else model(canary_full))[0, :, canary_full.shape[2] // 2, canary_full.shape[3] // 2]
    can_ok = (float(vc[0]) > 0.35 and abs(float(vc[1])) < 0.20 and float(vc[7]) > 0.20 and
              float(vcf[0]) > 0.35 and abs(float(vcf[1])) < 0.20 and float(vcf[7]) > 0.20)
    return {
        "psnr": psnr, "rpsnr": rpsnr, "bpsnr": bpsnr,
        "epe_raw": epe_raw, "epe_res": epe_res, "static": v_st,
        "can_s": (float(vc[0]), float(vc[1]), float(vc[7])),
        "can_f": (float(vcf[0]), float(vcf[1]), float(vcf[7])),
        "can_ok": can_ok,
    }


def sample_real_batch(pool_u8, gt_vmid, gt_occ, warped_i0, mid_wp, gt_vres, gt_occ_wp,
                      tr_idx, br: int, bw: int, Hc: int, Wc: int):
    _, _, _, H, W = pool_u8.shape
    dev = pool_u8.device
    # Raw real triplets
    sel_r = tr_idx[torch.randint(0, len(tr_idx), (br,), device=dev)]
    ry_r = torch.randint(0, H - Hc + 1, (br,), device=dev) if H > Hc else torch.zeros(br, dtype=torch.long, device=dev)
    rx_r = torch.randint(0, W - Wc + 1, (br,), device=dev) if W > Wc else torch.zeros(br, dtype=torch.long, device=dev)
    i0_r, i1_r, i2_r, v_r, o_r = [], [], [], [], []
    for b in range(br):
        ii, y0, x0 = int(sel_r[b]), int(ry_r[b]), int(rx_r[b])
        a0 = pool_u8[ii, 0, :, y0:y0 + Hc, x0:x0 + Wc].float() / 255.0
        a1 = pool_u8[ii, 1, :, y0:y0 + Hc, x0:x0 + Wc].float() / 255.0
        a2 = pool_u8[ii, 2, :, y0:y0 + Hc, x0:x0 + Wc].float() / 255.0
        vf = gt_vmid[ii, :, y0:y0 + Hc, x0:x0 + Wc].float()
        of = gt_occ[ii, :, y0:y0 + Hc, x0:x0 + Wc].float()
        if torch.rand(1).item() < 0.5:
            a0, a1, a2 = a0.flip(2), a1.flip(2), a2.flip(2)
            vf = vf.flip(2); vf[0] = -vf[0]; of = of.flip(2)
        if torch.rand(1).item() < 0.5:
            a0, a2 = a2, a0; vf = -vf; of = -of
        i0_r.append(a0); i1_r.append(a1); i2_r.append(a2); v_r.append(vf); o_r.append(of)
    # Camera-warped residual real triplets
    sel_w = tr_idx[torch.randint(0, len(tr_idx), (bw,), device=dev)]
    ry_w = torch.randint(0, H - Hc + 1, (bw,), device=dev) if H > Hc else torch.zeros(bw, dtype=torch.long, device=dev)
    rx_w = torch.randint(0, W - Wc + 1, (bw,), device=dev) if W > Wc else torch.zeros(bw, dtype=torch.long, device=dev)
    wp_w, mw_w, i2_w, vr_w, o_w = [], [], [], [], []
    for b in range(bw):
        ii, y0, x0 = int(sel_w[b]), int(ry_w[b]), int(rx_w[b])
        a0 = warped_i0[ii, :, y0:y0 + Hc, x0:x0 + Wc].float() / 255.0
        a1 = mid_wp[ii, :, y0:y0 + Hc, x0:x0 + Wc].float() / 255.0
        a2 = pool_u8[ii, 2, :, y0:y0 + Hc, x0:x0 + Wc].float() / 255.0
        vf = gt_vres[ii, :, y0:y0 + Hc, x0:x0 + Wc].float()
        of = gt_occ_wp[ii, :, y0:y0 + Hc, x0:x0 + Wc].float()
        if torch.rand(1).item() < 0.5:
            a0, a1, a2 = a0.flip(2), a1.flip(2), a2.flip(2)
            vf = vf.flip(2); vf[0] = -vf[0]; of = of.flip(2)
        if torch.rand(1).item() < 0.5:
            a0, a2 = a2, a0; vf = -vf; of = -of
        wp_w.append(a0); mw_w.append(a1); i2_w.append(a2); vr_w.append(vf); o_w.append(of)
    return (torch.stack(i0_r), torch.stack(i1_r), torch.stack(i2_r), torch.stack(v_r), torch.stack(o_r),
            torch.stack(wp_w), torch.stack(mw_w), torch.stack(i2_w), torch.stack(vr_w), torch.stack(o_w))


def compute_step_loss(model, i0_s, im_s, i2_s, vf_s, oc_s,
                      i0_r, i1_r, i2_r, v_r, o_r,
                      wp_w, mw_w, i2_w, vr_w, o_w,
                      canary_inp, use_aux: bool, use_quant: bool) -> torch.Tensor:
    sl = slice(12, -12)
    bs, br, bw = i0_s.shape[0], i0_r.shape[0], wp_w.shape[0]
    nst = min(4, br)

    # Single fused forward pass across [FlyingTOTK, RealRaw, RealCamWarped, Static, Cut] -> faster + rock-solid BN!
    x_all = torch.cat([
        pack_rgbl(i0_s, i2_s),
        pack_rgbl(i0_r, i2_r),
        pack_rgbl(wp_w, i2_w),
        pack_rgbl(i2_r[:nst], i2_r[:nst]),
        pack_rgbl(i0_r[:nst], torch.roll(i2_r[:nst], 1, 0)),
    ], dim=0)
    if use_aux:
        o_all, (a3, a2, a1) = model(x_all, return_aux=True)
        out_s, out_r, out_w, ost, ocut = torch.split(o_all, [bs, br, bw, nst, nst], dim=0)
        a3s, a3r, a3w, _, _ = torch.split(a3, [bs, br, bw, nst, nst], dim=0)
        a2s, a2r, a2w, _, _ = torch.split(a2, [bs, br, bw, nst, nst], dim=0)
        a1s, a1r, a1w, _, _ = torch.split(a1, [bs, br, bw, nst, nst], dim=0)
        l_aux = (aux_flow_loss((a3s, a2s, a1s), vf_s) +
                 0.8 * aux_flow_loss((a3r, a2r, a1r), v_r) +
                 0.8 * aux_flow_loss((a3w, a2w, a1w), vr_w))
    else:
        o_all = model(x_all, quant=use_quant)
        out_s, out_r, out_w, ost, ocut = torch.split(o_all, [bs, br, bw, nst, nst], dim=0)
        l_aux = o_all.new_tensor(0.0)

    # 1. Infinite GPU-vectorized FlyingTOTK
    l_syn_flow = F.smooth_l1_loss(out_s[:, 0:2, sl, sl], vf_s[:, :, sl, sl], beta=0.75)
    l_syn_occ = F.smooth_l1_loss(torch.tanh(out_s[:, 2:3, sl, sl] * 1.5), oc_s[:, :, sl, sl])
    w0_s = warp_image(i0_s, -0.5 * out_s[:, 0], -0.5 * out_s[:, 1])
    w2_s = warp_image(i2_s, +0.5 * out_s[:, 0], +0.5 * out_s[:, 1])
    al_s = torch.sigmoid(out_s[:, 2:3] * 3.0)
    pred_s = (1.0 - al_s) * w0_s + al_s * w2_s
    l_warp_s = (charbonnier(pred_s[:, :, sl, sl], im_s[:, :, sl, sl], 1e-3).mean() +
                0.35 * laplacian_pyramid_loss(pred_s[:, :, sl, sl], im_s[:, :, sl, sl], 3))

    # 2. Real TOTK raw pairs (RAFT-Large dense flow + occlusion + real middle frame I1 + Edge-SR)
    l_raft_flow = F.smooth_l1_loss(out_r[:, 0:2, sl, sl], v_r[:, :, sl, sl], beta=0.75)
    fgx_p, fgy_p = sobel_grads(out_r[:, 0:2, sl, sl])
    fgx_g, fgy_g = sobel_grads(v_r[:, :, sl, sl])
    l_raft_fgrad = F.smooth_l1_loss(fgx_p, fgx_g, beta=0.5) + F.smooth_l1_loss(fgy_p, fgy_g, beta=0.5)
    l_raft_occ = F.smooth_l1_loss(torch.tanh(out_r[:, 2:3, sl, sl] * 1.5), o_r[:, :, sl, sl])
    w0_r = warp_image(i0_r, -0.5 * out_r[:, 0], -0.5 * out_r[:, 1])
    w2_r = warp_image(i2_r, +0.5 * out_r[:, 0], +0.5 * out_r[:, 1])
    al_r = torch.sigmoid(out_r[:, 2:3] * 3.0)
    pred_r = (1.0 - al_r) * w0_r + al_r * w2_r
    l_warp_r = (charbonnier(pred_r[:, :, sl, sl], i1_r[:, :, sl, sl], 1e-3).mean() +
                0.45 * laplacian_pyramid_loss(pred_r[:, :, sl, sl], i1_r[:, :, sl, sl], 3))
    rtx, rty, rsr, red = structure_tensor_targets(i2_r)
    l_edge_r = (F.smooth_l1_loss(out_r[:, 4:5], rtx) + F.smooth_l1_loss(out_r[:, 5:6], rty) +
                1.5 * F.smooth_l1_loss(out_r[:, 6:7], rsr) + 1.5 * F.smooth_l1_loss(out_r[:, 7:8], red))
    it_r = torch.abs(rgb_to_luma(i2_r) - rgb_to_luma(i0_r))
    l_cut_n = F.smooth_l1_loss(out_r[:, 3:4, sl, sl], (it_r[:, :, sl, sl] * 1.5).clamp(0.0, 1.0))

    # 3. Engine-MV Camera-Warped Real TOTK residual pairs (exact primary Find X8 operating mode!)
    l_res_flow = F.smooth_l1_loss(out_w[:, 0:2, sl, sl], vr_w[:, :, sl, sl], beta=0.75)
    l_res_occ = F.smooth_l1_loss(torch.tanh(out_w[:, 2:3, sl, sl] * 1.5), o_w[:, :, sl, sl])
    ww0 = warp_image(wp_w, -0.5 * out_w[:, 0], -0.5 * out_w[:, 1])
    ww2 = warp_image(i2_w, +0.5 * out_w[:, 0], +0.5 * out_w[:, 1])
    al_w = torch.sigmoid(out_w[:, 2:3] * 3.0)
    pred_w = (1.0 - al_w) * ww0 + al_w * ww2
    l_warp_w = (charbonnier(pred_w[:, :, sl, sl], mw_w[:, :, sl, sl], 1e-3).mean() +
                0.45 * laplacian_pyramid_loss(pred_w[:, :, sl, sl], mw_w[:, :, sl, sl], 3))
    wtx, wty, wsr, wed = structure_tensor_targets(i2_w)
    l_edge_w = (F.smooth_l1_loss(out_w[:, 4:5], wtx) + F.smooth_l1_loss(out_w[:, 5:6], wty) +
                1.5 * F.smooth_l1_loss(out_w[:, 6:7], wsr) + 1.5 * F.smooth_l1_loss(out_w[:, 7:8], wed))

    # 4. Static zero-flow + hard scene-cut + exact +1.0 px canary (using frozen BN stats in Phase 1!)
    l_static = ost[:, 0:4].abs().mean()
    l_cut_h = F.relu(2.2 - ocut[:, 3:4]).mean()
    if use_aux:
        model.eval()
        ocan = model(canary_inp, return_aux=False)
        model.train()
    else:
        ocan = model(canary_inp, quant=use_quant)
    cm = ocan[0, :, canary_inp.shape[2] // 2, canary_inp.shape[3] // 2]
    l_canary = F.smooth_l1_loss(cm[0], cm.new_tensor(1.0), beta=0.2) + cm[1].abs() + F.relu(0.75 - cm[7])

    return (
        2.00 * l_syn_flow  + 1.00 * l_syn_occ  + 3.50 * l_warp_s +
        1.80 * l_raft_flow + 0.50 * l_raft_fgrad + 1.00 * l_raft_occ + 5.00 * l_warp_r +
        2.00 * l_res_flow  + 1.00 * l_res_occ  + 5.00 * l_warp_w +
        1.00 * l_aux + 1.40 * (l_edge_r + l_edge_w) +
        0.55 * l_static + 0.30 * l_cut_n + 0.45 * l_cut_h + 0.60 * l_canary
    )


def train(args: argparse.Namespace) -> int:
    torch.manual_seed(101)
    np.random.seed(101)
    dev = torch.device("cuda" if torch.cuda.is_available() else "cpu")
    torch.backends.cudnn.benchmark = True
    print(f"[raft-distill-v2] GPU={torch.cuda.get_device_name(0)} VRAM={torch.cuda.get_device_properties(0).total_memory/1e9:.1f}GB", flush=True)

    pool_u8 = load_zip_triplets(args.dataset, dev)
    N, _, _, H, W = pool_u8.shape
    cache_p = args.dataset.parent / "raft_cache.pt"
    gt_vmid, gt_occ, warped_i0, mid_wp, gt_vres, gt_occ_wp = run_raft_teacher(pool_u8, dev, cache_p)

    val_mask = torch.zeros(N, dtype=torch.bool, device=dev)
    val_mask[::8] = True
    tr_idx = torch.where(~val_mask)[0]
    va_idx = torch.where(val_mask)[0]
    print(f"[raft-distill-v2] stratified split: train={len(tr_idx)}, val={len(va_idx)} (all zones)", flush=True)

    cH, cW = 48, 64
    c0 = torch.full((1, 3, cH, cW), 0.15, device=dev); c0[:, :, :, cW // 2:] = 0.85
    c1 = torch.full((1, 3, cH, cW), 0.15, device=dev); c1[:, :, :, cW // 2 + 1:] = 0.85
    canary_inp = pack_rgbl(c0, c1)
    f0 = torch.full((1, 3, H, W), 0.15, device=dev); f0[:, :, :, W // 2:] = 0.85
    f1 = torch.full((1, 3, H, W), 0.15, device=dev); f1[:, :, :, W // 2 + 1:] = 0.85
    canary_full = pack_rgbl(f0, f1)

    # ==================== PHASE 1: Foldable-BN + Multi-Scale Aux ====================
    p1_steps = args.phase1_steps
    print(f"\n[Phase 1] Foldable-BN + Aux Multi-Scale + FlyingTOTK + RAFT ({p1_steps} steps, lr={args.lr})", flush=True)
    m_tr = NpuJointNetV2Train().to(dev)
    opt1 = torch.optim.AdamW(m_tr.parameters(), lr=args.lr, weight_decay=1e-4)
    sched1 = torch.optim.lr_scheduler.CosineAnnealingLR(opt1, T_max=p1_steps, eta_min=args.lr * 0.05)

    t0 = time.time()
    best_p1_score = -1e9
    best_p1_state = None
    for step in range(1, p1_steps + 1):
        m_tr.train()
        i0_s, im_s, i2_s, vf_s, oc_s = gen_flying_totk(pool_u8, tr_idx, 20, 192, 288)
        real = sample_real_batch(pool_u8, gt_vmid, gt_occ, warped_i0, mid_wp, gt_vres, gt_occ_wp,
                                 tr_idx, 10, 10, 192, 288)
        opt1.zero_grad(set_to_none=True)
        with torch.amp.autocast("cuda", dtype=torch.bfloat16):
            loss = compute_step_loss(m_tr, i0_s, im_s, i2_s, vf_s, oc_s, *real, canary_inp,
                                     use_aux=True, use_quant=False)
        loss.backward()
        torch.nn.utils.clip_grad_norm_(m_tr.parameters(), 2.5)
        opt1.step()
        sched1.step()

        if step % args.log_every == 0 or step == p1_steps:
            st = evaluate_model(m_tr, pool_u8, va_idx, gt_vmid, warped_i0, mid_wp, gt_vres,
                                canary_inp, canary_full, quant=False)
            sc = 0.45 * st["psnr"] + 0.55 * st["rpsnr"] - 0.8 * st["epe_res"] - 0.5 * st["epe_raw"] - (5.0 if st["static"] > 0.08 else 0.0)
            if sc > best_p1_score and st["can_ok"]:
                best_p1_score = sc
                best_p1_state = {k: v.detach().cpu().clone() for k, v in m_tr.state_dict().items()}
            print(
                f"[P1] step {step:4d}/{p1_steps} ({time.time()-t0:5.1f}s) | loss={loss.item():.2f} | "
                f"raw={st['psnr']:.2f}dB res={st['rpsnr']:.2f}dB (blend={st['bpsnr']:.2f}, "
                f"{st['psnr']-st['bpsnr']:+.2f}/{st['rpsnr']-st['bpsnr']:+.2f}dB) | "
                f"EPE raw={st['epe_raw']:.2f}px res={st['epe_res']:.2f}px | st={st['static']:.4f} | "
                f"can=({st['can_s'][0]:+.2f}/{st['can_f'][0]:+.2f},e={st['can_f'][2]:.2f})",
                flush=True,
            )

    if best_p1_state is not None:
        m_tr.load_state_dict(best_p1_state)

    # Fold ALL BatchNorm layers mathematically into exact 26-op NpuJointNetV2!
    dep = m_tr.fold_to_deploy()
    st_pre = evaluate_model(dep, pool_u8, va_idx, gt_vmid, warped_i0, mid_wp, gt_vres,
                            canary_inp, canary_full, quant=True)
    w_max = max(float(p.abs().max()) for p in dep.parameters())
    print(
        f"\n[BN-FOLD -> EXACT 26-OP FP16] max|w|={w_max:.3f} | "
        f"raw={st_pre['psnr']:.2f}dB res={st_pre['rpsnr']:.2f}dB | "
        f"EPE raw={st_pre['epe_raw']:.2f}px res={st_pre['epe_res']:.2f}px | "
        f"st={st_pre['static']:.4f} can_ok={st_pre['can_ok']}",
        flush=True,
    )

    # ==================== PHASE 2: Full 270x480 FP16 QAT Fine-Tuning ====================
    p2_steps = args.phase2_steps
    print(f"[Phase 2] Full 270x480 FP16 QAT Fine-Tuning ({p2_steps} steps, lr={args.lr2})", flush=True)
    opt2 = torch.optim.AdamW(dep.parameters(), lr=args.lr2, weight_decay=5e-5)
    sched2 = torch.optim.lr_scheduler.CosineAnnealingLR(opt2, T_max=p2_steps, eta_min=args.lr2 * 0.05)

    best_p2_score = 0.45 * st_pre["psnr"] + 0.55 * st_pre["rpsnr"] - 0.8 * st_pre["epe_res"] - 0.5 * st_pre["epe_raw"]
    best_p2_stats = st_pre
    best_p2_state = {k: v.detach().cpu().clone() for k, v in dep.state_dict().items()}
    t2 = time.time()
    for step in range(1, p2_steps + 1):
        dep.train()
        i0_s, im_s, i2_s, vf_s, oc_s = gen_flying_totk(pool_u8, tr_idx, 10, H, W)
        real = sample_real_batch(pool_u8, gt_vmid, gt_occ, warped_i0, mid_wp, gt_vres, gt_occ_wp,
                                 tr_idx, 8, 8, H, W)
        opt2.zero_grad(set_to_none=True)
        with torch.amp.autocast("cuda", dtype=torch.bfloat16):
            loss = compute_step_loss(dep, i0_s, im_s, i2_s, vf_s, oc_s, *real, canary_inp,
                                     use_aux=False, use_quant=True)
        loss.backward()
        torch.nn.utils.clip_grad_norm_(dep.parameters(), 1.5)
        opt2.step()
        sched2.step()

        if step % max(args.log_every // 2, 100) == 0 or step == p2_steps:
            st = evaluate_model(dep, pool_u8, va_idx, gt_vmid, warped_i0, mid_wp, gt_vres,
                                canary_inp, canary_full, quant=True)
            sc = 0.45 * st["psnr"] + 0.55 * st["rpsnr"] - 0.8 * st["epe_res"] - 0.5 * st["epe_raw"] - (5.0 if st["static"] > 0.08 else 0.0)
            if sc > best_p2_score and st["can_ok"]:
                best_p2_score = sc
                best_p2_stats = st
                best_p2_state = {k: v.detach().cpu().clone() for k, v in dep.state_dict().items()}
            print(
                f"[P2-QAT] step {step:4d}/{p2_steps} ({time.time()-t2:5.1f}s) | loss={loss.item():.2f} | "
                f"raw={st['psnr']:.2f}dB res={st['rpsnr']:.2f}dB (blend={st['bpsnr']:.2f}, "
                f"{st['psnr']-st['bpsnr']:+.2f}/{st['rpsnr']-st['bpsnr']:+.2f}dB) | "
                f"EPE raw={st['epe_raw']:.2f}px res={st['epe_res']:.2f}px | st={st['static']:.4f} | "
                f"can=({st['can_s'][0]:+.2f}/{st['can_f'][0]:+.2f},e={st['can_f'][2]:.2f})",
                flush=True,
            )

    dep.load_state_dict(best_p2_state)
    flat_fp16 = dep.export_flat_fp16()
    parity = verify_numpy_nhwc_parity(dep, flat_fp16)
    print(f"[raft-distill-v2] DONE! NumPy NHWC FP16 parity max_diff={parity:.6f} | best={best_p2_stats}", flush=True)
    assert parity < 5e-2, f"Parity failed: {parity}"
    save_npuflow_v2(args.out_bin, flat_fp16)
    print(f"[raft-distill-v2] saved {args.out_bin} ({args.out_bin.stat().st_size} B)", flush=True)
    return 0


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--dataset", type=Path, required=True)
    ap.add_argument("--out-bin", type=Path, default=Path("/content/totk_npu_v2/npu_joint_v2_fp16.bin"))
    ap.add_argument("--phase1-steps", type=int, default=3000)
    ap.add_argument("--phase2-steps", type=int, default=1000)
    ap.add_argument("--lr", type=float, default=2.0e-3)
    ap.add_argument("--lr2", type=float, default=2.5e-4)
    ap.add_argument("--log-every", type=int, default=250)
    args = ap.parse_args()
    return train(args)


if __name__ == "__main__":
    raise SystemExit(main())
