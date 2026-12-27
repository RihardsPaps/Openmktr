# Persistent incremental workspaces

`omktr --workspace` keeps a stable source/build location across release-directory
changes. Unchanged source bytes retain their workspace timestamps, so Ninja can
reuse objects and its dependency/build logs. Changed sources, headers and recipes
still rebuild. Python 3.14 or newer, including its standard-library `lzma` module,
is required for these optional commands.

## Build and upgrade

For a prepared source tree with a Makefile:

```sh
omktr --workspace run --name my-project --source /sources/project-1.0
omktr --workspace run --name my-project
omktr --workspace run --name my-project --source /sources/project-1.1
```

The first command synchronizes the source into the managed workspace and runs
`omktr --ninja`. The second runs incrementally in the existing workspace. The third
synchronizes the new prepared release into the same location, retaining unchanged
inputs and outputs. The original source directories are not modified. Use the
same name across versions; the name is a project identity supplied by the caller.

To run a particular goal or change the job count, put a **complete command**
after `--`, including the executable. The first word is the program to run.
For example, use `-- omktr --ninja -j16 all` for Ninja or `-- omktr -j16 all`
for Direct. Omitting the separator and command runs `omktr --ninja`. The
`--mode` option belongs to `omktr --workspace diagnose`.

```sh
omktr --workspace run --name my-project -- omktr --ninja -j16 all
omktr --workspace path --name my-project
omktr --workspace status --name my-project
```

`path` restores a packed workspace before printing its working directory.
`status` inspects metadata without restoring it. Always run managed builds through
`workspace run` so that the ownership lock also protects them from compression.

For an out-of-tree configure build:

```sh
omktr --workspace run --name my-project --source /sources/project-1.0 \
  --out-of-tree \
  --configure '"$OMKTR_WORKSPACE_SOURCE/configure" --enable-dependency-tracking'
```

The configure command runs in the stable build directory, then `omktr --ninja`
runs there. Configuration runs again when prepared source contents or the
configure command change. An unchanged configuration is reused. The selected
layout and configure command are retained for subsequent runs.

`OMKTR_WORKSPACE_SOURCE` and `OMKTR_WORKSPACE_BUILD` identify the stable directories
inside commands. `OMKTR_WORKSPACE_TOOL` identifies the calling Openmktr executable.
`--configure` is an explicit POSIX shell command; commands after `--` are passed
as an argument vector. Exit statuses and cancellation are forwarded.

## Check tools and measure a build

```sh
omktr --workspace diagnose --mode managed
omktr --workspace run --name my-project --source /sources/project-1.1 --measure
omktr --workspace status --name my-project
```

`diagnose` reads the running binary's `--version-json`, compares it with
`omktr` on `PATH`, reports the helper and Python paths, locates Ninja, and
checks compiler names and job limits. It can identify common compiler wrappers
without executing the compilers. Select `direct` (the default), `managed` or
`standalone` to see whether the selected mode needs Ninja. The diagnostic
itself needs the workspace helper and Python. A binary-only installation can
still report its own identity with `omktr --version-json`.

`status` shows `last_sync` with copied and retained source counts,
`selection` with the names of changed configuration fields, and `last_build`
with success, profile transition, sync, configure and build timings in
nanoseconds where available. The latter excludes post-build reporting.
`--measure` works with the default managed build or `-- omktr --ninja` followed
by goals and an optional `-jN`. It snapshots file metadata, then checks
changed outputs in the appended Ninja log against `--compdb=-` and
`--why --json`. Use it on trusted trees. Make expressions, including
`$(shell ...)`, can run again during inspection.

`work` counts changed top-level outputs from recognized compiler, simple link
and other commands. Multiple outputs can share a command. A command inside
a submake remains opaque. Unchanged or missing logged outputs contribute to
`uncertain_outputs`. A rotated log or failed inspection can leave
`measurement_error`. A zero count by itself cannot establish time saved.
Compare with a matching build using the same flags and source.

### Optional memory budget

