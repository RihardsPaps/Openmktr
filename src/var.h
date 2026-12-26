// FORK MODIFICATION NOTICE (2026)
// Preserve the nearest export or unexport directive in a target scope.
// Restore scoped bindings by name across variable table growth.
// Distinguish computed recipe variables from ordinary scoped bindings.
// Keep private bindings and their export attributes local to one target.
// Keep visibility and diagnostic text only on annotated variables.
// Invalidate scope revision before fallible mutation bookkeeping.
// Restore inherited export metadata through scoped dependency traversal.
// Encapsulate scope map mutations and expose invocation-local freeze tokens.
// Expose complete target export metadata for checked graph scope identities.
// Own invocation state and publish coherent generations with typed freshness.
// Allow evaluator-owned retirement of target variables retained by recipes.
// Stamp fingerprint mutations and keep stored variable fields encapsulated.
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

#ifndef VAR_H_
#define VAR_H_

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "capsule_arena.h"
#include "eval.h"
#include "expr.h"
#include "loc.h"
#include "log.h"
#include "session.h"
#include "stmt.h"
#include "symtab.h"

class Evaluator;
class Value;

enum struct VarOrigin : char {
  UNDEFINED,
  DEFAULT,
  ENVIRONMENT,
  ENVIRONMENT_OVERRIDE,
  FILE,
  COMMAND_LINE,
  OVERRIDE,
  AUTOMATIC,
};

const char* GetOriginStr(VarOrigin origin);
std::string AutomaticPathDefinition(char base, char suffix);

class Var : public Evaluable, public SessionAllocated<Var> {
 public:
  virtual ~Var() = default;
  Var(const Var&) = delete;
  Var& operator=(const Var&) = delete;

  virtual const char* Flavor() const = 0;
  // Recipe placeholders are evaluated against the current target. Their
  // reported Make origin is independent of global assignment precedence.
  virtual bool IsRecipeAutomatic() const { return false; }

  VarOrigin Origin() const { return origin_; }
  void SetOrigin(VarOrigin origin) {
    if (origin_ != origin) {
      MarkFingerprintChanged();
      origin_ = origin;
    }
  }
  // Invocation-local, lifetime-safe token; zero forbids memoization. Dynamic
  // subclasses may depend on state outside these fields and are not admitted.
  uint64_t FingerprintRevision() const { return fingerprint_revision_; }
  static uint64_t FingerprintEpoch();
  Frame* Definition() const { return definition_; }

  virtual bool IsDefined() const { return true; }

  virtual void AppendVar(Evaluator* ev, Value* v);

  virtual std::string_view String() const = 0;

  virtual std::string DebugString() const = 0;

  bool ReadOnly() const { return readonly_; }
  void SetReadOnly() {
    if (!readonly_) {
      MarkFingerprintChanged();
      readonly_ = true;
    }
  }

  bool Deprecated() const { return deprecated_; }
  void SetDeprecated(const std::string_view& msg);

  bool Obsolete() const { return obsolete_; }
  void SetObsolete(const std::string_view& msg);

  bool SelfReferential() const { return self_referential_; }
  void SetSelfReferential() {
    if (!self_referential_) {
      MarkFingerprintChanged();
      self_referential_ = true;
    }
  }

  const std::vector<std::string>& VisibilityPrefix() const {
    static const std::vector<std::string> empty;
    return diagnostics_ ? diagnostics_->prefixes : empty;
  }
  void SetVisibilityPrefix(const std::vector<std::string>& prefixes,
                           const char* name);
  void CheckCurrentReferencingFile(Loc loc, const char* name);

  const std::string& DeprecatedMessage() const;

  // This variable was used (either written or read from)
  virtual void Used(Evaluator* ev, const Symbol& sym) const;

  bool Private() const { return private_; }
  void SetPrivate(bool value = true) {
    if (private_ != value) {
      MarkFingerprintChanged();
      private_ = value;
    }
  }
  AssignOp op() const { return assign_op_; }
  char BindingOperation() const {
    return static_cast<char>(assign_op_) | (private_ ? 0x40 : 0);
  }
  void SetAssignOp(AssignOp op) {
    if (assign_op_ != op) {
      MarkFingerprintChanged();
      assign_op_ = op;
    }
  }
  Value* TargetAppend() const { return target_append_; }
  void SetTargetAppend(Value* value) {
    if (target_append_ != value) {
      MarkFingerprintChanged();
      target_append_ = value;
    }
  }

  static Var* Undefined();

