// FORK MODIFICATION NOTICE (2026)
// Retain ordered contributions to pattern variables and immediate effects.
// Track interleaved pattern bindings and secondary-expansion messages.
// Separate active shell environment expansion from variable cycles.
// Remember required includes even when they already exist.
// Keep required and optional includes separate through the remake pass.
// Preserve the position of a directory spelling during goal selection.
// Expose the active rule when resuming a partially evaluated makefile.
// Record private scope semantics for graph reuse admission.
// Share bounded word indexes across repeated reads of simple variables.
// Bound reusable filter results to one evaluator and exact variable revisions.
// Allow immediate reads to borrow a simple reference after normal lookup.
// Skip per-expression stack sampling when statistics are disabled.
// Unwind iterative graph visits in scope order on errors.
// Borrow frame names until tracing needs an owned copy.
// Track active references by symbol number, including export recursion.
// Drop the write-only runtime export flag and uncalled shell joiner.
// Expose invocation-wide target-update presence for bounded safety proof.
// Fence prepared replay plans with evaluator lifetime identity.
// Expose exact VPATH provider observations and validation.
// Share checked capsule guards and compiled preparation obligations.
// Admit prepared commands only before targets with no pending scope updates.
// Initialize evaluation phases for restored runtime recipe evaluators.
// Own invocation state and publish coherent generations with typed freshness.
// Reuse VPATH results only within the same valid filesystem snapshot.
// Expose scoped lookup observation for successful runtime recipe identities.
// Bound recursive export expansion and retain recipe-local export-all state.
// Own replaced recipe-time target bindings until dependent scopes expire.
// Track and validate incremental evaluation, include proofs and imported Ninja
// graphs. Changed by the Openmktr fork, maintained by Rihards Paps and Haralds
// Paps. Changed build execution, evaluation, or portability for this fork.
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

#ifndef EVAL_H_
#define EVAL_H_

#include <errno.h>
#include <map>
#include <memory>
#include <set>
#include <stack>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "loc.h"
#include "stmt.h"
#include "symtab.h"

class Makefile;
class IncrementalEvaluator;
class Rule;
class Var;
class Vars;
struct ObservationRecord;
struct ObservationBlock;

class IncludeGraph;

enum RulesAllowed { RULES_ALLOWED = 0, RULES_WARNING = 1, RULES_ERROR = 2 };

enum FrameType {
  ROOT,        // Root node. Exactly one of this exists.
  PHASE,       // Markers for various phases of the execution.
  PARSE,       // Initial evaluation pass: include, := variables, etc.
  CALL,        // Evaluating the result of a function call
  FUNCALL,     // Evaluating a function call (not its result)
  STATEMENT,   // Denotes individual statements for better location reporting
  DEPENDENCY,  // Dependency analysis. += requires variable expansion here.
  EXEC,        // Execution phase. Expansion of = and rule-specific variables.
  NINJA,       // Ninja file generation
};

class Frame {
 public:
  // for the top-level Makefile
  Frame(FrameType type, Frame* parent, Loc loc, std::string_view name);

  FrameType Type() const { return type_; }
  Frame* Parent() const { return parent_; }
  const std::string& Name() const { return name_; }
  const Loc& Location() const { return location_; }
  const std::vector<std::unique_ptr<Frame>>& Children() const {
    return children_;
  }

  void PrintJSONTrace(FILE* f, int indent) const;

  void Add(std::unique_ptr<Frame> child);

 private:
  FrameType type_;
  Frame* parent_;
  std::string name_;
  Loc location_;
  std::vector<std::unique_ptr<Frame>> children_;
};

class ScopedFrame {
 public:
  ScopedFrame(Evaluator* ev, Frame* frame);
  // Frames are non-copyable, but Enter() returns one by value and callers
  // may need to own it indirectly when execution is optional.
  ScopedFrame(const ScopedFrame& other) = delete;
  ScopedFrame& operator=(const ScopedFrame&) = delete;
  ScopedFrame(ScopedFrame&& other) noexcept;
  ~ScopedFrame();

  Frame* Current() const { return frame_; }

 private:
  Evaluator* ev_;
  Frame* frame_;
};

// Containers need not destroy their elements in LIFO order. A failed visit
// must still pop evaluator frames and restore nested variable scopes in order.
template <class T, class Storage = std::vector<T>>
struct ScopedVisitStack final : std::stack<T, Storage> {
  ~ScopedVisitStack() {
    while (!this->empty())
      this->pop();
  }
};

class IncludeGraphNode {
  friend IncludeGraph;

 public:
  IncludeGraphNode(const Frame* frame);
  ~IncludeGraphNode();

 private:
  std::string filename_;
  std::set<std::string> includes_;
};

class IncludeGraph {
 public:
  IncludeGraph();
  ~IncludeGraph();

