// FORK MODIFICATION NOTICE (2026)
// Record directory-proven misses for Direct graph reuse.
// Expose missing rule candidates for Direct cache validation.
// Reuse metadata without capturing stronger evidence during projection
// validation. Batch independent literal wildcard probes during graph
// validation. Share bounded filesystem workers with generation publication.
// Share the bounded stat identity encoding with generation validation.
// Expose bounded batches for independent filesystem checks.
// Publish retained recipe payloads through byte views.
// Bound the worker's executable-path session service for compaction.
// Expose a distinct environment identity for admission diagnostics.
// Separate existence and file-kind projections from strong metadata reads.
// Record exact bounded readlink queries in reusable observation snapshots.
// Drop process-only headers after separating runtime supervision.
// Expose invocation-scoped environment identities for deferred graph reuse.
// Validate content fingerprints through exact metadata before hashing again.
// Batch independent metadata probes with bounded native workers.
// Expose lifetime-safe identities for valid filesystem observation snapshots.
// Own invocation state and publish coherent generations with typed freshness.
// Read mutable execution receipts independently of immutable recipe state.
// Separate runtime services and preserve scoped resource ownership.
// Preserve owned path strings through filesystem-probe cache lookups.
// Track and validate incremental evaluation, include proofs and imported Ninja
// graphs. Changed by the Openmktr fork, maintained by Rihards Paps and Haralds
// Paps. Changed build execution, evaluation, or portability for this fork.
// Validate recursive reuse, regeneration inputs, and shared recipe budgets.
// Bypass cache bookkeeping in observation regions overlapping active effects.
// Expose validation of inherited FIFO jobservers for recursive scheduling.
// Share signal handling and interrupted-output identity checks across modes.
// Expose process-owned load-admission slots for generated Ninja recipes.
// Allow recipe supervision to clean changed outputs on interruption.
// Preserve exact managed-workspace recipe identities across Ninja generations.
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

#ifndef FILEUTIL_H_
#define FILEUTIL_H_

#include <errno.h>
#include <sys/stat.h>
#include <sys/types.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

bool Exists(std::string_view f);
bool Exists(const std::string& f);
bool Exists(const char* f);
double GetTimestampFromStat(const struct stat& st);
double GetTimestamp(std::string_view f);
double GetTimestamp(const std::string& f);
double GetTimestamp(const char* f);
// Identity includes ctime so timestamp-preserving replacements invalidate
// caches.
std::string GetFileIdentity(std::string_view path);
std::string_view FormatStatIdentity(const struct stat& st,
                                    char* buffer,
                                    size_t capacity);
std::string GetFileIdentityFromStat(const struct stat& st);
struct FileMetadata {
  struct stat metadata = {};
  int error = 0;
  std::string Identity() const {
    return error == 0        ? GetFileIdentityFromStat(metadata)
           : error == ENOENT ? "missing"
                             : "unreadable";
  }
};
// The visitor receives disjoint ranges and must not access session state.
constexpr size_t kFileBatch = 128;
void VisitFileBatches(size_t count,
                      const std::function<void(size_t, size_t)>& visit);
void VisitFileBatches(size_t count,
                      size_t batch,
                      size_t workers,
                      const std::function<void(size_t, size_t)>& visit);
std::vector<FileMetadata> StatFiles(const std::vector<std::string>& paths);
const std::string* InvocationEnvironmentValue(const std::string& name);
// Content identity for parsed makefiles. Unlike the metadata identity, this
// remains stable when a build tool only updates the file timestamp.
std::string GetFileContentIdentity(std::string_view path);
bool FileContentIdentityMatches(std::string_view path,
                                std::string_view expected,
                                const FileMetadata* current = nullptr);
struct FileObservationState;
// Reused only by serialized recipe expansion. Active commands and filesystem
// effects invalidate it across executor threads through a process-wide epoch.
class FileObservationCache {
 public:
  ~FileObservationCache();

 private:
  std::shared_ptr<FileObservationState> state_;
  size_t effect_bypasses_ = 0;
  friend class ScopedFileObservations;
};

