# FW-LLM-001 — Small language model demonstrator: SD card → DRAM → Ethos-U85

> Development plan for the milliSoC SLM demonstrator. Hardware runs follow the
> [global firmware verification procedure](./firmware_verification_procedure.md);
> the U85 and DRAM data-path questions are cross-referenced to
> [FW-U85-001](./fw_u85_001_inference.md) and [FW-MEM-003](./fw_mem_003_dram.md).

| | |
|---|---|
| **Status** | Phase 0 complete (0.1–0.5, 22 Dec); **Phase 1 SD→DRAM pipeline PROVEN on hardware (23 Dec)** — synthetic MVL1 loads byte-exact + CRC32 OK across repeated runs, and the real `w1_test` MVL1 (209,824 B) loads SD→DRAM CRC32-OK at 1.60–1.64 MB/s via the SD-start section [6]; **Phase 2 PROVEN on hardware (23 Dec)** — `w1_test` executes on the NPU with weights fetched from DRAM (6/6 + 600/600, max |diff| 0–1, ~2.0 ms/inference); Phase 3 next |
| **Target** | milliSoC FPGA (M85 + R5 + Ethos-U85-128 @ 30 MHz), FAT32 SD card, external DDR4 at `0x9000_0000` |
| **Last updated** | 2026-12-23 |

**Purpose:** demonstrate autoregressive text generation from a quantised
TinyStories-based language model running entirely on the milliSoC FPGA:
the M85 handles application-level control (tokenisation, attention, sampling,
UART I/O), the Ethos-U85 accelerates the dense matrix-multiply work, model
weights / command streams / KV cache live in DRAM, and models are delivered
from a FAT32 SD card through the already-verified SDIO + FatFs stack.
QSPI flash remains firmware/boot only — it is not the model store.

**Participants:** M85 (primary — all application logic); R5 idle stub initially,
optional co-processor for attention later (stretch). **Priority:** P1
(demonstrator; feeds FW-U85-001 and FW-MEM-003 evidence as a side effect).

**Blocking prerequisites:** SDIO+FatFs read path verified end-to-end (done,
22 Dec); SDIO write path (WRMULTI + controller DMA) verified on the
`LGFIFO=15` bitstream (done, 22 Dec); DRAM controller working (dram_tests app
exists — capacity must be confirmed); U85→DRAM bus reachability **demonstrated**
22 Dec (`u85_tests`, Phase 0.1 gate PASSED).

## 1. Current state (verified facts this plan builds on)

* **SDIO/FatFs:** `apps/sdio_tests` passes fully (mount, root-dir enumeration,
  open, read — 22 Dec); `apps/sdio_dram` passes fully including the
  WRMULTI + controller-DMA write (22 Dec); `apps/sdio_perf` measured sustained
  throughput on 22 Dec: write 1.062 MB/s, read CPU-mode 0.776 MB/s, read
  DMA-mode 1.620 MB/s — a 4 MiB model loads in ~2.6 s. Current bitstream
  carries `LGFIFO=15`: reads need ≥ 9, writes need more than 9 (minimum being
  swept).
  Driver
  `libs/Drivers/Source/sdiodrv.c`, glue `sdio_diskio.c`, FatFs R0.16 in
  `libs/fatfs/`; wired into builds via the `APP_EXTRA_M_SRCS` Makefile block.
  Effective SD clock on this 30 MHz system is ~7.5 MHz (divider codes were
  calibrated for 100 MHz) — throughput must be measured, not assumed.
* **SDIO DMA:** `sdio_regs` proved DMA_AW ≤ 32 and SRAM `0x3000_0000` is a
  valid DMA target. Whether the SDIO DMA can address DRAM `0x9000_0000` is
  **unverified** (Phase 0).
* **DRAM:** `apps/dram_tests` (M85-owned stress test at `DRAM_BASE
  0x9000_0000`) exists, committed 1447d78; usable capacity to be recorded in
  the board profile per FW-MEM-003.
* **U85:** 128-MAC array (`ACCEL_CONFIG=ethos-u85-128`), NPU clock = system
  clock = 30 MHz on the current FPGA (settled 23 Dec) → theoretical peak
  128 MAC × 30 MHz = 3.84 GMAC/s (7.68 GOPS). `models/millisoc_vela.ini` already declares `axi1_port=Dram`
  in the system config; the memory mode still maps `const_mem_area=Axi1` for
  the flash flow. U85→DRAM routing is the key unverified path (FW-U85-001:
  "do not assume the U85 master is connected").
* **Model pipeline:** `make model` → Vela raw → `tools/model_to_image.py` →
  self-describing `MVL1` image (header + cmd + weights, CRC32, MAC count).
  `apps/u85_model` runs it model-agnostically; test vectors are required per
  model (`models/vectors/<MODEL>.h`) or the build fails.
* **SLM prototype:** `models/w1_test.tflite` — single fully-connected int8
  layer 288→768 (221,184 MACs/inference, deterministic seed-42 weights,
  `models/create_w1_test.py`). **No test vectors yet**; this is the Phase 1/2
  vehicle.
* **TinyStories reference configs** (HF `config.json`, fetched 2026-12-22):
  TinyStories-1M: hidden 64, 8 layers, 16 heads, vocab 50,257 (GPT-Neo BPE),
  max_position 2048, local-attention window 256, gelu_new. TinyStories-33M:
  hidden 768, 4 layers, same vocab. The embedding table alone is
  50,257 × hidden params (≈3.2 MB int8 at hidden 64; ≈38.6 MB at 768) —
  measure actual quantised sizes after export, do not trust the model-name labels.
* **M85:** integer-MVE only, **no FPU** (`-mcpu=cortex-m85+nofp`), D-cache off
  in current builds, 30 MHz system clock. UART RX exists (`UartGetc()` in
  `libs/common/retarget/uart_stdout.c`) — interactive input is possible today.
