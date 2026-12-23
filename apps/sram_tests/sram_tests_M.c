#include "millisoc_platform_m.h"
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

typedef enum {
    SRAM_TEST_PASS = 0,
    SRAM_TEST_INVALID_ARGUMENT,
    SRAM_TEST_ADDRESS_FAILURE,
    SRAM_TEST_DATA_FAILURE,
    SRAM_TEST_PATTERN_FAILURE
} sram_test_status_t;

typedef struct {
    sram_test_status_t status;
    uintptr_t          fail_address;
    uint32_t           expected;
    uint32_t           actual;
    const char        *phase;
} sram_test_result_t;


static inline void sram_test_barrier(void);
static sram_test_result_t sram_result(
    sram_test_status_t status,
    uintptr_t address,
    uint32_t expected,
    uint32_t actual,
    const char *phase);
static sram_test_result_t sram_fill_verify(
    volatile uint32_t *mem,
    size_t words,
    uint32_t pattern,
    const char *phase);
static sram_test_result_t sram_address_test(
    volatile uint32_t *mem,
    size_t words);
static uint32_t sram_address_pattern(uintptr_t address);
static sram_test_result_t sram_address_pattern_test(
    volatile uint32_t *mem,
    size_t words);
static sram_test_result_t sram_byte_pattern_test(
    volatile uint8_t *mem,
    size_t bytes);
static sram_test_result_t sram_byte_in_word_test(
    volatile uint8_t *mem,
    size_t words);
static sram_test_result_t sram_halfword_pattern_test(
    volatile uint16_t *mem,
    size_t halfwords);
sram_test_result_t sram_test(
    uintptr_t base_address,
    size_t test_size);

#define TEST_SIZE 0x1000
#define TEST_OFFSET 0x1000

/* Diagnostic fault trap: an M85 access to a window the bitstream does not
 * decode raises a BusFault and would otherwise hang silently.  The alias
 * probe below writes at SRAM_BASE + k*SHARED_SRAM_SIZE; if the fabric decode
 * is narrower than expected, this prints the fault status instead of locking
 * up, localising the hole to the exact probe. */
__attribute__((used)) void HardFault_Handler(void)
{
    printf("M85: HARD FAULT CFSR=0x%08lx HFSR=0x%08lx BFAR=0x%08lx "
           "MMAR=0x%08lx\n",
           (unsigned long)SCB->CFSR, (unsigned long)SCB->HFSR,
           (unsigned long)SCB->BFAR, (unsigned long)SCB->MMFAR);
    while (1) {
        __asm volatile("WFI");
    }
}

/*
 * FW-LLM-001 Phase 0.4: resolve the shared-SRAM capacity question against the
 * loaded bitstream.  models/README.md claimed 64 KiB; both sys_memory_map.h
 * headers say SHARED_SRAM_SIZE = 0x20000 (128 KiB); the RTL
 * (millisoc_sram_wrapper.sv) instantiates SRAM #(.ADDR_WIDTH(17)) -> 2^17 =
 * 128 KiB of real storage behind a 20-bit (1 MiB) controller window whose top
 * three address bits are dropped (alias at 128 KiB).  This probe verifies that
 * on hardware:
 *
 *   A) Address-dependent pattern test across the full SHARED_SRAM_SIZE.  Any
 *      mirror/wrap below 128 KiB appears as a mismatch, so PASS proves every
 *      byte of the declared region is independently addressable.
 *   B) Empirical alias probe: write a unique sentinel at
 *      SRAM_BASE + k*SHARED_SRAM_SIZE (k = 1..7, the 1 MiB window) and watch
 *      SRAM_BASE+0.  The first k whose sentinel lands at the base measures the
 *      wrap (k*128 KiB).  Each write is printed before the access, so a bus
 *      fault or hang localises to the exact probe offset.
 */
