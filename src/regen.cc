// FORK MODIFICATION NOTICE (2026)
// Keep small ordinary link searches in the stamp's literal file checks.
// Keep failed link directory scans local to the affected paths.
// Validate literal includes in the supervisor and retain generation leases.
// Share implicit link source probes between Direct and Ninja.
// Batch and revalidate implicit link source searches in Ninja builds.
// Avoid ordinary first-generation noise on the command line.
// Store validation records in blocks and prefetch independent literal globs.
// Refresh only the verified stamp and transfer shell output to ordered replay.
// Keep small stamp probes on ordinary validation without monitor IPC.
// Check generated include freshness with nanosecond precision.
// Leave effectful stamp validation to the isolated generator.
// Distinguish an empty PATH from an absent search path in regeneration.
// Resolve the VPATH proof filename once per stamp validation.
// Validate independent grouped probes in bounded batches.
// Share VPATH probe names and namespaces in bounded regeneration proofs.
// Release over-budget VPATH proofs before constructing recipes.
// Stop recording or encoding VPATH proofs after capture is refused.
// Revalidate VPATH proofs after recorded effects and imported graph checks.
// Retain exact VPATH existence, kind and symlink probes in regeneration stamps.
// Validate shell results in their captured Make environment and replay effects
// once. Preserve ordered query results and stop effects beyond untracked
// operations. Launch validation workers only when independent observations need
// checking. Batch large ordinary file frontiers without sharing evaluator
// state. Identify rejected import proofs in regeneration diagnostics. Validate
// literal Kbuild compiler probes with owned scratch directories. Retain shell
// diagnostics and stop replay at changed conditional boundaries. Validate
// complete deferred environments and inherited jobserver identities. Own
// invocation state and publish coherent generations with typed freshness.
// Separate runtime services and preserve scoped resource ownership.
// Track and validate incremental evaluation, include proofs and imported Ninja
// graphs. Changed by the Openmktr fork, maintained by Rihards Paps and Haralds
// Paps. Check stamp integrity before accepting regeneration state.
// Changed build execution, evaluation, or portability for this fork.
// Validate recursive reuse, regeneration inputs, and shared recipe budgets.
// Keep explanation checks from refreshing the regeneration stamp.
// Upstream material retains its Apache-2.0 terms. Fork modifications are
// covered by Mozilla Public License 2.0; see docs/LICENSING.md and NOTICE
// at the repository root. Original notices below remain applicable.

// Copyright 2016 Google Inc. All rights reserved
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

#include "regen.h"
#include "generation.h"
#include "session.h"

#include <dirent.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <deque>
#include <filesystem>
#include <memory>
#include <set>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "file_cache.h"
#include "fileutil.h"
#include "find.h"
#include "freshness.h"
#include "func.h"
#include "graph_import.h"
#include "graph_optimization.h"
#include "import_observer.h"
#include "io.h"
#include "log.h"
#include "monitor.h"
#include "native_observation.h"
#include "ninja.h"
#include "observation.h"
#include "process.h"
#include "stats.h"
#include "strutil.h"

namespace {

constexpr size_t kVpathProofByteLimit = 16 * 1024 * 1024;
constexpr size_t kVpathProofCountLimit = 200000;

// A probe records either a positive answer (1 for present/link or the actual
// file kind) or -errno. Zero means this projection was never consulted.
// Keep readlink independent: a dangling link and an absent name differ.
struct VpathAnswers {
  int exists = 0, kind = 0, link = 0;
  std::string destination;

  int& At(ObservationKind probe) {
    if (probe == ObservationKind::Exists)
      return exists;
    if (probe == ObservationKind::FileKind)
      return kind;
    return link;
  }
};

struct VpathNamespace {
  std::string context;
  uint64_t token = 0;

  bool Bind(std::string_view path) {
    // A file observation snapshot already fixes the working directory for
    // ordinary lookups. Rebind at every new snapshot and after any effect.
    const uint64_t current = ActiveFileObservationToken();
    if (current && current == token)
      return true;
    std::string fresh = ObservationResolutionContext(path);
    if (fresh.empty() || (!context.empty() && context != fresh))
      return false;
    token = current;
    context = std::move(fresh);
    return true;
  }
};

// Scan once per directory instead of statting seven absent link sources
// for each ordinary leaf. Retain the names in a stable order. A directory
// entry is only a candidate: a dangling symlink still needs an exact probe.
struct LinkDirectory {
  uint64_t token = 0;
  size_t bytes = 0;
  std::set<std::string, std::less<>> names;

  bool Read(const std::string& path) {
    static constexpr auto endings = [] {
      std::array<bool, 256> result{};
      result['c'] = true;
      for (std::string_view suffix : kOtherLinkSuffixes)
        result[static_cast<unsigned char>(suffix.back())] = true;
      return result;
    }();
    std::unique_ptr<DIR, decltype(&closedir)> dir(opendir(path.c_str()),
                                                  closedir);
    if (!dir)
      return false;
    for (;;) {
      errno = 0;
      const auto* entry = readdir(dir.get());
      if (!entry)
        return !errno;
      const std::string_view name(entry->d_name);
      if (name.empty() || !endings[static_cast<unsigned char>(name.back())])
        continue;
      const auto dot = name.rfind('.');
      if (dot == name.npos)
        continue;
      const auto ext = name.substr(dot + 1);
      if (ext != "c" && std::find(std::begin(kOtherLinkSuffixes),
                                  std::end(kOtherLinkSuffixes),
                                  ext) == std::end(kOtherLinkSuffixes))
        continue;
      bytes += name.size() + 96;
      if (bytes > kVpathProofByteLimit || names.size() >= kVpathProofCountLimit)
        return false;
      names.emplace(name);
    }
  }

  std::string Encode() const {
    std::string result;
    for (const auto& name : names)
      AppendGraphString(name, &result);
    return result;
  }
};

struct VpathRegenState {
  std::unordered_map<std::string, VpathAnswers> paths;
  std::unordered_map<std::string, LinkDirectory> link_directories;
  std::unordered_set<std::string> unreadable_link_directories;
  std::vector<std::string> literal_link_misses;
  size_t literal_link_probes = 0;
  uint64_t skip_link_scan_token = 0;
  VpathNamespace relative, absolute;
  size_t bytes = 0, count = 0;
  bool complete = true;

  VpathNamespace& Namespace(std::string_view path) {
    return !path.empty() && path.front() == '/' ? absolute : relative;
  }

  // A tentative reuse touches only the affected entries. Copy the prior
  // answers for those paths and merge them only after the whole block passes.
  bool Add(std::string_view path,
           ObservationKind probe,
           int answer,
           std::string_view destination = {},
           const VpathRegenState* prior = nullptr) {
    auto& ns = Namespace(path);
    const bool new_context = ns.context.empty();
    if (path.size() >= PATH_MAX || path.find('\0') != path.npos ||
        !ns.Bind(path))
      return false;
    auto entry = paths.try_emplace(std::string(path));
    auto& answers = entry.first->second;
    bool new_path = entry.second;
    if (new_path && prior) {
      const auto existing = prior->paths.find(entry.first->first);
      if (existing != prior->paths.end()) {
        new_path = false;
        answers = existing->second;
      }
    }
    int& slot = answers.At(probe);
    if (slot)
      return slot == answer && (probe != ObservationKind::Readlink ||
                                answers.destination == destination);

    // Charge the key and link bytes in both the index and the wire image,
    // plus node, bucket and framing overhead. Never raise the record ceiling
    // by grouping different questions about the same name.
    const size_t charge = (new_context ? 2 * ns.context.size() + 64 : 0) +
                          (new_path ? 2 * path.size() + 192 : 0) +
                          2 * destination.size();
    if (count >= kVpathProofCountLimit ||
        charge > kVpathProofByteLimit - bytes) {
      if (!prior)
        RecordStatCounter("regen.vpath_proof_budget_refusals");
      return false;
    }
    bytes += charge;
    ++count;
    slot = answer;
    if (probe == ObservationKind::Readlink)
      answers.destination = destination;
    return true;
  }

