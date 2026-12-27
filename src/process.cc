// FORK MODIFICATION NOTICE (2026)
// Preserve symlink traversal when probing target-local PATH components.
// Honor target-local search paths and return Make-compatible launch errors.
// Advertise a lazily created FIFO to GNU submakes at process launch.
// Synthesize missing PWD only in the direct child's environment.
// Launch literal compiler recipes, including quoted depfile paths, directly.
// Forward pipe jobserver descriptors only to recursive recipe children.
// Avoid redundant shells for archive creation, queries and env interpreters.
// Dispatch literal utility paths and system queries directly.
// Preserve cd and OLDPWD for literal same-directory utility invocations.
// Handle literal quoted words, trailing stderr suppression and inherited PWD.
// Dispatch literal utilities without a shell when PATH and PWD agree.
// Spawn literal recursive invocations directly under the same job lease.
// Grow the ready queue worker pool only on admission to real shell work.
// Use the same shell no-op predicate as the direct executor.
// Share complete writes for oversized shell scripts with graph publication.
// Keep capture pipes separate from closed standard descriptors during spawn.
// Centralize spawn error checks and let each temporary recipe be removed once.
// Own invocation state and publish coherent generations with typed freshness.
// Extract process supervision from filesystem observation. Reap failed
// launches and return job leases on infrastructure errors; preserve shell
// execution, streaming output, cancellation, and cleanup behavior.
// Changed by the Openmktr fork, maintained by Rihards Paps and Haralds Paps.
// Upstream material retains Apache-2.0 terms. Fork changes are covered by
// MPL-2.0; see docs/LICENSING.md and NOTICE. Original notices follow.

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

#include "process.h"
#include "session.h"

#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <spawn.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__linux__)
#include <sys/syscall.h>
#endif
#include <algorithm>
#include <atomic>
#include <optional>
#include <system_error>
#include <unordered_set>

#include "fileutil.h"
#include "flags.h"
#include "graph_optimization.h"
#include "jobserver.h"
#include "log.h"
#include "stats.h"
#include "strutil.h"

extern char** environ;

