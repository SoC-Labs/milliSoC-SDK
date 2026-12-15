# FW-DMA-001 — DMA channel transfers

`dma_tests` is a paired R5/M85 firmware test. The R5 exercises DMA channels 0
and 1; the M85 exercises channels 2 and 3, matching the SoC interrupt routing.
Each core configures only its assigned channels.

Each channel copies aligned 32-bit words between that core's private data
memory buffers. The test checks lengths of 1, 7, 8, 9, 15, 16, 17, and 64
words, including cache-line and configured DMA burst boundaries. It enables
done and error interrupts, checks the captured channel status, verifies every
copied word, and checks that the remainder of the destination buffer retains
its sentinel. Each channel wait is bounded.

The R5 uses cache clean/clean-invalidate operations around DMA-owned buffers.
The M85 startup configuration currently leaves its D-cache disabled. The DMA
register accesses use the secure channel register frames and the same
non-secure, non-cacheable transfer attributes used by the bootloader.

The test deliberately does not trigger an invalid-address bus error or abort a
transfer: the current platform documentation does not establish a safe
physical recovery path for those cases. A timeout or an unexpected DMA error
is reported as a failure. The firmware build can validate compilation only;
the board owner must confirm the DMA visibility of each core's private data
memory on the selected bitstream before running this test on FPGA.

Build both images and the combined flash image with:

```sh
make TESTNAME=dma_tests all_ds6
```

Each UART emits an independent `FW-DMA-001` result. The M85 waits eight
seconds before signaling end-of-capture so the R5 result can be collected.
Keep both UART captures open and require both per-core PASS results.