* **Shared SRAM size discrepancy** (headers 128 KiB vs `models/README.md`
  64 KiB "on the current bitstream") must be resolved before the arena budget
  is fixed (Phase 0.4; tracked by FW-MEM-001).

## 2. Target architecture

```text
  SD card (FAT32)                DDR4 DRAM @ 0x9000_0000
  +------------------+  f_read  +------------------------------------------+
  | /models/*.img    | -------> | weights (int8) | NPU cmd streams | KV cache |
  | vocab / merges    |  (M85)  | activations    | tokenizer tables          |
  +------------------+          +--------------------------^-----------------+
                                          U85 AXI master (Phase 0 gate)
  SRAM @ 0x3000_0000 (shared)                 |
  +----------------------------------+---------+
  | NPU arena: feature maps / scratch  |  Vela command streams
  +----------------------------------+
       M85: tokenise, embedding lookup, LayerNorm, attention softmax,
            GELU, residual adds, sampling, UART front-end
       U85: dense matmul subgraphs — QKV/O projections, MLP FC layers, LM head
       R5:  idle stub (stretch: attention co-processor via MHU)
```

**Division of labour and why:** Vela `--output-format raw` refuses graphs with
CPU passthrough ops (see the `keyword_scrambled` note in `models/README.md`),
and transformer control ops (LayerNorm, Softmax, GELU, embedding gather) are
not NPU work. The graph is therefore partitioned at the attention boundaries:
each dense/matmul-dense region becomes its own Vela-compiled subgraph whose
command stream and weights sit in DRAM; the M85 runtime orchestrates them and
performs everything else in integer arithmetic (M85 has no FPU).

**Memory budget (TinyStories-1M, order-of-magnitude — measure after export):**

| Item | Estimate | Location |
|---|---|---|
| Embedding / LM head | 50,257 × 64 ≈ 3.2 M params ≈ 3.2 MB int8 | DRAM |
| Transformer layers (8 × ~49 K params) | ≈ 0.4 MB int8 | DRAM |
| NPU command streams (all subgraphs) | KB-scale | DRAM |
| KV cache | 2 × 8 layers × 64 × ctx bytes = 1 KiB per context token int8 → 2 MB @ 2048 ctx | DRAM |
| Tokenizer tables (GPT-Neo BPE vocab + merges) | ~1–2 MB | DRAM |
| NPU arena (feature maps / scratch) | Vela-reported; keep ≤ SRAM budget | SRAM `0x3000_0000` |
| Per-token NPU matmul work | ≈ 3.6 M MACs/token (LM head dominates) → ~3.5 ms/token floor at 1.024 GMAC/s | — |
| Per-token M85 attention work | ≈ 1 K × ctx MACs (window-256 local layers cap most of it) — likely the bottleneck at 30 MHz | — |

A DRAM reservation layout (fixed offsets, size-checked at load time, fail loudly
like the `u85_model` budget checks) is defined in Phase 4.1 and recorded in the
board profile.

## 3. Phases

Each phase ends with its exit criteria met on hardware (or BLOCKED with the
unmet prerequisite named — BLOCKED is not PASS). Hardware runs use the
`TEST_ID=FW-LLM-001 CORE=M85 START/PASS` protocol from the verification
procedure; logs land under `build/<app>/`.

### Phase 0 — Prerequisites and platform verification (gating)

1. **U85→DRAM reachability.** Vehicle decision (22 Dec): the rewritten
   `apps/u85_tests` is the sectioned probe — `[0]` M85→U85 registers, `[1]`
   M85 DRAM/SRAM baseline (attribution), `[2]` NPU SRAM→SRAM control copy,
   `[3]` NPU↔DRAM reachability sweep (hand-built DMA stream; each attempt
   soft-resets first because STATUS fault bits are read-only/sticky; classified
   PASS / BUS_FAULT / TIMEOUT / DATA-MISMATCH, M85 verifies every transfer),
   `[4]` bandwidth (gated on `[3]`). Two MEM_ATTR candidates are swept: the
   known-good SRAM-port attr (0x0) and the EXT-port attr (0x4). If the U85 AXI
   master cannot reach DRAM under either, this is an RTL change request —
   propose the exact change and wait; do not edit the RTL project from this repo
   (agent write boundary).
2. **SDIO DMA → DRAM.** Test whether the SDIO controller's internal DMA can
   target `0x9000_0000` (DMA_AW ≤ 32 suggests 32-bit addressing is plausible).
   Fallback if not: CPU-driven `f_read` → memcpy loop (known-good path, just
   slower). Record which mode is used.
3. **SD read throughput.** Measure MB/s for multi-MB files, CPU mode and DMA
   mode, at the effective ~7.5 MHz SD clock. This sets expectations for model
   load time (a ~4 MB model should load in seconds, not minutes).
4. **Shared SRAM capacity.** Resolve the 64 vs 128 KiB discrepancy against the
   actual bitstream (FW-MEM-001) and fix the arena budget number used by this
   plan and by `models/README.md`.
5. **Vela sanity + op audit.** Compile `w1_test.tflite` with the current ini;
   run `make model_report` (supported-ops report) and record which ops the U85
   offloads for a dense graph. Confirm `ACCEL_CONFIG=ethos-u85-128` matches the
   NPU `CONFIG` register (`0x44032028`).

**Exit criteria:** U85→DRAM demonstrated (or RTL change requested and tracked);
SD throughput numbers recorded; SRAM capacity settled; op-audit results in
`build/models/`.

**Status 0.1 (22 Dec): DEMONSTRATED.** `u85_tests` (rewritten as the sectioned
probe) passes fully on hardware via `make run_hw TESTNAME=u85_tests` from Git
Bash: `[0]` U85 ID 0x20007001 / soft reset OK; `[1]` M85 DRAM+SRAM readback OK;
`[2]` NPU SRAM→SRAM copy OK; `[3]` NPU↔DRAM 0x90000000 verified both directions
under both MEM_ATTR candidates, M85 data-verified; `[4]` ~115–130 MB/s small-copy
DMA. Logs: `build/u85_tests/uart_M85.log`. Remaining Phase 0 items (0.2–0.5)
still open.