namespace {

struct LiteralCommand {
  std::string storage;
  bool missing_program = false;
  std::string corrected_pwd;
  std::string oldpwd;
  const char* directory = nullptr;
  std::vector<char*> environment;
  std::vector<char*> args;
  bool discard_stderr = false;
};

bool LiteralCharacter(char c) {
  return ('a' <= c && c <= 'z') || ('A' <= c && c <= 'Z') ||
         ('0' <= c && c <= '9') || (c && strchr("_./-+=,:@%", c));
}

// Keep the selected interpreter and its PATH lookup. Only remove the
// outer sh that quotes the complete command for a literal env invocation.
bool EnvInterpreter(std::string_view shell, std::string_view cmd) {
  constexpr std::string_view prefix = "/usr/bin/env ";
  if (!HasPrefix(shell, prefix))
    return false;
  shell.remove_prefix(prefix.size());
  return !shell.empty() && shell.front() != '-' &&
         shell.find('=') == shell.npos &&
         std::all_of(shell.begin(), shell.end(), LiteralCharacter) &&
         cmd.find("$$") == cmd.npos && cmd.find('\0') == cmd.npos;
}

// Split a literal default from a captured shell query.
// Leave echo options, escapes, substitutions and compound defaults to sh.
std::optional<std::string_view> ExtractLiteralDefault(std::string_view* cmd) {
  constexpr std::string_view marker = " || echo \"";
  if (cmd->empty() || cmd->back() != '"')
    return {};
  const size_t pos = cmd->rfind(marker);
  if (pos == cmd->npos || pos + marker.size() == cmd->size())
    return {};
  auto text = cmd->substr(pos + marker.size());
  text.remove_suffix(1);
  if ((HasPrefix(text, "-") && text.find_first_not_of("nEe", 1) == text.npos) ||
      !std::all_of(text.begin(), text.end(),
                   [](char c) { return c == ' ' || LiteralCharacter(c); }))
    return {};
  *cmd = cmd->substr(0, pos);
  return text;
}

bool AddChildDirectory(posix_spawn_file_actions_t* actions, const char* path) {
  // Available on musl and glibc since 2.29. Keep the shell fallback on
  // targets lacking this extension.
#if defined(__linux__) && defined(_GNU_SOURCE) && \
    (!defined(__GLIBC__) || __GLIBC__ * 100 + __GLIBC_MINOR__ >= 229)
  return posix_spawn_file_actions_addchdir_np(actions, path) == 0;
#else
  (void)actions;
  (void)path;
  return false;
#endif
}

// Accept literal words, optionally following cd to the working directory.
// Leave substitutions, globs and other compound commands to the shell.
bool LiteralArguments(std::string_view cmd,
                      char* const* environment,
                      int make_level,
                      LiteralCommand* result) {
  std::string_view directory;
  if (HasPrefix(cmd, "cd /")) {
    const size_t end = cmd.find(" && ", 3);
    if (end == cmd.npos)
      return false;
    directory = cmd.substr(3, end - 3);
    if (!std::all_of(directory.begin(), directory.end(), LiteralCharacter))
      return false;
    cmd.remove_prefix(end + 4);
  }
  const auto program = cmd.substr(0, cmd.find_first_of(" \t"));
  const auto& exe = g_flags.executable_path;
  const bool recursive =
      make_level >= 0 && !exe.empty() && exe.front() == '/' && program == exe;
  if (program == exe && (!recursive || !directory.empty()))
    return false;
  // A slash before any '=' identifies an external program, not a shell
  // assignment like VAR=/path. Keep bare names on an explicit allowlist
  // to avoid dispatching builtins or reserved words.
  const bool explicit_path = program.find('/') < program.find('=');
  if (!explicit_path && program.find('=') != program.npos)
    return false;
  if (!explicit_path && program != "cmake" && program != "mkdir" &&
      program != "rmdir" && program != "touch" && program != "cp" &&
      program != "mv" && program != "ln" && program != "rm" &&
      program != "cat" && program != "find" && program != "getconf" &&
      program != "ls" && program != "uname" && program != "ar" &&
      program != "pkg-config" && !HasSuffix(program, ".sh") &&
      !IsCompilerDriverName(UnversionedToolName(program)))
    return false;
  if (!recursive) {
    for (std::string_view suffix : {" 2> /dev/null", " 2>/dev/null"}) {
      if (HasSuffix(cmd, suffix)) {
        cmd.remove_suffix(suffix.size());
        result->discard_stderr = true;
        break;
      }
    }
  }
  std::string& storage = result->storage;
  storage = cmd;
  bool between = true;
  for (size_t i = 0; i < storage.size(); ++i) {
    char& c = storage[i];
    if (c == ' ' || c == '\t') {
      c = '\0';
      between = true;
      continue;
    }
    if (between && i + 1 < cmd.size() && c == '\\' && cmd[i + 1] == '\n') {
      ++i;
      continue;
    }
    // Complete single-quoted words (including generated -MF paths) are
    // literal. Double quotes still allow substitutions and backslashes.
    if (between && (c == '"' || c == '\'')) {
      constexpr char single_quotes[] = "'\n";
      constexpr char double_quotes[] = "\"$\\`\n";
      // Include the terminating NUL in each set of rejected characters.
      const auto end =
          c == '\''
              ? cmd.find_first_of(single_quotes, i + 1, sizeof(single_quotes))
              : cmd.find_first_of(double_quotes, i + 1, sizeof(double_quotes));
      if (end == cmd.npos || cmd[end] != c ||
          (end + 1 < cmd.size() && cmd[end + 1] != ' ' && cmd[end + 1] != '\t'))
        return false;
      result->args.push_back(&storage[i + 1]);
      storage[end] = '\0';
      i = end;
      continue;
    }
    if (!LiteralCharacter(c))
      return false;
    if (between)
      result->args.push_back(&c);
    between = false;
  }
  if (result->args.empty() || result->args.front() != program)
    return false;
  result->args.push_back(nullptr);

  const char* pwd = nullptr;
  const char* path = nullptr;
  char* const* env = environment;
  for (; *env; ++env) {
    if (!strncmp(*env, "PWD=", 4))
      pwd = *env + 4;
    if (!strncmp(*env, "PATH=", 5))
      path = *env + 5;
    if (!recursive && !strncmp(*env, "BASH_FUNC_", 10))
      return false;
  }
  if (!recursive) {
    // posix_spawnp searches the parent's PATH, not the supplied envp.
    // Leave a replaced/unset PATH or shell-specific search syntax to sh.
    const char* search = getenv("PATH");
    if (!path || !*path || (!explicit_path && strchr(path, '%')))
      return false;
    if (!explicit_path && (!search || strcmp(path, search))) {
      // Never spawn through the parent's PATH for a target-local override.
      // Let the shell handle executable files, permission errors and scripts.
      std::string_view rest(path);
      for (;;) {
        auto end = rest.find(':');
        auto dir = rest.substr(0, end);
        std::string file(dir);
        if (!file.empty())
          file += '/';
        file += program;
        if (!access(file.c_str(), F_OK) || errno != ENOENT)
          return false;
        if (end == rest.npos)
          break;
        rest.remove_prefix(end + 1);
      }
      result->missing_program = true;
    }
  }
  char cwd[PATH_MAX];
  if (!getcwd(cwd, sizeof(cwd)) || (!directory.empty() && directory != cwd))
    return false;
  if (pwd && strcmp(pwd, cwd)) {
    // After -C or a caller's chdir, sh corrects a stale inherited PWD.
    // Preserve logical symlink paths, explicit overrides and environ itself.
    const char* inherited = getenv("PWD");
    struct stat previous, current;
    if (!inherited || inherited[0] != '/' || strcmp(pwd, inherited) ||
        stat(inherited, &previous) || stat(".", &current) ||
        (previous.st_dev == current.st_dev &&
         previous.st_ino == current.st_ino))
      return false;
  } else if (pwd && directory.empty()) {
    return true;
  }
  // sh initializes a missing PWD even in a clean environment. Keep the
  // caller's envp intact if spawn fails and sh must interpret the command.
  result->environment.reserve(env - environment + 3);
  for (auto entry = environment; *entry; ++entry) {
    if (strncmp(*entry, "PWD=", 4) &&
        (directory.empty() || strncmp(*entry, "OLDPWD=", 7)))
      result->environment.push_back(*entry);
  }
  result->corrected_pwd = std::string("PWD=") + cwd;
  result->environment.push_back(result->corrected_pwd.data());
  if (!directory.empty()) {
    // Even a cd to the same path sets OLDPWD and checks permissions.
    result->directory = result->corrected_pwd.data() + 4;
    result->oldpwd = std::string("OLDPWD=") + cwd;
    result->environment.push_back(result->oldpwd.data());
  }
  result->environment.push_back(nullptr);
  return true;
}

constexpr int kBuildSignals[] = {SIGHUP, SIGINT, SIGQUIT, SIGTERM};
std::atomic<int> build_signal{0};
static_assert(std::atomic<int>::is_always_lock_free);
bool build_signals_active = false;

}  // namespace

