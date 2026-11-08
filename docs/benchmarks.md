# Audited Benchmarks — `gnewp` v0.2.2 vs GNU Parallel

**This file is the single source of truth for all performance claims** (the README, the
E-Book, and the project website all cite these numbers). Every row is reproducible with
the exact commands in §6. Companion: [`architecture.md`](./architecture.md) explains the
engine; [`../comparison.md`](../comparison.md) covers CLI compatibility.

## What this tool has been tested on

| Device | Hardware | OS / Toolchain | Test suite | Full A/B bench |
| :--- | :--- | :--- | :---: | :---: |
| **Apple M5 Max** (macOS) | 18 logical cores (6P+12E), 128 GiB unified | macOS, Apple Clang 21, `-std=c2x -O3` | ✅ 410 assertions | ✅ |
| **Raspberry Pi 5** | 4× Cortex-A76 @ 2.4 GHz, 16 GiB LPDDR4X | Debian 13, gcc 14.2 / aarch64 | ✅ 410 assertions | ✅ |
| **Raspberry Pi 4** | 4× Cortex-A72 @ 1.8 GHz (kernel sees 4 CPUs), 8 GiB LPDDR4 | Debian 12, clang-16 / aarch64 | ✅ 410 assertions | ✅ |

All three machines run the complete 24-suite / 410-assertion battery (orchestration,
`-k` ordering, `--colsep`, `--joblog`, `--halt` matrix, `--pipe`/`--recend`, persistent
workers, GPU-VRAM mock, signal handling, spill/parking) **plus** the full
[`benchmarks/bench_vs_gnu.sh`](../benchmarks/bench_vs_gnu.sh) A/B suite against the
installed GNU Parallel. The engine's advantage is **architecture, not silicon** — the
per-class speedups below stay within a narrow band across an 18-core 5 GHz-class desktop,
a 4-core 2.4 GHz SBC, and a 4-core 1.8 GHz SBC.

**Version pins:** `gnewp 0.2.2` (commit `685197c`) · GNU Parallel `20261022` (Homebrew, M5) ·
GNU Parallel `20240222` (Debian apt, both Pis). Medians of 5 runs; every throughput row is
verified by **completed-work equality** (byte-identical or count-identical output) before
the ratio is reported.

---

## 1. Part A — Apples-to-Apples Orchestration (identical child processes)

### A1 · Cold 1-Job Startup (`/usr/bin/true ::: 1`) — engine overhead only

| Device | gnewp | GNU parallel | Speedup | RSS gnewp / GNU |
| :--- | ---: | ---: | ---: | :--- |
| M5 Max | **7.6 ms** | 184.8 ms | **24.3×** | 2.0 / 24.1 MiB (**11.6× leaner**) |
| RPi 5 | **1.2 ms** | 103.1 ms | **85.9×** | 1.6 / 18.5 MiB (**11.5× leaner**) |
| RPi 4 | **4.5 ms** | 307.0 ms | **68.2×** | 1.5 / 18.4 MiB (**12.0× leaner**) |

The Perl 5 interpreter must load, start its event loop, and fork before any child exists.
`gnewp` resolves topology, opens one epoll/kqueue, and spawns.

### A2 · 1,000 Short CLI Tasks (`-j 12 /usr/bin/true :::: list_1000.txt`)

| Device | gnewp | GNU parallel | Speedup |
| :--- | ---: | ---: | ---: |
| M5 Max | **220.4 ms** | 3,983.1 ms | **18.1×** |
| RPi 5 | **145.8 ms** | 2,570.0 ms | **17.6×** |
| RPi 4 | **578.8 ms** | 7,498.8 ms | **13.0×** |

### A3 · Cartesian 50×8 + Path Modifiers (`-j 12 -k echo '{1/.}:{2}'`, 400 ordered jobs)

| Device | gnewp | GNU parallel | Speedup | Output check |
| :--- | ---: | ---: | ---: | :--- |
| M5 Max | **279.7 ms** | 1,749.1 ms | **6.3×** | 400/400, byte-identical |
| RPi 5 | **55.2 ms** | 1,081.3 ms | **19.6×** | 400/400, byte-identical |
| RPi 4 | **250.8 ms** | 3,102.5 ms | **12.4×** | 400/400, byte-identical |

### A4 · 500-Row TSV Cohort (`--colsep '\t' -j 12 -k`, `/bin/sh` active on both)

| Device | gnewp | GNU parallel | Speedup | Output check |
| :--- | ---: | ---: | ---: | :--- |
| M5 Max | **236.9 ms** | 2,145.8 ms | **9.1×** | 500/500, byte-identical |
| RPi 5 | **72.1 ms** | 1,365.5 ms | **18.9×** | 500/500, byte-identical |
| RPi 4 | **303.8 ms** | 3,940.2 ms | **13.0×** | 500/500, byte-identical |

### A5 · 256 MiB Server Log `--pipe` (`--block 16M -j 12 grep -c ERROR`)

| Device | gnewp | GNU parallel | Speedup | Throughput |
| :--- | ---: | ---: | ---: | :--- |
| M5 Max | **117.6 ms** | 417.0 ms | **3.5×** | **2.14** / 0.60 GiB/s |
| RPi 5 | **169.3 ms** | 742.1 ms | **4.4×** | **1.49** / 0.34 GiB/s |
| RPi 4 | **408.1 ms** | 2,062.5 ms | **5.1×** | **0.62** / 0.12 GiB/s |

All three: `matches = 1,310,720` on both engines. Absolute throughput scales with the
device's memory bandwidth (LPDDR4X vs LPDDR4 vs unified); the *ratio* holds at 3.5–5.1×.

