// FORK MODIFICATION NOTICE (2026)
// Share include remake roots across leading current-directory prefixes.
// Resolve explicit directory goals in exported Ninja graphs.
// Hold the validated generation lease until managed Ninja finishes.
// Defer indexing phony names until a makefile remake needs them.
// Expose Direct archive and jobserver support.
// Handle missing required includes, remake outcomes and fatal diagnostics.
// Keep Make inputs literal and retain precise timestamps across rebuilds.
// Classify include remakes per root and honor implicit compile commands.
// Commit compiler evidence only for successful Ninja recipes.
// Fall back to a serial build when the shared jobserver cannot start.
// Preserve resolver misses from includes and goals in Direct cache checks.
// Dispatch one literal-goal command and isolate managed Ninja state.
// Normalize build statuses and support literal Make goals and preflight.
// Limit remake diagnostics to unresolved required inputs on large depfile
// trees. Require recipe evidence, validate parser inputs and distinguish query
// errors. Normalize requested goals using the same paths as rule declarations.
// Keep the original command-line values for recursion after local overrides.
// Supply implicit tool variables and carry multiline assignments to children.
// Trace Direct and managed Ninja builds without modifying generator identity.
// Propagate output sync, ordered directories, --eval, preloads and restart
// counts. Disambiguate recursive goals and inspect the managed Ninja graph.
// Allow small stamp validation when the optional monitor is absent.
// Advance eligible recursive import hints only after successful Ninja builds.
// Keep a shared direct job budget without creating a FIFO on a no-op build.
// Certify quiet include passes with absent markers and generated leaves.
// Revalidate small effect-free stamps under the existing build lock.
// Avoid unused include certificates and redundant single-root probes.
// Test ordinary Ninja input timestamps in the existing recipe supervisor.
// Run supervised generation in a fresh forked session without reloading omktr.
// Adopt current intermediate consumers on the first Ninja invocation.
// Share one invocation-owned jobserver across direct recursive builds.
// Avoid constructing the symbol table for unchanged regeneration requests.
// Spawn supervised build stages in their own process groups without an
// intermediate fork when they inherit the working directory.
// Reuse command-line names, avoid unused invocation encodings and borrow
// restart arguments. Share launch arguments, recipe dispatch and build
// descriptor ownership. Finalize evaluation once after include remakes and
// reuse assignment storage. Resolve command-line precedence once and retain
// ordered export names. Share worker reconciliation fences and control reply
// framing. Register include directory dependencies through the common file
// cache. Share capsule test barriers and scope private channels to worker
// requests. Index unconditional double-colon outputs once per include remake
// pass. Route generation-bound contexts to runtime recipe evaluation. Preserve
// verified conversion completion when its child exits unsuccessfully. Retain
// bounded VPATH edge graphs only after ordinary worker admission. Use the
// self-contained generation graph for alternate Ninja directories and tools
// that may export commands for standalone execution. Hold the retained-refusal
// selection through implicit reconciliation. Fence a useful publication when a
// legacy worker refuses a scoped update. Limit the opt-in fact census to a
// converter's fixed workspace. Bind diagnostic conversion receipts to the
// actual worker request. Retain a shared capacity owner across each sealed
// Ninja launch. Report opt-in resident controller phases independently of
// execution. Permit an explicit ordinary-only worker when retained seed
// acquisition refuses. Exercise receipt reconciliation after a worker child has
// published. Keep checked generated shard bytes owned throughout Ninja loading.
// Refuse unpinned sharded recipe authority.
// Carry pinned recipe descriptor authority to Ninja recipe helpers.
// Reject corrupt leased Ninja generations before launcher dispatch.
// Report the number of changed pages in a typed worker adoption.
// Adopt typed resident publications under the shared writer fence.
// Stage optional resident deltas on a private close-on-exec worker channel.
// Restore and release the request-owned alternate signal stack.
// Carry tagged retained roots through Ninja generation.
// Acquire refreshed advice in a checked fork of the leased resident seed.
// Add a framed opt-in quiescent pure-capsule fork worker.
// Add checked terminal graph capsules and direct Ninja consumer reuse.
// Remove the nonpublishing cost-floor worker and proof bypasses.
// Permit effect-observed speculative evaluation of dynamic imported graphs.
// Keep exported-variable effects at actual recipe and import boundaries.
// Dispatch build-only recipe guards from immutable sealed launch snapshots.
// Keep held recipe admission out of independently launched child Ninja graphs.
// Provide the same per-launch recursion lock to safe deferred recipes.
// Read packed and standalone prerequisite manifests for Ninja freshness checks.
// Honor low-resolution outputs in native freshness and automatic-input helpers.
// Capture caller environments and preflight effects before speculative imports.
// Reject nonregular graph artifacts before reading their bounded header.
// Retain logical prerequisite metadata in deferred newer-input probes.
// Share generation pinning and collection-race recovery across launchers.
// Read optional double-colon metadata through the shared dependency view.
// Launch checked generation plans without repeated shell/helper startup.
// Own generated launcher FIFOs and leases in the native supervisor.
// Own invocation state and publish coherent generations with typed freshness.
// Report supervisor phases and exclude diagnostic paths from graph identity.
// Suppress no-op announcements for internal included-makefile updates.
// Prepare immutable runtime contexts once per known Ninja invocation.
// Prune missing intermediates only for current consumers and known Ninja goals.
// Normalize MFLAGS definitions across generated-include restarts.
// Publish observed recipe inputs only after successful supervised execution.
// Scope dependency graphs and load checked large recipe scripts natively.
// Dispatch private runtime evaluation of serialized Ninja recipes.
// Compare generated freshness guards with native nanosecond timestamps.
// Let managed Ninja builds inherit a valid FIFO unless -j was explicit.
// Add configurable Ninja graph optimizations and content-preserving output
// generation. Forward load limits to Ninja and normalize recursive Make load
// options. Keep private graph controls out of Make variables and recipe
// exports. Supervise per-launcher load state and normalize options before
// Ninja's --. Add a locked, regenerating single-command Ninja build supervisor.
// Expose native output stamps for generated recipes' interruption cleanup.
// Pass Ninja output cleanup to the existing native recipe supervisor.
// Add workspace profile enumeration for the Portage manager.
// Dispatch optional persistent-workspace management to the Python frontend.
// Let changed workspace recipes bypass initial-file timestamp guards.
// Changed by the Openmktr fork, maintained by Rihards Paps and
// Haralds Paps.
// Changed build execution, evaluation, or portability for this fork.
// Validate recursive reuse, regeneration inputs, and shared recipe budgets.
// Explain graph inputs and scheduler decisions without running recipes.
// Added an internal timestamp query used by generated Ninja recipes.
// Upstream material retains its Apache-2.0 terms. Fork modifications are
// covered by Mozilla Public License 2.0; see docs/LICENSING.md and NOTICE
// at the repository root. Original notices below remain applicable.

// Copyright 2015 Google Inc. All rights reserved
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

// +build ignore

#include <sys/resource.h>
#ifdef __linux__
#include <dirent.h>
#include <sys/prctl.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <new>
#include <optional>
#include <set>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include "alternate_signal_stack.h"
#include "capsule_admission.h"
#include "capsule_worker_delta.h"
#include "command.h"
#include "graph_capsule.h"
#include "vpath_graph.h"

#include "eval.h"
#include "exec.h"
#include "file.h"
#include "file_cache.h"
#include "fileutil.h"
#include "find.h"
#include "flags.h"
#include "freshness.h"
#include "func.h"
#include "generation.h"
#include "graph_import.h"
#include "graph_optimization.h"
#include "import_observer.h"
#include "inspection.h"
#include "jobserver.h"
#include "log.h"
#include "monitor.h"
#include "native_observation.h"
#include "ninja.h"
#include "ninja_launcher.h"
#include "parser.h"
#include "process.h"
#include "recipe_state.h"
#include "recursive_cache.h"
#include "regen.h"
#include "regen_dump.h"
#include "rule.h"
#include "scoped_fd.h"
#include "session.h"
#include "stats.h"
#include "stmt.h"
#include "stringprintf.h"
#include "strutil.h"
#include "symtab.h"
#include "timeline.h"
#include "timeutil.h"
#include "var.h"

static volatile sig_atomic_t build_child = 0;
static volatile sig_atomic_t build_signal = 0;

static void ForwardBuildSignal(int sig) {
  build_signal = sig;
  if (build_child > 0)
    kill(-build_child, sig);
}

static void InstallBuildSignals(const char* role) {
  struct sigaction action = {};
  action.sa_handler = ForwardBuildSignal;
  sigemptyset(&action.sa_mask);
  for (int sig : {SIGHUP, SIGINT, SIGTERM})
    if (sigaction(sig, &action, nullptr) && role)
      PERROR("install %s signal handler", role);
}

static int RunMain(int argc, char** argv, const ConverterRouteStats& route);

struct BuildGeneration {
  int argc;
  int lock_fd;
  const char* directory;
};

static pid_t StartBuildChild(char** args,
                             const BuildGeneration* generation,
                             const sigset_t& signals,
                             const sigset_t& previous) {
  // The supervisor keeps signals blocked until it can forward them. The
  // child restores the original mask after establishing its own group.
  posix_spawnattr_t attr;
  if (!generation && posix_spawnattr_init(&attr) == 0) {
    pid_t child;
    const bool started =
        posix_spawnattr_setpgroup(&attr, 0) == 0 &&
        posix_spawnattr_setsigdefault(&attr, &signals) == 0 &&
        posix_spawnattr_setsigmask(&attr, &previous) == 0 &&
        posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETPGROUP |
                                            POSIX_SPAWN_SETSIGDEF |
                                            POSIX_SPAWN_SETSIGMASK) == 0 &&
        posix_spawnp(&child, args[0], nullptr, &attr, args, environ) == 0;
    posix_spawnattr_destroy(&attr);
    if (started)
      return child;
  }

  // Generation starts while the supervisor is still single-threaded. Keep
  // its separate process group, but avoid loading this executable twice.
  if (generation)
    fflush(nullptr);
  pid_t child = fork();
  if (child < 0)
    PERROR("fork build");
  if (child == 0) {
    if (setpgid(0, 0) != 0)
      PERROR("create build process group");
    for (int sig : {SIGHUP, SIGINT, SIGTERM})
      signal(sig, SIG_DFL);
    sigprocmask(SIG_SETMASK, &previous, nullptr);
    if (generation) {
      close(generation->lock_fd);
      // RunMain will apply -C once, relative to the original directory.
      if (generation->directory && chdir(generation->directory) != 0)
        PERROR("chdir build subprocess");
      int status;
      {
        BuildSession session;
        status = RunMain(generation->argc, args, {});
      }
      fflush(nullptr);
      _exit(status);
    }
    execvp(args[0], args);
    PERROR(
        "cannot run Ninja executable '%s'. Check ninja --version "
        "(1.13.2+) or use omktr TARGET for Direct mode",
        args[0]);
  }
  // The child may reach exec before the parent; either side can establish the
  // same group. Signals target the whole build, including parse-time shells.
  if (setpgid(child, child) != 0 && errno != EACCES && errno != ESRCH)
    PERROR("set build process group");
  return child;
}

