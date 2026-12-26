# Audited Benchmarks — `gnewp` v0.2.2 (RCRE v2.7.0) vs GNU Parallel

**This file is the single source of truth for all performance claims** (the README, the
E-Book, and the project website cite these numbers). Every row is reproducible with the
exact commands in §6. Companion: [`architecture.md`](./architecture.md) explains the
engine; [`../comparison.md`](../comparison.md) covers CLI compatibility.

## Cross-Device Test & Benchmark Summary

All **9 devices** run the identical `gnewp 0.2.2` + **RCRE v2.7.0 (`dist/rcre_core.h`)** codebase with lazy NVML initialization (`gnp_gpu_init()` only when `--gpus` is set), passing **234/234 suites (4,428/4,428 assertions)**, **234/234 sanitizer/UBSan suites**, and **225,000 adversarial parser fuzz iterations** (0 crashes, 0 UB, 0 leaks on ASan+LSan-capable platforms).

| Device | Arch / Compiler | Test Suite | Sanitizer / Fuzz | A1 Cold / RSS | A2 1k CLI | A3 Cart 50×8 | A4 TSV 500 | A5 256M `--pipe` | A6 300 Py | B1 192M FASTQ | B2 `--worker` |
| :--- | :--- | :---: | :---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| **M5 Max** | arm64 / Apple Clang | **26/26 (492)** | **ASan+UBSan+LSan + 25k** | **5.2 ms** / 1,856 KiB (**24.8× / 12.9×**) | **129.5 ms** (**18.8×**) | **208.0 ms** (**5.0×**) | **128.5 ms** (**10.1×**) | **76.4 ms** / 3.29 GiB/s (**3.5×**) | **450.4 ms** (**2.0×**) | **74.6 ms** / 2.24 GiB/s (**3.5×**) | **16.1 ms** (**28.0×** / **57.2×**) |
| **`dlbox`** | x86-64 AVX2 / GCC 15.2 | **26/26 (492)** | **ASan+UBSan+LSan + 25k** | **4.0 ms** / 2,608 KiB (solo) | **370.3 ms** (solo) | **181.3 ms** (solo) | **146.0 ms** (solo) | **116.5 ms** / 2.16 GiB/s (solo) | **786.9 ms** (solo) | **105.5 ms** / 1.58 GiB/s (solo) | **26.7 ms** (**29.5×** own) |
| **`rpi5ai`** | aarch64 A76 / GCC 14.2 | **26/26 (492)** | **ASan+UBSan+LSan + 25k** | **1.4 ms** / 1,616 KiB (**72.9× / 11.5×**) | **180.9 ms** (**14.0×**) | **75.7 ms** (**14.2×**) | **70.2 ms** (**19.8×**) | **163.5 ms** / 1.54 GiB/s (**4.5×**) | **2,324.2 ms** (**1.3×**) | **165.5 ms** / 1.01 GiB/s (**3.1×**) | **48.5 ms** (**47.9×** / **64.4×**) |
| **`rpi01`** | aarch64 A72 / Clang 16 | **26/26 (492)** | **UBSan + 25k**‡ | **4.6 ms** / 1,664 KiB (**67.1× / 11.1×**) | **617.6 ms** (**11.9×**) | **250.7 ms** (**12.6×**) | **301.3 ms** (**13.2×**) | **441.6 ms** / 0.57 GiB/s (**4.8×**) | **8,403.4 ms** (**1.2×**) | **352.5 ms** / 0.47 GiB/s (**4.0×**) | **175.7 ms** (**47.8×** / **58.7×**) |
| **`rpi02`** | aarch64 A72 / Clang 16 | **26/26 (492)** | **UBSan + 25k**‡ | **4.6 ms** / n/a (solo) | **588.4 ms** (solo) | **241.1 ms** (solo) | **295.8 ms** (solo) | **374.6 ms** / 0.67 GiB/s (solo) | **7,957.6 ms** (solo) | **313.0 ms** / 0.53 GiB/s (solo) | **167.2 ms** (**47.6×** own) |
| **`rpi03`** | aarch64 A72 / Clang 16 | **26/26 (492)** | **UBSan + 25k**‡ | **4.7 ms** / n/a (solo) | **626.2 ms** (solo) | **257.1 ms** (solo) | **311.3 ms** (solo) | **429.7 ms** / 0.59 GiB/s (solo) | **8,444.3 ms** (solo) | **349.8 ms** / 0.48 GiB/s (solo) | **174.5 ms** (**48.4×** own) |
| **`rpi04`** | aarch64 A72 / Clang 16 | **26/26 (492)** | **UBSan + 25k**‡ | **4.6 ms** / n/a (solo) | **616.4 ms** (solo) | **253.4 ms** (solo) | **305.1 ms** (solo) | **433.2 ms** / 0.58 GiB/s (solo) | **8,436.1 ms** (solo) | **348.7 ms** / 0.48 GiB/s (solo) | **175.8 ms** (**48.0×** own) |
| **`jetson4GB`** | aarch64 A57 / conda GCC 13.4 | **26/26 (492)** | **UBSan + 25k**‡ | **6.7 ms** / n/a (solo) | **662.2 ms** (solo) | **270.3 ms** (solo) | **324.3 ms** (solo) | **383.3 ms** / 0.66 GiB/s (solo) | **10,147.7 ms** (solo) | **349.0 ms** / 0.48 GiB/s (solo) | **234.2 ms** (**43.3×** own) |
| **`jetson2GB`** | aarch64 A57 / conda GCC 13.4 | **26/26 (492)** | **UBSan + 25k**‡ | **6.4 ms** / n/a (solo) | **644.7 ms** (solo) | **271.1 ms** (solo) | **321.6 ms** (solo) | **382.0 ms** / 0.66 GiB/s (solo) | **10,036.1 ms** (solo) | **341.7 ms** / 0.49 GiB/s (solo) | **223.5 ms** (**44.9×** own) |

