# Try one Makefile, then decide

Keep your working build command and source tree. Try a single goal in a
disposable tree first. The [tested scenarios](tested-features.md) record
the specific modes, jobs, versions and reference checks. Pick Direct for
a first trial. Include conversion cost when assessing a repeated Ninja build.

## Run a Make command unchanged

Replace the executable name in your usual build. Keep the working directory,
Makefile, target names and variables. For example, `make -C project build` becomes
`omktr -C project build`. The word `build` is always a Makefile goal.

```sh
omktr -C project --check-compat build
omktr -C project -j1 build
omktr -C project build
```

The first command checks the selected graph. The second runs serially. The
third uses automatic parallelism unless a job count is inherited. Repeat the
build, edit a header and exercise a failure path before changing CI.
`$(MAKE)` calls use the same executable. For scripts with a configurable build
tool, set `MAKE=omktr` in that script's environment. Hard-coded executable
paths still select the named program. Installation leaves `make` untouched.

See [job limits](make-semantics.md#job-limits) for nested builds and
[compiler tracking](build-tools.md#track-compiler-commands) for the first
use of existing outputs.

## A five-minute trial

Use a trusted project in a comparison environment with Python 3.11+, Clang,
Ninja and an independent GNU Make executable. The example calls that executable
`gmake`. GNU Make is used only as the external reference.

```sh
trial=$(mktemp -d)
mkdir "$trial/project"
printf 'old\n' > "$trial/project/input"
printf 'all: result\nresult: input\n\t@cp input result\n' > "$trial/project/Makefile"

omktr --compare --make gmake --source "$trial/project" \
  --artifact result --replace input old new --expect-rebuild result \
  --measure 20 --edit-at 5 --jobs 4 --output "$trial/evidence"
```

The comparison warms separate GNU, Direct, managed and standalone trees.
It checks a quiet repeat, edits the actual bytes in those copies, checks
the requested rebuild and compares the results to a clean GNU build after
the edit. It then checks a second quiet repeat. For a closer look, compare
`"$trial/evidence/migration/edit/direct/result"` with
`"$trial/project/input"`. Only the copy should contain `new`.

A successful correctness comparison enables the optional timing sequence.
It starts with fresh build directories and rotates invocation order. Each
measured directory receives the edit before its fifth build. Totals include
generation and launcher execution. Configuration, file edits and hash checks
are outside the timer. The summary shows cumulative milliseconds at calls
1, 5, 20, 100 and the last call when those calls are reached. A sustained
lead means the first call after which total time stayed below GNU through
the end of **this** sequence. A single sequence is exploratory. Repeat
independently before changing a team default. No mode is changed for you.

## Use your own project

Run from outside a pristine source tree and select a new evidence directory.
The helper copies the tree and checks its original hashes. Directory symlinks
and links outside the tree are rejected. Comparison runs real recipes.
Absolute paths can still write outside the copies.

- Repeat `--target GOAL` for multiple goals. List every required artifact with repeated
  `--artifact PATH_OR_GLOB`. Quote globs. One match cannot substitute for
  another pattern. Use `--optional-artifact` only for patterns allowed to
  have no matches. The complete observed set must still match the reference.
- Use `--replace PATH OLD NEW` for a unique text match, `--write PATH TEXT`
  for an entire UTF-8 file, `--delete PATH` for a removed file, or
  `--touch PATH` to advance a timestamp. Each path can be changed once.
  Repeat `--expect-rebuild PATH` to specify the exact expected set.
  Timestamp-only probes can miss an undeclared dependency shared by every
  engine. Select an edit that changes output bytes. Omit mutations to
  check quiet rebuilds. For longer sequences use `--manifest PATH` as
  described in `validation/incremental/README.md` in the source distribution.
- Exit 1 indicates a correctness failure. Exit 2 indicates incomplete
  evidence or invalid arguments. Exit 3 indicates unnecessary work alone.
  Read the first failing phase, output digest and log path, then inspect
  `report.json` and `commands.json`. Fix a failure in the GNU incremental
  build before using that result as a reference.
- `--preview-share` prints a minimal JSON object at the end of the run.
  `--share-report "$trial/summary.json"` writes it to a new file outside
  the pristine tree. Only relative artifact names, case IDs, tool versions
  and digests, job count, differences and failure indicators are included.
  Review names and hashes before sharing. Logs, full reports, source and
  environment can contain private information. Nothing is uploaded.

Inspect unexpected work with [`omktr --why TARGET`](build-tools.md#explain-and-measure).
It skips recipes but may still evaluate Make functions such as `$(shell ...)`
and `$(file ...)`. To roll back this trial, return to the original tree and
repeat its existing build command. No system replacement, shell alias or
Makefile edit is required. Keep the disposable evidence for diagnosis.

## Upgrade and roll back a verified archive

Check the published archive digest before extracting. A plain
`sh install.sh "$HOME/.local"` install refuses occupied commands. For
side-by-side versions, start with an unused user-owned prefix and Python
3.11+. Run the first command from each verified release directory.

```sh
prefix="$HOME/.local/openmktr"
sh install.sh --versioned "$prefix"
"$prefix/bin/omktr" --version
```

To select a previously installed version or remove an inactive one, use
the actual version numbers in `"$prefix/lib/openmktr"`.

```sh
sh install.sh --switch "$prefix" v1.0.0
sh install.sh --remove "$prefix" v1.0.1
```

The installer verifies file inventory, payload digests and executable
permissions before switching the active release. The current installer
also recognizes v0.15.0 archives. It restores the `omktr-compare` and
`omktr-workspace` command links when switching back to that layout and
removes those installer-owned links when activating a newer layout.

An interrupted upgrade can leave an inactive staged version. Retry
`--switch` after verifying that directory. Commands already owned by
another install are refused. A modified release directory or
unknown file prevents removal. If other releases exist, switch first.
Removing the last active release unlinks its commands. Stop builds using a
release before removing it. These local checks assume a user-controlled
prefix and a trusted archive. They do not authenticate downloaded software.

Release tar and gzip headers use `SOURCE_DATE_EPOCH` (default zero, a
nonnegative 32-bit count of Unix seconds), sorted paths and fixed file
permissions. The packager omits randomized loader addresses. These controls
make identical payloads repeatable with the same compression toolchain.
They do not establish reproducible compilation across hosts.
