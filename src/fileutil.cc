// FORK MODIFICATION NOTICE (2026)
// Keep batched directory misses in the active file observation scope.
// Expand archive path and member patterns together for Direct queries.
// Treat an overlong lookup as an unsuccessful filesystem probe.
// Track writes through symbolic links during failed recipe cleanup.
// Retain negative resolver probes for Direct graph reuse.
// Read bounded recipe records without allocating a separate stdio stream.
// Share metadata probes with implicit-rule projection validation.
// Batch literal wildcard probes without sharing the glob cache with workers.
// Borrow stable observation keys for repeated wildcard lookups.
// Include the exception propagation declarations used by metadata workers.
// Share bounded filesystem workers with generation publication.
// Borrow environment strings while hashing and omit unused direct-mode digests.
// Share the bounded stat identity encoding with generation validation.
// Share bounded workers across independent file validation passes.
// Count projection observations with their existing captured namespace.
// Count authoritative narrow observations in opt-in conversion diagnostics.
// Account for the owned executable path in quiescent worker preflight.
// Normalize generated policy transport only for the admission model.
// Validate packed recipe state against the pinned generation authority.
// Record typed existence and kind facts without irrelevant metadata edges.
// Share effect-scoped VPATH link probes with admitted capsule validation.
// Monitor adoption barriers without duplicating checked filesystem transcripts.
// Compose exact readlink queries with metadata snapshots and ordered proofs.
// Batch independent metadata probes with bounded native workers.
// Identify valid observation snapshots without reusing destroyed addresses.
// Reuse the running executable identity within each invocation.
// Reuse content hashes only while complete filesystem metadata stays unchanged.
// Check mutable execution receipts against the still-current file.
// Resolve immutable packed recipe records under their launcher authority.
// Snapshot caller environments before Makefile evaluation changes process
// state. Own invocation state and publish coherent generations with typed
// freshness. Keep filesystem identities, observation epochs, globbing and
// recipe state separate from process supervision. Reject nonregular
// recipe-state files without blocking, and retain bounded atomic state
// publication. Changed by the Openmktr fork, maintained by Rihards Paps and
// Haralds Paps. Upstream material retains Apache-2.0 terms. Fork changes are
// covered by MPL-2.0; see docs/LICENSING.md and NOTICE. Original notices
// follow.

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

#include "fileutil.h"
#include "observation.h"
#include "recipe_state.h"
#include "session.h"

#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <sys/stat.h>

#include <sys/types.h>
#include <unistd.h>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <deque>
#include <exception>
#include <mutex>
#include <system_error>
#include <thread>
#include <vector>

#if defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

#include <unordered_map>
#include <unordered_set>

#include "archive.h"
#include "fact_stats.h"
#include "flags.h"
#include "graph_capsule.h"
#include "graph_optimization.h"
#include "log.h"
#include "scoped_fd.h"
#include "stats.h"
#include "strutil.h"

namespace {
struct InvocationEnvironment {
  std::string identity, admission_identity;
  std::unordered_map<std::string, std::string> values;
  bool captured = false;
};
struct FilesystemSession {
  std::atomic<uint64_t> epoch{0};
  std::atomic<size_t> effects{0};
  std::atomic<uint64_t> observation_tokens{0};
};

uint64_t NextFileObservationToken() {
  auto& tokens = SessionService<FilesystemSession>().observation_tokens;
  uint64_t current = tokens.load(std::memory_order_relaxed);
  while (current != UINT64_MAX) {
    if (tokens.compare_exchange_weak(current, current + 1,
                                     std::memory_order_relaxed))
      return current + 1;
  }
  // Exhaustion disables token-based reuse instead of recycling an identity.
  return 0;
}

}  // namespace

