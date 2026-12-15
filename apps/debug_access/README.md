# debug_access — FW-DEBUG-001

This app checks that each core can read the CoreSight APBIC component IDs
through its system bus. The M85 also initializes a 32-byte, non-sensitive
signature block at shared SRAM address `0x30000100`, verifies its own writes,
and emits ITM markers while M85 ETM trace is enabled.

The M85 block is intended for read-only inspection through external DAP AP1
(AXI-AP to the NIC400 DEBUG port). Its expected words are printed on the M85
UART. The current R5 MPU map does not provide a shared-SRAM region, so the R5
does not write this target. The app makes no capacity or alias claim about
shared SRAM.

The RTL maps the external DAP as follows:

| AP | RTL target |
|---|---|
| AP0 | APB-AP to the CoreSight APBIC |
| AP1 | AXI-AP to the NIC400 DEBUG system port |
| AP2 | APB-AP to the Cortex-R5 external debug interface |
| AP3 | AHB-AP to the Cortex-M85 EPPB |

Firmware PASS markers cover only the CPU-side APBIC ID checks, local scratch
readback, and trace configuration registers. They do not prove external SWD or
JTAG access, DAP AP reads/writes, halt/resume/reset, or physical trace capture.
Those require an authorized host and board-side evidence. Only access
documented for the exact board profile should be attempted; this test does not
perform DAP writes or core-control operations.

The MPS3 wrapper routes DAP signals and the M85 trace clock, control, and four
data bits. A decodable trace capture still requires a supported external
instrument and is not inferred from the firmware marker.

## Build

```sh
make TESTNAME=debug_access all_ds6
```

For board execution, use the authorized DAP/trace setup documented for the
target FPGA profile. The `debug_access` app is already present in
`tools/run_fpga_regression.sh`; that script was not run during this change.
