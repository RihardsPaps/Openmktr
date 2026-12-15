// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include "../src/generation.h"

#include <fcntl.h>
#include <limits.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <vector>

#include "../src/capsule_atom_pages.h"
#include "../src/capsule_atom_store.h"
#include "../src/fileutil.h"
#include "../src/flags.h"
#include "../src/graph_capsule.h"
#include "../src/session.h"

bool fail_allocation = false;
bool allocation_failed = false;
size_t watched_allocation_minimum = 0;
bool watched_allocation = false;
void* operator new(std::size_t size) {
  if (watched_allocation_minimum && size >= watched_allocation_minimum)
    watched_allocation = true;
  if (fail_allocation) {
    allocation_failed = true;
    throw std::bad_alloc();
  }
  if (void* p = std::malloc(size ? size : 1))
    return p;
  throw std::bad_alloc();
}
void operator delete(void* p) noexcept {
  std::free(p);
}
void operator delete(void* p, std::size_t) noexcept {
  std::free(p);
}

namespace fs = std::filesystem;
namespace {
constexpr char kPage[] = ".kati_capsules.chunk-paged-n0";
constexpr char kGraph[] = ".kati_capsules.chunk-paged-manifest";
constexpr char kLegacy[] = ".kati_capsules.chunk-legacy";
constexpr char kWitness[] = ".kati_capsules.chunk-paged-atom-witness";
constexpr char kAtomManifest[] = ".kati_capsules.chunk-atom-manifest";
constexpr char kAtomPage[] = ".kati_capsules.chunk-atom-page0";

enum class StreamFault { kWriteFailure, kReplaceAfterWrite, kReplaceAtDiscard };
StreamFault stream_fault = StreamFault::kWriteFailure;
bool StreamFaultHook(StreamedAdviceTestPhase phase,
                     const char* path,
                     int) noexcept {
  if (stream_fault == StreamFault::kWriteFailure &&
      phase == StreamedAdviceTestPhase::kAfterOpen)
    return false;
  const bool replace = (stream_fault == StreamFault::kReplaceAfterWrite &&
                        phase == StreamedAdviceTestPhase::kAfterWrite) ||
                       (stream_fault == StreamFault::kReplaceAtDiscard &&
                        phase == StreamedAdviceTestPhase::kBeforeDiscard);
  if (!replace)
    return true;
  char displaced[PATH_MAX];
  const int length =
      snprintf(displaced, sizeof(displaced), "%s.displaced", path);
  assert(length > 0 && static_cast<size_t>(length) < sizeof(displaced));
  assert(rename(path, displaced) == 0);
  const int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  assert(fd >= 0);
  constexpr char replacement[] = "replacement";
  assert(write(fd, replacement, sizeof(replacement) - 1) ==
         static_cast<ssize_t>(sizeof(replacement) - 1));
  assert(close(fd) == 0);
  return true;
}

void Configure(const std::string& root) {
  g_flags.ninja_dir = root.c_str();
  g_flags.generate_ninja = true;
  g_flags.graph_capsules = Flags::IncrementalEmission::kReuse;
}

void SealBundle(GenerationTransaction* transaction);
void Seed(const std::string& root);
std::string Select(const std::string& root);

void BoundedStagedOwnership(const std::string& root) {
  fs::create_directories(root);
  BuildSession session;
  Configure(root);
  auto budget = GenerationDraftBudget();
  assert(budget->retained_bytes() == 0);
  auto held = budget->Reserve(capsule_admission::kDraftLimit);
  assert(held && held->bytes() == capsule_admission::kDraftLimit);
  assert(!WriteGenerationAdviceBounded(root + "/" + kPage, "bounded", 0,
                                       capsule_admission::kDraftLimit));
  held.reset();
  held = budget->Reserve(capsule_admission::kDraftLimit - 1);
  assert(held && held->bytes() == capsule_admission::kDraftLimit - 1);
  assert(!WriteGenerationAdviceBounded(root + "/" + kPage, "bounded", 0,
                                       capsule_admission::kDraftLimit));
  held.reset();
  held = budget->Reserve(capsule_admission::kDraftLimit - 128);
  assert(held && held->bytes() == capsule_admission::kDraftLimit - 128);
  assert(!WriteGenerationAdviceBounded(root + "/" + kPage, "bounded", 0,
                                       capsule_admission::kDraftLimit));
  assert(budget->retained_bytes() == capsule_admission::kDraftLimit - 128);
  held.reset();
  assert(fs::create_directory(root + "/" + kPage));
  assert(!WriteGenerationAdviceBounded(root + "/" + kPage, "bounded", 0,
                                       capsule_admission::kDraftLimit));
  assert(!budget->retained_bytes());
  assert(fs::remove(root + "/" + kPage));
  assert(WriteGenerationAdviceBounded(root + "/" + kPage, "bounded", 0,
                                      capsule_admission::kDraftLimit));
  assert(budget->retained_bytes() > 0);
  BoundedAdviceNames names;
  assert(names.Push(kPage) && names.size() == 1 && names.At(0) == kPage);
  DiscardStagedGenerationAdvice(names, 1);
  assert(budget->retained_bytes() == 0);
  names.Pop();
  assert(!names.size() && names.At(0).empty());
  for (size_t i = 0; i < 256; ++i)
    assert(names.Push(kPage));
  assert(!names.Push(kPage));
  const auto engine = g_flags.capsule_engine;
  g_flags.capsule_engine = Flags::CapsuleEngine::kArena;
  held = budget->Reserve(capsule_admission::kDraftLimit);
  assert(held && held->bytes() == capsule_admission::kDraftLimit);
  assert(!WriteGenerationAdvice(root + "/.kati_capsules", {"root"}));
  held.reset();
  assert(WriteGenerationAdvice(root + "/.kati_capsules", {"root"}));
  assert(budget->retained_bytes() > 0);
  const size_t staged = GenerationAdviceStagedCapacity();
  held = budget->Reserve(capsule_admission::kDraftLimit);
  assert(held && held->bytes() > 0);
  assert(!WriteGenerationAdvice(root + "/.kati_capsules", {"replacement"}));
  assert(GenerationAdviceStagedCapacity() == staged);
  held.reset();
  {
    GenerationTransaction transaction;
    SealBundle(&transaction);
  }
  std::string saved;
  assert(ReadGraphCache(ReadGenerationAdvicePath(root + "/.kati_capsules"),
                        &saved));
  assert(saved == "root");
  DiscardStagedGenerationAdvice({".kati_capsules"}, 1);
  assert(budget->retained_bytes() == 0);
  g_flags.capsule_engine = engine;
}

void StreamedStagedOwnership(const std::string& root) {
  fs::create_directories(root);
  auto phase = GenerationPublicationPhase::kNotAttempted;
  BuildSession session;
  Configure(root);
  EnableGenerationPublicationReceipt();
  ObserveGenerationPublication(&phase);
  auto budget = GenerationDraftBudget();
  assert(!budget->retained_bytes());
  std::string committed;
  std::string published, manifest_identity;
  assert(!GenerationPublicationReceipt(&published, &manifest_identity));
  assert(phase == GenerationPublicationPhase::kNotAttempted);
  {
    GenerationTransaction transaction;
    committed = transaction.directory();
    assert(phase == GenerationPublicationPhase::kAttempted);
    auto held = budget->Reserve(capsule_admission::kDraftLimit);
    assert(held && held->bytes() == capsule_admission::kDraftLimit);
    assert(!WriteGenerationAdviceStreamingBounded(kPage, "page-one"));
    assert(!fs::exists(committed + "/" + kPage));
    held.reset();
    assert(GenerationAdviceStagedCapacity() == 0);
    assert(WriteGenerationAdviceStreamingBounded(kPage, "page-one"));
    assert(GenerationAdviceStagedCapacity() > 0 &&
           GenerationAdviceStagedCapacity() <= capsule_admission::kDraftLimit);
    assert(!WriteGenerationAdviceStreamingBounded(kPage, "duplicate"));
    assert(!WriteGenerationAdvice(kPage, {"buffered"}));
    assert(!WriteGenerationAdviceBounded(kPage, "bounded", 0,
                                         capsule_admission::kDraftLimit));
    BoundedAdviceNames names;
    assert(names.Push(kPage));
    DiscardStagedGenerationAdvice(names, names.size());
    assert(!fs::exists(committed + "/" + kPage));
    assert(!budget->retained_bytes());
    assert(GenerationAdviceStagedCapacity() == 0);
    assert(WriteGenerationAdviceStreamingBounded(kPage, "page-one"));
    assert(WriteGenerationAdviceStreamingBounded(kGraph, "graph"));
    assert(!GenerationPublicationReceipt(&published, &manifest_identity));
    SealBundle(&transaction);
    assert(phase == GenerationPublicationPhase::kActivated);
    assert(GenerationPublicationReceipt(&published, &manifest_identity));
    assert(published == committed);
    assert(manifest_identity == GetFileIdentity(committed + "/manifest"));
  }
  assert(!budget->retained_bytes());
  std::string payload;
  assert(ReadGraphCache(committed + "/" + kPage, &payload));
  assert(payload == "page-one");
  assert(ReadGraphCache(committed + "/" + kGraph, &payload));
  assert(payload == "graph");
  std::string manifest;
  assert(ReadGraphCache(committed + "/manifest", &manifest));
  std::string_view input(manifest), version, name, identity;
  assert(ConsumeGraphStringView(&input, &version) &&
         version == "generation-v1");
  bool saw_page = false, saw_graph = false;
  while (!input.empty()) {
    assert(ConsumeGraphStringView(&input, &name));
    assert(ConsumeGraphStringView(&input, &identity));
    if (name == kPage || name == kGraph) {
      assert(identity == GetFileIdentity(committed + "/" + std::string(name)));
      (name == kPage ? saw_page : saw_graph) = true;
    }
  }
  assert(saw_page && saw_graph);
  std::string rejected;
  {
    GenerationTransaction transaction;
    rejected = transaction.directory();
    assert(WriteGenerationAdviceStreamingBounded(kPage, "original"));
    {
      std::ofstream changed(rejected + "/" + kPage, std::ios::app);
      changed << 'x';
    }
    BoundedAdviceNames changed_names;
    assert(changed_names.Push(kPage));
    DiscardStagedGenerationAdvice(changed_names, changed_names.size());
    assert(fs::exists(rejected + "/" + kPage));
    bool refused = false;
    try {
      SealBundle(&transaction);
    } catch (...) {
      refused = true;
    }
    assert(refused);
    assert(phase == GenerationPublicationPhase::kAttempted);
  }
  assert(!fs::exists(rejected));
  assert(fs::canonical(root + "/build.ninja").parent_path() ==
         fs::canonical(committed));
  assert(!budget->retained_bytes());
}

void StreamedFaults(const std::string& root) {
  for (int i = 0; i < 3; ++i) {
    const std::string location = root + "/" + std::to_string(i);
    fs::create_directories(location);
    BuildSession session;
    Configure(location);
    auto budget = GenerationDraftBudget();
    assert(!budget->retained_bytes());
    std::string private_directory;
    {
      GenerationTransaction transaction;
      private_directory = transaction.directory();
      stream_fault = static_cast<StreamFault>(i);
      SetStreamedAdviceTestHook(&StreamFaultHook);
      const bool staged = WriteGenerationAdviceStreamingBounded(kPage, "page");
      if (stream_fault == StreamFault::kReplaceAtDiscard) {
        assert(staged);
        BoundedAdviceNames names;
        assert(names.Push(kPage));
        DiscardStagedGenerationAdvice(names, names.size());
      } else {
        assert(!staged);
      }
      SetStreamedAdviceTestHook(nullptr);
      const auto private_page = private_directory + "/" + kPage;
      assert(fs::exists(private_page));
      if (stream_fault != StreamFault::kWriteFailure) {
        std::ifstream replacement(private_page);
        std::string contents;
        replacement >> contents;
        assert(contents == "replacement");
      }
      bool refused = false;
      try {
        SealBundle(&transaction);
      } catch (...) {
        refused = true;
      }
      assert(refused);
    }
    assert(!fs::exists(private_directory));
    assert(!budget->retained_bytes());
  }
}

void StreamedCommitPressure(const std::string& root) {
  Seed(root);
  BuildSession session;
  Configure(root);
  const auto selected = Select(root);
  const auto current = fs::path(selected).parent_path() / "current";
  auto budget = GenerationDraftBudget();
  assert(!budget->retained_bytes());
  std::string private_directory;
  {
    GenerationTransaction transaction;
    private_directory = transaction.directory();
    for (size_t i = 0; i < 220; ++i) {
      const std::string name = ".kati_capsules.chunk-paged-" +
                               std::to_string(i) + std::string(210, 'x');
      assert(WriteGenerationAdviceStreamingBounded(name, "x"));
    }
    auto held = budget->Reserve(capsule_admission::kDraftLimit);
    assert(held && held->bytes() > 0 &&
           budget->retained_bytes() == capsule_admission::kDraftLimit);
    bool refused = false;
    try {
      SealBundle(&transaction);
    } catch (...) {
      refused = true;
    }
    assert(refused);
    held.reset();
  }
  assert(!fs::exists(private_directory));
  assert(fs::canonical(current).string() == selected);
  assert(!budget->retained_bytes());
}

void SealBundle(GenerationTransaction* transaction) {
  for (const char* name :
       {"build.ninja", "env.sh", "ninja.sh", ".kati_stamp"}) {
    std::ofstream file(transaction->directory() + "/" + name);
    file << "fixture\n";
    assert(file.good());
  }
  transaction->Commit();
}

void Seed(const std::string& root) {
  fs::create_directories(root);
  BuildSession session;
  Configure(root);
  assert(WriteGenerationAdvice(root + "/" + kPage, {"page-one"}));
  assert(WriteGenerationAdvice(root + "/" + kGraph, {"graph"}));
  assert(WriteGenerationAdvice(root + "/" + kLegacy, {"legacy"}));
  capsule_arena::AtomTable::Builder builder;
  assert(builder.Intern<capsule_arena::NameId>("atom-one"));
  auto expected = builder.Freeze(1);
  capsule_arena::AtomPageReceipt receipt;
  auto pages =
      capsule_arena::AtomPageSet::Build(*expected, 1024 * 1024, &receipt);
  assert(pages && pages->page_count() == 1);
  const std::string witness = expected->Encode();
  assert(WriteGenerationAdvice(root + "/" + kWitness, {witness}));
  assert(
      WriteGenerationAdvice(root + "/" + kAtomManifest, {pages->manifest()}));
  assert(WriteGenerationAdvice(root + "/" + kAtomPage, {pages->page(0)}));
  GenerationTransaction transaction;
  SealBundle(&transaction);
}

std::string Select(const std::string& root) {
  const auto entry = ReadGenerationAdvicePath(root + "/.kati_capsules");
  return fs::path(entry).parent_path().string();
}

std::string Read(const std::string& file, GraphCacheIo* io) {
  std::string payload;
  assert(ReadGraphCache(file, &payload, nullptr, io));
  assert(!io->file_identity.empty());
  return payload;
}

void RewriteInPlace(const std::string& root,
                    const std::string& file,
                    const std::string& payload) {
  const std::string replacement = root + "/replacement";
  assert(WriteGraphCache(replacement, payload));
  struct stat before{}, source{};
  assert(stat(file.c_str(), &before) == 0);
  assert(stat(replacement.c_str(), &source) == 0);
  assert(before.st_size == source.st_size);
  std::ifstream stream(replacement, std::ios::binary);
  std::string bytes((std::istreambuf_iterator<char>(stream)), {});
  assert(bytes.size() == static_cast<size_t>(before.st_size));
  int fd = open(file.c_str(), O_WRONLY | O_CLOEXEC);
  assert(fd >= 0);
  assert(pwrite(fd, bytes.data(), bytes.size(), 0) ==
         static_cast<ssize_t>(bytes.size()));
  timespec times[] = {before.st_atim, before.st_mtim};
  assert(futimens(fd, times) == 0);
  assert(close(fd) == 0);
  struct stat after{};
  assert(stat(file.c_str(), &after) == 0);
  assert(before.st_ino == after.st_ino && before.st_size == after.st_size &&
         before.st_mtim.tv_sec == after.st_mtim.tv_sec &&
         before.st_mtim.tv_nsec == after.st_mtim.tv_nsec);
  assert(GetFileIdentityFromStat(before) != GetFileIdentityFromStat(after));
}

void RemovedComponentCatalog(const std::string& root) {
  constexpr char catalog[] = ".kati_capsules.chunk-paged-component-origins";
  Seed(root);
  {
    BuildSession session;
    Configure(root);
    const std::string directory = Select(root);
    GraphCacheIo io;
    Read(directory + "/" + kGraph, &io);
    auto owner =
        PinCommittedGenerationPage(directory + "/" + kGraph, io.file_identity);
    GenerationComponentOrigins absent;
    std::string catalog_identity;
    assert(owner && ReadGenerationComponentOrigins(directory + "/" + catalog,
                                                   owner, 2 * 1024 * 1024,
                                                   &absent, &catalog_identity));
    assert(absent.empty() && catalog_identity.empty());
  }
  {
    BuildSession session;
    Configure(root);
    assert(WriteGenerationAdvice(root + "/" + kGraph, {"another graph"}));
    assert(WriteGenerationAdvice(root + "/" + catalog, {"catalog fixture"}));
    GenerationTransaction transaction;
    SealBundle(&transaction);
  }
  BuildSession session;
  Configure(root);
  const auto directory = Select(root);
  const auto graph = directory + "/" + kGraph;
  GraphCacheIo io;
  Read(graph, &io);
  auto owner = PinCommittedGenerationPage(graph, io.file_identity);
  assert(owner && unlink((directory + "/" + catalog).c_str()) == 0);
  GenerationComponentOrigins removed;
  std::string catalog_identity;
  assert(!ReadGenerationComponentOrigins(directory + "/" + catalog, owner,
                                         2 * 1024 * 1024, &removed,
                                         &catalog_identity));
}

void ComponentOriginReceiptLifetime(const std::string& root) {
  constexpr char component[] = ".kati_capsules.chunk-paged-component-0";
  constexpr char catalog[] = ".kati_capsules.chunk-paged-component-origins";
  fs::create_directories(root);
  {
    BuildSession session;
    Configure(root);
    assert(WriteGenerationAdvice(root + "/" + kGraph, {"graph"}));
    assert(WriteGenerationAdvice(root + "/" + component, {"component"}));
    GenerationTransaction transaction;
    SealBundle(&transaction);
  }
  {
    BuildSession session;
    Configure(root);
    const auto directory = Select(root);
    GraphCacheIo graph_io, page_io;
    Read(directory + "/" + kGraph, &graph_io);
    const auto page = Read(directory + "/" + component, &page_io);
    auto owner = PinCommittedGenerationPage(directory + "/" + component,
                                            page_io.file_identity);
    assert(owner &&
           PinCommittedGenerationPage(directory + "/" + kGraph,
                                      graph_io.file_identity) == owner);
    auto origin = std::make_shared<const GenerationComponentOrigin>(
        GenerationComponentOrigin{
            fs::path(directory).filename().string(), component,
            GetFileIdentity(directory + "/manifest"), page_io.file_identity,
            page.size(), 0, owner});
    auto pool = GenerationDraftBudget();
    assert(pool->retained_bytes() == 0);
    auto scratch_ticket = pool->Reserve(4096);
    auto scratch =
        capsule_arena::MappedReservationMemoryResource::Create(scratch_ticket);
    auto origins = BoundedComponentOrigins::Create(scratch);
    assert(origins && origins->Push(component, origin));
    const size_t required = 4096 + owner->StrictArtifactBytes() +
                            sizeof(component) + origin->generation.capacity() +
                            origin->artifact.capacity() +
                            origin->manifest_identity.capacity() +
                            origin->file_identity.capacity() + 1024;
    auto charge = pool->Reserve(required);
    auto validation_charge = pool->Reserve(1024 * 1024);
    assert(charge && charge->bytes() == required && validation_charge &&
           validation_charge->bytes() == 1024 * 1024);
    {
      auto foreign_pool =
          std::make_shared<capsule_arena::ComponentSnapshot::Budget>(256 *
                                                                     1024);
      auto foreign_ticket = foreign_pool->Reserve(4096);
      auto foreign_resource =
          capsule_arena::MappedReservationMemoryResource::Create(
              foreign_ticket);
      auto foreign_origins = BoundedComponentOrigins::Create(foreign_resource);
      assert(foreign_origins && foreign_origins->Push(component, origin));
      assert(!StageGenerationComponentOrigins(
          root + "/" + catalog, foreign_origins, 0,
          capsule_admission::kDraftLimit, charge, validation_charge));
      foreign_origins.reset();
      foreign_resource.reset();
      foreign_ticket.reset();
      assert(foreign_pool->retained_bytes() == 0);
    }
    const size_t before_bad = pool->retained_bytes();
    {
      auto bad_ticket = pool->Reserve(4096);
      auto bad_resource =
          capsule_arena::MappedReservationMemoryResource::Create(bad_ticket);
      auto bad_origins = BoundedComponentOrigins::Create(bad_resource);
      auto changed = std::make_shared<GenerationComponentOrigin>(*origin);
      changed->file_identity = "not-the-physical-page";
      assert(bad_origins && bad_origins->Push(component, changed));
      auto bad_charge = pool->Reserve(required);
      auto bad_validation = pool->Reserve(1024 * 1024);
      assert(bad_charge && bad_validation);
      assert(!StageGenerationComponentOrigins(root + "/" + catalog, bad_origins,
                                              0, capsule_admission::kDraftLimit,
                                              bad_charge, bad_validation));
    }
    assert(pool->retained_bytes() == before_bad);
    // Separate live ownership, catalog storage, and parser credit may not
    // describe the same reservation as independently covered capacity.
    assert(!StageGenerationComponentOrigins(
        root + "/" + catalog, origins, 0, capsule_admission::kDraftLimit,
        validation_charge, validation_charge));
    assert(!StageGenerationComponentOrigins(root + "/" + catalog, origins, 0,
                                            capsule_admission::kDraftLimit,
                                            scratch_ticket, validation_charge));
    assert(StageGenerationComponentOrigins(root + "/" + catalog, origins, 0,
                                           capsule_admission::kDraftLimit,
                                           charge, validation_charge));
    charge.reset();
    validation_charge.reset();
    origins.reset();
    scratch.reset();
    scratch_ticket.reset();
    assert(pool->retained_bytes() > required);
    DiscardStagedGenerationAdvice({catalog}, 1);
    assert(pool->retained_bytes() == 0);

    auto second_ticket = pool->Reserve(4096);
    auto second_scratch =
        capsule_arena::MappedReservationMemoryResource::Create(second_ticket);
    auto second_origins = BoundedComponentOrigins::Create(second_scratch);
    assert(second_origins && second_origins->Push(component, origin));
    auto second_charge = pool->Reserve(required);
    auto second_validation = pool->Reserve(1024 * 1024);
    assert(second_charge && second_charge->bytes() == required &&
           second_validation && second_validation->bytes() == 1024 * 1024);
    assert(StageGenerationComponentOrigins(root + "/" + catalog, second_origins,
                                           0, capsule_admission::kDraftLimit,
                                           second_charge, second_validation));
    second_charge.reset();
    second_validation.reset();
    second_origins.reset();
    second_scratch.reset();
    second_ticket.reset();
    {
      GenerationTransaction transaction;
      SealBundle(&transaction);
    }
    assert(pool->retained_bytes() > 0);
    DiscardStagedGenerationAdvice({catalog}, 1);
    assert(pool->retained_bytes() == 0);
  }
}

void SameInode(const std::string& root) {
  Seed(root);
  BuildSession session;
  Configure(root);
  const auto directory = Select(root);
  const auto page = directory + "/" + kPage;
  GraphCacheIo first;
  auto old = std::make_shared<const std::string>(Read(page, &first));
  auto owner = PinCommittedGenerationPage(page, first.file_identity);
  assert(owner && *old == "page-one");
  assert(!PinCommittedGenerationPage(directory + "/" + kLegacy,
                                     first.file_identity));
  RewriteInPlace(root, page, "page-two");
  GraphCacheIo changed;
  assert(Read(page, &changed) == "page-two");
  assert(!PinCommittedGenerationPage(page, changed.file_identity));
  assert(owner && *old == "page-one");
}

void CheckedAtomWitness(const std::string& root) {
  Seed(root);
  BuildSession session;
  Configure(root);
  const auto directory = Select(root);
  GraphCacheIo witness_io, manifest_io, page_io;
  const auto witness = Read(directory + "/" + kWitness, &witness_io);
  const auto manifest = Read(directory + "/" + kAtomManifest, &manifest_io);
  auto bytes = Read(directory + "/" + kAtomPage, &page_io);
  auto proof = PinCommittedGenerationPage(directory + "/" + kWitness,
                                          witness_io.file_identity);
  assert(proof &&
         PinCommittedGenerationPage(directory + "/" + kAtomManifest,
                                    manifest_io.file_identity) == proof &&
         PinCommittedGenerationPage(directory + "/" + kAtomPage,
                                    page_io.file_identity) == proof);
  auto expected = capsule_arena::AtomTable::Decode(witness);
  capsule_arena::AtomPageReceipt receipt;
  auto pages = capsule_arena::AtomPageSet::Open(manifest, {bytes}, 1024 * 1024,
                                                &receipt);
  auto owner = pages->AcquireChecked(*expected, 1024 * 1024, &receipt);
  assert(owner && owner->Get(capsule_arena::NameId{1}) == "atom-one");
  // A checksum-valid same-shaped foreign namespace is not a matching witness.
  bytes.back() = 'x';
  auto foreign = capsule_arena::AtomPageSet::Open(manifest, {bytes},
                                                  1024 * 1024, &receipt);
  assert(foreign && !foreign->AcquireChecked(*expected, 1024 * 1024, &receipt));
  RewriteInPlace(root, directory + "/" + kAtomPage, bytes);
  GraphCacheIo modified;
  assert(Read(directory + "/" + kAtomPage, &modified) == bytes);
  assert(!PinCommittedGenerationPage(directory + "/" + kAtomPage,
                                     modified.file_identity));
  assert(owner->Get(capsule_arena::NameId{1}) == "atom-one");
}

void Replacement(const std::string& root) {
  Seed(root);
  BuildSession session;
  Configure(root);
  const auto page = Select(root) + "/" + kPage;
  GraphCacheIo first;
  auto old = Read(page, &first);
  auto owner = PinCommittedGenerationPage(page, first.file_identity);
  assert(owner && WriteGraphCache(page, "page-two"));
  GraphCacheIo replacement;
  assert(Read(page, &replacement) == "page-two");
  assert(!PinCommittedGenerationPage(page, replacement.file_identity));
  assert(old == "page-one" && owner);
}

void ColdOldPage(const std::string& root) {
  Seed(root);
  std::shared_ptr<const GenerationAdviceOwner> authority;
  std::string old_page;
  {
    BuildSession session;
    Configure(root);
    const auto directory = Select(root);
    old_page = directory + "/" + kPage;
    GraphCacheIo io;
    Read(directory + "/" + kGraph, &io);
    authority = GenerationAdviceOwner::OpenStrictOrigin(
        directory, GetFileIdentity(directory + "/manifest"));
    assert(authority && authority->OwnsStrictArtifact(directory + "/" + kGraph,
                                                      io.file_identity));
  }
  {
    BuildSession session;
    Configure(root);
    assert(WriteGenerationAdvice(root + "/" + kPage, {"new-page"}));
    GenerationTransaction transaction;
    SealBundle(&transaction);
  }
  {
    BuildSession session;
    Configure(root);
    const auto current = Select(root);
    GraphCacheIo current_io, old_io;
    assert(Read(current + "/" + kPage, &current_io) == "new-page");
    assert(PinCommittedGenerationPage(current + "/" + kPage,
                                      current_io.file_identity));
    const auto old = Read(old_page, &old_io);
    assert(old == "page-one" &&
           authority->OwnsStrictArtifact(old_page, old_io.file_identity));
    assert(!authority->OwnsStrictArtifact(current + "/" + kPage,
                                          current_io.file_identity));
    assert(WriteGraphCache(old_page, "replacement"));
    GraphCacheIo replaced;
    Read(old_page, &replaced);
    assert(!authority->OwnsStrictArtifact(old_page, replaced.file_identity));
    assert(old == "page-one");
  }
}

void ColdOldComponent(const std::string& root) {
  using namespace capsule_arena;
  fs::create_directories(root);
  AtomTable::Builder atoms_builder;
  const auto first_name = atoms_builder.Intern<NameId>("first");
  const auto second_name = atoms_builder.Intern<NameId>("second");
  const auto scope = atoms_builder.Intern<ScopeId>("scope");
  const auto shape = atoms_builder.Intern<InputListId>("shape");
  auto atoms = atoms_builder.Freeze(1);
  GraphPages::Builder graph_builder(atoms);
  GraphNode first_node, second_node;
  first_node.names[0] = first_node.names[1] = first_name;
  first_node.scope = scope;
  first_node.shape = shape;
  second_node = first_node;
  second_node.names[0] = second_node.names[1] = second_name;
  assert(graph_builder.AddNode(first_node));
  assert(graph_builder.AddNode(second_node));
  auto graph = graph_builder.Freeze();
  ComponentSnapshot::Bundle bundle;
  assert(graph && ComponentSnapshot::Build(*graph, 1024 * 1024, &bundle));
  assert(bundle.pages.size() == 2);
  const std::string prefix = ".kati_capsules.chunk-paged-component-";
  {
    BuildSession session;
    Configure(root);
    assert(WriteGenerationAdvice(root + "/" + kGraph, {"graph"}));
    for (size_t i = 0; i < bundle.pages.size(); ++i)
      assert(WriteGenerationAdvice(root + "/" + prefix + std::to_string(i),
                                   {bundle.pages[i]}));
    GenerationTransaction transaction;
    SealBundle(&transaction);
  }
  std::shared_ptr<const ComponentSnapshot> index;
  ComponentSnapshot::Lease old_first;
  std::string old_directory;
  {
    BuildSession session;
    Configure(root);
    old_directory = Select(root);
    GraphCacheIo io;
    Read(old_directory + "/" + kGraph, &io);
    auto authority = GenerationAdviceOwner::OpenStrictOrigin(
        old_directory, GetFileIdentity(old_directory + "/manifest"));
    assert(authority && authority->OwnsStrictArtifact(
                            old_directory + "/" + kGraph, io.file_identity));
    index = ComponentSnapshot::OpenIndex(
        bundle.index, atoms,
        [old_directory, prefix, authority](uint32_t component, size_t) {
          const auto path =
              old_directory + "/" + prefix + std::to_string(component);
          return graph_capsule::OpenCommittedComponentPage(
              path,
              [path, authority](size_t, const std::string& identity) {
                return authority->OwnsStrictArtifact(path, identity);
              },
              path.capacity() + sizeof(authority));
        },
        1024 * 1024);
    assert(index);
    old_first = index->Open(atoms.get(), first_name, 1024 * 1024);
    assert(old_first.page);
  }
  {
    BuildSession session;
    Configure(root);
    assert(WriteGenerationAdvice(root + "/" + kGraph, {"new-graph"}));
    GenerationTransaction transaction;
    SealBundle(&transaction);
  }
  {
    BuildSession session;
    Configure(root);
    const auto current = Select(root);
    GraphCacheIo io;
    assert(Read(current + "/" + kGraph, &io) == "new-graph");
    assert(
        PinCommittedGenerationPage(current + "/" + kGraph, io.file_identity));
    auto old_second = index->Open(atoms.get(), second_name, 1024 * 1024);
    assert(old_second.page &&
           NodeView(SnapshotHandle{old_second.page.get(), old_second.ordinal})
                   .name(0) == "second");
    assert(WriteGraphCache(old_directory + "/" + prefix + "1", "replaced"));
    assert(!index->Open(atoms.get(), second_name, 1024 * 1024).page);
    assert(NodeView(SnapshotHandle{old_second.page.get(), old_second.ordinal})
               .name(0) == "second");
    assert(NodeView(SnapshotHandle{old_first.page.get(), old_first.ordinal})
               .name(0) == "first");
  }
}

void Retention(const std::string& root) {
  Seed(root);
  std::string old_page, old_legacy, new_directory;
  {
    BuildSession session;
    Configure(root);
    const auto directory = Select(root);
    old_page = directory + "/" + kPage;
    old_legacy = directory + "/" + kLegacy;
    GraphCacheIo page_io, legacy_io;
    auto page = std::make_shared<const std::string>(Read(old_page, &page_io));
    auto legacy =
        std::make_shared<const std::string>(Read(old_legacy, &legacy_io));
    auto owner = PinCommittedGenerationPage(old_page, page_io.file_identity);
    assert(owner && PinGenerationAdviceOwner(old_legacy,
                                             legacy_io.file_identity) == owner);
    assert(RetainCheckedGenerationAdvice(root + "/" + kPage, old_page,
                                         page_io.file_identity, page));
    assert(RetainCheckedGenerationAdvice(root + "/" + kLegacy, old_legacy,
                                         legacy_io.file_identity, legacy));
    GenerationTransaction transaction;
    new_directory = transaction.directory();
    SealBundle(&transaction);
    struct stat p1{}, p2{}, l1{}, l2{};
    assert(stat(old_page.c_str(), &p1) == 0 &&
           stat((new_directory + "/" + kPage).c_str(), &p2) == 0 &&
           stat(old_legacy.c_str(), &l1) == 0 &&
           stat((new_directory + "/" + kLegacy).c_str(), &l2) == 0);
    assert(p1.st_ino != p2.st_ino && l1.st_ino == l2.st_ino);
    assert(PinCommittedGenerationPage(old_page, page_io.file_identity) ==
           owner);
    GraphCacheIo reread;
    assert(Read(old_legacy, &reread) == "legacy");
    assert(PinGenerationAdviceOwner(old_legacy, reread.file_identity) == owner);
  }
  {
    BuildSession session;
    Configure(root);
    const auto directory = Select(root);
    assert(directory == new_directory);
    GraphCacheIo page_io, legacy_io;
    assert(Read(directory + "/" + kPage, &page_io) == "page-one");
    assert(Read(directory + "/" + kLegacy, &legacy_io) == "legacy");
    assert(PinCommittedGenerationPage(directory + "/" + kPage,
                                      page_io.file_identity));
    assert(PinGenerationAdviceOwner(directory + "/" + kLegacy,
                                    legacy_io.file_identity));
  }
}

void OldManifest(const std::string& root) {
  Seed(root);
  std::string directory;
  {
    BuildSession session;
    Configure(root);
    directory = Select(root);
  }
  std::string manifest;
  assert(ReadGraphCache(directory + "/manifest", &manifest));
  struct stat old{};
  assert(stat((directory + "/" + kPage).c_str(), &old) == 0);
  std::string old_identity = "immutable-advice-v1";
  for (const auto& value :
       {std::to_string(old.st_dev), std::to_string(old.st_ino),
        std::to_string(old.st_size), std::to_string(old.st_mode),
        std::to_string(old.st_mtim.tv_sec),
        std::to_string(old.st_mtim.tv_nsec)})
    AppendGraphString(value, &old_identity);
  std::string_view input(manifest);
  std::string part, rebuilt;
  assert(ConsumeGraphString(&input, &part));
  AppendGraphString(part, &rebuilt);
  while (!input.empty()) {
    std::string name, identity;
    assert(ConsumeGraphString(&input, &name) &&
           ConsumeGraphString(&input, &identity));
    AppendGraphString(name, &rebuilt);
    AppendGraphString(name == kPage ? old_identity : identity, &rebuilt);
  }
  assert(WriteGraphCache(directory + "/manifest", rebuilt));
  {
    BuildSession session;
    Configure(root);
    Select(root);
    GraphCacheIo io;
    Read(directory + "/" + kPage, &io);
    assert(
        !PinCommittedGenerationPage(directory + "/" + kPage, io.file_identity));
  }
  assert(WriteGraphCache(directory + "/manifest", "malformed"));
  {
    BuildSession session;
    Configure(root);
    Select(root);
    GraphCacheIo io;
    Read(directory + "/" + kPage, &io);
    assert(
        !PinCommittedGenerationPage(directory + "/" + kPage, io.file_identity));
  }
}

void BadReferences(const std::string& root, int mode) {
  Seed(root);
  {
    BuildSession session;
    Configure(root);
    const auto origin = Select(root);
    GraphCacheIo graph_io, manifest_io;
    Read(origin + "/" + kGraph, &graph_io);
    std::string manifest;
    assert(
        ReadGraphCache(origin + "/manifest", &manifest, nullptr, &manifest_io));
    GenerationTransaction transaction;
    std::string reference;
    const std::string generation =
        mode == 1   ? fs::path(transaction.directory()).filename().string()
        : mode == 2 ? "../escape"
                    : fs::path(origin).filename().string();
    for (const auto& field :
         {std::string("graph-reference-v1"), generation, std::string(kGraph),
          manifest_io.file_identity, graph_io.file_identity})
      AppendGraphString(field, &reference);
    const std::string name = ".kati_capsules.chunk-paged-ref";
    assert(WriteGenerationAdvice(root + "/" + name, {reference}));
    if (mode == 3)
      assert(WriteGenerationAdvice(root + "/.kati_resolved.chunk-paged-ref",
                                   {reference}));
    SealBundle(&transaction);
  }
  {
    BuildSession session;
    Configure(root);
    const auto directory = Select(root);
    const auto path = directory + "/.kati_capsules.chunk-paged-ref";
    GraphCacheIo io;
    Read(path, &io);
    assert(ActivateGenerationGraphReference(path, io.file_identity).empty());
  }
}

void BoundedReferenceOwnership(const std::string& root) {
  Seed(root);
  BuildSession session;
  Configure(root);
  const auto engine = g_flags.capsule_engine;
  const auto full = g_flags.capsule_full_context;
  const auto snapshot = g_flags.capsule_arena_snapshot;
  const auto validation = g_flags.capsule_validation;
  const auto refresh = g_flags.capsule_refresh;
  const auto admission = g_flags.capsule_admission;
  g_flags.capsule_engine = Flags::CapsuleEngine::kArena;
  g_flags.capsule_full_context = true;
  g_flags.capsule_arena_snapshot = false;
  g_flags.capsule_validation = Flags::CapsuleValidation::kScan;
  g_flags.capsule_refresh = Flags::CapsuleRefresh::kRestart;
  g_flags.capsule_admission = Flags::CapsuleAdmission::kForced;
  const auto origin = Select(root);
  GraphCacheIo io;
  Read(origin + "/" + kGraph, &io);
  const auto owner =
      PinCommittedGenerationPage(origin + "/" + kGraph, io.file_identity);
  assert(owner);
  auto budget = GenerationDraftBudget();
  auto charge = budget->Reserve(4096);
  assert(charge && charge->bytes() == 4096);
  auto workspace =
      capsule_arena::MappedReservationMemoryResource::Create(charge);
  auto names = std::allocate_shared<BoundedAdviceNames>(
      capsule_arena::SharedResourceAllocator<BoundedAdviceNames>(workspace));
  std::string_view manifest;
  assert(!StageBoundedGenerationGraphReference(origin + "/" + kGraph,
                                               io.file_identity, {}, workspace,
                                               charge, names.get(), &manifest));
  assert(!StageBoundedGenerationGraphReference(origin + "/" + kGraph, "wrong",
                                               owner, workspace, charge,
                                               names.get(), &manifest));
  auto other_budget =
      std::make_shared<capsule_arena::ComponentSnapshot::Budget>(
          capsule_admission::kDraftLimit);
  auto other_charge = other_budget->Reserve(4096);
  auto other_workspace =
      capsule_arena::MappedReservationMemoryResource::Create(other_charge);
  assert(!StageBoundedGenerationGraphReference(
      origin + "/" + kGraph, io.file_identity, owner, other_workspace,
      other_charge, names.get(), &manifest));
  auto held = budget->Reserve(capsule_admission::kDraftLimit);
  assert(held && !StageBoundedGenerationGraphReference(
                     origin + "/" + kGraph, io.file_identity, owner, workspace,
                     charge, names.get(), &manifest));
  assert(names->size() == 0);
  held.reset();
  assert(StageBoundedGenerationGraphReference(
      origin + "/" + kGraph, io.file_identity, owner, workspace, charge,
      names.get(), &manifest));
  assert(names->size() == 1 && !manifest.empty());
  DiscardStagedGenerationAdvice(*names, names->size());
  names->Pop();
  {
    std::ofstream changed(origin + "/manifest", std::ios::app);
    changed << 'x';
  }
  assert(!StageBoundedGenerationGraphReference(
      origin + "/" + kGraph, io.file_identity, owner, workspace, charge,
      names.get(), &manifest));
  names.reset();
  workspace.reset();
  charge.reset();
  assert(!budget->retained_bytes());
  g_flags.capsule_engine = engine;
  g_flags.capsule_full_context = full;
  g_flags.capsule_arena_snapshot = snapshot;
  g_flags.capsule_validation = validation;
  g_flags.capsule_refresh = refresh;
  g_flags.capsule_admission = admission;
}

void ForeignRoot(const std::string& root) {
  const std::string local = root + "/local", foreign = root + "/foreign";
  Seed(local);
  Seed(foreign);
  const auto local_directory = fs::path(local) / ".omktr-generations";
  const auto publication_root = fs::directory_iterator(local_directory)->path();
  std::string foreign_directory;
  {
    BuildSession session;
    Configure(foreign);
    const auto origin = Select(foreign);
    GraphCacheIo io;
    Read(origin + "/" + kGraph, &io);
    fs::remove(publication_root / "current");
    fs::create_symlink(origin, publication_root / "current");
    {
      BuildSession local_session;
      Configure(local);
      assert(Select(local) == origin);
      std::string rejected;
      assert(!StageGenerationGraphReference(
          origin + "/" + kGraph, io.file_identity, 0, 1024 * 1024, &rejected));
      assert(rejected.empty());
    }
    Configure(foreign);
    std::string staged;
    assert(StageGenerationGraphReference(
        origin + "/" + kGraph, io.file_identity, 0, 1024 * 1024, &staged));
    assert(WriteGenerationAdvice(foreign + "/" + kGraph, {"graph"}));
    GenerationTransaction transaction;
    SealBundle(&transaction);
    foreign_directory = transaction.directory();
  }
  fs::remove(publication_root / "current");
  fs::create_symlink(foreign_directory, publication_root / "current");
  BuildSession session;
  Configure(local);
  assert(Select(local) == foreign_directory);
  GraphCacheIo io;
  const auto reference = foreign_directory + "/.kati_capsules.chunk-paged-ref";
  Read(reference, &io);
  assert(ActivateGenerationGraphReference(reference, io.file_identity).empty());
  Read(foreign_directory + "/" + kGraph, &io);
  std::string staged;
  assert(!StageGenerationGraphReference(foreign_directory + "/" + kGraph,
                                        io.file_identity, 0, 1024 * 1024,
                                        &staged));
  assert(staged.empty());
}

void InvalidGenerationName(const std::string& root) {
  Seed(root);
  std::string selected;
  {
    BuildSession session;
    Configure(root);
    selected = Select(root);
  }
  const auto publication_root = fs::path(selected).parent_path();
  const auto renamed = publication_root / "not-a-generation";
  fs::rename(selected, renamed);
  fs::remove(publication_root / "current");
  fs::create_symlink(renamed.filename(), publication_root / "current");
  BuildSession session;
  Configure(root);
  assert(Select(root) == renamed.string());
  GraphCacheIo io;
  Read(renamed.string() + "/" + kGraph, &io);
  std::string staged;
  assert(!StageGenerationGraphReference(renamed.string() + "/" + kGraph,
                                        io.file_identity, 0, 1024 * 1024,
                                        &staged));
  assert(staged.empty());
}

uint64_t Collision(std::string_view) {
  return 1;
}

void WrappedCollectionFillsBatch(const std::string& root) {
  Seed(root);
  std::string origin;
  {
    BuildSession session;
    Configure(root);
    origin = Select(root);
  }
  const auto directory = fs::path(origin).parent_path();
  const int lease = open((origin + "/.lease").c_str(), O_RDWR | O_CLOEXEC);
  assert(lease >= 0 && flock(lease, LOCK_SH) == 0);
  for (int i = 0; i < 2; ++i) {
    BuildSession session;
    Configure(root);
    assert(WriteGenerationAdvice(root + "/.kati_capsules", {"replacement"}));
    GenerationTransaction transaction;
    SealBundle(&transaction);
  }
  assert(close(lease) == 0);
  const int exclusive = open((origin + "/.lease").c_str(), O_RDWR | O_CLOEXEC);
  assert(exclusive >= 0 && flock(exclusive, LOCK_EX | LOCK_NB) == 0);
  assert(close(exclusive) == 0);
  const auto decoy = directory / "g-zzzzzzzz";
  assert(fs::create_directory(decoy));
  {
    std::ofstream cursor(directory / ".gc-cursor");
    cursor << fs::path(origin).filename().string();
    assert(cursor.good());
  }
  {
    BuildSession session;
    Configure(root);
    assert(WriteGenerationAdvice(root + "/.kati_capsules", {"replacement"}));
    GenerationTransaction transaction;
    SealBundle(&transaction);
  }
  assert(!fs::exists(origin) && !fs::exists(decoy));
}

void AppendLineage(const std::string& root, const std::string& negative = {}) {
  using namespace capsule_arena;
  fs::create_directories(root);
  std::string graph_payload, append_binding, selector_payload, origin;
  {
    BuildSession session;
    Configure(root);
    AtomTable::Builder initial(nullptr, 1024 * 1024, Collision);
    assert(initial.Intern<NameId>("base").index == 1);
    assert(initial.Intern<RuleId>("base").index == 2);
    auto base = initial.Freeze(1);
    AtomStoreReceipt receipt;
    std::string binding;
    assert(AtomStore::Stage(*base, root + "/.kati_capsules", "base", 0,
                            1024 * 1024, &binding, &receipt));
    for (const auto& field :
         {std::string("paged-graph-manifest-v3"), std::string("1"),
          std::string("1"), std::string("0"), std::string("safe"), binding})
      AppendGraphString(field, &graph_payload);
    assert(WriteGenerationAdvice(root + "/" + kGraph, {graph_payload}));
    GenerationTransaction transaction;
    SealBundle(&transaction);
    origin = transaction.directory();
  }
  std::shared_ptr<const AtomTable> old;
  {
    BuildSession session;
    Configure(root);
    const auto selected = Select(root);
    GraphCacheIo graph_io;
    assert(Read(selected + "/" + kGraph, &graph_io) == graph_payload);
    AtomStoreReceipt receipt;
    auto loaded =
        AtomStore::Load(graph_payload, selected + "/" + kGraph,
                        graph_io.file_identity, 1024 * 1024, &receipt);
    assert(loaded.atoms);
    old = loaded.atoms;
    AtomTable::Builder builder(old, 1024 * 1024);
    assert(builder.Intern<NameId>("new").index == 3);
    assert(builder.Intern<RuleId>("new").index == 4);
    auto current = builder.Freeze(2);
    assert(current && current->Extends(*old));
    AtomTable::Builder foreign(nullptr, 1024 * 1024, Collision);
    assert(foreign.Intern<NameId>("base").index == 1);
    assert(foreign.Intern<RuleId>("base").index == 2);
    assert(foreign.Intern<NameId>("new").index == 3);
    assert(foreign.Intern<RuleId>("new").index == 4);
    auto unrelated = foreign.Freeze(2);
    assert(!unrelated->Extends(*old));
    std::string refused;
    assert(!AtomStore::StageAppend(*old, *unrelated, root + "/.kati_capsules",
                                   "next", 0, 1024 * 1024, &refused, &receipt));
    assert(!AtomStore::StageAppend(*old, *current, root + "/.kati_capsules",
                                   "next", 0, 1, &refused, &receipt));
    assert(GenerationAdviceStagedCapacity() == 0);
    assert(AtomStore::StageAppend(*old, *current, root + "/.kati_capsules",
                                  "next", 0, 1024 * 1024, &append_binding,
                                  &receipt));
    if (!negative.empty()) {
      std::string payload(28, '\0');
      payload.replace(0, 4, "APL1");
      auto put = [](std::string* value, size_t offset, uint64_t n,
                    size_t width) {
        for (size_t i = 0; i < width; ++i)
          (*value)[offset + i] = static_cast<char>(n >> (8 * i));
      };
      put(&payload, 4, 2, 4);
      put(&payload, 8, 4, 4);
      put(&payload, 12, 1, 8);
      put(&payload, 20, 2, 8);
      auto record = [&](uint32_t id, unsigned kind, std::string_view bytes) {
        size_t offset = payload.size();
        payload.resize(offset + 9 + bytes.size());
        put(&payload, offset, id, 4);
        payload[offset + 4] = static_cast<char>(kind);
        put(&payload, offset + 5, bytes.size(), 4);
        payload.replace(offset + 9, bytes.size(), bytes);
      };
      record(negative == "ordinal" ? 4 : 3,
             negative == "kind" ? 255 : static_cast<unsigned>(AtomKind::kName),
             negative == "duplicate" ? "base" : "new");
      record(4, static_cast<unsigned>(AtomKind::kRule), "new");
      std::string name =
          negative == "role"      ? ".kati_capsules.chunk-atom-next-page"
          : negative == "foreign" ? ".kati_resolved.chunk-atom-next-append"
                                  : ".kati_capsules.chunk-atom-forged-append";
      assert(WriteGenerationAdvice(root + "/" + name, {payload}));
      append_binding.clear();
      AppendGraphString("atom-append-v1", &append_binding);
      AppendGraphString(name, &append_binding);
      std::string length(8, '\0');
      put(&length, 0, payload.size(), 8);
      AppendGraphString(length, &append_binding);
    }
    std::string reference, reference_manifest;
    assert(StageGenerationGraphReference(selected + "/" + kGraph,
                                         graph_io.file_identity, 0, 1024 * 1024,
                                         &reference, &reference_manifest));
    assert(reference_manifest == GetFileIdentity(selected + "/manifest"));
    for (const auto& field :
         {std::string("paged-graph-selector-v2"), std::string("namespace"),
          reference_manifest, std::string("index"), append_binding})
      AppendGraphString(field, &selector_payload);
    assert(WriteGenerationAdvice(root + "/.kati_capsules.chunk-paged-selector",
                                 {selector_payload}));
    GenerationTransaction transaction;
    SealBundle(&transaction);
  }
  {
    BuildSession session;
    Configure(root);
    const auto selected = Select(root);
    const auto selector = selected + "/.kati_capsules.chunk-paged-selector";
    GraphCacheIo selector_io, ref_io, graph_io;
    assert(Read(selector, &selector_io) == selector_payload);
    auto selector_owner =
        PinCommittedGenerationPage(selector, selector_io.file_identity);
    const auto ref = selected + "/.kati_capsules.chunk-paged-ref";
    Read(ref, &ref_io);
    std::string reference_manifest;
    const auto graph = ActivateGenerationGraphReference(
        ref, ref_io.file_identity, &reference_manifest);
    assert(graph == origin + "/" + kGraph);
    assert(reference_manifest == GetFileIdentity(origin + "/manifest"));
    Read(graph, &graph_io);
    auto old_reader = PinCommittedGenerationPage(graph, graph_io.file_identity);
    assert(old_reader && GenerationGraphReferenceActive());
    const char* old_stats = g_flags.stats_json;
    g_flags.stats_json = "allocation-failure-test";
    allocation_failed = false;
    fail_allocation = true;
    RollbackNewGenerationGraphReference();
    fail_allocation = false;
    g_flags.stats_json = old_stats;
    assert(allocation_failed);
    assert(!GenerationGraphReferenceActive());
    assert(!PinCommittedGenerationPage(graph, graph_io.file_identity));
    assert(old_reader);
    assert(ActivateGenerationGraphReference(ref, ref_io.file_identity) ==
           graph);
    assert(PinCommittedGenerationPage(graph, graph_io.file_identity));
    assert(CheckedGenerationReferenceManifest(graph, graph_io.file_identity) ==
           GetFileIdentity(origin + "/manifest"));
    assert(CheckedGenerationReferenceManifest(graph, "foreign").empty());
    AtomStoreReceipt receipt;
    auto base = AtomStore::Load(graph_payload, graph, graph_io.file_identity,
                                1024 * 1024, &receipt);
    assert(base.atoms);
    auto current = AtomStore::LoadAppend(
        base.atoms, selector_payload, "namespace", selector, selector_owner,
        graph, graph_io.file_identity, 1024 * 1024, &receipt);
    if (!negative.empty()) {
      assert(!current.atoms);
      return;
    }
    assert(current.atoms && current.atoms->Extends(*base.atoms));
    assert(current.atoms->Get(NameId{3}) == "new" &&
           current.atoms->Get(RuleId{4}) == "new");
    assert(old->size() == 2 && old->Get(NameId{1}) == "base");
    auto altered_selector = selector_payload;
    altered_selector.back() ^= 1;
    assert(!AtomStore::LoadAppend(base.atoms, altered_selector, "namespace",
                                  selector, selector_owner, graph,
                                  graph_io.file_identity, 1024 * 1024, &receipt)
                .atoms);
    assert(!AtomStore::LoadAppend(base.atoms, selector_payload, "foreign",
                                  selector, selector_owner, graph,
                                  graph_io.file_identity, 1024 * 1024, &receipt)
                .atoms);
    AtomTable::Builder foreign(nullptr, 1024 * 1024, Collision);
    assert(foreign.Intern<NameId>("base").index == 1);
    assert(foreign.Intern<RuleId>("base").index == 2);
    auto foreign_base = foreign.Freeze(1);
    assert(!AtomStore::LoadAppend(foreign_base, selector_payload, "namespace",
                                  selector, selector_owner, graph,
                                  graph_io.file_identity, 1024 * 1024, &receipt)
                .atoms);
    assert(!AtomStore::LoadAppend(old, selector_payload, "namespace", selector,
                                  selector_owner, graph, "foreign", 1024 * 1024,
                                  &receipt)
                .atoms);
    assert(!AtomStore::LoadAppend(base.atoms, selector_payload, "namespace",
                                  selector, selector_owner, graph,
                                  graph_io.file_identity, 1, &receipt)
                .atoms);
    // A selector cannot replace the independently checked reference witness
    // after the origin manifest changes, even if the graph itself is intact.
    {
      std::ofstream changed(origin + "/manifest", std::ios::app);
      changed << 'x';
    }
    assert(CheckedGenerationReferenceManifest(graph, graph_io.file_identity)
               .empty());
    std::string refused_reference, refused_manifest;
    assert(!StageGenerationGraphReference(graph, graph_io.file_identity, 0,
                                          1024 * 1024, &refused_reference,
                                          &refused_manifest));
    assert(!AtomStore::LoadAppend(base.atoms, selector_payload, "namespace",
                                  selector, selector_owner, graph,
                                  graph_io.file_identity, 1024 * 1024, &receipt)
                .atoms);
  }
}

void ColdTypedParentAllocation(const std::string& root) {
  using namespace capsule_arena;
  constexpr size_t kMiB = 1024 * 1024, kBudget = 4 * kMiB;
  constexpr std::string_view kStore = "typed-budget";
  auto graph = [kStore](std::string_view detail, std::string_view binding) {
    std::string bytes;
    const std::string_view fields[] = {"paged-graph-manifest-v5",
                                       "1",
                                       "1",
                                       "0",
                                       detail,
                                       binding,
                                       "",
                                       "",
                                       "",
                                       kStore};
    for (std::string_view field : fields)
      AppendGraphString(field, &bytes);
    return bytes;
  };
  fs::create_directories(root);
  {
    BuildSession session;
    Configure(root);
    AtomTable::Builder builder;
    assert(builder.Intern<NameId>("base").index == 1);
    auto atoms = builder.Freeze(1);
    std::string binding;
    AtomStoreReceipt receipt;
    assert(AtomStore::Stage(*atoms, root + "/.kati_capsules", "base", 0,
                            kBudget, &binding, &receipt));
    // Use actual strict manifest entries so the reopened owner's allocation
    // exceeds the spare room next to the ancestor graph in the limited read.
    for (unsigned i = 0; i < 64; ++i)
      assert(WriteGenerationAdvice(
          root + "/.kati_capsules.chunk-paged-padding-" + std::to_string(i),
          {"padding"}));
    auto payload = graph(std::string(kMiB, 'p'), binding);
    assert(WriteGenerationAdvice(root + "/" + kGraph, {payload}));
    GenerationTransaction transaction;
    SealBundle(&transaction);
  }
  auto read_publication = [&](std::string* payload) {
    const auto directory = Select(root);
    const auto path = directory + "/" + kGraph;
    GraphCacheIo io;
    *payload = Read(path, &io);
    auto owner = PinCommittedGenerationPage(path, io.file_identity);
    assert(owner);
    return GenerationAtomParent{path, io.file_identity,
                                GetFileIdentity(directory + "/manifest"),
                                std::move(owner)};
  };
  {
    BuildSession session;
    Configure(root);
    std::string packed;
    auto publication = read_publication(&packed);
    AtomStoreReceipt receipt;
    auto base = AtomStore::LoadTyped(packed, kStore, std::move(publication), {},
                                     kBudget, &receipt);
    assert(base);
    AtomTable::Builder builder(base->atoms, kBudget);
    assert(builder.Intern<NameId>("next").index == 2);
    auto atoms = builder.Freeze(2);
    std::string binding;
    std::vector<std::string> names;
    assert(AtomStore::StageTypedAppend(base, *atoms, root + "/.kati_capsules",
                                       "next", 0, kBudget, &binding, &receipt,
                                       &names));
    const auto payload = graph("safe", binding);
    assert(WriteGenerationAdvice(root + "/" + kGraph, {payload}));
    GenerationTransaction transaction;
    SealBundle(&transaction);
  }
  {
    BuildSession session;
    Configure(root);
    std::string appended;
    auto publication = read_publication(&appended);
    constexpr size_t kLimited = kMiB + 32 * 1024;
    GenerationAtomParent parent;
    std::string ref_identity;
    assert(ReadGenerationAtomParent(publication.source, publication.owner,
                                    kLimited, &parent, &ref_identity));
    assert(parent.owner->StrictArtifactBytes() > kLimited - kMiB);
    const auto owner_bound = parent.owner->ResidentCapacityBound(kLimited);
    assert(owner_bound && *owner_bound >= parent.owner->StrictArtifactBytes());
    assert(*owner_bound &&
           !parent.owner->ResidentCapacityBound(*owner_bound - 1));
    assert(parent.owner->ResidentCapacityBound(*owner_bound) == owner_bound);
    parent = {};

    AtomStoreReceipt receipt;
    watched_allocation = false;
    watched_allocation_minimum = kMiB;
    auto refused = AtomStore::LoadTyped(appended, kStore, publication, {},
                                        kLimited, &receipt);
    watched_allocation_minimum = 0;
    assert(!refused && !watched_allocation);

    watched_allocation_minimum = kMiB;
    auto loaded = AtomStore::LoadTyped(appended, kStore, std::move(publication),
                                       {}, kBudget, &receipt);
    watched_allocation_minimum = 0;
    assert(watched_allocation && loaded && loaded->depth == 1 && loaded->base);
    assert(loaded->atoms->Get(NameId{1}) == "base");
    assert(loaded->atoms->Get(NameId{2}) == "next");
    assert(receipt.acquisition_peak_bytes >=
           kMiB + loaded->base->own_capacity_bytes);
    assert(receipt.acquisition_peak_bytes <= kBudget);
  }
}

void ManyGenerations(const std::string& root) {
  Seed(root);
  std::string origin, publication_root;
  {
    BuildSession session;
    Configure(root);
    origin = Select(root);
    publication_root = fs::path(origin).parent_path().string();
    GraphCacheIo io;
    Read(origin + "/" + kGraph, &io);
    std::string staged;
    assert(StageGenerationGraphReference(
        origin + "/" + kGraph, io.file_identity, 0, 1024 * 1024, &staged));
    GenerationTransaction transaction;
    SealBundle(&transaction);
  }
  for (int i = 0; i < 270; ++i) {
    const auto directory = publication_root + "/g-fixture-" + std::to_string(i);
    fs::create_directory(directory);
    std::string manifest;
    AppendGraphString("generation-v1", &manifest);
    for (const char* name : {"a", "b", "c"}) {
      std::ofstream(directory + "/" + name) << "fixture";
      AppendGraphString(name, &manifest);
      AppendGraphString(GetFileIdentity(directory + "/" + name), &manifest);
    }
    assert(WriteGraphCache(directory + "/manifest", manifest));
  }
  fs::create_directory(publication_root + "/g-abandoned");
  fs::create_directory(publication_root + "/g-damaged");
  assert(WriteGraphCache(publication_root + "/g-damaged/manifest", "broken"));
  std::string reference;
  assert(ReadGraphCache(fs::canonical(publication_root + "/current").string() +
                            "/.kati_capsules.chunk-paged-ref",
                        &reference));
  int origin_fd = open((origin + "/.lease").c_str(), O_RDONLY | O_CLOEXEC);
  assert(origin_fd >= 0 && flock(origin_fd, LOCK_EX | LOCK_NB) == 0);
  close(origin_fd);
  // Only the committed reference protects the origin: no session activates
  // or leases it during these independent publication and collection passes.
  for (int sweep = 0; sweep < 12; ++sweep) {
    const auto cursor = publication_root + "/.gc-cursor";
    if (sweep == 0) {
      fs::remove(cursor);
      assert(mkfifo(cursor.c_str(), 0600) == 0);
    } else if (sweep == 1) {
      fs::remove(cursor);
      fs::create_symlink("/dev/null", cursor);
    } else if (sweep == 2) {
      fs::remove(cursor);
      std::ofstream(root + "/cursor-target") << "preserve";
      fs::create_hard_link(root + "/cursor-target", cursor);
    } else if (sweep == 3) {
      std::ifstream target(root + "/cursor-target");
      std::string contents;
      target >> contents;
      assert(contents == "preserve");
      fs::remove(cursor);
    }
    BuildSession session;
    Configure(root);
    assert(WriteGenerationAdvice(root + "/.kati_capsules.chunk-paged-ref",
                                 {reference}));
    GenerationTransaction transaction;
    SealBundle(&transaction);
  }
  size_t remaining = 0;
  for (const auto& entry : fs::directory_iterator(publication_root))
    if (entry.path().filename().string().find("g-fixture-") == 0)
      ++remaining;
  assert(remaining < 32 && fs::exists(origin));
  assert(!fs::exists(publication_root + "/g-abandoned") &&
         !fs::exists(publication_root + "/g-damaged"));
  {
    BuildSession session;
    Configure(root);
    const auto ref = Select(root) + "/.kati_capsules.chunk-paged-ref";
    GraphCacheIo io;
    Read(ref, &io);
    assert(ActivateGenerationGraphReference(ref, io.file_identity) ==
           origin + "/" + kGraph);
  }
  for (int sweep = 0; sweep < 12; ++sweep) {
    BuildSession session;
    Configure(root);
    GenerationTransaction transaction;
    SealBundle(&transaction);
  }
  assert(!fs::exists(origin));
}
}  // namespace