const std::string& InvocationEnvironmentIdentity() {
  auto& snapshot = SessionService<InvocationEnvironment>();
  if (!snapshot.captured) {
    extern char** environ;
    // Export recursion needs the original values even in direct mode.
    // Only regeneration and capsule admission consume the sorted digest.
    const bool capsules = g_flags.GraphOptimizationEnabled("graph_capsules");
    const bool hash = g_flags.generate_ninja || capsules;
    std::vector<std::string_view> entries;
    for (char** entry = environ; entry && *entry; ++entry) {
      const std::string_view value(*entry);
      const size_t equal = value.find('=');
      if (equal != std::string::npos)
        snapshot.values.emplace(value.substr(0, equal),
                                value.substr(equal + 1));
      // MAKEFLAGS is checked separately after the frontend has interpreted
      // its options. MFLAGS is reconstructed from those same options.
      if (!hash || HasPrefix(value, "MAKEFLAGS=") ||
          HasPrefix(value, "MFLAGS=") ||
          HasPrefix(value, "KATI_NINJA_RECURSION_STATE=") ||
          HasPrefix(value, "KATI_RECIPE_ADMISSION_FD=") ||
          HasPrefix(value, "KATI_IMPORT_"))
        continue;
      entries.push_back(value);
    }
    if (!hash) {
      snapshot.captured = true;
      return snapshot.identity;
    }
    std::sort(entries.begin(), entries.end());
    std::string bytes;
    for (const auto& entry : entries)
      AppendGraphString(entry, &bytes);
    snapshot.identity = GraphDigest(bytes);
    snapshot.admission_identity = snapshot.identity;
    const auto settings = snapshot.values.find("KATI_GRAPH_SETTINGS");
    if (capsules &&
        g_flags.capsule_admission == Flags::CapsuleAdmission::kAuto &&
        settings != snapshot.values.end() &&
        settings->second == g_flags.GraphOptimizationTransport()) {
      const auto original = "KATI_GRAPH_SETTINGS=" + settings->second;
      const auto normalized =
          "KATI_GRAPH_SETTINGS=" + g_flags.GraphOptimizationTransport(false);
      bytes.clear();
      for (const auto& entry : entries)
        AppendGraphString(entry == original ? normalized : entry, &bytes);
      snapshot.admission_identity = GraphDigest(bytes);
    }
    snapshot.captured = true;
  }
  return snapshot.identity;
}

const std::string& AdmissionEnvironmentIdentity() {
  InvocationEnvironmentIdentity();
  return SessionService<InvocationEnvironment>().admission_identity;
}

const std::string* InvocationEnvironmentValue(const std::string& name) {
  InvocationEnvironmentIdentity();
  const auto& values = SessionService<InvocationEnvironment>().values;
  const auto found = values.find(name);
  return found == values.end() ? nullptr : &found->second;
}

uint64_t FilesystemObservationEpoch() {
  return SessionService<FilesystemSession>().epoch.load(
      std::memory_order_acquire);
}

bool FilesystemEffectsActive() {
  return SessionService<FilesystemSession>().effects.load(
             std::memory_order_acquire) != 0;
}

ScopedFilesystemEffect::ScopedFilesystemEffect() {
  SessionService<FilesystemSession>().effects.fetch_add(
      1, std::memory_order_acq_rel);
  InvalidateFileObservations();
}

ScopedFilesystemEffect::~ScopedFilesystemEffect() {
  InvalidateFileObservations();
  SessionService<FilesystemSession>().effects.fetch_sub(
      1, std::memory_order_release);
}

struct FileObservationState {
  static constexpr size_t kFileLimit = 100000;
  struct Observation {
    struct stat metadata;
    int error;
  };
  std::unordered_map<std::string, Observation> files;
  struct LinkObservation {
    std::string bytes;
    ssize_t size;
    int error;
  };
  std::unordered_map<std::string, LinkObservation> links;
  const BuildSession* owner = BuildSession::Active();
  const uint64_t token = NextFileObservationToken();
  bool valid = true;
  uint64_t epoch = FilesystemObservationEpoch();
  size_t hits = 0;
  size_t misses = 0;
  size_t fallbacks = 0;
};
thread_local FileObservationState* ScopedFileObservations::active_ = nullptr;

uint64_t ActiveFileObservationToken() {
  const auto* state = ScopedFileObservations::active_;
  return state && state->owner == BuildSession::Active() && state->valid &&
                 state->epoch == FilesystemObservationEpoch() &&
                 !FilesystemEffectsActive()
             ? state->token
             : 0;
}

FileObservationCache::~FileObservationCache() {
  if (state_)
    LOG_STAT("recipe metadata probes: %zu hits, %zu misses, %zu fallbacks",
             state_->hits, state_->misses, state_->fallbacks);
  if (effect_bypasses_)
    LOG_STAT("recipe metadata expansion bypasses: %zu", effect_bypasses_);
}

