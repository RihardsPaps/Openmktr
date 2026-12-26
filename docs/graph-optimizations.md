# Ninja graph optimization controls

Direct and Ninja use Default when no profile is specified. You can also
pass `--graph_optimizations=default` explicitly. For comparison,
`--graph_optimizations=off` turns off graph optimizations and takes
precedence over individual switches. Dependency validation remains active.

## Updating existing commands

The old Safe and Aggressive profile names are no longer accepted by the CLI.
Remove the profile argument from scripts that used Safe. For scripts that
used Aggressive, select only the features the build needs. For example,
to try immediate child discovery and compiler depfile inference together, run

```sh
omktr build --enable_graph_optimization=recursive --enable_graph_optimization=depfiles
```

Repeat `--enable_graph_optimization=FEATURE` or
`--disable_graph_optimization=FEATURE` for each choice. The last switch
for a feature wins, including when overriding an inherited choice.
The Gentoo manager reads older managed configurations with Default and
no extra opt-ins. Review the [manager settings](../packaging/gentoo/README.md)
before saving a migrated configuration.

## Feature settings

| Feature | Default | Purpose |
| --- | --- | --- |
| `recursive` | Adaptive | Request immediate eligibility checks when enabled, or always use ordinary recursion when disabled |
| `monitor` | Off | Consult an already-running Linux monitor |
| `depfiles` | Off | Infer compiler depfiles for recognized recipes |
| `statement_replay` | Off | Allow general statement replay when evaluation is enabled |
| `pinned_recipes` | Off | Allow pinned dispatch under the native build launcher |
| `evaluation`, `pattern_index`, `resolution`, `includes`, `compact` | On | Enable validated reuse, indexing and compact graph generation |

Experiments with their own `shadow` and `reuse` modes keep their dedicated
options. Disabling a feature prevents its use even if its experiment is set.
Pattern-variable indexing remains enabled when evaluation memoization is disabled.
Evaluation recording checks admission at expression and statement boundaries.
It stops when a 65,536-lookup window has fewer than approximately five percent
hits relative to misses, or recorded identity/fingerprint work reaches 128 MiB.
Ordinary evaluation continues. Enclosing certificates are invalidated and already
active observation scopes finish normally, including inside one large expansion.

Changes to generation arguments or executable identity invalidate graph reuse.
Recursive Openmktr processes inherit settings until explicitly overridden.
The private `KATI_GRAPH_SETTINGS` channel keeps
`MAKE` as one executable pathname and avoids adding tool-specific options to
`MAKEFLAGS`. It is excluded from Make's environment-variable bootstrap and
reserved against Make export materialization. An unknown transport version
disables optimizations unless a valid command-line profile selects them.
Compact emission places the common native recipe launcher in a shared rule and
keeps each quoted script, cleanup arguments and depfile in edge bindings. Large
response files and outputs requiring special handling retain ordinary emission.
`--kati_stats` reports effective settings, region hits/misses, effect barriers,
include certification and recursive-import decisions. Existing phase timers
separate parsing, evaluation, include remaking, dependency resolution and emission.
Ninja launcher jobserver setup preserves existing paths and retries name
collisions with a bounded suffix search. Other FIFO creation failures report the
underlying diagnostic and terminate before Ninja starts.

## Evaluation and generated includes

The evaluator reconstructs statements and scopes on every evaluation pass. It
reuses validated pure expression results, including results used inside dynamic
names, conditionals, calls, loops and `eval`. Cached records contain structural
expression identities, variable definitions and origins, and owned result bytes.
Reads retain their evaluation order. Validation looks up existing symbols without
interning stale dependency names, including on invalidation. Recursive-variable
appends participate in identity checks. Derived call and loop bindings have
scoped identities; simple automatic bindings include their current values. Diagnostics,
visibility restrictions and external effects prevent reuse of enclosing regions.
Tracing modes retain ordinary evaluation.

Default concentrates reuse on string/list transformations.
Enabling `statement_replay` also allows replay of normalized statement programs for assignments, rules, recipes,
conditionals, includes, exports, undefine and VPATH. Each program combines an
owned structural source identity, input binding observations, ordered operand
expansions and a certificate of the mutations it produces. Replay validates each
operand at its original execution point and applies mutations through the normal
evaluator APIs to a fresh bootstrap state. Origins, precedence, flavors,
target-specific bindings, exports, rule records and secondary expansion therefore
retain the ordinary evaluator's behavior. Conditions and includes walk their
current child regions, and dynamically parsed `eval` bodies record independent
programs. Definitions from obsolete branches never survive into a new invocation.
An invalid operand is evaluated and recorded in place; recovery never restarts
an invocation after effects have executed. Computed recipe automatic variables
whose observations are not represented by scalar records, and other unsupported
bindings or operations, continue through ordinary evaluation at the affected
boundary.

