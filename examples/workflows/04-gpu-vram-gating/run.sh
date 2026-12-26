#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/../../.." && pwd)"
GNEWP="${GNEWP:-$REPO_ROOT/bin/gnewp}"
WORK_DIR="$(mktemp -d "${TMPDIR:-/tmp}/gnewp_wf_04.XXXXXX")"
trap 'rm -rf "$WORK_DIR"' EXIT

python3 "$SCRIPT_DIR/generate_data.py" "$WORK_DIR/targets.txt"

MODE="real-nvml"
if [[ "${USE_REAL_GPU:-0}" != "1" ]]; then
    export GNEWP_MOCK_GPUS="2:8192,16384"
    export GNEWP_MOCK_NVML_LAG=1
    MODE="mock-2gpu (GPU0=8GiB, GPU1=16GiB, 1.5s NVML hold)"
fi

"$GNEWP" -j 4 -k --gpus --vram-per-job 6G --joblog "$WORK_DIR/gpu.log" \
    python3 "$SCRIPT_DIR/gpu_task.py" {} {gpu} \
    :::: "$WORK_DIR/targets.txt" > "$WORK_DIR/gpu.out"

cat "$WORK_DIR/gpu.out"
python3 -c '
import sys
mode = sys.argv[2]
lines = [l.strip() for l in open(sys.argv[1]) if l.strip()]
assert len(lines) == 6, f"expected 6 outputs, got {len(lines)}"
gpus = set()
for line in lines:
    kv = dict(tok.split("=", 1) for tok in line.split())
    assert kv["gpu"] == kv["cuda_visible_devices"], f"mismatch: {line}"
    gpus.add(kv["gpu"])
if mode.startswith("mock-2gpu"):
    assert gpus == {"0", "1"}, f"expected both mock GPUs used, got {gpus}"
print(f"GPU VRAM gating verified ({mode}): 6/6 jobs, GPUs used={sorted(gpus)}")
' "$WORK_DIR/gpu.out" "$MODE"