  void Refuse() {
    *this = VpathRegenState{};
    complete = false;
  }
};

std::string VpathRegenProofPath() {
  return GetNinjaStampFilename() + ".vpath";
}

std::string EncodeVpathProof(VpathRegenState& state) {
  std::string proof;
  if (!state.link_directories.empty()) {
    AppendGraphString("link-directories-v1", &proof);
    std::string entries;
    for (const auto& [path, directory] : state.link_directories) {
      AppendGraphString(path, &entries);
      AppendGraphString(directory.Encode(), &entries);
    }
    AppendGraphString(entries, &proof);
    if (state.paths.empty())
      return proof;
  }
  // Keep small, individually inspectable observation records compatible
  // with existing readers. Large sets share both namespace and path bytes.
  if (state.count <= 512) {
    AppendGraphString("vpath-regen-proof-v1", &proof);
    for (const auto& entry : state.paths) {
      const auto& path = entry.first;
      const auto& answers = entry.second;
      const auto& context = state.Namespace(path).context;
      auto add = [&](const ObservationRecord& record) {
        AppendGraphString(context, &proof);
        AppendGraphString(record.Encode(), &proof);
      };
      auto stat_answer = [&](ObservationKind probe, int answer) {
        if (answer)
          add({probe,
               {path, context, std::to_string(std::max(0, answer)),
                std::to_string(std::max(0, -answer))}});
      };
      stat_answer(ObservationKind::Exists, answers.exists);
      stat_answer(ObservationKind::FileKind, answers.kind);
      if (answers.link)
        add({ObservationKind::Readlink,
             {path, std::to_string(PATH_MAX),
              answers.link < 0 ? "-1"
                               : std::to_string(answers.destination.size()),
              std::to_string(std::max(0, -answers.link)),
              answers.destination}});
    }
    return proof;
  }
  proof.reserve(state.bytes / 2);
  AppendGraphString("vpath-regen-proof-v2", &proof);
  AppendGraphString(state.relative.context, &proof);
  AppendGraphString(state.absolute.context, &proof);
  for (const auto& [path, answers] : state.paths) {
    AppendGraphString(path, &proof);
    AppendGraphString(std::to_string(answers.exists), &proof);
    AppendGraphString(std::to_string(answers.kind), &proof);
    AppendGraphString(std::to_string(answers.link), &proof);
    AppendGraphString(answers.destination, &proof);
  }
  return proof;
}

bool CheckVpathBatch(std::string_view bytes,
                     std::string_view relative,
                     std::string_view absolute,
                     size_t* count) {
  std::string path;
  while (!bytes.empty()) {
    std::string_view name, exists, kind, link, destination;
    if (!ConsumeGraphStringView(&bytes, &name) || name.size() >= PATH_MAX ||
        name.find('\0') != name.npos ||
        ((!name.empty() && name.front() == '/') ? absolute : relative)
            .empty() ||
        !ConsumeGraphStringView(&bytes, &exists) ||
        !ConsumeGraphStringView(&bytes, &kind) ||
        !ConsumeGraphStringView(&bytes, &link) ||
        !ConsumeGraphStringView(&bytes, &destination))
      return false;
    const size_t probes = (exists != "0") + (kind != "0") + (link != "0");
    if (!probes)
      return false;
    *count += probes;
    path = name;
    if (exists != "0" || kind != "0") {
      struct stat metadata{};
      const int error = stat(path.c_str(), &metadata) == 0 ? 0 : errno;
      if ((error && error != ENOENT && error != ENOTDIR) ||
          (exists != "0" && exists != std::to_string(error ? -error : 1)) ||
          (kind != "0" &&
           kind != std::to_string(
                       error ? -error
                             : static_cast<int>(metadata.st_mode & S_IFMT))))
        return false;
    }
    if (link != "0") {
      char target[PATH_MAX];
      const ssize_t size = readlink(path.c_str(), target, sizeof(target));
      const int error = size < 0 ? errno : 0;
      if ((error && error != ENOENT && error != ENOTDIR && error != EINVAL) ||
          link != std::to_string(error ? -error : 1) ||
          destination != std::string_view(target, size < 0 ? 0 : size))
        return false;
    } else if (!destination.empty()) {
      return false;
    }
  }
  return true;
}

bool ValidateGroupedVpathProof(std::string_view bytes) {
  std::string_view relative, absolute;
  auto current = [&] {
    return (relative.empty() || relative == ObservationResolutionContext({})) &&
           (absolute.empty() || absolute == ObservationResolutionContext("/"));
  };
  if (!ConsumeGraphStringView(&bytes, &relative) ||
      !ConsumeGraphStringView(&bytes, &absolute) || !current())
    return false;
  // Index only the batch boundaries. The bytes stay owned by this call.
  // These are independent, deduplicated probes of a single namespace.
  std::vector<std::string_view> blocks;
  size_t paths = 0;
  while (!bytes.empty()) {
    if (paths == kVpathProofCountLimit)
      return false;
    if (paths++ % kFileBatch == 0)
      blocks.push_back(bytes);
    for (int i = 0; i < 5; ++i) {
      std::string_view field;
      if (!ConsumeGraphStringView(&bytes, &field))
        return false;
    }
  }
  std::atomic<size_t> checked{0};
  VisitFileBatches(paths, [&](size_t begin, size_t end) {
    size_t index = begin / kFileBatch;
    auto block = blocks[index];
    if (end != paths)
      block.remove_suffix(blocks[index + 1].size());
    size_t probes = 0;
    if (!CheckVpathBatch(block, relative, absolute, &probes))
      probes = kVpathProofCountLimit + 1;
    checked.fetch_add(probes, std::memory_order_relaxed);
  });
  return paths && checked <= kVpathProofCountLimit && current();
}

bool ValidateVpathRegenProof(std::string_view bytes) {
  if (bytes.size() > kVpathProofByteLimit || FilesystemEffectsActive())
    return false;
  const uint64_t epoch = FilesystemObservationEpoch();
  std::string_view schema;
  if (!ConsumeGraphStringView(&bytes, &schema))
    return false;
  if (schema == "link-directories-v1") {
    std::string_view entries;
    if (!ConsumeGraphStringView(&bytes, &entries) || entries.empty())
      return false;
    size_t count = 0;
    while (!entries.empty()) {
      std::string_view path, names;
      LinkDirectory directory;
      if (++count > kVpathProofCountLimit ||
          !ConsumeGraphStringView(&entries, &path) || path.empty() ||
          path.size() >= PATH_MAX || path.find('\0') != path.npos ||
          !ConsumeGraphStringView(&entries, &names) ||
          !directory.Read(std::string(path)) || names != directory.Encode())
        return false;
    }
    if (bytes.empty())
      return !FilesystemEffectsActive() &&
             epoch == FilesystemObservationEpoch();
    if (!ConsumeGraphStringView(&bytes, &schema))
      return false;
  }
  if (schema == "vpath-regen-proof-v2")
    return ValidateGroupedVpathProof(bytes) && !FilesystemEffectsActive() &&
           epoch == FilesystemObservationEpoch();
  if (schema != "vpath-regen-proof-v1")
    return false;
  size_t count = 0;
  while (!bytes.empty()) {
    std::string_view context, encoded;
    ObservationRecord record;
    if (++count > kVpathProofCountLimit ||
        !ConsumeGraphStringView(&bytes, &context) ||
        !ConsumeGraphStringView(&bytes, &encoded) ||
        !ObservationRecord::Decode(std::string(encoded), &record) ||
        (record.kind != ObservationKind::Exists &&
         record.kind != ObservationKind::FileKind &&
         record.kind != ObservationKind::Readlink) ||
        record.fields.empty() || context.empty() ||
        context != ObservationResolutionContext(record.fields[0]) ||
        !record.Validate())
      return false;
  }
  return count && !FilesystemEffectsActive() &&
         epoch == FilesystemObservationEpoch();
}

#define RETURN_TRUE              \
  do {                           \
    if (g_flags.dump_kati_stamp) \
      needs_regen_ = true;       \
    else                         \
      return true;               \
  } while (0)

bool ShouldIgnoreDirty(std::string_view s) {
  Pattern pat(g_flags.ignore_dirty_pattern ? g_flags.ignore_dirty_pattern : "");
  Pattern nopat(
      g_flags.no_ignore_dirty_pattern ? g_flags.no_ignore_dirty_pattern : "");
  return pat.Match(s) && !nopat.Match(s);
}

// Parallelism changes execution, not the generated graph. MAKEFLAGS is
// reconstructed on every invocation and may contain a job count inherited
// from a parent make on one invocation but not the next. Compare the
// remaining flags so graph-affecting options (for example -e) still trigger
// regeneration.
std::string NormalizeMakeFlags(std::string_view flags) {
  std::istringstream input{std::string(flags)};
  std::string token;
  std::string normalized;
  std::string jobs = std::to_string(g_flags.num_jobs);
  while (input >> token) {
    if (token == "-j" || token == "--jobs" || token.rfind("-j", 0) == 0 ||
        token.rfind("--jobs=", 0) == 0) {
      std::string count;
      if (token == "-j" || token == "--jobs") {
        input >> std::ws;
        if (input.peek() >= '0' && input.peek() <= '9')
          input >> count;
      } else {
        count = token.substr(token[1] == 'j' ? 2 : 7);
      }
      if (!g_flags.num_jobs_specified && !count.empty())
        jobs = count;
      continue;
    }
    if (!normalized.empty())
      normalized.push_back(' ');
    normalized += token;
  }
  return normalized + " --effective-jobs=" + jobs;
}

const char* ShellEnvironmentValue(const char* name,
                                  const std::vector<std::string>& environment,
                                  const std::vector<std::string>& unsets) {
  const std::string prefix = std::string(name) + "=";
  for (const std::string& value : environment)
    if (HasPrefix(value, prefix))
      return value.c_str() + prefix.size();
  if (std::find(unsets.begin(), unsets.end(), name) != unsets.end())
    return nullptr;
  return getenv(name);
}

bool StandardProbeUtilities(const char* search) {
  if (!search)
    return false;
  for (const char* name : {"mkdir", "rm"}) {
    std::string_view directories(search);
    bool standard = false;
    for (;;) {
      const size_t colon = directories.find(':');
      const std::string directory(directories.substr(0, colon));
      const std::string path =
          (directory.empty() ? "." : directory) + "/" + name;
      if (access(path.c_str(), X_OK) == 0) {
        struct stat selected, system;
        if (stat(path.c_str(), &selected) != 0 || !S_ISREG(selected.st_mode))
          return false;
        for (const char* root : {"/usr/bin/", "/bin/"})
          if (stat((std::string(root) + name).c_str(), &system) == 0 &&
              selected.st_dev == system.st_dev &&
              selected.st_ino == system.st_ino)
            standard = true;
        break;
      }
      if ((errno != ENOENT && errno != ENOTDIR) ||
          colon == std::string_view::npos)
        break;
      directories.remove_prefix(colon + 1);
    }
    if (!standard)
      return false;
  }
  return true;
}

bool NativeKbuildCompilerProbe(const std::string& command,
                               const std::vector<std::string>& environment,
                               const std::vector<std::string>& unsets,
                               std::string* result,
                               int* status) {
  if (!getenv("KATI_IMPORT_VALIDATE_ONLY") || !ImportObservationActive() ||
      !g_flags.GraphOptimizationEnabled("evaluation"))
    return false;
  constexpr std::string_view prefix =
      "set -e; TMP=.tmp_$$/tmp; trap \"rm -rf .tmp_$$\" EXIT; "
      "mkdir -p .tmp_$$; if (";
  constexpr std::string_view middle = ") >/dev/null 2>&1; then echo \"";
  constexpr std::string_view branch = "\"; else echo \"";
  constexpr std::string_view suffix = "\"; fi";
  if (!HasPrefix(command, prefix) || !HasSuffix(command, suffix))
    return false;
  const size_t condition_end = command.find(middle, prefix.size());
  if (condition_end == std::string::npos)
    return false;
  const size_t success_begin = condition_end + middle.size();
  const size_t success_end = command.find(branch, success_begin);
  if (success_end == std::string::npos)
    return false;
  const size_t failure_begin = success_end + branch.size();
  const std::string success =
      command.substr(success_begin, success_end - success_begin);
  const std::string failure = command.substr(
      failure_begin, command.size() - suffix.size() - failure_begin);
  for (const std::string* value : {&success, &failure})
    if (value->find_first_of("\"\\$`\n\r") != std::string::npos ||
        *value == "-n" || *value == "-e" || *value == "-E")
      return false;
  std::string compiler =
      command.substr(prefix.size(), condition_end - prefix.size());
  const size_t first = compiler.find_first_not_of(" \t");
  if (first == std::string::npos)
    return false;
  compiler.erase(0, first);
  const std::string program = compiler.substr(0, compiler.find_first_of(" \t"));
  const std::string_view name = Basename(program);
  const bool clang =
      name == "clang" || (HasPrefix(name, "clang-") && name.size() > 6 &&
                          name.substr(6).find_first_not_of("0123456789.") ==
                              std::string_view::npos);
  if (program.empty() ||
      program.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRST"
                                "UVWXYZ0123456789_./-") != std::string::npos ||
      (!clang && program.find('/') == std::string::npos) ||
      !HasSuffix(compiler, " -o \"$TMP\""))
    return false;
  if (ShellEnvironmentValue("ENV", environment, unsets) ||
      ShellEnvironmentValue("BASH_ENV", environment, unsets))
    return false;
  for (char** entry = environ; entry && *entry; ++entry)
    if (HasPrefix(*entry, "BASH_FUNC_"))
      return false;
  for (const std::string& value : environment)
    if (HasPrefix(value, "BASH_FUNC_"))
      return false;
  // PATH wrappers can intentionally change probe status or effects. Native
  // directory operations are equivalent only to the installed system tools.
  if (!StandardProbeUtilities(
          ShellEnvironmentValue("PATH", environment, unsets)))
    return false;
  const size_t output = compiler.size() - std::string_view("\"$TMP\"").size();
  if (compiler.substr(0, output).find_first_of("\"';|&<>$`\\\n\r(){}*?[]#~!") !=
      std::string::npos)
    return false;
  // Exclusive creation prevents an interrupted or user-owned scratch path
  // from becoming ours. Unsupported forms retain the complete shell script.
  const std::string directory = ".tmp_" + std::to_string(getpid());
  if (mkdir(directory.c_str(), 0777) != 0)
    return false;
  // Both components contain only fixed punctuation and decimal PID digits.
  compiler.replace(output, std::string::npos, directory + "/tmp");
  const std::string script = "set -e; TMP=" + directory + "/tmp; if " +
                             compiler + command.substr(condition_end + 1);
  const int raw = RunCommand("/bin/sh", "-c", script, RedirectStderr::NONE,
                             result, true, {}, -1, &environment, &unsets);
  FormatForCommandSubstitution(result);
  std::error_code error;
  std::filesystem::remove_all(directory, error);
  *status = error ? 1 : WIFEXITED(raw) ? WEXITSTATUS(raw) : 1;
  RecordStatCounter("native_kbuild_probe_validations");
  return true;
}

