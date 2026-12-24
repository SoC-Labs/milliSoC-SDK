/*
 * FW-LLM-001 Phase 4 -- TinyStories-1M M85 integer forward loop (C port).
 *
 * Bit-exact translation of models/sim_forward_int.py.  See slm_fwd.h for the
 * fixed-point contract and layering.  The M85 has NO FPU: every value is an
 * integer (activations Q16, attention scores Q8, softmax exp Q24) and the
 * GELU-tanh / softmax-exp use integer LUTs supplied by the caller.
 *
 * The Ethos-U85 runs the five matmul roles as int8-I/O subgraphs.  This module
 * does the Q16<->int8 boundary conversion and calls slm_fwd_t::run_npu (owned
 * by the platform layer) to move one subgraph's int8 input -> int8 output.
 * Subgraph index order matches models/build_slm_npu.py / npu_manifest.json:
 * per layer L, {qkv, out, fc1, fc2} occupy L*4 + {0,1,2,3}; lm_head is 32.
 */
#include "slm_fwd.h"

/* ------------------------------------------------------------------ */
/* Integer primitives -- THE rounding semantics the simulator mirrors.   */
/* ------------------------------------------------------------------ */

/* Round-half-up arithmetic right shift: floor(v / 2^shift + 0.5).
 * Mirrors sim_forward_int.rshift_round (numpy int64 >> is arithmetic). */
static inline int64_t slm_rshift_round(int64_t v, int shift)
{
	if (shift == 0)
		return v;
	return (v + ((int64_t)1 << (shift - 1))) >> shift;
}

/* Floor integer square root (Newton); mirrors sim_forward_int.isqrt_floor. */
static int64_t slm_isqrt_floor(int64_t n)
{
	if (n <= 0)
		return 0;
	int bits = 64 - __builtin_clzll((unsigned long long)n);
	int64_t y = (int64_t)1 << ((bits + 1) / 2);
	for (;;) {
		int64_t yn = (y + n / y) / 2;   /* n,y > 0: trunc == floor */
		if (yn >= y)
			break;
		y = yn;
	}
	return y;
}

/* Floor division a/b, b > 0 (C truncates toward zero; Python // floors). */
static inline int64_t slm_floor_div(int64_t a, int64_t b)
{
	int64_t q = a / b;
	if ((a % b) != 0 && (a < 0) != (b < 0))
		q--;
	return q;
}

/* round_div(a, b) = floor((2a + b) / (2b)), b > 0. */
static inline int64_t slm_round_div(int64_t a, int64_t b)
{
	return slm_floor_div(2 * a + b, 2 * b);
}

/* ------------------------------------------------------------------ */
/* Fixed-point boundary conversions (Q16 <-> int8).                    */
/* ------------------------------------------------------------------ */

/* Q16 -> int8: q = clamp(rshift_round(x * qin, 32) + zp_in, -128, 127). */
static inline int32_t slm_quant_q16_to_i8(int64_t x_q16, int64_t qin,
					   int32_t zp_in)
{
	int64_t q = slm_rshift_round(x_q16 * qin, 32) + zp_in;
	if (q < -128)
		q = -128;
	else if (q > 127)
		q = 127;
	return (int32_t)q;
}

/* int8 -> Q16: y = rshift_round((q - zp) * qout, 16). */
static inline int64_t slm_dequant_i8_to_q16(int32_t q, int64_t qout,
					     int32_t zp)
{
	return slm_rshift_round(((int64_t)q - zp) * qout, SLM_FRAC);
}

/* ------------------------------------------------------------------ */
/* GELU (tanh approximation) + integer tanh LUT.                      */
/* ------------------------------------------------------------------ */

/* Integer tanh LUT, Q16 linear interpolation; mirrors
 * sim_forward_int.tanh_lut_q16_int.  arg is Q16 clamped to +-2^19. */
static inline int64_t slm_tanh_lut_q16(int64_t arg_q16,
					const int32_t *tanh_lut)
{
	int64_t lim = (int64_t)1 << 19;
	int64_t a = arg_q16;
	if (a < -lim)
		a = -lim;
	if (a > lim)
		a = lim;
	int64_t pos_q16 = (a << 6) + ((int64_t)1 << 25);
	int64_t lo = pos_q16 >> 16;
	int64_t frac = pos_q16 & ((int64_t)1 << 16) - 1;
	if (lo < 0)
		lo = 0;
	if (lo > SLM_TANH_STEPS - 1)
		lo = SLM_TANH_STEPS - 1;
	int64_t tlo = tanh_lut[lo];
	int64_t thi = tanh_lut[lo + 1];
	return tlo + slm_rshift_round((thi - tlo) * frac, SLM_FRAC);
}