```sh
omktr --workspace run --name my-project --measure \
  --memory-per-job 536870912 --memory-budget 2147483648
```

This estimates one 512 MiB slot per job with 2 GiB available. The helper
uses the smaller of that budget and the visible cgroup v2 memory headroom,
then accounts for CPU affinity and quota. Supply `--memory-budget` if
`memory.max` is unlimited or unavailable. An inherited jobserver, explicit
parallelism or custom build options take precedence. A budget below one slot
still permits a single job. The estimate only sets `-j` on this managed
invocation. It cannot enforce a memory ceiling or predict a large linker.

`last_build.job_policy` shows which limits applied. On Linux,
`peak_child_rss_kib` reports the largest child high-water mark, including
any configuration and measurement helpers. With `--measure`,
`estimated_ready_wait_ms` sums time from last known input completion to
logged start across outputs. This includes scheduler overhead and can
overstate waiting when dependencies are missing from the inspected graph.
The [experiment notes](workspace-experiments.md) give measured examples and
instructions for checking graph size, preserved timestamps and recipe reads.

## Configuration and dependency correctness

Workspace names exclude versions. Separate profiles isolate compiler executable
identities, compiler/linker flags, architecture, sysroot, USE/ABI settings and an
optional `--context` value. Switching back to an earlier configuration selects
its retained profile. A newly selected configuration needs a prepared `--source`
tree. Compiler and source identities include ctime, so preserving only mtime does
not hide a content change.

Set `CC` and `CXX` to the actual literal compiler invocations; the defaults are
`clang` and `clang++`; both selected commands must be identifiable. For dependencies outside the prepared tree, SDK contents,
auxiliary tools, or compiler choices overridden inside a Makefile, use complete
build prerequisites and a `--context` value that changes with those inputs.
The standalone frontend cannot infer arbitrary external dependency changes.
Portage additionally keys profiles on installed build-dependency identities.

Source synchronization copies changed files, removes inputs removed from the
prepared tree, preserves unchanged file timestamps, and advances changed inputs
beyond existing workspace timestamps. It leaves generated files available for
incremental builds. Managed source copies are build state: make source edits in
the supplied source tree and synchronize it again.
Relative input ages are retained, so current distributed generated sources do
not spuriously regenerate. When an incoming regular file is unchanged, derived
changes made to its workspace copy by the build are retained. Directory mode
changes preserve generated files inside that directory.
Adding, removing or retargeting source symlinks starts a clean build at the same
workspace paths. This also covers directory and external links: their referents
can be older than retained outputs, and external timestamps are left intact.
Unchanged links retain incremental state, including after compression/restoration.

Build rules must describe their inputs, including generated headers and compiler
dependencies. Use explicit prerequisites or `.KATI_DEPFILE`, and enable Automake
dependency tracking. Scheduled workspace recipes with depfiles follow Ninja's
complete dependency information. Workspace recipe identities also ensure that a
changed recipe can rebuild an existing output even when declared prerequisites
are older. Identities are compared as full bytes and updated only on successful
execution; storage filename hashes are not used as equality proofs.

The workspace root defaults to `${XDG_CACHE_HOME:-$HOME/.cache}/openmktr/workspaces`.
`--root DIR` or `OMKTR_WORKSPACE_ROOT` selects another cache. Sources and the
managed cache must not overlap. Cache metadata belongs to its build user.
Cache roots must not be writable by other users. Package and profile metadata
directories are private, including when build commands use a permissive umask.

When switching contexts, the new profile becomes active only after its source
has synchronized. If synchronization fails or is interrupted, builds and
packing for the affected profile stop until you retry with `--source`.
For the active profile, `status` shows the pending synchronization. Retrying
can use another prepared release: partially introduced inputs are tracked and
removed when absent there. Copying uses private staging outside the build tree,
so interrupted temporary files cannot become accidental build inputs.
Recovery rebases all regular input timestamps and retries configuration, allowing
a conservative rebuild after the incomplete synchronization.