class StampChecker {
  struct GlobResult {
    std::string pat;
    std::vector<std::string> result;
  };

  struct ShellResult {
    CommandOp op;
    std::string shell;
    std::string shellflag;
    std::string cmd;
    std::vector<std::string> environment, unset_environment;
    std::string environment_observations;
    std::string result;
    int status = 0;
    std::vector<std::string> missing_dirs;
    std::vector<std::string> files;
    std::vector<std::string> read_dirs;
  };

 public:
  StampChecker() : needs_regen_(false) {}

  bool NeedsRegen(double start_time,
                  const std::string& orig_args,
                  bool probe = false) {
    probe_ = probe;
    ResetValidatedShellResults();
    if (IsMissingOutputs())
      RETURN_TRUE;

    COLLECT_STATS("stamp validation");
    const std::string stamp_filename = GetNinjaStampFilename();
    const bool refresh = !g_flags.explain && !g_flags.import_root;
    struct stat opened;
    FILE* fp = OpenGraphStamp(stamp_filename, refresh, &opened);
    if (!fp) {
      if (g_flags.regen_debug)
        printf("%s: %s\n", stamp_filename.c_str(), strerror(errno));
      return true;
    }
    ScopedFile sfp(fp);
    if (CheckStep1(orig_args, stamp_filename, fp))
      RETURN_TRUE;

    if (probe_) {
      // A literal include is an existence check. Keep expansions and effects
      // in the isolated session that can consume a validated shell prefix.
      if (!commands_.empty() || !import_plans_.empty())
        return true;
      for (const auto& glob : globs_)
        if (strcspn(glob.pat.c_str(), "?*[\\(") != glob.pat.size())
          return true;
    }
    if (CheckStep2())
      RETURN_TRUE;

    // Shell validation and imported graphs may execute effects after the first
    // proof check. Validate again before accepting the retained Ninja graph.
    if (!vpath_proof_.empty() &&
        (!commands_.empty() || !import_plans_.empty()) &&
        (GetFileIdentity(vpath_proof_path_) != vpath_identity_ ||
         !ValidateVpathRegenProof(vpath_proof_) ||
         GetFileIdentity(vpath_proof_path_) != vpath_identity_)) {
      RecordStatCounter("regen.vpath_proof_refusals");
      RETURN_TRUE;
    }

    if (!monitor_checkpoint_.empty() &&
        !MonitorCheckpointValid(monitor_checkpoint_)) {
      LOG_STAT("monitor fallback: changes during stamp validation");
      RETURN_TRUE;
    }

    if (!needs_regen_ && refresh) {
      // Effects can replace or modify the stamp. Keep the checked descriptor
      // open so a replacement can never receive this graph's checkpoint.
      struct stat current;
      if (lstat(stamp_filename.c_str(), &current) != 0 ||
          GetFileIdentityFromStat(current) != GetFileIdentityFromStat(opened))
        return true;
      if (fseek(fp, 0, SEEK_SET) != 0 ||
          fwrite(&start_time, sizeof(start_time), 1, fp) != 1 || fflush(fp))
        return true;
    }
    return needs_regen_;
  }

