// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "graph_import.h"

#include <dirent.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>
#include <unordered_map>

#include "command.h"
#include "expr.h"
#include "file.h"
#include "file_cache.h"
#include "fileutil.h"
#include "flags.h"
#include "graph_optimization.h"
#include "import_observer.h"
#include "log.h"
#include "session.h"
#include "stats.h"
#include "stmt.h"
#include "strutil.h"

namespace {
bool ReadDependencyRecord(const std::string& path, std::string* contents) {
  const int descriptor = HANDLE_EINTR(
      open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
  if (descriptor < 0)
    return false;
  struct stat before, after;
  bool valid = fstat(descriptor, &before) == 0 && S_ISREG(before.st_mode) &&
               before.st_size >= 0 && before.st_size <= 256 * 1024 * 1024;
  if (valid) {
    contents->resize(static_cast<size_t>(before.st_size));
    size_t position = 0;
    while (position < contents->size()) {
      const ssize_t count =
          HANDLE_EINTR(read(descriptor, contents->data() + position,
                            contents->size() - position));
      if (count <= 0) {
        valid = false;
        break;
      }
      position += static_cast<size_t>(count);
    }
    valid &= fstat(descriptor, &after) == 0 &&
             GetFileIdentityFromStat(before) == GetFileIdentityFromStat(after);
  }
  valid &= close(descriptor) == 0;
  return valid && contents->find('\0') == std::string::npos;
}

struct ImportValidationState {
  std::vector<std::string> plans;
};
bool IgnoredBuildEntry(std::string_view name) {
  return name == "." || name == ".." || name == ".git" || name == ".openmktr" ||
         name == ".imports" || HasPrefix(name, ".omktr-") ||
         HasPrefix(name, ".tmp_");
}
struct BuildScan {
  const std::string& root;
  const std::string& source;
  std::vector<std::string>& pending;
  std::vector<std::string> records;
};

bool BuildMembership(const std::string& directory,
                     std::string* membership,
                     BuildScan* scan = nullptr) {
  DIR* handle = opendir(directory.c_str());
  if (!handle)
    return false;
  std::vector<std::string> entries;
  bool valid = true;
  // Derive traversal and membership from the same directory entries. During
  // validation we only need membership, not the dependency records.
  for (;;) {
    errno = 0;
    const dirent* entry = readdir(handle);
    if (!entry) {
      valid &= errno == 0;
      break;
    }
    const std::string name(entry->d_name);
    if (IgnoredBuildEntry(name))
      continue;
    const std::string path = directory + "/" + name;
    struct stat metadata;
    if (lstat(path.c_str(), &metadata) != 0) {
      valid = false;
      continue;
    }
    const bool object = HasSuffix(name, ".o");
    const bool record = HasSuffix(name, ".cmd");
    if (S_ISDIR(metadata.st_mode) || object || record)
      entries.push_back(std::to_string(metadata.st_mode & S_IFMT) + ":" + name);
    if (S_ISDIR(metadata.st_mode)) {
      if (scan)
        scan->pending.push_back(path);
    } else if (S_ISREG(metadata.st_mode)) {
      if (scan && object &&
          access((directory + "/." + name + ".cmd").c_str(), R_OK) != 0)
        valid = false;
      if (scan && record)
        scan->records.push_back(path);
    } else {
      if (scan && (object || record))
        valid = false;
      if (!S_ISLNK(metadata.st_mode))
        continue;
      struct stat target;
      if (stat(path.c_str(), &target) == 0 && S_ISDIR(target.st_mode)) {
        char resolved[4096];
        if (!realpath(path.c_str(), resolved)) {
          valid = false;
          continue;
        }
        // Only Kbuild's source alias is allowed to leave the object tree.
        if (scan && (scan->source != resolved || scan->source == scan->root ||
                     name != "source"))
          valid = false;
        entries.push_back("alias:" + name + ":" + resolved + ":" +
                          std::to_string(target.st_dev) + ":" +
                          std::to_string(target.st_ino));
      }
    }
  }
  closedir(handle);
  std::sort(entries.begin(), entries.end());
  membership->clear();
  for (const auto& entry : entries)
    AppendGraphString(entry, membership);
  return valid;
}
bool ValidateBuildTree(std::string_view view, bool indexed_owners) {
  COLLECT_STATS("Kbuild tree validation");
  std::unordered_set<std::string> owners;
  if (indexed_owners) {
    std::string encoded;
    if (!ConsumeGraphString(&view, &encoded))
      return false;
    std::string_view paths(encoded);
    while (!paths.empty()) {
      std::string path;
      if (!ConsumeGraphString(&paths, &path))
        return false;
      owners.insert(std::move(path));
    }
  }
  std::vector<std::string> paths, identities, memberships;
  while (!view.empty()) {
    std::string path, identity, membership;
    if (!ConsumeGraphString(&view, &path) ||
        !ConsumeGraphString(&view, &identity) ||
        !ConsumeGraphString(&view, &membership))
      return false;
    paths.push_back(std::move(path));
    identities.push_back(std::move(identity));
    memberships.push_back(std::move(membership));
  }
  const auto metadata = StatFiles(paths);
  for (size_t i = 0; i < paths.size(); ++i) {
    if (metadata[i].error || !S_ISDIR(metadata[i].metadata.st_mode))
      return false;
    if (metadata[i].Identity() == identities[i])
      continue;
    std::string current;
    if (!BuildMembership(paths[i], &current))
      return false;
    if (current == memberships[i])
      continue;
    auto entries = [](std::string_view data, std::set<std::string>* output) {
      while (!data.empty()) {
        std::string entry;
        if (!ConsumeGraphString(&data, &entry))
          return false;
        output->insert(std::move(entry));
      }
      return true;
    };
    std::set<std::string> previous, observed;
    if (!entries(memberships[i], &previous) || !entries(current, &observed))
      return false;
    const std::string regular = std::to_string(S_IFREG) + ":";
    auto known_object = [&](const std::string& entry) {
      return HasPrefix(entry, regular) && HasSuffix(entry, ".o") &&
             owners.count(paths[i] + "/" + entry.substr(regular.size()));
    };
    // Removing or restoring an indexed ordinary object changes execution,
    // not ownership. Ninja still checks the output, fixdep records remain
    // validated inputs, and frontend filesystem queries have their own proof.
    // Unknown owners, dependency records and file-type changes stay dirty.
    for (const std::string& entry : previous)
      if (!observed.count(entry) && !known_object(entry))
        return false;
    for (const std::string& entry : observed)
      if (!previous.count(entry) && !known_object(entry))
        return false;
  }
  return true;
}
bool ResolveFileReadExpansions(std::string* value) {
  const std::string prefix = GetExecutablePath() + " --file-read ";
  size_t position = 0;
  while ((position = value->find("$(", position)) != std::string::npos) {
    const size_t end = value->find(')', position + 2);
    if (end == std::string::npos)
      break;
    const std::string_view expression(value->data() + position + 2,
                                      end - position - 2);
    if (!HasPrefix(expression, prefix)) {
      position = end + 1;
      continue;
    }
    const std::string_view path = expression.substr(prefix.size());
    if (path.empty() ||
        path.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTU"
                               "VWXYZ0123456789_./-") != std::string_view::npos)
      return false;
    std::ifstream input(std::string(path), std::ios::binary);
    if (!input)
      return false;
    std::string contents((std::istreambuf_iterator<char>(input)),
                         std::istreambuf_iterator<char>());
    if (!contents.empty() && contents.back() == '\n')
      contents.pop_back();
    value->replace(position, end - position + 1, contents);
    position += contents.size();
  }
  // Other dollar expressions and backticks are literal Make variable values
  // carried to the child. Only Openmktr's deferred file-read wrapper needs to
  // be resolved while importing the graph.
  return true;
}

bool StaticExpansion(std::string_view source) {
  for (size_t i = 0; i < source.size(); ++i) {
    if (source[i] != '$' || ++i == source.size())
      continue;
    if (source[i] != '(' && source[i] != '{')
      continue;
    const char closer = source[i] == '(' ? ')' : '}';
    const size_t end = source.find(closer, i + 1);
    if (end == std::string_view::npos)
      return false;
    std::string_view name = source.substr(i + 1, end - i - 1);
    if (name.empty() || name == "MAKE" || name == ".VARIABLES" ||
        name == ".KATI_SYMBOLS" || name == ".SHELLSTATUS" ||
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTU"
                               "VWXYZ0123456789_.-@%<^+?|") !=
            std::string_view::npos)
      return false;
    i = end;
  }
  return true;
}

