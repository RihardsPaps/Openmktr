// FORK MODIFICATION NOTICE (2026)
// Preserve a final dot component in Make directory targets.
// Share wildcard unquoting between text operations and static rules.
// Exclude directory components when extracting a suffix.
// Recognize directory goals even with repeated separators.
// Normalize shell output in a single bounded pass over the retained text.
// Scan long words, rule prefixes and makefile lines in bounded batches.
// Share single-pattern filtering with filter-out.
// Skip nonmatching words by searching for a filter's literal prefix.
// Borrow already normalized rule targets and prerequisite names.
// Read the last word without scanning the entire prefix.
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

// +build ignore

#include "strutil.h"

#include <ctype.h>
#include <limits.h>
#include <unistd.h>

#include <algorithm>
#include <cstring>
#include <functional>
#include <utility>

#include "log.h"

template <typename Char>
static auto isSpace(Char c) {
  return (9 <= c && c <= 13) || c == 32;
}

// Clang can test a complete batch with the same predicate as the scalar
// scan. Finish the first matching batch and the tail within the view.
template <typename Predicate>
static size_t ScanUntil(std::string_view text, size_t pos, Predicate stop) {
#ifdef __clang__
#if __has_builtin(__builtin_reduce_or)
  using Batch = char __attribute__((ext_vector_type(16)));
  while (text.size() - pos >= sizeof(Batch)) {
    Batch bytes;
    std::memcpy(&bytes, text.data() + pos, sizeof(bytes));
    if (__builtin_reduce_or(stop(bytes)))
      break;
    pos += sizeof(bytes);
  }
#endif
#endif
  while (pos < text.size() && !stop(text[pos]))
    ++pos;
  return pos;
}

WordScanner::Iterator& WordScanner::Iterator::operator++() {
  const auto text = *in;
  s = i == std::string_view::npos ? 0 : i + 1;
  while (s < text.size() && isSpace(text[s]))
    ++s;
  if (s >= text.size())
    return *this = {};
  // A NUL separates words just as in the original C-string scan.
  i = ScanUntil(text, s, [](auto c) { return !c || isSpace(c); });
  return *this;
}

std::string_view WordScanner::Iterator::operator*() const {
  return in->substr(s, i - s);
}

WordScanner::WordScanner(std::string_view in) : in_(in) {}

WordScanner::Iterator WordScanner::begin() const {
  Iterator iter{&in_, 0, std::string_view::npos};
  return ++iter;
}

WordScanner::Iterator WordScanner::end() const {
  return {};
}

std::string_view WordScanner::Last() const {
  size_t end = in_.size();
  while (end && isSpace(in_[end - 1]))
    --end;
  // The forward iterator consumes one NUL after a word. A second NUL
  // introduces an empty word, as does a NUL following whitespace.
  if (end && !in_[end - 1])
    --end;
  size_t start = end;
  while (start && in_[start - 1] && !isSpace(in_[start - 1]))
    --start;
  return in_.substr(start, end - start);
}

void WordScanner::Split(std::vector<std::string_view>* o) {
  for (std::string_view t : *this)
    o->push_back(t);
}

WordWriter::WordWriter(std::string* o) : out_(o), needs_space_(false) {}

void WordWriter::MaybeAddSeparator(std::string_view sep) {
  if (needs_space_) {
    out_->append(sep);
  } else {
    needs_space_ = true;
  }
}

void WordWriter::Write(std::string_view s) {
  MaybeAddSeparator();
  out_->append(s);
}

bool HasPrefix(std::string_view str, std::string_view prefix) {
  ssize_t size_diff = str.size() - prefix.size();
  return size_diff >= 0 && str.substr(0, prefix.size()) == prefix;
}

bool HasPathPrefix(std::string_view str, std::string_view prefix) {
  return HasPrefix(str, prefix) &&
         (str.size() == prefix.size() || str.at(prefix.size()) == '/');
}

bool HasSuffix(std::string_view str, std::string_view suffix) {
  ssize_t size_diff = str.size() - suffix.size();
  return size_diff >= 0 && str.substr(size_diff) == suffix;
}

