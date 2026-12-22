/*
 * milliSoC SDIO / FAT32 test (Cortex-M85 side)
 *
 * Mounts the FAT volume on the SD card attached to the SDIO controller at
 * SDIO_BASE (0x44002000) using the ported SoC Labs SDIO driver
 * (libs/Drivers/Source/sdiodrv.c) plus FatFs (libs/fatfs), enumerates the
 * root directory, and reads the first regular file it finds.
 *
 * Only the M85 can reach the SDIO controller, so the R5 side
 * (sdio_tests_R.c) is an idle stub.
 *
 * Buffer placement: the SDIO controller's internal DMA (when present in the
 * bitstream) is an external bus master that transfers multi-sector data
 * directly over the system bus.  The file data buffer handed to f_read()
 * must therefore live in system memory the controller can reach - the shared
 * SRAM at SRAM_BASE - and be 32-byte aligned (the M85 D-cache line size;
 * sdiodrv.c invalidates whole cache lines covering a multi-sector read
 * buffer).  The FatFs work-area objects (FATFS/FIL) are only ever accessed
 * through CPU stores (FatFs fills sector caches with count==1 reads, the
 * driver's PIO path), so they live in DTCM with the rest of the app's .bss.
 *
 * Single-sector reads use the driver's PIO FIFO path (CPU stores, coherent);
 * multi-sector reads use the controller DMA and need the alignment above.
 */

#include "millisoc_platform_m.h"
#include <stdio.h>
#include <stdint.h>
#include <string.h>
#include "ff.h"
#include "diskio.h"
#include "sdiodrv.h"

/* Ported-driver bring-up aid (libs/Drivers/Source/sdiodrv.c): set to 0..31
 * before sdio_init() to force the PHY sample phase instead of the build-time
 * PYNQ_SDIO_TARGET_PHASE macro; -1 keeps the driver default. */
extern int sdio_phase_override;

#define SDIO_TEST_BUF_ADDR	SRAM_BASE
#define SDIO_TEST_BUF_SIZE	0x4000UL

static int sdio_test_failures;

/* FatFs work area for volume "0:" (see the buffer-placement note above). */
static FATFS sdio_fs;
static FIL sdio_fil;

/* Diagnostic fault trap: the SDK boot code defines HardFault_Handler as a
 * weak while(1) trap, so an M85 access to a block that is absent from the
 * programmed bitstream (or firewalled from the M85, like the QSPI controller)
 * raises a BusFault and hangs silently.  This strong override prints the fault
 * status over UART so we can tell a fault from a driver wait-loop hang. */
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

/* Names for the FRESULT codes this test can hit (ff.h has no f_strerror in
 * this configuration). */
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

/*
 * Read-failure forensics.  The driver's PIO path copies the received block
 * out of the controller FIFO into the buffer *before* checking error status,
 * so even a CRC-failed read leaves the received bytes in SRAM.  We prefill the
 * buffer with a position-dependent pattern, then classify what came back:
 *   pat=N    N bytes still match the pattern (corruption-free bytes)
 *   inv=N    N bytes equal ~pattern (DAT0 inversion would give inv=512)
 *   zero/ff  stuck-at counts
 *   diffref  bytes differing from the first captured buffer (determinism)
 */
#define FG_PATTERN(i)	((uint8_t)((i) ^ 0x5A))

static uint8_t fg_ref[512];
static int fg_have_ref = 0;

static void fg_fingerprint(unsigned long id0, unsigned long id1,
			   const uint8_t *buf)
{
	int npat = 0, ninv = 0, nzero = 0, nff = 0, ndiff = 0;

	for (int i = 0; i < 512; i++) {
		uint8_t pat = FG_PATTERN(i);

		if (buf[i] == pat)
			npat++;
		if (buf[i] == (uint8_t)~pat)
			ninv++;
		if (buf[i] == 0x00)
			nzero++;
		if (buf[i] == 0xFF)
			nff++;
		if (fg_have_ref && buf[i] != fg_ref[i])
			ndiff++;
	}
	printf("M85: [fg:%lu.%lu] pat=%d inv=%d zero=%d ff=%d diffref=%d "
	       "first16=", id0, id1, npat, ninv, nzero, nff, ndiff);
	for (int i = 0; i < 16; i++)
		printf("%02x", buf[i]);
	printf(" sig510=%02x%02x\n", buf[510], buf[511]);
	if (!fg_have_ref) {
		memcpy(fg_ref, buf, 512);
		fg_have_ref = 1;
	}
}

