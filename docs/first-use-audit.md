<!-- SPDX-License-Identifier: MPL-2.0 -->
# Openmktr first-use review

This original review preserves the commands used at the time.
See the [follow-up verification](first-use-verification.md) for regression
results and the [current command guide](build-tools.md) for new builds.

26 December 2026 · Linux x86_64 · Revision `38420d8`

**The five-step demo worked. The first time I kept the output and switched build modes, I got a successful build of the wrong configuration.** The demo deletes the Direct output before trying Ninja. Skipping that deletion and changing a variable exposed the problem. I reproduced it with a text file and a compiled program.

I would address **01–04 first**. They can leave someone shipping the wrong binary, building without required configuration, losing hand-written files, or changing workspace state during a preview. **05–06** block reliable scripting and the graphical setup flow. The remaining findings cover command behavior, recovery and discoverability.

## The journey

| What I tried | What happened |
| --- | --- |
| Get a working command | Both local release packages identified the expected revision. The installer protected an occupied prefix. Getting from the archive to the demo required changing the example path. |
| Learn an unfamiliar Makefile | `--targets --json`, `--describe --public` and `--why` helped me find goals, read their descriptions and inspect dependencies. The help screen gave no indication that workspaces exist. |
| Build, edit and repeat | The README produced `hello from omktr` twice and then a Ninja no-op. Managed builds picked up changed sources, included settings and command-line variables once the graph was established. |
| Set up a C editor | `--compdb` exported the compile arguments. `--check-deps` and `--fresh-scan` found a missing `config.h` edge. Adding `-include main.d` cleared the finding. Editing the header then changed the executable's output. |
| Try a migration | A separate 20-call `--compare` trial edited a copied input on call 5. The external reference, Direct, managed and standalone Ninja each rebuilt the expected file and settled to no work. Each used its own tree, so this did not exercise switching in place. |
| Reuse a workspace | Synchronization, measured builds, XZ and Zstandard packing, restoration, storage inspection and prune preview worked. The prepared sources stayed untouched. Several accepted selectors and preview options behaved unexpectedly. |
| Configure Gentoo packages | I searched, selected, changed settings, reviewed diffs and saved to temporary configuration. A trial configured, compiled twice, tested, staged an install and removed it. The second compile changed zero files. Small windows and long lists made review difficult. |

## High priority

Run each Makefile example in its own empty disposable directory with `omktr` on `PATH`. The collision cases intentionally create files that the tool may replace. Never run conversion examples in the Openmktr checkout. Workspace commands operate on a separate cache even when the working directory is empty.

### 01 · The first Ninja build can keep a Direct artifact from another configuration

```sh
printf 'all: result\nresult: source\n\t@echo $(MODE) > $@\n' > Makefile
touch source
omktr MODE=A all
omktr build MODE=B all
cat result
omktr build MODE=B all
cat result
omktr build -B MODE=B all
cat result
```

The first managed run printed `[1/1] build result` and exited 0. The file still contained `A`. The repeat reported no work and kept `A`. Both the forced build and a fresh managed tree produced `B`. A Clang program built with `-DMODE=1` likewise printed `1` after switching to `MODE=2`. The standalone launcher also retained a previous Direct result.

