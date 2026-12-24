#!/usr/bin/env python3
"""FW-LLM-001 Phase 4 -- host-side INTEGER forward simulation of the M85 runtime.

This is the bit-exact reference for the C forward loop (libs/common/slm/slm_fwd.c):
every M85-side op here is pure integer arithmetic with the SAME fixed-point
constants and rounding the C uses, so the on-target C trajectory should reproduce
this one token-for-token (up to the NPU's own int32-accumulate rounding, which is
<= 1-2 LSB and dominated by greedy-chaos divergence anyway).

The M85 has NO FPU.  Every activation lives in a fixed-point integer domain:

  * Canonical activation format: Q16 (value = int * 2**-16).
  * LayerNorm: mean/var by rounding shifts; 1/sqrt(var+eps) by integer
    Newton-Raphson isqrt + one rounded division (scalar, once per LN call).
  * GELU tanh: integer arg (Q16 coefficients) + a clamped LUT with Q16 interpolation.
  * Attention scores: int8 q.k^T in int64, scaled to Q8 integers by a per-layer
    fixed-point multiplier; softmax exp via an exact integer LUT.
  * Attention weighted-sum: V cached as Q16 integers; attn = round_div(sum e*V, den).
  * NPU matmul boundaries (QKV/O/FC1/FC2/lm_head): int8 per-tensor, loaded from
    the compiled tflites (models/build_slm_npu.py -> npu_manifest.json); the
    Q16<->int8 conversion uses fixed-point multipliers (qin/qout) shared with the C.

Attention scores stay HIGH PRECISION on the M85 (int8 q.k^T in int64 -> Q8), which
is the whole point of the partition (models/tinystories_1m_partition_spec.md 2.1):
per-tensor int8 on the scores tensor collapses them; here they never leave integer.

Usage:  python models/sim_forward_int.py [--tokens N] [--check-ops]
"""
import argparse
import json
import os
import re
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
TS_DIR = os.path.join(HERE, "tinystories_1m")
ON_TARGET = os.path.join(TS_DIR, "on_target")
NPU_DIR = os.path.join(ON_TARGET, "npu")
VECTORS_H = os.path.join(HERE, "vectors", "tinystories_1m_dynamic.h")

VOCAB = 50257
HIDDEN = 64
N_LAYERS = 8
N_HEADS = 16
HEAD_DIM = HIDDEN // N_HEADS          # 4
MLP = 256
MAX_CTX = 256
LN_EPS = 1e-5

FRAC = 16
Q16 = 1 << FRAC


# ---------------------------------------------------------------------------
# Integer primitives (THE rounding semantics the C mirrors)
# ---------------------------------------------------------------------------
def rshift_round(v, shift):
    """Round-half-up arithmetic right shift: floor(v/2**shift + 0.5)."""
    v = np.asarray(v, dtype=np.int64)
    if shift == 0:
        return v
    return (v + (1 << (shift - 1))) >> np.int64(shift)


