#!/usr/bin/env python3
"""Measure the pre-mask attention-score distribution over calibration data,
to pick a mask value that (a) never exceeds any row's real scores (causal row
0 has a single real score) and (b) keeps the calibration range small."""
import os, sys
os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "3")
import numpy as np
import torch

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import create_tinystories_tflite as c
import tokenizers

TOK = tokenizers.Tokenizer.from_file(c.TOKENIZER_JSON)
T = 256

def blocks(n):
    return c.calibration_blocks(n, T)

def main():
    w = c.load_weights()
    bl = blocks(20)
    gmin, gmax = 1e30, -1e30
    row0_mins = []
    for b in bl:
        ids = torch.from_numpy(b.astype(np.int64))
        x = c._t(w["wte"])[ids] + c._t(w["wpe"])[:T]
        for i in range(c.LAYERS):
            h = c._ln(x, c._t(w[f"ln1_w{i}"]), c._t(w[f"ln1_b{i}"]))
            q = (h @ c._t(w[f"q_w{i}"]).T).view(1, T, c.HEADS, c.HEAD_DIM).transpose(1, 2)
            k = (h @ c._t(w[f"k_w{i}"]).T).view(1, T, c.HEADS, c.HEAD_DIM).transpose(1, 2)
            scores = q @ k.transpose(-1, -2)          # [1,16,T,T] pre-mask
            mask = c._t(w[f"mask{i}"])[:T, :T]
            # real (unmasked) scores only
            real = scores.masked_select(mask[None, None].expand_as(scores))
            gmin = min(gmin, real.min().item())
            gmax = max(gmax, real.max().item())
            row0_mins.append(scores[0, :, 0, 0].min().item())
    print(f"real-score range over 20 calib blocks x 8 layers: [{gmin:.1f}, {gmax:.1f}]")
    print(f"min of row-0 diagonal score: {min(row0_mins):.1f}")
    # per-row-min over full rows (row i has i+1 real entries; worst row is the
    # one with the fewest: row 0).  Also check row minima of a middle block:
    print(f"(row 0 has a single real score; any row's real min >= that)")

if __name__ == "__main__":
    main()