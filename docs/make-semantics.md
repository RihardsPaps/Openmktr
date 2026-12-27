# Makefile evaluation and option compatibility

Run `omktr --features-json` for a machine-readable list of supported probes,
mode differences and jobserver styles. Makefiles can use `$(.FEATURES)` to check the
active mode. Run `omktr --ninja --features-json` to inspect the Ninja probes. The compatibility banner remains available for configure
scripts. For repeatable coverage see `tests/semantics_compat.py` and the
[external comparison matrix](tested-features.md).

## Selecting inputs and goals

- Directory switches apply in order. For example, `omktr -C tree -C sub -f Rules`
  looks up `tree/sub/Rules` relative to the caller.
- `--eval=TEXT` and `-E TEXT` evaluate Make syntax before reading files. Options
  run in the order given and participate in recursive invocations and graph
  regeneration. Ordinary file assignments can replace these early assignments.
  A command-line variable assignment has its usual higher precedence.
- `MAKEFILES` names whitespace-separated optional preloads. These files are
  evaluated before the normal makefiles and their rules are excluded from
  implicit default-goal selection. A missing preload may be created later.
  Treat preloads and evaluation options as trusted code. Make functions can
  execute commands during evaluation, including during inspection.
- `MAKEFILE_LIST` records inputs as they are read. `MAKE_RESTARTS` counts
  restarts after remaking makefiles in the current invocation. A recursive
  child starts its own count.
- `.DEFAULT_GOAL` is visible as declarations are read. Assigning it an empty
  value resumes selection at the next eligible rule. Pattern rules and
  dot-prefixed names without a slash do not supply the implicit goal.
- A selected `.RECIPEPREFIX` change affects included files and subsequent
  statements in the caller. Reset it to an empty value to restore a tab.

## Remaking inputs and choosing implicit rules

A failed required include stops the build before ordinary goals, even under
`-k`. An unavailable `-include` or `sinclude` can be skipped. Requesting the same
file as a goal still requires a successful build. A query reports pending
work when remaking an include could change the graph. A preview that needs
new rules names the file and stops. For always-checked files such as
`VERSION: FORCE`, an inspection or preview can use an existing copy with a
warning. Run a normal build to evaluate the generator.

Openmktr skips phony makefiles during automatic remaking. A missing
required phony include therefore fails before any ordinary goal runs.
Declare generated configuration files as real targets. A change to their
modification time, even by one nanosecond, triggers a fresh evaluation.

An explicit goal can start implicit rule search without a Makefile. For
example, `omktr hello` can link `hello.c`. The C and C++ suffix recipes
honor `COMPILE.c`, `COMPILE.cc`, `COMPILE.cpp`, `COMPILE.C` and `OUTPUT_OPTION`.
For a recipe-less rule such as `lib.a: lib.a(one.o) lib.a(two.o)`, Openmktr
updates the archive in one invocation of `$(AR) $(ARFLAGS)`. The shorthand
`lib.a: lib.a(one.o two.o)` works too. This form uses the archive timestamp.
In a custom member recipe, `$@` names the archive and `$%` the member.
Direct also supports standalone member prerequisites such as
`all: lib.a(one.o *.obj)`. It matches the wildcard against existing members
of the archive and reads timestamps from portable ar headers, including
System V and BSD long names. The built-in `(%): %` recipe runs
`$(AR) $(ARFLAGS) $@ $<`. With an archiver that writes deterministic zero
dates, set `ARFLAGS=rcU` to retain input timestamps when available. Archive
dates have whole-second resolution. For a custom rule, an empty `(%): % ;`
can defer the write to an archive recipe that uses `$?`. Direct serializes
member writers for each archive in one build. Ninja supports the aggregate
form above and explicit recipes. Use a single writer in a Ninja graph.

With `.SECONDEXPANSION`, implicit search checks the expanded inputs before
accepting a candidate. An unavailable prerequisite can leave another recipe
eligible. For static patterns the stem includes the target's directory.
For instance, `src/file.o: %.o: generated/%.c` needs `generated/src/file.c`.

