# Scientific Workflow Examples for `gnewp`

Five self-contained, offline, stdlib-only (`bash` + `python3`) scientific workflows designed as getting-started blueprints for **GNew Parallel (`gnewp` v0.2.2 + RCRE v2.7.0)**.

Each workflow generates its own synthetic dataset inside a temporary directory (auto-cleaned on exit), runs `bin/gnewp`, and asserts exact correctness parity.

| # | Workflow | Domain | Key Flags | Run Standalone |
| :-: | :--- | :--- | :--- | :--- |
| **01** | [`01-genomics-fastq`](./01-genomics-fastq/) | Bioinformatics | `--pipe --fastq`, `--pipe --fasta`, `--block`, `--audit=json` | `bash examples/workflows/01-genomics-fastq/run.sh` |
| **02** | [`02-cohort-manifests`](./02-cohort-manifests/) | Clinical / Data Science | `--colsep '\t'`, `-k`, `--joblog`, `--resume-failed` | `bash examples/workflows/02-cohort-manifests/run.sh` |
| **03** | [`03-python-workers`](./03-python-workers/) | Cheminformatics / ML | `--worker`, LPT skew balancing, `FIONREAD` EOF safety | `bash examples/workflows/03-python-workers/run.sh` |
| **04** | [`04-gpu-vram-gating`](./04-gpu-vram-gating/) | AI Inference / Cryo-EM | `--gpus`, `--vram-per-job`, `{gpu}`, `CUDA_VISIBLE_DEVICES` | `bash examples/workflows/04-gpu-vram-gating/run.sh` |
| **05** | [`05-hpc-audit-profile`](./05-hpc-audit-profile/) | Numerical HPC / Systems | `--probe`, `--cores=perf\|eff`, `--audit=json`, `--profile`, `-0` | `bash examples/workflows/05-hpc-audit-profile/run.sh` |

## Run All 5 Workflows

```bash
make all
make test-examples
```

On NVIDIA GPU hosts (e.g., `dlbox`), run workflow 04 against live NVML instead of the deterministic 2-GPU mock:

```bash
USE_REAL_GPU=1 bash examples/workflows/04-gpu-vram-gating/run.sh
```
