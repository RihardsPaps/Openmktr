# Build timelines

Capture a build from its usual working directory. Use a separate trace file
for each run you want to compare.

~~~sh
omktr -j4 --timeline=/tmp/direct.json all
omktr --ninja -j4 --timeline=/tmp/managed.json all
~~~

Open the resulting JSON in Perfetto's trace viewer. For a quick summary, the
top-level `criticalPath.targets` array lists a measured chain from input to goal.
The `criticalPath.duration_us` field adds the recipe durations on that chain.
A missing chain is represented by JSON null. The trace uses the Chrome trace
event format, with timestamps and durations in microseconds.

## Reading the trace

- Phase events cover evaluation, graph generation and execution where available.
  A managed build reports the generator as one validation and generation phase.
  Running `omktr --emit-ninja=. --timeline=generator.json` records generation alone.
- For Direct builds, target events report freshness decisions. Recipe events
  show exit status and flag recursive calls. Each target ID identifies one
  output. Its parent IDs point to consumers. The critical flag marks a longest
  chain of recipe work through regular and order-only prerequisites.
- A parallel Direct queue interval starts when the last scheduled prerequisite
  finished, or at scheduler startup for a leaf. It ends when the worker takes
  the task. Resource intervals cover admission to a shell, including process,
  FIFO and recursive build coordination. The subprocess duration includes
  child builds and synchronized output handling.
- Managed Ninja reports whether the generation was published or reused. It
  imports newly appended rows from Ninja's log. Durations have millisecond
  precision. Times are relative to the supervisor's launch, and overlapping
  rows occupy separate display lanes. A replaced or compacted log can prevent
  import. Check `ninjaLog` in the JSON.
- When `staticGraph` is true, the managed critical path joins observed rows to
  static build records from the pinned generation's public graph. Outputs
  sharing a producer count once. Dynamic depfile relationships, Ninja queue
  waits and the internal steps of a recursive invocation are unavailable.
  A graph with includes, shards, unsupported variable references, unmatched
  log rows or over 64 MiB of records keeps its timings and omits the chain.

The longest chain excludes time waiting for a worker or token, time spent
parsing, and barriers without an observed dependency edge. It can be shorter
than elapsed wall time. No-op runs, failed generation, and logs with no
measurable work can have no chain. A Makefile restart begins a fresh trace.

## Output and cost

Paths are relative to the final working directory after directory switches.
Choose an existing output directory outside any source glob. The writer
publishes a private file atomically and refuses to replace symlinks or files
without an Openmktr trace header. Recipe text and environment values are
excluded. Target and file names can still be sensitive.

Tracing is opt-in. It buffers events and dependency information in memory,
then serializes them before returning. Direct tracing adds per-target and
per-command measurements. Managed tracing reads the added portion of the log
and, when work ran, the static graph. For performance comparisons run the
same command with tracing disabled. The timeline option does not enter
managed graph identity.

Run `python tests/timeline.py` to exercise parallel overlap, critical path,
cache hits, managed log reuse, generator-only operation, failures and output
safety in temporary workspaces.
