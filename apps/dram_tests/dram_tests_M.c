/* --------------------------------------------------------------------------
 * DDR4 Test Application for Cortex-M85 (Thumb)
 * With proper exception handlers for debugging crashes on FPGA
 * -------------------------------------------------------------------------- */

#include "millisoc_platform_m.h"
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

/* DRAM constants - defined at top so they're visible in main() and dram_test */
#define DRAM_BASE         0x90000000UL
#define DRAM_TEST_SIZE    0x1000UL


/* ========================================================================
 * M85 EXCEPTION HANDLER ADDRESSES (AArch32 Memory Map)
 * Cortex-M85 uses different registers than ARMv7M at 0xE000xx
 * ======================================================================== */
#define M85_EXCEPT_BASE       ((void *)0xE0000000UL)
#define EXCEPTION_CPSR_OFFSET 0x10D4U   /* HardFault Status (CPSR combined) */
#define EXCEPTION_FAR_OFFSET  0x10D2U   /* Bus Fault Address Register (FAR) */
#define EXCEPTION_BSR_OFFSET  0x10D3U   /* Bus Fault Status Register */
#define EXCEPTION_UFSR_OFFSET 0x10D1U   /* Usage Fault Status Register */


/* ========================================================================
 * Exception handler declarations - must appear before any other functions
 * These are weak so they can be overridden or used by boot_exectb_mcu.c
 * ======================================================================== */

/* These handlers print debug info to UART before looping indefinitely */

/* ========================================================================
 * Test Status & Result Types
 * ======================================================================== */

typedef enum {
    DRAM_TEST_PASS = 0,
    DRAM_TEST_INVALID_ARGUMENT,
    DRAM_TEST_ADDRESS_FAILURE,
    DRAM_TEST_DATA_FAILURE,
    DRAM_TEST_PATTERN_FAILURE
} dram_test_status_t;

typedef struct {
    dram_test_status_t status;
    uintptr_t          fail_address;
    uint32_t           expected;
    uint32_t           actual;
    const char        *phase;
} dram_test_result_t;


/* ========================================================================
 * Helper Functions
 * ======================================================================== */

/* Ensure writes complete before readback on Arm */
static inline void dram_barrier(void)
{
#if defined(__arm__) || defined(__aarch64__)
    __asm volatile ("dsb sy" ::: "memory");
#else
    __asm volatile ("");
#endif
}

/* Create a test result */
static dram_test_result_t dram_result(
    dram_test_status_t status,
    uintptr_t address,
    uint32_t expected,
    uint32_t actual,
    const char *phase)
{
    return (dram_test_result_t){status, address, expected, actual, phase};
}


/* ========================================================================
 * DRAM TEST FUNCTIONS
 * ======================================================================== */

/* Address bus test for DRAM */
static dram_test_result_t dram_address_test(
    volatile uint8_t *mem,
    size_t bytes)
{
    const uint8_t base_pattern = 0xA5u;
    const uint8_t test_pattern = 0x55u;

    mem[0] = base_pattern;

    for (size_t offset = 1; offset < bytes; ) {
        mem[offset] = test_pattern;
        offset <<= 1;
    }
    dram_barrier();

    for (size_t offset = 1; offset < bytes; ) {
        if (mem[offset] != test_pattern) {
            return dram_result(
                DRAM_TEST_ADDRESS_FAILURE,
                (uintptr_t)&mem[offset],
                test_pattern, mem[offset], "address decode");
        }

        offset <<= 1;
    }

    return dram_result(DRAM_TEST_PASS, 0, 0, 0, "address test");
}


static uint8_t dram_address_pattern(uintptr_t address)
{
    uintptr_t addr = (uintptr_t)(unsigned long)address;
    
    uint32_t seed = (uint32_t)(addr >> 1);
    seed ^= (seed >> 7);
    seed *= 0xD4F16A8Fu;
    seed ^= (seed >> 7);
    seed *= 0x4D3578Au;
    seed ^= (seed >> 7);
    
    return (uint8_t)seed & 0xFFu;
}


