#ifndef DMA_TESTS_COMMON_H
#define DMA_TESTS_COMMON_H

#include <stdint.h>
#include <stdio.h>
#include "ada_dma_regdef.h"

#define DMA_TEST_WORDS       64U
#define DMA_TEST_WAIT_LIMIT  10000000U
#define DMA_TEST_DONE_ERR    (DMA_CH_STATUS_STAT_DONE | DMA_CH_STATUS_STAT_ERR)
#define DMA_TEST_CHANNEL(n)  ((DMACH_TypeDef *)(DMACH0_S_BASE + ((n) * 0x100UL)))

static const uint32_t dma_test_lengths[] = {1U, 7U, 8U, 9U, 15U, 16U, 17U, 64U};
static volatile uint32_t dma_test_irq_count[4];
static volatile uint32_t dma_test_irq_status[4];
static volatile uint32_t dma_test_src[2][DMA_TEST_WORDS]
    __attribute__((aligned(32)));
static volatile uint32_t dma_test_dst[2][DMA_TEST_WORDS]
    __attribute__((aligned(32)));

static void dma_test_irq_body(uint32_t channel)
{
    DMACH_TypeDef * const dma = DMA_TEST_CHANNEL(channel);
    uint32_t status = dma->CH_STATUS;

    dma_test_irq_status[channel] = status;
    ++dma_test_irq_count[channel];
    dma->CH_STATUS = status & DMA_TEST_DONE_ERR;
    __asm volatile("DSB" ::: "memory");
}

static int dma_test_clear_channel(DMACH_TypeDef *dma)
{
    uint32_t timeout = DMA_TEST_WAIT_LIMIT;

    dma->CH_CMD = DMA_CH_CMD_CLEARCMD;
    while ((dma->CH_CMD & DMA_CH_CMD_CLEARCMD) != 0U && timeout != 0U)
        --timeout;

    return timeout != 0U;
}

static void dma_test_configure_channel(uint32_t channel)
{
    DMACH_TypeDef * const dma = DMA_TEST_CHANNEL(channel);
    const uint32_t mem_attr =
        (4U << DMA_CH_SRCTRANSCFG_SRCMEMATTRLO_Pos) |
        (4U << DMA_CH_SRCTRANSCFG_SRCMEMATTRHI_Pos) |
        (1U << DMA_CH_SRCTRANSCFG_SRCNONSECATTR_Pos) |
        (15U << DMA_CH_SRCTRANSCFG_SRCMAXBURSTLEN_Pos);

    dma->CH_CTRL =
        (2U << DMA_CH_CTRL_TRANSIZE_Pos) |
        (15U << DMA_CH_CTRL_CHPRIO_Pos) |
        (1U << DMA_CH_CTRL_XTYPE_Pos) |
        (1U << DMA_CH_CTRL_DONETYPE_Pos);
    dma->CH_SRCTRANSCFG = mem_attr;
    dma->CH_DESTRANSCFG =
        (4U << DMA_CH_DESTRANSCFG_DESMEMATTRLO_Pos) |
        (4U << DMA_CH_DESTRANSCFG_DESMEMATTRHI_Pos) |
        (1U << DMA_CH_DESTRANSCFG_DESNONSECATTR_Pos) |
        (15U << DMA_CH_DESTRANSCFG_DESMAXBURSTLEN_Pos);
    dma->CH_XADDRINC = 1U | (1U << 16);
    dma->CH_YADDRSTRIDE = 0U;
    dma->CH_YSIZE = 0U;
    dma->CH_XSIZEHI = 0U;
    dma->CH_INTREN =
        DMA_CH_INTREN_INTREN_DONE | DMA_CH_INTREN_INTREN_ERR;
    dma->CH_STATUS = DMA_TEST_DONE_ERR;
}

