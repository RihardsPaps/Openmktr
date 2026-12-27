// FORK MODIFICATION NOTICE (2026)
// Expand archive lists and match member patterns inside the archive.
// Parse deferred input names and quoted static pattern wildcards.
// Expand archive member lists and deferred stem-dependent inputs.
// Split prerequisites at the first unquoted order-only separator.
// Parse the complete second expansion in its original prerequisite order.
// Handle escaped spaces and colons in ordinary and deferred path lists.
// Stream ordinary prerequisites without an intermediate word vector.
// Intern ordinary prerequisites directly from their expanded text.
// Skip unused wait groups and allocate deferred expressions on demand.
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

#include "rule.h"

#include <algorithm>
#include <cctype>

#include "archive.h"
#include "eval.h"
#include "expr.h"
#include "fileutil.h"
#include "flags.h"
#include "log.h"
#include "parser.h"
#include "stringprintf.h"
#include "strutil.h"
#include "symtab.h"

namespace {

// Escaped references survive the first expansion as make expressions. Their
// argument whitespace must not split the expression into file names.
std::vector<std::string_view> DeferredPrerequisiteWords(std::string_view text,
                                                        bool secondary = true) {
  std::vector<std::string_view> words;
  std::vector<char> closing;
  size_t start = std::string_view::npos;
  for (size_t i = 0; i < text.size(); ++i) {
    char c = text[i];
    if (closing.empty() && isspace(static_cast<unsigned char>(c))) {
      if (start != std::string_view::npos)
        words.push_back(text.substr(start, i - start));
      start = std::string_view::npos;
      continue;
    }
    if (start == std::string_view::npos)
      start = i;
    if (closing.empty() && c == '\\' && i + 1 < text.size()) {
      ++i;
    } else if (secondary && c == '$' && i + 1 < text.size() &&
               (text[i + 1] == '(' || text[i + 1] == '{')) {
      closing.push_back(text[++i] == '(' ? ')' : '}');
    } else if (!closing.empty()) {
      if (c == '(' || c == '{')
        closing.push_back(c == '(' ? ')' : '}');
      else if (c == closing.back())
        closing.pop_back();
    }
  }
  if (start != std::string_view::npos)
    words.push_back(text.substr(start));
  return words;
}

}  // namespace

size_t Rule::RuleColon(std::string_view text) {
  for (size_t colon = text.find(':'); colon != text.npos;
       colon = text.find(':', colon + 1)) {
    size_t start = colon;
    while (start && text[start - 1] == '\\')
      --start;
    if ((colon - start) % 2 == 0)
      return colon;
  }
  return text.npos;
}

std::vector<std::string> Rule::QuotedPaths(std::string_view text,
                                           bool secondary) {
  std::vector<std::string> result;
  for (auto word : DeferredPrerequisiteWords(text, secondary)) {
    auto& path = result.emplace_back();
    path.reserve(word.size());
    for (size_t i = 0; i < word.size();) {
      if (word[i] != '\\') {
        path += word[i++];
        continue;
      }
      const size_t start = i;
      while (i < word.size() && word[i] == '\\')
        ++i;
      const bool quotes_separator =
          i == word.size() || word[i] == ':' ||
          isspace(static_cast<unsigned char>(word[i]));
      path.append((i - start) / (quotes_separator ? 2 : 1), '\\');
    }
  }
  return result;
}

Rule::Rule()
    : is_double_colon(false),
      is_suffix_rule(false),
      secondary_expansion(false),
      has_wait(false),
      cmd_lineno(0) {}

void Rule::ParseSecondaryInputs(Evaluator* ev,
                                Rule* expanded,
                                bool expand_stem) const {
  // Only substitute a stem within a deferred variable name. Function
  // arguments such as $$(addsuffix /%.c,foo bar) still produce patterns
  // which must undergo the normal directory-aware input substitution.
  if (expand_stem && secondary_prerequisites.find('%') != std::string::npos) {
    if (!secondary_pattern_expr_) {
      std::string expression(secondary_prerequisites);
      if (!outputs.empty()) {
        auto colon = RuleColon(expression);
        if (colon != expression.npos)
          expression.erase(0, colon + 1);
      }
      for (size_t i = 0; i + 1 < expression.size(); ++i) {
        if (expression[i] != '$')
          continue;
        const auto open = expression[++i];
        if (open != '(' && open != '{')
          continue;
        const auto end = expression.find_first_of(" \t,():{}$", i + 1);
        if (end == expression.npos ||
            expression[end] != (open == '(' ? ')' : '}'))
          continue;
        const auto percent = expression.find('%', i + 1);
        if (percent < end)
          expression.replace(percent, 1, "$*");
      }
      Loc where = outputs.empty() ? Loc{} : loc;
      secondary_pattern_expr_ = ParseExpr(&where, Intern(expression).str());
    }
    expanded->ParseInputs(secondary_pattern_expr_->Eval(ev));
    return;
  }
  // A deferred list is one expression. Parsing its words independently
  // loses the positions of literal inputs, separators and .WAIT barriers.
  if (!secondary_expr_) {
    std::string_view prerequisites = secondary_prerequisites;
    if (!outputs.empty() && !output_patterns.empty()) {
      const size_t colon = RuleColon(prerequisites);
      if (colon != prerequisites.npos)
        prerequisites.remove_prefix(colon + 1);
    }
    std::string unescaped(prerequisites);
    for (size_t at = 0; (at = unescaped.find("\\:", at)) != unescaped.npos;
         ++at)
      unescaped.erase(at, 1);
    Loc secondary_loc = outputs.empty() ? Loc{} : loc;
    secondary_expr_ = ParseExpr(&secondary_loc, Intern(unescaped).str());
  }
  expanded->ParseInputs(secondary_expr_->Eval(ev));
}

