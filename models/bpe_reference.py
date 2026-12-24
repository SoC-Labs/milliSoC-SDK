#!/usr/bin/env python3
"""Pure-Python byte-level BPE reference encoder for TinyStories-1M (GPT-Neo BPE).

Phase 3 deliverable (FW-LLM-001): the host-side reference encoder that the
Phase 4 M85 C tokenizer cross-checks against, token-for-token, on a corpus.

Implements the standard GPT-2 byte-level BPE algorithm using ONLY the
extracted artefacts (vocab.json + merges.txt + the added-token list from
tokenizer.json) -- no tokenizers/HF dependency at encode time, so the
Phase 4 C implementation has an unambiguous spec:

  1. special tokens: occurrences of the added special-token content string
     in the input text are recognised as that token id (the tokenizers
     library splits on them; the raw TinyStories training text contains the
     special string at story separators, so this matters for corpus work);
  2. pre-tokenise each remaining segment with the GPT-2 pattern (regex
     module, because Python's re lacks \\p{L}/\\p{N});
  3. per piece: UTF-8 encode, map every byte through the GPT-2
     bytes_to_unicode table -> a tuple of single-char "symbols";
  4. BPE: repeatedly find the adjacent symbol pair with the lowest merge
     rank and merge ALL its occurrences, until no known pair remains;
  5. join the symbols and look the string up in vocab.json -> token id.

Decode is the exact inverse (symbols -> bytes -> UTF-8).

Usage:
    python bpe_reference.py                 # cross-check vs tokenizers lib
    python bpe_reference.py --encode TEXT   # print token ids
    python bpe_reference.py --decode IDS    # comma-separated ids -> text
"""
import argparse
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
MODEL_DIR = os.path.join(HERE, "tinystories_1m")
VOCAB_JSON = os.path.join(MODEL_DIR, "vocab.json")
MERGES_TXT = os.path.join(MODEL_DIR, "merges.txt")

# GPT-2 pre-tokenisation pattern (OpenAI release.py).  \p{L}/\p{N} need the
# `regex` module; Python's built-in re does not support unicode properties.
PRETOK_PATTERN = (
    r"""'s|'t|'re|'ve|'m|'ll|'d| ?\p{L}+| ?\p{N}+| ?[^\s\p{L}\p{N}]+"""
    r"""|\s+(?!\S)|\s+"""
)

EOS_ID = 50256  # bos == eos for this tokenizer


def bytes_to_unicode():
    """GPT-2 byte->unicode map: printable ASCII-ish bytes map to themselves,
    every other byte maps to a code point starting at U+0100 (so e.g. the
    space byte 0x20 becomes 'Ġ' U+0120)."""
    bs = (list(range(ord("!"), ord("~") + 1))
          + list(range(ord("¡"), ord("¬") + 1))
          + list(range(ord("®"), ord("ÿ") + 1)))
    cs = bs[:]
    n = 0
    for b in range(2 ** 8):
        if b not in bs:
            bs.append(b)
            cs.append(2 ** 8 + n)
            n += 1
    cs = [chr(n) for n in cs]
    return dict(zip(bs, cs))


class BPETokenizer:
    def __init__(self, vocab_path=VOCAB_JSON, merges_path=MERGES_TXT,
                 tokenizer_json=os.path.join(MODEL_DIR, "tokenizer.json")):
        with open(vocab_path, encoding="utf-8") as f:
            self.vocab = json.load(f)          # token string -> id
        self.inv_vocab = {i: s for s, i in self.vocab.items()}
        self.ranks = {}                       # (sym1, sym2) -> rank
        with open(merges_path, encoding="utf-8") as f:
            for line in f:
                line = line.rstrip("\n")
                if not line or line.startswith("#"):
                    continue
                parts = line.split(" ")
                assert len(parts) == 2, f"bad merge line: {line!r}"
                self.ranks[(parts[0], parts[1])] = len(self.ranks)
        # The tokenizers library recognises added special tokens in the input
        # text: an occurrence of a special token's content string becomes that
        # token id (verified empirically: encode(special) == [50256],
        # encode("x"+special+"y") == [87, 50256, 88]).  The raw TinyStories
        # training text CONTAINS the special string at story separators (86x
        # per 64 KiB), so the reference encoder must reproduce this or the
        # token-for-token cross-check against tokenizers fails on the corpus.
        self.special_id = None
        self.special_str = None
        if os.path.exists(tokenizer_json):
            with open(tokenizer_json, encoding="utf-8") as f:
                tj = json.load(f)
            added = [t for t in tj.get("added_tokens", []) if t.get("special")]
            if added:
                assert len(added) == 1, "expected exactly one special token"
                self.special_str = added[0]["content"]
                self.special_id = added[0]["id"]
        import regex
        self._pretok = regex.compile(PRETOK_PATTERN)
        self._b2u = bytes_to_unicode()
        self._u2b = {v: k for k, v in self._b2u.items()}

    # -- encode ----------------------------------------------------------
    def _bpe_symbols(self, symbols):
        """Merge loop: repeatedly merge all occurrences of the lowest-rank
        adjacent pair until no known pair remains (standard GPT-2 BPE)."""
        symbols = list(symbols)
        ranks = self.ranks
        while len(symbols) > 1:
            pairs = [(symbols[i], symbols[i + 1]) for i in range(len(symbols) - 1)]
            best = min(pairs, key=lambda p: ranks.get(p, float("inf")))
            if best not in ranks:
                break
            a, b = best
            out = []
            i = 0
            n = len(symbols)
            while i < n:
                if i < n - 1 and symbols[i] == a and symbols[i + 1] == b:
                    out.append(a + b)
                    i += 2
                else:
                    out.append(symbols[i])
                    i += 1
            symbols = out
        return symbols

    def encode(self, text):
        """text -> list of token ids (pure byte-level BPE + special-token split).

        Matches the tokenizers library: occurrences of the added special-token
        content string in the input text are recognised as that token id (the
        library splits on them before BPE); every other segment goes through
        the standard GPT-2 byte-level BPE pipeline."""
        if self.special_str is not None and self.special_str in text:
            segments = text.split(self.special_str)
            ids = []
            for i, seg in enumerate(segments):
                ids.extend(self._encode_segment(seg))
                if i + 1 < len(segments):
                    ids.append(self.special_id)
            return ids
        return self._encode_segment(text)

    def _encode_segment(self, text):
        ids = []
        for piece in self._pretok.findall(text):
            symbols = tuple(self._b2u[b] for b in piece.encode("utf-8"))
            symbols = self._bpe_symbols(symbols)
            for s in symbols:
                ids.append(self.vocab[s])
        return ids

    # -- decode ----------------------------------------------------------
    def decode(self, ids, skip_special=True):
        """list of token ids -> text.  Matches the tokenizers library: special
        token ids are skipped (rendered as nothing) by default, so the decode
        of a stream containing the special string is NOT a round-trip of the
        raw text (tokenizers behaves identically)."""
        buf = bytearray()
        for i in ids:
            if skip_special and i == self.special_id:
                continue
            s = self.inv_vocab[i]
            for ch in s:
                buf.append(self._u2b[ch])
        return buf.decode("utf-8", errors="replace")