static void sram_capacity_probe(void)
{
    volatile uint32_t *mem = (volatile uint32_t *)SRAM_BASE;
    size_t words = SHARED_SRAM_SIZE / sizeof(uint32_t);

    /* A: full declared region, address-dependent pattern */
    sram_test_result_t result = sram_address_pattern_test(mem, words);

    if (result.status != SRAM_TEST_PASS) {
        printf("M85: [capacity] %lu KiB address-pattern test ... FAIL "
               "(phase=%s, addr=0x%08lx, expected=0x%08lx, "
               "actual=0x%08lx)\n",
               (unsigned long)(SHARED_SRAM_SIZE >> 10),
               result.phase, (unsigned long)result.fail_address,
               (unsigned long)result.expected,
               (unsigned long)result.actual);
        return;
    }
    printf("M85: [capacity] %lu KiB address-pattern test ... PASS "
           "(every byte independently addressable)\n",
           (unsigned long)(SHARED_SRAM_SIZE >> 10));

    /* B: empirical alias probe */
    volatile uint32_t *base0 = (volatile uint32_t *)SRAM_BASE;
    int first_alias_k = 0;

    for (unsigned k = 1; k <= 7; k++) {
        uintptr_t probe_addr =
            SRAM_BASE + (uintptr_t)k * SHARED_SRAM_SIZE;
        uint32_t sentinel = 0xC0DE0000u | k;

        printf("M85: [alias] writing 0x%08lx to 0x%08lx ... ",
               (unsigned long)sentinel, (unsigned long)probe_addr);

        volatile uint32_t *probe = (volatile uint32_t *)probe_addr;

        *probe = sentinel;
        sram_test_barrier();

        uint32_t got = *base0;

        if (got == sentinel) {
            printf("-> ALIASES SRAM_BASE+0\n");
            if (first_alias_k == 0)
                first_alias_k = (int)k;
        } else {
            printf("-> independent (SRAM_BASE+0 = 0x%08lx)\n",
                   (unsigned long)got);
        }
    }

    if (first_alias_k != 0) {
        printf("M85: [capacity] SUMMARY: wrap at %lu KiB (first aliasing "
               "probe k=%d); usable shared SRAM = %lu KiB, matching "
               "SHARED_SRAM_SIZE\n",
               (unsigned long)(first_alias_k * (SHARED_SRAM_SIZE >> 10)),
               first_alias_k,
               (unsigned long)(SHARED_SRAM_SIZE >> 10));
    } else {
        printf("M85: [capacity] SUMMARY: no alias at any probe (k=1..7); "
               "SRAM appears >= 1 MiB - investigate\n");
    }
}

int main(){
    UartStdOutInit();

    printf("M85: MilliSoC SRAM Tests\n");

    sram_test_result_t result;

    result = sram_test(SRAM_BASE, TEST_SIZE);

    if (result.status == SRAM_TEST_PASS) {
        printf("SRAM test PASSED\n");
    } else {
        printf("SRAM test FAILED: phase=%s\n",
               result.phase);
        printf("Address:  0x%08lx\n",
               (unsigned long)result.fail_address);
        printf("Expected: 0x%08lx\n",
               (unsigned long)result.expected);
        printf("Actual:   0x%08lx\n",
               (unsigned long)result.actual);
    }

    sram_capacity_probe();

    UartEndSimulation();
}



/* Ensure writes complete before beginning readback on Arm. */
static inline void sram_test_barrier(void)
{
#if defined(__arm__) || defined(__aarch64__)
    __asm volatile ("dsb sy" ::: "memory");
#else
    __asm volatile ("" ::: "memory");
#endif
}

static sram_test_result_t sram_result(
    sram_test_status_t status,
    uintptr_t address,
    uint32_t expected,
    uint32_t actual,
    const char *phase)
{
    sram_test_result_t result = {
        status, address, expected, actual, phase
    };
    return result;
}

/* Write and verify a constant value throughout the SRAM region. */
static sram_test_result_t sram_fill_verify(
    volatile uint32_t *mem,
    size_t words,
    uint32_t pattern,
    const char *phase)
{
    for (size_t i = 0; i < words; i++) {
        mem[i] = pattern;
    }

    sram_test_barrier();

    for (size_t i = 0; i < words; i++) {
        uint32_t actual = mem[i];

        if (actual != pattern) {
            return sram_result(
                SRAM_TEST_PATTERN_FAILURE,
                (uintptr_t)&mem[i],
                pattern, actual, phase);
        }
    }

    return sram_result(SRAM_TEST_PASS, 0, 0, 0, phase);
}