  void DumpJSON(FILE* output);
  void MergeTreeNode(const Frame* frame);

 private:
  std::map<std::string, std::unique_ptr<IncludeGraphNode>> nodes_;
  std::vector<const Frame*> include_stack_;
};

class Evaluator {
  friend class IncrementalEvaluator;
  friend ScopedFrame;

 public:
  Evaluator();
  ~Evaluator();
  // A weak identity fences request-local plans across evaluator destruction.
  std::weak_ptr<const void> ReplayLifetime() const { return replay_lifetime_; }

  IncrementalEvaluator* incremental_evaluator() { return incremental_.get(); }
  bool Start();
  void Finish();

  void EvalAssign(const AssignStmt* stmt);
  void EvalUndefine(const UndefineStmt* stmt);
  void EvalRule(const RuleStmt* stmt);
  void EvalCommand(const CommandStmt* stmt);
  void EvalIf(const IfStmt* stmt);
  bool EvalCondition(const IfStmt* stmt);
  char recipe_prefix() const { return recipe_prefix_; }
  bool HasActiveRule() const { return last_rule_ != nullptr; }
  void EvalInclude(const IncludeStmt* stmt);
  void EvalPreloads();
  void MarkRestart() { restarted_ = true; }
  void EvalVpath(const Value* expr);
  void SetVpath(std::string_view pattern,
                std::string_view directories,
                bool append = false,
                bool from_vpath = false);

  struct Vpath {
    std::string pattern;
    std::vector<std::string> directories;
    bool from_vpath = false;
  };

  const std::vector<Vpath>& vpaths() const { return vpaths_; }
  uint64_t vpath_revision() const { return vpath_revision_; }
  void RefreshVpath();
  std::string ResolveVpath(Symbol target) const;
  const std::string& VpathProviderCatalogue() const;
  bool CurrentProviderObservation(
      std::string_view lexical,
      std::string_view expected_context,
      ObservationRecord* current,
      bool record_regen = false,
      std::shared_ptr<const ObservationBlock>* ordered_reads = nullptr) const;
  bool ProviderObservationCurrent(const ObservationRecord& observation,
                                  bool record_regen = false) const;

  struct MissingInclude {
    std::string filename;
    Loc loc;
    bool required;
    int error = ENOENT;
  };

  const std::vector<MissingInclude>& missing_includes() const {
    return missing_includes_;
  }
  void MarkRemade(Symbol name) { remade_includes_.insert(name); }
  bool RemadeInclude(Symbol name) const { return remade_includes_.count(name); }
  void SetResolvingPrerequisites(bool active, std::string* messages = nullptr) {
    resolving_prerequisites_ = active;
    prerequisite_messages_ = messages;
  }
  std::string* PrerequisiteMessages() { return prerequisite_messages_; }
  bool RequiredInclude(Symbol name) const {
    return required_includes_.count(name);
  }
  const std::vector<std::string>& included_makefiles() const {
    return included_makefiles_;
  }
  void EvalExport(const ExportStmt* stmt);

  std::string_view EvalReference(Symbol name,
                                 std::string* out,
                                 uint64_t* borrowed_revision = nullptr);
  void FilterSimpleVariable(std::string_view pattern,
                            std::string_view text,
                            uint64_t revision,
                            std::string* out);
  void AppendWordRange(std::string_view text,
                       uint64_t revision,
                       size_t first,
                       size_t last,
                       std::string* out);
  size_t WordCount(std::string_view text, uint64_t revision);
  Var* LookupVar(Symbol name);
  // For target specific variables.
  Var* LookupVarInCurrentScope(Symbol name);

  // Equivalent to LookupVar, but doesn't mark as used.
  Var* PeekVar(Symbol name);

  std::string EvalVar(Symbol name);
  std::string EvalOperand(const Value* value);

  const Loc& loc() const { return loc_; }
  void set_loc(const Loc& loc) { loc_ = loc; }