int main(int argc, char** argv) {
  assert(argc == 1 || argc == 2);
  char pattern[] = "/tmp/omktr-generation-pages-XXXXXX";
  const char* temporary = argc == 1 ? mkdtemp(pattern) : nullptr;
  assert(argc != 1 || temporary);
  const std::string root = argc == 1 ? temporary : argv[1];
  BoundedStagedOwnership(root + "/bounded");
  StreamedStagedOwnership(root + "/streamed");
  StreamedFaults(root + "/streamed-faults");
  StreamedCommitPressure(root + "/streamed-pressure");
  SameInode(root + "/same");
  RemovedComponentCatalog(root + "/catalog");
  ComponentOriginReceiptLifetime(root + "/catalog-receipt");
  Replacement(root + "/replace");
  ColdOldPage(root + "/cold-old");
  ColdOldComponent(root + "/cold-component");
  Retention(root + "/retention");
  OldManifest(root + "/old");
  CheckedAtomWitness(root + "/atoms");
  BadReferences(root + "/cycle", 1);
  BadReferences(root + "/escape", 2);
  BadReferences(root + "/duplicate", 3);
  BoundedReferenceOwnership(root + "/bounded-reference");
  ForeignRoot(root + "/foreign-root");
  InvalidGenerationName(root + "/invalid-name");
  WrappedCollectionFillsBatch(root + "/wrapped-collection");
  AppendLineage(root + "/append");
  ColdTypedParentAllocation(root + "/typed-cold-budget");
  for (const char* negative :
       {"role", "foreign", "ordinal", "kind", "duplicate"})
    AppendLineage(root + "/append-" + negative, negative);
  ManyGenerations(root + "/many");
  if (temporary)
    fs::remove_all(root);
}