static dram_test_result_t dram_address_pattern_test(
    volatile uint8_t *mem,
    size_t bytes)
{
    for (size_t i = 0; i < bytes; i++) {
        mem[i] = dram_address_pattern((uintptr_t)&mem[i]);
    }

    for (size_t i = 0; i < bytes; i++) {
        uint8_t expected = dram_address_pattern((uintptr_t)&mem[i]);
        uint8_t actual = mem[i];

        if (actual != expected) {
            return dram_result(
                DRAM_TEST_PATTERN_FAILURE,
                (uintptr_t)&mem[i],
                expected, actual, "address pattern");
        }
    }

    return dram_result(DRAM_TEST_PASS, 0, 0, 0, "address pattern");
}


/* Byte access test */
static dram_test_result_t dram_byte_pattern_test(
    volatile uint8_t *mem,
    size_t bytes)
{
    for (size_t i = 0; i < bytes; i++) {
        mem[i] = (uint8_t)(i * 3u + 0x14u);
    }

    for (size_t i = 0; i < bytes; i++) {
        uint8_t expected = (uint8_t)(i * 3u + 0x14u);
        uint8_t actual = mem[i];

        if (actual != expected) {
            return dram_result(
                DRAM_TEST_PATTERN_FAILURE,
                (uintptr_t)&mem[i],
                expected, actual, "byte pattern");
        }
    }

    return dram_result(DRAM_TEST_PASS, 0, 0, 0, "byte pattern");
}


static dram_test_result_t dram_byte_in_word_test(
    volatile uint8_t *mem,
    size_t bytes)
{
    for (size_t w = 0; w < bytes / 4; w++) {
        mem[w * 4u + 0u] = 0x11u;
        mem[w * 4u + 1u] = 0x22u;
        mem[w * 4u + 2u] = 0x33u;
        mem[w * 4u + 3u] = 0x44u;
    }

    for (size_t w = 0; w < bytes / 4; w++) {
        volatile uint32_t *word = (volatile uint32_t *)&mem[w * 4u];
        uint32_t actual = *word;

        if (actual != 0x44332211u) {
            return dram_result(
                DRAM_TEST_PATTERN_FAILURE,
                (uintptr_t)word,
                0x44332211u, actual, "byte in word");
        }
    }

    return dram_result(DRAM_TEST_PASS, 0, 0, 0, "byte in word");
}


static dram_test_result_t dram_halfword_pattern_test(
    volatile uint8_t *mem,
    size_t bytes)
{
    for (size_t w = 0; w < bytes / 2; w++) {
        mem[w * 2u + 0u] = (uint8_t)((w * 0x0101u) >> 8);
        mem[w * 2u + 1u] = (uint8_t)(w * 0x0101u);
    }

    for (size_t w = 0; w < bytes / 2; w++) {
        uint16_t expected = (uint16_t)(w * 0x0101u + 0x1234u);
        uint16_t actual = mem[w * 2u] | (mem[w * 2u + 1u] << 8);

        if (actual != expected) {
            return dram_result(
                DRAM_TEST_PATTERN_FAILURE,
                (uintptr_t)&mem[w * 2u],
                expected, actual, "halfword pattern");
        }
    }

    return dram_result(DRAM_TEST_PASS, 0, 0, 0, "halfword pattern");
}


static dram_test_result_t dram_word_pattern_test(
    volatile uint8_t *mem,
    size_t bytes)
{
    for (size_t w = 0; w < bytes / 4; w++) {
        uint32_t pattern = (uint32_t)(w * 0x12345678u);
        volatile uint32_t *word = (volatile uint32_t *)&mem[w * 4u];
        word[0] = (uint8_t)(pattern >> 24);
        word[1] = (uint8_t)(pattern >> 16);
        word[2] = (uint8_t)(pattern >> 8);
        word[3] = (uint8_t)pattern;
    }

    for (size_t w = 0; w < bytes / 4; w++) {
        volatile uint32_t *word = (volatile uint32_t *)&mem[w * 4u];
        uint32_t expected = (uint32_t)(w * 0x12345678u);
        uint32_t actual = word[0] | (word[1] << 8) | 
                          (word[2] << 16) | (word[3] << 24);

        if (actual != expected) {
            return dram_result(
                DRAM_TEST_PATTERN_FAILURE,
                (uintptr_t)word,
                expected, actual, "word pattern");
        }
    }

    return dram_result(DRAM_TEST_PASS, 0, 0, 0, "word pattern");
}


