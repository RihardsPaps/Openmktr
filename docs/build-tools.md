<!-- SPDX-License-Identifier: MPL-2.0 -->
# Trying Openmktr on a Make project

Use a disposable checkout of a **trusted** project. Makefile evaluation can
execute functions such as `$(shell ...)` and `$(file ...)`, even during
inspection. A comparison executes real project recipes. Reports can contain
command lines, paths, environment overrides and build logs.

## Install and identify

Choose the Linux x86_64 static archive for a binary with no runtime ELF
interpreter or shared library dependencies. The musl archive lists its loader
and libraries in `runtime-dependencies.txt`. Check the archive digest against
the release's `SHA256SUMS` before unpacking it. From the extracted directory run

```sh
sh install.sh "$HOME/.local"
"$HOME/.local/bin/omktr" --version-json
```

The installer leaves existing commands alone and refuses a conflicting prefix.
Keep the notice files in `share/openmktr`. Add the prefix's `bin` to `PATH`.
Direct builds need the project's shell and tools. Managed builds also need
Ninja 1.13.2 or newer. Python is optional for the native flags on this page.
The separate comparison and persistent workspace helpers use Python.

`--version` retains the GNU Make compatibility banner for configure scripts.
`--version-json` identifies Openmktr and its revision independently.
Use `omktr --help` or `omktr build --help` for the common options.

## Start with the target list

```sh
omktr --targets
omktr --targets --json
omktr -- build
omktr build -j4 all
```

`--targets` and `--list` evaluate explicit rules, existing includes and phony
declarations. JSON schema 1 includes names, locations, default and phony flags,
normal prerequisites and order-only prerequisites. Pattern expansions and
remaking generated includes are outside the list. A top-level `build` selects
the Ninja frontend. Use `-- build` for a literal goal. A recursive
`$(MAKE) build` selects the goal, while `$(MAKE) build -C subdir all`
selects managed Ninja in that directory.

Use `--describe` for short help. Put a `##` comment immediately before a
rule or after its header. `--describe --public` lists documented targets,
including targets from parsed includes. For machine input prefer `--json`.
Evaluation messages and directory banners go to stderr while listing.

For fish, save `omktr --completion=fish` output to
`~/.config/fish/completions/omktr.fish`. For zsh, save
`omktr --completion=zsh` output to an `_omktr` file in `fpath` before
running `compinit`. Completion invokes `omktr --complete`. It scans simple
literal labels in the first local Makefile up to 4 MiB, ignores symlinks and
never evaluates Make code. Included and computed labels require `--targets`.

## Resolve hidden inputs and grouped outputs

Use `out: .EXTRA_PREREQS := config.h` when an input must invalidate an
output but must stay out of `$<`, `$^` and `$+`. A global value supplies the
default. An empty target assignment clears it for that target. The binding
itself can be visible to child recipes while its added edge belongs to the
declaring target. A self-reference suppresses that variable's list. Use an
ordinary prerequisite when the recipe should receive the filename.

```makefile
all: parser.c parser.h
parser.c parser.h &: grammar.y
	./generate grammar.y
```

An explicit `&:` rule has one recipe. Both outputs are checked even when
only one is requested. The recipe sees the triggering target in `$@` and
must write all peers. A missing or outdated peer schedules the writer.
Additional ordinary peer prerequisites order that writer without changing
the trigger's automatic variables. Keep `.WAIT` and secondary expansion on
the shared rule. Grouped double-colon rules are unsupported.

`--strict-compat` checks recognized gaps as the graph is built. The
`compatibility_limits` object in `--features-json` describes affected
modes with its own version. Both modes reject conflicting lifetime
declarations. When Ninja cannot preserve temporary intermediates or
recipe-time `$(eval)`, use Direct. A failure in evaluation or in a recursive
child cannot undo parse-time effects or work already done by its parent.

## Explain and measure

```sh
omktr --explain main.o
omktr build --explain --json all
omktr build --profile all
omktr --profile --stats_json=timings.jsonl --stat_logs=off all
```

