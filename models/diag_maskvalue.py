#!/usr/bin/env python3
"""Bisect the mask value: which MASK_VALUE breaks the transformers cross-check?
Monkey-patches create_tinystories_tflite.MASK_VALUE and re-runs hf_crosscheck."""
import os, sys
os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "3")
import numpy as np
import torch

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import create_tinystories_tflite as c

def main():
    w = c.load_weights()
    ids = torch.from_numpy(np.random.default_rng(3).integers(
        0, c.VOCAB, size=(1, 64)).astype(np.int64))
    for mv in (float(np.finfo(np.float32).min), -1e6, -1e4, -1000.0, -100.0, -10.0, 0.0):
        c.MASK_VALUE = mv
        # silence the per-run checkpoint line
        import io, contextlib
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            ok = c.hf_crosscheck(w, ids, 64)
        line = [l for l in buf.getvalue().splitlines() if "cross-check" in l]
        print(f"MASK_VALUE={mv:>12.3e}: {line[0] if line else 'n/a'}")

if __name__ == "__main__":
    main()