static int dma_test_transfer(uint32_t channel, uint32_t buffer,
                             uint32_t words, const char *core)
{
    DMACH_TypeDef * const dma = DMA_TEST_CHANNEL(channel);
    volatile uint32_t * const src = dma_test_src[buffer];
    volatile uint32_t * const dst = dma_test_dst[buffer];
    uint32_t previous_irq_count = dma_test_irq_count[channel];
    uint32_t timeout = DMA_TEST_WAIT_LIMIT;
    uint32_t expected_tag = 0xD0000000U | (channel << 24) | (words << 16);

    dma_test_irq_status[channel] = 0U;
    for (uint32_t i = 0U; i < DMA_TEST_WORDS; ++i) {
        src[i] = expected_tag | i;
        dst[i] = 0xA5A50000U | i;
    }

#if defined(DMA_TEST_R5)
    extern void dma_test_r5_clean(const volatile void *address, uint32_t size);
    extern void dma_test_r5_clean_invalidate(const volatile void *address,
                                              uint32_t size);
    dma_test_r5_clean(src, DMA_TEST_WORDS * sizeof(uint32_t));
    dma_test_r5_clean_invalidate(dst, DMA_TEST_WORDS * sizeof(uint32_t));
#endif

    __asm volatile("DSB" ::: "memory");
    dma->CH_STATUS = DMA_TEST_DONE_ERR;
    dma->CH_SRCADDR = (uint32_t)(uintptr_t)src;
    dma->CH_SRCADDRHI = 0U;
    dma->CH_DESADDR = (uint32_t)(uintptr_t)dst;
    dma->CH_DESADDRHI = 0U;
    dma->CH_XSIZE = words | (words << 16);
    dma->CH_CMD = DMA_CH_CMD_ENABLECMD;

    while (dma_test_irq_count[channel] == previous_irq_count &&
           timeout != 0U) {
        --timeout;
    }

    if (timeout == 0U) {
        printf("%s DMA FAIL channel=%lu timeout status=0x%08lx\n",
               core, (unsigned long)channel,
               (unsigned long)dma->CH_STATUS);
        return 0;
    }

    __asm volatile("DSB" ::: "memory");
#if defined(DMA_TEST_R5)
    dma_test_r5_clean_invalidate(dst, DMA_TEST_WORDS * sizeof(uint32_t));
#endif

    uint32_t irq_status = dma_test_irq_status[channel];
    if ((irq_status & DMA_CH_STATUS_STAT_DONE) == 0U ||
        (irq_status & DMA_CH_STATUS_STAT_ERR) != 0U ||
        (dma->CH_STATUS & DMA_CH_STATUS_STAT_ERR) != 0U) {
        printf("%s DMA FAIL channel=%lu irq_status=0x%08lx "
               "status=0x%08lx\n",
               core, (unsigned long)channel, (unsigned long)irq_status,
               (unsigned long)dma->CH_STATUS);
        return 0;
    }

    for (uint32_t i = 0U; i < words; ++i) {
        if (dst[i] != (expected_tag | i)) {
            printf("%s DMA FAIL channel=%lu word=%lu expected=0x%08lx "
                   "actual=0x%08lx\n",
                   core, (unsigned long)channel, (unsigned long)i,
                   (unsigned long)(expected_tag | i),
                   (unsigned long)dst[i]);
            return 0;
        }
    }
    for (uint32_t i = words; i < DMA_TEST_WORDS; ++i) {
        if (dst[i] != (0xA5A50000U | i)) {
            printf("%s DMA FAIL channel=%lu guard=%lu actual=0x%08lx\n",
                   core, (unsigned long)channel, (unsigned long)i,
                   (unsigned long)dst[i]);
            return 0;
        }
    }

    printf("%s DMA channel=%lu words=%lu status=0x%08lx irq=PASS data=PASS\n",
           core, (unsigned long)channel, (unsigned long)words,
           (unsigned long)irq_status);
    return 1;
}

static int dma_test_run(uint32_t first_channel, const char *core)
{
    printf("DMA Test Configure\n");
    for (uint32_t channel = first_channel;
         channel < first_channel + 2U; ++channel) {
        dma_test_irq_count[channel] = 0U;
        dma_test_irq_status[channel] = 0U;
        if (!dma_test_clear_channel(DMA_TEST_CHANNEL(channel))) {
            printf("%s DMA FAIL channel=%lu clear timeout\n",
                   core, (unsigned long)channel);
            return 0;
        }
        dma_test_configure_channel(channel);
    }
    printf("DMA Test Transfer\n");
    for (uint32_t channel = first_channel;
         channel < first_channel + 2U; ++channel) {
        uint32_t buffer = channel - first_channel;
        for (uint32_t i = 0U;
             i < sizeof(dma_test_lengths) / sizeof(dma_test_lengths[0]);
             ++i) {
            if (!dma_test_transfer(channel, buffer, dma_test_lengths[i],
                                   core))
                return 0;
        }
    }

    return 1;
}

#endif
