# Differential incremental correctness

This external campaign compares GNU Make, Direct, managed `omktr --ninja` and standalone Ninja
from equivalent disposable source copies. It supplements `tests/correctness.py`,
`tests/make_compat_regressions.py`, and the release-build campaign. GNU Make is
installed only in an external comparison image; the portable image and runtime
remain GNU-free.

The external gate also runs [Make interoperability checks](make_interop.py).
These compare exit status and recipe effects for literal targets, recursion,
preview, query, error handling and reverse order. Mixed GNU Make and
Openmktr parents and children share two slots over both pipes and FIFOs.

The [results](RESULTS.md) record the original interruption recovery failure and
the passing serial and parallel reruns after its fix in both Openmktr modes.

```sh
docker build -t openmktr-test .
docker build -f validation/incremental/Dockerfile -t openmktr-incremental .
mkdir incremental-evidence
docker run --rm -v "$PWD/incremental-evidence:/evidence" openmktr-incremental
```

Or on a POSIX campaign builder with Python, Clang, GNU Make and Ninja:

```sh
python3 validation/incremental.py --omktr /path/to/omktr \
  --output /path/to/new-evidence-directory
```

`--project explicit --case shared-header` selects a focused run. Run the full
manifest at `--jobs 1` and the default `--jobs 4` when qualifying a release.
Every invocation requires a new output directory. All generation takes place
inside copied trees. Original source content hashes are verified after each case.

The checked-in projects are representative **fixtures**, not third-party release
compatibility claims: an explicit C dependency graph, a compiler-depfile graph,
and a recursive Makefile graph. Each covers no changes, one changed C source,
a shared header, a generated header's input, a newly discovered header dependency,
a deleted object, tracked flags, an included Makefile's graph change, and recovery
after interruption. Flags are tracked by `flags.mk` prerequisites: GNU Make does
not automatically rebuild merely because a command-line variable changed.

For an individual project see the [migration guide](../../docs/build-tools.md).
`--source` with `--artifact` builds a temporary campaign definition. Add
`--touch` to advance an existing file's timestamp in each disposable copy.

Each scenario has an independent warm baseline. The managed lane uses
`omktr --ninja`. The standalone lane validates or regenerates the graph with
`omktr --emit-ninja=.` before executing `sh ninja.sh`. It observes target hashes, nanosecond mtimes, sizes and inodes,
so rewriting identical bytes is still recorded as work. Controlled input edits
advance beyond existing timestamps and wait for wall time, including coarse
timestamp filesystems. It compares target sets without relying on parallel log
ordering, checks compiler depfile coverage, checks settled no-op builds, and
compares deterministic artifacts against a fresh GNU Make build of the mutated
sources. The clean oracle catches invalid reuse even when both incremental
engines miss the same dependency.

Interruption is synchronized with a marker written **after** a recipe damages an
object. The runner sends SIGINT to the build's entire process group, waits for
termination, and kills any remaining descendants. Recovery work is measured
separately from work completed before interruption. There is no arbitrary
interrupt timing or modification to production sources to inject a failure.

## Evidence and release policy

`report.json` records selection, tool paths/versions/digests, the explicit build
environment, source hashes, target sets, artifact hashes, dependency coverage,
and defect categories. `commands.json` and per-phase logs preserve commands,
directories, statuses, timing, generation and execution output. Trees and
per-case `result.json` files remain available for diagnosis.

| Exit | Meaning | Release policy |
| --- | --- | --- |
| 0 | Selected checks passed | Evidence applies only to the selected scope |
| 1 | Missed rebuild, stale/missing deterministic output, missing dependency, or failed recovery | **Block release** |
| 2 | Incomplete run, failed baseline/oracle, missing tool or other infrastructure error | **Block release; validation incomplete** |
| 3 | Only unnecessary rebuilding | Performance defect; report separately |

CI runs the complete fixture manifest; release publication depends on this
check. No baseline snapshots or known-failure exemptions suppress missed rebuilds.
A baseline no-op that recompiles is a performance defect, even if output bytes
are unchanged. A successful exit from a build alone is never acceptance evidence.

