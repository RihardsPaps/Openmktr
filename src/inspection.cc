// SPDX-License-Identifier: MPL-2.0
// Copyright 2026 Openmktr contributors

#include "inspection.h"

#include <fcntl.h>
#include <spawn.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unordered_set>

#include "command.h"
#include "dep.h"
#include "eval.h"
#include "exec.h"
#include "expr.h"
#include "fileutil.h"
#include "flags.h"
#include "graph_import.h"
#include "graph_optimization.h"
#include "json_string.h"
#include "log.h"
#include "ninja.h"
#include "process.h"
#include "rule.h"
#include "scoped_fd.h"
#include "session.h"
#include "strutil.h"
#include "var.h"

extern char** environ;

namespace {
using Strings = std::vector<std::string>;
constexpr size_t kMaxSubmakes = 256;
constexpr size_t kMaxCausePath = 32;

struct Inspection {
  FILE* stream = stdout;
  Strings records;
  size_t checked = 0, missing = 0, unknown = 0, skipped = 0;
  size_t suspicious = 0, probable = 0, compiled = 0;
  size_t submakes_left = kMaxSubmakes;
  std::string ancestors;
  std::unordered_set<std::string> generated;
  struct Cause {
    std::string next;
    size_t length = 1;
  };
  std::map<std::string, Cause> paths;
  bool producers_indexed = false;
  bool regenerate = true;
  bool missing_output_directory = false;

  ~Inspection() {
    if (stream && stream != stdout) {
      fflush(stdout);
      fflush(stream);
      dup2(fileno(stream), STDOUT_FILENO);
      fclose(stream);
    }
  }
};

Inspection& Report() {
  return SessionService<Inspection>();
}

std::string Array(const Strings& values, bool quote = true) {
  std::string result = "[";
  for (const auto& value : values) {
    if (result.size() > 1)
      result += ',';
    result += quote ? JsonString(value) : value;
  }
  return result + "]";
}

std::string Location(const Loc& loc) {
  return "\"file\":" + JsonString(loc.filename ? loc.filename : "<input>") +
         ",\"line\":" + std::to_string(loc.lineno);
}

std::string Path(std::string_view name) {
  return (std::filesystem::current_path() / name).lexically_normal().string();
}

std::string Display(std::string_view text) {
  std::string result;
  for (unsigned char c : text)
    if (c < 32 || c == 127)
      result += StringPrintf("\\x%02x", c);
    else
      result += c;
  return result;
}

// Descriptions and completion may be reading a different inode from the
// one parsed earlier. Never block on a FIFO or follow a growing file.
bool ReadRegular(const char* path, std::string* text, bool completion = false) {
  ScopedFd fd(open(
      path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | (completion ? O_NOFOLLOW : 0)));
  struct stat st;
  if (fd.get() < 0 || fstat(fd.get(), &st) || !S_ISREG(st.st_mode) ||
      st.st_size <= 0 || st.st_size > (completion ? 4 : 16) * 1024 * 1024)
    return false;
  text->resize(st.st_size);
  for (size_t offset = 0; offset < text->size();) {
    ssize_t n = HANDLE_EINTR(
        read(fd.get(), text->data() + offset, text->size() - offset));
    if (n <= 0)
      return false;
    offset += n;
  }
  return text->find('\0') == text->npos;
}

// Never evaluate text from compiler outputs. Parse a single literal Make
// dependency record, including escaped blanks, continuations and -MP stubs.
bool ParseDependencies(std::string text,
                       const std::string& output,
                       Strings* inputs,
                       bool* different_output) {
  text += '\n';
  std::string word;
  bool rhs = false, match = false;
  auto flush = [&] {
    if (word.empty())
      return;
    if (!rhs)
      match |= word == output || Path(word) == Path(output);
    else if (match)
      inputs->push_back(word);
    word.clear();
  };
  for (size_t i = 0; i < text.size(); ++i) {
    char c = text[i];
    if (c == '\\') {
      if (++i == text.size())
        return false;
      if (text[i] == '\r' && i + 1 < text.size() && text[i + 1] == '\n')
        ++i;
      if (text[i] == '\n')
        flush();
      else
        word += text[i];
    } else if (c == '$' && i + 1 < text.size() && text[i + 1] == '$') {
      ++i;
      word += '$';
    } else if (c == ':') {
      if (rhs)
        return false;
      flush();
      rhs = true;
    } else if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
      flush();
      if (c == '\n') {
        if (match && !rhs)
          return false;
        rhs = match = false;
      }
    } else if (c == '\0' || c == '$' || c == '#' || c == ';' || c == '|') {
      return false;
    } else {
      word += c;
    }
  }
  *different_output = inputs->empty();
  return !inputs->empty();
}

// Only explicitly requested dependency scans launch a compiler. Reconstruct
// a narrow preprocessor invocation, ignoring every output path. An unknown
// flag or a wrapper makes the evidence unavailable, never silently partial.
bool ScanDependencies(const CompileAction& action, std::string* text) {
  const auto& argv = action.arguments;
  if (argv.empty() || (argv[0] != "clang" && argv[0] != "clang++") ||
      action.source.empty() || action.source.front() == '@' ||
      action.source == "-")
    return false;
  std::string cmd = argv[0] + " --no-default-config -MM -MG -MT omktr-scan";
  for (size_t i = 1; i < argv.size(); ++i) {
    const auto& arg = argv[i];
    if (arg == action.source || arg == "-c" || arg == "-MD" || arg == "-MMD" ||
        arg == "-MP")
      continue;
    if (arg == "-o" || arg == "-MF" || arg == "-MT" || arg == "-MQ") {
      if (++i == argv.size())
        return false;
      continue;
    }
    if (HasPrefix(arg, "-o") || HasPrefix(arg, "-MF") ||
        HasPrefix(arg, "-MT") || HasPrefix(arg, "-MQ"))
      continue;
    if (arg == "-I" || arg == "-D" || arg == "-U" || arg == "-include" ||
        arg == "-isystem" || arg == "-iquote" || arg == "-x" ||
        arg == "-isysroot" || arg == "--sysroot" || arg == "-target") {
      cmd += " " + arg;
      if (++i == argv.size() || argv[i].empty() || argv[i].front() == '@' ||
          argv[i].front() == '-')
        return false;
      cmd += " " + ShellQuote(argv[i]);
    } else if (HasPrefix(arg, "-I") || HasPrefix(arg, "-D") ||
               HasPrefix(arg, "-U") || HasPrefix(arg, "-std=") ||
               HasPrefix(arg, "--sysroot=") || HasPrefix(arg, "--target=") ||
               arg == "-pthread" || arg == "-fPIC" || arg == "-g" ||
               arg == "-O0" || arg == "-O1" || arg == "-O2" || arg == "-O3" ||
               arg == "-Os" || arg == "-Oz") {
      cmd += " " + ShellQuote(arg);
    } else {
      return false;
    }
  }
  cmd += " -- " + ShellQuote(action.source);
  int status =
      RunCommand("/bin/sh", "-c", cmd, RedirectStderr::NONE, text, false);
  return WIFEXITED(status) && !WEXITSTATUS(status) &&
         text->size() <= 16 * 1024 * 1024;
}