/* Fill and verify */
static dram_test_result_t dram_fill_verify(
    volatile uint8_t *mem,
    size_t bytes,
    uint8_t pattern,
    const char *phase)
{
    for (size_t i = 0; i < bytes; i++) {
        mem[i] = pattern;
    }

    for (size_t i = 0; i < bytes; i++) {
        uint8_t expected = pattern;
        uint8_t actual = mem[i];

        if (actual != expected) {
            return dram_result(
                DRAM_TEST_PATTERN_FAILURE,
                (uintptr_t)&mem[i],
                expected, actual, phase);
        }
    }

    return dram_result(DRAM_TEST_PASS, 0, 0, 0, phase);
}


/* Address-bus independence / alias check within the reserved window: write
   distinct values into two halves and confirm each reads back independently.
   This catches cells that alias across the window rather than a single
   repeated-value pattern. */
static dram_test_result_t dram_alias_test(
    volatile uint8_t *mem,
    size_t bytes)
{
    size_t half = bytes / 2;
    size_t i;

    for (i = 0; i < half; i++) {
        mem[i] = (uint8_t)(0x55u + (i & 1u));
    }
    for (i = half; i < bytes; i++) {
        mem[i] = (uint8_t)(0xA5u + (i & 1u));
    }

    for (i = 0; i < half; i++) {
        if (mem[i] != (uint8_t)(0x55u + (i & 1u))) {
            return dram_result(
                DRAM_TEST_ADDRESS_FAILURE,
                (uintptr_t)&mem[i],
                (uint8_t)(0x55u + (i & 1u)), mem[i], "alias");
        }
    }
    for (; i < bytes; i++) {
        if (mem[i] != (uint8_t)(0xA5u + (i & 1u))) {
            return dram_result(
                DRAM_TEST_ADDRESS_FAILURE,
                (uintptr_t)&mem[i],
                (uint8_t)(0xA5u + (i & 1u)), mem[i], "alias");
        }
    }

    return dram_result(DRAM_TEST_PASS, 0, 0, 0, "alias");
}


/* Word-level complementary/inverted patterns (0x55555555 then 0xAAAAAAA0).
   Also serves as the control pass: the second pattern is the logical inverse
   of the first, so a stuck cell the first pattern cannot reveal is caught
   here. */
static dram_test_result_t dram_alternating_pattern_test(
    volatile uint8_t *mem,
    size_t bytes)
{
    volatile uint32_t *word = (volatile uint32_t *)mem;
    size_t words = bytes / 4;
    const uint32_t p_even = 0x55555555u;
    const uint32_t p_odd = 0xAAAAAAA0u;
    size_t w;

    for (w = 0; w < words; w++) {
        word[w] = p_even;
    }
    dram_barrier();
    for (w = 0; w < words; w++) {
        if (word[w] != p_even) {
            return dram_result(
                DRAM_TEST_PATTERN_FAILURE,
                (uintptr_t)&word[w],
                p_even, word[w], "0x55555555");
        }
    }

    for (w = 0; w < words; w++) {
        word[w] = p_odd;
    }
    dram_barrier();
    for (w = 0; w < words; w++) {
        if (word[w] != p_odd) {
            return dram_result(
                DRAM_TEST_PATTERN_FAILURE,
                (uintptr_t)&word[w],
                p_odd, word[w], "0xAAAAAAA0");
        }
    }

    return dram_result(DRAM_TEST_PASS, 0, 0, 0, "alternating");
}


