// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef CAPSULE_ATOM_STORE_H_
#define CAPSULE_ATOM_STORE_H_

#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "capsule_atom_pages.h"
#include "generation.h"

namespace capsule_arena {
struct AtomStoreReceipt {
  size_t staged_capacity_bytes = 0;
  size_t staging_peak_bytes = 0;
  size_t owned_capacity_bytes = 0;
  size_t acquisition_peak_bytes = 0;
  uint64_t decoded_atoms = 0;
  size_t physical_payload_bytes = 0;
  uint32_t appended_atoms = 0;
};
struct StoredAtoms {
  std::shared_ptr<const AtomTable> atoms;
  std::shared_ptr<const GenerationAdviceOwner> generation;
};

struct TypedAtomNamespace {
  std::shared_ptr<const AtomTable> atoms;
  GenerationAtomParent publication;
  std::string store_identity;
  std::shared_ptr<const TypedAtomNamespace> base;
  std::vector<std::pair<std::string, std::string>> files;
  unsigned depth = 0;
  size_t own_capacity_bytes = 0;  // This layer only, including its metadata.
  bool Current() const;
  size_t metadata_bytes() const;
};
inline constexpr unsigned kTypedAtomAppendDepth = 4;

class AtomStore {
 public:
  static bool StageTypedAppend(
      const std::shared_ptr<const TypedAtomNamespace>& base_owner,
      const AtomTable& current,
      const std::string& path,
      const std::string& key,
      size_t caller_owned,
      size_t budget,
      std::string* binding,
      AtomStoreReceipt* receipt,
      std::vector<std::string>* staged_names);
  static std::shared_ptr<const TypedAtomNamespace> LoadTyped(
      std::string_view graph_payload,
      std::string_view store_identity,
      GenerationAtomParent publication,
      const std::shared_ptr<const TypedAtomNamespace>& known,
      size_t budget,
      AtomStoreReceipt* receipt,
      unsigned remaining_depth = kTypedAtomAppendDepth);
  static std::shared_ptr<const TypedAtomNamespace> ExactNamespace(
      std::shared_ptr<const TypedAtomNamespace> known,
      const GenerationAtomParent& publication,
      std::string_view store_identity);
  // Stages only appended ordinals. The base must be the exact immutable
  // graph owner; caller separately commits its checked origin in the selector.
  static bool StageAppend(const AtomTable& base_owner,
                          const AtomTable& current,
                          const std::string& base,
                          const std::string& key,
                          size_t caller_owned,
                          size_t draft_budget,
                          std::string* binding,
                          AtomStoreReceipt* receipt,
                          std::vector<std::string>* staged_names = nullptr);
  // selector_source/owner must be the checked current generation selector;
  // base_owner must come from its independently validated graph reference.
  static StoredAtoms LoadAppend(
      std::shared_ptr<const AtomTable> base_owner,
      std::string_view selector_payload,
      std::string_view store_identity,
      const std::string& selector_source,
      const std::shared_ptr<const GenerationAdviceOwner>& selector_owner,
      const std::string& graph_source,
      const std::string& graph_identity,
      size_t owned_budget,
      AtomStoreReceipt* receipt);
  // Stages a bounded namespace under distinct names and returns the exact
  // binding to embed in the graph manifest. caller_owned includes all other
  // live draft allocations; accepted source atoms are charged separately.
  static bool Stage(
      const AtomTable& source,
      const std::string& base,
      std::string_view key,
      size_t caller_owned,
      size_t draft_budget,
      std::string* binding,
      AtomStoreReceipt* receipt,
      std::vector<std::string>* staged_names = nullptr,
      std::shared_ptr<ComponentSnapshot::Budget> scratch = {},
      std::shared_ptr<ComponentSnapshot::Reservation>* binding_charge = nullptr,
      BoundedAdviceNames* bounded_names = nullptr,
      std::pmr::memory_resource* workspace = nullptr,
      std::pmr::string* bounded_binding = nullptr);
  // graph_payload is the checked v3/v4 graph manifest, separately charged by
  // the caller. It is compared in full to the pinned committed graph file, then
  // its binding and all pages are checked against the same generation.
  static StoredAtoms Load(
      std::string_view graph_payload,
      const std::string& graph_source,
      const std::string& graph_identity,
      size_t owned_budget,
      AtomStoreReceipt* receipt,
      std::shared_ptr<const GenerationAdviceOwner> independent_owner = {},
      std::vector<std::pair<std::string, std::string>>* checked_files = nullptr,
      std::shared_ptr<void> capacity_owner = {},
      std::shared_ptr<std::pmr::memory_resource> mapped = {});
};
}  // namespace capsule_arena
#endif  // CAPSULE_ATOM_STORE_H_
