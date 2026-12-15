#include "millisoc_platform_m.h"
#include <stdint.h>
#include <stdio.h>

#include "dma_tests_common.h"

void DMA2_IRQHandler(void)
{
    dma_test_irq_body(2U);
}

void DMA3_IRQHandler(void)
{
    dma_test_irq_body(3U);
}

static void dma_test_wait_for_r5(void)
{
    const uint32_t wait_cycles = 80000000U;
    uint32_t start;

    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CYCCNT = 0U;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;
    if ((DWT->CTRL & DWT_CTRL_CYCCNTENA_Msk) != 0U) {
        start = DWT->CYCCNT;
        while ((uint32_t)(DWT->CYCCNT - start) < wait_cycles)
            __NOP();
    } else {
        volatile uint32_t spins = 0U;
        while (spins < wait_cycles)
            ++spins;
    }
}

int main(void)
{
    UartStdOutInit();
    printf("TEST_ID=FW-DMA-001 CORE=M85 START\n");
    printf("M85 DMA ownership: channels 2 and 3\n");

    NVIC_ClearPendingIRQ(DMA_DONE_2_IRQn);
    NVIC_ClearPendingIRQ(DMA_DONE_3_IRQn);
    NVIC_SetPriority(DMA_DONE_2_IRQn, 0U);
    NVIC_SetPriority(DMA_DONE_3_IRQn, 0U);
    NVIC_EnableIRQ(DMA_DONE_2_IRQn);
    NVIC_EnableIRQ(DMA_DONE_3_IRQn);
    __enable_irq();

    int passed = dma_test_run(2U, "M85");
    printf("TEST_ID=FW-DMA-001 CORE=M85 %s\n", passed ? "PASS" : "FAIL");
    printf("*** TEST %s ***\n", passed ? "PASS" : "FAIL");
    printf("M85 waiting for the R5 result before ending capture\n");
    dma_test_wait_for_r5();
    UartEndSimulation();
    return passed ? 0 : 1;
}
