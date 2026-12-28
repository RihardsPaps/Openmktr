// FORK MODIFICATION NOTICE (2026)
// Use mode-specific features for command-line inspection.
// Distinguish explicit MAKEFLAGS from synthesized jobserver options.
// Reject query and touch requests during standalone graph export.
// Unify command parsing, automatic jobs and cache policy.
// Group help by build mode and share option parsing with MAKEFLAGS.
// Select quota-aware jobs, parse shuffle and expose compatibility checks.
// Expose timestamp adoption for trusted prebuilt outputs.
// Keep goal spellings intact until rule path normalization at interning.
// Expose opt-in Perfetto build timeline output.
// Parse inspection policies and familiar trace and timestamp options.
// Normalize shell and immediate command-line assignments.
// Parse GNU command aliases, inherited switches and CPU quotas.
// Track individual graph switches independently of default behavior.
// Default to the available CPUs while preserving inherited job limits.
// Delay target interning until a Makefile needs evaluation.
// Share inherited and explicit options without changing recursive transport.
// Resolve command-line precedence once and retain ordered export names.
// Expose and version default-off generation-owned Ninja emission shards.
// Enable strict journal monitoring with ordinary validation fallback.
// Enable explicit resident delta refresh for checked arena snapshots.
// Refuse unfinished arena mechanisms when capsules are active.
// Namespace and transport independently controlled arena mechanisms.
// Version precise recipe identity families and explicit native offset
// snapshots. Add opt-in canonical full-context recipe identities. Add checked
// terminal graph capsules and direct Ninja consumer reuse. Transport
// default-off resolved subgraph controls and schema identity. Control text
// statistics independently from structured JSON collection. Keep emission and
// recipe preparation explicit in transport and identity. Keep certified
// selection reuse default-off with explicit recursive transport. Own invocation
// state and publish coherent generations with typed freshness. Keep build-only
// pinned recipe dispatch outside recursive option transport. Validate and
// propagate depfile inference ablations through recursive builds. Exclude
// structured timing diagnostics from propagated build options. Control
// pattern-variable indexing independently of evaluation memoization. Preserve
// inherited FIFO authentication without treating it as an explicit -j. Add
// configurable Ninja graph optimizations and content-preserving output
// generation. Changed by the Openmktr fork, maintained by Rihards Paps and
// Haralds Paps.
// Carry effective graph controls through opaque recursive invocations.
// Changed build execution, evaluation, or portability for this fork.
// Validate recursive reuse, regeneration inputs, and shared recipe budgets.
// Parse explanation and strict compatibility options.
// Parse and validate Make-compatible load-average limits.
// Honor recursive MAKEFLAGS job counts over the KATI_JOBS fallback.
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

#include "flags.h"
#include "fileutil.h"
#include "json_string.h"
#include "session.h"

#include <fcntl.h>
#include <limits.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <random>
#include <unordered_map>

#include "log.h"
#include "stringprintf.h"
#include "strutil.h"
#include "version.h"

Flags& SessionFlags() {
  return SessionService<Flags>();
}

// The order of disabled features and of reuse modes is part of the transport.
static constexpr std::string_view kGraphFeatures[] = {"resolution",
                                                      "evaluation",
                                                      "pattern_index",
                                                      "includes",
                                                      "recursive",
                                                      "compact",
                                                      "monitor",
                                                      "depfiles",
                                                      "statement_replay",
                                                      "pinned_recipes",
                                                      "incremental_emission",
                                                      "recipe_preparation",
                                                      "selection_queries",
                                                      "resolved_subgraphs",
                                                      "graph_capsules"};

static bool IsGraphOptimizationFeature(std::string_view feature) {
  return std::find(std::begin(kGraphFeatures), std::end(kGraphFeatures),
                   feature) != std::end(kGraphFeatures);
}

using Mode = Flags::IncrementalEmission;
struct ReuseOption {
  std::string_view option;
  std::string_view transport;
  Mode Flags::* field;
  const char* error;
};

static constexpr ReuseOption kReuseOptions[] = {
    {"--internal-graph-capsules=", "capsule=", &Flags::graph_capsules,
     "Invalid graph capsule mode"},
    {"--internal-resolved-subgraphs=", "resolved=", &Flags::resolved_subgraphs,
     "invalid resolved subgraphs mode"},
    {"--internal-incremental-emission=", "emission=",
     &Flags::incremental_emission, "Invalid incremental emission mode"},
    {"--internal-recipe-preparation=", "preparation=",
     &Flags::recipe_preparation, "Invalid recipe preparation mode"},
    {"--internal-selection-queries=", "selection=", &Flags::selection_queries,
     "Invalid selection query mode"}};

static bool SetGraphProfile(std::string_view value, Flags* flags) {
  if (value == "off")
    flags->graph_optimizations = Flags::GraphOptimizations::kOff;
  else if (value == "default")
    flags->graph_optimizations = Flags::GraphOptimizations::kDefault;
  else
    return false;
  return true;
}

static bool ParseReuseOption(std::string_view arg,
                             Flags* flags,
                             bool inherited) {
  for (const auto& option : kReuseOptions) {
    auto prefix = inherited ? option.transport : option.option;
    if (!HasPrefix(arg, prefix))
      continue;
    auto value = arg.substr(prefix.size());
    if (value == "shadow")
      flags->*option.field = Mode::kShadow;
    else if (value == "reuse")
      flags->*option.field = Mode::kReuse;
    else if (inherited)
      return false;
    else if (value == "off")
      flags->*option.field = Mode::kOff;
    else
      ERROR("%s: %.*s", option.error, SPF(arg));
    return true;
  }
  return false;
}

static bool HasFeature(const std::vector<std::string>& names,
                       std::string_view feature) {
  return std::find(names.begin(), names.end(), feature) != names.end();
}

static bool OptInFeature(std::string_view feature) {
  return feature == "recursive" || feature == "statement_replay" ||
         feature == "pinned_recipes";
}

// A command-line switch can override an inherited choice. Keep at most one
// entry per feature so the transport and cache identity stay deterministic.
static bool SetGraphFeature(Flags* flags, std::string_view feature, bool on) {
  if (!IsGraphOptimizationFeature(feature))
    return false;
  if (on) {
    if (feature == "incremental_emission" || feature == "recipe_preparation" ||
        feature == "selection_queries" || feature == "resolved_subgraphs" ||
        feature == "graph_capsules")
      return false;
  }
  auto& remove = on ? flags->disabled_graph_optimizations
                    : flags->enabled_graph_optimizations;
  remove.erase(std::remove(remove.begin(), remove.end(), feature),
               remove.end());
  auto& add = on ? flags->enabled_graph_optimizations
                 : flags->disabled_graph_optimizations;
  if ((!on || OptInFeature(feature)) && !HasFeature(add, feature))
    add.emplace_back(feature);
  return true;
}

