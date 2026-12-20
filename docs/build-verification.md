<!-- SPDX-License-Identifier: MPL-2.0 -->
# Build and migration verification

Use this index to find the behavior and primary check for each item in the
67-item review. A passing fixture establishes that particular case. It cannot
establish compatibility for every Makefile or compiler. See the [switching
guide](switching.md) for a trial with a real content change, and the
[external results](tested-features.md) for the tested modes and versions.

## Make semantics and scheduler decisions

The [Makefile guide](make-semantics.md) and [build tools](build-tools.md)
describe the supported forms. The main suites are [semantics](../tests/semantics_compat.py),
[reliability](../tests/build_reliability.py) and [correctness](../tests/correctness.py).

| Review item | What to verify | Primary check |
| --- | --- | --- |
| 1 | Hidden prerequisites can rebuild a real executable without changing automatic variables. | Reliability |
| 2 | One grouped writer handles two goals, missing peers, failures and supplemental prerequisites. | Reliability |
| 3 | Private target values stay local and inherited values return in children. | Semantics |
| 4 | The selected default goal agrees across execution, inspection and graph reuse. | Semantics and [worker reuse](../tests/capsule_worker_delta.py) |
| 5 | Shell assignment preserves expansion and command status. | Semantics |
| 6 | Optional preloads affect evaluation and regeneration without choosing the default goal. | Semantics |
| 7 | Remade includes set `MAKE_RESTARTS` for this invocation. | Semantics |
| 8 | `--features-json` exposes versioned limits. Strict checks reject recognized conflicts before the affected recipe. | Correctness and semantics |
| 10 | Virtual old and new files affect only the selected invocation or generated graph. | Reliability and [old file](../testcase/old_file.sh) |
| 11 | `::=` and `:::=` preserve distinct expansion and append behavior. | Semantics |
| 12 | `.FEATURES` and the mode report describe supported probes. | Semantics |
| 25 | `--why` separates Make decisions, changed-input paths and graph state. | Reliability and [inspection](../tests/build_tools.py) |
| 26 | Direct compiler tracking detects a flag edit and reuses the next output. | Reliability |
| 27 | Escaped names survive rules, depfiles, includes and JSON output. | Semantics |
| 30 | Recipe prefixes follow selected branches and cross include boundaries. | Semantics |
| 31 | Repeated directory changes apply in order. | Semantics |
| 32 | Recursive output synchronization preserves failure status and the job budget. | Semantics and [jobserver](../tests/ninja_jobserver.py) |
| 33 | Direct queries distinguish clean, dirty and error, including literal children. Managed queries and touch give an explicit Direct command. | Reliability |
| 34 | Preview tests distinguish ordinary, recursive and forced lines. | Reliability |
| 35 | Undefined-variable warnings identify project reads and locations. | Semantics |
| 36 | Trace and basic debug switches send build decisions to stderr. | Reliability |
| 59 | `.NOTINTERMEDIATE` covers named, pattern and all intermediates. | Reliability and correctness |
| 60 | `MAKEFILE_LIST` records files in parse order. | Semantics |
| 61 | Command-line evaluation respects ordering, variable precedence and regeneration. | Semantics |
| 62 | FIFO coordination is explicit. Unsupported jobserver styles fail early. | Semantics and jobserver |

## Compiler tools and goal discovery

