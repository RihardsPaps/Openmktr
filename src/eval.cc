// FORK MODIFICATION NOTICE (2026)
// Reject rule definitions during deferred VPATH expansion.
// Retain overridden immediate effects and interleaved pattern appends.
// Expand archive target lists and preserve member names through VPATH.
// Retain assignment order, export modifiers and include remake decisions.
// Observe target binding precedence, wildcard targets and export recursion.
// Remember required includes even when they already exist.
// Resolve inherited target appends against the live parent binding.
// Remember which missing Makefiles require a diagnostic after remaking.
// Retain directory eligibility when inferring the goal from a ./ rule.
// Preserve append precedence and accept tabs between target variable modifiers.
// End included rules at the boundary of their own makefile.
// Choose goals during evaluation and load ordered MAKEFILES before normal
// files. Recognize explicit grouped target separators. Evaluate shell and
// escaped assignments and retain their recursive flavor. Copy wordlist ranges
// as one span, preserving internal separators. Index frequently searched word
// lists by position and literal prefix. Reuse small filter results only after
// evaluating both arguments normally. Keep diagnostics and usage tracking when
// borrowing a simple variable. Query the evaluating thread's stack bounds only
// for stack diagnostics. Reuse prerequisite symbols for matching dependency
// declarations. Preserve empty append semantics in command-line and
// target-specific scopes. Intern ordinary rule targets directly from their
// expanded text. Reuse precedence checks and defer trace work until requested.
// Remove unused statement logging and share inherited append construction.
// Share variable evaluation and preserve the legacy validation slot.
// Share rule comment scanning and borrow input while parsing.
// Report live VPATH calls with unresolved census keys.
// Freeze bounded target-scope identities during assignment merging.
// Invalidate recipe identity snapshots on rule and command mutations.
// Refresh provider observations in a fresh nested filesystem snapshot.
// Record exact VPATH provider and regeneration probe observations.
// Route effective scope writes through mutation-tracked binding operations.
// Share checked capsule guards and compiled preparation obligations.
// Reset both phase flags when entering top-level Makefile evaluation.
// Record VPATH readlink results for composable pure selection certificates.
// Read recursive expressions through the mutation-controlled variable API.
// Preserve export diagnostics, expansion boundaries and undefine attributes.
// Materialize empty definitions for standalone export/unexport directives.
// Skip symlink interpretation when no VPATH search is configured.
// Reuse exact VPATH resolutions within valid filesystem observation snapshots.
// Report the unique ordinary provider answers admitted to each snapshot.
// Own invocation state and publish coherent generations with typed freshness.
// Observe runtime recipe variable lookups without evaluating extra expressions.
// Preserve recipe snapshots and expose recipe-time target assignments.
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

// +build ignore

#include "eval.h"
#include "session.h"
struct UndefinedVariables {
  SymbolSet symbols;
};
#define used_undefined_vars_ (SessionService<UndefinedVariables>().symbols)
#include "incremental_eval.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <algorithm>
#include <iterator>
#include <numeric>

#include "archive.h"
#include "expr.h"
#include "fact_stats.h"
#include "file.h"
#include "file_cache.h"
#include "fileutil.h"
#include "func.h"
#include "graph_optimization.h"
#include "observation.h"
#include "parser.h"
#include "regen.h"
#include "resolved_graph.h"
#include "rule.h"
#include "stats.h"
#include "stmt.h"
#include "strutil.h"
#include "symtab.h"
#include "var.h"

namespace {

std::string RuleStateRecord(const Rule& rule) {
  std::string record;
  auto symbols = [&](const std::vector<Symbol>& values) {
    AppendGraphString(std::to_string(values.size()), &record);
    for (Symbol value : values)
      AppendGraphString(value.str(), &record);
  };
  symbols(rule.outputs);
  symbols(rule.inputs);
  symbols(rule.order_only_inputs);
  symbols(rule.output_patterns);
  symbols({});  // Legacy empty validations. Actual edges belong to RuleMerger.
  AppendGraphString(std::to_string(rule.wait_groups.size()), &record);
  for (const auto& group : rule.wait_groups)
    symbols(group);
  record += rule.is_double_colon ? '1' : '0';
  record += rule.is_suffix_rule ? '1' : '0';
  record += rule.secondary_expansion ? '1' : '0';
  record += rule.has_wait ? '1' : '0';
  AppendGraphString(rule.secondary_prerequisites, &record);
  AppendGraphString(rule.loc.filename ? rule.loc.filename : "", &record);
  AppendGraphString(std::to_string(rule.loc.lineno), &record);
  AppendGraphString(std::to_string(rule.cmd_lineno), &record);
  for (const Value* command : rule.cmds)
    AppendGraphString(command->IncrementalIdentity(), &record);
  return record;
}

}  // namespace

Frame::Frame(FrameType type, Frame* parent, Loc loc, std::string_view name)
    : type_(type), parent_(parent), name_(name), location_(loc) {
  CHECK((parent == nullptr) == (type == FrameType::ROOT));
}

void Frame::Add(std::unique_ptr<Frame> child) {
  children_.push_back(std::move(child));
}

void Frame::PrintJSONTrace(FILE* f, int indent) const {
  if (type_ == FrameType::ROOT) {
    return;
  }

  std::string indent_string = std::string(indent, ' ');
  std::string desc = name_;
  if (location_.filename != nullptr) {
    desc += StringPrintf(" @ %s", location_.filename);
    if (location_.lineno > 0) {
      desc += StringPrintf(":%d", location_.lineno);
    }
  }

  const char* comma = parent_->type_ == FrameType::ROOT ? "" : ",";
  fprintf(f, "%s\"%s\"%s\n", indent_string.c_str(), desc.c_str(), comma);
  parent_->PrintJSONTrace(f, indent);
}

ScopedFrame::ScopedFrame(Evaluator* ev, Frame* frame) : ev_(ev), frame_(frame) {
  if (!ev->trace_) {
    return;
  }

  ev_->stack_.back()->Add(std::unique_ptr<Frame>(frame));
  ev_->stack_.push_back(frame);
}

ScopedFrame::ScopedFrame(ScopedFrame&& other) noexcept
    : ev_(other.ev_), frame_(other.frame_) {
  other.ev_ = nullptr;
  other.frame_ = nullptr;
}

ScopedFrame::~ScopedFrame() {
  if (ev_ == nullptr || !ev_->trace_) {
    return;
  }

  CHECK(frame_ == ev_->stack_.back());
  ev_->stack_.pop_back();
}

IncludeGraphNode::IncludeGraphNode(const Frame* frame)
    : filename_(frame->Name()) {}

IncludeGraphNode::~IncludeGraphNode() {}

IncludeGraph::IncludeGraph() {}

IncludeGraph::~IncludeGraph() {}

void IncludeGraph::DumpJSON(FILE* output) {
  fprintf(output, "{\n");
  fprintf(output, "  \"include_graph\": [");
  bool first_node = true;

  for (const auto& node : nodes_) {
    if (first_node) {
      first_node = false;
      fprintf(output, "\n");
    } else {
      fprintf(output, ",\n");
    }

    fprintf(output, "    {\n");
    // TODO(lberki): Quote all these strings properly
    fprintf(output, "      \"file\": \"%s\",\n", node.first.c_str());
    fprintf(output, "      \"includes\": [");
    bool first_include = true;
    for (const auto& include : node.second->includes_) {
      if (first_include) {
        first_include = false;
        fprintf(output, "\n");
      } else {
        fprintf(output, ",\n");
      }

      fprintf(output, "        \"%s\"", include.c_str());
    }
    fprintf(output, "\n      ]\n");
    fprintf(output, "    }");
  }

  fprintf(output, "\n");
  fprintf(output, "  ]\n");
  fprintf(output, "}\n");
}

void IncludeGraph::MergeTreeNode(const Frame* frame) {
  if (frame->Type() == FrameType::PARSE) {
    std::unique_ptr<IncludeGraphNode>& graph_node = nodes_[frame->Name()];
    if (graph_node.get() == nullptr) {
      graph_node.reset(new IncludeGraphNode(frame));
    }

    if (!include_stack_.empty()) {
      IncludeGraphNode* parent_node =
          nodes_[include_stack_.back()->Name()].get();
      parent_node->includes_.insert(frame->Name());
    }
    include_stack_.push_back(frame);
  }

  for (const auto& child : frame->Children()) {
    MergeTreeNode(child.get());
  }

  if (frame->Type() == FrameType::PARSE) {
    include_stack_.pop_back();
  }
}

// Only retain offsets. A borrowed variable can disappear on the next
// evaluation, even when a later binding reuses its address.
struct Evaluator::WordIndex {
  struct Word {
    uint32_t offset;
    uint32_t length;
  };

  std::string_view At(std::string_view text, size_t i) const {
    return text.substr(words[i].offset, words[i].length);
  }

  bool Filter(std::string_view text,
              std::string_view pattern,
              std::string* out) {
    if (words.empty())
      return true;
    // Sorting is more expensive than splitting. Wait for repeated misses
    // in the small result cache before paying for it.
    if (sorted.empty()) {
      if (++searches < 16)
        return false;
      sorted.resize(words.size());
      std::iota(sorted.begin(), sorted.end(), 0u);
      std::sort(sorted.begin(), sorted.end(), [&](uint32_t a, uint32_t b) {
        return At(text, a) < At(text, b);
      });
    }
    const auto percent = pattern.find('%');
    const auto prefix = pattern.substr(0, percent);
    auto it = std::lower_bound(
        sorted.begin(), sorted.end(), prefix,
        [&](uint32_t i, std::string_view key) { return At(text, i) < key; });
    // Recover input order for narrow matches. Broad queries are cheaper
    // to scan directly, so bail out before writing any part of the result.
    uint32_t matches[64];
    size_t count = 0;
    const Pattern pat(pattern);
    for (; it != sorted.end(); ++it) {
      const auto word = At(text, *it);
      if (percent == std::string_view::npos ? word != prefix
                                            : !HasPrefix(word, prefix))
        break;
      if (pat.Match(word)) {
        if (count == std::size(matches))
          return false;
        matches[count++] = *it;
      }
    }
    std::sort(matches, matches + count);
    WordWriter writer(out);
    for (size_t i = 0; i < count; ++i)
      writer.Write(At(text, matches[i]));
    return true;
  }

