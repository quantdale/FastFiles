#include "ParallelStorageScanner.h"

#include "ExtendedPath.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cwctype>
#include <deque>
#include <limits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ffui {
namespace {

constexpr DWORD kAttrRecallOnOpen = 0x00040000u;
constexpr DWORD kAttrRecallOnDataAccess = 0x00400000u;
constexpr DWORD kAttrCloudPlaceholderMask =
    FILE_ATTRIBUTE_OFFLINE | kAttrRecallOnOpen | kAttrRecallOnDataAccess;
constexpr DWORD kAttrSparseOrCompressedMask =
    FILE_ATTRIBUTE_SPARSE_FILE | FILE_ATTRIBUTE_COMPRESSED;

constexpr size_t kEnumBufferSize = 64u * 1024u;
static_assert(alignof(uint64_t) >= alignof(FILE_FULL_DIR_INFO),
              "Directory enumeration buffer must satisfy FILE_FULL_DIR_INFO alignment");
static_assert(kEnumBufferSize % sizeof(uint64_t) == 0,
              "Directory enumeration buffer size must be a multiple of 8 bytes");
static_assert(kEnumBufferSize <= static_cast<size_t>((std::numeric_limits<DWORD>::max)()),
              "Directory enumeration buffer size must fit in DWORD");
constexpr size_t kChunkShift = 10u; // 1024 directories per chunk
constexpr size_t kChunkSize = 1u << kChunkShift;
constexpr size_t kMaxChunks = 4096u; // up to 4,194,304 directories

std::wstring NormalizeScanRoot(const std::wstring& rawPath) {
    std::wstring path = StripExtendedLengthPrefix(rawPath);
    while (!path.empty() && (path.back() == L' ' || path.back() == L'\t')) {
        path.pop_back();
    }
    if (path.empty()) {
        return {};
    }
    std::replace(path.begin(), path.end(), L'/', L'\\');

    // Bare drive letter like "C:" -> "C:\\".
    if (path.size() == 2 && std::iswalpha(path[0]) != 0 && path[1] == L':') {
        path.push_back(L'\\');
        return path;
    }

    // Preserve root trailing backslash for "C:\\" or UNC root "\\\\server\\share\\".
    if (path.size() == 3 && std::iswalpha(path[0]) != 0 && path[1] == L':' && path[2] == L'\\') {
        return path;
    }

    // Trim redundant trailing backslashes on non-root subdirectories.
    while (path.size() > 3 && path.back() == L'\\') {
        path.pop_back();
    }
    return path;
}

std::wstring RootDisplayName(const std::wstring& normalizedRoot) {
    if (normalizedRoot.size() <= 3 && normalizedRoot.size() >= 2 && normalizedRoot[1] == L':') {
        return normalizedRoot;
    }
    const size_t slash = normalizedRoot.find_last_of(L'\\');
    if (slash == std::wstring::npos || slash + 1 >= normalizedRoot.size()) {
        return normalizedRoot;
    }
    return normalizedRoot.substr(slash + 1);
}

std::wstring JoinChildPath(const std::wstring& dirPath, std::wstring_view childName) {
    std::wstring result;
    const bool needsSep = !dirPath.empty() && dirPath.back() != L'\\';
    result.reserve(dirPath.size() + (needsSep ? 1u : 0u) + childName.size());
    result.assign(dirPath);
    if (needsSep) {
        result.push_back(L'\\');
    }
    result.append(childName);
    return result;
}

bool IsDotOrDotDot(std::wstring_view name) noexcept {
    if (name.size() == 1 && name[0] == L'.') {
        return true;
    }
    if (name.size() == 2 && name[0] == L'.' && name[1] == L'.') {
        return true;
    }
    return false;
}

bool ShouldFallbackToFindFirst(DWORD err) noexcept {
    return err == ERROR_INVALID_PARAMETER ||
           err == ERROR_INVALID_FUNCTION ||
           err == ERROR_NOT_SUPPORTED ||
           err == ERROR_CALL_NOT_IMPLEMENTED ||
           err == ERROR_BAD_NET_RESP;
}

uint8_t ComputeEntryFlags(DWORD attrs, bool isDir, bool allocatedKnown) noexcept {
    uint8_t flags = 0;
    if (isDir) {
        flags |= kStorageFlagDir;
    }
    if ((attrs & kAttrCloudPlaceholderMask) != 0) {
        flags |= kStorageFlagCloudPlaceholder;
    }
    if (allocatedKnown) {
        flags |= kStorageFlagAllocatedKnown;
    }
    if ((attrs & kAttrSparseOrCompressedMask) != 0) {
        flags |= kStorageFlagSparseOrCompressed;
    }
    return flags;
}

struct TransparentWStringHash {
    using is_transparent = void;
    size_t operator()(std::wstring_view sv) const noexcept {
        size_t h = 14695981039346656037ULL;
        for (wchar_t ch : sv) {
            h ^= static_cast<size_t>(static_cast<uint16_t>(ch));
            h *= 1099511628211ULL;
        }
        return h;
    }
};

struct TransparentWStringEqual {
    using is_transparent = void;
    bool operator()(std::wstring_view a, std::wstring_view b) const noexcept {
        return a == b;
    }
};

struct InternedExt {
    uint16_t extId = 0;
    uint8_t categoryIndex = kStorageCategoryOther;
};

inline bool ExtractLowerExtToStack(std::wstring_view fileName, wchar_t (&buf)[32], size_t& outLen) noexcept {
    if (fileName.empty()) {
        return false;
    }
    const size_t dot = fileName.rfind(L'.');
    if (dot == std::wstring_view::npos || dot == 0 || dot + 1u >= fileName.size()) {
        return false;
    }
    const size_t extLen = fileName.size() - dot;
    if (extLen > 24u) {
        return false;
    }
    const wchar_t* src = fileName.data() + dot;
    for (size_t i = 0; i < extLen; ++i) {
        wchar_t ch = src[i];
        if (ch == L'\\' || ch == L'/' || ch == L' ') {
            return false;
        }
        if (ch >= L'A' && ch <= L'Z') {
            ch = static_cast<wchar_t>(ch + (L'a' - L'A'));
        } else if (static_cast<uint16_t>(ch) >= 128u) {
            ch = static_cast<wchar_t>(std::towlower(static_cast<wint_t>(ch)));
        }
        buf[i] = ch;
    }
    outLen = extLen;
    return true;
}

struct ScannedEntry {
    uint32_t nameOffset = 0;
    uint16_t nameLen = 0;
    uint8_t flags = 0;
    uint8_t reserved = 0;
    uint64_t logicalBytes = 0;
    uint64_t allocatedBytes = 0;
    uint64_t modifiedTime = 0;
    uint32_t childDirId = UINT32_MAX; // valid when (flags & kStorageFlagDir) != 0
};

struct ScannedDirectory {
    std::vector<wchar_t> namePool;
    std::vector<ScannedEntry> entries;
    bool partial = false;
    std::atomic<bool> scanned{false};
};

struct DirChunk {
    std::array<ScannedDirectory, kChunkSize> items{};
};

struct WorkItem {
    uint32_t dirId = 0;
    std::wstring path;
};

struct WorkerQueue {
    std::mutex mutex;
    std::deque<WorkItem> items;
};

} // namespace

