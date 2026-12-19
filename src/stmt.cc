// FORK MODIFICATION NOTICE (2026)
// Trace private, shell and escaped assignments.
// Log typed statements at dispatch only in custom logging builds.
// Borrow session-owned expressions and drop unused statement text.
// Own invocation state and publish coherent generations with typed freshness.
// Replay normalized statement programs through ordinary state mutations.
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

#include "stmt.h"

#include "eval.h"
#include "expr.h"
#include "incremental_eval.h"
#include "log.h"
#include "strutil.h"

void Stmt::Eval(Evaluator* ev) const {
  ScopedFrame frame(ev->Enter(FrameType::STATEMENT, "statement", loc_));
  const bool state = ev->incremental_evaluator()->BeginStatement(this);
  EvalStatement(ev);
  if (state)
    ev->incremental_evaluator()->EndStatement();
}

Symbol AssignStmt::GetLhsSymbol(Evaluator* ev) const {
  if (!lhs->IsLiteral())
    return Intern(ev->EvalOperand(lhs));
  if (!lhs_sym_cache_.IsValid())
    lhs_sym_cache_ = Intern(lhs->GetLiteralValueUnsafe());
  return lhs_sym_cache_;
}

void VpathStmt::EvalStatement(Evaluator* ev) const {
  LOG("VpathStmt(%s)", Value::DebugString(expr).c_str());
  ev->EvalVpath(expr);
}

void RuleStmt::EvalStatement(Evaluator* ev) const {
  LOG("RuleStmt(lhs=%s sep=%d rhs=%s loc=%s:%d)",
      Value::DebugString(lhs).c_str(), sep, Value::DebugString(rhs).c_str(),
      LOCF(loc()));
  ev->EvalRule(this);
}

void UndefineStmt::EvalStatement(Evaluator* ev) const {
  LOG("UndefineStmt(lhs=%s)", Value::DebugString(lhs).c_str());
  ev->EvalUndefine(this);
}

void AssignStmt::EvalStatement(Evaluator* ev) const {
#ifndef NOLOG
  static constexpr const char* ops[] = {
      "EQ", "COLON_EQ", "PLUS_EQ", "QUESTION_EQ", "SHELL_EQ", "ESCAPED_EQ"};
  static constexpr const char* directives[] = {"",
                                               "override",
                                               "export",
                                               "override export",
                                               "private",
                                               "override private",
                                               "export private",
                                               "override export private"};
  LOG("AssignStmt(lhs=%s rhs=%s (%s) opstr=%s dir=%s loc=%s:%d)",
      Value::DebugString(lhs).c_str(), Value::DebugString(rhs).c_str(),
      NoLineBreak(std::string(orig_rhs)).c_str(), ops[static_cast<int>(op)],
      directives[static_cast<int>(directive)], LOCF(loc()));
#endif
  ev->EvalAssign(this);
}

void CommandStmt::EvalStatement(Evaluator* ev) const {
  LOG("CommandStmt(%s, loc=%s:%d)", Value::DebugString(expr).c_str(),
      LOCF(loc()));
  ev->EvalCommand(this);
}

void IfStmt::EvalStatement(Evaluator* ev) const {
#ifndef NOLOG
  static constexpr const char* ops[] = {"ifeq", "ifneq", "ifdef", "ifndef"};
  LOG("IfStmt(op=%s, lhs=%s, rhs=%s t=%zu f=%zu loc=%s:%d)",
      ops[static_cast<int>(op)], Value::DebugString(lhs).c_str(),
      Value::DebugString(rhs).c_str(), true_stmts.size(), false_stmts.size(),
      LOCF(loc()));
#endif
  ev->EvalIf(this);
}

void IncludeStmt::EvalStatement(Evaluator* ev) const {
  LOG("IncludeStmt(%s, loc=%s:%d)", Value::DebugString(expr).c_str(),
      LOCF(loc()));
  ev->EvalInclude(this);
}

void ExportStmt::EvalStatement(Evaluator* ev) const {
  LOG("ExportStmt(%s, %d, loc=%s:%d)", Value::DebugString(expr).c_str(),
      is_export, LOCF(loc()));
  ev->EvalExport(this);
}

void ParseErrorStmt::EvalStatement(Evaluator* ev) const {
  LOG("ParseErrorStmt(%s, loc=%s:%d)", msg.c_str(), LOCF(loc()));
  ev->set_loc(loc());
  ev->Error(msg);
}
