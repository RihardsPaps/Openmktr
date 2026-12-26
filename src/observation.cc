// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include "observation.h"
#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <clocale>
#include <cstdlib>
#include "eval.h"
#include "fact_stats.h"
#include "fileutil.h"
#include "find.h"
#include "flags.h"
#include "generation.h"
#include "graph_optimization.h"
#include "native_observation.h"
#include "stats.h"

namespace {
thread_local ObservationLog* active_log = nullptr;
// Wire names in ObservationKind order. Unknown names remain cache misses.
constexpr std::string_view kNames[] = {"file",
                                       "glob",
                                       "find",
                                       "metadata",
                                       "intern",
                                       "readlink",
                                       "selection-membership",
                                       "resolution-child",
                                       "resolution-scope",
                                       "exists",
                                       "file-kind",
                                       "provider",
                                       "selection-availability",
                                       "mapped-provider",
                                       "content",
                                       "output-receipt",
                                       "directory-membership"};
static_assert(std::size(kNames) ==
              static_cast<size_t>(ObservationKind::DirectoryMembership) + 1);
std::string_view Name(ObservationKind kind) {
  const auto index = static_cast<size_t>(kind);
  return index < std::size(kNames) ? kNames[index] : "invalid";
}
}  // namespace
size_t ObservationRecord::EncodedSize() const {
  size_t bytes = 8 + Name(kind).size();
  for (const auto& field : fields)
    bytes += 8 + field.size();
  return bytes;
}

size_t ObservationRecord::AccountedBytes() const {
  constexpr size_t limit = ObservationBlock::kByteLimit;
  size_t bytes = 32;
  for (const auto& field : fields) {
    if (bytes > limit - 32 || field.size() > limit - bytes - 32)
      return limit + 1;
    bytes += 32 + field.size();
  }
  return bytes;
}

std::string ObservationRecord::Encode() const {
  std::string bytes;
  AppendGraphString(Name(kind), &bytes);
  for (const auto& field : fields)
    AppendGraphString(field, &bytes);
  return bytes;
}
bool ObservationRecord::Decode(std::string_view bytes,
                               ObservationRecord* record) {
  if (bytes.size() > 1024 * 1024)
    return false;
  std::string_view name;
  if (!ConsumeGraphStringView(&bytes, &name))
    return false;
  const auto found = std::find(std::begin(kNames), std::end(kNames), name);
  if (found == std::end(kNames))
    return false;
  record->kind = static_cast<ObservationKind>(found - std::begin(kNames));
  record->fields.clear();
  while (!bytes.empty()) {
    std::string field;
    if (record->fields.size() >= 100000 || !ConsumeGraphString(&bytes, &field))
      return false;
    record->fields.push_back(std::move(field));
  }
  return true;
}
bool ObservationRecord::Validate(std::string* accepted,
                                 bool observe_metadata,
                                 ProjectionContexts* contexts) const {
  bool valid = false;
  switch (kind) {
    case ObservationKind::Exists:
    case ObservationKind::FileKind: {
      ObservationRecord current;
      valid = Refresh(&current, contexts) && current.fields == fields;
      if (valid && observe_metadata)
        ObservationLog::Record(current);
      break;
    }
    case ObservationKind::Provider:
      // VPATH ordering and catalogue are owned by the fresh evaluator.
      return false;
    case ObservationKind::Content:
    case ObservationKind::OutputReceipt: {
      ObservationRecord current;
      valid = Refresh(&current) && current.fields == fields;
      break;
    }
    case ObservationKind::File:
      valid = fields.size() == 2 && fields[1] != "unreadable" &&
              GetFileIdentity(fields[0]) == fields[1];
      break;
    case ObservationKind::Metadata:
      if (fields.size() == 2 && fields[1] != "unreadable") {
        struct stat metadata;
        const bool exists = observe_metadata
                                ? ObserveFile(fields[0], &metadata)
                                : stat(fields[0].c_str(), &metadata) == 0;
        if (exists)
          valid = GetFileIdentityFromStat(metadata) == fields[1];
        else
          valid =
              fields[1] == "missing" && (errno == ENOENT || errno == ENOTDIR);
      }
      break;
    case ObservationKind::Glob:
      if (!fields.empty()) {
        const auto& matches = Glob(fields[0]);
        valid = fields.size() == matches.size() + 1 &&
                std::equal(matches.begin(), matches.end(), fields.begin() + 1);
      }
      break;
    case ObservationKind::DirectoryMembership: {
      ScopedFactCensusRoute census(FactCensusRoute::kScan);
      valid = ValidDirectoryMembership(*this) &&
              VisitCurrentDirectoryMembership(
                  fields[0], fields[1], [&](const ObservationRecord& fresh) {
                    return fresh.fields == fields;
                  });
      break;
    }
    case ObservationKind::Intern:
      valid = fields.size() == 1;
      break;
    case ObservationKind::Readlink: {
      // ResolveVpath's query uses PATH_MAX bytes, including truncation. Unknown
      // errors are deliberately not reusable even when their text repeats.
      if (fields.size() != 5 || fields[1] != std::to_string(PATH_MAX))
        break;
      char bytes[PATH_MAX];
      const ssize_t size =
          observe_metadata
              ? ObserveReadlink(fields[0].c_str(), bytes, sizeof(bytes))
              : readlink(fields[0].c_str(), bytes, sizeof(bytes));
      const int error = size < 0 ? errno : 0;
      valid =
          (error == 0 || error == EINVAL || error == ENOENT ||
           error == ENOTDIR) &&
          fields[2] == std::to_string(size) &&
          fields[3] == std::to_string(error) &&
          fields[4] == (size >= 0 ? std::string(bytes, size) : std::string());
      break;
    }
    case ObservationKind::ResolutionScope:
    case ObservationKind::ResolutionChild:
    case ObservationKind::SelectionAvailability:
    case ObservationKind::MappedProvider:
      // Only the resolved query owner can adopt an ordered child occurrence.
      return false;
    case ObservationKind::SelectionMembership:
      // Only the current dependency builder can validate its rule facts.
      return false;
    case ObservationKind::NativeFind: {
      std::string expected, current, packet;
      std::unique_ptr<FindCommand> descriptor;
      if (fields.size() != 4 || !g_flags.use_find_emulator ||
          !DecodeNativeFind(fields[2], fields[3], &expected, &descriptor) ||
          !QueryNativeFind(fields[2], &packet) ||
          !DecodeNativeFind(fields[2], packet, &current, &descriptor))
        return false;
      valid = expected == current;
      if (valid && accepted) {
        auto updated = *this;
        updated.fields[3] = std::move(packet);
        *accepted = updated.Encode();
        return true;
      }
      break;
    }
  }
  if (valid && accepted)
    *accepted = Encode();
  return valid;
}