  uint64_t revision = 0;
  unsigned reads = 0;
  unsigned searches = 0;
  bool oversized = false;
  std::vector<Word> words;
  std::vector<uint32_t> sorted;
};

Evaluator::Evaluator()
    : last_rule_(NULL),
      current_scope_(NULL),
      avoid_io_(false),
      eval_depth_(0),
      secondary_expansion_(false),
      posix_sym_(Intern(".POSIX")),
      export_all_sym_(Intern(".EXPORT_ALL_VARIABLES")),
      is_posix_(false),
      export_error_(false) {
  // Stack sampling is diagnostic only. On musl, finding the main thread's
  // stack bounds can probe the mapping one page at a time on every submake.
  if (g_flags.enable_stat_logs) {
#if defined(__APPLE__)
    stack_size_ = pthread_get_stacksize_np(pthread_self());
    stack_addr_ = (char*)pthread_get_stackaddr_np(pthread_self()) - stack_size_;
#else
    pthread_attr_t attr;
    CHECK(pthread_getattr_np(pthread_self(), &attr) == 0);
    CHECK(pthread_attr_getstack(&attr, &stack_addr_, &stack_size_) == 0);
    CHECK(pthread_attr_destroy(&attr) == 0);
#endif

    lowest_stack_ = (char*)stack_addr_ + stack_size_;
    LOG_STAT("Stack size: %zd bytes", stack_size_);
  }

  stack_.push_back(new Frame(FrameType::ROOT, nullptr, Loc(), "*root*"));

  incremental_ = std::make_unique<IncrementalEvaluator>(this);
  trace_ = g_flags.dump_variable_assignment_trace || g_flags.dump_include_graph;
  assignment_tracefile_ = nullptr;
  assignment_sep_ = "\n";
}

Evaluator::~Evaluator() {
  if (assignment_tracefile_ != nullptr && assignment_tracefile_ != stderr) {
    fclose(assignment_tracefile_);
  }

  delete stack_.front();
}

bool Evaluator::Start() {
  const char* fn = g_flags.dump_variable_assignment_trace;
  if (!fn) {
    return true;
  }

  if (!strcmp(fn, "-")) {
    assignment_tracefile_ = stderr;
  } else {
    assignment_tracefile_ = fopen(fn, "w");
    if (assignment_tracefile_ == nullptr) {
      // TODO(lberki): What about error checking for fwrite()?
      fprintf(stderr, "fopen(%s): %s", fn, strerror(errno));
      return false;
    }
  }

  fprintf(assignment_tracefile_, "{\n");
  fprintf(assignment_tracefile_, "  \"assignments\": [");
  return true;
}

void Evaluator::Finish() {
  incremental_->Save();
  if (assignment_tracefile_ == nullptr) {
    return;
  }

  fprintf(assignment_tracefile_, " \n ]\n");
  fprintf(assignment_tracefile_, "}\n");
}
void Evaluator::in_bootstrap() {
  is_bootstrap_ = true;
  is_commandline_ = false;
}
void Evaluator::in_command_line() {
  is_bootstrap_ = false;
  is_commandline_ = true;
}

void Evaluator::in_toplevel_makefile() {
  is_bootstrap_ = false;
  is_commandline_ = false;
}

// An overridden assignment still evaluates an immediate right-hand side.
// Keep recursive and conditional assignments lazy.
void Evaluator::EvalSkippedAssignment(AssignOp op, Value* rhs) {
  if (op == AssignOp::SHELL_EQ) {
    std::string ignored;
    EvalShellAssignment(rhs, this, &ignored);
  } else if (op == AssignOp::COLON_EQ || op == AssignOp::ESCAPED_EQ) {
    EvalOperand(rhs);
  }
}

Var* Evaluator::EvalRHS(Symbol lhs,
                        Value* rhs_v,
                        std::string_view orig_rhs,
                        AssignOp op,
                        bool is_override,
                        bool* needs_assign) {
  const VarOrigin origin = is_bootstrap_     ? VarOrigin::DEFAULT
                           : is_commandline_ ? VarOrigin::COMMAND_LINE
                           : is_override     ? VarOrigin::OVERRIDE
                                             : VarOrigin::FILE;
  Frame* frame = is_bootstrap_ || is_commandline_ ? nullptr : stack_.back();

  // Check precedence before += can mutate a higher-priority binding.
  // MAKEFLAGS is special: Makefiles may extend its normalized transport value.
  Var* prev = nullptr;
  const bool extend_makeflags =
      origin == VarOrigin::FILE && lhs == Intern("MAKEFLAGS");
  if (origin == VarOrigin::FILE && !extend_makeflags) {
    prev = PeekVarInCurrentScope(lhs);
    if (g_flags.environment_overrides &&
        prev->Origin() == VarOrigin::ENVIRONMENT && lhs.str() != "SHELL" &&
        lhs.str() != "MAKELEVEL" && lhs.str() != "MAKEOVERRIDES" &&
        lhs.str() != "MFLAGS")
      prev->SetOrigin(VarOrigin::ENVIRONMENT_OVERRIDE);
    if (prev->IsDefined() &&
        (prev->Origin() == VarOrigin::OVERRIDE ||
         prev->Origin() == VarOrigin::COMMAND_LINE ||
         prev->Origin() == VarOrigin::ENVIRONMENT_OVERRIDE)) {
      // Immediate assignment effects occur even when precedence retains
      // the caller's value.
      EvalSkippedAssignment(op, rhs_v);
      prev->Used(this, lhs);
      *needs_assign = false;
      return prev;
    }
  }

  const bool conditional =
      op == AssignOp::PLUS_EQ || op == AssignOp::QUESTION_EQ;
  if (conditional) {
    prev = LookupVarInCurrentScope(lhs);
    // Recipe-time $(eval VAR += ...) may append to an existing global.
    if (op == AssignOp::PLUS_EQ && !prev->IsDefined() && current_scope_)
      prev = LookupVarGlobal(lhs);
  } else if (!prev) {
    prev = PeekVarInCurrentScope(lhs);
  }

  *needs_assign = !conditional || !prev->IsDefined();
  Var* result = prev;
  if (*needs_assign) {
    if (op == AssignOp::COLON_EQ)
      result = new SimpleVar(EvalOperand(rhs_v), origin, frame, loc_);
    else if (op == AssignOp::SHELL_EQ || op == AssignOp::ESCAPED_EQ) {
      // Both forms expand immediately but store a recursive variable. Shell
      // output can contain unexpanded references. The :::= operator quotes
      // dollars, so its already-expanded value is a literal on future reads.
      std::string value;
      if (op == AssignOp::SHELL_EQ) {
        EvalShellAssignment(rhs_v, this, &value);
        orig_rhs = Intern(value).str();
        Loc loc = loc_;
        rhs_v = ParseExpr(&loc, orig_rhs, ParseExprOpt::ARGV);
      } else {
        value = EvalOperand(rhs_v);
        rhs_v = Value::NewLiteral(Intern(value).str());
        std::string escaped;
        for (char c : value) {
          if (c == '$')
            escaped.push_back('$');
          escaped.push_back(c);
        }
        orig_rhs = Intern(escaped).str();
      }
      result = new RecursiveVar(rhs_v, origin, frame, loc_, orig_rhs);
      result->SetAssignOp(op);
    } else {
      result = new RecursiveVar(rhs_v, origin, frame, loc_, orig_rhs);
    }
  } else if (op == AssignOp::PLUS_EQ) {
    if (prev->ReadOnly())
      Error(StringPrintf("*** cannot assign to readonly variable: %s",
                         lhs.c_str()));
    prev->AppendVar(this, rhs_v);
    // Propagate inherited command-line appends through recursive MAKEFLAGS.
    if (is_commandline_ || prev->op() == AssignOp::ESCAPED_EQ ||
        prev->op() == AssignOp::SHELL_EQ) {
      if (auto* recursive = dynamic_cast<RecursiveVar*>(prev);
          recursive && !orig_rhs.empty()) {
        std::string text(recursive->String());
        if (!text.empty())
          text.push_back(' ');
        text.append(orig_rhs);
        recursive->SetOriginal(Intern(text).str());
      }
    }
    // Appending is an assignment even when we can reuse the previous Var.
    // Keep MAKEFLAGS' special transport binding when extended by a file.
    if (!extend_makeflags)
      prev->SetOrigin(origin);
  }
  prev->Used(this, lhs);
  if (prev->Deprecated() && *needs_assign)
    result->SetDeprecated(prev->DeprecatedMessage());

  LOG("Assign: %s=%s", lhs.c_str(), result->DebugString().c_str());
  return result;
}

void Evaluator::EvalUndefine(const UndefineStmt* stmt) {
  ++recipe_snapshot_epoch_;
  loc_ = stmt->loc();
  last_rule_ = NULL;

  std::string name;
  name = EvalOperand(stmt->lhs);

  Symbol sym = Intern(TrimSpace(name));
  if (sym.empty()) {
    Error("*** empty variable name.");
    return;
  }

  bool readonly = false;
  sym.SetGlobalVar(Var::Undefined(), false, &readonly);

  if (readonly) {
    Error(
        StringPrintf("*** cannot undefine readonly variable: %s", sym.c_str()));
  }
  incremental_->StateWrite("undefine", "global", sym.str(), "");
  if (!sym.PeekGlobalVar()->IsDefined()) {
    if (sym.str() == ".DEFAULT_GOAL")
      seeking_goal_ = true;
    if (sym.str() == ".RECIPEPREFIX")
      recipe_prefix_ = '\t';
    exports_.erase(sym);
    cancelled_inherited_exports_.insert(sym);
    incremental_->StateWrite("cancel-inherited-export", "global", sym.str(),
                             "");
  }
}

