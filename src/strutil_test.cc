// FORK MODIFICATION NOTICE (2026)
// Check that Make retains a final dot without changing filesystem paths.
// Check that normalized directory goals retain a usable target name.
// Exercise every position in a scan batch and bounded tails.
// Check single-pattern filters and exclusions against bounded word iteration.
// Cover borrowed, normalized and deferred Make rule names.
// Compare reverse word lookup with bounded forward iteration.
// Own invocation state and publish coherent generations with typed freshness.
// Changed by the Openmktr fork, maintained by Rihards Paps and
// Haralds Paps.
// Updated regression coverage, including overlapping patterns and empty stems.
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
#include "session.h"

#include <assert.h>
#include <sys/mman.h>
#include <unistd.h>

#include <string>
#include <string_view>
#include <vector>

#include "testutil.h"

namespace {

void TestWordScanner() {
  std::vector<std::string_view> ss;
  for (std::string_view tok : WordScanner("foo bar baz hogeeeeeeeeeeeeeeee")) {
    ss.push_back(tok);
  }
  assert(ss.size() == 4LU);
  ASSERT_EQ(ss[0], "foo");
  ASSERT_EQ(ss[1], "bar");
  ASSERT_EQ(ss[2], "baz");
  ASSERT_EQ(ss[3], "hogeeeeeeeeeeeeeeee");

  // Include prefixes ending inside words, after NUL and in trailing space.
  constexpr char input[] = " \talpha beta\v\f\ngamma\r\n\0delta\0\0 xyz";
  for (size_t n = 0; n <= sizeof(input); ++n) {
    WordScanner words(std::string_view(input, n));
    std::string_view last;
    for (auto word : words)
      last = word;
    ASSERT_EQ(words.Last(), last);
  }
}

void TestBatchedScans() {
  const std::string tail(40, 'x');
  for (size_t n = 1; n <= 48; ++n) {
    const std::string prefix(n, 'a');
    for (char separator : {' ', '\t', '\n', '\v', '\f', '\r', '\0'}) {
      const std::string input = prefix + separator + tail;
      std::vector<std::string_view> words;
      WordScanner(input).Split(&words);
      assert(words.size() == 2);
      ASSERT_EQ(words[0], prefix);
      ASSERT_EQ(words[1], tail);
    }
    const std::string rule = prefix + "(=){:}\\=|" + tail;
    ASSERT_EQ(FindOutsideParen(rule, '='), std::string_view::npos);
    ASSERT_EQ(FindTwoOutsideParen(rule, '=', '|'), n + 8);
    ASSERT_EQ(FindThreeOutsideParen(rule, '=', ':', '|'), n + 8);
    size_t lines = 0;
    ASSERT_EQ(FindEndOfLine(prefix + "\\\r\nfoo\n" + tail, 0, &lines), n + 6);
    ASSERT_EQ(lines, 2);
  }
}

void TestFilterWords() {
  // Test every cutoff, including inside a match and at a NUL boundary.
  constexpr char input[] =
      "01234567890123 sal:one 01234567890123 sal:first "
      "xsal:two\tssal:three\nsal:\vsal:one\0sal:two\0\0 sal:final";
  for (auto pat : {"sal:%", "sal:one", "sa%e", "sa%%", "s%", "%one", "%", ""}) {
    Pattern pattern(pat);
    for (size_t n = 0; n <= sizeof(input); ++n) {
      std::string_view text(input, n);
      for (bool exclude : {false, true}) {
        std::string expected, actual;
        WordWriter writer(&expected);
        for (auto word : WordScanner(text)) {
          if (pattern.Match(word) != exclude)
            writer.Write(word);
        }
        pattern.FilterWords(text, &actual, exclude);
        ASSERT_EQ(actual, expected);
      }
    }
  }
}

void TestHasPrefix() {
  assert(HasPrefix("foo", "foo"));
  assert(HasPrefix("foo", "fo"));
  assert(HasPrefix("foo", ""));
  assert(!HasPrefix("foo", "fooo"));
}

void TestHasSuffix() {
  assert(HasSuffix("bar", "bar"));
  assert(HasSuffix("bar", "ar"));
  assert(HasSuffix("bar", ""));
  assert(!HasSuffix("bar", "bbar"));
}

void TestTrimPrefix() {
  ASSERT_EQ(TrimPrefix("foo", "foo"), "");
  ASSERT_EQ(TrimPrefix("foo", "fo"), "o");
  ASSERT_EQ(TrimPrefix("foo", ""), "foo");
  ASSERT_EQ(TrimPrefix("foo", "fooo"), "foo");
}

void TestTrimSuffix() {
  ASSERT_EQ(TrimSuffix("bar", "bar"), "");
  ASSERT_EQ(TrimSuffix("bar", "ar"), "b");
  ASSERT_EQ(TrimSuffix("bar", ""), "bar");
  ASSERT_EQ(TrimSuffix("bar", "bbar"), "bar");
}

std::string SubstPattern(std::string_view str,
                         std::string_view pat,
                         std::string_view subst) {
  std::string r;
  Pattern(pat).AppendSubst(str, subst, &r);
  return r;
}

void TestSubstPattern() {
  assert(!Pattern("a%a").Match("a"));
  assert(!Pattern("ab%bc").Match("abc"));
  assert(Pattern("a%a").Match("aa"));
  assert(!Pattern("a%a").Match("aa", 1));
  assert(Pattern("a%a").Match("aba", 1));
  assert(Pattern("%").Match(""));
  assert(!Pattern("%").Match("", 1));
  assert(Pattern("%").Match("x", 1));
  ASSERT_EQ(Pattern("ab%bc").Stem("abc"), "");
  ASSERT_EQ(Pattern("ab%bc").Stem("abZbc"), "Z");
  ASSERT_EQ(SubstPattern("abc", "ab%bc", "X%Y"), "abc");
  ASSERT_EQ(SubstPattern("abbc", "ab%bc", "X%Y"), "XY");
  ASSERT_EQ(SubstPattern("abZbc", "ab%bc", "X%Y"), "XZY");
  std::string substituted;
  Pattern("ab%bc").AppendSubstRef("abZbc", "X", &substituted);
  ASSERT_EQ(substituted, "X");
  substituted.clear();
  Pattern("ab%bc").AppendSubstRef("abZbc", "", &substituted);
  ASSERT_EQ(substituted, "");
  ASSERT_EQ(SubstPattern("x.c", "%.c", "%.o"), "x.o");
  ASSERT_EQ(SubstPattern("c.x", "c.%", "o.%"), "o.x");
  ASSERT_EQ(SubstPattern("x.c.c", "%.c", "%.o"), "x.c.o");
  ASSERT_EQ(SubstPattern("x.x y.c", "%.c", "%.o"), "x.x y.o");
  ASSERT_EQ(SubstPattern("x.%.c", "%.%.c", "OK"), "OK");
  ASSERT_EQ(SubstPattern("x.c", "x.c", "OK"), "OK");
  ASSERT_EQ(SubstPattern("x.c.c", "x.c", "XX"), "x.c.c");
  ASSERT_EQ(SubstPattern("x.x.c", "x.c", "XX"), "x.x.c");
}

void TestNoLineBreak() {
  assert(NoLineBreak("a\nb") == "a\\nb");
  assert(NoLineBreak("a\nb\nc") == "a\\nb\\nc");
}

void TestHasWord() {
  assert(HasWord("foo bar baz", "bar"));
  assert(HasWord("foo bar baz", "foo"));
  assert(HasWord("foo bar baz", "baz"));
  assert(!HasWord("foo bar baz", "oo"));
  assert(!HasWord("foo bar baz", "ar"));
  assert(!HasWord("foo bar baz", "ba"));
  assert(!HasWord("foo bar baz", "az"));
  assert(!HasWord("foo bar baz", "ba"));
  assert(!HasWord("foo bar baz", "fo"));
}

static std::string NormalizePath(std::string s) {
  ::NormalizePath(&s);
  return s;
}

static std::string NormalizeMakePath(std::string s) {
  ::NormalizeMakePath(&s);
  return s;
}

void TestNormalizePath() {
  std::string scratch;
  ASSERT_EQ(RulePath("././", &scratch), ".");
  ASSERT_EQ(GoalPath(".//./"), ".");
  ASSERT_EQ(GoalPath("./obj/./sub/"), "obj/sub/");
  ASSERT_EQ(GoalPath("./obj/."), "obj/.");
  ASSERT_EQ(RulePath("/build/./obj//.", &scratch), "/build/obj/.");
  ASSERT_EQ(NormalizeMakePath("/."), "/.");
  ASSERT_EQ(NormalizePath("obj/."), "obj");
  ASSERT_EQ(GoalPath("./obj/.."), "obj/..");
  ASSERT_EQ(RulePath(".//file", &scratch), "file");
  ASSERT_EQ(RulePath("./obj//./a.o", &scratch), "obj/a.o");
  ASSERT_EQ(RulePath("obj/../src//a.c", &scratch), "obj/../src//a.c");
  ASSERT_EQ(RulePath("/src/./dir//", &scratch), "/src/dir/");
  ASSERT_EQ(RulePath("obj/..", &scratch), "");
  ASSERT_EQ(RulePath("$(src)//a.c", &scratch, true), "$(src)//a.c");
  ASSERT_EQ(RulePath("$(src)//a.c", &scratch), "$(src)/a.c");
  const std::string path = "/workspace/include/ordinary-header.h";
  assert(RulePath(path, &scratch).data() == path.data());
  ASSERT_EQ(TrimLeadingCurdir(".//ltmain.sh"), "ltmain.sh");
  ASSERT_EQ(TrimLeadingCurdir("././file"), "file");
  ASSERT_EQ(TrimLeadingCurdir("/absolute"), "/absolute");
  ASSERT_EQ(NormalizePath(""), "");
  ASSERT_EQ(NormalizePath("."), "");
  ASSERT_EQ(NormalizePath("/"), "/");
  ASSERT_EQ(NormalizePath("/tmp"), "/tmp");
  ASSERT_EQ(NormalizePath("////tmp////"), "/tmp");
  ASSERT_EQ(NormalizePath("a////b"), "a/b");
  ASSERT_EQ(NormalizePath("a//.//b"), "a/b");
  ASSERT_EQ(NormalizePath("a////b//../c/////"), "a/c");
  ASSERT_EQ(NormalizePath("../foo"), "../foo");
  ASSERT_EQ(NormalizePath("../.."), "../..");
  ASSERT_EQ(NormalizePath("../../"), "../..");
  ASSERT_EQ(NormalizePath("./foo"), "foo");
  ASSERT_EQ(NormalizePath("x/y/..//../foo"), "foo");
  ASSERT_EQ(NormalizePath("x/../../foo"), "../foo");
  ASSERT_EQ(NormalizePath("/../foo"), "/foo");
  ASSERT_EQ(NormalizePath("/../../foo"), "/foo");
  ASSERT_EQ(NormalizePath("/a/../../foo"), "/foo");
  ASSERT_EQ(NormalizePath("/a/b/.."), "/a");
  ASSERT_EQ(NormalizePath("../../a/b"), "../../a/b");
  ASSERT_EQ(NormalizePath("../../../a/b"), "../../../a/b");
  ASSERT_EQ(NormalizePath(".././../a/b"), "../../a/b");
  ASSERT_EQ(NormalizePath("./../../a/b"), "../../a/b");
  ASSERT_EQ(NormalizeMakePath("tools/"), "tools/");
  ASSERT_EQ(NormalizeMakePath("./tools//"), "tools/");
  ASSERT_EQ(NormalizeMakePath("tools"), "tools");
  ASSERT_EQ(IsCurrentDirectoryPath("."), true);
  ASSERT_EQ(IsCurrentDirectoryPath("./"), true);
  ASSERT_EQ(IsCurrentDirectoryPath("././"), true);
  ASSERT_EQ(IsCurrentDirectoryPath("./tools/"), false);
}

std::string EscapeShell(std::string s) {
  ::EscapeShell(&s);
  return s;
}

void TestEscapeShell() {
  ASSERT_EQ(EscapeShell(""), "");
  ASSERT_EQ(EscapeShell("foo"), "foo");
  ASSERT_EQ(EscapeShell("foo$`\\baz\"bar"), "foo\\$\\`\\\\baz\\\"bar");
  ASSERT_EQ(EscapeShell("$$"), "\\$$");
  ASSERT_EQ(EscapeShell("$$$"), "\\$$\\$");
  ASSERT_EQ(EscapeShell("\\\n"), "\\\\\n");
}

void TestFindEndOfLine() {
  size_t lf_cnt = 0;
  ASSERT_EQ(FindEndOfLine("foo", 0, &lf_cnt), 3);
  char buf[10] = {'f', 'o', '\\', '\0', 'x', 'y'};
  ASSERT_EQ(FindEndOfLine(std::string_view(buf, 6), 0, &lf_cnt), 3);
  ASSERT_EQ(FindEndOfLine(std::string_view(buf, 2), 0, &lf_cnt), 2);
}

// Take a string, and copy it into an allocated buffer where
// the byte immediately after the null termination character
// is read protected. Useful for testing, but doesn't support
// freeing the allocated pages.
const char* CreateProtectedString(const char* str) {
  int pagesize = sysconf(_SC_PAGE_SIZE);
  void* buffer;
  char* buffer_str;

  // Allocate two pages of memory
  if (posix_memalign(&buffer, pagesize, pagesize * 2) != 0) {
    perror("posix_memalign failed");
    assert(false);
  }

  // Make the second page unreadable
  buffer_str = (char*)buffer + pagesize;
  if (mprotect(buffer_str, pagesize, PROT_NONE) != 0) {
    perror("mprotect failed");
    assert(false);
  }

  // Then move the test string into the very end of the first page
  buffer_str -= strlen(str) + 1;
  strcpy(buffer_str, str);

  return buffer_str;
}

void TestWordScannerInvalidAccess() {
  std::vector<std::string_view> ss;
  for (std::string_view tok :
       WordScanner(CreateProtectedString("0123 456789"))) {
    ss.push_back(tok);
  }
  assert(ss.size() == 2LU);
  ASSERT_EQ(ss[0], "0123");
  ASSERT_EQ(ss[1], "456789");
}

void TestFindEndOfLineInvalidAccess() {
  size_t lf_cnt = 0;
  ASSERT_EQ(FindEndOfLine(CreateProtectedString("a\\"), 0, &lf_cnt), 2);
  const auto tail = CreateProtectedString("0123456789012345678901234567890");
  ASSERT_EQ(FindEndOfLine(tail, 0, &lf_cnt), 31);
  ASSERT_EQ(FindOutsideParen(tail, '='), std::string_view::npos);
  ASSERT_EQ((*WordScanner(tail).begin()).size(), 31);
}

void TestConcatDir() {
  ASSERT_EQ(ConcatDir("", ""), "");
  ASSERT_EQ(ConcatDir(".", ""), "");
  ASSERT_EQ(ConcatDir("", "."), "");
  ASSERT_EQ(ConcatDir("a", "b"), "a/b");
  ASSERT_EQ(ConcatDir("a/", "b"), "a/b");
  ASSERT_EQ(ConcatDir("a", "/b"), "/b");
  ASSERT_EQ(ConcatDir("a", ".."), "");
  ASSERT_EQ(ConcatDir("a", "../b"), "b");
  ASSERT_EQ(ConcatDir("a", "../../b"), "../b");
  ASSERT_EQ(ConcatDir("../..", "foo.c"), "../../foo.c");
}

void TestIsInteger() {
  ASSERT_BOOL(IsInteger("0"), true);
  ASSERT_BOOL(IsInteger("9"), true);
  ASSERT_BOOL(IsInteger("1234"), true);
  ASSERT_BOOL(IsInteger(""), false);
  ASSERT_BOOL(IsInteger("a234"), false);
  ASSERT_BOOL(IsInteger("123a"), false);
  ASSERT_BOOL(IsInteger("12a4"), false);
}

void TestCommandSubstitution() {
  for (auto [input, expected] :
       std::vector<std::pair<std::string, std::string>>{
           {"", ""},
           {"\n", ""},
           {"\n\n", ""},
           {"one\ntwo\n\n", "one two"},
           {std::string("one\0two", 7), "one"},
           {"one", "one"}}) {
    FormatForCommandSubstitution(&input);
    ASSERT_EQ(input, expected);
  }
}

}  // namespace

int main() {
  BuildSession session;
  TestWordScanner();
  TestBatchedScans();
  TestFilterWords();
  TestHasPrefix();
  TestHasSuffix();
  TestTrimPrefix();
  TestTrimSuffix();
  TestSubstPattern();
  TestNoLineBreak();
  TestHasWord();
  TestNormalizePath();
  TestEscapeShell();
  TestFindEndOfLine();
  TestWordScannerInvalidAccess();
  TestFindEndOfLineInvalidAccess();
  TestConcatDir();
  TestIsInteger();
  TestCommandSubstitution();
  assert(!g_failed);
}
