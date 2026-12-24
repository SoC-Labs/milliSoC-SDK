#!/usr/bin/env python3
"""FW-LLM-001 Phase 4 -- build the REAL Ethos-U85 matmul subgraphs for
TinyStories-1M and emit every artefact the on-target runtime consumes.

This is the load-bearing producer for the M85 integer forward loop.  It builds
the 33 distinct matmul subgraphs the partition spec (section 4) calls for, with
the REAL checkpoint weights:

    per layer L (0..7):  qkv    64 -> 192    (fused q/k/v, no bias)
                         out    64 -> 64     (+ bias)
                         fc1    64 -> 256    (+ bias)
                         fc2   256 -> 64     (+ bias)
    lm_head:              lm_head 64 -> 50257 (tied wte, no bias)

That is 8*4 + 1 = 33 subgraphs (== SLM_N_SUBGRAPHS in slm_dram_layout.h).

Why per-layer streams (not 5 shared): the earlier probe (24 Dec) showed the
TFLiteConverter per-tensor PTQ bakes each layer's weight scale into the command
stream's requantisation constant, so the streams for different layers differ at
the multiplier bytes.  Forcing one shared stream would require identical weight
scales across layers (flatbuffer surgery + a precision compromise).  Per-layer
streams are correctly quantised and the layout already reserves 33 slots.

Quantisation policy (matches extract_slm_weights.py): per-tensor asymmetric
int8, TFLite convention qmin=-128 / qmax=127, scale=(max-min)/255,
zp=clamp(round(qmin - min/scale)).  The converter is handed the FLOAT weights
and a representative dataset; it assigns the weight + activation quantisation,
which we then EXTRACT back out so the host simulator and the C runtime use
exactly the same constants the NPU uses.

Outputs (under models/tinystories_1m/on_target/npu/):
    cmd_<name>.bin          the 33 Ethos-U85 command streams (QBASE payloads)
    wts_<name>.bin          the 33 Vela-packed weight blobs (BASEP payloads)
    npu_manifest.json       per-subgraph regions/sizes/quant (sim + tooling)
    slm_fwd_const.h          C header: every fixed-point constant the M85 needs

Usage:  python models/build_slm_npu.py [--only qkv,out,fc1,fc2,lm_head]
"""
import argparse
import hashlib
import json
import os
import subprocess
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
TS = os.path.join(HERE, "tinystories_1m")
CKPT = os.path.join(TS, "pytorch_model.bin")
VELA_INI = os.path.join(HERE, "millisoc_vela.ini")
OUT = os.path.join(TS, "on_target", "npu")

# Vela's raw npz cmd_data is the COP1 *driver payload*; the NPU's QBASE wants
# the bare register command stream, so strip the payload wrapper (same routine
# tools/model_to_image.py uses for the flash-image path).
sys.path.insert(0, os.path.join(HERE, os.pardir, "tools"))
from model_to_image import strip_driver_payload  # noqa: E402

os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "3")

# Architecture (mirrors slm_dram_layout.h / config.json).
VOCAB = 50257
HIDDEN = 64
N_LAYERS = 8
N_HEADS = 16
HEAD_DIM = HIDDEN // N_HEADS          # 4
MLP = 256
MAX_CTX = 256

# Per-subgraph input-representative-dataset sigma (rough activation magnitude).
# The converter calibrates the INPUT tensor quant from these; the M85 + sim then
# align to whatever the converter actually chose (extracted below), so these only
# need to be in the right ballpark to avoid clipping.
#
# lm_head is the outlier and MUST be wide: the trained final LayerNorm
# (transformer.ln_f.weight) has gamma mean 3.6 / max 4.1 (every other LN table is
# ~1.1-1.8), so the lm_head input (final-LN output) is ~N(0,3.6) -> ~+/-.10, and
# the logits reach ~+/-.17.  With the N(0,1) rep dataset the converter picked an
# input scale 0.031 / output scale 0.052, which clips the logits at the int8 max:
# the top-5 logits all saturate to identical values -> argmax degenerates -> word
# salad.  A rep sigma of ~4 makes the converter pick input ~0.12 / output ~0.21,
# comfortably inside the coherent window (sweep: lm_head scale >= ~0.1 is fluent).
# The other roles feed off the per-layer LN outputs (~N(0,1.3)) and GELU/attention
# activations, whose converter scales are adequate as-is.
REP_SIGMA = {
    "qkv": 1.0,      # LN1 output ~ N(0,1)
    "out": 0.5,      # attention weighted-sum (bounded by V)
    "fc1": 1.0,      # LN2 output ~ N(0,1)
    "fc2": 0.6,      # GELU(LN2) mostly small-positive
    "lm_head": 4.0,  # final LN output ~ N(0,3.6): ln_f gamma is large (see above)
}