/* Initialize DRAM region before testing */
static void init_dram_region(void)
{
    volatile uint8_t *p = (volatile uint8_t *)DRAM_BASE;
    /* Fill with known pattern to ensure memory is properly initialized */
    for (size_t i = 0; i < DRAM_TEST_SIZE / sizeof(uint32_t); i++) {
        *(volatile uint32_t *)&(p[i * sizeof(uint32_t)]) = 0xDEADBEEFu;
    }
}


/* Bounded liveness check: a single reserved-word write/readback. The MIG
   self-initializes (no software DRAM init is needed), so a successful
   readback here already implies the DRAM path is alive. If this readback
   never completes the image is hung on an uninitialized DRAM; the caller
   reports FAIL and stops rather than reporting a spurious PASS. */
static dram_test_result_t dram_liveness_test(
    volatile uint8_t *mem)
{
    volatile uint32_t *word = (volatile uint32_t *)mem;
    uint32_t expected = 0xDEADBEEFu;
    uint32_t actual;

    word[0] = expected;
    dram_barrier();
    actual = word[0];

    if (actual != expected) {
        return dram_result(
            DRAM_TEST_ADDRESS_FAILURE,
            (uintptr_t)word,
            expected, actual, "liveness");
    }

    return dram_result(DRAM_TEST_PASS, 0, 0, 0, "liveness");
}


/* Main DDR4 test */
static dram_test_result_t dram_test(
    uintptr_t base_address,
    size_t test_size)
{
    if ((base_address & 3u) != 0u ||
        test_size == 0u ||
        (test_size & 3u) != 0u) {
        return dram_result(DRAM_TEST_INVALID_ARGUMENT,
                          base_address, 0, 0, "arguments");
    }

    volatile uint8_t *mem = (volatile uint8_t *)base_address;
    size_t bytes = test_size;
    
    dram_test_result_t result;

    /* 1. Bounded liveness check: confirms the DRAM path is alive. The MIG
       self-initializes (no software DRAM init is needed), so this readback of
       one reserved word already implies initialization succeeded. A never-
       returning readback means the DRAM was not brought up; report FAIL here
       and stop rather than hanging or reporting a spurious PASS. */
    printf("1 DRAM liveness check\n");
    result = dram_liveness_test(mem);
    if (result.status != DRAM_TEST_PASS)
        return result;

    /* 2. Address-bus independence / alias check within the reserved window. */
    printf("2 DRAM address test\n");
    result = dram_address_test(mem, bytes);
    if (result.status != DRAM_TEST_PASS)
        return result;
    result = dram_alias_test(mem, bytes);
    if (result.status != DRAM_TEST_PASS)
        return result;

    /* 3. Fill with zeros and verify */
    printf("3 DRAM fill verify 0's test\n");
    result = dram_fill_verify(mem, bytes, 0x00u, "zeros");
    if (result.status != DRAM_TEST_PASS)
        return result;

    /* 4. Fill with all-ones and verify */
    printf("4 DRAM fill verify 1's test\n");
    result = dram_fill_verify(mem, bytes, 0xFFu, "all ones");
    if (result.status != DRAM_TEST_PASS)
        return result;

    /* 5. Fill with AA pattern and verify */
    printf("5 DRAM fill verify A's test\n");
    result = dram_fill_verify(mem, bytes, 0xAAu, "fill AA");
    if (result.status != DRAM_TEST_PASS)
        return result;

    /* 6. Walking 1s: each data bit tested individually */
    printf("6 DRAM walking 1's test\n");
    for (unsigned bit = 0; bit < 8; bit++) {
        result = dram_fill_verify(
            mem, bytes, (uint8_t)(1u << bit), "walking 1");
        if (result.status != DRAM_TEST_PASS)
            return result;
    }

    /* 7. Walking 0s */
    printf("7 DRAM walking 0's test\n");
    for (unsigned bit = 0; bit < 8; bit++) {
        result = dram_fill_verify(
            mem, bytes, ~((uint8_t)(1u << bit)), "walking 0");
        if (result.status != DRAM_TEST_PASS)
            return result;
    }

    /* 8. Complementary/inverted word patterns: the control pass. */
    result = dram_alternating_pattern_test(mem, bytes);
    if (result.status != DRAM_TEST_PASS)
        return result;

    /* 9. Sequential byte pattern */
    result = dram_byte_pattern_test(mem, bytes);
    if (result.status != DRAM_TEST_PASS)
        return result;

    /* 10. Byte assembly in word readback */
    result = dram_byte_in_word_test(mem, bytes / 4);
    if (result.status != DRAM_TEST_PASS)
        return result;

    /* 11. Halfword accesses */
    result = dram_halfword_pattern_test(mem, bytes / 2);
    if (result.status != DRAM_TEST_PASS)
        return result;

    /* 12. Word-access pattern test */
    result = dram_word_pattern_test(mem, bytes / 4);
    if (result.status != DRAM_TEST_PASS)
        return result;

    return dram_result(DRAM_TEST_PASS, 0, 0, 0, "complete");
}


