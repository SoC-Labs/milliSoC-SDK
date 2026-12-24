/*
 * milliSoC FW-LLM-001 Phase 1: SD -> DRAM model-load pipeline (Cortex-M85 side)
 *
 * Validates the Phase 1 loader path end to end: MVL1 model images reach a
 * reserved DRAM window (0x9000_0000) through the FAT32 SD card, with the
 * MVL1 header, CRC32 and byte-exact fidelity checked on the loaded copy.
 * Self-contained: it creates its own files under /models/ and deletes them
 * at the end, leaving the card exactly as it was found.
 *
 * Sections (plan: plans/fw_llm_001_slm_demonstrator.md, Phase 1):
 *
 *   [0] FAT32 mount + card geometry.
 *   [1] Ensure the /models directory exists (f_mkdir; FR_EXIST is fine) and
 *       list its contents (shows any pre-staged user files).
 *   [2] Synthetic MVL1 round-trip (the exit-criteria core): build a valid
 *       MVL1 image in a DRAM staging buffer (96-byte header + pattern payload,
 *       CRC32 with exactly the semantics tools/model_to_image.py uses), write
 *       it to /models/SLMDEMO.MVL, read it back into the reserved DRAM load
 *       window in chunks (fixed ofs += br loop), then verify size, magic,
 *       header consistency, CRC32 and byte-exact fidelity.  Times the write
 *       and the read (M85 DWT @ 30 MHz) and reports MB/s.
 *   [3] Negative tests (each must be detected cleanly, without a hang):
 *         [3a] payload corruption  -> CRC32 mismatch reported
 *         [3b] bad magic           -> header check rejects the image
 *         [3c] missing file        -> FR_NO_FILE
 *   [4] Real-model round-trip (when an MVL1 image is embedded in flash at
 *       MODEL_FLASH_BASE via APPEND_MODEL=1): flash XiP -> DRAM staging ->
 *       /models/<NAME>.MVL -> DRAM load window; verifies the flash source
 *       CRC, then the loaded copy's header/CRC32 and byte-exact fidelity
 *       against the flash source, and reports MACs + I/O sizes.  Skipped
 *       (informational, not a failure) when no model is in flash.
 *   [6] SD-start user model (the real flow): if the operator has loaded a
 *       model onto the card at /models/<8.3 name>, stream it SD->DRAM into
 *       the load window and verify the MVL1 header + CRC32.  Strictly
 *       read-only (cleanup never deletes the user's file).  Informational
 *       skip when absent.  Runs before [5] cleanup.
 *   [7] Phase 2 -- NPU run, weights in DRAM: runs the SD-loaded model on the
 *       Ethos-U85 with BASEP_ARRAY[weight_region] pointed at the weight region
 *       inside the DRAM load window (the stream's weight offsets are 0-based
 *       from the weight base, so the same image needs no recompilation);
 *       feature maps/scratch stay in shared SRAM.  Two command-fetch variants
 *       ([7a] SRAM copy, [7b] DRAM) for attribution, then a PMU + M85-DWT
 *       benchmark of [7b].  Requires the per-model test vectors
 *       (MODEL_VECTORS_HEADER, mandatory).  Skipped when the compiled-in
 *       vectors are the LLM token format (no MODEL_TEST_COUNT).
 *   [8] Phase 4 -- on-target TinyStories-1M generation: streams the master
 *       weight blob (slm_weights.bin, laid out exactly as slm_dram_layout.h)
 *       SD -> DRAM, verifies size + CRC32, then runs the M85 integer forward
 *       loop (libs/common/slm/slm_fwd.c) with the Ethos-U85 executing the 33
 *       matmul subgraphs, generating LLM_GEN_TOKENS tokens per LLM prompt and
 *       printing them against the host reference streams (llm_expected_tokens;
 *       coherence is judged by fluency, not token-exact match).  Requires the
 *       LLM token vectors (MODEL=tinystories_1m_dynamic) and the blob on the
 *       card at 0:/models/SLM_WTS.BIN; skipped informationally otherwise.
 *   [5] Cleanup: unlink everything created, verify the files are gone and
 *       (if this run created /models and it is now empty) remove it.  The
 *       card is left exactly as it was found.
 *
 * Buffer placement: the SDIO controller's internal DMA is an external bus
 * master; multi-sector transfers go directly over the system bus with the
 * caller's buffer address.  The file-data buffers therefore live in DRAM
 * (0x9000_0000), 32-byte aligned by construction.  The FatFs work-area
 * objects (FATFS/FIL) are only touched by CPU stores and stay in DTCM .bss.
 * The driver's cache shims are no-ops in the current configuration
 * (M85 D-cache disabled, __DCACHE_PRESENT == 0).
 *
 * Result protocol: TEST_ID=FW-LLM-001 markers + a final
 * "*** TEST PASS/FAIL ***" line; tools/hw_run.py exits non-zero on any
 * FAIL line.  NOTE: expected negative-test outcomes are phrased as
 * "... OK (expected)" and never contain the word FAIL, so hw_run.py's
 * FAIL-line detection only trips on genuine failures.
 */

#include "millisoc_platform_m.h"
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "ff.h"
#include "diskio.h"
#include "sdiodrv.h"
#include "ethos_u85.h"

/* Phase 2 ([7]) test vectors: model_test_inputs / model_test_expected and the
 * MODEL_TEST_* macros come from models/vectors/<MODEL>.h (the Makefile forwards
 * -DMODEL_VECTORS_HEADER and -I for this app; the build errors out when the
 * header is missing). */
#ifdef MODEL_VECTORS_HEADER
#include MODEL_VECTORS_HEADER
#endif

/* Phase 4 ([8]): the M85 integer forward loop (libs/common/slm/slm_fwd.c, a
 * bit-exact port of models/sim_forward_int.py) and the master-blob identity
 * (models/extract_slm_weights.py -> slm_blob_info.h).  LLM_PROMPT_COUNT is
 * defined only by the LLM token vector header (tinystories_1m_dynamic.h), so
 * section [8] compiles in exactly when the build carries those vectors. */
#ifdef LLM_PROMPT_COUNT
#include "slm_blob_info.h"
#include "slm_fwd.h"
#endif

#ifndef DRAM_BASE
#define DRAM_BASE		0x90000000UL
#endif

/* M85 core clock, the DWT wall-clock reference (30 MHz on the current
 * FPGA -- see AGENTS.md). */
#ifndef M85_CLOCK_HZ
#define M85_CLOCK_HZ		30000000UL
#endif

/* Flash offset of an APPEND_MODEL=1-embedded model image; the Makefile
 * forwards -DMODEL_FLASH_BASE=$(MODEL_FLASH_BASE) for this app. */
#ifdef MODEL_FLASH_BASE
#define SLM_FLASH_MODEL_OFFSET	MODEL_FLASH_BASE
#else
#define SLM_FLASH_MODEL_OFFSET	0x008000UL
#endif

/* Model name used to derive the 8.3 card file name (ffconf.h has
 * FF_USE_LFN=0): uppercased, base truncated to 8 chars, ".MVL" extension.
 * The Makefile forwards -DSLM_MODEL_NAME="$(MODEL)" for this app. */
#ifndef SLM_MODEL_NAME
#define SLM_MODEL_NAME		"none"
#endif

/* Synthetic MVL1 image size for the round-trip test. */
#ifndef SLM_SYNTH_KB
#define SLM_SYNTH_KB		256u
#endif

/* Per-call f_read() chunk size for the streamed load. */
#ifndef SLM_READ_CHUNK_KB
#define SLM_READ_CHUNK_KB	32u
#endif

/* Per-call f_write() chunk size (0 = one f_write for the whole file).
 * 32 KiB matches the granularity sdio_perf uses. */
#ifndef SLM_WRITE_CHUNK_KB
#define SLM_WRITE_CHUNK_KB	32u
#endif

/* Reserved DRAM regions: the load window receives the round-tripped image;
 * the staging buffer holds the source image.  Both overridable -D. */
#ifndef SLM_LOAD_WINDOW
#define SLM_LOAD_WINDOW		0x100000UL	/* 1 MiB */
#endif
#ifndef SLM_STAGE_SIZE
#define SLM_STAGE_SIZE		0x100000UL	/* 1 MiB */
#endif

#define SLM_LOAD_WIN_BASE	DRAM_BASE
#define SLM_STAGE_BASE		(DRAM_BASE + SLM_LOAD_WINDOW)

#define SLM_READ_CHUNK		((FSIZE_t)(SLM_READ_CHUNK_KB) * 1024u)
#define SLM_WRITE_CHUNK		((uint32_t)(SLM_WRITE_CHUNK_KB) * 1024u)
#define SLM_SYNTH_SIZE		((uint32_t)(SLM_SYNTH_KB) * 1024u)
#define SLM_CMD_SIZE		4096u

/* Position-dependent pattern: catches misalignment, repeats/wraps, inversions
 * and stuck-at bytes (same as sdio_dram/sdio_perf). */
#define TST_PATTERN(i)	((uint8_t)((i) ^ ((i) >> 8) ^ 0xA5))

/* MVL1 image header -- must match tools/model_to_image.py (24 x uint32). */
#define MODEL_IMAGE_MAGIC	0x314C564DUL	/* "MVL1" little-endian */
#define MODEL_IMAGE_VERSION	1UL
#define MODEL_IMAGE_HDR_SIZE	96U

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t header_size;
    uint32_t image_size;
    uint32_t cmd_offset;
    uint32_t cmd_size;
    uint32_t weight_offset;
    uint32_t weight_size;
    uint32_t weight_region;
    uint32_t scratch_region;
    uint32_t scratch_size;
    uint32_t scratch_fast_region;
    uint32_t scratch_fast_size;
    uint32_t input_region;
    uint32_t input_offset;
    uint32_t input_size;
    uint32_t output_region;
    uint32_t output_offset;
    uint32_t output_size;
    uint32_t arena_size;
    uint32_t crc32;
    uint32_t macs;
    uint32_t reserved1;
    uint32_t reserved2;
} model_image_header_t;

typedef char model_image_header_size_check[
    (sizeof(model_image_header_t) == MODEL_IMAGE_HDR_SIZE) ? 1 : -1];

static int slm_failures;

/* FatFs work area + file object (DTCM .bss; CPU-store only). */
static FATFS slm_fs;
static FIL slm_fil;

/* Tracks whether this run created the /models directory, for cleanup. */
static int models_dir_created;
static int created_real;
/* Set by section [6] when a user-loaded card model was verified in the DRAM
 * load window; gates the Phase 2 NPU run (section [7]). */
static int card_model_loaded;

/* Diagnostic fault trap (as in sdio_dram): an M85 access to a window the
 * bitstream does not decode raises a BusFault and would hang silently. */
__attribute__((used)) void HardFault_Handler(void)
{
	printf("M85: HARD FAULT CFSR=0x%08lx HFSR=0x%08lx BFAR=0x%08lx "
	       "MMAR=0x%08lx\n",
	       (unsigned long)SCB->CFSR, (unsigned long)SCB->HFSR,
	       (unsigned long)SCB->BFAR, (unsigned long)SCB->MMFAR);
	while (1) {
		__asm volatile("WFI");
	}
}

static const char *sdio_fr_name(FRESULT fr)
{
	switch (fr) {
	case FR_OK:			return "FR_OK";
	case FR_DISK_ERR:		return "FR_DISK_ERR";
	case FR_INT_ERR:			return "FR_INT_ERR";
	case FR_NOT_READY:		return "FR_NOT_READY";
	case FR_NO_FILE:			return "FR_NO_FILE";
	case FR_NO_PATH:			return "FR_NO_PATH";
	case FR_INVALID_NAME:		return "FR_INVALID_NAME";
	case FR_DENIED:			return "FR_DENIED";
	case FR_EXIST:			return "FR_EXIST";
	case FR_INVALID_OBJECT:		return "FR_INVALID_OBJECT";
	case FR_WRITE_PROTECTED:	return "FR_WRITE_PROTECTED";
	case FR_INVALID_DRIVE:		return "FR_INVALID_DRIVE";
	case FR_NOT_ENABLED:		return "FR_NOT_ENABLED";
	case FR_NO_FILESYSTEM:		return "FR_NO_FILESYSTEM";
	case FR_TIMEOUT:			return "FR_TIMEOUT";
	case FR_LOCKED:			return "FR_LOCKED";
	case FR_NOT_ENOUGH_CORE:	return "FR_NOT_ENOUGH_CORE";
	case FR_TOO_MANY_OPEN_FILES:	return "FR_TOO_MANY_OPEN_FILES";
	case FR_INVALID_PARAMETER:	return "FR_INVALID_PARAMETER";
	default:			return "FR_???";
	}
}

static void fail_section(const char *what)
{
	printf("M85: [section %s] ... FAIL\n", what);
	slm_failures++;
}

static void pass_section(const char *what)
{
	printf("M85: [section %s] ... PASS\n", what);
}

static int dwt_cycles_init(void)
{
	CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
	DWT->CYCCNT = 0u;
	DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
	return (DWT->CTRL & DWT_CTRL_CYCCNTENA_Msk) != 0u;
}

/* Integer-only rate reporting: bps = bytes * clock / cycles, printed as
 * %lu.%03lu MB/s (no FPU in this configuration; same as sdio_perf). */
static uint32_t report_rate(const char *label, uint32_t bytes,
			    uint32_t cycles)
{
	uint64_t bps = 0;

	if (cycles != 0)
		bps = ((uint64_t)bytes * (uint64_t)M85_CLOCK_HZ) / cycles;
	printf("M85: %s: %lu bytes in %lu cycles (%lu.%03lu s @ %lu Hz) "
	       "-> %lu.%03lu MB/s\n",
	       label, (unsigned long)bytes, (unsigned long)cycles,
	       (unsigned long)((uint64_t)cycles / M85_CLOCK_HZ),
	       (unsigned long)(((uint64_t)cycles * 1000u) / M85_CLOCK_HZ
			      % 1000u),
	       (unsigned long)M85_CLOCK_HZ,
	       (unsigned long)(bps / 1000000u),
	       (unsigned long)((bps / 1000u) % 1000u));
	return (uint32_t)(bps / 1000u);	/* MB/s x 1000, for the summary */
}

/* Standard CRC-32 (poly 0xEDB88320, reflected), zlib.crc32 semantics:
 * chain crc32_bytes() over the payload pieces and finalise with one
 * inversion.  Identical to tools/model_to_image.py's zlib.crc32(cmd+weights)
 * and to the u85_model verification path. */
static uint32_t crc32_bytes(uint32_t crc, const uint8_t *data, uint32_t len)
{
	uint32_t i;
	uint32_t bit;

	for (i = 0; i < len; i++) {
		crc ^= (uint32_t)data[i];
		for (bit = 0; bit < 8; bit++)
			crc = (crc >> 1) ^
			      (0xEDB88320UL & (0UL - (crc & 1UL)));
	}
	return crc;
}

static uint32_t image_crc32(const uint8_t *img,
			    const model_image_header_t *h)
{
	uint32_t crc = 0xFFFFFFFFUL;

	crc = crc32_bytes(crc, img + h->cmd_offset, h->cmd_size);
	crc = crc32_bytes(crc, img + h->weight_offset, h->weight_size);
	return crc ^ 0xFFFFFFFFUL;
}

