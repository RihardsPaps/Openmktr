// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef CAPSULE_GRAPH_H_
#define CAPSULE_GRAPH_H_

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <memory_resource>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "capsule_arena.h"
#include "capsule_sequence.h"

struct DepNode;

namespace capsule_arena {

// Each ID is resolved only against the generation's atom owner. The three
// identities are deliberately independent, so an emission or preparation
// change does not alter the shape identity.
struct GraphNode {
  std::array<NameId, 4> names;  // canonical, lexical, provider, pattern
  NameId file;
  NameId rule_file;
  uint32_t line = 0;
  uint32_t rule_line = 0;
  uint32_t flags = 0;
  ScopeId scope;  // Legacy exact scope descriptor.
  // Canonical frozen trie view in the graph atom owner. Zero means absent;
  // older pages must never interpret their legacy descriptor as this view.
  ScopeId canonical_scope;
  RuleId rule;
  InputListId shape;
  // implicit outputs/inputs, then normal, order-only and validation inputs.
  std::array<InputListId, 5> lists;
  std::array<ExprId, 3> metadata;  // depfile, pool, tags
  PreparedTemplateId preparation;
  ExprId emission;
  uint32_t edge_begin = 0;
  uint32_t edge_count = 0;
};

struct GraphEdge {
  NameId spelling;
  // A boundary is represented by a separately validated request-side slot;
  // an internal edge names an ordinal within this same graph generation.
  uint32_t target = 0;
  uint8_t kind = 0;  // normal, order-only, validation
  bool boundary = false;
  // Owned query and parent-consumed interface bytes; a request must still
  // validate this contract and the associated ownership before reuse.
  ExprId contract;
};

class GraphPages {
 public:
  static constexpr size_t kPageNodes = 1024;
  static constexpr size_t kPageEdges = 4096;
  static constexpr size_t kLogicalBytesLimit = 128 * 1024 * 1024;
  class Builder;

  const GraphNode* Node(GraphRef ref) const;
  std::optional<GraphRef> RefAt(size_t ordinal) const;
  const GraphEdge* Edge(size_t ordinal) const;
  std::pmr::string EncodeNodePage(size_t page,
                                  std::pmr::memory_resource* resource =
                                      std::pmr::new_delete_resource()) const;
  std::pmr::string EncodeEdgePage(size_t page,
                                  std::pmr::memory_resource* resource =
                                      std::pmr::new_delete_resource()) const;
  std::optional<GraphRef> Find(const AtomTable* owner, NameId name) const;
  uint64_t generation() const { return generation_; }
  bool HasCapacityOwner() const { return static_cast<bool>(capacity_owner_); }
  using CapacityCheck = bool (*)(const void*, const void*);
  bool CapacityOwnerInBudget(const void* budget) const {
    return capacity_owner_ && budget && capacity_check_ &&
           capacity_check_(capacity_owner_.get(), budget);
  }
  size_t node_count() const { return node_count_; }
  size_t edge_count() const { return edge_count_; }
  size_t boundary_count() const { return boundary_count_; }
  // Payload/page estimate only. Atom allocator capacity and all transient
  // index allocations are not yet charged; this is not an admission proof.
  size_t estimated_bytes() const { return estimated_bytes_; }
  // Excludes the separately owned atom table; shared pages are charged fully.
  std::optional<size_t> OwnedCapacityBound(size_t limit) const;
  // Bound page/index construction separately from atoms and caller scratch.
  static std::optional<size_t> ConstructionCapacityBound(size_t nodes,
                                                         size_t edges,
                                                         size_t limit);
  // Upper bound charged before constructing page and index storage.
  static std::optional<size_t> AdmissionBytes(size_t nodes,
                                              size_t edges,
                                              size_t atom_bytes);
  const std::shared_ptr<const AtomTable>& atoms() const { return atoms_; }