std::string ObservationResolutionContext(std::string_view path) {
  if (path.find('\0') != path.npos)
    return {};
  struct stat root, cwd;
  char directory[PATH_MAX];
  if (stat("/", &root) != 0 ||
      ((path.empty() || path[0] != '/') &&
       (!getcwd(directory, sizeof(directory)) || stat(".", &cwd) != 0)))
    return {};
  std::string context;
  AppendGraphString(std::to_string(root.st_dev), &context);
  AppendGraphString(std::to_string(root.st_ino), &context);
  if (path.empty() || path[0] != '/') {
    AppendGraphString(directory, &context);
    AppendGraphString(std::to_string(cwd.st_dev), &context);
    AppendGraphString(std::to_string(cwd.st_ino), &context);
  }
  return context;
}

namespace {
constexpr size_t kDirectoryEntries = 512;
constexpr size_t kDirectoryMatches = 16;
constexpr size_t kDirectoryPatternBytes = 255;
constexpr size_t kDirectoryMemberBytes = 255;
constexpr size_t kDirectoryScratchBytes = 64 * 1024;
constexpr std::string_view kDirectoryNameBytes =
    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-";
constexpr std::string_view kDirectoryPatternAlphabet =
    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-%*?";

bool DirectoryName(std::string_view name) {
  return !name.empty() && name != "." && name != ".." &&
         name.find_first_not_of(kDirectoryNameBytes) == name.npos;
}

struct DirectoryFactObservation {
  bool pending = FactCensusEnabled();

  ~DirectoryFactObservation() {
    if (pending)
      RecordFactObservationInContext(ObservationKind::DirectoryMembership, {},
                                     {}, false);
  }

  void Record(const ObservationRecord& record, bool checked) {
    if (pending) {
      pending = false;
      RecordFactObservation(record, checked);
    }
  }
};
}  // namespace

bool IsDirectoryMembershipPattern(std::string_view pattern) {
  const size_t slash = pattern.find('/');
  if (pattern.size() > kDirectoryPatternBytes ||
      slash == std::string_view::npos ||
      !DirectoryName(pattern.substr(0, slash)))
    return false;
  const auto basename = pattern.substr(slash + 1);
  return !basename.empty() && basename.front() != '.' &&
         basename.find_first_of("*?") != basename.npos &&
         basename.find_first_not_of(kDirectoryPatternAlphabet) == basename.npos;
}

bool DirectoryMembershipChildMatches(std::string_view pattern,
                                     std::string_view basename) {
  if (!IsDirectoryMembershipPattern(pattern) || basename.empty() ||
      basename.size() >= PATH_MAX)
    return false;
  const auto wildcard = pattern.substr(pattern.find('/') + 1);
  char pattern_bytes[kDirectoryPatternBytes + 1], name_bytes[PATH_MAX];
  wildcard.copy(pattern_bytes, wildcard.size());
  pattern_bytes[wildcard.size()] = '\0';
  basename.copy(name_bytes, basename.size());
  name_bytes[basename.size()] = '\0';
  // The scanner refuses if fnmatch cannot classify a potential member.
  return fnmatch(pattern_bytes, name_bytes, FNM_PERIOD) != FNM_NOMATCH;
}

bool ValidDirectoryMembership(const ObservationRecord& record) {
  const auto& fields = record.fields;
  if (record.kind != ObservationKind::DirectoryMembership ||
      fields.size() < 3 || fields.size() > 3 + kDirectoryMatches ||
      !IsDirectoryMembershipPattern(fields[0]) || fields[1].empty() ||
      fields[1].size() > PATH_MAX + 256 ||
      fields[2] != (fields.size() == 3 ? "no-match" : "matches"))
    return false;
  const std::string_view pattern(fields[0]);
  const auto prefix = pattern.substr(0, pattern.find('/') + 1);
  const char* wildcard = fields[0].c_str() + prefix.size();
  std::string_view previous;
  for (size_t i = 3; i < fields.size(); ++i) {
    const auto& member = fields[i];
    const auto path = std::string_view(member);
    if (path.size() > kDirectoryMemberBytes || !HasPrefix(path, prefix) ||
        !DirectoryName(path.substr(prefix.size())) || path <= previous ||
        fnmatch(wildcard, member.c_str() + prefix.size(), FNM_PERIOD) != 0)
      return false;
    previous = path;
  }
  return true;
}

