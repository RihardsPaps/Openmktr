// SPDX-License-Identifier: MPL-2.0
// Copyright 2026 Openmktr contributors

#include "inspection.h"

#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <unordered_set>

#include "command.h"
#include "dep.h"
#include "eval.h"
#include "flags.h"
#include "json_string.h"
#include "log.h"
#include "ninja.h"
#include "process.h"
#include "rule.h"
#include "session.h"
#include "strutil.h"
#include "var.h"

namespace {
using Strings = std::vector<std::string>;

struct Inspection {
  FILE* stream = stdout;
  Strings records;
  size_t checked = 0, missing = 0, unknown = 0, skipped = 0;
  bool regenerate = true;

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
  return std::filesystem::absolute(name).lexically_normal().string();
}

// Never evaluate text from compiler outputs. Parse a single literal Make
// dependency record, including escaped blanks, continuations and -MP stubs.
bool ReadDependencies(const std::string& path,
                      const std::string& output,
                      Strings* inputs) {
  int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0)
    return false;
  struct stat st;
  if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
      st.st_size > 16 * 1024 * 1024) {
    close(fd);
    return false;
  }
  std::string text(st.st_size, '\0');
  for (size_t offset = 0; offset < text.size();) {
    ssize_t n =
        HANDLE_EINTR(read(fd, text.data() + offset, text.size() - offset));
    if (n <= 0) {
      close(fd);
      return false;
    }
    offset += n;
  }
  close(fd);
  text += '\n';
  std::string word;
  bool rhs = false, match = false;
  auto flush = [&] {
    if (word.empty())
      return;
    if (!rhs)
      match |= Path(word) == Path(output);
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
  return !inputs->empty();
}

void CheckDependencies(const DepNode& node,
                       const CompileAction& action,
                       bool explicit_depfile) {
  auto& report = Report();
  const std::string& file = action.depfile;
  Strings inputs;
  const bool known = !file.empty() && file != "-" &&
                     ReadDependencies(file, action.output, &inputs);
  const bool inferred =
      g_flags.generate_ninja && (explicit_depfile || g_flags.detect_depfiles ||
                                 g_flags.GraphOptimizationEnabled("depfiles"));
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
    report.missing += missing.size();
  } else {
    ++report.unknown;
  }
  const std::string target = node.lexical_output.str();
  if (g_flags.json) {
    report.records.push_back(
        "{\"target\":" + JsonString(target) +
        ",\"depfile\":" + JsonString(file) + ",\"status\":" +
        JsonString(!known            ? "unknown"
                   : missing.empty() ? "covered"
                                     : "missing") +
        ",\"ninja_depfiles_enabled\":" + (inferred ? "true" : "false") +
        ",\"missing\":" + Array(missing) + "," + Location(node.rule_loc) + "}");
    return;
  }
  if (!known)
    printf("%s: unknown, %s\n", target.c_str(),
           file.empty()
               ? "no compiler dependency output (use -MMD -MF FILE)"
               : ("cannot read matching dependencies from " + file).c_str());
  for (const auto& name : missing)
    printf("%s:%d: %s: missing Make prerequisite %s (from %s)\n",
           node.rule_loc.filename ? node.rule_loc.filename : "<input>",
           node.rule_loc.lineno, target.c_str(), name.c_str(), file.c_str());
  if (!missing.empty())
    printf(
        "  Suggested Makefile change: -include %s%s\n", file.c_str(),
        inferred ? " (Ninja depfile support is enabled for this build)" : "");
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

// Completion runs automatically in potentially untrusted directories. Only
// consider literal rule labels in a bounded regular file. Do not parse Make
// expressions, includes, shell commands, or recipe bodies.
int CompleteTargets(const char* filename) {
  if (!filename)
    return 0;
  int fd = open(filename, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0)
    return 0;
  struct stat metadata;
  if (fstat(fd, &metadata) || !S_ISREG(metadata.st_mode) ||
      metadata.st_size > 4 * 1024 * 1024) {
    close(fd);
    return 0;
  }
  FILE* stream = fdopen(fd, "r");
  if (!stream) {
    close(fd);
    return 0;
  }
  std::set<std::string> labels;
  char line[4096];
  bool continuation = false;
  while (fgets(line, sizeof(line), stream)) {
    std::string_view value(line);
    bool skip = continuation || value.empty() || value[0] == '\t';
    continuation = !HasSuffix(value, "\n") || HasSuffix(value, "\\\n");
    auto colon = value.find_first_of("#:=$;");
    if (skip || colon == value.npos || value[colon] != ':' ||
        HasPrefix(value.substr(colon), ":="))
      continue;
    for (auto word : WordScanner(value.substr(0, colon))) {
      if (word.front() == '-' || word.front() == '.' ||
          word.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRS"
                                 "TUVWXYZ0123456789_./+-") != word.npos)
        continue;
      labels.emplace(word);
    }
  }
  fclose(stream);
  for (const auto& label : labels)
    puts(label.c_str());
  return 0;
}

