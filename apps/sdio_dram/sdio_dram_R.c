/*
 * milliSoC FW-LLM-001 Phase 0.2 companion (Cortex-R5 side)
 *
 * Only the M85 can reach the SDIO controller (0x44002000) and the DDR4 window
 * under test, so this core has no part in the test: it prints a marker and
 * idles.  The M85 end-of-simulation byte ends the capture.
 */

#include "millisoc_platform_r.h"
#include <stdio.h>

int main(void)
{

    UartStdOutInit();

    printf("R5: MilliSoC SDIO-DMA -> DRAM test companion (idle)\n");

    UartEndSimulation();
}