#include <stdio.h>

#include "millisoc_platform_r.h"
#include "sysctrl.h"
#include "warm_boot_common.h"

static volatile uint32_t r5_payload[] = {
    0x52355742u, 0x01234567u, 0x89ABCDEFu, 0x13579BDFu,
    0x2468ACE0u, 0xA5A55A5Au, 0xC001D00Du, 0x5EED1234u
};
static const uint32_t r5_expected_payload[] = {
    0x52355742u, 0x01234567u, 0x89ABCDEFu, 0x13579BDFu,
    0x2468ACE0u, 0xA5A55A5Au, 0xC001D00Du, 0x5EED1234u
};
static volatile uint32_t r5_write_probe = 0x5A17C0DEu;
static const char build_id[] = "WARM-R5-01";

static int r5_cycle_counter_init(void)
{
    uint32_t pmcr;

    __asm volatile("mrc p15, 0, %0, c9, c12, 0" : "=r"(pmcr));
    pmcr = (pmcr | 0x7u) & ~0x8u;
    __asm volatile("mcr p15, 0, %0, c9, c12, 0" :: "r"(pmcr));
    __asm volatile("mcr p15, 0, %0, c9, c12, 1" :: "r"(0x80000000u));
    __asm volatile("mrc p15, 0, %0, c9, c12, 0" : "=r"(pmcr));

    return (pmcr & 1u) != 0u;
}

static uint32_t warm_boot_cycles(void)
{
    uint32_t value;
    __asm volatile("mrc p15, 0, %0, c9, c13, 0" : "=r"(value));
    return value;
}

static void warm_boot_fail(const char *reason)
{
    printf("TEST_ID=FW-BOOT-002 CORE=R5 FAIL ERROR=%s\n", reason);
    printf("*** TEST FAIL ***\n");
    __asm volatile("dsb sy" ::: "memory");
    MHUS_PBX->PDBCW[0].SET = WARM_BOOT_R5_FINAL_FAIL;
    for (;;)
        __asm volatile("wfi");
}

static int warm_boot_wait_for_m85(int cycles_ok, uint32_t *status)
{
    volatile const uint32_t *mailbox_status = &MHUR_MBX->MDBCW[0].ST;

    if (!warm_boot_wait_bits(mailbox_status, WARM_BOOT_M85_READY, cycles_ok))
        return 0;

    *status = *mailbox_status;
    MHUR_MBX->MDBCW[0].CLR = *status & WARM_BOOT_M85_STATUS_MASK;
    return 1;
}

int main(void)
{
    int cycles_ok;
    int r5_ok;
    int m85_ok;
    int generation;
    uint32_t reset_cause;
    uint32_t m85_status;
    uint32_t generation_token;

    UartStdOutInit();
    cycles_ok = r5_cycle_counter_init();
    reset_cause = sysctrl->reset_info;
    generation = reset_cause == SYSCTRL_RESET_CAUSE_SW_SYSTEM ? 2 : 1;

    printf("TEST_ID=FW-BOOT-002 CORE=R5 START BUILD=%s "
           "GEN=%d RESET_CAUSE=0x%08lx\n",
           build_id, generation, (unsigned long)reset_cause);

    r5_ok = warm_boot_image_ok((uintptr_t)&main, 0x00000000u, 0x10000u,
                               r5_payload, r5_expected_payload, 8u,
                               &r5_write_probe, 0x5A17C0DEu,
                               0x20000000u, 0x8000u);
    printf("R5 local image/TCM check: %s\n", r5_ok ? "PASS" : "FAIL");

    if (!warm_boot_wait_for_m85(cycles_ok, &m85_status))
        warm_boot_fail("M85_READY_TIMEOUT");

    m85_ok = (m85_status & WARM_BOOT_M85_DATA_OK) != 0u;
    if ((m85_status & WARM_BOOT_M85_STATUS_MASK) !=
        (WARM_BOOT_M85_READY | (m85_ok ? WARM_BOOT_M85_DATA_OK : 0u)))
        m85_ok = 0;
    if (!r5_ok || !m85_ok) {
        warm_boot_fail(!r5_ok ? "R5_IMAGE_CHECK" : "M85_IMAGE_CHECK");
    }

    if (generation == 1) {
        generation_token = WARM_BOOT_R5_GEN1;
    } else {
        generation_token = WARM_BOOT_R5_GEN2;
    }

    __asm volatile("dsb sy" ::: "memory");
    MHUS_PBX->PDBCW[0].SET = generation_token;
    if (!warm_boot_wait_bits(&MHUR_MBX->MDBCW[0].ST,
                             WARM_BOOT_M85_ACK, cycles_ok))
        warm_boot_fail("M85_GENERATION_ACK_TIMEOUT");

    m85_status = MHUR_MBX->MDBCW[0].ST;
    MHUR_MBX->MDBCW[0].CLR = m85_status & WARM_BOOT_M85_STATUS_MASK;
    if ((m85_status & WARM_BOOT_M85_ACK) == 0u)
        warm_boot_fail("M85_GENERATION_ACK_INVALID");

    if (generation == 1) {
        printf("TEST_ID=FW-BOOT-002 GEN=1 CORE=R5 PASS "
               "NEXT=SW_SYSTEM_RESET\n");
        warm_boot_uart_drain();
        __asm volatile("dsb sy" ::: "memory");
        sysctrl->reset_command = SYSCTRL_RESET_COMMAND_SYSTEM;
        __asm volatile("dsb sy" ::: "memory");
        for (;;)
            __asm volatile("wfi");
    }

    if (reset_cause != SYSCTRL_RESET_CAUSE_SW_SYSTEM)
        warm_boot_fail("GEN2_RESET_CAUSE_MISMATCH");

    printf("TEST_ID=FW-BOOT-002 GEN=2 CORE=R5 PASS "
           "RESET_CAUSE=0x%08lx\n", (unsigned long)reset_cause);
    printf("*** TEST PASS ***\n");
    warm_boot_uart_drain();
    __asm volatile("dsb sy" ::: "memory");
    MHUS_PBX->PDBCW[0].SET = WARM_BOOT_R5_FINAL_PASS;

    for (;;)
        __asm volatile("wfi");
}
