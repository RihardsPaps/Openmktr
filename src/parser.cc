// FORK MODIFICATION NOTICE (2026)
// Distinguish assignment names from modifiers and parse unexport bindings.
// Keep computed assignment names for evaluation in the target scope.
// Parse each argv assignment separately from Makefile lines and directives.
// Resume a selected branch's rule after switching to prefix-aware parsing.
// Honor live recipe prefixes across includes and active conditional branches.
// Recognize private modifiers and GNU shell and immediate assignment forms.
// Track literal recipe prefix assignments while reading rules.
// Store simple continued dependency lists without per-word expression trees.
// Skip directive lookups for expansions and uppercase assignments.
// Parse export assignments once and store one conditional frame per endif.
// Share rule comment scanning and borrow input while parsing.
// Own invocation state and publish coherent generations with typed freshness.
// Keep assignment RHS effects out of export-name evaluation.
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

// +build ignore

#include "parser.h"
#include "session.h"

#include <stack>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "eval.h"
#include "expr.h"
#include "file.h"
#include "fileutil.h"
#include "flags.h"
#include "func.h"
#include "loc.h"
#include "log.h"
#include "stats.h"
#include "stmt.h"
#include "strutil.h"

namespace {

// Generated dependency assignments can contain thousands of literal paths
// interleaved with single-word wildcard probes. Keep the slices in source
// order. Only := consumes this representation, and only during direct builds
// where no expression identity or replay record is needed.
class ContinuedList final : public Value {
 public:
  static Value* Parse(const Loc& loc, std::string_view text) {
    if (text.size() < 1024 || g_flags.generate_ninja ||
        g_flags.enable_stat_logs || g_flags.stats_json ||
        g_flags.dump_variable_assignment_trace ||
        HasValidatedEvaluationPrefix() || text.find("\\\n") == text.npos)
      return nullptr;

    std::vector<std::string_view> words;
    words.reserve(text.size() / 48);
    size_t literal_bytes = 0;
    while (!text.empty()) {
      const size_t end = text.find('\n');
      auto word = text.substr(0, end);
      if (end != text.npos) {
        if (!HasSuffix(word, " \\"))
          return nullptr;
        word.remove_suffix(2);
      }
      auto path = word;
      if (HasPrefix(word, kWildcard) && word.back() == ')') {
        path.remove_prefix(kWildcard.size());
        path.remove_suffix(1);
      } else {
        literal_bytes += word.size();
      }
      if (path.empty())
        return nullptr;
      for (unsigned char c : path)
        if (c <= ' ' || c == '\\' || c == '#' || c == '$' || c == '(' ||
            c == ')' || c == '{' || c == '}')
          return nullptr;
      words.push_back(word);
      if (end == text.npos)
        break;
      text.remove_prefix(end + 1);
      while (!text.empty() && (text.front() == ' ' || text.front() == '\t'))
        text.remove_prefix(1);
      if (text.empty())
        words.emplace_back();  // Preserve a final folded newline.
    }
    return new ContinuedList(loc, std::move(words), literal_bytes);
  }

  void Eval(Evaluator*, std::string* out) const override {
    // Probe at expansion time, after assignment precedence and conditional
    // selection. A missing match still has a separator on either side.
    out->reserve(out->size() + literal_bytes_ + words_.size());
    bool first = true;
    for (auto word : words_) {
      if (!first)
        out->push_back(' ');
      first = false;
      if (word.empty() || word.front() != '$') {
        out->append(word);
      } else {
        word.remove_prefix(kWildcard.size());
        word.remove_suffix(1);
        WordWriter writer(out);
        for (const auto& match : Glob(word))
          writer.Write(match);
      }
    }
  }
  bool IsFunc(Evaluator*) const override {
    for (auto word : words_)
      if (!word.empty() && word.front() == '$')
        return true;
    return false;
  }

 private:
  ContinuedList(const Loc& loc,
                std::vector<std::string_view> words,
                size_t literal_bytes)
      : Value(loc), words_(std::move(words)), literal_bytes_(literal_bytes) {}
  std::string DebugString_() const override { return JoinStrings(words_, " "); }
  static constexpr std::string_view kWildcard = "$(wildcard ";
  std::vector<std::string_view> words_;
  size_t literal_bytes_;
};

class DeferredParseError : public Value {
 public:
  DeferredParseError(const Loc& loc, std::string_view source)
      : Value(loc), source_(source) {}

