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

For fish, save `omktr --completion=fish` output to
`~/.config/fish/completions/omktr.fish`. For zsh, save
`omktr --completion=zsh` output to an `_omktr` file in `fpath` before
running `compinit`. Completion invokes `omktr --complete`. It scans simple
literal labels in the first local Makefile up to 4 MiB, ignores symlinks and
never evaluates Make code. Included and computed labels require `--targets`.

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
literal single-source `-c` actions with common compiler names and optional
`ccache` or `sccache`. It skips shell pipelines, response files, unrecognized
wrappers and other commands, reporting a count on stderr. It does not descend
into recursive recipe invocations. Run it in the child directory as needed.
Only point the output option at a file you intend to replace.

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
a real content mutation. Use `--manifest PATH` for replacements, deleted
outputs, interruptions and explicit expected rebuild sets. See
`validation/incremental/README.md` in the source distribution.

## Migration cautions

**`-i` now executes recipes and ignores errors.** Switch old preview scripts
to `-n` before upgrading. `-B` forces recipes even for existing outputs.
`-rR` disables built-in rules and default compiler variables. `-Otarget`,
`-Oline`, `--file`, `--makefile` and `--directory` are accepted. A literal,
unconditional `.RECIPEPREFIX := >` changes the command prefix for following
rules in that parsed file. An empty assignment resets the tab prefix.
Use tabs for prefixes computed across includes or conditional branches.