// Resolver-local observations, optionally retained across pure expansions.
class ScopedFileObservations {
 public:
  explicit ScopedFileObservations(bool enabled = true,
                                  FileObservationCache* cache = nullptr);
  ~ScopedFileObservations();
  bool valid() const;
  static bool RecordMissing(const std::string& path, uint64_t token);
  bool CollectMissing(std::unordered_set<std::string>* paths) const;
  std::unordered_map<std::string, std::string> Identities() const;
  ScopedFileObservations(const ScopedFileObservations&) = delete;
  ScopedFileObservations& operator=(const ScopedFileObservations&) = delete;

 private:
  std::shared_ptr<FileObservationState> state_;
  FileObservationState* previous_;
  friend bool ObserveFile(const char*, struct stat*);
  friend bool ObserveFile(const std::string&, struct stat*);
  friend bool ObserveFileImpl(const std::string&, struct stat*, bool);
  friend bool ObserveExists(const char*);
  friend ssize_t ObserveReadlink(const char*, char*, size_t);
  friend void InvalidateFileObservations();
  friend uint64_t ActiveFileObservationToken();
  friend void PrimeLiteralGlobs(const std::vector<const std::string*>&);
  static thread_local FileObservationState* active_;
};
// Nonzero only while the active metadata snapshot is valid and no filesystem
// effect is running. Tokens are unique within a build session, including when
// a nested snapshot is destroyed and another occupies the same address.
// A shared FileObservationCache deliberately retains its snapshot token.
uint64_t ActiveFileObservationToken();
// Projection validation records its own narrower observation on success.
bool ObserveFileImpl(const std::string& name, struct stat* st, bool capture);
bool ObserveFile(const char* path, struct stat* st);
bool ObserveFile(const std::string& path, struct stat* st);
bool ObserveExists(const std::string& path);
bool ObserveExists(const char* path);
// Follow symlinks, as stat/Exists do; returns the S_IFMT kind or zero on error.
mode_t ObserveKind(const std::string& path);
// Records returned bytes, truncation and errno. The initial reusable vocabulary
// is the PATH_MAX-sized query used by VPATH; other sizes execute uncached.
ssize_t ObserveReadlink(const char* path, char* bytes, size_t capacity);
void InvalidateFileObservations();
uint64_t FilesystemObservationEpoch();
bool FilesystemEffectsActive();
class ScopedFilesystemEffect {
 public:
  ScopedFilesystemEffect();
  ~ScopedFilesystemEffect();
  ScopedFilesystemEffect(const ScopedFilesystemEffect&) = delete;
  ScopedFilesystemEffect& operator=(const ScopedFilesystemEffect&) = delete;
};
bool ReadNinjaRecipeState(const std::string& path, std::string* state);
// Successful execution is mutable. Check the pathname and its live object
// again even when the related recipe definition belongs to a leased graph.
bool ReadRecipeOutputReceipt(const std::string& path,
                             size_t limit,
                             std::string* state);
std::string NinjaRecipeStateOwner(const std::string& path);
std::string PublishNinjaRecipeState(const std::string& owner,
                                    std::string_view state);
void WriteNinjaRecipeState(const std::string& path, const std::string& state);

std::string GetOutputStamp(std::string_view path);
void DeleteChangedOutput(std::string_view path, const std::string& previous);

std::string GetExecutablePath();
size_t ExecutablePathSessionSlot();
size_t FilesystemSessionSlot();
size_t InvocationEnvironmentSessionSlot();
std::optional<size_t> ExecutablePathSessionCapacityBound(size_t limit);
// Capture before Makefile evaluation mutates the process environment.
const std::string& InvocationEnvironmentIdentity();
const std::string& AdmissionEnvironmentIdentity();

using GlobMap = std::unordered_map<std::string, std::vector<std::string>>;

// Expand one make wildcard pattern.  The view need not be NUL terminated;
// callers commonly pass a token from WordScanner whose storage is followed by
// more words in the same string.
const GlobMap::mapped_type& Glob(std::string_view pat);

// Preload only literal existence checks. The caller must still use Glob to
// consume results in order, including after any intervening shell effects.
void PrimeLiteralGlobs(const std::vector<const std::string*>& patterns);

const GlobMap& GetAllGlobCache();

void ClearGlobCache();
// Forget live query results while retaining the invocation's observations.
void InvalidateGlobCache();
bool HasInconsistentGlobObservations();

#define HANDLE_EINTR(x)                  \
  ({                                     \
    int r;                               \
    do {                                 \
      r = (x);                           \
    } while (r == -1 && errno == EINTR); \
    r;                                   \
  })

#endif  // FILEUTIL_H_