// Assignment directives share the expanded name; exporting a recursive RHS
// must not evaluate it while parsing or lose a combined override directive.
void Evaluator::EvalAssign(const AssignStmt* stmt) {
  ++recipe_snapshot_epoch_;
  loc_ = stmt->loc();
  last_rule_ = NULL;
  Symbol lhs = stmt->GetLhsSymbol(this);
  if (lhs.empty())
    Error("*** empty variable name.");
  const auto directives = static_cast<int>(stmt->directive);
  const bool override_assignment =
      directives & static_cast<int>(AssignDirective::OVERRIDE);
  if (directives & static_cast<int>(AssignDirective::EXPORT)) {
    SetExport(lhs, true);
  } else if (directives & static_cast<int>(AssignDirective::UNEXPORT)) {
    SetExport(lhs, false);
  }

  if (lhs == kKatiReadonlySym) {
    std::string rhs;
    rhs = EvalOperand(stmt->rhs);
    for (auto const& name : WordScanner(rhs)) {
      Var* var = Intern(name).GetGlobalVar();
      if (!var->IsDefined()) {
        Error(StringPrintf("*** unknown variable: %s",
                           std::string(name).c_str()));
      }
      var->SetReadOnly();
      incremental_->StateWriteVar("global", name, var);
    }
    return;
  }

  bool needs_assign;
  Var* var = EvalRHS(lhs, stmt->rhs, stmt->orig_rhs, stmt->op,
                     override_assignment, &needs_assign);

  if (needs_assign) {
    bool readonly;
    lhs.SetGlobalVar(var, override_assignment, &readonly);
    if (readonly) {
      Error(StringPrintf("*** cannot assign to readonly variable: %s",
                         lhs.c_str()));
    }
    // Assignment precedence can retain an automatic/override binding and
    // discard the proposed value. Observe and annotate the surviving object.
    Var* assigned = var;
    var = lhs.PeekGlobalVar();
    if (assigned == var &&
        (directives & static_cast<int>(AssignDirective::PRIVATE))) {
      var->SetPrivate();
      has_private_ = true;
    }
  } else if (stmt->op == AssignOp::PLUS_EQ &&
             (directives & static_cast<int>(AssignDirective::PRIVATE)) &&
             var->Origin() != VarOrigin::COMMAND_LINE) {
    var->SetPrivate();
    has_private_ = true;
  }

  if (lhs.str() == ".DEFAULT_GOAL")
    seeking_goal_ = var->String().empty();
  if (lhs.str() == ".RECIPEPREFIX")
    recipe_prefix_ = var->String().empty() ? '\t' : var->String().front();
  // A recursive VPATH may refer to a variable assigned later in the file.
  // Refresh it after makefile evaluation, before dependency analysis.

  if (stmt->is_final) {
    var->SetReadOnly();
  }
  TraceVariableAssign(lhs, var);
  incremental_->StateWriteVar("global", lhs.str(), var);
}

// With rule broken into
//   <before_term> <term> <after_term>
// parses <before_term> into Symbol instances until encountering ':'
// Returns the remainder of <before_term>.
static std::string_view ParseRuleTargets(const Loc& loc,
                                         const std::string_view& before_term,
                                         const Rule* previous,
                                         std::vector<Symbol>* targets,
                                         SymbolSet* literals,
                                         size_t* current_dir_index,
                                         bool* is_pattern_rule,
                                         bool* grouped) {
  size_t pos = Rule::RuleColon(before_term);
  if (pos == std::string::npos) {
    ERROR_LOC(loc, "*** missing separator. Start recipe lines with a tab.");
  }
  *grouped = pos && before_term[pos - 1] == '&';
  std::string_view targets_string = before_term.substr(0, pos - *grouped);
  size_t pattern_rule_count = 0;
  std::string scratch;
  // Dependency generators frequently repeat the preceding prerequisite
  // list as a rule with no recipe. Reuse exact normalized matches only.
  // Replay needs the original ordered Intern observations.
  const bool reuse = previous && !previous->secondary_expansion &&
                     !g_flags.generate_ninja && !ObservationLog::Active();
  auto add_path = [&](std::string_view word) {
    const size_t i = targets->size();
    if (reuse && i < previous->inputs.size() &&
        word == previous->inputs[i].str()) {
      targets->push_back(previous->inputs[i]);
    } else {
      targets->push_back(Intern(RulePath(word, &scratch)));
    }
    // "./" and "." share one graph node, but only the former contains
    // a slash for default-goal selection. Preserve its position in the rule.
    if (targets->back().str() == "." && word.size() > 1 &&
        *current_dir_index == std::string_view::npos)
      *current_dir_index = i;
    if (word.find("\\%") != word.npos) {
      std::string literal;
      if (UnquotePattern(targets->back().str(), &literal) == word.npos) {
        targets->back() = Intern(literal);
        literals->insert(targets->back());
        return;
      }
    }
    if (Rule::IsPatternRule(targets->back().str())) {
      ++pattern_rule_count;
    }
  };
  auto add_target = [&](std::string_view word) {
    if (word.find_first_of("*?[") != word.npos) {
      const auto& paths = Glob(word);
      if (!paths.empty()) {
        for (const auto& path : paths)
          add_path(path);
        return;
      }
    }
    add_path(word);
  };
  if (targets_string.find('(') != targets_string.npos) {
    for (const auto& word : Rule::ArchivePaths(targets_string))
      add_target(word);
  } else if (targets_string.find('\\') != targets_string.npos) {
    for (const std::string& word : Rule::QuotedPaths(targets_string))
      add_target(word);
  } else {
    for (auto word : WordScanner(targets_string))
      add_target(word);
  }
  // A target-specific variable assignment may legally mix ordinary targets
  // and pattern targets.  Only classify the rule as a pattern rule when all
  // of its targets are patterns; mixed target lists remain explicit targets.
  *is_pattern_rule =
      pattern_rule_count != 0 && pattern_rule_count == targets->size();
  return before_term.substr(pos + 1);
}

// Strip leading spaces and trailing spaces and colons.
static std::string FormatRuleError(const std::string& before_term) {
  if (before_term.size() == 0) {
    return before_term;
  }
  size_t size = before_term.size();
  size_t start = 0;
  while (start < size && isspace(before_term[start])) {
    start++;
  }
  size_t end = size;  // we already handled length == 0
  while (end > start &&
         (isspace(before_term[end - 1]) || before_term[end - 1] == ':')) {
    end--;
  }
  return before_term.substr(start, end - start);
}

void Evaluator::MarkVarsReadonly(Value* vars_list) {
  std::string vars_list_string;
  vars_list_string = EvalOperand(vars_list);
  for (auto const& name : WordScanner(vars_list_string)) {
    Var* var = current_scope_->Lookup(Intern(name));
    if (!var->IsDefined()) {
      Error(
          StringPrintf("*** unknown variable: %s", std::string(name).c_str()));
    }
    var->SetReadOnly();
    incremental_->StateWriteVar("current", name, var);
  }
}