- **Speedup ratios** in A1–A6/B1 are vs. the installed GNU Parallel (`20261122` on M5 Max, `20240222` on `rpi5ai`, `20221122` on `rpi01`); `solo` means GNU Parallel is not installed on that host.
- **B2 ratios** show `vs own per-item` (and `vs GNU per-item` where GNU Parallel is installed).
- **‡ Edge cluster ASan note:** On 39-bit VA aarch64 kernels (Debian 12 RPi 4 `rpi01`–`rpi04` with `clang-16`, and Ubuntu 18.04 kernel 4.9 Jetson Nano `jetson4GB`/`jetson2GB` with conda `gcc 13.4`), ASan shadow initialization fails at `sanitizer_allocator_primary64.h:131/133` (`kSpaceBeg = 0x600000000000`). All 6 nodes therefore ran the complete **26/26 UBSan suite + 25,000-iteration UBSan parser fuzzer** cleanly.
- **`n/a` RSS** indicates `/usr/bin/time` is not installed on that host.

**Version pins:** `gnewp 0.2.2 [RCRE 2.7.0]` (with lazy NVML init, Linux `<fcntl.h>` in `--probe`, and portable `type -P true` in `benchmarks/bench_vs_gnu.sh`). Every throughput row is verified by **completed-work equality** (byte-identical or count-identical output).

---

## 1. Part A — Apples-to-Apples Orchestration (identical child processes)

### A1 · Cold 1-Job Startup (`/usr/bin/true ::: 1` or `/bin/true ::: 1`) — engine overhead only

| Device | `gnewp` | GNU parallel | Speedup | Peak RSS (`gnewp` / GNU) |
| :--- | ---: | ---: | ---: | :--- |
| **M5 Max** | **5.2 ms** | 129.1 ms | **24.8×** | **1,856 KiB** / 23,856 KiB (**12.9× leaner**) |
| **`dlbox`** (solo) | **4.0 ms** | — | — | **2,608 KiB** / — |
| **`rpi5ai`** | **1.4 ms** | 102.0 ms | **72.9×** | **1,616 KiB** / 18,544 KiB (**11.5× leaner**) |
| **`rpi01`** | **4.6 ms** | 308.8 ms | **67.1×** | **1,664 KiB** / 18,432 KiB (**11.1× leaner**) |
| **`rpi02`** (solo) | **4.6 ms** | — | — | n/a |
| **`rpi03`** (solo) | **4.7 ms** | — | — | n/a |
| **`rpi04`** (solo) | **4.6 ms** | — | — | n/a |
| **`jetson4GB`** (solo) | **6.7 ms** | — | — | n/a |
| **`jetson2GB`** (solo) | **6.4 ms** | — | — | n/a |

