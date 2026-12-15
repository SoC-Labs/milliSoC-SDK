#include <stdio.h>

#include "millisoc_platform_m.h"
#include "warm_boot_common.h"

static volatile uint32_t m85_payload[] = {
    0x4D385742u, 0xFEDCBA98u, 0x76543210u, 0x2468ACE1u,
    0x13579BDEu, 0x5A5AA5A5u, 0xD00DC001u, 0x1234EED5u
};
static const uint32_t m85_expected_payload[] = {
    0x4D385742u, 0xFEDCBA98u, 0x76543210u, 0x2468ACE1u,
    0x13579BDEu, 0x5A5AA5A5u, 0xD00DC001u, 0x1234EED5u
};
static volatile uint32_t m85_write_probe = 0x85C01DBEu;
static const char build_id[] = "WARM-M85-01";

static int m85_cycle_counter_init(void)
{
    CoreDebug->DEMCR |= CoreDebug_DEMCR_TRCENA_Msk;
    DWT->CYCCNT = 0u;
    DWT->CTRL |= DWT_CTRL_CYCCNTENA_Msk;

    return (DWT->CTRL & DWT_CTRL_CYCCNTENA_Msk) != 0u;
}

static uint32_t warm_boot_cycles(void)
{
    return DWT->CYCCNT;
}

static void warm_boot_fail(const char *reason)
{
    printf("TEST_ID=FW-BOOT-002 CORE=M85 FAIL ERROR=%s\n", reason);
    printf("*** TEST FAIL ***\n");
    UartEndSimulation();
}

static uint32_t warm_boot_wait_r5_token(int cycles_ok)
{
    const uint32_t token_mask =
        WARM_BOOT_R5_GEN1 | WARM_BOOT_R5_GEN2 |
        WARM_BOOT_R5_FINAL_PASS | WARM_BOOT_R5_FINAL_FAIL;
    uint32_t status;

    if (!warm_boot_wait_any(&MHUR_MBX->MDBCW[0].ST, token_mask, cycles_ok))
        return 0u;

    status = MHUR_MBX->MDBCW[0].ST & token_mask;
    MHUR_MBX->MDBCW[0].CLR = status;
    return status;
}

int main(void)
{
    int cycles_ok;
    int m85_ok;
    uint32_t token;
    int generation;

    UartStdOutInit();
    cycles_ok = m85_cycle_counter_init();
    printf("TEST_ID=FW-BOOT-002 CORE=M85 START BUILD=%s\n", build_id);

    m85_ok = warm_boot_image_ok((uintptr_t)&main, 0x00000000u, 0x10000u,
                                m85_payload, m85_expected_payload, 8u,
                                &m85_write_probe, 0x85C01DBEu,
                                0x20000000u, 0x10000u);
    printf("M85 local image/TCM check: %s\n", m85_ok ? "PASS" : "FAIL");

    MHUR_MBX->MDBCW[0].CLR = WARM_BOOT_R5_STATUS_MASK;
    __DSB();
    MHUS_PBX->PDBCW[0].SET =
        WARM_BOOT_M85_READY | (m85_ok ? WARM_BOOT_M85_DATA_OK : 0u);

    token = warm_boot_wait_r5_token(cycles_ok);
    if (token == 0u) {
        warm_boot_fail("R5_GENERATION_TOKEN_TIMEOUT");
        return 1;
    }
    if (token == WARM_BOOT_R5_FINAL_FAIL) {
        warm_boot_fail("R5_REPORTED_FAILURE");
        return 1;
    }
    if (token != WARM_BOOT_R5_GEN1 && token != WARM_BOOT_R5_GEN2) {
        warm_boot_fail("R5_GENERATION_TOKEN_INVALID");
        return 1;
    }

    generation = token == WARM_BOOT_R5_GEN1 ? 1 : 2;
    if (!m85_ok) {
        warm_boot_fail("M85_IMAGE_CHECK");
        return 1;
    }

    printf("TEST_ID=FW-BOOT-002 GEN=%d CORE=M85 PASS\n", generation);
    warm_boot_uart_drain();
    __DSB();
    MHUS_PBX->PDBCW[0].SET = WARM_BOOT_M85_ACK;

    if (generation == 1) {
        token = warm_boot_wait_r5_token(cycles_ok);
        if (token == WARM_BOOT_R5_FINAL_FAIL) {
            warm_boot_fail("R5_REPORTED_FAILURE");
            return 1;
        }
        warm_boot_fail(token == 0u ? "SYSTEM_RESET_TIMEOUT" :
                                    "UNEXPECTED_R5_TOKEN");
        return 1;
    }

    token = warm_boot_wait_r5_token(cycles_ok);
    if (token == WARM_BOOT_R5_FINAL_FAIL) {
        warm_boot_fail("R5_REPORTED_FAILURE");
        return 1;
    }
    if (token != WARM_BOOT_R5_FINAL_PASS) {
        warm_boot_fail(token == 0u ? "R5_FINAL_RESULT_TIMEOUT" :
                                    "R5_FINAL_RESULT_INVALID");
        return 1;
    }

    printf("*** TEST PASS ***\n");
    UartEndSimulation();
    return 0;
}
