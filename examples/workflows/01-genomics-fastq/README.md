# Workflow 01: Genomics FASTQ & FASTA SIMD Streaming

Demonstrates zero-copy `mmap` + SIMD record-boundary splitting for bioinformatics streams using `--pipe --fastq`, `--pipe --fasta`, `--block`, and `--audit=json`.

```bash
bash examples/workflows/01-genomics-fastq/run.sh
```

- Generates 20,000 variable-length (60–120 bp) synthetic FASTQ reads and 500 multi-line FASTA contigs.
- Verifies **0 split records** across all parallel worker chunks (`reads == 20000`, `passed_q30 == 15000`, `contigs == 500`).
- Emits and validates structured `--audit=json` telemetry.
