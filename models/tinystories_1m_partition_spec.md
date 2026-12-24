# TinyStories-1M partition spec (FW-LLM-001 Phase 3)

Versioned spec for the TinyStories-1M SLM demonstrator: what runs on the
Ethos-U85 NPU, what runs on the Cortex-M85, and the quantisation decisions
behind it.  Produced from the Vela 5.2.0 op audit (24 Dec 2026) of both
quantised TFLite variants; all hashes below are SHA-256.

## 1. Model identity

| Item | Value |
|---|---|
| Source | HF `roneneldan/TinyStories-1M` (see `tinystories_1m/PROVENANCE.txt`) |
| Checkpoint | `pytorch_model.bin` sha256 `07f9609ea882b8163ff3b23d40e2b82cb715d409631beb15c84b164f3877dae7` |
| Architecture | GPT-Neo semantics: **no attention scaling** (q·kᵀ unscaled), per-layer bool masks (global = causal tril; local = window-256), tied lm_head = wte, q/k/v no bias, out_proj bias, gelu_new (tanh approx), pre-LN residuals, LN eps 1e-5 |
| Dimensions | vocab 50257, hidden 64, 8 layers, 16 heads (head_dim 4), MLP 256, maxpos 2048, window 256, bos = eos = 50256 |
| Size | 124 tensors, 3,745,984 non-mask weight params |
| Converter | `models/create_tinystories_tflite.py` (torch rebuild → HF cross-check 6.4e-5 → TF graph → TF-vs-torch 1.33e-4 → TFLiteConverter PTQ) |

Calibration: first 2 MiB of `TinyStories-train.txt`, tokenised, packed into
256-token blocks with EOS separators (200 blocks).  TFLite input stays int32
token ids; output stays float32 logits (`inference_input_type`/
`inference_output_type` intentionally unset).

## 2. Quantised variants (24 Dec decision)

No pre-quantised TFLite export of TinyStories-1M exists on the HF hub, so we
do our own PTQ.  Two variants are produced by the converter:

| Variant | File | sha256 | Role |
|---|---|---|---|
| **dynamic** | `tinystories_1m_dynamic.tflite` (7,682,984 B) | `33F4F89EC3685FE193DC366B2ADEBB118388DEC52E57DF5D52CE995C1A5E3D2F` | **SHIPPED Phase 3 reference.** int8 per-tensor weights, fp32 activations at runtime. Coherent TinyStories-style generation on host (quality gate met 24 Dec). |
| fullint | `tinystories_1m_int8.tflite` (7,664,560 B) | `6C97095BDEA14C07C9277B7C643A59539B14E9548D4A21ABFF70B84331B3BAFC` (MASK=−200 build) | Diagnostic only. Full-int PTQ; see §2.1/§3 — semi-coherent at best on host. |

### 2.1 Why fullint is not the shipped model (the attention-scores collapse)

Measured directly (`models/diag_attn_health.py`, `diag_scorerange_real.py`):
the full-int attention-scores tensor is quantised per-tensor over the
calibration range `[MASK_VALUE, max_real]`, so the int8 step is
`(max_real − MASK_VALUE)/254`.  The model's real within-row score spread is
small (median 9.3; top1−top2 gap 0.054), so:

* MASK=−1000 → step ≈ 4.0 → **every row collapses to ~1 int8 level**
  (fp32 has ~121 levels/row) → uniform attention → word salad.
* MASK=−200 → step ≈ 0.86 (~10.9 levels median spread) → semi-coherent.
* MASK=−165 (causal floor, max resolution) → *worse* than −200.

Quality is **non-monotonic in MASK**; per-tensor int8 cannot resolve this
model's diffuse attention at any mask value.  The dynamic variant keeps
activations fp32, so the scores never collapse — hence it is coherent and is
the shipped Phase 3 model.  (The `--mask-value` CLI knob and the MASK_VALUE
comment block in `create_tinystories_tflite.py` record the full finding.)

## 3. Vela op audit (Vela 5.2.0, ethos-u85-128, MilliSoC_U85 / MilliSoC_Flash)

| Variant | Vela result |
|---|---|
| dynamic | **Every feature-map op is scheduled on the CPU** (ADD, BATCH_MATMUL, DEQUANTIZE, FULLY_CONNECTED, GELU, MEAN, MUL, RESHAPE, RSQRT, SELECT_V2, SOFTMAX, SQUARED_DIFFERENCE, SUB, TRANSPOSE).  Reason: U85 generic constraint "Feature-map dataTypes must be one of {BOOL, INT16, INT32, INT64, INT8, UINT8}" — fp32 activations are rejected, so nothing can go on the NPU.  RawWriter then fails ("graph without passthrough/CPU operations"). |
| fullint (MASK=−200) | **Everything places on the NPU except one op: DEQUANTIZE** at the output boundary (int8 lm_head output → fp32 logits output tensor).  DEQUANTIZE is not a U85-supported opType → CPU → RawWriter fails.  The earlier `SOFTMAX (IFM Scale / OFM Scale)=inf` failure was mask-dependent (float32-min-mask era) and does not occur with a finite MASK. |

