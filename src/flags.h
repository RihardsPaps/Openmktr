// FORK MODIFICATION NOTICE (2026)
// Report archive member and recursive jobserver capabilities.
// Share one automatic jobs and cache policy across builds.
// Track Make invocation, scheduling and compatibility inspection options.
// Track deliberate adoption of existing Ninja outputs.
// Track optional build timing independently of graph identity.
// Control developer reports, completeness policy and command tracking.
// Keep ordered directory and evaluation options and share feature reporting.
// Keep GNU execution switches distinct from inspection modes.
// Track individual graph switches independently of default behavior.
// Borrow positional arguments until evaluation needs target symbols.
// Share reuse modes and diagnostic argument positions.
// Resolve command-line precedence once and retain ordered export names.
// Expose policy controls separately from semantic admission model settings.
// Select optional generation-owned Ninja emission shards.
// Isolate arena engine, validation, refresh and admission experiments.
// Select explicit native snapshots independently of default-off capsule reuse.
// Add checked terminal graph capsules and direct Ninja consumer reuse.
// Default emission and recipe preparation to off independently of profiles.
// Expose default-off pure selection-query shadow and reuse controls.
// Own invocation state and publish coherent generations with typed freshness.
// Track structured timing diagnostics independently of build identity.
// Enable generation-pinned recipe dispatch only through the build frontend.
// Distinguish explicit job counts from an inherited Ninja FIFO jobserver.
// Add configurable Ninja graph optimizations and content-preserving output
// generation. Changed by the Openmktr fork, maintained by Rihards Paps and
// Haralds Paps.
// Carry effective graph controls through opaque recursive invocations.
// Changed build execution, evaluation, or portability for this fork.
// Add build explanations and opt-in compatibility diagnostics.
// Support inherited and command-line load-average limits.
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

#ifndef FLAGS_H_
#define FLAGS_H_

#include <string>
#include <string_view>
#include <vector>

#include "strutil.h"
#include "symtab.h"

// Names shared by the Makefile feature probe and the CLI mode report.
// Direct can update members independently and inherit pipe descriptors.
inline const std::string& MakeFeatures(bool ninja) {
  static const std::string common =
      "target-specific order-only second-expansion else-if undefine oneshell "
      "output-sync grouped-target extra-prereqs";
  static const std::string direct =
      common + " archives jobserver jobserver-fifo";
  return ninja ? common : direct;
}

class BuildTimeline;

struct Flags {
  enum class GraphOptimizations { kOff, kDefault };
  GraphOptimizations graph_optimizations = GraphOptimizations::kDefault;
  std::vector<std::string> enabled_graph_optimizations;
  bool AdaptiveRecursiveImport() const;
  std::vector<std::string> disabled_graph_optimizations;
  const char* import_root = nullptr;
  const char* import_gate = nullptr;
  bool GraphOptimizationEnabled(std::string_view feature) const;
  std::string GraphOptimizationIdentity(
      bool include_capsule_admission_mode = true) const;
  std::string GraphOptimizationTransport(
      bool include_capsule_admission_mode = true) const;
  enum class OutputSync { kTarget, kLine, kNone, kRecurse };

