<!-- SPDX-License-Identifier: MPL-2.0 -->
# Archive members and recursive shell calls

The [earlier run](gnu-parity-verification.md) passed all 664 checks that
the GNU Make 4.4.1 driver selected for Direct. GNU Make ran 682 checks in
the same 60 scripts. The difference came from feature detection.

| Category | Before | Direct after review | GNU Make 4.4.1 |
| --- | ---: | ---: | ---: |
| Archive members | Skipped | 16/16 | 16/16 |
| Shell functions | 19/19 | 21/21 | 21/21 |
| Remaining 58 categories | 645/645 | 645/645 | 645/645 |
| Total | 664/664 | 682/682 | 682/682 |

Before implementing the fixes, enabling the feature probes alone passed
one archive check and 20 shell checks. The FIFO case already worked.
The pipe case needed a corrected recursion level and diagnostic. Enabling
archive handling also changed the driver's expected value for a literal
`$(PRE)` prerequisite in a secondary expansion test.

## What changed

- Direct resolves member lists, archive globs, VPATH providers, long names,
  explicit recipes and implicit member patterns. The ar reader checks each
  header and offset against the open file. It can read System V and BSD
  long names and distinguishes a missing member from a zero timestamp.
- A custom empty member recipe can defer a write to the enclosing archive.
  Rebuilding one intermediate then supplies just that object to `$?`.
  Whole-archive and member writers share a lock during parallel execution.
- A submake in `$(shell ...)` receives the child `MAKELEVEL`. It can join
  the FIFO. With a pipe it warns at the correct level and uses a single job
  because the shell does not inherit the descriptors.
- The feature report depends on the selected engine. See the
  [Make semantics guide](make-semantics.md) for Ninja's aggregate archive
  rule and the member timestamp limits of deterministic archivers.

## Independent review

Three reviews covered archive handling, evaluation and dependency selection,
and execution and inspection. Reproductions were added to the
[workflow suite](../tests/gnu_workflows.py). They include a writer race,
an escaped space next to an archive list, a missing VPATH member provider,
a forced recipe after a pending query, and a stale leaf source behind
`.WAIT`. Other cases cover immediate assignment side effects, literal
percent signs, interleaved appends, unexport modifiers, directory stems in
secondary expansion, target-local search paths, and child compilation
databases. A missing argument to `KATI_visibility_prefix` now produces a
diagnostic instead of crashing. The full build also exposed unstable
variable enumeration between ordinary and cached graphs. Variable name
lists now have a reproducible order.

A follow-up review found that a guarded Automake refresh with an extra
goal could hide real compilation work from strict inspection. The new
tests distinguish a sole `am--refresh` from a similarly named goal, an
extra goal and a second child invocation. They also cover Automake's
`src/config.h` repair through `src/stamp-h1` in GNU Make's own build.

## Reproduction and scope

The external comparison used separate copies of an unmodified, configured
GNU Make 4.4.1 release. Perl's `run_make_tests.pl -make` ran with the
same script selection and C locale. The reference binary was
bootstrapped with Clang in the Chimera test environment. No third-party
test script, expected result or release source was modified. The project
tests require no GNU Make or Perl installation. The comparison covers the
selected scripts in Direct mode. It does not certify other GNU Make suites,
nonportable archive formats or full GNU Make equivalence.

## Performance investigation

The first archive implementation scheduled 64 writes for an archive with
64 member prerequisites. With deterministic timestamps, an unchanged
repeat also scheduled 64 writes. A recipe-less archive listing only its
own ordinary members now batches the update. The check verifies both the
member list and the payload of an edited member.

Moving the implicit archive rule out of the bootstrap Makefile also
restored reuse of validated Direct graphs. A larger build exposed extra
work when searching for implicit link sources and checking whether
text-producing recipes on `.o` targets invoke a compiler.

- Direct probes missing link candidates without permanently interning
  every name. Graph recording preserves the ordered object and source
  lookups used when validating a cached graph. Four worker tests
  caught a missing lookup during sanitizer validation.
- A single, literal command such as `cp` or `printf` can skip compiler
  inspection when its expansion is known to stay on one line. A regression
  test puts a Clang invocation on a second line inside a variable and
  checks that editing its header still recompiles the object.
- An experiment admitting more explicit object recipes into the Direct
  graph cache cut no-op time but increased the cost of edits and recovery
  after deleting an output. That change was discarded.

Two more checks isolated work that whole-build measurements obscured.
One timed a Makefile with 2,000 phony targets. The other measured Ninja
generation separately from execution. The following changes came from
that investigation.

- Makefile remake detection now builds a phony name index only if it needs
  to check a Makefile. Expanding `VPATH` can no longer add rules after
  classification. An `eval` that declared a phony included Makefile could
  previously cause repeated restarts.
