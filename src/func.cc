// FORK MODIFICATION NOTICE (2026)
// Require the visibility prefix argument before dispatch through call.
// Preserve shell-assignment output and report Make function errors.
// Match Make argument handling, integer comparisons and indirect exports.
// Read simple automatic values in the active recipe or expansion scope.
// Reuse storage across nested calls and borrow immediately consumed text.
// Transfer validated command output into the replay queue.
// Use set membership for large literal filter and filter-out lists.
// Borrow word-function inputs and reuse indexed simple-variable reads.
// Pass exact input revisions to the single-pattern filter.
// Borrow the last argument of filters and substitutions for immediate use.
// Allocate explicit call arguments together and keep blank bindings stable.
// Skip nonmatching words for single-pattern filters.
// Borrow glob results during ordinary direct execution.
// Scan lastword from the end and avoid retaining immediate eval temporaries.
// Share replay metadata with dispatch and allocate call bindings together.
// Share paired built-ins, file writes and diagnostic setup.
// Share immediate shell expansion, captured environments and ordered replay.
// Remove the old compile-time find comparison harness.
// Count typed content observations already captured by file evaluation.
// Keep deferred recipe diagnostics from invalidating Makefile evaluation.
// Give shell functions an isolated Make environment with export recursion
// guards. Retain exported shell environments and consume validated effects once
// on replay. Replay ordered native queries with their original observations and
// values. Own invocation state and publish coherent generations with typed
// freshness. Separate runtime services and preserve scoped resource ownership.
// Emit deferred diagnostics with a fixed POSIX printf format.
// Queue recipe file writes as effects while preserving their empty Make value.
// Track file identities and derived call/foreach bindings for state replay.
// Record exact bounded content for native file reads.
// Changed by the Openmktr fork, maintained by Rihards Paps and
// Haralds Paps.
// Changed pattern substitution, build execution, evaluation, and portability.
// Preserve observable evaluation output when reusing generated graphs.
// Reject recipe-time eval in strict Ninja compatibility mode.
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

#include "func.h"
#include <deque>
#include "incremental_eval.h"
#include "observation.h"
#include "session.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <iterator>
#include <memory>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "command.h"
#include "eval.h"
#include "fact_stats.h"
#include "file_cache.h"
#include "fileutil.h"
#include "find.h"
#include "graph_optimization.h"
#include "loc.h"
#include "log.h"
#include "native_observation.h"
#include "parser.h"
#include "process.h"
#include "stats.h"
#include "stmt.h"
#include "strutil.h"
#include "symtab.h"
#include "var.h"

