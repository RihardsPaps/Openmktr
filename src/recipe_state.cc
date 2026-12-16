// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include "recipe_state.h"

#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#include <algorithm>
#include <charconv>
#include <mutex>
#include <string_view>
#include <unordered_map>

#include "fileutil.h"
#include "graph_optimization.h"
#include "log.h"
#include "scoped_fd.h"
#include "session.h"
#include "strutil.h"

namespace {
constexpr size_t kPackLimit = 1024 * 1024;
constexpr size_t kRecordLimit = 256;
struct Publication {
  RecipeStateBatch* batch = nullptr;
};
struct Pack {
  Pack(ScopedFd fd, const struct stat& metadata)
      : fd(std::move(fd)),
        sealed((metadata.st_mode & 07777) == 0400),
        size(metadata.st_size),
        metadata(metadata) {}
  ScopedFd fd;
  bool sealed;
  size_t size;
  struct stat metadata;
};
struct RawProof {
  std::string path, link, pack_path, pack_identity;
};
bool NamedPackCurrent(const std::string& path, const std::string& identity) {
  struct stat metadata;
  return lstat(path.c_str(), &metadata) == 0 && S_ISREG(metadata.st_mode) &&
         GetFileIdentityFromStat(metadata) == identity;
}

std::shared_ptr<Pack> OpenPack(const std::string& path) {
  ScopedFd fd(
      open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
  struct stat st;
  if (fd.get() < 0 || fstat(fd.get(), &st) != 0 || !S_ISREG(st.st_mode) ||
      st.st_size < 0 || static_cast<uint64_t>(st.st_size) > kPackLimit)
    return {};
  return std::make_shared<Pack>(std::move(fd), st);
}
struct PackReaders {
  std::mutex mutex;
  std::unordered_map<std::string, std::shared_ptr<Pack>> files;
  std::shared_ptr<Pack> Open(const std::string& path) {
    std::lock_guard<std::mutex> lock(mutex);
    const auto found = files.find(path);
    if (found != files.end())
      return found->second;
    auto pack = OpenPack(path);
    if (!pack)
      return {};
    if (files.size() == 64)
      files.erase(files.begin());
    files.emplace(path, pack);
    return pack;
  }
};
bool Number(std::string_view value, size_t* result) {
  const auto parsed =
      std::from_chars(value.data(), value.data() + value.size(), *result);
  return !value.empty() && parsed.ec == std::errc() &&
         parsed.ptr == value.data() + value.size();
}
bool ParseDescriptor(const std::string& path,
                     std::string_view descriptor,
                     std::string* file,
                     size_t* offset,
                     size_t* size) {
  constexpr std::string_view magic = "omktr-p1:";
  if (!HasPrefix(descriptor, magic))
    return false;
  descriptor.remove_prefix(magic.size());
  const auto colon = descriptor.find(':');
  if (colon == std::string_view::npos)
    return false;
  const auto name = descriptor.substr(0, colon);
  if (!HasPrefix(name, ".pack-") || name.size() == 6 ||
      name.find_first_not_of("0123456789.", 6) != std::string_view::npos)
    return false;
  descriptor.remove_prefix(colon + 1);
  const auto separator = descriptor.find(':');
  if (separator == std::string_view::npos ||
      !Number(descriptor.substr(0, separator), offset) ||
      !Number(descriptor.substr(separator + 1), size) || *offset > kPackLimit ||
      *size > kPackLimit - *offset)
    return false;
  *file = std::string(Dirname(path)) + "/" + std::string(name);
  return true;
}

enum class RecordKind { Recipe, Inputs };

bool Read(const std::string& path,
          std::string* state,
          RecordKind kind,
          std::string* pack_path = nullptr,
          bool* sealed = nullptr,
          bool fresh = false,
          size_t* remaining_bytes = nullptr,
          RawProof* proof = nullptr) {
  // This private symlink is a descriptor, never a pathname to follow. Keep it
  // short, parse every field, and open only a regular pack in the same folder.
  char buffer[128];
  struct stat descriptor_before{};
  if (fresh && (lstat(path.c_str(), &descriptor_before) != 0 ||
                !S_ISLNK(descriptor_before.st_mode)))
    return false;
  const ssize_t length = readlink(path.c_str(), buffer, sizeof(buffer));
  if (length <= 0 || static_cast<size_t>(length) == sizeof(buffer))
    return false;
  std::string file;
  size_t offset, size;
  if (!ParseDescriptor(path, {buffer, static_cast<size_t>(length)}, &file,
                       &offset, &size))
    return false;
  if (remaining_bytes) {
    if (size > *remaining_bytes) {
      *remaining_bytes = 0;
      return false;
    }
    *remaining_bytes -= size;
  }
  const auto pack =
      fresh ? OpenPack(file) : SessionService<PackReaders>().Open(file);
  if (!pack || offset > pack->size || size > pack->size - offset)
    return false;
  state->resize(size);
  size_t read = 0;
  while (read < size) {
    const ssize_t n = HANDLE_EINTR(pread(pack->fd.get(), state->data() + read,
                                         size - read, offset + read));
    if (n <= 0)
      return false;
    read += n;
  }
  const size_t marker = path.rfind(".packed-") + 8;
  const auto end = path.find('.', marker);
  if (kind == RecordKind::Inputs) {
    std::string_view cursor(*state), format;
    if (!ConsumeGraphStringView(&cursor, &format) ||
        format != "ninja-inputs-v1")
      return false;
  } else if (!HasPrefix(*state, "OMKTR_RECIPE1\n")) {
    return false;
  }
  if (GraphDigest(*state) != path.substr(marker, end - marker))
    return false;
  if (fresh) {
    const std::string identity = GetFileIdentityFromStat(pack->metadata);
    struct stat after, descriptor_after;
    char named[sizeof(buffer)];
    if (fstat(pack->fd.get(), &after) != 0 ||
        GetFileIdentityFromStat(after) != identity ||
        !NamedPackCurrent(file, identity) ||
        readlink(path.c_str(), named, sizeof(named)) != length ||
        std::string_view(named, length) != std::string_view(buffer, length) ||
        lstat(path.c_str(), &descriptor_after) != 0 ||
        !S_ISLNK(descriptor_after.st_mode) ||
        GetFileIdentityFromStat(descriptor_after) !=
            GetFileIdentityFromStat(descriptor_before))
      return false;
    if (proof)
      *proof = {path, std::string(buffer, length), file, identity};
  }
  if (pack_path)
    *pack_path = file;
  if (sealed)
    *sealed = pack->sealed;
  return true;
}

bool ReadCurrentDescriptor(const RecipeDescriptorProof& proof,
                           const RecipePackProof& pack,
                           std::string* actual) {
  RawProof observed;
  bool sealed = false;
  size_t remaining = proof.state.size();
  return Read(proof.path, actual, RecordKind::Recipe, nullptr, &sealed, true,
              &remaining, &observed) &&
         sealed && *actual == proof.state && observed.link == proof.link &&
         observed.pack_path == pack.path;
}
}  // namespace

bool RecipeDescriptorCurrent(const RecipeDescriptorProof& proof,
                             const RecipePackProof& pack) {
  std::string file;
  size_t offset, size;
  if (!IsPackedRecipeState(proof.path) ||
      !ParseDescriptor(proof.path, proof.link, &file, &offset, &size) ||
      file != pack.path)
    return false;
  struct stat before{}, after{};
  char link[128];
  if (proof.link.empty() || proof.link.size() >= sizeof(link) ||
      lstat(proof.path.c_str(), &before) != 0 || !S_ISLNK(before.st_mode))
    return false;
  const ssize_t length = readlink(proof.path.c_str(), link, sizeof(link));
  return length == static_cast<ssize_t>(proof.link.size()) &&
         std::string_view(link, length) == proof.link &&
         lstat(proof.path.c_str(), &after) == 0 && S_ISLNK(after.st_mode) &&
         GetFileIdentityFromStat(after) == GetFileIdentityFromStat(before) &&
         NamedPackCurrent(pack.path, pack.identity);
}

bool RecipeDescriptorContentCurrent(const RecipeDescriptorProof& proof,
                                    const RecipePackProof& pack) {
  std::string actual;
  return ReadCurrentDescriptor(proof, pack, &actual);
}

bool IsPackedRecipeState(const std::string& path) {
  const auto marker = path.rfind(".packed-");
  return marker != std::string::npos && marker + 8 < path.size() &&
         path.find_first_not_of("0123456789.", marker + 8) == std::string::npos;
}
bool ReadNinjaInputs(const std::string& path, std::string* inputs) {
  if (!IsPackedRecipeState(path))
    return ReadGraphCache(path, inputs);
  return Read(path, inputs, RecordKind::Inputs);
}
bool ReadPackedRecipeState(const std::string& path,
                           std::string* state,
                           std::string* pack_path,
                           bool* sealed) {
  return Read(path, state, RecordKind::Recipe, pack_path, sealed);
}

bool ReadPackedRecipeStateFresh(const std::string& path,
                                std::string* state,
                                size_t* remaining_bytes,
                                bool* sealed) {
  return Read(path, state, RecordKind::Recipe, nullptr, sealed, true,
              remaining_bytes);
}

bool ReadPackedRecipeStateAuthorized(const std::string& path,
                                     std::string* state,
                                     const std::string& manifest,
                                     const std::string& identity) {
  constexpr uint64_t kManifestLimit = 16 * 1024 * 1024;
  GraphCacheReader reader(manifest.c_str());
  const int fd = reader.fd();
  if (fd < 0 || identity.empty() ||
      GetFileIdentityFromStat(reader.before()) != identity ||
      GetFileIdentity(manifest) != identity ||
      !reader.ReadHeader(kManifestLimit) || reader.size() < 16)
    return false;
  struct stat after{};
  const uint64_t file_size = static_cast<uint64_t>(reader.before().st_size);
  // The index is read selectively from the identity-checked manifest.
  const uint64_t payload_size = reader.size();
  const uint64_t payload = file_size - payload_size;
  auto read_at = [&](uint64_t offset, char* output, size_t size) {
    if (offset > file_size || size > file_size - offset)
      return false;
    while (size) {
      const ssize_t count = HANDLE_EINTR(pread(fd, output, size, offset));
      if (count <= 0)
        return false;
      offset += static_cast<size_t>(count);
      output += count;
      size -= static_cast<size_t>(count);
    }
    return true;
  };
  auto integer = [&](uint64_t offset, unsigned width, uint64_t* value) {
    unsigned char bytes[8];
    if (width > sizeof(bytes) ||
        !read_at(offset, reinterpret_cast<char*>(bytes), width))
      return false;
    *value = 0;
    for (unsigned i = 0; i < width; ++i)
      *value |= uint64_t(bytes[i]) << (8 * i);
    return true;
  };
  char trailer[4];
  uint64_t count, index;
  if (!read_at(payload + payload_size - 16, trailer, sizeof(trailer)) ||
      std::string_view(trailer, sizeof(trailer)) != "RDI1" ||
      !integer(payload + payload_size - 12, 4, &count) || count > 65536 ||
      !integer(payload + payload_size - 8, 8, &index) ||
      index > payload_size - 16 || count * 16 != payload_size - 16 - index)
    return false;
  auto frame = [&](uint64_t* cursor, size_t limit, std::string* output) {
    uint64_t size;
    if (*cursor > index || index - *cursor < 8 ||
        !integer(payload + *cursor, 8, &size))
      return false;
    *cursor += 8;
    if (size > limit || size > index - *cursor)
      return false;
    output->resize(static_cast<size_t>(size));
    if (!read_at(payload + *cursor, output->data(), output->size()))
      return false;
    *cursor += size;
    return true;
  };
  const uint64_t wanted = GraphHash(path);
  uint64_t low = 0, high = count;
  while (low < high) {
    const uint64_t middle = low + (high - low) / 2;
    uint64_t hash;
    if (!integer(payload + index + middle * 16, 8, &hash))
      return false;
    if (hash < wanted)
      low = middle + 1;
    else
      high = middle;
  }
  RecipeDescriptorProof expected;
  bool found = false;
  for (size_t collisions = 0; low < count && collisions < 1024;
       ++low, ++collisions) {
    uint64_t hash, cursor;
    if (!integer(payload + index + low * 16, 8, &hash) || hash != wanted)
      break;
    if (!integer(payload + index + low * 16 + 8, 8, &cursor) ||
        !frame(&cursor, PATH_MAX - 1, &expected.path))
      return false;
    if (expected.path != path)
      continue;
    std::string number;
    if (!frame(&cursor, 127, &expected.link) || !frame(&cursor, 20, &number) ||
        !Number(number, &expected.pack) ||
        !frame(&cursor, kPackLimit, &expected.state))
      return false;
    found = true;
    break;
  }
  if (!found)
    return false;
  uint64_t cursor = 0;
  std::string version, number;
  size_t pack_count;
  if (!frame(&cursor, 64, &version) ||
      version != "recipe-descriptor-manifest-v3" ||
      !frame(&cursor, 20, &number) || !Number(number, &pack_count) ||
      pack_count > 65536 || expected.pack >= pack_count)
    return false;
  RecipePackProof pack;
  for (size_t i = 0; i <= expected.pack; ++i)
    if (!frame(&cursor, PATH_MAX - 1, &pack.path) ||
        !frame(&cursor, 256, &pack.identity))
      return false;
  std::string actual;
  if (!ReadCurrentDescriptor(expected, pack, &actual) ||
      fstat(fd, &after) != 0 || GetFileIdentityFromStat(after) != identity ||
      GetFileIdentity(manifest) != identity)
    return false;
  *state = std::move(actual);
  return true;
}

struct RecipeStateBatch::Impl {
  struct Range {
    size_t offset, size;
  };
  std::string directory, bytes;
  std::unordered_map<std::string, Range> pending;
  bool fresh_pending = false;
  RecordKind kind = RecordKind::Recipe;
  bool check_retained_packs = false;
  size_t proof_bytes = 0;
  size_t pending_proof_bytes = 0;
  struct PendingProof {
    std::string path, state;
    size_t charge;
  };
  std::vector<PendingProof> pending_proofs;
  RecipeDescriptorAuthority authority;
  std::unordered_map<std::string, size_t> retained_packs, retained_descriptors;

