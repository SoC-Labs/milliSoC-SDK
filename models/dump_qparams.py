#!/usr/bin/env python3
"""Dump the quantisation parameters of every tensor in a tflite, grouped by
shape, to see the real calibration scales the converter chose."""
import os, sys
os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "3")
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
path = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
    HERE, "tinystories_1m_int8.tflite")

import ai_edge_litert.interpreter as interpreter
interp = interpreter.Interpreter(model_content=open(path, "rb").read())
interp.allocate_tensors()

from collections import defaultdict
by_shape = defaultdict(list)
for t in interp.get_tensor_details():
    shp = tuple(int(x) for x in t["shape"])
    q = t.get("quantization")
    scale = q[0] if (q and len(q) == 2) else None
    by_shape[shp].append((scale, t["name"], t.get("dtype")))

print(f"tensor shapes in {os.path.basename(path)}:")
for shp in sorted(by_shape, key=lambda s: -int(np.prod([x for x in s if x > 0]) or 1)):
    entries = by_shape[shp]
    scales = [e[0] for e in entries if e[0]]
    dtypes = sorted({str(e[2]) for e in entries})
    n = len(entries)
    if scales:
        print(f"  shape {shp}: {n} tensors, dtype {dtypes}, "
              f"scale min {min(scales):.4g} max {max(scales):.4g} "
              f"median {np.median(scales):.4g}")
    else:
        print(f"  shape {shp}: {n} tensors, dtype {dtypes}, no quant")