/* Header sanity: magic, version, sizes and in-image offsets consistent with
 * the actual file size. */
static int header_sane(const model_image_header_t *h, uint32_t file_size)
{
	if (h->magic != MODEL_IMAGE_MAGIC)
		return 0;
	if (h->version != MODEL_IMAGE_VERSION)
		return 0;
	if (h->header_size != MODEL_IMAGE_HDR_SIZE)
		return 0;
	if (h->image_size != file_size)
		return 0;
	if (h->image_size < MODEL_IMAGE_HDR_SIZE)
		return 0;
	if (h->cmd_offset + h->cmd_size > h->image_size)
		return 0;
	if (h->weight_offset + h->weight_size > h->image_size)
		return 0;
	return 1;
}

/* Derive the 8.3 card file name for a model: uppercased base truncated to
 * 8 chars (ffconf.h FF_USE_LFN=0), ".MVL" extension.  "w1_test" ->
 * "W1_TEST.MVL"; longer names truncate (documented in models/README.md). */
static void sfn83_name(char *out, const char *model)
{
	size_t n = 0;

	for (; model[n] != '\0' && n < 8u && model[n] != '.'; n++) {
		char c = model[n];

		if (c >= 'a' && c <= 'z')
			c = (char)(c - 'a' + 'A');
		out[n] = c;
	}
	out[n++] = '.';
	out[n++] = 'M';
	out[n++] = 'V';
	out[n++] = 'L';
	out[n] = '\0';
}

/* Fill the whole buffer with the position-dependent pattern. */
static void fill_pattern(uint8_t *b, size_t len)
{
	for (size_t i = 0; i < len; i++)
		b[i] = TST_PATTERN(i);
}

/*
 * Build a valid synthetic MVL1 image in buf (total bytes = image_size),
 * mirroring tools/model_to_image.py's layout: 96-byte header, command
 * stream at +96, weights 64-byte aligned after it.  The header crc32 field
 * is computed with the same semantics as the packer (zlib.crc32 of
 * cmd ++ weights, padding between them excluded).  Returns the image size.
 */
static uint32_t build_synth_image(uint8_t *buf, uint32_t total)
{
	model_image_header_t *h = (model_image_header_t *)(uintptr_t)buf;
	uint32_t cmd_off = MODEL_IMAGE_HDR_SIZE;
	uint32_t cmd_sz = SLM_CMD_SIZE;
	uint32_t w_off = (cmd_off + cmd_sz + 63u) & ~63u;
	uint32_t w_sz;

	fill_pattern(buf, total);

	w_sz = total - w_off;

	h->magic = MODEL_IMAGE_MAGIC;
	h->version = MODEL_IMAGE_VERSION;
	h->header_size = MODEL_IMAGE_HDR_SIZE;
	h->image_size = total;
	h->cmd_offset = cmd_off;
	h->cmd_size = cmd_sz;
	h->weight_offset = w_off;
	h->weight_size = w_sz;
	h->weight_region = 0;
	h->scratch_region = 0;
	h->scratch_size = 0;
	h->scratch_fast_region = 0;
	h->scratch_fast_size = 0;
	h->input_region = 0;
	h->input_offset = 0;
	h->input_size = 0;
	h->output_region = 0;
	h->output_offset = 0;
	h->output_size = 0;
	h->arena_size = 0;
	h->crc32 = image_crc32(buf, h);
	h->macs = 0;
	h->reserved1 = 0;
	h->reserved2 = 0;
	return total;
}

/*
 * Write src (len bytes) to path; times only the f_write() calls.  chunk=0
 * writes the whole file with one f_write() call; chunk>0 writes in
 * chunk-sized calls (the granularity sdio_perf uses).  Returns FR_OK on
 * success.
 */
static FRESULT write_file_from(const char *path, const uint8_t *src,
			       uint32_t len, uint32_t chunk, uint32_t *cycles)
{
	FRESULT fr = f_open(&slm_fil, path, FA_CREATE_ALWAYS | FA_WRITE);
	uint32_t total = 0;
	uint32_t cyc0;

	if (fr != FR_OK)
		return fr;

	cyc0 = DWT->CYCCNT;
	for (uint32_t off = 0; off < len; ) {
		uint32_t n = len - off;
		UINT bw = 0;

		if (chunk != 0 && n > chunk)
			n = chunk;
		fr = f_write(&slm_fil, src + off, n, &bw);
		if (fr != FR_OK || bw != n)
			break;		/* short write / error */
		off += n;
		total += bw;
	}
	*cycles = DWT->CYCCNT - cyc0;
	f_close(&slm_fil);

	if (fr == FR_OK && total != len)
		fr = FR_DISK_ERR;	/* short write */
	return fr;
}

/*
 * First byte-shift k such that got[0..n) == want[k..k+n); -1 if none.
 * Scans only the first n bytes (a data-path shift is uniform).
 */
static int32_t scan_shift(const uint8_t *got, const uint8_t *want,
			  uint32_t n, uint32_t max_shift)
{
	for (uint32_t k = 0; k <= max_shift; k++) {
		uint32_t i = 0;

		while (i < n && got[i] == want[k + i])
			i++;
		if (i >= n)
			return (int32_t)k;
	}
	return -1;
}

/* CPU-store round-trip sanity for one memory region: write the position
 * pattern, read it back, count mismatches. */
static int cpu_probe_region(uintptr_t addr, uint32_t len, const char *label)
{
	uint8_t *b = (uint8_t *)(uintptr_t)addr;
	uint32_t bad = 0;

	for (uint32_t i = 0; i < len; i++)
		b[i] = TST_PATTERN(i);
	for (uint32_t i = 0; i < len; i++) {
		if (b[i] != TST_PATTERN(i))
			bad++;
	}
	printf("M85: [D] CPU probe %s @ 0x%08lx (%u bytes): %s\n", label,
	       (unsigned long)addr, (unsigned)len,
	       bad ? "MISMATCH" : "OK");
	return bad == 0;
}

static FRESULT stream_file_to_window(const char *path, uint8_t *win,
				     uint32_t win_size, uint32_t *cycles,
				     uint32_t *bytes_read);

/*
 * Mechanism diagnostic: write SLM_SYNTH_SIZE bytes of pattern from the DRAM
 * staging buffer to path under the given SDMULTI/write-chunking, read it
 * back into the load window under the given read SDMULTI, and compare
 * against the staging pattern (with a byte-shift scan).  Informational
 * only -- does not affect the pass/fail tally.
 */
static void diag_roundtrip(const char *path, int w_sdmulti, uint32_t w_chunk,
			   int r_sdmulti, const char *label)
{
	uint8_t *stage = (uint8_t *)(uintptr_t)SLM_STAGE_BASE;
	uint8_t *win = (uint8_t *)(uintptr_t)SLM_LOAD_WIN_BASE;
	int saved_sdmulti = SDMULTI;
	uint32_t cyc = 0, bytes = 0;
	FRESULT fr;
	int32_t shift;

	build_synth_image(stage, SLM_SYNTH_SIZE);

	SDMULTI = w_sdmulti;
	fr = write_file_from(path, stage, SLM_SYNTH_SIZE, w_chunk, &cyc);
	SDMULTI = r_sdmulti;
	if (fr == FR_OK)
		fr = stream_file_to_window(path, win, SLM_LOAD_WINDOW, &cyc,
					    &bytes);
	SDMULTI = saved_sdmulti;

	if (fr != FR_OK || bytes != SLM_SYNTH_SIZE) {
		printf("M85: [D] %s: transfer error (%s, %u/%u bytes)\n",
		       label, sdio_fr_name(fr), (unsigned)bytes,
		       (unsigned)SLM_SYNTH_SIZE);
		return;
	}

	shift = scan_shift(win, stage, 4096, 1024);
	printf("M85: [D] %s: wSDMULTI=%d wchunk=%u rSDMULTI=%d -> %s "
	       "(shift=%ld) win[0..3]=%02x %02x %02x %02x stage[0..3]=%02x "
	       "%02x %02x %02x\n",
	       label, w_sdmulti, (unsigned)w_chunk / 1024u, r_sdmulti,
	       (shift == 0) ? "identical" : ((shift > 0) ? "SHIFTED" : "mismatch"),
	       (long)shift, win[0], win[1], win[2], win[3],
	       stage[0], stage[1], stage[2], stage[3]);

	/* Structure dump: win vs the expected pattern P(i)=i^(i>>8)^0xA5 and
	 * its bit7-flipped variant, plus where (if anywhere) the MVL1 magic
	 * landed in the window. */
	{
		uint32_t n_eq_P = 0, n_eq_Px80 = 0, n_eq_Pshift = 0;
		uint32_t magic_off = 0xFFFFFFFFu;

		for (uint32_t i = 0; i < 4096; i++) {
			uint8_t p = (uint8_t)(i ^ (i >> 8) ^ 0xA5);

			if (win[i] == p)
				n_eq_P++;
			if (win[i] == (uint8_t)(p ^ 0x80))
				n_eq_Px80++;
			if (i + 128 < 4096 &&
			    win[i] == (uint8_t)((i + 128) ^ ((i + 128) >> 8)
					       ^ 0xA5))
				n_eq_Pshift++;
		}
		for (uint32_t i = 0; i + 4 <= 65536 &&
				magic_off == 0xFFFFFFFFu; i++) {
			if (win[i] == 0x4D && win[i + 1] == 0x56 &&
			    win[i + 2] == 0x4C && win[i + 3] == 0x31)
				magic_off = i;
		}
		printf("M85: [D] %s: win[0..31]=", label);
		for (int i = 0; i < 32; i++)
			printf("%02x ", win[i]);
		printf("\nM85: [D] %s: stage[0..31]=", label);
		for (int i = 0; i < 32; i++)
			printf("%02x ", stage[i]);
		printf("\nM85: [D] %s: win[124..131]=", label);
		for (int i = 124; i < 132; i++)
			printf("%02x ", win[i]);
		printf("\nM85: [D] %s: win[380..387]=", label);
		for (int i = 380; i < 388; i++)
			printf("%02x ", win[i]);
		printf("\nM85: [D] %s: win[508..515]=", label);
		for (int i = 508; i < 516; i++)
			printf("%02x ", win[i]);
		printf("\nM85: [D] %s: census win[0..4095]: ==P(i): %u, "
		       "==P(i)^0x80: %u, ==P(i+128): %u, MVL1 magic first "
		       "at: %u\n",
		       label, (unsigned)n_eq_P, (unsigned)n_eq_Px80,
		       (unsigned)n_eq_Pshift,
		       (magic_off == 0xFFFFFFFFu) ? 0xFFFFFFFFu :
		       (unsigned)magic_off);
	}
}

/*
 * Stream the whole file at path into the DRAM load window in
 * SLM_READ_CHUNK_KB chunks (the fixed ofs += br read loop).  Pre-fills the
 * destination with a sentinel so a no-op read cannot pass, and times only
 * the f_read() calls.  Returns FR_OK with *bytes_read set, or the FatFs
 * error (FR_DENIED if the file exceeds the window).
 */
static FRESULT stream_file_to_window(const char *path, uint8_t *win,
				     uint32_t win_size, uint32_t *cycles,
				     uint32_t *bytes_read)
{
	FRESULT fr = f_open(&slm_fil, path, FA_READ);
	FSIZE_t size;
	FSIZE_t ofs = 0;
	uint32_t cyc0;

	*bytes_read = 0;
	*cycles = 0;
	if (fr != FR_OK)
		return fr;

	size = f_size(&slm_fil);
	if ((uint32_t)size > win_size) {
		f_close(&slm_fil);
		return FR_DENIED;
	}

	memset(win, 0x33, (size_t)size);	/* sentinel pre-fill */

	cyc0 = DWT->CYCCNT;
	for (;;) {
		FSIZE_t chunk = size - ofs;
		UINT br = 0;

		if (chunk > SLM_READ_CHUNK)
			chunk = SLM_READ_CHUNK;
		/* Destination must advance with the file offset: f_read()
		 * fills the buffer from its base on every call, so passing
		 * 'win' unconditionally would overwrite win[0..chunk] with
		 * each successive chunk and leave only the file's last chunk
		 * resident (the rest stale/sentinel). */
		fr = f_read(&slm_fil, win + ofs, (UINT)chunk, &br);
		if (fr != FR_OK || br != chunk)
			break;		/* short read / error */
		ofs += br;
		if (ofs >= size)
			break;
	}
	*cycles = DWT->CYCCNT - cyc0;
	*bytes_read = (uint32_t)ofs;
	f_close(&slm_fil);
	return fr;
}

/*
 * [D] Mechanism diagnostics (informational; not tallied).  Isolates which
 * transfer leg shifts data: CPU probes of the exact memory regions in use,
 * then write/read A-B across SDMULTI (controller DMA vs CPU-PIO) and write
 * call granularity (whole file in one f_write vs 32 KiB chunks).
 */