// Keep the lock in the supervisor until the child (including Ninja's launcher)
// has finished. Neither recipes nor restarted generation processes inherit it.
static int BuildSubprocess(char** args, const BuildGeneration* generation) {
  if (build_signal)
    return 128 + build_signal;
  sigset_t signals, previous;
  sigemptyset(&signals);
  for (int sig : {SIGHUP, SIGINT, SIGTERM})
    sigaddset(&signals, sig);
  if (sigprocmask(SIG_BLOCK, &signals, &previous) != 0)
    PERROR("block build signals");
  const pid_t child = StartBuildChild(args, generation, signals, previous);
  build_child = child;
  sigprocmask(SIG_SETMASK, &previous, nullptr);
  int status;
  if (HANDLE_EINTR(waitpid(child, &status, 0)) < 0)
    PERROR("wait for build subprocess");
  build_child = 0;
  if (build_signal)
    return 128 + build_signal;
  return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

static int RunGeneratedNinja(GenerationReader& generation,
                             const std::string& launcher,
                             int argc,
                             char** argv);

static void FindFirstMakefile();

static void AppendInvocationArgument(std::string_view arg, std::string* args) {
  // Preserve boundaries: ["A=x y", "B=z"] and ["A=x", "y B=z"] differ.
  if (!args->empty())
    *args += ' ';
  *args += std::to_string(arg.size());
  *args += ':';
  *args += arg;
}

static bool ReuseBuildGraph(const std::vector<char*>& generation,
                            std::unique_ptr<GenerationReader>* reader) {
  if (g_flags.import_root || g_flags.enable_stat_logs || g_flags.stats_json ||
      g_flags.print_database || g_flags.regen_debug ||
      g_flags.diagnostic_arg_indices.size() != g_flags.timeline_args.size() ||
      g_flags.GraphOptimizationEnabled("graph_capsules") ||
      (g_flags.GraphOptimizationEnabled("monitor") && MonitorSocketPresent()) ||
      g_flags.no_cache)
    return false;
  // Bound duplicated work when the isolated generator is needed after all.
  struct stat stamp;
  if (stat(GetNinjaStampFilename().c_str(), &stamp) ||
      !S_ISREG(stamp.st_mode) || stamp.st_size > 64 * 1024)
    return false;
  FindFirstMakefile();
  if (g_flags.makefiles.empty() ||
      std::any_of(g_flags.makefiles.begin(), g_flags.makefiles.end(),
                  [](const char* name) { return !name || !strcmp(name, "-"); }))
    return false;
  std::string args;
  for (const char* argument : generation)
    AppendInvocationArgument(argument, &args);
  // Match the generator's job environment during validation only. The
  // launcher inherits the caller's settings even if regeneration is needed.
  const char* prior = getenv("KATI_JOBS");
  const bool had_jobs = prior != nullptr;
  const std::string saved = prior ? prior : "";
  if (setenv("KATI_JOBS", std::to_string(g_flags.num_jobs).c_str(), 1))
    return false;
  *reader = ReuseSimpleStamp(GetWallTime(), args);
  if (had_jobs ? setenv("KATI_JOBS", saved.c_str(), 1) : unsetenv("KATI_JOBS"))
    PERROR("restore KATI_JOBS");
  return *reader != nullptr;
}

static void PrintDirectory(const char* action) {
  if (g_flags.print_directory && !g_flags.no_print_directory) {
    char cwd[PATH_MAX];
    if (getcwd(cwd, sizeof(cwd))) {
      printf("omktr[%d]: %s directory '%s'\n", g_flags.make_level, action, cwd);
      fflush(stdout);
    }
  }
}

static int HandleBuild(int argc, char** argv) {
  g_flags.build_request = true;
  std::string executable = GetExecutablePath();
  std::vector<char*> generation(argv, argv + argc);
  generation.front() = executable.data();
  generation[g_flags.managed_arg] = const_cast<char*>("--internal-managed");
  // Only the supervisor publishes the timeline. Keep its path out of the
  // generator invocation, its stamp and any automatic regeneration commands.
  if (!g_flags.explain && !g_flags.list_targets) {
    for (auto it = g_flags.timeline_args.rbegin();
         it != g_flags.timeline_args.rend(); ++it)
      generation.erase(generation.begin() + *it);
  }
  if (!g_flags.ninja_dir) {
    g_flags.ninja_dir = ".openmktr/ninja";
    generation.insert(
        std::find_if(generation.begin(), generation.end(),
                     [](const char* arg) { return !strcmp(arg, "--"); }),
        const_cast<char*>("--output-dir=.openmktr/ninja"));
  }
  // Inspect the exact same generator invocation, without taking a build
  // lock, regenerating the graph, or executing build recipes.
  if (g_flags.explain || g_flags.list_targets) {
    generation.push_back(nullptr);
    execv(executable.c_str(), generation.data());
    PERROR("inspect build");
  }
  if (g_flags.is_question || g_flags.is_touch) {
    fprintf(
        stderr,
        "omktr --ninja does not support -q or -t. Use Direct mode with omktr "
        "-%c TARGET.\n",
        g_flags.is_question ? 'q' : 't');
    return 2;
  }
  if (g_flags.is_syntax_check_only || g_flags.generate_empty_ninja ||
      g_flags.dump_kati_stamp) {
    ERROR(
        "build does not support syntax-only, empty-graph, or stamp-dump modes");
  }
  char invocation_dir[PATH_MAX];
  if (g_flags.working_dir) {
    if (!getcwd(invocation_dir, sizeof(invocation_dir)))
      PERROR("getcwd build");
    g_flags.ChangeDirectories();
  }

  PrintDirectory("Entering");
  std::optional<BuildTimeline> timeline;
  if (g_flags.timeline_file)
    timeline.emplace(g_flags.timeline_file, "managed Ninja");
  std::optional<ScopedTimeReporter> total(std::in_place, "managed build total");
  // One lock per recipe working directory also serializes Ninja's log files
  // and builds with different suffixes or output directories. Never unlink it:
  // waiters must continue locking the same inode after a previous build exits.
  if (!EnsureStateDirectory())
    ERROR("cannot create a safe .openmktr directory");
  ScopedFd lock_fd(open(".openmktr/build.lock",
                        O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600));
  if (lock_fd.get() < 0)
    PERROR("open build lock");
  struct flock lock = {};
  lock.l_type = F_WRLCK;
  lock.l_whence = SEEK_SET;
  // An explicitly nested frontend may use -C to return to an ancestor
  // directory. Waiting for that build would deadlock the recipe.
  if (g_flags.make_level > 0) {
    struct flock held = lock;
    if (fcntl(lock_fd.get(), F_GETLK, &held) == 0 && held.l_type != F_UNLCK) {
      for (pid_t pid = getppid(); pid > 0;) {
        if (pid == held.l_pid)
          ERROR(
              "nested Ninja build in an active parent directory; use $(MAKE) "
              "-- TARGET");
        FILE* status = fopen(StringPrintf("/proc/%d/status", pid).c_str(), "r");
        if (!status)
          break;
        char line[256];
        pid_t parent = 0;
        while (fgets(line, sizeof(line), status))
          if (sscanf(line, "PPid: %d", &parent) == 1)
            break;
        fclose(status);
        if (parent == pid)
          break;
        pid = parent;
      }
    }
  }
  if (HANDLE_EINTR(fcntl(lock_fd.get(), F_SETLKW, &lock)) < 0)
    PERROR("lock build");

  bool existing = false;
  if (ScopedFd graph(
          open(GetNinjaFilename().c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
      graph.get() >= 0) {
    struct stat metadata;
    if (fstat(graph.get(), &metadata) < 0)
      PERROR("inspect existing build graph");
    if (!S_ISREG(metadata.st_mode))
      ERROR("refusing to overwrite nonregular graph: %s",
            GetNinjaFilename().c_str());
    char header[64];
    const ssize_t length =
        HANDLE_EINTR(read(graph.get(), header, sizeof(header)));
    if (length < 0)
      PERROR("read existing build graph");
    if (!HasPrefix(std::string_view(header, length), "# Generated by kati "))
      ERROR("refusing to overwrite unrelated graph: %s",
            GetNinjaFilename().c_str());
    existing = true;
  } else if (errno != ENOENT) {
    PERROR("read existing build graph");
  }

  CheckManagedOutputs();
  InstallBuildSignals("build");

  std::unique_ptr<GenerationReader> reader;
  int status;
  {
    ScopedTimeReporter tr("graph validation and generation time");
    if (timeline)
      timeline->CheckGeneration(CurrentGenerationPointer());
    const BuildGeneration child{static_cast<int>(generation.size()),
                                lock_fd.get(),
                                g_flags.working_dir ? invocation_dir : nullptr};
    if (existing && ReuseBuildGraph(generation, &reader)) {
      fprintf(stderr, "No need to regenerate ninja file\n");
      status = build_signal ? 128 + build_signal : 0;
    } else {
      generation.push_back(nullptr);
      status = BuildSubprocess(generation.data(), &child);
    }
  }
  if (status == 0) {
    std::string jobs = "-j" + std::to_string(g_flags.num_jobs);
    struct stat jobserver;
    const bool inherit_fifo =
        !g_flags.num_jobs_specified && !g_flags.is_dry_run &&
        g_flags.remote_num_jobs <= 0 && !g_flags.ninja_jobserver_fifo.empty() &&
        stat(g_flags.ninja_jobserver_fifo.c_str(), &jobserver) == 0 &&
        S_ISFIFO(jobserver.st_mode);
    std::vector<char*> ninja;
    if (!inherit_fifo)
      ninja.push_back(jobs.data());
    std::string load_option = g_flags.LoadLimitOption();
    if (g_flags.load_limit >= 0)
      ninja.push_back(load_option.data());
    if (g_flags.trace_commands) {
      ninja.push_back(const_cast<char*>("-d"));
      ninja.push_back(const_cast<char*>("explain"));
    }
    if (g_flags.keep_going)
      ninja.push_back(const_cast<char*>("-k0"));
    ScopedTimeReporter tr("Ninja execution time");
    // A successful stamp check already pinned and validated the bundle.
    // Only resolve current again when the child published a generation.
    if (!reader)
      reader = std::make_unique<GenerationReader>(
          CurrentGenerationPointer(),
          GenerationReader::EmissionValidation::kOwnedLoader);
    if (!reader->valid())
      ERROR("invalid generation; regenerate the Ninja graph");
    if (timeline)
      timeline->StartNinja(GenerationPath(
          g_flags.ninja_dir ? g_flags.ninja_dir : ".", ".ninja_log"));
    status = RunGeneratedNinja(
        *reader, std::string(Basename(GetNinjaShellScriptFilename())),
        ninja.size(), ninja.data());
    if (timeline)
      timeline->EndNinja(reader->directory() + "/" +
                         std::string(Basename(GetNinjaFilename())));
    if (status && !build_signal) {
      fprintf(stderr, "omktr: Ninja failed with status %d\n", status);
      status = 2;
    }
    if (status == 0 && g_flags.AdaptiveRecursiveImport())
      RecordRecursiveBuild(Basename(reader->directory()));
    const std::string dirty_marker =
        GenerationPath(g_flags.ninja_dir ? g_flags.ninja_dir : ".",
                       ".kati_recursive_source_dirty");
    if (status == 0)
      unlink(dirty_marker.c_str());
  }
  PrintDirectory("Leaving");
  ReportAllStats();
  if (timeline) {
    total.reset();
    timeline->Save();
  }
  return status;
}

namespace {

// Pre-v8 saved graphs encoded prerequisite rounding in their helper arguments.
// Retain that wire contract until regeneration replaces the graph. New graphs
// always pass full precision inputs and encode resolution on the output only.
FileStamp LiveStamp(const char* path, bool truncate = false) {
  struct stat metadata;
  if (HANDLE_EINTR(stat(path, &metadata)) < 0)
    return FileStamp::Missing();
  if (truncate) {
#if defined(__APPLE__)
    metadata.st_mtimespec.tv_nsec = 0;
#else
    metadata.st_mtim.tv_nsec = 0;
#endif
  }
  return FileStamp::FromStat(metadata);
}

int HandleNewerInputs(int argc,
                      char** argv,
                      bool typed = false,
                      bool low_resolution_output = false) {
  if (argc < 3 || (typed && argc % 2 == 0))
    return 2;

  // Saved graphs still use the original filename/low-resolution-list format.
  // New graphs use kind pairs: f(ile), l(ogical), or p(hony), followed by 0,
  // then the filename. Preserve old prerequisite-resolution fields/lists only
  // for callers with a saved graph emitted before runtime recipe v8.
  if (typed) {
    for (int i = 3; i < argc; i += 2) {
      std::string_view flags(argv[i]);
      if (flags.size() != 2 ||
          (flags[0] != 'f' && flags[0] != 'l' && flags[0] != 'p' &&
           flags[0] != 'g') ||
          (flags[1] != '0' && flags[1] != '1'))
        return 2;
    }
  }
  FileStamp output = LiveStamp(argv[2]);
  int first_input = 3;
  while (typed && first_input < argc && argv[first_input][0] == 'g') {
    output = std::min(output, LiveStamp(argv[first_input + 1]));
    first_input += 2;
  }
  if (low_resolution_output)
    output = output.LowResolution();
  std::unordered_set<std::string_view> legacy_low_inputs;
  int separator = argc;
  for (int i = 3; !typed && i < argc; ++i) {
    if (strcmp(argv[i], "--") == 0) {
      separator = i;
      for (int j = i + 1; j < argc; ++j)
        legacy_low_inputs.insert(argv[j]);
      break;
    }
  }

  bool first = true;
  for (int i = first_input; i < separator; i += typed ? 2 : 1) {
    const char* name = argv[i + (typed ? 1 : 0)];
    FileStamp input = LiveStamp(
        name, typed ? argv[i][1] == '1' : legacy_low_inputs.count(name));
    if (typed && (argv[i][0] == 'p' ||
                  (argv[i][0] == 'l' && input == FileStamp::Missing())))
      input = FileStamp::Updated();
    if (!InputIsNewer(input, output))
      continue;
    if (!first && putchar(' ') == EOF)
      return 1;
    if (fputs(name, stdout) == EOF)
      return 1;
    first = false;
  }
  return fflush(stdout) == 0 ? 0 : 1;
}

int HandleLowResolutionUpToDate(int argc,
                                char** argv,
                                bool low_resolution_output = false) {
  if (argc < 5)
    return 1;

  char* end = nullptr;
  errno = 0;
  const unsigned long normal_count = strtoul(argv[3], &end, 10);
  if (errno != 0 || end == argv[3] || *end != '\0')
    return 1;
  errno = 0;
  const unsigned long low_resolution_count = strtoul(argv[4], &end, 10);
  if (errno != 0 || end == argv[4] || *end != '\0' ||
      normal_count > (unsigned long)(argc - 5) ||
      low_resolution_count != (unsigned long)(argc - 5) - normal_count)
    return 1;

  const int normal_end = 5 + (int)normal_count;
  std::unordered_set<std::string_view> legacy_low_inputs(argv + normal_end,
                                                         argv + argc);
  FileStamp output = LiveStamp(argv[2]);
  if (!output.exists())
    return 1;
  if (low_resolution_output)
    output = output.LowResolution();

  for (int i = 5; i < normal_end; ++i) {
    const FileStamp input =
        LiveStamp(argv[i], legacy_low_inputs.count(argv[i]));
    if (!input.exists() || InputIsNewer(input, output))
      return 1;
  }
  return 0;
}

int HandleLowResolutionManifestCurrent(int argc, char** argv) {
  if (argc != 5 || (strcmp(argv[3], "0") != 0 && strcmp(argv[3], "1") != 0))
    return 1;
  std::string manifest;
  if (!ReadNinjaInputs(argv[4], &manifest))
    return 1;
  std::string_view inputs(manifest);
  std::string_view field;
  if (!ConsumeGraphStringView(&inputs, &field) || field != "ninja-inputs-v1" ||
      !ConsumeGraphStringView(&inputs, &field) || field != argv[2])
    return 1;

  FileStamp output = LiveStamp(argv[2]);
  if (!output.exists())
    return 1;
  if (strcmp(argv[3], "1") == 0)
    output = output.LowResolution();
  while (!inputs.empty()) {
    if (!ConsumeGraphStringView(&inputs, &field))
      return 1;
    const FileStamp input = LiveStamp(std::string(field).c_str());
    if (!input.exists() || InputIsNewer(input, output))
      return 1;
  }
  return 0;
}

int HandleIntermediateCurrent(const char* output,
                              const char* path,
                              bool consumer = false) {
  const char* goal_environment = getenv("KATI_NINJA_GOALS");
  if (!goal_environment || LiveStamp(output).exists() != consumer)
    return 1;
  std::unordered_set<std::string> goals;
  std::string_view encoded(goal_environment);
  while (!encoded.empty()) {
    const size_t colon = encoded.find(':');
    if (colon == std::string_view::npos || colon == 0 || colon > 9)
      return 1;
    size_t length = 0;
    for (size_t i = 0; i < colon; ++i) {
      if (encoded[i] < '0' || encoded[i] > '9')
        return 1;
      length = length * 10 + encoded[i] - '0';
    }
    encoded.remove_prefix(colon + 1);
    if (length > encoded.size())
      return 1;
    std::string goal(encoded.substr(0, length));
    NormalizePath(&goal);
    goals.insert(goal);
    encoded.remove_prefix(length);
  }
  if (goals.empty())
    return 1;
  std::string payload, state_index;
  std::string_view version, roots, records;
  if (!ReadGraphCache(path, &payload))
    return 1;
  std::string_view data(payload);
  if (!ConsumeGraphStringView(&data, &version) ||
      version != "intermediate-proof-v2" ||
      !ConsumeGraphStringView(&data, &roots) ||
      !ConsumeGraphStringView(&data, &records) ||
      !ConsumeGraphString(&data, &state_index) || !data.empty())
    return 1;
  std::string state_records;
  if (!ReadGraphCache(state_index, &state_records))
    return 1;
  std::unordered_map<std::string_view, std::string> states;
  data = state_records;
  if (!ConsumeGraphStringView(&data, &version) ||
      version != "intermediate-states-v1")
    return 1;
  while (!data.empty()) {
    std::string_view name;
    std::string state;
    if (!ConsumeGraphStringView(&data, &name) ||
        !ConsumeGraphString(&data, &state) ||
        !states.emplace(name, std::move(state)).second)
      return 1;
  }
  struct Node {
    bool intermediate;
    bool always;
    std::string_view deps, order_only;
    bool visiting = false;
  };
  std::unordered_map<std::string_view, Node> nodes;
  while (!records.empty()) {
    std::string_view fields, name, flags, deps, order_only;
    if (!ConsumeGraphStringView(&records, &fields))
      return 1;
    if (!ConsumeGraphStringView(&fields, &name) ||
        !ConsumeGraphStringView(&fields, &flags) || flags.size() != 2 ||
        flags.find_first_not_of("01") != std::string::npos ||
        !ConsumeGraphStringView(&fields, &deps) ||
        !ConsumeGraphStringView(&fields, &order_only) || !fields.empty())
      return 1;
    Node node{flags[0] == '1', flags[1] == '1', deps, order_only};
    if (node.intermediate) {
      std::string normalized(name);
      NormalizePath(&normalized);
      if (goals.count(normalized))
        return 1;
    }
    // Reject malformed lists even for unreachable nodes. Keep the validated
    // slices in the payload instead of allocating two vectors per node.
    for (auto inputs : {deps, order_only}) {
      std::string_view input;
      while (!inputs.empty())
        if (!ConsumeGraphStringView(&inputs, &input))
          return 1;
    }
    if (!nodes.emplace(name, node).second)
      return 1;
  }
  auto current = [&](auto&& self, std::string_view name,
                     const FileStamp* parent) -> bool {
    auto found = nodes.find(name);
    if (found == nodes.end() || found->second.always || found->second.visiting)
      return false;
    Node& node = found->second;
    node.visiting = true;
    FileStamp timestamp = LiveStamp(std::string(name).c_str());
    if (!timestamp.exists()) {
      if (!parent || !node.intermediate ||
          (node.deps.empty() && !states.count(name)))
        return false;
      timestamp = *parent;
    } else if (parent && InputIsNewer(timestamp, *parent)) {
      return false;
    }
    auto state = states.find(name);
    if (state != states.end()) {
      std::string expected, successful;
      if (!ReadNinjaRecipeState(state->second, &expected))
        return false;
      // Intermediate proofs follow the same adoption policy as normal edges.
      const std::string receipt =
          NinjaRecipeStateOwner(state->second) + ".success";
      struct stat st;
      if (lstat(receipt.c_str(), &st) == 0) {
        if (!ReadNinjaRecipeState(receipt, &successful) ||
            expected != successful)
          return false;
      } else if (errno != ENOENT || !AdoptsCurrentOutput(expected)) {
        return false;
      }
    }
    for (const auto* list : {&node.deps, &node.order_only}) {
      std::string_view inputs = *list, input;
      while (!inputs.empty()) {
        if (!ConsumeGraphStringView(&inputs, &input) ||
            !self(self, input, list == &node.deps ? &timestamp : nullptr))
          return false;
      }
    }
    node.visiting = false;
    return true;
  };
  if (roots.empty())
    return 1;
  while (!roots.empty()) {
    std::string_view root;
    if (!ConsumeGraphStringView(&roots, &root) ||
        !current(current, root, nullptr))
      return 1;
  }
  return 0;
}

}  // namespace

// We know that there are leaks in Kati. Turn off LeakSanitizer by default.
extern "C" const char* __asan_default_options() {
  return "detect_leaks=0:allow_user_segv_handler=1";
}

static void ReadBootstrapMakefile(std::vector<Stmt*>* stmts) {
  std::string bootstrap;
  if (!g_flags.no_builtin_variables)
    // Defaults are recursive so that later tool and flag assignments apply.
    // Environment variables, including explicitly empty ones, take precedence.
    bootstrap =
        (".LIBPATTERNS?=lib%.so lib%.a\n"
         "CC?=cc\n"
         "CXX?=c++\n"
         "OBJC?=cc\n"
         "AR?=ar\n"
         "ARFLAGS?=rv\n"
         "AS?=as\n"
         "LD?=ld\n"
         "CPP?=$(CC) -E\n"
         "FC?=f77\n"
         "F77?=$(FC)\n"
         "F77FLAGS?=$(FFLAGS)\n"
         "M2C?=m2c\n"
         "PC?=pc\n"
         "RANLIB?=ranlib\n"
         "RM?=rm -f\n"
         "LEX?=lex\n"
         "YACC?=yacc\n"
         "LINT?=lint\n"
         "MAKEINFO?=makeinfo\n"
         "TEX?=tex\n"
         "TEXI2DVI?=texi2dvi\n"
         "TANGLE?=tangle\n"
         "CTANGLE?=ctangle\n"
         "WEAVE?=weave\n"
         "CWEAVE?=cweave\n"
         "GET?=get\n"
         "CO?=co\n"
         "COFLAGS?=\n"
         "CHECKOUT,v?=+$(if $(wildcard $@),,$(CO) $(COFLAGS) $< $@)\n"
         ".LIBPATTERNS?=lib%.so lib%.a\n"
         // Explicit rules also use these commands with their own prerequisites.
         "OUTPUT_OPTION?=-o $@\n"
         "LINK.o?=$(CC) $(LDFLAGS) $(TARGET_ARCH)\n"
         "COMPILE.c?=$(CC) $(CFLAGS) $(CPPFLAGS) $(TARGET_ARCH) -c\n"
         "LINK.c?=$(CC) $(CFLAGS) $(CPPFLAGS) $(LDFLAGS) $(TARGET_ARCH)\n"
         "COMPILE.cc?=$(CXX) $(CXXFLAGS) $(CPPFLAGS) $(TARGET_ARCH) -c\n"
         "LINK.cc?=$(CXX) $(CXXFLAGS) $(CPPFLAGS) $(LDFLAGS) $(TARGET_ARCH)\n"
         "COMPILE.C?=$(COMPILE.cc)\n"
         "COMPILE.cpp?=$(COMPILE.cc)\n"
         "LINK.C?=$(LINK.cc)\n"
         "LINK.cpp?=$(LINK.cc)\n"
         "COMPILE.m?=$(OBJC) $(OBJCFLAGS) $(CPPFLAGS) $(TARGET_ARCH) -c\n"
         "LINK.m?=$(OBJC) $(OBJCFLAGS) $(CPPFLAGS) $(LDFLAGS) $(TARGET_ARCH)\n"
         "COMPILE.s?=$(AS) $(ASFLAGS) $(TARGET_MACH)\n"
         "LINK.s?=$(CC) $(ASFLAGS) $(LDFLAGS) $(TARGET_MACH)\n"
         "COMPILE.S?=$(CC) $(ASFLAGS) $(CPPFLAGS) $(TARGET_MACH) -c\n"
         "LINK.S?=$(CC) $(ASFLAGS) $(CPPFLAGS) $(LDFLAGS) $(TARGET_MACH)\n"
         "PREPROCESS.S?=$(CPP) $(CPPFLAGS)\n"
         "COMPILE.f?=$(FC) $(FFLAGS) $(TARGET_ARCH) -c\n"
         "LINK.f?=$(FC) $(FFLAGS) $(LDFLAGS) $(TARGET_ARCH)\n"
         "COMPILE.F?=$(FC) $(FFLAGS) $(CPPFLAGS) $(TARGET_ARCH) -c\n"
         "LINK.F?=$(FC) $(FFLAGS) $(CPPFLAGS) $(LDFLAGS) $(TARGET_ARCH)\n"
         "PREPROCESS.F?=$(FC) $(FFLAGS) $(CPPFLAGS) $(TARGET_ARCH) -F\n"
         "COMPILE.r?=$(FC) $(FFLAGS) $(RFLAGS) $(TARGET_ARCH) -c\n"
         "LINK.r?=$(FC) $(FFLAGS) $(RFLAGS) $(LDFLAGS) $(TARGET_ARCH)\n"
         "PREPROCESS.r?=$(FC) $(FFLAGS) $(RFLAGS) $(TARGET_ARCH) -F\n"
         "COMPILE.p?=$(PC) $(PFLAGS) $(CPPFLAGS) $(TARGET_ARCH) -c\n"
         "LINK.p?=$(PC) $(PFLAGS) $(CPPFLAGS) $(LDFLAGS) $(TARGET_ARCH)\n"
         "COMPILE.def?=$(M2C) $(M2FLAGS) $(DEFFLAGS) $(TARGET_ARCH)\n"
         "COMPILE.mod?=$(M2C) $(M2FLAGS) $(MODFLAGS) $(TARGET_ARCH)\n"
         "LEX.l?=$(LEX) $(LFLAGS) -t\n"
         "LEX.m?=$(LEX) $(LFLAGS) -t\n"
         "YACC.y?=$(YACC) $(YFLAGS)\n"
         "YACC.m?=$(YACC) $(YFLAGS)\n"
         "LINT.c?=$(LINT) $(LINTFLAGS) $(CPPFLAGS) $(TARGET_ARCH)\n");
  bootstrap += (
      // Pretend to be GNU make 4.2.1, for compatibility.
      "MAKE_VERSION?=4.2.1\n"
      ".FEATURES?=" +
      MakeFeatures(g_flags.generate_ninja) +
      "\n"
      "KATI?=omktr\n"
      // Overwrite $SHELL environment variable.
      "SHELL=/bin/sh\n"
      // TODO: Add more builtin vars.
  );

  if (!g_flags.no_builtin_rules) {
    bootstrap += (
        // http://www.gnu.org/software/make/manual/make.html#Catalogue-of-Rules
        // The document above is actually not correct. See default.c:
        // http://git.savannah.gnu.org/cgit/make.git/tree/default.c?id=4.1
        ".c.o:\n"
        "\t$(COMPILE.c) $(OUTPUT_OPTION) $<\n"
        ".cc.o:\n"
        "\t$(COMPILE.cc) $(OUTPUT_OPTION) $<\n"
        ".cpp.o:\n"
        "\t$(COMPILE.cpp) $(OUTPUT_OPTION) $<\n"
        ".C.o:\n"
        "\t$(COMPILE.C) $(OUTPUT_OPTION) $<\n"
        ".S.o:\n"
        "\t$(COMPILE.S) $(OUTPUT_OPTION) $<\n"
        ".f.o:\n"
        "\t$(COMPILE.f) $(OUTPUT_OPTION) $<\n"
        // TODO: Add more builtin rules.
    );
  }
  bootstrap += StringPrintf("MAKELEVEL:=%d\n", g_flags.make_level);
  Parse(Intern(bootstrap).str(), Loc("*bootstrap*", 0), stmts);
}

static void SetVar(std::string_view name,
                   std::string_view value,
                   VarOrigin origin,
                   Loc loc) {
  Symbol lhs = Intern(name);
  std::string_view rhs = Intern(value).str();
  lhs.SetGlobalVar(
      new RecursiveVar(Value::NewLiteral(rhs), origin, nullptr, loc, rhs));
}

static void AppendMakeOverrideValue(std::string_view value,
                                    bool simple,
                                    std::string* result) {
  for (char c : value) {
    if (c == '\\' || isspace(static_cast<unsigned char>(c)))
      *result += '\\';
    // Preserve literal dollars when a child parses a simple assignment.
    if (simple && c == '$')
      *result += '$';
    *result += c;
  }
}

static std::string BuildMakeOverrides(Evaluator* ev,
                                      const std::vector<Symbol>& names) {
  std::string result;
  for (Symbol name : names) {
    Var* var = ev->LookupVar(name);
    if (!var->IsDefined() || var->Origin() != VarOrigin::COMMAND_LINE)
      continue;

    // Transport the resulting unevaluated value once. Replaying += in a
    // child would append to the already exported environment value.
    if (!result.empty())
      result += ' ';
    const bool simple = std::string_view(var->Flavor()) == "simple";
    result += name.str();
    result += simple ? ":=" : "=";
    AppendMakeOverrideValue(var->String(), simple, &result);
  }
  return result;
}

static void UpdateMakeFlags(Evaluator* ev,
                            const std::string& command_line_overrides) {
  // MAKEOVERRIDES is special in GNU make: a makefile may clear it to stop
  // command-line assignments from propagating to recursive makes.  The
  // automatically generated value must therefore have default origin, so a
  // later makefile assignment can replace it.
  Var* existing_overrides = ev->LookupVar(Intern("MAKEOVERRIDES"));
  const bool explicit_overrides =
      existing_overrides->IsDefined() &&
      (existing_overrides->Origin() == VarOrigin::FILE ||
       existing_overrides->Origin() == VarOrigin::OVERRIDE ||
       existing_overrides->Origin() == VarOrigin::COMMAND_LINE);
  const std::string overrides = explicit_overrides
                                    ? existing_overrides->Eval(ev)
                                    : command_line_overrides;

  SetVar("MAKEOVERRIDES", overrides, VarOrigin::DEFAULT, Loc("*bootstrap*", 0));
  setenv("MAKEOVERRIDES", overrides.c_str(), 1);

  Var* makeflags = ev->LookupVar(Intern("MAKEFLAGS"));
  std::string makeflags_value;
  if (makeflags->IsDefined())
    makeflags_value = makeflags->Eval(ev);

  // Parse the escaping in --eval before splitting ordinary options. Rebuild
  // these options from the ordered invocation list below, once per child.
  if (!g_flags.eval_options.empty()) {
    std::string filtered;
    for (const auto& token : SplitMakeFlags(makeflags_value)) {
      if (HasPrefix(token, "--eval="))
        continue;
      if (!filtered.empty())
        filtered += ' ';
      AppendMakeOverrideValue(token, false, &filtered);
    }
    makeflags_value = std::move(filtered);
  }

  // GNU make uses "--" as the separator between options and command-line
  // variable overrides.  A makefile may append options after an inherited
  // separator (Kbuild appends -rR this way), but recursive invocations must
  // see those options before the separator.
  for (std::string_view word : WordScanner(makeflags_value)) {
    if (word != "--")
      continue;
    const size_t separator = word.data() - makeflags_value.data();
    // Usually the tail contains only assignments. Do not reconstruct an
    // argv vector unless there might be options after the separator.
    if (makeflags_value.find('-', separator + 2) == std::string::npos) {
      makeflags_value.erase(separator);
    } else {
      auto tail = SplitMakeFlags(
          std::string_view(makeflags_value).substr(separator + 2));
      makeflags_value.erase(separator);
      for (const auto& token : tail)
        if (token.front() == '-')
          makeflags_value += " " + token;
    }
    break;
  }

  for (auto option : WordScanner(makeflags_value)) {
    if (option == "--no-builtin-rules" || option == "--no-builtin-variables" ||
        (HasPrefix(option, "-") && !HasPrefix(option, "--") &&
         option.find_first_not_of("-bBdeiknprRsStw") == option.npos &&
         option.find_first_of("rR") != option.npos))
      g_flags.no_builtin_rules = true;
  }

  // Normalize the inherited modes once, preserving the order of any
  // switches already present. Append only modes the child still needs.
  struct Mode {
    const char* option;
    bool append;
  } modes[] = {{"-n", g_flags.is_dry_run},
               {"-i", g_flags.ignore_errors},
               {"-B", g_flags.always_make},
               {"-R", g_flags.no_builtin_variables},
               {"-w", g_flags.print_directory},
               {"-q", g_flags.is_question && !g_flags.explain},
               {"-k", g_flags.keep_going},
               {"-t", g_flags.is_touch},
               {"-s", g_flags.is_silent_mode},
               {"-r", g_flags.no_builtin_rules},
               {"-e", g_flags.environment_overrides},
               {"--strict-compat", g_flags.strict_compat}};

  // Wrappers such as QEMU's Makefile forward this option to Ninja. Replace
  // inherited job limits with the effective limit selected for this process.
  std::string normalized;
  WordWriter options(&normalized);
  bool skip_job_count = false;
  bool skip_load_count = false;
  for (std::string_view token : WordScanner(makeflags_value)) {
    if (skip_load_count) {
      skip_load_count = false;
      if (!token.empty() &&
          (isdigit(static_cast<unsigned char>(token[0])) || token[0] == '.'))
        continue;
    }
    if (token == "-l") {
      skip_load_count = true;
      continue;
    }
    if (HasPrefix(token, "-l") || token == "--load-average" ||
        token == "--max-load" || HasPrefix(token, "--load-average=") ||
        HasPrefix(token, "--max-load="))
      continue;
    if (skip_job_count) {
      skip_job_count = false;
      if (!token.empty() && isdigit(static_cast<unsigned char>(token[0])))
        continue;
    }
    if (token == "-j" || token == "--jobs") {
      skip_job_count = true;
      continue;
    }
    if (!g_flags.generate_ninja && HasPrefix(token, "--jobserver-auth="))
      continue;
    if (HasPrefix(token, "--shuffle=") || token == "--shuffle")
      continue;
    if (HasPrefix(token, "-j") || HasPrefix(token, "--jobs=") ||
        HasPrefix(token, "-O") || token == "--output-sync" ||
        HasPrefix(token, "--output-sync="))
      continue;
    // Explicit -S and --no-silent also cancel combined flags from a
    // parent (GNU Make may omit the leading dash on the first word).
    if (token == "--stop" || token == "--no-keep-going" ||
        token == "--no-silent" ||
        (!g_flags.keep_going && token == "--keep-going") ||
        (!g_flags.is_silent_mode &&
         (token == "--silent" || token == "--quiet")))
      continue;
    std::string filtered;
    const auto operand = token.find_first_of("jlOI");
    const auto switches = token.substr(0, operand);
    if (!HasPrefix(token, "--") &&
        (token.front() == '-' || token.data() == makeflags_value.data()) &&
        switches.find_first_not_of("-BdeiknpqrRsStw") ==
            std::string_view::npos &&
        switches.find_first_of("ksS") != std::string_view::npos) {
      for (char c : switches)
        if (c != 'S' && (c != 'k' || g_flags.keep_going) &&
            (c != 's' || g_flags.is_silent_mode))
          filtered += c;
      // -j, -l and -O are regenerated below from the effective settings.
      if (operand != token.npos) {
        if (token[operand] == 'I')
          filtered += token.substr(operand);
        else if (operand + 1 == token.size()) {
          skip_job_count = token[operand] == 'j';
          skip_load_count = token[operand] == 'l';
        }
      }
      if (filtered.empty() || filtered == "-")
        continue;
      token = filtered;
    }
    options.Write(token);
    if (token.front() == '-')
      for (Mode& mode : modes)
        if (mode.append && token == mode.option)
          mode.append = false;
  }
  for (const Mode& mode : modes)
    if (mode.append)
      options.Write(mode.option);
  if (!g_flags.generate_ninja && !g_flags.jobserver_auth.empty())
    options.Write("--jobserver-auth=" + g_flags.jobserver_auth);
  if (!g_flags.shuffle.empty())
    options.Write("--shuffle=" + g_flags.shuffle);
  options.Write("-j" + std::to_string(g_flags.num_jobs));
  switch (g_flags.output_sync) {
    case Flags::OutputSync::kTarget:
      options.Write("-Otarget");
      break;
    case Flags::OutputSync::kLine:
      options.Write("-Oline");
      break;
    case Flags::OutputSync::kRecurse:
      options.Write("-Orecurse");
      break;
    case Flags::OutputSync::kNone:
      if (g_flags.explicit_output_sync)
        options.Write("-Onone");
      break;
  }
  makeflags_value = std::move(normalized);
  if (g_flags.load_limit_set) {
    // Append even if an older clustered option contains the same limit:
    // the effective setting, including a bare -l reset, must come last.
    makeflags_value += " " + g_flags.LoadLimitOption();
  }
  if (getenv("KATI_NINJA_LOAD_LIMIT")) {
    // Preserve a child's explicit override or reset for grandchildren.
    if (g_flags.load_limit < 0)
      unsetenv("KATI_NINJA_LOAD_LIMIT");
    else
      setenv("KATI_NINJA_LOAD_LIMIT",
             g_flags.LoadLimitOption().substr(2).c_str(), 1);
  }

  // Options inherited from MAKEFLAGS are already present in makeflags_value.
  // Add only directories supplied on this command line, preserving their
  // order and escaping whitespace for the next invocation's option parser.
  for (const std::string& dir : g_flags.command_line_include_dirs) {
    makeflags_value += " -I";
    AppendMakeOverrideValue(dir, false, &makeflags_value);
  }

  if (g_flags.no_print_directory &&
      makeflags_value.find("--no-print-directory") == std::string::npos) {
    makeflags_value += " --no-print-directory";
  }

  for (const auto& text : g_flags.eval_options) {
    makeflags_value += " --eval=";
    for (unsigned char c : text) {
      if (c == '\\' || isspace(c))
        makeflags_value += '\\';
      makeflags_value += c;
    }
  }
  if (!overrides.empty()) {
    makeflags_value += " -- ";
    makeflags_value += overrides;
  }

  // Older Automake recipes inspect MFLAGS when MAKE_VERSION is defined.
  // GNU make exports the options there, without command-line assignments.
  const size_t overrides_separator = makeflags_value.find(" -- ");
  const std::string mflags_value =
      overrides_separator == std::string::npos
          ? makeflags_value
          : makeflags_value.substr(0, overrides_separator);
  setenv("MFLAGS", mflags_value.c_str(), 1);
  Var* mflags = Intern("MFLAGS").PeekGlobalVar();
  if (!mflags->IsDefined() || mflags->Origin() == VarOrigin::DEFAULT ||
      mflags->Origin() == VarOrigin::ENVIRONMENT) {
    SetVar("MFLAGS", mflags_value, VarOrigin::ENVIRONMENT,
           Loc("*bootstrap*", 0));
  }
  SetVar("MAKEFLAGS", makeflags_value, VarOrigin::COMMAND_LINE,
         Loc("*bootstrap*", 0));
  setenv("MAKEFLAGS", makeflags_value.c_str(), 1);
}

extern "C" char** environ;

class SegfaultHandler {
 public:
  explicit SegfaultHandler(Evaluator* ev);
  ~SegfaultHandler();

  void handle(int, siginfo_t*, void*);

 private:
  static SegfaultHandler* global_handler;

  void dumpstr(const char* s) const {
    (void)write(STDERR_FILENO, s, strlen(s));
  }
  void dumpint(int i) const {
    char buf[11];
    char* ptr = buf + sizeof(buf) - 1;

    if (i < 0) {
      i = -i;
      dumpstr("-");
    } else if (i == 0) {
      dumpstr("0");
      return;
    }

    *ptr = '\0';
    while (ptr > buf && i > 0) {
      *--ptr = '0' + (i % 10);
      i = i / 10;
    }

    dumpstr(ptr);
  }

  Evaluator* ev_;

  AlternateSignalStack alternate_stack_;
  struct sigaction orig_action_;
  struct sigaction new_action_;
  bool action_installed_ = false;
};

SegfaultHandler* SegfaultHandler::global_handler = nullptr;

SegfaultHandler::SegfaultHandler(Evaluator* ev) : ev_(ev) {
  CHECK(global_handler == nullptr);

  // The owned stack preserves the previously installed stack, including one
  // supplied by a sanitizer, and restores it when this request ends.
  CHECK(alternate_stack_.allocated());
  if (!alternate_stack_.installed()) {
    PERROR("sigaltstack");
  }

  global_handler = this;
  // Register our segfault handler using the alternate stack, falling
  // back to the default handler.
  sigemptyset(&new_action_.sa_mask);
  new_action_.sa_flags = SA_ONSTACK | SA_SIGINFO | SA_RESETHAND;
  new_action_.sa_sigaction = [](int sig, siginfo_t* info, void* context) {
    if (global_handler != nullptr) {
      global_handler->handle(sig, info, context);
    }

    raise(SIGSEGV);
  };
  if (sigaction(SIGSEGV, &new_action_, &orig_action_) == 0)
    action_installed_ = true;
  else {
    global_handler = nullptr;
    PERROR("sigaction");
  }
}

void SegfaultHandler::handle(int sig, siginfo_t* info, void* context) {
  // Avoid fprintf in case it allocates or tries to do anything else that may
  // hang.
  dumpstr("*kati*: Segmentation fault, last evaluated line was ");
  dumpstr(ev_->loc().filename);
  dumpstr(":");
  dumpint(ev_->loc().lineno);
  dumpstr("\n");

  // Run the original handler, in case we've been preloaded with libSegFault
  // or similar.
  if (orig_action_.sa_sigaction != nullptr) {
    orig_action_.sa_sigaction(sig, info, context);
  }
}

SegfaultHandler::~SegfaultHandler() {
  if (action_installed_ && sigaction(SIGSEGV, &orig_action_, nullptr) != 0)
    perror("sigaction restore");
  global_handler = nullptr;
}

static int Run(char** argv,
               const std::string& orig_args,
               const char* invocation_dir,
               std::vector<std::string_view> goals) {
  // Only exec of this invocation carries the counter. Consume the marker
  // before importing the environment or spawning a recipe or submake.
  long restarts = 0;
  if (const char* marker = getenv("OMKTR_FORCE_RESTART")) {
    char* end = nullptr;
    restarts = strtol(marker, &end, 10);
    if (*end || restarts < 0 || restarts >= INT_MAX)
      ERROR("Invalid Makefile restart counter");
    unsetenv("OMKTR_FORCE_RESTART");
  }
  g_flags.restarted_after_remake = restarts != 0;
  const bool restarted = g_flags.always_make && restarts;
  if (g_flags.generate_ninja && !g_flags.pinned_recipe_dispatch &&
      !g_flags.explain &&
      (!g_flags.what_if_files.empty() || !g_flags.old_files.empty()))
    fprintf(stderr,
            "omktr: -W and -o apply to every run of this standalone graph. "
            "Regenerate without these options for the next normal build.\n");
  double start_time = GetWallTime();
  if (g_flags.import_root && getenv("KATI_IMPORT_VALIDATE_ONLY")) {
    if (!ImportObservationActive() || !g_flags.generate_ninja || !g_flags.regen)
      return 3;
    return NeedsRegen(start_time, orig_args) ? 4 : 0;
  }
  LOG_STAT("graph optimization settings: %s",
           g_flags.GraphOptimizationIdentity().c_str());
  if (g_flags.import_root) {
    std::vector<std::string> files;
    const bool static_import_sources =
        (ImportObservationActive() && !getenv("KATI_IMPORT_STATIC_ONLY")) ||
        StaticImportSources(&files);
    if (g_flags.is_dry_run || g_flags.is_touch || g_flags.is_question ||
        g_flags.keep_going || g_flags.load_limit_set || !static_import_sources)
      return 3;
  }
  RecursiveCache recursive_cache(orig_args);
  if (!g_flags.check_compat && !g_flags.explain && !g_flags.always_make &&
      !g_flags.print_database && !g_flags.list_targets && !restarts &&
      recursive_cache.Reuse())
    return 0;

  const bool has_stdin_makefile =
      std::any_of(g_flags.makefiles.begin(), g_flags.makefiles.end(),
                  [](const char* name) { return strcmp(name, "-") == 0; });
  // Stdin has no persistent timestamp. Even a real file named '-' cannot
  // establish that the stream supplied to this invocation is unchanged.
  if (!g_flags.list_targets && !has_stdin_makefile && g_flags.generate_ninja &&
      ((g_flags.regen && !g_flags.no_cache) || g_flags.dump_kati_stamp ||
       g_flags.explain)) {
    ScopedTimeReporter tr("regen check time");
    // A remake can leave identical bytes but change MAKE_RESTARTS or the
    // proof for an include. Always finish that evaluation before reuse.
    const bool needs_regen = restarts || NeedsRegen(start_time, orig_args);
    if (g_flags.explain) {
      SetRegeneration(needs_regen);
      if (!g_flags.json && !g_flags.check_deps && !g_flags.compdb)
        printf("Regeneration: %s\n", needs_regen ? "required (see diagnostics)"
                                                 : "recorded inputs unchanged");
    } else if (!needs_regen) {
      if (!g_flags.import_root)
        fprintf(stderr, "No need to regenerate ninja file\n");
      return 0;
    }
    if (g_flags.dump_kati_stamp) {
      printf("Need to regenerate ninja file\n");
      return 0;
    }
    ClearGlobCache();
  }
  if (g_flags.explain && !g_flags.json && !g_flags.compdb &&
      !g_flags.check_deps) {
    if (!g_flags.generate_ninja)
      printf("Regeneration: not applicable in direct mode\n");
    else if (has_stdin_makefile)
      printf("Regeneration: required because a Makefile is read from stdin\n");
    printf("Explanation uses Make freshness decisions; recipes are not run.\n");
  }

  // A stamp that depends on the full environment requests its identity
  // during validation. Otherwise defer sorting and copying it until we
  // know evaluation is needed, before bootstrap modifies any exports.
  std::optional<JobserverOwner> jobserver;
  if ((g_flags.jobserver_style_specified || g_flags.num_jobs_specified) &&
      !g_flags.generate_ninja && !g_flags.check_compat &&
      !g_flags.list_targets && !g_flags.explain && g_flags.num_jobs > 1 &&
      !getenv("KATI_JOBSERVER_FIFO")) {
    // GNU submakes read the shared endpoint from MAKEFLAGS during evaluation.
    if (setenv("KATI_JOBSERVER_RESERVED", "1", 1))
      PERROR("reserve jobserver slot");
    if (!jobserver.emplace().Start()) {
      jobserver.reset();
      unsetenv("KATI_JOBSERVER_RESERVED");
      g_flags.jobserver_auth.clear();
      g_flags.num_jobs = 1;
      if (setenv("KATI_JOBS", "1", 1))
        PERROR("set serial job limit");
      WARN("omktr: cannot start jobserver, using -j1");
    } else if (!g_flags.pipe_jobserver) {
      g_flags.jobserver_auth =
          std::string("fifo:") + getenv("KATI_JOBSERVER_FIFO");
    }
  }
  InvocationEnvironmentIdentity();

  // A clean stamp and the build supervisor need only the original argv.
  // Intern in argument order before the bootstrap creates any other symbols.
  auto& targets = g_flags.targets;
  targets.reserve(goals.size());
  for (auto goal : goals)
    targets.push_back(Intern(GoalPath(goal)));
  std::vector<std::string_view>().swap(goals);
  std::vector<Stmt*> bootstrap_asts;
  ReadBootstrapMakefile(&bootstrap_asts);
  if (Evaluator ev; ev.Start()) {
    for (const char* name : {"MAKEFILE_LIST", ".DEFAULT_GOAL"})
      Intern(name).SetGlobalVar(
          new SimpleVar(VarOrigin::FILE, ev.CurrentFrame(), ev.loc()));
    if (restarts) {
      ev.MarkRestart();
      Intern("MAKE_RESTARTS")
          .SetGlobalVar(new SimpleVar(std::to_string(restarts), VarOrigin::FILE,
                                      ev.CurrentFrame(), ev.loc()));
    }

    for (char** p = environ; *p; p++) {
      const std::string_view entry(*p);
      const size_t equal_pos = entry.find('=');
      const std::string_view name = entry.substr(0, equal_pos);
      if (name == "MAKE_RESTARTS" || name == "MAKEFILE_LIST" ||
          name == ".DEFAULT_GOAL" || name == "KATI_GRAPH_SETTINGS" ||
          name == "KATI_RUNTIME_CONTEXT_FD" || name == "KATI_NINJA_GOALS" ||
          name == "KATI_NINJA_DEFAULT_GOALS")
        continue;
      CHECK(equal_pos != std::string_view::npos);
      SetVar(name, entry.substr(equal_pos + 1), VarOrigin::ENVIRONMENT, Loc());
      if (name == "VPATH")
        ev.SetVpath("%", *p + equal_pos + 1);
    }

    SegfaultHandler segfault(&ev);

    {
      ScopedFrame frame(ev.Enter(FrameType::PHASE, "*bootstrap*", Loc()));
      ev.in_bootstrap();

      for (Stmt* stmt : bootstrap_asts)
        stmt->Eval(&ev);
      // Parsing process strings as Make syntax consumes '#' and '$'.
      const Loc loc("*bootstrap*", 0);
      SetVar("MAKE", g_flags.executable_path, VarOrigin::DEFAULT, loc);
      std::string goals;
      for (Symbol target : targets) {
        if (!goals.empty())
          goals += ' ';
        goals += target.str();
      }
      SetVar("MAKECMDGOALS", goals, VarOrigin::DEFAULT, loc);
      char cwd[PATH_MAX];
      if (!getcwd(cwd, sizeof(cwd)))
        PERROR("getcwd");
      Intern("CURDIR").SetGlobalVar(
          new SimpleVar(cwd, VarOrigin::DEFAULT, nullptr, loc));
    }

    std::string command_line_overrides;
    {
      ScopedFrame frame(ev.Enter(FrameType::PHASE, "*command line*", Loc()));
      ev.in_command_line();

      // Keep one entry for repeated appends, in command-line order.
      std::vector<Symbol> override_names;
      SymbolSet seen;
      for (std::string_view l : g_flags.cl_vars) {
        ParseArgvAssignment(l)->Eval(&ev);
        const auto lhs = CommandLineVariableName(l);
        if (!lhs.empty() && lhs != "MAKEFLAGS") {
          Symbol name = Intern(lhs);
          if (!seen.exists(name)) {
            seen.insert(name);
            override_names.push_back(name);
          }
        }
      }
      // A Makefile override can change both the value and its origin. Each
      // child must start with the original arguments and apply its own rules.
      command_line_overrides = BuildMakeOverrides(&ev, override_names);
    }

    // GNU make exposes command-line options such as --no-print-directory
    // through MAKEFLAGS, and command-line variable overrides after "--".
    // Keep the option section separate from the override section so recursive
    // invocations do not accumulate duplicate assignments.
    UpdateMakeFlags(&ev, command_line_overrides);

    ev.in_toplevel_makefile();
    std::vector<const char*> missing_makefiles;

    {
      ScopedFrame eval_frame(ev.Enter(FrameType::PHASE, "*parse*", Loc()));
      ScopedTimeReporter tr("eval time");

      for (const auto& text : g_flags.eval_options) {
        std::vector<Stmt*> statements;
        Parse(Intern(text).str(), Loc("*command line*", 1), &statements);
        for (Stmt* stmt : statements)
          stmt->Eval(&ev);
      }
      ev.EvalPreloads();
      for (const char* makefile : g_flags.makefiles) {
        Var* makefile_list = ev.LookupVar(Intern("MAKEFILE_LIST"));
        makefile_list->AppendVar(&ev, Value::NewLiteral(makefile));

        ScopedFrame file_frame(ev.Enter(FrameType::PARSE, makefile, Loc()));
        const Makefile& mk =
            strcmp(makefile, "-") == 0
                ? MakefileCacheManager::Get().ReadStdinMakefile()
                : MakefileCacheManager::Get().ReadMakefile(makefile);
        if (!mk.Exists())
          missing_makefiles.push_back(makefile);
        EvalMakefile(mk, &ev);
      }
    }

    // Makefiles may modify MAKEFLAGS while they are parsed. Rebuild the
    // recursive propagation value after parsing so deferred Ninja recipes and
    // normal Kati recipes receive the normalized final option/override split.
    UpdateMakeFlags(&ev, command_line_overrides);

    for (ParseErrorStmt* err : GetParseErrors()) {
      WARN_LOC(err->loc(), "warning for parse error in an unevaluated line: %s",
               err->msg.c_str());
    }

    // Track only missing required names. Compiler -MP depfiles can declare
    // thousands of empty header rules unrelated to Makefile remaking.
    std::unordered_set<std::string_view> unresolved;
    for (const char* path : missing_makefiles)
      unresolved.insert(TrimLeadingCurdir(path));
    for (const auto& include : ev.missing_includes()) {
      if (include.required)
        unresolved.insert(TrimLeadingCurdir(include.filename));
    }
    std::unordered_set<std::string_view> skipped_remakes;
    // Report in input order after any generators have had a chance to run.
    auto check_required_inputs = [&] {
      if (unresolved.empty())
        return;
      for (const char* path : missing_makefiles)
        if (unresolved.count(TrimLeadingCurdir(path)))
          ERROR("*** Cannot read required Makefile '%s'.", path);
      for (const auto& include : ev.missing_includes()) {
        if (include.required &&
            unresolved.count(TrimLeadingCurdir(include.filename))) {
          fprintf(stderr, "%s:%d: %s: %s\n", LOCF(include.loc),
                  include.filename.c_str(), strerror(include.error));
          if (skipped_remakes.count(TrimLeadingCurdir(include.filename)))
            throw BuildExit{g_flags.generate_ninja ? 1 : 2};
          ERROR("*** No rule to make target '%s'.", include.filename.c_str());
        }
      }
    };
    if (g_flags.list_targets) {
      // Target inventory does not run generators.
      if (!unresolved.empty()) {
        for (const Rule* rule : ev.rules()) {
          for (Symbol output : rule->outputs)
            unresolved.erase(TrimLeadingCurdir(output.str()));
          if (unresolved.empty())
            break;
        }
      }
      check_required_inputs();
      PrintTargets(&ev);
      ev.Finish();
      return 0;
    }

    // Provide one budget across include remakes and normal goals. Without
    // writable temporary storage, keep the serial recursive fallback.
    // Inspect only the Makefiles currently available. Do not run include
    // producers, even recursive commands or recipes prefixed by '+'.
    if (g_flags.check_compat)
      goto includes_done;
    if (!jobserver && !g_flags.generate_ninja && g_flags.num_jobs > 1 &&
        !g_flags.explain && !g_flags.is_syntax_check_only)
      jobserver.emplace().Defer();

    /*
     * GNU make compatibility:
     *
     * Makefiles named directly or reached by include are remade before
     * ordinary goals. If one changes, restart the entire evaluation.
     */
    {
      std::vector<Symbol> include_targets;
      std::unordered_set<Symbol> seen_includes;
      // Match the rule spelling before implicit search. Otherwise "./inc/a"
      // and "inc/b" get different stems in a multi-target pattern rule and
      // can run the same include generator twice in parallel.
      auto add_include = [&](std::string_view filename) {
        const Symbol target = Intern(TrimLeadingCurdir(filename));
        if (seen_includes.insert(target).second)
          include_targets.push_back(target);
      };

      // Most builds have no makefile to remake. Don't index every phony
      // target a second time just to discard the set on that path.
      std::optional<std::unordered_set<std::string_view>> phony_inputs;
      auto phony_makefile = [&](std::string_view name) {
        if (!phony_inputs) {
          phony_inputs.emplace();
          const Symbol phony = Intern(".PHONY");
          for (const Rule* rule : ev.rules()) {
            if (std::find(rule->outputs.begin(), rule->outputs.end(), phony) !=
                rule->outputs.end())
              for (Symbol input : rule->inputs)
                phony_inputs->insert(TrimLeadingCurdir(input.str()));
          }
        }
        return phony_inputs->count(TrimLeadingCurdir(name)) != 0;
      };
      // Only explicit rules can remake a named makefile. Never use .DEFAULT
      // or a catch-all pattern. Scan once even with multiple -f arguments.
      std::unordered_map<std::string_view, bool> named;
      for (const char* file : g_flags.makefiles)
        if (std::string_view(file) != "-")
          named.emplace(TrimLeadingCurdir(file), false);
      std::unordered_set<std::string_view> unconditional_outputs;
      for (const Rule* rule : ev.rules()) {
        const bool empty =
            rule->inputs.empty() && rule->order_only_inputs.empty();
        if (empty && rule->cmds.empty()) {
          if (!unresolved.empty()) {
            for (Symbol output : rule->outputs)
              if (!phony_makefile(output.str()))
                unresolved.erase(TrimLeadingCurdir(output.str()));
          }
          continue;
        }
        for (Symbol output : rule->outputs) {
          const auto name = TrimLeadingCurdir(output.str());
          if (empty && rule->is_double_colon) {
            skipped_remakes.insert(name);
            unconditional_outputs.insert(name);
          } else if (auto it = named.find(name); it != named.end()) {
            it->second = true;
          }
        }
      }
      auto has_unconditional_double_colon = [&](std::string_view filename) {
        return unconditional_outputs.count(TrimLeadingCurdir(filename)) != 0;
      };
      for (const char* file : g_flags.makefiles) {
        if (std::string_view(file) == "-")
          continue;
        const auto name = TrimLeadingCurdir(file);
        if (named.at(name) && !unconditional_outputs.count(name))
          add_include(file);
      }

      for (const auto& include : ev.missing_includes()) {
        if (phony_makefile(include.filename))
          skipped_remakes.insert(TrimLeadingCurdir(include.filename));
        if (has_unconditional_double_colon(include.filename))
          continue;
        add_include(include.filename);
      }
      for (const auto& include : ev.included_makefiles()) {
        if (has_unconditional_double_colon(include))
          continue;
        add_include(include);
      }

      if (g_flags.makefiles.empty() &&
          (!g_flags.eval_options.empty() || getenv("MAKEFILES"))) {
        for (const char* name : {"GNUmakefile", "makefile", "Makefile"})
          add_include(name);
      }
      if (include_targets.empty())
        goto includes_done;

      std::vector<std::unique_ptr<DepNode>> include_storage;
      std::vector<NamedDepNode> include_nodes;
      std::unordered_map<std::string, std::string> include_observations;
      bool include_observations_valid = false;

      {
        ScopedFrame frame(
            ev.Enter(FrameType::PHASE, "*remake included makefiles*", Loc()));

        ScopedTimeReporter tr("remake included makefiles time");

        // Included makefiles may create their own parent directories. Adding
        // synthetic directory edges here can introduce a cycle through a
        // project's prepare target before the include has been generated.
        ev.RefreshVpath();
        ScopedFileObservations observations(
            g_flags.GraphOptimizationEnabled("includes"));
        MakeDep(&ev, ev.rules(), ev.rule_vars(), include_targets,
                &include_nodes, &include_storage, false);
        recursive_cache.ObserveResolution(observations);
        if (g_flags.generate_ninja && !g_flags.explain &&
            observations.valid()) {
          include_observations_valid = true;
          include_observations = observations.Identities();
        }
      }

      // Optional includes without a producing rule are valid and must remain
      // silent. Do not use has_rule alone as proof that an include was
      // remade: a dependency cycle may leave a rule-backed target untouched.
      // Restarting in that case re-enters the same missing-include path
      // forever (U-Boot's generated config headers expose this readily).
      std::vector<NamedDepNode> include_remake_nodes;
      std::vector<NamedDepNode> deferred_include_nodes;
      for (const auto& include : include_nodes) {
        // A phony makefile cannot supply a restart. Leave a missing
        // required input unresolved, and skip optional ones entirely.
        if (!include.second->has_rule || phony_makefile(include.first.str()))
          continue;
        if (!unresolved.empty())
          unresolved.erase(TrimLeadingCurdir(include.first.str()));
        // The next invocation must remake includes before it can establish
        // graph validity, even if the include itself has not changed yet.
        MakefileCacheManager::Get().RequireIncludeEvaluation();
        const auto& groups = include.second->DoubleColon();
        const bool unconditional = std::any_of(
            groups.for_cmd.begin(), groups.for_cmd.end(), [&](size_t group) {
              return group < groups.has_prerequisites.size() &&
                     !groups.has_prerequisites[group];
            });
        // Secondary expansion can turn a syntactically nonempty list into
        // an unconditional double-colon recipe. Do not remake parser inputs
        // with such recipes, just as for a literal empty prerequisite list.
        if (unconditional) {
          continue;
        }
        // Deferral only helps when another include can make progress.
        // A lone root always goes to Exec, which checks its prerequisites
        // and diagnoses missing inputs itself.
        if (include_nodes.size() == 1) {
          include_remake_nodes.push_back(include);
          continue;
        }
        // A generated include can introduce rules needed to remake another
        // include. Build resolvable graphs first and restart before treating
        // those temporarily missing prerequisites as fatal (glibc does this
        // with soversions.mk and libc-modules.stmp).
        std::vector<const DepNode*> pending{include.second};
        std::unordered_set<const DepNode*> visited;
        bool ready = true;
        while (!pending.empty()) {
          const DepNode* node = pending.back();
          pending.pop_back();
          if (!visited.insert(node).second)
            continue;
          if (!node->has_rule && !node->is_phony &&
              !Exists(node->output.c_str())) {
            ready = false;
            break;
          }
          for (const auto* edges :
               {&node->deps, &node->order_onlys, &node->validations})
            for (const auto& edge : *edges)
              pending.push_back(edge.second);
        }
        (ready ? include_remake_nodes : deferred_include_nodes)
            .push_back(include);
      }

      // If no include can make progress, preserve the normal missing-rule
      // diagnosis instead of silently ignoring a broken remake recipe.
      if (include_remake_nodes.empty())
        include_remake_nodes.swap(deferred_include_nodes);

      auto required = [&](Symbol file) {
        auto name = TrimLeadingCurdir(file.str());
        Symbol target = Intern(name);
        return named.count(name) || ev.RequiredInclude(target) ||
               std::find(g_flags.targets.begin(), g_flags.targets.end(),
                         target) != g_flags.targets.end();
      };
      auto remake = [&](const std::vector<NamedDepNode>& batch,
                        bool bootstrap) {
        // An optional failure must not cancel independent required roots.
        const bool keep = g_flags.keep_going;
        if (std::any_of(batch.begin(), batch.end(), [&](const auto& root) {
              return !required(root.first);
            }))
          g_flags.keep_going = true;
        ExecResult result = Exec(batch, &ev, true, bootstrap, true);
        g_flags.keep_going = keep;
        if (result.failed && !GetBuildSignal() && !result.failed_roots.empty())
          result.failed = std::any_of(result.failed_roots.begin(),
                                      result.failed_roots.end(), required);
        for (const auto& root : batch) {
          auto target = root.first;
          if (std::find(result.failed_roots.begin(), result.failed_roots.end(),
                        target) == result.failed_roots.end()) {
            if (!g_flags.is_dry_run && !g_flags.is_question)
              ev.MarkRemade(target);
          } else if (required(target) &&
                     (keep || !(target == root.second->output))) {
            for (const auto& inc : ev.missing_includes())
              if (inc.required &&
                  target.str() == TrimLeadingCurdir(inc.filename))
                fprintf(stderr, "%s:%d: Failed to remake makefile '%s'.\n",
                        LOCF(inc.loc), inc.filename.c_str());
          }
        }
        if (!result.failed && (g_flags.explain || g_flags.is_dry_run)) {
          for (const auto& [pending, root] : result.pending_roots) {
            const auto& inputs = root->deps;
            const auto age = FileStamp::Read(pending.c_str());
            const char* operation = g_flags.compdb       ? "--compdb"
                                    : g_flags.check_deps ? "--check-deps"
                                    : g_flags.explain    ? "--why"
                                                         : "-n";
            // A FORCE-only check can run forever without changing the file.
            // Inspect its present contents, explicitly reporting uncertainty.
            const bool always_checked =
                age.exists() && !inputs.empty() &&
                std::all_of(inputs.begin(), inputs.end(), [](const auto& edge) {
                  const auto& dep = *edge.second;
                  return dep.is_phony ||
                         (dep.has_rule && dep.cmds.empty() &&
                          dep.deps.empty() && !Exists(dep.output.c_str()));
                });
            if (always_checked) {
              WARN(
                  "%s: using current '%s', its always-checked generator "
                  "was not run and may change the rules",
                  operation, pending.c_str());
              continue;
            }
            ERROR(
                "%s: generated Makefiles need rebuilding ('%s'). Run a "
                "normal build before inspecting the resulting rules",
                operation, pending.c_str());
          }
        }
        return result;
      };

      if (!include_remake_nodes.empty()) {
        std::vector<FileStamp> include_timestamps;
        for (const auto& include : include_remake_nodes)
          include_timestamps.push_back(FileStamp::Read(include.first.str()));
        ExecResult include_result{};
        {
          ScopedFrame frame(ev.Enter(FrameType::PHASE,
                                     "*execute included makefiles*", Loc()));

          ScopedTimeReporter tr("execute included makefiles time");

          // Remaking dependency includes can compile the entire project.
          // Use the same bounded scheduler as ordinary targets; evaluation
          // is serialized by the executor and graph edges enforce ordering.
          // GNU make runs included-makefile remaking normally under -t.
          // Touching Makefile itself on every evaluation would otherwise
          // restart this process forever, even when it is up to date.
          const bool touch_mode = g_flags.is_touch;
          g_flags.is_touch = false;
          // Force included files once. On re-exec a freshly written
          // makefile must be eligible for a normal freshness check.
          if (restarted)
            g_flags.always_make = false;
          include_result = remake(include_remake_nodes, g_flags.generate_ninja);
          if (restarted)
            g_flags.always_make = true;
          if (include_result.needs_build)
            InvalidateEvaluationFilesystemQueries();
          if (!include_result.failed && g_flags.is_question &&
              !g_flags.explain && !include_result.pending_roots.empty()) {
            ev.Finish();
            return 1;
          }
          g_flags.is_touch = touch_mode;
          if (include_result.failed) {
            ev.Finish();
            return g_flags.is_question && !g_flags.explain ? 2 : 1;
          }
        }

        // GNU make restarts after an included makefile was actually rebuilt.
        // A prerequisite may run without rebuilding the included makefile.
        // Directory prerequisites in particular may run on every pass, so
        // restarting for any recipe in the include graph would loop forever.
        bool includes_changed = false;
        for (size_t i = 0; i < include_remake_nodes.size(); ++i) {
          const auto& name = include_remake_nodes[i].first.str();
          if (FileStamp::Read(name) != include_timestamps[i]) {
            includes_changed = true;
            break;
          }
        }
        if (!includes_changed) {
          // A complete, unchanged explicit include graph can certify that
          // remaking it is a no-op. Recording every node in the normal stamp
          // binds this proof to its producing rules and dependency identities.
          // Implicit searches need negative probes; VPATH directory identities
          // are recorded below.
          if (g_flags.generate_ninja && !g_flags.explain &&
              g_flags.GraphOptimizationEnabled("includes") &&
              !include_result.needs_build && include_observations_valid &&
              deferred_include_nodes.empty() &&
              !MakefileCacheManager::Get().has_observable_evaluation()) {
            // Only inputs below a recipe need a freshness check. A shared
            // node reached later through a recipe propagates the stronger
            // requirement without observing the same files twice.
            std::vector<std::pair<const DepNode*, bool>> pending;
            for (const auto& root : include_remake_nodes)
              pending.emplace_back(root.second, false);
            std::unordered_map<const DepNode*, bool> freshness;
            std::vector<std::pair<const DepNode*, Symbol>> tracked_paths;
            bool eligible = true;
            while (!pending.empty() && eligible) {
              const DepNode* node = pending.back().first;
              const bool inherited = pending.back().second;
              pending.pop_back();
              const bool required = inherited || !node->cmds.empty();
              auto [entry, first] = freshness.emplace(node, required);
              if (!first) {
                if (!required || entry->second)
                  continue;
                entry->second = true;
              } else {
                // Directories gain generated objects during a build. Track
                // regular files and every grouped peer, leaving directory
                // resolution to the include and VPATH checks below.
                auto track = [&](Symbol output) {
                  struct stat metadata;
                  if (stat(output.c_str(), &metadata) != 0) {
                    // An empty rule can stand in for an order-only marker.
                    // Certify its absence, never an unreadable file.
                    if (errno != ENOENT || !node->has_rule ||
                        !node->implicit_outputs.empty())
                      return false;
                    tracked_paths.emplace_back(node, output);
                    return true;
                  }
                  if (S_ISREG(metadata.st_mode))
                    tracked_paths.emplace_back(node, output);
                  else if (!S_ISDIR(metadata.st_mode))
                    return false;
                  return true;
                };
                eligible =
                    !node->is_phony && !node->is_notparallel &&
                    node->validations.empty() &&
                    node->DoubleColon().for_cmd.empty() &&
                    !node->low_resolution &&
                    track(node->vpath_provider.IsValid() ? node->vpath_provider
                                                         : node->output) &&
                    std::all_of(node->implicit_outputs.begin(),
                                node->implicit_outputs.end(), track);
                if (!eligible)
                  break;
              }
              for (const auto& input : node->deps)
                pending.emplace_back(input.second, required);
              for (const auto& input : node->order_onlys)
                pending.emplace_back(input.second, required);
            }
            for (const auto& observation : include_observations)
              if (observation.second == "unreadable" ||
                  GetFileIdentity(observation.first) != observation.second) {
                eligible = false;
              }
            std::unordered_set<std::string> vpath_directories;
            for (const Evaluator::Vpath& vpath : ev.vpaths())
              for (const std::string& directory : vpath.directories)
                vpath_directories.insert(directory);
            for (const std::string& directory : vpath_directories)
              if (GetFileIdentity(directory) == "unreadable") {
                eligible = false;
              }
            if (eligible) {
              auto& cache = MakefileCacheManager::Get();
              for (const auto& observation : include_observations)
                cache.AddExtraFileDep(observation.first);
              for (const std::string& directory : vpath_directories)
                cache.AddExtraFileDep(directory);
              for (const auto& [node, path] : tracked_paths) {
                if (freshness.at(node))
                  cache.AddIncludeFreshnessDep(path.str());
                else
                  cache.AddExtraFileDep(path.str());
              }
              // A compiler can refresh both the individual dependency files
              // and the combined include without changing any bytes. Admit
              // only independent generated leaves. Shared inputs, chains and
              // ordinary source files retain the stricter metadata check.
              std::unordered_set<const DepNode*> consumed, shared;
              for (const auto& entry : freshness) {
                for (const auto& dep : entry.first->deps) {
                  if (!consumed.insert(dep.second).second)
                    shared.insert(dep.second);
                }
              }
              auto ordinary = [](const DepNode* n) {
                return !n->cmds.empty() && !n->intermediate &&
                       !n->vpath_provider.IsValid() &&
                       n->implicit_outputs.empty();
              };
              for (const auto& root : include_remake_nodes) {
                const DepNode* parent = root.second;
                if (!ordinary(parent) || consumed.count(parent) ||
                    !cache.IsParsedMakefile(parent->output.str()) ||
                    !std::all_of(parent->deps.begin(), parent->deps.end(),
                                 [&](const NamedDepNode& input) {
                                   return ordinary(input.second);
                                 }))
                  continue;
                for (const auto& input : parent->deps) {
                  const DepNode* child = input.second;
                  cache.AddIncludeEdge(
                      child->output.str(), parent->output.str(),
                      child->deps.empty() && !shared.count(child));
                }
              }
              cache.CertifyIncludeEvaluation();
              LOG_STAT("include certificate: %zu paths", tracked_paths.size());
            }
          }
          if (!deferred_include_nodes.empty()) {
            const bool touch_mode = g_flags.is_touch;
            g_flags.is_touch = false;
            const ExecResult deferred_result =
                remake(deferred_include_nodes, false);
            if (deferred_result.needs_build)
              InvalidateEvaluationFilesystemQueries();
            g_flags.is_touch = touch_mode;
            if (!deferred_result.failed && g_flags.is_question &&
                !g_flags.explain && !deferred_result.pending_roots.empty()) {
              ev.Finish();
              return 1;
            }
            if (deferred_result.failed) {
              ev.Finish();
              return g_flags.is_question && !g_flags.explain ? 2 : 1;
            }
          }
          goto includes_done;
        }

        ev.Finish();

        /*
         * The include may have been invisible to Glob() during the first
         * evaluation. Its cached result must not survive the restart.
         */
        ClearGlobCache();

        /*
         * Start over in a fresh Kati process.  A process restart resets the
         * makefile cache, glob cache, rule state, and evaluator together,
         * which is the same semantic boundary GNU make uses after remaking
         * an included makefile.
         */
        // A relative -C has already changed this process's working directory.
        // execvp preserves that directory, so replaying the original argv
        // would apply -C relative to itself (for example, subdir/subdir).
        // Restart from the directory in which this Kati invocation began.
        if (chdir(invocation_dir) != 0) {
          ERROR(
              "*** failed to restore working directory before restarting Kati: "
              "%s",
              strerror(errno));
        }
        // A pipe cannot be reread after exec. Preserve a stdin Makefile in an
        // anonymous temporary file so the restarted evaluator sees the same
        // input after rebuilding an include.
        if (has_stdin_makefile) {
          const std::string& contents =
              MakefileCacheManager::Get().ReadStdinMakefile().buf();
          FILE* input = tmpfile();
          if (input == nullptr)
            PERROR("tmpfile for stdin Makefile failed");
          if (fwrite(contents.data(), 1, contents.size(), input) !=
                  contents.size() ||
              fflush(input) != 0 || fseek(input, 0, SEEK_SET) != 0 ||
              dup2(fileno(input), STDIN_FILENO) < 0)
            PERROR("preserving stdin Makefile failed");
          if (fclose(input) != 0)
            PERROR("close stdin Makefile copy failed");
        }
        // The owner descriptor closes on exec, discarding any tokens. Do
        // not advertise that empty FIFO to the restarted invocation.
        jobserver.reset();
        // Do not mistake the flags we exported for inherited limits after
        // exec. In particular, automatic clean/build goal ordering must
        // survive a generated Makefile restart.
        for (const char* name : {"MAKEFLAGS", "MFLAGS", "MAKEOVERRIDES"}) {
          const auto* value = InvocationEnvironmentValue(name);
          if (value ? setenv(name, value->c_str(), 1) : unsetenv(name))
            PERROR("restore invocation flags before restart");
        }
        if (g_flags.automatic_jobs && unsetenv("KATI_JOBS"))
          PERROR("restore automatic jobs before restart");
        if (setenv("OMKTR_FORCE_RESTART", std::to_string(restarts + 1).c_str(),
                   1))
          PERROR("set makefile restart marker");
        execvp(argv[0], argv);
        ERROR(
            "*** failed to restart Kati after remaking included makefiles: %s",
            strerror(errno));
        return 1;
      }
    }

  includes_done:
    check_required_inputs();
    if (g_flags.print_database)
      PrintTargets(&ev);

    if (g_flags.dump_include_graph != nullptr)
      ev.DumpIncludeJSON(std::string(g_flags.dump_include_graph));

    struct CapsuleBuilderLifetime {
      ~CapsuleBuilderLifetime() {
        if (g_flags.graph_capsules != Flags::IncrementalEmission::kOff)
          graph_capsule::Current().builder_owners.clear();
      }
    } capsule_builder_lifetime;
    std::vector<std::unique_ptr<DepNode>> node_storage;
    std::vector<NamedDepNode> nodes;
    std::vector<ResolvedRoot> resolved_roots;

    {
      ScopedFrame frame(
          ev.Enter(FrameType::PHASE, "*dependency analysis*", Loc()));

      ScopedTimeReporter tr("make dep time");
      ScopedFileObservations observations(
          g_flags.GraphOptimizationEnabled("evaluation"));

      ev.RefreshVpath();
      if (g_flags.generate_ninja && !g_flags.explain)
        MakeDep(&ev, ev.rules(), ev.rule_vars(), targets, &resolved_roots,
                &node_storage);
      else
        MakeDep(&ev, ev.rules(), ev.rule_vars(), targets, &nodes,
                &node_storage);
      recursive_cache.ObserveResolution(observations);
    }

    auto finish = [&](int status) {
      if (!g_flags.is_syntax_check_only && !g_flags.explain)
        ev.DumpStackStats();
      ev.Finish();
      return status;
    };
    if (g_flags.check_compat) {
      std::vector<const DepNode*> roots;
      for (const auto& root : nodes)
        roots.push_back(root.second);
      return finish(CheckCompatibility(std::move(roots)));
    }
    if (g_flags.is_syntax_check_only)
      return finish(0);

    if (g_flags.generate_ninja && !g_flags.explain) {
      ScopedFrame frame(
          ev.Enter(FrameType::PHASE, "*ninja generation*", Loc()));

      ScopedTimeReporter tr("generate ninja time");

      // Recursive build recipes commonly establish this shell variable from
      // the current output directory before expanding nested $(shell) calls.
      // During graph generation those calls are evaluated by Kati instead of
      // by the eventual recipe shell, so provide the same default when the
      // caller did not already set it.
      if (getenv("r") == nullptr) {
        char cwd[PATH_MAX];
        if (getcwd(cwd, sizeof(cwd)) != nullptr)
          setenv("r", cwd, 1);
      }

      GenerateNinja(resolved_roots, &ev, orig_args, start_time);
      RecordStatCounter("converter.completed_ninja_generations");

      return finish(0);
    }

    {
      ScopedFrame frame(ev.Enter(FrameType::PHASE, "*execution*", Loc()));
      ScopedTimeReporter tr("exec time");

      if (g_flags.explain && g_flags.generate_ninja)
        ev.set_avoid_io(true);
      const ExecResult execution = Exec(nodes, &ev, !g_flags.explain);

      if (g_flags.explain) {
        ev.set_avoid_io(false);
        return finish(execution.failed ? 1 : FinishInspection());
      }
      if (g_flags.is_question)
        return finish(execution.failed ? 2 : execution.needs_build ? 1 : 0);
      if (execution.failed)
        return finish(1);
      if (!execution.tracked_compiler)
        recursive_cache.Save(nodes, &ev);
    }
    return finish(0);
  }
  return 1;
}

static void FindFirstMakefile() {
  if (!g_flags.makefiles.empty())
    return;
  if (Exists("GNUmakefile")) {
    g_flags.makefiles.push_back("GNUmakefile");
#if !defined(__APPLE__)
  } else if (Exists("makefile")) {
    g_flags.makefiles.push_back("makefile");
#endif
  } else if (Exists("Makefile")) {
    g_flags.makefiles.push_back("Makefile");
  }
}

namespace {
struct NinjaLaunchResources {
  int lease = -1;
  std::string load_state, recursion_state;
  ~NinjaLaunchResources() {
    if (lease >= 0)
      close(lease);
    if (!load_state.empty())
      unlink(load_state.c_str());
    if (!recursion_state.empty())
      unlink(recursion_state.c_str());
  }
};
}  // namespace

static std::string_view NinjaShortOptionWithOperand(std::string_view arg) {
  if (arg.size() < 2 || arg.front() != '-' || arg[1] == '-')
    return {};
  // The first option with an operand owns the rest of the short-option group.
  const size_t flag = arg.find_first_not_of("hnv", 1);
  if (flag == std::string_view::npos ||
      std::string_view("Cdfjkltw").find(arg[flag]) == std::string_view::npos)
    return {};
  return arg.substr(flag);
}

static bool NinjaLoadOperand(const char* arg) {
  return isdigit(static_cast<unsigned char>(arg[0])) || arg[0] == '.';
}

static int HandleRunNinja(const char* load,
                          char* ninja,
                          int argc,
                          char** argv,
                          bool supervise = false,
                          const std::string& owned_graph = {},
                          const std::string& original_graph = {},
                          NinjaLaunchPlan* plan = nullptr) {
  NinjaLaunchResources resources;
  InstallBuildSignals("Ninja");
  if (const char* lease = getenv("OMKTR_GENERATION_LEASE_FD")) {
    char* end = nullptr;
    const long fd = strtol(lease, &end, 10);
    if (*lease && !*end && fd >= 20 && fd <= INT_MAX) {
      resources.lease = static_cast<int>(fd);
      if (fcntl(resources.lease, F_SETFD, FD_CLOEXEC) != 0)
        PERROR("retain generation lease");
    }
    unsetenv("OMKTR_GENERATION_LEASE_FD");
  }
  JobserverOwner jobserver;
  if (!jobserver.Start())
    PERROR("cannot create jobserver FIFO");
  // Keep targets after -- completely opaque.
  double limit = *load ? ParseLoadLimit(load) : -1;
  bool load_set = *load;
  std::vector<char*> arguments;
  arguments.reserve(argc + 5);
  arguments.push_back(ninja);
  bool options = true;
  bool preview = false;
  bool ninja_tool = false;
  std::vector<char*> preview_goals;
  bool known_goals = true;
  std::string ninja_file = "build.ninja";
  std::string goals;
  size_t option_end = static_cast<size_t>(-1);
  for (int i = 0; i < argc; ++i) {
    const std::string_view arg(argv[i]);
    const bool separator = options && arg == "--";
    const std::string_view short_option =
        options ? NinjaShortOptionWithOperand(arg) : std::string_view();
    const bool tool = HasPrefix(short_option, "t");
    ninja_tool |= tool;
    if (options && !separator && arg.size() > 1 && arg[0] == '-' &&
        arg[1] != '-') {
      const auto flags = arg.substr(1, arg.size() - 1 - short_option.size());
      preview |= flags.find('n') != flags.npos &&
                 flags.find_first_not_of("hnv") == flags.npos;
    }
    if (separator || tool) {
      if (tool)
        known_goals = false;
      option_end = arguments.size();
      options = false;
    }
    if (HasPrefix(short_option, "C"))
      known_goals = false;
    if (options && short_option.size() == 1 && arg != "-l") {
      arguments.push_back(argv[i]);
      if (++i == argc)
        ERROR("Missing Ninja option operand: %s", arguments.back());
      arguments.push_back(argv[i]);
      if (short_option == "f")
        ninja_file = argv[i];
      continue;
    }
    if (options &&
        (arg == "-l" || arg == "--load-average" || arg == "--max-load")) {
      limit = -1;
      load_set = true;
      if (arg == "-l" && i + 1 < argc && NinjaLoadOperand(argv[i + 1]))
        limit = ParseLoadLimit(argv[++i]);
      continue;
    }
    if (options && (HasPrefix(arg, "-l") || HasPrefix(arg, "--load-average=") ||
                    HasPrefix(arg, "--max-load="))) {
      const size_t start = arg[1] == 'l' ? 2 : arg.find('=') + 1;
      limit = ParseLoadLimit(argv[i] + start);
      load_set = true;
      continue;
    }
    char* argument = argv[i];
    if (!separator && (!options || arg.empty() || arg.front() != '-')) {
      // Keep logical goals for freshness checks. Only translate operands
      // of our generated graph, never tool arguments or option values.
      if (plan && !plan->directory_aliases.empty() && known_goals &&
          ninja_file == argv[1]) {
        auto alias = plan->directory_aliases.find(GoalPath(arg));
        if (alias != plan->directory_aliases.end())
          argument = alias->second.data();
      }
      preview_goals.push_back(argument);
      goals += std::to_string(arg.size()) + ":" + std::string(arg);
    }
    if (HasPrefix(short_option, "f"))
      ninja_file = std::string(short_option.substr(1));
    arguments.push_back(argument);
  }
  const char* defaults = getenv("KATI_NINJA_DEFAULT_GOALS");
  if (goals.empty()) {
    if (defaults)
      goals = defaults;
  }
  if (defaults && *defaults && known_goals && !goals.empty())
    setenv("KATI_NINJA_GOALS", goals.c_str(), 1);
  else
    unsetenv("KATI_NINJA_GOALS");
  if (option_end == static_cast<size_t>(-1))
    option_end = arguments.size();
  const std::string value = limit < 0 ? "" : StringPrintf("%.17g", limit);
  if (limit >= 0)
    setenv("KATI_NINJA_LOAD_LIMIT", value.c_str(), 1);
  else
    unsetenv("KATI_NINJA_LOAD_LIMIT");
  const char* inherited_flags = getenv("MAKEFLAGS");
  const std::string makeflags =
      std::string(inherited_flags ? inherited_flags : "") + " -l" + value;
  if (load_set)
    setenv("MAKEFLAGS", makeflags.c_str(), 1);

  std::string& state = resources.load_state;
  const char* graph_settings = getenv("KATI_GRAPH_SETTINGS");
  if (graph_settings && (!strcmp(graph_settings, "v1:default") ||
                         HasPrefix(graph_settings, "v1:default:"))) {
    const char* temporary_directory = getenv("TMPDIR");
    resources.recursion_state =
        std::string(temporary_directory && *temporary_directory
                        ? temporary_directory
                        : "/tmp") +
        "/omktr-recursion-XXXXXX";
    const int recursion_fd = mkstemp(resources.recursion_state.data());
    if (recursion_fd < 0 || close(recursion_fd) != 0)
      PERROR("create Ninja recursive admission state failed");
    setenv("KATI_NINJA_RECURSION_STATE", resources.recursion_state.c_str(), 1);
  } else {
    unsetenv("KATI_NINJA_RECURSION_STATE");
  }
  if (limit >= 0) {
    const char* temp = getenv("TMPDIR");
    state = std::string(temp && *temp ? temp : "/tmp") + "/omktr-load-XXXXXX";
    const int fd = mkstemp(state.data());
    if (fd < 0)
      PERROR("create Ninja load state failed");
    const char initial = 0;
    if (write(fd, &initial, 1) != 1 || close(fd) != 0)
      PERROR("initialize Ninja load state failed");
    setenv("KATI_NINJA_LOAD_STATE", state.c_str(), 1);
    // Load admission belongs to our helpers. Disable Ninja's independent
    // sampler so a failed sample cannot evade our fallback and so helpers
    // waiting for load do not count as active recipes in a second scheduler.
    arguments.insert(arguments.begin() + option_end++,
                     const_cast<char*>("-l0"));
    if (limit == 0)
      arguments.insert(arguments.begin() + option_end++,
                       const_cast<char*>("-j1"));
  } else {
    unsetenv("KATI_NINJA_LOAD_STATE");
  }
  if (const char* reserved = getenv("KATI_JOBSERVER_RESERVED")) {
    if (!strcmp(reserved, "1"))
      arguments.insert(arguments.begin() + option_end,
                       const_cast<char*>("-j1"));
  }
  if (preview && !ninja_tool) {
    // Ninja's dry-run creates output parents before dispatch. The command
    // tool can show the exported plan without preparing any build edges.
    fprintf(stderr,
            "omktr: standalone preview lists all commands for the "
            "selected goals, including current targets.\n");
    arguments.erase(std::remove_if(arguments.begin(), arguments.end(),
                                   [&](char* item) {
                                     return std::find(preview_goals.begin(),
                                                      preview_goals.end(),
                                                      item) !=
                                                preview_goals.end() ||
                                            !strcmp(item, "--");
                                   }),
                    arguments.end());
    arguments.push_back(const_cast<char*>("-t"));
    arguments.push_back(const_cast<char*>("commands"));
    arguments.push_back(const_cast<char*>("--"));
    arguments.insert(arguments.end(), preview_goals.begin(),
                     preview_goals.end());
    known_goals = false;
  }
  if (!owned_graph.empty() && ninja_file == owned_graph)
    ninja_file = original_graph;
  if (known_goals)
    PrepareRuntimeContexts(
        RuntimeContextManifestPath(ResolveGenerationArtifact(ninja_file)));
  else
    unsetenv("KATI_RUNTIME_CONTEXT_FD");
  arguments.push_back(nullptr);
  if (!supervise && resources.recursion_state.empty() && state.empty() &&
      !jobserver.owned() && resources.lease < 0) {
    // The ordinary path needs no additional supervisor or process boundary.
    execvp(arguments.front(), arguments.data());
    PERROR(
        "cannot run Ninja executable '%s'. Check ninja --version "
        "(1.13.2+) or use omktr TARGET for Direct mode",
        arguments.front());
  }
  return BuildSubprocess(arguments.data(), nullptr);
}

static int RunGeneratedNinja(GenerationReader& generation,
                             const std::string& launcher,
                             int argc,
                             char** argv) {
  std::string bytes;
  NinjaLaunchPlan plan;
  if (launcher.empty() || launcher.find('/') != std::string::npos ||
      !ReadGraphCache(generation.directory() + "/" + launcher + ".launch",
                      &bytes) ||
      !plan.Decode(bytes))
    ERROR("invalid generation launch plan; regenerate the Ninja graph");
  plan.ApplyEnvironment(argc, argv);
  std::string graph = generation.directory() + "/" + plan.graph;
  if (HasSuffix(plan.graph, ".pinned.ninja")) {
    for (int i = 0; i < argc; ++i) {
      const std::string_view arg(argv[i]);
      if (arg == "--")
        break;
      const std::string_view option = NinjaShortOptionWithOperand(arg);
      if (HasPrefix(option, "C") || HasPrefix(option, "t")) {
        graph = generation.directory() + "/" +
                std::string(Basename(plan.public_graph));
        break;
      }
      // The launcher accepts a bare -l to clear the generation's limit.
      if (option.size() == 1 &&
          (arg != "-l" || (i + 1 < argc && NinjaLoadOperand(argv[i + 1]))))
        ++i;
    }
  }
  // Preserve caller-created regular wrappers while pinning generated aliases.
  struct stat metadata;
  if (lstat(plan.public_graph.c_str(), &metadata) == 0 &&
      S_ISREG(metadata.st_mode))
    graph = plan.public_graph;
  // A caller-owned wrapper does not consume the sealed loader. Preserve the
  // eager generation check for that pre-existing launcher contract.
  std::unique_ptr<GenerationReader> eager;
  if (graph == plan.public_graph) {
    eager = std::make_unique<GenerationReader>(generation.directory());
    if (!eager->valid())
      ERROR("invalid generation; regenerate the Ninja graph");
  }
  const std::string original_graph = graph;
  std::shared_ptr<const GenerationOwnedEmissionGraph> owned;
  if (graph != plan.public_graph && generation.has_emission_shards()) {
    owned = generation.OpenOwnedEmissionGraph(plan.graph);
    if (!owned)
      ERROR("cannot own generated shard inputs; regenerate the Ninja graph");
    graph = "/proc/" + std::to_string(getpid()) + "/fd/" +
            std::to_string(owned->descriptor());
  }
  if (generation.recipe_manifest_identity().empty() ||
      graph == plan.public_graph) {
    unsetenv("OMKTR_RECIPE_AUTHORITY_PATH");
    unsetenv("OMKTR_RECIPE_AUTHORITY_ID");
  } else {
    const std::string authority =
        generation.directory() + "/.omktr-recipe-descriptors";
    if (setenv("OMKTR_RECIPE_AUTHORITY_PATH", authority.c_str(), 1) != 0 ||
        setenv("OMKTR_RECIPE_AUTHORITY_ID",
               generation.recipe_manifest_identity().c_str(), 1) != 0)
      PERROR("set recipe descriptor authority");
  }
  std::vector<char*> arguments = {const_cast<char*>("-f"), graph.data()};
  if (!plan.remote_jobs.empty())
    arguments.push_back(plan.remote_jobs.data());
  if (argc)
    arguments.insert(arguments.end(), argv, argv + argc);
  // The same native parent keeps the reader lease until Ninja has exited.
  return HandleRunNinja(plan.load.c_str(), plan.ninja.data(), arguments.size(),
                        arguments.data(), true, owned ? graph : "",
                        original_graph, &plan);
}

static void HandleRealpath(int argc, char** argv) {
  char buf[PATH_MAX];
  for (int i = 0; i < argc; i++) {
    if (realpath(argv[i], buf))
      printf("%s\n", buf);
  }
}

static int HandleFileRead(int argc, char** argv) {
  if (argc != 1)
    return 1;

  int fd = open(argv[0], O_RDONLY);
  if (fd < 0) {
    if (errno == ENOENT)
      return 0;
    return 1;
  }

  std::string out;
  char buf[8192];

  while (true) {
    ssize_t n = HANDLE_EINTR(read(fd, buf, sizeof(buf)));
    if (n < 0) {
      close(fd);
      return 1;
    }
    if (n == 0)
      break;
    out.append(buf, n);
  }

  if (close(fd) != 0)
    return 1;

  // GNU make's $(file <...) removes one trailing newline.
  if (!out.empty() && out.back() == '\n')
    out.pop_back();

  if (!out.empty() && fwrite(out.data(), 1, out.size(), stdout) != out.size())
    return 1;

  return 0;
}

static std::unique_ptr<GenerationReader> PinGeneration(
    const char* directory,
    GenerationReader::EmissionValidation emission =
        GenerationReader::EmissionValidation::kEager) {
  auto generation = std::make_unique<GenerationReader>(directory, emission);
  if (!generation->valid() && !generation->has_lease()) {
    // Collection can win before a reader acquires its lease. Restore the
    // previous binding before trying the currently published bundle.
    const std::string current = std::string(Dirname(directory)) + "/current";
    generation.reset();
    generation = std::make_unique<GenerationReader>(current, emission);
  }
  if (!generation->valid())
    ERROR("invalid generation; regenerate the Ninja graph");
  return generation;
}

static int Main(int argc, char* argv[], const ConverterRouteStats& route) {
  std::string_view helper = argc >= 2 ? argv[1] : "";
  if (!HasPrefix(helper, "--internal-")) {
    unsetenv("OMKTR_RECIPE_AUTHORITY_PATH");
    unsetenv("OMKTR_RECIPE_AUTHORITY_ID");
  }
  const bool recipe_file = HasSuffix(helper, "-file");
  if (recipe_file)
    helper.remove_suffix(5);
  const bool recursive_recipe = helper == "--internal-run-recursive-recipe";
  const bool admitted_recipe = helper == "--internal-run-admitted-recipe";
  const bool recipe =
      recursive_recipe || admitted_recipe || helper == "--internal-run-recipe";
  if (recipe && !recipe_file && argc == 7 &&
      !strcmp(argv[4], "@omktr-pinned-recipe")) {
    std::vector<std::string> arguments{GetExecutablePath()};
    if (!ReadPinnedRecipe(argv[5], argv[6], &arguments) ||
        arguments[1] != argv[1] || arguments[2] != argv[2] ||
        arguments[3] != argv[3] || arguments[5] != argv[5])
      ERROR("missing or invalid pinned recipe; run through omktr --ninja");
    std::vector<char*> pointers;
    for (std::string& argument : arguments)
      pointers.push_back(argument.data());
    pointers.push_back(nullptr);
    return Main(pointers.size() - 1, pointers.data(), route);
  }
  if (argc >= 4 && !strcmp(argv[1], "--internal-pin-generation")) {
    auto generation = PinGeneration(argv[2]);
    const std::string directory = generation->directory();
    std::string launcher = directory + "/" + argv[3];
    setenv("OMKTR_PINNED_GENERATION", directory.c_str(), 1);
    std::vector<char*> arguments = {const_cast<char*>("/bin/sh"),
                                    launcher.data()};
    arguments.insert(arguments.end(), argv + 4, argv + argc);
    arguments.push_back(nullptr);
    const std::string lease = std::to_string(generation->InheritLease());
    setenv("OMKTR_GENERATION_LEASE_FD", lease.c_str(), 1);
    execv(arguments[0], arguments.data());
    PERROR("execute pinned generation launcher");
  }
  if ((argc == 3 || argc == 4) &&
      (!strcmp(argv[1], "--internal-evaluate-recipe") ||
       !strcmp(argv[1], "--internal-evaluate-recipe-admitted")))
    return RunRuntimeRecipe(
        argv[2], !strcmp(argv[1], "--internal-evaluate-recipe-admitted"),
        argc == 4 ? argv[3] : nullptr);
  if (argc == 4 && strcmp(argv[1], "--internal-native-find") == 0 &&
      (strcmp(argv[3], "0") == 0 || strcmp(argv[3], "1") == 0))
    return NativeFindWorker(argv[2], strcmp(argv[3], "1") == 0);
  // This is live per-recipe supervision state, never a recursive make input.
  unsetenv("KATI_RECIPE_CHANGED");
  unsetenv("KATI_RECIPE_STATE_PATH");
  // Recursive invocations isolate omktr from a target project's runtime
  // libraries while it is being loaded. Restore that runtime environment
  // after the loader has started this process; recipes executed by this child
  // still need the target library path.
  if (const char* saved_ld_library_path =
          getenv("KATI_SAVED_LD_LIBRARY_PATH")) {
    setenv("LD_LIBRARY_PATH", saved_ld_library_path, 1);
    unsetenv("KATI_SAVED_LD_LIBRARY_PATH");
  }

  if (argc >= 2) {
    if (!strcmp(argv[1], "--monitor")) {
      if (argc != 3 || (strcmp(argv[2], "start") && strcmp(argv[2], "status") &&
                        strcmp(argv[2], "stop")))
        ERROR("Usage: omktr --monitor start|status|stop");
      return MonitorCommand(argv[2]);
    }
    if (argc == 2 && !strcmp(argv[1], "--complete")) {
      FindFirstMakefile();
      return CompleteTargets(
          g_flags.makefiles.empty() ? nullptr : g_flags.makefiles.front());
    }
    if (argc == 2 && HasPrefix(argv[1], "--completion="))
      return PrintCompletion(argv[1] + strlen("--completion="));
    if (!strcmp(argv[1], "--write-if-changed"))
      return WriteIfChanged(argc - 2, argv + 2);
#ifdef OMKTR_PORTAGE
    if (!strcmp(argv[1], "--portage")) {
      const std::string executable = GetExecutablePath();
      std::string manager = executable.substr(0, executable.rfind('/')) +
                            "/../libexec/openmktr/omktr-manager";
      argv[1] = manager.data();
      execv(argv[1], argv + 1);
      PERROR("execute Portage manager");
    }
#endif
    const bool compare = !strcmp(argv[1], "--compare");
    if (compare || !strcmp(argv[1], "--workspace")) {
      const std::string executable = GetExecutablePath();
      const std::string directory = executable.substr(0, executable.rfind('/'));
      std::string helper = directory + "/../libexec/openmktr/" +
                           (compare ? "compare.py" : "workspace.py");
      if (access(helper.c_str(), R_OK) != 0)
        helper = directory + (compare ? "/validation/incremental.py"
                                      : "/tools/omktr_workspace.py");
      if (access(helper.c_str(), R_OK) != 0)
        ERROR("%s frontend is missing beside %s",
              compare ? "comparison" : "workspace", executable.c_str());
      if (!compare)
        setenv("OMKTR_WORKSPACE_TOOL", executable.c_str(), 1);
      std::vector<char*> arguments;
#ifndef OMKTR_PYTHON_EXECUTABLE
#define OMKTR_PYTHON_EXECUTABLE "python3"
#endif
      arguments.push_back(const_cast<char*>(OMKTR_PYTHON_EXECUTABLE));
      arguments.push_back(helper.data());
      if (compare) {
        arguments.push_back(const_cast<char*>("--omktr"));
        arguments.push_back(const_cast<char*>(executable.c_str()));
      }
      arguments.insert(arguments.end(), argv + 2, argv + argc);
      arguments.push_back(nullptr);
      execvp(arguments.front(), arguments.data());
      PERROR("execute auxiliary frontend");
    } else if (!strcmp(argv[1], "--internal-launch-generation") && argc >= 4) {
      auto generation = PinGeneration(
          argv[2], GenerationReader::EmissionValidation::kOwnedLoader);
      return RunGeneratedNinja(*generation, argv[3], argc - 4, argv + 4);
    } else if (!strcmp(argv[1], "--internal-run-ninja") && argc >= 4) {
      return HandleRunNinja(argv[2], argv[3], argc - 4, argv + 4);
    } else if (recipe && argc >= 5) {
      const int guard_argc = argc > 7 ? argc - 6 : 0;
      if (guard_argc)
        argc = 7;
      std::string script;
      if (recipe_file) {
        if (!ReadGraphCache(argv[4], &script))
          ERROR("missing or corrupt recipe script; regenerate the Ninja graph");
        argv[4] = script.data();
      }
      ScopedBuildSignals signals;
      unsetenv("KATI_RECIPE_ADMISSION_FD");
      RecipeAdmission recursion(recursive_recipe || admitted_recipe);
      if (GetBuildSignal())
        return 128 + GetBuildSignal();
      if (admitted_recipe)
        recursion.Export();
      if (recursive_recipe && recursion.held())
        unsetenv("KATI_NINJA_RECURSION_STATE");
      const int load_slot = AcquireNinjaLoadSlot();
      unsetenv("OMKTR_CURRENT_TOOL_OUTPUT");
      std::string recipe_state, input_identity;
      struct stat input_before{};
      if (argc == 7) {
        if (getenv("OMKTR_REQUIRE_RECIPE_AUTHORITY") &&
            (!getenv("OMKTR_RECIPE_AUTHORITY_PATH") ||
             !getenv("OMKTR_RECIPE_AUTHORITY_ID")))
          ERROR("sharded recipe requires the generation launcher");
        if (!ReadNinjaRecipeState(argv[6], &recipe_state))
          ERROR(
              "missing or invalid workspace recipe state; regenerate the Ninja "
              "graph");
        std::string previous;
        const std::string owner = NinjaRecipeStateOwner(argv[6]);
        const std::string success_file = owner + ".success";
        const bool recorded = ReadNinjaRecipeState(success_file, &previous);
        if (!recorded && Exists(success_file))
          ERROR(
              "invalid successful workspace recipe state; regenerate the "
              "workspace");
        const bool changed = recorded ? previous != recipe_state ||
                                            CompilerRecord::NinjaOutputChanged(
                                                owner, recipe_state)
                                      : !AdoptsCurrentOutput(recipe_state);
        if (guard_argc) {
          // Use the same checked manifest and timestamp semantics as the
          // standalone guard. The recipe identity encodes adoption permission.
          const bool manifest =
              !strcmp(argv[7], "--internal-low-resolution-manifest-current");
          const bool low =
              !strcmp(argv[7], "--internal-low-resolution-output-current");
          if (!manifest && !low &&
              strcmp(argv[7], "--internal-low-resolution-up-to-date"))
            ERROR("invalid recipe timestamp check");
          // A generated input may call a script that reads staging
          // variables. Run it when the environment changes. If it rewrites
          // identical bytes, preserve the timestamp for its consumers.
          auto staged = [](const std::string& state) {
            return state.find("export DESTDIR=") != state.npos ||
                   state.find("export PREFIX=") != state.npos ||
                   state.find("export prefix=") != state.npos;
          };
          const bool check_input =
              changed && recorded && RestatGeneratedInput(argv[5]) &&
              (staged(previous) || staged(recipe_state) ||
               strstr(argv[4], "--internal-evaluate-recipe"));
          const bool check_tool =
              changed && recorded &&
              (HasSuffix(argv[5], ".a") || HasSuffix(argv[5], ".o")) &&
              strstr(argv[4], "--internal-evaluate-recipe");
          const bool current =
              (!changed || check_input || check_tool) &&
              !(manifest
                    ? HandleLowResolutionManifestCurrent(guard_argc, argv + 6)
                    : HandleLowResolutionUpToDate(guard_argc, argv + 6, low));
          if (current && check_tool)
            setenv("OMKTR_CURRENT_TOOL_OUTPUT", owner.c_str(), 1);
          if (current && check_input && !lstat(argv[5], &input_before) &&
              S_ISREG(input_before.st_mode) && input_before.st_nlink == 1)
            input_identity = GetFileContentIdentity(argv[5]);
          if (!changed && current) {
            unlink((owner + ".reads-pending").c_str());
            if (!recorded)
              WriteNinjaRecipeState(success_file, recipe_state);
            if (load_slot >= 0)
              close(load_slot);
            return GetBuildSignal() ? 128 + GetBuildSignal() : 0;
          }
        }
        setenv("KATI_RECIPE_CHANGED", changed ? "1" : "0", 1);
        setenv("KATI_RECIPE_STATE_PATH", owner.c_str(), 1);
        unlink((owner + ".reads-pending").c_str());
      }
      unsetenv("OMKTR_RECIPE_AUTHORITY_PATH");
      unsetenv("OMKTR_RECIPE_AUTHORITY_ID");
      unsetenv("OMKTR_REQUIRE_RECIPE_AUTHORITY");
      // A recursive recipe helper owns neither output cleanup nor workspace
      // state when invoked with the plain five-argument form. Replace the
      // helper process with its shell instead of forking a shell and waiting
      // only to return the same status. The shell inherits the jobserver
      // reservation and receives signals directly in the same process group.
      if (recursive_recipe && !recursion.held() && argc == 5 &&
          argv[2][0] == '/' && argv[3][0] != '\0' &&
          strpbrk(argv[3], " \t\r\n'\"\\$`") == nullptr) {
        char* arguments[] = {argv[2], argv[3], argv[4], nullptr};
        execv(arguments[0], arguments);
        PERROR("executing recursive recipe shell failed");
      }
      const int status = RunCommand(
          argv[2], argv[3], argv[4], RedirectStderr::NONE, nullptr,
          !recursive_recipe,
          [](std::string_view output) {
            fwrite(output.data(), 1, output.size(), stdout);
            fflush(stdout);
          },
          -1, nullptr, nullptr, argc >= 6 ? argv[5] : "");
      if (load_slot >= 0)
        close(load_slot);
      if (GetBuildSignal() != 0)
        return 128 + GetBuildSignal();
      if (argc == 7 && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        if (HasPrefix(input_identity, "content:")) {
          ScopedFd fd(
              open(argv[5], O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
          struct stat after;
          if (fd.get() >= 0 && !fstat(fd.get(), &after) &&
              input_before.st_dev == after.st_dev &&
              input_before.st_uid == after.st_uid &&
              input_before.st_gid == after.st_gid && after.st_nlink == 1 &&
              input_before.st_mode == after.st_mode &&
              input_before.st_size == after.st_size &&
              FileContentIdentityMatches(argv[5], input_identity)) {
            const timespec times[] = {{0, UTIME_OMIT}, input_before.st_mtim};
            // An unsupported timestamp restore merely costs a rebuild.
            futimens(fd.get(), times);
          }
        }
        const std::string owner = NinjaRecipeStateOwner(argv[6]);
        if (HasSuffix(recipe_state, "OMKTR_IGNORE_FAILURE")) {
          // This receipt is an implicit output. Refresh its timestamp
          // after a real rebuild, even if the command stayed identical.
          if (unlink((owner + ".success").c_str()) && errno != ENOENT)
            PERROR("retire compiler receipt");
          if (rmdir((owner + ".ignored").c_str()) == 0)
            return 0;
          if (errno != ENOENT)
            PERROR("check ignored compiler error");
        }
        CommitRuntimeRecipeReads(owner, recipe_state);
        CompilerRecord::SaveNinjaCompile(owner, recipe_state);
        WriteNinjaRecipeState(owner + ".success", recipe_state);
      }
      return WIFEXITED(status)     ? WEXITSTATUS(status)
             : WIFSIGNALED(status) ? 128 + WTERMSIG(status)
                                   : 1;
    } else if (!strcmp(argv[1], "--realpath")) {
      HandleRealpath(argc - 2, argv + 2);
      return 0;
    } else if (!strcmp(argv[1], "--internal-newer-inputs")) {
      return HandleNewerInputs(argc, argv);
    } else if (!strcmp(argv[1], "--internal-newer-inputs-v2")) {
      return HandleNewerInputs(argc, argv, true);
    } else if (!strcmp(argv[1], "--internal-newer-inputs-low-output-v2")) {
      return HandleNewerInputs(argc, argv, true, true);
    } else if (!strcmp(argv[1], "--internal-output-stamp") && argc == 3) {
      puts(GetOutputStamp(argv[2]).c_str());
      return 0;
    } else if (!strcmp(argv[1], "--internal-delete-changed-output") &&
               argc == 4) {
      DeleteChangedOutput(argv[2], argv[3]);
      return 0;
    } else if (!strcmp(argv[1], "--internal-low-resolution-up-to-date")) {
      return HandleLowResolutionUpToDate(argc, argv);
    } else if (!strcmp(argv[1], "--internal-low-resolution-output-current")) {
      return HandleLowResolutionUpToDate(argc, argv, true);
    } else if (!strcmp(argv[1], "--internal-low-resolution-manifest-current")) {
      return HandleLowResolutionManifestCurrent(argc, argv);
    } else if (!strcmp(argv[1], "--internal-intermediate-current") &&
               argc == 4) {
      return HandleIntermediateCurrent(argv[2], argv[3]);
    } else if (!strcmp(argv[1], "--internal-intermediate-consumer-current") &&
               argc == 4) {
      return HandleIntermediateCurrent(argv[2], argv[3], true);
    } else if (!strcmp(argv[1], "--file-read")) {
      return HandleFileRead(argc - 2, argv + 2);
    } else if (!strcmp(argv[1], "--internal-expand-import-environment") &&
               argc == 4) {
      return WriteRuntimeImportEnvironment(argv[2], argv[3]);
    } else if (!strcmp(argv[1], "--internal-dump-stamp")) {
      // Unfortunately, this can easily be confused with --dump-kati-stamp,
      // which prints debug info about the stamp while executing a normal kati
      // run. This tool flag only dumps information, and doesn't run the rest of
      // kati.
      return stamp_dump_main(argc, argv);
    }
  }
  g_flags.build_request = true;
  std::vector<std::string_view> goals;
  try {
    goals = g_flags.Parse(argc, argv);
  } catch (const BuildError& error) {
    fprintf(stderr, "%s\n", error.what());
    return 2;
  }
  if (g_flags.cache_info || g_flags.cache_clear) {
    g_flags.ChangeDirectories();
    return ManageCache(g_flags.cache_clear);
  }
  if (g_flags.managed_arg && g_flags.is_dry_run && !g_flags.is_touch &&
      !g_flags.is_question) {
    // Ninja creates missing output parents even with -n. Use the read-only
    // Make plan here, keeping the managed ban on forced/recursive execution.
    fprintf(
        stderr,
        "omktr --ninja: preview uses Make timestamps and skips "
        "recursive and '+' recipes. Makefile evaluation may run functions.\n");
    g_flags.generate_ninja = g_flags.pinned_recipe_dispatch = g_flags.regen =
        false;
  } else if (g_flags.managed_arg) {
    return HandleBuild(argc, argv);
  }
  if (!g_flags.generate_ninja && !g_flags.check_compat)
    ConfigureDirectJobserver();
  const bool capsules = g_flags.GraphOptimizationEnabled("graph_capsules");
  if (capsules && (g_flags.GraphOptimizationEnabled("resolved_subgraphs") ||
                   g_flags.GraphOptimizationEnabled("recipe_preparation") ||
                   g_flags.GraphOptimizationEnabled("incremental_emission")))
    ERROR("graph capsules require resolved/preparation/emission reuse off");
  std::string orig_args, model_args;
  bool bounded_model_args = capsules;
  auto diagnostic = g_flags.diagnostic_arg_indices.begin();
  auto admission_arg = g_flags.capsule_admission_arg_indices.begin();
  const bool need_arguments =
      g_flags.generate_ninja || capsules || !g_flags.no_cache;
  for (int i = 0; need_arguments && i < argc; i++) {
    // An explanation checks the same invocation's regeneration stamp.
    if (diagnostic != g_flags.diagnostic_arg_indices.end() &&
        *diagnostic == i) {
      ++diagnostic;
      continue;
    }
    const std::string_view arg(argv[i]);
    AppendInvocationArgument(arg, &orig_args);
    if (admission_arg != g_flags.capsule_admission_arg_indices.end() &&
        i == *admission_arg) {
      ++admission_arg;
      continue;
    }
    if (!bounded_model_args)
      continue;
    const size_t room =
        capsule_admission::kCompatibilityLimit - model_args.size();
    if (room < 8 || arg.size() > room - 8) {
      bounded_model_args = false;
      model_args.clear();
      continue;
    }
    AppendGraphString(arg, &model_args);
  }
  if (capsules)
    graph_capsule::SetInvocation(orig_args, std::move(model_args));
  char invocation_dir_buf[PATH_MAX];
  if (!getcwd(invocation_dir_buf, sizeof(invocation_dir_buf)))
    PERROR("getcwd");
  // Direct recursive invocations must inherit the effective local job limit,
  // including a command-line -j override. Ninja's launcher supplies its own
  // shared jobserver; KATI_JOBS also bounds children launched by configure.
  const std::string job_limit = std::to_string(g_flags.num_jobs);
  setenv("KATI_JOBS", job_limit.c_str(), 1);
  if (graph_capsule::Store::ResidentRequest() && g_flags.working_dir)
    ERROR("capsule worker accepts only its fixed workspace");
  g_flags.ChangeDirectories();
  if (g_flags.stats_json && g_flags.generate_ninja && !g_flags.import_root &&
      (std::string_view(route.role) == "external" ||
       std::string_view(route.role) == "update"))
    BuildSession::Current().EnableFactCensus();
  FindFirstMakefile();
  if (goals.empty() &&
      (g_flags.makefiles.empty() || !g_flags.makefiles.front()) &&
      g_flags.eval_options.empty() && !getenv("MAKEFILES") &&
      std::none_of(
          g_flags.cl_vars.begin(), g_flags.cl_vars.end(),
          [](auto var) { return CommandLineVariableName(var) == "MAKEFILES"; }))
    ERROR("*** No targets specified and no makefile found.");

  // This depends on command line flags.
  if (g_flags.use_find_emulator)
    InitFindEmulator();
  if (g_flags.json || (g_flags.list_targets && !g_flags.print_database) ||
      (g_flags.compdb && !strcmp(g_flags.compdb, "-")))
    ReserveDiagnosticOutput();
  const bool report_directory = !g_flags.pinned_recipe_dispatch ||
                                g_flags.explain || g_flags.list_targets;
  if (report_directory)
    PrintDirectory("Entering");
  std::optional<BuildTimeline> timeline;
  if (g_flags.timeline_file)
    timeline.emplace(g_flags.timeline_file,
                     g_flags.generate_ninja ? "generator" : "Direct");
  std::optional<ScopedTimeReporter> total(std::in_place, g_flags.generate_ninja
                                                             ? "generator total"
                                                             : "Direct total");
  int r = Run(argv, orig_args, invocation_dir_buf, std::move(goals));
  if (report_directory)
    PrintDirectory("Leaving");
  ReportAllStats(r == 0 ? &route : nullptr);
  if (timeline) {
    total.reset();
    timeline->Save();
  }
  return r;
}

static int RunMain(int argc,
                   char** argv,
                   const ConverterRouteStats& route = {}) {
  try {
    return Main(argc, argv, route);
  } catch (const BuildExit& e) {
    return e.status;
  } catch (const std::exception& e) {
    std::string message(e.what());
    if (message.find("*** ") != std::string::npos && !g_flags.generate_ninja &&
        !g_flags.color_warnings) {
      if (HasPrefix(message, "*** "))
        message.insert(0, "omktr: ");
      if (!HasSuffix(message, "  Stop.")) {
        if (!HasSuffix(message, "."))
          message += ".";
        message += "  Stop.";
      }
    }
    fprintf(stderr, "%s\n", message.c_str());
    return g_flags.is_question && !g_flags.explain && !g_flags.list_targets ? 2
                                                                            : 1;
  }
}

static bool CapsuleWorkerFixedEnvironment(std::string_view name) {
  return HasPrefix(name, "LD_") || HasPrefix(name, "DYLD_") ||
         HasPrefix(name, "MALLOC_") || name == "ASAN_OPTIONS" ||
         name == "UBSAN_OPTIONS" || name == "LSAN_OPTIONS" ||
         name == "MSAN_OPTIONS" || name == "TSAN_OPTIONS" ||
         name == "LLVM_PROFILE_FILE" || name == "MUSL_LOCPATH" ||
         name == "LOCPATH" || name == "GCONV_PATH";
}
static bool CapsuleWorkerDescriptorBinding(std::string_view name) {
  return name == "KATI_RUNTIME_CONTEXT_FD" ||
         name == "OMKTR_GENERATION_LEASE_FD" ||
         name == "OMKTR_RECIPE_AUTHORITY_PATH" ||
         name == "OMKTR_RECIPE_AUTHORITY_ID" ||
         name == "KATI_RECIPE_ADMISSION_FD" || name == "KATI_IMPORT_OBSERVED" ||
         name == "KATI_JOBSERVER_RESERVED" ||
         name == "KATI_RECIPE_STATE_PATH" || name == "KATI_RECIPE_CHANGED";
}
static std::string CapsuleWorkerLoader(
    const std::vector<std::string>& exports) {
  std::vector<std::string> selected;
  for (const auto& value : exports)
    if (CapsuleWorkerFixedEnvironment(
            std::string_view(value).substr(0, value.find('='))))
      selected.push_back(value);
  std::sort(selected.begin(), selected.end());
  std::string bytes;
  for (const auto& value : selected)
    AppendGraphString(value, &bytes);
  return bytes;
}
static bool CapsuleWorkerProc(const char* path, std::string* bytes) {
  FILE* file = fopen(path, "r");
  if (!file)
    return false;
  char buffer[4096];
  size_t count;
  while ((count = fread(buffer, 1, sizeof(buffer), file))) {
    if (bytes->size() + count > 65536) {
      fclose(file);
      return false;
    }
    bytes->append(buffer, count);
  }
  const bool valid = !ferror(file);
  fclose(file);
  return valid;
}
static std::string CapsuleWorkerProcessProfile() {
#if defined(__linux__)
  std::string status, limits, maps, scheduler, profile;
  if (!CapsuleWorkerProc("/proc/self/status", &status) ||
      !CapsuleWorkerProc("/proc/self/limits", &limits) ||
      !CapsuleWorkerProc("/proc/self/maps", &maps) ||
      !CapsuleWorkerProc("/proc/self/sched", &scheduler)) {
    fprintf(stderr, "capsule worker proc profile unavailable\n");
    return {};
  }
  auto lines = [](std::string_view bytes) {
    std::vector<std::string_view> result;
    while (!bytes.empty()) {
      const auto end = bytes.find('\n');
      result.push_back(bytes.substr(0, end));
      if (end == std::string_view::npos)
        break;
      bytes.remove_prefix(end + 1);
    }
    return result;
  };
  for (auto line : lines(status)) {
    const auto key = line.substr(0, line.find(':'));
    for (const auto wanted :
         {"Uid", "Gid", "Groups", "CapInh", "CapPrm", "CapEff", "CapBnd",
          "CapAmb", "NoNewPrivs", "Seccomp", "Seccomp_filters",
          "Cpus_allowed_list", "Mems_allowed_list"})
      if (key == wanted)
        AppendGraphString(line, &profile);
  }
  AppendGraphString(limits, &profile);
  errno = 0;
  const int priority = getpriority(PRIO_PROCESS, 0);
  if (errno) {
    fprintf(stderr, "capsule worker priority profile unavailable: %d\n", errno);
    return {};
  }
  AppendGraphString(std::to_string(priority), &profile);
  unsigned scheduler_found = 0;
  for (auto line : lines(scheduler)) {
    const auto key = TrimSpace(line.substr(0, line.find(':')));
    if (key == "policy" || key == "prio") {
      AppendGraphString(line, &profile);
      scheduler_found |= key == "policy" ? 1 : 2;
    }
  }
  if (scheduler_found != 3)
    return {};
  for (const char* name :
       {"mnt", "user", "net", "pid", "pid_for_children", "uts", "cgroup", "ipc",
        "time", "time_for_children"}) {
    char target[256];
    const std::string path = std::string("/proc/self/ns/") + name;
    const ssize_t count = readlink(path.c_str(), target, sizeof(target));
    if (count < 0 && errno == ENOENT)
      AppendGraphString("missing", &profile);
    else if (count < 0 || count == static_cast<ssize_t>(sizeof(target))) {
      fprintf(stderr, "capsule worker namespace unavailable: %s (%d)\n", name,
              errno);
      return {};
    } else
      AppendGraphString(std::string_view(target, count), &profile);
  }
  std::set<std::string> modules;
  for (auto line : lines(maps)) {
    size_t position = 0;
    for (size_t field = 0; field < 5; ++field) {
      position = line.find_first_not_of(" \t", position);
      if (position == std::string_view::npos)
        break;
      position = line.find_first_of(" \t", position);
    }
    if (position == std::string_view::npos)
      continue;
    position = line.find_first_not_of(" \t", position);
    if (position != std::string_view::npos && line[position] == '/')
      modules.emplace(line.substr(position));
  }
  for (const auto& module : modules) {
    const auto identity = GetFileIdentity(module);
    if (identity == "missing" || identity == "unreadable") {
      fprintf(stderr, "capsule worker module identity unavailable: %s\n",
              module.c_str());
      return {};
    }
    AppendGraphString(module, &profile);
    AppendGraphString(identity, &profile);
  }
  return profile;
#else
  return {};
#endif
}

// Internal bounded prototype: one fixed workspace, immutable initial advice,
// fresh language/flags/environment/filesystem/producer state for every fork.
// The protocol never mixes user stdout with control frames. It does not run a
// seed evaluation or retain its effects. Normal conversion acquires advice.
static bool CapsuleWorkerRead(int fd, void* output, size_t count) {
  char* bytes = static_cast<char*>(output);
  while (count) {
    const ssize_t n = read(fd, bytes, count);
    if (n < 0 && errno == EINTR && !build_signal)
      continue;
    if (n <= 0)
      return false;
    bytes += n;
    count -= n;
  }
  return true;
}
static bool CapsuleWorkerWrite(std::string_view bytes) {
  while (!bytes.empty()) {
    const ssize_t n = write(STDOUT_FILENO, bytes.data(), bytes.size());
    if (n < 0 && errno == EINTR && !build_signal)
      continue;
    if (n <= 0)
      return false;
    bytes.remove_prefix(n);
  }
  return true;
}
static bool CapsuleWorkerFrame(const std::string& bytes) {
  char size[4];
  for (size_t i = 0; i < 4; ++i)
    size[i] = (bytes.size() >> ((3 - i) * 8)) & 255;
  return CapsuleWorkerWrite(std::string_view(size, 4)) &&
         CapsuleWorkerWrite(bytes);
}
static std::shared_ptr<const GenerationAdviceOwner> CapsuleWorkerPinDelta(
    const std::string& advice,
    const std::string& directory,
    std::string_view manifest_identity,
    std::string* payload) {
  // The parent's original advice selection is pinned to the old generation.
  // A fresh selection validates this publication without replacing that lease.
  BuildSession selection;
  g_flags.generate_ninja = true;
  g_flags.graph_capsules = Flags::IncrementalEmission::kReuse;
  g_flags.capsule_full_context = true;
  const std::string name = std::string(Basename(advice));
  if (ReadGenerationAdvicePath(advice) != directory + "/" + name)
    return {};
  const std::string manifest = directory + "/manifest";
  std::string checked;
  GraphCacheIo before, after;
  if (!ReadGraphCache(manifest, &checked, nullptr, &before, 256 * 1024) ||
      before.file_identity != manifest_identity)
    return {};
  const std::string path = directory + "/" + name + ".chunk-paged-worker-delta";
  std::string bytes;
  GraphCacheIo io;
  if (!ReadGraphCache(path, &bytes, nullptr, &io, 2 * 1024 * 1024))
    return {};
  auto owner = PinCommittedGenerationPage(path, io.file_identity);
  if (!owner ||
      !ReadGraphCache(manifest, &checked, nullptr, &after, 256 * 1024) ||
      after.file_identity != manifest_identity)
    return {};
  *payload = std::move(bytes);
  return owner;
}
struct CapsuleWorkerLifecycle {
  CapsuleWorkerLifecycle(uint64_t request, bool reconcile)
      : request(request), parent(getpid()), reconcile(reconcile) {}

  void CaptureSelection(std::string_view directory, std::string_view identity) {
    try {
      publication_directory = directory;
      manifest_identity = identity;
    } catch (const std::bad_alloc&) {
      publication_directory.clear();
      manifest_identity.clear();
    }
  }

  void Append(std::string* response) const {
    const auto number = [](const auto& value) {
      return value ? std::to_string(*value) : std::string();
    };
    std::string info;
    for (const auto& field :
         {std::string("capsule-worker-lifecycle-v1"), std::to_string(request),
          std::to_string(parent),
          std::string(reconcile ? "reconcile" : "update"),
          number(related_update), number(child), number(useful_converter),
          number(child_exit), std::string(publication), publication_directory,
          manifest_identity, std::string(delta_stage), std::string(delta_unit),
          number(delta_count), number(implicit_reconcile_seconds),
          number(monitor_begin_seconds), number(converter_wait_seconds),
          number(parent_followup_seconds), number(reconcile_seconds)})
      AppendGraphString(field, &info);
    AppendGraphString(info, response);
  }

  const uint64_t request;
  const pid_t parent;
  const bool reconcile;
  std::optional<uint64_t> related_update;
  std::optional<pid_t> child, useful_converter;
  std::optional<int> child_exit;
  std::string_view publication = "not-run";
  std::string publication_directory, manifest_identity;
  std::string_view delta_stage = "not-run", delta_unit;
  std::optional<size_t> delta_count;
  std::optional<double> implicit_reconcile_seconds, monitor_begin_seconds,
      converter_wait_seconds, parent_followup_seconds, reconcile_seconds;
};

static void CapsuleWorkerDiagnosticMarker(FILE* channel, char marker) {
  if (!channel)
    return;
  ssize_t written;
  do {
    written = pwrite(fileno(channel), &marker, 1, 0);
  } while (written < 0 && errno == EINTR);
}

// Reconciliation and pre-conversion refusals have no child usage, stdout,
// publication or delta. Keep their field order identical to update replies.
static bool CapsuleWorkerControlFrame(std::string_view base,
                                      uint64_t current,
                                      std::string_view admission,
                                      std::string_view detail,
                                      const CapsuleWorkerLifecycle* trace,
                                      std::string_view error = {}) {
  std::string response;
  AppendGraphString(
      trace ? "capsule-worker-response-v4" : "capsule-worker-response-v3",
      &response);
  AppendGraphString(error.empty() ? "0" : "2", &response);
  for (int i = 0; i < 4; ++i)
    AppendGraphString("0", &response);
  AppendGraphString({}, &response);
  AppendGraphString(error, &response);
  AppendGraphString(base, &response);
  AppendGraphString({}, &response);
  AppendGraphString(std::to_string(current), &response);
  AppendGraphString(admission, &response);
  for (int i = 0; i < 5; ++i)
    AppendGraphString("0", &response);
  AppendGraphString(detail, &response);
  if (trace)
    trace->Append(&response);
  return CapsuleWorkerFrame(response);
}

static std::unique_ptr<FILE, decltype(&fclose)> OpenWorkerChannel(
    bool enabled = true) {
  std::unique_ptr<FILE, decltype(&fclose)> channel(
      enabled ? tmpfile() : nullptr, &fclose);
  if (channel && fcntl(fileno(channel.get()), F_SETFD, FD_CLOEXEC) < 0)
    channel.reset();
  return channel;
}

static int CapsuleWorker(const char* advice, bool allow_ordinary) {
#if !defined(__linux__)
  fprintf(stderr, "capsule worker prototype requires Linux\n");
  return 2;
#endif
  constexpr off_t kOutputLimit = 32 * 1024 * 1024;
  BuildSession parent;
  std::vector<std::string> initial_environment;
  for (char** entry = environ; entry && *entry; ++entry) {
    const std::string value(*entry);
    if (CapsuleWorkerDescriptorBinding(
            std::string_view(value).substr(0, value.find('=')))) {
      fprintf(stderr,
              "capsule worker refuses inherited recipe/descriptor authority\n");
      return 2;
    }
    initial_environment.push_back(value);
  }
  const std::string loader = CapsuleWorkerLoader(initial_environment);
#if defined(__linux__)
  DIR* descriptors = opendir("/proc/self/fd");
  if (!descriptors)
    return 2;
  bool inherited = false;
  while (const dirent* entry = readdir(descriptors)) {
    char* end;
    const long fd = strtol(entry->d_name, &end, 10);
    if (!*end && fd > 2 && fd != dirfd(descriptors))
      inherited = true;
  }
  closedir(descriptors);
  if (inherited) {
    fprintf(stderr, "capsule worker does not forward inherited descriptors\n");
    return 2;
  }
#endif
  for (int sig : {SIGHUP, SIGINT, SIGTERM, SIGCHLD}) {
    struct sigaction disposition;
    if (sigaction(sig, nullptr, &disposition) != 0 ||
        disposition.sa_handler == SIG_IGN) {
      fprintf(stderr, "capsule worker requires ordinary control signals\n");
      return 2;
    }
  }
  g_flags.generate_ninja = true;
  g_flags.graph_capsules = Flags::IncrementalEmission::kReuse;
  g_flags.capsule_full_context = true;
  char cwd[PATH_MAX];
  if (!getcwd(cwd, sizeof(cwd)))
    return 2;
  const std::string workspace(cwd), executable = GetExecutablePath();
  struct stat workspace_owner;
  if (stat(".", &workspace_owner) != 0)
    return 2;
  const std::string binary_identity = GetFileIdentity(executable);
  const double start = GetMonotonicTime();
  std::string ordinary_reason;
  const bool prior_offset_snapshot = g_flags.capsule_offset_snapshot;
  const bool primed = graph_capsule::Store::PrimeResident(
      advice, allow_ordinary ? &ordinary_reason : nullptr);
  if (!primed && !allow_ordinary) {
    fprintf(stderr,
            "no valid capsule advice; run a normal acquisition first\n");
    return 2;
  }
  const bool ordinary = !primed;
  if (ordinary) {
    auto& rejected = graph_capsule::Current();
    const bool had_values = static_cast<bool>(rejected.values);
    rejected.preparation_views.clear();
    rejected.preparation_names.clear();
    rejected.preparation_read_sets.clear();
    rejected.values.reset();
    g_flags.capsule_offset_snapshot = prior_offset_snapshot;
    ReleaseGenerationAdviceSelection();
    // Test-only assertion that a checked outer seed reached the legacy
    // candidate state and that none of that state survives fallback.
    if (getenv("OMKTR_WORKER_TEST_REJECTED_CONTEXT") &&
        (!had_values || rejected.values ||
         !rejected.preparation_views.empty() ||
         !rejected.preparation_names.empty() ||
         !rejected.preparation_read_sets.empty() ||
         g_flags.capsule_offset_snapshot != prior_offset_snapshot))
      return 2;
  }
  struct rusage acquisition_usage;
  if (getrusage(RUSAGE_SELF, &acquisition_usage) != 0 ||
      acquisition_usage.ru_maxrss > 512 * 1024) {
    fprintf(
        stderr,
        "capsule worker acquisition exceeds 512 MiB; use normal conversion\n");
    return 2;
  }
  const std::string process_profile = CapsuleWorkerProcessProfile();
  if (process_profile.empty()) {
    fprintf(stderr, "capsule worker cannot certify its process profile\n");
    return 2;
  }
  InstallBuildSignals(nullptr);
  signal(SIGPIPE, SIG_IGN);
  std::string ready;
  AppendGraphString(
      allow_ordinary ? "capsule-worker-ready-v4" : "capsule-worker-ready-v3",
      &ready);
  AppendGraphString(std::to_string(GetMonotonicTime() - start), &ready);
  AppendGraphString(process_profile, &ready);
  if (allow_ordinary)
    AppendGraphString(ordinary ? ordinary_reason
                      : graph_capsule::Store::ResidentReadOnly()
                          ? "legacy-resident"
                          : "typed-resident",
                      &ready);
  if (!CapsuleWorkerFrame(ready))
    return 2;
  uint64_t resident_revision = 0;
  vpath_graph::Owner vpath_base;
  uint64_t diagnostic_sequence = 0;
  std::optional<uint64_t> last_diagnostic_update;
  const bool test_old_accounting =
      getenv("OMKTR_WORKER_TEST_OLD_OWNER_PRESSURE") != nullptr;
  bool test_old_pressure = test_old_accounting;
  // A resident update can be refused after its child has published a
  // useful graph. Track that selection separately from the resident reader.
  struct Publication {
    std::string directory, identity;
    bool failed = false;
  } accepted, refused;
  bool test_ordinary_precommit_failure =
      getenv("OMKTR_WORKER_TEST_ORDINARY_PRECOMMIT_FAILURE") != nullptr;
  bool reconcile_before_request = false;
  for (;;) {
    unsigned char header[4];
    if (!CapsuleWorkerRead(STDIN_FILENO, header, 4))
      return build_signal ? 128 + build_signal : 0;
    size_t count = 0;
    for (auto byte : header)
      count = (count << 8) | byte;
    if (!count)
      return 0;
    if (count > 2 * 1024 * 1024 ||
        GetFileIdentity(executable) != binary_identity)
      return 2;
    std::string request(count, '\0');
    if (!CapsuleWorkerRead(STDIN_FILENO, request.data(), count))
      return 2;
    std::string_view input(request), schema, directory, args, environment,
        profile, mask, requested_base, execution_status;
    if (!ConsumeGraphStringView(&input, &schema))
      return 2;
    const bool update = schema == "capsule-worker-update-v1" ||
                        schema == "capsule-worker-update-v2";
    const bool reconcile = schema == "capsule-worker-reconcile-v1" ||
                           schema == "capsule-worker-reconcile-v2";
    const bool acquire = schema == "capsule-worker-acquire-v1";
    const bool diagnostic = schema == "capsule-worker-update-v2" ||
                            schema == "capsule-worker-reconcile-v2";
    if ((!update && !reconcile && !acquire &&
         schema != "capsule-worker-request-v2") ||
        !ConsumeGraphStringView(&input, &directory) || directory != workspace ||
        !ConsumeGraphStringView(&input, &args) ||
        !ConsumeGraphStringView(&input, &environment) ||
        !ConsumeGraphStringView(&input, &profile) ||
        profile != process_profile || !ConsumeGraphStringView(&input, &mask) ||
        ((update || reconcile) &&
         !ConsumeGraphStringView(&input, &requested_base)) ||
        (reconcile &&
         (!ConsumeGraphStringView(&input, &execution_status) ||
          (execution_status != "succeeded" && execution_status != "failed" &&
           execution_status != "interrupted" &&
           execution_status != "unknown"))) ||
        !input.empty())
      return 2;
    std::optional<CapsuleWorkerLifecycle> lifecycle;
    if (diagnostic) {
      if (diagnostic_sequence == UINT64_MAX)
        return 2;
      lifecycle.emplace(++diagnostic_sequence, reconcile);
    }
    auto* trace = lifecycle ? &*lifecycle : nullptr;
    auto reject = [&](std::string_view reason) {
      return CapsuleWorkerControlFrame(requested_base, resident_revision,
                                       "refused-before-conversion", reason,
                                       trace, reason);
    };
    if (ordinary && !update && !reconcile)
      return 2;
    if ((update || reconcile) &&
        requested_base != std::to_string(resident_revision)) {
      if (!reject("stale resident generation"))
        return 2;
      continue;
    }
    if (update && resident_revision == UINT64_MAX) {
      if (!reject("resident generation exhausted"))
        return 2;
      continue;
    }
    struct stat current_owner;
    if (!getcwd(cwd, sizeof(cwd)) || workspace != cwd ||
        stat(workspace.c_str(), &current_owner) != 0 ||
        current_owner.st_dev != workspace_owner.st_dev ||
        current_owner.st_ino != workspace_owner.st_ino ||
        CapsuleWorkerProcessProfile() != process_profile) {
      fprintf(stderr,
              "capsule worker workspace/process profile changed; restart\n");
      return 2;
    }
    unsigned long requested_mask = 0;
    for (char digit : mask) {
      if (digit < '0' || digit > '9' || requested_mask > 0777)
        return 2;
      requested_mask = requested_mask * 10 + digit - '0';
    }
    if (requested_mask > 0777 || std::to_string(requested_mask) != mask)
      return 2;
    std::vector<std::string> arguments{executable}, exports;
    while (!args.empty()) {
      std::string arg;
      if (arguments.size() == 1024 || !ConsumeGraphString(&args, &arg) ||
          arg.find('\0') != std::string::npos)
        return 2;
      arguments.push_back(std::move(arg));
    }
    if (arguments.size() < 2 || arguments[1] != "--emit-ninja=.")
      return 2;
    // Fixed workspace; Makefile stdin and -C would conflict with framing and
    // ownership. Other invocation controls and assignments are fresh per fork.
    for (const auto& arg : arguments)
      if (arg == "-C" || HasPrefix(arg, "-C") || arg == "-")
        return 2;
    if ((update || reconcile) &&
        std::any_of(arguments.begin(), arguments.end(), [](const auto& arg) {
          return HasPrefix(arg, "--output-dir") ||
                 HasPrefix(arg, "--ninja-suffix");
        })) {
      if (!reject("custom Ninja output is unsupported"))
        return 2;
      continue;
    }
    std::unordered_set<std::string> names;
    while (!environment.empty()) {
      std::string value;
      if (exports.size() == 4096 || !ConsumeGraphString(&environment, &value) ||
          value.find('\0') != std::string::npos)
        return 2;
      const auto equal = value.find('=');
      if (equal == std::string::npos || !equal ||
          !names.insert(value.substr(0, equal)).second)
        return 2;
      const auto name = std::string_view(value).substr(0, equal);
      if (CapsuleWorkerDescriptorBinding(name) ||
          ((name == "MAKEFLAGS" || name == "MFLAGS") &&
           value.find("--jobserver-auth=") != std::string::npos &&
           value.find("--jobserver-auth=fifo:") == std::string::npos)) {
        fprintf(
            stderr,
            "capsule worker refuses inherited recipe/descriptor authority\n");
        return 2;
      }
      exports.push_back(std::move(value));
    }
    if (CapsuleWorkerLoader(exports) != loader) {
      fprintf(stderr, "capsule worker loader settings changed; restart\n");
      return 2;
    }
    if (update)
      reconcile_before_request = true;
    const bool pending_refusal = !refused.directory.empty();
    if (reconcile ||
        (reconcile_before_request && (!ordinary || pending_refusal))) {
      const double start = trace ? GetMonotonicTime() : 0;
      auto record_elapsed = [&] {
        if (trace) {
          auto& seconds = reconcile ? trace->reconcile_seconds
                                    : trace->implicit_reconcile_seconds;
          seconds = GetMonotonicTime() - start;
        }
      };
      // Hold a refused publication through reconciliation and any explicit
      // acknowledgement. Always release it before forking.
      std::optional<GenerationSelectionFence> selection;
      if (pending_refusal || ordinary) {
        const auto& binding = pending_refusal ? refused : accepted;
        selection.emplace(binding.directory, binding.identity);
        if (!selection->valid()) {
          record_elapsed();
          if (!reject(pending_refusal
                          ? "refused publication no longer current"
                          : "ordinary publication no longer current"))
            return 2;
          continue;
        }
        if (!pending_refusal)
          selection.reset();
      }
      if (!reconcile && pending_refusal &&
          !capsule_admission::WaitAtTestBarrier(
              "OMKTR_WORKER_TEST_RECONCILE_BARRIER"))
        return 2;
      if (!ordinary && !graph_capsule::Store::ReconcileResident())
        return 2;
      if (reconcile) {
        if (trace)
          trace->related_update = last_diagnostic_update;
        record_elapsed();
        if (!CapsuleWorkerControlFrame(
                requested_base, resident_revision,
                ordinary ? "ordinary-reconciled" : "reconciled-unchecked",
                execution_status, trace))
          return 2;
        // Repeated acknowledgements must recheck a failed converter's receipt.
        if (!refused.failed)
          refused = {};
        reconcile_before_request = true;
        continue;
      }
      if (!ordinary)
        refused = {};
      record_elapsed();
    }
    auto output = OpenWorkerChannel();
    auto errors = OpenWorkerChannel();
    if (!output || !errors)
      return 2;
    auto delta = OpenWorkerChannel(update);
    if (update && !delta) {
      if (!reject("private update channel unavailable"))
        return 2;
      continue;
    }
    sigset_t signals, previous;
    sigemptyset(&signals);
    for (int sig : {SIGHUP, SIGINT, SIGTERM})
      sigaddset(&signals, sig);
    if (sigprocmask(SIG_BLOCK, &signals, &previous) != 0)
      return 2;
    if (build_signal)
      return 128 + build_signal;
    fflush(nullptr);
    const double request_start = GetMonotonicTime();
    const pid_t supervisor = getpid();
    auto diagnostic_channel = OpenWorkerChannel(trace != nullptr);
    MonitorAdoptionFence adoption_fence;
    bool monitor_started = false;
    const double monitor_start =
        trace && delta && !ordinary ? GetMonotonicTime() : 0;
    try {
      const char* configured_root = getenv("OMKTR_WORKER_MONITOR_ROOT");
      const std::string monitor_root =
          configured_root && *configured_root ? configured_root : workspace;
      monitor_started = delta && !ordinary &&
                        adoption_fence.Begin({monitor_root}, {"namespace"});
    } catch (const std::exception&) {
      // The optional journal cannot prevent the ordinary validation path.
    }
    if (trace && delta && !ordinary)
      trace->monitor_begin_seconds = GetMonotonicTime() - monitor_start;
    vpath_graph::Owner vpath_draft;
    if (ordinary && delta)
      vpath_draft.Prepare();
    const double converter_start = trace ? GetMonotonicTime() : 0;
    const pid_t child = fork();
    if (child < 0)
      return 2;
    if (!child) {
      adoption_fence.DisownAfterFork();
      setpgid(0, 0);
#ifdef __linux__
      prctl(PR_SET_PDEATHSIG, SIGTERM);
      if (getppid() != supervisor)
        _exit(2);
#endif
      for (int sig : {SIGHUP, SIGINT, SIGTERM, SIGPIPE})
        signal(sig, SIG_DFL);
      sigprocmask(SIG_SETMASK, &previous, nullptr);
      int null = open("/dev/null", O_RDONLY);
      if (null < 0 || dup2(null, STDIN_FILENO) < 0 ||
          dup2(fileno(output.get()), STDOUT_FILENO) < 0 ||
          dup2(fileno(errors.get()), STDERR_FILENO) < 0)
        _exit(2);
      close(null);
      if (clearenv() != 0)
        _exit(2);
      umask(requested_mask);
      for (const auto& value : exports) {
        const auto equal = value.find('=');
        if (setenv(value.substr(0, equal).c_str(), value.c_str() + equal + 1,
                   1))
          _exit(2);
      }
      std::vector<char*> argv;
      for (auto& arg : arguments)
        argv.push_back(arg.data());
      argv.push_back(nullptr);
      int result;
      {
        GenerationPublicationPhase publication_phase =
            GenerationPublicationPhase::kNotAttempted;
        BuildSession fresh;
        graph_capsule::Current().ordinary_worker = ordinary;
        if (vpath_draft.get())
          SessionService<vpath_graph::Request>() = {vpath_base.get(),
                                                    vpath_draft.get()};
        if (acquire)
          graph_capsule::Store::AcquireResident();
        else if (update) {
          if (!ordinary)
            graph_capsule::Store::AcquireResident(requested_base);
          EnableGenerationPublicationReceipt();
        }
        if (diagnostic_channel) {
          // Keep a marker for Main entry if a fatal child exit removes its
          // chance to report the final publication phase.
          ObserveGenerationPublication(&publication_phase);
          CapsuleWorkerDiagnosticMarker(diagnostic_channel.get(), 'm');
        }
        const char* role = update ? "update" : acquire ? "acquire" : "request";
        result =
            RunMain(argv.size() - 1, argv.data(),
                    {role, supervisor, trace ? trace->request : 0, ordinary});
        if (diagnostic_channel) {
          CapsuleWorkerDiagnosticMarker(
              diagnostic_channel.get(),
              publication_phase == GenerationPublicationPhase::kActivated ? 'c'
              : publication_phase == GenerationPublicationPhase::kAttempted
                  ? 'a'
                  : 'n');
        }
        if (!result && delta) {
          try {
            std::string directory, identity;
            if (GenerationPublicationReceipt(&directory, &identity)) {
              std::string completion, monitor_receipt;
              try {
                MonitorChildReceipt observed;
                if (monitor_started &&
                    adoption_fence.CaptureChildAfterReads(&observed))
                  EncodeMonitorChildReceipt(observed, &monitor_receipt);
              } catch (const std::exception&) {
                monitor_receipt.clear();
              }
              AppendGraphString("worker-update-completion-v2", &completion);
              AppendGraphString(directory, &completion);
              AppendGraphString(identity, &completion);
              AppendGraphString(graph_capsule::Current().resident_delta_staged
                                    ? "staged"
                                    : "not-staged",
                                &completion);
              AppendGraphString(monitor_receipt, &completion);
              if (fwrite(completion.data(), 1, completion.size(),
                         delta.get()) != completion.size() ||
                  fflush(delta.get())) {
                ftruncate(fileno(delta.get()), 0);
              } else if (!capsule_admission::WaitAtTestBarrier(
                             "OMKTR_WORKER_TEST_COMPLETION_BARRIER")) {
                _exit(2);
              }
            }
          } catch (const std::exception&) {
            // Delta adoption is optional after the useful graph publication.
            ftruncate(fileno(delta.get()), 0);
          }
        }
      }
      fflush(nullptr);
      _exit(result);
    }
    setpgid(child, child);
    build_child = child;
    last_diagnostic_update.reset();
    sigprocmask(SIG_SETMASK, &previous, nullptr);
    if (build_signal)
      kill(-child, build_signal);
    int status;
    struct rusage usage;
    double cancel_started = 0;
    for (;;) {
      const pid_t waited = wait4(child, &status, WNOHANG, &usage);
      if (waited == child)
        break;
      if (waited < 0 && errno != EINTR)
        return 2;
      struct pollfd control = {STDIN_FILENO, POLLHUP, 0};
      if (poll(&control, 1, 0) < 0 && errno != EINTR)
        build_signal = SIGTERM;
      if (build_signal || (control.revents & (POLLHUP | POLLERR | POLLNVAL))) {
        if (!cancel_started) {
          cancel_started = GetMonotonicTime();
          kill(-child, build_signal ? build_signal : SIGTERM);
        }
        if (GetMonotonicTime() - cancel_started > 2)
          kill(-child, SIGKILL);
      }
      struct stat out_stat, err_stat;
      if (GetMonotonicTime() - request_start > 120 ||
          fstat(fileno(output.get()), &out_stat) != 0 ||
          fstat(fileno(errors.get()), &err_stat) != 0 ||
          out_stat.st_size > kOutputLimit || err_stat.st_size > kOutputLimit)
        kill(-child, SIGKILL);
      struct timespec pause = {0, 1000000};
      nanosleep(&pause, nullptr);
    }
    build_child = 0;
    const int child_exit =
        WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    const bool child_succeeded = WIFEXITED(status) && child_exit == 0;
    const double followup_start = trace ? GetMonotonicTime() : 0;
    if (trace) {
      trace->child = child;
      trace->child_exit = child_exit;
      trace->converter_wait_seconds = followup_start - converter_start;
      trace->publication = "unobserved";
      trace->delta_stage = ordinary ? "inapplicable" : "unobserved";
      char marker;
      if (diagnostic_channel &&
          pread(fileno(diagnostic_channel.get()), &marker, 1, 0) == 1) {
        trace->useful_converter = child;
        if (marker == 'c')
          trace->publication = "activated";
        else if (marker == 'a')
          trace->publication = "failed";
        else if (marker == 'n')
          trace->publication = "not-attempted";
      }
      if (!ordinary && (trace->publication == "failed" ||
                        trace->publication == "not-attempted"))
        trace->delta_stage = "not-run";
    }
    std::string published_generation;
    std::string_view admission = "not-staged";
    std::string admission_detail = ordinary ? "ordinary-no-publication" : "";
    size_t delta_bytes = 0, delta_roots = 0, delta_values = 0, delta_atoms = 0,
           delta_tuples = 0;
    std::optional<GenerationSelectionFence> resident_selection;
    bool scope_publication_unverified = false;
    graph_capsule::TypedRetirementReceipt test_retirement;
    if (delta) {
      try {
        struct stat metadata;
        if (fstat(fileno(delta.get()), &metadata) == 0 &&
            metadata.st_size > 0 && metadata.st_size <= 8192 &&
            !fseek(delta.get(), 0, SEEK_SET)) {
          std::string completion(metadata.st_size, '\0');
          std::string_view input, schema, directory, identity, staged,
              monitor_receipt;
          if (fread(completion.data(), 1, completion.size(), delta.get()) ==
              completion.size()) {
            input = completion;
            if (ConsumeGraphStringView(&input, &schema) &&
                schema == "worker-update-completion-v2" &&
                ConsumeGraphStringView(&input, &directory) &&
                ConsumeGraphStringView(&input, &identity) &&
                ConsumeGraphStringView(&input, &staged) &&
                (staged == "staged" || staged == "not-staged") &&
                ConsumeGraphStringView(&input, &monitor_receipt) &&
                input.empty()) {
              if (trace && !ordinary)
                trace->delta_stage =
                    staged == "staged" ? "staged" : "not-staged";
              bool monitor_ok = !monitor_started;
              bool facts_unchecked = true;
              if (monitor_started) {
                try {
                  MonitorChildReceipt observed;
                  MonitorAdoptionResult interval;
                  // The graph completion was decoded even if the journal
                  // receipt is unavailable and reconciliation must fall back.
                  monitor_ok =
                      child_succeeded &&
                      capsule_admission::WaitAtTestBarrier(
                          "OMKTR_WORKER_TEST_RECEIPT_BARRIER") &&
                      DecodeMonitorChildReceipt(monitor_receipt, &observed) &&
                      adoption_fence.FinishAfterChild(observed, {}, false,
                                                      &interval) &&
                      interval.ordinary_validation_required;
                } catch (const std::exception&) {
                  monitor_ok = false;
                }
                // This invalidates the complete resident fact ledger, covering
                // both event batches even if transport or coverage failed.
                facts_unchecked = graph_capsule::Store::ReconcileResident();
              }
              admission_detail = "receipt";
              GenerationReader current;
              std::string manifest;
              GraphCacheIo manifest_io;
              if (current.valid() && current.directory() == directory &&
                  ReadGraphCache(current.directory() + "/manifest", &manifest,
                                 nullptr, &manifest_io, 256 * 1024) &&
                  manifest_io.file_identity == identity) {
                published_generation = current.directory();
                if (trace)
                  trace->CaptureSelection(published_generation, identity);
                admission_detail =
                    staged == "staged" ? "strict-pin" : "stage-refused";
                if (!child_succeeded) {
                  admission = "refused";
                  // Completion can identify a usable graph, but a failed
                  // converter cannot authorize resident state or freshness.
                  GenerationSelectionFence selection(published_generation,
                                                     identity);
                  if (selection.valid()) {
                    refused = {published_generation, std::string(identity),
                               true};
                    admission_detail = "conversion-exit-after-publication";
                  } else {
                    published_generation.clear();
                    if (trace)
                      trace->CaptureSelection({}, {});
                    admission_detail = "current-selection-refused";
                  }
                } else if (ordinary) {
                  GenerationSelectionFence selection(published_generation,
                                                     identity);
                  if (staged == "not-staged" && selection.valid()) {
                    std::string detail = "ordinary-no-resident-reseed-required";
                    if (test_ordinary_precommit_failure) {
                      test_ordinary_precommit_failure = false;
                      throw std::bad_alloc();
                    }
                    accepted = {published_generation, std::string(identity)};
                    refused = {};
                    vpath_base.Commit(vpath_draft);
                    admission = "ordinary";
                    admission_detail.swap(detail);
                    ++resident_revision;
                  } else {
                    published_generation.clear();
                    admission = "refused";
                    admission_detail = "ordinary-publication-not-current";
                  }
                } else {
                  if (staged == "staged")
                    admission = "refused";
                  capsule_worker_delta::Delta decoded;
                  std::string payload;
                  auto owner =
                      staged == "staged" && facts_unchecked
                          ? CapsuleWorkerPinDelta(advice, current.directory(),
                                                  identity, &payload)
                          : nullptr;
                  if (owner && !payload.empty() &&
                      capsule_worker_delta::Decode(payload, &decoded) &&
                      decoded.base == requested_base &&
                      decoded.published == directory &&
                      decoded.manifest_identity == "pending") {
                    admission_detail = "decoded";
                    delta_bytes = payload.size();
                    delta_roots = decoded.roots.size();
                    delta_values = decoded.values.size();
                    delta_atoms = decoded.atoms.size();
                    delta_tuples = decoded.tuples.size();
                    if (trace && decoded.typed_target.empty()) {
                      trace->delta_unit = "legacy-staged-roots";
                      trace->delta_count = delta_roots;
                    }
                    admission = "refused";
                    const bool post_pin = capsule_admission::WaitAtTestBarrier(
                        "OMKTR_WORKER_TEST_PIN_BARRIER");
                    resident_selection.emplace(published_generation, identity);
                    if (!post_pin || !resident_selection->valid()) {
                      admission_detail = "current-selection-refused";
                    } else if (!decoded.typed_target.empty()) {
                      // Reserve diagnostics before changing the resident owner.
                      std::string adopted_detail = "typed-owner-adopted";
                      std::string unchanged_detail = "typed-owner-current";
                      std::shared_ptr<
                          capsule_arena::ComponentSnapshot::Reservation>
                          test_pressure;
                      if (test_old_pressure)
                        test_pressure =
                            graph_capsule::OldOwnerBudget()->Reserve(
                                capsule_admission::kOldOwnerLimit);
                      const auto changed =
                          graph_capsule::Store::AdoptTypedResidentDelta(
                              requested_base, payload, identity, owner,
                              test_old_accounting ? &test_retirement : nullptr);
                      if (test_pressure && !changed)
                        test_old_pressure = false;
                      test_pressure.reset();
                      if (changed) {
                        if (trace) {
                          trace->delta_unit = "typed-dirty-pages";
                          trace->delta_count = *changed;
                        }
                        admission = *changed ? "adopted" : "unchanged";
                        admission_detail.swap(*changed ? adopted_detail
                                                       : unchanged_detail);
                        if (*changed) {
                          ++resident_revision;
                          delta_roots = *changed;
                        }
                      } else {
                        admission_detail = "typed-owner-refused";
                      }
                    } else if (graph_capsule::Store::AdoptResidentDelta(
                                   requested_base, payload, std::move(owner),
                                   &admission_detail)) {
                      ++resident_revision;
                      admission = "adopted";
                    } else if (allow_ordinary &&
                               admission_detail == "atom-scope-unsupported") {
                      // Keep the old reader. Only the current child publication
                      // is usable, and reconciliation must check it again.
                      scope_publication_unverified = true;
                      refused = {published_generation, std::string(identity)};
                      scope_publication_unverified = false;
                      if (trace) {
                        try {
                          admission_detail += ":publication-verified";
                        } catch (const std::bad_alloc&) {
                          // Telemetry is optional; authority is already pinned.
                        }
                      }
                    }
                  }
                  if (monitor_started) {
                    try {
                      admission_detail += monitor_ok ? ":monitor-ordinary"
                                                     : ":monitor-fallback";
                    } catch (const std::exception&) {
                      // Diagnostics cannot undo a committed resident update.
                    }
                  }
                }
              }
            }
          }
        }
      } catch (const std::exception&) {
        // No optional admission failure may undo a published graph.
        admission = "refused";
        if (!child_succeeded) {
          published_generation.clear();
          if (trace)
            trace->CaptureSelection({}, {});
          admission_detail = "current-selection-refused";
        } else if (ordinary) {
          published_generation.clear();
          admission_detail = "ordinary-publication-not-accepted";
        }
      }
      delta.reset();
    }
    if (scope_publication_unverified) {
      published_generation.clear();
      if (trace)
        trace->CaptureSelection({}, {});
      admission_detail = "atom-scope-unsupported:publication-refused";
    }
    if (refused.directory.empty())
      resident_selection.reset();
    if (test_old_accounting) {
      try {
        admission_detail +=
            ":test-old-owner-bytes=" +
            std::to_string(graph_capsule::OldOwnerBudget()->retained_bytes());
        admission_detail +=
            ":test-retired-pages=" + std::to_string(test_retirement.pages) +
            ":test-retired-bytes=" + std::to_string(test_retirement.bytes);
      } catch (const std::exception&) {
        // Test diagnostics cannot undo a resident update.
      }
    }
    if (trace) {
      trace->parent_followup_seconds = GetMonotonicTime() - followup_start;
      if (!published_generation.empty() && !trace->manifest_identity.empty())
        last_diagnostic_update = trace->request;
    }
    std::string response;
    for (const auto& value :
         {std::string(trace    ? "capsule-worker-response-v4"
                      : update ? "capsule-worker-response-v3"
                               : "capsule-worker-response-v1"),
          std::to_string(child_exit),
          std::to_string(GetMonotonicTime() - request_start),
          std::to_string(usage.ru_utime.tv_sec + usage.ru_utime.tv_usec / 1e6),
          std::to_string(usage.ru_stime.tv_sec + usage.ru_stime.tv_usec / 1e6),
          std::to_string(usage.ru_maxrss)})
      AppendGraphString(value, &response);
    for (FILE* stream : {output.get(), errors.get()}) {
      struct stat metadata;
      if (fstat(fileno(stream), &metadata) != 0 || metadata.st_size < 0 ||
          metadata.st_size > kOutputLimit || fseek(stream, 0, SEEK_SET))
        return 2;
      std::string bytes(metadata.st_size, '\0');
      if (fread(bytes.data(), 1, bytes.size(), stream) != bytes.size())
        return 2;
      AppendGraphString(bytes, &response);
    }
    if (update) {
      AppendGraphString(requested_base, &response);
      AppendGraphString(published_generation, &response);
      AppendGraphString(std::to_string(resident_revision), &response);
      AppendGraphString(admission, &response);
      for (size_t count :
           {delta_bytes, delta_roots, delta_values, delta_atoms, delta_tuples})
        AppendGraphString(std::to_string(count), &response);
      AppendGraphString(admission_detail, &response);
    }
    if (trace)
      trace->Append(&response);
    if (!CapsuleWorkerFrame(response))
      return 2;
    if (build_signal)
      return 128 + build_signal;
  }
}

int main(int argc, char* argv[]) {
  if (argc == 3 && !strcmp(argv[1], "--internal-capsule-worker"))
    return CapsuleWorker(argv[2], false);
  if (argc == 3 && !strcmp(argv[1], "--internal-capsule-worker-auto"))
    return CapsuleWorker(argv[2], true);
  BuildSession session;
  const int status = RunMain(argc, argv);
  // Keep inspection, helper and standalone generation status protocols.
  // Ordinary Make failures are 2, reserving 1 for pending query work.
  if (g_flags.build_request && status == 1 && !g_flags.is_question &&
      !g_flags.explain && !g_flags.list_targets && !g_flags.compdb &&
      !g_flags.check_deps &&
      (!g_flags.generate_ninja || g_flags.pinned_recipe_dispatch)) {
    if (g_flags.ShuffleEnabled())
      fprintf(stderr, "omktr: reproduce with --shuffle=%s\n",
              g_flags.shuffle.c_str());
    return 2;
  }
  return status;
}
