/*
 * milliSoC U85 memory-path probe (Cortex-M85 side)
 *
 * Phase 0 gate for the SLM demonstrator
 * (plans/fw_llm_001_slm_demonstrator.md): answer, on hardware, whether the
 * Ethos-U85's AXI master can reach the external DDR4 window at 0x90000000,
 * and at what bandwidth. That answer decides whether the LLM plan proceeds
 * as designed or needs an RTL fix.
 *
 * Diagnostic style follows apps/sdio_regs: every raw access is preceded by a
 * printf line, so a bus hang localises to the exact access in flight; the
 * fault handlers below are overridden to report M85-side faults over UART
 * instead of trapping. Bounded polling means a stalled NPU is reported as
 * TIMEOUT (a FAIL per the verification procedure), not hung forever.
 *
 * Hang risk is inherent to this probe: an NPU transaction to an address the
 * fabric does not decode may wedge the interconnect and need a board
 * power-cycle. Announce-before-every-access is the mitigation.
 *
 * Sections:
 *   [0] M85->U85 register access: ID, CONFIG, soft reset, STATUS.
 *   [1] M85 baseline: bounded DRAM window check + shared-SRAM control check.
 *       Attribution only (apps/dram_tests owns full DRAM characterisation):
 *       if the M85 cannot touch DRAM, NPU results are moot.
 *   [2] NPU->SRAM control copy: hand-built DMA stream, region 0 -> region 0,
 *       M85 verifies. Proves the command-stream harness before anything is
 *       pointed at DRAM.
 *   [3] NPU->DRAM reachability sweep: for each candidate memory attribute
 *       (SRAM-port attr, EXT-port attr) the NPU copies SRAM<->DRAM with a
 *       region based at DRAM; each attempt is classified PASS / BUS_FAULT /
 *       TIMEOUT and the M85 verifies the transferred data.
 *   [4] Bandwidth (gated on a [3] PASS): large copies, U85 PMU cycles and
 *       M85 DWT wall clock -> MB/s for the SRAM control path and DRAM path.
 *
 * Result protocol (plans/firmware_verification_procedure.md):
 *   TEST_ID=FW-LLM-001 CORE=M85 START ... PASS|FAIL
 * Overall PASS requires [0]-[3]; a [3] sweep that finds no verified DRAM path
 * is reported FAIL — that is the Phase 0.1 gating signal (RTL change request).
 */

#include "millisoc_platform_m.h"
#include <stdio.h>
#include <stdint.h>
#include "ethos_u85.h"

/* ------------------------------------------------------------------------- */
/* Configuration                                                             */
/* ------------------------------------------------------------------------- */

/* DRAM window probed. Same base as apps/dram_tests; keep the window small and
 * close to the base — usable capacity is a board-profile question (plan Phase
 * 0.4) and the probe only needs to prove reachability, not characterise. */
#ifndef DRAM_BASE
#define DRAM_BASE             0x90000000UL
#endif
#ifndef DRAM_PROBE_SIZE
#define DRAM_PROBE_SIZE       0x40000UL   /* 256 KiB */
#endif

/* Shared-SRAM window for probe buffers. The M85 header declares
 * SHARED_SRAM_SIZE 0x20000 but models/README.md says 64 KiB on the current
 * bitstream (unresolved, plan Phase 0.4); stay within the smaller figure. */
#define SRAM_PROBE_BASE       SRAM_BASE
#define SRAM_PROBE_SIZE       0x10000UL   /* 64 KiB */

/* SRAM window layout: command stream, buffer A (copy source), buffer B
 * (copy destination). */
#define CMD_OFF               0x0000UL
#define CMD_AREA_SIZE         0x0400UL
#define BUF_A_OFF             0x1000UL
#define BUF_B_OFF             0x5000UL
#define BUF_SIZE              0x4000UL     /* 16 KiB each */

#if ((BUF_B_OFF + BUF_SIZE) > SRAM_PROBE_SIZE)
#error "SRAM probe window layout does not fit"
#endif

/* Workload sizing (override with -D). */
#ifndef U85_PROBE_OPS
#define U85_PROBE_OPS         32U
#endif
#ifndef U85_PROBE_COPY_BYTES
#define U85_PROBE_COPY_BYTES  64U
#endif
/* Bandwidth test: per measured pass. */
#ifndef U85_BW_OPS
#define U85_BW_OPS            8U
#endif
#ifndef U85_BW_BYTES
#define U85_BW_BYTES          2048U
#endif
#ifndef U85_BW_PASSES
#define U85_BW_PASSES         8U
#endif

#if ((U85_PROBE_OPS * U85_PROBE_COPY_BYTES) > BUF_SIZE)
#error "U85_PROBE_OPS * U85_PROBE_COPY_BYTES does not fit in a probe buffer"
#endif
#if ((U85_BW_OPS * U85_BW_BYTES) > BUF_SIZE)
#error "U85_BW_OPS * U85_BW_BYTES does not fit in a probe buffer"
#endif
#if ((U85_BW_OPS * U85_BW_BYTES) > DRAM_PROBE_SIZE)
#error "bandwidth workload does not fit in the DRAM probe window"
#endif