bool VisitCurrentDirectoryMembership(
    std::string_view pattern,
    std::string_view expected_context,
    const std::function<bool(const ObservationRecord&)>& visit) try {
  DirectoryFactObservation observation;
  if (!visit || !IsDirectoryMembershipPattern(pattern) ||
      FilesystemEffectsActive())
    return false;
  // Restrict to the byte ordering used by ordinary glob in the C locale.
  const char* collate = std::setlocale(LC_COLLATE, nullptr);
  if (!collate || (std::string_view(collate) != "C" &&
                   std::string_view(collate) != "POSIX"))
    return false;
  // Charge before opening the directory or expanding any matching names.
  const auto scratch = GenerationDraftBudget()->Reserve(kDirectoryScratchBytes);
  if (!scratch || scratch->bytes() != kDirectoryScratchBytes)
    return false;
  const uint64_t epoch = FilesystemObservationEpoch();
  std::string context = ObservationResolutionContext(pattern);
  if (context.empty() ||
      (!expected_context.empty() && context != expected_context))
    return false;
  const size_t slash = pattern.find('/');
  const std::string directory(pattern.substr(0, slash));
  const std::string wildcard(pattern.substr(slash + 1));
  const int fd =
      open(directory.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
  if (fd < 0)
    return false;
  struct CloseDirectory {
    DIR* dir;
    ~CloseDirectory() { closedir(dir); }
  };
  DIR* stream = fdopendir(fd);
  if (!stream) {
    close(fd);
    return false;
  }
  CloseDirectory owner{stream};
  struct stat before, after, named;
  if (fstat(fd, &before) != 0 || !S_ISDIR(before.st_mode) ||
      !(before.st_mode & (S_IRUSR | S_IRGRP | S_IROTH)) ||
      !(before.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)))
    return false;
  ObservationRecord current{
      ObservationKind::DirectoryMembership,
      {std::string(pattern), std::move(context), "no-match"}};
  current.fields.reserve(3 + kDirectoryMatches);
  for (size_t entries = 0;; ++entries) {
    errno = 0;
    const dirent* entry = readdir(stream);
    if (!entry) {
      if (errno)
        return false;
      break;
    }
    if (entries == kDirectoryEntries)
      return false;
    const std::string_view name(entry->d_name);
    if (name == "." || name == "..")
      continue;
    const int match = fnmatch(wildcard.c_str(), entry->d_name, FNM_PERIOD);
    if (match == FNM_NOMATCH)
      continue;
    struct stat member;
    if (match || !DirectoryName(name) ||
        name.size() + slash + 1 > kDirectoryMemberBytes ||
        current.fields.size() == 3 + kDirectoryMatches ||
        fstatat(fd, entry->d_name, &member, AT_SYMLINK_NOFOLLOW) != 0 ||
        !S_ISREG(member.st_mode))
      return false;
    current.fields.push_back(directory + "/" + entry->d_name);
  }
  if (fstat(fd, &after) != 0 || lstat(directory.c_str(), &named) != 0)
    return false;
  const auto identity = GetFileIdentityFromStat(before);
  if (GetFileIdentityFromStat(after) != identity ||
      GetFileIdentityFromStat(named) != identity ||
      ObservationResolutionContext(pattern) != current.fields[1] ||
      epoch != FilesystemObservationEpoch() || FilesystemEffectsActive())
    return false;
  if (current.fields.size() > 3) {
    current.fields[2] = "matches";
    std::sort(current.fields.begin() + 3, current.fields.end());
  }
  const bool checked = ValidDirectoryMembership(current) && visit(current) &&
                       epoch == FilesystemObservationEpoch() &&
                       !FilesystemEffectsActive();
  observation.Record(current, checked);
  return checked;
} catch (const std::bad_alloc&) {
  return false;
}

void CaptureProjectionObservation(ObservationKind kind,
                                  const std::string& path,
                                  std::string value,
                                  int error) {
  const bool checked = !error || error == ENOENT || error == ENOTDIR;
  if (!ObservationLog::Active()) {
    RecordFactObservation(kind, path, checked);
    return;
  }
  const std::string context = ObservationResolutionContext(path);
  RecordFactObservationInContext(kind, path, context,
                                 checked && !context.empty());
  if (!checked || context.empty()) {
    ObservationLog::Invalidate();
    return;
  }
  ObservationLog::Record(
      {kind, {path, context, std::move(value), std::to_string(error)}});
}

void CaptureProviderObservation(std::string_view lexical,
                                std::string_view resolved,
                                std::string_view ordered_search) {
  if (!ObservationLog::Active())
    return;
  auto context = ObservationResolutionContext(lexical);
  if (context.empty()) {
    ObservationLog::Invalidate();
    return;
  }
  ObservationLog::Record(
      {ObservationKind::Provider,
       {std::string(lexical), std::move(context), std::string(resolved),
        std::string(ordered_search)}});
}

