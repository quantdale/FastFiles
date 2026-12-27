#include "BackgroundVolumeCrawler.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <cwctype>
#include <deque>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "ffprotocol/Records.h"
#include "VolumeIdentity.h"

namespace ffengine {

namespace {

constexpr size_t kCrawlBufferSize = 64 * 1024;
constexpr size_t kMftCommitBatchSize = 1024;
constexpr uint32_t kShallowPassMaxDepth = 3;
constexpr size_t kShallowPassMaxDirsPerDrive = 4096;
constexpr size_t kMaxConcurrentDeepDrives = 2;
constexpr auto kProgressPublishInterval = std::chrono::milliseconds(1500);
constexpr auto kPeriodicRefreshInterval = std::chrono::minutes(15);
constexpr auto kFailureBackoffInterval = std::chrono::seconds(5);

struct alignas(FILE_ID_EXTD_DIR_INFO) AlignedFileIdDirBuffer {
    uint8_t bytes[kCrawlBufferSize];
};

// Lock-free yield state mirrored per BackgroundVolumeCrawler instance so hot
// crawl loops never acquire mutex_ to check config generation or per-volume
// pause state.
struct CrawlerYieldAtomics {
    std::atomic<uint64_t> configGeneration{1};
    std::atomic<uint32_t> pausedDriveMask{0};
};

std::mutex& YieldAtomicsRegistryMutex() {
    static auto* mutex = new std::mutex();
    return *mutex;
}

std::unordered_map<const BackgroundVolumeCrawler*, std::shared_ptr<CrawlerYieldAtomics>>& YieldAtomicsRegistry() {
    static auto* registry =
        new std::unordered_map<const BackgroundVolumeCrawler*, std::shared_ptr<CrawlerYieldAtomics>>();
    return *registry;
}

std::shared_ptr<CrawlerYieldAtomics> GetCrawlerYieldAtomics(const BackgroundVolumeCrawler* crawler) {
    std::lock_guard<std::mutex> lock(YieldAtomicsRegistryMutex());
    const auto it = YieldAtomicsRegistry().find(crawler);
    return it != YieldAtomicsRegistry().end() ? it->second : nullptr;
}

uint32_t DriveLetterBit(wchar_t driveLetter) noexcept {
    const wchar_t upper = static_cast<wchar_t>(towupper(driveLetter));
    if (upper < L'A' || upper > L'Z') {
        return 0;
    }
    return 1u << static_cast<unsigned int>(upper - L'A');
}

struct AtomicYieldCheck {
    const std::atomic<bool>* running = nullptr;
    const std::atomic<bool>* privilegedActive = nullptr;
    const std::atomic<bool>* globalPaused = nullptr;
    const CrawlerYieldAtomics* yieldAtomics = nullptr;
    uint64_t expectedGeneration = 0;
    uint32_t driveBit = 0;