namespace {

// TODO: This code is very similar to
// NinjaGenerator::TranslateCommand. Factor them out.
void StripShellComment(std::string* cmd) {
  if (cmd->find('#') == std::string::npos)
    return;

  std::string res;
  bool prev_backslash = false;
  // Set space as an initial value so the leading comment will be
  // stripped out.
  char prev_char = ' ';
  char quote = 0;
  bool done = false;
  const char* in = cmd->c_str();
  for (; *in && !done; in++) {
    switch (*in) {
      case '#':
        if (quote == 0 && isspace(prev_char)) {
          while (in[1] && *in != '\n')
            in++;
          break;
        }
        [[fallthrough]];

      case '\'':
      case '"':
      case '`':
        if (quote) {
          if (quote == *in)
            quote = 0;
        } else if (!prev_backslash) {
          quote = *in;
        }
        res += *in;
        break;

      case '\\':
        res += '\\';
        break;

      default:
        res += *in;
    }

    if (*in == '\\') {
      prev_backslash = !prev_backslash;
    } else {
      prev_backslash = false;
    }

    prev_char = *in;
  }
  cmd->swap(res);
}

void PatsubstFunc(const std::vector<Value*>& args,
                  Evaluator* ev,
                  std::string* s) {
  const std::string&& pat_str = args[0]->Eval(ev);
  const std::string&& repl = args[1]->Eval(ev);
  std::string scratch;
  const auto str = args[2]->EvalImmediate(ev, &scratch);
  Pattern(pat_str).SubstituteWords(str, repl, Pattern::Substitution::Patsubst,
                                   s);
}

void StripFunc(const std::vector<Value*>& args, Evaluator* ev, std::string* s) {
  std::string scratch;
  const auto str = args[0]->EvalImmediate(ev, &scratch);
  WordWriter ww(s);
  for (std::string_view tok : WordScanner(str)) {
    ww.Write(tok);
  }
}

void SubstFunc(const std::vector<Value*>& args, Evaluator* ev, std::string* s) {
  const std::string&& pat = args[0]->Eval(ev);
  const std::string&& repl = args[1]->Eval(ev);
  std::string scratch;
  const auto str = args[2]->EvalImmediate(ev, &scratch);
  if (pat.empty()) {
    *s += str;
    *s += repl;
    return;
  }
  size_t index = 0;
  while (index < str.size()) {
    size_t found = str.find(pat, index);
    if (found == std::string::npos)
      break;
    s->append(str.substr(index, found - index));
    s->append(repl);
    index = found + pat.size();
  }
  s->append(str.substr(index));
}

void FindstringFunc(const std::vector<Value*>& args,
                    Evaluator* ev,
                    std::string* s) {
  const std::string&& find = args[0]->Eval(ev);
  std::string scratch;
  const auto in = args[1]->EvalImmediate(ev, &scratch);
  if (in.find(find) != std::string::npos)
    s->append(find);
}

template <bool exclude>
void FilterFunc(const std::vector<Value*>& args,
                Evaluator* ev,
                std::string* s) {
  const std::string&& pat_buf = args[0]->Eval(ev);
  std::string scratch;
  uint64_t revision;
  const auto text = args[1]->EvalImmediate(ev, &scratch, &revision);
  std::vector<Pattern> pats;
  std::deque<std::string> unquoted;
  std::unordered_set<std::string_view> literals;
  const bool large = pat_buf.size() >= 128 && text.size() >= 128;
  for (auto pat : WordScanner(pat_buf)) {
    if (pat.find("\\%") != pat.npos) {
      auto& literal = unquoted.emplace_back();
      const auto wildcard = UnquotePattern(pat, &literal);
      pats.emplace_back(literal, wildcard);
      continue;
    }
    if (pat.size() == pat_buf.size()) {
      if (exclude)
        Pattern(pat).FilterWords(text, s, true);
      else
        ev->FilterSimpleVariable(pat, text, revision, s);
      return;
    }
    if (large && pat.find('%') == std::string_view::npos)
      literals.insert(pat);
    else
      pats.emplace_back(pat);
  }
  WordWriter ww(s);
  for (auto tok : WordScanner(text)) {
    const bool matched =
        (!literals.empty() && literals.count(tok)) ||
        std::any_of(pats.begin(), pats.end(),
                    [&](const Pattern& pat) { return pat.Match(tok); });
    if (matched != exclude)
      ww.Write(tok);
  }
}

void SortFunc(const std::vector<Value*>& args, Evaluator* ev, std::string* s) {
  std::string list;
  args[0]->Eval(ev, &list);
  COLLECT_STATS("func sort time");
  std::vector<std::string_view> toks;
  WordScanner(list).Split(&toks);
  std::sort(toks.begin(), toks.end());
  WordWriter ww(s);
  std::string_view prev;
  for (std::string_view tok : toks) {
    if (prev != tok) {
      ww.Write(tok);
      prev = tok;
    }
  }
}

static int GetNumericValueForFunc(const std::string& buf) {
  errno = 0;
  const auto digits = TrimSpace(buf);
  if (digits.empty())
    return -1;
  char* end;
  const long position = strtol(digits.data(), &end, 10);
  if (errno == ERANGE || position < 0 || end != digits.data() + digits.size())
    return -1;
  // Every valid position beyond the representable word list is a miss.
  return position > INT_MAX ? INT_MAX : static_cast<int>(position);
}

static std::string InvalidNumber(const std::string& value,
                                 bool overflow = false) {
  if (value.empty())
    return "empty value";
  return "'" + value + "'" + (overflow ? " out of range" : "");
}

void WordFunc(const std::vector<Value*>& args, Evaluator* ev, std::string* s) {
  const std::string&& n_str = args[0]->Eval(ev);
  int n = GetNumericValueForFunc(n_str);
  if (n < 0)
    ev->Error("*** invalid first argument to 'word' function: " +
              InvalidNumber(n_str, errno == ERANGE) + ".");
  if (!n)
    ev->Error("*** first argument to 'word' function must be greater than 0.");

  std::string scratch;
  uint64_t revision;
  const auto text = args[1]->EvalImmediate(ev, &scratch, &revision);
  ev->AppendWordRange(text, revision, n, n, s);
}

void WordlistFunc(const std::vector<Value*>& args,
                  Evaluator* ev,
                  std::string* s) {
  const std::string&& s_str = args[0]->Eval(ev);
  int si = GetNumericValueForFunc(s_str);
  if (si <= 0)
    ev->Error("*** invalid first argument to 'wordlist' function: " +
              InvalidNumber(s_str, errno == ERANGE) + ".");
  const std::string&& e_str = args[1]->Eval(ev);
  int ei = GetNumericValueForFunc(e_str);
  if (ei < 0)
    ev->Error("*** invalid second argument to 'wordlist' function: " +
              InvalidNumber(e_str, errno == ERANGE) + ".");

  std::string scratch;
  uint64_t revision;
  const auto text = args[2]->EvalImmediate(ev, &scratch, &revision);
  ev->AppendWordRange(text, revision, si, ei, s);
}

void WordsFunc(const std::vector<Value*>& args, Evaluator* ev, std::string* s) {
  std::string scratch;
  uint64_t revision;
  const auto text = args[0]->EvalImmediate(ev, &scratch, &revision);
  *s += std::to_string(ev->WordCount(text, revision));
}

void FirstwordFunc(const std::vector<Value*>& args,
                   Evaluator* ev,
                   std::string* s) {
  std::string scratch;
  ev->AppendWordRange(args[0]->EvalImmediate(ev, &scratch), 0, 1, 1, s);
}

void LastwordFunc(const std::vector<Value*>& args,
                  Evaluator* ev,
                  std::string* s) {
  std::string scratch;
  s->append(WordScanner(args[0]->EvalImmediate(ev, &scratch)).Last());
}

void JoinFunc(const std::vector<Value*>& args, Evaluator* ev, std::string* s) {
  const std::string&& list1 = args[0]->Eval(ev);
  const std::string&& list2 = args[1]->Eval(ev);
  WordScanner ws1(list1);
  WordScanner ws2(list2);
  WordWriter ww(s);
  WordScanner::Iterator iter1, iter2;
  for (iter1 = ws1.begin(), iter2 = ws2.begin();
       iter1 != ws1.end() && iter2 != ws2.end(); ++iter1, ++iter2) {
    ww.Write(*iter1);
    // Use append to not append extra ' '.
    s->append(*iter2);
  }
  for (; iter1 != ws1.end(); ++iter1)
    ww.Write(*iter1);
  for (; iter2 != ws2.end(); ++iter2)
    ww.Write(*iter2);
}

void WildcardFunc(const std::vector<Value*>& args,
                  Evaluator* ev,
                  std::string* s) {
  std::string expanded;
  std::string_view pat;
  if (args[0]->IsLiteral()) {
    pat = args[0]->GetLiteralValueUnsafe();
  } else {
    args[0]->Eval(ev, &expanded);
    pat = expanded;
  }
  COLLECT_STATS("func wildcard time");
  // Note GNU make does not delay the execution of $(wildcard) so we
  // do not need to check avoid_io here.
  WordWriter ww(s);
  for (std::string_view tok : WordScanner(pat)) {
    // Only Ninja regeneration consumes the native query log. Glob itself
    // still records filesystem observations for direct execution.
    if (!g_flags.generate_ninja && !ev->incremental_evaluator()->Observing() &&
        !HasValidatedEvaluationPrefix()) {
      for (const auto& file : Glob(tok))
        ww.Write(file);
      continue;
    }
    std::vector<std::string> files;
    std::string packed;
    if (ReuseValidatedQuery(CommandOp::GLOB, std::string(tok), &packed)) {
      std::string_view entries(packed);
      while (!entries.empty()) {
        files.emplace_back();
        if (!ConsumeGraphString(&entries, &files.back()))
          ERROR("invalid validated wildcard result");
      }
      ObservationRecord observation{ObservationKind::Glob, {std::string(tok)}};
      observation.fields.insert(observation.fields.end(), files.begin(),
                                files.end());
      ObservationLog::Record(std::move(observation));
    } else {
      files = Glob(tok);
    }
    RecordNativeGlob(ev, std::string(tok), files);
    if (ev->incremental_evaluator()->Observing()) {
      ObservationRecord observation{ObservationKind::Glob, {std::string(tok)}};
      observation.fields.insert(observation.fields.end(), files.begin(),
                                files.end());
      ev->incremental_evaluator()->Observe(observation.Encode());
    }
    for (const std::string& file : files) {
      ww.Write(file);
    }
  }
}

void DirFunc(const std::vector<Value*>& args, Evaluator* ev, std::string* s) {
  std::string scratch;
  const auto text = args[0]->EvalImmediate(ev, &scratch);
  WordWriter ww(s);
  for (std::string_view tok : WordScanner(text)) {
    ww.Write(Dirname(tok));
    s->push_back('/');
  }
}

void NotdirFunc(const std::vector<Value*>& args,
                Evaluator* ev,
                std::string* s) {
  std::string scratch;
  const auto text = args[0]->EvalImmediate(ev, &scratch);
  WordWriter ww(s);
  for (std::string_view tok : WordScanner(text)) {
    if (tok == "/") {
      ww.Write(std::string_view(""));
    } else {
      ww.Write(Basename(tok));
    }
  }
}

void SuffixFunc(const std::vector<Value*>& args,
                Evaluator* ev,
                std::string* s) {
  std::string scratch;
  const auto text = args[0]->EvalImmediate(ev, &scratch);
  WordWriter ww(s);
  for (std::string_view tok : WordScanner(text)) {
    std::string_view suf = GetExt(tok);
    if (!suf.empty())
      ww.Write(suf);
  }
}

void BasenameFunc(const std::vector<Value*>& args,
                  Evaluator* ev,
                  std::string* s) {
  std::string scratch;
  const auto text = args[0]->EvalImmediate(ev, &scratch);
  WordWriter ww(s);
  for (std::string_view tok : WordScanner(text)) {
    ww.Write(StripExt(tok));
  }
}

template <bool prefix>
void AffixFunc(const std::vector<Value*>& args, Evaluator* ev, std::string* s) {
  const std::string affix = args[0]->Eval(ev);
  std::string scratch;
  const auto text = args[1]->EvalImmediate(ev, &scratch);
  WordWriter ww(s);
  for (auto word : WordScanner(text)) {
    ww.Write(prefix ? std::string_view(affix) : word);
    s->append(prefix ? word : std::string_view(affix));
  }
}

void RealpathFunc(const std::vector<Value*>& args,
                  Evaluator* ev,
                  std::string* s) {
  const std::string&& text = args[0]->Eval(ev);
  if (ev->avoid_io()) {
    *s += "$(";
    *s += GetExecutablePath();
    *s += " --realpath ";
    *s += text;
    *s += " 2> /dev/null)";
    return;
  }

  WordWriter ww(s);
  std::string path;
  for (std::string_view tok : WordScanner(text)) {
    path.assign(tok);
    std::string result;
    if (!ReuseValidatedQuery(CommandOp::REALPATH, path, &result)) {
      char buf[PATH_MAX];
      if (realpath(path.c_str(), buf))
        result = buf;
    }
    RecordNativeRealpath(ev, path, result);
    if (!result.empty())
      ww.Write(result);
  }
}

void AbspathFunc(const std::vector<Value*>& args,
                 Evaluator* ev,
                 std::string* s) {
  const std::string&& text = args[0]->Eval(ev);
  WordWriter ww(s);
  std::string buf;
  for (std::string_view tok : WordScanner(text)) {
    AbsPath(tok, &buf);
    ww.Write(buf);
  }
}

void IfFunc(const std::vector<Value*>& args, Evaluator* ev, std::string* s) {
  std::string scratch;
  if (args[0]->EvalImmediate(ev, &scratch).empty()) {
    if (args.size() > 2)
      args[2]->Eval(ev, s);
  } else {
    args[1]->Eval(ev, s);
  }
}

void AndFunc(const std::vector<Value*>& args, Evaluator* ev, std::string* s) {
  std::string cond;
  for (Value* a : args) {
    cond = a->Eval(ev);
    if (cond.empty())
      return;
  }
  if (!cond.empty()) {
    *s += cond;
  }
}

void OrFunc(const std::vector<Value*>& args, Evaluator* ev, std::string* s) {
  for (Value* a : args) {
    const std::string&& cond = a->Eval(ev);
    if (!cond.empty()) {
      *s += cond;
      return;
    }
  }
}

void ValueFunc(const std::vector<Value*>& args, Evaluator* ev, std::string* s) {
  const std::string&& var_name = args[0]->Eval(ev);
  Var* var = ev->LookupVar(Intern(var_name));
  // The single-character automatic variables are computed on demand.
  // Their D/F variants are recursive, so value returns their definition.
  if (var->IsRecipeAutomatic() && var_name.size() == 1)
    var->Eval(ev, s);
  else
    s->append(var->String());
}

void EvalFunc(const std::vector<Value*>& args, Evaluator* ev, std::string*) {
  if (g_flags.strict_compat && g_flags.generate_ninja &&
      ev->IsEvaluatingCommand())
    ev->Error(
        "--strict-compat: $(eval) in a recipe changes Make state at "
        "execution time; Ninja expands recipes during conversion. "
        "Use direct mode or move the eval outside the recipe.");
  ev->CheckStack();
  std::string text;
  args[0]->Eval(ev, &text);
  if (ev->avoid_io()) {
    KATI_WARN_LOC(ev->loc(),
                  "*warning*: $(eval) in a recipe is not recommended: %s",
                  text.c_str());
  }
  if (TryEvalLiteralAssignment(ev, text))
    return;

  // Keep backing text alive for the invocation: expression nodes borrow views.
  struct EvalText {
    std::deque<std::string> buffers;
  };
  auto& buffers = SessionService<EvalText>().buffers;
  buffers.push_back(std::move(text));
  std::vector<Stmt*> stmts;
  Parse(buffers.back(), ev->loc(), &stmts);
  for (Stmt* stmt : stmts)
    stmt->Eval(ev);
}

// A hack for Android build. We need to evaluate things like $((3+4))
// when we emit ninja file, because the result of such expressions
// will be passed to other make functions.
// TODO: Maybe we should introduce a helper binary which evaluate
// make expressions at ninja-time.
static bool HasNoIoInShellScript(const std::string& cmd) {
  if (cmd.empty())
    return true;
  if (HasPrefix(cmd, "echo $((") && cmd[cmd.size() - 1] == ')')
    return true;
  return false;
}

struct CommandResults {
  std::vector<CommandResult*> values;
};
#define g_command_results (SessionService<CommandResults>().values)

void RecordEvaluationBarrier(Evaluator* ev, const std::string& command) {
  ResetValidatedShellResults();
  CommandResult* result = new CommandResult();
  result->op = CommandOp::EVAL_BARRIER;
  result->cmd = command;
  result->loc = ev->loc();
  g_command_results.push_back(result);
}

struct ValidatedShellResult {
  std::string key;
  std::string result;
  int status = 0;
  std::string native_packet;
};
struct ValidatedShellResults {
  std::vector<ValidatedShellResult> effects;
  size_t cursor = 0;
};

std::string ShellResultKey(const std::string& shell,
                           const std::string& shellflag,
                           const std::string& command,
                           const std::vector<std::string>& environment,
                           const std::vector<std::string>& unsets) {
  std::string key;
  AppendGraphString("shell", &key);
  AppendGraphString(shell, &key);
  AppendGraphString(shellflag, &key);
  AppendGraphString(command, &key);
  for (const auto* entries : {&environment, &unsets}) {
    std::string fields;
    for (const std::string& entry : *entries)
      AppendGraphString(entry, &fields);
    AppendGraphString(fields, &key);
  }
  return key;
}

std::string FileEffectKey(CommandOp op,
                          const std::string& filename,
                          const std::string& text) {
  std::string key;
  AppendGraphString("file", &key);
  AppendGraphString(std::to_string(static_cast<int>(op)), &key);
  AppendGraphString(filename, &key);
  AppendGraphString(text, &key);
  return key;
}

std::string QueryKey(CommandOp op, const std::string& input) {
  std::string key;
  if (op == CommandOp::READ_MISSING)
    op = CommandOp::READ;
  AppendGraphString("query", &key);
  AppendGraphString(std::to_string(static_cast<int>(op)), &key);
  AppendGraphString(input, &key);
  return key;
}

// Build keys only when regeneration supplied a validated prefix. A mismatch
// invalidates its entire tail, including other kinds of effects.
template <class Key>
ValidatedShellResult* TakeValidatedEffect(Key key) {
  auto& cache = SessionService<ValidatedShellResults>();
  if (cache.cursor >= cache.effects.size())
    return nullptr;
  if (cache.effects[cache.cursor].key != key()) {
    ResetValidatedShellResults();
    return nullptr;
  }
  return &cache.effects[cache.cursor++];
}

bool ReuseValidatedFileEffect(CommandOp op,
                              const std::string& filename,
                              const std::string& text) {
  return TakeValidatedEffect([&] { return FileEffectKey(op, filename, text); });
}

bool ShouldStoreCommandResult(std::string_view cmd) {
  // We really just want to ignore this one, or remove BUILD_DATETIME from
  // Android completely
  if (cmd == "date +%s")
    return false;

  Pattern pat(g_flags.ignore_dirty_pattern ? g_flags.ignore_dirty_pattern : "");
  Pattern nopat(
      g_flags.no_ignore_dirty_pattern ? g_flags.no_ignore_dirty_pattern : "");
  for (std::string_view tok : WordScanner(cmd)) {
    if (pat.Match(tok) && !nopat.Match(tok)) {
      return false;
    }
  }

  return true;
}

void ObserveNativeFind(Evaluator* ev,
                       const std::string& shell,
                       const std::string& shellflag,
                       const std::string& command,
                       const std::string& packet) {
  if (packet.empty())
    return;
  ObservationLog::Record(
      {ObservationKind::NativeFind, {shell, shellflag, command, packet}});
  std::string record;
  AppendGraphString("find", &record);
  AppendGraphString(shell, &record);
  AppendGraphString(shellflag, &record);
  AppendGraphString(command, &record);
  AppendGraphString(packet, &record);
  ev->incremental_evaluator()->Observe(std::move(record));
}

int RunShell(Evaluator* ev,
             CommandResult& cr,
             bool tracked,
             std::string* packet,
             bool assignment) {
  if (!tracked) {
    RecordEvaluationBarrier(ev, cr.cmd);
  } else if (packet) {
    if (auto* saved = TakeValidatedEffect([&] {
          return ShellResultKey(cr.shell, cr.shellflag, cr.cmd, cr.environment,
                                cr.unset_environment);
        })) {
      cr.result = std::move(saved->result);
      if (!saved->native_packet.empty()) {
        *packet = std::move(saved->native_packet);
        std::string checked;
        if (!DecodeNativeFind(cr.cmd, *packet, &checked, &cr.find) ||
            checked != cr.result)
          ERROR("invalid validated native find result");
      } else {
        ev->incremental_evaluator()->Effect();
        InvalidateEvaluationFilesystemQueries();
      }
      return saved->status;
    }
  }

  if (auto* emulator = FindEmulator::Get()) {
    cr.find = std::make_unique<FindCommand>();
    if (cr.find->Parse(cr.cmd)) {
      if (packet && (ev->incremental_evaluator()->Observing() ||
                     ObservationLog::Active())) {
        if (QueryNativeFind(cr.cmd, packet) &&
            DecodeNativeFind(cr.cmd, *packet, &cr.result, &cr.find))
          return 0;
        packet->clear();
        ev->incremental_evaluator()->Effect();
        emulator->InvalidateCache();
      }
      if (emulator->HandleFind(cr.cmd, *cr.find, ev->loc(), &cr.result))
        return 0;
    }
    cr.find.reset();
  }

  COLLECT_STATS_WITH_SLOW_REPORT("func shell time", cr.cmd.c_str());
  ev->incremental_evaluator()->Effect();
  int status = RunCommand(cr.shell, cr.shellflag, cr.cmd, RedirectStderr::NONE,
                          &cr.result, true, {}, -1, &cr.environment,
                          &cr.unset_environment);
  InvalidateEvaluationFilesystemQueries();
  if (assignment) {
    const auto nul = cr.result.find('\0');
    if (nul != cr.result.npos)
      cr.result.resize(nul);
    if (!cr.result.empty() && cr.result.back() == '\n')
      cr.result.pop_back();
    std::replace(cr.result.begin(), cr.result.end(), '\n', ' ');
  } else {
    FormatForCommandSubstitution(&cr.result);
  }
  return WIFEXITED(status)     ? WEXITSTATUS(status)
         : WIFSIGNALED(status) ? 128 + WTERMSIG(status)
                               : 1;
}

template <bool rerun, bool assignment = false>
void ShellFunc(const std::vector<Value*>& args, Evaluator* ev, std::string* s) {
  CommandResult cr;
  cr.cmd = args[0]->Eval(ev);
  if (ev->avoid_io() && !HasNoIoInShellScript(cr.cmd)) {
    if (!rerun) {
      ERROR_LOC(ev->loc(),
                "KATI_shell_no_rerun provides no benefit over regular $(shell) "
                "inside of a rule.");
      return;
    }
    if (TrimSpace(cr.cmd) == "cat /dev/null")
      return;
    // Only a top-level recipe token can be deferred. Nested results can
    // determine the surrounding variable name or function arguments.
    if (ev->eval_depth() == 0) {
      ev->incremental_evaluator()->Effect();
      StripShellComment(&cr.cmd);
      *s += "$(";
      *s += cr.cmd;
      *s += ")";
      return;
    }
  }

  cr.shell = ev->GetShell();
  cr.shellflag = ev->GetShellFlag();
  LOG("ShellFunc: %s", cr.cmd.c_str());
  const bool tracked = rerun && ShouldStoreCommandResult(cr.cmd);
  // Nested environment effects must precede reuse of this command, even
  // when find is emulated or the result is already known.
  {
    ObservationLog observations;
    ev->ShellEnvironment(&cr.environment, &cr.unset_environment);
    if (tracked) {
      auto* record = &cr.environment_observations;
      AppendGraphString("shell-environment-observations-v1", record);
      AppendGraphString(observations.valid() ? "1" : "0", record);
      if (observations.valid())
        for (const auto& observation : observations.records())
          AppendGraphString(observation.Encode(), record);
    }
  }
  std::string packet;
  cr.status = RunShell(ev, cr, tracked,
                       rerun && !assignment ? &packet : nullptr, assignment);
  ObserveNativeFind(ev, cr.shell, cr.shellflag, cr.cmd, packet);
  *s += cr.result;
  ShellStatusVar::SetValue(cr.status);
  if (tracked) {
    cr.op = cr.find ? CommandOp::FIND : CommandOp::SHELL;
    cr.loc = ev->loc();
    g_command_results.push_back(new CommandResult(std::move(cr)));
  }
}

Var* DiagnosticBinding(Evaluator* ev, Symbol sym) {
  Var* v = ev->PeekVar(sym);
  if (!v->IsDefined()) {
    v = new SimpleVar(VarOrigin::FILE, ev->CurrentFrame(), ev->loc());
    sym.SetGlobalVar(v, false, nullptr);
  }
  return v;
}

void VarVisibilityFunc(const std::vector<Value*>& args,
                       Evaluator* ev,
                       std::string*) {
  std::string arg = args[0]->Eval(ev);
  std::vector<std::string> prefixes;

  std::stringstream ss(args[1]->Eval(ev));
  std::string prefix;
  while (ss >> prefix) {
    if (HasPrefix(prefix, "/")) {
      ERROR_LOC(ev->loc(), "Visibility prefix should not start with /");
    }
    if (HasPrefix(prefix, "../")) {
      ERROR_LOC(ev->loc(), "Visibility prefix should not start with ../");
    }

    std::string normalizedPrefix = prefix;
    NormalizePath(&normalizedPrefix);
    if (prefix != normalizedPrefix) {
      ERROR_LOC(ev->loc(),
                "Visibility prefix %s is not normalized. Normalized prefix: %s",
                prefix.c_str(), normalizedPrefix.c_str());
    }

    // one visibility prefix cannot be the prefix of another visibility prefix
    for (std::vector<std::string>::iterator it = prefixes.begin();
         it != prefixes.end(); ++it) {
      if (HasPathPrefix(*it, prefix)) {
        ERROR_LOC(ev->loc(),
                  "Visibility prefix %s is the prefix of another visibility "
                  "prefix %s",
                  prefix.c_str(), it->c_str());
      } else if (HasPathPrefix(prefix, *it)) {
        ERROR_LOC(ev->loc(),
                  "Visibility prefix %s is the prefix of another visibility "
                  "prefix %s",
                  it->c_str(), prefix.c_str());
      }
    }

    prefixes.push_back(prefix);
  }

  Symbol sym = Intern(arg);
  DiagnosticBinding(ev, sym)->SetVisibilityPrefix(prefixes, sym.c_str());
}

void CallFunc(const std::vector<Value*>& args, Evaluator* ev, std::string* s) {
  // The symbol table preallocates every one-byte name at its byte index.
  // Retain the original sequence of intern events when observers need it.
  if (!ev->CanSummarizePreparedOperations()) {
    for (char c = '0'; c <= '9'; ++c)
      Intern(std::string_view(&c, 1));
  }

  ev->CheckStack();
  std::string scratch;
  if (args.empty())
    return;
  Symbol func_sym = Intern(TrimSpace(args[0]->EvalImmediate(ev, &scratch)));
  if (const auto* builtin = GetFuncInfo(func_sym.str())) {
    // call evaluates the arguments once in the caller's scope, even for
    // a built-in that normally evaluates its arguments lazily.
    std::vector<Value*> parameters;
    for (size_t i = 1; i < args.size(); ++i)
      parameters.push_back(Value::NewLiteral(Intern(args[i]->Eval(ev)).str()));
    if (parameters.size() < static_cast<size_t>(builtin->min_arity))
      ev->Error(
          StringPrintf("*** insufficient arguments for %s", builtin->name));
    if (builtin->arity &&
        parameters.size() > static_cast<size_t>(builtin->arity))
      parameters.resize(builtin->arity);
    if (builtin->replay == FuncInfo::Replay::Barrier)
      ev->incremental_evaluator()->Effect();
    builtin->func(parameters, ev, s);
    if (builtin->replay == FuncInfo::Replay::Barrier)
      InvalidateFileObservations();
    return;
  }
  Var* func = ev->LookupVar(func_sym);
  func->Used(ev, func_sym);
  if (!func->IsDefined()) {
    ev->incremental_evaluator()->Effect();
    KATI_WARN_LOC(ev->loc(), "*warning*: undefined user function: %s",
                  func_sym.c_str());
  }
  // Keep the arguments with the session's global bindings. End insertion
  // into a deque preserves installed addresses even across recursive calls.
  struct Argument {
    explicit Argument(std::string text)
        : value(std::move(text), VarOrigin::AUTOMATIC, nullptr, Loc()) {}
    SimpleVar value;
    std::optional<EvaluationLocalBinding> local;
    std::optional<ScopedGlobalVar> global;
  };
  struct CallScope {
    std::deque<Argument>& stack = SessionService<std::deque<Argument>>();
    const size_t base = stack.size();
    ~CallScope() {
      while (stack.size() > base)
        stack.pop_back();
    }
  } scope;
  // Evaluate every argument in the caller's scope before installing any.
  for (size_t i = 1; i < args.size(); ++i)
    scope.stack.emplace_back(args[i]->Eval(ev));

  // $(0) names the function being called. Forwarding wrappers use it to
  // select another function, and nested calls must restore the outer name.
  SimpleVar called_name(func_sym.str(), VarOrigin::AUTOMATIC, nullptr, Loc());
  EvaluationLocalBinding local_name(ev, "0", &called_name);
  ScopedGlobalVar zero(Symbol::Builtin('0'), &called_name);
  for (size_t i = 1;; i++) {
    const Symbol name =
        i < 10 ? Symbol::Builtin('0' + i) : Intern(std::to_string(i));
    if (i >= args.size()) {
      // Blank trailing arguments of an outer call.
      Var* v = ev->LookupVar(name);
      if (!v->IsDefined() || v->Origin() != VarOrigin::AUTOMATIC)
        break;
      scope.stack.emplace_back("");
    }
    Argument& arg = scope.stack[scope.base + i - 1];
    arg.local.emplace(ev, name.str(), &arg.value);
    arg.global.emplace(name, &arg.value);
  }

  ev->DecrementEvalDepth();

  {
    ScopedFrame frame(ev->Enter(FrameType::CALL, func_sym.str(), ev->loc()));
    func->Eval(ev, s);
  }

  ev->IncrementEvalDepth();
}

void ForeachFunc(const std::vector<Value*>& args,
                 Evaluator* ev,
                 std::string* s) {
  const bool custom_separator = args.size() == 4;
  const std::string varname(TrimSpace(args[0]->Eval(ev)));
  const std::string separator = custom_separator ? args[1]->Eval(ev) : " ";
  const std::string list = args[args.size() - 2]->Eval(ev);
  ev->DecrementEvalDepth();
  WordWriter ww(s);
  Symbol name;
  for (auto tok : WordScanner(list)) {
    SimpleVar v(std::string(tok), VarOrigin::AUTOMATIC, nullptr, Loc());
    // Only ordinary foreach participates in incremental local binding replay.
    std::optional<EvaluationLocalBinding> binding;
    if (!custom_separator)
      binding.emplace(ev, varname, &v);
    // A traced expansion records each intern. Otherwise the name remains
    // fixed for the loop, and an empty list should never intern it.
    if (!name.IsValid() || !ev->CanSummarizePreparedOperations())
      name = Intern(varname);
    ScopedGlobalVar sv(name, &v);
    ww.MaybeAddSeparator(separator);
    args.back()->Eval(ev, s);
  }
  ev->IncrementEvalDepth();
}

void LetFunc(const std::vector<Value*>& args, Evaluator* ev, std::string* s) {
  // GNU make expands the variable list and the value list before binding
  // anything.  The final text is deliberately evaluated afterwards, while
  // the bindings are in scope.  Use the evaluator's current scope when one
  // exists so target-specific variables remain lexically isolated; top-level
  // evaluation falls back to the same global scope used by foreach.
  const std::string&& names = args[0]->Eval(ev);
  const std::string&& values = args[1]->Eval(ev);
  std::vector<Symbol> symbols;
  for (std::string_view name : WordScanner(names))
    symbols.push_back(Intern(name));

  std::vector<std::unique_ptr<SimpleVar>> vars;
  std::vector<std::unique_ptr<ScopedVar>> scoped;
  std::vector<std::unique_ptr<ScopedGlobalVar>> global;
  WordScanner value_words(values);
  auto value_it = value_words.begin();
  auto value_end = value_words.end();
  for (size_t i = 0; i < symbols.size(); ++i) {
    std::string value;
    if (value_it != value_end) {
      if (i + 1 == symbols.size()) {
        // Preserve every byte of the remaining list, including trailing
        // whitespace after the last word.
        value = values.substr((*value_it).data() - values.data());
      } else {
        value.assign(*value_it);
        ++value_it;
      }
    }
    vars.emplace_back(std::make_unique<SimpleVar>(
        std::move(value), VarOrigin::AUTOMATIC, nullptr, Loc()));
    if (ev->current_scope()) {
      scoped.emplace_back(std::make_unique<ScopedVar>(
          ev->current_scope(), symbols[i], vars.back().get()));
    } else {
      global.emplace_back(
          std::make_unique<ScopedGlobalVar>(symbols[i], vars.back().get()));
    }
  }
  args[2]->Eval(ev, s);
}

void IntcmpFunc(const std::vector<Value*>& args,
                Evaluator* ev,
                std::string* s) {
  const std::string&& lhs_string = args[0]->Eval(ev);
  const std::string&& rhs_string = args[1]->Eval(ev);
  auto number = [&](const std::string& raw, const char* position) {
    std::string_view value(raw);
    value = TrimSpace(value);
    bool negative = !value.empty() && value.front() == '-';
    if (negative || (!value.empty() && value.front() == '+'))
      value.remove_prefix(1);
    if (value.empty() || value.find_first_not_of("0123456789") != value.npos)
      ev->Error(
          StringPrintf("*** non-numeric %s argument to 'intcmp' function: %s.",
                       position, InvalidNumber(raw).c_str()));
    while (value.size() > 1 && value.front() == '0')
      value.remove_prefix(1);
    return std::make_pair(negative && value != "0", value);
  };
  const auto [a_neg, a] = number(lhs_string, "first");
  const auto [b_neg, b] = number(rhs_string, "second");
  const bool equal = a_neg == b_neg && a == b;
  const bool smaller = a.size() == b.size() ? a < b : a.size() < b.size();
  const bool less = a_neg != b_neg ? a_neg : a_neg != smaller;
  if (equal && args.size() == 2) {
    if (a_neg)
      s->push_back('-');
    s->append(a);
    return;
  }
  size_t branch = equal ? 3 : less ? 2 : args.size() == 4 ? 3 : 4;
  if (branch < args.size())
    args[branch]->Eval(ev, s);
}

void OriginFunc(const std::vector<Value*>& args,
                Evaluator* ev,
                std::string* s) {
  const std::string&& var_name = args[0]->Eval(ev);
  Var* var = ev->LookupVar(Intern(var_name));
  *s += GetOriginStr(var->IsRecipeAutomatic() ? VarOrigin::AUTOMATIC
                                              : var->Origin());
}

void FlavorFunc(const std::vector<Value*>& args,
                Evaluator* ev,
                std::string* s) {
  const std::string&& var_name = args[0]->Eval(ev);
  Var* var = ev->LookupVar(Intern(var_name));
  *s += var->Flavor();
}

static std::string QuoteDiagnostic(std::string_view value) {
  std::string quoted = "'";
  for (char c : value)
    quoted += c == '\n' ? "' '" : c == '\'' ? "'\\''" : std::string(1, c);
  return quoted + "'";
}

void InfoFunc(const std::vector<Value*>& args, Evaluator* ev, std::string*) {
  if (!ev->avoid_io())
    MakefileCacheManager::Get().RequireEvaluation();
  const std::string&& a = args[0]->Eval(ev);
  if (ev->avoid_io()) {
    ev->add_delayed_output_command("printf '%s\\n' " + QuoteDiagnostic(a));
    return;
  }
  if (auto* messages = ev->PrerequisiteMessages()) {
    messages->append(a).push_back('\n');
    return;
  }
  printf("%s\n", a.c_str());
  fflush(stdout);
}

void WarningFunc(const std::vector<Value*>& args, Evaluator* ev, std::string*) {
  if (!ev->avoid_io())
    MakefileCacheManager::Get().RequireEvaluation();
  const std::string&& a = args[0]->Eval(ev);
  if (ev->avoid_io()) {
    ev->add_delayed_output_command(
        "printf '%s\\n' " +
        QuoteDiagnostic(StringPrintf("%s:%d: %s", LOCF(ev->loc()), a.c_str())) +
        " >&2");
    return;
  }
  WARN_LOC(ev->loc(), "%s", a.c_str());
}

void ErrorFunc(const std::vector<Value*>& args, Evaluator* ev, std::string*) {
  const std::string&& a = args[0]->Eval(ev);
  if (ev->avoid_io()) {
    ev->add_delayed_output_command(
        "printf '%s\\n' " +
        QuoteDiagnostic(
            StringPrintf("%s:%d: *** %s.", LOCF(ev->loc()), a.c_str())) +
        " >&2; false");
    return;
  }
  ev->Error(StringPrintf("*** %s.", a.c_str()));
}

void ObserveNativeFile(Evaluator* ev,
                       const std::string& filename,
                       const std::string& expected,
                       const std::string* content = nullptr) {
  auto* incremental = ev->incremental_evaluator();
  if (!ObservationLog::Recording() && !incremental->Observing())
    return;
  struct stat st;
  const bool present = stat(filename.c_str(), &st) == 0;
  const bool current =
      present ? S_ISREG(st.st_mode) && expected == GetFileIdentityFromStat(st)
              : errno == ENOENT && expected == "missing";
  ObservationRecord observation{ObservationKind::File, {filename, expected}};
  if (content && current &&
      (!present ||
       static_cast<uint64_t>(st.st_size) <= kObservedContentLimit)) {
    auto context = ObservationResolutionContext(filename);
    if (!context.empty()) {
      observation = {ObservationKind::Content,
                     {filename, std::move(context),
                      present ? "regular" : "missing", *content}};
      RecordStatCounter("capsule.content.captured_reads");
    }
  }
  if (content && FactCensusEnabled()) {
    if (observation.kind == ObservationKind::Content)
      RecordFactObservation(observation, current);
    else
      RecordFactObservationInContext(ObservationKind::Content, {}, {}, current);
  }
  ObservationLog::Record(observation);
  if (!incremental->Observing())
    return;
  if (!current) {
    incremental->Effect();
    return;
  }
  incremental->Observe(observation.Encode());
}

static void FileReadFunc_(Evaluator* ev,
                          const std::string& filename,
                          std::string* s,
                          bool rerun) {
  const bool tracked = rerun && ShouldStoreCommandResult(filename);
  if (tracked)
    MakefileCacheManager::Get().AddExtraFileDep(filename);
  std::string record, identity, out;
  if (tracked && ReuseValidatedQuery(CommandOp::READ, filename, &record)) {
    std::string_view fields(record);
    std::string version;
    if (!ConsumeGraphString(&fields, &version) || version != "file-read-v1" ||
        !ConsumeGraphString(&fields, &identity) ||
        !ConsumeGraphString(&fields, &out) || !fields.empty())
      ERROR("invalid validated file read");
  } else {
    if (!tracked)
      RecordEvaluationBarrier(ev, filename);
    int fd = open(filename.c_str(), O_RDONLY);
    if (fd < 0) {
      if (errno != ENOENT)
        ev->Error("*** open failed.");
      identity = "missing";
    } else {
      struct stat st;
      if (fstat(fd, &st) < 0)
        ev->Error("*** fstat failed.");
      identity = GetFileIdentityFromStat(st);
      size_t len = st.st_size;
      out.resize(len);
      ssize_t r = HANDLE_EINTR(read(fd, out.data(), len));
      if (r != static_cast<ssize_t>(len))
        ev->Error("*** read failed.");
      if (close(fd) < 0)
        ev->Error("*** close failed.");
      if (!out.empty() && out.back() == '\n')
        out.pop_back();
    }
    for (const auto& field : {std::string("file-read-v1"), identity, out})
      AppendGraphString(field, &record);
  }

  if (rerun)
    ObserveNativeFile(ev, filename, identity, tracked ? &out : nullptr);

  if (tracked) {
    CommandResult* cr = new CommandResult();
    cr->op = identity == "missing" ? CommandOp::READ_MISSING : CommandOp::READ;
    cr->cmd = filename;
    cr->result = std::move(record);
    cr->loc = ev->loc();
    g_command_results.push_back(cr);
  }
  *s += out;
}

static void FileWriteFunc_(Evaluator* ev,
                           const std::string& filename,
                           bool append,
                           std::string text,
                           bool rerun) {
  ScopedFilesystemEffect effect;
  const CommandOp op = append ? CommandOp::APPEND : CommandOp::WRITE;
  const bool tracked = rerun && ShouldStoreCommandResult(filename);
  if (!tracked)
    RecordEvaluationBarrier(ev, filename);
  if (!tracked || !ReuseValidatedFileEffect(op, filename, text)) {
    FILE* f = fopen(filename.c_str(), append ? "ab" : "wb");
    if (f == NULL) {
      ev->Error(
          StringPrintf("*** open: %s: %s.", filename.c_str(), strerror(errno)));
    }

    if (!text.empty() &&
        fwrite(text.data(), 1, text.size(), f) != text.size()) {
      ev->Error("*** fwrite failed.");
    }

    if (fclose(f) != 0) {
      ev->Error("*** fclose failed.");
    }
  }

  InvalidateEvaluationFilesystemQueries();

  if (tracked) {
    CommandResult* cr = new CommandResult();
    cr->op = op;
    cr->cmd = filename;
    cr->result = text;
    cr->loc = ev->loc();
    g_command_results.push_back(cr);
  }
}

void FileFunc_(const std::vector<Value*>& args,
               Evaluator* ev,
               std::string* s,
               bool rerun) {
  std::string arg = args[0]->Eval(ev);
  std::string_view filename = TrimSpace(arg);

  if (filename.size() <= 1) {
    ev->Error("*** file: missing filename.");
  }

  if (filename[0] == '<') {
    filename = TrimLeftSpace(filename.substr(1));
    if (!filename.size()) {
      ev->Error("*** file: missing filename.");
    }
    if (args.size() > 1) {
      ev->Error("*** file: too many arguments.");
    }

    if (ev->avoid_io()) {
      std::string filename_str(filename);
      if (rerun)
        ObserveNativeFile(ev, filename_str, GetFileIdentity(filename_str));

      if (rerun && ShouldStoreCommandResult(filename_str)) {
        MakefileCacheManager::Get().AddExtraFileDep(filename_str);
        CommandResult* cr = new CommandResult();
        cr->op =
            Exists(filename_str) ? CommandOp::READ : CommandOp::READ_MISSING;
        cr->cmd = filename_str;
        AppendGraphString("file-observation-v1", &cr->result);
        AppendGraphString(GetFileIdentity(filename_str), &cr->result);
        cr->loc = ev->loc();
        g_command_results.push_back(cr);
      }

      std::string executable = GetExecutablePath();
      EscapeShell(&executable);
      EscapeShell(&filename_str);

      *s += "$(";
      *s += executable;
      *s += " --file-read ";
      *s += filename_str;
      *s += ")";
      return;
    }

    FileReadFunc_(ev, std::string(filename), s, rerun);
  } else if (filename[0] == '>') {
    ev->incremental_evaluator()->Effect();
    const bool append = filename[1] == '>';
    filename = TrimLeftSpace(filename.substr(append ? 2 : 1));
    if (filename.empty())
      ev->Error("*** file: missing filename.");

    std::string text;
    if (args.size() > 1) {
      text = args[1]->Eval(ev);
      if (text.empty() || text.back() != '\n')
        text.push_back('\n');
    }

    if (ev->avoid_io()) {
      // Defer recipe-time writes until Ninja runs the edge.
      std::string escaped_filename(filename);
      std::string escaped_text;
      for (char c : text) {
        if (c == '\\') {
          escaped_text += "\\\\";
        } else if (c == '\n') {
          escaped_text += "\\n";
        } else {
          escaped_text += c;
        }
      }
      EscapeShell(&escaped_filename);
      EscapeShell(&escaped_text);
      std::string command = "printf '%b' \"" + escaped_text + "\" ";
      command += append ? ">> \"" : "> \"";
      command += escaped_filename + "\"";
      ev->add_delayed_output_command(command);
      return;
    }

    FileWriteFunc_(ev, std::string(filename), append, text, rerun);
  } else {
    ev->Error(StringPrintf("*** file: invalid file operation: %s.  Stop.",
                           std::string(filename).c_str()));
  }
}

void FileFunc(const std::vector<Value*>& args, Evaluator* ev, std::string* s) {
  FileFunc_(args, ev, s, true);
}

void FileFuncNoRerun(const std::vector<Value*>& args,
                     Evaluator* ev,
                     std::string* s) {
  FileFunc_(args, ev, s, false);
}

template <bool obsolete>
void DiagnosticVarFunc(const std::vector<Value*>& args,
                       Evaluator* ev,
                       std::string*) {
  const char* function = obsolete ? "KATI_obsolete_var" : "KATI_deprecated_var";
  const auto vars = args[0]->Eval(ev);
  const std::string msg = args.size() == 2 ? ". " + args[1]->Eval(ev) : "";
  if (ev->avoid_io())
    ev->Error(
        StringPrintf("*** $(%s ...) is not supported in rules.", function));
  for (auto var : WordScanner(vars)) {
    Symbol sym = Intern(var);
    Var* v = DiagnosticBinding(ev, sym);
    if (v->Deprecated() || v->Obsolete()) {
      ev->Error(StringPrintf(
          "*** Cannot call %s on already %s variable: %s.", function,
          v->Deprecated() ? "deprecated" : "obsolete", sym.c_str()));
    }
    if (obsolete)
      v->SetObsolete(msg);
    else
      v->SetDeprecated(msg);
  }
}

template <bool obsolete>
void DiagnosticExportFunc(const std::vector<Value*>& args,
                          Evaluator* ev,
                          std::string*) {
  std::string msg = ". " + args[0]->Eval(ev);
  if (ev->avoid_io())
    ev->Error(obsolete
                  ? "*** $(KATI_obsolete_export) is not supported in rules."
                  : "*** $(KATI_deprecate_export) is not supported in rules.");
  if (ev->ExportObsolete())
    ev->Error("*** Export is already obsolete.");
  if (obsolete)
    ev->SetExportObsolete(msg);
  else if (ev->ExportDeprecated())
    ev->Error("*** Export is already deprecated.");
  else
    ev->SetExportDeprecated(msg);
}

void ProfileFunc(const std::vector<Value*>& args, Evaluator* ev, std::string*) {
  for (auto arg : args) {
    std::string files = arg->Eval(ev);
    for (std::string_view file : WordScanner(files)) {
      ev->ProfileMakefile(file);
    }
  }
}

void VariableLocationFunc(const std::vector<Value*>& args,
                          Evaluator* ev,
                          std::string* s) {
  std::string arg = args[0]->Eval(ev);
  WordWriter ww(s);
  for (std::string_view var : WordScanner(arg)) {
    Symbol sym = Intern(var);
    Var* v = ev->PeekVar(sym);
    const Loc& loc = v->Location();
    ww.Write(loc.filename ? loc.filename : "<unknown>");
    s->append(":");
    s->append(std::to_string(loc.lineno > 0 ? loc.lineno : 0));
  }
}

void ExtraFileDepsFunc(const std::vector<Value*>& args,
                       Evaluator* ev,
                       std::string*) {
  for (auto arg : args) {
    std::string files = arg->Eval(ev);
    for (std::string_view file : WordScanner(files)) {
      if (!Exists(file)) {
        std::string errorMsg = "*** file does not exist: ";
        errorMsg += file;
        ev->Error(errorMsg);
      }
      MakefileCacheManager::Get().AddExtraFileDep(file);
    }
  }
}

// A dependency-free, deliberately pure subset of the GNU Make Guile
// function. GNU Make substitutes the value of the last Guile expression;
// implementing only expressions with no external runtime or side effects
// keeps graph generation deterministic and does not embed Guile.
struct GuileExpr {
  bool list = false;
  bool string = false;
  std::string atom;
  std::vector<GuileExpr> items;
};

class GuileReader {
 public:
  explicit GuileReader(std::string_view input) : input_(input) {}