ScopedFileObservations::ScopedFileObservations(bool enabled,
                                               FileObservationCache* cache)
    : previous_(active_) {
  if (!enabled)
    return;
  // An already-running effect makes every probe uncertain. Use ordinary
  // probes for this entire region instead of checking the unusable cache on
  // each lookup. An enclosing observation cannot certify omitted probes.
  if (FilesystemEffectsActive()) {
    if (cache)
      ++cache->effect_bypasses_;
    if (previous_)
      previous_->valid = false;
    active_ = nullptr;
    return;
  }
  if (cache) {
    if (!cache->state_)
      cache->state_ = std::make_shared<FileObservationState>();
    state_ = cache->state_;
  } else {
    state_ = std::make_shared<FileObservationState>();
  }
  active_ = state_.get();
}
ScopedFileObservations::~ScopedFileObservations() {
  active_ = previous_;
}
bool ScopedFileObservations::valid() const {
  return state_ && state_->valid &&
         state_->epoch == FilesystemObservationEpoch() &&
         SessionService<FilesystemSession>().effects.load(
             std::memory_order_acquire) == 0;
}
bool ScopedFileObservations::RecordMissing(const std::string& path,
                                           uint64_t token) {
  // Refuse a stale scan or an incompatible prior answer. The caller then
  // uses the ordinary probe, including any active observation capture.
  if (!token || token != ActiveFileObservationToken() ||
      active_->files.size() >= FileObservationState::kFileLimit ||
      ObservationLog::Active() || FactCensusEnabled())
    return false;
  auto entry = active_->files.try_emplace(
      path, FileObservationState::Observation{{}, ENOENT});
  return entry.first->second.error == ENOENT;
}
bool ScopedFileObservations::CollectMissing(
    std::unordered_set<std::string>* paths) const {
  if (!valid())
    return false;
  for (const auto& [path, file] : state_->files) {
    if (!file.error)
      continue;
    if (file.error != ENOENT)
      return false;
    paths->insert(path);
  }
  return true;
}

std::unordered_map<std::string, std::string>
ScopedFileObservations::Identities() const {
  std::unordered_map<std::string, std::string> result;
  if (!state_)
    return result;
  for (const auto& file : state_->files) {
    result[file.first] = file.second.error == 0
                             ? GetFileIdentityFromStat(file.second.metadata)
                         : file.second.error == ENOENT ? "missing"
                                                       : "unreadable";
  }
  return result;
}
bool ObserveFile(const char* path, struct stat* st) {
  if (!ScopedFileObservations::active_ && !ObservationLog::Active())
    return stat(path, st) == 0;
  return ObserveFile(std::string(path), st);
}

bool ObserveFile(const std::string& name, struct stat* st) {
  return ObserveFileImpl(name, st, true);
}

bool ObserveFileImpl(const std::string& name, struct stat* st, bool capture) {
  const bool result = [&]() {
    const char* path = name.c_str();
    auto* state = ScopedFileObservations::active_;
    if (!state)
      return stat(path, st) == 0;
    // Preserve the existing C-path interpretation even for embedded NULs.
    if (name.find('\0') != std::string::npos)
      return ObserveFile(path, st);
    const uint64_t epoch = FilesystemObservationEpoch();
    if (state->epoch != epoch) {
      state->files.clear();
      state->valid = false;
      state->epoch = epoch;
    }
    if (SessionService<FilesystemSession>().effects.load(
            std::memory_order_acquire)) {
      ++state->fallbacks;
      state->valid = false;
      state->files.clear();
      return stat(path, st) == 0;
    }
    auto found = state->files.find(name);
    if (found == state->files.end()) {
      if (state->files.size() >= FileObservationState::kFileLimit) {
        state->valid = false;
        return stat(path, st) == 0;
      }
      ++state->misses;
      FileObservationState::Observation observation{};
      observation.error = stat(path, &observation.metadata) == 0 ? 0 : errno;
      found = state->files.emplace(name, observation).first;
    } else {
      ++state->hits;
    }
    if (FilesystemObservationEpoch() != epoch ||
        SessionService<FilesystemSession>().effects.load(
            std::memory_order_acquire)) {
      state->files.clear();
      state->valid = false;
      ++state->fallbacks;
      return stat(path, st) == 0;
    }
    *st = found->second.metadata;
    errno = found->second.error;
    return found->second.error == 0;
  }();
  const int error = errno;
  if (capture) {
    const struct stat empty = {};
    CaptureFileObservation(name, result, result ? *st : empty, error);
  }
  errno = error;
  return result;
}

bool ObserveExists(const std::string& path) {
  struct stat metadata = {};
  const bool exists = ObserveFileImpl(path, &metadata, false);
  const int error = exists ? 0 : errno;
  CaptureProjectionObservation(ObservationKind::Exists, path,
                               exists ? "1" : "0", error);
  if (!exists)
    errno = error;
  return exists;
}
bool ObserveExists(const char* path) {
  if (!ScopedFileObservations::active_ && !ObservationLog::Active()) {
    struct stat metadata;
    const bool exists = stat(path, &metadata) == 0;
    if (FactCensusEnabled()) {
      const int error = exists ? 0 : errno;
      RecordFactObservation(ObservationKind::Exists, path,
                            !error || error == ENOENT || error == ENOTDIR);
    }
    return exists;
  }
  return ObserveExists(std::string(path));
}
mode_t ObserveKind(const std::string& path) {
  struct stat metadata = {};
  const bool exists = ObserveFileImpl(path, &metadata, false);
  const int error = exists ? 0 : errno;
  const mode_t kind = exists ? metadata.st_mode & S_IFMT : 0;
  CaptureProjectionObservation(ObservationKind::FileKind, path,
                               std::to_string(kind), error);
  if (!exists)
    errno = error;
  return kind;
}
void InvalidateFileObservations() {
  SessionService<FilesystemSession>().epoch.fetch_add(
      1, std::memory_order_acq_rel);
  if (auto* state = ScopedFileObservations::active_) {
    state->valid = false;
    state->files.clear();
    state->links.clear();
  }
}