## Add real campaign projects

Use `--manifest path/to/projects.json`. Its top-level `projects` list can share
fields through `defaults`; project fields override defaults. Source paths resolve
relative to the manifest. Point each project at a pristine pinned source tree,
not an existing build directory. Do not copy absolute build paths or cache files
from prior builds. No original tree is edited. Controlled scenario edits apply
only to disposable copies and must not be used to repair third-party sources.

Each project supplies:

- `name` and `source`, identifying the pinned configuration and pristine tree.
- `prepare`: optional arrays of command arguments for identical configuration in
  each copy. These commands must not compile project outputs or depend on tree
  location. Use the same compiler, linker, flags, environment, and targets.
- `args`: build arguments (default `["all"]`), including any `-f` selection,
  assignments and targets. `{make}`, `{omktr}`, `{cc}`, and `{python}` expand
  in command arguments. `--env NAME=VALUE` records explicit environment overrides.
- `artifacts`: exhaustive relative glob patterns for recipe-produced outputs to
  compare, including generated headers, objects, libraries and executables. The
  set must exclude graph files, caches and depfiles. Empty baselines fail.
- `deterministic`: optional subset of those patterns for byte comparison;
  defaults to all artifacts. Establish determinism before excluding artifacts;
  document exclusions in the campaign record. At least one hash check is required.
- `dependencies`: depfile paths mapped to required prerequisite paths. The current
  parser accepts Clang depfiles with line continuations and whitespace-free paths.
  Escaped spaces and other dependency formats need an adapter before use.
- `cases`: named scenarios with `changes` and optional exact required `expected`
  target lists. Changes use `path` and `action` (`write` with `text`, `replace`
  with unique `old`/`new`, or `delete`). `prime` optionally changes inputs and
  warms new dependencies before the measured edit. Case `dependencies` can
  override expected depfile coverage after graph changes.
- `interrupt`: optional `arm` and `marker` paths for a project-specific synchronized
  failure injector. Supply this only when the build supports observable recipe
  synchronization. A missing marker fails validation; it never silently skips.

Instrument projects whose recipes restore output mtimes: filesystem observation
cannot detect a byte-identical rewrite that also restores inode and timestamp.
Dependency coverage checks only declared probes; completeness depends on an
exhaustive artifact list and representative mutations. Do not infer coverage of
all external campaign projects from the bundled fixtures. Pin source/archive
digests and configuration in the external campaign record, qualify each adapter,
and retain a full nine-scenario report per representative release configuration.

The GNU-free harness self-tests inject missed work and excessive work and check
that the clean oracle catches stale outputs:

```sh
python3 tests/incremental_campaign.py
```

## Switch checks and performance policy

The [switching guide](../../docs/switching.md) covers repeatable mutations,
required and optional artifact patterns, the cumulative timing sequence,
and the local shareable report. In a manifest use `optional_artifacts` for
patterns that may have no matches. The exact output set is compared even
when `deterministic` narrows the files checked byte-for-byte. The first
baseline, the baseline repeat, the changed build and the settled repeat
must all match their respective reference. Timing supports no-op and
ordinary edits. Select a case without priming or interruption.

The three CI workflows call `sh validation/incremental/check.sh openmktr-test`
with the corresponding tested base image. The external image runs
`gate.py` for both one and four jobs. The reviewed fixture baseline has
zero extra work. An exit 3 triggers one fresh repeat of the full workload.
Matching extra actions on the same output, phase, case and mode block
the gate. A one-off difference is reported as inconclusive. Any correctness
or infrastructure failure still blocks. The original reports, repeat,
gate summary and generated tested-scenario matrix are retained together.
CI uses `gate.py --archive` to preserve literal filenames such as `a:b`
inside `qualification.tar.gz`, including partial evidence on failure.
After downloading the artifact, run `python3 -m tarfile -l qualification.tar.gz`
to list its contents. Use `--output` for an unpacked local run.

