#!/usr/bin/env python3
"""Create the full-integer int8 TinyStories-1M TFLite model for the
FW-LLM-001 SLM demonstrator (Phase 3).

Source weights: models/tinystories_1m/pytorch_model.bin (HF
roneneldan/TinyStories-1M, GPT-Neo architecture, transformers 4.28; see
PROVENANCE.txt for SHA-256s).  No pre-quantised TFLite export of the
official TinyStories models exists (HF search 23 Dec: PyTorch/safetensors/
GGUF only), so this script performs the PTQ conversion itself.

The GPT-Neo forward is rebuilt twice and cross-checked at every step:

  1. a pure-torch fp32 rebuild straight from the checkpoint weights, with
     the exact HF-4.28 GPT-Neo semantics (notable: NO attention scaling --
     GPT-Neo computes q@k^T unscaled; per-layer bool masks, global layers
     causal / local layers a 256-token sliding window; the lm head is tied
     to the token embedding; gelu_new activation; pre-LN residuals),
  2. the installed transformers GPTNeoForCausalLM (authoritative),
  3. an equivalent TensorFlow graph, checked against the torch rebuild,
  4. the converted int8 TFLite, checked against the fp32 torch reference
     via the LiteRT interpreter (the same integer kernels the Ethos-U
     flow is expected to match within a few LSB).

Full-integer PTQ is calibrated on real TinyStories training text
(models/tinystories_1m/TinyStories-train-sample.txt) tokenised with the
GPT-Neo BPE tokenizer, packed into --seq-token blocks the way training
packed stories into blocks.

Usage:
    python models/create_tinystories_tflite.py [--seq 256] [--calib-blocks 200]
"""

import argparse
import os
import sys

os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "2")

import numpy as np
import torch

HERE = os.path.dirname(os.path.abspath(__file__))
MODEL_DIR = os.path.join(HERE, "tinystories_1m")
CKPT = os.path.join(MODEL_DIR, "pytorch_model.bin")
CONFIG_JSON = os.path.join(MODEL_DIR, "config.json")
TOKENIZER_JSON = os.path.join(MODEL_DIR, "tokenizer.json")
TRAIN_SAMPLE = os.path.join(MODEL_DIR, "TinyStories-train-sample.txt")
OUT_TFLITE = os.path.join(HERE, "tinystories_1m_int8.tflite")

# Architecture constants (from config.json; asserted at load time)
HIDDEN = 64
HEADS = 16
HEAD_DIM = HIDDEN // HEADS          # 4
LAYERS = 8
WINDOW = 256                        # local-layer sliding window
MAXPOS = 2048
VOCAB = 50257
LN_EPS = 1e-5
MLP_DIM = 256                        # 4 * hidden
GLOBAL_LAYERS = (0, 2, 4, 6)
LOCAL_LAYERS = (1, 3, 5, 7)
EOS_ID = 50256                       # bos == eos == 50256 for this tokenizer

# Masked-attention value.  Two constraints pull in opposite directions:
#  * fp32 correctness: it must sit below the lowest per-row max of the real
#    attention scores (row 0 of a causal mask has a single real score), with
#    margin so exp(value - row_max) underflows to exactly 0.  Measured worst
#    row-max: -156.5 (real-text calib blocks), -137.7 (random-id input).
#  * full-integer calibration (--quant fullint): the scores tensor's per-tensor
#    calibration range is [MASK_VALUE, max_real], so the int8 step is
#    (max_real - MASK_VALUE)/254.  The model's real within-row score spread is
#    small (median 9.3; top1-top2 gap 0.054), so the step must be well under
#    that or every row collapses to ~1 level (uniform attention -> word salad).
#    Measured 23-24 Dec: MASK=-1000 -> step ~4.0 -> 1 level/row -> word salad;
#    -200 -> step 0.86 (~10.9 levels median spread) -> semi-coherent; -165
#    (causal floor, max resolution) -> worse again.  Quality is NON-MONOTONIC
#    in MASK: per-tensor int8 cannot resolve this model's diffuse attention at
#    any mask value.  DECISION (24 Dec): the shipped Phase 3 model is
#    --quant dynamic (int8 weights, fp32 activations -- coherent on host);
#    the fullint path is kept for diagnostics only.
# -200 is the best fullint-diagnostic value (semi-coherent generation); it also
# keeps ~43 margin below the worst observed row-max.  Any finite mask value is
# input-dependent in principle (an adversarial input could push a row-max below
# it); for this model's trained weights the score magnitudes are bounded well
# outside the observed range.
MASK_VALUE = -200.0