ssize_t ObserveReadlink(const char* path, char* bytes, size_t capacity) {
  auto* state = ScopedFileObservations::active_;
  const bool enabled = g_flags.GraphOptimizationEnabled("selection_queries") ||
                       graph_capsule::Enabled();
  if ((!state || !enabled) && !ObservationLog::Active()) {
    const ssize_t size = readlink(path, bytes, capacity);
    if (FactCensusEnabled()) {
      const int error = size < 0 ? errno : 0;
      RecordFactObservation(
          ObservationKind::Readlink, capacity == PATH_MAX ? path : "",
          !error || error == EINVAL || error == ENOENT || error == ENOTDIR);
    }
    return size;
  }
  const uint64_t epoch = FilesystemObservationEpoch();
  char cwd[PATH_MAX];
  const bool namespace_known =
      enabled && (path[0] == '/' || getcwd(cwd, sizeof(cwd)));
  std::string key;
  if (namespace_known) {
    if (path[0] != '/')
      AppendGraphString(cwd, &key);
    AppendGraphString(path, &key);
  }
  const bool reusable = namespace_known && capacity == PATH_MAX && state &&
                        state->valid &&
                        state->owner == BuildSession::Active() &&
                        state->epoch == epoch && !FilesystemEffectsActive();
  ssize_t size;
  int error;
  if (reusable) {
    auto found = state->links.find(key);
    if (found != state->links.end() && epoch == FilesystemObservationEpoch() &&
        !FilesystemEffectsActive()) {
      size = found->second.size;
      error = found->second.error;
      if (size >= 0)
        memcpy(bytes, found->second.bytes.data(), static_cast<size_t>(size));
      RecordStatCounter("readlink_snapshot_hits");
    } else {
      size = readlink(path, bytes, capacity);
      error = size < 0 ? errno : 0;
      if (epoch == FilesystemObservationEpoch() && !FilesystemEffectsActive() &&
          (error == 0 || error == EINVAL || error == ENOENT ||
           error == ENOTDIR) &&
          state->links.size() < 100000) {
        FileObservationState::LinkObservation observation{
            size >= 0 ? std::string(bytes, size) : std::string(), size, error};
        state->links.emplace(std::move(key), std::move(observation));
        RecordStatCounter("readlink_snapshot_misses");
      } else {
        state->valid = false;
      }
    }
  } else {
    size = readlink(path, bytes, capacity);
    error = size < 0 ? errno : 0;
  }
  if (FactCensusEnabled())
    RecordFactObservation(
        ObservationKind::Readlink, capacity == PATH_MAX ? path : "",
        !error || error == EINVAL || error == ENOENT || error == ENOTDIR);
  if (ObservationLog::Active()) {
    if (capacity != PATH_MAX || (error != 0 && error != EINVAL &&
                                 error != ENOENT && error != ENOTDIR)) {
      ObservationLog::Invalidate();
    } else if (ObservationLog::Recording()) {
      ObservationLog::Record(
          {ObservationKind::Readlink,
           {path, std::to_string(capacity), std::to_string(size),
            std::to_string(error),
            size >= 0 ? std::string(bytes, size) : std::string()}});
    }
  }
  if (size < 0)
    errno = error;
  return size;
}

bool Exists(std::string_view filename) {
  return Exists(std::string(filename));
}

bool Exists(const std::string& filename) {
  return ObserveExists(filename);
}

bool Exists(const char* filename) {
  return ObserveExists(filename);
}

double GetTimestampFromStat(const struct stat& st) {
#if defined(__linux__)
  return st.st_mtime + st.st_mtim.tv_nsec * 0.001 * 0.001 * 0.001;
#else
  return st.st_mtime;
#endif
}

double GetTimestamp(std::string_view filename) {
  return GetTimestamp(std::string(filename));
}

double GetTimestamp(const std::string& filename) {
  struct stat st;
  if (!ObserveFile(filename, &st))
    return -2.0;
  return GetTimestampFromStat(st);
}

double GetTimestamp(const char* filename) {
  struct stat st;
  if (!ObserveFile(filename, &st)) {
    return -2.0;
  }
  return GetTimestampFromStat(st);
}

