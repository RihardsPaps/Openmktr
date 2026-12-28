// FORK MODIFICATION NOTICE (2026)
// Preserve caller locations and recognize diagnostic-only recipe expressions.
// Expose the unexpanded literal prefix for touch-mode recipe selection.
// Identify explicit recursive recipe references before expansion.
// Follow live global bindings in target appends and reject stale identities.
// Check parsed recipe functions without evaluating their arguments.
// Preserve carriage returns and backslash-newline pairs in argv values.
// Allow immediate consumers to read literal text directly.
// Borrow simple references once recording stops and report their revision.
// Borrow direct references for immediate use outside incremental replay.
// Recognize empty literals and expression lists without expanding references.
// Reuse literal separators when folding long continued expressions.
// Parse single-delimiter function arguments without repeated string searches.
// Avoid retaining transient literal assignments and unused identity strings.
// Read plain variable and function names directly from the expression text.
// Use built-in replay classification and avoid single-literal list allocations.
// Share reference evaluation and pattern substitutions.
// Read nested recipe expressions from their original storage.
// Propagate exact fingerprint memo eligibility through immutable AST children.
// Own invocation state and publish coherent generations with typed freshness.
// Flatten concatenation identities so repeated += does not exhaust runtime AST
// depth. Validate serialized runtime expressions before lazily restoring their
// ASTs. Share immutable serialized expression storage until an AST is needed.
// Preserve the recipe caller's location in restored expressions.
// Restore unevaluated expressions from checked runtime recipe records.
// Track and validate incremental evaluation, include proofs and imported Ninja
// graphs. Changed by the Openmktr fork, maintained by Rihards Paps and Haralds
// Paps. Changed pattern substitution, build execution, evaluation, and
// portability. Upstream material retains its Apache-2.0 terms. Fork
// modifications are covered by Mozilla Public License 2.0; see
// docs/LICENSING.md and NOTICE at the repository root. Original notices below
// remain applicable.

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

#include "expr.h"
#include <algorithm>
#include "fileutil.h"
#include "graph_optimization.h"
#include "incremental_eval.h"

#include <array>
#include <vector>

#include "eval.h"
#include "func.h"
#include "log.h"
#include "stringprintf.h"
#include "strutil.h"
#include "var.h"

Evaluable::Evaluable(const Loc& loc) : loc_(loc) {}

Evaluable::~Evaluable() {}

std::string Evaluable::Eval(Evaluator* ev) const {
  std::string s;
  Eval(ev, &s);
  return s;
}

Value::Value(const Loc& loc) : Evaluable(loc) {}

Value::~Value() {}

std::string_view Value::IncrementalIdentity() const {
  if (incremental_identity_ && !IdentityCurrent())
    return {};
  if (!incremental_identity_) {
    auto identity = std::make_unique<std::string>();
    if (!AppendIncrementalIdentity(identity.get()) || identity->empty())
      return {};
    incremental_identity_ = std::move(identity);
  }
  return *incremental_identity_;
}

std::string Value::DebugString(const Value* v) {
  return v ? NoLineBreak(v->DebugString_()) : "(null)";
}

class Literal : public Value {
 public:
  bool SupportsFingerprintMemoization() const override { return true; }
  bool AppendIncrementalIdentity(std::string* data) const override {
    AppendGraphString("literal", data);
    AppendGraphString(s_, data);
    return true;
  }
  explicit Literal(std::string_view s, const Loc& loc = Loc())
      : Value(loc), s_(s) {}

  std::string_view val() const { return s_; }

  bool IsEmptyDefinition() const override { return s_.empty(); }
  virtual bool IsFunc(Evaluator*) const override { return false; }

  virtual void Eval(Evaluator* ev, std::string* s) const override {
    ev->CheckStack();
    s->append(s_.begin(), s_.end());
  }

  std::string_view EvalImmediate(Evaluator* ev,
                                 std::string*,
                                 uint64_t* revision) const override {
    ev->CheckStack();
    if (revision)
      *revision = 0;
    return s_;
  }

  virtual bool IsLiteral() const override { return true; }
  virtual std::string_view GetLiteralValueUnsafe() const override { return s_; }

  virtual std::string DebugString_() const override { return std::string(s_); }

 private:
  std::string_view s_;
};

