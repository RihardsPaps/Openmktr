<!-- Copyright 2026 Openmktr contributors. SPDX-License-Identifier: MPL-2.0 -->
# Experimental reuse of resolved dependencies

`--internal-resolved-subgraphs=off|shadow|reuse` controls whether Ninja generation
records and reuses dependency resolution. It defaults to `off`. Direct
execution uses the ordinary resolver. During generation, `shadow` compares
saved results with ordinary resolution. In `reuse` mode Openmktr can skip
resolution for a target after validating the saved decision.

## Try it

Use a disposable directory with a Makefile that defines `all`. Repeat the
same commands after changing a recipe or prerequisite. The example uses
`--no-cache` to enter conversion on each invocation.

```sh
omktr --emit-ninja=. --no-cache --internal-resolved-subgraphs=reuse \
  --stats-json=stats.jsonl -f Makefile all
sh ./ninja.sh -j4
```

Inspect the `resolved.bypasses` counter in the statistics records. Check that
the edited target rebuilds and its unaffected siblings retain their output
contents and timestamps. Use `--internal-resolved-subgraphs=off` in a separate copy of
the fixture as a control.

To try reuse at later stages as well, add
[`--internal-recipe-preparation=reuse`](recipe-preparation.md) and
[`--internal-incremental-emission=reuse`](incremental-emission.md). Leave
[`--internal-graph-capsules`](terminal-graph-capsules.md) off throughout this experiment.

## What makes a saved decision valid

The query distinguishes the prerequisite as written, the name passed to the
resolver and the producer selected after VPATH search. It records rule order,
rejected implicit candidates and earlier missing providers. Adding a new
matching rule or creating a previously missing file can therefore invalidate a
decision even if the old producer still exists.

Each child reenters the shared producer lookup in traversal order. Scope
changes, automatic-variable input order and duplicate prerequisites must have
the same effects as ordinary traversal. Reusing a dependency decision does
not fix the value of a recipe variable. A change to an exported variable can
require a fresh recipe even when the dependency graph stays the same.

A record can be reused only while its rule, scope, child and filesystem
checks hold. Unsupported semantics and unreadable or corrupt records return
to ordinary resolution. Include-remake builds use their own resolution
context so they cannot replace the main graph's index. Publication ties the
saved data to a generation, and readers can keep using a leased generation
while a successor is prepared.

[The regression suite](../tests/resolved_subgraphs.py) covers changed recipes,
order-only prerequisites, late scope changes, newly available VPATH providers,
generated includes, corrupt records and failed publication.