std::string GetOutputStamp(std::string_view path) {
  // Match Make's freshness check. Observe the regular file a recipe writes
  // through a symlink, but unlink only the target name on failure.
  struct stat st;
  if (stat(std::string(path).c_str(), &st) != 0 || !S_ISREG(st.st_mode))
    return "missing";
#if defined(__APPLE__)
  const auto mtime = st.st_mtimespec;
#else
  const auto mtime = st.st_mtim;
#endif
  return std::to_string(st.st_dev) + ":" + std::to_string(st.st_ino) + ":" +
         std::to_string(mtime.tv_sec) + ":" + std::to_string(mtime.tv_nsec);
}

static bool ReadRecipeState(const std::string& path,
                            size_t limit,
                            bool receipt,
                            std::string* state) {
  state->clear();
  if (!receipt && IsPackedRecipeState(path)) {
    const char* manifest = getenv("OMKTR_RECIPE_AUTHORITY_PATH");
    const char* identity = getenv("OMKTR_RECIPE_AUTHORITY_ID");
    if (manifest || identity)
      return manifest && identity &&
             ReadPackedRecipeStateAuthorized(path, state, manifest, identity);
    return ReadPackedRecipeState(path, state);
  }
  const int flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK;
  ScopedFd fd(open(path.c_str(), flags | (receipt ? O_NOFOLLOW : 0)));
  struct stat info;
  if (fd.get() < 0 || fstat(fd.get(), &info) != 0 || !S_ISREG(info.st_mode) ||
      info.st_size < 0 || static_cast<uint64_t>(info.st_size) > limit)
    return false;

  // Most output receipts fit in one read. Validate both the open file
  // and the current directory entry before trusting its contents.
  char buffer[8192];
  for (;;) {
    const ssize_t count = HANDLE_EINTR(read(fd.get(), buffer, sizeof(buffer)));
    if (count < 0 || static_cast<size_t>(count) > limit - state->size())
      return false;
    if (!count)
      break;
    state->append(buffer, count);
    if (receipt && state->size() >= static_cast<size_t>(info.st_size))
      break;
  }
  if (!HasPrefix(*state, "OMKTR_RECIPE1\n"))
    return false;
  if (!receipt)
    return true;
  struct stat after, named;
  if (state->size() != static_cast<size_t>(info.st_size) ||
      fstat(fd.get(), &after) != 0 || lstat(path.c_str(), &named) != 0)
    return false;
  char original[256], current[256];
  const auto identity = FormatStatIdentity(info, original, sizeof(original));
  return !identity.empty() &&
         FormatStatIdentity(after, current, sizeof(current)) == identity &&
         FormatStatIdentity(named, current, sizeof(current)) == identity;
}

bool ReadNinjaRecipeState(const std::string& path, std::string* state) {
  return ReadRecipeState(path, 256 * 1024 * 1024, false, state);
}

bool ReadRecipeOutputReceipt(const std::string& path,
                             size_t limit,
                             std::string* state) {
  return ReadRecipeState(path, limit, true, state);
}

std::string NinjaRecipeStateOwner(const std::string& path) {
  if (IsPackedRecipeState(path))
    return path.substr(0, path.rfind(".packed-"));
  const size_t marker = path.rfind(".version-");
  return marker == std::string::npos ||
                 path.find_first_not_of("0123456789.", marker + 9) !=
                     std::string::npos
             ? path
             : path.substr(0, marker);
}
void WriteNinjaRecipeState(const std::string& path, const std::string& state) {
  std::string previous;
  if (ReadNinjaRecipeState(path, &previous) && previous == state)
    return;
  std::string temporary = path + ".tmp.XXXXXX";
  const int fd = mkstemp(temporary.data());
  if (fd < 0)
    PERROR("create Ninja recipe state failed");
  size_t written = 0;
  while (written < state.size()) {
    const ssize_t count =
        HANDLE_EINTR(write(fd, state.data() + written, state.size() - written));
    if (count <= 0) {
      const int error = errno;
      close(fd);
      unlink(temporary.c_str());
      errno = error;
      PERROR("write Ninja recipe state failed");
      return;
    }
    written += count;
  }
  if (close(fd) != 0 || rename(temporary.c_str(), path.c_str()) != 0) {
    const int error = errno;
    unlink(temporary.c_str());
    errno = error;
    PERROR("publish Ninja recipe state failed");
  }
}

std::string GetFileIdentity(std::string_view path) {
  struct stat st;
  if (stat(std::string(path).c_str(), &st) != 0)
    return errno == ENOENT ? "missing" : "unreadable";
  return GetFileIdentityFromStat(st);
}