  GuileExpr Read(Evaluator* ev) {
    SkipSpace();
    if (pos_ == input_.size())
      Fail(ev, "empty expression");
    GuileExpr result = ReadExpr(ev);
    SkipSpace();
    if (pos_ != input_.size())
      Fail(ev, "trailing expressions are not supported");
    return result;
  }

 private:
  [[noreturn]] void Fail(Evaluator* ev, std::string_view reason) {
    ev->Error(
        StringPrintf("*** guile: unsupported or invalid pure expression (%s)",
                     std::string(reason).c_str()));
    abort();
  }

  void SkipSpace() {
    while (pos_ < input_.size() &&
           isspace(static_cast<unsigned char>(input_[pos_])))
      ++pos_;
  }

  GuileExpr ReadExpr(Evaluator* ev) {
    SkipSpace();
    if (pos_ == input_.size())
      Fail(ev, "unexpected end of expression");
    if (input_[pos_] == '(')
      return ReadList(ev);
    if (input_[pos_] == '"')
      return ReadString(ev);

    GuileExpr result;
    result.atom = ReadAtom(ev);
    return result;
  }

  GuileExpr ReadList(Evaluator* ev) {
    GuileExpr result;
    result.list = true;
    ++pos_;
    while (true) {
      SkipSpace();
      if (pos_ == input_.size())
        Fail(ev, "missing closing parenthesis");
      if (input_[pos_] == ')') {
        ++pos_;
        return result;
      }
      result.items.push_back(ReadExpr(ev));
    }
  }