bool TryEvalLiteralAssignment(Evaluator* ev, std::string_view text) {
  // Leave possible directives, computed names and multiline input to Parser.
  if (text.empty() || (text.front() >= 'a' && text.front() <= 'z') ||
      ev->incremental_evaluator()->CanRecord())
    return false;
  const size_t sep = text.find(":=");
  if (sep == std::string_view::npos)
    return false;
  for (char c : text) {
    if (c == '$' || c == '#' || c == '\\' || c == '\n' || c == '\r' || !c)
      return false;
  }
  const auto name = TrimRightSpace(text.substr(0, sep));
  const auto value = TrimLeftSpace(text.substr(sep + 2));
  if (!IsShellIdentifier(name) || value.empty())
    return false;

  // := copies its result. Keep normal precedence, tracing and side effects
  // through statement dispatch without retaining the expansion or its AST.
  Literal lhs(name), rhs(value);
  AssignStmt stmt;
  stmt.set_loc(ev->loc());
  stmt.lhs = &lhs;
  stmt.rhs = &rhs;
  stmt.orig_rhs = value;
  stmt.op = AssignOp::COLON_EQ;
  stmt.directive = AssignDirective::NONE;
  stmt.Eval(ev);
  return true;
}

class ValueList : public Value {
 public:
  bool IsEmptyDefinition() const override { return vals_.empty(); }
  std::string_view LeadingLiteral() const override {
    std::string_view prefix;
    VisitLeaves([&](const Value* child) {
      prefix = child->LeadingLiteral();
      return false;
    });
    return prefix;
  }
  bool ReferencesMake() const override {
    return !VisitLeaves(
        [](const Value* child) { return !child->ReferencesMake(); });
  }
  bool ContainsEval() const override {
    return !VisitLeaves(
        [](const Value* child) { return !child->ContainsEval(); });
  }
  bool SupportsFingerprintMemoization() const override {
    return VisitLeaves([](const Value* child) {
      return child->SupportsFingerprintMemoization();
    });
  }
  bool IsIncrementalCandidate(bool full) const override {
    return full && vals_.size() >= 4;
  }
  bool AppendIncrementalIdentity(std::string* data) const override {
    AppendGraphString("list", data);
    return VisitLeaves([&](const Value* child) {
      const auto identity = child->IncrementalIdentity();
      if (identity.empty())
        return false;
      AppendGraphString(identity, data);
      return true;
    });
  }
  ValueList(const Loc& loc, Value* v1, Value* v2, Value* v3)
      : Value(loc), vals_{v1, v2, v3} {}

  ValueList(const Loc& loc, Value* v1, Value* v2) : Value(loc), vals_{v1, v2} {}

  ValueList(const Loc& loc, std::vector<Value*>* values) : Value(loc) {
    values->shrink_to_fit();
    values->swap(vals_);
  }

  virtual ~ValueList() {
    if (DrainingSession())
      return;
    for (Value* v : vals_) {
      delete v;
    }
  }

  virtual bool IsFunc(Evaluator* ev) const override {
    for (Value* v : vals_) {
      if (v->IsFunc(ev)) {
        return true;
      }
    }
    return false;
  }

  virtual void Eval(Evaluator* ev, std::string* s) const override {
    EvaluationRegion region(ev, this, s);
    if (region.reused())
      return;
    ev->CheckStack();
    for (Value* v : vals_) {
      v->Eval(ev, s);
    }
  }

  virtual std::string DebugString_() const override {
    std::string r;
    for (Value* v : vals_) {
      if (r.empty()) {
        r += "ValueList(";
      } else {
        r += ", ";
      }
      r += DebugString(v);
    }
    if (!r.empty())
      r += ")";
    return r;
  }

 private:
  // Long += chains must not consume the C++ call stack. Flat expressions
  // need no scratch storage.
  template <class Visit>
  bool VisitLeaves(Visit visit) const {
    std::vector<const Value*> pending;
    for (const Value* child : vals_) {
      for (;;) {
        if (const auto* list = dynamic_cast<const ValueList*>(child)) {
          pending.insert(pending.end(), list->vals_.rbegin(),
                         list->vals_.rend());
        } else if (!visit(child)) {
          return false;
        }
        if (pending.empty())
          break;
        child = pending.back();
        pending.pop_back();
      }
    }
    return true;
  }

  std::vector<Value*> vals_;
};

class SymRef : public Value {
 public:
  bool SupportsFingerprintMemoization() const override { return true; }
  bool AppendIncrementalIdentity(std::string* data) const override {
    AppendGraphString("reference", data);
    AppendGraphString(name_.str(), data);
    return true;
  }
  explicit SymRef(const Loc& loc, Symbol n) : Value(loc), name_(n) {}
  virtual ~SymRef() {}

  virtual bool IsFunc(Evaluator*) const override {
    // This is a heuristic, where say that if a variable has positional
    // parameters, we think it is likely to be a function. Callers can use
    // .KATI_SYMBOLS to extract variables and their values, without evaluating
    // macros that are likely to have side effects.
    return IsInteger(name_.str());
  }