bool Inspect(const std::string& name,
             std::set<std::string>* seen,
             std::set<std::string>* outputs) {
  if (seen->size() >= 1000 || !seen->insert(name).second)
    return false;
  const Makefile& file = MakefileCacheManager::Get().ReadMakefile(name);
  if (!file.Exists())
    return false;
  for (const Stmt* statement : file.stmts()) {
    if (const auto* assignment = dynamic_cast<const AssignStmt*>(statement)) {
      if (!assignment->lhs->IsLiteral() ||
          !StaticExpansion(assignment->orig_rhs))
        return false;
      const std::string_view lhs = assignment->lhs->GetLiteralValueUnsafe();
      if (lhs == "MAKE" || lhs == "MAKEFLAGS" || lhs == "MAKEOVERRIDES" ||
          lhs == "VPATH" || lhs == "SHELL" || lhs == ".SHELLFLAGS")
        return false;
    } else if (const auto* rule = dynamic_cast<const RuleStmt*>(statement)) {
      if (!rule->lhs->IsLiteral() || rule->rhs != nullptr ||
          rule->sep != RuleStmt::SEP_NULL)
        return false;
      std::string_view lhs = rule->lhs->GetLiteralValueUnsafe();
      if (lhs.find_first_of("%*?[\\=$") != std::string_view::npos ||
          lhs.find("::") != std::string_view::npos)
        return false;
      const size_t colon = lhs.find(':');
      if (colon == std::string_view::npos)
        return false;
      for (auto output : WordScanner(lhs.substr(0, colon))) {
        if (output == ".NOTPARALLEL" || output == ".WAIT" ||
            output == ".ONESHELL" || output == ".EXPORT_ALL_VARIABLES")
          return false;
        std::string absolute;
        AbsPath(output, &absolute);
        outputs->insert(absolute);
      }
    } else if (const auto* recipe =
                   dynamic_cast<const CommandStmt*>(statement)) {
      if (!StaticExpansion(recipe->orig))
        return false;
    } else if (const auto* include =
                   dynamic_cast<const IncludeStmt*>(statement)) {
      if (!include->expr->IsLiteral())
        return false;
      for (auto input : WordScanner(include->expr->GetLiteralValueUnsafe())) {
        if (!Inspect(std::string(input), seen, outputs))
          return false;
      }
    } else if (const auto* exported =
                   dynamic_cast<const ExportStmt*>(statement)) {
      if (!exported->expr->IsLiteral())
        return false;
    } else {
      return false;
    }
  }
  return true;
}
}  // namespace