An installed CLI probe also verifies all four comparison statuses and the
allowlisted report. The portable `python tests/migration.py` checks invalid
arguments, artifact coverage, timing calculations and status handling.

To replay a particular schedule, use the following in the oracle image.

```sh
python validation/incremental/parity.py --make gmake --omktr /workspace/omktr \
  --jobs 4 --case grouped --seed 42 --output /evidence/replay-42
```

The runner permutes declared independent ready siblings deterministically.
It records the seed, declaration order, actual actions, command statuses,
outputs and hashes by mode. Seed order never crosses `.WAIT` or reorders
a serialized list. Negative and repaired prerequisites, barriers and
serial controls run alongside the shuffled peers in the unfiltered gate.
An intentionally broken consumer must reach its expected failure. A compiler
or launcher error cannot satisfy this check.

On a dedicated performance machine, add `--baseline /path/to/omktr` to
`python validation/incremental/gate.py --output /evidence/full`. Build the
two executables with identical toolchains and flags. This invokes the
existing paired synthetic benchmark for Direct, managed and standalone,
with seven pairs per scenario, two warmups, alternating order, absolute
times and bootstrap intervals. Supported timing regressions trigger a fresh
full run. Only the same confirmed timing regression blocks this optional
check. A confidence interval spanning zero or an unconfirmed anomaly is
inconclusive. This experiment is separate from the stricter
`benchmark_ninja.py --require-no-regression` acceptance policy.

## Pinned upstream release trials

Supply both archives named by the `make` and `sqlite` entries in
[dependency-campaign.json](../dependency-campaign.json). Use a native
Chimera oracle image with Python 3.14, Clang, Ninja and GNU Make. Run
unprivileged, offline, with a new disposable writable evidence directory.

```sh
python validation/incremental/releases.py --archives /archives \
  --omktr /workspace/omktr --output /evidence/releases
```

The runner verifies archive hashes and works on unmodified copies. GNU
Make 4.4.1 exercises configured recursive builds, a static archive, an
edited leaf timestamp and generated configuration header. SQLite 3.54.1
exercises an amalgamation, a public header and a custom compiler command.
A common Clang file-prefix map removes the absolute checkout from SQLite's
`__FILE__` strings. Each variant builds at both job counts, repeats, touches
one leaf and one header in sequence and checks the resulting changed target
sets and hashes against clean GNU outputs. A tiny Make recipe and SQLite
query exercise the built and staged-installed executables. These are smoke
tests. They do not establish a complete upstream test-suite pass.

### Regressions for the default command

The same runner accepts three more releases through `--project`. Use the
BusyBox pin from the campaign manifest and the bzip2 and musl pins in
[releases.py](releases.py). Supply Perl with the POD utilities, Linux
headers, and a `gcc` name pointing to Clang in the disposable oracle's
`PATH` for recipes that use that spelling. Limit the container CPU set to
the desired budget. The reference uses one job per available logical CPU.
Openmktr receives no options or goals for the build and repeat checks.

```sh
python validation/incremental/releases.py --archives /archives \
  --omktr /workspace/omktr --output /evidence/defaults \
  --project busybox --project musl --project bzip2
```

The checks compare output sets and bytes at the same working path and
reject rewrites on unchanged builds. BusyBox must generate its HTML and
run the echo applet. The musl inventory includes startup objects and `.lo`
files. bzip2 must install without recompiling. A private-header version
edit in a disposable copy must match a clean build containing that edit.
The recorded archive hashes identify the inputs and do not verify signatures.

## Candidate architectures

Binary publication remains restricted to Linux x86_64. Record a request
for another platform with its architecture, musl version, example workload
and available native test hardware. When a native AArch64 runner is
available, build `omktr`, `omktr-static` and the unit binaries there and run
`python validation/qualify_aarch64.py`. It requires AArch64, checks capsule
atom and graph tests, verifies both ELF layouts, checks the installed
helpers and compares compiler output in all three modes. It does not
publish anything. Keep the actual native test log and candidate hashes
with the platform request before proposing distribution support.