  virtual void Eval(Evaluator* ev, std::string* s) const override {
    EvaluationRegion region(ev, this, s);
    if (region.reused())
      return;
    ev->CheckStack();
    ev->EvalReference(name_, s);
  }

  std::string_view EvalImmediate(Evaluator* ev,
                                 std::string* scratch,
                                 uint64_t* revision) const override {
    if (ev->incremental_evaluator()->CanRecord())
      return Value::EvalImmediate(ev, scratch, revision);
    ev->CheckStack();
    uint64_t unused;
    return ev->EvalReference(name_, scratch, revision ? revision : &unused);
  }

  virtual std::string DebugString_() const override {
    return StringPrintf("SymRef(%s)", name_.c_str());
  }
  bool ReferencesMake() const override { return name_.str() == "MAKE"; }

 private:
  Symbol name_;
};

class VarRef : public Value {
 public:
  bool SupportsFingerprintMemoization() const override {
    return name_->SupportsFingerprintMemoization();
  }
  bool IsIncrementalCandidate(bool full) const override { return full; }
  bool AppendIncrementalIdentity(std::string* data) const override {
    const auto identity = name_->IncrementalIdentity();
    if (identity.empty())
      return false;
    AppendGraphString("dynamic-reference", data);
    AppendGraphString(identity, data);
    return true;
  }
  explicit VarRef(const Loc& loc, Value* n) : Value(loc), name_(n) {}
  virtual ~VarRef() {
    if (DrainingSession())
      return;
    delete name_;
  }

  virtual bool IsFunc(Evaluator*) const override {
    // This is the unhandled edge case as described in expr.h.
    return true;
  }

  virtual void Eval(Evaluator* ev, std::string* s) const override {
    EvaluationRegion region(ev, this, s);
    if (region.reused())
      return;
    ev->CheckStack();
    ev->IncrementEvalDepth();
    const std::string&& name = name_->Eval(ev);
    ev->DecrementEvalDepth();
    Symbol sym = Intern(name);
    if (name.rfind("shell", 0) == 0) {
      std::string result;
      ev->EvalReference(sym, &result);
      *s += result;
    } else {
      ev->EvalReference(sym, s);
    }
  }

  virtual std::string DebugString_() const override {
    return StringPrintf("VarRef(%s)", Value::DebugString(name_).c_str());
  }

 private:
  Value* name_;
};

class VarSubst : public Value {
 public:
  bool SupportsFingerprintMemoization() const override {
    return name_->SupportsFingerprintMemoization() &&
           pat_->SupportsFingerprintMemoization() &&
           subst_->SupportsFingerprintMemoization();
  }
  bool IsIncrementalCandidate(bool full) const override { return full; }
  bool AppendIncrementalIdentity(std::string* data) const override {
    AppendGraphString("substitution", data);
    for (const Value* child : {name_, pat_, subst_}) {
      const auto identity = child->IncrementalIdentity();
      if (identity.empty())
        return false;
      AppendGraphString(identity, data);
    }
    return true;
  }
  VarSubst(const Loc& loc, Value* n, Value* p, Value* s)
      : Value(loc), name_(n), pat_(p), subst_(s) {}
  virtual ~VarSubst() {
    if (DrainingSession())
      return;
    delete name_;
    delete pat_;
    delete subst_;
  }

  virtual bool IsFunc(Evaluator* ev) const override {
    return name_->IsFunc(ev) || pat_->IsFunc(ev) || subst_->IsFunc(ev);
  }

  virtual void Eval(Evaluator* ev, std::string* s) const override {
    EvaluationRegion region(ev, this, s);
    if (region.reused())
      return;
    ev->CheckStack();
    ev->IncrementEvalDepth();
    const std::string&& name = name_->Eval(ev);
    Symbol sym = Intern(name);
    Var* v = ev->LookupVar(sym);
    const std::string&& pat_str = pat_->Eval(ev);
    const std::string&& subst = subst_->Eval(ev);
    ev->DecrementEvalDepth();
    v->Used(ev, sym);
    const std::string&& value = v->Eval(ev);
    Pattern(pat_str).SubstituteWords(value, subst,
                                     Pattern::Substitution::Reference, s);
  }

  virtual std::string DebugString_() const override {
    return StringPrintf("VarSubst(%s:%s=%s)", Value::DebugString(name_).c_str(),
                        Value::DebugString(pat_).c_str(),
                        Value::DebugString(subst_).c_str());
  }

 private:
  Value* name_;
  Value* pat_;
  Value* subst_;
};

