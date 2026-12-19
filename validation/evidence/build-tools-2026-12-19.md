<!-- SPDX-License-Identifier: MPL-2.0 -->
# Build tools and Make compatibility measurements

On 19 December 2026 we compared the code in `3d87426` against commit
`01b0d93c72a694b3e453328b68cb50d10e1de0e0` in the pinned Linux x86_64
Chimera image. Both used the production Ninja graph, Clang 23.1.7, ThinLTO,
libc++, musl 1.2.6, Python 3.14.11 and Ninja 1.13.2. The executable version
labels were the full baseline hash and the short base identifier `01b0d93`
respectively. File and binary hashes in the [measurement archive](build-tools-2026-12-19.zip)
identify the tested local changes. A [checksum](build-tools-2026-12-19.zip.sha256)
covers the archive.

## Follow-up after PR review

The follow-up fixed forced rebuilds of missing implicit intermediates.
An unchanged second invocation still skips the cleaned intermediate. With
`-B`, the producer must run before its consumer. The regression reproduced
on `3d87426` and passed with the fix in Direct and managed Ninja at one and
four jobs.

We repeated the comparison against the same baseline in Chimera with a
four-CPU quota. All 12 paired intervals included zero change across 1,045
new pairs. Median paired changes were -0.37% for Direct no-op, -0.36% for
managed Ninja no-op, and +0.65% for standalone regeneration. Median paired
peak RSS differences were -4 KiB on conversion and -98 KiB on regeneration.
The executable measured 6,822,232 bytes. The archive includes these results
in `review-bench.json`, `review-pairs.json`, `review-rss.json` and
`review-sha256.json`. The detailed tables below describe the first commit.

## What changed

The first benchmark showed noisy no-op timing and a repeatable cost in
standalone regeneration with automatic CPU limits. The final implementation
reads kernel quota records with bounded buffers, defers environment capture
when a clean stamp does not need it, and matches fixed Ninja bundle names
without rebuilding the full list for each path.

All 12 final paired intervals include zero change. These synthetic workloads
do not establish equivalence on arbitrary projects or rule out smaller
regressions. The dynamic binary grew from 6,767,944 to 6,822,080 bytes (+0.8%).
The largest peak RSS in the standard run went from 27,564 to 27,648 KiB.

## Alternating comparison

Times are medians in milliseconds. The change column uses the median of
individual paired percentage changes, so it can differ from the ratio of
the displayed medians. Positive values mean slower. Each row discards four
warm-up pairs. The order switches between baseline first and candidate first
on successive pairs. Intervals are per-workload percentile estimates from
3,000 bootstrap resamples of the pairs using a fixed seed.

| Workload | Pairs | Baseline ms | Candidate ms | Change | 95% interval |
| --- | ---: | ---: | ---: | ---: | ---: |
| Direct no-op | 160 | 2.163 | 2.154 | -0.22% | -1.01% to +1.23% |
| Managed Ninja no-op | 100 | 3.708 | 3.721 | +0.28% | -1.23% to +1.41% |
| Standalone regeneration check | 160 | 1.127 | 1.143 | +1.86% | -0.36% to +3.06% |
| Direct launch at four jobs | 90 | 9.788 | 9.807 | +1.00% | -0.55% to +2.38% |
| Ninja launch at four jobs | 90 | 7.793 | 7.870 | +1.37% | -1.04% to +2.28% |
| Direct launch at one job | 90 | 9.575 | 9.493 | -0.58% | -2.59% to +1.63% |
| Ninja launch at one job | 90 | 8.144 | 8.113 | +0.31% | -1.96% to +2.61% |
| 32-output no-op | 80 | 4.824 | 4.753 | -0.47% | -1.74% to +0.40% |
| Single input edit | 80 | 8.206 | 8.242 | +0.15% | -0.57% to +0.91% |
| Included configuration edit | 40 | 41.853 | 42.363 | +1.87% | -2.93% to +4.43% |
| Clean configuration and build | 40 | 60.380 | 61.286 | +0.77% | -2.18% to +3.27% |
| 10,000-target conversion | 25 | 162.495 | 162.172 | +0.19% | -0.89% to +0.92% |

The launch cases run 2,000 phony no-op actions. The 32-output fixture
copies files and verifies output content and representative timestamps.
Both executables ran under equal-length paths in separate temporary trees.

## Standard benchmark and reproduction

Run `python tests/bench.py ./omktr --baseline /bench/baseline --repeats 9`.
The standard run times the candidate and baseline in separate blocks.
It showed differences in both directions. Single-job Ninja launch was 3.71%
slower and the single-input edit was 3.93% faster. Standalone regeneration
was 2.56% faster. Flat and nested parallel execution changed by less than
0.2%. The alternating comparison above helps distinguish short-lived
timing variation from repeatable effects.

The archive contains `bench-final.json` and `paired-final.json` for this
candidate. The initial `bench.json` and `paired1.json` cover an earlier
implementation. Files with `before-configuration` in their names record the
run before correcting the configured Ninja path in `--explain`. All 12
intervals included zero change in that run too. A relink changed the default
binary, so we reran the timing and incremental checks after that correction.

To repeat the paired run in Chimera, mount the checkout at
`/work`, put the original executable at `/bench/baseline`, extract the scripts
into `/bench` and run `python /bench/pair.py /bench/results.json`.
The focused `quick.py` probe checks regeneration with automatic and explicit
jobs. Its `quick2.json` retains the last sample block for each flag set.

## Memory

The standard benchmark measures children launched by Python. A separate
check used a small C launcher so that the forked build process would start
from a smaller resident set. Run `python /bench/rss.py` with the same mounts
to reproduce the 10,000-target fixture in `rss.json`. For each workload,
48 alternating pairs followed four warm-ups. The intervals use the same
resampling method on KiB differences as the timing comparison uses on ratios.

| Workload | Baseline median peak KiB | Candidate median peak KiB | Paired difference KiB | 95% interval KiB |
| --- | ---: | ---: | ---: | ---: |
| Conversion | 27,698 | 27,802 | +44 | -44 to +176 |
| Regeneration check | 3,778 | 3,528 | -242 | -308 to -200 |

The observed increase on conversion is small relative to run-to-run
variation. A small memory cost remains possible. The regeneration check
used less memory in this sample.

## Correctness checks

The archive includes `incremental-j1.json` and `incremental-j4.json`.
Both run the [incremental fixtures](../incremental/README.md) against
GNU Make 4.4.1 as an external reference. At each job count, all 27 cases
passed in Direct, managed Ninja and standalone Ninja. The reports show zero
missed rebuilds, stale or missing outputs, unnecessary rebuilds and no-op
rewrites. Results are limited to the fixture inputs and tracked outputs.

The Chimera container test command matched all 860 snapshots with the default
features and again with the optional graph features enabled. The full
ASan/UBSan suite passed before the final configured-path correction.
A dedicated test first reproduced the wrong Ninja selection with a
conflicting executable on PATH. The Gentoo configuration in Chimera then
passed all 13 adapter and 15 build-tool tests. The same two suites passed
with ASan/UBSan and the configured Ninja path. No live Gentoo deployment
was used.