const std::vector<std::string>& ImportValidationPlans() {
  return SessionService<ImportValidationState>().plans;
}

void AddImportValidationPlan(const std::string& path) {
  auto& plans = SessionService<ImportValidationState>().plans;
  if (std::find(plans.begin(), plans.end(), path) == plans.end())
    plans.push_back(path);
}

void KbuildDependencyIndex::Read(const std::string& directory,
                                 const std::string& source_directory) {
  COLLECT_STATS("Kbuild index read");
  objects.clear();
  covered_inputs.clear();
  directories.clear();
  complete = true;
  char resolved_source[4096];
  const std::string source = realpath(source_directory.c_str(), resolved_source)
                                 ? resolved_source
                                 : "";
  std::unordered_map<std::string, Symbol> normalized_inputs;
  std::vector<std::string> pending{directory};
  while (!pending.empty()) {
    std::string parent = std::move(pending.back());
    pending.pop_back();
    BuildScan scan{directory, source, pending, {}};
    auto& proof = directories[parent];
    proof.first = GetFileIdentity(parent);
    complete &= BuildMembership(parent, &proof.second, &scan);
    for (const auto& path : scan.records) {
      std::string contents;
      if (!ReadDependencyRecord(path, &contents)) {
        complete = false;
        continue;
      }
      std::string_view remaining(contents);
      std::string logical;
      bool compiler_output = false;
      bool has_source = false;
      while (!remaining.empty()) {
        const size_t newline = remaining.find('\n');
        std::string_view line = remaining.substr(0, newline);
        remaining.remove_prefix(
            newline == std::string_view::npos ? remaining.size() : newline + 1);
        const bool continued = !line.empty() && line.back() == '\\';
        if (continued)
          line.remove_suffix(1);
        if (logical.empty() && !continued && !HasPrefix(line, "source_") &&
            !HasPrefix(line, "deps_") && !HasPrefix(line, "savedcmd_"))
          continue;
        logical += line;
        if (continued) {
          logical += ' ';
          continue;
        }
        const bool source = HasPrefix(logical, "source_");
        const bool dependencies = HasPrefix(logical, "deps_");
        compiler_output |= HasPrefix(logical, "savedcmd_") &&
                           logical.find(" -c ") != std::string::npos;
        has_source |= source;
        if (source || dependencies) {
          const size_t equal = logical.find(":=");
          if (equal == std::string::npos) {
            complete = false;
          } else {
            std::string target =
                logical.substr(source ? 7 : 5, equal - (source ? 7 : 5));
            while (!target.empty() &&
                   isspace(static_cast<unsigned char>(target.back())))
              target.pop_back();
            if (target.empty() ||
                target.find_first_of("$\\ \t") != std::string::npos) {
              complete = false;
            } else {
              if (target.front() != '/')
                target = directory + "/" + target;
              NormalizePath(&target);
              auto& inputs = objects[target];
              inputs.push_back(Intern(path));
              const std::string_view raw(logical.data() + equal + 2,
                                         logical.size() - equal - 2);
              std::string values;
              values.reserve(raw.size());
              size_t cursor = 0;
              while (cursor < raw.size()) {
                const size_t position = raw.find("$(wildcard ", cursor);
                const size_t end = position == std::string_view::npos
                                       ? std::string_view::npos
                                       : raw.find(')', position + 11);
                if (end == std::string_view::npos) {
                  values.append(raw.substr(cursor));
                  break;
                }
                values.append(raw.substr(cursor, position - cursor));
                values.append(raw.substr(position + 11, end - position - 11));
                cursor = end + 1;
              }
              if (values.find_first_of("$*?[]#") != std::string::npos) {
                complete = false;
              } else {
                std::string word;
                bool escaped = false;
                auto append = [&] {
                  if (word.empty())
                    return;
                  auto found = normalized_inputs.find(word);
                  if (found == normalized_inputs.end()) {
                    std::string absolute =
                        word.front() == '/' ? word : directory + "/" + word;
                    NormalizePath(&absolute);
                    Symbol symbol = FindSymbol(absolute);
                    if (!symbol.IsValid())
                      symbol = Intern(absolute);
                    found = normalized_inputs.emplace(word, symbol).first;
                  }
                  inputs.push_back(found->second);
                  word.clear();
                };
                for (char c : values) {
                  if (escaped) {
                    word += c;
                    escaped = false;
                  } else if (c == '\\') {
                    escaped = true;
                  } else if (isspace(static_cast<unsigned char>(c))) {
                    append();
                  } else {
                    word += c;
                  }
                }
                if (escaped)
                  complete = false;
                append();
              }
            }
          }
        }
        logical.clear();
      }
      if (!logical.empty())
        complete = false;
      if (compiler_output && !has_source)
        complete = false;
    }
  }
  complete &= !objects.empty();
  for (auto& object : objects) {
    auto& inputs = object.second;
    std::sort(inputs.begin(), inputs.end());
    inputs.erase(std::unique(inputs.begin(), inputs.end()), inputs.end());
    covered_inputs.insert(inputs.begin(), inputs.end());
  }
}

