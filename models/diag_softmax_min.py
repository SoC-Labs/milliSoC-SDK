#!/usr/bin/env python3
"""Is TFLite's full-integer Softmax op the culprit?  Feed it a clearly-peaked
scores tensor (one key per row is the max) and check whether the int8 output is
peaked (correct) or uniform (broken).  Also probe the effective 'temperature':
the ratio of weights between the top key and a key that is D lower."""
import os
os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "3")
import numpy as np
import tensorflow as tf

T = 256


class Sm(tf.Module):
    @tf.function(input_signature=[tf.TensorSpec([1, 16, T, T], tf.float32)])
    def __call__(self, x):
        return tf.nn.softmax(x, axis=-1)


def convert(mod, blocks):
    def rep():
        for b in blocks:
            yield [tf.constant(b)]
    conv = tf.lite.TFLiteConverter.from_concrete_functions(
        [mod.__call__.get_concrete_function()], mod)
    conv.optimizations = [tf.lite.Optimize.DEFAULT]
    conv.representative_dataset = rep
    conv.target_spec.supported_ops = [tf.lite.OpsSet.TFLITE_BUILTINS_INT8]
    return conv.convert()


def main():
    rng = np.random.default_rng(0)
    # realistic-ish scores: causal structure, within-row spread ~9, masked=-1000
    # Build a representative dataset the way the real model sees it.
    blocks = []
    for _ in range(50):
        x = rng.normal(0.0, 5.0, size=(1, 16, T, T)).astype(np.float32)
        # causal mask: disallowed (upper triangle) -> -1000
        mask = np.tril(np.ones((T, T), dtype=bool))
        x = np.where(mask[None, None, :, :], x, -1000.0).astype(np.float32)
        blocks.append(x)

    tflm = convert(Sm(), blocks)
    import ai_edge_litert.interpreter as interpreter
    interp = interpreter.Interpreter(model_content=tflm)
    interp.allocate_tensors()
    inp = interp.get_input_details()[0]
    out = interp.get_output_details()[0]
    print(f"softmax input  quant: {inp['quantization']}")
    print(f"softmax output quant: {out['quantization']}")

    # test input: one peaked key per row at +40, rest at 0 (allowed), masked -1000
    x = np.zeros((1, 16, T, T), dtype=np.float32)
    mask = np.tril(np.ones((T, T), dtype=bool))
    x = np.where(mask[None, None], x, -1000.0).astype(np.float32)
    for h in range(16):
        for t in range(T):
            x[0, h, t, t] = 40.0     # the diagonal key is the max
    interp.set_tensor(inp["index"], x)
    interp.invoke()
    got = interp.get_tensor(out["index"]).astype(np.float64)

    # fp32 reference
    ref = np.exp(x - x.max(-1, keepdims=True))
    ref /= ref.sum(-1, keepdims=True)

    d = np.abs(got - ref)
    print(f"peaked-input test: max|diff| {d.max():.4f}  mean|diff| {d.mean():.6f}")
    # top-1 probability of the int8 output on the diagonal-peak rows
    top1 = got.max(-1)
    print(f"int8 top-1 prob: min {top1.min():.4f} median {np.median(top1):.4f} "
          f"max {top1.max():.4f}   (fp32 top-1 would be ~{np.exp(40)/(np.exp(40)+t):.3f})")

    # effective temperature: put two keys D apart, measure the weight ratio
    for D in (1.0, 2.0, 4.0, 8.0, 16.0):
        x2 = np.zeros((1, 1, 1, T), dtype=np.float32)
        x2[0, 0, 0, 0] = D      # key 0 is D above the rest (0)
        interp.set_tensor(inp["index"], x2)
        interp.invoke()
        g = interp.get_tensor(out["index"]).astype(np.float64)[0, 0, 0]
        # weight(key0)/weight(key1) = exp(D_eff); recover D_eff
        ratio = g[0] / g[1]
        print(f"  D={D:5.1f}: int8 weight ratio key0/key1 = {ratio:10.2f} "
              f"-> effective score diff = {np.log(ratio):.3f} (fp32 would be {D:.3f})")


if __name__ == "__main__":
    main()