void CheckDependencies(const DepNode& node,
                       const CompileAction& action,
                       bool explicit_depfile) {
  auto& report = Report();
  const std::string& file = action.depfile;
  Strings inputs;
  bool different_output = false;
  std::string text;
  const bool scan = g_flags.fresh_scan;
  const bool available =
      scan ? ScanDependencies(action, &text)
           : !file.empty() && file != "-" && ReadRegular(file.c_str(), &text);
  const bool known =
      available &&
      ParseDependencies(std::move(text),
                        scan ? "omktr-scan" : action.DependencyTarget(),
                        &inputs, &different_output);
  Strings doubts, unordered;
  if (!known)
    doubts.push_back(scan               ? "fresh_scan_unavailable"
                     : different_output ? "output_mismatch"
                                        : "no_usable_depfile");
  else if (!scan) {
    const auto object = FileStamp::Read(action.output.c_str());
    const auto record = FileStamp::Read(file.c_str());
    if (!object.exists())
      doubts.push_back("missing_output");
    if (!action.source.empty()) {
      const auto source = FileStamp::Read(action.source.c_str());
      if (!source.exists())
        doubts.push_back("missing_source");
      else if (source > record)
        doubts.push_back("source_newer_than_record");
      if (std::none_of(inputs.begin(), inputs.end(), [&](const auto& input) {
            return Path(input) == Path(action.source);
          }))
        doubts.push_back("source_absent_from_record");
    }
    if (!doubts.empty())
      ++report.suspicious;
  }
  const bool inferred =
      g_flags.generate_ninja &&
      (explicit_depfile || g_flags.GraphOptimizationEnabled("depfiles"));
  Strings missing;
  if (known) {
    ++report.checked;
    // Only normal edges propagate changes. A header used solely to impose
    // ordering is still a missing freshness dependency.
    std::unordered_set<const DepNode*> seen;
    std::unordered_set<std::string> declared;
    std::vector<const DepNode*> pending{&node};
    while (!pending.empty()) {
      auto* next = pending.back();
      pending.pop_back();
      if (!seen.insert(next).second)
        continue;
      for (const auto& [name, dep] : next->deps) {
        declared.insert(Path(name.str()));
        if (dep->vpath_provider.IsValid())
          declared.insert(Path(dep->vpath_provider.str()));
        pending.push_back(dep);
      }
    }
    for (const auto& input : inputs)
      if (declared.insert(Path(input)).second)
        missing.push_back(input);
    if (!missing.empty()) {
      // An order-only path can order a generator on the first build even
      // though it cannot propagate subsequent changes.
      std::unordered_set<std::string> reachable;
      seen.clear();
      pending.push_back(&node);
      while (!pending.empty()) {
        const auto* p = pending.back();
        pending.pop_back();
        if (!seen.insert(p).second)
          continue;
        for (const auto* edges : {&p->deps, &p->order_onlys})
          for (auto& dep : *edges) {
            reachable.insert(Path(dep.first.str()));
            if (dep.second->vpath_provider.IsValid())
              reachable.insert(Path(dep.second->vpath_provider.str()));
            pending.push_back(dep.second);
          }
      }
      for (const auto& input : missing) {
        const auto path = Path(input);
        if (report.generated.count(path) && !reachable.count(path))
          unordered.push_back(input);
      }
    }
    report.missing += missing.size();
  } else {
    ++report.unknown;
  }
  std::string target = node.lexical_output.str();
  if (g_flags.json) {
    report.records.push_back(
        "{\"target\":" + JsonString(target) +
        ",\"evidence\":" + JsonString(scan ? "clang_scan" : "depfile") +
        ",\"depfile\":" + JsonString(file) + ",\"status\":" +
        JsonString(!known            ? "unknown"
                   : missing.empty() ? "covered"
                                     : "missing") +
        ",\"ninja_depfiles_enabled\":" + (inferred ? "true" : "false") +
        ",\"missing\":" + Array(missing) + ",\"evidence_warnings\":" +
        Array(doubts) + ",\"unordered_generated_inputs\":" + Array(unordered) +
        "," + Location(node.rule_loc) + "}");
    return;
  }
  target = Display(target);
  const auto filename = scan ? "Clang dependency scan" : Display(file);
  if (!known)
    printf(
        "%s: unknown, %s\n", target.c_str(),
        scan ? "fresh scan unavailable for this compiler or option set"
        : file.empty()
            ? "no compiler dependency output (use -MMD -MF FILE)"
            : ("cannot read matching dependencies from " + filename).c_str());
  if (known || different_output)
    for (const auto& warning : doubts)
      printf("%s: %s (%s)\n", target.c_str(), warning.c_str(),
             filename.c_str());
  for (const auto& name : unordered)
    printf(
        "%s: add an explicit dependency on generated %s before the first "
        "parallel build\n",
        target.c_str(), Display(name).c_str());
  for (const auto& name : missing)
    printf("%s:%d: %s: missing Make prerequisite %s (from %s)\n",
           node.rule_loc.filename ? Display(node.rule_loc.filename).c_str()
                                  : "<input>",
           node.rule_loc.lineno, target.c_str(), Display(name).c_str(),
           filename.c_str());
  if (!missing.empty() && !scan)
    printf(
        "  Suggested Makefile change: -include %s%s\n", filename.c_str(),
        inferred ? " (Ninja depfile support is enabled for this build)" : "");
}