Pattern-variable scopes and their definition ordering are indexed during
dependency resolution. Adding scopes through dynamic evaluation refreshes the
index. This avoids scanning every explicit target-variable entry for every
dependency while retaining pattern specificity and append ordering.

Recorded arbitrary shell operations and file writes require ordinary evaluation
in every profile, rather than a separate speculative shell-check pass. This prevents
executing those effects twice when a regeneration check would otherwise discover
a changed result. Explicit existing no-rerun extensions retain their semantics.
Native file reads record identities, including missing files and changes that
preserve mtimes. A missing-file observation accepts only `ENOENT`; later path
errors or unreadable dependencies require ordinary evaluation. Wildcards retain
both matches and empty queries. Recognized
native find queries are revalidated by the native interpreter in an isolated
worker; validation never executes a shell inferred to be pure from its text.
The worker accepts only complete, quiet results, including current search
observations. Unsupported syntax or diagnostics force ordinary evaluation.
Replayed reads register their current regeneration dependencies, and a replayed
find restores `.SHELLSTATUS`. Arbitrary shell and file effects still execute
exactly once; unchanged downstream pure values can be reused afterward.

Dependency resolution shares filesystem observations only within its current
epoch. Serialized direct-mode recipe expansion also retains observations across
pure checks, including repeated automatic-variable prerequisite scans. A shared
process epoch brackets real commands and filesystem writes across executor
threads. Active effects force fresh probes; completion invalidates retained
metadata before the next expansion. `--kati_stats` reports recipe metadata hits,
misses and conservative fallbacks. This retains Ninja's own dependency checking.
Regions that already overlap active effects use ordinary probes throughout,
avoiding per-probe cache bookkeeping. Such bypasses invalidate any enclosing
certificate and are counted separately in the statistics.
Ordered shell and file effects invalidate live wildcard and native find
queries as well. Earlier wildcard snapshots remain available for include loops
and validation. Different results for the same pattern within one invocation
require ordinary evaluation rather than accepting a flat stamp.
A generated-include certificate
is admitted only after a complete no-work include-remake pass, with unchanged
dependency observations. Certificates bind producing sources, inputs, missing
search candidates, generated graph and environment files. Phony work, VPATH,
unresolved graphs and unsupported features retain ordinary evaluation.

Cache payloads are bounded, versioned and checksummed, with atomic publication.
The main regeneration stamp seals all structural fields; only its fixed-size
validation checkpoint may be refreshed independently. It also binds the Ninja
graph, launcher and environment file to the accepted generation. Nonregular
cache files, including FIFOs, are rejected without blocking.
Missing, obsolete, corrupt or mismatched records are misses. Internal evaluation
and include records use `.kati_stamp*` names inside the graph output directory.
Keep using `omktr build` for its existing build-directory lock.

## Recursive import

Default initially keeps ordinary recursion. Native `omktr build` tracks
successful launches of the same eligible generation. After three successes
it can try import on the next build. The adaptive check looks for at least
eight independent phony leaves calling distinct directories with
`$(MAKE) -C child` or `$(MAKE) -C child all`. The launch counter is a hint.
It cannot authorize an import or bypass normal input validation. Enabling
`recursive` explicitly requests discovery without waiting for repeated use.

When adaptive import takes over from Direct submakes, it preserves their
timestamp checks for current child outputs. This avoids rebuilding those
outputs solely because the graph changed. Explicitly enabled import follows
the parent's first-build policy, including `--adopt-current` when supplied.

The importer accepts silent standalone `$(MAKE)` invocations with static
arguments and explicit child graphs. A child process preflights source definitions
before evaluation. Effectful discovery, generated source includes, implicit rules,
custom execution constraints and uncertain invocations retain ordinary recursion.
Child recipes keep their working directories, exported environment and Make level.
Parent prerequisites gate imported recipes before they can execute.

Before committing imports, Openmktr rejects ambiguous ownership by
comparing canonical paths and existing
file identities, including hard links. Missing output directories are checked
through their existing ancestors. A parent forwarding target with one recursive
prerequisite and a silent no-op recipe can transfer its producer to the child.
Duplicate outputs and cycles retain conservative ownership boundaries. At the
top level, an unimportable recursive sibling causes ordinary recursion for the
parent graph. Within an imported child, independent verified imports can remain
alongside an unsupported recursive boundary. Shell-loop flattening is not supported.
Target-specific depfile metadata currently falls outside the static preflight;
automatic depfile detection, parent pool assignments and `.WAIT` boundaries also
retain ordinary recursion. Incompatible job budgets, target-specific `MAKEFLAGS`,
special execution modes, load constraints, precious or ignored child outputs,
observable evaluation effects and unresolved environment expansions also retain
ordinary recursion. Children producing discovery diagnostics use ordinary
recursion so speculative parsing cannot duplicate their messages. No generic transitive dependency reduction
is performed.

