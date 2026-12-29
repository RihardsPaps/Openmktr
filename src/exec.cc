// FORK MODIFICATION NOTICE (2026)
// Match normalized remake roots while preserving include diagnostics.
// Coordinate archive writers and stop query recipes at the first pending
// command. Observe member timestamps and serialize updates to the same archive.
// Visit double-colon entries independently and report recipe and peer outcomes.
// Recheck grouped outputs, preserve intermediates and respect wait boundaries.
// Preserve named output ages, preview semantics and per-output ownership.
// Check whether a relink needs its missing intermediate before skipping it.
// Keep phony targets independent of same-named files during execution.
// Reuse proven compiler recipe purity across equivalent live bindings.
// Reuse observed metadata and collect dependencies only on real compiles.
// Order automatic goals and verify safe compiler recipes and inputs.
// Shuffle Direct scheduling independently from Make automatic variables.
// Avoid reporting a no-op for questions, errors and timestamp updates.
// Check newly visited source leaves before queuing an unchanged consumer.
// Record ready, admission, recipe and dependency events for opt-in timelines.
// Account for all files produced by grouped recipes and virtual timestamps.
// Rebuild cleaned implicit inputs before their forced consumers.
// Apply forced rebuilding after checking for real recipes.
// Batch durable runtime metadata publication while remaking included files.
// Preserve order-only work when skipping missing implicit intermediates.
// Retire obsolete bootstrap receipts after unobserved makefile updates.
// Retain source links across dummy VPATH recipes and precious intermediates.
// Complete existing source leaves during the parallel graph walk.
// Batch completed prerequisite state reads on parallel ready nodes.
// Grow the ready queue worker pool only on admission to real shell work.
// Lend recursive shells' jobserver slots to their children.
// Recheck shared file freshness under a sibling output lock.
// Skip interruption cleanup probes for recipes that cannot write an output.
// Use explicit stacks for serial builds and intermediate freshness.
// Avoid irrelevant directory probes and repeated ignored-edge searches.
// Reuse buffered output storage when reading a synchronized recipe spool.
// Share recipe launch and completion paths and track cycles in node state.
// Share shell quoting, identifier checks and recursive command recognition.
// Reobserve recipe-less targets after prerequisites materialize their files.
// Keep peer file timestamps distinct when implicit outputs share a producer.
// Compare truncated timestamps consistently without lowering the newest input.
// Consolidate completed-node bookkeeping and remove obsolete scheduler code.
// Consume ready prerequisites directly and complete observed source leaves
// once. Avoid copying path names when testing optional timestamp overrides.
// Keep observed timestamps in outcomes and only logical updates in graph nodes.
// Own invocation state and publish coherent generations with typed freshness.
// Schedule resolved dependencies with a bounded ready queue. Preserve serial
// goal order and parent-specific intermediate decisions. Expand recipes under
// one evaluator lock; share process supervision and recursive job leases.
// Print dry-run recipes only once after command expansion.
// Changed by the Openmktr fork, maintained by Rihards Paps and Haralds Paps.
// Upstream material retains Apache-2.0 terms. Fork changes are covered by
// MPL-2.0; see docs/LICENSING.md and NOTICE. Original notices follow.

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

#include "exec.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <random>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "archive.h"
#include "command.h"
#include "dep.h"
#include "eval.h"
#include "expr.h"
#include "fileutil.h"
#include "flags.h"
#include "freshness.h"
#include "graph_optimization.h"
#include "inspection.h"
#include "jobserver.h"
#include "log.h"
#include "process.h"
#include "ready_queue.h"
#include "recursive_cache.h"
#include "stats.h"
#include "strutil.h"
#include "symtab.h"
#include "timeline.h"
#include "timeutil.h"
#include "var.h"

bool IsRecursiveKatiCommand(std::string_view command) {
  // Recursive Kati commands may be wrapped in shell conditionals, directory
  // setup, or environment exports before the marker. Looking only at the
  // first token made those commands consume a jobserver token while their
  // child Kati tried to acquire the remaining token, causing a recursive
  // deadlock (especially at -j1). KATI_DEPTH remains the preferred marker for
  // commands emitted by older graphs. New graphs keep MAKE as a single safe
  // executable path, so recognize that path as a recursive boundary too.
  if (command.find("KATI_DEPTH=") != std::string_view::npos)
    return true;

  const std::string& executable = g_flags.executable_path;
  if (executable.empty())
    return false;

  size_t pos = command.find(executable);
  while (pos != std::string_view::npos) {
    // Exported MAKE=/path/to/omktr is data, not a recursive invocation.
    // Recipe environment prefixes are common, and treating one as a command
    // would execute an ordinary recipe even during a recursive dry run.
    size_t value_start = pos;
    if (value_start > 0 &&
        (command[value_start - 1] == '\'' || command[value_start - 1] == '"'))
      --value_start;
    const bool assignment_value =
        value_start > 0 && command[value_start - 1] == '=';
    const bool start = pos == 0 ||
                       isspace(static_cast<unsigned char>(command[pos - 1])) ||
                       command[pos - 1] == '\'' || command[pos - 1] == '"' ||
                       command[pos - 1] == '=' || command[pos - 1] == ';';
    const size_t end = pos + executable.size();
    const bool finish = end == command.size() ||
                        isspace(static_cast<unsigned char>(command[end])) ||
                        command[end] == '\'' || command[end] == '"' ||
                        command[end] == ';';
    if (start && finish && !assignment_value)
      return true;
    pos = command.find(executable, pos + 1);
  }
  return false;
}

namespace {

constexpr FileStamp kNotExist = FileStamp::Missing();
constexpr FileStamp kIgnoredEdge = FileStamp::Ignored();

int CommandExitStatus(int status) {
  if (WIFEXITED(status))
    return WEXITSTATUS(status);
  if (WIFSIGNALED(status))
    return 128 + WTERMSIG(status);
  return status;
}

static FileStamp Resolution(const DepNode& node, FileStamp timestamp) {
  return node.low_resolution ? timestamp.LowResolution() : timestamp;
}

class Executor {
  enum class NodeOutcome { Running, Succeeded, Built, Failed };
  struct NodeState {
    NodeOutcome outcome;
    FileStamp timestamp;
  };

 public:
  explicit Executor(Evaluator* ev,
                    bool parallel,
                    bool runtime_bootstrap,
                    bool remaking_includes)
      : ce_(ev),
        job_limit_(std::max(1, g_flags.num_jobs)),
        parallel_(parallel && job_limit_ > 1),
        runtime_bootstrap_(runtime_bootstrap),
        remaking_includes_(remaking_includes) {
    shell_ = ev->GetShell();
    shellflag_ = ev->GetShellFlag();
  }

  void ExplainNode(const DepNode& n,
                   FileStamp output_ts,
                   const char* reason,
                   const std::vector<Command>* expanded = nullptr,
                   const std::vector<bool>* groups = nullptr) {
    if (!g_flags.explain)
      return;
    std::vector<Command> commands;
    if (!expanded) {
      std::lock_guard<std::mutex> lock(eval_mu_);
      commands = ce_.Eval(n, output_ts);
      expanded = &commands;
    }
    std::lock_guard<std::mutex> lock(output_mu_);
    auto outdated = [&](const NamedDepNode& dep) -> const char* {
      FileStamp timestamp = FileStamp::Read(dep.second->output.c_str());
      {
        std::lock_guard<std::mutex> state_lock(state_mu_);
        const auto completed = done_.find(dep.second->output);
        if (completed != done_.end())
          timestamp = completed->second.timestamp;
      }
      if (dep.second->grouped && timestamp != FileStamp::Updated())
        timestamp = FileStamp::Read(dep.first.c_str());
      if (dep.second->is_phony)
        return "phony";
      if (IsWhatIf(dep.second->output))
        return "forced by -W";
      return timestamp > Resolution(n, output_ts) ? "newer or would be rebuilt"
                                                  : nullptr;
    };
    if (g_flags.json || g_flags.check_deps || g_flags.compdb) {
      std::vector<std::string> causes;
      if (!g_flags.compdb && !g_flags.check_deps)
        for (const auto& dep : n.deps)
          if (outdated(dep))
            causes.push_back(dep.first.str());
      InspectNode(n, reason, *expanded, causes, ce_.evaluator());
      return;
    }
    const Loc& source = n.rule_loc.filename ? n.rule_loc : n.loc;
    printf("Target: %s\n  Source: %s:%d\n  Decision: %s\n",
           n.lexical_output.c_str(),
           source.filename ? source.filename : "<input>", source.lineno,
           reason);
    if (n.vpath_provider.IsValid())
      printf("  VPATH provider: %s\n", n.vpath_provider.c_str());
    auto print_inputs = [](const char* label, const auto& inputs) {
      printf("  %s:", label);
      for (const auto& input : inputs)
        printf(" %s", input.first.c_str());
      printf("\n");
    };
    print_inputs("Prerequisites", n.deps);
    print_inputs("Order-only prerequisites", n.order_onlys);
    print_inputs("Validations", n.validations);
    if (groups) {
      for (size_t group = 0; group < groups->size(); ++group) {
        printf("  Double-colon group %zu: %s; prerequisites:", group + 1,
               !(*groups)[group] ? "up to date"
               : !n.DoubleColon().has_prerequisites[group]
                   ? "outdated (unconditional)"
                   : "outdated");
        for (Symbol input : n.DoubleColon().inputs[group])
          printf(" %s", input.c_str());
        printf("\n");
      }
    }
    for (const auto& dep : n.deps) {
      if (const char* why = outdated(dep))
        printf("  Outdated prerequisite: %s (%s)\n", dep.first.c_str(), why);
    }
    if (!n.cmds.empty()) {
      const Loc& loc = n.loc;
      printf("  Recipe source: %s:%d\n",
             loc.filename ? loc.filename : "<input>", loc.lineno);
    }
    printf("  Expanded recipe%s:\n", expanded->empty() ? " (empty)" : "");
    for (const Command& command : *expanded) {
      printf("    %s\n", command.cmd.c_str());
      if (IsRecursiveKatiCommand(command.cmd))
        printf(
            "    Recursive build: child Makefile evaluated at runtime; "
            "child graph is not flattened\n");
    }
    fflush(stdout);
  }

