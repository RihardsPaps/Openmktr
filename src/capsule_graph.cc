// FORK MODIFICATION NOTICE (2026)
// Share fixed-width little-endian encoding across capsule pages and snapshots.
// Encode bounded and ordinary graph pages with the same wire format.
// Bound page and index allocation capacity independently of atom ownership.
// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include "capsule_graph.h"
#include "capsule_arena_snapshot.h"

#include <algorithm>
#include <atomic>
#include <limits>
#include <utility>

#include "dep.h"
#include "graph_optimization.h"

namespace capsule_arena {
namespace {
std::atomic<uint64_t> next_generation{1};

bool Take32(std::string_view* input, uint32_t* value) {
  if (input->size() < 4)
    return false;
  *value = Get32(input->data());
  input->remove_prefix(4);
  return true;
}
}  // namespace

std::pmr::string EncodePagedRootIndex(const GraphPages& graph,
                                      const PagedRootIndex& roots,
                                      std::pmr::memory_resource* resource) {
  constexpr size_t kWireLimit = 2 * 1024 * 1024;
  if (!graph.atoms() || roots.empty() || roots.size() > (kWireLimit - 8) / 8)
    return {};
  std::pmr::string result("PRI1", resource);
  result.reserve(8 + roots.size() * 8);
  Append32(static_cast<uint32_t>(roots.size()), &result);
  uint32_t previous = 0;
  for (const auto& [name, ordinal] : roots) {
    const auto ref = graph.RefAt(ordinal);
    const auto* node = ref ? graph.Node(*ref) : nullptr;
    if (!name || name.index <= previous || !graph.atoms()->Contains(name) ||
        !node || node->names[0] != name)
      return {};
    previous = name.index;
    Append32(name.index, &result);
    Append32(ordinal, &result);
  }
  return result;
}

std::optional<PagedRootIndex> DecodePagedRootIndex(std::string_view bytes,
                                                   const GraphPages& graph,
                                                   size_t owned_budget) {
  constexpr size_t kWireLimit = 2 * 1024 * 1024;
  if (!graph.atoms() || bytes.size() > kWireLimit || bytes.size() < 8 ||
      bytes.substr(0, 4) != "PRI1")
    return {};
  bytes.remove_prefix(4);
  uint32_t count;
  if (!Take32(&bytes, &count) || !count || count > graph.node_count() ||
      count > owned_budget / sizeof(PagedRootIndex::value_type) ||
      bytes.size() != static_cast<size_t>(count) * 8)
    return {};
  PagedRootIndex roots;
  roots.reserve(count);
  uint32_t previous = 0;
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t raw_name, ordinal;
    if (!Take32(&bytes, &raw_name) || !Take32(&bytes, &ordinal))
      return {};
    const NameId name{raw_name};
    const auto ref = graph.RefAt(ordinal);
    const auto* node = ref ? graph.Node(*ref) : nullptr;
    if (!name || name.index <= previous || !graph.atoms()->Contains(name) ||
        !node || node->names[0] != name)
      return {};
    previous = name.index;
    roots.emplace_back(name, ordinal);
  }
  return roots;
}

const GraphNode* GraphPages::Node(GraphRef ref) const {
  if (!generation_ || ref.generation != generation_ ||
      ref.page >= nodes_.size() || ref.slot >= kPageNodes)
    return nullptr;
  const size_t ordinal = static_cast<size_t>(ref.page) * kPageNodes + ref.slot;
  return ordinal < node_count_ ? &nodes_[ref.page]->items[ref.slot] : nullptr;
}

std::optional<GraphRef> GraphPages::RefAt(size_t ordinal) const {
  if (ordinal >= node_count_)
    return {};
  return GraphRef{generation_, static_cast<uint32_t>(ordinal / kPageNodes),
                  static_cast<uint32_t>(ordinal % kPageNodes)};
}

const GraphEdge* GraphPages::Edge(size_t ordinal) const {
  if (ordinal >= edge_count_)
    return nullptr;
  return &edges_[ordinal / kPageEdges]->items[ordinal % kPageEdges];
}

