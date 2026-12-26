<!-- Copyright 2026 Openmktr contributors. SPDX-License-Identifier: MPL-2.0 -->
# Experimental graph capsules

A capsule groups resolved targets, the observations needed to validate them,
prepared recipe data and Ninja output fragments. A later conversion may reuse
the group without rebuilding its private dependency nodes. Direct execution
still resolves dependencies normally. For routine builds, leave the
[experimental controls](idea01-orchestration/CURRENT.md) off.

## Try a conversion

Use a disposable directory containing a Makefile with an `all` target.
This example uses the default legacy engine. The first conversion gathers
records. Repeat both commands to test a settled build, then change one
recipe and repeat. Keep inputs, arguments and the working directory stable
apart from the intended change.

```sh
omktr --emit-ninja=. --no-cache --internal-graph-capsules=reuse --internal-resolved-subgraphs=off \
  --internal-recipe-preparation=off --internal-incremental-emission=off \
  --stats-json=stats.jsonl -f Makefile all
sh ./ninja.sh -j4
```

Use `--internal-graph-capsules=shadow` to collect records while resolving the graph
normally. The default `off` mode skips the experiment. An enabled capsule
mode conflicts with enabled `resolved_subgraphs`, `recipe_preparation` or
`incremental_emission` modes. The global off profile and
`--internal-disable-graph-optimization=graph_capsules` override the selection.

The example intentionally runs conversion on every invocation. Without
`--no-cache`, a valid stamp can skip the converter. Check the statistics
for `capsule.accepted_packets` and `capsule.consumer_entries` to distinguish
reuse from an ordinary conversion. Compare output contents, required rebuilds
and end-to-end time with a separate control directory using `off`.

## What the converter checks

A candidate record describes the selected rules, ordered prerequisites,
target scopes, recipe inputs and observations that justified the selection.
The same filename can resolve to a different producer if an earlier VPATH
candidate appears. The converter must check previous misses as well as the
chosen provider. Repeated prerequisites remain observable through automatic
variables such as `$+`.

Shared producers may need ordinary resolution outside the capsule. If a rule,
scope, alias or filesystem observation changes, the converter can reevaluate
that part of the graph. A hash match alone cannot authorize a cached recipe.
Missing, incompatible or corrupt advice and exhausted capture budgets can
all lead to ordinary computation. Execution still requires valid recipe data
from the selected generation. Failure to publish a new generation cannot
authorize using an unrelated recipe from an older one.

## Arena engine and resident workers

The arena engine supports `reuse` only. To exercise it, add these options
to the conversion command above.

```text
--internal-capsule-engine=arena --internal-capsule-recipe-identity=full
--internal-capsule-snapshot=arena --internal-capsule-validation=scan
--internal-capsule-refresh=delta --internal-capsule-admission=forced
```

| Setting | Behavior |
| --- | --- |
| `--internal-capsule-engine=legacy` | Default engine, with scan validation and restart refresh |
| `--internal-capsule-snapshot=segments` | Default storage format. The offset and arena formats are experimental. |
| `--internal-capsule-validation=journal` | Uses the arena engine with monitored change tracking where available. Incomplete observations require new checks. |
| `--internal-capsule-refresh=delta` | Requires the arena engine, arena snapshot and forced admission. The default is `restart`. |
| `--internal-capsule-admission=auto` | Allows cost-based refusal with the arena engine and restart refresh. Forced admission still requires validity and capacity checks. |

The parser rejects `--internal-capsule-validation=closed-world` when capsules are
enabled. The worker is a separate experimental client. Setting the arena
options alone does not start a persistent service.

[The Python client](../tools/capsule_worker.py) binds a worker to one
workspace. Its `W05Worker` adapter requests a conversion, records the
published generation and reconciles the actual Ninja result using that
publication as the refresh token. The client distinguishes the published
generation from the revision retained in memory. Report failures as failures
and close the worker when finished. Startup, ordinary fallback, publication,
Ninja execution, reconciliation and shutdown all contribute to total time.

[Graph tests](../tests/graph_capsules.py) exercise edits, scope changes and
fallback. [Worker tests](../tests/capsule_worker_delta.py) cover interrupted
conversion, competing publication and invalidation after execution.