  const char* CheckCompiler(const DepNode& node,
                            FileStamp stamp,
                            const struct stat* output,
                            CompilerRecord* record,
                            std::vector<Command>* commands,
                            bool* expanded) {
    std::lock_guard<std::mutex> lock(eval_mu_);
    // Never run a Make function just to inspect a current recipe.
    if (!graph_capsule::CanInspectCompilerRecipe(node, ce_.evaluator()))
      return nullptr;
    *commands = ce_.Eval(node, stamp);
    *expanded = true;
    ScopedFileObservations observations(true, &ce_.observations());
    const char* reason = record->Check(
        node.output.str(), *commands, output,
        !node.depfile_var && g_flags.GraphOptimizationEnabled("depfiles"));
    if (record->tracked())
      ++compiler_checks_;
    return reason;
  }

  FileStamp TargetTime(Symbol target) {
    if (auto member = ArchiveMember::Parse(target.str())) {
      std::lock_guard<std::mutex> lock(index_mu_);
      return archives_.Timestamp(member);
    }
    return FileStamp::Read(target.c_str());
  }

  bool DependenciesAreCurrent(const DepNode& root,
                              FileStamp target,
                              const DepNode& skipped) {
    // Both traversals may skip a missing intermediate only when its
    // consumer will stay current. A forced recipe needs the input on disk.
    if (g_flags.always_make)
      return false;
    struct FreshnessVisit {
      const DepNode* node;
      FileStamp target;
      size_t edge;
    };
    std::unordered_set<Symbol> visiting;
    std::vector<FreshnessVisit> stack{{&root, target, 0}};
    while (!stack.empty()) {
      auto& visit = stack.back();
      const DepNode& node = *visit.node;
      const auto& groups = node.DoubleColon().has_prerequisites;
      if (!visit.edge &&
          (!visiting.insert(node.output).second || node.is_phony ||
           std::find(groups.begin(), groups.end(), false) != groups.end()))
        return false;
      const size_t edge = visit.edge++;
      // The parent schedules its own order-only inputs. The caller also
      // schedules those of the skipped node, even if a directory stamp is
      // missing or phony. Neither can make the parent stale. Keep checking
      // deeper inputs conservatively since the skipped subtree won't run.
      const size_t orders =
          &node == &root || &node == &skipped ? 0 : node.order_onlys.size();
      if (edge == node.deps.size() + orders) {
        visiting.erase(node.output);
        stack.pop_back();
        continue;
      }
      const bool order = edge >= node.deps.size();
      const DepNode& child =
          *(order ? node.order_onlys[edge - node.deps.size()] : node.deps[edge])
               .second;
      if (child.is_phony || IsWhatIf(child.output))
        return false;
      FileStamp stamp = TargetTime(child.output);
      if (stamp == kNotExist) {
        if (order || !child.intermediate ||
            (child.deps.empty() && child.cmds.empty()))
          return false;
        stamp = visit.target;
      } else {
        if (!order && stamp > visit.target)
          return false;
        stamp = Resolution(child, stamp);
      }
      stack.push_back({&child, stamp, 0});
    }
    // A changed command or an unverified output can force the consumer
    // even when every source timestamp is current. Both traversals must
    // retain the producer in that case.
    if (MayCompile(root)) {
      struct stat st;
      if (stat(root.output.c_str(), &st))
        return false;
      CompilerRecord record;
      std::vector<Command> commands;
      bool expanded = false;
      if (!S_ISDIR(st.st_mode) &&
          CheckCompiler(root, FileStamp::FromStat(st), &st, &record, &commands,
                        &expanded))
        return false;
    }
    return true;
  }

  struct Visit {
    explicit Visit(const DepNode& n) : node(n) {}
    const DepNode& node;
    NodeState* state = nullptr;
    std::optional<ScopedFrame> frame;
    FileStamp output = kNotExist;
    std::vector<Symbol> missing_intermediates;
    FileStamp latest = kIgnoredEdge;
    FileStamp skipped_for = kNotExist;
    // Serial :: entries share the original timestamp but each entry
    // visits its own prerequisites before expanding its recipe.
    size_t group = 0;
    size_t peer_message = 0;
    bool earlier_built = false;
    size_t scheduled = 0;
    size_t edge = 0;
    bool failed = false;
  };

  static void TraceComplete(const DepNode& node, const char* decision) {
    std::vector<std::string> dependencies;
    dependencies.reserve(node.deps.size() + node.order_onlys.size());
    for (const auto* edges : {&node.deps, &node.order_onlys})
      for (const auto& edge : *edges)
        dependencies.push_back(edge.second->output.str());
    g_flags.timeline->Complete(node.output.str(), decision,
                               std::move(dependencies));
  }

  NodeState Complete(const Visit& visit,
                     NodeOutcome outcome,
                     FileStamp timestamp) {
    if (g_flags.timeline)
      TraceComplete(visit.node, outcome == NodeOutcome::Built    ? "built"
                                : outcome == NodeOutcome::Failed ? "failed"
                                                                 : "current");
    std::lock_guard<std::mutex> lock(state_mu_);
    visit.node.execution_updated = timestamp == FileStamp::Updated();
    if (outcome == NodeOutcome::Built)
      built_intermediate_.insert(visit.missing_intermediates.begin(),
                                 visit.missing_intermediates.end());
    return *visit.state = {outcome, timestamp};
  }

  std::optional<NodeState> StartNode(Visit& visit,
                                     const char* needed_by,
                                     const DepNode* parent_node,
                                     const FileStamp* initial_timestamp) {
    const DepNode& n = visit.node;
    // Node references survive unordered_map rehash. Only a skipped serial
    // intermediate can erase its own entry instead of completing it.
    auto& state = visit.state;
    {
      std::lock_guard<std::mutex> lock(state_mu_);
      auto [found, inserted] = done_.try_emplace(
          n.output, NodeState{NodeOutcome::Running, kIgnoredEdge});
      state = &found->second;
      if (!inserted) {
        if (state->outcome != NodeOutcome::Running)
          return *state;
        // Serial traversal has exactly its ancestors running. Parallel
        // traversal already dropped back edges before admitting ready nodes.
        CHECK(!parallel_);
        WARN("omktr: Circular %s <- %s dependency dropped.",
             needed_by ? needed_by : "(null)", n.output.c_str());
        return NodeState{NodeOutcome::Succeeded, kIgnoredEdge};
      }
      n.execution_updated = false;
      if (cancel_requested_.load(std::memory_order_relaxed))
        return *state = {NodeOutcome::Failed, kNotExist};
    }
    // Evaluator tracing uses one process-global stack.  Parallel workers
    // cannot push/pop that stack concurrently; doing so corrupts the stack
    // and can crash while expanding pattern rules.  Recipe expansion remains
    // serialized below, and serial execution keeps the usual trace frames.
    if (!parallel_) {
      visit.frame.emplace(
          ce_.evaluator()->Enter(FrameType::EXEC, n.output.c_str(), n.loc));
    }
    if (n.expansion_messages) {
      PrintExpansion(n.expansion_messages->before);
      if (parallel_)
        for (const auto& message : n.expansion_messages->peers)
          PrintExpansion(message.second);
    }
    const auto& messages = n.DoubleColon().expansion_messages;
    if (!messages.empty()) {
      PrintExpansion(messages.front());
      if (!SeparateGroups(n))
        for (size_t i = 1; i < messages.size(); ++i)
          PrintExpansion(messages[i]);
    }
    FileStamp& output_ts = visit.output;
    // A phony target never takes its age (including for $?) from disk.
    if (!n.is_phony)
      output_ts = initial_timestamp ? *initial_timestamp : TargetTime(n.output);
    if (!n.is_phony && output_ts == kNotExist && n.vpath_provider.IsValid())
      output_ts = TargetTime(n.vpath_provider);

    if (remaking_includes_ && output_ts.exists() &&
        access(n.output.c_str(), R_OK) && errno == EACCES)
      output_ts = kNotExist;
    if (!remaking_includes_ && ce_.evaluator()->RemadeInclude(n.output))
      return Complete(visit, NodeOutcome::Succeeded, output_ts);
    if ((!g_flags.old_files.empty() &&
         MatchesFile(n.output, g_flags.old_files)) ||
        (IsWhatIf(n.output) && n.deps.empty() && n.order_onlys.empty())) {
      ExplainNode(
          n, output_ts,
          IsWhatIf(n.output) ? "assumed new by -W" : "kept unchanged by -o");
      return Complete(visit, NodeOutcome::Succeeded, output_ts);
    }
    // Cleanup ownership is a property of each path before the recipe,
    // independent of the oldest timestamp used to schedule the group.
    if (n.intermediate && !n.precious && !output_ts.exists())
      visit.missing_intermediates.push_back(n.output);
    if (n.intermediate_peers)
      for (Symbol peer : *n.intermediate_peers)
        if (!FileStamp::Read(peer.str()).exists())
          visit.missing_intermediates.push_back(peer);
    if (n.grouped)
      for (Symbol peer : n.implicit_outputs)
        output_ts = std::min(output_ts, FileStamp::Read(peer.c_str()));

    // GNU make does not regenerate a missing implicit intermediate merely
    // because it cleaned that file after an earlier successful build. If an
    // existing parent is newer than every source beneath the intermediate,
    // let the parent use its own timestamp without recreating the chain.
    if (!parallel_ && n.intermediate && output_ts == kNotExist && parent_node &&
        !parent_node->is_phony) {
      const FileStamp parent_ts = parent_node->vpath_provider.IsValid()
                                      ? TargetTime(parent_node->vpath_provider)
                                      : TargetTime(parent_node->output);
      if (parent_ts != kNotExist &&
          DependenciesAreCurrent(*parent_node,
                                 Resolution(*parent_node, parent_ts), n)) {
        ExplainNode(n, output_ts,
                    "missing intermediate is not needed by current parent");
        visit.skipped_for = parent_ts;
        return std::nullopt;
      }
    }

    LOG("ExecNode: %s for %s", n.output.c_str(),
        needed_by ? needed_by : "(null)");

    if (!n.has_rule && output_ts == kNotExist && !n.is_phony) {
      ExplainNode(n, output_ts, "missing input with no producing rule");
      // Several dependency checks can already be in flight when the first
      // fatal error requests cancellation.  Report only that first missing
      // prerequisite unless keep-going mode explicitly asks for all errors.
      const bool report_missing_target =
          g_flags.keep_going ||
          !cancel_requested_.exchange(true, std::memory_order_relaxed);
      if (report_missing_target && ReportFailure(n)) {
        const char* stop =
            g_flags.keep_going && !remaking_includes_ ? "" : "  Stop.";
        if (needed_by)
          fprintf(stderr,
                  "omktr: *** No rule to make target '%s', needed by '%s'.%s\n",
                  n.output.c_str(), needed_by, stop);
        else
          fprintf(stderr, "omktr: *** No rule to make target '%s'.%s\n",
                  n.output.c_str(), stop);
      }
      failed_.store(true, std::memory_order_relaxed);
      return Complete(visit, NodeOutcome::Failed, kNotExist);
    }
    return std::nullopt;
  }

