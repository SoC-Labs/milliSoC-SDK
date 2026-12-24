#!/usr/bin/env python3
"""Measure the longest pre-tokenised piece in the cross-check corpus, to size
the C tokenizer's per-piece scratch buffer (BPE_SCRATCH_ENTRIES)."""
import re
import sys
import os

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import bpe_reference as bpe
import regex as _regex

PRETOK = _regex.compile(bpe.PRETOK_PATTERN)

src = open(os.path.join(HERE, "tinystories_1m", "bpe_corpus.h")).read()
m = re.search(r"bpe_corpus\[BPE_CORPUS_COUNT\]\s*=\s*\{(.*?)\};", src, re.S)
body = m.group(1)

# Parse C string literals and unescape the C escapes the generator emits.
lits = re.findall(r'"((?:[^"\\]|\\.)*)"', body)
ESC = {"n": b"\n", "t": b"\t", "r": b"\r", "\\": b"\\", '"': b'"', "'": b"'"}

def unesc(s):
    out = bytearray()
    i = 0
    while i < len(s):
        if s[i] == "\\" and i + 1 < len(s):
            c = s[i + 1]
            out += ESC.get(c, c.encode("latin-1"))
            i += 2
        else:
            out += s[i].encode("latin-1")
            i += 1
    return bytes(out)

mx = 0
mxs = b""
n = 0
for lit in lits:
    s = unesc(lit)
    n += 1
    for piece in PRETOK.findall(s.decode("latin-1")):
        pb = piece.encode("latin-1")
        if len(pb) > mx:
            mx = len(pb)
            mxs = piece

print(f"parsed {n} literals")
print(f"longest pre-tokenised piece: {mx} bytes: {mxs[:80]!r}")