class Func : public Value {
 public:
  bool IsInfo() const override { return std::string_view(fi_->name) == "info"; }
  bool SupportsFingerprintMemoization() const override {
    for (const Value* argument : args_)
      if (!argument->SupportsFingerprintMemoization())
        return false;
    return true;
  }
  bool IsIncrementalCandidate(bool full) const override {
    return fi_->replay == FuncInfo::Replay::Candidate ||
           (full && fi_->replay == FuncInfo::Replay::FullOnly);
  }
  bool AppendIncrementalIdentity(std::string* data) const override {
    AppendGraphString("function", data);
    AppendGraphString(fi_->name, data);
    for (const Value* child : args_) {
      const auto identity = child->IncrementalIdentity();
      if (identity.empty())
        return false;
      AppendGraphString(identity, data);
    }
    return true;
  }
  Func(const Loc& loc, const FuncInfo* fi) : Value(loc), fi_(fi) {
    args_.reserve(fi->arity);
  }

  ~Func() {
    if (DrainingSession())
      return;
    for (Value* a : args_)
      delete a;
  }

  virtual bool IsFunc(Evaluator*) const override { return true; }

  virtual void Eval(Evaluator* ev, std::string* s) const override {
    EvaluationRegion region(ev, this, s);
    if (region.reused())
      return;
    const bool barrier = fi_->replay == FuncInfo::Replay::Barrier &&
                         ev->incremental_evaluator()->enabled();
    if (barrier)
      ev->incremental_evaluator()->Effect();
    ScopedFrame frame(ev->Enter(FrameType::FUNCALL, fi_->name, Location()));
    ev->CheckStack();
    LOG("Invoke func %s(%s)", name(), JoinValues(args_, ",").c_str());
    ev->IncrementEvalDepth();
    const auto previous = ev->loc();
    const std::string_view function = fi_->name;
    if (Location().filename && (function == "word" || function == "wordlist" ||
                                function == "intcmp" || function == "file"))
      ev->set_loc(Location());
    fi_->func(args_, ev, s);
    ev->set_loc(previous);
    if (barrier)
      InvalidateFileObservations();
    ev->DecrementEvalDepth();
  }

  virtual std::string DebugString_() const override {
    return StringPrintf("Func(%s %s)", fi_->name,
                        JoinValues(args_, ",").c_str());
  }

  void AddArg(Value* v) { args_.push_back(v); }
  bool ReferencesMake() const override {
    return std::any_of(args_.begin(), args_.end(), [](const Value* arg) {
      return arg && arg->ReferencesMake();
    });
  }

  bool ContainsEval() const override {
    return !strcmp(name(), "eval") ||
           std::any_of(args_.begin(), args_.end(), [](const Value* arg) {
             return arg && arg->ContainsEval();
           });
  }
  const char* name() const { return fi_->name; }
  int arity() const { return fi_->arity; }
  int min_arity() const { return fi_->min_arity; }
  bool trim_space() const { return fi_->trim_space; }
  bool trim_right_space_1st() const { return fi_->trim_right_space_1st; }

 private:
  const FuncInfo* fi_;
  std::vector<Value*> args_;
};

class RuntimeTargetAppend : public Value {
 public:
  RuntimeTargetAppend(Value* prefix, Value* suffix, const Loc& loc)
      : Value(loc), prefix_(prefix), suffix_(suffix) {}
  ~RuntimeTargetAppend() override {
    if (DrainingSession()) {
      prefix_.release();
      suffix_.release();
    }
  }
  bool IsFunc(Evaluator* ev) const override {
    return prefix_->IsFunc(ev) || suffix_->IsFunc(ev);
  }
  void Eval(Evaluator* ev, std::string* output) const override {
    std::string prefix = prefix_->Eval(ev);
    std::string suffix = suffix_->Eval(ev);
    if (prefix.empty() && !suffix.empty() && suffix.front() == ' ')
      suffix.erase(suffix.begin());
    *output += prefix;
    *output += suffix;
  }

 protected:
  std::string DebugString_() const override { return "runtime target append"; }

 private:
  std::unique_ptr<Value> prefix_, suffix_;
};