  void ObserveChild(Visit& visit,
                    const NamedDepNode& d,
                    bool order_only,
                    NodeState child,
                    bool ignored = false) {
    auto& latest = visit.latest;
    FileStamp ts = child.timestamp;
    if (!visit.node.wait_barrier || !g_flags.keep_going)
      visit.failed |= child.outcome == NodeOutcome::Failed;
    if (!ignored) {
      // Multi-output pattern rules share one producer node, but each
      // prerequisite still names its own file. A sibling output can change
      // while the producer's chosen output keeps its old timestamp (glibc's
      // subdirectory stamps do this). Observe that file after the producer
      // completes instead of substituting the chosen output's timestamp.
      if (!order_only && !d.second->is_phony && ts != FileStamp::Updated() &&
          (d.second->grouped || !(d.first == d.second->output))) {
        const FileStamp named_ts = FileStamp::Read(d.first.c_str());
        if (named_ts.exists())
          ts = named_ts;
      }
    }
    // Order-only prerequisites must be built before the recipe, but do
    // not participate in the timestamp comparison.  This includes
    // phony recursive submake barriers: GNU make does not rebuild a
    // library merely because such a prerequisite ran.
    if (!order_only) {
      if (MatchesFile(d.first, g_flags.old_files))
        return;
      if (d.second->is_phony || IsWhatIf(d.first))
        latest = FileStamp::Updated();
      else
        latest = std::max(latest, ts);
    }
  }

  // Only reorder traversal. Automatic variables, grouped outputs and
  // freshness decisions must still see the original dependency lists.
  template <typename T>
  void Shuffle(std::vector<T>* values) {
    if (g_flags.shuffle_reverse) {
      std::reverse(values->begin(), values->end());
    } else {
      if (!random_)
        random_ = std::make_unique<std::mt19937>(g_flags.shuffle_seed);
      std::shuffle(values->begin(), values->end(), *random_);
    }
  }

  // Filter cheap non-compiler targets before doing any evaluator work. Linking
  // with a compiler driver is covered by looking at object inputs as well.
  bool MayCompile(const DepNode& node) const {
    if (runtime_bootstrap_ || g_flags.generate_ninja || g_flags.is_touch ||
        node.cmds.empty() || node.is_phony || node.grouped || node.oneshell ||
        node.vpath_provider.IsValid() || !node.DoubleColon().inputs.empty())
      return false;
    if (ArchiveMember::Parse(node.output.str()))
      return false;
    if (GetExt(node.output.str()) == ".o")
      return true;
    for (const auto& input : node.deps) {
      auto ext = GetExt(input.first.str());
      if (ext == ".c" || ext == ".cc" || ext == ".cpp" || ext == ".cxx" ||
          ext == ".C" || ext == ".o" || ext == ".s" || ext == ".S")
        return true;
    }
    return false;
  }

  size_t ScheduleEdge(const DepNode& n, size_t edge) {
    const size_t count = n.deps.size() + n.order_onlys.size();
    if (count < 2 || n.is_notparallel || !n.wait_groups.empty() ||
        (!g_flags.ShuffleEnabled() &&
         (parallel_ || n.implicit_inputs.empty()))) {
      return edge < n.deps.size() ? edge + n.order_onlys.size()
                                  : edge - n.deps.size();
    }
    auto& order = orders_[&n];
    if (order.empty()) {
      order.resize(count);
      std::iota(order.begin(), order.end(), 0);
      std::rotate(order.begin(), order.begin() + n.order_onlys.size(),
                  order.end());
      if (g_flags.ShuffleEnabled()) {
        Shuffle(&order);
      } else {
        // Consider ordinary prerequisites first. A missing intermediate
        // is needed only if those checks require updating its parent.
        std::stable_partition(order.begin(), order.begin() + n.deps.size(),
                              [&](size_t index) {
                                return !Input(n, index).second->intermediate;
                              });
      }
    }
    return order[edge];
  }

  static const NamedDepNode& Input(const DepNode& n, size_t index) {
    return index < n.order_onlys.size() ? n.order_onlys[index]
                                        : n.deps[index - n.order_onlys.size()];
  }

  static void PrintExpansion(const std::string& message) {
    if (!message.empty()) {
      fputs(message.c_str(), stdout);
      fflush(stdout);
    }
  }

  bool SeparateGroups(const DepNode& n) const {
    return !parallel_ && !g_flags.explain && n.double_colon &&
           n.double_colon->inputs.size() > 1 && n.wait_groups.empty();
  }

  static bool GroupEdge(const DepNode& n, size_t group, size_t edge) {
    const auto& lists = edge < n.order_onlys.size()
                            ? n.DoubleColon().order_only_inputs
                            : n.DoubleColon().inputs;
    const Symbol name = Input(n, edge).first;
    if (std::find(lists[group].begin(), lists[group].end(), name) !=
        lists[group].end())
      return true;
    // Extra prerequisites and synthetic scheduling edges have no entry.
    return group == 0 &&
           std::none_of(lists.begin(), lists.end(), [&](const auto& members) {
             return std::find(members.begin(), members.end(), name) !=
                    members.end();
           });
  }

  void RunSerial(const DepNode& root) {
    ScopedVisitStack<Visit> stack;
    stack.emplace(root);
    auto result = StartNode(stack.top(), nullptr, nullptr, nullptr);
    while (true) {
      if (!result) {
        Visit& visit = stack.top();
        const DepNode& n = visit.node;
        const bool skipped = visit.skipped_for != kNotExist;
        if (n.expansion_messages) {
          auto& messages = n.expansion_messages->peers;
          while (visit.peer_message < messages.size() &&
                 messages[visit.peer_message].first <= visit.edge)
            PrintExpansion(messages[visit.peer_message++].second);
        }
        if (visit.edge < n.order_onlys.size() + (skipped ? 0 : n.deps.size())) {
          visit.scheduled = skipped ? visit.edge : ScheduleEdge(n, visit.edge);
          if (SeparateGroups(n) &&
              !GroupEdge(n, visit.group, visit.scheduled)) {
            ++visit.edge;
            continue;
          }
          stack.emplace(*Input(n, visit.scheduled).second);
          result = StartNode(stack.top(), n.output.c_str(), &n, nullptr);
          continue;
        }
        if (skipped) {
          // Another parent can still need the actual intermediate.
          done_.erase(n.output);
          result = NodeState{
              visit.failed ? NodeOutcome::Failed : NodeOutcome::Succeeded,
              visit.skipped_for};
        } else {
          result = FinishNode(visit, {});
          if (SeparateGroups(n) && result->outcome != NodeOutcome::Failed) {
            visit.earlier_built |= result->outcome == NodeOutcome::Built;
            if (++visit.group < n.DoubleColon().inputs.size()) {
              visit.edge = 0;
              visit.latest = kIgnoredEdge;
              visit.state->outcome = NodeOutcome::Running;
              const auto& messages = n.DoubleColon().expansion_messages;
              if (visit.group < messages.size())
                PrintExpansion(messages[visit.group]);
              result.reset();
              continue;
            }
            if (visit.earlier_built) {
              result->outcome = NodeOutcome::Built;
              *visit.state = *result;
            }
          }
        }
      }
      stack.pop();
      if (stack.empty())
        return;
      Visit& parent = stack.top();
      ObserveChild(parent, Input(parent.node, parent.scheduled),
                   parent.scheduled < parent.node.order_onlys.size(), *result);
      ++parent.edge;
      result.reset();
    }
  }