static void sectionD_diagnostics(void)
{
	printf("M85: [D] diagnostics: CPU probes + SDMULTI/chunk A-B "
	       "(informational)\n");

	cpu_probe_region((uintptr_t)SLM_LOAD_WIN_BASE, 4096, "load window");
	cpu_probe_region((uintptr_t)SLM_STAGE_BASE, 4096, "staging");
	cpu_probe_region((uintptr_t)SRAM_BASE, 4096, "shared SRAM");

	/* D1: whole-file f_write (one call) -- the original section-[2]
	 * configuration: DMA write + DMA read. */
	diag_roundtrip("0:/models/DIAG1.DAT", 1, 0, 1, "D1 whole-write");
	/* D2: 32 KiB-chunked f_write (sdio_perf granularity). */
	diag_roundtrip("0:/models/DIAG2.DAT", 1, SLM_WRITE_CHUNK, 1,
		       "D2 chunked-write");
	/* D3: whole-file f_write with SDMULTI=0 (CPU-PIO write), DMA read. */
	diag_roundtrip("0:/models/DIAG3.DAT", 0, 0, 1, "D3 PIO-write");
	/* D4: whole-file f_write (DMA write), SDMULTI=0 read (CMD17 PIO). */
	diag_roundtrip("0:/models/DIAG4.DAT", 1, 0, 0, "D4 PIO-read");

	/* D5: content-agnostic probe -- write a ramp file (j&0xFF, not the
	 * test pattern at all) and read it back: shows whether the path is
	 * faithful for arbitrary content. */
	{
		uint8_t *stage = (uint8_t *)(uintptr_t)SLM_STAGE_BASE;
		uint8_t *win = (uint8_t *)(uintptr_t)SLM_LOAD_WIN_BASE;
		uint32_t cyc = 0, bytes = 0;
		FRESULT fr;

		for (uint32_t i = 0; i < SLM_SYNTH_SIZE; i++)
			stage[i] = (uint8_t)(i & 0xFF);
		SDMULTI = 1;
		fr = write_file_from("0:/models/DIAG5.DAT", stage,
				     SLM_SYNTH_SIZE, SLM_WRITE_CHUNK, &cyc);
		fr = stream_file_to_window("0:/models/DIAG5.DAT", win,
					   SLM_LOAD_WINDOW, &cyc, &bytes);
		if (fr != FR_OK || bytes != SLM_SYNTH_SIZE) {
			printf("M85: [D] D5 ramp: transfer error (%s, %u "
			       "bytes)\n", sdio_fr_name(fr), (unsigned)bytes);
		} else {
			uint32_t n_ramp = 0, n_ramp80 = 0, n_P = 0;

			for (uint32_t i = 0; i < 4096; i++) {
				if (win[i] == (uint8_t)(i & 0xFF))
					n_ramp++;
				if (win[i] == (uint8_t)((i & 0xFF) ^ 0x80))
					n_ramp80++;
				if (win[i] == (uint8_t)(i ^ (i >> 8) ^ 0xA5))
					n_P++;
			}
			printf("M85: [D] D5 ramp: win[0..15]=");
			for (int i = 0; i < 16; i++)
				printf("%02x ", win[i]);
			printf("census win[0..4095]: ==ramp: %u, ==ramp^0x80:"
			       " %u, ==P: %u\n",
			       (unsigned)n_ramp, (unsigned)n_ramp80,
			       (unsigned)n_P);
		}
	}

	/* D6: same file name (DIAG5.DAT), content swapped to the MVL1
	 * pattern: if the readback follows the content -> content-dependent
	 * transform; if it stays the ramp -> file/FAT state is sticky. */
	diag_roundtrip("0:/models/DIAG5.DAT", 1, 0, 1, "D6 name-swap");

	/* D9: size dependence: read the pattern file (DIAG7) and the ramp
	 * file (DIAG5) at several sizes, via PIO (SDMULTI=0) and DMA
	 * (SDMULTI=1); print win[0..3] and the ==expected census. */
	{
		static const uint32_t sizes[] = { 512, 4096, 32768, 262144 };
		static const char *const files[] = { "0:/models/DIAG7.DAT",
						     "0:/models/DIAG5.DAT" };

		for (unsigned f = 0; f < 2; f++) {
			for (unsigned s = 0; s < 4; s++) {
				for (int mode = 0; mode < 2; mode++) {
					uint8_t *stage =
						(uint8_t *)(uintptr_t)
						SLM_STAGE_BASE;
					uint8_t *win =
						(uint8_t *)(uintptr_t)
						SLM_LOAD_WIN_BASE;
					uint32_t cyc = 0, bytes = 0;
					FRESULT fr;
					uint32_t n_exp = 0;
					uint8_t expect;

					/* Re-create the source file each
					 * time so the card state is known:
					 * DIAG7 gets the pattern, DIAG5 the
					 * ramp. */
					build_synth_image(stage,
							 SLM_SYNTH_SIZE);
					if (f == 1) {
						for (uint32_t i = 0;
						     i < SLM_SYNTH_SIZE;
						     i++)
							stage[i] =
								(uint8_t)(i &
								       0xFF);
					}
					SDMULTI = 1;
					fr = write_file_from(files[f], stage,
							    SLM_SYNTH_SIZE,
							    SLM_WRITE_CHUNK,
							    &cyc);
					SDMULTI = mode;
					memset(win, 0x33, sizes[s]);
					{
						FIL fil;
						UINT br = 0;

						fr = f_open(&fil, files[f],
							  FA_READ);
						if (fr == FR_OK) {
							fr = f_read(&fil, win,
								  sizes[s], &br);
							f_close(&fil);
						}
					}
					{
						uint32_t n_exp = 0, n_33 = 0;

						for (uint32_t i = 0;
						     i < 4096 &&
							 i < sizes[s]; i++) {
							uint8_t exp =
								(f == 0) ?
								(uint8_t)(i ^
								       (i >> 8) ^
								       0xA5) :
								(uint8_t)(i &
								       0xFF);

							if (win[i] == exp)
								n_exp++;
							if (win[i] == 0x33)
								n_33++;
						}
						printf("M85: [D] D9 %s size=%u "
						       "mode=%s: fr=%s win[0..3]="
						       "%02x %02x %02x %02x "
						       "==exp=%u ==0x33=%u\n",
						       (f == 0) ? "pattern" :
						       "ramp", sizes[s],
						       mode ? "DMA" : "PIO",
						       sdio_fr_name(fr),
						       win[0], win[1], win[2],
						       win[3],
						       (unsigned)n_exp,
						       (unsigned)n_33);
					}
				}
			}
		}
	}

	{
		static const uint8_t consts[] = { 0x00, 0x25, 0x80, 0xA5,
						  0xFF };
		uint8_t *stage = (uint8_t *)(uintptr_t)SLM_STAGE_BASE;
		uint8_t *win = (uint8_t *)(uintptr_t)SLM_LOAD_WIN_BASE;

		for (unsigned c = 0; c < sizeof(consts); c++) {
			char path[32];
			uint32_t cyc = 0, bytes = 0;
			FRESULT fr;

			sprintf(path, "0:/models/DIAG8%c.DAT",
				(char)('A' + c));
			memset(stage, consts[c], SLM_SYNTH_SIZE);
			SDMULTI = 1;
			fr = write_file_from(path, stage, SLM_SYNTH_SIZE,
					     SLM_WRITE_CHUNK, &cyc);
			if (fr != FR_OK) {
				printf("M85: [D] D8 %02x: write failed "
				       "(%s)\n", consts[c],
				       sdio_fr_name(fr));
				continue;
			}
			/* (a) PIO read */
			SDMULTI = 0;
			fr = stream_file_to_window(path, win,
						   SLM_LOAD_WINDOW, &cyc,
						   &bytes);
			uint32_t n_c = 0, n_c80 = 0;

			for (uint32_t i = 0; i < 4096; i++) {
				if (win[i] == consts[c])
					n_c++;
				if (win[i] == (uint8_t)(consts[c] ^ 0x80))
					n_c80++;
			}
			printf("M85: [D] D8 C=%02x: PIO-read census: ==C: "
			       "%u, ==C^0x80: %u win[0..3]=%02x %02x %02x "
			       "%02x\n", consts[c], (unsigned)n_c,
			       (unsigned)n_c80, win[0], win[1], win[2],
			       win[3]);
			/* (b) DMA read */
			SDMULTI = 1;
			fr = stream_file_to_window(path, win,
						   SLM_LOAD_WINDOW, &cyc,
						   &bytes);
			n_c = n_c80 = 0;
			for (uint32_t i = 0; i < 4096; i++) {
				if (win[i] == consts[c])
					n_c++;
				if (win[i] == (uint8_t)(consts[c] ^ 0x80))
					n_c80++;
			}
			printf("M85: [D] D8 C=%02x: DMA-read census: ==C: "
			       "%u, ==C^0x80: %u win[0..3]=%02x %02x %02x "
			       "%02x\n", consts[c], (unsigned)n_c,
			       (unsigned)n_c80, win[0], win[1], win[2],
			       win[3]);
		}
	}

	{
		uint8_t *stage = (uint8_t *)(uintptr_t)SLM_STAGE_BASE;
		uint8_t *win = (uint8_t *)(uintptr_t)SLM_LOAD_WIN_BASE;
		uint8_t *sram = (uint8_t *)(uintptr_t)SRAM_BASE;
		uint32_t cyc = 0, bytes = 0;
		FRESULT fr;

		build_synth_image(stage, SLM_SYNTH_SIZE);
		SDMULTI = 1;
		fr = write_file_from("0:/models/DIAG7.DAT", stage,
				     SLM_SYNTH_SIZE, SLM_WRITE_CHUNK, &cyc);
		printf("M85: [D] D7: write DIAG7 fr=%s stage[0..7]=%02x %02x"
		       " %02x %02x %02x %02x %02x %02x\n", sdio_fr_name(fr),
		       stage[0], stage[1], stage[2], stage[3], stage[4],
		       stage[5], stage[6], stage[7]);

		/* (a) the standard path */
		fr = stream_file_to_window("0:/models/DIAG7.DAT", win,
					   SLM_LOAD_WINDOW, &cyc, &bytes);
		printf("M85: [D] D7a: fr=%s win[0..7]=%02x %02x %02x %02x "
		       "%02x %02x %02x %02x\n", sdio_fr_name(fr), win[0],
		       win[1], win[2], win[3], win[4], win[5], win[6],
		       win[7]);

		/* (b) fresh open, one sector, into SRAM */
		{
			FIL fil2;
			UINT br = 0;

			fr = f_open(&fil2, "0:/models/DIAG7.DAT", FA_READ);
			if (fr == FR_OK) {
				fr = f_read(&fil2, sram, 512, &br);
				printf("M85: [D] D7b: fr=%s br=%u "
				       "sram[0..7]=%02x %02x %02x %02x %02x "
				       "%02x %02x %02x\n", sdio_fr_name(fr),
				       (unsigned)br, sram[0], sram[1],
				       sram[2], sram[3], sram[4], sram[5],
				       sram[6], sram[7]);
				f_close(&fil2);
			} else {
				printf("M85: [D] D7b: open failed (%s)\n",
				       sdio_fr_name(fr));
			}
		}

		/* (c) fresh open, whole file, into SRAM; census */
		{
			FIL fil3;
			UINT br = 0;
			uint32_t n_magic = 0, n_P80 = 0, n_P = 0;

			fr = f_open(&fil3, "0:/models/DIAG7.DAT", FA_READ);
			if (fr == FR_OK) {
				fr = f_read(&fil3, sram, SLM_SYNTH_SIZE, &br);
				for (uint32_t i = 0; i < 4096; i++) {
					if (sram[i] == 0x4D &&
					    sram[i + 1] == 0x56)
						n_magic++;
					if (sram[i] ==
					    (uint8_t)(i ^ (i >> 8) ^ 0x80))
						n_P80++;
					if (sram[i] ==
					    (uint8_t)(i ^ (i >> 8) ^ 0xA5))
						n_P++;
				}
				printf("M85: [D] D7c: fr=%s br=%u "
				       "sram[0..7]=%02x %02x %02x %02x %02x "
				       "%02x %02x %02x census[0..4095]: magic-ish:"
				       " %u, ==P^0x80: %u, ==P: %u\n",
				       sdio_fr_name(fr), (unsigned)br,
				       sram[0], sram[1], sram[2], sram[3],
				       sram[4], sram[5], sram[6], sram[7],
				       (unsigned)n_magic, (unsigned)n_P80,
				       (unsigned)n_P);
				f_close(&fil3);
			} else {
				printf("M85: [D] D7c: open failed (%s)\n",
				       sdio_fr_name(fr));
			}
		}
	}

	/* D10: content-type sweep -- which property of the content triggers
	 * the corruption?  Each type is filled into the DRAM staging buffer,
	 * written once (DMA), read back via the large DMA read, and censused
	 * against the source (stage[i]).  Types: P+hdr, P-raw, ramp,
	 * i^(i>>8), const-0xA5, P-with-0x5A. */
	{
		static const char *const names[] = { "P+hdr", "P-raw",
				"ramp", "i^(i>>8)", "constA5", "P-0x5A" };
		uint8_t *stage = (uint8_t *)(uintptr_t)SLM_STAGE_BASE;
		uint8_t *win = (uint8_t *)(uintptr_t)SLM_LOAD_WIN_BASE;

		for (int type = 0; type < 6; type++) {
			char path[32];
			uint32_t cyc = 0, bytes = 0, n_exp = 0;
			FRESULT fr;

			sprintf(path, "0:/models/DIAGT%d.DAT", type);
			switch (type) {
			case 0:
				build_synth_image(stage, SLM_SYNTH_SIZE);
				break;
			case 1:
				fill_pattern(stage, SLM_SYNTH_SIZE);
				break;
			case 2:
				for (uint32_t i = 0; i < SLM_SYNTH_SIZE;
				     i++)
					stage[i] = (uint8_t)(i & 0xFF);
				break;
			case 3:
				for (uint32_t i = 0; i < SLM_SYNTH_SIZE;
				     i++)
					stage[i] =
					    (uint8_t)((i ^ (i >> 8)) & 0xFF);
				break;
			case 4:
				memset(stage, 0xA5, SLM_SYNTH_SIZE);
				break;
			default:
				for (uint32_t i = 0; i < SLM_SYNTH_SIZE;
				     i++)
					stage[i] = (uint8_t)
					    ((i ^ (i >> 8)) ^ 0x5A);
				break;
			}
			SDMULTI = 1;
			fr = write_file_from(path, stage, SLM_SYNTH_SIZE,
					     SLM_WRITE_CHUNK, &cyc);
			if (fr != FR_OK) {
				printf("M85: [D] D10 %s: write failed "
				       "(%s)\n", names[type],
				       sdio_fr_name(fr));
				continue;
			}
			fr = stream_file_to_window(path, win,
						   SLM_LOAD_WINDOW, &cyc,
						   &bytes);
			if (fr != FR_OK || bytes != SLM_SYNTH_SIZE) {
				printf("M85: [D] D10 %s: read failed "
				       "(%s, %u bytes)\n", names[type],
				       sdio_fr_name(fr), (unsigned)bytes);
				continue;
			}
			for (uint32_t i = 0; i < 4096; i++)
				if (win[i] == stage[i])
					n_exp++;
			printf("M85: [D] D10 %s: ==stage[0..4095]: "
			       "%u/4096 win[0..7]=%02x %02x %02x %02x %02x "
			       "%02x %02x %02x stage[0..7]=%02x %02x %02x "
			       "%02x %02x %02x %02x %02x\n", names[type],
			       (unsigned)n_exp, win[0], win[1], win[2],
			       win[3], win[4], win[5], win[6], win[7],
			       stage[0], stage[1], stage[2], stage[3],
			       stage[4], stage[5], stage[6], stage[7]);
		}
	}
}

/* ------------------------------------------------------------------------- */
/* Sections                                                                    */
/* ------------------------------------------------------------------------- */

/*
 * [0] Mount the FAT volume and confirm it is FAT32.
 */
static int section0_mount(void)
{
	const char *what = "0: FAT32 mount";
	FRESULT fr = f_mount(&slm_fs, "0:", 1);

	if (fr != FR_OK) {
		printf("M85: [0] mount volume \"0:\" ... (%s)\n",
		       sdio_fr_name(fr));
		slm_failures++;
		return 0;
	}
	printf("M85: [0] mount volume \"0:\" ... OK\n");

	int ok = 1;

	if (slm_fs.fs_type == FS_FAT32) {
		printf("M85: [0] volume filesystem ... FAT32 "
		       "(%u FATs, cluster size %u sector(s))\n",
		       (unsigned)slm_fs.n_fats, (unsigned)slm_fs.csize);
	} else {
		printf("M85: [0] volume filesystem ... UNEXPECTED "
		       "(fs_type=%u)\n", (unsigned)slm_fs.fs_type);
		ok = 0;
	}

	DWORD sector_count = 0;

	DRESULT dr = disk_ioctl(0, GET_SECTOR_COUNT, &sector_count);

	if (dr == RES_OK && sector_count > 0) {
		printf("M85: [0] card geometry: %lu sectors x 512 B "
		       "(~%lu KiB)\n",
		       (unsigned long)sector_count,
		       (unsigned long)sector_count / 2UL);
	} else {
		printf("M85: [0] card geometry ... disk_ioctl failed (%d)\n",
		       (int)dr);
		ok = 0;
	}

	if (ok) {
		pass_section(what);
		return 1;
	}
	fail_section(what);
	return 0;
}

