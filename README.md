# GNew Parallel (`gnewp`)

[![CI — Build, Sanitizers & Fuzz](https://github.com/erolrecep/gnew-parallel/actions/workflows/ci.yml/badge.svg)](https://github.com/erolrecep/gnew-parallel/actions/workflows/ci.yml)
[![Docs & Tutorials](https://img.shields.io/badge/Docs-Getting_Started_%26_Tutorials-06b6d4?logo=githubpages&logoColor=white)](https://erolrecep.github.io/gnew-parallel/)

**Topology-, SIMD-I/O-, and Accelerator-Aware Modernization of GNU Parallel in ISO C23 + RCRE.**

`gnewp` (v0.2.2) preserves the core zero-daemon Unix CLI ergonomics of GNU Parallel (`:::`, `::::`, `--pipe`, `{}`, `{.}`, `{/}`, `--colsep`, `--joblog`, `--resume-failed`, `-k`) while replacing the ~15,000-line Perl 5 interpreter core with a zero-dependency **ISO C23** systems engine powered by [**RCRE v2.7**](https://github.com/erolrecep/rcre).

> 📖 **5-Page Technical E-Book:** ***GNew Parallel for Efficient Resource Management for Scientific Computing***  
> [**📥 Download PDF**](./docs/GNew_Parallel_Scientific_Resource_Management_EBook.pdf?raw=1) &bull; [**Read Online (`docs/EBOOK.md`)**](./docs/EBOOK.md) &bull; [**View PDF in Repo**](./docs/GNew_Parallel_Scientific_Resource_Management_EBook.pdf)

**✅ Verified on nine machines** — full 26-suite / 492-assertion battery + sanitizer/UBSan + 25k fuzz + complete benchmark suite on:
**Apple M5 Max** (macOS, 18-core) · **`dlbox`** (Threadripper 2950X x86-64 AVX2 + RTX 5060 Ti real NVML) · **Raspberry Pi 5** (`rpi5ai`, Debian 13) · **4× Raspberry Pi 4** (`rpi01`–`rpi04`, Debian 12) · **2× Jetson Nano** (`jetson4GB`/`jetson2GB`, Ubuntu 18.04).  
→ [**Audited benchmark results**](./docs/benchmarks.md) &nbsp;·&nbsp; [**Architecture deep-dive: the bits & bytes**](./docs/architecture.md)

---

## Core Architectural Pillars

1. **Shell-Bypass Direct Execution (`posix_spawnp`):** Commands free of shell metacharacters and shell-only builtins bypass `/bin/sh -c` completely, constructing `argv[]` inside per-dispatch `RCRE_ArenaTemp` scratchpads with O(1) rewind and zero heap fragmentation.
2. **ARM NEON & x86 AVX2 SIMD `--pipe` Splitter:** Uses `rcre_hal.find_byte` vector micro-kernels plus zero-copy `mmap` on seekable inputs to split multi-gigabyte line, FASTA (`\n>`), and atomic 4-line FASTQ streams at **2.12–3.24 GiB/s**.
3. **Apple Silicon & HPC Topology Sympathy:**
   * `--cores=perf|eff|all` steers jobs onto Apple Silicon Performance (P) or Efficiency (E) cores via Mach QoS (`<pthread/qos.h>` / `<pthread/spawn.h>`) and onto big.LITTLE core tiers on Linux via `sched_setaffinity` (soft no-op on homogeneous CPUs).
   * On Linux, automatically honors `cgroups v2` (`cpu.max`) and `SLURM_CPUS_ON_NODE` CPU quotas.
   * Monitors macOS Unified Memory (`kern.memorystatus_vm_pressure_level`) and Linux PSI (`/proc/pressure/memory`) to pause new spawns before triggering swap-death or OOM kills.
4. **Dynamic NVML GPU VRAM-Gated Scheduling & Loss-Proof `--worker` Pools:**
   * Dynamically loads `libnvidia-ml.so.1` via `dlopen` at runtime (zero CUDA Toolkit build dependency).
   * `--gpus` + `--vram-per-job 8G` gates job launches on live free VRAM using a per-launch 1.5s hold ledger (immune to overlapping launch/completion races) and auto-injects `CUDA_VISIBLE_DEVICES` + `{gpu}`.
   * `--worker` keeps `J` persistent child processes resident across thousands of `stdin` items, enforcing a two-phase kernel pipe (`FIONREAD`) handshake so early-exiting workers that fail to drain `stdin` to `EOF` are caught immediately with a non-zero exit status.
5. **Four Rust-Grade Safety Invariants in Pure C23:**
   * **Rule #1:** Fat-pointer `RCRE_Slice` views everywhere—zero NUL-terminated `char*` parsing or fixed column caps (`--colsep` scales to arbitrary column counts).
   * **Rule #2:** Poison-on-close `GNP_Fd` descriptors (`FD_CLOEXEC`) preventing double-close `fd` reuse races.
   * **Rule #3:** Strictly single-threaded `kqueue` (macOS/BSD) / `epoll` (Linux) reactor with async-signal-safe self-pipe signal serialization.
   * **Rule #4:** Continuous Clang/GCC `AddressSanitizer` + `UndefinedBehaviorSanitizer` (24 test suites, 410 assertions across core + extended edge-case suites) + 25,000-iteration adversarial parser fuzzing (`make fuzz`) on macOS & Linux CI.

---

## Documentation & Benchmarks

- [**🌐 Docs & Tutorial Portal (`web/`)**](https://erolrecep.github.io/gnew-parallel/) — interactive Getting Started guide, 9-device benchmark explorer, searchable CLI reference, and 5 step-by-step scientific workflow tutorials.
- [**🔬 Runnable Scientific Workflows (`examples/workflows/`)**](./examples/workflows/README.md) — 5 offline, stdlib-only workflows (FASTQ/FASTA streaming, 30-column cohort recovery, Python `--worker` + LPT balancing, NVML VRAM gating, HPC `--audit`/`--profile`), verified in CI via `make test-examples`.
- [**📊 Audited Benchmarks (`docs/benchmarks.md`)**](./docs/benchmarks.md) — the single source of truth for all performance claims across **9 devices** (M5 Max, `dlbox`, RPi 5, 4× RPi 4, 2× Jetson Nano).
- [**🏗️ Architecture (`docs/architecture.md`)**](./docs/architecture.md) — the bits and bytes: source map, job data-path, the ten design decisions that beat the Perl core (each with its measured delta), correctness machinery, and an honest out-of-scope list.
- [**🗺️ Roadmap (`docs/roadmap.md`)**](./docs/roadmap.md) — the cross-device acceleration game plan (device-aware scheduling, I/O scaling, worker intelligence, SVE future-proofing, distribution/CI), anchored on RPi 5 / RPi 4 / Apple Silicon measurements.
- [**📥 5-Page Technical E-Book (PDF Download)**](./docs/GNew_Parallel_Scientific_Resource_Management_EBook.pdf?raw=1) ([Markdown Edition](./docs/EBOOK.md)) — *GNew Parallel for Efficient Resource Management for Scientific Computing*: why ISO C23 & RCRE were selected, the reactor/SIMD/NVML backbone, and getting started recipes.
- [**GNU Parallel vs. GNew Parallel (`comparison.md`)**](./comparison.md) — Side-by-side CLI syntax equivalence, architectural breakdown, and verbatim audited benchmarks separating **Apples-to-Apples Orchestration Speedups (~2.0×–23.6× faster, 11.5× lower RAM)** from **`--worker` Cold-Start Amortization (30.7×–60.1× faster)**.
- [**Real-World Production Workflows (`real_world_usage.md`)**](./real_world_usage.md) — Production recipes across bioinformatics, wide TSV cohorts, multi-GPU AI/Cryo-EM, Apple Silicon workstations, and high-throughput log pipelines.

---

## Supported CLI Scope & Operational Notes

| Category | Supported in `gnewp` v0.2.2 | Intentionally Out-of-Scope (Use GNU Parallel / `srun`) |
| :--- | :--- | :--- |
| **Input & Tabular** | `:::`, `::::`, `stdin` lines, `-0` / `--null`, `--colsep` (unlimited `{1}`..`{N}`) | `--csv` (RFC-4180 quoted fields), `--header` named `{col}` |
| **Placeholders** | `{}`, `{.}`, `{/}`, `{//}`, `{/.}`, `{1}`..`{N}` + modifiers, `{#}`, `{%}`, `{gpu}` | `{= perl expr =}` inline Perl evaluation blocks |
| **Execution & Order** | `-j` / `--jobs`, `-k` / `--keep-order`, `-u` / `--ungroup` (`gnewp` unordered stream), `--shell`, `--dry-run` | `--tag` / `--tagstring`, `-X` / `-m` / `--xargs`, `-N`, `--delay`, `--timeout` |
| **Streaming & Pools** | `--pipe`, `--pipepart`, `--block`, `--recend`, `--fasta`, `--fastq`, `--worker` | `--cat`, `--fifo`, `--tmux`, `--semaphore` (`sem`) |
| **Fault Tolerance** | `--joblog`, `--resume`, `--resume-failed`, `--retries`, `--halt never\|<soon\|now>,fail=1` | `-S` / `--sshlogin` remote SSH multiplexing (use Slurm `srun` + `gnewp`), `--env` |
| **Hardware & Trace** | `--cores=perf\|eff\|all`, `--use-cpus`, `--gpus[=N]`, `--vram-per-job`, `--no-mem-guard`, `--probe`, `--profile`, `--audit[=table\|json\|csv]`, `--bar`/`--eta` | `--memfree` static threshold (replaced by OS pressure guard) |

**Operational Contracts:**
- **`--worker` EOF, GPU & Batch Contract:** Children launched under `--worker` receive newline-delimited items (tab-joined when multiple sources/columns are active) on `stdin` and **must read until `EOF`**; early exits with unread items fail loudly. `--worker` honors `--gpus` / `--vram-per-job` reservations, logs `--joblog` / `--resume` per worker batch (keep `-j` identical when resuming), and skips `--retries` (emitting a `stderr` warning).
- **`::::` vs. `--pipe` Memory Residency:** `:::: file` loads the argument list into `RCRE_Arena` upfront to compute Cartesian products and progress totals. For multi-gigabyte streaming datasets, use `--pipe` (`mmap` / bounded sliding window).

### Resource Utilization & Saturation Audit (`--audit`)

`gnewp` features an integrated kernel-level telemetry auditor that analyzes whether parallel commands are utilizing host resources at their utmost:
```bash
# Terminal audit table (ANSI gauges, core saturation, memory headroom, diagnostic advice)
gnewp --audit -j 8 'gzip -9 -c {} > {.}.gz' ::: *.fastq

# Machine-readable JSON telemetry for CI/CD gates and SLURM jobs
gnewp --audit=json -j 16 ./simulation_step_{} ::: {1..100} > audit.json
```
- **Zero-Overhead POSIX `wait4(2)` Telemetry:** Extracts child process execution microseconds, peak resident set size (RSS), page faults, context switches, and block I/O at process termination without background polling threads.
- **Automated Heuristic Tuning Engine:** Computes CPU Saturation Efficiency ($E_{\text{cpu}} = \frac{T_{\text{user}} + T_{\text{sys}}}{N_{\text{slots}} \times T_{\text{wall}}}$), detects multi-threaded child oversubscription (involuntary context switches), flags storage I/O bottlenecks, and identifies memory thrashing.

---

## Quickstart

```bash
make all              # Build optimized bin/gnewp
make test             # Run 26 unit & extended edge-case suites (492 assertions)
make test-examples    # Run all 5 self-contained scientific workflow examples
make test-sanitizers  # Verify 0 leaks & 0 UB under ASan + UBSan
make fuzz             # Run 25,000-iteration adversarial parser/splitter fuzzer
make bench            # Run audited head-to-head benchmark vs. Perl GNU Parallel
```
