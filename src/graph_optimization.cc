// Fork change (2026): always check persisted cache data on read.
// Return the pre-validation identity to callers refreshing the checkpoint.
// Sync independent object payloads concurrently before sealing a large batch.
// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.
#include "graph_optimization.h"
#include "stats.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "fileutil.h"
#include "flags.h"
#include "jobserver.h"
#include "log.h"
#include "process.h"
#include "session.h"

namespace {
constexpr size_t kMaxCacheSize = 64 * 1024 * 1024;
constexpr size_t kMaxGraphCacheFileSize = kMaxGraphPayloadSize + 128;
struct ObjectPublication {
  GraphObjectBatch* batch = nullptr;
};
enum class SyncResult { Done, NoDescriptor, Error };
SyncResult TrySyncObjectPath(const std::string& path, bool directory) {
  int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK |
                                  (directory ? O_DIRECTORY : 0));
  if (fd < 0)
    return errno == EMFILE || errno == ENFILE ? SyncResult::NoDescriptor
                                              : SyncResult::Error;
  struct stat metadata;
  const bool synced =
      fstat(fd, &metadata) == 0 &&
      (directory ? S_ISDIR(metadata.st_mode) : S_ISREG(metadata.st_mode)) &&
      fsync(fd) == 0;
  close(fd);
  return synced ? SyncResult::Done : SyncResult::Error;
}
void SyncObjectPath(const std::string& path, bool directory) {
  if (TrySyncObjectPath(path, directory) != SyncResult::Done)
    ERROR("cannot sync immutable graph object: %s", path.c_str());
}
std::string ObjectParent(const std::string& path) {
  const auto slash = path.rfind('/');
  return slash == std::string::npos ? "." : path.substr(0, slash ? slash : 1);
}
void SealObject(const std::string& path) {
  // Seal only after both bytes and the directory entry are durable. Losing
  // this permission update after a crash merely repeats the next barrier.
  // Objects are private immutable cache files; full bytes are still checked
  // on every reuse. Mutable success/read history never uses this convention.
  if (chmod(path.c_str(), 0400) != 0)
    ERROR("cannot seal immutable graph object: %s", path.c_str());
}

constexpr uint64_t kGraphHashSeed = UINT64_C(14695981039346656037);

uint64_t ExtendGraphHash(std::string_view value, uint64_t hash) {
  // This checksum detects damaged local cache records. It is not an identity
  // proof: users of hash-selected entries also compare the complete key.
  for (unsigned char c : value) {
    hash ^= c;
    hash *= UINT64_C(1099511628211);
  }
  return hash;
}

bool StampChecksum(FILE* stream, size_t length, uint64_t* checksum) {
  if (fseek(stream, sizeof(double), SEEK_SET) != 0)
    return false;
  uint64_t hash = kGraphHashSeed;
  char buffer[65536];
  while (length) {
    const size_t size = std::min(length, sizeof(buffer));
    if (fread(buffer, 1, size, stream) != size)
      return false;
    hash = ExtendGraphHash({buffer, size}, hash);
    length -= size;
  }
  *checksum = hash;
  return true;
}

// -1: comparison failed, 0: different bytes, 1: identical bytes.
int SameBytes(int first, int second) {
  char a[65536], b[65536];
  if (lseek(first, 0, SEEK_SET) < 0)
    return -1;
  for (;;) {
    ssize_t n = HANDLE_EINTR(read(first, a, sizeof(a)));
    if (n < 0)
      return -1;
    size_t offset = 0;
    while (offset < static_cast<size_t>(n)) {
      ssize_t m = HANDLE_EINTR(read(second, b + offset, n - offset));
      if (m < 0)
        return -1;
      if (m == 0)
        return 0;
      offset += m;
    }
    if (memcmp(a, b, n) != 0)
      return 0;
    if (n == 0) {
      const ssize_t remaining = HANDLE_EINTR(read(second, b, 1));
      return remaining < 0 ? -1 : remaining == 0 ? 1 : 0;
    }
  }
}
}  // namespace

bool WriteGraphBytes(int fd, std::string_view data) {
  while (!data.empty()) {
    ssize_t n = HANDLE_EINTR(write(fd, data.data(), data.size()));
    if (n <= 0) {
      if (!n)
        errno = EIO;
      return false;
    }
    data.remove_prefix(n);
  }
  return true;
}

uint64_t GraphHash(std::string_view value) {
  return ExtendGraphHash(value, kGraphHashSeed);
}