// A probe is always another instance of this exact executable. Do not run
// the recipe or look up a shell, compiler, or even "env" on the project PATH.
bool Probe(Strings* args,
           const Command& child,
           std::string context,
           std::string* response,
           int* query_status = nullptr) {
  std::vector<char*> argv, env;
  for (auto& arg : *args) {
    if (arg.find('\0') != arg.npos)
      return false;
    argv.push_back(arg.data());
  }
  argv.push_back(nullptr);
  std::map<std::string_view, const char*> exports;
  for (char** entry = environ; entry && *entry; ++entry) {
    std::string_view inherited(*entry);
    exports[inherited.substr(0, inherited.find('='))] = *entry;
  }
  for (const auto& name : child.unset_environment)
    exports.erase(name);
  for (const auto& variable : child.environment) {
    const auto equal = variable.find('=');
    if (equal == 0 || equal == variable.npos ||
        variable.find('\0') != variable.npos)
      return false;
    exports[std::string_view(variable).substr(0, equal)] = variable.c_str();
  }
  const std::string level =
      "MAKELEVEL=" + std::to_string(g_flags.make_level + 1);
  if (query_status) {
    exports.erase("OMKTR_COMPDB_PROBE");
    exports["MAKELEVEL"] = level.c_str();
  } else {
    exports["OMKTR_COMPDB_PROBE"] = context.c_str();
  }
  for (auto& entry : exports)
    env.push_back(const_cast<char*>(entry.second));
  env.push_back(nullptr);

  int pipefd[2];
  if (pipe(pipefd))
    return false;
  ScopedFd from(pipefd[0]), to(pipefd[1]);
  posix_spawn_file_actions_t actions;
  if (from.get() <= STDERR_FILENO || posix_spawn_file_actions_init(&actions))
    return false;
  pid_t pid;
  const bool launched =
      !posix_spawn_file_actions_addclose(&actions, from.get()) &&
      !posix_spawn_file_actions_adddup2(&actions, to.get(), STDOUT_FILENO) &&
      !posix_spawn_file_actions_addclose(&actions, to.get()) &&
      !posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null",
                                        O_RDONLY, 0) &&
      !posix_spawn(&pid, argv.front(), &actions, nullptr, argv.data(),
                   env.data());
  posix_spawn_file_actions_destroy(&actions);
  if (!launched)
    return false;
  close(to.release());
  bool ok = true;
  char buffer[16384];
  for (;;) {
    ssize_t n = HANDLE_EINTR(read(from.get(), buffer, sizeof(buffer)));
    if (n <= 0) {
      ok &= n == 0;
      break;
    }
    if (response->size() + n > 64 * 1024 * 1024)
      ok = false;
    if (ok)
      response->append(buffer, n);
  }
  close(from.release());
  int status;
  if (HANDLE_EINTR(waitpid(pid, &status, 0)) != pid || !ok ||
      !WIFEXITED(status))
    return false;
  if (query_status)
    *query_status = WEXITSTATUS(status);
  return query_status || !WEXITSTATUS(status);
}

bool TakeCount(std::string_view* data, size_t* value) {
  const auto end = data->data() + data->size();
  const auto result = std::from_chars(data->data(), end, *value);
  if (result.ec != std::errc() || result.ptr == end || *result.ptr != ' ')
    return false;
  data->remove_prefix(result.ptr - data->data() + 1);
  return true;
}

// Pass the remaining budget down, and reclaim only the unused portion a
// successful probe returns. A per-process cap alone permits exponential fanout.
bool ChildDatabase(const Command& command) {
  auto& report = Report();
  if (!report.submakes_left ||
      std::count(report.ancestors.begin(), report.ancestors.end(), ',') >= 17)
    return false;
  Command child = command;
  child.echo = false;
  // Translate only the literal "cd path && make ..." idiom. The remaining
  // argv still has to pass the executable, shell and argument allowlist.
  std::string directory;
  if (HasPrefix(child.display_cmd, "cd ")) {
    const auto end = child.display_cmd.find(" && ");
    if (end == std::string::npos || end <= 3)
      return false;
    directory = child.display_cmd.substr(3, end - 3);
    if (directory.front() == '-' ||
        directory.find_first_not_of(
            "abcdefghijklmnopqrstuvwxyz"
            "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_./+-") != std::string::npos)
      return false;
    child.display_cmd.erase(0, end + 4);
  }
  // A shipped generator output may have a guarded recursive repair.
  // Inspect the fallback as a possible producer, never execute the guard.
  // Only accept a literal test of one file against a single prerequisite.
  if (HasPrefix(child.display_cmd, "{ test -f ")) {
    const std::string_view line(child.display_cmd);
    const auto end = line.find("; } || ");
    if (end == line.npos)
      return false;
    std::vector<std::string_view> words;
    for (auto word : WordScanner(line.substr(0, end)))
      words.push_back(word);
    auto literal = [](std::string_view path) {
      return !path.empty() && path.front() != '-' &&
             path.find_first_not_of(
                 "abcdefghijklmnopqrstuvwxyz"
                 "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_./+-") == path.npos;
    };
    if (words.size() != 10 || words[0] != "{" || words[1] != "test" ||
        words[2] != "-f" || !literal(words[3]) || words[4] != "&&" ||
        words[5] != "test" || words[6] != "!" || words[7] != words[3] ||
        words[8] != "-ot" || !literal(words[9]))
      return false;
    child.display_cmd.erase(0, end + 7);
    child.cmd = child.display_cmd;
  }
  Strings args;
  if (!ParseImportCommand(child, &args) || args.size() < 2 ||
      !ResolveImportedCommandEnvironment(&child))
    return false;
  if (!directory.empty())
    args.insert(args.begin() + 1, {"-C", directory});
  const auto key = GraphDigest(Array(args) + Path(".")) + ",";
  if (report.ancestors.find("," + key) != std::string::npos)
    return false;
  Strings query{args.front(), "--compdb=-", "--compdb-recursive"};
  if (g_flags.generate_ninja)
    query.emplace_back("--emit-ninja=.");
  if (g_flags.response_files)
    query.emplace_back("--response-files");
  if (g_flags.strict_compat)
    query.emplace_back("--strict-compat");
  query.insert(query.end(), args.begin() + 1, args.end());
  const auto budget = report.submakes_left - 1;
  const std::string context =
      "OMKTR_COMPDB_PROBE=" + std::to_string(getpid()) + " " +
      std::to_string(budget) + " " +
      (report.ancestors.empty() ? "," : report.ancestors) + key;
  report.submakes_left = 0;
  std::string response;
  if (!Probe(&query, child, context, &response))
    return false;

  // Child inspections emit a private count header followed by one JSON
  // record per line. Apply the requested coverage threshold to the entire
  // tree once, so partial child databases contribute both hits and misses.
  std::string_view data(response);
  size_t remaining, skipped, probable;
  if (!TakeCount(&data, &remaining) || remaining > budget ||
      !TakeCount(&data, &skipped) || !TakeCount(&data, &probable) ||
      probable > skipped || !HasPrefix(data, "\n"))
    return false;
  data.remove_prefix(1);
  Strings records;
  while (!data.empty()) {
    const auto end = data.find('\n');
    if (!HasPrefix(data, "{\"directory\":") || end == data.npos ||
        data[end - 1] != '}')
      return false;
    records.emplace_back(data.substr(0, end));
    data.remove_prefix(end + 1);
  }
  report.submakes_left = remaining;
  report.skipped += skipped;
  report.probable += probable;
  report.compiled += records.size();
  for (auto& record : records)
    report.records.push_back(std::move(record));
  return true;
}

