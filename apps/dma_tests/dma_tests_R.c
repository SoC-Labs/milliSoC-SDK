#include <stdint.h>
#include <stdio.h>

#include "millisoc_platform_r.h"
#include "vic.h"

#define DMA_TEST_R5
#include "dma_tests_common.h"

static void dma_test_r5_cache_op(const volatile void *address, uint32_t size,
                                 uint32_t operation)
{
    uint32_t start = (uint32_t)(uintptr_t)address & ~31U;
    uint32_t end = ((uint32_t)(uintptr_t)address + size + 31U) & ~31U;

    for (uint32_t line = start; line < end; line += 32U) {
        if (operation == 0U)
            __asm volatile("mcr p15, 0, %0, c7, c10, 1" :: "r"(line) : "memory");
        else
            __asm volatile("mcr p15, 0, %0, c7, c14, 1" :: "r"(line) : "memory");
    }
    __asm volatile("dsb" ::: "memory");
}

void dma_test_r5_clean(const volatile void *address, uint32_t size)
{
    dma_test_r5_cache_op(address, size, 0U);
}

void dma_test_r5_clean_invalidate(const volatile void *address, uint32_t size)
{
    dma_test_r5_cache_op(address, size, 1U);
}

static void __attribute__((used, noinline)) dma_test_r5_ch0_body(void)
{
    dma_test_irq_body(0U);
    VIC_AD->VICAddress = 0U;
}

static void __attribute__((used, noinline)) dma_test_r5_ch1_body(void)
{
    dma_test_irq_body(1U);
    VIC_AD->VICAddress = 0U;
}

void __attribute__((naked)) DMA0_IRQHandler(void)
{
    __asm volatile(
        "stmdb sp!, {r0-r3,r12,lr}\n"
        "bl dma_test_r5_ch0_body\n"
        "ldmia sp!, {r0-r3,r12,lr}\n"
        "subs pc, lr, #4\n");
}

void __attribute__((naked)) DMA1_IRQHandler(void)
{
    __asm volatile(
        "stmdb sp!, {r0-r3,r12,lr}\n"
        "bl dma_test_r5_ch1_body\n"
        "ldmia sp!, {r0-r3,r12,lr}\n"
        "subs pc, lr, #4\n");
}

static void dma_test_r5_irq_init(void)
{
    uint32_t mask = (1U << DMA350_CH0_INTR) | (1U << DMA350_CH1_INTR);

    VIC->IntEnClear = 0xFFFFFFFFU;
    VIC_VA->VectAddr[DMA350_CH0_INTR] = (uint32_t)DMA0_IRQHandler;
    VIC_VA->VectAddr[DMA350_CH1_INTR] = (uint32_t)DMA1_IRQHandler;
    VIC_VP->VectPriority[DMA350_CH0_INTR] = 0U;
    VIC_VP->VectPriority[DMA350_CH1_INTR] = 0U;
    VIC->IntEnable = mask;
    __asm volatile("cpsie i" ::: "memory");
}

int main(void)
{
    UartStdOutInit();
    printf("TEST_ID=FW-DMA-001 CORE=R5 START\n");
    printf("R5 DMA ownership: channels 0 and 1\n");

    dma_test_r5_irq_init();
    int passed = dma_test_run(0U, "R5");
    printf("TEST_ID=FW-DMA-001 CORE=R5 %s\n", passed ? "PASS" : "FAIL");
    printf("*** TEST %s ***\n", passed ? "PASS" : "FAIL");
    return passed ? 0 : 1;
}
