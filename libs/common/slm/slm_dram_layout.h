/*
 * FW-LLM-001 Phase 4 -- TinyStories-1M on-target DRAM layout manager.
 *
 * The whole model runs out of external DDR4 at DRAM_BASE (0x9000_0000 on the
 * current FPGA): token/positional embeddings, the per-layer projection weights
 * the NPU consumes, the Ethos-U85 command streams, the KV cache and the
 * activation scratch.  Nothing is baked into the M85 image (which must stay
 * under the 64 KiB ITCM limit); every table is streamed SD -> DRAM at run time,
 * "models start on the SD card" (see AGENTS.md / the FW-LLM-001 plan).
 *
 * This header is the SINGLE SOURCE OF TRUTH for where each region lives.  It is
 * mirrored, constant-for-constant, by models/extract_slm_weights.py, which packs
 * the weights into a flat blob laid out exactly this way; a mismatch is a build
 * error (the extractor cross-checks its total against SLM_DRAM_BUDGET).
 *
 * Conventions
 * ----------
 * - All offsets are RELATIVE to DRAM_BASE; absolute address = DRAM_BASE + off.
 * - Region sizes are derived from the architecture constants below, not typed in
 *   by hand, so changing an architecture constant re-derives the whole map.
 * - Every region starts 256-byte aligned (cache line / SDIO DMA burst friendly).
 * - Weight regions hold the QUANTISED weights the runtime actually consumes
 *   (int8 for the NPU matmuls); the fp32 checkpoint is only the host-side source.
 *
 * Partition (models/tinystories_1m_partition_spec.md section 4): the M85 keeps
 * the attention path (embedding, LayerNorm, scores + integer softmax, GELU) in
 * integer; the Ethos-U85 runs the matmuls (QKV / O / FC1 / FC2 / lm_head) as
 * integer-I/O subgraphs.  The layout reserves space for BOTH sides plus the
 * runtime scratch (KV cache, activations).
 */
#ifndef SLM_DRAM_LAYOUT_H
#define SLM_DRAM_LAYOUT_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* External DDR4 window this layout lives in.                         */
/* ------------------------------------------------------------------ */
#ifndef DRAM_BASE
#define DRAM_BASE             0x90000000UL
#endif
/* The FPGA board carries a 4 GiB DDR4 SODIMM (Micron MTA4ATF51264HZ-2G6,
 * fpga/ARM_MPS3/create_ddr.tcl); the Vivado address segment exposes the first
 * 512 MiB to software (0x9000_0000 - 0x9FFF_FFFF, "range 512M").  SLM_DRAM_BUDGET
 * below (~8.2 MiB) is ~1.6 % of that window -- no capacity risk for TinyStories-1M. */
#define SLM_DRAM_WINDOW       0x20000000UL   /* 512 MiB software-visible */
/* Alignment unit for every region base (cache line / DMA burst). */
#define SLM_ALIGN             256u

/* ------------------------------------------------------------------ */
/* Architecture (models/tinystories_1m/config.json, GPT-Neo semantics). */
/* Keep in sync with models/extract_slm_weights.py.                    */
/* ------------------------------------------------------------------ */
#define SLM_VOCAB             50257u   /* token embedding rows (incl. bos/eos) */
#define SLM_HIDDEN            64u       /* residual-stream width               */
#define SLM_N_LAYERS         8u
#define SLM_N_HEADS          16u
#define SLM_HEAD_DIM         (SLM_HIDDEN / SLM_N_HEADS)   /* 4 */
#define SLM_MLP              256u       /* MLP intermediate (c_fc out)        */
#define SLM_MAXPOS           2048u      /* positional-embedding rows          */
#define SLM_WINDOW           256u        /* local-layer sliding window         */
#define SLM_LN_EPS_X1000     10000u     /* LayerNorm eps 1e-5, x1e9 ... see fwd */

/* Max sequence length the on-target runtime will ever hold at once.  The
 * reference tflite is fixed at 256 and the local layers window at 256, so 256
 * bounds both the KV cache and the positional table we need.  Global layers are
 * causal over the same bound. */
#define SLM_MAX_CTX          256u

/* ------------------------------------------------------------------ */
/* Region sizes (bytes).                                               */
/* ------------------------------------------------------------------ */

/* --- M85-resident read-only tables --------------------------------- */
/* Token embedding wte: row-major int8 [SLM_VOCAB][SLM_HIDDEN].  Doubles as the
 * lm_head source (tied weights); the NPU lm_head subgraph gets its own Vela-packed
 * copy in the NPU weight region, so the M85 gather table here stays plain
 * row-major int8 (one scale for the whole table, matching the dynamic tflite's
 * per-tensor wte quantisation). */
