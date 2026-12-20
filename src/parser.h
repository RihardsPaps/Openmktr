// FORK MODIFICATION NOTICE (2026)
// Use the current evaluator prefix when interpreting included files.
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

#ifndef PARSER_H_
#define PARSER_H_

#include <string_view>
#include <vector>

#include "loc.h"
#include "stmt.h"

class Makefile;

void Parse(Makefile* mk);
void EvalMakefile(const Makefile& mk, Evaluator* ev);
void EvalConditionalTail(std::string_view file,
                         const Loc& start,
                         Evaluator* ev);
void Parse(std::string_view buf, const Loc& loc, std::vector<Stmt*>* out_asts);
void ParseArgvAssignment(std::string_view buf,
                         const Loc& loc,
                         std::vector<Stmt*>* out_asts);
void ParseNoStats(std::string_view buf,
                  const Loc& loc,
                  std::vector<Stmt*>* out_asts);

void ParseAssignStatement(std::string_view line,
                          size_t sep,
                          std::string_view* lhs,
                          std::string_view* rhs,
                          AssignOp* op);

const std::vector<ParseErrorStmt*>& GetParseErrors();

#endif  // PARSER_H_
