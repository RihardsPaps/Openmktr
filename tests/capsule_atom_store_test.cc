// Copyright 2026 Openmktr contributors
// SPDX-License-Identifier: MPL-2.0
#include "../src/capsule_atom_store.h"
#include "../src/capsule_graph.h"

#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>

#include "../src/command.h"
#include "../src/eval.h"
#include "../src/fileutil.h"
#include "../src/flags.h"
#include "../src/graph_capsule.h"
#include "../src/graph_optimization.h"
#include "../src/observation.h"
#include "../src/resolved_graph.h"
#include "../src/session.h"
#include "../src/stats.h"
#include "../src/symtab.h"

namespace fs = std::filesystem;
using namespace capsule_arena;
namespace {
constexpr size_t kDraft = 16 * 1024 * 1024;
constexpr char kGraph[] = ".kati_capsules.chunk-paged-manifest";
constexpr char kSelector[] = ".kati_capsules.chunk-paged-selector";
void KnownSymbolProbe() {
  BuildSession session;
  const auto known = Intern("preexisting probe name");
  const auto before = SessionSymbols().size();
  {
    ObservationLog observations(false);
    ScopedKnownSymbolReads outer;
    try {
      ScopedKnownSymbolReads inner;
      assert(Intern("preexisting probe name") == known);
      Intern("previously unknown probe name");
      assert(false);
    } catch (const ScopedKnownSymbolReads::Missing&) {
      assert(!FindSymbol("previously unknown probe name").IsValid());
    }
    assert(Intern("preexisting probe name") == known);
    assert(SessionSymbols().size() == before &&
           observations.records().size() == 2);
  }
  assert(Intern("previously unknown probe name").IsValid());
  assert(SessionSymbols().size() == before + 1);
}
std::string Name(size_t i, char suffix = 'x') {
  return "target-" + std::to_string(i) + std::string(100, suffix);
}
ResolutionKey TestKey() {
  return {NameId{100002},         ScopeId{1}, RuleId{100003}, InputListId{2},
          CandidateSetId{100004}, 100005,     100006,         100007};
}
void Configure(const std::string& root) {
  g_flags.ninja_dir = root.c_str();
  g_flags.generate_ninja = true;
  g_flags.graph_capsules = Flags::IncrementalEmission::kReuse;
  g_flags.capsule_engine = Flags::CapsuleEngine::kArena;
}
void Commit(GenerationTransaction* tx) {
  for (const char* name :
       {"build.ninja", "env.sh", "ninja.sh", ".kati_stamp"}) {
    std::ofstream file(tx->directory() + "/" + name);
    file << "fixture\n";
    assert(file.good());
  }
  tx->Commit();
}
std::string Select(const std::string& root) {
  return fs::path(ReadGenerationAdvicePath(root + "/.kati_capsules"))
      .parent_path()
      .string();
}
std::string CheckedRead(const std::string& path, GraphCacheIo* io) {
  std::string payload;
  if (!ReadGraphCache(path, &payload, nullptr, io)) {
    fprintf(stderr, "checked read failed: %s\n", path.c_str());
    assert(false);
  }
  assert(!io->file_identity.empty());
  return payload;
}
// Fixtures for older selectors. Current writers publish bounded aggregates or
// typed component references, but existing generations must still reopen.
void WriteLegacySelector(const std::string& directory,
                         const std::string& origin,
                         const ResolutionKey& key,
                         const std::string& target,
                         const std::string& binding = {}) {
  const auto path = origin + "/" + kGraph;
  GraphCacheIo io;
  CheckedRead(path, &io);
  std::string ref, manifest, index, selector;
  assert(StageGenerationGraphReference(path, io.file_identity, 0, kDraft, &ref,
                                       &manifest));
  AppendGraphString("arena-index-v2", &index);
  for (auto id :
       {key.name.index, key.incoming.index, key.rule.index, key.inputs.index,
        key.candidates.index, key.used_rules, key.ownership, key.options})
    AppendGraphString(std::to_string(id), &index);
  AppendGraphString(target, &index);
  for (const auto& field : {std::string("paged-graph-selector-v2"),
                            std::string("namespace"), manifest, index, binding})
    AppendGraphString(field, &selector);
  assert(WriteGenerationAdvice(directory + "/" + kSelector, {selector}));
}

void RetainTuple(graph_capsule::Store& store,
                 const ResolutionKey& key,
                 const std::string& target) {
  const auto lease = store.AcquireArena();
  const auto record = store.FindArena(lease, key);
  assert(record && record.record->producers.front().names[0] == target);
  assert(store.Retain(target, record.record));
  store.StageArenaKey(key, target);
}

void BoundedGraphStage(const std::string& root) {
  fs::create_directories(root);
  {
    BuildSession seed;
    Configure(root);
    assert(WriteGenerationAdvice(root + "/.kati_capsules", {"old-root"}));
    assert(WriteGenerationAdvice(root + "/.kati_capsules.chunk-paged-prior",
                                 {"prior"}));
    GenerationTransaction tx;
    Commit(&tx);
  }
  BuildSession session;
  Configure(root);
  const std::string old_page =
      Select(root) + "/.kati_capsules.chunk-paged-prior";
  GraphCacheIo old_io;
  assert(CheckedRead(old_page, &old_io) == "prior");
  auto old_generation =
      PinCommittedGenerationPage(old_page, old_io.file_identity);
  assert(old_generation);
  g_flags.capsule_full_context = true;
  g_flags.capsule_validation = Flags::CapsuleValidation::kScan;
  g_flags.capsule_refresh = Flags::CapsuleRefresh::kRestart;
  g_flags.capsule_admission = Flags::CapsuleAdmission::kForced;
  auto accepted = graph_capsule::AcceptedBudget();
  auto atom_charge = accepted->Reserve(4096);
  assert(atom_charge && atom_charge->bytes() == 4096);
  auto atoms_resource = MappedReservationMemoryResource::Create(atom_charge);
  AtomTable::Builder atoms(nullptr, 1024 * 1024, nullptr, atom_charge,
                           atoms_resource);
  const auto scope = atoms.Intern<ScopeId>("scope");
  const auto shape = atoms.Intern<InputListId>("shape");
  std::array<NameId, 4> names;
  for (size_t i = 0; i < names.size(); ++i)
    names[i] = atoms.Intern<NameId>("bounded-" + std::to_string(i));
  auto atom_owner = atoms.Freeze(1);
  assert(atom_owner && atom_owner->MappedCapacityInBudget(accepted.get()));
  const size_t atom_bytes = accepted->retained_bytes();
  assert(!AtomTable::SurvivingCapacityBound({atom_owner.get()}, kDraft));
  assert(accepted->retained_bytes() == atom_bytes);
  const auto bound = GraphPages::ConstructionCapacityBound(4, 3, kDraft);
  assert(bound);
  auto graph_charge = accepted->Reserve(*bound);
  assert(graph_charge && graph_charge->bytes() == *bound &&
         graph_charge->SealAgainstTransfer());
  auto in_budget = [](const void* pointer, const void* budget) {
    return static_cast<const ComponentSnapshot::Reservation*>(pointer)
        ->IsSealedForBudget(budget);
  };
  GraphPages::Builder pages(atom_owner, 0, graph_charge, in_budget);
  for (size_t i = 0; i < names.size(); ++i) {
    GraphNode node;
    node.names[0] = node.names[1] = names[i];
    node.scope = scope;
    node.shape = shape;
    if (!i)
      node.edge_count = 3;
    assert(pages.AddNode(node));
  }
  for (uint32_t i = 1; i < names.size(); ++i)
    assert(pages.AddEdge({names[i], i, 0, false, {}}));
  auto graph = pages.Freeze();
  assert(graph && graph->CapacityOwnerInBudget(accepted.get()));
  const auto graph_owned = graph->OwnedCapacityBound(graph_charge->bytes());
  assert(graph_owned && graph_charge->Reduce(*graph_owned));
  auto draft = GenerationDraftBudget();
  auto root_charge = draft->Reserve(4096);
  assert(root_charge && root_charge->bytes() == 4096 &&
         root_charge->SealAgainstTransfer());
  PagedRootIndex roots;
  roots.reserve(1);
  roots.emplace_back(names[0], 0);
  auto contexts = std::make_shared<resolved_graph::ContextTable>();
  graph_capsule::StaticLaunchEnvironment launch;
  launch.snapshot = "bounded-launch-snapshot";
  const auto launch_bytes =
      graph_capsule::EncodeStaticLaunchEnvironment(launch);
  const auto launch_id = contexts->Bind(launch_bytes);
  assert(!launch_id.empty() && contexts->GetPresent(launch_id) == launch_bytes);
  const size_t launch_reserve = launch_id.size() * 2 + 512;
  auto launch_charge = draft->Reserve(launch_reserve);
  assert(launch_charge && launch_charge->bytes() == launch_reserve &&
         launch_charge->SealAgainstTransfer());
  std::string owned_launch;
  owned_launch.reserve(launch_id.size());
  owned_launch.assign(launch_id);
  assert(owned_launch.capacity() <= launch_reserve - 512 &&
         launch_charge->Reduce(owned_launch.capacity() + 512));
  graph_capsule::Store store(
      root + "/.kati_capsules", "namespace", "globals", contexts,
      graph_capsule::Store::kLimit - 16 * 1024 * 1024, false);
  store.StagePagedGraph(graph, launch_id, std::move(roots), root_charge,
                        std::move(owned_launch), launch_charge);
  const size_t before = GenerationAdviceStagedCapacity();
  auto pressure = draft->Reserve(kDraft);
  assert(pressure && !store.Save());
  assert(GenerationAdviceStagedCapacity() == before &&
         graph->CapacityOwnerInBudget(accepted.get()));
  assert(old_generation && GetFileIdentity(old_page) == old_io.file_identity);
  pressure.reset();
  assert(GenerationSessionCapacityBound(kDraft));
  assert(store.Save());
  assert(GenerationAdviceStagedCapacity() > before);
  assert(!GenerationSessionCapacityBound(kDraft));
  GenerationTransaction tx;
  const auto directory = tx.directory();
  Commit(&tx);
  assert(old_generation && GetFileIdentity(old_page) == old_io.file_identity);
  GraphCacheIo io;
  const auto manifest =
      CheckedRead(directory + "/.kati_capsules.chunk-paged-manifest", &io);
  std::string_view input(manifest), field, binding, nodes, edges;
  for (unsigned i = 0; i < 5; ++i)
    assert(ConsumeGraphStringView(&input, &field));
  assert(ConsumeGraphStringView(&input, &binding) &&
         ConsumeGraphStringView(&input, &nodes) &&
         ConsumeGraphStringView(&input, &edges));
  std::string_view node_name, edge_name;
  assert(ConsumeGraphStringView(&nodes, &node_name) && nodes.empty());
  assert(ConsumeGraphStringView(&edges, &edge_name) && edges.empty());
  assert(CheckedRead(directory + "/" + std::string(node_name), &io) ==
         std::string_view(graph->EncodeNodePage(0)));
  assert(CheckedRead(directory + "/" + std::string(edge_name), &io) ==
         std::string_view(graph->EncodeEdgePage(0)));
  const auto launch_wire =
      CheckedRead(directory + "/.kati_capsules.chunk-paged-launch", &io);
  std::string_view launch_input(launch_wire), launch_schema, stored_id,
      stored_bytes;
  assert(ConsumeGraphStringView(&launch_input, &launch_schema) &&
         launch_schema == "paged-launch-environment-v1" &&
         ConsumeGraphStringView(&launch_input, &stored_id) &&
         stored_id == launch_id &&
         ConsumeGraphStringView(&launch_input, &stored_bytes) &&
         stored_bytes == launch_bytes && launch_input.empty());
  const auto index_wire =
      CheckedRead(directory + "/.kati_capsules.chunk-paged-root-index", &io);
  const auto decoded = DecodePagedRootIndex(index_wire, *graph, kDraft);
  assert(decoded && decoded->size() == 1 && (*decoded)[0].first == names[0]);
  const size_t accepted_before_reopen = accepted->retained_bytes();
  std::shared_ptr<const AtomTable> reopened_atoms;
  {
    BuildSession reopen;
    Configure(root);
    const auto selected = Select(root);
    const auto source_path = selected + "/.kati_capsules.chunk-paged-manifest";
    GraphCacheIo source_io;
    const auto source_payload = CheckedRead(source_path, &source_io);
    auto ticket = graph_capsule::AcceptedBudget()->Reserve(4096);
    assert(ticket && ticket->bytes() == 4096);
    auto resource = MappedReservationMemoryResource::Create(ticket, kDraft);
    AtomStoreReceipt acquired;
    auto stored =
        AtomStore::Load(source_payload, source_path, source_io.file_identity,
                        kDraft, &acquired, {}, nullptr, ticket, resource);
    assert(stored.atoms && stored.generation &&
           stored.atoms->MappedCapacityInBudget(accepted.get()) &&
           acquired.owned_capacity_bytes == ticket->bytes());
    reopened_atoms = std::move(stored.atoms);
  }
  assert(reopened_atoms && reopened_atoms->Get(names[0]) == "bounded-0" &&
         accepted->retained_bytes() > accepted_before_reopen);
  reopened_atoms.reset();
  assert(accepted->retained_bytes() == accepted_before_reopen);
}
std::string FirstPage(const std::string& directory, std::string_view graph) {
  std::string_view field, binding, schema, base, key;
  for (unsigned i = 0; i < 5; ++i)
    assert(ConsumeGraphStringView(&graph, &field));
  assert(ConsumeGraphStringView(&graph, &binding));
  assert(ConsumeGraphStringView(&binding, &schema) &&
         schema == "atom-store-v1");
  assert(ConsumeGraphStringView(&binding, &base));
  assert(ConsumeGraphStringView(&binding, &key));
  return directory + "/" + std::string(base) + ".chunk-atom-" +
         std::string(key) + "-p0";
}
std::string Publish(const std::string& root,
                    char suffix,
                    int malformed = 0,
                    bool second_root = false,
                    std::string semantic_namespace = "namespace",
                    std::string foreign_manifest = {}) {
  fs::create_directories(root);
  BuildSession session;
  Configure(root);
  auto accepted = graph_capsule::AcceptedBudget();
  auto atom_charge = accepted->Reserve(4096);
  assert(atom_charge && atom_charge->bytes() == 4096);
  auto atom_resource = MappedReservationMemoryResource::Create(atom_charge);
  AtomTable::Builder builder(nullptr, 128 * 1024 * 1024, nullptr, atom_charge,
                             atom_resource);
  assert(builder.Intern<ScopeId>("scope"));
  assert(builder.Intern<InputListId>("shape"));
  for (size_t i = 0; i < 100000; ++i)
    assert(builder.Intern<NameId>(Name(i, suffix)));
  assert(builder.Intern<RuleId>("rule"));
  for (const char* value : {"candidate", "used", "owner", "options"})
    assert(builder.Intern<CandidateSetId>(value));
  auto source = builder.Freeze(7);
  assert(source && source->Encode().empty());
  assert(source->MappedCapacityInBudget(accepted.get()));
  auto other_budget = std::make_shared<ComponentSnapshot::Budget>(4096);
  assert(!source->MappedCapacityInBudget(other_budget.get()));
  {
    auto draft = GenerationDraftBudget();
    const size_t before = draft->retained_bytes();
    {
      auto scratch = draft->Reserve(4096);
      assert(scratch && scratch->bytes() == 4096);
      auto workspace = MappedReservationMemoryResource::Create(scratch);
      auto names = std::allocate_shared<BoundedAdviceNames>(
          SharedResourceAllocator<BoundedAdviceNames>(workspace));
      std::pmr::string mapped_binding(workspace.get());
      std::string unused_binding;
      std::shared_ptr<ComponentSnapshot::Reservation> unused_charge;
      AtomStoreReceipt bounded_receipt;
      AtomTable::Builder tiny;
      assert(tiny.Intern<NameId>("bounded-page"));
      auto tiny_owner = tiny.Freeze(1);
      const auto tiny_bound = tiny_owner->OwnedCapacityBound(kDraft);
      assert(tiny_bound);
      assert(AtomStore::Stage(*tiny_owner, root + "/.kati_capsules", "bounded",
                              *tiny_bound, kDraft, &unused_binding,
                              &bounded_receipt, nullptr, draft, &unused_charge,
                              names.get(), workspace.get(), &mapped_binding));
      assert(!mapped_binding.empty() && names->size() == 2);
      assert(!unused_charge && draft->retained_bytes() > before);
      DiscardStagedGenerationAdvice(*names, names->size());
    }
    assert(draft->retained_bytes() == before);
  }
  AtomStoreReceipt receipt;
  std::string binding;
  assert(!AtomStore::Stage(*source, root + "/.kati_capsules", "large", 0, 1024,
                           &binding, &receipt));
  assert(GenerationAdviceStagedCapacity() == 0);
  assert(!AtomStore::Stage(*source, root + "/.kati_capsules", "large", 0,
                           8 * 1024 * 1024, &binding, &receipt));
  assert(GenerationAdviceStagedCapacity() == 0);
  graph_capsule::Store store(root + "/.kati_capsules", semantic_namespace,
                             "globals",
                             std::make_shared<resolved_graph::ContextTable>());
  auto values = store.values();
  assert(values->SetArenaBase(source));
  graph_capsule::Record packet;
  AppendGraphString("fixture", &packet.key);
  AppendGraphString("query", &packet.key);
  packet.incoming_scope = packet.effective_scope = values->BindScope(nullptr);
  graph_capsule::Producer producer;
  producer.names[0] = producer.names[1] = Name(99999, suffix);
  producer.flags = std::string(14, '0');
  producer.scope = packet.effective_scope;
  producer.key = packet.key;
  producer.result_identity = values->Bind("result");
  producer.line = producer.rule_line = "0";
  producer.output_kind = "regular";
  producer.leaf = true;
  packet.producers.push_back(producer);
  GraphPages::Builder graph_builder(source);
  GraphNode node;
  node.names[0] = node.names[1] = NameId{100002};
  node.scope = ScopeId{1};
  node.shape = InputListId{2};
  auto second = TestKey();
  --second.name.index;
  if (second_root) {
    GraphNode other = node;
    other.names[0] = other.names[1] = second.name;
    assert(graph_builder.AddNode(other));
  }
  assert(graph_builder.AddNode(node));
  auto graph = graph_builder.Freeze();
  assert(graph);
  std::vector<std::string> probe_names;
  assert(AtomStore::Stage(
      *source, root + "/.kati_capsules", "probe",
      graph->estimated_bytes() - source->payload_bytes() + 128 * 1024, kDraft,
      &binding, &receipt, &probe_names));
  const size_t probe_capacity = GenerationAdviceStagedCapacity();
  std::string duplicate;
  AtomStoreReceipt duplicate_receipt;
  assert(!AtomStore::Stage(*source, root + "/.kati_capsules", "probe", 0,
                           kDraft, &duplicate, &duplicate_receipt));
  assert(GenerationAdviceStagedCapacity() == probe_capacity);
  DiscardStagedGenerationAdvice(probe_names, probe_names.size());
  {
    auto scratch = GenerationDraftBudget();
    const size_t before_pressure = scratch->retained_bytes();
    auto pressure = scratch->Reserve(kDraft);
    assert(pressure && scratch->retained_bytes() == kDraft);
    std::shared_ptr<ComponentSnapshot::Reservation> binding_charge;
    std::string refused_binding;
    AtomStoreReceipt refused_receipt;
    assert(!AtomStore::Stage(*source, root + "/.kati_capsules", "pressure", 0,
                             kDraft, &refused_binding, &refused_receipt,
                             nullptr, scratch, &binding_charge));
    assert(!binding_charge && scratch->retained_bytes() == kDraft);
    pressure.reset();
    assert(scratch->retained_bytes() == before_pressure);
  }
  {
    auto scratch = GenerationDraftBudget();
    const size_t before_stage = scratch->retained_bytes();
    std::shared_ptr<ComponentSnapshot::Reservation> binding_charge;
    std::string charged_binding;
    AtomStoreReceipt charged_receipt;
    std::vector<std::string> charged_names;
    assert(AtomStore::Stage(*source, root + "/.kati_capsules", "charged", 0,
                            kDraft, &charged_binding, &charged_receipt,
                            &charged_names, scratch, &binding_charge));
    assert(binding_charge);
    DiscardStagedGenerationAdvice(charged_names, charged_names.size());
    assert(scratch->retained_bytes() ==
           before_stage + charged_binding.capacity() + 512);
    std::string().swap(charged_binding);
    binding_charge.reset();
    assert(scratch->retained_bytes() == before_stage);
  }
  assert(store.Replace(producer.names[0], packet));
  store.StageArenaKey(TestKey(), producer.names[0]);
  if (second_root) {
    packet.producers[0].names[0] = packet.producers[0].names[1] =
        Name(99998, suffix);
    assert(store.Replace(packet.producers[0].names[0], packet));
    store.StageArenaKey(second, packet.producers[0].names[0]);
  }
  if (foreign_manifest.empty())
    store.StagePagedGraph(graph);
  assert(store.Save());
  if (!foreign_manifest.empty()) {
    GraphCacheIo io;
    CheckedRead(foreign_manifest, &io);
    std::string reference;
    assert(StageGenerationGraphReference(foreign_manifest, io.file_identity,
                                         128 * 1024, kDraft, &reference));
    const auto key = TestKey();
    std::string index, selector;
    AppendGraphString("arena-index-v2", &index);
    for (uint32_t value :
         {key.name.index, key.incoming.index, key.rule.index, key.inputs.index,
          key.candidates.index, key.used_rules, key.ownership, key.options})
      AppendGraphString(std::to_string(value), &index);
    AppendGraphString(Name(99999, suffix), &index);
    for (const auto& field : {std::string("paged-graph-selector-v1"),
                              semantic_namespace, io.file_identity, index})
      AppendGraphString(field, &selector);
    assert(WriteGenerationAdvice(root + "/" + kSelector, {selector}));
  }
  printf("store_staged=%zu\n", GenerationAdviceStagedCapacity());
  if (malformed) {
    AtomTable::Builder tiny_builder;
    const auto tiny_scope = tiny_builder.Intern<ScopeId>("scope");
    const auto tiny_shape = tiny_builder.Intern<InputListId>("shape");
    const auto tiny_name = tiny_builder.Intern<NameId>("small");
    auto tiny = tiny_builder.Freeze(1);
    std::string bad_binding;
    AtomStoreReceipt bad_receipt;
    assert(AtomStore::Stage(*tiny, root + "/.kati_capsules", "bad", 0, kDraft,
                            &bad_binding, &bad_receipt));
    const std::string page_name = malformed == 2
                                      ? ".kati_capsules.chunk-legacy-bad"
                                      : ".kati_capsules.chunk-paged-999";
    if (malformed != 1) {
      std::string bad_page(1024, 'z');
      if (malformed == 2 || malformed == 4) {
        GraphPages::Builder tiny_graph(tiny);
        GraphNode tiny_node;
        tiny_node.names[0] = tiny_node.names[1] = tiny_name;
        tiny_node.scope = tiny_scope;
        tiny_node.shape = tiny_shape;
        assert(tiny_graph.AddNode(tiny_node));
        auto tiny_pages = tiny_graph.Freeze();
        bad_page = tiny_pages->EncodeNodePage(0);
      }
      assert(WriteGenerationAdvice(root + "/" + page_name, {bad_page}));
    }
    std::string names;
    if (malformed != 1)
      AppendGraphString(page_name, &names);
    std::string bad_graph;
    for (const auto& field :
         {std::string("paged-graph-manifest-v3"),
          std::string(malformed == 1 ? "2" : "1"),
          std::string(malformed == 4 ? "1" : "0"), std::string("0"),
          std::string("unknown"), bad_binding, names,
          malformed == 4 ? names : std::string()})
      AppendGraphString(field, &bad_graph);
    assert(WriteGenerationAdvice(root + "/" + kGraph, {bad_graph}));
  }
  GenerationTransaction tx;
  const auto directory = tx.directory();
  Commit(&tx);
  return directory;
}

void MalformedStore(const std::string& root, int mode) {
  Publish(root, 'x', mode);
  BuildSession session;
  Configure(root);
  graph_capsule::Store store(root + "/.kati_capsules", "namespace", "globals",
                             std::make_shared<resolved_graph::ContextTable>());
  assert(!store.PagedGraph() && !store.Find(Name(99999)).empty());
}

void SmallOwnerRebind(const std::string& root,
                      bool legacy = false,
                      bool offset = false,
                      std::string_view launch = {},
                      resolved_graph::ContextTable::Digest digest = nullptr) {
  fs::create_directories(root);
  if (digest) {
    BuildSession session;
    Configure(root);
    graph_capsule::Store seed(root + "/.kati_capsules", "namespace", "globals",
                              std::make_shared<resolved_graph::ContextTable>());
    assert(seed.Save());
    GenerationTransaction transaction;
    Commit(&transaction);
  }
  ResolutionKey key;
  {
    BuildSession session;
    Configure(root);
    g_flags.capsule_offset_snapshot = offset;
    graph_capsule::Store store(
        root + "/.kati_capsules", "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>(digest));
    auto values = store.values();
    auto& atoms = values->ArenaAtoms();
    const auto scope = atoms.Intern<ScopeId>("scope");
    const auto shape = atoms.Intern<InputListId>("shape");
    const auto name = atoms.Intern<NameId>("small");
    key = {name,
           scope,
           atoms.Intern<RuleId>("rule"),
           shape,
           atoms.Intern<CandidateSetId>("candidates"),
           atoms.Intern<CandidateSetId>("used").index,
           atoms.Intern<CandidateSetId>("owner").index,
           atoms.Intern<CandidateSetId>("options").index};
    GraphNode node;
    node.names[0] = node.names[1] = name;
    node.scope = scope;
    node.shape = shape;
    std::string launch_id, emission_bytes;
    if (!launch.empty()) {
      node.flags |= 1;
      launch_id = values->Bind(std::string(launch));
      EmissionRecord emission;
      emission.target = "small";
      emission.key = "original";
      emission.launch_environment_id = launch_id;
      emission_bytes = emission.Encode("terminal-capsule-fragment-v1");
      node.emission = atoms.Intern<ExprId>(emission_bytes);
      assert(node.emission);
    }
    auto owner = values->FreezeArenaAtoms();
    GraphPages::Builder graph(owner);
    assert(graph.AddNode(node));
    auto pages = graph.Freeze();
    graph_capsule::Record packet;
    AppendGraphString("fixture", &packet.key);
    AppendGraphString("query", &packet.key);
    packet.incoming_scope = packet.effective_scope = values->BindScope(nullptr);
    graph_capsule::Producer producer;
    producer.names[0] = producer.names[1] = "small";
    producer.flags = std::string(14, '0');
    if (!launch.empty())
      producer.flags[0] = '1';
    producer.scope = packet.effective_scope;
    producer.key = packet.key;
    producer.result_identity = values->Bind("result");
    producer.line = producer.rule_line = "0";
    producer.output_kind = "regular";
    producer.leaf = true;
    if (!emission_bytes.empty())
      producer.emission = values->Bind(emission_bytes);
    packet.producers.push_back(producer);
    assert(store.Replace("small", packet));
    store.StageArenaKey(key, "small");
    if (legacy) {
      const std::string page = ".kati_capsules.chunk-paged-91";
      assert(
          WriteGenerationAdvice(root + "/" + page, {pages->EncodeNodePage(0)}));
      std::string names, manifest;
      AppendGraphString(page, &names);
      for (const auto& field :
           {std::string("paged-graph-manifest-v2"), std::string("1"),
            std::string("0"), std::string("0"), std::string("unknown"),
            owner->Encode(), names, std::string()})
        AppendGraphString(field, &manifest);
      assert(WriteGenerationAdvice(root + "/" + kGraph, {manifest}));
    } else {
      store.StagePagedGraph(pages, launch_id);
    }
    assert(store.Save());
    GenerationTransaction transaction;
    Commit(&transaction);
  }
  {
    BuildSession session;
    Configure(root);
    g_flags.capsule_offset_snapshot = offset;
    graph_capsule::Store store(
        root + "/.kati_capsules", "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>(digest));
    auto graph = store.PagedGraph();
    auto lease = store.AcquireArena();
    assert(graph && lease && graph->atoms() == lease->atoms &&
           store.values()->FreezeArenaAtoms() == graph->atoms());
    assert(store.FindArena(lease, key));
    assert(lease->HasPagedKey(key) == !legacy);
  }
}

void ObsoleteOffsetStore(const std::string& root) {
  SmallOwnerRebind(root, false, true);
  {
    BuildSession session;
    Configure(root);
    g_flags.capsule_offset_snapshot = true;
    const auto path = root + "/.kati_capsules";
    const auto selected = ReadGenerationAdvicePath(path);
    std::string current, old;
    assert(ReadGraphCache(selected, &current));
    std::string_view input(current), field;
    assert(ConsumeGraphStringView(&input, &field) &&
           field == "terminal-capsule-offset-store-v2");
    AppendGraphString("terminal-capsule-offset-store-v1", &old);
    for (int i = 0; i < 4; ++i) {
      assert(ConsumeGraphStringView(&input, &field));
      AppendGraphString(field, &old);
    }
    assert(WriteGraphCache(selected, old));
    graph_capsule::Store store(
        path, "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>());
    assert(!store.loaded_records() && store.Find("small").empty());
  }
  // Rebuild the same target and reopen it from the current offset store.
  SmallOwnerRebind(root, false, true);
}

void StrictPagedRootIndex(const std::string& root,
                          bool corrupt = false,
                          bool aggregate_only = false) {
  fs::create_directories(root);
  ResolutionKey key;
  {
    BuildSession session;
    Configure(root);
    graph_capsule::Store store(
        root + "/.kati_capsules", "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>());
    auto values = store.values();
    auto& atoms = values->ArenaAtoms();
    const auto scope = atoms.Intern<ScopeId>("scope");
    const auto shape = atoms.Intern<InputListId>("shape");
    const auto name = atoms.Intern<NameId>("root");
    const auto unselected = atoms.Intern<NameId>("unselected");
    key = {name,
           scope,
           atoms.Intern<RuleId>("rule"),
           shape,
           atoms.Intern<CandidateSetId>("candidates"),
           atoms.Intern<CandidateSetId>("used").index,
           atoms.Intern<CandidateSetId>("owner").index,
           atoms.Intern<CandidateSetId>("options").index};
    const auto owner = values->FreezeArenaAtoms();
    GraphPages::Builder builder(owner);
    GraphNode node;
    node.names[0] = node.names[1] = name;
    node.scope = scope;
    node.shape = shape;
    assert(builder.AddNode(node));
    node.names[0] = node.names[1] = unselected;
    assert(builder.AddNode(node));
    const auto graph = builder.Freeze();
    assert(graph);
    graph_capsule::Record packet;
    AppendGraphString("fixture", &packet.key);
    AppendGraphString("query", &packet.key);
    packet.incoming_scope = packet.effective_scope = values->BindScope(nullptr);
    graph_capsule::Producer producer;
    producer.names[0] = producer.names[1] = "root";
    producer.flags = std::string(14, '0');
    producer.scope = packet.effective_scope;
    producer.key = packet.key;
    producer.result_identity = values->Bind("result");
    producer.line = producer.rule_line = "0";
    producer.output_kind = "regular";
    producer.leaf = true;
    packet.producers.push_back(producer);
    if (!aggregate_only) {
      assert(store.Replace("root", packet));
      store.StageArenaKey(key, "root");
    }
    store.StagePagedGraph(graph, {}, {{name, 0}});
    assert(store.Save());
    GenerationTransaction transaction;
    Commit(&transaction);
  }
  if (corrupt) {
    BuildSession session;
    Configure(root);
    const std::string index =
        Select(root) + "/.kati_capsules.chunk-paged-root-index";
    GraphCacheIo io;
    std::string payload = CheckedRead(index, &io);
    assert(payload.size() > 8);
    payload[8] ^= 1;
    assert(WriteGraphCache(index, payload));
    graph_capsule::Store store(
        root + "/.kati_capsules", "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>());
    const auto lease = store.AcquireArena();
    assert(!lease ||
           !store.FindPagedRoot(lease, lease->graph_atoms.get(), key.name));
    return;
  }
  {
    BuildSession session;
    Configure(root);
    graph_capsule::Store store(
        root + "/.kati_capsules", "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>());
    const auto lease = store.AcquireArena();
    const auto graph = store.PagedGraph();
    assert(lease && graph);
    auto found = store.FindPagedRoot(lease, lease->graph_atoms.get(), key.name);
    assert(found && found->Get()->names[0] == key.name);
    const auto unselected = lease->graph_atoms->FindExact<NameId>("unselected");
    assert(unselected &&
           !store.FindPagedRoot(lease, lease->graph_atoms.get(), unselected));
    AtomTable::Builder foreign;
    assert(foreign.Intern<NameId>("other"));
    const auto foreign_owner = foreign.Freeze(1);
    assert(foreign_owner &&
           !store.FindPagedRoot(lease, foreign_owner.get(), key.name));
    if (aggregate_only) {
      assert(!store.FindArena(lease, key));
      return;
    }
    RetainTuple(store, key, "root");
    assert(store.Save());
    WriteLegacySelector(root, Select(root), key, "root");
    GenerationTransaction transaction;
    Commit(&transaction);
  }
  {
    BuildSession session;
    Configure(root);
    graph_capsule::Store store(
        root + "/.kati_capsules", "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>());
    const auto lease = store.AcquireArena();
    assert(lease && store.PagedGraph());
    assert(!store.FindPagedRoot(lease, lease->graph_atoms.get(), key.name));
  }
}

void GreenCarry(const std::string& root) {
  const std::string origin = Publish(root, 'x', 0, true);
  GraphHandle old;
  {
    BuildSession session;
    Configure(root);
    graph_capsule::Store changed(
        root + "/.kati_capsules", "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>());
    auto lease = changed.AcquireArena();
    auto graph = changed.PagedGraph();
    assert(lease && graph &&
           changed.values()->ArenaAtoms().Intern<NameId>("new"));
    RetainTuple(changed, TestKey(), Name(99999));
    assert(GenerationAdviceStagedCapacity() == 0);
  }
  for (unsigned pass = 0; pass < 3; ++pass) {
    BuildSession session;
    Configure(root);
    graph_capsule::Store store(
        root + "/.kati_capsules", "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>());
    auto lease = store.AcquireArena();
    auto graph = store.PagedGraph();
    assert(lease && graph && lease->atoms == graph->atoms());
    assert(lease->HasPagedKey(TestKey()));
    auto record = store.FindArena(lease, TestKey());
    assert(record);
    auto ref = graph->Find(lease->atoms.get(), TestKey().name);
    assert(ref);
    if (pass == 0)
      old = {graph, *ref};
    auto wrong = TestKey();
    wrong.name.index--;
    assert(lease->HasPagedKey(wrong) == (pass == 0));
    assert(lease->graph_atoms->Get(wrong.name) != Name(99999));
    RetainTuple(store, TestKey(), Name(99999));
    assert(store.Save());
    WriteLegacySelector(root, origin, TestKey(), Name(99999));
    GenerationTransaction transaction;
    Commit(&transaction);
    assert(fs::exists(transaction.directory() +
                      "/.kati_capsules.chunk-paged-ref"));
    assert(fs::file_size(transaction.directory() +
                         "/.kati_capsules.chunk-paged-ref") < 8192);
    assert(!fs::exists(transaction.directory() + "/" + kGraph));
    assert(fs::exists(origin));
  }
  assert(old && old.owner->atoms()->Get(TestKey().name) == Name(99999));
  old = {};
  // Copy only current Store advice through a GC pass. The committed
  // reference is the sole remaining root for the original graph.
  {
    BuildSession session;
    Configure(root);
    const auto current = Select(root);
    for (const auto& entry : fs::directory_iterator(current)) {
      const auto name = entry.path().filename().string();
      if (name.rfind(".kati_capsules", 0) != 0)
        continue;
      GraphCacheIo io;
      const auto payload = CheckedRead(entry.path().string(), &io);
      assert(WriteGenerationAdvice(root + "/" + name, {payload}));
    }
    GenerationTransaction transaction;
    Commit(&transaction);
  }
  {
    BuildSession session;
    Configure(root);
    graph_capsule::Store store(
        root + "/.kati_capsules", "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>());
    const auto lease = store.AcquireArena();
    assert(store.PagedGraph() && lease && lease->HasPagedKey(TestKey()) &&
           store.FindArena(lease, TestKey()));
    auto dropped = TestKey();
    --dropped.name.index;
    assert(!lease->HasPagedKey(dropped));
  }
  assert(fs::exists(origin));
  int ready[2], release[2];
  assert(pipe(ready) == 0 && pipe(release) == 0);
  const pid_t child = fork();
  assert(child >= 0);
  if (child == 0) {
    close(ready[0]);
    close(release[1]);
    BuildSession session;
    Configure(root);
    graph_capsule::Store store(
        root + "/.kati_capsules", "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>());
    if (!store.PagedGraph() ||
        !store.FindArena(store.AcquireArena(), TestKey()))
      _exit(2);
    char byte = 'x';
    if (write(ready[1], &byte, 1) != 1 || read(release[0], &byte, 1) != 1)
      _exit(3);
    _exit(0);
  }
  close(ready[1]);
  close(release[0]);
  char byte;
  assert(read(ready[0], &byte, 1) == 1);
  for (unsigned i = 0; i < 3; ++i) {
    BuildSession session;
    Configure(root);
    assert(WriteGenerationAdvice(root + "/.kati_capsules", {"replacement"}));
    GenerationTransaction transaction;
    Commit(&transaction);
  }
  assert(fs::exists(origin));
  assert(write(release[1], "x", 1) == 1);
  close(release[1]);
  close(ready[0]);
  int status = 0;
  assert(waitpid(child, &status, 0) == child && WIFEXITED(status) &&
         WEXITSTATUS(status) == 0);
  // Each <32-directory pass covers both sides of the persisted cursor in
  // at most two sweeps. First remove old referencers, then remove the origin.
  size_t generations = 0;
  for (const auto& entry :
       fs::directory_iterator(fs::path(origin).parent_path()))
    generations += entry.path().filename().string().rfind("g-", 0) == 0;
  assert(generations + 4 < 32);
  for (unsigned i = 0; i < 4 && fs::exists(origin); ++i) {
    BuildSession session;
    Configure(root);
    assert(WriteGenerationAdvice(root + "/.kati_capsules", {"replacement"}));
    GenerationTransaction transaction;
    Commit(&transaction);
  }
  assert(!fs::exists(origin));
}

void SmallOwnerSaveFallback(const std::string& root,
                            bool append_atom,
                            bool offset = false,
                            bool compact = false) {
  SmallOwnerRebind(root, false, offset);
  if (compact)
    for (size_t i = 0; i < graph_capsule::Store::kSegmentLimit - 2; ++i) {
      BuildSession session;
      Configure(root);
      graph_capsule::Store store(
          root + "/.kati_capsules", "namespace", "globals",
          std::make_shared<resolved_graph::ContextTable>());
      auto lease = store.AcquireArena();
      assert(lease && lease->targets.size() == 1);
      RetainTuple(store, lease->targets.begin()->first, "small");
      assert(store.Save());
      GenerationTransaction transaction;
      Commit(&transaction);
    }
  {
    BuildSession session;
    Configure(root);
    g_flags.capsule_offset_snapshot = offset;
    graph_capsule::Store store(
        root + "/.kati_capsules", "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>());
    auto lease = store.AcquireArena();
    assert(lease && lease->targets.size() == 1);
    RetainTuple(store, lease->targets.begin()->first, "small");
    if (append_atom) {
      assert(store.values()->ArenaAtoms().Intern<NameId>("appended"));
    }
    // An occupied legacy selector must not displace ordinary advice.
    assert(WriteGenerationAdvice(root + "/" + kSelector, {"occupied"}));
    assert(store.Save());
    GenerationTransaction transaction;
    Commit(&transaction);
    assert(!fs::exists(transaction.directory() +
                       "/.kati_capsules.chunk-paged-ref"));
    for (const auto& entry : fs::directory_iterator(transaction.directory())) {
      const auto name = entry.path().filename().string();
      assert(name.size() < 7 || name.compare(name.size() - 7, 7, "-append"));
    }
    if (compact) {
      size_t segments = 0;
      for (const auto& entry : fs::directory_iterator(transaction.directory()))
        segments += entry.path().filename().string().rfind(
                        ".kati_capsules.chunk-s-", 0) == 0;
      assert(segments == 1);
    }
  }
  BuildSession session;
  Configure(root);
  g_flags.capsule_offset_snapshot = offset;
  graph_capsule::Store reopened(
      root + "/.kati_capsules", "namespace", "globals",
      std::make_shared<resolved_graph::ContextTable>());
  auto lease = reopened.AcquireArena();
  assert(lease && lease->targets.size() == 1 && !reopened.PagedGraph());
  assert(reopened.FindArena(lease, lease->targets.begin()->first));
  assert(static_cast<bool>(lease->atoms->FindExact<NameId>("appended")) ==
         append_atom);
}

void AppendCarry(const std::string& root, bool exhaust_slots = false) {
  const auto launch = graph_capsule::EncodeStaticLaunchEnvironment(
      {"export STATIC=1\n", "snapshot", "prefix", "workspace"});
  SmallOwnerRebind(root, false, false, launch);
  GraphHandle original;
  std::string origin;
  ResolutionKey appended_key;
  for (unsigned pass = 0; pass < 2; ++pass) {
    BuildSession session;
    Configure(root);
    graph_capsule::Store store(
        root + "/.kati_capsules", "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>());
    auto lease = store.AcquireArena();
    auto graph = store.PagedGraph();
    assert(lease && graph && lease->graph_atoms == graph->atoms());
    assert(lease->LaunchEnvironment(GraphDigest(launch) + ":0") == launch);
    assert(lease->LaunchEnvironment(GraphDigest(launch) + ":1").empty());
    auto key = lease->targets.begin()->first;
    assert(lease->HasPagedKey(key) && store.FindArena(lease, key));
    if (pass == 0) {
      auto node = graph->Find(lease->graph_atoms.get(), key.name);
      assert(node);
      original = {graph, *node};
      origin = Select(root);
      assert(lease->atoms == lease->graph_atoms);
    } else {
      assert(lease->atoms != lease->graph_atoms &&
             lease->atoms->Extends(*lease->graph_atoms) &&
             store.FindArena(lease, appended_key) &&
             !lease->HasPagedKey(appended_key));
    }
    RetainTuple(store, key, "small");
    auto packet = *store.OpenRecord("small");
    packet.producers[0].names[0] = packet.producers[0].names[1] = "unrelated";
    packet.producers[0].emission.clear();
    appended_key = key;
    appended_key.name =
        store.values()->ArenaAtoms().Intern<NameId>("unrelated");
    appended_key.rule = store.values()->ArenaAtoms().Intern<RuleId>(
        pass == 0 ? "edit one" : "edit two");
    assert(appended_key.name && appended_key.rule &&
           store.Replace("unrelated", packet));
    store.StageArenaKey(appended_key, "unrelated");
    if (exhaust_slots && pass == 0) {
      size_t filler = 0;
      while (GenerationAdviceRemainingArtifactSlots() > 5)
        assert(WriteGenerationAdvice(
            root + "/.kati_capsules.chunk-fixture-" + std::to_string(filler++),
            {"fixture"}));
    }
    assert(store.Save());
    if (!exhaust_slots) {
      std::string binding;
      AtomStoreReceipt receipt;
      assert(AtomStore::StageAppend(
          *graph->atoms(), *store.values()->FreezeArenaAtoms(),
          root + "/.kati_capsules", "fixture", 0, kDraft, &binding, &receipt));
      WriteLegacySelector(root, origin, key, "small", binding);
    }
    GenerationTransaction transaction;
    Commit(&transaction);
    const auto& committed = transaction.directory();
    assert(fs::exists(committed + "/.kati_capsules.chunk-paged-ref") ==
           !exhaust_slots);
    assert(!fs::exists(committed + "/" + kGraph));
    if (exhaust_slots)
      break;
  }
  assert(original &&
         original.owner->atoms()->Get(original.Get()->names[0]) == "small");
  BuildSession session;
  Configure(root);
  graph_capsule::Store reopened(
      root + "/.kati_capsules", "namespace", "globals",
      std::make_shared<resolved_graph::ContextTable>());
  auto lease = reopened.AcquireArena();
  assert(lease && reopened.FindArena(lease, appended_key));
  assert(!lease->HasPagedKey(appended_key));
  assert(static_cast<bool>(reopened.PagedGraph()) == !exhaust_slots);
}

void StrictLaunchDictionaryAuthority(const std::string& root) {
  const auto digest =
      +[](std::string_view) { return std::string("collision"); };
  const auto launch = graph_capsule::EncodeStaticLaunchEnvironment(
      {"export STATIC=01\n", "snapshot", "prefix", "workspace"});
  std::string substitute;
  SmallOwnerRebind(root, false, false, launch, digest);
  {
    BuildSession session;
    Configure(root);
    const auto directory = Select(root);
    std::string segment, payload;
    for (const auto& entry : fs::directory_iterator(directory)) {
      const auto name = entry.path().filename().string();
      if (name.rfind(".kati_capsules.chunk-s-", 0) != 0)
        continue;
      GraphCacheIo io;
      auto bytes = CheckedRead(entry.path().string(), &io);
      const size_t position = bytes.find(launch);
      if (position == std::string::npos)
        continue;
      assert(segment.empty());
      segment = entry.path().string();
      const auto checksum_length = GraphDigest(bytes).size();
      for (int value = 10; value < 100; ++value) {
        auto candidate = graph_capsule::EncodeStaticLaunchEnvironment(
            {"export STATIC=" + std::to_string(value) + "\n", "snapshot",
             "prefix", "workspace"});
        assert(launch.size() == candidate.size());
        auto modified = bytes;
        modified.replace(position, launch.size(), candidate);
        // Equal payload lengths can have different decimal checksum lengths.
        if (GraphDigest(modified).size() == checksum_length) {
          substitute = std::move(candidate);
          payload = std::move(modified);
          break;
        }
      }
    }
    assert(!segment.empty() && !substitute.empty());
    const auto framed = root + "/changed-frame";
    assert(WriteGraphCacheParts(framed, {payload}));
    std::ifstream input(framed, std::ios::binary);
    const std::string bytes((std::istreambuf_iterator<char>(input)),
                            std::istreambuf_iterator<char>());
    const auto mtime = fs::last_write_time(segment);
    struct stat before, after;
    assert(stat(segment.c_str(), &before) == 0);
    {
      std::ofstream output(segment, std::ios::binary | std::ios::trunc);
      output.write(bytes.data(), bytes.size());
      assert(output.good());
    }
    fs::last_write_time(segment, mtime);
    assert(stat(segment.c_str(), &after) == 0 &&
           before.st_ino == after.st_ino && before.st_dev == after.st_dev &&
           before.st_size == after.st_size &&
           fs::last_write_time(segment) == mtime);
  }
  std::string origin;
  for (unsigned restart = 0; restart < 2; ++restart) {
    BuildSession session;
    Configure(root);
    graph_capsule::Store store(
        root + "/.kati_capsules", "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>(digest));
    auto lease = store.AcquireArena();
    auto graph = store.PagedGraph();
    assert(lease && graph);
    const auto& key = lease->targets.begin()->first;
    assert(lease->HasPagedKey(key));
    const auto packet = store.FindArena(lease, key);
    assert(packet && packet.record->producers[0].emission_consumer);
    const auto& id =
        packet.record->producers[0].emission_consumer->launch_environment_id;
    assert(store.values()->Get(id) == substitute);
    assert(lease->LaunchEnvironment(id) == launch);
    assert(lease->LaunchEnvironment("collision:9999").empty());
    RetainTuple(store, key, "small");
    assert(store.Save());
    if (!restart)
      origin = Select(root);
    WriteLegacySelector(root, origin, key, "small");
    GenerationTransaction transaction;
    Commit(&transaction);
  }
}

void SelectorRewrite(const std::string& root) {
  SmallOwnerRebind(root);
  std::string selector;
  {
    BuildSession session;
    Configure(root);
    graph_capsule::Store store(
        root + "/.kati_capsules", "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>());
    auto lease = store.AcquireArena();
    assert(lease && lease->targets.size() == 1);
    RetainTuple(store, lease->targets.begin()->first, "small");
    assert(store.Save());
    WriteLegacySelector(root, Select(root), lease->targets.begin()->first,
                        "small");
    GenerationTransaction transaction;
    Commit(&transaction);
    selector = transaction.directory() + "/" + kSelector;
  }
  GraphCacheIo original, rewritten;
  const auto payload = CheckedRead(selector, &original);
  const auto mtime = fs::last_write_time(selector);
  struct stat before, after;
  assert(stat(selector.c_str(), &before) == 0);
  std::ifstream input(selector, std::ios::binary);
  std::string bytes((std::istreambuf_iterator<char>(input)),
                    std::istreambuf_iterator<char>());
  input.close();
  {
    std::ofstream output(selector, std::ios::binary | std::ios::trunc);
    output.write(bytes.data(), bytes.size());
    assert(output.good());
  }
  fs::last_write_time(selector, mtime);
  assert(stat(selector.c_str(), &after) == 0 && before.st_dev == after.st_dev &&
         before.st_ino == after.st_ino &&
         fs::last_write_time(selector) == mtime &&
         CheckedRead(selector, &rewritten) == payload &&
         rewritten.file_identity != original.file_identity);
  BuildSession session;
  Configure(root);
  graph_capsule::Store reopened(
      root + "/.kati_capsules", "namespace", "globals",
      std::make_shared<resolved_graph::ContextTable>());
  assert(!reopened.PagedGraph() && !reopened.Find("small").empty());
}

void MalformedSelector(const std::string& root, bool extra_tuple) {
  SmallOwnerRebind(root);
  {
    BuildSession session;
    Configure(root);
    GraphCacheIo io;
    CheckedRead(Select(root) + "/" + kGraph, &io);
    graph_capsule::Store store(
        root + "/.kati_capsules", "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>());
    auto lease = store.AcquireArena();
    assert(lease && lease->targets.size() == 1);
    auto key = lease->targets.begin()->first;
    RetainTuple(store, key, "small");
    assert(store.Save());
    std::string reference;
    assert(StageGenerationGraphReference(
        Select(root) + "/" + kGraph, io.file_identity, 0, kDraft, &reference));
    std::string index;
    AppendGraphString(extra_tuple ? "arena-index-v2" : "", &index);
    auto append = [&] {
      for (uint32_t value : {key.name.index, key.incoming.index, key.rule.index,
                             key.inputs.index, key.candidates.index,
                             key.used_rules, key.ownership, key.options})
        AppendGraphString(std::to_string(value), &index);
      AppendGraphString("small", &index);
    };
    append();
    if (extra_tuple) {
      key.options = key.ownership;
      append();
    }
    std::string selector;
    for (const auto& field :
         {std::string("paged-graph-selector-v1"), std::string("namespace"),
          io.file_identity, index})
      AppendGraphString(field, &selector);
    assert(WriteGenerationAdvice(root + "/" + kSelector, {selector}));
    GenerationTransaction transaction;
    Commit(&transaction);
  }
  BuildSession session;
  Configure(root);
  graph_capsule::Store reopened(
      root + "/.kati_capsules", "namespace", "globals",
      std::make_shared<resolved_graph::ContextTable>());
  assert(!reopened.PagedGraph() && !reopened.Find("small").empty());
}

void ForeignNamespaceReference(const std::string& root) {
  const auto origin = Publish(root, 'x');
  Publish(root, 'x', 0, false, "foreign", origin + "/" + kGraph);
  BuildSession session;
  Configure(root);
  graph_capsule::Store store(root + "/.kati_capsules", "foreign", "globals",
                             std::make_shared<resolved_graph::ContextTable>());
  assert(!store.PagedGraph() && !store.Find(Name(99999)).empty());
  auto lease = store.AcquireArena();
  assert(!lease || !lease->HasPagedKey(TestKey()));
}

void BadStoreReference(const std::string& root) {
  Publish(root, 'x');
  {
    BuildSession session;
    Configure(root);
    graph_capsule::Store store(
        root + "/.kati_capsules", "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>());
    auto lease = store.AcquireArena();
    auto graph = store.PagedGraph();
    assert(lease && graph);
    RetainTuple(store, TestKey(), Name(99999));
    assert(store.Save());
    // The malformed reference is committed with a valid generic wrapper and
    // identity; reopening must retain ordinary Store access without graph use.
    assert(WriteGenerationAdvice(root + "/.kati_capsules.chunk-paged-ref",
                                 {"malformed-reference"}));
    GenerationTransaction transaction;
    Commit(&transaction);
  }
  {
    BuildSession session;
    Configure(root);
    graph_capsule::Store store(
        root + "/.kati_capsules", "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>());
    assert(!store.PagedGraph() && !store.Find(Name(99999)).empty());
  }
}
void Reopen(const std::string& root, const std::string& other) {
  GraphHandle old;
  std::weak_ptr<const GenerationAdviceOwner> lease;
  std::string old_directory;
  {
    BuildSession session;
    Configure(root);
    const auto directory = Select(root);
    old_directory = directory;
    GraphCacheIo io;
    const auto graph_payload = CheckedRead(directory + "/" + kGraph, &io);
    auto values = std::make_shared<resolved_graph::ContextTable>();
    graph_capsule::Store reopened(root + "/.kati_capsules", "namespace",
                                  "globals", values);
    assert(reopened.Find(Name(99999)).size() > 0);
    auto retained_graph = reopened.PagedGraph();
    assert(retained_graph &&
           retained_graph->atoms()->FindExact<NameId>(Name(99999)).index ==
               100002);
    AtomStoreReceipt receipt;
    auto changed_graph = graph_payload;
    changed_graph.back() ^= 1;
    assert(!AtomStore::Load(changed_graph, directory + "/" + kGraph,
                            io.file_identity, kDraft, &receipt)
                .atoms);
    assert(!AtomStore::Load(graph_payload, directory + "/" + kGraph,
                            io.file_identity, 1024, &receipt)
                .atoms);
    auto loaded = AtomStore::Load(graph_payload, directory + "/" + kGraph,
                                  io.file_identity, kDraft, &receipt);
    assert(loaded.atoms && loaded.generation &&
           receipt.decoded_atoms == 100007 &&
           receipt.acquisition_peak_bytes <= kDraft &&
           loaded.atoms->FindExact<NameId>(Name(99999)).index == 100002);
    printf("loaded=%llu owned=%zu acquisition_peak=%zu\n",
           static_cast<unsigned long long>(receipt.decoded_atoms),
           receipt.owned_capacity_bytes, receipt.acquisition_peak_bytes);
    lease = loaded.generation;
    auto ref =
        retained_graph->Find(retained_graph->atoms().get(), NameId{100002});
    assert(ref);
    old = {retained_graph, *ref};
    loaded = {};
    // Same-named/same-shaped page from another committed generation must not
    // become authoritative under the first graph's binding.
    const auto page = FirstPage(directory, graph_payload);
    GraphCacheIo foreign_io;
    const auto foreign_graph = CheckedRead(other + "/" + kGraph, &foreign_io);
    const auto foreign = FirstPage(other, foreign_graph);
    fs::rename(page, page + ".missing");
    assert(!AtomStore::Load(graph_payload, directory + "/" + kGraph,
                            io.file_identity, kDraft, &receipt)
                .atoms);
    fs::rename(page + ".missing", page);
    assert(fs::copy_file(foreign, page, fs::copy_options::overwrite_existing));
    assert(!AtomStore::Load(graph_payload, directory + "/" + kGraph,
                            io.file_identity, kDraft, &receipt)
                .atoms);
    graph_capsule::Store refused(
        root + "/.kati_capsules", "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>());
    assert(!refused.PagedGraph() && !refused.Find(Name(99999)).empty());
    assert(old && old.owner->atoms()->Get(NameId{100002}) == Name(99999));
  }
  assert(!lease.expired());
  assert(old && old.owner->atoms()->Get(NameId{100002}) == Name(99999));
  for (unsigned i = 0; i < 3; ++i) {
    BuildSession session;
    Configure(root);
    assert(WriteGenerationAdvice(root + "/.kati_capsules", {"replacement"}));
    GenerationTransaction tx;
    Commit(&tx);
  }
  assert(fs::exists(old_directory));
  old = {};
  assert(lease.expired());
}

void ProducerIdentity() {
  BuildSession session;
  graph_capsule::Producer producer;
  producer.names = {"out", "out", "", ""};
  producer.flags = std::string(14, '0');
  producer.scope = "scope";
  producer.selected_rule = "rule";
  producer.file = "file";
  producer.line = "1";
  producer.rule_file = "rules";
  producer.rule_line = "2";
  producer.inputs[0] = {"a", "a", "b"};
  producer.implicit_inputs = {"implicit"};
  std::string observable;
  AppendGraphString("producer-observable-v1", &observable);
  for (const auto& name : producer.names)
    AppendGraphString(name, &observable);
  for (const auto* field :
       {&producer.flags, &producer.scope, &producer.selected_rule,
        &producer.file, &producer.line, &producer.rule_file,
        &producer.rule_line})
    AppendGraphString(*field, &observable);
  AppendGraphString("explicit", &observable);
  auto append_list = [&](const std::vector<std::string>& list) {
    std::string bytes;
    for (const auto& item : list)
      AppendGraphString(item, &bytes);
    AppendGraphString(bytes, &observable);
  };
  for (const auto& list : producer.inputs)
    append_list(list);
  append_list(producer.implicit_inputs);
  for (unsigned i = 0; i < 3; ++i)
    AppendGraphString("", &observable);
  resolved_graph::ContextTable writer;
  producer.result_identity = writer.Bind(observable);
  std::string encoded;
  AppendGraphString(producer.result_identity, &encoded);
  AppendGraphString(observable, &encoded);
  resolved_graph::ContextTable reader;
  assert(reader.Decode(encoded));
  const resolved_graph::Node semantic;
  const auto expected = reader.Get(producer.result_identity);
  assert(graph_capsule::EncodeProducerObservable(producer, semantic) ==
         expected);
  auto changed = producer;
  changed.scope += "x";
  assert(graph_capsule::EncodeProducerObservable(changed, semantic) !=
         expected);
  changed = producer;
  changed.inputs[0].erase(changed.inputs[0].begin());
  assert(graph_capsule::EncodeProducerObservable(changed, semantic) !=
         expected);
  changed = producer;
  changed.rule_file += "x";
  assert(graph_capsule::EncodeProducerObservable(changed, semantic) !=
         expected);
}

void SharedLaunchEnvironment(const std::string& root) {
  fs::create_directories(root);
  const auto expected = graph_capsule::EncodeStaticLaunchEnvironment(
      {"export FIXTURE=1\n", "fixture snapshot", "prefix", "workspace"});
  {
    BuildSession session;
    Configure(root);
    auto values = std::make_shared<resolved_graph::ContextTable>();
    graph_capsule::Store store(root + "/.kati_capsules", "namespace", "globals",
                               values);
    values = store.values();
    const auto shared = values->Bind(expected);
    const auto invalid = values->Bind("not a launch environment");
    for (const std::string name : {"first", "second", "invalid"}) {
      graph_capsule::Record packet;
      AppendGraphString("fixture", &packet.key);
      AppendGraphString(name, &packet.key);
      packet.incoming_scope = packet.effective_scope =
          values->BindScope(nullptr);
      graph_capsule::Producer producer;
      producer.names[0] = producer.names[1] = name;
      producer.flags = "10000000000000";
      producer.scope = packet.effective_scope;
      producer.key = packet.key;
      producer.result_identity = values->Bind("result");
      producer.line = producer.rule_line = "0";
      producer.output_kind = "regular";
      producer.leaf = true;
      EmissionRecord emission;
      emission.target = name;
      emission.key = "original";
      emission.launch_environment_id = name == "invalid" ? invalid : shared;
      producer.emission =
          values->Bind(emission.Encode("terminal-capsule-fragment-v1"));
      packet.producers.push_back(std::move(producer));
      assert(store.Replace(name, packet));
    }
    assert(store.Save());
    GenerationTransaction transaction;
    Commit(&transaction);
  }
  BuildSession session;
  Configure(root);
  graph_capsule::Store store(root + "/.kati_capsules", "namespace", "globals",
                             std::make_shared<resolved_graph::ContextTable>());
  const auto first = store.OpenRecord("first");
  const auto second = store.OpenRecord("second");
  assert(first && second && first->checked_owner == second->checked_owner);
  const auto& first_id =
      first->producers[0].emission_consumer->launch_environment_id;
  const auto& second_id =
      second->producers[0].emission_consumer->launch_environment_id;
  assert(first_id == second_id &&
         first->checked_owner->Get(first_id) == expected &&
         !store.OpenRecord("invalid"));
}

void PersistEqualPrivateTrace(const std::string& root) {
  fs::create_directories(root);
  for (const char* name : {"parent", "old", "new", "old2", "new2"})
    std::ofstream(root + "/" + name) << name;
  const auto exists = [](const std::string& path) {
    ObservationLog log(false);
    Exists(path);
    assert(log.valid() && log.records().size() == 1);
    return log.records().front();
  };
  {
    BuildSession session;
    Configure(root);
    graph_capsule::Store store(
        root + "/.kati_capsules", "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>());
    auto values = store.values();
    graph_capsule::Record packet;
    AppendGraphString("fixture", &packet.key);
    AppendGraphString("query", &packet.key);
    packet.incoming_scope = packet.effective_scope = values->BindScope(nullptr);
    auto make_producer = [&](std::string name, bool leaf) {
      graph_capsule::Producer producer;
      producer.names[0] = producer.names[1] = std::move(name);
      producer.flags = std::string(14, '0');
      producer.scope = packet.effective_scope;
      producer.key = packet.key;
      producer.result_identity = values->Bind(leaf ? "present" : "parent");
      producer.line = producer.rule_line = "0";
      producer.output_kind = "regular";
      producer.leaf = leaf;
      return producer;
    };
    auto parent = make_producer("target", false);
    auto child = make_producer("child", true);
    auto second = make_producer("second", true);
    parent.inputs[0] = {"child", "second"};
    const auto interface = values->Bind("child interface");
    for (size_t i = 0; i < parent.inputs[0].size(); ++i) {
      const auto& name = parent.inputs[0][i];
      const resolved_graph::ChildQuery query{
          name, name, "target", "", packet.effective_scope,
          name, name, interface};
      std::string request;
      AppendGraphString("0", &request);
      AppendGraphString(std::to_string(i), &request);
      query.AppendTo(&request);
      parent.operations.push_back({graph_capsule::Operation::Kind::kChild,
                                   std::to_string(i + 1), request});
    }
    const ObservationRecord tail{ObservationKind::SelectionMembership,
                                 {"parent-tail", "1"}};
    parent.facts = {values->Bind(exists(root + "/parent").Encode()),
                    values->Bind(tail.Encode())};
    child.facts = {values->Bind(exists(root + "/switch").Encode()),
                   values->Bind(exists(root + "/old").Encode())};
    second.facts = {values->Bind(exists(root + "/switch2").Encode()),
                    values->Bind(exists(root + "/old2").Encode())};
    parent.event_order = "foof";
    child.event_order = second.event_order = "ff";
    parent.fact_reads = {{0, false}, {1, true}, {2, true}, {1, false}};
    child.fact_reads = second.fact_reads = {{0, false}, {1, false}};
    packet.ordered_facts = {parent.facts[0], child.facts[0],  child.facts[1],
                            second.facts[0], second.facts[1], parent.facts[1]};
    packet.producers = {parent, child, second};
    packet.ordered_facts_complete = packet.mixed_facts_complete =
        packet.event_order_complete = true;
    assert(store.Replace("target", packet) && store.Save());
    GenerationTransaction transaction;
    Commit(&transaction);
  }
  std::ofstream(root + "/switch") << "switch";
  unsigned tail_reads = 0;
  const auto validate = [&](const graph_capsule::FactSlot& fact) {
    assert(fact.record->kind == ObservationKind::SelectionMembership);
    ++tail_reads;
    return fact.record->fields.back() == "1";
  };
  const auto resolver = [&](const graph_capsule::Record&, size_t index,
                            const resolved_graph::ChildQuery& query) {
    assert((index == 1 && query.query == "child") ||
           (index == 2 && query.query == "second"));
    const std::string suffix = index == 1 ? "" : "2";
    const auto epoch = FilesystemObservationEpoch();
    ObservationLog log(false);
    const bool selected = Exists(root + "/switch" + suffix);
    const bool present = Exists(root + (selected ? "/new" : "/old") + suffix);
    return graph_capsule::Store::CurrentProducerFacts{
        present ? "present" : "missing", "regular", log.block(), epoch};
  };
  {
    BuildSession session;
    Configure(root);
    graph_capsule::Store store(
        root + "/.kati_capsules", "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>());
    auto record = store.OpenRecord("target");
    assert(record);
    store.PrepareFactBatch({"target"});
    unsigned calls = 0;
    const auto recompute = [&](const graph_capsule::Record& packet,
                               size_t index,
                               const resolved_graph::ChildQuery& query) {
      ++calls;
      return resolver(packet, index, query);
    };
    const auto invalidate = [&](const graph_capsule::FactSlot& fact) {
      InvalidateFileObservations();
      return validate(fact);
    };
    std::shared_ptr<const graph_capsule::Record> current;
    assert(store.FactsCurrent(*record, 1, invalidate, recompute, &current) ==
           false);
    assert(calls == 1 && !current);
    assert(store.FactsCurrent(*record, 1, validate, recompute, &current) ==
           false);
    assert(calls == 1 && !current);
    tail_reads = 0;
  }
  {
    BuildSession session;
    Configure(root);
    graph_capsule::Store store(
        root + "/.kati_capsules", "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>());
    auto record = store.OpenRecord("target");
    assert(record);
    store.PrepareFactBatch({"target"});
    std::shared_ptr<const graph_capsule::Record> current, retry;
    assert(store.FactsCurrent(*record, 1, validate, resolver, &current) ==
           true);
    assert(current && current->references_checked &&
           current->checked_owner == record->checked_owner &&
           current->ordered_facts != record->ordered_facts);
    assert(current->producers[1].checked_facts[1]->record->fields[0] ==
           root + "/new");
    assert(store.FactsCurrent(*record, 1, validate, resolver, &retry) == true &&
           current == retry);
    assert(tail_reads == 1);
    std::ofstream(root + "/switch2") << "switch2";
    assert(store.FactsCurrent(*record, 2, validate, resolver, &retry) == true);
    assert(retry && retry != current &&
           retry->producers[1].checked_facts[1]->record->fields[0] ==
               root + "/new" &&
           retry->producers[2].checked_facts[1]->record->fields[0] ==
               root + "/new2");
    assert(store.Retain("target", record) && store.Save());
    GenerationTransaction transaction;
    Commit(&transaction);
  }
  fs::remove(root + "/new");
  {
    BuildSession session;
    Configure(root);
    graph_capsule::Store store(
        root + "/.kati_capsules", "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>());
    auto record = store.OpenRecord("target");
    assert(record &&
           record->producers[1].checked_facts[1]->record->fields[0] ==
               root + "/new" &&
           record->producers[2].checked_facts[1]->record->fields[0] ==
               root + "/new2");
    store.PrepareFactBatch({"target"});
    tail_reads = 0;
    std::shared_ptr<const graph_capsule::Record> current;
    assert(store.FactsCurrent(*record, 1, validate, resolver, &current) ==
               false &&
           !current);
    assert(tail_reads == 0);
  }
}
void RejectReturnedAvailabilityForDifferentSubject(const std::string& root) {
  fs::create_directories(root);
  const auto candidate = root + "/candidate";
  const auto capture = [&](std::string_view output) {
    ObservationLog observations(false);
    const bool present = Exists(candidate);
    const auto trace = observations.block();
    assert(trace);
    return graph_capsule::CaptureSelectionAvailability(output, "candidate-rule",
                                                       present, *trace);
  };
  {
    BuildSession session;
    Configure(root);
    graph_capsule::Store store(
        root + "/.kati_capsules", "namespace", "globals",
        std::make_shared<resolved_graph::ContextTable>());
    const auto values = store.values();
    graph_capsule::Record packet;
    AppendGraphString("fixture", &packet.key);
    AppendGraphString("wrong-availability-subject", &packet.key);
    packet.incoming_scope = packet.effective_scope = values->BindScope(nullptr);
    packet.catalogue = values->Bind("candidate-rule");
    const auto observation = capture("target");
    assert(observation && observation->fields[2] == "0");
    graph_capsule::Producer producer;
    producer.names[0] = producer.names[1] = "target";
    producer.flags = std::string(14, '0');
    producer.scope = packet.effective_scope;
    producer.key = packet.key;
    producer.result_identity = values->Bind("target");
    producer.line = producer.rule_line = "0";
    producer.output_kind = "regular";
    producer.facts = {values->Bind(observation->Encode())};
    producer.event_order = "f";
    producer.fact_reads = {{0, false}};
    packet.ordered_facts = producer.facts;
    packet.producers = {producer};
    packet.ordered_facts_complete = packet.mixed_facts_complete =
        packet.event_order_complete = true;
    assert(store.Replace("target", packet) && store.Save());
    GenerationTransaction transaction;
    Commit(&transaction);
  }
  std::ofstream(candidate) << "present";
  BuildSession session;
  Configure(root);
  g_flags.capsule_validation = Flags::CapsuleValidation::kScan;
  Evaluator evaluator;
  graph_capsule::Current().evaluator = &evaluator;
  graph_capsule::Current().recipe_epoch = evaluator.recipe_snapshot_epoch();
  graph_capsule::Store store(root + "/.kati_capsules", "namespace", "globals",
                             std::make_shared<resolved_graph::ContextTable>());
  const auto record = store.OpenRecord("target");
  assert(record && record->selection_availability);
  store.PrepareFactBatch({"target"});
  const auto stats = root + "/checked-callback.json";
  g_flags.stats_json = stats.c_str();
  unsigned callbacks = 0;
  std::shared_ptr<const graph_capsule::Record> replacement;
  const auto wrong_subject = [&](std::string_view output,
                                 std::string_view rule) {
    assert(output == "target" && rule == "candidate-rule");
    ++callbacks;
    const auto proof = capture("different-target");
    assert(proof && proof->fields[2] == "1");
    return proof;
  };
  assert(store.FactsCurrent(
             *record, 1, [](const auto&) { return false; },
             [](const auto&, size_t, const auto&) { return std::nullopt; },
             &replacement, {}, wrong_subject) == false);
  assert(callbacks == 1 && !replacement);
  ReportAllStats();
  g_flags.stats_json = nullptr;
  graph_capsule::Current().evaluator = nullptr;
  std::ifstream input(stats);
  std::string json;
  assert(std::getline(input, json));
  const std::string prefix =
      "\"capsule.fact_checks.callback.selection_availability.";
  assert(json.find(prefix + "attempted\":1") != std::string::npos &&
         json.find(prefix + "refused\":1") != std::string::npos &&
         json.find(prefix + "completed\"") == std::string::npos);
  puts("checked-availability wrong-subject attempted=1 refused=1 completed=0");
}
}  // namespace
int main(int argc, char** argv) {
  assert(argc == 1 || argc == 2);
  char pattern[] = "/tmp/omktr-atom-store-XXXXXX";
  const char* temporary = argc == 1 ? mkdtemp(pattern) : nullptr;
  assert(argc != 1 || temporary);
  const std::string root = argc == 1 ? temporary : argv[1];
  KnownSymbolProbe();
  ProducerIdentity();
  BoundedGraphStage(root + "/bounded-graph");
  const auto first = Publish(root + "/first", 'x');
  const auto foreign = Publish(root + "/foreign", 'y');
  (void)first;
  Reopen(root + "/first", foreign);
  MalformedStore(root + "/bad-count", 1);
  MalformedStore(root + "/bad-prefix", 2);
  MalformedStore(root + "/bad-size", 3);
  MalformedStore(root + "/bad-duplicate", 4);
  SmallOwnerRebind(root + "/small");
  ObsoleteOffsetStore(root + "/old-offset");
  StrictPagedRootIndex(root + "/strict-root-index");
  StrictPagedRootIndex(root + "/strict-root-index-corrupt", true);
  StrictPagedRootIndex(root + "/strict-root-index-aggregate", false, true);
  SmallOwnerRebind(root + "/legacy-index", true);
  SmallOwnerSaveFallback(root + "/optional-ref-refusal", false);
  SmallOwnerSaveFallback(root + "/offset-ref-refusal", false, true);
  SmallOwnerSaveFallback(root + "/compact-ref-refusal", false, false, true);
  SmallOwnerSaveFallback(root + "/appended-owner", true);
  AppendCarry(root + "/append-carry");
  AppendCarry(root + "/slot-reserve", true);
  StrictLaunchDictionaryAuthority(root + "/strict-launch-origin");
  SelectorRewrite(root + "/selector-rewrite");
  MalformedSelector(root + "/selector-schema", false);
  MalformedSelector(root + "/selector-extra", true);
  GreenCarry(root + "/green");
  ForeignNamespaceReference(root + "/foreign-namespace");
  SharedLaunchEnvironment(root + "/launch-environment");
  PersistEqualPrivateTrace(root + "/equal-private-trace");
  RejectReturnedAvailabilityForDifferentSubject(root +
                                                "/wrong-availability-subject");
  BadStoreReference(root + "/bad-reference");
  if (temporary)
    fs::remove_all(root);
}