 protected:
  Var();
  Var(VarOrigin origin, Frame* definition, Loc loc);
  void MarkFingerprintChanged();

  Frame* definition_;

 private:
  uint64_t fingerprint_revision_ = 0;
  Value* target_append_ = nullptr;
  VarOrigin origin_;
  AssignOp assign_op_;
  bool readonly_ : 1;
  bool deprecated_ : 1;
  bool obsolete_ : 1;
  bool self_referential_ : 1;
  bool private_ : 1;

  struct Diagnostics {
    std::vector<std::string> prefixes;
    std::string message;
  };
  Diagnostics& MutableDiagnostics();
  std::unique_ptr<Diagnostics> diagnostics_;
};

class SimpleVar final : public Var {
 public:
  explicit SimpleVar(VarOrigin origin, Frame* definition, Loc loc);
  SimpleVar(std::string v, VarOrigin origin, Frame* definition, Loc loc);

  virtual const char* Flavor() const override { return "simple"; }

  virtual bool IsFunc(Evaluator* ev) const override;

  virtual void Eval(Evaluator* ev, std::string* s) const override;

  virtual void AppendVar(Evaluator* ev, Value* v) override;

  virtual std::string_view String() const override;

  virtual std::string DebugString() const override;

 private:
  std::string v_;
};

class RecursiveVar final : public Var {
 public:
  RecursiveVar(Value* v,
               VarOrigin origin,
               Frame* definition,
               Loc loc,
               std::string_view orig);

  virtual const char* Flavor() const override { return "recursive"; }

  virtual bool IsFunc(Evaluator* ev) const override;

  virtual void Eval(Evaluator* ev, std::string* s) const override;

  virtual void AppendVar(Evaluator* ev, Value* v) override;

  virtual std::string_view String() const override;

  virtual std::string DebugString() const override;

  virtual void Used(Evaluator* ev, const Symbol& sym) const override;

  Value* Expression() const { return v_; }
  void SetOriginal(std::string_view original) {
    MarkFingerprintChanged();
    orig_ = original;
  }

 private:
  Value* v_;
  std::string_view orig_;
};

class UndefinedVar : public Var {
 public:
  UndefinedVar();

  virtual const char* Flavor() const override { return "undefined"; }
  virtual bool IsDefined() const override { return false; }

  virtual bool IsFunc(Evaluator* ev) const override;

  virtual void Eval(Evaluator* ev, std::string* s) const override;

  virtual std::string_view String() const override;

  virtual std::string DebugString() const override;
};

// The built-in VARIABLES and KATI_SYMBOLS variables
class VariableNamesVar : public Var {
 public:
  VariableNamesVar(std::string_view name, bool all);

  virtual const char* Flavor() const override { return "kati_variable_names"; }
  virtual bool IsDefined() const override { return true; }

  virtual bool IsFunc(Evaluator* ev) const override;

  virtual void Eval(Evaluator* ev, std::string* s) const override;

  virtual std::string_view String() const override;

  virtual std::string DebugString() const override;

 private:
  std::string_view name_;
  bool all_;

  void ConcatVariableNames(Evaluator* ev, std::string* s) const;
};

// The built-in .SHELLSTATUS variable
class ShellStatusVar : public Var {
 public:
  ShellStatusVar();

  static void SetValue(int newShellStatus);

  virtual const char* Flavor() const override { return "simple"; }
  virtual bool IsDefined() const override;

  virtual bool IsFunc(Evaluator* ev) const override;

  virtual void Eval(Evaluator* ev, std::string* s) const override;

  virtual std::string_view String() const override;

  virtual std::string DebugString() const override;

 private:
};

class Vars : public SessionAllocated<Vars> {
 public:
  using Map = std::unordered_map<Symbol, Var*>;
  using iterator = Map::const_iterator;
  using const_iterator = Map::const_iterator;
  Vars();
  Vars(const Vars& other);
  Vars& operator=(const Vars& other);
  ~Vars();

