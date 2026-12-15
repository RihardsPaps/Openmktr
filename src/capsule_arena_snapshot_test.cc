// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include "capsule_arena_snapshot.h"
#include "capsule_component_snapshot.h"

#include <unistd.h>
#include <array>
#include <cassert>
#include <cstring>
#include <string>

#include "graph_optimization.h"

class MemorySource : public capsule_arena::ComponentSnapshot::Source {
 public:
  explicit MemorySource(const std::pmr::string* bytes, size_t* reads = nullptr)
      : bytes_(bytes), reads_(reads) {}
  size_t size() const override { return bytes_->size(); }
  bool Read(char* output, size_t length) override {
    if (reads_)
      ++*reads_;
    if (length != bytes_->size())
      return false;
    std::memcpy(output, bytes_->data(), length);
    return true;
  }

 private:
  const std::pmr::string* bytes_;
  size_t* reads_;
};

class OversizedSource : public capsule_arena::ComponentSnapshot::Source {
 public:
  explicit OversizedSource(bool* read) : read_(read) {}
  size_t size() const override { return 1024 * 1024; }
  bool Read(char*, size_t) override {
    *read_ = true;
    return false;
  }

 private:
  bool* read_;
};

int main() {
  using namespace capsule_arena;
  {
    auto mapped_budget =
        std::make_shared<ComponentSnapshot::Budget>(256 * 1024);
    auto ticket = mapped_budget->Reserve(4096);
    assert(ticket && ticket->bytes() == 4096);
    auto mapped = MappedReservationMemoryResource::Create(ticket);
    assert(ticket->IsSealedForBudget(mapped_budget.get()));
    auto other = std::make_shared<ComponentSnapshot::Budget>(256 * 1024);
    assert(!ComponentSnapshot::Reservation::TransferAll(&ticket, 1,
                                                        mapped_budget, other));
    const size_t before_duplicate = mapped_budget->retained_bytes();
    bool duplicate_refused = false;
    try {
      (void)MappedReservationMemoryResource::Create(ticket);
    } catch (const std::bad_alloc&) {
      duplicate_refused = true;
    }
    assert(duplicate_refused &&
           mapped_budget->retained_bytes() == before_duplicate);
    const size_t bootstrap = mapped_budget->retained_bytes();
    assert(bootstrap > 4096);
    void* value = mapped->allocate(17, 64);
    assert(reinterpret_cast<uintptr_t>(value) % 64 == 0);
    const size_t held = mapped_budget->retained_bytes();
    assert(mapped->mapped_bytes() &&
           held == bootstrap + mapped->mapped_bytes());
    bool refused = false;
    try {
      (void)mapped->allocate(256 * 1024, 64);
    } catch (const std::bad_alloc&) {
      refused = true;
    }
    assert(refused && mapped_budget->retained_bytes() == held);
    mapped->deallocate(value, 17, 64);
    assert(mapped_budget->retained_bytes() == held);
    mapped.reset();
    assert(mapped_budget->retained_bytes() == 4096);
    ticket.reset();
    assert(!mapped_budget->retained_bytes());
  }
  {
    auto pool = std::make_shared<ComponentSnapshot::Budget>(128 * 1024);
    auto ticket = pool->Reserve(128 * 1024);
    assert(ticket && ticket->SealAgainstTransfer());
    auto other = std::make_shared<ComponentSnapshot::Budget>(128 * 1024);
    assert(
        !ComponentSnapshot::Reservation::TransferAll(&ticket, 1, pool, other));
    {
      MappedReservationMemoryResource scratch(
          MappedReservationMemoryResource::PreReservedTag{}, ticket,
          pool.get());
      void* value = scratch.allocate(17, 64);
      assert(value && pool->retained_bytes() == 128 * 1024);
      assert(!ticket->Reduce(64 * 1024) && !ticket->Grow(1));
      bool overlap_refused = false;
      try {
        MappedReservationMemoryResource overlap(
            MappedReservationMemoryResource::PreReservedTag{}, ticket,
            pool.get());
      } catch (const std::bad_alloc&) {
        overlap_refused = true;
      }
      assert(overlap_refused);
      bool refused = false;
      try {
        (void)scratch.allocate(128 * 1024, 64);
      } catch (const std::bad_alloc&) {
        refused = true;
      }
      assert(refused && pool->retained_bytes() == 128 * 1024);
      scratch.deallocate(value, 17, 64);
    }
    assert(pool->retained_bytes() == 128 * 1024);
    ticket.reset();
    assert(pool->retained_bytes() == 0);
  }
  AtomTable::Builder builder;
  auto name = builder.Intern<NameId>("target");
  auto scope = builder.Intern<ScopeId>("scope");
  auto shape = builder.Intern<InputListId>("shape");
  auto atoms = builder.Freeze(1);
  {
    auto pool = std::make_shared<ComponentSnapshot::Budget>(256 * 1024);
    auto ticket = pool->Reserve(4096);
    auto mapped = MappedReservationMemoryResource::Create(ticket);
    {
      std::pmr::string encoded(mapped.get());
      assert(atoms->EncodeTo(&encoded));
      assert(std::string_view(encoded) == atoms->Encode());
      assert(mapped->mapped_bytes() > 0);
    }
    mapped.reset();
    ticket.reset();
    assert(pool->retained_bytes() == 0);
  }
  GraphPages::Builder graph_builder(atoms);
  GraphNode node;
  node.names[0] = node.names[1] = name;
  node.scope = scope;
  node.shape = shape;
  assert(graph_builder.AddNode(node));
  auto graph = graph_builder.Freeze();
  constexpr size_t budget = 16 * 1024 * 1024;
  ComponentSnapshot::Bundle single;
  assert(ComponentSnapshot::Build(*graph, budget, &single));
  assert(single.pages.size() == 1);
  auto bytes = single.pages.front();
  auto view = ArenaSnapshot::OpenBound(bytes, atoms, budget);
  assert(view && view->node_count() == 1 &&
         view->NodeField(0, 0) == name.index);
  assert(sysconf(_SC_PAGESIZE) > 0 &&
         view->bytes_owned() >= static_cast<size_t>(sysconf(_SC_PAGESIZE)));
  NodeView direct(SnapshotHandle{view.get(), 0});
  assert(direct.valid() && direct.name(0) == "target" && direct.flags() == 0);
  assert(!ArenaSnapshot::OpenBound(bytes, atoms, bytes.size() - 1));
  auto corrupt = bytes;
  corrupt[8] = 0;
  assert(!ArenaSnapshot::OpenBound(corrupt, atoms, budget));
  corrupt = bytes;
  corrupt[16] = char(255);
  corrupt[17] = char(255);
  corrupt[18] = char(255);
  corrupt[19] = char(255);
  assert(!ArenaSnapshot::OpenBound(corrupt, atoms, budget));
  corrupt = bytes;
  const uint32_t node_offset =
      static_cast<unsigned char>(corrupt[16]) |
      (uint32_t(static_cast<unsigned char>(corrupt[17])) << 8) |
      (uint32_t(static_cast<unsigned char>(corrupt[18])) << 16) |
      (uint32_t(static_cast<unsigned char>(corrupt[19])) << 24);
  corrupt[node_offset] = static_cast<char>(scope.index);
  assert(!ArenaSnapshot::OpenBound(corrupt, atoms, budget));
  corrupt = bytes;
  corrupt.pop_back();
  assert(!ArenaSnapshot::OpenBound(corrupt, atoms, budget));
  bytes.assign(bytes.size(), 'x');
  assert(view->NodeField(0, 0) == name.index);
  AtomTable::Builder other_builder;
  other_builder.Intern<NameId>("foreign");
  auto other = other_builder.Freeze(2);
  assert(!view->CompatibleAtomOwner(*other));
  assert(!ArenaSnapshot::OpenBound(single.pages[0], other, budget));
  GraphPages::Builder cyclic_builder(atoms);
  node.edge_begin = 0;
  node.edge_count = 1;
  assert(cyclic_builder.AddNode(node));
  assert(cyclic_builder.AddEdge(GraphEdge{name, 0, 0, false, {}}));
  auto cyclic = cyclic_builder.Freeze();
  ComponentSnapshot::Bundle rejected;
  assert(cyclic && !ComponentSnapshot::Build(*cyclic, budget, &rejected));
  AtomTable::Builder large_builder;
  large_builder.Intern<NameId>("target");
  large_builder.Intern<ScopeId>("scope");
  large_builder.Intern<InputListId>("shape");
  large_builder.Intern<ExprId>(std::string(9 * 1024 * 1024, 'x'));
  auto large_atoms = large_builder.Freeze(3);
  assert(large_atoms && large_atoms->Encode().empty());
  assert(!ArenaSnapshot::OpenBound(single.pages[0], large_atoms,
                                   single.pages[0].size() + 64));
  AtomTable::Builder inputs_builder;
  const auto from = inputs_builder.Intern<NameId>("from");
  const auto to = inputs_builder.Intern<NameId>("to");
  const auto file = inputs_builder.Intern<NameId>("Makefile");
  const auto input_scope = inputs_builder.Intern<ScopeId>("scope");
  const auto input_shape = inputs_builder.Intern<InputListId>("shape");
  std::string items, list;
  AppendGraphString("input", &items);
  AppendGraphString(items, &list);
  const auto input_list = inputs_builder.Intern<InputListId>(list);
  const auto malformed_list = inputs_builder.Intern<InputListId>("bad list");
  auto input_atoms = inputs_builder.Freeze(4);
  GraphPages::Builder inputs_graph_builder(input_atoms);
  GraphNode source;
  source.names[0] = source.names[1] = from;
  source.file = file;
  source.line = 9;
  source.scope = input_scope;
  source.shape = input_shape;
  source.lists[0] = input_list;
  source.lists[1] = malformed_list;
  source.edge_count = 1;
  GraphNode destination = source;
  destination.names[0] = destination.names[1] = to;
  destination.edge_begin = 1;
  destination.edge_count = 0;
  assert(inputs_graph_builder.AddNode(source));
  assert(inputs_graph_builder.AddNode(destination));
  assert(inputs_graph_builder.AddEdge(GraphEdge{to, 1, 0, false, {}}));
  auto inputs_graph = inputs_graph_builder.Freeze();
  ComponentSnapshot::Bundle input_bundle;
  assert(ComponentSnapshot::Build(*inputs_graph, budget, &input_bundle));
  assert(input_bundle.pages.size() == 1);
  auto input_snapshot =
      ArenaSnapshot::OpenBound(input_bundle.pages[0], input_atoms, budget);
  assert(input_snapshot);
  NodeView input_view(SnapshotHandle{input_snapshot.get(), 0});
  assert(input_view.location_file() == "Makefile" &&
         input_view.location_line() == 9);
  unsigned visits = 0;
  assert(input_view.VisitInputs(0, [&](std::string_view item) {
    ++visits;
    return item == "input";
  }));
  assert(visits == 1);
  assert(!input_view.VisitInputs(1, [&](std::string_view) {
    ++visits;
    return true;
  }));
  assert(visits == 1);
  assert(input_view.VisitEdges([&](const NodeEdgeView& edge) {
    ++visits;
    return edge.spelling == "to" && !edge.boundary &&
           NodeView(edge.snapshot_target).name(0) == "to";
  }));
  assert(visits == 2);

  GraphPages::Builder disconnected(input_atoms);
  assert(disconnected.AddNode(source));
  assert(disconnected.AddNode(destination));
  GraphNode other_node = destination;
  other_node.names[0] = other_node.names[1] = file;
  assert(disconnected.AddNode(other_node));
  assert(disconnected.AddEdge(GraphEdge{to, 1, 0, false, {}}));
  auto disjoint_graph = disconnected.Freeze();
  {
    auto pool = std::make_shared<ComponentSnapshot::Budget>(16 * 1024 * 1024);
    auto ticket = pool->Reserve(4096);
    auto mapped = MappedReservationMemoryResource::Create(ticket);
    const size_t before = pool->retained_bytes();
    auto pressure = pool->Reserve(16 * 1024 * 1024 - before);
    {
      ComponentSnapshot::Bundle refused(mapped);
      assert(pressure &&
             !ComponentSnapshot::Build(*disjoint_graph, 16 * 1024 * 1024,
                                       &refused, {}, false, mapped.get()));
    }
    pressure.reset();
    auto built = std::make_unique<ComponentSnapshot::Bundle>(mapped);
    assert(ComponentSnapshot::Build(*disjoint_graph, 16 * 1024 * 1024,
                                    built.get(), {}, false, mapped.get()));
    assert(built->pages.size() == 2 && mapped->mapped_bytes() > 0);
    mapped.reset();
    ticket.reset();
    assert(pool->retained_bytes() > 0);
    built.reset();
    assert(pool->retained_bytes() == 0);
  }
  ComponentSnapshot::Bundle bundle;
  assert(ComponentSnapshot::Build(*disjoint_graph, 16 * 1024 * 1024, &bundle));
  assert(bundle.pages.size() == 2);
  size_t loads[2] = {};
  size_t index_reads = 0;
  auto index = ComponentSnapshot::OpenIndex(
      bundle.index, input_atoms,
      [&](uint32_t page, size_t) -> std::unique_ptr<ComponentSnapshot::Source> {
        if (page >= bundle.pages.size())
          return {};
        ++loads[page];
        return std::make_unique<MemorySource>(&bundle.pages[page],
                                              &index_reads);
      },
      16 * 1024 * 1024);
  assert(index && index->component_count() == 2);
  assert(index->SourceOrdinal(input_atoms.get(), from) == 0);
  assert(index->SourceOrdinal(input_atoms.get(), file) == 2);
  assert(!index->SourceOrdinal(other.get(), from));
  auto first = index->Open(input_atoms.get(), from, 16 * 1024 * 1024);
  assert(first.page && loads[0] == 1 && loads[1] == 0);
  assert(first.page->SamePhysicalLayout(*input_snapshot));
  assert(first.page->CompatibleAtomOwner(*inputs_graph->atoms()));
  assert(first.page->MatchesBoundWire(bundle.pages[0], *input_atoms));
  assert(!first.page->MatchesBoundWire(bundle.pages[0], *other));
  auto changed_wire = bundle.pages[0];
  changed_wire.back() ^= 1;
  assert(!first.page->MatchesBoundWire(changed_wire, *input_atoms));
  assert(NodeView(SnapshotHandle{first.page.get(), first.ordinal}).name(0) ==
         "from");
  assert(!index->Open(input_atoms.get(), file, 1).page);
  assert(loads[0] == 1 && loads[1] == 1 && index_reads == 1);
  const size_t bounded_bytes =
      index->owned_bytes() + 2 * first.page->bytes_owned() + 1024;
  size_t bounded_reads = 0;
  auto bounded = ComponentSnapshot::OpenIndex(
      bundle.index, input_atoms,
      [&](uint32_t page, size_t) -> std::unique_ptr<ComponentSnapshot::Source> {
        if (page >= bundle.pages.size())
          return {};
        return std::make_unique<MemorySource>(&bundle.pages[page],
                                              &bounded_reads);
      },
      bounded_bytes);
  assert(bounded && bounded->atom_owner() == input_atoms.get());
  auto held = bounded->Open(input_atoms.get(), from, bounded_bytes);
  assert(held.page);
  auto copied = held.page;
  const size_t held_bytes = bounded->retained_bytes();
  assert(held_bytes >= bounded->owned_bytes() + held.page->bytes_owned());
  assert(!bounded->Open(input_atoms.get(), file, bounded_bytes).page);
  assert(bounded_reads == 1);
  held.page.reset();
  assert(bounded->retained_bytes() == held_bytes);
  copied.reset();
  assert(bounded->retained_bytes() == bounded->owned_bytes());
  auto selected = bounded->Open(input_atoms.get(), file, bounded_bytes);
  assert(
      selected.page &&
      NodeView(SnapshotHandle{selected.page.get(), selected.ordinal}).name(0) ==
          "Makefile");
  std::weak_ptr<const ComponentSnapshot> weak_index = bounded;
  bounded.reset();
  assert(!weak_index.expired());
  assert(
      NodeView(SnapshotHandle{selected.page.get(), selected.ordinal}).name(0) ==
      "Makefile");
  selected.page.reset();
  assert(weak_index.expired());
  const size_t shared_limit =
      2 * index->owned_bytes() + 2 * first.page->bytes_owned() + 1024;
  auto shared_budget =
      std::make_shared<ComponentSnapshot::Budget>(shared_limit);
  auto make_index = [&]() {
    auto reservation = shared_budget->Reserve(shared_limit);
    assert(reservation);
    auto shared_index = ComponentSnapshot::OpenIndex(
        bundle.index, input_atoms,
        [&](uint32_t page,
            size_t) -> std::unique_ptr<ComponentSnapshot::Source> {
          if (page >= bundle.pages.size())
            return {};
          return std::make_unique<MemorySource>(&bundle.pages[page]);
        },
        reservation->bytes(), reservation, shared_limit);
    assert(shared_index && reservation->Reduce(shared_index->owned_bytes()));
    return shared_index;
  };
  auto first_index = make_index();
  auto first_shared = first_index->Open(input_atoms.get(), from, shared_limit);
  assert(first_shared.page);
  auto second_index = make_index();
  assert(!second_index->Open(input_atoms.get(), file, shared_limit).page);
  auto shared_copy = first_shared.page;
  first_shared.page.reset();
  assert(!second_index->Open(input_atoms.get(), file, shared_limit).page);
  shared_copy.reset();
  auto second_shared =
      second_index->Open(input_atoms.get(), file, shared_limit);
  assert(second_shared.page);
  {
    constexpr size_t kMultiLimit = 16 * 1024 * 1024;
    auto accepted = std::make_shared<ComponentSnapshot::Budget>(kMultiLimit);
    auto index_charge = accepted->Reserve(kMultiLimit);
    assert(index_charge && index_charge->bytes() == kMultiLimit);
    auto multi = ComponentSnapshot::OpenIndex(
        bundle.index, input_atoms,
        [&](uint32_t page,
            size_t) -> std::unique_ptr<ComponentSnapshot::Source> {
          if (page >= bundle.pages.size())
            return {};
          return std::make_unique<MemorySource>(&bundle.pages[page]);
        },
        kMultiLimit, index_charge, kMultiLimit);
    assert(multi && index_charge->Reduce(multi->owned_bytes()));
    auto a = multi->Open(input_atoms.get(), from, kMultiLimit);
    auto b = multi->Open(input_atoms.get(), file, kMultiLimit);
    assert(a.page && b.page && a.page != b.page);
    std::array<std::shared_ptr<ComponentSnapshot::Reservation>, 2> tickets = {
        a.page_charge.lock(), b.page_charge.lock()};
    assert(tickets[0] && tickets[1]);
    const size_t a_bytes = a.page->bytes_owned();
    const size_t b_bytes = b.page->bytes_owned();
    const size_t before = accepted->retained_bytes();
    auto old = std::make_shared<ComponentSnapshot::Budget>(a_bytes + b_bytes);
    {
      auto sealed = accepted->Reserve(1);
      assert(sealed && !sealed->IsSealedForBudget(accepted.get()));
      assert(sealed->SealAgainstTransfer());
      assert(!sealed->SealAgainstTransfer());
      assert(!sealed->Split(1));
      assert(sealed->IsSealedForBudget(accepted.get()));
      assert(!sealed->IsSealedForBudget(old.get()));
      assert(!ComponentSnapshot::Reservation::TransferAll(&sealed, 1, accepted,
                                                          old));
      const std::array<std::shared_ptr<ComponentSnapshot::Reservation>, 2>
          mixed = {sealed, tickets[1]};
      assert(!ComponentSnapshot::Reservation::TransferAll(
          mixed.data(), mixed.size(), accepted, old));
      assert(accepted->retained_bytes() == before + 1 &&
             old->retained_bytes() == 0);
    }
    assert(accepted->retained_bytes() == before);
    {
      const std::array<std::shared_ptr<ComponentSnapshot::Reservation>, 2>
          duplicate = {tickets[0], tickets[0]};
      assert(!ComponentSnapshot::Reservation::TransferAll(
          duplicate.data(), duplicate.size(), accepted, old));
      assert(accepted->retained_bytes() == before &&
             old->retained_bytes() == 0);
    }
    {
      auto pool = std::make_shared<ComponentSnapshot::Budget>(16);
      auto whole = pool->Reserve(16);
      auto split = whole->Split(6);
      assert(split && whole->bytes() == 10 && split->bytes() == 6);
      assert(pool->retained_bytes() == 16 && !pool->Reserve(1));
      whole.reset();
      assert(pool->retained_bytes() == 6);
      split.reset();
      assert(pool->retained_bytes() == 0);
    }
    auto pressure = old->Reserve(1);
    assert(pressure && !ComponentSnapshot::Reservation::TransferAll(
                           tickets.data(), tickets.size(), accepted, old));
    assert(accepted->retained_bytes() == before && old->retained_bytes() == 1);
    pressure.reset();
    assert(ComponentSnapshot::Reservation::TransferAll(
        tickets.data(), tickets.size(), accepted, old));
    assert(accepted->retained_bytes() == before - a_bytes - b_bytes);
    assert(old->retained_bytes() == a_bytes + b_bytes);
    tickets[0].reset();
    tickets[1].reset();
    auto held_alias = a.page;
    a.page.reset();
    b.page.reset();
    assert(old->retained_bytes() == a_bytes);
    held_alias.reset();
    assert(old->retained_bytes() == 0);
  }
  auto old_page = bundle.pages[0];
  bundle.pages[0] = "truncated";
  assert(!index->Open(input_atoms.get(), from, 16 * 1024 * 1024).page);
  assert(NodeView(SnapshotHandle{first.page.get(), first.ordinal}).name(0) ==
         "from");
  bundle.pages[0] = std::move(old_page);
  auto saved = bundle.pages[1];
  bundle.pages[1].resize(3);
  assert(!index->Open(input_atoms.get(), file, 16 * 1024 * 1024).page);
  assert(loads[0] == 2 && loads[1] == 2);
  bundle.pages[1] = std::move(saved);
  const size_t before_later_reads = index_reads;
  auto later = index->Open(input_atoms.get(), file, 16 * 1024 * 1024);
  assert(later.page && loads[0] == 2 && loads[1] == 3);
  assert(index_reads == before_later_reads + 1);
  {
    auto first_charge = ComponentSnapshot::Charge(first);
    auto later_charge = ComponentSnapshot::Charge(later);
    assert(first_charge && later_charge && first_charge != later_charge);
    assert(first_charge->bytes() == first.page->bytes_owned());
    assert(later_charge->bytes() == later.page->bytes_owned());
  }
  assert(index->retained_bytes() >= index->owned_bytes() +
                                        first.page->bytes_owned() +
                                        later.page->bytes_owned());
  assert(first.page->SamePhysicalLayout(*first.page));
  assert(!first.page->SamePhysicalLayout(*later.page));
  assert(NodeView(SnapshotHandle{later.page.get(), later.ordinal}).name(0) ==
         "Makefile");
  assert(NodeView(SnapshotHandle{first.page.get(), first.ordinal}).name(0) ==
         "from");
  assert(!index->Open(other.get(), from, 16 * 1024 * 1024).page);
  auto equivalent = AtomTable::Decode(input_atoms->Encode());
  assert(equivalent && equivalent.get() != input_atoms.get());
  const size_t previous_loads = loads[0] + loads[1];
  assert(!index->Open(equivalent.get(), from, 16 * 1024 * 1024).page);
  assert(loads[0] + loads[1] == previous_loads);
  bool oversized_read = false;
  ComponentSnapshot::Bundle compact;
  assert(ComponentSnapshot::Build(
      *disjoint_graph, 16 * 1024 * 1024, &compact,
      [&](uint32_t group, std::string_view wire, const uint32_t*, size_t) {
        return group == 0 &&
               first.page->MatchesBoundWire(wire, *disjoint_graph->atoms());
      }));
  assert(compact.index.size() < bundle.index.size());
  assert(compact.pages.size() == 2 && compact.pages[0].empty());
  auto load_compact =
      [&](uint32_t page, size_t) -> std::unique_ptr<ComponentSnapshot::Source> {
    if (page != 1)
      return {};
    return std::make_unique<MemorySource>(&compact.pages[page]);
  };
  assert(!ComponentSnapshot::OpenIndex(compact.index, input_atoms, load_compact,
                                       16 * 1024 * 1024));
  auto compact_index = ComponentSnapshot::OpenIndex(
      compact.index, input_atoms, load_compact, 16 * 1024 * 1024, {}, 0, true);
  assert(compact_index);
  assert(compact_index->Retain(input_atoms.get(), from, first).page ==
         first.page);
  assert(!compact_index->Retain(input_atoms.get(), file, first).page);
  auto false_alias = first;
  false_alias.page = later.page;
  assert(!compact_index->Retain(input_atoms.get(), from, false_alias).page);
  assert(!ComponentSnapshot::Charge(false_alias));
  auto sealed_unrelated = later.page_charge.lock();
  assert(sealed_unrelated && sealed_unrelated->SealAgainstTransfer());
  auto false_charge = first;
  false_charge.page_charge = sealed_unrelated;
  auto retained = compact_index->Retain(input_atoms.get(), from, false_charge);
  assert(retained.page == first.page);
  assert(retained.page_charge.lock() == first.page_charge.lock());
  assert(ComponentSnapshot::Charge(false_charge) == first.page_charge.lock());
  assert(compact_index->Open(input_atoms.get(), file, 16 * 1024 * 1024).page);
  auto overallocated = ComponentSnapshot::OpenIndex(
      bundle.index, input_atoms,
      [&](uint32_t, size_t) -> std::unique_ptr<ComponentSnapshot::Source> {
        return std::make_unique<OversizedSource>(&oversized_read);
      },
      16 * 1024 * 1024);
  assert(overallocated &&
         !overallocated->Open(input_atoms.get(), from, 64 * 1024).page);
  assert(!oversized_read);
  assert(!ComponentSnapshot::OpenIndex(
      bundle.index, other,
      [](uint32_t, size_t) -> std::unique_ptr<ComponentSnapshot::Source> {
        return {};
      },
      16 * 1024 * 1024));
}