std::string GraphDigest(std::string_view value) {
  return std::to_string(GraphHash(value));
}

bool ConsumeGraphString(std::string_view* data, std::string* value) {
  std::string_view view;
  if (!ConsumeGraphStringView(data, &view))
    return false;
  value->assign(view);
  return true;
}

bool ConsumeGraphStringView(std::string_view* data, std::string_view* value) {
  if (data->size() < 8)
    return false;
  uint64_t length = 0;
  for (int i = 0; i < 8; ++i)
    length |= static_cast<uint64_t>(static_cast<unsigned char>((*data)[i]))
              << (8 * i);
  data->remove_prefix(8);
  if (length > data->size() || length > kMaxGraphPayloadSize)
    return false;
  *value = data->substr(0, length);
  data->remove_prefix(length);
  return true;
}

GraphCacheReader::GraphCacheReader(const char* path)
    : fd_(open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)) {
  if (fd() >= 0 && (fstat(fd(), &before_) != 0 || !S_ISREG(before_.st_mode) ||
                    before_.st_size < 0))
    close(fd_.release());
}

bool GraphCacheReader::Read(char* data, size_t size, GraphCacheIo* io) {
  if (size > remaining_)
    return false;
  remaining_ -= size;
  while (size) {
    const ssize_t count = HANDLE_EINTR(read(fd(), data, size));
    if (count <= 0)
      return false;
    if (io)
      io->read_bytes += count;
    data += count;
    size -= static_cast<size_t>(count);
  }
  return true;
}

bool GraphCacheReader::ReadHeader(size_t limit, GraphCacheIo* io) {
  if (fd() < 0 || static_cast<uint64_t>(before_.st_size) > limit + 128)
    return false;
  remaining_ = static_cast<size_t>(before_.st_size);
  auto length = [&](size_t maximum, size_t* result) {
    unsigned char bytes[8];
    if (!Read(reinterpret_cast<char*>(bytes), sizeof(bytes), io))
      return false;
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; ++i)
      value |= uint64_t(bytes[i]) << (8 * i);
    if (value > maximum || value > remaining_)
      return false;
    *result = static_cast<size_t>(value);
    return true;
  };
  size_t n;
  char magic[12];
  return length(sizeof(magic), &n) && Read(magic, n, io) &&
         std::string_view(magic, n) == "OMKTR_GRAPH1" &&
         length(sizeof(checksum_), &checksum_size_) &&
         Read(checksum_, checksum_size_, io) && length(limit, &size_) &&
         size_ == remaining_;
}

bool GraphCacheReader::Checksum(std::string_view payload) const {
  char text[32];
  const auto end = std::to_chars(text, text + sizeof(text), GraphHash(payload));
  return end.ec == std::errc{} &&
         std::string_view(text, end.ptr - text) ==
             std::string_view(checksum_, checksum_size_);
}

bool GraphCacheReader::ReadPayload(char* data, GraphCacheIo* io) {
  if (!Read(data, size_, io) || remaining_)
    return false;
  if (io)
    io->checksum_bytes += size_;
  return Checksum({data, size_});
}

bool GraphCacheReader::MatchesFile(std::string_view expected, bool raw) {
  if (!raw)
    return ReadHeader(expected.size()) && MatchesPayload(expected);
  if (fd() < 0 || static_cast<uint64_t>(before_.st_size) != expected.size())
    return false;
  remaining_ = expected.size();
  return MatchesBytes(expected);
}

bool GraphCacheReader::MatchesPayload(std::string_view expected) {
  return expected.size() == size_ && MatchesBytes(expected) &&
         Checksum(expected);
}

bool GraphCacheReader::MatchesBytes(std::string_view expected) {
  char buffer[4096];
  while (remaining_) {
    const size_t n = std::min(sizeof(buffer), remaining_);
    const size_t offset = expected.size() - remaining_;
    if (!Read(buffer, n, nullptr) ||
        memcmp(buffer, expected.data() + offset, n))
      return false;
  }
  return true;
}

bool ReadGraphCache(const std::string& path,
                    std::string* payload,
                    bool* sealed,
                    GraphCacheIo* io,
                    size_t max_payload) {
  max_payload = std::min(max_payload, kMaxGraphPayloadSize);
  if (io)
    io->file_identity.clear();
  if (sealed)
    *sealed = false;
  GraphCacheReader reader(path.c_str());
  if (!reader.ReadHeader(max_payload, io))
    return false;
  payload->resize(reader.size());
  if (!reader.ReadPayload(payload->data(), io))
    return false;
  if (io) {
    struct stat after;
    if (fstat(reader.fd(), &after) == 0 &&
        GetFileIdentityFromStat(reader.before()) ==
            GetFileIdentityFromStat(after))
      io->file_identity = GetFileIdentityFromStat(after);
  }
  if (sealed)
    *sealed = (reader.before().st_mode & 07777) == 0400;
  return true;
}