    bool operator()() const noexcept {
        if (!running->load(std::memory_order_acquire) ||
            privilegedActive->load(std::memory_order_acquire) ||
            globalPaused->load(std::memory_order_acquire)) {
            return true;
        }
        if (yieldAtomics == nullptr) {
            return false;
        }
        if (yieldAtomics->configGeneration.load(std::memory_order_acquire) != expectedGeneration) {
            return true;
        }
        return driveBit != 0 && (yieldAtomics->pausedDriveMask.load(std::memory_order_acquire) & driveBit) != 0;
    }
};

struct ScopedHandle {
    HANDLE handle = INVALID_HANDLE_VALUE;
    explicit ScopedHandle(HANDLE h) noexcept : handle(h) {}
    ~ScopedHandle() {
        if (handle != INVALID_HANDLE_VALUE && handle != nullptr) {
            CloseHandle(handle);
        }
    }
    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;
    bool valid() const noexcept { return handle != INVALID_HANDLE_VALUE && handle != nullptr; }
};

uint64_t NowAsFileTime() noexcept {
    FILETIME ft{};
    GetSystemTimeAsFileTime(&ft);
    ULARGE_INTEGER value{};
    value.LowPart = ft.dwLowDateTime;
    value.HighPart = ft.dwHighDateTime;
    return value.QuadPart;
}

uint64_t NonNegativeFileTime(const LARGE_INTEGER& value) noexcept {
    return value.QuadPart >= 0 ? static_cast<uint64_t>(value.QuadPart) : 0;
}

std::wstring ExtendedApiPath(const std::wstring& path) {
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

std::wstring JoinChildPath(const std::wstring& parentPath, std::wstring_view childName) {
    std::wstring result;
    const bool hasTrailingSlash = !parentPath.empty() && parentPath.back() == L'\\';
    result.reserve(parentPath.size() + (hasTrailingSlash ? 0 : 1) + childName.size());
    result.append(parentPath);
    if (!hasTrailingSlash) {
        result.push_back(L'\\');
    }
    result.append(childName);
    return result;
}

std::u16string ToU16String(std::wstring_view text) {
    static_assert(sizeof(wchar_t) == sizeof(char16_t), "Windows UTF-16 code units must be 16-bit");
    return std::u16string(reinterpret_cast<const char16_t*>(text.data()), text.size());
}

bool EqualsIgnoreCase(std::wstring_view a, std::wstring_view b) noexcept {
    if (a.size() != b.size()) {
        return false;
    }
    return _wcsnicmp(a.data(), b.data(), a.size()) == 0;
}

bool IsTopLevelSystemExcludedName(std::wstring_view name) noexcept {
    return EqualsIgnoreCase(name, L"$Recycle.Bin") ||
           EqualsIgnoreCase(name, L"System Volume Information");
}

bool HasDescendantIncludeRule(const ffprotocol::VolumeSetting& volume, std::wstring_view dirCanonical) noexcept {
    if (dirCanonical.empty()) {
        return false;
    }
    while (dirCanonical.size() > 3 && (dirCanonical.back() == L'\\' || dirCanonical.back() == L'/')) {
        dirCanonical.remove_suffix(1);
    }
    for (const auto& rule : volume.rules) {
        if (!rule.include) {
            continue;
        }
        std::wstring_view rulePath(rule.path);
        while (rulePath.size() > 3 && (rulePath.back() == L'\\' || rulePath.back() == L'/')) {
            rulePath.remove_suffix(1);
        }
        if (rulePath.size() <= dirCanonical.size()) {
            continue;
        }
        if (_wcsnicmp(rulePath.data(), dirCanonical.data(), dirCanonical.size()) != 0) {
            continue;
        }
        if (dirCanonical.back() == L'\\' || rulePath[dirCanonical.size()] == L'\\' ||
            rulePath[dirCanonical.size()] == L'/') {
            return true;
        }
    }
    return false;
}

// Noisy cache/package subtrees inside %USERPROFILE% are still crawled, just
// deferred to the normal BFS queue so Desktop / Documents / Downloads /
// user projects finish in ~1-2 seconds.
bool IsDeferredPrioritySubdir(std::wstring_view name) noexcept {
    return EqualsIgnoreCase(name, L"AppData") ||
           EqualsIgnoreCase(name, L".cache") ||
           EqualsIgnoreCase(name, L".nuget") ||
           EqualsIgnoreCase(name, L".gradle") ||
           EqualsIgnoreCase(name, L".npm") ||
           EqualsIgnoreCase(name, L".cargo") ||
           EqualsIgnoreCase(name, L"node_modules") ||
           EqualsIgnoreCase(name, L".git") ||
           EqualsIgnoreCase(name, L".venv") ||
           EqualsIgnoreCase(name, L"__pycache__");
}

struct HandleFileMetadata {
    uint64_t fileId = 0;
    uint64_t creationTime = 0;
    uint64_t lastModifiedTime = 0;
    uint64_t lastAccessTime = 0;
    uint32_t attributes = 0;
};

std::optional<HandleFileMetadata> QueryHandleMetadata(HANDLE handle) noexcept {
    HandleFileMetadata meta{};

    FILE_ID_INFO idInfo{};
    if (GetFileInformationByHandleEx(handle, FileIdInfo, &idInfo, sizeof(idInfo))) {
        std::memcpy(&meta.fileId, idInfo.FileId.Identifier, sizeof(meta.fileId));
    }

    FILE_BASIC_INFO basicInfo{};
    if (GetFileInformationByHandleEx(handle, FileBasicInfo, &basicInfo, sizeof(basicInfo))) {
        meta.creationTime = NonNegativeFileTime(basicInfo.CreationTime);
        meta.lastModifiedTime = NonNegativeFileTime(basicInfo.LastWriteTime);
        meta.lastAccessTime = NonNegativeFileTime(basicInfo.LastAccessTime);
        meta.attributes = basicInfo.FileAttributes;
    }

    if (meta.fileId == 0 || meta.attributes == 0) {
        BY_HANDLE_FILE_INFORMATION bhfi{};
        if (GetFileInformationByHandle(handle, &bhfi)) {
            if (meta.fileId == 0) {
                meta.fileId = (static_cast<uint64_t>(bhfi.nFileIndexHigh) << 32) | bhfi.nFileIndexLow;
            }
            if (meta.attributes == 0) {
                meta.attributes = bhfi.dwFileAttributes;
            }
            if (meta.creationTime == 0) {
                ULARGE_INTEGER t{};
                t.LowPart = bhfi.ftCreationTime.dwLowDateTime;
                t.HighPart = bhfi.ftCreationTime.dwHighDateTime;
                meta.creationTime = t.QuadPart;
            }
            if (meta.lastModifiedTime == 0) {
                ULARGE_INTEGER t{};
                t.LowPart = bhfi.ftLastWriteTime.dwLowDateTime;
                t.HighPart = bhfi.ftLastWriteTime.dwHighDateTime;
                meta.lastModifiedTime = t.QuadPart;
            }
            if (meta.lastAccessTime == 0) {
                ULARGE_INTEGER t{};
                t.LowPart = bhfi.ftLastAccessTime.dwLowDateTime;
                t.HighPart = bhfi.ftLastAccessTime.dwHighDateTime;
                meta.lastAccessTime = t.QuadPart;
            }
        }
    }

    if (meta.fileId == 0) {
        return std::nullopt;
    }
    return meta;
}

std::wstring GetUserProfilePath() {
    std::vector<wchar_t> buffer(32768);
    const DWORD length = GetEnvironmentVariableW(
        L"USERPROFILE", buffer.data(), static_cast<DWORD>(buffer.size()));
    if (length == 0 || length >= buffer.size()) {
        return {};
    }
    std::wstring path(buffer.data(), length);
    std::replace(path.begin(), path.end(), L'/', L'\\');
    while (path.size() > 3 && path.back() == L'\\') {
        path.pop_back();
    }
    return path;
}

std::vector<std::wstring> SplitRelativePathComponents(const std::wstring& pathAfterDriveRoot) {
    std::vector<std::wstring> components;
    size_t start = 0;
    while (start < pathAfterDriveRoot.size()) {
        while (start < pathAfterDriveRoot.size() && pathAfterDriveRoot[start] == L'\\') {
            ++start;
        }
        if (start >= pathAfterDriveRoot.size()) {
            break;
        }
        const size_t end = pathAfterDriveRoot.find(L'\\', start);
        if (end == std::wstring::npos) {
            components.push_back(pathAfterDriveRoot.substr(start));
            break;
        }
        components.push_back(pathAfterDriveRoot.substr(start, end - start));
        start = end + 1;
    }
    return components;
}

bool IsUnsupportedFileIdEnumerationError(DWORD error) noexcept {
    return error == ERROR_INVALID_PARAMETER ||
           error == ERROR_NOT_SUPPORTED ||
           error == ERROR_INVALID_FUNCTION;
}

struct CrawlDir {
    std::wstring canonicalPath;
    uint64_t fileId = 0;
    uint32_t depth = 0;
    bool isRoot = false;
};

struct DriveCrawlState {
    wchar_t driveLetter = L'\0';
    ffprotocol::VolumeSetting volumeSetting;
    ffindexstore::VolumeRowId volumeId = 0;
    std::wstring rootCanonical;
    uint64_t rootFileId = 0;
    std::deque<CrawlDir> priorityQueue;
    std::deque<CrawlDir> shallowQueue;
    std::deque<CrawlDir> deepQueue;
    std::unordered_set<uint64_t> visitedDirIds;
    std::vector<ffprotocol::MftRecordV2> batch;
    std::unique_ptr<AlignedFileIdDirBuffer> enumBuffer;
    std::chrono::steady_clock::time_point lastPublish = std::chrono::steady_clock::now();
    bool committedSincePublish = false;
    bool initialized = false;
    bool unsupportedFilesystem = false;
    bool hadBatchFailure = false;
    bool completed = false;
};

using PublishCallbackFn = std::function<void(ffindexstore::VolumeRowId, wchar_t)>;

bool FlushDriveBatch(IndexPipeline& pipeline, DriveCrawlState& state, bool forcePublish,
                     const PublishCallbackFn& publishFn) {
    if (!state.batch.empty()) {
        if (!pipeline.ApplyMftBatch(state.volumeId, state.batch)) {
            state.hadBatchFailure = true;
            state.batch.clear();
            return false;
        }
        state.batch.clear();
        state.committedSincePublish = true;
    }
    const auto now = std::chrono::steady_clock::now();
    if (state.committedSincePublish &&
        (forcePublish || (now - state.lastPublish) >= kProgressPublishInterval)) {
        publishFn(state.volumeId, state.driveLetter);
        state.committedSincePublish = false;
        state.lastPublish = std::chrono::steady_clock::now();
    }
    return true;
}

bool InitDriveState(IndexPipeline& pipeline, DriveCrawlState& state) {
    const auto volumeKey = ResolveVolumeKeyForDriveLetter(state.driveLetter);
    if (!volumeKey) {
        state.completed = true; // volume temporarily unresolvable; skip cleanly
        return true;
    }

    const ffindexstore::VolumeRowId volumeId = pipeline.ResolveVolume(*volumeKey);
    if (volumeId == 0) {
        state.hadBatchFailure = true;
        return false;
    }
    state.volumeId = volumeId;

    pipeline.SetVolumeAvailable(volumeId, true, NowAsFileTime());
    pipeline.SetVolumeRules(volumeId, state.volumeSetting);

    state.rootCanonical.clear();
    state.rootCanonical.push_back(state.driveLetter);
    state.rootCanonical.push_back(L':');
    state.rootCanonical.push_back(L'\\');

    const std::wstring rootApiPath = ExtendedApiPath(state.rootCanonical);
    ScopedHandle rootHandle(CreateFileW(
        rootApiPath.c_str(),
        FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_NO_RECALL,
        nullptr));
    if (!rootHandle.valid()) {
        state.completed = true;
        return true;
    }

    const auto rootMeta = QueryHandleMetadata(rootHandle.handle);
    if (!rootMeta || rootMeta->fileId == 0) {
        state.completed = true;
        return true;
    }

    state.rootFileId = rootMeta->fileId;
    state.batch.reserve(kMftCommitBatchSize);
    state.enumBuffer = std::make_unique<AlignedFileIdDirBuffer>();
    state.lastPublish = std::chrono::steady_clock::now();

    // Explicitly insert the volume root directory entry (frn == parentFrn,
    // name == u".") so Projection::ReconstructPath always reaches root.
    {
        ffprotocol::MftRecordV2 rootRecord{};
        rootRecord.fixed.fileReferenceNumber = state.rootFileId;
        rootRecord.fixed.parentFileReferenceNumber = state.rootFileId;
        rootRecord.fixed.creationTime = rootMeta->creationTime;
        rootRecord.fixed.lastModifiedTime = rootMeta->lastModifiedTime;
        rootRecord.fixed.lastAccessTime = rootMeta->lastAccessTime;
        rootRecord.fixed.sizeBytes = 0;
        rootRecord.fixed.allocatedSizeBytes = 0;
        rootRecord.fixed.fileAttributes = rootMeta->attributes | FILE_ATTRIBUTE_DIRECTORY;
        rootRecord.fileName = u".";
        rootRecord.fixed.fileNameLengthChars = 1;
        state.batch.push_back(std::move(rootRecord));
    }

    // Resolve and insert %USERPROFILE%'s ancestor chain back to the drive root
    // first so user folders (Desktop, Documents, Downloads, Projects) have
    // valid parent chains and become searchable within ~1-2 seconds.
    const std::wstring userProfile = GetUserProfilePath();
    if (userProfile.size() > 3 &&
        static_cast<wchar_t>(towupper(userProfile[0])) == state.driveLetter &&
        userProfile[1] == L':' && userProfile[2] == L'\\' &&
        ffprotocol::IsPathIncluded(state.volumeSetting, userProfile)) {
        const auto components = SplitRelativePathComponents(userProfile.substr(3));
        uint64_t parentId = state.rootFileId;
        std::wstring currentPath = state.rootCanonical;
        bool chainOk = !components.empty();
        for (const auto& component : components) {
            if (component.empty() || component.size() > ffprotocol::kMaxFileNameLengthChars) {
                chainOk = false;
                break;
            }
            const std::wstring nextPath = JoinChildPath(currentPath, component);
            if (!ffprotocol::IsPathIncluded(state.volumeSetting, nextPath)) {
                chainOk = false;
                break;
            }
            const std::wstring apiPath = ExtendedApiPath(nextPath);
            ScopedHandle ancestorHandle(CreateFileW(
                apiPath.c_str(),
                FILE_READ_ATTRIBUTES,
                FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                nullptr,
                OPEN_EXISTING,
                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_NO_RECALL,
                nullptr));
            if (!ancestorHandle.valid()) {
                chainOk = false;
                break;
            }
            const auto ancestorMeta = QueryHandleMetadata(ancestorHandle.handle);
            if (!ancestorMeta ||
                (ancestorMeta->attributes & FILE_ATTRIBUTE_DIRECTORY) == 0 ||
                (ancestorMeta->attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
                chainOk = false;
                break;
            }
            ffprotocol::MftRecordV2 ancestorRecord{};
            ancestorRecord.fixed.fileReferenceNumber = ancestorMeta->fileId;
            ancestorRecord.fixed.parentFileReferenceNumber = parentId;
            ancestorRecord.fixed.creationTime = ancestorMeta->creationTime;
            ancestorRecord.fixed.lastModifiedTime = ancestorMeta->lastModifiedTime;
            ancestorRecord.fixed.lastAccessTime = ancestorMeta->lastAccessTime;
            ancestorRecord.fixed.sizeBytes = 0;
            ancestorRecord.fixed.allocatedSizeBytes = 0;
            ancestorRecord.fixed.fileAttributes = ancestorMeta->attributes | FILE_ATTRIBUTE_DIRECTORY;
            ancestorRecord.fileName = ToU16String(component);
            ancestorRecord.fixed.fileNameLengthChars = static_cast<uint16_t>(ancestorRecord.fileName.size());
            state.batch.push_back(std::move(ancestorRecord));

            parentId = ancestorMeta->fileId;
            currentPath = nextPath;
        }
        if (chainOk && parentId != state.rootFileId && state.visitedDirIds.insert(parentId).second) {
            state.priorityQueue.push_back(CrawlDir{
                currentPath, parentId, static_cast<uint32_t>(components.size()), false});
        }
    }

    state.visitedDirIds.insert(state.rootFileId);
    state.shallowQueue.push_back(CrawlDir{state.rootCanonical, state.rootFileId, 0, true});
    state.initialized = true;
    return true;
}

bool EnumerateOneDir(IndexPipeline& pipeline, DriveCrawlState& state, const CrawlDir& dir,
                     bool fromPriorityQueue, const AtomicYieldCheck& shouldYield,
                     const PublishCallbackFn& publishFn) {
    constexpr size_t kMinRecordBytes = offsetof(FILE_ID_EXTD_DIR_INFO, FileName);
    constexpr size_t kRecordAlign = alignof(FILE_ID_EXTD_DIR_INFO);

    if (shouldYield()) {
        return false;
    }
    const std::wstring apiPath = ExtendedApiPath(dir.canonicalPath);
    ScopedHandle dirHandle(CreateFileW(
        apiPath.c_str(),
        FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr,
        OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_NO_RECALL,
        nullptr));
    if (!dirHandle.valid()) {
        // Gracefully skip ERROR_ACCESS_DENIED, transient sharing/not-found
        // errors, and protected system directories.
        return true;
    }

    for (;;) {
        if (shouldYield()) {
            return false;
        }
        if (!GetFileInformationByHandleEx(dirHandle.handle, FileIdExtdDirectoryInfo,
                                          state.enumBuffer->bytes,
                                          static_cast<DWORD>(kCrawlBufferSize))) {
            const DWORD error = GetLastError();
            if (error == ERROR_NO_MORE_FILES) {
                break;
            }
            if (dir.isRoot && IsUnsupportedFileIdEnumerationError(error)) {
                state.unsupportedFilesystem = true;
            }
            break;
        }

        size_t offset = 0;
        for (;;) {
            if (offset > kCrawlBufferSize || kCrawlBufferSize - offset < kMinRecordBytes) {
                break;
            }
            const auto* info = reinterpret_cast<const FILE_ID_EXTD_DIR_INFO*>(state.enumBuffer->bytes + offset);
            const size_t remainingBytes = kCrawlBufferSize - offset;
            size_t recordLimit = remainingBytes;
            if (info->NextEntryOffset != 0) {
                if (info->NextEntryOffset < kMinRecordBytes ||
                    (info->NextEntryOffset % kRecordAlign) != 0 ||
                    info->NextEntryOffset > remainingBytes) {
                    break;
                }
                recordLimit = info->NextEntryOffset;
            }

            if (info->FileNameLength > 0 &&
                (info->FileNameLength % sizeof(WCHAR)) == 0 &&
                info->FileNameLength <= recordLimit - kMinRecordBytes) {
                const size_t nameChars = info->FileNameLength / sizeof(WCHAR);
                const WCHAR* namePtr = info->FileName;
                uint64_t childFileId = 0;
                uint64_t childFileIdHigh = 0;
                std::memcpy(&childFileId, info->FileId.Identifier, sizeof(childFileId));
                std::memcpy(&childFileIdHigh, info->FileId.Identifier + sizeof(childFileId), sizeof(childFileIdHigh));
                const bool isDotOrDotDot =
                    (nameChars == 1 && namePtr[0] == L'.') ||
                    (nameChars == 2 && namePtr[0] == L'.' && namePtr[1] == L'.');

                if (!isDotOrDotDot && childFileId != 0 && childFileIdHigh == 0 &&
                    nameChars <= ffprotocol::kMaxFileNameLengthChars) {
                    const std::wstring_view nameView(namePtr, nameChars);
                    const bool isDirectory = (info->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
                    const bool isReparsePoint = (info->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;

                    bool excluded = dir.isRoot && IsTopLevelSystemExcludedName(nameView);
                    bool traverseOnlyForIncludeOverride = false;
                    std::wstring childCanonical;
                    if (!excluded && (isDirectory || !state.volumeSetting.rules.empty())) {
                        childCanonical = JoinChildPath(dir.canonicalPath, nameView);
                        if (!ffprotocol::IsPathIncluded(state.volumeSetting, childCanonical)) {
                            excluded = true;
                            if (isDirectory && !isReparsePoint &&
                                HasDescendantIncludeRule(state.volumeSetting, childCanonical)) {
                                traverseOnlyForIncludeOverride = true;
                            }
                        }
                    }

                    if (!excluded || traverseOnlyForIncludeOverride) {
                        ffprotocol::MftRecordV2 record{};
                        record.fixed.fileReferenceNumber = childFileId;
                        record.fixed.parentFileReferenceNumber = dir.fileId;
                        record.fixed.creationTime = NonNegativeFileTime(info->CreationTime);
                        record.fixed.lastModifiedTime = NonNegativeFileTime(info->LastWriteTime);
                        record.fixed.lastAccessTime = NonNegativeFileTime(info->LastAccessTime);
                        record.fixed.sizeBytes = isDirectory ? 0 : NonNegativeFileTime(info->EndOfFile);
                        record.fixed.allocatedSizeBytes = isDirectory ? 0 : NonNegativeFileTime(info->AllocationSize);
                        record.fixed.fileAttributes = info->FileAttributes;
                        record.fileName = ToU16String(nameView);
                        record.fixed.fileNameLengthChars = static_cast<uint16_t>(nameChars);
                        state.batch.push_back(std::move(record));

                        if (isDirectory && !isReparsePoint && state.visitedDirIds.insert(childFileId).second) {
                            if (childCanonical.empty()) {
                                childCanonical = JoinChildPath(dir.canonicalPath, nameView);
                            }
                            const uint32_t nextDepth = dir.depth + 1;
                            if (fromPriorityQueue && !IsDeferredPrioritySubdir(nameView)) {
                                state.priorityQueue.push_back(
                                    CrawlDir{std::move(childCanonical), childFileId, nextDepth, false});
                            } else if (!IsDeferredPrioritySubdir(nameView) && nextDepth <= kShallowPassMaxDepth) {
                                state.shallowQueue.push_back(
                                    CrawlDir{std::move(childCanonical), childFileId, nextDepth, false});
                            } else {
                                state.deepQueue.push_back(
                                    CrawlDir{std::move(childCanonical), childFileId, nextDepth, false});
                            }
                        }

                        if (state.batch.size() >= kMftCommitBatchSize) {
                            if (!FlushDriveBatch(pipeline, state, false, publishFn)) {
                                return false;
                            }
                        }
                    }
                }
            }

            if (info->NextEntryOffset == 0) {
                break;
            }
            offset += info->NextEntryOffset;
        }
    }
    return true;
}

bool RunShallowAndPriorityPass(IndexPipeline& pipeline, DriveCrawlState& state,
                               const AtomicYieldCheck& shouldYield,
                               const PublishCallbackFn& publishFn) {
    if (!state.initialized || state.completed || state.unsupportedFilesystem) {
        return true;
    }

    // 1. Enumerate the drive root (depth 0) first so root children appear immediately.
    if (!state.shallowQueue.empty() && state.shallowQueue.front().isRoot) {
        CrawlDir rootDir = std::move(state.shallowQueue.front());
        state.shallowQueue.pop_front();
        if (!EnumerateOneDir(pipeline, state, rootDir, false, shouldYield, publishFn)) {
            return false;
        }
        if (state.unsupportedFilesystem) {
            state.completed = true;
            return true;
        }
        if (!FlushDriveBatch(pipeline, state, false, publishFn)) {
            return false;
        }
    }

    // 2. Drain the %USERPROFILE% priority queue (if any) and publish right away.
    const bool hadPriorityWork = !state.priorityQueue.empty();
    while (!state.priorityQueue.empty()) {
        if (shouldYield()) {
            return false;
        }
        CrawlDir current = std::move(state.priorityQueue.front());
        state.priorityQueue.pop_front();
        if (!EnumerateOneDir(pipeline, state, current, true, shouldYield, publishFn)) {
            return false;
        }
    }
    if (hadPriorityWork) {
        if (!FlushDriveBatch(pipeline, state, true, publishFn)) {
            return false;
        }
    }

    // 3. Crawl top levels (depth 1..kShallowPassMaxDepth) bounded by a quick
    //    per-drive cap so ALL enabled fixed drives become indexed and
    //    searchable within seconds before any deep pass begins.
    size_t shallowDirsCrawled = 0;
    while (!state.shallowQueue.empty() && shallowDirsCrawled < kShallowPassMaxDirsPerDrive) {
        if (shouldYield()) {
            return false;
        }
        CrawlDir current = std::move(state.shallowQueue.front());
        state.shallowQueue.pop_front();
        ++shallowDirsCrawled;
        if (!EnumerateOneDir(pipeline, state, current, false, shouldYield, publishFn)) {
            return false;
        }
    }
    // Move any remaining shallow-queue directories to the front of deepQueue so
    // nothing is skipped when Phase 2 runs.
    while (!state.shallowQueue.empty()) {
        state.deepQueue.push_front(std::move(state.shallowQueue.back()));
        state.shallowQueue.pop_back();
    }

    if (!FlushDriveBatch(pipeline, state, true, publishFn)) {
        return false;
    }
    if (state.deepQueue.empty()) {
        pipeline.MarkScanComplete(state.volumeId);
        publishFn(state.volumeId, state.driveLetter);
        state.completed = true;
    }
    return true;
}

bool RunDeepPass(IndexPipeline& pipeline, DriveCrawlState& state,
                 const AtomicYieldCheck& shouldYield,
                 const PublishCallbackFn& publishFn) {
    if (!state.initialized || state.completed || state.unsupportedFilesystem) {
        return true;
    }
    while (!state.deepQueue.empty()) {
        if (shouldYield()) {
            return false;
        }
        CrawlDir current = std::move(state.deepQueue.front());
        state.deepQueue.pop_front();
        if (!EnumerateOneDir(pipeline, state, current, false, shouldYield, publishFn)) {
            return false;
        }
    }
    if (shouldYield()) {
        return false;
    }
    if (!FlushDriveBatch(pipeline, state, false, publishFn)) {
        return false;
    }
    if (!state.hadBatchFailure) {
        pipeline.MarkScanComplete(state.volumeId);
    }
    publishFn(state.volumeId, state.driveLetter);
    state.completed = true;
    return true;
}

} // namespace

BackgroundVolumeCrawler::BackgroundVolumeCrawler(IndexPipeline& pipeline)
    : pipeline_(pipeline) {
    std::lock_guard<std::mutex> lock(YieldAtomicsRegistryMutex());
    YieldAtomicsRegistry()[this] = std::make_shared<CrawlerYieldAtomics>();
}

BackgroundVolumeCrawler::~BackgroundVolumeCrawler() {
    Stop();
    std::lock_guard<std::mutex> lock(YieldAtomicsRegistryMutex());
    YieldAtomicsRegistry().erase(this);
}

void BackgroundVolumeCrawler::SetProgressPublishCallback(ProgressPublishCallback callback) {
    std::lock_guard<std::mutex> lock(mutex_);
    onProgressPublish_ = std::move(callback);
}

void BackgroundVolumeCrawler::Start() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (running_.load(std::memory_order_acquire)) {
            return;
        }
        if (!settingsLoaded_) {
            configuredVolumes_ = ffprotocol::LoadSettings(false).indexing;
            settingsLoaded_ = true;
        }
        crawlPending_ = true;
        running_.store(true, std::memory_order_release);
    }
    workerThread_ = std::thread(&BackgroundVolumeCrawler::WorkerLoop, this);
}

void BackgroundVolumeCrawler::Stop() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!running_.exchange(false, std::memory_order_acq_rel)) {
            return;
        }
    }
    cv_.notify_all();
    if (workerThread_.joinable()) {
        workerThread_.join();
    }
}

