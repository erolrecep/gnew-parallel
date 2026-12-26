# Real-World Workflows: Why GNew Parallel (`gnewp`) Is a Drop-In Upgrade for Scientific Computing

Scientists, HPC administrators, and systems engineers rely on **GNU Parallel** because its Unix CLI ergonomics are unmatched: no background daemons to configure, no YAML cluster manifests, and expressive path/column placeholders (`{}`, `{.}`, `{/}`, `--colsep`, `:::`, `::::`) that compose naturally with POSIX pipes.

**GNew Parallel (`gnewp` v0.2.2)** was engineered in **ISO C23 + RCRE v2.7** to serve as a drop-in replacement for single-node GNU Parallel workflows—preserving that exact command-line grammar while eliminating Perl 5 startup, `/tmp` metadata, scalar I/O, and hardware-blindness bottlenecks.

> **Interactive Tutorials & Runnable Workflows:** See [`examples/workflows/`](./examples/workflows/README.md) (verified in CI by `make test-examples`), the static docs portal in [`web/`](./web/index.html), and the latest **9-device RCRE v2.7.0** matrix in [`docs/benchmarks.md`](./docs/benchmarks.md).

---

## Why `gnewp` Drops Straight Into Existing Scientific Pipelines

1. **Zero Template Rewrites on Core Workflows (`alias parallel=gnewp`):**
   `gnewp` implements `:::` inline lists, `::::` argument files, `-0` NUL streams, `--colsep` tabular parsing (with zero column cap—24, 100, or 1,000+ columns), `-j`, `-k`, `-u`, `--pipe`, `--block`, `--recend`, `--retries`, `--halt`, `--dry-run`, literal `awk '{print $1}'` auto-append semantics, and path modifiers (`{}`, `{.}`, `{/}`, `{//}`, `{/.}`, `{1/.}`, `{#}`, `{%}`).
2. **Zero Perl / CPAN Runtime Dependencies in Minimal Containers:**
   Modern Docker, Apptainer, and distroless images frequently strip Perl. `gnewp` compiles to a self-contained native C23 binary (**2.0 MiB peak RSS** vs. **23.6 MiB** for Perl GNU Parallel) that runs anywhere `libc` exists.