void WriteDatabase(const std::string& contents) {
  auto& report = Report();
  std::string path = g_flags.compdb;
  if (path == "-") {
    fprintf(report.stream, "%s\n", contents.c_str());
    return;
  }
  struct stat st;
  if (!lstat(path.c_str(), &st) && !S_ISREG(st.st_mode))
    ERROR("refusing to replace nonregular compilation database: %s",
          path.c_str());
  if (report.records.empty() && !g_flags.allow_empty_compdb &&
      !lstat(path.c_str(), &st) && st.st_size > 0)
    ERROR(
        "no compile actions recognized, preserving %s (use "
        "--allow-empty-compdb to replace it)",
        path.c_str());
  std::string temp = path + ".XXXXXX";
  int fd = mkstemp(temp.data());
  if (fd < 0)
    PERROR("create compilation database");
  FILE* stream = fdopen(fd, "w");
  bool ok = stream && fprintf(stream, "%s\n", contents.c_str()) >= 0;
  if (stream)
    ok &= fclose(stream) == 0;
  else
    close(fd);
  if (!ok || rename(temp.c_str(), path.c_str())) {
    unlink(temp.c_str());
    PERROR("publish compilation database");
  }
}
}  // namespace

bool ReadCompilerDependencies(const std::string& depfile,
                              const std::string& output,
                              Strings* inputs) {
  bool mismatch = false;
  std::string text;
  return ReadRegular(depfile.c_str(), &text) &&
         ParseDependencies(std::move(text), output, inputs, &mismatch);
}

// Return pending work for opaque recursive recipes. A literal submake can
// answer the query itself without executing an arbitrary shell command.
int QuerySubmake(const Command& command) {
  if (g_flags.make_level >= 32)
    return 1;
  Command child = command;
  child.echo = false;
  Strings args;
  if (!ParseImportCommand(child, &args) || args.size() < 2 ||
      !ResolveImportedCommandEnvironment(&child))
    return 1;
  args.insert(args.begin() + 1, "-q");
  int status;
  std::string output;
  if (!Probe(&args, child, {}, &output, &status))
    return 2;
  return std::min(2, status);
}

// Completion runs automatically in potentially untrusted directories. Only
// consider literal rule labels in a bounded regular file. Do not parse Make
// expressions, includes, shell commands, or recipe bodies.
int CompleteTargets(const char* filename) {
  std::string file;
  if (!filename || !ReadRegular(filename, &file, true))
    return 0;
  std::set<std::string> labels;
  bool continuation = false;
  size_t defines = 0, inactive = 0;
  // 0 denotes an unknown condition. Keep both possible sets of labels.
  // Track nesting in constant time per line, even for unbalanced input.
  struct Branch {
    int test;
    bool taken;
  };
  std::vector<Branch> branches;
  std::string_view input(file);
  while (!input.empty()) {
    const auto end = input.find('\n');
    auto value = input.substr(0, end);
    input.remove_prefix(end == input.npos ? input.size() : end + 1);
    if (HasSuffix(value, "\r"))
      value.remove_suffix(1);
    const bool skip = continuation || value.empty() || value[0] == '\t' ||
                      value.size() > 4095;
    continuation = HasSuffix(value, "\\");
    if (skip || continuation)
      continue;
    value = TrimSpace(value.substr(0, value.find('#')));
    auto directive = [](std::string_view* v) {
      const auto word = v->substr(0, v->find_first_of(" \t"));
      *v = TrimSpace(v->substr(word.size()));
      return word;
    };
    auto args = value;
    auto op = directive(&args);
    if (op == "override" || op == "export" || op == "private")
      op = directive(&args);
    if (op == "define") {
      ++defines;
      continue;
    }
    if (op == "endef" && defines) {
      --defines;
      continue;
    }
    if (defines)
      continue;
    if (op == "endif" && !branches.empty()) {
      inactive -= branches.back().test < 0;
      branches.pop_back();
      continue;
    }
    bool taken = false;
    const bool alternative = op == "else" && !branches.empty();
    if (alternative) {
      inactive -= branches.back().test < 0;
      taken = branches.back().taken;
      branches.pop_back();
      op = directive(&args);
    }
    if (alternative || op == "ifeq" || op == "ifneq" || op == "ifdef" ||
        op == "ifndef") {
      int test = 0;
      if ((op == "ifeq" || op == "ifneq") && args.size() > 2 &&
          args.front() == '(' && args.back() == ')') {
        args.remove_prefix(1);
        args.remove_suffix(1);
        const auto sep = args.find(',');
        // Whitespace in Make operands can be significant. Only prune
        // literal comparisons where no parsing or expansion is required.
        if (sep != args.npos && args.find(',', sep + 1) == args.npos &&
            args.find_first_of("$#\\() \t") == args.npos) {
          const bool same = args.substr(0, sep) == args.substr(sep + 1);
          test = (same == (op == "ifeq")) ? 1 : -1;
        }
      }
      if (taken)
        test = -1;
      branches.push_back({test, taken || test > 0});
      inactive += test < 0;
      continue;
    }
    if (inactive)
      continue;
    auto colon = value.find_first_of(":=$;\\");
    if (colon == value.npos || value[colon] != ':')
      continue;
    auto rhs = value.substr(colon);
    rhs.remove_prefix(rhs.find_first_not_of(':') == rhs.npos
                          ? rhs.size()
                          : rhs.find_first_not_of(':'));
    if (HasPrefix(rhs, "="))
      continue;
    auto names = value.substr(0, colon);
    if (TrimSpace(names) == ".PHONY") {
      names = rhs.substr(0, rhs.find_first_of(";$\\="));
    }
    for (auto word : WordScanner(names)) {
      if (word.front() == '-' || word.front() == '.' ||
          word.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRS"
                                 "TUVWXYZ0123456789_./+-") != word.npos)
        continue;
      labels.emplace(word);
    }
  }
  for (const auto& label : labels)
    puts(label.c_str());
  return 0;
}

int PrintCompletion(const char* shell) {
  const bool fish = !strcmp(shell, "fish");
  if (!fish && strcmp(shell, "zsh"))
    ERROR("--completion expects fish or zsh");

  constexpr const char* options[] = {
#ifdef OMKTR_PORTAGE
      "portage",
#endif
      "targets",    "describe",      "why",        "check-compat",
      "check-deps", "compdb",        "profile",    "ninja",
      "emit-ninja", "strict-compat", "cache-info", "cache-clear",
      "no-cache",   "workspace",     "monitor",    "write-if-changed",
      "compare",    "shuffle",       "trace",      "timeline",
      "json",       "public",        "version",    "help"};
  if (fish) {
    puts("complete -c omktr -f -a '(command omktr --complete)'");
    for (const char* option : options)
      printf("complete -c omktr -l %s\n", option);
  } else {
    printf(
        "#compdef omktr\nlocal -aU goals\ngoals=( \"${(@f)$(command omktr "
        "--complete)}\"");
    for (const char* option : options)
      printf(" --%s", option);
    puts(" )\ncompadd -- \"$goals[@]\"");
  }
  return 0;
}

