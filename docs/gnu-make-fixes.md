<!-- SPDX-License-Identifier: MPL-2.0 -->
# GNU Make workflow fixes and verification

27 December 2026 · Linux x86-64 · changes based on `f69eb78`

The numbers correspond to the original Openmktr GNU Make workflow review.
The [regression suite](../tests/gnu_workflows.py) uses those numbers in its
test names. Run `python tests/gnu_workflows.py -v` with a built `omktr` at
the repository root, or set `OMKTR_BINARY` to the executable under test.
The suite creates disposable trees and requires no GNU Make installation.

## High priority

| Finding | What changed | Regression check |
| --- | --- | --- |
| 01 | The include remake pass tracks required files even if they already exist. A failed required remake stops goal dispatch under `-k`. | A stale or absent configuration fails before a result can be written. |
| 02 | Direct checks the particular grouped output named by a consumer. | The newer peer makes the query return 1 and refreshes the consumer. |
| 03 | Failure cleanup evaluates `.PRECIOUS` for each sibling. | Triggering either sibling leaves only the protected output after a failed write. |
| 04 | Direct decides which lines can run during preview from explicit Make references and the `+` prefix. | A tool path passed as data and a printed depth assignment have no side effects. The forced control runs. |
| 05 | Preview takes precedence over touching ordinary targets. | Both flag orders preserve the old timestamp and leave missing outputs absent. A real build still copies the new bytes. |
| 06 | Built-in C and C++ object rules expand the relevant `COMPILE.*` and `OUTPUT_OPTION` variables. | The compiled program returns the configured value, 42. |
| 07 | Cleanup excludes goals and files present before the build. Generated graphs check ownership separately for each Ninja invocation. | Single and mixed goals, pre-existing objects and newly created temporaries have distinct retention checks. A nested Ninja invocation cannot overwrite its parent's ownership record. |

## Other findings

| Finding | What changed | Regression check |
| --- | --- | --- |
| 08 | Ninja keeps directory markers with the graph and rechecks the real directory. | Installation, reinstallation and recreating a removed directory leave only package files. |
| 09 | A pending generated include makes Direct `-q` report work. An indeterminate preview names the include and stops with status 2. | Changing the goal through a new configuration leaves the old file untouched until the real build. |
| 10 | A failed optional include no longer cancels independent required inputs. | `clean` succeeds with a broken dependency file. Explicitly requesting that file still fails. |
| 11 | Planned updates propagate through ordinary dependency edges. | Both archive and link steps appear in the preview. An order-only consumer stays current. |
| 12 | Managed Ninja returns status 2 for build failures and reports the underlying status. | Check child exits 1, 2, 42 and 127. |
| 13 | `.WAIT` and target-specific `.NOTPARALLEL` use order-only barriers. | Setup finishes first and the consumer runs only once in three builds. |
| 14 | Explicit goals can use built-ins without a Makefile. C++ suffixes and simple archive member lists work. | Run the C and C++ executables and list both members of a parallel archive build. |
| 15 | Recognized Automake distribution inputs and configured Makefiles use their declared prerequisite timestamps. | Build, check and install use current shipped inputs. A newer generator source still invokes the producer. |
| 16 | Inspection warns when using an existing FORCE-checked include. It understands literal subdirectory calls, quiet compiler commands and selected Automake forms. | Validate JSON, compiler arguments and dependency paths without running the generator. |
| 17 | For recognized staging-independent tools, staging assignments alone no longer change recipe identity. A rewritten header with identical bytes can retain its timestamp. | Check stable and edited objects, changed include flags, wrappers, changing archive membership and changed header content. |
| 18 | The workspace restorer records verified file identities. Compiler checks revalidate the output and tracked inputs before refreshing a receipt. | XZ and Zstandard restores retain an unchanged object. Replacing it with the same timestamp or editing a header invalidates reuse. |
| 19 | Managed preview uses the Make plan. The standalone launcher requests Ninja's command listing. | Neither preview creates the staging tree. Actual installation does. |
| 20 | Exported source goals appear as inputs to a private alias. | Existing, mixed and missing goals behave correctly. The source survives Ninja cleanup. |
| 21 | Direct touch mode runs forced and recursive lines even on phony targets. | A submake touches an empty file, a forced action runs and an ordinary action stays skipped. |

## Release comparisons

GNU Make 4.4.1, Direct and managed Ninja each built all eight releases and
passed the selected smoke checks. The original managed run passed seven.
Each engine used its own clean release copy in a network-disabled Chimera
container with Clang 23.1.8, musl, libc++ and Ninja 1.13.2. The release
trials used four jobs, `CC=clang`, `CFLAGS=-O0`, `LC_ALL=C` and the selected
executable as `MAKE`. Project Makefiles could override environment defaults.
No release sources were patched. zlib's configure step rewrote `Makefile` and
`zconf.h` in all three copies.

