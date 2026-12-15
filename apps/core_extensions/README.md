# core_extensions — configured CPU instruction-extension smoke

The current M85 integration instantiates the integer MVE subset
(`MVE(1)`) without an FPU. The core feature inputs are configured consistently
as `CFGFPU=0` and `CFGMVE=1`; the YAML and SDK expected-configuration values
match. The R5 integration defaults to `FPU0=0` and has no MVE. This app
exercises integer MVE only; it reports FPU as **NOT APPLICABLE** and emits no
floating-point instructions.

The M85 tests integer vector addition, signed maximum selection, saturating
boundary addition, and repeated accumulation using `arm_mve.h` intrinsics.
The app and M85 startup objects use `-mcpu=cortex-m85+nofp`, and compile-time
checks reject a compiler target that does not enable integer-only MVE or that
enables floating-point instructions. The linked listing must contain MVE
instructions; scalar C expressions alone are not considered evidence.
UsageFault and HardFault handlers report the stacked PC and fault status
registers before ending the run.

## Build and run

```sh
make TESTNAME=core_extensions all_ds6
make run_hw TESTNAME=core_extensions
```

The programmed bitstream must be rebuilt from the corrected M85 feature
configuration. Inspect `build/core_extensions/core_extensions_M.lst` for the
expected MVE operations (`VADD`, `VMAX`, and `VQADD`). Record the bitstream
identity, compiler flags, relevant listing, test vectors, and UART logs.