// Makefile $(info) and parser messages must not corrupt machine output.
void ReserveDiagnosticOutput() {
  if (g_flags.compdb && !strcmp(g_flags.compdb, "-") &&
      g_flags.recursive_compdb) {
    if (const auto* probe = getenv("OMKTR_COMPDB_PROBE")) {
      std::string_view context(probe);
      size_t parent, budget;
      if (TakeCount(&context, &parent) &&
          parent == static_cast<size_t>(getppid()) &&
          TakeCount(&context, &budget) && budget < kMaxSubmakes &&
          context.size() <= 512 && HasPrefix(context, ",") &&
          context.find_first_not_of("0123456789,") == context.npos) {
        Report().ancestors = context;
        Report().submakes_left = budget;
        unsetenv("OMKTR_COMPDB_PROBE");
      }
    }
  }
  fflush(stdout);
  int fd = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
  if (fd < 0 || !(Report().stream = fdopen(fd, "w")) ||
      dup2(STDERR_FILENO, STDOUT_FILENO) < 0)
    PERROR("reserve JSON output");
}

int CheckCompatibility(std::vector<const DepNode*> pending) {
  std::unordered_set<const DepNode*> seen;
  Strings findings;
  bool direct_only = false;
  bool incomplete = false;
  std::unordered_set<std::string_view> reported;
  size_t additional = 0;
  auto report = [&](const char* reason, const char* message,
                    const std::string& target = "", bool missing = false) {
    incomplete |= missing;
    direct_only |= !missing;
    if (g_flags.json) {
      findings.push_back("{\"reason\":" + JsonString(reason) +
                         ",\"target\":" + JsonString(target) + "}");
    } else if (reported.emplace(reason).second) {
      if (!target.empty())
        fprintf(Report().stream, "%s — ", Display(target).c_str());
      fprintf(Report().stream, "%s\n", message);
    } else {
      ++additional;
    }
  };
  if (g_flags.is_question || g_flags.is_touch)
    report("query_or_touch",
           "Checking freshness or touching files requires Direct.");
  if (g_flags.ShuffleEnabled())
    report("shuffle", "Only Direct can shuffle prerequisites.");
  if (g_flags.pipe_jobserver ||
      (!g_flags.jobserver_auth.empty() && g_flags.ninja_jobserver_fifo.empty()))
    report("pipe_jobserver", "Ninja needs a FIFO to share the job limit.");
  while (!pending.empty()) {
    const auto* node = pending.back();
    pending.pop_back();
    if (!seen.insert(node).second)
      continue;
    if (!node->has_rule && !node->is_phony && !node->vpath_provider.IsValid() &&
        !Exists(node->output.str()))
      report("missing_input", "File is missing and no rule builds it.",
             node->output.str(), true);
    if (node->intermediate && !node->precious)
      report("remove_intermediates",
             "Make removes this intermediate after the build.",
             node->output.str());
    for (const auto* cmd : node->cmds) {
      if (cmd && cmd->ContainsEval()) {
        report("recipe_eval", "The recipe uses $(eval) at build time.",
               node->output.str());
        break;
      }
    }
    for (const auto* edges :
         {&node->deps, &node->order_onlys, &node->validations})
      for (const auto& edge : *edges)
        pending.push_back(edge.second);
  }
  const char* recommendation = incomplete    ? "incomplete"
                               : direct_only ? "direct"
                                             : "either";
  if (g_flags.json) {
    fprintf(Report().stream,
            "{\"schema\":1,\"recommendation\":\"%s\",\"nodes\":%zu,"
            "\"scope\":\"resolved_graph\",\"findings\":%s}\n",
            recommendation, seen.size(), Array(findings, false).c_str());
  } else {
    if (additional)
      fprintf(Report().stream, "%zu more %s. Use --json for the full list.\n",
              additional, additional == 1 ? "finding" : "findings");
    const char* advice =
        incomplete    ? "Resolve missing inputs and check again."
        : direct_only ? "Run these targets in Direct mode with omktr TARGET."
                      : "No known blockers for Direct or Ninja.";
    fprintf(Report().stream,
            "%s\nChecked %zu graph %s. Dynamic expansions and child builds are "
            "excluded.\n",
            advice, seen.size(), seen.size() == 1 ? "node" : "nodes");
  }
  return incomplete ? 2 : 0;
}

void PrintTargets(Evaluator* ev) {
  struct Entry {
    const Rule* rule = nullptr;
    Strings normal, order;
    bool phony = false;
  };
  std::map<std::string, Entry> entries;
  const std::string goal = GoalPath(ev->EvalVar(Intern(".DEFAULT_GOAL")));
  for (const auto* rule : ev->rules()) {
    if (rule->is_suffix_rule ||
        (rule->loc.filename &&
         std::string_view(rule->loc.filename) == "*bootstrap*"))
      continue;
    for (Symbol output : rule->outputs) {
      if (output.str() == ".PHONY") {
        for (Symbol name : rule->inputs) {
          auto& entry = entries[name.str()];
          entry.phony = true;
          if (!entry.rule)
            entry.rule = rule;
        }
      }
      if (IsSpecialTarget(output) || Rule::IsPatternRule(output.str()))
        continue;
      auto& entry = entries[output.str()];
      if (!entry.rule || !rule->cmds.empty() || entry.rule->cmds.empty())
        entry.rule = rule;
      for (Symbol input : rule->inputs)
        entry.normal.push_back(input.str());
      for (Symbol input : rule->order_only_inputs)
        entry.order.push_back(input.str());
    }
  }

  // Fetch comments only for an explicit description request, once per file.
  std::map<std::string, std::map<int, std::string>> descriptions;
  if (g_flags.describe_targets || g_flags.public_targets) {
    for (const auto& pair : entries) {
      const char* file = pair.second.rule->loc.filename;
      if (!file || descriptions.count(file))
        continue;
      auto& table = descriptions[file];
      std::string contents;
      if (!ReadRegular(file, &contents))
        continue;
      std::istringstream input(contents);
      std::string line, previous;
      int pos = 0;
      while (std::getline(input, line)) {
        ++pos;
        auto text = TrimSpace(line);
        if (HasPrefix(text, "## ")) {
          previous = std::string(TrimSpace(text.substr(3)));
          continue;
        }
        const auto mark = line.find("## ");
        if (mark != line.npos)
          previous =
              std::string(TrimSpace(std::string_view(line).substr(mark + 3)));
        if (!previous.empty())
          table[pos] = std::move(previous);
        previous.clear();
      }
    }
  }
  Strings records;
  if (g_flags.print_database)
    puts("# Make data base, printed by omktr\n\n# Files\n");
  for (const auto& [name, entry] : entries) {
    const Rule& rule = *entry.rule;
    std::string description;
    if (!descriptions.empty() && rule.loc.filename)
      description = descriptions[rule.loc.filename][rule.loc.lineno];
    if (g_flags.public_targets && description.empty())
      continue;
    if (g_flags.json) {
      records.push_back("{\"name\":" + JsonString(name) + "," +
                        Location(rule.loc) +
                        (!g_flags.describe_targets
                             ? ""
                             : ",\"description\":" + JsonString(description)) +
                        ",\"phony\":" + (entry.phony ? "true" : "false") +
                        ",\"default\":" + (name == goal ? "true" : "false") +
                        ",\"prerequisites\":" + Array(entry.normal) +
                        ",\"order_only\":" + Array(entry.order) + "}");
    } else if (g_flags.print_database) {
      printf("%s:%s", name.c_str(), rule.is_double_colon ? ":" : "");
      for (const auto& input : entry.normal)
        printf(" %s", input.c_str());
      if (!entry.order.empty())
        printf(" |");
      for (const auto& input : entry.order)
        printf(" %s", input.c_str());
      puts("\n");
    } else {
      fprintf(Report().stream, "%s%s%s\n", Display(name).c_str(),
              description.empty() ? "" : "\t", Display(description).c_str());
    }
  }
  if (g_flags.json)
    fprintf(Report().stream, "{\"schema\":1,\"targets\":%s}\n",
            Array(records, false).c_str());
  if (g_flags.print_database)
    puts("# Finished Make data base");
}

