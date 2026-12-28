<!-- SPDX-License-Identifier: MPL-2.0 -->
# GNU Make workflow corrections and verification

The [follow-up comparison](gnu-parity-verification.md) covers the 362
remaining harness mismatches and three unresolved GNU tar calls reported
in this earlier run.

The workflow review in `gnu-make-review-6713f1e.md` describes the behavior
of revision `6713f1e`. Its examples were rerun on Linux x86-64 with GNU Make
4.4.1 as the external reference. The project tests use the existing
Chimera toolchain and have no reference Make dependency.

**Direct and managed Ninja built and installed all 13 releases.** Previously,
managed Ninja stopped before installation on sed and grep. All three engines
passed each selected application check. A plain repeat, an installation
preview, the first install and a second install left the existing objects and
archives unchanged in all 39 runs.

## What changed

The following numbers refer to the original findings. The focused tests are in
[gnu_workflows.py](../tests/gnu_workflows.py). The header, compiler and
recursive-build checks also exercise failure and invalidation paths.

| Finding | Change and regression check |
| --- | --- |
| 01 | Ordinary target and pattern assignments respect command-line precedence. An explicit `override` still wins. A local `MAKEFLAGS` can replace synthesized job options. |
| 02 | Record whether each intermediate existed separately from the group's age. Keep pre-existing and requested outputs, and remove temporary siblings. |
| 03 | Lock a common group owner across recursive invocations and recheck all outputs under the lock. Delete a peer or make it older, rebuild, then check for a no-op. |
| 04 | Apply `.WAIT` and scoped `.NOTPARALLEL` ordering to producers in the next branch. Shared inputs are excluded. With `-k`, later independent work proceeds while a failed prerequisite blocks its consumers. |
| 05 | Recheck outputs after the barrier. Repeat `clean .WAIT app` three times and verify the product each time. |
| 06 | Compute `$?` from the oldest grouped output and omit ignored `-o` inputs, including in deferred Ninja expansions. |
| 07 | Compare exact include timestamps. A one-nanosecond update changes the value used by the same invocation. |
| 08 | A recipe-less executable rule can add an object while retaining implicit C or C++ linking. Run the linked program. |
| 09 | Skip phony makefiles during automatic remaking. Required missing files fail, optional ones stay absent. Three older expectations were checked individually against GNU Make and corrected. |
| 10 | Install the working directory and requested goals as literal values. Check paths containing spaces, a hash and a dollar sign, plus a literal dollar in a goal. |
| 11 | Merge dependencies contributed by other outputs of a selected implicit pattern before dispatching the generator. |
| 12 | Expand stem-dependent variable names in deferred prerequisites. Preserve directory substitution in patterns produced by functions. |
| 13 | Search for declared VPATH generators even if the file is absent. Exercise both a prerequisite and a requested goal. |
| 14 | Accept current Automake `config_h.in` and `config.hin` templates. A newer configure input still runs the generator. No `--adopt-current` flag was used in the release comparisons. |
| 15 | Recognize quiet tool commands, compare expanded deferred recipes, and preserve timestamps when otherwise-current generated inputs are rewritten identically. Test changed flags, content and wrappers that consume staging variables. |
| 16 | Extract compiler and assembler arguments through literal progress messages, dependency moves and source checks. Inspect recognized Automake subdirectory lists using bounded child queries. The shell loop itself is never run for discovery. |
| 17 | Skip Ninja's explanatory dry run when output directories are missing. A managed preview can reuse matching compiler evidence, including discovered headers, and still reports changed flags. |
| 18 | Recognize system LLVM profiles by resolved path and file identity. Exercise compile, test and install reuse with both the profile path and the normal compiler command. |
| 19 | In the deprecated-export snapshot only, compare the ordered diagnostics and three empty echo lines independently of cross-stream timing. Preserve the status, file list and final message. No snapshots were re-recorded. |