### A2 · 1,000 Short CLI Tasks (`-j 12 <true> :::: list_1000.txt`)

| Device | `gnewp` | GNU parallel | Speedup |
| :--- | ---: | ---: | ---: |
| **M5 Max** | **129.5 ms** | 2,436.9 ms | **18.8×** |
| **`dlbox`** (solo) | **370.3 ms** | — | — |
| **`rpi5ai`** | **180.9 ms** | 2,529.0 ms | **14.0×** |
| **`rpi01`** | **617.6 ms** | 7,344.5 ms | **11.9×** |
| **`rpi02`** (solo) | **588.4 ms** | — | — |
| **`rpi03`** (solo) | **626.2 ms** | — | — |
| **`rpi04`** (solo) | **616.4 ms** | — | — |
| **`jetson4GB`** (solo) | **662.2 ms** | — | — |
| **`jetson2GB`** (solo) | **644.7 ms** | — | — |

### A3 · Cartesian 50×8 + Path Modifiers (`-j 12 -k echo '{1/.}:{2}'`, 400 ordered jobs)

| Device | `gnewp` | GNU parallel | Speedup | Output check |
| :--- | ---: | ---: | ---: | :--- |
| **M5 Max** | **208.0 ms** | 1,048.4 ms | **5.0×** | 400/400, byte-identical |
| **`dlbox`** (solo) | **181.3 ms** | — | — | 400/400 verified |
| **`rpi5ai`** | **75.7 ms** | 1,076.2 ms | **14.2×** | 400/400, byte-identical |
| **`rpi01`** | **250.7 ms** | 3,149.1 ms | **12.6×** | 400/400, byte-identical |
| **`rpi02`** (solo) | **241.1 ms** | — | — | 400/400 verified |
| **`rpi03`** (solo) | **257.1 ms** | — | — | 400/400 verified |
| **`rpi04`** (solo) | **253.4 ms** | — | — | 400/400 verified |
| **`jetson4GB`** (solo) | **270.3 ms** | — | — | 400/400 verified |
| **`jetson2GB`** (solo) | **271.1 ms** | — | — | 400/400 verified |

### A4 · 500-Row TSV Cohort (`--colsep '\t' -j 12 -k`, `/bin/sh` active on both)

| Device | `gnewp` | GNU parallel | Speedup | Output check |
| :--- | ---: | ---: | ---: | :--- |
| **M5 Max** | **128.5 ms** | 1,299.4 ms | **10.1×** | 500/500, byte-identical |
| **`dlbox`** (solo) | **146.0 ms** | — | — | 500/500 verified |
| **`rpi5ai`** | **70.2 ms** | 1,386.7 ms | **19.8×** | 500/500, byte-identical |
| **`rpi01`** | **301.3 ms** | 3,983.2 ms | **13.2×** | 500/500, byte-identical |
| **`rpi02`** (solo) | **295.8 ms** | — | — | 500/500 verified |
| **`rpi03`** (solo) | **311.3 ms** | — | — | 500/500 verified |
| **`rpi04`** (solo) | **305.1 ms** | — | — | 500/500 verified |
| **`jetson4GB`** (solo) | **324.3 ms** | — | — | 500/500 verified |
| **`jetson2GB`** (solo) | **321.6 ms** | — | — | 500/500 verified |

### A5 · 256 MiB Server Log `--pipe` (`--block 16M -j 12 grep -c ERROR`)

