// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include "recipe_preparation.h"

#include <sys/stat.h>
#include <array>
#include <utility>

#include "fileutil.h"
#include "generation.h"
#include "graph_optimization.h"

std::string RecipePreparationRecord::Encode(size_t* appended_bytes) const {
  std::string bytes;
  for (const std::string* field : {&variant, &target, &context, &key, &command,
                                   &proof_path, &proof, &owner, &success})
    AppendGraphString(*field, &bytes);
  std::string transcript;
  for (const auto& event : events) {
    AppendGraphString(std::string(1, event.kind), &transcript);
    AppendGraphString(event.name, &transcript);
    AppendGraphString(event.bytes, &transcript);
    AppendGraphString(event.result, &transcript);
  }
  AppendGraphString(transcript, &bytes);
  if (appended_bytes)
    *appended_bytes += transcript.size() + bytes.size();
  return bytes;
}

bool RecipePreparationEventView::Consume(std::string_view* input) {
  std::string_view tag;
  if (!ConsumeGraphStringView(input, &tag) || tag.size() != 1 ||
      std::string_view("ilpodevb").find(tag[0]) == std::string_view::npos ||
      !ConsumeGraphStringView(input, &name) ||
      !ConsumeGraphStringView(input, &bytes) ||
      !ConsumeGraphStringView(input, &result))
    return false;
  kind = tag[0];
  if (kind == 'b')
    return !name.empty() && !bytes.empty();
  return kind == 'o' ? !name.empty() && !result.empty()
                     : bytes.empty() && result.empty();
}

namespace {
std::string RawCacheIdentity(const std::string& path) {
  struct stat metadata;
  return lstat(path.c_str(), &metadata) == 0 && S_ISREG(metadata.st_mode)
             ? GetFileIdentityFromStat(metadata)
             : std::string();
}
}  // namespace

RecipePreparationEvents::Iterator::Iterator(std::string_view bytes)
    : remaining_(bytes) {
  ++*this;
}
RecipePreparationEvents::Iterator&
RecipePreparationEvents::Iterator::operator++() {
  active_ = !remaining_.empty() && event_.Consume(&remaining_);
  return *this;
}

bool RecipePreparationRecordView::Decode(std::string_view bytes,
                                         RecipePreparationRecordView* output) {
  if (bytes.size() > RecipePreparationCache::kRecordLimit)
    return false;
  RecipePreparationRecordView record;
  record.encoded = bytes;
  for (std::string_view* field :
       {&record.variant, &record.target, &record.context, &record.key,
        &record.command, &record.proof_path, &record.proof, &record.owner,
        &record.success})
    if (!ConsumeGraphStringView(&bytes, field) || field->empty())
      return false;
  if (record.variant != "deferred-v1" && record.variant != "canonical-v1" &&
      record.variant != "static-v1")
    return false;
  std::string_view transcript;
  if (!ConsumeGraphStringView(&bytes, &transcript) || !bytes.empty())
    return false;
  size_t count = 0;
  auto remaining = transcript;
  RecipePreparationEventView event;
  while (!remaining.empty()) {
    if (count == RecipePreparationCache::kCountLimit ||
        !event.Consume(&remaining))
      return false;
    ++count;
  }
  record.events = RecipePreparationEvents(transcript, count);
  *output = record;
  return true;
}

