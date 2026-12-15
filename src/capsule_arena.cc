// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include "capsule_arena.h"
#include "capsule_component_snapshot.h"

#include <cstring>
#include <limits>

#include "graph_optimization.h"

namespace capsule_arena {
std::string AtomTable::Encode() const {
  std::string out;
  if (!EncodeInto(&out, std::pmr::new_delete_resource()))
    return {};
  return out;
}

bool AtomTable::EncodeTo(std::pmr::string* output) const try {
  return output && EncodeInto(output, output->get_allocator().resource());
} catch (const std::bad_alloc&) {
  return false;
}

template <class String>
bool AtomTable::EncodeInto(String* output,
                           std::pmr::memory_resource* storage) const {
  constexpr size_t kLimit = 8 * 1024 * 1024;
  std::pmr::vector<const Layer*> layers(storage);
  for (const Layer* layer = layer_.get(); layer; layer = layer->base.get())
    layers.push_back(layer);
  output->clear();
  auto field = [&](std::string_view bytes) {
    if (output->size() > kLimit - 8 ||
        bytes.size() > kLimit - 8 - output->size())
      return false;
    AppendGraphString(bytes, output);
    return true;
  };
  if (!field("arena-atoms-v1"))
    return false;
  auto append = [&](AtomKind kind, std::string_view bytes) {
    const char value = static_cast<char>('0' + static_cast<int>(kind));
    return field(std::string_view(&value, 1)) && field(bytes);
  };
  for (auto it = layers.rbegin(); it != layers.rend(); ++it) {
    const Layer* layer = *it;
    if (layer->PackedAtoms()) {
      for (size_t i = 0; i < layer->packed_count; ++i)
        if (!append(layer->PackedAtoms()[i].kind,
                    layer->PackedAtoms()[i].bytes))
          return false;
    } else {
      for (const auto& atom : layer->atoms)
        if (!append(atom.kind, atom.bytes))
          return false;
    }
  }
  return true;
}

std::shared_ptr<const AtomTable> AtomTable::Decode(std::string_view bytes) {
  if (bytes.size() > 8 * 1024 * 1024)
    return {};
  std::string_view schema;
  if (!ConsumeGraphStringView(&bytes, &schema) || schema != "arena-atoms-v1")
    return {};
  Builder builder(nullptr, 8 * 1024 * 1024);
  uint32_t expected = 0;
  while (!bytes.empty()) {
    std::string_view kind, value;
    if (!ConsumeGraphStringView(&bytes, &kind) || kind.size() != 1 ||
        kind[0] < '0' || kind[0] > '7' ||
        !ConsumeGraphStringView(&bytes, &value) || expected == UINT32_MAX)
      return {};
    uint32_t id = 0;
    switch (kind[0]) {
      case '0':
        id = builder.Intern<NameId>(value).index;
        break;
      case '1':
        id = builder.Intern<BindingId>(value).index;
        break;
      case '2':
        id = builder.Intern<ScopeId>(value).index;
        break;
      case '3':
        id = builder.Intern<RuleId>(value).index;
        break;
      case '4':
        id = builder.Intern<InputListId>(value).index;
        break;
      case '5':
        id = builder.Intern<CandidateSetId>(value).index;
        break;
      case '6':
        id = builder.Intern<ExprId>(value).index;
        break;
      case '7':
        id = builder.Intern<PreparedTemplateId>(value).index;
        break;
    }
    if (id != ++expected)
      return {};
  }
  return builder.Freeze(1);
}
namespace {}  // namespace
AtomTable::AtomTable() : digest_(GraphHash) {}

uint32_t AtomTable::Find(const Layer* layer,
                         AtomKind kind,
                         std::string_view bytes,
                         uint64_t digest) {
  for (; layer; layer = layer->base.get()) {
    if (layer->packed_index_slots) {
      size_t index = digest & (layer->packed_index_slots - 1);
      // Insertion rejects displacement greater than 4096. No deletions occur,
      // so a longer occupied cluster cannot contain this key farther away.
      for (size_t n = 0; n < layer->packed_index_slots && n <= 4096; ++n) {
        uint32_t entry = layer->PackedIndex()[index];
        if (!entry)
          break;
        const auto& atom = layer->PackedAtoms()[entry - 1];
        if (atom.kind == kind && atom.bytes == bytes)
          return layer->start + entry - 1;
        index = (index + 1) & (layer->packed_index_slots - 1);
      }
      continue;
    }
    auto bucket = layer->buckets.find(digest);
    if (bucket == layer->buckets.end())
      continue;
    for (uint32_t slot : bucket->second) {
      const auto& atom = layer->atoms[slot];
      if (atom.kind == kind && atom.bytes == bytes)
        return layer->start + slot;
    }
  }
  return 0;
}

std::string_view AtomTable::Get(AtomKind kind, uint32_t id) const {
  AtomKind found;
  std::string_view bytes;
  return At(id, &found, &bytes) && found == kind ? bytes : std::string_view();
}

bool AtomTable::Contains(AtomKind kind, uint32_t id) const {
  AtomKind found;
  std::string_view bytes;
  return At(id, &found, &bytes) && found == kind;
}

bool AtomTable::At(uint32_t id, AtomKind* kind, std::string_view* bytes) const {
  if (!kind || !bytes)
    return false;
  if (!id || id > size_)
    return false;
  for (const Layer* layer = layer_.get(); layer; layer = layer->base.get()) {
    if (id < layer->start)
      continue;
    size_t slot = id - layer->start;
    if (layer->PackedAtoms()) {
      if (slot >= layer->packed_count)
        return false;
      *kind = layer->PackedAtoms()[slot].kind;
      *bytes = layer->PackedAtoms()[slot].bytes;
      return true;
    }
    if (slot >= layer->atoms.size())
      return false;
    *kind = layer->atoms[slot].kind;
    *bytes = layer->atoms[slot].bytes;
    return true;
  }
  return false;
}

bool AtomTable::Extends(const AtomTable& base) const {
  if (size_ < base.size_ || generation_ < base.generation_ || !base.layer_)
    return false;
  const Layer* ancestor = layer_.get();
  while (ancestor && ancestor != base.layer_.get())
    ancestor = ancestor->base.get();
  if (!ancestor)
    return false;
  return true;
}

size_t AtomTable::TrackedAllocationPeak() const {
  size_t peak = 0;
  for (const Layer* layer = layer_.get(); layer; layer = layer->base.get()) {
    const auto* resource =
        dynamic_cast<ReservationMemoryResource*>(layer->resource.get());
    const auto* mapped =
        dynamic_cast<MappedReservationMemoryResource*>(layer->resource.get());
    const size_t amount = resource ? resource->peak_requested_bytes()
                          : mapped ? mapped->peak_requested_bytes()
                                   : 0;
    if (amount > SIZE_MAX - peak)
      return SIZE_MAX;
    peak += amount;
  }
  return peak;
}
bool AtomTable::CapacityOwnersPresent() const {
  if (!layer_)
    return false;
  for (const Layer* layer = layer_.get(); layer; layer = layer->base.get())
    if (!layer->capacity_owner)
      return false;
  return true;
}

bool AtomTable::MappedCapacityInBudget(const void* budget) const {
  if (!budget || !layer_)
    return false;
  for (const Layer* layer = layer_.get(); layer; layer = layer->base.get()) {
    const auto* resource = dynamic_cast<const MappedReservationMemoryResource*>(
        layer->resource.get());
    if ((layer->packed_owner && !layer->mapped_packed) || !resource ||
        !resource->MatchesOwnerAndBudget(layer->capacity_owner.get(), budget))
      return false;
  }
  return true;
}

std::optional<size_t> AtomTable::Layer::CapacityBound(size_t limit) const {
  size_t total = 0;
  const auto add = [&](size_t count, size_t unit) {
    if (count > (limit - total) / unit)
      return false;
    total += count * unit;
    return true;
  };
  const auto* mapped =
      dynamic_cast<const MappedReservationMemoryResource*>(resource.get());
  if (mapped) {
    if (!add(mapped->reserved_bytes(), 1))
      return {};
  } else if (packed_owner) {
    if (!packed_owned_capacity || !add(packed_owned_capacity, 1))
      return {};
  } else {
    if (!add(atoms.capacity(), sizeof(Atom)) ||
        !add(buckets.bucket_count(), 2 * sizeof(void*)) ||
        !add(buckets.size(), sizeof(decltype(buckets)::value_type) + 128))
      return {};
    for (const auto& atom : atoms)
      if (!add(atom.bytes.capacity(), 1) || !add(1, 128))
        return {};
    for (const auto& bucket : buckets)
      if (!add(bucket.second.capacity(), sizeof(uint32_t)) || !add(1, 128))
        return {};
  }
  return total;
}

std::optional<size_t> AtomTable::OwnedCapacityBound(size_t limit) const {
  // Table and layer objects, including shared allocation control blocks.
  size_t total = 4096;
  if (total > limit)
    return {};
  for (const Layer* layer = layer_.get(); layer; layer = layer->base.get()) {
    if (512 > limit - total)
      return {};
    const auto charge = layer->CapacityBound(limit - total - 512);
    if (!charge)
      return {};
    total += *charge + 512;
  }
  return total;
}

std::optional<size_t> AtomTable::SurvivingCapacityBound(
    const std::vector<const AtomTable*>& tables,
    size_t limit) {
  constexpr size_t kLayerLimit = 8192;
  size_t total = 0;
  auto add = [&](size_t count, size_t unit) {
    if (unit && count > (limit - total) / unit)
      return false;
    total += count * unit;
    return true;
  };
  // Charge the exact bounded scratch before allocation.
  if (!add(kLayerLimit, sizeof(const Layer*)) || !add(1, 512))
    return {};
  std::vector<const Layer*> seen;
  seen.reserve(kLayerLimit);
  for (const AtomTable* table : tables) {
    if (!table || table->checked_origin_ || !add(1, 4096))
      return {};
    for (const Layer* layer = table->layer_.get(); layer;
         layer = layer->base.get()) {
      if (std::find(seen.begin(), seen.end(), layer) != seen.end())
        continue;
      if (layer->resource || layer->capacity_owner ||
          layer->publication_lease || seen.size() == kLayerLimit ||
          !add(1, 512))
        return {};
      seen.push_back(layer);
      const auto charge = layer->CapacityBound(limit - total);
      if (!charge)
        return {};
      total += *charge;
    }
  }
  return total;
}

std::shared_ptr<const AtomTable> AtomTable::CompactSuffix(
    const std::shared_ptr<const AtomTable>& graph_base,
    size_t other_live_charge,
    size_t budget) const {
  if (!graph_base || !Extends(*graph_base) || graph_base->depth_ >= 63 ||
      other_live_charge > budget || size_ <= graph_base->size_)
    return {};
  const auto self_charge = OwnedCapacityBound(budget - other_live_charge);
  if (!self_charge)
    return {};
  const size_t live_charge = other_live_charge + *self_charge;
  const size_t count = size_ - graph_base->size_;
  size_t bytes = 0;
  for (uint64_t id = uint64_t{graph_base->size_} + 1; id <= size_; ++id) {
    AtomKind kind;
    std::string_view value;
    if (!At(static_cast<uint32_t>(id), &kind, &value) ||
        value.size() > budget - bytes)
      return {};
    bytes += value.size();
  }
  size_t slots = 1;
  if (count > std::numeric_limits<size_t>::max() / 2)
    return {};
  while (slots < count * 2) {
    if (slots > std::numeric_limits<size_t>::max() / 2)
      return {};
    slots *= 2;
  }
  size_t extra = 4096;
  auto charge = [&](size_t amount, size_t unit) {
    if (unit && amount > (budget - live_charge - extra) / unit)
      return false;
    extra += amount * unit;
    return true;
  };
  if (extra > budget - live_charge || !charge(bytes, 1) ||
      !charge(count, sizeof(AtomView)) || !charge(slots, sizeof(uint32_t)))
    return {};
  try {
    auto layer = std::make_shared<Layer>();
    auto storage = std::shared_ptr<char[]>(new char[bytes ? bytes : 1]);
    layer->base = graph_base->layer_;
    layer->start = graph_base->size_ + 1;
    layer->packed_atoms = std::make_unique<AtomView[]>(count);
    layer->packed_index = std::make_unique<uint32_t[]>(slots);
    layer->packed_count = count;
    layer->packed_index_slots = slots;
    layer->packed_owner = std::shared_ptr<const void>(storage, storage.get());
    layer->packed_owned_capacity = extra;
    size_t offset = 0;
    for (size_t i = 0; i < count; ++i) {
      AtomKind kind;
      std::string_view value;
      const auto ordinal = static_cast<uint32_t>(layer->start + i);
      if (!At(ordinal, &kind, &value) ||
          Find(layer.get(), kind, value, digest_(value)))
        return {};
      if (!value.empty())
        std::memcpy(storage.get() + offset, value.data(), value.size());
      layer->packed_atoms[i] = {kind, {storage.get() + offset, value.size()}};
      offset += value.size();
      size_t slot = digest_(value) & (slots - 1), probes = 0;
      while (layer->packed_index[slot]) {
        if (++probes > 4096)
          return {};
        slot = (slot + 1) & (slots - 1);
      }
      layer->packed_index[slot] = static_cast<uint32_t>(i + 1);
    }
    auto result = std::make_shared<AtomTable>();
    result->layer_ = std::move(layer);
    result->digest_ = digest_;
    result->generation_ = generation_;
    result->size_ = size_;
    result->payload_bytes_ = payload_bytes_;
    result->depth_ = graph_base->depth_ + 1;
    for (uint64_t id = 1; id <= size_; ++id) {
      AtomKind a, b;
      std::string_view left, right;
      if (!At(static_cast<uint32_t>(id), &a, &left) ||
          !result->At(static_cast<uint32_t>(id), &b, &right) || a != b ||
          left != right)
        return {};
    }
    return result;
  } catch (const std::bad_alloc&) {
    return {};
  }
}

std::shared_ptr<const AtomTable> AtomTable::FromPacked(
    std::unique_ptr<AtomView[]> atoms,
    size_t atom_count,
    std::shared_ptr<const void> owner,
    uint64_t generation,
    size_t payload_bytes,
    size_t index_slots,
    size_t owned_capacity,
    Digest digest,
    std::shared_ptr<void> capacity_owner) {
  if (!owner || !generation || atom_count > UINT32_MAX ||
      atom_count > std::numeric_limits<size_t>::max() / 2 ||
      (index_slots && (index_slots & (index_slots - 1))) ||
      (atom_count && (!atoms || index_slots < atom_count * 2)))
    return {};
  auto layer = std::make_shared<Layer>();
  layer->packed_atoms = std::move(atoms);
  layer->packed_count = atom_count;
  layer->packed_owner = std::move(owner);
  layer->capacity_owner = std::move(capacity_owner);
  layer->packed_owned_capacity = owned_capacity;
  layer->packed_index = std::make_unique<uint32_t[]>(index_slots);
  layer->packed_index_slots = index_slots;
  Digest actual_digest = digest ? digest : GraphHash;
  for (size_t i = 0; i < layer->packed_count; ++i) {
    const auto& atom = layer->packed_atoms[i];
    size_t index = actual_digest(atom.bytes) & (index_slots - 1);
    size_t probes = 0;
    while (layer->packed_index[index]) {
      if (++probes > 4096)
        return {};
      const auto& previous =
          layer->packed_atoms[layer->packed_index[index] - 1];
      if (previous.kind == atom.kind && previous.bytes == atom.bytes)
        return {};
      index = (index + 1) & (index_slots - 1);
    }
    layer->packed_index[index] = static_cast<uint32_t>(i + 1);
  }
  auto table = std::make_shared<AtomTable>();
  table->layer_ = std::move(layer);
  table->generation_ = generation;
  table->size_ = table->layer_->packed_count;
  table->payload_bytes_ = payload_bytes;
  table->depth_ = 1;
  table->digest_ = actual_digest;
  return table;
}

std::shared_ptr<const AtomTable> AtomTable::FromPackedMapped(
    std::pmr::vector<AtomView> atoms,
    std::shared_ptr<const void> owner,
    uint64_t generation,
    size_t payload_bytes,
    size_t index_slots,
    size_t owned_capacity,
    Digest digest,
    std::shared_ptr<void> capacity_owner,
    std::shared_ptr<std::pmr::memory_resource> resource) {
  const size_t atom_count = atoms.size();
  if (!resource || atoms.get_allocator().resource() != resource.get() ||
      !owner || !capacity_owner || !generation || atom_count > UINT32_MAX ||
      atom_count > std::numeric_limits<size_t>::max() / 2 ||
      (index_slots && (index_slots & (index_slots - 1))) ||
      (atom_count && index_slots < atom_count * 2))
    return {};
  auto layer = std::allocate_shared<Layer>(
      SharedResourceAllocator<Layer>(resource), resource);
  layer->mapped_packed = true;
  layer->mapped_packed_atoms = std::move(atoms);
  layer->mapped_packed_index.resize(index_slots);
  layer->packed_count = atom_count;
  layer->packed_owner = std::move(owner);
  layer->capacity_owner = std::move(capacity_owner);
  layer->packed_owned_capacity = owned_capacity;
  layer->packed_index_slots = index_slots;
  Digest actual_digest = digest ? digest : GraphHash;
  for (size_t i = 0; i < atom_count; ++i) {
    const auto& atom = layer->mapped_packed_atoms[i];
    size_t index = actual_digest(atom.bytes) & (index_slots - 1), probes = 0;
    while (layer->mapped_packed_index[index]) {
      if (++probes > 4096)
        return {};
      const auto& previous =
          layer->mapped_packed_atoms[layer->mapped_packed_index[index] - 1];
      if (previous.kind == atom.kind && previous.bytes == atom.bytes)
        return {};
      index = (index + 1) & (index_slots - 1);
    }
    layer->mapped_packed_index[index] = static_cast<uint32_t>(i + 1);
  }
  auto table = std::allocate_shared<AtomTable>(
      SharedResourceAllocator<AtomTable>(resource));
  table->layer_ = std::move(layer);
  table->generation_ = generation;
  table->size_ = static_cast<uint32_t>(atom_count);
  table->payload_bytes_ = payload_bytes;
  table->depth_ = 1;
  table->digest_ = actual_digest;
  return table;
}
AtomTable::Builder::Builder(std::shared_ptr<const AtomTable> base,
                            size_t payload_limit,
                            Digest digest,
                            std::shared_ptr<void> capacity_owner,
                            std::shared_ptr<std::pmr::memory_resource> resource)
    : base_(std::move(base)),
      layer_(resource && dynamic_cast<MappedReservationMemoryResource*>(
                             resource.get())
                 ? std::allocate_shared<Layer>(
                       SharedResourceAllocator<Layer>(resource),
                       resource)
                 : std::make_shared<Layer>(std::move(resource))),
      digest_(base_    ? base_->digest_
              : digest ? digest
                       : GraphHash),
      payload_limit_(payload_limit),
      payload_bytes_(base_ ? base_->payload_bytes_ : 0) {
  layer_->capacity_owner = std::move(capacity_owner);
  if (layer_->resource &&
      dynamic_cast<MappedReservationMemoryResource*>(layer_->resource.get()))
    preallocated_table_ = std::allocate_shared<AtomTable>(
        SharedResourceAllocator<AtomTable>(layer_->resource));
  if (base_) {
    layer_->base = base_->layer_;
    layer_->start = base_->size_ + 1;
    // Bound lookup/destruction depth. Compaction must create a new namespace;
    // it cannot renumber IDs beneath existing readers.
    if (base_->depth_ >= 64 || base_->size_ == UINT32_MAX ||
        base_->payload_bytes_ > payload_limit_)
      layer_.reset();
  }
}

std::optional<size_t> AtomTable::Builder::OwnedCapacityBound(
    size_t limit) const {
  if (!layer_)
    return {};
  const size_t overhead = dynamic_cast<const MappedReservationMemoryResource*>(
                              layer_->resource.get())
                              ? 0
                              : 4096;
  if (overhead > limit)
    return {};
  const auto layer = layer_->CapacityBound(limit - overhead);
  if (!layer)
    return {};
  const size_t total = overhead + *layer;
  if (!base_)
    return total;
  const auto base = base_->OwnedCapacityBound(limit - total);
  if (!base)
    return {};
  return total + *base;
}

uint32_t AtomTable::Builder::Intern(AtomKind kind, std::string_view bytes) {
  if (!layer_)
    return 0;
  const uint64_t digest = digest_(bytes);
  if (uint32_t id = Find(layer_.get(), kind, bytes, digest))
    return id;
  if (payload_bytes_ > payload_limit_ ||
      bytes.size() > payload_limit_ - payload_bytes_ ||
      layer_->atoms.size() > UINT32_MAX - layer_->start)
    return 0;
  const uint32_t slot = static_cast<uint32_t>(layer_->atoms.size());
  try {
    layer_->atoms.emplace_back(kind, bytes,
                               layer_->resource
                                   ? layer_->resource.get()
                                   : std::pmr::get_default_resource());
  } catch (const std::bad_alloc&) {
    if (layer_->resource)
      return 0;
    throw;
  }
  try {
    layer_->buckets[digest].push_back(slot);
  } catch (...) {
    layer_->atoms.pop_back();
    const auto bucket = layer_->buckets.find(digest);
    if (bucket != layer_->buckets.end() && bucket->second.empty())
      layer_->buckets.erase(bucket);
    if (layer_->resource) {
      try {
        throw;
      } catch (const std::bad_alloc&) {
        return 0;
      }
    }
    throw;
  }
  payload_bytes_ += bytes.size();
  return layer_->start + slot;
}

std::shared_ptr<const AtomTable> AtomTable::Builder::Freeze(
    uint64_t generation) {
  if (!layer_ || !generation || (base_ && generation <= base_->generation_))
    return nullptr;
  if (base_ && layer_->atoms.empty()) {
    layer_.reset();
    return base_;
  }
  auto table = preallocated_table_ ? std::move(preallocated_table_)
                                   : std::make_shared<AtomTable>();
  table->size_ = layer_->start - 1 + layer_->atoms.size();
  table->generation_ = generation;
  table->digest_ = digest_;
  table->payload_bytes_ = payload_bytes_;
  table->depth_ = base_ ? base_->depth_ + 1 : 1;
  table->layer_ = std::move(layer_);
  return table;
}

std::optional<std::string_view> AtomTable::Builder::Get(AtomKind kind,
                                                        uint32_t index) const {
  if (!index || !layer_)
    return {};
  for (const Layer* layer = layer_.get(); layer; layer = layer->base.get()) {
    if (index < layer->start)
      continue;
    const size_t slot = index - layer->start;
    if (layer->PackedAtoms()) {
      if (slot >= layer->packed_count ||
          layer->PackedAtoms()[slot].kind != kind)
        return {};
      return layer->PackedAtoms()[slot].bytes;
    }
    if (slot >= layer->atoms.size() || layer->atoms[slot].kind != kind)
      return {};
    return std::string_view(layer->atoms[slot].bytes);
  }
  return {};
}

std::optional<ScopeId> AtomTable::Builder::BindScope(ScopeId base,
                                                     NameId name,
                                                     ScopeBinding binding) {
  if (!Get(AtomKind::kName, name.index) ||
      (binding.binding && !Get(AtomKind::kBinding, binding.binding.index)) ||
      binding.export_state > ExportState::kExportedAndUnexported)
    return {};
  return UpdateScope(base, name.index, binding, 0);
}

std::optional<ScopeId> AtomTable::Builder::UpdateScope(ScopeId base,
                                                       uint32_t name,
                                                       ScopeBinding binding,
                                                       unsigned depth) {
  auto old = base ? Get(AtomKind::kScope, base.index) : std::nullopt;
  if (base && !old)
    return {};
  if (depth == 32) {
    if (old && (old->size() != 6 || (*old)[0] != 'l'))
      return {};
    if (!binding.binding && binding.export_state == ExportState::kInherited)
      return ScopeId{};
    std::string leaf(1, 'l');
    Append32(binding.binding.index, &leaf);
    leaf.push_back(static_cast<char>(binding.export_state));
    ScopeId id = Intern<ScopeId>(leaf);
    return id ? std::optional<ScopeId>(id) : std::nullopt;
  }
  uint32_t children[2] = {};
  if (old) {
    if (old->size() != 9 || (*old)[0] != 'b')
      return {};
    children[0] = Get32(old->data() + 1);
    children[1] = Get32(old->data() + 5);
  }
  const unsigned side = (name >> (31 - depth)) & 1;
  auto updated = UpdateScope(ScopeId{children[side]}, name, binding, depth + 1);
  if (!updated)
    return {};
  children[side] = updated->index;
  if (!children[0] && !children[1])
    return ScopeId{};
  std::string branch(1, 'b');
  Append32(children[0], &branch);
  Append32(children[1], &branch);
  ScopeId id = Intern<ScopeId>(branch);
  return id ? std::optional<ScopeId>(id) : std::nullopt;
}

std::optional<ScopeBinding> AtomTable::Builder::LookupScope(ScopeId scope,
                                                            NameId name) const {
  if (!Get(AtomKind::kName, name.index))
    return {};
  for (unsigned depth = 0; depth <= 32; ++depth) {
    if (!scope)
      return ScopeBinding{};
    auto atom = Get(AtomKind::kScope, scope.index);
    if (!atom)
      return {};
    const std::string_view bytes = *atom;
    if (depth == 32) {
      if (bytes.size() != 6 || bytes[0] != 'l' ||
          static_cast<uint8_t>(bytes[5]) >
              static_cast<uint8_t>(ExportState::kExportedAndUnexported))
        return {};
      BindingId binding{Get32(bytes.data() + 1)};
      if (binding && !Get(AtomKind::kBinding, binding.index))
        return {};
      return ScopeBinding{binding, static_cast<ExportState>(bytes[5])};
    }
    if (bytes.size() != 9 || bytes[0] != 'b')
      return {};
    const unsigned side = (name.index >> (31 - depth)) & 1;
    scope = ScopeId{Get32(bytes.data() + (side ? 5 : 1))};
  }
  return {};
}
}  // namespace capsule_arena