| Device | `gnewp` | GNU parallel | Speedup | Throughput |
| :--- | ---: | ---: | ---: | :--- |
| **M5 Max** | **76.4 ms** | 267.6 ms | **3.5×** | **3.29** / 0.94 GiB/s |
| **`dlbox`** (solo) | **116.5 ms** | — | — | **2.16 GiB/s** |
| **`rpi5ai`** | **163.5 ms** | 737.0 ms | **4.5×** | **1.54** / 0.34 GiB/s |
| **`rpi01`** | **441.6 ms** | 2,130.0 ms | **4.8×** | **0.57** / 0.12 GiB/s |
| **`rpi02`** (solo) | **374.6 ms** | — | — | **0.67 GiB/s** |
| **`rpi03`** (solo) | **429.7 ms** | — | — | **0.59 GiB/s** |
| **`rpi04`** (solo) | **433.2 ms** | — | — | **0.58 GiB/s** |
| **`jetson4GB`** (solo) | **383.3 ms** | — | — | **0.66 GiB/s** |
| **`jetson2GB`** (solo) | **382.0 ms** | — | — | **0.66 GiB/s** |

All 9 devices: `matches = 1,310,720` verified. Speedup vs GNU Parallel holds steady at **3.5–4.8×** across unified memory, DDR4, LPDDR4X, and LPDDR4.

### A6 · 300 Per-Item Python Tasks (`-j 6`) — child-cost-dominated class

| Device | `gnewp` (300 procs) | GNU parallel (300 procs) | Speedup |
| :--- | ---: | ---: | ---: |
| **M5 Max** | **450.4 ms** | 921.6 ms | **2.0×** |
| **`dlbox`** (solo) | **786.9 ms** | — | — |
| **`rpi5ai`** | **2,324.2 ms** | 3,122.9 ms | **1.3×** |
| **`rpi01`** | **8,403.4 ms** | 10,309.2 ms | **1.2×** |
| **`rpi02`** (solo) | **7,957.6 ms** | — | — |
| **`rpi03`** (solo) | **8,444.3 ms** | — | — |
| **`rpi04`** (solo) | **8,436.1 ms** | — | — |
| **`jetson4GB`** (solo) | **10,147.7 ms** | — | — |
| **`jetson2GB`** (solo) | **10,036.1 ms** | — | — |

All 9 devices: 300/300 outputs verified. Both engines are bounded by 300 × (fork + Python startup), which is why `--worker` (B2) is the structural fix.

---

## 2. Part B — Domain Extensions & Cold-Start Amortization

### B1 · 192 MiB Atomic 4-Line FASTQ (`--pipe --fastq --block 16M -j 12 → wc -l`)

| Device | `gnewp` (`--fastq`, record-safe) | GNU (`--pipe -L 4`, non-atomic) | Speedup |
| :--- | ---: | ---: | ---: |
| **M5 Max** | **74.6 ms** (**2.24 GiB/s**) | 259.5 ms (0.64 GiB/s) | **3.5×** |
| **`dlbox`** (solo) | **105.5 ms** (**1.58 GiB/s**) | — | — |
| **`rpi5ai`** | **165.5 ms** (**1.01 GiB/s**) | 506.7 ms (0.33 GiB/s) | **3.1×** |
| **`rpi01`** | **352.5 ms** (**0.47 GiB/s**) | 1,413.2 ms (0.12 GiB/s) | **4.0×** |
| **`rpi02`** (solo) | **313.0 ms** (**0.53 GiB/s**) | — | — |
| **`rpi03`** (solo) | **349.8 ms** (**0.48 GiB/s**) | — | — |
| **`rpi04`** (solo) | **348.7 ms** (**0.48 GiB/s**) | — | — |
| **`jetson4GB`** (solo) | **349.0 ms** (**0.48 GiB/s**) | — | — |
| **`jetson2GB`** (solo) | **341.7 ms** (**0.49 GiB/s**) | — | — |

All 9 devices: `lines = 4,718,592` verified. `gnewp --fastq` cuts strictly on complete 4-line FASTQ records via SIMD scanning; GNU's `-L 4` can split a record across `--block` boundaries.

### B2 · Persistent `--worker` Pool (300 Python math tasks)