  void Eval(Evaluator*, std::string*) const override {
    ERROR_LOC(Location(), "*** unterminated variable reference.");
  }

  bool IsFunc(Evaluator*) const override { return false; }

 protected:
  std::string DebugString_() const override { return source_; }

 private:
  std::string source_;
};

bool HasUnterminatedReference(std::string_view value) {
  std::vector<char> closers;
  for (size_t i = 0; i < value.size(); ++i) {
    if (value[i] == '$' && i + 1 < value.size()) {
      if (value[i + 1] == '(' || value[i + 1] == '{') {
        closers.push_back(value[i + 1] == '(' ? ')' : '}');
        ++i;
      } else if (value[i + 1] == '$') {
        ++i;
      }
    } else if (!closers.empty() && value[i] == '(' && closers.back() == ')') {
      closers.push_back(')');
    } else if (!closers.empty() && value[i] == closers.back()) {
      closers.pop_back();
    }
  }
  return !closers.empty();
}

Value* ParseAssignmentValue(Loc loc,
                            AssignOp op,
                            std::string_view rhs,
                            ParseExprOpt opt) {
  if (op == AssignOp::COLON_EQ && opt == ParseExprOpt::NORMAL) {
    if (Value* list = ContinuedList::Parse(loc, rhs))
      return list;
  }
  if (op == AssignOp::EQ &&
      HasUnterminatedReference(
          opt == ParseExprOpt::ARGV ? rhs : StripRuleComment(rhs)))
    return new DeferredParseError(loc, rhs);
  return ParseExpr(&loc, rhs, opt);
}

}  // namespace

class Parser {
  struct IfState {
    std::vector<Stmt*>* parent;
    std::vector<Stmt*>* pending_else;
    bool parent_active = false;
    bool taken = false;
  };

  typedef void (Parser::*DirectiveHandler)(std::string_view line,
                                           std::string_view directive);
  typedef std::unordered_map<std::string_view, DirectiveHandler> DirectiveMap;

 public:
  Parser(std::string_view buf, const char* filename, std::vector<Stmt*>* stmts)
      : buf_(buf), out_stmts_(stmts), loc_(filename, 0), fixed_lineno_(false) {}

  Parser(std::string_view buf, const Loc& loc, std::vector<Stmt*>* stmts)
      : buf_(buf), out_stmts_(stmts), loc_(loc), fixed_lineno_(true) {}

  void Parse(Evaluator* immediate = nullptr,
             int start_line = 1,
             bool conditional_tail = false) {
    immediate_ = immediate;
    // A cached conditional may have installed a rule before changing how
    // the remaining lines are parsed. Its recipe can follow the endif.
    if (immediate_ && start_line > 1)
      after_rule_ = immediate_->HasActiveRule();
    for (l_ = 0; l_ < buf_.size();) {
      size_t lf_cnt = 0;
      size_t e = FindEndOfLine(buf_, l_, &lf_cnt);
      if (!fixed_lineno_)
        loc_.lineno++;
      std::string_view line(buf_.data() + l_, e - l_);

      if (!line.empty() && line.back() == '\r')
        line.remove_suffix(1);
      orig_line_with_directives_ = line;
      if (!immediate_) {
        ParseLine(line);
      } else if (loc_.lineno >= start_line) {
        // Only prefix-sensitive inputs take this path. Each active assignment
        // or include may change the prefix used to lex the following line.
        recipe_prefix_ = immediate_->recipe_prefix();
        if (conditional_tail && if_stack_.empty() && define_name_.empty() &&
            !(after_rule_ && !line.empty() && line.front() == recipe_prefix_)) {
          const auto keyword = GetDirective(TrimLeftSpace(line));
          if (keyword == "else" || keyword == "endif")
            break;
        }
        ParseLine(line);
        if (active_)
          for (Stmt* statement : *out_stmts_)
            statement->Eval(immediate_);
        out_stmts_->clear();
      }
      if (!fixed_lineno_)
        loc_.lineno += lf_cnt - 1;
      if (e == buf_.size())
        break;

      l_ = e + 1;
    }

    if (!if_stack_.empty())
      ERROR_LOC(Loc(loc_.filename, loc_.lineno + 1), "*** missing `endif'.");
    if (!define_name_.empty())
      ERROR_LOC(Loc(loc_.filename, define_start_line_),
                "*** missing `endef', unterminated `define'.");
  }