def sha256(b):
    return hashlib.sha256(b).hexdigest()


def asym_quant_i8(arr):
    """Per-tensor asymmetric int8 (TFLite convention), as extract_slm_weights.py."""
    a = np.asarray(arr, dtype=np.float64)
    qmin, qmax = -128, 127
    lo, hi = float(a.min()), float(a.max())
    if hi <= lo:
        scale, zp = 1.0, qmin
    else:
        scale = (hi - lo) / (qmax - qmin)
        zp = int(round(qmin - lo / scale))
        zp = max(qmin, min(qmax, zp))
    q = np.round(a / scale + zp).astype(np.int32)
    q = np.clip(q, qmin, qmax)
    return q, scale, zp


def load_state_dict():
    import torch
    sd = torch.load(CKPT, map_location="cpu")
    if isinstance(sd, dict) and "state_dict" in sd:
        sd = sd["state_dict"]
    return {k: v.numpy().astype(np.float32) for k, v in sd.items()}


def build_fc_tflite(weight, bias, in_dim, out_dim, rep_sigma, rep_n,
                    out_path, seed=1234):
    """Build a standalone full-int8 FC tflite: y = x @ W.T (+ b).

    weight is (out_dim, in_dim) float32 (PyTorch Linear layout); bias (out_dim,)
    or None.  Returns the number of bytes written.
    """
    import tensorflow as tf
    rng = np.random.default_rng(seed)
    W = tf.constant(np.asarray(weight, dtype=np.float32).T)   # (in,out)
    B = None if bias is None else tf.constant(
        np.asarray(bias, dtype=np.float32))

    class FC(tf.Module):
        @tf.function(input_signature=[
            tf.TensorSpec(shape=[1, in_dim], dtype=tf.float32, name="input")])
        def __call__(self, x):
            y = tf.matmul(x, W)
            if B is not None:
                y = y + B
            return y

    m = FC()
    conv = tf.lite.TFLiteConverter.from_concrete_functions(
        [m.__call__.get_concrete_function()], m)

    def rep():
        for _ in range(rep_n):
            x = (rng.normal(0.0, rep_sigma, (1, in_dim))
                 .astype(np.float32))
            yield [x]

    conv.optimizations = [tf.lite.Optimize.DEFAULT]
    conv.representative_dataset = rep
    conv.target_spec.supported_ops = [tf.lite.OpsSet.TFLITE_BUILTINS_INT8]
    conv.inference_input_type = tf.int8
    conv.inference_output_type = tf.int8
    model = conv.convert()
    with open(out_path, "wb") as f:
        f.write(model)
    return len(model)


def run_vela(tflite_path, out_dir):
    cmd = ["vela", tflite_path, "--config", VELA_INI,
           "--accelerator-config", "ethos-u85-128",
           "--system-config", "MilliSoC_U85",
           "--memory-mode", "MilliSoC_Flash",
           "--output-format", "raw", "--output-dir", out_dir]
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=1800)
    except FileNotFoundError:
        return None, "vela not on PATH"
    except subprocess.TimeoutExpired:
        return False, "Vela timed out"
    return r.returncode == 0, (r.stdout or "") + (r.stderr or "")


def extract_tensor_quant(tflite_path):
    """Return {tensor_name: (scale, zero_point, shape)} for int8 tensors, via the
    TFLite interpreter (the same quantisation Vela consumes)."""
    import tensorflow as tf
    interp = tf.lite.Interpreter(model_path=tflite_path)
    interp.allocate_tensors()
    details = interp.get_tensor_details()
    out = {}
    for d in details:
        q = d.get("quantization")
        if q is None:
            continue
        scale, zp = q
        out[d["name"]] = {
            "scale": float(scale), "zero_point": int(zp),
            "shape": [int(x) for x in d.get("shape", [])],
        }
    return out