/*
 * [1] Ensure /models exists and list its contents.
 */
static int section1_models_dir(void)
{
	const char *what = "1: /models directory";
	FRESULT fr = f_mkdir("0:/models");

	if (fr == FR_OK) {
		models_dir_created = 1;
		printf("M85: [1] f_mkdir 0:/models ... created\n");
	} else if (fr == FR_EXIST) {
		printf("M85: [1] f_mkdir 0:/models ... already exists\n");
	} else {
		printf("M85: [1] f_mkdir 0:/models ... (%s)\n",
		       sdio_fr_name(fr));
		slm_failures++;
		return 0;
	}

	/* Informational listing: shows any pre-staged user files. */
	DIR dir;
	FILINFO fno;
	int n_files = 0, n_dirs = 0;

	fr = f_opendir(&dir, "0:/models");
	if (fr != FR_OK) {
		printf("M85: [1] open 0:/models ... (%s)\n",
		       sdio_fr_name(fr));
		slm_failures++;
		return 0;
	}
	for (;;) {
		fr = f_readdir(&dir, &fno);
		if (fr != FR_OK || fno.fname[0] == '\0')
			break;
		if (fno.fattrib & AM_DIR) {
			n_dirs++;
		} else {
			n_files++;
			printf("M85: [1]   file %s size=%lu\n", fno.fname,
			       (unsigned long)fno.fsize);
		}
	}
	f_closedir(&dir);
	printf("M85: [1] /models contents: %d file(s), %d dir(s)\n", n_files,
	       n_dirs);
	pass_section(what);
	return 1;
}

/*
 * [2] Synthetic MVL1 round-trip: DRAM staging -> card -> DRAM load window,
 * with header/CRC/byte-exact verification and write+read throughput.
 */
static int section2_synth_roundtrip(void)
{
	const char *what = "2: synthetic MVL1 round-trip";
	uint8_t *stage = (uint8_t *)(uintptr_t)SLM_STAGE_BASE;
	uint8_t *win = (uint8_t *)(uintptr_t)SLM_LOAD_WIN_BASE;
	uint32_t w_cyc = 0, r_cyc = 0, w_bytes = 0, r_bytes = 0;
	uint32_t w_mbps = 0, r_mbps = 0;
	FRESULT fr;

	printf("M85: [2] synthetic image: %lu bytes (cmd %u, weights %lu), "
	       "stage 0x%08lx, load window 0x%08lx (%lu bytes)\n",
	       (unsigned long)SLM_SYNTH_SIZE, (unsigned)SLM_CMD_SIZE,
	       (unsigned long)(SLM_SYNTH_SIZE -
			      ((MODEL_IMAGE_HDR_SIZE + SLM_CMD_SIZE + 63u)
			       & ~63u)),
	       (unsigned long)SLM_STAGE_BASE,
	       (unsigned long)SLM_LOAD_WIN_BASE,
	       (unsigned long)SLM_LOAD_WINDOW);

	build_synth_image(stage, SLM_SYNTH_SIZE);

	/* Write staging -> card (SDIO DMA write path: DRAM -> card). */
	fr = write_file_from("0:/models/SLMDEMO.MVL", stage, SLM_SYNTH_SIZE,
			     SLM_WRITE_CHUNK, &w_cyc);
	if (fr != FR_OK) {
		printf("M85: [2] write SLMDEMO.MVL ... (%s)\n",
		       sdio_fr_name(fr));
		fail_section(what);
		return 0;
	}
	w_bytes = SLM_SYNTH_SIZE;
	w_mbps = report_rate("[2] SD write (DRAM->card)", w_bytes, w_cyc);

	/* Read card -> DRAM load window (the Phase 1 deliverable path). */
	fr = stream_file_to_window("0:/models/SLMDEMO.MVL", win,
				   SLM_LOAD_WINDOW, &r_cyc, &r_bytes);
	if (fr != FR_OK || r_bytes != SLM_SYNTH_SIZE) {
		printf("M85: [2] streamed read ... (%s, %u/%u bytes)\n",
		       sdio_fr_name(fr), (unsigned)r_bytes,
		       (unsigned)SLM_SYNTH_SIZE);
		fail_section(what);
		return 0;
	}
	r_mbps = report_rate("[2] SD->DRAM load (card->window)", r_bytes,
			     r_cyc);

	/* Verify: header sanity, CRC32, byte-exact vs staging. */
	const model_image_header_t *h =
		(const model_image_header_t *)(uintptr_t)win;
	int ok = 1;

	if (!header_sane(h, SLM_SYNTH_SIZE)) {
		printf("M85: [2] loaded header ... UNEXPECTED "
		       "(magic=0x%08lx version=%lu image_size=%lu)\n",
		       (unsigned long)h->magic, (unsigned long)h->version,
		       (unsigned long)h->image_size);
		ok = 0;
	} else {
		uint32_t crc = image_crc32(win, h);

		if (crc != h->crc32) {
			printf("M85: [2] loaded CRC32 ... MISMATCH "
			       "(computed 0x%08lx, header 0x%08lx)\n",
			       (unsigned long)crc,
			       (unsigned long)h->crc32);
			ok = 0;
		} else {
			printf("M85: [2] loaded CRC32 ... OK (0x%08lx)\n",
			       (unsigned long)crc);
		}
	}

	{
		size_t ndiff = 0, first = 0;

		for (size_t i = 0; i < SLM_SYNTH_SIZE; i++) {
			if (win[i] != stage[i]) {
				if (ndiff == 0)
					first = i;
				ndiff++;
			}
		}
		printf("M85: [2] byte-exact vs staging: %s (%lu/%u bytes)\n",
		       (ndiff == 0) ? "identical" : "MISMATCH",
		       (unsigned long)ndiff, (unsigned)SLM_SYNTH_SIZE);
		if (ndiff != 0) {
			printf("M85: [2] first difference at %lu: window=%02x "
			       "stage=%02x\n",
			       (unsigned long)first, win[first], stage[first]);
			ok = 0;
		}
	}

	if (ok) {
		printf("M85: [2] summary: write %lu.%03lu MB/s, "
		       "SD->DRAM load %lu.%03lu MB/s\n",
		       (unsigned long)(w_mbps / 1000u),
		       (unsigned long)(w_mbps % 1000u),
		       (unsigned long)(r_mbps / 1000u),
		       (unsigned long)(r_mbps % 1000u));
		pass_section(what);
		return 1;
	}
	fail_section(what);
	return 0;
}

/*
 * [3] Negative tests: corruption, bad magic and a missing file must each be
 * detected cleanly.  Expected outcomes are printed as "... OK (expected)".
 */
static int section3_negative(void)
{
	const char *what = "3: negative tests";
	uint8_t *stage = (uint8_t *)(uintptr_t)SLM_STAGE_BASE;
	uint8_t *win = (uint8_t *)(uintptr_t)SLM_LOAD_WIN_BASE;
	int ok = 1;
	int neg_ok = 0;

	/* [3a] payload corruption -> CRC32 mismatch must be detected. */
	{
		uint32_t cyc = 0, bytes = 0;
		FRESULT fr;

		build_synth_image(stage, SLM_SYNTH_SIZE);
		/* Flip one bit in the weights region (header stays valid). */
		{
			model_image_header_t *h =
				(model_image_header_t *)(uintptr_t)stage;
			uint32_t corrupt_off =
				h->weight_offset + h->weight_size / 2;

			stage[corrupt_off] ^= 0x01;
		}
		fr = write_file_from("0:/models/CORRUPT.MVL", stage,
				     SLM_SYNTH_SIZE, SLM_WRITE_CHUNK, &cyc);
		if (fr != FR_OK) {
			printf("M85: [3a] write CORRUPT.MVL ... (%s)\n",
			       sdio_fr_name(fr));
			ok = 0;
		} else {
			fr = stream_file_to_window("0:/models/CORRUPT.MVL",
						   win, SLM_LOAD_WINDOW, &cyc,
						   &bytes);
			const model_image_header_t *h =
				(const model_image_header_t *)(uintptr_t)win;

			if (fr != FR_OK || bytes != SLM_SYNTH_SIZE) {
				printf("M85: [3a] corrupted file read ... "
				       "unexpected read error (%s, %u bytes)\n",
				       sdio_fr_name(fr),
				       (unsigned)bytes);
				ok = 0;
			} else if (header_sane(h, SLM_SYNTH_SIZE)) {
				uint32_t crc = image_crc32(win, h);

				if (crc != h->crc32) {
					printf("M85: [3a] payload corruption "
					       "detected via CRC32 (computed "
					       "0x%08lx != header 0x%08lx) ... "
					       "OK (expected)\n",
					       (unsigned long)crc,
					       (unsigned long)h->crc32);
					neg_ok = 1;
				} else {
					printf("M85: [3a] payload corruption "
					       "NOT detected (CRC matched) ... "
					       "unexpected\n");
					ok = 0;
				}
			} else {
				printf("M85: [3a] corrupted file rejected by "
				       "header check (also acceptable) ... "
				       "OK (expected)\n");
				neg_ok = 1;
			}
		}
	}

	/* [3b] bad magic -> header check must reject. */
	{
		uint32_t cyc = 0, bytes = 0;
		FRESULT fr;

		build_synth_image(stage, SLM_SYNTH_SIZE);
		{
			model_image_header_t *h =
				(model_image_header_t *)(uintptr_t)stage;

			h->magic = 0xDEADBEEFUL;
		}
		fr = write_file_from("0:/models/BADMAGIC.MVL", stage,
				     SLM_SYNTH_SIZE, SLM_WRITE_CHUNK, &cyc);
		if (fr != FR_OK) {
			printf("M85: [3b] write BADMAGIC.MVL ... (%s)\n",
			       sdio_fr_name(fr));
			ok = 0;
		} else {
			fr = stream_file_to_window("0:/models/BADMAGIC.MVL",
						   win, SLM_LOAD_WINDOW, &cyc,
						   &bytes);
			const model_image_header_t *h =
				(const model_image_header_t *)(uintptr_t)win;

			if (fr != FR_OK || bytes != SLM_SYNTH_SIZE) {
				printf("M85: [3b] bad-magic file read ... "
				       "unexpected read error (%s, %u bytes)\n",
				       sdio_fr_name(fr),
				       (unsigned)bytes);
				ok = 0;
			} else if (!header_sane(h, SLM_SYNTH_SIZE)) {
				printf("M85: [3b] bad magic (0x%08lx) rejected "
				       "by header check ... OK (expected)\n",
				       (unsigned long)h->magic);
				neg_ok = 1;
			} else {
				printf("M85: [3b] bad magic NOT rejected ... "
				       "unexpected\n");
				ok = 0;
			}
		}
	}

	/* [3c] missing file -> clean FR_NO_FILE, no hang. */
	{
		FRESULT fr = f_open(&slm_fil, "0:/models/NO_SUCH.MVL",
				    FA_READ);

		if (fr == FR_NO_FILE) {
			printf("M85: [3c] missing file reported FR_NO_FILE ... "
			       "OK (expected)\n");
			neg_ok = 1;
		} else {
			printf("M85: [3c] missing file open ... unexpected "
			       "(%s)\n", sdio_fr_name(fr));
			ok = 0;
		}
	}

	if (ok && neg_ok) {
		pass_section(what);
		return 1;
	}
	fail_section(what);
	return 0;
}

/*
 * [4] Real-model round-trip: an APPEND_MODEL=1-embedded MVL1 image in flash
 * (XiP window at FLASH_BASE + SLM_FLASH_MODEL_OFFSET) is staged to DRAM,
 * written to the card, streamed back into the load window and verified
 * against the flash source.  Informational skip when no model is in flash.
 */
