// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#ifndef GENERATION_H_
#define GENERATION_H_
#include <array>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <memory_resource>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "capsule_component_snapshot.h"
#include "graph_optimization.h"
#include "recipe_state.h"

// Quiescent worker accounting: callers must also audit the other services.
size_t GenerationAdviceSessionSlot();
size_t GenerationBuildSessionSlot();
size_t GenerationEmissionSessionSlot();
size_t GenerationEmissionSupportSessionSlot();
std::optional<size_t> GenerationSessionCapacityBound(size_t limit);

// Resolved/prepared/emission advice joins opt-in coherent generations. Other
// runtime caches remain in the stable output directory. Only the coherent
// graph/environment/launcher/stamp bundle goes through the generation pointer.
std::string ResolveGenerationArtifact(const std::string& path);
// Pin the previous advice snapshot through all frontend phases. Stage reachable
// records for the next transaction; failed generation never changes its index.
bool GenerationAdviceEnabled();
std::string ReadGenerationAdvicePath(const std::string& path);
bool WriteGenerationAdvice(const std::string& path,
                           const std::vector<std::string_view>& parts,
                           GraphCacheIo* io = nullptr);
// Optional strict page staging. `budget` includes existing staged advice and
// `caller_owned` includes the live source buffer and all other draft owners.
// Names must be unused; callers can discard their own staged pages on failure.
size_t GenerationAdviceStagedCapacity();
std::shared_ptr<capsule_arena::ComponentSnapshot::Budget>
GenerationDraftBudget();
size_t GenerationAdviceRemainingArtifactSlots();
bool WriteGenerationAdviceBounded(std::string_view path,
                                  std::string_view part,
                                  size_t caller_owned,
                                  size_t budget);
// Write one checked strict page directly into an active private transaction.
// Without an active writer, retain the existing bounded in-memory behavior.
bool WriteGenerationAdviceStreamingBounded(std::string_view path,
                                           std::string_view part);
// Native-test-only fault injection; no command-line or environment control.
enum class StreamedAdviceTestPhase { kAfterOpen, kAfterWrite, kBeforeDiscard };
using StreamedAdviceTestHook = bool (*)(StreamedAdviceTestPhase,
                                        const char*,
                                        int) noexcept;
void SetStreamedAdviceTestHook(StreamedAdviceTestHook hook);
// Fixed-capacity names for bounded staging; the caller supplies and charges
// the storage before constructing this object.
class BoundedAdviceNames {
 public:
  BoundedAdviceNames() = default;
  BoundedAdviceNames(const BoundedAdviceNames&) = delete;
  BoundedAdviceNames& operator=(const BoundedAdviceNames&) = delete;
  bool Push(std::string_view name);
  void Pop();
  size_t size() const { return size_; }
  std::string_view At(size_t index) const;

 private:
  std::array<std::array<char, 256>, 256> names_{};
  std::array<uint16_t, 256> lengths_{};
  size_t size_ = 0;
};
void DiscardStagedGenerationAdvice(const BoundedAdviceNames& paths,
                                   size_t owned_count);
void DiscardStagedGenerationAdvice(const std::vector<std::string>& paths,
                                   size_t owned_count);
class GenerationEmissionFile;
class GenerationAdviceOwner;
std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>
ReserveGenerationEmissionStaging();
std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>
ReserveSingleRecipeAuthority(size_t state_bytes);
// Opaque ownership of one checked, leased advice generation. Equality of these
// handles permits store-local references to cross its coherent advice files;
// filenames, checksums or identical-looking IDs alone do not grant that proof.
class GenerationAdviceOwner {
 public:
  ~GenerationAdviceOwner();
  GenerationAdviceOwner(const GenerationAdviceOwner&) = delete;
  GenerationAdviceOwner& operator=(const GenerationAdviceOwner&) = delete;
  // Available for independently pinned historical artifact owners.
  bool OwnsStrictArtifact(const std::string& path,
                          std::string_view file_identity) const;
  size_t StrictArtifactBytes() const;
  std::optional<size_t> ResidentCapacityBound(size_t limit) const;
  const std::string& StrictManifestIdentity() const {
    return manifest_identity_;
  }
  static std::shared_ptr<const GenerationAdviceOwner> OpenStrictOrigin(
      const std::string& directory,
      const std::string& manifest_identity);