  const std::vector<const Rule*>& rules() const { return rules_; }
  const std::unordered_map<Symbol, Vars*>& rule_vars() const {
    return rule_vars_;
  }
  using PatternHistory = std::vector<std::pair<size_t, Var*>>;
  Symbol LiteralScope(Symbol target) const {
    if (literal_scopes_.empty())
      return target;
    auto found = literal_scopes_.find(target);
    return found == literal_scopes_.end() ? target : found->second;
  }
  bool IsVariablePattern(Symbol target) const {
    return pattern_assignments_.count(target);
  }
  const PatternHistory* PatternAssignments(Symbol target, Symbol name) const {
    auto scope = pattern_assignments_.find(target);
    if (scope == pattern_assignments_.end())
      return nullptr;
    auto binding = scope->second.find(name);
    return binding == scope->second.end() ? nullptr : &binding->second;
  }
  const std::vector<Symbol>& rule_vars_order() const {
    return rule_vars_order_;
  }
  const std::unordered_map<Symbol, bool>& exports() const { return exports_; }
  uint64_t recipe_snapshot_epoch() const { return recipe_snapshot_epoch_; }
  bool CanSummarizePreparedOperations() const;
  bool PreparedReadSetSeen(const void* owner,
                           const void* scope,
                           const void* read_set);
  void set_recipe_reads(std::unordered_set<Symbol>* reads) {
    recipe_reads_ = reads;
  }
  void RestoreRecipeExport(Symbol name, bool exported) {
    exports_[name] = exported;
  }
  void ShellEnvironment(std::vector<std::string>* values,
                        std::vector<std::string>* unsets);
  bool BeginExport(Symbol name) {
    const size_t index = name.val();
    return (index >= symbols_for_eval_.size() || !symbols_for_eval_[index]) &&
           exporting_.insert(name).second;
  }
  void EndExport(Symbol name) { exporting_.erase(name); }
  bool recipe_export_all() const { return recipe_export_all_; }
  void set_recipe_export_all(bool value) { recipe_export_all_ = value; }
  bool export_all_variables() const { return export_all_variables_; }
  const std::unordered_set<Symbol>& cancelled_inherited_exports() const {
    return cancelled_inherited_exports_;
  }
  void RestoreCancelledInheritedExport(Symbol name) {
    cancelled_inherited_exports_.insert(name);
  }

  void PrintIncludeStack();
  void Error(const std::string& msg);

  bool has_private() const { return has_private_; }
  void in_bootstrap();
  void in_command_line();
  void in_toplevel_makefile();

  void set_current_scope(Vars* v) { current_scope_ = v; }
  void ApplyRecipeTargetUpdates(Symbol target);
  bool HasRecipeTargetUpdates(Symbol target) const {
    return recipe_target_updates_.count(target) != 0;
  }
  bool HasAnyRecipeTargetUpdates() const {
    return !recipe_target_updates_.empty();
  }
  Vars* current_scope() const { return current_scope_; }

  bool avoid_io() const { return avoid_io_; }
  void set_avoid_io(bool a) { avoid_io_ = a; }

  const std::vector<std::string>& delayed_output_commands() const {
    return delayed_output_commands_;
  }
  void add_delayed_output_command(const std::string& c) {
    delayed_output_commands_.push_back(c);
  }
  void clear_delayed_output_commands() { delayed_output_commands_.clear(); }

  static const SymbolSet& used_undefined_vars();

  int eval_depth() const { return eval_depth_; }
  void IncrementEvalDepth() { eval_depth_++; }
  void DecrementEvalDepth() { eval_depth_--; }

  ScopedFrame Enter(FrameType frame_type, std::string_view name, Loc loc);
  Frame* CurrentFrame() const {
    return stack_.empty() ? nullptr : stack_.back();
  };

  std::string GetShell();
  std::string GetShellFlag();

  // Parse the current value of .KATI_ALLOW_RULES
  RulesAllowed GetAllowRules();

  void CheckStack() {
    if (!lowest_stack_)
      return;
    void* addr = __builtin_frame_address(0);
    if (__builtin_expect(addr < lowest_stack_ && addr >= stack_addr_, 0)) {
      lowest_stack_ = addr;
      lowest_loc_ = loc_;
    }
  }

  void DumpStackStats() const;
  void DumpIncludeJSON(const std::string& filename) const;

  bool ExportDeprecated() const { return export_message_ && !export_error_; };
  bool ExportObsolete() const { return export_error_; };
  void SetExportDeprecated(std::string_view msg) {
    export_message_.reset(new std::string(msg));
  }
  void SetExportObsolete(std::string_view msg) {
    export_message_.reset(new std::string(msg));
    export_error_ = true;
  }

  void ProfileMakefile(std::string_view mk) {
    profiled_files_.emplace_back(std::string(mk));
  }

  bool IsEvaluatingCommand() const;
  void SetEvaluatingCommand(bool evaluating_command);

 private:
  Var* EvalRHS(Symbol lhs,
               Value* rhs,
               std::string_view orig_rhs,
               AssignOp op,
               bool is_override,
               bool* needs_assign);
  void DoInclude(const std::string& fname);
  void ConsiderDefaultGoal(const Rule& rule, size_t current_dir_index);

  bool IsTraced(Symbol& name) const;
  void TraceVariableLookup(const char* operation, Symbol& name, Var* var);
  void TraceVariableAssign(Symbol& name, Var* var);
  Var* LookupVarGlobal(Symbol name);

  // Equivalent to LookupVarInCurrentScope, but doesn't mark as used.
  Var* PeekVarInCurrentScope(Symbol name);