std::optional<size_t> GraphPages::OwnedCapacityBound(size_t limit) const {
  size_t total = 0;
  auto charge = [&](size_t count, size_t unit) {
    if (unit && count > (limit - total) / unit)
      return false;
    total += count * unit;
    return true;
  };
  if (!charge(1, sizeof(GraphPages) + 512) ||
      !charge(nodes_.capacity(), sizeof(nodes_[0])) ||
      !charge(edges_.capacity(), sizeof(edges_[0])) ||
      !charge(nodes_.size(), sizeof(NodePage) + 512) ||
      !charge(edges_.size(), sizeof(EdgePage) + 512))
    return {};
  const auto index = index_.OwnedCapacityBound(limit - total);
  return index && charge(*index, 1) ? std::optional<size_t>(total)
                                    : std::nullopt;
}

std::optional<size_t> GraphPages::ConstructionCapacityBound(size_t nodes,
                                                            size_t edges,
                                                            size_t limit) {
  if (!nodes || nodes > UINT32_MAX || edges > UINT32_MAX)
    return {};
  size_t total = 0;
  auto charge = [&](size_t count, size_t unit) {
    if (unit && count > (limit - total) / unit)
      return false;
    total += count * unit;
    return true;
  };
  const size_t node_pages = 1 + (nodes - 1) / kPageNodes;
  const size_t edge_pages = edges ? 1 + (edges - 1) / kPageEdges : 0;
  const size_t index_leaves =
      1 + (nodes - 1) / Sequence<IndexEntry, kLogicalBytesLimit>::kLeafItems;
  // Reserve both builder and frozen vector capacities and the temporary index.
  if (!charge(1, sizeof(GraphPages) + 4096) ||
      !charge(node_pages, sizeof(NodePage) + 512 + 8 * sizeof(void*)) ||
      !charge(edge_pages, sizeof(EdgePage) + 512 + 8 * sizeof(void*)) ||
      !charge(nodes, 4 * sizeof(IndexEntry)) || !charge(index_leaves, 4096))
    return {};
  return total;
}

std::optional<size_t> GraphPages::AdmissionBytes(size_t nodes,
                                                 size_t edges,
                                                 size_t atom_bytes) {
  if (!nodes || nodes > UINT32_MAX || edges > UINT32_MAX ||
      atom_bytes > kLogicalBytesLimit)
    return {};
  size_t remaining = kLogicalBytesLimit - atom_bytes;
  auto charge = [&](size_t count, size_t size) {
    if (count > remaining / size)
      return false;
    remaining -= count * size;
    return true;
  };
  const size_t node_pages = (nodes + kPageNodes - 1) / kPageNodes;
  const size_t edge_pages = (edges + kPageEdges - 1) / kPageEdges;
  if (!charge(node_pages, sizeof(NodePage) + 64) ||
      !charge(edge_pages, sizeof(EdgePage) + 64) ||
      !charge(nodes, sizeof(IndexEntry) + 16))
    return {};
  return kLogicalBytesLimit - remaining;
}

std::pmr::string GraphPages::EncodeNodePage(
    size_t page,
    std::pmr::memory_resource* resource) const {
  if (page >= nodes_.size())
    return {};
  const size_t first = page * kPageNodes;
  const size_t count = std::min(kPageNodes, node_count_ - first);
  bool has_canonical_scope = false;
  for (size_t i = 0; i < count; ++i)
    has_canonical_scope |=
        static_cast<bool>(nodes_[page]->items[i].canonical_scope);
  std::pmr::string bytes(has_canonical_scope ? "CGN2" : "CGN1", resource);
  bytes.reserve(8 + count * 25 * sizeof(uint32_t));
  Append32(static_cast<uint32_t>(count), &bytes);
  for (size_t i = 0; i < count; ++i) {
    const auto& node = nodes_[page]->items[i];
    for (auto name : node.names)
      Append32(name.index, &bytes);
    for (uint32_t value : {node.file.index, node.rule_file.index, node.line,
                           node.rule_line, node.flags, node.scope.index})
      Append32(value, &bytes);
    if (has_canonical_scope)
      Append32(node.canonical_scope.index, &bytes);
    Append32(node.rule.index, &bytes);
    Append32(node.shape.index, &bytes);
    for (auto list : node.lists)
      Append32(list.index, &bytes);
    for (auto value : node.metadata)
      Append32(value.index, &bytes);
    for (uint32_t value : {node.preparation.index, node.emission.index,
                           node.edge_begin, node.edge_count})
      Append32(value, &bytes);
  }
  return bytes;
}

