/*
 * milliSoC FatFs disk I/O glue.
 *
 * Routes the FatFs disk_* hooks (libs/fatfs/diskio.h) to the SD card attached
 * to the SDIO controller at SDIO_BASE via the ported SoC Labs SDIO driver
 * (libs/Drivers/Source/sdiodrv.c).
 *
 * The milliSoC has exactly one SD card slot and only the M85 can reach the
 * SDIO controller, so unlike the upstream multi-board DRIVES[]/vtable scheme
 * there is no indirection here: the hooks call sdio_* directly for pdrv 0.
 *
 * Cache/DMA note: multi-sector reads and writes go through the SDIO controller's
 * internal DMA, whose AXI master transfers over the system bus (a second,
 * unrelated DMA-350 sits at DMA_BASE and is not used here).  Buffers handed to
 * disk_read()/disk_write() with count > 1 must therefore live in system memory
 * the controller can reach - the shared SRAM at SRAM_BASE - and be 32-byte
 * aligned (the M85 D-cache line size).  sdiodrv.c cleans the source range
 * before a DMA write and invalidates the destination range after a DMA read;
 * both are no-ops in the current SDK configuration (D-cache disabled).
 */

#include <stddef.h>		/* NULL */
#include "ff.h"			/* FatFs: BYTE/UINT/LBA_t types and the FatFs API */
#include "diskio.h"		/* FatFs: disk_* hook prototypes (needs the types above) */
#include "sdiodrv.h"		/* SDIO controller driver */
#include "millisoc_platform_m.h"	/* SDIO_BASE, SRAM_BASE */

/* The single SD card drive handle, set by disk_initialize(). */
static SDIODRV *s_sdio_drv;

DSTATUS disk_status(BYTE pdrv)
{
	if (pdrv != 0 || s_sdio_drv == NULL)
		/* FatFs checks status with the STA_NOINIT bit (mount_volume and
		 * friends); returning STA_NODISK alone would make an uninitialised
		 * drive look ready and surface later as a bogus FR_DISK_ERR. */
		return (DSTATUS)(STA_NOINIT | STA_NODISK);
	/* The driver's ioctl reports a healthy, initialised card. */
	return (sdio_ioctl(s_sdio_drv, MMC_GET_SDSTAT, NULL) == RES_OK)
		? (DSTATUS)0 : (DSTATUS)(STA_NOINIT | STA_NODISK);
}

DSTATUS disk_initialize(BYTE pdrv)
{
	if (pdrv != 0)
		return (DSTATUS)(STA_NOINIT | STA_NODISK);
	if (s_sdio_drv != NULL)
		return (DSTATUS)0;	/* already initialised */
	s_sdio_drv = sdio_init((SDIO *)(uintptr_t)SDIO_BASE);
	return (s_sdio_drv != NULL) ? (DSTATUS)0
		: (DSTATUS)(STA_NOINIT | STA_NODISK);
}

DRESULT disk_ioctl(BYTE pdrv, BYTE cmd, void *buff)
{
	if (pdrv != 0 || s_sdio_drv == NULL)
		return RES_ERROR;
	return sdio_ioctl(s_sdio_drv, (char)cmd, (char *)buff);
}

DRESULT disk_read(BYTE pdrv, BYTE *buff, LBA_t sector, UINT count)
{
	if (pdrv != 0 || s_sdio_drv == NULL)
		return RES_ERROR;
	if (count == 0)
		return RES_PARERR;
	return (DRESULT)sdio_read(s_sdio_drv, (unsigned)sector, count,
				  (char *)buff);
}

DRESULT disk_write(BYTE pdrv, const BYTE *buff, LBA_t sector, UINT count)
{
	if (pdrv != 0 || s_sdio_drv == NULL)
		return RES_ERROR;
	if (count == 0)
		return RES_PARERR;
	return (DRESULT)sdio_write(s_sdio_drv, (unsigned)sector, count,
				   (const char *)buff);
}

/* FatFs calls this for timestamps on written objects (FF_FS_NORTC == 0).
 * The milliSoC has no RTC source wired up yet, so report a fixed date:
 * 2026-01-01 00:00:00. */
DWORD get_fattime(void)
{
	return ((DWORD)(2026 - 1980) << 25) | ((DWORD)1 << 21) |
		((DWORD)1 << 16);
}