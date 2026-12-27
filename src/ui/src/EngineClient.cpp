#include "EngineClient.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <iterator>
#include <limits>
#include <thread>

#include "EngineDiscovery.h"
#include "ffipc/PipeFraming.h"
#include "ffprotocol/Diagnostics.h"
#include "ffsetup/Identifiers.h"

namespace ffui {

namespace {
using ffprotocol::UiMessageType;
constexpr std::chrono::milliseconds kReconnectDelay{2000};
constexpr std::chrono::milliseconds kHandshakeTimeout{5000};
constexpr std::chrono::milliseconds kPipeWriteTimeout{5000};
// recovery-degraded-browsing D2: at most this many connect attempts per
// cycle (~10 s at the 2 s cadence) before the explicit Unavailable state.
constexpr int kMaxConnectAttempts = 5;

std::wstring GenerationSectionName(const std::wstring& prefix, uint64_t generation) {
    return prefix + L"." + std::to_wstring(generation);
}

uint32_t LoadSharedU32(const uint32_t* value) {
    // The UI deliberately maps the section with FILE_MAP_READ.  An
    // InterlockedCompareExchange-based load is not read-only: when the
    // comparand matches it performs a store and faults on this mapping.
    // Snapshot fields are naturally aligned and the process is 64-bit, so an
    // acquire barrier followed by a volatile load gives the required
    // cross-process publication ordering without mutating shared memory.
    MemoryBarrier();
    return *reinterpret_cast<const volatile uint32_t*>(value);
}

uint64_t LoadSharedU64(const uint64_t* value) {
    MemoryBarrier();
    return *reinterpret_cast<const volatile uint64_t*>(value);
}

bool IsSnapshotGenerationUsable(const uint8_t* view, uint64_t expectedGeneration) {
    if (view == nullptr) return false;
    const auto* header = reinterpret_cast<const ffprotocol::SnapshotSharedHeader*>(view);
    if (!ffprotocol::IsSnapshotFormatCompatible(LoadSharedU32(&header->formatVersion))) {
        return false;
    }
    if (LoadSharedU64(&header->generation) != expectedGeneration || expectedGeneration == 0) {
        return false;
    }
    const uint64_t payloadSize = LoadSharedU64(&header->payloadSizeBytes);
    if (payloadSize > ffprotocol::kSnapshotMaximumPayloadBytes
        || payloadSize > static_cast<uint64_t>(std::numeric_limits<size_t>::max() - sizeof(*header))) {
        return false;
    }

    MEMORY_BASIC_INFORMATION memoryInfo{};
    if (VirtualQuery(view, &memoryInfo, sizeof(memoryInfo)) != sizeof(memoryInfo)) {
        return false;
    }
    const uint64_t requiredBytes = sizeof(*header) + payloadSize;
    return requiredBytes <= static_cast<uint64_t>(memoryInfo.RegionSize);
}

bool WaitForNamedPipe(const std::wstring& pipeName, const std::atomic<bool>& running,
                      DWORD timeoutMilliseconds) {
    const ULONGLONG deadline = GetTickCount64() + timeoutMilliseconds;
    while (running.load()) {
        if (WaitNamedPipeW(pipeName.c_str(), 200)) {
            return true;
        }
        if (GetTickCount64() >= deadline) {
            return false;
        }
        Sleep(50);
    }
    return false;
}

#if defined(FASTFILES_RELEASE_TEST_BUILD) || (defined(_DEBUG) && !defined(NDEBUG))
std::wstring NormalizeLexicalPath(const std::wstring& path) {
    wchar_t full[MAX_PATH * 4]{};
    const DWORD len = GetFullPathNameW(path.c_str(), static_cast<DWORD>(std::size(full)), full, nullptr);
    if (len == 0 || len >= std::size(full)) {
        return path;
    }
    std::wstring result(full, len);
    while (result.size() > 3 && (result.back() == L'\\' || result.back() == L'/')) {
        result.pop_back();
    }
    return result;
}

bool IsLocalUiOrSiblingCandidate(const std::wstring& uiExePath, const std::wstring& candidatePath) {
    const size_t lastSlash = uiExePath.find_last_of(L"\\/");
    if (lastSlash == std::wstring::npos) {
        return false;
    }
    const std::wstring uiDir = uiExePath.substr(0, lastSlash);
    const std::wstring sameDir = NormalizeLexicalPath(uiDir + L"\\" + ffsetup::kEngineExeName);
    const std::wstring siblingDir = NormalizeLexicalPath(uiDir + L"\\..\\engine\\" + ffsetup::kEngineExeName);
    const std::wstring normalizedCandidate = NormalizeLexicalPath(candidatePath);
    if (_wcsicmp(normalizedCandidate.c_str(), sameDir.c_str()) == 0 ||
        _wcsicmp(normalizedCandidate.c_str(), siblingDir.c_str()) == 0) {
        return true;
    }
    const size_t configSlash = uiDir.find_last_of(L"\\/");
    if (configSlash != std::wstring::npos && configSlash + 1 < uiDir.size()) {
        const std::wstring configName = uiDir.substr(configSlash + 1);
        if (configName != L"." && configName != L"..") {
            const std::wstring multiConfigSibling = NormalizeLexicalPath(
                uiDir + L"\\..\\..\\engine\\" + configName + L"\\" + ffsetup::kEngineExeName);
            if (_wcsicmp(normalizedCandidate.c_str(), multiConfigSibling.c_str()) == 0) {
                return true;
            }
        }
    }
    return false;
}
#endif

constexpr size_t kLocalFallbackEnumBufferSize = 64 * 1024;

struct alignas(FILE_FULL_DIR_INFO) AlignedLocalFallbackDirBuffer {
    uint8_t bytes[kLocalFallbackEnumBufferSize];
};

bool IsLocalFallbackDirInfoError(DWORD error) noexcept {
    return error == ERROR_INVALID_PARAMETER ||
           error == ERROR_NOT_SUPPORTED ||
           error == ERROR_INVALID_FUNCTION;
}

std::wstring ExtendedLocalFallbackPath(const std::wstring& path) {
    std::wstring normalized = path;
    std::replace(normalized.begin(), normalized.end(), L'/', L'\\');
    if (normalized.starts_with(L"\\\\?\\") || normalized.starts_with(L"\\\\.\\")) {
        return normalized;
    }
    if (normalized.starts_with(L"\\\\")) {
        return L"\\\\?\\UNC\\" + normalized.substr(2);
    }
    if (normalized.size() >= 2 && normalized[1] == L':') {
        if (normalized.size() == 2) {
            normalized.push_back(L'\\');
        }
        return L"\\\\?\\" + normalized;
    }
    return normalized;
}

ffprotocol::DirectoryEnumerationStatus ClassifyLocalFallbackError(DWORD error) noexcept {
    switch (error) {
        case ERROR_ACCESS_DENIED:
        case ERROR_PRIVILEGE_NOT_HELD:
            return ffprotocol::DirectoryEnumerationStatus::AccessDenied;
        case ERROR_FILE_NOT_FOUND:
        case ERROR_PATH_NOT_FOUND:
        case ERROR_INVALID_NAME:
        case ERROR_BAD_NETPATH:
        case ERROR_BAD_NET_NAME:
        case ERROR_DEVICE_NOT_CONNECTED:
            return ffprotocol::DirectoryEnumerationStatus::NotFound;
        default:
            return ffprotocol::DirectoryEnumerationStatus::IoError;
    }
}

ffprotocol::SnapshotDirectory EnumerateLocalFallbackWithFindFirst(const std::wstring& entryPrefix) {
    ffprotocol::SnapshotDirectory directory;
    std::wstring searchPath = entryPrefix;
    searchPath += L'*';

    WIN32_FIND_DATAW findData{};
    HANDLE handle = FindFirstFileExW(
        searchPath.c_str(), FindExInfoBasic, &findData, FindExSearchNameMatch, nullptr,
        FIND_FIRST_EX_LARGE_FETCH);
    if (handle == INVALID_HANDLE_VALUE) {
        directory.status = ClassifyLocalFallbackError(GetLastError());
        return directory;
    }

    do {
        const std::wstring name(findData.cFileName);
        if (name == L"." || name == L"..") {
            continue;
        }
        ffprotocol::SnapshotDirectoryEntry entry;
        entry.name = name;
        entry.isDirectory = (findData.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        entry.sizeBytes = entry.isDirectory
            ? 0
            : ((static_cast<uint64_t>(findData.nFileSizeHigh) << 32) | findData.nFileSizeLow);
        entry.allocatedSizeBytes = 0;
        entry.allocatedSizeKnown = false;
        entry.attributes = findData.dwFileAttributes;
        ULARGE_INTEGER created{}, modified{};
        created.LowPart = findData.ftCreationTime.dwLowDateTime;
        created.HighPart = findData.ftCreationTime.dwHighDateTime;
        modified.LowPart = findData.ftLastWriteTime.dwLowDateTime;
        modified.HighPart = findData.ftLastWriteTime.dwHighDateTime;
        entry.creationTime = created.QuadPart;
        entry.lastModifiedTime = modified.QuadPart;
        directory.entries.push_back(std::move(entry));
    } while (FindNextFileW(handle, &findData));

    const DWORD finalError = GetLastError();
    FindClose(handle);
    if (finalError == ERROR_NO_MORE_FILES) {
        directory.status = ffprotocol::DirectoryEnumerationStatus::Success;
    } else {
        directory.entries.clear();
        directory.status = ClassifyLocalFallbackError(finalError);
    }
    return directory;
}
}

EngineClient::OwnedPipe::~OwnedPipe() {
    if (handle != INVALID_HANDLE_VALUE && handle != nullptr) {
        CloseHandle(handle);
    }
}

EngineClient::~EngineClient() {
    Stop();
}

void EngineClient::LaunchEngineIfNotRunning(const std::wstring& pipeName) {
    if (!running_.load(std::memory_order_acquire)) {
        return;
    }
    if (WaitNamedPipeW(pipeName.c_str(), 0)) {
        return; // already reachable
    }
    // ERROR_PIPE_BUSY means the engine's pipe exists but every instance is
    // momentarily occupied -- the engine IS running. Treating that as
    // "not running" launched a duplicate engine (benign only because the
    // duplicate loses FILE_FLAG_FIRST_PIPE_INSTANCE and exits).
    if (GetLastError() == ERROR_PIPE_BUSY) {
        return;
    }

    wchar_t ownPath[MAX_PATH * 4];
    const DWORD length = GetModuleFileNameW(nullptr, ownPath, static_cast<DWORD>(std::size(ownPath)));
    if (length == 0 || !running_.load(std::memory_order_acquire)) {
        return;
    }
    const std::wstring uiExecutablePath(ownPath, length);

    // recovery-degraded-browsing D1: deterministic candidate order (same
    // dir, dev sibling, install dir); only validated regular files are
    // launched, and every failure is logged to the diagnostics log.
    //
    // In pinned Release builds (non-debug, non-release-test), if the local
    // privileged service and its peer engine are staged under
    // %ProgramFiles%\FastFiles, prefer that engine first so the daily-driver
    // UI launches the ProgramFiles-staged binary that satisfies
    // FastFilesIndexSvc's canonical-directory mutual authentication check.
    std::vector<std::wstring> candidates = EngineDiscoveryCandidates(uiExecutablePath);
#if !defined(_DEBUG) && !defined(FASTFILES_RELEASE_TEST_BUILD)
    {
        wchar_t programFiles[MAX_PATH * 4]{};
        const DWORD programFilesLen =
            GetEnvironmentVariableW(L"ProgramFiles", programFiles, static_cast<DWORD>(std::size(programFiles)));
        if (programFilesLen > 0 && programFilesLen < std::size(programFiles)) {
            const std::wstring installDir = std::wstring(programFiles, programFilesLen) + L"\\FastFiles";
            const std::wstring servicePath = installDir + L"\\" + ffsetup::kIndexSvcExeName;
            const std::wstring installedEnginePath = installDir + L"\\" + ffsetup::kEngineExeName;
            if (IsValidEngineExecutable(servicePath) && IsValidEngineExecutable(installedEnginePath)) {
                std::vector<std::wstring> prioritized;
                prioritized.reserve(candidates.size() + 1);
                prioritized.push_back(installedEnginePath);
                for (auto& candidate : candidates) {
                    if (_wcsicmp(candidate.c_str(), installedEnginePath.c_str()) != 0) {
                        prioritized.push_back(std::move(candidate));
                    }
                }
                candidates = std::move(prioritized);
            }
        }
    }
#endif

    bool launched = false;
    DWORD lastError = ERROR_FILE_NOT_FOUND;
    for (const std::wstring& candidate : candidates) {
        if (!running_.load(std::memory_order_acquire)) {
            return;
        }
        struct ScopedHandle {
            HANDLE value = INVALID_HANDLE_VALUE;
            ~ScopedHandle() {
                if (value != INVALID_HANDLE_VALUE && value != nullptr) {
                    CloseHandle(value);
                }
            }
            void Reset() noexcept {
                if (value != INVALID_HANDLE_VALUE && value != nullptr) {
                    CloseHandle(value);
                }
                value = INVALID_HANDLE_VALUE;
            }
        } lockedBinaryHandle;

        void* rawLockedHandle = INVALID_HANDLE_VALUE;
        const EngineExecutableValidation validation = ValidateAndLockEngineExecutable(candidate, &rawLockedHandle);
        lockedBinaryHandle.value = static_cast<HANDLE>(rawLockedHandle);
        if (!running_.load(std::memory_order_acquire)) {
            return;
        }

        bool permitted = validation.Accepted();
        bool localDevOverride = false;
#if defined(FASTFILES_RELEASE_TEST_BUILD) || (defined(_DEBUG) && !defined(NDEBUG))
        if (!permitted &&
            (validation.status == EngineExecutableValidationStatus::Unsigned ||
             validation.status == EngineExecutableValidationStatus::PinsUnconfigured) &&
            IsLocalUiOrSiblingCandidate(uiExecutablePath, candidate)) {
            permitted = true;
            localDevOverride = true;
        }
#endif

        if (!permitted) {
            if (validation.status != EngineExecutableValidationStatus::NotRegularFile) {
                ffprotocol::DiagnosticEvent rejection{};
                rejection.category = ffprotocol::DiagnosticCategory::VolumeStateTransition;
                rejection.code = ffprotocol::DiagnosticCode::FFDIAG_ENGINE_SIGNATURE_REJECTED;
                rejection.path = candidate;
                rejection.state = EngineExecutableValidationStatusName(validation.status);
                rejection.errorCode = ERROR_INVALID_DATA;
                if (validation.signerThumbprint.has_value()) {
                    rejection.signatureThumbprint = ffsetup::ThumbprintToHex(*validation.signerThumbprint);
                } else {
                    rejection.signatureThumbprint = L"<none>";
                }
                ffprotocol::AppendDiagnostic(rejection);
            }
            continue;
        }

        const std::wstring launchPath = validation.canonicalPath.empty() ? candidate : validation.canonicalPath;
        std::wstring commandLine = L"\"" + launchPath + L"\" --ui-owned " + std::to_wstring(GetCurrentProcessId());
        if (isIsolatedPipe_ && !pipeName.empty()) {
            commandLine += L" --ui-pipe \"" + pipeName + L"\"";
        }
        HANDLE jobObject = nullptr;
        if (isIsolatedPipe_) {
            jobObject = CreateJobObjectW(nullptr, nullptr);
            if (jobObject != nullptr) {
                JOBOBJECT_EXTENDED_LIMIT_INFORMATION jobLimits{};
                jobLimits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
                if (!SetInformationJobObject(jobObject, JobObjectExtendedLimitInformation, &jobLimits, sizeof(jobLimits))) {
                    CloseHandle(jobObject);
                    jobObject = nullptr;
                }
            }
        }
        const DWORD creationFlags = CREATE_NO_WINDOW | (jobObject != nullptr ? CREATE_SUSPENDED : 0);
        STARTUPINFOW startupInfo{};
        startupInfo.cb = sizeof(startupInfo);
        PROCESS_INFORMATION processInfo{};
        const BOOL created = CreateProcessW(
            launchPath.c_str(), commandLine.data(), nullptr, nullptr, FALSE, creationFlags,
            nullptr, nullptr, &startupInfo, &processInfo);
        lockedBinaryHandle.Reset();
        if (created) {
            if (jobObject != nullptr) {
                if (AssignProcessToJobObject(jobObject, processInfo.hProcess)) {
                    CloseIsolatedJob();
                    isolatedEngineJob_ = jobObject;
                    jobObject = nullptr;
                } else {
                    CloseHandle(jobObject);
                    jobObject = nullptr;
                }
                ResumeThread(processInfo.hThread);
            }
            CloseHandle(processInfo.hThread);
            CloseHandle(processInfo.hProcess);
            ffprotocol::DiagnosticEvent launchedEvent{};
            launchedEvent.category = ffprotocol::DiagnosticCategory::VolumeStateTransition;
            launchedEvent.code = ffprotocol::DiagnosticCode::FFDIAG_ENGINE_LAUNCHED;
            launchedEvent.path = launchPath;
            launchedEvent.state = L"engine-launched";
            if (localDevOverride) {
#if defined(FASTFILES_RELEASE_TEST_BUILD)
                launchedEvent.signatureThumbprint = L"<release-test-local>";
#else
                launchedEvent.signatureThumbprint = L"<debug-local-sibling>";
#endif
            } else if (validation.signerThumbprint.has_value()) {
                launchedEvent.signatureThumbprint = ffsetup::ThumbprintToHex(*validation.signerThumbprint);
            } else {
                launchedEvent.signatureThumbprint = L"<development-override>";
            }
            ffprotocol::AppendDiagnostic(launchedEvent);
            // Give the just-launched helper a short, bounded readiness
            // window before ConnectAndSubscribe performs its first open.
            // Without this, the normal interval between CreateProcess and
            // PipeListener::Start is reported as a failed connection and a
            // later retry can launch a duplicate helper if startup is slow.
            if (!WaitForNamedPipe(pipeName, running_, 10000)) {
                ffprotocol::DiagnosticEvent pipeEvent{};
                pipeEvent.category = ffprotocol::DiagnosticCategory::VolumeStateTransition;
                pipeEvent.code = ffprotocol::DiagnosticCode::FFDIAG_ENGINE_PIPE_NOT_READY;
                pipeEvent.path = launchPath;
                pipeEvent.state = L"engine-pipe-not-ready-after-launch";
                pipeEvent.errorCode = GetLastError();
                pipeEvent.signatureThumbprint = launchedEvent.signatureThumbprint;
                ffprotocol::AppendDiagnostic(pipeEvent);
            }
            launched = true;
            break;
        }
        lastError = GetLastError();
        if (jobObject != nullptr) {
            CloseHandle(jobObject);
            jobObject = nullptr;
        }
        ffprotocol::DiagnosticEvent launchFailure{};
        launchFailure.category = ffprotocol::DiagnosticCategory::VolumeStateTransition;
        launchFailure.code = ffprotocol::DiagnosticCode::FFDIAG_ENGINE_LAUNCH_FAILED;
        launchFailure.path = launchPath;
        launchFailure.state = L"engine-launch-failed";
        launchFailure.errorCode = lastError;
        if (localDevOverride) {
#if defined(FASTFILES_RELEASE_TEST_BUILD)
            launchFailure.signatureThumbprint = L"<release-test-local>";
#else
            launchFailure.signatureThumbprint = L"<debug-local-sibling>";
#endif
        } else if (validation.signerThumbprint.has_value()) {
            launchFailure.signatureThumbprint = ffsetup::ThumbprintToHex(*validation.signerThumbprint);
        } else {
            launchFailure.signatureThumbprint = L"<development-override>";
        }
        ffprotocol::AppendDiagnostic(launchFailure);
    }
    if (!launched && running_.load(std::memory_order_acquire)) {
        ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                      ffprotocol::DiagnosticCode::FFDIAG_ENGINE_NOT_FOUND,
                                      {}, {}, L"engine-not-found", lastError, 0});
    }
}

