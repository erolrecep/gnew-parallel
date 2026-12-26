# Architecture — The Bits and Bytes of `gnewp`

**Why a C23 + RCRE engine beats the 15,000-line Perl core of GNU Parallel, one design
decision at a time.** Measured deltas cite [`benchmarks.md`](./benchmarks.md); CLI parity
is covered in [`../comparison.md`](../comparison.md).

## 1. What you actually get

```
gnewp v0.2.2 = one static binary, 283 KiB
              zero runtime dependencies (libc; libnvidia-ml.so.1 dlopen'd only when --gpus)
```

Source inventory (18.3 kLoC total, ≈15 kLoC of which is the vendored engine):

| Module | Lines | Responsibility |
| :--- | ---: | :--- |
| `include/rcre.h` (vendored, RCRE v2.7 core profile) | 14,044 | Single-header C23 core engine (`dist/rcre_core.h`): arena allocators, fat-pointer slices, `rcre_str`, `rcre_prof`, tensor/linalg core, **NEON/AVX2/AVX-512/WASM SIMD HAL** (unused code dead-code-eliminated at link) |
| `src/rcre_impl.c` | 11 | The one `#define RCRE_IMPLEMENTATION` translation unit |
| `include/gnewp.h` | 252 | Public ABI: `GNP_Config`, `GNP_Fd` (poison-on-close), `GNP_ItemVec`, result codes |
| `src/cli/args.c` | 487 | Grammar: `:::`/`::::`/`:::::`, `--pipe`, `--colsep`, `--halt`, `--joblog`, quotas; strict GNU-compatible `--halt` |
| `src/stream/template.c` | 425 | `{}` `{.}` `{/}` `{/.}` `{//}` `{1}..{N}` expansion; shell-special-word + metacharacter classification |
| `src/stream/pipe_splitter.c` | 307 | `--pipe` record-aligned chunking; `\n`/NUL/`--recend`/`\n>`/atomic-4-line-FASTQ cuts (SIMD) |
| `src/sys/reactor.c` | 388 | Single-threaded kqueue/epoll loop; self-pipe signal serialization; teardown; exit status |
| `src/sys/slots.c` | 513 | Job slots; slab capture + spill; `-k` ordered commit queue; worker handshake; failure policy |
| `src/sys/dispatch.c` | 501 | Cartesian/colsep argument feed; admission gates (cgroups v2, SLURM, PSI, NVML VRAM); topology |
| `src/sys/spawn.c` | 163 | `posix_spawnp` direct exec; process-group isolation; QoS (macOS); CLOEXEC |
| `src/sys/fd.c` | 166 | `pipe2(O_CLOEXEC)`; 1 MiB `F_SETPIPE_SZ` (Linux); poison descriptors |
| `src/sys/engine_int.h` | 185 | Internal engine types (slot, batch, capture, ordered node) |
| `src/main.c` + tests + benchmarks | ~1,900 | Entry, 24 suites / 410 assertions, A/B harness |

The RCRE core profile (arena → slices/strings → tensor/linalg → SIMD HAL → profiler) compiles into the one implementation
unit; at `-O3` the linker drops everything `gnewp` never calls, which is why the whole
thing ships in **283 KiB** — smaller than GNU Parallel's *Perl wrapper alone* needs to
load.

## 2. A job's journey (the data path)

```
::: items / :::: file / --pipe stdin
        │  (NUL-safe GNP_ItemVec; mmap for seekable files; NEON record cuts for --pipe)
        ▼
   dispatch.c ── admission gates: cgroup quota · SLURM · PSI memory pressure · NVML free-VRAM
        ▼
   slots.c ── per-slot: arena-built argv[] ──► spawn.c (posix_spawnp, no /bin/sh unless metachars)
        ▼
   reactor.c ── ONE epoll/kqueue loop: child-exit edges, pipe-EOF edges, self-pipe signals
        ▼
   slots.c ── slab capture (64 KiB rings) → spill to temp file past high-water mark
        ▼
   -k? ordered commit queue (park out-of-order nodes) : emit on completion
        ▼
   stdout + --joblog row + Chrome-trace event (--profile)
```

There is **no daemon, no IPC between processes, no Perl, no per-job heap arena** in steady
state — one process, one event loop, bounded slabs.

## 3. The ten decisions that make it faster (each with its measured delta)