std::pmr::string GraphPages::EncodeEdgePage(
    size_t page,
    std::pmr::memory_resource* resource) const {
  if (page >= edges_.size())
    return {};
  const size_t first = page * kPageEdges;
  const size_t count = std::min(kPageEdges, edge_count_ - first);
  std::pmr::string bytes("CGE2", resource);
  bytes.reserve(8 + count * 5 * sizeof(uint32_t));
  Append32(static_cast<uint32_t>(count), &bytes);
  for (size_t i = 0; i < count; ++i) {
    const auto& edge = edges_[page]->items[i];
    Append32(edge.spelling.index, &bytes);
    Append32(edge.target, &bytes);
    Append32(edge.kind, &bytes);
    Append32(edge.boundary ? 1 : 0, &bytes);
    Append32(edge.contract.index, &bytes);
  }
  return bytes;
}

std::optional<GraphRef> GraphPages::Find(const AtomTable* owner,
                                         NameId name) const {
  if (owner != atoms_.get() || !atoms_->Contains(name))
    return {};
  size_t first = 0, last = index_.size();
  while (first < last) {
    const size_t middle = first + (last - first) / 2;
    if (index_.Get(middle)->name.index < name.index)
      first = middle + 1;
    else
      last = middle;
  }
  const auto* found = index_.Get(first);
  if (!found || found->name != name)
    return {};
  return GraphRef{generation_,
                  static_cast<uint32_t>(found->ordinal / kPageNodes),
                  static_cast<uint32_t>(found->ordinal % kPageNodes)};
}

GraphPages::Builder::Builder(std::shared_ptr<const AtomTable> atoms,
                             uint32_t boundary_count,
                             std::shared_ptr<void> capacity_owner,
                             CapacityCheck capacity_check)
    : atoms_(std::move(atoms)),
      capacity_owner_(std::move(capacity_owner)),
      capacity_check_(capacity_check),
      boundary_count_(boundary_count) {
  if (!atoms_ || atoms_->payload_bytes() > kLogicalBytesLimit)
    failed_ = true;
  else
    bytes_ = atoms_->payload_bytes();
}

bool GraphPages::Builder::AddNode(const GraphNode& node) {
  if (failed_ || node_count_ == std::numeric_limits<uint32_t>::max()) {
    failed_ = true;
    return false;
  }
  if ((node.line > INT32_MAX && node.line != UINT32_MAX) ||
      (node.rule_line > INT32_MAX && node.rule_line != UINT32_MAX) ||
      node.flags >= (1u << 14) || !atoms_->Contains(node.names[0]) ||
      !atoms_->Contains(node.names[1]) || !atoms_->Contains(node.scope) ||
      !atoms_->Contains(node.shape) ||
      (node.canonical_scope && !atoms_->Contains(node.canonical_scope)) ||
      (node.names[2] && !atoms_->Contains(node.names[2])) ||
      (node.names[3] && !atoms_->Contains(node.names[3])) ||
      (node.file && !atoms_->Contains(node.file)) ||
      (node.rule_file && !atoms_->Contains(node.rule_file)) ||
      (node.rule && !atoms_->Contains(node.rule)) ||
      (node.preparation && !atoms_->Contains(node.preparation)) ||
      (node.emission && !atoms_->Contains(node.emission))) {
    failed_ = true;
    return false;
  }
  for (InputListId list : node.lists)
    if (list && !atoms_->Contains(list)) {
      failed_ = true;
      return false;
    }
  for (ExprId metadata : node.metadata)
    if (metadata && !atoms_->Contains(metadata)) {
      failed_ = true;
      return false;
    }
  // Charge the index entry as well as a conservative allowance for each page
  // pointer and allocation header before allocating any page.
  const size_t page = node_count_ % kPageNodes == 0 ? sizeof(NodePage) + 64 : 0;
  if (page > kLogicalBytesLimit - bytes_ ||
      sizeof(IndexEntry) + 16 > kLogicalBytesLimit - bytes_ - page) {
    failed_ = true;
    return false;
  }
  if (page)
    nodes_.push_back(std::make_shared<NodePage>());
  bytes_ += page + sizeof(IndexEntry) + 16;
  nodes_.back()->items[node_count_++ % kPageNodes] = node;
  return true;
}