bool EngineClient::MapSnapshotGeneration(const std::wstring& sectionPrefix, uint64_t generation) {
    if (sectionPrefix.empty()) return false;
    const std::wstring sectionName = GenerationSectionName(sectionPrefix, generation);
    HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, sectionName.c_str());
    if (mapping == nullptr) {
        return false;
    }
    const auto* view = static_cast<const uint8_t*>(MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, 0));
    if (view == nullptr) {
        CloseHandle(mapping);
        return false;
    }
    if (!IsSnapshotGenerationUsable(view, generation)) {
        UnmapViewOfFile(view);
        CloseHandle(mapping);
        SetLastError(ERROR_INVALID_DATA);
        return false;
    }
    HANDLE previousMapping = nullptr;
    const uint8_t* previousView = nullptr;
    std::shared_ptr<const SnapshotReadResult> previousCached;
    {
        std::lock_guard<std::mutex> lock(mappingMutex_);
        previousMapping = mappingHandle_;
        previousView = mappedView_;
        if (mappedGeneration_ != generation) {
            previousCached = std::move(cachedSnapshot_);
            cachedCoverageGeneration_ = 0;
            cachedPersistentCoverage_ = false;
        }
        mappingHandle_ = mapping;
        mappedView_ = view;
        snapshotSectionPrefix_ = sectionPrefix;
        mappedGeneration_ = generation;
    }
    previousCached.reset();
    if (previousView != nullptr) UnmapViewOfFile(previousView);
    if (previousMapping != nullptr) CloseHandle(previousMapping);
    return true;
}

