#!/usr/bin/env python3
"""Stage diagnosis of the int8 degradation: per-position argmax agreement
between the fp32 torch reference and the int8 TFLite model on a real
prompt.  Position 0 logits involve no attention (only embedding+LN+MLP+
tied head), so divergence patterns localise the culprit."""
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

def main():
    w = c.load_weights()
    prompt = ("One day, Lily went to the park. One day, Lily went to the "
              "park. One day, Lily went to the park.")
    pids = TOK.encode(prompt, add_special_tokens=False).ids
    ids = np.zeros((1, T), dtype=np.int64)
    ids[0, :len(pids)] = pids[:T]

    ref = c.torch_forward(w, torch.from_numpy(ids), T).numpy()[0]  # [T, V]

    import ai_edge_litert.interpreter as interpreter
    with open(c.OUT_TFLITE, "rb") as f:
        content = f.read()
    interp = interpreter.Interpreter(model_content=content)
    interp.allocate_tensors()
    inp = interp.get_input_details()[0]
    out = interp.get_output_details()[0]
    interp.set_tensor(inp["index"], ids.astype(np.int32))
    interp.invoke()
    got = interp.get_tensor(out["index"])[0]  # [T, V]

    print(f"prompt tokens: {len(pids)}")
    print("fp32 logits: mean %.3f std %.3f min %.1f max %.1f" %
          (ref.mean(), ref.std(), ref.min(), ref.max()))
    print("int8 logits: mean %.3f std %.3f min %.1f max %.1f" %
          (got.mean(), got.std(), got.min(), got.max()))

    # per-position argmax agreement over the prompt span
    first_div = None
    agree = 0
    for k in range(min(len(pids), T)):
        a, b = int(ref[k].argmax()), int(got[k].argmax())
        if a == b:
            agree += 1
        elif first_div is None:
            first_div = k
    print(f"argmax agreement over {min(len(pids),T)} prompt positions: "
          f"{agree}/{min(len(pids),T)}, first divergence at position {first_div}")

    # top-5 overlap at a few positions
    for k in [0, 1, len(pids) // 2, len(pids) - 1]:
        if k >= T:
            continue
        rt = set(np.argsort(ref[k])[-5:].tolist())
        gt = set(np.argsort(got[k])[-5:].tolist())
        print(f"pos {k}: top-5 overlap {len(rt & gt)}/5  "
              f"fp32 argmax={int(ref[k].argmax())}({TOK.decode([int(ref[k].argmax())])!r}) "
              f"int8 argmax={int(got[k].argmax())}({TOK.decode([int(got[k].argmax())])!r})")

    # logit diff distribution at the last prompt position
    k = len(pids) - 1
    d = np.abs(got[k].astype(np.float64) - ref[k].astype(np.float64))
    print(f"last-prompt-position logit |diff|: mean {d.mean():.3f} "
          f"p50 {np.percentile(d,50):.3f} p99 {np.percentile(d,99):.3f} max {d.max():.3f}")

if __name__ == "__main__":
    main()