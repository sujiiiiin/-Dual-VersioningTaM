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