void Rule::ParseInputs(const std::string_view& inputs_str) {
  bool is_order_only = false;
  std::vector<Symbol> wait_group;
  const bool collect_groups = inputs_str.find(".WAIT") != inputs_str.npos;
  auto add_input = [&](Symbol input) {
    (is_order_only ? order_only_inputs : inputs).push_back(input);
    if (collect_groups)
      wait_group.push_back(input);
  };
  std::string scratch;
  auto parse_path = [&](std::string_view input) {
    if (input == ".WAIT") {
      has_wait = true;
      wait_groups.push_back(std::move(wait_group));
      wait_group.clear();
      return;
    }

    const auto trimmed = RulePath(input, &scratch, secondary_expansion);
    const bool has_wildcard =
        std::any_of(trimmed.begin(), trimmed.end(),
                    [](char c) { return c == '*' || c == '?' || c == '['; });

    if (has_wildcard) {
      if (!g_flags.generate_ninja) {
        if (auto member = ArchiveMember::Parse(trimmed)) {
          const auto matches = ArchiveIndex().Glob(member);
          for (const auto& match : matches)
            add_input(Intern(match));
          if (!matches.empty())
            return;
        }
      }
      const auto& files = Glob(trimmed);

      if (!files.empty()) {
        for (const std::string& file : files) {
          std::string normalized_file(TrimLeadingCurdir(file));
          if (normalized_file.find("../") == std::string::npos &&
              normalized_file != "..")
            NormalizePath(&normalized_file);
          Symbol input_sym = Intern(normalized_file);
          add_input(input_sym);
        }
        return;
      }
    }

    Symbol input_sym = Intern(trimmed);
    add_input(input_sym);
  };
  auto parse = [&](std::string_view word) {
    // Only the first unquoted pipe is syntax, even without surrounding
    // spaces. Subsequent pipes are part of order-only file names.
    if (is_order_only || word.find('|') == word.npos ||
        (secondary_expansion && word.find('$') != word.npos)) {
      parse_path(word);
      return;
    }
    std::string unquoted;
    for (size_t pipe = word.find('|'); pipe != word.npos;
         pipe = word.find('|')) {
      size_t start = pipe;
      while (start && word[start - 1] == '\\')
        --start;
      unquoted.append(word.substr(0, start));
      unquoted.append((pipe - start) / 2, '\\');
      word.remove_prefix(pipe + 1);
      if ((pipe - start) % 2) {
        unquoted += '|';
        continue;
      }
      if (!unquoted.empty())
        parse_path(unquoted);
      is_order_only = true;
      if (!word.empty())
        parse_path(word);
      return;
    }
    unquoted.append(word);
    parse_path(unquoted);
  };
  // Only split a list closed by a later word. A suffix following ')'
  // belongs to a literal filename, as does an unmatched parenthesis.
  if (!secondary_expansion && inputs_str.find('(') != inputs_str.npos &&
      inputs_str.find('\\') == inputs_str.npos) {
    std::string prefix;
    for (auto word : WordScanner(inputs_str)) {
      const auto pos = word.find('(');
      if (prefix.empty() && pos != word.npos && pos && word[pos - 1] != '$' &&
          word.find(')') == word.npos) {
        auto rest =
            inputs_str.substr(word.data() - inputs_str.data() + word.size());
        auto end = rest.find(')');
        if (end != rest.npos &&
            (end + 1 == rest.size() ||
             isspace(static_cast<unsigned char>(rest[end + 1])))) {
          prefix.assign(word.substr(0, pos + 1));
          word.remove_prefix(pos + 1);
        }
      }
      if (prefix.empty()) {
        parse(word);
        continue;
      }
      const bool last = !word.empty() && word.back() == ')';
      if (last)
        word.remove_suffix(1);
      if (!word.empty())
        parse(prefix + std::string(word) + ")");
      if (last)
        prefix.clear();
    }
    if (!prefix.empty())
      ERROR_LOC(loc, "*** unterminated archive member list.");
  } else if (inputs_str.find('\\') != inputs_str.npos) {
    for (const auto& word : QuotedPaths(inputs_str, secondary_expansion))
      parse(word);
  } else if (secondary_expansion) {
    for (auto word : DeferredPrerequisiteWords(inputs_str))
      parse(word);
  } else {
    for (auto word : WordScanner(inputs_str))
      parse(word);
  }
  if (has_wait)
    wait_groups.push_back(std::move(wait_group));
}

