#ifndef WARM_BOOT_COMMON_H
#define WARM_BOOT_COMMON_H

#include <stddef.h>
#include <stdint.h>

#include "mhu.h"

#define WARM_BOOT_TIMEOUT_CYCLES 100000000u
#define WARM_BOOT_SPIN_LIMIT     50000000u
#define WARM_BOOT_UART_DRAIN     1000000u

#define WARM_BOOT_M85_READY       (1u << 0)
#define WARM_BOOT_M85_DATA_OK     (1u << 1)
#define WARM_BOOT_M85_ACK         (1u << 2)
#define WARM_BOOT_R5_GEN1         (1u << 3)
#define WARM_BOOT_R5_GEN2         (1u << 4)
#define WARM_BOOT_R5_FINAL_PASS   (1u << 5)
#define WARM_BOOT_R5_FINAL_FAIL   (1u << 6)

#define WARM_BOOT_M85_STATUS_MASK \
    (WARM_BOOT_M85_READY | WARM_BOOT_M85_DATA_OK | WARM_BOOT_M85_ACK)
#define WARM_BOOT_R5_STATUS_MASK \
    (WARM_BOOT_R5_GEN1 | WARM_BOOT_R5_GEN2 | \
     WARM_BOOT_R5_FINAL_PASS | WARM_BOOT_R5_FINAL_FAIL)

static uint32_t warm_boot_cycles(void);

static int warm_boot_wait_bits(volatile const uint32_t *reg, uint32_t mask,
                               int cycles_ok)
{
    uint32_t start = warm_boot_cycles();

    for (volatile uint32_t spins = 0u; spins < WARM_BOOT_SPIN_LIMIT; ++spins) {
        if ((*reg & mask) == mask)
            return 1;
        if (cycles_ok &&
            (uint32_t)(warm_boot_cycles() - start) >=
                WARM_BOOT_TIMEOUT_CYCLES)
            return 0;
    }

    return 0;
}

static inline int warm_boot_wait_any(volatile const uint32_t *reg,
                                     uint32_t mask, int cycles_ok)
{
    uint32_t start = warm_boot_cycles();

    for (volatile uint32_t spins = 0u; spins < WARM_BOOT_SPIN_LIMIT; ++spins) {
        if ((*reg & mask) != 0u)
            return 1;
        if (cycles_ok &&
            (uint32_t)(warm_boot_cycles() - start) >=
                WARM_BOOT_TIMEOUT_CYCLES)
            return 0;
    }

    return 0;
}

static int warm_boot_image_ok(uintptr_t entry, uintptr_t code_base,
                              size_t code_size,
                              volatile uint32_t *payload,
                              const uint32_t *expected_payload,
                              size_t payload_words,
                              volatile uint32_t *write_probe,
                              uint32_t initial_probe,
                              uintptr_t data_base, size_t data_size)
{
    uintptr_t code_address = entry & ~(uintptr_t)1u;
    int data_ok = 1;

    for (size_t i = 0u; i < payload_words; ++i)
        data_ok = data_ok && payload[i] == expected_payload[i];

    data_ok = data_ok && *write_probe == initial_probe;
    *write_probe = ~initial_probe;
    data_ok = data_ok && *write_probe == ~initial_probe;
    *write_probe = initial_probe;

    return code_address >= code_base &&
           code_address - code_base < code_size &&
           (uintptr_t)payload >= data_base &&
           payload_words * sizeof(*payload) <= data_size &&
           (uintptr_t)payload - data_base <=
               data_size - payload_words * sizeof(*payload) &&
           (uintptr_t)write_probe >= data_base &&
           sizeof(*write_probe) <= data_size &&
           (uintptr_t)write_probe - data_base <=
               data_size - sizeof(*write_probe) &&
           data_ok;
}

static void warm_boot_uart_drain(void)
{
    for (volatile uint32_t spins = 0u; spins < WARM_BOOT_UART_DRAIN; ++spins)
        __asm volatile("nop");
}

#endif
