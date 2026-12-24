#!/usr/bin/env python3
"""Minimal full-integer LayerNorm test: which LN formula survives
TFLite full-integer quantisation?  Variants:
  A: (x-mu)/sqrt(var+eps)*g+b      (current, Truediv)
  B: (x-mu)*rsqrt(var+eps)*g+b     (Rsqrt multiply)
  C: identity (no LN)               (control)
Input distribution matches the model's residual stream (std ~0.03)."""
import os
os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "3")
import numpy as np
import torch
import tensorflow as tf

T, H = 256, 64
EPS = 1e-5

class LnA(tf.Module):
    @tf.function(input_signature=[tf.TensorSpec([1, T, H], tf.float32)])
    def __call__(self, x):
        mu = tf.reduce_mean(x, -1, keepdims=True)
        var = tf.reduce_mean(tf.square(x - mu), -1, keepdims=True)
        return (x - mu) / tf.sqrt(var + EPS)

class LnB(tf.Module):
    @tf.function(input_signature=[tf.TensorSpec([1, T, H], tf.float32)])
    def __call__(self, x):
        mu = tf.reduce_mean(x, -1, keepdims=True)
        var = tf.reduce_mean(tf.square(x - mu), -1, keepdims=True)
        return (x - mu) * tf.rsqrt(var + EPS)

class LnC(tf.Module):
    @tf.function(input_signature=[tf.TensorSpec([1, T, H], tf.float32)])
    def __call__(self, x):
        return x

def torch_ln(x, variant):
    x = torch.from_numpy(x) if isinstance(x, np.ndarray) else x
    mu = x.mean(-1, keepdim=True)
    var = x.var(-1, keepdim=True, unbiased=False)
    if variant == "A":
        return (x - mu) / (var + EPS).sqrt()
    if variant == "B":
        return (x - mu) * (var + EPS).rsqrt()
    return x

def convert_variant(mod, blocks):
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
    rng = np.random.default_rng(5)
    # residual-like distribution: std ~0.03, plus one position with tiny var
    x = rng.normal(0.0, 0.03, size=(1, T, H)).astype(np.float32)
    x[0, 79] *= 0.01          # a low-variance position, like the model's
    blocks = [rng.normal(0.0, 0.03, size=(1, T, H)).astype(np.float32)
              for _ in range(20)]

    import ai_edge_litert.interpreter as interpreter
    for name, mod, variant in (("A truediv", LnA(), "A"),
                               ("B rsqrt  ", LnB(), "B"),
                               ("C identity", LnC(), "C")):
        tflm = convert_variant(mod, blocks)
        interp = interpreter.Interpreter(model_content=tflm)
        interp.allocate_tensors()
        inp = interp.get_input_details()[0]
        out = interp.get_output_details()[0]
        interp.set_tensor(inp["index"], x)
        interp.invoke()
        got = interp.get_tensor(out["index"])
        ref = torch_ln(x, variant).numpy()
        d = np.abs(got - ref)
        print(f"variant {name}: max |diff| = {d.max():.5f}  "
              f"median = {np.median(d):.6f}  "
              f"got std = {got.std():.4f}  ref std = {ref.std():.4f}")

if __name__ == "__main__":
    main()