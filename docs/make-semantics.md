# Makefile evaluation and option compatibility

Run `omktr --features-json` for a machine-readable list of supported probes,
mode differences and jobserver styles. Makefiles can use `$(.FEATURES)` for the
common feature names. The compatibility banner remains available for configure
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

Spaces separate words in most Make functions. Flattening names into a list
such as `$^` can lose their boundaries. Test complex escaping with the actual
compiler's dependency output. The focused suite covers spaces in directories,
escaped spaces, hashes, colons, dollars and literal backslashes.

## Recursive builds

`--jobserver-style=fifo` selects the supported FIFO protocol. An explicit
incompatible style is diagnosed. An inherited FIFO remains owned by its
creator. Effective `-Otarget`, `-Oline`, `-Orecurse` and explicit `-Onone`
settings propagate in `MAKEFLAGS`. Ninja also applies its own output handling
around the commands it runs. `--warn-undefined-variables` reports missing
project references with the source file, line number and variable name.
