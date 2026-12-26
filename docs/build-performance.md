<!-- Copyright 2026 Openmktr contributors. SPDX-License-Identifier: MPL-2.0 -->
# Build performance on 15 December 2026

Converting 10,000 targets with 10,000 variable assignments took 100.2 ms,
down from 116.2 ms on the previous PR revision and 109.1 ms on main.
Unchanged regeneration and one-file edits through `omktr --ninja` also
improved. The executable and peak memory usage remain larger than on main.

## Matched builds

All three binaries used Clang 22.1.8, libc++, musl, Ninja and the checked-in
ThinLTO build in the same local x86-64 Chimera container. The [reference
package refresh](dependencies.md) moved validation to LLVM 23. Unmodified
main failed to compile there at an unqualified `back_inserter` in
`src/command.cc`. All timings below use LLVM 22.

| Revision | Commit | Binary SHA-256 prefix |
|---|---|---|
| Main | `7efbef4c` | `0c74967605d5` |
| Previous PR | `a3f7629f` | `c4e86c889d78` |
| Candidate | `f7dabaf9` | `db2a021b7ac6` |

These runs used default graph settings with [experimental reuse](idea01-orchestration/CURRENT.md)
off. The local harness rotated all six execution orders. Times are median
wall times in milliseconds after warmup. Changes compare unrounded candidate
and main medians. Negative percentages mean faster. The 95% intervals below
use 5,000 bootstrap resamples of whole blocks for the median paired change,
without multiple-comparison adjustment.

## Conversion and parallel execution

The harness repeated four [standard fixtures](../tests/bench.py) in 36
blocks after two warmups. It checked that all 10,000 dependencies were
present, that unchanged regeneration preserved the graph link, and that
both parallel executions produced all 16 outputs.

| Workload | Main | Previous PR | Candidate | Change | Paired interval (ms) |
|---|---:|---:|---:|---:|---:|
| Convert | 109.073 | 116.182 | 100.162 | -8.2% | -9.375 to -7.863 |
| Unchanged regeneration | 0.807 | 0.837 | 0.772 | -4.4% | -0.069 to -0.020 |
| Flat parallel | 217.959 | 219.669 | 218.360 | +0.2% | -2.080 to +1.888 |
| Nested parallel | 217.623 | 219.901 | 218.857 | +0.6% | -1.152 to +2.336 |

The candidate beat main in all 36 conversions. This graph contains 10,000
silent `:` recipes without prerequisites. The converter can reuse the
static execution decision for literal recipes while the relevant bindings
and environment remain unchanged. A silent default-shell no-op can also
skip rebuilding an unused environment after validating its literal exports.
Scoped lookups, observed reads and expressions with effects still take the
ordinary evaluation path.

With 32 additional inherited variables (15-byte values), conversion took
107.402 ms versus 109.466 ms on main and 178.003 ms on the previous PR in
a second 36-block run. This exercises the cost of repeated export checks.

## Short builds

The 32-output copy fixture ran at four jobs in 48 blocks after two warmups.
Each invocation used the same binary path. The harness checked output bytes
and which timestamps changed outside the timers. The dispatch fixture uses
2,000 phony targets with silent `:` recipes. The assignment case passed
2,500 variables plus two overrides.

| Workload | Main | Previous PR | Candidate | Change |
|---|---:|---:|---:|---:|
| Direct clean | 6.290 | 6.049 | 6.030 | -4.1% |
| Direct no-op | 1.170 | 1.189 | 1.173 | +0.2% |
| Direct source edit | 1.860 | 1.864 | 1.857 | -0.2% |
| Direct configuration change | 6.303 | 6.145 | 6.170 | -2.1% |
| Build clean | 35.374 | 32.096 | 31.800 | -10.1% |
| Build no-op | 2.771 | 2.741 | 2.462 | -11.2% |
| Build source edit | 4.852 | 4.835 | 4.592 | -5.4% |
| Build configuration change | 37.502 | 34.601 | 34.324 | -8.5% |
| Direct dispatch at one job | 6.988 | 6.708 | 5.277 | -24.5% |
| Direct dispatch at four jobs | 7.249 | 6.885 | 5.539 | -23.6% |
| Command-line assignments | 68.911 | 4.593 | 4.573 | -93.4% |

The build supervisor and unchanged regeneration path can now avoid creating
target symbols. The paired median difference for a build no-op was -0.308 ms
against main (interval -0.340 to -0.294 ms). The direct no-op difference was
+0.004 ms (interval -0.009 to +0.016 ms).

## Generated Ninja wrapper

Running `omktr --emit-ninja=.` followed by `sh ./ninja.sh` uses a different
launch path from `omktr --ninja`. The 32-output fixture ran in 24 rotated
blocks. Clean timings include configuration. File edits and waits for
timestamp changes were outside the timer.

| Workload | Main | Previous PR | Candidate | Change |
|---|---:|---:|---:|---:|
| Clean | 49.666 | 46.638 | 46.969 | -5.4% |
| No-op | 2.890 | 2.875 | 2.772 | -4.1% |
| Single-file edit | 12.481 | 13.191 | 10.242 | -17.9% |
| Graph edit | 48.139 | 43.454 | 42.222 | -12.3% |

Single-file edits varied substantially between runs. The paired interval
against main was -4.736 to -0.350 ms. Clean time increased 0.7% from the
previous PR (paired interval +0.081 to +0.689 ms) while remaining faster
than main.

## Explicit sources and memory

On a different graph, the harness converted 10,000 targets with explicit
source dependencies and asked Ninja to build the first, middle and last
targets. A settled run took 196.614 ms against 209.193 ms on main (-6.0%).
Changing the last recipe took 196.621 ms against 209.641 ms (-6.2%). Each
of six rotated blocks checked all three products and verified that only
the last output changed after the edit.

| Resource | Main | Previous PR | Candidate |
|---|---:|---:|---:|
| Executable (bytes) | 2,280,384 | 5,966,240 | 5,970,368 |
| Build no-op peak RSS (KiB) | 4,424 | 5,492 | 4,792 |
| Direct no-op peak RSS (KiB) | 4,616 | 6,644 | 6,392 |
| Settled explicit-source conversion peak RSS (KiB) | 44,824 | 52,416 | 52,528 |

Maximum process RSS comes from `wait4` and does not sum concurrent
processes. An earlier size-optimized build slowed direct dispatch by
11–12% compared with the same source at `-O2`. The release flags remain
unchanged.

These fixtures measure build overhead. They do not establish whole-project
speedups or zero regressions across the [full matrix](core-refactor.md).
The [benchmark instructions](../CONTRIBUTING.md#measure-performance) cover
the standard suite.