struct ParallelStorageScanner::Session {
    std::wstring rootPath;
    ScanOptions options{};
    ProgressCallback callback;
    uint32_t workerCount = 4;

    std::atomic<bool> cancelled{false};
    std::atomic<bool> scanning{true};
    std::atomic<bool> anyPartial{false};
    std::atomic<uint64_t> filesScanned{0};
    std::atomic<uint64_t> foldersScanned{0};
    std::atomic<uint64_t> bytesScanned{0};

    std::atomic<int64_t> outstandingTasks{0};
    std::atomic<uint64_t> workGeneration{0};
    std::atomic<uint32_t> sleepingWorkers{0};

    std::mutex coordMutex;
    std::condition_variable workCv;
    std::condition_variable progressCv;
    bool done = false;

    std::vector<std::unique_ptr<WorkerQueue>> workerQueues;

    // Lock-free readable chunked directory pool (mutations only append under poolMutex).
    std::mutex poolMutex;
    std::array<std::atomic<DirChunk*>, kMaxChunks> chunks{};
    std::vector<std::unique_ptr<DirChunk>> ownedChunks;
    std::atomic<uint32_t> allocatedDirs{0};

    std::chrono::steady_clock::time_point startTime;

    uint32_t AllocateDirRange(uint32_t count) {
        if (count == 0) {
            return UINT32_MAX;
        }
        std::lock_guard<std::mutex> lock(poolMutex);
        const uint32_t current = allocatedDirs.load(std::memory_order_relaxed);
        constexpr uint32_t kMaxDirs = static_cast<uint32_t>(kMaxChunks * kChunkSize);
        if (current >= kMaxDirs || count > kMaxDirs - current) {
            anyPartial.store(true, std::memory_order_relaxed);
            return UINT32_MAX;
        }
        const uint32_t firstId = current;
        const uint32_t lastId = current + count - 1u;
        const size_t firstChunk = static_cast<size_t>(firstId >> kChunkShift);
        const size_t lastChunk = static_cast<size_t>(lastId >> kChunkShift);
        for (size_t c = firstChunk; c <= lastChunk; ++c) {
            if (chunks[c].load(std::memory_order_relaxed) == nullptr) {
                auto chunk = std::make_unique<DirChunk>();
                DirChunk* raw = chunk.get();
                ownedChunks.push_back(std::move(chunk));
                chunks[c].store(raw, std::memory_order_release);
            }
        }
        allocatedDirs.store(current + count, std::memory_order_release);
        return firstId;
    }