static void fg_fill_pattern(uint8_t *buf)
{
	for (int i = 0; i < 512; i++)
		buf[i] = FG_PATTERN(i);
}

static void fg_full_dump(const char *tag, const uint8_t *buf)
{
	printf("M85: [dump:%s] all 512 received bytes:\n", tag);
	for (int row = 0; row < 32; row++) {
		printf("M85:  %03x:", row * 16);
		for (int i = 0; i < 16; i++)
			printf(" %02x", buf[row * 16 + i]);
		printf("\n");
	}
}

/*
 * Bring-up diagnostic: PHY sample-phase sweep.
 *
 * The controller receives a complete, correctly framed 512-byte block from the
 * card but the CRC16 mismatches (dev_stat ecode=1 => CRC error, not the
 * ecode=0 watchdog timeout a dead DAT0 net would give).  If the DAT0 path is
 * timing-marginal, a different sample phase may land the sampling edge in the
 * eye.  For each candidate phase: full card re-init (sdio_init begins with
 * CMD0, returning the card to idle and clearing controller error state via the
 * driver's ERR-bit writes), then a few attempts to read LBA 0 through the
 * driver's PIO path.  The first phase that yields a good read is kept in
 * sdio_phase_override, so the subsequent FatFs mount runs at that phase.
 *
 * Each sdio_init() mallocs a fresh SDIODRV (the driver has no teardown API);
 * the sweep leaks a handful of ~64-byte structures, which is fine for
 * bring-up.
 */
static int phase_sweep(void)
{
	static const unsigned phases[] = { 0, 8, 16, 24 };
	const int nph = (int)(sizeof(phases) / sizeof(phases[0]));
	uint8_t *buf = (uint8_t *)(uintptr_t)SDIO_TEST_BUF_ADDR;
	volatile uint32_t *phy =
		(volatile uint32_t *)(uintptr_t)(SDIO_BASE + 0x10u);
	int best = -1;

	printf("M85: [sweep] PHY sample-phase sweep (DAT0 CRC errors at default "
	       "phase)\n");
	for (int p = 0; p < nph; p++) {
		sdio_phase_override = (int)phases[p];
		SDIODRV *dv = sdio_init((SDIO *)(uintptr_t)SDIO_BASE);
		if (dv == NULL) {
			printf("M85: [sweep] phase %2u: sdio_init FAILED\n",
			       phases[p]);
			continue;
		}
		uint32_t phyv = *phy;
		printf("M85: [sweep] phase %2u: init OK, PHY=0x%08lx "
		       "(phase field [20:16]=%lu)\n",
		       phases[p], (unsigned long)phyv,
		       (unsigned long)((phyv >> 16) & 0x1fu));

		int ok = 0;
		for (int attempt = 0; attempt < 3 && !ok; attempt++) {
			printf("M85: [sweep] phase %2u: read LBA0 attempt %d:\n",
			       phases[p], attempt);
			fg_fill_pattern(buf);
			int rc = sdio_read(dv, 0, 1, (char *)buf);
			printf("M85: [sweep] phase %2u: attempt %d -> %s\n",
			       phases[p], attempt,
			       (rc == 0) ? "OK" : "FAIL");
			fg_fingerprint(phases[p], (unsigned)attempt, buf);
			if (attempt == 0) {
				char tag[24];
				for (int i = 0; i < 24; i++) tag[i] = 0;
				tag[0] = 'p';
				tag[1] = (char)('0' + phases[p]);
				tag[2] = 'a';
				tag[3] = (char)('0' + attempt);
				fg_full_dump(tag, buf);
			}
			if (rc == 0)
				ok = 1;
		}
		if (ok) {
			printf("M85: [sweep] phase %2u: first16=", phases[p]);
			for (int i = 0; i < 16; i++)
				printf("%02x", buf[i]);
			printf(" sig@510=%02x%02x\n", buf[510], buf[511]);
			if (best < 0)
				best = (int)phases[p];
		}
	}

	sdio_phase_override = best;	/* -1 => driver build-time default */
	printf("M85: [sweep] result: %s\n",
	       (best >= 0) ? "a phase fixed the CRC errors (mount will use it)"
			   : "no phase fixed the CRC errors; mount runs at the "
			     "build-time default");
	return best;
}

