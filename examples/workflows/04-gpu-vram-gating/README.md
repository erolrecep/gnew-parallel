# Workflow 04: Multi-GPU VRAM-Gated Scheduling (`--gpus` + `--vram-per-job`)

Demonstrates NVML-backed GPU scheduling with `CUDA_VISIBLE_DEVICES` injection, `{gpu}` placeholder expansion, and the 1.5 s per-launch reservation hold ledger.

```bash
# Runs anywhere via deterministic 2-GPU mock (GPU 0: 8 GiB, GPU 1: 16 GiB):
bash examples/workflows/04-gpu-vram-gating/run.sh

# On NVIDIA hosts (e.g. dlbox RTX 5060 Ti), use live libnvidia-ml.so.1:
USE_REAL_GPU=1 bash examples/workflows/04-gpu-vram-gating/run.sh
```