    ScannedDirectory* GetDir(uint32_t dirId) const noexcept {
        const size_t chunkIdx = static_cast<size_t>(dirId >> kChunkShift);
        if (chunkIdx >= kMaxChunks) {
            return nullptr;
        }
        DirChunk* chunk = chunks[chunkIdx].load(std::memory_order_acquire);
        if (chunk == nullptr) {
            return nullptr;
        }
        return &chunk->items[static_cast<size_t>(dirId & (kChunkSize - 1u))];
    }

    bool TryPopWork(uint32_t workerIdx, WorkItem& out) {
        // 1. LIFO pop from own deque for depth-first cache locality and bounded queue RAM.
        {
            WorkerQueue& own = *workerQueues[workerIdx];
            std::lock_guard<std::mutex> lock(own.mutex);
            if (!own.items.empty()) {
                out = std::move(own.items.back());
                own.items.pop_back();
                return true;
            }
        }

        // 2. FIFO steal from other workers (grabs shallower subtrees for better balance).
        for (uint32_t offset = 1; offset < workerCount; ++offset) {
            const uint32_t victimIdx = (workerIdx + offset) % workerCount;
            WorkerQueue& victim = *workerQueues[victimIdx];
            std::unique_lock<std::mutex> lock(victim.mutex, std::try_to_lock);
            if (lock.owns_lock() && !victim.items.empty()) {
                out = std::move(victim.items.front());
                victim.items.pop_front();
                return true;
            }
        }

        // 3. Blocking steal pass in case a victim mutex was momentarily contended.
        for (uint32_t offset = 1; offset < workerCount; ++offset) {
            const uint32_t victimIdx = (workerIdx + offset) % workerCount;
            WorkerQueue& victim = *workerQueues[victimIdx];
            std::lock_guard<std::mutex> lock(victim.mutex);
            if (!victim.items.empty()) {
                out = std::move(victim.items.front());
                victim.items.pop_front();
                return true;
            }
        }
        return false;
    }

    void ScanDirectoryFallback(const std::wstring& dirPath,
                               std::vector<wchar_t>& localNames,
                               std::vector<ScannedEntry>& localEntries,
                               bool& outPartial) {
        std::wstring pattern = ExtendedLengthPath(dirPath);
        if (!pattern.empty() && pattern.back() != L'\\') {
            pattern.push_back(L'\\');
        }
        pattern.push_back(L'*');

        WIN32_FIND_DATAW ffd{};
        HANDLE hFind = FindFirstFileExW(
            pattern.c_str(),
            FindExInfoBasic,
            &ffd,
            FindExSearchNameMatch,
            nullptr,
            FIND_FIRST_EX_LARGE_FETCH);
        if (hFind == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            if (err != ERROR_FILE_NOT_FOUND && err != ERROR_NO_MORE_FILES) {
                outPartial = true;
            }
            return;
        }

        do {
            if (cancelled.load(std::memory_order_relaxed)) {
                break;
            }
            const std::wstring_view name(ffd.cFileName);
            if (name.empty() || IsDotOrDotDot(name)) {
                continue;
            }
            const DWORD attrs = ffd.dwFileAttributes;
            const bool isDir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
            const bool isReparse = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;

            // Skip reparse-point subdirectories to avoid symlink/junction loops.
            if (isDir && isReparse) {
                continue;
            }

            ScannedEntry entry{};
            const size_t clampedLen = (std::min)(name.size(), static_cast<size_t>(std::numeric_limits<uint16_t>::max()));
            entry.nameOffset = static_cast<uint32_t>(localNames.size());
            entry.nameLen = static_cast<uint16_t>(clampedLen);
            localNames.insert(localNames.end(), name.data(), name.data() + clampedLen);

            entry.flags = ComputeEntryFlags(attrs, isDir, /*allocatedKnown=*/false);
            ULARGE_INTEGER writeTime{};
            writeTime.LowPart = ffd.ftLastWriteTime.dwLowDateTime;
            writeTime.HighPart = ffd.ftLastWriteTime.dwHighDateTime;
            entry.modifiedTime = writeTime.QuadPart;

            if (!isDir) {
                ULARGE_INTEGER fileSize{};
                fileSize.LowPart = ffd.nFileSizeLow;
                fileSize.HighPart = ffd.nFileSizeHigh;
                entry.logicalBytes = fileSize.QuadPart;
                entry.allocatedBytes = fileSize.QuadPart;
            }
            localEntries.push_back(entry);
        } while (FindNextFileW(hFind, &ffd) != FALSE);

        FindClose(hFind);
    }

