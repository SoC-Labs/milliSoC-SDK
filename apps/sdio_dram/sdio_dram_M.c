/*
 * milliSoC FW-LLM-001 Phase 0.2: SDIO controller DMA -> DRAM path validation
 * (Cortex-M85 side)
 *
 * Self-contained test: it needs nothing pre-staged on the SD card.  It mounts
 * the FAT volume, creates its own test file (SDIODRAM.TST) filled with a
 * position-dependent pattern sourced from a DRAM buffer, reads it back into
 * DRAM, verifies every byte, then deletes the file and verifies the deletion.
 *
 * What is being validated (plan: plans/fw_llm_001_slm_demonstrator.md,
 * Phase 0.2):
 *
 *   [0] Raw controller-DMA probe: multi-sector sdio_read() of LBA 0..15
 *       straight into a DRAM buffer (0x90000000), compared byte-for-byte
 *       against the same LBAs read into shared SRAM (the SRAM DMA path is
 *       already proven good by sdio_tests on the LGFIFO=9 bitstream).  Any
 *       DRAM-vs-SRAM mismatch localises a fault to the DMA->DRAM leg.
 *       Read-only: no raw sector writes (would corrupt the filesystem).
 *   [1] FAT32 partition check: f_mount() + FATFS.fs_type == FS_FAT32, plus
 *       card geometry via disk_ioctl.
 *   [2] File creation: f_write() of 16 sectors (8 KiB) from a DRAM source
 *       buffer -> exercises the SDIO controller DMA write path DRAM->card.
 *   [3] Read-back verification: f_read() of the whole file into a DRAM
 *       buffer, checked against the position-dependent pattern; a control
 *       read into SRAM gives DRAM-vs-SRAM attribution at the file level.
 *   [4] Cleanup: f_unlink() + verify the file is gone (f_open/f_stat and a
 *       root-directory scan).  The card is left exactly as it was found.
 *
 * Buffer placement: the SDIO controller's internal DMA is an external bus
 * master; multi-sector transfers go directly over the system bus with the
 * caller's buffer address (sdiodrv.c: the DMA path is taken whenever the
 * sd_dma_length register latches, which it does on this bitstream).  The
 * file-data buffers therefore live in DRAM (0x9000_0000) / shared SRAM
 * (0x3000_0000), 32-byte aligned.  The FatFs work-area objects (FATFS/FIL)
 * are only touched by CPU stores, so they stay in DTCM .bss.  The driver's
 * cache clean/invalidate shims are no-ops in the current configuration
 * (M85 D-cache disabled, __DCACHE_PRESENT == 0).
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

/* Test file: 8.3 name (ffconf.h has FF_USE_LFN=0), 16 sectors = 8 KiB.
 * Large enough that FatFs issues multi-sector (controller-DMA) reads and
 * writes, small enough to stay well inside any cluster size. */
#define TST_NAME	"0:/SDIODRAM.TST"
#define TST_SECTORS	16u
#define TST_SIZE	(TST_SECTORS * 512u)

/* Position-dependent file pattern: catches misalignment, repeats/wraps
 * (e.g. the old LGFIFO=7 x4 FIFO wrap), inversions and stuck-at bytes. */
#define TST_PATTERN(i)	((uint8_t)((i) ^ ((i) >> 8) ^ 0xA5))

/*
 * Bring-up diagnostic knob: where does the f_write() source buffer live?
 *
 * Section [0] proved the SDIO controller's internal DMA can *write into* DRAM
 * (card -> FIFO -> DMA -> DRAM reads land correctly).  The card-write path is
 * the mirror image: the DMA master must *read from* the source buffer and push
 * it to the card.  If the DMA master's read side cannot reach DRAM (0x9000_0000)
 * even though its write side can, a DRAM-resident source hangs the DMA (DMA busy
 * bit stuck, card waits for data forever).  Set SDIO_DRAM_SRC_IN_SRAM=1 to move
 * the write source into shared SRAM (0x3000_0000) and see whether the write then
 * completes - that isolates "DMA master cannot read DRAM" from "write path broken
 * in general".
 */
#ifndef SDIO_DRAM_SRC_IN_SRAM
#define SDIO_DRAM_SRC_IN_SRAM	0
#endif

static int sdio_dram_failures;