  bool RetainPack(const RawProof& proof, std::string state) {
    const auto existing = retained_descriptors.find(proof.path);
    if (existing != retained_descriptors.end()) {
      const auto& descriptor = authority.descriptors[existing->second];
      const auto& pack = authority.packs[descriptor.pack];
      return descriptor.link == proof.link && descriptor.state == state &&
             pack.path == proof.pack_path &&
             pack.identity == proof.pack_identity;
    }
    const auto& path = proof.pack_path;
    const auto& identity = proof.pack_identity;
    const auto found = retained_packs.find(path);
    if (found != retained_packs.end() &&
        authority.packs[found->second].identity != identity)
      return false;
    constexpr size_t kProofLimit = 16 * 1024 * 1024 - kPackLimit - 4096;
    size_t bytes = 2 * proof.path.capacity() + proof.link.capacity() +
                   state.capacity() + sizeof(RecipeDescriptorProof) + 128;
    if (found == retained_packs.end())
      bytes += 2 * path.capacity() + identity.capacity() +
               sizeof(RecipePackProof) + 128;
    if (pending_proof_bytes > kProofLimit - proof_bytes ||
        bytes > kProofLimit - proof_bytes - pending_proof_bytes)
      return false;
    size_t pack;
    if (found == retained_packs.end()) {
      pack = authority.packs.size();
      authority.packs.push_back({path, identity});
      retained_packs.emplace(path, pack);
    } else {
      pack = found->second;
    }
    retained_descriptors.emplace(proof.path, authority.descriptors.size());
    authority.descriptors.push_back(
        {proof.path, proof.link, std::move(state), pack});
    proof_bytes += bytes;
    return true;
  }

