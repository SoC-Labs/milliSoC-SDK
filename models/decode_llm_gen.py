#!/usr/bin/env python3
"""
Decode the on-target generation streams printed by apps/slm_demo section [8]
(FW-LLM-001 Phase 4) and judge coherence.

The app prints, per prompt:

    M85: [8]   gen[0]=1375,2497,...      (on-target generated token ids)
    M85: [8]   exp[0]=1375,2497,...      (host reference token ids)

This script pulls the gen[] streams out of a UART capture (default
build/slm_demo/uart_M85.log) and decodes them with the pure-Python reference
BPE (models/bpe_reference.py -- the same encoder the reference vectors were
generated with).  The Phase 4 coherence bar is fluent English, NOT token-exact
match vs the reference (greedy decoding is chaotic), so the decoded text is
printed for a human read.

Usage: python models/decode_llm_gen.py [uart_log]
"""
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from bpe_reference import BPETokenizer  # noqa: E402

GEN_RE = re.compile(r"\[8\]\s+gen\[(\d+)\]=([\d,]+)")
EXP_RE = re.compile(r"\[8\]\s+exp\[(\d+)\]=([\d,]+)")


def main():
    log = sys.argv[1] if len(sys.argv) > 1 else os.path.join(
        HERE, os.pardir, "build", "slm_demo", "uart_M85.log")
    if not os.path.exists(log):
        print(f"no such log: {log}", file=sys.stderr)
        sys.exit(1)

    text = open(log, encoding="utf-8", errors="replace").read()
    gens = {int(m.group(1)): m.group(2) for m in GEN_RE.finditer(text)}
    exps = {int(m.group(1)): m.group(2) for m in EXP_RE.finditer(text)}
    if not gens:
        print("no section-[8] gen[] streams found in the log", file=sys.stderr)
        sys.exit(1)

    tok = BPETokenizer()
    for idx in sorted(gens):
        gen_ids = [int(x) for x in gens[idx].split(",") if x != ""]
        print(f"\n=== prompt {idx}: on-target gen ({len(gen_ids)} tokens) ===")
        print(tok.decode(gen_ids))
        if idx in exps:
            exp_ids = [int(x) for x in exps[idx].split(",") if x != ""]
            match = sum(1 for a, b in zip(gen_ids, exp_ids) if a == b)
            print(f"--- host reference exp ({len(exp_ids)} tokens, "
                  f"{match}/{len(gen_ids)} exact-match) ---")
            print(tok.decode(exp_ids))


if __name__ == "__main__":
    main()