int PrintCompletion(const char* shell) {
  if (!strcmp(shell, "fish")) {
    puts(
        "complete -c omktr -f -a 'build (command omktr --complete)'\n"
        "complete -c omktr -l targets -l explain -l check-deps -l compdb -l "
        "profile -l help");
  } else if (!strcmp(shell, "zsh")) {
    puts(
        "#compdef omktr\n"
        "local -a goals\n"
        "goals=(build --targets --explain --check-deps --compdb --profile "
        "--help "
        "\"${(@f)$(command omktr --complete)}\")\ncompadd -- \"$goals[@]\"");
  } else {
    ERROR("--completion expects fish or zsh");
  }
  return 0;
}

// Makefile $(info) and parser messages must not corrupt machine output.
void ReserveDiagnosticOutput() {
  fflush(stdout);
  int fd = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
  if (fd < 0 || !(Report().stream = fdopen(fd, "w")) ||
      dup2(STDERR_FILENO, STDOUT_FILENO) < 0)
    PERROR("reserve JSON output");
}

void PrintTargets(Evaluator* ev) {
  struct Entry {
    const Rule* rule = nullptr;
    Strings normal, order;
    bool phony = false;
  };
  std::map<std::string, Entry> entries;
  std::string goal = ev->EvalVar(Intern(".DEFAULT_GOAL"));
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
      if (goal.empty())
        goal = output.str();
      auto& entry = entries[output.str()];
      if (!entry.rule || !rule->cmds.empty() || entry.rule->cmds.empty())
        entry.rule = rule;
      for (Symbol input : rule->inputs)
        entry.normal.push_back(input.str());
      for (Symbol input : rule->order_only_inputs)
        entry.order.push_back(input.str());
    }
  }

  Strings records;
  if (g_flags.print_database)
    puts("# Make data base, printed by omktr\n\n# Files\n");
  for (const auto& [name, entry] : entries) {
    const Rule& rule = *entry.rule;
    if (g_flags.json) {
      records.push_back("{\"name\":" + JsonString(name) + "," +
                        Location(rule.loc) +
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
      puts(name.c_str());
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

void InspectNode(const DepNode& node,
                 const char* reason,
                 const std::vector<Command>& commands,
                 const std::vector<std::string>& causes,
                 Evaluator* ev) {
  auto& report = Report();
  if (!g_flags.compdb && !g_flags.check_deps) {
    Strings deps, order, recipes;
    for (const auto& dep : node.deps)
      deps.push_back(dep.first.str());
    for (const auto& dep : node.order_onlys)
      order.push_back(dep.first.str());
    for (const Command& command : commands)
      recipes.push_back(command.cmd);
    auto loc = node.rule_loc.filename ? node.rule_loc : node.loc;
    report.records.push_back(
        "{\"target\":" + JsonString(node.lexical_output.str()) + "," +
        Location(loc) + ",\"decision\":" + JsonString(reason) +
        ",\"outdated_prerequisites\":" + Array(causes) + ",\"prerequisites\":" +
        Array(deps) + ",\"order_only\":" + Array(order) +
        ",\"commands\":" + Array(recipes) + "}");
    return;
  }
  bool explicit_file = g_flags.check_deps && node.depfile_var;
  for (const Command& command : commands) {
    CompileAction action;
    if (!ParseCompileAction(command.cmd, &action)) {
      ++report.skipped;
      continue;
    }
    if (g_flags.compdb) {
      report.records.push_back(
          "{\"directory\":" +
          JsonString(std::filesystem::current_path().string()) +
          ",\"file\":" + JsonString(action.source) +
          ",\"output\":" + JsonString(action.output) +
          ",\"arguments\":" + Array(action.arguments) + "}");
    } else if (!explicit_file) {
      CheckDependencies(node, action, false);
    }
  }
  if (explicit_file) {
    CompileAction action;
    action.output = node.output.str();
    node.depfile_var->Eval(ev, &action.depfile);
    CheckDependencies(node, action, true);
  }
}

int FinishInspection() {
  auto& report = Report();
  if (g_flags.compdb) {
    std::sort(report.records.begin(), report.records.end());
    WriteDatabase(Array(report.records, false));
    fprintf(stderr,
            "%zu compile actions, %zu other or unsupported commands skipped\n",
            report.records.size(), report.skipped);
    return 0;
  }
  if (g_flags.check_deps) {
    if (g_flags.json) {
      fprintf(report.stream,
              "{\"schema\":1,\"checks\":%s,\"checked\":%zu,\"missing\":%zu,"
              "\"unknown\":%zu,\"skipped\":%zu}\n",
              Array(report.records, false).c_str(), report.checked,
              report.missing, report.unknown, report.skipped);
    } else {
      printf(
          "%zu checked, %zu missing, %zu unknown, %zu other or unsupported "
          "commands skipped\n",
          report.checked, report.missing, report.unknown, report.skipped);
    }
    return report.missing ? 1 : report.unknown || !report.checked ? 2 : 0;
  }
  std::string ninja;
  if (g_flags.generate_ninja && !report.regenerate) {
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
            "s,\"targets\":%s}\n",
            g_flags.num_jobs,
            !g_flags.generate_ninja ? "null"
            : report.regenerate     ? "true"
                                    : "false",
            JsonString(ninja).c_str(), Array(report.records, false).c_str());
  } else if (!ninja.empty()) {
    printf("Ninja scheduler (dry run):\n%s\n", ninja.c_str());
  }
  return 0;
}