void BackgroundVolumeCrawler::PauseForPrivilegedService(bool privilegedActive) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        const bool previouslyActive = privilegedActive_.exchange(privilegedActive, std::memory_order_acq_rel);
        if (previouslyActive && !privilegedActive) {
            crawlPending_ = true;
        }
    }
    cv_.notify_all();
}

void BackgroundVolumeCrawler::SetIndexingPaused(uint8_t scope, bool paused) {
    const auto yieldAtomics = GetCrawlerYieldAtomics(this);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (scope == 0) {
            globalPaused_.store(paused, std::memory_order_release);
            if (!paused) {
                pausedVolumes_.clear();
                if (yieldAtomics != nullptr) {
                    yieldAtomics->pausedDriveMask.store(0, std::memory_order_release);
                }
                crawlPending_ = true;
            }
        } else {
            const wchar_t letter = static_cast<wchar_t>(towupper(static_cast<wchar_t>(scope)));
            if (letter < L'A' || letter > L'Z') {
                return;
            }
            const uint32_t bit = DriveLetterBit(letter);
            if (paused) {
                pausedVolumes_.insert(letter);
                if (yieldAtomics != nullptr) {
                    yieldAtomics->pausedDriveMask.fetch_or(bit, std::memory_order_release);
                }
            } else {
                pausedVolumes_.erase(letter);
                if (yieldAtomics != nullptr) {
                    yieldAtomics->pausedDriveMask.fetch_and(~bit, std::memory_order_release);
                }
                crawlPending_ = true;
            }
        }
    }
    cv_.notify_all();
}