std::string KbuildDependencyIndex::TreeProof() const {
  std::string bytes;
  AppendGraphString("kbuild-tree-v2", &bytes);
  std::string owners;
  if (complete)
    for (const auto& object : objects)
      if (HasSuffix(object.first, ".o"))
        AppendGraphString(object.first, &owners);
  AppendGraphString(owners, &bytes);
  for (const auto& directory : directories) {
    AppendGraphString(directory.first, &bytes);
    AppendGraphString(directory.second.first, &bytes);
    AppendGraphString(directory.second.second, &bytes);
  }
  return bytes;
}

bool KbuildDependencyIndex::Covers(const std::string& input) const {
  const Symbol symbol = FindSymbol(input);
  return complete && symbol.IsValid() && covered_inputs.count(symbol) != 0;
}

std::vector<std::string> KbuildDependencyIndex::Inputs(
    const std::string& directory) const {
  std::unordered_set<Symbol> inputs;
  const std::string prefix = directory + "/";
  for (auto object = objects.lower_bound(prefix);
       object != objects.end() && HasPrefix(object->first, prefix); ++object)
    inputs.insert(object->second.begin(), object->second.end());
  std::vector<std::string> paths;
  paths.reserve(inputs.size());
  for (Symbol input : inputs)
    paths.push_back(input.str());
  std::sort(paths.begin(), paths.end());
  return paths;
}

std::string KbuildDependencyIndex::Encode() const {
  COLLECT_STATS("Kbuild index encode");
  // Kernel objects share thousands of headers. Store each path once instead
  // of repeating its full absolute spelling for every owner.
  std::unordered_map<Symbol, uint32_t> ids;
  std::string dictionary, owners;
  std::vector<Symbol> paths(covered_inputs.begin(), covered_inputs.end());
  std::sort(paths.begin(), paths.end(),
            [](Symbol left, Symbol right) { return left.str() < right.str(); });
  for (Symbol path : paths) {
    ids.emplace(path, ids.size());
    AppendGraphString(path.str(), &dictionary);
  }
  for (const auto& object : objects) {
    AppendGraphString(object.first, &owners);
    std::string inputs;
    std::vector<uint32_t> references;
    references.reserve(object.second.size());
    for (Symbol input : object.second)
      references.push_back(ids.at(input));
    std::sort(references.begin(), references.end());
    for (uint32_t id : references) {
      for (unsigned shift = 0; shift < 32; shift += 8)
        inputs += static_cast<char>(id >> shift);
    }
    AppendGraphString(inputs, &owners);
  }
  std::string bytes;
  AppendGraphString("kbuild-dependencies-v2", &bytes);
  AppendGraphString(complete ? "1" : "0", &bytes);
  AppendGraphString(dictionary, &bytes);
  bytes += owners;
  return bytes;
}

bool KbuildDependencyIndex::Decode(std::string_view bytes,
                                   const std::string& directory) {
  COLLECT_STATS("Kbuild index decode");
  objects.clear();
  covered_inputs.clear();
  complete = false;
  std::string version, coverage;
  if (!ConsumeGraphString(&bytes, &version) ||
      (version != "kbuild-dependencies-v1" &&
       version != "kbuild-dependencies-v2") ||
      !ConsumeGraphString(&bytes, &coverage) ||
      (coverage != "1" && coverage != "0"))
    return false;
  // Views remain inside the caller-owned immutable payload for this call.
  // A child interns only paths referenced by its scope, rather than copying
  // every owner's reference list and materializing the whole kernel index.
  std::vector<std::string_view> dictionary;
  const bool indexed = version == "kbuild-dependencies-v2";
  if (indexed) {
    std::string_view encoded;
    if (!ConsumeGraphStringView(&bytes, &encoded))
      return false;
    std::string_view paths(encoded);
    while (!paths.empty()) {
      std::string_view path;
      if (!ConsumeGraphStringView(&paths, &path))
        return false;
      dictionary.push_back(path);
    }
  }
  const bool sorted_dictionary =
      std::is_sorted(dictionary.begin(), dictionary.end());
  std::vector<Symbol> symbols(dictionary.size());
  const std::string prefix = directory + "/";
  while (!bytes.empty()) {
    std::string_view object, encoded;
    if (!ConsumeGraphStringView(&bytes, &object) ||
        !ConsumeGraphStringView(&bytes, &encoded))
      return false;
    std::string_view inputs(encoded);
    const bool keep = directory.empty() || HasPrefix(object, prefix);
    std::vector<Symbol> paths;
    std::string_view previous;
    uint32_t previous_id = 0;
    bool first = true;
    while (!inputs.empty()) {
      std::string_view path;
      if (indexed) {
        if (inputs.size() < 4)
          return false;
        uint32_t id = 0;
        for (unsigned i = 0; i < 4; ++i)
          id |= static_cast<uint32_t>(static_cast<unsigned char>(inputs[i]))
                << (8 * i);
        inputs.remove_prefix(4);
        if (id >= dictionary.size())
          return false;
        const std::string_view value = dictionary[id];
        if (sorted_dictionary ? (!first && previous_id > id)
                              : (!previous.empty() && previous > value))
          return false;
        previous = value;
        previous_id = id;
        first = false;
        if (keep) {
          if (!symbols[id].IsValid())
            symbols[id] = Intern(value);
          paths.push_back(symbols[id]);
        }
        continue;
      } else if (!ConsumeGraphStringView(&inputs, &path)) {
        return false;
      }
      if (!previous.empty() && previous > path)
        return false;
      if (keep)
        paths.push_back(Intern(path));
      previous = path;
    }
    if (keep) {
      std::sort(paths.begin(), paths.end());
      covered_inputs.insert(paths.begin(), paths.end());
      objects.emplace(std::string(object), std::move(paths));
    }
  }
  complete = coverage == "1" && !objects.empty();
  return true;
}