 private:
  explicit GenerationAdviceOwner(int descriptor) : descriptor_(descriptor) {}
  int descriptor_;
  std::string artifact_directory_, manifest_identity_;
  std::map<std::string, std::string> strict_artifacts_;
  friend struct GenerationComponentOrigin;
  friend std::shared_ptr<const GenerationEmissionFile>
  ReadGenerationEmissionFile(const std::string&);
  friend std::shared_ptr<const GenerationAdviceOwner> PinGenerationAdviceOwner(
      const std::string&,
      const std::string&);
};
// Raw Ninja includes belong to the selected generation. Their checked bytes
// are also the recovery source if hard-link retention is unavailable.
class GenerationEmissionFile {
 public:
  std::string_view bytes() const { return bytes_; }
  GenerationEmissionFile(const GenerationEmissionFile&) = delete;
  GenerationEmissionFile& operator=(const GenerationEmissionFile&) = delete;

 private:
  explicit GenerationEmissionFile(
      std::shared_ptr<capsule_arena::ReservationMemoryResource> memory)
      : memory_(std::move(memory)), bytes_(memory_.get()) {}
  std::shared_ptr<capsule_arena::ReservationMemoryResource> memory_;
  std::string source_, identity_;
  std::pmr::string bytes_;
  std::shared_ptr<const GenerationAdviceOwner> owner_;
  friend std::shared_ptr<const GenerationEmissionFile>
  ReadGenerationEmissionFile(const std::string&);
  friend bool StageGenerationEmissionFile(const std::string&,
                                          std::string_view,
                                          const GenerationEmissionFile*);
};
std::shared_ptr<const GenerationEmissionFile> ReadGenerationEmissionFile(
    const std::string& name);
bool GenerationEmissionFileKnown(const std::string& name);
bool StageGenerationEmissionFile(const std::string& name,
                                 std::string_view bytes,
                                 const GenerationEmissionFile* previous);
void DiscardStagedGenerationEmissionFile(std::string_view name);
// Call only after a successful complete payload decode. The checked descriptor
// identity must still match the file, and its artifact identity must match
// the manifest entry in the pinned generation.
std::shared_ptr<const GenerationAdviceOwner> PinGenerationAdviceOwner(
    const std::string& source,
    const std::string& checked_identity);
// Strict paged/atom chunks are newly written (never hard-linked on retention).
// Their committed manifest entry includes ctime. Call only after bounded
// checksum/structure validation using the descriptor's full identity. A null
// result requires fallback; a successful owner retains the generation lease.
std::shared_ptr<const GenerationAdviceOwner> PinCommittedGenerationPage(
    const std::string& source,
    const std::string& checked_identity);
// Returns the exact outer manifest identity for the checked graph owner.
std::string CheckedArtifactGenerationManifest(
    const std::string& source,
    const std::string& checked_identity,
    const std::shared_ptr<const GenerationAdviceOwner>& owner);
// Tracks a verified physical component file, including its publication lease.
struct GenerationComponentOrigin {
  std::string generation, artifact, manifest_identity, file_identity;
  size_t payload_bytes = 0;
  unsigned depth = 0;
  std::shared_ptr<const GenerationAdviceOwner> owner;
  bool Acquire(const std::string& root);
};
using GenerationComponentOrigins =
    std::map<std::string, GenerationComponentOrigin, std::less<>>;

// Fixed-capacity draft catalog owns only existing immutable origin aliases.
class BoundedComponentOrigins {
 public:
  explicit BoundedComponentOrigins(
      std::shared_ptr<capsule_arena::MappedReservationMemoryResource> resource)
      : resource_(std::move(resource)) {}
  static std::shared_ptr<BoundedComponentOrigins> Create(
      const std::shared_ptr<capsule_arena::MappedReservationMemoryResource>&
          resource) {
    if (!resource)
      return {};
    return std::allocate_shared<BoundedComponentOrigins>(
        capsule_arena::SharedResourceAllocator<BoundedComponentOrigins>(
            resource),
        resource);
  }
  bool Push(std::string_view name,
            std::shared_ptr<const GenerationComponentOrigin> origin);
  size_t size() const { return size_; }
  std::pmr::memory_resource* resource() const { return resource_.get(); }
  const std::shared_ptr<capsule_arena::MappedReservationMemoryResource>&
  Resource() const {
    return resource_;
  }
  std::string_view Name(size_t index) const;
  const std::shared_ptr<const GenerationComponentOrigin>& Origin(
      size_t index) const;
  bool IsSealedForBudget(const void* budget) const {
    return resource_ && resource_->IsSealedForBudget(budget);
  }