bool GraphPages::Builder::AddEdge(const GraphEdge& edge) {
  if (failed_ || edge_count_ == std::numeric_limits<uint32_t>::max()) {
    failed_ = true;
    return false;
  }
  if (!atoms_->Contains(edge.spelling) || edge.kind > 2 ||
      (edge.contract && !atoms_->Contains(edge.contract))) {
    failed_ = true;
    return false;
  }
  const size_t page = edge_count_ % kPageEdges == 0 ? sizeof(EdgePage) + 64 : 0;
  if (page > kLogicalBytesLimit - bytes_) {
    failed_ = true;
    return false;
  }
  if (page)
    edges_.push_back(std::make_shared<EdgePage>());
  bytes_ += page;
  edges_.back()->items[edge_count_++ % kPageEdges] = edge;
  return true;
}

bool GraphPages::Builder::AddNodePage(std::string_view bytes, size_t expected) {
  uint32_t count = 0;
  const bool has_canonical_scope = bytes.substr(0, 4) == "CGN2";
  if (failed_ || node_count_ % kPageNodes ||
      (!has_canonical_scope && bytes.substr(0, 4) != "CGN1")) {
    failed_ = true;
    return false;
  }
  bytes.remove_prefix(4);
  if (!Take32(&bytes, &count) || !count || count > kPageNodes ||
      (expected && count != expected) ||
      bytes.size() !=
          static_cast<size_t>(count) * (has_canonical_scope ? 25 : 24) * 4) {
    failed_ = true;
    return false;
  }
  for (uint32_t i = 0; i < count; ++i) {
    std::array<uint32_t, 25> fields{};
    const size_t field_count = has_canonical_scope ? 25 : 24;
    for (size_t field = 0; field < field_count; ++field)
      if (!Take32(&bytes, &fields[field])) {
        failed_ = true;
        return false;
      }
    size_t field = 0;
    GraphNode node;
    for (auto& name : node.names)
      name.index = fields[field++];
    node.file.index = fields[field++];
    node.rule_file.index = fields[field++];
    node.line = fields[field++];
    node.rule_line = fields[field++];
    node.flags = fields[field++];
    node.scope.index = fields[field++];
    if (has_canonical_scope)
      node.canonical_scope.index = fields[field++];
    node.rule.index = fields[field++];
    node.shape.index = fields[field++];
    for (auto& list : node.lists)
      list.index = fields[field++];
    for (auto& metadata : node.metadata)
      metadata.index = fields[field++];
    node.preparation.index = fields[field++];
    node.emission.index = fields[field++];
    node.edge_begin = fields[field++];
    node.edge_count = fields[field++];
    if (!AddNode(node))
      return false;
  }
  return true;
}

bool GraphPages::Builder::AddEdgePage(std::string_view bytes, size_t expected) {
  uint32_t count = 0;
  const bool has_contract = bytes.substr(0, 4) == "CGE2";
  if (failed_ || edge_count_ % kPageEdges ||
      (!has_contract && bytes.substr(0, 4) != "CGE1")) {
    failed_ = true;
    return false;
  }
  bytes.remove_prefix(4);
  if (!Take32(&bytes, &count) || !count || count > kPageEdges ||
      (expected && count != expected) ||
      bytes.size() != static_cast<size_t>(count) * (has_contract ? 5 : 4) * 4) {
    failed_ = true;
    return false;
  }
  for (uint32_t i = 0; i < count; ++i) {
    uint32_t name, target, kind, boundary, contract = 0;
    if (!Take32(&bytes, &name) || !Take32(&bytes, &target) ||
        !Take32(&bytes, &kind) || !Take32(&bytes, &boundary) || kind > 2 ||
        boundary > 1 || (has_contract && !Take32(&bytes, &contract)) ||
        !AddEdge({NameId{name}, target, static_cast<uint8_t>(kind),
                  boundary != 0, ExprId{contract}})) {
      failed_ = true;
      return false;
    }
  }
  return true;
}

