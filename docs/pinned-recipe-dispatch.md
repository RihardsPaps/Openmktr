# Build-mode pinned recipe dispatch experiment

Copyright 2026 Openmktr contributors. SPDX-License-Identifier: MPL-2.0.

A generated dependency file can add prerequisites without changing the recipe.
If the Ninja command embeds all freshness checks, this can change its command
hash and cause Ninja to run the guard again. Pinning lets eligible recipes
keep a stable helper command while the launcher supplies the checks for the
selected generation.

On systems supporting sealed Linux memory files, `omktr --ninja` can select
this path with `--internal-enable-graph-optimization=pinned_recipes` and compact graph optimization enabled.
An explicit [arena capsule experiment](terminal-graph-capsules.md) can also
pin eligible commands with proven runtime identity. Imported graphs retain
the ordinary emitter.

The public graph retains ordinary standalone command text. A private graph is
copied from that one emission, replacing only recorded eligible command-binding
byte ranges with a stable native-helper sentinel and unchanged cleanup/semantic
state arguments. Metadata, tags, pools and dependencies are evaluated once and
remain identical. Complete shell/guard/cleanup arguments live in
the non-public `.kati_dispatch-build.pinned.ninja` generation artifact. Publication
includes that file in the existing manifest and durability barrier. The launcher
reads it while holding the exact generation lease, validates its records, and
copies them into the existing sealed runtime-context memory file. Each helper
requires its exact target and semantic state in that immutable snapshot before
using the existing recipe supervisor. No fallback chooses the newest generation.
The snapshot survives graph publication or collection and closes with its owners.
Generation admits at most 32,768 records and 32 MiB of dispatch data. Remaining
edges use the ordinary emitter. Optional variable contexts cannot discard the
mandatory recipe snapshot when their own collection limit is reached.

The launcher now writes snapshot v2 with one sorted, unique `(name, identity)`
directory and bounded fixed-width record offsets. Recipe and variable-context
helpers share logarithmic mmap lookup, retain v1 compatibility, and verify exact
keys, executable identity, seals, and probed record bounds. Malformed probes are
misses. Pinned recipes fail closed. Variable contexts retain their checked
disk fallback. Index creation happens once before sealing and does not alter
Ninja command identities.

Adding discovered prerequisites still changes the Ninja input graph and the
current freshness descriptor. Changing recipe/context/shell identity changes
the command's recipe-state argument. Dependency-triggered work therefore uses
the current descriptor while unchanged outputs avoid helper startup.

The launcher selects the private `build.pinned.ninja` and its context
manifest from the same committed generation. The public `build.ninja`, regular
wrappers, saved graphs and legacy `--emit-ninja=.` graphs retain standalone execution
through immutable inline scripts. If snapshot creation fails, execution of
the private graph stops before any recipes run.

[Pinned recipe tests](../tests/pinned_recipes.py) cover environment and
automatic-variable changes, concurrent publication, damaged snapshots,
nested launchers and raw execution of the public graph.
