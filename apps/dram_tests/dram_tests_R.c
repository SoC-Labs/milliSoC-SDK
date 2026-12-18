/*
 * milliSoC DRAM test companion (Cortex-R5 side)
 *
 * The M85 dram_tests app owns the external DRAM for the duration of the run
 * (0x90000000-0x9003FFFF from the M85 is 0x90000000-0x9003FFFF from the R5),
 * so this core must not touch the DRAM while that test runs. It only prints
 * a marker and idles; the M85 end-of-simulation byte ends the capture.
 */

#include "millisoc_platform_r.h"
#include <stdio.h>

int main(void)
{
    UartStdOutInit();

    printf("R5: DDR4 test companion (idle)\n");


    UartEndSimulation();
}
