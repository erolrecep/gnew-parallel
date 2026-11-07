# GNU Parallel vs. GNew Parallel (`gnewp`)

> **TL;DR:** **GNew Parallel (`gnewp`)** keeps the exact command-line grammar and muscle memory of **GNU Parallel** (`:::`, `::::`, `{}`, `{.}`, `{/}`, `--pipe`, `-k`, `--colsep`, `--joblog`, `--resume-failed`), while replacing ~15,000 lines of interpreted Perl 5 with a zero-dependency **ISO C23 + RCRE** native engine. The result is **3× to 50× faster execution** and an **11.7× smaller memory footprint**, plus native awareness of **Apple Silicon P/E cores**, **ARM NEON / x86 AVX2 SIMD**, **Linux cgroups v2 / Slurm**, and **NVIDIA NVML GPU VRAM**.

---

## 1. Near-Identical CLI: Muscle Memory Transfers 1:1

For everyday command orchestration, stream splitting, and HPC batch scripts, switching from `parallel` to `gnewp` requires **zero changes to your command templates or flags**:

| Task | GNU Parallel (Perl 5) | GNew Parallel (`gnewp`, ISO C23) | Syntax Change? |
| :--- | :--- | :--- | :---: |
| **Inline argument list** | `parallel gzip ::: *.log` | `gnewp gzip ::: *.log` | **None** |
| **Argument file (`::::`)** | `parallel -j 8 ./sim :::: params.txt` | `gnewp -j 8 ./sim :::: params.txt` | **None** |
| **Cartesian product** | `parallel ./fit {1} {2} ::: A B ::: 1 2 3` | `gnewp ./fit {1} {2} ::: A B ::: 1 2 3` | **None** |
| **Path modifiers** | `parallel convert {} {.}.webp ::: *.png` | `gnewp convert {} {.}.webp ::: *.png` | **None** |
| **Basename / stem / dirname** | `echo {/} {/.} {//} {#} {%}` | `echo {/} {/.} {//} {#} {%}` | **None** |
| **Keep strict stdout order** | `parallel -k -j 8 ./score ::: *.dat` | `gnewp -k -j 8 ./score ::: *.dat` | **None** |
| **NUL-delimited (`find -print0`)** | `find . -print0 \| parallel -0 sha256sum` | `find . -print0 \| gnewp -0 sha256sum` | **None** |
| **TSV / CSV column splitting** | `parallel --colsep '\t' cmd {1} {2} :::: a.tsv` | `gnewp --colsep '\t' cmd {1} {2} :::: a.tsv` | **None** |
| **Fault-tolerant checkpointing** | `parallel --joblog run.log --resume-failed ...` | `gnewp --joblog run.log --resume-failed ...` | **None** |
| **Early halt & retries** | `parallel --retries 3 --halt now,fail=1 ...` | `gnewp --retries 3 --halt now,fail=1 ...` | **None** |
| **Stdin `--pipe` block splitting** | `cat big.csv \| parallel --pipe --block 16M wc -l` | `cat big.csv \| gnewp --pipe --block 16M wc -l` | **None** |

In local workstations, Docker/Apptainer containers, and single-node HPC allocations, you can drop `gnewp` directly into existing scripts via:

```bash
alias parallel='gnewp'
```

### Supported Replacement Tokens Side-by-Side

| Token | Example Input (`/data/raw/sample_09.bam`) | GNU Parallel Output | GNew Parallel Output |
| :--- | :--- | :--- | :--- |
| `{}` | `/data/raw/sample_09.bam` | `/data/raw/sample_09.bam` | `/data/raw/sample_09.bam` |
| `{.}` | `/data/raw/sample_09.bam` | `/data/raw/sample_09` | `/data/raw/sample_09` |
| `{/}` | `/data/raw/sample_09.bam` | `sample_09.bam` | `sample_09.bam` |
| `{//}` | `/data/raw/sample_09.bam` | `/data/raw` | `/data/raw` |
| `{/.}` | `/data/raw/sample_09.bam` | `sample_09` | `sample_09` |
| `{1}`..`{N}` | Positional source / `--colsep` column | Supported (incl. `{1/.}`, `{2/}`) | Supported (incl. `{1/.}`, `{2/}`) |
| `{#}` | 1-based job sequence number | `1`, `2`, `3`, ... | `1`, `2`, `3`, ... |
| `{%}` | 1-based concurrent worker slot ID | `1` .. `J` | `1` .. `J` |
| `{gpu}` | Hardware GPU index assigned to job | *Manual shell math required* | **Native (`0`, `1`, ... + `CUDA_VISIBLE_DEVICES`)** |

---

## 2. Why `gnewp` Is Dramatically Faster: Under the Hood