  // Iterators never permit pointer replacement. All map/export mutations use
  // checked entry points, including ScopedVar's save/restore operations.
  iterator begin() const { return bindings_.begin(); }
  iterator end() const { return bindings_.end(); }
  iterator find(Symbol name) const { return bindings_.find(name); }
  size_t size() const { return bindings_.size(); }
  bool empty() const { return bindings_.empty(); }
  size_t count(Symbol name) const { return bindings_.count(name); }
  std::pair<iterator, bool> emplace(Symbol name, Var* var) {
    auto result = bindings_.emplace(name, var);
    if (result.second)
      Changed(name);
    return result;
  }
  template <class Pair>
  std::pair<iterator, bool> insert(const Pair& value) {
    return emplace(value.first, value.second);
  }
  void Set(Symbol name, Var* var) {
    auto result = bindings_.emplace(name, var);
    if (result.second || result.first->second != var) {
      result.first->second = var;
      Changed(name);
    }
  }
  void erase(iterator position) {
    const Symbol name = position->first;
    bindings_.erase(position);
    Changed(name);
  }
  size_t erase(Symbol name) {
    size_t count = bindings_.erase(name);
    if (count)
      Changed(name);
    return count;
  }
  void clear() {
    if (!bindings_.empty()) {
      if (scope_tracking_)
        for (const auto& entry : bindings_)
          scope_tracking_->changed.insert(entry.first);
      bindings_.clear();
      BumpRevision();
    }
  }
  // Request overlays borrow their values and must release them even on unwind.
  void ClearBorrowed() noexcept {
    bindings_.clear();
    Changed();
  }
  uint64_t ScopeToken() const { return scope_token_; }
  uint64_t ScopeRevision() const { return scope_revision_; }
  const capsule_arena::FrozenScope* ArenaScope() const {
    return scope_tracking_ ? &scope_tracking_->view : nullptr;
  }
  const std::unordered_set<Symbol>* ArenaChanges() const {
    return scope_tracking_ ? &scope_tracking_->changed : nullptr;
  }
  void FreezeArenaScope(capsule_arena::FrozenScope view) const {
    if (!scope_tracking_)
      scope_tracking_ = std::make_unique<ScopeTracking>();
    scope_tracking_->view = std::move(view);
    scope_tracking_->changed.clear();
  }

  Var* Lookup(Symbol name) const;
  Var* Peek(Symbol name) const;

  void Assign(Symbol name,
              Var* v,
              bool* readonly,
              std::vector<std::unique_ptr<Var>>* retired = nullptr);

  // Target-specific export state is scoped with the variables themselves.
  // GNU make allows a target-specific assignment such as
  //   target: export VAR = value
  // and the export attribute must follow that target's inherited scope.
  bool IsExported(Symbol name) const {
    return exported_.exists(name) && !unexported_.exists(name);
  }
  bool HasExportChanges() const {
    return exported_.size() || unexported_.size();
  }
  void SetExported(Symbol name, bool exported) {
    (exported ? unexported_ : exported_).erase(name);
    (exported ? exported_ : unexported_).insert(name);
    Changed(name);
  }
  const SymbolSet& exported() const { return exported_; }
  const SymbolSet& unexported() const { return unexported_; }
  bool MergeExportStateFrom(const Vars& other,
                            bool inheriting = false,
                            bool fill_missing = false) {
    bool changed = false;
    for (const auto* names : {&other.exported_, &other.unexported_}) {
      for (Symbol name : *names) {
        if (fill_missing &&
            (exported_.exists(name) || unexported_.exists(name)))
          continue;
        if (inheriting) {
          auto binding = other.find(name);
          if (binding != other.end() && binding->second->Private())
            continue;
        }
        SetExported(name, names == &other.exported_);
        changed = true;
      }
    }
    return changed;
  }
  void RestoreExportState(SymbolSet exported, SymbolSet unexported) noexcept {
    exported_ = std::move(exported);
    unexported_ = std::move(unexported);
    Changed();
  }

  static void add_used_env_vars(Symbol v);

  static const SymbolSet& used_env_vars();

 private:
  void Changed();
  void Changed(Symbol name) {
    BumpRevision();
    if (scope_tracking_) {
      try {
        scope_tracking_->changed.insert(name);
      } catch (...) {
        scope_tracking_.reset();
        throw;
      }
    }
  }
  void BumpRevision();
  struct ScopeTracking {
    capsule_arena::FrozenScope view;
    std::unordered_set<Symbol> changed;
  };
  mutable std::unique_ptr<ScopeTracking> scope_tracking_;
  Map bindings_;
  uint64_t scope_token_;
  uint64_t scope_revision_ = 1;
  SymbolSet exported_;
  SymbolSet unexported_;
};

struct BorrowedVarsDeleter {
  void operator()(Vars* value) const noexcept {
    if (value) {
      value->ClearBorrowed();
      delete value;
    }
  }
};

class ScopedVar {
 public:
  // Does not take ownerships of arguments.
  ScopedVar(Vars* vars, Symbol name, Var* var);
  ~ScopedVar();

 private:
  Vars* vars_;
  Var* orig_;
  Symbol name_;
};

#endif  // VAR_H_
