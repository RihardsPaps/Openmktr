# FORK MODIFICATION NOTICE (2026)
# Exercise regression cases from real-world Make workflows.
# Run incremental build and execution-mode regressions.
# Share the audited toolchain with PR and sanitizer builds.
# Qualify graph correctness, compiler tooling, workspace experiments and traces.
# Exercise developer tools in Direct and managed Ninja modes.
# Check intermediate freshness, recipe invalidation and parallel dispatch.
# Check VPATH stamp migration and emission ownership in the reference image.
# Check typed worker adoption and competing publication.
# Check terminal capsule graph changes and conservative fallback.
# Copy linked capsule test sources before the portable build step.
# Changed by the Openmktr fork, maintained by Rihards Paps and
# Haralds Paps. Adapted build, CI, or repository configuration for the GNU-free fork.
# Run portable Portage adapter and load-limit checks in the reference gate.
# Check cross-version campaign evidence accounting without installing ccache.
# Check paired Ninja benchmark evidence accounting without release sources.
# Check persistent workspaces, idle compression and their distribution helper.
# Exercise native graph optimization behavior in the portable gate.
# Exercise the shared Portage manager backend.
# Lock the refreshed base packages and require modern Ninja jobserver checks.
# Include runtime recipe producer/consumer regressions in the portable gate.
# Check campaign accounting and disposable adapters without GNU prerequisites.
# Reuse compilation layers when only campaign scripts, tests or docs change.
# Cover generation-pinned commands and standalone graph compatibility.
# Exercise recipe exports and shell regeneration environments.
# Check evaluation cache lifetime at the recording admission limit.
# Check VPATH reuse across filesystem observations and lookup changes.
# Check isolated LLVM profile graph generation without training workloads.
# Check explicit canonical emission reuse and its default-off boundary.
# Check deferred preparation proofs, mode transport and publication fallback.
# Check default-off explicit resolved records and lexical-provider refusals.
# Check pure selection certificates and live rule/context mutation behavior.
# Upstream material retains its Apache-2.0 terms. Fork modifications are
# covered by Mozilla Public License 2.0; see docs/LICENSING.md and NOTICE
# at the repository root. Original notices below remain applicable.

FROM docker.io/chimeralinux/chimera@sha256:29102d7e12a1f464707d7aba19ce53e652d277861838ed4129178d0655444b1a AS toolchain

# Chimera ships Clang/LLVM, musl, libc++, and a BSD-derived userland.
COPY tools/chimera-packages.lock tools/install_reference_packages.sh tools/check_reference_packages.py /toolchain/tools/
WORKDIR /toolchain
RUN sh tools/install_reference_packages.sh
RUN for package in gcc glibc bash coreutils findutils; do \
      if apk info -e "$package" >/dev/null 2>&1; then \
        echo "unexpected GNU package: $package" >&2; exit 1; \
      fi; \
    done

WORKDIR /workspace

FROM toolchain AS source
COPY . .
ARG OMKTR_SOURCE_REVISION
ENV OMKTR_SOURCE_REVISION=$OMKTR_SOURCE_REVISION

FROM toolchain AS reference
COPY build.ninja ./
COPY src/ ./src/
COPY tests/capsule_atom_store_test.cc tests/generation_page_provenance_test.cc tests/capsule_runtime_queries_test.cc ./tests/
COPY tools/ ./tools/
ARG OMKTR_SOURCE_REVISION
ENV OMKTR_SOURCE_REVISION=$OMKTR_SOURCE_REVISION
RUN ninja -f build.ninja -j 4 omktr tests
RUN if ldd omktr | grep -E 'libstdc\+\+|libgcc|libc\.so\.6'; then exit 1; fi
COPY . .
RUN python tests/uboot_efi.py && python tests/bfd_freshness.py && python tests/intermediate_freshness.py && \
    python tests/sqlite_invalidation.py && python tests/simple_spawn.py && \
    python tests/parallel_recipes.py && python tests/eval_performance.py
RUN python tests/vpath_kind_regen.py && python tests/vpath_stamp_migration.py && python tests/emission_shards.py
RUN python tests/campaign_measure.py && python tests/campaign_adapters.py && python tests/campaign.py && python tests/campaign_gate.py && python tests/pinned_recipes.py && python tests/recipe_exports.py && python tests/shell_export_regeneration.py && python tests/evaluation_dictionary.py && python tests/vpath_resolution.py && python tests/profile_build.py && python tests/incremental_emission.py && python tests/recipe_preparation.py && python tests/selection_queries.py && python tests/resolved_subgraphs.py && python tests/graph_capsules.py

CMD ["/bin/sh", "-c", "out/session_test && out/ready_queue_test && out/timeutil_test && out/find_test && out/ninja_test && out/strutil_test && out/load_limit_test && out/capsule_sequence_test && out/capsule_graph_test && out/capsule_atom_pages_test && out/capsule_atom_store_test && out/generation_page_provenance_test && python tests/capsule_runtime_queries.py RuntimeQueries.test_native_ordinary_projection_and_persistent_ledger RuntimeQueries.test_store_refreshes_an_equal_private_source_trace RuntimeQueries.test_journal_mmap_source_uses_ordinary_freshness && python tests/capsule_worker_delta.py WorkerDelta.test_one_conversion_and_conservative_admission WorkerDelta.test_typed_snapshot_owner_adopts_and_reopens_in_same_parent WorkerDelta.test_journal_typed_worker_adopts_with_ordinary_fallback WorkerDelta.test_journal_typed_worker_rechecks_write_after_serialized_receipt WorkerDelta.test_typed_post_pin_competing_publication_preserves_parent WorkerDelta.test_changed_overlay_does_not_reuse_other_root_fact WorkerDelta.test_failed_conversion_and_ninja_require_current_validation WorkerDelta.test_update_shell_does_not_inherit_private_descriptors WorkerDelta.test_worker_monitor_source_root_interval WorkerDelta.test_worker_monitor_topology_fallback_uses_ordinary_validation && out/capsule_arena_snapshot_test && OMKTR_BINARY=/workspace/omktr python tests/capsule_snapshot_no_native.py && OMKTR_BINARY=/workspace/omktr python tests/capsule_snapshot_negatives.py && python tests/version_generator.py && python tests/architecture.py && python tests/correctness.py && python tests/build_tools.py && python tests/build_reliability.py && python tests/incremental_builds.py && python tests/gnu_workflows.py && python tests/semantics_compat.py && python tests/timeline.py && python tests/workspace_lab.py && python tests/generated_recipe_reads.py && python tests/graph_optimizations.py && OMKTR_TEST_GRAPH_FEATURES=recursive,monitor,depfiles,statement_replay,pinned_recipes python tests/correctness.py && python tests/make_compat_regressions.py && python tests/portage.py && python tests/manager.py && python tests/manager_terminal.py && python tests/load_limits.py && python tests/portage_validation.py && python tests/cross_version_cache.py && python tests/ninja_benchmark.py && python tests/workspace.py && python tests/ninja_jobserver.py && python tests/release_packaging.py && python tests/regression.py && OMKTR_TEST_GRAPH_FEATURES=recursive,monitor,depfiles,statement_replay,pinned_recipes python tests/regression.py && sh testcase/dump/run.sh"]
