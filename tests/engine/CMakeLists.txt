add_executable(ffengine_index_pipeline_tests
  test_index_pipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/IndexPipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/VolumeIdentity.cpp
)
target_include_directories(ffengine_index_pipeline_tests PRIVATE ${CMAKE_SOURCE_DIR}/src/engine/src)
target_link_libraries(ffengine_index_pipeline_tests PRIVATE ffindexstore ffprotocol ffsearch Rpcrt4 Shell32 Ole32)
# rule-pruning-durability-and-reconciliation-failure-closure: keep the named
# secondary-write fault seam out of the production IndexPipeline target.
target_compile_definitions(ffengine_index_pipeline_tests PRIVATE FF_INDEX_PIPELINE_TESTING=1)

add_test(NAME ffengine_index_pipeline_tests COMMAND ffengine_index_pipeline_tests)

# original-vision-journey-recovery 4.9: bounded synthetic indexed ranking
# qualification across actual hot and cold read planes (reconciled from the
# storage-ranking-residency local input at task 1.3); do not run the unrelated
# larger ingestion executable here.
add_executable(ffengine_storage_ranking_residency_tests
  test_storage_ranking_residency.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/IndexPipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/VolumeIdentity.cpp)
target_include_directories(ffengine_storage_ranking_residency_tests PRIVATE ${CMAKE_SOURCE_DIR}/src/engine/src)
target_link_libraries(ffengine_storage_ranking_residency_tests PRIVATE ffindexstore ffprotocol ffsearch Rpcrt4 Shell32 Ole32)
target_compile_definitions(ffengine_storage_ranking_residency_tests PRIVATE FF_INDEX_PIPELINE_TESTING=1)
add_test(NAME ffengine_storage_ranking_residency_tests COMMAND ffengine_storage_ranking_residency_tests)
set_tests_properties(ffengine_storage_ranking_residency_tests PROPERTIES TIMEOUT 60)

# durable-cold-search-index-and-hybrid-residency 4.2: bounded, disposable
# ordinary error-return and pinned-reader tests. Historical deliberate-crash
# cases require an explicit separate invocation and are NOT default CTest.
add_executable(ffengine_storage_pressure_tests
  test_storage_pressure.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/IndexPipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/VolumeIdentity.cpp)
target_include_directories(ffengine_storage_pressure_tests PRIVATE ${CMAKE_SOURCE_DIR}/src/engine/src)
target_link_libraries(ffengine_storage_pressure_tests PRIVATE ffindexstore ffprotocol ffsearch sqlite3 Rpcrt4 Shell32 Ole32)
add_test(NAME ffengine_storage_pressure_tests COMMAND ffengine_storage_pressure_tests --ordinary-only)
set_tests_properties(ffengine_storage_pressure_tests PROPERTIES TIMEOUT 180)

add_executable(ffengine_volume_session_manager_tests
  test_volume_session_manager.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/IndexPipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/PrivilegedConnection.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/VolumeIdentity.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/VolumeSessionManager.cpp
)
target_include_directories(ffengine_volume_session_manager_tests PRIVATE ${CMAKE_SOURCE_DIR}/src/engine/src)
target_link_libraries(ffengine_volume_session_manager_tests PRIVATE ffindexstore ffprotocol ffsearch ffipc ffsetup Rpcrt4 Shell32 Ole32)
# harden-ipc-trust-boundary-gaps 2.2: enables the service-identity verifier
# seam so the heartbeat revalidation path is testable without production pins.
target_compile_definitions(ffengine_volume_session_manager_tests PRIVATE FF_PRIVILEGED_CONNECTION_TESTING=1)
target_compile_definitions(ffengine_volume_session_manager_tests PRIVATE FF_INDEX_PIPELINE_TESTING=1)
add_test(NAME ffengine_volume_session_manager_tests COMMAND ffengine_volume_session_manager_tests)

