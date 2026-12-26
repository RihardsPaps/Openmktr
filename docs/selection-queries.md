# Certified pure selection queries

`--internal-selection-queries=off|shadow|reuse` is a default-off experiment. It requires
an enabled graph optimisation profile and can be suppressed independently with
`--internal-disable-graph-optimization=selection_queries`. Recursive graph-option
transport retains both the experiment mode and exclusions; the effective mode
participates in graph regeneration identity. Ordinary profile identities remain
unchanged when the feature is off.

The experiment retains pure `CanBuildImplicit` feasibility, the matching and
availability prefix of `CanPickImplicitRule`, and negative selection after the
live explicit-rule, phony and pattern-variable prelude. It never stores a
`DepNode`, evaluator pointer or session-local symbol ID. Current rule cloning,
implicit peer construction, `done_`, first-visit scope inheritance, late scope
merges, aliases, `.WAIT` and final graph traversal remain authoritative. The
positive selected recipe is rebound from the current rule, so recipe changes
remain live.

An exact ordered structural pattern/suffix catalog, suffix policy, builtin
policy, execution mode and absolute CWD plus device/inode identity are encoded
once per dependency builder. Queried explicit/phony membership is a proof event,
not a whole-project explicit-target-name identity. Adding an unrelated explicit
rule therefore need not discard all queries. Recipe presence is structural;
recipe bytes and source locations are not read by the admitted pure prefixes.
All catalog groups have explicit count/field boundaries.

VPATH is mutable during secondary expansion. Its exact ordered context is
encoded once per evaluator VPATH revision and included in **every** query key.
Revisions only trigger re-encoding; they are not persisted as proof. Catalog
storage is not rebuilt and active nested cache calls are not destroyed on a
VPATH change. Equal exact contexts may reuse results across revisions. Current
keys copy those context bytes, a cost that must be measured and may motivate a
separately reviewed shared context table later.

Each query carries an immutable ordered observation block. A child miss or hit
contributes its full expanded proof to its parent. Metadata/existence, glob
membership, exact `readlink` bytes/error/query capacity, queried membership and
ordered intern occurrences are represented. Validation runs in an isolated
nonpropagating scope and stops on the first mismatch. Only after the complete
proof validates are intern occurrences replayed in original order and the
accepted block attached to the parent. Shadow mode performs the ordinary pure
computation once and compares its result without replaying the old transcript.

Readlink sharing uses the same valid session/snapshot/effect envelope as metadata
sharing, and keys relative paths by their current absolute CWD. The initial
reusable query is the `PATH_MAX`-sized VPATH probe, including a result truncated
at that capacity. Other capacities execute normally and refuse certification.
Unknown errors refuse reuse; `EINVAL`, `ENOENT` and `ENOTDIR` retain exact errors
and bytes. Effects, invalid snapshots, new snapshots and CWD changes cannot use
the old link result. With the feature off, ordinary calls retain the raw syscall
fast path. Filesystem monitoring supplies no proof here.

Secondary-expansion candidates and unknown rule contexts refuse admission.
Filesystem effects invalidate all enclosing proof scopes. Expanded transcripts
are bounded to 8,192 records, 1 MiB and depth 64, including child occurrences.
The cache has at most 32,768 entries, 16 MiB logical storage and a 64 MiB per-run
recording/validation work budget. Decoders reject unknown kinds, malformed
records, oversized fields, duplicate keys and invalid envelopes. Full exact
identities/results disambiguate cache entries. Save failure, corruption and
budget exhaustion are ordinary cold fallbacks. A first build whose Ninja output
directory does not exist can miss the first advisory save; later graph
transitions establish the cache without affecting build correctness.

Focused checks are `out/session_test` and `python tests/selection_queries.py` in
the GNU-free reference environment, followed by affected direct/Ninja,
export/regeneration, compatibility, snapshot and sanitizer suites. Unit coverage
exercises nested hit/miss transcripts, invalid/effect child propagation,
isolation, limits, CWD/readlink/truncation, shadow/reload and corrupt records.
Behavioral tests cover negative membership, new earlier candidates, VPATH
provider changes and secondary VPATH mutation across later graph changes,
scope order, grouped peers, symbol order, transport and explicit disablement.

Counters distinguish actual negative/pick/build computations from hits,
validated records, refusals, saved bytes and context encodings. These are work
accounting, not performance qualification. End-to-end diagnostics must include
key/proof/catalog/load/save cost, cold overhead, RSS/storage and fallback
coverage. No project performance or compatibility qualification is established
by this experiment or its focused synthetic tests.