/*
 * LBA variation at the driver's default phase: does the corruption depend on
 * sector content?  Read a few different LBAs; if every read fails with the
 * same fingerprint (e.g. inv=512), the fault is systematic rather than
 * content- or timing-dependent.
 */
static void lba_variants(void)
{
	static const uint32_t lbas[] = { 0, 1, 2, 0x1000 };
	uint8_t *buf = (uint8_t *)(uintptr_t)SDIO_TEST_BUF_ADDR;

	printf("M85: [lba] corruption vs. sector content (default phase)\n");
	SDIODRV *dv = sdio_init((SDIO *)(uintptr_t)SDIO_BASE);
	if (dv == NULL) {
		printf("M85: [lba] sdio_init FAILED\n");
		return;
	}
	for (unsigned k = 0; k < sizeof(lbas) / sizeof(lbas[0]); k++) {
		fg_fill_pattern(buf);
		int rc = sdio_read(dv, lbas[k], 1, (char *)buf);
		printf("M85: [lba] LBA 0x%08lx -> %s\n",
		       (unsigned long)lbas[k], (rc == 0) ? "OK" : "FAIL");
		fg_fingerprint(0x10000u + lbas[k], 0, buf);
	}
}

/*
 * Speed-code sweep.  The SDIOCK_* "frequency names" are divider codes
 * calibrated for a 100 MHz i_clk: for codes >= 3 the actual SD clock is
 * i_clk/(4*(code-2)), and codes 0x00-0x03 all collapse to the degenerate
 * i_clk/4 branch.  On this 30 MHz system clock the codes below give actual
 * SD clocks of 7.5 / 3.75 / 1.5 / 0.3 MHz.  Write each code to the hardware
 * PHY speed field between reads and fingerprint the result: if the CRC failure
 * is identical at every actual frequency, the fault is frequency-independent
 * (systematic corruption), not a timing/margin issue.
 */
static void speed_variants(void)
{
	static const unsigned codes[] = { 0x02, 0x04, 0x07, 0x1b };
	uint8_t *buf = (uint8_t *)(uintptr_t)SDIO_TEST_BUF_ADDR;

	printf("M85: [spd] SD clock code sweep (actual SD clocks 7.5/3.75/1.5/"
	       "0.3 MHz on a 30 MHz sysclk)\n");
	SDIODRV *dv = sdio_init((SDIO *)(uintptr_t)SDIO_BASE);
	if (dv == NULL) {
		printf("M85: [spd] sdio_init FAILED\n");
		return;
	}
	for (unsigned k = 0; k < sizeof(codes) / sizeof(codes[0]); k++) {
		dv->d_dev->sd_phy = (dv->d_dev->sd_phy & ~0xffu) | codes[k];
		fg_fill_pattern(buf);
		int rc = sdio_read(dv, 0, 1, (char *)buf);
		printf("M85: [spd] code 0x%02x -> %s\n",
		       codes[k], (rc == 0) ? "OK" : "FAIL");
		fg_fingerprint(0x20000u + codes[k], 0, buf);
	}
}

