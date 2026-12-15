// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef CAPSULE_COMPONENT_SNAPSHOT_H_
#define CAPSULE_COMPONENT_SNAPSHOT_H_

#include <functional>
#include <memory>
#include <memory_resource>
#include <mutex>
#include <new>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "capsule_arena_snapshot.h"

namespace capsule_arena {

class MappedReservationMemoryResource;

// Each page is a complete weakly connected component. The page loader must
// verify that the named page and index have the same committed generation
// owner; an untrusted pathname or checksum is not sufficient authority.
class ComponentSnapshot
    : public std::enable_shared_from_this<ComponentSnapshot> {
  struct PageOwner;

 public:
  struct Budget;
  struct Reservation {
    Reservation() = default;
    Reservation(const Reservation&) = delete;
    Reservation& operator=(const Reservation&) = delete;
    ~Reservation();
    bool Reduce(size_t retained);
    bool ReleaseBytes(size_t bytes);
    bool Grow(size_t extra);
    bool GrowWithin(size_t extra, size_t limit);
    std::shared_ptr<Reservation> Split(size_t amount);
    bool SealAgainstTransfer(size_t growth_limit = SIZE_MAX);
    bool IsSealedForBudget(const void* candidate) const;
    bool BelongsToBudget(const void* candidate) const;
    static bool TransferAll(const std::shared_ptr<Reservation>* reservations,
                            size_t count,
                            const std::shared_ptr<Budget>& expected,
                            const std::shared_ptr<Budget>& destination);
    std::shared_ptr<Reservation> ReserveSibling(size_t bytes) const;
    size_t bytes() const;

   private:
    friend struct Budget;
    friend class ComponentSnapshot;
    friend class MappedReservationMemoryResource;
    friend void* AllocateBudgetMapping(const std::shared_ptr<Reservation>&,
                                       size_t,
                                       size_t,
                                       size_t);
    friend void ReleaseBudgetMapping(const std::shared_ptr<Reservation>&,
                                     void*,
                                     size_t,
                                     size_t);
    bool BeginBorrow(const void* expected_budget);
    void EndBorrow();
    bool BeginResource(size_t maximum);
    bool GrowResource(size_t extra, size_t maximum);
    bool ReleaseResource(size_t bytes);
    mutable std::mutex mutex;
    std::shared_ptr<Budget> budget;
    size_t amount = 0;
    size_t growth_limit = SIZE_MAX;
    bool nontransferable = false;
    bool borrowed = false;
    bool resource_managed = false;
  };
  struct Budget : public std::enable_shared_from_this<Budget> {
    explicit Budget(size_t maximum, std::shared_ptr<Budget> parent_budget = {})
        : limit(maximum), parent(std::move(parent_budget)) {
      if (parent && parent->parent)
        throw std::invalid_argument("nested budget parent");
    }
    std::shared_ptr<Reservation> Reserve(size_t maximum) {
      return MakeReservation(Claim(maximum, false));
    }
    std::shared_ptr<Reservation> ReserveExact(size_t amount) {
      return MakeReservation(Claim(amount, true));
    }
    size_t retained_bytes() const;

   private:
    friend struct Reservation;
    template <class Function>
    auto Locked(Function&& function) -> decltype(function()) {
      if (parent) {
        std::scoped_lock lock(mutex, parent->mutex);
        return function();
      }
      std::lock_guard<std::mutex> lock(mutex);
      return function();
    }
    size_t Claim(size_t maximum, bool exact);
    bool TryGrow(size_t amount) { return Claim(amount, true) == amount; }
    std::shared_ptr<Reservation> MakeReservation(size_t amount);
    void Release(size_t amount);
    mutable std::mutex mutex;
    size_t limit;
    size_t used = 0;
    const std::shared_ptr<Budget> parent;
  };
  struct Bundle {
    explicit Bundle(
        std::pmr::memory_resource* resource = std::pmr::get_default_resource())
        : index(resource), pages(resource) {}
    explicit Bundle(std::shared_ptr<std::pmr::memory_resource> resource)
        : owner(std::move(resource)), index(owner.get()), pages(owner.get()) {}
    std::shared_ptr<std::pmr::memory_resource> owner;
    std::pmr::string index;
    std::pmr::vector<std::pmr::string> pages;
  };
  struct Lease {
    std::shared_ptr<const ArenaSnapshot> page;
    uint32_t ordinal = 0;
    uint32_t component = 0;
    std::weak_ptr<Reservation> page_charge;
    std::weak_ptr<PageOwner> owner;
  };
  class Source {
   public:
    virtual ~Source() = default;
    virtual size_t size() const = 0;
    virtual size_t owned_bytes() const { return 0; }
    virtual bool Read(char* output, size_t size) = 0;
  };
  using Loader = std::function<std::unique_ptr<Source>(uint32_t, size_t)>;
  using RetainDraft =
      std::function<bool(uint32_t, std::string_view, const uint32_t*, size_t)>;
  static bool Build(
      const GraphPages& graph,
      size_t budget,
      Bundle* bundle,
      const RetainDraft& retain = {},
      bool compact_namespace = false,
      std::pmr::memory_resource* scratch = std::pmr::get_default_resource());

  static std::shared_ptr<const ComponentSnapshot> OpenIndex(
      std::string_view bytes,
      std::shared_ptr<const AtomTable> atoms,
      Loader checked_loader,
      size_t budget,
      std::shared_ptr<Reservation> acquisition = {},
      size_t lease_limit = 0,
      bool checked_shared_namespace = false);
  Lease Open(const AtomTable* owner,
             NameId name,
             size_t budget,
             const AtomTable* physical_atoms = nullptr) const;
  Lease Retain(const AtomTable* owner,
               NameId name,
               const Lease& previous) const;
  static std::shared_ptr<Reservation> Charge(const Lease& lease);
  std::optional<uint32_t> ComponentOrdinal(const AtomTable* owner,
                                           NameId name) const;

  std::optional<uint32_t> SourceOrdinal(const AtomTable* owner,
                                        NameId name) const;
  const std::shared_ptr<const AtomTable>& atoms() const { return atoms_; }
  const AtomTable* atom_owner() const { return atoms_.get(); }
  size_t component_count() const { return components_; }
  size_t node_count() const { return entries_.size(); }
  size_t owned_bytes() const {
    return sizeof(*this) + entries_.capacity() * sizeof(Entry) +
           (component_offsets_.capacity() + component_entries_.capacity()) *
               sizeof(uint32_t) +
           1024;
  }
  size_t retained_bytes() const;

 private:
  struct PageOwner {
    std::shared_ptr<Reservation> reservation;
    std::shared_ptr<Reservation> local_reservation;
    std::shared_ptr<const ComponentSnapshot> index;
    std::shared_ptr<const ArenaSnapshot> page;
  };
  struct Entry {
    uint32_t name, component, ordinal, source_ordinal;
  };
  const Entry* Find(const AtomTable* owner, NameId name) const;
  bool MatchesComponent(uint32_t component, const ArenaSnapshot& page) const;
  std::shared_ptr<Reservation> index_charge_;
  std::shared_ptr<Reservation> local_index_charge_;

  std::shared_ptr<const AtomTable> atoms_;
  Loader loader_;
  std::vector<Entry> entries_;
  std::vector<uint32_t> component_offsets_, component_entries_;
  std::shared_ptr<Budget> budget_;
  std::shared_ptr<Budget> local_budget_;
  uint32_t components_ = 0;
};
// Control blocks allocated through this allocator keep the resource alive
// until after their storage has been returned to it.
template <class T>
class SharedResourceAllocator {
 public:
  using value_type = T;
  explicit SharedResourceAllocator(std::shared_ptr<std::pmr::memory_resource> r)
      : resource(std::move(r)) {}
  template <class U>
  SharedResourceAllocator(const SharedResourceAllocator<U>& other)
      : resource(other.resource) {}
  T* allocate(size_t count) {
    if (count > SIZE_MAX / sizeof(T))
      throw std::bad_alloc();
    return static_cast<T*>(resource->allocate(count * sizeof(T), alignof(T)));
  }
  void deallocate(T* p, size_t count) {
    resource->deallocate(p, count * sizeof(T), alignof(T));
  }
  template <class U>
  bool operator==(const SharedResourceAllocator<U>& other) const {
    return resource == other.resource;
  }
  template <class U>
  bool operator!=(const SharedResourceAllocator<U>& other) const {
    return !(*this == other);
  }
  std::shared_ptr<std::pmr::memory_resource> resource;
};

// Legacy resource charges requested bytes; mapped owners use page-rounded
// reservations and must not treat this as a complete allocation receipt.
class ReservationMemoryResource final : public std::pmr::memory_resource {
 public:
  explicit ReservationMemoryResource(
      std::shared_ptr<ComponentSnapshot::Reservation> reservation)
      : reservation_(std::move(reservation)) {}
  size_t peak_requested_bytes() const;

