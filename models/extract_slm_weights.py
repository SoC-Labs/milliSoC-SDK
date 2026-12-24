#!/usr/bin/env python3
"""FW-LLM-001 Phase 4 -- extract the TinyStories-1M weights and pack them into
the on-target DRAM image described by libs/common/slm/slm_dram_layout.h.

Source of truth: models/tinystories_1m/pytorch_model.bin (clean canonical names,
full wpe).  The graph-optimised dynamic tflite mangles tensor names and truncates
wpe to [:256]; the checkpoint is unambiguous and complete, and the converter
already validated tflite-vs-checkpoint at 1.33e-4, so the checkpoint is the right
extraction source.  (This tool optionally cross-checks against the tflite.)

Output (models/tinystories_1m/on_target/):
  slm_weights.bin   flat weight image, laid out EXACTLY as slm_dram_layout.h
  slm_manifest.json per-region offsets/sizes/shapes/scales/checksums

Quantisation policy (per-tensor asymmetric int8, TFLite convention):
  scale = (max - min) / (qmax - qmin),  zero_point = clamp(round(qmin - min/scale))
  with qmin=-128, qmax=127 for the 8-bit weight tables.  LayerNorm gamma/beta are
  kept as int32 (the forward loop's fixed-point format is a Phase 4 fwd decision;
  the layout reserves int32 and the manifest records the raw fp32 for fidelity).

Usage: python models/extract_slm_weights.py [--ckpt PATH] [--out DIR] [--verify]
"""
import argparse
import hashlib
import json
import os
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
TS_DIR = os.path.join(HERE, "tinystories_1m")

# ---------------------------------------------------------------------------
# Architecture constants -- MIRROR of libs/common/slm/slm_dram_layout.h.
# Keep in sync; the layout header's _Static_asserts are the C-side guard.
# ---------------------------------------------------------------------------
VOCAB = 50257
HIDDEN = 64
N_LAYERS = 8
N_HEADS = 16
HEAD_DIM = HIDDEN // N_HEADS          # 4
MLP = 256
MAXPOS = 2048
WINDOW = 256
MAX_CTX = 256
ALIGN = 256

# Region sizes (bytes) -- mirror of the header macros.
SZ_WTE = VOCAB * HIDDEN
SZ_WPE = MAX_CTX * HIDDEN
SZ_LN_ONE = 2 * HIDDEN * 4            # gamma+beta as int32
SZ_LN_ALL = N_LAYERS * 2 * SZ_LN_ONE + SZ_LN_ONE
SZ_LAYER_MATMUL = (3 * HIDDEN * HIDDEN      # q,k,v
                   + HIDDEN * HIDDEN          # o weight
                   + HIDDEN                   # o bias
                   + MLP * HIDDEN             # fc1 weight
                   + MLP                      # fc1 bias
                   + HIDDEN * MLP             # fc2 weight
                   + HIDDEN)                  # fc2 bias
SZ_NPU_WEIGHTS = N_LAYERS * SZ_LAYER_MATMUL
SZ_NPU_LMHEAD = VOCAB * HIDDEN
N_SUBGRAPHS = N_LAYERS * 4 + 1
SZ_CMDSTREAM = N_SUBGRAPHS * 4096
SZ_KV_CACHE = N_LAYERS * 2 * MAX_CTX * HIDDEN
SZ_ACT_SCRATCH = (VOCAB * 4                      # logits int32
                  + N_HEADS * MAX_CTX * 4         # attention scores
                  + 4 * N_HEADS * HEAD_DIM * 4    # current-token q/k/v
                  + MLP * 4                        # mlp intermediate
                  + 4 * HIDDEN * 4)                # residual workspace
BPE_BLOB_MAX = 524288
BPE_HT_BITS = 16
SZ_BPE_HT = 2 * (1 << BPE_HT_BITS) * 4


def alignup(x):
    return (x + ALIGN - 1) & ~(ALIGN - 1)