**Status 0.2 (22 Dec): DONE, with a new hardware finding.** New self-contained
app `apps/sdio_dram` (`sdio_dram_M.c` + idle R5 stub; Makefile `APP_EXTRA_M_SRCS`
shared with `sdio_tests`; added to `run_fpga_regression.sh`). It mounts the FAT32
volume, creates its own 8 KiB test file (`SDIODRAM.TST`) from a patterned buffer,
reads it back, verifies every byte, then unlinks it and verifies deletion — the card
is left exactly as found. Results on hardware (LGFIFO=9 bitstream, 7.5 MHz SD
clock):

- **SDIO→DRAM read path: VALIDATED.** Section `[0]` reads 16 sectors from LBA 0
  through the controller DMA into DRAM `0x90002000` and into shared SRAM
  `0x30004000`: byte-for-byte identical (0/8192 differ), coherent boot-sector data
  (`fab800108ed0bc00...`). The controller's internal DMA reaches DRAM for reads.
- FAT32 mount OK (2 FATs, 8-sector clusters, 15 415 296 sectors ≈ 7.3 GiB card);
  file create → read-back → verify → unlink all pass **when the single-block
  write path is used**.
- **NEW FINDING — the WRMULTI + controller-DMA *write* path hangs.** With the
  driver default `SDMULTI=1`, the first `f_write` of a multi-sector file stalls:
  `SDIO TIMEOUT: command busy expired`, `sd_cmd=0x04012319` (CMD25/WRMULTI,
  DMA bit set, CMDEOKAY), busy `DMA:1` stuck forever, `sd_data=0x900`
  (R1 "ready-for-data / state=transfer" — the card *accepted* CMD25 and is
  waiting for data that never arrives). Identical for DRAM (`0x90000000`) and
  SRAM (`0x30000000`) write sources, so it is **not** a source-region/address
  issue. Read direction (DMA master *writes* to the bus) works; write direction
  (DMA master *reads from* the bus) stalls — an asymmetry in the SDIO controller
  DMA engine's bus-read leg. Forcing `SDMULTI=0` (single-block CMD24 writes,
  CPU-PIO into the FIFO, no controller write-DMA) makes the whole test pass, with
  the written data read back correct. `SDMULTI` is now a `-DSDIO_SDMULTI=` knob
  in `sdiodrv.c` (default 1). Open question for hardware: is the WRMULTI write-DMA
  leg expected to work on this bitstream (RTL check of the SDIO DMA master's
  read channel), or is CPU-driven (single-block) loading the norm here?

**RESOLVED (22 Dec, later the same day): the write hang was LGFIFO — 15 fixes
it.** User rebuilt the milli bitstream with `.LGFIFO(15)` (from 9) and
`make run_hw TESTNAME=sdio_dram` now passes **fully** — and a driver diagnostic
print added to `sdio_init()` (unconditional; `SDIO driver: SDMULTI=1, HW
LGFIFO=15, lgblk=9`, with LGFIFO/lgblk read back from the live PHY register)
confirms the 8 KiB multi-sector write ran through the **true WRMULTI +
controller-DMA path** (`SDMULTI=1`), not the PIO workaround: create → read-back
byte-verify → unlink all green. Net: reads need `LGFIFO` ≥ 9; **writes need
more than 9**; the `-DSDIO_SDMULTI=0` workaround is retired — default
`SDMULTI=1` is the working configuration. The *mechanism* is deliberately left
open (a static RTL trace predicted the write path is insulated from LGFIFO —
MM2S FIFO depth is `2^(LGMAXBURST+1)` = 512 constant and write dma_len =
min(9, LGFIFO) = 9 for both — yet hardware disagrees): the user will run a
dedicated FPGA sweep of LGFIFO (9→15) on an SDIO-only build to find the true
minimum before settling the tapeout value. Until then keep `.LGFIFO(15)` in the
system RTL.

**Status 0.3 (22 Dec): DONE — throughput measured on hardware.** New app
`apps/sdio_perf` (M85 + idle R5 stub) writes and reads a 4 MiB FAT32 file
(8192 sectors, 32 KiB f_read/f_write chunks, pattern data verified byte-exact
on every read; the file is unlinked at the end, card left as found). Timed with
the M85 DWT counter @ 30 MHz, brackets only the FatFs calls (verification runs
outside the timed region). Results (4 MiB = 4 194 304 B):

| Path | Cycles | Time | Rate |
|---|---|---|---|
| write, WRMULTI + controller DMA (`SDMULTI=1`) | 118 399 877 | 3.95 s | **1.062 MB/s** |
| read, CPU mode (`SDMULTI=0`, CMD17/block) | 162 083 797 | 5.40 s | **0.776 MB/s** |
| read, DMA mode (`SDMULTI=1`, CMD18 + controller DMA) | 77 654 084 | 2.59 s | **1.620 MB/s** |

**The Phase 0.3 expectation is met: a ~4 MB model loads in seconds, not
minutes** (2.6 s read, DMA mode). DMA mode is 2.1x the CPU-mode rate; the
write path runs at 66% of the DMA read rate. Driver changes needed: `SDMULTI`
is now a runtime-writable global (extern in `sdiodrv.h`) so one run can A/B the
two read paths, plus an `sdio_bus_width_bits` bookkeeping global.

**Observation to settle (not blocking):** the DMA-read rate of 1.620 MB/s on
the bus the driver configures as 1-bit (`PYNQ_SDIO_ENABLE_4BIT=0` default)
implies a wire rate of ~13 Mbit/s — i.e. an SD clock of ~13 MHz or a genuinely
4-bit bus. That contradicts the "~7.5 MHz effective SD clock" figure recorded
earlier (a hand trace of `sdckgen.v` for code 0x02 gave yet another answer,
which shows hand-tracing that counter is unreliable — the same trap as the
"50MHz PHY" fiction). Settle with a scope on SDCLK or an RTL readback of the
actual divider; until then, treat the measured MB/s as the ground truth for
model-load planning and do not derive clocks from it.