  static std::vector<ParseErrorStmt*>& Errors() {
    struct State {
      std::vector<ParseErrorStmt*> errors;
    };
    return SessionService<State>().errors;
  }

 private:
  void Error(const std::string& msg) {
    ParseErrorStmt* stmt = new ParseErrorStmt();
    stmt->set_loc(loc_);
    stmt->msg = msg;
    out_stmts_->push_back(stmt);
    Errors().push_back(stmt);
  }

  void ParseLine(std::string_view line) {
    if (!define_name_.empty()) {
      ParseInsideDefine(line);
      return;
    }

    if (line.empty() || (line.size() == 1 && line[0] == '\r'))
      return;

    current_directive_ = AssignDirective::NONE;

    if (line[0] == recipe_prefix_ && after_rule_) {
      CommandStmt* stmt = new CommandStmt();
      stmt->set_loc(loc_);
      Loc mutable_loc(loc_);
      stmt->expr =
          ParseExpr(&mutable_loc, line.substr(1), ParseExprOpt::COMMAND);
      stmt->orig = line;
      out_stmts_->push_back(stmt);
      return;
    }

    line = TrimLeftSpace(line);

    if (line.empty() || line[0] == '#')
      return;

    if (!active_) {
      const auto keyword = GetDirective(line);
      if (keyword != "ifdef" && keyword != "ifndef" && keyword != "ifeq" &&
          keyword != "ifneq" && keyword != "else" && keyword != "endif")
        return;
    }
    if (!HandleDirective(line))
      ParseRuleOrAssign(line);
  }

  // Recognize :=, ::= and :::= before treating a colon as a rule separator.
  static size_t AssignmentEquals(std::string_view line, size_t pos) {
    if (pos == std::string_view::npos)
      return pos;
    size_t end = pos;
    while (end < line.size() && line[end] == ':' && end - pos < 3)
      ++end;
    return end < line.size() && line[end] == '=' ? end : std::string_view::npos;
  }

  void ParseRuleOrAssign(std::string_view line) {
    size_t sep = FindThreeOutsideParen(line, ':', '=', ';');
    if (sep == std::string::npos || line[sep] == ';') {
      ParseRule(line, std::string::npos);
    } else if (const size_t equals = AssignmentEquals(line, sep);
               equals != std::string_view::npos) {
      ParseAssign(line, equals);
    } else if (line[sep] == ':') {
      ParseRule(line, sep);
    } else {
      CHECK(false);
    }
  }

