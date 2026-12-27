# Contribute to Openmktr

Keep changes focused, preserve Makefile behavior, and verify them in the
project's GNU-free Chimera environment or an equivalent toolchain. Report
issues and submit pull requests in
[the project
repository](https://github.com/RihardsPaps/Openmktr).
Automated agents must also follow [AGENTS.md](AGENTS.md).

## Before changing code

Read the [README](README.md) for build modes and compatibility limits, and
follow the [licensing guide](docs/LICENSING.md). Original fork contributions
use Mozilla Public License 2.0. Preserve upstream copyright and license notices;
add or update a prominent fork change notice in modified upstream files.
Keep parser-sensitive fixture bytes and diagnostic line numbers intact.

The project-controlled build, tests, and runtime must remain GNU-free: use
Clang/LLVM, musl, libc++, Ninja, Python, and POSIX shell tools. Do not add a
dependency on GNU Make, GCC, glibc, Bash, or GNU utilities. Commands supplied
by users' Makefiles and external campaign infrastructure have separate boundaries.

Follow `.clang-format` (Chromium style) for C++. Test both direct execution and
Ninja conversion when changing shared semantics. Cover recursive builds,
exports, regeneration, or parallel execution when those paths are affected.
Run conversion examples in disposable directories, never the repository root.

## Run the portable checks

Pull requests have a five-minute job budget. The [PR check](tools/check_pr.sh)
uses the pinned Chimera toolchain with `-O0` and no ThinLTO. It checks changed
C++ formatting, runs native tests, exercises direct and Ninja execution and
compares the default snapshots. Each update cancels superseded checks for that PR.
To reproduce it in a disposable container, run the following from the repository root.

```sh
docker build --target source -t openmktr-pr .
files=$(git diff --name-only --diff-filter=ACMRT origin/main...HEAD -- 'src/*.cc' 'src/*.h' 'tests/*.cc')
docker run --rm --network none -e CLANG_FORMAT_FILES="$files" openmktr-pr sh tools/check_pr.sh
```

Build and run the full reference image with the following commands.

```sh
docker build -t openmktr-test .
docker run --rm openmktr-test
```

[Dockerfile](Dockerfile) builds Openmktr in the Chimera toolchain image and
runs the standard suites without installing GNU utilities or explicitly
requesting Chimera Utils. Core checks have also passed in Alpine's BusyBox
environment.
On pushes to `main` and manual runs, [the CI workflow](.github/workflows/cpp-ci.yml)
tests the optimized reference build and runs sanitizers in parallel. Both jobs
use the same audited Chimera toolchain. The reference job includes the graphical
manager and the external GNU Make comparison. Main pushes also run the
compatibility and release workflows. Each workflow supports manual dispatch
on a selected branch. Only release tags can publish packages.

To run the standard checks directly in Chimera or an equivalent environment
with the listed build requirements:

```sh
ninja -f build.ninja -j4 omktr tests
out/ready_queue_test && out/timeutil_test && out/find_test && out/ninja_test && out/strutil_test && out/load_limit_test && out/capsule_sequence_test && out/capsule_graph_test
python tests/version_generator.py
python tests/correctness.py
python tests/build_tools.py
python tests/build_reliability.py
python tests/incremental_builds.py
python tests/gnu_workflows.py
python tests/semantics_compat.py
python tests/timeline.py
python tests/workspace_lab.py
python tests/migration.py
python tests/generated_recipe_reads.py
python tests/recipe_exports.py
python tests/shell_export_regeneration.py
python tests/evaluation_dictionary.py
python tests/vpath_resolution.py
python tests/vpath_kind_regen.py
python tests/vpath_stamp_migration.py
python tests/emission_shards.py
python tests/profile_build.py
python tests/incremental_emission.py
python tests/recipe_preparation.py
python tests/selection_queries.py
python tests/resolved_subgraphs.py
python tests/graph_capsules.py
python tests/graph_optimizations.py
OMKTR_TEST_GRAPH_FEATURES=recursive,monitor,depfiles,statement_replay,pinned_recipes python tests/correctness.py
python tests/make_compat_regressions.py
python tests/portage.py
python tests/manager.py
python tests/manager_terminal.py
python tests/load_limits.py
python tests/portage_validation.py
python tests/cross_version_cache.py
python tests/ninja_benchmark.py
python tests/workspace.py
python tests/ninja_jobserver.py
python tests/release_packaging.py
python tests/regression.py
OMKTR_TEST_GRAPH_FEATURES=recursive,monitor,depfiles,statement_replay,pinned_recipes python tests/regression.py
sh testcase/dump/run.sh
```

| Check | Coverage |
| --- | --- |
| C++ unit binaries | Find emulation, Ninja helpers, string utilities, and load admission. |
| `version_generator.py` | Build revision generation, including archives without Git. |
| `correctness.py` | Incremental builds, failures, exports, regeneration, and job limits. |
| `gnu_workflows.py` | GNU Make workflow review cases across execution modes and packaged builds. |
| `incremental_builds.py` | Compiler inputs, mode switches, retained workspaces, recursive builds and parallel ordering. |
| `make_compat_regressions.py` | Dependency, rule, variable, restart, and OpenWrt image-refresh regressions. |
| `portage.py` and `load_limits.py` | Portable adapter behavior, load scheduling, recursive overrides, cancellation, and FIFO token return. |
| `portage_validation.py` | Evidence isolation, failure status, and timeout accounting without requiring Portage. |
| `cross_version_cache.py` | Cross-version cache evidence comparisons, seed isolation, and benchmark accounting without requiring ccache. |
| `ninja_benchmark.py` | Paired performance samples, failed-command evidence, and source-integrity accounting without release builds. |
| `workspace.py` | Stable source paths, selective recompilation, recipe changes, configuration isolation, compression and corruption recovery. |
| `regression.py` | Checked-in direct/Ninja snapshots and converted POSIX shell fixtures. |
| `testcase/dump/run.sh` | Include-dump smoke test. |

These suites use self-contained expectations; they do not require a GNU Make
reference executable. Some fixtures intentionally return a nonzero status.
The snapshot harness separately tracks existing crashes in
[known_crashes.json](tests/known_crashes.json).

The GNU-free `python tests/incremental_campaign.py` checks the differential
campaign's failure detection. CI and release qualification also run a separate
[external incremental comparison](validation/incremental/README.md) with GNU Make
as the oracle. Its comparison image is separate from the portable image. Missed
rebuilds and stale artifacts block release; unnecessary work is a performance
defect. The existing correctness and snapshot suites remain required.

If Docker, Chimera, or a required tool is unavailable, report the checks you
actually ran and the limitation. Inspect CI through the GitHub integration when
available.
Documentation-only changes need a diff and accuracy review; they do not need
a full runtime test run.

## Add a regression fixture

Add a case in [testcase/](testcase/) or extend a focused Python suite so it
fails before the fix and checks the corrected behavior. In Chimera, select
matching snapshot scenarios with:

```sh
python tests/regression.py --case automake_stdin_recursive
```

To update snapshots after an intentional behavior change:

```sh
python tests/regression.py --record
git diff -- tests/golden.json tests/known_crashes.json
```

Review every changed expectation. Do not record a bug as expected behavior or
add a new crash to the quarantine list to pass tests. Remove recovered cases
from that list; the recorder rejects new crashes and retained recovered cases.

Check changed C++ files inside Chimera, supplying the actual changed paths:

```sh
CLANG_FORMAT_FILES='src/parser.cc src/expr.cc' sh clang-format-check
```

## Check memory safety

For memory safety or undefined behavior changes, run the same sanitizer checks
as CI from the repository root inside Chimera:

```sh
python tools/gen_sanitizer_build.py
ninja -f build.sanitizer.ninja -j4 omktr-sanitized tests
export UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1
ASAN_OPTIONS=detect_leaks=1 out/sanitized/session_test
ASAN_OPTIONS=detect_leaks=0 out/sanitized/ready_queue_test
ASAN_OPTIONS=detect_leaks=0 out/sanitized/timeutil_test
ASAN_OPTIONS=detect_leaks=0 out/sanitized/find_test
ASAN_OPTIONS=detect_leaks=0 out/sanitized/ninja_test
ASAN_OPTIONS=detect_leaks=0 out/sanitized/strutil_test
ASAN_OPTIONS=detect_leaks=0 out/sanitized/capsule_sequence_test
ASAN_OPTIONS=detect_leaks=0 out/sanitized/capsule_graph_test
ASAN_OPTIONS=detect_leaks=0 out/sanitized/load_limit_test
ASAN_OPTIONS=detect_leaks=0 OMKTR_BINARY="$(pwd)/omktr-sanitized" python tests/portage.py
ASAN_OPTIONS=detect_leaks=0 OMKTR_BINARY="$(pwd)/omktr-sanitized" python tests/load_limits.py
ASAN_OPTIONS=detect_leaks=0 OMKTR_BINARY="$(pwd)/omktr-sanitized" python tests/architecture.py
ASAN_OPTIONS=detect_leaks=0 OMKTR_BINARY="$(pwd)/omktr-sanitized" python tests/correctness.py
ASAN_OPTIONS=detect_leaks=0 OMKTR_BINARY="$(pwd)/omktr-sanitized" python tests/build_tools.py
ASAN_OPTIONS=detect_leaks=0 OMKTR_BINARY="$(pwd)/omktr-sanitized" python tests/build_reliability.py
ASAN_OPTIONS=detect_leaks=0 OMKTR_BINARY="$(pwd)/omktr-sanitized" python tests/semantics_compat.py
ASAN_OPTIONS=detect_leaks=0 OMKTR_BINARY="$(pwd)/omktr-sanitized" python tests/timeline.py
ASAN_OPTIONS=detect_leaks=0 OMKTR_BINARY="$(pwd)/omktr-sanitized" python tests/generated_recipe_reads.py
ASAN_OPTIONS=detect_leaks=0 OMKTR_BINARY="$(pwd)/omktr-sanitized" python tests/recipe_exports.py
ASAN_OPTIONS=detect_leaks=0 OMKTR_BINARY="$(pwd)/omktr-sanitized" python tests/shell_export_regeneration.py
ASAN_OPTIONS=detect_leaks=0 OMKTR_BINARY="$(pwd)/omktr-sanitized" python tests/evaluation_dictionary.py
ASAN_OPTIONS=detect_leaks=0 OMKTR_BINARY="$(pwd)/omktr-sanitized" python tests/vpath_resolution.py
ASAN_OPTIONS=detect_leaks=0 OMKTR_BINARY="$(pwd)/omktr-sanitized" python tests/incremental_emission.py
ASAN_OPTIONS=detect_leaks=0 OMKTR_BINARY="$(pwd)/omktr-sanitized" python tests/recipe_preparation.py
ASAN_OPTIONS=detect_leaks=0 OMKTR_BINARY="$(pwd)/omktr-sanitized" python tests/selection_queries.py
ASAN_OPTIONS=detect_leaks=0 OMKTR_BINARY="$(pwd)/omktr-sanitized" python tests/resolved_subgraphs.py
ASAN_OPTIONS=detect_leaks=0 OMKTR_BINARY="$(pwd)/omktr-sanitized" python tests/graph_optimizations.py
ASAN_OPTIONS=detect_leaks=0 OMKTR_TEST_GRAPH_FEATURES=recursive,monitor,depfiles,statement_replay,pinned_recipes OMKTR_BINARY="$(pwd)/omktr-sanitized" python tests/correctness.py
ASAN_OPTIONS=detect_leaks=0 OMKTR_BINARY="$(pwd)/omktr-sanitized" python tests/workspace.py
ASAN_OPTIONS=detect_leaks=0 OMKTR_BINARY="$(pwd)/omktr-sanitized" python tests/ninja_jobserver.py
ASAN_OPTIONS=detect_leaks=0 OMKTR_BINARY="$(pwd)/omktr-sanitized" python tests/make_compat_regressions.py
```

The generator creates an isolated ASan/UBSan graph and output directory.
The normal build remains available for comparison.
UBSan must halt on a report; a zero exit status alone does not prove a clean
sanitizer run. The campaign sanitizer gate also rejects sanitizer diagnostics
in command logs and retains per-group private sanitizer reports, including
reports from children whose output a test captures. Inspect and preserve those
reports when a gate fails; do not overwrite historical receipts.
Runtime collection uses an unpredictable sticky write/search-only directory
so children that drop UID can still report. After the command group ends,
the gate seals that directory and archives regular reports with private
permissions; special entries are rejected without following or opening them.

The [build verification index](docs/build-verification.md) maps the Make
compatibility, tooling, release and workspace cases to focused checks.

## Measure performance

See [core runtime refactor](docs/core-refactor.md) for the ready scheduler,
invocation ownership, atomic publication, structured timing, and PC qualification.

Build baseline and candidate binaries with the same toolchain. On Linux, run:

```sh
python tests/bench.py ./omktr
python tests/bench.py ./omktr --baseline /path/to/baseline/omktr
python tests/bench_builds.py ./omktr --baseline /path/to/baseline/omktr --repeats 7
```

Replace `/path/to/baseline/omktr` with the baseline executable. The benchmark
measures conversion, no-op regeneration, flat and nested parallel execution,
incremental no-op builds, peak memory, and binary size. The `recipe_noop`
cases schedule 2,000 phony `:` recipes. The `recipe_launch` cases launch
256 `touch` commands and check every output outside the timer. Older reports
used `recipe_launch` for the colon workload.

The separate `bench_builds.py` alternates both binaries in fresh trees. It checks
60,000 empty header rules, 10,000 current files, a single missing output, an
edit, Clang with 32 objects and `-MP`, and a sequence of ten recursive builds.
The first invocation on prebuilt files is a single sample per mode. The
managed benchmark also times a fresh tree with `--adopt-current`. It checks every file's timestamp again after warm repeats and
checks all unaffected files after edits. The JSON includes wall
times, build profiles, graph sizes and Ninja's dry-run statistics. Output
checks, file edits and profiling run outside the timed sections. Repeat
measurements on an idle host before drawing conclusions about small differences.

The original `bench.py` also reports paired phase samples and complete wall times under `end_to_end`
for a synthetic 32-output copy workload: configuration plus generation and
execution for a clean build; regeneration checking plus execution for no-op,
single-source-change, and included-configuration-change builds. Incremental
setup and controlled edits are outside the timer. Output contents and unchanged
mtimes are checked after timing. Each workload discards two warmups and retains
all measured samples; the total median is computed from per-run totals, not by
adding phase medians. These small synthetic workloads measure build overhead,
not compiler throughput or full third-party project performance.

The [compatibility workflow](.github/workflows/compatibility.yml)
publishes these reports and tests Alpine/musl, Gentoo/glibc, Ninja >= 1.13.2 FIFO
jobserver interaction, and serial/parallel external GNU Make comparisons.
See the [lane guide](validation/compatibility/README.md) for scope and local commands.

For the child-graph reuse experiment, run
`python tests/recursive_bench.py ./omktr`. It compares direct recursion with
native cached children, including the available CPU affinity by default.
Use `--cache-kind ninja` to measure explicit `build` children instead.
The [investigation guide](docs/recursive-cache.md) documents the cache
safety boundaries, measurement limits and recorded results.

For the closed compiler-cache investigation across fresh Portage version directories,
see [cross-version reuse](docs/cross-version-reuse.md). That external campaign
is separate from the recursive no-op cache and the portable PR gate.

Recorded comparisons and their limits are summarized in [performance results](docs/ninja-performance.md).

### Prepare isolated LLVM profile builds

`tools/gen_profile_build.py` prepares separate `baseline`, `instrumented`, and
`use` graphs beneath `out/profile/`. It preserves the normal optimization flags
and isolates objects, version sources, binaries, test targets and Ninja logs.
It prints the generated Ninja command; generation does not build or train a
binary. LLVM Clang, LLD and llvm-profdata must have matching releases.

```sh
python tools/gen_profile_build.py baseline
python tools/gen_profile_build.py instrumented --profile-dir /absolute/campaign/raw
python tools/gen_profile_build.py use --profile-data /absolute/campaign/merged.profdata
```

Replace the absolute paths with campaign-owned local paths. Instrumented builds
embed a per-process raw-profile filename; `LLVM_PROFILE_FILE` can override it.
Profile-use copies the indexed profile into its isolated directory. Existing
configurations must match exactly; choose a fresh `--output-root` to change one.
Unsupported build-template changes fail instead of producing a partial graph.

The generated `build.json` records generation inputs. Qualification must separately
freeze and verify the actual build sources, toolchain, profile and resulting
binary, then run correctness and held-out performance checks. The helper and its
one-file profiling-runtime probe establish no Openmktr PGO speedup.

## Find the implementation

Both modes share parsing, evaluation, and dependency resolution.

| Stage | Main source files |
| --- | --- |
| Own invocation state and language allocations | [session.cc](src/session.cc), [session.h](src/session.h) |
| Parse statements and expressions | [parser.cc](src/parser.cc), [expr.cc](src/expr.cc) |
| Cache parsed includes | [file_cache.cc](src/file_cache.cc) |
| Evaluate variables, directives, functions, and rules | [eval.cc](src/eval.cc), [stmt.cc](src/stmt.cc), [func.cc](src/func.cc) |
| Resolve rules, record observations and reuse pure queries | [dep.cc](src/dep.cc), [observation.cc](src/observation.cc), [resolution_cache.cc](src/resolution_cache.cc) |
| Compare typed timestamps and edge freshness | [freshness.cc](src/freshness.cc) |
| Expand recipes and schedule direct builds | [command.cc](src/command.cc), [exec.cc](src/exec.cc), [ready_queue.cc](src/ready_queue.cc) |
| Admit, supervise and reap child processes | [jobserver.cc](src/jobserver.cc), [process.cc](src/process.cc) |
| Generate Ninja files and check regeneration | [ninja.cc](src/ninja.cc), [regen.cc](src/regen.cc) |
| Publish complete generations and retain active readers | [generation.cc](src/generation.cc) |

## Use external compatibility evidence

Read [the campaign guide](validation/README.md) and
[its results matrix](validation/PROGRESS.md) before running `validation/`
scripts or claiming compatibility. The tools include helpers for a recorded WSL builder
and pinned third-party releases. They do not replace CI. Never patch release
source trees to make campaign checks pass.

Portage manager backend checks run with `python tests/manager.py` without Portage,
curses, or Tkinter. The reference Docker gate includes them. Optional frontend
smoke checks require curses or Tkinter and a display; real package discovery
requires the Gentoo system Python and Portage.

Run `python tests/manager_frontend.py` with Tkinter and a display (or through
Xvfb) for actual widget interaction checks. The portable suite separately tests
frontend controllers without requiring graphical dependencies.

`python tests/manager_terminal.py` exercises an actual curses session through
a private pseudoterminal. It writes only a temporary configuration and tests
authentication separately. This check runs in the reference Docker gate.

Manager browsing performance can be sampled with `python tests/manager_benchmark.py`
using disposable synthetic catalogs of 1,000, 10,000 and 30,000 packages. These
measure manager overhead rather than real Portage repository startup. GUI checks
run in the separate Chimera `Dockerfile.frontend` image after building
`openmktr-test`; this compiles Python's optional Tk extension and uses Xvfb.

To run the graphical gate locally:

```sh
docker build -f Dockerfile.frontend -t openmktr-frontend .
docker run --rm openmktr-frontend
```

Build `openmktr-test` first. The frontend image supplies its own display.
