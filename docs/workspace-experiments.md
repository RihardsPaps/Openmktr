<!-- SPDX-License-Identifier: MPL-2.0 -->

# Workspace experiments

These opt-in commands measure a selected checkout. The two scripts live in
the source repository. Run on trusted inputs in a disposable environment.
Copying sources or setting a staging path cannot contain arbitrary commands.
Even inspection evaluates Make expressions. Keep generated reports private
if source names or configuration diffs are sensitive.

The examples below are individual observations from Chimera Linux containers
on a shared development host. They establish what the probes can detect.
Use repeated, matched measurements on your own workload to choose settings.
The workspace, managed and Direct build defaults remain unchanged.

## Memory and recipe storage

See [workspace options](workspaces.md) for `--measure`,
`--memory-per-job` and `tree-storage`. In a 512 MiB container with two CPUs,
four independent commands each allocated 64 MiB, waited 40 ms and wrote a
file. Each job requested a 96 MiB estimate.

| Available budget | Jobs | Managed build | Sum of estimated ready waits | Largest child RSS |
| --- | ---: | ---: | ---: | ---: |
| 96 MiB | 1 | 531 ms | 667 ms | 76,020 KiB |
| 192 MiB | 2 | 272 ms | 240 ms | 76,036 KiB |

Those RSS values describe individual children. Concurrent jobs can consume
more in aggregate. The regression suite also exercises a recursive failure
and retry under one inherited FIFO token and checks the exact returned token.

A separate run built 1,001 configurations by changing one included value,
holding a shared lease on the first generation. Collecting stale descriptors
and sealed packs every 100 edits left three live descriptors and 16,384
allocated regular-file bytes after every collection. Allocation immediately
before collection was 417,792 bytes at edit 100 and 425,984 bytes thereafter.
The retained first launcher rebuilt the original value. Disk allocation
depends on the filesystem. Set `OMKTR_TEST_RECIPE_RETENTION` to repeat the long test.

```sh
OMKTR_TEST_RECIPE_RETENTION=1 python tests/workspace.py \
  Workspace.test_collect_recipe_packs_preserves_readers_and_rejects_changed_inventory
```

## Inspect graph shape

```sh
omktr --workspace graph --source /path/to/tree -- all
```

The report counts unique edges including order-only prerequisites. Depth is
the number of layers removed from leaves to goals. Width is the largest
layer. It also reports unresolved nodes, the stack soft limit, serialized
explanation size and the size of an existing managed Ninja file, if present.
Resolution must succeed first. Runtime submakes and scheduler parallelism
fall outside these counts.

With an 8 MiB stack, 1,500 edges in a chain gave depth 1,501 and width 1.
The same edge count in a fan-out gave depth 2 and width 1,500. Their
explanations occupied 713,955 and 379,894 bytes respectively. Neither case
demonstrated a failure requiring stack changes.

## Find edits hidden by timestamps

```sh
python tools/workspace_lab.py verify --source /path/to/tree \
  --goal all --state /tmp/my-project-snapshot.json --record
python tools/workspace_lab.py verify --source /path/to/tree \
  --goal all --state /tmp/my-project-snapshot.json
```

The first invocation creates a new snapshot outside the tree. The next
hashes regular project files named as prerequisites in the selected graph,
including generated prerequisites if present. It reports changed bytes,
added and removed names, identical rewrites, skipped paths and bytes hashed.
A changed digest at an identical mtime returns 1. Errors return 2.
This is a diagnostic and never marks build outputs fresh.

Replacing `initial\n` with `altered\n` and restoring a whole-second mtime
left the stale output in both Direct and managed Ninja. Verification flagged
the changed input in both trees. Initial recording read 8 bytes in 4.5–4.8 ms.
Comparison read 16 bytes, including the newly built output, in 4.3–6.9 ms.
Python CPU was 1.0–1.4 ms, excluding engine subprocesses. The fixture also
checks a copied tree and unchanged content with a newer mtime.

## Audit reads in a disposable build

```sh
python tools/workspace_lab.py audit --source /path/to/prepared --artifact result
python tools/workspace_lab.py audit --source /path/to/prepared --artifact result --managed
```

