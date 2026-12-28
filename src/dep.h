// FORK MODIFICATION NOTICE (2026)
// Track whether an explicit member has an active suffix for $*.
// Track aliases and ordered diagnostics for deferred and grouped prerequisites.
// Track per-member cleanup, wait ordering and deferred recipe inputs.
// Track protected sibling outputs independently of the selected target.
// Keep independent wait-list boundaries for double-colon entries.
// Resolve directory edges only as declared and retain explicit chain targets.
// Keep prerequisite ordering and stems local to each double-colon recipe.
// Share directory-aware pattern stems between recipes and second expansion.
// Keep the complete output set for explicit grouped actions.
// Move rebuilt plans as a unit while retaining published node identity.
// Drop the unused dependency debug declaration.
// Use the production ordered trace visitor for aggregate checks.
// Retire the unreachable tagged-root path and keep aggregate and live roots.
// Expose checked aggregate name and ordered observation contracts.
// Visit compact aggregate facts in original resolver occurrence order.
// Define tagged live or retained roots for graph consumers.
// Add checked terminal graph capsules and direct Ninja consumer reuse.
// Carry checked owned recipe inputs directly into preparation consumers.
// Bind semantic resolved results to exact shared immutable descriptors.
// Retain whether a target has a truncated whole-second timestamp.
// Allocate double-colon rule groups only for targets that use them.
// Store only the logical execution flag needed by recipe expansion.
// Return dependency storage to the graph's caller for bounded lifetimes.
// Changed by the Openmktr fork, maintained by Rihards Paps and
// Haralds Paps.
// Changed build execution, evaluation, or portability for this fork.
// Retain the originating rule separately from its recipe diagnostic location.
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

#ifndef DEP_H_
#define DEP_H_

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <memory_resource>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

#include "capsule_graph.h"
#include "freshness.h"
#include "loc.h"
#include "symtab.h"

class Evaluator;
class Rule;
class Value;
class Var;
class Vars;
class Frame;
struct ObservationRecord;
namespace graph_capsule {
struct Adopted;
struct AggregateRootRequest;
}  // namespace graph_capsule
namespace resolved_graph {
struct Node;
class ContextTable;
}  // namespace resolved_graph

typedef std::pair<Symbol, struct DepNode*> NamedDepNode;

struct AggregateResolvedRoot {
  std::string requested;
  std::shared_ptr<graph_capsule::AggregateRootRequest> request;
};
using ResolvedRoot = std::variant<NamedDepNode, AggregateResolvedRoot>;

// Checked graph names must be the current declarations' exact ordered inputs.
bool AggregateDeclaredNamesMatch(const capsule_arena::GraphHandle& action,
                                 const capsule_arena::GraphHandle& source,
                                 std::string_view declared_action,
                                 std::string_view declared_source);
bool AggregateTraceShape(const std::vector<ObservationRecord>& trace,
                         std::string_view root,
                         std::string_view action,
                         const std::vector<std::string_view>& sources,
                         bool builtin_probes = true);
bool VisitCompactAggregateTrace(
    std::string_view wire,
    std::string_view root,
    std::string_view action,
    const std::pmr::vector<std::string_view>& sources,
    const std::function<bool(const ObservationRecord&)>& visitor);

// Request-local whole-demand certificate. A materialized island or changed
// recipe/effect epoch revokes it; it is never persisted with graph pages.
struct CapsuleDemandSafety {
  bool valid = false;
  uint64_t recipe_epoch = 0;
  uint64_t effect_epoch = 0;
};
CapsuleDemandSafety& CurrentCapsuleDemandSafety();

// Ordinary resolution can replace the plan of an already published node.
void WarnRecipeAlias(Symbol alias, Symbol provider, const Loc& loc);

