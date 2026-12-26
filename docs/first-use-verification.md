<!-- SPDX-License-Identifier: MPL-2.0 -->
# First-use verification

26 December 2026 · Linux x86_64 · Follow-up to the [18 findings at 38420d8](first-use-audit.md)

See the [performance follow-up](first-use-performance.md) for paired timings,
first-build costs and the recursive build regression found during benchmarking.

**I kept the Direct output, changed the configuration, and built again.** Both Ninja entry points produced the requested value on the first attempt. A repeat did no work. The same sequence worked with a compiled Clang program, where I checked the executable's output after each change.

## What changes for users

- For an ordinary project, use `omktr -j4 all` or `omktr build -j4 all`. A first Ninja build can now run more recipes. It needs evidence of a successful matching recipe before it trusts an existing file output.
- If a prepared tree deliberately ships generated files that must stay untouched when current, use `omktr build --adopt-current all` or `omktr --ninja --regen --adopt-current all` consistently. This explicitly trusts timestamps for files without prior recipe records. The BFD-style documentation and prebuilt intermediate fixtures exercise that choice.
- Prefer separate output trees for alternating engines or configurations. An external rewrite of an output after Ninja has recorded a successful command can still appear current. Use `omktr build -B` to refresh such a tree. Direct follows Make timestamps by default.
- Use a dedicated directory for conversion. Managed generation checks public output paths. Standalone `--ninja` remains an explicit request to publish the graph and launcher in the selected directory.

## Six high-priority findings

| ID | Repeat of the original action | Observed after the fix |
| --- | --- | --- |
| 01 | Direct with A, then managed or standalone with B, then repeat | Output changed to B and stayed B. The compiled program printed 1, 2, 2, 3 and 4 in sequence. Only four compilations ran. |
| 02 | Omit a required include or a second `-f` file | The command named the file, returned an error and left the recipe marker absent. Missing optional includes worked, and a generated include was remade before the ordinary goal. Missing `-f` also failed target inventory. |
| 03 | Place a hand-written graph, launcher, environment script or stamp in the graph directory | Managed builds refused the occupied path before publishing links. I checked the original bytes and file types in both `.` and `.openmktr`. |
| 04 | Pass `--dry-run` to manager pack, unpack or gc | All three exited 2 before dispatch. A second listing of the disposable cache verified unchanged packed states. List, storage and prune preview remained available. |
| 05 | Ask `-q` with a missing file, syntax error, evaluation error, missing dependency, pending goal or current goal | Exit codes were 2, 2, 2, 2, 1 and 0. Queries and a real `-t` update produced no misleading no-work announcement. |
| 06 | Open Tk on a 1366×768 screen and resize to the minimum | Real widgets were mapped with usable dimensions at 1280×688 and 640×480. The list and editor scroll while the actions stay in view. |

## Remaining twelve findings

| ID | Repeat of the original action | Observed after the fix |
| --- | --- | --- |
| 07 | List and compress idle workspaces with `--name alpha` | Only alpha appeared and only alpha was packed. Beta remained expanded. The manager also passed the selector through. |
| 08 | Use `--regen`, `--regen_debug` or `--ninja_dir` in Direct | Each identified the required mode and stopped before recipes. Explicit conversion succeeded. The Portage adapter sends regeneration diagnostics during Ninja compilation. |
| 09 | Switch to an uninitialized context without `--source` | The index stayed byte-for-byte unchanged. The next plain run reused the previous configuration. |
| 10 | Move to row three in an 80×24 terminal with 50 packages | The warning to review, staged message and save confirmation were visible. The pseudoterminal test also resized the display. Prompts start with mode and jobs. Long prompts and review lines wrap. |
| 11 | Select 45 packages and review | The file diff and Save remained visible even at 640×480. I saved to a temporary configuration and checked all 45 package states. |
| 12 | Remove Ninja from the search path | The error identified the executable, minimum version and `ninja --version` check. Managed and standalone diagnostics returned failure with JSON intact. Direct diagnostics succeeded. |
| 13 | Reuse the profile reported by status | Both `profile_id` and the matching full path worked. An unknown ID and an unrelated path were rejected with guidance. |
| 14 | Start inside each extracted archive | `./bin/omktr --version` worked. I tested PATH, local and versioned installs, occupied-prefix protection, selection and removal in temporary directories. |
| 15 | Start with help and try common mistakes | Direct and managed help show different entry points. Workspace, monitor, write-if-changed, `--why` and graph options are discoverable. A typo suggests help and a malformed recipe mentions tabs. Literal Make goals remain usable. |
| 16 | Request workspace run help and pass `-- all` or `-- -j2 all` | The help and executable error show a full command. `-- omktr build -j2 all` worked. Run help omits the diagnose-only mode option. |
| 17 | Select two packages and filter down to one | The selection showed one hidden package. Clear selection removed both without resetting the query. Filtering preserved pending changes. |
| 18 | Set explicit jobs under a CPU quota | The shortcut next to Jobs displayed and applied 3 under a three-CPU quota. A separate test capped 16 affinity CPUs at 3 for a fractional quota of 2.5. Inheritance remained available. |