**Status 0.4 (22 Dec): DONE — shared SRAM is 128 KiB, hardware-verified.**
The question was 64 vs 128 KiB (`models/README.md` said 64; both
`sys_memory_map.h` headers say `SHARED_SRAM_SIZE 0x20000`). The RTL agrees
with the headers: `millisoc_sram_wrapper.sv` instantiates
`SRAM #(.ADDR_WIDTH(17))` → 2^17 = 128 KiB (8 byte-lane `spram`s of 2^14 B
each) behind a 20-bit (1 MiB) controller window whose top three address bits
are dropped. `apps/sram_tests` gained a capacity probe (full-region
address-pattern test + an alias probe writing sentinels at
`SRAM_BASE + k*128 KiB`, k=1..7) and the run confirms: all 128 KiB
independently addressable, every probe aliases the base → **wrap is exactly
128 KiB; usable shared SRAM = 128 KiB on the current bitstream**.
`models/README.md` corrected. Side effects: `sram_tests` now has a HardFault
trap (a non-decoded probe window localises instead of hanging silently), and
the `u85_model` budget (32 KiB image window + 16 KiB arena = 48 KiB) still
fits with ~80 KiB spare — re-budget only if a bigger model ever needs it.

**Status 0.5 (22 Dec): DONE — Vela op audit on `w1_test`, vectors generated,
CONFIG register confirmed.** `make model MODEL=w1_test` compiles clean with
Vela 5.2.0 / `ethos-u85-128`: **CPU operators = 0, NPU operators = 1 (100 %
offloaded)**, 221,184 MACs/inference, weights 209,376 B on the Axi1→DRAM
region, arena ~1 KiB, command stream 300 B, packed image 209,824 B. The
hardware CONFIG register readback (`u85_tests` section [0]: `0x20000117`)
decodes — with the field layout confirmed against Vela/Regor's own
`ConfigRegister()` (`macs_per_cc = IntLog2(_macs)`) — to `macs_per_cc` field
[3:0] = 7 → 2⁷ = **128 MACs/cc**, cmd_stream_version [7:4] = 1, product bit
29 set: the FPGA NPU is exactly an Ethos-U85-128, matching
`ACCEL_CONFIG=ethos-u85-128`. `tools/gen_test_vectors.py` produced
`models/vectors/w1_test.h` (6 × 288 int8 in / 768 int8 out, tolerance 2
LSB; needed `pip install ai-edge-litert` in the Git Bash Python), which
unblocks `TESTNAME=u85_model MODEL=w1_test` — it builds, and the on-hardware
run confirms the whole pipeline up to the copy window: U85 ID PASS, MVL1
header parsed, CRC32 PASS, I/O sizes match the vectors, then the clean,
expected `Model image FAIL (209824 bytes does not fit below 0x8000)`
rejection. **w1_test inference itself is Phase 1 work**: 209,824 B exceeds
the 32 KiB copy window and even the whole 128 KiB shared SRAM (0.4), so it
needs DRAM weight placement (Phase 1 loader) or `MODEL_RUN_FROM_FLASH=1`
(blocked on the U85-from-flash RTL fix).

### Phase 1 — SD → DRAM model-load pipeline

1. **Generate `w1_test` vectors.** `tools/gen_test_vectors.py` against
   `models/w1_test.tflite` → `models/vectors/w1_test.h` (unblocks the
   Makefile's mandatory-vector rule; the deterministic seed-42 weights make
   reference outputs stable).
2. **New app `apps/slm_demo`** (`slm_demo_M.c` + idle R5 stub), reusing the
   `sdio_tests` Makefile pattern: add an `APP_EXTRA_M_SRCS` block for
   `sdiodrv.c`, `sdio_diskio.c`, `ff.c` and `-DSDIO_DEBUG=0`.
3. **Loader:** mount FAT32 (`f_mount` with a real `FATFS` work area — not the
   `f_mount(NULL,…)` unmount trap), open `/models/<name>`, stream the file in
   chunks into the reserved DRAM window, verify the `MVL1` header + CRC32,
   print sizes/offsets/throughput. Use the fixed read-loop pattern
   (`ofs += br`) from the corrected `sdio_tests`.
4. **Host-side card preparation:** documented procedure to FAT32-format a card
   and copy model files (host PC); file naming convention recorded in
   `models/README.md`.
5. **Negative tests:** deliberately corrupted file → CRC FAIL reported cleanly;
   missing file → error path, no hang.

**Exit criteria:** any `MVL1` image loads SD→DRAM with CRC PASS across repeated
runs; load throughput recorded; negative tests behave.

**Status 1 (23 Dec): PIPELINE PROVEN on hardware — but the first "corruption"
was a software bug in the test app, not the SDIO/DRAM path.** `apps/slm_demo`
(`slm_demo_M.c` + idle R5 stub; Makefile `APP_EXTRA_M_SRCS` block pulls
`sdiodrv.c`/`sdio_diskio.c`/`ff.c` and `-DSDIO_DEBUG=0`, plus an slm-specific
block forwarding `-DMODEL_FLASH_BASE`/`-DSLM_MODEL_NAME` with a stamp so
`MODEL=` switches rebuild). On the current `LGFIFO=15` bitstream,
`make run_hw TESTNAME=slm_demo` passes fully and reproducibly (verified over
multiple consecutive runs):

- `[0]` FAT32 mount (2 FATs, 8-sector clusters, 15 415 296 sectors ≈ 7.3 GiB);
  `[1]` `/models` mkdir/enumerate; `[3]` negative tests (corrupted payload →
  CRC32 FAIL reported cleanly, bad magic → rejected, missing file → FR_NO_FILE,
  no hang); `[5]` cleanup leaves the card exactly as found (0 files remain).
