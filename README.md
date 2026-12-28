> FORK MODIFICATION NOTICE (2026)
> Rihards Paps and Haralds Paps maintain the Openmktr fork of Google Kati.
> The unified command uses automatic jobs, compiler dependencies and validated local reuse.
> The fork rewrote this guide to cover its GNU-free toolchain, Make compatibility,
> parallel execution, Ninja generation, workspaces, packaging and validation.
> Upstream material retains its Apache-2.0 terms. Fork modifications are
> covered by Mozilla Public License 2.0; see docs/LICENSING.md and NOTICE
> at the repository root. Original notices below remain applicable.

# Openmktr

Openmktr (Open Make Translator) is a C++17 fork of [Google Kati](https://github.com/google/kati).
It reads your existing Makefile and runs recipes directly or through Ninja.

```sh
omktr                        # Build the default goal
omktr test                   # Run the project's test target
omktr -C src -j4 CC=clang all
omktr clean all              # Finish clean before starting all with automatic jobs
omktr --why app              # Explain the next build
```

Every positional goal belongs to the Makefile. `omktr build` runs a target
named `build`. No setup command, daemon or profile selection is required.
Use a trusted source tree. Makefile functions can run commands during evaluation.

## Choose a build mode

Start with `omktr`. It reads the Makefile, schedules independent work in
parallel, shares job slots with recursive builds and checks local records for
changes. It runs without Ninja or Python. Use `-j1` for serial execution.

| Need | Command |
| --- | --- |
| Build an existing project | `omktr all` |
| Inspect known compatibility issues | `omktr --check-compat all` |
| Generate or reuse a graph and run Ninja | `omktr --ninja all` |
| Export a graph for another build tool | `omktr --emit-ninja=graphs all` |

Installing Openmktr leaves the system `make` in place. See
[Switching from GNU Make](docs/switching.md) for a disposable trial and
[Makefile support](#makefile-support) for the current limits.

## Build Openmktr

### Versioned releases

The [release workflow](.github/workflows/release.yml) packages source ZIPs,
Linux x86_64 static and musl archives, an amd64 Debian package and SHA-256
checksums. Check [GitHub Releases](https://github.com/RihardsPaps/Openmktr/releases)
for available versions. For a standalone executable, choose the static archive.
Verify the checksum, extract it and run the following from that directory.

```sh
sh install.sh "$HOME/.local"
export PATH="$HOME/.local/bin:$PATH"
omktr --version
```

For side-by-side installs, use the [versioned installer](docs/switching.md#upgrade-and-roll-back-a-verified-archive)
from the first install. See [installation details](docs/build-tools.md#install-and-identify)
for runtime dependencies and use without installation. Ninja workflows
require Ninja 1.13.2 or newer.

### Build requirements

[Chimera Linux](https://chimera-linux.org/about/) on musl is the reference
environment. Building from source needs Clang/LLVM with LLD, libc++, Ninja
1.13.2+, Python 3, a POSIX shell and basic utilities. [Compatibility checks](validation/compatibility/README.md)
also cover Alpine/musl and Gentoo/glibc. Native ARM64 qualification is experimental.

On Chimera Linux, run the following from the repository root. Installing the
toolchain packages requires the appropriate system privileges.

```sh
apk add clang ninja python llvm23-runtimes-devel-static
ninja omktr
./omktr --version
```

Ninja writes `./omktr` and stores intermediate files in `out/`. Other systems
can use equivalent LLVM packages and POSIX tools, including BusyBox, Toybox
or BSD-derived utilities.

The checked-in [build graph](build.ninja) uses C++17, Clang++, libc++, LLVM's
lld linker, and ThinLTO. Ninja's `deps = gcc` setting names a compiler depfile
format. Clang writes these depfiles.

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

Run the portable checks from the repository root with Docker.

```sh
docker build -t openmktr-test .
docker run --rm openmktr-test
```

The [Dockerfile](Dockerfile) uses a pinned Chimera toolchain, builds `omktr` and the
C++ test binaries, checks for unwanted GNU dependencies, and runs the standard
suites when the container starts. The executable stays inside the image.
See [dependency versions and upgrades](docs/dependencies.md) for the reference
package lock, CI action commits and qualification policy.

## Try it in five steps

Use the following in a POSIX shell with `omktr` on `PATH`, or run it
from the source directory after `ninja omktr`.

```sh
# 1. Keep an absolute path to the executable.
tool=$(command -v omktr) || tool="$PWD/omktr"
# 2. Work in a disposable directory.
demo=$(mktemp -d) && cd "$demo" || exit 1
# 3. Write a Makefile and its input.
printf 'build: message\nmessage: input\n\t@cp $< $@\n' > Makefile
printf 'hello\n' > input
# 4. Run a literal target and inspect its output.
"$tool" build && cat message
# 5. Check the repeat build and explain a change.
"$tool" build
printf 'updated\n' > input
"$tool" --why message
"$tool" build && cat message
```

## Everyday usage

### Common options

| Task | Example |
| --- | --- |
| Read a particular Makefile | `omktr -C src -f Rules.mk all` |
| List goals or show documented public targets | `omktr --targets` or `omktr --describe --public` |
| Preview commands | `omktr -n test` |
| Check if work is pending | `omktr -q app` returns 0 for current, 1 for pending, 2 for errors. Forced `+` lines can run. |
| Force a rebuild or keep going after errors | `omktr -B all` or `omktr -k test` |
| Check ordering assumptions | `omktr --shuffle=reverse all` |
| Show the reason for each decision | `omktr --trace all` |
| Inspect a target in a script | `omktr --why --json app` |
| Measure a build | `omktr --profile all` or `omktr --timeline=trace.json all` |
| Audit header dependencies | `omktr --check-deps app` |
| Write `compile_commands.json` | `omktr --compdb app` |
| Review or clear local build records | `omktr --cache-info` or `omktr --cache-clear` |

Automatic parallelism respects CPU affinity and visible Linux cgroup quotas.
Independent prerequisites within one goal can run together. Automatic jobs
process separate command-line goals in order. An explicit `-jN` or an
inherited job limit can allow multiple goals to overlap. For scripts that set
job counts, use `omktr clean && omktr -j4 all`. See [job limits and recursion](docs/make-semantics.md#job-limits).

`-n` permits recursive and `+` commands. See [build tools](docs/build-tools.md)
for inspection, completion, compiler tracking and JSON output. Run
`omktr --help` for the command summary.

### Default graph optimizations

Openmktr indexes rules, validates include and dependency information and
reuses eligible work automatically. For simple unchanged graphs it can skip
evaluation entirely. Repeated compiler recipes can share safety checks.
Openmktr still checks each output, its expanded command, environment and
dependencies. Simple literal commands can run directly, while shell syntax
such as pipes and substitutions goes through the shell. For eligible C
and C++ recipes that omit depfiles, the compiler
reports user headers during the normal build. Declare generated headers
explicitly so they build in time for the first compile. See
[compiler tracking](docs/build-tools.md#track-compiler-commands) and
[how reuse works](docs/recursive-cache.md).

A directory rule such as `%/:` runs when requested or listed as a prerequisite.
Use `out/main.o: main.c | out/` to create the directory before compiling.
Explicit targets stay in the tree even when a pattern supplies their recipe,
unless the Makefile marks them as intermediate.

Cache records live under `.openmktr/` in the effective working directory.
`--no-cache` bypasses saved build decisions for one invocation. `--cache-clear`
removes native graph and compiler records. It keeps outputs, workspaces,
Ninja graphs and user files. Use the project's `clean` goal to remove outputs.

### Keep a generated graph current

Use `omktr --ninja all` for managed builds. Openmktr validates the graph in
`.openmktr/ninja/` and supervises Ninja. Use `--output-dir DIR` to choose
another location. `omktr --ninja --help` lists mode-specific options.

To hand a standalone graph to another tool, pick a dedicated directory.
Run both commands from the project directory and repeat them after changes.

```sh
omktr --emit-ninja=graphs all
sh graphs/ninja.sh
```

The launcher restores the recorded environment. A graph exported to `.`
can replace a project’s existing `build.ninja`. Use the managed command
when no separate graph is needed.

For a staging preview, `omktr --ninja -n DESTDIR="$PWD/stage" install` uses
Make timestamps and skips recursive and forced commands. The standalone
launcher with `-n` lists the full command plan, including current targets.
Both approaches avoid Ninja creating missing output directories during a
dry run. Makefile evaluation can still run functions. See
[Make option behavior](docs/make-semantics.md#ordering-and-status).

On Automake release trees, managed builds can reuse current distributed
inputs such as `aclocal.m4`, `Makefile.in`, `config_h.in`, `config.hin`
and headers generated from `.gperf` files. Changing their prerequisites
can require maintainer tools.
Ordinary generated outputs still use the first-build checks. Use Direct
when a release expects other prebuilt inputs to be trusted by timestamp.

### Persistent workspaces

`omktr --workspace run --name app --source /path/to/prepared-tree` keeps
a separate working tree across source upgrades. This optional integration
needs Ninja and Python 3.14+. See [workspaces](docs/workspaces.md).
[Gentoo integration](packaging/gentoo/README.md) covers per-package settings.

### Identify the binary

Git builds include the source revision and a `+dirty` suffix when the checkout
has uncommitted changes. `OMKTR_SOURCE_REVISION` can supply an explicit build
revision. Source archives without Git metadata or an explicit revision report
`unversioned`.

Run `omktr --version-json` to identify the product and revision in a script.
The `GNU Make 4.2.1` line in `--version` is a compatibility banner for
configure scripts. The next line identifies Openmktr.

## How it works

The [parser and evaluator](CONTRIBUTING.md) resolve the same Makefile rules
for direct execution and Ninja generation. `omktr` executes recipes as targets
become ready. `--ninja` and `--emit-ninja` prepare a graph before recipe
execution. [Graph optimizations](docs/graph-optimizations.md) describes
the checks that govern reuse and the optional Linux filesystem monitor.

## Compatibility and scope

### Makefile support

Openmktr implements a subset of GNU Make. BSD Make directives and the dynamic
extension directive `load` are unsupported. Use Direct for dependencies that
change during execution, recipe-time `$(eval)` or automatic intermediate
removal. Check both the first build and incremental rebuilds. See the
[Makefile reference](docs/make-semantics.md) and [build checks](docs/build-tools.md#check-a-build-mode).

For portable header tracking, generate a depfile and include it after the
default goal. [Dependency checks](docs/build-tools.md#find-missing-dependencies)
describe which commands also support automatic inference.

```make
out.o: source.c
	clang -c -MMD -MP -MF out.d -o $@ $<

-include out.d
```

### The GNU-free boundary

The project-controlled build, tests, and runtime use Clang/LLVM, musl, libc++,
Ninja, Python, and POSIX shell tools. They do not require GNU Make, GCC, glibc,
Bash, or GNU utilities. Openmktr implements Makefile compatibility itself.

Commands in user-supplied recipes and `$(shell ...)` expressions can invoke
other tools. Those commands are outside this guarantee, as are external
campaign infrastructure and third-party build requirements. Converting a
Makefile does not replace the tools that its recipes call.

### Recorded compatibility evidence

The [campaign results](validation/PROGRESS.md) record verified builds,
skips and gaps for specific releases and configurations. Read the
[campaign guide](validation/README.md) before using the tools or citing
results. The campaign needs its recorded environment and complements CI.

## Validation and performance

The [Ninja performance report](docs/ninja-performance.md) records incremental
gains, graph-profile comparisons, workspace compression and qualification limits.

The [Chimera pull-request check](.github/workflows/cpp-ci.yml) checks changed
C++ formatting, builds without optimization or ThinLTO, and runs native tests,
Make compatibility checks and the default regression snapshots. Pushes to
`main` and manual runs exercise the optimized build, sanitizers and full suites.

Use the [contributor validation commands](CONTRIBUTING.md#run-the-portable-checks)
for the current portable, sanitizer, manager frontend and external incremental
gates. The suites use self-contained expectations and checked-in snapshots.
Only the separate comparison image needs GNU Make.

For performance comparisons, build baseline and candidate binaries with the same
toolchain and follow [the benchmark guidance](CONTRIBUTING.md#measure-performance).
Recorded results describe their named binaries, configurations and environments.

## Troubleshooting

- If a parallel build fails, try `omktr -j1` and check for undeclared prerequisites.
- If an output looks stale, run `omktr --why TARGET`, then `omktr --check-deps TARGET`.
- If Ninja regeneration repeats, run `omktr --ninja --regen-debug TARGET`.
- For project syntax or behavior differences, run `omktr --check-compat TARGET`
  and consult the [tested feature matrix](docs/tested-features.md).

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
| [Switching from GNU Make](docs/switching.md) | Literal goals, disposable comparisons and rollback. |
| [Makefile reference](docs/make-semantics.md) | Includes, variables, job limits, recursion and exit codes. |
| [Build tools](docs/build-tools.md) | Target discovery, completion, compatibility checks, compiler databases and audits. |
| [Workspace experiments](docs/workspace-experiments.md) | Storage budgets and resource estimates. |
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
option for fork contributions requires a separate agreement.
