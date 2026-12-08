add_library(ffsetup STATIC
  src/SecurityDescriptors.cpp
  src/ServiceRegistration.cpp
  src/GroupSetup.cpp
  src/InstallDirAcl.cpp
  src/PeerImageMatch.cpp
  src/ScheduledTaskRegistration.cpp
  src/AuthenticodeVerification.cpp
  src/PackageTrust.cpp
  src/HardenedDirectory.cpp
)

set(FF_SETUP_PUBLIC_HEADERS
  include/ffsetup/AuthenticodeVerification.h
  include/ffsetup/GroupSetup.h
  include/ffsetup/HardenedDirectory.h
  include/ffsetup/Identifiers.h
  include/ffsetup/InstallDirAcl.h
  include/ffsetup/PackageTrust.h
  include/ffsetup/PeerImageMatch.h
  include/ffsetup/PinnedSignatures.h
  include/ffsetup/ScheduledTaskRegistration.h
  include/ffsetup/SecurityDescriptors.h
  include/ffsetup/ServiceRegistration.h
  include/ffsetup/ServiceStopPolicy.h
  include/ffsetup/SetupResult.h
)
target_sources(ffsetup PRIVATE ${FF_SETUP_PUBLIC_HEADERS})
source_group("Public API" FILES ${FF_SETUP_PUBLIC_HEADERS})
source_group("Implementation" FILES
  src/SecurityDescriptors.cpp src/ServiceRegistration.cpp src/GroupSetup.cpp
  src/InstallDirAcl.cpp src/PeerImageMatch.cpp src/ScheduledTaskRegistration.cpp
  src/AuthenticodeVerification.cpp src/PackageTrust.cpp
  src/HardenedDirectory.cpp)

target_include_directories(ffsetup PUBLIC
  "${FASTFILES_GENERATED_INCLUDE_DIR}"
  include
)
target_compile_features(ffsetup PUBLIC cxx_std_20)

target_link_libraries(ffsetup PUBLIC
  advapi32
  netapi32
  ole32
  oleaut32
  wintrust
  crypt32
  bcrypt
  version
  taskschd
  comsuppw
)

# Diagnostic-only escape hatch for the pinned Authenticode checks
# (AuthenticodeVerification.cpp). Never enabled in a shipped configuration:
# Release and any distribution candidate must keep the fail-closed path
# compiled in, so the option is rejected outside Debug/analyze builds.
option(FASTFILES_DIAGNOSTIC_ALLOW_UNSIGNED
  "Allow unsigned binaries in diagnostic-only builds (mutual authentication checks pass unconditionally)" OFF)

if(FASTFILES_DIAGNOSTIC_ALLOW_UNSIGNED)
  if(NOT CMAKE_BUILD_TYPE STREQUAL "Debug" OR FASTFILES_RELEASE_TEST_BUILD)
    message(FATAL_ERROR
      "FASTFILES_DIAGNOSTIC_ALLOW_UNSIGNED may only be enabled in an explicitly "
      "Debug diagnostic build; shipped and optimized release-test builds must "
      "compile the fail-closed Authenticode path.")
  endif()
  target_compile_definitions(ffsetup PRIVATE FASTFILES_DIAGNOSTIC_ALLOW_UNSIGNED)
endif()