void SetRegeneration(bool required) {
  Report().regenerate = required;
}

namespace {
// Ignore -c switches consumed by other tools. An actual compiler or an
// unknown wrapper elsewhere on the same line still counts toward coverage.
bool PossibleCompileSwitch(std::string_view text) {
  std::string_view previous;
  for (auto word : WordScanner(text)) {
    if (word == "-c" && previous != "sh" && previous != "install-sh" &&
        previous != "install" && previous != "makeinfo")
      return true;
    previous = Basename(word);
  }
  return false;
}

// Only compiler inspection strips these diagnostics and dependency moves.
// Never run a shell or use an inferred fragment for actual recipe execution.
bool InspectCompile(const DepNode& node,
                    const Command& command,
                    CompileAction* action) {
  if (ParseCompileAction(command.cmd, action))
    return true;
  const std::string& output = node.output.str();
  if (!HasSuffix(output, ".o") ||
      output.find_first_not_of("abcdefghijklmnopqrstuvwxyz"
                               "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_./+-") !=
          output.npos)
    return false;
  std::string_view text = TrimSpace(command.cmd);
  text = StripBuildProgress(text, output);
  std::string resolved;
  // Automake selects a source from the build tree or the literal srcdir.
  // Reconstruct only this exact test, with no shell evaluation.
  const auto test = text.find("`test -f '");
  if (test != text.npos) {
    const auto end = text.find("' || echo '", test + 10);
    const auto close = end == text.npos ? text.npos : text.find("'`", end + 11);
    if (!test || text[test - 1] != ' ' || close == text.npos)
      return false;
    const auto file = text.substr(test + 10, end - test - 10);
    const auto dir = text.substr(end + 11, close - end - 11);
    constexpr auto safe =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_./+-";
    if (file.empty() || file != text.substr(close + 2) ||
        file.find_first_not_of(safe) != file.npos ||
        dir.find_first_not_of(safe) != dir.npos)
      return false;
    resolved = std::string(text.substr(0, test));
    struct stat st;
    if (stat(std::string(file).c_str(), &st) || !S_ISREG(st.st_mode))
      resolved += dir;
    resolved += file;
    text = resolved;
  }
  *action = {};
  if (ParseCompileAction(std::string(text), action) && action->Produces(output))
    return true;
  // Git's QUIET_CC prefix prints the action and object on one line.
  const auto separator = text.find(';');
  if (HasPrefix(text, "echo ") && separator != text.npos &&
      HasSuffix(text.substr(0, separator), " CC " + output) &&
      text.substr(5, separator - 5)
              .find_first_not_of(" '"
                                 "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRS"
                                 "TUVWXYZ0123456789_./+-") == text.npos) {
    *action = {};
    return ParseCompileAction(std::string(text.substr(separator + 1)),
                              action) &&
           action->Produces(output);
  }
  // Automake's dependency tracking recipe computes the private depfile
  // basename, compiles, then renames the temporary file on success.
  const std::string prefix =
      "depbase=`echo " + output + R"( | sed 's|[^/]*$|.deps/&|;s|\.o$||'`;)";
  if (!HasPrefix(text, prefix))
    return false;
  auto continuation = [](std::string_view line) {
    return TrimSpace(TrimPrefix(TrimSpace(line), "\\\n"));
  };
  text = continuation(text.substr(prefix.size()));
  const auto end = text.rfind("&&");
  if (end == text.npos ||
      continuation(text.substr(end + 2)) != "mv -f $depbase.Tpo $depbase.Po")
    return false;
  std::string compile(TrimSpace(text.substr(0, end)));
  const std::string variable = "$depbase.Tpo";
  const auto pos = compile.find(variable);
  if (pos == compile.npos)
    return false;
  const auto base = std::string(Dirname(output)) + "/.deps/" +
                    std::string(StripExt(Basename(output)));
  compile.replace(pos, variable.size(), base + ".Tpo");
  *action = {};
  if (!ParseCompileAction(compile, action) || !action->Produces(output) ||
      action->depfile != base + ".Tpo")
    return false;
  action->depfile = base + ".Po";
  return true;
}
}  // namespace

