#include "millisoc_platform_m.h"
#include <stdio.h>
#include "../common/m85_trace.h"

#define MILLI_SOC_R5_ETM_BASE     (0xE00F3000UL)
#define R5_ETM_TRACE_ID           (0x23U)
#define ETMR5_PERIPHERAL_ID0      (0xFE0UL)
#define ETMR5_COMPONENT_ID0       (0xFF0UL)
#define ETMR5_CONTROL             (0x000UL)
#define ETMR5_STATUS              (0x010UL)
#define ETMR5_TRACE_ENABLE_EVENT  (0x020UL)
#define ETMR5_ATID                (0x200UL)
#define ETMR5_LAR                 (0xFB0UL)
#define ETMR5_ETMCR_PORTSIZE_32   (1UL << 6)
#define ETMR5_ETMCR_PROGRAMMING   (1UL << 10)
#define ETMR5_ETMCR_ENABLE        (1UL << 11)
#define ETMR5_STATUS_PROGRAMMING  (1UL << 1)
#define ETMR5_ALWAYS_EVENT        (0x6FUL)

static int r5_etm_init(void)
{
    volatile uint32_t * const etm =
        (volatile uint32_t *)MILLI_SOC_R5_ETM_BASE;
    const uint32_t programming_control =
        ETMR5_ETMCR_PORTSIZE_32 | ETMR5_ETMCR_PROGRAMMING;
    const uint32_t enabled_control =
        ETMR5_ETMCR_PORTSIZE_32 | ETMR5_ETMCR_ENABLE;

    etm[ETMR5_LAR / sizeof(uint32_t)] = 0xC5ACCE55U;
    etm[ETMR5_CONTROL / sizeof(uint32_t)] = programming_control;

    const uint32_t status = etm[ETMR5_STATUS / sizeof(uint32_t)];
    if ((status & ETMR5_STATUS_PROGRAMMING) == 0U)
    {
        printf("R5 ETM programming acknowledgement missing (0x%08lx)\n",
               (unsigned long)status);
        return 0;
    }

    etm[ETMR5_TRACE_ENABLE_EVENT / sizeof(uint32_t)] = ETMR5_ALWAYS_EVENT;
    etm[ETMR5_ATID / sizeof(uint32_t)] = R5_ETM_TRACE_ID;
    etm[ETMR5_CONTROL / sizeof(uint32_t)] = enabled_control;
    __DSB();
    __ISB();

    return 1;
}

static int r5_etm_apb_probe(void)
{
    volatile uint32_t * const etm =
        (volatile uint32_t *)MILLI_SOC_R5_ETM_BASE;

    return etm[ETMR5_PERIPHERAL_ID0 / sizeof(uint32_t)] == 0x31U &&
           etm[ETMR5_COMPONENT_ID0 / sizeof(uint32_t)] == 0x0DU;
}

int main(void){
    UartStdOutInit();

    printf("R5 ETMR5 APB %s\n", r5_etm_apb_probe() ? "PASS" : "FAIL");
    printf("M85 ETM config %s\n", m85_trace_init() ? "PASS" : "FAIL");
    printf("R5 ETM programming writes %s\n", r5_etm_init() ? "PASS" : "FAIL");
    m85_trace_send_marker("M85 ITM trace");

    printf("Hello SoCLabs MilliSoC\n");
    printf("M85 ITM trace marker sent\n");

    UartEndSimulation();
}