 private:
  bool probe_ = false;

  bool IsMissingOutputs() {
    if (!Exists(GetNinjaFilename())) {
      if (!g_flags.import_root && (g_flags.regen_debug || g_flags.explain))
        fprintf(stderr, "%s is missing, regenerating...\n",
                GetNinjaFilename().c_str());
      return true;
    }
    if (!Exists(GetNinjaShellScriptFilename())) {
      if (!g_flags.import_root && (g_flags.regen_debug || g_flags.explain))
        fprintf(stderr, "%s is missing, regenerating...\n",
                GetNinjaShellScriptFilename().c_str());
      return true;
    }
    if (!Exists(GetEnvScriptFilename())) {
      if (!g_flags.import_root && (g_flags.regen_debug || g_flags.explain))
        fprintf(stderr, "%s is missing, regenerating...\n",
                GetEnvScriptFilename().c_str());
      return true;
    }
    return false;
  }

  bool CheckStep1(const std::string& orig_args,
                  const std::string& stamp_filename,
                  FILE* fp) {
#define LOAD_INT(fp)                                               \
  ({                                                               \
    int v = LoadInt(fp);                                           \
    if (v < 0 || v > 1000000) {                                    \
      fprintf(stderr, "incomplete kati_stamp, regenerating...\n"); \
      RETURN_TRUE;                                                 \
    }                                                              \
    v;                                                             \
  })

#define LOAD_STRING(fp, s)                                         \
  ({                                                               \
    if (!LoadString(fp, s)) {                                      \
      fprintf(stderr, "incomplete kati_stamp, regenerating...\n"); \
      RETURN_TRUE;                                                 \
    }                                                              \
  })

    double gen_time = 0;
    size_t r = fread(&gen_time, sizeof(gen_time), 1, fp);
    if (r != 1) {
      fprintf(stderr, "incomplete kati_stamp, regenerating...\n");
      RETURN_TRUE;
    }
    char magic[4];
    if (fread(magic, 1, sizeof(magic), fp) != sizeof(magic) ||
        memcmp(magic, "KAT9", sizeof(magic)) != 0) {
      fprintf(stderr, "obsolete kati_stamp, regenerating...\n");
      RETURN_TRUE;
    }
    if (g_flags.regen_debug)
      printf("Generated time: %f\n", gen_time);

    int requires_evaluation = LOAD_INT(fp);
    if (requires_evaluation == 2) {
      std::string proof, configuration, arguments, path, identity;
      if (!g_flags.GraphOptimizationEnabled("includes") ||
          !ReadGraphCache(stamp_filename + ".includes", &proof))
        RETURN_TRUE;
      std::string_view view(proof);
      if (!ConsumeGraphString(&view, &configuration) ||
          !ConsumeGraphString(&view, &arguments) || arguments != orig_args ||
          configuration != g_flags.GraphOptimizationIdentity())
        RETURN_TRUE;
      std::vector<std::string> proof_paths, proof_identities;
      while (!view.empty()) {
        if (!ConsumeGraphString(&view, &path) ||
            !ConsumeGraphString(&view, &identity))
          RETURN_TRUE;
        proof_paths.push_back(std::move(path));
        proof_identities.push_back(std::move(identity));
      }
      const auto proof_metadata = StatFiles(proof_paths);
      for (size_t i = 0; i < proof_paths.size(); ++i) {
        const std::string& path = proof_paths[i];
        std::string& identity = proof_identities[i];
        constexpr std::string_view edge = "include-edge-v1:";
        if (HasPrefix(identity, edge)) {
          std::string_view record(identity);
          record.remove_prefix(edge.size());
          std::string content;
          if (!ConsumeGraphString(&record, &content) ||
              !HasPrefix(content, "content:") || proof_metadata[i].error ||
              !S_ISREG(proof_metadata[i].metadata.st_mode) || record.empty())
            RETURN_TRUE;
          const auto output = FileStamp::FromStat(proof_metadata[i].metadata);
          while (!record.empty()) {
            std::string input;
            struct stat metadata;
            if (!ConsumeGraphString(&record, &input) ||
                stat(input.c_str(), &metadata) || !S_ISREG(metadata.st_mode) ||
                FileStamp::FromStat(metadata) > output)
              RETURN_TRUE;
          }
          identity = std::move(content);
        }
        const bool content_identity = identity.compare(0, 8, "content:") == 0;
        const bool matches =
            content_identity
                ? FileContentIdentityMatches(path, identity, &proof_metadata[i])
                : proof_metadata[i].Identity() == identity;
        if (identity == "unreadable" || !matches) {
          if (path == VpathRegenProofPath())
            RecordStatCounter("regen.vpath_proof_refusals");
          if (getenv("KATI_IMPORT_VALIDATE_ONLY"))
            fprintf(stderr, "import include proof changed: %s\n", path.c_str());
          RETURN_TRUE;
        }
      }
    } else if (requires_evaluation != 0) {
      if (getenv("KATI_IMPORT_VALIDATE_ONLY"))
        fprintf(stderr, "import requires evaluation: %d\n",
                requires_evaluation);
      if (g_flags.explain)
        printf(
            "Makefile evaluation has observable effects or generated inputs; "
            "regenerating...\n");
      RETURN_TRUE;
    }

    std::string s, s2;
    if (LOAD_INT(fp) != 3)
      RETURN_TRUE;
    for (int i = 0; i < 3; ++i) {
      LOAD_STRING(fp, &s);
      LOAD_STRING(fp, &s2);
      if (s2 == "missing" || s2 == "unreadable" || GetFileIdentity(s) != s2) {
        if (g_flags.regen_debug)
          printf("generation artifact %s changed, regenerating...\n",
                 s.c_str());
        RETURN_TRUE;
      }
    }
    int num_files = LOAD_INT(fp);
    std::vector<std::string> paths(num_files), recorded(num_files);
    for (int i = 0; i < num_files; i++) {
      LOAD_STRING(fp, &paths[i]);
      LOAD_STRING(fp, &recorded[i]);
    }
    std::vector<std::string> identities;
    std::vector<double> timestamps;
    // A daemon that appears after the supervisor's socket check can be
    // used on the next invocation. Keep IPC in the isolated generator.
    bool monitored =
        !probe_ && !ImportObservationActive() &&
        MonitorSnapshot(paths, &identities, &timestamps, &monitor_checkpoint_);
    if (!monitored)
      monitor_checkpoint_.clear();
    if (g_flags.GraphOptimizationEnabled("monitor"))
      LOG_STAT("monitor snapshots: %d accepted, %d ordinary fallbacks",
               monitored ? 1 : 0, monitored ? 0 : 1);
    if (g_flags.regen_debug && g_flags.GraphOptimizationEnabled("monitor"))
      printf("monitor: %s\n",
             monitored ? "validated snapshot" : "ordinary validation fallback");
    const auto metadata =
        monitored ? std::vector<FileMetadata>() : StatFiles(paths);
    const struct stat empty_metadata = {};
    const std::filesystem::path proof_path(stamp_filename + ".vpath");
    const std::string proof_name = proof_path.filename();
    for (int i = 0; i < num_files; i++) {
      const auto& s = paths[i];
      auto& s2 = recorded[i];
      const bool generated_artifact = s2.compare(0, 10, "generated:") == 0;
      if (generated_artifact)
        s2.erase(0, 10);
      bool is_vpath_proof = s == proof_path.native();
      if (!is_vpath_proof &&
          std::string_view(s).substr(s.rfind('/') + 1) == proof_name) {
        const std::filesystem::path recorded_path(s);
        std::error_code recorded_error, current_error;
        const auto recorded_parent = std::filesystem::canonical(
            recorded_path.parent_path(), recorded_error);
        const auto current_parent =
            std::filesystem::canonical(proof_path.parent_path(), current_error);
        if (recorded_error || current_error)
          RETURN_TRUE;
        is_vpath_proof = recorded_parent == current_parent;
      }
      if (is_vpath_proof) {
        std::string proof;
        if (!generated_artifact || s2 == "missing" || s2 == "unreadable" ||
            GetFileIdentity(s) != s2 ||
            !ReadGraphCache(s, &proof, nullptr, nullptr,
                            kVpathProofByteLimit) ||
            GetFileIdentity(s) != s2 || !ValidateVpathRegenProof(proof)) {
          RecordStatCounter("regen.vpath_proof_refusals");
          if (g_flags.regen_debug)
            printf("VPATH provider proof changed, regenerating...\n");
          RETURN_TRUE;
        }
        vpath_proof_ = std::move(proof);
        vpath_proof_path_ = s;
        vpath_identity_ = s2;
        RecordStatCounter("regen.vpath_proof_validations");
        continue;
      }
      const bool content_identity = s2.compare(0, 8, "content:") == 0;
      if (content_identity)
        s2.erase(0, 8);
      const struct stat& st = monitored ? empty_metadata : metadata[i].metadata;
      const bool exists = !monitored && metadata[i].error == 0;
      const int stat_error = monitored ? 0 : metadata[i].error;
      double ts = monitored ? timestamps[i]
                  : exists  ? GetTimestampFromStat(st)
                            : -1;
      const std::string identity =
          content_identity ? (FileContentIdentityMatches(
                                  s, s2, monitored ? nullptr : &metadata[i])
                                  ? s2
                                  : "changed-content")
          : monitored      ? identities[i]
          : exists         ? GetFileIdentityFromStat(st)
          : stat_error == ENOENT ? "missing"
                                 : "unreadable";
      // GetTimestamp returns < 0 when there's an error reading the file, like
      // when its been removed.
      const bool unchanged_missing = s2 == "missing" && identity == "missing";
      if (!unchanged_missing &&
          ((!generated_artifact && !content_identity && gen_time < ts) ||
           ts < 0 || identity != s2 || s2 == "unreadable")) {
        if (g_flags.regen_ignoring_kati_binary) {
          if (s == GetExecutablePath()) {
            fprintf(stderr, "%s was modified, ignored.\n", s.c_str());
            continue;
          }
        }
        if (ShouldIgnoreDirty(s)) {
          if (g_flags.regen_debug)
            printf("file %s: ignored (%f)\n", s.c_str(), ts);
          continue;
        }
        if (g_flags.dump_kati_stamp)
          printf("file %s: dirty (%f)\n", s.c_str(), ts);
        else if (!g_flags.import_root && !probe_)
          fprintf(stderr, "%s was modified, regenerating...\n", s.c_str());
        RETURN_TRUE;
      } else if (g_flags.dump_kati_stamp) {
        printf("file %s: clean (%f)\n", s.c_str(), ts);
      }
    }

    int num_undefineds = LOAD_INT(fp);
    for (int i = 0; i < num_undefineds; i++) {
      LOAD_STRING(fp, &s);
      if (getenv(s.c_str())) {
        if (g_flags.dump_kati_stamp) {
          printf("env %s: dirty (unset => %s)\n", s.c_str(), getenv(s.c_str()));
        } else if (!probe_) {
          fprintf(stderr, "Environment variable %s was set, regenerating...\n",
                  s.c_str());
        }
        RETURN_TRUE;
      } else if (g_flags.dump_kati_stamp) {
        printf("env %s: clean (unset)\n", s.c_str());
      }
    }

    int num_envs = LOAD_INT(fp);
    for (int i = 0; i < num_envs; i++) {
      LOAD_STRING(fp, &s);
      const char* val_c_str = getenv(s.c_str());
      std::string_view val(val_c_str ? val_c_str : "");
      LOAD_STRING(fp, &s2);
      if ((s == "MAKEFLAGS" || s == "MFLAGS" || s == "MAKEOVERRIDES") &&
          s2.compare(0, 10, "caller-v1:") == 0) {
        const bool matches =
            s2 == "caller-v1:0"
                ? val_c_str == nullptr
                : s2.compare(0, 11, "caller-v1:1") == 0 && val_c_str &&
                      (s == "MAKEFLAGS" ? NormalizeMakeFlags(val) ==
                                              NormalizeMakeFlags(s2.substr(11))
                                        : val == s2.substr(11));
        if (!matches)
          RETURN_TRUE;
        continue;
      }
      const bool changed =
          s.empty()          ? InvocationEnvironmentIdentity() != s2
          : s == "MAKEFLAGS" ? NormalizeMakeFlags(val) != NormalizeMakeFlags(s2)
                             : val != s2 || (!val_c_str && s == "PATH");
      if (changed) {
        if (g_flags.dump_kati_stamp) {
          printf("env %s: dirty (%s => %.*s)\n", s.c_str(), s2.c_str(),
                 SPF(val));
        } else if (!probe_) {
          fprintf(stderr,
                  "Environment variable %s was modified (%s => %.*s), "
                  "regenerating...\n",
                  s.c_str(), s2.c_str(), SPF(val));
        }
        RETURN_TRUE;
      } else if (g_flags.dump_kati_stamp) {
        printf("env %s: clean (%.*s)\n", s.c_str(), SPF(val));
      }
    }

    int num_globs = LOAD_INT(fp);
    for (int i = 0; i < num_globs; i++) {
      GlobResult* gr = &globs_.emplace_back();
      LOAD_STRING(fp, &gr->pat);
      int num_files = LOAD_INT(fp);
      gr->result.resize(num_files);
      for (int j = 0; j < num_files; j++) {
        LOAD_STRING(fp, &gr->result[j]);
      }
    }

    int num_crs = LOAD_INT(fp);
    for (int i = 0; i < num_crs; i++) {
      ShellResult* sr = &commands_.emplace_back();
      sr->op = static_cast<CommandOp>(LOAD_INT(fp));
      LOAD_STRING(fp, &sr->shell);
      LOAD_STRING(fp, &sr->shellflag);
      LOAD_STRING(fp, &sr->cmd);
      for (auto* entries : {&sr->environment, &sr->unset_environment}) {
        const int count = LOAD_INT(fp);
        entries->resize(count);
        for (std::string& value : *entries)
          LOAD_STRING(fp, &value);
      }
      LOAD_STRING(fp, &sr->environment_observations);
      LOAD_STRING(fp, &sr->result);
      sr->status = LOAD_INT(fp);

      std::string file;
      // Ignore debug info
      LOAD_STRING(fp, &file);
      LOAD_INT(fp);

      if (sr->op == CommandOp::FIND) {
        int num_missing_dirs = LOAD_INT(fp);
        for (int j = 0; j < num_missing_dirs; j++) {
          LOAD_STRING(fp, &s);
          sr->missing_dirs.push_back(s);
        }
        int num_files = LOAD_INT(fp);
        for (int j = 0; j < num_files; j++) {
          LOAD_STRING(fp, &s);
          sr->files.push_back(s);
        }
        int num_read_dirs = LOAD_INT(fp);
        for (int j = 0; j < num_read_dirs; j++) {
          LOAD_STRING(fp, &s);
          sr->read_dirs.push_back(s);
        }
      }
    }

    LoadString(fp, &s);
    if (orig_args != s) {
      if (!probe_)
        fprintf(stderr, "arguments changed, regenerating...\n");
      RETURN_TRUE;
    }
    const int plan_count = LOAD_INT(fp);
    for (int i = 0; i < plan_count; ++i) {
      LOAD_STRING(fp, &s);
      import_plans_.push_back(s);
    }
    return needs_regen_;
  }

