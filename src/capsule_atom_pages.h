// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef CAPSULE_ATOM_PAGES_H_
#define CAPSULE_ATOM_PAGES_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <string_view>
#include <vector>

#include "capsule_arena.h"

namespace capsule_arena {

// Tracked capacities are owned buffers/arrays plus conservative allocation
// allowances; they are not a total process RSS or an allocator measurement.
struct AtomPageReceipt {
  size_t serialized_bytes = 0;
  size_t owned_capacity_bytes = 0;
  size_t acquisition_peak_bytes = 0;
  size_t index_capacity_bytes = 0;
  uint64_t decoded_atoms = 0;
};

// Immutable after publication. Each page can be written/read individually;
// callers do not need a full-namespace serialized staging string.
class AtomPageSet : public std::enable_shared_from_this<AtomPageSet> {
  struct ConstructionTag {
    ConstructionTag(const ConstructionTag&) = default;

   private:
    ConstructionTag() = default;
    friend class AtomPageSet;
  };

 public:
  static constexpr size_t kPageLimit = 2 * 1024 * 1024;
  static constexpr size_t kPageCountLimit = 65536;
  explicit AtomPageSet(ConstructionTag) {}
  ~AtomPageSet();

  static std::shared_ptr<const AtomPageSet> Build(const AtomTable& source,
                                                  size_t owned_budget,
                                                  AtomPageReceipt* receipt);
  static std::shared_ptr<const AtomPageSet> Open(
      std::string_view manifest,
      const std::vector<std::string_view>& pages,
      size_t owned_budget,
      AtomPageReceipt* receipt);
  // Reader fills one owned page directly and must not retain its destination.
  // The manifest and the reader's own working storage are charged by caller.
  using Reader = bool (*)(const void*, size_t, char*, size_t);
  static std::shared_ptr<const AtomPageSet> OpenStream(
      std::string_view manifest,
      Reader reader,
      const void* context,
      size_t owned_budget,
      AtomPageReceipt* receipt,
      std::shared_ptr<std::pmr::memory_resource> mapped = {});
  // APG1 describes layout only. expected must be an independently established
  // exact namespace witness, not a table decoded from these same page bytes.
  std::shared_ptr<const AtomTable> AcquireChecked(
      const AtomTable& expected,
      size_t owned_budget,
      AtomPageReceipt* receipt,
      AtomTable::Digest digest = nullptr,
      std::shared_ptr<void> capacity_owner = {}) const;
  std::string_view manifest() const;
  size_t page_count() const { return page_count_; }
  std::string_view page(size_t index) const;
  uint64_t generation() const { return generation_; }

 private:
  friend class AtomStore;
  static constexpr size_t kHeader = 32, kDescriptor = 12, kRecord = 9;
  // Both writers measure before allocating. The staged writer holds one
  // page at a time and has a smaller publication slot limit.
  static bool Measure(const AtomTable& source,
                      size_t limit,
                      size_t* pages,
                      size_t* encoded);
  static size_t MeasurePage(const AtomTable& source, uint32_t* next);
  static void WriteHeader(const AtomTable& source,
                          size_t pages,
                          char* manifest);
  static bool WritePage(const AtomTable& source,
                        uint32_t first,
                        uint32_t end,
                        char* descriptor,
                        char* data,
                        size_t size);
  AtomPageSet(const AtomPageSet&) = delete;
  AtomPageSet& operator=(const AtomPageSet&) = delete;
  AtomPageSet(AtomPageSet&&) = delete;
  AtomPageSet& operator=(AtomPageSet&&) = delete;
  std::shared_ptr<const AtomTable> AcquireAdvisory(
      size_t owned_budget,
      AtomPageReceipt* receipt,
      AtomTable::Digest digest = nullptr,
      std::shared_ptr<void> capacity_owner = {}) const;
  struct Page {
    std::unique_ptr<char[]> bytes;
    char* mapped_bytes = nullptr;
    size_t size = 0;
  };
  const char* ManifestData() const {
    return mapped_manifest_ ? mapped_manifest_ : manifest_.get();
  }
  Page* PageAt(size_t index) {
    return mapped_pages_ ? mapped_pages_ + index : pages_.get() + index;
  }
  const Page* PageAt(size_t index) const {
    return mapped_pages_ ? mapped_pages_ + index : pages_.get() + index;
  }
  std::shared_ptr<std::pmr::memory_resource> mapped_resource_;
  char* mapped_manifest_ = nullptr;
  Page* mapped_pages_ = nullptr;
  size_t mapped_pages_constructed_ = 0;
  std::unique_ptr<char[]> manifest_;
  size_t manifest_size_ = 0;
  std::unique_ptr<Page[]> pages_;
  size_t page_count_ = 0;
  uint64_t generation_ = 0;
  uint32_t atom_count_ = 0;
  size_t payload_bytes_ = 0;
  size_t owned_bytes_ = 0;
  // Pinned generation accompanies page-backed graph readers after Store dies.
  std::shared_ptr<const void> provenance_owner_;
};

}  // namespace capsule_arena
#endif  // CAPSULE_ATOM_PAGES_H_