# legacy-protocol-correctness-and-raw-volume-cancellation-closure 2.2/2.3:
# deterministic mixed-version failed-scan reproducer. Compiles the real
# service scanner and the real engine dispatch/session/pipeline sources into
# one executable so a single test binds the service's terminal decision to
# the engine's durable outcome for every supported negotiation.
add_executable(ffengine_legacy_scan_failure_binding_tests
  test_legacy_scan_failure_binding.cpp
  ${CMAKE_SOURCE_DIR}/src/indexsvc/src/VolumeScanner.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/IndexPipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/PrivilegedConnection.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/VolumeIdentity.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/VolumeSessionManager.cpp
)
target_include_directories(ffengine_legacy_scan_failure_binding_tests PRIVATE
  ${CMAKE_SOURCE_DIR}/src/engine/src
  ${CMAKE_SOURCE_DIR}/src/indexsvc/src
  ${CMAKE_SOURCE_DIR}/src/ipc/include)
target_link_libraries(ffengine_legacy_scan_failure_binding_tests PRIVATE
  ffindexstore ffprotocol ffsearch ffipc ffsetup ffmftparser ffusnparser ffindexsvcprobes Rpcrt4 Shell32 Ole32)
target_compile_definitions(ffengine_legacy_scan_failure_binding_tests PRIVATE
  FF_INDEXSVC_TESTING=1 FF_PRIVILEGED_CONNECTION_TESTING=1)
add_test(NAME ffengine_legacy_scan_failure_binding_tests
  COMMAND ffengine_legacy_scan_failure_binding_tests)

# final-residual-hardening-and-hosted-ci-recovery 2.5: keep the verifier and
# unique-pipe seams exclusive to the focused engine lifecycle test target.
add_executable(ffengine_privileged_connection_seam_policy_tests
  test_privileged_connection_testing_policy.cpp)
add_test(NAME ffengine_privileged_connection_seam_policy_tests
  COMMAND ffengine_privileged_connection_seam_policy_tests)
set_tests_properties(ffengine_privileged_connection_seam_policy_tests PROPERTIES
  TIMEOUT 30 WORKING_DIRECTORY "${CMAKE_SOURCE_DIR}")

# Portable pin-enforcement suite: no elevation, no production signer/pins, no
# trust-store mutation. This is the mandatory default; it must keep passing on
# an ordinary non-admin Windows host and in hosted CI.
add_executable(ffengine_authenticode_verification_tests
  test_authenticode_verification.cpp
)
target_include_directories(ffengine_authenticode_verification_tests PRIVATE ${CMAKE_SOURCE_DIR}/src/engine/src)
target_link_libraries(ffengine_authenticode_verification_tests PRIVATE ffsetup)
add_custom_target(ffengine_authenticode_fixture_script ALL
  COMMAND ${CMAKE_COMMAND} -E copy_if_different
    "${CMAKE_CURRENT_SOURCE_DIR}/AuthenticodeFixture.ps1"
    "$<TARGET_FILE_DIR:ffengine_authenticode_verification_tests>/AuthenticodeFixture.ps1"
  DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/AuthenticodeFixture.ps1"
)
add_dependencies(ffengine_authenticode_verification_tests ffengine_authenticode_fixture_script)
add_test(NAME ffengine_authenticode_verification_tests COMMAND ffengine_authenticode_verification_tests)

# Privileged CurrentUser\Root trust-store integration suite: opt-in only, not
# part of the default CTest run. See AGENTS.md "Normal Development vs.
# Privileged Trust-Store Validation" and verify/run_privileged_trust_tests.ps1.
# The option is declared once in the top-level CMakeLists.txt.
if(FASTFILES_ENABLE_PRIVILEGED_TRUST_TESTS)
  add_executable(ffengine_authenticode_wintrust_integration_tests
    test_authenticode_wintrust_integration.cpp
  )
  target_include_directories(ffengine_authenticode_wintrust_integration_tests PRIVATE ${CMAKE_SOURCE_DIR}/src/engine/src)
  target_link_libraries(ffengine_authenticode_wintrust_integration_tests PRIVATE ffsetup)
  add_custom_target(ffengine_authenticode_wintrust_fixture_script ALL
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
      "${CMAKE_CURRENT_SOURCE_DIR}/AuthenticodeFixture.ps1"
      "$<TARGET_FILE_DIR:ffengine_authenticode_wintrust_integration_tests>/AuthenticodeFixture.ps1"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/AuthenticodeFixture.ps1"
  )
  add_dependencies(ffengine_authenticode_wintrust_integration_tests ffengine_authenticode_wintrust_fixture_script)
  add_test(NAME ffengine_authenticode_wintrust_integration_tests
    COMMAND ffengine_authenticode_wintrust_integration_tests)
  add_test(NAME ffengine_authenticode_wintrust_integration_timestamp_tests
    COMMAND ffengine_authenticode_wintrust_integration_tests --timestamped)
  set_tests_properties(ffengine_authenticode_wintrust_integration_tests
    ffengine_authenticode_wintrust_integration_timestamp_tests
    PROPERTIES TIMEOUT 600 LABELS privileged-trust)
