<!-- SPDX-License-Identifier: MPL-2.0 -->
# Trying Openmktr on a Make project

Use a disposable checkout of a **trusted** project. Makefile evaluation can
execute functions such as `$(shell ...)` and `$(file ...)`, even during
inspection. A comparison executes real project recipes. Reports can contain
command lines, paths, environment overrides and build logs.

## Install and identify

Choose the Linux x86_64 static archive for a self-contained binary. The musl
archive lists its loader and libraries in `runtime-dependencies.txt`. Check the
digest against `SHA256SUMS` before unpacking. From the extracted directory,
run `./bin/omktr --version-json` to check the product and revision.
For a trial without installation, run `export PATH="$PWD/bin:$PATH"` before
changing directories.

For a local install, run `sh install.sh "$HOME/.local"` and add
`$HOME/.local/bin` to `PATH`. Use the [versioned installer](switching.md#upgrade-and-roll-back-a-verified-archive)
from the first install if you need rollback. Both installers refuse conflicting
commands and keep notices in `share/openmktr`. The amd64 Debian package
puts notices in `/usr/share/doc/openmktr`. All three install `omktr` as the
only public build command. The Python helpers live under `libexec/openmktr`.
The system `make` and `gmake` remain untouched.

Direct builds need the project's shell and tools. Managed builds also need
Ninja 1.13.2 or newer. The comparison and workspace helpers use Python.
Use `--help` on the command you plan to run.

## Check a build mode

Run `omktr --check-compat all` with the goals, variables and flags you intend
to use. The report shows one example of each problem and counts repeats.
Add `--json` to see every affected target and its reason code.

| JSON `recommendation` | Exit | Next step |
| --- | --- | --- |
| `either` | 0 | No known blocker. Try Direct first and measure Ninja for repeated builds. |
| `direct` | 0 | Use Direct. Check `findings` for recipe-time `$(eval)`, intermediate cleanup, shuffle, pipe jobservers, `-q` or `-t`. |
| `incomplete` | 2 | Supply missing inputs or rules and rerun the check. |

The check walks the resolved graph without running recipes, including
producers of missing Makefiles. Required Makefiles must already exist.
A fatal input or parse error can stop the check before JSON is available.
Child builds and dynamic recipe expansions remain unverified.

Use `--strict-compat` **during a build** to reject recognized incompatibilities
in the chosen mode. The flag propagates to recursive Openmktr calls. An error can
leave earlier work in place. Openmktr never retries under another engine.
Use `--features-json` for a list of capabilities independent of any project.
Its `compatibility_limits` object describes known differences by mode.

## Start with the target list

| Command | Result |
| --- | --- |
| `omktr --targets` | Explicit and phony goals from rules and existing includes. |
| `omktr --describe` | All listed goals, with help text where available. |
| `omktr --describe --public` | Only documented goals. |

Write a `##` comment immediately before the rule or after its header.
Target listing skips pattern expansions and never remakes generated includes.
Add `--json` for schema 1 with locations,
default and phony flags, normal prerequisites and order-only prerequisites.
Evaluation messages and directory banners go to stderr.

### Shell completion

| Shell | Generate with | Save the output to |
| --- | --- | --- |
| Fish | `omktr --completion=fish` | `~/.config/fish/completions/omktr.fish` |
| Zsh | `omktr --completion=zsh` | `_omktr` in a directory on `fpath` before `compinit` |

Completion offers `build` when the Makefile declares that goal. It uses `--complete` to
scan literal labels in the first local Makefile up to 4 MiB. It skips
symlinks and never evaluates Make code. Use `--targets` for included and
computed labels.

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

Both modes reject conflicting lifetime declarations. Use Direct for automatic
intermediate deletion or recipe-time `$(eval)`. To retain intermediate
files, use `.NOTINTERMEDIATE:` for all files or list specific filenames or
patterns as prerequisites.

## Explain and measure

```sh
omktr --why main.o
omktr --ninja --why --json all
omktr --ninja --profile all
omktr --profile --stats-json=timings.jsonl --stat-logs=off all
```

Use the same goals, variable assignments and graph directory as the build.
`--why` reports Make freshness without running recipes,
including `+` lines and submakes. It leaves graph files unchanged. Build any
required generated Makefiles first. Omit `-n`, `-q` and `-t` when explaining.

For managed builds it checks the regeneration stamp. For standalone graphs
add `--why` to your generation command. When the graph is current,
the report includes Ninja's `-n -d explain` output. Ninja can rebuild due
to command changes, dependency logs or missing depfiles even when Make
timestamps are current.

The JSON result includes `jobs`, `regeneration_required` (null in Direct),
`ninja` output and `targets`. Each target includes the rule location, expanded
commands, outdated prerequisites, a stable `reason_code` and a shortest
`cause_path` up to 32 targets with a truncation flag. Makefile messages
go to stderr. For live decisions use `--trace` or `--debug=b`. Direct shows
the target, location, recursive level and freshness. Managed builds use
Ninja's scheduler explanation.

`--profile` prints measured phase times in milliseconds to stderr, including
graph validation and Ninja execution in managed mode. Totals include nested
phases. Adding them would double-count time. The existing `--stats-json`
option records detailed per-process timings for further analysis.

For timing and overlap, use [`--timeline=PATH`](timeline.md).

## Track compiler commands

Openmktr automatically checks recognized compiler and linker commands on
eligible targets. It compares the expanded commands, shell, working directory,
recipe exports, selected compiler search paths and output identity with the
last successful invocation. Staging paths in `PREFIX`, `prefix` and `DESTDIR`
can change without recompiling a literal compiler recipe. A change to the
expanded arguments, such as `-I$(PREFIX)/include`, still triggers a rebuild.
Other recipe steps that can consume those exports keep the full check.

Openmktr reads recognized compiler depfiles. When a literal single-source
C or C++ `-c` command writes the named target and supplies no dependency
options, Openmktr can add `-MMD -MF` during execution. This collects nested
user headers in the same compile. Direct builds keep the input names and an
identity digest in one per-output record. They discard the temporary depfile
even if compilation fails. A missing or invalid record triggers verification
by rebuilding. Neither `-n` nor `-q` runs a dependency scan. Explicit
dependency options, response files and wrappers bypass automatic collection.
Direct builds honor literal `-MT` and `-MQ` targets and capture inputs before
a later recipe line moves the depfile. Sending dependencies to `/dev/null`
leaves header tracking to the Makefile.
A newly added header that shadows an existing include, or a change in a
system header excluded by `-MMD`, can still require a clean rebuild.

The check skips recipes whose Make expansions could have side effects.
Declare generated headers, response files and compiler binaries as normal
prerequisites when changes to them must force a rebuild. A command string
alone cannot identify an in-place toolchain upgrade. Ninja maintains its own
command and dependency records.

### Manage local records

```sh
omktr --cache-info
omktr --no-cache app
omktr --cache-clear
```

Use `-C DIR` to select the project. The two maintenance operations work
without a Makefile. They cover native no-op and compiler records, leaving
the outputs, exported graphs and managed Ninja state intact. Clearing the
records can cause compiler outputs to be verified by rebuilding them on the
next run. `--no-cache` bypasses the native graph and compiler records for
that run. For Ninja it forces graph conversion and preserves Ninja's own
incremental checks. Use `-B` to request a rebuild.
The compiler cache admits up to 65,536 records per working directory,
shared across concurrent builds. At capacity, existing records can still
be updated. Outputs without a record are rebuilt on their next invocation.
See [eligibility and invalidation](recursive-cache.md).

## Export compiler arguments

```sh
omktr --compdb all
omktr --ninja --compdb=out/compile_commands.json main.o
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

The exporter recognizes literal `cd src && $(MAKE) all` calls, quiet
`echo` and `printf` progress messages, and Automake's source selection and
temporary dependency file conventions. For recognized Automake loops it
inspects `all-am` and the literal subdirectory list without executing the
shell loop. A distributed parser can also have a guarded repair rule
such as `{ test -f out.c && test ! out.c -ot in.y; } || $(MAKE) generate`.
The inspector follows the literal fallback without running the guard.
The two output paths must agree. Computed shell paths and arbitrary guard
commands remain unresolved and count against strict coverage.

An unbuilt child that needs another directory's output can
still fail inspection. Run the build first and repeat the export. Consult
the coverage summary before relying on the result. Recursive export exits
2 when it encounters probable actions but cannot resolve any of them.
Inspect the build subdirectory or provide
the specific compile goals to narrow the request.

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

For editors that parse Make's target database, use `-p` (`--print-data-base`)
in Direct. One example is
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
or `omktr --ninja --check-deps --json main.o`. If `main.c` includes `config.h`
and Make lacks a normal dependency path, the audit names that header and
suggests `-include main.d`. Add the directive after the default goal, rerun
the audit, then edit the header and check the rebuild. An order-only edge does not
propagate header freshness. Automatic tracking can catch edits to previously
observed inputs. An explicit Makefile dependency also orders generated inputs
on the first build and works with other Make implementations.

For Ninja, explicit `.KATI_DEPFILE` metadata takes precedence. If a project
already uses `-MD` or `-MMD` with a recognized `-o`, Ninja consumes a copy
of the depfile in the graph directory. The original stays available for
Makefile includes, and adjacent project files such as `main.d.tmp` stay intact.
Otherwise, the same [automatic header collection](#track-compiler-commands) applies to
eligible single-command rules. Ninja consumes the result in its dependency
log. Use explicit metadata for ambiguous commands.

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
omktr --ninja --check-deps --json --ninja-missingdeps all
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

Follow the [five-minute trial](switching.md#a-five-minute-trial) to check
clean builds, a real edit and quiet repeats in disposable copies. Run
`omktr --compare --help` for the full option list. GNU Make is only needed
in the external comparison environment.

## Migration cautions

**`-i` executes recipes and ignores errors.** Change older preview scripts to
`-n`. Direct previews can still run recursive and `+` lines. Managed previews
skip those lines. A managed preview can check the recorded command and
discovered inputs from a literal compiler invocation. Without usable evidence
it can list extra work. A managed `--why` query skips Ninja's own dry run
if an output directory is missing. Both paths may run Make functions.
See [ordering and status](make-semantics.md#ordering-and-status) for exit
codes, timestamps and inherited options.
