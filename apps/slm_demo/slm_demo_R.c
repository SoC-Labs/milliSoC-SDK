/*
 * milliSoC FW-LLM-001 Phase 1 companion (Cortex-R5 side)
 *
 * The SD->DRAM model-load pipeline runs entirely on the M85: only the M85 can
 * reach the SDIO controller (0x44002000), and the DDR4 window under test is
 * driven from the M85 side by this phase.  The R5 prints a marker and idles.
 * The M85 end-of-simulation byte ends the capture.
 */

#include "millisoc_platform_r.h"
#include <stdio.h>

int main(void)
{

	UartStdOutInit();

	printf("R5: MilliSoC SD -> DRAM model-load pipeline companion (idle)\n");

	UartEndSimulation();
}