/* Command stream area must hold the largest stream we build:
 * preamble (4 words) + ops * 5 words + tail (2 words). */
#define U85_CMD_PREAMBLE_WORDS 4U
#define U85_CMDS_PER_OP        5U
#define U85_CMD_TAIL_WORDS     2U
#if (((U85_CMD_PREAMBLE_WORDS + (U85_PROBE_OPS * U85_CMDS_PER_OP) + \
      U85_CMD_TAIL_WORDS) * 4U) > CMD_AREA_SIZE)
#error "command stream does not fit in the command area"
#endif

/* Clocks (override if the bitstream differs). The M85 DWT counter is the only
 * absolute time reference; the U85 PMU counts NPU cycles. NPU clock = system
 * clock = 30 MHz on the current bitstream (settled 23 Dec). */
#ifndef U85_NPU_CLOCK_HZ
#define U85_NPU_CLOCK_HZ      30000000UL
#endif
#ifndef U85_HOST_CLOCK_HZ
#define U85_HOST_CLOCK_HZ     30000000UL
#endif

#define U85_POLL_TIMEOUT      1000000UL

/* ------------------------------------------------------------------------- */
/* Probe bookkeeping                                                            */
/* ------------------------------------------------------------------------- */

/* Name of the raw access currently in flight (fault handlers print it). */
static const char *probe_point = "(startup)";

static int checks_run, checks_failed;

static void check(const char *name, int ok)
{
    checks_run++;
    if (!ok)
        checks_failed++;
    printf("M85: CHECK %-36s : %s\n", name, ok ? "PASS" : "FAIL");
}

static void fault_dump(const char *who)
{
    printf("\nM85: %s during \"%s\"\n", who, probe_point);
    printf("M85:   CFSR=0x%08lx HFSR=0x%08lx BFAR=0x%08lx MMAR=0x%08lx\n",
           (unsigned long)SCB->CFSR, (unsigned long)SCB->HFSR,
           (unsigned long)SCB->BFAR, (unsigned long)SCB->MMFAR);
    printf("M85:   (CFSR bit 15 BFARVALID set => BFAR is the faulting address)"
           "\n");
    printf("TEST_ID=FW-LLM-001 CORE=M85 FAIL FAULT=%s\n", who);
    printf("M85: *** TEST FAIL ***\n");
    UartEndSimulation();
    for (;;)
        __asm volatile("WFI");
}

/* The SDK boot code defines these as weak while(1) traps; override so a bus
 * error on a probe window is reported over UART instead of hanging. */
__attribute__((used)) void HardFault_Handler(void)  { fault_dump("HARD FAULT"); }
__attribute__((used)) void BusFault_Handler(void)   { fault_dump("BUS FAULT"); }
__attribute__((used)) void MemManage_Handler(void)  { fault_dump("MEM MANAGE FAULT"); }

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

/* The NPU APB interface is 32-bit only, so split 64-bit register writes. */
static void u85_write64(volatile uint64_t *reg, uint64_t value)
{
    volatile uint32_t *word = (volatile uint32_t *)reg;
    word[0] = (uint32_t)(value & 0xFFFFFFFFULL);
    word[1] = (uint32_t)((value >> 32) & 0xFFFFFFFFULL);
}

static uint64_t u85_read64(volatile uint64_t *reg)
{
    volatile uint32_t *word = (volatile uint32_t *)reg;
    return ((uint64_t)word[1] << 32) | (uint64_t)word[0];
}

/*
 * Cache maintenance. The D-cache is off in current builds (__DCACHE_PRESENT
 * == 0), so these compile to nothing today; they exist so the probe stays
 * correct if caches are ever enabled (see the cache shims in u85_control).
 */
#if defined(__DCACHE_PRESENT) && (__DCACHE_PRESENT == 1U)
static void clean_window(volatile void *base, uint32_t size)
{
    SCB_CleanDCache_by_Addr((volatile void *)base, (int32_t)size);
}
static void invalidate_window(volatile void *base, uint32_t size)
{
    SCB_InvalidateDCache_by_Addr((volatile void *)base, (int32_t)size);
}
#else
static void clean_window(volatile void *base, uint32_t size)
{
    (void)base; (void)size;
}
static void invalidate_window(volatile void *base, uint32_t size)
{
    (void)base; (void)size;
}
#endif

/* Host cycle counter (Cortex-M85 DWT). */
static int host_cycles_init(void)
{
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CYCCNT = 0U;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
    return (DWT->CTRL & DWT_CTRL_CYCCNTENA_Msk) != 0U;
}