bool SealGraphStamp(FILE* stream) {
  struct stat metadata;
  if (fflush(stream) != 0 || fstat(fileno(stream), &metadata) != 0 ||
      !S_ISREG(metadata.st_mode) ||
      metadata.st_size < static_cast<off_t>(sizeof(double) + 4) ||
      static_cast<uint64_t>(metadata.st_size) > kMaxCacheSize - 8)
    return false;
  uint64_t checksum;
  if (!StampChecksum(stream, metadata.st_size - sizeof(double), &checksum) ||
      fseek(stream, 0, SEEK_END) != 0)
    return false;
  unsigned char bytes[8];
  for (size_t i = 0; i < sizeof(bytes); ++i)
    bytes[i] = checksum >> (i * 8);
  return fwrite(bytes, 1, sizeof(bytes), stream) == sizeof(bytes) &&
         fflush(stream) == 0;
}

FILE* OpenGraphStamp(const std::string& path,
                     bool writable,
                     struct stat* opened) {
  int fd = open(path.c_str(), (writable ? O_RDWR : O_RDONLY) | O_CLOEXEC |
                                  O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0)
    return nullptr;
  struct stat metadata;
  if (fstat(fd, &metadata) != 0 || !S_ISREG(metadata.st_mode) ||
      metadata.st_size < static_cast<off_t>(sizeof(double) + 4 + 8) ||
      static_cast<uint64_t>(metadata.st_size) > kMaxCacheSize) {
    close(fd);
    errno = EINVAL;
    return nullptr;
  }
  FILE* stream = fdopen(fd, writable ? "rb+" : "rb");
  if (!stream) {
    close(fd);
    return nullptr;
  }
  uint64_t checksum = 0, expected = 0;
  unsigned char bytes[8];
  double checkpoint;
  bool valid =
      fread(&checkpoint, sizeof(checkpoint), 1, stream) == 1 &&
      std::isfinite(checkpoint) && checkpoint > 0 &&
      StampChecksum(stream, metadata.st_size - sizeof(double) - 8, &checksum) &&
      fread(bytes, 1, sizeof(bytes), stream) == sizeof(bytes);
  if (valid)
    for (size_t i = 0; i < sizeof(bytes); ++i)
      expected |= static_cast<uint64_t>(bytes[i]) << (i * 8);
  if (!valid || checksum != expected || fseek(stream, 0, SEEK_SET) != 0) {
    fclose(stream);
    errno = EBADMSG;
    return nullptr;
  }
  if (opened)
    *opened = metadata;
  return stream;
}

std::string EncodeGraphCache(std::string_view payload,
                             std::string_view digest) {
  std::string bytes;
  AppendGraphString("OMKTR_GRAPH1", &bytes);
  AppendGraphString(digest, &bytes);
  AppendGraphString(payload, &bytes);
  return bytes;
}

