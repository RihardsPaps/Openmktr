<!-- SPDX-License-Identifier: MPL-2.0 -->
# Openmktr review against GNU Make workflows

This report describes the reviewed revision. The
[later review](gnu-make-review-6713f1e.md) and
[workflow corrections](gnu-workflow-verification.md) track the subsequent
changes and comparisons.

27 December 2026 · [f69eb78](https://github.com/RihardsPaps/Openmktr/commit/f69eb78ecf21f789d057f2fa304f821a87870a9f) · Linux x86-64

**Resolve findings 01–07 before recommending Openmktr as a general replacement for GNU Make.** They can produce a successful build with stale configuration or wrong compiler options, run commands during preview, or remove an output the caller needs. Each has a small reproducer. For an individual trusted release, try Direct in a disposable tree, verify the installed product and compare a repeat build after a real change. Check the complete staged file list when packaging with Ninja.

This review follows the code from option parsing and Makefile evaluation through dependency selection, Direct execution, generated recipes, reuse, inspection and the Portage workspace adapter. It records 21 findings, including documented limits and integration problems. All observations below are from this revision or its linked CI run. No implementation changes are included.

| If you are reviewing | Start with |
| --- | --- |
| Wrong output or a successful exit after failure | 01 required includes, 02 grouped timestamps, 05 preview and touch, 06 compiler configuration |
| Unexpected writes or missing files | 03 protected outputs, 04 preview execution, 07 intermediate cleanup, 08 package contents, 19 preview directories |
| Build scripts and migration | 09–12 queries and status, 14 implicit rules, 15 distribution builds, 20–21 goal and touch handling |
| Editor setup and repeated work | 13 ordering barriers, 16 diagnostics, 17 staging variables, 18 restored workspaces |

## What happened on release sources

I built a clean Git archive with the repository's Chimera toolchain, Clang 23.1.8, musl, libc++ and Ninja 1.13.2. I used GNU Make 4.4.1 as an external reference. Each engine got its own fresh release copy in a network-disabled container running as an unprivileged user. No downstream source patches or system installs were used.

The selected build and smoke checks succeeded on **8 of 8 projects in Direct and 7 of 8 in managed Ninja**. These counts include successful builds with packaging or incremental defects. The reference succeeded on all eight. The primary runs used `-j4`, with a separate `-j1` out-of-tree trial for Hello. Standalone graphs were checked on focused cases. The counts do not extend to other releases, feature selections or full upstream suites.

| Project | Developer workflow | End-user verification and limits |
| --- | --- | --- |
| [Git 2.49.0](https://mirrors.edge.kernel.org/pub/software/scm/git/git-2.49.0.tar.xz) | Built `git`, repeated with 410 unchanged objects and archives, touched `version.c` and removed `version.o` in separate steps. All three rebuilt the object and archive on touch and recovered the deletion. | Ran the built Git, initialized a bare repo and verified it with `rev-parse`. The uninstalled executable warned about missing templates. Inspection failed on its generated version include (16). |
| [Lua 5.4.7](https://www.lua.org/ftp/lua-5.4.7.tar.gz) | Recursive `linux` build, repeat, `test`, touch and deletion of the `lapi` object. | Staged with `INSTALL_TOP`. Installed Lua evaluated an assertion and reported Lua 5.4. The editor export needed a subdirectory invocation (16). |
| [bzip2 1.0.8](https://sourceware.org/pub/bzip2/bzip2-1.0.8.tar.gz) | Built and ran `check`. Preview missed the archive and link commands (11). | Installed with `PREFIX`. Decompression with the staged executable matched `sample1.ref`. Switching into and out of installation rebuilt unrelated objects (17). |
| [zlib 1.3.1](https://zlib.net/fossils/zlib-1.3.1.tar.gz) | Configured for `/usr`, built and ran `test`, including the 64-bit test. | Verified the staged archive and header and ran the build-tree example. Configuration regenerated `Makefile` and `zconf.h` in all three copies. |
| [SQLite 3.50.4](https://www.sqlite.org/2025/sqlite-autoconf-3500400.tar.gz) | Built the shell and static library with readline and shared libraries disabled. Touched `shell.c`. This configuration had no separate `shell.o` to delete. | Staged shell returned 42 for `select 6*7`. Preview created directories and a repeated install added five files (08, 19). |
| [musl 1.2.5](https://musl.libc.org/releases/musl-1.2.5.tar.gz) | Built the static library and startup files, repeated, installed and touched `src/string/strlen.c`. All three produced identical `libc.a` hashes. | Compiled, statically linked and ran a program with the staged headers, startup files and libc. The one-source rebuild differed by 1,362 tracked files (17). |
| [GNU Make 4.4.1](https://ftp.gnu.org/gnu/make/make-4.4.1.tar.gz) | Configured without Guile or NLS, built, repeated, touched `src/main.c` and recovered a deleted `src/main.o`. | Staged `make --version` reported 4.4.1. The upstream Perl suite was outside this run. |
| [GNU Hello 2.12.1](https://ftp.gnu.org/gnu/hello/hello-2.12.1.tar.gz) | GNU Make and Direct built and ran `check` with six passes and one skip, then installed successfully. Managed Ninja required maintainer tools (15). | The staged Direct executable printed the requested greeting in both source layouts. |

The common environment set `CC=clang`, `CFLAGS=-O0`, `LC_ALL=C` and `MAKE` to the selected executable. Makefiles can override environment defaults. Lua used `CC=clang MYCFLAGS=-O0 linux` and bzip2 used `CC=clang all`. Configure builds used `--prefix=/usr` and staged into a private absolute `DESTDIR`. Hello disabled NLS. musl used `--disable-shared --disable-wrapper`. Git initially failed under all engines because this libc lacks `REG_STARTEND`. I used Git's suggested `NO_REGEX=NeedsStartEnd` for every engine, with `CC=clang CFLAGS=-O0`, the same staged zlib via `ZLIB_PATH` and `NO_GETTEXT`, `NO_CURL`, `NO_OPENSSL`, `NO_PERL`, `NO_PYTHON` and `NO_TCLTK` set to `YesPlease`.

The Git, Lua and GNU Make executables and the zlib and musl static libraries matched byte for byte across engines. bzip2 and SQLite executables differed between build directories. Fresh builds at the **same absolute path** produced matching SHA-256 values for both, including on repeat. I found no evidence of wrong output from those two hash differences.

## High priority

Use a separate disposable directory for each engine and each example. Use real tabs in recipes. The references below point to the reviewed checkout. For a standalone comparison, generate with `omktr --emit-ninja=graphs GOAL` and run `sh graphs/ninja.sh` from that directory.

### 01 · A required include can fail under `-k` and return success

```make
include cfg.mk
cfg.mk: cfg.in
	false
all:
	echo $(NAME) > result
```

Write `NAME=stale` to `cfg.mk` and then `NAME=current` to a newer `cfg.in`. Run `-k all`. GNU Make exited 2 and left no result. Direct, managed Ninja and the standalone generation and launch sequence returned 0 and wrote `stale`. Starting without `cfg.mk` produced an empty value and the same false success. This also reproduced at `-j1`.

[Input tracking](../src/main.cc#L1735-L1744) clears the unresolved name when it finds a rule. The [remake pass](../src/main.cc#L1819-L1833) and [deferred pass](../src/main.cc#L1978-L1991) discard failures under keep-going. Retain required versus optional status and the result of each include. A failed required input must prevent dispatch of goals based on that configuration and return 2. Test both absent and stale files.

### 02 · Direct can leave a consumer of a grouped output stale

```make
result: b
	cp b result
a b &: src
	cp src a
	cp src b
```

Create files with strictly increasing mtimes in the order `src`, `a`, `result`, `b`. Put `v2` in the inputs and `v1` in `result`. GNU Make returned 1 for `-q result` and copied `b` on a real build. Direct returned 0 for the query, announced no work twice and kept `v1`. Both fresh Ninja paths produced `v2`.

[The group check](../src/exec.cc#L452-L454) takes the oldest peer timestamp. [The consumer](../src/exec.cc#L508-L523) only rereads a peer if its name differs from the chosen output. When the chosen output is `b`, the consumer sees the time of `a`. Use the minimum only for scheduling the writer and propagate the named file's own timestamp on each outgoing edge. Test both peer orders, queries and repeated builds.

### 03 · Grouped failure cleanup ignores per-file `.PRECIOUS`

```make
.DELETE_ON_ERROR:
.PRECIOUS: b
a b &: src
	cp src a
	cp src b
	false
```

With only `src` present, request `a`. All Openmktr paths deleted both outputs, including protected `b`. In a fresh tree request `b` instead and they kept both, including failed `a`. GNU Make kept only `b` in either case.

[Direct capture](../src/exec.cc#L943-L952), [failure cleanup](../src/exec.cc#L1022-L1026) and [Ninja cleanup](../src/ninja.cc#L3356-L3374) use one protection flag for the whole group. Preserve protection per output, including pattern matches. Test both triggers and confirm that unchanged pre-existing files also survive.

### 04 · Direct `-n` runs an ordinary command containing the tool path

```make
all:
	@printf '%s' "$(TOOL)" > choice
```

Put the directory containing the binary on `PATH`. Run `omktr -n TOOL="$(command -v omktr)" all` using the absolute path of the real executable. Direct created `choice`. GNU Make with the same assignment and managed Ninja left it absent. The line has no `+` or recursive Make reference. An ordinary `echo KATI_DEPTH=2 > choice` also ran.

[Recursion detection](../src/exec.cc#L109-L149) searches expanded command text for the executable or a marker, and [preview dispatch](../src/exec.cc#L962-L970) authorizes execution on that basis. Separate jobserver heuristics from permission to execute during preview. Carry explicit recursion and force metadata from the original recipe. Test paths used as data, redirects, true submakes and `+` controls.

### 05 · Combining preview and touch can hide a required rebuild

For `app: src` with recipe `cp src app`, start with an old `app` and newer, different `src`. Run `omktr -nt app` followed by `omktr app`. Direct updated the timestamp during preview, then kept the old bytes. With a missing output, `-t -n` created an empty file. GNU Make printed the proposed touch and left the actual build pending.

[Touch handling](../src/exec.cc#L774-L792) opens the file and calls `utimensat` before the dry-run branch. Apply preview policy before any filesystem effects. Test both option orders and inherited `MAKEFLAGS` with a subsequent real build.

### 06 · The implicit C rule silently drops `COMPILE.c`

```make
COMPILE.c = clang -DMESSAGE=42 -c
app: app.o
	clang app.o -o app
	./app > result
```

Use an `app.c` that prints `MESSAGE`, defaulting it to 0 when undefined. GNU Make produced 42. Direct, managed Ninja and standalone Ninja all succeeded with **0**. This can bypass custom compiler options or wrappers.

[Bootstrap variables](../src/main.cc#L881-L890) define `COMPILE.c` and `OUTPUT_OPTION`, but [the C and C++ suffix rules](../src/main.cc#L927-L938) hard-code compiler invocations. Route built-ins through the corresponding variables. Test output bytes and command overrides for C and C++. An explicit compile recipe avoids this path.

### 07 · Cleanup deletes explicitly requested and pre-existing intermediates

```make
.INTERMEDIATE: obj
app: obj
	cp obj app
obj: src
	cp src obj
```

Request `obj` with only `src` present. Every Openmktr path exited successfully with **no obj left**. In a separate tree start with an older `obj` and request `app`. Openmktr again removed `obj`. GNU Make retained the requested or pre-existing file in each trial.

[Direct cleanup](../src/exec.cc#L1525-L1544) checks whether the file was built. [Generated cleanup](../src/ninja.cc#L5208-L5232) lists every eligible intermediate. Track command-line goals and initial existence separately from build state. Delete only eligible temporary files created by this invocation. Include a control where a newly created, unrequested intermediate should disappear.

## Installation, queries and incremental builds

### 08 · Reinstalling SQLite adds private state to the package

**High for packagers.** Configure SQLite with `./configure --disable-shared --disable-readline --prefix=/usr`. In a clean build tree run `omktr --ninja -j4 DESTDIR="$PWD/stage" install` twice, without previewing that destination. The first install produced six files. The second produced eleven. Five `.kati-directory-marker-*` files appeared under `usr/bin`, `usr/include`, `usr/lib`, `usr/lib/pkgconfig` and `usr/share/man/man1`. GNU Make and Direct each installed the six expected files. A package assembled by archiving the directory can ship those markers.

[Existing directories](../src/ninja.cc#L2819-L2826) use [markers inside the output](../src/ninja.cc#L772-L783), which the [generated command](../src/ninja.cc#L3334-L3339) creates. Move bookkeeping outside package trees while retaining a check for removal of the real directory. Assert identical inventories on install, reinstall and preview followed by install. Use Direct for staging until the package list is verified.

### 09 · Generated include changes can produce a false clean query

```make
include cfg.mk
cfg.mk: cfg.in
	cp cfg.in cfg.mk
all: $(TARGET)
new:
	echo new > new
```

Start with `TARGET=old` in `cfg.mk`, a file named `old` and newer `cfg.in` containing `TARGET=new`. Direct `-q all` returned 0. A normal invocation then remade the include and built `new`. GNU Make remade the include during its query and returned 1. In separate fresh copies GNU Make previewed the new goal, while Openmktr's Direct and managed previews reported no work for the old graph after displaying the copy.

[The bootstrap pass](../src/main.cc#L1807-L1849) clears touch mode but leaves query and preview active. Its pending status is lost unless explaining. Preserve the non-execution promise for inspection. If a correct answer requires regeneration, report pending or indeterminate instead of certifying the old graph as current. Include tests for a new goal with no rule as well.

### 10 · An optional dependency file can block `clean`

```make
-include build.d
build.d: gone.c
	cp $< $@
clean:
	echo clean > result
```

With `gone.c` absent, GNU Make ran `clean`. Both Openmktr build modes exited 2 before creating `result`, and standalone generation failed. An optional generator whose own recipe returned failure also aborted both modes.

[Include collection](../src/main.cc#L1684-L1699) and [execution](../src/main.cc#L1790-L1833) combine required and optional remake failures. Handle errors at the include boundary using the directive's semantics. Preserve failures if the same file is explicitly requested as an ordinary goal. Test together with 01 to avoid reversing the problem.

### 11 · Direct previews omit the archive and final link

After building bzip2 with `CC=clang all`, touch `blocksort.c` and run `omktr -n CC=clang bzip2`. Direct printed just the compile. GNU Make showed the compile, archive update, ranlib step and link. The actual Direct build updated the archive and executable. The reduced case is an existing `app` newer than `lib`, with `lib` older than `src`, and two copy recipes in the chain `app → lib → src`.

[Preview skips execution](../src/exec.cc#L963-L970) and [completion](../src/exec.cc#L1052-L1064) returns the old timestamp. Propagate a virtual update when a recipe would run. Keep order-only prerequisites and true no-ops separate. Check the list of planned actions and unchanged file contents.

### 12 · Managed Ninja leaks recipe exit codes

For a recipe containing `exit 42`, GNU Make and Direct returned 2. Managed Ninja returned 42. The real Hello build returned 127. This contradicts the [documented status table](make-semantics.md#ordering-and-status) and can break scripts that handle Make errors by status.

[The supervisor](../src/main.cc#L530-L553) forwards Ninja's result. [Final normalization](../src/main.cc#L4016-L4027) only maps status 1. Normalize ordinary managed failures while preserving signal, helper, inspection and standalone protocols. Check 1, 2, 42 and 127 and keep the child code in diagnostics.

### 13 · Ordering barriers make later targets rebuild

```make
all: setup .WAIT app
.PHONY: setup
setup:
	@echo ready
app: src
	@echo run >> log
	@cp src app
```

Run `all` three times with an unchanged `src`. GNU Make produced one log entry. Direct and both Ninja paths produced three, at both job counts. Replacing the first line with `.NOTPARALLEL: all` and `all: setup app` had the same result. The build directory also acquired `.kati_wait_616c6c_0`.

[Barrier construction](../src/dep.cc#L8641-L8713) inserts the stamp into the later target's normal dependencies. Use an ordering constraint that does not contribute to timestamp freshness. Check a changed first input, phony setup, multiple independent lists and a shared prerequisite. Keep the existing ordering tests.

## Developer compatibility and distribution workflows

### 14 · Common implicit builds are missing

| Reproducer | GNU Make 4.4.1 | Direct and managed Ninja |
| --- | --- | --- |
| Only `main.c` containing a minimal main function, request `main` | Compiles and links | Report no targets and no Makefile despite the explicit goal |
| `main: main.o` with an explicit link recipe and only `main.cpp` | Compiles `main.o` and links | Missing rule for `main.o` |
| `lib.a: lib.a(member.o)` with an existing member file | Creates the archive | Missing archive member rule |

[Startup](../src/main.cc#L2847-L2853) rejects the Makefile-free invocation before implicit search. The [small suffix catalog](../src/main.cc#L927-L938) and [link fallback](../src/dep.cc#L5141-L5161) do not cover these cases. A C build with an empty Makefile did work. Prioritize explicit-goal startup and C++ suffixes. Document missing archive semantics and use explicit compiler and archiver rules in the meantime.

### 15 · A GNU Hello release build unexpectedly needs maintainer tools

Unpack the release, run `./configure --prefix=/usr --disable-nls` and request `all`. Direct and GNU Make used shipped files. Managed Ninja tried to regenerate `aclocal.m4` and the shipped iconv headers with unavailable `aclocal-1.16` and `gperf`. This happened with in-tree and out-of-tree builds. The compatibility check on the configured Direct copy reported `either`.

This is a tradeoff in [first-use adoption](../src/ninja.cc#L3026-L3052) and [recipe identity checking](../src/main.cc#L2657-L2684). Rebuilding an output of unknown provenance is intentional. Shipped generated inputs are a common casualty. Keep the safe default. Explain the first-use decision, flag affected release files in migration guidance and recommend Direct for this workflow.

`--adopt-current` got through the initial build. It did not reliably cover the complete lifecycle. The in-tree `check` tried to run `gperf`. One out-of-tree `check` succeeded, then `install` with a new `DESTDIR` tried to run `aclocal-1.16`. A fresh fixed-`DESTDIR` trial also failed at `check`. A previously built tree with a new graph directory completed all three phases. Do not assume that an initial adoption success qualifies later goals.

### 16 · Editor and diagnostic commands can fail on a current tree

Git's top-level Makefile uses `GIT-VERSION-FILE: FORCE` and conditionally updates the file. Immediately after a successful repeat build, `--why --json`, `--check-deps --json` and `--compdb=-` each exited 1 and directed the user to run a normal build. Repeating the build did not help. A generated include that uses `cmp -s` before copying reproduced this without Git.

[Inspection mode](../src/flags.cc#L1543-L1553) shares [the same refusal](../src/main.cc#L1823-L1828) whenever a generator might run. This is a reasonable safety constraint. Name the include, identify the requested command and explain why an always-checked rule cannot be verified without execution. Do not silently run its generator.

I also tried `--compdb=- --compdb-recursive` on the built Direct trees. Lua's `cd src && $(MAKE) $@` yielded zero entries. GNU Hello and GNU Make also returned success with empty arrays and unresolved recursion. zlib exported 19 actions and bzip2 exported nine. [Child command parsing](../src/graph_import.cc#L768-L816) excludes shell operators and [coverage is optional](../src/inspection.cc#L1066-L1094). Use `--strict-coverage` for automated editor setup. For Lua, the following exported 34 of 34 actions.

```sh
omktr -C src --compdb=- CC=clang MYCFLAGS=-O0 \
  SYSCFLAGS=-DLUA_USE_LINUX 'SYSLIBS=-Wl,-E -ldl' all
```

### 17 · A staging variable can trigger two large recompilations

Build, repeat, install with a new `PREFIX` or `DESTDIR`, touch one source and request the original goal without the staging assignment. Count existing `.o`, `.lo` and `.a` files whose nanosecond mtimes changed between the end of installation and that last build.

| Source touched | GNU Make | Direct | Managed Ninja |
| --- | ---: | ---: | ---: |
| musl `src/string/strlen.c` | 2 | 2 | 1,364 |
| zlib `adler32.c` | 2 | 2 | 16 |
| bzip2 `blocksort.c` | 2 | 2 | 10 |

The musl count includes 1,345 `.lo` files. Repeating the original goal again settled. A bzip2 control without a preview isolated the trigger. Switching between `check` and `all` changed no objects. Adding `PREFIX` at install rewrote all nine objects and the archive, and removing it rewrote them again **without a source change**. Ninja's trace reported changed command lines.

[Direct's identity](../src/recursive_cache.cc#L623-L640) can exclude staging-only exports. [Ninja export generation](../src/command.cc#L4005-L4030) and [recipe identity](../src/ninja.cc#L2970-L3003) include them in generated commands. Apply equivalent filtering only to proven staging-independent actions. Keep an explicit `-I$(PREFIX)/include` change and environment-dependent wrappers as positive rebuild controls. These are file counts, not timing estimates.

### 18 · Restoring a packed Portage workspace invalidates unchanged objects

The [failed Portage job](https://github.com/RihardsPaps/Openmktr/actions/runs/52114381395/job/161144489761) stopped at [the unchanged `b.o` assertion](../validation/compatibility/portage_workspace.py#L126-L137). Its artifact showed the same SHA-256 across all three versions. The mtime changed only on version 3 after packing. The installed program produced 3, 3 and 5 as expected.

I reproduced this in Chimera with the real [phase adapter](../packaging/gentoo/omktr-portage#L37-L47) and a two-object C project. Run versions 1 and 2 with identical inputs, pack and unpack, then change only `a.c` in version 3. With both XZ and Zstandard, managed compilation rebuilt just `a.o` and the app. The subsequent Direct test phase reported `b.o: outdated: compiler output changed` and rewrote it. The unpacked control retained the same mtime throughout.

[Restoration](../tools/omktr_workspace.py#L448-L489) recreates files, preserving mtimes. The [compiler check](../src/recursive_cache.cc#L645-L659) includes [inode and ctime](../src/fileutil.cc#L682-L692). Revalidate and refresh receipts for verified restored content and dependencies before reuse. Keep replacement detection for edits after restoration. Compare mtime, digest and actual compile commands across all phases. This is excess work with correct output in the observed case.

### 19 · A managed preview can create installation directories

In a fresh SQLite destination, `omktr --ninja -n DESTDIR="$PWD/stage" install` created the staging root and its `usr`, `usr/lib`, `usr/share` and `usr/share/man` directories, with no installed files. musl's managed preview also created a destination. GNU Make and Direct did not. This interacts with 08 because an existing directory changes graph generation. Preview followed by the first actual SQLite install left one marker in `usr/lib`.

[Managed preview](../src/main.cc#L519-L534) forwards `-n` to Ninja. A bare Ninja 1.13.2 file with one nested output created its parent directories during `ninja -n`. Standalone generation alone did not, but the launcher with `-n` did. Document this backend behavior alongside the existing preview warning. Use a disposable staging root for previews and check both directories and files.

### 20 · A valid existing file can become an invalid Ninja default goal

With `all: src` and a recipe `cp src all`, create `src` and request just `src`. GNU Make and Direct returned 0. Managed Ninja exited 2 with an unknown target for `default src`. Standalone generation succeeded and its launcher failed. This also affects scripts passing mixed source and output goals.

[Leaf omission](../src/ninja.cc#L1894-L1899) skips an existing file without a producer. [Default emission](../src/ninja.cc#L5196-L5207) still names it. Satisfy existing leaf goals without emitting an invalid reference. Test a sole source, source plus generated output and a genuinely missing file.

### 21 · Direct touch mode skips recursive and forced work

```make
.PHONY: all
all:
	$(MAKE) -f child sub
```

Give `child` a `sub` rule with recipe `echo ran > sub`. GNU Make `-t all` invoked the child and created an empty `sub`. Direct exited 0 without it. With a phony recipe `+echo ran > log`, GNU Make wrote the log and Direct skipped it.

[The phony shortcut](../src/exec.cc#L674-L678) and [file touch branch](../src/exec.cc#L774-L792) precede inspection of individual commands. Honor forced and recursive lines while skipping ordinary work. Test nested touch, mixed recipes and the preview combinations from 05.

## Evidence and scope

- The local binary reported the full reviewed revision. Its SHA-256 was `6de11e3c9d45a826aa3872439422183565698d5652d637459cf1fcd9ca2fe360`. I built with `ninja -f build.ninja -j4 omktr tests` in the existing `openmktr-test` image with a clean source mount. The older executable already present in the checkout was excluded.
- The local gate passed `find_test`, `ninja_test`, `strutil_test`, version generation (2), correctness (231), Make compatibility regressions (8), incremental builds (13), semantics compatibility (46), snapshots (860/860 with zero quarantined crashes) and the dump smoke test. The separate comparison replay recorded 220 step observations at one and four jobs. An observation can be an expected failure, a repeat or a control.
- [Portable and sanitizer CI](https://github.com/RihardsPaps/Openmktr/actions/runs/52114381341) and the [release build](https://github.com/RihardsPaps/Openmktr/actions/runs/52114381370) passed. The [optional workflow](https://github.com/RihardsPaps/Openmktr/actions/runs/52114381395) passed Alpine, Gentoo environment and Kbuild checks and failed the Portage lifecycle. Native ARM64 and that workflow's separate GNU reference job were skipped. I inspected these results and the failed job's retained artifact. I did not rerun sanitizers or a privileged Gentoo lifecycle locally.
- The original extracted archive members matched the downloaded regular files and symlink targets on recheck. Build copies retained original file contents and link targets apart from zlib's configure outputs noted above. Touch tests changed mtimes only. The focused probes used purpose-built Makefiles. The external GNU reference stays outside the portable build and tests.
- The review sampled the build engine, inspection tools and workspace lifecycle. It does not certify every parser branch, the graphical manager, every optional optimization, other architectures, performance or the historical [41-project campaign](../validation/PROGRESS.md). The matrix above reports only the stated workloads.

## Suggested regression order

1. Add the false-success, preview and output-retention cases to the focused Python suites. Assert exit status, resulting bytes, file existence and nanosecond mtimes after a second invocation. Cover each applicable engine.
2. Add install, reinstall and staged-tree inventory comparisons. A command returning 0 and an executable that runs can still leave a bad package.
3. Exercise order-only scheduling, exported staging variables and compiler receipts across compile, test, install, pack and restore. Count the actual changed objects.
4. Keep real release trials separate from the portable gate. Include Git inspection, a recursive Lua compilation database, a shipped Automake release and a static musl rebuild in external qualification.