void Rule::ParsePrerequisites(const std::string_view& line,
                              size_t separator_pos,
                              const RuleStmt* rule_stmt) {
  // line is either
  //    prerequisites [ ; command ]
  // or
  //    target-prerequisites : prereq-patterns [ ; command ]
  // First, separate command. At this point separator_pos should point to ';'
  // unless null.
  std::string_view prereq_string = line;
  if (separator_pos != std::string::npos) {
    CHECK(line[separator_pos] == ';');
    // This command came from an expanded rule line (for example, a rule
    // emitted by a variable reference). Parse it as a make expression so
    // escaped references such as $$(compile-command.c) receive their normal
    // second expansion when the rule is executed.
    Loc command_loc = rule_stmt->loc();
    // ParseExpr stores string_views into its input in literal nodes. The
    // expanded rule line is temporary, so intern the command before parsing
    // it to keep those views valid for the lifetime of the rule.
    std::string_view command =
        Intern(TrimLeftSpace(line.substr(separator_pos + 1))).str();
    cmds.push_back(ParseExpr(&command_loc, command, ParseExprOpt::COMMAND));
    prereq_string = line.substr(0, separator_pos);
  }

  if ((separator_pos = RuleColon(prereq_string)) == std::string::npos) {
    // Simple prerequisites
    ParseInputs(prereq_string);
    return;
  }

  // Static pattern rule.
  if (!output_patterns.empty()) {
    ERROR_LOC(loc, "*** mixed implicit and normal rules: deprecated syntax");
  }

  // Empty static patterns should not produce rules, but need to eat the
  // commands So return a rule with no outputs nor output_patterns
  if (outputs.empty()) {
    return;
  }

  std::string_view target_prereq = prereq_string.substr(0, separator_pos);
  std::string_view prereq_patterns = prereq_string.substr(separator_pos + 1);

  for (std::string_view target_pattern : WordScanner(target_prereq)) {
    std::string normalized_target_pattern(TrimLeadingCurdir(target_pattern));
    NormalizePath(&normalized_target_pattern);
    std::string literal;
    const size_t wildcard = UnquotePattern(normalized_target_pattern, &literal);
    if (wildcard == literal.npos)
      ERROR_LOC(loc, "*** target pattern contains no '%%'.");
    for (Symbol target : outputs) {
      if (!Pattern(literal, wildcard).Match(target.str())) {
        WARN_LOC(loc, "target `%s' doesn't match the target pattern",
                 target.c_str());
      }
    }
    output_patterns.push_back(Intern(normalized_target_pattern));
  }

  if (output_patterns.empty()) {
    ERROR_LOC(loc, "*** missing target pattern.");
  }
  if (output_patterns.size() > 1) {
    ERROR_LOC(loc, "*** multiple target patterns.");
  }
  if (!IsPatternRule(output_patterns[0].str())) {
    ERROR_LOC(loc, "*** target pattern contains no '%%'.");
  }
  ParseInputs(prereq_patterns);
}

std::string Rule::DebugString() const {
  std::vector<std::string> v;
  v.push_back(StringPrintf("outputs=[%s]", JoinSymbols(outputs, ",").c_str()));
  v.push_back(StringPrintf("inputs=[%s]", JoinSymbols(inputs, ",").c_str()));
  if (!order_only_inputs.empty()) {
    v.push_back(StringPrintf("order_only_inputs=[%s]",
                             JoinSymbols(order_only_inputs, ",").c_str()));
  }
  if (!output_patterns.empty()) {
    v.push_back(StringPrintf("output_patterns=[%s]",
                             JoinSymbols(output_patterns, ",").c_str()));
  }
  if (is_double_colon)
    v.push_back("is_double_colon");
  if (is_suffix_rule)
    v.push_back("is_suffix_rule");
  if (!cmds.empty()) {
    v.push_back(StringPrintf("cmds=[%s]", JoinValues(cmds, ",").c_str()));
  }
  return JoinStrings(v, " ");
}
