# Audited Benchmarks — `gnewp` v0.2.2 (RCRE v2.7.0) vs GNU Parallel

**This file is the single source of truth for all performance claims** (the README, the
E-Book, and the project website cite these numbers). Every row is reproducible with the
exact commands in §6. Companion: [`architecture.md`](./architecture.md) explains the
engine; [`../comparison.md`](../comparison.md) covers CLI compatibility.

## What this tool has been tested on

| Device | Hardware | OS / Toolchain | Test suite (26 suites) | Sanitizer / Fuzz | Bench |
| :--- | :--- | :--- | :---: | :---: | :---: |
| **Apple M5 Max** (macOS) | 18 logical (6P+12E), 128 GiB unified | macOS, Apple Clang, `-std=c2x -O3` | ✅ 26/26 (492) | ✅ ASan+UBSan+LSan + 25k fuzz | ✅ Full A/B vs GNU `20261122` |
| **`dlbox`** (x86-64 AVX2 + NVML) | Threadripper 2950X (16C/32T), 61.9 GiB, **RTX 5060 Ti** | Ubuntu 26.04, GCC 15.2.0 | ✅ 26/26 (492) | ✅ ASan+UBSan\* + 25k fuzz | ✅ Solo + static + real NVML |
| **Edge Cluster RPi 4 (`rpi01`–`rpi04`)** | 4× Cortex-A72 (`rpi01` 7.8, `rpi02` 3.8, `rpi03`/`rpi04` 0.9 GiB) | Debian 12, Clang 16.0.6 / aarch64 | ✅ 4× 26/26 (**1,968**) | ⚠️ RPi4 ASan mmap quirk‡ | ✅ Full A/B vs GNU `20221122` (`rpi01`) |
| **Edge Cluster Jetson Nano (`jetson4GB`, `jetson2GB`)** | 4× Cortex-A57 (4.0 / 2.0 GiB), kernel 4.9.337-tegra | Ubuntu 18.04, conda GCC 13.4.0 | ✅ 2× 26/26 (**984**) | — | ✅ Solo (`jetson4GB` + `jetson2GB`) |
| **Raspberry Pi 5 (`rpi5ai`)** | 4× Cortex-A76 @ 2.4 GHz, 15.8 GiB LPDDR4X | Debian 13, GCC 14.2.0 / aarch64 | ✅ 26/26 (492) | ✅ ASan+UBSan\* + 25k fuzz | ✅ Full A/B vs GNU `20240222` + static |

**Total freshly verified on `gnewp 0.2.2` + `RCRE v2.7.0` (`dist/rcre_core.h`):** **9 devices, 234/234 suites, 4,428/4,428 assertions passing** across ARM64 macOS, x86-64 AVX2 Linux (with real NVIDIA NVML), ARM64 Cortex-A76 Debian 13, ARM64 Cortex-A72 Debian 12, and ARM64 Cortex-A57 Ubuntu 18.04.

**Notes:**
- \* **GCC LeakSanitizer:** On `dlbox` and `rpi5ai`, ASan and UBSan ran with `detect_leaks=0` and reported **0 memory errors and 0 UB**, and all 25k fuzz iterations passed. Default GCC LSan on `dlbox` flagged (a) a 56-byte internal allocation inside `libnvidia-ml.so.1` triggered because `reactor.c` calls `gnp_gpu_init()` unconditionally even without `--gpus` (see §5), and (b) pre-existing unfreed `run_cmd_capture` buffers in `tests/test_gnewp.c`.
- ‡ **Debian 12 RPi 4 `clang-16` ASan:** Failed at runtime with `sanitizer_allocator_primary64.h:133` (`vm.mmap_rnd_bits` kernel mapping check), a known RPi4/Debian 12 toolchain/kernel incompatibility.

**Version pins (fresh runs):** `gnewp 0.2.2 [RCRE 2.7.0]` (local `8a08e0a` + `<fcntl.h>` fix in `src/cli/args.c` and portable `command -v true` in `benchmarks/bench_vs_gnu.sh`) · GNU Parallel `20261122` (Homebrew, M5 Max) · GNU Parallel `20240222` (Debian apt, `rpi5ai`) · GNU Parallel `20221122` (Debian apt, `rpi01`). Solo runs indicate GNU Parallel is not installed on that host. Every throughput row is verified by **completed-work equality** (byte-identical or count-identical output).