void Evaluator::EvalRuleSpecificAssign(const std::vector<Symbol>& targets,
                                       const SymbolSet& literals,
                                       const RuleStmt* stmt,
                                       const std::string_view& after_targets,
                                       size_t separator_pos) {
  ++recipe_snapshot_epoch_;
  std::string_view var_name;
  std::string_view rhs_string;
  AssignOp assign_op;
  std::string_view assign_text = after_targets;
  bool is_override = false;
  bool is_private = false;

  ParseAssignStatement(assign_text, separator_pos, &var_name, &rhs_string,
                       &assign_op);

  // GNU make treats export/unexport (like private/override) as modifiers on
  // target-specific assignments.  Keep the export state with the target
  // scope instead of making it a global export, since the value is often
  // intentionally visible only to a recursive command for this target.
  bool is_export = false;
  bool is_unexport = false;
  for (;;) {
    const size_t split = var_name.find_first_of(" \t");
    if (split == std::string_view::npos)
      break;
    const auto modifier = var_name.substr(0, split);
    if (modifier == "private") {
      is_private = true;
    } else if (modifier == "override") {
      is_override = true;
    } else if (modifier == "export") {
      is_export = true;
    } else if (modifier == "unexport") {
      is_unexport = true;
    } else {
      break;
    }
    var_name = TrimLeftSpace(var_name.substr(split));
  }

  Symbol var_sym = Intern(var_name);
  bool is_final = (stmt->sep == RuleStmt::SEP_FINALEQ);
  for (Symbol target : targets) {
    const bool literal = literals.exists(target);
    if (literal) {
      // The literal a\% and the pattern a% may both have assignments.
      // Keep independent scopes while resolving both for the literal goal.
      std::string spelling = target.str();
      for (size_t i = 0; (i = spelling.find('%', i)) != spelling.npos; i += 2)
        spelling.insert(i, 1, '\\');
      auto key = Intern(spelling);
      literal_scopes_[target] = key;
      target = key;
    }
    auto p = rule_vars_.emplace(target, nullptr);
    if (p.second) {
      p.first->second = new Vars;
      rule_vars_order_.push_back(target);
    }

    // ParseRule already stores the complete right-hand side in stmt->rhs.
    // rhs_string is the same text as seen after the target-specific
    // assignment operator; combining both duplicates the RHS and changes
    // GNU make's target-specific assignment semantics.
    Value* rhs = stmt->rhs;
    if (!rhs)
      rhs = Value::NewLiteral(Intern(rhs_string).str());

    Vars* target_scope = p.first->second;
    const bool pattern = Rule::IsPatternRule(target.str()) && !literal;
    Vars* enclosing_scope = current_scope_;
    const bool active_target =
        IsEvaluatingCommand() && target.str() == EvalVar(Intern("@"));
    // Target-specific assignments are evaluated with the target scope
    // active.  Vars lookup falls back to the global scope, while the target
    // scope also retains preceding target-specific assignments.  This is
    // required for immediate assignments such as:
    //   target: CPPFLAGS += -DLOCAL
    //   target: CPPFLAGS := -I$(dir) $(CPPFLAGS)
    current_scope_ = target_scope;
    // Check inherited priority before materializing += or expanding :=.
    if (!is_override && !target_scope->count(var_sym)) {
      auto* inherited_var = PeekVar(var_sym);
      if (g_flags.environment_overrides &&
          inherited_var->Origin() == VarOrigin::ENVIRONMENT)
        inherited_var->SetOrigin(VarOrigin::ENVIRONMENT_OVERRIDE);
      const auto inherited = inherited_var->Origin();
      // Bootstrap MAKEFLAGS carries transport and job settings. Only an
      // explicit assignment should mask local recursive-build options.
      const bool bootstrap_flags =
          var_name == "MAKEFLAGS" &&
          std::none_of(g_flags.cl_vars.begin(), g_flags.cl_vars.end(),
                       [](auto arg) {
                         return CommandLineVariableName(arg) == "MAKEFLAGS";
                       });
      if ((inherited == VarOrigin::COMMAND_LINE && !bootstrap_flags) ||
          inherited == VarOrigin::ENVIRONMENT_OVERRIDE) {
        EvalSkippedAssignment(assign_op, rhs);
        if (is_export || is_unexport)
          target_scope->SetExported(var_sym, is_export && !is_unexport);
        current_scope_ = enclosing_scope;
        continue;
      }
    }
    // A target-specific "+=" must not append directly to an inherited
    // global variable.  LookupVarInCurrentScope() deliberately falls back
    // to the global scope, but EvalRHS() mutates the returned Var for +=.
    // Materialize that inherited value in the target scope first, preserving
    // its flavor so later target-specific assignments see the same value
    // GNU make would expose through the target-specific scope.
    if (assign_op == AssignOp::PLUS_EQ &&
        target_scope->find(var_sym) == target_scope->end()) {
      Var* inherited = LookupVarGlobal(var_sym);
      if (inherited->IsDefined()) {
        // Inherited appends start recursive even for a fixed simple value.
        // A recursive binding's source spelling omits prior += expressions.
        Value* value;
        if (std::string_view(inherited->Flavor()) == "simple") {
          value = Value::NewLiteral(Intern(inherited->String()).str());
        } else {
          const auto* recursive = dynamic_cast<const RecursiveVar*>(inherited);
          CHECK(recursive != nullptr);
          value = recursive->Expression();
        }
        // The suffix is a file assignment unless the caller has higher
        // precedence. EvalRHS still rejects appends to protected bindings.
        VarOrigin origin = inherited->Origin();
        if (is_override)
          origin = VarOrigin::OVERRIDE;
        else if (origin == VarOrigin::DEFAULT ||
                 origin == VarOrigin::ENVIRONMENT)
          origin = VarOrigin::FILE;
        auto* local = new RecursiveVar(value, origin, stack_.back(), loc_,
                                       inherited->String());
        bool readonly;
        local->SetAssignOp(AssignOp::PLUS_EQ);
        local->SetTargetAppend(Value::NewLiteral(""));
        target_scope->Assign(var_sym, local, &readonly);
        if (readonly)
          Error(StringPrintf("*** cannot assign to readonly variable: %s",
                             var_name));
      }
    }
    if (assign_op == AssignOp::PLUS_EQ) {
      auto* conditional = target_scope->Peek(var_sym);
      if (conditional->IsDefined() &&
          conditional->op() == AssignOp::QUESTION_EQ &&
          !conditional->TargetAppend())
        conditional->SetTargetAppend(Value::NewLiteral(""));
    }
    if (assign_op == AssignOp::COLON_EQ ||
        (pattern && assign_op == AssignOp::PLUS_EQ &&
         dynamic_cast<SimpleVar*>(target_scope->Peek(var_sym)))) {
      std::string expanded_rhs;
      expanded_rhs = EvalOperand(rhs);
      // Literal values retain a string_view, so intern the expanded text
      // before storing it in the target-specific variable.
      rhs = Value::NewLiteral(Intern(expanded_rhs).str());
    }
    if (var_sym == kKatiReadonlySym) {
      MarkVarsReadonly(rhs);
    } else {
      bool needs_assign;
      Var* rhs_var = EvalRHS(var_sym, rhs, std::string_view("*TODO*"),
                             assign_op, is_override, &needs_assign);
      if (needs_assign) {
        bool readonly;
        rhs_var->SetAssignOp(assign_op);
        if (assign_op == AssignOp::PLUS_EQ)
          rhs_var->SetTargetAppend(
              rhs->IsEmptyDefinition()
                  ? rhs
                  : Value::NewExpr(loc_, Value::NewLiteral(" "), rhs));
        target_scope->Assign(
            var_sym, rhs_var, &readonly,
            IsEvaluatingCommand() ? &retired_recipe_variables_ : nullptr);
        if (readonly) {
          Error(StringPrintf("*** cannot assign to readonly variable: %s",
                             var_name));
        }
      }
      if (is_private && (needs_assign || assign_op == AssignOp::PLUS_EQ)) {
        auto local = target_scope->find(var_sym);
        if (local != target_scope->end()) {
          local->second->SetPrivate();
          has_private_ = true;
        }
      }
      if (is_final) {
        rhs_var->SetReadOnly();
      }
      if (pattern && (needs_assign || assign_op == AssignOp::PLUS_EQ) &&
          target_scope->Peek(var_sym) == rhs_var) {
        // A subsequent += mutates the target-local Var. Keep an independent
        // expression for each contribution, so matching peers can interleave
        // them without either losing or duplicating an earlier suffix.
        auto& history = pattern_assignments_[target][var_sym];
        Var* part;
        if (assign_op == AssignOp::PLUS_EQ) {
          part = new RecursiveVar(rhs, rhs_var->Origin(), stack_.back(), loc_,
                                  Intern(rhs_string).str());
          part->SetTargetAppend(
              rhs->IsEmptyDefinition()
                  ? rhs
                  : Value::NewExpr(loc_, Value::NewLiteral(" "), rhs));
        } else {
          history.clear();
          if (auto* recursive = dynamic_cast<RecursiveVar*>(rhs_var)) {
            part = new RecursiveVar(recursive->Expression(), rhs_var->Origin(),
                                    stack_.back(), loc_, recursive->String());
          } else {
            part = new SimpleVar(std::string(rhs_var->String()),
                                 rhs_var->Origin(), stack_.back(), loc_);
          }
        }
        part->SetAssignOp(assign_op);
        part->SetPrivate(rhs_var->Private());
        history.emplace_back(++pattern_assignment_count_, part);
      }
    }
    if (is_export || is_unexport)
      target_scope->SetExported(var_sym, is_export && !is_unexport);
    incremental_->StateWriteVar(target.str(), var_sym.str(),
                                target_scope->Peek(var_sym));
    if (is_export || is_unexport)
      incremental_->StateWrite("export", target.str(), var_sym.str(),
                               is_export && !is_unexport ? "1" : "0");
    if (IsEvaluatingCommand())
      recipe_target_updates_[target][var_sym] = target_scope->Peek(var_sym);
    if (active_target) {
      if (!enclosing_scope)
        enclosing_scope = target_scope;
      else
        enclosing_scope->Set(var_sym, target_scope->Peek(var_sym));
    }
    current_scope_ = enclosing_scope;
    if (g_flags.ArenaCapsules() && !IsEvaluatingCommand()) {
      try {
        SessionService<resolved_graph::EvaluatedScopeCheckpoint>().Capture(
            target_scope);
      } catch (const std::bad_alloc&) {
        // A failed optional checkpoint leaves ordinary resolution unchanged.
      }
    }
  }
}