3. **Bidirectional `--joblog` & Exit-Code Compatibility:**
   `gnewp` writes GNU Parallel's exact 9-column TSV `--joblog` format (`Seq`, `Host` `:`, `Starttime`, `JobRuntime`, `Send`, `Receive`, `Exitval`, `Signal`, `Command`), supports `--resume` and `--resume-failed`, and mirrors GNU Parallel's exit status semantics (returning failed job count capped at `101` by default, or propagating the failing child's exact exit code under `--halt soon|now,fail=1`).
4. **No `/tmp` Inode Storms Under Ordered Output (`-k`):**
   Perl GNU Parallel creates temporary files in `/tmp` for *every single task* under `-k`. `gnewp` buffers up to **64 KiB per active slot in RAM**, spilling to an immediately unlinked temporary file *only* when an individual job's output exceeds 64 KiB (and checking `ENOSPC` / write errors so full disks never silently drop output).
5. **Safe Inside Containers, Slurm Allocations & Unified Memory Machines:**
   `gnewp` automatically honors Linux `cgroups v2` (`cpu.max`) and `SLURM_CPUS_ON_NODE` quotas, steers Apple Silicon P/E cores via Mach QoS (`--cores=perf|eff`), and pauses spawning when macOS Unified Memory or Linux PSI memory pressure spikes.

---

## 7 Production Use Cases & Audited Benchmark Samples (`make bench`)

*(All benchmark samples below were measured via [`benchmarks/bench_vs_gnu.sh`](./benchmarks/bench_vs_gnu.sh) on an Apple M5 Max [128 GiB Unified Memory] comparing `GNU parallel 20261022` vs. `gnewp 0.2.2 [RCRE 1.1.0 | ARM NEON 128-bit]`, with automated output parity assertions.)*

---

### Use Case 1: Computational Genomics — Atomic 4-Line FASTQ & Multi-Line FASTA `--pipe` Streaming

Bioinformatics tools (`fastp`, k-mer counters, custom QC filters, `minimap2` chunkers) stream tens of gigabytes of 4-line FASTQ reads or multi-line FASTA contigs over `stdin`. Crucially, **GNU Parallel has no native `--fastq` mode**—its `--pipe -L 4` flag resets line counting across `--block` boundaries and can slice variable-length FASTQ records in half unless slow `--recstart` regexes are used.

`gnewp --pipe --fastq` uses zero-copy `mmap` + ARM NEON / x86 AVX2 SIMD newline scanning to cut chunks **strictly on complete 4-line read boundaries**.

```bash
# Atomic 4-line FASTQ streaming (guaranteed 0 split reads across block edges):
gnewp -j 12 --pipe --fastq --block 16M ./fastq_qc_filter < cohort_reads.fastq > qc_summary.tsv

# Atomic multi-line FASTA streaming (cuts strictly on "\n>" record headers):
gnewp -j 12 --pipe --fasta --block 16M ./diamond_worker < metagenome.fasta
```

| Dataset & Mode | `GNU parallel --pipe -L 4` (non-atomic) | `gnewp --pipe --fastq` (atomic 4-line) | Result |
| :--- | ---: | ---: | :--- |
| **192 MiB FASTQ** (`4,718,592` lines, `-j 12 --block 16M`) | 271.2 ms (0.62 GiB/s) | **78.6 ms (2.12 GiB/s)** | **3.5× faster** + guaranteed record safety |

---

### Use Case 2: Wide NGS Cohort & Clinical Manifests (`--colsep`, `--joblog`, `--resume-failed`)

Clinical genomics and quantitative finance pipelines drive jobs from wide tab-separated manifests (often 20–100+ columns of metadata, paths, and hyperparameters), requiring deterministic `-k` output ordering and instant crash recovery.

```bash
# Expand arbitrary columns ({1}, {17}, {24}, ...) with zero column-count cap:
gnewp -j 12 -k --colsep '\t' \
  --joblog variant_call.log \
  --retries 2 \
  bcftools mpileup -r {3} -f hg38.fa {2} -o calls/{1}_{2/.}.bcf \
  :::: cohort_manifest.tsv

# Re-run ONLY failed Seq IDs after a transient storage hiccup or preemption:
gnewp -j 12 -k --colsep '\t' \
  --joblog variant_call.log --resume-failed \
  bcftools mpileup -r {3} -f hg38.fa {2} -o calls/{1}_{2/.}.bcf \
  :::: cohort_manifest.tsv
```

| Apples-to-Apples Workload | `GNU parallel 20261022` | `gnewp 0.2.2` | Speedup |
| :--- | ---: | ---: | ---: |
| **500-Row TSV `--colsep '\t'`** (`-j 12 -k`, `/bin/sh` active on both) | 1,410.8 ms | **152.5 ms** | **9.3× faster** (byte-identical) |
| **Cartesian `50 BAMs × 8 Chromosomes`** (`-j 12 -k echo '{1/.}:{2}'`) | 1,141.8 ms | **240.7 ms** | **4.7× faster** (byte-identical) |

---

### Use Case 3: Cheminformatics & Python ML — Amortizing Interpreter Cold-Start (`--worker`)

Spawning a fresh Python, RDKit, or PyTorch process for each of 10,000 ligands spends >95% of wall-clock time importing modules. Even on a trivial `math.sin` script across 300 items (`-j 6`), `gnewp` spawning 300 `python3` processes is **2.0× faster** (`~1.7×–2.1×` across runs) than GNU Parallel (`518.5 ms` vs. `1,015.5 ms`), but still pays 300 interpreter startups.

Switching to `gnewp --worker` spawns **6 persistent worker processes once** (honoring `--gpus` / `--vram-per-job` when active; batch-level `--joblog`; `--retries` not used), round-robins items over `stdin`, and enforces a **two-phase kernel pipe (`FIONREAD`) handshake**: if a buggy worker script reads only one line and exits `0` before draining `stdin` to `EOF`, `gnewp` detects the undrained items and fails loudly rather than silently dropping data.

```python
# score_ligand_stream.py — Persistent --worker contract: ALWAYS loop over sys.stdin to EOF!
import sys
for line in sys.stdin:
    smiles = line.rstrip("\n")
    if smiles:
        print(f"{smiles}\t{compute_score(smiles):.4f}", flush=True)
```

```bash
# Spawns 6 persistent Python workers ONCE (verified 300/300 outputs):
gnewp -j 6 --worker python3 score_ligand_stream.py :::: smiles_batch.txt > scores.tsv
```

| Execution Mode (`300` Python Evaluations, `-j 6`) | Processes Spawned | Wall-Clock Time | Gain |
| :--- | :---: | ---: | :--- |
| `GNU parallel` per-item | 300 | 1,015.5 ms | Baseline (1.0×) |
| `gnewp` per-item (strict apples-to-apples) | 300 | **518.5 ms** | **2.0× faster** orchestration |
| **`gnewp --worker` (persistent pool)** | **6** | **16.9 ms** | **30.7×** vs. `gnewp` per-item (**60.1×** vs. GNU) |

---

### Use Case 4: Multi-GPU AI Inference, Cryo-EM & Molecular Docking (`--gpus` + `--vram-per-job`)

Modulo shell math (`CUDA_VISIBLE_DEVICES=$(( ({%} - 1) % 4 ))`) ignores live GPU memory usage and triggers `CUDA out of memory` crashes when multiple CUDA contexts initialize simultaneously.

`gnewp` loads `libnvidia-ml.so.1` dynamically via `dlopen()` (zero CUDA Toolkit compile/runtime dependency on CPU hosts), tracks **per-launch 1.5s VRAM holds** so overlapping job completions and launches never clobber reservations during CUDA context spin-up, and binds `CUDA_VISIBLE_DEVICES` + `{gpu}` automatically:

```bash
gnewp -j 8 --gpus --vram-per-job 12G \
  --joblog docking_gpu.log --resume-failed \
  ./run_boltz_fold --input {} --out results/{/.}_gpu{gpu}.cif \
  ::: targets/*.yaml
```

---

### Use Case 5: Apple Silicon Scientific Workstations (`--cores=perf` vs. `--cores=eff`)

On Apple M-series workstations, `--cores=eff` isolates background compression or transcoding onto Efficiency cores via `QOS_CLASS_UTILITY`, while `--cores=perf` steers latency-critical solvers onto Performance cores via `QOS_CLASS_USER_INITIATED` (on Linux, `gnewp` automatically respects `cgroups v2` and `SLURM_CPUS_ON_NODE` CPU quotas):

```bash
# Background archive compression isolated to Apple Silicon Efficiency (E) cores:
gnewp --cores=eff zstd -19 -T1 {} -o compressed/{/}.zst ::: raw_dumps/*.tar

# Numerical solver steered to Performance (P) cores with Unified Memory guard active:
gnewp --cores=perf -k ./monte_carlo_pricer --seed {#} --input {} ::: scenarios/*.json > surface.jsonl
```

---

### Use Case 6: High-Throughput Log Analytics, NDJSON & Data Engineering (`--pipe`)

For uncompressed server logs, NDJSON, or telemetry exports on seekable files, `gnewp --pipe` maps the file zero-copy (`mmap` + `MADV_SEQUENTIAL`) and uses ARM NEON / x86 AVX2 SIMD newline scanning to feed parallel workers at **over 3 GiB/s**:

```bash
# Strict apples-to-apples head-to-head (identical flags & exact match verification):
gnewp -j 12 --pipe --block 16M grep -c ERROR < server_256m.log | awk '{s+=$1} END {print s}'
```

| Engine (`256 MiB` Log Stream, `--pipe --block 16M -j 12`) | Wall-Clock Time | Effective Throughput | Verified Output |
| :--- | ---: | ---: | :--- |
| `GNU parallel 20261022` | 287.8 ms | 0.87 GiB/s | `1,310,720` matches |
| **`gnewp 0.2.2` (NEON + `mmap`)** | **77.7 ms** | **3.24 GiB/s** | `1,310,720` matches (**3.7× faster**) |

---

### Use Case 7: High-Frequency File Sweeps & Hardware Timeline Profiling (`-0` + `--profile`)

Build sweeps, checksum audits, and static analysis (`clang-tidy`, `shasum`) invoke thousands of short-lived binaries. `posix_spawnp` shell-bypass eliminates `/bin/sh` overhead while `--profile` exports a Chrome Tracing / Perfetto JSON timeline (`ui.perfetto.dev`):

```bash
find ./build -type f -name '*.o' -print0 \
  | gnewp -0 -j 12 -k --profile ci_audit_trace.json shasum -a 256 > checksums.sha256
```

| Apples-to-Apples Workload | `GNU parallel 20261022` | `gnewp 0.2.2` (`posix_spawnp`) | Gain |
| :--- | ---: | ---: | :--- |
| **Cold 1-Job Startup** (`/usr/bin/true ::: 1`) | 139.1 ms (23.6 MiB RSS) | **5.9 ms (2.0 MiB RSS)** | **23.6× faster / 11.5× leaner** |
| **1,000 Short CLI Tasks** (`-j 12 /usr/bin/true`) | 2,635.5 ms | **149.4 ms** | **17.6× faster** |

---

## Quick Migration Cheat Sheet

| If You Currently Run... | `gnewp` Equivalent | Notes / Optional Hardware Boost |
| :--- | :--- | :--- |
| `parallel -j 8 cmd ::: *.dat` | `gnewp -j 8 cmd ::: *.dat` | Add `--cores=perf` / `--use-cpus` (macOS) or `--profile run.json` |
| `parallel --pipe -L 4 cmd < r.fq` | `gnewp --pipe --fastq cmd < r.fq` | Atomic 4-line SIMD cuts (`>2.1 GiB/s` with `--block 16M`) |
| `parallel python3 f.py {} ::: *` | `gnewp python3 f.py {} ::: *` | **~2× faster** as-is; refactor to `--worker` (`stdin` loop) for **60×** |
| `parallel 'CUDA_VISIBLE_DEVICES=... cmd'` | `gnewp --gpus cmd ::: *` | Add `--vram-per-job 8G` for NVML OOM protection |
| `parallel --halt now,fail=1 ...` | `gnewp --halt now,fail=1 ...` | Strict `--halt` grammar; propagates exact child exit status |
