# GNU Parallel vs. GNew Parallel (`gnewp`)

> **TL;DR:** **GNew Parallel (`gnewp` v0.2.0)** preserves the core command-line grammar of **GNU Parallel** (`:::`, `::::`, `{}`, `{.}`, `{/}`, `--pipe`, `-k`, `--colsep`, `--joblog`, `--resume-failed`), while replacing ~15,000 lines of interpreted Perl 5 with a zero-dependency **ISO C23 + RCRE** native engine. On strict **apples-to-apples** workloads (spawning the exact same child processes), `gnewp` is **2.0× to 23.3× faster** at an **11.5× smaller memory footprint**, streams `--pipe` workloads at **up to 3.14 GiB/s**, and unlocks **28.3×–55.5× cold-start amortization** via persistent `--worker` pools alongside **Apple Silicon P/E QoS**, **Linux cgroups v2 / Slurm**, and **NVIDIA NVML GPU VRAM** scheduling.

---

## 1. Near-Identical CLI: Core Muscle Memory Transfers 1:1

For single-node command orchestration, stream splitting, and HPC batch scripts within `gnewp`'s supported flag set, switching from `parallel` to `gnewp` requires **zero changes to your command templates**:

| Task | GNU Parallel (Perl 5) | GNew Parallel (`gnewp`, ISO C23) | Syntax Change? |
| :--- | :--- | :--- | :---: |
| **Inline argument list** | `parallel gzip ::: *.log` | `gnewp gzip ::: *.log` | **None** |
| **Argument file (`::::`)** | `parallel -j 8 ./sim :::: params.txt` | `gnewp -j 8 ./sim :::: params.txt` | **None** |
| **Cartesian product** | `parallel ./fit {1} {2} ::: A B ::: 1 2 3` | `gnewp ./fit {1} {2} ::: A B ::: 1 2 3` | **None** |
| **Path modifiers** | `parallel convert {} {.}.webp ::: *.png` | `gnewp convert {} {.}.webp ::: *.png` | **None** |
| **Basename / stem / dirname** | `echo {/} {/.} {//} {#} {%}` | `echo {/} {/.} {//} {#} {%}` | **None** |
| **Keep strict stdout order** | `parallel -k -j 8 ./score ::: *.dat` | `gnewp -k -j 8 ./score ::: *.dat` | **None** |
| **NUL-delimited (`find -print0`)** | `find . -print0 \| parallel -0 sha256sum` | `find . -print0 \| gnewp -0 sha256sum` | **None** |
| **Wide TSV / CSV column splitting** | `parallel --colsep '\t' cmd {1} {24} :::: a.tsv` | `gnewp --colsep '\t' cmd {1} {24} :::: a.tsv` | **None** |
| **Literal `awk` braces + auto-arg** | `parallel "awk '{print \$1}'" ::: *.txt` | `gnewp "awk '{print \$1}'" ::: *.txt` | **None** |
| **Fault-tolerant checkpointing** | `parallel --joblog run.log --resume-failed ...` | `gnewp --joblog run.log --resume-failed ...` | **None** |
| **Early halt & exact exit status** | `parallel --retries 2 --halt now,fail=1 ...` | `gnewp --retries 2 --halt now,fail=1 ...` | **None** |
| **Stdin `--pipe` block splitting** | `cat big.log \| parallel --pipe --block 16M grep -c ERR` | `cat big.log \| gnewp --pipe --block 16M grep -c ERR` | **None** |

### Supported Replacement Tokens Side-by-Side

| Token | Example Input (`/data/raw/sample_09.bam`) | GNU Parallel Output | GNew Parallel Output |
| :--- | :--- | :--- | :--- |
| `{}` | `/data/raw/sample_09.bam` | `/data/raw/sample_09.bam` | `/data/raw/sample_09.bam` |
| `{.}` | `/data/raw/sample_09.bam` | `/data/raw/sample_09` | `/data/raw/sample_09` |
| `{/}` | `/data/raw/sample_09.bam` | `sample_09.bam` | `sample_09.bam` |
| `{//}` | `/data/raw/sample_09.bam` | `/data/raw` | `/data/raw` |
| `{/.}` | `/data/raw/sample_09.bam` | `sample_09` | `sample_09` |
| `{1}`..`{N}` | Positional source / `--colsep` column (unlimited `N`) | Supported (incl. `{1/.}`, `{24/}`) | Supported (incl. `{1/.}`, `{24/}`) |
| `{#}` | 1-based job sequence number | `1`, `2`, `3`, ... | `1`, `2`, `3`, ... |
| `{%}` | 1-based concurrent worker slot ID | `1` .. `J` | `1` .. `J` |
| `{gpu}` | Hardware GPU index assigned to job | *Manual shell math required* | **Native (`0`, `1`, ... + `CUDA_VISIBLE_DEVICES`)** |

---

## 2. Why `gnewp` Is Faster: Architectural Breakdown

