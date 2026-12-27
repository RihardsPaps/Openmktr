// FORK MODIFICATION NOTICE (2026)
// Share quoted archive lists between targets and prerequisites.
// Provide the implicit stem during secondary expansion.
// Expand deferred prerequisite lists as one ordered expression per rule.
// Share escaped path parsing across targets and prerequisites.
// Preserve grouped output syntax through evaluation.
// Remove unused validations and allocate deferred expression storage on demand.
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

#ifndef RULE_H_
#define RULE_H_

#include <string>
#include <string_view>
#include <vector>

#include "loc.h"
#include "log.h"
#include "session.h"
#include "stmt.h"
#include "symtab.h"

class Value;
class Evaluator;

class Rule : public SessionAllocated<Rule> {
 public:
  Rule();

  Loc cmd_loc() const { return Loc(loc.filename, cmd_lineno); }

  std::string DebugString() const;

  void ParseInputs(const std::string_view& inputs_string);

  bool NeedsSecondExpansion() const {
    return secondary_expansion &&
           secondary_prerequisites.find('$') != std::string::npos;
  }
  void ParseSecondaryInputs(Evaluator* ev,
                            Rule* expanded,
                            bool expand_stem) const;

  void ParsePrerequisites(const std::string_view& line,
                          size_t pos,
                          const RuleStmt* rule_stmt);

  // Expanded Make path lists allow quoting separators. Unlike function
  // argument lists, a quoted space belongs to its surrounding file name.
  static std::vector<std::string> ArchivePaths(std::string_view text);
  static size_t RuleColon(std::string_view text);
  static std::vector<std::string> QuotedPaths(std::string_view text,
                                              bool secondary = false);

  static bool IsPatternRule(const std::string_view& target_string) {
    return target_string.find('%') != std::string::npos;
  }

  std::vector<Symbol> outputs;
  std::vector<Symbol> inputs;
  std::vector<Symbol> order_only_inputs;
  std::vector<Symbol> output_patterns;
  std::vector<std::vector<Symbol>> wait_groups;
  bool is_grouped = false;
  bool is_double_colon;
  bool is_suffix_rule;
  bool secondary_expansion;
  bool has_wait;
  std::string secondary_prerequisites;
  std::vector<Value*> cmds;
  Loc loc;
  int cmd_lineno;

 private:
  // Parsed expression trees are immutable; evaluation remains per target
  // because the variable scope and automatic variables differ per node.
  mutable Value* secondary_expr_ = nullptr;
  mutable Value* secondary_pattern_expr_ = nullptr;
};

#endif  // RULE_H_
