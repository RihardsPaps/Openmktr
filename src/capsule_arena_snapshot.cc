// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include "capsule_arena_snapshot.h"

#include <sys/mman.h>
#include <unistd.h>
#include <algorithm>
#include <cstring>
#include <vector>

namespace capsule_arena {
namespace {
constexpr uint32_t kHeader = 40;
constexpr uint32_t kNodeWidth = 100;
constexpr uint32_t kEdgeWidth = 20;
bool SameOrdinal(const AtomTable& before, const AtomTable& after, uint32_t id) {
  if (!id)
    return true;
  AtomKind a, b;
  std::string_view left, right;
  return before.At(id, &a, &left) && after.At(id, &b, &right) && a == b &&
         left == right;
}
bool NodeAtomField(unsigned field) {
  return field < 6 || (field >= 9 && field < 23);
}
}  // namespace

bool ArenaSnapshot::EncodeBoundSubset(const GraphPages& graph,
                                      const uint32_t* nodes,
                                      size_t count,
                                      const uint32_t* components,
                                      const uint32_t* local,
                                      uint32_t component,
                                      std::pmr::string* output) try {
  if (!output || !nodes || !components || !local || !count ||
      count > UINT32_MAX)
    return false;
  uint64_t edge_count = 0;
  for (size_t i = 0; i < count; ++i) {
    if (nodes[i] >= graph.node_count() || components[nodes[i]] != component)
      return false;
    const auto ref = graph.RefAt(nodes[i]);
    const auto* node = ref ? graph.Node(*ref) : nullptr;
    if (!node ||
        uint64_t(node->edge_begin) + node->edge_count > graph.edge_count())
      return false;
    edge_count += node->edge_count;
    if (edge_count > graph.edge_count())
      return false;
  }
  const uint64_t edge_offset = kHeader + uint64_t(count) * kNodeWidth;
  const uint64_t length = edge_offset + edge_count * kEdgeWidth;
  if (edge_count > UINT32_MAX || length > kLimit)
    return false;
  output->clear();
  output->reserve(static_cast<size_t>(length));
  output->append("ASN1", 4);
  auto put = [&](uint32_t value) { Append32(value, output); };
  for (uint32_t value :
       {1u, 0x01020304u, kHeader, kHeader, static_cast<uint32_t>(edge_offset),
        static_cast<uint32_t>(length), static_cast<uint32_t>(count),
        static_cast<uint32_t>(edge_count),
        static_cast<uint32_t>(graph.boundary_count())})
    put(value);
  uint32_t next_edge = 0;
  for (size_t i = 0; i < count; ++i) {
    const auto& n = *graph.Node(*graph.RefAt(nodes[i]));
    for (auto value : n.names)
      put(value.index);
    for (uint32_t value :
         {n.file.index, n.rule_file.index, n.line, n.rule_line, n.flags,
          n.scope.index, n.canonical_scope.index, n.rule.index, n.shape.index})
      put(value);
    for (auto value : n.lists)
      put(value.index);
    for (auto value : n.metadata)
      put(value.index);
    for (uint32_t value :
         {n.preparation.index, n.emission.index, next_edge, n.edge_count})
      put(value);
    next_edge += n.edge_count;
  }
  for (size_t i = 0; i < count; ++i) {
    const auto& node = *graph.Node(*graph.RefAt(nodes[i]));
    for (uint32_t j = 0; j < node.edge_count; ++j) {
      const auto* edge = graph.Edge(node.edge_begin + j);
      if (!edge || (!edge->boundary && (edge->target >= graph.node_count() ||
                                        components[edge->target] != component)))
        return false;
      for (uint32_t value :
           {edge->spelling.index,
            edge->boundary ? edge->target : local[edge->target],
            uint32_t(edge->kind), uint32_t(edge->boundary),
            edge->contract.index})
        put(value);
    }
  }
  return output->size() == length;
} catch (const std::bad_alloc&) {
  return false;
}

bool ArenaSnapshot::MatchesBoundWire(std::string_view wire,
                                     const AtomTable& atoms) const {
  return wire.size() == size_ &&
         std::memcmp(mapping_, wire.data(), wire.size()) == 0 &&
         CompatibleAtomOwner(atoms);
}

bool ArenaSnapshot::SamePhysicalLayout(const ArenaSnapshot& other) const {
  return this == &other || (size_ == other.size_ &&
                            std::memcmp(mapping_, other.mapping_, size_) == 0);
}

bool ArenaSnapshot::CompatibleAtomOwner(const AtomTable& atoms) const {
  for (uint32_t i = 0; i < node_count_; ++i)
    for (unsigned j = 0; j < 25; ++j)
      if (NodeAtomField(j) && !SameOrdinal(*atoms_, atoms, NodeField(i, j)))
        return false;
  for (uint32_t i = 0; i < edge_count_; ++i)
    if (!SameOrdinal(*atoms_, atoms, EdgeField(i, 0)) ||
        !SameOrdinal(*atoms_, atoms, EdgeField(i, 4)))
      return false;
  return true;
}

struct ArenaSnapshot::Enabler : ArenaSnapshot {
  Enabler() = default;
};
std::shared_ptr<const ArenaSnapshot> ArenaSnapshot::OpenBound(
    std::string_view bytes,
    std::shared_ptr<const AtomTable> atoms,
    size_t budget,
    std::pmr::memory_resource* scratch) {
  if (!atoms || bytes.size() < kHeader || bytes.size() > kLimit ||
      bytes.size() > budget || bytes.substr(0, 4) != "ASN1")
    return {};
  const long system_page = sysconf(_SC_PAGESIZE);
  if (system_page <= 0)
    return {};
  const size_t page_size = static_cast<size_t>(system_page);
  if (bytes.size() > SIZE_MAX - (page_size - 1))
    return {};
  const size_t mapping_size =
      ((bytes.size() + page_size - 1) / page_size) * page_size;
  if (mapping_size > budget ||
      sizeof(ArenaSnapshot) + 512 > budget - mapping_size)
    return {};
  const size_t lease_bytes = mapping_size + sizeof(ArenaSnapshot) + 512;
  std::shared_ptr<ArenaSnapshot> result;
  if (scratch)
    result = std::allocate_shared<Enabler>(
        std::pmr::polymorphic_allocator<Enabler>(scratch));
  else
    result = std::shared_ptr<ArenaSnapshot>(new ArenaSnapshot);
  result->mapping_ = mmap(nullptr, mapping_size, PROT_READ | PROT_WRITE,
                          MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (result->mapping_ == MAP_FAILED) {
    result->mapping_ = nullptr;
    return {};
  }
  result->size_ = bytes.size();
  result->mapping_size_ = mapping_size;
  std::memcpy(result->mapping_, bytes.data(), bytes.size());
  if (mprotect(result->mapping_, mapping_size, PROT_READ) != 0)
    return {};
  bytes = std::string_view(static_cast<const char*>(result->mapping_),
                           bytes.size());
  if (bytes.substr(0, 4) != "ASN1")
    return {};
  const char* p = bytes.data();
  const uint32_t no = Get32(p + 16), eo = Get32(p + 20), end = Get32(p + 24);
  const uint32_t nc = Get32(p + 28), ec = Get32(p + 32), bc = Get32(p + 36);
  if (Get32(p + 4) != 1 || Get32(p + 8) != 0x01020304 ||
      Get32(p + 12) != kHeader || !nc || no != kHeader || end != bytes.size() ||
      uint64_t(no) + uint64_t(nc) * kNodeWidth != eo ||
      uint64_t(eo) + uint64_t(ec) * kEdgeWidth != end)
    return {};
  auto typed = [&](uint32_t id, AtomKind kind, bool required) {
    if (!id)
      return !required;
    AtomKind actual;
    std::string_view unused;
    return atoms->At(id, &actual, &unused) && actual == kind;
  };
  // Preserve the existing scratch allowance at the page budget boundary.
  if (uint64_t(lease_bytes) + std::string{}.capacity() + ec +
          uint64_t(nc) * 12 >
      budget)
    return {};
  auto* resource = scratch ? scratch : std::pmr::get_default_resource();
  std::pmr::vector<uint8_t> used(ec, 0, resource);
  std::pmr::vector<uint32_t> names(resource);
  names.reserve(nc);
  std::pmr::vector<uint32_t> indegree(nc, 0, resource);
  for (uint32_t i = 0; i < nc; ++i) {
    const char* n = p + no + uint64_t(i) * kNodeWidth;
    auto f = [&](unsigned j) { return Get32(n + j * 4); };
    if (!typed(f(0), AtomKind::kName, true) ||
        !typed(f(1), AtomKind::kName, true) ||
        !typed(f(2), AtomKind::kName, false) ||
        !typed(f(3), AtomKind::kName, false) ||
        !typed(f(4), AtomKind::kName, false) ||
        !typed(f(5), AtomKind::kName, false) ||
        (f(6) > INT32_MAX && f(6) != UINT32_MAX) ||
        (f(7) > INT32_MAX && f(7) != UINT32_MAX) || f(8) >= (1u << 14) ||
        !typed(f(9), AtomKind::kScope, true) ||
        !typed(f(10), AtomKind::kScope, false) ||
        !typed(f(11), AtomKind::kRule, false) ||
        !typed(f(12), AtomKind::kInputList, true))
      return {};
    names.push_back(f(0));
    for (unsigned j = 13; j < 18; ++j)
      if (!typed(f(j), AtomKind::kInputList, false))
        return {};
    for (unsigned j = 18; j < 21; ++j)
      if (!typed(f(j), AtomKind::kExpr, false))
        return {};
    if (!typed(f(21), AtomKind::kPreparedTemplate, false) ||
        !typed(f(22), AtomKind::kExpr, false) || f(23) > ec ||
        f(24) > ec - f(23))
      return {};
    for (uint32_t j = 0; j < f(24); ++j)
      if (used[f(23) + j]++)
        return {};
  }
  std::sort(names.begin(), names.end());
  if (std::adjacent_find(names.begin(), names.end()) != names.end())
    return {};
  for (uint32_t i = 0; i < ec; ++i) {
    const char* e = p + eo + uint64_t(i) * kEdgeWidth;
    const uint32_t target = Get32(e + 4), kind = Get32(e + 8),
                   boundary = Get32(e + 12);
    if (!used[i] || !typed(Get32(e), AtomKind::kName, true) || kind > 2 ||
        boundary > 1 || target >= (boundary ? bc : nc) ||
        !typed(Get32(e + 16), AtomKind::kExpr, false))
      return {};
    if (!boundary)
      ++indegree[target];
  }
  std::pmr::vector<uint32_t> queue(resource);
  queue.reserve(nc);
  for (uint32_t i = 0; i < nc; ++i)
    if (!indegree[i])
      queue.push_back(i);
  for (size_t q = 0; q < queue.size(); ++q) {
    const char* n = p + no + uint64_t(queue[q]) * kNodeWidth;
    const uint32_t first = Get32(n + 23 * 4), count = Get32(n + 24 * 4);
    for (uint32_t j = 0; j < count; ++j) {
      const char* e = p + eo + uint64_t(first + j) * kEdgeWidth;
      if (!Get32(e + 12) && --indegree[Get32(e + 4)] == 0)
        queue.push_back(Get32(e + 4));
    }
  }
  if (queue.size() != nc)
    return {};
  result->nodes_offset_ = no;
  result->edges_offset_ = eo;
  result->node_count_ = nc;
  result->edge_count_ = ec;
  result->boundary_count_ = bc;
  result->atoms_ = std::move(atoms);
  return result;
}
ArenaSnapshot::~ArenaSnapshot() {
  if (mapping_)
    munmap(mapping_, mapping_size_);
}
uint32_t ArenaSnapshot::NodeField(uint32_t node, unsigned field) const {
  return node < node_count_ && field < 25
             ? Get32(static_cast<const char*>(mapping_) + nodes_offset_ +
                     uint64_t(node) * kNodeWidth + field * 4)
             : 0;
}
uint32_t ArenaSnapshot::EdgeField(uint32_t edge, unsigned field) const {
  return edge < edge_count_ && field < 5
             ? Get32(static_cast<const char*>(mapping_) + edges_offset_ +
                     uint64_t(edge) * kEdgeWidth + field * 4)
             : 0;
}
}  // namespace capsule_arena