void EngineClient::UnmapSnapshotSection() {
    std::shared_ptr<const SnapshotReadResult> previousCached;
    {
        std::lock_guard<std::mutex> lock(mappingMutex_);
        if (mappedView_ != nullptr) {
            UnmapViewOfFile(mappedView_);
            mappedView_ = nullptr;
        }
        if (mappingHandle_ != nullptr) {
            CloseHandle(mappingHandle_);
            mappingHandle_ = nullptr;
        }
        snapshotSectionPrefix_.clear();
        mappedGeneration_ = 0;
        previousCached = std::move(cachedSnapshot_);
        cachedCoverageGeneration_ = 0;
        cachedPersistentCoverage_ = false;
    }
    previousCached.reset();
}

std::optional<std::map<std::wstring, ffprotocol::SnapshotDirectory>> EngineClient::ReadSnapshot() const {
    const auto cached = ReadSnapshotCached();
    if (!cached) return std::nullopt;
    return cached->directories;
}

std::optional<SnapshotReadResult> EngineClient::ReadSnapshotWithGeneration() const {
    const auto cached = ReadSnapshotCached();
    if (!cached) return std::nullopt;
    return *cached;
}

std::shared_ptr<const SnapshotReadResult> EngineClient::ReadSnapshotCached() const {
    std::lock_guard<std::mutex> lock(mappingMutex_);
    if (mappedView_ == nullptr || mappedGeneration_ == 0) {
        return nullptr;
    }
    if (cachedSnapshot_ && cachedSnapshot_->generation == mappedGeneration_) {
        return cachedSnapshot_;
    }
    const auto* header = reinterpret_cast<const ffprotocol::SnapshotSharedHeader*>(mappedView_);
    if (!ffprotocol::IsSnapshotFormatCompatible(LoadSharedU32(&header->formatVersion))) {
        return nullptr;
    }
    const uint64_t generation = LoadSharedU64(&header->generation);
    if (generation == 0 || generation != mappedGeneration_) {
        return nullptr;
    }
    const uint64_t payloadSize = LoadSharedU64(&header->payloadSizeBytes);
    if (payloadSize > ffprotocol::kSnapshotMaximumPayloadBytes ||
        payloadSize > static_cast<uint64_t>(std::numeric_limits<size_t>::max() - sizeof(*header))) {
        return nullptr;
    }

    // The generation mapping is immutable after the final commit marker is
    // published. Parse the payload once per generation and retain the
    // immutable result in cachedSnapshot_ so repeated UI reads at the same
    // generation avoid re-parsing the entire shared-memory buffer.
    const size_t dataSize = static_cast<size_t>(payloadSize);
    auto parsed = ffprotocol::ParseSnapshot(mappedView_ + sizeof(*header), dataSize);
    if (!parsed) return nullptr;
    bool hasPersistent = false;
    for (const auto& [path, directory] : *parsed) {
        (void)path;
        if (directory.volumeRowId != 0) {
            hasPersistent = true;
            break;
        }
    }
    auto snapshot = std::make_shared<SnapshotReadResult>();
    snapshot->generation = generation;
    snapshot->directories = std::move(*parsed);
    cachedSnapshot_ = snapshot;
    cachedCoverageGeneration_ = generation;
    cachedPersistentCoverage_ = hasPersistent;
    return cachedSnapshot_;
}

bool EngineClient::HasPersistentCoverage() const {
    {
        std::lock_guard<std::mutex> lock(mappingMutex_);
        if (mappedView_ == nullptr || mappedGeneration_ == 0) {
            return false;
        }
        if (cachedCoverageGeneration_ == mappedGeneration_) {
            return cachedPersistentCoverage_;
        }
    }
    // Cache miss (called before ReadSnapshotCached on this generation):
    // parse once to populate the per-generation cache.
    const auto snapshot = ReadSnapshotCached();
    if (!snapshot) return false;
    std::lock_guard<std::mutex> lock(mappingMutex_);
    return cachedPersistentCoverage_;
}

