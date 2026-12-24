#!/usr/bin/env python3
"""Measure the per-row max of the pre-mask attention scores for the exact
cross-check input (random token ids), to find the lowest row-max the mask
value must stay below."""
import os, sys
os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "3")
import numpy as np
import torch

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import create_tinystories_tflite as c

T = 64

def row_max_stats(ids):
    w = c.load_weights()
    x = c._t(w["wte"])[ids] + c._t(w["wpe"])[:ids.shape[1]]
    T = ids.shape[1]
    worst = 1e30
    worst_where = None
    for i in range(c.LAYERS):
        h = c._ln(x, c._t(w[f"ln1_w{i}"]), c._t(w[f"ln1_b{i}"]))
        q = (h @ c._t(w[f"q_w{i}"]).T).view(1, T, c.HEADS, c.HEAD_DIM).transpose(1, 2)
        k = (h @ c._t(w[f"k_w{i}"]).T).view(1, T, c.HEADS, c.HEAD_DIM).transpose(1, 2)
        scores = q @ k.transpose(-1, -2)               # [1,16,T,T]
        mask = c._t(w[f"mask{i}"])[:T, :T]
        # per-row max of the REAL (unmasked) scores
        sm = scores.masked_fill(~mask[None, None], float(np.finfo(np.float32).min))
        rmax = sm.max(-1).values                      # [1,16,T]
        m = rmax.min().item()
        if m < worst:
            worst = m
            worst_where = (i, rmax.min().item())
        x = x + 0  # keep x unchanged: we only probe layer-0 inputs here
        # NOTE: layers 1..7 see the true activations; recompute x properly below
    return worst

def true_forward_row_maxes(w, ids):
    """Row-maxima through the REAL forward (activations evolve per layer)."""
    x = c._t(w["wte"])[ids] + c._t(w["wpe"])[:ids.shape[1]]
    T = ids.shape[1]
    worst = 1e30
    detail = []
    for i in range(c.LAYERS):
        h = c._ln(x, c._t(w[f"ln1_w{i}"]), c._t(w[f"ln1_b{i}"]))
        q = (h @ c._t(w[f"q_w{i}"]).T).view(1, T, c.HEADS, c.HEAD_DIM).transpose(1, 2)
        k = (h @ c._t(w[f"k_w{i}"]).T).view(1, T, c.HEADS, c.HEAD_DIM).transpose(1, 2)
        scores = q @ k.transpose(-1, -2)
        mask = c._t(w[f"mask{i}"])[:T, :T]
        sm = scores.masked_fill(~mask[None, None], float(np.finfo(np.float32).min))
        rmax = sm.max(-1).values
        m = rmax.min().item()
        detail.append(m)
        worst = min(worst, m)
        p = c.MASK_VALUE + 0  # noqa
        scores2 = torch.where(mask[None, None].expand_as(scores), scores,
                              torch.tensor(c.MASK_VALUE))
        x = x + ((scores2.softmax(-1) @ (h @ c._t(w[f"v_w{i}"]).T)
                  .view(1, T, c.HEADS, c.HEAD_DIM).transpose(1, 2))
                 .transpose(1, 2).reshape(1, T, c.HIDDEN)
                 @ c._t(w[f"ow{i}"]).T + c._t(w[f"ob{i}"]))
        h2 = c._ln(x, c._t(w[f"ln2_w{i}"]), c._t(w[f"ln2_b{i}"]))
        x = x + (c._gelu_new(h2 @ c._t(w[f"fc_w{i}"]).T + c._t(w[f"fc_b{i}"]))
                  @ c._t(w[f"pw_w{i}"]).T + c._t(w[f"pb{i}"]))
    x = c._ln(x, c._t(w["lnf_w"]), c._t(w["lnf_b"]))
    return worst, detail

def main():
    w = c.load_weights()
    ids = torch.from_numpy(np.random.default_rng(3).integers(
        0, c.VOCAB, size=(1, 64)).astype(np.int64))
    worst, detail = true_forward_row_maxes(w, ids)
    print("cross-check input (random ids, T=64): per-layer min row-max of real scores:")
    print("  ", ["%.1f" % d for d in detail])
    print("  worst:", worst)
    # also with real-text calibration blocks
    bl = c.calibration_blocks(20, 256)
    worst2 = 1e30
    for b in bl:
        ids2 = torch.from_numpy(b.astype(np.int64))
        w2, d2 = true_forward_row_maxes(w, ids2)
        worst2 = min(worst2, w2)
    print("real-text calib blocks (T=256): worst row-max:", worst2)

if __name__ == "__main__":
    main()