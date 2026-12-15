// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef CAPSULE_SNAPSHOT_H_
#define CAPSULE_SNAPSHOT_H_

#include <sys/mman.h>
#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "graph_optimization.h"

namespace graph_capsule {
// Experimental native-layout DAG. IDs and offsets are 32-bit, never pointers.
// Each cell either names literal bytes or an ordered span of earlier cells.
// Repeated strings AND structures share complete exact values. The graph-string
// wire representation is reconstructed only for an actually requested record.
// Pages are checked by the generation reader, copied into anonymous mappings,
// then made read-only. A writable/truncated cache file cannot cause SIGBUS.
class OffsetSnapshot {
 public:
  static constexpr uint32_t kPage = 4 * 1024 * 1024;
  static constexpr uint32_t kLimit = 128 * 1024 * 1024;
  static constexpr uint32_t kCells = 4 * 1024 * 1024;
  struct Cell {
    uint32_t kind, offset, count, expanded;
  };
  using Row = std::array<uint32_t, 3>;
  using Header = std::array<uint32_t, 16>;
  static_assert(sizeof(Cell) == 16 && sizeof(Row) == 12 &&
                sizeof(Header) == 64);
  struct Bundle {
    std::string directory;
    std::vector<std::pair<std::string, std::string>> pages;
  };
  using Loader = std::function<bool(const std::string&, std::string*)>;
  static bool Native() {
    const uint32_t marker = 0x01020304;
    return *reinterpret_cast<const unsigned char*>(&marker) == 4;
  }
  static std::shared_ptr<OffsetSnapshot> Open(std::string directory,
                                              Loader loader) {
    if (!Native() || directory.size() < sizeof(Header) ||
        directory.size() > 16 * 1024 * 1024)
      return {};
    auto value = std::make_shared<OffsetSnapshot>();
    value->directory_ = std::move(directory);
    value->loader_ = std::move(loader);
    std::memcpy(value->header_.data(), value->directory_.data(),
                sizeof(Header));
    const auto& h = value->header_;
    const uint64_t cells_size = uint64_t(h[5]) * sizeof(Cell);
    const uint64_t rows = uint64_t(h[9]) + h[10] + h[7] + h[8];
    if (h[0] != 0x434b4d4f || h[1] != 0x31535053 || h[2] != 1 ||
        h[3] != 0x01020304 || h[4] != sizeof(Cell) || h[5] > kCells ||
        h[6] > kLimit || h[9] > 4096 || h[10] > 200000 ||
        h[7] != (cells_size + kPage - 1) / kPage ||
        h[8] != (uint64_t(h[6]) + kPage - 1) / kPage ||
        cells_size + h[6] + value->directory_.size() > kLimit ||
        h[11] != sizeof(Header) ||
        h[12] != uint64_t(h[11]) + uint64_t(h[9]) * sizeof(Row) ||
        h[13] != uint64_t(h[12]) + uint64_t(h[10]) * sizeof(Row) ||
        h[14] != sizeof(Header) + rows * sizeof(Row) || h[14] > h[15] ||
        h[15] != value->directory_.size())
      return {};
    for (size_t section = 0; section < 2; ++section) {
      auto& index = section ? value->atoms_ : value->roots_;
      const uint32_t count = h[section ? 10 : 9];
      const uint32_t begin = h[section ? 12 : 11];
      for (uint32_t i = 0; i < count; ++i) {
        Row row;
        std::memcpy(row.data(),
                    value->directory_.data() + begin + i * sizeof(Row),
                    sizeof(Row));
        if (!value->Name(row) || row[2] >= h[5] ||
            !index.emplace(std::string(value->Text(row)), row[2]).second)
          return {};
      }
    }
    for (uint32_t i = 0; i < h[7] + h[8]; ++i) {
      Row row;
      std::memcpy(row.data(),
                  value->directory_.data() + h[13] + i * sizeof(Row),
                  sizeof(Row));
      const uint64_t total = i < h[7] ? cells_size : h[6];
      const uint64_t offset = uint64_t(i < h[7] ? i : i - h[7]) * kPage;
      if (!value->Name(row) ||
          row[2] != std::min<uint64_t>(kPage, total - offset))
        return {};
      value->pages_.push_back({std::string(value->Text(row)), row[2], {}});
    }
    return value;
  }
  const std::map<std::string, uint32_t, std::less<>>& roots() const {
    return roots_;
  }
  size_t size_bytes() const {
    return size_t(header_[5]) * sizeof(Cell) + header_[6] + directory_.size();
  }
  bool Root(const std::string& name, std::string* bytes) {
    auto found = roots_.find(name);
    return found != roots_.end() &&
           Expand(found->second, 2 * 1024 * 1024, "r:" + name, bytes);
  }
  bool Atom(const std::string& name, std::string* bytes, bool* present) {
    auto found = atoms_.find(name);
    *present = found != atoms_.end();
    return !*present ||
           Expand(found->second, 16 * 1024 * 1024, "v:" + name, bytes);
  }
  class Builder {
   public:
    bool Add(bool root, std::string_view name, std::string_view bytes) {
      uint32_t id = Build(bytes, 0);
      if (!valid_)
        return false;
      (root ? roots_ : atoms_).emplace(std::string(name), id);
      return true;
    }
    bool Finish(const std::string& prefix, Bundle* result) {
      if (!valid_ || !Native() || roots_.size() > 4096 ||
          atoms_.size() > 200000 ||
          uint64_t(cells_.size()) * sizeof(Cell) + arena_.size() > kLimit)
        return false;
      std::string cells(reinterpret_cast<const char*>(cells_.data()),
                        cells_.size() * sizeof(Cell));
      std::vector<uint32_t> sizes;
      for (const auto* part : {&cells, &arena_})
        for (size_t offset = 0; offset < part->size(); offset += kPage) {
          const auto name = prefix + "-" + std::to_string(result->pages.size());
          result->pages.emplace_back(name, part->substr(offset, kPage));
          sizes.push_back(result->pages.back().second.size());
        }
      Header h{0x434b4d4f,
               0x31535053,
               1,
               0x01020304,
               sizeof(Cell),
               static_cast<uint32_t>(cells_.size()),
               static_cast<uint32_t>(arena_.size()),
               static_cast<uint32_t>((cells.size() + kPage - 1) / kPage),
               static_cast<uint32_t>((arena_.size() + kPage - 1) / kPage),
               static_cast<uint32_t>(roots_.size()),
               static_cast<uint32_t>(atoms_.size())};
      h[11] = sizeof(Header);
      h[12] = h[11] + roots_.size() * sizeof(Row);
      h[13] = h[12] + atoms_.size() * sizeof(Row);
      h[14] = h[13] + result->pages.size() * sizeof(Row);
      result->directory.resize(h[14]);
      size_t row_offset = h[11];
      auto row = [&](const std::string& name, uint32_t id) {
        Row fields{static_cast<uint32_t>(result->directory.size()),
                   static_cast<uint32_t>(name.size()), id};
        result->directory.append(name);
        std::memcpy(result->directory.data() + row_offset, fields.data(),
                    sizeof(Row));
        row_offset += sizeof(Row);
      };
      for (const auto* index : {&roots_, &atoms_})
        for (const auto& entry : *index)
          row(entry.first, entry.second);
      for (size_t i = 0; i < result->pages.size(); ++i)
        row(result->pages[i].first, sizes[i]);
      h[15] = result->directory.size();
      if (h[15] > 16 * 1024 * 1024 ||
          cells.size() + arena_.size() + h[15] > kLimit)
        return false;
      std::memcpy(result->directory.data(), h.data(), sizeof(Header));
      return true;
    }