  void ParseRule(std::string_view line, size_t sep) {
    if (current_directive_ != AssignDirective::NONE) {
      if (static_cast<int>(current_directive_) &
          static_cast<int>(AssignDirective::EXPORT)) {
        CreateExport(line, true);
        return;
      }
      if (sep != std::string::npos) {
        sep += orig_line_with_directives_.size() - line.size();
      }
      line = orig_line_with_directives_;
    }

    const auto trimmed = TrimLeftSpace(line);
    if (sep != std::string_view::npos)
      sep -= line.size() - trimmed.size();
    line = trimmed;
    if (line.empty())
      return;

    if (orig_line_with_directives_[0] == recipe_prefix_) {
      Error("*** commands commence before first target.");
      return;
    }

    RuleStmt* rule_stmt = new RuleStmt();
    rule_stmt->has_literal_colon = sep != std::string::npos && line[sep] == ':';
    rule_stmt->set_loc(loc_);

    size_t found =
        FindTwoOutsideParen(StripRuleComment(line).substr(sep + 1), '=', ';');
    Loc mutable_loc(loc_);
    if (found != std::string::npos) {
      found += sep + 1;

      auto lhs = TrimSpace(line.substr(0, found));
      if (line[found] == '=' && rule_stmt->has_literal_colon &&
          sep < lhs.size() && lhs.substr(sep + 1).find('$') != lhs.npos) {
        rule_stmt->assignment_name =
            ParseExpr(&mutable_loc, lhs.substr(sep + 1));
        lhs = lhs.substr(0, sep + 1);
      }
      rule_stmt->lhs = ParseExpr(&mutable_loc, lhs);
      if (line[found] == ';') {
        rule_stmt->sep = RuleStmt::SEP_SEMICOLON;
      } else if (line[found] == '=') {
        if (line.size() > (found + 2) && line[found + 1] == '$' &&
            line[found + 2] == '=') {
          rule_stmt->sep = RuleStmt::SEP_FINALEQ;
          found += 2;
        } else {
          rule_stmt->sep = RuleStmt::SEP_EQ;
        }
      }
      ParseExprOpt opt = rule_stmt->sep == RuleStmt::SEP_SEMICOLON
                             ? ParseExprOpt::COMMAND
                             : ParseExprOpt::NORMAL;
      rule_stmt->rhs =
          ParseExpr(&mutable_loc, TrimLeftSpace(line.substr(found + 1)), opt);
    } else {
      rule_stmt->lhs = ParseExpr(&mutable_loc, line);
      rule_stmt->sep = RuleStmt::SEP_NULL;
      rule_stmt->rhs = NULL;
    }
    out_stmts_->push_back(rule_stmt);
    // Standalone function expressions execute their own effects and do not
    // introduce a rule context for following tab-indented lines. In
    // particular, $(eval ...) may define a rule, but that rule comes from the
    // eval text parsed below, not from the line containing the function call.
    const bool standalone_expansion = [&] {
      for (std::string_view prefix :
           {"$(error ", "$(warning ", "$(info ", "$(eval "}) {
        if (line.substr(0, prefix.size()) != prefix)
          continue;
        // The whole line must be one function expression; a variable
        // reference or a function expression followed by a target is a rule.
        size_t depth = 1;
        for (size_t i = 2; i < line.size(); ++i) {
          if (line[i] == '$' && i + 1 < line.size() && line[i + 1] == '(') {
            ++depth;
            ++i;
          } else if (line[i] == ')' && --depth == 0) {
            return TrimSpace(line.substr(i + 1)).empty();
          }
        }
      }
      return false;
    }();
    after_rule_ = !standalone_expansion;
  }

  void ParseAssign(std::string_view line, size_t separator_pos) {
    if (separator_pos == 0) {
      Error("*** empty variable name ***");
      return;
    }
    std::string_view lhs;
    std::string_view rhs;
    AssignOp op;
    ParseAssignStatement(line, separator_pos, &lhs, &rhs, &op);

    // Keep the ordinary lexical path for parsed eval snippets. File
    // evaluation rechecks the live binding after each selected statement.
    if (!immediate_ && lhs == ".RECIPEPREFIX" && if_stack_.empty()) {
      const auto value = StripRuleComment(rhs);
      recipe_prefix_ = value.empty() ? '\t' : value.front();
    }

    // If rhs starts with '$=', this is 'final assignment',
    // e.g., a combination of the assignment and
    //  .KATI_READONLY := <lhs>
    // statement. Note that we assume that ParseAssignStatement
    // trimmed the left
    bool is_final = (rhs.size() >= 2 && rhs[0] == '$' && rhs[1] == '=');
    if (is_final) {
      rhs = TrimLeftSpace(rhs.substr(2));
    }

    AssignStmt* stmt = new AssignStmt();
    Loc mutable_loc(loc_);
    stmt->set_loc(loc_);
    stmt->lhs = ParseExpr(&mutable_loc, lhs);
    stmt->rhs =
        ParseAssignmentValue(mutable_loc, op, rhs, ParseExprOpt::NORMAL);
    stmt->orig_rhs = rhs;
    stmt->op = op;
    stmt->directive = current_directive_;
    stmt->is_final = is_final;
    out_stmts_->push_back(stmt);
    after_rule_ = false;
  }

  void ParseInclude(std::string_view line, std::string_view directive) {
    IncludeStmt* stmt = new IncludeStmt();
    stmt->set_loc(loc_);
    Loc mutable_loc(loc_);
    stmt->expr = ParseExpr(&mutable_loc, line);
    stmt->should_exist = directive[0] == 'i';
    out_stmts_->push_back(stmt);
    after_rule_ = false;
  }