/* Integer gelu_new (tanh approx); mirrors sim_forward_int.gelu_q16_int.
 * x is Q16; returns Q16.  The cubic term clamps its input to +-2^20 to keep
 * x**3 inside int64; the linear term is left unclamped. */
static inline int64_t slm_gelu_q16(int64_t x, const int32_t *tanh_lut)
{
	int64_t lin = slm_rshift_round(x * SLM_GELU_C1_Q16, SLM_FRAC);
	int64_t clamp = (int64_t)1 << 20;
	int64_t xc = x;
	if (xc < -clamp)
		xc = -clamp;
	if (xc > clamp)
		xc = clamp;
	int64_t x3 = xc * xc * xc;
	int64_t cub = slm_rshift_round(slm_rshift_round(x3, 32) *
				       SLM_GELU_C2_Q16, SLM_FRAC);
	int64_t t = slm_tanh_lut_q16(lin + cub, tanh_lut);
	return slm_rshift_round(slm_rshift_round(x, 1) * (SLM_Q16 + t),
				SLM_FRAC);
}

/* ------------------------------------------------------------------ */
/* Softmax exp LUT.                                                   */
/* ------------------------------------------------------------------ */

/* exp(true_d) as Q(FRAC_EXP); d_q is the Q(SC_FRAC) score diff (<= 0).
 * Mirrors sim_forward_int.exp_lut (index clipped into the table). */
static inline int64_t slm_exp_lut(int64_t d_q, const int32_t *exp_lut)
{
	int64_t idx = d_q + SLM_EXP_OFF;
	if (idx < 0)
		idx = 0;
	if (idx > (int64_t)SLM_EXP_OFF)
		idx = (int64_t)SLM_EXP_OFF;
	return exp_lut[idx];
}

/* ------------------------------------------------------------------ */
/* LayerNorm (integer); mirrors sim_forward_int.ln_q16.                */
/* ------------------------------------------------------------------ */

static void slm_ln_q16(const int64_t *x, const int32_t *gamma,
		       const int32_t *beta, int64_t eps_int, int64_t *out)
{
	int64_t sum = 0;
	for (uint32_t i = 0; i < SLM_HIDDEN; i++)
		sum += x[i];
	int64_t mean = slm_rshift_round(sum, 6);

	int64_t dx[SLM_HIDDEN];
	int64_t ss = 0;
	for (uint32_t i = 0; i < SLM_HIDDEN; i++) {
		dx[i] = x[i] - mean;
		ss += dx[i] * dx[i];
	}
	int64_t var_int = slm_rshift_round(ss, 6);
	int64_t s = slm_isqrt_floor(var_int + eps_int);
	int64_t inv = (s > 0) ? slm_round_div((int64_t)1 << 32, s) : 0;

	for (uint32_t i = 0; i < SLM_HIDDEN; i++) {
		int64_t norm = slm_rshift_round(dx[i] * inv, SLM_FRAC);
		out[i] = slm_rshift_round(norm * gamma[i], SLM_FRAC) + beta[i];
	}
}

/* ------------------------------------------------------------------ */
/* NPU matmul helper.                                                  */
/* ------------------------------------------------------------------ */

/* Quantise x_q16 [in_dim] (Q16) -> int8 into f->npu_in, invoke the NPU subgraph
 * sg_idx, and leave its int8 output [out_dim] in f->npu_out.  The first
 * run_npu failure is latched in f->err (generation continues on garbage input
 * so the platform layer can still observe WHERE it failed); the boundary
 * constants come from f->bnd[sg_idx].
 *
 * Memory barriers around the NPU DMA are the run_npu callback's responsibility
 * (it owns the QBASE/poll and the cache/maintenance for the staging buffers);
 * this module keeps no CMSIS dependency. */