std::string_view FormatStatIdentity(const struct stat& st,
                                    char* buffer,
                                    size_t capacity) {
  char* out = buffer;
  auto field = [&](auto value, bool last = false) {
    auto result = std::to_chars(out, buffer + capacity, value);
    if (result.ec != std::errc())
      return false;
    out = result.ptr;
    if (!last) {
      if (out == buffer + capacity)
        return false;
      *out++ = ':';
    }
    return true;
  };
#if defined(__APPLE__)
  const auto mt = st.st_mtimespec;
  const auto ct = st.st_ctimespec;
#else
  const auto mt = st.st_mtim;
  const auto ct = st.st_ctim;
#endif
  if (!field(st.st_dev) || !field(st.st_ino) || !field(st.st_mode) ||
      !field(st.st_size) || !field(mt.tv_sec) || !field(mt.tv_nsec) ||
      !field(ct.tv_sec) || !field(ct.tv_nsec, true))
    return {};
  return {buffer, static_cast<size_t>(out - buffer)};
}

std::string GetFileIdentityFromStat(const struct stat& st) {
  char buffer[256];
  return std::string(FormatStatIdentity(st, buffer, sizeof(buffer)));
}

void VisitFileBatches(size_t count,
                      const std::function<void(size_t, size_t)>& visit) {
  const size_t workers =
      count < 2048 ? 1
                   : std::min<size_t>(
                         8, std::max(1u, std::thread::hardware_concurrency()));
  VisitFileBatches(count, kFileBatch, workers, visit);
}

void VisitFileBatches(size_t count,
                      size_t batch,
                      size_t workers,
                      const std::function<void(size_t, size_t)>& visit) {
  CHECK(batch && workers);
  std::atomic<size_t> next{0};
  std::exception_ptr failure;
  std::mutex lock;
  auto observe = [&] {
    try {
      for (;;) {
        const size_t begin = next.fetch_add(batch, std::memory_order_relaxed);
        if (begin >= count)
          return;
        visit(begin, std::min(begin + batch, count));
      }
    } catch (...) {
      std::lock_guard<std::mutex> guard(lock);
      failure = std::current_exception();
    }
  };
  std::vector<std::thread> threads;
  threads.reserve(workers - 1);
  try {
    for (size_t i = 1; i < workers; ++i)
      threads.emplace_back(observe);
  } catch (const std::system_error&) {
    // Resource pressure changes throughput, never validation coverage.
  }
  observe();
  for (auto& thread : threads)
    thread.join();
  if (failure)
    std::rethrow_exception(failure);
}

std::vector<FileMetadata> StatFiles(const std::vector<std::string>& paths) {
  std::vector<FileMetadata> observations(paths.size());
  VisitFileBatches(paths.size(), [&](size_t begin, size_t end) {
    for (size_t i = begin; i < end; ++i)
      if (stat(paths[i].c_str(), &observations[i].metadata) != 0)
        observations[i].error = errno;
  });
  return observations;
}

std::string GetFileContentIdentity(std::string_view path) {
  const std::string filename(path);
  const int fd = open(filename.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0)
    return errno == ENOENT ? "missing" : "unreadable";
  struct stat before;
  if (fstat(fd, &before) != 0) {
    close(fd);
    return "unreadable";
  }
  if (!S_ISREG(before.st_mode)) {
    close(fd);
    return GetFileIdentityFromStat(before);
  }

  // Two independently seeded 64-bit streams make accidental collisions
  // negligible while keeping this hot validation path dependency-free.
  uint64_t first = 14695981039346656037ULL;
  uint64_t second = 1099511628211ULL ^ 0x9e3779b97f4a7c15ULL;
  char buffer[16384];
  for (;;) {
    ssize_t count;
    do {
      count = read(fd, buffer, sizeof(buffer));
    } while (count < 0 && errno == EINTR);
    if (count == 0)
      break;
    if (count < 0) {
      close(fd);
      return "unreadable";
    }
    for (ssize_t i = 0; i < count; ++i) {
      const uint64_t byte = static_cast<unsigned char>(buffer[i]);
      first = (first ^ byte) * 1099511628211ULL;
      second = (second ^ (byte + 0x9d)) * 0x100000001b3ULL;
    }
  }
  struct stat after;
  const bool stable =
      fstat(fd, &after) == 0 &&
      GetFileIdentityFromStat(before) == GetFileIdentityFromStat(after);
  close(fd);
  if (!stable)
    return "unstable";
  char digest[33];
  snprintf(digest, sizeof(digest), "%016llx%016llx",
           static_cast<unsigned long long>(first),
           static_cast<unsigned long long>(second));
  std::string result = "content:";
  AppendGraphString(GetFileIdentityFromStat(before), &result);
  AppendGraphString(std::to_string(before.st_size) + ":" + digest, &result);
  return result;
}

