# GNew Parallel (`gnewp`)

**Topology-, SIMD-I/O-, and Accelerator-Aware Modernization of GNU Parallel in ISO C23 + RCRE.**

`gnewp` preserves the zero-daemon Unix CLI ergonomics of GNU Parallel (`:::`, `::::`, `--pipe`, `{}`, `{.}`, `{/}`, `--joblog`, `--resume-failed`, `-k`) while replacing the ~15,000-line Perl 5 interpreter core with a zero-dependency **ISO C23** systems engine powered by [**RCRE**](https://github.com/erolrecep/rcre).

> 📖 **5-Page Technical E-Book:** ***GNew Parallel for Efficient Resource Management for Scientific Computing***  
> [**📥 Download PDF**](https://github.com/erolrecep/gnew-parallel/raw/main/docs/GNew_Parallel_Scientific_Resource_Management_EBook.pdf) &bull; [**Read Online (`docs/EBOOK.md`)**](./docs/EBOOK.md) &bull; [**View PDF in Repo**](./docs/GNew_Parallel_Scientific_Resource_Management_EBook.pdf)

---

## Core Architectural Pillars

1. **Shell-Bypass Direct Execution (`posix_spawnp`):** Commands free of shell metacharacters bypass `/bin/sh -c` entirely, constructing `argv[]` inside per-dispatch `RCRE_ArenaTemp` scratchpads with O(1) rewind and zero heap fragmentation.
2. **ARM NEON & x86 AVX2 SIMD `--pipe` Splitter:** Uses `rcre_hal.find_byte` vector micro-kernels plus `mmap` zero-copy file mapping to split multi-gigabyte line, FASTA (`>`), and 4-line FASTQ streams at memory-bus speeds.
3. **Apple Silicon & HPC Topology Sympathy:**
   * `--cores=perf|eff|all` steers jobs onto Apple Silicon Performance (P) or Efficiency (E) cores via Mach QoS (`<pthread/qos.h>` / `<pthread/spawn.h>`).
   * Respects Linux `cgroups v2` (`cpu.max`) and `SLURM_CPUS_ON_NODE` quotas out of the box.
   * Monitors macOS Unified Memory (`kern.memorystatus_vm_pressure_level`) and Linux PSI (`/proc/pressure/memory`) to throttle spawning before triggering swap-death or OOM kills.
4. **Dynamic NVML GPU VRAM-Gated Scheduling & `--worker` Pools:**
   * Dynamically loads `libnvidia-ml.so.1` via `dlopen` at runtime (zero CUDA Toolkit build dependency).
   * `--gpus` + `--vram-per-job 8G` gates job launches on live free VRAM with an optimistic launch-lag reservation ledger and auto-injects `CUDA_VISIBLE_DEVICES`.
   * `--worker` keeps persistent Python/CUDA worker processes resident across thousands of input items, paying CUDA/interpreter startup cost once per slot.
5. **Four Rust-Grade Safety Invariants in Pure C23:**
   * **Rule #1:** Fat-pointer `RCRE_Slice` views everywhere—zero NUL-terminated `char*` parsing or truncation hazards.
   * **Rule #2:** Poison-on-close `GNP_Fd` descriptors preventing double-close `fd` reuse races.
   * **Rule #3:** Strictly single-threaded `kqueue` (macOS) / `epoll` (Linux) reactor with async-signal-safe self-pipe signal serialization.
   * **Rule #4:** Continuous Clang `AddressSanitizer` + `UndefinedBehaviorSanitizer` + 25,000-iteration adversarial parser fuzzing (`make fuzz`).

---

## Documentation & Benchmarks

- [**📥 5-Page Technical E-Book (PDF Download)**](https://github.com/erolrecep/gnew-parallel/raw/main/docs/GNew_Parallel_Scientific_Resource_Management_EBook.pdf) ([Markdown Edition](./docs/EBOOK.md)) — *GNew Parallel for Efficient Resource Management for Scientific Computing*: why ISO C23 & RCRE were selected, the reactor/SIMD/NVML backbone, and getting started recipes.
- [**GNU Parallel vs. GNew Parallel (`comparison.md`)**](./comparison.md) — Side-by-side CLI syntax equivalence, architectural breakdown, and full head-to-head benchmark tables (**3× to 50× faster**, **11.7× lower RAM**).
- [**Real-World Production Workflows (`real_world_usage.md`)**](./real_world_usage.md) — Why `gnewp` works as a drop-in replacement across bioinformatics, NGS cohorts, multi-GPU AI/Cryo-EM, Apple Silicon workstations, and high-throughput log pipelines.

---

## Quickstart

```bash
make all          # Build optimized bin/gnewp
make test         # Run unit & end-to-end integration tests
make test-sanitizers  # Verify 0 leaks & 0 UB under ASan + UBSan
make fuzz         # Run 25,000-iteration adversarial parser/splitter fuzzer
make bench        # Run head-to-head benchmark vs. Perl GNU Parallel
```