std::optional<ffprotocol::SnapshotDirectory> EngineClient::EnumerateDirectoryLocalFallback(const std::wstring& path) {
    if (path.empty()) {
        return std::nullopt;
    }

    const std::wstring dirApiPath = ExtendedLocalFallbackPath(path);
    std::wstring entryPrefix = dirApiPath;
    if (!entryPrefix.empty() && entryPrefix.back() != L'\\' && entryPrefix.back() != L'/') {
        entryPrefix += L'\\';
    }

    const HANDLE dirHandle = CreateFileW(
        dirApiPath.c_str(),
        FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_NO_RECALL,
        nullptr);
    if (dirHandle == INVALID_HANDLE_VALUE) {
        const DWORD openError = GetLastError();
        if (IsLocalFallbackDirInfoError(openError)) {
            return EnumerateLocalFallbackWithFindFirst(entryPrefix);
        }
        ffprotocol::SnapshotDirectory directory;
        directory.status = ClassifyLocalFallbackError(openError);
        return directory;
    }

    ffprotocol::SnapshotDirectory directory;
    auto buffer = std::make_unique<AlignedLocalFallbackDirBuffer>();
    constexpr size_t kMinRecordBytes = offsetof(FILE_FULL_DIR_INFO, FileName);
    constexpr size_t kRecordAlign = alignof(FILE_FULL_DIR_INFO);

    for (;;) {
        if (!GetFileInformationByHandleEx(dirHandle, FileFullDirectoryInfo, buffer->bytes,
                                          static_cast<DWORD>(kLocalFallbackEnumBufferSize))) {
            const DWORD enumError = GetLastError();
            if (enumError == ERROR_NO_MORE_FILES) {
                directory.status = ffprotocol::DirectoryEnumerationStatus::Success;
                break;
            }
            if (IsLocalFallbackDirInfoError(enumError)) {
                CloseHandle(dirHandle);
                return EnumerateLocalFallbackWithFindFirst(entryPrefix);
            }
            directory.entries.clear();
            directory.status = ClassifyLocalFallbackError(enumError);
            break;
        }

        size_t offset = 0;
        for (;;) {
            if (offset > kLocalFallbackEnumBufferSize || kLocalFallbackEnumBufferSize - offset < kMinRecordBytes) {
                directory.entries.clear();
                directory.status = ffprotocol::DirectoryEnumerationStatus::IoError;
                CloseHandle(dirHandle);
                return directory;
            }
            const auto* info = reinterpret_cast<const FILE_FULL_DIR_INFO*>(buffer->bytes + offset);
            const size_t remainingBytes = kLocalFallbackEnumBufferSize - offset;
            size_t recordLimit = remainingBytes;
            if (info->NextEntryOffset != 0) {
                if (info->NextEntryOffset < kMinRecordBytes ||
                    (info->NextEntryOffset % kRecordAlign) != 0 ||
                    info->NextEntryOffset > remainingBytes) {
                    directory.entries.clear();
                    directory.status = ffprotocol::DirectoryEnumerationStatus::IoError;
                    CloseHandle(dirHandle);
                    return directory;
                }
                recordLimit = info->NextEntryOffset;
            }

            if (info->FileNameLength == 0 ||
                (info->FileNameLength % sizeof(WCHAR)) != 0 ||
                info->FileNameLength > recordLimit - kMinRecordBytes) {
                directory.entries.clear();
                directory.status = ffprotocol::DirectoryEnumerationStatus::IoError;
                CloseHandle(dirHandle);
                return directory;
            }

            const size_t nameChars = info->FileNameLength / sizeof(WCHAR);
            std::wstring name(info->FileName, nameChars);
            if (name != L"." && name != L"..") {
                ffprotocol::SnapshotDirectoryEntry entry;
                entry.name = std::move(name);
                entry.isDirectory = (info->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                if (entry.isDirectory) {
                    entry.sizeBytes = 0;
                    entry.allocatedSizeBytes = 0;
                    entry.allocatedSizeKnown = false;
                } else {
                    entry.sizeBytes = info->EndOfFile.QuadPart >= 0
                        ? static_cast<uint64_t>(info->EndOfFile.QuadPart)
                        : 0;
                    entry.allocatedSizeKnown = info->AllocationSize.QuadPart >= 0;
                    entry.allocatedSizeBytes = entry.allocatedSizeKnown
                        ? static_cast<uint64_t>(info->AllocationSize.QuadPart)
                        : 0;
                }
                entry.attributes = info->FileAttributes;
                entry.creationTime = info->CreationTime.QuadPart >= 0
                    ? static_cast<uint64_t>(info->CreationTime.QuadPart)
                    : 0;
                entry.lastModifiedTime = info->LastWriteTime.QuadPart >= 0
                    ? static_cast<uint64_t>(info->LastWriteTime.QuadPart)
                    : 0;
                directory.entries.push_back(std::move(entry));
            }

            if (info->NextEntryOffset == 0) {
                break;
            }
            offset += info->NextEntryOffset;
        }
    }

    CloseHandle(dirHandle);
    return directory;
}

bool EngineClient::ConnectAndSubscribe() {
    const auto fail = [](const wchar_t* state, DWORD error) {
        ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                      ffprotocol::DiagnosticCode::FFDIAG_ENGINE_CONNECT_FAILED,
                                      {}, {}, state, error, 0});
        // Preserve the stage-specific status across diagnostic-file I/O so
        // ManagementLoop's aggregate failure record remains meaningful.
        SetLastError(error);
        return false;
    };

    const HANDLE rawPipe = CreateFileW(enginePipeName_.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                       FILE_FLAG_OVERLAPPED, nullptr);
    if (rawPipe == INVALID_HANDLE_VALUE) {
        return fail(L"engine-connect-open-failed", GetLastError());
    }
    const PipePtr pipe = std::make_shared<OwnedPipe>(rawPipe);
    {
        std::lock_guard<std::mutex> lock(pipeStateMutex_);
        connectingPipe_ = pipe;
    }
    DWORD mode = PIPE_READMODE_BYTE;
    if (!SetNamedPipeHandleState(pipe->handle, &mode, nullptr, nullptr)) {
        const DWORD error = GetLastError();
        std::lock_guard<std::mutex> lock(pipeStateMutex_);
        if (connectingPipe_ == pipe) connectingPipe_.reset();
        return fail(L"engine-connect-mode-failed", error);
    }

    if (!ffipc::WriteFrameOverlapped(pipe->handle, static_cast<uint16_t>(UiMessageType::Subscribe), nullptr, 0,
                                     shutdownEvent_, std::chrono::steady_clock::now() + kHandshakeTimeout)) {
        const DWORD error = GetLastError();
        std::lock_guard<std::mutex> lock(pipeStateMutex_);
        if (connectingPipe_ == pipe) connectingPipe_.reset();
        return fail(L"engine-connect-subscribe-write-failed", error);
    }
    auto reply = ffipc::ReadFrameOverlapped(pipe->handle, shutdownEvent_,
                                            std::chrono::steady_clock::now() + kHandshakeTimeout);
    if (!reply) {
        const DWORD error = GetLastError();
        std::lock_guard<std::mutex> lock(pipeStateMutex_);
        if (connectingPipe_ == pipe) connectingPipe_.reset();
        return fail(L"engine-connect-subscribe-read-failed", error);
    }
    if (ffprotocol::ToUiMessageType(reply->header.messageType) != UiMessageType::SubscribeAck) {
        std::lock_guard<std::mutex> lock(pipeStateMutex_);
        if (connectingPipe_ == pipe) connectingPipe_.reset();
        return fail(L"engine-connect-unexpected-reply", ERROR_INVALID_DATA);
    }
    if (reply->payload.size() < sizeof(ffprotocol::SubscribeAckPayload)) {
        std::lock_guard<std::mutex> lock(pipeStateMutex_);
        if (connectingPipe_ == pipe) connectingPipe_.reset();
        return fail(L"engine-connect-short-ack", ERROR_INVALID_DATA);
    }

    ffprotocol::SubscribeAckPayload header{};
    std::memcpy(&header, reply->payload.data(), sizeof(header));
    const size_t expectedSize = sizeof(header) + static_cast<size_t>(header.sectionNameLengthChars) * sizeof(wchar_t);
    if (reply->payload.size() != expectedSize) {
        std::lock_guard<std::mutex> lock(pipeStateMutex_);
        if (connectingPipe_ == pipe) connectingPipe_.reset();
        return fail(L"engine-connect-malformed-ack", ERROR_INVALID_DATA);
    }
    std::wstring sectionName(
        reinterpret_cast<const wchar_t*>(reply->payload.data() + sizeof(header)), header.sectionNameLengthChars);

    uint64_t mappedGeneration = header.generationId;
    bool mapped = MapSnapshotGeneration(sectionName, mappedGeneration);
    if (!mapped && header.generationId != 0 && !sectionName.empty()) {
        // Rapid republishes can rotate past ackGeneration before MapViewOfFile
        // completes; retry briefly and probe immediate rotated generations.
        for (int attempt = 0; attempt < 3 && !mapped && running_.load(std::memory_order_acquire); ++attempt) {
            if (shutdownEvent_ != nullptr) {
                if (WaitForSingleObject(shutdownEvent_, 10) == WAIT_OBJECT_0) break;
            } else {
                Sleep(10);
            }
            for (uint64_t offset = 0; offset <= 4 && !mapped; ++offset) {
                const uint64_t candidateGeneration = header.generationId + offset;
                if (MapSnapshotGeneration(sectionName, candidateGeneration)) {
                    mappedGeneration = candidateGeneration;
                    mapped = true;
                }
            }
        }
    }
    if (!mapped) {
        const DWORD error = GetLastError();
        std::lock_guard<std::mutex> lock(pipeStateMutex_);
        if (connectingPipe_ == pipe) connectingPipe_.reset();
        return fail(L"engine-connect-snapshot-map-failed", error);
    }

    bool stopping = false;
    bool superseded = false;
    {
        std::lock_guard<std::mutex> lock(writeMutex_);
        // Stop() may race a slow handshake. Do not publish a newly-connected
        // handle after shutdown has begun, and never replace a live handle
        // behind the writer's back.
        std::lock_guard<std::mutex> stateLock(pipeStateMutex_);
        stopping = !running_.load();
        superseded = !stopping && pipe_ != nullptr;
        if (!stopping && !superseded) {
            pipe_ = pipe;
        }
        if (connectingPipe_ == pipe) connectingPipe_.reset();
    }
    if (stopping || superseded) {
        // Never leave this outcome unrecorded: it is the one path that
        // discards an otherwise completed handshake, and a silent return is
        // indistinguishable in the log from a connect that never finished.
        // Logged outside the critical section so diagnostic file I/O never
        // runs under the writer lock.
        return fail(superseded ? L"engine-connect-superseded" : L"engine-connect-stopping",
                    ERROR_OPERATION_ABORTED);
    }
    announcedGeneration_ = mappedGeneration;
    // Wake the invalidation worker after the control pipe becomes usable. Any
    // directory requests queued while the engine was starting must remain
    // pending until this point; dropping them leaves the corresponding column
    // permanently empty. Notify under the wait mutex: InvalidationLoop
    // re-checks pipe_ between its predicate and its wait, so a notify sent
    // outside the mutex can be lost and strand those queued requests.
    {
        std::lock_guard<std::mutex> lock(invalidationMutex_);
        invalidationCv_.notify_all();
    }
    ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                  ffprotocol::DiagnosticCode::FFDIAG_ENGINE_CONNECT_SUCCEEDED,
                                  {}, {}, L"engine-connect-succeeded", 0, 0});
    // Announce the initially mapped SubscribeAck generation outside all locks
    // so the UI immediately observes HasPersistentCoverage() and any
    // already-published snapshot data at launch without waiting for a second
    // generation broadcast.
    if (mappedGeneration != 0 && onNewGeneration_) {
        onNewGeneration_(mappedGeneration);
    }
    return true;
}

