#include <arm_mve.h>
#include <limits.h>
#include <stdio.h>
#include <stdint.h>

#include "millisoc_platform_m.h"

#if !defined(__ARM_FEATURE_MVE) || (__ARM_FEATURE_MVE != 1)
#error "core_extensions requires an integer-MVE-only compiler target"
#endif

#if defined(__ARM_FP) && (__ARM_FP != 0)
#error "core_extensions must be compiled without floating-point support"
#endif

static volatile int32_t add_lhs[] = {
    INT32_MAX, INT32_MIN, 0x12345678, -1
};
static volatile int32_t add_rhs[] = {
    1, -1, -0x12345678, 1
};
static const int32_t add_expected[] = {
    INT32_MIN, INT32_MAX, 0, 0
};

static volatile int32_t max_lhs[] = {
    INT32_MIN, -1, 0, INT32_MAX
};
static volatile int32_t max_rhs[] = {
    INT32_MAX, 0, -1, INT32_MIN
};
static const int32_t max_expected[] = {
    INT32_MAX, 0, 0, INT32_MAX
};

static volatile int32_t sat_lhs[] = {
    INT32_MAX, INT32_MIN, INT32_MAX - 1, INT32_MIN + 1
};
static volatile int32_t sat_rhs[] = {1, -1, 1, -1};
static const int32_t sat_expected[] = {
    INT32_MAX, INT32_MIN, INT32_MAX, INT32_MIN
};

static volatile int32_t accum_initial[] = {
    0, -1, INT32_MAX - 10, INT32_MIN + 10
};
static volatile int32_t accum_increment[] = {1, 2, 1, -1};
static const int32_t accum_expected[] = {
    8, 15, INT32_MAX - 2, INT32_MIN + 2
};

static uint32_t passed;
static uint32_t failed;

static void copy_volatile(const volatile int32_t *source, int32_t *dest)
{
    for (uint32_t lane = 0u; lane < 4u; ++lane)
        dest[lane] = source[lane];
}

static int check_vector(const char *name, const int32_t *actual,
                        const int32_t *expected)
{
    for (uint32_t lane = 0u; lane < 4u; ++lane) {
        if (actual[lane] != expected[lane]) {
            printf("MVE %-24s FAIL lane=%lu expected=%ld actual=%ld\n",
                   name, (unsigned long)lane,
                   (long)expected[lane], (long)actual[lane]);
            ++failed;
            return 0;
        }
    }

    printf("MVE %-24s PASS\n", name);
    ++passed;
    return 1;
}

void core_extension_fault_handler(const uint32_t *stack_frame,
                                  uint32_t fault_kind)
{
    const char *name = fault_kind == 1u ? "UsageFault" : "HardFault";

    printf("TEST_ID=FW-CORE-001 CORE=M85 FAIL FAULT=%s "
           "PC=0x%08lx CFSR=0x%08lx HFSR=0x%08lx\n",
           name, (unsigned long)stack_frame[6],
           (unsigned long)SCB->CFSR, (unsigned long)SCB->HFSR);
    printf("*** TEST FAIL ***\n");
    UartEndSimulation();
    for (;;)
        __asm volatile("wfi");
}

__attribute__((naked)) void UsageFault_Handler(void)
{
    __asm volatile(
        "tst lr, #4\n"
        "ite eq\n"
        "mrseq r0, msp\n"
        "mrsne r0, psp\n"
        "movs r1, #1\n"
        "b core_extension_fault_handler\n");
}

__attribute__((naked)) void HardFault_Handler(void)
{
    __asm volatile(
        "tst lr, #4\n"
        "ite eq\n"
        "mrseq r0, msp\n"
        "mrsne r0, psp\n"
        "movs r1, #2\n"
        "b core_extension_fault_handler\n");
}

int main(void)
{
    int32_t lhs[4] __attribute__((aligned(16)));
    int32_t rhs[4] __attribute__((aligned(16)));
    int32_t actual[4] __attribute__((aligned(16)));
    int32x4_t accumulator;
    int32x4_t increment;

    UartStdOutInit();
    SCB->SHCSR |= SCB_SHCSR_USGFAULTENA_Msk;

    printf("TEST_ID=FW-CORE-001 CORE=M85 START EXT=MVE-I\n");
    printf("Compiler __ARM_FEATURE_MVE=%u\n",
           (unsigned int)__ARM_FEATURE_MVE);

    copy_volatile(add_lhs, lhs);
    copy_volatile(add_rhs, rhs);
    vstrwq_s32(actual, vaddq_s32(vldrwq_s32(lhs), vldrwq_s32(rhs)));
    check_vector("wrapping addition", actual, add_expected);

    copy_volatile(max_lhs, lhs);
    copy_volatile(max_rhs, rhs);
    vstrwq_s32(actual, vmaxq_s32(vldrwq_s32(lhs), vldrwq_s32(rhs)));
    check_vector("signed max selection", actual, max_expected);

    copy_volatile(sat_lhs, lhs);
    copy_volatile(sat_rhs, rhs);
    vstrwq_s32(actual, vqaddq_s32(vldrwq_s32(lhs), vldrwq_s32(rhs)));
    check_vector("saturating boundary add", actual, sat_expected);

    copy_volatile(accum_initial, lhs);
    copy_volatile(accum_increment, rhs);
    accumulator = vldrwq_s32(lhs);
    increment = vldrwq_s32(rhs);
    for (uint32_t iteration = 0u; iteration < 8u; ++iteration)
        accumulator = vaddq_s32(accumulator, increment);
    vstrwq_s32(actual, accumulator);
    check_vector("repeated accumulation", actual, accum_expected);

    printf("MVE integer checks: %lu/4 PASS, %lu FAIL\n",
           (unsigned long)passed, (unsigned long)failed);
    printf("TEST_ID=FW-CORE-001 EXT=FPU STATUS=NOT_APPLICABLE "
           "REASON=FPU_DISABLED\n");
    if (failed != 0u) {
        printf("TEST_ID=FW-CORE-001 CORE=M85 FAIL\n");
        printf("*** TEST FAIL ***\n");
    } else {
        printf("TEST_ID=FW-CORE-001 CORE=M85 PASS\n");
        printf("*** TEST PASS ***\n");
    }

    UartEndSimulation();
    return failed == 0u ? 0 : 1;
}