void Evaluator::EvalRule(const RuleStmt* stmt) {
  ++recipe_snapshot_epoch_;
  loc_ = stmt->loc();
  const Rule* previous = last_rule_;
  last_rule_ = NULL;

  const auto before_term = EvalOperand(stmt->lhs);
  if (before_term.find_first_not_of(" \t\n;") == std::string::npos) {
    if (stmt->sep == RuleStmt::SEP_SEMICOLON)
      Error("*** missing rule before commands.");
    // $(eval ...) may create rules while expanding this otherwise empty
    // line. A following tabbed line belongs to the outer makefile, not the
    // last rule produced inside eval.
    last_rule_ = NULL;
    return;
  }

  std::vector<Symbol> targets;
  SymbolSet literals;
  size_t current_dir_index = std::string_view::npos;
  bool is_pattern_rule, grouped;
  std::string_view after_targets =
      ParseRuleTargets(loc_, before_term, previous, &targets, &literals,
                       &current_dir_index, &is_pattern_rule, &grouped);

  // Comments were removed by the parser. A hash still present here came
  // from an escaped character or a variable and belongs to the path.

  // An empty prerequisite list is valid (for example, "target:"). Reading
  // element zero before checking the view's length is undefined behavior and
  // can crash while parsing a late recursive makefile.
  bool is_double_colon = !after_targets.empty() && after_targets[0] == ':';
  if (is_double_colon) {
    after_targets = after_targets.substr(1);
  }

  if (stmt->assignment_name) {
    // A rule can name several targets with different earlier bindings.
    for (auto target : targets) {
      Vars* outer = current_scope_;
      auto scope = rule_vars_.find(
          literals.exists(target) ? LiteralScope(target) : target);
      if (scope != rule_vars_.end())
        current_scope_ = scope->second;
      auto name = EvalOperand(stmt->assignment_name);
      current_scope_ = outer;
      if (TrimSpace(name).empty())
        Error("*** empty variable name.");
      EvalRuleSpecificAssign({target}, literals, stmt, name, name.size());
    }
    return;
  }

  // Figure out if this is a rule-specific variable assignment.
  // It is an assignment when either after_targets contains an assignment token
  // or separator is an assignment token, but only if there is no ';' before the
  // first assignment token.
  // Assignment operators must appear in the unexpanded rule. An '=' in a
  // prerequisite produced by $(shell), $(wildcard), or a variable is a file
  // name character, not a target-specific assignment (LibreOffice's icon
  // list contains such paths).
  const bool is_assignment =
      stmt->sep == RuleStmt::SEP_EQ || stmt->sep == RuleStmt::SEP_FINALEQ;
  // A whole rule expanded from a variable can introduce its colon and
  // assignment together, so retain assignment recognition for that case.
  size_t separator_pos = is_assignment || !stmt->has_literal_colon
                             ? after_targets.find_first_of("=;")
                             : after_targets.find(';');
  char separator = '\0';
  if (separator_pos != std::string::npos) {
    separator = after_targets[separator_pos];
  } else if (separator_pos == std::string::npos && is_assignment) {
    separator_pos = after_targets.size();
    separator = '=';
  }

  // If variable name is not empty, we have rule- or target-specific
  // variable assignment.
  if (separator == '=' && separator_pos) {
    EvalRuleSpecificAssign(targets, literals, stmt, after_targets,
                           separator_pos);
    return;
  }

  if (!separator_pos) {
    // We used to make this a warning and otherwise accept it, but Make 4.1
    // calls this out as an error, so let's follow.
    Error("*** empty variable name.");
  }

  if (resolving_prerequisites_)
    ERROR("*** prerequisites cannot be defined in recipes.");
  if (IsEvaluatingCommand())
    Error("*** prerequisites cannot be defined in recipes.");
  Rule* rule = new Rule();
  rule->loc = loc_;
  rule->is_grouped = grouped;
  rule->is_double_colon = is_double_colon;
  if (is_pattern_rule) {
    rule->output_patterns.swap(targets);
  } else {
    rule->outputs.swap(targets);
  }
  // .SECONDEXPANSION is a declaration, not a build target.  Its effect is
  // lexical and applies to rules parsed after it, just like GNU make's
  // declaration.  Do not leave a synthetic special target in the graph.
  if (rule->outputs.size() == 1 &&
      rule->outputs[0] == Intern(".SECONDEXPANSION") && after_targets.empty() &&
      rule->cmds.empty()) {
    secondary_expansion_ = true;
    incremental_->StateWrite("secondary-expansion", "global", "", "1");
    delete rule;
    return;
  }
  if (secondary_expansion_ && !after_targets.empty()) {
    rule->secondary_expansion = true;
    const size_t prereq_end =
        separator == ';' ? separator_pos : after_targets.size();
    rule->secondary_prerequisites =
        std::string(after_targets.substr(0, prereq_end));
  }
  rule->ParsePrerequisites(after_targets, separator_pos, stmt);

  if (stmt->sep == RuleStmt::SEP_SEMICOLON) {
    rule->cmds.push_back(stmt->rhs);
  }

  for (Symbol o : rule->outputs) {
    is_posix_ |= o == posix_sym_;
    export_all_variables_ |= o == export_all_sym_;
  }

  LOG("Rule: %s", rule->DebugString().c_str());
  switch (GetAllowRules()) {
    case RULES_WARNING:
      WARN_LOC(loc_, "warning: Rule not allowed here for target: %s",
               FormatRuleError(before_term).c_str());
      break;
    case RULES_ERROR:
      PrintIncludeStack();
      ERROR_LOC(loc_, "*** Rule not allowed here for target: %s",
                FormatRuleError(before_term).c_str());
      break;
    default:  // RULES_ALLOWED
      break;
  }

  if (!is_bootstrap_ &&
      (seeking_goal_ ||
       (!rule->outputs.empty() && rule->outputs[0].str() == ".SUFFIXES")))
    ConsiderDefaultGoal(*rule, current_dir_index);
  rules_.push_back(rule);
  last_rule_ = rule;
  if (incremental_->RecordingStatement())
    incremental_->StateWrite("rule", "global", "", RuleStateRecord(*rule));
}

// Make exposes the inferred goal while it reads subsequent declarations.
// Keep it in the ordinary variable table so an explicit reset resumes the
// search at the next eligible declaration, including one in an included file.
void Evaluator::ConsiderDefaultGoal(const Rule& rule,
                                    size_t current_dir_index) {
  for (size_t i = 0; i < rule.outputs.size(); ++i) {
    Symbol output = rule.outputs[i];
    const std::string_view name(output.str());
    if (name == ".SUFFIXES") {
      if (rule.inputs.empty())
        goal_suffixes_.clear();
      else
        goal_suffixes_.insert(goal_suffixes_.end(), rule.inputs.begin(),
                              rule.inputs.end());
    }
    if (preloading_ || !seeking_goal_ || name.empty() ||
        (name.front() == '.' && i != current_dir_index &&
         name.find('/') == name.npos) ||
        Rule::IsPatternRule(name))
      continue;
    // A user may register suffixes without a leading dot.
    bool suffix_rule = false;
    for (Symbol first : goal_suffixes_) {
      if (!HasPrefix(name, first.str()))
        continue;
      auto rest = name.substr(first.str().size());
      if (rest.empty() ||
          std::any_of(goal_suffixes_.begin(), goal_suffixes_.end(),
                      [&](Symbol second) { return rest == second.str(); })) {
        suffix_rule = true;
        break;
      }
    }
    if (suffix_rule)
      continue;
    const Symbol goal = Intern(".DEFAULT_GOAL");
    goal.SetGlobalVar(
        new SimpleVar(output.str(), VarOrigin::FILE, CurrentFrame(), loc_));
    seeking_goal_ = false;
    incremental_->StateWriteVar("global", goal.str(), goal.PeekGlobalVar());
    break;
  }
}

void Evaluator::EvalCommand(const CommandStmt* stmt) {
  ++recipe_snapshot_epoch_;
  loc_ = stmt->loc();

  if (!last_rule_) {
    std::vector<Stmt*> stmts;
    ParseNoStats(stmt->orig, stmt->loc(), &stmts);
    for (Stmt* a : stmts)
      a->Eval(this);
    return;
  }

  last_rule_->cmds.push_back(stmt->expr);
  if (last_rule_->cmd_lineno == 0)
    last_rule_->cmd_lineno = stmt->loc().lineno;
  LOG("Command: %s", Value::DebugString(stmt->expr).c_str());
  if (incremental_->RecordingStatement())
    incremental_->StateWrite(
        "recipe",
        last_rule_->outputs.empty()
            ? (last_rule_->output_patterns.empty()
                   ? std::string_view()
                   : std::string_view(
                         last_rule_->output_patterns.front().str()))
            : std::string_view(last_rule_->outputs.front().str()),
        std::string(last_rule_->loc.filename ? last_rule_->loc.filename : "") +
            ":" + std::to_string(last_rule_->loc.lineno) + ":" +
            std::to_string(last_rule_->cmd_lineno),
        stmt->expr->IncrementalIdentity());
}

bool Evaluator::EvalCondition(const IfStmt* stmt) {
  loc_ = stmt->loc();
  Rule* enclosing_rule = last_rule_;

  bool is_true;
  switch (stmt->op) {
    case CondOp::IFDEF:
    case CondOp::IFNDEF: {
      std::string var_name;
      var_name = EvalOperand(stmt->lhs);
      Symbol lhs = Intern(TrimRightSpace(var_name));
      if (const auto& s = lhs.str();
          std::find_if(s.begin(), s.end(), ::isspace) != s.end()) {
        Error("*** invalid syntax in conditional.");
      }
      Var* v = LookupVarInCurrentScope(lhs);
      v->Used(this, lhs);
      is_true = (v->String().empty() == (stmt->op == CondOp::IFNDEF));
      break;
    }
    case CondOp::IFEQ:
    case CondOp::IFNEQ: {
      const std::string&& lhs = EvalOperand(stmt->lhs);
      const std::string&& rhs = EvalOperand(stmt->rhs);

      is_true = ((lhs == rhs) == (stmt->op == CondOp::IFEQ));
      break;
    }
    default:
      CHECK(false);
      abort();
  }

  // A conditional does not end the preceding rule. Its condition can expand
  // functions such as $(eval), which evaluate other statements and change
  // last_rule_. Restore the rule before evaluating the selected branch so
  // recipes after the conditional still attach to it.
  last_rule_ = enclosing_rule;
  return is_true;
}

void Evaluator::EvalIf(const IfStmt* stmt) {
  for (Stmt* child :
       EvalCondition(stmt) ? stmt->true_stmts : stmt->false_stmts) {
    if (recipe_prefix_ != '\t' && !stmt->file_text.empty()) {
      // An include inside this selected arm changed how its remaining
      // statements are tokenized. Do not evaluate its condition twice.
      EvalConditionalTail(stmt->file_text, child->loc(), this);
      return;
    }
    child->Eval(this);
  }
}

void Evaluator::DoInclude(const std::string& fname) {
  CheckStack();
  COLLECT_STATS_WITH_SLOW_REPORT("included makefiles", fname.c_str());

  const Makefile& mk = MakefileCacheManager::Get().ReadMakefile(fname);
  if (!mk.Exists()) {
    Error(StringPrintf("%s does not exist", fname.c_str()));
  }

  Var* var_list = LookupVar(Intern("MAKEFILE_LIST"));
  var_list->AppendVar(
      this, Value::NewLiteral(Intern(TrimLeadingCurdir(fname)).str()));
  incremental_->StateWriteVar("global", "MAKEFILE_LIST", var_list);
  if (incremental_->RecordingStatement())
    incremental_->StateWrite("include", "global", fname,
                             GetFileIdentity(fname));
  EvalMakefile(mk, this);

  for (auto& mk : profiled_files_) {
    ssr.MarkInteresting(mk);
  }
  profiled_files_.clear();
}

