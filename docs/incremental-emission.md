# Experimental canonical emission reuse

`--incremental_emission=off|shadow|reuse` defaults to `off`, including under the
aggressive profile. The mode is part of recursive option transport and graph
identity. `--disable_graph_optimization=incremental_emission` overrides it.
This experiment does not reuse evaluation, dependency resolution or runtime
recipe preparation. Those phases run in their established order before any
emission lookup.

The reusable boundary consumes the current resolved node and fully materialized
commands. Its exact key retains lexical/canonical target names, ordered edges
and child properties, automatic-variable input lists, output properties,
current source-group and cycle/alias decisions, and every Command field. A
shared context binds the executable/build root, emission options, shell,
environment snapshot, path spelling, and feature identity. Live metadata
expressions, imported nodes, intermediate proofs, VPATH outputs, directories,
precious outputs, and independent rule groups use the ordinary emitter. Selected
implicit rules are eligible because selection has already completed normally.

The record separates a stable rule definition from its edge text. Rule hashes
only select names; complete rule keys detect collisions. Records contain lexical
strings and values, never evaluator pointers or Symbol ordinals. The checked
codec bounds the index at 64 MiB, each record at 2 MiB, and collection counts at
100,000. Missing, obsolete, malformed or mismatched records fall back. Cache
publication is optional and atomic; failure does not fail a successful graph.

Reuse checks all referenced immutable publication bytes, then uses the existing
publication and recipe-state batches. It retains recipe-owner reservations,
depfile and generated-dependency bookkeeping, ordered interning requests,
default-target selection, and generation-pinned recipe records and offsets.
Generation commit and reader leases are unchanged. Shadow mode performs one
ordinary render and compares its canonical record with the saved record; it does
not evaluate commands or metadata a second time.

Diagnostic counters distinguish considered/eligible nodes, refusal reasons,
exact hits, misses, fresh renders, shadow comparisons, retained byte counts and
publication failures. `tests/incremental_emission.py` tests actual graph changes,
including 1,000 resolved implicit outputs, recipe/global/prerequisite changes,
target insertion/removal, exported effects, live metadata, pinned recipes,
corrupt indexes and missing immutable objects. The codec also has unit coverage
in `ninja_test`.

When measuring this feature include key construction, decoding, validation,
publication and replay. A reduction in fresh renders may still increase
overall generation time.
