<!-- SPDX-License-Identifier: MPL-2.0 -->
# Openmktr code review against GNU Make workflows

This report describes the reviewed revision. For the results after the
fixes, see [workflow corrections](gnu-workflow-verification.md),
[harness and tar coverage](gnu-parity-verification.md), and
[archive and shell checks](gnu-archive-shell-verification.md).

27 December 2026 · [6713f1e](https://github.com/RihardsPaps/Openmktr/commit/6713f1e1e718170171a5b2860f3d71584d706d84) · Linux x86-64 · GNU Make 4.4.1 reference

**Use this revision of Openmktr only for workflows you have verified individually.** A build can exit successfully with the wrong compiler settings, an installation outside the requested staging directory, missing generated files or stale configuration. Resolve findings 01–13 before expanding deployment. The project's existing workflow tests passed despite these failures. This review covers the checkout after the [previous fixes](gnu-make-fixes.md).

Direct built and passed the selected application checks for **13 of 13** release archives. Managed Ninja did so for **11 of 13** with its default trust policy. The other two, GNU sed and GNU grep, worked with `--adopt-current` in fresh trees. These are build and application results. Editor integration, incremental correctness and how much work gets repeated are separate questions.

| Reader | Practical guidance for this revision |
| --- | --- |
| Developer | Check the actual compiler command and run the resulting binary. Declare setup inputs on their actual consumers. Test deletion of each generated sibling. Verify compilation database coverage before using it in an editor. |
| End user building a release | Start with Direct in a clean tree. Check what the package's tests actually ran, especially on a minimal system. Use separate clean and build invocations. |
| Packager | Install as an unprivileged user in an isolated tree. Verify the destination, manifest and executable. A command-line `DESTDIR` alone provides no containment if the Makefile also assigns it on the target. |
| Maintainer | Fix variable precedence and grouped file ownership first. Next address scheduling, include restarts and implicit linking. Keep performance tuning separate from changes that can alter outputs. |

## Review guide

| Area | Findings |
| --- | --- |
| [High priority](#high-priority-findings) | 01 settings and destination, 02–03 grouped cleanup and recursion, 04–05 barriers, 06 newer inputs, 07–10 configuration, linking and paths, 11–13 dependency resolution |
| [Release builds and tooling](#release-builds-installation-and-developer-tooling) | 14 release templates, 15 staging cost, 16 editor database, 17 inspection, 18 integration CI, 19 snapshot reliability |
| [Further compatibility gaps](#further-compatibility-gaps) | Archives, implicit rules, exports, variables, order and functions |
| [Evidence from unmodified releases](#evidence-from-unmodified-releases) | Per-project tests, product checks, configuration, project validation and GNU harness limits |

## How to read the findings

Each example uses a fresh disposable directory with a file named `Makefile` and real tabs before recipes. Run the same inputs separately with `make -j4`, `omktr -j4`, `omktr --ninja -j4` and, for standalone tests, `omktr --emit-ninja=graph -j4` followed by `sh graph/ninja.sh -j4`. Pass the specified variables and goals to the generator. Repeat both steps for an additional standalone invocation. **All modes** below means the three Openmktr paths. File age examples list files from oldest to newest. Reproduction names identify records in the accompanying evidence.

## High priority findings

### 01 · A target assignment overrides the caller's build or install settings

```make
install: DESTDIR=project
install:
	mkdir -p $(DESTDIR)/bin
	echo installed > $(DESTDIR)/bin/product
```

Run `DESTDIR=stage install`. GNU created `stage/bin/product`. All modes returned 0 and created `project/bin/product`. Both paths were private test directories. This is a reduced case. The completed release installs below honored their staging paths.

The same problem changes compiled code. Use `CFLAGS=-DVALUE=42 all` with this Makefile and an `app.c` that prints `VALUE`.

```make
all: app
app: CFLAGS=-DVALUE=7
app: app.c
	clang $(CFLAGS) app.c -o app
	./app > result
```

GNU printed `42`. All modes printed `7` at one and four jobs. `:=` and a `%.o: CFLAGS=…` pattern also lost command-line priority. With explicit `override`, all engines correctly chose `7`. The tested `+=` and `?=` controls respected the caller.

The [precedence check](../src/eval.cc#L418-L434) uses [only the current scope](../src/eval.cc#L1882-L1889) after [switching to the target](../src/eval.cc#L758-L786). [Vars::Peek](../src/var.cc#L490-L493) returns undefined when the local map has no entry. Check inherited protected origins before creating the local binding. Keep append isolation and explicit override semantics. Assert the value, `origin`, exported environment and actual installed path. Evidence includes `confirm/stage`, `language/cc4` and `finalcheck/origin`.

### 02 · Direct can delete an intermediate that existed before the build

```make
.INTERMEDIATE: a b
all: a
a b &: src
	cp src a
	cp src b
```

Start with `a` present, `src` newer and `b` absent. Run `all`. GNU kept the rebuilt `a` and removed the temporary `b`. Direct **removed `a` and left `b`**. Both Ninja paths kept both. Starting with neither file, all modes leaked `b`. These results held at one and four jobs. This contradicts the [cleanup guarantee](make-semantics.md#ordering-and-status).

[Direct takes the oldest grouped timestamp](../src/exec.cc#L459-L461), so one missing sibling can make an existing output look absent. [Completion](../src/exec.cc#L395-L406) records only the selected name for [unlinking](../src/exec.cc#L1551-L1555). [Ninja's ownership checks](../src/ninja.cc#L5329-L5363) also enumerate only the primary node. Record pre-build existence and cleanup eligibility per path, independently of the group age. Cover each possible existing sibling, reversed goal order, protected paths and explicit goals. Evidence includes `more/retention4` and `more/retain14`.

### 03 · Recursive builds lose missing or stale grouped outputs

```make
# Makefile
all:
	$(MAKE) -f child a
```

```make
# child
a b &: src
	cp src a
	cp src b
```

Create `src`. Build `all`, delete `b`, then build `all` twice. GNU recreated `b` immediately. All modes at four jobs returned 0 twice with `b` absent. With files ordered `b` (v1), `src` (v2), `a` (v2), the same paths left `b` at v1. This affects generators that write a source and a header together. Direct at one job recovered. Both Ninja parents still reproduced at one job. The deletion test gave the same outcome in five fresh runs per combination.

The child initially checks [all peers](../src/exec.cc#L459-L461). After acquiring [recursive ownership](../src/jobserver.cc#L384), it [replaces the result with a stat of the selected output](../src/exec.cc#L691-L706). Recheck the whole group while holding ownership and make the ownership identity consistent across sibling requests. Verify recovery and a subsequent no-op with concurrent submakes. Evidence includes `confirm/recgroup-4-0` and `probes/childstale4`.

### 04 · Parallel barriers allow work in the next dependency tree to start early

```make
all: prep .WAIT app
prep:
	sleep .2
	echo ready > ready
app: obj
	cp obj app
obj:
	if test -f ready; then echo new > obj; else echo stale > obj; fi
```

On an empty tree, GNU wrote `new`. At four jobs all modes returned success with `stale` in `app` in five out of five repeats each. One job gave `new`. Replacing the first line with `.NOTPARALLEL: all` and `all: prep app` reproduced the error at four jobs. A recipe that copied the required file instead failed visibly.

[AddWaitBarriers](../src/dep.cc#L8660-L8728) attaches an order-only dependency to `app`. Its producer `obj` remains runnable in parallel with `prep`. The implementation also mutates shared nodes. With `all: setup .WAIT a setup`, a delayed `setup` writing `ready` and `a` copying it, every Openmktr path failed at four jobs in five fresh runs. Direct diagnosed a circular dependency involving an internal barrier. Under `-k` with `all: a .WAIT b` and a failing `a`, GNU still ran independent `b` while Openmktr skipped it.

Enforce ordering when admitting the later branch for this prerequisite list. Distinguish “finished” from “succeeded” for keep-going. Test diamonds, repeated names, opposite orders on separate parents and the existing no-extra-rebuild guarantee. For affected projects, declare `ready` as a prerequisite of `obj` with a real producer. Evidence includes `confirm/nested-4-0`, `confirm/duplicate-4-0` and `more/nppeer4`.

### 05 · A repeated clean and rebuild can leave no product

```make
all: clean .WAIT app
.PHONY: clean
clean:
	rm -f app
app: src
	cp src app
```

Create only `src` and run `all` three times. GNU left `app` present every time. At four jobs all modes produced **present, absent, present** with three successful exits. Both Ninja paths also did so at one job. Serial Direct worked. Five repeats per combination agreed. A file existence check after the second invocation catches the failure.

This case has no nested producer race. [Direct samples timestamps when assembling the queue](../src/exec.cc#L1300-L1316) and [passes that snapshot to execution](../src/exec.cc#L1435-L1449). [Ninja receives order-only edges](../src/ninja.cc#L4763-L4800) and can decide that `app` is current before `clean` removes it. Revalidate after barriers in Direct. Split planning at destructive boundaries or diagnose unsupported sequences in generated mode. Until then, invoke `clean` and the real build goal separately. Evidence includes `confirm/cleanwait-4-0` and `increment/cleanwait1`.

### 06 · Generated recipes can skip the very input that made the group stale

```make
all: a b
a b &: src
	for i in $?; do cp $$i a; cp $$i b; done
```

Create `b` with `old`, then `src` and `a` with `new`. GNU and Direct expanded `$?` to `src` and updated `b`. Both Ninja paths expanded it to an empty list, returned 0 and left `b` at `old` at one and four jobs. Logging `$@:$?` in an unconditional copy recipe produced `a:src` versus `a:`. A missing `b` also yielded an empty list.

[Generated automatic variables](../src/command.cc#L4339-L4370) pass one lexical output to [the timestamp helper](../src/main.cc#L573-L617). Use the effective group age when computing newer prerequisites, preserving the selected name for `$@`. Also test `-o src all` with `all: out`, `out: src extra` and files ordered `out`, `src`, `extra`. GNU listed only `extra` in `$?`. All Openmktr modes listed `src extra`. Apply ignored-input semantics consistently during automatic variable expansion. Evidence includes `more/groupindirect4`, `more/groupage4` and `more/oldfile4`.

### 07 · A rebuilt configuration can be used one invocation late

```make
include cfg.mk
cfg.mk: input
	cp -p input cfg.mk
.PHONY: all
all:
	echo $(X) > out
```

Set up the two files on a filesystem that preserves nanoseconds.

```python
import os
from pathlib import Path

for name, value, offset in [("cfg.mk", "old", 0), ("input", "new", 1)]:
    Path(name).write_text(f"X={value}\n")
    t = 1_700_000_000_000_000_000 + offset
    os.utime(name, ns=(t, t))
    assert os.stat(name).st_mtime_ns == t
```

At one and four jobs, all modes updated `cfg.mk` to `X=new` but wrote `old` into `out` on the first successful invocation. The second wrote `new`. GNU used `new` immediately. A 1,000 ns gap worked in all cases. This is most relevant to generated or restored files with deliberately close timestamps.

The executor sees the nanosecond difference. The [include snapshot](../src/main.cc#L1852-L1856) and [restart check](../src/main.cc#L1892-L1904) use [floating-point seconds](../src/fileutil.cc#L510-L516), which collapse these two values. Use exact file stamps consistently, including the deferred include pass. Keep a control where a prerequisite runs but the included file stays unchanged. Evidence includes `increment/ns4-1` and `increment/ns4-1000`.

### 08 · An explicit dependency can suppress the implicit executable link

Use a one-line Makefile containing `app: extra.o`. Supply `app.c` with `extern int foo(void); int main(void) { return foo(); }` and `extra.c` with `int foo(void) { return 0; }`. Run `app` twice. GNU compiled `extra.o` and linked `app.c` with that object. All modes returned 0 twice with only `extra.o`. The C++ variant with `app.cpp` and `extra.cpp` had the same missing executable.

[The built-in link fallback](../src/dep.cc#L5124-L5186) requires the same-stem source or object to be named if an explicit merger exists. A recipe-less rule can then succeed as an alias. Search for an applicable same-stem link rule even with extra prerequisites. Retain explicit dependencies, user pattern priority, empty recipes, cancellations and `-r`. Test by executing the result. An explicit link recipe avoids the ambiguity. Evidence includes `increment/implicit` and `finalcheck/implicit2`.

### 09 · A missing required phony include silently supplies empty values

```make
include config.mk
.PHONY: config.mk
config.mk:
	echo NAME=ok > config.mk
all:
	@echo $(NAME) > out
```

Run `all` without `config.mk`. GNU exited 2 before running the goal. All modes created the include, wrote an empty value and returned 0. With `-include` the GNU run skipped the missing phony input, while Openmktr still created it. [Rule discovery](../src/main.cc#L1739-L1767) erases the unresolved entry and can dispatch the recipe, then [restart detection](../src/main.cc#L1897-L1904) excludes phony names. Handle the phony exception before scheduling and retain required versus optional state. Use a real generated file with explicit inputs for configuration. Evidence includes `more/header4` and `finalcheck/phonyopt`.

### 10 · Literal checkout paths and command-line goals are parsed as Make text

Run a recipe containing `@printf '%s' '$(CURDIR)' > out` in a directory ending in `#clone`, then one ending in `$clone`. GNU preserved each path. All modes truncated the first at `#` and dropped `$c` from the second. The quoting isolates the Make expansion from shell interpolation. A literal second goal `'foo$x'` declared with `foo$$x: ;` became `foo` in `MAKECMDGOALS`.

[Bootstrap construction](../src/main.cc#L943-L967) interpolates raw values into a Makefile and parses it. Bind process-derived values literally with their intended flavor and origin. Test physical paths, `-C` and recursive invocations. A derived output directory can otherwise point somewhere unintended. Evidence includes `probes/dquote`, `probes/ddollar` and `language/dollars4`.

### 11 · Multi-output pattern rules drop prerequisites declared on the second output

```make
all: data.c data.h
data.h: meta
meta:
	echo built > meta
%.c %.h: %.spec
	if test -f meta; then echo new > data.c; else echo stale > data.c; fi
	cp data.c data.h
```

With just `data.spec` present, GNU built `meta` and wrote `new` twice. All modes wrote `stale` to both outputs without building `meta`. Replacing `meta` with an unbuildable input made GNU fail while Openmktr still succeeded. Both cases reproduced at one and four jobs. The explicit `data.c data.h &: data.spec` control handled both correctly.

[Implicit selection](../src/dep.cc#L4803-L4824) marks peers resolved by the same node. The later [peer prerequisite merge](../src/dep.cc#L9233-L9254) is gated on explicit grouping. Apply that ordering and freshness logic to implicit peer outputs too. Verify both trigger orders, missing prerequisites and the triggering target's automatic variables. Evidence includes `resolution/sibling4`, `resolution/patternmiss4` and `resolution/groupmiss4`.

### 12 · Secondary expansion loses dependencies whose names use the pattern stem

```make
.SECONDEXPANSION:
all: image.bin
image.%: $$(%_DATA) $$(%_CODE) fixed
	echo $^ > result
image.bin: bin_DATA := data
%.bin: bin_CODE := code
fixed data code:
	echo made > $@
```

GNU built `data`, `code` and `fixed`. All modes built only `fixed` and reported that sole input in `result` at both job counts. Using simple variable names without `%` restored the full list. [Implicit selection](../src/dep.cc#L4649-L4667) skips deferred inputs and [secondary expansion](../src/dep.cc#L8561-L8583) evaluates names before applying the stem to the resulting paths. Substitute the stem inside deferred names before lookup. Test candidate rejection and order-only inputs as well. Evidence includes `resolution/secondary4` and `resolution/secondary24`.

### 13 · VPATH can select a fallback instead of the project's named generator

```make
VPATH = generated
all: config.inc
	cat $< > result
%.inc:
	echo fallback > $@
generated/config.inc:
	echo project > $@
```

Create the `generated` directory without `config.inc`. GNU used the explicit generator and wrote `project` to `result`. All modes chose the generic recipe, created a local `config.inc` and wrote `fallback`. [VPATH lookup](../src/eval.cc#L1499-L1535) checks filesystem existence. [Provider selection](../src/dep.cc#L8867-L8884) can miss a declared but still unbuilt target. Include matching declared targets in the lookup before choosing a generic local rule. Test both missing and already-built providers. Evidence includes `resolution/vpath1` and `resolution/vpath4`.

## Release builds, installation and developer tooling

### 14 · Stock GNU sed and GNU grep need maintainer tools in managed Ninja

In fresh, unmodified sed 4.9 and grep 3.11 trees, run `./configure --prefix=/usr --disable-nls` followed by `omktr --ninja -j4 all`. Managed Ninja tried to rebuild sed's `config_h.in` and grep's `config.hin` with missing `autoheader`. The recipe failed with 127 and Openmktr exited 2. Direct and GNU built both releases without that tool. `--check-compat all` reported no known blockers after checking 272 and 248 nodes respectively. Its output explicitly excludes dynamic expansions and child builds.

[The Automake reuse rule](../src/ninja.cc#L3097-L3111) recognizes `config.h.in` and `config.in`. Extend recognition using the configured template relationship and retain prerequisite freshness checks. Test both shipped variants and a genuinely newer generator input. On clean copies, using `--ninja -j4 --adopt-current` for `all` twice and for a staged `install` worked. The installed tools performed substitution and numbered a matching line. This flag changes trust in existing outputs, so use a clean, trusted release or Direct. The [README](../README.md#L228-L236) already describes the general limitation.

### 15 · Changing only the staging directory rebuilds entire object sets

The normal managed `install` after a build rewrote 288 tracked FFmpeg files, eight lzip files and two gzip files. GNU and Direct rewrote zero on those installs. A second install in the same location rewrote zero in all three engines. I then isolated the variable from the goal using newly configured managed trees.

```sh
omktr --ninja -j4 --trace all
omktr --ninja -j4 --trace all
omktr --ninja -j4 --trace DESTDIR=/work/unused all
omktr --ninja -j4 --trace DESTDIR=/work/unused all
omktr --ninja -j4 --trace all
```

| Release | Tracked | Plain repeat | Add DESTDIR | Repeat with it | Remove it | Hash changes among rewrites |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| FFmpeg 7.1.1 | 288 | 0 | 288 | 0 | 288 | 0 |
| lzip 1.24.1 | 8 | 0 | 8 | 0 | 8 | 0 |
| GNU gzip 1.13 | 66 | 0 | 2 | 0 | 2 | 0 |

Counts use nanosecond mtimes for existing `.o`, `.lo` and `.a` files. SHA-256 confirmed identical bytes. Two read-only compilation database probes between the plain repeat and first switch changed no tracked file. The traces show changed command lines for FFmpeg configuration and object recipes, a regenerated lzip `Makefile`, and gzip regenerating version inputs before `version.o` and `libver.a`. This is a cost issue. No runtime defect was evident in the checks below.

[StageIndependent](../src/command.cc#L4056-L4127) conservatively recognizes a limited set of commands. Shell prefixes, generated inputs and [exported environment identity](../src/ninja.cc#L3034-L3069) can keep the staging path in the build decision. Improve recognition of demonstrably independent recipes and preserve timestamps for byte-identical generated inputs where safe. Keep negative tests for wrappers reading `DESTDIR`, actual flag changes and changing generated content. Evidence includes `staging.json` and the three `*-log2/dest` traces.

### 16 · Compilation databases can be empty or incomplete after a working build

Run `omktr --compdb=- --compdb-recursive all` on the built tree with the build's variable assignments and goal. The table below reports Openmktr's own coverage counters. Its denominator includes suspected actions and can miss recursive work. It is unsuitable as a count of source files.

| Observed result | Projects and reported coverage |
| --- | --- |
| No resolved action, status 2 | FFmpeg 0/302, sed 0/139, gzip 0/13, grep 0/3, tar 0/3, diffutils 0/1 |
| Partial, status 0 | GNU Hello 48/295, GNU Make 30/122, bzip2 9/10 |
| Full by this counter | Lua 34/34, zlib 19/19, lzip 8/8, SQLite 1/1 |

On fresh built FFmpeg and gzip trees, adding `V=1` to inspection raised coverage to 260/302 and 12/13 respectively. [Compiler extraction](../src/inspection.cc#L963-L1016) handles a particular Git prefix and a specific Automake depfile command. [Recursive inspection](../src/inspection.cc#L1085-L1108) also has limits. Add examples for the actual quiet prefixes, recursive shell loops and dependency moves. Retain conservative refusal to execute shell fragments for discovery. Use [`--strict-coverage`](build-tools.md#L220) when missing entries should fail automation.

### 17 · Managed inspection creates directories and previews can overpredict

Build `all: stage/bin/out` with `stage/bin/out: input` and recipe `mkdir -p stage/bin; cp $< $@`. Remove the private `stage` directory. `omktr --ninja -n all` left it absent. `omktr --ninja --why --json all` then recreated `stage/bin` without the file. [Explanation](../src/inspection.cc#L1235-L1247) invokes `ninja -n -d explain` on a current graph. Use a side-effect-free query path or omit that explanation when parent creation is possible.

Separately, build `all: main.o` with `main.o: main.c` and `clang -c main.c -o main.o`. The next real managed invocation reported no work. The managed preview printed a compilation. The following real invocation still reported no work. [Managed preview deliberately uses Direct](../src/main.cc#L2925-L2935), which can lack [a matching compiler record](../src/recursive_cache.cc#L688-L697). Document the potential false positive in the preview or share valid evidence between modes. Evidence includes `increment/whyfile` and `increment/preview`.

### 18 · Two optional integration jobs failed on compile reuse

The reviewed commit's [portable build and sanitizer jobs](https://github.com/RihardsPaps/Openmktr/actions/runs/52161277622) and [release workflow](https://github.com/RihardsPaps/Openmktr/actions/runs/52161277610) passed. The [optional workflow](https://github.com/RihardsPaps/Openmktr/actions/runs/52161277664) failed in [Gentoo](https://github.com/RihardsPaps/Openmktr/actions/runs/52161277664/job/161294550471) and [Portage](https://github.com/RihardsPaps/Openmktr/actions/runs/52161277664/job/161294550832). Alpine Kbuild passed. ARM64 and the GNU reference job were skipped.

[The failing test](../tests/portage.py#L211-L236) checks `main.o` and `app` mtimes across compile, test and install. The test program printed the correct `1` but both times changed by line 233. The Portage artifact shows the failure in `src_test` before installation. This is a reuse failure on that path, distinct from the packed workspace restore check.

The normal Chimera test file passed with two skips. In a disposable container, putting `/usr/lib/llvm23/bin` first on `PATH` and hiding only the container's `/usr/bin/clang` symlink reproduced the assertion. [UsesSystemTool](../src/ninja.cc#L341-L385) requires `/usr/bin/<tool>` to exist before comparing tool identities. [Writing](../src/recursive_cache.cc#L501-L520) and [reading](../src/recursive_cache.cc#L690-L697) a cross-phase record depend on the staging independence check. This establishes a local trigger. The exact compiler layout on the failed runners remains unconfirmed. Record the resolved tool path, identity and reuse rejection reason on CI. Test a system LLVM profile alongside a wrapper that reads staging variables before broadening trust.

### 19 · One snapshot intermittently fails on diagnostic spacing

The first complete run matched 859/860. `deprecated_export.mk:test:ninja` produced identical status and files but moved a shell diagnostic relative to two blank lines. One of 20 focused reruns showed the same mismatch. The next complete run matched 860/860 with zero quarantined crashes. [The runner](../tests/regression.py#L79-L88) merges stdout and stderr, and [the fixture](../testcase/deprecated_export.mk#L15-L19) emits both. Assert the messages and expected blank output without depending on cross-stream interleaving, or serialize those writes in the fixture. No snapshots were re-recorded.

## Further compatibility gaps

The project documents [a subset of GNU Make](../README.md#L261-L274). These are additional migration risks. Some are unsupported syntax, others change results without warning. Unless a mode is specified, the recorded difference affected all modes. The record names refer to independent small cases in the evidence.

| Case | GNU Make 4.4.1 and Openmktr behavior | Implementation and likely next step |
| --- | --- | --- |
| Custom archive recipe, `more/archive4` | With `lib.a(a.o): a.o` and `ar rcs "$@" $<`, GNU wrote `lib.a`. Openmktr succeeded and wrote a literal `lib.a(a.o)`. `$%` was right, `$*` was empty. | [`$@`](../src/command.cc#L4219-L4223) uses the whole name while [`$%`](../src/command.cc#L4442-L4454) extracts the member. Split names consistently. The [suggestion to use explicit rules](make-semantics.md#L44-L47) needs this caveat. |
| Archive member list, `finalcheck/archgroup` | `lib.a: lib.a(a.o b.o)` worked in serial GNU and failed in Openmktr. | [Archive lowering](../src/dep.cc#L8912-L8933) covers separately spelled members. Expand the list before coalescing writes. |
| Cancelled pattern, `more/patterncancel4` | With `%.o: %.c` and no recipe, GNU rejected `x.o` with only `x.c` present. Openmktr still compiled it. | [Cancellation](../src/dep.cc#L509-L525) skips rules with inputs. Match the entire signature against the built-in rule. |
| Terminal pattern, `resolution/dcolon4` | With `%.z:: %.x`, `%.x: ;`, `other: config.x` and an existing `config.z`, GNU rejected the missing `config.x`. Openmktr ran the recipe and overwrote `config.z`. | [Recursive candidate testing](../src/dep.cc#L4638-L4672) needs to honor terminal rules. Test explicitly buildable versus implicitly buildable inputs. |
| Missing built-ins, `probes/suff` and `more/autolibs4` | GNU built `a.o` from `a.S` and resolved `all: -lm` to `/lib/libm.a` in this image. Openmktr rejected both. | [Built-in variables and rules](../src/main.cc#L890-L942) have different coverage. Document the gap or add explicit assembly and library-search handling. |
| Default recipe, `more/defaultmiss4` | In `.DEFAULT:`, `cp originals/$< "$@"` copied `originals/copy` for goal `copy` in GNU. Openmktr left `$<` empty and failed. | [Default dispatch](../src/dep.cc#L8882-L8895) needs a special [first prerequisite](../src/command.cc#L4293-L4300) value. |
| Wildcards in targets, `language/wild4` | With existing `a.one`, `a.two`, both phony, `a.*:` and a recipe writing `built`, GNU updated both. Openmktr returned 0 and left both unchanged. | [Target parsing](../src/eval.cc#L618-L666) lacks the [input glob expansion](../src/rule.cc#L155-L179). Preserve the unmatched literal and escaping rules. |
| Exported version, `language/export4` | `REV = $(shell echo abc)` and `export VERSION = $(REV)` followed by `echo $(REV):$$VERSION` gave `abc:abc` in GNU. Openmktr flagged a recursive `REV`. Directly exporting `REV` worked. | [Shell setup](../src/func.cc#L799-L813) expands [exported values](../src/command.cc#L4590-L4615). Cover indirect re-entry through a second name while keeping genuine cycle diagnostics. |
| Computed assignment, `finalcheck/variable` | After `all: ARCH=arm` and `all: BIN_$(ARCH)=cross`, GNU set `BIN_arm`. Openmktr set `BIN_`. | [The left side is expanded](../src/eval.cc#L876-L885) before the [target scope is active](../src/eval.cc#L742-L770). Check earlier local names during expansion. |
| Overlapping patterns, `language/patmulti4` | `a%: FLAGS=foo`, `%b: FLAGS ?= fallback`, `%b: FLAGS += bar` gave `foo bar` for `ab` in GNU and `fallback bar` in Openmktr. | [Pattern merging](../src/dep.cc#L4919-L4945) should check the effective inherited binding when resolving a conditional followed by an append. |
| Adding dependencies during execution, `language/evaldeps4` | A recipe containing `$(eval all: extra)` was rejected by GNU. Openmktr continued, printed success and skipped `extra`. | [Rule evaluation](../src/eval.cc#L876-L1008) should reject late dependency mutations that cannot reach the running graph. Keep supported recipe-time variable assignments. |
| Mixed prerequisite order, `language/order1` | `app: \| setup` followed by `app: source` ran setup first under serial GNU. Openmktr tried to copy the setup product too early. | [Serial scheduling](../src/exec.cc#L573-L597) groups normal inputs ahead of order-only inputs. Preserve declaration order at one job. A real dependency is required for portable parallel use. |
| Forced query line, `probes/forcedq` | For `+echo ran > out`, GNU `-q all` ran the line and returned 0. Direct left the file absent and returned 1. | [Query handling](../src/exec.cc#L868-L891) treats ordinary forced commands as pending. Document this safety difference before considering any change that would execute more commands. |

### Function expansion

These examples were evaluated in recipes at one and four jobs. Empty expansions can silently remove flags, select incorrect files or drop commands. Openmktr's [4.2.1 banner](../README.md#L250-L254) is for configure compatibility. The last two rows compare newer GNU functionality that has an implementation in this checkout.

| Expression | GNU | Openmktr | Source |
| --- | --- | --- | --- |
| `$(call notdir,dir/foo.c dir/bar.c)` and `$(call origin,X)` with `X=file` | `foo.c bar.c` and `file` | Both empty | [Call resolves a variable](../src/func.cc#L881-L901) |
| `$(foreach item ,apple pear,[$(item)])` | `[apple] [pear]` | `[] []` | [Untrimmed loop name](../src/func.cc#L950-L975) |
| `$(word 1  ,hello world)` | `hello` | Error | [Numeric parser trims only the left side](../src/func.cc#L256-L276) |
| `$(word 4294967297,one two)` | Empty | `one` | [Conversion from long to int](../src/func.cc#L256-L268) |
| `$(suffix obj.v1/app src/test.c)` | `.c` | `.v1/app .c` | [Extension search ignores the last slash](../src/strutil.cc#L356-L372) |
| `$(filter foo\%bar,foo%bar fooXbar)` | `foo%bar` | Empty | [Literal and pattern handling](../src/func.cc#L205-L235) |
| `$(intcmp 3,3)` and `$(intcmp 4,3,lt,ge)` | `3` and `ge` | Both empty | [Missing default arms](../src/func.cc#L1025-L1049) |
| `$(let x y,foo bar    baz  ,[$(y)])` | Preserved interior and trailing spaces in `y` | `[bar baz]` | [Remainder rebuilt word by word](../src/func.cc#L977-L1011) |

Use the literal whitespace in `language.py` when turning these into tests. HTML renderers may collapse repeated spaces.

## Evidence from unmodified releases

Each row used separate source copies for GNU Make, Direct and managed Ninja. The tracked count is the number of `.o`, `.lo` and `.a` files just after the first build. The touch count is the number of existing tracked files whose mtime changed after touching the named source. Stage counts cover regular files and symlinks excluding directories. Sed and grep counts use GNU and Direct only. Their alternate managed trials covered build, repeat, install and application checks separately.

| Release | Build, repeat and source touch | Stage | Package tests and application checks |
| --- | --- | ---: | --- |
| [Lua 5.4.8](https://www.lua.org/ftp/lua-5.4.8.tar.gz) | 35 tracked, 2 changed for `src/lapi.c` | 10 | Recursive `linux` and `test`. Installed interpreter printed 42. |
| [bzip2 1.0.8](https://sourceware.org/pub/bzip2/bzip2-1.0.8.tar.gz) | 10 tracked, 2 changed for `blocksort.c` | 21 | `check` and staged compression and decompression. |
| [zlib 1.3.1](https://zlib.net/fossils/zlib-1.3.1.tar.gz) | 20 tracked, 2 changed for `adler32.c` | 5 | `test`, build-tree example and a new Clang client that compressed and restored bytes using the staged header and static archive. |
| [GNU Hello 2.12.1](https://ftp.gnu.org/gnu/hello/hello-2.12.1.tar.gz) | 49 tracked, 1 changed for `src/hello.c` | 3 | `check` reported 6 passes and 1 skip. Staged greeting matched. |
| [lzip 1.24.1](https://download.savannah.gnu.org/releases/lzip/lzip-1.24.1.tar.gz) | 8 tracked, 1 changed for `main.cc` | 3 | C++ build, `check` and staged compression round trip. |
| [GNU gzip 1.13](https://ftp.gnu.org/gnu/gzip/gzip-1.13.tar.xz) | 66 tracked, 1 changed for `gzip.c` | 24 | `check` skipped all 28. Staged compression round trip passed. |
| [GNU sed 4.9](https://ftp.gnu.org/gnu/sed/sed-4.9.tar.xz) | 86 tracked, 1 changed for `sed/sed.c` | 3 | `check` reported 145 passes, 47 skips and another 68 skips. Staged substitution returned `OPENmktr`. See 14. |
| [GNU grep 3.11](https://ftp.gnu.org/gnu/grep/grep-3.11.tar.xz) | 124 tracked, 1 changed for `src/grep.c` | 5 | `check` reported 173 passes, 53 skips and another 127 skips. Staged search returned `1:openmktr`. See 14. |
| [GNU diffutils 3.10](https://ftp.gnu.org/gnu/diffutils/diffutils-3.10.tar.xz) | 130 tracked, 1 changed for `src/diff.c` | 9 | With Perl, `check` reported 166 passes, 49 skips and another 25 skips. Installed `diff` returned 0 for equal files and 1 with the expected unified diff for changes. |
| [GNU tar 1.35](https://ftp.gnu.org/gnu/tar/tar-1.35.tar.gz) | 206 tracked, 1 changed for `src/tar.c` | 8 | Created an archive with the installed tool and compared the extracted Makefile byte for byte. |
| [SQLite 3.50.4](https://www.sqlite.org/2025/sqlite-autoconf-3500400.tar.gz) | 2 tracked, 0 changed for `shell.c`. The shell compiles directly. | 6 | Staged CLI ran SQL in memory, persisted a row, reopened the database and returned `42` and `ok` from the sum and integrity check. |
| [GNU Make 4.4.1](https://ftp.gnu.org/gnu/make/make-4.4.1.tar.gz) | 35 tracked, 1 changed for `src/main.c` | 7 | The staged program reported 4.4.1 and built a goal from a Makefile on stdin. Separate upstream comparison below. |
| [FFmpeg 7.1.1](https://www.ffmpeg.org/releases/ffmpeg-7.1.1.tar.xz) | 288 tracked, 1 changed for `fftools/ffmpeg.c` | 186 | Minimal multimedia build. Staged `ffprobe` reported 7.1.1. All three `ffmpeg` binaries produced matching checksums for four generated RGB frames. |

### What the lifecycle checks establish

* The first unchanged repeat rewrote no existing tracked file in the completed trials. A source touch updated the same tracked paths as GNU. Deleting a rebuilt object and rebuilding restored it wherever there was a separate object to delete. This checks build work and existence. A source touch does not exercise changed source semantics.
* Every completed `-n install` left the staging tree absent. Completed installs had the same file and symlink path sets as GNU. Reinstallation preserved the manifest including regular file hashes and link targets in each tree. Cross-directory binary identity, permissions and ownership were outside these assertions.
* Staged `uninstall` left no files or links on zlib, Hello, lzip, gzip, sed, grep, diffutils, tar and GNU Make in the completed trials. Empty directories could remain. `clean` removed each checked main product. The alternate sed and grep runs stopped after application verification.
* The first diffutils builds and checks worked. Touching `src/diff.c` triggered bundled `help2man` and failed under **every** engine without `/usr/bin/perl`. Fresh runs with Perl 5.44 completed. FFmpeg's original stdout test failed under all engines because only the file protocol was enabled. Writing `framemd5` to a regular file worked for all three. The evidence preserves both initial failures.
* A copy of an already managed tree at a different absolute path can hit [the generation ownership guard](../src/generation.cc#L3190) for `.openmktr/ninja/build.ninja`. This happened in separate lzip, gzip and FFmpeg controls. I used freshly configured trees at their final paths for finding 15. Keep generated state local to the original build directory.
* With a simple Clang compilation lacking a declared header edge, a normal header edit was detected in all Openmktr paths. Restoring the header's exact old mtime along with a content change left GNU and both Ninja paths using the old program. Direct detected the change in this case. Treat this as a timestamp limit and declare inputs. In another control all Openmktr paths rebuilt a two-source compiler command after a flag change.

### Environment and reproduction

The reviewed binary came from a clean Git archive on the authorized NAS. I used the existing `openmktr-test` Chimera image, Clang 23.1.8, musl 1.2.6, libc++, Ninja 1.13.2 and Python 3.15.3. The application runs used unprivileged processes in network-disabled, resource-limited containers. All destinations were disposable. No release sources were patched. Extraction baselines were checked after the runs. Configure and build tools rewrote zlib's `Makefile` and `zconf.h`, sed's `doc/sed.1` and diffutils' `man/diff.1` in working copies.

The baseline environment was `LC_ALL=C CC=clang CXX=clang++ CFLAGS=-O0 CXXFLAGS=-O0`. Each tree had the selected executable as `MAKE` and a matching `make` link first on `PATH`. Makefiles could override environment defaults. The usual goal was `-j4 all`. GNU Make was an external comparison tool. No dependency was added to the project.

* The GNU packages used `./configure --prefix=/usr --disable-nls`. GNU Make also used `--without-guile`. zlib used `--prefix=/usr`. lzip added `CXX=clang++ CXXFLAGS=-O0` to that prefix. SQLite added `--disable-shared --disable-readline`.
* Lua used `CC=clang MYCFLAGS=-O0 linux` and `INSTALL_TOP`. bzip2 used `CC=clang all` and `PREFIX`. Other staged installs set `DESTDIR` to a private absolute directory.
* FFmpeg used the configuration below. Its application check used `-f lavfi -i testsrc=size=32x32:rate=4 -frames:v 4 -f framemd5 frames.txt`.

```sh
./configure --prefix=/usr --cc=clang --disable-autodetect --disable-doc \
  --disable-debug --disable-optimizations --disable-everything \
  --enable-filter=testsrc --enable-indev=lavfi --enable-encoder=rawvideo \
  --enable-decoder=wrapped_avframe --enable-muxer=framemd5 --enable-protocol=file
```

### Project tests and GNU's own harness

I built `omktr tests` with `ninja -f build.ninja -j4`. Nine C++ test executables passed. Twelve Python suites ran **517 passing tests** across version generation, correctness, GNU workflows, reliability, tools, incremental builds, compatibility regressions, semantics, exports, shell regeneration, workspaces and Ninja jobserver behavior. The separate Portage file ran 16 tests with two skips. The dump smoke test passed. See 19 for both full snapshot outcomes.

The [external incremental gate](../validation/incremental/gate.py) passed at one and four jobs. Each setting covered 39 comparison cases with repeated schedules and 27 incremental scenarios across explicit inputs, depfiles and recursive builds. It reported no excess-work failures in those fixtures.

I also ran the unmodified GNU Make 4.4.1 Perl harness against the reference and Direct. I selected 30 feature scripts and 30 function scripts, excluding Guile. The reference passed **682 of 682**. For Direct the harness counted **274 passes and 390 mismatches in 664 tests**, with mismatches across 32 categories. Archives was marked inapplicable. The harness adapts to reported features and capabilities, so the denominators differ. It was run with each tool's default scheduling. The Ninja backends were compared separately on reduced tests.

These totals measure how often the harness accepted the exact results. They include differences in quotes, message wording, command order and unsupported features. I also counted 39 log entries expecting success that got exit 2, and 12 expecting exit 2 that got success. Those counts use Perl wait status 512 for exit 2. They are a triage aid. Multiple failures can share one cause. The smaller reproductions above compare exit codes, output contents and file existence directly.

I replayed all 268 focused records from the packaged scripts, including controls and repeated schedules. I compared exit codes and captured file results after normalizing temporary path prefixes and timestamp values. Three records varied between runs. The order of independent parallel writes varied, a shell printed a different PID and one parallel GNU reference archive lost a member. The archive list comparison in this review therefore uses one job. All other records matched on those measures.

### Scope and next checks

I followed parsing and evaluation, dependency and pattern resolution, Direct execution, recursive ownership, automatic variables, generated recipes, inspection, regeneration, incremental reuse and packaging. The results apply to this revision, architecture, toolchain, releases and feature selections. I did not run every upstream test, the entire distribution campaign, privileged Gentoo installs, ARM64 or a separate local sanitizer build. CI results are identified separately in 18. This workflow review does not certify every source line or every Make dialect.

For regression coverage, add focused cases to [GNU workflows](../tests/gnu_workflows.py) and [semantics compatibility](../tests/semantics_compat.py) with fixed expected products. Run serial and parallel, twice where applicable. Check path sets, retained files, exit status and program output. Preserve independent reference comparisons outside the portable gate. The accompanying `Openmktr-evidence-6713f1e.zip` contains the small test inputs, release URLs, commands, observed hashes, logs and replay scripts. No fixes, snapshot updates or changes to third-party releases accompany this report.
