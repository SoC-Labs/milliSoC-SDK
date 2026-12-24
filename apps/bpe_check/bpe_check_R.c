/*
 * milliSoC FW-LLM-001 Phase 4 companion (Cortex-R5 side)
 *
 * The BPE tokenizer cross-check runs entirely on the M85: only the M85 can
 * reach the SDIO controller (0x44002000), and the tokenizer tables are loaded
 * and exercised from the M85 side.  The R5 prints a marker and idles.
 * The M85 end-of-simulation byte ends the capture.
 */

#include "millisoc_platform_r.h"
#include <stdio.h>

int main(void)
{

	UartStdOutInit();

	printf("R5: MilliSoC BPE tokenizer cross-check companion (idle)\n");

	UartEndSimulation();
}