With `--use_ninja_phony_output`, Kbuild imports can use the source and header
ownership recorded by fixdep in object `.cmd` files. The root inventories those
records once; child frontends consume an immutable index and retain dependencies
outside their own source directory, including generated headers and missing
configuration probes. Covered edits invalidate the owning subtree. Unknown syntax,
unindexed compiler records and ambiguous directory aliases retain graph-wide
invalidation. Directory membership checks detect new object/dependency records
after a clean build so the next invocation can promote the index.
The index stores shared path strings once and uses compact owner references;
child frontends retain only the requested object-directory scope. Covered compiler
inputs wake their Ninja scope without becoming broad frontend dependencies.
Dependency-record contents remain frontend inputs. Identical record rewrites and
refreshing the source symlink to the same destination retain reuse. Removing or
restoring an indexed regular object leaves ownership unchanged: Ninja rebuilds
the missing output without regenerating the root graph. New owners, changed or
deleted dependency records, directory aliases and file-type changes still
invalidate reuse. Frontend filesystem observations are checked independently.
The in-memory index shares invocation-owned path symbols; its persistent form
uses canonical strings and numeric references, with legacy records still readable.

On Linux x86-64, eligible dynamic Kbuild discovery runs under a native effect
observer. A seccomp filter lets metadata queries run directly and stops effectful
system calls for ptrace inspection before execution. Writes are limited to the
private import cache and fresh Kbuild compiler-probe directories; unsupported
operations, diagnostics, timeout or unavailable tracing retain ordinary recursion.
Generated-header producers in the parent also retain their execution boundary.
Cached dynamic imports validate their recorded shell, wildcard, include and child
graph observations before reuse. This is an optimization for supported build
recipes, not a sandbox for hostile Makefiles. Other platforms retain static import.
Their reuse is also bound to the immutable ownership index; compiler-only
timestamp changes do not replace the frontend validator with another discovery
pass. Private generated scripts are excluded from the in-tree source inventory.
Literal Kbuild compiler-option validators still execute the compiler on every
check. Native scratch-directory creation and cleanup remove extra utility
processes; unsupported shell forms, shell overrides and PATH utility wrappers
retain the complete script. Observer fast paths keep caller-input checks before
descriptor duplication. Remote path reads are bounded by page boundaries and
retain an aligned ptrace fallback.

With graph optimizations enabled, deferred recipe expansion takes a native admission lock only
after prerequisites complete. After expansion, a literal nonrecursive compiler
command releases the lock and runs under the shared job budget. Dollar or backtick
shell expansion retains admission because it can select a recursive executable
after Make expansion. An actual recursive
Openmktr command holds admission until it finishes, together with ordinary opaque
recursive recipes. Thus a computed compiler-variable name no longer puts every
compilation in a serial Ninja pool. Native nested Ninja launchers use separate
admission files, and standalone Ninja scopes its fallback by graph and launcher
PID. Held parent leases remain in their recipe helper or runtime evaluator;
independent child Ninja invocations select their own scope. The `off` setting
retains conservative scheduling for computed recursive references.
Explicit `.NOTPARALLEL` and other execution constraints remain in force.
Supervisors acquire expansion admission before taking a shared job token and
transfer the live lease to their evaluator. Waiting expansion helpers therefore
leave the token budget available to an active recursive build.

Independent metadata validation uses batches with at most eight native workers.
Parsed Makefiles still retain content identities, so timestamp-preserving edits
invalidate reuse. Include certificates bind every implicit peer output. Deferred
recipe diagnostics remain recipe effects and do not invalidate an otherwise
unchanged frontend. Caller recursion flags are recorded before Makefile mutation.
Leading `./` aliases share content and freshness classifications while retaining
their original Makefile names. Include-producer prerequisites retain timestamp
freshness checks even when their parsed contents are unchanged.

The direct executor also lets dependency waiters run queued work when shared
prerequisites occupy other workers. Borrowed tasks have a lower dependency rank
than every active task and owned node on that thread. This prevents an acyclic
graph from acquiring a false same-thread dependency cycle through helping.
Ranks merge representations of the same output ownership; cyclic ownership
graphs and deep helper stacks retain ordinary waiting. Recipe admission,
`.NOTPARALLEL`, recursive serialization and the shared FIFO budget remain in
force. This executor fix applies in every profile, including `off`, so feature
ablations use the same scheduler on both sides.

