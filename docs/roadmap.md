# Roadmap — Cross-Device Acceleration Game Plan (anchored on Raspberry Pi 5)

**Date:** 2025-11-07 · **Codebase:** `gnewp` v0.2.2 · **Companions:** [audited benchmarks](./benchmarks.md) · [architecture](./architecture.md)

**Test device:** `rpi5ai` — Raspberry Pi 5, Debian 13 (trixie), aarch64, kernel 6.18, gcc 14.2 · plus the edge-cluster **RPi 4** (`rpi01`, Debian 12, clang-16)
**Reference device:** Apple M5 Max (macOS, 18 logical cores, 128 GiB)

---

## 1. Executive Summary

We synced the v0.2.2 tree to the Pi, built it with gcc, and ran **everything**: the full
24-suite / 410-assertion test suite (all green on Linux/aarch64/epoll), the official
`bench_vs_gnu.sh` A/B suite, and a set of device micro-benchmarks.

**Headline: the engine's advantage *widens* on the Pi** where it matters most:

| Workload class | M5 Max | RPi 5 (A76) | Why |
|---|---|---|---|
| Cold 1-job start | 24.3× vs GNU | **85.9×** vs GNU | Perl init is proportionally slower on A76; our C engine is ~1.2 ms either way |
| Ordered orchestration (400–500 jobs) | 6–9× | **19–20×** | same effect, amplified |
| `--pipe` 256 MiB | 3.5× (2.14 GiB/s) | **4.4×** (1.49 GiB/s) | 1 MiB pipe buffers + NEON cut detection hold up |
| Per-item Python (A6) | 1.9× | **1.3×** | **child cost dominates on weak devices** — this is where the plan targets |
| `--worker` amortization | 30.8× | **47.8×** | Pi Python startup is 164 ms — persistent workers eliminate it |

The plan below (5 phases) targets the *device-class* levers: device-aware scheduling
(big.LITTLE affinity), I/O scaling, worker intelligence, SIMD future-proofing, and a
distribution/CI story that turns any ARM box into a verified target. Expected aggregate:
another **1.2–2.5×** on the workloads where gnewp currently leaves device-specific
savings on the table, plus making `--worker` and auto-`-j` *smarter* so users get the
big wins without flag knowledge.

---

## 2. What Was Done on the Pi (this session)

| Step | Result |
|---|---|
| rsync tree (v0.2.2) → `~/gnew-parallel` on rpi5ai | done |
| `make all CC=gcc` (Linux path: epoll, `pipe2`+CLOEXEC, `F_SETPIPE_SZ` 1 MiB) | ✅ clean build, zero warnings of note |
| `make test` — **both** suites | ✅ **131 + 279 = 410 assertions, all pass** (epoll, signals, workers, GPU-mock, `-k` parking, SIGTERM — all portable) |
| Installed `parallel` 20240222 + `time` via apt | done (for A/B + RSS measurement) |
| `benchmarks/bench_vs_gnu.sh` (full, A/B) | ✅ complete run — numbers in §3 |
| Micro-benchmarks (fork, Python startup, bandwidth, -j scaling, commit path) | ✅ numbers in §3 |
| **Bug found & fixed:** bench script assumed `/usr/bin/time` (mac-only habit) → silent death under `set -euo pipefail` on any distro without it | ✅ added `command -v` guard + `n/a` fallback (committed below) |

---

## 3. RPi 5 Reference Data (measured)

### 3.1 Hardware

| Property | Value |
|---|---|
| CPU | 4× Arm **Cortex-A76** @ 2.4 GHz (part 0xd0b, ARMv8.2, 128-bit NEON, **no SVE**), no HT |
| DVFS | governor `ondemand`, 1.5–2.4 GHz; measured 1.7 GHz idle → 2.4 GHz after burst |
| RAM | **16 GiB** LPDDR4X (`MemTotal` 16.6 GiB); single-stream `memmove` ≈ **4.5 GiB/s** |
| Storage | `/tmp` = 8 GiB **tmpfs**; root = eMMC/SD (cached reads indistinguishable when hot) |
| OS | Debian 13 trixie, gcc 14.2, glibc 2.41, bash 5.2, GNU parallel 20240222 |

### 3.2 Device costs that shape the plan