  void Flush() {
    if (pending.empty())
      return;
    const std::string pack = PublishGraphObject(
        directory + "/.pack-" + GraphDigest(bytes), bytes, true);
    size_t remaining_bytes = 16 * 1024 * 1024;
    for (const auto& [path, range] : pending) {
      const std::string descriptor = "omktr-p1:" + std::string(Basename(pack)) +
                                     ":" + std::to_string(range.offset) + ":" +
                                     std::to_string(range.size);
      if (symlink(descriptor.c_str(), path.c_str()) != 0) {
        // A competing publisher is acceptable only when all bytes agree.
        std::string existing, existing_pack;
        RawProof proof;
        bool sealed = false;
        if (errno != EEXIST ||
            !Read(path, &existing, kind, &existing_pack, &sealed,
                  fresh_pending || check_retained_packs,
                  fresh_pending ? &remaining_bytes : nullptr,
                  check_retained_packs ? &proof : nullptr) ||
            existing !=
                std::string_view(bytes).substr(range.offset, range.size) ||
            (check_retained_packs &&
             (!sealed || !RetainPack(proof, std::move(existing)))))
          ERROR("cannot publish immutable recipe descriptor: %s", path.c_str());
        SyncPublishedGraphObject(existing_pack, sealed);
      } else if (check_retained_packs) {
        constexpr size_t kPendingProofLimit =
            16 * 1024 * 1024 - kPackLimit - 4096;
        const size_t needed =
            2 * path.size() + 2 * range.size + 2 * sizeof(PendingProof) + 128;
        if (proof_bytes > kPendingProofLimit - pending_proof_bytes ||
            needed > kPendingProofLimit - pending_proof_bytes - proof_bytes)
          ERROR("required recipe descriptors exceed draft budget");
        pending_proofs.push_back({path,
                                  std::string(std::string_view(bytes).substr(
                                      range.offset, range.size)),
                                  0});
        auto& pending_proof = pending_proofs.back();
        pending_proof.charge = pending_proof.path.capacity() +
                               pending_proof.state.capacity() +
                               2 * sizeof(PendingProof) + 128;
        if (pending_proof.charge >
            kPendingProofLimit - pending_proof_bytes - proof_bytes)
          ERROR("required recipe descriptors exceed draft budget");
        pending_proof_bytes += pending_proof.charge;
      }
    }
    SyncGraphObjectDirectory(directory);
    pending.clear();
    bytes.clear();
    fresh_pending = false;
  }
  std::string Publish(const std::string& owner,
                      std::string_view state,
                      bool fresh = false) {
    const std::string parent(Dirname(owner));
    if (parent != directory || pending.size() == kRecordLimit ||
        state.size() > kPackLimit - bytes.size()) {
      Flush();
      directory = parent;
    }
    const std::string base = owner + ".packed-" + GraphDigest(state);
    size_t remaining_bytes = 16 * 1024 * 1024;
    for (size_t collision = 0; collision < 1024; ++collision) {
      const std::string path =
          base + (collision ? "." + std::to_string(collision) : "");
      const auto found = pending.find(path);
      if (found != pending.end()) {
        if (std::string_view(bytes).substr(found->second.offset,
                                           found->second.size) == state) {
          fresh_pending |= fresh;
          return path;
        }
        continue;
      }
      std::string previous, pack;
      RawProof proof;
      bool sealed = false;
      if (Read(path, &previous, kind, &pack, &sealed,
               fresh || check_retained_packs,
               fresh ? &remaining_bytes : nullptr,
               check_retained_packs ? &proof : nullptr) &&
          previous == state) {
        if (check_retained_packs && !sealed)
          continue;
        if (check_retained_packs && !RetainPack(proof, std::move(previous)))
          ERROR(
              "cannot retain changed or over-budget immutable recipe pack: %s",
              pack.c_str());
        SyncPublishedGraphObject(pack, sealed);
        // A crash may have left a complete descriptor whose directory entry
        // was never synced, even if its previously published pack was sealed.
        SyncGraphObjectDirectory(parent);
        return path;
      }
      if (fresh && !remaining_bytes)
        return {};
      char link[1];
      if (readlink(path.c_str(), link, sizeof(link)) >= 0 || errno != ENOENT)
        continue;
      // The retained path was required to exist at preflight. If it vanished
      // after the one-way boundary, abort instead of creating new pack work.
      if (fresh)
        return {};
      pending.emplace(path, Range{bytes.size(), state.size()});
      fresh_pending |= fresh;
      bytes += state;
      return path;
    }
    ERROR("cannot publish immutable recipe state: %s", base.c_str());
    return {};
  }
};
RecipeStateBatch::RecipeStateBatch(bool check_retained_packs)
    : impl_(std::make_unique<Impl>()),
      previous_(SessionService<Publication>().batch) {
  impl_->check_retained_packs = check_retained_packs;
  SessionService<Publication>().batch = this;
}
RecipeStateBatch::~RecipeStateBatch() {
  SessionService<Publication>().batch = previous_;
}
void RecipeStateBatch::Flush() {
  impl_->Flush();
  if (inputs_)
    inputs_->Flush();
}

std::string RecipeStateBatch::PublishInputs(const std::string& directory,
                                            std::string_view inputs) {
  auto* batch = SessionService<Publication>().batch;
  if (!batch || inputs.size() > kPackLimit)
    return PublishGraphObject(directory + "/" + GraphDigest(inputs), inputs);
  // Use separate bounded packs so alternating between recipe identities and
  // prerequisite lists never forces either directory to flush early.
  if (!batch->inputs_) {
    batch->inputs_ = std::make_unique<Impl>();
    batch->inputs_->kind = RecordKind::Inputs;
  }
  return batch->inputs_->Publish(directory + "/inputs", inputs);
}
bool RecipeStateBatch::FinalizeRequiredDescriptors() {
  for (auto& pending : impl_->pending_proofs) {
    std::string actual;
    RawProof proof;
    bool sealed = false;
    if (!Read(pending.path, &actual, RecordKind::Recipe, nullptr, &sealed, true,
              nullptr, &proof) ||
        !sealed || actual != pending.state)
      return false;
    impl_->pending_proof_bytes -=
        pending.charge - 2 * sizeof(Impl::PendingProof);
    std::string().swap(pending.path);
    std::string().swap(pending.state);
    if (!impl_->RetainPack(proof, std::move(actual)))
      return false;
  }
  std::vector<Impl::PendingProof>().swap(impl_->pending_proofs);
  impl_->pending_proof_bytes = 0;
  return true;
}
bool RecipeStateBatch::RetainedPacksCurrent() const {
  for (const auto& proof : impl_->authority.descriptors)
    if (proof.pack >= impl_->authority.packs.size() ||
        !RecipeDescriptorCurrent(proof, impl_->authority.packs[proof.pack]))
      return false;
  return true;
}
RecipeDescriptorAuthority RecipeStateBatch::TakeRequiredDescriptors() {
  std::sort(impl_->authority.descriptors.begin(),
            impl_->authority.descriptors.end(),
            [](const auto& a, const auto& b) { return a.path < b.path; });
  impl_->authority.charged_bytes = impl_->proof_bytes;
  return std::move(impl_->authority);
}

std::string PublishNinjaRecipeState(const std::string& owner,
                                    std::string_view state) {
  auto* batch = SessionService<Publication>().batch;
  if (batch && state.size() <= kPackLimit)
    return batch->impl_->Publish(owner, state);
  return PublishGraphObject(owner + ".version-" + GraphDigest(state), state,
                            true);
}

std::string PublishNinjaRecipeStateFresh(const std::string& owner,
                                         std::string_view state) {
  auto* batch = SessionService<Publication>().batch;
  if (!batch || state.size() > kPackLimit)
    return {};
  return batch->impl_->Publish(owner, state, true);
}
