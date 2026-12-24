#!/usr/bin/env python3
"""Localise the full-integer damage: build a multi-output variant of the TF
graph (residual stream after every layer + logits), convert with the same
calibration, and compare each stage against the fp32 torch reference."""
import os, sys
os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "3")
import numpy as np
import torch
import tokenizers

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import create_tinystories_tflite as c

T = 256
TOK = tokenizers.Tokenizer.from_file(c.TOKENIZER_JSON)


def torch_stages(w, ids):
    """Residual stream x after each layer + final logits (fp32 reference)."""
    x = c._t(w["wte"])[ids] + c._t(w["wpe"])[:ids.shape[1]]
    stages = []
    for i in range(c.LAYERS):
        h = c._ln(x, c._t(w[f"ln1_w{i}"]), c._t(w[f"ln1_b{i}"]))
        q = (h @ c._t(w[f"q_w{i}"]).T).view(1, -1, c.HEADS, c.HEAD_DIM).transpose(1, 2)
        k = (h @ c._t(w[f"k_w{i}"]).T).view(1, -1, c.HEADS, c.HEAD_DIM).transpose(1, 2)
        v = (h @ c._t(w[f"v_w{i}"]).T).view(1, -1, c.HEADS, c.HEAD_DIM).transpose(1, 2)
        scores = q @ k.transpose(-1, -2)
        mask = c._t(w[f"mask{i}"])[:ids.shape[1], :ids.shape[1]]
        scores = torch.where(mask, scores, c.MASK_VALUE)
        p = scores.softmax(-1)
        ctx = (p @ v).transpose(1, 2).reshape(1, -1, c.HIDDEN)
        x = x + ctx @ c._t(w[f"ow{i}"]).T + c._t(w[f"ob{i}"])
        h2 = c._ln(x, c._t(w[f"ln2_w{i}"]), c._t(w[f"ln2_b{i}"]))
        x = x + (c._gelu_new(h2 @ c._t(w[f"fc_w{i}"]).T + c._t(w[f"fc_b{i}"]))
                  @ c._t(w[f"pw_w{i}"]).T + c._t(w[f"pb{i}"]))
        stages.append(x.clone())
    x = c._ln(x, c._t(w["lnf_w"]), c._t(w["lnf_b"]))
    logits = x @ c._t(w["wte"]).T
    return stages, logits, x


def build_multi(w, T):
    import tensorflow as tf

    class MS(tf.Module):
        def __init__(self):
            super().__init__()
            self.wte = tf.constant(w["wte"], dtype=tf.float32)
            self.wpe = tf.constant(w["wpe"][:T], dtype=tf.float32)
            self.masks = [tf.constant(w[f"mask{i}"][:T, :T], dtype=tf.bool)
                          for i in range(c.LAYERS)]
            self.p = {k: tf.constant(v, dtype=tf.float32)
                      for k, v in w.items() if not k.startswith("mask")}

        @tf.function(input_signature=[
            tf.TensorSpec(shape=[1, T], dtype=tf.int32, name="input_ids")])
        def __call__(self, input_ids):
            x = tf.nn.embedding_lookup(self.wte, input_ids) + self.wpe
            stages = []
            for i in range(c.LAYERS):
                h = c._tf_ln(x, self.p[f"ln1_w{i}"], self.p[f"ln1_b{i}"])
                q = c._heads(h @ tf.transpose(self.p[f"q_w{i}"]))
                k = c._heads(h @ tf.transpose(self.p[f"k_w{i}"]))
                v = c._heads(h @ tf.transpose(self.p[f"v_w{i}"]))
                scores = tf.matmul(q, k, transpose_b=True)
                scores = tf.where(self.masks[i], scores, c.MASK_VALUE)
                p_attn = tf.nn.softmax(scores, axis=-1)
                ctx = tf.matmul(p_attn, v)
                ctx = tf.reshape(tf.transpose(ctx, [0, 2, 1, 3]), [1, T, c.HIDDEN])
                x = x + tf.matmul(ctx, tf.transpose(self.p[f"ow{i}"])) \
                      + self.p[f"ob{i}"]
                h2 = c._tf_ln(x, self.p[f"ln2_w{i}"], self.p[f"ln2_b{i}"])
                mlp = c._tf_gelu(h2 @ tf.transpose(self.p[f"fc_w{i}"])
                                 + self.p[f"fc_b{i}"])
                x = x + tf.matmul(mlp, tf.transpose(self.p[f"pw_w{i}"])) \
                      + self.p[f"pb{i}"]
                stages.append(x)
            x = c._tf_ln(x, self.p["lnf_w"], self.p["lnf_b"])
            logits = tf.matmul(x, tf.transpose(self.wte))
            return [logits] + stages + [x]

    return MS()


def main():
    w = c.load_weights()
    tfmod = build_multi(w, T)

    # convert with the same full-int settings as the real pipeline
    import tensorflow as tf
    blocks = c.calibration_blocks(200, T)

    def rep_ds():
        for b in blocks:
            yield [tf.constant(b)]

    fn = tfmod.__call__.get_concrete_function()
    converter = tf.lite.TFLiteConverter.from_concrete_functions([fn], tfmod)
    converter.optimizations = [tf.lite.Optimize.DEFAULT]
    converter.representative_dataset = rep_ds
    converter.target_spec.supported_ops = [tf.lite.OpsSet.TFLITE_BUILTINS_INT8]
    tflite = converter.convert()
    path = os.path.join(HERE, "tinystories_1m_stages.tflite")
    with open(path, "wb") as f:
        f.write(tflite)
    print(f"wrote {path}: {len(tflite):,} bytes")

    import ai_edge_litert.interpreter as interpreter
    interp = interpreter.Interpreter(model_content=tflite)
    interp.allocate_tensors()
    inps = interp.get_input_details()
    outs = interp.get_output_details()
    assert len(inps) == 1 and len(outs) == c.LAYERS + 2

    rng = np.random.default_rng(11)
    worst = np.zeros(c.LAYERS + 2)
    # The converter reorders outputs in the file, but the names carry the
    # return-list index: PartitionedCall:N  ->  ref[N]  (N=0 is the logits,
    # N=1..8 are the residual streams after layers 0..7).
    order = []
    for od in outs:
        idx = int(od["name"].rsplit(":", 1)[1])
        order.append((idx, od["index"]))
    order.sort()
    assert [i for i, _ in order] == list(range(c.LAYERS + 2))
    for _ in range(8):
        ids = rng.integers(0, c.VOCAB, size=(1, T)).astype(np.int32)
        stages, logits, lnf = torch_stages(w, torch.from_numpy(ids.astype(np.int64)))
        ref = [logits] + stages + [lnf]
        interp.set_tensor(inps[0]["index"], ids)
        interp.invoke()
        for j, idx in enumerate(order):
            pass
        for n, (idx, index) in enumerate(order):
            got = interp.get_tensor(index)
            r = ref[idx].numpy().astype(np.float64)
            d = float(np.abs(got.astype(np.float64) - r).max())
            worst[n] = max(worst[n], d)

    names = ["logits"] + [f"x after layer {i}" for i in range(c.LAYERS)] \
        + ["final LN output"]
    print("max |diff| vs fp32 torch reference (8 random prompts):")
    for n, d in zip(names, worst):
        print(f"  {n:22s} {d:10.4f}")


if __name__ == "__main__":
    main()