  void ParseLoad(std::string_view, std::string_view) {
    // GNU Make's `load` directive executes a dynamically loaded make
    // extension. Kati translates makefiles into a portable Ninja graph and
    // deliberately does not embed or require GNU's extension ABI. Reject it
    // explicitly rather than treating the line as a malformed rule and
    // risking a silently incomplete graph.
    Error(
        "*** load: dynamic make extensions are unsupported by parallel Kati; "
        "translate the extension's makefile effects into ordinary make "
        "syntax");
    after_rule_ = false;
  }

  void ParseVpath(std::string_view line, std::string_view) {
    VpathStmt* stmt = new VpathStmt();
    Loc mutable_loc(loc_);
    stmt->set_loc(loc_);
    stmt->expr = ParseExpr(&mutable_loc, line);
    out_stmts_->push_back(stmt);
    after_rule_ = false;
  }

  void ParseUndefine(std::string_view line, std::string_view) {
    UndefineStmt* stmt = new UndefineStmt();
    Loc mutable_loc(loc_);
    stmt->set_loc(loc_);
    stmt->lhs = ParseExpr(&mutable_loc, TrimSpace(line));
    out_stmts_->push_back(stmt);
    after_rule_ = false;
  }

  void ParseDefine(std::string_view line, std::string_view) {
    line = TrimSpace(line);
    if (line.empty()) {
      Error("*** empty variable name.");
      return;
    }
    const size_t separator = FindThreeOutsideParen(line, ':', '=', ';');
    define_op_ = AssignOp::EQ;
    const size_t equals = AssignmentEquals(line, separator);
    if (equals != std::string_view::npos) {
      std::string_view rhs;
      ParseAssignStatement(line, equals, &define_name_, &rhs, &define_op_);
      if (!rhs.empty()) {
        // GNU make warns about trailing text but still consumes the body
        // through endef and assigns it to the parsed variable name.
        WARN_LOC(loc_, "extraneous text after 'define' directive");
      }
    } else {
      define_name_ = line;
    }
    if (define_name_.empty()) {
      Error("*** empty variable name.");
      return;
    }
    num_define_nest_ = 1;
    define_start_ = 0;
    define_start_line_ = loc_.lineno;
    after_rule_ = false;
  }

  void ParseInsideDefine(std::string_view line) {
    line = TrimLeftSpace(line);
    std::string_view directive = GetDirective(line);
    if (directive == "define")
      num_define_nest_++;
    else if (directive == "endef")
      num_define_nest_--;
    if (num_define_nest_ > 0) {
      if (define_start_ == 0)
        define_start_ = l_;
      return;
    }

    std::string_view rest = TrimRightSpace(
        RemoveComment(TrimLeftSpace(line.substr(sizeof("endef") - 1))));
    if (!rest.empty()) {
      WARN_LOC(loc_, "extraneous text after `endef' directive");
    }

    AssignStmt* stmt = new AssignStmt();
    stmt->set_loc(Loc(loc_.filename, define_start_line_));
    Loc mutable_loc(stmt->loc());
    stmt->lhs = ParseExpr(&mutable_loc, define_name_);
    mutable_loc.lineno++;
    std::string_view rhs;
    if (define_start_)
      rhs = buf_.substr(define_start_, l_ - define_start_ - 1);
    stmt->rhs = ParseExpr(&mutable_loc, rhs, ParseExprOpt::DEFINE);
    stmt->orig_rhs = rhs;
    stmt->op = define_op_;
    stmt->directive = current_directive_;
    out_stmts_->push_back(stmt);
    define_name_ = std::string_view();
  }

  void ParseIf(std::string_view line, std::string_view directive) {
    ParseCondition(line, directive, false);
  }