static int section4_real_model(void)
{
	const char *what = "4: real-model round-trip";
	const uint8_t *flash_img =
		(const uint8_t *)(uintptr_t)(FLASH_BASE +
					      SLM_FLASH_MODEL_OFFSET);
	const model_image_header_t *fh =
		(const model_image_header_t *)(uintptr_t)flash_img;
	uint8_t *stage = (uint8_t *)(uintptr_t)SLM_STAGE_BASE;
	uint8_t *win = (uint8_t *)(uintptr_t)SLM_LOAD_WIN_BASE;
	char card_name[16];
	uint32_t w_cyc = 0, r_cyc = 0;
	uint32_t w_mbps = 0, r_mbps = 0;
	FRESULT fr;

	sfn83_name(card_name, SLM_MODEL_NAME);

	if (fh->magic != MODEL_IMAGE_MAGIC) {
		printf("M85: [4] no MVL1 model in flash at 0x%08lx "
		       "(magic 0x%08lx) - real-model section skipped; build "
		       "with APPEND_MODEL=1 MODEL=<name> to enable\n",
		       (unsigned long)(FLASH_BASE + SLM_FLASH_MODEL_OFFSET),
		       (unsigned long)fh->magic);
		return 1;	/* informational, not a failure */
	}

	printf("M85: [4] flash model at 0x%08lx: image %lu bytes, cmd %lu @ "
	       "+0x%lx, weights %lu @ +0x%lx, macs %lu, input %lu B, output "
	       "%lu B\n",
	       (unsigned long)(FLASH_BASE + SLM_FLASH_MODEL_OFFSET),
	       (unsigned long)fh->image_size, (unsigned long)fh->cmd_size,
	       (unsigned long)fh->cmd_offset, (unsigned long)fh->weight_size,
	       (unsigned long)fh->weight_offset, (unsigned long)fh->macs,
	       (unsigned long)fh->input_size, (unsigned long)fh->output_size);

	int ok = 1;

	if (!header_sane(fh, fh->image_size)) {
		printf("M85: [4] flash model header ... UNEXPECTED\n");
		fail_section(what);
		return 0;
	}

	/* The flash source must satisfy its own header CRC first. */
	{
		uint32_t crc = image_crc32(flash_img, fh);

		if (crc != fh->crc32) {
			printf("M85: [4] flash source CRC32 ... MISMATCH "
			       "(computed 0x%08lx, header 0x%08lx)\n",
			       (unsigned long)crc,
			       (unsigned long)fh->crc32);
			fail_section(what);
			return 0;
		}
		printf("M85: [4] flash source CRC32 ... OK (0x%08lx)\n",
		       (unsigned long)crc);
	}

	if (fh->image_size > SLM_LOAD_WINDOW ||
	    fh->image_size > SLM_STAGE_SIZE) {
		printf("M85: [4] image %lu bytes exceeds the DRAM load window "
		       "(%lu) or staging (%lu) - override with "
		       "-DSLM_LOAD_WINDOW=/-DSLM_STAGE_SIZE=\n",
		       (unsigned long)fh->image_size,
		       (unsigned long)SLM_LOAD_WINDOW,
		       (unsigned long)SLM_STAGE_SIZE);
		fail_section(what);
		return 0;
	}

	/* Stage flash -> DRAM (CPU copy; the SDIO DMA write path must not
	 * read the QSPI XiP window directly). */
	{
		size_t ndiff = 0, first = 0;

		for (uint32_t i = 0; i < fh->image_size; i++)
			stage[i] = flash_img[i];
		for (uint32_t i = 0; i < fh->image_size; i++) {
			if (stage[i] != flash_img[i]) {
				if (ndiff == 0)
					first = i;
				ndiff++;
			}
		}
		printf("M85: [4] flash->DRAM staging: %s (%lu/%lu bytes)\n",
		       (ndiff == 0) ? "identical" : "MISMATCH",
		       (unsigned long)ndiff,
		       (unsigned long)fh->image_size);
		if (ndiff != 0) {
			printf("M85: [4] first difference at %lu: stage=%02x "
			       "flash=%02x\n",
			       (unsigned long)first, stage[first],
			       flash_img[first]);
			ok = 0;
		}
	}

	/* Staging -> card (SDIO DMA write path: DRAM -> card). */
	{
		char path[32];
		size_t base_len = strlen("0:/models/");

		memcpy(path, "0:/models/", base_len);
		memcpy(path + base_len, card_name, strlen(card_name) + 1);
		fr = write_file_from(path, stage, fh->image_size,
				     SLM_WRITE_CHUNK, &w_cyc);
	}
	if (fr != FR_OK) {
		printf("M85: [4] write %s ... (%s)\n", card_name,
		       sdio_fr_name(fr));
		fail_section(what);
		return 0;
	}
	created_real = 1;
	w_mbps = report_rate("[4] SD write (DRAM->card)", fh->image_size,
			     w_cyc);

	/* Card -> DRAM load window (the Phase 1 deliverable path). */
	{
		char path[32];
		size_t base_len = strlen("0:/models/");
		uint32_t bytes = 0;

		memcpy(path, "0:/models/", base_len);
		memcpy(path + base_len, card_name, strlen(card_name) + 1);
		fr = stream_file_to_window(path, win, SLM_LOAD_WINDOW,
					    &r_cyc, &bytes);
		if (fr != FR_OK || bytes != fh->image_size) {
			printf("M85: [4] streamed read %s ... (%s, %u/%lu "
			       "bytes)\n",
			       card_name, sdio_fr_name(fr), (unsigned)bytes,
			       (unsigned long)fh->image_size);
			fail_section(what);
			return 0;
		}
		r_mbps = report_rate("[4] SD->DRAM load (card->window)",
				     bytes, r_cyc);
	}

	/* Verify the loaded copy: header, CRC32, byte-exact vs flash source. */
	{
		const model_image_header_t *h =
			(const model_image_header_t *)(uintptr_t)win;

		if (!header_sane(h, fh->image_size)) {
			printf("M85: [4] loaded header ... UNEXPECTED\n");
			ok = 0;
		} else {
			uint32_t crc = image_crc32(win, h);

			if (crc != h->crc32) {
				printf("M85: [4] loaded CRC32 ... MISMATCH "
				       "(computed 0x%08lx, header 0x%08lx)\n",
				       (unsigned long)crc,
				       (unsigned long)h->crc32);
				ok = 0;
			} else {
				printf("M85: [4] loaded CRC32 ... OK "
				       "(0x%08lx)\n",
				       (unsigned long)crc);
			}
		}

		size_t ndiff = 0, first = 0;

		for (uint32_t i = 0; i < fh->image_size; i++) {
			if (win[i] != flash_img[i]) {
				if (ndiff == 0)
					first = i;
				ndiff++;
			}
		}
		printf("M85: [4] loaded vs flash source: %s (%lu/%lu bytes)\n",
		       (ndiff == 0) ? "identical" : "MISMATCH",
		       (unsigned long)ndiff,
		       (unsigned long)fh->image_size);
		if (ndiff != 0) {
			printf("M85: [4] first difference at %lu: win=%02x "
			       "flash=%02x\n",
			       (unsigned long)first, win[first],
			       flash_img[first]);
			ok = 0;
		}
	}

	if (ok) {
		printf("M85: [4] summary: write %lu.%03lu MB/s, SD->DRAM load "
		       "%lu.%03lu MB/s, %lu MACs/inference\n",
		       (unsigned long)(w_mbps / 1000u),
		       (unsigned long)(w_mbps % 1000u),
		       (unsigned long)(r_mbps / 1000u),
		       (unsigned long)(r_mbps % 1000u),
		       (unsigned long)fh->macs);
		pass_section(what);
		return 1;
	}
	fail_section(what);
	return 0;
}

/*
 * [6] SD-start user model (the real FW-LLM-001 flow): the model lives on a
 * FAT32 card, loaded by the host -- never flashed (real models will outgrow
 * flash).  Opens 0:/models/<8.3 name derived from SLM_MODEL_NAME>, streams
 * it SD->DRAM into the load window and verifies the MVL1 header + CRC32.
 * Strictly read-only: it never sets created_real, so cleanup cannot delete
 * the user's file.  Informational skip (not a failure) when the file is
 * absent -- the synthetic/negative sections still exercise the pipeline.
 */
static int section6_card_model(void)
{
	const char *what = "6: SD-start model on card";
	char card_name[16];
	char path[40];
	size_t base_len = strlen("0:/models/");
	uint8_t *win = (uint8_t *)(uintptr_t)SLM_LOAD_WIN_BASE;
	uint32_t r_cyc = 0, r_bytes = 0, r_mbps = 0;
	FILINFO fno;
	FRESULT fr;

	sfn83_name(card_name, SLM_MODEL_NAME);
	memcpy(path, "0:/models/", base_len);
	memcpy(path + base_len, card_name, strlen(card_name) + 1);

	fr = f_stat(path, &fno);
	if (fr == FR_OK && (fno.fattrib & AM_DIR)) {
		printf("M85: [6] %s is a directory - SD-start model section "
		       "skipped (informational)\n", path);
		return 1;
	}
	if (fr != FR_OK) {
		printf("M85: [6] %s not on card (%s) - SD-start model section "
		       "skipped (informational).  To enable: copy "
		       "build/models/%s_image.bin to a FAT32 card as %s "
		       "(8.3 names only, FF_USE_LFN=0)\n",
		       path, sdio_fr_name(fr), SLM_MODEL_NAME, path);
		return 1;	/* informational, not a failure */
	}

	uint32_t file_size = (uint32_t)fno.fsize;

	printf("M85: [6] card model %s: %lu bytes\n", path,
	       (unsigned long)file_size);

	if (file_size > SLM_LOAD_WINDOW) {
		printf("M85: [6] image %lu bytes exceeds the DRAM load window "
		       "(%lu) - override with -DSLM_LOAD_WINDOW=\n",
		       (unsigned long)file_size,
		       (unsigned long)SLM_LOAD_WINDOW);
		fail_section(what);
		return 0;
	}

	/* Card -> DRAM load window (the Phase 1 deliverable path). */
	fr = stream_file_to_window(path, win, SLM_LOAD_WINDOW, &r_cyc,
				   &r_bytes);
	if (fr != FR_OK || r_bytes != file_size) {
		printf("M85: [6] streamed read %s ... (%s, %u/%lu bytes)\n",
		       card_name, sdio_fr_name(fr), (unsigned)r_bytes,
		       (unsigned long)file_size);
		fail_section(what);
		return 0;
	}
	r_mbps = report_rate("[6] SD->DRAM load (card->window)", r_bytes,
			     r_cyc);

	/* Verify the loaded copy: header sanity + CRC32. */
	{
		const model_image_header_t *h =
			(const model_image_header_t *)(uintptr_t)win;
		int ok = 1;

		if (!header_sane(h, file_size)) {
			printf("M85: [6] loaded header ... UNEXPECTED "
			       "(magic=0x%08lx version=%lu image_size=%lu)\n",
			       (unsigned long)h->magic,
			       (unsigned long)h->version,
			       (unsigned long)h->image_size);
			ok = 0;
		} else {
			uint32_t crc = image_crc32(win, h);

			if (crc != h->crc32) {
				printf("M85: [6] loaded CRC32 ... MISMATCH "
				       "(computed 0x%08lx, header 0x%08lx)\n",
				       (unsigned long)crc,
				       (unsigned long)h->crc32);
				ok = 0;
			} else {
				printf("M85: [6] loaded CRC32 ... OK "
				       "(0x%08lx)\n", (unsigned long)crc);
			}
		}

		if (ok) {
			printf("M85: [6] model: %lu MACs/inference, input %lu "
			       "B, output %lu B, arena %lu B; load %lu.%03lu "
			       "MB/s - image resident in DRAM at 0x%08lx "
			       "(Phase 2 NPU source)\n",
			       (unsigned long)h->macs,
			       (unsigned long)h->input_size,
			       (unsigned long)h->output_size,
			       (unsigned long)h->arena_size,
			       (unsigned long)(r_mbps / 1000u),
			       (unsigned long)(r_mbps % 1000u),
			       (unsigned long)SLM_LOAD_WIN_BASE);
			card_model_loaded = 1;
			pass_section(what);
			return 1;
		}
		fail_section(what);
		return 0;
	}
}

/* ------------------------------------------------------------------------- */
/* Phase 2 ([7]): Ethos-U85 NPU run -- weights in DRAM                         */
/* ------------------------------------------------------------------------- */

/* Benchmark repeats per vector (u85_model uses 100). */
#ifndef SLM_NPU_REPEATS
#define SLM_NPU_REPEATS		100u
#endif

/* NPU clock for the PMU-derived throughput line. Settled 23 Dec: the NPU
 * clock is the system clock = 30 MHz on the current bitstream (the 8 MHz
 * figure in older docs was the previous bitstream's clock). The cycles/MAC
 * and M85-DWT wall numbers are clock-independent. */
#ifndef SLM_NPU_CLOCK_HZ
#define SLM_NPU_CLOCK_HZ	30000000UL
#endif

/* Theoretical MAC-array size for the utilization line (matches u85_model). */
#ifndef SLM_NPU_MAC_UNITS
#define SLM_NPU_MAC_UNITS	128u
#endif

#define SLM_NPU_POLL_TIMEOUT	1000000UL

/* SRAM placements for the NPU run: the command-stream copy starts at
 * SRAM_BASE+0 and the feature-map arena at SRAM_BASE+0x1000 (shared SRAM is
 * 128 KiB; w1_test's arena is 2,112 B, micro_speech's 14,400 B). */
#define SLM_NPU_CMD_SRAM_OFF	0x0000UL
#define SLM_NPU_ARENA_SRAM_OFF	0x1000UL

/* Cache maintenance for the SRAM buffers shared with the NPU (no-ops while
 * the M85 D-cache is disabled, __DCACHE_PRESENT == 0). */
#if defined(__DCACHE_PRESENT) && (__DCACHE_PRESENT == 1U)
#define SLM_CACHE_LINE 32U

static void cache_clean(const void *addr, uint32_t size)
{
	uint32_t rounded =
		(size + SLM_CACHE_LINE - 1U) & ~(SLM_CACHE_LINE - 1U);

	SCB_CleanDCache_by_Addr((volatile void *)(uintptr_t)addr,
				(int32_t)rounded);
}

static void cache_invalidate(const void *addr, uint32_t size)
{
	uint32_t rounded =
		(size + SLM_CACHE_LINE - 1U) & ~(SLM_CACHE_LINE - 1U);

	SCB_InvalidateDCache_by_Addr((volatile void *)(uintptr_t)addr,
				     (int32_t)rounded);
}
#else
static void cache_clean(const void *addr, uint32_t size)
{
	(void)addr;
	(void)size;
}

static void cache_invalidate(const void *addr, uint32_t size)
{
	(void)addr;
	(void)size;
}
#endif

/* The NPU APB interface is 32-bit only, so split 64-bit register writes. */
static void u85_write64(volatile uint64_t *reg, uint64_t value)
{
	volatile uint32_t *word = (volatile uint32_t *)reg;

	word[0] = (uint32_t)(value & 0xFFFFFFFFULL);
	word[1] = (uint32_t)((value >> 32) & 0xFFFFFFFFULL);
}

/* 1 = NPU out of reset (STATUS.RESET cleared), 0 = timeout.  Same polarity
 * as apps/u85_model's u85_wait_reset_done: the bit reads 1 while the NPU is
 * in reset and clears when the soft reset has completed. */
static int u85_wait_reset_done(void)
{
	for (uint32_t t = 0; t < SLM_NPU_POLL_TIMEOUT; t++) {
		if ((U85_Base->Status & U85_STATUS_RESET_Msk) == 0U)
			return 1;
	}
	return 0;
}

/* Run the command stream at qbase (qsize bytes): 1 completed, 0 timeout,
 * -1 NPU fault. */
static int u85_exec(uint64_t qbase, uint32_t qsize)
{
	u85_write64(&U85_Base->QBASE, qbase);
	U85_Base->QSIZE = qsize;

	U85_Base->CMD = U85_CMD_CE_Msk | U85_CMD_CQ_Msk;
	U85_Base->CMD = U85_CMD_CE_Msk | U85_CMD_RS_Msk;

	for (uint32_t t = 0; t < SLM_NPU_POLL_TIMEOUT; t++) {
		uint32_t status = U85_Base->Status;

		if ((status & U85_STATUS_FAULT_Msk) != 0U)
			return -1;
		if (((status & U85_STATUS_STATE_Msk) == 0U) &&
		    ((status & U85_STATUS_IRQ_Msk) != 0U))
			return 1;
	}
	return 0;
}

static void u85_pmu_init(void)
{
	U85_PMU->PMCR = U85_PMU_PMCR_CNT_EN_Msk;
	U85_PMU->PMCNTENSET = U85_PMU_PMCNTENSET_CYCLE_CNT_Msk;
	U85_PMU->PMCR = U85_PMU_PMCR_CNT_EN_Msk |
		       U85_PMU_PMCR_CYCLE_CNT_RST_Msk;
}

static uint64_t u85_pmu_cycles(void)
{
	volatile uint32_t *word = (volatile uint32_t *)&U85_PMU->PMCCNTR;

	return ((uint64_t)word[1] << 32) | (uint64_t)word[0];
}

/* Largest |NPU - reference| over the output tensor, in LSB. */
#ifdef MODEL_TEST_COUNT
static uint32_t npu_output_max_diff(const volatile int8_t *got,
				    const int8_t *expected, uint32_t count)
{
	uint32_t worst = 0;

	for (uint32_t i = 0; i < count; i++) {
		int diff = (int)got[i] - (int)expected[i];

		if (diff < 0)
			diff = -diff;
		if ((uint32_t)diff > worst)
			worst = (uint32_t)diff;
	}
	return worst;
}

/*
 * Run every compiled-in test vector against the NPU with the current region
 * setup; prints one line per vector and returns the number that completed with
 * outputs inside MODEL_TEST_TOLERANCE.
 */