/*
 * Address bus test.
 * Uses the first word as a reference and tests each power-of-two
 * word offset. The test region must be exclusively owned.
 */
static sram_test_result_t sram_address_test(
    volatile uint32_t *mem,
    size_t words)
{
    const uint32_t base_pattern = 0xAAAAAAAAu;
    const uint32_t test_pattern = 0x55555555u;

    mem[0] = base_pattern;

    for (size_t offset = 1; offset < words; ) {
        mem[offset] = test_pattern;
        offset <<= 1;
    }

    sram_test_barrier();

    if (mem[0] != base_pattern) {
        return sram_result(
            SRAM_TEST_ADDRESS_FAILURE,
            (uintptr_t)&mem[0],
            base_pattern, mem[0], "address alias");
    }

    for (size_t offset = 1; offset < words; ) {
        if (mem[offset] != test_pattern) {
            return sram_result(
                SRAM_TEST_ADDRESS_FAILURE,
                (uintptr_t)&mem[offset],
                test_pattern, mem[offset], "address decode");
        }

        offset <<= 1;
    }

    return sram_result(SRAM_TEST_PASS, 0, 0, 0, "address test");
}

/* Address-dependent pattern to expose mirrored or misplaced words. */
static uint32_t sram_address_pattern(uintptr_t address)
{
    uint32_t x = (uint32_t)(address >> 2);

    x ^= x >> 16;
    x *= 0x45D9F3Bu;
    x ^= x >> 16;
    x *= 0x45D9F3Bu;
    x ^= x >> 16;

    return x;
}

static sram_test_result_t sram_address_pattern_test(
    volatile uint32_t *mem,
    size_t words)
{
    for (size_t i = 0; i < words; i++) {
        mem[i] = sram_address_pattern((uintptr_t)&mem[i]);
    }

    sram_test_barrier();

    for (size_t i = 0; i < words; i++) {
        uint32_t expected =
            sram_address_pattern((uintptr_t)&mem[i]);
        uint32_t actual = mem[i];

        if (actual != expected) {
            return sram_result(
                SRAM_TEST_PATTERN_FAILURE,
                (uintptr_t)&mem[i],
                expected, actual, "address pattern");
        }
    }

    return sram_result(
        SRAM_TEST_PASS, 0, 0, 0, "address pattern");
}

/*
 * Byte (8-bit) access tests.
 *
 * The 32-bit tests above cannot see a byte-lane problem: if the SRAM only
 * commits one byte per 8-byte beat, every 32-bit word write still reads back
 * correctly as long as it is 32-bit aligned.  These tests write and read every
 * byte individually, then build words out of byte stores and read them back as
 * words, which catches dropped or mis-laned byte writes.
 */
static sram_test_result_t sram_byte_pattern_test(
    volatile uint8_t *mem,
    size_t bytes)
{
    for (size_t i = 0; i < bytes; i++) {
        mem[i] = (uint8_t)(i * 7u + 0x5Au);
    }

    sram_test_barrier();

    for (size_t i = 0; i < bytes; i++) {
        uint8_t expected = (uint8_t)(i * 7u + 0x5Au);
        uint8_t actual = mem[i];

        if (actual != expected) {
            return sram_result(
                SRAM_TEST_PATTERN_FAILURE,
                (uintptr_t)&mem[i],
                expected, actual, "byte pattern");
        }
    }

    return sram_result(SRAM_TEST_PASS, 0, 0, 0, "byte pattern");
}

static sram_test_result_t sram_byte_in_word_test(
    volatile uint8_t *mem,
    size_t words)
{
    for (size_t w = 0; w < words; w++) {
        mem[w * 4u + 0u] = 0x11u;
        mem[w * 4u + 1u] = 0x22u;
        mem[w * 4u + 2u] = 0x33u;
        mem[w * 4u + 3u] = 0x44u;
    }

    sram_test_barrier();

    for (size_t w = 0; w < words; w++) {
        volatile uint32_t *word = (volatile uint32_t *)&mem[w * 4u];
        uint32_t actual = *word;

        if (actual != 0x44332211u) {
            return sram_result(
                SRAM_TEST_PATTERN_FAILURE,
                (uintptr_t)word,
                0x44332211u, actual, "byte in word");
        }
    }

    return sram_result(SRAM_TEST_PASS, 0, 0, 0, "byte in word");
}