bool ResolveImportedCommandEnvironment(Command* command) {
  for (std::string& value : command->environment) {
    const size_t equal = value.find('=');
    if (equal == std::string::npos)
      return false;
    std::string resolved = value.substr(equal + 1);
    if (!ResolveFileReadExpansions(&resolved))
      return false;
    value.resize(equal + 1);
    value += resolved;
  }
  return true;
}

static std::vector<std::string> ImportEnvironment() {
  std::vector<std::string> values;
  for (char** entry = environ; entry && *entry; ++entry)
    if (!HasPrefix(*entry, "KATI_IMPORT_"))
      values.emplace_back(*entry);
  std::sort(values.begin(), values.end());
  return values;
}

static bool ApplyImportEnvironment(const Command& command) {
  for (const auto& name : command.unset_environment)
    if (unsetenv(name.c_str()) != 0)
      return false;
  for (const auto& value : command.environment) {
    const size_t equal = value.find('=');
    if (equal == std::string::npos || equal == 0 ||
        setenv(value.substr(0, equal).c_str(), value.c_str() + equal + 1, 1))
      return false;
  }
  return true;
}

static bool DecodeList(std::string_view* record,
                       std::vector<std::string>* output) {
  std::string_view values;
  if (!ConsumeGraphStringView(record, &values))
    return false;
  while (!values.empty()) {
    if (!ConsumeGraphString(&values, &output->emplace_back()))
      return false;
  }
  return true;
}

// Only the observer may expand an effect-capable export. A separate exec
// provides the same clean evaluator/flags state as a real deferred recipe.
// The strict recursive argv must remain identical to the inspected display.
static bool MaterializeImportEnvironment(Command* command,
                                         const std::vector<std::string>& argv,
                                         const std::string& directory) {
  if (command->runtime_sidecar.empty())
    return true;
  if (!ImportObservationActive())
    return false;
  std::string output = directory + "/environment.XXXXXX";
  const int descriptor = mkstemp(output.data());
  if (descriptor < 0)
    return false;
  close(descriptor);
  const pid_t child = fork();
  if (child == 0) {
    execl(GetExecutablePath().c_str(), GetExecutablePath().c_str(),
          "--internal-expand-import-environment",
          command->runtime_sidecar.c_str(), output.c_str(), nullptr);
    _exit(3);
  }
  int status = 0;
  const bool success = child > 0 &&
                       HANDLE_EINTR(waitpid(child, &status, 0)) == child &&
                       WIFEXITED(status) && WEXITSTATUS(status) == 0;
  std::string bytes;
  const bool read = success && ReadGraphCache(output, &bytes);
  unlink(output.c_str());
  if (!read)
    return false;
  std::string_view record(bytes);
  std::string version, display;
  if (!ConsumeGraphString(&record, &version) ||
      version != "runtime-import-environment-v1" ||
      !ConsumeGraphString(&record, &display))
    return false;
  Command expanded(command->output);
  expanded.echo = false;
  expanded.display_cmd = std::move(display);
  std::vector<std::string> expanded_argv;
  if (!ParseImportCommand(expanded, &expanded_argv) || expanded_argv != argv)
    return false;
  command->environment.clear();
  command->unset_environment.clear();
  return DecodeList(&record, &command->environment) &&
         DecodeList(&record, &command->unset_environment) && record.empty();
}