void EngineClient::ReaderLoop() {
    PipePtr pipe;
    HANDLE localShutdownEvent = nullptr;
    {
        std::lock_guard<std::mutex> lock(pipeStateMutex_);
        pipe = pipe_;
        localShutdownEvent = shutdownEvent_;
    }
    if (!pipe) return;
    for (;;) {
        if (!running_.load(std::memory_order_acquire)) {
            break;
        }
        // Shutdown-aware blocking: wait INFINITE for either frame completion
        // or shutdownEvent. This eliminates the 250 ms polling slice that
        // could expire mid-frame and corrupt byte-stream framing on retry.
        ffipc::ReceivedFrame frameOut;
        const ffipc::FrameReadStatus status = ffipc::ReadFrameOverlappedDetailed(
            pipe->handle, localShutdownEvent, std::chrono::steady_clock::time_point::max(), &frameOut);
        if (status != ffipc::FrameReadStatus::Success) {
            if (!running_.load(std::memory_order_acquire) || status == ffipc::FrameReadStatus::Cancelled) {
                break;
            }
            // Timeout cannot occur with INFINITE deadline; defensive: if it
            // ever does, it means pre-consumption failure already mapped to
            // Disconnected, so do not silently re-arm.
            break;
        }
        auto parsed = std::optional<ffipc::ReceivedFrame>(std::move(frameOut));
        if (!parsed) {
            break;
        }
        ffipc::ReceivedFrame frame = std::move(*parsed);
        auto messageType = ffprotocol::ToUiMessageType(frame.header.messageType);
        if (!messageType) {
            break;
        }

        switch (*messageType) {
            case UiMessageType::NewGeneration:
                if (frame.payload.size() != sizeof(ffprotocol::NewGenerationPayload)) break;
                {
                    ffprotocol::NewGenerationPayload payload{};
                    std::memcpy(&payload, frame.payload.data(), sizeof(payload));
                    if (payload.generationId == 0) break;
                    const uint64_t announced = announcedGeneration_.load();
                    if (payload.generationId <= announced) {
                        ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                                      ffprotocol::DiagnosticCode::FFDIAG_UI_RESULT_SUPERSEDED,
                                                      {}, {}, L"snapshot-generation-suppressed", 0,
                                                      payload.generationId, L"stale-generation-suppressed"});
                        break;
                    }
                    std::wstring sectionPrefix;
                    {
                        std::lock_guard<std::mutex> mappingLock(mappingMutex_);
                        sectionPrefix = snapshotSectionPrefix_;
                    }
                    // Remap before announcing the generation to the UI. If a
                    // new mapping is unavailable, the last good mapping stays
                    // usable and the UI does not discard it as stale.
                    if (!MapSnapshotGeneration(sectionPrefix, payload.generationId)) {
                        ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                                      ffprotocol::DiagnosticCode::FFDIAG_UI_SNAPSHOT_READ_FAILED,
                                                      {}, {}, L"snapshot-generation-remap-failed", GetLastError(),
                                                      payload.generationId, L"last-known-good-retained"});
                        break;
                    }
                    announcedGeneration_.store(payload.generationId);
                    if (onNewGeneration_) onNewGeneration_(payload.generationId);
                }
                break;

            case UiMessageType::EngineStatus: {
                if (frame.payload.size() != sizeof(ffprotocol::EngineStatusPayload)) {
                    break;
                }
                ffprotocol::EngineStatusPayload engineStatus{};
                std::memcpy(&engineStatus, frame.payload.data(), sizeof(engineStatus));
                SetConnectionState(EngineConnectionState::Connected,
                                   engineStatus.status == ffprotocol::PrivilegedPathStatus::Active);
                break;
            }

            case UiMessageType::DirectoryError: {
                if (frame.payload.size() < sizeof(ffprotocol::DirectoryErrorPayload)) {
                    break;
                }
                ffprotocol::DirectoryErrorPayload header{};
                std::memcpy(&header, frame.payload.data(), sizeof(header));
                const size_t expected = sizeof(header) + static_cast<size_t>(header.pathLengthChars) * sizeof(wchar_t);
                if (frame.payload.size() != expected) {
                    break;
                }
                std::wstring path(
                    reinterpret_cast<const wchar_t*>(frame.payload.data() + sizeof(header)), header.pathLengthChars);
                if (onDirectoryError_) {
                    onDirectoryError_(path, header.reason);
                }
                break;
            }

            case UiMessageType::UnavailableVolumes: {
                if (frame.payload.size() < sizeof(ffprotocol::UnavailableVolumesHeader)) {
                    break;
                }
                ffprotocol::UnavailableVolumesHeader header{};
                std::memcpy(&header, frame.payload.data(), sizeof(header));
                const size_t expected = sizeof(header)
                    + static_cast<size_t>(header.count) * sizeof(ffprotocol::UnavailableVolumeRecord);
                if (expected != frame.payload.size()) {
                    break;
                }
                std::vector<ffprotocol::UnavailableVolumeRecord> records(header.count);
                if (!records.empty()) {
                    std::memcpy(records.data(), frame.payload.data() + sizeof(header),
                                records.size() * sizeof(ffprotocol::UnavailableVolumeRecord));
                }
                UnavailableVolumesCallback callback;
                {
                    std::lock_guard<std::mutex> lock(volumeCallbackMutex_);
                    if (!unavailableVolumesCallbacks_.empty()) {
                        callback = std::move(unavailableVolumesCallbacks_.front().callback);
                        unavailableVolumesCallbacks_.pop_front();
                    }
                }
                if (callback) {
                    callback(std::move(records));
                }
                break;
            }

            case UiMessageType::ForgetUnavailableVolumeResult: {
                if (frame.payload.size() != sizeof(ffprotocol::ForgetUnavailableVolumeResultPayload)) {
                    break;
                }
                ffprotocol::ForgetUnavailableVolumeResultPayload payload{};
                std::memcpy(&payload, frame.payload.data(), sizeof(payload));
                if (!ffprotocol::IsForgetUnavailableVolumeStatusValid(payload.status)) {
                    break;
                }
                ForgetUnavailableVolumeCallback callback;
                {
                    std::lock_guard<std::mutex> lock(volumeCallbackMutex_);
                    for (auto it = forgetUnavailableVolumeCallbacks_.begin();
                         it != forgetUnavailableVolumeCallbacks_.end(); ++it) {
                        if (it->volumeRowId == payload.volumeRowId) {
                            callback = std::move(it->callback);
                            forgetUnavailableVolumeCallbacks_.erase(it);
                            break;
                        }
                    }
                    if (!callback && !forgetUnavailableVolumeCallbacks_.empty()) {
                        callback = std::move(forgetUnavailableVolumeCallbacks_.front().callback);
                        forgetUnavailableVolumeCallbacks_.pop_front();
                    }
                }
                if (callback) {
                    callback(payload);
                }
                break;
            }

            case UiMessageType::FolderAggregateResult:
            case UiMessageType::FolderAggregateResultV2: {
                // allocated-size-storage-accuracy D6: a legacy engine replies
                // with the fixed FolderAggregateResult (13); the current
                // engine replies with FolderAggregateResultV2 (20). Both are
                // parsed here -- a legacy result simply carries no allocated
                // fields, which the caller renders as unknown.
                uint64_t totalAllocatedSizeBytes = 0;
                uint64_t allocatedBytesKnownCount = 0;
                uint64_t allocatedBytesTotalCount = 0;
                if (frame.header.messageType == static_cast<uint16_t>(UiMessageType::FolderAggregateResultV2)) {
                    if (frame.payload.size() != sizeof(ffprotocol::FolderAggregateResultV2Payload)) {
                        break;
                    }
                    ffprotocol::FolderAggregateResultV2Payload payload{};
                    std::memcpy(&payload, frame.payload.data(), sizeof(payload));
                    if (!ffprotocol::IsFolderAggregateStatusValid(payload.status)) {
                        break;
                    }
                    totalAllocatedSizeBytes = payload.totalAllocatedSizeBytes;
                    allocatedBytesKnownCount = payload.allocatedBytesKnownCount;
                    allocatedBytesTotalCount = payload.allocatedBytesTotalCount;
                    FolderAggregateCallback callback;
                    {
                        std::lock_guard<std::mutex> lock(aggregateCallbackMutex_);
                        auto it = aggregateCallbacks_.find(payload.requestId);
                        if (it != aggregateCallbacks_.end()) {
                            callback = std::move(it->second);
                            aggregateCallbacks_.erase(it);
                        }
                    }
                    if (callback) {
                        callback(payload.requestId, payload.status, payload.itemCount, payload.totalSizeBytes,
                                 totalAllocatedSizeBytes, allocatedBytesKnownCount, allocatedBytesTotalCount);
                    }
                    break;
                }
                if (frame.payload.size() != sizeof(ffprotocol::FolderAggregateResultPayload)) {
                    break;
                }
                ffprotocol::FolderAggregateResultPayload payload{};
                std::memcpy(&payload, frame.payload.data(), sizeof(payload));
                if (!ffprotocol::IsFolderAggregateStatusValid(payload.status)) {
                    break;
                }
                FolderAggregateCallback callback;
                {
                    std::lock_guard<std::mutex> lock(aggregateCallbackMutex_);
                    auto it = aggregateCallbacks_.find(payload.requestId);
                    if (it != aggregateCallbacks_.end()) {
                        callback = std::move(it->second);
                        aggregateCallbacks_.erase(it);
                    }
                }
                if (callback) {
                    callback(payload.requestId, payload.status, payload.itemCount, payload.totalSizeBytes,
                             totalAllocatedSizeBytes, allocatedBytesKnownCount, allocatedBytesTotalCount);
                }
                break;
            }

            case UiMessageType::IndexedSearchResult: {
                const auto response = ffprotocol::ParseIndexedSearchResponse(
                    frame.payload.data(), frame.payload.size());
                if (!response) {
                    break;
                }
                IndexedSearchCallback callback;
                {
                    std::lock_guard<std::mutex> lock(indexedSearchCallbackMutex_);
                    auto it = indexedSearchCallbacks_.find(response->requestId);
                    if (it != indexedSearchCallbacks_.end()) {
                        callback = std::move(it->second);
                        indexedSearchCallbacks_.erase(it);
                    }
                }
                if (callback) {
                    callback(std::move(*response));
                }
                break;
            }

            case UiMessageType::IndexedSearchResultV2: {
                const auto response = ffprotocol::ParseIndexedSearchResponseV2(
                    frame.payload.data(), frame.payload.size());
                if (!response) {
                    break;
                }
                IndexedSearchCallback callback;
                {
                    std::lock_guard<std::mutex> lock(indexedSearchCallbackMutex_);
                    auto it = indexedSearchCallbacks_.find(response->requestId);
                    if (it != indexedSearchCallbacks_.end()) {
                        callback = std::move(it->second);
                        indexedSearchCallbacks_.erase(it);
                    }
                }
                if (callback) {
                    callback(std::move(*response));
                }
                break;
            }

            case UiMessageType::VolumeStatus: {
                if (frame.payload.size() < sizeof(ffprotocol::VolumeStatusHeader)) {
                    break;
                }
                ffprotocol::VolumeStatusHeader header{};
                std::memcpy(&header, frame.payload.data(), sizeof(header));
                const size_t expected = sizeof(header)
                    + static_cast<size_t>(header.count) * sizeof(ffprotocol::VolumeStatusRecord);
                if (expected != frame.payload.size()) {
                    break;
                }
                std::vector<ffprotocol::VolumeStatusRecord> records(header.count);
                if (!records.empty()) {
                    std::memcpy(records.data(), frame.payload.data() + sizeof(header),
                                records.size() * sizeof(ffprotocol::VolumeStatusRecord));
                }
                VolumeStatusCallback callback;
                {
                    std::lock_guard<std::mutex> lock(volumeStatusCallbackMutex_);
                    if (!volumeStatusCallbacks_.empty()) {
                        callback = std::move(volumeStatusCallbacks_.front().callback);
                        volumeStatusCallbacks_.pop_front();
                    }
                }
                if (callback) {
                    callback(std::move(records));
                }
                break;
            }

            case UiMessageType::ReleaseDirectoryWatchesAck: {
                if (frame.payload.size() != sizeof(ffprotocol::ReleaseDirectoryWatchesAckPayload)) {
                    break;
                }
                ffprotocol::ReleaseDirectoryWatchesAckPayload ack{};
                std::memcpy(&ack, frame.payload.data(), sizeof(ack));
                {
                    std::lock_guard<std::mutex> lock(releaseAckMutex_);
                    auto it = releaseAckWaiters_.find(ack.requestId);
                    if (it != releaseAckWaiters_.end()) {
                        it->second->releasedCount = ack.releasedCount;
                        it->second->completed = true;
                        releaseAckWaiters_.erase(it);
                    }
                }
                releaseAckCv_.notify_all();
                break;
            }

            case UiMessageType::StorageSnapshotReady: {
                const auto ready = ffprotocol::ParseStorageSnapshotReady(
                    frame.payload.data(), frame.payload.size());
                if (!ready) {
                    break;
                }
                StorageSnapshotCallback callback;
                {
                    std::lock_guard<std::mutex> lock(storageSnapshotCallbackMutex_);
                    auto it = storageSnapshotCallbacks_.find(ready->requestId);
                    if (it != storageSnapshotCallbacks_.end()) {
                        callback = std::move(it->second);
                        storageSnapshotCallbacks_.erase(it);
                    }
                }
                if (!callback) {
                    break;
                }

                ffprotocol::StorageSnapshotStatus snapshotStatus = ready->status;
                std::optional<ffprotocol::StorageSnapshotPayload> parsedPayload;
                if (ready->status == ffprotocol::StorageSnapshotStatus::Ready) {
                    if (!ready->sectionName.empty() &&
                        ready->payloadBytes > 0 &&
                        ready->payloadBytes <= ffprotocol::kStorageSnapshotMaxBytes) {
                        HANDLE hMap = OpenFileMappingW(FILE_MAP_READ, FALSE, ready->sectionName.c_str());
                        if (hMap != nullptr) {
                            const SIZE_T mapBytes = static_cast<SIZE_T>(ready->payloadBytes);
                            const auto* view = static_cast<const uint8_t*>(
                                MapViewOfFile(hMap, FILE_MAP_READ, 0, 0, mapBytes));
                            if (view != nullptr) {
                                MEMORY_BASIC_INFORMATION mbi{};
                                if (VirtualQuery(view, &mbi, sizeof(mbi)) == sizeof(mbi) &&
                                    static_cast<uint64_t>(mbi.RegionSize) >= ready->payloadBytes) {
                                    parsedPayload = ffprotocol::ParseStorageSnapshot(
                                        view, static_cast<size_t>(ready->payloadBytes));
                                }
                                UnmapViewOfFile(view);
                            }
                            CloseHandle(hMap);
                        }
                    }
                    if (!parsedPayload) {
                        snapshotStatus = ffprotocol::StorageSnapshotStatus::Failed;
                    }
                }
                callback(ready->requestId, snapshotStatus, std::move(parsedPayload));
                break;
            }

            default:
                break; // ignore anything unexpected rather than tearing down the UI
        }
    }
}

