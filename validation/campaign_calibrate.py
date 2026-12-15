#!/usr/bin/env python3
# Copyright 2026 Openmktr contributors
# SPDX-License-Identifier: MPL-2.0
"""Bounded local scratch/compilation calibration; never qualification evidence."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import json
import os
from pathlib import Path
import shutil
import subprocess
import time


def calibrate(root, compiler, minimum_seconds=10):
    root.mkdir(parents=True, exist_ok=False)
    result = {"schema": 1, "kind": "exploratory-resource-calibration",
              "affinity": sorted(os.sched_getaffinity(0)),
              "compiler": str(Path(compiler).resolve()), "jobs": [],
              "thermal_telemetry": "unavailable unless exported by host",
              "memory_before": Path('/proc/meminfo').read_text(),
              "pressure_before": {p.name: p.read_text() for p in Path('/proc/pressure').glob('*')}}
    block = bytearray(64 * 1024 * 1024)
    start = time.perf_counter()
    for _ in range(16):
        copied = block[:]
    result['python_bytearray_copy_gib_per_second'] = 1 / (time.perf_counter() - start)
    scratch = root / 'scratch.bin'
    start = time.perf_counter()
    with scratch.open('wb', buffering=0) as stream:
        for _ in range(4):
            stream.write(block)
        os.fsync(stream.fileno())
    result['fsync_write_mib_per_second'] = 256 / (time.perf_counter() - start)
    start = time.perf_counter()
    with scratch.open('rb', buffering=0) as stream:
        while stream.readinto(block):
            pass
    result['warm_read_mib_per_second'] = 256 / (time.perf_counter() - start)
    scratch.unlink()
    source = root / 'calibration.cc'
    source.write_text('template<int N> struct F { static unsigned f(unsigned x) { return F<N-1>::f(x*1664525u+1013904223u)^x; }};\n'
                      'template<> struct F<0> { static unsigned f(unsigned x) { return x; }};\n' +
                      '\n'.join(f'unsigned f{i}(unsigned x) {{ return F<32>::f(x+{i}); }}' for i in range(160)))
    for jobs in (8, 16, 24, 32):
        start = time.perf_counter()
        def compile_one(index):
            output = root / f'j{jobs}-{index}.o'
            subprocess.run([compiler, '-std=c++17', '-O2', '-c', str(source), '-o', str(output)], check=True,
                           stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
            output.unlink()
        units = 0
        with ThreadPoolExecutor(max_workers=jobs) as pool:
            while time.perf_counter() - start < minimum_seconds:
                list(pool.map(compile_one, range(64)))
                units += 64
        result['jobs'].append({'jobs': jobs, 'translation_units': units,
                               'seconds': time.perf_counter() - start,
                               'memory': Path('/proc/meminfo').read_text(),
                               'pressure': {p.name: p.read_text() for p in Path('/proc/pressure').glob('*')}})
        (root / 'calibration.json').write_text(json.dumps(result, indent=2) + '\n')
    result['selected_development_jobs'] = max(result['jobs'], key=lambda x:x['translation_units']/x['seconds'])['jobs']
    (root / 'calibration.json').write_text(json.dumps(result, indent=2) + '\n')
    return result


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--root', type=Path, required=True)
    parser.add_argument('--compiler', default=shutil.which('clang++'))
    parser.add_argument('--minimum-seconds', type=float, default=10)
    args = parser.parse_args()
    if not args.compiler:
        parser.error('Clang++ is required')
    if args.minimum_seconds <= 0:
        parser.error('minimum-seconds must be positive')
    result = calibrate(args.root, args.compiler, args.minimum_seconds)
    print(json.dumps({k:v for k,v in result.items() if k in (
        'kind', 'selected_development_jobs', 'python_bytearray_copy_gib_per_second',
        'fsync_write_mib_per_second', 'warm_read_mib_per_second')}, indent=2))
    print(json.dumps([{'jobs':r['jobs'], 'units_per_second':r['translation_units']/r['seconds']}
                      for r in result['jobs']], indent=2))