namespace {
bool ValidateRuntimeExpression(std::string_view record, unsigned depth = 0) {
  if (depth > 256)
    return false;
  std::string_view kind, field;
  if (!ConsumeGraphStringView(&record, &kind))
    return false;
  if (kind == "literal" || kind == "reference")
    return ConsumeGraphStringView(&record, &field) && record.empty();
  const FuncInfo* info = nullptr;
  if (kind == "function") {
    if (!ConsumeGraphStringView(&record, &field) ||
        !(info = GetFuncInfo(field)))
      return false;
  }
  size_t count = 0;
  while (!record.empty()) {
    if (!ConsumeGraphStringView(&record, &field) ||
        !ValidateRuntimeExpression(field, depth + 1))
      return false;
    ++count;
  }
  return kind == "list" || (kind == "dynamic-reference" && count == 1) ||
         (kind == "target-append" && count == 2) ||
         (kind == "substitution" && count == 3) ||
         (info && count >= static_cast<size_t>(info->min_arity) &&
          (info->arity == 0 || count <= static_cast<size_t>(info->arity)));
}

class LazyRuntimeExpression : public Value {
 public:
  bool SupportsFingerprintMemoization() const override { return true; }
  LazyRuntimeExpression(std::string_view record,
                        std::shared_ptr<const void> storage)
      : Value(Loc()), storage_(std::move(storage)), record_(record) {}
  ~LazyRuntimeExpression() override {
    if (DrainingSession())
      decoded_.release();
  }
  void Eval(Evaluator* ev, std::string* out) const override {
    Decode()->Eval(ev, out);
  }
  bool IsFunc(Evaluator* ev) const override { return Decode()->IsFunc(ev); }
  bool IsEmptyDefinition() const override {
    return Decode()->IsEmptyDefinition();
  }
  bool IsLiteral() const override { return Decode()->IsLiteral(); }
  std::string_view GetLiteralValueUnsafe() const override {
    return Decode()->GetLiteralValueUnsafe();
  }

 protected:
  bool AppendIncrementalIdentity(std::string* out) const override {
    out->append(record_);
    return true;
  }
  std::string DebugString_() const override {
    return Value::DebugString(Decode());
  }
  bool ReferencesMake() const override { return Decode()->ReferencesMake(); }
  std::string_view LeadingLiteral() const override {
    return Decode()->LeadingLiteral();
  }

 private:
  Value* Decode() const {
    if (!decoded_) {
      decoded_.reset(Value::RestoreRecipeExpression(record_));
      CHECK(decoded_ != nullptr);
    }
    return decoded_.get();
  }
  const std::shared_ptr<const void> storage_;
  const std::string_view record_;
  mutable std::unique_ptr<Value> decoded_;
};
}  // namespace

Value* Value::RestoreLazyRecipeExpression(std::string_view record) {
  if (!ValidateRuntimeExpression(record))
    return nullptr;
  auto storage = std::make_shared<const std::string>(record);
  return new LazyRuntimeExpression(*storage, storage);
}

bool Value::ValidateRecipeExpression(std::string_view record) {
  return ValidateRuntimeExpression(record);
}

Value* Value::RestoreValidatedLazyRecipeExpression(
    std::string_view record,
    std::shared_ptr<const void> storage) {
  CHECK(storage != nullptr);
  return new LazyRuntimeExpression(record, std::move(storage));
}

Value* Value::RestoreRecipeExpression(std::string_view record,
                                      unsigned depth,
                                      const Loc& loc) {
  if (depth > 256)
    return nullptr;
  std::string_view kind, text;
  if (!ConsumeGraphStringView(&record, &kind))
    return nullptr;
  if (kind == "literal" || kind == "reference") {
    if (!ConsumeGraphStringView(&record, &text) || !record.empty())
      return nullptr;
    return kind == "literal"
               ? static_cast<Value*>(new Literal(Intern(text).str(), loc))
               : new SymRef(loc, Intern(text));
  }
  const FuncInfo* info = nullptr;
  if (kind == "function") {
    if (!ConsumeGraphStringView(&record, &text) || !(info = GetFuncInfo(text)))
      return nullptr;
  }
  std::vector<std::unique_ptr<Value>> children;
  while (!record.empty()) {
    if (!ConsumeGraphStringView(&record, &text))
      return nullptr;
    children.emplace_back(RestoreRecipeExpression(text, depth + 1, loc));
    if (!children.back())
      return nullptr;
  }
  if (kind == "list") {
    std::vector<Value*> values;
    for (auto& child : children)
      values.push_back(child.release());
    return NewExpr(loc, &values);
  }
  if (kind == "dynamic-reference" && children.size() == 1)
    return new VarRef(loc, children[0].release());
  if (kind == "target-append" && children.size() == 2)
    return new RuntimeTargetAppend(children[0].release(), children[1].release(),
                                   loc);
  if (kind == "substitution" && children.size() == 3)
    return new VarSubst(loc, children[0].release(), children[1].release(),
                        children[2].release());
  if (info && children.size() >= static_cast<size_t>(info->min_arity) &&
      (info->arity == 0 ||
       children.size() <= static_cast<size_t>(info->arity))) {
    auto* function = new Func(loc, info);
    for (auto& child : children)
      function->AddArg(child.release());
    return function;
  }
  return nullptr;
}

static char CloseParen(char c) {
  switch (c) {
    case '(':
      return ')';
    case '{':
      return '}';
  }
  return 0;
}

