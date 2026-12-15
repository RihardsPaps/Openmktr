// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef CAPSULE_ARENA_SNAPSHOT_H_
#define CAPSULE_ARENA_SNAPSHOT_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>

#include "capsule_graph.h"

namespace capsule_arena {

// Experimental checked byte backing. A caller must still validate the semantic
// contents of atoms and the Store provenance before using it for execution.
class ArenaSnapshot {
 public:
  static constexpr size_t kLimit = 128 * 1024 * 1024;
  // The component index must establish the atom owner before opening a page.
  static std::shared_ptr<const ArenaSnapshot> OpenBound(
      std::string_view bytes,
      std::shared_ptr<const AtomTable> atoms,
      size_t budget,
      std::pmr::memory_resource* scratch = nullptr);
  ~ArenaSnapshot();
  ArenaSnapshot(const ArenaSnapshot&) = delete;
  ArenaSnapshot& operator=(const ArenaSnapshot&) = delete;
  uint32_t node_count() const { return node_count_; }
  uint32_t edge_count() const { return edge_count_; }
  uint32_t boundary_count() const { return boundary_count_; }
  uint32_t NodeField(uint32_t node, unsigned field) const;
  uint32_t EdgeField(uint32_t edge, unsigned field) const;
  bool MatchesBoundWire(std::string_view wire, const AtomTable& atoms) const;
  bool SamePhysicalLayout(const ArenaSnapshot& other) const;
  bool CompatibleAtomOwner(const AtomTable& atoms) const;
  const std::shared_ptr<const AtomTable>& atoms() const { return atoms_; }
  // Includes the rounded anonymous mapping and conservative lease overhead.
  // Atom-owner storage is separately retained and charged by the caller.
  size_t bytes_owned() const { return mapping_size_ + sizeof(*this) + 512; }

 private:
  friend class ComponentSnapshot;
  static bool EncodeBoundSubset(const GraphPages& graph,
                                const uint32_t* nodes,
                                size_t count,
                                const uint32_t* components,
                                const uint32_t* local,
                                uint32_t component,
                                std::pmr::string* output);
  struct Enabler;
  ArenaSnapshot() = default;
  void* mapping_ = nullptr;
  size_t size_ = 0;
  size_t mapping_size_ = 0;
  uint32_t nodes_offset_ = 0, edges_offset_ = 0;
  uint32_t node_count_ = 0, edge_count_ = 0;
  uint32_t boundary_count_ = 0;
  std::shared_ptr<const AtomTable> atoms_;
};
}  // namespace capsule_arena
#endif  // CAPSULE_ARENA_SNAPSHOT_H_
