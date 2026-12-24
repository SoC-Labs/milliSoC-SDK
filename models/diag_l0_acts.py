#!/usr/bin/env python3
"""Split the layer-0 attention damage: is the LN output h already wrong, or is
h fine and the scores/softmax/v path is the culprit?  Output layer-0 h, scores,
p_attn, ctx from the full-int graph and compare each against fp32 torch."""
import os, sys
os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "3")
import numpy as np
import torch

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import create_tinystories_tflite as c

T = 256


def torch_l0(w, ids):
    """fp32 layer-0 intermediates: h (LN1 out), scores(masked), p_attn, ctx."""
    x = c._t(w["wte"])[ids] + c._t(w["wpe"])[:ids.shape[1]]
    h = c._ln(x, c._t(w["ln1_w0"]), c._t(w["ln1_b0"]))
    q = (h @ c._t(w["q_w0"]).T).view(1, -1, c.HEADS, c.HEAD_DIM).transpose(1, 2)
    k = (h @ c._t(w["k_w0"]).T).view(1, -1, c.HEADS, c.HEAD_DIM).transpose(1, 2)
    v = (h @ c._t(w["v_w0"]).T).view(1, -1, c.HEADS, c.HEAD_DIM).transpose(1, 2)
    scores = q @ k.transpose(-1, -2)
    mask = c._t(w["mask0"])[:ids.shape[1], :ids.shape[1]]
    scores = torch.where(mask, scores, c.MASK_VALUE)
    p = scores.softmax(-1)
    ctx = (p @ v).transpose(1, 2).reshape(1, -1, c.HIDDEN)
    return h, scores, p, ctx


def build_l0(w, T):
    import tensorflow as tf

    class M(tf.Module):
        def __init__(self):
            super().__init__()
            self.wte = tf.constant(w["wte"], dtype=tf.float32)
            self.wpe = tf.constant(w["wpe"][:T], dtype=tf.float32)
            self.mask0 = tf.constant(w["mask0"][:T, :T], dtype=tf.bool)
            self.p = {k: tf.constant(v, dtype=tf.float32)
                      for k, v in w.items() if not k.startswith("mask")}

        @tf.function(input_signature=[
            tf.TensorSpec(shape=[1, T], dtype=tf.int32, name="input_ids")])
        def __call__(self, input_ids):
            x = tf.nn.embedding_lookup(self.wte, input_ids) + self.wpe
            h = c._tf_ln(x, self.p["ln1_w0"], self.p["ln1_b0"])
            q = c._heads(h @ tf.transpose(self.p["q_w0"]))
            k = c._heads(h @ tf.transpose(self.p["k_w0"]))
            v = c._heads(h @ tf.transpose(self.p["v_w0"]))
            scores = tf.matmul(q, k, transpose_b=True)
            scores = tf.where(self.mask0, scores, c.MASK_VALUE)
            p_attn = tf.nn.softmax(scores, axis=-1)
            ctx = tf.matmul(p_attn, v)
            ctx = tf.reshape(tf.transpose(ctx, [0, 2, 1, 3]), [1, T, c.HIDDEN])
            return [h, scores, p_attn, ctx]

    return M()


def main():
    w = c.load_weights()
    tfmod = build_l0(w, T)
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
    order = sorted(((int(od["name"].rsplit(":", 1)[1]), od["index"])
                    for od in interp.get_output_details()))
    names = ["h (LN1 out)", "scores (masked)", "p_attn", "ctx"]

    rng = np.random.default_rng(11)
    maxd = np.zeros(4)
    meand = np.zeros(4)
    top1_agree = 0
    top1_total = 0
    for _ in range(8):
        ids = rng.integers(0, c.VOCAB, size=(1, T)).astype(np.int32)
        h, scores, p, ctx = torch_l0(w, torch.from_numpy(ids.astype(np.int64)))
        refs = [h, scores, p, ctx]
        interp.set_tensor(inps[0]["index"], ids)
        interp.invoke()
        for n, (_, index) in enumerate(order):
            got = interp.get_tensor(index).astype(np.float64)
            ref = refs[n].numpy().astype(np.float64)
            d = np.abs(got - ref)
            maxd[n] = max(maxd[n], float(d.max()))
            meand[n] += float(d.mean()) / 8
        # top-1 agreement of the attention (does int8 pick the same key?)
        gp = interp.get_tensor(order[2][1])
        rp = p.numpy()
        top1_agree += int((gp.argmax(-1) == rp.argmax(-1)).sum())
        top1_total += gp.size // gp.shape[-1] * gp.shape[-1]  # all elements
    print(f"MASK_VALUE={c.MASK_VALUE}  layer-0 full-int vs fp32:")
    for n in range(4):
        print(f"  {names[n]:18s} max|diff| {maxd[n]:10.4f}  mean|diff| {meand[n]:.6f}")
    print(f"  attention top-1 key agreement: {top1_agree}/{top1_total}")


if __name__ == "__main__":
    main()