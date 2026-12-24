#!/usr/bin/env python3
"""Extract the TinyStories-1M GPT-Neo BPE tables into the compact binary blob
the M85 C tokenizer consumes, plus the on-target cross-check corpus.

FW-LLM-001 Phase 4 deliverable.  The M85 links into 64 KiB ITCM, so the
tokenizer tables (~0.5 MB) cannot be baked into the image -- they are SD-hosted
and streamed into DRAM at boot (the FW-LLM-001 "models start on the SD card"
philosophy).  This tool produces:

  models/tinystories_1m/bpe_tables.bin   the table blob (SD-hosted)
  models/tinystories_1m/bpe_corpus.h     C array: ASCII cross-check corpus
                                          strings + their expected FNV-1a hashes
                                          (computed by the Phase 3 reference
                                          encoder, bpe_reference.py)

Blob layout (all little-endian; ids < 2**16 so a merge key packs into u32).
Sections are ordered so the u16/u32 arrays stay 4-byte aligned (the M85 blob
buffer is DRAM-resident; we do not rely on unaligned access):

  header (7 x u32):
      magic        0x4B4F5442  ("BTOK" little-endian)
      version      1
      vocab_size   50257
      n_merges     49992
      special_id   50256
      special_len  13
      reserved     0
  body:
      byte_to_id[256]  (u16 each)    byte value -> vocab id (total: every
                                      one of the 256 byte-level symbols is a
                                      single-char vocab token -- verified)
      merges[n_merges]  (u32 key, u32 result)   IN RANK ORDER (index == rank):
          key    = (id_a << 16) | id_b     the two merge-input symbol ids
          result = vocab id of the token whose string is str(a)+str(b)
      special_str[special_len]        the added special-token content string
                                      (bytes; last, so alignment is moot)

The C tokenizer builds an open-addressed hash (key -> rank) from `merges` at
load time and runs the standard GPT-2 BPE loop (repeatedly merge the
lowest-rank adjacent pair) entirely in id space -- no string handling.

Usage:  python gen_tokenizer_tables.py
"""
import hashlib
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MD = os.path.join(HERE, "tinystories_1m")
sys.path.insert(0, HERE)
import bpe_reference as bpe

BLOB = os.path.join(MD, "bpe_tables.bin")
CORPUS_H = os.path.join(MD, "bpe_corpus.h")

MAGIC = 0x4B4F5442          # "BTOK" little-endian
VERSION = 1

# Size of the training-text slice embedded in the corpus header.  The corpus
# strings are C string literals, so they land in .ANY(+RO) -> the M85's 64 KiB
# ITCM together with the rest of the image: the whole M85 image must stay
# below 65,536 bytes or the bootloader's ITCM-preload DMA errors out (the M85
# never boots; the R5 floods "Unknown IRQ on CH0!").  The non-corpus image is
# ~18 KiB, so 32 KiB of training text leaves ~13 KiB of headroom for the
# Phase 4 runtime growth.  If the corpus ever needs to grow, move it out of
# the image (SD-hosted section in the blob) rather than raising this.
SAMPLE_SLICE = 32768

# The ASCII cross-check corpus.  Every string here is pure ASCII so the
# ASCII-scoped C pretok can match the GPT-2 regex exactly.  The training
# sample's non-ASCII bytes (smart quotes / dashes) are Unicode and out of
# scope for the C tokenizer (documented); we include an ASCII-filtered slice
# of the real training text as a realistic large-string check.
def build_corpus(tok):
    corpus = []
    # 1. The three demo prompts (the regression-mode inputs).
    corpus += [
        "One day, Lily went to the park.",
        "Once upon a time, there was a little cat.",
        "Tom and his best friend went to the store.",
    ]
    # 2. pretok edge cases (ordered-alternation / space-absorption / whitespace).
    corpus += [
        "",
        " ",
        "  ",
        "\n\n",
        "\t",
        "a",
        "the cat sat",
        "  leading and trailing  ",
        "don't it's nobody've I'm we'll you're they're can't won't",
        "'s 't 're 've 'm 'll 'd",
        "won't 'd 's",
        "x 's y",
        "a.b.c",
        "  42 3.14 1,000,000 007 -5 +3",
        "Hello, world!!! ...What??  (really?)",
        "One day, Lily went to the park.  Double  spaces\tagain.",
        "The 5 boxes were red, blue, and green. Did you get 3?",
        "snake_case, kebab-case, and camelCase all in one line.",
        "Quotes: \"double\" and 'single' and `back`.",
        "Punctuation!!! ??? ... ; : , trailing.",
    ]
    # 3. A realistic ASCII slice of the real training text (filtered to ASCII so
    #    both the C tokenizer and the Python reference encode identical bytes).
    #    The slice size is the SAMPLE_SLICE budget above (M85 ITCM constraint).
    sample_path = os.path.join(MD, "TinyStories-train-sample.txt")
    if os.path.exists(sample_path):
        with open(sample_path, "rb") as f:
            raw = f.read(SAMPLE_SLICE)
        ascii_only = bytes(b for b in raw if b < 0x80)
        corpus.append(ascii_only.decode("ascii"))
    return corpus