  bool CheckGlobResult(const GlobResult* gr, std::string* err) {
    COLLECT_STATS("glob time (regen)");
    const auto& files = Glob(gr->pat);
    const bool needs_regen = files != gr->result;
    if (needs_regen) {
      if (ShouldIgnoreDirty(gr->pat)) {
        if (g_flags.dump_kati_stamp) {
          printf("wildcard %s: ignored\n", gr->pat.c_str());
        }
        return false;
      }
      if (g_flags.dump_kati_stamp) {
        printf("wildcard %s: dirty\n", gr->pat.c_str());
      } else {
        *err = StringPrintf("wildcard(%s) was changed, regenerating...\n",
                            gr->pat.c_str());
      }
    } else if (g_flags.dump_kati_stamp) {
      printf("wildcard %s: clean\n", gr->pat.c_str());
    }
    return needs_regen;
  }

  bool CheckShellResult(const ShellResult* sr, std::string* err) {
    if (sr->op == CommandOp::GLOB) {
      std::string current;
      for (const std::string& match : Glob(sr->cmd))
        AppendGraphString(match, &current);
      if (current != sr->result && !ShouldIgnoreDirty(sr->cmd)) {
        *err = StringPrintf("wildcard(%s) was changed, regenerating...\n",
                            sr->cmd.c_str());
        return true;
      }
      RememberValidatedQuery(CommandOp::GLOB, sr->cmd, current);
      return false;
    }
    if (sr->op == CommandOp::REALPATH) {
      char path[PATH_MAX];
      const std::string current = realpath(sr->cmd.c_str(), path) ? path : "";
      if (current != sr->result) {
        *err = StringPrintf("realpath(%s) was changed, regenerating...\n",
                            sr->cmd.c_str());
        return true;
      }
      RememberValidatedQuery(CommandOp::REALPATH, sr->cmd, current);
      return false;
    }
    if (sr->op == CommandOp::READ || sr->op == CommandOp::READ_MISSING) {
      std::string_view record(sr->result);
      std::string version, identity, value;
      const bool decoded =
          ConsumeGraphString(&record, &version) &&
          ConsumeGraphString(&record, &identity) &&
          ((version == "file-observation-v1" && record.empty()) ||
           (version == "file-read-v1" && ConsumeGraphString(&record, &value) &&
            record.empty()));
      if (!decoded || identity == "unreadable" ||
          GetFileIdentity(sr->cmd) != identity) {
        if (g_flags.dump_kati_stamp)
          printf("file %s: dirty\n", sr->cmd.c_str());
        else
          *err = StringPrintf("$(file <%s) was changed, regenerating...\n",
                              sr->cmd.c_str());
        return true;
      }
      if (version == "file-read-v1")
        RememberValidatedQuery(CommandOp::READ, sr->cmd, sr->result);
      if (g_flags.dump_kati_stamp)
        printf("file %s: clean\n", sr->cmd.c_str());
      return false;
    }

    if (sr->op == CommandOp::WRITE || sr->op == CommandOp::APPEND) {
      ScopedFilesystemEffect effect;
      FILE* f =
          fopen(sr->cmd.c_str(), (sr->op == CommandOp::WRITE) ? "wb" : "ab");
      if (f == NULL) {
        PERROR("fopen");
      }

      if (!sr->result.empty() && fwrite(sr->result.data(), 1, sr->result.size(),
                                        f) != sr->result.size()) {
        PERROR("fwrite");
      }

      if (fclose(f) != 0) {
        PERROR("fclose");
      }
      RememberValidatedFileEffect(sr->op, sr->cmd, sr->result);

      if (g_flags.dump_kati_stamp)
        printf("file %s: clean (write)\n", sr->cmd.c_str());
      return false;
    }

    if (!sr->environment_observations.empty()) {
      std::string_view observations(sr->environment_observations);
      std::string version, complete;
      bool valid = ConsumeGraphString(&observations, &version) &&
                   version == "shell-environment-observations-v1" &&
                   ConsumeGraphString(&observations, &complete) &&
                   complete == "1";
      while (valid && !observations.empty()) {
        std::string encoded;
        ObservationRecord observation;
        valid = ConsumeGraphString(&observations, &encoded) &&
                ObservationRecord::Decode(encoded, &observation) &&
                observation.Validate();
      }
      if (!valid) {
        *err = "shell environment requires evaluation, regenerating...\n";
        return true;
      }
    }

    FindCommand fc;
    if (fc.Parse(sr->cmd) && !fc.chdir.empty() && ShouldIgnoreDirty(fc.chdir)) {
      if (g_flags.dump_kati_stamp)
        printf("shell %s: ignored\n", sr->cmd.c_str());
      return false;
    }

    COLLECT_STATS_WITH_SLOW_REPORT("shell time (regen)", sr->cmd.c_str());
    std::string result;
    std::string native_packet;
    int status = 0;
    if (sr->op == CommandOp::FIND) {
      // Reexecute only the native interpreter. Directory timestamps cannot
      // certify negative matches, top-level membership or symlink searches.
      std::unique_ptr<FindCommand> descriptor;
      if (!QueryNativeFind(sr->cmd, &native_packet) ||
          !DecodeNativeFind(sr->cmd, native_packet, &result, &descriptor)) {
        *err = "native find validation uncertain, regenerating...\n";
        return true;
      }
    } else if (sr->shell == "/bin/sh" && sr->shellflag == "-c" &&
               NativeKbuildCompilerProbe(sr->cmd, sr->environment,
                                         sr->unset_environment, &result,
                                         &status)) {
      // The native path already returns command-substitution text and the
      // literal branch's status; the compiler itself is always executed.
    } else {
      result.reserve(sr->result.size());
      const int raw_status = RunCommand(
          sr->shell, sr->shellflag, sr->cmd, RedirectStderr::NONE, &result,
          true, {}, -1, &sr->environment, &sr->unset_environment);
      FormatForCommandSubstitution(&result);
      status = WIFEXITED(raw_status) ? WEXITSTATUS(raw_status) : 1;
    }
    const bool changed = sr->result != result || sr->status != status;
    if (sr->op == CommandOp::SHELL || sr->op == CommandOp::FIND)
      RememberValidatedShellResult(sr->shell, sr->shellflag, sr->cmd,
                                   sr->environment, sr->unset_environment,
                                   std::move(result), status,
                                   std::move(native_packet));
    if (changed) {
      if (g_flags.dump_kati_stamp) {
        printf("shell %s: dirty\n", sr->cmd.c_str());
      } else {
        *err = StringPrintf("$(shell %s) was changed, regenerating...\n",
                            sr->cmd.c_str());
      }
      return true;
    } else if (g_flags.regen_debug) {
      printf("shell %s: clean (rerun)\n", sr->cmd.c_str());
    }
    return false;
  }

