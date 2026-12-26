// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include "generation.h"
#include <fcntl.h>
#include <limits.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif
#include <unistd.h>
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <map>
#include <new>
#include <set>
#include "capsule_admission.h"
#include "reuse_attribution.h"

#include "fileutil.h"
#include "flags.h"
#include "graph_capsule.h"
#include "graph_optimization.h"
#include "log.h"
#include "scoped_fd.h"
#include "session.h"
#include "stats.h"
#include "timeutil.h"

namespace fs = std::filesystem;
namespace {
struct GenerationState {
  std::string directory;
  const GenerationTransaction* writer = nullptr;
  std::string published_directory, published_manifest_identity;
  bool capture_receipt = false;
  GenerationPublicationPhase* publication_phase = nullptr;
};
struct ComponentOriginCatalog {
  struct Entry {
    std::array<char, 256> name{};
    uint16_t length = 0;
    std::shared_ptr<BoundedComponentOrigins> origins;
  };
  std::array<Entry, 256> entries{};
  size_t count = 0;
  bool Contains(std::string_view name) const {
    for (size_t i = 0; i < count; ++i)
      if (std::string_view(entries[i].name.data(), entries[i].length) == name)
        return true;
    return false;
  }
  bool Insert(std::string_view name,
              std::shared_ptr<BoundedComponentOrigins> value) {
    if (!value || name.empty() || name.size() > 255 ||
        count == entries.size() || Contains(name))
      return false;
    auto& entry = entries[count++];
    memcpy(entry.name.data(), name.data(), name.size());
    entry.length = static_cast<uint16_t>(name.size());
    entry.origins = std::move(value);
    return true;
  }
  void Erase(std::string_view name) {
    for (size_t i = 0; i < count; ++i) {
      if (std::string_view(entries[i].name.data(), entries[i].length) != name)
        continue;
      entries[i] = std::move(entries[--count]);
      entries[count] = {};
      return;
    }
  }
};
struct OwnedEmissionSupport {
  bool checked = false;
  bool supported = false;
};
using EmissionReservation = capsule_arena::ComponentSnapshot::Reservation;
using EmissionBudget = capsule_arena::ComponentSnapshot::Budget;
struct EmissionGenerationState {
  bool examined = false;
  std::string previous;
  std::shared_ptr<const GenerationAdviceOwner> owner;
  std::shared_ptr<EmissionReservation> index_charge;
  std::map<std::string, std::string> identities;
  struct Staged {
    std::shared_ptr<EmissionReservation> charge;
    std::string identity, seal;
    size_t bytes = 0;
  };
  std::map<std::string, Staged, std::less<>> staged;
  size_t staged_bytes = 0;
};
constexpr char kEmissionManifest[] = ".omktr-shard-manifest";
constexpr char kRecipeDescriptorManifest[] = ".omktr-recipe-descriptors";
constexpr size_t kRecipeDescriptorManifestLimit = 16 * 1024 * 1024;
// Validate and publish the same ordered index one block at a time.
template <class Write>
bool EncodeRecipeIndex(std::vector<std::pair<uint64_t, uint64_t>> entries,
                       uint64_t offset,
                       Write write) {
  std::sort(entries.begin(), entries.end());
  size_t collisions = 0;
  uint64_t previous = 0;
  char block[16];
  for (const auto& [hash, position] : entries) {
    collisions = collisions && hash == previous ? collisions + 1 : 1;
    if (collisions > 1024)
      return false;
    previous = hash;
    StoreGraphUint64(hash, block);
    StoreGraphUint64(position, block + 8);
    if (!write(std::string_view(block, sizeof(block))))
      return false;
  }
  memcpy(block, "RDI1", 4);
  for (unsigned i = 0; i < 4; ++i)
    block[4 + i] = static_cast<char>(entries.size() >> (8 * i));
  StoreGraphUint64(offset, block + 8);
  return write(std::string_view(block, sizeof(block)));
}
constexpr off_t kEmissionFileLimit = 1024 * 1024;
constexpr size_t kEmissionFiles = 1024;
constexpr size_t kEmissionBytes = 256 * 1024 * 1024;
constexpr size_t kEmissionManifestLimit = 512 * 1024;
std::shared_ptr<EmissionReservation> ReserveEmission(
    const std::shared_ptr<EmissionBudget>& budget,
    size_t capacity) {
  auto reservation = budget->Reserve(capacity);
  return reservation && reservation->bytes() == capacity ? reservation
                                                         : nullptr;
}
std::optional<size_t> RoundedEmissionBytes(size_t bytes) {
  const long value = sysconf(_SC_PAGESIZE);
  if (value <= 0 || bytes > SIZE_MAX - (value - 1))
    return {};
  const size_t page = value;
  return ((bytes + page - 1) / page) * page;
}
std::optional<size_t> EmissionArtifactSize(const std::string& path,
                                           std::string_view identity,
                                           size_t limit) {
  struct stat st;
  if (lstat(path.c_str(), &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
      static_cast<uint64_t>(st.st_size) > limit + 128 ||
      GetFileIdentityFromStat(st) != identity)
    return {};
  return static_cast<size_t>(st.st_size);
}
bool EmissionFileName(std::string_view name) {
  constexpr std::string_view prefix = ".omktr-emission-";
  if (name.size() <= prefix.size() || name.size() > 100 ||
      name.substr(0, prefix.size()) != prefix)
    return false;
  for (char c : name.substr(prefix.size()))
    if (!(c == '-' || (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z')))
      return false;
  return true;
}
struct AdviceState {
  int lease = -1;
  int referenced_lease = -1;
  bool selected = false;
  std::string directory, manifest_identity;
  // Optional bounded references may use this only if validation observed the
  // same manifest on both sides and the selected directory belongs to Root().
  std::string selected_manifest_identity;
  bool selected_reference_eligible = false;
  std::map<std::string, std::string> identities;
  std::shared_ptr<const GenerationAdviceOwner> owner;
  std::string referenced_directory;
  std::string referenced_graph_name;
  std::string referenced_manifest_identity;
  std::map<std::string, std::string> referenced_identities;
  std::shared_ptr<const GenerationAdviceOwner> referenced_owner;
  struct Staged {
    std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation> charge;
    std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>
        origin_charge;
    std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>
        origin_validation_charge;
    std::string bytes;
    Staged(std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation> c,
           std::string b)
        : charge(std::move(c)), bytes(std::move(b)) {}
    Staged(Staged&&) = default;
    Staged& operator=(Staged&& other) {
      bytes = std::move(other.bytes);
      origin_validation_charge = std::move(other.origin_validation_charge);
      origin_charge = std::move(other.origin_charge);
      charge = std::move(other.charge);
      return *this;
    }
  };
  std::map<std::string, Staged, std::less<>> staged;
  struct Retained {
    std::string source, identity, stable_identity;
    std::shared_ptr<const std::string> payload;
  };
  std::map<std::string, Retained, std::less<>> retained;
  std::shared_ptr<ComponentOriginCatalog> component_origins;
  struct CheckedAtomParent {
    GenerationAtomParent reference;
    std::function<bool()> current;
  };
  std::map<std::string, CheckedAtomParent, std::less<>> atom_parents;
  struct StreamedFile {
    StreamedFile() = default;
    StreamedFile(const StreamedFile&) = delete;
    StreamedFile& operator=(const StreamedFile&) = delete;
    ~StreamedFile() {
      if (fd >= 0)
        close(fd);
    }
    int fd = -1;
    struct stat identity{};
  };
  struct Streamed {
    explicit Streamed(
        std::shared_ptr<capsule_arena::MappedReservationMemoryResource> owner,
        std::string_view selected_directory)
        : resource(std::move(owner)),
          directory(selected_directory, resource.get()),
          entries(resource.get()) {}
    std::shared_ptr<capsule_arena::MappedReservationMemoryResource> resource;
    std::pmr::string directory;
    std::pmr::map<std::pmr::string, StreamedFile, std::less<>> entries;
    bool valid = true;
  };
  std::shared_ptr<Streamed> streamed;
  StreamedAdviceTestHook streamed_test_hook = nullptr;
  ~AdviceState() {
    if (lease >= 0)
      close(lease);
    if (referenced_lease >= 0)
      close(referenced_lease);
  }
};
bool HasStreamedAdvice(const AdviceState& state, std::string_view name) {
  return state.streamed && state.streamed->entries.count(name);
}

bool ArtifactPath(std::string_view directory,
                  std::string_view name,
                  char (&path)[PATH_MAX]) {
  if (directory.size() >= PATH_MAX ||
      name.size() >= PATH_MAX - directory.size() - 1)
    return false;
  memcpy(path, directory.data(), directory.size());
  path[directory.size()] = '/';
  memcpy(path + directory.size() + 1, name.data(), name.size());
  path[directory.size() + 1 + name.size()] = '\0';
  return true;
}

std::array<uint64_t, 8> ObservationFileIdentity(const struct stat& st) {
#if defined(__APPLE__)
  const auto mt = st.st_mtimespec, ct = st.st_ctimespec;
#else
  const auto mt = st.st_mtim, ct = st.st_ctim;
#endif
  return {static_cast<uint64_t>(st.st_dev),  static_cast<uint64_t>(st.st_ino),
          static_cast<uint64_t>(st.st_mode), static_cast<uint64_t>(st.st_size),
          static_cast<uint64_t>(mt.tv_sec),  static_cast<uint64_t>(mt.tv_nsec),
          static_cast<uint64_t>(ct.tv_sec),  static_cast<uint64_t>(ct.tv_nsec)};
}

bool SameStreamedIdentity(const struct stat& current,
                          const struct stat& expected) {
  return S_ISREG(current.st_mode) && current.st_nlink == 1 &&
         ObservationFileIdentity(current) == ObservationFileIdentity(expected);
}
bool StreamedAdviceMatches(std::string_view directory,
                           std::string_view name,
                           const AdviceState::StreamedFile& file) {
  char path[PATH_MAX];
  if (file.fd < 0 || directory.empty() || !ArtifactPath(directory, name, path))
    return false;
  struct stat descriptor, named;
  return fstat(file.fd, &descriptor) == 0 &&
         SameStreamedIdentity(descriptor, file.identity) &&
         lstat(path, &named) == 0 && SameStreamedIdentity(named, descriptor);
}
void DiscardStreamedAdvice(AdviceState* state, std::string_view name) {
  if (!state->streamed)
    return;
  auto& streamed = *state->streamed;
  const auto item = streamed.entries.find(name);
  if (item == streamed.entries.end())
    return;
  const auto& generation = SessionService<GenerationState>();
  char path[PATH_MAX];
  if (!generation.writer ||
      std::string_view(streamed.directory) !=
          std::string_view(generation.writer->directory()) ||
      !ArtifactPath(streamed.directory, name, path) ||
      (state->streamed_test_hook &&
       !state->streamed_test_hook(StreamedAdviceTestPhase::kBeforeDiscard, path,
                                  item->second.fd)) ||
      !StreamedAdviceMatches(streamed.directory, name, item->second) ||
      (unlink(path) != 0 && errno != ENOENT)) {
    streamed.valid = false;
    return;
  }
  streamed.entries.erase(item);
  if (streamed.entries.empty() && streamed.valid)
    state->streamed.reset();
}
std::string OutputDirectory() {
  return g_flags.ninja_dir ? g_flags.ninja_dir : ".";
}
std::string Suffix() {
  return g_flags.ninja_suffix ? g_flags.ninja_suffix : "";
}
bool AdviceChunk(std::string_view name) {
  if (EmissionFileName(name))
    return true;
  return (name.compare(0, 14, ".kati_resolved") == 0 ||
          name.compare(0, 14, ".kati_capsules") == 0) &&
         name.find(".chunk-") != std::string::npos &&
         name.find('/') == std::string::npos;
}
bool StrictAdviceChunk(std::string_view name) {
  return AdviceChunk(name) &&
         (name.find(".chunk-paged-") != std::string::npos ||
          name.find(".chunk-atom-") != std::string::npos);
}
bool GraphReferenceName(std::string_view name) {
  return StrictAdviceChunk(name) && name.size() >= 4 &&
         name.substr(name.size() - 4) == "-ref";
}
struct GraphReference {
  std::string generation, name, manifest_identity, graph_identity;
};
bool ValidGenerationName(std::string_view name) {
  if (name.size() < 3 || name.size() > 80 || name.compare(0, 2, "g-"))
    return false;
  for (char c : name)
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '-' || c == '_'))
      return false;
  return true;
}
bool ParseGraphReference(std::string_view bytes, GraphReference* out) {
  std::string schema;
  if (!ConsumeGraphString(&bytes, &schema) || schema != "graph-reference-v1" ||
      !ConsumeGraphString(&bytes, &out->generation) ||
      !ConsumeGraphString(&bytes, &out->name) ||
      !ConsumeGraphString(&bytes, &out->manifest_identity) ||
      !ConsumeGraphString(&bytes, &out->graph_identity) || !bytes.empty() ||
      !ValidGenerationName(out->generation) || out->name.size() > 255 ||
      !StrictAdviceChunk(out->name) ||
      out->name.find(".chunk-paged-") == std::string::npos ||
      out->name.size() < 9 ||
      out->name.compare(out->name.size() - 9, 9, "-manifest") != 0 ||
      out->manifest_identity.empty() || out->graph_identity.empty())
    return false;
  return true;
}
// Adding/removing a hard link changes ctime, even without a content mutation.
// Immutable chunks using this identity also verify their content.
std::string StableAdviceIdentity(const struct stat& st) {
  std::string identity = "immutable-advice-v1";
  for (const auto& field :
       {std::to_string(st.st_dev), std::to_string(st.st_ino),
        std::to_string(st.st_size), std::to_string(st.st_mode),
        std::to_string(st.st_mtim.tv_sec), std::to_string(st.st_mtim.tv_nsec)})
    AppendGraphString(field, &identity);
  return identity;
}
constexpr size_t kComponentOriginLimit = 64 * 1024;
constexpr size_t kComponentOriginScratch = 1024 * 1024;
constexpr unsigned kComponentOriginDepth = 8;

bool HasComponentOriginSuffix(const std::string& name) {
  constexpr std::string_view suffix = ".chunk-paged-component-origins";
  return StrictAdviceChunk(name) && name.size() >= suffix.size() &&
         std::string_view(name).substr(name.size() - suffix.size()) == suffix;
}
std::string AtomParentName(std::string_view graph) {
  constexpr std::string_view suffix = ".chunk-paged-manifest";
  if (graph.size() <= suffix.size() ||
      graph.substr(graph.size() - suffix.size()) != suffix)
    return {};
  return std::string(graph.substr(0, graph.size() - 8)) + "atom-parent";
}
bool AtomParentArtifact(std::string_view name) {
  constexpr std::string_view suffix = ".chunk-paged-atom-parent";
  return name.size() > suffix.size() &&
         name.substr(name.size() - suffix.size()) == suffix;
}
bool ReadGraphParent(const std::string& ref_source,
                     std::string_view expected_identity,
                     GraphReference* ref) {
  std::string bytes;
  GraphCacheIo io;
  return !expected_identity.empty() &&
         ReadGraphCache(ref_source, &bytes, nullptr, &io, 8192) &&
         io.file_identity == expected_identity &&
         GetFileIdentity(ref_source) == expected_identity &&
         ParseGraphReference(bytes, ref) &&
         AtomParentName(ref->name) == fs::path(ref_source).filename().string();
}
bool ComponentArtifactName(std::string_view name) {
  const size_t part = name.rfind(".chunk-paged-component-");
  return part != std::string_view::npos && name.size() < 256 &&
         name.find('/') == std::string_view::npos &&
         name.find('\\') == std::string_view::npos &&
         name.find('\0') == std::string_view::npos &&
         name.substr(0, 14) == ".kati_capsules" && part + 23 < name.size() &&
         name.size() - (part + 23) <= 3 &&
         name.find_first_not_of("0123456789", part + 23) ==
             std::string_view::npos;
}
template <class Origin>
bool ComponentOriginFields(std::string_view name, const Origin& origin) {
  return ComponentArtifactName(name) &&
         ComponentArtifactName(origin.artifact) &&
         name.substr(0, name.rfind('-')) ==
             std::string_view(origin.artifact)
                 .substr(0, origin.artifact.rfind('-')) &&
         ValidGenerationName(origin.generation) &&
         !origin.manifest_identity.empty() &&
         origin.manifest_identity.size() <= 512 &&
         !origin.file_identity.empty() && origin.file_identity.size() <= 512 &&
         origin.payload_bytes && origin.payload_bytes <= 2 * 1024 * 1024 &&
         origin.depth < kComponentOriginDepth;
}
// Only the loader needs owning strings. Validation reads at most eight rows
// directly from the checked catalog, including under a sealed PMR budget.
template <class Visit>
bool VisitComponentOrigins(std::string_view bytes, Visit visit) {
  std::string_view version;
  if (bytes.size() > kComponentOriginLimit ||
      !ConsumeGraphStringView(&bytes, &version) ||
      version != "component-origins-v1")
    return false;
  auto number = [&](unsigned* value) {
    std::string_view field;
    if (!ConsumeGraphStringView(&bytes, &field))
      return false;
    const auto parsed =
        std::from_chars(field.data(), field.data() + field.size(), *value);
    return parsed.ec == std::errc() &&
           parsed.ptr == field.data() + field.size();
  };
  std::array<std::string_view, 8> names;
  size_t count = 0;
  while (!bytes.empty()) {
    struct {
      std::string_view generation, artifact, manifest_identity, file_identity;
      unsigned payload_bytes, depth;
    } origin;
    std::string_view name;
    if (count == names.size() || !ConsumeGraphStringView(&bytes, &name) ||
        !ConsumeGraphStringView(&bytes, &origin.generation) ||
        !ConsumeGraphStringView(&bytes, &origin.artifact) ||
        !ConsumeGraphStringView(&bytes, &origin.manifest_identity) ||
        !ConsumeGraphStringView(&bytes, &origin.file_identity) ||
        !number(&origin.payload_bytes) || !number(&origin.depth) ||
        !ComponentOriginFields(name, origin) ||
        std::find(names.begin(), names.begin() + count, name) !=
            names.begin() + count ||
        !visit(name, origin))
      return false;
    names[count++] = name;
  }
  return count != 0;
}

bool ParseComponentOrigins(std::string_view bytes,
                           GenerationComponentOrigins* result) {
  GenerationComponentOrigins parsed;
  if (!VisitComponentOrigins(
          bytes, [&](std::string_view name, const auto& row) {
            return parsed
                .emplace(name,
                         GenerationComponentOrigin{
                             std::string(row.generation),
                             std::string(row.artifact),
                             std::string(row.manifest_identity),
                             std::string(row.file_identity),
                             row.payload_bytes,
                             row.depth,
                             {}})
                .second;
          }))
    return false;
  *result = std::move(parsed);
  return true;
}

bool ComponentDepthCurrent(std::string_view bytes,
                           const GenerationComponentOrigin& origin) {
  unsigned depth = 0;
  return VisitComponentOrigins(bytes,
                               [&](std::string_view name, const auto& row) {
                                 depth = std::max(depth, row.depth + 1);
                                 return name != origin.artifact;
                               }) &&
         depth == origin.depth;
}

std::string ArtifactIdentity(const std::string& path, const std::string& name) {
  if (!AdviceChunk(name) || StrictAdviceChunk(name))
    return GetFileIdentity(path);
  struct stat st;
  if (lstat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
    return {};
  return StableAdviceIdentity(st);
}
std::string EmissionFileSeal(const struct stat& st, std::string_view bytes) {
  std::string seal = "emission-file-v1";
  AppendGraphString(StableAdviceIdentity(st), &seal);
  AppendGraphString(GraphDigest(bytes), &seal);
  return seal;
}

template <class String>
bool ReadCheckedEmissionFile(const std::string& path,
                             std::string_view seal,
                             String* bytes,
                             std::string* identity = nullptr) {
  for (int attempt = 0; attempt < 2; ++attempt) {
    RecordStatCounter("emission.shards.data_file_reads");
    ScopedFd file(
        open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    struct stat opened, after, named;
    if (file.get() < 0 || fstat(file.get(), &opened) != 0 ||
        !S_ISREG(opened.st_mode) || opened.st_size <= 0 ||
        opened.st_size > kEmissionFileLimit ||
        (opened.st_mode & (S_IWUSR | S_IWGRP | S_IWOTH)))
      return false;
    bytes->resize(opened.st_size);
    size_t offset = 0;
    while (offset < bytes->size()) {
      const auto count = HANDLE_EINTR(
          read(file.get(), bytes->data() + offset, bytes->size() - offset));
      if (count <= 0)
        return false;
      offset += count;
    }
    const auto opened_identity = GetFileIdentityFromStat(opened);
    if (fstat(file.get(), &after) != 0 || lstat(path.c_str(), &named) != 0)
      return false;
    if (GetFileIdentityFromStat(after) != opened_identity ||
        GetFileIdentityFromStat(named) != opened_identity) {
      const auto stable = StableAdviceIdentity(opened);
      if (StableAdviceIdentity(after) != stable ||
          StableAdviceIdentity(named) != stable)
        return false;
      // Another generation can link or collect this inode while we hold a
      // lease on ours. Reopen before accepting any content across that event.
      continue;
    }
    if (EmissionFileSeal(opened, *bytes) != seal)
      return false;
    if (identity)
      *identity = opened_identity;
    return true;
  }
  return false;
}

bool ReadEmissionManifest(const std::string& directory,
                          const std::string& parent_identity,
                          std::map<std::string, std::string>* identities,
                          bool* requires_recipes = nullptr,
                          std::shared_ptr<EmissionReservation>* index = nullptr,
                          bool accepted = false) try {
  const auto path = directory + "/" + kEmissionManifest;
  const auto size =
      EmissionArtifactSize(path, parent_identity, kEmissionManifestLimit);
  if (!size || (identities && !index))
    return false;
  constexpr size_t kEntryOverhead = 256;
  const size_t index_bound =
      2 * *size + std::min(kEmissionFiles, *size / 16) * kEntryOverhead +
      2 * directory.capacity() + 4096;
  auto scratch = ReserveEmission(GenerationDraftBudget(), 4 * *size + 4096);
  auto retained = ReserveEmission(
      accepted ? graph_capsule::AcceptedBudget() : GenerationDraftBudget(),
      index_bound);
  if (!scratch || !retained)
    return false;
  capsule_arena::ReservationMemoryResource read_memory(scratch);
  std::string storage;
  GraphCacheIo io;
  if (!ReadGraphCache(path, &storage, nullptr, &io,
                      std::min(*size, kEmissionManifestLimit)) ||
      io.file_identity != parent_identity ||
      GetFileIdentity(path) != parent_identity)
    return false;
  std::string_view input(storage), version;
  if (!ConsumeGraphStringView(&input, &version) ||
      (version != "emission-manifest-v1" && version != "emission-manifest-v2"))
    return false;
  if (requires_recipes)
    *requires_recipes = version == "emission-manifest-v2";
  size_t count = 0, bytes = 0;
  size_t metadata = 2 * directory.capacity() + 4096;
  std::string name, seal;
  std::pmr::string payload(&read_memory);
  std::map<std::string, std::string> checked;
  while (!input.empty()) {
    if (++count > kEmissionFiles || !ConsumeGraphString(&input, &name) ||
        !EmissionFileName(name) || !ConsumeGraphString(&input, &seal) ||
        seal.empty())
      return false;
    const size_t entry = name.capacity() + seal.capacity() + kEntryOverhead;
    if (entry > index_bound - metadata || !checked.emplace(name, seal).second)
      return false;
    metadata += entry;
    if (!identities) {
      if (!ReadCheckedEmissionFile(directory + "/" + name, seal, &payload) ||
          payload.size() > kEmissionBytes - bytes)
        return false;
      bytes += payload.size();
    }
  }
  if (!count)
    return false;
  if (identities) {
    if (!retained->Reduce(metadata))
      return false;
    *index = std::move(retained);
    *identities = std::move(checked);
  } else {
    RecordStatCounter("emission.shards.launch_files_checked", count);
    RecordStatCounter("emission.shards.launch_bytes_checked", bytes);
  }
  return true;
} catch (const std::bad_alloc&) {
  return false;
}

bool ReadRecipeDescriptorManifest(const std::string& directory,
                                  const std::string& parent_identity) try {
  const auto path = directory + "/" + kRecipeDescriptorManifest;
  const auto size = EmissionArtifactSize(path, parent_identity,
                                         kRecipeDescriptorManifestLimit);
  auto charge = size
                    ? ReserveEmission(GenerationDraftBudget(), 2 * *size + 4096)
                    : nullptr;
  if (!charge)
    return false;
  std::string storage;
  GraphCacheIo io;
  if (!ReadGraphCache(path, &storage, nullptr, &io,
                      std::min(*size, kRecipeDescriptorManifestLimit)) ||
      io.file_identity != parent_identity ||
      GetFileIdentity(path) != parent_identity)
    return false;
  if (!charge->Reduce(storage.capacity() + 4096))
    return false;
  std::string_view input(storage), version, number;
  if (!ConsumeGraphStringView(&input, &version) ||
      version != "recipe-descriptor-manifest-v3")
    return false;
  auto take_count = [&](size_t* value) {
    if (!ConsumeGraphStringView(&input, &number) || number.empty())
      return false;
    const auto parsed =
        std::from_chars(number.data(), number.data() + number.size(), *value);
    return parsed.ec == std::errc() &&
           parsed.ptr == number.data() + number.size() && *value <= 65536;
  };
  size_t pack_count, count;
  if (!take_count(&pack_count) || pack_count > input.size() / 16 ||
      !charge->Grow(pack_count * sizeof(RecipePackProof) * 2))
    return false;
  std::vector<RecipePackProof> packs;
  packs.reserve(pack_count);
  for (size_t i = 0; i < pack_count; ++i) {
    std::string_view name, identity;
    if (!ConsumeGraphStringView(&input, &name) ||
        !ConsumeGraphStringView(&input, &identity) || name.size() >= PATH_MAX ||
        name.find('\0') != name.npos ||
        !charge->Grow(2 * (name.size() + identity.size()) + 64))
      return false;
    RecipePackProof pack;
    pack.path.assign(name);
    pack.identity.assign(identity);
    packs.push_back(std::move(pack));
  }
  if (!take_count(&count) || count > input.size() / 32 ||
      !charge->Grow(count * (sizeof(std::pair<uint64_t, uint64_t>) * 3 + 64)))
    return false;
  std::set<std::string_view> seen;
  std::vector<std::pair<uint64_t, uint64_t>> index;
  index.reserve(count);
  size_t checked_capacity = 0;
  for (size_t i = 0; i < count; ++i) {
    std::string_view name, link, state;
    RecipeDescriptorProof proof;
    const size_t offset = storage.size() - input.size();
    if (!ConsumeGraphStringView(&input, &name) ||
        !ConsumeGraphStringView(&input, &link) || !take_count(&proof.pack) ||
        !ConsumeGraphStringView(&input, &state) || proof.pack >= packs.size() ||
        name.size() >= PATH_MAX || name.find('\0') != name.npos ||
        !seen.insert(name).second)
      return false;
    const size_t needed =
        2 * (name.size() + link.size()) + 4 * state.size() + 8192;
    if (needed > checked_capacity) {
      if (!charge->Grow(needed - checked_capacity))
        return false;
      checked_capacity = needed;
    }
    proof.path.assign(name);
    proof.link.assign(link);
    proof.state.assign(state);
    if (!RecipeDescriptorContentCurrent(proof, packs[proof.pack]))
      return false;
    index.emplace_back(GraphHash(proof.path), offset);
  }
  auto matches = [&](std::string_view block) {
    if (input.substr(0, block.size()) != block)
      return false;
    input.remove_prefix(block.size());
    return true;
  };
  if (!EncodeRecipeIndex(std::move(index), storage.size() - input.size(),
                         matches) ||
      !input.empty())
    return false;
  RecordStatCounter("emission.shards.launch_recipe_descriptors_checked", count);
  return true;
} catch (const std::bad_alloc&) {
  return false;
}

// Path selection is on every regeneration check. Match the fixed bundle
// entries directly without allocating a complete artifact list for each
// lookup. Optional, transaction-dependent members still use the live list.
struct BundleName {
  std::string_view prefix, extension;
  bool private_entry = false;

  bool Matches(std::string_view name, std::string_view suffix) const {
    return name.size() == prefix.size() + suffix.size() + extension.size() &&
           name.substr(0, prefix.size()) == prefix &&
           name.substr(prefix.size(), suffix.size()) == suffix &&
           name.substr(prefix.size() + suffix.size()) == extension;
  }
};
constexpr BundleName kBundleNames[] = {
    {"build", ".ninja"},
    {"env", ".sh"},
    {"ninja", ".sh"},
    {".kati_stamp", ""},
    {".kati_stamp", ".includes"},
    {".kati_intermediate_states", ""},
    {".kati_contexts-build", ".ninja"},
    {"ninja", ".sh.launch", true},
    {"build", ".pinned.ninja", true},
    {".kati_contexts-build", ".pinned.ninja", true},
    {".kati_dispatch-build", ".pinned.ninja", true},
};
bool PublicArtifact(const std::string& name) {
  // Launch plans are consumed only through a pinned bundle. Avoid introducing
  // a new file in the recipe working directory (and its wildcard results).
  if (AdviceChunk(name) || name == kEmissionManifest ||
      name == kRecipeDescriptorManifest)
    return false;
  const std::string_view suffix =
      g_flags.ninja_suffix ? g_flags.ninja_suffix : "";
  for (const auto& entry : kBundleNames)
    if (entry.private_entry && entry.Matches(name, suffix))
      return false;
  return true;
}
std::string Root() {
  return OutputDirectory() + "/.omktr-generations/" + GraphDigest(Suffix());
}
std::vector<std::string> Artifacts(bool inline_recipe_authority = false) {
  const auto suffix = Suffix();
  std::vector<std::string> names;
  names.reserve(std::size(kBundleNames));
  for (const auto& entry : kBundleNames) {
    auto& name = names.emplace_back(entry.prefix);
    name += suffix;
    name += entry.extension;
  }
  if (GenerationAdviceEnabled()) {
    names.push_back(".kati_resolved" + suffix);
    names.push_back(".kati_recipe_preparation");
    names.push_back(".kati_emission" + suffix);
    if (g_flags.GraphOptimizationEnabled("graph_capsules"))
      names.push_back(".kati_capsules" + suffix);
  }
  for (const auto& item : SessionService<AdviceState>().staged)
    if (AdviceChunk(item.first))
      names.push_back(item.first);
  for (const auto& item : SessionService<AdviceState>().retained)
    if (AdviceChunk(item.first))
      names.push_back(item.first);
  const bool sharded =
      !SessionService<EmissionGenerationState>().staged.empty();
  if (sharded)
    names.push_back(kEmissionManifest);
  if (sharded || inline_recipe_authority)
    names.push_back(kRecipeDescriptorManifest);
  return names;
}
int Lock(const std::string& path, int mode) {
  int fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (fd < 0)
    return -1;
  if (HANDLE_EINTR(flock(fd, mode)) != 0) {
    close(fd);
    return -1;
  }
  return fd;
}
void SyncDirectory(const std::string& path) {
  ScopedFd fd(open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  if (fd.get() < 0 || fsync(fd.get()) != 0)
    PERROR("sync generation directory %s", path.c_str());
}
int SyncFileError(const std::string& path) {
  ScopedFd fd(
      open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
  return fd.get() < 0 || fsync(fd.get()) != 0 ? errno : 0;
}
void SyncFile(const std::string& path) {
  if (int error = SyncFileError(path)) {
    errno = error;
    PERROR("sync generation artifact %s", path.c_str());
  }
}
std::string Resolve(const std::string& path) {
  std::error_code error;
  auto resolved = fs::canonical(path, error);
  return error ? std::string() : resolved.string();
}
bool PointsTo(const std::string& path, const std::string& target) {
  char value[PATH_MAX];
  const auto length = readlink(path.c_str(), value, sizeof(value));
  return length >= 0 && static_cast<size_t>(length) == target.size() &&
         std::string_view(value, length) == target;
}
void Point(const std::string& path, const std::string& destination) {
  // Public aliases already point through "current" on regeneration. Keep
  // those links, and create new links directly when no prior entry exists.
  // Replacing a different entry still uses an atomic rename.
  if (PointsTo(path, destination) ||
      symlink(destination.c_str(), path.c_str()) == 0)
    return;
  if (errno != EEXIST)
    PERROR("create generation link %s", path.c_str());
  const std::string temporary = path + ".link-" + std::to_string(getpid());
  unlink(temporary.c_str());
  if (symlink(destination.c_str(), temporary.c_str()) != 0)
    PERROR("create generation link %s", path.c_str());
  if (rename(temporary.c_str(), path.c_str()) != 0) {
    const int error = errno;
    unlink(temporary.c_str());
    errno = error;
    PERROR("publish generation link %s", path.c_str());
  }
}
bool Validate(const std::string& directory,
              bool include_advice = false,
              std::map<std::string, std::string>* identities = nullptr,
              std::string* manifest_identity = nullptr,
              bool include_emission = false,
              bool owned_emission = false) {
  std::string manifest;
  GraphCacheIo io;
  if (!ReadGraphCache(directory + "/manifest", &manifest, nullptr,
                      manifest_identity ? &io : nullptr, 256 * 1024))
    return false;
  std::string_view data(manifest);
  std::string version, name, identity;
  if (!ConsumeGraphString(&data, &version) ||
      (version != "generation-v1" && version != "generation-v2"))
    return false;
  size_t count = 0;
  bool requires_recipes = false, has_recipes = false, has_emission = false;
  std::map<std::string, std::string> checked;
  std::shared_ptr<EmissionReservation> deferred_emission_charge;
  std::map<std::string, std::string> deferred_emission;
  while (!data.empty()) {
    if (++count > 256 || !ConsumeGraphString(&data, &name) || name.empty() ||
        name.find('/') != std::string::npos ||
        !ConsumeGraphString(&data, &identity) ||
        ((!AdviceChunk(name) || (include_advice && !EmissionFileName(name))) &&
         ArtifactIdentity(directory + "/" + name, name) != identity))
      return false;
    if (include_emission &&
        (EmissionFileName(name) ||
         (name == kEmissionManifest &&
          !ReadEmissionManifest(directory, identity,
                                owned_emission ? &deferred_emission : nullptr,
                                &requires_recipes,
                                &deferred_emission_charge)) ||
         (name == kRecipeDescriptorManifest &&
          !ReadRecipeDescriptorManifest(directory, identity))))
      return false;
    if (name == kRecipeDescriptorManifest)
      has_recipes = true;
    if (name == kEmissionManifest)
      has_emission = true;
    if (identities && !checked.emplace(name, identity).second)
      return false;
  }
  if (count < 3 || (include_emission && requires_recipes && !has_recipes) ||
      (version == "generation-v2" && (!has_emission || !has_recipes)))
    return false;
  if (manifest_identity) {
    if (io.file_identity.empty() ||
        GetFileIdentity(directory + "/manifest") != io.file_identity)
      return false;
    *manifest_identity = std::move(io.file_identity);
  }
  if (identities)
    *identities = std::move(checked);
  return true;
}
// References are flattened when staged. Both readers and collection must
// verify the same physical graph and refuse nested references.
bool PhysicalGraphCurrent(const std::string& directory,
                          const GraphReference& ref,
                          bool include_advice,
                          std::map<std::string, std::string>* identities) {
  const auto graph = directory + "/" + ref.name;
  const auto manifest = directory + "/manifest";
  struct stat st{};
  std::string identity;
  if (GetFileIdentity(manifest) != ref.manifest_identity ||
      !Validate(directory, include_advice, identities, &identity) ||
      identity != ref.manifest_identity || !identities->count(ref.name) ||
      identities->at(ref.name) != ref.graph_identity ||
      lstat(graph.c_str(), &st) != 0 || !S_ISREG(st.st_mode) ||
      GetFileIdentity(graph) != ref.graph_identity ||
      GetFileIdentity(manifest) != identity)
    return false;
  for (const auto& entry : *identities)
    if (GraphReferenceName(entry.first))
      return false;
  return true;
}
bool CheckedArtifactManifest(const std::string& directory,
                             std::string_view manifest_identity,
                             std::map<std::string, std::string>* identities) {
  const std::string manifest = directory + "/manifest";
  struct stat st{};
  return !manifest_identity.empty() && lstat(directory.c_str(), &st) == 0 &&
         S_ISDIR(st.st_mode) &&
         GetFileIdentity(manifest) == manifest_identity &&
         Validate(directory, false, identities) &&
         GetFileIdentity(manifest) == manifest_identity;
}
bool ComponentOriginCurrent(
    const std::string& directory,
    const GenerationComponentOrigin& origin,
    const std::map<std::string, std::string>& identities) {
  const std::string page = directory + "/" + origin.artifact;
  struct stat st{};
  const auto physical = identities.find(origin.artifact);
  if (physical == identities.end() ||
      physical->second != origin.file_identity ||
      lstat(page.c_str(), &st) != 0 || !S_ISREG(st.st_mode) ||
      GetFileIdentity(page) != origin.file_identity)
    return false;
  const std::string catalog =
      origin.artifact.substr(0, origin.artifact.rfind('-') + 1) + "origins";
  auto catalog_identity = identities.find(catalog);
  if (catalog_identity == identities.end())
    return origin.depth == 0;
  const std::string source = directory + "/" + catalog;
  std::string bytes;
  GraphCacheIo io;
  return ReadGraphCache(source, &bytes, nullptr, &io, kComponentOriginLimit) &&
         io.file_identity == catalog_identity->second &&
         GetFileIdentity(source) == catalog_identity->second &&
         ComponentDepthCurrent(bytes, origin);
}
// The caller owns a sealed pre-reserved resource for the entire check.
// All variable-sized parser and path storage uses that resource.
bool MappedStatIdentity(const struct stat& st, std::string_view expected) {
  char buffer[256];
  return !expected.empty() &&
         expected == FormatStatIdentity(st, buffer, sizeof(buffer));
}

bool MappedPathIdentity(const char* path, std::string_view expected) {
  struct stat st{};
  if (stat(path, &st) != 0)
    return expected == (errno == ENOENT ? "missing" : "unreadable");
  return MappedStatIdentity(st, expected);
}

bool ReadMappedGraphCache(const std::pmr::string& path,
                          std::string_view expected_identity,
                          size_t maximum,
                          std::pmr::string* payload) {
  GraphCacheReader reader(path.c_str());
  if (reader.fd() < 0 ||
      !MappedStatIdentity(reader.before(), expected_identity) ||
      !reader.ReadHeader(maximum))
    return false;
  payload->resize(reader.size());
  struct stat after{}, named{};
  return reader.ReadPayload(payload->data()) &&
         fstat(reader.fd(), &after) == 0 && stat(path.c_str(), &named) == 0 &&
         MappedStatIdentity(after, expected_identity) &&
         MappedStatIdentity(named, expected_identity);
}

bool MappedGenerationRoot(std::pmr::memory_resource* resource,
                          std::pmr::string* result) {
  if (!resource || !result)
    return false;
  const std::string_view suffix =
      g_flags.ninja_suffix ? g_flags.ninja_suffix : "";
  const uint64_t digest = GraphHash(suffix);
  char number[32];
  const auto encoded = std::to_chars(number, number + sizeof(number), digest);
  if (encoded.ec != std::errc{})
    return false;
  std::pmr::string path(g_flags.ninja_dir ? g_flags.ninja_dir : ".", resource);
  path.append("/.omktr-generations/");
  path.append(number, encoded.ptr - number);
  result->assign(path);
  return true;
}

bool ComponentOriginCurrentMapped(std::string_view root,
                                  const GenerationComponentOrigin& origin,
                                  std::pmr::memory_resource* resource) try {
  if (!resource || !origin.owner || origin.manifest_identity.empty())
    return false;
  std::pmr::string directory(root.data(), root.size(), resource);
  directory.push_back('/');
  directory.append(origin.generation.data(), origin.generation.size());
  struct stat dir_stat{};
  if (lstat(directory.c_str(), &dir_stat) != 0 || !S_ISDIR(dir_stat.st_mode))
    return false;
  std::pmr::string manifest_path(directory, resource);
  manifest_path.append("/manifest");
  if (!MappedPathIdentity(manifest_path.c_str(), origin.manifest_identity))
    return false;
  std::pmr::string manifest(resource);
  if (!ReadMappedGraphCache(manifest_path, origin.manifest_identity, 256 * 1024,
                            &manifest))
    return false;
  std::string_view data(manifest), version;
  if (!ConsumeGraphStringView(&data, &version) ||
      (version != "generation-v1" && version != "generation-v2"))
    return false;
  std::pmr::vector<std::pair<std::string_view, std::string_view>> entries(
      resource);
  while (!data.empty()) {
    std::string_view name, identity;
    if (entries.size() == 256 || !ConsumeGraphStringView(&data, &name) ||
        name.empty() || name.find('/') != std::string_view::npos ||
        !ConsumeGraphStringView(&data, &identity))
      return false;
    if (std::any_of(entries.begin(), entries.end(),
                    [&](const auto& old) { return old.first == name; }))
      return false;
    if (!AdviceChunk(name)) {
      std::pmr::string path(directory, resource);
      path.push_back('/');
      path.append(name.data(), name.size());
      if (!MappedPathIdentity(path.c_str(), identity))
        return false;
    }
    entries.emplace_back(name, identity);
  }
  if (entries.size() < 3 ||
      !MappedPathIdentity(manifest_path.c_str(), origin.manifest_identity))
    return false;
  auto find = [&](std::string_view name) -> const std::string_view* {
    for (const auto& entry : entries)
      if (entry.first == name)
        return &entry.second;
    return nullptr;
  };
  if (version == "generation-v2" &&
      (!find(kEmissionManifest) || !find(kRecipeDescriptorManifest)))
    return false;
  const auto* physical = find(origin.artifact);
  std::pmr::string page(directory, resource);
  page.push_back('/');
  page.append(origin.artifact.data(), origin.artifact.size());
  struct stat page_stat{};
  if (!physical || *physical != origin.file_identity ||
      lstat(page.c_str(), &page_stat) != 0 || !S_ISREG(page_stat.st_mode) ||
      !MappedPathIdentity(page.c_str(), origin.file_identity))
    return false;
  const size_t split = origin.artifact.rfind('-');
  if (split == std::string::npos)
    return false;
  std::pmr::string catalog(origin.artifact.data(), split + 1, resource);
  catalog.append("origins");
  const auto* catalog_identity = find(catalog);
  if (!catalog_identity)
    return origin.depth == 0;
  std::pmr::string catalog_path(directory, resource);
  catalog_path.push_back('/');
  catalog_path.append(catalog);
  std::pmr::string wire(resource);
  return ReadMappedGraphCache(catalog_path, *catalog_identity,
                              kComponentOriginLimit, &wire) &&
         ComponentDepthCurrent(wire, origin);
} catch (const std::bad_alloc&) {
  return false;
}

void Collect(const std::string& root,
             const std::string& current,
             const std::string& previous) {
  // The writer lock serializes publication and collection. Keep only a bounded
  // batch of candidate leases, but inspect references from every generation.
  constexpr size_t kBatch = 32;
  std::string cursor;
  {
    ScopedFd fd(open((root + "/.gc-cursor").c_str(),
                     O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    char bytes[256];
    struct stat st{};
    if (fd.get() >= 0 && fstat(fd.get(), &st) == 0 && S_ISREG(st.st_mode) &&
        st.st_nlink == 1) {
      const auto count = read(fd.get(), bytes, sizeof(bytes));
      if (count > 0 && count < static_cast<ssize_t>(sizeof(bytes)))
        cursor.assign(bytes, count);
    }
  }
  std::error_code error;
  std::vector<std::string> candidates;
  candidates.reserve(kBatch);
  const auto select = [&](bool wrapped, size_t limit,
                          std::vector<std::string>* selected) {
    for (const auto& entry : fs::directory_iterator(root, error)) {
      const auto name = entry.path().filename().string();
      if (name.compare(0, 2, "g-") ||
          (wrapped ? name > cursor : name <= cursor) || name == previous ||
          entry.path().string() == current || !entry.is_directory(error) ||
          entry.is_symlink(error))
        continue;
      auto position =
          std::lower_bound(selected->begin(), selected->end(), name);
      selected->insert(position, name);
      if (selected->size() > limit)
        selected->pop_back();
    }
  };
  select(false, kBatch, &candidates);
  std::vector<std::string> wrapped;
  if (!error && candidates.size() < kBatch && !cursor.empty())
    select(true, kBatch - candidates.size(), &wrapped);
  if (error)
    return;
  if (!wrapped.empty()) {
    cursor = wrapped.back();
    candidates.insert(candidates.end(), wrapped.begin(), wrapped.end());
    std::sort(candidates.begin(), candidates.end());
  } else if (!candidates.empty()) {
    cursor = candidates.back();
  } else {
    cursor.clear();
  }
  // Progress is advisory; failure to persist it only delays collection.
  {
    ScopedFd fd(open((root + "/.gc-cursor").c_str(),
                     O_WRONLY | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK,
                     0600));
    struct stat st{};
    if (fd.get() >= 0 && fstat(fd.get(), &st) == 0 && S_ISREG(st.st_mode) &&
        st.st_nlink == 1 && ftruncate(fd.get(), 0) == 0 && !cursor.empty())
      (void)write(fd.get(), cursor.data(), cursor.size());
  }
  if (candidates.empty())
    return;
  std::vector<ScopedFd> leases;
  leases.reserve(candidates.size());
  RecordStatCounter("reuse.generation.gc_candidates", candidates.size());
  for (const auto& name : candidates)
    leases.emplace_back(Lock(root + "/" + name + "/.lease", LOCK_EX | LOCK_NB));
  std::vector<bool> referenced(candidates.size(), false);
  const auto scan = [&](const std::string& directory, const std::string& name) {
    std::map<std::string, std::string> identities;
    if (!Validate(directory, false, &identities))
      return false;
    size_t references = 0;
    auto mark = [&](const std::string& generation) {
      const auto found =
          std::lower_bound(candidates.begin(), candidates.end(), generation);
      if (found != candidates.end() && *found == generation)
        referenced[found - candidates.begin()] = true;
    };
    for (const auto& item : identities) {
      if (AtomParentArtifact(item.first)) {
        GraphReference ref;
        std::map<std::string, std::string> parent;
        if (!ReadGraphParent(directory + "/" + item.first, item.second, &ref) ||
            ref.generation == name ||
            !CheckedArtifactManifest(root + "/" + ref.generation,
                                     ref.manifest_identity, &parent))
          return false;
        const auto graph = parent.find(ref.name);
        if (graph == parent.end() || graph->second != ref.graph_identity ||
            GetFileIdentity(root + "/" + ref.generation + "/" + ref.name) !=
                ref.graph_identity)
          return false;
        mark(ref.generation);
        continue;
      }
      if (HasComponentOriginSuffix(item.first)) {
        const std::string path = directory + "/" + item.first;
        std::string bytes;
        GraphCacheIo io;
        GenerationComponentOrigins origins;
        if (!ReadGraphCache(path, &bytes, nullptr, &io,
                            kComponentOriginLimit) ||
            io.file_identity != item.second ||
            GetFileIdentity(path) != item.second ||
            !ParseComponentOrigins(bytes, &origins))
          return false;
        for (const auto& entry : origins) {
          const auto source = root + "/" + entry.second.generation;
          std::map<std::string, std::string> parent;
          if (entry.second.generation == name ||
              !CheckedArtifactManifest(source, entry.second.manifest_identity,
                                       &parent) ||
              !ComponentOriginCurrent(source, entry.second, parent))
            return false;
          mark(entry.second.generation);
        }
        continue;
      }
      if (!GraphReferenceName(item.first))
        continue;
      if (++references > 1)
        return false;
      const auto path = directory + "/" + item.first;
      std::string bytes;
      GraphCacheIo io;
      GraphReference ref;
      if (!ReadGraphCache(path, &bytes, nullptr, &io, 8192) ||
          io.file_identity != item.second ||
          GetFileIdentity(path) != item.second ||
          !ParseGraphReference(bytes, &ref) ||
          item.first.substr(0, item.first.size() - 3) + "manifest" != ref.name)
        return false;
      const auto origin = root + "/" + ref.generation;
      struct stat st{};
      std::map<std::string, std::string> origin_ids;
      if (ref.generation == name || lstat(origin.c_str(), &st) != 0 ||
          !S_ISDIR(st.st_mode) ||
          !PhysicalGraphCurrent(origin, ref, false, &origin_ids))
        return false;
      mark(ref.generation);
    }
    return true;
  };
  for (const auto& entry : fs::directory_iterator(root, error)) {
    const auto name = entry.path().filename().string();
    if (name.compare(0, 2, "g-") || !entry.is_directory(error) ||
        entry.is_symlink(error))
      continue;
    RecordStatCounter("reuse.generation.gc_scanned");
    const auto directory = entry.path().string();
    if (scan(directory, name))
      continue;
    // A crashed, unleased staging directory cannot be read as a committed
    // graph. Ignore it until its own batch can remove it. A live or selected
    // invalid generation may have unknown dependencies, so abort the sweep.
    if (directory == current || name == previous)
      return;
    const auto candidate =
        std::lower_bound(candidates.begin(), candidates.end(), name);
    if (candidate != candidates.end() && *candidate == name) {
      if (leases[candidate - candidates.begin()].get() < 0)
        return;
    } else {
      ScopedFd lease(Lock(directory + "/.lease", LOCK_EX | LOCK_NB));
      if (lease.get() < 0)
        return;
    }
  }
  if (error)
    return;
  for (size_t i = 0; i < candidates.size(); ++i) {
    if (referenced[i]) {
      RecordStatCounter("reuse.generation.reachable");
    } else if (leases[i].get() >= 0) {
      fs::remove_all(root + "/" + candidates[i], error);
      if (error)
        return;
      RecordStatCounter("reuse.generation.gc_removed");
    }
  }
}
}  // namespace
bool GenerationAdviceOwner::OwnsStrictArtifact(
    const std::string& path,
    std::string_view file_identity) const {
  const fs::path source(path);
  if (artifact_directory_.empty() || file_identity.empty() ||
      source.parent_path() != fs::path(artifact_directory_) ||
      GetFileIdentity(artifact_directory_ + "/manifest") != manifest_identity_)
    return false;
  const auto name = source.filename().string();
  const auto declared = strict_artifacts_.find(name);
  return StrictAdviceChunk(name) && declared != strict_artifacts_.end() &&
         declared->second == file_identity &&
         GetFileIdentity(path) == file_identity;
}

size_t GenerationAdviceOwner::StrictArtifactBytes() const {
  size_t bytes = sizeof(*this) + artifact_directory_.capacity() +
                 manifest_identity_.capacity();
  for (const auto& item : strict_artifacts_)
    bytes += item.first.capacity() + item.second.capacity() + 512;
  return bytes;
}

std::optional<size_t> GenerationAdviceOwner::ResidentCapacityBound(
    size_t limit) const {
  size_t total = 0;
  const auto add = [&](size_t amount) {
    if (amount > limit - total)
      return false;
    total += amount;
    return true;
  };
  if (!add(sizeof(*this)) || !add(1024) ||
      !add(artifact_directory_.capacity()) ||
      !add(manifest_identity_.capacity()))
    return {};
  for (const auto& item : strict_artifacts_)
    if (!add(sizeof(item)) || !add(512) || !add(item.first.capacity()) ||
        !add(item.second.capacity()))
      return {};
  return total;
}

std::shared_ptr<const GenerationAdviceOwner>
GenerationAdviceOwner::OpenStrictOrigin(const std::string& directory,
                                        const std::string& manifest_identity) {
  struct stat metadata{};
  if (!ValidGenerationName(fs::path(directory).filename().string()) ||
      lstat(directory.c_str(), &metadata) != 0 || !S_ISDIR(metadata.st_mode))
    return {};
  ScopedFd lease(open((directory + "/.lease").c_str(),
                      O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
  std::map<std::string, std::string> identities;
  if (lease.get() < 0 || fstat(lease.get(), &metadata) != 0 ||
      !S_ISREG(metadata.st_mode) ||
      HANDLE_EINTR(flock(lease.get(), LOCK_SH | LOCK_NB)) != 0 ||
      !CheckedArtifactManifest(directory, manifest_identity, &identities))
    return {};
  auto* owned = new GenerationAdviceOwner(lease.release());
  auto retained = std::shared_ptr<GenerationAdviceOwner>(owned);
  retained->artifact_directory_ = directory;
  retained->manifest_identity_ = manifest_identity;
  for (auto it = identities.begin(); it != identities.end();) {
    if (StrictAdviceChunk(it->first))
      ++it;
    else
      it = identities.erase(it);
  }
  retained->strict_artifacts_.swap(identities);
  return retained;
}

bool ReadGenerationAtomParent(
    const std::string& graph_source,
    const std::shared_ptr<const GenerationAdviceOwner>& publication,
    size_t budget,
    GenerationAtomParent* parent,
    std::string* reference_identity) try {
  if (!publication || !parent || !reference_identity ||
      budget < kComponentOriginScratch)
    return false;
  const fs::path graph(graph_source);
  const auto name = AtomParentName(graph.filename().string());
  if (name.empty())
    return false;
  const auto directory = graph.parent_path();
  const auto reference = (directory / name).string();
  GraphReference ref;
  const auto identity = GetFileIdentity(reference);
  if (!ReadGraphParent(reference, identity, &ref) ||
      (PinCommittedGenerationPage(reference, identity) != publication &&
       !publication->OwnsStrictArtifact(reference, identity)) ||
      ref.generation == directory.filename().string())
    return false;
  const auto ancestor = directory.parent_path() / ref.generation;
  auto owner = GenerationAdviceOwner::OpenStrictOrigin(ancestor.string(),
                                                       ref.manifest_identity);
  const auto source = (ancestor / ref.name).string();
  if (!owner || owner->StrictArtifactBytes() > budget ||
      !owner->OwnsStrictArtifact(source, ref.graph_identity))
    return false;
  *reference_identity = identity;
  *parent = {source, ref.graph_identity, ref.manifest_identity,
             std::move(owner)};
  return true;
} catch (const std::bad_alloc&) {
  return false;
}

std::shared_ptr<const GenerationEmissionFile> ReadGenerationEmissionFile(
    const std::string& name) try {
  if (!EmissionFileName(name))
    return {};
  auto& state = SessionService<EmissionGenerationState>();
  if (!state.examined) {
    state.examined = true;
    state.previous = Resolve(Root() + "/current");
    const auto path = fs::path(state.previous);
    const auto configured_root = Resolve(Root());
    if (!configured_root.empty() && path.parent_path() == configured_root &&
        ValidGenerationName(path.filename().string())) {
      ScopedFd lease(Lock(state.previous + "/.lease", LOCK_SH));
      std::map<std::string, std::string> entries;
      if (lease.get() >= 0 && Validate(state.previous, false, &entries) &&
          entries.count(kEmissionManifest) &&
          ReadEmissionManifest(state.previous, entries.at(kEmissionManifest),
                               &state.identities, nullptr, &state.index_charge,
                               true)) {
        auto* owner = new GenerationAdviceOwner(lease.release());
        state.owner.reset(owner);
      }
    }
  }
  const auto sealed = state.identities.find(name);
  if (!state.owner || sealed == state.identities.end() ||
      sealed->second.empty())
    return {};
  auto charge =
      ReserveEmission(graph_capsule::AcceptedBudget(), 2 * PATH_MAX + 4096);
  if (!charge) {
    RecordStatCounter("emission.shards.accepted_capacity_refused");
    return {};
  }
  auto memory =
      std::make_shared<capsule_arena::ReservationMemoryResource>(charge);
  auto checked = std::shared_ptr<GenerationEmissionFile>(
      new GenerationEmissionFile(std::move(memory)));
  const auto path = state.previous + "/" + name;
  if (!ReadCheckedEmissionFile(path, sealed->second, &checked->bytes_,
                               &checked->identity_))
    return {};
  checked->source_ = path;
  checked->owner_ = state.owner;
  RecordStatCounter("emission.shards.files_checked");
  RecordStatCounter("emission.shards.bytes_checked", checked->bytes().size());
  RecordStatMaximum("emission.shards.accepted_input_capacity", charge->bytes());
  return checked;
} catch (const std::bad_alloc&) {
  return {};
}

// A nonempty marker also holds the pool during retained authority admission.
// Tests keep the marker path and all evaluator inputs identical.
static std::optional<off_t> TestEmissionDraftPressure() {
  const char* test = getenv("OMKTR_TEST_OWNED_INPUT");
  if (!test || strcmp(test, "shared-draft-full"))
    return {};
  const char* marker = getenv("OMKTR_TEST_OWNED_INPUT_MARKER");
  if (!marker)
    return 0;
  struct stat metadata{};
  if (lstat(marker, &metadata) != 0 || !S_ISREG(metadata.st_mode))
    return {};
  return metadata.st_size;
}

std::shared_ptr<EmissionReservation> ReserveGenerationEmissionStaging() try {
  const auto budget = GenerationDraftBudget();
  std::shared_ptr<EmissionReservation> pressure;
  if (TestEmissionDraftPressure()) {
    pressure = budget->Reserve(capsule_admission::kDraftLimit);
    RecordStatMaximum("emission.shards.test_held_draft_capacity",
                      budget->retained_bytes());
  }
  // Decide before emitting any packed recipes. Leave room for a complete
  // first leaf and the transient overlap of its buffer and independent copy.
  auto charge = ReserveEmission(budget, 3 * kEmissionFileLimit + 64 * 1024);
  if (charge && !charge->Reduce(2 * PATH_MAX + 4096))
    charge.reset();
  if (!charge)
    RecordStatCounter("emission.shards.draft_capacity_refused");
  return charge;
} catch (const std::bad_alloc&) {
  return {};
}

std::shared_ptr<EmissionReservation> ReserveSingleRecipeAuthority(
    size_t state_bytes) try {
  // The one-producer fragment has one state. Allow both paths, the bounded
  // symlink and pack identity, framing, and the single-entry index scratch.
  constexpr size_t kHeaderBound = 2 * PATH_MAX + 4096;
  constexpr size_t kIndexBound =
      sizeof(std::pair<uint64_t, uint64_t>) * 2 + 4096;
  constexpr size_t kProofBound = 12 * PATH_MAX + 4096;
  if (!GenerationAdviceRemainingArtifactSlots() ||
      state_bytes > (kRecipeDescriptorManifestLimit - kHeaderBound -
                     kProofBound - kIndexBound) /
                        3)
    return {};
  const auto mapped = RoundedEmissionBytes(state_bytes + kHeaderBound);
  const size_t overhead = kIndexBound + kProofBound + 2 * state_bytes;
  if (!mapped || *mapped > kRecipeDescriptorManifestLimit - overhead)
    return {};
  const auto budget = GenerationDraftBudget();
  std::shared_ptr<EmissionReservation> pressure;
  if (TestEmissionDraftPressure().value_or(0) > 0)
    pressure = budget->Reserve(capsule_admission::kDraftLimit);
  auto charge = ReserveEmission(budget, *mapped + overhead);
  if (!charge || !charge->SealAgainstTransfer())
    return {};
  return charge;
} catch (const std::bad_alloc&) {
  return {};
}

bool GenerationEmissionFileKnown(const std::string& name) {
  const auto& state = SessionService<EmissionGenerationState>();
  return state.owner && state.identities.count(name);
}

bool StageGenerationEmissionFile(const std::string& name,
                                 std::string_view bytes,
                                 const GenerationEmissionFile* previous) try {
  auto& state = SessionService<EmissionGenerationState>();
  const auto& generation = SessionService<GenerationState>();
  const auto& directory = generation.directory;
  if (!EmissionFileName(name) || !generation.writer ||
      generation.writer->directory() != directory || bytes.empty() ||
      bytes.size() > kEmissionFileLimit || state.staged.count(name) ||
      state.staged.size() == kEmissionFiles ||
      bytes.size() > kEmissionBytes - state.staged_bytes ||
      (state.staged.empty() &&
       GenerationAdviceRemainingArtifactSlots() <= 16) ||
      (previous && (previous->owner_ != state.owner ||
                    previous->source_ != state.previous + "/" + name ||
                    previous->bytes() != bytes)))
    return false;
  const auto payload = RoundedEmissionBytes(bytes.size());
  const size_t metadata_bound = 2 * PATH_MAX + 4096;
  auto charge = payload ? ReserveEmission(GenerationDraftBudget(),
                                          metadata_bound + *payload)
                        : nullptr;
  if (!charge) {
    RecordStatCounter("emission.shards.draft_capacity_refused");
    return false;
  }
  const auto path = directory + "/" + name;
  struct Draft {
    const std::string& path;
    bool owned = false;
    ~Draft() {
      if (owned)
        unlink(path.c_str());
    }
  } draft{path};
  EmissionGenerationState::Staged staged;
  bool linked = false;
  if (previous && GetFileIdentity(previous->source_) == previous->identity_ &&
      link(previous->source_.c_str(), path.c_str()) == 0) {
    draft.owned = true;
    auto scratch = ReserveEmission(GenerationDraftBudget(), 1024);
    capsule_arena::ReservationMemoryResource memory(std::move(scratch));
    std::pmr::string linked_bytes(&memory);
    const auto& seal = state.identities.at(name);
    if (ReadCheckedEmissionFile(path, seal, &linked_bytes, &staged.identity) &&
        linked_bytes == bytes) {
      staged.seal = seal;
      linked = true;
    } else if (unlink(path.c_str()) != 0) {
      return false;
    } else {
      draft.owned = false;
    }
  }
  if (!linked) {
    ScopedFd file(
        open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
    if (file.get() < 0)
      return false;
    draft.owned = true;
    if (!WriteGraphBytes(file.get(), bytes))
      return false;
    struct stat written;
    if (fchmod(file.get(), 0444) != 0 || fstat(file.get(), &written) != 0 ||
        static_cast<uint64_t>(written.st_size) != bytes.size())
      return false;
    staged.identity = GetFileIdentityFromStat(written);
    staged.seal = EmissionFileSeal(written, bytes);
  }
  if (GetFileIdentity(path) != staged.identity)
    return false;
  const size_t retained = 512 + 2 * name.size() + staged.identity.capacity() +
                          staged.seal.capacity() + (linked ? 0 : *payload);
  if (!charge->Reduce(retained))
    return false;
  RecordStatMaximum("emission.shards.draft_file_capacity", retained);
  staged.charge = std::move(charge);
  staged.bytes = bytes.size();
  state.staged.emplace(name, std::move(staged));
  state.staged_bytes += bytes.size();
  draft.owned = false;
  // The generation reader checks these required includes. Stamp ctime would
  // treat a later link or collection of an old generation as a source edit.
  try {
    RecordStatCounter(linked ? "emission.shards.files_linked"
                             : "emission.shards.files_written");
    RecordStatCounter(linked ? "emission.shards.bytes_link_verified"
                             : "emission.shards.bytes_written",
                      bytes.size());
    if (previous && !linked)
      RecordStatCounter("emission.shards.bytes_copied", bytes.size());
  } catch (const std::bad_alloc&) {
    // The shard is already owned by the staging generation.
  }
  return true;
} catch (const std::bad_alloc&) {
  return false;
}

bool GenerationComponentOrigin::Acquire(const std::string& root) {
  if (root.empty() || !ComponentOriginFields(artifact, *this))
    return false;
  const auto directory = root + "/" + generation;
  // Pin the origin before checking its physical member and catalog.
  auto retained =
      GenerationAdviceOwner::OpenStrictOrigin(directory, manifest_identity);
  if (!retained ||
      !ComponentOriginCurrent(directory, *this, retained->strict_artifacts_))
    return false;
  owner = std::move(retained);
  return true;
}

bool ReadGenerationComponentOrigins(
    const std::string& path,
    const std::shared_ptr<const GenerationAdviceOwner>& publication,
    size_t budget,
    GenerationComponentOrigins* origins,
    std::string* catalog_identity) {
  const fs::path source(path);
  const auto directory = source.parent_path();
  const auto name = source.filename().string();
  if (!publication || !origins || !catalog_identity ||
      !HasComponentOriginSuffix(name))
    return false;
  const auto& state = SessionService<AdviceState>();
  const std::map<std::string, std::string>* identities = nullptr;
  if (directory == fs::path(state.directory) && publication == state.owner)
    identities = &state.identities;
  else if (directory == fs::path(state.referenced_directory) &&
           publication == state.referenced_owner)
    identities = &state.referenced_identities;
  if (!identities)
    return false;
  const auto declared = identities->find(name);
  catalog_identity->clear();
  struct stat st{};
  if (lstat(path.c_str(), &st) != 0)
    return errno == ENOENT && declared == identities->end();
  if (declared == identities->end())
    return false;
  std::string bytes;
  GraphCacheIo io;
  if (budget < kComponentOriginScratch ||
      !ReadGraphCache(path, &bytes, nullptr, &io, kComponentOriginLimit) ||
      io.file_identity != declared->second ||
      PinCommittedGenerationPage(path, io.file_identity) != publication ||
      !ParseComponentOrigins(bytes, origins))
    return false;
  const auto root = directory.parent_path().string();
  const auto selected = directory.filename().string();
  std::map<std::string_view, const GenerationComponentOrigin*> pinned;
  size_t remaining = budget;
  for (auto& entry : *origins) {
    const auto local = (directory / entry.first).string();
    auto& origin = entry.second;
    if (lstat(local.c_str(), &st) == 0 || errno != ENOENT ||
        origin.generation == selected)
      return false;
    const auto old = pinned.find(origin.generation);
    if (old != pinned.end()) {
      if (old->second->manifest_identity != origin.manifest_identity ||
          old->second->depth != origin.depth ||
          !old->second->owner->OwnsStrictArtifact(
              root + "/" + origin.generation + "/" + origin.artifact,
              origin.file_identity))
        return false;
      origin.owner = old->second->owner;
    } else {
      if (remaining < kComponentOriginScratch || !origin.Acquire(root) ||
          origin.owner->StrictArtifactBytes() > remaining)
        return false;
      remaining -= origin.owner->StrictArtifactBytes();
      pinned.emplace(origin.generation, &origin);
    }
  }
  *catalog_identity = io.file_identity;
  return true;
}

void DiscardStagedGenerationEmissionFile(std::string_view name) {
  auto& state = SessionService<EmissionGenerationState>();
  const auto& directory = SessionService<GenerationState>().directory;
  const auto entry = state.staged.find(name);
  if (entry == state.staged.end())
    return;
  const auto path = directory + "/" + entry->first;
  if (unlink(path.c_str()) != 0 && errno != ENOENT)
    PERROR("discard emission index %s", path.c_str());
  state.staged_bytes -= entry->second.bytes;
  state.staged.erase(entry);
}

void SetStreamedAdviceTestHook(StreamedAdviceTestHook hook) {
  SessionService<AdviceState>().streamed_test_hook = hook;
}
bool GenerationAdviceEnabled() {
  return g_flags.generate_ninja && !g_flags.import_root &&
         (g_flags.GraphOptimizationEnabled("resolved_subgraphs") ||
          g_flags.GraphOptimizationEnabled("graph_capsules"));
}
size_t GenerationAdviceSessionSlot() {
  return BuildSession::OwnedServiceSlot<AdviceState>();
}
size_t GenerationBuildSessionSlot() {
  return BuildSession::OwnedServiceSlot<GenerationState>();
}
size_t GenerationEmissionSessionSlot() {
  return BuildSession::OwnedServiceSlot<EmissionGenerationState>();
}
size_t GenerationEmissionSupportSessionSlot() {
  return BuildSession::OwnedServiceSlot<OwnedEmissionSupport>();
}
std::optional<size_t> GenerationSessionCapacityBound(size_t limit) {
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
  auto string = [&](const std::string& value) {
    return add(value.capacity(), 1) && add(1, 128);
  };
  const auto* generation = session->FindService<GenerationState>();
  if (generation &&
      (generation->writer || !add(1, sizeof(GenerationState) + 512) ||
       !string(generation->directory) ||
       !string(generation->published_directory) ||
       !string(generation->published_manifest_identity)))
    return {};
  const auto* support = session->FindService<OwnedEmissionSupport>();
  if (support && !add(1, sizeof(*support) + 512))
    return {};
  const auto* emission = session->FindService<EmissionGenerationState>();
  if (emission) {
    if (!emission->staged.empty() || emission->staged_bytes ||
        !add(1, sizeof(*emission) + 512) || !string(emission->previous) ||
        !add(emission->identities.size(),
             sizeof(decltype(emission->identities)::value_type) + 128))
      return {};
    for (const auto& item : emission->identities)
      if (!string(item.first) || !string(item.second))
        return {};
    if (emission->owner) {
      const auto owner = emission->owner->ResidentCapacityBound(limit - total);
      if (!owner || !add(*owner, 1))
        return {};
    }
  }
  const auto* advice = session->FindService<AdviceState>();
  if (!advice)
    return total;
  // Pending advice payloads and typed callbacks are outside the quiescent
  // legacy compaction receipt.
  if (!advice->staged.empty() || !advice->retained.empty() ||
      advice->streamed || advice->component_origins ||
      !advice->atom_parents.empty())
    return {};
  const auto owner = [&](const auto& value) {
    if (!value)
      return true;
    const auto capacity = value->ResidentCapacityBound(limit - total);
    return capacity && add(*capacity, 1);
  };
  if (!add(1, sizeof(AdviceState) + 1024) || !string(advice->directory) ||
      !string(advice->manifest_identity) ||
      !string(advice->selected_manifest_identity) ||
      !string(advice->referenced_directory) ||
      !string(advice->referenced_graph_name) ||
      !string(advice->referenced_manifest_identity) || !owner(advice->owner) ||
      !owner(advice->referenced_owner))
    return {};
  for (const auto* entries :
       {&advice->identities, &advice->referenced_identities}) {
    if (!add(entries->size(),
             sizeof(std::pair<const std::string, std::string>) + 128))
      return {};
    for (const auto& entry : *entries)
      if (!string(entry.first) || !string(entry.second))
        return {};
  }
  return total;
}
std::string ReadGenerationAdvicePath(const std::string& path) {
  if (!GenerationAdviceEnabled())
    return ResolveGenerationArtifact(path);
  std::error_code error;
  const std::string name = fs::path(path).filename().string();
  const std::string alias = OutputDirectory() + "/" + name;
  if (fs::is_directory(alias, error))
    return alias;
  auto& state = SessionService<AdviceState>();
  if (!state.selected) {
    state.selected = true;
    state.directory = Resolve(Root() + "/current");
    if (!state.directory.empty()) {
      state.lease = Lock(state.directory + "/.lease", LOCK_SH);
      const bool reference_candidate =
          state.lease >= 0 && g_flags.ArenaCapsules() &&
          g_flags.capsule_full_context && !g_flags.capsule_arena_snapshot &&
          g_flags.capsule_validation == Flags::CapsuleValidation::kScan &&
          g_flags.capsule_refresh == Flags::CapsuleRefresh::kRestart &&
          g_flags.capsule_admission == Flags::CapsuleAdmission::kForced;
      const std::string before =
          reference_candidate ? GetFileIdentity(state.directory + "/manifest")
                              : std::string();
      if (state.lease < 0 || !Validate(state.directory, true, &state.identities,
                                       &state.manifest_identity)) {
        if (state.lease >= 0)
          close(state.lease);
        state.lease = -1;
        state.directory.clear();
      } else if (reference_candidate) {
        const std::string after =
            GetFileIdentity(state.directory + "/manifest");
        const fs::path selected(state.directory);
        const std::string configured_root = Resolve(Root());
        if (!configured_root.empty() && before == after &&
            after == state.manifest_identity && !before.empty() &&
            before != "missing" && before != "unreadable" &&
            selected.parent_path() == fs::path(configured_root) &&
            ValidGenerationName(selected.filename().string())) {
          state.selected_manifest_identity = after;
          state.selected_reference_eligible = true;
        }
      }
    }
  }
  // Respect a caller-owned regular cache entry or an unexpected alias.
  if (state.directory.empty() ||
      !PointsTo(alias, fs::absolute(Root()).lexically_normal().string() +
                           "/current/" + name))
    return ResolveGenerationArtifact(alias);
  return state.directory + "/" + name;
}
GenerationAdviceOwner::~GenerationAdviceOwner() {
  if (descriptor_ >= 0)
    close(descriptor_);
}
std::shared_ptr<const GenerationAdviceOwner> PinGenerationAdviceOwner(
    const std::string& source,
    const std::string& checked_identity) {
  if (!GenerationAdviceEnabled())
    return nullptr;
  auto& state = SessionService<AdviceState>();
  if (!state.selected || state.lease < 0 || checked_identity.empty())
    return nullptr;
  const auto parent = fs::path(source).parent_path();
  const bool referenced = !state.referenced_directory.empty() &&
                          parent == fs::path(state.referenced_directory);
  if (!referenced && parent != fs::path(state.directory))
    return nullptr;
  const auto& identities =
      referenced ? state.referenced_identities : state.identities;
  auto& owner = referenced ? state.referenced_owner : state.owner;
  const int lease = referenced ? state.referenced_lease : state.lease;
  if (lease < 0)
    return nullptr;
  const std::string name = fs::path(source).filename().string();
  const auto found = identities.find(name);
  if (found == identities.end() ||
      (StrictAdviceChunk(name) && found->second != checked_identity) ||
      ArtifactIdentity(source, name) != found->second ||
      GetFileIdentity(source) != checked_identity)
    return nullptr;
  if (!owner) {
    ScopedFd descriptor(fcntl(lease, F_DUPFD_CLOEXEC, 3));
    if (descriptor.get() < 0)
      return nullptr;
    auto* new_owner = new GenerationAdviceOwner(descriptor.release());
    owner = std::shared_ptr<const GenerationAdviceOwner>(new_owner);
  }
  return owner;
}
std::shared_ptr<const GenerationAdviceOwner> PinCommittedGenerationPage(
    const std::string& source,
    const std::string& checked_identity) {
  if (!StrictAdviceChunk(fs::path(source).filename().string()))
    return nullptr;
  return PinGenerationAdviceOwner(source, checked_identity);
}
std::string CheckedArtifactGenerationManifest(
    const std::string& source,
    const std::string& checked_identity,
    const std::shared_ptr<const GenerationAdviceOwner>& owner) {
  if (!owner)
    return {};
  if (owner->OwnsStrictArtifact(source, checked_identity))
    return owner->StrictManifestIdentity();
  const auto& state = SessionService<AdviceState>();
  const auto directory = fs::path(source).parent_path();
  const auto* manifest =
      owner == state.owner && directory == fs::path(state.directory)
          ? &state.manifest_identity
      : owner == state.referenced_owner &&
              directory == fs::path(state.referenced_directory)
          ? &state.referenced_manifest_identity
          : nullptr;
  if (!manifest || manifest->empty() ||
      GetFileIdentity((directory / "manifest").string()) != *manifest ||
      PinCommittedGenerationPage(source, checked_identity) != owner)
    return {};
  return *manifest;
}

std::string ActivateGenerationGraphReference(
    const std::string& source,
    const std::string& checked_identity,
    std::string* origin_manifest_identity) {
  if (origin_manifest_identity)
    origin_manifest_identity->clear();
  auto& state = SessionService<AdviceState>();
  const std::string configured_root = Resolve(Root());
  if (configured_root.empty() ||
      fs::path(state.directory).parent_path() != fs::path(configured_root))
    return {};
  size_t reference_count = 0;
  for (const auto& entry : state.identities)
    if (GraphReferenceName(entry.first))
      ++reference_count;
  const std::string filename = fs::path(source).filename().string();
  if (reference_count != 1 ||
      fs::path(source).parent_path() != fs::path(state.directory) ||
      filename.size() < 4 || filename.compare(filename.size() - 4, 4, "-ref") ||
      !PinCommittedGenerationPage(source, checked_identity))
    return {};
  std::string bytes;
  GraphCacheIo ref_io;
  GraphReference ref;
  if (!ReadGraphCache(source, &bytes, nullptr, &ref_io, 8192) ||
      ref_io.file_identity != checked_identity ||
      !ParseGraphReference(bytes, &ref) ||
      filename.substr(0, filename.size() - 3) + "manifest" != ref.name)
    return {};
  const auto root = fs::path(state.directory).parent_path();
  const auto origin = root / ref.generation;
  struct stat st{};
  if (origin == fs::path(state.directory) || lstat(origin.c_str(), &st) != 0 ||
      !S_ISDIR(st.st_mode))
    return {};
  ScopedFd lease(Lock((origin / ".lease").string(), LOCK_SH));
  if (lease.get() < 0)
    return {};
  std::map<std::string, std::string> identities;
  if (!PhysicalGraphCurrent(origin.string(), ref, true, &identities))
    return {};
  std::string origin_string = origin.string();
  std::string graph_name = ref.name;
  std::string manifest_identity = ref.manifest_identity;
  std::string output_manifest =
      origin_manifest_identity ? ref.manifest_identity : std::string();
  std::string graph_path = (origin / ref.name).string();
  if (state.referenced_lease >= 0) {
    if (state.referenced_directory != origin_string ||
        state.referenced_graph_name != graph_name ||
        state.referenced_manifest_identity != manifest_identity ||
        state.referenced_identities != identities)
      return {};
    if (origin_manifest_identity)
      *origin_manifest_identity = std::move(output_manifest);
    return graph_path;
  }
  state.referenced_directory = std::move(origin_string);
  state.referenced_graph_name = std::move(graph_name);
  state.referenced_manifest_identity = std::move(manifest_identity);
  state.referenced_identities = std::move(identities);
  state.referenced_lease = lease.release();
  RecordStatCounter("capsule.snapshot.reference_activated");
  if (origin_manifest_identity)
    *origin_manifest_identity = std::move(output_manifest);
  return graph_path;
}
bool GenerationGraphReferenceActive() {
  return SessionService<AdviceState>().referenced_lease >= 0;
}
void RollbackNewGenerationGraphReference() noexcept {
  auto& state = SessionService<AdviceState>();
  if (state.referenced_lease < 0)
    return;
  state.referenced_owner.reset();
  close(state.referenced_lease);
  state.referenced_lease = -1;
  state.referenced_directory.clear();
  state.referenced_graph_name.clear();
  state.referenced_manifest_identity.clear();
  state.referenced_identities.clear();
  try {
    RecordStatCounter("capsule.snapshot.reference_rolled_back");
  } catch (...) {
  }
}
void ReleaseGenerationAdviceSelection() noexcept {
  auto& state = SessionService<AdviceState>();
  RollbackNewGenerationGraphReference();
  if (state.lease >= 0)
    close(state.lease);
  state.lease = -1;
  state.selected = false;
  state.directory.clear();
  state.manifest_identity.clear();
  state.selected_manifest_identity.clear();
  state.selected_reference_eligible = false;
  state.identities.clear();
  state.owner.reset();
}
std::string CheckedGenerationReferenceManifest(
    const std::string& graph_source,
    const std::string& graph_identity) {
  const auto& state = SessionService<AdviceState>();
  const fs::path source(graph_source);
  auto entry = state.referenced_identities.find(source.filename().string());
  if (state.referenced_directory.empty() ||
      source.parent_path() != fs::path(state.referenced_directory) ||
      source.filename() != fs::path(state.referenced_graph_name) ||
      entry == state.referenced_identities.end() ||
      entry->second != graph_identity || state.referenced_lease < 0 ||
      state.referenced_manifest_identity.empty() ||
      GetFileIdentity((source.parent_path() / "manifest").string()) !=
          state.referenced_manifest_identity ||
      !PinCommittedGenerationPage(graph_source, graph_identity))
    return {};
  return state.referenced_manifest_identity;
}
bool StageGenerationGraphReference(const std::string& graph_source,
                                   const std::string& checked_identity,
                                   size_t caller_owned,
                                   size_t budget,
                                   std::string* staged_name,
                                   std::string* origin_manifest_identity) {
  if (origin_manifest_identity)
    origin_manifest_identity->clear();
  const std::string configured_root = Resolve(Root());
  const auto source = fs::path(graph_source);
  if (!staged_name || configured_root.empty() ||
      fs::path(SessionService<AdviceState>().directory).parent_path() !=
          fs::path(configured_root) ||
      !ValidGenerationName(source.parent_path().filename().string()) ||
      !PinCommittedGenerationPage(graph_source, checked_identity))
    return false;
  const std::string name = source.filename().string();
  if (name.size() < 9 || name.compare(name.size() - 9, 9, "-manifest"))
    return false;
  const auto root =
      fs::path(SessionService<AdviceState>().directory).parent_path();
  if (source.parent_path().parent_path() != root)
    return false;
  std::string identity;
  std::map<std::string, std::string> identities;
  if (!Validate(source.parent_path().string(), true, &identities, &identity) ||
      !identities.count(name) || identities.at(name) != checked_identity)
    return false;
  const auto& state = SessionService<AdviceState>();
  if (source.parent_path() == fs::path(state.referenced_directory) &&
      (state.referenced_graph_name != name ||
       state.referenced_manifest_identity != identity))
    return false;
  for (const auto& entry : identities)
    if (GraphReferenceName(entry.first))
      return false;
  std::string bytes;
  for (const auto& field : {std::string("graph-reference-v1"),
                            source.parent_path().filename().string(), name,
                            identity, checked_identity})
    AppendGraphString(field, &bytes);
  GraphReference reference;
  if (!ParseGraphReference(bytes, &reference))
    return false;
  const std::string ref_name = name.substr(0, name.size() - 8) + "ref";
  std::string manifest_result =
      origin_manifest_identity ? identity : std::string();
  *staged_name = ref_name;
  if (bytes.capacity() > budget || caller_owned > budget - bytes.capacity() ||
      !WriteGenerationAdviceBounded(ref_name, bytes,
                                    caller_owned + bytes.capacity(), budget)) {
    staged_name->clear();
    return false;
  }
  // Statistics cannot turn an already staged reference into an unowned draft.
  try {
    RecordStatCounter("capsule.paged.reference_staged");
    RecordStatCounter("capsule.paged.reference_bytes", bytes.size());
  } catch (const std::bad_alloc&) {
  }
  if (origin_manifest_identity)
    *origin_manifest_identity = std::move(manifest_result);
  return true;
}
namespace {
// Compare the same metadata fields as GetFileIdentity without constructing
// temporary strings outside the caller's bounded draft resource.
bool BoundedIdentityMatches(std::string_view directory,
                            std::string_view name,
                            std::string_view expected) {
  char path[PATH_MAX];
  struct stat st;
  return !directory.empty() && !name.empty() &&
         ArtifactPath(directory, name, path) && stat(path, &st) == 0 &&
         MappedStatIdentity(st, expected);
}
}  // namespace
bool StageBoundedGenerationGraphReference(
    const std::string& graph_source,
    const std::string& checked_identity,
    const std::shared_ptr<const GenerationAdviceOwner>& owner,
    const std::shared_ptr<capsule_arena::MappedReservationMemoryResource>&
        workspace,
    const std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>&
        workspace_charge,
    BoundedAdviceNames* staged_names,
    std::string_view* origin_manifest_identity) try {
  if (!owner || !workspace || !workspace_charge || !staged_names ||
      !origin_manifest_identity ||
      !workspace->MatchesOwnerAndBudget(workspace_charge.get(),
                                        GenerationDraftBudget().get()))
    return false;
  *origin_manifest_identity = {};
  const auto& state = SessionService<AdviceState>();
  const size_t slash = graph_source.find_last_of('/');
  if (slash == std::string::npos)
    return false;
  const std::string_view directory(graph_source.data(), slash);
  const std::string_view name(graph_source.data() + slash + 1,
                              graph_source.size() - slash - 1);
  const bool selected = state.selected_reference_eligible && state.lease >= 0 &&
                        owner == state.owner &&
                        directory == std::string_view(state.directory);
  const bool referenced =
      state.referenced_lease >= 0 && owner == state.referenced_owner &&
      directory == std::string_view(state.referenced_directory) &&
      name == std::string_view(state.referenced_graph_name);
  if ((!selected && !referenced) || name.size() < 9 || name.size() > 255 ||
      name.substr(name.size() - 9) != "-manifest")
    return false;
  const auto& entries =
      selected ? state.identities : state.referenced_identities;
  const auto& manifest_identity = selected ? state.selected_manifest_identity
                                           : state.referenced_manifest_identity;
  bool matched = false;
  for (const auto& entry : entries) {
    if (std::string_view(entry.first) == name &&
        entry.second == checked_identity)
      matched = true;
    if (GraphReferenceName(entry.first))
      return false;
  }
  const size_t parent_slash = directory.find_last_of('/');
  const auto generation = parent_slash == std::string_view::npos
                              ? std::string_view()
                              : directory.substr(parent_slash + 1);
  if (!matched || !ValidGenerationName(generation) ||
      manifest_identity.empty() ||
      !BoundedIdentityMatches(directory, "manifest", manifest_identity) ||
      !BoundedIdentityMatches(directory, name, checked_identity))
    return false;
  std::pmr::string bytes(workspace.get()), reference_name(workspace.get());
  AppendGraphString("graph-reference-v1", &bytes);
  AppendGraphString(generation, &bytes);
  AppendGraphString(name, &bytes);
  AppendGraphString(manifest_identity, &bytes);
  AppendGraphString(checked_identity, &bytes);
  reference_name.append(name.data(), name.size() - 8);
  reference_name.append("ref");
  if (!staged_names->Push(reference_name))
    return false;
  if (!WriteGenerationAdviceBounded(reference_name, bytes, 0,
                                    16 * 1024 * 1024)) {
    staged_names->Pop();
    return false;
  }
  *origin_manifest_identity = manifest_identity;
  try {
    RecordStatCounter("capsule.paged.reference_staged");
    RecordStatCounter("capsule.paged.reference_bytes", bytes.size());
  } catch (const std::bad_alloc&) {
  }
  return true;
} catch (const std::bad_alloc&) {
  return false;
}
bool WriteGenerationAdvice(const std::string& path,
                           const std::vector<std::string_view>& parts,
                           GraphCacheIo* io) {
  ReuseAttribution attribution("reuse.cost.advice_stage");
  if (!GenerationAdviceEnabled())
    return WriteGraphCacheParts(path, parts, io);
  const std::string name = fs::path(path).filename().string();
  if (HasStreamedAdvice(SessionService<AdviceState>(), name))
    return false;
  std::error_code error;
  if (fs::is_directory(OutputDirectory() + "/" + name, error))
    return false;
  size_t length = 0;
  for (const auto& part : parts) {
    if (part.size() > kMaxGraphPayloadSize - length)
      return false;
    length += part.size();
  }
  try {
    std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation> charge;
    size_t reserve = 0;
    if (g_flags.ArenaCapsules()) {
      if (length > (capsule_admission::kDraftLimit - 4096) / 2 ||
          name.size() >
              (capsule_admission::kDraftLimit - 4096 - length * 2) / 2)
        return false;
      reserve = length * 2 + name.size() * 2 + 4096;
      const size_t existing = GenerationAdviceStagedCapacity();
      if (existing > capsule_admission::kDraftLimit ||
          reserve > capsule_admission::kDraftLimit - existing)
        return false;
      charge = GenerationDraftBudget()->Reserve(reserve);
      if (!charge || charge->bytes() != reserve)
        return false;
    }
    std::string bytes;
    if (charge)
      bytes.reserve(length);
    for (const auto& part : parts) {
      RecordStatCounter("reuse.bytes.staged_copy", part.size());
      bytes.append(part);
    }
    if (charge && bytes.capacity() + name.capacity() + 512 > reserve)
      return false;
    auto& state = SessionService<AdviceState>();
    if (state.component_origins && state.component_origins->Contains(name))
      return false;
    auto found = state.staged.find(name);
    if (found != state.staged.end()) {
      if (charge &&
          !charge->Reduce(found->first.capacity() + bytes.capacity() + 512))
        return false;
      found->second = AdviceState::Staged{std::move(charge), std::move(bytes)};
    } else {
      auto result = state.staged.emplace(
          name, AdviceState::Staged{std::move(charge), std::move(bytes)});
      if (result.first->second.charge &&
          !result.first->second.charge->Reduce(
              result.first->first.capacity() +
              result.first->second.bytes.capacity() + 512)) {
        state.staged.erase(result.first);
        return false;
      }
    }
    state.retained.erase(name);
    return true;
  } catch (const std::bad_alloc&) {
    return false;
  }
}
size_t GenerationAdviceStagedCapacity() {
  size_t total = 0;
  for (const auto& entry : SessionService<AdviceState>().staged) {
    if (entry.first.capacity() > SIZE_MAX - 512 ||
        entry.second.bytes.capacity() > SIZE_MAX - 512 - entry.first.capacity())
      return SIZE_MAX;
    const size_t add =
        entry.first.capacity() + entry.second.bytes.capacity() + 512;
    if (add > SIZE_MAX - total)
      return SIZE_MAX;
    total += add;
  }
  const auto& catalogs = SessionService<AdviceState>().component_origins;
  if (catalogs) {
    for (size_t c = 0; c < catalogs->count; ++c) {
      const auto& catalog = catalogs->entries[c].origins;
      if (!catalog)
        return SIZE_MAX;
      for (size_t i = 0; i < catalog->size(); ++i) {
        const auto& origin = catalog->Origin(i);
        if (!origin)
          return SIZE_MAX;
        const size_t add =
            catalog->Name(i).size() + origin->generation.capacity() +
            origin->artifact.capacity() + origin->manifest_identity.capacity() +
            origin->file_identity.capacity() + 1024;
        if (add > SIZE_MAX - total)
          return SIZE_MAX;
        total += add;
      }
    }
  }
  for (const auto& item : SessionService<AdviceState>().atom_parents) {
    const auto& parent = item.second.reference;
    const size_t bytes = item.first.capacity() + parent.source.capacity() +
                         parent.graph_identity.capacity() +
                         parent.manifest_identity.capacity() +
                         parent.owner->StrictArtifactBytes() + 1024;
    if (bytes > SIZE_MAX - total)
      return SIZE_MAX;
    total += bytes;
  }
  const auto& streamed = SessionService<AdviceState>().streamed;
  if (streamed) {
    const size_t add = streamed->resource->reserved_bytes();
    if (add > SIZE_MAX - total)
      return SIZE_MAX;
    total += add;
  }
  return total;
}
std::shared_ptr<capsule_arena::ComponentSnapshot::Budget>
GenerationDraftBudget() {
  static auto budget =
      std::make_shared<capsule_arena::ComponentSnapshot::Budget>(
          capsule_admission::kDraftLimit);
  return budget;
}
size_t GenerationAdviceRemainingArtifactSlots() {
  const auto& state = SessionService<AdviceState>();
  size_t count = 11;
  if (GenerationAdviceEnabled())
    count += 3 + (g_flags.GraphOptimizationEnabled("graph_capsules") ? 1 : 0);
  if (state.staged.size() > 256 - count)
    return 0;
  count += state.staged.size();
  if (state.retained.size() > 256 - count)
    return 0;
  count += state.retained.size();
  if (state.streamed) {
    if (state.streamed->entries.size() > 256 - count)
      return 0;
    count += state.streamed->entries.size();
  }
  if (!SessionService<EmissionGenerationState>().staged.empty())
    ++count;
  return count < 256 ? 256 - count : 0;
}
bool WriteGenerationAdviceBounded(std::string_view path,
                                  std::string_view part,
                                  size_t caller_owned,
                                  size_t budget) {
  const size_t slash = path.find_last_of('/');
  const std::string_view basename(
      path.data() + (slash == std::string::npos ? 0 : slash + 1),
      path.size() - (slash == std::string::npos ? 0 : slash + 1));
  if (basename.size() > 255)
    return false;
  try {
    // The temporary name coexists with the separately charged staged map key.
    const size_t name_reserve = basename.size() * 2 + 512;
    auto name_charge = GenerationDraftBudget()->Reserve(name_reserve);
    if (!name_charge || name_charge->bytes() != name_reserve)
      return false;
    const std::string name(basename);
    if (name.capacity() + 512 > name_charge->bytes())
      return false;
    auto& state = SessionService<AdviceState>();
    if (!GenerationAdviceEnabled() || !StrictAdviceChunk(name) ||
        state.staged.count(name) || state.retained.count(name) ||
        HasStreamedAdvice(state, name) || part.size() > 2 * 1024 * 1024 ||
        part.size() > (SIZE_MAX - 4096) / 2 ||
        GenerationAdviceRemainingArtifactSlots() == 0)
      return false;
    const std::string_view directory =
        g_flags.ninja_dir ? g_flags.ninja_dir : ".";
    char output_path[PATH_MAX];
    if (!ArtifactPath(directory, name, output_path))
      return false;
    struct stat metadata;
    if (stat(output_path, &metadata) == 0 && S_ISDIR(metadata.st_mode))
      return false;
    const size_t existing = GenerationAdviceStagedCapacity();
    // libc++ grows a fresh string by no more than twice the requested bytes;
    // include fixed allowances for its allocation and the map node/name.
    const size_t reserve = part.size() * 2 + name.size() * 2 + 4096;
    if (existing > budget || caller_owned > budget - existing ||
        reserve > budget - existing - caller_owned)
      return false;
    auto charge = GenerationDraftBudget()->Reserve(reserve);
    if (!charge || charge->bytes() != reserve)
      return false;
    std::string bytes(part);
    if (bytes.capacity() + 2 * name.size() + 512 > reserve)
      return false;
    auto inserted = state.staged.emplace(
        name, AdviceState::Staged{std::move(charge), std::move(bytes)});
    if (!inserted.second ||
        !inserted.first->second.charge->Reduce(
            inserted.first->first.capacity() +
            inserted.first->second.bytes.capacity() + 512)) {
      if (inserted.second)
        state.staged.erase(inserted.first);
      return false;
    }
    return true;
  } catch (const std::bad_alloc&) {
    return false;
  }
}
bool BoundedAdviceNames::Push(std::string_view name) {
  if (size_ == names_.size() || name.empty() || name.size() > 255)
    return false;
  memcpy(names_[size_].data(), name.data(), name.size());
  lengths_[size_] = static_cast<uint16_t>(name.size());
  ++size_;
  return true;
}
void BoundedAdviceNames::Pop() {
  if (size_)
    --size_;
}
std::string_view BoundedAdviceNames::At(size_t index) const {
  if (index >= size_)
    return {};
  return {names_[index].data(), lengths_[index]};
}
static void DiscardAdvice(std::string_view name) {
  auto& state = SessionService<AdviceState>();
  DiscardStreamedAdvice(&state, name);
  if (state.component_origins) {
    state.component_origins->Erase(name);
    if (!state.component_origins->count)
      state.component_origins.reset();
  }
  const auto staged = state.staged.find(name);
  if (staged != state.staged.end())
    state.staged.erase(staged);
  const auto parent = state.atom_parents.find(name);
  if (parent != state.atom_parents.end())
    state.atom_parents.erase(parent);
}
void DiscardStagedGenerationAdvice(const BoundedAdviceNames& paths,
                                   size_t owned_count) {
  for (size_t i = 0; i < owned_count && i < paths.size(); ++i)
    DiscardAdvice(paths.At(i));
}
bool BoundedComponentOrigins::Push(
    std::string_view name,
    std::shared_ptr<const GenerationComponentOrigin> origin) {
  if (!origin || name.empty() || name.size() > 255 || size_ == entries_.size())
    return false;
  for (size_t i = 0; i < size_; ++i)
    if (Name(i) == name)
      return false;
  auto& entry = entries_[size_++];
  memcpy(entry.name.data(), name.data(), name.size());
  entry.length = static_cast<uint16_t>(name.size());
  entry.origin = std::move(origin);
  return true;
}
std::string_view BoundedComponentOrigins::Name(size_t index) const {
  if (index >= size_)
    return {};
  return {entries_[index].name.data(), entries_[index].length};
}
const std::shared_ptr<const GenerationComponentOrigin>&
BoundedComponentOrigins::Origin(size_t index) const {
  static const std::shared_ptr<const GenerationComponentOrigin> empty;
  return index < size_ ? entries_[index].origin : empty;
}
bool StageGenerationComponentOrigins(
    std::string_view path,
    std::shared_ptr<BoundedComponentOrigins> origins,
    size_t caller_owned,
    size_t budget,
    std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation> charge,
    std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>
        validation_charge) try {
  const size_t slash = path.find_last_of('/');
  const auto basename =
      path.substr(slash == std::string_view::npos ? 0 : slash + 1);
  auto draft_budget = GenerationDraftBudget();
  if (basename.size() > 255 || !charge || !validation_charge || !origins ||
      !origins->Resource() || charge.get() == validation_charge.get() ||
      origins->Resource()->MatchesOwnerAndBudget(charge.get(),
                                                 draft_budget.get()) ||
      origins->Resource()->MatchesOwnerAndBudget(validation_charge.get(),
                                                 draft_budget.get()) ||
      !charge->BelongsToBudget(draft_budget.get()) ||
      !validation_charge->BelongsToBudget(draft_budget.get()) ||
      validation_charge->bytes() != kComponentOriginScratch ||
      !origins->IsSealedForBudget(draft_budget.get()))
    return false;
  if (!validation_charge->SealAgainstTransfer())
    return false;
  const size_t name_reserve = basename.size() * 2 + 512;
  auto name_charge = GenerationDraftBudget()->Reserve(name_reserve);
  if (!name_charge || name_charge->bytes() != name_reserve)
    return false;
  const std::string filename(basename);
  if (filename.capacity() + 512 > name_reserve ||
      !HasComponentOriginSuffix(filename) || !origins->size() ||
      caller_owned > budget ||
      kComponentOriginScratch > budget - caller_owned ||
      GenerationAdviceStagedCapacity() >
          budget - caller_owned - kComponentOriginScratch)
    return false;
  const size_t covered = charge->bytes();
  size_t actual = 0;
  auto account = [&](size_t bytes) {
    if (bytes > covered - actual)
      return false;
    actual += bytes;
    return true;
  };
  if (!account(2048) || !account(filename.capacity()))
    return false;
  for (size_t i = 0; i < origins->size(); ++i) {
    const auto& item = origins->Origin(i);
    if (!item || !item->owner || !account(1024) ||
        !account(origins->Name(i).size()) ||
        !account(item->generation.capacity()) ||
        !account(item->artifact.capacity()) ||
        !account(item->manifest_identity.capacity()) ||
        !account(item->file_identity.capacity()) ||
        !account(item->owner->StrictArtifactBytes()))
      return false;
  }
  capsule_arena::MappedReservationMemoryResource validation(
      capsule_arena::MappedReservationMemoryResource::PreReservedTag{},
      validation_charge, draft_budget.get());
  std::pmr::string root(&validation);
  if (!MappedGenerationRoot(&validation, &root))
    return false;
  auto& state = SessionService<AdviceState>();
  if (state.staged.count(filename) ||
      (state.component_origins && state.component_origins->Contains(filename)))
    return false;
  std::pmr::string bytes(origins->resource());
  AppendGraphString("component-origins-v1", &bytes);
  for (size_t i = 0; i < origins->size(); ++i) {
    const auto& source = origins->Origin(i);
    const auto name = origins->Name(i);
    if (!source || !source->owner || HasStreamedAdvice(state, name) ||
        state.staged.count(name) || state.retained.count(name) ||
        !ComponentOriginFields(name, *source) ||
        !ComponentOriginCurrentMapped(root, *source, &validation))
      return false;
    for (const auto& field : {name, std::string_view(source->generation),
                              std::string_view(source->artifact),
                              std::string_view(source->manifest_identity),
                              std::string_view(source->file_identity)})
      AppendGraphString(field, &bytes);
    char number[32];
    auto encoded =
        std::to_chars(number, number + sizeof(number), source->payload_bytes);
    if (encoded.ec != std::errc{})
      return false;
    AppendGraphString(std::string_view(number, encoded.ptr - number), &bytes);
    encoded = std::to_chars(number, number + sizeof(number), source->depth);
    if (encoded.ec != std::errc{})
      return false;
    AppendGraphString(std::string_view(number, encoded.ptr - number), &bytes);
  }
  RecordStatCounter("capsule.component.origin_validation_reserved_bytes",
                    validation_charge->bytes());
  RecordStatCounter("capsule.component.origin_validation_mapped_bytes",
                    validation.mapped_bytes());
  RecordStatMaximum("capsule.component.origin_validation_peak_mapped_bytes",
                    validation.mapped_bytes());
  RecordStatMaximum("capsule.component.origin_validation_peak_requested_bytes",
                    validation.peak_requested_bytes());
  if (caller_owned > budget || bytes.capacity() > budget - caller_owned ||
      !WriteGenerationAdviceBounded(filename, bytes,
                                    caller_owned + bytes.capacity(), budget))
    return false;
  try {
    auto staged = state.staged.find(filename);
    if (staged == state.staged.end())
      return false;
    staged->second.origin_charge = std::move(charge);
    staged->second.origin_validation_charge = std::move(validation_charge);
    if (!state.component_origins)
      state.component_origins = std::allocate_shared<ComponentOriginCatalog>(
          capsule_arena::SharedResourceAllocator<ComponentOriginCatalog>(
              origins->Resource()));
    if (!state.component_origins->Insert(filename, origins)) {
      origins.reset();
      if (!state.component_origins->count)
        state.component_origins.reset();
      state.staged.erase(filename);
      return false;
    }
  } catch (const std::bad_alloc&) {
    origins.reset();
    if (state.component_origins && !state.component_origins->count)
      state.component_origins.reset();
    state.staged.erase(filename);
    return false;
  }
  return true;
} catch (const std::bad_alloc&) {
  return false;
}
bool StageGenerationAtomParent(const std::string& path,
                               const GenerationAtomParent& parent,
                               size_t caller_owned,
                               size_t budget,
                               std::function<bool()> current,
                               std::string* staged_name) try {
  if (!staged_name || !current || caller_owned > budget ||
      kComponentOriginScratch > budget - caller_owned ||
      GenerationAdviceStagedCapacity() >
          budget - caller_owned - kComponentOriginScratch)
    return false;
  const fs::path source(parent.source);
  const std::string graph =
      fs::path(path).filename().string() + ".chunk-paged-manifest";
  const auto name = AtomParentName(graph);
  const auto root = Resolve(Root());
  if (name.empty() || root.empty() ||
      source.parent_path().parent_path() != fs::path(root) ||
      source.filename() != graph)
    return false;
  auto owner = GenerationAdviceOwner::OpenStrictOrigin(
      source.parent_path().string(), parent.manifest_identity);
  if (!owner ||
      !owner->OwnsStrictArtifact(parent.source, parent.graph_identity) ||
      owner->StrictArtifactBytes() > budget - caller_owned)
    return false;
  auto& state = SessionService<AdviceState>();
  if (state.atom_parents.count(name) || state.staged.count(name))
    return false;
  std::string bytes;
  for (const auto& item : {std::string("graph-reference-v1"),
                           source.parent_path().filename().string(), graph,
                           parent.manifest_identity, parent.graph_identity})
    AppendGraphString(item, &bytes);
  GraphReference ref;
  const size_t held = owner->StrictArtifactBytes() + 2048 + bytes.capacity();
  if (held > budget - caller_owned || !current() ||
      !ParseGraphReference(bytes, &ref) ||
      !WriteGenerationAdviceBounded(name, bytes, caller_owned + held, budget))
    return false;
  try {
    state.atom_parents.emplace(name,
                               AdviceState::CheckedAtomParent{
                                   {parent.source, parent.graph_identity,
                                    parent.manifest_identity, std::move(owner)},
                                   std::move(current)});
    *staged_name = name;
  } catch (const std::bad_alloc&) {
    state.atom_parents.erase(name);
    state.staged.erase(name);
    return false;
  }
  return true;
} catch (const std::bad_alloc&) {
  return false;
}

bool WriteGenerationAdviceStreamingBounded(std::string_view path,
                                           std::string_view part) try {
  auto& generation = SessionService<GenerationState>();
  if (!generation.writer)
    return WriteGenerationAdviceBounded(path, part, 0,
                                        capsule_admission::kDraftLimit);
  if (!GenerationAdviceEnabled() ||
      generation.directory != generation.writer->directory() ||
      part.size() > 2 * 1024 * 1024)
    return false;
  const size_t slash = path.find_last_of('/');
  const auto name =
      path.substr(slash == std::string_view::npos ? 0 : slash + 1);
  if (name.empty() || name.size() > 255 ||
      name.find('\0') != std::string_view::npos || !StrictAdviceChunk(name) ||
      !GenerationAdviceRemainingArtifactSlots())
    return false;
  auto& state = SessionService<AdviceState>();
  if (state.staged.count(name) || state.retained.count(name) ||
      HasStreamedAdvice(state, name))
    return false;
  const std::string_view output = g_flags.ninja_dir ? g_flags.ninja_dir : ".";
  char public_path[PATH_MAX], private_path[PATH_MAX];
  if (output.empty() || generation.directory.empty() ||
      !ArtifactPath(output, name, public_path) ||
      !ArtifactPath(generation.directory, name, private_path))
    return false;
  struct stat metadata;
  if (stat(public_path, &metadata) == 0 && S_ISDIR(metadata.st_mode))
    return false;
  if (!state.streamed) {
    auto ticket = GenerationDraftBudget()->Reserve(4096);
    if (!ticket || ticket->bytes() != 4096)
      return false;
    auto resource =
        capsule_arena::MappedReservationMemoryResource::Create(ticket);
    state.streamed = std::allocate_shared<AdviceState::Streamed>(
        capsule_arena::SharedResourceAllocator<AdviceState::Streamed>(resource),
        resource, generation.directory);
  }
  auto& streamed = *state.streamed;
  if (!streamed.valid || std::string_view(streamed.directory) !=
                             std::string_view(generation.directory))
    return false;
  std::pmr::string key(name, streamed.resource.get());
  auto inserted = streamed.entries.try_emplace(std::move(key));
  if (!inserted.second)
    return false;
  const int fd = open(
      private_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (fd < 0) {
    streamed.entries.erase(inserted.first);
    if (streamed.entries.empty())
      state.streamed.reset();
    return false;
  }
  inserted.first->second.fd = fd;
  const bool opened =
      !state.streamed_test_hook ||
      state.streamed_test_hook(StreamedAdviceTestPhase::kAfterOpen,
                               private_path, fd);
  const size_t written = opened ? WriteGraphCacheFrame(fd, part) : 0;
  bool ok = written != 0;
  auto& file = inserted.first->second;
  const bool recorded = fstat(fd, &file.identity) == 0 &&
                        S_ISREG(file.identity.st_mode) &&
                        file.identity.st_nlink == 1 &&
                        file.identity.st_size == static_cast<off_t>(written);
  if (ok && state.streamed_test_hook)
    ok = state.streamed_test_hook(StreamedAdviceTestPhase::kAfterWrite,
                                  private_path, fd);
  const bool same_file =
      recorded && StreamedAdviceMatches(generation.directory, name, file);
  ok = ok && same_file;
  if (!ok) {
    // Leave an uncertain path untouched; this private transaction must abort.
    streamed.valid = false;
    streamed.entries.erase(inserted.first);
    return false;
  }
  try {
    RecordStatCounter("reuse.bytes.streamed_stage", part.size());
    RecordStatCounter("capsule.paged.streamed_stage_pages");
  } catch (const std::bad_alloc&) {
  }
  return true;
} catch (const std::bad_alloc&) {
  return false;
}
void DiscardStagedGenerationAdvice(const std::vector<std::string>& paths,
                                   size_t owned_count) {
  for (size_t i = 0; i < owned_count && i < paths.size(); ++i)
    DiscardAdvice(paths[i]);
}
bool RetainCheckedGenerationAdvice(
    const std::string& path,
    const std::string& source,
    const std::string& checked_identity,
    std::shared_ptr<const std::string> checked_payload) {
  const std::string name = fs::path(path).filename().string();
  auto& state = SessionService<AdviceState>();
  if (HasStreamedAdvice(state, name))
    return false;
  if (!GenerationAdviceEnabled() || !AdviceChunk(name) || !state.selected ||
      state.lease < 0 || !checked_payload ||
      checked_payload->size() > 256 * 1024 * 1024 || checked_identity.empty() ||
      fs::path(source).parent_path() != fs::path(state.directory) ||
      fs::path(source).filename() != name ||
      GetFileIdentity(source) != checked_identity)
    return false;
  const auto stable = ArtifactIdentity(source, name);
  if (stable.empty())
    return false;
  if (StrictAdviceChunk(name)) {
    const auto committed = state.identities.find(name);
    if (committed == state.identities.end() || committed->second != stable ||
        committed->second != checked_identity)
      return false;
  }
  state.staged.erase(name);
  state.retained.insert_or_assign(
      name, AdviceState::Retained{source, checked_identity, stable,
                                  std::move(checked_payload)});
  return true;
}
std::string CurrentGenerationPointer() {
  return Root() + "/current";
}
std::string GenerationStagingDirectory() {
  return SessionService<GenerationState>().directory;
}
bool OwnedEmissionGraphSupported() {
  auto& support = SessionService<OwnedEmissionSupport>();
  if (support.checked)
    return support.supported;
  support.checked = true;
  const char* test = getenv("OMKTR_TEST_OWNED_INPUT");
  if (test && !strcmp(test, "child-unavailable"))
    return false;
#if defined(__linux__) && defined(SYS_memfd_create) && defined(F_ADD_SEALS)
  ScopedFd probe(
      static_cast<int>(syscall(SYS_memfd_create, "omktr-owned-probe", 3U)));
  if (probe.get() < 0 ||
      fcntl(probe.get(), F_ADD_SEALS,
            F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) != 0)
    return false;
  const std::string path = "/proc/" + std::to_string(getpid()) + "/fd/" +
                           std::to_string(probe.get());
  const pid_t child = fork();
  if (child < 0)
    return false;
  if (!child) {
    close(probe.get());
    const int opened = open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (opened >= 0)
      close(opened);
    _exit(opened < 0 ? 1 : 0);
  }
  int status = 0;
  support.supported = HANDLE_EINTR(waitpid(child, &status, 0)) == child &&
                      WIFEXITED(status) && WEXITSTATUS(status) == 0;
#endif
  return support.supported;
}
bool ValidateGenerationEmissionBinding(std::string_view line,
                                       const std::string& directory) {
  constexpr std::string_view binding = "omktr_emission_dir = ";
  if (!HasPrefix(line, binding) || line.empty() || line.back() != '\n')
    return false;
  const auto encoded =
      line.substr(binding.size(), line.size() - binding.size() - 1);
  if (encoded.size() >= 2 * PATH_MAX)
    return false;
  std::string decoded;
  for (size_t i = 0; i < encoded.size(); ++i) {
    char c = encoded[i];
    if (c == '$') {
      if (++i == encoded.size() ||
          (encoded[i] != '$' && encoded[i] != ':' && encoded[i] != ' '))
        return false;
      c = encoded[i];
    }
    decoded += c;
  }
  return Resolve(decoded) == directory;
}
void EnableGenerationPublicationReceipt() {
  SessionService<GenerationState>().capture_receipt = true;
}
void ObserveGenerationPublication(GenerationPublicationPhase* phase) {
  SessionService<GenerationState>().publication_phase = phase;
}
bool GenerationPublicationReceipt(std::string* directory,
                                  std::string* manifest_identity) {
  const auto& state = SessionService<GenerationState>();
  if (!directory || !manifest_identity || state.published_directory.empty() ||
      state.published_manifest_identity.empty())
    return false;
  *directory = state.published_directory;
  *manifest_identity = state.published_manifest_identity;
  return true;
}
GenerationSelectionFence::GenerationSelectionFence(
    const std::string& directory,
    std::string_view manifest_identity) {
  if (directory.empty() || manifest_identity.empty())
    return;
  const std::string root = Root();
  ScopedFd descriptor(Lock(root + "/.writer", LOCK_SH | LOCK_NB));
  if (descriptor.get() < 0 || Resolve(root + "/current") != directory)
    return;
  std::string manifest;
  GraphCacheIo io;
  const std::string path = directory + "/manifest";
  valid_ = ReadGraphCache(path, &manifest, nullptr, &io, 256 * 1024) &&
           io.file_identity == manifest_identity &&
           GetFileIdentity(path) == manifest_identity;
  if (valid_) {
    descriptor_ = descriptor.release();
  }
}
GenerationSelectionFence::~GenerationSelectionFence() {
  if (descriptor_ >= 0)
    close(descriptor_);
}
std::string ResolveGenerationArtifact(const std::string& path) {
  std::error_code error;
  if (!fs::is_symlink(path, error))
    return path;
  const std::string resolved = Resolve(path);
  if (resolved.empty() ||
      fs::path(resolved).filename() != fs::path(path).filename())
    return path;
  const std::string parent = fs::path(resolved).parent_path().string();
  return Validate(parent) ? resolved : path;
}
std::string GenerationPath(const std::string& directory,
                           const std::string& name) {
  const auto& pinned = SessionService<GenerationState>().directory;
  if (pinned.empty())
    return directory + "/" + name;
  const std::string_view suffix =
      g_flags.ninja_suffix ? g_flags.ninja_suffix : "";
  for (const auto& entry : kBundleNames)
    if (entry.Matches(name, suffix))
      return pinned + "/" + name;
  const auto artifacts = Artifacts();
  const bool bundled =
      std::find(artifacts.begin(), artifacts.end(), name) != artifacts.end() ||
      name == ".kati_stamp" + Suffix() + ".tmp";
  return (bundled ? pinned : directory) + "/" + name;
}
GenerationReader::GenerationReader(const std::string& explicit_directory,
                                   EmissionValidation emission) {
  auto& state = SessionService<GenerationState>();
  previous_ = state.directory;
  directory_ = explicit_directory.empty() ? Resolve(Root() + "/current")
                                          : Resolve(explicit_directory);
  if (directory_.empty())
    return;
  descriptor_ = Lock(directory_ + "/.lease", LOCK_SH);
  std::map<std::string, std::string> identities;
  if (descriptor_ < 0 ||
      !Validate(directory_, false, &identities, nullptr, true,
                emission == EmissionValidation::kOwnedLoader))
    return;
  const auto recipe_manifest = identities.find(kRecipeDescriptorManifest);
  if (recipe_manifest != identities.end())
    recipe_manifest_identity_ = recipe_manifest->second;
  artifact_identities_ = std::move(identities);
  if (explicit_directory.empty()) {
    // A missing public artifact also requires repair; do not silently accept a
    // valid hidden bundle whose entry points have been removed.
    const auto current =
        fs::absolute(Root()).lexically_normal().string() + "/current";
    const auto selected = std::string(Basename(directory_));
    const bool direct_pointer = PointsTo(current, selected);
    for (const auto& name : Artifacts()) {
      if (!PublicArtifact(name))
        continue;
      if (!fs::exists(directory_ + "/" + name))
        continue;
      const auto public_path = OutputDirectory() + "/" + name;
      // Our own aliases have an exact form. Validate their link bytes once;
      // avoid resolving every ancestor repeatedly. Custom aliases still take
      // the canonical path check, and a changed pointer rejects the fast path.
      if (!(direct_pointer && PointsTo(public_path, current + "/" + name)) &&
          Resolve(public_path) != directory_ + "/" + name)
        return;
    }
    if (direct_pointer && !PointsTo(current, selected))
      return;
  }
  state.directory = directory_;
  valid_ = true;
}

GenerationOwnedEmissionGraph::~GenerationOwnedEmissionGraph() {
  if (descriptor_ >= 0)
    close(descriptor_);
  if (lease_ >= 0)
    close(lease_);
}

std::shared_ptr<const GenerationOwnedEmissionGraph>
GenerationReader::OpenOwnedEmissionGraph(const std::string& graph,
                                         size_t budget) const try {
#if defined(__linux__) && defined(SYS_memfd_create) && defined(F_ADD_SEALS)
  const size_t kOwnedGraphLimit = std::min<size_t>(budget, 128 * 1024 * 1024);
  // Keep the launcher's existing conservative size guard. The shared pools
  // below account the actual checked scratch and immutable file separately.
  constexpr size_t kScratchReserve = 40 * 1024 * 1024;
  if (kOwnedGraphLimit <= kScratchReserve)
    return {};
  const auto manifest = artifact_identities_.find(kEmissionManifest);
  const auto artifact = artifact_identities_.find(graph);
  if (!valid_ || manifest == artifact_identities_.end() ||
      artifact == artifact_identities_.end() || graph.find('/') != graph.npos)
    return {};
  auto scratch = ReserveEmission(GenerationDraftBudget(), 16 * 1024);
  if (!scratch)
    return {};
  capsule_arena::ReservationMemoryResource memory(scratch);
  std::shared_ptr<EmissionReservation> index_charge;
  std::map<std::string, std::string> shards;
  if (!ReadEmissionManifest(directory_, manifest->second, &shards, nullptr,
                            &index_charge))
    return {};
  const std::string path = directory_ + "/" + graph;
  ScopedFd source(
      open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
  struct stat before{}, after{};
  if (source.get() < 0 || fstat(source.get(), &before) ||
      !S_ISREG(before.st_mode) || before.st_size <= 0 ||
      static_cast<uint64_t>(before.st_size) >
          (kOwnedGraphLimit - kScratchReserve) / 2 ||
      GetFileIdentityFromStat(before) != artifact->second)
    return {};
  std::pmr::string root(static_cast<size_t>(before.st_size), '\0', &memory);
  size_t offset = 0;
  while (offset < root.size()) {
    const ssize_t count = HANDLE_EINTR(
        read(source.get(), root.data() + offset, root.size() - offset));
    if (count <= 0)
      return {};
    offset += static_cast<size_t>(count);
  }
  if (fstat(source.get(), &after) ||
      GetFileIdentityFromStat(after) != artifact->second ||
      GetFileIdentity(path) != artifact->second)
    return {};
  const auto accepted = graph_capsule::AcceptedBudget();
  const size_t previously_accepted = accepted->retained_bytes();
  auto charge = ReserveEmission(accepted, 4096);
  if (!charge) {
    RecordStatCounter("emission.shards.accepted_capacity_refused");
    return {};
  }
  ScopedFd owned(
      static_cast<int>(syscall(SYS_memfd_create, "omktr-owned-graph", 3U)));
  if (owned.get() < 0)
    return {};
  size_t written = 0, checked_bytes = 0, mapped = 0;
  const size_t loader_budget =
      kOwnedGraphLimit - kScratchReserve - 2 * root.size();
  auto append = [&](std::string_view bytes) {
    if (bytes.size() > loader_budget - written)
      return false;
    if (bytes.size() > mapped - written) {
      const auto capacity = RoundedEmissionBytes(written + bytes.size());
      if (!capacity || !charge->Grow(*capacity - mapped)) {
        RecordStatCounter("emission.shards.accepted_capacity_refused");
        return false;
      }
      mapped = *capacity;
    }
    while (!bytes.empty()) {
      const ssize_t n =
          HANDLE_EINTR(write(owned.get(), bytes.data(), bytes.size()));
      if (n <= 0)
        return false;
      written += static_cast<size_t>(n);
      bytes.remove_prefix(static_cast<size_t>(n));
    }
    return true;
  };
  constexpr std::string_view prefix = "include ${omktr_emission_dir}/";
  bool binding_seen = false;
  std::pmr::set<std::pmr::string> visited(&memory);
  std::function<bool(std::string_view, size_t)> expand;
  expand = [&](std::string_view text, size_t depth) {
    if (depth > 16)
      return false;
    while (!text.empty()) {
      const size_t end = text.find('\n');
      if (end == text.npos)
        return false;
      const auto line = text.substr(0, end + 1);
      text.remove_prefix(end + 1);
      if (!depth && HasPrefix(line, "omktr_emission_dir") &&
          line.size() > sizeof("omktr_emission_dir") - 1 &&
          (line[sizeof("omktr_emission_dir") - 1] == ' ' ||
           line[sizeof("omktr_emission_dir") - 1] == '=')) {
        if (binding_seen ||
            !ValidateGenerationEmissionBinding(line, directory_))
          return false;
        binding_seen = true;
      }
      if (!HasPrefix(line, prefix)) {
        // Index pages contain only generated include records. Treat any
        // other spelling as an unsupported representation, never as input.
        if (depth || !append(line))
          return false;
        continue;
      }
      if (!binding_seen)
        return false;
      const auto include =
          line.substr(prefix.size(), line.size() - prefix.size() - 1);
      if (!EmissionFileName(include))
        return false;
      const std::string name(include);
      const auto entry = shards.find(name);
      if (entry == shards.end() || !visited.emplace(include).second)
        return false;
      std::pmr::string bytes(&memory);
      if (!ReadCheckedEmissionFile(directory_ + "/" + name, entry->second,
                                   &bytes) ||
          bytes.size() > kEmissionBytes - checked_bytes)
        return false;
      checked_bytes += bytes.size();
      if (HasPrefix(name, ".omktr-emission-index-")) {
        if (!expand(bytes, depth + 1))
          return false;
      } else if (!HasPrefix(name, ".omktr-emission-leaf-") || !append(bytes)) {
        return false;
      }
    }
    return true;
  };
  if (!expand(root, 0) || visited.size() != shards.size() || visited.empty() ||
      fcntl(owned.get(), F_ADD_SEALS,
            F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL) != 0)
    return {};
  RecordStatCounter("emission.shards.owned_launch_files", visited.size());
  RecordStatCounter("emission.shards.owned_root_bytes", root.size());
  RecordStatCounter("emission.shards.owned_launch_bytes", checked_bytes);
  RecordStatCounter("emission.shards.owned_loader_bytes", written);
  ScopedFd lease(fcntl(descriptor_, F_DUPFD_CLOEXEC, 0));
  if (lease.get() < 0)
    return {};
  auto result = std::shared_ptr<GenerationOwnedEmissionGraph>(
      new GenerationOwnedEmissionGraph);
  RecordStatCounter("emission.shards.owned_budget_charged", charge->bytes());
  RecordStatMaximum("emission.shards.other_accepted_capacity",
                    previously_accepted);
  RecordStatMaximum(
      "emission.shards.owned_loader_draft_capacity",
      memory.peak_requested_bytes() + index_charge->bytes() + 16 * 1024);
  result->charge_ = std::move(charge);
  result->descriptor_ = owned.release();
  result->lease_ = lease.release();
  return result;
#else
  (void)graph;
  (void)budget;
  return {};
#endif
} catch (const std::bad_alloc&) {
  return {};
}
int GenerationReader::InheritLease() {
  // Keep the lease in the launcher shell itself. This avoids an additional
  // supervisor process, and its Ninja child closes the duplicated descriptor.
  const int inherited = fcntl(descriptor_, F_DUPFD, 20);
  if (inherited < 0)
    PERROR("inherit generation lease");
  close(descriptor_);
  descriptor_ = inherited;
  return inherited;
}
GenerationReader::~GenerationReader() {
  SessionService<GenerationState>().directory = previous_;
  if (descriptor_ >= 0)
    close(descriptor_);
}

static void CheckManagedAliases(const std::vector<std::string>& artifacts) {
  const auto directory = OutputDirectory() + "/";
  const auto current =
      fs::absolute(Root()).lexically_normal().string() + "/current/";
  // A graph can be absent even when an unrelated env.sh or launcher is
  // present. Check the entire public set before replacing the first alias.
  for (const auto& name : artifacts) {
    if (!PublicArtifact(name))
      continue;
    const std::string path = directory + name;
    // The common case on repeat builds needs only one readlink per alias.
    if (PointsTo(path, current + name))
      continue;
    struct stat st;
    if (lstat(path.c_str(), &st) != 0) {
      if (errno == ENOENT)
        continue;
      PERROR("inspect generation output %s", path.c_str());
    }
    // Hidden cache aliases can repair nonregular cache misses.
    if (!S_ISREG(st.st_mode) && name[0] == '.')
      continue;
    ERROR("refusing to overwrite unrelated generation output: %s",
          path.c_str());
  }
}

void CheckManagedOutputs() {
  if (g_flags.pinned_recipe_dispatch)
    CheckManagedAliases(Artifacts());
}

GenerationTransaction::GenerationTransaction() {
  auto& state = SessionService<GenerationState>();
  if (state.publication_phase)
    *state.publication_phase = GenerationPublicationPhase::kAttempted;
  root_ = fs::absolute(Root()).lexically_normal().string();
  fs::create_directories(root_);
  lock_ = Lock(root_ + "/.writer", LOCK_EX);
  if (lock_ < 0)
    PERROR("lock generation writer");
  std::string pattern = root_ + "/g-XXXXXX";
  if (!mkdtemp(pattern.data())) {
    close(lock_);
    lock_ = -1;
    PERROR("create generation");
  }
  directory_ = pattern;
  previous_ = state.directory;
  previous_writer_ = state.writer;
  state.directory = directory_;
  state.writer = this;
}
GenerationTransaction::~GenerationTransaction() {
  auto& state = SessionService<GenerationState>();
  auto& advice = SessionService<AdviceState>();
  if (advice.streamed && std::string_view(advice.streamed->directory) ==
                             std::string_view(directory_))
    advice.streamed.reset();
  state.directory = previous_;
  state.writer = previous_writer_;
  if (!previous_writer_)
    SessionService<EmissionGenerationState>() = {};
  if (!committed_) {
    std::error_code error;
    fs::remove_all(directory_, error);
  }
  if (lock_ >= 0)
    close(lock_);
}
bool GenerationTransaction::LatestAdvice(const std::string& name,
                                         size_t limit,
                                         std::string* generation,
                                         std::string* payload) const {
  if (lock_ < 0 || committed_ || !StrictAdviceChunk(name))
    return false;
  const std::string pointer = root_ + "/current";
  const auto selected = Resolve(pointer);
  if (selected.empty()) {
    struct stat st;
    return lstat(pointer.c_str(), &st) != 0 && errno == ENOENT;
  }
  const auto directory = fs::path(selected);
  if (directory.parent_path() != fs::path(Resolve(root_)))
    return false;
  *generation = directory.filename().string();
  if (*generation == "legacy")
    return true;
  if (!ValidGenerationName(*generation))
    return false;
  const auto& advice = SessionService<AdviceState>();
  std::string manifest;
  std::string_view identity;
  if (advice.directory == selected) {
    const auto recorded = advice.identities.find(name);
    if (recorded != advice.identities.end())
      identity = recorded->second;
  } else {
    if (!ReadGraphCache(selected + "/manifest", &manifest, nullptr, nullptr,
                        256 * 1024))
      return false;
    std::string_view input(manifest), version;
    size_t count = 0;
    if (!ConsumeGraphStringView(&input, &version) || version != "generation-v1")
      return false;
    while (!input.empty()) {
      std::string_view artifact, checked;
      if (++count > 256 || !ConsumeGraphStringView(&input, &artifact) ||
          !ConsumeGraphStringView(&input, &checked) || artifact.empty() ||
          artifact.find('/') != std::string_view::npos)
        return false;
      if (artifact != name)
        continue;
      if (!identity.empty() || checked.empty())
        return false;
      identity = checked;
    }
    if (count < 3)
      return false;
  }
  if (identity.empty())
    return true;
  GraphCacheIo io;
  return ReadGraphCache(selected + "/" + name, payload, nullptr, &io, limit) &&
         io.file_identity == identity;
}

namespace {
bool VerifyObservationManifest(const std::string& directory,
                               std::string_view expected,
                               std::array<uint64_t, 8>* identity) {
  if (!identity || expected.size() > 256 * 1024)
    return false;
  char path[PATH_MAX];
  if (!ArtifactPath(directory, "manifest", path))
    return false;
  GraphCacheReader reader(path);
  const auto& before = reader.before();
  struct stat after{}, named{};
  if (!reader.ReadHeader(expected.size()) || !reader.MatchesPayload(expected) ||
      fstat(reader.fd(), &after) != 0 || lstat(path, &named) != 0 ||
      ObservationFileIdentity(before) != ObservationFileIdentity(after) ||
      ObservationFileIdentity(before) != ObservationFileIdentity(named))
    return false;
  *identity = ObservationFileIdentity(before);
  return true;
}
}  // namespace

bool GenerationTransaction::ObservationManifestCurrent() const {
  char path[PATH_MAX];
  struct stat named{};
  return committed_ && observation_manifest_verified_ &&
         ArtifactPath(directory_, "manifest", path) &&
         lstat(path, &named) == 0 && S_ISREG(named.st_mode) &&
         ObservationFileIdentity(named) == observation_manifest_identity_;
}

void GenerationTransaction::SyncObjects() {
  objects_.Flush();
}
void GenerationTransaction::SetRequiredRecipeDescriptors(
    RecipeDescriptorAuthority proofs,
    bool inline_authority,
    std::shared_ptr<EmissionReservation> draft) {
  required_recipe_descriptors_ = std::move(proofs);
  inline_recipe_authority_ = inline_authority;
  recipe_descriptor_draft_ = std::move(draft);
}
void GenerationTransaction::Commit() {
  ScopedTimeReporter profile("generation publication time");
  ReuseAttribution attribution("reuse.cost.final_publication");
  SyncObjects();
  const auto& streamed = SessionService<AdviceState>().streamed;
  const auto check_streamed = [&] {
    if (!streamed)
      return;
    if (!streamed->valid ||
        std::string_view(streamed->directory) != std::string_view(directory_))
      ERROR("invalid private streamed advice owner");
    for (const auto& entry : streamed->entries)
      if (!StreamedAdviceMatches(directory_, entry.first, entry.second))
        ERROR("changed private streamed advice: %s", entry.first.c_str());
  };
  check_streamed();
  const auto& catalogs = SessionService<AdviceState>().component_origins;
  if (catalogs) {
    for (size_t c = 0; c < catalogs->count; ++c) {
      const auto& entry = catalogs->entries[c];
      const auto& catalog = entry.origins;
      const std::string_view catalog_name(entry.name.data(), entry.length);
      const AdviceState::Staged* receipt = nullptr;
      for (const auto& item : SessionService<AdviceState>().staged)
        if (std::string_view(item.first) == catalog_name)
          receipt = &item.second;
      if (!catalog || !receipt || !receipt->origin_validation_charge ||
          !receipt->origin_validation_charge->IsSealedForBudget(
              GenerationDraftBudget().get()) ||
          receipt->origin_validation_charge->bytes() != kComponentOriginScratch)
        ERROR("retained component catalog lacks validation capacity");
      capsule_arena::MappedReservationMemoryResource validation(
          capsule_arena::MappedReservationMemoryResource::PreReservedTag{},
          receipt->origin_validation_charge, GenerationDraftBudget().get());
      for (size_t i = 0; i < catalog->size(); ++i) {
        const auto& origin = catalog->Origin(i);
        if (!origin ||
            !ComponentOriginCurrentMapped(root_, *origin, &validation)) {
          const auto name = catalog->Name(i);
          ERROR("retained component changed before publication: %.*s",
                static_cast<int>(name.size()), name.data());
        }
      }
      RecordStatCounter(
          "capsule.component.origin_commit_validation_mapped_bytes",
          validation.mapped_bytes());
      RecordStatMaximum(
          "capsule.component.origin_commit_validation_peak_mapped_bytes",
          validation.mapped_bytes());
      RecordStatMaximum(
          "capsule.component.origin_commit_validation_peak_requested_bytes",
          validation.peak_requested_bytes());
    }
  }
  for (const auto& entry : SessionService<AdviceState>().atom_parents) {
    const auto& parent = entry.second.reference;
    if (!entry.second.current() ||
        !parent.owner->OwnsStrictArtifact(parent.source, parent.graph_identity))
      ERROR("atom parent changed before publication: %s", entry.first.c_str());
  }
  for (const auto& entry : SessionService<AdviceState>().staged) {
    GraphCacheIo io;
    if (!WriteGraphCacheParts(directory_ + "/" + entry.first,
                              {entry.second.bytes}, &io))
      ERROR("cannot publish coherent reuse index: %s", entry.first.c_str());
    RecordStatCounter("reuse.bytes.final_written", io.written_bytes);
    RecordStatCounter("reuse.bytes.final_checksummed", io.checksum_bytes);
  }

  for (const auto& entry : SessionService<AdviceState>().retained) {
    const auto target = directory_ + "/" + entry.first;
    const auto& retained = entry.second;
    // Linking changes ctime on the previous generation's inode. Strict pages
    // are copied so old committed identities and leases remain valid.
    bool linked = !StrictAdviceChunk(entry.first) &&
                  GetFileIdentity(retained.source) == retained.identity &&
                  link(retained.source.c_str(), target.c_str()) == 0;
    if (linked &&
        ArtifactIdentity(target, entry.first) != retained.stable_identity) {
      unlink(target.c_str());
      linked = false;
    }
    if (linked) {
      RecordStatCounter("reuse.chunk.retained");
      RecordStatCounter("reuse.bytes.final_retained", retained.payload->size());
    } else {
      GraphCacheIo io;
      if (!WriteGraphCacheParts(target, {*retained.payload}, &io))
        ERROR("cannot retain coherent advice chunk: %s", entry.first.c_str());
      RecordStatCounter("reuse.chunk.retain_copy_fallback");
      RecordStatCounter("reuse.bytes.final_written", io.written_bytes);
      RecordStatCounter("reuse.bytes.final_checksummed", io.checksum_bytes);
    }
  }
  const auto& emission = SessionService<EmissionGenerationState>().staged;
  const bool require_recipe_authority =
      !emission.empty() || inline_recipe_authority_;
  std::string required_recipe_manifest_identity;
  if (require_recipe_authority) {
    const auto& authority = required_recipe_descriptors_;
    if (inline_recipe_authority_ && authority.descriptors.empty())
      ERROR("missing required inline recipe descriptor authority");
    const std::string pack_count = std::to_string(authority.packs.size());
    const std::string descriptor_count =
        std::to_string(authority.descriptors.size());
    size_t length = 0;
    auto count_field = [&](size_t size) {
      if (size > kRecipeDescriptorManifestLimit - 8 ||
          length > kRecipeDescriptorManifestLimit - 8 - size)
        ERROR("required recipe descriptor manifest exceeds budget");
      length += size + 8;
    };
    count_field(sizeof("recipe-descriptor-manifest-v3") - 1);
    count_field(pack_count.size());
    for (const auto& pack : authority.packs) {
      count_field(pack.path.size());
      count_field(pack.identity.size());
    }
    count_field(descriptor_count.size());
    for (const auto& proof : authority.descriptors) {
      if (proof.pack >= authority.packs.size() ||
          !RecipeDescriptorCurrent(proof, authority.packs[proof.pack]))
        ERROR(
            "retained immutable recipe descriptor changed before generation "
            "commit");
      count_field(proof.path.size());
      count_field(proof.link.size());
      count_field(std::to_string(proof.pack).size());
      count_field(proof.state.size());
    }
    const size_t count = authority.descriptors.size();
    if (count > 65536 || length > kRecipeDescriptorManifestLimit - 16 ||
        count > (kRecipeDescriptorManifestLimit - length - 16) / 16)
      ERROR("required recipe descriptor index exceeds budget");
    const size_t index_offset = length;
    length += count * 16 + 16;
    const long system_page = sysconf(_SC_PAGESIZE);
    if (system_page <= 0 || length > SIZE_MAX - (system_page - 1))
      ERROR("cannot bound required recipe descriptor manifest");
    const size_t page = static_cast<size_t>(system_page);
    const size_t mapped = ((length + page - 1) / page) * page;
    const size_t index_budget =
        count * sizeof(std::pair<uint64_t, uint64_t>) * 2 + 4096;
    if (authority.charged_bytes > kRecipeDescriptorManifestLimit ||
        index_budget >
            kRecipeDescriptorManifestLimit - authority.charged_bytes ||
        mapped > kRecipeDescriptorManifestLimit - authority.charged_bytes -
                     index_budget)
      ERROR("required recipe descriptor ownership exceeds draft budget");
    auto recipe_draft = recipe_descriptor_draft_;
    const size_t draft_bytes =
        mapped + index_budget + (recipe_draft ? authority.charged_bytes : 0);
    if (!recipe_draft)
      recipe_draft = ReserveEmission(GenerationDraftBudget(), draft_bytes);
    if (!recipe_draft || recipe_draft->bytes() < draft_bytes ||
        !recipe_draft->BelongsToBudget(GenerationDraftBudget().get()))
      ERROR("no shared draft capacity for required recipe descriptors");
    struct Mapping {
      void* data;
      size_t size;
      ~Mapping() {
        if (data != MAP_FAILED)
          munmap(data, size);
      }
    } mapping{mmap(nullptr, mapped, PROT_READ | PROT_WRITE,
                   MAP_PRIVATE | MAP_ANONYMOUS, -1, 0),
              mapped};
    if (mapping.data == MAP_FAILED)
      ERROR("cannot allocate required recipe descriptor manifest");
    char* output = static_cast<char*>(mapping.data);
    size_t cursor = 0;
    auto put = [&](std::string_view bytes) {
      if (bytes.size() > length - cursor)
        ERROR("required recipe descriptor manifest exceeds budget");
      std::memcpy(output + cursor, bytes.data(), bytes.size());
      cursor += bytes.size();
      return true;
    };
    auto append = [&](std::string_view field) {
      char size[8];
      StoreGraphUint64(field.size(), size);
      put({size, sizeof(size)});
      put(field);
    };
    append("recipe-descriptor-manifest-v3");
    append(pack_count);
    for (const auto& pack : authority.packs) {
      append(pack.path);
      append(pack.identity);
    }
    append(descriptor_count);
    std::vector<std::pair<uint64_t, uint64_t>> recipe_index;
    recipe_index.reserve(count);
    for (const auto& proof : authority.descriptors) {
      recipe_index.emplace_back(GraphHash(proof.path), cursor);
      append(proof.path);
      append(proof.link);
      append(std::to_string(proof.pack));
      append(proof.state);
    }
    if (!EncodeRecipeIndex(std::move(recipe_index), index_offset, put))
      ERROR("required recipe descriptor index has excessive collisions");
    if (cursor != length ||
        !WriteGraphCacheParts(directory_ + "/" + kRecipeDescriptorManifest,
                              {std::string_view(output, length)}))
      ERROR("write required recipe descriptor manifest");
    required_recipe_manifest_identity =
        GetFileIdentity(directory_ + "/" + kRecipeDescriptorManifest);
  }
  if (!emission.empty()) {
    size_t shard_length = sizeof("emission-manifest-v2") - 1 + 8;
    for (const auto& [name, artifact] : emission) {
      const size_t entry = name.size() + artifact.seal.size() + 16;
      if (entry > kEmissionManifestLimit - shard_length)
        ERROR("emission manifest exceeds its budget");
      shard_length += entry;
    }
    auto shard_draft =
        ReserveEmission(GenerationDraftBudget(), 2 * shard_length + 4096);
    if (!shard_draft)
      ERROR("no shared draft capacity for the emission manifest");
    std::string shard_manifest;
    shard_manifest.reserve(shard_length);
    AppendGraphString("emission-manifest-v2", &shard_manifest);
    for (const auto& [name, artifact] : emission) {
      const auto path = directory_ + "/" + name;
      if (GetFileIdentity(path) != artifact.identity)
        ERROR("emission file changed before generation commit: %s",
              path.c_str());
      SyncFile(path);
      AppendGraphString(name, &shard_manifest);
      AppendGraphString(artifact.seal, &shard_manifest);
    }
    if (shard_manifest.size() > kEmissionManifestLimit ||
        !WriteGraphCache(directory_ + "/" + kEmissionManifest, shard_manifest))
      ERROR("write emission manifest");
  }
  std::pmr::string manifest(streamed ? streamed->resource.get()
                                     : std::pmr::get_default_resource());
  AppendGraphString(emission.empty() ? "generation-v1" : "generation-v2",
                    &manifest);
  const auto artifacts = Artifacts(inline_recipe_authority_);
  if (g_flags.pinned_recipe_dispatch)
    CheckManagedAliases(artifacts);
  constexpr size_t required = 4;
  std::vector<size_t> sync;
  sync.reserve(std::size(kBundleNames));
  for (size_t i = 0; i < artifacts.size(); ++i) {
    const auto path = directory_ + "/" + artifacts[i];
    if (!fs::exists(path)) {
      if (i < required || artifacts[i] == kEmissionManifest)
        ERROR("incomplete generation: %s", path.c_str());
      continue;
    }
    if (i != 3) {
      // Stamp's checkpoint is refreshed after validation. Its sealed structural
      // portion is checked by StampChecker, not by a mutable identity here.
      const std::string identity = ArtifactIdentity(path, artifacts[i]);
      if (artifacts[i] == kRecipeDescriptorManifest &&
          identity != required_recipe_manifest_identity)
        ERROR("required recipe descriptor manifest changed before commit");
      AppendGraphString(artifacts[i], &manifest);
      AppendGraphString(identity, &manifest);
    }
    // Stop at the first failing advice chunk. A failed optional cache must
    // not keep issuing writes to the same unavailable filesystem.
    if (i >= std::size(kBundleNames))
      SyncFile(path);
    else
      sync.push_back(i);
  }
  // Include the native launcher metadata and optional bundle files in the
  // graph's bounded sync pass. A serial fsync before this batch stalls every
  // fresh conversion. Keep the manifest and publication barriers after it.
  int errors[std::size(kBundleNames)] = {};
  VisitFileBatches(sync.size(), 1,
                   std::clamp(g_flags.num_jobs, 1, int(required)),
                   [&](size_t begin, size_t end) {
                     for (size_t i = begin; i < end; ++i)
                       errors[sync[i]] =
                           SyncFileError(directory_ + "/" + artifacts[sync[i]]);
                   });
  for (size_t i : sync) {
    if (errors[i]) {
      errno = errors[i];
      PERROR("sync generation artifact %s/%s", directory_.c_str(),
             artifacts[i].c_str());
    }
  }
  if (streamed) {
    for (const auto& entry : streamed->entries) {
      if (entry.second.fd < 0 || fsync(entry.second.fd) != 0 ||
          !StreamedAdviceMatches(directory_, entry.first, entry.second))
        ERROR("changed private streamed advice: %s", entry.first.c_str());
      char identity_buffer[256];
      const auto identity = FormatStatIdentity(
          entry.second.identity, identity_buffer, sizeof(identity_buffer));
      if (identity.empty())
        ERROR("invalid private streamed advice identity");
      AppendGraphString(entry.first, &manifest);
      AppendGraphString(identity, &manifest);
    }
  }
  // The stamp records the proof identity and its reader must see a missing or
  // corrupt proof to force evaluation. Sync it without making it a generation
  // manifest prerequisite that would hide the stamp from that reader.
  const std::string vpath_proof =
      directory_ + "/.kati_stamp" + Suffix() + ".vpath";
  if (fs::exists(vpath_proof))
    SyncFile(vpath_proof);
  if (!WriteGraphCache(directory_ + "/manifest", manifest))
    ERROR("write generation manifest");
  if (require_recipe_authority) {
    // Check the exact bounded loader representation before activating this
    // generation. A refusal leaves the previously published selection intact.
    GenerationReader staged(directory_,
                            GenerationReader::EmissionValidation::kOwnedLoader);
    if (!staged.valid() ||
        staged.recipe_manifest_identity() != required_recipe_manifest_identity)
      ERROR("cannot validate required recipe descriptors before publication");
    if (!emission.empty()) {
      const char* test = getenv("OMKTR_TEST_OWNED_INPUT");
      const size_t budget =
          test && !strcmp(test, "small-budget") ? 1 : 128 * 1024 * 1024;
      RecordStatMaximum("emission.shards.shared_draft_at_preflight",
                        GenerationDraftBudget()->retained_bytes());
      const auto owned =
          staged.OpenOwnedEmissionGraph(artifacts.front(), budget);
      if (!owned)
        ERROR(
            "cannot prepare bounded owned emission graph; generation not "
            "published");
      RecordStatCounter("emission.shards.owned_publication_checks");
    }
  }
  SyncFile(directory_ + "/manifest");
  SyncDirectory(directory_);
  // Migration: install a complete legacy snapshot behind the pointer before
  // replacing any old entry point. A crash midway still resolves old contents.
  if (Resolve(root_ + "/current").empty()) {
    const std::string legacy = root_ + "/legacy";
    bool copied_legacy = false;
    for (const auto& name : artifacts) {
      if (!PublicArtifact(name))
        continue;
      const auto source = OutputDirectory() + "/" + name;
      std::error_code error;
      if (fs::is_regular_file(source, error)) {
        if (!copied_legacy) {
          fs::create_directories(legacy);
          copied_legacy = true;
        }
        const auto target = legacy + "/" + name;
        fs::copy_file(source, target, fs::copy_options::overwrite_existing);
        SyncFile(target);
      }
    }
    // A fresh graph has no old entry points to preserve. Publish a legacy
    // snapshot only when there was something to migrate; retain the directory
    // barriers that make the new generation tree durable in either case.
    if (copied_legacy) {
      SyncDirectory(legacy);
      Point(root_ + "/current", "legacy");
    }
    SyncDirectory(root_);
    SyncDirectory(fs::path(root_).parent_path().string());
  }
  for (size_t i = 0; i < artifacts.size(); ++i) {
    if (!PublicArtifact(artifacts[i]))
      continue;
    const auto path = OutputDirectory() + "/" + artifacts[i];
    // Cache paths may be occupied by a user's directory. Keep its contents;
    // that invocation simply cannot reuse the public cache entry next time.
    if (i >= 3 && fs::is_directory(path))
      continue;
    Point(path, root_ + "/current/" + artifacts[i]);
  }
  SyncDirectory(OutputDirectory());
  const auto previous_path = fs::path(Resolve(root_ + "/current"));
  const auto canonical_root = Resolve(root_);
  const std::string previous =
      !canonical_root.empty() && previous_path.parent_path() == canonical_root
          ? previous_path.filename().string()
          : std::string();
  if (require_recipe_authority) {
    if (GetFileIdentity(directory_ + "/" + kRecipeDescriptorManifest) !=
        required_recipe_manifest_identity)
      ERROR("required recipe descriptor manifest changed before activation");
    for (const auto& proof : required_recipe_descriptors_.descriptors)
      if (proof.pack >= required_recipe_descriptors_.packs.size() ||
          !RecipeDescriptorCurrent(
              proof, required_recipe_descriptors_.packs[proof.pack]))
        ERROR("retained immutable recipe descriptor changed before activation");
  }
  check_streamed();
  if (observe_manifest_)
    observation_manifest_verified_ = VerifyObservationManifest(
        directory_, manifest, &observation_manifest_identity_);
  Point(root_ + "/current", fs::path(directory_).filename().string());
  committed_ = true;
  auto& state = SessionService<GenerationState>();
  if (state.publication_phase)
    *state.publication_phase = GenerationPublicationPhase::kActivated;
  SyncDirectory(root_);
  Collect(root_, directory_, previous);
  // The receipt is advisory and never turns a completed publication into a
  // failure. Its identity comes from the checked manifest descriptor.
  if (state.capture_receipt) {
    try {
      std::string checked_manifest;
      GraphCacheIo checked_io;
      const auto manifest_path = directory_ + "/manifest";
      if (ReadGraphCache(manifest_path, &checked_manifest, nullptr, &checked_io,
                         256 * 1024) &&
          checked_io.file_identity == GetFileIdentity(manifest_path)) {
        state.published_directory = directory_;
        state.published_manifest_identity = checked_io.file_identity;
      }
    } catch (const std::exception&) {
      // The graph is already committed; an optional receipt may be absent.
    }
  }
}
