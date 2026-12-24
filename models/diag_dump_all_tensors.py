#!/usr/bin/env python3
"""Dump EVERY tensor of a TinyStories tflite (name, shape, dtype, quant) to a
text file for shape-based role mapping.  The graph-optimised names are mangled
(``mul_57;add_83;matmul_62``), so roles are assigned by shape downstream.

Usage: python models/diag_dump_all_tensors.py [tflite] [out.txt]
"""
import sys
import os
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
TFLITE = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
    HERE, "tinystories_1m_dynamic.tflite")
OUT = sys.argv[2] if len(sys.argv) > 2 else os.path.join(
    HERE, "tinystories_1m", "tensor_dump.txt")

os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "3")
import ai_edge_litert.interpreter as interpreter

interp = interpreter.Interpreter(model_content=open(TFLITE, "rb").read())
interp.allocate_tensors()
td = interp.get_tensor_details()

lines = []
lines.append(f"# {os.path.basename(TFLITE)}  tensors={len(td)}")
for i, t in enumerate(td):
    shp = tuple(int(x) for x in t["shape"])
    dt = str(t["dtype"]).replace("<class 'numpy.", "").replace("'>", "")
    q = t.get("quantization_parameters") or {}
    scales = q.get("scales")
    zps = q.get("zero_points")
    qstr = ""
    if scales is not None and len(scales):
        sc = [float(s) for s in scales]
        zp = [int(z) for z in zps] if zps is not None and len(zps) else []
        qstr = (f" nscale={len(sc)} scale0={sc[0]:.6g}"
                + (f" zp0={zp[0]}" if zp else ""))
    lines.append(f"[{i:3d}] {str(shp):26s} {dt:8s}{qstr}  {t['name']}")

with open(OUT, "w", encoding="utf-8") as f:
    f.write("\n".join(lines) + "\n")
print(f"wrote {len(td)} tensor lines -> {OUT}")

# Shape histogram of the int8 weight tensors (the matmul weights we must place).
from collections import Counter
shape_hist = Counter()
for t in td:
    dt = str(t["dtype"])
    if "int8" in dt:
        shp = tuple(int(x) for x in t["shape"])
        shape_hist[shp] += 1
print("\nint8 tensor shape histogram (shape -> count):")
for shp, n in sorted(shape_hist.items(), key=lambda kv: -int(np.prod([x for x in kv[0] if x > 0]) or 1)):
    numel = int(np.prod([x for x in shp if x > 0]) or 1)
    print(f"  {str(shp):26s} x{n:<3d}  ({numel} elems, {numel} B/int8)")