/* Soft reset to a known state; 1 = done, 0 = timeout. Sequence proven in
 * apps/u85_control. */
static int u85_soft_reset(void)
{
    U85_Base->CMD = U85_CMD_CE_Msk;
    probe_point = "U85 RESET write";
    printf("M85: U85 soft reset (RESET=0, wait STATUS.RESET clear)\n");
    U85_Base->RESET = 0U;

    uint32_t timeout = U85_POLL_TIMEOUT;
    while (timeout-- != 0U) {
        if ((U85_Base->Status & U85_STATUS_RESET_Msk) == 0U) {
            U85_Base->CMD = U85_CMD_CE_Msk;
            return 1;
        }
    }
    return 0;
}

static void u85_pmu_init(void)
{
    /* PMU writes other than PMCR.cnt_en need counting enabled first. */
    U85_PMU->PMCR = U85_PMU_PMCR_CNT_EN_Msk;
    U85_PMU->PMCNTENSET = U85_PMU_PMCNTENSET_CYCLE_CNT_Msk;
    U85_PMU->PMCR = U85_PMU_PMCR_CNT_EN_Msk | U85_PMU_PMCR_CYCLE_CNT_RST_Msk;
}

static uint64_t u85_pmu_cycles(void)
{
    return u85_read64(&U85_PMU->PMCCNTR);
}

static void u85_dump_status(const char *who)
{
    printf("M85: %s STATUS=0x%08lx QREAD=0x%08lx QSIZE=0x%08lx\n",
           who, (unsigned long)U85_Base->Status,
           (unsigned long)U85_Base->QREAD,
           (unsigned long)U85_Base->QSIZE);
}

/* Memory attribute of the first DRAM candidate the sweep verified (0xFFFFFFFF
 * = none). Set by section [3], consumed by section [4]. */
static uint32_t g_dram_attr_verified = 0xFFFFFFFFUL;

/*
 * Command stream buffer (SRAM window at SRAM_PROBE_BASE + CMD_OFF). The NPU
 * fetches commands from there through the known-good SRAM-port attribute;
 * section [3] varies only the DMA region attributes, never the fetch path.
 */
static uint32_t *const u85_cmd =
    (uint32_t *)(uintptr_t)(SRAM_PROBE_BASE + CMD_OFF);
static uint32_t u85_cmd_bytes;

/*
 * Build a stream of `ops` 1D DMA copies between two regions:
 *   src: BASEP_ARRAY[src_region] + src_off + i*bytes_per_op
 *   dst: BASEP_ARRAY[dst_region] + dst_off + i*bytes_per_op
 * Region addressing is region-relative (see apps/u85_model/README.md).
 */
static uint32_t build_copy_stream(uint32_t src_region, uint32_t dst_region,
                                  uint32_t ops, uint32_t bytes_per_op,
                                  uint32_t src_off, uint32_t dst_off)
{
    uint32_t *w = u85_cmd;

    *w++ = u85_cmd0(U85_SET_DMA0_SRC_REGION,
                    u85_dma0_src_region(src_region,
                                         U85_DMA_REGION_MODE_EXTERNAL,
                                         U85_DMA_STRIDE_MODE_D1,
                                         U85_DMA_IDX_MODE_DISABLED));
    *w++ = u85_cmd0(U85_SET_DMA0_DST_REGION,
                    u85_dma0_dst_region(dst_region,
                                         U85_DMA_REGION_MODE_EXTERNAL,
                                         U85_DMA_IDX_MODE_DISABLED));

    /* 1D transfers, so DMA0_LEN alone defines each copy. */
    *w++ = u85_cmd1_header(U85_SET_DMA0_LEN, 0U);
    *w++ = u85_cmd1_payload(bytes_per_op);

    for (uint32_t i = 0U; i < ops; ++i) {
        uint32_t src = src_off + (i * bytes_per_op);
        uint32_t dst = dst_off + (i * bytes_per_op);

        *w++ = u85_cmd1_header(U85_SET_DMA0_SRC, 0U);
        *w++ = u85_cmd1_payload(src);
        *w++ = u85_cmd1_header(U85_SET_DMA0_DST, 0U);
        *w++ = u85_cmd1_payload(dst);
        *w++ = u85_cmd0(U85_OP_DMA_START, 0U);
    }

    /* Wait until no descriptor is outstanding, then end the stream. */
    *w++ = u85_cmd0(U85_OP_DMA_WAIT, 0U);
    *w++ = u85_cmd0(U85_OP_STOP, 0U);

    return (uint32_t)((uintptr_t)w - (uintptr_t)u85_cmd);
}

/*
 * Run the current command stream. Returns 1 = completed, 0 = timeout (NPU
 * stalled — reported as FAIL per the verification procedure), -1 = NPU fault.
 */
