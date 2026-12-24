#!/usr/bin/env python3
"""Attention health in the REAL full-int model: is the int8 attention uniform,
and are the real scores collapsing to few int8 levels?  Uses real-text calib
input (the distribution the model was calibrated on)."""
import os, sys
os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "3")
import numpy as np
import torch

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import create_tinystories_tflite as c
import diag_l0_acts as L

T = 256


def main():
    w = c.load_weights()
    # real-text input (first calib block)
    blocks = c.calibration_blocks(4, T)
    ids = blocks[0]

    # fp32 layer-0 attention
    h, scores, p, ctx = L.torch_l0(w, torch.from_numpy(ids.astype(np.int64)))
    mask = c._t(w["mask0"])[:T, :T]
    # per-row real-score stats (allowed positions only)
    def rowstats(sc):
        sc = sc.numpy().astype(np.float64)          # [1,16,T,T]
        m = mask.numpy()
        top1, nlev, gap = [], [], []
        for hh in range(sc.shape[1]):
            for t in range(T):
                row = sc[0, hh, t, :][m[t]]
                if row.size < 2:
                    continue
                srt = np.sort(row)[::-1]
                top1.append(srt[0])
                gap.append(srt[0] - srt[1])        # top1-top2
                nlev.append(len(np.unique(np.round(row, 3))))
        return np.array(top1), np.array(gap), np.array(nlev)

    ft, fg, fn = rowstats(scores)
    fp_top1 = p.numpy().max(-1).astype(np.float64)  # [1,16,T]

    # int8 layer-0 model
    import tensorflow as tf
    tfmod = L.build_l0(w, T)

    def rep_ds():
        for b in blocks:
            yield [tf.constant(b)]

    fn2 = tfmod.__call__.get_concrete_function()
    converter = tf.lite.TFLiteConverter.from_concrete_functions([fn2], tfmod)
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
    # order[1] = scores, order[2] = p_attn
    interp.set_tensor(inps[0]["index"], ids.astype(np.int32))
    interp.invoke()
    iscores = interp.get_tensor(order[1][1]).astype(np.float64)   # [1,16,T,T]
    ip = interp.get_tensor(order[2][1]).astype(np.float64)

    it, ig, inn = rowstats(torch.from_numpy(iscores.astype(np.float32)))
    ip_top1 = ip.max(-1)

    print(f"MASK_VALUE={c.MASK_VALUE}")
    print(f"fp32 attention: top-1 prob  median {np.median(fp_top1):.4f}  "
          f"mean {fp_top1.mean():.4f}")
    print(f"int8 attention: top-1 prob  median {np.median(ip_top1):.4f}  "
          f"mean {ip_top1.mean():.4f}")
    print(f"fp32 scores: top1-top2 gap median {np.median(fg):.3f}  "
          f"unique-levels/row median {np.median(fn):.1f}")
    print(f"int8 scores: top1-top2 gap median {np.median(ig):.3f}  "
          f"unique-levels/row median {np.median(inn):.1f}")
    # scores-tensor quant scale
    for od in interp.get_output_details():
        pass
    print(f"int8 p_attn sum-to-1 check: mean row sum {ip.sum(-1).mean():.4f}")


if __name__ == "__main__":
    main()