void EngineClient::ManagementLoop() {
    bool hadConnection = false;
    while (running_) {
        ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                      ffprotocol::DiagnosticCode::FFDIAG_ENGINE_STATUS_CHANGED,
                                      {}, {}, hadConnection ? L"engine-reconnect-started" : L"engine-started",
                                      0, 0, hadConnection ? L"reconnect-start" : L"initial-start"});
        SetConnectionState(EngineConnectionState::Starting, false);
        LaunchEngineIfNotRunning(enginePipeName_);

        // recovery-degraded-browsing D2: bounded attempt cycle. After
        // kMaxConnectAttempts the loop parks in the Unavailable state until
        // RetryConnect() or Stop() -- never an infinite silent retry loop.
        bool connected = false;
        int attempts = 0;
        while (running_ && !connected && attempts < kMaxConnectAttempts) {
            ++attempts;
            if (ConnectAndSubscribe()) {
                connected = true;
                break;
            }
            ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                          ffprotocol::DiagnosticCode::FFDIAG_ENGINE_CONNECT_FAILED,
                                          {}, {}, L"engine-connect-failed", GetLastError(), 0});
            if (!WaitForRetryDelay()) {
                return;
            }
        }
        if (!running_) {
            break;
        }
        if (!connected) {
            SetConnectionState(EngineConnectionState::Unavailable, false);
            ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                          ffprotocol::DiagnosticCode::FFDIAG_ENGINE_UNAVAILABLE,
                                          {}, {}, L"engine-unavailable", 0, 0});
            std::unique_lock<std::mutex> lock(retryMutex_);
            retryCv_.wait(lock, [this] { return !running_ || retryRequested_.exchange(false); });
            continue;
        }

        SetConnectionState(EngineConnectionState::Connected, false);
        ReplayPendingConfiguration();
        hadConnection = true;
        ReaderLoop(); // blocks until disconnect

        ClosePipe();
        FailIndexedSearchCallbacks();
        FailStorageSnapshotCallbacks();
        FailFolderAggregateCallbacks();
        FailVolumeAndStatusCallbacks();
        FailReleaseWatchAcks();
        invalidationCv_.notify_all();
        UnmapSnapshotSection();
        if (!running_) {
            break;
        }
        ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                      ffprotocol::DiagnosticCode::FFDIAG_ENGINE_DISCONNECTED,
                                      {}, {}, L"engine-disconnected", 0, 0});
        // Loop: re-enter Starting and run the same bounded reconnect cycle.
    }
}

void EngineClient::SetConnectionState(EngineConnectionState state, bool privilegedPathActive) {
    if (onStatus_) {
        onStatus_(state, privilegedPathActive);
    }
}

void EngineClient::FailIndexedSearchCallbacks() {
    std::vector<std::pair<uint64_t, IndexedSearchCallback>> callbacks;
    {
        std::lock_guard<std::mutex> lock(indexedSearchCallbackMutex_);
        callbacks.reserve(indexedSearchCallbacks_.size());
        for (auto& [requestId, callback] : indexedSearchCallbacks_) {
            callbacks.emplace_back(requestId, std::move(callback));
        }
        indexedSearchCallbacks_.clear();
    }
    for (auto& [requestId, callback] : callbacks) {
        if (!callback) continue;
        ffprotocol::IndexedSearchResponse response;
        response.requestId = requestId;
        response.status = ffprotocol::IndexedSearchStatus::Unavailable;
        callback(std::move(response));
    }
}

void EngineClient::FailStorageSnapshotCallbacks() {
    std::vector<std::pair<uint64_t, StorageSnapshotCallback>> callbacks;
    {
        std::lock_guard<std::mutex> lock(storageSnapshotCallbackMutex_);
        callbacks.reserve(storageSnapshotCallbacks_.size());
        for (auto& [requestId, callback] : storageSnapshotCallbacks_) {
            callbacks.emplace_back(requestId, std::move(callback));
        }
        storageSnapshotCallbacks_.clear();
    }
    for (auto& [requestId, callback] : callbacks) {
        if (!callback) continue;
        callback(requestId, ffprotocol::StorageSnapshotStatus::Failed, std::nullopt);
    }
}

void EngineClient::FailFolderAggregateCallbacks() {
    std::vector<std::pair<uint64_t, FolderAggregateCallback>> callbacks;
    {
        std::lock_guard<std::mutex> lock(aggregateCallbackMutex_);
        callbacks.reserve(aggregateCallbacks_.size());
        for (auto& [requestId, callback] : aggregateCallbacks_) {
            callbacks.emplace_back(requestId, std::move(callback));
        }
        aggregateCallbacks_.clear();
    }
    for (auto& [requestId, callback] : callbacks) {
        if (!callback) continue;
        // NotFound is the aggregate status the engine itself sends when a
        // request cannot be resolved; on disconnect it is the honest
        // "no result will ever arrive" signal for the pending cell.
        callback(requestId, ffprotocol::FolderAggregateStatus::NotFound, 0, 0, 0, 0, 0);
    }
}

void EngineClient::FailVolumeAndStatusCallbacks() {
    std::deque<PendingUnavailableVolumes> unavailable;
    std::deque<PendingForgetUnavailableVolume> forget;
    {
        std::lock_guard<std::mutex> lock(volumeCallbackMutex_);
        unavailable = std::move(unavailableVolumesCallbacks_);
        forget = std::move(forgetUnavailableVolumeCallbacks_);
    }
    for (auto& entry : unavailable) {
        if (entry.callback) {
            entry.callback({});
        }
    }
    for (auto& entry : forget) {
        if (entry.callback) {
            entry.callback({entry.volumeRowId, ffprotocol::ForgetUnavailableVolumeStatus::Failed});
        }
    }

    std::deque<PendingVolumeStatus> volumeStatus;
    {
        std::lock_guard<std::mutex> lock(volumeStatusCallbackMutex_);
        volumeStatus = std::move(volumeStatusCallbacks_);
    }
    for (auto& entry : volumeStatus) {
        if (entry.callback) {
            entry.callback({});
        }
    }
}

void EngineClient::FailReleaseWatchAcks() {
    {
        std::lock_guard<std::mutex> lock(releaseAckMutex_);
        for (auto& [requestId, waiter] : releaseAckWaiters_) {
            (void)requestId;
            if (waiter) {
                waiter->completed = true;
            }
        }
        releaseAckWaiters_.clear();
    }
    releaseAckCv_.notify_all();
}

void EngineClient::ReplayPendingConfiguration() {
    bool replayConfig = false;
    std::map<uint8_t, bool> pauseStates;
    {
        std::lock_guard<std::mutex> lock(replayConfigMutex_);
        replayConfig = pendingConfigReload_ || hasConfigReloaded_;
        pendingConfigReload_ = false;
        pauseStates = desiredPausedStates_;
    }
    if (replayConfig) {
        if (!WriteCurrentFrame(static_cast<uint16_t>(ffprotocol::UiMessageType::ReloadIndexingConfig))) {
            std::lock_guard<std::mutex> lock(replayConfigMutex_);
            pendingConfigReload_ = true;
        }
    }
    for (const auto& [scope, paused] : pauseStates) {
        const ffprotocol::SetIndexingPausedPayload payload{scope, paused ? 1u : 0u};
        WriteCurrentFrame(static_cast<uint16_t>(ffprotocol::UiMessageType::SetIndexingPaused),
                          &payload, sizeof(payload));
    }
}

bool EngineClient::WaitForRetryDelay() {
    std::unique_lock<std::mutex> lock(retryMutex_);
    retryCv_.wait_for(lock, kReconnectDelay, [this] { return !running_ || retryRequested_.exchange(false); });
    return running_;
}

void EngineClient::RetryConnect() {
    {
        // Publish under the wait mutex: a RetryConnect that wins the race
        // against the management thread's predicate re-check would otherwise
        // lose the wakeup and strand the reconnect cycle.
        std::lock_guard<std::mutex> lock(retryMutex_);
        retryRequested_ = true;
    }
    retryCv_.notify_all();
}

void EngineClient::CloseIsolatedJob() {
    if (isolatedEngineJob_ != nullptr) {
        CloseHandle(isolatedEngineJob_);
        isolatedEngineJob_ = nullptr;
    }
}