- Adding `app.f` after the first build of an existing `app` could leave
  the Ninja graph stale. Recheck the directories searched for implicit
  link inputs when validating a graph. A bounded directory scan checks all
  seven source extensions at once. Declared producers take precedence, and
  individual checks handle directory entries such as dangling symlinks.
  If a directory cannot be scanned, use individual file checks.
- Reusing a cached negative rule selection after a Makefile edit could
  lose the file checks needed at the next regeneration. The
  [selection test](../tests/selection_queries.py) forces two unrelated
  edits before creating the new source. A further review reproduced this
  problem in the [resolved subgraph cache](../tests/resolved_subgraphs.py).
  Both caches now preserve missing source checks on replay. Direct also
  records individual misses when the directory scan supplies the answer.
  Tests cover subdirectories, dotfiles and a dangling symlink whose
  destination later appears.
- One missing output directory could disable batching for every later
  source directory. Only that directory now needs individual probes.
  A [test with two directories](../tests/vpath_kind_regen.py) checks both
  the saved lookups and the result after a source appears.
- A literal `include config.mk` caused managed Ninja to start a second
  process and repeat directory validation. The supervisor now checks
  literal paths and keeps the validated generation leased through Ninja
  execution. Wildcard expansion, imports and shell operations remain in
  the isolated generator. A new test creates, edits and removes an
  optional include and counts the shell calls.
- A wide build with 10,000 outputs and two source files spent 3.24 ms
  rechecking the directory in a profiled run, up from 0.42 ms before
  the archive changes. Check up to four ordinary sets of source names
  individually before scanning a working directory. The new test adds an
  unrelated source and verifies that the saved graph stays in use. Adding
  a matching source still triggers a rebuild.
- For eligible exported recipes the existing helper now checks input
  timestamps. It previously started a second copy of the executable for
  this check. The [test](../tests/gnu_workflows.py) adopts a current file,
  edits a prerequisite whose name contains a space, deletes the output
  and then changes the recipe. It runs both Ninja and the saved launcher.
- The workspace recipe collector had a fixed list of metadata files.
  It refused an ordinary generation with the lookup record
  `.kati_stamp.vpath`. The collector now accepts this file under the
  existing regular-file check. The workspace suite verifies that replacing
  it with a symbolic link still prevents collection.

## Verification on Linux x86-64

The tested runtime revision was `f3f0e83`. The comparator built all Openmktr
revisions with the same Clang configuration and source revision stamp.
The 682 checks in the table matched GNU Make 4.4.1 by category on three
consecutive Direct runs. Ten supplementary cases also matched across
GNU Make, Direct, managed Ninja and exported Ninja.