endif()

add_executable(ffengine_degraded_special_files_tests
  test_degraded_special_files.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/DegradedModeEnumerator.cpp
)
target_include_directories(ffengine_degraded_special_files_tests PRIVATE ${CMAKE_SOURCE_DIR}/src/engine/src)
target_link_libraries(ffengine_degraded_special_files_tests PRIVATE shell32)
add_test(NAME ffengine_degraded_special_files_tests COMMAND ffengine_degraded_special_files_tests)

add_executable(ffengine_directory_watcher_tests
  test_directory_watcher.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/DirectoryWatcher.cpp
)
target_include_directories(ffengine_directory_watcher_tests PRIVATE ${CMAKE_SOURCE_DIR}/src/engine/src)
target_link_libraries(ffengine_directory_watcher_tests PRIVATE ffprotocol)
target_compile_definitions(ffengine_directory_watcher_tests PRIVATE FF_DIRECTORY_WATCHER_TESTING=1)
add_test(NAME ffengine_directory_watcher_tests COMMAND ffengine_directory_watcher_tests)

# close-idle-drop-activity-race D3: deterministic IdleManager coverage for the
# idle-drop vs activity race. FF_IDLE_MANAGER_TESTING compresses the monitor
# cadence; the production binary keeps the 15-second interval.
add_executable(ffengine_idle_manager_tests
  test_idle_manager.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/IdleManager.cpp
)
target_include_directories(ffengine_idle_manager_tests PRIVATE ${CMAKE_SOURCE_DIR}/src/engine/src)
target_compile_definitions(ffengine_idle_manager_tests PRIVATE FF_IDLE_MANAGER_TESTING=1)
add_test(NAME ffengine_idle_manager_tests COMMAND ffengine_idle_manager_tests)

add_executable(ffengine_ui_server_lifecycle_tests
  test_ui_server_lifecycle.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/UiServer.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/IndexPipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/VolumeIdentity.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/DirectoryWatcher.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/SnapshotPublisher.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/DegradedModeEnumerator.cpp
)
target_include_directories(ffengine_ui_server_lifecycle_tests PRIVATE ${CMAKE_SOURCE_DIR}/src/engine/src)
target_link_libraries(ffengine_ui_server_lifecycle_tests PRIVATE ffprotocol ffipc ffsetup ffindexstore ffsearch Rpcrt4 Shell32 Ole32)
# fix-initial-snapshot-handshake: enables the initial-publication
# failure-injection seams (see SnapshotPublisher.h) for fail-closed coverage.
target_compile_definitions(ffengine_ui_server_lifecycle_tests PRIVATE FF_SNAPSHOT_PUBLISHER_TESTING=1)
add_test(NAME ffengine_ui_server_lifecycle_tests COMMAND ffengine_ui_server_lifecycle_tests)