  void RunReadyNode(const DepNode& n,
                    const char* needed_by,
                    const FileStamp& timestamp,
                    const std::function<void()>& admitted) {
    Visit visit(n);
    if (StartNode(visit, needed_by, nullptr,
                  n.after_wait ? nullptr : &timestamp))
      return;
    const auto ignored_parent = ignored_inputs_.find(n.output);
    auto visit_child = [&](const auto& d, bool order_only) {
      if (ignored_parent != ignored_inputs_.end()) {
        const auto input = ignored_parent->second.find(d.second->output);
        if (input != ignored_parent->second.end()) {
          ObserveChild(visit, d, order_only,
                       {NodeOutcome::Succeeded, input->second}, true);
          return;
        }
      }
      const auto completed = done_.find(d.second->output);
      CHECK(completed != done_.end() &&
            completed->second.outcome != NodeOutcome::Running);
      ObserveChild(visit, d, order_only, completed->second);
    };
    {
      // The ready queue guarantees all these states are terminal. Acquire
      // once per parent instead of contending once per included header.
      std::lock_guard<std::mutex> lock(state_mu_);
      for (const auto& d : n.order_onlys)
        visit_child(d, true);
      for (const auto& d : n.deps)
        visit_child(d, false);
      if (ignored_parent != ignored_inputs_.end()) {
        auto orders = inherited_orders_.find(n.output);
        if (orders != inherited_orders_.end())
          for (const auto& d : orders->second)
            visit_child(d, true);
      }
    }
    FinishNode(visit, admitted);
  }