| Subsystem | GNU Parallel (`20261022`, Perl 5) | GNew Parallel (`0.2.0`, ISO C23 + RCRE 1.1) | Real-World Impact |
| :--- | :--- | :--- | :--- |
| **Runtime & Memory** | Interpreted Perl 5 VM, regex engine, dynamic hash/string allocations (**23.6 MiB RSS**) | Ahead-of-time `-O3` native binary + `RCRE_Arena` O(1) bump-pointer scratchpads (**2.0 MiB RSS**) | **23.3× faster cold start**, **11.5× less RAM**, zero GC/malloc jitter |
| **Process Spawning** | Wraps *every* command in `/bin/sh -c` with Perl quoting/eval overhead | Automatic **Shell-Bypass** via `posix_spawnp()` whenever no shell metacharacters/builtins are present | **18.0× higher task/sec throughput** on short CLI jobs |
| **Ordered Output (`-k`)** | Allocates temporary `/tmp/par*` files on *every single job*, hammering filesystem metadata | Single-threaded `kqueue`/`epoll` reactor with **64 KiB RAM slab per slot** (spills to unlinked file only if > 64 KiB, with `ENOSPC` verification) | Zero `/tmp` inode storms on 100,000-job runs |
| **`--pipe` Stream Splitting** | Scalar Perl buffered reads & copies across user-space buffers | **Zero-copy `mmap()`** + **ARM NEON / x86 AVX2 SIMD** `find_byte` vector scans (`--fastq`, `--fasta`, `--recend`) | **2.25–3.14 GiB/s** stream throughput (**3.4×–3.6× faster**) |
| **CPU Topology & Quotas** | Counts logical OS threads; unaware of Apple Silicon P/E asymmetry or cgroup v2 throttling | Native **Apple Silicon P/E QoS** (`--cores=perf\|eff`), **Linux cgroups v2** (`cpu.max`), **`SLURM_CPUS_ON_NODE`**, & RAM pressure guard | Prevents container CPU thrashing and swap-death OOMs |
| **GPU & Interpreter Workloads** | Blind to GPUs; spawns a fresh Python/CUDA process per input item | Dynamic `dlopen("libnvidia-ml.so.1")` **VRAM-gated scheduling** (per-launch 1.5s hold ledger) + **`--worker`** persistent pools with `FIONREAD` EOF verification | **28.3×–55.5× faster** Python batches; zero silent data loss or CUDA OOMs |

---

## 3. Audited Head-to-Head Benchmarks (`make bench`)

Every figure below is produced by [`benchmarks/bench_vs_gnu.sh`](./benchmarks/bench_vs_gnu.sh) (`make bench`), taking multi-run medians and **asserting exact output parity** (`cmp -s`, line counts, and match counts) on every workload:
- **Hardware:** Apple M5 Max (Darwin `arm64`, 128 GiB Unified Memory)
- **Software:** `GNU parallel 20261022` vs. `gnewp 0.2.0 [RCRE 1.1.0 | ARM NEON 128-bit]` (`Apple clang -std=c2x -O3`)

### 3.1 Part A — Strict Apples-to-Apples Orchestration (Identical Child Process Count)

In Part A, both `GNU parallel` and `gnewp` spawn the **exact same number of child processes** and execute the exact same computation:

| Apples-to-Apples Workload | GNU Parallel (`20261022`) | GNew Parallel (`0.2.0`) | Speedup / Gain |
| :--- | ---: | ---: | ---: |
| **Cold Startup Latency** (`1` job: `/usr/bin/true ::: 1`) | 137.2 ms | **5.9 ms** | **23.3× faster** |
| **Peak Orchestrator Memory (RSS)** (`/usr/bin/time -l`) | 24,160 KiB (23.6 MiB) | **2,096 KiB (2.0 MiB)** | **11.5× leaner** |
| **1,000 Short CLI Tasks** (`-j 12 /usr/bin/true :::: list_1000.txt`) | 2,643.3 ms | **146.7 ms** | **18.0× faster** |
| **Cartesian `50 × 8` + Path Modifiers** (`-j 12 -k echo '{1/.}:{2}'`, 400 jobs) | 1,096.2 ms | **237.6 ms** | **4.6× faster** |
| **500-Row TSV Cohort** (`--colsep '\t' -j 12 -k`, `/bin/sh` active on both) | 1,344.4 ms | **153.2 ms** | **8.8× faster** |
| **256 MiB Server Log `--pipe`** (`--block 16M -j 12 grep -c ERROR`, 1.31M matches) | 271.9 ms (0.92 GiB/s) | **80.2 ms (3.14 GiB/s)** | **3.4× faster** |
| **300 Per-Item Python Tasks** (`-j 6`, 300 `python3` spawns in both engines) | 977.2 ms | **497.7 ms** | **2.0× faster** |

> **Note on Shell-Active Parity (500-Row TSV):** The TSV benchmark uses `'printf "%s|%s|%s\n" {1} {2/.} {3}'`, forcing **both** engines through `/bin/sh -c` on all 500 tasks (`cmp -s` verified byte-identical stdout). Even without `posix_spawnp` shell-bypass, `gnewp` finishes **8.8× faster** (`153.2 ms` vs. `1,344.4 ms`) thanks to zero-copy `RCRE_Slice` column splitting, O(1) arena memory, and in-RAM `-k` output slabs.

