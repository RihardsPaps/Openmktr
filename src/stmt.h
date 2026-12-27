// FORK MODIFICATION NOTICE (2026)
// Represent an explicit unexport assignment.
// Keep computed target-specific names separate from the target list.
// Represent private, escaped immediate and shell variable assignments.
// Borrow session-owned expressions and drop unused statement text and logging.
// Own invocation state and publish coherent generations with typed freshness.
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

#ifndef STMT_H_
#define STMT_H_

#include <string>
#include <string_view>
#include <vector>

#include "loc.h"
#include "session.h"
#include "symtab.h"

class Evaluator;
class Value;

enum struct AssignOp : char {
  EQ,
  COLON_EQ,
  PLUS_EQ,
  QUESTION_EQ,
  SHELL_EQ,
  ESCAPED_EQ,
};

enum struct AssignDirective {
  NONE = 0,
  OVERRIDE = 1,
  EXPORT = 2,
  PRIVATE = 4,
  UNEXPORT = 8,
};

enum struct CondOp {
  IFEQ,
  IFNEQ,
  IFDEF,
  IFNDEF,
};

// Expression pointers borrow session storage, including shared rule bodies.
struct Stmt : public SessionAllocated<Stmt> {
 public:
  virtual ~Stmt() = default;

  Loc loc() const { return loc_; }
  void set_loc(Loc loc) { loc_ = loc; }

  void Eval(Evaluator*) const;
  virtual void EvalStatement(Evaluator* ev) const = 0;

 private:
  Loc loc_;
};

/* Parsed "rule statement" before evaluation is kept as
 *    <lhs> <sep> <rhs>
 * where <lhs> and <rhs> as Value instances. <sep> is either command
 * separator (';') or an assignment ('=' or '=$=').
 * Until we evaluate <lhs>, we don't know whether it is a rule or
 * a rule-specific variable assignment.
 */
struct RuleStmt : public Stmt {
  Value* lhs;
  Value* assignment_name = nullptr;
  bool has_literal_colon = false;
  enum { SEP_NULL, SEP_SEMICOLON, SEP_EQ, SEP_FINALEQ } sep;
  Value* rhs;

  void EvalStatement(Evaluator* ev) const override;
};

struct AssignStmt : public Stmt {
  Value* lhs;
  Value* rhs;
  std::string_view orig_rhs;
  AssignOp op;
  AssignDirective directive;
  bool is_final = false;

  void EvalStatement(Evaluator* ev) const override;

  Symbol GetLhsSymbol(Evaluator* ev) const;

 private:
  mutable Symbol lhs_sym_cache_;
};

struct UndefineStmt : public Stmt {
  Value* lhs;

  void EvalStatement(Evaluator* ev) const override;
};

struct CommandStmt : public Stmt {
  Value* expr;
  std::string_view orig;

  void EvalStatement(Evaluator* ev) const override;
};

struct IfStmt : public Stmt {
  // Borrow the cached file to re-lex a branch after an included prefix change.
  std::string_view file_text;
  CondOp op;
  Value* lhs;
  Value* rhs;
  std::vector<Stmt*> true_stmts;
  std::vector<Stmt*> false_stmts;

  void EvalStatement(Evaluator* ev) const override;
};

struct IncludeStmt : public Stmt {
  Value* expr;
  bool should_exist;

  void EvalStatement(Evaluator* ev) const override;
};

struct VpathStmt : public Stmt {
  Value* expr;

  void EvalStatement(Evaluator* ev) const override;
};

struct ExportStmt : public Stmt {
  Value* expr;
  bool is_export;

  void EvalStatement(Evaluator* ev) const override;
};

struct ParseErrorStmt : public Stmt {
  std::string msg;

  void EvalStatement(Evaluator* ev) const override;
};

#endif  // STMT_H_
