/*
 * milliSoC FW-LLM-001 Phase 0.3: SD read-throughput characterisation
 * (Cortex-M85 side)
 *
 * Measures sustained MB/s for a multi-MB FAT32 file, through FatFs, in both
 * driver read modes, and reports the write rate of the staging file:
 *
 *   [0] Mount sanity: FAT32 volume + card geometry + effective bus width.
 *   [1] Write benchmark: create the test file (SDIO_PERF_FILE_KB, default
 *       4 MiB) with a position-dependent pattern; times the f_write() calls
 *       (WRMULTI + controller-DMA path, SDMULTI=1).
 *   [2] CPU-mode read benchmark: SDMULTI=0 -> the driver issues one CMD17
 *       per sector and the CPU drains the RX FIFO (sdio_read_block).
 *   [3] DMA-mode read benchmark: SDMULTI=1 -> CMD18 (READ_MULTIPLE) +
 *       the controller's internal DMA writes the destination buffer.
 *   [4] Cleanup: f_unlink() + verify the file is gone; the card is left
 *       exactly as it was found.
 *
 * Timing method: the M85 DWT cycle counter (the same absolute reference the
 * other FW-LLM-001 apps use) brackets *only* the f_read()/f_write() calls;
 * pattern verification runs outside the timed region so CPU-side checking
 * cannot throttle the measured transfer rate.  MB/s is computed with integer
 * arithmetic only (the M85 configuration is integer-MVE-only, no FPU).
 *
 * Expectation setting (plan Phase 0.3): "a ~4 MB model should load in
 * seconds, not minutes".  The effective SD clock on this 30 MHz system is
 * ~7.5 MHz (the divider codes were calibrated for 100 MHz); at 1-bit bus
 * width the wire rate is ~0.94 MB/s, at 4-bit ~3.75 MB/s.
 *
 * Result protocol: TEST_ID=FW-LLM-001 markers + a final
 * "*** TEST PASS/FAIL ***" line; tools/hw_run.py exits non-zero on any
 * FAIL line.
 */

#include "millisoc_platform_m.h"
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "ff.h"
#include "diskio.h"
#include "sdiodrv.h"

#ifndef DRAM_BASE
#define DRAM_BASE		0x90000000UL
#endif

/* M85 core clock, the DWT wall-clock reference.  Override if the bitstream
 * differs (system clock is 30 MHz on the current FPGA -- see AGENTS.md). */
#ifndef M85_CLOCK_HZ
#define M85_CLOCK_HZ		30000000UL
#endif

/* Test file size.  Default 4 MiB matches the plan's "~4 MB model" load-time
 * expectation; override with -DSDIO_PERF_FILE_KB=... */
#ifndef SDIO_PERF_FILE_KB
#define SDIO_PERF_FILE_KB	4096u
#endif

/* Per-call f_read()/f_write() chunk size.  FatFs bounds each disk_read() at a
 * cluster boundary anyway, so this mostly sets how much FatFs-level overhead
 * is amortised per timed call.  Override with -DSDIO_PERF_CHUNK_KB=... */
#ifndef SDIO_PERF_CHUNK_KB
#define SDIO_PERF_CHUNK_KB	32u
#endif

#define TST_NAME	"0:/SDIOPERF.TST"
#define TST_SIZE	((SDIO_PERF_FILE_KB) * 1024u)
#define CHUNK_SIZE	((SDIO_PERF_CHUNK_KB) * 1024u)

#if (CHUNK_SIZE % 512u) != 0
#error "chunk size must be a multiple of the 512-byte sector"
#endif
#if (TST_SIZE % CHUNK_SIZE) != 0
#error "file size must be a multiple of the chunk size"
#endif

/* Position-dependent file pattern (same as sdio_dram): catches misalignment,
 * repeats/wraps (e.g. the old LGFIFO=7 x4 FIFO wrap), inversions and
 * stuck-at bytes. */
#define TST_PATTERN(i)	((uint8_t)((i) ^ ((i) >> 8) ^ 0xA5))

/* Throughput sanity floor: anything below this is a pathology (hang-adjacent),
 * not a measurement.  The 1-bit @ 7.5 MHz wire rate is ~0.94 MB/s, so this
 * is ~50x below expectation but far above "stuck". */
#define MIN_PLAUSIBLE_MBPS_X1000	50u	/* 0.050 MB/s */

static int sdio_perf_failures;

/* Build-time SDMULTI default, captured in main() before any benchmark toggles
 * it; bench_read() restores it afterwards. */
static int s_sdmulti_build_default = 1;