bool HasWord(std::string_view str, std::string_view w) {
  size_t found = str.find(w);
  if (found == std::string::npos)
    return false;
  if (found != 0 && !isSpace(str[found - 1]))
    return false;
  size_t end = found + w.size();
  if (end != str.size() && !isSpace(str[end]))
    return false;
  return true;
}

std::string_view TrimPrefix(std::string_view str, std::string_view prefix) {
  ssize_t size_diff = str.size() - prefix.size();
  if (size_diff < 0 || str.substr(0, prefix.size()) != prefix)
    return str;
  return str.substr(prefix.size());
}

std::string_view TrimSuffix(std::string_view str, std::string_view suffix) {
  ssize_t size_diff = str.size() - suffix.size();
  if (size_diff < 0 || str.substr(size_diff) != suffix)
    return str;
  return str.substr(0, size_diff);
}

size_t UnquotePattern(std::string_view pat, std::string* out) {
  std::string& literal = *out;
  literal.clear();
  // Pairs of backslashes quote one another. The first unquoted
  // percent is the wildcard and subsequent characters are literal.
  size_t wildcard = pat.npos;
  for (size_t i = 0; i < pat.size(); ++i) {
    if (pat[i] == '%') {
      size_t escapes = 0;
      while (escapes < literal.size() &&
             literal[literal.size() - escapes - 1] == '\\')
        ++escapes;
      literal.resize(literal.size() - (escapes + 1) / 2);
      if (escapes % 2 == 0) {
        wildcard = literal.size();
        literal.append(pat.substr(i));
        break;
      }
    }
    literal += pat[i];
  }
  return wildcard;
}

Pattern::Pattern(std::string_view pat)
    : pat_(pat), percent_index_(pat.find('%')) {}

bool Pattern::Match(std::string_view str, size_t minimum_stem_length) const {
  if (percent_index_ == std::string::npos)
    return str == pat_;
  // The prefix and suffix must fit without overlapping.
  return str.size() >= pat_.size() - 1 &&
         str.size() - (pat_.size() - 1) >= minimum_stem_length &&
         HasPrefix(str, pat_.substr(0, percent_index_)) &&
         HasSuffix(str, pat_.substr(percent_index_ + 1));
}

// Check pairs of literal bytes in fixed-size batches so the compiler can
// vectorize the search. The last byte also starts the next batch.
static size_t FindPair(std::string_view text, std::string_view pair) {
  constexpr size_t batch = 16;
  size_t pos = 0;
  while (text.size() - pos > batch) {
    bool found = false;
    for (size_t i = 0; i < batch; ++i) {
      const bool first = text[pos + i] == pair[0];
      const bool second = text[pos + i + 1] == pair[1];
      found |= first && second;
    }
    if (found)
      break;
    pos += batch;
  }
  return text.find(pair, pos);
}

void Pattern::FilterWords(std::string_view text,
                          std::string* out,
                          bool exclude) const {
  WordWriter words(out);
  if (exclude || pat_.size() < 2 || percent_index_ < 2 || !pat_.front() ||
      isSpace(pat_.front())) {
    for (auto word : WordScanner(text)) {
      if (Match(word) != exclude)
        words.Write(word);
    }
    return;
  }

  // Long lookup lists often have only one matching entry. Only scan words
  // containing the first two literal bytes of the pattern.
  const auto prefix = pat_.substr(0, 2);
  while (!text.empty()) {
    const size_t pos = FindPair(text, prefix);
    if (pos == std::string_view::npos)
      break;
    const auto word = *WordScanner(text.substr(pos)).begin();
    if ((!pos || !text[pos - 1] || isSpace(text[pos - 1])) && Match(word))
      words.Write(word);
    text.remove_prefix(pos + word.size());
  }
}

std::string_view Pattern::Stem(std::string_view str) const {
  if (!Match(str))
    return "";
  return str.substr(percent_index_, str.size() - pat_.size() + 1);
}

void Pattern::AppendSubst(std::string_view str,
                          std::string_view subst,
                          std::string* out) const {
  if (!Match(str)) {
    out->append(str);
    return;
  }
  const size_t percent = subst.find('%');
  if (percent_index_ == std::string::npos || percent == std::string::npos) {
    out->append(subst);
    return;
  }
  out->append(subst.substr(0, percent));
  out->append(str.substr(percent_index_, str.size() - pat_.size() + 1));
  out->append(subst.substr(percent + 1));
}