/* Buffers: two 8 KiB DRAM regions (write source / read-back) and one 8 KiB
 * shared-SRAM control buffer.  All 32-byte aligned by construction.
 *
 * WRITE_SRC_ADDR is the f_write() source (the buffer the SDIO DMA master must
 * *read from*); it is the knob under test (see SDIO_DRAM_SRC_IN_SRAM above).
 * DRAM_RD_ADDR is the f_read() destination (the buffer the DMA master *writes
 * into*), always in DRAM.  SRAM_CTL_ADDR is the SRAM control/attribution buffer.
 * The write source and the SRAM control buffer are kept in disjoint regions so
 * they never alias, in either source-location configuration. */
#define DRAM_RD_ADDR	(DRAM_BASE + 0x2000UL)
#define SRAM_CTL_ADDR	(SRAM_BASE + 0x4000UL)
#if SDIO_DRAM_SRC_IN_SRAM
#define WRITE_SRC_ADDR	SRAM_BASE
#define WRITE_SRC_NAME	"SRAM"
#else
#define WRITE_SRC_ADDR	DRAM_BASE
#define WRITE_SRC_NAME	"DRAM"
#endif

static FATFS sdio_fs;
static FIL sdio_fil;

/* Diagnostic fault trap (as in sdio_tests): an M85 access to a window the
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
	sdio_dram_failures++;
}

static void pass_section(const char *what)
{
	printf("M85: [section %s] ... PASS\n", what);
}

static uint32_t sum_bytes(const uint8_t *buf, size_t len)
{
	uint32_t sum = 0;

	for (size_t i = 0; i < len; i++)
		sum += buf[i];
	return sum;
}

static void fill_pattern(uint8_t *buf, size_t len)
{
	for (size_t i = 0; i < len; i++)
		buf[i] = TST_PATTERN(i);
}

/*
 * [0] Raw controller-DMA probe: read LBA 0..TST_SECTORS-1 into DRAM and into
 * SRAM and compare.  Read-only (the LBAs may hold the MBR/boot sector).
 */
static int section0_raw_dma_probe(void)
{
	uint8_t *dram_rd = (uint8_t *)(uintptr_t)DRAM_RD_ADDR;
	uint8_t *sram_ctl = (uint8_t *)(uintptr_t)SRAM_CTL_ADDR;
	const char *what = "0: raw SDIO-DMA read into DRAM";
	int ok = 1;

	printf("M85: [0] raw controller-DMA probe: %u sectors from LBA 0, "
	       "DRAM 0x%08lx vs SRAM 0x%08lx\n",
	       TST_SECTORS, (unsigned long)DRAM_RD_ADDR,
	       (unsigned long)SRAM_CTL_ADDR);

	SDIODRV *dv = sdio_init((SDIO *)(uintptr_t)SDIO_BASE);
	if (dv == NULL) {
		fail_section(what);
		return 0;
	}

	memset(dram_rd, 0x00, TST_SIZE);
	memset(sram_ctl, 0x00, TST_SIZE);

	int rc_d = sdio_read(dv, 0, TST_SECTORS, (char *)dram_rd);
	int rc_s = sdio_read(dv, 0, TST_SECTORS, (char *)sram_ctl);
	printf("M85: [0] sdio_read LBA 0 x%u -> DRAM %s, SRAM %s\n",
	       TST_SECTORS, (rc_d == 0) ? "OK" : "ERR",
	       (rc_s == 0) ? "OK" : "ERR");
	if (rc_d != 0 || rc_s != 0)
		ok = 0;

	size_t ndiff = 0;
	size_t first = 0;

	for (size_t i = 0; i < TST_SIZE; i++) {
		if (dram_rd[i] != sram_ctl[i]) {
			if (ndiff == 0)
				first = i;
			ndiff++;
		}
	}
	printf("M85: [0] DRAM vs SRAM: %s (%u bytes compared, %lu differ)\n",
	       (ndiff == 0) ? "identical" : "MISMATCH",
	       (unsigned)TST_SIZE, (unsigned long)ndiff);
	if (ndiff != 0)
		printf("M85: [0] first difference at file offset %zu: "
		       "DRAM=%02x SRAM=%02x\n",
		       first, dram_rd[first], sram_ctl[first]);
	printf("M85: [0] DRAM first16:");
	for (int i = 0; i < 16; i++)
		printf("%02x", dram_rd[i]);
	printf("  sum=0x%08lx | SRAM first16:", (unsigned long)sum_bytes(dram_rd, TST_SIZE));
	for (int i = 0; i < 16; i++)
		printf("%02x", sram_ctl[i]);
	printf("  sum=0x%08lx\n", (unsigned long)sum_bytes(sram_ctl, TST_SIZE));

	if (ok && ndiff == 0) {
		pass_section(what);
		return 1;
	}
	fail_section(what);
	return 0;
}

