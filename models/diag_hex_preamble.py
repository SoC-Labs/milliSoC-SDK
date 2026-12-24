#!/usr/bin/env python3
"""Print M/R image sizes from each app's flash-image hex (newline-delimited
hex-byte format produced by tools/concat_hex.py)."""
import os
import struct
import sys

BUILD = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "build")

def read_first_words(path, n_words=4):
    """Read the first 4*4 bytes of the flash image from the hex-byte dump."""
    data = bytearray()
    with open(path, "r") as f:
        for line in f:
            tok = line.strip()
            if not tok:
                continue
            data.append(int(tok, 16))
            if len(data) >= n_words * 4:
                break
    return bytes(data)

apps = sys.argv[1:] or sorted(os.listdir(BUILD))
for app in apps:
    hexf = os.path.join(BUILD, app, app + ".hex")
    if not os.path.isfile(hexf):
        continue
    first = read_first_words(hexf)
    if len(first) < 16:
        print(f"{app}: short/unknown format")
        continue
    mo, ms, ro, rs = struct.unpack("<4I", first)
    print(f"{app:14s} M size={ms:6d} words ({ms*4:7d} B)  "
          f"R size={rs:6d} words ({rs*4:6d} B)")