static size_t SkipSpaces(Loc* loc, std::string_view s, const char* terms) {
  for (size_t i = 0; i < s.size(); i++) {
    char c = s[i];
    if (strchr(terms, c)) {
      return i;
    }

    if (!isspace(c)) {
      if (c != '\\') {
        return i;
      }

      char n = i + 1 < s.size() ? s[i + 1] : 0;
      if (n != '\r' && n != '\n') {
        return i;
      }

      loc->lineno++;  // This is a backspace continuation
    }
  }
  return s.size();
}

Value* Value::NewExpr(const Loc& loc, Value* v1, Value* v2) {
  return new ValueList(loc, v1, v2);
}

Value* Value::NewExpr(const Loc& loc, Value* v1, Value* v2, Value* v3) {
  return new ValueList(loc, v1, v2, v3);
}

Value* Value::NewExpr(const Loc& loc, std::vector<Value*>* values) {
  if (values->size() == 1) {
    Value* v = (*values)[0];
    values->clear();
    return v;
  }
  return new ValueList(loc, values);
}

Value* Value::NewLiteral(std::string_view s) {
  return new Literal(s);
}

bool ShouldHandleComments(ParseExprOpt opt) {
  return opt != ParseExprOpt::DEFINE && opt != ParseExprOpt::COMMAND &&
         opt != ParseExprOpt::ARGV;
}

void ParseFunc(Loc* loc,
               Func* f,
               std::string_view s,
               size_t i,
               char* terms,
               size_t* index_out) {
  Loc start_loc = *loc;
  terms[1] = ',';
  terms[2] = '\0';
  i += SkipSpaces(loc, s.substr(i), terms);
  if (i == s.size()) {
    *index_out = i;
    return;
  }

  int nargs = 1;
  while (true) {
    if (f->arity() && nargs >= f->arity()) {
      terms[1] = '\0';  // Drop ','.
    }

    if (f->trim_space()) {
      for (; i < s.size(); i++) {
        if (isspace(s[i])) {
          continue;
        }

        if (s[i] == '\\') {
          char c = i + 1 < s.size() ? s[i + 1] : 0;
          if (c == '\r' || c == '\n') {
            loc->lineno++;
            continue;
          }
        }

        break;
      }
    }

    const bool trim_right_space =
        (f->trim_space() || (nargs == 1 && f->trim_right_space_1st()));
    size_t n;
    Value* v = ParseExprImpl(loc, s.substr(i), terms, ParseExprOpt::FUNC, &n,
                             trim_right_space);
    // TODO: concatLine???
    f->AddArg(v);
    i += n;
    if (i == s.size()) {
      ERROR_LOC(start_loc,
                "*** unterminated call to function '%s': "
                "missing '%c'.",
                f->name(), terms[0]);
    }
    nargs++;
    if (s[i] == terms[0]) {
      i++;
      break;
    }
    i++;  // Should be ','.
    if (i == s.size())
      break;
  }

  if (nargs <= f->min_arity()) {
    ERROR_LOC(start_loc,
              "*** insufficient number of arguments (%d) to function '%s'.",
              nargs - 1, f->name());
  }

  *index_out = i;
  return;
}