static uint32_t npu_verify_vectors(const char *tag, uint64_t qbase,
				   uint32_t cmd_size,
				   volatile int8_t *input,
				   const volatile int8_t *output,
				   uint32_t *n_fault, uint32_t *n_timeout,
				   uint32_t *n_mismatch)
{
	uint32_t pass = 0;

	for (uint32_t i = 0; i < MODEL_TEST_COUNT; i++) {
		int result;
		uint32_t max_diff;

		for (uint32_t j = 0; j < MODEL_TEST_INPUT_BYTES; j++)
			input[j] = model_test_inputs[i][j];
		__DSB();
		cache_clean((const void *)(uintptr_t)input,
			    MODEL_TEST_INPUT_BYTES);

		result = u85_exec(qbase, cmd_size);

		__DSB();
		cache_invalidate((const void *)(uintptr_t)output,
				 MODEL_TEST_OUTPUT_BYTES);

		if (result == -1) {
			printf("M85: [7] %s vector %lu -> NPU FAULT "
			       "(STATUS=0x%08lx)\n",
			       tag, (unsigned long)i,
			       (unsigned long)U85_Base->Status);
			(*n_fault)++;
			continue;
		}
		if (result != 1) {
			printf("M85: [7] %s vector %lu -> NPU TIMEOUT "
			       "(STATUS=0x%08lx QREAD=0x%08lx)\n",
			       tag, (unsigned long)i,
			       (unsigned long)U85_Base->Status,
			       (unsigned long)U85_Base->QREAD);
			(*n_timeout)++;
			continue;
		}

		max_diff = npu_output_max_diff(output, model_test_expected[i],
					       MODEL_TEST_OUTPUT_BYTES);
		if (max_diff <= MODEL_TEST_TOLERANCE) {
			pass++;
			printf("M85: [7] %s vector %lu -> %lu outputs, "
			       "max |diff| %lu PASS\n",
			       tag, (unsigned long)i,
			       (unsigned long)MODEL_TEST_OUTPUT_BYTES,
			       (unsigned long)max_diff);
		} else {
			printf("M85: [7] %s vector %lu -> %lu outputs, "
			       "max |diff| %lu MISMATCH (tolerance %d)\n",
			       tag, (unsigned long)i,
			       (unsigned long)MODEL_TEST_OUTPUT_BYTES,
			       (unsigned long)max_diff,
			       (int)MODEL_TEST_TOLERANCE);
			(*n_mismatch)++;
		}
	}
	return pass;
}
#endif /* MODEL_TEST_COUNT */

/*
 * [7] Phase 2: run the SD-loaded model on the Ethos-U85 with the weights in
 * DRAM.  The image is already resident at SLM_LOAD_WIN_BASE (section [6]);
 * the command stream's addresses are region-relative (apps/u85_model/README.md,
 * confirmed by disassembly: the stream carries only small offsets), so the NPU
 * reads the weight region straight out of DRAM -- no recompilation, no copy.
 * Convention (same as u85_model): BASEP_ARRAY[weight_region] must point at
 * the weights themselves (SLM_LOAD_WIN_BASE + weight_offset) -- the stream's
 * weight offsets are 0-based from the weight base, not image-relative.
 * Feature maps/scratch stay in the shared SRAM (the plan's Phase 2 placement).
 *
 * Two command-fetch variants run for attribution:
 *   [7a] command stream fetched from a SRAM copy (known-good fetch path)
 *   [7b] command stream fetched from DRAM (full SD -> DRAM -> NPU path)
 * Each runs every compiled-in test vector (tolerance MODEL_TEST_TOLERANCE);
 * [7b] is then benchmarked (SLM_NPU_REPEATS x vectors) with the U85 PMU and
 * the M85 DWT wall clock.  Skipped (informational) when section [6] did not
 * load a model.
 */
static int section7_npu_run(void)
{
#ifndef MODEL_TEST_COUNT
	printf("M85: [7] skipped (no MVL1 test vectors for MODEL=\"%s\"; "
	       "this vector header is the LLM token format, not MVL1)\n",
	       SLM_MODEL_NAME);
	return 1;
#else
	const char *what = "7: NPU run (weights in DRAM)";

	if (!card_model_loaded) {
		printf("M85: [7] skipped (section [6] loaded no model; "
		       "nothing to run)\n");
		return 1;
	}

	const uint8_t *win = (const uint8_t *)(uintptr_t)SLM_LOAD_WIN_BASE;
	const model_image_header_t *h =
		(const model_image_header_t *)(uintptr_t)win;
	uint8_t *sram_cmd =
		(uint8_t *)(uintptr_t)(SRAM_BASE + SLM_NPU_CMD_SRAM_OFF);
	uint8_t *arena =
		(uint8_t *)(uintptr_t)(SRAM_BASE + SLM_NPU_ARENA_SRAM_OFF);
	volatile int8_t *input = (volatile int8_t *)(arena + h->input_offset);
	volatile int8_t *output = (volatile int8_t *)(arena + h->output_offset);
	int ok = 1;

	printf("M85: [7] U85 ID 0x%08lx (reset value 0x%08lx)\n",
	       (unsigned long)U85_Base->ID,
	       (unsigned long)U85_ID_RESET_VALUE);
	printf("M85: [7] image in DRAM 0x%08lx: cmd %lu @ +0x%lx, weights %lu "
	       "@ +0x%lx, macs %lu, regions weights=%lu input=%lu output=%lu "
	       "scratch=%lu, arena %lu B\n",
	       (unsigned long)SLM_LOAD_WIN_BASE,
	       (unsigned long)h->cmd_size, (unsigned long)h->cmd_offset,
	       (unsigned long)h->weight_size, (unsigned long)h->weight_offset,
	       (unsigned long)h->macs,
	       (unsigned long)h->weight_region,
	       (unsigned long)h->input_region,
	       (unsigned long)h->output_region,
	       (unsigned long)h->scratch_region,
	       (unsigned long)h->arena_size);

	if (!header_sane(h, h->image_size)) {
		printf("M85: [7] DRAM image header ... UNEXPECTED\n");
		fail_section(what);
		return 0;
	}

	if (h->weight_region >= 8U || h->input_region >= 8U ||
	    h->scratch_region >= 8U || h->output_region >= 8U) {
		printf("M85: [7] region index out of range (weights=%lu "
		       "input=%lu output=%lu scratch=%lu)\n",
		       (unsigned long)h->weight_region,
		       (unsigned long)h->input_region,
		       (unsigned long)h->output_region,
		       (unsigned long)h->scratch_region);
		fail_section(what);
		return 0;
	}

	if (h->input_offset + h->input_size > h->arena_size ||
	    h->output_offset + h->output_size > h->arena_size) {
		printf("M85: [7] arena layout inconsistent (arena %lu B, "
		       "input %lu+@%lu, output %lu+@%lu)\n",
		       (unsigned long)h->arena_size,
		       (unsigned long)h->input_size,
		       (unsigned long)h->input_offset,
		       (unsigned long)h->output_size,
		       (unsigned long)h->output_offset);
		fail_section(what);
		return 0;
	}

	if (h->input_size != (uint32_t)MODEL_TEST_INPUT_BYTES ||
	    h->output_size != (uint32_t)MODEL_TEST_OUTPUT_BYTES) {
		printf("M85: [7] vectors mismatch (image %lu/%lu B, vectors "
		       "%d/%d B) - the card model does not match the compiled "
		       "test vectors\n",
		       (unsigned long)h->input_size,
		       (unsigned long)h->output_size,
		       (int)MODEL_TEST_INPUT_BYTES,
		       (int)MODEL_TEST_OUTPUT_BYTES);
		fail_section(what);
		return 0;
	}

	/* Command-stream copy DRAM -> SRAM for the [7a] fetch variant. */
	for (uint32_t i = 0; i < h->cmd_size; i++)
		sram_cmd[i] = win[h->cmd_offset + i];
	__DSB();

	/* NPU init: everything through MEM_ATTR0 (the SRAM-port attribute);
	 * Phase 0 (u85_tests section [3]) proved the NPU AXI master reaches
	 * DRAM at 0x9000_0000 under this attribute, in both directions. */
	U85_Base->CMD = U85_CMD_CE_Msk;
	U85_Base->RESET = 0U;
	if (!u85_wait_reset_done()) {
		printf("M85: [7] U85 soft reset ... TIMEOUT\n");
		fail_section(what);
		return 0;
	}
	printf("M85: [7] STATUS after soft reset: 0x%08lx\n",
	       (unsigned long)U85_Base->Status);
	U85_Base->CMD = U85_CMD_CE_Msk;
	U85_Base->MEM_ATTR0 = U85_MEM_ATTR_SRAM;
	U85_Base->MEM_ATTR1 = U85_MEM_ATTR_EXT;
	U85_Base->MEM_ATTR2 = U85_MEM_ATTR_EXT;
	U85_Base->MEM_ATTR3 = U85_MEM_ATTR_EXT;
	/*
	 * Routing: the QCONFIG/REGIONCFG 2-bit fields are indices into
	 * MEM_ATTR0..3; MEM_ATTR bit 2 (AXI_PORT) selects the NPU's AXI master
	 * port (0=SRAM, 1=EXT).  Per the U85 integration all three AXI ports
	 * (SRAM0, SRAM1, EXT) see the same system address map, so the routing
	 * is a traffic-steering choice, not a correctness one.  Arrangement
	 * used here (maximum effective traffic): weights (DRAM, 0x9000xxxx) ->
	 * EXT port via MEM_ATTR1 (REGIONCFG region-0 field = 1); feature-map
	 * arena (SRAM, 0x3000xxxx) -> SRAM port via MEM_ATTR0; command fetch
	 * per variant (QCONFIG=0 [7a]: SRAM port; QCONFIG=1 [7b]: EXT port).
	 */
	U85_Base->QCONFIG = 0U;		/* [7a]: cmd fetch via SRAM port */
	U85_Base->REGIONCFG = 0x1U;	/* region 0 (weights) -> EXT port */
	U85_Base->AXI_SRAM = U85_AXI_SRAM_DEFAULT;
	U85_Base->AXI_EXT = U85_AXI_EXT_DEFAULT;

	/* The Phase 2 move: the weight region base points at DRAM, the arena
	 * region at the SRAM arena.  The stream's region-relative addresses
	 * resolve through these base pointers -- no recompilation, no copy. */
#ifdef SLM_TEST_W_IN_SRAM
	/* EXPERIMENT: copy the weight region DRAM -> SRAM and point BASEP[0]
	 * there, isolating "weights in DRAM" as the only variable vs the
	 * proven u85_model copy mode (weights at 0x30000000-range).  Only
	 * works for models whose weight region fits the SRAM headroom. */
	{
		uint8_t *w_sram =
			(uint8_t *)(uintptr_t)(SRAM_BASE + 0x10000UL);

		for (uint32_t i = 0; i < h->weight_size; i++)
			w_sram[i] = win[h->weight_offset + i];
		__DSB();
		u85_write64(&U85_Base_Pointers->BASEP_ARRAY[h->weight_region],
			     (uint64_t)(uintptr_t)w_sram);
		printf("M85: [7] TEST SLM_TEST_W_IN_SRAM: %lu weight bytes "
		       "copied DRAM->SRAM, BASEP[%lu]=0x%08lx\n",
		       (unsigned long)h->weight_size,
		       (unsigned long)h->weight_region,
		       (unsigned long)(uintptr_t)w_sram);
	}
#else
	/* 0-based convention (matches u85_model: weight_base points at the
	 * first weight byte; the stream's weight offsets start at 0).  The
	 * weight region base must be the weights themselves, NOT the image
	 * base -- pointing it at the image base made the NPU read the MVL1
	 * header + command stream as "weights" (garbage outputs). */
	u85_write64(&U85_Base_Pointers->BASEP_ARRAY[h->weight_region],
		     (uint64_t)(uintptr_t)(SLM_LOAD_WIN_BASE + h->weight_offset));
#endif
	u85_write64(&U85_Base_Pointers->BASEP_ARRAY[h->input_region],
		     (uint64_t)(uintptr_t)arena);
	if (h->scratch_region != h->weight_region)
		u85_write64(&U85_Base_Pointers->BASEP_ARRAY[h->scratch_region],
			     (uint64_t)(uintptr_t)arena);
	printf("M85: [7] BASEP_ARRAY[%lu]=0x%08lx (weights, DRAM+0x%lx), "
	       "BASEP_ARRAY[%lu]=0x%08lx (arena, SRAM), QCONFIG=0 ([7a])/1 "
	       "([7b])\n",
	       (unsigned long)h->weight_region,
	       (unsigned long)(SLM_LOAD_WIN_BASE + h->weight_offset),
	       (unsigned long)h->weight_offset,
	       (unsigned long)h->input_region,
	       (unsigned long)(uintptr_t)arena);

	uint32_t fault_a = 0, timeout_a = 0, mism_a = 0;
	uint32_t pass_a = npu_verify_vectors("7a",
					     (uint64_t)(uintptr_t)sram_cmd,
					     h->cmd_size, input, output,
					     &fault_a, &timeout_a, &mism_a);
	printf("M85: [7a] cmd fetch SRAM 0x%08lx: %lu/%lu vectors PASS "
	       "(faults %lu, timeouts %lu, mismatches %lu)\n",
	       (unsigned long)(uintptr_t)sram_cmd,
	       (unsigned long)pass_a, (unsigned long)MODEL_TEST_COUNT,
	       (unsigned long)fault_a, (unsigned long)timeout_a,
	       (unsigned long)mism_a);

	/* [7b]: command fetch from DRAM leaves the NPU on the EXT port
	 * (QCONFIG=1 -> MEM_ATTR1); [7a] fetched from SRAM with QCONFIG=0. */
	U85_Base->QCONFIG = 1U;
	uint64_t qbase_dram =
		(uint64_t)(uintptr_t)SLM_LOAD_WIN_BASE + h->cmd_offset;
	uint32_t fault_b = 0, timeout_b = 0, mism_b = 0;
	uint32_t pass_b = npu_verify_vectors("7b", qbase_dram, h->cmd_size,
					     input, output,
					     &fault_b, &timeout_b, &mism_b);
	printf("M85: [7b] cmd fetch DRAM 0x%08lx: %lu/%lu vectors PASS "
	       "(faults %lu, timeouts %lu, mismatches %lu)\n",
	       (unsigned long)(uintptr_t)qbase_dram,
	       (unsigned long)pass_b, (unsigned long)MODEL_TEST_COUNT,
	       (unsigned long)fault_b, (unsigned long)timeout_b,
	       (unsigned long)mism_b);

	if (pass_a == MODEL_TEST_COUNT && pass_b == MODEL_TEST_COUNT) {
		uint64_t npu_cycles = 0;
		uint32_t bench_fail = 0;
		uint32_t inferences =
			SLM_NPU_REPEATS * MODEL_TEST_COUNT;

		u85_pmu_init();
		{
			uint32_t host_before = DWT->CYCCNT;

			for (uint32_t r = 0; r < SLM_NPU_REPEATS; r++) {
				for (uint32_t i = 0;
				     i < MODEL_TEST_COUNT; i++) {
					uint64_t before, after;
					int result;

					for (uint32_t j = 0;
					     j < MODEL_TEST_INPUT_BYTES; j++)
						input[j] =
							model_test_inputs[i][j];
					__DSB();
					cache_clean(
						(const void *)(uintptr_t)input,
						MODEL_TEST_INPUT_BYTES);

					before = u85_pmu_cycles();
					result = u85_exec(qbase_dram,
							 h->cmd_size);
					after = u85_pmu_cycles();
					npu_cycles += after - before;

					__DSB();
					cache_invalidate(
						(const void *)(uintptr_t)output,
						MODEL_TEST_OUTPUT_BYTES);

					if (result != 1 ||
					    npu_output_max_diff(
						    output,
						    model_test_expected[i],
						    MODEL_TEST_OUTPUT_BYTES)
					    > MODEL_TEST_TOLERANCE)
						bench_fail++;
				}
			}

			/* Throughput report (integer-only; same style as
			 * u85_model's report_compute). */
			uint64_t total_macs =
				(uint64_t)h->macs * inferences;
			uint64_t host_cycles =
				(uint64_t)(DWT->CYCCNT - host_before);

			printf("M85: [7] benchmark: %lu repeats x %lu vectors, "
			       "%lu/%lu outputs PASS\n",
			       (unsigned long)SLM_NPU_REPEATS,
			       (unsigned long)MODEL_TEST_COUNT,
			       (unsigned long)(inferences - bench_fail),
			       (unsigned long)inferences);

			if (npu_cycles != 0 && total_macs != 0) {
				uint64_t cpm_x1000 =
					(npu_cycles * 1000ULL) / total_macs;
				uint64_t mmac_pmu_x1000 =
					(total_macs *
					 (uint64_t)SLM_NPU_CLOCK_HZ *
					 1000ULL) / (npu_cycles * 1000000ULL);
				uint64_t util_x1000 =
					(total_macs * 100000ULL) /
					(npu_cycles *
					 (uint64_t)SLM_NPU_MAC_UNITS);

				printf("M85: [7] U85 PMU: %llu cycles, "
				       "%llu.%03llu cycles/MAC, effective "
				       "array utilization %llu.%03llu%% "
				       "(assuming %lu MAC units)\n",
				       (unsigned long long)npu_cycles,
				       (unsigned long long)(cpm_x1000 / 1000ULL),
				       (unsigned long long)(cpm_x1000 % 1000ULL),
				       (unsigned long long)(util_x1000 / 1000ULL),
				       (unsigned long long)(util_x1000 % 1000ULL),
				       (unsigned long)SLM_NPU_MAC_UNITS);
				printf("M85: [7] PMU-derived throughput: "
				       "%llu.%03llu MMAC/s at %lu MHz NPU clock "
				       "(NPU clock = system clock)\n",
				       (unsigned long long)
				       (mmac_pmu_x1000 / 1000ULL),
				       (unsigned long long)
				       (mmac_pmu_x1000 % 1000ULL),
				       (unsigned long)(SLM_NPU_CLOCK_HZ /
						     1000000UL));
			}

			if (host_cycles != 0 && total_macs != 0) {
				uint64_t per_inf = host_cycles / inferences;
				uint64_t wall_us_x1000 =
					(per_inf * 1000000000ULL) /
					(uint64_t)M85_CLOCK_HZ;
				uint64_t mmac_wall_x1000 =
					(total_macs *
					 (uint64_t)M85_CLOCK_HZ * 1000ULL) /
					(host_cycles * 1000000ULL);

				printf("M85: [7] M85 wall: %llu.%03llu "
				       "us/inference @ %lu MHz, %llu.%03llu "
				       "MMAC/s\n",
				       (unsigned long long)
				       (wall_us_x1000 / 1000ULL),
				       (unsigned long long)
				       (wall_us_x1000 % 1000ULL),
				       (unsigned long)(M85_CLOCK_HZ / 1000000UL),
				       (unsigned long long)
				       (mmac_wall_x1000 / 1000ULL),
				       (unsigned long long)
				       (mmac_wall_x1000 % 1000ULL));
			}
		}

		if (bench_fail == 0) {
			pass_section(what);
			return 1;
		}
		printf("M85: [7] benchmark: %lu failed runs\n",
		       (unsigned long)bench_fail);
		ok = 0;
	}

	if (ok) {
		pass_section(what);
		return 1;
	}
	fail_section(what);
	return 0;
#endif /* MODEL_TEST_COUNT */
}

