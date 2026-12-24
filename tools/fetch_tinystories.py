#!/usr/bin/env python3
"""Fetch the TinyStories-1M source artefacts for the FW-LLM-001 SLM
demonstrator (Phase 3) and record their SHA-256 provenance.

Downloads into models/tinystories_1m/ :

  * config.json, vocab.json, merges.txt, tokenizer.json,
    pytorch_model.bin   -- roneneldan/TinyStories-1M (HF, GPT-Neo arch)
  * TinyStories-train-sample.txt -- the first 2 MiB of
    roneneldan/TinyStories TinyStories-train.txt (the file the paper's
    models were trained on), fetched with an HTTP Range request.  This is
    the PTQ calibration corpus for the int8 conversion; a 2 MiB slice is
    far more than the ~100s of stories the converter needs, and keeps the
    repo small.  Re-fetch the full 1.9 GB file only if full-corpus
    calibration is ever wanted.

Run:  python tools/fetch_tinystories.py
"""

import hashlib
import os
import sys
import urllib.request

MODEL_ID = "roneneldan/TinyStories-1M"
DATASET_ID = "roneneldan/TinyStories"
OUT_DIR = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))),
                       "models", "tinystories_1m")

# (remote path, local name, byte range or None)
FILES = [
    ("config.json", "config.json", None),
    ("vocab.json", "vocab.json", None),
    ("merges.txt", "merges.txt", None),
    ("tokenizer.json", "tokenizer.json", None),
    ("pytorch_model.bin", "pytorch_model.bin", None),
]
TRAIN_TEXT_RANGE = (0, 2 * 1024 * 1024 - 1)  # first 2 MiB


def fetch(url, dest, byte_range=None):
    req = urllib.request.Request(url)
    if byte_range is not None:
        req.add_header("Range", f"bytes={byte_range[0]}-{byte_range[1]}")
    with urllib.request.urlopen(req, timeout=120) as r, open(dest, "wb") as f:
        total = 0
        while True:
            chunk = r.read(1 << 20)
            if not chunk:
                break
            f.write(chunk)
            total += len(chunk)
    return total


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        while True:
            chunk = f.read(1 << 20)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def main():
    os.makedirs(OUT_DIR, exist_ok=True)
    lines = []
    for remote, local, byte_range in FILES:
        url = f"https://huggingface.co/{MODEL_ID}/resolve/main/{remote}"
        dest = os.path.join(OUT_DIR, local)
        if os.path.exists(dest) and os.path.getsize(dest) > 0:
            print(f"already present: {local}")
        else:
            n = fetch(url, dest, byte_range)
            print(f"fetched {local}: {n} bytes")
        lines.append(f"{local}  sha256={sha256_file(dest)}")

    # Training-text slice for PTQ calibration
    dest = os.path.join(OUT_DIR, "TinyStories-train-sample.txt")
    if not (os.path.exists(dest) and os.path.getsize(dest) > 0):
        url = f"https://huggingface.co/datasets/{DATASET_ID}/resolve/main/TinyStories-train.txt"
        n = fetch(url, dest, TRAIN_TEXT_RANGE)
        print(f"fetched TinyStories-train-sample.txt: {n} bytes "
              f"(Range bytes={TRAIN_TEXT_RANGE[0]}-{TRAIN_TEXT_RANGE[1]})")
    else:
        print("already present: TinyStories-train-sample.txt")
    lines.append(f"TinyStories-train-sample.txt  sha256={sha256_file(dest)}")

    prov = os.path.join(OUT_DIR, "PROVENANCE.txt")
    with open(prov, "w", encoding="utf-8", newline="\n") as f:
        f.write("TinyStories-1M source artefacts (FW-LLM-001 Phase 3)\n")
        f.write(f"model repo:   https://huggingface.co/{MODEL_ID}\n")
        f.write(f"dataset repo: https://huggingface.co/{DATASET_ID}\n")
        f.write("TinyStories-train-sample.txt = first 2 MiB of TinyStories-train.txt\n")
        f.write(f"(full file is 1,924,281,556 bytes; fetched Range "
                f"bytes=0-{TRAIN_TEXT_RANGE[1]})\n")
        f.write("license: CDLA-Sharing-1.0 (dataset), model per HF card\n")
        for ln in lines:
            f.write(ln + "\n")
    print(f"wrote {prov}")
    for ln in lines:
        print(" ", ln)


if __name__ == "__main__":
    sys.exit(main())