namespace {
size_t WriteFrame(int fd,
                  const std::string_view* pieces,
                  size_t count,
                  GraphCacheIo* io,
                  const uint64_t* checksum = nullptr) {
  uint64_t hash = checksum ? *checksum : kGraphHashSeed;
  size_t length = 0;
  for (size_t i = 0; i < count; ++i) {
    length += pieces[i].size();
    if (!checksum)
      hash = ExtendGraphHash(pieces[i], hash);
  }
  if (io)
    io->checksum_bytes += length;
  constexpr std::string_view magic = "OMKTR_GRAPH1";
  char header[128];
  StoreGraphUint64(magic.size(), header);
  memcpy(header + 8, magic.data(), magic.size());
  char* digits = header + 16 + magic.size();
  const auto end = std::to_chars(digits, header + sizeof(header) - 8, hash);
  if (end.ec != std::errc{})
    return 0;
  StoreGraphUint64(end.ptr - digits, digits - 8);
  StoreGraphUint64(length, end.ptr);
  const std::string_view prefix(header, end.ptr + 8 - header);
  if (length > kMaxGraphCacheFileSize - prefix.size())
    return 0;
  auto piece = [&](size_t i) { return i ? pieces[i - 1] : prefix; };
  size_t index = 0, offset = 0;
  while (index <= count) {
    // POSIX guarantees at least 16 iovecs.
    struct iovec batch[16];
    size_t used = 0;
    for (size_t i = index; i <= count && used < 16; ++i) {
      const auto bytes = piece(i).substr(i == index ? offset : 0);
      if (!bytes.empty())
        batch[used++] = {const_cast<char*>(bytes.data()), bytes.size()};
    }
    if (!used)
      break;
    ssize_t written = HANDLE_EINTR(writev(fd, batch, used));
    if (written <= 0)
      return 0;
    if (io)
      io->written_bytes += written;
    size_t consumed = written;
    while (index <= count) {
      const size_t available = piece(index).size() - offset;
      if (consumed < available) {
        offset += consumed;
        break;
      }
      consumed -= available;
      ++index;
      offset = 0;
      if (!consumed)
        break;
    }
  }
  return prefix.size() + length;
}

bool WriteCacheFile(const std::string& path,
                    const std::string_view* pieces,
                    size_t count,
                    GraphCacheIo* io) {
  std::string temporary = path + ".tmp.XXXXXX";
  int fd = mkstemp(temporary.data());
  if (fd < 0)
    return false;
  bool ok = WriteFrame(fd, pieces, count, io) != 0;
  if (close(fd) != 0)
    ok = false;
  if (ok)
    ok = rename(temporary.c_str(), path.c_str()) == 0;
  unlink(temporary.c_str());
  return ok;
}

}  // namespace

size_t WriteGraphCacheFrame(int fd, std::string_view payload) {
  return payload.size() <= kMaxGraphCacheFileSize
             ? WriteFrame(fd, &payload, 1, nullptr)
             : 0;
}

bool WriteGraphCache(const std::string& path, std::string_view payload) {
  return payload.size() <= kMaxGraphCacheFileSize &&
         WriteCacheFile(path, &payload, 1, nullptr);
}

bool WriteGraphCacheParts(const std::string& path,
                          const std::vector<std::string_view>& pieces,
                          GraphCacheIo* io) {
  size_t length = 0;
  for (std::string_view piece : pieces) {
    if (piece.size() > kMaxGraphPayloadSize - length)
      return false;
    length += piece.size();
  }
  return WriteCacheFile(path, pieces.data(), pieces.size(), io);
}

GraphObjectBatch::GraphObjectBatch(bool sync_payloads)
    : previous_(SessionService<ObjectPublication>().batch),
      sync_payloads_(sync_payloads) {
  SessionService<ObjectPublication>().batch = this;
}
GraphObjectBatch::~GraphObjectBatch() {
  SessionService<ObjectPublication>().batch = previous_;
}
void GraphObjectBatch::Add(const std::string& path) {
  paths_.insert(path);
  if (paths_.size() >= 256)
    Flush();
}
void GraphObjectBatch::AddDirectory(const std::string& path) {
  directories_.insert(path);
  if (directories_.size() >= 256)
    Flush();
}
void GraphObjectBatch::Flush() {
  // All writes precede all barriers, letting the filesystem coalesce them.
  // Unsealed existing objects are included: another writer may just have
  // linked one, or abandoned a batch before making its objects durable.
  const bool parallel =
      sync_payloads_ && paths_.size() >= 64 && g_flags.num_jobs > 1;
  if (parallel) {
    // Join every file barrier before syncing any parent directory. Workers
    // only use private descriptors. Report failures on the session thread.
    std::vector<const std::string*> files;
    files.reserve(paths_.size());
    for (const auto& path : paths_)
      files.push_back(&path);
    RecordStatCounter("generation.parallel_object_syncs", files.size());
    std::vector<SyncResult> synced(files.size(), SyncResult::Error);
    VisitFileBatches(files.size(), 1, std::min(8, g_flags.num_jobs),
                     [&](size_t begin, size_t end) {
                       for (size_t i = begin; i < end; ++i)
                         synced[i] = TrySyncObjectPath(*files[i], false);
                     });
    for (size_t i = 0; i < files.size(); ++i) {
      if (synced[i] == SyncResult::Error)
        ERROR("cannot sync immutable graph object: %s", files[i]->c_str());
      if (synced[i] == SyncResult::NoDescriptor)
        SyncObjectPath(*files[i], false);
    }
  }
  for (const auto& path : paths_) {
    if (sync_payloads_ && !parallel)
      SyncObjectPath(path, false);
    directories_.insert(ObjectParent(path));
  }
  for (const auto& path : directories_)
    SyncObjectPath(path, true);
  for (const auto& path : paths_)
    SealObject(path);
  paths_.clear();
  directories_.clear();
}