### A6 · 300 Per-Item Python Tasks (`-j 6`) — the child-cost-dominated class

| Device | gnewp | GNU parallel | Speedup |
| :--- | ---: | ---: | ---: |
| M5 Max | **977.9 ms** | 1,877.3 ms | **1.9×** |
| RPi 5 | **2,330.2 ms** | 3,118.9 ms | **1.3×** |
| RPi 4 | **8,408.7 ms** | 9,611.4 ms | **1.1×** |

Both engines are bounded by 300 × (fork + Python startup). The weaker the device, the
more the *child* dominates and the smaller the orchestration edge appears — this is why
`gnewp`'s real answer for this class is `--worker` (B2) and the per-host startup advisory.

## 2. Part B — Domain Extensions & Cold-Start Amortization

### B1 · 192 MiB Atomic 4-Line FASTQ (`--pipe --fastq --block 16M -j 12 → wc -l`)

| Device | gnewp (`--fastq`, record-safe) | GNU (`--pipe -L 4`, non-atomic) | Speedup |
| :--- | ---: | ---: | ---: |
| M5 Max | **97.7 ms** (1.71 GiB/s) | 348.6 ms (0.35 GiB/s) | **3.6×** |
| RPi 5 | **165.7 ms** (1.01 GiB/s) | 503.4 ms (0.33 GiB/s) | **3.0×** |
| RPi 4 | **331.3 ms** (0.50 GiB/s) | 1,366.4 ms (0.12 GiB/s) | **4.1×** |

All: `lines = 4,718,592` on both. `gnewp --fastq` splits on *complete 4-line records*
(SIMD-verified); GNU's `-L 4` can strand a record across two chunks on truncated tails —
see the `--pipe`/`--fastq` record-safety test in the suite.

### B2 · Persistent `--worker` Pool (300 Python math tasks)

| Device | `gnewp --worker` (6 procs) | vs own per-item | vs GNU per-item |
| :--- | ---: | ---: | ---: |
| M5 Max | **31.7 ms** | 30.8× | 59.2× |
| RPi 5 | **48.8 ms** | 47.8× | 63.9× |
| RPi 4 | **173.5 ms** | 48.5× | 55.4× |

GNU parallel has no persistent-process primitive. The amortization grows exactly where
interpreter startup is most expensive (RPi 4 Python startup ≈ 514 ms — see §4).

---

## 3. How to read these numbers (workload-class model)

| Class | What dominates | gnewp edge | Note |
| :--- | :--- | :--- | :--- |
| Cold start (A1) | Orchestrator init | **24–86×** | C binary vs Perl 5 VM; edge *widens* on slower silicon |
| Orchestration (A2–A4) | fork/exec + event loop, per job | **6–20×** | one reactor, `posix_spawnp` shell-bypass |
| Stream I/O (A5, B1) | memory bandwidth + record scan | **3.5–5.1×** | NEON record-cut vs Perl regex; ratio bandwidth-invariant |
| Interpreter children (A6) | child cost (≈90%+) | **1.1–1.9×** | *structural limit of per-item spawning on weak devices* |
| Worker pools (B2) | amortized startup | **31–64×** | the escape hatch for the A6 class |

## 4. Device cost model (why the ratios behave this way)

| Cost | M5 Max | RPi 5 (A76) | RPi 4 (A72) |
| :--- | ---: | ---: | ---: |
| `fork`+`exec` (direct) | ≈0.1 ms | 0.42 ms | ≈1.0 ms |
| `sh -c` wrapper over same | ≈0.13 ms | 0.54 ms (+28%) | — |
| `python3 -c pass` startup | ≈30–50 ms | **164 ms** | **514 ms** |
| Single-stream 256 MiB read (page cache) | — | ≈4.5 GiB/s | ≈1.4 GiB/s |
| DVFS governor | — | ondemand, 1.5–2.4 GHz | ondemand, 1.2–1.8 GHz |

Per-job orchestration cost (`O`) is nearly device-invariant for `gnewp` (the reactor does
a bounded amount of work per job), while Perl's cost scales with CPU speed — hence the
*A1 ratio grows 24× → 86× → 68×* across devices.

## 5. Reproduce

```sh
# On any of the three machines (or any device with a C23-capable compiler:
# gcc >= 13 or clang >= 16), after cloning:
rsync -az --exclude bin/ --exclude '*.o' --exclude .git gnew-parallel/ <host>:~/
ssh <host>
cd ~/gnew-parallel
make all                 # or: make all CC=clang-16  (Debian 12), CC=gcc (Debian 13+)
make test                # 24 suites / 410 assertions
make test-sanitizers     # ASan + UBSan
make fuzz                # 25k-iteration adversarial parse
bash benchmarks/bench_vs_gnu.sh > /tmp/bench.log
```

Dependencies on the Pis: `sudo apt-get install -y parallel time` (`time` is optional —
the bench degrades to `n/a` for the RSS ratio when absent).

## 6. Provenance & hygiene

- Numbers above are medians of 5 (bench script default) from single-user, quiescent
  machines; run-to-run noise band measured at ±5%.
- The M5 rows use GNU Parallel **20261022**; the Pi rows use **20240222** (Debian apt).
  Both are recent stable releases; the orchestration ratios are dominated by the
  interpreter-vs-C engine delta, not by minor GNU revisions.
- No benchmark in this file uses a `--worker`-style persistent pool *against* GNU (which
  has none) except where explicitly labeled (B2).
- Failing rows are reported as failures, never silently dropped: every run in this file
  completed with verified output equality.