- `[2]` synthetic MVL1 round-trip: 262 144 B written DRAM→card→DRAM, **CRC32
  OK, byte-exact vs staging (0/262 144 differ)**. Throughput (M85 DWT @ 30 MHz,
  FatFs calls only): **write 1.07–1.13 MB/s, SD→DRAM load 1.63 MB/s** — matching
  the Phase 0.3 `sdio_perf` figures, so a ~4 MB model loads in ~2.6 s as planned.
- `[6]` **SD-start user-model section (added 23 Dec)** — the real flow per the
  FW-LLM-001 direction: the model starts on the FAT32 card (host-loaded), never
  flash (real models will outgrow it). Section [6] opens
  `0:/models/<8.3 name of MODEL=>` (e.g. `W1_TEST.MVL`), streams it SD→DRAM
  and verifies the MVL1 header + CRC32; strictly read-only (never sets
  `created_real`, so cleanup cannot delete the user's file) and skips
  informationally when absent. **Real-model load VERIFIED 23 Dec:** with
  `models/W1_TEST.MVL` (209 824 B) loaded by the operator, section [6] streams
  it SD→DRAM with **CRC32 OK (0x5d961305)**, header identity matching w1_test
  (221 184 MACs, input 288 B, output 768 B, arena 2 112 B), load
  **1.60–1.64 MB/s** over consecutive runs; cleanup leaves the user file intact
  (`/models scan: 1 file(s) remain`). Absent-file skip path also verified (the
  full test still PASSes and prints the exact enable hint). Section [4] flash
  round-trip remains the APPEND_MODEL convenience path for tiny test models.

**Root cause of the apparent content-dependent data corruption (settled 23
Dec): a bug in `slm_demo`'s own `stream_file_to_window()` read loop, not the
hardware.** The loop called `f_read(&slm_fil, win, chunk, &br)` with the
destination pinned at `win` instead of `win + ofs`, so every 32 KiB chunk
overwrote `win[0..32K]` and the buffer ended up holding the file's *last* chunk
(the rest stale/sentinel). FatFs `f_read` fills the caller's buffer from its base
on every call, so the destination must advance with the file offset. The fix is
one line (`win` → `win + ofs`). This explains every observed symptom: the
"corruption" was `content ^ 0x80`-looking only for content that is *not*
invariant under a 0x38000-byte (last-chunk) offset shift — the `i^(i>>8)`
pattern isn't, while the ramp (`i&0xFF`, and 0x38000 ≡ 0 mod 256) and constant
fills are, which is why those "looked faithful" and the pattern "corrupted".
Single-`f_read` reads (D9/D7) and `sdio_perf` were always byte-exact. The
SDIO controller DMA, DRAM and FatFs paths are faithful for all content; the
`sdio_tests`/`sdio_regs`/`sdio_perf` cross-checks (all PASS, same
`TST_PATTERN`) had already shown the hardware was clean. **Lesson: a chunked
`f_read` loop must offset the destination buffer by the running file offset.**

### Phase 2 — Fully-connected model executes on the NPU from DRAM

**Status 2 (23 Dec): PROVEN on hardware — `w1_test` runs on the NPU with
weights fetched directly from DRAM, end-to-end from the SD card.** Section [7]
of `apps/slm_demo` passes fully for both models (`w1_test` and the A/B control
`hello_world_int8`): [7a] (command fetch from SRAM) 6/6 vectors, [7b] (command
fetch from DRAM — the full SD→DRAM→NPU path) 6/6 vectors, benchmark 600/600
outputs, max |diff| 0–1 (tolerance 2). w1_test: 0.179 cycles/MAC (PMU),
~167 MMAC/s at the 30 MHz NPU clock (= system clock, settled 23 Dec),
~2.0 ms/inference wall —
weight-bandwidth-bound (~209 KB of weights streamed from DRAM per inference,
~104 MB/s, matching the Phase 0 NPU↔DRAM bandwidth). Two findings closed the
debug:

- **The weight-base convention was the bug behind the whole hang/garbage
  saga.** The Vela stream's weight offsets are **0-based from the weight
  base** (same convention as `u85_model`: `weight_base = image +
  weight_offset`). Pointing `BASEP_ARRAY[weight_region]` at the *image base*
  (`0x9000_0000`) instead of the weights themselves (`+0x1C0`) made the NPU
  read the MVL1 header + command stream as "weights" → garbage outputs and a
  wedged NPU. One line fixed it; `QCONFIG`/`REGIONCFG` were never the problem.
- **All three U85 AXI ports (SRAM0, SRAM1, EXT) see the same system address
  map** (integration fact): port routing is a traffic-steering choice, not a
  correctness one. The arrangement used in [7] is the maximum-traffic one:
  weights (DRAM `0x9000xxxx`) → EXT port (`REGIONCFG` region-0 field = 1),
  feature-map arena (SRAM `0x3000xxxx`) → SRAM port, command fetch per
  variant. Both `REGIONCFG=0x0` and `0x1` pass; w1_test throughput is
  identical (weight streaming from DRAM is the bottleneck, not NPU port
  saturation) — the split layout matters for larger models.

1. ~~**Vela memory mode for DRAM weights.**~~ **Not needed:** the command
   stream's addresses are region-relative, so weights-in-DRAM requires only
   the `BASEP` fix above — no recompilation. The
   `[Memory_Mode.MilliSoC_Dram]` section added to `millisoc_vela.ini` is
   cosmetic (kept for documentation of the intended placement).
2. **Compile + run `w1_test`:** ~~`make model MODEL=w1_test
   VELA_MEMORY_MODE=MilliSoC_Dram`~~ run from the SD-loaded DRAM copy with
   the weight region base mapped to `0x9000_0000+weight_offset` — **done,
   6/6 vectors, max |diff| 0–1** (both [7a] and [7b] command-fetch variants).
3. **Benchmark:** ~~MMAC/s and PMU cycles/MAC vs the SRAM-copy mode~~ —
   **done:** 0.179 cycles/MAC, ~2.0 ms/inference wall (weight-bandwidth-bound
   at ~104 MB/s of DRAM weight traffic); compare against `u85_model`'s
   SRAM-copy mode (hello_world: 2.796 cycles/MAC — different model, not
   directly comparable; the w1_test comparison is item 4's scale probe).
4. **Scale probe (optional but recommended before the transformer):** build a
   larger dense model (few hundred K params, e.g. 768→3072) and repeat, to
   confirm sustained DRAM weight streaming does not collapse throughput.
   **Not yet done** — natural first step of Phase 3 prep.

**Exit criteria (MET 23 Dec):** NPU reads weights from DRAM correctly at
measured throughput; the full memory architecture (SD→DRAM→U85) is proven with
a real model. This closes the FW-U85-001 memory-route question for the DRAM
path.

### Phase 3 — TinyStories model preparation (host-side)

1. **Choose the starter model:** TinyStories-1M (hidden 64, 8 layers — smallest
   serious option; 33M is a Phase 5 stretch). Download from HF, record SHA-256
   per the `models/README.md` convention.
2. **Quantise:** full-integer int8 PTQ via the TFLite converter with a
   representative dataset drawn from TinyStories training text; export the
   `.tflite`; record sizes. (If a suitably licensed pre-quantised export
   exists, evaluate it instead — record the decision.)
3. **Partition spec:** from the Vela op audit, enumerate the CPU-side ops
   (expected: LayerNorm, Softmax, GELU, embedding gather, residual adds) and
   define the NPU subgraph boundaries (per-layer QKV/O projections, MLP
   FC layers, LM head). Document as a versioned spec in `models/`.
4. **Tokenizer data:** extract the GPT-Neo BPE vocab + merges files; write the
   host-side reference encoder (Python) that Phase 4 cross-checks against.
5. **Reference outputs:** run the quantised model on the host (LiteRT integer
   kernels) for a fixed prompt set under greedy decoding; save expected token
   streams as test vectors (`models/vectors/`) for regression.

**Exit criteria:** quantised TFLite + partition spec + tokenizer data +
reference vectors all versioned; host-side generation produces coherent
TinyStories-style text (quality gate before any on-target work).

**Status: MET (24 Dec).** All five items done:

1. **Model:** HF `roneneldan/TinyStories-1M` (checkpoint sha256 in
   `models/tinystories_1m/PROVENANCE.txt`); torch rebuild cross-checked against
   the HF implementation (6.4e-5), TF graph vs torch (1.33e-4).
2. **Quantise:** own PTQ (no pre-quantised export exists — decision recorded).
   Two variants: **dynamic** (int8 per-tensor weights, fp32 activations —
   SHIPPED, sha256 `33F4F89E…`) and fullint (diagnostic, `6C97095B…`,
   MASK=−200). Quality gate: dynamic generates coherent TinyStories-style text
   on all three diag prompts. Key finding: per-tensor int8 activations
   collapse the attention-scores tensor (step = (max−MASK)/254 ≈ 4.0 at
   MASK=−1000 → uniform attention → word salad); quality is non-monotonic in
   MASK and no mask value rescues fullint — hence dynamic is the reference.
3. **Partition spec:** `models/tinystories_1m_partition_spec.md` — Vela op
   audit of both variants (dynamic: fp32 activations violate the U85
   feature-map dtype constraint → everything CPU; fullint: everything NPU
   except one DEQUANTIZE at the output boundary), on-target partition table
   (§4: M85 keeps attention scores + softmax in int32; NPU runs QKV/O/FC/
   lm_head matmuls).
4. **Tokenizer data:** `models/bpe_reference.py` — pure-Python byte-level BPE
   (no tokenizers/HF dependency at encode time). Matches the `tokenizers`
   library 0-mismatch on encode AND decode over the 13-string corpus,
   including the 64 KiB training sample — which required reproducing the
   library's special-token-string splitting behaviour (id 50256 appears
   literally in the training text at story separators; documented in spec §5).
5. **Reference outputs:** `models/vectors/tinystories_1m_dynamic.h`
   (`models/gen_llm_vectors.py`, deterministic): 3 prompts × 48 greedy-decode
   tokens, model SHA-256 provenance in the header.

**Important consequence for Phase 4:** neither TFLite variant compiles to a
Vela raw stream (RawWriter rejects both — fp32 activations / DEQUANTIZE).
The whole-graph-NPU path is closed by the audit; coherent on-target
generation must use the partitioned runtime (§4 of the spec), where only the
integer matmul subgraphs go through the NPU.

### Phase 4 — M85 runtime and on-target generation

**Status 4.2 (24 Dec): tokenizer PROVEN on hardware.** `libs/common/bpe/
bpe_tokenizer.{h,c}` — M85 byte-level BPE (id-space merge loop, open-addressed
pair→rank hash, ASCII-scoped pretok reproducing the GPT-2 regex's ordered
alternation / space absorption / `\s+(?!\S)` backtracking). Tables (~400 KB)
are SD-hosted (`models/tinystories_1m/bpe_tables.bin` → card
`/models/TINYTOK.BIN`), streamed SD→DRAM by `apps/bpe_check`, which cross-checks
the 24-string corpus (`models/tinystories_1m/bpe_corpus.h`, generated by
`models/gen_tokenizer_tables.py`) against the Phase 3 reference: **0 mismatches**
(token count + FNV-1a hash per string, incl. the 32 KiB training sample and the
special-token-string splits). Pretok algorithm additionally validated host-side
against the ground-truth regex (6,045 strings, 0 mismatches —
`models/diag_pretok_translit.py`). Two traps found the hard way: (1) the M85
image must fit the 64 KiB ITCM — `tools/concat_hex.py` now fails the build if
the M image exceeds it (an overflowing image bricks boot: ITCM-preload DMA
error → R5 "Unknown IRQ on CH0!" flood, M85 silent); hence the corpus training
sample is a 32 KiB slice (`SAMPLE_SLICE` in the generator). (2) the blob stores
merges as interleaved (key, result) pairs — the C parser must match. Remaining
Phase 4 items: 4.1 DRAM layout manager, 4.3 forward loop, 4.4 sampling, 4.5
UART front-end, 4.6 regression mode.

**Status 4.1+ (24 Dec): DRAM layout manager + weight extraction DONE (host-
verified); NPU matmul subgraph shape acceptance PROVEN.** 4.1:
`libs/common/slm/slm_dram_layout.h` is the single source of truth for the
on-target DRAM map (architecture-driven region sizes, cumulative fixed offsets,
`_Static_assert` overlap/budget checks); `models/extract_slm_weights.py` extracts
the canonical weights from the checkpoint (clean names + full wpe — the graph-
optimised tflite mangles names and truncates wpe to [:256]), quantises per-tensor
asymmetric int8, packs them into the exact layout and writes
`models/tinystories_1m/on_target/slm_weights.bin` (8,521,216 B) + manifest.
Cross-check: **all 74 int8 regions dequantise within half a scale step** of the
checkpoint. DDR4 capacity settled by RTL recon: 4 GiB module (Micron
MTA4ATF51264HZ-2G6), **512 MiB software-visible** at 0x9000_0000 (Vivado
`range 512M`, `fpga/ARM_MPS3/create_ddr.tcl:28`) — the 8.13 MiB layout is 1.6 %
of the window. NPU matmul shapes (4.3 prep, `models/build_npu_subgraphs.py`):
**Vela 5.2.0 / Ethos-U85-128 accepts every distinct matmul**, incl. the risky
lm_head 64→50257 (SRAM feature-map/arena just **49.16 KiB** — fits the 128 KiB
shared SRAM; weight-bandwidth-bound as predicted: 1.26 M DRAM-access cycles ≫
202 K NPU cycles; qkv_fused 64→192, out_proj 64→64, fc1 64→256, fc2 256→64 all
compile). Next: M85 orchestration of the per-subgraph command streams + the
integer forward loop (attention scores/softmax in int32 per spec §4).

**Status 4.3+ (24 Dec): ON-TARGET GENERATION PROVEN — fluent English on all
three prompts.** `libs/common/slm/slm_fwd.{h,c}` (cd31ef4) is the bit-exact M85
port of `models/sim_forward_int.py` (Q16 activations, integer LN/GELU/softmax,
NPU matmuls via a caller-supplied `run_npu` callback); `apps/slm_demo` section
[8] wires it end to end: master blob SD→DRAM (9,163,008 B @ 1.634 MB/s, CRC32
verified on-target against `slm_blob_info.h`), 3 prompts × 48 greedy tokens,
**5,643 NPU calls / 171 steps, zero faults, deterministic across runs**; prompt
0 matches the host reference for its first 4 tokens before greedy-chaos
divergence, and all three generated streams decode to coherent English
(`models/decode_llm_gen.py`). Two producer bugs fixed on the way: `build_slm_npu.py`
was storing the Vela **COP1 driver payload** verbatim (QBASE needs the stripped
register stream — `strip_driver_payload` now applied) and the I/O tensor offsets
(`input_offset`/`output_offset`: the stream reads the IFM at region+offset and
writes the OFM at region+0) are now recorded in the manifest + `slm_fwd_const.h`
tables. Throughput: ~4.0 M cycles/step (1.109 cycles/MAC, 27 MMAC/s wall) —
weight-bandwidth-bound as predicted (4.15 MB of weights/token), but effective
~31 MB/s vs w1_test's ~105 MB/s (33 per-step subgraph calls + the 3.7 MB lm_head
call): tuning headroom, not a correctness issue. Remaining Phase 4 items: 4.4
sampling (temperature/top-k), 4.5 UART front-end, 4.6 regression-mode polish.