| Cost | RPi 5 | M5 Max | Consequence |
|---|---|---|---|
| fork+exec (direct) | **0.42 ms** | ~0.1 ms | orchestration edge widens |
| fork+exec via `sh -c` | 0.54 ms (+28%) | — | shell-bypass spawn design pays back more here |
| `python3 -c pass` startup | **164 ms** | ~30–50 ms | per-item Python is the *weakest* class; `--worker` is the fix |
| Single-stream memcpy | 4.5 GiB/s | ~40 GiB/s | absolute pipe throughput caps lower; *relative* edge holds |
| Cold start (gnewp) | **1.2 ms / 1.6 MiB RSS** | 7.6 ms / 2.0 MiB | negligible on-device footprint |

### 3.3 Official bench A/B on the Pi (median, `bench_vs_gnu.sh`)

| Case | gnewp | GNU 20240222 | Speedup |
|---|---|---|---|
| A1 cold 1-job | 1.2 ms / 1.6 MiB | 103.1 ms / 18.5 MiB | **85.9× / 11.5× leaner** |
| A2 1,000 short CLI (`-j 12`) | 145.8 ms | 2,570.0 ms | **17.6×** |
| A3 400 ordered + path mods (`-j 12 -k`) | 55.2 ms | 1,081.3 ms | **19.6×** (byte-identical) |
| A4 500-row TSV (`-j 12 -k`) | 72.1 ms | 1,365.5 ms | **18.9×** (byte-identical) |
| A5 256 MiB `--pipe` (`--block 16M -j 12`) | 169.3 ms @ **1.49 GiB/s** | 742.1 ms @ 0.34 | **4.4×** (1,310,720 matches both) |
| A6 300 Python (`-j 6`) | 2,330.2 ms | 3,118.9 ms | **1.3×** |
| B1 192 MiB FASTQ atomic (`-j 12`) | 165.7 ms @ 1.01 GiB/s | 503.4 ms @ 0.33 | **3.0×** + record-safe |
| B2 `--worker` 300 tasks (6 procs) | **48.8 ms** | — | **47.8×** vs own per-item, **63.9×** vs GNU |

### 3.4 Scheduling & I/O micro-data

- **`-j` sweep (A2, 1,000 jobs):** `-j 1` 293 ms · `-j 2` 163 ms · **`-j 4` 127 ms (min)** · `-j 8` 139 · `-j 12` 137 → **the bench's fixed `-j 12` is 7% slower than auto on a 4-core box**.
- **`-k` commit path (16 jobs × 2 MiB):** piped 57 ms / file 54 ms / `grep`-downstream 252 ms → the engine's commit copy is *not* the bottleneck; downstream readers are (32 MiB + 16 forks in 54 ms).
- **Pipe buffer:** `/proc/sys/fs/pipe-max-size` = 1 MiB; engine already sets `F_SETPIPE_SZ` 1 MiB on Linux.
- **mmap path** (regular-file stdin) already engages with `MADV_SEQUENTIAL`.

---

## 4. The Time Model (why the plan targets what it targets)

For a job batch of *N* items with per-item child cost *C*, orchestration cost *O*
(≈17 µs/job on the Pi at `-j 4`), and *k* workers:

```
T ≈ max( ΣC/k + O·N , pipeline-overhead )      (per-item mode)
T ≈ N·C̄/k + C_start                            (--worker mode: C_start amortized once)
```

On the Pi: `O` is small but `C` is *large and device-bound* (0.42 ms fork floor; 164 ms
Python; LPDDR4X-capped I/O). Therefore:

1. **Orchestration-dominated workloads** (A1–A5) → edge *widens* automatically; no work needed, just verify.
2. **Child-dominated workloads** (A6-class) → the only structural levers are **amortization** (`--worker`), **cheaper children** (smaller runtime, pre-warm), and **better worker sizing**.
3. **I/O-bound workloads** (A5/B1) → edge scales with memory bandwidth; lever is *moving fewer bytes through more expensive paths* (zero-copy, bigger buffers, `MADV_DONTNEED`).

The plan attacks (2) and (3) with device-aware behavior, and hardens (1).

---

## 5. The Game Plan

### Phase 0 — Portability hardening · *~half day · PARTIALLY DONE*
Make the toolchain + suites run unattended on *any* device, which is the precondition for everything else.

| Item | Detail | Status |
|---|---|---|
| Bench script `/usr/bin/time` guard | `command -v` check + `n/a` fallback for RSS ratio | ✅ **done this session** (committed with this plan) |
| Device bring-up doc | One-page: `apt install time parallel` (optional), `make all CC=gcc`, `make test` — for RPi OS / Jetson / any glibc box | ☐ new `docs/devices.md` |
| Suite portability fixes | Any further platform gaps surfaced by Phase 5 CI (e.g. BSD vs GNU `paste`, `pgrep` flags) | ☐ tracked as CI finds them |
| **Exit criterion** | `make all && make test` green, unattended, on rpi5ai (✅ already true), RPi4 image, Jetson, ubuntu-latest x86, macos |