  GuileExpr ReadString(Evaluator* ev) {
    GuileExpr result;
    result.string = true;
    ++pos_;
    while (pos_ < input_.size()) {
      char c = input_[pos_++];
      if (c == '"')
        return result;
      if (c == '\\') {
        if (pos_ == input_.size())
          Fail(ev, "unterminated string escape");
        char escaped = input_[pos_++];
        switch (escaped) {
          case 'n':
            result.atom += '\n';
            break;
          case 'r':
            result.atom += '\r';
            break;
          case 't':
            result.atom += '\t';
            break;
          default:
            result.atom += escaped;
            break;
        }
      } else {
        result.atom += c;
      }
    }
    Fail(ev, "unterminated string");
  }

  std::string ReadAtom(Evaluator* ev) {
    const size_t start = pos_;
    while (pos_ < input_.size() &&
           !isspace(static_cast<unsigned char>(input_[pos_])) &&
           input_[pos_] != '(' && input_[pos_] != ')')
      ++pos_;
    if (start == pos_)
      Fail(ev, "unexpected token");
    return std::string(input_.substr(start, pos_ - start));
  }

  std::string_view input_;
  size_t pos_ = 0;
};

static std::string EvalGuileExpr(const GuileExpr& expr, Evaluator* ev) {
  if (!expr.list)
    return expr.atom;

  if (expr.items.empty())
    ev->Error("*** guile: empty lists are not supported");
  const std::string& function = expr.items[0].atom;

  if (function == "quote") {
    if (expr.items.size() != 2)
      ev->Error("*** guile: quote expects one argument");
    const GuileExpr& quoted = expr.items[1];
    if (quoted.list)
      ev->Error("*** guile: quoted lists are not supported");
    return quoted.atom;
  }

  if (function == "begin") {
    std::string result;
    for (size_t i = 1; i < expr.items.size(); ++i)
      result = EvalGuileExpr(expr.items[i], ev);
    return result;
  }

  if (function == "string-append") {
    std::string result;
    for (size_t i = 1; i < expr.items.size(); ++i)
      result += EvalGuileExpr(expr.items[i], ev);
    return result;
  }

  if (function == "if") {
    if (expr.items.size() != 3 && expr.items.size() != 4)
      ev->Error("*** guile: if expects two or three arguments");
    const std::string condition = EvalGuileExpr(expr.items[1], ev);
    if (!condition.empty() && condition != "#f")
      return EvalGuileExpr(expr.items[2], ev);
    return expr.items.size() == 4 ? EvalGuileExpr(expr.items[3], ev) : "";
  }

  ev->Error(
      StringPrintf("*** guile: procedure `%s' is unsupported without Guile",
                   function.c_str()));
  return "";
}

void GuileFunc(const std::vector<Value*>& args, Evaluator* ev, std::string* s) {
  const std::string body = args[0]->Eval(ev);
  GuileReader reader(body);
  *s = EvalGuileExpr(reader.Read(ev), ev);
}

#define ENTRY(name, args...) \
  {                          \
    name, {                  \
      name, args             \
    }                        \
  }

using Replay = FuncInfo::Replay;
static const std::unordered_map<std::string_view, FuncInfo> g_func_info_map = {

    ENTRY("patsubst", &PatsubstFunc, 3, 3, Replay::Candidate),
    ENTRY("strip", &StripFunc, 1, 1, Replay::Tracked),
    ENTRY("subst", &SubstFunc, 3, 3, Replay::Candidate),
    ENTRY("findstring", &FindstringFunc, 2, 2, Replay::Tracked),
    ENTRY("filter", &FilterFunc<false>, 2, 2, Replay::Candidate),
    ENTRY("filter-out", &FilterFunc<true>, 2, 2, Replay::Candidate),
    ENTRY("sort", &SortFunc, 1, 1, Replay::Candidate),
    ENTRY("word", &WordFunc, 2, 2, Replay::Tracked),
    ENTRY("wordlist", &WordlistFunc, 3, 3, Replay::FullOnly),
    ENTRY("words", &WordsFunc, 1, 1, Replay::Tracked),
    ENTRY("firstword", &FirstwordFunc, 1, 1, Replay::Tracked),
    ENTRY("lastword", &LastwordFunc, 1, 1, Replay::Tracked),

    ENTRY("join", &JoinFunc, 2, 2, Replay::FullOnly),
    ENTRY("wildcard", &WildcardFunc, 1, 1, Replay::Tracked),
    ENTRY("dir", &DirFunc, 1, 1, Replay::Tracked),
    ENTRY("notdir", &NotdirFunc, 1, 1, Replay::Tracked),
    ENTRY("suffix", &SuffixFunc, 1, 1, Replay::Tracked),
    ENTRY("basename", &BasenameFunc, 1, 1, Replay::Tracked),
    ENTRY("addsuffix", &AffixFunc<false>, 2, 2, Replay::Tracked),
    ENTRY("addprefix", &AffixFunc<true>, 2, 2, Replay::Tracked),
    ENTRY("realpath", &RealpathFunc, 1, 1),
    ENTRY("abspath", &AbspathFunc, 1, 1),

    ENTRY("if", &IfFunc, 3, 2, Replay::FullOnly, false, true),
    ENTRY("and", &AndFunc, 0, 0, Replay::FullOnly, true),
    ENTRY("or", &OrFunc, 0, 0, Replay::FullOnly, true),

    ENTRY("value", &ValueFunc, 1, 1, Replay::Tracked),
    ENTRY("eval", &EvalFunc, 1, 1),
    ENTRY("shell", &ShellFunc<true>, 1, 1, Replay::Tracked),
    ENTRY("call", &CallFunc, 0, 0, Replay::Tracked),
    ENTRY("foreach", &ForeachFunc, 3, 3, Replay::Tracked),
    ENTRY("let", &LetFunc, 3, 3),
    ENTRY("intcmp", &IntcmpFunc, 5, 2, Replay::Tracked),
    ENTRY("guile", &GuileFunc, 1, 1),

    ENTRY("origin", &OriginFunc, 1, 1, Replay::Tracked),
    ENTRY("flavor", &FlavorFunc, 1, 1, Replay::Tracked),

    ENTRY("info", &InfoFunc, 1, 1),
    ENTRY("warning", &WarningFunc, 1, 1),
    ENTRY("error", &ErrorFunc, 1, 1),

    ENTRY("file", &FileFunc, 2, 1, Replay::Tracked),

    /* Kati custom extension functions */
    ENTRY("KATI_deprecated_var", &DiagnosticVarFunc<false>, 2, 1),
    ENTRY("KATI_obsolete_var", &DiagnosticVarFunc<true>, 2, 1),
    ENTRY("KATI_deprecate_export", &DiagnosticExportFunc<false>, 1, 1),
    ENTRY("KATI_obsolete_export", &DiagnosticExportFunc<true>, 1, 1),

    ENTRY("KATI_profile_makefile", &ProfileFunc, 0, 0),
    ENTRY("KATI_variable_location", &VariableLocationFunc, 1, 1),

    ENTRY("KATI_extra_file_deps", &ExtraFileDepsFunc, 0, 0),
    ENTRY("KATI_shell_no_rerun", &ShellFunc<false>, 1, 1),
    ENTRY("KATI_foreach_sep", &ForeachFunc, 4, 4),
    ENTRY("KATI_file_no_rerun", &FileFuncNoRerun, 2, 1),
    ENTRY("KATI_visibility_prefix", &VarVisibilityFunc, 2, 2),
};

}  // namespace