Use the same options and goals as the ordinary invocation. Explanation uses
Make freshness and runs no build recipes. The managed form checks the
regeneration stamp in `.openmktr`. When the recorded graph is current, it also
reports Ninja's own `-n -d explain` output. A stale or absent graph must be
built normally before Ninja's decisions can be inspected. The JSON result
includes `jobs`, `regeneration_required` (null in Direct mode), `ninja` output
and `targets`. Each target lists the rule location, decision, expanded commands
and outdated prerequisites. Makefile messages go to stderr for machine output.

`--profile` prints measured phase times in milliseconds to stderr, including
graph validation and Ninja execution in managed mode. Totals include nested
phases. Adding them would double-count time. The existing `--stats_json`
option records detailed per-process timings for further analysis.

`--why` is an alias for `--explain`. Use an explicit goal to keep unrelated
recipes out of the query. JSON includes a stable `reason_code`, a shortest
`cause_path` up to 32 targets and a truncation flag. Missing or stale Ninja
state is reported separately from Make's decision. For a live run use
`--trace` or `--debug=b`. Direct prints the target, location, recursive level
and freshness decision. Managed builds use Ninja's scheduler explanation.
For timing and overlap see [build timelines](timeline.md).

Direct follows Make timestamps by default. `omktr --track-commands app`
also compares the expanded compiler command, shell, directory, recipe
environment, include search environment and output stamp with the last
successful invocation. Its first use can rebuild current outputs. It stores
receipts in `.openmktr/direct-commands`. This option expands recipes even
on a timestamp hit. Declare compiler binaries or response files as normal
prerequisites to track changes to their contents. A command string alone
cannot identify an in-place toolchain upgrade.

The automatic job count respects CPU affinity and visible Linux cgroup CPU
quotas. A fractional quota rounds up to a whole job, with a minimum of one.
Explicit `-jN` or `--jobs=N` wins, then inherited Make job counts, then
`KATI_JOBS`. An inherited FIFO jobserver still controls shared admission.

## Export compiler arguments

```sh
omktr --compdb all
omktr build --compdb=out/compile_commands.json main.o
omktr --compdb=- main.o
```

The default destination is `compile_commands.json` in the effective working
directory. Create a custom destination's parent first. Use `-` for stdout.
The native exporter resolves the requested graph, including current outputs,
and emits argument arrays with directory, source and output. It accepts
literal single-source `-c` actions, versioned or cross compiler names and
common wrappers. Shell pipelines and unknown wrappers remain unverified.
`--response-files` reads one bounded regular response file for analysis
while retaining the original `@file` argument. Use only on trusted inputs.
`--compdb-recursive` evaluates recognized literal child Make invocations
under their working directories without running the recipes. Dynamic child
commands are reported as skipped. Child evaluation can run Make functions.

`--min-coverage=90` requires at least 90 percent coverage of probable
compiles. `--strict-coverage` requires complete evidence and a nonempty
set. A failed gate leaves the destination intact. If no action is recognized
the exporter protects an existing nonempty database unless you explicitly
choose `--allow-empty-compdb`.

Run `clangd --check=path/to/file.cc --compile-commands-dir=. --enable-config=false`
after generating headers and exporting the configuration. For VS Code
with clangd, keep the database at the workspace root or pass its directory
in `clangd.arguments`. For CLion open `compile_commands.json` as a
compilation database project. Re-export and reload after moving the project
or switching flag variants. `tests/build_reliability.py` checks an intentional
diagnostic and its resolution using a generated include, a sysroot, a flag
change and a relocated tree when clangd is installed.

An editor can also query the Direct target section with
`omktr --print-data-base --no-builtin-variables --no-builtin-rules --question`.
This exposes a `# Files` section for target discovery. The command can exit
1 when rebuilding is needed. It implements a subset of GNU Make's database.
For a forced command preview use
`omktr --dry-run --always-make --keep-going --print-directory`. As with Make,
recursive invocations and `+` recipes can execute under `-n`.

## Find missing dependencies

```makefile
main.o: main.c
	clang -MMD -MP -MF main.d -c $< -o $@
```

Build the object once to produce the depfile. Run `omktr --check-deps main.o`
or `omktr build --check-deps --json main.o`. If `main.c` includes `config.h`
and Make lacks a normal dependency path, the audit names that header and
suggests `-include main.d`. Add the directive after the default goal, rerun
the audit, then edit the header and check the rebuild. An order-only edge
does not propagate header freshness. Enabling Ninja depfile handling can
cover a Ninja build while Direct and GNU Make still need the Makefile edge.

