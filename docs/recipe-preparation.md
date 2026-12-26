# Experimental deferred recipe preparation reuse

`--internal-recipe-preparation=off|shadow|reuse` defaults to `off`, independently of the
graph optimization profile and the emission experiment. It has explicit
recursive transport, disable control, and graph identity. Direct/bootstrap
execution stays on the ordinary constructor. The experiment does not skip
evaluation or dependency resolution.

For every nonempty recipe, the existing caller first binds automatic variables.
The preparation wrapper then installs the current target scope and applies
recipe target updates exactly once. A hit requires a current full global
snapshot already established by an earlier ordinary constructor in this
evaluator, directory and recipe snapshot epoch. The first such constructor
after startup or mutation remains ordinary. Complete global bytes are compared
and retained once through a shared context table, never copied into each node
key. A changed global context is a miss even when the last successful runtime
read set did not read the changed binding.

The node key contains raw recipe expression identities and source locations,
lexical/canonical target and pattern names, flags, ordered automatic input
lists, child phony/logical/VPATH classifications, exact effective target
bindings after updates, export cancellation and scoped export state,
command-line assignments, and inherited environment. Context paths are also
part of the key because runtime-input objects bind those exact paths. The
shared cache identity binds the executable, working directory, output directory
and feature settings. Hashes select context IDs; complete bytes establish
equality, including under collisions.

Only constructors with a valid successful runtime-read proof can be retained.
A hit checks the complete current proof bytes and its owner's `.success`
record, then validates every referenced immutable publication. Only after all
validation succeeds does it replay ordered intern, `LookupVar`, `PeekVar`,
evaluation-requirement, dependency and publication operations. Publications use
the existing batches and durability barriers. Validation also checks that the
ordinary publisher would select the recorded collision slot; an earlier slot
becoming available or containing equal payload bytes causes an ordinary miss.
A publication changing after
prevalidation is an error, not a fallback that could replay effects twice.
Unknown variable implementations are refused even when they currently report
undefined; the exact ordinary undefined sentinel remains supported. Recursive
display evaluation, independent rule groups, static fallback and missing
successful proofs stay ordinary.

Shadow mode executes one ordinary constructor and compares the completed
canonical record. It does not execute the constructor twice. The checked cache
codec limits records to 2 MiB, the complete cache to 64 MiB and collection counts
to 100,000. Referenced full contexts share a bounded table. Loaded hit records
are retained by invocation-owned references until save, avoiding a per-hit
encode/decode/encode roundtrip. New records pass checked decoding before
retention. Missing, corrupt, stale or unwriteable optional caches fall back.

Loaded v1 payloads now keep one invocation-owned immutable byte buffer. Checked
record and transcript views refer into that buffer; walking a transcript does
not construct an owning event/string array. New records and contexts use stable
owned storage, including when later records grow the maps. The cache lives
through generation and save; an explicit cache reload begins a new lifetime and
invalidates prior lookup handles, as with the earlier owning API. Files are read
into owned bytes, not mapped from a mutable cache file.

An exact unchanged retained record/target/context/identity set can skip save
encoding, checksum work and writing only when the same raw cache file identity
is still present. This is a write-elision condition, never a content or runtime
proof. Missing/replaced/corrupt/obstructed cache paths use ordinary publication
or its failure path. Changed sets stream canonical v1 contexts and encoded
records through the same checksum, temporary file and atomic rename. Logical
record/context/admission limits and every graph-object durability barrier remain
unchanged; there is no compressed or DAG cache format in this change.

## Diagnostic contract

All counters use the `recipe_preparation.` prefix in `stats_json.counters`.
Timings use the same prefix in `stats_json.phases`, are aggregate seconds, and
read the clock only when `--stats-json` is enabled. Use identical statistics,
feature, and build arguments during cache stabilization and the graph-change
invocation; otherwise evaluation cache identity can differ.

| Counter | Meaning |
| --- | --- |
| `queries` | Nonempty recipes whose ordinary scope/update prelude ran. |
| `constructor_entries` | Actual entries into the ordinary constructor after that prelude. |
| `constructor_deferred` | Ordinary constructor returned a runtime helper, including freshness-only groups. |
| `constructor_static_fallback` | Ordinary constructor returned false; static evaluation remains authoritative. |
| `eligible_queries` | A complete current snapshot and bounded node key were available. |
| `bypasses` | A previously successful deferred preparation skipped the ordinary constructor. Static false returns cannot increment this. |
| `key_miss`, `validation_miss` | Missing/different exact query versus rejected current proof/object bytes. |
| `refused_*` | Context establishment, group, key/limit, unsupported variable, recursive display, missing proof, or retention refusal. |
| `context_bytes_bound` | Full global bytes processed at snapshot binding, once per established snapshot. |
| `key_bytes` | Total per-node query bytes constructed. |
| `proof_bytes_checked`, `publication_bytes_checked` | Expected proof/publication payload bytes checked on attempted hits. |
| `publication_bytes_replayed`, `transcript_events_replayed` | Publication payload and ordered bookkeeping replayed on hits. |
| `cache_loaded_bytes`, `cache_loaded_records` | Cache payload read and records successfully decoded. |
| `retained_record_bytes`, `context_table_bytes` | Retained encoded record size and context-table size; these are not RSS limits. |
| `cache_encoded_bytes`, `save_failure` | Encoded save payload and optional publication failure count. |
| `cache_read_bytes`, `cache_load_checksum_bytes` | Actual cache-file bytes read and payload bytes checked by the load checksum. |
| `cache_field_copy_bytes` | Explicit new owned context/name payload copies; loaded record/context fields are views. Excludes small path/identity bookkeeping. |
| `cache_record_encoded_bytes`, `cache_encode_appended_bytes` | New retained canonical record bytes materialized and bytes appended while building their record/transcript strings. Excludes ordinary constructor and shadow-comparison work. |
| `cache_save_checksum_bytes`, `cache_written_bytes` | Actual streamed payload checksum work and file bytes written, including unsuccessful publication work. |
| `cache_no_write`, `cache_reused_payload_bytes` | Exact unchanged-cache saves that avoided encoding/hash/write and their logical payload size. |
| `shadow_match`, `shadow_mismatch` | Fresh and cached canonical record comparisons. |

`cache_encoded_bytes` retains its historical logical canonical payload-size
meaning, including an unchanged saved cache. The new work counters distinguish
that size from actual encoding, checksum and write work.

`total` covers the entire preparation wrapper, including its prelude, lookup,
validation, replay/construction, command encoding, shadow comparison and
retention. `prelude`, `cache_load`, `context_binding`, `key`,
`proof_and_object_validation`, `transcript_replay`, `constructor`, and
`retain_roundtrip` are sub-buckets of `total`; do not add them to it.
`publication_replay` is nested inside `transcript_replay`. `cache_save` happens
once after node preparation and is outside `total`, but inside Ninja's overall
recipe-preparation phase. Existing constructor inspection/context/metadata
timers describe constructors that actually ran, not bypassed work.

These counters establish work avoided, not speedup. End-to-end generation,
cold-cache cost, peak RSS, total cache/storage bytes, refusal coverage and all
key/load/save/validation/publication costs must be reported alongside bypasses.
The experiment has no performance acceptance claim until controlled comparison.