void BackgroundVolumeCrawler::ReloadSettings() {
    ReloadSettings(ffprotocol::LoadSettings(false).indexing);
}

void BackgroundVolumeCrawler::ReloadSettings(std::vector<ffprotocol::VolumeSetting> volumes) {
    const auto yieldAtomics = GetCrawlerYieldAtomics(this);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        configuredVolumes_ = std::move(volumes);
        settingsLoaded_ = true;
        ++configGeneration_;
        if (yieldAtomics != nullptr) {
            yieldAtomics->configGeneration.store(configGeneration_, std::memory_order_release);
        }
        crawlPending_ = true;
    }
    cv_.notify_all();
}

bool BackgroundVolumeCrawler::IsVolumePausedLocked(wchar_t driveLetter) const {
    if (globalPaused_.load(std::memory_order_acquire)) {
        return true;
    }
    return pausedVolumes_.find(static_cast<wchar_t>(towupper(driveLetter))) != pausedVolumes_.end();
}

bool BackgroundVolumeCrawler::ShouldYield(wchar_t driveLetter, uint64_t expectedConfigGeneration) const {
    if (!running_.load(std::memory_order_acquire) ||
        privilegedActive_.load(std::memory_order_acquire) ||
        globalPaused_.load(std::memory_order_acquire)) {
        return true;
    }
    if (const auto yieldAtomics = GetCrawlerYieldAtomics(this); yieldAtomics != nullptr) {
        if (yieldAtomics->configGeneration.load(std::memory_order_acquire) != expectedConfigGeneration) {
            return true;
        }
        const uint32_t bit = DriveLetterBit(driveLetter);
        return bit != 0 && (yieldAtomics->pausedDriveMask.load(std::memory_order_acquire) & bit) != 0;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (configGeneration_ != expectedConfigGeneration) {
        return true;
    }
    return IsVolumePausedLocked(driveLetter);
}

void BackgroundVolumeCrawler::PublishProgress(ffindexstore::VolumeRowId volumeId, wchar_t driveLetter) {
    ProgressPublishCallback callback;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        callback = onProgressPublish_;
    }
    if (!callback || !running_.load(std::memory_order_acquire) ||
        privilegedActive_.load(std::memory_order_acquire)) {
        return;
    }
    std::wstring prefix;
    prefix.push_back(driveLetter);
    prefix.push_back(L':');
    callback(volumeId, pipeline_.ExportDirectorySnapshotBoundedPooled(
                           volumeId, prefix, IndexPipeline::kInitialIndexedExportDirectories));
}