  void MarkVarsReadonly(Value* var_list);

  void EvalSkippedAssignment(AssignOp op, Value* rhs);
  void EvalRuleSpecificAssign(const std::vector<Symbol>& targets,
                              const SymbolSet& literals,
                              const RuleStmt* stmt,
                              const std::string_view& lhs_string,
                              size_t separator_pos);
  void SetExport(Symbol name, bool exported);

  std::unordered_map<Symbol, Vars*> rule_vars_;
  std::vector<Symbol> rule_vars_order_;
  std::unordered_map<Symbol, Symbol> literal_scopes_;
  std::unordered_map<Symbol, std::unordered_map<Symbol, PatternHistory>>
      pattern_assignments_;
  size_t pattern_assignment_count_ = 0;
  std::vector<const Rule*> rules_;
  std::unordered_map<Symbol, bool> exports_;
  std::unordered_set<Symbol> cancelled_inherited_exports_;
  bool export_all_variables_ = false;
  std::vector<bool> symbols_for_eval_;
  std::vector<bool> shell_inputs_;
  struct FilterResult {
    uint64_t revision = 0;
    std::string pattern;
    std::string result;
  };
  std::vector<FilterResult> filter_results_;
  struct WordIndex;
  WordIndex* GetWordIndex(std::string_view text, uint64_t revision);
  std::unique_ptr<WordIndex[]> word_indexes_;

  std::shared_ptr<const void> replay_lifetime_ = std::make_shared<const int>(0);
  std::unique_ptr<IncrementalEvaluator> incremental_;
  std::vector<std::unique_ptr<Var>> retired_recipe_variables_;
  std::unordered_map<Symbol, std::unordered_map<Symbol, Var*>>
      recipe_target_updates_;
  Rule* last_rule_;
  Vars* current_scope_;

  Loc loc_;
  // Runtime recipe helpers do not run the main bootstrap/command-line phases.
  bool is_bootstrap_ = false;
  bool has_private_ = false;
  bool preloading_ = false;
  char recipe_prefix_ = '\t';
  bool restarted_ = false;
  bool seeking_goal_ = true;
  std::vector<Symbol> goal_suffixes_;
  bool is_commandline_ = false;

  bool trace_;
  std::vector<Frame*> stack_;
  FILE* assignment_tracefile_;
  const char* assignment_sep_;

  std::vector<Loc> include_stack_;
  // The locations above describe include directives for diagnostics.  They
  // are not the names of the files currently being evaluated (an include
  // generated by $(eval) may retain the caller's location), so keep the
  // active file chain separately for cycle detection.
  std::vector<std::string> active_include_files_;
  bool resolving_prerequisites_ = false;
  std::string* prerequisite_messages_ = nullptr;
  std::unordered_set<Symbol> remade_includes_;
  std::vector<MissingInclude> missing_includes_;
  std::vector<std::string> included_makefiles_;
  std::unordered_set<Symbol> required_includes_;
  std::vector<Vpath> vpaths_;
  uint64_t vpath_revision_ = 0;
  mutable uint64_t vpath_catalogue_revision_ = 0;
  mutable bool vpath_catalogue_valid_ = false;
  mutable std::string vpath_catalogue_;
  mutable uint64_t vpath_resolution_token_ = 0;
  mutable size_t vpath_resolution_bytes_ = 0;
  mutable std::unordered_map<Symbol, std::string> vpath_resolutions_;
  void InvalidateVpathResolutions();
  std::string ResolveVpathUncached(std::string_view target,
                                   bool record_regen = true,
                                   bool* validation_ok = nullptr) const;

  bool avoid_io_;
  // This value tracks the nest level of make expressions. For
  // example, $(YYY) in $(XXX $(YYY)) is evaluated with depth==2.
  // This will be used to disallow $(shell) in other make constructs.
  int eval_depth_;
  bool secondary_expansion_;
  // Commands which should run at ninja-time (i.e., info, warning, and
  // error).
  std::vector<std::string> delayed_output_commands_;

  Symbol posix_sym_;
  Symbol export_all_sym_;
  bool is_posix_;

  void* stack_addr_;
  size_t stack_size_;
  void* lowest_stack_ = nullptr;
  Loc lowest_loc_;

  std::unique_ptr<std::string> export_message_;
  bool export_error_;

  std::vector<std::string> profiled_files_;

  bool is_evaluating_command_ = false;
  uint64_t recipe_snapshot_epoch_ = 0;
  std::set<std::tuple<const void*, const void*, const void*, uint64_t>>
      prepared_read_sets_;
  std::unordered_set<Symbol>* recipe_reads_ = nullptr;
  std::unordered_set<Symbol> exporting_;
  bool recipe_export_all_ = false;
};

#endif  // EVAL_H_