**Conclusions:**

1. **The U85 NPU is integer-only.**  fp32 activations can never execute on
   it.  The dynamic variant is a *host reference* model, not an NPU-deployable
   graph; on target, every NPU subgraph must take integer I/O.
2. A whole-graph NPU command stream is *principally* achievable for the
   fullint variant (one DEQUANTIZE short), but fullint generation is word
   salad (§2.1), so whole-graph NPU execution is not the quality path.
3. Coherent on-target generation therefore requires the Phase 4 partitioned
   runtime (§4): the M85 keeps the attention path in int32 (where the
   per-tensor-int8 collapse cannot happen) and the NPU runs only the matmuls.

## 4. Phase 4 on-target partition (per `plans/fw_llm_001_slm_demonstrator.md`, audit-confirmed)

Per generated token, the M85 forward loop partitions as:

| Op | Where | Notes |
|---|---|---|
| Embedding lookup (wte + wpe) | **M85** | gather from DRAM-resident tables |
| LayerNorm (×2 per layer + final) | **M85** | integer/fixed-point, eps 1e-5 |
| QKV projection (q/k/v matmuls) | **NPU** | integer I/O subgraph |
| Attention scores + integer softmax | **M85** | q·kᵀ in int32 (no per-tensor int8 collapse); global layers = causal tril, local layers = window-256 |
| O projection | **NPU** | |
| Residual adds | **M85** | |
| MLP FC1 / FC2 | **NPU** | GELU between them on the M85 (fixed-point) |
| GELU (gelu_new, tanh approx) | **M85** | fixed-point |
| LM head (tied wte) | **NPU** | |
| argmax / sampling | **M85** | stop on EOS (50256) or max-tokens bound |

Rationale (audit-confirmed): the attention-scores tensor is the one activation
that per-tensor int8 destroys (§2.1).  Keeping scores + softmax on the M85 in
int32 removes the collapse; the matmuls (QKV/O/FC/head) are plain integer
GEMMs that the NPU handles at ~128 MAC × 30 MHz.

## 5. Tokenizer

GPT-Neo byte-level BPE.  Artefacts in `tinystories_1m/`:
`vocab.json` sha256 `3BA3C3109FF33976C4BD966589C11EE14FCAA1F4C9E5E154C2ED7F99D80709E7`,
`merges.txt` sha256 `1CE1664773C50F3E0CC8842619A93EDC4624525B728B188A9E0BE33B7726ADC5`,
`tokenizer.json` sha256 `F6ED3D307010C244C22AEFFBDE05F419CF277C23E64CF98B673CAC5449CFEFF5`.

**Special-token splitting (empirical, 24 Dec).**  The tokenizer has exactly one
added special token (id 50256, bos = eos) whose content is a 13-char string
(`<|` + 9 letters + `|>`).  The `tokenizers` library recognises it *literally*
in input text: `encode(special)` → `[50256]`, `encode("x"+special+"y")` →
`[87, 50256, 88]`, and it skips special ids when decoding.  The raw TinyStories
training text contains the special string at story separators (86× per 64 KiB),
so a plain-BPE encoder diverges from `tokenizers` on the corpus.  The
reference encoder reproduces the behaviour (split on the literal string, insert
id 50256 between segments) and now matches `tokenizers` **0 mismatches on both
encode and decode** across the 13-string cross-check corpus including the 64 KiB
training sample (`models/bpe_reference.py`).  The Phase 4 M85 C tokenizer
(byte-level BPE encode with DRAM-resident tables) must reproduce the same
semantics and cross-checks token-for-token against it.

## 6. Reference outputs

Greedy-decode reference token streams for a fixed prompt set, produced by the
shipped dynamic variant on the host (LiteRT integer kernels):
`models/vectors/tinystories_1m_dynamic.h` (generated by
`models/gen_llm_vectors.py`).  Phase 4 regression mode compares on-target
greedy output against these streams.

## 7. Reproducing

```
python models/create_tinystories_tflite.py                 # dynamic (shipped)
python models/create_tinystories_tflite.py --quant fullint # fullint (diagnostic)
python models/bpe_reference.py                              # tokenizer cross-check
python models/gen_llm_vectors.py                              # reference vectors
```
