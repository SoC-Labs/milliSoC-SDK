#!/usr/bin/env python3
"""Ground-truth probe for the Phase 4 M85 C tokenizer.

Characterises the artefacts the C encoder must reproduce, so the C
implementation is grounded in observed behaviour rather than guesses:

  1. byte-symbol completeness: is every one of the 256 byte-level symbols a
     single-character vocab token (so a C byte->id table is total)?
  2. merges structure: count, and is every merge result a valid vocab id?
  3. pretok piece boundaries on the cross-check corpus (the GPT-2 regex is the
     subtle part -- dump the pieces so the C state machine can be matched).
  4. ASCII purity of the training sample (can the C pretok be ASCII-only?).
  5. DRAM budget for the resident tables.
"""
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MD = os.path.join(HERE, "tinystories_1m")
sys.path.insert(0, HERE)
import bpe_reference as bpe

def bytes_to_unicode():
    return bpe.bytes_to_unicode()

def main():
    vocab_path = os.path.join(MD, "vocab.json")
    merges_path = os.path.join(MD, "merges.txt")
    with open(vocab_path, encoding="utf-8") as f:
        vocab = json.load(f)
    inv = {i: s for s, i in vocab.items()}
    print(f"vocab entries: {len(vocab)}  (max id {max(vocab.values())})")

    # --- 1. byte-symbol completeness -------------------------------------
    b2u = bytes_to_unicode()
    missing = []
    byte_to_id = {}
    for b in range(256):
        sym = b2u[b]                      # the single-char symbol for byte b
        tid = vocab.get(sym)
        if tid is None:
            missing.append(b)
        else:
            byte_to_id[b] = tid
    print(f"byte symbols present in vocab: {256 - len(missing)}/256")
    if missing:
        print(f"  MISSING byte symbols for bytes: {missing[:40]}")
    else:
        print("  -> all 256 byte-level symbols are single-char vocab tokens "
              "(C byte->id table is total)")

    # --- 2. merges structure --------------------------------------------
    merges = []
    with open(merges_path, encoding="utf-8") as f:
        for line in f:
            line = line.rstrip("\n")
            if not line or line.startswith("#"):
                continue
            a, b = line.split(" ")
            merges.append((a, b))
    print(f"merges: {len(merges)}")
    # is the merge result (a+b) always a vocab token?
    bad_result = sum(1 for a, b in merges if (a + b) not in vocab)
    print(f"  merges whose result (a+b) is NOT a vocab token: {bad_result}")
    # are merge inputs always single symbols that are vocab tokens?
    bad_in = sum(1 for a, b in merges if a not in vocab or b not in vocab)
    print(f"  merges with an input symbol NOT in vocab: {bad_in}")
    # byte-level merges: how many merges have both inputs as single bytes?
    both_bytes = sum(1 for a, b in merges
                     if len(a) == 1 and len(b) == 1)
    print(f"  merges with both inputs single-char: {both_bytes}")

    # --- 4. ASCII purity of the training sample ---------------------------
    sample_path = os.path.join(MD, "TinyStories-train-sample.txt")
    with open(sample_path, "rb") as f:
        sample = f.read()
    non_ascii = sorted({b for b in sample if b > 127})
    print(f"training sample: {len(sample)} bytes, "
          f"non-ASCII byte values present: {len(non_ascii)} "
          f"{non_ascii[:20]}")

    # --- 3. pretok piece boundaries (the crux) ---------------------------
    tok = bpe.BPETokenizer()
    probe_strings = [
        "One day, Lily went to the park.",
        "don't it's nobody've I'm we'll you're they're can't won't",
        "  42 3.14 1,000,000 007 -5 +3",
        "Hello, world!!! ...What??  (really?)",
        "the cat sat",
        "  leading and trailing  ",
        "a.b.c",
        "'s 't 're 've 'm 'll 'd",
        "won't 'd 's",
        "x 's y",
    ]
    print("\npretok pieces (repr of each piece):")
    for s in probe_strings:
        pieces = tok._pretok.findall(s)
        print(f"  {s!r}")
        print(f"    -> {pieces}")

    # --- 5. DRAM budget ------------------------------------------------
    # vocab as id-space: we need, for BPE, pair->rank and the byte->id table.
    print("\nDRAM budget estimate for resident tables:")
    print(f"  byte->id table: 256 * 2 B = {256*2} B")
    print(f"  merges as (id_a,id_b)->rank or result: "
          f"{len(merges)} * 4..8 B = {len(merges)*4}..{len(merges)*8} B")
    print(f"  vocab id->string (for decode): {len(vocab)} strings")

if __name__ == "__main__":
    main()