 private:
  struct Entry {
    std::array<char, 256> name{};
    uint16_t length = 0;
    std::shared_ptr<const GenerationComponentOrigin> origin;
  };
  std::shared_ptr<capsule_arena::MappedReservationMemoryResource> resource_;
  std::array<Entry, 8> entries_{};
  size_t size_ = 0;
};

bool ReadGenerationComponentOrigins(
    const std::string& path,
    const std::shared_ptr<const GenerationAdviceOwner>& publication,
    size_t budget,
    GenerationComponentOrigins* origins,
    std::string* catalog_identity);
bool StageGenerationComponentOrigins(
    std::string_view path,
    std::shared_ptr<BoundedComponentOrigins> origins,
    size_t caller_owned,
    size_t budget,
    std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation> charge,
    std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>
        validation_charge);

// A typed atom append refers to the exact prior committed graph and its
// namespace. The new generation owns the append. The old one owns its base.
struct GenerationAtomParent {
  std::string source, graph_identity, manifest_identity;
  std::shared_ptr<const GenerationAdviceOwner> owner;
};
bool ReadGenerationAtomParent(
    const std::string& graph_source,
    const std::shared_ptr<const GenerationAdviceOwner>& publication,
    size_t budget,
    GenerationAtomParent* parent,
    std::string* reference_identity);
bool StageGenerationAtomParent(const std::string& path,
                               const GenerationAtomParent& parent,
                               size_t caller_owned,
                               size_t budget,
                               std::function<bool()> current,
                               std::string* staged_name);

// A checked reference maps a graph manifest to a leased predecessor within
// this publication root. Empty/false means ordinary fallback.
std::string ActivateGenerationGraphReference(
    const std::string& reference_source,
    const std::string& checked_identity,
    std::string* origin_manifest_identity = nullptr);
// An optional Store acquisition can discard a newly activated origin on
// refusal. A previously active exact reference stays owned by earlier users.
bool GenerationGraphReferenceActive();
// Keep only the explicitly returned immutable owner after a scoped prime.
void ReleaseGenerationAdviceSelection() noexcept;
void RollbackNewGenerationGraphReference() noexcept;
// Return the independently checked reference manifest identity only while its
// exact origin and lease remain valid. Empty means no checked reference.
std::string CheckedGenerationReferenceManifest(
    const std::string& graph_source,
    const std::string& graph_identity);
bool StageGenerationGraphReference(
    const std::string& graph_source,
    const std::string& checked_identity,
    size_t caller_owned,
    size_t draft_budget,
    std::string* staged_name,
    std::string* origin_manifest_identity = nullptr);
// Use only the already selected and pinned generation. The supplied resource
// must own its allocation capacity in the shared generation draft budget.
bool StageBoundedGenerationGraphReference(
    const std::string& graph_source,
    const std::string& checked_identity,
    const std::shared_ptr<const GenerationAdviceOwner>& owner,
    const std::shared_ptr<capsule_arena::MappedReservationMemoryResource>&
        workspace,
    const std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>&
        workspace_charge,
    BoundedAdviceNames* staged_names,
    std::string_view* origin_manifest_identity);
// Retain only an immutable chunk read/checked by this invocation while its
// previous generation lease is held. The checked payload remains a fallback
// if the source metadata changes or hard-link retention is unavailable.
bool RetainCheckedGenerationAdvice(
    const std::string& path,
    const std::string& source,
    const std::string& checked_identity,
    std::shared_ptr<const std::string> checked_payload);
// Launchers consume the coherent bundle even when a caller-owned cache alias
// prevents reuse by the regeneration checker.
std::string CurrentGenerationPointer();
// Current private transaction directory; empty outside publication.
std::string GenerationStagingDirectory();
// Test the sealed-file and child-visible procfs facilities before choosing
// optional sharded publication. Unsupported hosts use ordinary emission.
bool OwnedEmissionGraphSupported();
bool ValidateGenerationEmissionBinding(std::string_view line,
                                       const std::string& directory);
// Only resident update children opt in to receipt I/O.
void EnableGenerationPublicationReceipt();
enum class GenerationPublicationPhase { kNotAttempted, kAttempted, kActivated };
// The opt-in worker observes the transaction without acquiring another lease.
void ObserveGenerationPublication(GenerationPublicationPhase* phase);
// Receipt is populated only after this session commits a checked transaction.
bool GenerationPublicationReceipt(std::string* directory,
                                  std::string* manifest_identity);
