# FastFiles two-tier automated test suite:
#   - Tier 1 (CTest label "tier1", build target "ff_tier1_tests"):
#     Fast, purely in-memory inner-loop suites targeting <5s warm execution.
#     Zero disk I/O, zero named pipes, zero sleeps, zero elevation.
#   - Tier 2 (CTest label "tier2", build target "ff_tier2_tests"):
#     Strictly isolated milestone smoke checks covering real OS boundaries
#     (on-disk SQLite WAL + StoreReadSession, Win32 named pipes, kernel
#     memory-mapped snapshots, and end-to-end UiServer degraded browsing).

function(fastfiles_add_tier1_test target_name source_file)
  add_executable(${target_name} ${source_file})
  target_include_directories(${target_name} PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/common")
  target_compile_features(${target_name} PRIVATE cxx_std_20)
  set_target_properties(${target_name} PROPERTIES FOLDER "Tests/Tier1")
  add_test(NAME ${target_name} COMMAND ${target_name})
  set_tests_properties(${target_name} PROPERTIES LABELS "tier1" TIMEOUT 30)
endfunction()

# --- Tier 1: Fast Inner-Loop Suites ------------------------------------------

fastfiles_add_tier1_test(ff_test_protocol tier1/ProtocolTests.cpp)
target_link_libraries(ff_test_protocol PRIVATE ffprotocol)

fastfiles_add_tier1_test(ff_test_ntfs_parsers tier1/NtfsParserTests.cpp)
target_link_libraries(ff_test_ntfs_parsers PRIVATE ffmftparser ffusnparser ffprotocol)

fastfiles_add_tier1_test(ff_test_indexstore tier1/IndexStoreTests.cpp)
target_link_libraries(ff_test_indexstore PRIVATE ffindexstore)

fastfiles_add_tier1_test(ff_test_search tier1/SearchTests.cpp)
target_link_libraries(ff_test_search PRIVATE ffsearch ffprotocol)

fastfiles_add_tier1_test(ff_test_security_lifecycle tier1/SecurityLifecycleTests.cpp)
target_sources(ff_test_security_lifecycle PRIVATE
  "${CMAKE_SOURCE_DIR}/src/indexsvc/src/ConnectionRegistry.cpp"
)
target_include_directories(ff_test_security_lifecycle PRIVATE
  "${CMAKE_SOURCE_DIR}/src/indexsvc/src"
  "${CMAKE_SOURCE_DIR}/src/installer/include"
)
target_link_libraries(ff_test_security_lifecycle PRIVATE ffsetup ffprotocol)

fastfiles_add_tier1_test(ff_test_ui_seams tier1/UiSeamsTests.cpp)
target_include_directories(ff_test_ui_seams PRIVATE "${CMAKE_SOURCE_DIR}/src/ui/include")
target_link_libraries(ff_test_ui_seams PRIVATE ffsearch ffprotocol)

add_custom_target(ff_tier1_tests
  DEPENDS
    ff_test_protocol
    ff_test_ntfs_parsers
    ff_test_indexstore
    ff_test_search
    ff_test_security_lifecycle
    ff_test_ui_seams
)
set_target_properties(ff_tier1_tests PROPERTIES FOLDER "Tests/Tier1")

# --- Tier 2: Milestone Smoke Suite (Excluded from Default Tier 1 Loop) -------

add_executable(ff_test_smoke
  tier2/MilestoneSmokeTests.cpp
  "${CMAKE_SOURCE_DIR}/src/engine/src/IndexPipeline.cpp"
  "${CMAKE_SOURCE_DIR}/src/engine/src/VolumeIdentity.cpp"
  "${CMAKE_SOURCE_DIR}/src/engine/src/SnapshotPublisher.cpp"
  "${CMAKE_SOURCE_DIR}/src/engine/src/DegradedModeEnumerator.cpp"
  "${CMAKE_SOURCE_DIR}/src/engine/src/DirectoryWatcher.cpp"
  "${CMAKE_SOURCE_DIR}/src/engine/src/UiServer.cpp"
)
target_include_directories(ff_test_smoke PRIVATE
  "${CMAKE_CURRENT_SOURCE_DIR}/common"
  "${CMAKE_SOURCE_DIR}/src/engine/src"
)
target_compile_features(ff_test_smoke PRIVATE cxx_std_20)
target_link_libraries(ff_test_smoke PRIVATE
  ffprotocol
  ffipc
  ffsetup
  ffindexstore
  ffsearch
  Advapi32
  Rpcrt4
  Ole32
)
set_target_properties(ff_test_smoke PROPERTIES FOLDER "Tests/Tier2")

foreach(smoke_case IN ITEMS
  smoke_sqlite_wal_pipeline
  smoke_ipc_named_pipe
  smoke_snapshot_section
  smoke_uiserver_degraded_e2e
)
  add_test(NAME ${smoke_case} COMMAND ff_test_smoke --suite=${smoke_case})
  set_tests_properties(${smoke_case} PROPERTIES LABELS "tier2" TIMEOUT 60)
endforeach()

add_custom_target(ff_tier2_tests DEPENDS ff_test_smoke)
set_target_properties(ff_tier2_tests PROPERTIES FOLDER "Tests/Tier2")
