<!-- Copyright 2026 Openmktr contributors. SPDX-License-Identifier: MPL-2.0 -->
# Graph generation and reuse

For a normal incremental build, use [`omktr build`](../../README.md).
It checks the regeneration stamp before deciding whether to convert the
Makefile again. A valid stamp can skip conversion entirely. A change to an
included Makefile or the appearance of a higher-priority VPATH provider
can require a new graph even when most targets are unchanged.

See the [build performance report](../build-performance.md) for timings,
comparison revisions and measurement limits.

## Default behavior

The resolver, direct executor and Ninja generator walk prerequisite chains
iteratively. This reduces stack pressure on deep graphs. The generated graph
still has to fit the limits of the external Ninja executable. In local tests
with an 8 MiB stack, Openmktr handled chains 100,000 targets deep in direct
execution and conversion. Ninja completed a 20,000-target chain but crashed
at depths of 50,000 and 100,000, including in dry runs. A wide graph with
100,000 independent targets exercises a different limit.

Generation can synchronize independent private files concurrently. Publication
waits for them all before committing the manifest. A synchronization error
leaves the prior generation available. With the aggressive profile,
[`omktr build` can pin recipe data](../pinned-recipe-dispatch.md) to the
generation being executed.

## Experiments during conversion

The following switches all default to `off`. The safe and aggressive profiles
allow explicit opt-in. Use `shadow` to collect or compare records while
keeping ordinary computation, and `reuse` to allow validated hits.
`--graph_optimizations=off` disables these experiments. To exclude a single
feature, use its name without the leading dashes, for example
`--disable_graph_optimization=graph_capsules`.

| Switch | Work that a validated hit can avoid |
| --- | --- |
| [`--selection_queries`](../selection-queries.md) | Repeating pure implicit-rule feasibility and selection checks |
| [`--resolved_subgraphs`](../resolved-subgraphs.md) | Resolving eligible dependencies again |
| [`--recipe_preparation`](../recipe-preparation.md) | Reconstructing eligible recipe data |
| [`--incremental_emission`](../incremental-emission.md) | Rendering unchanged Ninja rules and edges |
| [`--graph_capsules`](../terminal-graph-capsules.md) | Rebuilding the private interior of an eligible group of targets |

Graph capsules require `resolved_subgraphs`, `recipe_preparation` and
`incremental_emission` to be off. Keep these features off for routine builds.
On local 1,000- and 10,000-target fixtures with three requested outputs, a
forced resident worker took longer than ordinary conversion plus Ninja for
both a settled build and a change to the last recipe. A cache hit alone says
nothing about the cost of validating, loading and publishing the graph.

## Verify a change

In a disposable directory, compare the same Makefile, goals, job count and
edits with each feature off and on. Check output contents, rebuild sets,
recipe effects and failure recovery. Measure cold generation, unchanged
runs and edits separately. Include Ninja and any worker startup, refresh
and shutdown in the corresponding end-to-end comparison. Use the
[benchmarking guide](../../CONTRIBUTING.md#measure-performance) for the
standard comparisons.

For focused checks in Chimera, build `omktr` and the native tests as in
[the contributor guide](../../CONTRIBUTING.md#run-the-portable-checks).
The following commands exercise provider changes, stamp migration, emission
and the full runtime-query and worker suites.

```sh
python tests/vpath_kind_regen.py
python tests/vpath_stamp_migration.py
python tests/emission_shards.py
python tests/capsule_runtime_queries.py
python tests/capsule_worker_delta.py
```