void SyncPublishedGraphObject(const std::string& path, bool sealed) {
  if (sealed)
    return;
  if (auto* batch = SessionService<ObjectPublication>().batch) {
    batch->Add(path);
  } else {
    SyncObjectPath(path, false);
    SyncObjectPath(ObjectParent(path), true);
    SealObject(path);
  }
}
void SyncGraphObjectDirectory(const std::string& path) {
  if (auto* batch = SessionService<ObjectPublication>().batch)
    batch->AddDirectory(path);
  else
    SyncObjectPath(path, true);
}

std::string PublishRepeatedGraphObject(const std::string& prefix,
                                       std::string_view payload) {
  if (payload.size() > 64 * 1024)
    return PublishHashedGraphObject(prefix, payload);

  struct Encoding {
    std::string digest, frame;
    size_t size = 0;
  };
  auto& last = SessionService<Encoding>();
  // The payload is the final field. Never reuse a digest for different
  // bytes, even if only a late export or a scoped binding changed.
  if (!last.frame.empty() && last.size == payload.size() &&
      std::string_view(last.frame).substr(last.frame.size() - last.size) ==
          payload) {
    RecordStatCounter("recipe.definition_encoding_hits");
    RecordStatCounter("recipe.definition_encoding_bytes", payload.size());
  } else {
    auto digest = GraphDigest(payload);
    auto frame = EncodeGraphCache(payload, digest);
    last = {std::move(digest), std::move(frame), payload.size()};
  }
  // Compare even the header and checksum on disk. The raw publisher uses
  // the same collision order, no-follow reads and durability barrier.
  return PublishGraphObject(prefix + last.digest, last.frame, true);
}

static std::string PublishObject(const std::string& base,
                                 std::string_view payload,
                                 bool raw,
                                 const uint64_t* checksum) {
  std::string temporary;
  auto finish = [&](const std::string& path, bool sealed = false) {
    SyncPublishedGraphObject(path, sealed);
    return path;
  };
  bool sealed = false;
  auto matches = [&](const std::string& path) {
    GraphCacheReader reader(path.c_str());
    if (!reader.MatchesFile(payload, raw))
      return false;
    sealed = (reader.before().st_mode & 07777) == 0400;
    return true;
  };
  if (payload.size() > kMaxGraphPayloadSize)
    ERROR(
        "immutable graph object exceeds the %zu-byte size limit (%zu bytes): "
        "%s",
        kMaxGraphPayloadSize, payload.size(), base.c_str());
  for (size_t collision = 0; collision < 1024; ++collision) {
    const std::string path =
        base + (collision ? "." + std::to_string(collision) : "");
    if (matches(path)) {
      if (!temporary.empty())
        unlink(temporary.c_str());
      return finish(path, sealed);
    }
    struct stat metadata;
    if (lstat(path.c_str(), &metadata) == 0)
      continue;
    if (errno != ENOENT)
      break;
    if (temporary.empty()) {
      temporary = base + ".object-XXXXXX";
      int fd = mkstemp(temporary.data());
      if (fd < 0)
        break;
      bool written = raw ? WriteGraphBytes(fd, payload)
                         : WriteFrame(fd, &payload, 1, nullptr, checksum) != 0;
      if (close(fd) != 0)
        written = false;
      if (!written)
        break;
    }
    if (link(temporary.c_str(), path.c_str()) == 0) {
      unlink(temporary.c_str());
      return finish(path);
    }
    if (errno != EEXIST)
      break;
    // A concurrent publisher may have installed these exact bytes.
    if (matches(path)) {
      unlink(temporary.c_str());
      return finish(path, sealed);
    }
  }
  if (!temporary.empty())
    unlink(temporary.c_str());
  ERROR("cannot publish immutable graph object: %s", base.c_str());
  return {};
}

std::string PublishGraphObject(const std::string& base,
                               std::string_view payload,
                               bool raw) {
  return PublishObject(base, payload, raw, nullptr);
}

std::string PublishHashedGraphObject(const std::string& prefix,
                                     std::string_view payload) {
  // Name and frame use precisely the same bytes. Never trust a caller's
  // filename as a checksum or skip checking an existing object's contents.
  const uint64_t checksum = GraphHash(payload);
  return PublishObject(prefix + std::to_string(checksum), payload, false,
                       &checksum);
}

