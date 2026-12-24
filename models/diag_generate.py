#!/usr/bin/env python3
"""Quick generation diagnostic: greedy-decode from fixed prompts with the
fp32 torch reference and the int8 TFLite model; print the generated text.
Scratch diagnostic for the Phase 3 quantisation quality gate."""
import os, sys
os.environ.setdefault("TF_CPP_MIN_LOG_LEVEL", "3")
# Windows consoles default to cp1252; generated text contains arbitrary
# Unicode (incl. U+FFFD) -- force UTF-8 output so printing never crashes.
if hasattr(sys.stdout, "reconfigure"):
    sys.stdout.reconfigure(encoding="utf-8", errors="replace")
import numpy as np
import torch
import tokenizers

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import create_tinystories_tflite as c

T = 256
TOK = tokenizers.Tokenizer.from_file(c.TOKENIZER_JSON)
PROMPTS = [
    "One day, Lily went to the park.",
    "Once upon a time, there was a little cat.",
    "Tom and his best friend went to the store.",
]
N_GEN = 48

def gen_greedy(forward, prompt_ids, n):
    """forward(ids[1,T] int) -> logits[1,T,V]. Greedy from the last
    prompt position; causal attention makes the padding irrelevant."""
    ids = np.zeros((1, T), dtype=np.int64)
    ids[0, :len(prompt_ids)] = prompt_ids[:T]
    pos = min(len(prompt_ids), T)
    last = pos - 1
    for _ in range(n):
        logits = forward(ids).numpy()[0, last]      # [V]
        nxt = int(np.argmax(logits))
        if pos < T:
            ids[0, pos] = nxt
            pos += 1
            last = pos - 1
        else:
            # sequence full: shift left by one (crude but fine for a probe)
            ids = np.roll(ids, -1, axis=1)
            ids[0, -1] = nxt
    return ids[0, :pos].tolist()

def main():
    w = c.load_weights()
    # fp32 torch reference
    def fwd_torch(ids):
        return c.torch_forward(w, torch.from_numpy(ids.astype(np.int64)), T)
    # int8/dynamic tflite (path from argv[1] if given; default = shipped model)
    import ai_edge_litert.interpreter as interpreter
    tflite_path = sys.argv[1] if len(sys.argv) > 1 else \
        os.path.join(HERE, "tinystories_1m_dynamic.tflite")
    print(f"tflite under test: {tflite_path}")
    with open(tflite_path, "rb") as f:
        content = f.read()
    interp = interpreter.Interpreter(model_content=content)
    interp.allocate_tensors()
    inp = interp.get_input_details()[0]
    out = interp.get_output_details()[0]
    def fwd_tflite(ids):
        interp.set_tensor(inp["index"], ids.astype(np.int32))
        interp.invoke()
        return torch.from_numpy(interp.get_tensor(out["index"]))

    for prompt in PROMPTS:
        pids = TOK.encode(prompt, add_special_tokens=False).ids
        print(f"\nPROMPT: {prompt!r}  ({len(pids)} tokens)")
        for name, fwd in (("fp32 torch ", fwd_torch), ("int8 tflite", fwd_tflite)):
            toks = gen_greedy(fwd, pids, N_GEN)
            text = TOK.decode(toks[len(pids):])
            print(f"  {name}: {text!r}")

if __name__ == "__main__":
    main()