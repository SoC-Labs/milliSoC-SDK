/*
 * milliSoC SDIO FAT32 test companion (Cortex-R5 side)
 *
 * Only the M85 can reach the SDIO controller (0x44002000), so this core has
 * no part in the test: it prints a marker and idles.  The M85
 * end-of-simulation byte ends the capture.
 */

#include "millisoc_platform_r.h"
#include <stdio.h>

int main(void)
{

    UartStdOutInit();

    printf("R5: MilliSoC SDIO FAT32 test companion (idle)\n");


    UartEndSimulation();
}