 private:
  void* do_allocate(size_t bytes, size_t alignment) override;
  void do_deallocate(void* pointer, size_t bytes, size_t alignment) override;
  bool do_is_equal(
      const std::pmr::memory_resource& other) const noexcept override {
    return this == &other;
  }
  std::shared_ptr<ComponentSnapshot::Reservation> reservation_;
  mutable std::mutex mutex_;
  size_t live_ = 0, peak_ = 0;
};

void* AllocateBudgetMapping(
    const std::shared_ptr<ComponentSnapshot::Reservation>& ticket,
    size_t bytes,
    size_t alignment,
    size_t limit);
void ReleaseBudgetMapping(
    const std::shared_ptr<ComponentSnapshot::Reservation>& ticket,
    void* pointer,
    size_t bytes,
    size_t alignment);

template <class T>
class BudgetMappingAllocator {
 public:
  using value_type = T;
  explicit BudgetMappingAllocator(
      std::shared_ptr<ComponentSnapshot::Reservation> charge,
      size_t maximum = SIZE_MAX)
      : ticket(std::move(charge)), limit(maximum) {}
  template <class U>
  BudgetMappingAllocator(const BudgetMappingAllocator<U>& other)
      : ticket(other.ticket), limit(other.limit) {}
  T* allocate(size_t count) {
    if (count > SIZE_MAX / sizeof(T))
      throw std::bad_alloc();
    return static_cast<T*>(
        AllocateBudgetMapping(ticket, count * sizeof(T), alignof(T), limit));
  }
  void deallocate(T* p, size_t count) {
    auto keep_ticket = ticket;
    ReleaseBudgetMapping(keep_ticket, p, count * sizeof(T), alignof(T));
  }
  template <class U>
  bool operator==(const BudgetMappingAllocator<U>& other) const {
    return ticket == other.ticket;
  }
  template <class U>
  bool operator!=(const BudgetMappingAllocator<U>& other) const {
    return !(*this == other);
  }
  std::shared_ptr<ComponentSnapshot::Reservation> ticket;
  size_t limit;
};

// Page-backed, monotonic Layer resource. Whole mappings are charged before
// mmap and retained until the last frozen Layer releases this resource.
class MappedReservationMemoryResource final : public std::pmr::memory_resource {
  struct BootstrapTag {
    BootstrapTag(const BootstrapTag&) = default;

