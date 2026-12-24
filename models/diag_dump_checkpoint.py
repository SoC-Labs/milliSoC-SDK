#!/usr/bin/env python3
"""Load the TinyStories-1M PyTorch checkpoint and print the canonical named-weight
structure (name, shape, dtype, numel).  This is the ground-truth role map that the
mangled tflite graph-optimised names are matched against during extraction.

Usage: python models/diag_dump_checkpoint.py [checkpoint]
"""
import sys
import os
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
CKPT = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
    HERE, "tinystories_1m", "pytorch_model.bin")

import torch

sd = torch.load(CKPT, map_location="cpu")
# transformers checkpoints wrap the state dict under "state_dict" sometimes.
if isinstance(sd, dict) and "state_dict" in sd and isinstance(sd["state_dict"], dict):
    sd = sd["state_dict"]

print(f"# {os.path.basename(CKPT)}  tensors={len(sd)}")
total = 0
for name in sorted(sd.keys()):
    t = sd[name]
    if hasattr(t, "shape"):
        numel = int(np.prod(t.shape)) if t.numel() else 1
        total += t.numel()
        print(f"{str(tuple(t.shape)):26s} {str(t.dtype):16s} {numel:>10d}  {name}")
    else:
        print(f"{'(scalar/non-tensor)':26s} {type(t).__name__:16s} {'-':>10s}  {name}")
print(f"\n# total elements: {total}")

# Group by shape to see the repeating per-layer pattern.
from collections import Counter, defaultdict
by_shape = defaultdict(list)
for name, t in sd.items():
    if hasattr(t, "shape"):
        by_shape[tuple(t.shape)].append(name)
print("\n# shape -> count, with example names:")
for shp in sorted(by_shape, key=lambda s: -int(np.prod([x for x in s if x > 0]) or 1)):
    names = by_shape[shp]
    numel = int(np.prod([x for x in shp if x > 0]) or 1)
    ex = ", ".join(sorted(names)[:3])
    print(f"  {str(shp):26s} x{len(names):<3d} ({numel:>9d} elems)  e.g. {ex}")