static int slm_npu_call(slm_fwd_t *f, uint32_t sg_idx, const int64_t *x_q16,
			uint32_t in_dim)
{
	const slm_sg_t *sg = &f->sg[sg_idx];
	const slm_bnd_t *b = &f->bnd[sg_idx];

	for (uint32_t i = 0; i < in_dim; i++)
		f->npu_in[i] = (int8_t)slm_quant_q16_to_i8(x_q16[i], b->qin,
								b->zp_in);

	int rc = f->run_npu(sg, f->npu_in, f->npu_out, f->run_npu_user);
	if (rc != 0 && f->err == 0)
		f->err = rc;
	return rc;
}

/* Dequantise f->npu_out[0:count] (int8) -> Q16 into y_q16, using bnd's
 * qout/zp_out. */
static void slm_dequant_out(slm_fwd_t *f, uint32_t sg_idx, uint32_t count,
			    int64_t *y_q16)
{
	const slm_bnd_t *b = &f->bnd[sg_idx];
	for (uint32_t i = 0; i < count; i++)
		y_q16[i] = slm_dequant_i8_to_q16((int32_t)f->npu_out[i],
						  b->qout, b->zp_out);
}

/* Subgraph index of a per-layer role (manifest order: L*4 + {qkv,out,fc1,fc2}). */
#define SLM_SG_QKV(L)  ((L) * 4u + 0u)
#define SLM_SG_OUT(L)  ((L) * 4u + 1u)
#define SLM_SG_FC1(L)  ((L) * 4u + 2u)
#define SLM_SG_FC2(L)  ((L) * 4u + 3u)
#define SLM_SG_LMHEAD  (SLM_N_LAYERS * 4u)

void slm_fwd_reset(slm_fwd_t *f)
{
	f->pos = 0;
	f->err = 0;
	uint32_t n = SLM_N_LAYERS * SLM_MAX_CTX * SLM_HIDDEN;
	for (uint32_t i = 0; i < n; i++) {
		f->K[i] = 0;
		f->V[i] = 0;
	}
}