void RecipePreparationCache::Load(const std::string& path,
                                  const std::string& identity) {
  // Release views before their owners. Runtime loads once per generation; an
  // explicit reload, like the old owning API, invalidates prior lookup handles.
  next_.clear();
  previous_.clear();
  current_.clear();
  contexts_.clear();
  record_storage_.clear();
  context_storage_.clear();
  loaded_storage_.reset();
  loaded_contexts_ = {};
  loaded_path_.clear();
  loaded_identity_.clear();
  loaded_file_identity_.clear();
  previous_owner_.reset();
  retained_bytes_ = loaded_bytes_ = saved_bytes_ = 0;
  context_bytes_ = 0;
  canonical_ = false;
  io_ = {};
  struct stat metadata;
  const std::string source = ReadGenerationAdvicePath(path);
  if (stat(source.c_str(), &metadata) != 0 || !S_ISREG(metadata.st_mode) ||
      metadata.st_size < 0 ||
      static_cast<uint64_t>(metadata.st_size) > kLimit + 128)
    return;
  std::string storage;
  GraphCacheIo io;
  const bool read = ReadGraphCache(source, &storage, nullptr, &io);
  io_.read_bytes += io.read_bytes;
  io_.load_checksum_bytes += io.checksum_bytes;
  if (!read || storage.size() > kLimit)
    return;
  loaded_bytes_ = storage.size();
  // Moving this immutable owner never moves its backing characters. All views
  // below stay inside it until the cache/generation is destroyed or reloaded.
  auto owner = std::make_shared<const std::string>(std::move(storage));
  std::string_view input(*owner), contexts;
  std::string_view schema, saved_identity;
  if (!ConsumeGraphStringView(&input, &schema) ||
      schema != "recipe-preparation-v2" ||
      !ConsumeGraphStringView(&input, &saved_identity) ||
      saved_identity != identity || !ConsumeGraphStringView(&input, &contexts))
    return;
  std::map<std::string_view, std::string_view> loaded_contexts;
  auto context_input = contexts;
  std::string_view last;
  bool canonical = true;
  while (!context_input.empty()) {
    std::string_view name, bytes;
    if (loaded_contexts.size() == kCountLimit ||
        !ConsumeGraphStringView(&context_input, &name) || name.empty() ||
        !ConsumeGraphStringView(&context_input, &bytes) ||
        !loaded_contexts.emplace(name, bytes).second)
      return;
    canonical &= last.empty() || last < name;
    last = name;
  }
  std::map<std::string_view, RecipePreparationRecordView> records;
  last = {};
  while (!input.empty()) {
    std::string_view encoded;
    RecipePreparationRecordView record;
    if (records.size() == kCountLimit ||
        !ConsumeGraphStringView(&input, &encoded) ||
        !RecipePreparationRecordView::Decode(encoded, &record) ||
        !loaded_contexts.count(record.context))
      return;
    if (!records.emplace(record.target, record).second)
      return;
    canonical &= last.empty() || last < record.target;
    last = record.target;
  }
  loaded_storage_ = std::move(owner);
  loaded_contexts_ = contexts;
  loaded_path_ = path;
  loaded_identity_ = identity;
  loaded_file_identity_ = std::move(io.file_identity);
  canonical_ = canonical;
  contexts_ = std::move(loaded_contexts);
  for (const auto& [name, bytes] : contexts_)
    context_bytes_ += name.size() + bytes.size() + 16;
  previous_ = std::move(records);
  previous_owner_ = PinGenerationAdviceOwner(source, loaded_file_identity_);
}

std::string RecipePreparationCache::BindContext(const std::string& bytes) {
  if (bytes.size() > kLimit / 2)
    return {};
  const std::string base = GraphDigest(bytes);
  for (size_t collision = 0; collision < kCountLimit; ++collision) {
    const std::string name =
        base + (collision ? "." + std::to_string(collision) : "");
    const auto found = contexts_.find(name);
    if (found != contexts_.end()) {
      if (found->second == bytes)
        return name;
      continue;
    }
    if (contexts_.size() == kCountLimit ||
        bytes.size() + name.size() + 16 > kLimit - context_bytes_)
      return {};
    context_storage_.push_back(name);
    context_storage_.push_back(bytes);
    contexts_.emplace(context_storage_[context_storage_.size() - 2],
                      context_storage_.back());
    io_.field_copy_bytes += name.size() + bytes.size();
    context_bytes_ += bytes.size() + name.size() + 16;
    return name;
  }
  return {};
}

const RecipePreparationRecordView* RecipePreparationCache::Find(
    const std::string& target,
    const std::string& context,
    const std::string& key) const {
  const auto found = previous_.find(target);
  return found != previous_.end() && found->second.context == context &&
                 found->second.key == key
             ? &found->second
             : nullptr;
}

bool RecipePreparationCache::CanRetain(std::string_view target,
                                       std::string_view context) const {
  return !(next_.size() == kCountLimit || next_.count(target) ||
           context_bytes_ > kLimit - kRecordLimit ||
           retained_bytes_ > kLimit - kRecordLimit - context_bytes_ ||
           !contexts_.count(context));
}

const RecipePreparationRecordView* RecipePreparationCache::Candidate(
    std::string_view target,
    std::string_view variant) const {
  const auto found = previous_.find(target);
  return found != previous_.end() && found->second.variant == variant
             ? &found->second
             : nullptr;
}

