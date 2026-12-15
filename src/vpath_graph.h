// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef VPATH_GRAPH_H_
#define VPATH_GRAPH_H_

#include <sys/mman.h>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <new>
#include <string_view>
#include <type_traits>

#include "capsule_component_snapshot.h"
#include "graph_capsule.h"

// Worker-private topology. Only names and ordered edges survive a fork. No
// symbol, producer pointer, filesystem answer or recipe is valid next request.
// Zero-filled anonymous mappings keep a failed child's draft separate from
// the last accepted graph. Only the supervisor advances the owner.
namespace vpath_graph {

struct Graph {
  static constexpr uint32_t kSlots = 32768;
  static constexpr uint32_t kEdges = 196608;
  static constexpr uint32_t kBytes = 2 * 1024 * 1024;
  struct Node {
    uint32_t offset, length;
    uint32_t parent, first, count;
  };
  class Edge {
   public:
    Edge() = default;
    Edge(uint32_t lexical, uint32_t selected, bool source)
        : lexical_(static_cast<uint16_t>(lexical)),
          selected_(static_cast<uint16_t>(selected | (source ? kSource : 0))) {}

    uint32_t lexical() const { return lexical_; }
    uint32_t selected() const { return selected_ & (kSource - 1); }
    bool source() const { return (selected_ & kSource) != 0; }

   private:
    // Both IDs come from successful Bind calls. A valid slot cannot use
    // the high bit reserved for the source-boundary hint.
    static constexpr uint16_t kSource = 1u << 15;
    static_assert(kSlots <= kSource);
    uint16_t lexical_, selected_;
  };
  static_assert(sizeof(Edge) == sizeof(uint32_t));
  static_assert(std::is_trivially_copyable_v<Edge>);
  // Keep only the hash index sparse. A zero bucket has no name. Dense,
  // one-based entries let requests allocate bindings just for live IDs and
  // avoid faulting in the whole node array for a one-component edit.
  uint16_t index[kSlots]{};
  Node nodes[kSlots];
  Edge edges[kEdges];
  char bytes[kBytes];
  uint32_t names = 0, used = 0, size = 0, components = 0;

  std::string_view Name(uint32_t id) const {
    return {bytes + nodes[id].offset, nodes[id].length};
  }

  uint32_t Find(std::string_view name) const {
    const auto bucket = Bucket(name);
    return bucket == kSlots || !index[bucket] ? kSlots : index[bucket] - 1;
  }

  uint32_t Bind(std::string_view name) {
    const auto bucket = Bucket(name);
    if (bucket == kSlots)
      return kSlots;
    if (index[bucket])
      return index[bucket] - 1;
    if (name.size() > kBytes - used)
      return kSlots;
    const auto id = names++;
    index[bucket] = id + 1;
    nodes[id] = {used, static_cast<uint32_t>(name.size()), 0, 0, 0};
    memcpy(bytes + used, name.data(), name.size());
    used += name.size();
    return id;
  }

 private:
  // A missing name or excessive collision chain selects ordinary traversal.
  uint32_t Bucket(std::string_view name) const {
    if (name.empty())
      return kSlots;
    uint32_t id = std::hash<std::string_view>{}(name) % kSlots;
    for (unsigned i = 0; i < 32; ++i, id = (id + 1) % kSlots)
      if (!index[id] || Name(index[id] - 1) == name)
        return id;
    return kSlots;
  }
};

class Owner {
 public:
  Owner() = default;
  Owner(const Owner&) = delete;
  Owner& operator=(const Owner&) = delete;
  ~Owner() {
    if (graph_)
      munmap(graph_, sizeof(Graph));
  }

  void Prepare(bool shared = true) noexcept {
    try {
      // Both owners are charged while the fresh request runs. Failure to
      // reserve either mapping cannot fail a useful ordinary publication.
      auto charge =
          graph_capsule::AcceptedBudget()->ReserveExact(sizeof(Graph));
      if (!charge || !charge->SealAgainstTransfer())
        return;
      void* memory =
          mmap(nullptr, sizeof(Graph), PROT_READ | PROT_WRITE,
               MAP_ANONYMOUS | (shared ? MAP_SHARED : MAP_PRIVATE), -1, 0);
      if (memory == MAP_FAILED)
        return;
      graph_ = new (memory) Graph;
      charge_ = std::move(charge);
    } catch (const std::bad_alloc&) {
    }
  }

  void Commit(const Owner& draft) {
    const auto* delta = draft.get();
    if (!delta || !delta->components)
      return;
    // Never keep a shared mapping in the supervisor between requests. The
    // next child gets a private, copy-on-write view of the committed graph.
    if (!graph_)
      Prepare(false);
    if (!graph_)
      return;
    auto& base = *graph_;
    // A full append arena is disposable. Absent components will be captured
    // by their next live traversal. Never evict an edge while it is in use.
    if (!base.components || delta->size > Graph::kEdges - base.size ||
        delta->used > Graph::kBytes - base.used) {
      // Replace every bucket, so stale IDs cannot reach the unused tail.
      memcpy(base.index, delta->index, sizeof(base.index));
      memcpy(base.nodes, delta->nodes, delta->names * sizeof(Graph::Node));
      base.names = delta->names;
      memcpy(base.edges, delta->edges, delta->size * sizeof(Graph::Edge));
      memcpy(base.bytes, delta->bytes, delta->used);
      base.used = delta->used;
      base.size = delta->size;
      base.components = delta->components;
      return;
    }
    for (uint32_t i = 0; i < delta->names; ++i) {
      const auto& node = delta->nodes[i];
      if (!node.count)
        continue;
      const auto owner = base.Bind(delta->Name(i));
      const auto parent = base.Bind(delta->Name(node.parent));
      if (owner == Graph::kSlots || parent == Graph::kSlots)
        continue;
      uint32_t j = 0;
      for (; j < node.count; ++j) {
        const auto& edge = delta->edges[node.first + j];
        const auto raw = base.Bind(delta->Name(edge.lexical()));
        const auto id = base.Bind(delta->Name(edge.selected()));
        if (raw == Graph::kSlots || id == Graph::kSlots)
          break;
        base.edges[base.size + j] = {raw, id, edge.source()};
      }
      if (j != node.count)
        continue;
      auto& target = base.nodes[owner];
      if (!target.count)
        ++base.components;
      // Only replace a span once all its edges have been remapped.
      if (node.count <= target.count) {
        memcpy(base.edges + target.first, base.edges + base.size,
               node.count * sizeof(Graph::Edge));
      } else {
        target.first = base.size;
        base.size += node.count;
      }
      target.parent = parent;
      target.count = node.count;
    }
  }

  Graph* get() const { return graph_; }

 private:
  Graph* graph_ = nullptr;
  std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation> charge_;
};

struct Request {
  const Graph* base = nullptr;
  Graph* draft = nullptr;
};

}  // namespace vpath_graph
#endif  // VPATH_GRAPH_H_
