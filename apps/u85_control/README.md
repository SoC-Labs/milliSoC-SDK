# u85_control — Ethos-U85 control and throughput demo

The M85 is the host for the Ethos-U85 NPU. This app:

1. probes the NPU ID register and performs a soft reset,
2. configures the AXI limits, memory attributes, region mapping and
   `BASEP_ARRAY[0]`,
3. builds a command stream of memory-to-memory DMA operations in shared SRAM,
4. launches the stream repeatedly and verifies the copied data,
5. measures DMA descriptors/second from the NPU PMU cycle counter, with the
   M85 DWT cycle counter as a wall-clock cross-check.

No Vela toolchain or Ethos-U driver is required. The command stream is built by
hand from the encodings in the Ethos-U85 TRM (102685_0000_05_en).

This is a DMA-copy microbenchmark, not a MAC/compute benchmark. It does not
issue multiply-accumulate operations, so the configured 256 MACs are not
exercised and these results must not be compared with MAC/s or TOPS figures.
For a compute workload with verified model outputs and MAC/s/GOPS reporting,
run [`u85_model`](../u85_model/README.md) with
`make run_hw TESTNAME=u85_model APPEND_MODEL=1`.

## Build

```sh
make TESTNAME=u85_control
```

The flash image is `build/u85_control/u85_control.hex`. Both `<app>_M.c` and
`<app>_R.c` are required by the Makefile; the R5 image is only a companion that
prints one line and then idles.

### Run on hardware

With the DSTREAM connected and the UART terminals closed:

```sh
make run_hw TESTNAME=u85_control
```

This builds, flashes over DSTREAM (typically ~1 min), opens the M85 and R5 UARTs, and
streams the output until the M85 sends the end-of-simulation byte. It saves
`uart_M85.log`, `uart_R5.log` and `flash.log` in `build/u85_control/` and exits
non-zero if a `FAIL` line appears or the end marker never arrives.

Defaults are M85 `COM3`, R5 `COM7`, 250000 baud; override with
`M85_COM=COMx R5_COM=COMy UART_BAUD=<baud>`. Use `make flash_hw` to flash only
and `make uart_hw` to capture only. The helper is `tools/hw_run.py` and needs
`pyserial` in the interpreter named by `HW_PYTHON` (default `python`).

## Memory layout

The demo owns a 8 KiB window at `U85_SHARED_BASE` (default `SRAM_BASE`,
`0x30000000`):

| Offset   | Size     | Use                                  |
| -------- | -------- | ------------------------------------ |
| `0x0000` | `0x1000` | command stream                       |
| `0x1000` | `0x0800` | DMA source (32 × 64 B)               |
| `0x1800` | `0x0800` | DMA destination (32 × 64 B)          |

All DMA offsets in the command stream are relative to `BASEP_ARRAY[0]`, which is
programmed to `U85_SHARED_BASE`. `QBASE` points at `U85_SHARED_BASE + 0x0000`
and `QSIZE` is the generated stream length.

## Configuration

Override the defaults at the top of `u85_control_M.c`. The Makefile does not
forward arbitrary variables to the compiler, so to set one from the command line
add it to `ARM_CC_OPTIONS` (or `USER_DEFINE`) in the Makefile, for example
`-DU85_SHARED_BASE=0x30000000`.

| Macro               | Default        | Meaning                                      |
| ------------------- | -------------- | -------------------------------------------- |
| `U85_SHARED_BASE`   | `SRAM_BASE`    | Address the NPU sees the shared buffer at    |
| `U85_DMA_OPS`       | `32`           | DMA operations per command stream            |
| `U85_COPY_BYTES`    | `64`           | Bytes per DMA operation (1D transfer)        |
| `U85_RUNS`          | `100`          | Number of command-stream launches measured   |
| `U85_NPU_CLOCK_HZ`  | `30000000`     | NPU clock used to convert cycles to descriptors/s |
| `U85_HOST_CLOCK_HZ` | `30000000`     | M85 clock used for the DWT cross-check       |

Both defaults match the current FPGA bitstream, where the M85 and the U85 share
the 30 MHz system clock (settled 23 Dec). Note that `SystemFrequency` in
`system_exectb_mcu.c` is 50 MHz and is *not* the real rate on this FPGA, which
is why it is not used here.

The two clock values are assumptions. The NPU number is the meaningful one: the
`kdescriptors/s/GHz` figure is clock-independent.

## Expected output

```
M85: MilliSoC Ethos-U85 control demo
Shared window: 0x30000000 (8192 bytes)
U85 ID: 0x20007001 (arch 2.0, product 7) PASS
U85 soft reset PASS
Command stream: 664 bytes, 32 DMA ops x 64 bytes per run
U85 warm-up run PASS
U85 DMA runs: 100/100 PASS
DMA data verify PASS
U85 PMU cycles: 180526 total, 56.414 cycles/descriptor
U85 DMA descriptor efficiency: 17725.978 kdescriptors/s/GHz
M85 wall clock: 184926 cycles, 23115.750 us at 8 MHz
U85 DMA throughput: 0.138 Mdescriptors/s, 8.859 MB/s payload (wall clock)
U85 DMA throughput: 0.141 Mdescriptors/s at 8 MHz NPU clock
```