  NodeState FinishNode(Visit& visit, const std::function<void()>& admitted) {
    const DepNode& n = visit.node;
    FileStamp output_ts = visit.output;
    FileStamp latest = visit.latest;
    if (visit.failed) {
      failed_.store(true, std::memory_order_relaxed);
      return Complete(visit, NodeOutcome::Failed, output_ts);
    }

    if (n.library_provider.IsValid() && !output_ts.exists()) {
      auto library_ts = FileStamp::Read(n.library_provider.str());
      if (library_ts.exists()) {
        WarnRecipeAlias(n.output, n.library_provider, n.loc);
        return Complete(visit, NodeOutcome::Succeeded, library_ts);
      }
    }

    // Recursive Kati recipes are different: their visible output is often an
    // already-existing directory, while the recipe creates an aggregate file
    // below it. Ordinary targets can take the timestamp fast path without
    // expanding their recipes, as in the original lazy executor behavior.
    struct stat output_stat;
    bool have_output = !n.is_phony && !n.cmds.empty() &&
                       stat(n.output.c_str(), &output_stat) == 0;
    const bool output_is_directory =
        have_output && S_ISDIR(output_stat.st_mode);

    // Separate submakes may discover the same timestamp-based producer
    // after the parent graph was scheduled. Hold ownership through the
    // recipe and re-stat even if our earlier snapshot appeared current.
    // Phony and action-only rules have no such shared freshness contract.
    const bool shared_output = g_flags.make_level > 0 && !n.is_phony &&
                               !output_is_directory && !n.cmds.empty() &&
                               latest.exists() && !n.vpath_provider.IsValid();
    // A member target has a distinct logical timestamp, but ar replaces
    // the entire file. Coordinate writers using the archive's physical name.
    const auto member = ArchiveMember::Parse(n.output.str());
    std::unique_lock<std::mutex> writer;
    if (parallel_ && !archive_locks_.empty() && !n.cmds.empty()) {
      auto lock = archive_locks_.find(
          member ? member.archive : std::string_view(n.output.str()));
      if (lock != archive_locks_.end())
        writer = std::unique_lock<std::mutex>(lock->second);
    }
    Symbol owner = n.output;
    if (shared_output && n.grouped)
      for (Symbol peer : n.implicit_outputs)
        if (peer.str() < owner.str())
          owner = peer;
    auto ownership =
        shared_output ? LockSiblingOutput(
                            member ? std::string(member.archive) : owner.str(),
                            g_flags.make_level)
                      : ScopedFd(-1);
    if (ownership.get() >= 0) {
      have_output = stat(n.output.c_str(), &output_stat) == 0;
      output_ts = member        ? TargetTime(n.output)
                  : have_output ? FileStamp::FromStat(output_stat)
                                : kNotExist;
      if (n.grouped)
        for (Symbol peer : n.implicit_outputs)
          output_ts = std::min(output_ts, FileStamp::Read(peer.str()));
    }
    if (Cancelled())
      return Complete(visit, NodeOutcome::Failed, output_ts);

    const char* compiler_reason = nullptr;
    bool expanded = false;
    std::vector<Command> commands;
    CompilerRecord record;
    if (!output_is_directory && MayCompile(n))
      compiler_reason =
          CheckCompiler(n, output_ts, have_output ? &output_stat : nullptr,
                        &record, &commands, &expanded);
    const bool command_changed = compiler_reason != nullptr;
    const bool forced =
        (command_changed || g_flags.always_make) && !n.cmds.empty();
    if (g_flags.trace_commands && !n.cmds.empty()) {
      const auto& loc = n.rule_loc.filename ? n.rule_loc : n.loc;
      std::lock_guard<std::mutex> lock(output_mu_);
      fprintf(stderr, "%s:%d: [level %d] %s: %s\n",
              loc.filename ? loc.filename : "<input>", loc.lineno,
              g_flags.make_level, n.output.c_str(),
              command_changed && output_ts.exists()
                  ? compiler_reason
                  : DecideFreshness(Resolution(n, output_ts), latest,
                                    n.is_phony, forced)
                        .explanation());
    }
    if (!forced &&
        !DecideFreshness(Resolution(n, output_ts), latest, n.is_phony)
             .dirty() &&
        !output_is_directory && n.DoubleColon().inputs.empty()) {
      ExplainNode(n, output_ts, "up to date", expanded ? &commands : nullptr);
      return Complete(visit, NodeOutcome::Succeeded, output_ts);
    }

    // Two missing timestamps compare equal, but a target with a recipe still
    // needs to run in that case. Expand recipes only after the fast path;
    // this also keeps expensive variable and shell-function evaluation out of
    // incremental no-op builds.
    auto double_colon_group_needs_build = [&](size_t group,
                                              FileStamp target_ts) {
      target_ts = Resolution(n, target_ts);
      if (forced || target_ts == kNotExist || n.is_phony ||
          !n.DoubleColon().has_prerequisites[group])
        return true;
      for (Symbol input : n.DoubleColon().inputs[group]) {
        if (MatchesFile(input, g_flags.old_files))
          continue;
        if (IsWhatIf(input))
          return true;
        for (const auto& dep : n.deps) {
          if (!(dep.first == input) && !(dep.second->lexical_output == input))
            continue;
          if (dep.second->is_phony)
            return true;
          std::lock_guard<std::mutex> lock(state_mu_);
          const auto completed = done_.find(dep.second->output);
          if (completed != done_.end() &&
              completed->second.timestamp > target_ts)
            return true;
        }
        if (FileStamp::Read(input.c_str()) > target_ts)
          return true;
      }
      return false;
    };
    std::vector<bool> group_needs_build;
    for (size_t group = 0; group < n.DoubleColon().inputs.size(); ++group)
      group_needs_build.push_back(
          (!SeparateGroups(n) || group == visit.group) &&
          double_colon_group_needs_build(group, output_ts));

    // Expand only the recipes of groups that were dirty before any recipe
    // runs. Expansion itself can invoke $(shell), $(file), or $(error).
    std::string bootstrap_owner, bootstrap_identity;
    if (!expanded) {
      std::lock_guard<std::mutex> lock(eval_mu_);
      std::unique_ptr<RuntimeRecipeReadCapture> capture;
      if (runtime_bootstrap_ && !g_flags.is_dry_run && !g_flags.is_question &&
          !g_flags.explain && !n.is_phony && !output_is_directory &&
          n.DoubleColon().inputs.empty()) {
        const std::string directory =
            g_flags.ninja_dir ? g_flags.ninja_dir : ".";
        std::error_code error;
        std::filesystem::create_directories(directory, error);
        if (error)
          ERROR("cannot create bootstrap recipe directory: %s",
                directory.c_str());
        std::vector<Command> metadata;
        AbsPath(directory + "/.kati_bootstrap-" + GraphDigest(n.output.str()),
                &bootstrap_owner);
        if (PrepareBootstrapReads(n, ce_.evaluator(), directory, &metadata)) {
          bootstrap_identity = "OMKTR_RECIPE1\n" + n.output.str();
          bootstrap_identity += '\0';
          bootstrap_identity += metadata.front().runtime_identity;
          WriteNinjaRecipeState(bootstrap_owner, bootstrap_identity);
          unlink((bootstrap_owner + ".reads-pending").c_str());
          capture.reset(
              new RuntimeRecipeReadCapture(metadata.front(), ce_.evaluator()));
        }
      }
      if (group_needs_build.empty() || g_flags.explain) {
        commands = ce_.Eval(n, output_ts);
      } else {
        for (size_t group = 0; group < group_needs_build.size(); ++group) {
          if (!group_needs_build[group])
            continue;
          auto group_commands = ce_.Eval(n, output_ts, group);
          commands.insert(commands.end(),
                          std::make_move_iterator(group_commands.begin()),
                          std::make_move_iterator(group_commands.end()));
        }
      }
      if (capture)
        capture->Finish(bootstrap_owner);
    }
    // An empty recipe can name a file produced by a recursive prerequisite.
    // glibc's `stamp: subdir_lib;` rules expose child outputs this way. Once
    // such a target needs updating, propagate its current timestamp rather
    // than the pre-build snapshot. An explicit ';' can leave a syntactic
    // command that expands to nothing, so inspect the evaluated commands.
    // Keep the original timestamp for real recipes and their $?, and retain
    // the earlier up-to-date path for unchanged/order-only prerequisites.
    if (commands.empty() && !n.is_phony &&
        (!n.deps.empty() || !n.order_onlys.empty())) {
      output_ts = TargetTime(n.output);
      if (output_ts == kNotExist && n.vpath_provider.IsValid())
        output_ts = TargetTime(n.vpath_provider);
    }
    // A directory is a normal timestamped target unless its recipe enters a
    // recursive make that may update files inside it without changing the
    // directory timestamp.  Keep that recursive case live, but do not rerun
    // ordinary directory-creation recipes such as `mkdir ../lib` on every
    // invocation.
    if (!forced && output_is_directory && n.DoubleColon().inputs.empty() &&
        output_ts != kNotExist && Resolution(n, output_ts) >= latest &&
        !n.is_phony &&
        std::none_of(commands.begin(), commands.end(), [](const Command& c) {
          return IsRecursiveKatiCommand(c.cmd);
        })) {
      ExplainNode(n, output_ts, "up to date (directory)", &commands);
      return Complete(visit, NodeOutcome::Succeeded, output_ts);
    }
    // GNU make considers a missing target with an explicit empty rule
    // updated for this invocation, even though no file was created.  Its
    // dependents must therefore rebuild on every invocation.
    const bool missing_empty_rule =
        n.has_rule && commands.empty() &&
        (output_ts == kNotExist ||
         (n.vpath_provider.IsValid() && !n.cmds.empty() &&
          TargetTime(n.output) == kNotExist));
    // An empty (%) rule defers archiving to its parent. The rebuilding
    // of this member still has to reach the parent's freshness test and $?.
    const bool deferred_member = member && commands.empty() &&
                                 !n.cmds.empty() &&
                                 latest > Resolution(n, output_ts);
    FileStamp logical_ts = missing_empty_rule || deferred_member
                               ? FileStamp::Updated()
                               : output_ts;

    if (n.vpath_provider.IsValid() && (n.is_phony || !n.cmds.empty())) {
      ScopedFilesystemEffect effect;
      n.vpath_discarded.store(true, std::memory_order_release);
      struct stat st;
      if (!g_flags.is_dry_run && !g_flags.is_question &&
          !PreservesVpathLink(commands, shell_, shellflag_) &&
          lstat(n.output.c_str(), &st) == 0 && S_ISLNK(st.st_mode) &&
          unlink(n.output.c_str()) != 0)
        PERROR("unlink %s", n.output.c_str());
    }

    if (g_flags.is_question) {
      const bool any_group_needs_build =
          std::any_of(group_needs_build.begin(), group_needs_build.end(),
                      [](bool needed) { return needed; });
      bool pending = g_flags.explain && n.is_phony;
      if (n.DoubleColon().inputs.empty() || any_group_needs_build) {
        for (const auto& command : commands) {
          if (pending && !g_flags.explain)
            break;
          if (!g_flags.explain && !g_flags.print_database &&
              !remaking_includes_ &&
              IsRecursiveKatiCommand(command.display_cmd)) {
            int status = QuerySubmake(command);
            if (status == 2) {
              failed_.store(true, std::memory_order_relaxed);
              return Complete(visit, NodeOutcome::Failed, output_ts);
            }
            pending |= status == 1;
          } else if (command.force_run && !remaking_includes_ &&
                     !g_flags.explain && !g_flags.print_database) {
            if (command.echo)
              printf("%s\n", command.display_cmd.c_str());
            saw_command_.store(true, std::memory_order_relaxed);
            const int status =
                CommandExitStatus(RunRecipe(command, true, admitted));
            if (status && !command.ignore_error) {
              if (status != 1) {
                if (n.loc.filename)
                  fprintf(stderr, "omktr: *** [%s:%d: %s] Error %d\n",
                          LOCF(n.loc), command.output.c_str(), status);
                else
                  fprintf(stderr, "omktr: *** [%s] Error %d\n",
                          command.output.c_str(), status);
                failed_.store(true, std::memory_order_relaxed);
                return Complete(visit, NodeOutcome::Failed, output_ts);
              }
              pending = true;
            }
          } else {
            pending = true;
          }
        }
      }
      if (pending) {
        needs_build_.store(true, std::memory_order_relaxed);
        logical_ts = FileStamp::Updated();
      }
      const char* reason =
          command_changed && output_ts.exists() ? compiler_reason
          : forced && !command_changed          ? "outdated: forced by -B"
          : n.is_phony || output_ts == kNotExist
              ? DecideFreshness(output_ts, latest, n.is_phony).explanation()
          : !group_needs_build.empty()
              ? (any_group_needs_build
                     ? "outdated: double-colon group is unconditional or has "
                       "an outdated prerequisite"
                     : "up to date: all double-colon groups are current")
          : output_ts < latest
              ? DecideFreshness(output_ts, latest, n.is_phony).explanation()
              : "outdated: recursive directory recipe";
      ExplainNode(n, output_ts, reason, &commands, &group_needs_build);
      return Complete(visit, NodeOutcome::Succeeded, logical_ts);
    }

    // Record that an out-of-date target is being rebuilt.  This is also
    // needed by the included-makefile bootstrap pass: an existing included
    // file may have a rule and be rebuilt even though it was not missing.
    // The caller uses this result to decide whether GNU make-style
    // re-evaluation is required.
    if (!commands.empty() && n.DoubleColon().inputs.empty())
      needs_build_.store(true, std::memory_order_relaxed);

    bool node_failed = false;
    bool ran_recipe = false;
    bool touch_output = false;
    bool ignored_failure = false;
    const bool dry_run = g_flags.is_dry_run;
    // Expansion (including export side effects) is complete. Only a real
    // command can leave a partial output for interruption cleanup.
    std::string output_stamp;
    const bool track_outputs =
        !dry_run && !n.is_phony &&
        !std::all_of(commands.begin(), commands.end(),
                     [&](const Command& c) { return IsNoop(c); });
    if (track_outputs && !n.precious)
      output_stamp = GetOutputStamp(n.output.str());
    std::vector<std::pair<Symbol, std::string>> peers;
    if (n.grouped && track_outputs)
      for (Symbol peer : n.implicit_outputs)
        if (!n.PreciousPeer(peer))
          peers.emplace_back(peer, GetOutputStamp(peer.str()));
    if (!dry_run)
      record.Prepare(&commands);
    for (const Command& command : commands) {
      if (command.double_colon_group != static_cast<size_t>(-1))
        needs_build_.store(true, std::memory_order_relaxed);
      if (Cancelled()) {
        node_failed = true;
        break;
      }
      saw_command_.store(true, std::memory_order_relaxed);
      if (g_flags.is_touch && !command.force_run) {
        touch_output = !n.is_phony && !output_is_directory;
        continue;
      }
      const bool recursive = IsRecursiveKatiCommand(command.cmd);
      if (dry_run) {
        std::lock_guard<std::mutex> lock(output_mu_);
        if (!command.cmd.empty())
          printf("%s\n", command.cmd.c_str());
        fflush(stdout);
        if (!command.force_run || g_flags.managed_arg || remaking_includes_)
          continue;
      } else if (command.echo && !command.cmd.empty()) {
        if (command.verbose)
          printf("%s\n", command.display_cmd.c_str());
        else
          printf("  BUILD   %s\n", command.output.c_str());
        fflush(stdout);
      }

      // A recursive recipe can also do work before or after the submake.
      // Charge the shell once. RunCommand lends its slot to the child, so
      // even a chain of submakes can make progress with just one slot.
      const double queued = g_flags.timeline ? GetMonotonicTime() : 0;
      std::unique_lock<std::mutex> recursive_lock;
      if (recursive || dry_run)
        recursive_lock = LockRecursiveCommand(n);
      if (Cancelled()) {
        node_failed = true;
        break;
      }
      int result;
      if (g_flags.timeline) {
        double started = 0;
        result = RunRecipe(command, !dry_run, [&] {
          started = GetMonotonicTime();
          if (admitted)
            admitted();
        });
        if (started)
          g_flags.timeline->Recipe(n.output.str(), queued, started,
                                   GetMonotonicTime(), recursive,
                                   CommandExitStatus(result));
      } else {
        result = RunRecipe(command, !dry_run, admitted);
      }
      ran_recipe = !dry_run;
      const bool interrupted =
          !dry_run && (GetBuildSignal() != 0 || WIFSIGNALED(result));
      if (result == 0 && !interrupted) {
        if (ran_recipe && record.tracked() && &command != &commands.back())
          record.FinishCommand(&command - commands.data());
        continue;
      }
      if (command.ignore_error && !interrupted) {
        ignored_failure = true;
        if (!dry_run)
          fprintf(stderr, "[%s] Error %d (ignored)\n", command.output.c_str(),
                  CommandExitStatus(result));
        continue;
      }
      // An interrupted Ninja parent can close the diagnostics pipe. Finish
      // cleanup before a write to stderr can terminate this submake.
      if (interrupted || n.delete_on_error) {
        if (!output_stamp.empty())
          DeleteChangedOutput(n.output.str(), output_stamp);
        for (const auto& peer : peers)
          DeleteChangedOutput(peer.first.str(), peer.second);
      }
      std::lock_guard<std::mutex> failure_lock(output_mu_);
      if (!dry_run && ReportFailure(n)) {
        if (n.loc.filename)
          fprintf(stderr, "omktr: *** [%s:%d: %s] Error %d\n", LOCF(n.loc),
                  command.output.c_str(), CommandExitStatus(result));
        else
          fprintf(stderr, "omktr: *** [%s] Error %d\n", command.output.c_str(),
                  CommandExitStatus(result));
        if (g_flags.trace_commands)
          fprintf(stderr, "    command: %s\n", command.cmd.c_str());
      }
      node_failed = true;
      failed_.store(true, std::memory_order_relaxed);
      if (!g_flags.keep_going)
        cancel_requested_.store(true, std::memory_order_relaxed);
      break;
    }

    if (touch_output && !node_failed) {
      if (dry_run) {
        std::lock_guard<std::mutex> lock(output_mu_);
        printf("touch %s\n", n.output.c_str());
      } else {
        ScopedFilesystemEffect effect;
        if (n.vpath_provider.IsValid()) {
          n.vpath_discarded.store(true, std::memory_order_release);
          struct stat st;
          if (lstat(n.output.c_str(), &st) == 0 && S_ISLNK(st.st_mode) &&
              unlink(n.output.c_str()) != 0)
            PERROR("unlink %s", n.output.c_str());
        }
        if (member) {
          std::lock_guard<std::mutex> lock(index_mu_);
          if (!archives_.Touch(member))
            ERROR("cannot touch archive member '%s'", n.output.c_str());
        } else {
          const int fd = open(n.output.c_str(), O_WRONLY | O_CREAT, 0666);
          if (fd < 0 || close(fd) != 0 ||
              utimensat(AT_FDCWD, n.output.c_str(), nullptr, 0) < 0)
            PERROR("touch %s", n.output.c_str());
        }
        ran_recipe = true;
      }
    }

    // An ignored error still cannot certify a previous compiler output.
    if (!g_flags.is_touch && ran_recipe && !node_failed && !ignored_failure &&
        record.tracked())
      record.Save(n.output.str());
    if (ran_recipe && !node_failed && !bootstrap_owner.empty()) {
      if (ignored_failure || bootstrap_identity.empty()) {
        // A previous dynamic recipe can no longer certify this output.
        if (unlink((bootstrap_owner + ".success").c_str()) && errno != ENOENT)
          ERROR("cannot retire bootstrap receipt: %s", bootstrap_owner.c_str());
      } else {
        CommitRuntimeRecipeReads(bootstrap_owner, bootstrap_identity);
        WriteNinjaRecipeState(bootstrap_owner + ".success", bootstrap_identity);
      }
    }
    if (ran_recipe && !node_failed && !dry_run && !n.grouped &&
        !visit.output.exists() && n.output_pattern.IsValid() &&
        n.loc.filename && !n.implicit_outputs.empty() &&
        FileStamp::Read(n.output.str()).exists()) {
      for (Symbol peer : n.implicit_outputs)
        if (!FileStamp::Read(peer.str()).exists())
          WARN_LOC(n.loc,
                   "warning: pattern recipe did not update peer target '%s'.",
                   peer.c_str());
    }
    FileStamp completed_ts =
        ran_recipe && !n.is_phony ? TargetTime(n.output) : logical_ts;
    // A successful recipe counts as updating its target for this invocation,
    // even if it deliberately leaves no file behind (Automake's force rules
    // are a common example).  Dependents must observe that logical update.
    if (dry_run && !commands.empty())
      completed_ts = FileStamp::Updated();
    if (ran_recipe && !node_failed && completed_ts == kNotExist)
      completed_ts = FileStamp::Updated();
    return Complete(visit,
                    node_failed  ? NodeOutcome::Failed
                    : ran_recipe ? NodeOutcome::Built
                                 : NodeOutcome::Succeeded,
                    completed_ts);
  }