# ---------------------------------------------------------------------------
# cross-check against the tokenizers library (the ground truth)
# ---------------------------------------------------------------------------

def crosscheck():
    import tokenizers
    ref = tokenizers.Tokenizer.from_file(
        os.path.join(MODEL_DIR, "tokenizer.json"))
    mine = BPETokenizer()

    # corpus: training-text sample + prompts + hand-picked edge cases
    corpus = []
    sample_path = os.path.join(MODEL_DIR, "TinyStories-train-sample.txt")
    if os.path.exists(sample_path):
        with open(sample_path, encoding="utf-8") as f:
            corpus.append(f.read(65536))          # first 64 KiB of training text
    corpus += [
        "One day, Lily went to the park.",
        "Once upon a time, there was a little cat.",
        "Tom and his best friend went to the store.",
        "",
        " ",
        "\n\n",
        "don't it's nobody've I'm we'll you're they're can't won't",
        "  42 3.14 1,000,000 007 -5 +3 e=mc²  ",
        "Hello, world!!! ...What??  (really?)",
        "naïve café résumé 日本語 🔶 emoji",
        "tab\there newline\nhere carriage\rreturn?",
        "The Quick Brown Fox... it was a very dark, stormy night that lasted "
        "for three days and three nights, and nobody was happy about it.",
    ]

    n_checked = 0
    n_mismatch = 0
    first = None
    for text in corpus:
        got = mine.encode(text)
        want = ref.encode(text, add_special_tokens=False).ids
        n_checked += 1
        if got != want:
            n_mismatch += 1
            if first is None:
                first = (text, got, want)
    print(f"encode cross-check: {n_checked} strings, {n_mismatch} mismatches")
    if first is not None:
        text, got, want = first
        print(f"  first mismatch on {text[:60]!r}")
        print(f"    pure : {got[:24]}")
        print(f"    tokenizers: {want[:24]}")
        # locate first divergence
        for i, (g, w) in enumerate(zip(got, want)):
            if g != w:
                print(f"    first diff at index {i}: {g} != {w}")
                break
        return False

    # decode round-trip check (ids -> text) on the same corpus
    n_dec_mismatch = 0
    for text in corpus:
        ids = mine.encode(text)
        if not ids:
            continue
        ref_text = ref.decode(ids)
        my_text = mine.decode(ids)
        if my_text != ref_text:
            n_dec_mismatch += 1
            if n_dec_mismatch == 1:
                print(f"  decode differs: mine={my_text[:40]!r} "
                      f"ref={ref_text[:40]!r}")
    print(f"decode cross-check: {n_dec_mismatch} mismatches "
          f"(special ids skipped by both, matching tokenizers)")
    return n_mismatch == 0 and n_dec_mismatch == 0


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--encode", metavar="TEXT", help="print token ids for TEXT")
    ap.add_argument("--decode", metavar="IDS",
                    help="comma-separated token ids -> text")
    args = ap.parse_args()
    tok = BPETokenizer()
    if args.encode is not None:
        print(" ".join(str(i) for i in tok.encode(args.encode)))
    elif args.decode is not None:
        ids = [int(x) for x in args.decode.split(",") if x.strip() != ""]
        print(tok.decode(ids))
    else:
        ok = crosscheck()
        sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()
