# Workflow 02: Wide Clinical / NGS Cohort Manifests & Crash Recovery

Demonstrates unlimited `--colsep '\t'` column expansion (`{1}`, `{2/.}`, `{3}`, `{30}`), strict `-k` output ordering, GNU-compatible 9-column `--joblog`, and targeted recovery via `--resume-failed`.

```bash
bash examples/workflows/02-cohort-manifests/run.sh
```

- Generates a 40-row × 30-column tab-separated manifest.
- Injects a transient failure (exit `42`) on `PAT_0017` and verifies the joblog records `Exitval=42`.
- Re-runs with `--resume-failed` and verifies **only** `PAT_0017` is re-executed.