static bool ReadInheritedGraphOptimizations(const char* value, Flags* flags) {
  std::string_view settings(value);
  if (settings.size() > 1024 || !HasPrefix(settings, "v1:"))
    return false;
  settings.remove_prefix(3);
  size_t separator = settings.find(':');
  if (!SetGraphProfile(settings.substr(0, separator), flags))
    return false;
  while (separator != std::string_view::npos) {
    settings.remove_prefix(separator + 1);
    separator = settings.find(':');
    const std::string_view feature = settings.substr(0, separator);
    if (feature == "capsule_recipe=full") {
      flags->capsule_full_context = true;
      continue;
    }
    if (feature == "capsule_snapshot=offset") {
      flags->capsule_offset_snapshot = true;
      continue;
    }
    if (feature == "capsule_snapshot=arena") {
      flags->capsule_arena_snapshot = true;
      continue;
    }
    if (feature == "capsule_engine=arena") {
      flags->capsule_engine = Flags::CapsuleEngine::kArena;
      continue;
    }
    if (feature == "capsule_validation=journal" ||
        feature == "capsule_validation=closed-world") {
      flags->capsule_validation = feature == "capsule_validation=journal"
                                      ? Flags::CapsuleValidation::kJournal
                                      : Flags::CapsuleValidation::kClosedWorld;
      continue;
    }
    if (feature == "capsule_refresh=delta") {
      flags->capsule_refresh = Flags::CapsuleRefresh::kDelta;
      continue;
    }
    if (feature == "capsule_admission=auto") {
      flags->capsule_admission = Flags::CapsuleAdmission::kAuto;
      continue;
    }
    if (HasPrefix(feature, "+")) {
      if (!SetGraphFeature(flags, feature.substr(1), true))
        return false;
    } else if (!SetGraphFeature(flags, feature, false) &&
               !ParseReuseOption(feature, flags, true))
      return false;
  }
  return true;
}

std::string Flags::GraphOptimizationTransport(
    bool include_capsule_admission_mode) const {
  std::string result =
      graph_optimizations == GraphOptimizations::kOff ? "v1:off" : "v1:default";
  for (auto feature : kGraphFeatures) {
    if (HasFeature(disabled_graph_optimizations, feature)) {
      result += ':';
      result += feature;
    } else if (HasFeature(enabled_graph_optimizations, feature)) {
      result += ":+";
      result += feature;
    }
  }
  if (capsule_full_context)
    result += ":capsule_recipe=full";
  if (capsule_offset_snapshot)
    result += ":capsule_snapshot=offset";
  if (capsule_arena_snapshot)
    result += ":capsule_snapshot=arena";
  if (capsule_engine == CapsuleEngine::kArena)
    result += ":capsule_engine=arena";
  if (capsule_validation != CapsuleValidation::kScan)
    result += capsule_validation == CapsuleValidation::kJournal
                  ? ":capsule_validation=journal"
                  : ":capsule_validation=closed-world";
  if (capsule_refresh == CapsuleRefresh::kDelta)
    result += ":capsule_refresh=delta";
  if (include_capsule_admission_mode &&
      capsule_admission == CapsuleAdmission::kAuto)
    result += ":capsule_admission=auto";
  for (const auto& option : kReuseOptions) {
    const auto mode = this->*option.field;
    if (mode == Mode::kOff)
      continue;
    result += ':';
    result += option.transport;
    result += mode == Mode::kShadow ? "shadow" : "reuse";
  }
  return result;
}

bool Flags::GraphOptimizationEnabled(std::string_view feature) const {
  if (graph_optimizations == GraphOptimizations::kOff ||
      HasFeature(disabled_graph_optimizations, feature))
    return false;
  if (feature == "graph_capsules")
    return graph_capsules != IncrementalEmission::kOff;
  if (feature == "resolved_subgraphs")
    return resolved_subgraphs != IncrementalEmission::kOff;
  if (feature == "incremental_emission")
    return incremental_emission != IncrementalEmission::kOff;
  if (feature == "recipe_preparation")
    return recipe_preparation != IncrementalEmission::kOff;
  if (feature == "selection_queries")
    return selection_queries != SelectionQueries::kOff;
  if (!IsGraphOptimizationFeature(feature))
    return false;
  return !OptInFeature(feature) ||
         HasFeature(enabled_graph_optimizations, feature);
}

bool Flags::AdaptiveRecursiveImport() const {
  return graph_optimizations == GraphOptimizations::kDefault &&
         !HasFeature(disabled_graph_optimizations, "recursive") &&
         !HasFeature(enabled_graph_optimizations, "recursive");
}

std::string Flags::GraphOptimizationIdentity(
    bool include_capsule_admission_mode) const {
  std::string result = "graph-v1";
  if (adopt_current)
    result += " adopt-current";
  if (emission_shards)
    result += " emission_shards=force-v2";
  if (ArenaCapsules()) {
    result += " capsule_engine=arena-v1";
    result += capsule_validation == CapsuleValidation::kScan
                  ? " validation=scan"
              : capsule_validation == CapsuleValidation::kJournal
                  ? " validation=journal"
                  : " validation=closed-world-assumption-v1";
    result += capsule_refresh == CapsuleRefresh::kDelta ? " refresh=delta-v1"
                                                        : " refresh=restart";
    if (include_capsule_admission_mode)
      result += capsule_admission == CapsuleAdmission::kAuto
                    ? " admission=auto-v1"
                    : " admission=forced";
    if (capsule_arena_snapshot)
      result += " snapshot=arena-v1";
  }
  if (GraphOptimizationEnabled("graph_capsules") && capsule_full_context)
    result += " capsule_recipe=projection-v8";
  if (GraphOptimizationEnabled("graph_capsules") && capsule_offset_snapshot)
    result += " capsule_snapshot=offset-v1";
  if (GraphOptimizationEnabled("graph_capsules"))
    result += graph_capsules == IncrementalEmission::kShadow
                  ? " capsule=shadow-v1"
                  : " capsule=reuse-v1";
  if (GraphOptimizationEnabled("resolved_subgraphs"))
    result += resolved_subgraphs == IncrementalEmission::kShadow
                  ? " resolved=shadow-v1"
                  : " resolved=reuse-v1";
  for (const char* feature : {"evaluation", "includes", "recursive", "compact",
                              "monitor", "depfiles"}) {
    result += ' ';
    result += feature;
    result += GraphOptimizationEnabled(feature) ? "=1" : "=0";
  }
  result +=
      GraphOptimizationEnabled("statement_replay") ? " full=1" : " full=0";
  result += GraphOptimizationEnabled("pinned_recipes") ? " pinned_recipes=1"
                                                       : " pinned_recipes=0";
  result += AdaptiveRecursiveImport() ? " adaptive_recursive=1"
                                      : " adaptive_recursive=0";
  result += GraphOptimizationEnabled("pattern_index") ? " pattern_index=1"
                                                      : " pattern_index=0";
  result += GraphOptimizationEnabled("resolution") ? " resolution=1"
                                                   : " resolution=0";
  result += " emission=";
  result += !GraphOptimizationEnabled("incremental_emission")      ? "off"
            : incremental_emission == IncrementalEmission::kShadow ? "shadow"
                                                                   : "reuse";
  // Preserve ordinary feature identities while the experiment is disabled.
  if (GraphOptimizationEnabled("selection_queries"))
    result += selection_queries == SelectionQueries::kShadow
                  ? " selection=shadow-v1"
                  : " selection=reuse-v1";
  result += " recipe_preparation=";
  result += !GraphOptimizationEnabled("recipe_preparation")      ? "off"
            : recipe_preparation == IncrementalEmission::kShadow ? "shadow"
                                                                 : "reuse";
  if (GraphOptimizationEnabled("graph_capsules"))
    result += graph_capsules == IncrementalEmission::kShadow
                  ? " capsules=shadow-v1"
                  : " capsules=reuse-v1";
  return result;
}

// Unlike WordScanner, MAKEFLAGS preserves escaped whitespace and backslashes.
std::vector<std::string> SplitMakeFlags(std::string_view flags) {
  std::vector<std::string> words;
  std::string word;
  for (size_t i = 0; i < flags.size(); ++i) {
    if (isspace(static_cast<unsigned char>(flags[i]))) {
      if (!word.empty()) {
        words.push_back(std::move(word));
        word.clear();
      }
    } else {
      if (flags[i] == '\\' && i + 1 < flags.size())
        ++i;
      word += flags[i];
    }
  }
  if (!word.empty())
    words.push_back(std::move(word));
  return words;
}

