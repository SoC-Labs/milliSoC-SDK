#!/usr/bin/env python3
"""Per-layer activation comparison: for each transformer layer, output the
attention context vector (ctx, post-attention residual delta) and the residual
stream, and compare each against the fp32 torch reference.  Localises whether
the full-int damage starts in the attention path (scores/softmax/ctx) or the
MLP/LN path."""
import os, sys
os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "3")
import numpy as np
import torch

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import create_tinystories_tflite as c

T = 256


def torch_refs(w, ids):
    """fp32 reference: per-layer ctx (attention output, [1,T,H]) and residual."""
    x = c._t(w["wte"])[ids] + c._t(w["wpe"])[:ids.shape[1]]
    ctxs, xs = [], []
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
        ctxs.append(ctx.clone())
        xs.append(x.clone())
    return ctxs, xs


def build(w, T):
    import tensorflow as tf

    class M(tf.Module):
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
            outs = []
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
                outs.append(ctx)   # attention output
                outs.append(x)     # residual after layer
            return outs

    return M()


def main():
    w = c.load_weights()
    tfmod = build(w, T)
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

    import ai_edge_litert.interpreter as interpreter
    interp = interpreter.Interpreter(model_content=tflite)
    interp.allocate_tensors()
    inps = interp.get_input_details()
    outs = interp.get_output_details()
    # map by the PartitionedCall:N name index
    order = sorted(((int(od["name"].rsplit(":", 1)[1]), od["index"]) for od in outs))
    assert [i for i, _ in order] == list(range(2 * c.LAYERS))

    rng = np.random.default_rng(11)
    # worst abs diff per stage over several random prompts
    worst_ctx = np.zeros(c.LAYERS)
    worst_x = np.zeros(c.LAYERS)
    ref_std = np.zeros(c.LAYERS)
    for _ in range(8):
        ids = rng.integers(0, c.VOCAB, size=(1, T)).astype(np.int32)
        ctxs, xs = torch_refs(w, torch.from_numpy(ids.astype(np.int64)))
        interp.set_tensor(inps[0]["index"], ids)
        interp.invoke()
        for n, (_, index) in enumerate(order):
            got = interp.get_tensor(index).astype(np.float64)
            if n % 2 == 0:      # ctx
                ref = ctxs[n // 2].numpy().astype(np.float64)
                worst_ctx[n // 2] = max(worst_ctx[n // 2],
                                        float(np.abs(got - ref).max()))
                ref_std[n // 2] = ref.std()
            else:               # residual x
                ref = xs[n // 2].numpy().astype(np.float64)
                worst_x[n // 2] = max(worst_x[n // 2],
                                          float(np.abs(got - ref).max()))

    print("per-layer max |diff| (int8 vs fp32) over 8 random prompts:")
    print(f"  {'layer':6s}{'ctx diff':>12s}{'ctx std':>12s}{'resid diff':>12s}")
    for i in range(c.LAYERS):
        print(f"  {i:<6d}{worst_ctx[i]:>12.4f}{ref_std[i]:>12.4f}"
              f"{worst_x[i]:>12.4f}")


if __name__ == "__main__":
    main()