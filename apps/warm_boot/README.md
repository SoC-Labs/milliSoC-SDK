# warm_boot — repeated boot after software system reset

Runs exactly two application generations from one programmed image. The R5
checks its startup image and TCM data, waits for the M85's independent startup
check, then requests one SYSCTRL software system reset. After the bootloader
has reloaded both images from QSPI and released the M85, the cores repeat the
bounded MHU handshake and verify that the recorded reset cause is
`SYSCTRL_RESET_CAUSE_SW_SYSTEM`.

The test uses no SRAM/TCM retention cookie and does not write or erase QSPI.
Payload signatures and core-specific build IDs identify the same image on both
generations. Each core reports a result for each generation; only the second
M85 generation sends the host end-of-test byte, so both UART captures remain
open across the reset.

## Preconditions and limits

* Run as an isolated board test after confirming that the programmed bitstream
  supports SYSCTRL software system reset and the ROM-to-QSPI boot path.
* Start from a known cold/POR, DAP, or other board-profile-approved initial
  reset whose cause is not `SW_SYSTEM`. This distinguishes the initial boot
  from the expected second generation; an initial `SW_SYSTEM` cause is
  ambiguous without a documented retention cookie.
* Keep both UART captures open before reset release. Do not stop on the first
  generation's `PASS` lines; the expected log contains one `GEN=1` and one
  `GEN=2` result from each core, followed by the final markers.
* If the second generation does not arrive before the runner timeout, recover
  the board using its approved reset procedure. A timeout is a failure.

## Build and run

```sh
make TESTNAME=warm_boot all_ds6
make run_hw TESTNAME=warm_boot
```

`run_hw` captures `uart_M85.log` and `uart_R5.log` until the M85 emits its
final end-of-test byte. Check the R5 log for bootloader QSPI preload and M85
release on both boots, and check both logs for one result per core in each
generation, the `SW_SYSTEM` cause on generation 2, and the final pass markers.
Hardware execution remains dependent on the target board profile and bitstream;
this source-level implementation has not itself been run on FPGA.
