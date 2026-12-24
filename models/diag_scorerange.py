#!/usr/bin/env python3
"""Decisive measurement for the full-int attention damage.

The scores tensor is quantised per-tensor; its calibration floor is MASK_VALUE
(-1000) at masked positions, so its scale is ~(max_real - (-1000))/254.  The
softmax only cares about WITHIN-ROW differences of the real (unmasked) scores.
If those differences are small compared to the scores-tensor scale, every real
score collapses to ~1 int8 level -> uniform attention -> word salad.

Measure, for real-text calib blocks AND random-id input:
  * the within-row real-score spread (max-min over allowed positions), per layer
  * the resulting number of int8 levels the spread would span
and dump the actual scores-tensor quant scale from the converted graph.
"""
import os, sys
os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "3")
import numpy as np
import torch

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import create_tinystories_tflite as c

T = 256


def within_row_spread(w, ids):
    """Per-layer distribution of the within-row real-score spread (allowed
    positions only).  Returns (min, median, max) over all rows/layers/heads."""
    x = c._t(w["wte"])[ids] + c._t(w["wpe"])[:ids.shape[1]]
    Tn = ids.shape[1]
    spreads = []
    for i in range(c.LAYERS):
        h = c._ln(x, c._t(w[f"ln1_w{i}"]), c._t(w[f"ln1_b{i}"]))
        q = (h @ c._t(w[f"q_w{i}"]).T).view(1, -1, c.HEADS, c.HEAD_DIM).transpose(1, 2)
        k = (h @ c._t(w[f"k_w{i}"]).T).view(1, -1, c.HEADS, c.HEAD_DIM).transpose(1, 2)
        scores = q @ k.transpose(-1, -2)                    # [1,16,T,T]
        mask = c._t(w[f"mask{i}"])[:Tn, :Tn]
        # within-row spread over allowed (True) positions, vectorised:
        # max over allowed = row max with disallowed -> -inf; min likewise -> +inf
        smax = scores.masked_fill(~mask, float("-inf")).amax(-1)   # [1,16,T]
        smin = scores.masked_fill(~mask, float("inf")).amin(-1)    # [1,16,T]
        spreads.extend((smax - smin).flatten().tolist())
        # advance the residual with the real attention+mlp to reach later layers
        v = (h @ c._t(w[f"v_w{i}"]).T).view(1, -1, c.HEADS, c.HEAD_DIM).transpose(1, 2)
        scores_m = torch.where(mask, scores, c.MASK_VALUE)
        p = scores_m.softmax(-1)
        ctx = (p @ v).transpose(1, 2).reshape(1, -1, c.HIDDEN)
        x = x + ctx @ c._t(w[f"ow{i}"]).T + c._t(w[f"ob{i}"])
        h2 = c._ln(x, c._t(w[f"ln2_w{i}"]), c._t(w[f"ln2_b{i}"]))
        x = x + (c._gelu_new(h2 @ c._t(w[f"fc_w{i}"]).T + c._t(w[f"fc_b{i}"]))
                  @ c._t(w[f"pw_w{i}"]).T + c._t(w[f"pb{i}"]))
    s = np.array(spreads)
    return s


def report(tag, s, mask_scale):
    print(f"{tag:18s} within-row real-score spread: "
          f"min {s.min():8.2f}  median {np.median(s):8.2f}  max {s.max():8.2f}")
    print(f"{'':18s}   -> int8 levels spanned (scale {mask_scale:.3f}): "
          f"median {np.median(s)/mask_scale:6.1f}  max {s.max()/mask_scale:6.1f}")


def main():
    w = c.load_weights()

    # 1. real-text calibration input
    blocks = c.calibration_blocks(20, T)
    s_real = np.concatenate([within_row_spread(w, torch.from_numpy(b.astype(np.int64)))
                             for b in blocks])
    # 2. random-id input
    rng = np.random.default_rng(11)
    ids = rng.integers(0, c.VOCAB, size=(1, T)).astype(np.int32)
    s_rand = within_row_spread(w, torch.from_numpy(ids.astype(np.int64)))

    # scores-tensor calibration range = [MASK_VALUE, max_real_score].  Estimate
    # the scale from the observed max real score.
    max_real = max(float(s_real.max()), float(s_rand.max()))
    # the tensor max is max_real; floor is MASK_VALUE
    scores_scale = (max_real - c.MASK_VALUE) / 254.0
    print(f"\nMASK_VALUE={c.MASK_VALUE}  max real score={max_real:.2f}  "
          f"=> scores-tensor scale ~ {scores_scale:.3f}\n")
    report("real-text calib", s_real, scores_scale)
    report("random-id", s_rand, scores_scale)

    # 3. what the converted graph actually uses for the scores tensor
    path = os.path.join(HERE, "tinystories_1m_stages.tflite")
    if os.path.exists(path):
        import ai_edge_litert.interpreter as interpreter
        interp = interpreter.Interpreter(model_content=open(path, "rb").read())
        interp.allocate_tensors()
        best = []
        for t in interp.get_tensor_details():
            q = t.get("quantization")
            if q and len(q) == 2 and q[0] and q[0] > 0.5:
                best.append((q[0], tuple(int(x) for x in t["shape"]), t["name"]))
        best.sort(key=lambda x: -x[0])
        print("\nlargest quant scales in the converted graph (scale > 0.5):")
        for sc, shp, nm in best[:15]:
            print(f"   scale {sc:9.3f}  shape {shp}  {nm}")


if __name__ == "__main__":
    main()