static sram_test_result_t sram_halfword_pattern_test(
    volatile uint16_t *mem,
    size_t halfwords)
{
    for (size_t i = 0; i < halfwords; i++) {
        mem[i] = (uint16_t)(i * 0x0101u + 0x1234u);
    }

    sram_test_barrier();

    for (size_t i = 0; i < halfwords; i++) {
        uint16_t expected = (uint16_t)(i * 0x0101u + 0x1234u);
        uint16_t actual = mem[i];

        if (actual != expected) {
            return sram_result(
                SRAM_TEST_PATTERN_FAILURE,
                (uintptr_t)&mem[i],
                expected, actual, "halfword pattern");
        }
    }

    return sram_result(SRAM_TEST_PASS, 0, 0, 0, "halfword pattern");
}

/*
 * Main SRAM test.
 *
 * base_address: byte address of SRAM start
 * test_size:    number of bytes to test
 *
 * Requirements:
 * - Base address is 32-bit aligned.
 * - Test size is non-zero and a multiple of 4 bytes.
 * - The complete region is valid, writable SRAM.
 *
 * Returns the first failure, or SRAM_TEST_PASS.
 */
sram_test_result_t sram_test(
    uintptr_t base_address,
    size_t test_size)
{
    if ((base_address & 3u) != 0u ||
        test_size == 0u ||
        (test_size & 3u) != 0u ||
        test_size > UINTPTR_MAX - base_address) {
        return sram_result(
            SRAM_TEST_INVALID_ARGUMENT,
            base_address, 0, 0, "arguments");
    }

    volatile uint32_t *mem =
        (volatile uint32_t *)base_address;
    size_t words = test_size / sizeof(uint32_t);

    sram_test_result_t result;

    /* 1. Address bus / aliasing test */
    result = sram_address_test(mem, words);
    if (result.status != SRAM_TEST_PASS)
        return result;

    /* 2. Walking 1s: each data bit tested individually */
    for (unsigned bit = 0; bit < 32; bit++) {
        result = sram_fill_verify(
            mem, words, (uint32_t)1u << bit, "walking 1");
        if (result.status != SRAM_TEST_PASS)
            return result;
    }

    /* 3. Walking 0s */
    for (unsigned bit = 0; bit < 32; bit++) {
        result = sram_fill_verify(
            mem, words, ~((uint32_t)1u << bit), "walking 0");
        if (result.status != SRAM_TEST_PASS)
            return result;
    }

    /* 4. Alternating data patterns */
    result = sram_fill_verify(
        mem, words, 0xAAAAAAAAu, "alternating A");
    if (result.status != SRAM_TEST_PASS)
        return result;

    result = sram_fill_verify(
        mem, words, 0x55555555u, "alternating 5");
    if (result.status != SRAM_TEST_PASS)
        return result;

    /* 5. All-zero and all-one patterns */
    result = sram_fill_verify(
        mem, words, 0x00000000u, "all zero");
    if (result.status != SRAM_TEST_PASS)
        return result;

    result = sram_fill_verify(
        mem, words, 0xFFFFFFFFu, "all one");
    if (result.status != SRAM_TEST_PASS)
        return result;

    /* 6. Address-dependent data */
    result = sram_address_pattern_test(mem, words);
    if (result.status != SRAM_TEST_PASS)
        return result;

    /* 7. Byte accesses (aligned and unaligned) */
    result = sram_byte_pattern_test(
        (volatile uint8_t *)mem, test_size);
    if (result.status != SRAM_TEST_PASS)
        return result;

    /* 8. Words assembled from byte stores */
    result = sram_byte_in_word_test(
        (volatile uint8_t *)mem, words);
    if (result.status != SRAM_TEST_PASS)
        return result;

    /* 9. Halfword accesses */
    result = sram_halfword_pattern_test(
        (volatile uint16_t *)mem, test_size / sizeof(uint16_t));
    if (result.status != SRAM_TEST_PASS)
        return result;

    return sram_result(SRAM_TEST_PASS, 0, 0, 0, "complete");
}