bool FileContentIdentityMatches(std::string_view path,
                                std::string_view expected,
                                const FileMetadata* current) {
  const std::string identity =
      current ? current->Identity() : GetFileIdentity(path);
  if (!HasPrefix(expected, "content:"))
    return expected != "unreadable" && expected != "unstable" &&
           identity == expected;
  expected.remove_prefix(8);
  std::string metadata, digest;
  if (!ConsumeGraphString(&expected, &metadata) ||
      !ConsumeGraphString(&expected, &digest) || !expected.empty())
    return false;
  // Exact inode, size, mtime and ctime equality certifies the previous hash.
  // Touches still fall through to content comparison, preserving reuse when
  // only timestamps changed without rehashing unchanged files on every build.
  if (identity == metadata)
    return true;
  const std::string actual = GetFileContentIdentity(path);
  std::string_view fields(actual);
  if (!HasPrefix(fields, "content:"))
    return false;
  fields.remove_prefix(8);
  std::string actual_digest;
  return ConsumeGraphString(&fields, &metadata) &&
         ConsumeGraphString(&fields, &actual_digest) && fields.empty() &&
         digest == actual_digest;
}

void DeleteChangedOutput(std::string_view path, const std::string& previous) {
  ScopedFilesystemEffect effect;
  const std::string current = GetOutputStamp(path);
  if (current != "missing" && current != previous)
    unlink(std::string(path).c_str());
}

namespace {
std::string ReadExecutablePath() {
#if defined(__linux__)
  char mypath[PATH_MAX + 1];
  ssize_t l = readlink("/proc/self/exe", mypath, PATH_MAX);
  if (l < 0) {
    PERROR("readlink for /proc/self/exe");
  }
  mypath[l] = '\0';
  return {mypath};
#elif defined(__APPLE__)
  char mypath[PATH_MAX + 1];
  uint32_t size = PATH_MAX;
  if (_NSGetExecutablePath(mypath, &size) != 0) {
    ERROR("_NSGetExecutablePath failed");
  }
  mypath[size] = 0;
  return {mypath};
#else
#error "Unsupported OS"
#endif
}
struct ExecutablePath {
  const std::string value = ReadExecutablePath();
};
}  // namespace

std::string GetExecutablePath() {
  return BuildSession::Active() ? SessionService<ExecutablePath>().value
                                : ReadExecutablePath();
}
size_t ExecutablePathSessionSlot() {
  return BuildSession::OwnedServiceSlot<ExecutablePath>();
}
size_t FilesystemSessionSlot() {
  return BuildSession::OwnedServiceSlot<FilesystemSession>();
}
size_t InvocationEnvironmentSessionSlot() {
  return BuildSession::OwnedServiceSlot<InvocationEnvironment>();
}
std::optional<size_t> ExecutablePathSessionCapacityBound(size_t limit) {
  const auto* session = BuildSession::Active();
  if (!session)
    return {};
  size_t total = 0;
  auto add = [&](size_t count, size_t unit) {
    if (unit && count > (limit - total) / unit)
      return false;
    total += count * unit;
    return true;
  };
  if (const auto* path = session->FindService<ExecutablePath>())
    if (!add(1, sizeof(ExecutablePath) + 512) ||
        !add(path->value.capacity(), 1))
      return {};
  if (session->FindService<FilesystemSession>() &&
      !add(1, sizeof(FilesystemSession) + 512))
    return {};
  if (const auto* env = session->FindService<InvocationEnvironment>()) {
    if (!add(1, sizeof(InvocationEnvironment) + 512) ||
        !add(env->identity.capacity(), 1) ||
        !add(env->values.bucket_count(), 2 * sizeof(void*)) ||
        !add(env->values.size(),
             sizeof(decltype(env->values)::value_type) + 128))
      return {};
    for (const auto& value : env->values)
      if (!add(value.first.capacity(), 1) || !add(value.second.capacity(), 1) ||
          !add(2, 128))
        return {};
  }
  return total;
}

