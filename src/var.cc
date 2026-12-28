// FORK MODIFICATION NOTICE (2026)
// Stabilize variable listing order across live and replayed builds.
// Share automatic path definitions and restore temporary bindings by name.
// Initialize private binding state.
// Insert recursive append separators only between nonempty definitions.
// Avoid a leading separator when appending to an empty simple variable.
// Keep visibility and diagnostic text only on annotated variables.
// Prepare borrowed scope copies before publishing their bindings.
// Invalidate frozen scope views on every binding/export mutation.
// Give the invocation's undefined binding a fixed hot service slot.
// Use non-repeating mutation tokens for exact fingerprint memoization.
// Own invocation state and publish coherent generations with typed freshness.
// Retain replaced recipe bindings through evaluator-owned storage.
// Changed by the Openmktr fork, maintained by Rihards Paps and
// Haralds Paps.
// Replay simple-variable append operands through the normalized state program.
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

#include "var.h"

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <limits>
#include <new>

#include "eval.h"
#include "expr.h"
#include "log.h"
#include "strutil.h"

struct VariableSessionState {
  std::atomic<uint64_t> next_fingerprint_revision{1};
  std::atomic<uint64_t> next_scope_token{1};
  SymbolSet used_env_vars;
  bool is_set = false;
  int shell_status = 0;
  std::string shell_status_string;
};
#define used_env_vars_ (SessionService<VariableSessionState>().used_env_vars)
#define is_set_ (SessionService<VariableSessionState>().is_set)
#define shell_status_ (SessionService<VariableSessionState>().shell_status)
#define shell_status_string_ \
  (SessionService<VariableSessionState>().shell_status_string)

const char* GetOriginStr(VarOrigin origin) {
  switch (origin) {
    case VarOrigin::UNDEFINED:
      return "undefined";
    case VarOrigin::DEFAULT:
      return "default";
    case VarOrigin::ENVIRONMENT:
      return "environment";
    case VarOrigin::ENVIRONMENT_OVERRIDE:
      return "environment override";
    case VarOrigin::FILE:
      return "file";
    case VarOrigin::COMMAND_LINE:
      return "command line";
    case VarOrigin::OVERRIDE:
      return "override";
    case VarOrigin::AUTOMATIC:
      return "automatic";
  }
  CHECK(false);
  return "*** broken origin ***";
}

std::string AutomaticPathDefinition(char base, char suffix) {
  return suffix == 'D' ? std::string("$(patsubst %/,%,$(dir $") + base + "))"
                       : std::string("$(notdir $") + base + ")";
}

Var::Var() : Var(VarOrigin::UNDEFINED, nullptr, Loc()) {}

Var::Var(VarOrigin origin, Frame* definition, Loc loc)
    : Evaluable(loc),
      definition_(definition),
      origin_(origin),
      assign_op_(AssignOp::EQ),
      readonly_(false),
      deprecated_(false),
      obsolete_(false),
      self_referential_(false),
      private_(false) {
  MarkFingerprintChanged();
}

void Var::MarkFingerprintChanged() {
  auto& next = SessionService<VariableSessionState>().next_fingerprint_revision;
  uint64_t revision = next.load(std::memory_order_relaxed);
  while (revision != std::numeric_limits<uint64_t>::max()) {
    if (next.compare_exchange_weak(revision, revision + 1,
                                   std::memory_order_relaxed)) {
      fingerprint_revision_ = revision;
      return;
    }
  }
  // Never wrap and make a recycled address appear to be an old binding.
  fingerprint_revision_ = 0;
}

uint64_t Var::FingerprintEpoch() {
  const auto revision =
      SessionService<VariableSessionState>().next_fingerprint_revision.load(
          std::memory_order_relaxed);
  return revision == UINT64_MAX ? 0 : revision;
}

Var::Diagnostics& Var::MutableDiagnostics() {
  MarkFingerprintChanged();
  if (!diagnostics_)
    diagnostics_ = std::make_unique<Diagnostics>();
  return *diagnostics_;
}

void Var::AppendVar(Evaluator*, Value*) {
  CHECK(false);
}

void Var::SetDeprecated(const std::string_view& msg) {
  MutableDiagnostics().message = msg;
  deprecated_ = true;
}