static int u85_run_stream(void)
{
    /* Writing QBASE/QSIZE while stopped resets cmd_end_reached. */
    u85_write64(&U85_Base->QBASE,
                (uint64_t)(uintptr_t)(SRAM_PROBE_BASE + CMD_OFF));
    U85_Base->QSIZE = u85_cmd_bytes;

    /* Clear any stale IRQ, then start executing. */
    U85_Base->CMD = U85_CMD_CE_Msk | U85_CMD_CQ_Msk;
    U85_Base->CMD = U85_CMD_CE_Msk | U85_CMD_RS_Msk;

    uint32_t timeout = U85_POLL_TIMEOUT;
    while (timeout-- != 0U) {
        uint32_t status = U85_Base->Status;
        if ((status & U85_STATUS_FAULT_Msk) != 0U)
            return -1;
        if (((status & U85_STATUS_STATE_Msk) == 0U) &&
            ((status & U85_STATUS_IRQ_Msk) != 0U))
            return 1;
    }
    return 0;
}

/* Fill the M85-side SRAM buffer A with a deterministic word pattern. */
static void fill_buffer_a(void)
{
    volatile uint32_t *a = (volatile uint32_t *)(uintptr_t)(SRAM_PROBE_BASE + BUF_A_OFF);
    const uint32_t words = BUF_SIZE / 4U;
    for (uint32_t i = 0U; i < words; ++i)
        a[i] = 0x12345678UL ^ (i * 0x9E3779B1UL);
}

/* Fill the M85-side SRAM buffer B region with a distinct pattern via NPU copy
 * source; here we just pre-fill the DRAM window used as a copy source. */
static void fill_dram_window(uint32_t words)
{
    volatile uint32_t *d = (volatile uint32_t *)(uintptr_t)DRAM_BASE;
    for (uint32_t i = 0U; i < words; ++i)
        d[i] = 0x77AA5A5CUL ^ (i * 0xC2B2AE3DU);
}

/* Verify `count` words at base match pattern fn(i); report first mismatch. */
static int verify_words(volatile uint32_t *base, uint32_t count,
                        uint32_t (*pattern)(uint32_t), const char *what)
{
    for (uint32_t i = 0U; i < count; ++i) {
        uint32_t expected = pattern(i);
        if (base[i] != expected) {
            printf("M85: %s mismatch at word %lu (0x%08lx): expected "
                   "0x%08lx actual 0x%08lx\n",
                   what, (unsigned long)i,
                   (unsigned long)((uintptr_t)&base[i]),
                   (unsigned long)expected, (unsigned long)base[i]);
            return 0;
        }
    }
    return 1;
}

static uint32_t pattern_a(uint32_t i) { return 0x12345678UL ^ (i * 0x9E3779B1UL); }
static uint32_t pattern_dram(uint32_t i) { return 0x77AA5A5CUL ^ (i * 0xC2B2AE3DU); }

/* ------------------------------------------------------------------------- */
/* Section [0]: M85 -> U85 register access                                      */
/* ------------------------------------------------------------------------- */