def fnv1a_32(data):
    h = 0x811C9DC5
    for b in data:
        h ^= b
        h = (h * 0x01000193) & 0xFFFFFFFF
    return h


def main():
    with open(os.path.join(MD, "vocab.json"), encoding="utf-8") as f:
        vocab = json.load(f)
    merges = []
    with open(os.path.join(MD, "merges.txt"), encoding="utf-8") as f:
        for line in f:
            line = line.rstrip("\n")
            if not line or line.startswith("#"):
                continue
            a, b = line.split(" ")
            merges.append((a, b))

    # byte -> id (must be total).
    b2u = bpe.bytes_to_unicode()
    byte_to_id = []
    for b in range(256):
        tid = vocab.get(b2u[b])
        assert tid is not None, f"byte {b} symbol not in vocab"
        byte_to_id.append(tid)

    # special token string.
    tok = bpe.BPETokenizer()
    assert tok.special_str is not None and tok.special_id is not None
    special_bytes = tok.special_str.encode("utf-8")

    # merges in rank order -> (key, result).
    vocab_id = vocab
    merge_keys = []
    merge_results = []
    for i, (a, bstr) in enumerate(merges):
        ia = vocab_id[a]
        ib = vocab_id[bstr]
        res = vocab_id.get(a + bstr)
        assert res is not None, f"merge {i} result not in vocab"
        merge_keys.append((ia << 16) | ib)
        merge_results.append(res)
    # keys must be unique (each pair has one rank).
    assert len(set(merge_keys)) == len(merge_keys), "duplicate merge key"

    n_merges = len(merges)
    vocab_size = len(vocab)

    # ---- write the blob -------------------------------------------------
    import struct
    with open(BLOB, "wb") as f:
        f.write(struct.pack("<7I", MAGIC, VERSION, vocab_size, n_merges,
                            tok.special_id, len(special_bytes), 0))
        f.write(struct.pack("<%dH" % 256, *byte_to_id))
        for k, r in zip(merge_keys, merge_results):
            f.write(struct.pack("<2I", k, r))
        f.write(special_bytes)
    blob = open(BLOB, "rb").read()
    print(f"wrote {BLOB}  ({len(blob):,} bytes)  "
          f"sha256={hashlib.sha256(blob).hexdigest()}")
    print(f"  vocab_size={vocab_size} n_merges={n_merges} "
          f"special_id={tok.special_id} special={tok.special_str!r}")

    # ---- verify: reload the blob in Python and cross-check encode -----------
    with open(BLOB, "rb") as f:
        data = f.read()
    magic, version, vs, nm, sid, slen, _ = struct.unpack_from("<7I", data, 0)
    assert magic == MAGIC and version == VERSION
    off = 28
    btid = list(struct.unpack_from("<256H", data, off)); off += 512
    mkeys = []; mres = []
    for i in range(nm):
        k, r = struct.unpack_from("<2I", data, off); off += 8
        mkeys.append(k); mres.append(r)
    special = data[off:off + slen].decode("utf-8"); off += slen
    assert off == len(data), f"blob size mismatch: {off} != {len(data)}"
    # reconstruct an id-space tokenizer from the blob and compare to bpe_reference
    pair_rank = {k: i for i, k in enumerate(mkeys)}
    # id -> string, for the final lookup (the blob doesn't carry it; use vocab)
    id2str = {i: s for s, i in vocab.items()}

    def blob_encode(text):
        # special-token split
        if special in text:
            segs = text.split(special)
            out = []
            for j, seg in enumerate(segs):
                out.extend(_blob_encode_seg(seg))
                if j + 1 < len(segs):
                    out.append(sid)
            return out
        return _blob_encode_seg(text)

    def _blob_encode_seg(text):
        ids = []
        for piece in tok._pretok.findall(text):
            syms = [btid[b] for b in piece.encode("utf-8")]
            syms = _bpe_ids(syms)
            ids.extend(syms)
        return ids

    def _bpe_ids(syms):
        syms = list(syms)
        while len(syms) > 1:
            best_rank = None; best_pair = None
            for i in range(len(syms) - 1):
                r = pair_rank.get((syms[i] << 16) | syms[i + 1])
                if r is not None and (best_rank is None or r < best_rank):
                    best_rank = r; best_pair = (syms[i], syms[i + 1])
            if best_rank is None:
                break
            a, b = best_pair
            res = mres[best_rank]
            out = []; i = 0; n = len(syms)
            while i < n:
                if i < n - 1 and syms[i] == a and syms[i + 1] == b:
                    out.append(res); i += 2
                else:
                    out.append(syms[i]); i += 1
            syms = out
        return syms

    corpus = build_corpus(tok)
    n_mm = 0
    for text in corpus:
        want = tok.encode(text)
        got = blob_encode(text)
        if got != want:
            n_mm += 1
            print(f"  BLOB ENCODE MISMATCH on {text[:40]!r}")
    print(f"blob round-trip encode cross-check: {len(corpus)} strings, "
          f"{n_mm} mismatches")
    assert n_mm == 0

    # ---- write the C corpus header ---------------------------------------
    with open(CORPUS_H, "w", encoding="utf-8", newline="\n") as f:
        f.write("/*\n")
        f.write(" * ASCII cross-check corpus for the M85 BPE tokenizer\n")
        f.write(" * (FW-LLM-001 Phase 4) -- generated by\n")
        f.write(" * models/gen_tokenizer_tables.py; do not edit by hand.\n")
        f.write(" *\n")
        f.write(" * Each entry is a pure-ASCII string the C tokenizer must\n")
        f.write(" * encode identically to the Phase 3 reference encoder\n")
        f.write(" * (models/bpe_reference.py, which matches the tokenizers\n")
        f.write(" * library).  BPE_TABLES_EXPECTED_HASH[i] is the FNV-1a/32 of\n")
        f.write(" * the i-th string's token-id stream (each id as 4 LE bytes),\n")
        f.write(" * so the M85 can self-check without printing every token.\n")
        f.write(" */\n\n")
        f.write("#ifndef BPE_CORPUS_H\n#define BPE_CORPUS_H\n\n")
        f.write("#include <stdint.h>\n\n")
        f.write(f"#define BPE_CORPUS_COUNT {len(corpus)}\n\n")
        f.write("static const char *const bpe_corpus[BPE_CORPUS_COUNT] = {\n")
        for s in corpus:
            # escape for C
            esc = (s.replace("\\", "\\\\").replace("\"", "\\\"")
                     .replace("\n", "\\n").replace("\t", "\\t")
                     .replace("\r", "\\r"))
            f.write(f"    \"{esc}\",\n")
        f.write("};\n\n")
        f.write("static const uint32_t bpe_corpus_expected_count[] = {\n")
        f.write("    /* token ids produced by the reference encoder */\n")
        for s in corpus:
            f.write(f"    {len(tok.encode(s))}u,\n")
        f.write("};\n\n")
        f.write("static const uint32_t bpe_corpus_expected_hash[] = {\n")
        f.write("    /* FNV-1a/32 over the id stream (each id as 4 LE bytes) */\n")
        for s in corpus:
            ids = tok.encode(s)
            payload = b"".join(i.to_bytes(4, "little") for i in ids)
            f.write(f"    0x{fnv1a_32(payload):08X}u,\n")
        f.write("};\n\n")
        f.write("#endif /* BPE_CORPUS_H */\n")
    print(f"wrote {CORPUS_H}")

    print("\nOK")


if __name__ == "__main__":
    main()