bool ObservationRecord::Refresh(ObservationRecord* current,
                                ProjectionContexts* contexts) const {
  if (!current || FilesystemEffectsActive())
    return false;
  const uint64_t epoch = FilesystemObservationEpoch();
  *current = *this;
  if (kind == ObservationKind::Exists || kind == ObservationKind::FileKind) {
    if (fields.size() != 4 || fields[1].empty() ||
        fields[0].find('\0') != std::string::npos)
      return false;
    std::string local;
    auto& context = !contexts ? local
                    : (!fields[0].empty() && fields[0][0] == '/')
                        ? contexts->absolute
                        : contexts->relative;
    if (context.empty())
      context = ObservationResolutionContext(fields[0]);
    if (context != fields[1])
      return false;
    struct stat metadata = {};
    const bool exists = contexts ? ObserveFileImpl(fields[0], &metadata, false)
                                 : stat(fields[0].c_str(), &metadata) == 0;
    const int error = exists ? 0 : errno;
    if (error && error != ENOENT && error != ENOTDIR)
      return false;
    current->fields[2] =
        kind == ObservationKind::Exists
            ? exists ? "1" : "0"
            : std::to_string(exists ? metadata.st_mode & S_IFMT : 0);
    current->fields[3] = std::to_string(error);
  } else if (kind == ObservationKind::Content) {
    if (fields.size() != 4 || fields[0].empty() || fields[1].empty() ||
        fields[3].size() > kObservedContentLimit ||
        ObservationResolutionContext(fields[0]) != fields[1])
      return false;
    const int fd = open(fields[0].c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
      if (errno != ENOENT)
        return false;
      current->fields[2] = "missing";
      current->fields[3].clear();
    } else {
      struct CloseFile {
        int fd;
        ~CloseFile() { close(fd); }
      } close_file{fd};
      struct stat before, after, named;
      if (fstat(fd, &before) != 0 || !S_ISREG(before.st_mode) ||
          before.st_size < 0 ||
          static_cast<uint64_t>(before.st_size) > kObservedContentLimit)
        return false;
      std::string content(static_cast<size_t>(before.st_size), '\0');
      size_t offset = 0;
      while (offset != content.size()) {
        const ssize_t n =
            read(fd, content.data() + offset, content.size() - offset);
        if (n < 0 && errno == EINTR)
          continue;
        if (n <= 0)
          return false;
        offset += static_cast<size_t>(n);
      }
      const std::string identity = GetFileIdentityFromStat(before);
      if (fstat(fd, &after) != 0 || stat(fields[0].c_str(), &named) != 0 ||
          GetFileIdentityFromStat(after) != identity ||
          GetFileIdentityFromStat(named) != identity)
        return false;
      if (!content.empty() && content.back() == '\n')
        content.pop_back();
      current->fields[2] = "regular";
      current->fields[3] = std::move(content);
    }
    if (ObservationResolutionContext(fields[0]) != fields[1])
      return false;
    RecordStatCounter("capsule.content.external_reads");
  } else if (kind == ObservationKind::OutputReceipt) {
    if (fields.size() != 3 || fields[0].empty() || fields[1].empty() ||
        fields[2].size() > kObservedContentLimit ||
        ObservationResolutionContext(fields[0]) != fields[1] ||
        !ReadRecipeOutputReceipt(fields[0], kObservedContentLimit,
                                 &current->fields[2]) ||
        ObservationResolutionContext(fields[0]) != fields[1])
      return false;
  } else if (kind == ObservationKind::Metadata ||
             kind == ObservationKind::File) {
    if (fields.size() != 2)
      return false;
    struct stat metadata = {};
    const bool exists = stat(fields[0].c_str(), &metadata) == 0;
    const int error = exists ? 0 : errno;
    if (error && error != ENOENT && error != ENOTDIR)
      return false;
    current->fields[1] = exists ? GetFileIdentityFromStat(metadata) : "missing";
    RecordStatCounter("capsule.freshness.external_reads");
  } else if (kind == ObservationKind::Readlink) {
    if (fields.size() != 5 || fields[1] != std::to_string(PATH_MAX))
      return false;
    char bytes[PATH_MAX];
    const ssize_t size = readlink(fields[0].c_str(), bytes, sizeof(bytes));
    const int error = size < 0 ? errno : 0;
    if (error && error != EINVAL && error != ENOENT && error != ENOTDIR)
      return false;
    current->fields[2] = std::to_string(size);
    current->fields[3] = std::to_string(error);
    current->fields[4] = size < 0 ? std::string() : std::string(bytes, size);
  } else {
    // Dynamic evaluator projections need their authoritative request callback.
    return false;
  }
  return epoch == FilesystemObservationEpoch() && !FilesystemEffectsActive();
}
uint64_t ObservationFactValidator::BeginRegion() {
  char cwd[PATH_MAX];
  struct stat directory;
  std::string current;
  const uint64_t epoch = FilesystemObservationEpoch();
  reusable_ = !FilesystemEffectsActive() && getcwd(cwd, sizeof(cwd)) &&
              stat(".", &directory) == 0;
  if (reusable_) {
    AppendGraphString(cwd, &current);
    AppendGraphString(std::to_string(directory.st_dev), &current);
    AppendGraphString(std::to_string(directory.st_ino), &current);
  }
  if (!reusable_ || current != namespace_ || epoch != epoch_) {
    ++region_revision_;
    metadata_.clear();
    links_.clear();
    namespace_ = std::move(current);
    epoch_ = epoch;
  }
  return region_revision_;
}
bool ObservationFactValidator::Validate(const ObservationRecord& record) {
  if (!reusable_ || epoch_ != FilesystemObservationEpoch() ||
      FilesystemEffectsActive()) {
    reusable_ = false;
    return record.Validate();
  }
  const auto& fields = record.fields;
  if (record.kind == ObservationKind::Metadata && fields.size() == 2 &&
      fields[1] != "unreadable") {
    auto found = metadata_.find(fields[0]);
    if (found == metadata_.end()) {
      struct stat metadata;
      RecordStatCounter("reuse.fact.stat_calls");
      const bool exists = stat(fields[0].c_str(), &metadata) == 0;
      const int error = exists ? 0 : errno;
      std::string value = exists ? GetFileIdentityFromStat(metadata)
                          : error == ENOENT || error == ENOTDIR ? "missing"
                                                                : "unreadable";
      if (epoch_ != FilesystemObservationEpoch() || FilesystemEffectsActive()) {
        reusable_ = false;
        return false;
      }
      if (value == "unreadable" || metadata_.size() >= 100000)
        return value != "unreadable" && value == fields[1];
      found = metadata_.emplace(fields[0], std::move(value)).first;
    } else {
      RecordStatCounter("reuse.fact.stat_hits");
    }
    return found->second == fields[1];
  }
  if (record.kind == ObservationKind::Readlink && fields.size() == 5 &&
      fields[1] == std::to_string(PATH_MAX)) {
    auto found = links_.find(fields[0]);
    if (found == links_.end()) {
      char bytes[PATH_MAX];
      RecordStatCounter("reuse.fact.readlink_calls");
      const ssize_t size = readlink(fields[0].c_str(), bytes, sizeof(bytes));
      const int error = size < 0 ? errno : 0;
      if (epoch_ != FilesystemObservationEpoch() || FilesystemEffectsActive()) {
        reusable_ = false;
        return false;
      }
      if (error && error != EINVAL && error != ENOENT && error != ENOTDIR)
        return false;
      std::vector<std::string> value{
          std::to_string(size), std::to_string(error),
          size >= 0 ? std::string(bytes, size) : std::string()};
      if (links_.size() >= 100000)
        return std::equal(value.begin(), value.end(), fields.begin() + 2);
      found = links_.emplace(fields[0], std::move(value)).first;
    } else {
      RecordStatCounter("reuse.fact.readlink_hits");
    }
    return std::equal(found->second.begin(), found->second.end(),
                      fields.begin() + 2);
  }
  return record.Validate();
}
bool ObservationBlock::Append(ObservationRecord record) {
  const size_t charge = record.AccountedBytes();
  if (charge > kByteLimit - bytes || records >= kRecordLimit)
    return false;
  bytes += charge;
  ++records;
  items.push_back({std::move(record), nullptr});
  return true;
}

