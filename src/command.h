// FORK MODIFICATION NOTICE (2026)
// Share staging checks for literal tool commands with progress messages.
// Reuse proven compiler recipe purity across equivalent live bindings.
// Retain bounded export values alongside their checked literal bindings.
// Share recipe metadata observations with compiler checks.
// Select prerequisite order and stem for the current double-colon recipe.
// Retain interned keys alongside the stable recipe export map.
// Separate included-makefile read tracking from Ninja command publication.
// Share the VPATH link preservation check between direct and Ninja recipes.
// Share prerequisite observations with the initial parallel graph walk.
// Track literal export revisions for unobserved no-op recipes.
// Retain ordered export names for one command evaluator.
// Capture checked recipe reads during the original producer inspection.
// Share recipe prefix parsing with direct scheduling.
// Use the runtime recipe log setting for its clock.
// Expose the per-publication check used by retained emission.
// Use typed, owner-checked preflight for component replay.
// Accept the generated runtime recipe's explicit full-context binding.
// Expose canonical runtime identity authority for sealed Ninja dispatch.
// Reuse checked persistent scoped safety within one request.
// Keep retained replay bindings and operation storage in the request budget.
// Declare owned scoped safety staging and checked replay.
// Expose request-owned scoped safety memoization to checked consumers.
// Reuse bounded request-local safety classes for checked typed roots.
// Bind retained safety classes to their checked graph and dictionary owner.
// Inspect current retained-producer recipes without materializing facades.
// Expose checked, component-level replay of immutable preparation programs.
// Reuse checked pure static command batches before ordinary preparation.
// Finalize default-off exact deferred recipe preparation records and metrics.
// Bind automatic variables to the current recursive recipe before inspection.
// Retain possible recursion when deferring recipe expansion for Ninja.
// Keep bounded nonrecursive expansions parallel while protecting recursive
// peers. Bind automatic variables to the active independent double-colon rule
// group. Pack recipe booleans together to avoid padding every expanded command.
// Own invocation state and publish coherent generations with typed freshness.
// Capture actual direct bootstrap reads for later deferred recipe identities.
// Expose private recipe snapshot and runtime evaluation helpers.
// Prepare sealed, build-owned runtime contexts for inherited recipe helpers.
// Expose generation-pinned recipe dispatch without changing legacy raw graphs.
// Share guarded export snapshots with shell functions and observed imports.
// Changed by the Openmktr fork, maintained by Rihards Paps and
// Haralds Paps.
// Changed build execution, evaluation, or portability for this fork.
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

#ifndef COMMAND_H_
#define COMMAND_H_

#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <memory_resource>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "fileutil.h"
#include "freshness.h"
#include "symtab.h"

