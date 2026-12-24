#!/usr/bin/env python3
"""Residual-stream magnitude across layers: real-text calib blocks vs random
token ids, plus the embedding/weight scales.  If calibration sees a much
larger residual range than the random-id input, the per-tensor scale crushes
the small-valued input to ~0 levels."""
import os, sys
os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "3")
import numpy as np
import torch

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import create_tinystories_tflite as c
import diag_stage_errors as d

T = 256

def residual_ranges(ids):
    w = c.load_weights()
    stages, logits, lnf = d.torch_stages(w, torch.from_numpy(ids.astype(np.int64)))
    return [float(np.abs(s).max()) for s in stages], \
           [float(s.numpy().std()) for s in stages]

def main():
    w = c.load_weights()
    print("wte: absmax %.4f std %.4f" % (np.abs(w["wte"]).max(), w["wte"].std()))
    print("wpe: absmax %.4f std %.4f" % (np.abs(w["wpe"][:T]).max(), w["wpe"][:T].std()))
    print("ln1_w0: absmax %.4f  ln1_b0: absmax %.4f" %
          (np.abs(w["ln1_w0"]).max(), np.abs(w["ln1_b0"]).max()))
    print("ow0: absmax %.4f  fc_w0: absmax %.4f" %
          (np.abs(w["ow0"]).max(), np.abs(w["fc_w0"]).max()))

    rng = np.random.default_rng(11)
    ids = rng.integers(0, c.VOCAB, size=(1, T)).astype(np.int32)
    amax, std = residual_ranges(ids)
    print("\nrandom-id input  : per-layer residual absmax:",
          ["%.4f" % a for a in amax])

    blocks = c.calibration_blocks(20, T)
    amax2, std2 = [], []
    for b in blocks:
        a, s = residual_ranges(b)
        amax2.append(a); std2.append(s)
    amax2 = np.array(amax2).max(0); std2 = np.array(std2).std(0)
    print("real-text calib  : per-layer residual absmax:",
          ["%.4f" % a for a in amax2])
    print("ratio calib/rand :", ["%.1f" % (a / max(b, 1e-9)) for a, b in zip(amax2, amax)])

if __name__ == "__main__":
    main()