const RecipePreparationRecordView* RecipePreparationCache::FindVariant(
    const std::string& target,
    const std::string& key,
    std::string_view variant) const {
  auto found = previous_.find(target);
  return found != previous_.end() && found->second.key == key &&
                 found->second.variant == variant
             ? &found->second
             : nullptr;
}
std::string_view RecipePreparationCache::Context(std::string_view id) const {
  auto found = contexts_.find(id);
  return found == contexts_.end() ? std::string_view() : found->second;
}
bool RecipePreparationCache::Retain(const RecipePreparationRecordView& record) {
  if (!CanRetain(record.target, record.context))
    return false;
  const auto previous = previous_.find(record.target);
  if (previous != previous_.end() && &previous->second == &record) {
    next_.emplace(record.target, &record);
    retained_bytes_ += record.encoded.size() + 8;
    return true;
  }
  return false;
}

bool RecipePreparationCache::Retain(const RecipePreparationRecord& record) {
  if (!CanRetain(record.target, record.context))
    return false;
  std::string bytes = record.Encode(&io_.encode_appended_bytes);
  io_.record_encoded_bytes += bytes.size();
  if (bytes.size() > kRecordLimit)
    return false;
  record_storage_.push_back(std::move(bytes));
  RecipePreparationRecordView decoded;
  if (!RecipePreparationRecordView::Decode(record_storage_.back(), &decoded)) {
    record_storage_.pop_back();
    return false;
  }
  const auto entry = current_.emplace(decoded.target, decoded);
  next_.emplace(entry.first->first, &entry.first->second);
  retained_bytes_ += entry.first->second.encoded.size() + 8;
  return true;
}

bool RecipePreparationCache::Unchanged(
    const std::string& path,
    const std::string& identity,
    const std::map<std::string_view, std::string_view>& used) const {
  if (!loaded_storage_ || !canonical_ || path != loaded_path_ ||
      identity != loaded_identity_ || loaded_file_identity_.empty() ||
      next_.size() != previous_.size())
    return false;
  for (const auto& [target, record] : next_) {
    const auto found = previous_.find(target);
    if (found == previous_.end() || &found->second != record)
      return false;
  }
  auto contexts = loaded_contexts_;
  for (const auto& [name, bytes] : used) {
    std::string_view old_name, old_bytes;
    if (!ConsumeGraphStringView(&contexts, &old_name) ||
        !ConsumeGraphStringView(&contexts, &old_bytes) || old_name != name ||
        old_bytes != bytes)
      return false;
  }
  return contexts.empty() && RawCacheIdentity(path) == loaded_file_identity_;
}

bool RecipePreparationCache::Save(const std::string& path,
                                  const std::string& identity) const {
  std::map<std::string_view, std::string_view> used;
  for (const auto& [target, record] : next_)
    used.emplace(record->context, contexts_.at(record->context));
  size_t context_size = 0;
  for (const auto& [name, context] : used) {
    if (name.size() + context.size() + 16 > kLimit - context_size)
      return false;
    context_size += name.size() + context.size() + 16;
  }
  const std::string_view schema = "recipe-preparation-v2";
  size_t size = schema.size() + identity.size() + context_size + 24;
  if (size > kLimit)
    return false;
  for (const auto& [target, record] : next_) {
    if (record->encoded.size() + 8 > kLimit - size)
      return false;
    size += record->encoded.size() + 8;
  }
  saved_bytes_ = size;
  if (!GenerationAdviceEnabled() && Unchanged(path, identity, used)) {
    ++io_.no_write;
    io_.reused_payload_bytes += size;
    return true;
  }
  std::deque<std::array<char, 8>> headers;
  std::vector<std::string_view> pieces;
  auto length = [&](size_t value) {
    headers.emplace_back();
    for (size_t i = 0; i < 8; ++i)
      headers.back()[i] =
          static_cast<char>(static_cast<uint64_t>(value) >> (8 * i));
    pieces.emplace_back(headers.back().data(), 8);
  };
  auto field = [&](std::string_view value) {
    length(value.size());
    pieces.push_back(value);
  };
  field(schema);
  field(identity);
  length(context_size);
  for (const auto& [name, bytes] : used) {
    field(name);
    field(bytes);
  }
  for (const auto& [target, record] : next_)
    field(record->encoded);
  GraphCacheIo io;
  const bool ok = WriteGenerationAdvice(path, pieces, &io);
  io_.save_checksum_bytes += io.checksum_bytes;
  io_.written_bytes += io.written_bytes;
  return ok;
}
