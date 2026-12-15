// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include "capsule_atom_store.h"

#include <fcntl.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstring>
#include <filesystem>
#include <limits>
#include <new>
#include <vector>

#include "fileutil.h"
#include "graph_optimization.h"
#include "stats.h"

namespace capsule_arena {
struct AtomOrigin {
  explicit AtomOrigin(std::shared_ptr<std::pmr::memory_resource> owner = {})
      : resource(std::move(owner)),
        graph_source(resource ? resource.get()
                              : std::pmr::get_default_resource()),
        graph_identity(resource ? resource.get()
                                : std::pmr::get_default_resource()),
        reference_manifest_identity(
            resource ? resource.get() : std::pmr::get_default_resource()) {}
  std::shared_ptr<std::pmr::memory_resource> resource;
  std::pmr::string graph_source;
  std::pmr::string graph_identity;
  std::pmr::string reference_manifest_identity;
  std::shared_ptr<const GenerationAdviceOwner> generation;
};
namespace {
constexpr size_t kRecord = 9;
constexpr size_t kPageCount = 128, kAllowance = 128 * 1024;
constexpr size_t kAppendHeader = 28, kAppendBytes = 2 * 1024 * 1024;
constexpr uint32_t kAppendAtoms = 4096;

uint32_t Intern(AtomTable::Builder* builder,
                AtomKind kind,
                std::string_view bytes) {
  switch (kind) {
    case AtomKind::kName:
      return builder->Intern<NameId>(bytes).index;
    case AtomKind::kBinding:
      return builder->Intern<BindingId>(bytes).index;
    case AtomKind::kScope:
      return builder->Intern<ScopeId>(bytes).index;
    case AtomKind::kRule:
      return builder->Intern<RuleId>(bytes).index;
    case AtomKind::kInputList:
      return builder->Intern<InputListId>(bytes).index;
    case AtomKind::kCandidateSet:
      return builder->Intern<CandidateSetId>(bytes).index;
    case AtomKind::kExpr:
      return builder->Intern<ExprId>(bytes).index;
    case AtomKind::kPreparedTemplate:
      return builder->Intern<PreparedTemplateId>(bytes).index;
  }
  return 0;
}
bool Name(std::string_view name) {
  if (name.empty() || name.size() > 80)
    return false;
  for (unsigned char c : name)
    if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.'))
      return false;
  return name != "." && name != "..";
}
std::string PageName(const std::string& base,
                     const std::string& key,
                     const std::string& suffix) {
  return base + ".chunk-atom-" + key + "-" + suffix;
}

// Read the checksummed generation wrapper directly into a preallocated page.
// Both descriptor snapshots and the selected generation's committed identity
// must agree; the caller owns and charges the destination.
bool ReadCommitted(
    const std::string& path,
    char* out,
    size_t size,
    const std::shared_ptr<const GenerationAdviceOwner>& owner,
    std::string_view expected = {},
    std::vector<std::pair<std::string, std::string>>* checked_files = nullptr) {
  GraphCacheReader reader(path.c_str());
  if (!reader.ReadHeader(size) || reader.size() != size ||
      !(out ? reader.ReadPayload(out) : reader.MatchesPayload(expected)))
    return false;
  char extra;
  struct stat after{};
  if (HANDLE_EINTR(read(reader.fd(), &extra, 1)) != 0 ||
      fstat(reader.fd(), &after) != 0 ||
      GetFileIdentityFromStat(reader.before()) !=
          GetFileIdentityFromStat(after))
    return false;
  const auto identity = GetFileIdentityFromStat(after);
  if (!owner->OwnsStrictArtifact(path, identity) &&
      PinCommittedGenerationPage(path, identity) != owner)
    return false;
  if (checked_files)
    checked_files->emplace_back(path, identity);
  return true;
}
std::shared_ptr<const AtomTable> DecodeAppend(
    const std::shared_ptr<const AtomTable>& base_owner,
    std::string_view payload,
    size_t budget,
    AtomStoreReceipt* receipt) {
  const size_t size = payload.size();
  if (!base_owner || size < kAppendHeader || size > kAppendBytes ||
      budget < kAllowance || size > budget - kAllowance ||
      memcmp(payload.data(), "APL1", 4))
    return {};
  const uint32_t old_count = Get32(payload.data() + 4);
  const uint32_t new_count = Get32(payload.data() + 8);
  const uint64_t old_generation = Get64(payload.data() + 12);
  const uint64_t new_generation = Get64(payload.data() + 20);
  if (old_count != base_owner->size() ||
      old_generation != base_owner->generation() || new_count <= old_count ||
      new_count - old_count > kAppendAtoms || new_count == UINT32_MAX ||
      new_generation <= old_generation ||
      new_count - old_count > (size - kAppendHeader) / kRecord ||
      base_owner->payload_bytes() > std::numeric_limits<size_t>::max() - size ||
      size > budget - kAllowance || size > (budget - kAllowance - size) / 2 ||
      (new_count - old_count) > (budget - kAllowance - 3 * size) / 1024)
    return {};
  const size_t charged =
      kAllowance + 3 * size + size_t(new_count - old_count) * 1024;
  AtomTable::Builder builder(base_owner, base_owner->payload_bytes() + size);
  size_t offset = kAppendHeader;
  for (uint32_t id = old_count + 1; id <= new_count; ++id) {
    if (size - offset < kRecord || Get32(payload.data() + offset) != id)
      return {};
    const auto kind =
        static_cast<AtomKind>(static_cast<unsigned char>(payload[offset + 4]));
    const size_t bytes = Get32(payload.data() + offset + 5);
    offset += kRecord;
    if (bytes > size - offset ||
        Intern(&builder, kind,
               std::string_view(payload.data() + offset, bytes)) != id)
      return {};
    offset += bytes;
  }
  if (offset != size)
    return {};
  auto current = builder.Freeze(new_generation);
  if (!current || !current->Extends(*base_owner))
    return {};
  receipt->owned_capacity_bytes = charged - size;
  receipt->acquisition_peak_bytes = charged;
  receipt->decoded_atoms = new_count - old_count;
  return current;
}
}  // namespace

bool AtomStore::StageAppend(const AtomTable& base_owner,
                            const AtomTable& current,
                            const std::string& base,
                            const std::string& key,
                            size_t caller_owned,
                            size_t budget,
                            std::string* binding,
                            AtomStoreReceipt* receipt,
                            std::vector<std::string>* staged_names) {
  if (!binding || !receipt)
    return false;
  binding->clear();
  *receipt = {};
  try {
    if (base.size() >= PATH_MAX || !current.Extends(base_owner) ||
        current.size() <= base_owner.size() ||
        current.size() - base_owner.size() > kAppendAtoms ||
        current.generation() <= base_owner.generation() ||
        current.size() == UINT32_MAX)
      return false;
    const auto filename = std::filesystem::path(base).filename().string();
    if (!Name(filename) || !Name(key) || filename.size() + key.size() > 160 ||
        GenerationAdviceRemainingArtifactSlots() < 1)
      return false;
    size_t size = kAppendHeader;
    for (uint32_t id = base_owner.size() + 1; id <= current.size(); ++id) {
      AtomKind kind;
      std::string_view bytes;
      if (!current.At(id, &kind, &bytes) ||
          bytes.size() > kAppendBytes - size ||
          kRecord > kAppendBytes - size - bytes.size())
        return false;
      size += kRecord + bytes.size();
    }
    const size_t existing = GenerationAdviceStagedCapacity();
    if (caller_owned > budget || existing > budget - caller_owned ||
        kAllowance > budget - caller_owned - existing ||
        size > (budget - caller_owned - existing - kAllowance) / 3)
      return false;
    try {
      std::string payload(size, '\0');
      memcpy(payload.data(), "APL1", 4);
      Put32(payload.data() + 4, base_owner.size());
      Put32(payload.data() + 8, current.size());
      Put64(payload.data() + 12, base_owner.generation());
      Put64(payload.data() + 20, current.generation());
      size_t offset = kAppendHeader;
      for (uint32_t id = base_owner.size() + 1; id <= current.size(); ++id) {
        AtomKind kind;
        std::string_view bytes;
        if (!current.At(id, &kind, &bytes))
          return false;
        Put32(payload.data() + offset, id);
        payload[offset + 4] = static_cast<char>(kind);
        Put32(payload.data() + offset + 5, static_cast<uint32_t>(bytes.size()));
        memcpy(payload.data() + offset + kRecord, bytes.data(), bytes.size());
        offset += kRecord + bytes.size();
      }
      const auto path = PageName(filename, key, "append");
      std::string result;
      AppendGraphString("atom-append-v1", &result);
      AppendGraphString(path, &result);
      char length[8];
      Put64(length, size);
      AppendGraphString(std::string_view(length, sizeof(length)), &result);
      std::vector<std::string> staged;
      staged.reserve(1);
      staged.push_back(path);
      if (!WriteGenerationAdviceBounded(
              path, payload, caller_owned + kAllowance + size, budget))
        return false;
      *binding = std::move(result);
      receipt->staged_capacity_bytes =
          GenerationAdviceStagedCapacity() - existing;
      receipt->staging_peak_bytes =
          caller_owned + existing + kAllowance + 3 * size;
      receipt->physical_payload_bytes = size;
      receipt->appended_atoms = current.size() - base_owner.size();
      if (staged_names)
        *staged_names = std::move(staged);
      return true;
    } catch (const std::bad_alloc&) {
      return false;
    }
  } catch (const std::bad_alloc&) {
    return false;
  }
}

StoredAtoms AtomStore::LoadAppend(
    std::shared_ptr<const AtomTable> base_owner,
    std::string_view selector_payload,
    std::string_view store_identity,
    const std::string& selector_source,
    const std::shared_ptr<const GenerationAdviceOwner>& selector_owner,
    const std::string& graph_source,
    const std::string& graph_identity,
    size_t budget,
    AtomStoreReceipt* receipt) {
  if (!receipt)
    return {};
  *receipt = {};
  try {
    std::string_view input = selector_payload;
    std::string_view selector_schema, identity, origin_identity, index, binding;
    std::string_view schema, name, length;
    if (!base_owner || !base_owner->checked_origin_ || !selector_owner ||
        std::string_view(base_owner->checked_origin_->graph_source) !=
            std::string_view(graph_source) ||
        std::string_view(base_owner->checked_origin_->graph_identity) !=
            std::string_view(graph_identity) ||
        PinCommittedGenerationPage(graph_source, graph_identity) !=
            base_owner->checked_origin_->generation ||
        selector_payload.size() > 4 * 1024 * 1024 ||
        !ReadCommitted(selector_source, nullptr, selector_payload.size(),
                       selector_owner, selector_payload) ||
        !ConsumeGraphStringView(&input, &selector_schema) ||
        selector_schema != "paged-graph-selector-v2" ||
        !ConsumeGraphStringView(&input, &identity) ||
        identity != store_identity ||
        !ConsumeGraphStringView(&input, &origin_identity) ||
        base_owner->checked_origin_->reference_manifest_identity.empty() ||
        origin_identity !=
            std::string_view(
                base_owner->checked_origin_->reference_manifest_identity) ||
        origin_identity !=
            CheckedGenerationReferenceManifest(graph_source, graph_identity) ||
        origin_identity !=
            GetFileIdentity(
                (std::filesystem::path(graph_source).parent_path() / "manifest")
                    .string()) ||
        std::filesystem::path(graph_source).parent_path().parent_path() !=
            std::filesystem::path(selector_source)
                .parent_path()
                .parent_path() ||
        !ConsumeGraphStringView(&input, &index) ||
        !ConsumeGraphStringView(&input, &binding) || !input.empty() ||
        binding.size() > 1024 || !ConsumeGraphStringView(&binding, &schema) ||
        schema != "atom-append-v1" ||
        !ConsumeGraphStringView(&binding, &name) || name.size() > 255 ||
        name.find('/') != std::string_view::npos ||
        !ConsumeGraphStringView(&binding, &length) || length.size() != 8 ||
        !binding.empty())
      return {};
    const auto selector_filename =
        std::filesystem::path(selector_source).filename().string();
    const std::string selector_suffix = ".chunk-paged-selector";
    if (selector_filename.size() <= selector_suffix.size() ||
        selector_filename.compare(
            selector_filename.size() - selector_suffix.size(),
            selector_suffix.size(), selector_suffix))
      return {};
    const std::string prefix =
        selector_filename.substr(
            0, selector_filename.size() - selector_suffix.size()) +
        ".chunk-atom-";
    constexpr std::string_view suffix = "-append";
    if (name.size() <= prefix.size() + suffix.size() ||
        name.substr(0, prefix.size()) != prefix ||
        name.substr(name.size() - suffix.size()) != suffix ||
        !Name(name.substr(prefix.size(),
                          name.size() - prefix.size() - suffix.size())))
      return {};
    const uint64_t length64 = Get64(length.data());
    if (length64 < kAppendHeader || length64 > kAppendBytes ||
        budget < kAllowance || length64 > budget - kAllowance ||
        PinCommittedGenerationPage(selector_source,
                                   GetFileIdentity(selector_source)) !=
            selector_owner)
      return {};
    const size_t size = static_cast<size_t>(length64);
    try {
      std::string payload(size, '\0');
      const auto path = (std::filesystem::path(selector_source).parent_path() /
                         std::string(name))
                            .string();
      if (!ReadCommitted(path, payload.data(), size, selector_owner))
        return {};
      auto current = DecodeAppend(base_owner, payload, budget, receipt);
      if (!current)
        return {};
      return {std::move(current), selector_owner};
    } catch (const std::bad_alloc&) {
      return {};
    }
  } catch (const std::bad_alloc&) {
    return {};
  }
}

bool AtomStore::Stage(
    const AtomTable& source,
    const std::string& base,
    std::string_view key,
    size_t caller_owned,
    size_t budget,
    std::string* binding,
    AtomStoreReceipt* receipt,
    std::vector<std::string>* staged_names,
    std::shared_ptr<ComponentSnapshot::Budget> scratch,
    std::shared_ptr<ComponentSnapshot::Reservation>* binding_charge,
    BoundedAdviceNames* bounded_names,
    std::pmr::memory_resource* workspace,
    std::pmr::string* bounded_binding) {
  if (!binding || !receipt || (scratch && !binding_charge) ||
      (binding_charge && *binding_charge) || (workspace && !bounded_names) ||
      (bounded_names &&
       (!scratch || !workspace || !bounded_binding ||
        bounded_binding->get_allocator().resource() != workspace ||
        staged_names || bounded_names->size())))
    return false;
  *receipt = {};
  if (scratch)
    std::string().swap(*binding);
  else
    binding->clear();
  if (base.size() >= PATH_MAX)
    return false;
  const size_t slash = base.find_last_of('/');
  const std::string_view filename(
      base.data() + (slash == std::string::npos ? 0 : slash + 1),
      base.size() - (slash == std::string::npos ? 0 : slash + 1));
  if (!Name(filename) || !Name(key) || filename.size() + key.size() > 160 ||
      !source.generation() || source.size() == UINT32_MAX)
    return false;
  // Reserve a slot for the namespace manifest and one for its graph owner.
  size_t count, physical_payload;
  if (!AtomPageSet::Measure(source, kPageCount, &count, &physical_payload) ||
      count + 2 > GenerationAdviceRemainingArtifactSlots() ||
      caller_owned > budget || kAllowance > budget - caller_owned)
    return false;
  const size_t existing = GenerationAdviceStagedCapacity();
  if (existing > budget - caller_owned - kAllowance)
    return false;
  const size_t before = existing;
  std::vector<std::string> staged;
  size_t owned_count = 0;
  size_t peak = caller_owned + kAllowance + existing;
  auto push_name = [&](std::string_view name) {
    if (bounded_names)
      return bounded_names->Push(name);
    staged.emplace_back(name);
    return true;
  };
  auto pop_name = [&] {
    if (bounded_names)
      bounded_names->Pop();
    else
      staged.pop_back();
  };
  auto make_name = [&](std::string_view suffix) {
    std::pmr::string path(workspace ? workspace
                                    : std::pmr::get_default_resource());
    path.reserve(filename.size() + key.size() + suffix.size() + 13);
    path.append(filename);
    path.append(".chunk-atom-");
    path.append(key);
    path.push_back('-');
    path.append(suffix);
    return path;
  };
  try {
    if (!bounded_names)
      staged.reserve(kPageCount + 1);
    const size_t manifest_size =
        AtomPageSet::kHeader + count * AtomPageSet::kDescriptor;
    auto manifest_charge = scratch && !workspace
                               ? scratch->ReserveExact(manifest_size * 2 + 512)
                               : nullptr;
    if (scratch && !workspace && !manifest_charge)
      throw std::bad_alloc();
    std::pmr::string manifest(workspace ? workspace
                                        : std::pmr::get_default_resource());
    manifest.resize(manifest_size, '\0');
    if (manifest_charge && manifest.capacity() + 512 > manifest_charge->bytes())
      throw std::bad_alloc();
    AtomPageSet::WriteHeader(source, count, manifest.data());
    uint32_t id = 1;
    for (size_t page = 0; page < count; ++page) {
      const uint32_t first = id;
      const size_t size = AtomPageSet::MeasurePage(source, &id);
      if (!size)
        throw std::bad_alloc();
      const size_t current = GenerationAdviceStagedCapacity();
      if (current > budget - caller_owned - kAllowance ||
          size > budget - caller_owned - kAllowance - current)
        throw std::bad_alloc();
      // Mapped workspace pages stay charged while the staged copy is made.
      auto page_charge =
          scratch && !workspace ? scratch->ReserveExact(size + 512) : nullptr;
      if (scratch && !workspace && !page_charge)
        throw std::bad_alloc();
      std::unique_ptr<char[]> heap_data;
      if (!workspace)
        heap_data = std::make_unique<char[]>(size);
      char* data =
          workspace
              ? static_cast<char*>(workspace->allocate(size, alignof(char)))
              : heap_data.get();
      struct PageRelease {
        std::pmr::memory_resource* workspace;
        char* data;
        size_t size;
        ~PageRelease() {
          if (workspace)
            workspace->deallocate(data, size, alignof(char));
        }
      } page_release{workspace, data, size};
      char* desc = manifest.data() + AtomPageSet::kHeader +
                   page * AtomPageSet::kDescriptor;
      if (!AtomPageSet::WritePage(source, first, id, desc, data, size))
        throw std::bad_alloc();
      char suffix[8] = {'p'};
      const auto digits =
          std::to_chars(suffix + 1, suffix + sizeof(suffix), page);
      if (digits.ec != std::errc())
        throw std::bad_alloc();
      const auto path =
          make_name({suffix, static_cast<size_t>(digits.ptr - suffix)});
      if (!push_name(path))
        throw std::bad_alloc();
      if (!WriteGenerationAdviceBounded(
              path, {data, size}, caller_owned + kAllowance + size, budget)) {
        pop_name();
        throw std::bad_alloc();
      }
      ++owned_count;
      const size_t reserve = size * 2 + path.size() * 2 + 4096;
      peak =
          std::max(peak, caller_owned + kAllowance + size + current + reserve);
    }
    const size_t binding_size = 4 * sizeof(uint64_t) + sizeof("atom-store-v1") -
                                1 + filename.size() + key.size() +
                                manifest.size();
    auto result_charge = scratch && !bounded_names
                             ? scratch->ReserveExact(binding_size * 2 + 512)
                             : nullptr;
    if (scratch && !bounded_names && !result_charge)
      throw std::bad_alloc();
    std::string result;
    std::pmr::string mapped_result(
        workspace ? workspace : std::pmr::get_default_resource());
    if (bounded_names)
      mapped_result.reserve(binding_size);
    else
      result.reserve(binding_size);
    if (result_charge && result.capacity() + 512 > result_charge->bytes())
      throw std::bad_alloc();
    auto append = [&](std::string_view value) {
      if (bounded_names)
        AppendGraphString(value, &mapped_result);
      else
        AppendGraphString(value, &result);
    };
    append("atom-store-v1");
    append(filename);
    append(key);
    append(manifest);
    const std::string_view result_view = bounded_names
                                             ? std::string_view(mapped_result)
                                             : std::string_view(result);
    if (result_view.size() != binding_size)
      throw std::bad_alloc();
    const auto path = make_name("manifest");
    const size_t manifest_before = GenerationAdviceStagedCapacity();
    if (!push_name(path))
      throw std::bad_alloc();
    if (!WriteGenerationAdviceBounded(path, result_view,
                                      caller_owned + kAllowance, budget)) {
      pop_name();
      throw std::bad_alloc();
    }
    ++owned_count;
    const size_t manifest_reserve =
        result_view.size() * 2 + path.size() * 2 + 4096;
    peak = std::max(
        peak, caller_owned + kAllowance + manifest_before + manifest_reserve);
    if (bounded_names)
      *bounded_binding = std::move(mapped_result);
    else
      *binding = std::move(result);
    if (result_charge && !result_charge->Reduce(binding->capacity() + 512))
      throw std::bad_alloc();
    if (binding_charge)
      *binding_charge = std::move(result_charge);
    receipt->staged_capacity_bytes = GenerationAdviceStagedCapacity() - before;
    receipt->staging_peak_bytes = std::max(
        peak, caller_owned + kAllowance + GenerationAdviceStagedCapacity());
    receipt->physical_payload_bytes = physical_payload + result_view.size();
    if (staged_names)
      *staged_names = std::move(staged);
    return true;
  } catch (const std::bad_alloc&) {
    if (bounded_names) {
      DiscardStagedGenerationAdvice(*bounded_names, owned_count);
      while (bounded_names->size())
        bounded_names->Pop();
    } else {
      DiscardStagedGenerationAdvice(staged, owned_count);
    }
    std::string().swap(*binding);
    if (bounded_binding)
      bounded_binding->clear();
    return false;
  }
}

StoredAtoms AtomStore::Load(
    std::string_view graph_payload,
    const std::string& graph_source,
    const std::string& graph_identity,
    size_t budget,
    AtomStoreReceipt* receipt,
    std::shared_ptr<const GenerationAdviceOwner> independent_owner,
    std::vector<std::pair<std::string, std::string>>* checked_files,
    std::shared_ptr<void> capacity_owner,
    std::shared_ptr<std::pmr::memory_resource> mapped) {
  if (!receipt)
    return {};
  *receipt = {};
  if (graph_payload.size() > 4 * 1024 * 1024 || budget < kAllowance)
    return {};
  auto owner = std::move(independent_owner);
  if (owner) {
    if (!owner->OwnsStrictArtifact(graph_source, graph_identity))
      return {};
  } else {
    owner = PinCommittedGenerationPage(graph_source, graph_identity);
  }
  if (!owner || !ReadCommitted(graph_source, nullptr, graph_payload.size(),
                               owner, graph_payload, checked_files))
    return {};
  std::string_view graph = graph_payload, field, binding;
  if (!ConsumeGraphStringView(&graph, &field) ||
      (field != "paged-graph-manifest-v3" &&
       field != "paged-graph-manifest-v4" &&
       field != "paged-graph-manifest-v5"))
    return {};
  // Three counts and the safety summary precede the exact atom binding.
  for (unsigned i = 0; i < 4; ++i)
    if (!ConsumeGraphStringView(&graph, &field))
      return {};
  if (!ConsumeGraphStringView(&graph, &binding) || binding.size() > 8192)
    return {};
  std::string_view input = binding, schema, base, key, manifest;
  if (!ConsumeGraphStringView(&input, &schema) || schema != "atom-store-v1" ||
      !ConsumeGraphStringView(&input, &base) || !Name(base) ||
      !ConsumeGraphStringView(&input, &key) || !Name(key) ||
      !ConsumeGraphStringView(&input, &manifest) || !input.empty() ||
      manifest.size() >
          AtomPageSet::kHeader + kPageCount * AtomPageSet::kDescriptor)
    return {};
  const auto directory =
      std::filesystem::path(graph_source).parent_path().string();
  const std::string prefix = directory + "/" + std::string(base);
  const std::string key_copy(key);
  try {
    std::string witness(binding.size(), '\0');
    if (!ReadCommitted(PageName(prefix, key_copy, "manifest"), witness.data(),
                       witness.size(), owner, {}, checked_files) ||
        witness != binding)
      return {};
    // Continue from the owned, checked copy; the caller's binding is borrowed.
    std::string_view owned = witness, field, owned_manifest;
    if (!ConsumeGraphStringView(&owned, &field) ||
        !ConsumeGraphStringView(&owned, &field) ||
        !ConsumeGraphStringView(&owned, &field) ||
        !ConsumeGraphStringView(&owned, &owned_manifest) || !owned.empty())
      return {};
    struct Context {
      const std::string* prefix;
      const std::string* key;
      const std::shared_ptr<const GenerationAdviceOwner>* owner;
      std::vector<std::pair<std::string, std::string>>* checked_files;
    } context{&prefix, &key_copy, &owner, checked_files};
    auto read = [](const void* p, size_t index, char* out, size_t size) {
      const auto& context = *static_cast<const Context*>(p);
      return ReadCommitted(
          PageName(*context.prefix, *context.key, "p" + std::to_string(index)),
          out, size, *context.owner, {}, context.checked_files);
    };
    AtomPageReceipt opened, acquired;
    auto pages = AtomPageSet::OpenStream(owned_manifest, read, &context,
                                         budget - kAllowance, &opened, mapped);
    if (!pages)
      return {};
    // The packed table retains this page set; a graph handle therefore pins
    // the selected publication lease even after the Store is destroyed.
    std::const_pointer_cast<AtomPageSet>(pages)->provenance_owner_ = owner;
    auto atoms = pages->AcquireAdvisory(budget - kAllowance, &acquired, nullptr,
                                        std::move(capacity_owner));
    if (!atoms)
      return {};
    auto origin = mapped
                      ? std::allocate_shared<AtomOrigin>(
                            SharedResourceAllocator<AtomOrigin>(mapped), mapped)
                      : std::make_shared<AtomOrigin>();
    origin->graph_source.assign(graph_source.data(), graph_source.size());
    origin->graph_identity.assign(graph_identity.data(), graph_identity.size());
    const auto reference_identity =
        CheckedGenerationReferenceManifest(graph_source, graph_identity);
    origin->reference_manifest_identity.assign(reference_identity.data(),
                                               reference_identity.size());
    origin->generation = owner;
    std::const_pointer_cast<AtomTable>(atoms)->checked_origin_ =
        std::move(origin);
    const auto* mapped_resource =
        dynamic_cast<const MappedReservationMemoryResource*>(mapped.get());
    receipt->owned_capacity_bytes = mapped_resource
                                        ? mapped_resource->reserved_bytes()
                                        : acquired.owned_capacity_bytes;
    receipt->acquisition_peak_bytes =
        acquired.acquisition_peak_bytes + kAllowance;
    receipt->decoded_atoms = acquired.decoded_atoms;
    return {std::move(atoms), std::move(owner)};
  } catch (const std::bad_alloc&) {
    return {};
  }
}
bool TypedAtomNamespace::Current() const {
  for (const auto* current = this; current; current = current->base.get()) {
    const auto& pub = current->publication;
    if (!pub.owner || !current->atoms || current->files.empty() ||
        GetFileIdentity(
            (std::filesystem::path(pub.source).parent_path() / "manifest")
                .string()) != pub.manifest_identity)
      return false;
    for (const auto& evidence : current->files)
      if (GetFileIdentity(evidence.first) != evidence.second)
        return false;
  }
  return true;
}

size_t TypedAtomNamespace::metadata_bytes() const {
  size_t result = sizeof(*this) + publication.source.capacity() +
                  publication.graph_identity.capacity() +
                  publication.manifest_identity.capacity() +
                  store_identity.capacity() +
                  publication.owner->StrictArtifactBytes() +
                  files.capacity() * sizeof(files[0]) + 1024;
  for (const auto& item : files)
    result += item.first.capacity() + item.second.capacity() + 128;
  return result;
}

std::shared_ptr<const TypedAtomNamespace> AtomStore::ExactNamespace(
    std::shared_ptr<const TypedAtomNamespace> known,
    const GenerationAtomParent& publication,
    std::string_view store_identity) {
  for (; known; known = known->base)
    if (known->store_identity == store_identity &&
        known->publication.source == publication.source &&
        known->publication.graph_identity == publication.graph_identity &&
        known->publication.manifest_identity == publication.manifest_identity)
      return known->Current() ? known : nullptr;
  return {};
}

bool AtomStore::StageTypedAppend(
    const std::shared_ptr<const TypedAtomNamespace>& base_owner,
    const AtomTable& current,
    const std::string& path,
    const std::string& key,
    size_t caller_owned,
    size_t budget,
    std::string* binding,
    AtomStoreReceipt* receipt,
    std::vector<std::string>* staged_names) try {
  if (!binding || !receipt || !staged_names || !base_owner ||
      !base_owner->Current() || base_owner->depth >= kTypedAtomAppendDepth)
    return false;
  std::vector<std::string> draft;
  struct Rollback {
    std::vector<std::string>& names;
    bool committed = false;
    ~Rollback() {
      if (!committed)
        DiscardStagedGenerationAdvice(names, names.size());
    }
  } rollback{draft};
  std::string append;
  if (!StageAppend(*base_owner->atoms, current, path, key, caller_owned, budget,
                   &append, receipt, &draft))
    return false;
  draft.reserve(2);
  std::string reference;
  if (!StageGenerationAtomParent(
          path, base_owner->publication, caller_owned + append.capacity(),
          budget, [base_owner] { return base_owner->Current(); }, &reference))
    return false;
  draft.push_back(std::move(reference));
  std::string result;
  AppendGraphString("typed-atom-layer-v1", &result);
  AppendGraphString(std::to_string(base_owner->depth + 1), &result);
  AppendGraphString(append, &result);
  *binding = std::move(result);
  *staged_names = std::move(draft);
  rollback.committed = true;
  return true;
} catch (const std::bad_alloc&) {
  return false;
}

std::shared_ptr<const TypedAtomNamespace> AtomStore::LoadTyped(
    std::string_view graph_payload,
    std::string_view store_identity,
    GenerationAtomParent publication,
    const std::shared_ptr<const TypedAtomNamespace>& known,
    size_t budget,
    AtomStoreReceipt* receipt,
    unsigned remaining_depth) try {
  if (!receipt || !publication.owner || store_identity.empty() ||
      store_identity.size() > budget / 4 ||
      CheckedArtifactGenerationManifest(
          publication.source, publication.graph_identity, publication.owner) !=
          publication.manifest_identity ||
      publication.manifest_identity.empty() || budget < kAllowance)
    return {};
  *receipt = {};
  std::string_view data = graph_payload, field, binding;
  if (!ConsumeGraphStringView(&data, &field) ||
      field != "paged-graph-manifest-v5")
    return {};
  for (unsigned i = 0; i < 4; ++i)
    if (!ConsumeGraphStringView(&data, &field))
      return {};
  if (!ConsumeGraphStringView(&data, &binding) || binding.size() > 8192)
    return {};
  for (unsigned i = 0; i < 3; ++i)
    if (!ConsumeGraphStringView(&data, &field))
      return {};
  if (!ConsumeGraphStringView(&data, &field) || field != store_identity ||
      !data.empty() || publication.owner->StrictArtifactBytes() > budget)
    return {};
  if (!ConsumeGraphStringView(&binding, &field))
    return {};
  const bool packed = field == "atom-store-v1";
  const size_t owner_bytes = publication.owner->StrictArtifactBytes();
  const size_t members = packed ? kPageCount + 2 : 3;
  const size_t path_bound = publication.source.size() + 512;
  if (publication.source.size() >= PATH_MAX ||
      members > (budget - owner_bytes) / (path_bound * 2 + 256))
    return {};
  const size_t evidence_room = members * (path_bound * 2 + 256);
  if (store_identity.size() > (budget - owner_bytes - evidence_room) / 2 ||
      4096 > budget - owner_bytes - evidence_room - store_identity.size() * 2)
    return {};
  const size_t local_room =
      owner_bytes + evidence_room + store_identity.size() * 2 + 4096;
  size_t remaining = budget - local_room;
  auto ns = std::make_shared<TypedAtomNamespace>();
  ns->publication = std::move(publication);
  ns->store_identity.assign(store_identity);
  size_t loaded_ancestors = 0;
  const auto& pub = ns->publication;
  if (packed) {
    const auto independent =
        pub.owner->OwnsStrictArtifact(pub.source, pub.graph_identity)
            ? pub.owner
            : nullptr;
    auto atoms = Load(graph_payload, pub.source, pub.graph_identity, remaining,
                      receipt, independent, &ns->files);
    if (!atoms.atoms || atoms.generation != pub.owner ||
        receipt->owned_capacity_bytes > remaining)
      return {};
    ns->atoms = std::move(atoms.atoms);
  } else {
    std::string_view age, append, schema, name, length;
    if (field != "typed-atom-layer-v1" || !remaining_depth ||
        !ConsumeGraphStringView(&binding, &age) || age.size() != 1 ||
        age[0] < '1' ||
        static_cast<unsigned>(age[0] - '0') > kTypedAtomAppendDepth ||
        !ConsumeGraphStringView(&binding, &append) || !binding.empty() ||
        !ConsumeGraphStringView(&append, &schema) ||
        schema != "atom-append-v1" || !ConsumeGraphStringView(&append, &name) ||
        name.size() > 255 || name.find('/') != std::string_view::npos ||
        !ConsumeGraphStringView(&append, &length) || length.size() != 8 ||
        !append.empty() ||
        !ReadCommitted(pub.source, nullptr, graph_payload.size(), pub.owner,
                       graph_payload, &ns->files))
      return {};
    ns->depth = static_cast<unsigned>(age[0] - '0');
    if (ns->depth > remaining_depth)
      return {};
    const std::filesystem::path graph(pub.source);
    const auto filename = graph.filename().string();
    constexpr std::string_view graph_suffix = ".chunk-paged-manifest";
    if (filename.size() <= graph_suffix.size() ||
        filename.compare(filename.size() - graph_suffix.size(),
                         graph_suffix.size(), graph_suffix))
      return {};
    const std::string prefix =
        filename.substr(0, filename.size() - graph_suffix.size()) +
        ".chunk-atom-";
    constexpr std::string_view suffix = "-append";
    if (name.size() <= prefix.size() + suffix.size() ||
        name.substr(0, prefix.size()) != prefix ||
        name.substr(name.size() - suffix.size()) != suffix ||
        !Name(name.substr(prefix.size(),
                          name.size() - prefix.size() - suffix.size())))
      return {};
    GenerationAtomParent parent;
    std::string ref_identity;
    if (!ReadGenerationAtomParent(pub.source, pub.owner, remaining, &parent,
                                  &ref_identity))
      return {};
    ns->files.emplace_back(
        (graph.parent_path() /
         (filename.substr(0, filename.size() - 8) + "atom-parent"))
            .string(),
        std::move(ref_identity));
    ns->base = ExactNamespace(known, parent, store_identity);
    AtomStoreReceipt ancestors;
    const size_t parent_bytes =
        parent.owner->StrictArtifactBytes() + parent.source.capacity() +
        parent.graph_identity.capacity() + parent.manifest_identity.capacity();
    if (parent_bytes > remaining)
      return {};
    const size_t transient_parent = ns->base ? parent_bytes : 0;
    remaining -= transient_parent;
    size_t parent_peak = 0;
    if (!ns->base) {
      // The checked parent owner stays live throughout the manifest read.
      // Allow for buffer rounding and checksum and identity scratch.
      constexpr size_t kReadScratch = 4096;
      if (kReadScratch >= remaining - parent_bytes)
        return {};
      const size_t read_room = remaining - parent_bytes - kReadScratch;
      std::string parent_graph;
      {
        GraphCacheIo io;
        if (!ReadGraphCache(parent.source, &parent_graph, nullptr, &io,
                            std::min(read_room, size_t{4 * 1024 * 1024})) ||
            io.file_identity != parent.graph_identity ||
            parent_graph.capacity() > read_room)
          return {};
      }
      const size_t graph_capacity = parent_graph.capacity();
      // Recursion charges the transferred owner; its caller retains this
      // buffer.
      ns->base = LoadTyped(parent_graph, store_identity, std::move(parent),
                           known, remaining - graph_capacity, &ancestors,
                           remaining_depth - 1);
      if (!ns->base || ancestors.owned_capacity_bytes > remaining)
        return {};
      parent_peak = graph_capacity + std::max(parent_bytes + kReadScratch,
                                              ancestors.acquisition_peak_bytes);
      RecordStatCounter("capsule.atom.typed_cold_ancestor_layers");
    } else {
      RecordStatCounter("capsule.atom.typed_reused_prefixes");
    }
    if (ns->base->depth + 1 != ns->depth ||
        ancestors.owned_capacity_bytes > remaining)
      return {};
    remaining -= ancestors.owned_capacity_bytes;
    const auto size64 = Get64(length.data());
    if (size64 < kAppendHeader || size64 > kAppendBytes ||
        size64 > remaining / 3)
      return {};
    std::string payload(static_cast<size_t>(size64), '\0');
    const auto append_path = (graph.parent_path() / std::string(name)).string();
    if (!ReadCommitted(append_path, payload.data(), payload.size(), pub.owner,
                       {}, &ns->files))
      return {};
    ns->atoms = DecodeAppend(ns->base->atoms, payload, remaining, receipt);
    if (!ns->atoms)
      return {};
    std::const_pointer_cast<AtomTable::Layer>(ns->atoms->layer_)
        ->publication_lease = pub.owner;
    loaded_ancestors = ancestors.owned_capacity_bytes;
    receipt->owned_capacity_bytes += loaded_ancestors;
    receipt->acquisition_peak_bytes = std::max(
        receipt->acquisition_peak_bytes + loaded_ancestors + transient_parent,
        parent_peak);
    receipt->decoded_atoms += ancestors.decoded_atoms;
    RecordStatCounter("capsule.atom.typed_loaded_append_bytes", payload.size());
  }
  const size_t metadata = ns->metadata_bytes();
  if (metadata > local_room ||
      receipt->owned_capacity_bytes > budget - metadata || !ns->Current())
    return {};
  receipt->owned_capacity_bytes += metadata;
  receipt->acquisition_peak_bytes += metadata;
  if (receipt->acquisition_peak_bytes > budget)
    return {};
  ns->own_capacity_bytes = receipt->owned_capacity_bytes - loaded_ancestors;
  return ns;
} catch (const std::bad_alloc&) {
  return {};
}
}  // namespace capsule_arena