static std::string_view StripAssignmentOperator(std::string_view name) {
  if (!name.empty() && name.back() == ':') {
    for (int i = 0; i < 3 && !name.empty() && name.back() == ':'; ++i)
      name.remove_suffix(1);
  } else if (!name.empty() &&
             (name.back() == '!' || name.back() == '+' || name.back() == '?')) {
    name.remove_suffix(1);
  }
  return name;
}

std::string_view CommandLineVariableName(std::string_view assignment) {
  return TrimSpace(
      StripAssignmentOperator(assignment.substr(0, assignment.find('='))));
}

void Flags::ChangeDirectories() const {
  for (const char* directory : working_dirs)
    if (chdir(directory) != 0)
      ERROR("*** %s: %s", directory, strerror(errno));
}

static Flags::OutputSync ParseOutputSync(std::string_view value) {
  if (value.empty() || value == "target")
    return Flags::OutputSync::kTarget;
  if (value == "line")
    return Flags::OutputSync::kLine;
  if (value == "none")
    return Flags::OutputSync::kNone;
  if (value == "recurse")
    return Flags::OutputSync::kRecurse;
  ERROR("Invalid --output-sync mode: %.*s", static_cast<int>(value.size()),
        value.data());
  return Flags::OutputSync::kTarget;
}

double ParseLoadLimit(const char* value) {
  char* end = nullptr;
  errno = 0;
  const double limit = strtod(value, &end);
  if (value == end || *end != '\0' || (errno == ERANGE && limit == 0) ||
      !std::isfinite(limit) || limit < 0)
    ERROR("Invalid load-average limit: %s", value);
  return limit;
}

// Long options have optional values only after '='. A short -l may consume a
// following number, but must leave a following target/option untouched.
static bool ParseLoadOption(std::string_view arg,
                            const char* next,
                            bool* consume_next,
                            double* limit) {
  *consume_next = false;
  if (arg == "-l" || arg == "--load-average" || arg == "--max-load") {
    *limit = -1;
    if (arg == "-l" && next &&
        (isdigit(static_cast<unsigned char>(next[0])) || next[0] == '.')) {
      *limit = ParseLoadLimit(next);
      *consume_next = true;
    }
    return true;
  }
  for (std::string_view prefix : {"--load-average=", "--max-load=", "-l"}) {
    if (HasPrefix(arg, prefix)) {
      const std::string value(arg.substr(prefix.size()));
      *limit = ParseLoadLimit(value.c_str());
      return true;
    }
  }
  return false;
}

std::string Flags::LoadLimitOption() const {
  return load_limit < 0 ? "-l" : StringPrintf("-l%.17g", load_limit);
}

// The affinity mask includes CPUs sharing a single cgroup budget. Consider
// visible parent limits too. A cgroup namespace may expose only its own root.
static int DefaultJobs(int cpus) {
#ifdef __linux__
  // These are short kernel-generated records. Avoid allocating stdio
  // streams and formatted-input buffers on every incremental invocation.
  auto read_record = [](const char* path, char* buffer, size_t capacity) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
      return false;
    const ssize_t length = HANDLE_EINTR(read(fd, buffer, capacity - 1));
    close(fd);
    if (length <= 0)
      return false;
    buffer[length] = '\0';
    return true;
  };
  auto limit = [&](const std::string& path, bool unified) {
    char value[96];
    if (!read_record(
            (path + (unified ? "/cpu.max" : "/cpu.cfs_quota_us")).c_str(),
            value, sizeof(value)) ||
        value[0] == 'm')
      return;
    char* next;
    long long quota = strtoll(value, &next, 10);
    if (quota <= 0)
      return;
    if (!unified) {
      if (!read_record((path + "/cpu.cfs_period_us").c_str(), value,
                       sizeof(value)))
        return;
      next = value;
    }
    const long long period = strtoll(next, nullptr, 10);
    if (period > 0)
      cpus = std::min<long long>(cpus, 1 + (quota - 1) / period);
  };
  if (cpus > 1) {
    char groups[8192];
    bool found = false;
    if (read_record("/proc/self/cgroup", groups, sizeof(groups))) {
      char* cursor = nullptr;
      for (char* line = strtok_r(groups, "\n", &cursor); line;
           line = strtok_r(nullptr, "\n", &cursor)) {
        char* controllers = strchr(line, ':');
        if (!controllers)
          continue;
        char* name = strchr(++controllers, ':');
        if (!name)
          continue;
        *name++ = '\0';
        bool unified = !*controllers;
        if (!unified && ("," + std::string(controllers) + ",").find(",cpu,") ==
                            std::string::npos)
          continue;
        found = true;
        const std::string root = unified ? "/sys/fs/cgroup"
                                 : access("/sys/fs/cgroup/cpu", F_OK) == 0
                                     ? "/sys/fs/cgroup/cpu"
                                     : "/sys/fs/cgroup/cpu,cpuacct";
        std::string suffix(name);
        if (suffix.empty() || suffix[0] != '/' ||
            suffix.find("..") != std::string::npos)
          suffix.clear();
        while (suffix.size() > 1 && cpus > 1) {
          limit(root + suffix, unified);
          suffix.resize(suffix.rfind('/'));
        }
        limit(root, unified);
      }
    }
    if (!found)
      limit("/sys/fs/cgroup", true);
  }
#endif
  return std::max(1, cpus);
}

bool Flags::MatchesFile(Symbol path, const std::vector<std::string>& files) {
  if (files.empty())
    return false;
  std::string name = path.str();
  NormalizeMakePath(&name);
  return std::find(files.begin(), files.end(), name) != files.end();
}

static void PrintHelp(const Flags& flags) {
  const bool managed = flags.managed_arg != 0;
  const bool direct = !flags.generate_ninja;
  printf("Usage: omktr %s[OPTIONS] [NAME=VALUE] [TARGET ...]\n",
         direct    ? ""
         : managed ? "--ninja "
                   : "--emit-ninja=DIR ");
  if (direct)
    puts(
        "Build Makefile targets with automatic parallelism and validated "
        "reuse.\n"
        "Every goal is literal. For example, omktr build runs the target named "
        "build.");
  else if (managed)
    puts("Validate the graph in .openmktr/ninja and run Ninja 1.13.2+.");
  else
    puts(
        "Export a graph and launcher. Run sh DIR/ninja.sh from this "
        "directory.");

  puts(R"(
Build options
  -C, --directory DIR     Change directory before reading Makefiles
  -f, --file FILE         Read a specific Makefile
  -j, --jobs N            Limit parallel jobs
  -l, --load-average N    Limit load when starting jobs
  -B, --always-make       Force a rebuild
  -k, --keep-going        Continue independent work after errors
  -i, --ignore-errors     Run recipes and ignore failures
  -s, --silent            Suppress command echo
  -O[MODE]                Synchronize output
  -rR                     Disable built-in rules and variables
  --strict-compat         Reject known incompatible Make constructs
  --no-cache              Bypass saved build decisions for this run)");
  if (direct) {
    puts(
        R"(  -n, --dry-run           Preview recipes. Recursive and + commands can run
  -q, --question          Check freshness (0 current, 1 pending, 2 error)
  -t, --touch             Touch outputs instead of running ordinary recipes
  --shuffle[=ORDER]       Vary execution order (random, reverse, seed, none)
  --jobserver-style=TYPE  Share a job limit through a fifo or pipe)");
  } else if (managed) {
    puts("  -n, --dry-run           Preview Ninja commands");
  }

  puts(R"(
Inspect a project
  --targets               List explicit and phony targets
  --describe [--public]   Show target descriptions
  --why TARGET            Explain dependencies and freshness)");
  if (direct)
    puts(
        "  --check-compat          Check which build modes suit these targets");
  puts(R"(  --check-deps            Audit compiler dependencies
  --json                  Request machine-readable inspection results
  --compdb[=PATH]         Export compiler commands)");

  if (direct)
    puts(R"(  --cache-info            Show local cache usage
  --cache-clear           Remove disposable cache records)");
  else {
    if (managed)
      puts("\n  --output-dir DIR        Choose the managed graph directory");
    puts(R"(  --regen-debug           Explain graph regeneration
  --adopt-current         Trust prebuilt outputs by timestamp on first use)");
  }
  puts(R"(
Diagnostics
  --trace                 Show build decisions
  --profile               Report phase timings and effective jobs
  --timeline=PATH         Save a Perfetto timeline
  --features-json         Show Make features and mode limitations
  -v, --version           Show version information (--version-json for scripts))");
  if (direct)
    puts(R"(
Integrations
  --ninja                 Generate or reuse a graph and run Ninja
  --emit-ninja=DIR        Export a standalone Ninja graph and launcher
  --workspace --help      Manage reusable builds
  --monitor start|status|stop
  --write-if-changed FILE -- COMMAND [ARG ...]
  --compare --help        Compare with an external GNU Make
  --completion=fish|zsh   Print shell completion definitions)");
#ifdef OMKTR_PORTAGE
  if (direct)
    puts("  --portage --help        Configure Gentoo package builds");
#endif
}

