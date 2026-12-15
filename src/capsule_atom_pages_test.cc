// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include "capsule_atom_pages.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <type_traits>
#include <vector>

#include "capsule_component_snapshot.h"
#include "capsule_graph.h"
#include "graph_capsule.h"
#include "session.h"

using namespace capsule_arena;
namespace {
constexpr size_t kBudget = 96 * 1024 * 1024;
class ComponentPageSource final : public ComponentSnapshot::Source {
 public:
  explicit ComponentPageSource(const std::pmr::string* bytes) : bytes_(bytes) {}
  size_t size() const override { return bytes_->size(); }
  bool Read(char* output, size_t size) override {
    if (size != bytes_->size())
      return false;
    memcpy(output, bytes_->data(), size);
    return true;
  }

 private:
  const std::pmr::string* bytes_;
};
static_assert(!std::is_default_constructible<AtomPageSet>::value);
static_assert(!std::is_move_constructible<AtomPageSet>::value);
uint64_t Collision(std::string_view) {
  return 1;
}

std::string Name(size_t index) {
  return "target-" + std::to_string(index) + std::string(100, 'x');
}

void LargeAndLifetime() {
  AtomTable::Builder builder;
  const ScopeId scope = builder.Intern<ScopeId>("scope");
  const InputListId shape = builder.Intern<InputListId>("shape");
  const BindingId binding = builder.Intern<BindingId>("binding");
  const RuleId rule = builder.Intern<RuleId>("rule");
  const CandidateSetId candidate = builder.Intern<CandidateSetId>("candidate");
  const ExprId expr = builder.Intern<ExprId>("expression");
  const PreparedTemplateId prepared =
      builder.Intern<PreparedTemplateId>("prepared");
  for (size_t i = 0; i < 100000; ++i) {
    auto name = builder.Intern<NameId>(Name(i));
    assert(name.index == i + 8);
    assert(builder.Intern<NameId>(Name(i)) == name);
  }
  auto source = builder.Freeze(7);
  assert(source && source->Encode().empty());
  AtomPageReceipt built;
  auto pages = AtomPageSet::Build(*source, kBudget, &built);
  assert(pages && pages->page_count() > 1 &&
         built.serialized_bytes > 8 * 1024 * 1024);
  assert(built.owned_capacity_bytes <= 16 * 1024 * 1024);
  for (size_t i = 0; i < pages->page_count(); ++i)
    assert(pages->page(i).size() <= AtomPageSet::kPageLimit);
  AtomPageReceipt refused;
  assert(
      !AtomPageSet::Build(*source, built.owned_capacity_bytes - 1, &refused));
  AtomPageReceipt acquired;
  // Stream the complete namespace from a file without a second full input
  // buffer. The small offset vector belongs to the caller's staging budget.
  FILE* wire = tmpfile();
  assert(wire);
  struct Input {
    FILE* wire;
    std::vector<long> offsets;
    std::string* manifest;
    mutable size_t reads = 0;
  } input{wire, {}, nullptr};
  std::string manifest(pages->manifest());
  input.manifest = &manifest;
  for (size_t i = 0; i < pages->page_count(); ++i) {
    input.offsets.push_back(ftell(wire));
    auto page = pages->page(i);
    assert(fwrite(page.data(), 1, page.size(), wire) == page.size());
  }
  auto reader = [](const void* ptr, size_t i, char* out, size_t size) {
    const auto& in = *static_cast<const Input*>(ptr);
    ++in.reads;
    // Later page sizes must come from the validated owned manifest, not a
    // caller buffer the reader can change after validation.
    if (i == 0 && in.offsets.size() > 1)
      (*in.manifest)[32 + 12 + 8] ^= 1;
    return fseek(in.wire, in.offsets[i], SEEK_SET) == 0 &&
           fread(out, 1, size, in.wire) == size;
  };
  // Holding both page owners exceeds the draft allowance; callers must
  // charge that combined ownership rather than treating either in isolation.
  assert(built.owned_capacity_bytes * 2 > 16 * 1024 * 1024);
  AtomPageReceipt reopened_receipt;
  assert(!AtomPageSet::OpenStream(manifest, reader, &input,
                                  16 * 1024 * 1024 - built.owned_capacity_bytes,
                                  &reopened_receipt));
  assert(input.reads == 0);
  pages.reset();
  pages = AtomPageSet::OpenStream(manifest, reader, &input, 16 * 1024 * 1024,
                                  &reopened_receipt);
  assert(pages &&
         reopened_receipt.owned_capacity_bytes == built.owned_capacity_bytes);
  fclose(wire);
  auto owner = pages->AcquireChecked(*source, 16 * 1024 * 1024, &acquired);
  assert(owner && acquired.decoded_atoms == source->size());
  assert(acquired.acquisition_peak_bytes <= 16 * 1024 * 1024);
  printf(
      "atoms=%u pages=%zu serialized=%zu page_owned=%zu acquisition_peak=%zu "
      "index=%zu decoded=%llu\n",
      source->size(), pages->page_count(), built.serialized_bytes,
      built.owned_capacity_bytes, acquired.acquisition_peak_bytes,
      acquired.index_capacity_bytes,
      static_cast<unsigned long long>(acquired.decoded_atoms));
  assert(owner->Get(binding) == "binding" &&
         owner->Get(candidate) == "candidate" && owner->Get(rule) == "rule" &&
         owner->Get(expr) == "expression" &&
         owner->Get(prepared) == "prepared");
  assert(acquired.acquisition_peak_bytes >= acquired.index_capacity_bytes);
  assert(!pages->AcquireChecked(*source, acquired.acquisition_peak_bytes - 1,
                                &refused));
  assert(pages->AcquireChecked(*source, kBudget, &refused));
  std::shared_ptr<const GraphPages> graph;
  {
    GraphPages::Builder graph_builder(owner);
    for (size_t i = 0; i < 100000; ++i) {
      GraphNode node;
      node.names[0] = node.names[1] = NameId{static_cast<uint32_t>(i + 8)};
      node.scope = scope;
      node.shape = shape;
      node.rule = rule;
      node.metadata[0] = expr;
      node.preparation = prepared;
      assert(graph_builder.AddNode(node));
    }
    graph = graph_builder.Freeze();
  }
  assert(graph && graph->Find(owner.get(), NameId{100007}));
  assert(!graph->Find(source.get(), NameId{8}));
  GraphHandle old{graph, *graph->Find(owner.get(), NameId{8})};
  {
    AtomTable::Builder appended(owner);
    assert(appended.Intern<NameId>(Name(0)).index == 8);
    auto added = appended.Intern<NameId>("new-name");
    assert(added.index == 100008);
    auto newer = appended.Freeze(8);
    assert(newer && newer->Get(added) == "new-name" &&
           newer->Get(NameId{8}) == Name(0));
  }
  std::weak_ptr<const AtomPageSet> lease = pages;
  source.reset();
  pages.reset();
  owner.reset();
  graph.reset();
  assert(old && old.owner->atoms()->Get(NameId{8}) == Name(0));
  assert(!lease.expired());
  old = {};
  assert(lease.expired());
}

void CorruptionAndTypes() {
  AtomTable::Builder builder(nullptr, 1024, Collision);
  NameId a = builder.Intern<NameId>("a"), b = builder.Intern<NameId>("b");
  assert(builder.Intern<NameId>("a") == a);
  BindingId binding = builder.Intern<BindingId>("a");
  ScopeId scope = builder.Intern<ScopeId>("scope");
  RuleId rule = builder.Intern<RuleId>("rule");
  InputListId input_shape = builder.Intern<InputListId>("input");
  CandidateSetId candidate = builder.Intern<CandidateSetId>("candidate");
  ExprId expr = builder.Intern<ExprId>("");
  PreparedTemplateId prepared = builder.Intern<PreparedTemplateId>("prepared");
  auto source = builder.Freeze(17);
  AtomPageReceipt receipt;
  auto pages = AtomPageSet::Build(*source, kBudget, &receipt);
  assert(pages && pages->page_count() == 1);
  const size_t exact_budget = receipt.owned_capacity_bytes;
  AtomPageReceipt exact_receipt;
  {
    auto draft = AtomPageSet::Build(*source, exact_budget, &exact_receipt);
    assert(draft);
    std::weak_ptr<const AtomPageSet> abandoned = draft;
    draft.reset();
    assert(abandoned.expired());
  }
  assert(!AtomPageSet::Build(*source, exact_budget - 1, &exact_receipt));
  auto restored = pages->AcquireChecked(*source, kBudget, &receipt, Collision);
  assert(restored && restored->Get(a) == "a" && restored->Get(b) == "b" &&
         restored->Get(binding) == "a" && restored->Get(scope) == "scope" &&
         restored->Get(rule) == "rule" &&
         restored->Get(input_shape) == "input" &&
         restored->Get(candidate) == "candidate" && restored->Contains(expr) &&
         restored->Get(prepared) == "prepared");
  AtomTable::Builder unchanged(restored);
  assert(unchanged.Intern<NameId>("a") == a);
  assert(unchanged.Freeze(18) == restored);
  assert(!unchanged.Freeze(19));
  assert(restored->FindExact<NameId>("a") == a &&
         restored->FindExact<BindingId>("a") == binding &&
         !restored->FindExact<ScopeId>("a") &&
         !restored->FindExact<NameId>("missing") &&
         restored->FindExact<ExprId>("") == expr);
  auto legacy = AtomTable::Decode(restored->Encode());
  assert(legacy && legacy->Get(a) == "a" && legacy->Get(binding) == "a" &&
         legacy->Contains(expr));
  AtomTable::Builder next(restored);
  assert(next.Intern<NameId>("a") == a);
  assert(next.Intern<BindingId>("a") == binding);
  assert(next.Intern<NameId>("collision-distinct").index == source->size() + 1);
  auto appended = next.Freeze(18);
  assert(appended && appended->FindExact<NameId>("a") == a &&
         appended->FindExact<NameId>("collision-distinct").index ==
             source->size() + 1);
  std::string manifest(pages->manifest()), bytes(pages->page(0));
  AtomPageReceipt opened_receipt;
  auto opened = AtomPageSet::Open(manifest, {bytes}, kBudget, &opened_receipt);
  assert(opened);
  {
    BuildSession session;
    auto budget = std::make_shared<ComponentSnapshot::Budget>(1024 * 1024);
    graph_capsule::Current().snapshot_budget = budget;
    assert(graph_capsule::AcceptedBudget() == budget);
    auto ticket = budget->Reserve(4096);
    assert(ticket && ticket->bytes() == 4096);
    auto resource =
        MappedReservationMemoryResource::Create(ticket, 1024 * 1024);
    const std::vector<std::string_view> input{bytes};
    auto reader = [](const void* context, size_t index, char* out,
                     size_t size) {
      const auto& pages =
          *static_cast<const std::vector<std::string_view>*>(context);
      if (index >= pages.size() || pages[index].size() != size)
        return false;
      memcpy(out, pages[index].data(), size);
      return true;
    };
    {
      auto limited_budget =
          std::make_shared<ComponentSnapshot::Budget>(1024 * 1024);
      auto limited_ticket = limited_budget->Reserve(4096);
      assert(limited_ticket && limited_ticket->bytes() == 4096);
      auto limited =
          MappedReservationMemoryResource::Create(limited_ticket, 64 * 1024);
      const size_t held = limited_budget->retained_bytes();
      assert(!limited_ticket->Grow(64 * 1024));
      assert(!limited_ticket->Grow(1));
      assert(!limited_ticket->Reduce(0));
      bool borrow_refused = false;
      try {
        MappedReservationMemoryResource borrowed(
            MappedReservationMemoryResource::PreReservedTag{}, limited_ticket,
            limited_budget.get());
      } catch (const std::bad_alloc&) {
        borrow_refused = true;
      }
      assert(borrow_refused);
      assert(limited_budget->retained_bytes() == held);
      size_t reads = 0;
      auto forbidden_reader = [](const void* context, size_t, char*, size_t) {
        ++*static_cast<size_t*>(const_cast<void*>(context));
        return false;
      };
      AtomPageReceipt refused;
      assert(!AtomPageSet::OpenStream(manifest, forbidden_reader, &reads,
                                      kBudget, &refused, limited));
      assert(!reads && limited_budget->retained_bytes() == held);
      limited.reset();
      limited_ticket.reset();
      assert(!limited_budget->retained_bytes());
    }
    AtomPageReceipt mapped_opened, mapped_acquired;
    auto mapped_pages = AtomPageSet::OpenStream(
        manifest, reader, &input, kBudget, &mapped_opened, resource);
    assert(mapped_pages);
    auto mapped_owner = mapped_pages->AcquireChecked(
        *source, kBudget, &mapped_acquired, Collision, ticket);
    assert(mapped_owner && mapped_owner->MappedCapacityInBudget(budget.get()));
    auto wrong_budget = std::make_shared<ComponentSnapshot::Budget>(4096);
    assert(!mapped_owner->MappedCapacityInBudget(wrong_budget.get()));
    {
      // An actual packed atom owner and a decoded typed page compete for the
      // same deliberately small accepted pool. This does not account the
      // temporary graph builder or prove unrelated runtime categories.
      GraphPages::Builder graph_builder(mapped_owner);
      GraphNode node;
      node.names[0] = node.names[1] = a;
      node.scope = scope;
      node.shape = input_shape;
      assert(graph_builder.AddNode(node));
      auto graph = graph_builder.Freeze();
      ComponentSnapshot::Bundle bundle;
      constexpr size_t index_limit = 256 * 1024;
      assert(graph && ComponentSnapshot::Build(*graph, index_limit, &bundle));
      assert(bundle.index.substr(0, 4) == "ASC2");
      assert(!mapped_owner->Encode().empty());
      assert(std::string_view(bundle.index)
                 .substr(24, mapped_owner->Encode().size()) ==
             mapped_owner->Encode());
      const size_t packed_bytes = budget->retained_bytes();
      auto index_ticket = budget->Reserve(index_limit);
      assert(index_ticket && index_ticket->bytes() == index_limit);
      size_t loads = 0;
      auto index = ComponentSnapshot::OpenIndex(
          bundle.index, mapped_owner,
          [&](uint32_t component,
              size_t) -> std::unique_ptr<ComponentSnapshot::Source> {
            if (component >= bundle.pages.size())
              return {};
            ++loads;
            return std::make_unique<ComponentPageSource>(
                &bundle.pages[component]);
          },
          index_limit, index_ticket, index_limit);
      assert(index);
      assert(index_ticket->Reduce(index->owned_bytes()));
      auto typed = index->Open(mapped_owner.get(), a, index_limit);
      assert(typed.page && ComponentSnapshot::Charge(typed) && loads == 1);
      assert(budget->retained_bytes() > packed_bytes);
      const size_t occupied = budget->retained_bytes();
      auto pressure = budget->Reserve(1024 * 1024);
      assert(pressure && pressure->bytes() == 1024 * 1024 - occupied);
      assert(!index->Open(mapped_owner.get(), a, index_limit).page);
      assert(loads == 1);
      pressure.reset();
      assert(budget->retained_bytes() == occupied);
      auto last_page = typed.page;
      typed = {};
      index.reset();
      index_ticket.reset();
      assert(budget->retained_bytes() > packed_bytes);
      last_page.reset();
      assert(budget->retained_bytes() == packed_bytes);
    }
    std::shared_ptr<const AtomTable> descendant;
    {
      auto child_ticket = budget->Reserve(4096);
      assert(child_ticket && child_ticket->bytes() == 4096);
      auto child_resource =
          MappedReservationMemoryResource::Create(child_ticket, 1024 * 1024);
      AtomTable::Builder child(mapped_owner, kBudget, nullptr, child_ticket,
                               child_resource);
      assert(child.Intern<NameId>("mapped-descendant"));
      descendant = child.Freeze(18);
      assert(descendant && descendant->MappedCapacityInBudget(budget.get()));
    }
    std::weak_ptr<const AtomTable> weak_owner = mapped_owner;
    mapped_owner.reset();
    mapped_pages.reset();
    resource.reset();
    ticket.reset();
    assert(descendant && descendant->FindExact<NameId>("a") == a &&
           budget->retained_bytes());
    descendant.reset();
    assert(weak_owner.expired() && budget->retained_bytes());
    weak_owner.reset();
    assert(!budget->retained_bytes());
  }
  auto packed_charge = std::make_shared<int>(1);
  std::weak_ptr<int> weak_packed_charge = packed_charge;
  AtomPageReceipt charged_receipt;
  auto charged_packed = opened->AcquireChecked(
      *source, kBudget, &charged_receipt, Collision, packed_charge);
  packed_charge.reset();
  assert(charged_packed && charged_packed->CapacityOwnersPresent() &&
         !weak_packed_charge.expired());
  std::shared_ptr<const AtomTable> packed_descendant;
  {
    AtomTable::Builder packed_child(charged_packed);
    assert(packed_child.Intern<NameId>("packed-child"));
    packed_descendant = packed_child.Freeze(18);
  }
  charged_packed.reset();
  assert(packed_descendant && !weak_packed_charge.expired());
  packed_descendant.reset();
  assert(weak_packed_charge.expired());
  assert(!AtomPageSet::Open(manifest, {bytes},
                            opened_receipt.owned_capacity_bytes - 1, &receipt));
  auto reopened =
      opened->AcquireChecked(*source, kBudget, &opened_receipt, Collision);
  assert(reopened && reopened->Get(a) == "a" && reopened->Get(b) == "b");
  bytes[9] = 'z';
  assert(reopened->Get(a) == "a");  // Open owns a copy; no mutable alias.
  bytes[9] = 'a';
  auto unequal_bytes = bytes;
  unequal_bytes[19] = 'c';
  auto unequal =
      AtomPageSet::Open(manifest, {unequal_bytes}, kBudget, &receipt);
  assert(unequal && !unequal->AcquireChecked(*source, kBudget, &receipt));
  assert(!unequal->AcquireChecked(*source, kBudget, &receipt, Collision));
  assert(opened->AcquireChecked(*source, kBudget, &receipt, Collision));
  auto invalid = [&](const std::string& m, const std::string& p) {
    AtomPageReceipt r;
    auto set = AtomPageSet::Open(m, {p}, kBudget, &r);
    return !set || !set->AcquireChecked(*source, kBudget, &r);
  };
  auto impossible = manifest;
  auto put32 = [](std::string* out, size_t offset, uint32_t n) {
    for (unsigned i = 0; i < 4; ++i)
      (*out)[offset + i] = static_cast<char>(n >> (8 * i));
  };
  put32(&impossible, 16, 2000000);
  put32(&impossible, 36, 2000000);
  put32(&impossible, 40, 9);
  for (size_t i = 24; i < 32; ++i)
    impossible[i] = 0;
  std::string tiny(9, '\0');
  assert(!AtomPageSet::Open(impossible, {tiny}, kBudget, &receipt));
  auto must_not_read = [](const void* ctx, size_t, char*, size_t) {
    *static_cast<int*>(const_cast<void*>(ctx)) += 1;
    return true;
  };
  int reads = 0;
  assert(!AtomPageSet::OpenStream(impossible, must_not_read, &reads, kBudget,
                                  &receipt));
  assert(reads == 0);
  auto bad_payload = manifest;
  bad_payload[24] ^= 1;
  assert(!AtomPageSet::Open(bad_payload, {bytes}, kBudget, &receipt));
  auto bad = manifest;
  bad[0] = 'X';
  assert(invalid(bad, bytes));
  bad = manifest;
  bad[32] = 0;  // first ID
  assert(invalid(bad, bytes));
  bad = manifest;
  bad[20] = 2;  // wrong page count
  assert(invalid(bad, bytes));
  bad = manifest;
  for (size_t i = 8; i < 16; ++i)
    bad[i] = 0;  // invalid generation
  assert(invalid(bad, bytes));
  bad = manifest;
  bad[36] = 0;  // zero page atom count
  assert(invalid(bad, bytes));
  bad = bytes;
  bad[4] = 9;  // invalid kind
  assert(invalid(manifest, bad));
  bad = bytes;
  bad[5] = static_cast<char>(255);  // invalid length
  assert(invalid(manifest, bad));
  bad = bytes;
  bad[10] = 1;  // duplicate second ID
  assert(invalid(manifest, bad));
  bad = bytes;
  bad[19] = 'a';  // duplicate kind and bytes under a distinct ID
  assert(invalid(manifest, bad));
  assert(invalid(manifest, bytes.substr(0, bytes.size() - 1)));
  assert(restored->Get(a) == "a");
  AtomTable::Builder giant(nullptr, 4 * 1024 * 1024);
  assert(giant.Intern<NameId>(std::string(AtomPageSet::kPageLimit, 'z')));
  auto oversized = giant.Freeze(1);
  assert(!AtomPageSet::Build(*oversized, kBudget, &receipt));
  AtomTable::Builder empty_builder;
  auto empty = empty_builder.Freeze(1);
  auto empty_pages = AtomPageSet::Build(*empty, kBudget, &receipt);
  assert(empty_pages && empty_pages->page_count() == 0);
  auto empty_reopened =
      AtomPageSet::Open(empty_pages->manifest(), {}, kBudget, &receipt);
  assert(empty_reopened &&
         empty_reopened->AcquireChecked(*empty, kBudget, &receipt));
}

void ProbeBound() {
  AtomTable::Builder builder(nullptr, kBudget, Collision);
  NameId last;
  for (unsigned i = 0; i < 4097; ++i)
    last = builder.Intern<NameId>("collision-" + std::to_string(i));
  auto expected = builder.Freeze(22);
  AtomPageReceipt receipt;
  auto pages = AtomPageSet::Build(*expected, kBudget, &receipt);
  auto owner = pages->AcquireChecked(*expected, kBudget, &receipt, Collision);
  assert(owner && owner->FindExact<NameId>("collision-4096") == last);
  assert(!owner->FindExact<NameId>("collision-missing"));
  AtomTable::Builder extension(owner);
  assert(extension.Intern<NameId>("collision-4096") == last);
}
}  // namespace

int main() {
  LargeAndLifetime();
  CorruptionAndTypes();
  ProbeBound();
}
