#!/usr/bin/env python3
"""FW-LLM-001 Phase 4 increment 3 -- empirical NPU matmul subgraph probe.

Builds each DISTINCT TinyStories-1M matmul shape as a standalone full-int8 FC
tflite (the create_w1_test.py pattern: tf.matmul(x, W.T) + b, int8 I/O), then
Vela-compiles it, and reports whether Vela accepts the shape + the resulting
command-stream / weight sizes.  This answers the load-bearing question before any
on-target work: can the Ethos-U85-128 / Vela 5.2.0 handle these matmuls, and
which are expensive?

Distinct shapes (hidden=64, mlp=256, vocab=50257):
  qkv_fused   64 -> 192   (3*hidden, if q/k/v concatenated)
  qkv_split   64 -> 64     (x3, if kept separate)
  out_proj    64 -> 64
  fc1         64 -> 256
  fc2        256 -> 64
  lm_head    64 -> 50257   (the risky one: 50257-wide output)

Usage: python models/build_npu_subgraphs.py [--shapes lm_head,fc1] [--vela]
       [--outdir DIR]
"""
import argparse
import os
import subprocess
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
VELA_INI = os.path.join(HERE, "millisoc_vela.ini")
VELA_SYSTEM_CONFIG = "MilliSoC_U85"

# (name, in_dim, out_dim)
SHAPES = [
    ("qkv_fused", 64, 192),
    ("qkv_split", 64, 64),
    ("out_proj", 64, 64),
    ("fc1", 64, 256),
    ("fc2", 256, 64),
    ("lm_head", 64, 50257),
]


def build_tflite(in_dim, out_dim, out_path, seed=42):
    """Build a standalone full-int8 FC tflite (create_w1_test.py pattern)."""
    import tensorflow as tf

    rng = np.random.default_rng(seed)
    weights = rng.normal(0.0, 0.05, (out_dim, in_dim)).astype(np.float32)
    bias = rng.normal(0.0, 0.01, (out_dim,)).astype(np.float32)

    class FC(tf.Module):
        @tf.function(input_signature=[
            tf.TensorSpec(shape=[1, in_dim], dtype=tf.float32, name="input")
        ])
        def __call__(self, x):
            # PyTorch Linear stores W as (out, in); y = x @ W.T.  Transpose so the
            # MatMul is (1,in) @ (in,out) -> (1,out).
            return tf.matmul(x, tf.constant(weights.T)) + tf.constant(bias)

    m = FC()
    converter = tf.lite.TFLiteConverter.from_concrete_functions(
        [m.__call__.get_concrete_function()], m)

    def representative_dataset():
        for _ in range(50):
            x = rng.normal(0.0, 0.5, (1, in_dim)).astype(np.float32)
            yield [x]

    converter.optimizations = [tf.lite.Optimize.DEFAULT]
    converter.representative_dataset = representative_dataset
    converter.target_spec.supported_ops = [tf.lite.OpsSet.TFLITE_BUILTINS_INT8]
    converter.inference_input_type = tf.int8
    converter.inference_output_type = tf.int8
    tflite_model = converter.convert()
    with open(out_path, "wb") as f:
        f.write(tflite_model)
    return len(tflite_model)


def run_vela(tflite_path, out_dir, name):
    """Vela-compile a tflite (raw output); return (ok, info dict).

    Mirrors the Makefile's Vela invocation: --accelerator-config ethos-u85-128,
    --system-config MilliSoC_U85, --memory-mode MilliSoC_Flash (the ini defines a
    memory mode, so it must be selected explicitly).
    """
    cmd = ["vela", tflite_path, "--config", VELA_INI,
           "--accelerator-config", "ethos-u85-128",
           "--system-config", VELA_SYSTEM_CONFIG,
           "--memory-mode", "MilliSoC_Flash",
           "--output-format", "raw", "--output-dir", out_dir]
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=600)
    except FileNotFoundError:
        return None, "vela not on PATH"
    except subprocess.TimeoutExpired:
        return False, "Vela timed out (>600s)"
    ok = r.returncode == 0
    info = {"returncode": r.returncode, "stdout": r.stdout, "stderr": r.stderr}
    return ok, info


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--shapes", default=",".join(s[0] for s in SHAPES))
    ap.add_argument("--vela", action="store_true", help="also Vela-compile")
    ap.add_argument("--outdir", default=os.path.join(HERE, "tinystories_1m",
                                                      "npu_subgraphs"))
    args = ap.parse_args()

    want = set(args.shapes.split(","))
    os.makedirs(args.outdir, exist_ok=True)

    import os as _os
    os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "3")

    results = []
    for name, in_dim, out_dim in SHAPES:
        if name not in want:
            continue
        tflite_path = _os.path.join(args.outdir, f"{name}_{in_dim}x{out_dim}.tflite")
        print(f"\n=== {name}: {in_dim} -> {out_dim} "
              f"({in_dim*out_dim} MACs) ===", flush=True)
        try:
            sz = build_tflite(in_dim, out_dim, tflite_path)
            print(f"  tflite built: {sz} bytes", flush=True)
        except Exception as e:  # noqa: BLE001
            print(f"  TFLITE BUILD FAILED: {e}", flush=True)
            results.append((name, in_dim, out_dim, "build-fail", str(e)))
            continue

        if not args.vela:
            results.append((name, in_dim, out_dim, "built", tflite_path))
            continue

        ok, info = run_vela(tflite_path, args.outdir, name)
        if ok is None:
            print(f"  VELA: {info}", flush=True)
            results.append((name, in_dim, out_dim, "vela-missing", info))
            continue
        if ok:
            print("  VELA: OK", flush=True)
            # Report the produced artefacts.
            for fn in sorted(_os.listdir(args.outdir)):
                if fn.startswith(name):
                    p = _os.path.join(args.outdir, fn)
                    print(f"    {fn}: {_os.path.getsize(p)} bytes", flush=True)
            results.append((name, in_dim, out_dim, "vela-ok", tflite_path))
        else:
            tail = (info.get("stderr") or info.get("stdout") or "")[-2000:]
            print(f"  VELA FAILED (rc={info.get('returncode')}):", flush=True)
            print(tail, flush=True)
            results.append((name, in_dim, out_dim, "vela-fail", tail))

    print("\n=== summary ===")
    for name, i, o, status, _ in results:
        print(f"  {name:12s} {i:>6d} -> {o:<6d}  {status}")


if __name__ == "__main__":
    main()