add_executable(FastFilesEngine WIN32
  src/Main.cpp
  src/FastFilesEngine.rc
  src/BackgroundVolumeCrawler.cpp
  src/PrivilegedConnection.cpp
  src/DegradedModeEnumerator.cpp
  src/DirectoryWatcher.cpp
  src/SnapshotPublisher.cpp
  src/UiServer.cpp
  src/IdleManager.cpp
  src/IndexPipeline.cpp
  src/VolumeIdentity.cpp
  src/VolumeSessionManager.cpp
)

set(FF_ENGINE_PRIVATE_HEADERS
  src/BackgroundVolumeCrawler.h
  src/DegradedModeEnumerator.h
  src/DirectoryWatcher.h
  src/IdleManager.h
  src/IndexPipeline.h
  src/PrivilegedConnection.h
  src/SnapshotPublisher.h
  src/UiServer.h
  src/VolumeIdentity.h
  src/VolumeSessionManager.h
)
target_sources(FastFilesEngine PRIVATE ${FF_ENGINE_PRIVATE_HEADERS})
source_group("Engine/Implementation" FILES
  src/Main.cpp src/BackgroundVolumeCrawler.cpp src/PrivilegedConnection.cpp
  src/DegradedModeEnumerator.cpp src/DirectoryWatcher.cpp
  src/SnapshotPublisher.cpp src/UiServer.cpp src/IdleManager.cpp
  src/IndexPipeline.cpp src/VolumeIdentity.cpp src/VolumeSessionManager.cpp)
source_group("Engine/Private Headers" FILES ${FF_ENGINE_PRIVATE_HEADERS})
set_target_properties(FastFilesEngine PROPERTIES FOLDER "App/Engine")

# WIN32 subsystem prevents console flash on logon/launch while retaining wmain().
# /MANIFEST:NO prevents a duplicate linker-generated RT_MANIFEST alongside FastFilesEngine.rc.
target_link_options(FastFilesEngine PRIVATE "/ENTRY:wmainCRTStartup" "/MANIFEST:NO")

fastfiles_add_version_resource(FastFilesEngine "FastFilesEngine.exe" "FastFiles index engine")

target_link_libraries(FastFilesEngine PRIVATE ffprotocol ffipc ffsetup ffindexstore ffsearch Advapi32 Rpcrt4 Shell32 Ole32)