void EngineClient::Start(GenerationCallback onNewGeneration, StatusCallback onStatus,
                         DirectoryErrorCallback onDirectoryError, const std::wstring& pipeNameOverride) {
    onNewGeneration_ = std::move(onNewGeneration);
    onStatus_ = std::move(onStatus);
    onDirectoryError_ = std::move(onDirectoryError);

    isIsolatedPipe_ = !pipeNameOverride.empty();
    if (isIsolatedPipe_) {
        enginePipeName_ = pipeNameOverride;
    } else {
        DWORD sessionId = 0;
        ProcessIdToSessionId(GetCurrentProcessId(), &sessionId);
        wchar_t pipeName[128];
        swprintf(pipeName, std::size(pipeName), ffsetup::kUiCtrlPipeNameFormat, sessionId);
        enginePipeName_ = pipeName;
    }

    if (shutdownEvent_ != nullptr) {
        CloseHandle(shutdownEvent_);
    }
    shutdownEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    running_ = true;
    managementThread_ = std::thread(&EngineClient::ManagementLoop, this);
    invalidationThread_ = std::thread(&EngineClient::InvalidationLoop, this);
}

void EngineClient::Stop() {
    bool wasRunning = false;
    {
        // Publish the stop under both wait mutexes. ManagementLoop's retry wait
        // and InvalidationLoop's queue wait are unbounded, and a notify sent
        // without its mutex can land between the predicate re-check and the
        // wait registration, hanging Stop() in join().
        std::lock_guard<std::mutex> retryLock(retryMutex_);
        std::lock_guard<std::mutex> invalidationLock(invalidationMutex_);
        wasRunning = running_.exchange(false);
        if (!wasRunning) {
            return;
        }
    }
    if (shutdownEvent_ != nullptr) {
        SetEvent(shutdownEvent_);
    }
    FailReleaseWatchAcks();
    retryCv_.notify_all();
    invalidationCv_.notify_all();

    // Both the reader and writer paths use overlapped operations. Cancel the
    // exact handles before joining their owners; no helper-thread join is
    // allowed to define the shutdown deadline.
    PipePtr connecting;
    PipePtr current;
    {
        std::lock_guard<std::mutex> lock(pipeStateMutex_);
        connecting = connectingPipe_;
        current = pipe_;
    }
    if (connecting) {
        CancelIoEx(connecting->handle, nullptr);
    }
    if (current) {
        CancelIoEx(current->handle, nullptr);
    }

    ClosePipe();
    if (managementThread_.joinable()) {
        managementThread_.join();
    }
    if (invalidationThread_.joinable()) {
        invalidationThread_.join();
    }
    FailIndexedSearchCallbacks();
    FailStorageSnapshotCallbacks();
    FailFolderAggregateCallbacks();
    FailVolumeAndStatusCallbacks();
    UnmapSnapshotSection();
    if (shutdownEvent_ != nullptr) {
        CloseHandle(shutdownEvent_);
        shutdownEvent_ = nullptr;
    }
    CloseIsolatedJob();
}

uint32_t EngineClient::ReleaseDirectoryWatches(const std::vector<std::wstring>& paths, uint32_t timeoutMs) {
    if (paths.empty() || !running_.load(std::memory_order_acquire)) {
        return 0;
    }
    {
        std::lock_guard<std::mutex> stateLock(pipeStateMutex_);
        if (!running_.load(std::memory_order_acquire) || pipe_ == nullptr) {
            return 0;
        }
    }

    constexpr size_t kMaxPayload = ffprotocol::kMaxFrameSize - sizeof(ffprotocol::FrameHeader);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    uint32_t totalReleased = 0;

    size_t index = 0;
    while (index < paths.size() && running_.load(std::memory_order_acquire)) {
        if (std::chrono::steady_clock::now() >= deadline) {
            break;
        }

        std::vector<std::wstring> chunk;
        size_t chunkBytes = sizeof(ffprotocol::ReleaseDirectoryWatchesHeader);
        while (index < paths.size() && chunk.size() < ffprotocol::kMaxReleaseWatchPaths) {
            const std::wstring& path = paths[index];
            if (path.empty() || path.size() > ffprotocol::kMaxPathLengthChars) {
                ++index;
                continue;
            }
            const size_t entryBytes = sizeof(uint16_t) + path.size() * sizeof(wchar_t);
            if (chunkBytes + entryBytes > kMaxPayload) {
                if (chunk.empty()) {
                    ++index;
                }
                break;
            }
            chunkBytes += entryBytes;
            chunk.push_back(path);
            ++index;
        }
        if (chunk.empty()) {
            continue;
        }

        const uint64_t requestId = lastRequestId_.fetch_add(1) + 1;
        const auto payload = ffprotocol::SerializeReleaseDirectoryWatchesRequest(requestId, chunk);
        if (payload.empty()) {
            continue;
        }

        auto waiter = std::make_shared<PendingReleaseAck>();
        {
            std::lock_guard<std::mutex> lock(releaseAckMutex_);
            releaseAckWaiters_[requestId] = waiter;
        }

        const bool sent = WriteCurrentFrame(
            static_cast<uint16_t>(UiMessageType::ReleaseDirectoryWatches),
            payload.data(), static_cast<uint32_t>(payload.size()));
        if (!sent) {
            std::lock_guard<std::mutex> lock(releaseAckMutex_);
            releaseAckWaiters_.erase(requestId);
            break;
        }

        std::unique_lock<std::mutex> lock(releaseAckMutex_);
        const bool completed = releaseAckCv_.wait_until(lock, deadline, [&] {
            return !running_.load(std::memory_order_acquire) || waiter->completed;
        });
        if (!completed) {
            releaseAckWaiters_.erase(requestId);
            break;
        }
        totalReleased += waiter->releasedCount;
    }
    return totalReleased;
}

void EngineClient::RequestDirectory(const std::wstring& path) {
    if (path.empty() || path.size() > ffprotocol::kMaxPathLengthChars || !running_) return;
    {
        std::lock_guard<std::mutex> lock(invalidationMutex_);
        const auto existing = std::find_if(
            invalidationQueue_.begin(), invalidationQueue_.end(),
            [&path](const std::wstring& queuedPath) {
                return _wcsicmp(queuedPath.c_str(), path.c_str()) == 0;
            });
        if (existing == invalidationQueue_.end()) {
            if (invalidationQueue_.size() >= kMaxInvalidationQueueSize) {
                invalidationQueue_.pop_front();
            }
            invalidationQueue_.push_back(path);
        }
    }
    // Production state-transition evidence for separating input/hit-test
    // failures from pipe or engine failures during degraded browsing.
    ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                  ffprotocol::DiagnosticCode::FFDIAG_UI_DIRECTORY_REQUEST_QUEUED,
                                  path, {}, L"ui-directory-request-queued", 0, 0});
    invalidationCv_.notify_one();
}

void EngineClient::InvalidationLoop() {
    while (running_) {
        std::wstring path;
        {
            std::unique_lock<std::mutex> lock(invalidationMutex_);
            invalidationCv_.wait(lock, [this] {
                if (!running_ || invalidationQueue_.empty()) return !running_;
                std::lock_guard<std::mutex> pipeLock(pipeStateMutex_);
                return pipe_ != nullptr;
            });
            if (!running_) break;
            // Do not remove the request until the frame has been accepted by
            // the pipe.  The previous implementation popped first and lost
            // every request issued during startup/reconnect.
            path = invalidationQueue_.front();
        }
        if (SendDirectoryRequest(path)) {
            std::lock_guard<std::mutex> lock(invalidationMutex_);
            if (!invalidationQueue_.empty() && invalidationQueue_.front() == path) {
                invalidationQueue_.pop_front();
            }
        }
    }
}

bool EngineClient::SendDirectoryRequest(const std::wstring& path) {
    if (path.empty() || path.size() > ffprotocol::kMaxPathLengthChars) return false;

    std::vector<uint8_t> payload(sizeof(ffprotocol::RequestDirectoryHeader) + path.size() * sizeof(wchar_t));
    ffprotocol::RequestDirectoryHeader header{static_cast<uint16_t>(path.size())};
    std::memcpy(payload.data(), &header, sizeof(header));
    std::memcpy(payload.data() + sizeof(header), path.data(), path.size() * sizeof(wchar_t));

    if (WriteCurrentFrame(static_cast<uint16_t>(UiMessageType::RequestDirectory), payload.data(),
                          static_cast<uint32_t>(payload.size()))) {
        ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                      ffprotocol::DiagnosticCode::FFDIAG_UI_DIRECTORY_REQUEST_SENT,
                                      path, {}, L"ui-directory-request-sent", 0, 0});
        return true;
    }
    invalidationCv_.notify_all();
    return false;
}

void EngineClient::ClosePipe() {
    PipePtr current;
    {
        std::lock_guard<std::mutex> stateLock(pipeStateMutex_);
        current = pipe_;
    }
    if (current) {
        CancelIoEx(current->handle, nullptr);
    }
    std::lock_guard<std::mutex> lock(writeMutex_);
    PipePtr pipe;
    std::vector<PipePtr> retired;
    {
        std::lock_guard<std::mutex> stateLock(pipeStateMutex_);
        pipe = std::move(pipe_);
        retired = std::move(retiredPipes_);
        retiredPipes_.clear();
    }
    if (pipe) {
        // Cancel any overlapped read/write still associated with this
        // connection before closing the handle. The pre-lock cancellation
        // above is what prevents a blocked writer from holding writeMutex_
        // forever while shutdown waits to acquire it.
        CancelIoEx(pipe->handle, nullptr);
    }
    for (const auto& retiredPipe : retired) {
        if (retiredPipe) {
            CancelIoEx(retiredPipe->handle, nullptr);
        }
    }
}

bool EngineClient::WriteCurrentFrame(uint16_t messageType, const void* payload, uint32_t payloadSize) {
    std::lock_guard<std::mutex> lock(writeMutex_);
    PipePtr pipe;
    {
        std::lock_guard<std::mutex> stateLock(pipeStateMutex_);
        pipe = pipe_;
    }
    if (!pipe) {
        return false;
    }
    // WriteFrameOverlapped passes shutdownEvent_ and cancels ONLY the specific
    // write OVERLAPPED on timeout/shutdown; never call CancelIoEx(pipe->handle,
    // nullptr), which would abort ReaderLoop's concurrent overlapped read.
    if (ffipc::WriteFrameOverlapped(
            pipe->handle, messageType, payload, payloadSize, shutdownEvent_,
            std::chrono::steady_clock::now() + kPipeWriteTimeout)) {
        return true;
    }

    const DWORD writeError = GetLastError();
    if (writeError != ERROR_TIMEOUT) {
        std::lock_guard<std::mutex> stateLock(pipeStateMutex_);
        if (pipe_ == pipe) {
            retiredPipes_.push_back(std::move(pipe_));
        }
    }
    return false;
}

