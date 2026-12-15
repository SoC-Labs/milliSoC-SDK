#ifndef MILLI_SOC_M85_TRACE_H
#define MILLI_SOC_M85_TRACE_H

#include <stddef.h>
#include <stdint.h>

#define MILLI_SOC_TPIU_BASE       0xE00F1000UL
#define MILLI_SOC_ATB_FUNNEL_BASE 0xE00F2000UL
#define TPIU_CURRENT_PORT_SIZE    0x004UL
#define TPIU_FORMATTER_CONTROL    0x304UL
#define ATB_FUNNEL_LAR            0xFB0UL
#define ATB_FUNNEL_CONTROL        0x000UL
#define M85_ETM_TRACE_ID          0x22U
#define M85_ETM_STATUS_POLL_LIMIT 128UL

static int m85_etm_init(void)
{
    ETM->TRCLAR = 0xC5ACCE55U;
    ETM->TRCOSLAR = 0U;
    ETM->TRCPRGCTLR = 0U;

    uint32_t timeout = M85_ETM_STATUS_POLL_LIMIT;
    while ((ETM->TRCSTATR & ETM_TRCSTATR_IDLE_Msk) == 0U && timeout > 0U)
        --timeout;
    if (timeout == 0U)
        return 0;

    ETM->TRCCONFIGR =
        (1UL << ETM_TRCCONFIGR_TS_Pos) | (1UL << ETM_TRCCONFIGR_RS_Pos);
    ETM->TRCEVENTCTL0R = 2U;
    ETM->TRCEVENTCTL1R = 1U;
    ETM->TRCRSCTLR2 = 0x00010001U;
    ETM->TRCSTALLCTLR = 0U;
    ETM->TRCSYNCPR = 0x0CU;
    ETM->TRCTRACEIDR = M85_ETM_TRACE_ID;
    ETM->TRCTSCTLR = 0U;
    ETM->TRCVICTLR =
        (1UL << ETM_TRCVICTLR_SSSTATUS_Pos) |
        (1UL << ETM_TRCVICTLR_EVENT_Pos);
    ETM->TRCVIIECTLR = 0U;
    ETM->TRCVISSCTLR = 0U;
    ETM->TRCCNTRLDVR0 = 0U;
    ETM->TRCSSCCR0 = 0U;
    ETM->TRCSSCSR0 = 0U;
    ETM->TRCSSPCICR0 = 0U;
    ETM->TRCPRGCTLR = ETM_TRCPRGCTLR_EN_Msk;

    __DSB();
    __ISB();
    return ETM->TRCTRACEIDR == M85_ETM_TRACE_ID &&
           (ETM->TRCPRGCTLR & ETM_TRCPRGCTLR_EN_Msk) != 0U;
}

static int m85_trace_init(void)
{
    volatile uint32_t * const tpiu = (volatile uint32_t *)MILLI_SOC_TPIU_BASE;
    volatile uint32_t * const funnel =
        (volatile uint32_t *)MILLI_SOC_ATB_FUNNEL_BASE;

    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    funnel[ATB_FUNNEL_LAR / sizeof(uint32_t)] = 0xC5ACCE55U;
    funnel[ATB_FUNNEL_CONTROL / sizeof(uint32_t)] = 0x7U;
    tpiu[TPIU_CURRENT_PORT_SIZE / sizeof(uint32_t)] = 0x8U;
    tpiu[TPIU_FORMATTER_CONTROL / sizeof(uint32_t)] = 0x2U;
    ITM->TER = 1U;
    ITM->TCR = ITM_TCR_ITMENA_Msk;
    __DSB();
    __ISB();

    return m85_etm_init();
}

static void m85_trace_send_marker(const char *marker)
{
    for (size_t i = 0U; marker[i] != '\0'; ++i)
        ITM_SendChar((uint32_t)marker[i]);
    __DSB();
    __ISB();
}

#endif