| # | Decision | What GNU parallel does instead | Measured effect |
| :-: | :--- | :--- | :--- |
| 1 | **Native C23 engine** (one 376 KiB binary) | Perl 5 VM + ~15k LoC core, re-interpreted per invocation | cold start **24–86×** (A1); RSS **11.5–12×** smaller (1.5–2 MiB vs 18–24 MiB) |
| 2 | **One reactor for all jobs** (kqueue/epoll, single thread) | per-event Perl `select`/fork bookkeeping in an interpreted loop | A2 1k jobs: **13–18.1×** end-to-end |
| 3 | **`posix_spawnp` shell-bypass** for metacharacter-free commands | always `fork` + `/bin/sh -c` | removes the +28% shell-wrapper fork cost measured on the A76 |
| 4 | **SIMD record cutting** (`rcre_hal` NEON 128-bit / AVX2-SSE2) for `--pipe`, `--recend`, `--fasta`, `--fastq` | Perl regex/`split` line scanning | A5: **2.14 GiB/s** on M5 (vs 0.60); ratio **3.5–5.1×** across all three devices |
| 5 | **Fat-pointer `RCRE_Slice` views + arena scratch** — no NUL-terminated parsing, no fixed column caps | `split` into Perl scalar lists per line | `--colsep` scales to arbitrary `{1}..{N}`; A4 500-row cohort **9.1–18.9×** |
| 6 | **Slab capture with spill** (64 KiB rings, temp-file park above high-water mark) | Perl buffer accumulation in interpreter memory | 120 KiB ordered output parks to disk; orchestrator RSS stays flat (A3: 400 jobs, 1.5 MiB) |
| 7 | **1 MiB pipe buffers** (`F_SETPIPE_SZ`, Linux) | default 64 KiB kernel pipe | fewer copy syscalls on `--block ≥ 1M` chunks (A5/B1) |
| 8 | **`-k` ordered commit queue** (sequence-parked nodes, byte-exact flush) | Perl-side sort/queue management | byte-identical ordered output, **6.3–19.6×** (A3) |
| 9 | **`--worker` persistent pools** with two-phase `FIONREAD` drain handshake (a GNU parallel has no equivalent) | — (closest: manual `--jobline` scripts) | **31–64×** cold-start amortization (B2); undrained-stdin workers caught at exit → no silent data loss |
| 10 | **Topology & pressure admission** (P/E QoS on Apple Silicon; cgroups v2 + SLURM on Linux; macOS unified-memory & PSI gating; NVML free-VRAM ledger) | `--nice`, `--ssh`, manual `-j` guesswork | safe `auto -j` on SBCs/containers; VRAM-gated `--gpus` without a CUDA build dependency |

## 4. Correctness machinery (why the speed is *trustable*)

- **24 suites / 410 assertions** green on all three verified devices (macOS arm64, Debian 13 aarch64/gcc, Debian 12 aarch64/clang).
- **ASan + UBSan** full-suite CI on four toolchain legs (macOS/Ubuntu × clang/gcc) — zero leaks, zero UB.
- **25,000-iteration adversarial fuzz** of the argument parser (`make fuzz`).
- **Byte-identical A/B gates**: every ordered/`--pipe` row in the bench re-verifies output
  equality between the two engines before printing a ratio.
- **Strict `--halt` grammar** — the eleven GNU 20261022 forms accepted, the rest rejected
  with a diagnostic (11-form A/B verified); exit status = count of failed jobs, capped at
  101, matching GNU; `--joblog`/`--resume`/`--resume-failed` round-trip GNU's TSV format.

## 5. Where GNU Parallel is still the right tool (honest section)

`gnewp` deliberately does **not** cover: `--ssh`/`-S` remote multiplexing, `--csv`
(RFC-4180 quoting), `--header` named columns, `-X`/`-m`/`-N` (xargs-style batch args),
`--tag`/`--tagstring`, `--delay`, `--timeout`, `--cat`, `--fifo`, `--tmux`, `--semaphore`,
`--nice`, `--env`, or `{= perl expr =}` inline evaluation. For those — or for remote
fan-out (pair with Slurm `srun`) — use GNU Parallel. Within the supported scope, the
tables above are the story.

## 6. Portability & toolchain matrix

| Platform | Event layer | SIMD path | Verified |
| :--- | :--- | :--- | :---: |
| macOS / Apple Silicon (arm64) | kqueue + Mach QoS + unified-memory pressure | NEON 128-bit | ✅ M5 Max (Apple Clang 21) |
| Linux / Debian 13 (aarch64) | epoll + `pipe2` + `F_SETPIPE_SZ` + PSI | NEON 128-bit | ✅ RPi 5 (gcc 14) |
| Linux / Debian 12 (aarch64) | same | NEON 128-bit | ✅ RPi 4 (clang-16) |
| Linux / x86-64 (CI) | same | AVX2-SSE2 dispatch | ✅ ubuntu-latest (gcc/clang) |
| FreeBSD (kqueue) | kqueue | (compile-gated) | build path present |

**C23 is a real requirement** (enum underlying types, `nullptr`, aligned atomics): the
toolchain floor is **gcc ≥ 13 or clang ≥ 16** — Debian 12 ships clang-16 and is covered;
distros on gcc 12 (bookworm default) must `apt install clang-16` or use trixie/Ubuntu 24.04.

## 7. Evidence pointers

- Numbers: [`benchmarks.md`](./benchmarks.md) · suite: [`../tests/`](../tests/) · A/B harness: [`../benchmarks/bench_vs_gnu.sh`](../benchmarks/bench_vs_gnu.sh)
- CLI equivalence & recipes: [`../comparison.md`](../comparison.md), [`../real_world_usage.md`](../real_world_usage.md)
- Narrative edition: [`EBOOK.md`](./EBOOK.md) / [E-Book PDF](./GNew_Parallel_Scientific_Resource_Management_EBook.pdf?raw=1)