## Compress inactive workspaces

Active workspaces stay expanded for fast incremental runs. Pack an inactive
workspace, including its source, generated files, objects and Ninja state:

```sh
omktr --workspace pack --name my-project
omktr --workspace status --name my-project
omktr --workspace run --name my-project
```

Packing defaults to XZ and reports original and compressed byte counts and the
selected format. Use `omktr --workspace pack --name my-project --compression=zstd`
for Zstandard level 3, or `--compression=xz` for XZ preset 6. The same option
applies to `gc`. Zstandard uses Python's optional `compression.zstd` module when
available. Distributions that omit it, including stable Alpine, can provide the
distribution `zstd` executable instead. That backend uses an unnamed temporary
tar file, so it needs additional temporary disk space. Both backends read the
same archives and retain checksum, restoration and atomic publication checks.
The reference image checks both standard-library compression modules.

The archive format is recorded with the workspace; archives without that field
are restored as legacy XZ workspaces. Existing archives are converted only when
you restore and explicitly repack them. An unknown format fails without replacing
expanded files. The mixed source/object measurement in
[compression-results.json](../validation/compression-results.json) found Zstandard
archives about 38% larger. This exceeds the 25% default-selection limit, so XZ
remains the default despite faster packing and restoration in that workload.
The next `run` automatically restores the workspace at the same absolute paths.
File modes, symlinks and nanosecond timestamps are restored, allowing existing
objects and Ninja dependency logs to remain useful. For a Portage Ninja
compile followed by a Direct test or install, the restorer records the old
and new file identities in `restore-identities` beside the content directory.
A compiler receipt can be refreshed only if the command, output and tracked
inputs still match the verified files. Changing or replacing one after
restoration invalidates that match. Compression and restoration
add cold-start work; packing is an explicit maintenance operation rather than a
step on every hot no-op build.

To pack all eligible profiles that have been unused for an hour:

```sh
omktr --workspace gc --idle-seconds 3600
```

`gc` skips locked builds and active Portage owners. It compresses retained state
without evicting it. `unpack --name NAME` explicitly restores a workspace.
Portage hooks refresh the idle age on phase entry and installation completion,
so a long successful build is not treated as idle immediately after it finishes.

Every archived file is read back and verified before expanded files are removed.
The archive is published atomically and checksummed; restoration validates its
inventory, file contents and paths in a private staging directory before
publishing the expanded tree. Corruption fails visibly and retains the archive.
Archives cannot write through symlink parents or paths outside the workspace.
Hard-linked outputs and special files are rejected without removing the expanded
workspace; compression currently supports regular files, directories and symlinks.

## Opt-in Portage profile

