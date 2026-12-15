// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include "capsule_atom_pages.h"
#include "capsule_component_snapshot.h"

#include <cstring>
#include <limits>
#include <new>

namespace capsule_arena {
namespace {
constexpr size_t kFixedAllowance = 8192, kPageAllowance = 128;

bool Add(size_t a, size_t b, size_t* out) {
  if (b > std::numeric_limits<size_t>::max() - a)
    return false;
  *out = a + b;
  return true;
}
bool Mul(size_t a, size_t b, size_t* out) {
  if (a && b > std::numeric_limits<size_t>::max() / a)
    return false;
  *out = a * b;
  return true;
}
bool Capacity(size_t pages, size_t manifest, size_t bytes, size_t* total) {
  size_t descriptors;
  return Mul(pages, kPageAllowance, &descriptors) &&
         Add(kFixedAllowance, descriptors, total) &&
         Add(*total, manifest, total) && Add(*total, bytes, total);
}
}  // namespace

AtomPageSet::~AtomPageSet() {
  if (!mapped_resource_)
    return;
  for (size_t i = 0; i < mapped_pages_constructed_; ++i) {
    Page* item = mapped_pages_ + i;
    if (item->mapped_bytes)
      mapped_resource_->deallocate(item->mapped_bytes, item->size,
                                   alignof(char));
    item->~Page();
  }
  if (mapped_pages_)
    mapped_resource_->deallocate(mapped_pages_, page_count_ * sizeof(Page),
                                 alignof(Page));
  if (mapped_manifest_)
    mapped_resource_->deallocate(mapped_manifest_, manifest_size_,
                                 alignof(char));
}
std::string_view AtomPageSet::manifest() const {
  return {ManifestData(), manifest_size_};
}
std::string_view AtomPageSet::page(size_t index) const {
  if (index >= page_count_)
    return {};
  const Page* item = PageAt(index);
  return {item->mapped_bytes ? item->mapped_bytes : item->bytes.get(),
          item->size};
}

size_t AtomPageSet::MeasurePage(const AtomTable& source, uint32_t* next) {
  size_t size = 0;
  while (*next && *next <= source.size()) {
    AtomKind kind;
    std::string_view bytes;
    if (!source.At(*next, &kind, &bytes) || bytes.size() > kPageLimit - kRecord)
      return 0;
    const size_t record = kRecord + bytes.size();
    if (record > kPageLimit - size)
      break;
    size += record;
    ++*next;
  }
  return size;
}

bool AtomPageSet::Measure(const AtomTable& source,
                          size_t limit,
                          size_t* pages,
                          size_t* encoded) {
  *pages = *encoded = 0;
  uint32_t next = 1;
  while (next && next <= source.size()) {
    const size_t size = MeasurePage(source, &next);
    if (!size || !Add(*encoded, size, encoded) || ++*pages > limit)
      return false;
  }
  return true;
}

void AtomPageSet::WriteHeader(const AtomTable& source,
                              size_t pages,
                              char* manifest) {
  memcpy(manifest, "APG1", 4);
  Put32(manifest + 4, 1);
  Put64(manifest + 8, source.generation());
  Put32(manifest + 16, source.size());
  Put32(manifest + 20, static_cast<uint32_t>(pages));
  Put64(manifest + 24, source.payload_bytes());
}

bool AtomPageSet::WritePage(const AtomTable& source,
                            uint32_t first,
                            uint32_t end,
                            char* descriptor,
                            char* data,
                            size_t size) {
  size_t offset = 0;
  for (uint32_t id = first; id != end; ++id) {
    AtomKind kind;
    std::string_view bytes;
    if (!source.At(id, &kind, &bytes) || size - offset < kRecord ||
        bytes.size() > size - offset - kRecord)
      return false;
    Put32(data + offset, id);
    data[offset + 4] = static_cast<char>(kind);
    Put32(data + offset + 5, static_cast<uint32_t>(bytes.size()));
    memcpy(data + offset + kRecord, bytes.data(), bytes.size());
    offset += kRecord + bytes.size();
  }
  Put32(descriptor, first);
  Put32(descriptor + 4, end - first);
  Put32(descriptor + 8, static_cast<uint32_t>(size));
  return offset == size;
}

std::shared_ptr<const AtomPageSet> AtomPageSet::Build(
    const AtomTable& source,
    size_t budget,
    AtomPageReceipt* receipt) {
  if (!receipt || !source.generation())
    return {};
  *receipt = {};
  size_t count, encoded;
  if (!Measure(source, kPageCountLimit, &count, &encoded))
    return {};
  size_t manifest_size, capacity;
  if (!Mul(count, kDescriptor, &manifest_size) ||
      !Add(manifest_size, kHeader, &manifest_size) ||
      !Capacity(count, manifest_size, encoded, &capacity) || capacity > budget)
    return {};
  try {
    auto result =
        std::shared_ptr<AtomPageSet>(new AtomPageSet(ConstructionTag{}));
    result->manifest_ = std::make_unique<char[]>(manifest_size);
    result->manifest_size_ = manifest_size;
    result->pages_ = std::make_unique<Page[]>(count);
    result->page_count_ = count;
    result->generation_ = source.generation();
    result->atom_count_ = source.size();
    result->payload_bytes_ = source.payload_bytes();
    result->owned_bytes_ = capacity;
    char* header = result->manifest_.get();
    WriteHeader(source, count, header);
    uint32_t next = 1;
    for (size_t i = 0; i < count; ++i) {
      const uint32_t first = next;
      auto& page = result->pages_[i];
      page.size = MeasurePage(source, &next);
      if (!page.size)
        return {};
      page.bytes = std::make_unique<char[]>(page.size);
      if (!WritePage(source, first, next, header + kHeader + i * kDescriptor,
                     page.bytes.get(), page.size))
        return {};
    }
    receipt->serialized_bytes = encoded + manifest_size;
    receipt->owned_capacity_bytes = capacity;
    return result;
  } catch (const std::bad_alloc&) {
    return {};
  }
}

std::shared_ptr<const AtomPageSet> AtomPageSet::Open(
    std::string_view manifest,
    const std::vector<std::string_view>& pages,
    size_t budget,
    AtomPageReceipt* receipt) {
  if (!receipt)
    return {};
  *receipt = {};
  if (manifest.size() < kHeader || Get32(manifest.data() + 20) != pages.size())
    return {};
  // Validate caller-owned spans before any page-set allocations.
  size_t descriptors, manifest_size;
  if (!Mul(pages.size(), kDescriptor, &descriptors) ||
      !Add(kHeader, descriptors, &manifest_size) ||
      manifest_size != manifest.size())
    return {};
  for (size_t i = 0; i < pages.size(); ++i) {
    if (Get32(manifest.data() + kHeader + i * kDescriptor + 8) !=
        pages[i].size())
      return {};
  }
  auto reader = [](const void* context, size_t index, char* dst, size_t size) {
    const auto& input =
        *static_cast<const std::vector<std::string_view>*>(context);
    memcpy(dst, input[index].data(), size);
    return true;
  };
  return OpenStream(manifest, reader, &pages, budget, receipt);
}

std::shared_ptr<const AtomPageSet> AtomPageSet::OpenStream(
    std::string_view manifest,
    Reader reader,
    const void* context,
    size_t budget,
    AtomPageReceipt* receipt,
    std::shared_ptr<std::pmr::memory_resource> mapped) {
  if (!receipt)
    return {};
  *receipt = {};
  if (manifest.size() < kHeader || manifest.substr(0, 4) != "APG1" ||
      Get32(manifest.data() + 4) != 1 || !Get64(manifest.data() + 8))
    return {};
  const uint32_t atoms = Get32(manifest.data() + 16);
  const uint32_t count = Get32(manifest.data() + 20);
  const uint64_t payload = Get64(manifest.data() + 24);
  size_t manifest_size, total_bytes = 0, capacity;
  if (count > kPageCountLimit || (count && !reader) ||
      !Mul(count, kDescriptor, &manifest_size) ||
      !Add(manifest_size, kHeader, &manifest_size) ||
      manifest_size != manifest.size() ||
      payload > std::numeric_limits<size_t>::max())
    return {};
  uint64_t next_id = 1;
  for (size_t i = 0; i < count; ++i) {
    const char* desc = manifest.data() + kHeader + i * kDescriptor;
    uint32_t first = Get32(desc), n = Get32(desc + 4), size = Get32(desc + 8);
    if (first != next_id || !n || size > kPageLimit || n > size / kRecord ||
        !Add(total_bytes, size, &total_bytes))
      return {};
    next_id += n;
    if (next_id > uint64_t(atoms) + 1)
      return {};
  }
  size_t headers;
  if (!Mul(atoms, kRecord, &headers) || headers > total_bytes ||
      total_bytes - headers != payload || next_id != uint64_t(atoms) + 1 ||
      (atoms && !count) ||
      !Capacity(count, manifest_size, total_bytes, &capacity) ||
      capacity > budget)
    return {};
  try {
    auto result =
        mapped
            ? std::allocate_shared<AtomPageSet>(
                  SharedResourceAllocator<AtomPageSet>(mapped),
                  ConstructionTag{})
            : std::shared_ptr<AtomPageSet>(new AtomPageSet(ConstructionTag{}));
    result->mapped_resource_ = mapped;
    result->manifest_size_ = manifest_size;
    if (mapped) {
      result->mapped_manifest_ =
          static_cast<char*>(mapped->allocate(manifest_size, alignof(char)));
    } else {
      result->manifest_ = std::make_unique<char[]>(manifest_size);
    }
    memcpy(mapped ? result->mapped_manifest_ : result->manifest_.get(),
           manifest.data(), manifest_size);
    result->page_count_ = count;
    if (mapped && count) {
      result->mapped_pages_ = static_cast<Page*>(
          mapped->allocate(count * sizeof(Page), alignof(Page)));
      for (size_t i = 0; i < count; ++i) {
        new (result->mapped_pages_ + i) Page;
        ++result->mapped_pages_constructed_;
      }
    } else if (!mapped) {
      result->pages_ = std::make_unique<Page[]>(count);
    }
    result->generation_ = Get64(manifest.data() + 8);
    result->atom_count_ = atoms;
    result->payload_bytes_ = static_cast<size_t>(payload);
    result->owned_bytes_ = capacity;
    for (size_t i = 0; i < count; ++i) {
      const size_t size =
          Get32(result->ManifestData() + kHeader + i * kDescriptor + 8);
      Page* item = result->PageAt(i);
      item->size = size;
      if (mapped)
        item->mapped_bytes =
            static_cast<char*>(mapped->allocate(size, alignof(char)));
      else
        item->bytes = std::make_unique<char[]>(size);
      if (!reader(context, i, mapped ? item->mapped_bytes : item->bytes.get(),
                  size))
        return {};
    }
    receipt->serialized_bytes = total_bytes + manifest_size;
    receipt->owned_capacity_bytes = capacity;
    return result;
  } catch (const std::bad_alloc&) {
    return {};
  }
}

std::shared_ptr<const AtomTable> AtomPageSet::AcquireAdvisory(
    size_t budget,
    AtomPageReceipt* receipt,
    AtomTable::Digest digest,
    std::shared_ptr<void> capacity_owner) const {
  if (!receipt)
    return {};
  *receipt = {};
  size_t slots = atom_count_ ? 1 : 0;
  while (slots && slots < uint64_t(atom_count_) * 2) {
    if (slots > std::numeric_limits<size_t>::max() / 2)
      return {};
    slots *= 2;
  }
  size_t views_bytes, index_bytes, peak;
  if (!Mul(atom_count_, sizeof(AtomTable::AtomView), &views_bytes) ||
      !Mul(slots, sizeof(uint32_t), &index_bytes) ||
      !Add(owned_bytes_, views_bytes, &peak) ||
      !Add(peak, index_bytes, &peak) || !Add(peak, kFixedAllowance, &peak) ||
      peak > budget)
    return {};
  try {
    std::unique_ptr<AtomTable::AtomView[]> atoms;
    std::pmr::vector<AtomTable::AtomView> mapped_atoms(
        mapped_resource_ ? mapped_resource_.get()
                         : std::pmr::get_default_resource());
    if (mapped_resource_)
      mapped_atoms.resize(atom_count_);
    else
      atoms = std::make_unique<AtomTable::AtomView[]>(atom_count_);
    AtomTable::AtomView* atom_data =
        mapped_resource_ ? mapped_atoms.data() : atoms.get();
    size_t payload = 0, serialized = manifest_size_;
    uint64_t expected = 1;
    for (size_t p = 0; p < page_count_; ++p) {
      const char* desc = ManifestData() + kHeader + p * kDescriptor;
      uint32_t n = Get32(desc + 4);
      size_t offset = 0;
      const auto bytes = page(p);
      if (!Add(serialized, bytes.size(), &serialized))
        return {};
      for (uint32_t j = 0; j < n; ++j) {
        if (offset > bytes.size() || bytes.size() - offset < kRecord)
          return {};
        const char* item = bytes.data() + offset;
        uint32_t id = Get32(item), length = Get32(item + 5);
        uint8_t kind = static_cast<uint8_t>(item[4]);
        offset += kRecord;
        if (id != expected || expected > atom_count_ || kind > 7 ||
            length > bytes.size() - offset || !Add(payload, length, &payload))
          return {};
        atom_data[expected - 1] = {static_cast<AtomKind>(kind),
                                   bytes.substr(offset, length)};
        offset += length;
        ++expected;
      }
      if (offset != bytes.size())
        return {};
    }
    if (expected != uint64_t(atom_count_) + 1 || payload != payload_bytes_)
      return {};
    auto table = mapped_resource_
                     ? AtomTable::FromPackedMapped(
                           std::move(mapped_atoms), shared_from_this(),
                           generation_, payload, slots, peak, digest,
                           std::move(capacity_owner), mapped_resource_)
                     : AtomTable::FromPacked(std::move(atoms), atom_count_,
                                             shared_from_this(), generation_,
                                             payload, slots, peak, digest,
                                             std::move(capacity_owner));
    if (!table)
      return {};
    receipt->serialized_bytes = serialized;
    receipt->owned_capacity_bytes = peak;
    receipt->acquisition_peak_bytes = peak;
    receipt->index_capacity_bytes = index_bytes;
    receipt->decoded_atoms = atom_count_;
    return table;
  } catch (const std::bad_alloc&) {
    return {};
  }
}

std::shared_ptr<const AtomTable> AtomPageSet::AcquireChecked(
    const AtomTable& expected,
    size_t budget,
    AtomPageReceipt* receipt,
    AtomTable::Digest digest,
    std::shared_ptr<void> capacity_owner) const {
  if (!receipt)
    return {};
  *receipt = {};
  if (generation_ != expected.generation() || atom_count_ != expected.size())
    return {};
  auto checked =
      AcquireAdvisory(budget, receipt, digest, std::move(capacity_owner));
  if (!checked)
    return {};
  for (uint32_t id = 1; id <= atom_count_; ++id) {
    AtomKind a, b;
    std::string_view x, y;
    if (!checked->At(id, &a, &x) || !expected.At(id, &b, &y) || a != b ||
        x != y)
      return {};
    if (id == UINT32_MAX)
      break;
  }
  return checked;
}
}  // namespace capsule_arena
