/*
 * M85 byte-level BPE tokenizer -- see bpe_tokenizer.h.
 *
 * The encode path is a faithful port of models/bpe_reference.py:
 *   1. special-token split: occurrences of the added special-token content
 *      string become that token id (the tokenizers library splits on them);
 *   2. pre-tokenise each remaining segment with the GPT-2 pattern;
 *   3. per piece: UTF-8/ASCII bytes -> byte_to_id -> symbol ids;
 *   4. BPE: repeatedly merge the lowest-rank adjacent pair (all occurrences);
 *   5. emit the final symbol ids.
 *
 * pretok_piece_len() reproduces the GPT-2 pattern's ordered-alternation, ` ?`
 * space absorption and \s+(?!\S) backtracking for ASCII, validated on-target
 * against bpe_reference.py (0 mismatches over the cross-check corpus).
 */
#include "bpe_tokenizer.h"
#include <string.h>

/* ---- ASCII character classes (pre-tokenisation) -------------------------- */
static inline int cls_letter(unsigned char c)
{
	return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z');
}
static inline int cls_digit(unsigned char c)
{
	return c >= '0' && c <= '9';
}
static inline int cls_space(unsigned char c)
{
	return c == ' ' || c == '\t' || c == '\n' ||
	       c == '\v' || c == '\f' || c == '\r';
}
/* "other": not a letter, not a digit, not whitespace.  Bytes >= 0x80 land
 * here (ASCII-scoped tokenizer; see the header). */
static inline int cls_other(unsigned char c)
{
	return !cls_letter(c) && !cls_digit(c) && !cls_space(c);
}

/* Length of a GPT-2 contraction ('s 't 're 've 'm 'll 'd) at s, or 0.  The
 * second character after the apostrophe uniquely selects the merge, so this
 * switch is unambiguous. */
static uint32_t contraction_len(const char *s, uint32_t n)
{
	if (n < 2 || s[0] != '\'')
		return 0;
	unsigned char c1 = (unsigned char) s[1];
	switch (c1) {
	case 's': case 't': case 'm': case 'd':
		return 2;
	case 'r': case 'v':
		return (n >= 3 && s[2] == 'e') ? 3u : 0u;
	case 'l':
		return (n >= 3 && s[2] == 'l') ? 3u : 0u;
	default:
		return 0;
	}
}

/*
 * Length of the pre-tokenised piece starting at pos, faithful to the GPT-2
 * pattern
 *   's|'t|'re|'ve|'m|'ll|'d| ?\p{L}+| ?\p{N}+| ?[^\s\p{L}\p{N}]+|\s+(?!\S)|\s+
 * for ASCII input.  The alternatives are tried in order; the first that matches
 * wins.  The ` ?` of alternatives 2-4 absorbs at most one leading space, and
 * alternative 5's (?!\S) lookahead backtracking is reproduced exactly.
 */
static uint32_t pretok_piece_len(const char *s, uint32_t len, uint32_t pos)
{
	if (pos >= len)
		return 0;

	/* Alternative 1: contraction. */
	if ((unsigned char) s[pos] == '\'') {
		uint32_t cl = contraction_len(s + pos, len - pos);
		if (cl)
			return cl;
	}

	/* Alternatives 2/3/4: ` ?<run>, run = letters / digits / other.  A single
	 * character has exactly one class, so the class of the character after the
	 * optional space selects which alternative matches (no ordering ambiguity). */
	{
		uint32_t p = pos;
		if ((unsigned char) s[p] == ' ')
			p++;                     /* ` ? absorbs one leading space */
		if (p < len) {
			unsigned char r = (unsigned char) s[p];
			uint32_t q = p;
			if (cls_letter(r)) {
				while (q < len && cls_letter((unsigned char) s[q])) q++;
				return q - pos;
			} else if (cls_digit(r)) {
				while (q < len && cls_digit((unsigned char) s[q])) q++;
				return q - pos;
			} else if (cls_other(r)) {
				while (q < len && cls_other((unsigned char) s[q])) q++;
				return q - pos;
			}
			/* r is whitespace: alternatives 2-4 fail; fall through. */
		}
	}

	/* Alternatives 5/6: \s+.  Reached only when s[pos] is whitespace that the
	 * ` ?` above did not absorb into a run (i.e. followed by whitespace or
	 * end-of-string). */
	{
		uint32_t p = pos;
		while (p < len && cls_space((unsigned char) s[p]))
			p++;
		uint32_t run = p - pos;           /* >= 1 */
		if (p >= len)
			return run;                /* trailing whitespace: alt 5 matches all */
		/* Followed by non-whitespace: alt 5's greedy \s+ backtracks to run-1
		 * (lookahead sees whitespace there); run==1 cannot backtrack, so alt
		 * 6 matches the single space. */
		return (run >= 2u) ? run - 1u : 1u;
	}
}

/* ---- open-addressed hash (merge key -> rank) ---------------------------- */
static inline uint32_t ht_slot(const bpe_tokenizer_t *tok, uint32_t key)
{
	return (key * 2654435761u) >> (32 - tok->ht_bits);
}

static inline uint32_t ht_find(const bpe_tokenizer_t *tok, uint32_t key)
{
	uint32_t mask = (1u << tok->ht_bits) - 1u;
	uint32_t idx = ht_slot(tok, key);
	while (tok->ht_keys[idx] != BPE_HASH_EMPTY) {
		if (tok->ht_keys[idx] == key)
			return tok->ht_vals[idx];
		idx = (idx + 1u) & mask;
	}
	return BPE_HASH_EMPTY;                   /* not found */
}