int32_t slm_fwd_step(slm_fwd_t *f, int32_t token_id)
{
	const uint32_t pos = f->pos;
	int64_t * const x = f->x;

	/* ---- embedding: x = dequant(wte[token]) + dequant(wpe[pos]) ---- */
	{
		const int8_t *wte_row = &f->wte[(uint32_t)token_id * SLM_HIDDEN];
		const int8_t *wpe_row = &f->wpe[pos * SLM_HIDDEN];
		for (uint32_t i = 0; i < SLM_HIDDEN; i++)
			x[i] = slm_dequant_i8_to_q16((int32_t)wte_row[i],
						      SLM_WTE_QOUT, SLM_WTE_ZP)
			     + slm_dequant_i8_to_q16((int32_t)wpe_row[i],
						    SLM_WPE_QOUT, SLM_WPE_ZP);
	}

	for (uint32_t L = 0; L < SLM_N_LAYERS; L++) {
		/* ---- attention-block LayerNorm (ln_1) ---- */
		const int32_t *g1 = &f->ln[(2u * L) * 2u * SLM_HIDDEN];
		const int32_t *b1 = g1 + SLM_HIDDEN;
		slm_ln_q16(x, g1, b1, SLM_LN_EPS_Q32, f->h);

		/* ---- fused QKV projection (NPU): h Q16[64] -> int8[192] ---- */
		(void)slm_npu_call(f, SLM_SG_QKV(L), f->h, SLM_HIDDEN);
		/* q/k/v views into the NPU output staging buffer (valid until the
		 * next slm_npu_call overwrites it -- the attention below reads q
		 * before the O-projection call). */
		const int8_t *q = &f->npu_out[0];
		const int8_t *k = &f->npu_out[SLM_HIDDEN];
		const int8_t *v = &f->npu_out[2u * SLM_HIDDEN];
		{
			int8_t *Krow = &f->K[(L * SLM_MAX_CTX + pos) * SLM_HIDDEN];
			int8_t *Vrow = &f->V[(L * SLM_MAX_CTX + pos) * SLM_HIDDEN];
			for (uint32_t i = 0; i < SLM_HIDDEN; i++) {
				Krow[i] = k[i];
				Vrow[i] = v[i];
			}
		}

		/* ---- attention: int8 scores -> Q8, integer softmax, Q16 sum ---- */
		{
			const int64_t MS = f->MS[L];
			const int64_t SV = f->SV[L];
			const int32_t zp = f->bnd[SLM_SG_QKV(L)].zp_out;
			int8_t *Klay = &f->K[L * SLM_MAX_CTX * SLM_HIDDEN];
			int8_t *Vlay = &f->V[L * SLM_MAX_CTX * SLM_HIDDEN];

			for (uint32_t hh = 0; hh < SLM_N_HEADS; hh++) {
				const uint32_t base = hh * SLM_HEAD_DIM;
				/* q for this head, zero-point removed (Q-int). */
				int64_t qh[SLM_HEAD_DIM];
				for (uint32_t d = 0; d < SLM_HEAD_DIM; d++)
					qh[d] = (int64_t)q[base + d] - zp;

				/* scores over positions 0..pos */
				int64_t max_score = INT64_MIN;
				for (uint32_t j = 0; j <= pos; j++) {
					int64_t dot = 0;
					const int8_t *Kj = &Klay[(j * SLM_HIDDEN) + base];
					for (uint32_t d = 0; d < SLM_HEAD_DIM; d++)
						dot += ((int64_t)Kj[d] - zp) * qh[d];
					int64_t sc = slm_rshift_round(dot * MS, SLM_FRAC);
					f->scores[j] = sc;
					if (sc > max_score)
						max_score = sc;
				}
				/* softmax exp + denominator */
				int64_t den = 0;
				for (uint32_t j = 0; j <= pos; j++) {
					int64_t e = slm_exp_lut(f->scores[j] - max_score,
							       f->exp_lut);
					f->expq[j] = e;
					den += e;
				}
				/* weighted sum of V (raw int8) -> Q16 attn */
				for (uint32_t d = 0; d < SLM_HEAD_DIM; d++) {
					int64_t num = 0;
					for (uint32_t j = 0; j <= pos; j++) {
						int64_t vq = (int64_t)Vlay[(j * SLM_HIDDEN) + base + d] - zp;
						num += f->expq[j] * (vq * SV);
					}
					f->attn[base + d] = slm_round_div(num, den);
				}
			}
		}

		/* ---- O projection (NPU): attn Q16[64] -> Q16[64]; residual ---- */
		(void)slm_npu_call(f, SLM_SG_OUT(L), f->attn, SLM_HIDDEN);
		slm_dequant_out(f, SLM_SG_OUT(L), SLM_HIDDEN, f->h2);
		for (uint32_t i = 0; i < SLM_HIDDEN; i++)
			x[i] += f->h2[i];

		/* ---- MLP block: LN2 -> FC1 (NPU) -> GELU -> FC2 (NPU) ---- */
		{
			const int32_t *g2 = &f->ln[(2u * L + 1u) * 2u * SLM_HIDDEN];
			const int32_t *b2 = g2 + SLM_HIDDEN;
			slm_ln_q16(x, g2, b2, SLM_LN_EPS_Q32, f->h2);

			(void)slm_npu_call(f, SLM_SG_FC1(L), f->h2, SLM_HIDDEN);
			slm_dequant_out(f, SLM_SG_FC1(L), SLM_MLP, f->fc1);
			for (uint32_t i = 0; i < SLM_MLP; i++)
				f->gel[i] = slm_gelu_q16(f->fc1[i], f->tanh_lut);

			(void)slm_npu_call(f, SLM_SG_FC2(L), f->gel, SLM_MLP);
			slm_dequant_out(f, SLM_SG_FC2(L), SLM_HIDDEN, f->h2);
			for (uint32_t i = 0; i < SLM_HIDDEN; i++)
				x[i] += f->h2[i];
		}
	}

	/* ---- final LayerNorm + lm_head (NPU) + argmax ---- */
	{
		const int32_t *gf = &f->ln[(2u * SLM_N_LAYERS) * 2u * SLM_HIDDEN];
		const int32_t *bf = gf + SLM_HIDDEN;
		slm_ln_q16(x, gf, bf, SLM_LN_EPS_Q32, f->h);

		(void)slm_npu_call(f, SLM_SG_LMHEAD, f->h, SLM_HIDDEN);
		/* Greedy argmax over the int8 logits (dequant is monotonic, so
		 * argmax(int8) == argmax(Q16); first maximum wins, as numpy). */
		int32_t best = 0;
		int32_t best_val = (int32_t)f->npu_out[0];
		for (uint32_t i = 1; i < SLM_VOCAB; i++) {
			int32_t val = (int32_t)f->npu_out[i];
			if (val > best_val) {
				best_val = val;
				best = (int32_t)i;
			}
		}
		f->pos = pos + 1u;
		return best;
	}
}