#define SLM_SZ_WTE           (SLM_VOCAB * SLM_HIDDEN)
/* Positional embedding wpe: int8 [SLM_MAX_CTX][SLM_HIDDEN].  Only the first
 * SLM_MAX_CTX rows are ever indexed on target (the reference graph truncates
 * wpe to [:T] as well), so we reserve MAX_CTX, not MAXPOS. */
#define SLM_SZ_WPE           (SLM_MAX_CTX * SLM_HIDDEN)
/* LayerNorm parameters.  Each LN has gamma + beta, SLM_HIDDEN each.  There are
 * 2 per layer (ln_1, ln_2) + 1 final (ln_f) = 2*8 + 1 = 17 LNs.  Stored as
 * int32 Q16 (value = int * 2^-16; the extractor converts from the fp32
 * checkpoint with floor(v * 2^16 + 0.5), the same rounding as the host
 * simulator's _q16_of). */
#define SLM_SZ_LN_ONE        (2u * SLM_HIDDEN * sizeof(int32_t))   /* one LN: g+b */
#define SLM_SZ_LN_ALL        (SLM_N_LAYERS * 2 * SLM_SZ_LN_ONE + SLM_SZ_LN_ONE)

/* --- Integer LUT geometry (GELU tanh + softmax exp) ------------------- */
/* THE geometry of the two LUTs the forward loop consumes; mirrored exactly by
 * models/sim_forward_int.py (which generates the table VALUES) and by the LUT
 * regions below (which reserve their storage).  slm_fwd.h uses these macros. */
#define SLM_SC_FRAC        8u    /* attention scores: Q8 integers           */
#define SLM_FRAC_EXP       24u   /* softmax exp: 1.0 == 2^24               */
#define SLM_EXP_RANGE      96u   /* true score diff beyond -96 -> exp < 1 LSB */
#define SLM_EXP_OFF        (SLM_EXP_RANGE * (1u << SLM_SC_FRAC))  /* 24576 */
#define SLM_EXP_LUT_LEN    (SLM_EXP_OFF + 1u)                    /* 24577 */
#define SLM_SZ_EXP_LUT     (SLM_EXP_LUT_LEN * sizeof(int32_t))    /* 98308 B */
#define SLM_TANH_A         8      /* GELU tanh LUT clamp: +-8.0 (Q16 2^19) */
#define SLM_TANH_STEPS     1024
#define SLM_SZ_TANH_LUT    ((SLM_TANH_STEPS + 1u) * sizeof(int32_t)) /* 4100 B */

/* --- NPU weight blocks (opaque, Vela-packed) ------------------------- */
/* Per-layer matmul weights the Ethos-U85 subgraphs stream: q/k/v (3x hidden x
 * hidden), o (hidden x hidden + bias), fc1 (mlp x hidden + bias), fc2
 * (hidden x mlp + bias).  Vela packs these into its own tiled layout.  The
 * reservations below are the MEASURED Vela 5.2.0 / ethos-u85-128 packed totals
 * of the 33-subgraph build (models/build_slm_npu.py, 24 Dec):
 *   per-layer subgraphs (32): qkv 112,800 + out 37,392 + fc1 151,200 +
 *                            fc2 130,704            = 432,096 B
 *   lm_head (64 -> 50257, tied wte)                 = 3,719,648 B
 * They are NOT derivable from the architecture constants (Vela tiles/pads its
 * own way), so they are measured facts: models/extract_slm_weights.py fails
 * loudly if a rebuild changes any packed size -- update these two constants
 * (and re-emit slm_fwd_const.h) when that happens. */
#define SLM_SZ_NPU_WEIGHTS   432096u   /* 32 per-layer subgraphs, packed */
#define SLM_SZ_NPU_LMHEAD    3719648u  /* lm_head subgraph, packed       */
/* Ethos-U85 command streams: one per matmul subgraph (8 layers x {qkv,o,fc1,fc2}
 * + lm_head = 33).  Upper bound on stream bytes; w1_test's whole stream was
 * ~300 B, so this is generous. */
#define SLM_N_SUBGRAPHS      (SLM_N_LAYERS * 4u + 1u)
#define SLM_SZ_CMDSTREAM_MAX  (SLM_N_SUBGRAPHS * 4096u)

/* --- Runtime scratch ------------------------------------------------ */
/* KV cache: per layer, K and V, each [SLM_MAX_CTX][SLM_HIDDEN].  int8 storage
 * (the NPU matmuls are int8); the M85 attention reads K, scores, and weights V.
 * Layout: layer-major, then K then V, row = position. */
#define SLM_SZ_KV_CACHE      (SLM_N_LAYERS * 2u * SLM_MAX_CTX * SLM_HIDDEN)
/* Activation / score scratch for the forward loop.  Single-token generation: the
 * only sequence-length dimension that persists is the KV cache (above); the
 * per-token scratch is O(hidden + heads*ctx), not O(layers*ctx*hidden).  Holds
 * the logits [SLM_VOCAB] (argmax target), the attention scores
 * [SLM_N_HEADS][SLM_MAX_CTX], and a small current-token Q/K/V + MLP workspace. */
