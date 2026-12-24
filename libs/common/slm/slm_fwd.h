/*
 * FW-LLM-001 Phase 4 -- TinyStories-1M M85 integer forward loop.
 *
 * This is the on-target C port of models/sim_forward_int.py (the host-side
 * INTEGER simulator).  Every M85-side op here is pure integer arithmetic with
 * the SAME fixed-point constants and rounding as the simulator, so the on-target
 * trajectory reproduces the simulator's up to the NPU's own int32 accumulate /
 * requant rounding (<= 1-2 LSB, dominated by greedy-chaos divergence anyway).
 * The M85 has NO FPU: activations are Q16 integers, attention scores are Q8,
 * and the softmax-exp / GELU-tanh use integer LUTs supplied by the caller
 * (generated host-side so they are bit-identical to the simulator's).
 *
 * Partition (models/tinystories_1m_partition_spec.md section 4): the M85 keeps
 * the embedding, LayerNorm, attention scores + integer softmax and GELU in
 * integer; the Ethos-U85 runs the five matmul roles (qkv / o / fc1 / fc2 /
 * lm_head) as int8-I/O subgraphs.  Per token the loop makes SLM_N_SUBGRAPHS
 * (= 8*4 + 1 = 33) NPU invocations via the caller-supplied run_npu callback.
 *
 * Layering: this module owns the M85 integer arithmetic and the forward-loop
 * control flow.  It does NOT touch the U85 registers -- the Q16<->int8 boundary
 * conversion happens here, then slm_fwd_t::run_npu (implemented by the platform
 * layer, apps/slm_demo section [8]) moves the int8 through the NPU.  That keeps
 * the uncertain U85 arena/region mapping out of the library.
 *
 * Fixed-point contract (mirrors models/sim_forward_int.py exactly):
 *   rshift_round(v,s) = (v + (1<<(s-1))) >> s        (arithmetic, half-up)
 *   Q16 activation:      value = int * 2**-16
 *   score Q8:            SC_FRAC = 8
 *   softmax exp LUT:     FRAC_EXP = 24, EXP_RANGE = 96
 *   Q16 -> int8:         q = clamp(rshift_round(x*qin, 32) + zp_in, -128, 127)
 *   int8  -> Q16:        y = rshift_round((q - zp_out) * qout, 16)
 *   round_div(a,b) = floor((2a + b) / (2b))          (b > 0)
 */
#ifndef SLM_FWD_H
#define SLM_FWD_H

#include <stdint.h>
#include "slm_dram_layout.h"
#include "slm_fwd_const.h"