int WriteIfChanged(int argc, char** argv) {
  if (argc < 3 || strcmp(argv[1], "--") != 0) {
    fprintf(stderr,
            "usage: omktr --write-if-changed OUTPUT -- COMMAND [ARG...]\n");
    return 2;
  }
  const std::string output = argv[0];
  struct stat original;
  bool existed = lstat(output.c_str(), &original) == 0;
  if ((!existed && errno != ENOENT) ||
      (existed && !S_ISREG(original.st_mode))) {
    fprintf(stderr, "write-if-changed: output must be a regular file: %s\n",
            output.c_str());
    return 2;
  }
  std::string temporary = output + ".tmp.XXXXXX";
  int fd = mkstemp(temporary.data());
  if (fd < 0) {
    perror("write-if-changed: create temporary output");
    return 1;
  }
  fcntl(fd, F_SETFD, FD_CLOEXEC);
  const std::string original_identity = GetFileIdentity(output);
  mode_t mask = umask(0);
  umask(mask);
  // Keep unpublished bytes private. Set the final mode after producer writes,
  // which may otherwise clear set-user-ID and set-group-ID bits.
  const mode_t mode = existed ? original.st_mode & 07777 : 0666 & ~mask;
  ScopedBuildSignals signals;
  // A helper can be reached through an opaque recursive recipe, whose caller
  // lets its children acquire the shared slots. Treat the producer as one job;
  // an ordinary caller's inherited reservation avoids taking a second slot.
  const int job_token = AcquireKatiJobToken();
  if (const int interrupted = GetBuildSignal()) {
    close(fd);
    unlink(temporary.c_str());
    ReleaseKatiJobToken(job_token);
    return 128 + interrupted;
  }
  const char* fifo = getenv("KATI_JOBSERVER_FIFO");
  const bool forward_slot = (fifo != nullptr && *fifo != '\0') ||
                            getenv("KATI_JOBSERVER_RESERVED") != nullptr;
  pid_t child = fork();
  if (child == 0) {
    if (setpgid(0, 0) < 0)
      _exit(126);
    if (forward_slot &&
        setenv("KATI_JOBSERVER_RESERVED", job_token == -1 ? "0" : "1", 1) < 0)
      _exit(126);
    if (dup2(fd, STDOUT_FILENO) < 0)
      _exit(126);
    if (fd != STDOUT_FILENO)
      close(fd);
    else
      fcntl(fd, F_SETFD, 0);
    execvp(argv[2], argv + 2);
    perror("write-if-changed: execute producer");
    _exit(127);
  }
  int status = 0;
  if (child < 0) {
    status = 1;
  } else {
    setpgid(child, child);
    for (;;) {
      if (GetBuildSignal())
        kill(-child, GetBuildSignal());
      pid_t done = waitpid(child, &status, 0);
      if (done == child)
        break;
      if (done < 0 && errno != EINTR) {
        status = 1 << 8;
        break;
      }
    }
    status = GetBuildSignal()    ? 128 + GetBuildSignal()
             : WIFEXITED(status) ? WEXITSTATUS(status)
                                 : 128 + WTERMSIG(status);
  }
  if (status == 0) {
    if (fchmod(fd, mode) != 0) {
      perror("write-if-changed: preserve output mode");
      status = 1;
    } else {
      struct stat final;
      if (fstat(fd, &final) != 0 || (final.st_mode & 07777) != mode) {
        fprintf(stderr, "write-if-changed: cannot preserve output mode\n");
        status = 1;
      }
    }
  }
  if (status == 0) {
    // Refuse to replace a pathname changed by the producer or another writer.
    struct stat current;
    bool now_exists = lstat(output.c_str(), &current) == 0;
    if (GetFileIdentity(output) != original_identity || existed != now_exists ||
        (now_exists &&
         (!S_ISREG(current.st_mode) || current.st_dev != original.st_dev ||
          current.st_ino != original.st_ino))) {
      status = 1;
    } else {
      int previous = existed ? open(output.c_str(), O_RDONLY | O_NOFOLLOW) : -1;
      const int comparison =
          existed ? (previous < 0 ? -1 : SameBytes(fd, previous)) : 0;
      if (previous >= 0)
        close(previous);
      if (comparison < 0) {
        fprintf(stderr, "write-if-changed: cannot compare existing output\n");
        status = 1;
      } else if (comparison == 0 &&
                 rename(temporary.c_str(), output.c_str()) != 0) {
        perror("write-if-changed: publish output");
        status = 1;
      }
    }
  }
  close(fd);
  unlink(temporary.c_str());
  ReleaseKatiJobToken(job_token);
  return status;
}