void Pattern::AppendSubstRef(std::string_view str,
                             std::string_view subst,
                             std::string* out) const {
  if (percent_index_ != std::string::npos) {
    AppendSubst(str, subst, out);
  } else if (HasSuffix(str, pat_)) {
    out->append(str.substr(0, str.size() - pat_.size()));
    out->append(subst);
  } else {
    out->append(str);
  }
}

void Pattern::SubstituteWords(std::string_view text,
                              std::string_view subst,
                              Substitution form,
                              std::string* out) const {
  WordWriter words(out);
  // Only an empty wildcard replacement removes the separator too.
  const bool remove_matches =
      subst.empty() && percent_index_ != std::string::npos;
  for (auto word : WordScanner(text)) {
    if (remove_matches) {
      if (!Match(word))
        words.Write(word);
      continue;
    }
    words.MaybeAddSeparator();
    if (form == Substitution::Reference)
      AppendSubstRef(word, subst, out);
    else
      AppendSubst(word, subst, out);
  }
}

std::string NoLineBreak(const std::string& s) {
  size_t index = s.find('\n');
  if (index == std::string::npos)
    return s;
  std::string r = s;
  while (index != std::string::npos) {
    r = r.substr(0, index) + "\\n" + r.substr(index + 1);
    index = r.find('\n', index + 2);
  }
  return r;
}

std::string_view TrimLeftSpace(std::string_view s) {
  size_t i = 0;
  for (; i < s.size(); i++) {
    if (isSpace(s[i]))
      continue;
    char n = i + 1 < s.size() ? s[i + 1] : 0;
    if (s[i] == '\\' && (n == '\r' || n == '\n')) {
      i++;
      continue;
    }
    break;
  }
  return s.substr(i, s.size() - i);
}

std::string_view TrimRightSpace(std::string_view s) {
  size_t i = 0;
  for (; i < s.size(); i++) {
    char c = s[s.size() - 1 - i];
    if (isSpace(c)) {
      if ((c == '\r' || c == '\n') && s.size() >= i + 2 &&
          s[s.size() - 2 - i] == '\\')
        i++;
      continue;
    }
    break;
  }
  return s.substr(0, s.size() - i);
}

std::string_view TrimSpace(std::string_view s) {
  return TrimRightSpace(TrimLeftSpace(s));
}

std::string_view Dirname(std::string_view s) {
  size_t found = s.rfind('/');
  if (found == std::string::npos)
    return std::string_view(".");
  if (found == 0)
    return std::string_view("");
  return s.substr(0, found);
}

std::string_view Basename(std::string_view s) {
  size_t found = s.rfind('/');
  if (found == std::string::npos || found == 0)
    return s;
  return s.substr(found + 1);
}

std::string_view GetExt(std::string_view s) {
  size_t found = s.rfind('.');
  if (found == std::string::npos || s.find('/', found) != s.npos)
    return std::string_view("");
  return s.substr(found);
}

std::string_view StripExt(std::string_view s) {
  size_t slash_index = s.rfind('/');
  size_t found = s.rfind('.');
  if (found == std::string::npos ||
      (slash_index != std::string::npos && found < slash_index))
    return s;
  return s.substr(0, found);
}

void NormalizePath(std::string* o) {
  if (o->empty())
    return;
  size_t start_index = 0;
  if ((*o)[0] == '/')
    start_index++;
  size_t j = start_index;
  size_t prev_start = start_index;
  for (size_t i = start_index; i <= o->size(); i++) {
    char c = (*o)[i];
    if (c != '/' && c != 0) {
      (*o)[j] = c;
      j++;
      continue;
    }

    std::string_view prev_dir =
        std::string_view(o->data() + prev_start, j - prev_start);
    if (prev_dir == ".") {
      j--;
    } else if (prev_dir == ".." && j != 2 /* .. */) {
      if (j == 3) {
        // /..
        j = start_index;
      } else {
        size_t orig_j = j;
        j -= 4;
        j = o->rfind('/', j);
        if (j == std::string::npos) {
          j = start_index;
        } else {
          j++;
        }
        if (std::string_view(o->data() + j, 3) == "../") {
          j = orig_j;
          if (c) {
            (*o)[j] = c;
            j++;
          }
        }
      }
    } else if (!prev_dir.empty()) {
      if (c) {
        (*o)[j] = c;
        j++;
      }
    }
    prev_start = j;
  }
  if (j > 1 && (*o)[j - 1] == '/')
    j--;
  o->resize(j);
}