def find_npz(out_dir, stem):
    for fn in os.listdir(out_dir):
        if fn.startswith(stem) and fn.endswith(".npz"):
            return os.path.join(out_dir, fn)
    return None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--only", default="",
                    help="comma list of roles to build (qkv,out,fc1,fc2,lm_head)")
    ap.add_argument("--rep-n", type=int, default=200,
                    help="representative-dataset samples per subgraph")
    ap.add_argument("--header-only", action="store_true",
                    help="re-emit slm_fwd_const.h from the existing "
                         "npu_manifest.json (no Vela run)")
    args = ap.parse_args()

    if args.header_only:
        man_path = os.path.join(OUT, "npu_manifest.json")
        with open(man_path, encoding="utf-8") as f:
            manifest = json.load(f)
        sd = load_state_dict()
        manifest["wte_scale"], manifest["wte_zero_point"] = \
            asym_quant_i8(sd["transformer.wte.weight"])[1:]
        manifest["wpe_scale"], manifest["wpe_zero_point"] = \
            asym_quant_i8(sd["transformer.wpe.weight"][:MAX_CTX])[1:]
        write_c_header(manifest, os.path.join(OUT, "slm_fwd_const.h"))
        print(f"re-emitted {os.path.join(OUT, 'slm_fwd_const.h')} "
              f"({len(manifest['subgraphs'])} subgraphs)", flush=True)
        return

    if not os.path.exists(CKPT):
        print(f"ERROR: checkpoint not found: {CKPT}", file=sys.stderr)
        print("       run python tools/fetch_tinystories.py first", file=sys.stderr)
        sys.exit(1)

    os.makedirs(OUT, exist_ok=True)
    sd = load_state_dict()

    # wte as a flat (VOCAB, HIDDEN) float array -- the lm_head weight (tied).
    wte = sd["transformer.wte.weight"]
    wte_q, wte_scale, wte_zp = asym_quant_i8(wte)
    # wpe (positional embedding), same per-tensor policy.  The C forward loop
    # embeds positions by dequantising the int8 wpe rows, so it needs these two
    # constants; emitted into slm_fwd_const.h below.
    _wpe_q, wpe_scale, wpe_zp = asym_quant_i8(sd["transformer.wpe.weight"][:MAX_CTX])

    manifest = {
        "vocab": VOCAB, "hidden": HIDDEN, "n_layers": N_LAYERS,
        "n_heads": N_HEADS, "head_dim": HEAD_DIM, "mlp": MLP,
        "max_ctx": MAX_CTX,
        "wte_scale": wte_scale, "wte_zero_point": wte_zp,
        "wpe_scale": wpe_scale, "wpe_zero_point": wpe_zp,
        "subgraphs": [],
    }

    def ckpt_qkv(layer):
        q = sd[f"transformer.h.{layer}.attn.attention.q_proj.weight"]
        k = sd[f"transformer.h.{layer}.attn.attention.k_proj.weight"]
        v = sd[f"transformer.h.{layer}.attn.attention.v_proj.weight"]
        return np.concatenate([q, k, v], axis=0)      # (192, 64)

    def build_one(name, layer, role, weight, bias, in_dim, out_dim):
        stem = f"{name}_L{layer}_{role}" if layer is not None else f"{name}_lm_head"
        tflite_path = os.path.join(OUT, stem + ".tflite")
        sigma = REP_SIGMA[role]
        print(f"\n=== {stem}: {in_dim} -> {out_dim} "
              f"({in_dim * out_dim} MACs) ===", flush=True)
        sz = build_fc_tflite(weight, bias, in_dim, out_dim, sigma,
                             args.rep_n, tflite_path)
        print(f"  tflite: {sz} B", flush=True)

        ok, log = run_vela(tflite_path, OUT)
        if ok is None:
            print(f"  VELA: {log}", flush=True)
            return None
        if not ok:
            print(f"  VELA FAILED:\n{log[-2500:]}", flush=True)
            return None

        npz_path = find_npz(OUT, stem)
        if npz_path is None:
            print("  Vela produced no npz?!", flush=True)
            return None
        with np.load(npz_path, allow_pickle=True) as z:
            payload = np.asarray(z["cmd_data"]).tobytes()
            wts = np.asarray(z["weight_data"]).tobytes()
            regions = {k: int(np.asarray(z[k]).reshape(-1)[0])
                       for k in ("weight_region", "input_region",
                                 "output_region", "scratch_region")
                       if k in z.files and np.asarray(z[k]).size}
            sizes = {k: int(np.asarray(z[k]).reshape(-1)[0])
                     for k in ("scratch_size", "scratch_fast_size")
                     if k in z.files and np.asarray(z[k]).size}
            # Region-relative offsets of the I/O tensors inside the feature-map
            # (scratch) region: the NPU stream reads the IFM at region+input_offset
            # and writes the OFM at region+output_offset.  The M85 must place the
            # quantised input at arena+input_offset and read the output from
            # arena+output_offset (section [8]).
            in_off = int(np.asarray(z["input_offset"]).reshape(-1)[0]) \
                if "input_offset" in z.files and np.asarray(z["input_offset"]).size else 0
            out_off = int(np.asarray(z["output_offset"]).reshape(-1)[0]) \
                if "output_offset" in z.files and np.asarray(z["output_offset"]).size else 0
            in_elem = int(np.asarray(z["input_elem_size"]).reshape(-1)[0]) \
                if "input_elem_size" in z.files and np.asarray(z["input_elem_size"]).size else 1
            out_elem = int(np.asarray(z["output_elem_size"]).reshape(-1)[0]) \
                if "output_elem_size" in z.files and np.asarray(z["output_elem_size"]).size else 1
        sizes["input_size"] = in_dim * in_elem
        sizes["output_size"] = out_dim * out_elem

        # The NPU's QBASE wants the BARE register command stream, not the COP1
        # driver payload Vela wraps it in (feeding the payload verbatim faults
        # the command parser on the "COP1" word).  Strip it here so the master
        # blob carries exactly what the NPU consumes.
        cmd, config_word, id_word = strip_driver_payload(payload)

        cmd_path = os.path.join(OUT, "cmd_" + stem + ".bin")
        wts_path = os.path.join(OUT, "wts_" + stem + ".bin")
        with open(cmd_path, "wb") as f:
            f.write(cmd)
        with open(wts_path, "wb") as f:
            f.write(wts)

        tq = extract_tensor_quant(tflite_path)
        # Identify input / output tensor quant by shape.
        in_q = out_q = None
        for tname, info in tq.items():
            shp = info["shape"]
            if len(shp) == 2 and shp[0] == 1 and shp[1] == in_dim and in_q is None:
                in_q = info
            elif len(shp) == 2 and shp[0] == 1 and shp[1] == out_dim:
                out_q = info
        entry = {
            "name": stem, "layer": layer, "role": role,
            "in_dim": in_dim, "out_dim": out_dim,
            "macs": in_dim * out_dim,
            "cmd_size": len(cmd), "cmd_sha256": sha256(cmd),
            "wts_size": len(wts), "wts_sha256": sha256(wts),
            "input_offset": in_off, "output_offset": out_off,
            "regions": regions, "sizes": sizes,
            "input_quant": in_q, "output_quant": out_q,
        }
        manifest["subgraphs"].append(entry)
        print(f"  cmd {len(cmd)} B  wts {len(wts)} B  regions={regions}",
              flush=True)
        if in_q:
            print(f"  input  scale={in_q['scale']:.6g} zp={in_q['zero_point']}",
                  flush=True)
        if out_q:
            print(f"  output scale={out_q['scale']:.6g} zp={out_q['zero_point']}",
                  flush=True)
        return entry

    want = set(args.only.split(",")) if args.only else None

    def build_layer(role, layer):
        if want and role not in want:
            return
        if role == "qkv":
            W = ckpt_qkv(layer)
            build_one("qkv", layer, role, W, None, HIDDEN, 3 * HIDDEN)
        elif role == "out":
            W = sd[f"transformer.h.{layer}.attn.attention.out_proj.weight"]
            b = sd[f"transformer.h.{layer}.attn.attention.out_proj.bias"]
            build_one("o", layer, role, W, b, HIDDEN, HIDDEN)
        elif role == "fc1":
            W = sd[f"transformer.h.{layer}.mlp.c_fc.weight"]
            b = sd[f"transformer.h.{layer}.mlp.c_fc.bias"]
            build_one("fc1", layer, role, W, b, HIDDEN, MLP)
        elif role == "fc2":
            W = sd[f"transformer.h.{layer}.mlp.c_proj.weight"]
            b = sd[f"transformer.h.{layer}.mlp.c_proj.bias"]
            build_one("fc2", layer, role, W, b, MLP, HIDDEN)

    for layer in range(N_LAYERS):
        for role in ("qkv", "out", "fc1", "fc2"):
            build_layer(role, layer)

    if want is None or "lm_head" in want:
        build_one("lm_head", None, "lm_head", wte, None, HIDDEN, VOCAB)

    # ---- write manifest + C header -------------------------------------
    man_path = os.path.join(OUT, "npu_manifest.json")
    with open(man_path, "w", encoding="utf-8") as f:
        json.dump(manifest, f, indent=1,
                  default=lambda o: int(o) if isinstance(o, np.integer)
                  else float(o) if isinstance(o, np.floating) else str(o))
    print(f"\nwrote {man_path}", flush=True)

    write_c_header(manifest, os.path.join(OUT, "slm_fwd_const.h"))
    print(f"wrote {os.path.join(OUT, 'slm_fwd_const.h')}", flush=True)

    # ---- budget cross-check --------------------------------------------
    tot_cmd = sum(e["cmd_size"] for e in manifest["subgraphs"])
    tot_wts = sum(e["wts_size"] for e in manifest["subgraphs"])
    perlayer_wts = sum(e["wts_size"] for e in manifest["subgraphs"]
                       if e["layer"] is not None)
    lmhead_wts = sum(e["wts_size"] for e in manifest["subgraphs"]
                     if e["layer"] is None)
    print(f"\n{len(manifest['subgraphs'])} subgraphs: "
          f"cmd {tot_cmd} B, weights {tot_wts} B", flush=True)
    print(f"  per-layer weights {perlayer_wts} B, lm_head weights "
          f"{lmhead_wts} B -- if these changed, update SLM_SZ_NPU_WEIGHTS / "
          f"SLM_SZ_NPU_LMHEAD in slm_dram_layout.h and re-run "
          f"extract_slm_weights.py", flush=True)