1. **DRAM layout manager:** fixed-offset reservation for weights, per-subgraph
   command streams, KV cache, activations, tokenizer tables; size checks at load
   time that fail loudly (`Model image FAIL` style) rather than corrupting
   neighbours.
2. **Tokenizer in C:** byte-level BPE encode (vocab lookup + merges) with the
   DRAM-resident tables; cross-check token-for-token against the Phase 3 Python
   reference on a corpus.
3. **Forward loop (greedy first):** per token — embedding lookup (M85) → per
   layer: LayerNorm (M85) → QKV projection (NPU) → attention scores + integer
   softmax (M85; honour the window-256 local layers) → O projection (NPU) →
   residual (M85) → LayerNorm → MLP FC1/FC2 (NPU) → GELU (M85, fixed-point) →
   residual → final LN → LM head (NPU) → argmax (M85). Synchronous `STATUS`
   polling per subgraph to start (as `u85_model`); move to IRQ-driven dispatch
   only if per-subgraph call overhead is proven to matter.
4. **Sampling:** greedy/argmax first; temperature + top-k afterwards. Stop on
   EOS (token 50256) or a max-tokens bound (every loop bounded — timeout is
   FAIL).
5. **UART interactive front-end:** M85 line editing over `UartGetc()` (echo,
   backspace, Enter = generate); host bridge script `tools/llm_terminal.py`
   (pyserial, COM3 @ 250000 baud) for a comfortable terminal experience.