  bool CheckStep2() {
    // A dirty wildcard must select the new branch before we execute effects
    // with the recorded environment. Keep evaluation and diagnostics ordered.
    if (globs_.size() >= 2048 && !ImportObservationActive()) {
      std::vector<const std::string*> patterns;
      patterns.reserve(globs_.size());
      for (const auto& gr : globs_)
        patterns.push_back(&gr.pat);
      PrimeLiteralGlobs(patterns);
    }
    for (const auto& gr : globs_) {
      if (CheckGlobResult(&gr, &msg_)) {
        needs_regen_ = true;
        break;
      }
    }

    if (!needs_regen_) {
      bool untracked = false;
      for (const auto& sr : commands_) {
        if (sr.op == CommandOp::EVAL_BARRIER) {
          untracked = true;
          continue;
        }
        // An explicitly untracked operation need not run on a clean build.
        // Its state cannot certify later effects, however: if one of those
        // effects then requested evaluation it could be executed twice.
        const bool requires_evaluation =
            untracked &&
            (sr.op == CommandOp::SHELL || sr.op == CommandOp::WRITE ||
             sr.op == CommandOp::APPEND);
        if (requires_evaluation)
          msg_ = "untracked operation precedes an effect, regenerating...\n";
        if (requires_evaluation || CheckShellResult(&sr, &msg_)) {
          needs_regen_ = true;
          // Later commands may belong to a branch selected by this result.
          // Replay the validated prefix during evaluation, then execute the
          // newly selected branch exactly once.
          break;
        }
      }
    }
    if (!needs_regen_) {
      for (const std::string& plan : import_plans_)
        if (!ValidateImportedGraph(plan)) {
          LOG_STAT("import validation changed: %s", plan.c_str());
          needs_regen_ = true;
          msg_ = "Imported evaluation changed, regenerating...\n";
          break;
        }
    }
    if (needs_regen_ && !probe_) {
      fprintf(stderr, "%s", msg_.c_str());
    }
    return needs_regen_;
  }