The checker reads existing literal compiler depfiles and explicit
`.KATI_DEPFILE` metadata. It compares matching outputs against normal paths
in the resolved Make graph. It cannot see unrecorded file reads, prove a
depfile is current, or inspect all shell wrappers. A stale file can produce
a stale finding. Review skipped command counts. Exit 0 means the checked
records were covered, 1 indicates missing edges, and 2 indicates incomplete
coverage from absent, unsupported or unreadable dependency records, or no
checked actions. Other build errors also produce a nonzero exit status.

`--strict-coverage` also accounts for probable compiles hidden by wrappers
and suspicious records. The JSON shows the denominator and separates
missing edges, skipped commands and evidence warnings. A matching depfile
can still be stale. An absent object, a newer source or a missing source in
the record reduces verified coverage. `unordered_generated_inputs` names
known generators with no ordering path. Declare a normal prerequisite for
both first-build ordering and freshness.

```sh
omktr --check-deps --strict-coverage --fresh-scan all
omktr build --check-deps --json --ninja-missingdeps all
```

`--fresh-scan` runs the installed `clang` or `clang++` preprocessor with
`-MM -MG` on supported literal commands. It discards output options,
excludes system headers and accepts a limited set of flags. Unknown
options and wrappers leave coverage incomplete. It never overwrites a
depfile. `--ninja-missingdeps` asks Ninja to check the existing current
graph. Its result concerns the whole graph and depends on the available
Ninja dependency records. Stale graphs and unavailable checks return 2
when there is no confirmed missing edge. Confirmed missing edges return 1.

## Compare using an external GNU Make

Use Python 3.11 or newer with GNU Make installed **only in a comparison
environment**, alongside Ninja, Clang and the project's tools. Run from
outside a pristine source tree with a new evidence directory.

```sh
omktr --compare --make gmake --source ./project --target all \
  --artifact 'obj/*.o' --artifact app --touch include/config.h \
  --jobs 4 --output ./comparison
```

Use deterministic outputs. Repeat `--target`, `--artifact` and `--touch` as
needed. Omit `--touch` to check quiet rebuilds. The helper copies the tree
for GNU Make, Direct, managed Ninja and standalone Ninja, then compares them
against a fresh GNU build. It checks the original source hashes and retains
commands, logs and results in `report.json` and `commands.json`. Copies do
not sandbox external writes by recipes. Directory and external symlinks are
rejected in this mode. Inspect `report.json` for missed or unnecessary rebuilds,
changed bytes and failures. Exit 1 indicates a correctness difference,
2 a harness error and 3 excess work alone. A shared stale result may require
a real content mutation. Try `--replace PATH OLD NEW`, `--write PATH TEXT`
or `--delete PATH` with `--expect-rebuild PATH` for each expected output.
Every `--artifact` pattern must match. For optional files use
`--optional-artifact`. The [switching guide](switching.md) explains timing
runs, evidence bundles, parallel validation and rollback. Use
`--manifest PATH` for more complex sequences. See
`validation/incremental/README.md` in the source distribution.

## Migration cautions

**`-i` now executes recipes and ignores errors.** Switch old preview scripts
to `-n` before upgrading. `-B` forces recipes even for existing outputs.
`-rR` disables built-in rules and default compiler variables. `-Otarget`,
`-Oline`, `--file`, `--makefile` and `--directory` are accepted. See [Makefile evaluation](make-semantics.md)
for recipe prefixes, command-line evaluation and include processing.

Direct `-n` can execute recursive commands and `+` recipes. Managed `build -n`
shows a Ninja preview and skips them. Both paths may run Make functions.
Direct `-q` returns 0 for current targets, 1 for pending work and 2 on
errors. A phony goal with a recipe usually has work. A phony alias with
only current prerequisites does not. Literal submakes can propagate a
child's query status. Compound shell commands are reported as pending
without running them. Managed `-q` and `-t` exit with 2 and print a Direct command.
`-W FILE` forces consumers of a virtually new file. `-o FILE` suppresses
its producer and ignores its timestamp. Regenerate standalone graphs
without those switches to restore normal behavior.