    void ScanSingleDirectory(uint32_t workerIdx,
                             const WorkItem& item,
                             uint64_t* alignedBuffer,
                             size_t alignedBufferQwords) {
        std::vector<wchar_t> localNames;
        std::vector<ScannedEntry> localEntries;
        bool dirPartial = false;

        const std::wstring extendedDir = ExtendedLengthPath(item.path);
        HANDLE hDir = CreateFileW(
            extendedDir.c_str(),
            FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr,
            OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_NO_RECALL,
            nullptr);

        if (hDir == INVALID_HANDLE_VALUE) {
            dirPartial = true;
            anyPartial.store(true, std::memory_order_relaxed);
        } else {
            bool firstBatch = true;
            bool needFallback = false;
            const size_t bufBytes = alignedBufferQwords * sizeof(uint64_t);

            while (!cancelled.load(std::memory_order_relaxed)) {
                const BOOL ok = GetFileInformationByHandleEx(
                    hDir,
                    FileFullDirectoryInfo,
                    alignedBuffer,
                    static_cast<DWORD>(bufBytes));

                if (ok == FALSE) {
                    const DWORD err = GetLastError();
                    if (err == ERROR_NO_MORE_FILES) {
                        break;
                    }
                    if (firstBatch && ShouldFallbackToFindFirst(err)) {
                        needFallback = true;
                    } else {
                        dirPartial = true;
                        anyPartial.store(true, std::memory_order_relaxed);
                    }
                    break;
                }

                firstBatch = false;
                const uint8_t* base = reinterpret_cast<const uint8_t*>(alignedBuffer);
                size_t offset = 0;

                while (offset + offsetof(FILE_FULL_DIR_INFO, FileName) <= bufBytes) {
                    const auto* info = reinterpret_cast<const FILE_FULL_DIR_INFO*>(base + offset);
                    const size_t nameBytes = static_cast<size_t>(info->FileNameLength);
                    const size_t nameStart = offset + offsetof(FILE_FULL_DIR_INFO, FileName);
                    if (nameStart > bufBytes || nameBytes > bufBytes - nameStart) {
                        break;
                    }

                    const size_t nameChars = nameBytes / sizeof(wchar_t);
                    const std::wstring_view name(info->FileName, nameChars);
                    if (!name.empty() && !IsDotOrDotDot(name)) {
                        const DWORD attrs = info->FileAttributes;
                        const bool isDir = (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
                        const bool isReparse = (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;

                        // Never recurse into reparse-point subdirectories (junctions/symlinks).
                        if (!(isDir && isReparse)) {
                            if (localEntries.empty()) {
                                localEntries.reserve(16);
                                localNames.reserve(256);
                            }
                            ScannedEntry entry{};
                            const size_t clampedLen = (std::min)(
                                name.size(),
                                static_cast<size_t>(std::numeric_limits<uint16_t>::max()));
                            entry.nameOffset = static_cast<uint32_t>(localNames.size());
                            entry.nameLen = static_cast<uint16_t>(clampedLen);
                            localNames.insert(localNames.end(), name.data(), name.data() + clampedLen);

                            entry.flags = ComputeEntryFlags(attrs, isDir, /*allocatedKnown=*/true);
                            entry.modifiedTime = info->LastWriteTime.QuadPart > 0
                                                     ? static_cast<uint64_t>(info->LastWriteTime.QuadPart)
                                                     : 0ULL;
                            if (!isDir) {
                                entry.logicalBytes = info->EndOfFile.QuadPart > 0
                                                         ? static_cast<uint64_t>(info->EndOfFile.QuadPart)
                                                         : 0ULL;
                                entry.allocatedBytes = info->AllocationSize.QuadPart > 0
                                                           ? static_cast<uint64_t>(info->AllocationSize.QuadPart)
                                                           : 0ULL;
                            }
                            localEntries.push_back(entry);
                        }
                    }

                    if (info->NextEntryOffset == 0) {
                        break;
                    }
                    const size_t nextOffset = offset + static_cast<size_t>(info->NextEntryOffset);
                    if (nextOffset <= offset || nextOffset >= bufBytes) {
                        break;
                    }
                    offset = nextOffset;
                }
            }

            CloseHandle(hDir);

            if (needFallback && !cancelled.load(std::memory_order_relaxed)) {
                localNames.clear();
                localEntries.clear();
                ScanDirectoryFallback(item.path, localNames, localEntries, dirPartial);
                if (dirPartial) {
                    anyPartial.store(true, std::memory_order_relaxed);
                }
            }
        }

        // Count child directories and file totals.
        uint32_t childDirCount = 0;
        uint64_t localFiles = 0;
        uint64_t localBytes = 0;
        for (const ScannedEntry& e : localEntries) {
            if ((e.flags & kStorageFlagDir) != 0) {
                ++childDirCount;
            } else {
                ++localFiles;
                if (options.useAllocatedForOrder && (e.flags & kStorageFlagAllocatedKnown) != 0) {
                    localBytes += e.allocatedBytes;
                } else {
                    localBytes += e.logicalBytes;
                }
            }
        }

        std::vector<WorkItem> childWork;
        if (childDirCount > 0 && !cancelled.load(std::memory_order_relaxed)) {
            const uint32_t firstChildDirId = AllocateDirRange(childDirCount);
            if (firstChildDirId != UINT32_MAX) {
                childWork.reserve(childDirCount);
                uint32_t nextChildDirId = firstChildDirId;
                for (ScannedEntry& e : localEntries) {
                    if ((e.flags & kStorageFlagDir) != 0) {
                        e.childDirId = nextChildDirId++;
                        const std::wstring_view childName(localNames.data() + e.nameOffset, e.nameLen);
                        childWork.push_back(WorkItem{e.childDirId, JoinChildPath(item.path, childName)});
                    }
                }
            }
        }

        // Publish immutable directory contents before flipping scanned=true.
        ScannedDirectory* dirRec = GetDir(item.dirId);
        if (dirRec != nullptr) {
            dirRec->namePool = std::move(localNames);
            dirRec->entries = std::move(localEntries);
            dirRec->partial = dirPartial;
            dirRec->scanned.store(true, std::memory_order_release);
        }

        if (localFiles > 0) {
            filesScanned.fetch_add(localFiles, std::memory_order_relaxed);
        }
        if (localBytes > 0) {
            bytesScanned.fetch_add(localBytes, std::memory_order_relaxed);
        }
        foldersScanned.fetch_add(1u, std::memory_order_relaxed);

        // Enqueue child subdirectories BEFORE decrementing outstandingTasks so
        // termination detection can never trigger prematurely.
        if (!childWork.empty() && !cancelled.load(std::memory_order_relaxed)) {
            outstandingTasks.fetch_add(static_cast<int64_t>(childWork.size()), std::memory_order_acq_rel);
            {
                WorkerQueue& own = *workerQueues[workerIdx];
                std::lock_guard<std::mutex> lock(own.mutex);
                for (WorkItem& cw : childWork) {
                    own.items.push_back(std::move(cw));
                }
            }
            workGeneration.fetch_add(1u, std::memory_order_seq_cst);
            if (sleepingWorkers.load(std::memory_order_seq_cst) > 0) {
                std::lock_guard<std::mutex> lock(coordMutex);
                workCv.notify_all();
            }
        }
    }

    void WorkerLoop(uint32_t workerIdx) {
        DWORD prevErrorMode = 0;
        const BOOL modeChanged =
            SetThreadErrorMode(SEM_FAILCRITICALERRORS | SEM_NOOPENFILEERRORBOX, &prevErrorMode);

        // One reusable 64 KiB FILE_FULL_DIR_INFO-aligned buffer per worker thread.
        constexpr size_t kBufferQwords = kEnumBufferSize / sizeof(uint64_t);
        auto alignedBuffer = std::make_unique_for_overwrite<uint64_t[]>(kBufferQwords);

        while (!cancelled.load(std::memory_order_acquire)) {
            const uint64_t genBeforeScan = workGeneration.load(std::memory_order_seq_cst);
            WorkItem item;
            if (TryPopWork(workerIdx, item)) {
                ScanSingleDirectory(workerIdx, item, alignedBuffer.get(), kBufferQwords);
                if (outstandingTasks.fetch_sub(1, std::memory_order_acq_rel) == 1) {
                    std::lock_guard<std::mutex> lock(coordMutex);
                    done = true;
                    workCv.notify_all();
                    progressCv.notify_all();
                    break;
                }
                continue;
            }

            std::unique_lock<std::mutex> lock(coordMutex);
            if (done || cancelled.load(std::memory_order_acquire)) {
                break;
            }
            sleepingWorkers.fetch_add(1u, std::memory_order_seq_cst);
            const bool newWorkArrived = (workGeneration.load(std::memory_order_seq_cst) != genBeforeScan);
            if (!newWorkArrived && !done && !cancelled.load(std::memory_order_acquire)) {
                workCv.wait(lock, [this, genBeforeScan]() {
                    return done ||
                           cancelled.load(std::memory_order_acquire) ||
                           workGeneration.load(std::memory_order_seq_cst) != genBeforeScan;
                });
            }
            sleepingWorkers.fetch_sub(1u, std::memory_order_seq_cst);
        }

        if (modeChanged != FALSE) {
            SetThreadErrorMode(prevErrorMode, nullptr);
        }
    }

    std::shared_ptr<const StorageTree> BuildTreeSnapshot(bool isFinal) const {
        auto tree = std::make_shared<StorageTree>();
        tree->rootPath = rootPath;
        tree->extensions.emplace_back(); // id 0 = empty / folder / no extension

        const uint32_t maxDirId = allocatedDirs.load(std::memory_order_acquire);
        if (maxDirId == 0) {
            tree->isPartial = true;
            tree->scanComplete = isFinal;
            return tree;
        }

        const uint64_t estFiles = filesScanned.load(std::memory_order_relaxed);
        const uint64_t estFolders = foldersScanned.load(std::memory_order_relaxed);
        const size_t estNodes = static_cast<size_t>(
            (std::min)(estFiles + estFolders + 64ULL, static_cast<uint64_t>(16'000'000ULL)));
        tree->nodes.reserve(estNodes);
        tree->namePool.reserve(estNodes * 20u);

        std::unordered_map<std::wstring, InternedExt, TransparentWStringHash, TransparentWStringEqual> extIntern;
        extIntern.reserve(256);

        auto internExt = [&tree, &extIntern](std::wstring_view fileName, uint8_t& outCat) -> uint16_t {
            wchar_t extBuf[32];
            size_t extLen = 0;
            if (!ExtractLowerExtToStack(fileName, extBuf, extLen)) {
                outCat = kStorageCategoryOther;
                return 0;
            }
            const std::wstring_view extView(extBuf, extLen);
            const auto it = extIntern.find(extView);
            if (it != extIntern.end()) {
                outCat = it->second.categoryIndex;
                return it->second.extId;
            }
            const uint8_t cat = StorageTree::ClassifyExtension(extView);
            outCat = cat;
            if (tree->extensions.size() >= static_cast<size_t>(std::numeric_limits<uint16_t>::max())) {
                return 0;
            }
            const uint16_t id = static_cast<uint16_t>(tree->extensions.size());
            std::wstring extStr(extView);
            tree->extensions.push_back(extStr);
            extIntern.emplace(std::move(extStr), InternedExt{id, cat});
            return id;
        };

        // Node 0: root directory.
        StorageNode rootNode{};
        rootNode.parentIdx = UINT32_MAX;
        rootNode.flags = kStorageFlagDir;
        tree->AppendName(RootDisplayName(rootPath), rootNode.nameOffset, rootNode.nameLen);
        tree->nodes.push_back(rootNode);

        // BFS flattening from dirId 0 -> guarantees contiguous child slices per directory.
        struct PendingDir {
            uint32_t nodeIdx;
            uint32_t dirId;
        };
        std::vector<PendingDir> queue;
        queue.reserve(static_cast<size_t>((std::min)(estFolders + 32ULL, static_cast<uint64_t>(2'000'000ULL))));
        queue.push_back(PendingDir{0u, 0u});

        for (size_t cursor = 0; cursor < queue.size(); ++cursor) {
            if (!isFinal && (cursor & 1023u) == 0 &&
                (cancelled.load(std::memory_order_relaxed) ||
                 outstandingTasks.load(std::memory_order_acquire) == 0)) {
                return nullptr;
            }
            const PendingDir pd = queue[cursor];
            if (pd.dirId >= maxDirId) {
                continue;
            }
            const ScannedDirectory* dir = GetDir(pd.dirId);
            if (dir == nullptr || !dir->scanned.load(std::memory_order_acquire)) {
                tree->nodes[pd.nodeIdx].flags |= kStorageFlagPartial;
                continue;
            }
            if (dir->partial) {
                tree->nodes[pd.nodeIdx].flags |= kStorageFlagPartial;
            }
            if (dir->entries.empty()) {
                continue;
            }
            if (dir->entries.size() >
                static_cast<size_t>(std::numeric_limits<uint32_t>::max()) - tree->nodes.size()) {
                tree->isPartial = true;
                break;
            }

            const uint32_t firstChildIdx = static_cast<uint32_t>(tree->nodes.size());
            const uint32_t childCount = static_cast<uint32_t>(dir->entries.size());
            tree->nodes[pd.nodeIdx].firstChildIdx = firstChildIdx;
            tree->nodes[pd.nodeIdx].childCount = childCount;

            for (const ScannedEntry& se : dir->entries) {
                StorageNode child{};
                child.parentIdx = pd.nodeIdx;
                child.flags = se.flags;
                child.logicalBytes = se.logicalBytes;
                child.allocatedBytes = se.allocatedBytes;
                child.modifiedTime = se.modifiedTime;

                std::wstring_view name;
                if (se.nameLen > 0 &&
                    static_cast<size_t>(se.nameOffset) <= dir->namePool.size() &&
                    static_cast<size_t>(se.nameLen) <= dir->namePool.size() - static_cast<size_t>(se.nameOffset)) {
                    name = std::wstring_view(dir->namePool.data() + se.nameOffset, se.nameLen);
                }
                tree->AppendName(name, child.nameOffset, child.nameLen);

                const bool isDir = (se.flags & kStorageFlagDir) != 0;
                if (!isDir) {
                    child.extId = internExt(name, child.categoryIndex);
                }

                const uint32_t childNodeIdx = static_cast<uint32_t>(tree->nodes.size());
                tree->nodes.push_back(child);

                if (isDir && se.childDirId != UINT32_MAX) {
                    queue.push_back(PendingDir{childNodeIdx, se.childDirId});
                }
            }
        }

        if (!isFinal &&
            (cancelled.load(std::memory_order_relaxed) ||
             outstandingTasks.load(std::memory_order_acquire) == 0)) {
            return nullptr;
        }

        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - startTime).count();
        tree->scanElapsedMs = elapsedMs > 0 ? static_cast<uint64_t>(elapsedMs) : 0ULL;
        tree->isPartial = !isFinal || anyPartial.load(std::memory_order_relaxed);
        tree->scanComplete = isFinal;

        tree->FinalizeRollups(options.useAllocatedForOrder);
        return tree;
    }

    void RunCoordinator() {
        startTime = std::chrono::steady_clock::now();

        workerQueues.reserve(workerCount);
        for (uint32_t i = 0; i < workerCount; ++i) {
            workerQueues.push_back(std::make_unique<WorkerQueue>());
        }

        const uint32_t rootDirId = AllocateDirRange(1u);
        if (rootDirId == UINT32_MAX) {
            scanning.store(false, std::memory_order_release);
            return;
        }

        outstandingTasks.store(1, std::memory_order_release);
        workerQueues[0]->items.push_back(WorkItem{rootDirId, rootPath});

        std::vector<std::thread> workers;
        workers.reserve(workerCount);
        for (uint32_t i = 0; i < workerCount; ++i) {
            workers.emplace_back([this, i]() { WorkerLoop(i); });
        }

        const uint32_t progressMs = (std::max)(options.progressIntervalMs, 50u);
        const uint32_t snapshotMs = (std::max)(options.snapshotIntervalMs, 100u);
        constexpr uint32_t kFirstSnapshotDelayMs = 250u;
        const uint32_t firstSnapshotMs = (std::min)(kFirstSnapshotDelayMs, snapshotMs);

        const auto progressInterval = std::chrono::milliseconds(progressMs);
        const auto snapshotInterval = std::chrono::milliseconds(snapshotMs);

        auto nextProgressTick = startTime + progressInterval;
        auto nextSnapshotTick = startTime + std::chrono::milliseconds(firstSnapshotMs);

        while (true) {
            const auto wakeTime = options.emitProgressiveSnapshots
                                      ? (std::min)(nextProgressTick, nextSnapshotTick)
                                      : nextProgressTick;
            {
                std::unique_lock<std::mutex> lock(coordMutex);
                if (!callback) {
                    progressCv.wait(lock, [this]() {
                        return done || cancelled.load(std::memory_order_acquire);
                    });
                } else {
                    progressCv.wait_until(lock, wakeTime, [this]() {
                        return done || cancelled.load(std::memory_order_acquire);
                    });
                }
                if (done || cancelled.load(std::memory_order_acquire)) {
                    break;
                }
            }

            if (callback && !cancelled.load(std::memory_order_acquire)) {
                const auto now = std::chrono::steady_clock::now();
                const bool needSnapshot = options.emitProgressiveSnapshots && now >= nextSnapshotTick;

                std::shared_ptr<const StorageTree> snap;
                if (needSnapshot) {
                    snap = BuildTreeSnapshot(/*isFinal=*/false);
                    if (!snap) {
                        std::unique_lock<std::mutex> lock(coordMutex);
                        progressCv.wait(lock, [this]() {
                            return done || cancelled.load(std::memory_order_acquire);
                        });
                        break;
                    }
                    const auto afterSnapshot = std::chrono::steady_clock::now();
                    nextSnapshotTick = afterSnapshot + snapshotInterval;
                    nextProgressTick = afterSnapshot + progressInterval;
                } else {
                    nextProgressTick = now + progressInterval;
                }

                if (!cancelled.load(std::memory_order_acquire)) {
                    callback(filesScanned.load(std::memory_order_relaxed),
                             foldersScanned.load(std::memory_order_relaxed),
                             bytesScanned.load(std::memory_order_relaxed),
                             std::move(snap));
                }
            }
        }

        // Wake any sleeping workers on cancellation before joining.
        {
            std::lock_guard<std::mutex> lock(coordMutex);
            workCv.notify_all();
        }
        for (std::thread& t : workers) {
            if (t.joinable()) {
                t.join();
            }
        }

        if (!cancelled.load(std::memory_order_acquire) && callback) {
            std::shared_ptr<const StorageTree> finalTree = BuildTreeSnapshot(/*isFinal=*/true);
            if (!cancelled.load(std::memory_order_acquire)) {
                callback(filesScanned.load(std::memory_order_relaxed),
                         foldersScanned.load(std::memory_order_relaxed),
                         bytesScanned.load(std::memory_order_relaxed),
                         std::move(finalTree));
            }
        }

        scanning.store(false, std::memory_order_release);
    }
};

ParallelStorageScanner::ParallelStorageScanner() = default;

ParallelStorageScanner::~ParallelStorageScanner() {
    CancelAndWait();
}

bool ParallelStorageScanner::StartScan(const std::wstring& rootPath,
                                       ProgressCallback callback,
                                       const ScanOptions& options) {
    const std::wstring normalized = NormalizeScanRoot(rootPath);
    if (normalized.empty()) {
        return false;
    }

    CancelAndWait();

    auto session = std::make_shared<Session>();
    session->rootPath = normalized;
    session->options = options;
    session->callback = std::move(callback);

    const uint32_t hw = std::thread::hardware_concurrency();
    if (options.workerThreads > 0) {
        session->workerCount = std::clamp(options.workerThreads, 1u, 16u);
    } else {
        session->workerCount = std::clamp(hw == 0 ? 4u : hw, 4u, 8u);
    }

    {
        std::lock_guard<std::mutex> lock(lifecycleMutex_);
        activeSession_ = session;
        coordinatorThread_ = std::thread([session]() { session->RunCoordinator(); });
    }
    return true;
}

void ParallelStorageScanner::Cancel() noexcept {
    std::shared_ptr<Session> session;
    {
        std::lock_guard<std::mutex> lock(lifecycleMutex_);
        session = activeSession_;
    }
    if (session) {
        session->cancelled.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> coordLock(session->coordMutex);
        session->workCv.notify_all();
        session->progressCv.notify_all();
    }
}

void ParallelStorageScanner::JoinCoordinator() {
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lock(lifecycleMutex_);
        if (coordinatorThread_.joinable() &&
            coordinatorThread_.get_id() != std::this_thread::get_id()) {
            toJoin = std::move(coordinatorThread_);
        }
    }
    if (toJoin.joinable()) {
        toJoin.join();
    }
}

