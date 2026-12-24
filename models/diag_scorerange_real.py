#!/usr/bin/env python3
"""Measure the REAL attention-score range the model actually produces, so we can
choose the MASK_VALUE that minimises the scores-tensor quantisation step while
staying causal.  Reports, over real-text calib blocks: the global min/max of the
real (unmasked) scores, the per-row within-row spread distribution, and the
lowest per-row max (the causal floor for MASK)."""
import os, sys
os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "3")
import numpy as np
import torch

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import create_tinystories_tflite as c

T = 256


def main():
    w = c.load_weights()
    blocks = c.calibration_blocks(20, T)
    glob_min, glob_max = 1e30, -1e30
    rowmax_min = 1e30           # lowest per-row max over all rows (causal floor)
    spreads = []
    for b in blocks:
        ids = torch.from_numpy(b.astype(np.int64))
        x = c._t(w["wte"])[ids] + c._t(w["wpe"])[:T]
        for i in range(c.LAYERS):
            h = c._ln(x, c._t(w[f"ln1_w{i}"]), c._t(w[f"ln1_b{i}"]))
            q = (h @ c._t(w[f"q_w{i}"]).T).view(1, -1, c.HEADS, c.HEAD_DIM).transpose(1, 2)
            k = (h @ c._t(w[f"k_w{i}"]).T).view(1, -1, c.HEADS, c.HEAD_DIM).transpose(1, 2)
            scores = q @ k.transpose(-1, -2)                 # [1,16,T,T]
            mask = c._t(w[f"mask{i}"])[:T, :T]
            smax = scores.masked_fill(~mask, float("-inf")).amax(-1)   # [1,16,T]
            smin = scores.masked_fill(~mask, float("inf")).amin(-1)
            glob_max = max(glob_max, float(smax.max()))
            glob_min = min(glob_min, float(smin.min()))
            rowmax_min = min(rowmax_min, float(smax[smax != float("-inf")].min()))
            spreads.extend((smax - smin)[smax != float("-inf")].flatten().tolist())
            v = (h @ c._t(w[f"v_w{i}"]).T).view(1, -1, c.HEADS, c.HEAD_DIM).transpose(1, 2)
            p = torch.where(mask, scores, c.MASK_VALUE).softmax(-1)
            ctx = (p @ v).transpose(1, 2).reshape(1, -1, c.HIDDEN)
            x = x + ctx @ c._t(w[f"ow{i}"]).T + c._t(w[f"ob{i}"])
            h2 = c._ln(x, c._t(w[f"ln2_w{i}"]), c._t(w[f"ln2_b{i}"]))
            x = x + (c._gelu_new(h2 @ c._t(w[f"fc_w{i}"]).T + c._t(w[f"fc_b{i}"]))
                      @ c._t(w[f"pw_w{i}"]).T + c._t(w[f"pb{i}"]))
    s = np.array(spreads)
    print(f"real (unmasked) scores over {len(blocks)} calib blocks x {c.LAYERS} layers:")
    print(f"  global score min {glob_min:.2f}  max {glob_max:.2f}")
    print(f"  lowest per-row MAX (causal floor for MASK) = {rowmax_min:.2f}")
    print(f"  within-row spread: min {s.min():.3f} p1 {np.percentile(s,1):.3f} "
          f"median {np.median(s):.3f} p99 {np.percentile(s,99):.3f} max {s.max():.3f}")
    print(f"\n  MASK must be < {rowmax_min:.1f} - ~9 (negligible) => floor ~{rowmax_min-9:.0f}")
    for mv in (-1000, -300, -200, -170, -165):
        rng = glob_max - mv
        print(f"  MASK={mv:6d}: scores range {rng:8.1f} -> step {rng/254:.4f} "
              f"(median spread {np.median(s):.2f} = {np.median(s)/(rng/254):.1f} levels)")


if __name__ == "__main__":
    main()