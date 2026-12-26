<!-- SPDX-License-Identifier: MPL-2.0 -->
# Performance after the first-use fixes

This report preserves the commands used for the original measurements.
For new builds, see the [current command guide](build-tools.md).

26 December 2026 · Linux x86-64 · Baseline `38420d8` · [First-use verification](first-use-verification.md)

Two regressions surfaced during measurement. The required-input check spent
extra time and memory on compiler-generated rules, and the fourth recursive
build reran 32 recipes with unchanged inputs. Both are fixed. The measured
repeat builds showed no consistent material slowdown.

**The first managed build of unverified files still costs more.** In a tree
with 10,000 existing outputs and no recipe records, the baseline kept every
output. The new default rebuilt all 10,000. That first invocation took 7.82 s
versus 4.77 s in one paired run. The cost depends on the recipes. A compiler
can cost considerably more than this fixture's file copies.

This protects against keeping a binary produced with the wrong flags when
switching from Direct to Ninja. On a trusted prebuilt tree, using
`omktr build --adopt-current -j4 all` consistently kept all 10,000 timestamps.
Across five fresh pairs, the median was 4.38 s versus 4.31 s for the original
timestamp-based behavior. A separate test changed the recipe after adoption.
Both managed and standalone Ninja ran the changed recipe exactly once.

## Results

Times below are median wall milliseconds per invocation unless a row identifies
a sequence. Each column uses the same workload, with an independent tree.

| Workload | Baseline | With fixes | Pairs |
| --- | ---: | ---: | ---: |
| Direct, tiny current build | 1.597 | 1.596 | 151 |
| Managed, tiny current build | 3.035 | 3.065 | 151 |
| Direct, 60,000 empty header rules | 56.94 | 56.08 | 23 |
| Direct, same rules and missing optional file | 58.46 | 56.46 | 21 |
| JSON target listing, 60,000 header rules | 107.43 | 101.26 | 21 |
| Direct, 10,000 current outputs | 50.72 | 49.51 | 7 |
| Direct, one missing output | 52.25 | 52.81 | 7 |
| Direct, one edited input | 52.90 | 52.35 | 7 |
| Managed, 10,000 current outputs | 57.74 | 57.49 | 7 |
| Managed, one missing output | 62.66 | 62.15 | 7 |
| Managed, one edited input | 62.75 | 62.08 | 7 |
| Direct, clean Clang build of 32 objects | 167.83 | 168.97 | 15 |
| Direct, recompile after configuration change | 167.13 | 166.90 | 15 |
| Managed, clean Clang build of 32 objects | 200.85 | 201.53 | 15 |
| Managed, recompile after configuration change | 201.17 | 206.94 | 15 |
| Managed, ten builds of 32 recursive children | 606.21 | 594.11 | 7 |
| Standalone Ninja, no-op regeneration | 1.293 | 1.283 | 151 |
| Standalone Ninja, edit one of 32 inputs | 8.58 | 8.59 | 71 |
| Workspace, repeat a build | 63.15 | 63.41 | 21 |
| Workspace, display status | 50.76 | 51.23 | 21 |
| Tk, select one package among 30,000 | 8.51 | 5.33 | 124 |
| Tk, select 45 packages among 30,000 | 8.89 | 5.50 | 124 |

For the managed configuration rebuild, the difference between medians was
2.9%. The candidate was slower in 9 of 15 pairs, with a median per-pair change
of +1.1%. Variability leaves room for a small slowdown. The executable grew
by 13,000 bytes (+0.19%). The 10,000-target conversion measured 184.92 versus
187.78 ms over nine runs per binary, with peak RSS of 27,744 and 27,740 KiB.

## What changed and what the tests protect

- **Header rules.** Collecting all empty rule names increased a Direct build
  from 55.13 to 65.30 ms and median peak RSS from 40,528 to 48,136 KiB.
  The check now tracks missing required files only. In the final paired
  run both binaries used 40,404 KiB. Tests cover unrelated empty rules,
  matching declarations, optional includes and missing required files.
- **Recursive builds.** After three successful runs, adaptive graph import
  now preserves the ordinary submakes' timestamp checks. The fourth run
  changed zero files. Editing one child on the seventh run changed exactly
  that output. Forced import separately checks the parent's adoption policy.
- **Managed outputs.** A valid generated link needs one link read on a repeat
  build. Unexpected paths still go through the collision checks.
- **Graphical manager.** The result count comes from filtering. Selection
  changes reuse visible selection counts and avoid reading back every row
  from Tk. A widget test fails if selection enumerates the table again.
- **Install.** Supplying a new `DESTDIR` to a managed install recompiled the
  test program once on both revisions. Repeating the install compiled
  nothing. The extra compilation on the first install remains.

The [incremental comparison](../validation/incremental/README.md) repeated
27 scenarios at one job and at four jobs with GNU Make 4.4.1 as an external
reference, Direct, managed Ninja and standalone Ninja. All 216 engine runs
passed. The reports recorded zero unnecessary rebuilds, missed changes,
stale or missing outputs and extra work on a settled repeat.

The full Chimera build and test command passed. Both the default and optional
graph configurations matched all 860 snapshots with zero quarantined crashes.
All four Tk tests passed. Separate runs passed all 13 Portage and seven
workspace lab tests, including the optional checks skipped by the base image.

## Reproduction and scope

Both binaries used the repository's optimized Ninja build with Clang 23.1.8,
musl, libc++, ThinLTO and Ninja 1.13.2 in Chimera. The timing containers used
the same four CPUs, a four-CPU quota and private build directories. Setup and
artifact checks ran outside timers. Small timing movements in the sequential
benchmark were rechecked with alternating invocation order. The compiler
tests compared object hashes, depfiles and timestamps. The Tk runs used
Xvfb and a simulated package catalog, with four sessions per binary and
31 measured selections of each size per session.

Run the paired benchmarks from the candidate tree with a separately built
baseline. The first-use samples in the second command are single observations.

```sh
python tests/bench.py ./omktr --baseline /path/to/baseline/omktr --repeats 9
python tests/bench_builds.py ./omktr --baseline /path/to/baseline/omktr --repeats 7
python tests/build_reliability.py
python tests/graph_optimizations.py
```

These are local measurements on synthetic projects. They do not establish
a bound on other hardware, filesystems, production builds or live Portage.
