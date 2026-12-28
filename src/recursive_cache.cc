// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

#include "recursive_cache.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <functional>
#include <mutex>
#include <sstream>
#include <unordered_map>
#include <unordered_set>

#include "command.h"
#include "eval.h"
#include "exec.h"
#include "expr.h"
#include "file_cache.h"
#include "fileutil.h"
#include "flags.h"
#include "freshness.h"
#include "graph_optimization.h"
#include "inspection.h"
#include "ninja.h"
#include "rule.h"
#include "scoped_fd.h"
#include "stats.h"
#include "stmt.h"
#include "strutil.h"
#include "timeutil.h"
#include "var.h"

extern char** environ;

namespace {
constexpr size_t kMaxCache = 64 * 1024 * 1024;
constexpr uint32_t kMaxEntries = 1000000;
constexpr const char* kCache = ".openmktr/graph";
constexpr std::string_view kGraphHeader = "OMKTR_NOOP1\n";
constexpr std::string_view kCommandHeader = "OMKTR_RECIPE1\n";
constexpr const char* kCommandDir = ".openmktr/commands";
constexpr const char* kCommandCount = ".openmktr/command-count";
constexpr std::string_view kCountHeader = "OMKTR_COMMAND_COUNT1\n";

bool Directory(const char* path, bool create) {
  if (create && mkdir(path, 0700) && errno != EEXIST)
    return false;
  struct stat st;
  if (lstat(path, &st))
    return false;
  if (S_ISDIR(st.st_mode) && st.st_uid == geteuid())
    return true;
  errno = EPERM;
  return false;
}

bool RecordFile(const char* path) {
  struct stat st;
  return !lstat(path, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid();
}

// Only replace or remove records with our signature. A project can already
// have an unrelated file (or a symlink) with the same name.
bool Owned(int dir, const char* name, std::string_view magic) {
  ScopedFd fd(
      openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
  char header[32];
  return fd.get() >= 0 && magic.size() <= sizeof(header) &&
         read(fd.get(), header, magic.size()) ==
             static_cast<ssize_t>(magic.size()) &&
         std::string_view(header, magic.size()) == magic;
}

std::string CommandFile(std::string_view target) {
  return std::string(kCommandDir) + "/v1-" + GraphDigest(target);
}

bool Read(const std::string& path, std::string* data) {
  std::ifstream file(path, std::ios::binary | std::ios::ate);
  const auto size = file.tellg();
  if (!file || size < 0 || size > static_cast<std::streamoff>(kMaxCache))
    return false;
  data->resize(static_cast<size_t>(size));
  file.seekg(0);
  return static_cast<bool>(file.read(data->data(), data->size()));
}

void PutInt(std::string* out, uint32_t value) {
  for (int i = 0; i < 4; ++i)
    out->push_back(static_cast<char>(value >> (8 * i)));
}
void Put(std::string* out, std::string_view value) {
  PutInt(out, value.size());
  out->append(value);
}
bool GetInt(std::string_view* in, uint32_t* value) {
  if (in->size() < 4)
    return false;
  *value = 0;
  for (int i = 0; i < 4; ++i)
    *value |= static_cast<uint32_t>(static_cast<unsigned char>((*in)[i]))
              << (8 * i);
  in->remove_prefix(4);
  return true;
}
bool Get(std::string_view* in, std::string_view* value) {
  uint32_t size;
  if (!GetInt(in, &size) || size > in->size())
    return false;
  *value = in->substr(0, size);
  in->remove_prefix(size);
  return true;
}
bool Identifier(std::string_view value) {
  return !value.empty() &&
         std::all_of(value.begin(), value.end(), [](unsigned char c) {
           return std::isalnum(c) || c == '_';
         });
}

bool SafeCommand(std::string_view source, Evaluator* ev) {
  for (size_t i = 0; i < source.size(); ++i) {
    if (source[i] != '$')
      continue;
    if (++i == source.size())
      return false;
    if (source[i] == '$' ||
        std::string_view("@<^+?*%|").find(source[i]) != std::string_view::npos)
      continue;
    std::string_view name;
    if (source[i] == '(' || source[i] == '{') {
      size_t end = source.find(source[i] == '(' ? ')' : '}', i + 1);
      if (end == std::string_view::npos)
        return false;
      name = source.substr(i + 1, end - i - 1);
      i = end;
    } else {
      name = source.substr(i, 1);
    }
    if (!Identifier(name) || name == "MAKE" || name == "MAKEFLAGS" ||
        name == "MAKEOVERRIDES" || name == "MAKELEVEL" ||
        name == "KATI_JOBSERVER_FIFO" || name == "KATI_JOBSERVER_RESERVED")
      return false;
    Var* value = ev->LookupVar(Intern(name));
    if (value->IsDefined() &&
        value->String().find('$') != std::string_view::npos)
      return false;
  }
  return true;
}

bool SafeFile(const Makefile& file,
              Evaluator* ev,
              const std::unordered_set<std::string>& files,
              const std::unordered_set<std::string>& missing) {
  COLLECT_STATS("recursive cache eligibility time");
  if (!file.Exists())
    return false;
  for (const Stmt* stmt : file.stmts()) {
    if (const auto* assign = dynamic_cast<const AssignStmt*>(stmt)) {
      if (!assign->lhs->IsLiteral() || !assign->rhs->IsLiteral() ||
          assign->directive != AssignDirective::NONE || assign->is_final ||
          assign->op == AssignOp::SHELL_EQ)
        return false;
      const auto name = assign->lhs->GetLiteralValueUnsafe();
      // Assigning inherited variables can change the exported recipe state.
      if (!Identifier(name) || getenv(std::string(name).c_str()) ||
          name == "SHELL" || name == "VPATH" || name == "MAKE" ||
          name == "MAKEFLAGS" || name == "MAKEOVERRIDES")
        return false;
    } else if (const auto* include = dynamic_cast<const IncludeStmt*>(stmt)) {
      if (!include->expr->IsLiteral() ||
          include->expr->GetLiteralValueUnsafe().find_first_of("*?[$~\\") !=
              std::string_view::npos)
        return false;
      // Require a directly resolved source or a recorded literal miss.
      // A search through -I can change when a nearer match appears.
      for (std::string_view name :
           WordScanner(include->expr->GetLiteralValueUnsafe()))
        if (!files.count(std::string(name)) &&
            (include->should_exist || !missing.count(std::string(name))))
          return false;
    } else if (const auto* rule = dynamic_cast<const RuleStmt*>(stmt)) {
      if (!rule->lhs->IsLiteral() || rule->sep != RuleStmt::SEP_NULL)
        return false;
      const auto source = rule->lhs->GetLiteralValueUnsafe();
      if (source.find_first_of("%*?[\\=$") != std::string_view::npos ||
          source.find("::") != std::string_view::npos)
        return false;
    } else if (const auto* command = dynamic_cast<const CommandStmt*>(stmt)) {
      if (!SafeCommand(command->orig, ev))
        return false;
    } else {
      return false;
    }
  }
  return true;
}

// Publication is optional. Never truncate an existing record on a failed write.
bool Publish(const char* path,
             const std::string& data,
             std::string_view magic) {
  struct stat st;
  if (lstat(path, &st) == 0) {
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        !Owned(AT_FDCWD, path, magic))
      return false;
  } else if (errno != ENOENT) {
    return false;
  }
  char temporary[] = ".openmktr/.publish-XXXXXX";
  int fd = mkstemp(temporary);
  if (fd < 0)
    return false;
  const bool written = WriteGraphBytes(fd, data);
  if (close(fd) == 0 && written && rename(temporary, path) == 0)
    return true;
  unlink(temporary);
  return false;
}

struct Usage {
  size_t entries = 0, bytes = 0;
  bool failed = false;
};

Usage VisitCommands(bool clear, bool inventory = true) {
  Usage usage;
  if (!Directory(kCommandDir, false))
    return {0, 0, !inventory};
  DIR* directory = opendir(kCommandDir);
  if (!directory)
    return {0, 0, true};
  for (;;) {
    errno = 0;
    auto* entry = readdir(directory);
    if (!entry) {
      usage.failed |= errno != 0;
      break;
    }
    std::string_view name(entry->d_name);
    if (!HasPrefix(name, "v1-") || name.size() <= 3 ||
        name.find_first_not_of("0123456789", 3) != name.npos)
      continue;
    // Count candidate names conservatively for admission. Inventory and
    // removal still verify ownership and the signature of every record.
    if (!inventory) {
      ++usage.entries;
      continue;
    }
    struct stat st;
    if (fstatat(dirfd(directory), entry->d_name, &st, AT_SYMLINK_NOFOLLOW) ||
        !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        !Owned(dirfd(directory), entry->d_name, kCommandHeader))
      continue;
    usage.entries++;
    usage.bytes += st.st_size;
    if (clear && unlinkat(dirfd(directory), entry->d_name, 0))
      usage.failed = true;
  }
  closedir(directory);
  return usage;
}
}  // namespace

bool EnsureStateDirectory() {
  return Directory(".openmktr", true);
}

int ManageCache(bool clear) {
  if (!Directory(".openmktr", false)) {
    if (errno != ENOENT) {
      fprintf(stderr, "Refusing non-directory or unowned .openmktr\n");
      return 2;
    }
    puts("Cache empty");
    return 0;
  }
  ScopedFd root(
      open(".openmktr", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  if (root.get() < 0 || (clear && flock(root.get(), LOCK_EX | LOCK_NB))) {
    fprintf(stderr, "Cannot access cache while in use\n");
    return 2;
  }
  Usage usage = VisitCommands(clear);
  if (clear && RecordFile(kCommandCount) &&
      Owned(AT_FDCWD, kCommandCount, kCountHeader) && unlink(kCommandCount))
    usage.failed = true;
  struct stat st;
  if (RecordFile(kCache) && Owned(AT_FDCWD, kCache, kGraphHeader) &&
      !lstat(kCache, &st)) {
    usage.entries++;
    usage.bytes += st.st_size;
    if (clear && unlink(kCache))
      usage.failed = true;
  }
  printf("%s %zu record%s (%zu bytes) in .openmktr\n",
         clear ? "Removed" : "Found", usage.entries,
         usage.entries == 1 ? "" : "s", usage.bytes);
  return usage.failed ? 2 : 0;
}

namespace {
constexpr size_t kMaxCommandRecord = 1024 * 1024;
constexpr size_t kMaxCommands = 65536;
bool ReadCommandRecord(std::string_view target, std::string* result) {
  if (!Directory(".openmktr", false) || !Directory(kCommandDir, false))
    return false;
  return ReadRecipeOutputReceipt(CommandFile(target), kMaxCommandRecord,
                                 result);
}

// The Portage adapter runs only compilation under Ninja. Keep the original
// literal invocation in that recipe's success record before Ninja adds
// dependency flags and shell wrappers. Direct test/install still apply Make
// freshness and never manufacture a Direct record for an unobserved build.
std::string_view PortageNinjaPhase() {
  const char* mode = getenv("OMKTR_PORTAGE_MODE");
  const char* phase = getenv("EBUILD_PHASE");
  const char* build = getenv("OMKTR_WORKSPACE_BUILD");
  return mode && std::string_view(mode) == "ninja" && phase && build && *build
             ? phase
             : "";
}

// Only the workspace restorer knows which bytes were verified before and
// after extraction. Both mapping keys include inode and ctime, so a later
// replacement (even with preserved mtime) cannot reuse an archived proof.
std::string_view BeforeRestore(std::string_view identity) {
  static const auto restored = [] {
    std::unordered_map<std::string, std::string> result;
    const char* build = getenv("OMKTR_WORKSPACE_BUILD");
    if (!build || !*build)
      return result;
    const std::string path = std::string(build) + "/../../restore-identities";
    ScopedFd fd(
        open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    struct stat st;
    if (fd.get() < 0 || fstat(fd.get(), &st) || !S_ISREG(st.st_mode) ||
        st.st_uid != geteuid() || (st.st_mode & 0077) ||
        st.st_size > 64 * 1024 * 1024)
      return result;
    std::string data(st.st_size, '\0');
    size_t pos = 0;
    while (pos < data.size()) {
      const auto n =
          HANDLE_EINTR(read(fd.get(), data.data() + pos, data.size() - pos));
      if (n <= 0)
        return result;
      pos += n;
    }
    std::istringstream stream(data);
    std::string current, prior;
    while (stream >> current >> prior)
      result.emplace(std::move(current), std::move(prior));
    return result;
  }();
  auto it = restored.find(std::string(identity));
  return it == restored.end() ? identity : std::string_view(it->second);
}

constexpr std::string_view kDriverTag = "OMKTR_DRIVER2=";

std::string PortageCommand(const Command& command) {
  std::string identity = CompilerRecord::SearchPathIdentity();
  AppendGraphString(command.cmd, &identity);
  AppendGraphString(command.shell, &identity);
  AppendGraphString(command.shellflag, &identity);
  // Portage changes the phase, staging paths and package version. Compare
  // the effective tool search paths, including target-specific exports.
  const auto search_path = [](std::string_view name) {
    const auto& kSearchPaths = CompilerRecord::kSearchPaths;
    return std::find(std::begin(kSearchPaths), std::end(kSearchPaths), name) !=
           std::end(kSearchPaths);
  };
  for (const auto& entry : command.environment) {
    if (search_path(std::string_view(entry).substr(0, entry.find('='))))
      AppendGraphString(entry, &identity);
  }
  for (const auto& name : command.unset_environment) {
    if (search_path(name))
      AppendGraphString(name, &identity);
  }
  return '\0' + std::string(kDriverTag) + GraphDigest(identity);
}

bool ReadNinjaCompile(std::string_view target,
                      const std::vector<Command>& commands,
                      std::string* record,
                      std::string* expected) {
  const auto phase = PortageNinjaPhase();
  const bool preview = g_flags.managed_arg && g_flags.is_dry_run;
  if ((!preview && phase != "test" && phase != "install") ||
      commands.size() != 1 || commands.front().ignore_error)
    return false;
  const auto owner = graph_capsule::ExpectedRetainedEmissionOwner(
      target,
      preview && phase.empty() ? ".openmktr/ninja/.kati_recipes"
                               : ".openmktr/ninja/.recipes",
      {});
  std::string receipt;
  if (owner.empty() ||
      !ReadRecipeOutputReceipt(owner + ".success", kMaxCommandRecord,
                               &receipt) ||
      !HasPrefix(receipt,
                 std::string(kCommandHeader) + std::string(target) + '\0') ||
      !HasSuffix(receipt, PortageCommand(commands.front())))
    return false;
  *expected = std::string(kCommandHeader) + GraphDigest(receipt) + "\n";
  return ReadRecipeOutputReceipt(owner + ".compiler", kMaxCommandRecord,
                                 record);
}

bool ReadCommandCount(uint32_t* count) {
  ScopedFd fd(
      open(kCommandCount, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
  char bytes[kCountHeader.size() + 8];
  struct stat st;
  if (fd.get() < 0 || fstat(fd.get(), &st) || !S_ISREG(st.st_mode) ||
      st.st_uid != geteuid() || st.st_size != sizeof(bytes) ||
      read(fd.get(), bytes, sizeof(bytes)) != sizeof(bytes))
    return false;
  std::string_view data(bytes, sizeof(bytes));
  if (!HasPrefix(data, kCountHeader))
    return false;
  data.remove_prefix(kCountHeader.size());
  uint32_t check;
  return GetInt(&data, count) && GetInt(&data, &check) && check == ~*count;
}

// The commands directory lock spans reservation and publication. Recount
// once per process, then share reservations with concurrent writers. Reserve
// first so a crash can only overcount until the next invocation's scan.
bool ReserveCommandSlot() {
  static bool initialized = false;
  uint32_t count;
  if (!initialized || !ReadCommandCount(&count)) {
    const Usage usage = VisitCommands(false, false);
    if (usage.failed)
      return false;
    count = std::min(usage.entries, kMaxCommands);
  } else if (count >= kMaxCommands) {
    return false;
  }
  const bool available = count < kMaxCommands;
  if (available)
    ++count;
  std::string next(kCountHeader);
  PutInt(&next, count);
  PutInt(&next, ~count);
  initialized = Publish(kCommandCount, next, kCountHeader);
  return initialized && available;
}

void WriteCommandRecord(std::string_view target, const std::string& data) {
  if (!EnsureStateDirectory() || !Directory(kCommandDir, true))
    return;
  ScopedFd root(
      open(".openmktr", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  if (root.get() < 0 || flock(root.get(), LOCK_SH | LOCK_NB))
    return;
  const std::string path = CommandFile(target);
  // The root lock excludes --cache-clear. Serialize new names separately
  // so a recursive build never needs to upgrade its shared root lock.
  static std::mutex mutex;
  std::lock_guard<std::mutex> guard(mutex);
  ScopedFd dir(
      open(kCommandDir, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  if (dir.get() < 0 || flock(dir.get(), LOCK_EX))
    return;
  if (!RecordFile(path.c_str()) && !ReserveCommandSlot())
    return;
  Publish(path.c_str(), data, kCommandHeader);
}

}  // namespace

CompilerRecord::~CompilerRecord() {
  if (!temporary_.empty())
    unlink(temporary_.c_str());
}

std::string CompilerRecord::SearchPathIdentity() {
  std::string identity;
  for (const char* name : kSearchPaths) {
    if (const char* value = getenv(name)) {
      AppendGraphString(name, &identity);
      AppendGraphString(value, &identity);
    }
  }
  return GraphDigest(identity);
}

void CompilerRecord::AppendNinjaCommand(const std::vector<Command>& commands,
                                        std::string_view depfile,
                                        bool track_output,
                                        std::string* recipe) {
  // Keep the original invocation alongside the depfile evidence for a
  // managed preview, before Ninja adds flags and shell wrappers.
  if ((track_output || PortageNinjaPhase() == "compile") &&
      commands.size() == 1 && commands.front().runtime_sidecar.empty()) {
    CompileAction action;
    ParseCompileAction(commands.front(), &action);
    if (action.driver && action.staging_independent) {
      *recipe += '\0';
      *recipe += depfile;
      *recipe += PortageCommand(commands.front());
      return;
    }
  }
  // An empty driver fingerprint cannot authorize reuse across phases.
  if (track_output) {
    *recipe += '\0';
    *recipe += '\0';
    *recipe += kDriverTag;
  }
}

namespace {
bool NinjaCompilerFields(std::string_view recipe,
                         std::string_view* target,
                         std::string_view* depfile) {
  const auto tag = recipe.rfind('\0');
  if (tag == recipe.npos || !HasPrefix(recipe.substr(tag + 1), kDriverTag))
    return false;
  const auto start = recipe.rfind('\0', tag - 1);
  const auto end = recipe.find('\0');
  if (start == recipe.npos || end <= kCommandHeader.size() || end >= start)
    return false;
  *target = recipe.substr(kCommandHeader.size(), end - kCommandHeader.size());
  *depfile = recipe.substr(start + 1, tag - start - 1);
  return true;
}

std::string NinjaCompilerPrefix(std::string_view recipe,
                                std::string_view target) {
  return std::string(kCommandHeader) + GraphDigest(recipe) + "\n" +
         GetFileIdentity(target) + "\n";
}
}  // namespace

bool CompilerRecord::NinjaOutputChanged(const std::string& owner,
                                        const std::string& recipe) {
  std::string_view target, depfile;
  if (!NinjaCompilerFields(recipe, &target, &depfile) || !depfile.empty())
    return false;
  std::string record;
  return !ReadRecipeOutputReceipt(owner + ".compiler", kMaxCommandRecord,
                                  &record) ||
         !HasPrefix(record, NinjaCompilerPrefix(recipe, target));
}

// Ninja consumes its private depfile as soon as the helper returns. Save
// the observed input identities now, bound to this exact recipe and output.
// Never publish a Direct record for a command executed by another engine.
void CompilerRecord::SaveNinjaCompile(const std::string& owner,
                                      const std::string& recipe) {
  std::string_view target, depfile;
  if (!NinjaCompilerFields(recipe, &target, &depfile))
    return;
  std::vector<std::string> discovered;
  if (!depfile.empty() &&
      !ReadCompilerDependencies(std::string(depfile), std::string(target),
                                &discovered))
    return;
  std::string inputs;
  if (!CompilerRecord().Inputs(discovered, &inputs))
    return;
  std::string record = NinjaCompilerPrefix(recipe, target);
  Put(&record, inputs);
  for (const auto& input : discovered)
    Put(&record, input);
  if (record.size() <= kMaxCommandRecord)
    WriteNinjaRecipeState(owner + ".compiler", record);
}

bool CompilerRecord::Inputs(const std::vector<std::string>& discovered,
                            std::string* digest,
                            std::string* prior_digest) const {
  std::string identities, prior;
  auto append = [&](std::string_view input, std::string_view identity) {
    AppendGraphString(input, &identities);
    AppendGraphString(identity, &identities);
    if (prior_digest) {
      AppendGraphString(input, &prior);
      AppendGraphString(BeforeRestore(identity), &prior);
    }
  };
  auto observe = [&](const auto& inputs) {
    for (const auto& input : inputs) {
      struct stat st;
      if (!ObserveFile(input, &st))
        return false;
      char buffer[256];
      append(input, FormatStatIdentity(st, buffer, sizeof(buffer)));
    }
    return true;
  };
  if (!observe(discovered))
    return false;
  for (const auto& depfile : explicit_deps_) {
    // Later recipe lines can move or replace the compiler's depfile.
    // In this case discovered holds the inputs as written by the compiler.
    // Check the final path too, including its presence or absence.
    if (depfile.index != std::string::npos) {
      const auto identity = GetFileIdentity(depfile.path);
      if (identity == "unreadable" || discovered.empty())
        return false;
      append(depfile.path, identity);
      continue;
    }
    std::vector<std::string> inputs;
    if (!ReadCompilerDependencies(depfile.path, depfile.target, &inputs) ||
        !observe(inputs))
      return false;
  }
  if (prior_digest)
    *prior_digest = GraphDigest(prior);
  *digest = GraphDigest(identities);
  return true;
}

const char* CompilerRecord::Check(std::string_view target,
                                  const std::vector<Command>& commands,
                                  const struct stat* output,
                                  bool infer) {
  bool staging_independent = true;
  for (size_t i = 0; i < commands.size(); ++i) {
    const auto& command = commands[i];
    CompileAction action;
    const bool compile = ParseCompileAction(command, &action);
    tracked_ |= action.driver;
    staging_independent &= action.staging_independent;
    if (!compile)
      continue;
    if (!action.depfile.empty() && action.depfile != "-")
      explicit_deps_.push_back({std::move(action.depfile),
                                action.DependencyTarget(),
                                i + 1 < commands.size() ? i : std::string::npos,
                                {}});
    else if (infer && action.infer_dependencies && action.Produces(target) &&
             !command.ignore_error) {
      if (capture_ != std::string::npos)
        infer = false;
      capture_ = i;
    }
  }
  if (!infer)
    capture_ = std::string::npos;
  if (!tracked())
    return nullptr;
  if (g_flags.no_cache)
    return "outdated: compiler cache bypassed";
  char cwd[4096];
  if (!getcwd(cwd, sizeof(cwd)))
    return "outdated: compiler directory unavailable";
  std::string identity;
  AppendGraphString(cwd, &identity);
  AppendGraphString(target, &identity);
  for (const Command& command : commands) {
    AppendGraphString(command.cmd, &identity);
    AppendGraphString(command.shell, &identity);
    AppendGraphString(command.shellflag, &identity);
    // Jobserver endpoints, query flags and recursive transport change
    // between equivalent builds. Explicit expansions are in command.cmd.
    for (const auto& value : command.environment) {
      // Expanded compiler and linker arguments are always hashed above.
      if (staging_independent &&
          (HasPrefix(value, "DESTDIR=") || HasPrefix(value, "PREFIX=") ||
           HasPrefix(value, "prefix=")))
        continue;
      if (!HasPrefix(value, "KATI_JOBSERVER_") &&
          !HasPrefix(value, "KATI_JOBS=") && !HasPrefix(value, "MFLAGS=") &&
          !HasPrefix(value, "MAKEFLAGS=") && !HasPrefix(value, "MAKELEVEL=") &&
          !HasPrefix(value, "MAKEOVERRIDES="))
        AppendGraphString(value, &identity);
    }
    for (const auto& name : command.unset_environment)
      AppendGraphString(name, &identity);
  }
  AppendGraphString(SearchPathIdentity(), &identity);

  command_record_ = std::string(kCommandHeader) + GraphDigest(identity) + "\n";
  std::string previous;
  std::string expected_command = command_record_;
  const bool preview = g_flags.managed_arg && g_flags.is_dry_run;
  const bool direct_record = !preview && ReadCommandRecord(target, &previous);
  if (!direct_record &&
      !(output && S_ISREG(output->st_mode) && staging_independent &&
        ReadNinjaCompile(target, commands, &previous, &expected_command)))
    return "outdated: compiler command unverified";
  if (!HasPrefix(previous, expected_command))
    return "outdated: compiler command or environment changed";
  if (!output)
    return "outdated: compiler output missing";
  const auto current = GetFileIdentityFromStat(*output);
  const auto prefix = expected_command + current + "\n";
  const bool restored = !direct_record && !HasPrefix(previous, prefix);
  const auto saved =
      restored ? expected_command + std::string(BeforeRestore(current)) + "\n"
               : prefix;
  if (!HasPrefix(previous, saved))
    return "outdated: compiler output changed";
  std::string_view remaining(previous);
  remaining.remove_prefix(saved.size());
  std::string_view expected;
  if (!Get(&remaining, &expected))
    return "outdated: compiler dependency data unavailable";
  const auto recorded_paths = remaining;
  std::vector<std::string> discovered;
  while (!remaining.empty()) {
    std::string_view path;
    if (!Get(&remaining, &path) || path.empty() || path.find('\0') != path.npos)
      return "outdated: compiler dependency data unavailable";
    discovered.emplace_back(path);
  }
  std::string inputs;
  const bool needs_discovery = capture_ != std::string::npos;
  // Ninja copied the explicit depfile into its private stream. Direct
  // reads the original below, so count that set of inputs only once.
  if (!direct_record && !explicit_deps_.empty())
    discovered.clear();
  std::string prior;
  if ((needs_discovery && discovered.empty()) ||
      !Inputs(discovered, &inputs, restored ? &prior : nullptr))
    return "outdated: compiler dependency data unavailable";
  if (expected != (restored ? prior : inputs))
    return "outdated: compiler inputs changed";
  if (restored && !g_flags.is_question && !g_flags.is_dry_run &&
      !g_flags.is_touch) {
    const auto owner = graph_capsule::ExpectedRetainedEmissionOwner(
        target, ".openmktr/ninja/.recipes", {});
    std::string rebound = prefix;
    Put(&rebound, inputs);
    rebound.append(recorded_paths);
    WriteNinjaRecipeState(owner + ".compiler", rebound);
  }
  return nullptr;
}

void CompilerRecord::Prepare(std::vector<Command>* commands) {
  if (capture_ == std::string::npos || command_record_.empty() ||
      !EnsureStateDirectory())
    return;
  char path[] = ".openmktr/.deps-XXXXXX";
  ScopedFd fd(mkstemp(path));
  if (fd.get() < 0)
    return;
  temporary_ = path;
  (*commands)[capture_].cmd += CompileAction::DependencyFlags(temporary_);
}

void CompilerRecord::FinishCommand(size_t index) {
  for (auto& depfile : explicit_deps_) {
    if (depfile.index == index &&
        !ReadCompilerDependencies(depfile.path, depfile.target,
                                  &depfile.captured))
      depfile.captured.clear();
  }
}

void CompilerRecord::Save(std::string_view target) const {
  if (command_record_.empty())
    return;
  const auto output = GetFileIdentity(target);
  if (output == "missing" || output == "unreadable")
    return;
  std::vector<std::string> discovered;
  if (capture_ != std::string::npos &&
      (temporary_.empty() ||
       !ReadCompilerDependencies(temporary_, std::string(target), &discovered)))
    return;
  for (const auto& depfile : explicit_deps_) {
    if (depfile.index != std::string::npos) {
      if (depfile.captured.empty())
        return;
      discovered.insert(discovered.end(), depfile.captured.begin(),
                        depfile.captured.end());
    }
  }
  std::string inputs;
  if (!Inputs(discovered, &inputs))
    return;
  std::string record = command_record_ + output + "\n";
  Put(&record, inputs);
  for (const auto& path : discovered)
    Put(&record, path);
  if (record.size() <= kMaxCommandRecord)
    WriteCommandRecord(target, record);
}

bool RecursiveCache::Lock() {
  if (lock_ >= 0)
    return true;
  lock_ = open(".openmktr", O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (lock_ < 0)
    return false;
  if (flock(lock_, LOCK_SH | LOCK_NB) == 0)
    return true;
  close(lock_);
  lock_ = -1;
  return false;
}

RecursiveCache::RecursiveCache(const std::string& arguments) {
  if (g_flags.no_cache || g_flags.always_make || g_flags.check_compat ||
      g_flags.generate_ninja || g_flags.list_targets ||
      g_flags.print_database || g_flags.explain || g_flags.ShuffleEnabled() ||
      g_flags.timeline || g_flags.trace_commands || g_flags.is_dry_run ||
      g_flags.is_question || g_flags.is_touch || g_flags.is_syntax_check_only ||
      g_flags.dump_include_graph || g_flags.dump_variable_assignment_trace ||
      g_flags.dump_kati_stamp || !g_flags.traced_variables_pattern.empty() ||
      g_flags.enable_debug || g_flags.warn_undefined_variables ||
      g_flags.enable_kati_warnings || g_flags.warn_implicit_rules ||
      g_flags.warn_suffix_rules || g_flags.warn_real_to_phony ||
      g_flags.warn_phony_looks_real || g_flags.warn_real_no_cmds_or_deps ||
      g_flags.warn_real_no_cmds || !g_flags.old_files.empty() ||
      !g_flags.what_if_files.empty() || !g_flags.eval_options.empty() ||
      getenv("MAKEFILES"))
    return;
  for (const char* name : g_flags.makefiles)
    if (std::string_view(name) == "-")
      return;
  for (std::string_view value : g_flags.cl_vars) {
    // A shell assignment executes even when the RHS contains no expansion.
    // Only the first '=' belongs to the assignment operator.
    const auto equal = value.find('=');
    if (value.find('$') != value.npos ||
        (equal != value.npos && equal && value[equal - 1] == '!'))
      return;
  }
  char cwd[4096];
  if (!getcwd(cwd, sizeof(cwd)))
    return;
  Put(&key_, "OMKTR-NOOP-4");
  Put(&key_, cwd);
  Put(&key_, arguments);
  Put(&key_, GetFileIdentity(g_flags.executable_path));
  for (const char* name : g_flags.makefiles)
    Put(&key_, name);
  std::vector<std::string> environment;
  for (char** entry = environ; *entry; ++entry) {
    const std::string_view value(*entry);
    if (value.substr(0, value.find('=')) == "KATI_JOBSERVER_FIFO" ||
        value.substr(0, value.find('=')) == "KATI_JOBSERVER_RESERVED")
      continue;
    if (HasPrefix(value, "MAKEFLAGS=") || HasPrefix(value, "MFLAGS=")) {
      std::string flags(value);
      // Authentication names vary at each invocation. Eligible commands
      // cannot read the make transport or the live jobserver endpoint.
      const auto start = flags.find("--jobserver-auth=");
      if (start != flags.npos)
        flags.erase(start, flags.find(' ', start) - start);
      environment.push_back(std::move(flags));
    } else {
      environment.emplace_back(value);
    }
  }
  std::sort(environment.begin(), environment.end());
  for (const auto& value : environment)
    Put(&key_, value);
  // A certificate must never contain a copy of the caller's environment.
  key_ = GraphDigest(key_);
}

RecursiveCache::~RecursiveCache() {
  if (lock_ >= 0)
    close(lock_);
}

bool RecursiveCache::Reuse() {
  if (key_.empty() || !Directory(".openmktr", false) || !RecordFile(kCache) ||
      !Lock())
    return false;
  eligible_sources_.clear();
  ScopedTimeReporter timer("recursive cache lookup time");
  if (!Read(kCache, &certificate_))
    return false;
  const std::string& data = certificate_;
  const size_t footer = data.rfind('\n');
  if (footer == std::string::npos || GraphDigest(std::string_view(data).substr(
                                         0, footer)) != data.substr(footer + 1))
    return false;
  std::string_view input(data.data(), footer), value;
  if (!HasPrefix(input, kGraphHeader))
    return false;
  input.remove_prefix(kGraphHeader.size());
  if (!Get(&input, &value) || value != key_)
    return false;
  uint32_t count;
  if (!GetInt(&input, &count) || count > kMaxEntries)
    return false;
  // Views remain valid until all workers have joined. Keep the serial path
  // for small graphs and when a parent already owns the parallel budget.
  struct Check {
    std::string_view path, identity;
  };
  std::vector<Check> checks;
  if (count > input.size() / (3 * sizeof(uint32_t)))
    return false;
  checks.reserve(count);
  std::unordered_map<std::string, std::string_view> sources;
  for (uint32_t i = 0; i < count; ++i) {
    std::string_view path, identity, contents;
    if (!Get(&input, &path) || !Get(&input, &identity) ||
        !Get(&input, &contents) || identity == "unreadable")
      return false;
    checks.push_back({path, identity});
    if (!contents.empty()) {
      // An explicit kind marker distinguishes even an empty Makefile from a
      // graph-only record. Never infer eligibility from filesystem metadata.
      if (contents.front() != 'M' ||
          !sources.emplace(std::string(path), contents.substr(1)).second)
        return false;
    }
  }
  if (!GetInt(&input, &count) || count > kMaxEntries)
    return false;
  std::vector<std::string> roots;
  for (uint32_t i = 0; i < count; ++i) {
    if (!Get(&input, &value))
      return false;
    roots.emplace_back(value);
  }
  if (!input.empty())
    return false;
  // A dirty graph is still a cache miss. Its intact, key-matching certificate
  // can prove source eligibility later, but only after normal evaluation has
  // read exactly the same complete source set and Save rechecks those bytes.
  eligible_sources_ = std::move(sources);
  std::atomic<bool> unchanged{true};
  auto validate = [&](size_t begin, size_t end) {
    for (size_t i = begin; i < end && unchanged.load(std::memory_order_relaxed);
         ++i) {
      if (GetFileIdentity(checks[i].path) != checks[i].identity) {
        unchanged.store(false, std::memory_order_relaxed);
        break;
      }
    }
  };
  if (checks.size() < 2048 || g_flags.num_jobs <= 1 || g_flags.make_level ||
      !g_flags.jobserver_auth.empty())
    validate(0, checks.size());
  else
    VisitFileBatches(checks.size(), kFileBatch, std::min(8, g_flags.num_jobs),
                     validate);
  if (!unchanged)
    return false;
  for (const auto& [path, contents] : eligible_sources_) {
    std::string current;
    if (!Read(path, &current) || current != contents)
      return false;
  }
  if (g_flags.profile)
    fprintf(stderr, "Validated graph reused (makefiles checked: %u)\n",
            static_cast<unsigned>(eligible_sources_.size()));
  if (g_flags.enable_stat_logs)
    fprintf(stderr, "Recursive cache hit\n");
  for (const auto& root : roots)
    AnnounceNoWork(root);
  return true;
}

// New implicit producers can change rule selection even when every
// declared input and the included Makefiles themselves are unchanged.
void RecursiveCache::ObserveResolution(
    const ScopedFileObservations& observations) {
  if (!key_.empty() && !observations.CollectMissing(&missing_candidates_))
    key_.clear();
}

void RecursiveCache::Save(const std::vector<NamedDepNode>& roots,
                          Evaluator* ev) {
  if (key_.empty() || MakefileCacheManager::Get().requires_evaluation())
    return;
  ScopedTimeReporter timer("recursive cache save time");
  // VPATH can switch a plain prerequisite to a newly appearing local file.
  // Such absent search candidates are not part of a no-op certificate yet.
  if (ev->LookupVar(Intern("VPATH"))->IsDefined())
    return;
  // Collect each node once while checking for cycles. Reject volatile
  // targets before inspecting every source and rule on a phony build.
  std::vector<const DepNode*> plan;
  std::unordered_map<const DepNode*, bool> complete;
  std::function<bool(const DepNode*, size_t)> collect = [&](const DepNode* node,
                                                            size_t depth) {
    if (depth > 512 || (node->is_phony && (depth || !node->cmds.empty())))
      return false;
    auto [entry, inserted] = complete.try_emplace(node, false);
    if (!inserted)
      return entry->second;
    for (const auto& dep : node->deps)
      if (!collect(dep.second, depth + 1))
        return false;
    for (const auto& dep : node->order_onlys)
      if (!collect(dep.second, depth + 1))
        return false;
    complete.at(node) = true;
    plan.push_back(node);
    return true;
  };
  std::unordered_set<const DepNode*> root_nodes;
  for (const auto& root : roots) {
    if (!collect(root.second, 0))
      return;
    root_nodes.insert(root.second);
  }
  std::unordered_set<std::string> files;
  MakefileCacheManager::Get().GetAllFilenames(&files);
  // The include remake pass already excludes generated Makefiles. An
  // optional literal miss can be certified only if there was no search
  // path and the recipe did not create the file after evaluation.
  std::unordered_set<std::string> missing;
  for (const auto& include : ev->missing_includes()) {
    if (include.required || !g_flags.include_dirs.empty() ||
        GetFileIdentity(include.filename) != "missing")
      return;
    missing.insert(include.filename);
  }
  std::unordered_set<Symbol> outputs;
  for (const Rule* rule : ev->rules()) {
    if (rule->is_suffix_rule || !rule->output_patterns.empty() ||
        rule->secondary_expansion)
      return;
    for (Symbol output : rule->outputs) {
      if ((IsSpecialTarget(output) && output.str() != ".PHONY") ||
          !outputs.insert(output).second)
        return;
    }
  }
  missing_candidates_.insert(missing.begin(), missing.end());
  const size_t count = plan.size() + files.size() + missing_candidates_.size();
  if (count > kMaxEntries || roots.size() > kMaxEntries)
    return;
  std::string data(kGraphHeader);
  Put(&data, key_);
  PutInt(&data, count);
  auto append = [&](std::string_view path, std::string_view identity,
                    std::string_view contents = {}) {
    Put(&data, path);
    Put(&data, identity);
    Put(&data, contents);
  };
  for (const auto& name : missing_candidates_)
    append(name, "missing");
  const bool sources_proven =
      files.size() == eligible_sources_.size() &&
      std::all_of(files.begin(), files.end(), [&](const std::string& name) {
        const auto prior = eligible_sources_.find(name);
        return prior != eligible_sources_.end() &&
               prior->second ==
                   MakefileCacheManager::Get().ReadMakefile(name).buf();
      });
  if (sources_proven && g_flags.enable_stat_logs)
    fprintf(stderr, "Recursive cache eligibility reused\n");
  for (const auto& name : files) {
    const auto& file = MakefileCacheManager::Get().ReadMakefile(name);
    std::string current;
    if ((!sources_proven && !SafeFile(file, ev, files, missing)) ||
        !Read(name, &current) || current != file.buf())
      return;
    append(name, GetFileIdentity(name), "M" + current);
    if (data.size() > kMaxCache)
      return;
  }
  ScopedFileObservations observations;
  for (const DepNode* node : plan) {
    if (node->rule_vars || node->vpath_provider.IsValid() ||
        node->intermediate || node->oneshell || node->export_all_variables ||
        node->is_notparallel || !node->DoubleColon().inputs.empty() ||
        !node->validations.empty() || !node->wait_groups.empty() ||
        !node->implicit_outputs.empty() || !node->implicit_inputs.empty() ||
        node->output_pattern.IsValid() || node->low_resolution ||
        node->depfile_var)
      return;
    const bool root = root_nodes.count(node) != 0;
    struct stat st;
    const bool exists = ObserveFile(node->output.str(), &st);
    if ((!exists && errno != ENOENT) || (exists && !S_ISREG(st.st_mode)) ||
        (!exists && !(root && node->cmds.empty())))
      return;
    const auto timestamp =
        exists ? FileStamp::FromStat(st) : FileStamp::Missing();
    for (const auto& dep : node->deps) {
      // A missing/phony recipe-less prerequisite can propagate an infinite
      // logical timestamp through aggregate nodes. Never certify that graph.
      const auto prerequisite = FileStamp::Read(dep.first.c_str());
      if (!prerequisite.exists() ||
          (dep.second->has_rule && dep.second->cmds.empty()) ||
          (!node->cmds.empty() && prerequisite > timestamp))
        return;
    }
    append(node->output.str(),
           exists ? GetFileIdentityFromStat(st) : "missing");
    if (data.size() > kMaxCache)
      return;
  }
  if (!observations.valid())
    return;
  PutInt(&data, roots.size());
  for (const auto& root : roots)
    Put(&data, root.first.str());
  if (data.size() > kMaxCache - 64)
    return;
  data += '\n' + GraphDigest(data);
  if (EnsureStateDirectory() && Lock())
    Publish(kCache, data, kGraphHeader);
}