void BackgroundVolumeCrawler::WorkerLoop() {
    // Keep degraded background indexing unobtrusive relative to foreground UI
    // rendering and interactive directory browsing.
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);

    while (running_.load(std::memory_order_acquire)) {
        std::vector<ffprotocol::VolumeSetting> volumesSnapshot;
        uint64_t generation = 0;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this] {
                return !running_.load(std::memory_order_acquire) ||
                       (!privilegedActive_.load(std::memory_order_acquire) &&
                        !globalPaused_.load(std::memory_order_acquire) &&
                        crawlPending_);
            });
            if (!running_.load(std::memory_order_acquire)) {
                break;
            }
            volumesSnapshot = configuredVolumes_;
            generation = configGeneration_;
            crawlPending_ = false;
        }

        // Enumerate enabled local fixed drives, placing the drive containing
        // %USERPROFILE% first so user folders are indexed immediately.
        const std::wstring userProfile = GetUserProfilePath();
        const wchar_t userProfileDrive = (userProfile.size() >= 2 && userProfile[1] == L':')
            ? static_cast<wchar_t>(towupper(userProfile[0]))
            : L'\0';

        struct DriveTarget {
            wchar_t letter = L'\0';
            ffprotocol::VolumeSetting setting;
        };
        std::vector<DriveTarget> targets;
        const DWORD driveMask = GetLogicalDrives();
        for (wchar_t letter = L'A'; letter <= L'Z'; ++letter) {
            const DWORD bit = 1u << static_cast<unsigned int>(letter - L'A');
            if ((driveMask & bit) == 0) {
                continue;
            }
            const wchar_t rootPath[] = {letter, L':', L'\\', L'\0'};
            if (GetDriveTypeW(rootPath) != DRIVE_FIXED) {
                continue;
            }
            const auto configured = std::find_if(
                volumesSnapshot.begin(), volumesSnapshot.end(), [letter](const auto& volume) {
                    return !volume.key.empty() && static_cast<wchar_t>(towupper(volume.key.front())) == letter;
                });
            if (configured == volumesSnapshot.end() || !configured->enabled) {
                continue;
            }
            targets.push_back(DriveTarget{letter, *configured});
        }

        if (userProfileDrive != L'\0' && targets.size() > 1) {
            std::stable_partition(targets.begin(), targets.end(), [userProfileDrive](const DriveTarget& target) {
                return target.letter == userProfileDrive;
            });
        }

        bool interrupted = false;
        bool hadFailure = false;
        const auto yieldAtomics = GetCrawlerYieldAtomics(this);
        const auto isGlobalYield = [this, generation, &yieldAtomics]() -> bool {
            if (!running_.load(std::memory_order_acquire) ||
                privilegedActive_.load(std::memory_order_acquire) ||
                globalPaused_.load(std::memory_order_acquire)) {
                return true;
            }
            if (yieldAtomics != nullptr) {
                return yieldAtomics->configGeneration.load(std::memory_order_acquire) != generation;
            }
            std::lock_guard<std::mutex> lock(mutex_);
            return configGeneration_ != generation;
        };
        const auto makeDriveYieldCheck = [this, generation, &yieldAtomics](wchar_t letter) noexcept {
            return AtomicYieldCheck{
                &running_, &privilegedActive_, &globalPaused_,
                yieldAtomics.get(), generation, DriveLetterBit(letter)};
        };
        const PublishCallbackFn publishFn = [this](ffindexstore::VolumeRowId volumeId, wchar_t driveLetter) {
            PublishProgress(volumeId, driveLetter);
        };

        // Speed Track P2 (Multi-Drive Fairness):
        // Phase 1 crawls %USERPROFILE% priority + top levels (depth 0..3) across
        // ALL enabled fixed drives (C:, D:, ...) so every drive becomes indexed
        // and searchable right away before any deep crawl begins.
        std::vector<DriveCrawlState> driveStates;
        driveStates.reserve(targets.size());
        for (const auto& target : targets) {
            DriveCrawlState state;
            state.driveLetter = target.letter;
            state.volumeSetting = target.setting;
            driveStates.push_back(std::move(state));
        }

        for (auto& state : driveStates) {
            if (ShouldYield(state.driveLetter, generation)) {
                if (isGlobalYield()) {
                    interrupted = true;
                    break;
                }
                continue; // individually paused volume
            }
            if (!InitDriveState(pipeline_, state)) {
                hadFailure = true;
                break;
            }
            const AtomicYieldCheck shouldYieldDrive = makeDriveYieldCheck(state.driveLetter);
            if (!RunShallowAndPriorityPass(pipeline_, state, shouldYieldDrive, publishFn)) {
                if (state.hadBatchFailure) {
                    hadFailure = true;
                    break;
                }
                if (isGlobalYield()) {
                    interrupted = true;
                    break;
                }
                // Per-volume pause: move on to the remaining enabled drives.
                continue;
            }
        }

        // Phase 2: drain remaining deep subtrees across all enabled fixed drives
        // using bounded concurrency (up to kMaxConcurrentDeepDrives = 2 drives
        // concurrently) so C: and D: finish in parallel without starving one
        // another. All helper threads are deterministically joined before loop
        // iteration ends.
        if (!interrupted && !hadFailure) {
            std::vector<size_t> remainingIndices;
            remainingIndices.reserve(driveStates.size());
            for (size_t i = 0; i < driveStates.size(); ++i) {
                const auto& st = driveStates[i];
                if (st.initialized && !st.completed && !st.unsupportedFilesystem && !st.deepQueue.empty()) {
                    remainingIndices.push_back(i);
                }
            }

            if (!remainingIndices.empty()) {
                std::atomic<size_t> nextWork{0};
                std::atomic<bool> deepGlobalYield{false};
                std::atomic<bool> deepFailure{false};

                const auto runDeepWorker = [&](bool isHelperThread) {
                    if (isHelperThread) {
                        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
                    }
                    for (;;) {
                        if (deepGlobalYield.load(std::memory_order_acquire) ||
                            deepFailure.load(std::memory_order_acquire)) {
                            return;
                        }
                        const size_t workIdx = nextWork.fetch_add(1, std::memory_order_acq_rel);
                        if (workIdx >= remainingIndices.size()) {
                            return;
                        }
                        DriveCrawlState& state = driveStates[remainingIndices[workIdx]];
                        if (ShouldYield(state.driveLetter, generation)) {
                            if (isGlobalYield()) {
                                deepGlobalYield.store(true, std::memory_order_release);
                                return;
                            }
                            continue; // individually paused volume
                        }
                        const AtomicYieldCheck shouldYieldDrive = makeDriveYieldCheck(state.driveLetter);
                        if (!RunDeepPass(pipeline_, state, shouldYieldDrive, publishFn)) {
                            if (state.hadBatchFailure) {
                                deepFailure.store(true, std::memory_order_release);
                                return;
                            }
                            if (isGlobalYield()) {
                                deepGlobalYield.store(true, std::memory_order_release);
                                return;
                            }
                            // Per-volume pause: continue to next drive.
                        }
                    }
                };

                const size_t workerCount = (std::min)(remainingIndices.size(), kMaxConcurrentDeepDrives);
                std::vector<std::thread> helperThreads;
                if (workerCount > 1) {
                    helperThreads.reserve(workerCount - 1);
                    for (size_t t = 1; t < workerCount; ++t) {
                        helperThreads.emplace_back([&runDeepWorker]() { runDeepWorker(true); });
                    }
                }
                runDeepWorker(false);
                for (auto& helper : helperThreads) {
                    if (helper.joinable()) {
                        helper.join();
                    }
                }

                if (deepFailure.load(std::memory_order_acquire)) {
                    hadFailure = true;
                } else if (deepGlobalYield.load(std::memory_order_acquire)) {
                    interrupted = true;
                }
            }
        }

        if (!running_.load(std::memory_order_acquire)) {
            break;
        }

        if (hadFailure) {
            std::unique_lock<std::mutex> lock(mutex_);
            const auto wakeAt = std::chrono::steady_clock::now() + kFailureBackoffInterval;
            cv_.wait_until(lock, wakeAt, [this, generation] {
                return !running_.load(std::memory_order_acquire) ||
                       configGeneration_ != generation;
            });
            if (running_.load(std::memory_order_acquire)) {
                crawlPending_ = true;
            }
            continue;
        }

        if (interrupted) {
            // Re-arm so once privileged service disconnects or pause clears,
            // the interrupted pass resumes promptly.
            std::lock_guard<std::mutex> lock(mutex_);
            if (running_.load(std::memory_order_acquire)) {
                crawlPending_ = true;
            }
            continue;
        }

        // Completed a full pass over all enabled fixed drives. Park until
        // settings change, privileged service toggles, shutdown, or the
        // periodic refresh cadence expires.
        std::unique_lock<std::mutex> lock(mutex_);
        const auto wakeAt = std::chrono::steady_clock::now() + kPeriodicRefreshInterval;
        const bool wokeEarly = cv_.wait_until(lock, wakeAt, [this, generation] {
            return !running_.load(std::memory_order_acquire) ||
                   configGeneration_ != generation ||
                   crawlPending_;
        });
        if (!wokeEarly && running_.load(std::memory_order_acquire) &&
            !privilegedActive_.load(std::memory_order_acquire)) {
            crawlPending_ = true;
        }
    }
}