static int section0_registers(void)
{
    printf("\nM85: --- Section [0] M85->U85 register access ---\n");

    probe_point = "U85 ID read";
    printf("M85: reading U85 ID at 0x%08lx\n", (unsigned long)U85_CFG_BASE);
    uint32_t id = U85_Base->ID;
    printf("M85: U85 ID = 0x%08lx (arch %lu.%lu, product %lu)\n",
           (unsigned long)id,
           (unsigned long)((id & U85_ID_ARCH_MAJOR_Msk) >> U85_ID_ARCH_MAJOR_Pos),
           (unsigned long)((id & U85_ID_ARCH_MINOR_Msk) >> U85_ID_ARCH_MINOR_Pos),
           (unsigned long)((id & U85_ID_PRODUCT_MAJOR_Msk) >> U85_ID_PRODUCT_MAJOR_Pos));
    int id_ok = (id & U85_ID_ARCH_MAJOR_Msk) ==
                (U85_ID_ARCH_MAJOR_U85 << U85_ID_ARCH_MAJOR_Pos);
    check("U85 ID (arch major == 2)", id_ok);
    if (!id_ok) {
        printf("M85: U85 not responding or unexpected ID — aborting\n");
        return 0;
    }

    probe_point = "U85 CONFIG read";
    printf("M85: reading U85 CONFIG (0x%08lx): 0x%08lx\n",
           (unsigned long)((uintptr_t)&U85_Base->CONFIG),
           (unsigned long)U85_Base->CONFIG);

    probe_point = "U85 STATUS read";
    printf("M85: STATUS before reset = 0x%08lx\n",
           (unsigned long)U85_Base->Status);

    int rst_ok = u85_soft_reset();
    check("U85 soft reset (STATUS.RESET clears)", rst_ok);
    if (!rst_ok) {
        u85_dump_status("post-reset");
        return 0;
    }

    u85_pmu_init();
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Section [1]: M85 baseline memory checks (attribution)                         */
/* ------------------------------------------------------------------------- */

/*
 * Bounded M85-side checks of the probe windows. Attribution aid only: apps/
 * dram_tests owns full DRAM characterisation. If the M85 cannot touch DRAM
 * here, NPU results in section [3] are moot. Word accesses only — the shared
 * SRAM byte-access issue (AGENTS.md, "Active issues") does not apply to DRAM
 * but word accesses are the reliable path everywhere.
 */
static int section1_m85_baseline(void)
{
    printf("\nM85: --- Section [1] M85 baseline memory checks ---\n");
    int ok = 1;

    /* DRAM window: write then read back the first 64 words. */
    volatile uint32_t *dram = (volatile uint32_t *)(uintptr_t)DRAM_BASE;
    probe_point = "M85 DRAM window write (0x90000000)";
    printf("M85: writing 64 words at 0x%08lx\n", (unsigned long)DRAM_BASE);
    for (uint32_t i = 0U; i < 64U; ++i)
        dram[i] = pattern_dram(i);
    __DSB();

    probe_point = "M85 DRAM window readback";
    printf("M85: reading back\n");
    invalidate_window((volatile void *)DRAM_BASE, 64U * 4U);
    int dram_ok = 1;
    for (uint32_t i = 0U; i < 64U; ++i) {
        if (dram[i] != pattern_dram(i)) {
            printf("M85: DRAM mismatch at word %lu: expected 0x%08lx actual "
                   "0x%08lx\n", (unsigned long)i,
                   (unsigned long)pattern_dram(i), (unsigned long)dram[i]);
            dram_ok = 0;
            break;
        }
    }
    check("M85 DRAM window readback", dram_ok);
    ok &= dram_ok;

    /* Shared SRAM control check (known-good window). */
    volatile uint32_t *sram =
        (volatile uint32_t *)(uintptr_t)(SRAM_PROBE_BASE + BUF_A_OFF);
    probe_point = "M85 shared SRAM write/read";
    printf("M85: writing/reading 64 words at 0x%08lx (shared SRAM)\n",
           (unsigned long)(SRAM_PROBE_BASE + BUF_A_OFF));
    for (uint32_t i = 0U; i < 64U; ++i)
        sram[i] = pattern_a(i);
    __DSB();
    int sram_ok = verify_words(sram, 64U, pattern_a, "M85 SRAM readback");
    check("M85 shared SRAM readback", sram_ok);
    ok &= sram_ok;

    return ok;
}

/* ------------------------------------------------------------------------- */
/* NPU base configuration shared by sections [2]-[4]                             */
/* ------------------------------------------------------------------------- */

/*
 * Point NPU region 0 at the shared SRAM probe window with the SRAM-port memory
 * attribute (the known-good path proven by apps/u85_control / u85_model), keep
 * command fetch on the SRAM port (QCONFIG=0), and leave AXI outstanding limits
 * at their defaults.
 */
static void u85_configure_sram_region0(void)
{
    U85_Base->MEM_ATTR0 = U85_MEM_ATTR_SRAM;
    U85_Base->QCONFIG = 0U;
    U85_Base->REGIONCFG = 0U;
    U85_Base->AXI_SRAM = U85_AXI_SRAM_DEFAULT;
    U85_Base->AXI_EXT = U85_AXI_EXT_DEFAULT;
    u85_write64(&U85_Base_Pointers->BASEP_ARRAY[0],
                 (uint64_t)(uintptr_t)SRAM_PROBE_BASE);
}

/* ------------------------------------------------------------------------- */
/* Section [2]: NPU -> SRAM control copy                                        */
/* ------------------------------------------------------------------------- */

/*
 * Known-good control: the NPU copies buffer A -> buffer B, both in shared SRAM
 * (region 0). Proves the command-stream harness, the DMA encoding and the M85
 * verification path before anything is pointed at DRAM.
 */
static int section2_npu_sram_control(void)
{
    printf("\nM85: --- Section [2] NPU->SRAM control copy ---\n");

    u85_configure_sram_region0();

    fill_buffer_a();
    clean_window((volatile void *)SRAM_PROBE_BASE, SRAM_PROBE_SIZE);
    __DSB();

    u85_cmd_bytes = build_copy_stream(0U, 0U, U85_PROBE_OPS,
                                      U85_PROBE_COPY_BYTES,
                                      BUF_A_OFF, BUF_B_OFF);
    printf("M85: control stream: %lu bytes, %lu ops x %lu bytes\n",
           (unsigned long)u85_cmd_bytes,
           (unsigned long)U85_PROBE_OPS,
           (unsigned long)U85_PROBE_COPY_BYTES);

    int result = u85_run_stream();
    printf("M85: control run result: %s\n",
           result == 1 ? "completed" : (result == 0 ? "TIMEOUT" : "NPU FAULT"));
    if (result != 1)
        u85_dump_status("control");

    invalidate_window((volatile void *)SRAM_PROBE_BASE, SRAM_PROBE_SIZE);
    __DSB();

    uint32_t total_words = (U85_PROBE_OPS * U85_PROBE_COPY_BYTES) / 4U;
    volatile uint32_t *dst =
        (volatile uint32_t *)(uintptr_t)(SRAM_PROBE_BASE + BUF_B_OFF);
    int data_ok = verify_words(dst, total_words, pattern_a, "control copy");
    check("NPU SRAM->SRAM copy completes", result == 1);
    check("NPU SRAM->SRAM copy data", data_ok);

    return (result == 1) && data_ok;
}

/*
 * Put the NPU in a known state and configure it for one DRAM candidate:
 * region 0 -> SRAM window (SRAM-port attr, known-good), region 1 -> DRAM with
 * the candidate memory attribute, command fetch staying on the SRAM port
 * (QCONFIG=0). STATUS fault bits are sticky (no clear-fault command; CQ only
 * clears IRQ), so every attempt in the sweep re-enters through a soft reset to
 * keep the PASS / BUS_FAULT / TIMEOUT classification per-attempt clean.
 */
static int apply_dram_candidate(uint32_t attr)
{
    if (!u85_soft_reset())
        return 0;
    u85_configure_sram_region0();
    U85_Base->MEM_ATTR1 = attr;
    U85_Base->REGIONCFG = (1UL << 2);   /* region 1 -> MEM_ATTR1 */
    u85_write64(&U85_Base_Pointers->BASEP_ARRAY[1],
                 (uint64_t)(uintptr_t)DRAM_BASE);
    return 1;
}

/* ------------------------------------------------------------------------- */
/* Section [3]: NPU -> DRAM reachability sweep (Phase 0.1 gate)                    */
/* ------------------------------------------------------------------------- */

/*
 * For each candidate memory attribute, map NPU region 1 at DRAM_BASE and have
 * the NPU copy SRAM<->DRAM. Classify every attempt:
 *   PASS         — stream completed and M85 verified the data
 *   BUS_FAULT    — NPU reported a fault (address decoded and was rejected)
 *   TIMEOUT      — NPU stalled (bounded poll expired; a hang is FAIL)
 *   DATA-MISMATCH — completed but data did not verify (address view differs?)
 *
 * Returns 1 if at least one candidate produced a verified DRAM path in both
 * directions, else 0. A 0 here is the Phase 0.1 gating signal: the U85 AXI
 * master cannot reach DRAM on this bitstream and the plan needs an RTL change.
 */
static int section3_dram_sweep(void)
{
    printf("\nM85: --- Section [3] NPU->DRAM reachability sweep ---\n");
    printf("M85: DRAM probe window: 0x%08lx (%lu bytes)\n",
           (unsigned long)DRAM_BASE, (unsigned long)DRAM_PROBE_SIZE);

    static const struct {
        const char *name;
        uint32_t attr;
    } candidates[] = {
        { "SRAM-port attr (MEM_ATTR=0x0)", U85_MEM_ATTR_SRAM },
        { "EXT-port attr  (MEM_ATTR=0x4)", U85_MEM_ATTR_EXT  },
    };

    int any_path = 0;

    for (uint32_t c = 0U; c < sizeof(candidates) / sizeof(candidates[0]); ++c) {
        printf("M85: candidate %lu/%lu: %s\n", (unsigned long)(c + 1U),
               (unsigned long)(sizeof(candidates) / sizeof(candidates[0])),
               candidates[c].name);

        int dir_pass[2] = { 0, 0 };

        for (int dir = 0; dir < 2; ++dir) {
            const char *dir_name = (dir == 0) ? "SRAM->DRAM" : "DRAM->SRAM";
            uint32_t src_region = (dir == 0) ? 0U : 1U;
            uint32_t dst_region = (dir == 0) ? 1U : 0U;
            uint32_t src_off = (dir == 0) ? BUF_A_OFF : 0U;
            uint32_t dst_off = (dir == 0) ? 0U : BUF_B_OFF;
            uint32_t total_bytes = U85_PROBE_OPS * U85_PROBE_COPY_BYTES;

            /* Clean state per attempt: STATUS is read-only and its fault bits
             * are sticky, so without this, a fault in attempt 1 would make
             * attempt 2 classify as BUS_FAULT regardless of its real outcome.
             * The soft reset also clears STATUS.RESET, which u85_run_stream
             * does not gate on — only the FAULT_Msk bits. */
            if (!apply_dram_candidate(candidates[c].attr)) {
                printf("M85:   %s: soft reset timed out — TIMEOUT\n", dir_name);
                continue;
            }

            /* Prepare the M85-side source before each attempt. */
            if (dir == 0) {
                probe_point = "M85 fill SRAM buffer A";
                fill_buffer_a();
                clean_window((volatile void *)(uintptr_t)(SRAM_PROBE_BASE + BUF_A_OFF),
                             BUF_SIZE);
            } else {
                probe_point = "M85 fill DRAM window (0x90000000)";
                printf("M85:   %s: M85 pre-filling %lu bytes of DRAM source\n",
                       dir_name, (unsigned long)total_bytes);
                fill_dram_window(total_bytes / 4U);
                clean_window((volatile void *)(uintptr_t)DRAM_BASE,
                             total_bytes);
            }
            __DSB();

            u85_cmd_bytes = build_copy_stream(src_region, dst_region,
                                              U85_PROBE_OPS,
                                              U85_PROBE_COPY_BYTES,
                                              src_off, dst_off);
            printf("M85:   %s: %lu ops x %lu bytes ... ",
                   dir_name, (unsigned long)U85_PROBE_OPS,
                   (unsigned long)U85_PROBE_COPY_BYTES);

            int result = u85_run_stream();
            int completed = (result == 1);
            int data_ok = 0;

            if (completed) {
                /* Let the M85 see what the NPU wrote. */
                if (dir == 0) {
                    invalidate_window((volatile void *)(uintptr_t)DRAM_BASE,
                                     total_bytes);
                    volatile uint32_t *dst =
                        (volatile uint32_t *)(uintptr_t)DRAM_BASE;
                    data_ok = verify_words(dst, total_bytes / 4U,
                                           pattern_a, "NPU SRAM->DRAM");
                } else {
                    invalidate_window(
                        (volatile void *)(uintptr_t)(SRAM_PROBE_BASE + BUF_B_OFF),
                        total_bytes);
                    volatile uint32_t *dst = (volatile uint32_t *)(uintptr_t)
                        (SRAM_PROBE_BASE + BUF_B_OFF);
                    data_ok = verify_words(dst, total_bytes / 4U,
                                           pattern_dram, "NPU DRAM->SRAM");
                }
            } else {
                u85_dump_status(dir_name);
            }

            if (completed && data_ok) {
                printf("PASS\n");
                dir_pass[dir] = 1;
            } else if (!completed && result == -1) {
                printf("BUS_FAULT (NPU STATUS fault bits set)\n");
            } else if (!completed) {
                printf("TIMEOUT (NPU stalled; bounded poll expired)\n");
            } else {
                printf("DATA-MISMATCH (stream completed, data wrong)\n");
            }
        }

        int candidate_ok = dir_pass[0] && dir_pass[1];
        printf("M85: candidate %lu (%s): %s\n", (unsigned long)(c + 1U),
               candidates[c].name, candidate_ok ? "VERIFIED" : "no verified path");
        if (candidate_ok && g_dram_attr_verified == 0xFFFFFFFFUL)
            g_dram_attr_verified = candidates[c].attr;
        any_path |= candidate_ok;
    }

    check("NPU->DRAM reachability (both directions, one candidate)", any_path);
    return any_path;
}

/* ------------------------------------------------------------------------- */
/* Section [4]: bandwidth characterisation (gated on section [3])                  */
/* ------------------------------------------------------------------------- */

/* Run the current command stream U85_BW_PASSES times and report MB/s (M85 DWT
 * wall clock) and NPU cycles per byte (PMU). */
static void measure_direction(const char *name)
{
    uint64_t npu_cycles = 0ULL, host_cycles = 0ULL;
    uint32_t passes_ok = 0U;

    for (uint32_t p = 0U; p < U85_BW_PASSES; ++p) {
        uint32_t host_before = DWT->CYCCNT;
        uint64_t npu_before = u85_pmu_cycles();
        int result = u85_run_stream();
        host_cycles += (uint32_t)(DWT->CYCCNT - host_before);
        if (result == 1) {
            npu_cycles += (u85_pmu_cycles() - npu_before);
            passes_ok++;
        }
    }

    uint64_t total_bytes =
        (uint64_t)U85_BW_PASSES * U85_BW_OPS * U85_BW_BYTES;
    printf("M85: %s: %lu/%lu passes, %lu bytes total", name,
           (unsigned long)passes_ok, (unsigned long)U85_BW_PASSES,
           (unsigned long)total_bytes);
    if (host_cycles != 0ULL) {
        uint64_t us_x1000 =
            (host_cycles * 1000000000ULL) / (uint64_t)U85_HOST_CLOCK_HZ;
        uint64_t mbytes_x1000 =
            (total_bytes * (uint64_t)U85_HOST_CLOCK_HZ * 1000ULL) /
            (host_cycles * 1000000ULL);
        printf(", %lu.%03llu us wall, %lu.%03llu MB/s",
               (unsigned long)(us_x1000 / 1000ULL),
               (unsigned long long)(us_x1000 % 1000ULL),
               (unsigned long)(mbytes_x1000 / 1000ULL),
               (unsigned long long)(mbytes_x1000 % 1000ULL));
    }
    if (npu_cycles != 0ULL && passes_ok != 0U) {
        uint64_t bytes = (uint64_t)passes_ok * U85_BW_OPS * U85_BW_BYTES;
        uint64_t cyc_per_byte_x1000 =
            (npu_cycles * 1000ULL) / (bytes ? bytes : 1ULL);
        printf(", %lu.%03llu NPU cycles/byte",
               (unsigned long)(cyc_per_byte_x1000 / 1000ULL),
               (unsigned long long)(cyc_per_byte_x1000 % 1000ULL));
    } else {
        printf(", PMU cycles not counted");
    }
    printf("\n");
}

static int section4_bandwidth(int dram_path_ok)
{
    printf("\nM85: --- Section [4] bandwidth ---\n");

    if (!dram_path_ok) {
        printf("M85: SKIPPED (section [3] found no verified DRAM path)\n");
        return 1;   /* informational section; not itself a gate */
    }

    /* Clean state before measuring: the sweep may have left sticky STATUS
     * fault bits (read-only; only a soft reset clears them) and the soft
     * reset also clears the PMU configuration, so re-arm both here. */
    if (!apply_dram_candidate(g_dram_attr_verified)) {
        printf("M85: SKIPPED (soft reset failed at start of section [4])\n");
        return 1;
    }
    u85_pmu_init();

    /* SRAM->SRAM control (region 0 -> region 0). */
    u85_cmd_bytes = build_copy_stream(0U, 0U, U85_BW_OPS, U85_BW_BYTES,
                                      BUF_A_OFF, BUF_B_OFF);
    fill_buffer_a();
    clean_window((volatile void *)(uintptr_t)(SRAM_PROBE_BASE + BUF_A_OFF),
                 BUF_SIZE);
    __DSB();
    measure_direction("SRAM->SRAM (control)");

    /* SRAM->DRAM: region 1 (verified attr, based at DRAM_BASE) is the
     * destination; rebuild the DRAM window contents first. */
    fill_dram_window((U85_BW_OPS * U85_BW_BYTES) / 4U);
    clean_window((volatile void *)(uintptr_t)DRAM_BASE,
                 U85_BW_OPS * U85_BW_BYTES);
    __DSB();

    u85_cmd_bytes = build_copy_stream(0U, 1U, U85_BW_OPS, U85_BW_BYTES,
                                      BUF_A_OFF, 0U);
    measure_direction("SRAM->DRAM");

    fill_buffer_a();
    clean_window((volatile void *)(uintptr_t)(SRAM_PROBE_BASE + BUF_A_OFF),
                 BUF_SIZE);
    __DSB();
    u85_cmd_bytes = build_copy_stream(1U, 0U, U85_BW_OPS, U85_BW_BYTES,
                                      0U, BUF_B_OFF);
    measure_direction("DRAM->SRAM");

    return 1;
}

/* ------------------------------------------------------------------------- */
/* main                                                                      */
/* ------------------------------------------------------------------------- */

int main(void)
{
    UartStdOutInit();

    printf("M85: MilliSoC U85 memory-path probe\n");
    printf("M85: DRAM base 0x%08lx, SRAM window 0x%08lx (%lu bytes)\n",
           (unsigned long)DRAM_BASE,
           (unsigned long)SRAM_PROBE_BASE,
           (unsigned long)SRAM_PROBE_SIZE);
    printf("TEST_ID=FW-LLM-001 CORE=M85 START\n");

    host_cycles_init();

    int s0 = section0_registers();
    int s1 = s0 ? section1_m85_baseline() : 0;
    int s2 = (s0 && s1) ? section2_npu_sram_control() : 0;
    int s3 = (s0 && s1) ? section3_dram_sweep() : 0;
    int s4 = (s0 && s1) ? section4_bandwidth(s3) : 0;

    int overall = s0 && s1 && s2 && s3 && s4;
    printf("M85: sections: [0] %s [1] %s [2] %s [3] %s [4] %s\n",
           s0 ? "PASS" : "FAIL", s1 ? "PASS" : "FAIL",
           s2 ? "PASS" : "FAIL", s3 ? "PASS" : "FAIL",
           s4 ? "done" : "skipped");
    printf("M85: checks: %d run, %d failed\n", checks_run, checks_failed);

    if (!s3 && (s0 && s1)) {
        printf("M85: Phase 0.1 gate: U85 AXI master CANNOT reach DRAM on this\n");
        printf("M85: bitstream — RTL change request required before the LLM\n");
        printf("M85: plan can proceed with DRAM-resident weights.\n");
    }

    printf("TEST_ID=FW-LLM-001 CORE=M85 %s\n", overall ? "PASS" : "FAIL");
    printf("M85: %s\n", overall ? "*** TEST PASS ***" : "*** TEST FAIL ***");

    UartEndSimulation();
    return 0;
}