# performance-closure-and-multisurface-acceleration 6.2/6.3: pooled-name
# lifetime proofs (repeated generation replacement, bounded teardown,
# concurrent readers, copy/move beside live readers) and engine-level exact
# fixture output equivalence between the pooled and owning exports.
add_executable(ffengine_pooled_snapshot_lifetime_tests
  test_pooled_snapshot_lifetime.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/IndexPipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/VolumeIdentity.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/SnapshotPublisher.cpp
)
target_include_directories(ffengine_pooled_snapshot_lifetime_tests PRIVATE ${CMAKE_SOURCE_DIR}/src/engine/src)
target_link_libraries(ffengine_pooled_snapshot_lifetime_tests PRIVATE ffindexstore ffprotocol ffsearch ffsetup Rpcrt4 Shell32 Ole32)
add_test(NAME ffengine_pooled_snapshot_lifetime_tests COMMAND ffengine_pooled_snapshot_lifetime_tests)

add_executable(ffengine_snapshot_publisher_tests
  test_snapshot_publisher.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/SnapshotPublisher.cpp
)
target_include_directories(ffengine_snapshot_publisher_tests PRIVATE ${CMAKE_SOURCE_DIR}/src/engine/src)
target_link_libraries(ffengine_snapshot_publisher_tests PRIVATE ffprotocol ffsetup)
# fix-initial-snapshot-handshake: enables the initial-publication
# failure-injection seams (see SnapshotPublisher.h) for fail-closed coverage.
target_compile_definitions(ffengine_snapshot_publisher_tests PRIVATE FF_SNAPSHOT_PUBLISHER_TESTING=1)
add_test(NAME ffengine_snapshot_publisher_tests COMMAND ffengine_snapshot_publisher_tests)

# fix-initial-snapshot-handshake (tasks.md 3.x): end-to-end EngineClient <->
# UiServer handshake over the real control pipe and real shared-memory
# snapshots, with no directory published first. Unprivileged, no service, no
# signing, no persistent user index.
add_executable(ffengine_client_handshake_tests
  test_engine_client_handshake.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/UiServer.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/DirectoryWatcher.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/SnapshotPublisher.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/DegradedModeEnumerator.cpp
  ${CMAKE_SOURCE_DIR}/src/ui/src/EngineClient.cpp
  ${CMAKE_SOURCE_DIR}/src/ui/src/EngineDiscovery.cpp
)
target_include_directories(ffengine_client_handshake_tests PRIVATE
  ${CMAKE_SOURCE_DIR}/src/engine/src
  ${CMAKE_SOURCE_DIR}/src/ui/src
  ${CMAKE_SOURCE_DIR}/src/ui/include)
target_link_libraries(ffengine_client_handshake_tests PRIVATE ffprotocol ffipc ffsetup ffindexstore shell32)
add_test(NAME ffengine_client_handshake_tests COMMAND ffengine_client_handshake_tests)

add_executable(ffengine_ui_owned_lifecycle_tests test_ui_owned_lifecycle.cpp)
target_include_directories(ffengine_ui_owned_lifecycle_tests PRIVATE
  ${CMAKE_SOURCE_DIR}/src/setup/include
  ${CMAKE_SOURCE_DIR}/src/protocol/include
  ${CMAKE_SOURCE_DIR}/src/ipc/include)
target_link_libraries(ffengine_ui_owned_lifecycle_tests PRIVATE ffprotocol ffipc ffsetup Shell32 Ole32)
target_compile_definitions(ffengine_ui_owned_lifecycle_tests PRIVATE
  FF_ENGINE_EXE_PATH="$<TARGET_FILE:FastFilesEngine>")
add_dependencies(ffengine_ui_owned_lifecycle_tests FastFilesEngine)
add_test(NAME ffengine_ui_owned_lifecycle_tests COMMAND ffengine_ui_owned_lifecycle_tests)
set_tests_properties(ffengine_ui_owned_lifecycle_tests PROPERTIES TIMEOUT 60)

# active-path-runtime-resilience 5.2/5.3: headless marked-fixture churn over
# the production degraded watcher, snapshot publication, reconnect, and local
# search seams. The default one-second run is a correctness CTest; the
# verification capability supplies a bounded longer duration and samples the
# owned process externally.
add_executable(ffengine_active_path_resilience_tests
  test_active_path_resilience.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/UiServer.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/DirectoryWatcher.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/SnapshotPublisher.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/DegradedModeEnumerator.cpp
  ${CMAKE_SOURCE_DIR}/src/ui/src/EngineClient.cpp
  ${CMAKE_SOURCE_DIR}/src/ui/src/EngineDiscovery.cpp
)
target_include_directories(ffengine_active_path_resilience_tests PRIVATE
  ${CMAKE_SOURCE_DIR}/src/engine/src
  ${CMAKE_SOURCE_DIR}/src/ui/src
  ${CMAKE_SOURCE_DIR}/src/ui/include)