---

## 1. Part A — Apples-to-Apples Orchestration (identical child processes)

### A1 · Cold 1-Job Startup (`true ::: 1`) — engine overhead only

| Device | `gnewp` | GNU parallel | Speedup | Peak RSS (`gnewp` / GNU) |
| :--- | ---: | ---: | ---: | :--- |
| **M5 Max** (RCRE 2.7.0) | **5.1 ms** | 130.8 ms | **25.6×** | **1,872 KiB** / 23,824 KiB (**12.7× leaner**) |
| **`dlbox`** (RCRE 2.7.0, solo)\* | **45.3 ms\*** | — | — | **28,700 KiB\*** / — |
| **RPi 4 `rpi01`** (RCRE 2.7.0) | **4.9 ms** | 309.2 ms | **63.1×** | **1,664 KiB** / 18,432 KiB (**11.1× leaner**) |
| **Jetson `jetson4GB`** (RCRE 2.7.0, solo) | **7.2 ms** | — | — | n/a (no `/usr/bin/time`) |
| **Jetson `jetson2GB`** (RCRE 2.7.0, solo) | **6.8 ms** | — | — | n/a (no `/usr/bin/time`) |
| **RPi 5 `rpi5ai`** (RCRE 2.7.0) | **1.4 ms** | 102.8 ms | **73.4×** | **1,568 KiB** / 18,528 KiB (**11.8× leaner**) |

\* On `dlbox`, `gnp_gpu_init()` unconditionally loads `libnvidia-ml.so.1` and calls `nvmlInit_v2()` even when `--gpus` is not passed, adding ~40 ms and ~26.5 MiB RSS to cold startup (see §5).

### A2 · 1,000 Short CLI Tasks (`-j 12 true :::: list_1000.txt`)

| Device | `gnewp` | GNU parallel | Speedup |
| :--- | ---: | ---: | ---: |
| **M5 Max** (RCRE 2.7.0) | **132.8 ms** | 2,496.1 ms | **18.8×** |
| **`dlbox`** (RCRE 2.7.0, solo) | **365.1 ms** | — | — |
| **RPi 4 `rpi01`** (RCRE 2.7.0) | **578.7 ms** | 7,612.8 ms | **13.2×** |
| **Jetson `jetson4GB`** (RCRE 2.7.0, solo) | **655.1 ms** | — | — |
| **Jetson `jetson2GB`** (RCRE 2.7.0, solo) | **648.2 ms** | — | — |
| **RPi 5 `rpi5ai`** (RCRE 2.7.0) | **178.3 ms** | 2,499.8 ms | **14.0×** |

### A3 · Cartesian 50×8 + Path Modifiers (`-j 12 -k echo '{1/.}:{2}'`, 400 ordered jobs)

| Device | `gnewp` | GNU parallel | Speedup | Output check |
| :--- | ---: | ---: | ---: | :--- |
| **M5 Max** (RCRE 2.7.0) | **232.4 ms** | 1,079.8 ms | **4.6×** | 400/400, byte-identical |
| **`dlbox`** (RCRE 2.7.0, solo) | **192.7 ms** | — | — | 400/400 verified |
| **RPi 4 `rpi01`** (RCRE 2.7.0) | **250.8 ms** | 3,166.1 ms | **12.6×** | 400/400, byte-identical |
| **Jetson `jetson4GB`** (RCRE 2.7.0, solo) | **270.6 ms** | — | — | 400/400 verified |
| **Jetson `jetson2GB`** (RCRE 2.7.0, solo) | **272.2 ms** | — | — | 400/400 verified |
| **RPi 5 `rpi5ai`** (RCRE 2.7.0) | **73.6 ms** | 1,092.4 ms | **14.8×** | 400/400, byte-identical |

### A4 · 500-Row TSV Cohort (`--colsep '\t' -j 12 -k`, `/bin/sh` active on both)