bool ObservationBlock::Visit(
    const std::function<bool(const ObservationRecord&)>& visitor) const {
  for (const auto& item : items) {
    if (item.child ? !item.child->Visit(visitor) : !visitor(item.record))
      return false;
  }
  return true;
}

ObservationLog::ObservationLog(bool propagate, bool require_epoch)
    : previous_(active_log),
      epoch_(FilesystemObservationEpoch()),
      valid_(!FilesystemEffectsActive()),
      propagate_(propagate),
      require_epoch_(require_epoch) {
  active_log = this;
}
ObservationLog::ObservationLog(AggregateStream* aggregate_stream)
    : previous_(active_log),
      epoch_(FilesystemObservationEpoch()),
      valid_(aggregate_stream && !FilesystemEffectsActive()),
      propagate_(false),
      require_epoch_(true),
      aggregate_stream_(aggregate_stream) {
  active_log = this;
}
ObservationLog::~ObservationLog() {
  auto completed = propagate_ ? block() : nullptr;
  active_log = previous_;
  if (propagate_) {
    if (completed)
      RecordBlock(std::move(completed));
    else
      Invalidate();
  }
}
bool ObservationLog::Active() {
  return active_log && active_log->valid_;
}
bool ObservationLog::Recording() {
  return Active() && active_log->recording_;
}
bool ObservationLog::DisableRecording() {
  if (propagate_ || aggregate_stream_ || !valid())
    return false;
  recording_ = false;
  block_ = {};
  shared_.reset();
  records_.clear();
  return true;
}
bool ObservationLog::valid() const {
  return valid_ &&
         (!require_epoch_ || epoch_ == FilesystemObservationEpoch()) &&
         !FilesystemEffectsActive();
}
void ObservationLog::Record(ObservationRecord record) {
  if (!active_log || !active_log->valid_ || !active_log->recording_)
    return;
  if (active_log->aggregate_stream_) {
    if (!(*active_log->aggregate_stream_)(record))
      Invalidate();
    return;
  }
  if (!active_log->block_.Append(std::move(record))) {
    Invalidate();
    return;
  }
  active_log->shared_.reset();
  active_log->records_.clear();
}
void ObservationLog::RecordBlock(
    std::shared_ptr<const ObservationBlock> child) {
  if (!active_log || !active_log->valid_)
    return;
  if (!child) {
    Invalidate();
    return;
  }
  if (!active_log->recording_)
    return;
  if (active_log->aggregate_stream_) {
    Invalidate();
    return;
  }
  auto& block = active_log->block_;
  if (child->bytes > ObservationBlock::kByteLimit - block.bytes ||
      child->records > ObservationBlock::kRecordLimit - block.records ||
      child->depth >= ObservationBlock::kDepthLimit) {
    Invalidate();
    return;
  }
  block.bytes += child->bytes;
  block.records += child->records;
  block.depth = std::max(block.depth, child->depth + 1);
  block.items.push_back({{}, std::move(child)});
  active_log->shared_.reset();
  active_log->records_.clear();
}
void ObservationLog::Invalidate() {
  if (!active_log)
    return;
  active_log->valid_ = false;
  active_log->block_ = {};
  active_log->records_.clear();
  active_log->shared_.reset();
}
std::shared_ptr<const ObservationBlock> ObservationLog::block() const {
  if (!valid() || !recording_ || aggregate_stream_)
    return nullptr;
  if (!shared_)
    shared_ = std::make_shared<const ObservationBlock>(block_);
  return shared_;
}
const std::vector<ObservationRecord>& ObservationLog::records() const {
  if (valid() && !aggregate_stream_ && records_.empty()) {
    block_.Visit([&](const ObservationRecord& record) {
      records_.push_back(record);
      return true;
    });
  }
  return records_;
}