Value* ParseDollar(Loc* loc, std::string_view s, size_t* index_out) {
  CHECK(s.size() >= 2);
  CHECK(s[0] == '$');
  CHECK(s[1] != '$');

  Loc start_loc = *loc;

  // Make folds a backslash-newline continuation before parsing a
  // single-character variable reference. Thus "$\\\n  " is equivalent to
  // "${space}" (usually empty), not a reference to a variable named "\\".
  // This form commonly appears in deferred macro expansions.
  if (s[1] == '\\' && s.size() >= 3 && (s[2] == '\n' || s[2] == '\r')) {
    size_t i = 3;
    if (s[2] == '\r' && i < s.size() && s[i] == '\n')
      i++;
    while (i < s.size() && (s[i] == ' ' || s[i] == '\t'))
      i++;
    loc->lineno++;
    *index_out = i;
    return new SymRef(start_loc, Intern(" "));
  }

  char cp = CloseParen(s[1]);
  if (cp == 0) {
    *index_out = 2;
    return new SymRef(start_loc, Intern(s.substr(1, 1)));
  }

  char terms[] = {cp, ':', ' ', '\t', '\n', '\r', 0};
  // Plain names in expanded $(eval ...) text account for many short-lived
  // Literal nodes. Borrow the token until lookup instead. Nested names,
  // substitutions, escapes and diagnostic cases use the full parser below.
  for (size_t i = 2; i < s.size(); ++i) {
    const char c = s[i];
    if (c == cp) {
      if (i == 2)
        break;
      *index_out = i + 1;
      return new SymRef(start_loc, Intern(s.substr(2, i - 2)));
    }
    if (c == ' ' || c == '\t') {
      if (const FuncInfo* fi = GetFuncInfo(s.substr(2, i - 2))) {
        Func* func = new Func(start_loc, fi);
        ParseFunc(loc, func, s, i + 1, terms, index_out);
        return func;
      }
      break;
    }
    if (c == '$' || c == '\\' || c == ':' || c == '(' || c == '{' ||
        c == '\n' || c == '\r' || c == '\0')
      break;
  }
  for (size_t i = 2;;) {
    size_t n;
    Value* vname =
        ParseExprImpl(loc, s.substr(i), terms, ParseExprOpt::NORMAL, &n);
    i += n;
    if (i >= s.size()) {
      ERROR_LOC(start_loc, "*** unterminated variable reference.");
    }
    if (s[i] == cp) {
      *index_out = i + 1;
      if (vname->IsLiteral()) {
        Literal* lit = static_cast<Literal*>(vname);
        Symbol sym = Intern(lit->val());
        if (g_flags.enable_kati_warnings) {
          size_t found = sym.str().find_first_of(" ({");
          if (found != std::string::npos) {
            KATI_WARN_LOC(start_loc,
                          "*warning*: variable lookup with '%c': %.*s",
                          sym.str()[found], SPF(s));
          }
        }
        Value* r = new SymRef(start_loc, sym);
        delete lit;
        return r;
      }
      return new VarRef(start_loc, vname);
    }

    if (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r' ||
        s[i] == '\\') {
      // ${func ...}
      if (vname->IsLiteral()) {
        Literal* lit = static_cast<Literal*>(vname);
        if (const FuncInfo* fi = GetFuncInfo(lit->val())) {
          delete lit;
          Func* func = new Func(start_loc, fi);
          ParseFunc(loc, func, s, i + 1, terms, index_out);
          return func;
        } else {
          KATI_WARN_LOC(start_loc,
                        "*warning*: unknown make function '%.*s': %.*s",
                        SPF(lit->val()), SPF(s));
        }
      }

      // Not a function. Drop ' ' from |terms| and parse it
      // again. This is inefficient, but this code path should be
      // rarely used.
      delete vname;
      terms[2] = 0;
      i = 2;
      continue;
    }

    if (s[i] == ':') {
      terms[2] = '\0';
      terms[1] = '=';
      size_t n;
      Value* pat =
          ParseExprImpl(loc, s.substr(i + 1), terms, ParseExprOpt::NORMAL, &n);
      i += 1 + n;
      if (i >= s.size()) {
        ERROR_LOC(start_loc, "*** unterminated variable reference.");
      }
      if (s[i] == cp) {
        *index_out = i + 1;
        return new VarRef(
            start_loc, Value::NewExpr(start_loc, vname, new Literal(":"), pat));
      }

      terms[1] = '\0';
      Value* subst =
          ParseExprImpl(loc, s.substr(i + 1), terms, ParseExprOpt::NORMAL, &n);
      i += 1 + n;
      *index_out = i + 1;
      return new VarSubst(start_loc, vname, pat, subst);
    }

    // GNU make accepts expressions like $((). See unmatched_paren*.mk
    // for detail.
    size_t found = s.find(cp);
    if (found != std::string::npos) {
      KATI_WARN_LOC(start_loc, "*warning*: unmatched parentheses: %.*s",
                    SPF(s));
      *index_out = s.size();
      return new SymRef(start_loc, Intern(s.substr(2, found - 2)));
    }
    ERROR_LOC(start_loc, "*** unterminated variable reference.");
  }
}