   private:
    uint32_t Build(std::string_view bytes, unsigned depth) {
      const auto found = ids_.find(bytes);
      if (found != ids_.end())
        return found->second;
      if (!valid_ || depth > 96 || bytes.size() > 16 * 1024 * 1024 ||
          cells_.size() == kCells) {
        valid_ = false;
        return 0;
      }
      std::vector<std::string_view> fields;
      std::string_view input = bytes, field;
      bool list = !input.empty();
      while (list && !input.empty()) {
        list = fields.size() < 200000 && ConsumeGraphStringView(&input, &field);
        if (list)
          fields.push_back(field);
      }
      Cell cell{0, 0, static_cast<uint32_t>(bytes.size()),
                static_cast<uint32_t>(bytes.size())};
      std::vector<uint32_t> children;
      if (list)
        for (auto value : fields)
          children.push_back(Build(value, depth + 1));
      cell.offset = arena_.size();
      if (list) {
        cell.kind = 1;
        cell.count = children.size();
        arena_.append(reinterpret_cast<const char*>(children.data()),
                      children.size() * sizeof(uint32_t));
      } else {
        arena_.append(bytes);
      }
      if (arena_.size() > kLimit || cells_.size() == kCells) {
        valid_ = false;
        return 0;
      }
      const uint32_t id = cells_.size();
      cells_.push_back(cell);
      ids_.emplace(bytes, id);
      return id;
    }
    bool valid_ = true;
    std::vector<Cell> cells_;
    std::string arena_;
    std::unordered_map<std::string_view, uint32_t> ids_;
    std::map<std::string, uint32_t> roots_, atoms_;
  };