void NormalizeMakePath(std::string* o) {
  const bool trailing_slash = o->size() > 1 && o->back() == '/';
  // Directory creation rules use "obj/." so that $(@D) expands to "obj".
  const bool trailing_dot = HasSuffix(*o, "/.");
  NormalizePath(o);
  if (o->empty())
    return;
  if ((trailing_slash || trailing_dot) && o->back() != '/')
    o->push_back('/');
  if (trailing_dot)
    o->push_back('.');
}

std::string_view RulePath(std::string_view word,
                          std::string* scratch,
                          bool deferred) {
  const auto path = TrimLeadingCurdir(word);
  if (path.empty())
    return IsCurrentDirectoryPath(word) ? "." : path;
  // Ordinary names (including a single trailing slash) are already canonical.
  // Parent-relative names must retain their spelling for pattern matching.
  char previous = path.front() == '/' ? 0 : '/';
  bool normalize = false;
  for (char c : path) {
    if (!c || (previous == '/' && (c == '.' || c == '/'))) {
      normalize = true;
      break;
    }
    previous = c;
  }
  if (!normalize || path == ".." || path.find("../") != path.npos ||
      (deferred && word.find('$') != word.npos))
    return path;
  scratch->assign(path);
  NormalizeMakePath(scratch);
  if (scratch->empty() && IsCurrentDirectoryPath(word))
    return ".";
  return *scratch;
}

std::string GoalPath(std::string_view word) {
  std::string scratch;
  const auto path = RulePath(word, &scratch);
  // A parent component can cancel the entire path (e.g. "obj/..").
  // Retain the requested name so the goal is still addressable.
  return std::string(path.empty() ? TrimLeadingCurdir(word) : path);
}

bool IsCurrentDirectoryPath(std::string_view s) {
  if (s.empty())
    return false;
  for (size_t i = 0; i < s.size();) {
    if (s[i] != '.')
      return false;
    ++i;
    if (i == s.size())
      return true;
    if (s[i] != '/')
      return false;
    while (i < s.size() && s[i] == '/')
      ++i;
  }
  return true;
}

void AbsPath(std::string_view s, std::string* o) {
  if (!s.empty() && s.front() == '/') {
    o->clear();
  } else {
    char buf[PATH_MAX];
    if (!getcwd(buf, PATH_MAX)) {
      fprintf(stderr, "getcwd failed\n");
      CHECK(false);
    }

    CHECK(buf[0] == '/');
    *o = buf;
    *o += '/';
  }
  o->append(s);
  NormalizePath(o);
}

template <typename Cond>
size_t FindOutsideParenImpl(std::string_view s, Cond cond) {
  // Before any opener or escape the first delimiter is unambiguous.
  const size_t start = ScanUntil(s, 0, [&](auto c) {
    return cond(c) || c == '(' || c == '{' || c == '\\';
  });
  if (start == s.size())
    return std::string_view::npos;
  if (cond(s[start]))
    return start;
  bool prev_backslash = false;
  std::string paren_stack;
  for (size_t i = start; i < s.size(); i++) {
    char c = s[i];
    if (cond(c) && paren_stack.empty() && !prev_backslash) {
      return i;
    }
    switch (c) {
      case '(':
        paren_stack.push_back(')');
        break;
      case '{':
        paren_stack.push_back('}');
        break;

      case ')':
      case '}':
        if (!paren_stack.empty() && c == paren_stack.back()) {
          paren_stack.pop_back();
        }
        break;
    }
    prev_backslash = c == '\\' && !prev_backslash;
  }
  return std::string::npos;
}

size_t FindOutsideParen(std::string_view s, char c) {
  return FindOutsideParenImpl(s, [&c](auto d) { return c == d; });
}