FIFO admission uses one local reader at a time. A released inherited reservation
wakes that reader through a separate Linux event descriptor; the notification
never enters the token FIFO. The reader retries reservation ownership before
waiting for capacity held by other processes. This prevents an idle inherited
slot from leaving all queued recipes blocked. Systems without the wake descriptor
retain bounded retries and the existing interruption checks.

## Content-preserving output generation

The stdout producer participates in the inherited shared job budget, including
when the helper is invoked inside an opaque recursive build. An inherited
reservation is reused. Interruption while waiting for admission leaves the
previous output intact and does not start the producer.

Use an explicit stdout-producing command:

```sh
omktr write-if-changed config.h -- python3 generate_config.py
```

The helper writes a sibling temporary file, compares bytes and atomically
publishes changed content. Identical output retains its mtime. Existing regular
file permissions are preserved; new files use the normal umask. Producer stderr
and failure status remain visible. Failure leaves the prior output intact and
removes the temporary file. Symlink and directory outputs are rejected.

Pair this recipe with `.KATI_RESTAT: config.h` to let Ninja discard downstream
work when the generator produces identical content. Recipes are never rewritten
into this contract automatically. Producers should write the result to stdout,
not modify the destination themselves.

## Optional Linux filesystem monitor

Run these commands from the build working directory:

```sh
omktr monitor start
omktr monitor status
omktr build --enable_graph_optimization=monitor
omktr monitor stop
```

Starting installs directory watches and reconciles events before reporting ready.
Builds never start a daemon implicitly. The monitor caches batches of file
identities between inotify events; it brackets snapshots with event checkpoints.
Environment inputs and files outside the monitored workspace retain ordinary
checks. Ninja continues its own dependency scanning.

Watch loss, event overflow, restart, uncovered paths, ambiguous aliases and
unsupported filesystems fall back to ordinary validation. Eligible files must be
regular, have one link, and have an unambiguous path within the watched tree.
The initial filesystem allowlist is ext4, XFS, Btrfs and tmpfs; overlay and network
filesystems fall back. Stop and restart a monitor whose status requires fallback.
Socket and lock files use the reserved `.openmktr-monitor.*` names.

## Validation and performance

Run `python tests/graph_optimizations.py` alongside the
[portable and sanitizer gates](../CONTRIBUTING.md#run-the-portable-checks).
Coverage includes effects, dynamic evaluation, retained timestamps, corrupt
caches, include certificates, ownership conflicts, exports, monitor lifecycle
and output publication. CI runs correctness and snapshot suites with Default
and with the five opt-in switches explicitly enabled.

See [performance results](ninja-performance.md) for completed Linux measurements,
the separate FFmpeg profile comparison and their qualification limits.
The [PR 73 follow-up](pr73-followup-performance.md) records ownership-frontier
and computed-compiler measurements separately, including remaining costs.
Builds never start a monitor implicitly.

For external comparisons, follow the [campaign guide](../validation/README.md).
Pass, for example, `--candidate-option=--enable_graph_optimization=recursive`
to `validation/benchmark_ninja.py` when testing immediate import.
Record the baseline profile and both binary identities as well as the toolchain;
a comparison between revisions does not isolate the effect of a profile.

Runtime recipe contexts retain their checksums and structural validation. Recursive
variable expressions and variable objects are materialized only when inspected or
evaluated; definitions, origins and flavors remain observable immediately. Context
loading indexes views into an owned immutable buffer. Assignment precedence,
target-local overrides, exports and per-recipe mutations retain ordinary behavior.

On Linux, the generated launcher can validate large contexts once and pass an
invocation-local sealed memory descriptor to its workers. Workers map those bytes
read-only and check the executable and context file identities before reuse.
The private `KATI_RUNTIME_CONTEXT_FD` transport is protected from Make exports.
Changed contexts, unsupported descriptors and standalone Ninja invocations use
the normal checksum/validation path. Unused malformed expressions still fail.
The `.kati_contexts-*` manifest belongs to the generated graph's internal files;
no persistent evaluator or daemon is introduced.

Dependency resolution reuses lexical prerequisite normalization. Ninja generation
caches escaped target names and shares emitted normal-prerequisite fragments only
after exact sequence comparison. Cyclic graphs retain output-specific filtering,
and directory-alias sequences retain live filesystem checks across effects.
Order-only edges, target scopes and automatic variables retain their semantics.

The `compact` feature also factors long absolute build paths through Ninja
variables. It uses the parent of the build working directory only when that prefix
contains plain path characters; other paths keep their ordinary escaping. This
reduces repeated path text in the graph. Memory and loading-time effects depend
on the graph; measure them separately. Imported graphs use prefix-derived names.