### 3.2 Part B — Domain Extensions & Cold-Start Amortization (`--fastq` & `--worker`)

Part B measures capabilities where `gnewp` changes the execution model to solve scientific bottlenecks that legacy per-item spawning or line-naive splitting cannot address cleanly:

| Domain Extension Workload | Baseline (`GNU parallel` / Per-Item) | GNew Parallel (`0.2.0`) | Measured Gain & Notes |
| :--- | ---: | ---: | :--- |
| **192 MiB Atomic 4-Line FASTQ** (`--pipe --fastq --block 16M -j 12 wc -l`, 4.72M lines) | 268.5 ms (0.62 GiB/s, `--pipe -L 4`*) | **74.3 ms (2.25 GiB/s)** | **3.6× faster** + guaranteed 0 split FASTQ reads |
| **300 Python Math Tasks via `--worker`** (`-j 6`: **6 persistent workers** vs. **300 spawns**) | 497.7 ms (`gnewp` 300 spawns)<br>977.2 ms (`GNU` 300 spawns) | **17.6 ms** (`6` persistent procs, 300/300 verified) | **28.3×** vs. `gnewp` per-item<br>**55.5×** vs. `GNU` per-item |

*\*Important FASTQ Correctness Note:* `GNU parallel` has **no** built-in `--fastq` parser. Its `--pipe -L 4` flag resets line counting at `--block` boundaries and **can split a 4-line FASTQ read in half** when record lengths vary (unless paired with slow `--recstart` regexes). For strict apples-to-apples `--pipe` throughput without format-specific semantics, refer to the **256 MiB Server Log `--pipe`** benchmark (**3.14 GiB/s vs. 0.92 GiB/s, 3.4× faster**).

### Visual Latency Comparison (Lower Is Better)

```text
1,000 Short Tasks (-j 12 /usr/bin/true, 1,000 spawns each)
  GNew Parallel  [██░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░]   147 ms  (18.0x faster)
  GNU Parallel   [████████████████████████████████████████] 2,643 ms

500-Row TSV Cohort (--colsep '\t' -j 12 -k, /bin/sh on both)
  GNew Parallel  [█████░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░]   153 ms  (8.8x faster)
  GNU Parallel   [████████████████████████████████████████] 1,344 ms

256 MiB Server Log --pipe (--block 16M -j 12 -> grep -c ERROR)
  GNew Parallel  [████████████░░░░░░░░░░░░░░░░░░░░░░░░░░░░]    80 ms  (3.14 GiB/s)
  GNU Parallel   [████████████████████████████████████████]   272 ms  (0.92 GiB/s)

300 Python Tasks (-j 6: 300 spawns vs. 6 persistent --worker procs)
  gnewp --worker [█░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░░]    18 ms  (6 persistent procs)
  gnewp per-item [████████████████████░░░░░░░░░░░░░░░░░░░░]   498 ms  (300 spawns, 2.0x vs GNU)
  GNU per-item   [████████████████████████████████████████]   977 ms  (300 spawns)
```

---

## 4. Honest Compatibility Scope

As systems engineers, we document crisp operational boundaries so you know exactly when `alias parallel='gnewp'` is a drop-in upgrade and when to keep Perl `parallel`:

- **100% Supported Core Workflows:** `:::`, `::::`, `stdin`, `-0`/`--null`, `--colsep` (unlimited columns), `{}`, `{.}`, `{/}`, `{//}`, `{/.}`, `{1}`..`{N}`, `{#}`, `{%}`, `{gpu}`, `-j`/`--jobs`, `-k`/`--keep-order`, `-u`/`--ungroup`, `--pipe`/`--pipepart`, `--block`, `--recend`, `--fasta`, `--fastq`, `--worker`, `--retries`, `--halt <soon|now>,fail=1` (matching GNU Parallel's exact exit code rules), `--joblog` (matching GNU Parallel's `:` localhost TSV format), `--resume`, `--resume-failed`, `--cores=perf|eff|all`, `--gpus`, `--vram-per-job`, `--profile`, `--bar`/`--eta`, `--shell`, `--dry-run`.
- **Intentionally Omitted Legacy / Multi-Node Flags:**
  - **Formatting & Batching:** `--tag` / `--tagstring`, `-X` / `-m` / `--xargs` multi-arg packing, `-N` multi-record args, `--csv`, `--header`.
  - **Timing & Locks:** `--delay`, `--timeout`, `--semaphore` (`sem`), `--tmux`, `--cat`, `--fifo`.
  - **Perl & Remote SSH:** `{= perl =}` inline Perl blocks, `--env`, and `-S` / `--sshlogin` remote SSH multiplexing (on multi-node Slurm/Flux clusters, launch one daemonless `gnewp` per node via `srun`).