#define SLM_SZ_ACT_SCRATCH   (SLM_VOCAB * sizeof(int32_t)            /* logits      */ + \
                              SLM_N_HEADS * SLM_MAX_CTX * sizeof(int32_t) + \
                              4u * SLM_N_HEADS * SLM_HEAD_DIM * sizeof(int32_t) + \
                              SLM_MLP * sizeof(int32_t) + \
                              4u * SLM_HIDDEN * sizeof(int32_t))

/* --- Tokenizer tables (bpe_tables.bin blob + its open-addressed hash) --- */
#define SLM_BPE_BLOB_MAX     524288u                    /* >= 400,489 B blob */
#define SLM_BPE_HT_BITS      16u
#define SLM_SZ_BPE_HT        (2u * (1u << SLM_BPE_HT_BITS) * sizeof(uint32_t))

/* ------------------------------------------------------------------ */
/* Cumulative region offsets (relative to DRAM_BASE).  Order is fixed;   */
/* inserting a region shifts everything after it, so this header and the  */
/* extractor must agree exactly.                                         */
/* ------------------------------------------------------------------ */
#define _SLM_ALIGNUP(x)       (((x) + (SLM_ALIGN - 1u)) & ~(SLM_ALIGN - 1u))

#define SLM_OFF_WTE           0x00000000UL
#define SLM_OFF_WPE           _SLM_ALIGNUP(SLM_OFF_WTE + SLM_SZ_WTE)
#define SLM_OFF_LN            _SLM_ALIGNUP(SLM_OFF_WPE + SLM_SZ_WPE)
#define SLM_OFF_EXP_LUT       _SLM_ALIGNUP(SLM_OFF_LN + SLM_SZ_LN_ALL)
#define SLM_OFF_TANH_LUT      _SLM_ALIGNUP(SLM_OFF_EXP_LUT + SLM_SZ_EXP_LUT)
#define SLM_OFF_NPU_WEIGHTS   _SLM_ALIGNUP(SLM_OFF_TANH_LUT + SLM_SZ_TANH_LUT)
#define SLM_OFF_NPU_LMHEAD    _SLM_ALIGNUP(SLM_OFF_NPU_WEIGHTS + SLM_SZ_NPU_WEIGHTS)
#define SLM_OFF_CMDSTREAM     _SLM_ALIGNUP(SLM_OFF_NPU_LMHEAD + SLM_SZ_NPU_LMHEAD)
#define SLM_OFF_KV_CACHE      _SLM_ALIGNUP(SLM_OFF_CMDSTREAM + SLM_SZ_CMDSTREAM_MAX)
#define SLM_OFF_ACT_SCRATCH   _SLM_ALIGNUP(SLM_OFF_KV_CACHE + SLM_SZ_KV_CACHE)
#define SLM_OFF_BPE_BLOB      _SLM_ALIGNUP(SLM_OFF_ACT_SCRATCH + SLM_SZ_ACT_SCRATCH)
#define SLM_OFF_BPE_HT        _SLM_ALIGNUP(SLM_OFF_BPE_BLOB + SLM_BPE_BLOB_MAX)

/* Total footprint (bytes) the layout reserves above DRAM_BASE. */
#define SLM_DRAM_BUDGET       _SLM_ALIGNUP(SLM_OFF_BPE_HT + SLM_SZ_BPE_HT)

/* Absolute-address helpers. */
#define SLM_ABS(off)          (DRAM_BASE + (off))

/* Compile-time sanity: every region must fit the 512 MiB software-visible DDR4
 * window and not overlap. */
_Static_assert(SLM_DRAM_BUDGET <= SLM_DRAM_WINDOW,
               "SLM DRAM layout exceeds the 512 MiB DDR4 window");
_Static_assert(SLM_OFF_WPE >= SLM_OFF_WTE + SLM_SZ_WTE, "WTE/WPE overlap");
_Static_assert(SLM_OFF_EXP_LUT >= SLM_OFF_LN + SLM_SZ_LN_ALL, "LN/EXP-LUT overlap");
_Static_assert(SLM_OFF_TANH_LUT >= SLM_OFF_EXP_LUT + SLM_SZ_EXP_LUT,
               "EXP/TANH-LUT overlap");
_Static_assert(SLM_OFF_NPU_WEIGHTS >= SLM_OFF_TANH_LUT + SLM_SZ_TANH_LUT,
               "TANH-LUT/NPU overlap");
_Static_assert(SLM_OFF_KV_CACHE >= SLM_OFF_CMDSTREAM + SLM_SZ_CMDSTREAM_MAX,
               "cmdstream/KV overlap");

#ifdef __cplusplus
}
#endif
#endif /* SLM_DRAM_LAYOUT_H */