namespace {

bool LiteralGlob(const std::string& pat) {
  return strcspn(pat.c_str(), "?*[\\") == pat.size();
}

class GlobCache {
 public:
  ~GlobCache() { Clear(); }
  const GlobMap::mapped_type& Get(std::string_view pat,
                                  std::optional<bool> exists = std::nullopt,
                                  uint64_t probe_epoch = 0) {
    const uint64_t filesystem_epoch = FilesystemObservationEpoch();
    if (filesystem_epoch != filesystem_epoch_ || FilesystemEffectsActive()) {
      Invalidate();
      filesystem_epoch_ = filesystem_epoch;
    }
    auto found = live_.find(pat);
    if (found == live_.end() || found->second.epoch != epoch_) {
      // Only a fresh probe needs a NUL-terminated copy of the bounded word.
      std::string key(pat);
      GlobMap::mapped_type files;
      auto member =
          g_flags.generate_ninja ? ArchiveMember{} : ArchiveMember::Parse(key);
      if (member && LiteralGlob(std::string(member.archive))) {
        files = ArchiveIndex().Glob(member);
      } else if (member || !LiteralGlob(key)) {
        glob_t gl = {};
        std::string archive(member.archive);
        int result = glob(member ? archive.c_str() : key.c_str(), 0, NULL, &gl);
        // glob() may fail with GLOB_NOMATCH, GLOB_ABORTED, or GLOB_NOSPACE.
        // Its output is not valid on failure, so never inspect gl_pathc or
        // gl_pathv unless the call succeeded.  A failed wildcard expands to
        // no files, matching the behavior expected by make wildcard users.
        if (result == 0) {
          ArchiveIndex index;
          for (size_t i = 0; i < gl.gl_pathc; i++) {
            if (member) {
              for (auto& name : index.Glob({gl.gl_pathv[i], member.member}))
                files.push_back(std::move(name));
            } else {
              files.push_back(gl.gl_pathv[i]);
            }
          }
        }
        globfree(&gl);
      } else {
        if (!exists || probe_epoch != filesystem_epoch ||
            FilesystemEffectsActive())
          exists = Exists(key);
        if (*exists)
          files.push_back(key);
      }
      auto [observation, first] =
          observations_.try_emplace(std::move(key), std::move(files));
      // Map nodes survive rehash. Clear drops the views before their owners.
      if (found == live_.end())
        found = live_.try_emplace(observation->first).first;
      auto& cached = found->second;
      if (first) {
        cached.files = &observation->second;
      } else {
        if (observation->second != files)
          inconsistent_ = true;
        if (!cached.files || *cached.files != files) {
          if (observation->second == files) {
            cached.files = &observation->second;
          } else {
            changed_.emplace_back(std::move(files));
            cached.files = &changed_.back();
          }
        }
      }
      cached.epoch = epoch_;
    }
    if (filesystem_epoch != FilesystemObservationEpoch() ||
        FilesystemEffectsActive())
      inconsistent_ = true;
    return *found->second.files;
  }

  const GlobMap& GetAll() const { return observations_; }
  bool inconsistent() const { return inconsistent_; }

  void Invalidate() {
    if (++epoch_ == 0) {
      epoch_ = 1;
      for (auto& entry : live_)
        entry.second.epoch = 0;
    }
  }

  void Clear() {
    live_.clear();
    observations_.clear();
    changed_.clear();
    epoch_ = 1;
    inconsistent_ = false;
  }

 private:
  struct Result {
    size_t epoch = 0;
    const GlobMap::mapped_type* files = nullptr;
  };
  std::unordered_map<std::string_view, Result> live_;
  GlobMap observations_;
  // Includes may still be iterating an earlier snapshot when an effect runs.
  std::deque<GlobMap::mapped_type> changed_;
  size_t epoch_ = 1;
  bool inconsistent_ = false;
  uint64_t filesystem_epoch_ = 0;
};

#define g_gc (SessionService<GlobCache>())

}  // namespace

const GlobMap::mapped_type& Glob(std::string_view pat) {
  const auto& result = g_gc.Get(pat);
  if (ObservationLog::Recording()) {
    ObservationRecord record{ObservationKind::Glob, {std::string(pat)}};
    record.fields.insert(record.fields.end(), result.begin(), result.end());
    ObservationLog::Record(std::move(record));
  }
  return result;
}

void PrimeLiteralGlobs(const std::vector<const std::string*>& patterns) {
  const uint64_t epoch = FilesystemObservationEpoch();
  if (ScopedFileObservations::active_ || ObservationLog::Active() ||
      FactCensusEnabled() || FilesystemEffectsActive())
    return;

  // Workers write disjoint slots. Only the calling thread owns the cache,
  // including its first-observation and post-effect consistency checks.
  std::vector<std::optional<bool>> probes(patterns.size());
  VisitFileBatches(patterns.size(), [&](size_t begin, size_t end) {
    struct stat metadata;
    for (size_t i = begin; i < end; ++i) {
      const auto& pat = *patterns[i];
      if (pat.size() < PATH_MAX && LiteralGlob(pat))
        probes[i] = stat(pat.c_str(), &metadata) == 0;
    }
  });
  auto& cache = g_gc;
  for (size_t i = 0; i < patterns.size(); ++i)
    if (probes[i])
      cache.Get(*patterns[i], probes[i], epoch);
}

const GlobMap& GetAllGlobCache() {
  return g_gc.GetAll();
}

void ClearGlobCache() {
  g_gc.Clear();
}

void InvalidateGlobCache() {
  g_gc.Invalidate();
}

bool HasInconsistentGlobObservations() {
  return g_gc.inconsistent();
}