Value* ParseExprImpl(Loc* loc,
                     std::string_view s,
                     const char* terms,
                     ParseExprOpt opt,
                     size_t* index_out,
                     bool trim_right_space) {
  Loc list_loc = *loc;

  if (opt != ParseExprOpt::ARGV && !s.empty() && s.back() == '\r')
    s.remove_suffix(1);

  // Plain text dominates long assignments and the final argument of many
  // builtins. Skip it in one tight scan while leaving nesting, escaping and
  // delimiter handling to the same parser for every expression.
  static constexpr auto special = [] {
    std::array<bool, 256> table{};
    for (char c : "$\\#(){}")
      table[static_cast<unsigned char>(c)] = true;
    return table;
  }();
  const bool skip_text =
      !terms || ((terms[0] == ')' || terms[0] == '}') && !terms[1]);
  size_t b = 0;
  char save_paren = 0;
  int paren_depth = 0;
  size_t i;
  std::vector<Value*> list;
  for (i = 0; i < s.size(); i++) {
    if (skip_text) {
      while (i < s.size() && !special[static_cast<unsigned char>(s[i])])
        ++i;
      if (i == s.size())
        break;
    }
    Loc item_loc = *loc;

    char c = s[i];
    if (terms && !save_paren && strchr(terms, c)) {
      break;
    }

    // Handle a comment.
    if (!terms && c == '#' && ShouldHandleComments(opt)) {
      if (i > b)
        list.push_back(new Literal(s.substr(b, i - b)));
      bool was_backslash = false;
      for (; i < s.size() && !(s[i] == '\n' && !was_backslash); i++) {
        was_backslash = !was_backslash && s[i] == '\\';
      }
      *index_out = i;
      return Value::NewExpr(item_loc, &list);
    }

    if (c == '$') {
      if (i + 1 >= s.size()) {
        break;
      }

      if (i > b)
        list.push_back(new Literal(s.substr(b, i - b)));

      if (s[i + 1] == '$') {
        list.push_back(new Literal(std::string_view("$")));
        i += 1;
        b = i + 1;
        continue;
      }

      if (terms && strchr(terms, s[i + 1])) {
        list.push_back(new Literal(std::string_view("$")));
        *index_out = i + 1;
        return Value::NewExpr(item_loc, &list);
      }

      size_t n;
      Value* value = ParseDollar(loc, s.substr(i), &n);
      i += n;
      if (list.empty() && i == s.size()) {
        *index_out = i;
        return value;
      }
      list.push_back(value);
      b = i;
      i--;
      continue;
    }

    if ((c == '(' || c == '{') && opt == ParseExprOpt::FUNC) {
      char cp = CloseParen(c);
      if (terms && terms[0] == cp) {
        paren_depth++;
        save_paren = cp;
        terms++;
      } else if (cp == save_paren) {
        paren_depth++;
      }
      continue;
    }

    if (c == save_paren) {
      paren_depth--;
      if (paren_depth == 0) {
        terms--;
        save_paren = 0;
      }
    }

    if (c == '\\' && i + 1 < s.size() && opt != ParseExprOpt::COMMAND &&
        opt != ParseExprOpt::ARGV) {
      char n = s[i + 1];
      if (n == '\\') {
        i++;
        continue;
      }
      // Keep the escape when parsing a function argument.  The argument may
      // later be expanded as a recipe (for example through $(if) inside a
      // filechk define); removing it here would turn a shell-safe \# into an
      // unquoted # and make the shell discard the rest of the command.
      if (n == '#' && ShouldHandleComments(opt) && opt != ParseExprOpt::FUNC) {
        list.push_back(new Literal(s.substr(b, i - b)));
        i++;
        b = i;
        continue;
      }
      if (n == '\r' || n == '\n') {
        loc->lineno++;
        if (terms && strchr(terms, ' ')) {
          break;
        }
        const auto trimmed = TrimRightSpace(s.substr(b, i - b));
        // Continued lists commonly already have the separator in their
        // backing text. Keep it with the preceding literal when the result
        // is already a list, so a list never becomes a bare literal.
        if (!list.empty() && trimmed.size() < i - b &&
            s[b + trimmed.size()] == ' ') {
          list.push_back(new Literal(s.substr(b, trimmed.size() + 1)));
        } else {
          if (i > b)
            list.push_back(new Literal(trimmed));
          list.push_back(new Literal(std::string_view(" ")));
        }
        // Skip the current escaped newline
        i += 2;
        if (n == '\r' && i < s.size() && s[i] == '\n') {
          i++;
        }
        // Then continue skipping escaped newlines, spaces, and tabs
        for (; i < s.size(); i++) {
          if (s[i] == '\\' && i + 1 < s.size() &&
              (s[i + 1] == '\r' || s[i + 1] == '\n')) {
            loc->lineno++;
            i++;
            continue;
          }
          if (s[i] != ' ' && s[i] != '\t') {
            break;
          }
        }
        b = i;
        i--;
      }
    }
  }

  if (i > b) {
    std::string_view rest = s.substr(b, i - b);
    if (trim_right_space)
      rest = TrimRightSpace(rest);
    if (!rest.empty()) {
      if (list.empty()) {
        *index_out = i;
        return new Literal(rest);
      }
      list.push_back(new Literal(rest));
    }
  }
  *index_out = i;
  return Value::NewExpr(list_loc, &list);
}

Value* ParseExpr(Loc* loc, std::string_view s, ParseExprOpt opt) {
  size_t n;
  return ParseExprImpl(loc, s, NULL, opt, &n);
}

std::string JoinValues(const std::vector<Value*>& vals, const char* sep) {
  std::vector<std::string> val_strs;
  val_strs.reserve(vals.size());
  for (Value* v : vals) {
    val_strs.push_back(Value::DebugString(v));
  }
  return JoinStrings(val_strs, sep);
}
