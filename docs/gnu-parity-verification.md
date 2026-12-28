<!-- SPDX-License-Identifier: MPL-2.0 -->
# GNU Make compatibility follow-up

The [archive and shell follow-up](gnu-archive-shell-verification.md) covers
the 18 checks excluded during this run.

The [previous comparison](gnu-workflow-verification.md) recorded **302 of
664** passing checks in Direct mode. After the fixes, the same 60 GNU Make
4.4.1 test scripts produced **664 of 664 on three consecutive runs**. Every
category retained its original Direct test count. The scripts, cases and
expected output came from the unmodified GNU Make release.

GNU Make passed **682 of 682**. The Perl harness adapts to the engine's
reported features. It skipped the archive category for OpenMKTR and ran
two fewer checks in the shell-function category. These counts cover the
selected scripts only.

## How the 362 mismatches were distributed

Counts refer to checks in the earlier run. One diagnostic difference can
fail many checks. Parallel scheduling also affects the order of output.
A fresh run of the pre-fix binary passed 305 checks with 359 mismatches.

| Area | Earlier mismatches | Passing now | What changed |
| --- | ---: | ---: | --- |
| Implicit search, suffixes, pattern and static pattern rules | 206 | 245 | Distinguish cancelled and terminal rules, check candidate prerequisites, preserve directory stems and quoted percent signs, track each temporary output separately. |
| Secondary expansion | 54 | 73 | Bind automatic variables to the correct target, test expanded candidates, visit grouped peers and preserve separate double-colon inputs. |
| Required and optional includes | 25 | 38 | Handle failed remakes per include, diagnose missing required inputs and avoid executing a successful remake twice. |
| Multiple rules, grouped outputs and double colon | 16 | 39 | Share each grouped recipe once, preserve overlapping groups, and visit independent entries in serial order. |
| Escaping, exports, shell assignments, target and pattern variables | 10 | 85 | Preserve export and override precedence, shell assignment newlines and interleaved bindings of equally specific patterns. |
| VPATH, GPATH and directory aliases | 8 | 10 | Resolve declared providers, merge prerequisite lists and track competing rules without recording the first creation of the output as a change of provider. |
| Built-in functions | 43 | 139 | Match argument checks, variable origins, shell status, locations, and diagnostics for functions including `word`, `intcmp`, `file` and `eval`. |
| Remaining feature categories | 0 | 35 | Existing checks stayed green. |
| **Total** | **362** | **664** | |

The [workflow regressions](../tests/gnu_workflows.py) exercise both engines
where the semantics are shared. The Direct executor can use serial traversal
for small reporting or intermediate-heavy graphs with automatic jobs.
Use explicit dependencies for producer and consumer ordering. For example,
`app: | setup` and `app: source` do not require `setup` to precede `source`.
If `source` reads the output of `setup`, add `source: | setup`.

## GNU tar 1.35

Both compilation databases previously reported 204 verified actions in
207 candidates. The three unresolved calls came from two guarded repairs
in `gnu/Makefile`. Recursive inspection encountered `parse-datetime.c` twice
and `parse-datetime-gen.h` once. Each repair invokes `generate-parse-datetime`
when a distributed file is missing or older than its input.

The exporter checks the literal form of both tests, verifies that they
refer to the same output and passes the fallback to the existing child
inspector. It never runs the shell guard or the repair recipe. A different
output name, a computed shell path or an additional shell command still
fails strict coverage. As in other recursive inspections, evaluating a
trusted child Makefile can execute Make functions.

Both Direct and managed Ninja passed `--compdb=- --compdb-recursive
--strict-coverage all` after a build. Each reported **204/204**, zero
suspected stale records and zero unresolved calls. Every database entry
matched an object on disk. The change accounts for the three generator
visits without inventing three new compiler commands.

## Regression checks

The workflow suite now has 63 tests. Twelve new tests cover guarded
generator inspection, wildcard quoting, assignment order, conditional
implicit candidates, grouped and double-colon rules, VPATH, cleanup,
diagnostics and shell assignments. The repository tests use the project
toolchain. GNU Make and Perl are only needed for the external comparison.