  void ParseCondition(std::string_view line,
                      std::string_view directive,
                      bool chained) {
    auto* stmt = new IfStmt();
    stmt->set_loc(loc_);
    if (!fixed_lineno_ && !immediate_)
      stmt->file_text = buf_;
    const bool negate = directive[2] == 'n';
    if (directive == "ifdef" || directive == "ifndef") {
      stmt->op = negate ? CondOp::IFNDEF : CondOp::IFDEF;
      Loc mutable_loc(loc_);
      stmt->lhs = ParseExpr(&mutable_loc, line);
      stmt->rhs = nullptr;
    } else {
      stmt->op = negate ? CondOp::IFNEQ : CondOp::IFEQ;
      if (!ParseIfEqCond(line, stmt)) {
        Error("*** invalid syntax in conditional.");
        return;
      }
    }
    if (immediate_) {
      if (!chained)
        if_stack_.push({out_stmts_, &stmt->false_stmts, active_, false});
      auto& frame = if_stack_.top();
      frame.pending_else = &stmt->false_stmts;
      active_ = frame.parent_active && !frame.taken &&
                immediate_->EvalCondition(stmt);
      frame.taken |= active_;
      return;
    }
    out_stmts_->push_back(stmt);
    // An else-if is a nested AST node but shares its parent's endif.
    if (chained)
      if_stack_.top().pending_else = &stmt->false_stmts;
    else
      if_stack_.push({out_stmts_, &stmt->false_stmts});
    out_stmts_ = &stmt->true_stmts;
  }

  bool ParseIfEqCond(std::string_view s, IfStmt* stmt) {
    if (s.empty()) {
      return false;
    }

    Loc mutable_loc(loc_);
    if (s[0] == '(' && s[s.size() - 1] == ')') {
      s = s.substr(1, s.size() - 2);
      char terms[] = {',', '\0'};
      size_t n;
      stmt->lhs =
          ParseExprImpl(&mutable_loc, s, terms, ParseExprOpt::NORMAL, &n, true);
      if (n >= s.size() || s[n] != ',')
        return false;
      s = TrimLeftSpace(s.substr(n + 1));
      stmt->rhs =
          ParseExprImpl(&mutable_loc, s, NULL, ParseExprOpt::NORMAL, &n);
      s = TrimLeftSpace(s.substr(std::min(n, s.size())));
    } else {
      for (int i = 0; i < 2; i++) {
        if (s.empty())
          return false;
        char quote = s[0];
        if (quote != '\'' && quote != '"')
          return false;
        size_t end = s.find(quote, 1);
        if (end == std::string::npos)
          return false;
        Value* v =
            ParseExpr(&mutable_loc, s.substr(1, end - 1), ParseExprOpt::NORMAL);
        if (i == 0)
          stmt->lhs = v;
        else
          stmt->rhs = v;
        s = TrimLeftSpace(s.substr(end + 1));
      }
    }
    if (!s.empty()) {
      WARN_LOC(loc_, "extraneous text after `ifeq' directive");
      return true;
    }
    return true;
  }

  void ParseElse(std::string_view line, std::string_view) {
    if (!CheckIfStack("else"))
      return;
    auto& st = if_stack_.top();
    if (!st.pending_else) {
      Error("*** only one `else' per conditional.");
      return;
    }
    if (immediate_)
      active_ = st.parent_active && !st.taken;
    else
      out_stmts_ = st.pending_else;
    st.pending_else = nullptr;
    line = TrimLeftSpace(line);
    if (line.empty())
      return;
    const auto directive = GetDirective(line);
    if (directive == "ifdef" || directive == "ifndef" || directive == "ifeq" ||
        directive == "ifneq")
      ParseCondition(DirectiveBody(line, directive), directive, true);
    else
      WARN_LOC(loc_, "extraneous text after `else' directive");
  }

  void ParseEndif(std::string_view line, std::string_view) {
    if (!CheckIfStack("endif"))
      return;
    if (!line.empty()) {
      Error("extraneous text after `endif` directive");
      return;
    }
    out_stmts_ = if_stack_.top().parent;
    if (immediate_)
      active_ = if_stack_.top().parent_active;
    if_stack_.pop();
  }

  void CreateExport(std::string_view line, bool is_export) {
    ExportStmt* stmt = new ExportStmt;
    stmt->set_loc(loc_);
    Loc mutable_loc(loc_);
    stmt->expr = ParseExpr(&mutable_loc, line);
    stmt->is_export = is_export;
    out_stmts_->push_back(stmt);
  }

  void ParseModifier(std::string_view line, std::string_view directive) {
    const auto modifier = directive == "export"    ? AssignDirective::EXPORT
                          : directive == "private" ? AssignDirective::PRIVATE
                                                   : AssignDirective::OVERRIDE;
    current_directive_ = static_cast<AssignDirective>(
        static_cast<int>(current_directive_) | static_cast<int>(modifier));
    if (!HandleDirective(line))
      ParseRuleOrAssign(line);
  }