/* Benchmark file buffer: one chunk in DRAM (0x9000_0000), reused for the
 * write staging and both read benchmarks.  The SDIO controller's internal DMA
 * is an external bus master, so the buffer must live in system memory it can
 * reach; 32-byte aligned by construction (DRAM base is 4 KiB-aligned). */
#define BUF_ADDR	DRAM_BASE
static uint8_t *buf;

static FATFS sdio_fs;
static FIL sdio_fil;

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

static int dwt_cycles_init(void)
{
	CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
	DWT->CYCCNT = 0u;
	DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
	return (DWT->CTRL & DWT_CTRL_CYCCNTENA_Msk) != 0u;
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
	sdio_perf_failures++;
}

static void pass_section(const char *what)
{
	printf("M85: [section %s] ... PASS\n", what);
}

static void fill_pattern(uint8_t *b, size_t base, size_t len)
{
	for (size_t i = 0; i < len; i++)
		b[i] = TST_PATTERN(base + i);
}

/* Count bytes that differ from the position-dependent pattern. */
static size_t count_pattern_mismatches(const uint8_t *b, size_t base,
				       size_t len)
{
	size_t nbad = 0;

	for (size_t i = 0; i < len; i++)
		if (b[i] != TST_PATTERN(base + i))
			nbad++;
	return nbad;
}

/* Integer-only rate reporting: bps = bytes * clock / cycles, printed as
 * %lu.%03lu MB/s (no FPU in this configuration). */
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

/*
 * [0] Mount sanity: FAT32 volume, card geometry, effective bus width.
 */
