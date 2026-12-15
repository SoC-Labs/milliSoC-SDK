#include "millisoc_platform_m.h"
#include <stdint.h>
#include <stdio.h>
#include "../common/m85_trace.h"

#define DEBUG_APBIC_ROM_BASE 0xE00F0000UL
#define DEBUG_SCRATCH_ADDRESS (SRAM_BASE + 0x100UL)
#define DEBUG_SCRATCH_WORDS 8U

static const uint32_t debug_scratch_expected[DEBUG_SCRATCH_WORDS] = {
    0x44424731U, 0x4D383500U, 0x13579BDFU, 0x2468ACE0U,
    0xA55A5AA5U, 0xC001C0DEU, 0x5AA5A55AU, 0x00000001U
};

static uint32_t read_component_id(uint32_t offset)
{
    volatile const uint32_t *reg =
        (volatile const uint32_t *)(DEBUG_APBIC_ROM_BASE + offset);
    return *reg;
}

static int prepare_debug_scratch(void)
{
    volatile uint32_t * const scratch =
        (volatile uint32_t *)(uintptr_t)DEBUG_SCRATCH_ADDRESS;

    for (uint32_t i = 0U; i < DEBUG_SCRATCH_WORDS; ++i)
        scratch[i] = debug_scratch_expected[i];

#if defined(__DCACHE_PRESENT) && (__DCACHE_PRESENT == 1U)
    SCB_CleanDCache_by_Addr((volatile void *)scratch,
                            (int32_t)sizeof(debug_scratch_expected));
#endif
    __DSB();
    __ISB();

    for (uint32_t i = 0U; i < DEBUG_SCRATCH_WORDS; ++i) {
        if (scratch[i] != debug_scratch_expected[i]) {
            printf("M85 DAP scratch FAIL word=%lu expected=0x%08lx "
                   "actual=0x%08lx\n",
                   (unsigned long)i,
                   (unsigned long)debug_scratch_expected[i],
                   (unsigned long)scratch[i]);
            return 0;
        }
    }

    printf("M85 DAP AP1 scratch address=0x%08lx words=%u\n",
           (unsigned long)DEBUG_SCRATCH_ADDRESS, DEBUG_SCRATCH_WORDS);
    for (uint32_t i = 0U; i < DEBUG_SCRATCH_WORDS; ++i)
        printf("M85 DAP scratch[%lu]=0x%08lx\n",
               (unsigned long)i,
               (unsigned long)debug_scratch_expected[i]);

    return 1;
}

int main(void)
{
    uint32_t cid0;
    uint32_t cid1;
    uint32_t cid2;
    uint32_t cid3;
    int passed;

    UartStdOutInit();
    printf("TEST_ID=FW-DEBUG-001 CORE=M85 START\n");
    cid0 = read_component_id(0xFF0);
    cid1 = read_component_id(0xFF4);
    cid2 = read_component_id(0xFF8);
    cid3 = read_component_id(0xFFC);
    passed = cid0 == 0x0000000D && cid1 == 0x00000010 &&
             cid2 == 0x00000005 && cid3 == 0x000000B1;

    printf("M85 DEBUG APBIC CIDs: %02x %02x %02x %02x\n",
           cid0, cid1, cid2, cid3);
    printf("M85 DEBUG APBIC %s\n", passed ? "PASS" : "FAIL");

    int trace_ok = m85_trace_init();
    printf("M85 trace config %s (ETM trace ID=0x%02x)\n",
           trace_ok ? "PASS" : "FAIL", M85_ETM_TRACE_ID);
    if (trace_ok) {
        m85_trace_send_marker("FW-DEBUG-001 BEGIN");
        m85_trace_send_marker("FW-DEBUG-001 END");
    }

    int scratch_ok = prepare_debug_scratch();
    passed = passed && trace_ok && scratch_ok;
    if (passed) {
        printf("TEST_ID=FW-DEBUG-001 CORE=M85 TARGET_READY "
               "DAP_AP=1 SCRATCH=0x%08lx\n",
               (unsigned long)DEBUG_SCRATCH_ADDRESS);
        printf("TEST_ID=FW-DEBUG-001 CORE=M85 PASS\n");
        printf("*** TEST PASS ***\n");
    } else {
        printf("TEST_ID=FW-DEBUG-001 CORE=M85 FAIL\n");
        printf("*** TEST FAIL ***\n");
    }

    UartEndSimulation();
}
