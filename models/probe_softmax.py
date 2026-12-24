#!/usr/bin/env python3
"""Probe: which SOFTMAX tensor shapes does Vela/Regor accept for the
Ethos-U85?  Builds minimal softmax-only full-integer TFLite models and
runs the project's Vela invocation on each."""
import os
import subprocess
import tempfile

os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "3")
import numpy as np
import tensorflow as tf

CONFIG = r"C:\Users\Daniel\milliSoC-SDK\models\millisoc_vela.ini"

SHAPES = [
    (1, 16, 256, 256),   # the real attention shape
    (1, 256, 256),
    (16, 256, 256),
    (1, 1, 256, 256),
    (1, 16, 1, 256),
    (256, 256),
    (1, 128, 128),       # under the 65536 W*H product constraint
    (1, 64, 256),
]


def make_module(shape):
    class M(tf.Module):
        @tf.function(input_signature=[
            tf.TensorSpec(shape=list(shape), dtype=tf.float32)])
        def __call__(self, x):
            return tf.nn.softmax(x, axis=-1)
    return M()


def probe(shape):
    m = make_module(shape)
    fn = m.__call__.get_concrete_function(tf.zeros(list(shape)))
    conv = tf.lite.TFLiteConverter.from_concrete_functions([fn], m)
    conv.optimizations = [tf.lite.Optimize.DEFAULT]

    def rep():
        for _ in range(4):
            yield [tf.constant(np.random.randn(*shape).astype(np.float32))]
    conv.representative_dataset = rep
    conv.target_spec.supported_ops = [tf.lite.OpsSet.TFLITE_BUILTINS_INT8]
    try:
        tflm = conv.convert()
    except Exception as e:
        print(f"{str(shape):20s} convert FAILED: {str(e).splitlines()[0][:90]}")
        return
    fd, path = tempfile.mkstemp(suffix=".tflite")
    with os.fdopen(fd, "wb") as f:
        f.write(tflm)
    try:
        r = subprocess.run(
            ["vela", path, "--config", CONFIG,
             "--accelerator-config", "ethos-u85-128",
             "--system-config", "MilliSoC_U85", "--output-format", "raw",
             "--memory-mode", "MilliSoC_Flash",
             "--output-dir", os.path.dirname(path)],
            capture_output=True, text=True, timeout=600)
        out = r.stdout + r.stderr
        errs = [l for l in out.splitlines() if "Error" in l or "error" in l]
        warns = [l for l in out.splitlines() if "Warning" in l and "SOFTMAX" in l]
        status = "OK" if r.returncode == 0 else "FAIL"
        print(f"{str(shape):20s} {status}  err={errs[:1]} softmax_warn={len(warns)}")
    finally:
        os.unlink(path)


for s in SHAPES:
    probe(s)