void InspectNode(const DepNode& node,
                 const char* reason,
                 const std::vector<Command>& commands,
                 const std::vector<std::string>& causes,
                 Evaluator* ev) {
  auto& report = Report();
  if (!g_flags.compdb && !g_flags.check_deps) {
    // Even a Ninja dry run creates missing output parents.
    auto check_parent = [&](Symbol output) {
      if (output.str().find('/') == std::string::npos)
        return;
      struct stat st;
      if (stat(std::string(Dirname(output.str())).c_str(), &st) ||
          !S_ISDIR(st.st_mode))
        report.missing_output_directory = true;
    };
    check_parent(node.output);
    for (auto peer : node.implicit_outputs)
      check_parent(peer);
    Strings deps, order, recipes;
    for (const auto& dep : node.deps)
      deps.push_back(dep.first.str());
    for (const auto& dep : node.order_onlys)
      order.push_back(dep.first.str());
    for (const Command& command : commands)
      recipes.push_back(command.cmd);
    auto loc = node.rule_loc.filename ? node.rule_loc : node.loc;
    const std::string_view text(reason);
    const char* code = HasPrefix(text, "up to date")        ? "current"
                       : node.is_phony                      ? "phony"
                       : text.find("missing") != text.npos  ? "missing"
                       : text.find("compiler") != text.npos ? "compiler_changed"
                       : text.find("-B") != text.npos       ? "forced"
                       : text.find("-o") != text.npos       ? "assumed_old"
                       : !causes.empty()                    ? "changed_input"
                                                            : "rule";
    // Store one predecessor per target instead of an entire copy of every
    // path. Bound both output size and traversal per node on deep graphs.
    Inspection::Cause best;
    for (const auto& cause : causes) {
      const auto found = report.paths.find(cause);
      const size_t length =
          found == report.paths.end() ? 2 : found->second.length + 1;
      if (best.next.empty() || length < best.length)
        best = {cause, length};
      if (length == 2)
        break;
    }
    Strings path{node.lexical_output.str()};
    report.paths[path.front()] = best;
    while (path.size() < kMaxCausePath && path.size() < best.length) {
      const auto it = report.paths.find(path.back());
      if (it == report.paths.end() || it->second.next.empty())
        break;
      path.push_back(it->second.next);
    }
    report.records.push_back(
        "{\"target\":" + JsonString(node.lexical_output.str()) + "," +
        Location(loc) + ",\"decision\":" + JsonString(reason) +
        ",\"reason_code\":" + JsonString(code) +
        ",\"cause_path\":" + Array(path) + ",\"cause_path_truncated\":" +
        (path.size() < best.length ? "true" : "false") +
        ",\"outdated_prerequisites\":" + Array(causes) + ",\"prerequisites\":" +
        Array(deps) + ",\"order_only\":" + Array(order) +
        ",\"commands\":" + Array(recipes) + "}");
    return;
  }
  if (g_flags.check_deps && !report.producers_indexed) {
    report.producers_indexed = true;
    for (const Rule* rule : ev->rules())
      if (!rule->cmds.empty())
        for (Symbol file : rule->outputs)
          report.generated.insert(Path(file.str()));
  }
  bool explicit_file = g_flags.check_deps && node.depfile_var;
  CompileAction explicit_action;
  for (const Command& command : commands) {
    CompileAction action;
    if (!InspectCompile(node, command, &action)) {
      const bool recursive = IsRecursiveKatiCommand(command.display_cmd);
      if (recursive && g_flags.compdb && g_flags.recursive_compdb &&
          ChildDatabase(command))
        continue;
      if (recursive && ev->PeekVar(Intern("am__configure_deps"))->IsDefined()) {
        // Generated Automake repair rules may call Make to restore a
        // missing configuration file or directory stamp. Never launch
        // them as if they were unconditional compilation subtrees.
        const auto target = Basename(node.output.str());
        const auto line = TrimSpace(command.display_cmd);
        const auto& make = g_flags.executable_path;
        const auto pos = line.find(make);
        if (!make.empty() && pos != line.npos && pos == line.rfind(make)) {
          const auto before = TrimSpace(line.substr(0, pos));
          const auto args = TrimSpace(line.substr(pos + make.size()));
          // An extra goal or a second submake might produce objects.
          constexpr std::string_view refresh = "am--refresh";
          if (HasSuffix(before, "&&") && HasPrefix(args, refresh)) {
            const auto rest = TrimLeftSpace(args.substr(refresh.size()));
            if ((target == "Makefile.in" && HasPrefix(before, "for dep in ") &&
                 before.find("case ") != before.npos &&
                 before.find("$dep") != before.npos && HasPrefix(rest, ")")) ||
                (target == "Makefile" && HasPrefix(before, "case ") &&
                 HasPrefix(rest, ";;")) ||
                ((target == "Makefile" || target == "config.status") &&
                 HasPrefix(before, "cd ") && rest.empty()))
              continue;
          }
          if (HasSuffix(args, "/.dirstamp") &&
              args.find_first_not_of(
                  "abcdefghijklmnopqrstuvwxyz"
                  "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_./+-") == args.npos &&
              before == "test -f " + std::string(args) + " ||")
            continue;
        }
        bool header_refresh = false;
        if (target == "config.h" && node.actual_inputs.size() == 1) {
          // Automake can place both files under a subdirectory. Match
          // the entire invocation so an extra child goal stays visible.
          const auto& stamp = node.actual_inputs.front().str();
          const auto name = Basename(stamp);
          const auto guard = "test -f " + node.output.str() + " || " +
                             g_flags.executable_path + " ";
          header_refresh =
              HasPrefix(name, "stamp-h") && name.size() > 7 &&
              name.find_first_not_of("0123456789", 7) == name.npos &&
              HasPrefix(line, guard) &&
              TrimSpace(line.substr(guard.size())) == stamp;
        }
        if (header_refresh)
          continue;
      }
      // Retain an unresolved loop in the coverage count if any of its
      // branches cannot be inspected.
      if (recursive && g_flags.compdb && g_flags.recursive_compdb &&
          node.output.str() == "all-recursive" &&
          ev->PeekVar(Intern("am__configure_deps"))->IsDefined() &&
          command.display_cmd.find("echo all-recursive | sed s/-recursive//") !=
              std::string::npos &&
          command.display_cmd.find("\"$target-am\"") != std::string::npos) {
        auto local = command;
        local.display_cmd = local.cmd = g_flags.executable_path + " all-am";
        // Automake expands its default case to a single-quoted literal
        // directory list. Reuse the normal bounded child inspection path.
        const bool local_ok = ChildDatabase(local);
        const auto& loop = command.display_cmd;
        const std::string marker = "*) list='";
        const auto start = loop.rfind(marker);
        bool complete =
            start != loop.npos &&
            loop.find("for subdir in $list;") != loop.npos &&
            loop.find("cd $subdir && ") != loop.npos &&
            (loop.find(g_flags.executable_path + "  $local_target") !=
                 loop.npos ||
             loop.find(g_flags.executable_path + " $local_target") !=
                 loop.npos);
        if (complete) {
          const auto begin = start + marker.size();
          const auto end = loop.find("' ;;", begin);
          complete = end != loop.npos;
          if (complete) {
            const auto list = std::string_view(loop).substr(begin, end - begin);
            for (auto name : WordScanner(list)) {
              if (name == ".")
                continue;
              if (name.empty() || name.front() == '-' || name.front() == '/' ||
                  name.find("..") != name.npos ||
                  name.find_first_not_of(
                      "abcdefghijklmnopqrstuvwxyz"
                      "ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_./+-") !=
                      name.npos) {
                complete = false;
                continue;
              }
              auto child = command;
              child.cmd = child.display_cmd =
                  g_flags.executable_path + " -C " + std::string(name) + " all";
              if (!ChildDatabase(child))
                complete = false;
            }
          }
        }
        if (local_ok && complete)
          continue;
      }
      ++report.skipped;
      auto text = std::string_view(command.display_cmd);
      if (text.empty())
        text = command.cmd;
      // A separate dependency-file rename or object strip is not a
      // second compilation of the same source.
      auto step = StripBuildProgress(TrimSpace(text), node.output.str());
      if ((commands.size() > 1 && HasPrefix(step, "cat ") &&
           step.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQR"
                                  "STUVWXYZ0123456789_./+- ") == step.npos) ||
          (HasPrefix(step, "mv -f ") && HasSuffix(step, ".Po") &&
           step.find(".Tpo ") != step.npos &&
           step.find_first_of(";&|$`") == step.npos) ||
          step == "strip -x " + node.output.str())
        continue;
      bool possible = recursive || HasSuffix(node.output.str(), ".o") ||
                      HasSuffix(node.output.str(), ".obj") ||
                      PossibleCompileSwitch(text);
      if (possible && !explicit_file) {
        ++report.probable;
        const char* why = recursive ? "unresolved submake"
                                    : "unsupported compiler or shell syntax";
        if (g_flags.check_deps && g_flags.json)
          report.records.push_back(
              "{\"target\":" + JsonString(node.output.str()) +
              ",\"status\":\"skipped\",\"reason\":" + JsonString(why) + "," +
              Location(node.rule_loc) + "}");
        else
          fprintf(stderr, "%s: %s\n", Display(node.output.str()).c_str(), why);
      }
      continue;
    }
    ++report.compiled;
    if (g_flags.compdb) {
      report.records.push_back(
          "{\"directory\":" +
          JsonString(std::filesystem::current_path().string()) +
          ",\"file\":" + JsonString(action.source) +
          ",\"output\":" + JsonString(action.output) +
          ",\"arguments\":" + Array(action.arguments) + "}");
    } else if (!explicit_file) {
      CheckDependencies(node, action, false);
    } else if (Path(action.output) == Path(node.output.str())) {
      explicit_action.source = action.source;
      explicit_action.arguments = std::move(action.arguments);
    }
  }
  if (explicit_file) {
    explicit_action.output = node.output.str();
    node.depfile_var->Eval(ev, &explicit_action.depfile);
    CheckDependencies(node, explicit_action, true);
  }
}