namespace {
bool ContinuousMonitorBatch(const CoverageLease& lease,
                            const MonitorCursor& prior,
                            const MonitorCursor& next,
                            uint64_t generation,
                            const std::string& reason) {
  // A contiguous event feed supports discovery even when every class uses
  // ordinary validation. A gap or unknown fallback reason is a reset.
  return generation == lease.coverage_generation &&
         next.instance_id == prior.instance_id &&
         next.mount_epoch == prior.mount_epoch &&
         next.sequence >= prior.sequence &&
         (reason.empty() || reason == "class requires strong validation" ||
          reason == "mount and process context coverage unverified");
}

bool ReconcileMonitorChanges(
    const std::vector<ChangedPath>& changes,
    const MonitoredObservations::Reconcile& reconcile) {
  return changes.empty() || (reconcile && reconcile(changes));
}

std::optional<MonitorDependency> MonitorPath(const CoverageLease& lease,
                                             std::string_view path) {
  if (path.empty() || path.find('\0') != path.npos || path.size() >= PATH_MAX)
    return {};
  std::string absolute(path);
  if (absolute.front() != '/') {
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof(cwd)))
      return {};
    absolute = std::string(cwd) + '/' + absolute;
  }
  if (absolute.size() >= PATH_MAX)
    return {};
  // Keep lexical resolution. Collapsing ".." across a symlink could choose
  // the wrong monitored root.
  std::string_view components(absolute);
  components.remove_prefix(1);
  while (!components.empty()) {
    const auto slash = components.find('/');
    const auto component = components.substr(0, slash);
    if (component.empty() || component == "." || component == "..")
      return {};
    if (slash == components.npos)
      break;
    components.remove_prefix(slash + 1);
  }
  if (absolute.size() > 1 && absolute.back() == '/')
    return {};
  size_t longest = 0;
  MonitorDependency dependency{kMonitorExternalRoot, absolute};
  for (size_t i = 0; i < lease.roots.size(); ++i) {
    const auto& root = lease.roots[i];
    if (root.size() <= longest)
      continue;
    if (absolute == root || (absolute.size() > root.size() &&
                             absolute.compare(0, root.size(), root) == 0 &&
                             absolute[root.size()] == '/')) {
      longest = root.size();
      dependency = {i, absolute.size() == longest
                           ? std::string()
                           : absolute.substr(longest + 1)};
    }
  }
  return dependency;
}
}  // namespace

MonitoredObservations::MonitoredObservations(const CoverageLease& lease,
                                             const MonitorCursor& cursor,
                                             const Reconcile& reconcile)
    : lease_(lease) {
  began_ = BeginMonitorObservation(lease_, cursor, &interval_);
  prior_reconciled_ =
      began_ &&
      ContinuousMonitorBatch(lease_, cursor, interval_.before_cursor,
                             interval_.coverage_generation,
                             interval_.fallback_reason) &&
      ReconcileMonitorChanges(interval_.prior_changes, reconcile);
  // The log is created only after the before barrier and reconciliation.
  epoch_ = FilesystemObservationEpoch();
  log_ = std::make_unique<ObservationLog>(false, true);
}

MonitoredObservations::~MonitoredObservations() = default;

std::optional<CapturedObservations> MonitoredObservations::Finish(
    const std::vector<MonitorDependency>& dependencies,
    bool complete_dependency_set,
    const Reconcile& reconcile) {
  if (finished_)
    return {};
  finished_ = true;
  CapturedObservations result;
  result.facts = log_->block();
  log_.reset();
  const bool ended =
      began_ &&
      EndMonitorObservation(lease_, dependencies, complete_dependency_set,
                            &interval_, &result.changes);
  const bool stable =
      epoch_ == FilesystemObservationEpoch() && !FilesystemEffectsActive();
  if (!stable)
    result.facts.reset();
  if (ended && prior_reconciled_ &&
      ContinuousMonitorBatch(
          lease_, interval_.before_cursor, result.changes.cursor,
          result.changes.coverage_generation, result.changes.fallback_reason) &&
      ReconcileMonitorChanges(result.changes.paths, reconcile))
    result.next_cursor = interval_.after_cursor;
  result.interval = std::move(interval_);
  result.prior_reconciled = prior_reconciled_;
  // This monitor has no demonstrated continuous namespace coverage.
  return result;
}