Use Linux with `strace` and tracing permission. Start from a fresh tree
without symlinks or managed state. Repeat `--artifact` for each output to
compare and `--goal` to select goals. The probe compares a normal copy and
a traced copy, then subtracts observed evaluation reads from a separate
inspection. It considers successful reads, mappings and certain file-copy
operations inside the project. Raw traces stay in the temporary directory.
Candidates are graph-wide leads. Declaring a path on another edge or reading
it during evaluation can hide a recipe use. A mapping may never be accessed.
Check `unparsed` for ambiguous paths. Never rewrite a graph automatically
from these observations.

A two-input `cat` recipe with one undeclared file surfaced that file in both
modes. Adding the edge left zero candidates in both controls. All output
digests agreed. One pair on the undeclared case took 8.2 ms / 29.1 ms in
Direct and 50.3 ms / 198.8 ms in managed Ninja, baseline / traced. This tiny
control has no estimate of a general false-positive rate or typical overhead.

## Compare a bounded edit loop

```sh
python tools/workspace_lab.py session --source /path/to/prepared \
  --artifact result --steps edits.json --temporary /dev/shm
```

Use the same fresh-tree restrictions as `audit` and a filesystem supported
by the monitor. The steps file holds 1 to 256 edits. The example exercises
cache reuse, missed events and recovery.

```json
[
  {},
  {},
  {"event":"overflow","write":{"seed":"changed","cfg":"A=B"}},
  {"event":"loss","delete":["cfg"],"environment":{"LAB_VALUE":"X"},"write":{"seed":"second"}},
  {"event":"restart"},
  {"event":"interrupt","write":{"seed":"third"}}
]
```

The session keeps the existing filesystem monitor alive between managed
invocations. It alternates treatment order, checks each observed artifact
against a fresh forced Direct build, and includes monitor lifecycle time.
The overflow step starts a monitor with a one-entry test journal. Loss stops
it before edits. Restart starts it again. Interrupt sends SIGINT at launch
and retries. Timings exclude the interrupted attempt and clean controls.
For a recipe using `seed`, an optional `cfg` include and `LAB_VALUE`, all
six steps matched. Ordinary invocations took 111.6 ms in total. Monitored
invocations took 142.9 ms including 24.8 ms of lifecycle cost. This example
offers no reason to enable a persistent session by default.

## Local compiler cache

```sh
python tools/workspace_reuse.py /path/to/old /path/to/new
```

Supply two prepared source snapshots with `src/*.cc`. The default
translation units and flags target Openmktr. For another compatible layout
repeat `--unit NAME` (without `.cc`) and `--flag=FLAG`. This script uses the
existing validation compiler recorder, Clang and a private local ccache.
Each case starts from its own restored copy of the same seed. The script
rejects differing object or compiler dependency bytes and incomplete
instrumentation.

[Recorded data](workspace-reuse-trial.json) covers 24 translation units from
unmodified Openmktr snapshots `01b0d93c72a694b3e453328b68cb50d10e1de0e0`
and `5e2d6070b570aaf6b13358a6b218fc76cfb269af`. The container used one CPU,
2 GiB, Clang 23.1.7 and ccache 4.14.3, with a 256 MiB cache and no network.

| Comparison | Direct cache hits | Uncached batch | Cached batch | Seed restore |
| --- | ---: | ---: | ---: | ---: |
| Same version | 24/24 | 41.20 s | 1.23 s | 18 ms |
| Relocated tree | 24/24 | 41.74 s | 1.65 s | 18 ms |
| Upgrade | 2/24 | 40.82 s | 54.34 s | 28 ms |

The 3,944 KiB seed took 41.94 s to populate. Source inventory hashing took
16–17 ms per snapshot. ccache's own hashing is included in command time.
The upgrade spent 53.25 s in compiler-wrapper commands versus 39.97 s
without caching. There were zero cache cleanups or remote writes. The small
number of upgrade hits and one timed pair give no basis to introduce a
custom or remote cache. See also the [earlier study](cross-version-reuse.md).

Run `python tests/workspace_lab.py` for the portable controls. With both
optional tools installed, set `OMKTR_TEST_STRACE=1 OMKTR_TEST_CCACHE=1` to
exercise the live tracer and cache.
