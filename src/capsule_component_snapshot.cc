// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include "capsule_component_snapshot.h"

#include <sys/mman.h>
#include <unistd.h>
#include <algorithm>
#include <array>
#include <exception>
#include <new>
#include <numeric>

#include "session.h"
#include "stats.h"

namespace capsule_arena {
void* ReservationMemoryResource::do_allocate(size_t bytes, size_t alignment) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (!reservation_ || bytes > SIZE_MAX - live_ || !reservation_->Grow(bytes))
    throw std::bad_alloc();
  try {
    void* result = std::pmr::new_delete_resource()->allocate(bytes, alignment);
    live_ += bytes;
    peak_ = std::max(peak_, live_);
    return result;
  } catch (...) {
    if (!reservation_->ReleaseBytes(bytes))
      std::terminate();
    throw;
  }
}
size_t ReservationMemoryResource::peak_requested_bytes() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return peak_;
}
void ReservationMemoryResource::do_deallocate(void* pointer,
                                              size_t bytes,
                                              size_t alignment) {
  std::lock_guard<std::mutex> lock(mutex_);
  std::pmr::new_delete_resource()->deallocate(pointer, bytes, alignment);
  if (live_ < bytes)
    std::terminate();
  live_ -= bytes;
  if (!reservation_->ReleaseBytes(bytes))
    std::terminate();
}
namespace {
size_t MappingSize(size_t bytes, size_t alignment) {
  const long page_value = sysconf(_SC_PAGESIZE);
  if (page_value <= 0 || !alignment || (alignment & (alignment - 1)))
    throw std::bad_alloc();
  const size_t page = static_cast<size_t>(page_value);
  if ((page & (page - 1)) || alignment > page)
    throw std::bad_alloc();
  const size_t actual = std::max<size_t>(bytes, 1);
  if (actual > SIZE_MAX - (page - 1))
    throw std::bad_alloc();
  return ((actual + page - 1) / page) * page;
}
}  // namespace

void* AllocateBudgetMapping(
    const std::shared_ptr<ComponentSnapshot::Reservation>& ticket,
    size_t bytes,
    size_t alignment,
    size_t limit) {
  const size_t size = MappingSize(bytes, alignment);
  if (!ticket || !ticket->GrowResource(size, limit))
    throw std::bad_alloc();
  void* mapping = mmap(nullptr, size, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (mapping == MAP_FAILED) {
    if (!ticket->ReleaseResource(size))
      std::terminate();
    throw std::bad_alloc();
  }
  return mapping;
}

void ReleaseBudgetMapping(
    const std::shared_ptr<ComponentSnapshot::Reservation>& ticket,
    void* pointer,
    size_t bytes,
    size_t alignment) {
  size_t size;
  try {
    size = MappingSize(bytes, alignment);
  } catch (const std::bad_alloc&) {
    std::terminate();
  }
  auto keep_ticket = ticket;
  if (!keep_ticket || munmap(pointer, size) != 0)
    std::terminate();
  if (!keep_ticket->ReleaseResource(size))
    std::terminate();
}

struct MappedReservationMemoryResource::Block {
  Block* next;
  size_t size;
  size_t used;
};

MappedReservationMemoryResource::~MappedReservationMemoryResource() {
  Block* block = blocks_;
  while (block) {
    Block* next = block->next;
    const size_t size = block->size;
    if (munmap(block, size) != 0)
      std::terminate();
    block = next;
  }
  if (reservation_ && mapped_ && !pre_reserved_) {
    if (!reservation_->ReleaseResource(mapped_))
      std::terminate();
  }
  if (reservation_ && pre_reserved_)
    reservation_->EndBorrow();
}

size_t MappedReservationMemoryResource::peak_requested_bytes() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return peak_;
}

size_t MappedReservationMemoryResource::mapped_bytes() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return mapped_;
}