   private:
    BootstrapTag() = default;
    friend class MappedReservationMemoryResource;
  };

 public:
  struct PreReservedTag {};
  MappedReservationMemoryResource(
      PreReservedTag,
      std::shared_ptr<ComponentSnapshot::Reservation> reservation,
      const void* expected_budget)
      : reservation_(std::move(reservation)), pre_reserved_(true) {
    if (!reservation_ || !reservation_->BeginBorrow(expected_budget))
      throw std::bad_alloc();
  }
  MappedReservationMemoryResource(
      BootstrapTag,
      std::shared_ptr<ComponentSnapshot::Reservation> reservation,
      size_t maximum)
      : reservation_(std::move(reservation)), limit_(maximum) {}
  static std::shared_ptr<MappedReservationMemoryResource> Create(
      std::shared_ptr<ComponentSnapshot::Reservation> reservation,
      size_t maximum = SIZE_MAX) {
    if (!reservation || reservation->bytes() > maximum)
      throw std::bad_alloc();
    if (!reservation->BeginResource(maximum))
      throw std::bad_alloc();
    return std::allocate_shared<MappedReservationMemoryResource>(
        BudgetMappingAllocator<MappedReservationMemoryResource>(reservation,
                                                                maximum),
        BootstrapTag{}, reservation, maximum);
  }
  ~MappedReservationMemoryResource() override;
  size_t peak_requested_bytes() const;
  size_t mapped_bytes() const;
  size_t reserved_bytes() const { return reservation_->bytes(); }
  bool IsSealedForBudget(const void* budget) const {
    return reservation_ && reservation_->IsSealedForBudget(budget);
  }
  std::shared_ptr<ComponentSnapshot::Reservation> ReserveSibling(
      size_t bytes) const {
    return reservation_ ? reservation_->ReserveSibling(bytes) : nullptr;
  }
  bool MatchesOwnerAndBudget(const void* owner, const void* budget) const {
    return reservation_ && reservation_.get() == owner &&
           reservation_->IsSealedForBudget(budget);
  }

 private:
  struct Block;
  void* do_allocate(size_t bytes, size_t alignment) override;
  void do_deallocate(void* pointer, size_t bytes, size_t alignment) override;
  bool do_is_equal(
      const std::pmr::memory_resource& other) const noexcept override {
    return this == &other;
  }
  std::shared_ptr<ComponentSnapshot::Reservation> reservation_;
  size_t limit_ = SIZE_MAX;
  mutable std::mutex mutex_;
  Block* blocks_ = nullptr;
  size_t mapped_ = 0;
  size_t live_ = 0;
  size_t peak_ = 0;
  bool pre_reserved_ = false;
};
}  // namespace capsule_arena
#endif  // CAPSULE_COMPONENT_SNAPSHOT_H_