  bool SawCommand() const {
    return saw_command_.load(std::memory_order_relaxed);
  }

  bool Cancelled() const {
    return cancel_requested_.load(std::memory_order_relaxed) ||
           GetBuildSignal();
  }

  int RunRecipe(const Command& command,
                bool acquire_job_token,
                const std::function<void()>& admitted) {
    try {
      const auto mode = g_flags.output_sync;
      auto run = [&](const std::function<void(std::string_view)>& output) {
        return RunCommand(
            command.shell.empty() ? shell_ : command.shell,
            command.shellflag.empty() ? shellflag_ : command.shellflag,
            command.cmd,
            mode == Flags::OutputSync::kNone ? RedirectStderr::NONE
                                             : RedirectStderr::STDOUT,
            nullptr, acquire_job_token, output, g_flags.make_level + 1,
            &command.environment, &command.unset_environment, {}, admitted,
            g_flags.jobserver_read >= 0 &&
                (command.force_run || IsRecursiveKatiCommand(command.cmd)));
      };
      auto emit = [this](std::string_view data) {
        std::lock_guard<std::mutex> lock(output_mu_);
        fwrite(data.data(), 1, data.size(), stdout);
        fflush(stdout);
      };
      if (mode == Flags::OutputSync::kNone)
        return run(emit);
      if (mode == Flags::OutputSync::kLine) {
        std::string pending;
        const int status = run([&](std::string_view data) {
          size_t end;
          while ((end = data.find('\n')) != std::string_view::npos) {
            pending.append(data.substr(0, end + 1));
            emit(pending);
            pending.clear();
            data.remove_prefix(end + 1);
          }
          pending.append(data);
          if (pending.size() > 65536) {
            emit(pending);
            pending.clear();
          }
        });
        if (!pending.empty())
          emit(pending);
        return status;
      }
      constexpr size_t kMemoryLimit = 1024 * 1024;
      std::unique_ptr<FILE, decltype(&fclose)> spool(nullptr, fclose);
      std::string buffered;
      const int status = run([&](std::string_view data) {
        if (spool == nullptr && buffered.size() + data.size() <= kMemoryLimit) {
          buffered.append(data);
          return;
        }
        auto write = [&](std::string_view bytes) {
          if (fwrite(bytes.data(), 1, bytes.size(), spool.get()) !=
              bytes.size())
            throw std::system_error(errno ? errno : EIO,
                                    std::generic_category(),
                                    "spool write failed");
        };
        if (!spool) {
          spool.reset(tmpfile());
          if (!spool)
            throw std::system_error(errno ? errno : EIO,
                                    std::generic_category(), "tmpfile failed");
          write(buffered);
          // Reuse this storage for replay.
          buffered.resize(8192);
        }
        write(data);
      });
      // A failed output callback has already stopped and reaped the process.
      // Preserve that status so interruption cleanup removes partial outputs.
      if (status != 0 && spool && ferror(spool.get()))
        return status;
      if (spool != nullptr && fseek(spool.get(), 0, SEEK_SET) != 0)
        throw std::system_error(errno ? errno : EIO, std::generic_category(),
                                "spool rewind failed");
      {
        std::lock_guard<std::mutex> lock(output_mu_);
        if (spool != nullptr) {
          size_t count;
          while (
              (count = fread(buffered.data(), 1, buffered.size(), spool.get())))
            fwrite(buffered.data(), 1, count, stdout);
        } else {
          fwrite(buffered.data(), 1, buffered.size(), stdout);
        }
        fflush(stdout);
      }
      if (spool && ferror(spool.get()))
        throw std::system_error(errno ? errno : EIO, std::generic_category(),
                                "spool read failed");
      return status;
    } catch (const std::system_error& error) {
      WARN("recipe output failure: %s", error.what());
      return 126 << 8;
    }
  }

  bool NeedsBuild() const {
    return needs_build_.load(std::memory_order_relaxed);
  }

  bool Failed() const {
    return failed_.load(std::memory_order_relaxed) || GetBuildSignal() != 0;
  }

  bool IsWhatIf(Symbol output) const {
    return MatchesFile(output, g_flags.what_if_files);
  }

  static bool MatchesFile(Symbol output,
                          const std::vector<std::string>& files) {
    return !files.empty() && Flags::MatchesFile(output, files);
  }

  // A failed optional include must not emit a fatal diagnosis. Associate
  // prerequisite failures with their required root before starting workers.
  bool ReportFailure(const DepNode& node) {
    if (!remaking_includes_)
      return true;
    std::lock_guard<std::mutex> lock(include_mu_);
    auto found = required_by_.find(&node);
    if (found == required_by_.end()) {
      if (g_flags.profile)
        fprintf(stderr, "omktr: optional include [%s] Error ignored\n",
                node.output.c_str());
      return false;
    }
    auto root = found->second;
    if (reported_includes_.insert(root).second) {
      for (const auto& inc : ce_.evaluator()->missing_includes())
        if (inc.required && TrimLeadingCurdir(inc.filename) == root.str())
          fprintf(stderr, "%s:%d: %s: %s\n", LOCF(inc.loc),
                  inc.filename.c_str(), strerror(inc.error));
    }
    return true;
  }

  void RunRoots(const std::vector<NamedDepNode>& original) {
    if (remaking_includes_) {
      for (const auto& [name, root] : original) {
        if (!(name == root->output) ||
            (!ce_.evaluator()->RequiredInclude(
                 Intern(TrimLeadingCurdir(name.str()))) &&
             std::none_of(g_flags.makefiles.begin(), g_flags.makefiles.end(),
                          [target = name](const char* f) {
                            return target.str() == TrimLeadingCurdir(f);
                          }) &&
             std::find(g_flags.targets.begin(), g_flags.targets.end(), name) ==
                 g_flags.targets.end()))
          continue;
        std::vector<const DepNode*> stack{root};
        while (!stack.empty()) {
          const auto* node = stack.back();
          stack.pop_back();
          if (required_by_.emplace(node, name).second)
            for (auto* edges : {&node->deps, &node->order_onlys})
              for (const auto& edge : *edges)
                stack.push_back(edge.second);
        }
      }
    }
    std::vector<NamedDepNode> reordered;
    if (g_flags.ShuffleEnabled() && original.size() > 1 &&
        !original.front().second->is_notparallel) {
      reordered = original;
      Shuffle(&reordered);
    }
    const auto& roots = reordered.empty() ? original : reordered;
    if (!parallel_) {
      for (const auto& root : roots)
        RunSerial(*root.second);
      return;
    }
    if (g_flags.automatic_jobs && roots.size() > 1 && !runtime_bootstrap_ &&
        !g_flags.ShuffleEnabled()) {
      // Resolve timestamps for the next goal only after the previous goal's
      // effects (e.g. clean) have completed. Keep shared prerequisites once.
      for (const auto& root : roots) {
        if (Cancelled())
          break;
        if (!done_.count(root.second->output))
          RunReadyGraph({root});
      }
    } else {
      RunReadyGraph(roots);
    }
  }