void EvalShellAssignment(Value* rhs, Evaluator* ev, std::string* result) {
  ShellFunc<true, true>({rhs}, ev, result);
}

void ResetValidatedShellResults() {
  auto& cache = SessionService<ValidatedShellResults>();
  cache.effects.clear();
  cache.cursor = 0;
}

bool HasValidatedEvaluationPrefix() {
  const auto& cache = SessionService<ValidatedShellResults>();
  return cache.cursor < cache.effects.size();
}

void RememberValidatedShellResult(const std::string& shell,
                                  const std::string& shellflag,
                                  const std::string& command,
                                  const std::vector<std::string>& environment,
                                  const std::vector<std::string>& unsets,
                                  std::string result,
                                  int status,
                                  std::string native_packet) {
  auto& cache = SessionService<ValidatedShellResults>();
  cache.effects.push_back(
      {ShellResultKey(shell, shellflag, command, environment, unsets),
       std::move(result), status, std::move(native_packet)});
}

void RememberValidatedFileEffect(CommandOp op,
                                 const std::string& filename,
                                 const std::string& text) {
  SessionService<ValidatedShellResults>().effects.push_back(
      {FileEffectKey(op, filename, text), {}, 0, {}});
}

void RememberValidatedQuery(CommandOp op,
                            const std::string& input,
                            const std::string& result) {
  SessionService<ValidatedShellResults>().effects.push_back(
      {QueryKey(op, input), result, 0, {}});
}