The comparison also exposed three cases worth checking in future changes.

* A candidate tried during implicit search must preserve the separate
  automatic variables of each `::` entry. The existing
  `test_double_colon_pattern_expansion_is_local_to_each_rule` exercises this.
* A pre-existing leaf with an inputless implicit rule must survive the
  first Ninja invocation. Deleting it must still trigger the recipe.
* A VPATH lookup can depend on the presence of a competing declaration.
  A cache entry for an ordinary producer must survive the first creation
  of its own output. Tests in `resolved_subgraphs.py` check both cache
  reuse and invalidation after a new implicit rule or source appears.

The Chimera image build and its default test command passed. Both the
default and optional graph runs matched all 860 scenarios with no
quarantined crashes. The AddressSanitizer and UndefinedBehaviorSanitizer
sequence in the CI workflow also passed, using its per-test leak settings.
The default image skipped two optional workspace checks for strace and
ccache and two Portage checks requiring an external Ninja selection.
The changed C++ files passed the format check.

The 860-scenario snapshot suite has 133 changed expectations. Exit statuses
and recorded file lists are unchanged. Most changes are diagnostics, such
as the source line of a failed recipe, the missing include path and the
fatal error suffix. A variable named `export` and serial `::` recipe order
also changed. Both cases were checked against GNU Make. The quarantine
list is unchanged.

## Supplementary comparisons

The seven earlier probe scripts produced 268 records. They include expected
errors, differences between engine interfaces, and timing-sensitive examples.
They are separate from the 664 GNU harness checks. All 41 repeated staging,
ordering and recursive group cases completed with matching output path sets
in GNU Make, Direct, managed Ninja and exported Ninja.

One recipe in the four-job ordering probe reads a file created by a sibling
without declaring the dependency. In this run GNU Make happened to write it
first and the other three executions failed to read it. Four repetitions with
one job and four repetitions with the missing edge declared passed in all
four modes. Both single-job archive controls also produced both members in
the expected order. Other differences include the compatibility value of
`MAKE_VERSION`, standalone Ninja's error status, process IDs, temporary
paths, parallel output order and compiler dependency tracking.

## Release builds and end-user checks

The [release matrix](gnu-workflow-verification.md#release-comparisons)
was rerun from the same 13 unmodified archives in separate directories
for GNU Make, Direct and managed Ninja. The comparison used Clang with
four jobs and a separate Perl-enabled environment for the external tests.

All 39 runs completed. Repeat builds, install previews and both install
passes left existing tracked objects and archives unchanged. Staged file
paths matched the GNU Make installations. Touching the chosen input
rebuilt the expected products. The recovery test deleted a rebuilt object
on 12 projects. SQLite builds the shell directly, so it has no corresponding
object for that check. The 27 package test commands returned success with
their upstream skips. In particular, gzip skipped all 28 package cases.
Its installed compression round trip passed separately.

Every release summary field matched the preceding run except the two tar
coverage counts. Each release started from the archived files. Normal
build steps regenerated the same manuals in sed and diffutils and the
same configuration files in zlib under all three drivers.

Direct and managed Ninja each covered all **1,034** built objects. Extra
checks included compiling and running a client against the installed zlib,
comparing files with the installed diff, evaluating a Makefile, querying
SQLite and comparing decoded FFmpeg frames. Adding and removing `DESTDIR`
for the same managed Ninja goal rewrote zero of the 288 tracked FFmpeg
files, eight lzip files and 66 gzip files.

At each of one and four jobs, the external incremental gate passed 39
comparison cases with repeated schedules and 27 incremental scenarios.
No excess work was flagged in those scenarios.

## Timing limits

The benchmark and other checks shared a host. A three-sample
`tests/bench.py` run showed slower Direct process launches with four jobs.
An interleaved repeat reversed that result. The median incremental no-op
for the 100-link chain increased from 3.06 to 3.65 ms in the interleaved
run. These observations do not isolate the cost of the changes.
