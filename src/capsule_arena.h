// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef CAPSULE_ARENA_H_
#define CAPSULE_ARENA_H_

#include <cstdint>
#include <memory>
#include <memory_resource>
#include <optional>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <vector>

namespace capsule_arena {

// Fixed-width little-endian fields. Callers validate the buffer extent.
inline void Put32(char* out, uint32_t value) {
  for (unsigned i = 0; i < 4; ++i)
    out[i] = static_cast<char>(value >> (8 * i));
}
inline void Put64(char* out, uint64_t value) {
  for (unsigned i = 0; i < 8; ++i)
    out[i] = static_cast<char>(value >> (8 * i));
}
inline uint32_t Get32(const char* in) {
  uint32_t value = 0;
  for (unsigned i = 0; i < 4; ++i)
    value |= uint32_t(static_cast<unsigned char>(in[i])) << (8 * i);
  return value;
}
inline uint64_t Get64(const char* in) {
  uint64_t value = 0;
  for (unsigned i = 0; i < 8; ++i)
    value |= uint64_t(static_cast<unsigned char>(in[i])) << (8 * i);
  return value;
}

template <class String>
void Append32(uint32_t value, String* out) {
  char bytes[4];
  Put32(bytes, value);
  out->append(bytes, sizeof(bytes));
}

class AtomPageSet;
class AtomStore;
struct AtomOrigin;

// An ID is meaningful only together with its AtomTable owner. Zero never names
// an atom. Distinct semantic kinds cannot be accidentally interchanged.
template <class Tag>
struct Id {
  uint32_t index = 0;
  explicit operator bool() const { return index != 0; }
  bool operator==(Id other) const { return index == other.index; }
  bool operator!=(Id other) const { return !(*this == other); }
};
#define CAPSULE_ATOM_ID(name) \
  struct name##Tag {};        \
  using name = Id<name##Tag>
CAPSULE_ATOM_ID(NameId);
CAPSULE_ATOM_ID(BindingId);
CAPSULE_ATOM_ID(ScopeId);
CAPSULE_ATOM_ID(RuleId);
CAPSULE_ATOM_ID(InputListId);
CAPSULE_ATOM_ID(CandidateSetId);
CAPSULE_ATOM_ID(ExprId);
CAPSULE_ATOM_ID(PreparedTemplateId);
#undef CAPSULE_ATOM_ID

enum class AtomKind : uint8_t {
  kName,
  kBinding,
  kScope,
  kRule,
  kInputList,
  kCandidateSet,
  kExpr,
  kPreparedTemplate,
};
template <class T>
constexpr AtomKind Kind();
#define CAPSULE_ATOM_KIND(type, kind) \
  template <>                         \
  constexpr AtomKind Kind<type>() {   \
    return AtomKind::kind;            \
  }
CAPSULE_ATOM_KIND(NameId, kName)
CAPSULE_ATOM_KIND(BindingId, kBinding)
CAPSULE_ATOM_KIND(ScopeId, kScope)
CAPSULE_ATOM_KIND(RuleId, kRule)
CAPSULE_ATOM_KIND(InputListId, kInputList)
CAPSULE_ATOM_KIND(CandidateSetId, kCandidateSet)
CAPSULE_ATOM_KIND(ExprId, kExpr)
CAPSULE_ATOM_KIND(PreparedTemplateId, kPreparedTemplate)
#undef CAPSULE_ATOM_KIND

struct GraphRef {
  uint64_t generation = 0;
  uint32_t page = 0;
  uint32_t slot = 0;
  bool operator==(const GraphRef& other) const {
    return generation == other.generation && page == other.page &&
           slot == other.slot;
  }
};

enum class ExportState : uint8_t {
  kInherited,
  kExported,
  kUnexported,
  kExportedAndUnexported
};
struct ScopeBinding {
  BindingId binding;
  ExportState export_state = ExportState::kInherited;
  bool operator==(const ScopeBinding& other) const {
    return binding == other.binding && export_state == other.export_state;
  }
};

struct FrozenScope {
  std::weak_ptr<const void> owner;
  ScopeId root;
  ScopeId id;
  uint64_t variable_epoch = 0;
};

struct ResolutionKey {
  NameId name;
  ScopeId incoming;
  RuleId rule;
  InputListId inputs;
  CandidateSetId candidates;
  uint32_t used_rules = 0;
  uint32_t ownership = 0;
  uint32_t options = 0;
  bool operator<(const ResolutionKey& other) const {
    return std::tie(name.index, incoming.index, rule.index, inputs.index,
                    candidates.index, used_rules, ownership, options) <
           std::tie(other.name.index, other.incoming.index, other.rule.index,
                    other.inputs.index, other.candidates.index,
                    other.used_rules, other.ownership, other.options);
  }
};

// Frozen generations are immutable. A Builder shares its entire base, owns
// only appended atoms, and compares full kind/bytes in digest collision
// buckets. There are no evaluator objects, session symbols, or request pointers
// here.
class AtomTable {
 public:
  AtomTable();
  AtomTable(const AtomTable&) = delete;
  AtomTable& operator=(const AtomTable&) = delete;
  using Digest = uint64_t (*)(std::string_view);
  class Builder;
  template <class T>
  std::string_view Get(T id) const {
    return Get(Kind<T>(), id.index);
  }
  template <class T>
  bool Contains(T id) const {
    return Contains(Kind<T>(), id.index);
  }
  // Lookup never changes the namespace; equality includes kind and all bytes.
  template <class T>
  T FindExact(std::string_view bytes) const {
    return T{Find(layer_.get(), Kind<T>(), bytes, digest_(bytes))};
  }
  uint64_t generation() const { return generation_; }
  uint32_t size() const { return size_; }
  uint32_t depth() const { return depth_; }
  size_t payload_bytes() const { return payload_bytes_; }
  // Presence alone does not verify the owner amount or preallocation.
  bool CapacityOwnersPresent() const;
  bool MappedCapacityInBudget(const void* budget) const;
  size_t TrackedAllocationPeak() const;
  // Capacity charge for the default libc++ containers. A missing packed
  // backing receipt or arithmetic/budget failure refuses the estimate.
  std::optional<size_t> OwnedCapacityBound(size_t limit) const;
  // Charge each surviving layer once while retaining a separate charge for
  // every table owner. Unknown packed origins refuse the estimate.
  static std::optional<size_t> SurvivingCapacityBound(
      const std::vector<const AtomTable*>& tables,
      size_t limit);
  // Preserve the checked graph layer and rebuild the suffix at identical
  // typed ordinals. other_live_charge covers all other retained owners.
  std::shared_ptr<const AtomTable> CompactSuffix(
      const std::shared_ptr<const AtomTable>& graph_base,
      size_t other_live_charge,
      size_t budget) const;
  // Ordered export retains the owner; returned views remain valid while the
  // AtomTable is alive. IDs are 1-based and preserve their semantic kind.
  bool At(uint32_t id, AtomKind* kind, std::string_view* bytes) const;
  // Requires the actual immutable base layer. Builders only append above its
  // last ordinal, so its typed prefix is unchanged. Unrelated tables fail.
  bool Extends(const AtomTable& base) const;
  std::string Encode() const;
  bool EncodeTo(std::pmr::string* output) const;
  static std::shared_ptr<const AtomTable> Decode(std::string_view bytes);