def isqrt_floor(n):
    n = int(n)
    if n <= 0:
        return 0
    y = 1 << ((n.bit_length() + 1) // 2)
    while True:
        yn = (y + n // y) // 2
        if yn >= y:
            break
        y = yn
    return y


def round_div(a, b):
    return (2 * int(a) + int(b)) // (2 * int(b))


# ---------------------------------------------------------------------------
# LUTs
# ---------------------------------------------------------------------------
FRAC_EXP = 24                 # softmax exp fixed point: 1.0 == 2**24
SC_FRAC = 8                   # score fixed point: M85 stores scores as Q8 ints
EXP_RANGE = 96                # true score diff beyond -96 has exp < 1 LSB -> 0
_EXP_OFF = EXP_RANGE * (1 << SC_FRAC)
_EXP = np.array([round(np.exp(((i - _EXP_OFF) * 2.0 ** -SC_FRAC)) * (1 << FRAC_EXP))
                 for i in range(_EXP_OFF + 1)], dtype=np.int64)

TANH_A = 8.0
TANH_STEPS = 1024
_tanh_axis = np.linspace(-TANH_A, TANH_A, TANH_STEPS + 1)
_TANH = np.round(np.tanh(_tanh_axis) * Q16).astype(np.int64)

# GELU tanh-approx coefficients, Q16 (mirror slm_fwd_const.h SLM_GELU_C*_Q16).
GELU_C1_Q16 = int(round(np.sqrt(2.0 / np.pi) * Q16))
GELU_C2_Q16 = int(round(np.sqrt(2.0 / np.pi) * 0.044715 * Q16))
# GELU cubic-term input clamp: |x| <= 2**20 (Q16) keeps x**3 within int64.
# GELU is ~identity for |x|>16 (tanh saturates) so the clamp is benign; the
# linear term is left unclamped so large-x identity behaviour is preserved.
GELU_CLAMP = 1 << 20


def exp_lut(d_q):
    """exp(true_d) as Q(FRAC_EXP); d_q is the Q(SC_FRAC) score diff (<=0)."""
    d_q = np.asarray(d_q, dtype=np.int64)
    idx = np.clip(d_q + _EXP_OFF, 0, _EXP_OFF)
    return _EXP[idx]


def tanh_lut_q16(arg):
    """FLOAT reference tanh LUT (op-fidelity check only)."""
    arg = np.clip(np.asarray(arg, dtype=np.float64), -TANH_A, TANH_A)
    pos = (arg + TANH_A) / (2.0 * TANH_A) * TANH_STEPS
    lo = np.clip(np.floor(pos).astype(np.int64), 0, TANH_STEPS - 1)
    frac = np.round((pos - lo) * Q16).astype(np.int64)
    a = _TANH[lo]
    b = _TANH[lo + 1]
    return a + rshift_round((b - a) * frac, FRAC)


def tanh_lut_q16_int(arg_q16):
    """INTEGER tanh LUT -- THE op the C mirrors bit-for-bit.

    arg_q16 is Q16.  LUT position in Q16 is pos_q16 = (arg_q16 << 6) + 2**25;
    lo = pos_q16 >> 16, frac = pos_q16 & 0xFFFF; Q16 linear interpolation."""
    a = np.clip(np.asarray(arg_q16, dtype=np.int64), -(1 << 19), (1 << 19))
    pos_q16 = (a << 6) + (1 << 25)
    lo = np.clip(pos_q16 >> 16, 0, TANH_STEPS - 1)
    frac = pos_q16 & ((1 << 16) - 1)
    tlo = _TANH[lo]
    thi = _TANH[lo + 1]
    return tlo + rshift_round((thi - tlo) * frac, FRAC)


def gelu_q16_int(x):
    """INTEGER gelu_new (tanh approx) -- THE op the C mirrors bit-for-bit."""
    x = np.asarray(x, dtype=np.int64)
    lin = rshift_round(x * GELU_C1_Q16, FRAC)
    xc = np.clip(x, -GELU_CLAMP, GELU_CLAMP)
    x3 = xc * xc * xc
    cub = rshift_round(rshift_round(x3, 32) * GELU_C2_Q16, FRAC)
    arg = lin + cub
    t = tanh_lut_q16_int(arg)
    return rshift_round(rshift_round(x, 1) * (Q16 + t), FRAC)


def gelu_q16(x):
    """FLOAT-reference GELU (op-fidelity check only)."""
    x = np.asarray(x, dtype=np.int64)
    xf = x.astype(np.float64) * 2.0 ** -FRAC
    arg = np.sqrt(2.0 / np.pi) * (xf + 0.044715 * xf ** 3)
    t = tanh_lut_q16(arg)
    return rshift_round(rshift_round(x, 1) * (Q16 + t), FRAC)


# ---------------------------------------------------------------------------
# Fixed-point boundary conversion (THE Q16 <-> int8 ops the C mirrors)
# ---------------------------------------------------------------------------
def qin_num_for(scale):
    """Q16 -> int8 multiplier: q = clamp(rshift_round(x_q16*qin, 32)+zp)."""
    return int(round((1 << 16) / scale)) if scale > 0 else 0


def qout_num_for(scale):
    """int8 -> Q16 multiplier: y = rshift_round((q-zp)*qout, 16)."""
    return int(round(scale * (1 << 32)))


def quant_q16_to_i8(x_q16, qin, zp):
    q = rshift_round(np.asarray(x_q16, dtype=np.int64) * qin, 32) + zp
    return np.clip(q, -128, 127).astype(np.int64)


def dequant_i8_to_q16(q, qout, zp):
    return rshift_round((np.asarray(q, dtype=np.int64) - zp) * qout, FRAC)


# ---------------------------------------------------------------------------
# Weights (M85-side tables: wte/wpe/LN + the int8 NPU matmul weights)
# ---------------------------------------------------------------------------
class Weights:
    def __init__(self, blob_path, manifest_path, ckpt_path=None):
        with open(blob_path, "rb") as f:
            self.blob = np.frombuffer(f.read(), dtype=np.uint8)
        with open(manifest_path, encoding="utf-8") as f:
            self.man = json.load(f)
        self.regions = self.man["regions"]
        self._sd = None
        if ckpt_path:
            import torch
            sd = torch.load(ckpt_path, map_location="cpu")
            if isinstance(sd, dict) and "state_dict" in sd and isinstance(sd["state_dict"], dict):
                sd = sd["state_dict"]
            self._sd = {k: v.numpy().astype(np.float32) for k, v in sd.items()}

    def _sl(self, off, size):
        return self.blob[off:off + size].view(np.int8).copy()

    def wte(self):
        r = self.regions["wte"]
        return (self._sl(r["offset"], r["size"]).reshape(VOCAB, HIDDEN).astype(np.int32),
                r["scale"], r["zero_point"])

    def wpe(self):
        r = self.regions["wpe"]
        return (self._sl(r["offset"], r["size"]).reshape(MAX_CTX, HIDDEN).astype(np.int32),
                r["scale"], r["zero_point"])

    def ln_params(self):
        """17 (gamma, beta) pairs as int64 Q16 -- the blob stores them exactly
        that way (extract_slm_weights.py converts with floor(v*2^16+0.5))."""
        r = self.regions["ln"]
        flat = self.blob[r["offset"]:r["offset"] + r["size"]].view(np.int32)
        out = []
        i = 0
        for _ in range(N_LAYERS * 2):
            out.append((flat[i:i + HIDDEN].astype(np.int64),
                        flat[i + HIDDEN:i + 2 * HIDDEN].astype(np.int64)))
            i += 2 * HIDDEN
        out.append((flat[i:i + HIDDEN].astype(np.int64),
                    flat[i + HIDDEN:i + 2 * HIDDEN].astype(np.int64)))
        return out

    @staticmethod
    def _ckpt_key(layer, role):
        """Checkpoint key for an NPU matmul weight the simulator models."""
        if role in ("q_proj", "k_proj", "v_proj"):
            return f"transformer.h.{layer}.attn.attention.{role}.weight"
        if role == "out_proj":
            return f"transformer.h.{layer}.attn.attention.out_proj.weight"
        if role == "out_proj_bias":
            return f"transformer.h.{layer}.attn.attention.out_proj.bias"
        if role == "c_fc_w":
            return f"transformer.h.{layer}.mlp.c_fc.weight"
        if role == "c_fc_b":
            return f"transformer.h.{layer}.mlp.c_fc.bias"
        if role == "c_proj_w":
            return f"transformer.h.{layer}.mlp.c_proj.weight"
        if role == "c_proj_b":
            return f"transformer.h.{layer}.mlp.c_proj.bias"
        raise KeyError(role)

    def npu_weight(self, layer, role):
        """Per-tensor int8 quantisation of the checkpoint weight an NPU subgraph
        consumes.  The master blob holds the REAL Vela-packed weights (opaque);
        the simulator models the matmul in float from the same quantisation
        policy the TFLiteConverter applies, so (q, scale, zp) here equals what
        the NPU sees (up to the converter's own PTQ choices, <= 1 LSB)."""
        if self._sd is None:
            raise RuntimeError("npu_weight() needs a checkpoint (pass ckpt_path)")
        from build_slm_npu import asym_quant_i8
        arr = self._sd[self._ckpt_key(layer, role)]
        q, scale, zp = asym_quant_i8(arr)
        return q.astype(np.int32).reshape(arr.shape), scale, zp


# ---------------------------------------------------------------------------
# NPU quantisation loader (the boundaries Vela/TFLiteConverter baked in)
# ---------------------------------------------------------------------------
class NpuQuant:
    """Per-subgraph int8 boundary constants from npu_manifest.json, keyed by
    (layer, role); layer is 0..7 for per-layer matmuls, None for lm_head.

      qin  = round(2**16 / scale_in)   Q16 -> int8  (q = x*qin >> 32 + zp_in)
      zp_in                                    input zero point
      qout = round(scale_out * 2**32) int8 -> Q16  (y = (q-zp)*qout >> 16)
      zp_out                                   output zero point
      s_out                                   output scale (float, for scores)
    """

    def __init__(self, manifest_path):
        with open(manifest_path, encoding="utf-8") as f:
            m = json.load(f)
        # Debug overrides (hypothesis testing without rebuilding the tflites):
        #   SLM_IN_SCALE   forces every input scale  (0 = use manifest)
        #   SLM_OUT_SCALE  forces every output scale (0 = use manifest)
        #   SLM_LM_SCALE   forces the lm_head input AND output scale (0 = off)
        wide_in = float(os.environ.get("SLM_IN_SCALE", "0"))
        wide_out = float(os.environ.get("SLM_OUT_SCALE", "0"))
        lm_scale = float(os.environ.get("SLM_LM_SCALE", "0"))
        self.by_lr = {}
        for e in m["subgraphs"]:
            layer = e["layer"]
            role = e["role"]
            iq = e.get("input_quant") or {}
            oq = e.get("output_quant") or {}
            s_in = float(iq.get("scale", 0.0))
            s_out = float(oq.get("scale", 0.0))
            if wide_in > 0:
                s_in = wide_in
            if wide_out > 0:
                s_out = wide_out
            if lm_scale > 0 and role == "lm_head":
                s_in = lm_scale
                s_out = lm_scale
            self.by_lr[(layer, role)] = {
                "qin": qin_num_for(s_in), "zp_in": int(iq.get("zero_point", 0)),
                "qout": qout_num_for(s_out), "zp_out": int(oq.get("zero_point", 0)),
                "s_out": s_out,
            }

    def get(self, layer, role):
        return self.by_lr[(layer, role)]


# ---------------------------------------------------------------------------
# M85 integer ops
# ---------------------------------------------------------------------------
def ln_q16(x_q16, gamma_q16, beta_q16, eps_int):
    x = np.asarray(x_q16, dtype=np.int64)
    mean = rshift_round(int(x.sum()), 6)
    dx = x - mean
    ss = int((dx * dx).sum())
    var_int = rshift_round(ss, 6)
    V = var_int + eps_int
    s = isqrt_floor(V)
    inv = round_div(1 << 32, s) if s > 0 else 0
    norm = rshift_round(dx * inv, FRAC)
    return rshift_round(norm * gamma_q16, FRAC) + beta_q16


def softmax_e_int(scores):
    """Integer softmax numerator e_j = exp(score_j - max), Q(FRAC_EXP)."""
    s = np.asarray(scores, dtype=np.int64)
    return exp_lut(s - int(s.max()))


# ---------------------------------------------------------------------------
# The runtime (pure-integer M85 ops)
# ---------------------------------------------------------------------------
class Runtime:
    def __init__(self, W, Q, eps_int):
        self.W = W
        self.Q = Q
        self.eps_int = eps_int
        # LN gamma/beta arrive as Q16 integers straight from the blob (the
        # extractor converts them with the same floor(v*2^16+0.5) rounding).
        self.ln = W.ln_params()
        # Embedding tables dequantised to Q16 with the SAME integer dequant the
        # M85 uses (rshift_round((q-zp)*qout, 16)); qout = round(scale*2**32).
        wte_q, s, zp = W.wte()
        self.wte_q16 = dequant_i8_to_q16(wte_q, qout_num_for(s), zp)  # [V,64]
        wpe_q, s, zp = W.wpe()
        self.wpe_q16 = dequant_i8_to_q16(wpe_q, qout_num_for(s), zp)  # [ctx,64]
        # Per-layer attention constants from the qkv OUTPUT scale:
        #   MS     = round(s^2 * 2**24)  score_q8 = dot*MS >> 16
        #   Sv_fix = round(s * 2**16)    V_q16 = (v-zp)*Sv_fix
        self.MS = []
        self.Sv = []
        self.qkv_zp = []
        for layer in range(N_LAYERS):
            s_out = self.Q.get(layer, "qkv")["s_out"]
            self.MS.append(int(round(s_out * s_out * (1 << 24))))
            self.Sv.append(int(round(s_out * (1 << 16))))
            self.qkv_zp.append(self.Q.get(layer, "qkv")["zp_out"])
        self.reset()

    def reset(self):
        self.pos = 0
        self.K = np.zeros((N_LAYERS, MAX_CTX, HIDDEN), dtype=np.int8)
        self.V = np.zeros((N_LAYERS, MAX_CTX, HIDDEN), dtype=np.int64)

    def _fc(self, x_q16, layer, role, w_role, b_role):
        """Model one NPU FC with integer boundaries: Q16 in -> int8 (in boundary)
        -> exact matmul of dequantised weights (+bias) -> int8 (out boundary) ->
        Q16.  Returns Q16 (what the M85 sees after dequant)."""
        bd = self.Q.get(layer, role)
        qin, zp_in, qout, zp_out = bd["qin"], bd["zp_in"], bd["qout"], bd["zp_out"]
        x_q = quant_q16_to_i8(x_q16, qin, zp_in)
        scale_in = ((1 << 16) / qin) if qin else 1.0
        x_real = (x_q.astype(np.float64) - zp_in) * scale_in
        if layer is None:                       # lm_head: tied wte, no bias
            w, ws, wz = self.W.wte()
            b = None
        else:
            w, ws, wz = self.W.npu_weight(layer, w_role)
            b = self.W.npu_weight(layer, b_role) if b_role else None
        w_real = (w.astype(np.float64) - wz) * ws
        y = x_real @ w_real.T
        if b is not None:
            bq, bs, bz = b
            y = y + (bq.astype(np.float64) - bz) * bs
        scale_out = (qout / (1 << 32)) if qout else 1.0
        q = np.round(y.astype(np.float64) / scale_out).astype(np.int64) + zp_out
        q = np.clip(q, -128, 127)
        return dequant_i8_to_q16(q, qout, zp_out)

    def _qkv(self, x_q16, layer):
        """Fused qkv 64->192, per-block weight scales.  Q16 in -> int8 [192]."""
        bd = self.Q.get(layer, "qkv")
        qin, zp_in, qout, zp_out = bd["qin"], bd["zp_in"], bd["qout"], bd["zp_out"]
        x_q = quant_q16_to_i8(x_q16, qin, zp_in)
        scale_in = ((1 << 16) / qin) if qin else 1.0
        x_real = (x_q.astype(np.float64) - zp_in) * scale_in
        qkv_real = np.empty(3 * HIDDEN, dtype=np.float64)
        for i, role in enumerate(("q_proj", "k_proj", "v_proj")):
            w, ws, wz = self.W.npu_weight(layer, role)
            w_real = (w.astype(np.float64) - wz) * ws
            qkv_real[i * HIDDEN:(i + 1) * HIDDEN] = x_real @ w_real.T
        scale_out = (qout / (1 << 32)) if qout else 1.0
        q = np.round(qkv_real / scale_out).astype(np.int64) + zp_out
        return np.clip(q, -128, 127)

    def step(self, token_id):
        pos = self.pos
        x = self.wte_q16[token_id] + self.wpe_q16[pos]        # Q16 [64]

        for layer in range(N_LAYERS):
            g1, b1 = self.ln[layer * 2]
            h = ln_q16(x, g1, b1, self.eps_int)                # Q16
            qkv_q = self._qkv(h, layer)                         # int8 [192]
            zp = self.qkv_zp[layer]
            q = qkv_q[0:HIDDEN]
            k = qkv_q[HIDDEN:2 * HIDDEN]
            v = qkv_q[2 * HIDDEN:3 * HIDDEN]
            self.K[layer, pos] = k.astype(np.int8)
            self.V[layer, pos] = (v.astype(np.int64) - zp) * self.Sv[layer]
            # ---- attention: int8 scores -> Q8, integer softmax, Q16 weighted sum ----
            MS = self.MS[layer]
            attn_q16 = np.zeros((N_HEADS, HEAD_DIM), dtype=np.int64)
            for hh in range(N_HEADS):
                qh = q[hh * HEAD_DIM:(hh + 1) * HEAD_DIM].astype(np.int64) - zp
                Kc = self.K[layer, :pos + 1,
                           hh * HEAD_DIM:(hh + 1) * HEAD_DIM].astype(np.int64) - zp
                dot = Kc @ qh                                     # int64 [pos+1]
                score_q8 = rshift_round(dot * MS, 16)                # Q8
                e = softmax_e_int(score_q8)                          # Q24
                den = int(e.sum())
                Vc = self.V[layer, :pos + 1,
                          hh * HEAD_DIM:(hh + 1) * HEAD_DIM]           # Q16
                num = e @ Vc                                           # int64 [4]
                for d in range(HEAD_DIM):
                    attn_q16[hh, d] = round_div(int(num[d]), den)
            attn_flat = attn_q16.reshape(-1)                          # Q16 [64]
            o_q16 = self._fc(attn_flat, layer, "out", "out_proj", "out_proj_bias")
            x = x + o_q16                                             # residual
            g2, b2 = self.ln[layer * 2 + 1]
            h2 = ln_q16(x, g2, b2, self.eps_int)
            fc1_q16 = self._fc(h2, layer, "fc1", "c_fc_w", "c_fc_b")
            gel = gelu_q16_int(fc1_q16)                                # Q16
            fc2_q16 = self._fc(gel, layer, "fc2", "c_proj_w", "c_proj_b")
            x = x + fc2_q16                                             # residual

        gf, bf = self.ln[-1]
        xf = ln_q16(x, gf, bf, self.eps_int)
        logits_q16 = self._fc(xf, None, "lm_head", None, None)   # Q16 [VOCAB]
        self.pos += 1
        return int(np.argmax(logits_q16))


# ---------------------------------------------------------------------------
# Reference vectors + comparison
# ---------------------------------------------------------------------------
def parse_vectors_header(path):
    with open(path, encoding="utf-8") as f:
        txt = f.read()

    def grab(name):
        m = re.search(r"static const int32_t %s\[\d+\] = \{(.*?)\};" % name, txt, re.S)
        return [int(v) for v in re.findall(r"-?\d+", m.group(1))] if m else None

    return {"prompt_offsets": grab("llm_prompt_offsets"),
            "prompt_tokens": grab("llm_prompt_tokens"),
            "expected_offsets": grab("llm_expected_offsets"),
            "expected_tokens": grab("llm_expected_tokens")}


def generate_ids(rt, prompt_ids, n):
    """Greedy generation mirroring gen_llm_vectors.greedy_generate exactly.

    Feed prompt[0..n-2] (fill the KV cache), feed prompt[-1] (its argmax is g0),
    then feed each generated token to get the next.  Generation stays < 256
    positions, so causal-over-0..pos equals the local window-256 mask here."""
    rt.reset()
    gen = []
    trunc = prompt_ids[:MAX_CTX]
    pre = trunc[:-1]
    for t in pre:
        rt.step(t)
    nxt = rt.step(trunc[-1])          # last prompt token -> g0
    gen.append(nxt)
    for _ in range(n - 1):
        nxt = rt.step(nxt)
        gen.append(nxt)
    return gen


def safe_decode(tok, ids):
    try:
        return tok.decode(ids)
    except Exception:
        return "<decode error>"


def check_ops():
    """Op-level faithfulness: each integer op vs its float counterpart, <= 1 LSB."""
    print("=== op-level faithfulness (integer vs float, max |diff| in LSB) ===")
    rng = np.random.default_rng(0)

    # GELU: integer vs float reference over a wide input range.
    x = np.concatenate([rng.normal(0, 1.0, 4096) * Q16,
                        np.linspace(-GELU_CLAMP, GELU_CLAMP, 2048)]).astype(np.int64)
    gi = gelu_q16_int(x)
    gf = gelu_q16(x)
    print(f"  GELU            max|diff| = {int(np.max(np.abs(gi - gf)))} LSB")

    # tanh LUT: integer vs float.
    arg = (rng.normal(0, 3.0, 4096) * Q16).astype(np.int64)
    ti = tanh_lut_q16_int(arg)
    tf = tanh_lut_q16(arg.astype(np.float64) * 2.0 ** -FRAC)
    print(f"  tanh LUT        max|diff| = {int(np.max(np.abs(ti - tf)))} LSB")

    # Softmax: integer exp LUT vs float exp, over Q8 score diffs.
    d = -rng.integers(0, EXP_RANGE * (1 << SC_FRAC), 4096).astype(np.int64)
    ei = exp_lut(d).astype(np.float64) / (1 << FRAC_EXP)
    ef = np.exp(d * 2.0 ** -SC_FRAC)
    rel = np.max(np.abs(ei - ef) / np.maximum(ef, 1e-30))
    print(f"  softmax exp     max rel err = {rel:.3e}")

    # Boundary round-trip: Q16 -> int8 -> Q16 loses <= 1 scale step.
    scale = 0.031
    qin, qout = qin_num_for(scale), qout_num_for(scale)
    xq = (rng.normal(0, 1.0, 4096) * Q16).astype(np.int64)
    rt_q = dequant_i8_to_q16(quant_q16_to_i8(xq, qin, -5), qout, -5)
    err = np.max(np.abs(rt_q - xq))
    print(f"  boundary round-trip max|diff| = {int(err)} LSB (scale*2^16={scale*Q16:.1f})")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--tokens", type=int, default=48)
    ap.add_argument("--ckpt", default=os.path.join(TS_DIR, "pytorch_model.bin"),
                    help="PyTorch checkpoint: the NPU matmul weights the "
                         "simulator models are quantised from it (the blob's "
                         "NPU regions are Vela-packed / opaque)")
    ap.add_argument("--check-ops", action="store_true",
                    help="run op-level faithfulness checks and exit")
    args = ap.parse_args()

    if args.check_ops:
        check_ops()
        return

    W = Weights(os.path.join(ON_TARGET, "slm_weights.bin"),
                os.path.join(ON_TARGET, "slm_manifest.json"),
                ckpt_path=args.ckpt)
    Q = NpuQuant(os.path.join(NPU_DIR, "npu_manifest.json"))
    eps_int = round(LN_EPS * (1 << 32))
    vec = parse_vectors_header(VECTORS_H)

    print("=== sim_forward_int: partitioned TinyStories-1M forward (integer) ===")
    print(f"  reference: {VECTORS_H}")
    print(f"  prompts: {len(vec['prompt_offsets'])-1}, gen tokens: {args.tokens}")

    rt = Runtime(W, Q, eps_int)

    import bpe_reference as bpe
    tok = bpe.BPETokenizer()

    total_match = 0
    total_tokens = 0
    for pi in range(len(vec["prompt_offsets"]) - 1):
        a, b = vec["prompt_offsets"][pi], vec["prompt_offsets"][pi + 1]
        prompt_ids = vec["prompt_tokens"][a:b]
        ea, eb = vec["expected_offsets"][pi], vec["expected_offsets"][pi + 1]
        expected = vec["expected_tokens"][ea:eb]
        gen = generate_ids(rt, prompt_ids, args.tokens)
        match = sum(1 for g, e in zip(gen, expected) if g == e)
        prefix = 0
        for g, e in zip(gen, expected):
            if g == e:
                prefix += 1
            else:
                break
        total_match += match
        total_tokens += len(expected)
        text = safe_decode(tok, gen)
        print(f"\n  prompt[{pi}] ids={prompt_ids}")
        print(f"    gen   : {text!r}")
        print(f"    expect: {safe_decode(tok, expected)!r}")
        print(f"    token match: {match}/{len(expected)}  (prefix {prefix})")

    print(f"\n  TOTAL token match: {total_match}/{total_tokens} "
          f"({100.0*total_match/max(total_tokens,1):.1f}%)")


if __name__ == "__main__":
    main()