size_t FindTwoOutsideParen(std::string_view s, char c1, char c2) {
  return FindOutsideParenImpl(
      s, [&c1, &c2](auto d) { return d == c1 || d == c2; });
}

size_t FindThreeOutsideParen(std::string_view s, char c1, char c2, char c3) {
  return FindOutsideParenImpl(
      s, [&c1, &c2, &c3](auto d) { return d == c1 || d == c2 || d == c3; });
}

size_t FindEndOfLine(std::string_view s, size_t e, size_t* lf_cnt) {
  while (e < s.size()) {
    e = ScanUntil(s, e, [](auto c) { return !c || c == '\n' || c == '\\'; });
    if (e == s.size() || !s[e])
      break;
    char c = s[e];
    if (c == '\\') {
      if (e + 1 >= s.size()) {
        ++e;
      } else if (s[e + 1] == '\n') {
        e += 2;
        ++*lf_cnt;
      } else if (s[e + 1] == '\r' && e + 2 < s.size() && s[e + 2] == '\n') {
        e += 3;
        ++*lf_cnt;
      } else if (s[e + 1] == '\\') {
        e += 2;
      } else {
        e++;
      }
    } else if (c == '\n') {
      ++*lf_cnt;
      return e;
    }
  }
  return e;
}

std::string_view TrimLeadingCurdir(std::string_view s) {
  bool trimmed = false;
  while (s.substr(0, 2) == "./") {
    s = s.substr(2);
    trimmed = true;
  }
  // ".//file" is still relative.  Removing only "./" would turn it into
  // "/file", silently changing the prerequisite into an absolute path.
  if (trimmed) {
    while (!s.empty() && s.front() == '/')
      s.remove_prefix(1);
  }
  return s;
}

void FormatForCommandSubstitution(std::string* s) {
  // GNU make stops reading shell-function output at the first NUL. Keeping
  // an embedded NUL would silently truncate the eventual shell -c argument
  // while leaving the rest of the recipe in our in-memory string.
  const size_t nul = s->find('\0');
  if (nul != std::string::npos)
    s->resize(nul);
  while (!s->empty() && s->back() == '\n')
    s->pop_back();
  for (char& c : *s)
    c = c == '\n' ? ' ' : c;
}

std::string ConcatDir(std::string_view b, std::string_view n) {
  std::string r;
  if (!b.empty() && (n.empty() || n[0] != '/')) {
    r.append(b);
    r += '/';
  }
  r.append(n);
  NormalizePath(&r);
  return r;
}

std::string_view StripRuleComment(std::string_view line) {
  if (line.find('#') == line.npos)
    return line;
  bool escaped = false;
  for (size_t i = 0; i < line.size(); ++i) {
    if (line[i] == '#' && !escaped)
      return line.substr(0, i);
    escaped = line[i] == '\\' && !escaped;
  }
  return line;
}

std::string ShellQuote(std::string_view value) {
  std::string quoted = "'";
  for (char c : value) {
    if (c == '\'')
      quoted += "'\\''";
    else
      quoted += c;
  }
  quoted += "'";
  return quoted;
}

bool IsShellIdentifier(std::string_view name) {
  if (name.empty() || (name.front() >= '0' && name.front() <= '9'))
    return false;
  for (char c : name)
    if (!(c == '_' || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9')))
      return false;
  return true;
}

void EscapeShell(std::string* s) {
  static const char delimiters[] = "\"$\\`";
  size_t prev = 0;
  size_t i = strcspn(s->c_str(), delimiters);
  if (i == s->size())
    return;

  std::string r;
  for (; i < s->size();) {
    r.append(std::string_view(*s).substr(prev, i - prev));
    char c = (*s)[i];
    r += '\\';
    if (c == '$') {
      if ((*s)[i + 1] == '$') {
        r += '$';
        i++;
      }
    }
    r += c;
    i++;
    prev = i;
    i += strcspn(s->c_str() + i, delimiters);
  }
  r.append(std::string_view(*s).substr(prev));
  s->swap(r);
}

bool IsInteger(std::string_view s) {
  if (s.size() == 0) {
    return false;
  }
  for (auto c : s) {
    if (c < '0' || c > '9') {
      return false;
    }
  }
  return true;
}