Counts refer to existing build-tree `.o`, `.lo` and `.a` files checked by
nanosecond modification time. All three engines agreed on the files changed
after a source touch. Repeats and staging alone changed none of the tracked
build files. Installed copies are excluded.

| Release | Tracked | Changed after touch | Developer and end-user checks |
| --- | ---: | ---: | --- |
| Git 2.49.0 | 410 | 2 | Minimal build with the bundled regex fallback and a shared staged zlib. Rebuilt a deleted object, initialized a bare repository and verified it with the built Git. |
| Lua 5.4.7 | 35 | 2 | Recursive Linux build, `test`, staging via `INSTALL_TOP` and a Lua assertion in the installed interpreter. |
| bzip2 1.0.8 | 10 | 2 | `check`, preview of the compile, archive and link, then decompression with the installed program and comparison to `sample1.ref`. |
| zlib 1.3.1 | 20 | 2 | `test`, staged archive and header checks and the example executable. |
| SQLite 3.50.4 | 2 | 0 | Static configuration without readline. The CLI compiles directly from source. Its staged shell returned 42. Install and reinstall each produced the same six files. |
| musl 1.2.5 | 1,364 | 2 | Static build without the compiler wrapper. Compiled, linked and ran a program using the staged headers, startup files and libc. A smaller header-install trial also passed. |
| GNU Make 4.4.1 | 35 | 1 | Built without Guile or NLS, recovered a deleted object and checked the installed version. |
| GNU Hello 2.12.1 | 49 | 1 | Built without NLS, ran `check` and verified the installed greeting. Six tests passed and `tests/greeting-2` skipped in each engine. Out-of-tree runs at one job also passed, including a separate `--adopt-current` run. |

For the seven projects with installation trials, staged file lists, regular
file permissions and symlink targets matched after substituting each
project's own staging root. Same-path bzip2 and SQLite reruns produced
matching executable SHA-256 values across engines. The same held for
`bzip2recover` and `libbz2.a`. Separate build paths can change those files.
Git inspection succeeded for `--why`, `--check-deps` and `--compdb`.
Git and Lua exported 407 and 34 compile actions respectively.

## Regression evidence

- On the original revision, 24 of 25 test methods exposed failures covering
  all 21 findings. The local compiler wrapper was a positive control. All
  seven high-priority tests passed first, followed by the complete 25.
- PR review added three more tests. The first checks staging variables in
  compiler wrappers selected through an exported `PATH`, including a bare
  Ninja invocation. The second checks that touch mode skips ordinary
  recipe expansion, including Make functions with side effects. The third
  checks `ar` and `ranlib` wrappers with explicit and wildcard archive
  members. Each test failed before its fix. All 28 workflow tests now pass.
- The optimized Chimera build passed 244 recorded release phases. Separate
  probes checked 220 observations at one and four jobs, including expected
  failures. A failed required include, for example, must stop the build
  without creating the requested result.
- The external GNU Make comparison used a separate executable outside the
  portable test suite. At each of one and four jobs, 39 behavior checks
  and 27 incremental scenarios passed. The latter compared Direct, managed
  and standalone Ninja to warm and clean GNU Make builds. Both mixed-engine
  interoperability tests passed, including recursive job limits.
- Focused ASan and UBSan runs passed the 25 new tests, the nested Ninja
  ownership check, 13 incremental tests and eight compatibility tests.
  The full remote sanitizer workflow was outside this local run.
- Five recorded outputs changed for the ordering and cleanup commands.
  All five retained their previous exit status and file inventory.
- The local PR checks and reference container passed. Both the default and
  optional graph-feature runs matched 860 of 860 snapshots, with zero
  quarantined crashes. Four conditional reference tests were skipped.
  Two require optional strace and ccache setups. Two require Gentoo packaging
  with a configured Ninja executable.

## Scope and remaining differences

- These are specific release configurations and selected upstream checks.
  The Portage exercise used the real phase adapter with an unprivileged
  two-object project. It retained the unchanged object across three versions
  and produced 3, 3 and 5 with both compression formats and an unpacked control.
- Preview can still evaluate Make functions. Managed preview skips forced
  and recursive commands. The standalone launcher can list current commands.
  A raw `ninja -n` invocation bypasses the launcher. A stale generated include
  can require a normal build before preview. GNU Make may regenerate it during
  a query. Openmktr leaves it untouched.
- Inspection of an always-checked include uses its on-disk contents and
  warns about possible changes. Dynamic recursive loops can still be
  incomplete. The exporter reported 48 actions for Hello and 30 for Make.
  Use `--strict-coverage` when partial results are unsuitable.
- Simple archive rules use the archive timestamp. Per-member dates and
  custom member recipes need explicit rules. See [Make semantics](make-semantics.md).
- A separate worker-change control isolated a remaining cost. Changing only
  `HOSTNAME` rewrote musl's `libc.a` once, with no object recompilation.
  Repeating on that worker or switching only `DESTDIR` rewrote nothing.
  The archive check conservatively retains unrelated environment changes.