The [release comparison](gnu-parity-verification.md#release-builds-and-end-user-checks)
used the same 13 releases. Each engine ran in a fresh tree. The checks
covered builds, incremental changes, installation, application behavior
and cleanup.

- All 39 runs passed. Repeat builds and both installation passes left
  tracked objects and libraries untouched. Installation paths matched
  GNU Make. The selected package test commands succeeded in 27 runs.
  Upstream skips still apply, including all 28 gzip package tests.
  An installed gzip compression and decompression round trip passed.
- Direct and managed Ninja each accounted for 1,034 object files. GNU
  tar 1.35 reported 204/204 compiler actions under strict coverage with
  zero stale records and zero unresolved calls in both modes. Run the
  build first. The recursive inspector needs libraries built by sibling
  directories to resolve some child graphs.
- The incremental gate covered 39 cases with repeated schedules and 27
  change scenarios at both one and four jobs. It reported zero failures
  and no repeated excess work.
- The Chimera reference checks included the native tests, 93 GNU
  workflow regressions and both 860-scenario runs. The ASan and UBSan
  suites passed. Optional strace, ccache and Gentoo-specific checks were
  outside this build.

An additional non-root run found that a negative test tried to write
directly to a read-only pack. The test now restores the original mode
before checking the response to corrupt bytes. It passed as an ordinary
user with the optimized and sanitized executables.

## Benchmark results

The archive test used 64 pre-existing objects, four jobs and two changed
inputs for the update. It counted invocations, verified the member list
after each step and extracted the updated payload.

| Archiver flags | Version | Clean | Unchanged | Update |
| --- | --- | ---: | ---: | ---: |
| `rc` | Initial implementation | 64 | 64 | 64 |
| `rc` | Final | 1 | 0 | 1 |
| `rcU` | Initial implementation | 64 | 0 | 2 |
| `rcU` | Final | 1 | 0 | 1 |

The final counts matched the earlier aggregate rule in `300eedd`. That
revision includes the earlier workflow corrections. A second comparison
used `6713f1e`, the main branch before those corrections.

The [paired benchmark](../validation/benchmark_ninja.py) used a 512-output
project at four jobs, two warmups and 13 measured pairs per scenario.
Each pair used fresh trees. Runs alternated which executable ran first
on the same four logical CPUs of a shared host. The other build and test
jobs in this campaign had finished. Each total includes graph validation
or generation. The exported mode times generation and the launcher together.

The table shows paired median elapsed time changes relative to the original
main branch, `6713f1e`. Negative percentages mean faster builds.

| Mode | Clean | Unchanged | Source edit | Missing output | Graph edit |
| --- | ---: | ---: | ---: | ---: | ---: |
| Direct | −5.2% | −35.0% | −41.2% | −39.9% | −5.5% |
| Managed Ninja | −2.0% | −8.6% | −8.7% | −7.8% | −0.8% |
| Exported Ninja | −3.4% | −5.4% | −6.0% | −6.0% | −3.5% |

The optional `--require-no-regression` gate requires each median ratio
to be at most 1.00 and the upper 95% bootstrap bound to be at most 1.05.
The gate tests elapsed time and peak process RSS separately. Some
intervals include parity, so the table does not establish a speedup in
every scenario.

| Baseline | Elapsed time qualified | Peak RSS qualified | Gate exit |
| --- | ---: | ---: | ---: |
| Original main branch, `6713f1e` | 15/15 | 15/15 | 0 |
| Before archive support, `300eedd` | 14/15 | 15/15 | 3 |

Against `300eedd`, the one inconclusive result was recovering a missing
output with exported Ninja. The paired median was 2.8% faster, with a
95% interval from 7.1% faster to 6.4% slower. Neither 13-pair run
identified a statistically supported regression. All thresholds stayed
unchanged.

An independent follow-up used the same benchmark with just the exported
entry point and 39 measured pairs. All five timing and five memory checks
passed against `300eedd`. The missing-output median was 0.5% faster,
with a 95% interval from 3.0% faster to 1.9% slower. The 39-pair
comparison against `6713f1e` also passed all ten checks. Neither
follow-up changes the reported exit status of the original runs.

A separate native parent measured peak RSS with `wait4` to reduce the
effect of the Python launcher's own memory usage. It checked all 512
output payloads after each operation. Across 13 cycles, Direct median
peak RSS fell by 0.8–10.6% relative to `6713f1e` and by 5.8–13.4%
relative to `300eedd`, depending on the operation.

### Cost of source revalidation

A separate 30-pair check timed conversion and unchanged regeneration
without executing Ninja. The 10,000-target Makefile with one recipe-less
goal took 1.43 ms to revalidate, compared with 1.37 ms on `300eedd` and
1.33 ms on `6713f1e`. The paired median increase against `300eedd` was
3.7%, with a 95% interval of 0.9–7.3%. The interval against `6713f1e`
included parity. These checks now detect new implicit link inputs that
could previously leave the graph stale.

For the 512-output fixture, the initial generation time without cache
reuse fell from 31.31 to 28.00 ms relative to `6713f1e`. Revalidating
the existing graph alone rose from 1.47 to 1.73 ms. An unchanged
managed build including Ninja went from 10.20 to 9.58 ms in this test.
The results depend on directory contents, filesystem and machine load.

### Additional checks

The [build benchmark](../tests/bench_builds.py) verified the outputs of
both engines at width 10,000. It checked first builds, unchanged builds,
edits, missing outputs, Clang depfiles and recursive builds against
`300eedd`. Across seven pairs, median managed time for unchanged outputs
went from 57.66 to 57.60 ms. A separate profiled invocation showed the
regeneration check taking 0.50 ms, down from 3.24 ms during development.
The full managed recursive sequence went from 719.93 to 706.06 ms.
Initial setup timings have one sample each.

The five-repeat [microbenchmarks](../tests/bench.py) timed the two
executables in separate groups. A 32-output clean build appeared 15.6%
slower in that run. In 40 additional pairs with alternating order and
fresh trees, the median difference was 0.6% slower, with a 95% interval
from 1.9% faster to 6.7% slower. The intervals also included parity for
the unchanged build and the 2,000-target exported phony graph.

The seven-pair Direct run also showed a 5.7% increase for an unchanged
wide build. I repeated this case and the 60,000-header depfile check
using four independent sets of trees. Each set rotated the three
executables through all six orders twice after warmup. The 48 paired
measurements against `300eedd` showed a 1.1% increase for the unchanged
wide build and a 0.6% decrease for depfiles. Against `6713f1e`, the
increases were 0.3% and 0.1%. All four intervals included parity.