target_link_libraries(ffengine_active_path_resilience_tests PRIVATE ffprotocol ffipc ffsetup ffindexstore ffsearch shell32 psapi)
add_test(NAME ffengine_active_path_resilience_tests COMMAND ffengine_active_path_resilience_tests)

# zero-touch-autonomous-engineering: subtree-gating unit tests (closes
# settings-and-appearance 2.5). Compiles IndexPipeline.cpp directly so the
# engine's rule-honoring ingestion is testable without the GUI/service.
add_executable(ffengine_subtree_gating_tests
  test_subtree_gating.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/IndexPipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/VolumeIdentity.cpp
)
target_include_directories(ffengine_subtree_gating_tests PRIVATE ${CMAKE_SOURCE_DIR}/src/engine/src)
target_link_libraries(ffengine_subtree_gating_tests PRIVATE ffindexstore ffprotocol ffsearch Rpcrt4 Shell32 Ole32)
add_test(NAME ffengine_subtree_gating_tests COMMAND ffengine_subtree_gating_tests)

# memory-bounded-indexed-scale 6.x: deterministic seeded indexed-mode
# acceptance. Populates the real Store/IndexPipeline with synthetic
# MFT/USN-equivalent records and drives population, restart, navigation export,
# search (trigram + canonical + cold), aggregates, mutations, reconciliation,
# unavailable volumes, cancellation, and snapshot publish/parse round-trips.
add_executable(ffengine_seeded_indexed_mode_tests
  test_seeded_indexed_mode.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/IndexPipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/VolumeIdentity.cpp
)
target_include_directories(ffengine_seeded_indexed_mode_tests PRIVATE ${CMAKE_SOURCE_DIR}/src/engine/src)
target_link_libraries(ffengine_seeded_indexed_mode_tests PRIVATE ffindexstore ffprotocol ffsearch Rpcrt4 Shell32 Ole32)
add_test(NAME ffengine_seeded_indexed_mode_tests COMMAND ffengine_seeded_indexed_mode_tests)

# nonblocking-indexed-read-plane 2.x: deterministic reproduction and
# regression coverage for progress of ingestion, aggregates, and snapshots
# while an indexed search is held in a controlled phase.
add_executable(ffengine_index_pipeline_concurrency_tests
  test_index_pipeline_concurrency.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/IndexPipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/VolumeIdentity.cpp
)
target_include_directories(ffengine_index_pipeline_concurrency_tests PRIVATE ${CMAKE_SOURCE_DIR}/src/engine/src)
target_link_libraries(ffengine_index_pipeline_concurrency_tests PRIVATE ffindexstore ffprotocol ffsearch Rpcrt4 Shell32 Ole32)
add_test(NAME ffengine_index_pipeline_concurrency_tests COMMAND ffengine_index_pipeline_concurrency_tests)

# Informational only: explicit large-index scalability evidence, never a CTest
# wall-clock gate and never run by the normal test suite.
add_executable(ffengine_bench_large_index_scalability
  bench_large_index_scalability.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/IndexPipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/VolumeIdentity.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/SnapshotPublisher.cpp
)
target_include_directories(ffengine_bench_large_index_scalability PRIVATE ${CMAKE_SOURCE_DIR}/src/engine/src)
target_link_libraries(ffengine_bench_large_index_scalability PRIVATE ffindexstore ffprotocol ffsearch ffsetup psapi Rpcrt4 Shell32 Ole32)
# The memory report embeds ffsetup::kBuildIdentityAscii; a targeted build must
# refresh the generated identity first or the report could claim a stale tree.
add_dependencies(ffengine_bench_large_index_scalability fastfiles_build_identity)