  void ParseUnexport(std::string_view line, std::string_view) {
    const auto sep = FindThreeOutsideParen(line, ':', '=', ';');
    if (AssignmentEquals(line, sep) != std::string_view::npos) {
      current_directive_ = AssignDirective::UNEXPORT;
      ParseRuleOrAssign(line);
    } else {
      CreateExport(line, false);
    }
  }
  bool CheckIfStack(const char* keyword) {
    if (if_stack_.empty()) {
      Error(StringPrintf("*** extraneous `%s'.", keyword));
      return false;
    }
    return true;
  }

  std::string_view RemoveComment(std::string_view line) {
    size_t i = FindOutsideParen(line, '#');
    if (i == std::string::npos)
      return line;
    return line.substr(0, i);
  }

  std::string_view GetDirective(std::string_view line) {
    // Inspect at most one character beyond the longest directive.
    const auto prefix = line.substr(0, sizeof("override"));
    return prefix.substr(0, prefix.find_first_of(" \t#"));
  }

  std::string_view DirectiveBody(std::string_view line,
                                 std::string_view directive) {
    return TrimRightSpace(
        RemoveComment(TrimLeftSpace(line.substr(directive.size()))));
  }

  bool HandleDirective(std::string_view line) {
    // Expanded package templates are mostly variable assignments and
    // references. Only lowercase words and -include can be directives.
    if (line.size() < 4 || (line[0] != '-' && (line[0] < 'a' || line[0] > 'z')))
      return false;
    const auto directive = GetDirective(line);
    auto found = make_directives_.find(directive);
    if (found == make_directives_.end())
      return false;
    if (current_directive_ != AssignDirective::NONE &&
        found->second != &Parser::ParseModifier &&
        found->second != &Parser::ParseDefine)
      return false;
    const auto body = DirectiveBody(line, directive);
    // A directive name is also a valid variable name.
    if (found->second == &Parser::ParseModifier &&
        (HasPrefix(body, "=") || HasPrefix(body, ":=") ||
         HasPrefix(body, "+=") || HasPrefix(body, "?=") ||
         HasPrefix(body, "!=") || HasPrefix(body, "::=") ||
         HasPrefix(body, ":::=") ||
         (current_directive_ != AssignDirective::NONE && body.empty())))
      return false;
    (this->*found->second)(body, directive);
    return true;
  }

  std::string_view buf_;
  size_t l_;
  // Represents if we just parsed a rule or an expression.
  // Expressions are included because they can expand into
  // a rule, see testcase/rule_in_var.mk.
  char recipe_prefix_ = '\t';
  bool after_rule_ = false;

  std::vector<Stmt*>* out_stmts_;

  std::string_view define_name_;
  AssignOp define_op_ = AssignOp::EQ;
  int num_define_nest_ = 0;
  size_t define_start_;
  int define_start_line_;

  std::string_view orig_line_with_directives_;
  AssignDirective current_directive_;

  std::stack<IfState> if_stack_;

  Loc loc_;
  bool fixed_lineno_;
  Evaluator* immediate_ = nullptr;
  bool active_ = true;

  const static DirectiveMap make_directives_;
};

void Parse(Makefile* mk) {
  COLLECT_STATS("parse file time");
  Parser parser(mk->buf(), mk->filename().c_str(), mk->mutable_stmts());
  parser.Parse();
}

void EvalMakefile(const Makefile& mk, Evaluator* ev) {
  int start = 1;
  // Ordinary files reuse the cached AST. Never reuse a recipe parsed with
  // the wrong incoming prefix, including a change made by a nested include.
  if (mk.buf().find(".RECIPEPREFIX") == std::string::npos) {
    auto stmt = mk.stmts().begin();
    for (; stmt != mk.stmts().end() && ev->recipe_prefix() == '\t'; ++stmt)
      (*stmt)->Eval(ev);
    if (stmt == mk.stmts().end())
      return;
    start = (*stmt)->loc().lineno;
  }
  std::vector<Stmt*> line;
  Parser parser(mk.buf(), mk.filename().c_str(), &line);
  parser.Parse(ev, start);
}

