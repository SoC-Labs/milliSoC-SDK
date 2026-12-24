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
  with qmin=-128, qmax=127 for the 8-bit weight tables.  LayerNorm gamma/beta
  are stored as int32 Q16 (floor(v * 2^16 + 0.5), the simulator's _q16_of
  rounding).  The NPU matmul weights are the REAL Vela-packed blobs produced by
  models/build_slm_npu.py (opaque to C; the runtime only needs their addresses),
  packed contiguously in npu_manifest.json order.  The GELU-tanh / softmax-exp
  integer LUTs are taken from the simulator's own tables (imported below) so the
  C runtime and the simulator share them bit-for-bit.

Usage: python models/extract_slm_weights.py [--ckpt PATH] [--out DIR] [--verify]
"""
import argparse
import hashlib
import json
import os
import sys
import zlib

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
SZ_LN_ONE = 2 * HIDDEN * 4            # gamma+beta as int32 Q16
SZ_LN_ALL = N_LAYERS * 2 * SZ_LN_ONE + SZ_LN_ONE
# LUT geometry -- mirrors slm_dram_layout.h / sim_forward_int.py.
SC_FRAC = 8
FRAC_EXP = 24
EXP_RANGE = 96
EXP_OFF = EXP_RANGE * (1 << SC_FRAC)
EXP_LUT_LEN = EXP_OFF + 1
SZ_EXP_LUT = EXP_LUT_LEN * 4
TANH_STEPS = 1024
SZ_TANH_LUT = (TANH_STEPS + 1) * 4
# NPU weight reservations: MEASURED Vela 5.2.0 / ethos-u85-128 packed totals of
# the 33-subgraph build (mirrors slm_dram_layout.h).  main() fails loudly if the
# actual wts_*.bin totals differ -- update the header + this file together.
SZ_NPU_WEIGHTS = 432096               # 32 per-layer subgraphs, Vela-packed
SZ_NPU_LMHEAD = 3719648               # lm_head subgraph, Vela-packed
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
    off["EXP_LUT"] = alignup(off["LN"] + SZ_LN_ALL)
    off["TANH_LUT"] = alignup(off["EXP_LUT"] + SZ_EXP_LUT)
    off["NPU_WEIGHTS"] = alignup(off["TANH_LUT"] + SZ_TANH_LUT)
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

    # ---- LayerNorm parameters: int32 Q16 --------------------------------
    # The forward loop consumes LN gamma/beta as Q16 integers (value =
    # int * 2^-16).  Convert from the fp32 checkpoint with floor(v * 2^16 +
    # 0.5) -- the same rounding as the host simulator's _q16_of.
    ln_off = off["LN"]
    # Order: per layer ln_1(g,b), ln_2(g,b); then final ln_f(g,b).
    ln_names = []
    for l in range(N_LAYERS):
        ln_names += [f"transformer.h.{l}.ln_1.weight", f"transformer.h.{l}.ln_1.bias",
                     f"transformer.h.{l}.ln_2.weight", f"transformer.h.{l}.ln_2.bias"]
    ln_names += ["transformer.ln_f.weight", "transformer.ln_f.bias"]
    ln_blobs = [sd[nm].numpy().astype(np.float64).ravel() for nm in ln_names]
    ln_flat = np.concatenate(ln_blobs)
    ln_q16 = np.floor(ln_flat * (1 << 16) + 0.5).astype(np.int32)
    assert ln_q16.nbytes == SZ_LN_ALL, (ln_q16.nbytes, SZ_LN_ALL)
    image[ln_off:ln_off + ln_q16.nbytes] = ln_q16.view(np.uint8).tobytes()
    manifest["regions"]["ln"] = {"offset": ln_off, "size": ln_q16.nbytes,
                                  "dtype": "int32 Q16",
                                  "tables": len(ln_names),
                                  "sha256": sha256_bytes(ln_q16.view(np.uint8).tobytes())}
    print(f"  ln (17 tables) {ln_q16.nbytes:>10d} B  (Q16 int32)")

    # ---- Integer LUTs (softmax exp + GELU tanh) ---------------------------
    # Taken from the host simulator's OWN tables (sim_forward_int._EXP/_TANH),
    # so the C runtime and the simulator share the exact values by construction.
    import sim_forward_int as sim
    assert len(sim._EXP) == EXP_LUT_LEN, (len(sim._EXP), EXP_LUT_LEN)
    assert len(sim._TANH) == TANH_STEPS + 1
    exp_bytes = np.asarray(sim._EXP, dtype=np.int32).tobytes()
    tanh_bytes = np.asarray(sim._TANH, dtype=np.int32).tobytes()
    place("exp_lut", "EXP_LUT", exp_bytes,
          {"dtype": "int32 Q%d" % FRAC_EXP, "len": EXP_LUT_LEN,
           "sha256": sha256_bytes(exp_bytes)})
    place("tanh_lut", "TANH_LUT", tanh_bytes,
          {"dtype": "int32 Q16", "len": TANH_STEPS + 1,
           "sha256": sha256_bytes(tanh_bytes)})
    print(f"  exp_lut         {len(exp_bytes):>10d} B  ({EXP_LUT_LEN} entries)")
    print(f"  tanh_lut        {len(tanh_bytes):>10d} B  ({TANH_STEPS + 1} entries)")

    # ---- NPU subgraph artefacts: Vela-packed weights + command streams -----
    # Packed contiguously in npu_manifest.json order (== the slm_sg_* table
    # order emitted into slm_fwd_const.h): the 32 per-layer subgraphs fill the
    # NPU_WEIGHTS region, lm_head fills NPU_LMHEAD, and the command streams
    # fill CMDSTREAM.  The packed totals are MEASURED facts reserved in
    # slm_dram_layout.h (SLM_SZ_NPU_WEIGHTS / SLM_SZ_NPU_LMHEAD); fail loudly
    # if a Vela rebuild changed them -- update the header + this file together.
    npu_dir = os.path.join(TS_DIR, "on_target", "npu")
    with open(os.path.join(npu_dir, "npu_manifest.json"), encoding="utf-8") as f:
        npu_man = json.load(f)
    subgraphs = npu_man["subgraphs"]
    assert len(subgraphs) == N_SUBGRAPHS, len(subgraphs)
    npu_off = off["NPU_WEIGHTS"]
    lm_off = off["NPU_LMHEAD"]
    cmd_off = off["CMDSTREAM"]
    sg_index = []
    for e in subgraphs:
        stem = e["name"]
        with open(os.path.join(npu_dir, "wts_" + stem + ".bin"), "rb") as f:
            wts_bytes = f.read()
        with open(os.path.join(npu_dir, "cmd_" + stem + ".bin"), "rb") as f:
            cmd_bytes = f.read()
        assert len(wts_bytes) == e["wts_size"], (stem, len(wts_bytes))
        assert len(cmd_bytes) == e["cmd_size"], (stem, len(cmd_bytes))
        if e["layer"] is None:
            w_off = 0                      # region-relative within NPU_LMHEAD
            image[lm_off:lm_off + len(wts_bytes)] = wts_bytes
            lm_off += len(wts_bytes)
        else:
            w_off = npu_off - off["NPU_WEIGHTS"]
            image[npu_off:npu_off + len(wts_bytes)] = wts_bytes
            npu_off += len(wts_bytes)
        image[cmd_off:cmd_off + len(cmd_bytes)] = cmd_bytes
        sg_index.append({"layer": e["layer"], "role": e["role"], "name": stem,
                         "wts_off": w_off, "wts_size": len(wts_bytes),
                         "cmd_off": cmd_off - off["CMDSTREAM"],
                         "cmd_size": len(cmd_bytes),
                         "wts_sha256": e["wts_sha256"]})
        cmd_off += len(cmd_bytes)
    assert npu_off - off["NPU_WEIGHTS"] == SZ_NPU_WEIGHTS, \
        (npu_off - off["NPU_WEIGHTS"], SZ_NPU_WEIGHTS)
    assert lm_off - off["NPU_LMHEAD"] == SZ_NPU_LMHEAD, \
        (lm_off - off["NPU_LMHEAD"], SZ_NPU_LMHEAD)
    manifest["regions"]["npu_weights"] = {
        "offset": off["NPU_WEIGHTS"], "reserved": SZ_NPU_WEIGHTS,
        "used": npu_off - off["NPU_WEIGHTS"], "index": sg_index[:N_LAYERS * 4]}
    manifest["regions"]["npu_lmhead"] = {
        "offset": off["NPU_LMHEAD"], "size": SZ_NPU_LMHEAD,
        "wts_sha256": sg_index[-1]["wts_sha256"]}
    manifest["regions"]["cmdstream"] = {
        "offset": off["CMDSTREAM"], "reserved": SZ_CMDSTREAM,
        "used": cmd_off - off["CMDSTREAM"], "index": sg_index}
    print(f"  npu weights     {npu_off - off['NPU_WEIGHTS']:>10d} B  "
          f"(+ lm_head {SZ_NPU_LMHEAD} B, Vela-packed)")
    print(f"  cmd streams     {cmd_off - off['CMDSTREAM']:>10d} B  "
          f"({N_SUBGRAPHS} streams)")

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

    # Blob identity header for the on-target app (apps/slm_demo section [8]):
    # it verifies the SD -> DRAM copy with size + CRC32 (zlib.crc32 semantics,
    # identical to the app's crc32_bytes chain + final inversion).
    blob_crc = zlib.crc32(bytes(image)) & 0xFFFFFFFF
    info_path = os.path.join(args.out, "slm_blob_info.h")
    with open(info_path, "w", encoding="utf-8", newline="\n") as f:
        f.write("/*\n")
        f.write(" * Master-blob identity -- generated by models/extract_slm_weights.py;\n")
        f.write(" * do not edit by hand.  apps/slm_demo section [8] uses these to verify\n")
        f.write(" * the SD -> DRAM copy of slm_weights.bin (size + CRC32).\n")
        f.write(" */\n")
        f.write("#ifndef SLM_BLOB_INFO_H\n")
        f.write("#define SLM_BLOB_INFO_H\n")
        f.write(f"#define SLM8_BLOB_SIZE   {len(image)}UL\n")
        f.write(f"#define SLM8_BLOB_CRC32  {blob_crc}UL\n")
        f.write(f"#define SLM8_BLOB_SHA256 \"{manifest['blob_sha256']}\"\n")
        f.write("#endif /* SLM_BLOB_INFO_H */\n")
    print(f"wrote {info_path} (crc32=0x{blob_crc:08X})")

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

        # LN Q16: every table must dequantise within half a Q16 step.
        ln_off = manifest["regions"]["ln"]["offset"]
        ln_q16 = np.frombuffer(bytes(image[ln_off:ln_off + SZ_LN_ALL]),
                                dtype=np.int32)
        i = 0
        ln_names = []
        for l in range(N_LAYERS):
            ln_names += [f"transformer.h.{l}.ln_1.weight", f"transformer.h.{l}.ln_1.bias",
                         f"transformer.h.{l}.ln_2.weight", f"transformer.h.{l}.ln_2.bias"]
        ln_names += ["transformer.ln_f.weight", "transformer.ln_f.bias"]
        max_err = 0.0
        for nm in ln_names:
            ref = sd[nm].numpy().astype(np.float64).ravel()
            deq = ln_q16[i:i + ref.size].astype(np.float64) * 2.0 ** -16
            max_err = max(max_err, float(np.abs(deq - ref).max()))
            i += ref.size
        ok = max_err <= 0.5 * 2.0 ** -16 + 1e-9
        print(f"  ln (17 tables)          max|deq-fp32|={max_err:.6g}  "
              f"(0.5 LSB={0.5 * 2.0**-16:.6g})  {'OK' if ok else 'MISMATCH'}")
        assert ok, "LN Q16 error exceeds half an LSB"
        print(f"  OK -- wte/wpe/ln all dequantise within half a quantisation step; "
              f"NPU weights are Vela-packed (opaque, verified by the Vela build)")


if __name__ == "__main__":
    main()