// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef RECIPE_STATE_H_
#define RECIPE_STATE_H_
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

// The first field contains the target. An empty field before the shell
// explicitly permits timestamp adoption. A shell path is never empty.
inline bool AdoptsCurrentOutput(std::string_view state) {
  const auto end = state.find('\0');
  return end != state.npos && end + 1 < state.size() && state[end + 1] == '\0';
}

struct RecipePackProof {
  std::string path, identity;
};
struct RecipeDescriptorProof {
  std::string path, link, state;
  size_t pack = 0;
};
struct RecipeDescriptorAuthority {
  std::vector<RecipePackProof> packs;
  std::vector<RecipeDescriptorProof> descriptors;
  size_t charged_bytes = 0;
};
bool RecipeDescriptorCurrent(const RecipeDescriptorProof& proof,
                             const RecipePackProof& pack);
bool RecipeDescriptorContentCurrent(const RecipeDescriptorProof& proof,
                                    const RecipePackProof& pack);

// Immutable expected recipe records share bounded pack files. Stable per-record
// descriptors keep unrelated commands unchanged when one record changes.
class RecipeStateBatch {
 public:
  explicit RecipeStateBatch(bool check_retained_packs = false);
  ~RecipeStateBatch();
  RecipeStateBatch(const RecipeStateBatch&) = delete;
  RecipeStateBatch& operator=(const RecipeStateBatch&) = delete;
  void Flush();
  static std::string PublishInputs(const std::string& directory,
                                   std::string_view inputs);
  bool FinalizeRequiredDescriptors();
  bool RetainedPacksCurrent() const;
  RecipeDescriptorAuthority TakeRequiredDescriptors();

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  std::unique_ptr<Impl> inputs_;
  RecipeStateBatch* previous_;
  friend std::string PublishNinjaRecipeState(const std::string&,
                                             std::string_view);
  friend std::string PublishNinjaRecipeStateFresh(const std::string&,
                                                  std::string_view);
};
bool IsPackedRecipeState(const std::string& path);
bool ReadNinjaInputs(const std::string& path, std::string* inputs);
bool ReadPackedRecipeState(const std::string& path,
                           std::string* state,
                           std::string* pack_path = nullptr,
                           bool* sealed = nullptr);
// Read through a freshly opened descriptor; do not reuse the path cache.
bool ReadPackedRecipeStateFresh(const std::string& path,
                                std::string* state,
                                size_t* remaining_bytes = nullptr,
                                bool* sealed = nullptr);
bool ReadPackedRecipeStateAuthorized(const std::string& path,
                                     std::string* state,
                                     const std::string& manifest,
                                     const std::string& identity);
// Retained commit uses fresh pack descriptors for every collision slot.
std::string PublishNinjaRecipeStateFresh(const std::string& owner,
                                         std::string_view state);
#endif