struct DepNode;
class Evaluator;
class Value;
class Vars;
struct Command;
struct EmissionPublication;
struct EmissionRecord;
class CommandEvaluator;
namespace resolved_graph {
class ContextTable;
}
namespace graph_capsule {
struct ArenaGeneration;
struct StaticLaunchEnvironment {
  std::string bytes, snapshot, prefix, workspace_prefix;
};
std::string EncodeStaticLaunchEnvironment(const StaticLaunchEnvironment& value);
bool DecodeStaticLaunchEnvironment(std::string_view bytes,
                                   StaticLaunchEnvironment* result);
// Pure, conservative projection; unsupported variable implementations refuse.
bool CurrentStaticLaunchEnvironment(Evaluator* evaluator,
                                    std::string_view object_directory,
                                    std::string_view working_directory,
                                    StaticLaunchEnvironment* result);
std::string ExpectedRetainedEmissionOwner(
    std::string_view target,
    std::string_view directory,
    const std::unordered_set<std::string>& occupied);
bool RetainedEmissionPublicationCurrent(const EmissionRecord& record,
                                        const EmissionPublication& object,
                                        std::string_view expected_owner,
                                        std::string_view working_directory);
// Read-only current projection for request-owned demand revalidation. The
// caller compares only bindings actually consumed by its checked component.
bool CurrentGlobalProjection(
    Evaluator* evaluator,
    std::string* bytes,
    std::map<std::string, std::string, std::less<>>* definitions,
    const CommandEvaluator* automatic_owner = nullptr,
    std::optional<std::string_view> expected_added_r = std::nullopt);
// Prove that initializing CE cannot replace a user-defined automatic name.
bool AutomaticPreludeAvailable();
struct PreparedConsumer;
struct PreparedTemplate;
struct PreparationName;
using PreparedTemplateHandle = std::shared_ptr<const PreparedTemplate>;
std::optional<size_t> PreparedConsumerCapacityBound(
    const PreparedConsumer& consumer,
    const resolved_graph::ContextTable* expected_owner,
    size_t limit);
std::optional<size_t> PreparationNameCapacityBound(const PreparationName& name,
                                                   size_t limit);
// Persist only the counts as structural information. Epochs are meaningful
// only after the graph owner has revalidated them in this request; they are
// not a cross-process certificate. Every live and retained demand must be
// merged before using the result as an invocation-wide guard.
// Borrowed current inputs; the caller proves rule, scope, and input
// completeness. If requested, pure_replay is a stronger structural check only;
// complete demand, graph, scope and epoch authority remains the caller's duty.
enum class ProducerSafety { kSafe, kUnsafe, kUnknown };
struct ComponentMetadataSafety {
  Evaluator* evaluator = nullptr;
  uint64_t recipe_epoch = 0, effect_epoch = 0;
};
std::optional<ComponentMetadataSafety> PrepareComponentMetadataSafety(
    Vars* scope,
    Symbol lexical_output,
    Evaluator* evaluator);
struct RetainedSafetyInput {
  const std::vector<Value*>* commands = nullptr;
  Symbol lexical_output;
  bool has_actual_inputs = false;
  bool export_all = false;
};
struct RetainedSafetyDraft;
std::shared_ptr<const RetainedSafetyDraft> PrepareRetainedSafetyDraft(
    const std::vector<RetainedSafetyInput>& inputs,
    Evaluator* evaluator);
// The caller supplies the exact bytes of a checked, owned record after current
// declaration, ownership, scope, and whole-demand guards have passed.
bool FindRetainedComponentSafety(
    std::string_view record,
    const std::shared_ptr<const ArenaGeneration>& owner,
    Evaluator* evaluator);
bool StoreRetainedComponentSafety(
    std::string_view record,
    const std::vector<RetainedSafetyInput>& inputs,
    Evaluator* evaluator,
    const std::shared_ptr<const RetainedSafetyDraft>& draft = {});
bool CanInspectCompilerRecipe(const DepNode& node, Evaluator* evaluator);
ProducerSafety CurrentProducerSafety(
    const std::vector<Value*>& commands,
    Vars* scope,
    Symbol lexical_output,
    bool has_actual_inputs,
    bool export_all,
    Evaluator* evaluator,
    bool* pure_replay = nullptr,
    const ComponentMetadataSafety* metadata = nullptr,
    std::vector<std::string>* staged_reads = nullptr,
    bool* name_metadata_safe = nullptr);
// This memo owns exact expression bytes and only applies to one live graph
// owner and mutation epoch. Unsupported inputs use CurrentProducerSafety.
struct DirectSafetyClass {
  std::unique_ptr<char[]> expressions;
  size_t expression_bytes = 0;
  Symbol first_output;
};
struct DirectSafetyMemo {
  std::weak_ptr<const ArenaGeneration> owner;
  Evaluator* evaluator = nullptr;
  uint64_t variable_epoch = 0, recipe_epoch = 0, effect_epoch = 0;
  std::array<DirectSafetyClass, 8> classes;
  size_t count = 0, owned_bytes = 0;
};
bool CurrentDirectPureSafety(
    const std::vector<Value*>& commands,
    Symbol lexical_output,
    bool export_all,
    Evaluator* evaluator,
    const std::shared_ptr<const ArenaGeneration>& owner,
    DirectSafetyMemo* memo);
// Request-local authority; the caller must first validate the owned scope and
// complete demand. No evaluator or scope pointer survives the request.
struct ScopedSafetyMemo {
  struct Context {
    std::shared_ptr<const ArenaGeneration> owner;
    Evaluator* evaluator = nullptr;
    Vars* scope = nullptr;
    Symbol output{};
    uint64_t scope_token = 0, scope_revision = 0;
    uint64_t variable_epoch = 0, recipe_epoch = 0, effect_epoch = 0;
    std::string metadata, options;
    bool Matches(const Context& other) const;
    bool EpochsCurrent() const;
    bool Current() const;
  } context;
  struct Persistent {
    Context context;
    struct Read {
      std::string name;
      Symbol symbol{};
      Var* var = nullptr;
      uint64_t revision = 0;
    };
    std::vector<const Value*> commands;
    std::vector<Read> reads;
    std::string checked_scope;
  } persistent;
  std::string expressions;
};
bool CurrentScopedPureSafety(
    const std::vector<Value*>& commands,
    Vars* scope,
    Symbol lexical_output,
    bool export_all,
    Evaluator* evaluator,
    const std::shared_ptr<const ArenaGeneration>& owner,
    ScopedSafetyMemo* memo);
// Optional sidecar records contain value-owned scope and global projections.
// The caller must validate the current graph scope before attempting a hit.
bool StageScopedSafety(const std::vector<Value*>& commands,
                       Vars* scope,
                       std::string_view checked_scope,
                       Symbol lexical_output,
                       bool export_all,
                       Evaluator* evaluator,
                       bool* may_retain);
bool FindScopedSafety(const std::vector<Value*>& commands,
                      Vars* scope,
                      ScopedSafetyMemo* memo,
                      std::string_view checked_scope,
                      Symbol lexical_output,
                      bool export_all,
                      Evaluator* evaluator,
                      const std::shared_ptr<const ArenaGeneration>& owner);
struct ComponentSafetySummary {
  uint64_t safe = 0, unsafe = 0, unknown = 0;
  uint64_t recipe_epoch = 0, effect_epoch = 0;
};
bool MergeComponentSafety(ComponentSafetySummary* aggregate,
                          const ComponentSafetySummary& component);
bool ComponentSafetyAllowsReplay(const ComponentSafetySummary& aggregate,
                                 Evaluator* evaluator);
// Current rule/scope inputs are borrowed only for preflight. The graph owner
// must validate their correspondence to every demanded producer and boundary.
struct ReplayExpressionIdentity {
  ReplayExpressionIdentity(
      std::string_view filename,
      int lineno,
      std::string_view identity,
      std::pmr::memory_resource* storage = std::pmr::get_default_resource())
      : file(filename, storage), line(lineno), bytes(identity, storage) {}
  std::pmr::string file;
  int line;
  std::pmr::string bytes;
};
struct ProducerReplayInput {
  PreparedTemplateHandle prepared;
  // The resolver checks the ordered inputs and freshness before preflight.
  std::string_view output, lexical_name;
  bool inputs_validated = false;
  // Owned exact expression identities from the checked retained producer; the
  // graph callback must bind this list to the same immutable record owner.
  std::shared_ptr<const std::pmr::vector<ReplayExpressionIdentity>>
      expected_commands;
  const std::vector<Value*>* commands = nullptr;
  Vars* scope = nullptr;
  // A nonempty live scope is permitted only with a checked retained byte view
  // and a callback that revalidates its owner and mutation token.
  std::string_view checked_scope_bytes;
  std::function<bool()> scoped_current;
  Symbol lexical_output;
  bool has_actual_inputs = false;
  bool export_all = false;
};
struct PreparedReplayPlan;
using PreparedReplayHandle = std::shared_ptr<const PreparedReplayPlan>;
struct ValueOnlyNameCertificate;
using ValueOnlyNameHandle = std::shared_ptr<const ValueOnlyNameCertificate>;
// The callback rechecks the complete current demand and must not mutate Make
// state. The handle owns its operation names and demand owner; it is valid only
// in the creating session/evaluator and may be applied at most once.
PreparedReplayHandle PreflightPreparedReplay(
    const std::pmr::vector<ProducerReplayInput>& producers,
    std::shared_ptr<const void> demand_owner,
    uint64_t demand_generation,
    Evaluator* evaluator,
    uint64_t recipe_epoch,
    uint64_t effect_epoch,
    std::function<bool()> whole_demand_current,
    std::shared_ptr<std::pmr::memory_resource> storage = {});
bool ValidatePreparedReplay(const PreparedReplayHandle& plan,
                            const std::shared_ptr<const void>& demand_owner,
                            uint64_t demand_generation,
                            Evaluator* evaluator);
// The request-owned demand callback must cover every live/retained producer and
// ensure omitted names have no later Symbol consumer. This certificate fences
// observer-free recipe and prelude inspection; it does not bind graph edges.
ValueOnlyNameHandle CertifyValueOnlyNames(
    const PreparedReplayHandle& plan,
    const std::shared_ptr<const void>& demand_owner,
    uint64_t demand_generation,
    Evaluator* evaluator);
bool ValidateValueOnlyNames(const ValueOnlyNameHandle& certificate,
                            Evaluator* evaluator);
bool ApplyPreparedReplay(const PreparedReplayHandle& plan,
                         const std::shared_ptr<const void>& demand_owner,
                         uint64_t demand_generation,
                         Evaluator* evaluator);
bool PreparedReplayWasApplied(const PreparedReplayHandle& plan);

}  // namespace graph_capsule
// A parent's automatic-variable spelling consumes this recipe classification.
// Keep it in resolved child interfaces so an edit invalidates prepared parents.
bool RecipeIsVpathSourceAlias(const DepNode& node);
// Capture one Make environment without changing the evaluator process.
void GetMakeEnvironment(Evaluator* evaluator,
                        bool export_all,
                        std::vector<std::string>* values,
                        std::vector<std::string>* unsets);