void Evaluator::EvalPreloads() {
  const Symbol name = Intern("MAKEFILES");
  Var* value = LookupVar(name);
  if (!value->IsDefined()) {
    name.SetGlobalVar(new SimpleVar(VarOrigin::DEFAULT, CurrentFrame(), Loc()));
    return;
  }
  const auto names = value->Eval(this);
  if (names.empty())
    return;
  // Reuse ordinary optional include processing for search directories,
  // missing-input observations and generated-file restarts. Ignore implicit
  // default goals throughout the preloaded include tree.
  IncludeStmt preload;
  preload.set_loc(Loc("*MAKEFILES*", 0));
  preload.expr = Value::NewLiteral(Intern(names).str());
  preload.should_exist = false;
  preloading_ = true;
  EvalInclude(&preload);
  preloading_ = false;
}

void Evaluator::EvalInclude(const IncludeStmt* stmt) {
  loc_ = stmt->loc();
  last_rule_ = NULL;

  const std::string&& pats = EvalOperand(stmt->expr);
  auto include = [&](std::string_view pat) {
    std::vector<std::string> files = Glob(pat);
    if (files.empty() && !pat.empty() && pat.front() != '/' &&
        pat.find_first_of("?*[\\") == std::string_view::npos) {
      for (const std::string& dir : g_flags.include_dirs) {
        const std::string candidate = ConcatDir(dir, pat);
        const auto& matches = Glob(candidate);
        if (!matches.empty()) {
          files.assign(matches.begin(), matches.end());
          break;
        }
      }
    }

    if (files.empty()) {
      // GNU make attempts to remake missing makefiles for both include and
      // -include.  The latter suppresses an error only when no rule can
      // produce the file; it must not suppress the remake itself.  This is
      // required for generated metadata such as FFmpeg's *.version files.
      if (stmt->should_exist)
        required_includes_.insert(Intern(TrimLeadingCurdir(pat)));
      missing_includes_.push_back(
          {std::string(pat), stmt->loc(), stmt->should_exist});
      return;
    }

    for (const std::string& fname : files) {
      if (!stmt->should_exist && g_flags.ignore_optional_include_pattern &&
          Pattern(g_flags.ignore_optional_include_pattern).Match(fname)) {
        continue;
      }

      if (stmt->should_exist)
        required_includes_.insert(Intern(TrimLeadingCurdir(fname)));
      if (access(fname.c_str(), R_OK) && errno == EACCES) {
        missing_includes_.push_back(
            {fname, stmt->loc(), stmt->should_exist, EACCES});
        continue;
      }
      if (std::find(included_makefiles_.begin(), included_makefiles_.end(),
                    fname) == included_makefiles_.end()) {
        included_makefiles_.push_back(fname);
      }

      // GNU make permits a makefile to include itself recursively.  This is
      // useful when each inclusion advances a variable-driven iterator (for
      // example, generating one rule per module).  Bound the nesting depth
      // to diagnose unbounded include cycles without rejecting valid
      // recursive includes.
      if (active_include_files_.size() >= 1024) {
        ERROR_LOC(loc_, "*** makefile include nesting exceeds 1024 levels");
      }

      include_stack_.push_back(stmt->loc());
      active_include_files_.push_back(fname);
      {
        ScopedFrame frame(Enter(FrameType::PARSE, fname, stmt->loc()));
        DoInclude(fname);
        // A recipe in the caller cannot complete an included file's rule.
        last_rule_ = nullptr;
      }
      active_include_files_.pop_back();
      include_stack_.pop_back();
    }
  };
  if (pats.find('\\') != pats.npos) {
    for (const auto& pattern : Rule::QuotedPaths(pats))
      include(pattern);
  } else {
    for (auto pattern : WordScanner(pats))
      include(pattern);
  }
}

void Evaluator::EvalVpath(const Value* expr) {
  std::string value = EvalOperand(expr);
  std::vector<std::string_view> words;
  for (std::string_view word : WordScanner(value))
    words.push_back(word);

  if (words.empty()) {
    InvalidateVpathResolutions();
    vpaths_.clear();
    incremental_->StateWrite("vpath-clear", "global", "", "");
    return;
  }

  std::string directories;
  for (size_t i = 1; i < words.size(); i++) {
    if (!directories.empty())
      directories += ' ';
    directories.append(words[i]);
  }
  SetVpath(words[0], directories, true, true);
}

void Evaluator::SetVpath(std::string_view pattern,
                         std::string_view directories,
                         bool append,
                         bool from_vpath) {
  InvalidateVpathResolutions();
  std::string operation(directories);
  operation += append ? '1' : '0';
  operation += from_vpath ? '1' : '0';
  incremental_->StateWrite("vpath", "global", pattern, operation);
  if (!append) {
    vpaths_.erase(std::remove_if(vpaths_.begin(), vpaths_.end(),
                                 [&](const Vpath& v) {
                                   return v.pattern == pattern &&
                                          v.from_vpath == from_vpath;
                                 }),
                  vpaths_.end());
  }
  if (directories.empty())
    return;

  Vpath vpath;
  vpath.pattern = pattern;
  vpath.from_vpath = from_vpath;
  for (std::string_view word : WordScanner(directories)) {
    std::string_view dirs = word;
    while (!dirs.empty()) {
      size_t colon = dirs.find(':');
      std::string dir(dirs.substr(0, colon));
      if (!dir.empty()) {
        NormalizePath(&dir);
        vpath.directories.push_back(dir);
      }
      if (colon == std::string_view::npos)
        break;
      dirs = dirs.substr(colon + 1);
    }
  }
  if (!vpath.directories.empty()) {
    if (append) {
      for (Vpath& existing : vpaths_) {
        if (existing.pattern == pattern && existing.from_vpath == from_vpath) {
          existing.directories.insert(existing.directories.end(),
                                      vpath.directories.begin(),
                                      vpath.directories.end());
          return;
        }
      }
    }
    vpaths_.push_back(std::move(vpath));
  }
}

void Evaluator::RefreshVpath() {
  // Rule collection is complete. An eval that adds a phony makefile
  // here would bypass remake classification and could restart forever.
  SetResolvingPrerequisites(true);
  SetVpath("%", LookupVar(Intern("VPATH"))->Eval(this));
  SetResolvingPrerequisites(false);
}

std::string Evaluator::ResolveVpath(Symbol target) const {
  if (!g_flags.generate_ninja && !vpaths_.empty()) {
    if (auto member = ArchiveMember::Parse(target.str())) {
      // VPATH applies to the archive itself. Retain the member for the
      // subsequent freshness check and the consuming rule's $<.
      auto provider = ResolveVpath(Intern(member.archive));
      if (provider.empty())
        return {};
      return provider + "(" + std::string(member.member) + ")";
    }
  }
  RecordStatCounter("vpath_resolution_queries");
  auto finish = [&](std::string result) {
    if (FactCensusEnabled() && !vpaths_.empty())
      RecordFactObservation(ObservationKind::Provider, {}, true);
    if (ObservationLog::Active() && !vpaths_.empty())
      CaptureProviderObservation(target.str(), result,
                                 VpathProviderCatalogue());
    return result;
  };
  const uint64_t token = ActiveFileObservationToken();
  // An implicit-resolution proof needs its own ordered observations. Ordinary
  // lookup records those even if an enclosing metadata snapshot has the file.
  if (!token || ObservationLog::Active()) {
    RecordStatCounter("vpath_resolution_bypasses");
    return finish(ResolveVpathUncached(target.str()));
  }
  if (vpath_resolution_token_ != token) {
    vpath_resolutions_.clear();
    vpath_resolution_bytes_ = 0;
    vpath_resolution_token_ = token;
  }
  const auto found = vpath_resolutions_.find(target);
  if (found != vpath_resolutions_.end() &&
      ActiveFileObservationToken() == token) {
    RecordStatCounter("vpath_resolution_hits");
    return finish(found->second);
  }
  RecordStatCounter("vpath_resolution_misses");
  std::string result = ResolveVpathUncached(target.str());
  const size_t bytes = target.str().size() + result.size() + 64;
  // The first lookup recorded all probes in this exact retained snapshot.
  // No result crosses an effect, snapshot boundary, or VPATH mutation.
  if (ActiveFileObservationToken() == token &&
      vpath_resolutions_.size() < 32768 &&
      bytes <= 4 * 1024 * 1024 - vpath_resolution_bytes_) {
    vpath_resolutions_.emplace(target, result);
    vpath_resolution_bytes_ += bytes;
    RecordStatCounter("vpath_resolution_admitted");
    if (!vpaths_.empty())
      RecordFactCheck("ordinary_vpath_cache", ObservationKind::Provider, true);
    RecordStatMaximum("vpath_resolution_entries_peak",
                      vpath_resolutions_.size());
  }
  return finish(std::move(result));
}

const std::string& Evaluator::VpathProviderCatalogue() const {
  if (vpath_catalogue_valid_ && vpath_catalogue_revision_ == vpath_revision_)
    return vpath_catalogue_;
  std::string result;
  AppendGraphString("vpath-provider-catalogue-v1", &result);
  for (const auto& vpath : vpaths_) {
    AppendGraphString(vpath.pattern, &result);
    AppendGraphString(vpath.from_vpath ? "directive" : "global", &result);
    std::string directories;
    for (const auto& directory : vpath.directories)
      AppendGraphString(directory, &directories);
    AppendGraphString(directories, &result);
  }
  vpath_catalogue_ = std::move(result);
  vpath_catalogue_revision_ = vpath_revision_;
  vpath_catalogue_valid_ = true;
  return vpath_catalogue_;
}