GNU Parallel was designed in an era of dual-core x86 servers, spinning disks, and ubiquitous Perl 5 installations. On modern 16–192 core CPUs, NVMe RAIDs, Apple Silicon Unified Memory, and multi-GPU nodes, Perl's architecture hits four fundamental walls that `gnewp` eliminates:

| Subsystem | GNU Parallel (`20261022`, Perl 5) | GNew Parallel (`0.1.0`, ISO C23 + RCRE 1.1) | Real-World Impact |
| :--- | :--- | :--- | :--- |
| **Runtime & Memory** | Interpreted Perl 5 VM, regex engine, dynamic hash/string allocations (**~23.6 MiB RSS**) | Ahead-of-time `-O3` native binary + `RCRE_Arena` O(1) bump-pointer scratchpads (**~2.0 MiB RSS**) | **23.2× faster cold start**, **11.7× less RAM**, zero GC/malloc jitter |
| **Process Spawning** | Wraps *every* command in `/bin/sh -c` with complex eval/quoting overhead | Automatic **Shell-Bypass** via `posix_spawnp()` whenever no shell metacharacters are present | **17.7×–22.7× higher task/sec throughput** on short jobs |
| **Ordered Output (`-k`)** | Allocates temporary `/tmp/par*` files on *every single job*, hammering filesystem metadata | Single-threaded `kqueue`/`epoll` reactor with **64 KiB RAM ring buffer per slot** (spills to unlinked file only if > 64 KiB) | Zero `/tmp` inode storms on 100,000-job runs |
| **`--pipe` Stream Splitting** | Scalar Perl buffered reads & copies across user-space buffers | **Zero-copy `mmap()`** + **ARM NEON / x86 AVX2 SIMD** `find_byte` vector scans (`--fastq`, `--fasta`, `--recend`) | **1.23–2.07 GiB/s** stream throughput (**2.9×–3.9× faster**) |
| **CPU Topology & Quotas** | Counts logical OS threads blindly; unaware of P/E core asymmetry or cgroup v2 throttling | Native **Apple Silicon P/E QoS** (`--cores=perf\|eff`), **Linux cgroups v2** (`cpu.max`), **`SLURM_CPUS_ON_NODE`**, & RAM pressure guard | Prevents container CPU thrashing and swap-death OOMs |
| **GPU & Interpreter Workloads** | Blind to GPUs; spawns a fresh Python/CUDA process per input item | Dynamic `dlopen("libnvidia-ml.so.1")` **VRAM-gated scheduling** (`--gpus --vram-per-job`) + **`--worker`** persistent pools | **39×–50× faster** Python tasks; zero accidental CUDA OOM crashes |

---

## 3. Empirical Head-to-Head Benchmarks

All measurements below were recorded back-to-back on the exact same machine:
- **Hardware:** Apple M5 Max (18 logical cores: 6 Performance + 12 Efficiency, 128 GiB Unified Memory)
- **Software:** `GNU parallel 20261022` vs. `gnewp 0.1.0 [RCRE 1.1.0 | ARM NEON 128-bit]` compiled with `Apple clang -std=c2x -O3`

### Summary Table

| Benchmark Workload | GNU Parallel (`20261022`) | GNew Parallel (`0.1.0`) | Speedup / Gain |
| :--- | ---: | ---: | ---: |
| **Cold Startup Latency** (`1` job: `/usr/bin/true ::: 1`) | 174.0 ms | **7.5 ms** | **23.2× faster** |
| **Peak Orchestrator Memory (RSS)** (`/usr/bin/time -l`) | 24,128 KiB (23.6 MiB) | **2,064 KiB (2.0 MiB)** | **11.7× smaller** |
| **400 Short Tasks** (`-j 8 /usr/bin/true`) | 1,470.0 ms | **83.0 ms** | **17.7× faster** |
| **1,000 Short Tasks** (`-j 12 /usr/bin/true :::: list.txt`) | 4,578.4 ms | **201.3 ms** | **22.7× faster** |
| **Cartesian `50 × 8` + Path Modifiers** (`-j 12 -k '{1/.}:{2}'`) | 1,926.2 ms | **102.4 ms** | **18.8× faster** |
| **500-Row TSV `--colsep '\t'`** (`-j 12 -k`, `/bin/sh` forced) | 2,705.1 ms | **418.7 ms** | **6.5× faster** |
| **128 MiB FASTQ `--pipe`** (`--block 8M -j 8 wc -l`, 3.14M lines) | 312.0 ms (0.40 GiB/s) | **80.0 ms (1.56 GiB/s)** | **3.9× faster** |
| **230 MiB FASTQ `--pipe`** (`--block 16M -j 12 wc -l`, 6.29M lines) | 532.7 ms (0.42 GiB/s) | **182.0 ms (1.23 GiB/s)** | **2.9× faster** |
| **254 MiB Server Log `--pipe`** (`--block 16M -j 12 grep -c ERROR`) | 432.7 ms (0.57 GiB/s) | **120.1 ms (2.07 GiB/s)** | **3.6× faster** |
| **200 Python Tasks** (`-j 4`, persistent `--worker` vs. per-item) | 1,215.0 ms | **31.0 ms** | **39.2× faster** |
| **300 Python Math Evaluations** (`-j 6`, `--worker` vs. per-item) | 1,934.6 ms | **38.4 ms** | **50.3× faster** |

