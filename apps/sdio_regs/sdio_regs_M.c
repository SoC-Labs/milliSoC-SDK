/*
 * milliSoC SDIO register probe (Cortex-M85 side)
 *
 * Pure bus-level probe of the SDIO controller at SDIO_BASE (0x44002000):
 * reads every register, exercises every write path, and prints what the
 * hardware actually does.  No SD-protocol driver is involved -- the point is
 * to tell apart, before any driver logic is blamed:
 *
 *   - the block is absent from the bitstream, or firewalled from the M85
 *     (bus fault on the first access, or a silent bus hang),
 *   - the block is present but held in soft reset (card-detect / HW-reset
 *     path), which makes all writes vanish,
 *   - the block is present and live (writes latch, FIFO loopback works).
 *
 * Every raw access is preceded by a printf line: if the bus hangs (no error
 * response, core stalls), the last line printed identifies the dead access.
 * If the access instead raises a fault, the handlers below print the status
 * registers plus the access that was in flight.
 *
 * Register map (sdaxil.v; word offsets from SDIO_BASE):
 *   0x00 CMD    write: command index in [6:0] (+ control bits); read: status
 *   0x04 ARG    command argument; write latches when !cmd_busy, out of reset
 *   0x08 FIFOA  data FIFO A (bus write pushes, bus read pops)
 *   0x0C FIFOB  data FIFO B
 *   0x10 PHY    SD bus PHY control; writes discarded while soft reset held
 *   0x14 DMA_LO, 0x18 DMA_HI, 0x1C DMA_LEN
 *
 * CMD status word (read) layout, per w_cmd_word in sdaxil.v:
 *   [6:0] last cmd index   [9:8] response type   [10] tx request
 *   [11] mem_busy           [12] fifo busy        [13] dma_busy
 *   [14] cmd_busy           [15] any error        [17:16] cmd error code
 *   [18] card removed       [19] !card_present    [20] card busy
 *   [21] cmd err            [22] transfer err     [23] rx error code
 *   [24] dma error          [25] !hwreset_n       [26] expect-ack config
 *
 * The two busy-wait loops at the top of sdio_init() are:
 *   while (sd_cmd & SDIO_HWRESET)           -> CMD status bit 25
 *   while (SPEED_SLOW != (sd_phy & 0xff))  -> PHY bits [7:0] == 0x41
 * Section [8] reports both conditions directly.
 */

#include "millisoc_platform_m.h"
#include <stdio.h>
#include <stdint.h>

#define SDIO_REG_CMD	0
#define SDIO_REG_ARG	1
#define SDIO_REG_FIFOA	2
#define SDIO_REG_FIFOB	3
#define SDIO_REG_PHY	4
#define SDIO_REG_DMA_LO	5
#define SDIO_REG_DMA_HI	6
#define SDIO_REG_DMA_LN	7

/* Driver constants mirrored from libs/Drivers/Source/sdiodrv.c */
#define SDIO_RESET_MAGIC	0x52000000u	/* SDIO_RESET: asserts soft reset */
#define SDIO_NULLCMD_REM	0x00040080u	/* SDIO_NULLCMD | SDIO_REMOVED */
#define SDIOCK_SPEED_MASK	0x000000ffu
#define SDIOCK_400KHZ		0x41u		/* SPEED_SLOW */
#define PHY_RTL_WRITABLE_MASK	0x0018b100u	/* sdaxil.v faxil_register MASK */

/* Name of the raw access currently in flight (fault handlers print it). */
static const char *probe_point = "(startup)";

static int checks_run, checks_failed;

static void check(const char *name, int ok)
{
	checks_run++;
	if (!ok)
		checks_failed++;
	printf("M85: CHECK %-28s : %s\n", name, ok ? "PASS" : "FAIL");
}

static void fault_dump(const char *who)
{
	printf("\nM85: %s during \"%s\"\n", who, probe_point);
	printf("M85:   CFSR=0x%08lx HFSR=0x%08lx BFAR=0x%08lx MMAR=0x%08lx\n",
	       (unsigned long)SCB->CFSR, (unsigned long)SCB->HFSR,
	       (unsigned long)SCB->BFAR, (unsigned long)SCB->MMFAR);
	printf("M85:   (CFSR bit 15 BFARVALID set => BFAR is the faulting address;"
	       " IMPREF set => access to an unsupported region)\n");
	printf("M85: RESULT: FAIL (fault on SDIO access)\n");
	UartEndSimulation();
	for (;;)
		__asm volatile("WFI");
}

/* The SDK boot code defines these as weak while(1) traps; override so a bus
 * error on the SDIO window is reported over UART instead of hanging. */