void EngineClient::ReloadIndexingConfig() {
    {
        std::lock_guard<std::mutex> lock(replayConfigMutex_);
        hasConfigReloaded_ = true;
        pendingConfigReload_ = false;
    }
    if (!WriteCurrentFrame(static_cast<uint16_t>(ffprotocol::UiMessageType::ReloadIndexingConfig))) {
        std::lock_guard<std::mutex> lock(replayConfigMutex_);
        pendingConfigReload_ = true;
    }
}

void EngineClient::RequestUnavailableVolumes(UnavailableVolumesCallback callback) {
    uint64_t token = 0;
    {
        std::lock_guard<std::mutex> lock(volumeCallbackMutex_);
        token = nextVolumeCallbackToken_++;
        unavailableVolumesCallbacks_.push_back({token, std::move(callback)});
    }
    const bool sent = WriteCurrentFrame(static_cast<uint16_t>(ffprotocol::UiMessageType::RequestUnavailableVolumes));
    if (!sent) {
        UnavailableVolumesCallback unavailable;
        {
            std::lock_guard<std::mutex> callbackLock(volumeCallbackMutex_);
            for (auto it = unavailableVolumesCallbacks_.begin(); it != unavailableVolumesCallbacks_.end(); ++it) {
                if (it->token == token) {
                    unavailable = std::move(it->callback);
                    unavailableVolumesCallbacks_.erase(it);
                    break;
                }
            }
        }
        if (unavailable) {
            unavailable({});
        }
    }
}

void EngineClient::ForgetUnavailableVolume(int64_t volumeRowId, ForgetUnavailableVolumeCallback callback) {
    uint64_t token = 0;
    {
        std::lock_guard<std::mutex> lock(volumeCallbackMutex_);
        token = nextVolumeCallbackToken_++;
        forgetUnavailableVolumeCallbacks_.push_back({token, volumeRowId, std::move(callback)});
    }
    const ffprotocol::ForgetUnavailableVolumePayload payload{volumeRowId};
    const bool sent = WriteCurrentFrame(static_cast<uint16_t>(ffprotocol::UiMessageType::ForgetUnavailableVolume),
                                        &payload, sizeof(payload));
    if (!sent) {
        ForgetUnavailableVolumeCallback failed;
        {
            std::lock_guard<std::mutex> callbackLock(volumeCallbackMutex_);
            for (auto it = forgetUnavailableVolumeCallbacks_.begin();
                 it != forgetUnavailableVolumeCallbacks_.end(); ++it) {
                if (it->token == token) {
                    failed = std::move(it->callback);
                    forgetUnavailableVolumeCallbacks_.erase(it);
                    break;
                }
            }
        }
        if (failed) {
            failed({volumeRowId, ffprotocol::ForgetUnavailableVolumeStatus::Failed});
        }
    }
}

uint64_t EngineClient::RequestFolderAggregate(int64_t volumeRowId, uint64_t parentFrnLow, uint64_t parentFrnHigh, FolderAggregateCallback callback) {
    const uint64_t requestId = lastRequestId_.fetch_add(1) + 1;
    bool connected = false;
    {
        std::lock_guard<std::mutex> stateLock(pipeStateMutex_);
        connected = running_.load(std::memory_order_acquire) && pipe_ != nullptr;
    }
    if (!connected) {
        if (callback) {
            callback(requestId, ffprotocol::FolderAggregateStatus::NotFound, 0, 0, 0, 0, 0);
        }
        return requestId;
    }
    {
        std::lock_guard<std::mutex> lock(aggregateCallbackMutex_);
        aggregateCallbacks_[requestId] = std::move(callback);
    }
    ffprotocol::RequestFolderAggregatePayload payload{};
    payload.requestId = requestId;
    payload.volumeRowId = volumeRowId;
    payload.parentFrnLow = parentFrnLow;
    payload.parentFrnHigh = parentFrnHigh;

    const bool sent = WriteCurrentFrame(static_cast<uint16_t>(ffprotocol::UiMessageType::RequestFolderAggregate),
                                        &payload, sizeof(payload));
    if (!sent) {
        FolderAggregateCallback failed;
        {
            std::lock_guard<std::mutex> lock(aggregateCallbackMutex_);
            auto it = aggregateCallbacks_.find(requestId);
            if (it != aggregateCallbacks_.end()) {
                failed = std::move(it->second);
                aggregateCallbacks_.erase(it);
            }
        }
        if (failed) {
            failed(requestId, ffprotocol::FolderAggregateStatus::NotFound, 0, 0, 0, 0, 0);
        }
    }
    return requestId;
}

void EngineClient::SetIndexingPaused(uint8_t scope, bool paused) {
    {
        std::lock_guard<std::mutex> lock(replayConfigMutex_);
        desiredPausedStates_[scope] = paused;
    }
    const ffprotocol::SetIndexingPausedPayload payload{scope, paused ? 1u : 0u};
    WriteCurrentFrame(static_cast<uint16_t>(ffprotocol::UiMessageType::SetIndexingPaused), &payload, sizeof(payload));
}

void EngineClient::CancelIndexedSearch(uint64_t requestId) {
    if (requestId == 0) return;
    {
        std::lock_guard<std::mutex> lock(indexedSearchCallbackMutex_);
        indexedSearchCallbacks_.erase(requestId);
    }
    ffprotocol::CancelIndexedSearchPayload payload{requestId};
    if (!WriteCurrentFrame(static_cast<uint16_t>(UiMessageType::CancelIndexedSearch),
                           &payload, sizeof(payload))) {
        ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                      ffprotocol::DiagnosticCode::FFDIAG_ENGINE_CONNECT_FAILED,
                                      {}, {}, L"cancel-indexed-search-write-failed", GetLastError(), requestId});
    }
}

void EngineClient::RequestVolumeStatus(VolumeStatusCallback callback) {
    uint64_t token = 0;
    {
        std::lock_guard<std::mutex> lock(volumeStatusCallbackMutex_);
        token = nextVolumeStatusToken_++;
        volumeStatusCallbacks_.push_back({token, std::move(callback)});
    }
    const bool sent = WriteCurrentFrame(static_cast<uint16_t>(ffprotocol::UiMessageType::RequestVolumeStatus));
    if (!sent) {
        VolumeStatusCallback failed;
        {
            std::lock_guard<std::mutex> callbackLock(volumeStatusCallbackMutex_);
            for (auto it = volumeStatusCallbacks_.begin(); it != volumeStatusCallbacks_.end(); ++it) {
                if (it->token == token) {
                    failed = std::move(it->callback);
                    volumeStatusCallbacks_.erase(it);
                    break;
                }
            }
        }
        if (failed) {
            failed({});
        }
    }
}

uint64_t EngineClient::RequestIndexedSearch(const std::wstring& query, uint8_t scope,
                                            const std::wstring& scopePath, uint8_t sortField,
                                            bool descending, uint32_t maxResults,
                                            IndexedSearchCallback callback) {
    const uint64_t requestId = lastRequestId_.fetch_add(1) + 1;
    {
        std::lock_guard<std::mutex> lock(indexedSearchCallbackMutex_);
        indexedSearchCallbacks_[requestId] = std::move(callback);
    }

    ffprotocol::IndexedSearchRequest request;
    request.requestId = requestId;
    request.scope = scope;
    request.sortField = sortField;
    request.descending = descending;
    request.maxResults = maxResults;
    request.query = query;
    request.scopePath = scopePath;
    const auto payload = ffprotocol::SerializeIndexedSearchRequest(request);
    if (payload.empty()) {
        IndexedSearchCallback failed;
        {
            std::lock_guard<std::mutex> lock(indexedSearchCallbackMutex_);
            auto it = indexedSearchCallbacks_.find(requestId);
            if (it != indexedSearchCallbacks_.end()) {
                failed = std::move(it->second);
                indexedSearchCallbacks_.erase(it);
            }
        }
        if (failed) {
            ffprotocol::IndexedSearchResponse response;
            response.requestId = requestId;
            response.status = payload.empty() ? ffprotocol::IndexedSearchStatus::InvalidRequest
                                               : ffprotocol::IndexedSearchStatus::Unavailable;
            failed(std::move(response));
        }
        return requestId;
    }

    const bool sent = WriteCurrentFrame(static_cast<uint16_t>(UiMessageType::RequestIndexedSearch),
                                        payload.data(), static_cast<uint32_t>(payload.size()));
    if (!sent) {
        IndexedSearchCallback failed;
        {
            std::lock_guard<std::mutex> lock(indexedSearchCallbackMutex_);
            auto it = indexedSearchCallbacks_.find(requestId);
            if (it != indexedSearchCallbacks_.end()) {
                failed = std::move(it->second);
                indexedSearchCallbacks_.erase(it);
            }
        }
        if (failed) {
            ffprotocol::IndexedSearchResponse response;
            response.requestId = requestId;
            response.status = ffprotocol::IndexedSearchStatus::Unavailable;
            failed(std::move(response));
        }
    }
    return requestId;
}

uint64_t EngineClient::RequestStorageSnapshot(const std::wstring& scopePath,
                                              StorageSnapshotCallback callback) {
    if (scopePath.empty() || !running_.load(std::memory_order_acquire)) {
        return 0;
    }

    const uint64_t requestId = ++lastRequestId_;
    const ffprotocol::RequestStorageSnapshot request{requestId, scopePath};
    const auto payload = ffprotocol::SerializeRequestStorageSnapshot(request);
    if (payload.empty()) {
        return 0;
    }

    {
        std::lock_guard<std::mutex> lock(storageSnapshotCallbackMutex_);
        storageSnapshotCallbacks_[requestId] = std::move(callback);
    }

    const bool sent = WriteCurrentFrame(
        static_cast<uint16_t>(UiMessageType::RequestStorageSnapshot),
        payload.data(), static_cast<uint32_t>(payload.size()));
    if (!sent) {
        std::lock_guard<std::mutex> lock(storageSnapshotCallbackMutex_);
        storageSnapshotCallbacks_.erase(requestId);
        return 0;
    }
    return requestId;
}

} // namespace ffui