### Visual Latency Comparison (Lower Is Better)

```text
1,000 Short Tasks (-j 12 /usr/bin/true)
  GNew Parallel  [█░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░]   201 ms  (22.7x faster)
  GNU Parallel   [████████████████████████████████████████] 4,578 ms

Cartesian 50x8 + {1/.} Path Modifiers (-j 12 -k)
  GNew Parallel  [██░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░]   102 ms  (18.8x faster)
  GNU Parallel   [████████████████████████████████████████] 1,926 ms

254 MiB Log Stream --pipe (--block 16M -j 12 -> grep -c)
  GNew Parallel  [███████████░░░░░░░░░░░░░░░░░░░░░░░░░░░░░]   120 ms  (2.07 GiB/s)
  GNU Parallel   [████████████████████████████████████████]   433 ms  (0.57 GiB/s)

300 Python Scientific Evaluations (-j 6)
  GNew Parallel  [█░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░]    38 ms  (--worker pool)
  GNU Parallel   [████████████████████████████████████████] 1,935 ms  (spawn per item)
```

> **Note on the 500-Row TSV Benchmark:** Even when a command contains shell redirection/metacharacters (forcing `gnewp` to disable its `posix_spawnp` shell-bypass and invoke `/bin/sh -c` on every single job just like GNU Parallel), `gnewp` still finishes **6.5× faster** (`418.7 ms` vs. `2,705.1 ms`) purely from zero-copy `RCRE_Slice` parsing, `O(1)` arena memory management, and its single-threaded `kqueue` reactor.

### Reproduce on Your Machine

Run the built-in benchmark harness directly from the repository root:

```bash
make bench
```

---

## 4. What `gnewp` Adds Beyond GNU Parallel

While maintaining drop-in syntax compatibility for standard flags, `gnewp` unlocks capabilities that Perl GNU Parallel cannot offer natively:

1. **Apple Silicon Asymmetric Core Steering (`--cores=perf|eff|all`):**
   Pin heavy numeric jobs to Performance cores (`--cores=perf`) or isolate background batch transcoding/compression onto Efficiency cores (`--cores=eff`) via Mach QoS so your workstation UI never stutters.
2. **Native Bioinformatics Stream Awareness (`--fasta` & `--fastq`):**
   Instead of error-prone `parallel --pipe -L 4` (which breaks on multi-line FASTA records and runs in scalar Perl), `gnewp --pipe --fastq` and `gnewp --pipe --fasta` use SIMD newline/header scanning to guarantee atomic sequence records at >1.2 GiB/s.
3. **VRAM-Aware NVIDIA GPU Scheduling (`--gpus` & `--vram-per-job`):**
   Queries live free GPU memory via `dlopen("libnvidia-ml.so.1")` (zero CUDA Toolkit compile dependency), tracks an optimistic launch-lag VRAM reservation ledger, and injects `CUDA_VISIBLE_DEVICES` + `{gpu}` automatically.
4. **Hardware Timeline Profiling (`--profile trace.json` / `report.html`):**
   Powered by `rcre_prof`, export a zero-overhead Chrome Tracing / Perfetto timeline (`ui.perfetto.dev`) or standalone HTML dashboard showing exact job concurrency, straggler tasks, and I/O bandwidth.

---

## 5. Honest Compatibility Scope

As systems engineers, we believe in crisp operational boundaries:
- **Where `gnewp` is a 100% drop-in upgrade (95%+ of workflows):** Local multi-core workstations (macOS & Linux), Docker/Kubernetes/Apptainer jobs, single-node Slurm/PBS/LSF batch scripts, bioinformatics `--pipe` streams, file conversion/build pipelines, and multi-GPU workstations/nodes.
- **Where legacy Perl GNU Parallel differs:** `gnewp` intentionally omits inline Perl code evaluation blocks (`{= s/foo/bar/ =}`) and legacy `--sshlogin` SSH node multiplexing (in modern HPC clusters, multi-node distribution should be delegated to `srun` / Flux / MPI launching one `gnewp` daemonless orchestrator per allocated node).