void ParallelStorageScanner::CancelAndWait() {
    Cancel();
    JoinCoordinator();
}

void ParallelStorageScanner::Wait() {
    JoinCoordinator();
}

std::shared_ptr<const StorageTree> ParallelStorageScanner::ScanSync(
    const std::wstring& rootPath,
    const ScanOptions& options) {
    ScanOptions syncOpts = options;
    syncOpts.emitProgressiveSnapshots = false;

    std::shared_ptr<const StorageTree> result;
    ParallelStorageScanner scanner;
    const bool started = scanner.StartScan(
        rootPath,
        [&result](uint64_t, uint64_t, uint64_t, std::shared_ptr<const StorageTree> snap) {
            if (snap && snap->scanComplete) {
                result = std::move(snap);
            }
        },
        syncOpts);
    if (!started) {
        return nullptr;
    }
    scanner.Wait();
    return result;
}

bool ParallelStorageScanner::IsScanning() const noexcept {
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    return activeSession_ != nullptr && activeSession_->scanning.load(std::memory_order_acquire);
}

uint64_t ParallelStorageScanner::FilesScanned() const noexcept {
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    return activeSession_ != nullptr ? activeSession_->filesScanned.load(std::memory_order_relaxed) : 0ULL;
}

uint64_t ParallelStorageScanner::FoldersScanned() const noexcept {
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    return activeSession_ != nullptr ? activeSession_->foldersScanned.load(std::memory_order_relaxed) : 0ULL;
}

uint64_t ParallelStorageScanner::BytesScanned() const noexcept {
    std::lock_guard<std::mutex> lock(lifecycleMutex_);
    return activeSession_ != nullptr ? activeSession_->bytesScanned.load(std::memory_order_relaxed) : 0ULL;
}

} // namespace ffui