bool ReuseValidatedQuery(CommandOp op,
                         const std::string& input,
                         std::string* result) {
  auto* saved = TakeValidatedEffect([&] { return QueryKey(op, input); });
  if (!saved)
    return false;
  *result = std::move(saved->result);
  return true;
}

const FuncInfo* GetFuncInfo(std::string_view name) {
  auto found = g_func_info_map.find(name);
  if (found == g_func_info_map.end())
    return nullptr;
  return &found->second;
}

const std::vector<CommandResult*>& GetShellCommandResults() {
  return g_command_results;
}

void InvalidateEvaluationFilesystemQueries() {
  InvalidateFileObservations();
  InvalidateGlobCache();
  if (FindEmulator::Get())
    FindEmulator::Get()->InvalidateCache();
}

void RecordNativeGlob(Evaluator* evaluator,
                      const std::string& pattern,
                      const std::vector<std::string>& matches) {
  CommandResult* result = new CommandResult();
  result->op = CommandOp::GLOB;
  result->cmd = pattern;
  for (const std::string& match : matches)
    AppendGraphString(match, &result->result);
  result->loc = evaluator->loc();
  g_command_results.push_back(result);
}

void RecordNativeRealpath(Evaluator* evaluator,
                          const std::string& path,
                          const std::string& value) {
  CommandResult* result = new CommandResult();
  result->op = CommandOp::REALPATH;
  result->cmd = path;
  result->result = value;
  result->loc = evaluator->loc();
  g_command_results.push_back(result);
}

void ReplayNativeFileRead(Evaluator* ev, const std::string& filename, bool) {
  std::string value;
  FileReadFunc_(ev, filename, &value, true);
}

bool ReplayNativeFind(Evaluator* ev,
                      const std::string& shell,
                      const std::string& shellflag,
                      const std::string& command,
                      const std::string& packet) {
  std::string value;
  std::unique_ptr<FindCommand> descriptor;
  if (!DecodeNativeFind(command, packet, &value, &descriptor))
    return false;
  if (ShouldStoreCommandResult(command)) {
    CommandResult* result = new CommandResult();
    result->op = CommandOp::FIND;
    result->shell = shell;
    result->shellflag = shellflag;
    result->cmd = command;
    result->find = std::move(descriptor);
    result->result = std::move(value);
    result->loc = ev->loc();
    g_command_results.push_back(result);
  }
  ShellStatusVar::SetValue(0);
  return true;
}