 private:
  std::string vpath_proof_;
  std::string vpath_proof_path_;
  std::string vpath_identity_;
  std::deque<GlobResult> globs_;
  std::deque<ShellResult> commands_;
  std::vector<std::string> import_plans_;
  bool needs_regen_;
  std::string msg_;
  std::string monitor_checkpoint_;
};

}  // namespace

void RecordVpathExists(std::string_view path, bool exists, int error) {
  if (!g_flags.generate_ninja)
    return;
  auto& state = SessionService<VpathRegenState>();
  if (!state.complete)
    return;
  if ((!exists && error != ENOENT && error != ENOTDIR) ||
      (exists && error != 0) ||
      !state.Add(path, ObservationKind::Exists, exists ? 1 : -error))
    state.Refuse();
}

void RecordVpathKind(std::string_view path, unsigned kind, int error) {
  if (!g_flags.generate_ninja)
    return;
  auto& state = SessionService<VpathRegenState>();
  if (!state.complete)
    return;
  if ((!kind && error != ENOENT && error != ENOTDIR) || (kind && error) ||
      kind > S_IFMT ||
      !state.Add(path, ObservationKind::FileKind,
                 kind ? static_cast<int>(kind) : -error))
    state.Refuse();
}

void RecordVpathReadlink(std::string_view path,
                         long size,
                         int error,
                         std::string_view value) {
  if (!g_flags.generate_ninja)
    return;
  auto& state = SessionService<VpathRegenState>();
  if (!state.complete)
    return;
  if ((size < 0 &&
       (size != -1 || !value.empty() ||
        (error != EINVAL && error != ENOENT && error != ENOTDIR))) ||
      (size >= 0 && (error || size >= PATH_MAX ||
                     static_cast<size_t>(size) != value.size())) ||
      !state.Add(path, ObservationKind::Readlink, size < 0 ? -error : 1, value))
    state.Refuse();
}