# --------------------------------------------------------------------------
# 1. checkpoint -> named numpy weights
# --------------------------------------------------------------------------

def load_weights():
    sd = torch.load(CKPT, map_location="cpu", weights_only=True)
    w = {}
    w["wte"] = sd["transformer.wte.weight"].numpy()          # [VOCAB, HIDDEN]
    w["wpe"] = sd["transformer.wpe.weight"].numpy()           # [MAXPOS, HIDDEN]
    for i in range(LAYERS):
        p = f"transformer.h.{i}."
        w[f"ln1_w{i}"] = sd[p + "ln_1.weight"].numpy()
        w[f"ln1_b{i}"] = sd[p + "ln_1.bias"].numpy()
        # GPT-Neo quirk: q/k/v projections carry NO bias; out_proj does.
        w[f"q_w{i}"] = sd[p + "attn.attention.q_proj.weight"].numpy()
        w[f"k_w{i}"] = sd[p + "attn.attention.k_proj.weight"].numpy()
        w[f"v_w{i}"] = sd[p + "attn.attention.v_proj.weight"].numpy()
        w[f"ow{i}"] = sd[p + "attn.attention.out_proj.weight"].numpy()
        w[f"ob{i}"] = sd[p + "attn.attention.out_proj.bias"].numpy()
        w[f"ln2_w{i}"] = sd[p + "ln_2.weight"].numpy()
        w[f"ln2_b{i}"] = sd[p + "ln_2.bias"].numpy()
        w[f"fc_w{i}"] = sd[p + "mlp.c_fc.weight"].numpy()
        w[f"fc_b{i}"] = sd[p + "mlp.c_fc.bias"].numpy()
        w[f"pw_w{i}"] = sd[p + "mlp.c_proj.weight"].numpy()
        w[f"pb{i}"] = sd[p + "mlp.c_proj.bias"].numpy()
        # checkpoint's own attention mask buffer, for exactness
        w[f"mask{i}"] = sd[p + "attn.attention.bias"][0, 0].numpy()  # [MAXPOS,MAXPOS] bool
    w["lnf_w"] = sd["transformer.ln_f.weight"].numpy()
    w["lnf_b"] = sd["transformer.ln_f.bias"].numpy()

    # sanity: shapes + the checkpoint masks match the textbook definitions
    assert w["wte"].shape == (VOCAB, HIDDEN)
    assert w["wpe"].shape == (MAXPOS, HIDDEN)
    for i in range(LAYERS):
        exp = np.tril(np.ones((MAXPOS, MAXPOS), dtype=bool))
        if i in LOCAL_LAYERS:
            exp = exp ^ np.tril(exp, -WINDOW)
        assert np.array_equal(w[f"mask{i}"], exp), f"layer {i} mask mismatch"
    total = sum(v.size for v in w.values() if v.dtype != bool)
    print(f"checkpoint: {len(sd)} tensors, {total:,} non-mask weight params "
          f"(wte/lm-head tied: {VOCAB}x{HIDDEN})")
    return w


# --------------------------------------------------------------------------
# 2. pure-torch fp32 reference forward (exact HF-4.28 GPT-Neo semantics)
# --------------------------------------------------------------------------

def _ln(x, gw, gb):
    mu = x.mean(-1, keepdim=True)
    var = x.var(-1, keepdim=True, unbiased=False)
    return (x - mu) / torch.sqrt(var + LN_EPS) * gw + gb


def _gelu_new(x):
    # HF "gelu_new" == tanh approximation
    c = 0.7978845608028654  # sqrt(2/pi)
    inner = c * (x + 0.044715 * x * x * x)
    return 0.5 * x * (1.0 + torch.tanh(inner))