/* ======================================================================
 * [8] Phase 4: on-target TinyStories-1M generation.
 *
 * The M85 integer forward loop (libs/common/slm/slm_fwd.c, bit-exact port of
 * models/sim_forward_int.py) drives greedy decoding over the 33 Ethos-U85
 * matmul subgraphs: the master blob (models/tinystories_1m/on_target/
 * slm_weights.bin, laid out exactly as libs/common/slm/slm_dram_layout.h)
 * streams SD -> DRAM at DRAM_BASE; the M85 keeps embedding / LayerNorm /
 * scores / softmax / GELU in integer, the U85 runs qkv / o / fc1 / fc2 /
 * lm_head.  Per NPU call: BASEP[weight_region] -> that subgraph's Vela-packed
 * weights in DRAM (0-based convention), QBASE -> the command stream in DRAM
 * (QCONFIG=1, the proven [7b] fetch path), feature-map arena in shared SRAM.
 *
 * Regression target: the LLM_* arrays of models/vectors/tinystories_1m_dynamic
 * .h (compiled in via MODEL_VECTORS_HEADER; the Makefile errors out when
 * missing).  The coherence bar is fluent English, NOT token-exact match vs the
 * float host reference (greedy decoding is chaotic): the app prints the
 * generated streams for host-side decode (models/bpe_reference.py) and reports
 * match statistics; infrastructure errors (missing file, size, CRC32, NPU
 * fault/timeout) fail the section.
 *
 * Card prerequisite: copy models/tinystories_1m/on_target/slm_weights.bin to
 * the FAT32 card as 0:/models/SLM_WTS.BIN (8.3 name, FF_USE_LFN=0; override
 * with -DSLMS8_WTS_FILE='"0:/models/NAME.BIN"').  Absent file -> informational
 * skip, like section [6].
 * ====================================================================== */
#ifdef LLM_PROMPT_COUNT

#ifndef SLM8_WTS_FILE
#define SLM8_WTS_FILE	"0:/models/SLM_WTS.BIN"
#endif

/* U85 feature-map arena (region 1) in shared SRAM: the largest subgraph
 * scratch is lm_head's 50,336 B (measured; npu_manifest.json).  Placed at
 * SRAM_BASE+0x8000 so it cannot collide with section [7]'s window (cmd
 * stream @+0x0, arena @+0x1000); shared SRAM is 128 KiB. */
#define SLM8_ARENA_SRAM_OFF	0x8000UL
#define SLM8_ARENA_SIZE		50336UL

/* M85 forward-loop scratch, carved from the DRAM ACT_SCRATCH region (the
 * 50,257-byte logit view is the SRAM arena itself, not carved here). */
#define SLM8_SCRATCH_TOTAL \
	(4u * SLM_HIDDEN * sizeof(int64_t) +	/* x, h, h2, attn	  */ \
	 2u * SLM_MLP * sizeof(int64_t) +	/* fc1, gel		  */ \
	 2u * SLM_MAX_CTX * sizeof(int64_t) +	/* scores, expq	  */ \
	 SLM_MLP)				/* npu_in staging	  */
_Static_assert(SLM8_SCRATCH_TOTAL <= SLM_SZ_ACT_SCRATCH,
	       "section [8] scratch exceeds the ACT_SCRATCH reservation");

typedef struct {
	volatile int8_t *arena;	/* SRAM feature-map arena (region 1 base) */
	uint32_t calls;
	uint32_t faults;
	uint32_t timeouts;
} slm8_ctx_t;

/* Platform NPU-invocation callback (slm_fwd.h contract).  slm_fwd.c has
 * already quantised the input into f->npu_in; move it into the SRAM arena at
 * the stream's IFM offset, run the subgraph, and leave the int8 output where
 * the NPU wrote it (f->npu_out is a view of the arena -- no copy-back). */
static int slm8_run_npu(const slm_sg_t *sg, const int8_t *in,
			int8_t *out, void *user)
{
	slm8_ctx_t *ctx = (slm8_ctx_t *)user;
	uint32_t nwords = sg->in_dim / 4u;
	volatile uint32_t *dst =
		(volatile uint32_t *)(uintptr_t)(ctx->arena + sg->in_offset);
	const uint32_t *src = (const uint32_t *)(uintptr_t)in;
	int rc;

	(void)out;	/* the NPU writes the OFM straight into the arena */

	/* Staging copy DRAM -> SRAM in 32-bit words: in_dim is always a
	 * multiple of 4 (64/256) and in_offset 4-aligned, so word stores cover
	 * the input exactly; word accesses are the reliable path for shared
	 * SRAM (AGENTS.md, Problem 1). */
	for (uint32_t i = 0; i < nwords; i++)
		dst[i] = src[i];
	__DSB();

	/* Weight-region base for THIS subgraph: 0-based convention -- BASEP
	 * points at the first weight byte (the stream's weight offsets start
	 * at 0; the Phase 2 hang was pointing it at the image base). */
	u85_write64(&U85_Base_Pointers->BASEP_ARRAY[sg->weight_region],
		     (uint64_t)(uintptr_t)sg->wts);

	rc = u85_exec((uint64_t)(uintptr_t)sg->cmd, sg->cmd_size);
	ctx->calls++;

	if (rc == 1) {
		cache_invalidate((const void *)(uintptr_t)ctx->arena,
				SLM8_ARENA_SIZE);
		return 0;
	}
	if (rc == 0)
		ctx->timeouts++;
	else
		ctx->faults++;
	__DSB();
	return (rc == 0) ? -2 : -3;	/* timeout / fault -> slm_fwd latches */
}

