# Default performance campaign

This external campaign compares `omktr --ninja` at its default settings
against GNU Make 4.4.1 on the user's PC. Leave `candidate_options` empty.
For separate feature comparisons, use `benchmark_ninja.py` and repeat
`--candidate-option=--internal-enable-graph-optimization=FEATURE` or
`--candidate-option=--internal-disable-graph-optimization=FEATURE`. The `--monitor`
test also needs `--candidate-option=--internal-enable-graph-optimization=monitor`.

GNU prerequisites remain outside the portable project build/test gate. No NAS
access is permitted. The six release identities come from
`dependency-campaign.json`; their archive hashes are checked before extraction.

The coordinator is **under development**. Its preflight lists missing adapter
proofs, and those proofs block qualification. Recipe availability does not mean
that a project or scenario has passed. Existing historical reports do not
qualify a new binary, toolchain, source release or configuration.

## Environment and commands

Copy `campaign.example.json` to local campaign storage and replace the image ID
and tool/archive paths with actual immutable identities. Mount native Linux
local volumes at `/campaign` and `/control`, with cached archives read-only at
`/archive-cache`. Every worker/container must share the **same physical**
`/control/measurement.lock`. Separate container-local `/tmp` files do not
coordinate a machine. Avoid Docker overlay storage and Windows/DrvFS mounts
for timed workspaces. Source/harness mounts may be read-only; build outputs
and source mutations belong to the native campaign volume.

Run from `validation/` using Python 3.12 or newer:

```sh
python campaign.py preflight --config /campaign/config.json
python campaign.py screen --config /campaign/config.json --run-id rapid-001
python campaign.py screen --config /campaign/config.json --run-id screen-001 \
  --project ffmpeg --jobs 8 --scenario warm-noop source missing graph
python campaign.py verify --config /campaign/config.json --run-id verify-001 \
  --project ffmpeg --jobs 8 --scenario warm-noop source missing graph
python campaign.py resume --config /campaign/config.json --run-id verify-001
python campaign.py report --config /campaign/config.json
```

`qualify` requires matching correctness and independent review receipts in
`correctness_receipt` and `review_receipt` configuration paths. Each receipt
contains `candidate_sha256`, `status: "passed"` and nonempty `evidence`
references. These are auditable records of completed checks, never substitutes
for running them. Missing adapter-specific proofs still prevent qualification.
Evidence entries contain absolute `path` and matching `sha256` fields;
missing or changed evidence is rejected. Receipt file identities join the
frozen invocation identity.

The fixed order is FFmpeg/Linux, LibreOffice, GCC, then U-Boot/Buildroot. Later
project workloads cannot run until complete earlier project matrices qualify
under the same identity. FFmpeg/Linux require jobs 8/16/24; the remaining
projects require 24. Shared runtime semantics also require direct-mode tests.

LibreOffice's recursive scenario invokes `build` through configure's generated
top-level `build/Makefile`. In the pinned 26.8.2.2 `Makefile.in`, this target runs
the ordinary bootstrap/fetch prerequisites and calls `$(MAKE)` on
`Makefile.gbuild`. Both arms set `MAKE` to their selected tool, retain the same
configured languages and jobs, and use the complete application target. Other
scenarios enter `Makefile.gbuild` directly. No upstream files are patched to
create recursion. A missing generated wrapper blocks selection; this command
coverage does not establish successful recursion, application correctness or
performance qualification. Source integrity, zero unexpected object rebuilds,
application smoke checks and fresh GNU oracle requirements remain in force.

GCC selects the complete, non-lean `bootstrap` target; its separate recursive
scenario selects the upstream target-library submake after a verified full seed.
Verification forces the ordinary upstream `compare` recipe by parking only its
owned generated stamp in a new evidence directory. It never uses `-B` or edits
upstream sources. Candidate verification graphs use a separate owned attempt
directory. Comparison provenance covers the upstream `stage3-*` object
scope, including explicit missing stage2 counterparts. Failures leave their
actual layout/stamps/logs intact; only a successful proven comparison permits a
recorded `stage3-start`. An old successful stamp is never put back.
Clean and end-to-end samples require their own ordered three-stage
observation. Other scenarios may reference the complete checkpoint seed proof
without claiming newly observed stages. Between untimed stabilization and the
timed scenario, GCC readiness is read-only: no comparison, stage moves or smoke
commands. Forced comparisons run during seed validation or after a timed sample.
These adapter checks remain unvalidated
on an actual GCC 16.2 bootstrap and establish no project qualification.