  bool TrackedCompiler() const { return compiler_checks_ != 0; }

  void Profile() const {
    size_t built = 0;
    for (const auto& item : done_)
      built += item.second.outcome == NodeOutcome::Built;
    fprintf(stderr,
            "Targets examined: %zu, rebuilt: %zu, compiler checks: %zu\n",
            done_.size(), built, compiler_checks_);
  }

  const std::unordered_set<Symbol>& BuiltIntermediates() const {
    return built_intermediate_;
  }

  void RecordRoot(const NamedDepNode& root, ExecResult* result) const {
    const auto it = done_.find(root.second->output);
    if (it == done_.end() || it->second.outcome == NodeOutcome::Failed)
      result->failed_roots.push_back(root.first);
    else if (it->second.timestamp == FileStamp::Updated() &&
             !root.second->cmds.empty())
      result->pending_roots.push_back(root);
  }

  bool WasBuilt(Symbol output) const {
    const auto node = done_.find(output);
    return node != done_.end() && node->second.outcome == NodeOutcome::Built;
  }

 private:
  bool IsNoop(const Command& command) const {
    return IsShellNoop(
        command.shell.empty() ? shell_ : command.shell,
        command.shellflag.empty() ? shellflag_ : command.shellflag,
        command.cmd);
  }

  void RunReadyGraph(const std::vector<NamedDepNode>& roots) {
    std::vector<const DepNode*> nodes;
    std::vector<const char*> needed_by;
    std::vector<FileStamp> timestamps;
    std::vector<ReadyTask> tasks;
    {
      // Seed the recipe cache before workers start. Effects invalidate the
      // snapshot, so later automatic variables still see rewritten inputs.
      ce_.BeginInputSnapshot();
      std::unordered_map<Symbol, size_t> ids;
      std::vector<unsigned char> colors;
      constexpr size_t completed = static_cast<size_t>(-1);
      // Compiler depfiles often give each header an empty rule. Existing
      // leaves can enter the immutable input snapshot without a ready task.
      auto source = [](const DepNode& node) {
        return !node.is_phony && node.cmds.empty() && node.deps.empty() &&
               node.order_onlys.empty() && node.validations.empty() &&
               node.implicit_outputs.empty() &&
               node.DoubleColon().inputs.empty() &&
               !node.vpath_provider.IsValid();
      };
      auto finish = [&](const DepNode& node, FileStamp stamp,
                        const char* reason) {
        if (g_flags.timeline)
          TraceComplete(node, reason);
        node.execution_updated = false;
        ce_.RememberSource(node.output, stamp);
        done_.emplace(node.output, NodeState{NodeOutcome::Succeeded, stamp});
        ids.emplace(node.output, completed);
        return completed;
      };
      auto add = [&](const DepNode* node, const char* parent) {
        struct stat metadata;
        const bool present =
            !node->is_phony && ObserveFile(node->output.c_str(), &metadata);
        FileStamp timestamp =
            present ? FileStamp::FromStat(metadata) : kNotExist;
        if (auto member = ArchiveMember::Parse(node->output.str())) {
          // Register before starting workers, so a whole-archive recipe
          // also joins the lock even if it was visited before the member.
          archive_locks_.try_emplace(std::string(member.archive));
          if (!node->is_phony)
            timestamp = TargetTime(node->output);
        }
        // The ready graph is assembled before any command runs. For a regular
        // file whose only inputs are already proved terminal we can complete
        // the ordinary timestamp decision here. Never bypass recursive
        // ownership, virtual times, or a dependency with scheduled work.
        if (present && S_ISREG(metadata.st_mode) && !node->cmds.empty() &&
            !node->deps.empty() && node->deps.size() <= 8 &&
            !g_flags.always_make && !g_flags.explain &&
            !g_flags.trace_commands && !MayCompile(*node) &&
            g_flags.what_if_files.empty() && g_flags.old_files.empty() &&
            !g_flags.make_level && !node->is_phony && !node->intermediate &&
            !node->vpath_provider.IsValid() && node->order_onlys.empty() &&
            node->validations.empty() && node->implicit_outputs.empty() &&
            node->DoubleColon().inputs.empty() &&
            std::all_of(
                node->deps.begin(), node->deps.end(), [&](const auto& edge) {
                  if (!(edge.first == edge.second->output) ||
                      edge.second->is_phony)
                    return false;
                  const auto it = done_.find(edge.first);
                  if (it == done_.end()) {
                    // Visit a previously unseen leaf exactly as the ordinary
                    // walk would. Missing files still need its full checks.
                    if (!source(*edge.second) || ids.count(edge.first))
                      return false;
                    struct stat st;
                    if (!ObserveFile(edge.first.c_str(), &st))
                      return false;
                    auto stamp = FileStamp::FromStat(st);
                    if (!stamp.exists())
                      return false;
                    finish(*edge.second, stamp, "source");
                    return !(stamp > Resolution(*node, timestamp));
                  }
                  return it->second.outcome == NodeOutcome::Succeeded &&
                         it->second.timestamp.exists() &&
                         !(it->second.timestamp > Resolution(*node, timestamp));
                })) {
          return finish(*node, timestamp, "current");
        }
        if (!g_flags.explain && timestamp.exists() && source(*node))
          return finish(*node, timestamp, "source");
        const size_t id = nodes.size();
        ids.emplace(node->output, id);
        nodes.push_back(node);
        needed_by.push_back(parent);
        tasks.emplace_back();
        colors.push_back(1);
        if (timestamp == kNotExist && node->vpath_provider.IsValid())
          timestamp = TargetTime(node->vpath_provider);
        timestamps.push_back(timestamp);
        return id;
      };
      COLLECT_STATS("executor ready graph");
      for (const auto& root : roots) {
        if (ids.count(root.second->output))
          continue;
        const size_t root_id = add(root.second, nullptr);
        if (root_id == completed)
          continue;
        std::vector<std::pair<size_t, size_t>> stack{{root_id, 0}};
        while (!stack.empty()) {
          if (GetBuildSignal())
            return;
          const size_t id = stack.back().first;
          const DepNode& node = *nodes[id];
          const size_t edge = stack.back().second++;
          const size_t inputs = node.order_onlys.size() + node.deps.size();
          const DepNode* child;
          if (edge < inputs) {
            child = Input(node, ScheduleEdge(node, edge)).second;
          } else {
            auto orders = inherited_orders_.find(node.output);
            if (orders == inherited_orders_.end() ||
                edge - inputs == orders->second.size()) {
              colors[id] = 2;
              stack.pop_back();
              continue;
            }
            child = orders->second[edge - inputs].second;
          }
          // A missing implicit intermediate can be unnecessary for one parent
          // but required by another. Store that decision on the edge, never as
          // a globally completed node.
          const FileStamp parent_time = timestamps[id];
          if (edge < inputs && child->intermediate && !node.is_phony &&
              parent_time != kNotExist &&
              TargetTime(child->output) == kNotExist) {
            if (DependenciesAreCurrent(node, Resolution(node, parent_time),
                                       *child)) {
              ignored_inputs_[node.output][child->output] = parent_time;
              if (!child->order_onlys.empty()) {
                auto& orders = inherited_orders_[node.output];
                orders.insert(orders.end(), child->order_onlys.begin(),
                              child->order_onlys.end());
              }
              continue;
            }
          }
          if (done_.count(child->output))
            continue;
          const auto found = ids.find(child->output);
          const bool discovered = found == ids.end();
          const size_t child_id =
              discovered ? add(child, node.output.c_str()) : found->second;
          if (child_id == completed)
            continue;
          if (!discovered && colors[child_id] == 1) {
            WARN("omktr: Circular %s <- %s dependency dropped.",
                 node.output.c_str(), child->output.c_str());
            ignored_inputs_[node.output][child->output] = kIgnoredEdge;
            continue;
          }
          tasks[id].dependencies.push_back(child_id);
          if (discovered)
            stack.emplace_back(child_id, 0);
        }
      }
    }
    RecordStatCounter("scheduler_nodes", nodes.size());
    done_.reserve(done_.size() + nodes.size());
    std::vector<double> completed;
    if (g_flags.timeline)
      completed.resize(nodes.size());
    const double began = g_flags.timeline ? GetMonotonicTime() : 0;
    const ReadyQueueStats stats = RunReadyQueue(
        // The caller and lazy workers share ready work. ProcessLease also
        // admits evaluation shells to the same job budget.
        tasks, static_cast<size_t>(job_limit_),
        [&](size_t id, const std::function<void()>& admitted) {
          if (g_flags.timeline) {
            // Each dependency publishes its finish before the ready queue
            // admits this callback. Include scheduler dispatch in queue time.
            const double dispatched = GetMonotonicTime();
            double ready = began;
            for (auto child : tasks[id].dependencies)
              ready = std::max(ready, completed[child]);
            g_flags.timeline->Dispatch(nodes[id]->output.str(), ready,
                                       dispatched);
          }
          RunReadyNode(*nodes[id], needed_by[id], timestamps[id], admitted);
          if (g_flags.timeline)
            completed[id] = GetMonotonicTime();
        },
        [&] {
          cancel_requested_.store(true, std::memory_order_relaxed);
          CancelBuildProcesses();
        });
    RecordStatCounter("scheduler_workers", stats.workers);
    RecordStatCounter("scheduler_inline_tasks", stats.inline_tasks);
    RecordStatMaximum("scheduler_peak_active", stats.peak_active);
  }