| Device | `gnewp --worker` (6 procs) | vs own per-item (A6) | vs GNU per-item (A6) |
| :--- | ---: | ---: | ---: |
| **M5 Max** | **16.1 ms** | **28.0×** | **57.2×** |
| **`dlbox`** (solo) | **26.7 ms** | **29.5×** | — |
| **`rpi5ai`** | **48.5 ms** | **47.9×** | **64.4×** |
| **`rpi01`** | **175.7 ms** | **47.8×** | **58.7×** |
| **`rpi02`** (solo) | **167.2 ms** | **47.6×** | — |
| **`rpi03`** (solo) | **174.5 ms** | **48.4×** | — |
| **`rpi04`** (solo) | **175.8 ms** | **48.0×** | — |
| **`jetson4GB`** (solo) | **234.2 ms** | **43.3×** | — |
| **`jetson2GB`** (solo) | **223.5 ms** | **44.9×** | — |

All 9 devices: 300/300 outputs verified. GNU Parallel has no persistent-worker primitive.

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

## 4. Real NVML GPU & Static Binary Verification

- **Real NVML (`dlbox`, `NVIDIA GeForce RTX 5060 Ti`, `libnvidia-ml.so.1`):**
  ```sh
  ./bin/gnewp --gpus --vram-per-job 1G 'echo seq={#} gpu={gpu} cuda=$CUDA_VISIBLE_DEVICES' ::: 1 2 3 4
  ```
  Output: `seq=1 gpu=0 cuda=0`, `seq=2 gpu=0 cuda=0`, `seq=3 gpu=0 cuda=0`, `seq=4 gpu=0 cuda=0` (4/4 verified).
- **Static binary builds:** `make static CC=gcc` succeeded cleanly on both Ubuntu 26.04 (`dlbox`, x86-64) and Debian 13 (`rpi5ai`, aarch64), producing `bin/gnewp-static` (standard glibc linker notice regarding `dlopen` in static binaries).

---

## 5. Measured Impact of Lazy NVML Initialization (`dlbox`)

Previously, `src/sys/reactor.c` called `gnp_gpu_init()` unconditionally even without `--gpus`, causing CPU-only runs on GPU hosts to `dlopen("libnvidia-ml.so.1")` and call `nvmlInit_v2()`. Gating it behind `cfg->use_gpus` produced:

| `dlbox` Metric | Before (unconditional NVML) | After (lazy NVML) | Improvement |
| :--- | ---: | ---: | :--- |
| **A1 Cold 1-Job** | 45.3 ms | **4.0 ms** | **11.3× faster** |
| **A1 Peak RSS** | 28,700 KiB | **2,608 KiB** | **11.0× leaner** |
| **A5 256 MiB `--pipe`** | 154.0 ms (1.63 GiB/s) | **116.5 ms (2.16 GiB/s)** | **+32.5% throughput** |
| **B1 192 MiB FASTQ** | 144.2 ms (1.16 GiB/s) | **105.5 ms (1.58 GiB/s)** | **+36.2% throughput** |
| **B2 `--worker` (300 tasks)** | 70.9 ms (11.6×) | **26.7 ms (29.5×)** | **2.66× faster** |
| **Strict ASan + UBSan + LSan** | 56 B `libnvidia-ml` leak | **PASS (0 leaks, 0 UB)** | **Clean** |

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
make test-sanitizers                     # ASan + UBSan + LSan
make fuzz                                # 25k-iteration adversarial parser fuzzer
bash benchmarks/bench_vs_gnu.sh          # full A/B vs GNU Parallel, or solo if absent
```

On Ubuntu 18.04 Jetson Nano nodes (`jetson4GB` / `jetson2GB`), pass the isolated conda-forge GCC 13.4.0 toolchain (`rcre-c23`) with `-Wl,-rpath,<conda_env>/lib`. On Debian 12 RPi 4 (`rpi01`), build with `CC=clang-16`.

---

## 7. Provenance & Hygiene

- Medians of 5 (A1, B2) and 3 (A2–A6, B1) per `benchmarks/bench_vs_gnu.sh` defaults; noise band ±5%.
- `M5 Max` uses GNU Parallel `20261122`; `rpi5ai` uses `20240222`; `rpi01` uses `20221122`.
- `benchmarks/bench_vs_gnu.sh` resolves `true` via `type -P true` so both macOS/Debian (`/usr/bin/true`) and Ubuntu 18.04 (`/bin/true`) benchmark the external executable rather than the shell builtin.
- No benchmark uses `--worker` *against* GNU Parallel except where explicitly labeled (B2).