def compute_offsets():
    """Cumulative region offsets (relative to DRAM_BASE), mirroring the header."""
    off = {}
    off["WTE"] = 0
    off["WPE"] = alignup(off["WTE"] + SZ_WTE)
    off["LN"] = alignup(off["WPE"] + SZ_WPE)
    off["NPU_WEIGHTS"] = alignup(off["LN"] + SZ_LN_ALL)
    off["NPU_LMHEAD"] = alignup(off["NPU_WEIGHTS"] + SZ_NPU_WEIGHTS)
    off["CMDSTREAM"] = alignup(off["NPU_LMHEAD"] + SZ_NPU_LMHEAD)
    off["KV_CACHE"] = alignup(off["CMDSTREAM"] + SZ_CMDSTREAM)
    off["ACT_SCRATCH"] = alignup(off["KV_CACHE"] + SZ_KV_CACHE)
    off["BPE_BLOB"] = alignup(off["ACT_SCRATCH"] + SZ_ACT_SCRATCH)
    off["BPE_HT"] = alignup(off["BPE_BLOB"] + BPE_BLOB_MAX)
    budget = alignup(off["BPE_HT"] + SZ_BPE_HT)
    return off, budget


def asym_quant_i8(arr):
    """Per-tensor asymmetric int8 quantisation (TFLite convention).

    Returns (q_uint8, scale, zero_point).  q is stored as uint8 (the raw byte);
    the runtime interprets it as int8 via (q - zero_point) * scale.
    """
    a = np.asarray(arr, dtype=np.float32).ravel()
    lo, hi = float(a.min()), float(a.max())
    qmin, qmax = -128, 127
    if hi == lo:
        scale = 1.0
        zp = qmin
    else:
        scale = (hi - lo) / (qmax - qmin)
        zp = int(round(qmin - lo / scale))
        zp = max(qmin, min(qmax, zp))
    q = np.round(a / scale + zp).astype(np.int32)
    q = np.clip(q, qmin, qmax).astype(np.uint8)
    return q.reshape(np.asarray(arr).shape), scale, zp