def torch_forward(w, ids, T):
    """ids: [1, T] long tensor -> logits [1, T, VOCAB] float32."""
    x = _t(w["wte"])[ids] + _t(w["wpe"])[:T]
    for i in range(LAYERS):
        h = _ln(x, _t(w[f"ln1_w{i}"]), _t(w[f"ln1_b{i}"]))
        q = h @ _t(w[f"q_w{i}"]).T
        k = h @ _t(w[f"k_w{i}"]).T
        v = h @ _t(w[f"v_w{i}"]).T
        B = x.shape[0]
        q = q.view(B, T, HEADS, HEAD_DIM).transpose(1, 2)   # [B,HEADS,T,HD]
        k = k.view(B, T, HEADS, HEAD_DIM).transpose(1, 2)
        v = v.view(B, T, HEADS, HEAD_DIM).transpose(1, 2)
        scores = q @ k.transpose(-1, -2)                    # NO scaling (GPT-Neo)
        mask = _t(w[f"mask{i}"])[:T, :T]
        scores = torch.where(mask, scores, MASK_VALUE)
        p = scores.softmax(-1)
        ctx = (p @ v).transpose(1, 2).reshape(B, T, HIDDEN)
        x = x + ctx @ _t(w[f"ow{i}"]).T + _t(w[f"ob{i}"])
        h2 = _ln(x, _t(w[f"ln2_w{i}"]), _t(w[f"ln2_b{i}"]))
        x = x + (_gelu_new(h2 @ _t(w[f"fc_w{i}"]).T + _t(w[f"fc_b{i}"]))
                 @ _t(w[f"pw_w{i}"]).T + _t(w[f"pb{i}"]))
    x = _ln(x, _t(w["lnf_w"]), _t(w["lnf_b"]))
    return x @ _t(w["wte"]).T                                # tied lm head


_T_CACHE = {}
def _t(a):
    key = id(a)
    t = _T_CACHE.get(key)
    if t is None:
        t = torch.from_numpy(np.ascontiguousarray(a))
        _T_CACHE[key] = t
    return t


# --------------------------------------------------------------------------
# 3. transformers cross-check
# --------------------------------------------------------------------------

def hf_crosscheck(w, ids, T):
    try:
        from transformers import GPTNeoConfig, GPTNeoForCausalLM
    except Exception as e:  # pragma: no cover
        print(f"WARNING: transformers unavailable ({e}); skipping cross-check")
        return None
    cfg = GPTNeoConfig.from_json_file(CONFIG_JSON)
    model = GPTNeoForCausalLM(cfg)
    model.eval()
    sd = torch.load(CKPT, map_location="cpu", weights_only=True)
    missing, unexpected = model.load_state_dict(sd, strict=False)
    ref = torch_forward(w, ids, T)
    with torch.no_grad():
        out = model(input_ids=ids, use_cache=False, return_dict=True).logits
    d = (out - ref).abs().max().item()
    rel = d / max(ref.abs().max().item(), 1e-9)
    print(f"transformers cross-check: max |diff| = {d:.3e} "
          f"(rel {rel:.3e}); missing={list(missing)} unexpected={list(unexpected)}")
    if d > 1e-2:
        print("ERROR: torch rebuild does not match transformers GPT-Neo")
        sys.exit(1)
    return True


# --------------------------------------------------------------------------
# 4. TensorFlow graph
# --------------------------------------------------------------------------

