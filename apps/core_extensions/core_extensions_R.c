#include <stdio.h>

#include "millisoc_platform_r.h"

int main(void)
{
    UartStdOutInit();
    printf("TEST_ID=FW-CORE-001 CORE=R5 EXT=MVE STATUS=NOT_APPLICABLE\n");
    printf("TEST_ID=FW-CORE-001 CORE=R5 EXT=FPU STATUS=NOT_APPLICABLE "
           "REASON=FPU0_DISABLED\n");
    printf("R5 has no enabled optional execution extension in this RTL config\n");

    for (;;)
        __asm volatile("wfi");
}