6. **Regression mode:** non-interactive run — fixed prompt file on the SD card →
   generated text compared against the Phase 3 host reference (exact match under
   greedy decoding); add to `tools/run_fpga_regression.sh`.

**Exit criteria:** coherent text generated on hardware from a UART prompt;
tokens/s recorded; regression mode PASS; interactive demo works end-to-end.

### Phase 5 — Characterisation, demo polish, stretch goals

1. **Performance table:** tokens/s vs context length; NPU PMU cycles/token and
   effective MAC-array utilisation; M85-vs-NPU time split; DRAM bandwidth;
   SD load time. Record in the board profile / README.
2. **Demo polish:** boot banner, prompt UX, bounded generation, clean FAIL
   paths.
3. **Stretch — TinyStories-33M** (hidden 768): ≈38.6 MB int8 embedding alone;
   confirm DRAM capacity first; M85 attention cost grows (head_dim 48);
   evaluate the R5 attention co-processor over MHU (both MHU instances are
   verified by `mhu_tests`) and enabling the M85 D-cache with proper
   clean/invalidate maintenance for DRAM bandwidth.
4. **Stretch:** beam search / sampling UX, multiple prompts, persistent
   conversation (KV cache retention across prompts).

## 4. Build and tooling changes (summary)

* `apps/slm_demo/` (new app; M85 + R5 stub) + Makefile `APP_EXTRA_M_SRCS`
  block mirroring `sdio_tests`.
