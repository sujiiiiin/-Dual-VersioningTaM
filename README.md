# Dual-Versioning Software Transactional Memory

A C++17 software transactional memory (STM) implementation with epoch-based
batching, dual-versioned storage, and per-word conflict detection. Developed for
EPFL CS-453 (Concurrent Computing), using the course transactional memory API,
reference implementation, and grading harness.

## Design

- Read-only transactions read a stable committed snapshot within each epoch.
- Read-write transactions track word-level ownership and abort on conflicts.
- Successful writes become visible at epoch boundaries.
- Transactional allocation and deallocation support rollback and deferred reclamation.
- Spin-based batching and cache-line-separated control fields reduce synchronization overhead.

See [the implementation notes](docs/dual-versioning.md) for synchronization,
memory management, limitations, and recorded benchmark results.

## Build and test

Requires a 64-bit Linux environment, Make, GCC/G++ with C++17 support, and POSIX
threads. The shared-address encoding uses a 64-bit pointer representation.

```bash
make -C template build
make -C tests check
make -C reference build
make -C grading build
./grading/grading 453 ./reference.so ./template.so
```

On a shared cluster, run compilation and tests inside a compute-node allocation.
The optional performance runner requires Slurm and enough allocated CPUs to
cover every grader worker thread:

```bash
python3 tests/performance.py 453 2026 454
```

Performance logs and binary snapshots are generated under `tests/logs/` and are
excluded from version control. Historical results and their environment are
described in the implementation notes; performance depends on the hardware and
workload. Local logs retained after cleanup no longer contain binary snapshots.

To remove the main build outputs:

```bash
make -C template clean
make -C reference clean
make -C grading clean
make -C tests clean
```

## Testing methodology

### Deterministic concurrency tests

Run `make -C tests check` to exercise read-your-writes, repeated writes,
read-only snapshots, read/write conflicts, partial-operation rollback,
transactional allocation and deallocation, independent concurrent writers,
alignment handling, region isolation, and segment-slot reuse. The tests use
white-box access only to schedule batches deterministically; transactional
operations use the public API. Keep assertions enabled when running these tests.

### Official course grader

Build `reference/`, `template/`, and `grading/` as shown above. For a single seed,
run `./grading/grading 453 ./reference.so ./template.so`. For the recorded
three-seed procedure, run `python3 tests/performance.py 453 2026 454` inside a
Slurm allocation that covers all grader workers. The runner rebuilds the three
components, saves binary hashes and environment metadata, and records timings,
exit codes, and correctness-check outcomes in `tests/logs/`.

The unmodified grader runs the same workload against the reference and this
implementation. In the recorded run, it used 40 worker threads, 5,000
transactions per worker, and seven repetitions per seed. Its reported round time
is the mean of the five fastest repetitions, discarding the two slowest.
Speedup is reference round time divided by implementation round time.

The grader also checks multi-word read/write operations with different
alignments, multiple independent transactional memories, many segment
allocations, large-region writes, and recycling of base and freed memory.
A successful run must exit with code 0 and report `No shortcuts detected`.

## Recorded official-grader results

The latest saved run of the official course grader was performed by the author
on **December 6, 2026**, on the Izar cluster (Slurm job `3278430`, node `i33`).
The machine had two Intel Xeon Gold 6230 processors at 2.10 GHz, with 40 physical
cores and one hardware thread per core. The allocation and CPU affinity covered
all 40 grader workers. The compiler was GCC/G++ 11.3.0; the implementation and
grader were built with `-O2` and C++17.

| Seed | Reference round time (ms) | This implementation (ms) | Speedup | Grader checks | Exit code |
| --- | ---: | ---: | ---: | --- | ---: |
| 453 | 2188.72 | 703.794 | 3.10989× | Passed | 0 |
| 2026 | 2225.37 | 708.026 | 3.14306× | Passed | 0 |
| 454 | 2198.52 | 755.304 | 2.91078× | Passed | 0 |

All three seeds completed the workload correctness checks and reported
`No shortcuts detected`. The measured speedup over the course reference was
**2.91–3.14×**. These are the author's cluster measurements using the official
grader, rather than a score issued by the remote course evaluation service.

The table was transcribed from
`tests/logs/performance-3278430-20261206T224714Z/summary.csv` and checked against
the corresponding grader logs and `metadata.json`. Raw logs remain local and
are excluded from Git; the results above are preserved in this README.

## Repository layout

| Path | Contents |
| --- | --- |
| `template/` | Dual-versioning STM implementation |
| `include/` | Course-provided C/C++ transactional memory interface |
| `tests/` | Concurrency, rollback, reclamation tests, and performance runner |
| `reference/` | Course-provided reference implementation |
| `grading/` | Course-provided correctness and performance harness |
| `playground/` | Supporting runner code |
| `sync-examples/` | Course-provided synchronization examples |
| `docs/` | Implementation notes and local course materials |
| `submit.py` | Original course submission utility |

## Acknowledgments

Based on the [EPFL CS-453 course project repository](https://github.com/LPD-EPFL/CS453-2026-project).
The course infrastructure and reference code originate from that repository;
the dual-versioning implementation and its additional tests are in `template/`
and `tests/`.
