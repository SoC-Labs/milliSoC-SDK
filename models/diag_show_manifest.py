#!/usr/bin/env python3
"""Print a summary of the on-target weight manifest (region offsets/sizes)."""
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
man = os.path.join(HERE, "tinystories_1m", "on_target", "slm_manifest.json")
m = json.load(open(man))
print("budget_bytes:", m["budget_bytes"], f"({m['budget_bytes']/1048576:.2f} MiB)")
print("blob_sha256:", m["blob_sha256"][:16], "...")
print("blob_bytes:", m["blob_bytes"])
print("\nregions:")
for k, v in m["regions"].items():
    off = v["offset"]
    size = v.get("size", v.get("reserved", "?"))
    extra = ""
    if "scale" in v:
        extra = f" scale={v['scale']:.6g} zp={v['zero_point']}"
    if "index" in v:
        extra = f" used={v['used']} ({len(v['index'])} tensors)"
    print(f"  {k:14s} off={off:>9d} size={size}{extra}")