  bool detect_android_echo;
  bool dump_kati_stamp;
  const char* dump_include_graph;
  const char* dump_variable_assignment_trace;
  bool enable_debug;
  bool enable_kati_warnings;
  bool enable_stat_logs;
  const char* stats_json = nullptr;
  const char* timeline_file = nullptr;
  BuildTimeline* timeline = nullptr;
  std::vector<int> timeline_args;
  std::vector<int> diagnostic_arg_indices;
  bool gen_all_targets;
  bool generate_ninja;
  bool ninja_stats;
  bool generate_empty_ninja;
  bool no_print_directory;
  bool is_dry_run;
  bool ignore_errors = false;
  bool always_make = false;
  bool adopt_current = false;
  bool restarted_after_remake = false;
  bool no_builtin_variables = false;
  bool print_directory = false;
  bool print_database = false;
  bool list_targets = false;
  bool json = false;
  bool profile = false;
  bool check_deps = false;
  bool describe_targets = false;
  bool public_targets = false;
  bool allow_empty_compdb = false;
  bool recursive_compdb = false;
  bool response_files = false;
  bool trace_commands = false;
  bool no_cache = false;
  bool cache_info = false;
  bool cache_clear = false;
  int managed_arg = 0;
  bool automatic_jobs = false;
  bool check_compat = false;
  bool build_request = false;
  bool shuffle_reverse = false;
  std::string shuffle;
  unsigned shuffle_seed = 0;
  bool ShuffleEnabled() const { return !shuffle.empty() && shuffle != "none"; }
  int minimum_coverage = 0;
  bool strict_coverage = false;
  bool fresh_scan = false;
  bool ninja_missingdeps = false;
  const char* compdb = nullptr;
  bool is_question;
  bool keep_going;
  bool is_touch;
  OutputSync output_sync = OutputSync::kNone;
  bool explicit_output_sync = false;
  bool is_silent_mode;
  bool is_syntax_check_only;
  bool regen;
  bool regen_debug;
  bool explain = false;
  bool strict_compat = false;
  bool pinned_recipe_dispatch = false;
  enum class IncrementalEmission { kOff, kShadow, kReuse };
  IncrementalEmission incremental_emission = IncrementalEmission::kOff;
  IncrementalEmission resolved_subgraphs = IncrementalEmission::kOff;
  IncrementalEmission graph_capsules = IncrementalEmission::kOff;
  bool emission_shards = false;
  bool capsule_full_context = false;
  bool capsule_offset_snapshot = false;
  enum class CapsuleEngine { kLegacy, kArena };
  enum class CapsuleValidation { kScan, kJournal, kClosedWorld };
  enum class CapsuleRefresh { kRestart, kDelta };
  enum class CapsuleAdmission { kForced, kAuto };
  CapsuleEngine capsule_engine = CapsuleEngine::kLegacy;
  CapsuleValidation capsule_validation = CapsuleValidation::kScan;
  CapsuleRefresh capsule_refresh = CapsuleRefresh::kRestart;
  CapsuleAdmission capsule_admission = CapsuleAdmission::kForced;
  std::vector<int> capsule_admission_arg_indices;
  bool capsule_arena_snapshot = false;
  bool ArenaCapsules() const {
    return capsule_engine == CapsuleEngine::kArena &&
           GraphOptimizationEnabled("graph_capsules");
  }
  IncrementalEmission recipe_preparation = IncrementalEmission::kOff;
  using SelectionQueries = IncrementalEmission;
  SelectionQueries selection_queries = SelectionQueries::kOff;
  bool regen_ignoring_kati_binary;
  bool use_find_emulator;
  bool color_warnings;
  bool no_builtin_rules;
  bool environment_overrides;
  bool no_ninja_prelude;
  bool use_ninja_phony_output;
  bool use_ninja_validations;
  bool emit_sandbox_disabled;
  bool werror_find_emulator;
  bool werror_overriding_commands;
  bool warn_implicit_rules;
  bool warn_undefined_variables;
  bool werror_implicit_rules;
  bool warn_suffix_rules;
  bool werror_suffix_rules;
  bool top_level_phony;
  bool warn_real_to_phony;
  bool werror_real_to_phony;
  bool warn_phony_looks_real;
  bool werror_phony_looks_real;
  bool werror_writable;
  bool warn_real_no_cmds_or_deps;
  bool werror_real_no_cmds_or_deps;
  bool warn_real_no_cmds;
  bool werror_real_no_cmds;
  const char* default_pool;
  const char* ignore_dirty_pattern;
  const char* no_ignore_dirty_pattern;
  const char* ignore_optional_include_pattern;
  std::vector<const char*> makefiles;
  const char* ninja_dir;
  const char* ninja_suffix;
  const char*
      working_dir;  // Last -C, also tested by the fixed-workspace guard.
  std::vector<const char*> working_dirs;
  std::vector<std::string> eval_options;
  void ChangeDirectories() const;
  int num_cpus;
  int num_jobs;
  bool num_jobs_specified = false;
  std::string ninja_jobserver_fifo;
  std::string jobserver_auth;
  bool pipe_jobserver = false;
  bool jobserver_style_specified = false;
  int jobserver_read = -1;
  int jobserver_write = -1;
  double load_limit = -1;
  bool load_limit_set = false;
  int make_level = 0;
  int remote_num_jobs;
  std::string executable_path;
  static bool MatchesFile(Symbol path, const std::vector<std::string>& files);
  std::vector<std::string> old_files;
  std::vector<std::string> what_if_files;
  std::vector<std::string> include_dirs;
  std::vector<std::string> command_line_include_dirs;
  std::vector<Symbol> targets;
  std::vector<std::string_view> cl_vars;
  std::vector<std::string_view> cl_export_names;
  // Options/goals identify the invocation; assignment values are validated as
  // region dependencies so unrelated variable changes retain reusable work.
  std::string evaluation_context;
  std::vector<std::string> writable;
  std::vector<Pattern> traced_variables_pattern;

  std::vector<std::string_view> Parse(int argc, char** argv);
  std::string LoadLimitOption() const;
};

std::vector<std::string> SplitMakeFlags(std::string_view flags);
std::string_view CommandLineVariableName(std::string_view assignment);
Flags& SessionFlags();
#define g_flags (SessionFlags())

// Accept finite nonnegative limits, including representable subnormal values.
double ParseLoadLimit(const char* value);

#endif  // FLAGS_H_
