// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef RECIPE_PREPARATION_H_
#define RECIPE_PREPARATION_H_

#include <deque>
#include <map>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

class GenerationAdviceOwner;

struct RecipePreparationEvent {
  // i: intern, l: LookupVar, p: PeekVar, o: immutable object publication,
  // d: generated dependency, e/v: environment/full evaluation requirement.
  char kind = 0;
  std::string name, bytes, result;
};

struct RecipePreparationRecord {
  std::string variant = "deferred-v1";
  std::string target, context, key, command;
  std::string proof_path, proof, owner, success;
  std::vector<RecipePreparationEvent> events;
  std::string Encode(size_t* appended_bytes = nullptr) const;
};

struct RecipePreparationEventView {
  char kind = 0;
  std::string_view name, bytes, result;
  bool Consume(std::string_view* input);
};

// A checked immutable transcript is walked without materializing owning events.
class RecipePreparationEvents {
 public:
  struct Sentinel {};
  class Iterator {
   public:
    explicit Iterator(std::string_view bytes);
    const RecipePreparationEventView& operator*() const { return event_; }
    Iterator& operator++();
    bool operator!=(Sentinel) const { return active_; }

   private:
    std::string_view remaining_;
    RecipePreparationEventView event_;
    bool active_ = false;
  };
  RecipePreparationEvents() = default;
  RecipePreparationEvents(std::string_view bytes, size_t count)
      : bytes_(bytes), count_(count) {}
  Iterator begin() const { return Iterator(bytes_); }
  Sentinel end() const { return {}; }
  size_t size() const { return count_; }

 private:
  std::string_view bytes_;
  size_t count_ = 0;
};

struct RecipePreparationRecordView {
  std::string_view variant, target, context, key, command;
  std::string_view proof_path, proof, owner, success;
  std::string_view encoded;
  RecipePreparationEvents events;
  static bool Decode(std::string_view bytes,
                     RecipePreparationRecordView* record);
};

struct RecipePreparationIo {
  size_t read_bytes = 0;
  size_t load_checksum_bytes = 0;
  size_t field_copy_bytes = 0;
  size_t record_encoded_bytes = 0;
  size_t encode_appended_bytes = 0;
  size_t save_checksum_bytes = 0;
  size_t written_bytes = 0;
  size_t no_write = 0;
  size_t reused_payload_bytes = 0;
};

// Shared full-context bytes are retained and compared once per binding, never
// repeated in node keys. IDs select entries; exact bytes establish equality.
class RecipePreparationCache {
 public:
  RecipePreparationCache() = default;
  RecipePreparationCache(const RecipePreparationCache&) = delete;
  RecipePreparationCache& operator=(const RecipePreparationCache&) = delete;
  static constexpr size_t kLimit = 64 * 1024 * 1024;
  static constexpr size_t kRecordLimit = 2 * 1024 * 1024;
  static constexpr size_t kCountLimit = 100000;
  void Load(const std::string& path, const std::string& identity);
  std::string BindContext(const std::string& bytes);
  const RecipePreparationRecordView* Find(const std::string& target,
                                          const std::string& context,
                                          const std::string& key) const;
  const RecipePreparationRecordView* Candidate(std::string_view target,
                                               std::string_view variant) const;
  const RecipePreparationRecordView* FindVariant(
      const std::string& target,
      const std::string& key,
      std::string_view variant) const;
  std::string_view Context(std::string_view id) const;
  bool Retain(const RecipePreparationRecord& record);
  bool Retain(const RecipePreparationRecordView& record);
  bool Save(const std::string& path, const std::string& identity) const;
  size_t retained_bytes() const { return retained_bytes_; }
  size_t context_bytes() const { return context_bytes_; }
  size_t loaded_bytes() const { return loaded_bytes_; }
  size_t saved_bytes() const { return saved_bytes_; }
  size_t loaded_records() const { return previous_.size(); }
  const RecipePreparationIo& io() const { return io_; }
  const std::shared_ptr<const GenerationAdviceOwner>& PreviousOwner() const {
    return previous_owner_;
  }

 private:
  bool CanRetain(std::string_view target, std::string_view context) const;
  bool Unchanged(
      const std::string& path,
      const std::string& identity,
      const std::map<std::string_view, std::string_view>& used) const;
  // Owners are never appended/reallocated after views into them are installed.
  // deque preserves string object addresses, including small-string storage.
  std::shared_ptr<const GenerationAdviceOwner> previous_owner_;
  std::shared_ptr<const std::string> loaded_storage_;
  std::deque<std::string> context_storage_, record_storage_;
  std::map<std::string_view, std::string_view> contexts_;
  std::map<std::string_view, RecipePreparationRecordView> previous_, current_;
  std::map<std::string_view, const RecipePreparationRecordView*> next_;
  std::string loaded_path_, loaded_identity_, loaded_file_identity_;
  std::string_view loaded_contexts_;
  bool canonical_ = false;
  size_t retained_bytes_ = 0;
  size_t context_bytes_ = 0;
  size_t loaded_bytes_ = 0;
  mutable size_t saved_bytes_ = 0;
  mutable RecipePreparationIo io_;
};
#endif