ScopedBuildSignals::ScopedBuildSignals() {
  build_signal.store(0, std::memory_order_relaxed);
  for (int sig : kBuildSignals) {
    struct sigaction previous;
    if (sigaction(sig, nullptr, &previous) != 0)
      PERROR("sigaction failed");
    previous_.push_back(previous);
    if (previous.sa_handler == SIG_IGN)
      continue;
    struct sigaction action = {};
    sigemptyset(&action.sa_mask);
    action.sa_handler = [](int signal) {
      build_signal.store(signal, std::memory_order_relaxed);
    };
    if (sigaction(sig, &action, nullptr) != 0)
      PERROR("sigaction failed");
  }
  build_signals_active = true;
}

ScopedBuildSignals::~ScopedBuildSignals() {
  build_signals_active = false;
  for (size_t i = 0; i < previous_.size(); ++i)
    if (sigaction(kBuildSignals[i], &previous_[i], nullptr) != 0)
      PERROR("sigaction failed");
  build_signal.store(0, std::memory_order_relaxed);
}

int GetBuildSignal() {
  const int signal = build_signal.load(std::memory_order_relaxed);
  const auto* session = BuildSession::Active();
  return signal ? signal : session ? session->cancellation() : 0;
}
void CancelBuildProcesses() {
  BuildSession::Current().Cancel(SIGTERM);
}