/*
 * [1] Mount the FAT volume and confirm it is FAT32.
 */
static int section1_mount_fat32(void)
{
	const char *what = "1: FAT32 mount";
	FRESULT fr = f_mount(&sdio_fs, "0:", 1);

	if (fr != FR_OK) {
		printf("M85: [1] mount volume \"0:\" ... FAIL (%s)\n",
		       sdio_fr_name(fr));
		sdio_dram_failures++;
		return 0;
	}
	printf("M85: [1] mount volume \"0:\" ... OK\n");

	int ok = 1;

	if (sdio_fs.fs_type == FS_FAT32) {
		printf("M85: [1] volume filesystem ... FAT32 "
		       "(%u FATs, cluster size %u sector(s))\n",
		       (unsigned)sdio_fs.n_fats,
		       (unsigned)sdio_fs.csize);
	} else {
		printf("M85: [1] volume filesystem ... UNEXPECTED "
		       "(fs_type=%u)\n", (unsigned)sdio_fs.fs_type);
		ok = 0;
	}

	DWORD sector_count = 0;

	DRESULT dr = disk_ioctl(0, GET_SECTOR_COUNT, &sector_count);

	if (dr == RES_OK && sector_count > 0) {
		printf("M85: [1] card geometry: %lu sectors x 512 B "
		       "(~%lu KiB)\n",
		       (unsigned long)sector_count,
		       (unsigned long)sector_count / 2UL);
	} else {
		printf("M85: [1] card geometry ... disk_ioctl failed (%d)\n",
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
 * [2] Create the test file by writing TST_SIZE bytes of pattern data from a
 * DRAM source buffer (SDIO controller DMA write path: DRAM -> card).
 */
static int section2_create_file(void)
{
	const char *what = "2: create test file from DRAM source";
	uint8_t *dram_src = (uint8_t *)(uintptr_t)WRITE_SRC_ADDR;

	fill_pattern(dram_src, TST_SIZE);
	printf("M85: [2] source pattern sum=0x%08lx, first16:",
	       (unsigned long)sum_bytes(dram_src, TST_SIZE));
	for (int i = 0; i < 16; i++)
		printf("%02x", dram_src[i]);
	printf("\n");

	FRESULT fr = f_open(&sdio_fil, TST_NAME, FA_CREATE_ALWAYS | FA_WRITE);

	if (fr != FR_OK) {
		printf("M85: [2] f_open(create) ... FAIL (%s)\n",
		       sdio_fr_name(fr));
		sdio_dram_failures++;
		return 0;
	}

	UINT bw = 0;

	fr = f_write(&sdio_fil, dram_src, (UINT)TST_SIZE, &bw);

	if (fr != FR_OK || bw != TST_SIZE) {
		printf("M85: [2] f_write %u bytes ... FAIL (%s, %u/%u)\n",
		       (unsigned)TST_SIZE, sdio_fr_name(fr),
		       (unsigned)bw, (unsigned)TST_SIZE);
		f_close(&sdio_fil);
		sdio_dram_failures++;
		return 0;
	}
	f_close(&sdio_fil);
	pass_section(what);
	return 1;
}

/*
 * [3] Read the file back into DRAM and verify every byte against the pattern;
 * control read into SRAM for DRAM-vs-SRAM attribution.
 */
static int section3_readback_verify(void)
{
	const char *what = "3: read-back verify (DRAM)";
	uint8_t *dram_rd = (uint8_t *)(uintptr_t)DRAM_RD_ADDR;
	uint8_t *sram_ctl = (uint8_t *)(uintptr_t)SRAM_CTL_ADDR;
	int ok = 1;

	FRESULT fr = f_open(&sdio_fil, TST_NAME, FA_READ);

	if (fr != FR_OK) {
		printf("M85: [3] f_open(read) ... FAIL (%s)\n",
		       sdio_fr_name(fr));
		sdio_dram_failures++;
		return 0;
	}

	FSIZE_t size = f_size(&sdio_fil);

	printf("M85: [3] file size: %lu bytes (expected %u)\n",
	       (unsigned long)size, (unsigned)TST_SIZE);
	if (size != TST_SIZE)
		ok = 0;

	/* Pre-fill with a sentinel so a no-op read cannot pass by leaving
	 * stale data behind. */
	memset(dram_rd, 0x33, TST_SIZE);
	memset(sram_ctl, 0x00, TST_SIZE);

	/* One whole-file read: FatFs hands the user buffer straight to
	 * disk_read() for the contiguous multi-sector part (ff.c f_read). */
	UINT br = 0;

	fr = f_read(&sdio_fil, dram_rd, (UINT)TST_SIZE, &br);

	if (fr != FR_OK || br != TST_SIZE) {
		printf("M85: [3] f_read ... FAIL (%s, %u/%u bytes)\n",
		       sdio_fr_name(fr), (unsigned)br, (unsigned)TST_SIZE);
		f_close(&sdio_fil);
		sdio_dram_failures++;
		return 0;
	}
	f_close(&sdio_fil);

	size_t nbad = 0;
	size_t first = 0;

	for (size_t i = 0; i < TST_SIZE; i++) {
		if (dram_rd[i] != TST_PATTERN(i)) {
			if (nbad == 0)
				first = i;
			nbad++;
		}
	}
	printf("M85: [3] DRAM read-back vs pattern: %lu/%u bytes differ\n",
	       (unsigned long)nbad, (unsigned)TST_SIZE);
	if (nbad != 0)
		printf("M85: [3] first mismatch at offset %zu: got %02x, "
		       "want %02x\n",
		       first, dram_rd[first], TST_PATTERN(first));
	printf("M85: [3] DRAM first16:");
	for (int i = 0; i < 16; i++)
		printf("%02x", dram_rd[i]);
	printf("  sum=0x%08lx\n", (unsigned long)sum_bytes(dram_rd, TST_SIZE));
	if (nbad != 0)
		ok = 0;

	/* Control read: same file into SRAM, then compare DRAM vs SRAM. */
	fr = f_open(&sdio_fil, TST_NAME, FA_READ);

	if (fr != FR_OK) {
		printf("M85: [3] control read open ... FAIL (%s)\n",
		       sdio_fr_name(fr));
		ok = 0;
	} else {
		br = 0;
		fr = f_read(&sdio_fil, sram_ctl, (UINT)TST_SIZE, &br);

		if (fr != FR_OK || br != TST_SIZE) {
			printf("M85: [3] control f_read ... FAIL (%s, "
			       "%u/%u)\n",
			       sdio_fr_name(fr), (unsigned)br,
			       (unsigned)TST_SIZE);
			ok = 0;
		}
		f_close(&sdio_fil);
	}

	if (ok) {
		size_t ndiff = 0;

		for (size_t i = 0; i < TST_SIZE; i++)
			if (dram_rd[i] != sram_ctl[i])
				ndiff++;
		printf("M85: [3] DRAM vs SRAM control read: %s\n",
		       (ndiff == 0) ? "identical" : "MISMATCH");
		if (ndiff != 0)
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
			if (strcmp(fno.fname, "SDIODRAM.TST") == 0)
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

	printf("TEST_ID=FW-LLM-001 CORE=M85 PHASE=0.2 START\n");
	printf("M85: MilliSoC SDIO-DMA -> DRAM path test (FW-LLM-001 Phase 0.2)\n");
	printf("M85: SDIO controller 0x%08lx, write-src 0x%08lx (%s), "
	       "read-back 0x%08lx, sram-ctl 0x%08lx\n",
	       (unsigned long)SDIO_BASE, (unsigned long)WRITE_SRC_ADDR,
	       WRITE_SRC_NAME, (unsigned long)DRAM_RD_ADDR,
	       (unsigned long)SRAM_CTL_ADDR);

	int sec0 = section0_raw_dma_probe();
	(void)sec0;

	int mounted = section1_mount_fat32();

	if (mounted) {
		/* Sections 2-4 need the mount; cleanup still runs so the card
		 * is left clean even if write/read-back fails. */
		section2_create_file();
		section3_readback_verify();
		section4_cleanup();
	} else {
		printf("M85: [2-4] skipped (mount failed; nothing was created,"
		       " nothing to clean)\n");
	}

	int overall = (sdio_dram_failures == 0);

	printf("TEST_ID=FW-LLM-001 CORE=M85 PHASE=0.2 %s (%d failed "
	       "section(s))\n", overall ? "PASS" : "FAIL", sdio_dram_failures);
	printf("M85: %s\n", overall ? "*** TEST PASS ***"
				     : "*** TEST FAIL ***");
	UartEndSimulation();
	return 0;	/* not reached */
}