void Var::SetObsolete(const std::string_view& msg) {
  MutableDiagnostics().message = msg;
  obsolete_ = true;
}

void Var::Used(Evaluator* ev, const Symbol& sym) const {
  if (obsolete_) {
    ev->Error(StringPrintf("*** %s is obsolete%s.", sym.c_str(),
                           DeprecatedMessage().c_str()));
  } else if (deprecated_) {
    WARN_LOC(ev->loc(), "%s has been deprecated%s.", sym.c_str(),
             DeprecatedMessage().c_str());
  }
}

void Var::SetVisibilityPrefix(const std::vector<std::string>& prefixes,
                              const char* name) {
  const std::vector<std::string>& current_prefixes = VisibilityPrefix();
  if (current_prefixes.size() == 0) {
    MutableDiagnostics().prefixes = prefixes;
  } else if (current_prefixes != prefixes) {
    ERROR("Visibility prefix conflict on variable: %s", name);
  }
}

void Var::CheckCurrentReferencingFile(Loc loc, const char* name) {
  if (!diagnostics_ || diagnostics_->prefixes.empty())
    return;
  for (const auto& prefix : diagnostics_->prefixes)
    if (HasPathPrefix(loc.filename, prefix))
      return;
  std::string list;
  for (const auto& prefix : diagnostics_->prefixes)
    list += prefix + "\n";
  list.pop_back();
  ERROR(
      "%s is not a valid file to reference variable %s. Line #%d.\nValid "
      "file prefixes:\n%s",
      loc.filename, name, loc.lineno, list.c_str());
}

const std::string& Var::DeprecatedMessage() const {
  static const std::string empty;
  return diagnostics_ ? diagnostics_->message : empty;
}

struct UndefinedVariableState {
  UndefinedVar value;
};
Var* Var::Undefined() {
  return &SessionService<UndefinedVariableState>().value;
}

SimpleVar::SimpleVar(VarOrigin origin, Frame* definition, Loc loc)
    : Var(origin, definition, loc) {}

SimpleVar::SimpleVar(std::string v,
                     VarOrigin origin,
                     Frame* definition,
                     Loc loc)
    : Var(origin, definition, loc), v_(std::move(v)) {}

bool SimpleVar::IsFunc(Evaluator*) const {
  return false;
}

void SimpleVar::Eval(Evaluator* ev, std::string* s) const {
  ev->CheckStack();
  *s += v_;
}

void SimpleVar::AppendVar(Evaluator* ev, Value* v) {
  std::string buf = ev->EvalOperand(v);
  if (buf.empty())
    return;
  // Operand evaluation can observe this binding before changing it.
  MarkFingerprintChanged();
  if (TargetAppend())
    SetTargetAppend(Value::NewExpr(v->Location(), TargetAppend(),
                                   Value::NewLiteral(" "),
                                   Value::NewLiteral(Intern(buf).str())));
  if (!v_.empty())
    v_.push_back(' ');
  v_ += buf;
  definition_ = ev->CurrentFrame();
}

std::string_view SimpleVar::String() const {
  return v_;
}

std::string SimpleVar::DebugString() const {
  return v_;
}

RecursiveVar::RecursiveVar(Value* v,
                           VarOrigin origin,
                           Frame* definition,
                           Loc loc,
                           std::string_view orig)
    : Var(origin, definition, loc), v_(v), orig_(orig) {}

bool RecursiveVar::IsFunc(Evaluator* ev) const {
  return v_->IsFunc(ev);
}

void RecursiveVar::Eval(Evaluator* ev, std::string* s) const {
  ev->CheckStack();

  v_->Eval(ev, s);
}

void RecursiveVar::AppendVar(Evaluator* ev, Value* v) {
  ev->CheckStack();
  if (v->IsEmptyDefinition())
    return;
  MarkFingerprintChanged();
  // The inherited prefix is resolved later, so keep the separator in the
  // target-specific suffix even when the current definition is empty.
  if (TargetAppend())
    SetTargetAppend(Value::NewExpr(v->Location(), TargetAppend(),
                                   Value::NewLiteral(" "), v));
  v_ = v_->IsEmptyDefinition()
           ? v
           : Value::NewExpr(v->Location(), v_, Value::NewLiteral(" "), v);
  definition_ = ev->CurrentFrame();
}