def build_tf_module(w, T):
    import tensorflow as tf

    class TinyStories(tf.Module):
        def __init__(self):
            super().__init__()
            self.wte = tf.constant(w["wte"], dtype=tf.float32)
            self.wpe = tf.constant(w["wpe"][:T], dtype=tf.float32)
            self.pos = tf.range(T, dtype=tf.int32)[None, :]
            self.masks = [tf.constant(w[f"mask{i}"][:T, :T], dtype=tf.bool)
                          for i in range(LAYERS)]
            self.p = {k: tf.constant(v, dtype=tf.float32)
                      for k, v in w.items() if not k.startswith("mask")}

        @tf.function(input_signature=[
            tf.TensorSpec(shape=[1, T], dtype=tf.int32, name="input_ids")])
        def __call__(self, input_ids):
            x = tf.nn.embedding_lookup(self.wte, input_ids) + self.wpe
            for i in range(LAYERS):
                h = _tf_ln(x, self.p[f"ln1_w{i}"], self.p[f"ln1_b{i}"])
                q = _heads(h @ tf.transpose(self.p[f"q_w{i}"]))
                k = _heads(h @ tf.transpose(self.p[f"k_w{i}"]))
                v = _heads(h @ tf.transpose(self.p[f"v_w{i}"]))
                scores = tf.matmul(q, k, transpose_b=True)   # NO scaling
                scores = tf.where(self.masks[i], scores, MASK_VALUE)
                p_attn = tf.nn.softmax(scores, axis=-1)
                ctx = tf.matmul(p_attn, v)
                ctx = tf.reshape(tf.transpose(ctx, [0, 2, 1, 3]), [1, T, HIDDEN])
                x = x + tf.matmul(ctx, tf.transpose(self.p[f"ow{i}"])) \
                      + self.p[f"ob{i}"]
                h2 = _tf_ln(x, self.p[f"ln2_w{i}"], self.p[f"ln2_b{i}"])
                mlp = _tf_gelu(h2 @ tf.transpose(self.p[f"fc_w{i}"])
                               + self.p[f"fc_b{i}"])
                x = x + tf.matmul(mlp, tf.transpose(self.p[f"pw_w{i}"])) \
                      + self.p[f"pb{i}"]
            x = _tf_ln(x, self.p["lnf_w"], self.p["lnf_b"])
            return tf.matmul(x, tf.transpose(self.wte))      # tied lm head

    return TinyStories()


def _tf_ln(x, g, b):
    import tensorflow as tf
    mu = tf.reduce_mean(x, axis=-1, keepdims=True)
    var = tf.reduce_mean(tf.square(x - mu), axis=-1, keepdims=True)
    return (x - mu) / tf.sqrt(var + LN_EPS) * g + b


def _tf_gelu(x):
    import tensorflow as tf
    c = 0.7978845608028654
    return 0.5 * x * (1.0 + tf.tanh(c * (x + 0.044715 * x * x * x)))


def _heads(t):
    import tensorflow as tf
    return tf.transpose(tf.reshape(t, [1, -1, HEADS, HEAD_DIM]), [0, 2, 1, 3])


def tf_vs_torch(tfmod, w, T, n=8, seed=7):
    import tensorflow as tf
    rng = np.random.default_rng(seed)
    worst = 0.0
    for _ in range(n):
        ids = rng.integers(0, VOCAB, size=(1, T)).astype(np.int32)
        ref = torch_forward(w, torch.from_numpy(ids.astype(np.int64)), T).numpy()
        got = tfmod(tf.constant(ids))[0].numpy()
        worst = max(worst, float(np.abs(got - ref).max()))
    print(f"TF graph vs torch reference: max |diff| = {worst:.3e}")
    if worst > 5e-2:
        print("ERROR: TF graph does not match the torch reference")
        sys.exit(1)
    return True


# --------------------------------------------------------------------------
# 5. calibration corpus + conversion
# --------------------------------------------------------------------------

def calibration_blocks(n_blocks, T):
    """Tokenise the TinyStories training-text sample and pack it into
    [1, T] blocks the way training packed stories into blocks."""
    import tokenizers
    tok = tokenizers.Tokenizer.from_file(TOKENIZER_JSON)
    ids = []
    with open(TRAIN_SAMPLE, "r", encoding="utf-8", errors="replace") as f:
        for line in f:
            line = line.strip()
            if not line:
                continue
            ids.extend(tok.encode(line, add_special_tokens=False).ids)
            ids.append(EOS_ID)          # story separator, as training packed
            if len(ids) >= (n_blocks + 1) * T:
                break
    blocks = []
    for b in range(n_blocks):
        chunk = ids[b * T:(b + 1) * T]
        if len(chunk) < T:
            chunk = chunk + [EOS_ID] * (T - len(chunk))
        blocks.append(np.asarray(chunk, dtype=np.int32).reshape(1, T))
    print(f"calibration: {len(ids):,} tokens from the training-text sample, "
          f"{len(blocks)} blocks of {T}")
    return blocks


