// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#ifndef GRAPH_OPTIMIZATION_H_
#define GRAPH_OPTIMIZATION_H_

#include <sys/stat.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "scoped_fd.h"

// The helper consumes argv starting at OUTPUT, followed by -- and the producer.
int WriteIfChanged(int argc, char** argv);

// Evaluated Makefiles can produce large, but valid, immutable graph objects
// (for example, a runtime recipe context containing many exported variables).
// Keep a larger explicit bound for those objects while retaining the smaller
// limit for graph stamps and other compact caches.
inline constexpr size_t kMaxGraphPayloadSize = 256 * 1024 * 1024;

// Cache payloads are bounded, versioned and checksummed. Missing, obsolete or
// corrupt records are misses. Publication never exposes a partial record.
struct GraphCacheIo {
  size_t read_bytes = 0;
  size_t checksum_bytes = 0;
  size_t written_bytes = 0;
  // Filled only when descriptor metadata is unchanged across the checked read.
  // This is an optional-cache publication token, never a content proof.
  std::string file_identity;
};
// Own one regular file for the entire checked read. Callers still verify
// their publication identity and reserve payload storage before reading.
class GraphCacheReader {
 public:
  explicit GraphCacheReader(const char* path);
  int fd() const { return fd_.get(); }
  const struct stat& before() const { return before_; }
  bool ReadHeader(size_t limit, GraphCacheIo* io = nullptr);
  size_t size() const { return size_; }
  bool ReadPayload(char* data, GraphCacheIo* io = nullptr);
  bool MatchesPayload(std::string_view expected);
  bool MatchesFile(std::string_view expected, bool raw);

 private:
  bool Read(char* data, size_t size, GraphCacheIo* io);
  bool Checksum(std::string_view payload) const;
  bool MatchesBytes(std::string_view expected);
  ScopedFd fd_;
  struct stat before_{};
  size_t remaining_ = 0, size_ = 0, checksum_size_ = 0;
  char checksum_[64];
};

bool ReadGraphCache(const std::string& path,
                    std::string* payload,
                    bool* sealed = nullptr,
                    GraphCacheIo* io = nullptr,
                    size_t max_payload = kMaxGraphPayloadSize);
// For callers with their own durability and publication protocol.
std::string EncodeGraphCache(std::string_view payload, std::string_view digest);
bool WriteGraphBytes(int fd, std::string_view data);
// Return the frame size written to a private file, or zero on failure.
size_t WriteGraphCacheFrame(int fd, std::string_view payload);
bool WriteGraphCache(const std::string& path, std::string_view payload);
// Same canonical wrapper/checksum and atomic rename, without copying payload
// pieces into an aggregate string. Pieces remain caller-owned through return.
bool WriteGraphCacheParts(const std::string& path,
                          const std::vector<std::string_view>& pieces,
                          GraphCacheIo* io = nullptr);
// Publish an immutable object. Hashes select names only; compare full bytes,
// and never replace a different object, even after a collision or corruption.
std::string PublishGraphObject(const std::string& base,
                               std::string_view payload,
                               bool raw = false);
// Compute the name and the canonical frame checksum in a single pass.
std::string PublishHashedGraphObject(const std::string& prefix,
                                     std::string_view payload);
// Name by prefix + digest. Only the last small encoding is memoized. Each
// publication still selects its collision slot against live, complete bytes.
std::string PublishRepeatedGraphObject(const std::string& prefix,
                                       std::string_view payload);
// Join the current publication barrier for a fully validated reused object or
// a newly created descriptor's directory. Without a batch, sync immediately.
void SyncPublishedGraphObject(const std::string& path, bool sealed);
void SyncGraphObjectDirectory(const std::string& path);
// Defer durability barriers while constructing an unpublished generation.
// Flush before publishing any graph that refers to these objects. Batches are
// bounded; abandoning one leaves only complete, unreferenced immutable files.
class GraphObjectBatch {
 public:
  explicit GraphObjectBatch(bool sync_payloads = true);
  ~GraphObjectBatch();
  GraphObjectBatch(const GraphObjectBatch&) = delete;
  GraphObjectBatch& operator=(const GraphObjectBatch&) = delete;
  void Add(const std::string& path);
  void AddDirectory(const std::string& path);
  void Flush();

 private:
  GraphObjectBatch* previous_;
  bool sync_payloads_;
  std::unordered_set<std::string> paths_;
  std::unordered_set<std::string> directories_;
};
inline void StoreGraphUint64(uint64_t value, char* data) {
  for (unsigned i = 0; i < 8; ++i)
    data[i] = static_cast<char>(value >> (8 * i));
}

template <class String>
void AppendGraphString(std::string_view value, String* data) {
  char length[8];
  StoreGraphUint64(value.size(), length);
  data->append(length, sizeof(length));
  if (!value.empty())
    data->append(value);
}
bool ConsumeGraphString(std::string_view* data, std::string* value);
bool ConsumeGraphStringView(std::string_view* data, std::string_view* value);
uint64_t GraphHash(std::string_view value);
std::string GraphDigest(std::string_view value);
// The first double is the mutable validation checkpoint. All structural stamp
// bytes are sealed; refreshes may update only that checkpoint.
bool SealGraphStamp(FILE* stream);
FILE* OpenGraphStamp(const std::string& path,
                     bool writable = false,
                     struct stat* opened = nullptr);

#endif
