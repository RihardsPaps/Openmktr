<!-- Copyright 2026 Openmktr contributors. SPDX-License-Identifier: MPL-2.0 -->
# Build performance on 15 December 2026

The 32-output copy workload ran faster on a clean build and after changing
an included configuration file. An unchanged build through `omktr build`
also recovered the earlier startup loss. Direct no-op execution still costs
a little more than on main, and the executable and peak memory use grew.

## Matched builds

All three revisions used Clang 22.1.8, libc++, musl, Ninja and the checked-in
ThinLTO build in the same local x86-64 Chimera container. The controls were
main at `7efbef4c` and the integrated code before the final launch changes.
The latter reproduced the local integration binary with SHA-256 starting
`c74a444a2824`. The candidate was `05d99a65` (`da3efa6de0b3`). These builds
used the default graph settings. The [reuse experiments](idea01-orchestration/CURRENT.md)
remain off.

The table gives median wall time in milliseconds. The last column compares
unrounded candidate and main medians. A negative change means faster.
The local harness rotated all six execution orders over 48 blocks after
two warmups, using the same executable path for each revision. It checked
result bytes and which output timestamps changed outside the timers.
The copy fixture ran at four jobs. The launch fixture uses 2,000 phony
targets with silent `:` recipes, so it measures dispatch without launching
2,000 shells. The assignment case passed 2,500 variables plus two overrides.

| Workload | Main | Before final changes | Candidate | Change |
|---|---:|---:|---:|---:|
| Direct clean | 6.148 | 6.039 | 6.062 | -1.4% |
| Direct no-op | 1.180 | 1.193 | 1.197 | +1.4% |
| Direct source edit | 1.874 | 1.868 | 1.863 | -0.6% |
| Direct configuration change | 6.309 | 6.187 | 6.281 | -0.4% |
| Build clean | 35.553 | 32.486 | 32.282 | -9.2% |
| Build no-op | 2.763 | 2.872 | 2.736 | -1.0% |
| Build source edit | 4.810 | 5.007 | 4.849 | +0.8% |
| Build configuration change | 37.625 | 34.810 | 34.285 | -8.9% |
| Direct dispatch at one job | 7.103 | 7.205 | 6.801 | -4.3% |
| Direct dispatch at four jobs | 7.341 | 7.360 | 7.002 | -4.6% |
| Command-line assignments | 65.532 | 4.588 | 4.607 | -93.0% |

The paired median difference for a build after editing one source was
+0.039 ms against main, with a 95% bootstrap interval of -0.026 to +0.099 ms.
The direct no-op difference was +0.026 ms, with an interval of +0.009 to
+0.045 ms. Against the previous implementation, build no-op and source edit
improved by 0.132 and 0.129 ms respectively on paired medians. Intervals use
5,000 resamples of whole blocks without multiple-comparison adjustment.

## Memory and trade-offs

The executable grew from 2,280,384 to 5,965,008 bytes. Maximum process
RSS from `wait4` rose from 4,420 to 5,488 KiB for a build no-op and from
4,636 to 6,640 KiB for a direct no-op. These peaks do not sum concurrent
processes.

An exploratory size-optimized build reduced the executable to about 5.1 MB
but slowed the direct dispatch fixtures by 11–12% relative to the same
source at `-O2` in an 18-block comparison before the final no-op change.
The release flags remain unchanged.

## Generated Ninja wrapper

Running `omktr --ninja --regen` followed by `sh ./ninja.sh` uses a different
launch path from `omktr build`. In 12 balanced blocks using the 32-output
[benchmark fixture](../tests/bench.py), the no-op median was 2.905 ms versus
2.853 ms on main (+1.8%). Clean builds including configuration took 48.375
versus 51.149 ms. A single-source change took 11.050 versus 11.493 ms and
a graph change took 43.860 versus 47.555 ms. The paired intervals for both
edit cases included zero. Treat these small samples as local measurements.

## Graph shape and toolchain limits

In a separate five-repeat run of `tests/bench.py`, converting 10,000 targets
with 10,000 variable assignments took 120.453 ms versus 110.883 ms on main
(+8.6%). Its unchanged regeneration check took 0.880 versus 0.832 ms (+5.7%).
Flat and nested parallel execution medians rose by 1.9% and 0.2%. The suite
ran one binary at a time, so these short comparisons are more sensitive to
machine load than the rotated blocks above.

Repeating those four fixtures in 32 alternating pairs with two warmups
confirmed the conversion cost. The table compares candidate and main
medians. Intervals describe the median within-pair difference in milliseconds.

| Workload | Main (ms) | Candidate (ms) | Change | Paired 95% interval (ms) |
|---|---:|---:|---:|---:|
| Convert | 108.112 | 116.039 | +7.3% | +6.662 to +8.852 |
| Unchanged regeneration | 0.814 | 0.838 | +2.9% | +0.003 to +0.050 |
| Flat parallel | 216.488 | 216.150 | -0.2% | -1.796 to -0.163 |
| Nested parallel | 217.741 | 217.534 | -0.1% | -0.972 to +2.161 |

All 32 conversions were slower. A separate instrumented run placed the
largest increase in Ninja recipe evaluation. This case has 10,000 silent
`:` recipes with no prerequisites. The candidate inspects inherited exports
even on those edges because an exported Make expression can have effects.
The timings do not isolate the cost of that check alone. The repeat verified
all 10,000 dependencies, unchanged graph links on regeneration, and all 16
outputs in each parallel run.

On a different graph with 10,000 explicit source dependencies, converting
the whole graph and asking Ninja for the first, middle and last targets
took 200.277 versus 207.705 ms after settling, and 202.507 versus 210.401 ms
after changing the last recipe (six rotated blocks). Each run checked all
three products and verified that only the last output changed after the edit.

Measurements use LLVM 22 throughout. The later [reference package
refresh](dependencies.md) moved validation to LLVM 23. Unmodified main
failed to compile there at an unqualified `back_inserter` in `src/command.cc`.
No timings mix binaries from those two toolchains.

These fixtures measure build overhead. They do not establish whole-project
speedups or zero regressions across the [full matrix](core-refactor.md).
The [benchmark instructions](../CONTRIBUTING.md#measure-performance) cover
the standard suite.
