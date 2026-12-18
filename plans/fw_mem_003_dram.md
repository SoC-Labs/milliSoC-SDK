# FW-MEM-003 — External DDR4 DRAM data path

> Testcase specification derived from the [firmware test plan](../../plans/firmware_test_plans.md).
> Apply the [global firmware verification procedure](./firmware_verification_procedure.md) for board setup, execution, result handling, and reporting.

**Purpose:** Verify the external DDR4 memory path decoded at `0x9000_0000`
through `0xAFFF_FFFF`. This covers the firmware-observable data path — that a
reserved window of DRAM accepts and returns the expected data through the AXI
interconnect — not the MIG/IP IP-core internals, which are not firmware-testable.

**Participants:** M85 (sole writer/reader of DRAM); R5 idles. **Priority:** P1.

## Scope

* **In scope (verified from firmware):** M85 write/read of a reserved DRAM
  window at `DRAM_BASE 0x9000_0000`; address/alias independence within the
  reserved window; deterministic patterns (fill, walking bits, sequential,
  byte-assembly, halfword, word).
* **Out of scope (not firmware-testable, keep in RTL/IP verification):** MIG
  controller registers, PHY timing/calibration, DQS/DQ training, refresh, self
  refresh, power management, ECC (if any), timing closure, and the MIG internal
  startup/auto-initialization sequence. These are handled by the MIG IP and are
  not exercised by software.

## Preconditions

1. The DDR design is built into the programmed bitstream and the MIG has
   completed its auto-initialization. Because the MIG performs its own startup
   (no software DRAM init is required), a valid core release from the boot ROM
   and a first successful DRAM read already imply the initialization succeeded.
   A read that never returns before timeout indicates a failed bring-up and is
   FAIL, not a skip.
2. A board profile confirms the DRAM window `0x9000_0000`–`0xAFFF_FFFF` is
   decoded and reserves a safe test range. The total usable capacity is recorded
   from the board profile, not claimed from the decoded window.
3. DRAM is mutually exclusive: only the M85 reads and writes the reserved test
   range for the duration of the run. The R5 companion must not touch DRAM and
   idles after a single banner (it shares the same address view from the R5
   side).

## Setup

* Prefer a dedicated test image whose DRAM range does not overlap code, vectors,
  stack, heap, or live data produced by another core. No production data must
  reside in the reserved window.
* Reserve a non-overlapping window well inside the decoded DRAM range; do not
  assume the full `0x9000_0000`–`0xAFFF_FFFF` window is usable without the board
  profile confirming capacity and any reserved regions.
* Record the exact firmware version/hash, bitstream hash, board profile
  revision, and reserved window before running.

## Procedure

1. On the M85, verify the DRAM window is alive with a bounded read/write of a
   single reserved word. If this readback never completes, report FAIL and stop:
   the DRAM was not initialized (should not happen with a MIG that self-bootstraps)
   or the interconnect route is broken.
2. Run address-independence and alias checks within the reserved window: write
   distinct values at two addresses, then read each back. Do not infer independence
   from a single repeated-value pattern. Report any alias that maps two reserved
   addresses to the same storage.
3. Fill and verify deterministic patterns across the reserved window in bounded
   chunks, verifying readback after each write:
   * all-zeros and all-ones (0x00000000 / 0xFFFFFFFF);
   * walking-ones and walking-zeros;
   * complementary bit patterns (e.g. 0xAAAAAAA0, 0x55555555);
   * sequential byte/halfword/word patterns.
   Use memory barriers (`dsb sy`) before readback on both cores if R5 observes
   the region.
4. Run a control pass with a different pattern or inverted sequence to catch
   stuck cells that a single pattern might miss.
5. Each core emits a uniquely identifiable start and exactly one terminal result
   on its UART using the verification-plan protocol:

   ```text
   TEST_ID=FW-MEM-003 CORE=M85 START
   TEST_ID=FW-MEM-003 CORE=M85 PASS   # or FAIL / BLOCKED
   ```

   The R5 companion prints one banner and idles; the M85 emits the terminal
   marker. A missing terminal marker or a timeout is FAIL.

## Checks and pass criteria

* Every reserved-window address readback matches its written value for every
  pattern; any mismatch reports core, address, expected/actual value, and
  pattern.
* Reserved-window alias check shows no two reserved addresses share storage.
* Every check runs within a bounded deadline; a timeout is FAIL.
* DRAM is left in a safe state (a final fill or the reserved window restored) if
  other images may use it.
* The terminal result is exactly one PASS/FAIL/BLOCKED marker per core; a BLOCKED
  result must name the unmet precondition (e.g. DRAM not initialized in this
  bitstream, or no reserved range in the board profile).

## Evidence

Reserved window and its size, firmware and bitstream hashes, board profile
revision, pattern list and any seed, barrier/maintenance sequence, failure
address/expected/actual and pattern, elapsed time, and the per-core terminal
markers.
