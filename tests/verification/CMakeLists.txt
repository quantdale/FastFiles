# runtime-certification-and-verifier-convergence 8.1: verifier result and
# worker-boundary fixtures are plain PowerShell tests and use a temp fixture
# root; they never consume ignored verify/runs artifacts.
include("${PROJECT_SOURCE_DIR}/cmake/FastFilesPowerShell.cmake")
ff_resolve_powershell(FF_PWSH_EXECUTABLE)
if(FF_PWSH_EXECUTABLE)
  add_test(
    NAME ffverify_result_composition_ps_tests
    COMMAND "${FF_PWSH_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass -File
            "${PROJECT_SOURCE_DIR}/verify/core/tests/Test-ResultComposition.ps1"
  )
  set_tests_properties(ffverify_result_composition_ps_tests PROPERTIES TIMEOUT 240 PROCESSORS 2 SKIP_RETURN_CODE 77)
  add_test(
    NAME ffverify_uia_selection_ps_tests
    COMMAND "${FF_PWSH_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass -File
            "${PROJECT_SOURCE_DIR}/verify/core/tests/Test-UiaScenarioSelection.ps1"
  )
  set_tests_properties(ffverify_uia_selection_ps_tests PROPERTIES TIMEOUT 30)
  add_test(
    NAME ffverify_process_reaper_ps_tests
    COMMAND "${FF_PWSH_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass -File
            "${PROJECT_SOURCE_DIR}/verify/core/tests/Test-ProcessReaper.ps1"
  )
  set_tests_properties(ffverify_process_reaper_ps_tests PROPERTIES TIMEOUT 60)
  # Non-destructive actual-image/start capture qualification; the child exits
  # naturally and no process reaper or termination operation is called.
  add_test(
    NAME ffverify_process_identity_fixture_ps_tests
    COMMAND "${FF_PWSH_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass -File
            "${PROJECT_SOURCE_DIR}/verify/core/tests/Test-ProcessIdentityFixture.ps1"
  )
  set_tests_properties(ffverify_process_identity_fixture_ps_tests PROPERTIES TIMEOUT 30)
  # Real desktop E2E remains an explicit dev.ps1 action; this headless
  # contract test keeps its marker and bounded-wait helpers covered by CTest.
  add_test(
    NAME ffe2e_harness_ps_tests
    COMMAND "${FF_PWSH_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass -File
            "${PROJECT_SOURCE_DIR}/tests/e2e/Test-E2EHarness.ps1"
  )
  set_tests_properties(ffe2e_harness_ps_tests PROPERTIES TIMEOUT 120)
  # Source-to-binary provenance gate: stale/mixed/missing/malformed identities
  # and dirty-tree exact-mode must fail closed with PROVENANCE_MISMATCH.
  add_test(
    NAME ffverify_provenance_ps_tests
    COMMAND "${FF_PWSH_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass -File
            "${PROJECT_SOURCE_DIR}/verify/core/tests/Test-Provenance.ps1"
  )
  set_tests_properties(ffverify_provenance_ps_tests PROPERTIES TIMEOUT 120)
  # qualify-external-build-executable-equivalence 2.3: owned Git fixtures
  # exercise the real guard, including fail-closed generated-input controls.
  add_test(
    NAME ffverify_executable_equivalence_ps_tests
    COMMAND "${FF_PWSH_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass -File
            "${PROJECT_SOURCE_DIR}/verify/qualification/Test-ExecutableTreeEquivalenceFixtures.ps1"
  )
  set_tests_properties(ffverify_executable_equivalence_ps_tests PROPERTIES TIMEOUT 180)
  # hardening-campaign Phase 4: the foreground-skip converter must require
  # proven foreign ownership or a blocked input point; missing evidence is a
  # real failure, never an environment skip.
  add_test(
    NAME ffverify_foreground_skip_ps_tests
    COMMAND "${FF_PWSH_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass -File
            "${PROJECT_SOURCE_DIR}/verify/core/tests/Test-ForegroundSkipConversion.ps1"
  )
  set_tests_properties(ffverify_foreground_skip_ps_tests PROPERTIES TIMEOUT 60)
  # hardening-campaign Phase 8: workflow<->local-parity drift contract; a
  # ci.yml job change fails this test until the orchestrator manifest and
  # hosted refs are updated together.
  add_test(
    NAME ffverify_parity_contract_ps_tests
    COMMAND "${FF_PWSH_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass -File
            "${PROJECT_SOURCE_DIR}/verify/core/tests/Test-CiParityContract.ps1"
  )
  set_tests_properties(ffverify_parity_contract_ps_tests PROPERTIES TIMEOUT 60)
  # residual-defect-closure-and-certification-completion 2.4: real child
  # process classification with controlled npm/npx fixtures; no network.
  add_test(
    NAME ffverify_openspec_child_ps_tests
    COMMAND "${FF_PWSH_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass -File
            "${PROJECT_SOURCE_DIR}/verify/core/tests/Test-OpenSpecStrictClassification.ps1"
  )
  set_tests_properties(ffverify_openspec_child_ps_tests PROPERTIES TIMEOUT 60)
  # residual-defect-closure-and-certification-completion 3.2: visual catalog
  # scenario registry/completeness contract; no app launch or run-tree input.
  add_test(
    NAME ffverify_visual_catalog_coverage_ps_tests
    COMMAND "${FF_PWSH_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass -File
            "${PROJECT_SOURCE_DIR}/verify/core/tests/Test-VisualCatalogCoverage.ps1"
  )
  set_tests_properties(ffverify_visual_catalog_coverage_ps_tests PROPERTIES TIMEOUT 60)
  # hardening-campaign Phase 5: clean-host/install/service certification
  # harness (HostContamination.psm1 + InstallCertificationPlan.psm1) --
  # detector state transitions and the section-11 skeleton vocabulary guard,
  # fixture-driven through injectable probes; never touches real service,
  # group, registry, or filesystem markers.
  add_test(
    NAME ffverify_clean_host_harness_ps_tests
    COMMAND "${FF_PWSH_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass -File
            "${PROJECT_SOURCE_DIR}/verify/core/tests/Test-CleanHostHarness.ps1"
  )
  set_tests_properties(ffverify_clean_host_harness_ps_tests PROPERTIES TIMEOUT 60)
  # hardening-campaign Phase 6: DPI/display/accessibility certification
  # MATRIX harness (HostDisplayCapabilities.psm1 + Invoke-DisplayMatrix.ps1):
  # injectable detection fixtures and requested-vs-executed evidence shape;
  # launches nothing, mutates no host setting, reads no run artifacts.
  add_test(
    NAME ffverify_display_matrix_harness_ps_tests
    COMMAND "${FF_PWSH_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass -File
            "${PROJECT_SOURCE_DIR}/verify/core/tests/Test-DisplayMatrixHarness.ps1"
  )
  set_tests_properties(ffverify_display_matrix_harness_ps_tests PROPERTIES TIMEOUT 60)
  # converge-distribution-crt-asan-and-release-qualification 3.1/3.3:
  # fail-closed privileged-release rollup + journal-open matcher contract
  # and non-mutating certification test suites.
  add_test(
    NAME ffverify_privileged_release_rollup_ps_tests
    COMMAND "${FF_PWSH_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass -File
            "${PROJECT_SOURCE_DIR}/verify/release/tests/Test-PrivilegedReleaseRollup.ps1"
            -RepoRoot "${PROJECT_SOURCE_DIR}"
  )
  set_tests_properties(ffverify_privileged_release_rollup_ps_tests PROPERTIES TIMEOUT 60)
  add_test(
    NAME ffverify_certification_contracts_ps_tests
    COMMAND "${FF_PWSH_EXECUTABLE}" -NoProfile -ExecutionPolicy Bypass -File
            "${PROJECT_SOURCE_DIR}/verify/certification/tests/run-all-tests.ps1"
            -RepoRoot "${PROJECT_SOURCE_DIR}" -HeadlessOnly
  )
  set_tests_properties(ffverify_certification_contracts_ps_tests PROPERTIES TIMEOUT 240 PROCESSORS 2)
endif()