(The `8 MHz` clock figures in the sample above were printed by an older build
whose clock defaults matched the previous 8 MHz bitstream; on the current
30 MHz bitstream the same runs print `at 30 MHz` and the rates scale
accordingly. The `cycles/descriptor` and `kdescriptors/s/GHz` figures are
clock-independent and unchanged.)

How to read this:

* `cycles/descriptor` and `kdescriptors/s/GHz` come from the U85 PMU cycle
  counter and are independent of any clock assumption. This FPGA build takes
  about 56 NPU cycles per 64-byte DMA descriptor.
* The wall-clock descriptor rate and payload `MB/s` come from the M85 DWT
  cycle counter, which is the only absolute time reference. It is only correct
  if `U85_HOST_CLOCK_HZ` matches the real M85 clock. The rate includes
  host-side launch, polling and cache maintenance, so it is slightly lower than
  the NPU-busy-time rate. `MB/s` counts each copied payload byte once, not the
  combined read-plus-write traffic on the memory bus.
* The PMU and a paired DWT interval are used to estimate the NPU:M85 clock
  ratio. The app uses it to sanity-check `U85_NPU_CLOCK_HZ` and
  refuses to print a configured-clock rate when the two disagree by more than
  20%. In the sample above the ratio is consistent with the configured 8 MHz,
  so the `at 8 MHz NPU clock` line is printed.
  When the check fails, the app prints the implied NPU clock and a `WARNING`
  instead of that line, which means `U85_NPU_CLOCK_HZ` (or
  `U85_HOST_CLOCK_HZ`) is wrong.
* Throughput is reported only when every measured run passes; otherwise the
  operation count and elapsed time would not describe the same completed work.

On failure the app prints the final `STATUS`, `QREAD` and `QSIZE`, which is
usually enough to tell a bus fault from a command-parse error.

## Adapting to real hardware

* `U85_SHARED_BASE` must be an address the NPU can reach. If the NPU sees SRAM
  through a different alias than the M85, change it; `QBASE` and
  `BASEP_ARRAY[0]` both derive from it.
* The command stream and data use region 0, mapped by `QCONFIG`/`REGIONCFG` to
  `MEM_ATTR0`, which the demo programs as the SRAM AXI port
  (`U85_MEM_ATTR_SRAM`). If the shared buffer is behind the EXT port, point
  `MEM_ATTR0` at `U85_MEM_ATTR_EXT` (or map the regions to `MEM_ATTR2`).
* The demo performs `SCB_CleanDCache_by_Addr` / `SCB_InvalidateDCache_by_Addr`
  around every run when the build has a D-cache (`_DCACHE_PRESENT`). With the
  default build the caches are off, so those helpers compile to nothing.
* If the NPU does not answer at `U85_CFG_BASE` (`0x44032000`) the app reports
  `FAIL` on the ID check and stops before touching the rest of the register map.

## Replacing the workload with a Vela-generated command stream

`cmd_stream_build()` is the only workload-specific function. To run a real
network:

1. Generate a command stream with Vela for Ethos-U85 and place the blob at
   `U85_SHARED_BASE + U85_CMD_OFFSET` (embed it as a `const` array, or copy it
   from flash).
2. Set `u85_cmd_bytes` to the blob length instead of calling
   `cmd_stream_build()`, and remove the `fill_source()` / `verify_destination()`
   calls.
3. Program `BASEP_ARRAY[0..7]` to match the memory plan Vela used, and set
   `REGIONCFG`/`QCONFIG` to the `MEM_ATTR` indices that plan expects (Vela's
   defaults are `QCONFIG = 2` and `REGIONCFG = 3`, i.e. the EXT port).
4. Keep the `u85_run()` / PMU measurement loop unchanged.

The DMA workload here is one descriptor per `NPU_OP_DMA_START`, so the reported
rate is DMA descriptors per second. A compute benchmark requires a valid
compute command stream (for example, one generated by Vela) and a count of the
actual MAC work performed; this test does not infer MAC operations from the
number of command-stream operations.

## Command stream details

Each DMA operation is five 32-bit words:

```
SET_DMA0_SRC     (CMD1: header word + low-32-bit offset word)
SET_DMA0_DST     (CMD1: header word + low-32-bit offset word)
NPU_OP_DMA_START (CMD0)
```

Both offsets are relative to `BASEP_ARRAY[0]`.

with a preamble of `SET_DMA0_SRC_REGION`, `SET_DMA0_DST_REGION` and
`SET_DMA0_LEN` (1D transfer, 64 bytes), and a tail of `NPU_OP_DMA_WAIT(0)` plus
`NPU_OP_STOP`.

## R5 companion

`u85_control_R.c` prints one banner line and then parks in `WFI`. It deliberately
does **not** call `UartEndSimulation()`, so the end-of-simulation marker comes
from the M85 after the benchmark finishes.