* `models/millisoc_vela.ini`: new `[Memory_Mode.MilliSoC_Dram]` section
  (selected with the existing `VELA_MEMORY_MODE` variable — no Makefile change
  needed for that).
* `models/vectors/w1_test.h` (Phase 1), LLM partition spec + reference token
  vectors (Phase 3).
* `tools/gen_test_vectors.py` reuse; new `tools/llm_terminal.py`; host-side
  quantisation/reference scripts under `models/` or `tools/`.
* No QSPI flash layout change: models live on the SD card; `APPEND_MODEL`
  stays available for the small test models.
* No RTL edits from this repo. If Phase 0 finds a bus-routing gap, the fix is
  proposed to the RTL project and applied only with explicit user permission
  (agent write boundary).

## 5. Risks and mitigations

| Risk | Impact | Mitigation |
|---|---|---|
| U85 AXI master cannot reach DRAM | Whole plan blocked at Phase 0 | Phase 0 gate; RTL change request proposed, not applied; SRAM-copy fallback would cap model size at ~128 KiB — not viable for an LLM, so the RTL question must be answered early |
| Vela op support worse than expected for the exported graph | More CPU-side ops, slower M85 path | Phase 0.5 op audit before committing to a partition; partition spec is versioned and revisitable |
| M85 attention at 30 MHz, no FPU, D-cache off | Tokens/s dominated by M85 at long context | Integer softmax with lookup tables; window-256 local layers already bound most attention; short-context demo; stretch: R5 co-processor, D-cache on with maintenance |
| int8 PTQ quality on a small model | Incoherent output | Representative-dataset PTQ; host-side quality gate (Phase 3) before on-target work; per-channel quantisation or higher-precision LM head as fallback |
| SD throughput lower than expected | Long model load times | Measure in Phase 0.3; SDIO DMA→DRAM if routing allows; models are single-MB scale, seconds-scale loads are acceptable |
| Per-token NPU subgraph call overhead (8 layers × several subgraphs) | Tokens/s ceiling | Measure first (Phase 4.3); consolidate subgraphs or batch layers if the command stream allows |
| Shared SRAM capacity ambiguity (64 vs 128 KiB) | Arena overflow | Phase 0.4 resolves it against the bitstream before budgets are fixed |

## 6. Open questions

* ~~Does the U85 AXI master actually route to `0x9000_0000` on the current
  bitstream, and at what bandwidth vs the SRAM port?~~ **ANSWERED (22 Dec,
  FW-LLM-001 Phase 0.1, `u85_tests` on hardware): YES — both directions,
  data-verified, under both MEM_ATTR candidates (SRAM-port 0x0 and EXT-port
  0x4); ~115–130 MB/s wall for small-copy DMA (M85 DWT @ 30 MHz; overhead-
  dominated at 128 KiB/pass, so treat as a floor, not a ceiling). The biggest
  plan risk is retired: no RTL change needed for DRAM-resident weights.**
  Follow-up: ~~PMU cycle counts imply a ~30 MHz NPU/PMU clock, not the assumed
  8 MHz — settle the real NPU clock before throughput maths (Phase 4.3).~~
  **SETTLED (23 Dec, user-confirmed): NPU clock = system clock = 30 MHz**
  (the 8 MHz figure was the previous bitstream's clock); all clock-defaulted
  throughput defines in the U85 apps updated to 30 MHz.
* ~~Can the SDIO internal DMA target DRAM, or is CPU-driven loading the norm?~~
  **ANSWERED (22 Dec, FW-LLM-001 Phase 0.2, `apps/sdio_dram` on hardware):**
  both directions work through the controller's internal DMA — reads (card→DRAM,
  byte-exact vs an SRAM control read) and, on the `LGFIFO=15` bitstream, the
  WRMULTI + controller-DMA write (DRAM→card, `SDMULTI=1`, 8 KiB
  data-verified by read-back). The write path hung at `LGFIFO=9`; the minimum
  LGFIFO for writes is being swept by the user. CPU-driven loading is not the
  norm — it was only a bring-up workaround, now retired. For the demo's model
  *load* (SD→DRAM) the read path is what matters and it works.
* What is the real usable DRAM capacity on the board profile? (FW-MEM-003)
* Will Vela accept the exported TinyStories graph per-subgraph, and which ops
  fall back to CPU? (Phase 0.5 / Phase 3.3)
* TinyStories-1M vs 33M as the public demo headline — decide after Phase 5
  characterisation.

## 7. Out of scope (for this plan)

* QSPI-based model storage (flash stays firmware/boot-only).
* M85 FPU work (the configuration is integer-MVE-only; `fpu_tests` was removed
  as obsolete).
* Fine-tuning / training on target; speculative decoding; multi-user serving.
* R5 attention offload (stretch only, Phase 5).