int bpe_init(bpe_tokenizer_t *tok, const uint8_t *blob, size_t blob_len,
             uint32_t *hash_keys, uint32_t *hash_vals, uint32_t ht_bits)
{
	if (blob_len < 28u || ht_bits == 0u || ht_bits > 31u)
		return -1;
	const uint32_t *hdr = (const uint32_t *) blob;
	if (hdr[0] != BPE_BLOB_MAGIC || hdr[1] != BPE_BLOB_VERSION)
		return -1;

	uint32_t vocab_size  = hdr[2];
	uint32_t n_merges   = hdr[3];
	uint32_t special_id  = hdr[4];
	uint32_t special_len = hdr[5];

	size_t expected = 28u + 512u + (size_t) n_merges * 8u + special_len;
	if (blob_len < expected)
		return -1;

	const uint8_t *p = blob + 28u;
	const uint16_t *btid  = (const uint16_t *) p;  p += 512u;
	/* Merges are interleaved (key, result) pairs in rank order: pair i lives
	 * at merge_pairs[2*i], merge_pairs[2*i+1] (matches the generator's
	 * struct.pack("<2I", k, r) per merge). */
	const uint32_t *mpairs = (const uint32_t *) p;  p += (size_t) n_merges * 8u;
	const uint8_t  *special = p;

	tok->byte_to_id    = btid;
	tok->merge_pairs    = mpairs;
	tok->special_str   = special;
	tok->vocab_size     = vocab_size;
	tok->n_merges      = n_merges;
	tok->special_id     = special_id;
	tok->special_len    = special_len;
	tok->ht_keys        = hash_keys;
	tok->ht_vals        = hash_vals;
	tok->ht_bits        = ht_bits;

	/* Build the pair->rank hash. */
	memset(hash_keys, 0xFF, ((size_t) 1u << ht_bits) * sizeof(uint32_t));
	for (uint32_t i = 0; i < n_merges; i++) {
		uint32_t key = mpairs[2u * i];
		uint32_t idx = ht_slot(tok, key);
		uint32_t mask = (1u << ht_bits) - 1u;
		while (hash_keys[idx] != BPE_HASH_EMPTY)
			idx = (idx + 1u) & mask;
		hash_keys[idx] = key;
		hash_vals[idx] = i;
	}
	return 0;
}

/* ---- encode ----------------------------------------------------------- */
typedef struct {
	uint32_t *out;
	uint32_t  max;
	uint32_t  n;
} enc_out_t;

static inline void enc_put(enc_out_t *o, uint32_t id)
{
	if (o->n < o->max)
		o->out[o->n] = id;
	o->n++;
}

/* Pre-tokenise + BPE one segment, appending the resulting ids to o. */
static void encode_segment(const bpe_tokenizer_t *tok, const char *s,
                           uint32_t len, enc_out_t *o,
                           uint32_t *scratch)
{
	uint32_t pos = 0;
	while (pos < len) {
		uint32_t plen = pretok_piece_len(s, len, pos);
		if (plen == 0) {
			pos++;                    /* defensive: pattern covers all chars */
			continue;
		}
		/* bytes -> symbol ids */
		uint32_t n = plen;
		for (uint32_t i = 0; i < plen; i++)
			scratch[i] = tok->byte_to_id[(unsigned char) s[pos + i]];

		/* BPE: repeatedly merge the lowest-rank adjacent pair (all occurrences),
		 * mirroring bpe_reference._bpe_symbols. */
		while (n > 1u) {
			uint32_t best_rank = BPE_HASH_EMPTY;
			uint32_t best_a = 0, best_b = 0;
			int found = 0;
			for (uint32_t i = 0; i + 1u < n; i++) {
				uint32_t key = (scratch[i] << 16) | scratch[i + 1];
				uint32_t r = ht_find(tok, key);
				if (r != BPE_HASH_EMPTY && r < best_rank) {
					best_rank = r;
					best_a = scratch[i];
					best_b = scratch[i + 1];
					found = 1;
				}
			}
			if (!found)
				break;
			uint32_t result =
				tok->merge_pairs[2u * best_rank + 1u];
			uint32_t m = 0, i = 0;
			while (i < n) {
				if (i + 1u < n && scratch[i] == best_a &&
				    scratch[i + 1] == best_b) {
					scratch[m++] = result;
					i += 2u;
				} else {
					scratch[m++] = scratch[i];
					i++;
				}
			}
			n = m;
		}
		for (uint32_t i = 0; i < n; i++)
			enc_put(o, scratch[i]);
		pos += plen;
	}
}

uint32_t bpe_encode(const bpe_tokenizer_t *tok, const char *text, uint32_t len,
                    uint32_t *out_ids, uint32_t max_ids,
                    uint32_t *scratch, uint32_t scratch_syms)
{
	(void) scratch_syms;                /* caller guarantees scratch >= longest piece */
	enc_out_t o = { .out = out_ids, .max = max_ids, .n = 0 };

	if (tok->special_len == 0u) {
		encode_segment(tok, text, len, &o, scratch);
		return o.n;
	}

	/* Special-token split: every occurrence of the special content string becomes
	 * the special token id; the segments between them are BPE-encoded.  Mirrors
	 * bpe_reference.encode / Python str.split(special). */
	const char *p = text;
	const char *end = text + len;
	const char *seg_start = text;
	while (p + tok->special_len <= end) {
		if (memcmp(p, tok->special_str, tok->special_len) == 0) {
			encode_segment(tok, seg_start, (uint32_t) (p - seg_start),
				       &o, scratch);
			enc_put(&o, tok->special_id);
			p += tok->special_len;
			seg_start = p;
		} else {
			p++;
		}
	}
	encode_segment(tok, seg_start, (uint32_t) (end - seg_start), &o, scratch);
	return o.n;
}