int main(void)
{
	UartStdOutInit();

	printf("M85: MilliSoC SDIO FAT32 test\n");
	printf("M85: SDIO controller at 0x%08lx, read buffer at 0x%08lx\n",
	       (unsigned long)SDIO_BASE, (unsigned long)SDIO_TEST_BUF_ADDR);

	/* Bring-up diagnostic: sweep the sample phase before mounting. */
	phase_sweep();

	/* Bring-up diagnostic: does the corruption depend on sector content? */
	lba_variants();

	/* Bring-up diagnostic: does the corruption depend on SD clock frequency? */
	speed_variants();

	/* Check 1: mount the FAT volume on the card.  f_mount(NULL, ...) would
	 * be the *unmount* call; mounting needs the work-area object. */
	FRESULT fr = f_mount(&sdio_fs, "0:", 1);
	if (fr == FR_OK) {
		printf("M85: mount volume \"0:\" ... PASS\n");
	} else {
		printf("M85: mount volume \"0:\" ... FAIL (%s)\n",
		       sdio_fr_name(fr));
		sdio_test_failures++;
	}

	if (sdio_test_failures == 0) {
		/* Check 2: card geometry (informational + sanity). */
		DWORD sector_count = 0;
		DRESULT dr = disk_ioctl(0, GET_SECTOR_COUNT, &sector_count);
		if (dr == RES_OK && sector_count > 0) {
			printf("M85: card geometry: %lu sectors x 512 B "
			       "(%lu MiB)\n",
			       (unsigned long)sector_count,
			       (unsigned long)sector_count / 2048UL);
		} else {
			printf("M85: card geometry ... FAIL (disk_ioctl=%d)\n",
			       (int)dr);
			sdio_test_failures++;
		}

		/* Check 3: enumerate the root directory and remember the
		 * first regular file. */
		char target[FF_SFN_BUF + 1];
		int n_files = 0, n_dirs = 0;
		target[0] = '\0';

		DIR dir;
		FILINFO fno;
		fr = f_opendir(&dir, "0:/");
		if (fr == FR_OK) {
			for (;;) {
				fr = f_readdir(&dir, &fno);
				if (fr != FR_OK || fno.fname[0] == '\0')
					break;
				if (fno.fattrib & AM_DIR) {
					printf("M85:   dir  %s\n", fno.fname);
					n_dirs++;
				} else {
					printf("M85:   file %s size=%lu "
					       "attrib=0x%02x\n",
					       fno.fname,
					       (unsigned long)fno.fsize,
					       (unsigned)fno.fattrib);
					n_files++;
					if (target[0] == '\0')
						strcpy(target, fno.fname);
				}
			}
			f_closedir(&dir);
			printf("M85: root directory: %d file(s), %d dir(s) "
			       "... %s\n",
			       n_files, n_dirs,
			       (n_files > 0) ? "PASS" : "FAIL");
			if (n_files == 0)
				sdio_test_failures++;
		} else {
			printf("M85: open root directory ... FAIL (%s)\n",
			       sdio_fr_name(fr));
			sdio_test_failures++;
		}

		/* Check 4: open and read the target file. */
		if (target[0] != '\0') {
			FIL *fp = &sdio_fil;
			uint8_t *buf = (uint8_t *)(uintptr_t)SDIO_TEST_BUF_ADDR;
			FSIZE_t size;
			FSIZE_t total = 0;
			uint32_t checksum = 0;
			int read_ok = 1;

			fr = f_open(fp, target, FA_READ);
			if (fr != FR_OK) {
				printf("M85: open \"%s\" ... FAIL (%s)\n",
				       target, sdio_fr_name(fr));
				sdio_test_failures++;
			} else {
				size = f_size(fp);
				printf("M85: open \"%s\" ... PASS (%lu bytes)\n",
				       target, (unsigned long)size);

				/* Check 5: read the whole file.  Files larger
				 * than one sector exercise the multi-sector
				 * (controller DMA) read path. */
				for (FSIZE_t ofs = 0; ofs < size; ) {
					FSIZE_t chunk = size - ofs;
					UINT br = 0;

					if (chunk > SDIO_TEST_BUF_SIZE)
						chunk = SDIO_TEST_BUF_SIZE;
					fr = f_read(fp, buf, (UINT)chunk, &br);
					if (fr != FR_OK || br != chunk) {
						printf("M85: read \"%s\" ... "
						       "FAIL at offset %lu "
						       "(%s, %u/%u bytes)\n",
						       target,
						       (unsigned long)ofs,
						       sdio_fr_name(fr),
						       (unsigned)br,
						       (unsigned)chunk);
						read_ok = 0;
						break;
					}
					for (UINT i = 0; i < br; i++)
						checksum += buf[i];
					total += br;
					ofs += br;
				}
				if (read_ok && total == size) {
					printf("M85: read \"%s\" ... PASS "
					       "(%lu bytes, checksum 0x%08lx)\n",
					       target, (unsigned long)total,
					       (unsigned long)checksum);
					printf("M85: file contents:\n");
					for (FSIZE_t i = 0; i < total; i++)
						putchar((int)buf[i]);
					printf("\nM85: end of file contents\n");
				} else if (!read_ok) {
					sdio_test_failures++;
				}
				f_close(fp);
			}
		}
	}

	printf("M85: SDIO test %s\n",
	       sdio_test_failures ? "FAILED" : "PASSED");
	UartEndSimulation();
	return 0;	/* not reached */
}