bool DeferMakeExport(Evaluator* evaluator, Symbol name);

class RuntimeRecipeReadCapture {
 public:
  RuntimeRecipeReadCapture(const Command& command, Evaluator* evaluator);
  ~RuntimeRecipeReadCapture();
  void Finish(const std::string& owner);

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

struct RuntimeRecipeProfile {
  static double Now();
  double inspection_seconds = 0;
  double context_seconds = 0;
  double metadata_seconds = 0;
  double publish_seconds = 0;
  size_t inspections = 0;
  size_t deferred = 0;
};

bool PrepareBootstrapReads(const DepNode& node,
                           Evaluator* evaluator,
                           const std::string& directory,
                           std::vector<Command>* commands);
bool MakeRuntimeRecipe(const DepNode& node,
                       Evaluator* evaluator,
                       const std::string& directory,
                       RuntimeRecipeProfile* profile,
                       std::vector<Command>* commands,
                       bool lookup_only = false);
void FinishRuntimeRecipePreparations();
// This lookup precedes automatic-variable binding and ordinary constructors.
bool ReuseStaticRecipe(const DepNode& node,
                       Evaluator* evaluator,
                       const std::string& directory,
                       std::vector<Command>* commands);
void PrepareStaticRecipe(const DepNode& node,
                         CommandEvaluator* evaluator,
                         const std::string& directory,
                         RuntimeRecipeProfile* profile,
                         std::vector<Command>* commands);
int RunRuntimeRecipe(const char* path, bool admitted, const char* context);
// Expand in an observed, disposable helper without executing the recipe.
int WriteRuntimeImportEnvironment(const char* path, const char* output);
std::string RuntimeContextManifestPath(const std::string& graph);
std::string PinnedRecipeManifestPath(const std::string& graph);
bool PinnedRecipesSupported();
bool ReadPinnedRecipe(const std::string& target,
                      const std::string& state,
                      std::vector<std::string>* arguments);
void PrepareRuntimeContexts(const std::string& manifest);
void CommitRuntimeRecipeReads(const std::string& state_path,
                              const std::string& state);

struct CommandPrefixes {
  bool echo = true;
  bool ignore_error = false;
  bool force_run = false;

