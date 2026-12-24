#!/usr/bin/env python3
"""Validate the C pretok algorithm (libs/common/bpe/bpe_tokenizer.c) against
the ground-truth GPT-2 regex, via a line-for-line Python transliteration of
pretok_piece_len().  If the transliteration matches the regex on a large corpus,
the algorithm is right and the C (same algorithm) should match on-target.
"""
import os
import re
import sys
import random
import string

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import bpe_reference as bpe

# --- ground truth ---
import regex as _regex
PRETOK = _regex.compile(bpe.PRETOK_PATTERN)

# --- transliteration of the C pretok_piece_len() ---------------------------
def cls_letter(c): return ('A' <= c <= 'Z') or ('a' <= c <= 'z')
def cls_digit(c):  return '0' <= c <= '9'
def cls_space(c):  return c in (' ', '\t', '\n', '\v', '\f', '\r')
def cls_other(c):  return not cls_letter(c) and not cls_digit(c) and not cls_space(c)

def contraction_len(s, n):
    # s is the full text; n = len - pos handled by caller passing the slice
    raise NotImplementedError

def contraction_len_at(s, pos):
    n = len(s) - pos
    if n < 2 or s[pos] != "'":
        return 0
    c1 = s[pos + 1]
    if c1 in ('s', 't', 'm', 'd'):
        return 2
    if c1 in ('r', 'v'):
        return 3 if (n >= 3 and s[pos + 2] == 'e') else 0
    if c1 == 'l':
        return 3 if (n >= 3 and s[pos + 2] == 'l') else 0
    return 0

def pretok_piece_len(s, pos):
    """Transliteration of the C pretok_piece_len; returns piece length at pos."""
    ln = len(s)
    if pos >= ln:
        return 0
    c = s[pos]
    # Alt 1: contraction
    if c == "'":
        cl = contraction_len_at(s, pos)
        if cl:
            return cl
    # Alt 2/3/4: ` ?<run>
    p = pos
    if p < ln and s[p] == ' ':
        p += 1
    if p < ln:
        r = s[p]
        if cls_letter(r):
            q = p
            while q < ln and cls_letter(s[q]):
                q += 1
            return q - pos
        elif cls_digit(r):
            q = p
            while q < ln and cls_digit(s[q]):
                q += 1
            return q - pos
        elif cls_other(r):
            q = p
            while q < ln and cls_other(s[q]):
                q += 1
            return q - pos
    # Alt 5/6: \s+
    p = pos
    while p < ln and cls_space(s[p]):
        p += 1
    run = p - pos
    if p >= ln:
        return run
    return run - 1 if run >= 2 else 1

def my_pretok_split(s):
    """Split s into pieces using pretok_piece_len; returns list of pieces."""
    pieces = []
    pos = 0
    n = len(s)
    while pos < n:
        plen = pretok_piece_len(s, pos)
        if plen == 0:
            pos += 1
            continue
        pieces.append(s[pos:pos + plen])
        pos += plen
    return pieces

def regex_split(s):
    return PRETOK.findall(s)

def check_string(s, label=""):
    mine = my_pretok_split(s)
    ref = regex_split(s)
    # findall may drop empty matches; compare joined content and boundaries
    if mine != ref:
        # locate first divergence
        for i, (a, b) in enumerate(zip(mine, ref)):
            if a != b:
                print(f"MISMATCH {label} at piece {i}: mine={a!r} ref={b!r}")
                print(f"  context {s[max(0, sum(len(x) for x in mine[:i])):][:40]!r}")
                return False
        if len(mine) != len(ref):
            print(f"MISMATCH {label} piece count: mine={len(mine)} ref={len(ref)}")
            print(f"  mine={mine}")
            print(f"  ref ={ref}")
            return False
    return True

def main():
    random.seed(1234)
    n_fail = 0
    n_test = 0

    # 1. The cross-check corpus strings.
    tok = bpe.BPETokenizer()
    corpus = []
    sample_path = os.path.join(HERE, "tinystories_1m", "TinyStories-train-sample.txt")
    if os.path.exists(sample_path):
        with open(sample_path, "rb") as f:
            raw = f.read(65536)
        corpus.append(bytes(b for b in raw if b < 0x80).decode("ascii"))
    corpus += [
        "", " ", "  ", "   ", "    ", "\n\n", "\t", "\t\t", " \t \t ",
        "a", "the cat sat", "  leading and trailing  ",
        "don't it's nobody've I'm we'll you're they're can't won't",
        "'s 't 're 've 'm 'll 'd", "won't 'd 's", "x 's y", "a.b.c",
        "  42 3.14 1,000,000 007 -5 +3", "Hello, world!!! ...What??  (really?)",
        "One day, Lily went to the park.  Double  spaces\tagain.",
        "The 5 boxes were red, blue, and green. Did you get 3?",
        "snake_case, kebab-case, and camelCase all in one line.",
        "Quotes: \"double\" and 'single' and `back`.",
        "Punctuation!!! ??? ... ; : , trailing.",
        "end ", " end", "end  ", "  end  ", "'s", "'t", "'ll", "'re", "'ve", "'m", "'d",
        "'", "''", "'''", " ' ", "a'b", "a'bc", "don't", "DON'T", "Don'T",
    ]
    for i, s in enumerate(corpus):
        n_test += 1
        if not check_string(s, f"corpus[{i}]"):
            n_fail += 1

    # 2. Random ASCII fuzz.
    alpha = string.ascii_letters + string.digits + string.punctuation + " \t\n"
    for trial in range(3000):
        n = random.randint(0, 60)
        s = "".join(random.choice(alpha) for _ in range(n))
        n_test += 1
        if not check_string(s, f"fuzz[{trial}]"):
            n_fail += 1
            if n_fail > 20:
                print("... too many failures, stopping")
                break

    # 3. Random with deliberate whitespace runs + contractions.
    toks = ["don't", "it's", "we'll", "they're", "  ", " ", "\n", "\t",
            "hello", "world", "42", "3.14", ",", ".", "!", "'s", "'ll", "'",
            "a", "Z", "0", "-", "+", "(", ")"]
    for trial in range(3000):
        k = random.randint(0, 15)
        s = "".join(random.choice(toks) for _ in range(k))
        n_test += 1
        if not check_string(s, f"struct[{trial}]"):
            n_fail += 1
            if n_fail > 40:
                break

    print(f"pretok transliteration vs regex: {n_test} strings, {n_fail} mismatches")
    return 0 if n_fail == 0 else 1

if __name__ == "__main__":
    sys.exit(main())