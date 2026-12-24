# models — Ethos-U model images for the milliSoC flash

This directory holds the source model(s), their runtime test vectors and the
Vela configuration used by the milliSoC flow. The compiled model image is
stored in QSPI flash **above the code images**, so it can be updated
independently of the application.

## SD-card model store (FW-LLM-001 SLM demonstrator)

The SLM demonstrator (`apps/slm_demo`, FW-LLM-001 Phase 1) uses the **FAT32 SD
card** as the model store, not QSPI flash: the M85 mounts the card over the
SDIO + FatFs stack and streams `MVL1` images SD → DRAM (`0x9000_0000`). The
flash flow documented below (`apps/u85_model`) is unaffected and stays the
firmware/boot path — per the FW-LLM-001 plan, flash is not the model store for
the SLM.

**File naming: 8.3 (SFN) only.** FatFs is built with `FF_USE_LFN=0`
(`libs/fatfs/ffconf.h`), so long file names are **not** supported: name model
files on the card with the classic 8.3 convention (base ≤ 8 chars, extension
≤ 3 chars; upper case is safest). `slm_demo` only ever creates/deletes its own
8.3-named test files and unlinks them at the end, leaving the card as found.

**Card preparation (host-side procedure, SD-start flow):** the card must be
FAT32 (the current bench card is: 2 FATs, 8-sector clusters, ~7.3 GiB).
1. Build the model image on the host: `make model MODEL=<name>` produces
   `build/models/<name>_image.bin` (MVL1: 96-byte header + command stream +
   weights, CRC32 in the header).
2. Copy it to the card as `models/<8.3 name>.MVL` — e.g. `w1_test` →
   `models/W1_TEST.MVL`. The 8.3 base is the model name uppercased and
   truncated to 8 chars (`slm_demo`'s `sfn83_name()` derives the same name at
   build time from `MODEL=`), extension `.MVL`; with `FF_USE_LFN=0` the name
   must fit 8.3.
3. `slm_demo` section [6] then opens `0:/models/<8.3 name>.MVL`, streams it
   SD→DRAM (`0x9000_0000`) and verifies the MVL1 header + CRC32. It is
   strictly read-only: the app's cleanup never deletes a user-loaded model
   (cleanup only unlinks its own fixed test-file list, plus the model-name
   file when section [4] itself wrote it). Absent file → informational skip,
   the rest of the test still runs.

## Available models

| Model | `.tflite` | NPU MACs/inference | Weights (flash) | Arena (SRAM) | Runtime image | Ops |
| ----- | --------- | ----------------- | --------------- | ------------ | ------------- | --- |
| `hello_world_int8` | 2,704 B | 280 | 1,056 B | 64 B | 1,632 B | 3 (100 % offloaded) |
| `micro_speech_int8` | 18,800 B | 176,008 | 20,577 B | 14,400 B | 24,673 B | 4 (100 % offloaded) |
| `w1_test` | 225,368 B | 221,184 | 209,376 B | ~1 KiB | 209,824 B | 1 (100 % offloaded) |

Both compile with `--output-format raw`, i.e. the whole graph runs on the NPU.
`hello_world_int8` is the default and is the smallest end-to-end check of the
Vela → flash → NPU pipeline. `micro_speech_int8` is the next step up: a
keyword-spotting depthwise-convolution network whose 176 K MACs per inference
are large enough for the throughput and utilisation numbers to mean something.

`keyword_scrambled_8bit.tflite` (the DS-CNN keyword model in the same
tflite-micro `models/` directory) is **not** usable: it contains
`SVDF`/`QUANTIZE`/`SOFTMAX` CPU operations and `vela --output-format raw`
refuses to emit a raw command stream for a graph with passthrough ops.

## Model choice: hello_world_int8

`hello_world_int8.tflite` is the TensorFlow Lite Micro "hello world" sine
benchmark, the smallest standard MCU model:

| Property            | Value                                   |
| ------------------- | --------------------------------------- |
| Source              | `tensorflow/tflite-micro` examples      |
| Input               | one int8 value (quantised)              |
| Topology            | 2 hidden dense layers + dense output    |
| Source file         | 2,704 bytes                             |
| NPU operators       | 3 (100 % offloaded to the Ethos-U85)    |
| MACs per inference  | 280                                     |
| Runtime image       | 1,632 bytes (header + cmd + weights)    |
| Command stream      | 476 bytes                               |
| Weights             | 1,056 bytes                             |

It is deliberately tiny: the point is to demonstrate the Vela → flash → NPU
pipeline, not to benchmark the NPU. The whole image fits in one 4 KiB flash
sector.

Downloaded from:

```text
https://raw.githubusercontent.com/tensorflow/tflite-micro/main/tensorflow/lite/micro/examples/hello_world/models/hello_world_int8.tflite
```

SHA-256 of the source model:

```text
505ee4fae7fa46ab67bea4c08b4969eb3eb8b9114c50595ec4a29d9a27993202
```

## Model choice: micro_speech_int8

`micro_speech_int8.tflite` is the TensorFlow Lite Micro keyword-spotting
("yes"/"no") model:

| Property            | Value                                        |
| ------------------- | -------------------------------------------- |
| Source              | `tensorflow/tflite-micro` examples           |
| Input               | 1,960 int8 values (40 × 49 spectrogram frame) |
| Topology            | depthwise conv 10 × 8 × 8, ReLU, dense 4000 → 4, softmax |
| Source file         | 18,800 bytes                                 |
| NPU operators       | 4 (100 % offloaded to the Ethos-U85)         |
| MACs per inference  | 176,008                                      |
| Runtime image       | 24,673 bytes (header + cmd + weights)        |
| Command stream      | 3,968 bytes                                  |
| Weights             | 20,577 bytes                                 |