std::shared_ptr<const GraphPages> GraphPages::Builder::Freeze(
    std::pmr::memory_resource* scratch) {
  if (failed_ || !atoms_ || !node_count_ || !scratch)
    return {};
  auto result = std::make_shared<GraphPages>();
  uint64_t generation = next_generation.load();
  while (generation != std::numeric_limits<uint64_t>::max() &&
         !next_generation.compare_exchange_weak(generation, generation + 1)) {
  }
  if (generation == std::numeric_limits<uint64_t>::max()) {
    failed_ = true;
    return {};
  }
  result->generation_ = generation;
  result->atoms_ = atoms_;
  result->node_count_ = node_count_;
  result->edge_count_ = edge_count_;
  result->boundary_count_ = boundary_count_;
  result->estimated_bytes_ = bytes_;
  std::pmr::vector<IndexEntry> index(scratch);
  index.reserve(node_count_);
  for (size_t i = 0; i < node_count_; ++i) {
    const GraphNode& node = nodes_[i / kPageNodes]->items[i % kPageNodes];
    if (node.edge_begin > edge_count_ ||
        node.edge_count > edge_count_ - node.edge_begin) {
      failed_ = true;
      return {};
    }
    index.push_back({node.names[0], static_cast<uint32_t>(i)});
  }
  for (size_t i = 0; i < edge_count_; ++i) {
    const GraphEdge& edge = edges_[i / kPageEdges]->items[i % kPageEdges];
    if (edge.target >= (edge.boundary ? boundary_count_ : node_count_)) {
      failed_ = true;
      return {};
    }
  }
  std::sort(index.begin(), index.end(),
            [](const IndexEntry& a, const IndexEntry& b) {
              return a.name.index < b.name.index;
            });
  for (size_t i = 1; i < index.size(); ++i)
    if (index[i - 1].name == index[i].name) {
      failed_ = true;
      return {};
    }
  Sequence<IndexEntry, kLogicalBytesLimit>::Builder index_pages;
  for (const auto& entry : index)
    if (!index_pages.Append(entry)) {
      failed_ = true;
      return {};
    }
  result->index_ = std::move(index_pages).Freeze();
  for (auto& page : nodes_)
    result->nodes_.push_back(std::move(page));
  for (auto& page : edges_)
    result->edges_.push_back(std::move(page));
  std::vector<std::shared_ptr<NodePage>>().swap(nodes_);
  std::vector<std::shared_ptr<EdgePage>>().swap(edges_);
  result->capacity_owner_ = std::move(capacity_owner_);
  result->capacity_check_ = capacity_check_;
  failed_ = true;
  return result;
}

NodeView::NodeView(SnapshotHandle snapshot) : snapshot_(std::move(snapshot)) {}

bool NodeView::valid() const {
  return live_ || graph() ||
         (snapshot_.owner && snapshot_.ordinal < snapshot_.owner->node_count());
}

std::string_view NodeView::name(size_t index) const {
  if (index >= 4)
    return {};
  if (live_) {
    const Symbol names[] = {live_->output, live_->lexical_output,
                            live_->vpath_provider, live_->output_pattern};
    return names[index].IsValid() ? std::string_view(names[index].str())
                                  : std::string_view();
  }
  if (snapshot_.owner && snapshot_.ordinal < snapshot_.owner->node_count())
    return snapshot_.owner->atoms()->Get(
        NameId{snapshot_.owner->NodeField(snapshot_.ordinal, index)});
  const auto* node = graph();
  return node && node->names[index]
             ? graph_.owner->atoms()->Get(node->names[index])
             : std::string_view();
}

uint32_t NodeView::flags() const {
  if (snapshot_.owner && snapshot_.ordinal < snapshot_.owner->node_count())
    return snapshot_.owner->NodeField(snapshot_.ordinal, 8);
  if (!live_) {
    const auto* node = graph();
    return node ? node->flags : 0;
  }
  uint32_t result = 0;
  unsigned bit = 0;
  for (bool value :
       {live_->has_rule, live_->is_default_target, live_->is_notparallel,
        live_->is_phony, live_->is_restat, live_->low_resolution,
        live_->delete_on_error, live_->precious, live_->intermediate,
        live_->oneshell, live_->ignore_errors, live_->silent,
        live_->export_all_variables, live_->rule_vars != nullptr}) {
    if (value)
      result |= uint32_t{1} << bit;
    ++bit;
  }
  return result;
}
std::string_view NodeView::location_file(bool rule) const {
  if (live_) {
    const auto& location = rule ? live_->rule_loc : live_->loc;
    return location.filename ? std::string_view(location.filename)
                             : std::string_view();
  }
  if (snapshot_.owner && snapshot_.ordinal < snapshot_.owner->node_count())
    return snapshot_.owner->atoms()->Get(
        NameId{snapshot_.owner->NodeField(snapshot_.ordinal, rule ? 5 : 4)});
  const auto* node = graph();
  if (!node)
    return {};
  const NameId file = rule ? node->rule_file : node->file;
  return file ? graph_.owner->atoms()->Get(file) : std::string_view();
}