__attribute__((used)) void HardFault_Handler(void)  { fault_dump("HARD FAULT"); }
__attribute__((used)) void BusFault_Handler(void)   { fault_dump("BUS FAULT"); }
__attribute__((used)) void MemManage_Handler(void)  { fault_dump("MEM MANAGE FAULT"); }

static void cmd_status_decode(uint32_t w)
{
	printf("M85:   CMD status: cmd=%lu resp=%lu txreq=%lu mem=%lu fifo=%lu "
	       "dmabusy=%lu cmdbusy=%lu err=%lu\n",
	       (unsigned long)(w & 0x7fu), (unsigned long)((w >> 8) & 3u),
	       (unsigned long)((w >> 10) & 1u), (unsigned long)((w >> 11) & 1u),
	       (unsigned long)((w >> 12) & 1u), (unsigned long)((w >> 13) & 1u),
	       (unsigned long)((w >> 14) & 1u), (unsigned long)((w >> 15) & 1u));
	printf("M85:                   ccode=%lu removed=%lu card_present=%lu "
	       "cardbusy=%lu cmderr=%lu xfererr=%lu rxecode=%lu dmaerr=%lu "
	       "hwreset=%lu ackcfg=%lu\n",
	       (unsigned long)((w >> 16) & 3u), (unsigned long)((w >> 18) & 1u),
	       (unsigned long)(!((w >> 19) & 1u)), (unsigned long)((w >> 20) & 1u),
	       (unsigned long)((w >> 21) & 1u), (unsigned long)((w >> 22) & 1u),
	       (unsigned long)((w >> 23) & 1u), (unsigned long)((w >> 24) & 1u),
	       (unsigned long)(!((w >> 25) & 1u)), (unsigned long)((w >> 26) & 1u));
}