bool Evaluator::CurrentProviderObservation(
    std::string_view lexical,
    std::string_view expected_context,
    ObservationRecord* current,
    bool record_regen,
    std::shared_ptr<const ObservationBlock>* ordered_reads) const {
  if (ordered_reads)
    ordered_reads->reset();
  if (!current || lexical.empty() || lexical.size() >= PATH_MAX ||
      lexical.find('\0') != std::string_view::npos ||
      expected_context.empty() || FilesystemEffectsActive() ||
      expected_context != ObservationResolutionContext(lexical))
    return false;
  const uint64_t epoch = FilesystemObservationEpoch();
  const uint64_t revision = vpath_revision_;
  ScopedFileObservations fresh_observations;
  ObservationLog private_observations(false, false);
  bool validation_ok = true;
  const std::string result =
      ResolveVpathUncached(lexical, record_regen, &validation_ok);
  if (!validation_ok || !fresh_observations.valid() ||
      !private_observations.valid() || FilesystemEffectsActive() ||
      epoch != FilesystemObservationEpoch() ||
      expected_context != ObservationResolutionContext(lexical) ||
      revision != vpath_revision_)
    return false;
  const std::string catalogue = VpathProviderCatalogue();
  auto reads = private_observations.block();
  if ((!reads || !reads->Visit([](const ObservationRecord& read) {
        return read.kind == ObservationKind::Exists ||
               (read.kind == ObservationKind::Readlink &&
                read.fields.size() == 5 &&
                read.fields[2] != std::to_string(PATH_MAX));
      })) ||
      !private_observations.valid() || !fresh_observations.valid() ||
      FilesystemEffectsActive() || epoch != FilesystemObservationEpoch() ||
      revision != vpath_revision_ ||
      expected_context != ObservationResolutionContext(lexical))
    return false;
  *current = {
      ObservationKind::Provider,
      {std::string(lexical), std::string(expected_context), result, catalogue}};
  if (ordered_reads)
    *ordered_reads = std::move(reads);
  return true;
}

bool Evaluator::ProviderObservationCurrent(const ObservationRecord& observation,
                                           bool record_regen) const {
  ObservationRecord current;
  return observation.kind == ObservationKind::Provider &&
         observation.fields.size() == 4 &&
         CurrentProviderObservation(observation.fields[0],
                                    observation.fields[1], &current,
                                    record_regen) &&
         observation.fields == current.fields;
}

void Evaluator::InvalidateVpathResolutions() {
  ++vpath_revision_;
  vpath_resolution_token_ = 0;
  vpath_resolution_bytes_ = 0;
  vpath_resolutions_.clear();
}

std::string Evaluator::ResolveVpathUncached(std::string_view target,
                                            bool record_regen,
                                            bool* validation_ok) const {
  const std::string lexical(target);
  const bool local_exists = Exists(lexical);
  const int local_error = local_exists ? 0 : errno;
  if (vpaths_.empty())
    return local_exists ? lexical : std::string();
  if (record_regen)
    RecordVpathExists(lexical, local_exists, local_error);
  char link[PATH_MAX];
  const ssize_t link_size =
      ObserveReadlink(lexical.c_str(), link, sizeof(link));
  const int link_error = link_size < 0 ? errno : 0;
  if (record_regen)
    RecordVpathReadlink(
        lexical, link_size, link_error,
        link_size < 0 ? std::string_view() : std::string_view(link, link_size));
  std::string link_path;
  if (link_size > 0) {
    std::string destination(link, static_cast<size_t>(link_size));
    if (destination.front() != '/')
      destination = ConcatDir(Dirname(lexical), destination);
    AbsPath(destination, &link_path);
  }
  if (local_exists && link_path.empty()) {
    return lexical;
  }

  // GNU make searches matching vpath directives before the global VPATH,
  // regardless of where the VPATH assignment appeared in the makefile.
  for (int pass = 0; pass < 2; ++pass) {
    for (const Vpath& vpath : vpaths_) {
      if (vpath.from_vpath != (pass == 0) ||
          !Pattern(vpath.pattern).Match(lexical))
        continue;
      for (const std::string& directory : vpath.directories) {
        std::string candidate = ConcatDir(directory, lexical);
        if (validation_ok &&
            (candidate.empty() || candidate.size() >= PATH_MAX ||
             candidate.find('\0') != std::string::npos)) {
          *validation_ok = false;
          return {};
        }
        if (!link_path.empty()) {
          std::string absolute;
          AbsPath(candidate, &absolute);
          // A local source-following link is still a VPATH output when the
          // graph is regenerated, including after its provider disappears.
          if (absolute == link_path)
            return candidate;
        }
        if (!local_exists) {
          const bool exists = Exists(candidate);
          const int error = exists ? 0 : errno;
          if (record_regen)
            RecordVpathExists(candidate, exists, error);
          if (exists)
            return candidate;
        }
      }
    }
  }
  return local_exists ? lexical : std::string();
}

void Evaluator::EvalExport(const ExportStmt* stmt) {
  loc_ = stmt->loc();
  last_rule_ = NULL;

  const std::string&& exports = EvalOperand(stmt->expr);
  if (TrimSpace(exports).empty() && stmt->expr->IsEmptyDefinition())
    export_all_variables_ = stmt->is_export;
  for (std::string_view tok : WordScanner(exports)) {
    size_t equal_index = tok.find('=');
    std::string_view lhs;
    if (equal_index == std::string::npos) {
      lhs = tok;
    } else if (equal_index == 0 ||
               (equal_index == 1 &&
                (tok[0] == ':' || tok[0] == '?' || tok[0] == '+'))) {
      // Do not export tokens after an assignment.
      break;
    } else {
      std::string_view rhs;
      AssignOp op;
      ParseAssignStatement(tok, equal_index, &lhs, &rhs, &op);
    }
    Symbol sym = Intern(lhs);
    SetExport(sym, stmt->is_export);
    // A bare export/unexport also defines an absent name as an empty simple
    // variable. Besides affecting origin/flavor and ?=, the empty exported
    // value carries its export attribute through recursive invocations.
    // Assignment directives take a separate path: predefining their name
    // would incorrectly suppress an `export NAME ?= value` assignment.
    if (PeekVar(sym) == Var::Undefined()) {
      // Materialization depends on the caller not already supplying this
      // name. Preserve that negative environment dependency without warning
      // about an undefined reference, and leave special builtins intact.
      used_undefined_vars_.insert(sym);
      Var* value = new SimpleVar("", VarOrigin::FILE, stack_.back(), loc_);
      sym.SetGlobalVar(value);
      TraceVariableAssign(sym, value);
      incremental_->StateWriteVar("global", sym.str(), value);
    }
  }
}

void Evaluator::SetExport(Symbol sym, bool exported) {
  ++recipe_snapshot_epoch_;
  exports_[sym] = exported;
  incremental_->StateWrite("export", "global", sym.str(), exported ? "1" : "0");
  if (export_message_) {
    const char* prefix = "";
    if (!exported) {
      prefix = "un";
    }

    if (export_error_) {
      Error(StringPrintf("*** %s: %sexport is obsolete%s.", sym.c_str(), prefix,
                         export_message_->c_str()));
    } else {
      WARN_LOC(loc(), "%s: %sexport has been deprecated%s.", sym.c_str(),
               prefix, export_message_->c_str());
    }
  }
}

Var* Evaluator::LookupVarGlobal(Symbol name) {
  Var* v = name.GetGlobalVar();
  if (restarted_ && name.str() == "MAKE_RESTARTS")
    MakefileCacheManager::Get().RequireEvaluation();
  if (v->Private() && (current_scope_ || IsEvaluatingCommand()))
    v = Var::Undefined();
  if (incremental_->RecordingStatement())
    incremental_->StateRead(name.str(), v, 'g', true);
  if (v->IsDefined())
    return v;
  used_undefined_vars_.insert(name);
  return v;
}

bool Evaluator::IsTraced(Symbol& name) const {
  if (assignment_tracefile_ == nullptr) {
    return false;
  }

  bool trace_var = g_flags.traced_variables_pattern.size() == 0;
  // trace every variable unless filtered
  if (trace_var) {
    return true;
  }

  for (const auto& pat : g_flags.traced_variables_pattern) {
    if (pat.Match(name.c_str())) {
      return true;
    }
  }
  return false;
}

void Evaluator::TraceVariableLookup(const char* operation,
                                    Symbol& name,
                                    Var* var) {
  if (!IsTraced(name)) {
    return;
  }

  fputs(assignment_sep_, assignment_tracefile_);
  assignment_sep_ = ",\n";
  fprintf(assignment_tracefile_,
          "    {\n"
          "      \"name\": \"%s\",\n"
          "      \"operation\": \"%s\",\n"
          "      \"defined\": %s,\n",
          name.c_str(), operation, var->IsDefined() ? "true" : "false");
  fprintf(assignment_tracefile_, "      \"reference_stack\": [\n");
  CurrentFrame()->PrintJSONTrace(assignment_tracefile_, 8);
  fprintf(assignment_tracefile_,
          "      ]\n"
          "    }");
}

void Evaluator::TraceVariableAssign(Symbol& name, Var* var) {
  if (!IsTraced(name)) {
    return;
  }
  fputs(assignment_sep_, assignment_tracefile_);
  assignment_sep_ = ",\n";
  fprintf(assignment_tracefile_,
          "    {\n"
          "      \"name\": \"%s\",\n"
          "      \"operation\": \"assign\",\n"
          "      \"value\": \"%s\"",
          name.c_str(), var->DebugString().c_str());
  Frame* definition = var->Definition();
  if (definition != nullptr) {
    fprintf(assignment_tracefile_,
            ",\n"
            "      \"value_stack\": [\n");
    definition->PrintJSONTrace(assignment_tracefile_, 8);
    fprintf(assignment_tracefile_, "      ]");
  }
  fprintf(assignment_tracefile_,
          "\n"
          "    }");
}