int FinishInspection() {
  auto& report = Report();
  if (!report.ancestors.empty()) {
    fprintf(report.stream, "%zu %zu %zu \n", report.submakes_left,
            report.skipped, report.probable);
    for (const auto& record : report.records)
      fprintf(report.stream, "%s\n", record.c_str());
    return 0;
  }
  const size_t verified =
      g_flags.compdb ? report.compiled : report.checked - report.suspicious;
  const size_t candidates =
      report.probable +
      (g_flags.compdb ? report.compiled : report.checked + report.unknown);
  const size_t percent = candidates ? (100 * verified) / candidates : 0;
  const bool incomplete =
      (g_flags.strict_coverage && (!verified || verified != candidates)) ||
      percent < static_cast<size_t>(g_flags.minimum_coverage);
  if (g_flags.check_deps || g_flags.compdb)
    fprintf(
        stderr,
        "Compiler coverage %zu/%zu (%zu%%), %zu suspected stale records%s\n",
        verified, candidates, percent, report.suspicious,
        incomplete ? " — incomplete" : "");
  if (g_flags.compdb) {
    if (g_flags.recursive_compdb && !verified && report.probable) {
      fprintf(stderr,
              "No compile actions resolved. Run --compdb in the "
              "build subdirectory with its compile goals.\n");
      return 2;
    }
    if (incomplete)
      return 2;
    std::sort(report.records.begin(), report.records.end());
    WriteDatabase(Array(report.records, false));
    fprintf(stderr,
            "%zu compile actions, %zu other or unsupported commands skipped\n",
            report.compiled, report.skipped);
    return 0;
  }
  if (g_flags.check_deps) {
    std::string ninja_status = "not_requested", details;
    if (g_flags.ninja_missingdeps) {
      ninja_status = "stale_graph";
      if (!report.regenerate) {
#ifdef OMKTR_NINJA_EXECUTABLE
        const auto binary = ShellQuote(OMKTR_NINJA_EXECUTABLE);
#else
        const std::string binary = "ninja";
#endif
        const auto command = binary + " -f " + ShellQuote(GetNinjaFilename()) +
                             " -t missingdeps";
        int status = RunCommand("/bin/sh", "-c", command,
                                RedirectStderr::STDOUT, &details, false);
        ninja_status = !WIFEXITED(status)         ? "unavailable"
                       : WEXITSTATUS(status) == 0 ? "clear"
                       : WEXITSTATUS(status) == 3 ? "missing"
                                                  : "unavailable";
      }
      if (!g_flags.json)
        printf("Ninja missingdeps (%s)\n%s", ninja_status.c_str(),
               details.c_str());
    }
    if (g_flags.json) {
      fprintf(report.stream,
              "{\"schema\":1,\"checks\":%s,\"checked\":%zu,\"missing\":%zu,"
              "\"unknown\":%zu,\"skipped\":%zu,\"probable_skipped\":%zu,"
              "\"suspicious\":%zu,"
              "\"compiler_candidates\":%zu,\"coverage_percent\":%zu,"
              "\"ninja_missingdeps\":%s,\"ninja_diagnostics\":%s}\n",
              Array(report.records, false).c_str(), report.checked,
              report.missing, report.unknown, report.skipped, report.probable,
              report.suspicious, candidates, percent,
              JsonString(ninja_status).c_str(), JsonString(details).c_str());
    } else {
      printf(
          "%zu checked, %zu missing, %zu unknown, %zu other or unsupported "
          "commands skipped\n",
          report.checked, report.missing, report.unknown, report.skipped);
    }
    if (ninja_status == "missing")
      return 1;
    if (!report.missing && g_flags.ninja_missingdeps && ninja_status != "clear")
      return 2;
    return report.missing                                    ? 1
           : incomplete || report.unknown || !report.checked ? 2
                                                             : 0;
  }
  std::string ninja;
  if (g_flags.generate_ninja && !report.regenerate &&
      report.missing_output_directory) {
    ninja = "Ninja dry run skipped to avoid creating output directories.\n";
  } else if (g_flags.generate_ninja && !report.regenerate) {
    // Match the launcher on systems where "ninja" can be an alternative
    // pointing back to Openmktr. The configured path is a single argument.
#ifdef OMKTR_NINJA_EXECUTABLE
    const auto command =
        ShellQuote(OMKTR_NINJA_EXECUTABLE) + " -n -d explain -f ";
#else
    constexpr auto command = "ninja -n -d explain -f ";
#endif
    const int status =
        RunCommand("/bin/sh", "-c", command + ShellQuote(GetNinjaFilename()),
                   RedirectStderr::STDOUT, &ninja, false);
    if (!WIFEXITED(status) || WEXITSTATUS(status))
      ninja = "Ninja dry run unavailable\n" + ninja;
  }
  if (g_flags.json) {
    fprintf(report.stream,
            "{\"schema\":1,\"jobs\":%d,\"regeneration_required\":%s,\"ninja\":%"
            "s,\"scheduler\":%s,\"targets\":%s}\n",
            g_flags.num_jobs,
            !g_flags.generate_ninja ? "null"
            : report.regenerate     ? "true"
                                    : "false",
            JsonString(ninja).c_str(),
            !g_flags.generate_ninja                         ? "\"direct\""
            : report.regenerate                             ? "\"stale_graph\""
            : HasPrefix(ninja, "Ninja dry run unavailable") ? "\"unknown\""
            : ninja.find("no work to do") != ninja.npos ? "\"current\""
                                                        : "\"work_planned\"",
            Array(report.records, false).c_str());
  } else if (!ninja.empty()) {
    printf("Ninja scheduler (dry run):\n%s\n", ninja.c_str());
  }
  return 0;
}
