# Benchmarks

The SXL benchmark suite compares equivalent workloads across SXL and other
languages. In v1.0.0 the `sxl benchmark <file>` command times a single
program; a cross-language comparison harness is on the roadmap for v2.0,
when a native backend is available.

## Running

```bash
sxl benchmark benchmarks/loop_sum.sx
```

## Methodology

- Each workload uses the same algorithm and the same input size.
- Timing includes only program execution, not process startup.
- Results are reported as wall-clock seconds.
- SXL does not claim to be faster than C, Rust or Mojo without reproducible
  benchmarks. The v1.0.0 tree-walking interpreter is expected to be slower
  than native code; the comparison becomes meaningful once the native
  backend ships.

## Workloads (planned)

- Integer arithmetic
- Floating-point calculation
- Matrix multiplication
- Array processing
- File operations
- Memory allocation
- String processing
- Parallel processing
