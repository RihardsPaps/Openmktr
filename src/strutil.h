// FORK MODIFICATION NOTICE (2026)
// Expose shared percent unquoting for static pattern rules.
// Represent escaped percent signs separately from the pattern wildcard.
// Share goal path handling between execution and target inspection.
// Support single-pattern exclusion without constructing a pattern list.
// Expose single-pattern filtering with a literal prefix search.
// Borrow already normalized rule targets and prerequisite names.
// Expose reverse access to the last word of an expanded list.
// Scan bounded words and lines without reading beyond a borrowed view.
// Share word substitution and match once for empty replacements.
// Share shell quoting, identifier checks and recursive command recognition.
// Share rule comment scanning and borrow input while parsing.
// Changed by the Openmktr fork, maintained by Rihards Paps and
// Haralds Paps.
// Changed pattern matching, build execution, evaluation, and portability.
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

#ifndef STRUTIL_H_
#define STRUTIL_H_

#include <string>
#include <string_view>
#include <vector>

class WordScanner {
 public:
  struct Iterator {
    Iterator& operator++();
    std::string_view operator*() const;
    bool operator!=(const Iterator& r) const {
      return in != r.in || s != r.s || i != r.i;
    }

    const std::string_view* in;
    size_t s;
    size_t i;
  };

  explicit WordScanner(std::string_view in);

  Iterator begin() const;
  Iterator end() const;
  std::string_view Last() const;

  void Split(std::vector<std::string_view>* o);

 private:
  std::string_view in_;
};

class WordWriter {
 public:
  explicit WordWriter(std::string* o);
  void MaybeAddSeparator(std::string_view sep = " ");
  void Write(std::string_view s);

 private:
  std::string* out_;
  bool needs_space_;
};

template <class String>
inline std::string JoinStrings(const std::vector<String>& v, const char* sep) {
  std::string r;
  for (std::string_view s : v) {
    if (!r.empty()) {
      r += sep;
    }
    r.append(s.begin(), s.end());
  }
  return r;
}

bool HasPrefix(std::string_view str, std::string_view prefix);

// Checks path-like prefixes. str and prefix and both considered as strings
// that represent "path".
// e.g. str "foo/bar" has path prefix "foo" but doesn't have path prefix "fo".
bool HasPathPrefix(std::string_view str, std::string_view prefix);

bool HasSuffix(std::string_view str, std::string_view suffix);

bool HasWord(std::string_view str, std::string_view w);

std::string_view TrimPrefix(std::string_view str, std::string_view prefix);

std::string_view TrimSuffix(std::string_view str, std::string_view suffix);

// Unquote through the first unescaped percent and return its new offset.
size_t UnquotePattern(std::string_view pat, std::string* out);

class Pattern {
 public:
  explicit Pattern(std::string_view pat);
  Pattern(std::string_view pat, size_t wildcard)
      : pat_(pat), percent_index_(wildcard) {}

  // Text functions allow empty stems; implicit rules and pattern-specific
  // variables require at least one character to match '%'.
  bool Match(std::string_view str, size_t minimum_stem_length = 0) const;

  void FilterWords(std::string_view text, std::string* out, bool exclude) const;

  std::string_view Stem(std::string_view str) const;

  void AppendSubst(std::string_view str,
                   std::string_view subst,
                   std::string* out) const;

  void AppendSubstRef(std::string_view str,
                      std::string_view subst,
                      std::string* out) const;

  enum class Substitution { Patsubst, Reference };
  void SubstituteWords(std::string_view text,
                       std::string_view subst,
                       Substitution form,
                       std::string* out) const;

 private:
  std::string_view pat_;
  size_t percent_index_;
};

std::string NoLineBreak(const std::string& s);

std::string_view TrimLeftSpace(std::string_view s);
std::string_view TrimRightSpace(std::string_view s);
std::string_view TrimSpace(std::string_view s);

std::string_view Dirname(std::string_view s);
std::string_view Basename(std::string_view s);
std::string_view GetExt(std::string_view s);
std::string_view StripExt(std::string_view s);
void NormalizePath(std::string* o);
// Normalize a makefile pathname without conflating a directory spelling
// such as "tools/" with the distinct target name "tools".  GNU make keeps
// that trailing slash significant when matching explicit targets.
void NormalizeMakePath(std::string* o);
// Returns a view into word or scratch. A deferred expression still needs
// expansion before path normalization.
std::string_view RulePath(std::string_view word,
                          std::string* scratch,
                          bool deferred = false);
std::string GoalPath(std::string_view word);
bool IsCurrentDirectoryPath(std::string_view s);
void AbsPath(std::string_view s, std::string* o);

size_t FindOutsideParen(std::string_view s, char c);
size_t FindTwoOutsideParen(std::string_view s, char c1, char c2);
size_t FindThreeOutsideParen(std::string_view s, char c1, char c2, char c3);

size_t FindEndOfLine(std::string_view s, size_t e, size_t* lf_cnt);

// Strip leading sequences of './' from file names, so that ./file
// and file are considered to be the same file.
// From http://www.gnu.org/software/make/manual/make.html#Features
std::string_view TrimLeadingCurdir(std::string_view s);

void FormatForCommandSubstitution(std::string* s);

std::string_view StripRuleComment(std::string_view line);

std::string ConcatDir(std::string_view b, std::string_view n);

std::string ShellQuote(std::string_view value);
bool IsShellIdentifier(std::string_view name);
void EscapeShell(std::string* s);

bool IsInteger(std::string_view s);

#endif  // STRUTIL_H_