Use the [inspection suite](../tests/build_tools.py) and
[reliability suite](../tests/build_reliability.py). See
[compiler integration](build-tools.md#export-compiler-arguments) for setup.

| Review item | What to verify |
| --- | --- |
| 14 | Audit coverage distinguishes probable compiles, unsupported actions and noncompile recipes. |
| 15 | Evidence warnings distinguish mismatched outputs and stale records. A requested Clang scan leaves depfiles alone. |
| 16 | Generated inputs distinguish missing freshness and ordering paths. Ninja cross-checks require a current graph. |
| 17 | Empty and below-threshold exports preserve a useful database. |
| 18 | Literal drivers, known option operands and bounded response files retain their argv. |
| 19 | Child inspections preserve working directories, aggregate coverage and stop at unsupported recursion. |
| 37 | Evaluation diagnostics stay out of machine-readable target lists. |
| 38 | Literal completion skips definitions and inactive branches without running Make functions. |
| 39 | Adjacent help comments supply descriptions and public goals. |
| 43 | Optional clangd checks use a generated header, two configurations, a sysroot and relocation. IDE setup instructions are manual. |

## Measurements and repeated work

Use [the paired benchmark](../tests/bench_builds.py) and
[performance instructions](../CONTRIBUTING.md#measure-performance).
Run without other benchmark or build jobs for useful timing evidence.

| Review item | What to verify | Primary check |
| --- | --- | --- |
| 20 | Include conversion and edits when comparing cumulative time. | [Migration](../tests/migration.py) |
| 21 | Bound child graph discovery by available jobs and revalidate child outputs and exports. | [Graph optimizations](../tests/graph_optimizations.py) and ten-call benchmark |
| 22 | Direct can complete ordinary current files during its dependency walk. | Wide current, missing and edited cases |
| 23 | Share identical Ninja setup while preserving quoting, exports and pinned commands. | Reliability, graph bytes and Ninja stats |
| 24 | Time graph publication and overlap independent file syncs. Preserve early failure on cache chunks. | Clang case and [publication faults](../tests/resolved_subgraphs.py) |
| 44 | Perfetto traces capture intervals, overlap and observable critical paths. | [Timeline tests](../tests/timeline.py) and [interpretation](timeline.md) |
| 63 | Compare input digests when size and timestamps stay the same. | [Workspace experiments](workspace-experiments.md) |
| 64 | Check observed reads in a disposable fixture with optional Linux tracing. | [Experiment tests](../tests/workspace_lab.py) |
| 65 | Compare a bounded session with separate launches and recover from lost events. | Experiment tests |
| 66 | Report graph depth, width, size and stack limit. | [Workspace tests](../tests/workspace.py) |
| 67 | Separate same-version, relocated and upgraded compiler cache results. | [Recorded trial](workspace-reuse-trial.json) |

## Migration, packaging and workspaces

| Review item | What to verify | Primary check |
| --- | --- | --- |
| 9 | Require every requested artifact pattern. | [Migration](../tests/migration.py) |
| 13 | Edit copied source bytes with inline options and check the expected output set. | Migration |
| 28 | Compare synthetic cases in Direct, managed and standalone modes at one and four jobs. | [External gate](../validation/incremental/gate.py) |
| 29 | Replay a schedule from the recorded seed and verify the broken negative control. | [Parity](../validation/incremental/parity.py) |
| 40 | Reject invalid installed CLI arguments before opening inputs. | [Installed checks](../validation/incremental/compare_cli.py) |
| 41 | Identify the failing phase, digest and retained log. | Migration |
| 42 | Review a minimal local report before sharing. | Migration |
| 45 | Collect reviewed obsolete recipe data while retaining leased generations. | [Workspace](../tests/workspace.py) |
| 46 | Use a per-job memory estimate to cap managed concurrency. | Workspace |
| 47 | Report retained input bytes and logged build work by profile. | Workspace |
| 48 | Explain protected storage and the smallest attainable budget. | Workspace |
| 49 | Apply the reviewed plan across CLI, terminal and GUI. | [Manager](../tests/manager.py), [terminal](../tests/manager_terminal.py) and [GUI](../tests/manager_frontend.py) |
| 50 | Stage an isolated package trial with proposed activation and rollback. | Manager and [Gentoo guide](../packaging/gentoo/README.md) |
| 51 | Compare archives across time, directory and file order. | [Packaging](../tests/release_packaging.py) |
| 52 | Install, switch, roll back and remove user-prefix versions with ownership checks. | Packaging |
| 53 | Diagnose required and optional tools for the selected mode. | Workspace |
| 54 | Qualify a second architecture on native hardware before enabling publication. | [Native AArch64 procedure](../validation/qualify_aarch64.py), currently unqualified |
| 55 | Distinguish extra work from repeated measured slowdowns. | Migration and external gate |
| 56 | Compare unmodified pinned source builds, edits, staged installs and smoke tests. | [Release trials](../validation/incremental/releases.py) |
| 57 | Call one comparison procedure from each workflow. | [Shared gate](../validation/incremental/check.sh) |
| 58 | Show a reproducible switch and rollback with stated limits. | [Switching guide](switching.md) |