### Phase 1 — Device-aware scheduling · *1–2 days*
Turn the macOS-only `--cores` into a real cross-device knob, and make auto-`-j` *honest* on SBCs.

| Item | Detail | Expected gain |
|---|---|---|
| **`--cores=perf\|eff` on Linux = big.LITTLE affinity** | Detect core groups from `/proc/cpuinfo` `CPU part` + `topology/` (RPi4: 4× A72 + 4× A53; Orin: A78AE clusters; x86: L3 groups). `perf` → `sched_setaffinity` to the big group for *children* (new `POSIX_SPAWN_SETSIG…` sibling: `posix_spawnattr_setaffinity_np`); `eff` → small group; `all` → no pinning. RPi5 (homogeneous) → clean no-op with a one-line note | **Up to 1.5–2× on RPi4** for latency-sensitive batches (A72 ≈ 2× A53 IPC); removes noisy-neighbor surprises on shared SBCs |
| **Auto-`-j` = min(quota, physical-cores), documented** | Already resolves to 4 on the Pi; make the *bench* and the *marketing copy* use it (fixed `-j 12` on a 4-core box costs 7% of A2) | 5–10% on A2-class at SBC core counts; correct story in README/comparison |
| **Adaptive slot pressure** | The PSI `--no-mem-guard` throttle exists; extend with load-aware *slot shrink* when `sched_getloadavg` > 1.5×cores (shared devices like this Pi, which also runs the user's uvicorn app) | Protects interactive use; avoids the -j12≈-j8 regression in noisy conditions |
| **Verification** | `-j` sweep + A2/A3 re-run on rpi5 + RPi4 borrow; affinity proven by `taskset -p` on children in a new e2e test | gate: no regression on M5; affinity assert green on arm |

### Phase 2 — I/O scaling for bandwidth-poor devices · *2–4 days*
LPDDR4X caps single-stream at ~4.5 GiB/s; every byte copied in userspace is *double*-expensive there.

| Item | Detail | Expected gain |
|---|---|---|
| **Pipe buffer auto-sized to `--block`** | `F_SETPIPE_SZ = min(block, /proc/sys/fs/pipe-max-size)` per capture pipe (currently fixed 1 MiB) | fewer capture `read()` syscalls on `--block 8–16M` workloads; est. **10–20% on A5/B1-class** |
| **Zero-copy ordered commit (`splice`/`sendfile`)** | When a `-k` parked node spilled to a file *and* stdout is a pipe, `splice()` file→pipe instead of the 64 KiB userspace bounce; file/terminal stdout keeps the current path | measured commit path is only ~5–10% of A3-class today → **5–15% on big-output `-k` pipelines** (honest rating after the 54 ms/32 MiB measurement) |
| **`MADV_DONTNEED` walk on the mmap input** | Free consumed file pages as chunks commit (keeps 8 GiB-class inputs out of the 16 GiB RAM envelope on the Pi) | prevents OOM-class failures on big `::::` inputs; no speed change (correctness/safety win) |
| **Docs: `/tmp` (tmpfs) for inputs** | Pi `/tmp` = 8 GiB tmpfs; SD-cold reads are 10–100× slower | user-side 10× on cold `::::` |
| **Verification** | A5/B1 re-runs at `--block` ∈ {4K,16M,64M} with `strace`-counted syscalls; 4 GiB `::::` input stress under `ulimit -v` | gate: A5 ≥ 1.8 GiB/s target on rpi5; zero RSS growth on the 4 GiB input |

### Phase 3 — Worker intelligence · *2–3 days*
The single biggest *perceived* win on weak devices: on the Pi, `--worker` turns A6-class from 2.3 s into ~0.05 s (47.8×) — but only if users *use* it and it stays balanced.

| Item | Detail | Expected gain |
|---|---|---|
| **Size-balanced batch partitioning** | Replace even round-robin with prefix-sum bin packing when item byte sizes vary > 4× (FASTQ/BAM records do) → tail latency = min-max instead of mean-max | est. **1.3–2× on B1-class** (variable-length records); zero cost for uniform items (fast path kept) |
| **Advisory, not magic** | If the template starts with an interpreter (`python3|node|ruby|perl`) and N items > 20 and no `--worker` given, print one stderr line: `tip: --worker would amortize ~164 ms startup ×300 here (≈48x on this host)`. Measured per-host, never changes behavior | converts A6-class users to the 47.8× path without any learning |
| **Worker pre-warm** | Spawn the pool *before* the first batch feeds (overlap interpreter startup with input scanning) | removes 1×164 ms off B2-class critical path |
| **`--worker` + `-k` semantics doc** | Ordered output across a persistent pool (document batch-granularity ordering) | correctness story for the 47.8× path |
| **Verification** | B1/B2 re-runs + new suite cases: size-spike input asserts balanced tails; advisory appears exactly once; pre-warm shaves measured cold gap | gate: B2 cold gap −164 ms on rpi5 |

### Phase 4 — SIMD future-proofing (A76 now, SVE later) · *1–2 days*
The RPi 5's A76 is 128-bit NEON only, but the *code* should ride future ARM automatically.

| Item | Detail | Expected gain |
|---|---|---|
| **Runtime SVE dispatch in RCRE HAL** | `getauxval(AT_HWCAP) & HWCAP_SVE` + `sve_vl()` at init; SVE variants of the two hot kernels (`find_byte`/`find_all` used by recend/colsep/FASTQ cut search); 128-bit NEON remains the aarch64 baseline | **no RPi5 change** (verified NEON path) but auto **2–4× on Graviton3/Neoverse-V / A710** cloud ARM — same binary |
| **`--probe` diagnostic** | one-shot: print HAL path, vector width, topology (logical/perf/eff/quota), pipe buffer, epoll/kqueue, sanitizers — for support & CI logs | turns “why is my ARM box slow” into one command |
| **A76 NEON kernel study** | Micro-bench `gnp_find_record_cut` at 64B–16 MiB on rpi5 vs M5; test 2×128 (32 B/iter) unrolling of the widening scan | est. 1.1–1.3× on cut search if latency-bound; if not, documented as “already optimal on A76” (a fine result for the report) |
| **Verification** | `--probe` golden-output test; SVE path exercised under QEMU/s390x-SVE CI or Graviton; NEON micro-bench table into `docs/benchmarks.md` |

### Phase 5 — Distribution & CI: *every* ARM box is a verified target · *1–2 days + infra*
The plan's force multiplier: stop re-discovering device bugs manually.

| Item | Detail |
|---|---|
| **Self-hosted `rpi5` runner in `ci.yml`** | You already maintain rpi5ai. Add a job (or `ssh`-driven step) that runs `make all && make test && make test-sanitizers(CC=gcc) && make fuzz` on the Pi nightly/PR — the exact battery that took this session, automated |
| **`raspberry-pi-os` smoke tier** | QEMU `aarch64` GitHub runner for a fast *parity* job (unit suites + `--probe`), full suites on the real self-hosted Pi |
| **RPi4 + Jetson matrix rows** | RPi4 validates the big.LITTLE affinity (Phase 1); Jetson AGX validates the *real* NVML path (no mock) — both as self-hosted labels, same job template |
| **`musl` static build target** | `make static` (musl-gcc / zig cc) → single-file `gnewp` for any aarch64 box (RPi OS versions, Yocto, Jetson, no-glibc containers); add to release artifacts |
| **Release note per device class** | `docs/devices.md` + README badge: “verified: macOS arm64 · Linux aarch64 (RPi5) · Linux x86_64 · (RPi4, Jetson, Graviton as landed)” |

---

## 6. Expected Impact Matrix (after Phases 0–3)

| Workload class | RPi 5 today | after plan | M5 Max | why |
|---|---|---|---|---|
| A1 cold start | 85.9× vs GNU | ~same (already near floor) | ~same | floor is child exec, not engine |
| A2/A3/A4 orchestration+`-k` | 17–20× | **1.1–1.3× more** (auto-`-j`, big.LITTLE on Pi4, buffer sizing) | 1.05× | context-switch & affinity savings |
| A5/B1 pipe | 4.4× / 3.0× | **1.2–1.5× more** (buffer=block, zero-copy commit, SVE on cloud ARM) | 1.1× | bandwidth-poor devices gain most |
| A6 per-item interpreters | 1.3× | **advisory → user opts into 47.8×** `--worker` path | advisory → 30× | amortization is the only structural fix |
| B2 workers | 47.8× | **~1.3× more** (balanced partitioning, pre-warm) | 1.2× | tail-latency removal |

---

## 7. Verification Protocol (per phase)

Every phase lands only with this battery, run on **all three** of rpi5ai, M5 Max, and CI:

1. `make all` clean build (gcc on Linux, clang on mac)
2. `make test` — 24 suites / ≥ 394 assertions
3. `make test-sanitizers` — zero leaks/UB (gcc sanitizers on the Pi; clang in CI)
4. `make fuzz` — 25k iterations
5. `benchmarks/bench_vs_gnu.sh` — full A/B, completed-work assertions (now portable)
6. Phase-specific micro-gate from the phase table (e.g. `-j` sweep min must be at auto-`-j`; B2 cold gap must shrink; A5 syscall count must drop)
7. No regression > 5% on any Part A row on *any* device (run-to-run noise band measured at ±5%)

---

## 8. Risks & Open Questions

- **Shared device noise:** rpi5ai also hosts the fitness-app (uvicorn) — baseline captures must come from quiescent windows (or pin the bench via `nice`/cgroup); the Phase 1 adaptive-`-j` work mitigates this in normal use.
- **Debian `time` package variance:** the bench guard handles absence, but *distributions* differ in `/usr/bin/time -v` formatting — the awk parsers should be fuzzed against gnumax/Linux-`time` outputs in Phase 0.
- **big.LITTLE detection heuristics** can be wrong on exotic SoCs — the affinity feature must fail *soft* (fall back to `all` + one-line warning), never refuse to run.
- **SVE is out of RPi scope** but in-repo: it lives in the RCRE HAL (`../rcre`) — Phase 4 needs a coordinated RCRE PR; gnewp only consumes the dispatch.
- **QEMU aarch64 perf numbers are meaningless** — QEMU is for *correctness* CI only; all performance claims must cite a real arm device (Pi5 / Pi4 / Graviton).
- **Calibrated (RPi 4, `rpi01`):** the cluster nodes expose only 4× A72 (A53s kernel-offlined; `possible=0-3`), ondemand @ 1.2–1.8 GHz, Python startup **514 ms**, fork ≈ 1.0 ms; full suite + A/B green under clang-16 (Debian 12 ships no gcc-13 — the C23 floor in practice is clang-16 there). Affinity defaults still to be measured on an 8-CPU (4×A72+4×A53) variant before Phase 1 ships.

---

## 9. Appendix — RPi 5 raw session data

```text
Hardware : 4× Cortex-A76 (0xd0b) 2.4 GHz, ondemand 1.5–2.4 GHz, 16.6 GiB LPDDR4X,
           /tmp 8 GiB tmpfs, Debian 13 trixie, gcc 14.2, kernel 6.18.39+rpt-rpi-2712
Suites   : core 12/12 (131) + extra 12/12 (279) = 410 assertions, all green
Fork     : 0.42 ms direct exec · 0.54 ms via sh -c   (M5: ~0.1 ms)
Python   : python3 -c pass = 164 ms                  (M5: ~30–50 ms)
Memmove  : single-stream 64 MiB ≈ 4.5 GiB/s
A1       : gnewp 1.2 ms / 1.6 MiB   vs GNU 103.1 ms / 18.5 MiB   (85.9× / 11.5×)
A2       : 145.8 ms vs 2570.0 ms  (17.6×)   ·  -j sweep: 1:293 2:163 4:127* 8:139 12:137 ms
A3       : 55.2 ms vs 1081.3 ms   (19.6×, byte-identical)
A4       : 72.1 ms vs 1365.5 ms   (18.9×, byte-identical)
A5       : 169.3 ms @1.49 GiB/s   vs 742.1 ms @0.34  (4.4×, 1,310,720 matches both)
A6       : 2330.2 ms vs 3118.9 ms (1.3×)
B1       : 165.7 ms @1.01 GiB/s   vs 503.4 ms @0.33  (3.0×, record-safe)
B2       : 48.8 ms (6 procs, 300/300)  → 47.8× vs own per-item · 63.9× vs GNU
Commit   : -k 16×2 MiB: piped 57 ms · file 54 ms · grep-downstream 252 ms (33,554,432 B verified)
Pipe buf : /proc/sys/fs/pipe-max-size = 1048576 (engine sets 1 MiB)
Fix      : bench /usr/bin/time guard (commit 685197c) · apt time+parallel installed on devices
Repro    : rsync -a --exclude bin --exclude '*.o' --exclude .git gnew-parallel/ rpi5ai:~/
           ssh rpi5ai 'cd ~/gnew-parallel && make all CC=gcc && make test CC=gcc && bash benchmarks/bench_vs_gnu.sh'
```

**Bottom line:** the engine is *already* a 20–86× force on the Pi where it counts; the plan
harvests the remaining device-specific 1.2–2.5× (scheduling + I/O + workers), future-proofs
the SIMD path, and — most importantly — wires the Pi (and every ARM box after it) into CI so
the next device-class regression is caught in a merge queue, not in a user's lab.