| Device | `gnewp` | GNU parallel | Speedup | Output check |
| :--- | ---: | ---: | ---: | :--- |
| **M5 Max** (RCRE 2.7.0) | **130.4 ms** | 1,339.2 ms | **10.3×** | 500/500, byte-identical |
| **`dlbox`** (RCRE 2.7.0, solo) | **181.5 ms** | — | — | 500/500 verified |
| **RPi 4 `rpi01`** (RCRE 2.7.0) | **302.7 ms** | 3,958.1 ms | **13.1×** | 500/500, byte-identical |
| **Jetson `jetson4GB`** (RCRE 2.7.0, solo) | **322.2 ms** | — | — | 500/500 verified |
| **Jetson `jetson2GB`** (RCRE 2.7.0, solo) | **319.9 ms** | — | — | 500/500 verified |
| **RPi 5 `rpi5ai`** (RCRE 2.7.0) | **70.6 ms** | 1,378.3 ms | **19.5×** | 500/500, byte-identical |

### A5 · 256 MiB Server Log `--pipe` (`--block 16M -j 12 grep -c ERROR`)

| Device | `gnewp` | GNU parallel | Speedup | Throughput |
| :--- | ---: | ---: | ---: | :--- |
| **M5 Max** (RCRE 2.7.0) | **79.7 ms** | 268.0 ms | **3.4×** | **3.16** / 0.94 GiB/s |
| **`dlbox`** (RCRE 2.7.0, solo) | **154.0 ms** | — | — | **1.63 GiB/s** |
| **RPi 4 `rpi01`** (RCRE 2.7.0) | **440.7 ms** | 2,184.1 ms | **5.0×** | **0.57** / 0.12 GiB/s |
| **Jetson `jetson4GB`** (RCRE 2.7.0, solo) | **391.5 ms** | — | — | **0.64 GiB/s** |
| **Jetson `jetson2GB`** (RCRE 2.7.0, solo) | **379.9 ms** | — | — | **0.66 GiB/s** |
| **RPi 5 `rpi5ai`** (RCRE 2.7.0) | **165.6 ms** | 742.8 ms | **4.5×** | **1.52** / 0.34 GiB/s |

All runs: `matches = 1,310,720` verified. Absolute throughput tracks memory bandwidth across unified memory (M5 Max), DDR4 (Threadripper), LPDDR4X (RPi 5), and LPDDR4 (RPi 4 / Jetson Nano); the speedup ratio vs GNU Parallel stays firmly in **3.4–5.0×**.

### A6 · 300 Per-Item Python Tasks (`-j 6`) — child-cost-dominated class

| Device | `gnewp` (300 procs) | GNU parallel (300 procs) | Speedup |
| :--- | ---: | ---: | ---: |
| **M5 Max** (RCRE 2.7.0) | **461.9 ms** | 932.5 ms | **2.0×** |
| **`dlbox`** (RCRE 2.7.0, solo) | **820.6 ms** | — | — |
| **RPi 4 `rpi01`** (RCRE 2.7.0) | **8,400.2 ms** | 10,288.0 ms | **1.2×** |
| **Jetson `jetson4GB`** (RCRE 2.7.0, solo) | **10,317.5 ms** | — | — |
| **Jetson `jetson2GB`** (RCRE 2.7.0, solo) | **10,112.4 ms** | — | — |
| **RPi 5 `rpi5ai`** (RCRE 2.7.0) | **2,318.0 ms** | 3,112.3 ms | **1.3×** |

All runs: 300/300 outputs verified. Both engines are bounded by 300 × (fork + Python startup), which is why `--worker` (B2) is the structural fix.

---

## 2. Part B — Domain Extensions & Cold-Start Amortization

### B1 · 192 MiB Atomic 4-Line FASTQ (`--pipe --fastq --block 16M -j 12 → wc -l`)

| Device | `gnewp` (`--fastq`, record-safe) | GNU (`--pipe -L 4`, non-atomic) | Speedup |
| :--- | ---: | ---: | ---: |
| **M5 Max** (RCRE 2.7.0) | **74.1 ms** (**2.25 GiB/s**) | 257.7 ms (0.65 GiB/s) | **3.5×** |
| **`dlbox`** (RCRE 2.7.0, solo) | **144.2 ms** (**1.16 GiB/s**) | — | — |
| **RPi 4 `rpi01`** (RCRE 2.7.0) | **350.0 ms** (**0.48 GiB/s**) | 1,413.2 ms (0.12 GiB/s) | **4.0×** |
| **Jetson `jetson4GB`** (RCRE 2.7.0, solo) | **353.8 ms** (**0.47 GiB/s**) | — | — |
| **Jetson `jetson2GB`** (RCRE 2.7.0, solo) | **340.1 ms** (**0.49 GiB/s**) | — | — |
| **RPi 5 `rpi5ai`** (RCRE 2.7.0) | **164.7 ms** (**1.01 GiB/s**) | 502.4 ms (0.33 GiB/s) | **3.1×** |