struct DepPlan {
  DepPlan(Symbol output, bool is_phony, bool is_restat);
  Symbol output;
  // The spelling used by make while expanding automatic variables and
  // recursive recipes.  |output| is the canonical spelling used by Ninja
  // edges and filesystem checks; these are distinct when a rule names a
  // target through a parent-relative alias such as dir/../child.
  Symbol lexical_output;
  // Existing source-tree copy of a rule-bearing logical target. The rule and
  // its prerequisites remain in the graph until execution decides freshness.
  Symbol vpath_provider;
  Symbol output_pattern;
  size_t ArchiveOpen() const;
  std::string Stem() const;
  std::vector<Value*> cmds;
  std::vector<NamedDepNode> deps;
  std::vector<NamedDepNode> order_onlys;
  std::vector<NamedDepNode> validations;
  bool has_rule;
  bool is_default_target;
  bool grouped = false;
  bool default_recipe = false;
  bool after_wait = false;
  bool defer_wait_failure = false;
  bool wait_barrier = false;
  std::unique_ptr<std::vector<Symbol>> intermediate_peers;
  bool is_notparallel;
  bool is_phony;
  bool is_restat;
  bool low_resolution = false;
  bool archive_suffix = false;
  bool delete_on_error;
  bool precious;
  bool intermediate;
  bool oneshell;
  bool ignore_errors;
  bool silent;
  bool export_all_variables;
  mutable bool execution_updated = false;
  std::vector<Symbol> implicit_outputs;
  std::unique_ptr<std::vector<Symbol>> precious_peers;
  bool PreciousPeer(Symbol peer) const {
    return precious_peers &&
           std::find(precious_peers->begin(), precious_peers->end(), peer) !=
               precious_peers->end();
  }
  void ProtectPeer(Symbol peer) {
    if (!precious_peers)
      precious_peers = std::make_unique<std::vector<Symbol>>();
    precious_peers->push_back(peer);
  }
  // Prerequisites contributed by the selected implicit rule. These are
  // distinct from explicit prerequisites merged onto the target and are
  // needed to identify files introduced by an implicit-rule chain.
  std::vector<Symbol> implicit_inputs;
  std::vector<Symbol> actual_inputs;
  std::vector<Symbol> actual_order_only_inputs;
  // Only merged rules can first mention a normal input as order-only.
  // $^ and $? then follow first mentions, while $< and $+ stay unchanged.
  std::unique_ptr<std::vector<Symbol>> first_mentions;
  // Double-colon rules retain independent prerequisite freshness and recipe
  // groups. Their recipes must not be merged into one always-run sequence.
  struct DoubleColonGroups {
    std::vector<std::vector<Symbol>> inputs;
    std::vector<std::vector<Symbol>> order_only_inputs;
    std::vector<std::vector<Symbol>> first_mentions;
    std::vector<std::string> stems;
    std::vector<std::string> expansion_messages;
    std::vector<bool> has_prerequisites;
    std::vector<size_t> for_cmd;
    std::vector<size_t> wait_boundaries;
  };
  const DoubleColonGroups& DoubleColon() const {
    return double_colon ? *double_colon : empty_double_colon;
  }
  DoubleColonGroups& MutableDoubleColon() {
    if (!double_colon)
      double_colon = std::make_unique<DoubleColonGroups>();
    return *double_colon;
  }
  std::unique_ptr<DoubleColonGroups> double_colon;
  inline static const DoubleColonGroups empty_double_colon{};
  // Shared automatic-variable contract: completed direct prerequisites retain
  // logical updates; serialized Ninja recipes retain phony prerequisite names.
  // Only decoded runtime recipes need serialized logical input lists.
  struct RuntimeInputs {
    std::vector<Symbol> phony;
    std::vector<Symbol> logical;
    std::vector<std::string> old_files;
    struct Resolution {
      Symbol path;
      bool substitute;
    };
    std::unordered_map<Symbol, Resolution> resolved;
  };
  std::unique_ptr<RuntimeInputs> runtime_inputs;
  std::vector<std::vector<Symbol>> wait_groups;
  std::vector<Symbol> actual_validations;
  Var* depfile_var;
  Var* ninja_pool_var;
  Var* tags_var;
  Loc rule_loc;
  Loc loc;
};

struct DepNode : DepPlan {
  using DepPlan::DepPlan;
  ~DepNode();

  // Additional Direct state is only allocated for deferred messages.
  struct ExpansionMessages {
    std::string before;
    std::vector<std::pair<size_t, std::string>> peers;
  };
  std::unique_ptr<ExpansionMessages> expansion_messages;
  Symbol directory_alias;
  Symbol library_provider;
  Vars* rule_vars = nullptr;
  std::shared_ptr<graph_capsule::Adopted> capsule;

  // Advisory exact-context-table identity, never a session Symbol ordinal.
  std::string resolved_result;
  // Checked immutable values remain alive through Ninja preparation. Consumers
  // expand only the projection they actually need, using its checked owner.
  mutable std::shared_ptr<const resolved_graph::Node> resolved_semantics;
  mutable std::shared_ptr<const resolved_graph::ContextTable>
      resolved_context_owner;
  std::array<uint64_t, 3> resolved_metadata_revisions{};
  uint64_t resolved_recipe_epoch = 0;
  // Direct execution sets this when a rule discards a previously usable
  // VPATH copy. Automatic variables must then retain the logical filename.
  mutable std::atomic<bool> vpath_discarded{false};
};

void MakeDep(Evaluator* ev,
             const std::vector<const Rule*>& rules,
             const std::unordered_map<Symbol, Vars*>& rule_vars,
             const std::vector<Symbol>& targets,
             std::vector<NamedDepNode>* nodes,
             std::vector<std::unique_ptr<DepNode>>* storage,
             bool main_graph = true);

void MakeDep(Evaluator* ev,
             const std::vector<const Rule*>& rules,
             const std::unordered_map<Symbol, Vars*>& rule_vars,
             const std::vector<Symbol>& targets,
             std::vector<ResolvedRoot>* nodes,
             std::vector<std::unique_ptr<DepNode>>* storage,
             bool main_graph = true);

bool IsSpecialTarget(Symbol output);

#endif  // DEP_H_