bool StaticImportSources(std::vector<std::string>* files) {
  // Environment and argv definitions can hide effects behind a plain $(VAR).
  // Require their expansions to obey the same preflight as source definitions.
  for (char** p = environ; p && *p; ++p)
    if (!StaticExpansion(*p))
      return false;
  if (getenv("MAKEFILES"))
    return false;
  for (auto value : g_flags.cl_vars)
    if (!StaticExpansion(value))
      return false;
  std::set<std::string> seen, outputs;
  for (const char* name : g_flags.makefiles)
    if (std::strcmp(name, "-") == 0 || !Inspect(name, &seen, &outputs))
      return false;
  for (const auto& source : seen) {
    std::string absolute;
    AbsPath(source, &absolute);
    if (outputs.count(absolute))
      return false;
  }
  files->assign(seen.begin(), seen.end());
  return true;
}

bool ParseImportCommand(const Command& command,
                        std::vector<std::string>* argv) {
  if (command.echo || command.ignore_error ||
      (!command.shell.empty() && command.shell != "/bin/sh") ||
      (!command.shellflag.empty() && command.shellflag != "-c"))
    return false;
  // Environment entries are passed directly to the child with setenv; shell
  // metacharacters in their values remain literal and need no quoting here.
  std::string word;
  char quote = 0;
  bool started = false;
  for (size_t i = 0; i < command.display_cmd.size(); ++i) {
    const char c = command.display_cmd[i];
    // The shell removes this pair outside single quotes, joining adjacent
    // word fragments. Following indentation remains significant, especially
    // within double quotes. Other shell escapes retain ordinary recursion.
    if (c == '\\' && quote != '\'' && i + 1 < command.display_cmd.size() &&
        command.display_cmd[i + 1] == '\n') {
      ++i;
      continue;
    }
    if (c == '\n' || c == '\r')
      return false;
    if (quote) {
      if (c == quote)
        quote = 0;
      else {
        if (quote == '"' && (c == '$' || c == '`' || c == '\\'))
          return false;
        word += c;
      }
    } else if (c == '\'' || c == '"') {
      quote = c;
      started = true;
    } else if (c == ' ' || c == '\t') {
      if (started) {
        argv->push_back(std::move(word));
        word.clear();
        started = false;
      }
    } else {
      if (std::string_view(";|&<>$`\\\n\r*?[](){}").find(c) !=
          std::string_view::npos)
        return false;
      word += c;
      started = true;
    }
  }
  if (quote)
    return false;
  if (started)
    argv->push_back(std::move(word));
  if (argv->empty() || argv->front() != GetExecutablePath())
    return false;
  // Import changes execution ownership; query/touch/dry-run and arbitrary
  // frontend options must keep the original recursive execution boundary.
  for (size_t i = 1; i < argv->size(); ++i) {
    const std::string& arg = (*argv)[i];
    if (arg == "-C" || arg == "-f") {
      if (++i == argv->size())
        return false;
    } else if (arg == "--no-print-directory") {
      // Recursive Kbuild commands commonly add this output-only flag. It has
      // no effect on graph semantics and can be preserved during discovery.
    } else if (!arg.empty() && arg.front() == '-') {
      return false;
    }
  }
  return true;
}

namespace {
std::string FanoutPath() {
  return std::string(g_flags.ninja_dir) + "/.kati_import" +
         (g_flags.ninja_suffix ? g_flags.ninja_suffix : "");
}
}  // namespace

// Cold builds retain ordinary recipes. Only the readiness hint is a stamp
// input, so counting successful launches never forces a regeneration itself.
// The hint may authorize discovery, never acceptance of a child graph.
bool WarmRecursiveFanout(std::string_view generation, std::string_view key) {
  const std::string path = FanoutPath();
  const std::string ready = path + ".ready";
  std::string previous;
  if (ReadGraphCache(ready, &previous, nullptr, nullptr, 64) && previous == key)
    return true;
  if (WriteGraphCache(path + ".count",
                      std::string(generation) + ":0:" + std::string(key)))
    MakefileCacheManager::Get().AddExtraFileDep(ready);
  return false;
}

// Called under the native build lock. A failed publication or a different
// graph in this directory cannot advance a stale generation's counter.
void RecordRecursiveBuild(std::string_view generation) {
  const std::string path = FanoutPath();
  const std::string counter = path + ".count";
  std::string record;
  if (!ReadGraphCache(counter, &record, nullptr, nullptr, 128) ||
      !HasPrefix(record, generation) || record.size() <= generation.size() + 3)
    return;
  const size_t offset = generation.size();
  char& count = record[offset + 1];
  if (record[offset] != ':' || record[offset + 2] != ':' || count < '0' ||
      count > '2')
    return;
  if (++count == '3') {
    WriteGraphCache(path + ".ready", record.substr(offset + 3));
  } else {
    WriteGraphCache(counter, record);
  }
}

// Keep diagnostics private until the child finishes. A noisy discovery
// falls back to ordinary recursion, which emits diagnostics exactly once.
static pid_t ForkImport(std::string temporary, int* diagnostics, int failure) {
  *diagnostics = mkstemp(temporary.data());
  if (*diagnostics < 0)
    return -1;
  unlink(temporary.c_str());
  // Concurrent discovery children must not inherit other diagnostic files.
  if (fcntl(*diagnostics, F_SETFD, FD_CLOEXEC) < 0) {
    close(*diagnostics);
    return -1;
  }
  const pid_t child = fork();
  if (child < 0) {
    close(*diagnostics);
  } else if (!child) {
    if (dup2(*diagnostics, STDOUT_FILENO) < 0 ||
        dup2(*diagnostics, STDERR_FILENO) < 0)
      _exit(failure);
    if (*diagnostics > STDERR_FILENO)
      close(*diagnostics);
  }
  return child;
}

