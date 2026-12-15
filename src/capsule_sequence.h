// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef CAPSULE_SEQUENCE_H_
#define CAPSULE_SEQUENCE_H_

#include <algorithm>
#include <cstddef>
#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <vector>

namespace capsule_arena {

// Immutable ordered sequence with bounded leaves and path-copy updates. The
// builder is private to publication; readers share both leaves and branches.
template <typename T, size_t ByteLimit = 8 * 1024 * 1024>
class Sequence {
 public:
  static constexpr size_t kLeafItems = 1024;
  static constexpr size_t kFanout = 32;
  // Leave room under the 16 MiB draft budget for page and branch overhead.
  static constexpr size_t kByteLimit = ByteLimit;
  static_assert(sizeof(T) * kLeafItems <= 2 * 1024 * 1024,
                "sequence leaf exceeds page budget");

 private:
  struct Page {
    std::vector<T> values;
    std::vector<std::shared_ptr<const Page>> children;
    std::vector<size_t> ends;
  };

 public:
  class Builder {
   public:
    Builder() = default;
    Builder(const Builder&) = delete;
    Builder& operator=(const Builder&) = delete;
    Builder(Builder&&) = delete;
    Builder& operator=(Builder&&) = delete;

    bool Append(T value) {
      if (size_ >= kByteLimit / sizeof(T))
        return false;
      if (leaves_.empty() || leaves_.back()->values.size() == kLeafItems)
        leaves_.push_back(std::make_shared<Page>());
      leaves_.back()->values.push_back(std::move(value));
      ++size_;
      return true;
    }
    size_t size() const { return size_; }
    Sequence Freeze() && {
      const size_t size = size_;
      std::vector<std::shared_ptr<const Page>> level;
      for (auto& leaf : leaves_)
        level.push_back(std::move(leaf));
      leaves_.clear();
      size_ = 0;
      while (level.size() > 1) {
        std::vector<std::shared_ptr<const Page>> next;
        for (size_t start = 0; start < level.size(); start += kFanout) {
          auto parent = std::make_shared<Page>();
          size_t total = 0;
          for (size_t i = start; i < std::min(start + kFanout, level.size());
               ++i) {
            total += Size(*level[i]);
            parent->children.push_back(level[i]);
            parent->ends.push_back(total);
          }
          next.push_back(std::move(parent));
        }
        level = std::move(next);
      }
      return Sequence(level.empty() ? nullptr : level.front(), size);
    }

   private:
    std::vector<std::shared_ptr<Page>> leaves_;
    size_t size_ = 0;
  };

  Sequence() = default;
  size_t size() const { return size_; }
  // A shallow element is required: nested allocations must be charged by
  // their owner. Shared pages may be conservatively charged more than once.
  std::optional<size_t> OwnedCapacityBound(size_t limit) const {
    if constexpr (!std::is_trivially_copyable_v<T>) {
      return {};
    }
    size_t total = 0;
    auto add = [&](size_t count, size_t unit) {
      if (unit && count > (limit - total) / unit)
        return false;
      total += count * unit;
      return true;
    };
    auto visit = [&](const auto& self, const Page* page) -> bool {
      if (!page)
        return true;
      if (!add(1, sizeof(Page) + 512) ||
          !add(page->values.capacity(), sizeof(T)) ||
          !add(page->children.capacity(), sizeof(page->children[0])) ||
          !add(page->ends.capacity(), sizeof(size_t)))
        return false;
      for (const auto& child : page->children)
        if (!self(self, child.get()))
          return false;
      return true;
    };
    return visit(visit, root_.get()) ? std::optional<size_t>(total)
                                     : std::nullopt;
  }
  const T* Get(size_t index) const {
    if (index >= size_)
      return nullptr;
    const Page* page = root_.get();
    while (!page->children.empty()) {
      const auto it =
          std::upper_bound(page->ends.begin(), page->ends.end(), index);
      const size_t child = it - page->ends.begin();
      if (child)
        index -= page->ends[child - 1];
      page = page->children[child].get();
    }
    return &page->values[index];
  }
  // Returns false for an invalid index, leaving both generations unchanged.
  bool Replace(size_t index, T value, Sequence* result) const {
    if (!result || index >= size_)
      return false;
    *result = Sequence(ReplacePage(root_, index, std::move(value)), size_);
    return true;
  }

 private:
  Sequence(std::shared_ptr<const Page> root, size_t size)
      : root_(std::move(root)), size_(size) {}
  static size_t Size(const Page& page) {
    return page.children.empty() ? page.values.size() : page.ends.back();
  }
  static std::shared_ptr<const Page>
  ReplacePage(const std::shared_ptr<const Page>& old, size_t index, T value) {
    auto page = std::make_shared<Page>(*old);
    if (page->children.empty()) {
      page->values[index] = std::move(value);
    } else {
      const auto it =
          std::upper_bound(page->ends.begin(), page->ends.end(), index);
      const size_t child = it - page->ends.begin();
      if (child)
        index -= page->ends[child - 1];
      page->children[child] =
          ReplacePage(page->children[child], index, std::move(value));
    }
    return page;
  }
  std::shared_ptr<const Page> root_;
  size_t size_ = 0;
};

}  // namespace capsule_arena
#endif  // CAPSULE_SEQUENCE_H_