bool RecordVpathObservationProof(const ObservationBlock& expected,
                                 uint64_t capture_epoch) {
  if (!g_flags.generate_ninja || FilesystemEffectsActive() ||
      capture_epoch != FilesystemObservationEpoch())
    return false;
  auto& state = SessionService<VpathRegenState>();
  if (!state.complete)
    return false;
  VpathRegenState staged;
  staged.relative = state.relative;
  staged.absolute = state.absolute;
  staged.relative.token = staged.absolute.token = 0;
  staged.count = state.count;
  staged.bytes = state.bytes;
  const auto stage = [&](const ObservationRecord& record) {
    const bool link = record.kind == ObservationKind::Readlink;
    if (record.kind != ObservationKind::Exists &&
        record.kind != ObservationKind::FileKind && !link)
      return false;
    ObservationRecord current;
    if (!record.Refresh(&current) || current.fields != record.fields)
      return false;
    // Refresh generated these fields from ordinary system calls. Decode
    // only its canonical, bounded values, never untrusted numeric text.
    const auto& fields = current.fields;
    const int error = atoi(fields[3].c_str());
    if (link && fields[4].size() >= PATH_MAX)
      return false;
    const int answer = error ? -error : link ? 1 : atoi(fields[2].c_str());
    return answer &&
           staged.Add(fields[0], record.kind, answer,
                      link ? std::string_view(fields[4]) : std::string_view(),
                      &state);
  };

  // Do not trust claimed block sizes or recursive depth from persisted input.
  std::vector<std::pair<const ObservationBlock*, size_t>> stack{{&expected, 0}};
  size_t visited = 0;
  while (!stack.empty()) {
    auto& frame = stack.back();
    if (frame.second == frame.first->items.size()) {
      stack.pop_back();
      continue;
    }
    const auto& item = frame.first->items[frame.second++];
    if (++visited > ObservationBlock::kRecordLimit)
      return false;
    if (item.child) {
      if (stack.size() >= ObservationBlock::kDepthLimit)
        return false;
      stack.emplace_back(item.child.get(), 0);
    } else if (!stage(item.record)) {
      return false;
    }
  }
  if (staged.paths.empty() || FilesystemEffectsActive() ||
      capture_epoch != FilesystemObservationEpoch())
    return false;
  try {
    state.paths.merge(staged.paths);
    for (auto& entry : staged.paths)
      state.paths.at(entry.first) = std::move(entry.second);
    state.relative = std::move(staged.relative);
    state.absolute = std::move(staged.absolute);
    state.count = staged.count;
    state.bytes = staged.bytes;
  } catch (...) {
    state.Refuse();
    throw;
  }
  return true;
}

bool ImplicitLinkSourceExists(const std::string& path) {
  auto& state = SessionService<VpathRegenState>();
  const uint64_t token = ActiveFileObservationToken();
  if (token && state.complete && token != state.skip_link_scan_token &&
      path.find('\0') == path.npos) {
    const auto slash = path.rfind('/');
    // A few sources can feed thousands of outputs in the same directory.
    // Allow four full suffix searches before paying for a directory scan.
    constexpr size_t kLiteralLimit = 4 * (1 + std::size(kOtherLinkSuffixes));
    if (state.literal_link_probes < kLiteralLimit && slash == path.npos &&
        path.find_first_of("?*[\\(") == path.npos) {
      ++state.literal_link_probes;
      const bool found = Exists(path);
      if (!g_flags.generate_ninja)
        return found;
      if (!found && errno == ENOENT)
        state.literal_link_misses.push_back(path);
      else
        RecordVpathExists(path, found, found ? 0 : errno);
      return found;
    }
    const std::string parent =
        slash == path.npos ? "." : path.substr(0, slash + 1);
    auto& directories = state.link_directories;
    auto it = directories.find(parent);
    if (it == directories.end() &&
        !state.unreadable_link_directories.count(parent)) {
      LinkDirectory directory;
      const bool scanned = directory.Read(parent);
      const size_t charge =
          (scanned ? directory.bytes : 0) + 2 * parent.size() + 192;
      if (state.count < kVpathProofCountLimit &&
          charge <= kVpathProofByteLimit - state.bytes) {
        ++state.count;
        state.bytes += charge;
        if (scanned) {
          directory.token = token;
          it = directories.emplace(parent, std::move(directory)).first;
        } else {
          // A missing output directory must not disable batching in the
          // source tree. Only exact probes are published for this path.
          state.unreadable_link_directories.insert(parent);
        }
      } else {
        state.skip_link_scan_token = token;
      }
    }
    if (it != directories.end() && it->second.token == token &&
        !it->second.names.count(std::string_view(path).substr(slash + 1))) {
      // Direct cache reuse checks individual negative observations. Ninja
      // instead revalidates this directory as part of the generation.
      if (g_flags.generate_ninja ||
          ScopedFileObservations::RecordMissing(path, token))
        return false;
    }
  }
  const bool found = Exists(path);
  RecordVpathExists(path, found, found ? 0 : errno);
  return found;
}

bool PublishVpathRegenProof() {
  auto& state = SessionService<VpathRegenState>();
  if (!state.literal_link_misses.empty()) {
    // Ordinary literal globs are checked directly from the stamp. Imports
    // and shell effects need the stronger post-effect proof. A name that
    // appeared since selection must never certify a missing candidate.
    auto misses = std::move(state.literal_link_misses);
    const auto directory = state.link_directories.find(".");
    if (directory != state.link_directories.end()) {
      // The validated directory covers the initial misses too. Keep exact
      // checks for entries that might have been dangling symbolic links.
      for (const auto& path : misses) {
        if (directory->second.names.count(path))
          RecordVpathExists(path, false, ENOENT);
        if (!state.complete)
          break;
      }
    } else if (!g_flags.ignore_dirty_pattern &&
               GetShellCommandResults().empty() &&
               ImportValidationPlans().empty()) {
      for (const auto& path : misses)
        if (!Glob(path).empty())
          state.Refuse();
    } else {
      for (const auto& path : misses)
        RecordVpathExists(path, false, ENOENT);
    }
  }
  if (state.complete) {
    if (state.paths.empty() && state.link_directories.empty())
      return true;
    const std::string proof = EncodeVpathProof(state);
    const std::string path = VpathRegenProofPath();
    if (ValidateVpathRegenProof(proof) && WriteGraphCache(path, proof)) {
      MakefileCacheManager::Get().AddGeneratedGraphDep(path);
      RecordStatCounter("regen.vpath_proof_publications");
      return true;
    }
  }
  MakefileCacheManager::Get().RequireEvaluation();
  RecordStatCounter("regen.vpath_proof_refusals");
  return false;
}

bool NeedsRegen(double start_time, const std::string& orig_args) {
  GenerationReader generation;
  if (!generation.valid()) {
    // Preserve diagnostics for legacy paths while requiring one-time migration.
    StampChecker().NeedsRegen(start_time, orig_args);
    return true;
  }
  return StampChecker().NeedsRegen(start_time, orig_args);
}

std::unique_ptr<GenerationReader> ReuseSimpleStamp(
    double start_time,
    const std::string& orig_args) {
  auto generation = std::make_unique<GenerationReader>();
  if (!generation->valid() ||
      StampChecker().NeedsRegen(start_time, orig_args, true))
    return nullptr;
  return generation;
}