void RecursiveVar::Used(Evaluator* ev, const Symbol& sym) const {
  if (SelfReferential()) {
    ERROR_LOC(
        Location(),
        StringPrintf(
            "*** Recursive variable \"%s\" references itself (eventually).",
            sym.c_str())
            .c_str());
  }

  Var::Used(ev, sym);
}

std::string_view RecursiveVar::String() const {
  return orig_;
}

std::string RecursiveVar::DebugString() const {
  return Value::DebugString(v_);
}

UndefinedVar::UndefinedVar() {}

bool UndefinedVar::IsFunc(Evaluator*) const {
  return false;
}

void UndefinedVar::Eval(Evaluator*, std::string*) const {
  // Nothing to do.
}

std::string_view UndefinedVar::String() const {
  return std::string_view("");
}

std::string UndefinedVar::DebugString() const {
  return "*undefined*";
}

VariableNamesVar::VariableNamesVar(std::string_view name, bool all)
    : name_(name), all_(all) {
  SetReadOnly();
  SetAssignOp(AssignOp::COLON_EQ);
}

bool VariableNamesVar::IsFunc(Evaluator*) const {
  return false;
}

void VariableNamesVar::Eval(Evaluator* ev, std::string* s) const {
  ConcatVariableNames(ev, s);
}

std::string_view VariableNamesVar::String() const {
  return name_;
}

void VariableNamesVar::ConcatVariableNames(Evaluator* ev,
                                           std::string* s) const {
  WordWriter ww(s);
  std::vector<std::string_view>&& symbols =
      GetSymbolNames([=](Var* var) -> bool {
        if (var->Obsolete()) {
          return false;
        }
        if (!all_) {
          if (var->IsFunc(ev)) {
            return false;
          }
        }
        return true;
      });
  // Unrelated strings interned while selecting or replaying rules can
  // rehash the global table. Keep that detail out of recipe output.
  std::sort(symbols.begin(), symbols.end());
  for (auto entry : symbols) {
    ww.Write(entry);
  }
}

std::string VariableNamesVar::DebugString() const {
  return "*VariableNamesVar*";
}

ShellStatusVar::ShellStatusVar() {
  SetReadOnly();
  SetAssignOp(AssignOp::COLON_EQ);
}

void ShellStatusVar::SetValue(int newShellStatus) {
  if (!is_set_ || shell_status_ != newShellStatus) {
    shell_status_ = newShellStatus;
    is_set_ = true;
    shell_status_string_.clear();
  }
}

bool ShellStatusVar::IsDefined() const {
  return is_set_;
}

bool ShellStatusVar::IsFunc(Evaluator*) const {
  return false;
}

void ShellStatusVar::Eval(Evaluator*, std::string* s) const {
  // Recipe-level $(shell ...) is evaluated while Kati expands the command
  // emitted to Ninja. ShellFunc records the resulting status, so
  // .SHELLSTATUS is available here just as it is during direct execution.
  // Do not reject it merely because the command is being generated for Ninja.

  if (!is_set_) {
    return;
  }

  *s += String();
}

std::string_view ShellStatusVar::String() const {
  if (!is_set_) {
    return "";
  }

  if (shell_status_string_.empty()) {
    shell_status_string_ = std::to_string(shell_status_);
  }

  return shell_status_string_;
}

std::string ShellStatusVar::DebugString() const {
  return "*ShellStatusVar*";
}

Vars::Vars() {
  auto& next = SessionService<VariableSessionState>().next_scope_token;
  uint64_t token = next.load(std::memory_order_relaxed);
  scope_token_ = 0;
  while (token != UINT64_MAX) {
    if (next.compare_exchange_weak(token, token + 1,
                                   std::memory_order_relaxed)) {
      scope_token_ = token;
      break;
    }
  }
}

namespace {
void FailBorrowedScopeCopyForTest(const Vars& source) {
  const char* name = getenv("OMKTR_TEST_VARS_COPY_ALLOCATION");
  if (name && source.find(FindSymbol(name)) != source.end()) {
    unsetenv("OMKTR_TEST_VARS_COPY_ALLOCATION");
    throw std::bad_alloc();
  }
}
}  // namespace