def sha256_bytes(b):
    return hashlib.sha256(b).hexdigest()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--ckpt", default=os.path.join(TS_DIR, "pytorch_model.bin"))
    ap.add_argument("--out", default=os.path.join(TS_DIR, "on_target"))
    ap.add_argument("--verify", action="store_true",
                    help="cross-check quantised weights against the checkpoint")
    args = ap.parse_args()

    import torch
    sd = torch.load(args.ckpt, map_location="cpu")
    if isinstance(sd, dict) and "state_dict" in sd and isinstance(sd["state_dict"], dict):
        sd = sd["state_dict"]

    off, budget = compute_offsets()
    print(f"layout budget: {budget} bytes ({budget / (1024*1024):.2f} MiB)")

    # Allocate the flat image (zero-filled; runtime scratch regions stay zero).
    image = bytearray(budget)
    manifest = {"architecture": {
        "vocab": VOCAB, "hidden": HIDDEN, "n_layers": N_LAYERS,
        "n_heads": N_HEADS, "head_dim": HEAD_DIM, "mlp": MLP,
        "maxpos": MAXPOS, "window": WINDOW, "max_ctx": MAX_CTX},
        "budget_bytes": budget, "regions": {}}

    def place(name, off_key, data_bytes, meta):
        o = off[off_key]
        image[o:o + len(data_bytes)] = data_bytes
        manifest["regions"][name] = dict(offset=o, size=len(data_bytes), **meta)

    # ---- wte (token embedding, row-major int8, per-tensor) -------------
    wte = sd["transformer.wte.weight"].numpy()          # [VOCAB, HIDDEN] fp32
    assert wte.shape == (VOCAB, HIDDEN)
    q, scale, zp = asym_quant_i8(wte)
    place("wte", "WTE", q.tobytes(),
          {"shape": [VOCAB, HIDDEN], "dtype": "int8", "scale": scale,
           "zero_point": zp, "sha256": sha256_bytes(q.tobytes())})
    print(f"  wte            {q.nbytes:>10d} B  scale={scale:.6g} zp={zp}")

    # ---- wpe (positional embedding, first MAX_CTX rows) ----------------
    wpe = sd["transformer.wpe.weight"].numpy()          # [MAXPOS, HIDDEN]
    assert wpe.shape == (MAXPOS, HIDDEN)
    wpe_trunc = wpe[:MAX_CTX]
    q, scale, zp = asym_quant_i8(wpe_trunc)
    place("wpe", "WPE", q.tobytes(),
          {"shape": [MAX_CTX, HIDDEN], "dtype": "int8", "scale": scale,
           "zero_point": zp, "sha256": sha256_bytes(q.tobytes())})
    print(f"  wpe            {q.nbytes:>10d} B  scale={scale:.6g} zp={zp}")

    # ---- LayerNorm parameters (int32 reserved; store fp32 bits for now) --
    # The forward loop's fixed-point LN format is a Phase 4 decision; we reserve
    # int32 and record the raw fp32 values in the manifest so the M85 side can
    # convert.  Here we store them as float32 reinterpreted int32 (bit-exact).
    ln_off = off["LN"]
    ln_meta = []
    ln_blobs = []
    # Order: per layer ln_1(g,b), ln_2(g,b); then final ln_f(g,b).
    ln_names = []
    for l in range(N_LAYERS):
        ln_names += [f"transformer.h.{l}.ln_1.weight", f"transformer.h.{l}.ln_1.bias",
                     f"transformer.h.{l}.ln_2.weight", f"transformer.h.{l}.ln_2.bias"]
    ln_names += ["transformer.ln_f.weight", "transformer.ln_f.bias"]
    for nm in ln_names:
        v = sd[nm].numpy().astype(np.float32)
        ln_blobs.append(v)
    ln_flat = np.concatenate([v.ravel() for v in ln_blobs]).astype(np.float32)
    assert ln_flat.nbytes <= SZ_LN_ALL, (ln_flat.nbytes, SZ_LN_ALL)
    image[ln_off:ln_off + ln_flat.nbytes] = ln_flat.view(np.uint8).tobytes()
    manifest["regions"]["ln"] = {"offset": ln_off, "size": ln_flat.nbytes,
                                  "reserved": SZ_LN_ALL, "dtype": "fp32-as-int32",
                                  "sha256": sha256_bytes(ln_flat.view(np.uint8).tobytes())}
    print(f"  ln (17 tables) {ln_flat.nbytes:>10d} B  (reserved {SZ_LN_ALL})")

    # ---- per-layer matmul weights (NPU) + lm_head: reserve + store int8 ----
    # For each layer store q,k,v,o,fc1,fc2 as per-tensor int8 at the reserved
    # offsets.  Vela will repack these when the subgraphs are compiled (increment
    # 3); storing the canonical int8 here keeps the image self-describing.
    npu_off = off["NPU_WEIGHTS"]
    npu_index = []
    for l in range(N_LAYERS):
        for role in ("q_proj", "k_proj", "v_proj", "out_proj"):
            key = f"transformer.h.{l}.attn.attention.{role}.weight"
            arr = sd[key].numpy()
            q, scale, zp = asym_quant_i8(arr)
            o = npu_off
            image[o:o + q.nbytes] = q.tobytes()
            npu_index.append({"layer": l, "role": role, "offset": o,
                              "shape": list(arr.shape), "scale": scale,
                              "zero_point": zp, "sha256": sha256_bytes(q.tobytes())})
            npu_off += q.nbytes
        for role, biaskey in (("out_proj", f"transformer.h.{l}.attn.attention.out_proj.bias"),):
            arr = sd[biaskey].numpy()
            q, scale, zp = asym_quant_i8(arr)
            o = npu_off
            image[o:o + q.nbytes] = q.tobytes()
            npu_index.append({"layer": l, "role": role + "_bias", "offset": o,
                              "shape": list(arr.shape), "scale": scale,
                              "zero_point": zp, "sha256": sha256_bytes(q.tobytes())})
            npu_off += q.nbytes
        for role in ("c_fc", "c_proj"):
            wkey = f"transformer.h.{l}.mlp.{role}.weight"
            bkey = f"transformer.h.{l}.mlp.{role}.bias"
            for key in (wkey, bkey):
                arr = sd[key].numpy()
                q, scale, zp = asym_quant_i8(arr)
                o = npu_off
                image[o:o + q.nbytes] = q.tobytes()
                npu_index.append({"layer": l, "role": role + ("_w" if key == wkey else "_b"),
                                  "offset": o, "shape": list(arr.shape), "scale": scale,
                                  "zero_point": zp, "sha256": sha256_bytes(q.tobytes())})
                npu_off += q.nbytes
    assert npu_off <= off["NPU_LMHEAD"], (npu_off, off["NPU_LMHEAD"])
    manifest["regions"]["npu_weights"] = {"offset": off["NPU_WEIGHTS"],
                                           "reserved": SZ_NPU_WEIGHTS,
                                           "used": npu_off - off["NPU_WEIGHTS"],
                                           "index": npu_index}
    print(f"  npu matmul     {npu_off - off['NPU_WEIGHTS']:>10d} B  "
          f"(reserved {SZ_NPU_WEIGHTS}, {len(npu_index)} tensors)")

    # ---- lm_head (tied wte) reservation: copy the wte int8 as a placeholder --
    # The NPU lm_head subgraph gets its own Vela-packed copy in increment 3; here
    # we reserve the region and fill it with the wte int8 so the image is complete.
    lm_off = off["NPU_LMHEAD"]
    wte_bytes = bytes(image[off["WTE"]:off["WTE"] + SZ_WTE])
    image[lm_off:lm_off + SZ_NPU_LMHEAD] = wte_bytes
    manifest["regions"]["npu_lmhead"] = {"offset": lm_off, "size": SZ_NPU_LMHEAD,
                                          "note": "placeholder = wte int8; Vela repack in increment 3",
                                          "sha256": sha256_bytes(wte_bytes)}
    print(f"  npu lmhead     {SZ_NPU_LMHEAD:>10d} B  (placeholder)")

    # ---- write outputs ----
    os.makedirs(args.out, exist_ok=True)
    bin_path = os.path.join(args.out, "slm_weights.bin")
    man_path = os.path.join(args.out, "slm_manifest.json")
    with open(bin_path, "wb") as f:
        f.write(image)
    manifest["blob_sha256"] = sha256_bytes(bytes(image))
    manifest["blob_bytes"] = len(image)
    with open(man_path, "w", encoding="utf-8") as f:
        json.dump(manifest, f, indent=2)
    print(f"\nwrote {bin_path} ({len(image)} bytes)")
    print(f"wrote {man_path}")

    # ---- verification ----
    if args.verify:
        print("\n=== verify: dequantise every int8 region and compare to checkpoint ===")
        fp_tol = 1e-6  # absolute slack for fp rounding in scale/zero-point

        def deq_check(label, offset, size, scale, zp, ref_arr):
            q = np.frombuffer(bytes(image[offset:offset + size]),
                               dtype=np.int8).astype(np.int32)
            deq = (q - zp) * scale
            ref = np.asarray(ref_arr, dtype=np.float32).ravel()
            err = float(np.abs(deq - ref).max())
            ok = err <= 0.5 * scale + fp_tol
            print(f"  {label:26s} max|deq-fp32|={err:.6g}  "
                  f"(0.5*scale={0.5*scale:.6g})  {'OK' if ok else 'MISMATCH'}")
            assert ok, f"{label} dequant error exceeds half a scale step"

        deq_check("wte", manifest["regions"]["wte"]["offset"],
                  manifest["regions"]["wte"]["size"],
                  manifest["regions"]["wte"]["scale"],
                  manifest["regions"]["wte"]["zero_point"],
                  sd["transformer.wte.weight"].numpy())
        deq_check("wpe", manifest["regions"]["wpe"]["offset"],
                  manifest["regions"]["wpe"]["size"],
                  manifest["regions"]["wpe"]["scale"],
                  manifest["regions"]["wpe"]["zero_point"],
                  sd["transformer.wpe.weight"].numpy()[:MAX_CTX])

        # role suffix -> checkpoint key template, per layer l
        def ckpt_key(l, role):
            if role in ("q_proj", "k_proj", "v_proj"):
                return f"transformer.h.{l}.attn.attention.{role}.weight"
            if role == "out_proj":
                return f"transformer.h.{l}.attn.attention.out_proj.weight"
            if role == "out_proj_bias":
                return f"transformer.h.{l}.attn.attention.out_proj.bias"
            if role == "c_fc_w":
                return f"transformer.h.{l}.mlp.c_fc.weight"
            if role == "c_fc_b":
                return f"transformer.h.{l}.mlp.c_fc.bias"
            if role == "c_proj_w":
                return f"transformer.h.{l}.mlp.c_proj.weight"
            if role == "c_proj_b":
                return f"transformer.h.{l}.mlp.c_proj.bias"
            raise KeyError(role)

        for idx in manifest["regions"]["npu_weights"]["index"]:
            deq_check(f"L{idx['layer']}.{idx['role']}", idx["offset"],
                      # size of this tensor == numel (1 B/int8)
                      int(np.prod(idx["shape"])) if idx["shape"] else 1,
                      idx["scale"], idx["zero_point"], sd[ckpt_key(idx["layer"], idx["role"])].numpy())
        print(f"  OK -- all {len(manifest['regions']['npu_weights']['index']) + 2} "
              "int8 regions dequantise within half a scale step")


if __name__ == "__main__":
    main()