void EvalConditionalTail(std::string_view file,
                         const Loc& start,
                         Evaluator* ev) {
  std::vector<Stmt*> line;
  Parser parser(file, start.filename, &line);
  parser.Parse(ev, start.lineno, true);
}

void Parse(std::string_view buf,
           const Loc& loc,
           std::vector<Stmt*>* out_stmts) {
  COLLECT_STATS("parse eval time");
  ParseNoStats(buf, loc, out_stmts);
}

void ParseNoStats(std::string_view buf,
                  const Loc& loc,
                  std::vector<Stmt*>* out_stmts) {
  Parser parser(buf, loc, out_stmts);
  parser.Parse();
}

const Parser::DirectiveMap Parser::make_directives_ = {
    {"include", &Parser::ParseInclude},   {"-include", &Parser::ParseInclude},
    {"sinclude", &Parser::ParseInclude},  {"define", &Parser::ParseDefine},
    {"load", &Parser::ParseLoad},         {"vpath", &Parser::ParseVpath},
    {"undefine", &Parser::ParseUndefine}, {"ifdef", &Parser::ParseIf},
    {"ifndef", &Parser::ParseIf},         {"ifeq", &Parser::ParseIf},
    {"ifneq", &Parser::ParseIf},          {"else", &Parser::ParseElse},
    {"endif", &Parser::ParseEndif},       {"override", &Parser::ParseModifier},
    {"private", &Parser::ParseModifier},  {"export", &Parser::ParseModifier},
    {"unexport", &Parser::ParseUnexport}};

static void ParseAssignmentName(std::string_view line,
                                size_t sep,
                                std::string_view* lhs,
                                AssignOp* op) {
  CHECK(sep != 0);
  *op = AssignOp::EQ;
  size_t lhs_end = sep;
  switch (line[sep - 1]) {
    case ':':
      while (lhs_end > 0 && line[lhs_end - 1] == ':' && sep - lhs_end < 3)
        --lhs_end;
      *op = sep - lhs_end == 3 ? AssignOp::ESCAPED_EQ : AssignOp::COLON_EQ;
      break;
    case '!':
      --lhs_end;
      *op = AssignOp::SHELL_EQ;
      break;
    case '+':
      lhs_end--;
      *op = AssignOp::PLUS_EQ;
      break;
    case '?':
      lhs_end--;
      *op = AssignOp::QUESTION_EQ;
      break;
  }
  *lhs = TrimSpace(line.substr(0, lhs_end));
}

AssignStmt* ParseArgvAssignment(std::string_view arg) {
  Loc loc("*command line*", 1);
  const size_t equal = arg.find('=');
  if (equal == std::string_view::npos ||
      arg.substr(0, equal).find_first_of("\r\n") != std::string_view::npos)
    ERROR_LOC(loc, "*** invalid variable assignment.");
  if (!equal)
    ERROR_LOC(loc, "*** empty variable name.");

  auto* stmt = new AssignStmt();
  std::string_view lhs;
  ParseAssignmentName(arg, equal, &lhs, &stmt->op);
  // Only horizontal whitespace separates the operator from the value.
  // Newlines, including leading ones, are data within this single argument.
  auto rhs = arg.substr(equal + 1);
  while (!rhs.empty() && (rhs.front() == ' ' || rhs.front() == '\t'))
    rhs.remove_prefix(1);
  stmt->set_loc(loc);
  stmt->directive = AssignDirective::NONE;
  stmt->lhs = ParseExpr(&loc, lhs, ParseExprOpt::ARGV);
  stmt->rhs = ParseAssignmentValue(loc, stmt->op, rhs, ParseExprOpt::ARGV);
  stmt->orig_rhs = rhs;
  return stmt;
}

void ParseAssignStatement(std::string_view line,
                          size_t sep,
                          std::string_view* lhs,
                          std::string_view* rhs,
                          AssignOp* op) {
  ParseAssignmentName(line, sep, lhs, op);
  *rhs = TrimLeftSpace(line.substr(std::min(sep + 1, line.size())));
}

const std::vector<ParseErrorStmt*>& GetParseErrors() {
  return Parser::Errors();
}