Vars::Vars(const Vars& other) : Vars() {
  // A copied map borrows its values until all fallible copying has completed.
  Map bindings(other.bindings_);
  exported_ = other.exported_;
  unexported_ = other.unexported_;
  if (other.scope_tracking_)
    scope_tracking_ = std::make_unique<ScopeTracking>(*other.scope_tracking_);
  FailBorrowedScopeCopyForTest(other);
  bindings_.swap(bindings);
}

Vars& Vars::operator=(const Vars& other) {
  if (this != &other) {
    Map bindings(other.bindings_);
    SymbolSet exported(other.exported_), unexported(other.unexported_);
    auto tracking =
        other.scope_tracking_
            ? std::make_unique<ScopeTracking>(*other.scope_tracking_)
            : nullptr;
    FailBorrowedScopeCopyForTest(other);
    bindings_.swap(bindings);
    exported_ = std::move(exported);
    unexported_ = std::move(unexported);
    Changed();
    scope_tracking_ = std::move(tracking);
  }
  return *this;
}

void Vars::Changed() {
  scope_tracking_.reset();
  BumpRevision();
}

void Vars::BumpRevision() {
  if (scope_revision_ == UINT64_MAX)
    scope_token_ = 0;
  else
    ++scope_revision_;
}

Vars::~Vars() {
  if (DrainingSession())
    return;
  for (auto p : *this) {
    delete p.second;
  }
}

void Vars::add_used_env_vars(Symbol v) {
  used_env_vars_.insert(v);
}

Var* Vars::Lookup(Symbol name) const {
  auto found = find(name);
  if (found == end())
    return Var::Undefined();
  Var* v = found->second;
  if (v->Origin() == VarOrigin::ENVIRONMENT ||
      v->Origin() == VarOrigin::ENVIRONMENT_OVERRIDE) {
    used_env_vars_.insert(name);
  }
  return v;
}

Var* Vars::Peek(Symbol name) const {
  auto found = find(name);
  return found == end() ? Var::Undefined() : found->second;
}

void Vars::Assign(Symbol name,
                  Var* v,
                  bool* readonly,
                  std::vector<std::unique_ptr<Var>>* retired) {
  *readonly = false;
  auto p = emplace(name, v);
  if (!p.second) {
    Var* orig = p.first->second;
    if (orig->ReadOnly()) {
      *readonly = true;
      return;
    }
    if ((orig->Origin() == VarOrigin::OVERRIDE &&
         v->Origin() != VarOrigin::OVERRIDE) ||
        (orig->Origin() == VarOrigin::ENVIRONMENT_OVERRIDE &&
         v->Origin() != VarOrigin::OVERRIDE &&
         v->Origin() != VarOrigin::ENVIRONMENT_OVERRIDE &&
         v->Origin() != VarOrigin::COMMAND_LINE)) {
      return;
    }
    if (orig->Origin() == VarOrigin::COMMAND_LINE &&
        v->Origin() != VarOrigin::COMMAND_LINE &&
        v->Origin() != VarOrigin::OVERRIDE) {
      return;
    }
    if (orig->Origin() == VarOrigin::AUTOMATIC) {
      // GNU make accepts assignments to automatic-variable names but keeps
      // the automatically supplied value in effect for recipes.  Do not let
      // a makefile replace the evaluator's per-rule binding.
      delete v;
      return;
    }
    if (orig->IsDefined()) {
      if (retired)
        retired->emplace_back(orig);
      else
        delete orig;
    }
    Set(name, v);
  }
}

const SymbolSet& Vars::used_env_vars() {
  return used_env_vars_;
}

ScopedVar::ScopedVar(Vars* vars, Symbol name, Var* var)
    : vars_(vars), orig_(nullptr), name_(name) {
  auto p = vars->emplace(name, var);
  if (!p.second) {
    orig_ = p.first->second;
    vars_->Set(name, var);
  }
}

ScopedVar::~ScopedVar() {
  // Inserting more bindings in this scope can rehash the variable table.
  if (orig_) {
    vars_->Set(name_, orig_);
  } else {
    vars_->erase(name_);
  }
}
