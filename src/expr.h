// FORK MODIFICATION NOTICE (2026)
// Identify diagnostic-only recipes without evaluating user variables.
// Expose the unexpanded literal prefix for touch-mode recipe selection.
// Identify explicit recursive recipe references before expansion.
// Follow live global bindings in target appends and reject stale identities.
// Expose literal eval calls for non-executing compatibility inspection.
// Return a mutation token for borrowed simple-variable text.
// Expose immediate, read-only access to the final argument of a built-in.
// Distinguish empty definitions from expressions that expand to nothing.
// Allocate expression identities on demand and evaluate literal assignments.
// Borrow already-computed expression identity for bounded optional reuse.
// Own invocation state and publish coherent generations with typed freshness.
// Validate serialized runtime expressions before lazily restoring their ASTs.
// Keep validated runtime expressions as views of shared immutable storage.
// Declare immutable expression structure eligible for fingerprint memoization.
// Retain caller locations when restoring runtime command expressions.
// Restore unevaluated expressions from checked runtime recipe records.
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

#ifndef EXPR_H_
#define EXPR_H_

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "loc.h"
#include "session.h"

class Evaluator;

class Evaluable {
 public:
  virtual void Eval(Evaluator* ev, std::string* s) const = 0;
  std::string Eval(Evaluator*) const;
  const Loc& Location() const { return loc_; }
  // Whether this Evaluable is either knowably a function (e.g. one of the
  // built-ins) or likely to be a function-type macro (i.e. one that has
  // positional $(1) arguments to be expanded inside it. However, this is
  // only a heuristic guess. In order to not actually evaluate the expression,
  // because doing so could have side effects like calling $(error ...) or
  // doing a nested eval that assigns variables, we don't handle the case where
  // the variable name is itself a variable expansion inside a deferred
  // expansion variable, and return true in that case. Implementations of this
  // function must also not mark variables as used, as that can trigger unwanted
  // warnings. They should use ev->PeekVar().
  virtual bool IsFunc(Evaluator* ev) const = 0;

 protected:
  Evaluable(const Loc& loc);
  virtual ~Evaluable();

 private:
  const Loc loc_;
};

class Value : public Evaluable, public SessionAllocated<Value> {
 public:
  // Use fresh scratch storage. A borrowed result is valid only until the
  // next evaluation, which may reassign or unbind the referenced variable.
  virtual std::string_view EvalImmediate(Evaluator* ev,
                                         std::string* scratch,
                                         uint64_t* revision = nullptr) const {
    if (revision)
      *revision = 0;
    Eval(ev, scratch);
    return *scratch;
  }

  // A target-specific append can refer to a global replaced by a recipe.
  // Never expose an older structural proof after such a replacement.
  virtual bool IdentityCurrent() const { return true; }
  std::string_view IncrementalIdentity() const;
  // Borrow only an identity already produced by an ordinary proof; do not
  // materialize evaluator-owned AST bytes for an optional memo lookup.
  std::string_view ExistingIncrementalIdentity() const {
    return incremental_identity_ && IdentityCurrent()
               ? std::string_view(*incremental_identity_)
               : std::string_view{};
  }
  // Opt in only when construction is complete and no live Var object is
  // embedded in the structural identity. Symbolic references remain reads.
  virtual bool SupportsFingerprintMemoization() const { return false; }
  // Restore a bounded structural expression record without evaluating it.
  static Value* RestoreRecipeExpression(std::string_view record,
                                        unsigned depth = 0,
                                        const Loc& loc = Loc());
  static Value* RestoreLazyRecipeExpression(std::string_view record);
  static bool ValidateRecipeExpression(std::string_view record);
  // The caller must have validated the record and keep its storage immutable.
  static Value* RestoreValidatedLazyRecipeExpression(
      std::string_view record,
      std::shared_ptr<const void> storage);
  virtual bool IsIncrementalCandidate(bool) const { return false; }
  // All NewExpr calls take ownership of the Value instances.
  static Value* NewExpr(const Loc& loc, Value* v1, Value* v2);
  static Value* NewExpr(const Loc& loc, Value* v1, Value* v2, Value* v3);
  static Value* NewExpr(const Loc& loc, std::vector<Value*>* values);

  static Value* NewLiteral(std::string_view s);
  virtual ~Value();
  // Recursive += joins unexpanded definitions without evaluating either side.
  virtual bool IsEmptyDefinition() const { return false; }
  // A structural check only. Do not expand user variables during inspection.
  virtual bool ReferencesMake() const { return false; }
  virtual std::string_view LeadingLiteral() const {
    return IsLiteral() ? GetLiteralValueUnsafe() : std::string_view{};
  }
  virtual bool IsInfo() const { return false; }
  virtual bool ContainsEval() const { return false; }
  virtual bool IsLiteral() const { return false; }
  // Only safe after IsLiteral() returns true.
  virtual std::string_view GetLiteralValueUnsafe() const { return ""; }

  static std::string DebugString(const Value*);

 protected:
  Value(const Loc& loc);
  virtual std::string DebugString_() const = 0;
  virtual bool AppendIncrementalIdentity(std::string*) const { return false; }

 private:
  mutable std::unique_ptr<std::string> incremental_identity_;
};

// Handle a single literal := statement whose operands cannot escape the call.
bool TryEvalLiteralAssignment(Evaluator* ev, std::string_view text);

enum struct ParseExprOpt {
  NORMAL = 0,
  DEFINE,
  COMMAND,
  FUNC,
  ARGV,
};

Value* ParseExprImpl(Loc* loc,
                     std::string_view s,
                     const char* terms,
                     ParseExprOpt opt,
                     size_t* index_out,
                     bool trim_right_space = false);
Value* ParseExpr(Loc* loc,
                 std::string_view s,
                 ParseExprOpt opt = ParseExprOpt::NORMAL);

std::string JoinValues(const std::vector<Value*>& vals, const char* sep);

#endif  // EXPR_H_