 private:
  struct NodePage {
    std::array<GraphNode, kPageNodes> items;
  };
  struct EdgePage {
    std::array<GraphEdge, kPageEdges> items;
  };
  static_assert(sizeof(NodePage) <= 2 * 1024 * 1024, "oversized node page");
  static_assert(sizeof(EdgePage) <= 2 * 1024 * 1024, "oversized edge page");
  struct IndexEntry {
    NameId name;
    uint32_t ordinal;
  };
  std::shared_ptr<void> capacity_owner_;
  CapacityCheck capacity_check_ = nullptr;
  uint64_t generation_ = 0;
  size_t node_count_ = 0, edge_count_ = 0, boundary_count_ = 0;
  size_t estimated_bytes_ = 0;
  std::shared_ptr<const AtomTable> atoms_;
  std::vector<std::shared_ptr<const NodePage>> nodes_;
  std::vector<std::shared_ptr<const EdgePage>> edges_;
  Sequence<IndexEntry, kLogicalBytesLimit> index_;
};

class GraphPages::Builder {
 public:
  explicit Builder(std::shared_ptr<const AtomTable> atoms,
                   uint32_t boundary_count = 0,
                   std::shared_ptr<void> capacity_owner = {},
                   CapacityCheck capacity_check = nullptr);
  Builder(const Builder&) = delete;
  Builder& operator=(const Builder&) = delete;
  bool AddNode(const GraphNode& node);
  bool AddEdge(const GraphEdge& edge);
  // These page bytes contain raw IDs, not namespace authority. The caller
  // must first compare the complete serialized atom namespace in a checked
  // enclosing manifest against this builder's exact owner.
  bool AddNodePage(std::string_view bytes, size_t expected = 0);
  bool AddEdgePage(std::string_view bytes, size_t expected = 0);
  // The temporary sorting index can join a caller's bounded scratch resource.
  std::shared_ptr<const GraphPages> Freeze(
      std::pmr::memory_resource* scratch = std::pmr::get_default_resource());
  size_t RetainedPageStorageBytes() const {
    return nodes_.capacity() * sizeof(nodes_[0]) +
           edges_.capacity() * sizeof(edges_[0]);
  }

 private:
  std::shared_ptr<const AtomTable> atoms_;
  std::shared_ptr<void> capacity_owner_;
  CapacityCheck capacity_check_ = nullptr;
  std::vector<std::shared_ptr<NodePage>> nodes_;
  std::vector<std::shared_ptr<EdgePage>> edges_;
  size_t node_count_ = 0, edge_count_ = 0, bytes_ = 0;
  uint32_t boundary_count_ = 0;
  bool failed_ = false;
};

struct GraphHandle {
  std::shared_ptr<const GraphPages> owner;
  GraphRef ref;
  const GraphNode* Get() const { return owner ? owner->Node(ref) : nullptr; }
  explicit operator bool() const { return Get() != nullptr; }
};

// Structural demand-root index. Keys and ordinals are valid only with the
// exact GraphPages atom owner; a Store must independently authenticate the
// committed origin and current selector before granting this index.
using PagedRootIndex = std::vector<std::pair<NameId, uint32_t>>;
std::pmr::string EncodePagedRootIndex(
    const GraphPages& graph,
    const PagedRootIndex& roots,
    std::pmr::memory_resource* resource = std::pmr::new_delete_resource());
std::optional<PagedRootIndex> DecodePagedRootIndex(std::string_view bytes,
                                                   const GraphPages& graph,
                                                   size_t owned_budget);

class ArenaSnapshot;
struct SnapshotHandle {
  const ArenaSnapshot* owner = nullptr;
  uint32_t ordinal = 0;
};

struct NodeEdgeView {
  std::string_view spelling;
  uint8_t kind = 0;
  bool boundary = false;
  uint32_t boundary_slot = 0;
  ExprId contract;
  const DepNode* live_target = nullptr;
  GraphHandle graph_target;
  SnapshotHandle snapshot_target;
};

// A view never owns live session state. Graph handles, in contrast, keep the
// immutable graph generation and its atom namespace alive.
class NodeView {
 public:
  explicit NodeView(const DepNode* live) : live_(live) {}
  explicit NodeView(GraphHandle graph) : graph_(std::move(graph)) {}
  explicit NodeView(SnapshotHandle snapshot);
  const DepNode* live() const { return live_; }
  const GraphNode* graph() const { return graph_.Get(); }
  const GraphHandle& graph_handle() const { return graph_; }
  bool valid() const;
  const SnapshotHandle& snapshot() const { return snapshot_; }
  std::string_view name(size_t index) const;
  uint32_t flags() const;
  std::string_view location_file(bool rule = false) const;
  uint32_t location_line(bool rule = false) const;
  // Lists are implicit outputs/inputs, normal, order-only and validations.
  // Views borrow the NodeView's live node or retained graph owner.
  bool VisitInputs(size_t list,
                   const std::function<bool(std::string_view)>& visit) const;
  bool VisitEdges(const std::function<bool(const NodeEdgeView&)>& visit) const;

 private:
  const DepNode* live_ = nullptr;
  GraphHandle graph_;
  SnapshotHandle snapshot_;
};

}  // namespace capsule_arena
#endif  // CAPSULE_GRAPH_H_