  std::unique_lock<std::mutex> LockRecursiveCommand(const DepNode& node) {
    std::unique_lock<std::mutex> lock(recursive_command_mu_, std::defer_lock);
    // A shared FIFO already limits the visible work across child executors.
    // Serializing independent recursive recipes as well prevents their small
    // subgraphs from filling that budget (notably Kbuild subdirectories).
    // Recursive recipes that publish the same grouped output set need local
    // serialization even with a shared FIFO: child graphs do not share target
    // ownership. Key by the complete output set so unrelated groups still run
    // in parallel.
    // Without a shared jobserver retain the conservative fallback: each
    // child otherwise has its own full local -j limit.
    if (!IsKatiJobserverAvailable()) {
      lock.lock();
    } else if (!node.implicit_outputs.empty()) {
      std::vector<int> outputs{node.output.val()};
      for (Symbol output : node.implicit_outputs)
        outputs.push_back(output.val());
      std::sort(outputs.begin(), outputs.end());
      outputs.erase(std::unique(outputs.begin(), outputs.end()), outputs.end());
      {
        std::lock_guard<std::mutex> guard(grouped_recursive_command_mu_);
        lock = std::unique_lock<std::mutex>(
            grouped_recursive_command_locks_[std::move(outputs)],
            std::defer_lock);
      }
      lock.lock();
    }
    return lock;
  }

  std::unique_ptr<std::mt19937> random_;
  std::unordered_map<const DepNode*, std::vector<size_t>> orders_;
  CommandEvaluator ce_;
  std::unordered_map<Symbol, NodeState> done_;
  std::unordered_map<Symbol, std::unordered_map<Symbol, FileStamp>>
      ignored_inputs_;
  std::unordered_map<Symbol, std::vector<NamedDepNode>> inherited_orders_;
  std::unordered_set<Symbol> built_intermediate_;
  ArchiveIndex archives_;
  std::mutex index_mu_;
  std::map<std::string, std::mutex, std::less<>> archive_locks_;
  std::mutex state_mu_;
  std::mutex eval_mu_;
  std::mutex output_mu_;
  std::mutex recursive_command_mu_;
  std::mutex grouped_recursive_command_mu_;
  std::map<std::vector<int>, std::mutex> grouped_recursive_command_locks_;
  int job_limit_;
  std::string shell_;
  std::string shellflag_;
  size_t compiler_checks_ = 0;
  std::atomic<bool> saw_command_{false};
  std::atomic<bool> needs_build_{false};
  std::atomic<bool> failed_{false};
  std::atomic<bool> cancel_requested_{false};
  bool parallel_;
  bool runtime_bootstrap_;
  bool remaking_includes_;
  std::unordered_map<const DepNode*, Symbol> required_by_;
  std::mutex include_mu_;
  std::unordered_set<Symbol> reported_includes_;
};

}  // namespace

void AnnounceNoWork(std::string_view target) {
  const char* verbose = getenv("KATI_VERBOSE");
  if (!g_flags.is_silent_mode && (!verbose || std::string_view(verbose) != "1"))
    printf("omktr: Nothing to be done for '%.*s'.\n", SPF(target));
}

// A small graph of messages and shell builtins has little work to
// overlap. The serial walk also preserves declaration order and can defer
// implicit intermediates until ordinary prerequisites have been visited.
static bool PreferSerialWalk(const std::vector<NamedDepNode>& roots) {
  if (roots.size() != 1 || g_flags.ShuffleEnabled())
    return false;
  const auto* root = roots.front().second;
  const bool automatic = g_flags.automatic_jobs && !g_flags.num_jobs_specified;
  const bool entries = root->DoubleColon().inputs.size() > 1;
  if (!automatic && !entries)
    return false;
  std::vector<const DepNode*> todo{root};
  std::unordered_set<const DepNode*> seen;
  size_t external = 0, children = 0;
  bool reports = false, intermediate = false;
  while (!todo.empty()) {
    auto* node = todo.back();
    todo.pop_back();
    if (!seen.insert(node).second)
      continue;
    if (seen.size() > 32 || node->deps.size() + node->order_onlys.size() > 32)
      return false;
    if (automatic && ArchiveMember::Parse(node->output.str()))
      return true;
    intermediate |= node->intermediate;
    reports |= node->expansion_messages != nullptr;
    if (node != root && !node->cmds.empty())
      ++children;
    for (const auto* cmd : node->cmds) {
      if (cmd->ReferencesMake())
        return false;
      auto prefix = TrimLeftSpace(cmd->LeadingLiteral());
      if (HasPrefix(prefix, "@"))
        prefix.remove_prefix(1);
      if (cmd->IsInfo() || HasPrefix(prefix, "echo ") ||
          HasPrefix(prefix, ": ") || prefix == ":" || cmd->IsEmptyDefinition())
        reports = true;
      else if (!node->intermediate)
        ++external;
    }
    for (auto* edges : {&node->deps, &node->order_onlys})
      for (const auto& edge : *edges)
        todo.push_back(edge.second);
  }
  // A single prerequisite job cannot run concurrently with the other
  // entries of a double-colon recipe, even with an explicit job limit.
  return (entries && children <= 1) ||
         (automatic &&
          ((reports && external <= 1) || (intermediate && external <= 2)));
}

// GNU Make prints removed intermediates in file table order. Use the
// Jenkins lookup3 string bucket (the initial table has 1024 slots) to
// avoid depending on libc++ iteration order or parallel completion order.
static uint32_t CleanupBucket(std::string_view path) {
  auto rotate = [](uint32_t word, unsigned bits) {
    return (word << bits) | (word >> (32 - bits));
  };
  uint32_t state[3] = {0xdeadbeef, 0xdeadbeef, 0xdeadbeef};
  size_t pos = 0;
  for (unsigned char c : path) {
    state[pos % 12 / 4] += uint32_t(c) << (8 * (pos % 4));
    if (++pos % 12 == 0) {
      unsigned i = 0;
      for (unsigned bits : {4, 6, 8, 16, 19, 4}) {
        auto& value = state[i % 3];
        auto& previous = state[(i + 2) % 3];
        value = (value - previous) ^ rotate(previous, bits);
        previous += state[(i + 1) % 3];
        ++i;
      }
    }
  }
  unsigned i = 2;
  for (unsigned bits : {14, 11, 25, 16, 4, 14, 24}) {
    auto& value = state[i % 3];
    auto previous = state[(i + 2) % 3];
    value = (value ^ previous) - rotate(previous, bits);
    ++i;
  }
  return (state[2] + (pos / 4) * 4) % 1024;
}

ExecResult Exec(const std::vector<NamedDepNode>& roots,
                Evaluator* ev,
                bool parallel,
                bool runtime_bootstrap,
                bool remaking_includes) {
  if (g_flags.explain)
    parallel = false;
  ScopedBuildSignals signals;
  for (const auto& root : roots) {
    if (root.second->is_notparallel) {
      parallel = false;
      break;
    }
  }
  if (parallel && !runtime_bootstrap && !remaking_includes &&
      PreferSerialWalk(roots))
    parallel = false;
  Executor executor(ev, parallel, runtime_bootstrap, remaking_includes);
  if (runtime_bootstrap) {
    // PrepareBootstrapReads publishes immutable recipe objects under eval_mu_.
    // Only the in-process evaluator consumes them before restart. Keep mutable
    // read observations and success receipts on their per-recipe path.
    GraphObjectBatch objects;
    executor.RunRoots(roots);
    // Join the workers before flushing the final partial batch. No generated
    // graph can refer to these objects until all barriers have completed.
    objects.Flush();
  } else {
    executor.RunRoots(roots);
  }
  bool removing = false;
  const auto& built = executor.BuiltIntermediates();
  std::vector<Symbol> cleanup(built.begin(), built.end());
  std::sort(cleanup.begin(), cleanup.end(), [](Symbol x, Symbol y) {
    auto a = CleanupBucket(x.str()), b = CleanupBucket(y.str());
    return a == b ? x.str() < y.str() : a < b;
  });
  for (Symbol output : cleanup) {
    ScopedFilesystemEffect effect;
    if (!unlink(output.c_str()) && !g_flags.is_silent_mode &&
        !g_flags.is_question) {
      printf("%s %s", removing ? "" : "rm", output.c_str());
      removing = true;
    }
  }
  if (removing)
    printf("\n");
  if (!remaking_includes && !executor.Failed() && !g_flags.is_question &&
      !g_flags.is_touch) {
    for (const auto& root : roots) {
      const auto& node = *root.second;
      if (executor.SawCommand() && (root.first == node.output || !node.grouped))
        continue;
      if (!node.is_phony && !node.cmds.empty()) {
        if (!g_flags.is_silent_mode)
          printf("omktr: '%s' is up to date.\n", root.first.c_str());
      } else {
        AnnounceNoWork(root.first.str());
      }
    }
  }
  ExecResult result{executor.NeedsBuild(),
                    executor.Failed(),
                    false,
                    executor.TrackedCompiler(),
                    {},
                    {}};
  for (const auto& root : roots) {
    result.roots_built |= executor.WasBuilt(root.second->output);
    if (remaking_includes)
      executor.RecordRoot(root, &result);
  }
  if (g_flags.profile && !remaking_includes)
    executor.Profile();
  return result;
}
