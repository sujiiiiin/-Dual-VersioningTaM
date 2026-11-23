#!/usr/bin/env python3
"""Run unchanged official grader on a fully allocated Slurm compute node."""
import csv
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import sys
from datetime import datetime, timezone


def main():
    root = Path(__file__).resolve().parents[1]
    if not os.environ.get('SLURM_JOB_ID'):
        raise SystemExit('Run inside a Slurm allocation, never on the login node.')
    workers = os.cpu_count()
    available = len(os.sched_getaffinity(0))
    allocated = int(os.environ.get('SLURM_CPUS_PER_TASK', '0'))
    if not workers or min(available, allocated) < workers:
        raise SystemExit(f'Official grader uses {workers} workers, but affinity has '
                         f'{available} CPUs and allocation has {allocated}.')
    seeds = [int(s) for s in sys.argv[1:]] or [453, 2026, 454]
    stamp = datetime.now(timezone.utc).strftime('%Y%m%dT%H%M%SZ')
    out = root / 'tests' / 'logs' / f'performance-{os.environ["SLURM_JOB_ID"]}-{stamp}'
    out.mkdir(parents=True)
    print(f'Results: {out}', flush=True)
    metadata = dict(host=socket.gethostname(), utc=stamp, workers=workers,
                    affinity=sorted(os.sched_getaffinity(0)), seeds=seeds,
                    slurm={k: v for k, v in os.environ.items() if k.startswith('SLURM_')},
                    cpu=subprocess.check_output(['lscpu'], text=True),
                    compiler=subprocess.check_output(['g++', '--version'], text=True))
    with (out / 'build.log').open('w') as log:
        for directory in ['reference', 'template', 'grading']:
            subprocess.run(['make', '-C', str(root / directory), 'build', '-B'],
                           stdout=log, stderr=subprocess.STDOUT, check=True)
    # Snapshot binaries so other builds cannot change a running benchmark.
    artifacts = ['reference.so', 'template.so', 'grading/grading']
    metadata['sha256'] = {}
    for artifact in artifacts:
        destination = out / Path(artifact).name
        shutil.copy2(root / artifact, destination)
        metadata['sha256'][artifact] = hashlib.sha256(destination.read_bytes()).hexdigest()
    (out / 'metadata.json').write_text(json.dumps(metadata, indent=2) + '\n')
    with (out / 'summary.csv').open('w') as table:
        writer = csv.writer(table)
        writer.writerow(['seed', 'reference_ms', 'dual_ms', 'speedup', 'exit_code', 'checks_passed'])
        for seed in seeds:
            logfile = out / f'grading-{seed}.log'
            print(f'Running seed {seed}', flush=True)
            with logfile.open('w') as log:
                completed = subprocess.run([str(out / 'grading'), str(seed),
                                            str(out / 'reference.so'), str(out / 'template.so')],
                                           stdout=log, stderr=subprocess.STDOUT, cwd=root)
            output = logfile.read_text()
            rounds = re.findall(r'Average round execution time: ([0-9.]+) ms', output)
            speedup = re.search(r'-> ([0-9.]+) speedup', output)
            passed = 'No shortcuts detected' in output
            row = [seed, rounds[0] if rounds else '', rounds[1] if len(rounds) > 1 else '',
                   speedup.group(1) if speedup else '', completed.returncode, passed]
            writer.writerow(row)
            table.flush()
            print(row, flush=True)
            if completed.returncode or not passed:
                raise SystemExit(f'Grader failed; inspect {logfile}')
    print('Performance runs complete.', flush=True)


if __name__ == '__main__':
    main()