All runs: `lines = 4,718,592` verified. `gnewp --fastq` cuts strictly on complete 4-line FASTQ records via SIMD scanning; GNU's `-L 4` can split a record across `--block` boundaries.

### B2 · Persistent `--worker` Pool (300 Python math tasks)

| Device | `gnewp --worker` (6 procs) | vs own per-item (A6) | vs GNU per-item (A6) |
| :--- | ---: | ---: | ---: |
| **M5 Max** (RCRE 2.7.0) | **16.2 ms** | **28.5×** | **57.6×** |
| **`dlbox`** (RCRE 2.7.0, solo) | **70.9 ms** | **11.6×** | — |
| **RPi 4 `rpi01`** (RCRE 2.7.0) | **174.2 ms** | **48.2×** | **59.1×** |
| **Jetson `jetson4GB`** (RCRE 2.7.0, solo) | **230.0 ms** | **44.9×** | — |
| **Jetson `jetson2GB`** (RCRE 2.7.0, solo) | **226.8 ms** | **44.6×** | — |
| **RPi 5 `rpi5ai`** (RCRE 2.7.0) | **49.2 ms** | **47.1×** | **63.3×** |

All runs: 300/300 outputs verified. GNU Parallel has no persistent-worker primitive.

---

## 3. Architecture `--probe` Summaries (RCRE v2.7.0, ABI `0x020000`)

| Node | CPU Brand | SIMD HAL | Topology / Steering | Caches (`L1d` / `L2` / `L3` / line) | RAM | Reactor / Pipe Buffer |
| :--- | :--- | :--- | :--- | :--- | ---: | :--- |
| **M5 Max** | Apple M5 Max | `ARM NEON 128-bit` | `18` (P:`6`, E:`12`, Q:`18`) / Mach QoS | `128 KiB` / `16 MiB` / unknown / `128 B` | `128 GiB` | `kqueue` / OS default |
| **`dlbox`** | AMD Ryzen Threadripper 2950X | `x86 AVX2 256-bit` | `32` (Q:`32`) / homogeneous | `32 KiB` / `512 KiB` / `8 MiB` / `64 B` | `61,859.0 MiB` | `epoll` / `F_SETPIPE_SZ` (1 MiB) |
| **`rpi5ai`** | Cortex-A76 (Generic Host CPU) | `ARM NEON 128-bit` | `4` (Q:`4`) / homogeneous | `64 KiB` / `512 KiB` / `2 MiB` / `64 B` | `16,218.2 MiB` | `epoll` / `F_SETPIPE_SZ` (1 MiB) |
| **`rpi01`** | Cortex-A72 (Generic Host CPU) | `ARM NEON 128-bit` | `4` (Q:`4`) / homogeneous | `32 KiB` / `1 MiB` / unknown / `64 B` | `7,809.9 MiB` | `epoll` / `F_SETPIPE_SZ` (1 MiB) |
| **`rpi02`** | Cortex-A72 (Generic Host CPU) | `ARM NEON 128-bit` | `4` (Q:`4`) / homogeneous | `32 KiB` / `1 MiB` / unknown / `64 B` | `3,791.9 MiB` | `epoll` / `F_SETPIPE_SZ` (1 MiB) |
| **`rpi03` / `rpi04`** | Cortex-A72 (Generic Host CPU) | `ARM NEON 128-bit` | `4` (Q:`4`) / homogeneous | `32 KiB` / `1 MiB` / unknown / `64 B` | `907.1 MiB` | `epoll` / `F_SETPIPE_SZ` (1 MiB) |
| **`jetson4GB`** | Cortex-A57 (Generic Host CPU) | `ARM NEON 128-bit` | `4` (Q:`4`) / homogeneous | `32 KiB` / `2 MiB` / unknown / `64 B` | `3,963.9 MiB` | `epoll` / `F_SETPIPE_SZ` (1 MiB) |
| **`jetson2GB`** | Cortex-A57 (Generic Host CPU) | `ARM NEON 128-bit` | `4` (Q:`4`) / homogeneous | `32 KiB` / `2 MiB` / unknown / `64 B` | `1,979.7 MiB` | `epoll` / `F_SETPIPE_SZ` (1 MiB) |