int main(void)
{
	UartStdOutInit();

	volatile uint32_t *base = (volatile uint32_t *)(uintptr_t)SDIO_BASE;
	uint32_t v[8];

	printf("M85: MilliSoC SDIO register probe\n");
	printf("M85: SDIO controller at 0x%08lx (8 x 32-bit registers)\n",
	       (unsigned long)SDIO_BASE);

	/* [0] Control reads: other 0x44xxxxx blocks the M85 is known to reach
	 * (DMA-350 at 0x44000000 per dma_tests, VIC at 0x44020000, SYSCTRL at
	 * 0x44030000 per the memory map).  If these respond but the SDIO access
	 * below stalls, the M85's 0x44 bus path is fine and the problem is
	 * specific to the SDIO slot: address decode, clock, or reset.  Read-only
	 * accesses; each is printed BEFORE the access so a stall localizes. */
	printf("M85: [0] control reads (known-good 0x44xxxxx blocks)\n");
	{
		static const struct {
			const char *name;
			uint32_t addr;
		} controls = {
			{ "DMA-350 PIDR0 @ 0x440000e0", 0x440000e0u },
		};
		static char point[64];
		snprintf(point, sizeof(point), "RD %s", controls.name);
		probe_point = point;
		uint32_t val = *(volatile uint32_t *)(uintptr_t)controls.addr;
		printf("M85:   %s = 0x%08lx\n", controls.name,
				(unsigned long)val);
		
	}

	/* [1] Read scan of the whole register file, in power-on state (the
	 * controller comes out of configuration held in soft reset).
	 * WARNING: if the SDIO slot is not decoding / not clocked in the current
	 * bitstream, the first access below stalls the M85 on the bus forever --
	 * no fault is raised, debug access dies with it, and recovery is a board
	 * power-cycle.  Every flashed copy of this image will hang at boot until
	 * the flash is cleared or replaced. */
	printf("M85: [1] read scan (power-on state)\n");
	static const char *names[8] = {
		"CMD", "ARG", "FIFOA", "FIFOB", "PHY",
		"DMA_LO", "DMA_HI", "DMA_LN"
	};
	static char point[64];
	for (int i = 0; i < 8; i++) {
		snprintf(point, sizeof(point), "RD %s @ 0x%08lx",
			 names[i], (unsigned long)(SDIO_BASE + 4u * i));
		probe_point = point;
		printf("M85:   reading %s ...\n", names[i]);
		uint32_t val = base[i];
		printf("M85:   %-6s = 0x%08lx\n", names[i], (unsigned long)val);
		v[i] = val;
	}
	cmd_status_decode(v[SDIO_REG_CMD]);
	check("[1] read scan completed", 1);

	/* [2] CMD write: the driver's soft-reset magic.  Any write to CMD also
	 * clears soft reset, except this magic value, which re-asserts it. */
	probe_point = "WR CMD (soft-reset magic)";
	printf("M85: [2] CMD write 0x52000000 (soft-reset magic)\n");
	printf("M85:   writing CMD ...\n");
	base[SDIO_REG_CMD] = SDIO_RESET_MAGIC;
	uint32_t r = base[SDIO_REG_CMD];
	printf("M85:   readback CMD = 0x%08lx (status word, not the written value)\n",
	       (unsigned long)r);
	cmd_status_decode(r);
	check("[2] CMD write completed", 1);

	/* [3] CMD write that releases soft reset and issues CMD0 (command index
	 * 0 in [6:0]).  Then bounded-wait for cmd_busy (status bit 14) to clear
	 * -- this is sdio_init()'s first wait loop's territory. */
	probe_point = "WR CMD (release soft reset, issue CMD0)";
	printf("M85: [3] CMD write 0x00040080 (NULLCMD|REMOVED -> releases soft "
	       "reset, issues CMD0)\n");
	printf("M85:   writing CMD ...\n");
	base[SDIO_REG_CMD] = SDIO_NULLCMD_REM;
	int busy_cleared = 0;
	for (long i = 0; i < 10000000L; i++) {
		if (!(base[SDIO_REG_CMD] & (1u << 14))) {
			busy_cleared = 1;
			break;
		}
	}
	r = base[SDIO_REG_CMD];
	printf("M85:   cmd_busy cleared: %s\n", busy_cleared ? "yes" : "NO (stuck)");
	cmd_status_decode(r);
	check("[3] cmd_busy clears after CMD0", busy_cleared);

	/* [4] ARG write/readback.  Writes are ignored while soft reset is held
	 * or while cmd_busy; a mismatch here means one of those holds is stuck
	 * (e.g. card-detect with no card) -- not necessarily a dead block. */
	probe_point = "WR/RD ARG";
	printf("M85: [4] ARG write/readback\n");
	static const uint32_t arg_patterns[3] = { 0xDEADBEEFu, 0x12345678u, 0x0u };
	int arg_ok = 1;
	for (int i = 0; i < 3; i++) {
		printf("M85:   writing ARG 0x%08lx ...\n",
		       (unsigned long)arg_patterns[i]);
		base[SDIO_REG_ARG] = arg_patterns[i];
		uint32_t a = base[SDIO_REG_ARG];
		printf("M85:   wrote 0x%08lx, read 0x%08lx\n",
		       (unsigned long)arg_patterns[i], (unsigned long)a);
		if (a != arg_patterns[i])
			arg_ok = 0;
	}
	if (!arg_ok)
		printf("M85:   hint: ARG writes ignored => soft reset held "
		       "(card-detect?) or block dead\n");
	check("[4] ARG write/readback", arg_ok);

	/* [5] PHY writable-mask discovery: write 0, write all-ones, read back.
	 * Fixed bits keep their value in both directions, so
	 * writable_mask = all_ones_readback & ~zero_readback.  The RTL base
	 * writable mask is 0x0018b100 plus option bits (1P8V/SERDES/DDR);
	 * the measured mask reveals the integration options. */
	probe_point = "WR/RD PHY (mask discovery)";
	printf("M85: [5] PHY writable-mask discovery\n");
	printf("M85:   reading PHY (orig) ...\n");
	uint32_t phy_orig = base[SDIO_REG_PHY];
	printf("M85:   writing PHY 0x00000000 ...\n");
	base[SDIO_REG_PHY] = 0x00000000u;
	uint32_t phy_zero = base[SDIO_REG_PHY];
	printf("M85:   writing PHY 0xFFFFFFFF ...\n");
	base[SDIO_REG_PHY] = 0xFFFFFFFFu;
	uint32_t phy_ones = base[SDIO_REG_PHY];
	uint32_t phy_wmask = phy_ones & ~phy_zero;
	printf("M85:   restoring PHY 0x%08lx ...\n", (unsigned long)phy_orig);
	base[SDIO_REG_PHY] = phy_orig;
	uint32_t phy_restored = base[SDIO_REG_PHY];
	printf("M85:   orig=0x%08lx zero=0x%08lx ones=0x%08lx restore=0x%08lx\n",
	       (unsigned long)phy_orig, (unsigned long)phy_zero,
	       (unsigned long)phy_ones, (unsigned long)phy_restored);
	printf("M85:   writable mask = 0x%08lx (RTL base mask 0x%08lx + options)\n",
	       (unsigned long)phy_wmask, (unsigned long)PHY_RTL_WRITABLE_MASK);
	check("[5] PHY writes latch", phy_wmask != 0);

	/* [6] DMA registers.  Writing DMA_LO/HI latches the DMA source address
	 * (when !dma_busy); the readback shows the engine's current address
	 * output (o_dma_addr), so it need not match the written value -- a
	 * nonzero DMA_HI readback would mean DMA_AW > 32.  Writing DMA_LEN
	 * loads the block counter (r_block_count), which IS readable back. */
	probe_point = "WR/RD DMA_LO/HI/LN";
	printf("M85: [6] DMA register write/readback\n");
	printf("M85:   writing DMA_LO ...\n");
	base[SDIO_REG_DMA_LO] = 0xDEADBEEFu;
	uint32_t dma_lo = base[SDIO_REG_DMA_LO];
	printf("M85:   writing DMA_HI ...\n");
	base[SDIO_REG_DMA_HI] = 0x12345678u;
	uint32_t dma_hi = base[SDIO_REG_DMA_HI];
	printf("M85:   writing DMA_LN 0x100 ...\n");
	base[SDIO_REG_DMA_LN] = 0x00000100u;
	uint32_t dma_ln = base[SDIO_REG_DMA_LN];
	printf("M85:   writing DMA_LN 0x0 ...\n");
	base[SDIO_REG_DMA_LN] = 0x0u;
	uint32_t dma_ln0 = base[SDIO_REG_DMA_LN];
	printf("M85:   DMA_LO wrote 0xDEADBEEF read 0x%08lx (engine addr output)\n",
	       (unsigned long)dma_lo);
	printf("M85:   DMA_HI wrote 0x12345678 read 0x%08lx (nonzero => DMA_AW > 32)\n",
	       (unsigned long)dma_hi);
	printf("M85:   DMA_LN wrote 0x100 read 0x%08lx, then wrote 0 read 0x%08lx\n",
	       (unsigned long)dma_ln, (unsigned long)dma_ln0);
	check("[6] DMA_LEN write/readback", dma_ln == 0x00000100u);

	/* [7] FIFO loopback: write 4 words, read 4 back, expect FIFO order.
	 * Bus writes to the FIFO are accepted when !mem_busy (idle here); bus
	 * reads pop.  A mismatch means the write path or read mux is dead. */
	probe_point = "WR/RD FIFOA/FIFOB loopback";
	printf("M85: [7] FIFO loopback\n");
	for (int f = 0; f < 2; f++) {
		int off = f ? SDIO_REG_FIFOB : SDIO_REG_FIFOA;
		uint32_t tag = f ? 0xB0000000u : 0xF0000000u;
		printf("M85:   writing FIFO%c x4 ...\n", f ? 'B' : 'A');
		for (int i = 0; i < 4; i++)
			base[off] = tag + (uint32_t)i;
		int loop_ok = 1;
		for (int i = 0; i < 4; i++) {
			uint32_t got = base[off];
			printf("M85:   FIFO%c read %d: 0x%08lx (wrote 0x%08lx)\n",
			       f ? 'B' : 'A', i, (unsigned long)got,
			       (unsigned long)(tag + (uint32_t)i));
			if (got != tag + (uint32_t)i)
				loop_ok = 0;
		}
		char name[40];
		snprintf(name, sizeof(name), "[7] FIFO %c loopback", f ? 'B' : 'A');
		check(name, loop_ok);
	}

	/* [8] Final state + the two sdio_init() wait-loop conditions. */
	probe_point = "RD CMD/PHY (final state)";
	printf("M85: [8] final state\n");
	uint32_t cmd_final = base[SDIO_REG_CMD];
	uint32_t phy_final = base[SDIO_REG_PHY];
	cmd_status_decode(cmd_final);
	printf("M85:   PHY = 0x%08lx, speed field [7:0] = 0x%02lx\n",
	       (unsigned long)phy_final,
	       (unsigned long)(phy_final & SDIOCK_SPEED_MASK));
	printf("M85:   sdio_init wait loop 1 (CMD bit 25 !hwreset_n): %s\n",
	       (cmd_final & (1u << 25)) ? "WOULD SPIN (bit set)" : "passes (bit clear)");
	printf("M85:   sdio_init wait loop 2 (PHY[7:0] == 0x41 400kHz): %s\n",
	       ((phy_final & SDIOCK_SPEED_MASK) == SDIOCK_400KHZ)
	       ? "passes" : "WOULD SPIN (field != 0x41)");

	printf("M85: sdio_regs summary: %d/%d checks passed\n",
	       checks_run - checks_failed, checks_run);
	printf("M85: RESULT: %s\n", checks_failed ? "FAIL" : "PASS");

	UartEndSimulation();
	for (;;)
		__asm volatile("WFI");
}