static void ExecImport(std::vector<std::string>& arguments) {
  std::vector<char*> pointers;
  for (auto& arg : arguments)
    pointers.push_back(arg.data());
  pointers.push_back(nullptr);
  execv(pointers[0], pointers.data());
}

static int FinishImport(pid_t child,
                        int diagnostics,
                        const std::string& directory,
                        bool observed,
                        bool validation) {
  int status = 0;
  const bool waited =
      observed || HANDLE_EINTR(waitpid(child, &status, 0)) == child;
  const int result = observed ? ObserveImport(child, directory)
                     : waited && WIFEXITED(status) ? WEXITSTATUS(status)
                     : validation                  ? 3
                                                   : -1;
  struct stat st;
  const bool quiet = fstat(diagnostics, &st) == 0 && st.st_size == 0;
  if (!validation)
    LOG_STAT("import discovery: observed=%d status=%d quiet=%d", observed,
             result, quiet);
  if (!quiet || (validation && result != 0)) {
    char message[512];
    const ssize_t size = pread(diagnostics, message, sizeof(message) - 1, 0);
    if (size > 0) {
      message[size] = 0;
      if (validation) {
        LOG_STAT("import validation diagnostic (%d): %s", result, message);
        if (getenv("KATI_IMPORT_VALIDATE_ONLY"))
          fprintf(stderr, "nested import validation (%d): %s\n", result,
                  message);
      } else {
        LOG_STAT("import discovery diagnostic: %s", message);
      }
    } else if (validation) {
      LOG_STAT("import validation failed without diagnostics (%d)", result);
    }
  }
  close(diagnostics);
  return !waited ? -1 : quiet ? result : 3;
}

static int GenerateImportedGraphAttempt(
    const Command& command,
    const std::vector<std::string>& argv,
    const std::string& directory,
    const std::string& gate,
    bool observed,
    bool allow_dynamic,
    StaticImportBatch::Child* pending = nullptr) {
  COLLECT_STATS("recursive import discovery");
  int diagnostics;
  const pid_t child =
      ForkImport(directory + "/discovery.XXXXXX", &diagnostics, 126);
  if (child < 0)
    return -1;
  if (child == 0) {
    if (allow_dynamic)
      unsetenv("KATI_IMPORT_STATIC_ONLY");
    else
      setenv("KATI_IMPORT_STATIC_ONLY", "1", 1);
    if (observed) {
      setenv("KATI_IMPORT_OBSERVED", std::to_string(getppid()).c_str(), 1);
    }
    const bool runtime_environment = !command.runtime_sidecar.empty();
    std::vector<std::string> base_environment;
    if (runtime_environment)
      base_environment = ImportEnvironment();
    if (observed && runtime_environment && !BeginImportObservation())
      _exit(3);
    Command materialized = command;
    if (!MaterializeImportEnvironment(&materialized, argv, directory) ||
        !ApplyImportEnvironment(materialized))
      _exit(3);
    setenv("MAKELEVEL", std::to_string(g_flags.make_level + 1).c_str(), 1);
    std::vector<std::string> arguments = argv;
    arguments.push_back("--ninja");
    arguments.push_back("--regen");
    // Adaptive import replaces ordinary Direct submakes. Preserve their
    // timestamp semantics on transition so enabling the optimization does
    // not rerun every child recipe. Forced imports follow the caller's mode.
    if (g_flags.adopt_current || g_flags.AdaptiveRecursiveImport())
      arguments.push_back("--adopt-current");
    for (const auto& feature : g_flags.enabled_graph_optimizations)
      arguments.push_back("--enable_graph_optimization=" + feature);
    if (g_flags.use_ninja_phony_output)
      arguments.push_back("--use_ninja_phony_output");
    for (const auto& feature : g_flags.disabled_graph_optimizations)
      arguments.push_back("--disable_graph_optimization=" + feature);
    arguments.push_back("--internal-import-root=" + directory);
    arguments.push_back("--internal-import-gate=" + gate);
    arguments.push_back("--ninja_dir=" + directory);
    char current_directory[4096];
    if (!getcwd(current_directory, sizeof(current_directory)))
      _exit(3);
    std::string context;
    auto append_list = [&](const std::vector<std::string>& values) {
      std::string encoded;
      for (const auto& value : values)
        AppendGraphString(value, &encoded);
      AppendGraphString(encoded, &context);
    };
    AppendGraphString(runtime_environment ? "import-validation-context-v2"
                                          : "import-validation-context-v1",
                      &context);
    AppendGraphString(current_directory, &context);
    append_list(arguments);
    append_list(ImportEnvironment());
    if (runtime_environment) {
      append_list(base_environment);
      AppendGraphString(command.runtime_sidecar, &context);
      append_list(argv);
    }
    if (!WriteGraphCache(directory + "/validation-context", context))
      _exit(3);
    if (observed && !runtime_environment && !BeginImportObservation())
      _exit(3);
    ExecImport(arguments);
    _exit(127);
  }
  if (pending) {
    *pending = {child, diagnostics, directory};
    return 0;
  }
  return FinishImport(child, diagnostics, directory, observed, false);
}