Vela predicts ~15 k NPU cycles per inference, i.e. ~0.5 ms at the 30 MHz
system clock, roughly
28× the sine model's work per cycle-normalised inference. It spans 7 flash
sectors and needs a 14.1 KiB arena, so the runtime arena is raised to 16 KiB
(see [SRAM budget](#sram-budget)).

Downloaded from:

```text
https://raw.githubusercontent.com/tensorflow/tflite-micro/main/tensorflow/lite/micro/examples/micro_speech/models/micro_speech_quantized.tflite
```

SHA-256 of the source model:

```text
09e5e2a9dfb2d8ed78802bf18ce297bff54281a66ca18e0c23d69ca14f822a83
```

`hello_world_int8` and `micro_speech_int8` are part of the TensorFlow project
and are distributed under the Apache License 2.0. `w1_test` is generated
locally by `create_w1_test.py`.

## Model choice: w1_test (Phase 0.5 audit target)

`w1_test.tflite` is the locally generated single-dense-layer probe
(`create_w1_test.py`: one int8 fully-connected 288 → 768 with bias):

| Property            | Value                                    |
| ------------------- | ------------------------------------------ |
| Source              | `models/create_w1_test.py` (local)         |
| Input               | 288 int8 values                            |
| Topology            | dense 288 → 768 + bias                      |
| Source file         | 225,368 bytes                               |
| NPU operators       | 1 (100 % offloaded, Vela 5.2.0)             |
| MACs per inference  | 221,184                                      |
| Runtime image       | 209,824 bytes (header + 300 B cmd + 209,376 B weights) |
| Vela arena          | ~1 KiB (feature maps only; weights stream from the weights region) |

Vela audit (22 Dec): `make model MODEL=w1_test` compiles clean — **CPU
operators = 0, NPU operators = 1 (100 % offloaded)**; weights land on the
weights region (Vela reports 204.47 KiB "DRAM used" — the Axi1→DRAM switch in
`millisoc_vela.ini`). The hardware CONFIG register readback (`0x20000117`,
via `u85_tests`) decodes to `macs_per_cc` field = 7 → 2⁷ = 128 MACs/cc,
confirming the NPU is an Ethos-U85-128 and matches the Makefile's
`ACCEL_CONFIG=ethos-u85-128`. Test vectors exist
(`models/vectors/w1_test.h`, 6 × 288 int8 in / 768 int8 out, tolerance 2
LSB), so `TESTNAME=u85_model MODEL=w1_test` builds.

**Not runnable in copy mode yet**: the 209,824 B image exceeds both the
32 KiB copy window and the whole 128 KiB shared SRAM, so the app rejects it
with `Model image FAIL (... does not fit below 0x8000)` — a clean, expected
rejection (the image header, CRC32 and I/O-size checks all pass first).
Running w1_test needs the Phase 1 weight placement (weights in DRAM, NPU
fetching them over the EXT port) or `MODEL_RUN_FROM_FLASH=1` (blocked on the
U85-from-flash RTL fix).

## Model choice: tinystories_1m_dynamic (FW-LLM-001 SLM demonstrator)

`tinystories_1m_dynamic.tflite` is the Phase 3 reference model for the
TinyStories text-generation demonstrator: HF `roneneldan/TinyStories-1M`
(GPT-Neo semantics, vocab 50257, hidden 64, 8 layers, 16 heads, MLP 256),
converted locally by `models/create_tinystories_tflite.py` (torch rebuild →
HF cross-check 6.4e-5 → TF graph → TF-vs-torch 1.33e-4 → TFLiteConverter
PTQ).  Two variants are produced:

| Variant | File | sha256 | Role |
| --- | --- | --- | --- |
| **dynamic** | `tinystories_1m_dynamic.tflite` (7,682,984 B) | `33F4F89EC3685FE193DC366B2ADEBB118388DEC52E57DF5D52CE995C1A5E3D2F` | **SHIPPED Phase 3 reference.** int8 per-tensor weights, fp32 activations. Coherent TinyStories-style generation on host (24 Dec). |
| fullint | `tinystories_1m_int8.tflite` (7,664,560 B) | `6C97095BDEA14C07C9277B7C643A59539B14E9548D4A21ABFF70B84331B3BAFC` | Diagnostic only — full-int PTQ; semi-coherent at best on host (§2.1 of the partition spec: per-tensor int8 collapses the attention-scores tensor). |

**This model deliberately does NOT go through `make model`.**  The Vela op
audit (24 Dec) shows why: the dynamic variant's fp32 activations violate the
U85 feature-map dtype constraint, so Vela schedules *every* feature-map op on
the CPU; the fullint variant places everything on the NPU except one
DEQUANTIZE at the output boundary — and RawWriter refuses both.  Coherent
on-target generation is therefore the Phase 4 *partitioned* runtime
(`models/tinystories_1m_partition_spec.md` §4): M85 keeps the attention path
in int32, NPU runs only the integer matmuls (QKV/O/FC/lm_head).

Tokenizer: GPT-Neo byte-level BPE, artefacts in `models/tinystories_1m/`
(hashes in the partition spec §5).  `models/bpe_reference.py` is the pure-Python
reference encoder (no tokenizers/HF dependency at encode time); it reproduces
the `tokenizers` library's special-token splitting behaviour exactly — 0
mismatches on encode and decode over the 13-string cross-check corpus.
`models/gen_llm_vectors.py` produces `models/vectors/tinystories_1m_dynamic.h`
(greedy-decode reference token streams, 3 prompts × 48 tokens) for the Phase 4
on-target regression comparison.  `models/diag_generate.py` is the interactive
coherence check.

### Phase 4 on-target pipeline (host-verified, 24 Dec)

The on-target artefacts are generated, not committed — every file below is
reproducible from the committed scripts (the large sources come from
`python tools/fetch_tinystories.py`, SHA-256-verified against
`models/tinystories_1m/PROVENANCE.txt`; the gitignore excludes them so clones
stay small):

| Artefact | Producer | Consumed by |
| --- | --- | --- |
| `tinystories_1m/bpe_tables.bin` (400,489 B) | `models/gen_tokenizer_tables.py` | M85 tokenizer tables, SD-hosted as `/models/TINYTOK.BIN` (`apps/bpe_check` PASSES 24/24 on hardware) |
| `tinystories_1m/on_target/slm_weights.bin` (8,521,216 B) + `slm_manifest.json` | `models/extract_slm_weights.py` | the on-target DRAM map (`libs/common/slm/slm_dram_layout.h`); all 74 int8 regions dequantise within half a scale step |
| `tinystories_1m/npu_subgraphs/*.tflite` | `models/build_npu_subgraphs.py` + Vela | shape acceptance only — Vela 5.2.0 / ethos-u85-128 accepts every distinct matmul (incl. lm_head 64→50257, SRAM feature-map arena 49.16 KiB, fits the 128 KiB shared SRAM) |

`libs/common/slm/slm_dram_layout.h` is the **single source of truth** for where
each region lives in the 512 MiB software-visible DDR4 window at
`0x9000_0000` (the board carries a 4 GiB Micron MTA4ATF51264HZ-2G6; Vivado
exposes `range 512M`).  Region sizes derive from the architecture constants,
every region is 256-byte aligned, and `_Static_assert` guards overlap and the
total budget (~8.2 MiB = 1.6 % of the window).  The extractor mirrors the header
constant-for-constant and fails if its total disagrees with `SLM_DRAM_BUDGET`.

## Test vectors

`vectors/<model>.h` holds the int8 inputs the runtime replays and the int8
outputs it expects, in the layout the testcase includes with
`-DMODEL_VECTORS_HEADER`. The Makefile derives the path from `MODEL`, so
switching models also switches vectors; there is no per-model code change.

* `hello_world_int8.h` is hand-written: the nine-value sine sweep from the
  TFLite Micro example with its reference outputs.
* `micro_speech_int8.h` and `w1_test.h` are generated by
  `tools/gen_test_vectors.py`, which runs six synthetic input patterns through
  the LiteRT (TFLite) integer kernels and records the results. Regenerate
  after changing the source model:

  ```sh
  pip install ai-edge-litert
  python tools/gen_test_vectors.py \
      --model models/micro_speech_int8.tflite \
      --output models/vectors/micro_speech_int8.h
  ```

  The generated header records the model SHA-256, the input/output shapes and
  the accepted tolerance (2 LSB) in its comment block.
* `tinystories_1m_dynamic.h` is the LLM-format vector set (ragged int32 token
  streams, not int8 tensors): generated by `models/gen_llm_vectors.py` from
  the shipped dynamic model — 3 prompts × 48 expected greedy-decode tokens,
  with model SHA-256 provenance in the header. Regenerate after any change to
  the model or the prompt set; the file is deterministic.

All vector sets are tiny next to the models themselves: the whole
micro_speech set is 6 × 1,960 = 11.8 KiB and the w1_test set
(6 × 288 in + 6 × 768 out) ~6.3 KiB of code image.

## Flash layout

The application image occupies flash from `0x000000` up to about `0x006900`
(current M85 + R5 images with the micro_speech vectors). The model starts at
`0x008000`, well clear of the code and on a 4 KiB sector boundary:

| Flash offset | Size     | Contents                                  |
| ------------ | -------- | ----------------------------------------- |
| `0x000000`   | ~26 KiB  | boot preamble + M85 image + R5 image      |
| `0x008000`   | 1,632 B (hello_world) / 24,673 B (micro_speech) | Vela model image |
| ...          |          | free                                      |

Keep the application image below `MODEL_FLASH_BASE`: flashing the app erases
every 4 KiB sector its image spans, so a larger app that crosses `0x008000`
would wipe the model. Move `MODEL_FLASH_BASE` (and re-flash the model) if the
code image grows past it. `tools/concat_hex.py` refuses to build a combined
image when the code overlaps the model blob.

The QSPI controller has a memory-mapped XiP/AHB window at `0x60000000`
(`FLASH_BASE` in `sys_memory_map.h`). Once the controller is in XiP/AHB mode,
the model is visible at:

```text
0x60000000 + 0x008000 = 0x60008000
```

Without XiP, the same bytes are read with the standard SPI READ command
(`0x03`) at flash address `0x008000`.

## SRAM budget

The NPU-visible SRAM at `0x30000000` is **128 KiB** — confirmed on hardware
22 Dec (`sram_tests` capacity probe: full-region address-pattern test passes
and the alias wrap measures exactly 128 KiB; the 1 MiB decoded window aliases
at 128 KiB intervals). This section previously said 64 KiB, which was stale.
`u85_model` lays it out as:

| Offset   | Size    | Use                                              |
| -------- | ------- | ------------------------------------------------ |
| `0x0000` | 32 KiB  | model image copy (`MODEL_RUN_FROM_FLASH=0`)      |
| `0x8000` | 16 KiB  | feature-map arena: I/O, scratch, fast scratch    |

Per model that means:

| Model | Image copy | Arena | Total | Fits 128 KiB |
| ----- | ---------- | ----- | ----- | ----------- |
| `hello_world_int8` | 1,632 B | 64 B | 1.7 KiB | yes, by a wide margin |
| `micro_speech_int8` | 24,673 B | 14,400 B | 39,073 B | yes, ~25 KiB spare |

`person_detect` (the 150 × 150 person-detection model in the same tflite-micro
`models/` directory) does **not** fit: Vela needs a 148,992 B arena and the
image is 244,673 B, so it would need ~400 KiB of shared SRAM in copy mode, or
~150 KiB with `MODEL_RUN_FROM_FLASH=1`.

The runtime checks both limits against the image header and prints
`Model image FAIL` / `Model arena FAIL` instead of running if a model is too
big, so a too-large model fails loudly rather than corrupting the arena.

## Flow

Requirements:

* `vela` on `PATH` (developed with Ethos-U Vela 5.2.0)
* Python 3 with `numpy` for `tools/model_to_image.py`

Build the image:

```sh
make model
```

This runs:

1. `vela models/<MODEL>.tflite --config models/millisoc_vela.ini
   --system-config MilliSoC_U85 --memory-mode MilliSoC_Flash
   --output-format raw`
2. `tools/model_to_image.py` on the raw `.npz` output, taking the MAC count
   from Vela's summary CSV

and writes to `build/models/`:

| File                                  | Use                                       |
| ------------------------------------- | ----------------------------------------- |
| `<MODEL>_vela.npz`                    | Vela raw output (cmd/weights/regions)     |
| `<MODEL>_image.bin`                   | packed runtime image                      |
| `<MODEL>_image.hex`                   | one byte per line, for the flash programmer |
| `<MODEL>_image.json`                  | base, offsets, sizes, regions, MACs, CRC32 |
| `<MODEL>_image.h`                     | C constants for a future linked-in build  |
| `<MODEL>_summary_*.csv`               | Vela per-layer summary                    |

The image is not a `.tflite` file: Vela's raw output already separates the
command stream from the weights, and the Ethos-U consumes exactly those two
buffers. `tools/model_to_image.py` adds a 96-byte header so the runtime can
program the NPU without parsing a flatbuffer.

The `.hex` is padded with `0xFF` to a 16-byte boundary (four 32-bit words):
the flash programmer pushes the QSPI FIFO 16 bytes at a time and a partial
trailing burst does not complete, so every hex file that gets programmed —
combined or model-only — must end on that boundary. The `.bin` keeps its exact
length; the runtime uses the header's `image_size`.

### Combined code + model image

The Makefile can append the model image to an application hex:

```sh
make TESTNAME=u85_model APPEND_MODEL=1
```

`tools/concat_hex.py --blob 0x008000:<image.bin>` fills the gap with `0xFF`,
checks that the code does not overlap the blob, and writes one hex file that
programs both. This is the recommended flow: one flash operation, no stale
model left behind.

To update only the model:

```sh
make flash_model
```

This flashes `build/models/hello_world_int8_image.hex` at `0x008000` through
the same DSTREAM/`armdbg` path as the application. It erases only the 4 KiB
sectors the model spans, so the code image below it is untouched.

## Vela configuration

`millisoc_vela.ini` describes the milliSoC memory system:

```ini
[System_Config.MilliSoC_U85]
core_clock=1e9
axi0_port=Sram
axi1_port=OffChipFlash
...

[Memory_Mode.MilliSoC_Flash]
const_mem_area=Axi1
arena_mem_area=Axi0
cache_mem_area=Axi0
```

* `axi0_port` is the SRAM port at `0x30000000`, reachable by both the M85 and
  the Ethos-U.
* `axi1_port` is the off-chip flash / XiP port. Vela places the read-only
  weights there.
* `const_mem_area=Axi1` puts the weights in flash; `arena_mem_area` and
  `cache_mem_area` put feature maps and scratch in SRAM.

With this plan Vela emits no DMA staging operations and no fast-scratch buffer:
the NPU reads weights directly from region 0 (flash), and all feature maps live
in region 1 (SRAM).

The Makefile knobs are:

| Variable             | Default                    | Meaning                                      |
| -------------------- | -------------------------- | -------------------------------------------- |
| `MODEL`              | `hello_world_int8`         | source model in `models/` (without `.tflite`) |
| `MODEL_FLASH_BASE`   | `0x008000`                 | flash offset of the image                    |
| `ACCEL_CONFIG`       | `ethos-u85-128`            | Vela accelerator (`ethos-u85-128/256/512/1024/2048`) |
| `VELA_CONFIG`        | `models/millisoc_vela.ini` | Vela system/memory configuration             |
| `VELA_SYSTEM_CONFIG` | `MilliSoC_U85`             | section in `VELA_CONFIG`                     |
| `VELA_MEMORY_MODE`   | `MilliSoC_Flash`           | memory mode section in `VELA_CONFIG`         |
| `APPEND_MODEL`       | `0`                        | `1` embeds the image in the app hex          |
| `MODEL_RUN_FROM_FLASH` | `0`                      | `1` lets the NPU fetch cmd/weights from flash |

Example — build and flash the keyword-spotting model:

```sh
make model MODEL=micro_speech_int8
make run_hw TESTNAME=u85_model APPEND_MODEL=1 MODEL=micro_speech_int8
```

`MODEL` also selects the test vectors (`models/vectors/<MODEL>.h`); the build
stops with a clear error if the model has no vector header.
`make model_report` re-runs Vela with `--supported-ops-report` and writes
`SUPPORTED_OPS.md` into `build/models/`.

## Notes

* Vela resolves `--config` relative to its own `ethosu/config_files` directory,
  so the Makefile passes an absolute path (`$(abspath ...)`). A relative path
  produces a confusing "file not found" error.
* The sine model declares a dynamic batch axis. Vela fixes it to 1 and prints
  four `dynamic signature in axis 0` notices; this is expected.
* `ACCEL_CONFIG` must match the NPU configuration in the RTL. The current
  default is `ethos-u85-128`; change it if the bitstream uses a different MAC
  count. The NPU `CONFIG` register (`0x44032028`) reports the implemented
  configuration.
* The runtime image is self-describing (magic `MVL1`, version 1, CRC32 over
  cmd + weights, and Vela's `nn_macs` in the word after the CRC). The header
  layout is documented in [`apps/u85_model/README.md`](../apps/u85_model/README.md).

## Running the model

The testcase is [`apps/u85_model`](../apps/u85_model). It reads the image from
flash, checks the header and CRC, and then runs the command stream on the
Ethos-U85. Because the current FPGA does not give the NPU bus access to the
flash window, the default mode copies the image into SRAM at `0x30000000`
first. The direct-from-flash path is implemented behind
`MODEL_RUN_FROM_FLASH=1` and only needs the RTL change.

The runtime is model-agnostic: the input/output sizes, arena size and MAC count
come from the image header, and the test vectors from `models/vectors/`. The
only model-specific knowledge left in `apps/u85_model` is the SRAM budget
(`MODEL_ARENA_OFFSET`/`MODEL_ARENA_SIZE`).