  std::string_view Parse(std::string_view line);
};

struct Command {
  explicit Command(Symbol o)
      : output(o), echo(true), ignore_error(false), force_no_subshell(false) {}
  Symbol output;
  std::string cmd;
  // Keep generated environment setup separate from the recipe syntax so
  // compiler inference and recursive-command recognition see the actual body.
  std::string environment_prefix;
  std::string display_cmd;
  std::string runtime_sidecar;
  std::string runtime_context;
  std::string runtime_identity;
  std::string shell;
  std::string shellflag;
  std::vector<std::string> environment;
  std::vector<std::string> unset_environment;
  bool echo;
  bool verbose = false;
  bool force_run = false;
  bool ignore_error;
  bool force_no_subshell;
  bool runtime_freshness_only = false;
  bool runtime_may_recurse = false;
  bool runtime_identity_proven = false;
  size_t double_colon_group = static_cast<size_t>(-1);
};

// A prerequisite can create a source link before a dummy recipe runs. Keep
// the link and its source timestamp for literal shell no-ops, but detach it
// before any recipe that might write through to the source tree.
inline bool PreservesVpathLink(const std::vector<Command>& commands,
                               std::string_view shell,
                               std::string_view flags) {
  if (commands.size() != 1)
    return false;
  const auto& command = commands.front();
  if (!command.runtime_sidecar.empty() ||
      (command.cmd != "true" && command.cmd != ":"))
    return false;
  if (!command.shell.empty())
    shell = command.shell;
  if (!command.shellflag.empty())
    flags = command.shellflag;
  return (shell == "/bin/sh" || shell == "/bin/bash") && flags == "-c";
}

bool StageIndependent(const Command& command, const std::string& output);

class CommandEvaluator {
 public:
  explicit CommandEvaluator(Evaluator* ev);
  ~CommandEvaluator();
  void BindAutomaticVariables(const DepNode& node);
  void EndAutomaticTarget();
  void BeginInputSnapshot();
  void RememberSource(Symbol input, FileStamp stamp);
  FileStamp InputTimestamp(Symbol input) const;
  std::vector<Command> Eval(const DepNode& n);
  std::vector<Command> Eval(const DepNode& n, FileStamp target_age);
  std::vector<Command> Eval(const DepNode& n,
                            FileStamp target_age,
                            size_t double_colon_group);
  const DepNode* current_dep_node() const { return current_dep_node_; }
  const std::vector<Symbol>& actual_inputs() const;
  const std::vector<Symbol>& first_mentions() const;
  std::string stem() const;
  const std::vector<Symbol>& order_only_inputs() const;
  FileStamp target_age() const { return target_age_; }
  Evaluator* evaluator() const { return ev_; }
  FileObservationCache& observations() { return observations_; }
  bool OwnsAutomaticBinding(Symbol name) const;
  bool found_new_inputs() const { return found_new_inputs_; }
  void set_found_new_inputs(bool val) { found_new_inputs_ = val; }

 private:
  Evaluator* ev_;
  const DepNode* current_dep_node_;
  size_t double_colon_group_ = static_cast<size_t>(-1);
  FileStamp target_age_;
  bool found_new_inputs_;
  void RecipeEnvironment(std::vector<std::string>* values,
                         std::vector<std::string>* unsets,
                         bool discard);
  std::vector<std::pair<Symbol, uint64_t>> literal_exports_;
  std::vector<std::string> literal_values_, literal_unsets_;
  std::map<std::string, char> export_names_;
  std::vector<Symbol> export_symbols_;
  std::vector<std::string> ambient_;
  uint64_t export_epoch_ = UINT64_MAX;
  FileObservationCache observations_;
  std::vector<FileStamp> source_stamps_;
  uint64_t source_epoch_ = 0;
  uint64_t filesystem_epoch_ = static_cast<uint64_t>(-1);
};

#endif  // COMMAND_H_