The supplied profile targets native EAPI 8 Make-based packages whose build phases
use `S` and `B`. Portage still unpacks and prepares each version normally; a
post-prepare hook synchronizes those prepared bytes into a version-independent
workspace before configuration. Configuration, tests, staged installation and
merge retain their normal Portage lifecycle. `WORKDIR` and `${D}` are unchanged.
See the [Gentoo variable reference](https://devmanual.gentoo.org/ebuild-writing/variables/index.html)
for their roles.

Create a cache owned by the Portage build user, then select the installed
`portage/examples/openmktr-workspace` environment for individual packages through
`package.env`, as described in the [adapter guide](../packaging/gentoo/README.md).
Merge the accompanying `openmktr-workspace.bashrc` snippet into
`/etc/portage/bashrc` to load phase hooks for selected packages. Environment
files contain variable settings; Portage's shell hooks load the functions.
The example enables Ninja compilation and Automake dependency tracking. Known
disabled Automake tracking is rejected before compilation.

The key uses category, package name, slot and target, plus configuration/compiler
and installed dependency identities. `PV`, `PVR`, `PF`, and the versioned
`WORKDIR` path do not select a new workspace. Source preparation and configuration
still apply the new version's actual source and settings. Active ownership is
checked against Portage's build-directory lock, including before each subsequent
source phase; another version cannot silently replace an active build's sources.

Existing custom phase hooks must be merged with the example hooks. Packages
using additional versioned build paths, hard-coded `WORKDIR` paths, custom
lifecycle cleanup, or incomplete dependencies need package-specific qualification.
The integration remains opt-in; it does not enable packages or edit host Portage
configuration during installation.

After Portage finishes, idle cache maintenance can run as the cache owner:

```sh
omktr --workspace gc --root /var/cache/openmktr/workspaces --idle-seconds 3600
```

Maintenance invoked by root for a cache owned by the build user drops privileges
to that owner. New builds must run as the cache owner. Unselecting the environment
restores the package's normal workspace lifecycle; retained state stays available
until explicitly removed by its owner.

The Portage manager can enumerate all retained configurations. The underlying
`omktr --workspace list --root DIR` returns JSON without creating missing workspaces.
`status`, `pack`, and `unpack` accept `--profile ID` to inspect or maintain a retained
configuration without changing the current build profile. Copy `profile_id`
from `list` or `status`. The full `profile` path from `status` also works in
that same workspace. Both `list` and `gc` accept `--name PROJECT` to limit the
operation to one project. Omit it to process all projects. A new context
requires `--source` before it can become current. Existing locking and
cache-owner checks apply. See the Gentoo guide for interactive management.

## Measure retained work and control storage

`omktr --workspace status --name PROJECT` reports `last_sync`. It counts copied
files and bytes, retained input files and bytes, removed entries and the reason
for starting cold. Retention measures avoided input copies. Compiler work and
elapsed time depend on the project. `selection.changed` names the configuration
fields that differed on the last profile switch without exposing their values.

```sh
omktr --workspace storage
omktr --workspace gc --idle-seconds 86400 --compression zstd
omktr --workspace prune --max-bytes 10737418240 --idle-seconds 604800
```

Use the same `--root` as the builds. The manager also offers a Storage view.
Storage reports logical regular-file bytes per profile, allocated bytes,
compressed archive bytes and the difference from the original packed data
where recorded. Allocation counts hard links once per profile and excludes
directories and symlinks. `protected` groups profiles by reason and reports
counts and bytes. Categories can overlap. `packable` identifies expanded,
idle, noncurrent profiles eligible for separate compression. `minimum_bytes`
is the logical size after removing all eligible archives. Locked packages
appear in `busy_packages` with unknown size and make the minimum unknown.

`gc` packs idle workspaces. `prune` previews removal from oldest to newest
until the budget is met or eligible archives run out. Optionally scope
`storage` or `prune` with `--name PROJECT`. Only idle, packed, noncurrent
profiles with no active lease or pending synchronization are eligible.
Review the `selected` list and copy the returned `review_id`. Repeat the same
prune command with `--apply --review-id ID` **only to permanently delete**
the selected archives and profile metadata. The helper locks packages and
recomputes the selection. A changed inventory or selection invalidates the
review ID. The original scripted `--apply` form without an ID uses the current
selection. `within_limit` remains false when protected profiles exceed the
budget or busy packages prevent a complete inventory.

## Inspect recipe storage in an ordinary managed tree

```sh
omktr --workspace tree-storage --source /path/to/checkout
```

This reads `.openmktr/ninja` in the selected checkout, independently of the
persistent workspace cache. The report separates regular-file payload bytes,
allocation, live recipe descriptors and live packs. Review
`collection.candidate_descriptors` and `collection.candidate_packs`. To
permanently remove those entries, repeat the same command with
`--collect-review ID` using `collection.review_id`. Skip collection if you
keep private copies of old graphs outside the generation store.

Collection requires exclusive access to both the build and generation writer
locks and a single ordinary, verified graph layout. It marks references from
every retained generation, including old launchers with active reader leases.
It removes unreachable descriptors before their sealed packs. Success records
and unknown regular files stay intact. After an interruption, request a new
preview. Unsupported layouts and busy locks yield `collection_unavailable`.
