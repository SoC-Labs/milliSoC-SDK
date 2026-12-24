#!/usr/bin/env python3
"""Enumerate every tensor of the dynamic TinyStories tflite (name, shape,
dtype, quantisation) and summarise the weight structure, to design the
on-target weight-extraction blob + DRAM layout."""
import sys
import numpy as np

TFLITE = sys.argv[1] if len(sys.argv) > 1 else \
    r"C:\Users\Daniel\milliSoC-SDK\models\tinystories_1m_dynamic.tflite"

import ai_edge_litert.interpreter as interpreter

interp = interpreter.Interpreter(model_content=open(TFLITE, "rb").read())
interp.allocate_tensors()

td = interp.get_tensor_details()
print(f"total tensors: {len(td)}")

# Classify: how many per dtype, and which carry quantisation.
from collections import Counter
dt = Counter()
quant = Counter()
for t in td:
    dt[str(t["dtype"])] += 1
    q = t.get("quantization_parameters") or {}
    scales = q.get("scales")
    if scales is not None and len(scales):
        quant[str(t["dtype"])] += 1
print("dtype histogram:", dict(dt))
print("tensors with nonzero quant scales:", dict(quant))

# Dump the weight-ish tensors: name, shape, dtype, scale/zero_point.
print("\n=== all tensors (name | shape | dtype | quant) ===")
for i, t in enumerate(td):
    q = t.get("quantization_parameters") or {}
    scales = q.get("scales")
    zps = q.get("zero_points")
    qstr = ""
    if scales is not None and len(scales):
        qstr = f"scale={float(scales[0]):.6g} zp={int(zps[0]) if len(zps) else '-'} nscale={len(scales)}"
    print(f"[{i:3d}] {t['name'][:44]:44s} {str(t['shape']):22s} "
          f"{str(t['dtype']).replace('numpy.',''):8s} {qstr}")