static int section8_generation(void)
{
	const char *what = "8: on-target generation";
	uint8_t *win = (uint8_t *)(uintptr_t)SLM_LOAD_WIN_BASE;
	volatile int8_t *arena =
		(volatile int8_t *)(uintptr_t)(SRAM_BASE + SLM8_ARENA_SRAM_OFF);
	uint32_t r_cyc = 0, r_bytes = 0;
	FILINFO fno;
	FRESULT fr;
	uint32_t crc;

	printf("M85: [8] on-target generation: %d prompts x %d tokens, blob "
	       "%s, SRAM arena %lu B @ 0x%08lx\n",
	       (int)LLM_PROMPT_COUNT, (int)LLM_GEN_TOKENS, SLM8_WTS_FILE,
	       (unsigned long)SLM8_ARENA_SIZE,
	       (unsigned long)(uintptr_t)arena);

	/* ---- card file ---- */
	fr = f_stat(SLM8_WTS_FILE, &fno);
	if (fr != FR_OK) {
		printf("M85: [8] %s not on card (%s) - on-target generation "
		       "skipped (informational).  To enable: copy "
		       "models/tinystories_1m/on_target/slm_weights.bin to the "
		       "FAT32 card as %s (8.3 names only)\n",
		       SLM8_WTS_FILE, sdio_fr_name(fr), SLM8_WTS_FILE);
		return 1;
	}
	if ((uint32_t)fno.fsize != SLM8_BLOB_SIZE) {
		printf("M85: [8] %s is %lu bytes, expected %lu (SLM8_BLOB_SIZE)"
		       " ... UNEXPECTED\n", SLM8_WTS_FILE,
		       (unsigned long)fno.fsize,
		       (unsigned long)SLM8_BLOB_SIZE);
		fail_section(what);
		return 0;
	}

	/* ---- SD -> DRAM (the Phase 1 path: fixed ofs += br chunk loop) ---- */
	fr = stream_file_to_window(SLM8_WTS_FILE, win, SLM8_BLOB_SIZE,
				   &r_cyc, &r_bytes);
	if (fr != FR_OK || r_bytes != SLM8_BLOB_SIZE) {
		printf("M85: [8] streamed read %s ... (%s, %u/%lu bytes)\n",
		       SLM8_WTS_FILE, sdio_fr_name(fr), (unsigned)r_bytes,
		       (unsigned long)SLM8_BLOB_SIZE);
		fail_section(what);
		return 0;
	}
	report_rate("[8] SD->DRAM load (master blob)", r_bytes, r_cyc);

	/* ---- integrity: CRC32 with zlib semantics (same as crc32_bytes
	 * chaining in the MVL1 paths) ---- */
	crc = crc32_bytes(0xFFFFFFFFUL, win, SLM8_BLOB_SIZE)
		^ 0xFFFFFFFFUL;
	if (crc != SLM8_BLOB_CRC32) {
		printf("M85: [8] blob CRC32 ... MISMATCH (got 0x%08lx, "
		       "expected 0x%08lx)\n", (unsigned long)crc,
		       (unsigned long)SLM8_BLOB_CRC32);
		fail_section(what);
		return 0;
	}
	printf("M85: [8] blob CRC32 0x%08lx OK (sha256 %s)\n",
	       (unsigned long)crc, SLM8_BLOB_SHA256);

	/* ---- forward-loop tables ---- */
	static slm_sg_t sg8[SLM_N_SUBGRAPHS];
	static slm_bnd_t bnd8[SLM_N_SUBGRAPHS];
	static int32_t gen[LLM_GEN_TOKENS];
	slm_fwd_t f;
	memset(&f, 0, sizeof f);

	f.wte = (const int8_t *)(uintptr_t)SLM_ABS(SLM_OFF_WTE);
	f.wpe = (const int8_t *)(uintptr_t)SLM_ABS(SLM_OFF_WPE);
	f.ln = (const int32_t *)(uintptr_t)SLM_ABS(SLM_OFF_LN);
	f.exp_lut = (const int32_t *)(uintptr_t)SLM_ABS(SLM_OFF_EXP_LUT);
	f.tanh_lut = (const int32_t *)(uintptr_t)SLM_ABS(SLM_OFF_TANH_LUT);
	f.MS = slm_ms_arr;
	f.SV = slm_sv_arr;

	/* M85 scratch carved from the DRAM ACT_SCRATCH region; every int64
	 * carve stays 8-byte aligned (region base is 256-aligned, each carve
	 * so far is a multiple of 8). */
	uint8_t *scr = (uint8_t *)(uintptr_t)SLM_ABS(SLM_OFF_ACT_SCRATCH);
	uint32_t so = 0;
	f.x = (int64_t *)(uintptr_t)(scr + so);
	so += SLM_HIDDEN * sizeof(int64_t);
	f.h = (int64_t *)(uintptr_t)(scr + so);
	so += SLM_HIDDEN * sizeof(int64_t);
	f.h2 = (int64_t *)(uintptr_t)(scr + so);
	so += SLM_HIDDEN * sizeof(int64_t);
	f.attn = (int64_t *)(uintptr_t)(scr + so);
	so += SLM_HIDDEN * sizeof(int64_t);
	f.fc1 = (int64_t *)(uintptr_t)(scr + so);
	so += SLM_MLP * sizeof(int64_t);
	f.gel = (int64_t *)(uintptr_t)(scr + so);
	so += SLM_MLP * sizeof(int64_t);
	f.scores = (int64_t *)(uintptr_t)(scr + so);
	so += SLM_MAX_CTX * sizeof(int64_t);
	f.expq = (int64_t *)(uintptr_t)(scr + so);
	so += SLM_MAX_CTX * sizeof(int64_t);
	f.npu_in = (int8_t *)(uintptr_t)(scr + so);
	so += SLM_MLP;
	/* KV cache: layer-major, K block then V block, rows = positions. */
	f.K = (int8_t *)(uintptr_t)SLM_ABS(SLM_OFF_KV_CACHE);
	f.V = f.K + SLM_N_LAYERS * SLM_MAX_CTX * SLM_HIDDEN;

	uint32_t fm_region = 0;
	int fm_uniform = 1;
	int out_off_uniform = 1;
	uint64_t total_macs = 0;
	for (uint32_t i = 0; i < SLM_N_SUBGRAPHS; i++) {
		sg8[i].cmd = (const uint8_t *)(uintptr_t)slm_sg_cmd_addr[i];
		sg8[i].cmd_size = slm_sg_cmd_size[i];
		sg8[i].wts = (const uint8_t *)(uintptr_t)slm_sg_wts_addr[i];
		sg8[i].weight_region = slm_sg_wts_region[i];
		sg8[i].input_region = slm_sg_fm_in_region[i];
		sg8[i].output_region = slm_sg_fm_out_region[i];
		sg8[i].scratch_region = slm_sg_scratch_region[i];
		sg8[i].in_dim = slm_sg_in_dim[i];
		sg8[i].out_dim = slm_sg_out_dim[i];
		sg8[i].in_offset = slm_sg_in_offset[i];
		sg8[i].out_offset = slm_sg_out_offset[i];
		bnd8[i].qin = slm_bnd_qin[i];
		bnd8[i].zp_in = slm_bnd_zp_in[i];
		bnd8[i].qout = slm_bnd_qout[i];
		bnd8[i].zp_out = slm_bnd_zp_out[i];
		total_macs += (uint64_t)sg8[i].in_dim * sg8[i].out_dim;

		if (sg8[i].in_dim > SLM_MLP ||
		    sg8[i].in_offset + sg8[i].in_dim > SLM8_ARENA_SIZE ||
		    sg8[i].out_offset + sg8[i].out_dim > SLM8_ARENA_SIZE) {
			printf("M85: [8] subgraph %u does not fit the SRAM "
			       "arena (in %lu+%lu, out %lu+%lu, arena %lu)\n",
			       (unsigned)i, (unsigned long)sg8[i].in_offset,
			       (unsigned long)sg8[i].in_dim,
			       (unsigned long)sg8[i].out_offset,
			       (unsigned long)sg8[i].out_dim,
			       (unsigned long)SLM8_ARENA_SIZE);
			fail_section(what);
			return 0;
		}
		if (i == 0) {
			fm_region = sg8[i].input_region;
		} else if (sg8[i].input_region != fm_region ||
			   sg8[i].output_region != fm_region ||
			   sg8[i].scratch_region != fm_region ||
			   sg8[i].out_offset != sg8[0].out_offset) {
			fm_uniform = 0;
		}
	}
	f.sg = sg8;
	f.bnd = bnd8;
	/* f->npu_out is a view of the SRAM arena: the NPU writes every OFM at
	 * region+out_offset; the single view requires uniform out_offset. */
	f.npu_out = (int8_t *)(uintptr_t)(arena + sg8[0].out_offset);
	if (!fm_uniform) {
		printf("M85: [8] subgraph feature-map regions/out_offsets are "
		       "not uniform - the single SRAM arena view does not apply\n");
		fail_section(what);
		return 0;
	}
	printf("M85: [8] %u subgraphs, %llu MACs/token, feature-map region %lu, "
	       "weights/cmd in DRAM, arena in SRAM\n",
	       (unsigned)SLM_N_SUBGRAPHS, (unsigned long long)total_macs,
	       (unsigned long)fm_region);

	/* ---- NPU init (same arrangement as the proven [7b]: weights via the
	 * EXT port, feature maps via the SRAM port, command fetch from DRAM) ---- */
	U85_Base->CMD = U85_CMD_CE_Msk;
	U85_Base->RESET = 0U;
	if (!u85_wait_reset_done()) {
		printf("M85: [8] U85 soft reset ... TIMEOUT\n");
		fail_section(what);
		return 0;
	}
	U85_Base->CMD = U85_CMD_CE_Msk;
	U85_Base->MEM_ATTR0 = U85_MEM_ATTR_SRAM;
	U85_Base->MEM_ATTR1 = U85_MEM_ATTR_EXT;
	U85_Base->MEM_ATTR2 = U85_MEM_ATTR_EXT;
	U85_Base->MEM_ATTR3 = U85_MEM_ATTR_EXT;
	U85_Base->QCONFIG = 1U;		/* cmd fetch via EXT port (DRAM) */
	U85_Base->REGIONCFG = 0x1U;	/* region 0 (weights) -> EXT port */
	U85_Base->AXI_SRAM = U85_AXI_SRAM_DEFAULT;
	U85_Base->AXI_EXT = U85_AXI_EXT_DEFAULT;
	u85_write64(&U85_Base_Pointers->BASEP_ARRAY[fm_region],
		     (uint64_t)(uintptr_t)arena);

	/* ---- greedy generation ---- */
	slm8_ctx_t ctx;
	ctx.arena = arena;
	ctx.calls = 0;
	ctx.faults = 0;
	ctx.timeouts = 0;
	f.run_npu = slm8_run_npu;
	f.run_npu_user = &ctx;

	uint64_t total_steps = 0;
	uint64_t total_cyc = 0;
	int infra_fail = 0;
	for (uint32_t p = 0; p < LLM_PROMPT_COUNT; p++) {
		uint32_t poff = (uint32_t)llm_prompt_offsets[p];
		uint32_t plen = (uint32_t)llm_prompt_offsets[p + 1] - poff;
		uint32_t eoff = (uint32_t)llm_expected_offsets[p];
		uint32_t steps = plen + LLM_GEN_TOKENS - 1;
		uint32_t cyc0 = DWT->CYCCNT;
		uint32_t match = 0, first_div = LLM_GEN_TOKENS;

		slm_fwd_reset(&f);
		int32_t last = -1;
		for (uint32_t i = 0; i < plen; i++)
			last = slm_fwd_step(&f, llm_prompt_tokens[poff + i]);
		gen[0] = last;
		for (uint32_t t = 1; t < LLM_GEN_TOKENS; t++)
			gen[t] = last = slm_fwd_step(&f, gen[t - 1]);
		uint32_t cyc = DWT->CYCCNT - cyc0;
		total_steps += steps;
		total_cyc += cyc;

		for (uint32_t t = 0; t < LLM_GEN_TOKENS; t++) {
			if (gen[t] == llm_expected_tokens[eoff + t])
				match++;
			else if (first_div == LLM_GEN_TOKENS)
				first_div = t;
		}
		printf("M85: [8] prompt %u (%u tokens): %u/%d match vs the "
		       "host reference, first divergence at %u; %lu cycles/step "
		       "(%lu.%03lu ms @ %lu Hz)\n",
		       (unsigned)p, (unsigned)plen, (unsigned)match,
		       (int)LLM_GEN_TOKENS, (unsigned)first_div,
		       (unsigned long)(cyc / steps),
		       (unsigned long)((uint64_t)cyc / steps / M85_CLOCK_HZ),
		       (unsigned long)(((uint64_t)cyc / steps * 1000u)
				      / M85_CLOCK_HZ % 1000u),
		       (unsigned long)M85_CLOCK_HZ);
		printf("M85: [8]   gen[%u]=", (unsigned)p);
		for (uint32_t t = 0; t < LLM_GEN_TOKENS; t++)
			printf("%s%d", t ? "," : "", (int)gen[t]);
		printf("\nM85: [8]   exp[%u]=", (unsigned)p);
		for (uint32_t t = 0; t < LLM_GEN_TOKENS; t++)
			printf("%s%d", t ? "," : "",
			       (int)llm_expected_tokens[eoff + t]);
		printf("\n");

		if (f.err) {
			printf("M85: [8] prompt %u: forward loop latched "
			       "err=%d (first NPU failure)\n", (unsigned)p,
			       (int)f.err);
			infra_fail = 1;
			/* keep generating: the remaining prompts localise the
			 * failure the same way (platform error path) */
		}
	}

	if (f.err || ctx.faults || ctx.timeouts) {
		printf("M85: [8] NPU failures: latched err=%d, faults=%lu, "
		       "timeouts=%lu of %lu calls\n", (int)f.err,
		       (unsigned long)ctx.faults,
		       (unsigned long)ctx.timeouts,
		       (unsigned long)ctx.calls);
		fail_section(what);
		return 0;
	}
	if (infra_fail) {
		fail_section(what);
		return 0;
	}
	uint64_t total_mac_work = total_macs * total_steps;
	uint64_t cpm_x1000 = total_mac_work ?
		(total_cyc * 1000u) / total_mac_work : 0u;
	uint64_t mmac_x1000 = total_cyc ?
		(total_mac_work * M85_CLOCK_HZ) / total_cyc / 1000u : 0u;

	printf("M85: [8] %lu NPU calls, %llu steps, %llu.%03llu cycles/MAC "
	       "(%llu.%03llu MMAC/s wall @ %lu MHz)\n",
	       (unsigned long)ctx.calls, (unsigned long long)total_steps,
	       (unsigned long long)(cpm_x1000 / 1000u),
	       (unsigned long long)(cpm_x1000 % 1000u),
	       (unsigned long long)(mmac_x1000 / 1000u),
	       (unsigned long long)(mmac_x1000 % 1000u),
	       (unsigned long)(M85_CLOCK_HZ / 1000000UL));
	pass_section(what);
	return 1;
}

#else  /* !LLM_PROMPT_COUNT */

static int section8_generation(void)
{
	printf("M85: [8] skipped (the compiled-in vectors are not the LLM token "
	       "format; build with MODEL=tinystories_1m_dynamic)\n");
	return 1;
}

#endif /* LLM_PROMPT_COUNT */

/*
 * [5] Cleanup: unlink everything this run created, verify the files are
 * gone, and remove /models if this run created it and it is now empty.
 * Runs even when earlier sections failed, so the card is always left as it
 * was found.
 */
static int section5_cleanup(void)
{
	const char *what = "5: cleanup";
	static const char *const names[] = {
		"0:/models/SLMDEMO.MVL",
		"0:/models/CORRUPT.MVL",
		"0:/models/BADMAGIC.MVL",
		"0:/models/DIAG1.DAT",
		"0:/models/DIAG2.DAT",
		"0:/models/DIAG3.DAT",
		"0:/models/DIAG4.DAT",
		"0:/models/DIAG5.DAT",
		"0:/models/DIAG7.DAT",
		"0:/models/DIAG8A.DAT",
		"0:/models/DIAG8B.DAT",
		"0:/models/DIAG8C.DAT",
		"0:/models/DIAG8D.DAT",
		"0:/models/DIAG8E.DAT",
		"0:/models/DIAGT0.DAT",
		"0:/models/DIAGT1.DAT",
		"0:/models/DIAGT2.DAT",
		"0:/models/DIAGT3.DAT",
		"0:/models/DIAGT4.DAT",
		"0:/models/DIAGT5.DAT",
	};
	int ok = 1;

	for (unsigned i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
		FRESULT fr = f_unlink(names[i]);

		if (fr == FR_OK || fr == FR_NO_FILE) {
			printf("M85: [5] unlink %s ... %s\n", names[i],
			       (fr == FR_OK) ? "deleted" : "did not exist");
		} else {
			printf("M85: [5] unlink %s ... UNEXPECTED (%s) - "
			       "file may remain on the card\n",
			       names[i], sdio_fr_name(fr));
			ok = 0;
		}
	}

	if (created_real) {
		char card_name[16];

		sfn83_name(card_name, SLM_MODEL_NAME);
		{
			char path[32];
			size_t base_len = strlen("0:/models/");

			memcpy(path, "0:/models/", base_len);
			memcpy(path + base_len, card_name,
			       strlen(card_name) + 1);
			FRESULT fr = f_unlink(path);

			if (fr == FR_OK || fr == FR_NO_FILE) {
				printf("M85: [5] unlink %s ... %s\n", path,
				       (fr == FR_OK) ? "deleted"
						    : "did not exist");
			} else {
				printf("M85: [5] unlink %s ... UNEXPECTED "
				       "(%s) - file may remain on the card\n",
				       path, sdio_fr_name(fr));
				ok = 0;
			}
		}
	}

	/* Belt-and-braces: scan /models for a stale entry from this run. */
	{
		DIR dir;
		FILINFO fno;
		int n_left = 0;

		FRESULT fr = f_opendir(&dir, "0:/models");

		if (fr == FR_OK) {
			for (;;) {
				fr = f_readdir(&dir, &fno);
				if (fr != FR_OK || fno.fname[0] == '\0')
					break;
				if (!(fno.fattrib & AM_DIR))
					n_left++;
			}
			f_closedir(&dir);
			printf("M85: [5] /models scan: %d file(s) remain\n",
			       n_left);
			if (n_left == 0 && models_dir_created) {
				/* We created the directory and it is empty:
				 * remove it so the card is exactly as found. */
				fr = f_unlink("0:/models");
				if (fr == FR_OK || fr == FR_NO_FILE) {
					printf("M85: [5] remove empty /models "
					       "... done\n");
					models_dir_created = 0;
				} else {
					printf("M85: [5] remove empty /models "
					       "... UNEXPECTED (%s)\n",
					       sdio_fr_name(fr));
					ok = 0;
				}
			}
		} else {
			printf("M85: [5] /models scan ... open failed (%s)\n",
			       sdio_fr_name(fr));
			ok = 0;
		}
	}

	if (ok) {
		pass_section(what);
		return 1;
	}
	fail_section(what);
	return 0;
}

int main(void)
{
	UartStdOutInit();

	printf("TEST_ID=FW-LLM-001 CORE=M85 PHASE=1 START\n");
	printf("M85: MilliSoC SD -> DRAM model-load pipeline "
	       "(FW-LLM-001 Phase 1)\n");
	printf("M85: DRAM load window 0x%08lx (%lu bytes), staging 0x%08lx "
	       "(%lu bytes), flash model base 0x%08lx, model name \"%s\"\n",
	       (unsigned long)SLM_LOAD_WIN_BASE,
	       (unsigned long)SLM_LOAD_WINDOW,
	       (unsigned long)SLM_STAGE_BASE,
	       (unsigned long)SLM_STAGE_SIZE,
	       (unsigned long)(FLASH_BASE + SLM_FLASH_MODEL_OFFSET),
	       SLM_MODEL_NAME);

	if (!dwt_cycles_init())
		printf("M85: WARNING: DWT cycle counter unavailable; "
		       "throughput numbers will read 0\n");

	int mounted = section0_mount();

	if (mounted) {
		section1_models_dir();
		sectionD_diagnostics();
		section2_synth_roundtrip();
		section3_negative();
		section4_real_model();
		section6_card_model();
		section7_npu_run();
		section8_generation();
		section5_cleanup();
	} else {
		printf("M85: [1-7] skipped (mount failed; nothing was "
		       "created, nothing to clean)\n");
	}

	int overall = (slm_failures == 0);

	printf("TEST_ID=FW-LLM-001 CORE=M85 PHASE=1 %s (%d failed "
	       "section(s))\n", overall ? "PASS" : "FAIL", slm_failures);
	printf("M85: %s\n", overall ? "*** TEST PASS ***"
				    : "*** TEST FAIL ***");
	UartEndSimulation();
	return 0;	/* not reached */
}