uint32_t NodeView::location_line(bool rule) const {
  if (live_)
    return static_cast<uint32_t>(rule ? live_->rule_loc.lineno
                                      : live_->loc.lineno);
  if (snapshot_.owner && snapshot_.ordinal < snapshot_.owner->node_count())
    return snapshot_.owner->NodeField(snapshot_.ordinal, rule ? 7 : 6);
  const auto* node = graph();
  return node ? (rule ? node->rule_line : node->line) : 0;
}

bool NodeView::VisitInputs(
    size_t list,
    const std::function<bool(std::string_view)>& visit) const {
  if (!visit || list >= 5)
    return false;
  if (live_) {
    const std::vector<Symbol>* lists[] = {
        &live_->implicit_outputs, &live_->implicit_inputs,
        &live_->actual_inputs, &live_->actual_order_only_inputs,
        &live_->actual_validations};
    for (Symbol value : *lists[list])
      if (!value.IsValid() || !visit(value.str()))
        return false;
    return true;
  }
  std::string_view encoded;
  if (snapshot_.owner && snapshot_.ordinal < snapshot_.owner->node_count()) {
    InputListId id{snapshot_.owner->NodeField(snapshot_.ordinal, 13 + list)};
    if (!id)
      return false;
    encoded = snapshot_.owner->atoms()->Get(id);
  } else {
    const auto* node = graph();
    if (!node || !node->lists[list])
      return false;
    encoded = graph_.owner->atoms()->Get(node->lists[list]);
  }
  std::string_view values;
  if (!ConsumeGraphStringView(&encoded, &values) || !encoded.empty())
    return false;
  // Validate the complete framing before invoking any consumer callback.
  std::string_view checked = values;
  size_t count = 0;
  while (!checked.empty()) {
    std::string_view value;
    if (++count > 200000 || !ConsumeGraphStringView(&checked, &value))
      return false;
  }
  while (!values.empty()) {
    std::string_view value;
    if (!ConsumeGraphStringView(&values, &value) || !visit(value))
      return false;
  }
  return true;
}

bool NodeView::VisitEdges(
    const std::function<bool(const NodeEdgeView&)>& visit) const {
  if (!visit)
    return false;
  if (live_) {
    const std::vector<NamedDepNode>* groups[] = {
        &live_->deps, &live_->order_onlys, &live_->validations};
    for (uint8_t kind = 0; kind < 3; ++kind)
      for (const auto& edge : *groups[kind]) {
        if (!edge.first.IsValid() || !edge.second ||
            !visit({edge.first.str(), kind, false, 0, {}, edge.second, {}, {}}))
          return false;
      }
    return true;
  }
  if (snapshot_.owner && snapshot_.ordinal < snapshot_.owner->node_count()) {
    const uint32_t begin = snapshot_.owner->NodeField(snapshot_.ordinal, 23);
    const uint32_t count = snapshot_.owner->NodeField(snapshot_.ordinal, 24);
    for (uint32_t i = 0; i < count; ++i) {
      const uint32_t edge = begin + i;
      NodeEdgeView view;
      view.spelling = snapshot_.owner->atoms()->Get(
          NameId{snapshot_.owner->EdgeField(edge, 0)});
      view.kind = static_cast<uint8_t>(snapshot_.owner->EdgeField(edge, 2));
      view.boundary = snapshot_.owner->EdgeField(edge, 3) != 0;
      view.contract = ExprId{snapshot_.owner->EdgeField(edge, 4)};
      const uint32_t target = snapshot_.owner->EdgeField(edge, 1);
      if (view.boundary)
        view.boundary_slot = target;
      else
        view.snapshot_target = {snapshot_.owner, target};
      if (!visit(view))
        return false;
    }
    return true;
  }
  const auto* node = graph();
  if (!node)
    return false;
  for (size_t i = 0; i < node->edge_count; ++i) {
    const auto* edge =
        graph_.owner->Edge(static_cast<size_t>(node->edge_begin) + i);
    if (!edge)
      return false;
    NodeEdgeView view;
    view.spelling = graph_.owner->atoms()->Get(edge->spelling);
    view.kind = edge->kind;
    view.boundary = edge->boundary;
    view.contract = edge->contract;
    if (edge->boundary) {
      view.boundary_slot = edge->target;
    } else {
      const auto ref = graph_.owner->RefAt(edge->target);
      if (!ref)
        return false;
      view.graph_target = {graph_.owner, *ref};
    }
    if (!visit(view))
      return false;
  }
  return true;
}
}  // namespace capsule_arena