static int section0_mount(void)
{
	const char *what = "0: FAT32 mount";
	FRESULT fr = f_mount(&sdio_fs, "0:", 1);

	if (fr != FR_OK) {
		printf("M85: [0] mount volume \"0:\" ... FAIL (%s)\n",
		       sdio_fr_name(fr));
		sdio_perf_failures++;
		return 0;
	}
	printf("M85: [0] mount volume \"0:\" ... OK\n");

	int ok = 1;

	if (sdio_fs.fs_type == FS_FAT32) {
		printf("M85: [0] volume filesystem ... FAT32 "
		       "(%u FATs, cluster size %u sector(s))\n",
		       (unsigned)sdio_fs.n_fats,
		       (unsigned)sdio_fs.csize);
	} else {
		printf("M85: [0] volume filesystem ... UNEXPECTED "
		       "(fs_type=%u)\n", (unsigned)sdio_fs.fs_type);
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

	printf("M85: [0] driver config: SDMULTI=%d (build default), "
	       "bus width %d-bit, M85 clock %lu Hz, test file %lu KiB in "
	       "%lu KiB chunks\n",
	       SDMULTI, sdio_bus_width_bits,
	       (unsigned long)M85_CLOCK_HZ,
	       (unsigned long)SDIO_PERF_FILE_KB,
	       (unsigned long)SDIO_PERF_CHUNK_KB);

	if (ok) {
		pass_section(what);
		return 1;
	}
	fail_section(what);
	return 0;
}

/*
 * [1] Write benchmark: create the test file and time the f_write() calls.
 * The write path is WRMULTI + controller DMA (SDMULTI=1 build default).
 */
static int section1_write_bench(uint32_t *rate_out)
{
	const char *what = "1: write benchmark (WRMULTI+DMA)";
	uint32_t total_cycles = 0;
	uint32_t calls = 0;
	int ok = 1;

	FRESULT fr = f_open(&sdio_fil, TST_NAME,
			    FA_CREATE_ALWAYS | FA_WRITE);

	if (fr != FR_OK) {
		printf("M85: [1] f_open(create) ... FAIL (%s)\n",
		       sdio_fr_name(fr));
		sdio_perf_failures++;
		return 0;
	}

	for (uint32_t off = 0; off < TST_SIZE; off += CHUNK_SIZE) {
		fill_pattern(buf, off, CHUNK_SIZE);

		uint32_t t0 = DWT->CYCCNT;

		UINT bw = 0;

		fr = f_write(&sdio_fil, buf, CHUNK_SIZE, &bw);

		uint32_t t1 = DWT->CYCCNT;

		if (fr != FR_OK || bw != CHUNK_SIZE) {
			printf("M85: [1] f_write @%lu ... FAIL (%s, "
			       "%u/%u)\n",
			       (unsigned long)off, sdio_fr_name(fr),
			       (unsigned)bw, (unsigned)CHUNK_SIZE);
			ok = 0;
			break;
		}
		total_cycles += t1 - t0;
		calls++;
	}
	f_close(&sdio_fil);

	if (!ok) {
		fail_section(what);
		*rate_out = 0;
		return 0;
	}

	FILINFO fno;

	fr = f_stat(TST_NAME, &fno);

	if (fr != FR_OK || fno.fsize != TST_SIZE) {
		printf("M85: [1] f_stat after write ... FAIL (%s, size %lu)\n",
		       sdio_fr_name(fr),
		       (fr == FR_OK) ? (unsigned long)fno.fsize : 0UL);
		fail_section(what);
		*rate_out = 0;
		return 0;
	}

	printf("M85: [1] wrote %lu bytes in %u f_write() call(s)\n",
	       (unsigned long)TST_SIZE, calls);
	*rate_out = report_rate("write (WRMULTI+DMA, SDMULTI=1)",
				 TST_SIZE, total_cycles);

	if (*rate_out >= MIN_PLAUSIBLE_MBPS_X1000) {
		pass_section(what);
		return 1;
	}
	printf("M85: [1] WARNING: write rate below the sanity floor\n");
	fail_section(what);
	return 0;
}

/*
 * [2]/[3] Read benchmark in one driver mode: SDMULTI=0 (CPU-PIO, CMD17 per
 * sector) or 1 (CMD18 + controller DMA).  Times only the f_read() calls;
 * pattern verification runs outside the timed region.
 */
static int bench_read(const char *what, int mode, uint32_t *rate_out)
{
	uint32_t total_cycles = 0;
	uint32_t calls = 0;
	size_t nbad = 0;
	size_t first_bad = 0;
	int ok = 1;

	SDMULTI = mode;

	FRESULT fr = f_open(&sdio_fil, TST_NAME, FA_READ);

	if (fr != FR_OK) {
		printf("M85: [?] %s: f_open(read) ... FAIL (%s)\n",
		       what, sdio_fr_name(fr));
		SDMULTI = s_sdmulti_build_default;
		sdio_perf_failures++;
		return 0;
	}

	for (uint32_t off = 0; off < TST_SIZE; off += CHUNK_SIZE) {
		/* Sentinel so a no-op read cannot pass on stale data. */
		memset(buf, 0x33, CHUNK_SIZE);

		uint32_t t0 = DWT->CYCCNT;

		UINT br = 0;

		fr = f_read(&sdio_fil, buf, CHUNK_SIZE, &br);

		uint32_t t1 = DWT->CYCCNT;

		if (fr != FR_OK || br != CHUNK_SIZE) {
			printf("M85: [?] %s: f_read @%lu ... FAIL (%s, "
			       "%u/%u)\n",
			       what, (unsigned long)off, sdio_fr_name(fr),
			       (unsigned)br, (unsigned)CHUNK_SIZE);
			ok = 0;
			break;
		}
		total_cycles += t1 - t0;
		calls++;

		size_t bad = count_pattern_mismatches(buf, off, CHUNK_SIZE);

		if (bad != 0 && nbad == 0)
			first_bad = off;
		nbad += bad;
	}
	f_close(&sdio_fil);

	SDMULTI = s_sdmulti_build_default;	/* restore the build-time default */

	if (!ok) {
		fail_section(what);
		*rate_out = 0;
		return 0;
	}

	printf("M85: [?] %s: read %lu bytes in %u f_read() call(s)\n",
	       what, (unsigned long)TST_SIZE, calls);
	if (nbad != 0) {
		printf("M85: [?] %s: DATA MISMATCH: %lu/%lu bytes differ "
		       "(first at offset %lu)\n",
		       what, (unsigned long)nbad, (unsigned long)TST_SIZE,
		       (unsigned long)first_bad);
		fail_section(what);
		*rate_out = 0;
		return 0;
	}
	printf("M85: [?] %s: data integrity ... OK (0/%lu bytes differ)\n",
	       what, (unsigned long)TST_SIZE);

	*rate_out = report_rate(what, TST_SIZE, total_cycles);

	if (*rate_out >= MIN_PLAUSIBLE_MBPS_X1000) {
		pass_section(what);
		return 1;
	}
	printf("M85: [?] WARNING: read rate below the sanity floor\n");
	fail_section(what);
	return 0;
}

/*
 * [4] Cleanup: delete the test file and verify it is gone.  Run this even if
 * earlier sections failed, so the card is always left as it was found.
 */
static int section4_cleanup(void)
{
	const char *what = "4: cleanup (f_unlink)";
	int ok = 1;

	FRESULT fr = f_unlink(TST_NAME);

	if (fr == FR_OK || fr == FR_NO_FILE) {
		/* FR_NO_FILE means the file was never created (an earlier
		 * section failed before f_open) - the card is clean either
		 * way, which is the goal of this section. */
		printf("M85: [4] f_unlink ... OK (%s)\n",
		       (fr == FR_OK) ? "file deleted"
				    : "file did not exist");
	} else {
		printf("M85: [4] f_unlink ... UNEXPECTED (%s) - file may "
		       "remain on the card\n", sdio_fr_name(fr));
		ok = 0;
	}

	FILINFO fno;

	fr = f_stat(TST_NAME, &fno);

	if (fr == FR_NO_FILE) {
		printf("M85: [4] f_stat after unlink: file gone ... OK\n");
	} else {
		printf("M85: [4] f_stat after unlink ... UNEXPECTED (%s)\n",
		       sdio_fr_name(fr));
		ok = 0;
	}

	/* Belt-and-braces: scan the root directory for a stale entry. */
	DIR dir;
	int found = 0;

	fr = f_opendir(&dir, "0:/");

	if (fr == FR_OK) {
		for (;;) {
			fr = f_readdir(&dir, &fno);
			if (fr != FR_OK || fno.fname[0] == '\0')
				break;
			if (strcmp(fno.fname, "SDIOPERF.TST") == 0)
				found++;
		}
		f_closedir(&dir);
		printf("M85: [4] root directory scan: %d stale entr%s\n",
		       found, (found == 1) ? "y" : "ies");
		if (found != 0)
			ok = 0;
	} else {
		printf("M85: [4] root directory scan ... open failed (%s)\n",
		       sdio_fr_name(fr));
		ok = 0;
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

	s_sdmulti_build_default = SDMULTI;	/* capture before any toggling */

	printf("TEST_ID=FW-LLM-001 CORE=M85 PHASE=0.3 START\n");
	printf("M85: MilliSoC SD throughput characterisation "
	       "(FW-LLM-001 Phase 0.3)\n");
	printf("M85: SDIO controller 0x%08lx, bench buffer 0x%08lx, "
	       "M85 clock %lu Hz\n",
	       (unsigned long)SDIO_BASE, (unsigned long)DRAM_BASE,
	       (unsigned long)M85_CLOCK_HZ);

	if (!dwt_cycles_init()) {
		printf("M85: DWT cycle counter unavailable - rates would be "
		       "meaningless\n");
	}

	buf = (uint8_t *)(uintptr_t)BUF_ADDR;

	int mounted = section0_mount();

	uint32_t rate_write = 0, rate_cpu = 0, rate_dma = 0;

	if (mounted) {
		/* Sections 1-3 need the mount; cleanup still runs so the card
		 * is left clean even if write/read fails. */
		int wok = section1_write_bench(&rate_write);

		if (wok) {
			bench_read("2: read CPU-mode (SDMULTI=0, CMD17/blk)",
				   0, &rate_cpu);
			bench_read("3: read DMA-mode (SDMULTI=1, CMD18+DMA)",
				   1, &rate_dma);
		} else {
			printf("M85: [2-3] skipped (write benchmark failed)\n");
		}
		section4_cleanup();
	} else {
		printf("M85: [1-4] skipped (mount failed; nothing was created,"
		       " nothing to clean)\n");
	}

	printf("M85: ==== Phase 0.3 throughput summary "
	       "(bus %d-bit, M85 %lu Hz) ====\n",
	       sdio_bus_width_bits, (unsigned long)M85_CLOCK_HZ);
	printf("M85:   write WRMULTI+DMA : %lu.%03lu MB/s\n",
	       (unsigned long)(rate_write / 1000u),
	       (unsigned long)(rate_write % 1000u));
	printf("M85:   read  CPU CMD17   : %lu.%03lu MB/s\n",
	       (unsigned long)(rate_cpu / 1000u),
	       (unsigned long)(rate_cpu % 1000u));
	printf("M85:   read  DMA CMD18   : %lu.%03lu MB/s\n",
	       (unsigned long)(rate_dma / 1000u),
	       (unsigned long)(rate_dma % 1000u));

	int overall = (sdio_perf_failures == 0);

	printf("TEST_ID=FW-LLM-001 CORE=M85 PHASE=0.3 %s (%d failed "
	       "section(s))\n", overall ? "PASS" : "FAIL",
	       sdio_perf_failures);
	printf("M85: %s\n", overall ? "*** TEST PASS ***"
				     : "*** TEST FAIL ***");
	UartEndSimulation();
	return 0;	/* not reached */
}