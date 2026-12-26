> FORK MODIFICATION NOTICE (2026)
> Clarify first use, managed output protection and Ninja timestamp adoption.
> Describe the PR checks and full validation on main.
> Document build reliability, comparison, editor and workspace controls.
> Documented GNU switch changes, the static archive and build inspection.
> Documented individual feature switches and adaptive recursive import.
> Documented automatic CPU parallelism and default linking of available LLVM C++ archives.
> Documented an optional profile-guided build and its training workload.
> Documented shared job limits for direct recursive builds.
> Documented checked VPATH provider regeneration and stamp migration.
> Documented opt-in dependency graph reuse and its verification limits.
> Reconciled current usage, Portage manager interfaces and measured performance.
> Locked current distribution dependencies and added selectable Zstandard workspace packing.
> Fixed reuse of inherited recursive recipe reservations.
> Added configurable graph optimizations, content-preserving output generation and monitoring.
> Added an opt-in Gentoo overlay, Portage adapter, and load-average limits.
> Added automatic Ninja build usage, locking, and generated-file safety guidance.
> Added conservative recursive no-op caching and shared Ninja recipe limits.
> Added optional compatibility lanes and phase/end-to-end benchmark guidance.
> Changed by the Openmktr fork, maintained by Rihards Paps and
> Haralds Paps. Rewritten and expanded the fork's overview, build instructions,
> usage examples, architecture, compatibility guidance, troubleshooting,
> and versioned release documentation.
> Upstream material retains its Apache-2.0 terms. Fork modifications are
> covered by Mozilla Public License 2.0; see docs/LICENSING.md and NOTICE
> at the repository root. Original notices below remain applicable.

# Openmktr

**Read Makefiles. Build targets in parallel. Generate Ninja graphs.**