std::vector<std::string_view> Flags::Parse(int argc, char** argv) {
  std::vector<std::string_view> goals;
  bool valid_graph_transport = true;
  if (const char* inherited = getenv("KATI_GRAPH_SETTINGS")) {
    valid_graph_transport = ReadInheritedGraphOptimizations(inherited, this);
    if (!valid_graph_transport) {
      graph_optimizations = GraphOptimizations::kOff;
      enabled_graph_optimizations.clear();
      disabled_graph_optimizations.clear();
      for (const auto& option : kReuseOptions)
        this->*option.field = Mode::kOff;
      capsule_full_context = false;
      capsule_offset_snapshot = false;
    }
  }
  evaluation_context.clear();
  for (int index = 0; index < argc; ++index) {
    const std::string_view argument(argv[index]);
    if (argument.empty() || argument.front() == '-' ||
        argument.find('=') == std::string::npos) {
      evaluation_context += std::to_string(argument.size());
      evaluation_context += ':';
      evaluation_context += argument;
    }
  }
  executable_path = GetExecutablePath();
  // Online CPUs may include cores outside this process's allowed set.
  // Keep the default implicit so Ninja can still join an inherited FIFO.
  cpu_set_t allowed;
  num_cpus = sched_getaffinity(0, sizeof(allowed), &allowed) == 0
                 ? CPU_COUNT(&allowed)
                 : sysconf(_SC_NPROCESSORS_ONLN);
  num_jobs = std::max(1, num_cpus);
  num_jobs_specified = false;
  ninja_jobserver_fifo.clear();
  if (const char* inherited_level = getenv("MAKELEVEL")) {
    char* end = nullptr;
    long level = strtol(inherited_level, &end, 10);
    if (end != inherited_level && *end == '\0' && level >= 0 && level < INT_MAX)
      make_level = static_cast<int>(level);
  }
  const char* num_jobs_str;
  const char* old_file;
  const char* what_if_file;
  const char* include_dir;
  const char* writable_str;
  const char* variable_assignment_trace_filter;

  bool inherited_jobs = false;
  bool bare_jobs = false;
  bool exporting = false;
  const char* managed_dir = nullptr;
  if (const char* inherited = getenv("OMKTR_NO_CACHE"))
    no_cache = !strcmp(inherited, "1");
  if (const char* kati_jobs = getenv("KATI_JOBS")) {
    char* end = nullptr;
    long value = strtol(kati_jobs, &end, 10);
    if (end != kati_jobs && *end == '\0' && value > 0 && value <= INT_MAX) {
      num_jobs = value;
      inherited_jobs = true;
    }
  }

  auto job_count = [](const char* value) {
    char* end = nullptr;
    long jobs = strtol(value, &end, 10);
    return !*end && jobs > 0 && jobs <= INT_MAX ? static_cast<int>(jobs) : 0;
  };

  // Both argv and MAKEFLAGS may cluster these execution options.
  auto execution_mode = [&](char option) {
    switch (option) {
      case 'i':
        ignore_errors = true;
        break;
      case 'B':
        always_make = true;
        break;
      case 'R':
        no_builtin_variables = no_builtin_rules = true;
        break;
      case 'p':
        print_database = true;
        break;
      case 'w':
        print_directory = true;
        break;
      case 'r':
        no_builtin_rules = true;
        break;
      case 'e':
        environment_overrides = true;
        break;
      case 'n':
        is_dry_run = true;
        break;
      case 'q':
        is_question = true;
        break;
      case 'S':
        keep_going = false;
        break;
      case 'k':
        keep_going = true;
        break;
      case 's':
        is_silent_mode = true;
        break;
      case 't':
        is_touch = true;
        break;
      default:
        return false;
    }
    return true;
  };
  auto long_mode = [&](std::string_view option) {
    if (option == "--ignore-errors")
      ignore_errors = true;
    else if (option == "--always-make")
      always_make = true;
    else if (option == "--no-builtin-variables")
      no_builtin_variables = no_builtin_rules = true;
    else if (option == "--no-builtin-rules")
      no_builtin_rules = true;
    else if (option == "--print-data-base")
      print_database = true;
    else if (option == "--dry-run" || option == "--just-print" ||
             option == "--recon")
      is_dry_run = true;
    else if (option == "--question")
      is_question = true;
    else if (option == "--no-keep-going" || option == "--stop")
      keep_going = false;
    else if (option == "--no-silent")
      is_silent_mode = false;
    else if (option == "--keep-going")
      keep_going = true;
    else if (option == "--silent" || option == "--quiet")
      is_silent_mode = true;
    else if (option == "--touch")
      is_touch = true;
    else if (option == "--environment-overrides")
      environment_overrides = true;
    else if (option == "--strict-compat")
      strict_compat = true;
    else if (option == "--shuffle")
      shuffle = "random";
    else if (HasPrefix(option, "--shuffle=")) {
      shuffle = option.substr(strlen("--shuffle="));
      if (shuffle.empty())
        ERROR("--shuffle requires random, reverse, none or a seed");
    } else
      return false;
    return true;
  };

  if (const char* makeflags = getenv("MAKEFLAGS")) {
    auto makeflags_tokens = SplitMakeFlags(makeflags);
    if (!makeflags_tokens.empty() && makeflags_tokens[0].front() != '-' &&
        makeflags_tokens[0].find('=') == std::string::npos)
      makeflags_tokens[0].insert(0, "-");
    for (size_t i = 0; i < makeflags_tokens.size(); ++i) {
      const std::string& tok = makeflags_tokens[i];
      const char* next = i + 1 < makeflags_tokens.size()
                             ? makeflags_tokens[i + 1].c_str()
                             : nullptr;
      if (HasPrefix(tok, "--eval=")) {
        eval_options.emplace_back(tok.substr(strlen("--eval=")));
        continue;
      }
      if (HasPrefix(tok, "--jobserver-auth=")) {
        jobserver_auth = tok.substr(strlen("--jobserver-auth="));
        ninja_jobserver_fifo.clear();
        if (HasPrefix(tok, "--jobserver-auth=fifo:"))
          ninja_jobserver_fifo = tok.substr(strlen("--jobserver-auth=fifo:"));
        // Ninja splits MAKEFLAGS on spaces/tabs without unescaping paths.
        // Leave ambiguous encodings on the existing explicit-budget path.
        if (ninja_jobserver_fifo.find_first_of(" \t\r\n\v\f\\") !=
            std::string::npos)
          ninja_jobserver_fifo.clear();
      }
      if (tok == "--jobs" || HasPrefix(tok, "--jobs=")) {
        const char* value =
            tok == "--jobs" ? next : tok.c_str() + strlen("--jobs=");
        if (value && isdigit(static_cast<unsigned char>(*value))) {
          if (int jobs = job_count(value)) {
            num_jobs = jobs;
            inherited_jobs = true;
            if (tok == "--jobs")
              ++i;
          }
        }
        continue;
      }
      bool consume_next;
      if (ParseLoadOption(tok, next, &consume_next, &load_limit)) {
        load_limit_set = true;
        if (consume_next)
          ++i;
        continue;
      }
      // Execution modes in MAKEFLAGS apply to recursive invocations too.
      // In particular, a child of `make -n` must print its recipes without
      // executing them.  GNU make may combine short flags into one word.
      if (tok.size() > 1 && tok[0] == '-' && tok[1] != '-') {
        for (size_t j = 1; j < tok.size(); ++j) {
          if (tok[j] == 'j') {
            const char* value = tok.c_str() + j + 1;
            if (!*value && next && isdigit(static_cast<unsigned char>(*next))) {
              value = next;
              ++i;
            }
            if (*value && isdigit(static_cast<unsigned char>(*value))) {
              if (int jobs = job_count(value)) {
                num_jobs = jobs;
                inherited_jobs = true;
              }
            }
            break;
          }
          if (tok[j] == 'l') {
            ParseLoadOption("-l" + tok.substr(j + 1), next, &consume_next,
                            &load_limit);
            load_limit_set = true;
            if (consume_next)
              ++i;
            break;
          }
          if (tok[j] == 'O') {
            explicit_output_sync = true;
            output_sync = ParseOutputSync(tok.substr(j + 1));
            break;
          }
          if (strchr("CfIoW", tok[j]))
            break;
          execution_mode(tok[j]);
        }
      } else if (tok == "--output-sync" || HasPrefix(tok, "--output-sync=")) {
        explicit_output_sync = true;
        output_sync =
            tok == "--output-sync"
                ? OutputSync::kTarget
                : ParseOutputSync(tok.substr(strlen("--output-sync=")));
      } else if (long_mode(tok)) {
        continue;
      }
      if (tok == "-I" || tok == "--include-dir" || tok == "--include") {
        if (i + 1 < makeflags_tokens.size())
          include_dirs.push_back(makeflags_tokens[++i]);
      } else if (HasPrefix(tok, "--include-dir=")) {
        include_dirs.push_back(tok.substr(strlen("--include-dir=")));
      } else if (HasPrefix(tok, "-I") && tok.size() > 2) {
        include_dirs.push_back(tok.substr(2));
      }
      if (!HasPrefix(tok, "-") && tok.find('=') != std::string::npos) {
        const std::string_view name = CommandLineVariableName(tok);
        if (name == "MAKEFLAGS" || name == "MAKEOVERRIDES")
          continue;
        cl_vars.push_back(Intern(tok).str());
      }
    }
  }

  // Generated recipes reload generation-time MAKEFLAGS. Like KATI_JOBS, this
  // live launcher value takes precedence over the frozen environment. Explicit
  // child command-line options still win below.
  if (const char* runtime_load = getenv("KATI_NINJA_LOAD_LIMIT")) {
    load_limit = *runtime_load ? ParseLoadLimit(runtime_load) : -1;
    load_limit_set = true;
  }

  std::unordered_map<std::string_view, size_t> last_replacement;
  bool explicit_stat_logs = false;
  bool options = true;
  for (int i = 1; i < argc; i++) {
    const char* arg = argv[i];
    if (options && !strcmp(arg, "--")) {
      options = false;
      continue;
    }
    if (!options || arg[0] != '-') {
      if (const char* equal = strchr(arg, '=')) {
        // An explicit MAKEFLAGS is a binding in this invocation. The
        // recursive override list omits it when preparing child options.
        const auto name = CommandLineVariableName(arg);
        if (name == "MAKEOVERRIDES")
          continue;
        // Only replacements on argv supersede earlier assignments. Inherited
        // assignments, += and ?= otherwise retain their evaluation order.
        if (equal != arg && equal[-1] != '+' && equal[-1] != '?')
          last_replacement[name] = cl_vars.size();
        cl_vars.push_back(arg);
      } else {
        goals.push_back(arg);
      }
      continue;
    }
    if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
      PrintHelp(*this);
      throw BuildExit{0};
    }
    if (!strcmp(arg, "--features-json")) {
      printf("{\"schema\":1,\"make_features\":[");
      bool first = true;
      for (auto feature : WordScanner(MakeFeatures(generate_ninja))) {
        printf("%s\"%.*s\"", first ? "" : ",", SPF(feature));
        first = false;
      }
      puts(
          "],\"modes\":{\"direct\":{\"question\":true,\"touch\":true,"
          "\"command_tracking\":true,\"command_tracking_by_default\":true},"
          "\"managed\":{\"question\":false,"
          "\"touch\":false,\"command_tracking\":true},"
          "\"standalone\":{\"command_tracking\":true}},"
          "\"jobserver_styles\":[\"fifo\",\"pipe\"],\"grouped_double_colon\":"
          "false,"
          "\"compatibility_limits\":{\"version\":1,"
          "\"both\":[\"grouped_double_colon\",\"grouped_peer_secondary_"
          "expansion\","
          "\"grouped_peer_wait\"],"
          "\"ninja\":[\"pipe_jobserver\",\"shuffle\",\"recipe_eval\",\"remove_"
          "intermediates\",\"question\","
          "\"touch\"]}}");
      throw BuildExit{0};
    }
    if (!strcmp(arg, "--version-json")) {
      printf(
          "{\"name\":\"omktr\",\"revision\":%s,\"make_compatibility\":\"4.2."
          "1\"}\n",
          JsonString(kGitVersion).c_str());
      throw BuildExit{0};
    }
    if (strcmp(arg, "--version") == 0 || strcmp(arg, "-v") == 0) {
      printf("GNU Make 4.2.1\nomktr %s\n", kGitVersion);
      throw BuildExit{0};
    }
    bool consume_next;
    if (ParseLoadOption(arg, argv[i + 1], &consume_next, &load_limit)) {
      load_limit_set = true;
      if (consume_next)
        ++i;
      continue;
    }

    if (arg[1] != '-' && arg[1] != '\0' && arg[2] != '\0') {
      bool valid_cluster = true;
      for (size_t pos = 1; arg[pos] != '\0'; pos++) {
        char option = arg[pos];

        if (option == 'l') {
          ParseLoadOption(std::string("-l") + (arg + pos + 1), argv[i + 1],
                          &consume_next, &load_limit);
          load_limit_set = true;
          if (consume_next)
            ++i;
          break;
        }

        if (option == 'O') {
          explicit_output_sync = true;
          output_sync = ParseOutputSync(arg + pos + 1);
          break;
        }
        if (execution_mode(option) || option == 'd')
          continue;
        if (option == 'c') {
          is_syntax_check_only = true;
          continue;
        }

        if (option == 'C' || option == 'f' || option == 'j') {
          if (option == 'j') {
            num_jobs_specified = true;
            bare_jobs = false;
          }

          const char* value = arg + pos + 1;
          if (*value == '\0') {
            if (option == 'j' &&
                (i + 1 >= argc ||
                 !isdigit(static_cast<unsigned char>(argv[i + 1][0])))) {
              bare_jobs = true;
              break;
            }
            if (i + 1 >= argc) {
              valid_cluster = false;
              break;
            }
            value = argv[++i];
          }

          if (option == 'C') {
            working_dir = value;
            working_dirs.push_back(working_dir);
          } else if (option == 'f') {
            makefiles.push_back(value);
          } else {
            num_jobs = job_count(value);
            if (num_jobs <= 0)
              ERROR("Invalid -j flag: %s", value);
          }

          break;
        }

        valid_cluster = false;
        break;
      }

      if (valid_cluster)
        continue;
    }

    const int first = i;
    auto option = [&](std::string_view name, const char** out) {
      if (!HasPrefix(arg, name))
        return false;
      const char* rest = arg + name.size();
      if (!*rest) {
        if (!argv[i + 1])
          ERROR("Missing value for %.*s", SPF(name));
        *out = argv[++i];
      } else if (*rest == '=') {
        *out = rest + 1;
      } else if (name.size() == 2) {
        *out = rest;
      } else {
        return false;
      }
      return true;
    };
    const char* file;
    if (option("-f", &file) || option("--file", &file) ||
        option("--makefile", &file)) {
      makefiles.push_back(file);
    } else if (!strcmp(arg, "-c")) {
      is_syntax_check_only = true;
    } else if ((arg[1] && !arg[2] && execution_mode(arg[1])) ||
               long_mode(arg)) {
      continue;
    } else if (option("-o", &old_file) || option("--old-file", &old_file) ||
               option("--assume-old", &old_file)) {
      old_files.emplace_back(old_file);
      NormalizeMakePath(&old_files.back());
    } else if (option("-W", &what_if_file) ||
               option("--what-if", &what_if_file) ||
               option("--assume-new", &what_if_file) ||
               option("--new-file", &what_if_file)) {
      what_if_files.emplace_back(what_if_file);
      NormalizeMakePath(&what_if_files.back());
    } else if (!strcmp(arg, "--print-directory")) {
      print_directory = true;
    } else if (!strcmp(arg, "-O") || !strcmp(arg, "--output-sync")) {
      explicit_output_sync = true;
      output_sync = OutputSync::kTarget;
    } else if (HasPrefix(arg, "--output-sync=")) {
      explicit_output_sync = true;
      output_sync = ParseOutputSync(arg + strlen("--output-sync="));
    } else if (!strcmp(arg, "-d")) {
      enable_debug = true;
    } else if (option("--timeline", &timeline_file)) {
      if (!*timeline_file)
        ERROR("--timeline requires a nonempty filename");
      for (int index = first; index <= i; ++index) {
        diagnostic_arg_indices.push_back(index);
        timeline_args.push_back(index);
      }
    } else if (option("--stats-json", &stats_json)) {
      if (!*stats_json)
        ERROR("--stats-json requires a nonempty filename");
      for (int index = first; index <= i; ++index)
        diagnostic_arg_indices.push_back(index);
      if (!explicit_stat_logs)
        enable_stat_logs = true;
    } else if (HasPrefix(arg, "--stat-logs=")) {
      const std::string_view value(arg + strlen("--stat-logs="));
      if (value != "on" && value != "off")
        ERROR("Invalid statistics log mode: %s", arg);
      enable_stat_logs = value == "on";
      explicit_stat_logs = true;
      diagnostic_arg_indices.push_back(i);
    } else if (!strcmp(arg, "--kati-stats")) {
      if (!explicit_stat_logs)
        enable_stat_logs = true;
    } else if (HasPrefix(arg, "--internal-graph-optimizations=")) {
      std::string_view value(arg + strlen("--internal-graph-optimizations="));
      if (!SetGraphProfile(value, this))
        ERROR("Invalid graph optimization profile: %s", arg);
    } else if (HasPrefix(arg, "--internal-disable-graph-optimization=") ||
               HasPrefix(arg, "--internal-enable-graph-optimization=")) {
      const std::string_view value(strchr(arg, '=') + 1);
      if (!SetGraphFeature(this, value, HasPrefix(arg, "--internal-enable-")))
        ERROR("Invalid graph optimization feature: %.*s", SPF(value));
    } else if (!strcmp(arg, "--internal-emission-shards=force")) {
      emission_shards = true;
    } else if (ParseReuseOption(arg, this, false)) {
      continue;
    } else if (HasPrefix(arg, "--internal-capsule-engine=")) {
      const std::string_view value(arg + strlen("--internal-capsule-engine="));
      if (value == "arena")
        capsule_engine = CapsuleEngine::kArena;
      else if (value == "legacy")
        capsule_engine = CapsuleEngine::kLegacy;
      else
        ERROR("Invalid capsule engine: %s", arg);
    } else if (HasPrefix(arg, "--internal-capsule-validation=")) {
      const std::string_view value(arg +
                                   strlen("--internal-capsule-validation="));
      if (value == "scan")
        capsule_validation = CapsuleValidation::kScan;
      else if (value == "journal")
        capsule_validation = CapsuleValidation::kJournal;
      else if (value == "closed-world")
        capsule_validation = CapsuleValidation::kClosedWorld;
      else
        ERROR("Invalid capsule validation: %s", arg);
    } else if (HasPrefix(arg, "--internal-capsule-refresh=")) {
      const std::string_view value(arg + strlen("--internal-capsule-refresh="));
      if (value == "restart")
        capsule_refresh = CapsuleRefresh::kRestart;
      else if (value == "delta")
        capsule_refresh = CapsuleRefresh::kDelta;
      else
        ERROR("Invalid capsule refresh: %s", arg);
    } else if (HasPrefix(arg, "--internal-capsule-admission=")) {
      const std::string_view value(arg +
                                   strlen("--internal-capsule-admission="));
      if (value == "forced")
        capsule_admission = CapsuleAdmission::kForced;
      else if (value == "auto")
        capsule_admission = CapsuleAdmission::kAuto;
      else
        ERROR("Invalid capsule admission: %s", arg);
      capsule_admission_arg_indices.push_back(i);
    } else if (HasPrefix(arg, "--internal-capsule-snapshot=")) {
      const std::string_view value(arg +
                                   strlen("--internal-capsule-snapshot="));
      capsule_arena_snapshot = value == "arena";
      if (value == "offset")
        capsule_offset_snapshot = true;
      else if (value == "segments" || value == "arena")
        capsule_offset_snapshot = false;
      else
        ERROR("Invalid capsule snapshot format: %s", arg);
    } else if (HasPrefix(arg, "--internal-capsule-recipe-identity=")) {
      const std::string_view value(
          arg + strlen("--internal-capsule-recipe-identity="));
      if (value == "full")
        capsule_full_context = true;
      else if (value == "observed")
        capsule_full_context = false;
      else
        ERROR("Invalid capsule recipe identity mode: %s", arg);
    } else if (!strcmp(arg, "--adopt-current")) {
      adopt_current = true;
    } else if (!strcmp(arg, "--cache-info")) {
      cache_info = true;
    } else if (!strcmp(arg, "--cache-clear")) {
      cache_clear = true;
    } else if (!strcmp(arg, "--no-cache")) {
      no_cache = true;
    } else if (option("--internal-import-root", &import_root) ||
               option("--internal-import-gate", &import_gate)) {
      continue;
    } else if (!strcmp(arg, "--ninja-stats")) {
      ninja_stats = true;
    } else if (!strcmp(arg, "--warn")) {
      enable_kati_warnings = true;
    } else if (!strcmp(arg, "--ninja") || !strcmp(arg, "--internal-managed")) {
      if (generate_ninja)
        ERROR("Select either --ninja or --emit-ninja=DIR");
      if (!strcmp(arg, "--ninja"))
        managed_arg = i;
      generate_ninja = pinned_recipe_dispatch = regen = true;
    } else if (option("--emit-ninja", &file)) {
      if (generate_ninja || !*file)
        ERROR("Select either --ninja or --emit-ninja=DIR");
      exporting = generate_ninja = regen = true;
      if (strcmp(file, "."))
        ninja_dir = file;
    } else if (!strcmp(arg, "--no-print-directory") ||
               !strcmp(arg, "--no-print-dir")) {
      // GNU make exposes this command-line option through MAKEFLAGS.
      // Recursive makefiles use $(MAKEFLAGS) to decide whether another
      // bootstrap invocation is necessary.
      no_print_directory = true;
    } else if (!strcmp(arg, "--empty-ninja-file")) {
      generate_empty_ninja = true;
    } else if (!strcmp(arg, "--gen-all-targets")) {
      gen_all_targets = true;
    } else if (!strcmp(arg, "--regen-debug")) {
      regen_debug = true;
    } else if (!strcmp(arg, "--describe") || !strcmp(arg, "--public")) {
      list_targets = true;
      describe_targets |= !strcmp(arg, "--describe");
      public_targets |= !strcmp(arg, "--public");
      diagnostic_arg_indices.push_back(i);
    } else if (!strcmp(arg, "--allow-empty-compdb") ||
               !strcmp(arg, "--compdb-recursive") ||
               !strcmp(arg, "--response-files") ||
               !strcmp(arg, "--strict-coverage")) {
      allow_empty_compdb |= !strcmp(arg, "--allow-empty-compdb");
      recursive_compdb |= !strcmp(arg, "--compdb-recursive");
      response_files |= !strcmp(arg, "--response-files");
      strict_coverage |= !strcmp(arg, "--strict-coverage");
      diagnostic_arg_indices.push_back(i);
    } else if (HasPrefix(arg, "--min-coverage=")) {
      const char* digits = arg + strlen("--min-coverage=");
      if (!*digits || strlen(digits) > 3 ||
          strspn(digits, "0123456789") != strlen(digits) || atoi(digits) > 100)
        ERROR("--min-coverage requires a percentage from 0 through 100");
      minimum_coverage = atoi(digits);
      diagnostic_arg_indices.push_back(i);
    } else if (!strcmp(arg, "--fresh-scan")) {
      fresh_scan = true;
      diagnostic_arg_indices.push_back(i);
    } else if (!strcmp(arg, "--ninja-missingdeps")) {
      ninja_missingdeps = true;
      diagnostic_arg_indices.push_back(i);
    } else if (!strcmp(arg, "--check-compat")) {
      check_compat = strict_compat = true;
    } else if (!strcmp(arg, "--trace") || !strcmp(arg, "--debug=b")) {
      trace_commands = true;
      diagnostic_arg_indices.push_back(i);
    } else if (!strcmp(arg, "--targets")) {
      list_targets = true;
      diagnostic_arg_indices.push_back(i);
    } else if (!strcmp(arg, "--json")) {
      json = true;
      diagnostic_arg_indices.push_back(i);
    } else if (!strcmp(arg, "--profile")) {
      profile = true;
      diagnostic_arg_indices.push_back(i);
    } else if (!strcmp(arg, "--compdb") || HasPrefix(arg, "--compdb=")) {
      compdb = arg[8] ? arg + 9 : "compile_commands.json";
      if (!*compdb)
        ERROR("--compdb requires a nonempty path");
      diagnostic_arg_indices.push_back(i);
    } else if (!strcmp(arg, "--check-deps")) {
      check_deps = true;
      diagnostic_arg_indices.push_back(i);
    } else if (!strcmp(arg, "--why")) {
      explain = true;
      diagnostic_arg_indices.push_back(i);
    } else if (!strcmp(arg, "--regen-ignoring-kati-binary")) {
      regen_ignoring_kati_binary = true;
    } else if (!strcmp(arg, "--dump-kati-stamp")) {
      dump_kati_stamp = true;
      regen_debug = true;
    } else if (!strcmp(arg, "--detect-android-echo")) {
      detect_android_echo = true;
    } else if (!strcmp(arg, "--color-warnings")) {
      color_warnings = true;
    } else if (!strcmp(arg, "--no-ninja-prelude")) {
      no_ninja_prelude = true;
    } else if (!strcmp(arg, "--use-ninja-phony-output")) {
      use_ninja_phony_output = true;
    } else if (!strcmp(arg, "--use-ninja-validations")) {
      use_ninja_validations = true;
    } else if (!strcmp(arg, "--werror-find-emulator")) {
      werror_find_emulator = true;
    } else if (!strcmp(arg, "--werror-overriding-commands")) {
      werror_overriding_commands = true;
    } else if (!strcmp(arg, "--warn-implicit-rules")) {
      warn_implicit_rules = true;
    } else if (!strcmp(arg, "--warn-undefined-variables")) {
      warn_undefined_variables = true;
    } else if (!strcmp(arg, "--werror-implicit-rules")) {
      werror_implicit_rules = true;
    } else if (!strcmp(arg, "--warn-suffix-rules")) {
      warn_suffix_rules = true;
    } else if (!strcmp(arg, "--werror-suffix-rules")) {
      werror_suffix_rules = true;
    } else if (!strcmp(arg, "--top-level-phony")) {
      top_level_phony = true;
    } else if (!strcmp(arg, "--warn-real-to-phony")) {
      warn_real_to_phony = true;
    } else if (!strcmp(arg, "--werror-real-to-phony")) {
      warn_real_to_phony = true;
      werror_real_to_phony = true;
    } else if (!strcmp(arg, "--warn-phony-looks-real")) {
      warn_phony_looks_real = true;
    } else if (!strcmp(arg, "--werror-phony-looks-real")) {
      warn_phony_looks_real = true;
      werror_phony_looks_real = true;
    } else if (!strcmp(arg, "--werror-writable")) {
      werror_writable = true;
    } else if (!strcmp(arg, "--warn-real-no-cmds-or-deps")) {
      warn_real_no_cmds_or_deps = true;
    } else if (!strcmp(arg, "--werror-real-no-cmds-or-deps")) {
      warn_real_no_cmds_or_deps = true;
      werror_real_no_cmds_or_deps = true;
    } else if (!strcmp(arg, "--warn-real-no-cmds")) {
      warn_real_no_cmds = true;
    } else if (!strcmp(arg, "--werror-real-no-cmds")) {
      warn_real_no_cmds = true;
      werror_real_no_cmds = true;
    } else if (option("-C", &working_dir) ||
               option("--directory", &working_dir)) {
      working_dirs.push_back(working_dir);
    } else if (option("--eval", &file) || option("-E", &file)) {
      eval_options.emplace_back(file);
    } else if (option("--jobserver-style", &file)) {
      jobserver_style_specified = true;
      pipe_jobserver = !strcmp(file, "pipe");
      if (!pipe_jobserver && strcmp(file, "fifo"))
        ERROR("Unsupported jobserver style '%s'. Use fifo or pipe.", file);
    } else if (option("-I", &include_dir) ||
               option("--include-dir", &include_dir) ||
               option("--include", &include_dir)) {
      include_dirs.emplace_back(include_dir);
      command_line_include_dirs.emplace_back(include_dir);
    } else if (option("--dump-include-graph", &dump_include_graph) ||
               option("--dump-variable-assignment-trace",
                      &dump_variable_assignment_trace)) {
      continue;
    } else if (option("--variable-assignment-trace-filter",
                      &variable_assignment_trace_filter)) {
      for (std::string_view pat :
           WordScanner(variable_assignment_trace_filter)) {
        traced_variables_pattern.push_back(Pattern(pat));
      }
    } else if (HasPrefix(arg, "--jobs=")) {
      num_jobs_specified = true;
      bare_jobs = false;
      num_jobs = job_count(arg + strlen("--jobs="));
      if (!num_jobs)
        ERROR("Invalid -j flag: %s", arg);
    } else if (!strcmp(arg, "-j") || !strcmp(arg, "--jobs")) {
      num_jobs_specified = true;
      if (i + 1 < argc && isdigit(static_cast<unsigned char>(argv[i + 1][0]))) {
        bare_jobs = false;
        num_jobs = job_count(argv[++i]);
        if (!num_jobs)
          ERROR("Invalid -j flag: %s", argv[i]);
      } else {
        bare_jobs = true;
      }
    } else if (option("--remote-num-jobs", &num_jobs_str)) {
      remote_num_jobs = job_count(num_jobs_str);
      if (!remote_num_jobs)
        ERROR("Invalid -j flag: %s", num_jobs_str);
    } else if (option("--ninja-suffix", &ninja_suffix) ||
               option("--output-dir", &managed_dir) ||
               option("--ignore-optional-include",
                      &ignore_optional_include_pattern) ||
               option("--ignore-dirty", &ignore_dirty_pattern) ||
               option("--no-ignore-dirty", &no_ignore_dirty_pattern) ||
               option("--default-pool", &default_pool)) {
      continue;
    } else if (!strcmp(arg, "--use-find-emulator")) {
      use_find_emulator = true;
    } else if (option("--writable", &writable_str)) {
      writable.push_back(writable_str);
    } else if (!strcmp(arg, "--emit-sandbox-disabled")) {
      emit_sandbox_disabled = true;
    } else {
      ERROR("Unknown flag: %s. Try omktr --help.", arg);
    }
  }

  size_t kept = 0;
  for (size_t i = 0; i < cl_vars.size(); ++i) {
    const auto assignment = cl_vars[i];
    const auto last =
        last_replacement.find(CommandLineVariableName(assignment));
    if (last != last_replacement.end() && i < last->second)
      continue;
    cl_vars[kept++] = assignment;
    // Export spelling trims before stripping the operator. "X +=..." has
    // export name "X " but override name "X".
    const auto lhs = assignment.substr(0, assignment.find('='));
    const auto name = StripAssignmentOperator(TrimSpace(lhs));
    if (!name.empty() && name != "SHELL")
      cl_export_names.push_back(name);
  }
  cl_vars.resize(kept);

  if (GraphOptimizationEnabled("graph_capsules") &&
      (capsule_validation == CapsuleValidation::kClosedWorld ||
       (capsule_refresh == CapsuleRefresh::kDelta &&
        (!ArenaCapsules() || !capsule_arena_snapshot ||
         capsule_admission != CapsuleAdmission::kForced))))
    ERROR("selected arena capsule mechanism is not implemented yet");
  if (GraphOptimizationEnabled("graph_capsules") &&
      ((capsule_engine == CapsuleEngine::kLegacy &&
        (capsule_arena_snapshot ||
         capsule_validation != CapsuleValidation::kScan ||
         capsule_refresh != CapsuleRefresh::kRestart ||
         capsule_admission != CapsuleAdmission::kForced)) ||
       (capsule_engine == CapsuleEngine::kArena &&
        graph_capsules != IncrementalEmission::kReuse)))
    ERROR(
        "arena capsule controls require --internal-capsule-engine=arena and "
        "--internal-graph-capsules=reuse");
  if (traced_variables_pattern.size() &&
      dump_variable_assignment_trace == nullptr) {
    ERROR(
        "--variable-assignment-trace-filter is valid only together with "
        "--dump-variable-assignment-trace");
  }
  if (no_cache && !generate_ninja && setenv("OMKTR_NO_CACHE", "1", 1))
    PERROR("propagate cache policy");
  if (exporting && (is_question || is_touch || is_dry_run))
    ERROR(
        "--emit-ninja exports a graph only. Use omktr without --emit-ninja for "
        "-q, -t or -n.");
  if (managed_dir) {
    if (exporting || !*managed_dir)
      ERROR(
          "Use --emit-ninja=DIR to export or --ninja --output-dir=DIR to "
          "build");
    ninja_dir = managed_dir;
  }
  if (bare_jobs || (!num_jobs_specified && !inherited_jobs)) {
    num_cpus = DefaultJobs(num_cpus);
    num_jobs = num_cpus;
    automatic_jobs = true;
  }
  if ((cache_clear || cache_info) &&
      (cache_clear == cache_info || generate_ninja || !goals.empty() ||
       !cl_vars.empty() || !makefiles.empty() || !eval_options.empty() ||
       check_compat || check_deps || list_targets || explain || compdb ||
       is_question || is_touch || is_dry_run || json || print_database))
    ERROR(
        "Use --cache-info or --cache-clear separately, optionally with -C DIR");
  if (ShuffleEnabled()) {
    shuffle_reverse = shuffle == "reverse";
    if (shuffle == "random") {
      shuffle_seed = std::random_device{}();
      shuffle = std::to_string(shuffle_seed);
    } else if (!shuffle_reverse) {
      const auto* end = shuffle.data() + shuffle.size();
      auto result = std::from_chars(shuffle.data(), end, shuffle_seed);
      if (result.ec != std::errc{} || result.ptr != end) {
        std::string invalid;
        invalid.swap(shuffle);
        ERROR(
            "Invalid --shuffle value '%s'. Use random, reverse, none or an "
            "unsigned seed.",
            invalid.c_str());
      }
    }
    if (generate_ninja)
      ERROR("--shuffle requires Direct mode. Use omktr --shuffle=%s TARGET",
            shuffle.c_str());
  }
  if (pipe_jobserver && generate_ninja)
    ERROR("Ninja requires --jobserver-style=fifo. Use Direct for pipe mode.");
  if (check_compat &&
      (generate_ninja || is_syntax_check_only || print_database))
    ERROR(
        "Check compatibility separately with omktr --check-compat [TARGET "
        "...]");
  const int reports = list_targets + explain + check_deps + check_compat;
  if (reports + (compdb != nullptr) > 1)
    ERROR(
        "Select one of --targets, --why, --check-compat, --check-deps or "
        "--compdb");
  if (json && !reports)
    ERROR("--json requires --targets, --check-compat, --check-deps or --why");
  if ((recursive_compdb || allow_empty_compdb) && !compdb)
    ERROR("--compdb-recursive and --allow-empty-compdb require --compdb");
  if ((strict_coverage || minimum_coverage || response_files) && !check_deps &&
      !compdb)
    ERROR(
        "coverage and response file options require --check-deps or --compdb");
  if (fresh_scan && !check_deps)
    ERROR("--fresh-scan requires --check-deps");
  if (!generate_ninja && !dump_kati_stamp &&
      (regen || regen_debug || ninja_dir || adopt_current || ninja_suffix))
    ERROR("%s requires omktr --ninja or --emit-ninja=DIR",
          regen           ? "--regen"
          : regen_debug   ? "--regen-debug"
          : ninja_dir     ? "--output-dir"
          : adopt_current ? "--adopt-current"
                          : "--ninja-suffix");
  if (ninja_missingdeps && (!check_deps || !generate_ninja))
    ERROR(
        "--ninja-missingdeps requires omktr --ninja "
        "--check-deps");
  if (check_deps || compdb)
    explain = true;
  if (list_targets)
    is_question = true;
  if (explain) {
    if (is_touch || is_dry_run || is_question || is_syntax_check_only ||
        dump_kati_stamp || generate_empty_ninja || gen_all_targets)
      ERROR("--why cannot be combined with execution or dump modes");
    // Use the question-mode scheduler without running even '+' recipes.
    is_question = true;
    regen_debug = true;
  }
  if (!valid_graph_transport)
    LOG_STAT("ignored invalid inherited graph controls");
  // Keep MAKE executable-shaped and unknown options out of GNU-compatible
  // MAKEFLAGS. Children parse this private, versioned channel before argv.
  const std::string transport = GraphOptimizationTransport();
  if (setenv("KATI_GRAPH_SETTINGS", transport.c_str(), 1) != 0)
    PERROR("export graph optimization controls");
  return goals;
}