#ifdef __cplusplus
extern "C" {
#endif

/* One compiled Ethos-U85 matmul subgraph.  in_dim/out_dim are the logical
 * activation widths (qkv 64->192, out 64->64, fc1 64->256, fc2 256->64,
 * lm_head 64->50257).  The region indices are the U85 region numbers the
 * command stream uses; the platform run_npu callback resolves them to bases.
 * in_offset/out_offset are the stream's region-relative offsets of the IFM/OFM
 * inside the feature-map (scratch) region: the NPU reads the quantised input
 * at arena+in_offset and writes its output at arena+out_offset (the platform
 * layer sizes its SRAM arena to the largest scratch_size). */
typedef struct {
    const uint8_t *cmd;            /* command-stream bytes (QBASE payload) */
    uint32_t       cmd_size;       /* bytes of command stream              */
    const uint8_t *wts;            /* Vela-packed weights (BASEP payload)  */
    uint32_t       weight_region;
    uint32_t       input_region;
    uint32_t       output_region;
    uint32_t       scratch_region;
    uint32_t       in_dim;
    uint32_t       out_dim;
    uint32_t       in_offset;      /* IFM offset inside the FM region       */
    uint32_t       out_offset;     /* OFM offset inside the FM region       */
} slm_sg_t;

/* Per-subgraph int8 boundary constants (index order == npu_manifest.json).
 * Same integers the host simulator reads from the manifest. */
typedef struct {
    int64_t qin;      /* Q16 -> int8 multiplier (shift 32)        */
    int32_t zp_in;    /* input zero point                         */
    int64_t qout;     /* int8 -> Q16 multiplier round(scale*2^32)  */
    int32_t zp_out;   /* output zero point                         */
} slm_bnd_t;

/* Platform NPU-invocation callback: run subgraph sg, reading its int8 input from
 * `in` (in_dim bytes) and writing its int8 output to `out` (out_dim bytes).
 * Returns 0 on success, non-zero on fault/timeout.  Implemented by the platform
 * layer (apps/slm_demo section [8]); it owns the QBASE/QSIZE/BASEP/poll logic
 * and the arena mapping. */
typedef int (*slm_run_npu_fn)(const slm_sg_t *sg, const int8_t *in,
                               int8_t *out, void *user);

/* LUT geometry (SLM_SC_FRAC / SLM_FRAC_EXP / SLM_EXP_RANGE / SLM_EXP_OFF /
 * SLM_EXP_LUT_LEN / SLM_TANH_A / SLM_TANH_STEPS) lives in slm_dram_layout.h
 * -- it also reserves the LUT storage regions there.  The table VALUES are
 * generated host-side (models/sim_forward_int.py) and loaded from the blob. */

/* The forward-loop state + the tables it reads.  All pointers are caller-owned;
 * the loop writes only the KV cache and f->pos.  Scratch buffers are supplied by
 * the caller (they may live in SRAM/DRAM -- the 50257-byte logit buffer is far
 * too large for the DTCM stack). */
typedef struct {
    /* --- read-only weight / LUT tables --- */
    const int8_t   *wte;        /* [SLM_VOCAB][SLM_HIDDEN] row-major int8  */
    const int8_t   *wpe;        /* [SLM_MAX_CTX][SLM_HIDDEN] int8          */
    const int32_t  *ln;         /* LN gamma/beta Q16: 17 tables, each (g,b),
                                 * each 64 Q16.  Order: per layer ln_1(g,b),
                                 * ln_2(g,b); then final ln_f(g,b).         */
    const int32_t  *exp_lut;    /* SLM_EXP_LUT_LEN entries                 */
    const int32_t  *tanh_lut;   /* SLM_TANH_STEPS+1 entries                */
    const slm_sg_t *sg;         /* [SLM_N_SUBGRAPHS]                       */
    const slm_bnd_t *bnd;       /* [SLM_N_SUBGRAPHS]                       */
    const int64_t  *MS;         /* [SLM_N_LAYERS] attention score multiplier */
    const int64_t  *SV;         /* [SLM_N_LAYERS] V dequant constant        */

    /* --- NPU invocation --- */
    slm_run_npu_fn run_npu;
    void           *run_npu_user;
    int8_t         *npu_in;     /* staging for the quantised subgraph input
                                 * (>= max in_dim = SLM_MLP bytes)          */
    int8_t         *npu_out;    /* staging for the subgraph output
                                 * (>= max out_dim = SLM_VOCAB bytes)       */

    /* --- KV cache (caller-allocated) --- */
    int8_t *K;                  /* [SLM_N_LAYERS][SLM_MAX_CTX][SLM_HIDDEN] */
    int8_t *V;                  /* raw int8 V, same shape                  */

    /* --- scratch (caller-allocated; sizes in elements) --- */
    int64_t *x;                 /* [SLM_HIDDEN]      residual stream Q16   */
    int64_t *h;                 /* [SLM_HIDDEN]      LN1 output Q16        */
    int64_t *h2;                /* [SLM_HIDDEN]      LN2 output Q16        */
    int64_t *attn;              /* [SLM_HIDDEN]      attention sum Q16     */
    int64_t *fc1;               /* [SLM_MLP]         FC1 output Q16        */
    int64_t *gel;               /* [SLM_MLP]         GELU output Q16       */
    int64_t *scores;            /* [SLM_MAX_CTX]     per-head score_q8      */
    int64_t *expq;              /* [SLM_MAX_CTX]     per-head softmax Q24   */

    /* --- loop state --- */
    uint32_t pos;               /* tokens fed so far                       */
    int32_t  err;               /* first run_npu failure code, 0 = none     */
} slm_fwd_t;

/* Reset the position counter, zero the KV cache and clear f->err. */
void slm_fwd_reset(slm_fwd_t *f);

/* Feed one token, return the next (greedy argmax).  Advances f->pos. */
int32_t slm_fwd_step(slm_fwd_t *f, int32_t token_id);

#ifdef __cplusplus
}
#endif
#endif /* SLM_FWD_H */