Openmktr (Open Make Translator) is a C++17 fork of
[Google Kati](https://github.com/google/kati).
Its `omktr` executable parses and evaluates Makefiles, resolves dependencies,
and either runs recipes directly or writes a build graph for Ninja to execute.
Both workflows start with your existing Makefile.
Openmktr extends its Kati starting point with parallel recipe scheduling:
independent steps can run concurrently while dependencies preserve the
required order. Both direct execution and generated Ninja builds can use this
parallelism.

The supported platform is **Linux with musl or glibc**, using Clang/LLVM and libc++.
[Chimera Linux](https://chimera-linux.org/about/) is the reference build and
test environment. The source has also been built in Alpine's musl/BusyBox
environment and Gentoo linux. Openmktr does not depend on Chimera-specific utility interfaces;
equivalent POSIX tools, including BusyBox, Toybox, or BSD-derived
implementations, can provide the basic system commands. The full snapshot suite
remains tied to the reference environment. Optional manually dispatched
[compatibility lanes](validation/compatibility/README.md) exercise Alpine/musl
and Gentoo/glibc, including Ninja >= 1.13.2 jobserver behavior; their coverage
does not replace the reference gate.

| Capability | What you can do |
| --- | --- |
| Direct execution | Build requested Makefile targets with parallel recipe scheduling. |
| Ninja generation | Turn evaluated Makefile rules into a Ninja graph and generated launcher. |
| Regeneration checks | Reuse a generated graph when its recorded inputs remain current. |
| Persistent workspaces | Retain source paths, objects and Ninja state across prepared release directories; compress inactive workspaces. |
| Recursive builds | Run child Openmktr builds with shared job limits. |
| Gentoo package manager | Configure opt-in Portage integration through a graphical, terminal or scripted interface. |
| GNU-free project toolchain | Build, test, and run Openmktr with LLVM, musl, libc++, Ninja, Python, and POSIX shell tools. |

Openmktr is an actively developed Makefile translator, with direct and Ninja
build modes, working toward broad compatibility across Makefile-driven
projects. It has completed verified builds across dozens of projects and
components, while support continues to grow and compatibility can depend on the
Makefile and build mode. See [compatibility and scope](#compatibility-and-scope)
and the [verified build results](validation/PROGRESS.md) for tested
configurations and current limits.

## Contents

- [Build Openmktr](#build-openmktr)
- [Try it in five steps](#try-it-in-five-steps)
- [Choose a build mode](#choose-a-build-mode)
- [Everyday usage](#everyday-usage)
- [How it works](#how-it-works)
- [Compatibility and scope](#compatibility-and-scope)
- [Validation and performance](#validation-and-performance)
- [Troubleshooting](#troubleshooting)
- [Contributing and documentation](#contributing-and-documentation)
- [Maintainers, credits, and licensing](#maintainers-credits-and-licensing)

## Build Openmktr

### Versioned releases

The release workflow packages versioned source ZIPs, Linux x86_64 static and
musl archives, and SHA-256 checksums for
[GitHub Releases](https://github.com/RihardsPaps/Openmktr/releases).
Binary archives include licenses, notices, and a link to their corresponding
source. Choose the static archive for a standalone executable. The dynamically
linked archive requires musl and the listed shared libraries. After checking
the digest, extract the archive and enter its directory. Try
`./bin/omktr --version` first. To use it for this shell session, run
`export PATH="$PWD/bin:$PATH"` before changing directories.

For a local installation, run `sh install.sh "$HOME/.local"`. To keep multiple
versions, choose `sh install.sh --versioned "$HOME/.local"` from the first
install. Add the commands to your path with `export PATH="$HOME/.local/bin:$PATH"`.
Run `ninja --version` before using `omktr build` or the generated launcher.
These workflows require Ninja 1.13.2 or newer.
See [installation, editor integration and migration](docs/build-tools.md).
Consult `README.txt` and `runtime-dependencies.txt` inside the archive.
Other platforms remain best effort.

Release packaging and qualification are defined in the [release workflow](.github/workflows/release.yml).

### Build requirements

Openmktr's own build needs Clang/LLVM with LLD, libc++, Ninja 1.13.2+, Python 3, a
POSIX shell, and basic system utilities. Package names vary by distribution;
no Chimera-specific utility package or GNU userland is required.

On Chimera Linux, install the toolchain packages and build from the repository
root:

```sh
apk add clang ninja python llvm23-runtimes-devel-static
ninja omktr
./omktr --version
```

Installing packages requires the appropriate system privileges. The executable
is written to `./omktr`; intermediate build files go into `out/`.

On other systems, install equivalent LLVM, libc++, Ninja, and Python packages
using that system's package manager. Existing POSIX-compatible system
utilities are sufficient; the `chimerautils` package is not a project
dependency.

The checked-in [build graph](build.ninja) uses C++17, Clang++, libc++, LLVM's
lld linker, and ThinLTO. Ninja's `deps = gcc` setting names a compiler depfile
format; it does not invoke GCC.

### LLVM runtime linking

The standard build embeds libc++ and libc++abi when Clang can link the matching
archives. This reduces startup work on short and recursive invocations at the
cost of a larger executable. On Chimera with LLVM 23 the archives come from
`llvm23-runtimes-devel-static`. Without them the build uses shared libraries.
Clang's `-static-libstdc++` option applies to the selected `-stdlib=libc++`
runtime. The system C library remains dynamic.

Use `ninja -f dynamic.ninja omktr` to require the shared C++ runtime or
`ninja -f local.ninja omktr` to require the archives. To recheck after installing
or updating the libraries, run `ninja -t clean omktr` followed by `ninja omktr`.

### Optional profile-guided build

From a fresh source directory in the reference Chimera environment, run
`sh tools/build_profile.sh` to build and test `out/profile/use/omktr`.
The script uses a synthetic library graph and the project's evaluation and
recursion tests for LLVM profile training. It runs the correctness suite
against the optimized binary and leaves the standard `./omktr` unchanged.

Use matching Clang, LLD and llvm-profdata releases with the LLVM profiling
runtime and the test dependencies in the [Dockerfile](Dockerfile). Set
`JOBS` to limit parallelism. The script uses all available CPUs by default
and refuses to overwrite an existing `out/profile` directory.

### Build and test in a container

With Docker available, run these commands from the repository root:

```sh
docker build -t openmktr-test .
docker run --rm openmktr-test
```

The [Dockerfile](Dockerfile) uses a pinned Chimera toolchain, builds `omktr` and the
C++ test binaries, checks for unwanted GNU dependencies, and runs the standard
suites when the container starts. Unit, version, correctness, compatibility,
and include-dump checks have also passed in Alpine with its BusyBox utilities.
The executable stays inside the image; this workflow does not install it on
the host.

See [dependency versions and upgrades](docs/dependencies.md) for the exact
reference package lock, CI action commits, current campaign inputs and upgrade
qualification policy.

Docker and the CI host are external infrastructure. The CI image runs in
Chimera; the independent Alpine run also built the source and passed the core
checks listed above.

## Try it in five steps

Run the five steps below in the same POSIX shell. Start in the repository
root after a source build. For an extracted archive, start inside the extracted
directory and use `omktr_binary="$PWD/bin/omktr"` as the first line instead.
After installation use `omktr_binary="$HOME/.local/bin/omktr"`. The temporary
directory protects your project's own build graph.

**1. Save the executable path and enter a temporary directory.**

```sh
omktr_binary="$(pwd)/omktr"
demo_dir="$(mktemp -d)"
cd "$demo_dir"
```

**2. Create a small Makefile.** The recipe line begins with a literal tab.

```sh
cat > Makefile <<'EOF'
.PHONY: all
all: hello.txt

hello.txt:
	printf 'hello from omktr\n' > $@
EOF
```

**3. Build the target directly.**

```sh
"$omktr_binary" -f Makefile -j4 all
cat hello.txt
```

The file contains `hello from omktr`.

**4. Keep the result and build it through Ninja.**

```sh
"$omktr_binary" build -j4 -f Makefile all
cat hello.txt
```

The first Ninja build runs the recipe and records which command produced the file.

**5. Run the build command again.**

```sh
"$omktr_binary" build -j4 -f Makefile all
```

Ninja should report that there is no work to do. The demo remains in
`$demo_dir` for inspection.

> **Legacy `--ninja` conversion writes `build.ninja` by default.** Run conversion examples in a
> disposable directory. Running them at this repository's root can overwrite
> the checked-in graph used to build Openmktr itself.

## Choose a build mode

| Behavior | Direct execution | Generated Ninja |
| --- | --- | --- |
| Invocation | `omktr -f Makefile -j4 all` | `omktr build -j4 -f Makefile all` (or the legacy two-step interface) |
| Makefile evaluation | Reads and evaluates Makefiles on each invocation. | Evaluates Makefiles when generating the graph. |
| Recipe scheduling | Openmktr schedules work under its job limit. | Ninja schedules the generated edges. |
| Exported variables | Captured at recipe boundaries. | Recorded during generation and restored by generated recipes. |
| Recursive builds | Child Openmktr processes read their own Makefiles. | Default can import eligible static child graphs on repeated builds. |
| Input changes | Handled on the next Openmktr invocation. | Checked automatically by `omktr build`; legacy launchers need an explicit regeneration check. |

Use direct execution to start evaluating an existing project, especially when
its dependencies can change while recipes run. Use Ninja generation when the
evaluated dependency graph suits your workflow and you want Ninja to schedule
subsequent builds.

### Keep a generated graph current

For everyday Ninja builds, use one command:

```sh
omktr build -j8 -f Makefile all MODE=release
```

Every invocation checks the existing regeneration stamp before launching Ninja.
Makefiles, includes, recorded environment inputs, wildcard results, shell
results, and generation arguments retain the existing invalidation checks.
The stamp persists generation arguments and relevant environment values;
repeat the desired targets and variable assignments on each invocation.
Changing `MODE=release` to `MODE=debug`, for example, regenerates the graph.
VPATH checks include earlier missing candidates and source-following links, so
changes that select a different provider regenerate the graph. Older stamp
formats regenerate once after upgrading, including when executable-identity
checks are explicitly ignored.
Standard-input Makefiles always regenerate. A failed generation stops the build.

This mode writes its graph, environment script, launcher, and stamp into
`.openmktr/` by default. `--ninja_dir DIR` overrides that directory; recipes
still run in the build working directory. Use a dedicated graph directory.
Managed generation refuses to replace unrelated graphs, scripts and regular
stamp files. `-jN` controls Ninja and recursive job limits;
`-n` requests a dry run and `-k` continues independent work after failures.
Question, touch, syntax-only, empty-graph, and stamp-dump modes are rejected.
Without an explicit `-j`, a valid inherited GNU-protocol FIFO lets Ninja control
its edges through that jobserver. Explicit job options override it. Recursive
Openmktr work retains its private reservation and load-limit controls.

Concurrent `omktr build` commands in the same build working directory wait on
`.openmktr.lock`, held from input validation through Ninja completion. The lock
is released automatically when the supervisor exits; leave its file in place.
Generation runs with the current invocation's environment before the launcher
loads the recorded recipe environment. The generated launcher remains an
execution-only tool; use `omktr build` for automatic validation. Avoid mixing
concurrent legacy generation or standalone Ninja invocations with this mode.

When switching from Direct, the first Ninja build normally rebuilds file
outputs without a recorded successful recipe. This prevents a recent file
built with different flags from looking current. For a trusted prebuilt tree
that relies on timestamps, add `--adopt-current` to `omktr build` or `omktr --ninja`.
Keep using the same option on subsequent calls. A recipe change still triggers
a rebuild. Use separate build directories when alternating configurations or
engines. If another tool overwrote outputs in an existing Ninja tree, use
`omktr build -B` to refresh them.

Advanced users can keep generation and execution as two separate steps. Before
a Ninja build, rerun the same generation command, including its targets and
variable assignments:

```sh
omktr --ninja --regen -j8 -f Makefile all MODE=release
sh ./ninja.sh -j2
```

`--regen` checks recorded inputs and command results, reusing the graph when
they are current. Standard-input Makefiles always regenerate. Ninja itself
does not re-evaluate Makefiles.

Use the generated `ninja.sh` launcher to load the recorded environment and
coordinate job limits with recursive Openmktr builds. Set runtime concurrency on
that launcher; its `-j` value is independent of the generation-time `-j` value.
For example, you can generate with `-j8` and build with `-j2`, or use a higher
Ninja job count than the one used for generation. Run the launcher from the same
working directory used for generation.

## Everyday usage

**Upgrading from earlier releases** — `-i` now runs recipes and ignores
failures. Use `-n` for a preview. A recursive `$(MAKE) build` invokes the
literal `build` goal. To select it from a terminal, run `omktr -- build`.

Direct execution and `omktr build` cap automatic parallelism by the CPU
affinity mask and visible Linux cgroup CPU quotas, rounding fractional jobs
up. The online CPU count is the fallback when affinity is unavailable. An explicit `-jN` overrides an inherited `MAKEFLAGS` job count,
which takes precedence over `KATI_JOBS`. Use `-j1` for serial execution.

Ordinary recipes print their expanded commands. Makefile
`@` prefixes and `-s` suppress them. Set `KATI_VERBOSE=0` to opt into compact
`BUILD` progress messages, or use `V=1` to print commands in that display mode.
Ninja retains its own progress display and launcher job controls.

Use `omktr workspace run --name PROJECT --source PREPARED_SOURCE` to retain a
version-independent build location. Repeat without `--source` for a hot
incremental build, or supply a new prepared release to synchronize changed
inputs. `omktr workspace pack --name PROJECT` compresses inactive source and
build state; the next run restores it automatically. These optional commands
require Python 3.14+ with `lzma` (and `compression.zstd` or distribution `zstd`
for Zstandard packing); see [persistent workspaces](docs/workspaces.md)
for configuration, dependency tracking and the opt-in Portage profile.

Gentoo users can install the live ebuild and opt selected packages into their
normal Portage lifecycle using the [local overlay and adapter](packaging/gentoo/README.md).
Direct execution is the default; experimental Ninja compilation is available
per package. Installing the tool does not activate any package automatically.

These examples assume `omktr` is on your `PATH` and you are in the project you
want to build. Otherwise, use the executable's absolute path.

```sh
# Build a named target with four jobs.
omktr -f Makefile -j4 all

# Validate or regenerate a Ninja graph and build in one command.
omktr build -j8 all MODE=release

# Supply a command-line variable assignment.
omktr -f Makefile -j4 all MODE=release

# Build in a different working directory.
omktr -C path/to/project -f Makefile -j4 all

# Inspect the recipes for a direct build.
omktr -n -f Makefile all

# Generate files in a separate directory, then run the launcher.
omktr --ninja --regen --ninja_dir .kati -f Makefile all
sh ./.kati/ninja.sh -j4
```

`--ninja_dir` changes where generated files are written. It does not change
the working directory for the build's recipes.

### Gentoo graphical and terminal manager

The Gentoo overlay includes a package configuration manager with GUI, TUI and
CLI interfaces. Enable the optional `gui`, `tui` and `policykit` USE flags
for Tkinter, curses and authentication when saving system changes:

```sh
omktr-manager gui
omktr-manager tui
omktr-manager packages --filter installed --search sys-libs --json
```

The GUI browses packages and edits Build, Performance and Workspaces settings.
Choose direct or Ninja compilation, parallel jobs, load limits, graph profiles,
recursive caching and persistent workspaces. Search, batch edits, reviewed file
diffs and workspace compression are available. Browsing runs as the current
user; saving system configuration authenticates through polkit.

![Gentoo Portage manager](docs/screenshots/portage-manager-packages.png)

This manager configures Gentoo Portage integration. Installing it activates no
packages automatically. See the [Gentoo guide](packaging/gentoo/README.md#interactive-and-scripted-manager)
for installation, settings, authentication and recovery.

### Default graph optimizations

Both `omktr` (Direct) and `omktr build` (Ninja) use **Default** without
extra flags. Start with Direct for a one-off build. For frequent incremental
builds, compare both on your own targets. See the
[six-project GNU Make comparison](docs/ninja-performance.md#default-on-six-projects).

In Ninja mode, Openmktr can import independent recursive Makefiles after
three successful builds of the same eligible graph. This requires at least
eight child directories. Each child must pass discovery, ownership and
dependency checks. To request discovery on the first build, run

```sh
omktr build --enable_graph_optimization=recursive
```

To keep recursive commands as ordinary recipes, run

```sh
omktr build --disable_graph_optimization=recursive
```

The filesystem monitor, compiler depfile inference, general statement replay
and pinned recipe dispatch are separate opt-ins. When updating an older
script, remove the profile argument and select any features you need.
See the [migration guide](docs/graph-optimizations.md#updating-existing-commands)
and [LLVM and U-Boot configuration examples](docs/incremental-generators.md).

### Common options

| Option | Purpose |
| --- | --- |
| `-f FILE` | Read a Makefile; `-f -` reads standard input. |
| `-C DIR` | Change the working directory before processing the build. |
| `-jN` | Override the automatic job count. For legacy Ninja builds, pass it to the launcher. |
| `-lN` | Delay additional recipes while load average is at least N; one recipe can always progress. Zero serializes; bare `-l` clears the limit. |
| `-k` | Continue independent work after recipe failures. |
| `-i` or `--ignore-errors` | Execute recipes and ignore recipe failures. |
| `-B` or `--always-make` | Force recipes even when output files exist. |
| `-rR` | Disable built-in rules and default compiler variables. |
| `--targets [--json]` | List explicit and phony targets. |
| `--describe [--public]` | Include adjacent `##` help text and optionally list only documented goals. |
| `--features-json` | Show supported Make features and limitations by engine. |
| `--trace`, `--debug=b` | Print build decisions to stderr. |
| `--timeline=PATH` | Save a [Perfetto build timeline](docs/timeline.md). |
| `--track-commands` | Rebuild recognized compiler commands on changes in Direct mode. |
| `-W FILE`, `-o FILE` | Treat an input as new or ignore its update for this invocation. |
| `--check-deps [--json]` | Audit dependency records. Add `--strict-coverage` for CI or `--fresh-scan` for a new Clang scan. |
| `--compdb[=PATH]` | Export compiler commands. Use `--compdb-recursive` for literal submakes and `--min-coverage=N` to guard partial exports. |
| `--compare --help` | Compare disposable builds against an external GNU Make. |
| `--profile` | Report phase timings and effective jobs on stderr. |
| `--version-json` | Print machine-readable product and revision fields. |
| `-n` | Print ordinary recipes without executing them. Recursive Make commands and recipes marked `+` can still run. |
| `-q` | Direct mode returns 0 for current targets, 1 for pending work and 2 on error. |
| `-t` | In Direct mode, update timestamps in place of running ordinary recipes. |
| `--ninja` | Generate a Ninja graph, environment script, and launcher. |
| `build` | First argument: validate or generate a graph in `.openmktr/`, then run Ninja. |
| `--regen` | With `--ninja`, check recorded inputs before reusing a graph. Automatic in `omktr build`. |
| `--adopt-current` | With `build` or `--ninja`, trust timestamps for existing files without a recorded recipe. |
| `--recursive_cache` | Cache validated no-op decisions for eligible recursive children. |
| `--regen_debug` | Explain regeneration checks in `build` or `--ninja`. |
| `--graph_optimizations=PROFILE` | Select `default` or turn off graph optimizations with `off`. |
| `--enable_graph_optimization=FEATURE` | Enable one feature. Repeat for additional features. |
| `--disable_graph_optimization=FEATURE` | Disable one optimization for controlled comparisons; repeatable. |
| `--explain TARGET` or `--why TARGET` | Explain resolved rules and Make freshness without running recipes. |
| `--strict-compat` | Reject known constructs whose behavior cannot be preserved in the selected mode. |
| `--ninja_dir DIR` | Choose the graph directory for `build` or `--ninja`. |
| `--version` | Print a Make compatibility banner and the Openmktr source revision. |

### Identify the binary

Git builds include the source revision and a `+dirty` suffix when the checkout
has uncommitted changes. `OMKTR_SOURCE_REVISION` can supply an explicit build
revision; source archives without Git metadata or an explicit revision report
`unversioned`.

The `GNU Make 4.2.1` line in `--version` is a compatibility banner. The following
`omktr` line identifies the Openmktr build; the banner does not establish complete
GNU Make compatibility.

## How it works

See [Ninja graph optimizations](docs/graph-optimizations.md) for evaluation reuse,
generated-include certificates, selective recursive import, compact rules,
`write-if-changed`, and the optional Linux filesystem monitor. The guide records
current behavior and links to measured performance results.

Experimental [graph reuse controls](docs/idea01-orchestration/CURRENT.md)
require explicit activation.
[Resolved subgraphs](docs/resolved-subgraphs.md) can reuse dependency
decisions alongside prepared recipes and Ninja output fragments.
[Graph capsules](docs/terminal-graph-capsules.md) combine these steps for
eligible groups of targets. The two approaches are mutually exclusive.
Validation and storage can cost more than recomputing the graph, especially
on small builds.

Both modes share the same parser, evaluator, and dependency resolver. The
execution path branches after Openmktr has interpreted the Makefile's rules.

```mermaid
flowchart LR
    A[Makefile and included files] --> B[Parse and evaluate]
    B --> C[Resolve rules and dependencies]
    C --> D{Build mode}
    D -->|Direct| E[Openmktr schedules recipes]
    D -->|Ninja| F[Generate graph and launcher]
    F --> G[Ninja schedules recipes]
```

See the [source layout](CONTRIBUTING.md#find-the-implementation) for implementation entry points.

Recursive recipes using `$(MAKE)` invoke Openmktr through its executable path.
Direct builds with more than one job share a FIFO jobserver across
subdirectories. Each recursive shell lends its slot to its child. If Openmktr
cannot create a FIFO in the temporary directory or use an inherited one,
it serializes sibling recursive commands to keep concurrency bounded.
Opaque child builds evaluate their own Makefiles at execution time. Default can import eligible static child graphs after repeated builds (see the optimization guide). In Ninja mode,
the generated launcher supplies the shared Openmktr jobserver for those children.

For repeated recursive builds, opt into conservative child no-op caching:

```sh
omktr build --recursive_cache -j32 all
```

The option also works with direct execution and propagates to child Openmktr
processes. Eligible unchanged children reuse a validated no-op certificate in
`.openmktr-recursive-cache`, avoiding parsing and evaluation. Changed inputs,
missing outputs, dynamic evaluation, generated includes, unsupported graph
features, or invalid cache data fall back to normal evaluation and execution.
This first version caches no-op decisions; builds that need recipes use the
existing direct scheduler. It does not flatten child graphs. See the
[cache design and measurements](docs/recursive-cache.md) for eligibility and costs.

Ordinary generated Ninja recipes now acquire the shared FIFO budget, including
recipes in nested Ninja builds. A child Ninja borrowing one inherited reservation
runs serially to prevent separate helper processes from claiming that slot twice.
Queued direct recipes can reuse a released inherited slot even while other
processes own all remaining FIFO tokens.

## Compatibility and scope

Compiler depfile inference remains disabled by default. Prefer explicit,
target-specific metadata when generating Ninja graphs:

```make
out.o: .KATI_DEPFILE = out.d
out.o: source.c
	clang -c -MMD -MF out.d -o $@ $<
```

`.KATI_DEPFILE` takes precedence over `--detect_depfiles`. The opt-in detector
accepts only a single literal invocation of `clang`, `clang++`, `cc`, `c++`,
`gcc`, or `g++`, optionally behind `ccache` or `sccache`, with `-c`, `-MD` or
`-MMD`, and an explicit `-o` output. It preserves the compiler's depfile and
gives Ninja a temporary copy. Quoting, shell expansions, compound commands,
redirections, response files, unknown compiler options, and unknown wrappers
are deliberately declined;
this also replaces the inherited Android command-rewriting special cases.
Use explicit metadata for those recipes and for unusual filenames. Declined
inference adds no dependency tracking, so ensure the Makefile prerequisites
or explicit depfile describe every required input.

### Makefile support

Openmktr supports a subset of GNU Make syntax and behavior. The dynamic-extension
`load` directive and the BSD Make dialect are outside the supported scope.
Some dynamic Makefile features have no exact Ninja equivalent.

Pay particular attention to parse-time `$(shell ...)` expressions when
converting a build: evaluation and regeneration checks can run shell commands
before Ninja executes any recipes. Check their side effects and verify both
the first build and subsequent incremental builds.

### The GNU-free boundary

The project-controlled build, tests, and runtime use Clang/LLVM, musl, libc++,
Ninja, Python, and POSIX shell tools. They do not require GNU Make, GCC, glibc,
Bash, or GNU utilities. Openmktr implements Makefile compatibility itself.

Commands in user-supplied recipes and `$(shell ...)` expressions can invoke
other tools. Those commands are outside this guarantee, as are external
campaign infrastructure and third-party build requirements. Converting a
Makefile does not replace the tools that its recipes call.

### Recorded compatibility evidence

See the [campaign results](validation/PROGRESS.md) for verified builds of
selected, pinned releases and configurations, together with skips, unresolved
gaps, and coverage limits. The matrix records the results for those specific
runs; it does not establish compatibility for every version or target.

All build configurations currently marked PASS in the campaign matrix have
been verified to build successfully. The most recent end-to-end check built
FFmpeg 9.0.2 through Ninja, completing all 2,677 steps; the resulting
executable passed a short audio/video encode and decode smoke check.

Read the [campaign guide](validation/README.md) before using its tools or
citing a result. The helpers target a specific recorded environment and do
not replace the portable CI checks.

## Validation and performance

The [Ninja performance report](docs/ninja-performance.md) records incremental
gains, graph-profile comparisons, workspace compression and qualification limits.

The [Chimera pull-request check](.github/workflows/cpp-ci.yml) checks changed
C++ formatting, builds without optimization or ThinLTO, and runs native tests,
Make compatibility checks and the default regression snapshots. Pushes to
`main` and manual runs exercise the optimized build, sanitizers and full suites.

Use the [contributor validation commands](CONTRIBUTING.md#run-the-portable-checks)
for the current portable, sanitizer, manager frontend and external incremental
gates. The suites use self-contained expectations and checked-in snapshots;
GNU Make is used only in the separate external comparison image.

For performance comparisons, build baseline and candidate binaries with the same
toolchain and follow [the benchmark guidance](CONTRIBUTING.md#measure-performance).
Recorded results describe their named binaries, configurations and environments.

## Troubleshooting

Use `omktr --explain target` to inspect the selected rule's Makefile and line,
recipe location, resolved normal and order-only prerequisites, expanded recipe,
and freshness decision. The report includes visited prerequisites and identifies
missing outputs, phony targets, newer prerequisites, planned prerequisite
updates, independent double-colon groups, and recursive directory recipes.
Ordinary recursive calls are labeled as child builds evaluated at runtime; their graphs
are not flattened into the parent graph.

Use `omktr build --explain all` for the managed graph. For standalone
conversion repeat the generation command with `--explain`, for example
`omktr --ninja --regen --explain all`. This also checks recorded
regeneration inputs, reports the decision and its cause, and leaves the graph,
launcher, environment script, and regeneration stamp unchanged. Recipe expansion
uses Ninja's deferred shell expressions in this mode. Freshness describes Make
semantics at the time of inspection; Ninja can additionally rebuild for command
changes, dependency logs, or missing depfiles. The explanation includes a
Ninja scheduler dry run when the recorded graph is current.
See [the build tools guide](docs/build-tools.md) for JSON, editor and
comparison examples.

Explanation runs no recipes, including recursive and `+` recipes. Evaluating
Makefiles and expanding recipes can still run Make functions such as `$(shell)`
or `$(file)`; regeneration checks can also repeat recorded evaluations. If a
generated Makefile needs rebuilding, explanation stops with a diagnostic: run a
normal build first so the report can use its resulting rules. `--explain`
cannot be combined with `-n`, `-q` or `-t`.

Enable `--strict-compat` to catch known compatibility gaps before running
the affected recipe. For Ninja, use Direct mode when a recipe uses
`$(eval)` or relies on removal of intermediates. To retain intermediates
explicitly use `.NOTINTERMEDIATE` with no prerequisites, filenames or
patterns. Strict checks propagate to recursive Openmktr calls. Shell scripts
and external tool behavior still require testing.

See the [switching guide](docs/switching.md) for a disposable comparison with
a content edit. The [Makefile reference](docs/make-semantics.md) covers
assignments, includes and recursion. The [build tools guide](docs/build-tools.md)
explains grouped outputs, hidden dependencies, compiler databases and audits.
For storage budgets, resource estimates and opt-in experiments see
[workspaces](docs/workspaces.md) and [workspace experiments](docs/workspace-experiments.md).

| Symptom | What to check |
| --- | --- |
| The native build cannot find libc++ or lld. | Use the supported Chimera packages or the container workflow. Other platforms are best effort. |
| Ninja uses an old rule or variable value. | Use `omktr build` with the desired targets and variable assignments, or rerun legacy generation with `--regen` before invoking its launcher. |
| Recursive Ninja builds have unexpected environment or concurrency behavior. | Use the generated `ninja.sh` launcher and set its runtime `-j` limit. |
| A recursive edge fails without an obvious cause. | Inspect the child command's output and exit status; the parent edge names the failed recipe. See the [recursive-build diagnosis guide](validation/README.md#diagnose-recursive-ninja-failures). |
| Shell commands run during conversion. | Check parse-time `$(shell ...)` expressions and regeneration checks. |
| A Makefile fails on BSD directives or `load`. | Check the syntax limits above; changing the scheduler does not add support for those constructs. |
| A project still invokes GNU tools after conversion. | Inspect its recipes and shell expressions. Those commands retain their external tool requirements. |

## Contributing and documentation

Open issues and pull requests in the
[project repository](https://github.com/RihardsPaps/Openmktr).
For a useful bug report, include a minimal Makefile, the command, `omktr --version` output, platform, expected result, and actual output. For Ninja
issues, include both the generation command and the launcher command.

For code changes, keep fixes focused and add a regression test. Changes to
shared semantics need coverage in both direct and Ninja modes. Preserve the
GNU-free toolchain and all applicable copyright and license notices.

| Guide | What you will find |
| --- | --- |
| [Gentoo manager](packaging/gentoo/README.md) | Overlay installation, GUI/TUI/CLI settings and workspace management. |
| [Performance](docs/ninja-performance.md) | Completed measurements, comparison identities and evidence. |
| [Workspaces](docs/workspaces.md) | Persistent build state, compression and recovery. |
| [Contributing](CONTRIBUTING.md) | Validation commands, fixtures, formatting, sanitizers, benchmarks, and source layout. |
| [Compatibility validation](validation/README.md) | Campaign workflow, evidence requirements, and recursive-build diagnosis. |
| [Campaign results](validation/PROGRESS.md) | Recorded configurations, outcomes, and known limits. |
| [Licensing and provenance](docs/LICENSING.md) | License scope, attribution, contributions, and redistribution requirements. |
| [Agent guidance](AGENTS.md) | Repository rules and the GitHub issue workflow for automated agents. |

## Maintainers, credits, and licensing

[Rihards Paps](https://github.com/RihardsPaps) designed the GNU-free direction.
Rihards and [Haralds Paps](https://github.com/HarryMidnight) jointly own the
repository and maintain the fork.

This project derives from [Google Kati](https://github.com/google/kati). The
original upstream [author record](LICENSES/upstream-AUTHORS.txt) and
[contributor record](LICENSES/upstream-CONTRIBUTORS.txt) are preserved alongside
existing source notices.

The fork is licensed under the **[Mozilla Public License 2.0 (MPL 2.0)](LICENSE)**.
Original upstream material retains its [Apache License 2.0](LICENSES/Apache-2.0.txt)
terms and existing rights. See
[licensing and provenance](docs/LICENSING.md) and [NOTICE](NOTICE) for the scope
of each license and the notices required for redistribution.

Original fork contributions use Mozilla Public License 2.0 unless different
terms are explicitly identified and accepted. Preserve upstream notices and
identify changes to upstream-derived files as described in the licensing guide.

An **Apache License 2.0 option is available by negotiation**. Interested parties
can email [rihardspaps6@gmail.com](mailto:rihardspaps6@gmail.com). The Apache
option for fork contributions requires a separate agreement; it is not an
automatic alternative to MPL 2.0.