ObservationReadMonitor::ObservationReadMonitor(const Evaluator* evaluator)
    : vpath_revision_(evaluator ? evaluator->vpath_revision() : 0),
      has_evaluator_(evaluator != nullptr) {
  if (evaluator) {
    const auto& catalogue = evaluator->VpathProviderCatalogue();
    if (catalogue.size() > ObservationBlock::kByteLimit) {
      context_invalid_ = true;
      return;
    }
    provider_catalogue_ = catalogue;
  }
  size_t examined = 0;
  const auto add = [&](const std::string& root) {
    if (root_limit_exceeded_)
      return;
    if (++examined > 1024 || root.size() >= PATH_MAX) {
      root_limit_exceeded_ = true;
      return;
    }
    char resolved[PATH_MAX];
    if (!root.empty() && realpath(root.c_str(), resolved) &&
        std::find(roots_.begin(), roots_.end(), resolved) == roots_.end()) {
      if (roots_.size() == 256) {
        root_limit_exceeded_ = true;
        return;
      }
      roots_.emplace_back(resolved);
    }
  };
  char cwd[PATH_MAX];
  if (getcwd(cwd, sizeof(cwd)))
    add(cwd);
  if (g_flags.ninja_dir)
    add(g_flags.ninja_dir);
  if (evaluator) {
    for (const auto& vpath : evaluator->vpaths()) {
      for (const auto& directory : vpath.directories) {
        add(directory);
        if (root_limit_exceeded_)
          break;
      }
      if (root_limit_exceeded_)
        break;
    }
  }
}

bool ObservationReadMonitor::CheckEvaluator(const Evaluator* evaluator) {
  if (context_invalid_ || has_evaluator_ != (evaluator != nullptr) ||
      (evaluator &&
       (evaluator->vpath_revision() != vpath_revision_ ||
        evaluator->VpathProviderCatalogue() != provider_catalogue_))) {
    continuous_ = false;
    changes_.incomplete = true;
    context_invalid_ = true;
    return false;
  }
  return true;
}

ObservationReadMonitor::~ObservationReadMonitor() {
  if (lease_) {
    try {
      ReleaseSubscription(*lease_);
    } catch (...) {
      // A best-effort subscription release cannot terminate its caller.
    }
  }
}

bool ObservationReadMonitor::Supports(const ObservationRecord& query) {
  switch (query.kind) {
    case ObservationKind::Exists:
    case ObservationKind::FileKind:
    case ObservationKind::Provider:
    case ObservationKind::Metadata:
    case ObservationKind::File:
    case ObservationKind::Readlink:
      return !query.fields.empty();
    default:
      return false;
  }
}

void ObservationReadMonitor::OpenLease() {
  if (attempted_)
    return;
  attempted_ = true;
  if (context_invalid_) {
    RecordStatCounter("capsule.journal.monitor_unavailable");
    return;
  }
  CoverageLease lease;
  ChangeBatch initial;
  if (!root_limit_exceeded_ && !roots_.empty() &&
      SubscribeForCapsules(roots_, &lease, &initial)) {
    cursor_ = initial.cursor;
    continuous_ = ContinuousMonitorBatch(lease, cursor_, initial.cursor,
                                         initial.coverage_generation,
                                         initial.fallback_reason);
    lease_ = std::move(lease);
  } else {
    RecordStatCounter("capsule.journal.monitor_unavailable");
  }
}

void ObservationReadMonitor::RememberChanges(
    const std::vector<ChangedPath>& changes) {
  RecordStatCounter("capsule.journal.discovered_paths", changes.size());
  const auto remember = [&](std::string path) {
    if (changes_.paths.count(path))
      return;
    if (changes_.paths.size() == 1024 ||
        path.size() > ObservationBlock::kByteLimit - changes_bytes_) {
      changes_.incomplete = true;
      return;
    }
    changes_bytes_ += path.size();
    changes_.paths.insert(std::move(path));
  };
  for (const auto& change : changes) {
    if (change.root_id >= lease_->roots.size() ||
        change.relative_path.empty() ||
        change.relative_path.size() >= PATH_MAX) {
      changes_.incomplete = true;
      continue;
    }
    // The initial lease subscribes to the checked cwd. Preserve the relative
    // and absolute spellings used by the input index.
    remember(change.relative_path);
    const auto& root = lease_->roots[change.root_id];
    remember(root + (root == "/" ? "" : "/") + change.relative_path);
  }
}

ObservationReadMonitor::Changes ObservationReadMonitor::Reconcile() {
  if (ordinary_only_)
    return {};
  OpenLease();
  if (continuous_) {
    ChangeBatch batch;
    if (ChangesSince(*lease_, cursor_, true, &batch) &&
        ContinuousMonitorBatch(*lease_, cursor_, batch.cursor,
                               batch.coverage_generation,
                               batch.fallback_reason)) {
      RememberChanges(batch.paths);
      cursor_ = std::move(batch.cursor);
    } else {
      continuous_ = false;
      changes_.incomplete = true;
    }
  } else {
    changes_.incomplete = true;
  }
  Changes changes = std::move(changes_);
  changes_ = {};
  changes_bytes_ = 0;
  return changes;
}