The [first-use check](../src/main.cc#L2512-L2536) can accept a timestamp-current output without a previous recipe record and then record the new recipe as successful. This is distinct from Direct's documented timestamp behavior. **Use separate output trees or force the transition with `omktr build -B`.** Require evidence that an existing output matches the requested command before recording success, or make adoption explicit. Test the artifact bytes after switching and again after a no-op.

### 02 · Missing required Makefiles can silently change the build

```sh
printf 'include settings.mk\nall:\n\t@echo ran >> marker\n' > Makefile
omktr all
omktr build all
omktr --strict-compat all
omktr build --strict-compat all
cat marker
```

With no `settings.mk` or rule to generate it, all four commands succeeded and wrote four lines. The external reference stopped at line 1 with exit 2. The optional `-include` control worked, and a rule that generated the required file worked in both modes.

I then removed the include line. Both modes ran the recipe with `-f Makefile -f absent.mk all`. Even `omktr -f absent.mk --targets --json` returned 0 and an empty inventory. A mistyped path looks like a valid project with no targets.

Preserve whether an input is required through [include collection](../src/eval.cc#L1197-L1204) and [remaking](../src/main.cc#L1610-L1620). If it remains unresolved, name the file and referring line and stop before ordinary recipes. Keep optional and generated inputs working. Until then, check required configuration files independently.

### 03 · Managed generation can overwrite hand-written scripts

```sh
printf 'all:\n\t@echo ok\n' > Makefile
printf '# local environment\n' > env.sh
printf '# local launcher\n' > ninja.sh
printf 'local marker\n' > .kati_stamp
omktr build --ninja_dir . all
ls -l env.sh ninja.sh .kati_stamp
```

With no existing `build.ninja`, all three regular files became symlinks to generated content without a prompt. I also saw replacement of existing scripts inside `.openmktr/`. A hand-written `build.ninja` alone correctly triggered refusal in managed mode. Legacy `--ninja --regen` replaced that graph as the README warns.

**Choose a new, dedicated graph directory.** Extend the [managed graph check](../src/main.cc#L451-L472) to all [published paths](../src/generation.cc#L850-L868) before any replacement. A collision should identify the path and leave the whole set intact.

### 04 · Manager workspace operations ignore `--dry-run`

I mounted a disposable cache at the manager's default location inside a container and created an expanded workspace named `alpha`. I checked `omktr-manager workspaces --workspace-action list` before and after each command. **Do not replay these on a live cache.**

```sh
omktr-manager workspaces --workspace-action pack --name alpha --dry-run
omktr-manager workspaces --workspace-action unpack --name alpha --dry-run
```

Both exited 0. The first changed `packed` from false to true and the second restored the tree. The package configuration dry run correctly left the package disabled. The same global flag therefore gives different guarantees. The [workspace dispatcher](../tools/omktr_manager.py#L1243-L1253) should preview the operation or reject the combination before calling the helper. Use `list`, `status` or `storage` for inspection meanwhile.

### 05 · Query mode confuses pending work with errors

The [documented contract](../README.md#common-options) makes `omktr -q all` useful to scripts. These were the actual results in fresh directories.

| Input | Expected exit | Actual exit |
| --- | --- | --- |
| No Makefile | 2 | 1 |
| Recipe indented with four spaces | 2 | 1 |
| `$(error broken)` | 2 | 1 |
| `all: missing` with no producer | 2 | 2 |
| Buildable missing output | 1 | 1 |
| Same output after building | 0 | 0 |

For the last three rows, stdout said `kati: Nothing to be done` in every case, even alongside a missing-prerequisite error on stderr. I also saw that message when `-t` created a file. Map startup, parsing and evaluation failures to 2 in query mode. Suppress the [no-op announcement](../src/exec.cc#L1446-L1452) on questions, errors and actual timestamp updates. Until fixed, treat 1 as ambiguous and retain stderr.

### 06 · The default graphical window hides the primary actions

On a 1366×768 display, the [manager](../tools/omktr_manager.py#L665-L667) opened at 1280×688. After selecting a package I could edit its build mode, but the three action labels were gone. The Review tab alone does not stage changes. I measured the actual Tk controls after layout.

| Window | Review changes | Catalog and workspace controls |
| --- | --- | --- |
| 640×480 minimum | Unmapped | Search button, Clear, Refresh catalog and workspace action buttons absent |
| 1280×688 default | 4 px high, requested 34 px | Search clipped, Clear and Refresh catalog absent |
| 1280×720 | 34 px | Clear clipped, Refresh catalog absent |
| 1280×768 | 34 px | All three catalog buttons visible |

[Default window](screenshots/first-use-default.png) · [Minimum workspace view](screenshots/first-use-workspaces.png) · [Taller window](screenshots/first-use-tall.png)

Reserve space for the buttons and status first, then shrink or scroll the table and editor. Test that the labels and click targets are visible at startup and minimum size. Calling a hidden Tk button programmatically still works, which explains why a scripted interaction can pass.

## Other behavior worth fixing

### 07 · A named cleanup can pack every eligible workspace

I created two expanded workspaces, `alpha` and `beta`, in one private cache. `omktr workspace list --name alpha` listed both. Then `omktr workspace gc --name alpha --idle-seconds 0` returned `{"packed_workspaces": 2}`. Both had `packed: true`. The operation compresses data and adds restore work. It did not delete either workspace.

The [guide](workspaces.md#measure-retained-work-and-control-storage) describes named filtering for storage and prune. The [maintenance loop](../tools/omktr_workspace.py#L613-L639) silently accepts a name for list and gc without filtering. Honor the selector or reject it before processing any profile. Use `pack --name alpha` for a single workspace.

### 08 · Conversion flags alone run the default recipe

```sh
printf 'all:\n\t@echo ran >> marker\n' > Makefile
omktr --regen all
omktr --ninja_dir graphs all
omktr --regen_debug all
cat marker
```

I expected graph operations from the descriptions in the [options table](../README.md#common-options). All three invocations ran Direct and left three lines. Adding `--ninja --regen --ninja_dir graphs` generated files without appending another line. These are mode modifiers. Label their required mode in help and warn or reject ambiguous combinations before running recipes. Retain intentional recursive use of debug settings.

### 09 · A failed context switch changes the next build

Starting with a working default workspace, I ran `omktr workspace run --name alpha --context debug` without fresh sources. The request for `--source` was reasonable. However, `workspace list` already marked the empty debug profile current. Repeating the previously working `omktr workspace run --name alpha` failed too.

Passing `--context=` restored the previous default and produced a no-op. [Check for the required source](../tools/omktr_workspace.py#L1362-L1384) before publishing a new selection. A failed attempt should leave the previous working selection intact.

### 10 · The terminal manager can hide errors and the save confirmation

In an 80×24 terminal with 50 packages, I pressed Down twice, then `s` before review. No error appeared. I selected the third row, configured it, reviewed with `r`, returned with Enter and saved with `s`. Neither the staged message nor the save confirmation appeared. The configuration changed and the row became managed. Repeating on the first row showed all three messages.

The [terminal view](../tools/omktr_manager.py#L1095-L1148) appends feedback after the package rows, then clips the list. At 80 columns the shortcut text also ended at `a ad` and `q quit`, hiding Disable, Refresh and Help. The jobs prompt omitted its current value and the review cut off long lines with no horizontal navigation. Reserve a status row, wrap prompts and allow the full diff to be read. Start with mode and jobs instead of asking about graph exclusions first.

### 11 · Large graphical batches push the diff and Save out of view

Selecting 45 packages with names like `dev-libs/sample-library-01` and staging a change filled the 1280×688 Review pane with package names. The diff and the Save, Back and Discard buttons disappeared. A single-package review fit in the same window. I invoked the staging control through Tk to get past finding 06.

Use a fixed-height summary with an expandable list, then reserve the bottom row for actions. Keep the diff scrollable independently. [Batch review screenshot](screenshots/first-use-batch.png)

### 12 · Missing Ninja looks like a missing project file

With Ninja absent from an otherwise working test `PATH`, Direct ran. `omktr build all` generated a graph, then exited 1 with `execute build subprocess: No such file or directory`. Adding only Ninja to the same path fixed the command. `omktr workspace diagnose --mode managed` reported `ninja: null` and `ninja_required: true` but exited 0.

Name the executable and minimum version in the failure, and suggest checking `ninja --version`. A Direct suggestion would help users with a standalone binary. Identify which program failed for other subprocess errors too.

### 13 · The profile field from status is rejected by `--profile`

`omktr workspace status --name alpha` returned an absolute directory in `profile`. Passing that value back with `--profile` produced “workspace has no selected configuration” and advised rerunning with `--source`. The short ID from `workspace list` worked immediately. Expose a consistent `profile_id` alongside the [path](../tools/omktr_workspace.py#L1457-L1464) and distinguish an unknown ID from an uninitialized workspace.

## First-use friction

These observations are usability judgments. The underlying behaviors may be intentional.

### 14 · Archive users have to translate the first example

The [archive instructions](../tools/package_release.py#L124-L133) first put me inside the extracted directory for installation. From there the suggested `./openmktr-v0.0.0/bin/omktr --version` failed with 127. `./bin/omktr --version` worked. The [demo](../README.md#try-it-in-five-steps) assumes a source build at `$(pwd)/omktr`. Provide a parallel entry point for installed users with `omktr_binary="$HOME/.local/bin/omktr"`, a PATH example and a Ninja version check before step four.

The plain installer correctly refused a second install. Switching that prefix to versioned mode also failed. Mention the [side-by-side option](switching.md#upgrade-and-roll-back-a-verified-archive) before the first install command. I successfully installed, selected and removed one version under a separate prefix.

### 15 · Help makes several commands hard to discover

`omktr --help` and `omktr build --help` were identical. Neither mentioned `workspace`, `monitor`, `write-if-changed`, `--why` or `--ninja_dir`. Entering `omktr workspace` in an empty directory reported a missing Makefile. In a project with a literal `workspace` goal it ran the recipe. A misspelled action such as `workspace runs` also became Make goals.

Preserve literal goals and show `omktr workspace --help` in the main help. Include one managed example that puts `build` first. `omktr build -C project all` worked, while `omktr -C project build all` treated `build` as a target. A one-line hint would also help after `Unknown flag: --proifle` or the common space-indented recipe error `missing separator`.

### 16 · Workspace help does not explain what follows `--`

The [guide](workspaces.md#build-and-upgrade) says “Additional build arguments or commands”. I tried `-- all` and `-- -j2 all`. The helper tried to launch executables named `all` and `-j2`, respectively. `-- omktr build -j2 all` worked. `workspace run --help` showed the same global options as `workspace --help`, including `--mode direct`, which only works with diagnose. Show the full-command requirement and an example under run.

### 17 · Filtered-out packages stay selected

I selected `dev-libs/libxml2`, searched for `sys-libs` and selected `sys-libs/zlib`. Only one visible row was highlighted, but review included both packages. The count and review summary disclosed the two selections. Retaining a selection across searches is useful for batches, yet a plain click can now affect an invisible package. Show “2 selected, 1 hidden” with a way to clear the selection independently of the search. [Filtered review screenshot](screenshots/first-use-filter.png)

### 18 · The CPU shortcut can exceed the automatic job limit

On the Performance tab, “Use available CPUs” was below the visible portion of the settings and separated from Parallel jobs. Clicking it proposed 16 jobs on a container where `workspace diagnose` reported affinity 16 and quota 3. Direct's automatic profile used 3. The [shortcut](../tools/omktr_manager.py#L1066-L1082) counts affinity and writes an explicit override. Put it beside Jobs and label the detected limit and override. Inherit remains a useful choice because Portage may build under different limits.

## Evidence and limits

- I used a clean Git archive and the local Chimera images with Clang 23.1.8, Ninja 1.13.2 and Python 3.15.3. I built from source, packaged both binaries locally using the workflow's `v0.0.0` test version and verified the generated checksums. I did not download or authenticate a published release.
- I repeated findings 01–03, 05, 07–09 and 13 against both packages. I also tried stdin, directories with spaces, parallel and recursive recipes, exports, dry runs, forced and keep-going builds, failure recovery, profiling, JSON timelines, the filesystem monitor and `write-if-changed`. The external comparison used GNU Make 4.4.1 only in a separate comparison image.
- The screenshots are actual Tk 8.6 widgets under Xvfb with synthetic package rows. I used real curses sessions in a pseudoterminal, temporary configuration, a simulated Portage catalog and local saves in place of authentication. The workspace CLI invoked the real helper against a private cache. No live Gentoo repository, system configuration, package merge or polkit prompt was involved.
- Focused checks passed in `build_tools.py`, `build_reliability.py`, `semantics_compat.py`, `timeline.py`, `workspace.py`, `release_packaging.py`, `manager.py`, `manager_frontend.py` and `manager_terminal.py`. `portage.py` had 12 passes and one skip requiring a binary configured with an absolute Ninja path. This exploratory review did not run the full CI or sanitizer suites.