std::string_view Evaluator::EvalReference(Symbol name,
                                          std::string* out,
                                          uint64_t* borrowed_revision) {
  Var* var = LookupVar(name);
  // Internal probes for bootstrap defaults and absent optional inputs are
  // not Makefile references. Keep their observations for regeneration.
  if (g_flags.warn_undefined_variables && !is_bootstrap_ && !var->IsDefined())
    WARN_LOC(loc(), "warning: undefined variable '%s'", name.c_str());
  const size_t index = name.val();
  if (index >= symbols_for_eval_.size())
    symbols_for_eval_.resize(index + 1);
  if (symbols_for_eval_[index] && index < shell_inputs_.size() &&
      shell_inputs_[index]) {
    // An indirect export can reach the variable whose shell is being
    // prepared. Only fall back across that environment boundary.
    if (borrowed_revision)
      *borrowed_revision = 0;
    if (const auto* original = InvocationEnvironmentValue(name.str()))
      *out += *original;
    return *out;
  }
  if (symbols_for_eval_[index])
    var->SetSelfReferential();
  symbols_for_eval_[index] = true;
  var->Used(this, name);
  std::string_view value;
  if (borrowed_revision && dynamic_cast<SimpleVar*>(var)) {
    CheckStack();
    value = var->String();
    *borrowed_revision = var->FingerprintRevision();
  } else {
    if (borrowed_revision)
      *borrowed_revision = 0;
    var->Eval(this, out);
    value = *out;
  }
  var->CheckCurrentReferencingFile(loc(), name.c_str());
  symbols_for_eval_[index] = false;
  return value;
}

Evaluator::WordIndex* Evaluator::GetWordIndex(std::string_view text,
                                              uint64_t revision) {
  if (!revision || text.size() < 1024 || text.size() > UINT32_MAX)
    return nullptr;
  // Bound retained storage even across loops with many temporary bindings.
  constexpr size_t slots = 4;
  constexpr size_t max_words = 128 * 1024;
  if (!word_indexes_)
    word_indexes_ = std::make_unique<WordIndex[]>(slots);
  auto& index = word_indexes_[revision % slots];
  if (index.revision != revision) {
    index = {};
    index.revision = revision;
  }
  if (index.oversized)
    return nullptr;
  constexpr unsigned min_reads = 4;
  if (index.reads == min_reads)
    return &index;
  if (++index.reads < min_reads)
    return nullptr;
  for (auto word : WordScanner(text)) {
    if (index.words.size() == max_words) {
      index.oversized = true;
      return nullptr;
    }
    index.words.push_back({static_cast<uint32_t>(word.data() - text.data()),
                           static_cast<uint32_t>(word.size())});
  }
  return &index;
}

void Evaluator::AppendWordRange(std::string_view text,
                                uint64_t revision,
                                size_t first,
                                size_t last,
                                std::string* out) {
  if (first > last)
    return;
  // A short prefix never needs a full scan.
  if (last >= 32) {
    if (const auto* index = GetWordIndex(text, revision)) {
      last = std::min(last, index->words.size());
      if (first <= last) {
        const size_t start = index->words[first - 1].offset;
        const auto& end = index->words[last - 1];
        out->append(text.substr(start, end.offset + end.length - start));
      }
      return;
    }
  }
  // GNU Make keeps whitespace between the selected words, including tabs.
  WordScanner words(text);
  size_t start = 0, end = 0, i = 0;
  for (auto it = words.begin(); it != words.end(); ++it) {
    if (++i == first)
      start = it.s;
    end = it.i;
    if (i == last)
      break;
  }
  if (i >= first)
    out->append(text.substr(start, end - start));
}

size_t Evaluator::WordCount(std::string_view text, uint64_t revision) {
  if (const auto* index = GetWordIndex(text, revision))
    return index->words.size();
  WordScanner words(text);
  size_t count = 0;
  for (auto it = words.begin(); it != words.end(); ++it)
    ++count;
  return count;
}

void Evaluator::FilterSimpleVariable(std::string_view pattern,
                                     std::string_view text,
                                     uint64_t revision,
                                     std::string* out) {
  // Repeated lookups in large lists often select only one short word. The
  // revision identifies one immutable spelling, even across scope changes or
  // address reuse. The hash only selects a slot; compare the entire pattern.
  if (!revision || text.size() < 1024 || pattern.empty() ||
      pattern.size() > 64) {
    Pattern(pattern).FilterWords(text, out, false);
    return;
  }
  if (filter_results_.empty())
    filter_results_.resize(512);
  const size_t hash = std::hash<std::string_view>{}(pattern) ^ revision;
  auto& entry = filter_results_[hash % filter_results_.size()];
  if (entry.revision == revision && entry.pattern == pattern) {
    out->append(entry.result);
    return;
  }
  const size_t start = out->size();
  auto* index = pattern.front() == '%' ? nullptr : GetWordIndex(text, revision);
  if (!index || !index->Filter(text, pattern, out))
    Pattern(pattern).FilterWords(text, out, false);
  if (out->size() - start <= 256) {
    entry.pattern = pattern;
    entry.result.assign(*out, start);
    entry.revision = revision;
  }
}

void Evaluator::ApplyRecipeTargetUpdates(Symbol target) {
  auto updates = recipe_target_updates_.find(target);
  if (updates == recipe_target_updates_.end())
    return;
  if (!current_scope_)
    current_scope_ = rule_vars_.at(target);
  for (const auto& update : updates->second)
    current_scope_->Set(update.first, update.second);
}

bool Evaluator::CanSummarizePreparedOperations() const {
  // There is no observer-visible trace to coalesce in this phase. Otherwise
  // replay every original event, including every Intern/read occurrence.
  return !recipe_reads_ && !assignment_tracefile_ &&
         !incremental_->Observing() && !incremental_->RecordingStatement() &&
         !ObservationLog::Active();
}
bool Evaluator::PreparedReadSetSeen(const void* owner,
                                    const void* scope,
                                    const void* read_set) {
  CHECK(CanSummarizePreparedOperations());
  return !prepared_read_sets_
              .emplace(owner, scope, read_set, recipe_snapshot_epoch_)
              .second;
}

Var* Evaluator::LookupVar(Symbol name) {
  if (recipe_reads_)
    recipe_reads_->insert(name);
  Var* result = current_scope_ ? current_scope_->Lookup(name) : nullptr;
  if (!result || !result->IsDefined())
    result = LookupVarGlobal(name);

  if (incremental_->RecordingStatement() || incremental_->Observing())
    incremental_->Read(name.str(), result);
  if (assignment_tracefile_)
    TraceVariableLookup("lookup", name, result);
  return result;
}

Var* Evaluator::PeekVar(Symbol name) {
  if (recipe_reads_)
    recipe_reads_->insert(name);
  Var* result = current_scope_ ? current_scope_->Peek(name) : nullptr;
  if (!result || !result->IsDefined()) {
    result = name.PeekGlobalVar();
    if (result->Private() && (current_scope_ || IsEvaluatingCommand()))
      result = Var::Undefined();
  }

  if (incremental_->RecordingStatement())
    incremental_->StateRead(name.str(), result, 'v', false);
  return result;
}

Var* Evaluator::LookupVarInCurrentScope(Symbol name) {
  if (recipe_reads_)
    recipe_reads_->insert(name);
  Var* result =
      current_scope_ ? current_scope_->Lookup(name) : LookupVarGlobal(name);
  if (incremental_->RecordingStatement())
    incremental_->StateRead(name.str(), result, 's', true);
  if (assignment_tracefile_)
    TraceVariableLookup("scope lookup", name, result);
  return result;
}

Var* Evaluator::PeekVarInCurrentScope(Symbol name) {
  if (recipe_reads_)
    recipe_reads_->insert(name);
  Var* result =
      current_scope_ ? current_scope_->Peek(name) : name.PeekGlobalVar();
  if (incremental_->RecordingStatement())
    incremental_->StateRead(name.str(), result, 's', false);
  return result;
}

std::string Evaluator::EvalOperand(const Value* value) {
  return incremental_->Operand(value);
}

std::string Evaluator::EvalVar(Symbol name) {
  return LookupVar(name)->Eval(this);
}

ScopedFrame Evaluator::Enter(FrameType frame_type,
                             std::string_view name,
                             Loc loc) {
  if (!trace_) {
    return ScopedFrame(this, nullptr);
  }

  Frame* frame = new Frame(frame_type, stack_.back(), loc, name);
  return ScopedFrame(this, frame);
}

std::string Evaluator::GetShell() {
  return EvalVar(kShellSym);
}

std::string Evaluator::GetShellFlag() {
  Var* shell_flags = PeekVar(kShellFlagsSym);
  if (shell_flags->IsDefined())
    return shell_flags->Eval(this);
  return is_posix_ ? "-ec" : "-c";
}

RulesAllowed Evaluator::GetAllowRules() {
  std::string val = EvalVar(kAllowRulesSym);
  if (val == "warning") {
    return RULES_WARNING;
  } else if (val == "error") {
    return RULES_ERROR;
  } else {
    return RULES_ALLOWED;
  }
}

void Evaluator::PrintIncludeStack() {
  for (auto& inc : include_stack_) {
    fprintf(stderr, "In file included from %s:%d:\n", LOCF(inc));
  }
}

void Evaluator::Error(const std::string& msg) {
  PrintIncludeStack();
  ERROR_LOC(loc_, "%s", msg.c_str());
}

void Evaluator::DumpStackStats() const {
  if (!lowest_stack_)
    return;
  LOG_STAT("Max stack use: %zd bytes at %s:%d",
           ((char*)stack_addr_ - (char*)lowest_stack_) + stack_size_,
           LOCF(lowest_loc_));
}

void Evaluator::DumpIncludeJSON(const std::string& filename) const {
  IncludeGraph graph;
  graph.MergeTreeNode(stack_.front());
  FILE* jsonfile;
  if (filename == "-") {
    jsonfile = stdout;
  } else {
    jsonfile = fopen(filename.c_str(), "w");
    if (jsonfile == NULL) {
      fprintf(stderr, "cannot open JSON dump file: %s\n", strerror(errno));
      return;
    }
  }

  graph.DumpJSON(jsonfile);
  fclose(jsonfile);
}

bool Evaluator::IsEvaluatingCommand() const {
  return is_evaluating_command_;
}

void Evaluator::SetEvaluatingCommand(bool evaluating_command) {
  is_evaluating_command_ = evaluating_command;
}

const SymbolSet& Evaluator::used_undefined_vars() {
  return used_undefined_vars_;
}