void* MappedReservationMemoryResource::do_allocate(size_t bytes,
                                                   size_t alignment) {
  std::lock_guard<std::mutex> lock(mutex_);
  const long page_value = sysconf(_SC_PAGESIZE);
  if (!reservation_ || page_value <= 0 || !alignment ||
      (alignment & (alignment - 1)) ||
      alignment > static_cast<size_t>(page_value))
    throw std::bad_alloc();
  const size_t page = static_cast<size_t>(page_value);
  if (page & (page - 1))
    throw std::bad_alloc();
  const size_t actual = std::max<size_t>(bytes, 1);
  if (actual > SIZE_MAX - sizeof(Block) - alignment || bytes > SIZE_MAX - live_)
    throw std::bad_alloc();
  auto available = [&](Block* block) -> void* {
    if (!block || block->used > SIZE_MAX - (alignment - 1))
      return nullptr;
    const size_t offset = (block->used + alignment - 1) & ~(alignment - 1);
    if (offset > block->size || actual > block->size - offset)
      return nullptr;
    block->used = offset + actual;
    return reinterpret_cast<unsigned char*>(block) + offset;
  };
  void* result = available(blocks_);
  if (!result) {
    const size_t minimum = sizeof(Block) + alignment + actual;
    const size_t wanted = std::max<size_t>(64 * 1024, minimum);
    if (wanted > SIZE_MAX - (page - 1))
      throw std::bad_alloc();
    const size_t size = ((wanted + page - 1) / page) * page;
    if (size > SIZE_MAX - mapped_)
      throw std::bad_alloc();
    if (pre_reserved_) {
      const size_t reserved = reservation_->bytes();
      if (mapped_ > reserved || size > reserved - mapped_)
        throw std::bad_alloc();
    } else if (!reservation_->GrowResource(size, limit_)) {
      throw std::bad_alloc();
    }
    void* mapping = mmap(nullptr, size, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (mapping == MAP_FAILED) {
      if (!pre_reserved_) {
        if (!reservation_->ReleaseResource(size))
          std::terminate();
      }
      throw std::bad_alloc();
    }
    blocks_ = new (mapping) Block{blocks_, size, sizeof(Block)};
    mapped_ += size;
    result = available(blocks_);
    if (!result)
      std::terminate();
  }
  live_ += bytes;
  peak_ = std::max(peak_, live_);
  return result;
}

void MappedReservationMemoryResource::do_deallocate(void*,
                                                    size_t bytes,
                                                    size_t) {
  std::lock_guard<std::mutex> lock(mutex_);
  if (live_ < bytes)
    std::terminate();
  live_ -= bytes;
}

namespace {
constexpr uint32_t kHeader = 24;
constexpr uint32_t kComponentLimit = 256;
}  // namespace

bool ComponentSnapshot::Build(const GraphPages& graph,
                              size_t budget,
                              Bundle* output,
                              const RetainDraft& retain,
                              bool compact_namespace,
                              std::pmr::memory_resource* scratch) try {
  if (!scratch || !output ||
      output->index.get_allocator().resource() != scratch ||
      output->pages.get_allocator().resource() != scratch ||
      (dynamic_cast<MappedReservationMemoryResource*>(scratch) &&
       output->owner.get() != scratch) ||
      !graph.node_count() || graph.node_count() > UINT32_MAX ||
      graph.edge_count() > UINT32_MAX || budget > ArenaSnapshot::kLimit ||
      uint64_t(graph.node_count()) * 96 + uint64_t(graph.edge_count()) * 8 >
          budget)
    return false;
  const size_t n = graph.node_count();
  std::pmr::vector<uint32_t> parent(n, scratch), component(n, scratch),
      local(n, scratch);
  std::pmr::vector<uint8_t> used(graph.edge_count(), 0, scratch);
  std::iota(parent.begin(), parent.end(), 0);
  auto find = [&](uint32_t i) {
    while (parent[i] != i) {
      parent[i] = parent[parent[i]];
      i = parent[i];
    }
    return i;
  };
  for (uint32_t i = 0; i < n; ++i) {
    const auto* node = graph.Node(*graph.RefAt(i));
    for (uint32_t j = 0; j < node->edge_count; ++j) {
      const auto* edge = graph.Edge(node->edge_begin + j);
      if (!edge || used[node->edge_begin + j]++ ||
          (!edge->boundary && edge->target >= n))
        return false;
      if (!edge->boundary) {
        const uint32_t a = find(i), b = find(edge->target);
        if (a != b)
          parent[b] = a;
      }
    }
  }
  if (std::find(used.begin(), used.end(), 0) != used.end())
    return false;
  std::pmr::vector<std::pmr::vector<uint32_t>> groups(scratch);
  std::pmr::vector<uint32_t> roots(n, UINT32_MAX, scratch);
  for (uint32_t i = 0; i < n; ++i) {
    const uint32_t root = find(i);
    if (roots[root] == UINT32_MAX) {
      if (groups.size() == kComponentLimit)
        return false;
      roots[root] = groups.size();
      groups.emplace_back();
    }
    component[i] = roots[root];
    local[i] = groups[component[i]].size();
    groups[component[i]].push_back(i);
  }
  Bundle result(scratch);
  std::pmr::vector<Entry> entries(scratch);
  entries.reserve(n);
  size_t remaining = budget - n * 96 - graph.edge_count() * 8;
  for (uint32_t c = 0; c < groups.size(); ++c) {
    size_t group_edges = 0;
    for (uint32_t original : groups[c])
      group_edges += graph.Node(*graph.RefAt(original))->edge_count;
    const uint64_t page_bound =
        64 + uint64_t(groups[c].size()) * 100 + uint64_t(group_edges) * 20;
    const auto graph_bound = GraphPages::AdmissionBytes(
        groups[c].size(), group_edges, graph.atoms()->payload_bytes());
    if (!graph_bound || page_bound > 2 * 1024 * 1024 ||
        *graph_bound > remaining || page_bound * 4 > remaining - *graph_bound)
      return false;
    for (uint32_t original : groups[c]) {
      const auto* node = graph.Node(*graph.RefAt(original));
      if (!node)
        return false;
      entries.push_back({node->names[0].index, c, local[original], original});
    }
    std::pmr::string wire(scratch);
    if (!ArenaSnapshot::EncodeBoundSubset(graph, groups[c].data(),
                                          groups[c].size(), component.data(),
                                          local.data(), c, &wire) ||
        wire.size() > 2 * 1024 * 1024)
      return false;
    if (retain && retain(c, wire, groups[c].data(), groups[c].size())) {
      result.pages.emplace_back();
      continue;
    }
    if (wire.empty() || wire.capacity() > remaining ||
        wire.capacity() > remaining - *graph_bound)
      return false;
    auto* mapped = dynamic_cast<MappedReservationMemoryResource*>(scratch);
    std::shared_ptr<Reservation> validation_charge;
    if (mapped) {
      const long page_value = sysconf(_SC_PAGESIZE);
      if (page_value <= 0 ||
          wire.size() > SIZE_MAX - (static_cast<size_t>(page_value) - 1))
        return false;
      const size_t page_size = static_cast<size_t>(page_value);
      const size_t mapping =
          ((wire.size() + page_size - 1) / page_size) * page_size;
      validation_charge = mapped->ReserveSibling(mapping);
      if (!validation_charge)
        return false;
    }
    {
      auto checked = ArenaSnapshot::OpenBound(
          wire, graph.atoms(), remaining - *graph_bound - wire.capacity(),
          scratch);
      if (!checked)
        return false;
    }
    remaining -= wire.capacity();
    result.pages.push_back(std::move(wire));
  }
  std::sort(entries.begin(), entries.end(),
            [](const Entry& a, const Entry& b) { return a.name < b.name; });
  const bool shared_namespace =
      compact_namespace ||
      std::any_of(result.pages.begin(), result.pages.end(),
                  [](const auto& page) { return page.empty(); });
  const uint64_t owner_bound =
      shared_namespace ? 0
                       : 64 + uint64_t(graph.atoms()->payload_bytes()) +
                             uint64_t(graph.atoms()->size()) * 32;
  if (owner_bound > remaining / 4)
    return false;
  std::pmr::string owner(scratch);
  if (!shared_namespace && !graph.atoms()->EncodeTo(&owner))
    return false;
  const uint64_t length = kHeader + uint64_t(owner.size()) + uint64_t(n) * 16;
  if ((!shared_namespace && owner.empty()) || length > remaining / 4 ||
      length > UINT32_MAX)
    return false;
  result.index.assign(shared_namespace ? "ASC3" : "ASC2", 4);
  for (uint32_t v :
       {1u, 0x01020304u, static_cast<uint32_t>(owner.size()),
        static_cast<uint32_t>(n), static_cast<uint32_t>(groups.size())})
    Append32(v, &result.index);
  result.index.append(owner.data(), owner.size());
  for (const auto& entry : entries)
    for (uint32_t v :
         {entry.name, entry.component, entry.ordinal, entry.source_ordinal})
      Append32(v, &result.index);
  output->index = std::move(result.index);
  output->pages = std::move(result.pages);
  return true;
} catch (const std::bad_alloc&) {
  return false;
}

std::shared_ptr<const ComponentSnapshot> ComponentSnapshot::OpenIndex(
    std::string_view bytes,
    std::shared_ptr<const AtomTable> atoms,
    Loader loader,
    size_t budget,
    std::shared_ptr<Reservation> acquisition,
    size_t lease_limit,
    bool checked_shared_namespace) try {
  const bool local_budget = !acquisition;
  if (local_budget) {
    auto shared = std::make_shared<Budget>(budget);
    acquisition = shared->Reserve(budget);
  }
  if (!acquisition || acquisition->amount < budget)
    return {};
  const bool shared_namespace = bytes.substr(0, 4) == "ASC3";
  if (!atoms || !loader || budget > ArenaSnapshot::kLimit ||
      lease_limit > ArenaSnapshot::kLimit ||
      (lease_limit && lease_limit < budget) || bytes.size() < kHeader ||
      bytes.size() > budget ||
      (shared_namespace ? !checked_shared_namespace
                        : bytes.substr(0, 4) != "ASC2"))
    return {};
  const char* p = bytes.data();
  const uint32_t owner_size = Get32(p + 12), count = Get32(p + 16),
                 components = Get32(p + 20);
  const uint64_t owner_bound = shared_namespace
                                   ? 0
                                   : 64 + uint64_t(atoms->payload_bytes()) +
                                         uint64_t(atoms->size()) * 32;
  if ((shared_namespace && owner_size) || Get32(p + 4) != 1 ||
      Get32(p + 8) != 0x01020304 || !count || !components ||
      components > kComponentLimit ||
      uint64_t(kHeader) + owner_size + uint64_t(count) * 16 != bytes.size() ||
      uint64_t(bytes.size()) + uint64_t(count) * (sizeof(Entry) + 10) +
              owner_bound * 2 + uint64_t(components) * 64 >
          budget)
    return {};
  std::string owner;
  if (!shared_namespace) {
    owner = atoms->Encode();
    if (owner.empty() || bytes.substr(kHeader, owner_size) != owner)
      return {};
  }
  auto result = std::shared_ptr<ComponentSnapshot>(new ComponentSnapshot);
  result->entries_.reserve(count);
  std::vector<uint32_t> counts(components, 0);
  std::vector<bool> source_seen(count);
  const char* entries = p + kHeader + owner_size;
  for (uint32_t i = 0; i < count; ++i) {
    Entry entry{Get32(entries + i * 16), Get32(entries + i * 16 + 4),
                Get32(entries + i * 16 + 8), Get32(entries + i * 16 + 12)};
    if (!atoms->Contains(NameId{entry.name}) || entry.component >= components ||
        entry.ordinal >= count || entry.source_ordinal >= count ||
        source_seen[entry.source_ordinal] ||
        (!result->entries_.empty() &&
         result->entries_.back().name >= entry.name))
      return {};
    source_seen[entry.source_ordinal] = true;
    ++counts[entry.component];
    result->entries_.push_back(entry);
  }
  for (const auto& entry : result->entries_)
    if (!counts[entry.component] || entry.ordinal >= counts[entry.component])
      return {};
  // Ordinals must be a permutation in each component.
  std::vector<std::vector<bool>> seen(components);
  for (uint32_t i = 0; i < components; ++i) {
    if (!counts[i])
      return {};
    seen[i].resize(counts[i]);
  }
  for (const auto& entry : result->entries_) {
    if (seen[entry.component][entry.ordinal])
      return {};
    seen[entry.component][entry.ordinal] = true;
  }
  result->component_offsets_.resize(components + 1);
  for (uint32_t i = 0; i < components; ++i)
    result->component_offsets_[i + 1] =
        result->component_offsets_[i] + counts[i];
  auto positions = result->component_offsets_;
  result->component_entries_.resize(count);
  for (uint32_t i = 0; i < count; ++i)
    result->component_entries_[positions[result->entries_[i].component]++] = i;
  result->atoms_ = std::move(atoms);
  result->loader_ = std::move(loader);
  result->components_ = components;
  result->budget_ = acquisition->budget;
  result->index_charge_ = acquisition;
  if (result->owned_bytes() > budget)
    return {};
  result->local_budget_ =
      std::make_shared<Budget>(lease_limit ? lease_limit : budget);
  result->local_index_charge_ = result->local_budget_->Reserve(budget);
  if (!result->local_index_charge_ ||
      !result->local_index_charge_->Reduce(result->owned_bytes()))
    return {};
  std::string().swap(owner);
  std::vector<uint32_t>().swap(counts);
  std::vector<bool>().swap(source_seen);
  std::vector<std::vector<bool>>().swap(seen);
  std::vector<uint32_t>().swap(positions);
  if (local_budget && !acquisition->Reduce(result->owned_bytes()))
    return {};
  if (BuildSession::Active())
    RecordStatCounter("capsule.component.index_entries", count);
  return result;
} catch (const std::bad_alloc&) {
  return {};
}
ComponentSnapshot::Reservation::~Reservation() {
  std::lock_guard<std::mutex> owner_lock(mutex);
  if (amount)
    budget->Release(amount);
}
size_t ComponentSnapshot::Reservation::bytes() const {
  std::lock_guard<std::mutex> owner_lock(mutex);
  return amount;
}
bool ComponentSnapshot::Reservation::Reduce(size_t retained) {
  std::lock_guard<std::mutex> owner_lock(mutex);
  if (borrowed || resource_managed || retained > amount)
    return false;
  budget->Release(amount - retained);
  amount = retained;
  return true;
}
bool ComponentSnapshot::Reservation::ReleaseBytes(size_t bytes) {
  std::lock_guard<std::mutex> owner_lock(mutex);
  if (borrowed || resource_managed || bytes > amount)
    return false;
  budget->Release(bytes);
  amount -= bytes;
  return true;
}
bool ComponentSnapshot::Reservation::Grow(size_t extra) {
  return GrowWithin(extra, SIZE_MAX);
}
bool ComponentSnapshot::Reservation::GrowWithin(size_t extra, size_t limit) {
  std::lock_guard<std::mutex> owner_lock(mutex);
  limit = std::min(limit, growth_limit);
  if (borrowed || resource_managed || amount > limit ||
      extra > limit - amount || !budget->TryGrow(extra))
    return false;
  amount += extra;
  return true;
}
std::shared_ptr<ComponentSnapshot::Reservation>
ComponentSnapshot::Reservation::Split(size_t split) {
  auto receipt = std::make_shared<Reservation>();
  std::lock_guard<std::mutex> owner_lock(mutex);
  if (!split || nontransferable || !budget || split > amount)
    return {};
  receipt->budget = budget;
  receipt->amount = split;
  amount -= split;
  return receipt;
}
bool ComponentSnapshot::Reservation::SealAgainstTransfer(size_t limit) {
  std::lock_guard<std::mutex> owner_lock(mutex);
  if (nontransferable || !budget || amount > limit)
    return false;
  nontransferable = true;
  growth_limit = limit;
  return true;
}
bool ComponentSnapshot::Reservation::BeginResource(size_t maximum) {
  std::lock_guard<std::mutex> owner_lock(mutex);
  if (!budget || nontransferable || borrowed || resource_managed ||
      amount > maximum)
    return false;
  nontransferable = true;
  resource_managed = true;
  growth_limit = maximum;
  return true;
}
bool ComponentSnapshot::Reservation::GrowResource(size_t extra,
                                                  size_t maximum) {
  std::lock_guard<std::mutex> owner_lock(mutex);
  maximum = std::min(maximum, growth_limit);
  if (!resource_managed || borrowed || amount > maximum ||
      extra > maximum - amount || !budget->TryGrow(extra))
    return false;
  amount += extra;
  return true;
}
bool ComponentSnapshot::Reservation::ReleaseResource(size_t bytes) {
  std::lock_guard<std::mutex> owner_lock(mutex);
  if (!resource_managed || borrowed || bytes > amount)
    return false;
  budget->Release(bytes);
  amount -= bytes;
  return true;
}
bool ComponentSnapshot::Reservation::IsSealedForBudget(
    const void* candidate) const {
  std::lock_guard<std::mutex> owner_lock(mutex);
  return nontransferable && budget.get() == candidate;
}
bool ComponentSnapshot::Reservation::BelongsToBudget(
    const void* candidate) const {
  std::lock_guard<std::mutex> owner_lock(mutex);
  return budget.get() == candidate;
}
bool ComponentSnapshot::Reservation::BeginBorrow(const void* expected_budget) {
  std::lock_guard<std::mutex> owner_lock(mutex);
  if (!expected_budget || !nontransferable || borrowed || resource_managed ||
      budget.get() != expected_budget)
    return false;
  borrowed = true;
  return true;
}
void ComponentSnapshot::Reservation::EndBorrow() {
  std::lock_guard<std::mutex> owner_lock(mutex);
  if (!borrowed)
    std::terminate();
  borrowed = false;
}
bool ComponentSnapshot::Reservation::TransferAll(
    const std::shared_ptr<Reservation>* reservations,
    size_t count,
    const std::shared_ptr<Budget>& expected,
    const std::shared_ptr<Budget>& destination) {
  constexpr size_t kMaximum = 8;
  if (!expected || !destination || count > kMaximum || (count && !reservations))
    return false;
  std::array<Reservation*, kMaximum> ordered{};
  for (size_t i = 0; i < count; ++i) {
    ordered[i] = reservations[i].get();
    if (!ordered[i])
      return false;
  }
  std::sort(ordered.begin(), ordered.begin() + count,
            std::less<Reservation*>());
  for (size_t i = 1; i < count; ++i)
    if (ordered[i] == ordered[i - 1])
      return false;
  std::array<std::unique_lock<std::mutex>, kMaximum> locks;
  for (size_t i = 0; i < count; ++i)
    locks[i] = std::unique_lock<std::mutex>(ordered[i]->mutex);
  size_t total = 0;
  for (size_t i = 0; i < count; ++i) {
    if (ordered[i]->nontransferable || ordered[i]->budget != expected ||
        ordered[i]->amount > SIZE_MAX - total)
      return false;
    total += ordered[i]->amount;
  }
  if (expected == destination)
    return true;
  if (expected->parent || destination->parent)
    return false;
  std::scoped_lock budget_locks(expected->mutex, destination->mutex);
  if (total > expected->used || total > destination->limit - destination->used)
    return false;
  expected->used -= total;
  destination->used += total;
  for (size_t i = 0; i < count; ++i)
    ordered[i]->budget = destination;
  return true;
}
std::shared_ptr<ComponentSnapshot::Reservation>
ComponentSnapshot::Reservation::ReserveSibling(size_t bytes) const {
  std::lock_guard<std::mutex> owner_lock(mutex);
  return budget->ReserveExact(bytes);
}
size_t ComponentSnapshot::Budget::Claim(size_t maximum, bool exact) {
  return Locked([&] {
    size_t amount = std::min(maximum, limit - used);
    if (parent)
      amount = std::min(amount, parent->limit - parent->used);
    if (exact && amount != maximum)
      return size_t{0};
    used += amount;
    if (parent)
      parent->used += amount;
    return amount;
  });
}
void ComponentSnapshot::Budget::Release(size_t amount) {
  Locked([&] {
    if (amount > used || (parent && amount > parent->used))
      std::terminate();
    used -= amount;
    if (parent)
      parent->used -= amount;
    return true;
  });
}
std::shared_ptr<ComponentSnapshot::Reservation>
ComponentSnapshot::Budget::MakeReservation(size_t amount) {
  if (!amount)
    return {};
  try {
    auto result = std::make_shared<Reservation>();
    result->budget = shared_from_this();
    result->amount = amount;
    return result;
  } catch (...) {
    Release(amount);
    throw;
  }
}
size_t ComponentSnapshot::Budget::retained_bytes() const {
  std::lock_guard<std::mutex> lock(mutex);
  return used;
}
size_t ComponentSnapshot::retained_bytes() const {
  return budget_->retained_bytes();
}
const ComponentSnapshot::Entry* ComponentSnapshot::Find(const AtomTable* owner,
                                                        NameId name) const {
  if (owner != atoms_.get())
    return nullptr;
  const auto found = std::lower_bound(
      entries_.begin(), entries_.end(), name.index,
      [](const Entry& entry, uint32_t value) { return entry.name < value; });
  return found == entries_.end() || found->name != name.index ? nullptr
                                                              : &*found;
}
std::optional<uint32_t> ComponentSnapshot::SourceOrdinal(const AtomTable* owner,
                                                         NameId name) const {
  const auto* found = Find(owner, name);
  return found ? std::optional<uint32_t>(found->source_ordinal) : std::nullopt;
}
std::optional<uint32_t> ComponentSnapshot::ComponentOrdinal(
    const AtomTable* owner,
    NameId name) const {
  const auto* found = Find(owner, name);
  return found ? std::optional<uint32_t>(found->component) : std::nullopt;
}
bool ComponentSnapshot::MatchesComponent(uint32_t component,
                                         const ArenaSnapshot& page) const {
  const uint32_t first = component_offsets_[component];
  const uint32_t end = component_offsets_[component + 1];
  if (end - first != page.node_count())
    return false;
  for (uint32_t i = first; i < end; ++i) {
    const auto& entry = entries_[component_entries_[i]];
    if (entry.ordinal >= page.node_count() ||
        page.NodeField(entry.ordinal, 0) != entry.name)
      return false;
  }
  return true;
}
std::shared_ptr<ComponentSnapshot::Reservation> ComponentSnapshot::Charge(
    const Lease& lease) {
  auto owner = lease.owner.lock();
  if (!owner || !owner->reservation || !lease.page ||
      owner->page.get() != lease.page.get() || lease.page.owner_before(owner) ||
      owner.owner_before(lease.page))
    return {};
  return owner->reservation;
}
ComponentSnapshot::Lease ComponentSnapshot::Retain(
    const AtomTable* owner,
    NameId name,
    const Lease& previous) const {
  const auto* found = Find(owner, name);
  auto charge = Charge(previous);
  if (!found || !charge || !previous.page->CompatibleAtomOwner(*atoms_) ||
      !MatchesComponent(found->component, *previous.page))
    return {};
  return {previous.page, found->ordinal, found->component, charge,
          previous.owner};
}
ComponentSnapshot::Lease ComponentSnapshot::Open(
    const AtomTable* owner,
    NameId name,
    size_t budget,
    const AtomTable* physical_atoms) const try {
  const auto* found = Find(owner, name);
  if (!found || budget > ArenaSnapshot::kLimit)
    return {};
  auto reservation = budget_->Reserve(budget);
  if (!reservation)
    return {};
  auto local_reservation = local_budget_->Reserve(reservation->bytes());
  if (!local_reservation || !reservation->Reduce(local_reservation->bytes()))
    return {};
  auto source = loader_(found->component, reservation->bytes());
  if (!source)
    return {};
  const size_t payload_size = source->size();
  if (!payload_size || payload_size > ArenaSnapshot::kLimit)
    return {};
  const long system_page = sysconf(_SC_PAGESIZE);
  if (system_page <= 0)
    return {};
  const size_t page_size = static_cast<size_t>(system_page);
  if (payload_size > SIZE_MAX - (page_size - 1))
    return {};
  const size_t input_size =
      ((payload_size + page_size - 1) / page_size) * page_size;
  const size_t source_bytes = source->owned_bytes();
  if (source_bytes > reservation->amount ||
      input_size > (reservation->amount - source_bytes) / 2 ||
      sizeof(ArenaSnapshot) + 512 >
          reservation->amount - source_bytes - 2 * input_size)
    return {};
  struct Input {
    void* mapping;
    size_t size;
    ~Input() {
      if (mapping != MAP_FAILED)
        munmap(mapping, size);
    }
  } input{mmap(nullptr, input_size, PROT_READ | PROT_WRITE,
               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0),
          input_size};
  if (input.mapping == MAP_FAILED ||
      !source->Read(static_cast<char*>(input.mapping), payload_size))
    return {};
  auto page = ArenaSnapshot::OpenBound(
      std::string_view(static_cast<const char*>(input.mapping), payload_size),
      atoms_, reservation->amount - input_size - source_bytes);
  if (!page ||
      (physical_atoms && !page->CompatibleAtomOwner(*physical_atoms)) ||
      !MatchesComponent(found->component, *page))
    return {};
  auto owned = std::make_shared<PageOwner>();
  owned->reservation = reservation;
  owned->local_reservation = local_reservation;
  owned->index = shared_from_this();
  owned->page = std::move(page);
  munmap(input.mapping, input.size);
  input.mapping = MAP_FAILED;
  source.reset();
  if (!owned->local_reservation->Reduce(owned->page->bytes_owned()) ||
      !owned->reservation->Reduce(owned->page->bytes_owned()))
    return {};
  if (BuildSession::Active()) {
    RecordStatCounter("capsule.component.checked_nodes",
                      owned->page->node_count());
    RecordStatCounter("capsule.component.validated_pages");
    RecordStatCounter("capsule.component.validated_payload_copy_bytes",
                      payload_size);
    RecordStatCounter("capsule.component.validated_input_mapping_bytes",
                      input_size);
    RecordStatCounter("capsule.component.validated_page_owned_bytes",
                      owned->reservation->bytes());
  }
  return {std::shared_ptr<const ArenaSnapshot>(owned, owned->page.get()),
          found->ordinal, found->component, reservation, owned};
} catch (const std::bad_alloc&) {
  return {};
}
}  // namespace capsule_arena