BackgroundVolumeCrawler::CrawlOutcome BackgroundVolumeCrawler::CrawlVolume(
    wchar_t driveLetter, const ffprotocol::VolumeSetting& volumeSetting,
    uint64_t expectedConfigGeneration) {
    DriveCrawlState state;
    state.driveLetter = driveLetter;
    state.volumeSetting = volumeSetting;
    if (!InitDriveState(pipeline_, state)) {
        return CrawlOutcome::Failed;
    }
    if (state.completed) {
        return CrawlOutcome::Completed;
    }
    const auto yieldAtomics = GetCrawlerYieldAtomics(this);
    const AtomicYieldCheck shouldYieldDrive{
        &running_, &privilegedActive_, &globalPaused_,
        yieldAtomics.get(), expectedConfigGeneration, DriveLetterBit(driveLetter)};
    const PublishCallbackFn publishFn = [this](ffindexstore::VolumeRowId volumeId, wchar_t letter) {
        PublishProgress(volumeId, letter);
    };
    if (!RunShallowAndPriorityPass(pipeline_, state, shouldYieldDrive, publishFn)) {
        return state.hadBatchFailure ? CrawlOutcome::Failed : CrawlOutcome::Yielded;
    }
    if (!RunDeepPass(pipeline_, state, shouldYieldDrive, publishFn)) {
        return state.hadBatchFailure ? CrawlOutcome::Failed : CrawlOutcome::Yielded;
    }
    return CrawlOutcome::Completed;
}

} // namespace ffengine