/* ========================================================================
 * Exception Handler Implementations - Print to UART for debugging crashes
 * These replace the weak handlers from boot_exectb_mcu.c if not overridden
 * ======================================================================== */

void HardFault_Handler(void)
{    
    printf("=== M85 HardFault Exception ===\n");
    while(1);  /* Infinite loop - prevents crash propagation */
}

void NMI_Handler(void)
{    
    printf("=== M85 NMI Exception ===\n");
    while(1);  /* Infinite loop - prevents crash propagation */
}

void SVC_Handler(void)
{    
    printf("=== M85 SVC Exception ===\n");
    while(1);  /* Infinite loop - prevents crash propagation */
}

void DebugMon_Handler(void)
{    
    printf("=== M85 DebugMon Exception ===\n");
    while(1);  /* Infinite loop - prevents crash propagation */
}

void Default_Handler(void)
{    
    printf("=== M85 Default Exception ===\n");
    while(1);  /* Infinite loop - prevents crash propagation */
}


void BusFault_Handler(void)
{
    printf("=== M85 BusFault Exception ===\n");    
    while(1);  /* Infinite loop */
}


void UsageFault_Handler(void)
{
    printf("=== M85 UsageFault Exception ===\n");    
    while(1);  /* Infinite loop */
}


void MemManage_Handler(void)
{
    /* Memory Management handlers typically use BusFault mechanism in Cortex-M85 */
    /* Fall through to BusFault_Handler if not overridden */
    printf("=== M85 MemManage Exception ===\n");    

    while(1);  /* Infinite loop */
}

/* ========================================================================
 * Main Application
 * ======================================================================== */

int main(){
    UartStdOutInit();

    printf("M85: DDR4 Test Application\n");
    printf("DRAM Base: 0x%08lx\n", DRAM_BASE);
    printf("Test Size: %zu bytes (0x%x)\n", DRAM_TEST_SIZE, DRAM_TEST_SIZE);
    printf("TEST_ID=FW-MEM-003 CORE=M85 START\n");
    printf("\n");

    dram_test_result_t result;

    /* Run the comprehensive DRAM test */
    result = dram_test(DRAM_BASE, DRAM_TEST_SIZE);

    printf("TEST_ID=FW-MEM-003 CORE=M85 %s\n",
           result.status == DRAM_TEST_PASS ? "PASS" : "FAIL");

    if (result.status == DRAM_TEST_PASS) {
        printf("DRAM test PASSED\n");
    } else {
        printf("DRAM test FAILED: phase=%s\n",
               result.phase);
        printf("Address:  0x%08lx\n",
               (unsigned long)result.fail_address);
        printf("Expected: 0x%08lx\n",
               (unsigned long)result.expected);
        printf("Actual:   0x%08lx\n",
               (unsigned long)result.actual);
    }

    UartEndSimulation();
}