StaticImportBatch::~StaticImportBatch() {
  Wait();
}

bool StaticImportBatch::Reap() {
  auto child = std::move(children_.front());
  children_.erase(children_.begin());
  return FinishImport(child.pid, child.fd, child.directory, false, false) == 0;
}

bool StaticImportBatch::Wait() {
  bool ok = true;
  while (!children_.empty())
    ok &= Reap();
  return ok;
}

bool StaticImportBatch::Launch(const Command& command,
                               const std::vector<std::string>& args,
                               const std::string& directory,
                               const std::string& gate) {
  if (ImportObservationActive() || !command.runtime_sidecar.empty())
    return false;
  if (children_.size() >= limit_ && !Reap())
    return false;
  Child child{};
  if (GenerateImportedGraphAttempt(command, args, directory, gate, false, false,
                                   &child))
    return false;
  children_.push_back(std::move(child));
  return true;
}

int GenerateImportedGraph(const Command& command,
                          const std::vector<std::string>& argv,
                          const std::string& directory,
                          const std::string& gate,
                          bool dynamic,
                          bool allow_dynamic) {
  const bool runtime_environment = !command.runtime_sidecar.empty();
  if (dynamic && !allow_dynamic && !runtime_environment)
    return 3;
  if (ImportObservationActive())
    return GenerateImportedGraphAttempt(command, argv, directory, gate, false,
                                        allow_dynamic);
  if (dynamic || runtime_environment)
    return GenerateImportedGraphAttempt(command, argv, directory, gate, true,
                                        allow_dynamic);
  const int status = GenerateImportedGraphAttempt(command, argv, directory,
                                                  gate, false, allow_dynamic);
  if (status != 3 || !g_flags.use_ninja_phony_output || !allow_dynamic)
    return status;
  return GenerateImportedGraphAttempt(command, argv, directory, gate, true,
                                      allow_dynamic);
}

bool ValidateImportedGraph(const std::string& path) {
  COLLECT_STATS("import validation");
  std::string bytes, version, directory, sidecar;
  if (!ReadGraphCache(path, &bytes))
    return false;
  std::string_view view(bytes);
  if (!ConsumeGraphString(&view, &version))
    return false;
  if (version == "kbuild-tree-v1" || version == "kbuild-tree-v2")
    return ValidateBuildTree(view, version == "kbuild-tree-v2");
  const bool runtime_environment = version == "import-validation-context-v2";
  std::vector<std::string> argv, env, base_env, recursive_argv;
  if ((version != "import-validation-context-v1" && !runtime_environment) ||
      !ConsumeGraphString(&view, &directory) || !DecodeList(&view, &argv) ||
      argv.empty() || !DecodeList(&view, &env))
    return false;
  if (runtime_environment &&
      (!DecodeList(&view, &base_env) || !ConsumeGraphString(&view, &sidecar) ||
       sidecar.empty() || !DecodeList(&view, &recursive_argv) ||
       recursive_argv.empty()))
    return false;
  if (!view.empty())
    return false;
  const std::string cache = std::string(Dirname(path));
  const bool inherited_observer = ImportObservationActive();
  const std::string observer =
      inherited_observer ? getenv("KATI_IMPORT_OBSERVED") : "";
  int diagnostics;
  const pid_t child = ForkImport(cache + "/validation.XXXXXX", &diagnostics, 3);
  if (child < 0)
    return false;
  if (!child) {
    if (chdir(directory.c_str()) != 0)
      _exit(3);
    clearenv();
    for (const auto& value : runtime_environment ? base_env : env) {
      const size_t equal = value.find('=');
      if (equal == std::string::npos)
        _exit(3);
      setenv(value.substr(0, equal).c_str(), value.c_str() + equal + 1, 1);
    }
    setenv("KATI_IMPORT_VALIDATE_ONLY", "1", 1);
    setenv("KATI_IMPORT_OBSERVED",
           inherited_observer ? observer.c_str()
                              : std::to_string(getppid()).c_str(),
           1);
    if (std::find(argv.begin(), argv.end(), "--regen") == argv.end())
      argv.push_back("--regen");
    if (!inherited_observer && !BeginImportObservation())
      _exit(3);
    if (runtime_environment) {
      Command command(Intern(""));
      command.runtime_sidecar = sidecar;
      if (!MaterializeImportEnvironment(&command, recursive_argv, cache) ||
          !ApplyImportEnvironment(command))
        _exit(3);
      // This boundary increments MAKELEVEL after expansion. The recorded
      // value belongs to this imported parent, including nested imports.
      for (const std::string& value : env)
        if (HasPrefix(value, "MAKELEVEL="))
          setenv("MAKELEVEL", value.c_str() + std::strlen("MAKELEVEL="), 1);
      if (ImportEnvironment() != env)
        _exit(3);
    }
    ExecImport(argv);
    _exit(3);
  }
  return FinishImport(child, diagnostics, cache, !inherited_observer, true) ==
         0;
}