def write_c_header(manifest, path):
    """Emit every fixed-point constant the M85 forward loop needs.

    Fixed-point conventions (must match the C and the simulator exactly):
      * activations: Q16 (value = int * 2**-16)
      * boundary Q16->int8 quantise: q = clamp(rshift_round(x*QIN_NUM, 32)+zp)
        where QIN_NUM = round(2**16 / scale)  (i.e. x/scale with scale=Q16 units)
      * boundary int8->Q16 dequantise: y = rshift_round((q-zp)*QOUT_NUM, 16)
        where QOUT_NUM = round(scale * 2**32)

    Also emits the per-subgraph tables the platform layer wires into slm_fwd_t:
    absolute DRAM addresses of each subgraph's Vela-packed weights and command
    stream (the master blob is mapped at DRAM_BASE, laid out per
    slm_dram_layout.h), sizes, dims and the boundary/MS/SV arrays.  Subgraph
    index order == manifest order == slm_fwd.c's L*4 + {qkv,out,fc1,fc2},
    lm_head last.
    """
    def fx(scale, num_bits):
        return int(round(scale * (1 << num_bits)))

    lines = []
    w = lines.append
    w("/* Generated by models/build_slm_npu.py -- do not edit by hand. */")
    w("#ifndef SLM_FWD_CONST_H")
    w("#define SLM_FWD_CONST_H")
    w("")
    w("#include <stdint.h>")
    w("#include \"slm_dram_layout.h\"")
    w("")
    w("/* --- fixed-point helpers (Q-constants are plain integers) --------- */")
    w("#define SLM_FRAC            16")
    w("#define SLM_Q16             (1 << SLM_FRAC)")
    w("")
    w("/* LayerNorm eps 1e-5 as a Q32 integer (added to var in Q32 domain). */")
    w("#define SLM_LN_EPS_Q32      %d" % fx(1e-5, 32))
    w("")
    w("/* GELU tanh-approx coefficients, Q16: C1=sqrt(2/pi), C2=C1*0.044715. */")
    c1 = 0.7978845608028654
    c2 = c1 * 0.044715
    w("#define SLM_GELU_C1_Q16     %d" % int(round(c1 * (1 << 16))))
    w("#define SLM_GELU_C2_Q16     %d" % int(round(c2 * (1 << 16))))
    w("")
    w("/* Embedding dequant (wte/wpe int8 -> Q16): q16 = rshift_round((q-zp)*QOUT,16)")
    w(" * with QOUT = round(scale * 2^32).  The M85 dequantises each gathered wte row")
    w(" * and each wpe row with these; the host simulator uses the identical integers. */")
    w("#define SLM_WTE_QOUT    %dLL" % int(round(manifest["wte_scale"] * (1 << 32))))
    w("#define SLM_WTE_ZP      %d" % int(manifest["wte_zero_point"]))
    w("#define SLM_WPE_QOUT    %dLL" % int(round(manifest["wpe_scale"] * (1 << 32))))
    w("#define SLM_WPE_ZP      %d" % int(manifest["wpe_zero_point"]))
    w("")
    w("/* Per-layer attention constants, derived from each layer's qkv OUTPUT scale")
    w(" * s_out (the int8 scale of the fused q/k/v tensor the NPU emits):")
    w(" *   MS_L<n> = round(s_out^2 * 2^24)   score_q8 = rshift_round(dot*MS, 16)")
    w(" *   SV_L<n> = round(s_out * 2^16)     V_q16    = (v_int8 - zp) * SV_L<n>")
    w(" * Computed from the FLOAT scale with the same rounding as the host")
    w(" * simulator (sim_forward_int.Runtime), so C and sim stay bit-exact. */")
    qkv_sout = {}
    for e in manifest["subgraphs"]:
        if e["role"] == "qkv":
            oq = e.get("output_quant") or {}
            qkv_sout[e["layer"]] = float(oq.get("scale", 0.0))
    ms_arr, sv_arr = [], []
    for L in range(N_LAYERS):
        s_out = qkv_sout.get(L, 0.0)
        ms = int(round(s_out * s_out * (1 << 24)))
        sv = int(round(s_out * (1 << 16)))
        w("#define SLM_MS_L%-2d          %dLL" % (L, ms))
        w("#define SLM_SV_L%-2d           %d" % (L, sv))
        ms_arr.append(ms)
        sv_arr.append(sv)
    w("")
    w("/* Per-subgraph boundary quant constants (index order == manifest). */")
    bnd_qin, bnd_zin, bnd_qout, bnd_zout = [], [], [], []
    sg_wts_addr, sg_wts_size, sg_cmd_addr, sg_cmd_size = [], [], [], []
    sg_in_dim, sg_out_dim = [], []
    sg_in_off, sg_out_off = [], []
    sg_w_reg, sg_in_reg, sg_out_reg, sg_scr_reg = [], [], [], []
    sg_scratch = []
    wts_cum = 0          # running offset within the NPU_WEIGHTS region
    lmhead_cum = 0       # running offset within the NPU_LMHEAD region
    cmd_cum = 0          # running offset within the CMDSTREAM region
    for i, e in enumerate(manifest["subgraphs"]):
        stem = e["name"]
        iq = e.get("input_quant") or {}
        oq = e.get("output_quant") or {}
        s_in = iq.get("scale", 0.0)
        z_in = iq.get("zero_point", 0)
        s_out = oq.get("scale", 0.0)
        z_out = oq.get("zero_point", 0)
        # Q16->int8 : q = round(x_q16 * 2^-16 / scale) + zp
        #   => multiplier round(2^16/scale) at shift 32  (x*round(2^16/scale)>>32)
        qin_num = int(round((1 << 16) / s_in)) if s_in > 0 else 0
        # int8->Q16 : y = round((q-zp) * scale * 2^16) => round(scale*2^32)>>16
        qout_num = fx(s_out, 32)
        w("#define SLM_%s_QIN_NUM   %dLL" % (stem.upper(), qin_num))
        w("#define SLM_%s_ZP_IN      %d" % (stem.upper(), z_in))
        w("#define SLM_%s_QOUT_NUM  %dLL" % (stem.upper(), qout_num))
        w("#define SLM_%s_ZP_OUT     %d" % (stem.upper(), z_out))
        bnd_qin.append(qin_num)
        bnd_zin.append(int(z_in))
        bnd_qout.append(qout_num)
        bnd_zout.append(int(z_out))
        # Absolute DRAM addresses of this subgraph's Vela-packed weights and
        # command stream, as C expressions against slm_dram_layout.h (the master
        # blob maps at DRAM_BASE; the extractor packs the weight blobs
        # contiguously in manifest order: the 32 per-layer subgraphs fill
        # SLM_OFF_NPU_WEIGHTS, lm_head fills SLM_OFF_NPU_LMHEAD, and the
        # command streams fill SLM_OFF_CMDSTREAM).
        if e["layer"] is None:
            wts_addr = "SLM_ABS(SLM_OFF_NPU_LMHEAD) + %d" % lmhead_cum
            lmhead_cum += e["wts_size"]
        else:
            wts_addr = "SLM_ABS(SLM_OFF_NPU_WEIGHTS) + %d" % wts_cum
            wts_cum += e["wts_size"]
        cmd_addr = "SLM_ABS(SLM_OFF_CMDSTREAM) + %d" % cmd_cum
        cmd_cum += e["cmd_size"]
        sg_wts_addr.append(wts_addr)
        sg_wts_size.append(e["wts_size"])
        sg_cmd_addr.append(cmd_addr)
        sg_cmd_size.append(e["cmd_size"])
        sg_in_dim.append(e["in_dim"])
        sg_out_dim.append(e["out_dim"])
        sg_in_off.append(int(e.get("input_offset", 0)))
        sg_out_off.append(int(e.get("output_offset", 0)))
        regs = e.get("regions") or {}
        sg_w_reg.append(int(regs.get("weight_region", 0)))
        sg_in_reg.append(int(regs.get("input_region", 0)))
        sg_out_reg.append(int(regs.get("output_region", 0)))
        sg_scr_reg.append(int(regs.get("scratch_region", 0)))
        sg_scratch.append(int((e.get("sizes") or {}).get("scratch_size", 0)))

    def emit_array(name, ctype, values):
        w("static const %s %s[%d] = {" % (ctype, name, len(values)))
        for j in range(0, len(values), 8):
            w("    " + ", ".join(str(v) for v in values[j:j + 8]) + ",")
        w("};")

    w("")
    w("/* Per-subgraph tables (index order == npu_manifest.json == the order")
    w(" * models/extract_slm_weights.py packs the master blob).  Addresses are")
    w(" * absolute (DRAM_BASE + layout offset). */")
    emit_array("slm_bnd_qin", "int64_t", bnd_qin)
    emit_array("slm_bnd_zp_in", "int32_t", bnd_zin)
    emit_array("slm_bnd_qout", "int64_t", bnd_qout)
    emit_array("slm_bnd_zp_out", "int32_t", bnd_zout)
    emit_array("slm_sg_wts_addr", "uint32_t", sg_wts_addr)
    emit_array("slm_sg_wts_size", "uint32_t", sg_wts_size)
    emit_array("slm_sg_cmd_addr", "uint32_t", sg_cmd_addr)
    emit_array("slm_sg_cmd_size", "uint32_t", sg_cmd_size)
    emit_array("slm_sg_in_dim", "uint32_t", sg_in_dim)
    emit_array("slm_sg_out_dim", "uint32_t", sg_out_dim)
    emit_array("slm_sg_in_offset", "uint32_t", sg_in_off)
    emit_array("slm_sg_out_offset", "uint32_t", sg_out_off)
    emit_array("slm_sg_wts_region", "uint32_t", sg_w_reg)
    emit_array("slm_sg_fm_in_region", "uint32_t", sg_in_reg)
    emit_array("slm_sg_fm_out_region", "uint32_t", sg_out_reg)
    emit_array("slm_sg_scratch_region", "uint32_t", sg_scr_reg)
    emit_array("slm_sg_scratch_size", "uint32_t", sg_scratch)
    emit_array("slm_ms_arr", "int64_t", ms_arr)
    emit_array("slm_sv_arr", "int64_t", sv_arr)
    w("")
    w("#endif /* SLM_FWD_CONST_H */")
    with open(path, "w", encoding="utf-8") as f:
        f.write("\n".join(lines) + "\n")


if __name__ == "__main__":
    main()