 private:
  struct Mapping {
    void* address = MAP_FAILED;
    size_t size = 0;
    ~Mapping() {
      if (address != MAP_FAILED)
        munmap(address, size);
    }
  };
  struct Page {
    std::string name;
    uint32_t size;
    std::shared_ptr<const Mapping> mapped;
  };
  bool Name(const Row& row) const {
    return row[0] >= header_[14] && row[1] && row[0] <= directory_.size() &&
           row[1] <= directory_.size() - row[0];
  }
  std::string_view Text(const Row& row) const {
    return std::string_view(directory_).substr(row[0], row[1]);
  }
  const char* PageBytes(size_t index) {
    auto& page = pages_[index];
    if (!page.mapped) {
      std::string bytes;
      if (!loader_(page.name, &bytes) || bytes.size() != page.size)
        return nullptr;
      auto mapping = std::make_shared<Mapping>();
      mapping->size = bytes.size();
      mapping->address = mmap(nullptr, mapping->size, PROT_READ | PROT_WRITE,
                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
      if (mapping->address == MAP_FAILED)
        return nullptr;
      std::memcpy(mapping->address, bytes.data(), bytes.size());
      if (mprotect(mapping->address, mapping->size, PROT_READ) != 0)
        return nullptr;
      page.mapped = std::move(mapping);
    }
    return static_cast<const char*>(page.mapped->address);
  }
  bool Arena(uint32_t offset, size_t count, std::string* output) {
    if (offset > header_[6] || count > header_[6] - offset)
      return false;
    while (count) {
      const size_t page = offset / kPage, within = offset % kPage;
      const char* data = PageBytes(header_[7] + page);
      if (!data)
        return false;
      const size_t size =
          std::min<size_t>(count, pages_[header_[7] + page].size - within);
      output->append(data + within, size);
      offset += size;
      count -= size;
    }
    return true;
  }
  bool ReadCell(uint32_t id, Cell* cell) {
    if (id >= header_[5])
      return false;
    const uint64_t offset = uint64_t(id) * sizeof(Cell);
    const char* data = PageBytes(offset / kPage);
    if (!data)
      return false;
    std::memcpy(cell, data + offset % kPage, sizeof(Cell));
    return cell->kind <= 1 && cell->expanded <= 16 * 1024 * 1024 &&
           cell->offset <= header_[6] &&
           uint64_t(cell->count) * (cell->kind ? 4 : 1) <=
               header_[6] - cell->offset;
  }
  bool Expand(uint32_t id,
              size_t limit,
              const std::string& key,
              std::string* bytes) {
    Cell cell;
    if (!ReadCell(id, &cell) || cell.expanded > limit ||
        (!expanded_keys_.count(key) &&
         cell.expanded > kLimit - expanded_total_))
      return false;
    bytes->clear();
    bytes->reserve(cell.expanded);
    size_t steps = 0;
    if (!Append(id, 0, cell.expanded, &steps, bytes) ||
        bytes->size() != cell.expanded)
      return false;
    if (expanded_keys_.insert(key).second)
      expanded_total_ += cell.expanded;
    return true;
  }
  bool Append(uint32_t id,
              unsigned depth,
              size_t limit,
              size_t* steps,
              std::string* out) {
    Cell cell;
    if (depth > 96 || ++*steps > 1000000 || !ReadCell(id, &cell) ||
        out->size() > limit || cell.expanded > limit - out->size())
      return false;
    const size_t start = out->size();
    if (!cell.kind)
      return cell.expanded == cell.count && Arena(cell.offset, cell.count, out);
    for (uint32_t i = 0; i < cell.count; ++i) {
      std::string encoded;
      uint32_t child;
      if (!Arena(cell.offset + i * 4, 4, &encoded))
        return false;
      std::memcpy(&child, encoded.data(), 4);
      Cell child_cell;
      if (child >= id || !ReadCell(child, &child_cell) || out->size() > limit ||
          limit - out->size() < 8)
        return false;
      unsigned char header[8]{};
      const uint64_t size = child_cell.expanded;
      for (size_t byte = 0; byte < 8; ++byte)
        header[byte] = size >> (byte * 8);
      out->append(reinterpret_cast<const char*>(header), 8);
      if (!Append(child, depth + 1, limit, steps, out))
        return false;
    }
    return out->size() - start == cell.expanded;
  }
  Header header_{};
  std::string directory_;
  Loader loader_;
  std::vector<Page> pages_;
  std::map<std::string, uint32_t, std::less<>> roots_, atoms_;
  std::unordered_set<std::string> expanded_keys_;
  size_t expanded_total_ = 0;
};
}  // namespace graph_capsule
#endif