// Pins the current selection against cooperating publication writers.
class GenerationSelectionFence {
 public:
  GenerationSelectionFence(const std::string& directory,
                           std::string_view manifest_identity);
  ~GenerationSelectionFence();
  GenerationSelectionFence(const GenerationSelectionFence&) = delete;
  GenerationSelectionFence& operator=(const GenerationSelectionFence&) = delete;
  bool valid() const { return valid_; }

 private:
  int descriptor_ = -1;
  bool valid_ = false;
};
std::string GenerationPath(const std::string& directory,
                           const std::string& name);
// A sealed loader and its selected generation lease share one lifetime.
class GenerationOwnedEmissionGraph {
 public:
  ~GenerationOwnedEmissionGraph();
  GenerationOwnedEmissionGraph(const GenerationOwnedEmissionGraph&) = delete;
  GenerationOwnedEmissionGraph& operator=(const GenerationOwnedEmissionGraph&) =
      delete;
  int descriptor() const { return descriptor_; }
  size_t charged_bytes() const { return charge_->bytes(); }

 private:
  friend class GenerationReader;
  GenerationOwnedEmissionGraph() = default;
  int descriptor_ = -1, lease_ = -1;
  std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation> charge_;
};
class GenerationReader {
 public:
  enum class EmissionValidation { kEager, kOwnedLoader };
  // With no explicit directory, pin the current invocation's published bundle.
  explicit GenerationReader(
      const std::string& directory = "",
      EmissionValidation emission = EmissionValidation::kEager);
  ~GenerationReader();
  GenerationReader(const GenerationReader&) = delete;
  GenerationReader& operator=(const GenerationReader&) = delete;
  int InheritLease();
  // A bounded, sealed loader representation of the checked shard sequence.
  // Returns empty when the platform or the selected generation cannot support
  // it.
  std::shared_ptr<const GenerationOwnedEmissionGraph> OpenOwnedEmissionGraph(
      const std::string& graph,
      size_t budget = 128 * 1024 * 1024) const;
  bool has_emission_shards() const {
    return artifact_identities_.count(".omktr-shard-manifest") != 0;
  }
  bool valid() const { return valid_; }
  bool has_lease() const { return descriptor_ >= 0; }
  const std::string& directory() const { return directory_; }
  const std::string& recipe_manifest_identity() const {
    return recipe_manifest_identity_;
  }

 private:
  int descriptor_ = -1;
  bool valid_ = false;
  std::string directory_, previous_, recipe_manifest_identity_;
  std::map<std::string, std::string> artifact_identities_;
};

// Validate the complete managed alias set before reuse or publication.
void CheckManagedOutputs();

class GenerationTransaction {
 public:
  GenerationTransaction();
  ~GenerationTransaction();
  GenerationTransaction(const GenerationTransaction&) = delete;
  GenerationTransaction& operator=(const GenerationTransaction&) = delete;
  void SyncObjects();
  void SetRequiredRecipeDescriptors(
      RecipeDescriptorAuthority proofs,
      bool inline_authority,
      std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation> draft);
  void EnableObservationIdentity() { observe_manifest_ = true; }
  void Commit();
  // Read the latest coherent advice under this transaction's writer lock.
  // An empty payload means the checked generation has no such advice.
  bool LatestAdvice(const std::string& name,
                    size_t limit,
                    std::string* generation,
                    std::string* payload) const;
  const std::string& root() const { return root_; }
  const std::string& directory() const { return directory_; }
  bool ObservationManifestCurrent() const;
  bool ObservationManifestMatches(
      const std::array<uint64_t, 8>& identity) const {
    return observation_manifest_verified_ &&
           identity == observation_manifest_identity_;
  }

 private:
  int lock_ = -1;
  std::string root_, directory_, previous_;
  std::array<uint64_t, 8> observation_manifest_identity_{};
  RecipeDescriptorAuthority required_recipe_descriptors_;
  std::shared_ptr<capsule_arena::ComponentSnapshot::Reservation>
      recipe_descriptor_draft_;
  const GenerationTransaction* previous_writer_ = nullptr;
  bool committed_ = false;
  bool observe_manifest_ = false;
  bool observation_manifest_verified_ = false;
  bool inline_recipe_authority_ = false;
  GraphObjectBatch objects_;
};
#endif