## Measurements and restart safety

Screening defaults to the small synthetic fixture and one pair; focused
verification selects real phase-one projects and two pairs. Development uses
`development_jobs` (available affinity count by default), keeping official
project job counts for qualification. Explicit project/scenario selections
limit exploratory work to relevant cases. Synthetic results never qualify a
release. Qualification
discards two warmup pairs and retains at least seven measured pairs, with the
sample count frozen before execution. Order reverses within every scenario
pair. Independent scenarios restore complete owned source/build checkpoints;
no individual OpenMKTR cache is rewritten to manufacture valid state.
Variants activate sequentially at identical canonical source/build/install
paths. Complete trees park by rename, preserving inode and cache identity.
Checkpoint restoration is followed by an ordinary untimed invocation that
must not recompile objects. Partial checkpoints cannot replace active state.

Cold no-op retains persistent build/graph state but evicts Linux page, inode
and dentry caches immediately before timing. Windows/VHD/SSD cache state is
uncontrolled and is disclosed. Failure to evict caches blocks that scenario.
The coordinator probes this capability before expensive seed compilation.
Container execution needs a writable guest cache-control interface; ordinary
Docker containers usually expose it read-only. Cache runs hold the exclusive
measurement lane even during diagnostics.
Warm no-op has a preceding untimed invocation. Compiler caches are disabled.
Tracing and feature ablations belong to separate diagnostics.

The time gate uses a conservative distribution-free 95% confidence interval
for the median of paired candidate/baseline time ratios. Its upper bound must
be at most 1.00. At seven pairs the interval is the observed minimum/maximum,
with 98.4375% coverage. CPU and memory are reported independently, without an
additional RSS parity gate. Individual process RSS differs from cgroup memory,
which includes charged cache; unavailable cgroup metrics remain null.
Commands use `CLOCK_MONOTONIC_RAW` when available. Diagnostic deadlines use
pidfd readiness followed by blocking `wait4`, preserving short-command timing;
the old polling-based diagnostic samples are invalid for performance inference.
Official cohorts have no diagnostic deadline. Unsupported precise deadline
monitoring fails explicitly rather than silently rounding samples.
Controlled diagnostics also take the exclusive measurement lock. Diagnostic
candidate commands stop after the smaller of the configured limit and four
times the latest completed GNU reference, with a five-second minimum. These
timeouts retain incomplete evidence and never qualify a cell. Execution
identity includes stack limits and process security capabilities; reporting
rechecks frozen harness and executable hashes.

Commands and samples are append-only journals. Identity/specification and
checkpoints are atomically published. Resume rejects changed identities and
preserves interrupted/failed evidence. A failed cohort cannot be retried into
a passing result. Completed slow observations are retained. New experiments
use new run IDs; sample counts must not be increased until a cohort passes.

Final acceptance requires a fresh `qualify --final` campaign containing the
whole matrix on one candidate identity after project qualification. Missing
cells, unresolved verification, failures, incomplete commands or mixed binary
identities cannot establish final success. Any final repair requires another
complete final confirmation.

## Tests and resource calibration

Run the following checks from the repository root. The optional
[native measurement prototype](native-usage-integration-README.md) has
separate binding and receipt tests. Normal runs leave the prototype off.

```sh
python tests/campaign_measure.py
python tests/campaign_adapters.py
python tests/campaign.py
python tests/campaign_gate.py
python tests/campaign_native_usage.py
python validation/campaign_calibrate.py --root /local/disposable/calibration
```

`campaign_gate.py` runs the portable or sanitizer sequence, stops at the first
failure and copies the live failed fixture before cleanup. Receipts bind the
binary and C++ source hashes, retain raw command journals and distinguish a
complete gate from `--only` selections. Its command-line entry point holds the
shared campaign lock, so validation cannot overlap an exclusive timed cohort.

Calibration writes only its newly created scratch directory. It reports Python
bytearray-copy throughput, fsync write/warm-read throughput and synthetic Clang
compilation throughput at jobs 8/16/24/32. These bounded probes guide development
scheduling; they do not establish project performance or sustained thermal
limits. Actual project workloads must confirm the chosen resource policy.