void ObservationReadMonitor::UseOrdinaryOnly() {
  ordinary_only_ = true;
  continuous_ = false;
  changes_ = {};
  changes_bytes_ = 0;
}

bool ObservationReadMonitor::Read(const ObservationRecord& query,
                                  ObservationRecord* current,
                                  const Refresh& refresh) {
  if (!current || !refresh)
    return false;
  RecordStatCounter("capsule.converter.monitor_reads");
  OpenLease();
  const bool provider = query.kind == ObservationKind::Provider;
  std::shared_ptr<const ObservationBlock> ordered_reads;
  const auto read = [&](FactCensusRoute route) {
    ordered_reads.reset();
    if (!FactCensusEnabled())
      return refresh(current, &ordered_reads) && (!provider || ordered_reads);
    ScopedFactCensusRoute scope(route);
    const bool checked =
        refresh(current, &ordered_reads) && (!provider || ordered_reads);
    RecordFactObservation(query, checked);
    return checked;
  };
  if (ordinary_only_ || !continuous_ || !Supports(query)) {
    RecordStatCounter("capsule.journal.ordinary_reads");
    return read(FactCensusRoute::kJournalFallback);
  }

  const auto reconcile = [&](const std::vector<ChangedPath>& changes) {
    RememberChanges(changes);
    return true;
  };
  for (int attempt = 0; attempt < 2; ++attempt) {
    MonitoredObservations interval(*lease_, cursor_, reconcile);
    const bool accepted = read(FactCensusRoute::kJournal);
    std::vector<MonitorDependency> dependencies;
    if (auto path = MonitorPath(*lease_, query.fields[0])) {
      if (path->root_id == kMonitorExternalRoot)
        changes_.incomplete = true;
      dependencies.push_back(std::move(*path));
    } else {
      changes_.incomplete = true;
    }
    if (accepted && provider) {
      std::set<std::pair<uint64_t, std::string>> seen;
      if (!dependencies.empty())
        seen.emplace(dependencies.front().root_id,
                     dependencies.front().relative_path);
      const bool complete =
          ordered_reads->Visit([&](const ObservationRecord& read) {
            if (read.fields.empty() || dependencies.size() == 1024)
              return false;
            auto path = MonitorPath(*lease_, read.fields[0]);
            if (!path || path->root_id == kMonitorExternalRoot)
              changes_.incomplete = true;
            if (path && seen.emplace(path->root_id, path->relative_path).second)
              dependencies.push_back(std::move(*path));
            return true;
          });
      if (!complete)
        changes_.incomplete = true;
      RecordStatCounter("capsule.journal.provider_probe_paths",
                        dependencies.size());
      ObservationLog::RecordBlock(ordered_reads);
    }
    if (accepted)
      ObservationLog::Record(*current);
    // Probe spellings help detect intersections. Their symlink destinations
    // and namespace context still require ordinary validation.
    const bool complete = !provider && dependencies.size() == 1 &&
                          dependencies[0].root_id != kMonitorExternalRoot &&
                          !changes_.incomplete;
    const auto observed = interval.Finish(dependencies, complete, reconcile);
    if (!observed || observed->interval.uncovered)
      changes_.incomplete = true;
    RecordStatCounter("capsule.journal.intervals");
    if (accepted && observed && observed->next_cursor && observed->facts &&
        !observed->interval.uncovered && !observed->interval.affected)
      RecordStatCounter("capsule.journal.covered_intervals");
    RecordStatCounter("capsule.journal.ordinary_reads");
    if (observed && observed->next_cursor)
      cursor_ = *observed->next_cursor;
    else {
      continuous_ = false;
      changes_.incomplete = true;
    }
    // inotify need not report mmap writes. Retain an ordinary second
    // identity read after the interval for freshness and file facts.
    if (accepted && (query.kind == ObservationKind::Metadata ||
                     query.kind == ObservationKind::File)) {
      ObservationRecord after;
      std::shared_ptr<const ObservationBlock> unused;
      bool checked;
      {
        ScopedFactCensusRoute scope(FactCensusRoute::kJournalFallback);
        checked = refresh(&after, &unused);
        RecordFactObservation(query, checked);
      }
      if (!checked)
        return false;
      RecordStatCounter("capsule.journal.strong_rechecks");
      if (after.kind != current->kind || after.fields != current->fields) {
        changes_.incomplete = true;
        if (continuous_)
          continue;
        break;
      }
    }
    if (observed && !observed->interval.affected)
      return accepted && observed->facts;
    RecordStatCounter("capsule.journal.intersecting_intervals");
    if (!continuous_)
      break;
  }
  // Repeated intersections require another ordinary read.
  RecordStatCounter("capsule.journal.ordinary_retries");
  RecordStatCounter("capsule.journal.ordinary_reads");
  return read(FactCensusRoute::kJournalFallback);
}

void CaptureFileObservation(const std::string& path,
                            bool exists,
                            const struct stat& metadata,
                            int error) {
  if (!ObservationLog::Active())
    return;
  if (!ObservationLog::Recording()) {
    if (!exists && error != ENOENT && error != ENOTDIR)
      ObservationLog::Invalidate();
    return;
  }
  std::string identity = exists ? GetFileIdentityFromStat(metadata)
                         : error == ENOENT || error == ENOTDIR ? "missing"
                                                               : "unreadable";
  ObservationLog::Record(
      {ObservationKind::Metadata, {path, std::move(identity)}});
}