The additional regression cases cover custom archive automatic variables and
member lists, cancelled and terminal patterns, preprocessed assembly, library
search, `.DEFAULT`, wildcard targets, indirect exports, computed local names,
overlapping pattern assignments, late dependency mutations, serial prerequisite
order and forced query lines. Function tests cover `call`, `foreach`, `word`,
`suffix`, escaped percent signs in `filter`, `intcmp` and `let`. Direct `-q` can
now execute a forced `+` line. Use the [option guide](make-semantics.md#ordering-and-status)
when a preview must avoid that execution.

## Release comparisons

Each engine used its own copy of an unmodified release. The comparison used
Clang and four jobs. Release-specific configure options, archive hashes,
commands and statuses are in the accompanying evidence. The normal sequence
built twice, ran selected package checks, exported the compilation database,
touched a source, rebuilt, removed a changed object where available, previewed
and repeated installation, exercised the product and cleaned the tree.
The object recovery check applied to 12 projects. SQLite compiles the touched
shell source directly into the executable. Staged path sets matched GNU Make.
Hashes and link targets were compared between installs in the same tree.

| Release | Tracked files | Rebuilt on touch | Staged paths | Objects with database entries | Application check |
| --- | ---: | ---: | ---: | ---: | --- |
| Lua 5.4.8 | 35 | 2 | 10 | 34 | Evaluate `6*7` |
| bzip2 1.0.8 | 10 | 2 | 21 | 9 | Compression round trip |
| zlib 1.3.1 | 20 | 2 | 5 | 19 | Link and run a new client against the staged static library |
| GNU Hello 2.12.1 | 49 | 1 | 3 | 48 | Custom greeting |
| lzip 1.24.1 | 8 | 1 | 3 | 8 | Compression round trip |
| GNU gzip 1.13 | 66 | 1 | 24 | 64 | Compression round trip |
| GNU sed 4.9 | 86 | 1 | 3 | 83 | Text substitution |
| GNU grep 3.11 | 124 | 1 | 5 | 122 | Numbered match |
| GNU diffutils 3.10 | 130 | 1 | 9 | 127 | Verify both changed lines of a unified diff |
| GNU tar 1.35 | 206 | 1 | 8 | 204 | Create and extract an archive and compare its contents |
| SQLite 3.50.4 | 2 | 0 | 6 | 1 | Reopen a database, query a sum and check integrity |
| GNU Make 4.4.1 | 35 | 1 | 7 | 34 | Run a Makefile with the installed program |
| FFmpeg 7.1.1 | 288 | 1 | 186 | 281 | Compare four generated frame hashes and check ffprobe |

Tracked files include `.o`, `.lo` and `.a`. Each compilation database was
checked by resolving the output relative to its recorded directory and
matching it to the object inventory from the second build. Both engines
covered all **1,034** objects. Tar's counter still reports 204/207 because
three conditional recursive calls can regenerate parser sources. These
remain unresolved for strict coverage. Dynamic shell scripts and indirect
submakes can still require a more specific inspection goal.

A separate managed build held the goal at `all`, added `DESTDIR`, repeated
it, then removed it. Neither switch rewrote any of FFmpeg's 288 tracked
files, lzip's eight or gzip's 66. The review measured 288, eight and two
rewrites respectively on **each** switch. A secondary check also caught and
removed seven unnecessary sed recompiles caused by a rewritten `.version`.

## Regression coverage

* The Chimera image's default test command passed on the final source
  and binary. The default and optional graph feature runs each matched
  860/860 scenarios with no quarantined crashes. The cache corruption
  fixture requires permission to write to a read-only file. A first
  non-root attempt stopped there. The successful run used the image's
  default account. The release builds ran as an unprivileged user.
* The workflow suite passed all 51 tests, including 23 new tests. The
  deprecated-export case matched 30 times in succession.
* At both one and four jobs, the external incremental gate passed 39
  comparison cases with repeated schedules and 27 incremental scenarios.
  It reported no excess work in these scenarios.
* The external scripts replayed 268 focused records. In the 41 staging,
  barrier and recursive group confirmations, GNU Make, Direct, managed
  Ninja and exported Ninja produced the intended files on every attempt.
  Independent parallel writes can occur in different orders. In particular,
  the mixed prerequisite example needs a real dependency at four jobs.
  Direct failed that unordered example once. Its serial case passed.
  The archive list check uses one job because competing parallel archive
  writes dropped a member in a reference run.
* During development the Gentoo checks, local EAPI 8 test, install and
  unmerge checks, and sanitizer suites passed in isolated containers.
  After the last refinements, 127 focused tests passed with
  AddressSanitizer and UndefinedBehaviorSanitizer and leak checking disabled.

## Limits of the comparison

* Touching `src/diff.c` in diffutils triggers manual page generation with
  `help2man`. All three engines failed at that step without Perl. The
  table uses a clean rerun with the same Perl package as the review.
  This package was used only in the comparison environment.
* The package suites have their own skips. GNU gzip skipped all 28 of its
  package cases in this environment. Its installed compression round trip
  was checked separately. One initial grep run failed the connected-socket
  read assertion in `test-pselect` with three package suites sharing a
  network namespace. Each engine passed when its package checks ran alone.
* The final comparison used the same 60 GNU Make Perl scripts as the review.
  The harness adapts to the engine's features and compares exact diagnostics
  and command ordering. Some totals vary with parallel scheduling. GNU Make
  passed 682/682. The final Direct run passed 302/664, compared with 283/664
  for a fresh baseline run and 274/664 in the review. The remaining 362
  mismatches include unsupported constructs such as grouped double-colon rules.
  The harness skipped the archive category for Direct. The archive scenarios
  in the workflow suite were tested separately.
* The optional external Portage package overlay and hosted GitHub jobs were
  not run. Two optional tests in the Portage Python suite were skipped.
  These checks do not establish compatibility with every GNU Make project.
* Three local benchmark comparisons shared the host with other checks.
  The incremental no-op median increased by 0.25 to 0.28 ms across the
  runs. Some other timings changed direction between runs. The repeat
  and staging results above measure file rewrites.