namespace {

// Every partially constructed launch has one owner. In particular, failures
// after spawn reap the child before its job lease can be returned.
struct ProcessResources {
  int pipe[2] = {-1, -1};
  posix_spawn_file_actions_t actions;
  posix_spawnattr_t attributes;
  bool actions_ready = false;
  bool attributes_ready = false;
  pid_t child = -1;
  bool process_group = false;
  std::string script;
  std::string cleanup_output;
  std::string output_stamp;
  int script_fd = -1;
  int process_fd = -1;

  ~ProcessResources() {
    const int saved_errno = errno;
    if (child > 0) {
      kill(process_group ? -child : child, SIGKILL);
      int status;
      while (waitpid(child, &status, 0) < 0 && errno == EINTR) {
      }
      if (!cleanup_output.empty())
        DeleteChangedOutput(cleanup_output, output_stamp);
    }
    for (int fd : pipe)
      if (fd >= 0)
        close(fd);
    if (script_fd >= 0)
      close(script_fd);
    if (process_fd >= 0)
      close(process_fd);
    if (attributes_ready)
      posix_spawnattr_destroy(&attributes);
    if (actions_ready)
      posix_spawn_file_actions_destroy(&actions);
    if (!script.empty())
      unlink(script.c_str());
    errno = saved_errno;
  }
};

void CheckProcessCall(int error, const char* operation) {
  if (error)
    throw std::system_error(error, std::generic_category(), operation);
}

int RunCommandImpl(const std::string& shell,
                   const std::string& shellflag,
                   const std::string& cmd,
                   RedirectStderr redirect_stderr,
                   std::string* s,
                   bool acquire_job_token,
                   const std::function<void(std::string_view)>& on_output,
                   int make_level,
                   const std::vector<std::string>* extra_env,
                   const std::vector<std::string>* unset_env,
                   std::string_view cleanup_output,
                   bool* child_interrupted,
                   const std::function<void()>& admitted,
                   bool recursive) {
  if (GetBuildSignal() != 0)
    return GetBuildSignal();
  // Kbuild uses thousands of dummy recipes. A bare ':' or a single-line
  // comment needs no process or jobserver token for the default interpreter.
  // Custom interpreters and flags can have observable behavior.
  if (IsShellNoop(shell, shellflag, cmd) ||
      (shell == "/bin/sh" && shellflag == "-c" && HasPrefix(cmd, "#") &&
       cmd.find('\n') == cmd.npos))
    return 0;

  // A recipe owns one jobserver slot while its shell runs. Pass that slot to
  // nested Kati processes started indirectly by scripts or configure tests.
  // An explicitly recursive boundary can pass along an inherited reservation
  // without taking an additional FIFO token.
  ProcessLease admission;
  if (!admission)
    return GetBuildSignal();
  JobLease job(acquire_job_token);
  if (GetBuildSignal() != 0) {
    return GetBuildSignal();
  }
  if (admitted)
    admitted();
  ScopedFilesystemEffect effect;
  ProcessResources resources;
  const char* fifo = getenv("KATI_JOBSERVER_FIFO");
  const bool forward_slot = (fifo != nullptr && *fifo != '\0') ||
                            getenv("KATI_JOBSERVER_RESERVED") != nullptr;
  const std::string reserved_env =
      forward_slot ? std::string("KATI_JOBSERVER_RESERVED=") +
                         (job.reserved() ? "1" : "0")
                   : "";
  std::vector<char*> child_env;
  std::string makeflags, mflags;
  const std::string level_env = "MAKELEVEL=" + std::to_string(make_level);
  const bool custom_env = forward_slot || make_level >= 0 ||
                          extra_env != nullptr || unset_env != nullptr;
  if (custom_env) {
    std::unordered_set<std::string_view> replaced;
    replaced.reserve((extra_env ? extra_env->size() : 0) +
                     (unset_env ? unset_env->size() : 0));
    if (extra_env)
      child_env.reserve(extra_env->size() + 3);
    if (extra_env != nullptr)
      for (const std::string& entry : *extra_env)
        replaced.insert(std::string_view(entry).substr(0, entry.find('=')));
    if (unset_env != nullptr)
      for (const std::string& name : *unset_env)
        replaced.insert(name);
    // Automatic jobs defer FIFO creation until the first real command.
    // MAKEFLAGS can be inherited or supplied by a recursive recipe. Only
    // update a job count in the options, never a user variable after "--".
    auto append = [&](std::string_view entry) {
      if (fifo && *fifo && g_flags.automatic_jobs &&
          g_flags.jobserver_auth.empty() &&
          (HasPrefix(entry, "MAKEFLAGS=") || HasPrefix(entry, "MFLAGS="))) {
        auto options = entry.substr(entry.find('=') + 1);
        options = options.substr(0, options.find(" -- "));
        if (options.find("--jobserver-auth=") == options.npos) {
          auto& flags = HasPrefix(entry, "MAKEFLAGS=") ? makeflags : mflags;
          const std::string jobs = "-j" + std::to_string(g_flags.num_jobs);
          for (auto word : WordScanner(options)) {
            if (word == jobs) {
              flags = entry;
              flags.insert(word.data() - entry.data(),
                           "--jobserver-auth=fifo:" + std::string(fifo) + " ");
              child_env.push_back(flags.data());
              return;
            }
          }
        }
      }
      child_env.push_back(const_cast<char*>(entry.data()));
    };
    for (char** entry = environ; *entry != nullptr; ++entry) {
      const std::string_view inherited(*entry);
      if (replaced.count(inherited.substr(0, inherited.find('='))) != 0)
        continue;
      if (forward_slot && strncmp(*entry, "KATI_JOBSERVER_RESERVED=", 24) == 0)
        continue;
      if (make_level >= 0 && strncmp(*entry, "MAKELEVEL=", 10) == 0)
        continue;
      append(inherited);
    }
    if (forward_slot)
      child_env.push_back(const_cast<char*>(reserved_env.c_str()));
    if (make_level >= 0)
      child_env.push_back(const_cast<char*>(level_env.c_str()));
    if (extra_env != nullptr) {
      for (const std::string& entry : *extra_env) {
        // Reservation ownership is assigned above for this particular child.
        // A make export must not add a second, stale copy of the variable.
        if (forward_slot && HasPrefix(entry, "KATI_JOBSERVER_RESERVED="))
          continue;
        append(entry);
      }
    }
    child_env.push_back(nullptr);
  }
  // Linux also limits each individual argument (MAX_ARG_STRLEN), even when
  // the complete argv and environment fit within ARG_MAX.  Generated recipes
  // can exceed that limit.  Source a private temporary file inside the same
  // shell so flags, variables, and control flow retain their usual meaning.
  std::string& recipe_path = resources.script;
  std::string recipe_command;
  if (cmd.size() > kRecipeArgumentLimit) {
    char path[] = "/tmp/omktr-recipe-XXXXXX";
    int& fd = resources.script_fd;
#if defined(__linux__)
    fd = mkostemp(path, O_CLOEXEC);
#else
    fd = mkstemp(path);
#endif
    if (fd < 0)
      CheckProcessCall(errno, "mkstemp failed");
    recipe_path = path;
    if (!WriteGraphBytes(fd, cmd))
      CheckProcessCall(errno, "write recipe failed");
    const int close_result = close(fd);
    fd = -1;
    if (close_result != 0)
      CheckProcessCall(errno, "close recipe failed");
    recipe_command = ". " + recipe_path;
  }
  const std::string& shell_command = recipe_path.empty() ? cmd : recipe_command;
  const char* argv[] = {NULL, NULL, NULL, NULL};
  std::string cmd_with_shell;
  if (!IsSimpleRecipeShell(shell, shellflag)) {
    // A flag string can contain several shell words (for example -e -c),
    // quoting, or expansions. Let the POSIX shell parse those just as it did
    // in the generated invocation before the jobserver supervisor was added.
    std::string cmd_escaped = shell_command;
    EscapeShell(&cmd_escaped);
    cmd_with_shell = shell + " " + shellflag + " \"" + cmd_escaped + "\"";
    argv[0] = "/bin/sh";
    argv[1] = "-c";
    argv[2] = cmd_with_shell.c_str();
  } else {
    // If the shell isn't complicated, we don't need to wrap in /bin/sh
    argv[0] = shell.c_str();
    argv[1] = shellflag.c_str();
    argv[2] = shell_command.c_str();
  }

  auto& pipefd = resources.pipe;
#if defined(__linux__)
  // Parallel spawns must never inherit another recipe's pipe ends. Setting
  // FD_CLOEXEC after pipe() leaves a window where a sibling keeps the writer
  // alive, preventing EOF even after the intended child has exited.
  if (pipe2(pipefd, O_CLOEXEC) != 0)
    CheckProcessCall(errno, "pipe2 failed");
#else
  if (pipe(pipefd) != 0)
    CheckProcessCall(errno, "pipe failed");
  if (fcntl(pipefd[0], F_SETFD, FD_CLOEXEC) < 0 ||
      fcntl(pipefd[1], F_SETFD, FD_CLOEXEC) < 0)
    CheckProcessCall(errno, "fcntl(FD_CLOEXEC) failed");
#endif

  // pipe() can reuse closed standard descriptors. Spawn actions redirect and
  // close these ends in order, so a pipe at fd 1 or 2 could close its own
  // destination or be overwritten by the stderr action. Normal launches do
  // not need any extra descriptor operations.
  for (int& fd : pipefd) {
    if (fd > STDERR_FILENO)
      continue;
    const int relocated = fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    if (relocated < 0)
      CheckProcessCall(errno, "relocate capture pipe failed");
    close(fd);
    fd = relocated;
  }

  char* const* environment = custom_env ? child_env.data() : environ;
  LiteralCommand literal;
  bool direct = false;
  std::optional<std::string_view> fallback;
  if (shellflag == "-c" && recipe_path.empty()) {
    if (shell == "/bin/sh") {
      std::string_view query(cmd);
      if (make_level < 0 && s && !on_output && cleanup_output.empty())
        fallback = ExtractLiteralDefault(&query);
      direct = LiteralArguments(query, environment, make_level, &literal);
    } else if (EnvInterpreter(shell, cmd) &&
               LiteralArguments(shell, environment, make_level, &literal)) {
      literal.args.back() = const_cast<char*>(shellflag.c_str());
      literal.args.push_back(const_cast<char*>(cmd.c_str()));
      literal.args.push_back(nullptr);
      direct = true;
    }
  }
  const bool discard_stderr = direct && literal.discard_stderr;
  auto& action = resources.actions;
  auto prepare_actions = [&](RedirectStderr redirect) {
    CheckProcessCall(posix_spawn_file_actions_init(&action),
                     "posix_spawn_file_actions_init");
    resources.actions_ready = true;
    for (int fd : {g_flags.jobserver_read, g_flags.jobserver_write}) {
      if (fd < 0)
        continue;
      // dup2 to self clears FD_CLOEXEC in the spawn child only.
      CheckProcessCall(recursive
                           ? posix_spawn_file_actions_adddup2(&action, fd, fd)
                           : posix_spawn_file_actions_addclose(&action, fd),
                       "scope jobserver descriptors");
    }
    CheckProcessCall(posix_spawn_file_actions_addclose(&action, pipefd[0]),
                     "posix_spawn_file_actions_addclose");
    if (redirect == RedirectStderr::STDOUT) {
      CheckProcessCall(posix_spawn_file_actions_adddup2(&action, pipefd[1], 2),
                       "posix_spawn_file_actions_adddup2");
    } else if (redirect == RedirectStderr::DEV_NULL) {
      CheckProcessCall(posix_spawn_file_actions_addopen(&action, 2, "/dev/null",
                                                        O_WRONLY, 0),
                       "posix_spawn_file_actions_addopen");
    }
    CheckProcessCall(posix_spawn_file_actions_adddup2(&action, pipefd[1], 1),
                     "posix_spawn_file_actions_adddup2");
    CheckProcessCall(posix_spawn_file_actions_addclose(&action, pipefd[1]),
                     "posix_spawn_file_actions_addclose");
  };
  prepare_actions(discard_stderr ? RedirectStderr::DEV_NULL : redirect_stderr);

  auto& attr = resources.attributes;
  CheckProcessCall(posix_spawnattr_init(&attr), "posix_spawnattr_init");
  resources.attributes_ready = true;
  short flags = 0;
  if (build_signals_active) {
    // A signal addressed to Openmktr alone must reach all recipe descendants.
    // Recursive Openmktr jobs forward it to their own recipe groups in turn.
    flags |= POSIX_SPAWN_SETPGROUP;
    CheckProcessCall(posix_spawnattr_setpgroup(&attr, 0),
                     "posix_spawnattr_setpgroup");
    resources.process_group = true;
  }
#ifdef POSIX_SPAWN_USEVFORK
  flags |= POSIX_SPAWN_USEVFORK;
#endif

  CheckProcessCall(posix_spawnattr_setflags(&attr, flags),
                   "posix_spawnattr_setflags");

  pid_t& pid = resources.child;
  resources.cleanup_output = cleanup_output;
  resources.output_stamp =
      cleanup_output.empty() ? "" : GetOutputStamp(cleanup_output);
  RecordStatCounter("process_launch_attempts");
  char** launch = direct ? literal.args.data() : const_cast<char**>(argv);
  const bool utility = direct && launch[0] != g_flags.executable_path;
  int err = 0;
  char* const* launch_env =
      literal.environment.empty() ? environment : literal.environment.data();
  if (utility &&
      (!literal.directory || AddChildDirectory(&action, literal.directory)) &&
      (err = literal.missing_program
                 ? ENOENT
                 : posix_spawnp(&pid, launch[0], &action, &attr, launch,
                                launch_env)) == 0) {
    RecordStatCounter("process_direct_utilities");
  } else {
    // If the utility couldn't be launched, preserve shell diagnostics,
    // 126/127 status and interpreter fallback for scripts without a shebang.
    if (utility && err == ENOENT && !fallback && !discard_stderr &&
        redirect_stderr == RedirectStderr::NONE && !literal.directory) {
      fprintf(stderr, "omktr: %s: %s\n", launch[0], strerror(err));
      return 127 << 8;
    }
    if (utility) {
      launch = const_cast<char**>(argv);
      launch_env = environment;
    }
    fallback.reset();
    if (discard_stderr || literal.directory) {
      CheckProcessCall(posix_spawn_file_actions_destroy(&action),
                       "posix_spawn_file_actions_destroy");
      resources.actions_ready = false;
      prepare_actions(redirect_stderr);
    }
    err = posix_spawn(&pid, launch[0], &action, &attr, launch, launch_env);
  }
  if (err != 0) {
    if (err == E2BIG) {
      size_t argument_bytes = 0;
      for (char** argument = launch; *argument; ++argument)
        argument_bytes += strlen(*argument) + 1;
      size_t environment_bytes = 0;
      size_t largest_environment_entry = 0;
      for (char* const* entry = launch_env; *entry != nullptr; ++entry) {
        const size_t length = strlen(*entry) + 1;
        environment_bytes += length;
        largest_environment_entry = std::max(largest_environment_entry, length);
      }
      WARN(
          "posix_spawn: %s (arguments %zu bytes, environment %zu bytes, "
          "largest environment entry %zu bytes)",
          strerror(err), argument_bytes, environment_bytes,
          largest_environment_entry);
    } else {
      WARN("posix_spawn: %s", strerror(err));
    }
    pid = -1;
    // A launch failure is a recipe failure, not a process-wide exit. Returning
    // through the lease also lets recursive siblings recover shared capacity.
    return (err == ENOENT ? 127 : 126) << 8;
  }

  *child_interrupted = true;
  // Release launch-only allocations while the child is running, rather than
  // lengthening the interval between its completion and the next admission.
  err = posix_spawnattr_destroy(&attr);
  resources.attributes_ready = false;
  CheckProcessCall(err, "posix_spawnattr_destroy");
  err = posix_spawn_file_actions_destroy(&action);
  resources.actions_ready = false;
  CheckProcessCall(err, "posix_spawn_file_actions_destroy");
  int status;
  close(pipefd[1]);
  pipefd[1] = -1;
  int forwarded_signal = 0;
  auto forward_signal = [&]() {
    const int sig = GetBuildSignal();
    if (sig != 0 && sig != forwarded_signal) {
      kill(-pid, sig);
      forwarded_signal = sig;
    }
  };
  while (true) {
    forward_signal();
    struct pollfd ready = {pipefd[0], POLLIN, 0};
    int available = poll(&ready, 1, 100);
    if (available == 0 || (available < 0 && errno == EINTR))
      continue;
    if (available < 0)
      CheckProcessCall(errno, "poll failed");
    char buf[4096];
    ssize_t r = HANDLE_EINTR(read(pipefd[0], buf, sizeof(buf)));
    if (r < 0)
      CheckProcessCall(errno, "read failed");
    if (r == 0)
      break;
    if (on_output)
      on_output(std::string_view(buf, r));
    else
      s->append(buf, buf + r);
  }
  close(pipefd[0]);
  pipefd[0] = -1;
  int& process_fd = resources.process_fd;
  bool process_fd_attempted = false;
  while (true) {
    forward_signal();
    pid_t waited = waitpid(pid, &status, WNOHANG);
    if (waited == pid) {
      pid = -1;
      *child_interrupted = false;
      break;
    }
    if (waited < 0 && errno != EINTR) {
      CheckProcessCall(errno, "waitpid failed");
    }
#if defined(__linux__) && defined(SYS_pidfd_open)
    // A shell can close stdout just before exiting. Wake on process exit
    // without adding 10 ms, but do not open a descriptor for reaped children.
    // Older kernels and restricted containers retain the portable fallback.
    if (!process_fd_attempted) {
      process_fd = static_cast<int>(syscall(SYS_pidfd_open, pid, 0));
      process_fd_attempted = true;
    }
#else
    (void)process_fd_attempted;
#endif
    struct pollfd exited = {process_fd, POLLIN, 0};
    if (poll(process_fd >= 0 ? &exited : nullptr, process_fd >= 0 ? 1 : 0, 10) <
            0 &&
        errno != EINTR) {
      CheckProcessCall(errno, "poll process failed");
    }
  }
  if (!recipe_path.empty()) {
    if (unlink(recipe_path.c_str()) != 0)
      CheckProcessCall(errno, "unlink recipe failed");
    recipe_path.clear();
  }

  if (fallback && status != 0 && !GetBuildSignal()) {
    // Preserve output already written by the failed command. A literal
    // echo writes its one argument and newline, and returns success.
    s->append(*fallback);
    s->push_back('\n');
    return 0;
  }

  // Shell traps used by older generated graphs cleaned up these four signal
  // statuses, including explicit `exit 130` and similar recipe failures.
  // Keep that behavior even if a recipe installs its own traps or uses exec.
  const int code = WIFEXITED(status)     ? WEXITSTATUS(status)
                   : WIFSIGNALED(status) ? 128 + WTERMSIG(status)
                                         : 0;
  if (!cleanup_output.empty() && (GetBuildSignal() != 0 || code == 129 ||
                                  code == 130 || code == 131 || code == 143))
    DeleteChangedOutput(cleanup_output, resources.output_stamp);

  return status;
}

}  // namespace

int RunCommand(const std::string& shell,
               const std::string& shellflag,
               const std::string& cmd,
               RedirectStderr redirect_stderr,
               std::string* out,
               bool acquire_job_token,
               const std::function<void(std::string_view)>& on_output,
               int make_level,
               const std::vector<std::string>* extra_env,
               const std::vector<std::string>* unset_env,
               std::string_view cleanup_output,
               const std::function<void()>& admitted,
               bool recursive) {
  bool child_interrupted = false;
  try {
    return RunCommandImpl(shell, shellflag, cmd, redirect_stderr, out,
                          acquire_job_token, on_output, make_level, extra_env,
                          unset_env, cleanup_output, &child_interrupted,
                          admitted, recursive);
  } catch (const std::system_error& error) {
    WARN("recipe infrastructure failure: %s", error.what());
    return child_interrupted ? SIGKILL : 126 << 8;
  }
}