def convert(tfmod, blocks, quant="fullint"):
    import tensorflow as tf

    def rep_ds():
        for b in blocks:
            yield [tf.constant(b)]

    converter = tf.lite.TFLiteConverter.from_concrete_functions(
        [tfmod.__call__.get_concrete_function()], tfmod)
    converter.optimizations = [tf.lite.Optimize.DEFAULT]
    if quant == "fullint":
        converter.representative_dataset = rep_ds
        converter.target_spec.supported_ops = [tf.lite.OpsSet.TFLITE_BUILTINS_INT8]
        # NOTE: inference_input_type/output_type intentionally left unset -- the
        # input stays int32 token ids (not quantisable: ids reach 50256) and the
        # output stays float32 logits (keeps argmax semantics exact for the
        # reference vectors).
    elif quant == "dynamic":
        # Dynamic-range quantisation: weights int8 (per-tensor), activations
        # float32 at runtime.  Isolates weight vs activation quantisation.
        pass
    else:
        raise ValueError(quant)
    tflite = converter.convert()
    out = OUT_TFLITE if quant == "fullint" else \
        os.path.join(HERE, f"tinystories_1m_{quant}.tflite")
    with open(out, "wb") as f:
        f.write(tflite)
    print(f"wrote {out}: {len(tflite):,} bytes ({quant})")
    return tflite


def verify_tflite(tflite, w, T, n=8, seed=11):
    import ai_edge_litert.interpreter as interpreter
    interp = interpreter.Interpreter(model_content=tflite)
    interp.allocate_tensors()
    inp = interp.get_input_details()[0]
    out = interp.get_output_details()[0]
    print(f"tflite input : {inp['shape']} {inp['dtype']}")
    print(f"tflite output: {out['shape']} {out['dtype']}")
    rng = np.random.default_rng(seed)
    worst = 0.0
    argmax_ok = 0
    for _ in range(n):
        ids = rng.integers(0, VOCAB, size=(1, T)).astype(np.int32)
        ref = torch_forward(w, torch.from_numpy(ids.astype(np.int64)), T).numpy()
        interp.set_tensor(inp["index"], ids)
        interp.invoke()
        got = interp.get_tensor(out["index"])
        worst = max(worst, float(np.abs(got - ref).max()))
        argmax_ok += int(np.array_equal(got[0].argmax(-1), ref[0].argmax(-1)))
    print(f"tflite vs fp32 torch reference ({n} random prompts): "
          f"max |logit diff| = {worst:.3f}, per-position argmax match "
          f"{argmax_ok}/{n * T}")
    return worst


def main():
    global MASK_VALUE
    ap = argparse.ArgumentParser()
    ap.add_argument("--seq", type=int, default=256)
    ap.add_argument("--calib-blocks", type=int, default=200)
    ap.add_argument("--quant", choices=["dynamic", "fullint"], default="dynamic",
                    help="dynamic (SHIPPED: int8 weights, fp32 activations, "
                         "coherent generation) or fullint (diagnostic: full-int "
                         "PTQ; attention-scores tensor collapses to ~1 int8 "
                         "level/row -> incoherent, see MASK_VALUE comment)")
    ap.add_argument("--mask-value", type=float, default=None,
                    help="masked-attention value for the scores tensor "
                         "(sets the full-int calibration range floor; "
                         "default: the MASK_VALUE constant)")
    args = ap.parse_args()
    T = args.seq
    if args.mask_value is not None:
        MASK_VALUE = args.mask_value

    w = load_weights()
    ids = torch.from_numpy(np.random.default_rng(3).integers(
        0, VOCAB, size=(1, min(T, 64))).astype(np.int64))
    hf_crosscheck(w, ids, min(T, 64))

    tfmod = build_tf_module(w, T)
    tf_vs_torch(tfmod, w, T)

    blocks = calibration_blocks(args.calib_blocks, T)
    tflite = convert(tfmod, blocks, args.quant)
    verify_tflite(tflite, w, T)
    print("OK")


if __name__ == "__main__":
    main()