# Same deterministic production ingestion path, but NO global new/delete
# probe and NO stage-timing define. Historical instrumented target is kept.
add_executable(ffengine_bench_ingestion_uninstrumented EXCLUDE_FROM_ALL
  bench_ingestion_uninstrumented.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/IndexPipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/VolumeIdentity.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/SnapshotPublisher.cpp)
target_include_directories(ffengine_bench_ingestion_uninstrumented PRIVATE ${CMAKE_SOURCE_DIR}/src/engine/src)
target_link_libraries(ffengine_bench_ingestion_uninstrumented PRIVATE ffindexstore ffprotocol ffsearch ffsetup psapi Rpcrt4 Shell32 Ole32)
add_dependencies(ffengine_bench_ingestion_uninstrumented fastfiles_build_identity)
target_link_options(ffengine_bench_ingestion_uninstrumented PRIVATE
  "/MAP:$<TARGET_FILE_DIR:ffengine_bench_ingestion_uninstrumented>/ffengine_bench_ingestion_uninstrumented.map")

# durable-cold-search-index-and-hybrid-residency 4.1 exact differential oracle:
# candidate-index results vs the readiness-gate-forced canonical stream,
# compared as exact ordered sequences (identity/ordering/caps/truncation).
# Informational/evidence tool, not a CTest gate (5M-scale runtime).
add_executable(ffengine_bench_identity_ordering_oracle
  bench_identity_ordering_oracle.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/IndexPipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/VolumeIdentity.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/SnapshotPublisher.cpp
)
target_include_directories(ffengine_bench_identity_ordering_oracle PRIVATE ${CMAKE_SOURCE_DIR}/src/engine/src)
target_link_libraries(ffengine_bench_identity_ordering_oracle PRIVATE ffindexstore ffprotocol ffsearch ffsetup sqlite3 psapi Rpcrt4 Shell32 Ole32)
add_dependencies(ffengine_bench_identity_ordering_oracle fastfiles_build_identity)
# Small comparator negative controls only; the large fixture run is never a
# default CTest workload.
add_test(NAME ffengine_identity_ordering_oracle_self_tests
  COMMAND ffengine_bench_identity_ordering_oracle --self-test)
set_tests_properties(ffengine_identity_ordering_oracle_self_tests PROPERTIES TIMEOUT 120)

# Diagnostic profile of the exact production ingestion fixture, with per-batch
# stage timing compiled out of every other target (including the engine).
add_executable(ffengine_bench_ingestion_profile EXCLUDE_FROM_ALL
  bench_ingestion_profile.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/IndexPipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/VolumeIdentity.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/SnapshotPublisher.cpp
)
target_compile_definitions(ffengine_bench_ingestion_profile PRIVATE FF_INGESTION_PROFILE=1)
target_include_directories(ffengine_bench_ingestion_profile PRIVATE ${CMAKE_SOURCE_DIR}/src/engine/src)
target_link_libraries(ffengine_bench_ingestion_profile PRIVATE ffindexstore ffprotocol ffsearch ffsetup psapi Rpcrt4 Shell32 Ole32)
add_dependencies(ffengine_bench_ingestion_profile fastfiles_build_identity)

# Informational only: compares bounded secondary filename-index candidates
# against the canonical matcher. It is intentionally not registered with
# CTest because its scales are selected for engineering evidence, not a
# wall-clock gate.
add_executable(ffengine_bench_secondary_filename_index EXCLUDE_FROM_ALL
  bench_secondary_filename_index.cpp
)
target_link_libraries(ffengine_bench_secondary_filename_index PRIVATE ffsearch sqlite3 psapi)

