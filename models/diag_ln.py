#!/usr/bin/env python3
"""Why does the final LN amplify error 100x?  Compare the per-position
residual variance (fp32 truth) against the final-LN output error, and check
whether torch-LN(int8-dequantised residual) reproduces the int8 graph's
final-LN output."""
import os, sys
os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "3")
import numpy as np
import torch

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import create_tinystories_tflite as c
import diag_stage_errors as d

T = 256

def main():
    w = c.load_weights()
    rng = np.random.default_rng(11)

    # fp32 truth: residual var per position after layer 7, and final LN output
    ids = rng.integers(0, c.VOCAB, size=(1, T)).astype(np.int32)
    stages, logits, lnf = d.torch_stages(w, torch.from_numpy(ids.astype(np.int64)))
    x7 = stages[-1].numpy()[0]                       # [T, 64]
    var = x7.var(-1)                                   # [T]
    mu = x7.mean(-1)
    print("residual after layer 7: absmax %.2f  std-of-means %.4f" %
          (np.abs(x7).max(), mu.std()))
    print("per-position var: min %.3e  p1 %.3e  median %.3e  max %.3f" %
          (var.min(), np.percentile(var, 1), np.median(var), var.max()))
    n_small = int((var < 1e-3).sum())
    print(f"positions with var < 1e-3: {n_small}/{T}")

    # the int8 graph's final-LN output for the same input
    import ai_edge_litert.interpreter as interpreter
    import tensorflow as tf
    tfmod = d.build_multi(w, T)
    # reuse the already-converted stages tflite if present
    path = os.path.join(HERE, "tinystories_1m_stages.tflite")
    interp = interpreter.Interpreter(model_content=open(path, "rb").read())
    interp.allocate_tensors()
    inps = interp.get_input_details()
    outs = {int(od["name"].rsplit(":", 1)[1]): od["index"] for od in
            interp.get_output_details()}
    interp.set_tensor(inps[0]["index"], ids)
    interp.invoke()
    lnf_int8 = interp.get_tensor(outs[9])[0]           # [T, 64]
    lnf_ref = lnf.numpy()[0]

    err = np.abs(lnf_int8 - lnf_ref).max(-1)           # per-position max err
    print("final-LN output err: max %.3f  p99 %.3f  median %.4f" %
          (err.max(), np.percentile(err, 99), np.median(err)))
    # correlation of per-position err with 1/sqrt(var)
    inv_sd = 1.0 / np.sqrt(var + c.LN_EPS)
    print("corr(err, 1/sqrt(var+eps)) = %.3f" %
          np.corrcoef(err, inv_sd)[0, 1])
    worst = int(err.argmax())
    print(f"worst position {worst}: var={var[worst]:.3e} "
          f"1/sqrt={inv_sd[worst]:.1f} err={err[worst]:.3f}")

    # torch-LN of the int8-dequantised residual vs the graph's LN output
    x7q = stages[-1]  # fp32 residual (the graph's quantised residual differs
    # by <=0.14); apply the same LN in torch:
    lnf_torch = c._ln(x7q, c._t(w["lnf_w"]), c._t(w["lnf_b"])).numpy()[0]
    print("max |graph_LN - torch_LN(same residual)| = %.3f" %
          np.abs(lnf_int8 - lnf_torch).max())

if __name__ == "__main__":
    main()