 private:
  template <class String>
  bool EncodeInto(String* output, std::pmr::memory_resource* storage) const;
  struct Atom {
    Atom(AtomKind value, std::string_view text, std::pmr::memory_resource* r)
        : kind(value), bytes(text, r) {}
    AtomKind kind;
    std::pmr::string bytes;
  };
  struct AtomView {
    AtomKind kind;
    std::string_view bytes;
  };
  struct Layer {
    explicit Layer(std::shared_ptr<std::pmr::memory_resource> memory = {})
        : resource(std::move(memory)),
          atoms(resource ? resource.get() : std::pmr::get_default_resource()),
          buckets(resource ? resource.get() : std::pmr::get_default_resource()),
          mapped_packed_atoms(resource ? resource.get()
                                       : std::pmr::get_default_resource()),
          mapped_packed_index(resource ? resource.get()
                                       : std::pmr::get_default_resource()) {}
    std::shared_ptr<const Layer> base;
    // A committed append owns its publication even after the outer table is
    // replaced and a descendant retains only this layer.
    std::shared_ptr<const void> publication_lease;
    std::shared_ptr<void> capacity_owner;
    std::shared_ptr<std::pmr::memory_resource> resource;
    uint32_t start = 1;
    std::pmr::vector<Atom> atoms;
    std::pmr::unordered_map<uint64_t, std::pmr::vector<uint32_t>> buckets;
    std::pmr::vector<AtomView> mapped_packed_atoms;
    std::pmr::vector<uint32_t> mapped_packed_index;
    bool mapped_packed = false;
    AtomView* PackedAtoms() {
      return mapped_packed ? mapped_packed_atoms.data() : packed_atoms.get();
    }
    const AtomView* PackedAtoms() const {
      return mapped_packed ? mapped_packed_atoms.data() : packed_atoms.get();
    }
    uint32_t* PackedIndex() {
      return mapped_packed ? mapped_packed_index.data() : packed_index.get();
    }
    const uint32_t* PackedIndex() const {
      return mapped_packed ? mapped_packed_index.data() : packed_index.get();
    }
    std::unique_ptr<AtomView[]> packed_atoms;
    std::unique_ptr<uint32_t[]> packed_index;
    size_t packed_count = 0;
    size_t packed_index_slots = 0;
    std::shared_ptr<const void> packed_owner;
    // Acquisition's checked capacity includes this backing and both indexes.
    // Zero means that this owner has no auditable capacity receipt.
    size_t packed_owned_capacity = 0;
    std::optional<size_t> CapacityBound(size_t limit) const;
  };
  friend class AtomPageSet;
  friend class AtomStore;
  static std::shared_ptr<const AtomTable> FromPacked(
      std::unique_ptr<AtomView[]> atoms,
      size_t atom_count,
      std::shared_ptr<const void> owner,
      uint64_t generation,
      size_t payload_bytes,
      size_t index_slots,
      size_t owned_capacity,
      Digest digest,
      std::shared_ptr<void> capacity_owner);
  static std::shared_ptr<const AtomTable> FromPackedMapped(
      std::pmr::vector<AtomView> atoms,
      std::shared_ptr<const void> owner,
      uint64_t generation,
      size_t payload_bytes,
      size_t index_slots,
      size_t owned_capacity,
      Digest digest,
      std::shared_ptr<void> capacity_owner,
      std::shared_ptr<std::pmr::memory_resource> resource);
  std::string_view Get(AtomKind kind, uint32_t id) const;
  bool Contains(AtomKind kind, uint32_t id) const;
  static uint32_t Find(const Layer* layer,
                       AtomKind kind,
                       std::string_view bytes,
                       uint64_t digest);
  std::shared_ptr<const Layer> layer_;
  Digest digest_;
  uint64_t generation_ = 0;
  uint32_t size_ = 0;
  size_t payload_bytes_ = 0;
  uint32_t depth_ = 0;
  std::shared_ptr<const AtomOrigin> checked_origin_;
};

class AtomTable::Builder {
 public:
  explicit Builder(std::shared_ptr<const AtomTable> base = nullptr,
                   size_t payload_limit = 128 * 1024 * 1024,
                   Digest digest = nullptr,
                   std::shared_ptr<void> capacity_owner = {},
                   std::shared_ptr<std::pmr::memory_resource> resource = {});
  Builder(const Builder&) = delete;
  Builder& operator=(const Builder&) = delete;
  Builder(Builder&&) = default;
  Builder& operator=(Builder&&) = default;
  bool HasCapacityResource() const {
    return layer_ && layer_->capacity_owner && layer_->resource;
  }
  std::optional<size_t> OwnedCapacityBound(size_t limit) const;
  // Lookup only: unlike Intern, a miss never changes the builder namespace.
  template <class T>
  T FindExact(std::string_view bytes) const {
    return layer_ ? T{Find(layer_.get(), Kind<T>(), bytes, digest_(bytes))}
                  : T{};
  }
  template <class T>
  T Intern(std::string_view bytes) {
    return T{Intern(Kind<T>(), bytes)};
  }
  template <class T>
  std::optional<std::string_view> Read(T id) const {
    return Get(Kind<T>(), id.index);
  }
  // A fixed-depth persistent radix map gives canonical structural identity
  // independent of insertion order. One binding changes at most 33 atoms.
  // A zero root is the empty scope; a zero binding removes the entry only
  // when its export state is inherited. Undefined is a nonzero BindingId.
  std::optional<ScopeId> BindScope(ScopeId base,
                                   NameId name,
                                   ScopeBinding binding);
  std::optional<ScopeBinding> LookupScope(ScopeId scope, NameId name) const;
  // Freeze consumes the builder. A failed/second freeze produces no owner.
  std::shared_ptr<const AtomTable> Freeze(uint64_t generation);

 private:
  uint32_t Intern(AtomKind kind, std::string_view bytes);
  std::optional<std::string_view> Get(AtomKind kind, uint32_t index) const;
  std::optional<ScopeId> UpdateScope(ScopeId base,
                                     uint32_t name,
                                     ScopeBinding binding,
                                     unsigned depth);
  std::shared_ptr<const AtomTable> base_;
  std::shared_ptr<Layer> layer_;
  std::shared_ptr<AtomTable> preallocated_table_;
  Digest digest_;
  size_t payload_limit_;
  size_t payload_bytes_;
};

}  // namespace capsule_arena
#endif