Each double-colon entry has its own prerequisite list. In a serial Direct
build the prerequisites and recipe of an entry can finish before the next
entry is visited. For overlapping grouped rules such as `a b &::` and
`b c &::`, requesting `b` selects both entries. Requesting just `a` selects
the first entry. Each selected grouped recipe runs at most once.

## Variables and paths

Pass a multiline value as a single quoted argument. For example, in a POSIX
shell, `omktr "VGX_BUILD=$settings" all` keeps embedded newlines in the
assignment. A recursive `=` assignment still expands Make references on use.
Use `$(value VGX_BUILD)` to read the original text.

Built-in tools such as `LD` (`ld`) and `AS` (`as`) have `default` origin.
An environment value, even an empty one, takes precedence over a default.
`-r` disables built-in rules and keeps their variables. `-R` disables both.
Openmktr keeps `CXX=c++` and `RANLIB=ranlib`. Commands such as `$(COMPILE.cpp)`
expand the current compiler and flags when used in an explicit recipe.

`private` keeps a binding local to its scope. For a target-specific private
binding, prerequisites see the value that was in scope before the override.
A private global binding can be used while reading the file and is hidden
in target recipes.

In this example, `omktr LD=ld.lld module.o` appends `-u keep_me` only when
linking `module.o`. A change to `config` triggers the link again while
[`.EXTRA_PREREQS`](build-tools.md#resolve-hidden-inputs-and-grouped-outputs)
keeps `config` out of `$^`.

~~~make
module.o: private override LD += -u keep_me
module.o: .EXTRA_PREREQS := config
module.o: core.o runtime.a
	$(LD) -r -o $@ $^
~~~

| Assignment | Evaluation |
| --- | --- |
| `::=` | Immediate expansion, simple variable |
| `:::=` | Immediate expansion, dollar signs escaped, recursive variable |
| `!=` | Run the shell once, fold embedded newlines into spaces, retain recursive expansion |

Read `$(.SHELLSTATUS)` immediately after a shell assignment to capture its
exit code. An assignment command can return a nonzero status without ending
the build.

Use Make escaping for filenames in rules, prerequisites and included
dependency files. Use shell quoting separately when substituting individual
paths into recipes.

~~~make
-include obj\ dir/item.d
obj\ dir/item.o: src\ dir/item.c
	$(CC) -c "$<" -o "$@"
~~~

If a recipe fails only in a checkout such as `Source checkout`, check
how it passes paths to the shell. `"$(OUT)/audit.o"` stays one argument.
An unquoted `$(OUT)/audit.o` can split at the space in the checkout name.
For project-relative paths, `cd "$TASK_ROOT"` before invoking `omktr`
and use `ROOT := .` in the Makefile.

Spaces separate words in most Make functions. Flattening names into a list
such as `$^` can lose their boundaries. Test complex escaping with the actual
compiler's dependency output. The focused suite covers spaces in directories,
escaped spaces, hashes, colons, dollars and literal backslashes.

## Ordering and status

| Operation | Success | Pending work | Error |
| --- | --- | --- | --- |
| Direct and managed Ninja builds | 0 | — | 2 |
| Direct `-q` | 0 (current) | 1 | 2 |

Inspection commands and standalone generators have their own status conventions.
For Direct queries, a phony goal with a recipe usually has work. A phony
alias with only current prerequisites does not. Literal submakes can propagate
a child's status. Compound recursive shell commands count as pending without
running them. **A line prefixed with `+` can execute during a Direct `-q`
query**, including its writes to the filesystem. Managed Ninja rejects
`-q` and `-t` with status 2.

- Direct `-n` previews the chain of actions. A literal `$(MAKE)` or `${MAKE}`
  reference or a `+` prefix can still cause execution. Direct `-t` runs those
  lines and touches real targets in place of ordinary commands. Combining
  `-n` and `-t` previews the touch. `-B` forces a rebuild.
- `.WAIT` and target-specific `.NOTPARALLEL` order work without adding a
  timestamp dependency. The next branch waits for earlier prerequisites to
  finish. With `-k`, an independent branch can proceed after a failure.
  A grouped recipe computes `$?` against the oldest member, including a
  missing member. Cleanup checks prior existence and `.PRECIOUS` per file.
- Cleanup retains an explicitly requested intermediate and any intermediate
  present before the build. Normal cleanup still removes temporary outputs
  created for another goal.
- `-W FILE` makes consumers see a new input. `-o FILE` suppresses its producer
  and ignores its timestamp. In Ninja this also permits first-use timestamp
  checks for existing direct consumers. Other inputs can still force a rebuild.
  Regenerate standalone graphs without those flags to clear the overrides.
- `-S` or `--stop` cancels `-k`. `--no-silent` cancels `-s`. Both work with
  inherited options.

### Job limits

Openmktr uses automatic parallelism. A fixed `-jN` or `--jobs=N` overrides
inherited `MAKEFLAGS` job counts, which override `KATI_JOBS`. Bare `-j`
requests the automatic limit. In Direct builds with automatic jobs, goals
run in command-line order and independent prerequisites can run concurrently.
Direct can use a serial walk for small graphs dominated by messages or
implicit intermediates. Use `-j1` when a script needs serial traversal.
Declare dependencies between recipes that consume one another's outputs.
This order survives restarts after remaking included Makefiles.
Use two invocations for destructive and constructive phases when a fixed
budget or Ninja could allow goals to overlap. CPU affinity and visible Linux cgroup quotas cap that
limit. Fractional quotas round up. If affinity is unavailable, the online
CPU count supplies the initial limit.

`-lN` delays additional recipes while the load average is at least N. One
recipe can always progress. Zero serializes and bare `-l` clears the limit.

### Check build order

In Direct, `--shuffle` and `--shuffle=random` choose a seed. Use
`--shuffle=57` for a repeatable traversal or `--shuffle=reverse` for a
simple ordering check. `--shuffle=none` cancels an inherited setting.
A failed ordinary build prints the replay option. The seed controls the
Openmktr traversal, with no guarantee of matching GNU's permutation or
of repeating parallel completion order. Use `-j1` to inspect the order.
Scheduling preserves automatic variables such as `$<` and `$^` and leaves
prerequisite lists with `.WAIT` or `.NOTPARALLEL` constraints in place.

## Recursive builds

Use `$(MAKE)` to invoke the current executable. `$(MAKE) build -C subdir all`
asks for the two literal goals `build` and `all`. Use `$(MAKE) --ninja -C subdir all`
for a managed Ninja build.

Openmktr can join a [GNU Make jobserver](https://www.gnu.org/software/make/manual/html_node/Job-Slots.html)
advertised through `MAKEFLAGS`. With `-jN` for N greater than one, the
default transport is a FIFO. Select `--jobserver-style=pipe` for pipe-based
clients. With automatic jobs, Openmktr creates a shared FIFO on demand
and advertises it in the child’s `MAKEFLAGS`.

For other build tools, mark the recursive recipe with `+`, as in
`+gmake -C child`. Only recursive recipes receive the pipe
descriptors. On Linux the pipe client needs `/proc/self/fd`. Unavailable
inherited endpoints trigger a warning and serial fallback. Omit explicit
job counts on submakes to share the parent's budget. A submake run by
`$(shell ...)` sees the incremented `MAKELEVEL` and can reopen a FIFO.
Pipe descriptors stay closed in this context, so the submake reports the
missing jobserver and runs serially.

Ninja can share an inherited FIFO when there is no explicit job option.
Use the generated launcher for standalone graphs. It restores the recorded
recipe environment and shares Openmktr's job limit with recursive children.
A nested Ninja borrowing one reservation runs serially so separate helpers
cannot claim that slot twice.

Effective `-Otarget`, `-Oline`, `-Orecurse` and explicit `-Onone`
settings propagate in `MAKEFLAGS`. Ninja also applies its own output handling
around the commands it runs. `--warn-undefined-variables` reports missing
project references with the source file, line number and variable name.