[Performance and jobs](screenshots/verified-performance.png) · [Filtered selection](screenshots/verified-filter.png) · [Batch review](screenshots/verified-review.png) · [Minimum window](screenshots/verified-minimum.png) · [Workspace actions](screenshots/verified-workspaces.png)

## Familiar GNU Make workflows

I used GNU Make 4.4.1 only as an external reference in the separate comparison image. The [portable project test](../tests/build_reliability.py) uses Openmktr, Clang and the supported shell tools.

| Check | Result |
| --- | --- |
| Shell usage | All 17 paired GNU Make and Direct probes agreed. They covered command-line and environment precedence, long options, preview, freshness, virtual and forced updates, multiple goals, clean, touch, stdin and three error cases. |
| C build from a directory with spaces | `-C`, `-f`, parallel pattern rules, compiler depfiles, a recursive child and exports worked. GNU Make, Direct and managed Ninja produced 12, then 13 after a header edit. Each rebuilt only the affected object and relinked during that edit. |
| Delivery and recovery | Staged install produced 13. Uninstall removed the staged file. A failed `-k` goal left independent work runnable. Recovery, clean and rebuild produced the expected results. |
| Migration trial | With 20 calls per engine and a copied input edited on call 5, all four engines rebuilt the one expected file, matched the clean reference and settled to zero extra work. |

**Two differences matter for automation.** GNU Make returned 2 on the intentional `-k` recipe failure. Openmktr Direct and managed Ninja returned 1. Check for nonzero on ordinary build failure and use the three-way contract only for `-q`. In this project, adding `DESTDIR=stage` for install caused managed Ninja to compile both objects and relink again. GNU Make and Direct reused the existing executable. All three staged identical program behavior.

### Incremental comparison

The [controlled comparison suite](../validation/incremental/README.md) passed all 27 scenarios at one job and all 27 at four jobs. Each scenario ran with GNU Make, Direct, managed Ninja and standalone Ninja in its own tree. All 216 engine runs passed the artifact and work checks. There were no missed updates, stale or missing outputs, extra rebuilds or unexpected work on the settled repeat.

The cases use explicit dependencies, compiler depfiles and recursive Makefiles. Each project exercises a quiet repeat, editing one source, changing a shared header, regenerating a header, discovering a new dependency, deleting an object, changing tracked flags, editing an included Makefile and recovering from an interrupted build.

To repeat with an external GNU Make installation, run these commands from the repository root with a fresh output directory. The comparison reads the manifest and builds only in disposable copies.

```sh
evidence=$(mktemp -d)
for jobs in 1 4; do
  omktr --compare --make gmake --manifest validation/incremental/projects.json \
    --jobs "$jobs" --output "$evidence/jobs-$jobs" || break
done
```

## Environment and limits

The Chimera Docker build and its full test command passed. The snapshot suite matched 860 of 860 scenarios in both the default and optional graph configurations. All 34 revised expectations were diagnostics on existing failures. Their exit statuses and resulting files stayed unchanged. The changed C++ files passed the repository format check.

The default image skips two workspace checks that require strace and ccache and one adapter check that requires a configured absolute Ninja path. I ran those separately. All seven workspace lab checks, all thirteen adapter checks and the installed comparison CLI check passed.

I built local `v0.0.0` test packages and verified their SHA-256 sums in Chimera. Both musl and static packages passed the [five-step example](../README.md#try-it-in-five-steps) and the 30 build reliability checks. I also tested target discovery, JSON explanations, the compiler database, missing and repaired header dependencies, timestamps, timelines, file monitoring, source synchronization, measured builds, XZ and Zstandard, restore, storage and prune preview.

The GUI used real Tk widgets on Xvfb and the terminal used a real pseudoterminal. Package discovery was simulated. Saves and the six-phase Portage trial used disposable directories. The manager workspace commands invoked the real packaged helper in a private cache. No system Portage configuration, live merge, authentication dialog or published release was involved. These observations apply to the tested projects and environments.
