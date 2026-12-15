// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include "capsule_graph.h"
#include "capsule_component_snapshot.h"

#include <unistd.h>
#include <cassert>
#include <string>
#include <vector>

#include "dep.h"
#include "generation.h"
#include "graph_capsule.h"
#include "graph_optimization.h"
#include "observation.h"
#include "resolved_graph.h"
#include "session.h"

int main() {
  using namespace capsule_arena;
  BuildSession session;
  {
    auto accepted = std::make_shared<ComponentSnapshot::Budget>(1024 * 1024);
    auto ticket = accepted->Reserve(4096);
    assert(ticket && ticket->bytes() == 4096);
    auto mapped = MappedReservationMemoryResource::Create(ticket);
    AtomTable::Builder builder(nullptr, 1024 * 1024, nullptr, ticket, mapped);
    const auto name = builder.Intern<NameId>("mapped-owner");
    assert(name);
    auto owner = builder.Freeze(1);
    assert(owner && owner->Get(name) == "mapped-owner");
    assert(owner->MappedCapacityInBudget(accepted.get()));
    AtomTable::Builder untracked;
    assert(untracked.Intern<NameId>("untracked-owner"));
    const auto untracked_owner = untracked.Freeze(1);
    assert(untracked_owner &&
           !untracked_owner->MappedCapacityInBudget(accepted.get()));
    auto wrong_budget = std::make_shared<ComponentSnapshot::Budget>(4096);
    assert(!owner->MappedCapacityInBudget(wrong_budget.get()));
    std::shared_ptr<const AtomTable> descendant;
    {
      auto child_ticket = accepted->Reserve(4096);
      assert(child_ticket && child_ticket->bytes() == 4096);
      auto child_resource =
          MappedReservationMemoryResource::Create(child_ticket);
      AtomTable::Builder child(owner, 1024 * 1024, nullptr, child_ticket,
                               child_resource);
      assert(child.Intern<NameId>("mapped-child"));
      descendant = child.Freeze(2);
      assert(descendant && descendant->Extends(*owner));
      assert(descendant->MappedCapacityInBudget(accepted.get()));
    }
    auto alias = owner;
    std::weak_ptr<const AtomTable> weak_owner = owner;
    owner.reset();
    mapped.reset();
    ticket.reset();
    assert(accepted->retained_bytes());
    assert(alias->Get(name) == "mapped-owner");
    alias.reset();
    assert(descendant->Get(name) == "mapped-owner");
    assert(accepted->retained_bytes());
    descendant.reset();
    assert(weak_owner.expired() && accepted->retained_bytes());
    weak_owner.reset();
    assert(!accepted->retained_bytes());
  }
  {
    auto draft = GenerationDraftBudget();
    const size_t before = draft->retained_bytes();
    auto charge = draft->Reserve(4096);
    assert(charge && charge->bytes() == 4096);
    PagedRootIndex roots;
    roots.reserve(1);
    roots.emplace_back(NameId{1}, 0);
    graph_capsule::Store store(
        "", "", "", std::make_shared<resolved_graph::ContextTable>(),
        graph_capsule::Store::kLimit - 16 * 1024 * 1024, false);
    store.StagePagedGraph({}, {}, std::move(roots), charge);
    charge.reset();
    assert(draft->retained_bytes() == before + 4096);
    store.StagePagedGraph({});
    assert(draft->retained_bytes() == before);
  }
  auto budget = std::make_shared<ComponentSnapshot::Budget>(100);
  auto first_reservation = budget->Reserve(80);
  auto partial_reservation = budget->Reserve(30);
  assert(first_reservation && first_reservation->bytes() == 80 &&
         partial_reservation && partial_reservation->bytes() == 20 &&
         budget->retained_bytes() == 100);
  assert(first_reservation->Reduce(40) && budget->retained_bytes() == 60 &&
         !first_reservation->Reduce(41));
  assert(!first_reservation->Grow(41) && first_reservation->Grow(10));
  assert(first_reservation->Reduce(40));
  auto alias = first_reservation;
  first_reservation.reset();
  assert(budget->retained_bytes() == 60);
  alias.reset();
  assert(budget->retained_bytes() == 20);
  partial_reservation.reset();
  assert(!budget->retained_bytes());
  graph_capsule::Record packet;
  packet.key = "packet";
  graph_capsule::Producer producer;
  producer.names[0] = producer.names[1] = "target";
  producer.flags = std::string(14, '0');
  producer.scope = "scope";
  producer.key = "key";
  producer.line = producer.rule_line = "-1";
  producer.output_kind = "regular";
  producer.result_identity = "result";
  producer.leaf = true;
  producer.facts = {"A", "C", "B"};
  packet.producers.push_back(producer);
  packet.ordered_facts = {"A", "C", "B"};
  packet.ordered_facts_complete = true;
  graph_capsule::Record decoded;
  assert(graph_capsule::Record::Decode(packet.Encode(), &decoded));
  assert(decoded.ordered_facts_complete &&
         decoded.ordered_facts == packet.ordered_facts);
  packet.ordered_facts = {"A", "B", "B"};
  assert(!graph_capsule::Record::Decode(packet.Encode(), &decoded));
  packet.ordered_facts_complete = false;
  assert(graph_capsule::Record::Decode(packet.Encode(), &decoded));
  assert(!decoded.ordered_facts_complete);
  char cache_path[] = "/tmp/omktr-cache-limit-XXXXXX";
  const int fd = mkstemp(cache_path);
  assert(fd >= 0);
  close(fd);
  assert(WriteGraphCache(cache_path, std::string(128, 'x')));
  std::string cache_payload;
  assert(!ReadGraphCache(cache_path, &cache_payload, nullptr, nullptr, 127));
  assert(ReadGraphCache(cache_path, &cache_payload, nullptr, nullptr, 128));
  assert(cache_payload == std::string(128, 'x'));
  assert(unlink(cache_path) == 0);
  AtomTable::Builder atoms;
  const ScopeId scope = atoms.Intern<ScopeId>("scope");
  const ScopeId canonical_scope = atoms.Intern<ScopeId>("canonical scope");
  const InputListId shape = atoms.Intern<InputListId>("shape");
  const PreparedTemplateId preparation =
      atoms.Intern<PreparedTemplateId>("prepared bytes");
  const ExprId emission = atoms.Intern<ExprId>("emission bytes");
  std::string list_values, encoded_list;
  AppendGraphString("first", &list_values);
  AppendGraphString("first", &list_values);
  AppendGraphString("second", &list_values);
  AppendGraphString(list_values, &encoded_list);
  const InputListId inputs = atoms.Intern<InputListId>(encoded_list);
  std::string malformed_values, malformed_list;
  AppendGraphString("first", &malformed_values);
  malformed_values += 'x';
  AppendGraphString(malformed_values, &malformed_list);
  const InputListId bad_inputs = atoms.Intern<InputListId>(malformed_list);
  auto singleton_list = [&](std::string_view value) {
    std::string list, wrapped;
    if (!value.empty())
      AppendGraphString(value, &list);
    AppendGraphString(list, &wrapped);
    return atoms.Intern<InputListId>(wrapped);
  };
  std::vector<NameId> names;
  for (size_t i = 0; i < 100000; ++i)
    names.push_back(atoms.Intern<NameId>("target" + std::to_string(i)));
  const InputListId empty_list = singleton_list("");
  const InputListId action_list = singleton_list("target1");
  const InputListId source_list = singleton_list("target2");
  const auto owner = atoms.Freeze(1);
  assert(owner);
  // A validly re-encoded graph in the same atom namespace must not redirect
  // an action to a different source than its current declaration.
  GraphPages::Builder name_builder(owner);
  GraphNode root_name, action_name, source_name;
  for (GraphNode* node : {&root_name, &action_name, &source_name}) {
    node->scope = scope;
    node->shape = shape;
    node->lists.fill(empty_list);
  }
  root_name.names[0] = root_name.names[1] = names[0];
  root_name.edge_count = 1;
  root_name.lists[2] = action_list;
  action_name.names[0] = action_name.names[1] = names[1];
  action_name.edge_begin = 1;
  action_name.edge_count = 1;
  action_name.lists[2] = source_list;
  source_name.names[0] = source_name.names[1] = names[2];
  {
    auto scratch_budget =
        std::make_shared<ComponentSnapshot::Budget>(256 * 1024);
    auto scratch_charge = scratch_budget->Reserve(4096);
    assert(scratch_charge && scratch_charge->bytes() == 4096);
    auto scratch = MappedReservationMemoryResource::Create(scratch_charge);
    GraphPages::Builder batched(owner);
    assert(batched.AddNode(root_name));
    assert(batched.AddNode(action_name));
    assert(batched.AddNode(source_name));
    assert(batched.AddEdge({names[1], 1, 0, false, {}}));
    assert(batched.AddEdge({names[2], 2, 0, false, {}}));
    auto graph = batched.Freeze(scratch.get());
    assert(graph && scratch->peak_requested_bytes() > 0);
    scratch.reset();
    scratch_charge.reset();
    assert(!scratch_budget->retained_bytes());
  }
  const auto construction_one =
      GraphPages::ConstructionCapacityBound(2, 1, 16 * 1024 * 1024);
  assert(construction_one);
  auto graph_budget =
      std::make_shared<ComponentSnapshot::Budget>(*construction_one);
  {
    auto graph_charge = graph_budget->Reserve(*construction_one);
    assert(graph_charge && graph_charge->bytes() == *construction_one);
    assert(graph_charge->SealAgainstTransfer());
    auto in_budget = [](const void* pointer, const void* budget_identity) {
      return static_cast<const ComponentSnapshot::Reservation*>(pointer)
          ->IsSealedForBudget(budget_identity);
    };
    GraphPages::Builder charged(owner, 0, graph_charge, in_budget);
    GraphNode charged_root = root_name;
    charged_root.lists[2] = source_list;
    assert(charged.AddNode(charged_root));
    assert(charged.AddNode(source_name));
    assert(charged.AddEdge({names[2], 1, 0, false, {}}));
    auto charged_graph = charged.Freeze();
    assert(charged_graph && charged_graph->HasCapacityOwner() &&
           charged_graph->CapacityOwnerInBudget(graph_budget.get()) &&
           !charged_graph->CapacityOwnerInBudget(budget.get()) &&
           charged.RetainedPageStorageBytes() == 0);
    const auto actual = charged_graph->OwnedCapacityBound(*construction_one);
    assert(actual && graph_charge->Reduce(*actual));
    graph_charge.reset();
    auto alias = charged_graph;
    charged_graph.reset();
    assert(graph_budget->retained_bytes() == *actual);
    auto partial = graph_budget->Reserve(*construction_one);
    assert(!partial || partial->bytes() < *construction_one);
    partial.reset();
    alias.reset();
    assert(!graph_budget->retained_bytes());
  }
  {
    auto graph_charge = graph_budget->Reserve(*construction_one);
    assert(graph_charge && graph_charge->bytes() == *construction_one);
    GraphPages::Builder rejected(owner, 0, graph_charge);
    graph_charge.reset();
    assert(rejected.AddNode(root_name));
    assert(!rejected.Freeze() && graph_budget->retained_bytes());
  }
  assert(!graph_budget->retained_bytes());
  assert(name_builder.AddNode(root_name));
  assert(name_builder.AddNode(action_name));
  assert(name_builder.AddNode(source_name));
  assert(name_builder.AddEdge({names[1], 1, 0, false, {}}));
  assert(name_builder.AddEdge({names[2], 2, 0, false, {}}));
  auto named_graph = name_builder.Freeze();
  assert(named_graph);
  GraphPages::Builder named_reopen(owner);
  assert(named_reopen.AddNodePage(named_graph->EncodeNodePage(0)));
  assert(named_reopen.AddEdgePage(named_graph->EncodeEdgePage(0)));
  auto reopened_names = named_reopen.Freeze();
  assert(reopened_names);
  GraphHandle named_action{reopened_names, *reopened_names->RefAt(1)};
  GraphHandle named_source{reopened_names, *reopened_names->RefAt(2)};
  assert(AggregateDeclaredNamesMatch(named_action, named_source, "target1",
                                     "target2"));
  assert(!AggregateDeclaredNamesMatch(named_action, named_source, "target1",
                                      "target3"));
  assert(!AggregateDeclaredNamesMatch(named_action, named_source, "target3",
                                      "target2"));
  const auto intern = [](const char* name) {
    return ObservationRecord{ObservationKind::Intern, {name}};
  };
  const auto exists = [](const char* name, bool present = true) {
    return ObservationRecord{ObservationKind::Exists,
                             {name, "context", present ? "1" : "0", "0"}};
  };
  const std::vector<ObservationRecord> complete_trace = {
      intern(""),
      exists("all"),
      exists("output"),
      intern("source.o"),
      intern("source.c"),
      exists("source.c", false),
      exists("source.c", false),
      exists("source"),
      intern("source"),
      intern("output")};
  assert(AggregateTraceShape(complete_trace, "all", "output", {"source"}));
  for (size_t i = 0; i < complete_trace.size(); ++i) {
    auto truncated = complete_trace;
    truncated.erase(truncated.begin() + i);
    assert(!AggregateTraceShape(truncated, "all", "output", {"source"}));
  }
  auto replaced = complete_trace;
  replaced[7] = exists("other");
  assert(!AggregateTraceShape(replaced, "all", "output", {"source"}));
  replaced = complete_trace;
  replaced[5] = exists("source.c");
  assert(!AggregateTraceShape(replaced, "all", "output", {"source"}));
  std::swap(replaced[0], replaced[1]);
  assert(!AggregateTraceShape(replaced, "all", "output", {"source"}));
  auto two_sources = complete_trace;
  two_sources.pop_back();
  for (const auto& event :
       {intern("second.o"), intern("second.c"), exists("second.c", false),
        exists("second.c", false), exists("second"), intern("second"),
        intern("output")})
    two_sources.push_back(event);
  const std::vector<std::string_view> ordered_sources{"source", "second"};
  assert(AggregateTraceShape(two_sources, "all", "output", ordered_sources));
  for (size_t i = 0; i < two_sources.size(); ++i) {
    auto missing = two_sources;
    missing.erase(missing.begin() + i);
    assert(!AggregateTraceShape(missing, "all", "output", ordered_sources));
  }
  const std::vector<std::string_view> reordered_sources{"second", "source"};
  assert(!AggregateTraceShape(two_sources, "all", "output", reordered_sources));
  GraphPages::Builder builder(owner);
  for (NameId name : names) {
    GraphNode node;
    node.names[0] = name;
    node.names[1] = name;
    node.scope = scope;
    node.canonical_scope = canonical_scope;
    node.shape = shape;
    node.preparation = preparation;
    node.emission = emission;
    node.lists[2] = inputs;
    assert(builder.AddNode(node));
  }
  auto graph = builder.Freeze();
  assert(graph && !graph->OwnedCapacityBound(1));
  const auto graph_capacity = graph->OwnedCapacityBound(128 * 1024 * 1024);
  assert(graph_capacity && *graph_capacity > 0 &&
         !graph->OwnedCapacityBound(*graph_capacity - 1));
  const auto construction =
      GraphPages::ConstructionCapacityBound(names.size(), 0, 128 * 1024 * 1024);
  assert(construction && *construction >= *graph_capacity &&
         !GraphPages::ConstructionCapacityBound(names.size(), 0,
                                                *construction - 1));
  const auto with_edges = GraphPages::ConstructionCapacityBound(
      names.size(), names.size(), 128 * 1024 * 1024);
  assert(with_edges && *with_edges > *construction);
  assert(graph && graph->node_count() == names.size());
  PagedRootIndex roots;
  for (size_t i = 0; i < names.size(); ++i)
    roots.emplace_back(names[i], static_cast<uint32_t>(i));
  const auto encoded_roots = EncodePagedRootIndex(*graph, roots);
  assert(!encoded_roots.empty() && encoded_roots.size() < 2 * 1024 * 1024);
  auto decoded_roots =
      DecodePagedRootIndex(encoded_roots, *graph, 2 * 1024 * 1024);
  assert(decoded_roots && decoded_roots->size() == names.size());
  assert(!DecodePagedRootIndex(encoded_roots, *graph, 128));
  auto truncated_roots = encoded_roots;
  truncated_roots.pop_back();
  assert(!DecodePagedRootIndex(truncated_roots, *graph, 2 * 1024 * 1024));
  auto duplicate_roots = roots;
  duplicate_roots[1] = duplicate_roots[0];
  assert(EncodePagedRootIndex(*graph, duplicate_roots).empty());
  auto wrong_root = roots;
  wrong_root[1].second = 0;
  assert(EncodePagedRootIndex(*graph, wrong_root).empty());
  assert(graph->estimated_bytes() <= GraphPages::kLogicalBytesLimit);
  const auto admission = GraphPages::AdmissionBytes(
      graph->node_count(), graph->edge_count(), owner->payload_bytes());
  assert(admission && *admission == graph->estimated_bytes());
  assert(!GraphPages::AdmissionBytes(UINT32_MAX, UINT32_MAX, 0));
  GraphPages::Builder restored(owner);
  for (size_t i = 0; i * GraphPages::kPageNodes < names.size(); ++i)
    assert(restored.AddNodePage(graph->EncodeNodePage(i)));
  auto reopened = restored.Freeze();
  assert(reopened && reopened->node_count() == names.size());
  assert(reopened->Find(owner.get(), names.back()));
  const auto* reopened_node =
      reopened->Node(*reopened->Find(owner.get(), names[0]));
  assert(owner->Get(reopened_node->preparation) == "prepared bytes");
  assert(owner->Get(reopened_node->emission) == "emission bytes");
  assert(reopened_node->canonical_scope == canonical_scope);
  GraphPages::Builder malformed(owner);
  auto truncated = graph->EncodeNodePage(0);
  truncated.pop_back();
  assert(!malformed.AddNodePage(truncated) && !malformed.Freeze());
  for (size_t i : {size_t{0}, size_t{1023}, size_t{1024}, size_t{99999}}) {
    auto ref = graph->Find(owner.get(), names[i]);
    assert(ref && graph->Node(*ref)->names[0] == names[i]);
    GraphRef invalid = *ref;
    ++invalid.generation;
    assert(!graph->Node(invalid));
  }
  assert(!graph->Find(nullptr, names[0]));
  AtomTable::Builder other_atoms;
  other_atoms.Intern<ScopeId>("scope");
  other_atoms.Intern<ScopeId>("canonical scope");
  other_atoms.Intern<InputListId>("shape");
  other_atoms.Intern<PreparedTemplateId>("prepared bytes");
  other_atoms.Intern<ExprId>("emission bytes");
  other_atoms.Intern<InputListId>(encoded_list);
  other_atoms.Intern<InputListId>(malformed_list);
  const NameId other_name = other_atoms.Intern<NameId>("target0");
  auto other_owner = other_atoms.Freeze(2);
  assert(other_name == names[0] && !graph->Find(other_owner.get(), other_name));
  auto ref = *graph->Find(owner.get(), names[0]);
  GraphHandle handle{graph, ref};
  NodeView view(handle);
  assert(view.valid() && view.name(0) == "target0" && view.flags() == 0);
  std::vector<std::string> visited;
  assert(view.VisitInputs(2, [&](std::string_view value) {
    visited.emplace_back(value);
    return true;
  }));
  assert((visited == std::vector<std::string>{"first", "first", "second"}));
  assert(!view.VisitInputs(5, [](std::string_view) { return true; }));
  assert(view.VisitEdges([](const NodeEdgeView&) { return false; }));
  DepNode live(Intern("live"), false, false);
  DepNode child(Intern("first"), false, false);
  live.actual_inputs = {Intern("first"), Intern("first"), Intern("second")};
  live.deps.emplace_back(Intern("first"), &child);
  NodeView live_view(&live);
  visited.clear();
  assert(live_view.VisitInputs(2, [&](std::string_view value) {
    visited.emplace_back(value);
    return true;
  }));
  assert((visited == std::vector<std::string>{"first", "first", "second"}));
  size_t live_edges = 0;
  assert(live_view.VisitEdges([&](const NodeEdgeView& edge) {
    ++live_edges;
    return edge.spelling == "first" && edge.kind == 0 &&
           edge.live_target == &child && !edge.boundary;
  }));
  assert(live_edges == 1);
  GraphPages::Builder malformed_inputs(owner);
  GraphNode malformed_node;
  malformed_node.names[0] = malformed_node.names[1] = names[0];
  malformed_node.scope = scope;
  malformed_node.shape = shape;
  malformed_node.lists[2] = bad_inputs;
  assert(malformed_inputs.AddNode(malformed_node));
  auto malformed_graph = malformed_inputs.Freeze();
  assert(malformed_graph);
  NodeView malformed_view(GraphHandle{
      malformed_graph, *malformed_graph->Find(owner.get(), names[0])});
  size_t callbacks = 0;
  assert(!malformed_view.VisitInputs(2, [&](std::string_view) {
    ++callbacks;
    return true;
  }));
  assert(callbacks == 0);
  graph.reset();
  assert(handle && handle.Get()->names[0] == names[0]);
  GraphPages::Builder duplicate(owner);
  GraphNode node;
  node.names[0] = node.names[1] = names[0];
  node.scope = scope;
  node.shape = shape;
  assert(duplicate.AddNode(node));
  assert(duplicate.AddNode(node));
  assert(!duplicate.Freeze());
  GraphPages::Builder wrong_kind(owner);
  node.preparation = PreparedTemplateId{emission.index};
  assert(!wrong_kind.AddNode(node));
  node.preparation = preparation;
  GraphPages::Builder bad_boundary(owner, 1);
  node.edge_count = 1;
  assert(bad_boundary.AddNode(node));
  assert(bad_boundary.AddEdge({names[0], 1, 0, true, {}}));
  assert(!bad_boundary.Freeze());
  GraphPages::Builder valid_edge(owner, 1);
  node.canonical_scope = canonical_scope;
  assert(valid_edge.AddNode(node));
  assert(valid_edge.AddEdge({names[0], 0, 0, true, emission}));
  auto with_edge = valid_edge.Freeze();
  assert(with_edge && with_edge->Edge(0)->boundary && !with_edge->Edge(1));
  NodeView boundary_view(
      GraphHandle{with_edge, *with_edge->Find(owner.get(), names[0])});
  size_t boundary_edges = 0;
  assert(boundary_view.VisitEdges([&](const NodeEdgeView& edge) {
    ++boundary_edges;
    return edge.boundary && edge.boundary_slot == 0 &&
           edge.contract == emission && edge.spelling == "target0";
  }));
  assert(boundary_edges == 1);
  // Lock the wire field order independently of either page reader.
  const auto wire = [](const char* magic,
                       std::initializer_list<uint32_t> fields) {
    std::string bytes(magic);
    for (uint32_t value : fields)
      for (unsigned shift = 0; shift < 32; shift += 8)
        bytes.push_back(static_cast<char>(value >> shift));
    return bytes;
  };
  assert(std::string_view(with_edge->EncodeEdgePage(0)) ==
         wire("CGE2", {1, names[0].index, 0, 0, 1, emission.index}));
  assert(std::string_view(EncodePagedRootIndex(*with_edge, {{names[0], 0}})) ==
         wire("PRI1", {1, names[0].index, 0}));
  auto old_node_page = with_edge->EncodeNodePage(0);
  assert(std::string_view(old_node_page) == wire("CGN2", {1,
                                                          names[0].index,
                                                          names[0].index,
                                                          0,
                                                          0,
                                                          0,
                                                          0,
                                                          0,
                                                          0,
                                                          0,
                                                          scope.index,
                                                          canonical_scope.index,
                                                          0,
                                                          shape.index,
                                                          0,
                                                          0,
                                                          0,
                                                          0,
                                                          0,
                                                          0,
                                                          0,
                                                          0,
                                                          preparation.index,
                                                          0,
                                                          0,
                                                          1}));
  GraphPages::Builder wrong_count(owner, 1);
  assert(!wrong_count.AddNodePage(old_node_page, 2));
  GraphPages::Builder wrong_edge_count(owner, 1);
  assert(!wrong_edge_count.AddEdgePage(with_edge->EncodeEdgePage(0), 2));
  old_node_page.replace(0, 4, "CGN1");
  old_node_page.erase(48, 4);
  GraphPages::Builder old_format(owner, 1);
  assert(old_format.AddNodePage(old_node_page));
  assert(old_format.AddEdgePage(with_edge->EncodeEdgePage(0)));
  const auto old_graph = old_format.Freeze();
  assert(old_graph && !old_graph->Node(*old_graph->Find(owner.get(), names[0]))
                           ->canonical_scope);
  GraphPages::Builder edge_copy(owner, 1);
  assert(edge_copy.AddNodePage(with_edge->EncodeNodePage(0)));
  assert(edge_copy.AddEdgePage(with_edge->EncodeEdgePage(0)));
  const auto copied_edge = edge_copy.Freeze();
  assert(copied_edge && copied_edge->Edge(0)->contract == emission);
  GraphPages::Builder wrong_edge_kind(owner, 1);
  assert(wrong_edge_kind.AddNode(node));
  assert(!wrong_edge_kind.AddEdge(
      {names[0], 0, 0, true, ExprId{preparation.index}}));
}
