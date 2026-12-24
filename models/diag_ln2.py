#!/usr/bin/env python3
"""Decisive test: apply torch's LN formula to the int8 graph's OWN residual
(the dequantised 'x after layer 7' output) and compare with the graph's final
LN output.  Also dump every [1,256,64] tensor's quantisation scale."""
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
    path = os.path.join(HERE, "tinystories_1m_stages.tflite")
    import ai_edge_litert.interpreter as interpreter
    interp = interpreter.Interpreter(model_content=open(path, "rb").read())
    interp.allocate_tensors()
    inps = interp.get_input_details()
    outs = {int(od["name"].rsplit(":", 1)[1]): od for od in
            interp.get_output_details()}

    rng = np.random.default_rng(11)
    ids = rng.integers(0, c.VOCAB, size=(1, T)).astype(np.int32)
    interp.set_tensor(inps[0]["index"], ids)
    interp.invoke()

    x7_graph = interp.get_tensor(outs[8]["index"])[0]      # graph residual [T,64]
    lnf_graph = interp.get_tensor(outs[9]["index"])[0]     # graph final LN [T,64]

    stages, logits, lnf_ref = d.torch_stages(w, torch.from_numpy(ids.astype(np.int64)))
    x7_ref = stages[-1].numpy()[0]

    # 1. residual diff distribution
    rd = np.abs(x7_graph - x7_ref)
    print("residual diff: median %.5f  p99 %.5f  max %.5f  (value range %.3f)" %
          (np.median(rd), np.percentile(rd, 99), rd.max(), np.abs(x7_ref).max()))

    # 2. torch-LN of the GRAPH residual vs graph LN output
    lnf_of_graph_residual = c._ln(
        torch.from_numpy(x7_graph), c._t(w["lnf_w"]), c._t(w["lnf_b"])
    ).numpy()
    print("max |graph_LN - torch_LN(graph residual)| = %.5f" %
          np.abs(lnf_graph - lnf_of_graph_residual).max())
    print("max |graph_LN - torch_LN(fp32 residual)|  = %.5f" %
          np.abs(lnf_graph - lnf_ref.numpy()[0]).max())
    print("graph_LN: std %.4f absmax %.4f | torch_LN(fp32): std %.4f absmax %.4f" %
          (lnf_graph.std(), np.abs(lnf_graph).max(),
           lnf_ref.numpy().std(), np.abs(lnf_ref.numpy()).max()))
    print("lnf_w: absmax %.4f std %.4f | lnf_b: absmax %.4f" %
          (np.abs(w["lnf_w"]).max(), w["lnf_w"].std(), np.abs(w["lnf_b"]).max()))
    worst = int(np.abs(lnf_graph - lnf_of_graph_residual).max(-1).argmax())
    print(f"worst pos {worst}: graph_LN[:6]  = {np.round(lnf_graph[worst][:6], 3)}")
    print(f"                torch_LN[:6]  = {np.round(lnf_of_graph_residual[worst][:6], 3)}")
    print(f"                graph_res[:6] = {np.round(x7_graph[worst][:6], 4)}")
    print(f"                fp32_res[:6]  = {np.round(x7_ref[worst][:6], 4)}")

    # 3. the LN amplification factor at the worst position
    var = x7_ref.var(-1)
    worst = int(np.abs(lnf_graph - lnf_of_graph_residual).max(-1).argmax())
    print(f"worst pos {worst}: var={var[worst]:.3e}  "
          f"1/sqrt(var+eps)={1/np.sqrt(var[worst]+c.LN_EPS):.1f}")

    # 4. residual tensor scales in the tflite: every [1,256,64] tensor
    det = interp.get_tensor_details()
    r64 = []
    for t in det:
        if tuple(t["shape"]) == (np.int32(1), np.int32(256), np.int32(64)):
            q = t.get("quantization", (0.0, 0))
            s = q[0] if isinstance(q, (tuple, list)) else 0.0
            r64.append((s, t["name"]))
    r64.sort(key=lambda x: -x[0])
    print("[1,256,64] tensors in the graph:", len(r64))
    for s, n in r64[:12]:
        print("   scale %.5f  %s" % (s, n))

if __name__ == "__main__":
    main()