---

## 4. Real NVML GPU & Static Binary Verification (`dlbox`)

- **Real NVML (`NVIDIA GeForce RTX 5060 Ti`, `libnvidia-ml.so.1`):**
  ```sh
  ./bin/gnewp --gpus --vram-per-job 1G 'echo seq={#} gpu={gpu} cuda=$CUDA_VISIBLE_DEVICES' ::: 1 2 3 4
  ```
  Output: `seq=1 gpu=0 cuda=0`, `seq=2 gpu=0 cuda=0`, `seq=3 gpu=0 cuda=0`, `seq=4 gpu=0 cuda=0` (4/4 verified).
- **Static binary builds:** `make static CC=gcc` succeeded cleanly on both Ubuntu 26.04 (`dlbox`, x86-64) and Debian 13 (`rpi5ai`, aarch64), producing `bin/gnewp-static` (note: linker emits standard glibc warning about `dlopen` in static binaries).

---

## 5. Key Finding — Unconditional NVML Initialization on GPU Hosts

On `dlbox` (the only node with `libnvidia-ml.so.1` installed), **A1 cold start jumped to `45.3 ms` / `28,700 KiB` RSS** — compared to `5.1 ms` / `1,872 KiB` on M5 Max and `4.9 ms` / `1,664 KiB` on `rpi01` — and LeakSanitizer reported a 56-byte internal allocation inside `libnvidia-ml.so.1`.

**Root cause:** `src/sys/reactor.c:139` calls `gnp_gpu_init()` unconditionally even when `--gpus` / `--vram-per-job` are not requested.

**Recommended follow-up fix:** Gate `gnp_gpu_init()` behind `if (cfg->use_gpus)` (so CPU-only runs on NVIDIA workstations/servers never `dlopen` `libnvidia-ml.so.1`, restoring ~5 ms / ~2 MiB cold starts and eliminating the driver's LSan report).

---

## 6. Reproduce

```sh
# Sync to any Linux/ARM64/x86-64 host (gcc >= 13 or clang >= 16):
rsync -az --delete --exclude bin/ --exclude '*.o' --exclude .git/ apps/gnew-parallel/ <host>:~/gnew-parallel/
ssh <host>
cd ~/gnew-parallel
make clean && make all                   # or: CC=clang-16 (Debian 12), CC=gcc (Ubuntu/Debian 13+)
./bin/gnewp --version && ./bin/gnewp --probe
make test                                # 26 suites / 492 assertions
make test-sanitizers                     # ASan + UBSan (Linux GPU hosts: detect_leaks=0 until NVML is lazy)
make fuzz                                # 25k-iteration adversarial parser fuzzer
bash benchmarks/bench_vs_gnu.sh          # full A/B vs GNU Parallel, or solo if absent
```

On Ubuntu 18.04 Jetson Nano nodes (`jetson4GB` / `jetson2GB`), pass the isolated conda-forge GCC 13.4.0 toolchain (`rcre-c23`) with `-Wl,-rpath,<conda_env>/lib`. On Debian 12 RPi 4 (`rpi01`), build with `CC=clang-16`.

---

## 7. Provenance & Hygiene

- Fresh runs: medians of 5 (A1, B2) and 3 (A2–A6, B1) per `benchmarks/bench_vs_gnu.sh` defaults; noise band ±5%.
- `M5 Max` uses GNU Parallel `20261122`; `rpi5ai` uses `20240222`; `rpi01` uses `20221122`.
- No benchmark uses `--worker` *against* GNU Parallel except where explicitly labeled (B2).
- Failing checks are reported explicitly rather than omitted (see `dlbox` LSan note and `rpi01` ASan mmap note above).
