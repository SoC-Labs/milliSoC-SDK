# FW-DMA-001 — DMA transfer, completion, error, and abort

> Testcase specification derived from the [firmware test plan](../../plans/firmware_test_plans.md).
> Apply the [global firmware verification procedure](./firmware_verification_procedure.md) for board setup, execution, result handling, and reporting.

**Purpose:** Verify DMA350 configuration and SoC-visible data movement,
completion IRQ, error reporting, and safe abort handling.

**Participants:** R5 tests channels 0–1 and M85 tests channels 2–3, matching
the current SoC completion-interrupt routing. Each core configures and verifies
only its assigned channels. **Priority:** P1.

**Procedure**

1. Use one bounded, private pair of source/destination buffers per core. The
   board owner must confirm that the selected bitstream exposes each core's
   private data-memory view to the DMA master before running the FPGA test.
   Do not substitute shared SRAM, QSPI, or DDR until the actual address views
   and access policy are confirmed.
2. On R5, test only channels 0 and 1; on M85, test only channels 2 and 3.
   Transfer aligned 32-bit words at lengths around the configured cache-line
   and DMA burst boundaries. Fill sources with sequence-dependent data,
   initialize destinations to a sentinel, and verify copied words and the
   untouched destination guard after completion.
3. Enable done and error interrupts only for the tested channels. Check the
   captured channel status, bounded interrupt delivery, cleared status, and
   independent destination readback. Apply cache maintenance for the R5's
   DMA-owned buffers.
4. Report unexpected DMA errors and wait timeouts as failures. Do not run
   invalid-address or abort cases on FPGA until register semantics, fabric
   behavior, and a board recovery path are documented; use RTL verification
   for unsafe negative cases.

**Checks and pass criteria**

* Every tested transfer has word-exact destination data; completion is not
  accepted without independent readback.
* Each core uses only its owned channel pair, and IRQ/status correspond to the
  correct channel and final outcome.
* All waits are bounded; unexpected error or timeout is not reported as
  success. Invalid-address and abort behavior remain unverified by this
  firmware test.
* No destination guard corruption or unexplained CPU stall occurs.

**Evidence:** Core and channel ownership, configuration, source/destination
views, length/alignment, status/IRQ, cache-maintenance sequence, data-check
result, and any timeout/error details.