# overnight-truth-audit-and-measured-performance task 4.3: informational only.
# Measures the user-visible first-generation delivery path (bounded indexed
# directory export -> UiServer publication -> real pipe -> client snapshot
# parse) that the existing benches do not cover. Intentionally not registered
# with CTest: a wall-clock gate on a pipe/UI snapshot publication would be a
# flake factory.
add_executable(ffengine_bench_first_generation_publish EXCLUDE_FROM_ALL
  bench_first_generation_publish.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/IndexPipeline.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/VolumeIdentity.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/SnapshotPublisher.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/UiServer.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/DirectoryWatcher.cpp
  ${CMAKE_SOURCE_DIR}/src/engine/src/DegradedModeEnumerator.cpp
)
target_include_directories(ffengine_bench_first_generation_publish PRIVATE ${CMAKE_SOURCE_DIR}/src/engine/src)
target_link_libraries(ffengine_bench_first_generation_publish PRIVATE ffindexstore ffprotocol ffsearch ffsetup ffipc psapi Rpcrt4 Shell32 Ole32)

# performance-closure-and-multisurface-acceleration 5.1: benchmark-only
# allocation-isolation arm (design.md D5). Wall-clock bench, deliberately NOT
# registered with CTest, and it links only the production protocol serializer
# so the treatment arms can prove byte-identical payloads without touching any
# production source or the wire format.
add_executable(ffengine_bench_allocation_isolation EXCLUDE_FROM_ALL
  bench_allocation_isolation.cpp)
target_link_libraries(ffengine_bench_allocation_isolation PRIVATE ffprotocol)

set_tests_properties(ffengine_legacy_scan_failure_binding_tests PROPERTIES TIMEOUT 180)
set_tests_properties(ffengine_index_pipeline_tests ffengine_volume_session_manager_tests ffengine_degraded_special_files_tests ffengine_directory_watcher_tests ffengine_idle_manager_tests ffengine_ui_server_lifecycle_tests ffengine_snapshot_publisher_tests ffengine_subtree_gating_tests ffengine_client_handshake_tests ffengine_active_path_resilience_tests ffengine_seeded_indexed_mode_tests ffengine_index_pipeline_concurrency_tests ffengine_pooled_snapshot_lifetime_tests PROPERTIES TIMEOUT 120)
if(CMAKE_CXX_FLAGS MATCHES "fsanitize[=:]address")
  set_tests_properties(ffengine_index_pipeline_tests PROPERTIES TIMEOUT 180)
endif()
set_tests_properties(ffengine_authenticode_verification_tests PROPERTIES TIMEOUT 600)
set_tests_properties(ffengine_client_handshake_tests ffengine_active_path_resilience_tests
  PROPERTIES RESOURCE_LOCK "fastfiles_ui_ctrl_pipe")
set_tests_properties(ffengine_volume_session_manager_tests
  PROPERTIES RESOURCE_LOCK "fastfiles_svc_ctrl_pipe")

# durable-cold-search-index-and-hybrid-residency 1.2: Alternative-A prototype
# probe (FTS5 candidate generation), bench-only and never registered with
# CTest. It compiles its OWN copy of the vendored SQLite amalgamation WITH
# SQLITE_ENABLE_FTS5 (the production sqlite3 target deliberately does not
# enable FTS5) and keeps the vendored /W0 warning posture for that source.
add_executable(ffengine_bench_fts5_candidate_probe EXCLUDE_FROM_ALL
  bench_fts5_candidate_probe.cpp
  ${CMAKE_SOURCE_DIR}/third_party/sqlite/sqlite3.c
)
target_include_directories(ffengine_bench_fts5_candidate_probe PRIVATE ${CMAKE_SOURCE_DIR}/third_party/sqlite)
target_compile_definitions(ffengine_bench_fts5_candidate_probe PRIVATE
  SQLITE_THREADSAFE=1
  SQLITE_DEFAULT_WAL_SYNCHRONOUS=1
  SQLITE_OMIT_DEPRECATED
  SQLITE_OMIT_LOAD_EXTENSION
  SQLITE_ENABLE_FTS5
)
target_link_libraries(ffengine_bench_fts5_candidate_probe PRIVATE psapi)
if(MSVC)
  target_compile_options(ffengine_bench_fts5_candidate_probe PRIVATE /wd4100 /wd4267)
  set_source_files_properties(${CMAKE_SOURCE_DIR}/third_party/sqlite/sqlite3.c PROPERTIES COMPILE_FLAGS "/W0 /analyze-")
endif()
