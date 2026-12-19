#include "OwnedMessageDrain.h"
#include "ExtendedPath.h"
#include "FileOperations.h"
#include "NewFileWriter.h"
#include "RestartManagerAttribution.h"

#include <algorithm>
#include <chrono>
#include <cwchar>
#include <cwctype>
#include <deque>
#include <filesystem>
#include <memory>
#include <set>
#include "ffprotocol/WindowsPath.h"
#include <iterator>
#include <shobjidl.h>
#include <shlobj_core.h>
#include <shellapi.h>
#include <sherrors.h>
#include <wrl/client.h>

namespace ffui {

namespace {

constexpr UINT WM_APP_FILE_OPERATION_REQUEST = WM_APP + 41;
constexpr auto kProgressPostInterval = std::chrono::milliseconds(34);

class ProgressSink final : public IFileOperationProgressSink {
public:
    ProgressSink(const FileOperations& owner, FileOperationKind operation, std::atomic<bool>& cancelled,
                 bool recycle = false)
        : owner_(owner), operation_(operation), cancelled_(cancelled), recycle_(recycle) {}

    IFACEMETHODIMP QueryInterface(REFIID iid, void** object) override {
        if (object == nullptr) return E_POINTER;
        if (iid == IID_IUnknown || iid == IID_IFileOperationProgressSink) {
            *object = static_cast<IFileOperationProgressSink*>(this);
            AddRef();
            return S_OK;
        }
        *object = nullptr;
        return E_NOINTERFACE;
    }
    IFACEMETHODIMP_(ULONG) AddRef() override { return ++references_; }
    IFACEMETHODIMP_(ULONG) Release() override {
        const ULONG references = --references_;
        if (references == 0) delete this;
        return references;
    }

    IFACEMETHODIMP StartOperations() override { samples_.clear(); return S_OK; }
    IFACEMETHODIMP FinishOperations(HRESULT) override { return S_OK; }
    IFACEMETHODIMP PreRenameItem(DWORD, IShellItem* item, LPCWSTR) override { return PreItem(item); }
    IFACEMETHODIMP PostRenameItem(DWORD, IShellItem* item, LPCWSTR, HRESULT result, IShellItem* created) override { return PostItem(item, result, created); }
    IFACEMETHODIMP PreMoveItem(DWORD, IShellItem* item, IShellItem*, LPCWSTR) override { return PreItem(item); }
    IFACEMETHODIMP PostMoveItem(DWORD, IShellItem* item, IShellItem*, LPCWSTR, HRESULT result, IShellItem* created) override { return PostItem(item, result, created); }
    IFACEMETHODIMP PreCopyItem(DWORD, IShellItem* item, IShellItem*, LPCWSTR) override { return PreItem(item); }
    IFACEMETHODIMP PostCopyItem(DWORD, IShellItem* item, IShellItem*, LPCWSTR, HRESULT result, IShellItem* created) override { return PostItem(item, result, created); }
    IFACEMETHODIMP PreDeleteItem(DWORD, IShellItem* item) override { return PreItem(item); }
    IFACEMETHODIMP PostDeleteItem(DWORD, IShellItem* item, HRESULT result, IShellItem* recycled) override {
        const size_t priorPaths = completedPaths_.size();
        const HRESULT callbackResult = PostItem(item, result, nullptr);
        if (SUCCEEDED(result) && recycled != nullptr && completedPaths_.size() > priorPaths) {
            PIDLIST_ABSOLUTE identifier = nullptr;
            if (SUCCEEDED(SHGetIDListFromObject(recycled, &identifier)) && identifier != nullptr) {
                const size_t byteCount = ILGetSize(identifier);
                auto* bytes = reinterpret_cast<const std::byte*>(identifier);
                completedPaths_.back().shellItemId.assign(bytes, bytes + byteCount);
                CoTaskMemFree(identifier);
            }
        } else if (SUCCEEDED(result) && recycle_ && recycled == nullptr && completedPaths_.size() > priorPaths) {
            // FF-P1-10: never silently drop a non-recycled item when Recycle-Bin
            // deletion was requested; surface an explicit failure record.
            failures_.push_back({ItemPath(item), HRESULT_FROM_WIN32(ERROR_CANNOT_MAKE)});
        }
        return callbackResult;
    }
    IFACEMETHODIMP PreNewItem(DWORD, IShellItem*, LPCWSTR) override { return CancelledResult(); }
    IFACEMETHODIMP PostNewItem(DWORD, IShellItem*, LPCWSTR newName, LPCWSTR, DWORD, HRESULT result, IShellItem* created) override {
        if (FAILED(result)) {
            if (!IsRequestedCancellationFailure(static_cast<std::int32_t>(result), cancelled_.load())) {
                failures_.push_back({newName ? newName : L"", result});
            }
        } else {
            ++completed_;
            completedPaths_.push_back({{}, ItemPath(created), {}});
        }
        return CancelledResult();
    }
    IFACEMETHODIMP UpdateProgress(UINT total, UINT soFar) override {
        const auto now = std::chrono::steady_clock::now();
        samples_.push_back({now, soFar});
        while (samples_.size() > 2 && now - samples_.front().first > std::chrono::seconds(4)) samples_.pop_front();

        FileOperationEvent event{FileOperationEventKind::Progress, operation_, currentItem_, completed_, total,
                                 total == 0 ? 0u : static_cast<unsigned int>((100ull * soFar) / total), {}};
        if (samples_.size() >= 2 && now - samples_.front().first >= std::chrono::seconds(1) &&
            soFar >= samples_.front().second && total >= soFar) {
            const double elapsed = std::chrono::duration<double>(now - samples_.front().first).count();
            const double advanced = static_cast<double>(soFar - samples_.front().second);
            if (advanced > 0.0 && elapsed > 0.0) {
                event.workUnitsPerSecond = advanced / elapsed;
                event.etaSeconds = static_cast<double>(total - soFar) / event.workUnitsPerSecond;
            }
        }
        owner_.PostEvent(std::move(event));
        return CancelledResult();
    }
    IFACEMETHODIMP ResetTimer() override { return S_OK; }
    IFACEMETHODIMP PauseTimer() override { return S_OK; }
    IFACEMETHODIMP ResumeTimer() override { return S_OK; }

    void RegisterRoot(IShellItem* item) {
        const auto path = ItemPath(item);
        if (!path.empty()) rootPaths_.insert(path);
        else if (item != nullptr) rootItems_.emplace_back(item);
    }

    std::vector<FileOperationFailure> Failures() const { return failures_; }
    bool HasFailures() const { return !failures_.empty(); }
    unsigned int Completed() const { return completed_; }
    std::vector<ReversiblePath> CompletedPaths() const { return completedPaths_; }

private:
    HRESULT PreItem(IShellItem* item) {
        PWSTR name = nullptr;
        if (item != nullptr && SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &name))) {
            currentItem_ = name;
            CoTaskMemFree(name);
        }
        owner_.PostEvent({FileOperationEventKind::Progress, operation_, currentItem_, completed_, 0, 0, {}});
        return CancelledResult();
    }
    static std::wstring ItemPath(IShellItem* item) {
        PWSTR path = nullptr;
        if (item == nullptr || FAILED(item->GetDisplayName(SIGDN_FILESYSPATH, &path))) return {};
        std::wstring value(path);
        CoTaskMemFree(path);
        return value;
    }
    HRESULT PostItem(IShellItem* item, HRESULT result, IShellItem* created) {
        if (FAILED(result)) {
            if (!IsRequestedCancellationFailure(static_cast<std::int32_t>(result), cancelled_.load())) {
                failures_.push_back({ItemPath(item), result});
            }
        } else if (IsRoot(item)) {
            ++completed_;
            completedPaths_.push_back({ItemPath(item), ItemPath(created), {}});
        }
        return PostResult(result);
    }
    bool IsRoot(IShellItem* item) const {
        const auto path = ItemPath(item);
        if (!path.empty() && rootPaths_.contains(path)) return true;
        for (const auto& root : rootItems_) {
            int order = 1;
            if (item != nullptr && SUCCEEDED(root->Compare(item, SICHINT_CANONICAL, &order)) && order == 0) return true;
        }
        return false;
    }
    std::set<std::wstring, ffprotocol::CaseInsensitivePathLess> rootPaths_;
    std::vector<Microsoft::WRL::ComPtr<IShellItem>> rootItems_;
    HRESULT PostResult(HRESULT) { return CancelledResult(); }
    HRESULT CancelledResult() const { return cancelled_ ? HRESULT_FROM_WIN32(ERROR_CANCELLED) : S_OK; }

    std::atomic<ULONG> references_{1};
    const FileOperations& owner_;
    FileOperationKind operation_;
    std::atomic<bool>& cancelled_;
    bool recycle_ = false;
    std::wstring currentItem_;
    std::vector<FileOperationFailure> failures_;
    std::vector<ReversiblePath> completedPaths_;
    unsigned int completed_ = 0;
    std::deque<std::pair<std::chrono::steady_clock::time_point, UINT>> samples_;
};

Microsoft::WRL::ComPtr<IShellItem> MakeItem(const std::wstring& path) {
    Microsoft::WRL::ComPtr<IShellItem> item;
    if (path.empty()) return item;
    const std::wstring cleanPath = StripExtendedLengthPrefix(path);
    if (SUCCEEDED(SHCreateItemFromParsingName(cleanPath.c_str(), nullptr, IID_PPV_ARGS(&item))) && item) {
        return item;
    }
    const std::wstring extPath = ExtendedLengthPath(path);
    if (extPath != cleanPath) {
        SHCreateItemFromParsingName(extPath.c_str(), nullptr, IID_PPV_ARGS(&item));
    }
    return item;
}

std::wstring GetPathFromIdListDynamic(PCIDLIST_ABSOLUTE pidl) {
    if (pidl == nullptr) return {};
    constexpr size_t kMaxPathChars = 32768;
    size_t capacity = MAX_PATH * 4;
    while (capacity <= kMaxPathChars) {
        std::wstring buffer(capacity, L'\0');
        if (SHGetPathFromIDListEx(pidl, buffer.data(), static_cast<DWORD>(buffer.size()), GPFIDL_DEFAULT)) {
            const size_t len = wcsnlen(buffer.data(), buffer.size());
            if (len + 1 < buffer.size() || capacity == kMaxPathChars) {
                buffer.resize(len);
                return buffer;
            }
        } else if (capacity == kMaxPathChars) {
            break;
        }
        capacity = (std::min)(kMaxPathChars, capacity * 2);
    }
    return {};
}

bool IsLongWin32Path(const std::wstring& path) {
    return StripExtendedLengthPrefix(path).size() >= MAX_PATH;
}

std::wstring JoinWin32Path(const std::wstring& directory, const std::wstring& leaf) {
    if (directory.empty()) return leaf;
    if (directory.back() == L'\\' || directory.back() == L'/') return directory + leaf;
    return directory + L'\\' + leaf;
}

std::wstring LeafNameOf(const std::wstring& path) {
    const std::wstring clean = StripExtendedLengthPrefix(path);
    const size_t sep = clean.find_last_of(L"\\/");
    return sep == std::wstring::npos ? clean : clean.substr(sep + 1);
}

HRESULT DeleteTreeExtended(const std::wstring& path, const std::atomic<bool>& cancelled) {
    if (cancelled.load()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
    const std::wstring ext = ExtendedLengthPath(path);
    const DWORD attrs = GetFileAttributesW(ext.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return HRESULT_FROM_WIN32(GetLastError());
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        if (!DeleteFileW(ext.c_str())) return HRESULT_FROM_WIN32(GetLastError());
        return S_OK;
    }
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) {
        if (!RemoveDirectoryW(ext.c_str())) return HRESULT_FROM_WIN32(GetLastError());
        return S_OK;
    }
    WIN32_FIND_DATAW findData{};
    const std::wstring pattern = JoinWin32Path(ext, L"*");
    HANDLE findHandle = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &findData,
                                         FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (findHandle != INVALID_HANDLE_VALUE) {
        struct FindCloser {
            HANDLE handle;
            ~FindCloser() { FindClose(handle); }
        } closer{findHandle};
        do {
            if (wcscmp(findData.cFileName, L".") == 0 || wcscmp(findData.cFileName, L"..") == 0) continue;
            const HRESULT childHr = DeleteTreeExtended(JoinWin32Path(ext, findData.cFileName), cancelled);
            if (FAILED(childHr)) return childHr;
        } while (FindNextFileW(findHandle, &findData));
        const DWORD enumErr = GetLastError();
        if (enumErr != ERROR_NO_MORE_FILES) return HRESULT_FROM_WIN32(enumErr);
    }
    if (!RemoveDirectoryW(ext.c_str())) return HRESULT_FROM_WIN32(GetLastError());
    return S_OK;
}

HRESULT CopyTreeExtended(const std::wstring& srcPath, const std::wstring& dstPath,
                         bool replaceExisting, const std::atomic<bool>& cancelled) {
    if (cancelled.load()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
    const std::wstring srcExt = ExtendedLengthPath(srcPath);
    const std::wstring dstExt = ExtendedLengthPath(dstPath);
    const DWORD attrs = GetFileAttributesW(srcExt.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) return HRESULT_FROM_WIN32(GetLastError());
    if ((attrs & FILE_ATTRIBUTE_DIRECTORY) == 0) {
        if (!CopyFileW(srcExt.c_str(), dstExt.c_str(), replaceExisting ? FALSE : TRUE)) {
            return HRESULT_FROM_WIN32(GetLastError());
        }
        return S_OK;
    }
    if (!CreateDirectoryW(dstExt.c_str(), nullptr)) {
        const DWORD err = GetLastError();
        if (err != ERROR_ALREADY_EXISTS) return HRESULT_FROM_WIN32(err);
    }
    if ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0) return S_OK;
    WIN32_FIND_DATAW findData{};
    const std::wstring pattern = JoinWin32Path(srcExt, L"*");
    HANDLE findHandle = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &findData,
                                         FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (findHandle != INVALID_HANDLE_VALUE) {
        struct FindCloser {
            HANDLE handle;
            ~FindCloser() { FindClose(handle); }
        } closer{findHandle};
        do {
            if (wcscmp(findData.cFileName, L".") == 0 || wcscmp(findData.cFileName, L"..") == 0) continue;
            const HRESULT childHr = CopyTreeExtended(JoinWin32Path(srcExt, findData.cFileName),
                                                     JoinWin32Path(dstExt, findData.cFileName),
                                                     replaceExisting, cancelled);
            if (FAILED(childHr)) return childHr;
        } while (FindNextFileW(findHandle, &findData));
        const DWORD enumErr = GetLastError();
        if (enumErr != ERROR_NO_MORE_FILES) return HRESULT_FROM_WIN32(enumErr);
    }
    return S_OK;
}

HRESULT MoveExtended(const std::wstring& srcPath, const std::wstring& dstPath,
                     bool replaceExisting, const std::atomic<bool>& cancelled) {
    if (cancelled.load()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
    const std::wstring srcExt = ExtendedLengthPath(srcPath);
    const std::wstring dstExt = ExtendedLengthPath(dstPath);
    const DWORD flags = (replaceExisting ? MOVEFILE_REPLACE_EXISTING : 0) | MOVEFILE_COPY_ALLOWED;
    if (MoveFileExW(srcExt.c_str(), dstExt.c_str(), flags)) return S_OK;
    const DWORD err = GetLastError();
    if (err == ERROR_NOT_SAME_DEVICE) {
        const HRESULT copyHr = CopyTreeExtended(srcExt, dstExt, replaceExisting, cancelled);
        if (FAILED(copyHr)) return copyHr;
        return DeleteTreeExtended(srcExt, cancelled);
    }
    return HRESULT_FROM_WIN32(err);
}

Microsoft::WRL::ComPtr<IShellItem> MakeItem(const std::vector<std::byte>& identifier) {
    Microsoft::WRL::ComPtr<IShellItem> item;
    if (!identifier.empty()) {
        SHCreateItemFromIDList(reinterpret_cast<PCIDLIST_ABSOLUTE>(identifier.data()), IID_PPV_ARGS(&item));
    }
    return item;
}

std::wstring ParentPath(const std::wstring& path) {
    const size_t separator = path.find_last_of(L"\\/");
    return separator == std::wstring::npos ? std::wstring{} : path.substr(0, separator + 1);
}

std::wstring NormalizedDirectory(const std::wstring& path) {
    std::wstring value = std::filesystem::path(path).lexically_normal().wstring();
    while (value.size() > 1 && (value.back() == L'\\' || value.back() == L'/')) value.pop_back();
    return value;
}

bool OrdinalEquals(const std::wstring& left, const std::wstring& right) {
    return CompareStringOrdinal(left.c_str(), static_cast<int>(left.size()),
                                right.c_str(), static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
}

// A transfer whose source folder equals the destination or contains the
// destination would copy/move a folder onto itself or into its own subtree.
bool IsFolderIntoSelfOrDescendant(const std::wstring& source, const std::wstring& destinationFolder) {
    if (source.empty() || destinationFolder.empty()) return false;
    const std::wstring normSource = NormalizedDirectory(source);
    const std::wstring destination = NormalizedDirectory(destinationFolder);
    if (OrdinalEquals(normSource, destination)) return true;
    const std::wstring sourcePrefix = normSource + L"\\";
    if (destination.size() <= sourcePrefix.size()) return false;
    return OrdinalEquals(destination.substr(0, sourcePrefix.size()), sourcePrefix);
}

bool IsSameFolderTransfer(const std::wstring& source, const std::wstring& destinationFolder) {
    if (source.empty() || destinationFolder.empty()) return false;
    return OrdinalEquals(NormalizedDirectory(ParentPath(source)), NormalizedDirectory(destinationFolder));
}

bool PathExistsWin32(const std::wstring& path) {
    // GetFileAttributesW honours the \\?\ extended-length prefix;
    // GetFileAttributesExW does not.
    return GetFileAttributesW(ExtendedLengthPath(path).c_str()) != INVALID_FILE_ATTRIBUTES;
}

void PopulateLockAttribution(std::vector<FileOperationFailure>& failures,
                             const std::vector<std::wstring>& extraCandidatePaths = {}) {
    std::vector<std::wstring> candidatePaths;
    bool hasLockFailure = false;
    for (const auto& failure : failures) {
        if (IsLockSharingErrorCode(failure.error)) {
            hasLockFailure = true;
            if (!failure.path.empty()) {
                candidatePaths.push_back(failure.path);
            }
        }
    }
    if (!hasLockFailure) {
        return;
    }
    for (const auto& extra : extraCandidatePaths) {
        if (!extra.empty()) {
            candidatePaths.push_back(extra);
        }
    }
    const LockAttributionResult attribution = QueryLockingProcesses(candidatePaths);
    const std::wstring message = FormatLockAttributionMessage(attribution);
    if (message.empty()) {
        return;
    }
    for (auto& failure : failures) {
        if (IsLockSharingErrorCode(failure.error)) {
            failure.details = message;
        }
    }
}

} // namespace

HRESULT RenameWithoutReplacement(const std::wstring& source, const std::wstring& destination) {
    // No REPLACE_EXISTING or COPY_ALLOWED: an arriving sibling must never be
    // overwritten and this operation must not become a copy/delete sequence.
    if (MoveFileExW(ExtendedLengthPath(source).c_str(), ExtendedLengthPath(destination).c_str(), 0)) return S_OK;
    return HRESULT_FROM_WIN32(GetLastError());
}

void CompleteOperationFailures(std::vector<FileOperationFailure>& failures, HRESULT result, bool cancellationRequested,
    const std::vector<std::wstring>& sources, const std::wstring& destination,
    const std::vector<ReversiblePath>& completedPaths, const std::vector<ReplacementTarget>& unexecutedReplacements) {
    const bool phaseErrorMissing = FAILED(result) &&
        !IsRequestedCancellationFailure(static_cast<std::int32_t>(result), cancellationRequested) &&
        std::none_of(failures.begin(), failures.end(), [&](const auto& failure) { return failure.error == result; });
    if (phaseErrorMissing && !failures.empty()) {
        // An earlier item error does not account for a different phase HRESULT.
        // Attribute the unobserved phase error to the operation, not to a
        // potentially successful source.
        failures.push_back({destination, result});
    } else if (phaseErrorMissing) {
        const std::set<std::wstring, ffprotocol::CaseInsensitivePathLess> sourcePaths(sources.begin(), sources.end());
        std::set<std::wstring, ffprotocol::CaseInsensitivePathLess> completedSources;
        std::set<std::wstring, ffprotocol::CaseInsensitivePathLess> unexecutedSources;
        for (const auto& path : completedPaths) completedSources.insert(path.originalPath);
        for (const auto& target : unexecutedReplacements) unexecutedSources.insert(target.source);
        const bool unidentifiableCompletion = std::any_of(completedPaths.begin(), completedPaths.end(), [&](const auto& completed) {
            return completed.originalPath.empty() || !sourcePaths.contains(completed.originalPath);
        });
        if (!unidentifiableCompletion) {
            for (const auto& source : sources) {
                if (!unexecutedSources.contains(source) && !completedSources.contains(source)) failures.push_back({source, result});
            }
        }
        if (failures.empty()) failures.push_back({destination, result});
    }
    for (const auto& target : unexecutedReplacements) {
        failures.push_back({target.source, HRESULT_FROM_WIN32(ERROR_OPERATION_ABORTED)});
    }
}

FileOperations::~FileOperations() { Stop(); }

bool FileOperations::Start(HWND eventWindow) {
    if (worker_.joinable() || eventWindow == nullptr) return false;
    eventWindow_ = eventWindow;
    stopping_ = false;
    // A previous Stop() latched the cancel flag; a fresh worker must not
    // inherit it or every operation would complete as instantly cancelled.
    cancelRequested_ = false;
    worker_ = std::thread(&FileOperations::WorkerMain, this);
    return true;
}

void FileOperations::Stop() {
    cancelRequested_ = true;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        for (auto& queued : queue_) queued.cancelledBeforeStart = true;
    }
    stopping_ = true;
    if (eventWindow_ != nullptr) {
        DrainOwnedMessages(eventWindow_, WM_APP_FILE_OPERATION_CONFLICT, [](const MSG& pending) {
            // The posted heap shared_ptr owns the message's reference; release
            // it (and answer Cancel) so a later dispatch cannot see it.
            std::unique_ptr<FileOperationConflictQuestionRef> posted(
                reinterpret_cast<FileOperationConflictQuestionRef*>(pending.lParam));
            if (posted && *posted) {
                {
                    std::lock_guard lock((*posted)->mutex);
                    (*posted)->decision = {};
                    (*posted)->answered = true;
                }
                (*posted)->answeredCondition.notify_one();
            }
        });
    }
    if (workerThreadId_ != 0) PostThreadMessageW(workerThreadId_, WM_QUIT, 0, 0);
    if (worker_.joinable()) worker_.join();
    workerThreadId_ = 0;
}

void FileOperations::SetPreMutationHook(PreMutationHook hook) {
    std::lock_guard<std::mutex> lock(hookMutex_);
    preMutationHook_ = std::move(hook);
}

void FileOperations::InvokePreMutationHook(const std::vector<std::wstring>& paths) const {
    if (paths.empty() || cancelRequested_.load() || stopping_.load()) {
        return;
    }
    PreMutationHook hook;
    {
        std::lock_guard<std::mutex> lock(hookMutex_);
        hook = preMutationHook_;
    }
    if (hook) {
        hook(paths);
    }
}

void FileOperations::Enqueue(FileOperationRequest request) {
    const FileOperationKind operation = request.kind;
    {
        std::lock_guard<std::mutex> lock(queueMutex_);
        queue_.push_back(std::move(request));
    }
    PostEvent({FileOperationEventKind::Queued, operation, {}, 0, 0, 0, {}});
    if (workerThreadId_ != 0) PostThreadMessageW(workerThreadId_, WM_APP_FILE_OPERATION_REQUEST, 0, 0);
}

void FileOperations::EnqueueBatchRename(std::vector<std::pair<std::wstring, std::wstring>> pairs,
                                        bool recordHistory, uint64_t undoToken) {
    FileOperationRequest request{};
    request.kind = FileOperationKind::BatchRename;
    request.recordHistory = recordHistory;
    request.undoToken = undoToken;
    request.sources.reserve(pairs.size());
    for (const auto& [src, newName] : pairs) {
        (void)newName;
        request.sources.push_back(src);
    }
    request.batchRenamePairs = std::move(pairs);
    Enqueue(std::move(request));
}

bool FileOperations::HasOutstandingWork() const {
    std::lock_guard<std::mutex> lock(queueMutex_);
    return executing_ || !queue_.empty();
}

void FileOperations::CancelCurrent() {
    std::lock_guard<std::mutex> lock(queueMutex_);
    // An idle Escape (no running or queued work) must not latch into the next
    // enqueue: only work outstanding when the cancel is observed is marked
    // (close-file-ops-conflict-lifetime-and-outcome-truth D4).
    if (!executing_ && queue_.empty()) return;
    cancelRequested_ = true;
    for (auto& queued : queue_) queued.cancelledBeforeStart = true;
}

void FileOperations::PostEvent(FileOperationEvent event) const {
    if (eventWindow_ == nullptr) return;
    // original-vision-journey-recovery 4.6: thousands of per-item progress
    // messages can fill the window queue and lose the terminal result. Bound
    // presentation traffic; every sink callback still checks cancellation.
    if (event.kind == FileOperationEventKind::Started) {
        std::lock_guard lock(progressMutex_);
        progressPosted_ = false;
        quantifiedProgressPosted_ = false;
    } else if (event.kind == FileOperationEventKind::Progress) {
        std::lock_guard lock(progressMutex_);
        const auto now = std::chrono::steady_clock::now();
        const bool firstQuantified = event.total > 0 && !quantifiedProgressPosted_;
        if (progressPosted_ && !firstQuantified && now - lastProgressPost_ < kProgressPostInterval) return;
        lastProgressPost_ = now;
        progressPosted_ = true;
        quantifiedProgressPosted_ = quantifiedProgressPosted_ || event.total > 0;
    }
    auto owned = std::make_unique<FileOperationEvent>(std::move(event));
    if (PostMessageW(eventWindow_, WM_APP_FILE_OPERATION_EVENT, 0, reinterpret_cast<LPARAM>(owned.get()))) owned.release();
}

void FileOperations::WorkerMain() {
    const HRESULT coInitResult = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (FAILED(coInitResult)) {
        // Without COM no request can ever run; fail everything still queued
        // with a clear error instead of leaving items stuck as Queued.
        for (;;) {
            FileOperationRequest request;
            {
                std::lock_guard<std::mutex> lock(queueMutex_);
                if (queue_.empty()) break;
                request = std::move(queue_.front());
                queue_.pop_front();
            }
            std::vector<FileOperationFailure> failures;
            if (request.sources.empty()) failures.push_back({request.destination, coInitResult});
            else for (const auto& source : request.sources) failures.push_back({source, coInitResult});
            PostEvent({FileOperationEventKind::Completed, request.kind, {}, 0,
                       static_cast<unsigned int>(request.sources.size()), 0, std::move(failures)});
        }
        return;
    }
    workerThreadId_ = GetCurrentThreadId();
    MSG message{};
    PeekMessageW(&message, nullptr, WM_USER, WM_USER, PM_NOREMOVE);
    PostThreadMessageW(workerThreadId_, WM_APP_FILE_OPERATION_REQUEST, 0, 0);
    while (GetMessageW(&message, nullptr, 0, 0) > 0 && !stopping_) {
        if (message.message != WM_APP_FILE_OPERATION_REQUEST) continue;
        for (;;) {
            FileOperationRequest request;
            {
                std::lock_guard<std::mutex> lock(queueMutex_);
                if (queue_.empty()) {
                    cancelRequested_ = false;
                    break;
                }
                request = std::move(queue_.front());
                queue_.pop_front();
                executing_ = true;
            }
            Execute(request, request.cancelledBeforeStart);
            {
                std::lock_guard<std::mutex> lock(queueMutex_);
                executing_ = false;
            }
            // The terminal event may already have reached the UI before the
            // worker became idle. Refresh availability after that transition.
            if (eventWindow_ != nullptr) PostMessageW(eventWindow_, WM_APP_FILE_OPERATION_AVAILABILITY, 0, 0);
            // The batch that just finished consumed any cancel request observed
            // while it ran; siblings queued at that moment carry their own
            // cancelledBeforeStart bit. A request enqueued after the cancel is
            // not born cancelled (design D4). Shutdown keeps the flag set so
            // remaining queued work still aborts.
            if (!stopping_) cancelRequested_ = false;
        }
    }
    CoUninitialize();
}

ConflictDecision FileOperations::RequestConflictDecision(const std::wstring& source, const std::wstring& destination) {
    auto question = std::make_shared<FileOperationConflictQuestion>();
    question->source = source;
    question->destination = destination;
    // The UI handler owns the posted reference until the decision is
    // published; this local shared_ptr keeps the question alive while the
    // worker waits, so Stop()/WM_DESTROY inside the conflict dialog's nested
    // message pump cannot free it under the UI thread's write (design D1).
    auto posted = std::make_unique<FileOperationConflictQuestionRef>(question);
    if (eventWindow_ == nullptr || !PostMessageW(eventWindow_, WM_APP_FILE_OPERATION_CONFLICT, 0,
                                                  reinterpret_cast<LPARAM>(posted.get()))) {
        return {};
    }
    posted.release();
    std::unique_lock lock(question->mutex);
    while (!question->answered && !stopping_) {
        question->answeredCondition.wait_for(lock, std::chrono::milliseconds(100));
    }
    return question->answered ? question->decision : ConflictDecision{};
}

void FileOperations::Execute(const FileOperationRequest& input, bool cancelBeforeStart) {
    // A cancel observed while this request was still queued stops it before
    // any shell work starts; the user sees it reported as cancelled rather
    // than silently dropped (close-file-ops-conflict-lifetime-and-outcome-truth D4).
    if (cancelBeforeStart) {
        FileOperationEvent cancelledEvent{FileOperationEventKind::Cancelled, input.kind, {}, 0,
                   static_cast<unsigned int>((std::max)(size_t{1}, input.sources.size())), 0, {}};
        cancelledEvent.undoToken = input.undoToken;
        PostEvent(std::move(cancelledEvent));
        return;
    }
    FileOperationRequest request = input;
    std::vector<FileOperationFailure> rejectedSources;
    std::vector<RestorePlanItem> restorePlan;
    unsigned int skipped = 0;
    unsigned int sameFolderMoveNoOps = 0;
    if (request.kind == FileOperationKind::Copy || request.kind == FileOperationKind::Move) {
        // Owner Decision #4:
        // - Copying/moving a folder onto itself or into its own subtree is always rejected.
        // - Moving an item into its own parent folder is a safe no-op (no deletion, no misleading error).
        // - Copying an item into its own parent folder creates a collision-free Keep-Both duplicate.
        std::vector<std::wstring> validSources;
        for (const auto& source : request.sources) {
            if (IsFolderIntoSelfOrDescendant(source, request.destination)) {
                rejectedSources.push_back({source, HRESULT_FROM_WIN32(ERROR_INVALID_PARAMETER)});
            } else if (IsSameFolderTransfer(source, request.destination)) {
                if (request.kind == FileOperationKind::Move) {
                    ++sameFolderMoveNoOps;
                } else {
                    validSources.push_back(source);
                }
            } else {
                validSources.push_back(source);
            }
        }
        if (validSources.empty()) {
            FileOperationEvent completion{FileOperationEventKind::Completed, request.kind, {}, 0,
                                          static_cast<unsigned int>((std::max)(size_t{1}, rejectedSources.size() + sameFolderMoveNoOps)),
                                          rejectedSources.empty() ? 100u : 0u, std::move(rejectedSources)};
            completion.skipped = sameFolderMoveNoOps;
            completion.undoToken = request.undoToken;
            PostEvent(std::move(completion));
            return;
        }
        request.sources = std::move(validSources);
    }
    // Copy/Move always go through conflict planning so an occupied target is
    // never silently overwritten under FOF_NOCONFIRMATION. For same-folder Copy
    // duplication (Owner Decision #4), automatically pick KeepBoth so the source
    // is never offered for self-replacement. Batched multi-destination Move Undo
    // carries request.restorePaths and uses BuildRestorePlan so distinct
    // destination folders share one request-scoped "Apply to all remaining"
    // choice and preserve Keep-Both original filenames.
    const bool isBatchedMoveUndo = request.kind == FileOperationKind::Move && !request.restorePaths.empty();
    if (isBatchedMoveUndo) {
        auto resolveMoveUndoSourcePath = [&](const std::wstring& originalPath) -> std::wstring {
            for (const auto& rp : request.restorePaths) {
                if (_wcsicmp(rp.originalPath.c_str(), originalPath.c_str()) == 0 && !rp.resultingPath.empty()) {
                    return rp.resultingPath;
                }
            }
            return originalPath;
        };
        const auto plan = BuildRestorePlan(request.restorePaths,
            [](const std::wstring& path) { return PathExistsWin32(path); },
            [this, &resolveMoveUndoSourcePath](const std::wstring& source, const std::wstring& destination) {
                return RequestConflictDecision(resolveMoveUndoSourcePath(source), destination);
            });
        if (!plan) {
            FileOperationEvent cancelledEvent{FileOperationEventKind::Cancelled, request.kind, {}, 0,
                       static_cast<unsigned int>((std::max)(size_t{1}, request.restorePaths.size())), 0, {}};
            cancelledEvent.undoToken = request.undoToken;
            PostEvent(std::move(cancelledEvent));
            return;
        }
        restorePlan = *plan;
        skipped = static_cast<unsigned int>(request.restorePaths.size() - restorePlan.size());
        request.sources.clear();
        for (const auto& item : restorePlan) request.sources.push_back(request.restorePaths[item.restoreIndex].resultingPath);
        if (restorePlan.empty()) {
            FileOperationEvent completion{FileOperationEventKind::Completed, request.kind, {}, 0,
                static_cast<unsigned int>(request.restorePaths.size()), 100, {}};
            completion.skipped = skipped;
            completion.undoToken = request.undoToken;
            PostEvent(std::move(completion));
            return;
        }
    } else if (request.kind == FileOperationKind::Copy || request.kind == FileOperationKind::Move) {
        const size_t plannedSourceCount = request.sources.size();
        const auto plan = BuildTransferPlan(request.sources, request.destination,
            [](const std::wstring& path) { return PathExistsWin32(path); },
            [this, kind = request.kind, dest = request.destination](const std::wstring& source, const std::wstring& destination) {
                if (kind == FileOperationKind::Copy && IsSameFolderTransfer(source, dest)) {
                    return ConflictDecision{ConflictChoice::KeepBoth, false};
                }
                return RequestConflictDecision(source, destination);
            });
        if (!plan) {
            PostEvent({FileOperationEventKind::Cancelled, request.kind, {}, 0,
                       static_cast<unsigned int>((std::max)(size_t{1}, plannedSourceCount)), 0, {}});
            return;
        }
        request.transferPlan = *plan;
        request.sources.clear();
        for (const auto& item : request.transferPlan) request.sources.push_back(item.source);
        // Every source that received no plan item was skipped at the conflict
        // prompt. A skip is a user decision, not a failure, and must still be
        // visible in the batch outcome (design D3).
        skipped = static_cast<unsigned int>(plannedSourceCount - request.sources.size()) + sameFolderMoveNoOps;
        if (request.sources.empty()) {
            FileOperationEvent completion{FileOperationEventKind::Completed, request.kind, {}, 0,
                                          static_cast<unsigned int>(plannedSourceCount + sameFolderMoveNoOps), 100, {}};
            completion.skipped = skipped;
            PostEvent(std::move(completion));
            return;
        }
    }
    if (request.kind == FileOperationKind::Restore) {
        // original-vision-journey-recovery 4.11: the checkbox applies to this
        // entire restore request, including distinct original folders. Finish
        // preflight before submitting any Shell item; later Cancel mutates none.
        auto resolveRestoreSourcePath = [&](const std::wstring& originalPath) -> std::wstring {
            for (const auto& rp : request.restorePaths) {
                if (_wcsicmp(rp.originalPath.c_str(), originalPath.c_str()) == 0) {
                    if (!rp.shellItemId.empty()) {
                        const std::wstring recycledPath = GetPathFromIdListDynamic(
                            reinterpret_cast<PCIDLIST_ABSOLUTE>(rp.shellItemId.data()));
                        if (!recycledPath.empty()) {
                            return recycledPath;
                        }
                    }
                    if (!rp.resultingPath.empty()) {
                        return rp.resultingPath;
                    }
                    break;
                }
            }
            return originalPath;
        };
        const auto plan = BuildRestorePlan(request.restorePaths,
            [](const std::wstring& path) { return PathExistsWin32(path); },
            [this, &resolveRestoreSourcePath](const std::wstring& source, const std::wstring& destination) {
                return RequestConflictDecision(resolveRestoreSourcePath(source), destination);
            });
        if (!plan) {
            FileOperationEvent cancelledEvent{FileOperationEventKind::Cancelled, request.kind, {}, 0,
                       static_cast<unsigned int>((std::max)(size_t{1}, request.restorePaths.size())), 0, {}};
            cancelledEvent.undoToken = request.undoToken;
            PostEvent(std::move(cancelledEvent));
            return;
        }
        restorePlan = *plan;
        skipped = static_cast<unsigned int>(request.restorePaths.size() - restorePlan.size());
        request.sources.clear();
        for (const auto& item : restorePlan) request.sources.push_back(request.restorePaths[item.restoreIndex].originalPath);
        if (restorePlan.empty()) {
            FileOperationEvent completion{FileOperationEventKind::Completed, request.kind, {}, 0,
                static_cast<unsigned int>(request.restorePaths.size()), 100, {}};
            completion.skipped = skipped;
            completion.undoToken = request.undoToken;
            PostEvent(std::move(completion));
            return;
        }
    }
    const unsigned int startedTotal = static_cast<unsigned int>(
        request.kind == FileOperationKind::BatchRename
            ? (std::max)(request.sources.size(), request.batchRenamePairs.size())
            : request.sources.size());
    PostEvent({FileOperationEventKind::Started, request.kind, {}, 0, startedTotal, 0, {}});
    if (request.kind == FileOperationKind::BatchRename) {
        std::vector<std::pair<std::wstring, std::wstring>> pairs = request.batchRenamePairs;
        if (pairs.empty() && !request.sources.empty() && request.sources.size() == request.transferPlan.size()) {
            pairs.reserve(request.sources.size());
            for (size_t i = 0; i < request.sources.size(); ++i) {
                pairs.emplace_back(request.sources[i], request.transferPlan[i].destinationName);
            }
        }
        const unsigned int total = static_cast<unsigned int>((std::max)(size_t{1}, pairs.size()));
        if (pairs.empty()) {
            FileOperationEvent completion{FileOperationEventKind::Completed, request.kind, {}, 0, 0, 100, {}};
            completion.undoToken = request.undoToken;
            PostEvent(std::move(completion));
            return;
        }
        if (cancelRequested_.load() || stopping_.load()) {
            FileOperationEvent cancelledEvent{FileOperationEventKind::Cancelled, request.kind, {}, 0, total, 0, {}};
            cancelledEvent.undoToken = request.undoToken;
            PostEvent(std::move(cancelledEvent));
            return;
        }

        {
            std::vector<std::wstring> preReleasePaths;
            preReleasePaths.reserve(pairs.size() * 2);
            for (const auto& [src, newName] : pairs) {
                if (src.empty() || !IsValidFileName(newName)) {
                    continue;
                }
                const std::filesystem::path srcPath(src);
                const std::wstring target = (srcPath.parent_path() / newName).wstring();
                if (src == target) {
                    continue;
                }
                preReleasePaths.push_back(src);
                preReleasePaths.push_back(target);
            }
            InvokePreMutationHook(preReleasePaths);
            if (cancelRequested_.load() || stopping_.load()) {
                FileOperationEvent cancelledEvent{FileOperationEventKind::Cancelled, request.kind, {}, 0, total, 0, {}};
                cancelledEvent.undoToken = request.undoToken;
                PostEvent(std::move(cancelledEvent));
                return;
            }
        }

        struct StagedRename {
            std::wstring source;
            std::wstring staging;
            std::wstring target;
            bool staged = false;
            bool committed = false;
        };
        std::vector<StagedRename> items;
        items.reserve(pairs.size());
        std::vector<FileOperationFailure> failures;
        std::vector<std::wstring> extraLockedPaths;
        unsigned long long stagingSeq = 0;
        const DWORD pid = GetCurrentProcessId();

        // Phase 1: move each valid source to a unique in-directory staging name.
        for (const auto& [src, newName] : pairs) {
            if (cancelRequested_.load()) break;
            if (src.empty() || !IsValidFileName(newName)) {
                failures.push_back({newName.empty() ? src : newName, HRESULT_FROM_WIN32(ERROR_INVALID_NAME)});
                continue;
            }
            const std::filesystem::path srcPath(src);
            const std::filesystem::path parentDir = srcPath.parent_path();
            const std::wstring target = (parentDir / newName).wstring();
            if (src == target) {
                continue;
            }
            StagedRename item{src, {}, target, false, false};
            HRESULT phase1Hr = E_FAIL;
            for (int attempt = 0; attempt < 64; ++attempt) {
                const std::wstring tempName =
                    L".ff_batch_" + std::to_wstring(pid) + L"_" + std::to_wstring(++stagingSeq) + L".tmp";
                const std::wstring candidate = (parentDir / tempName).wstring();
                phase1Hr = RenameWithoutReplacement(src, candidate);
                if (SUCCEEDED(phase1Hr)) {
                    item.staging = candidate;
                    item.staged = true;
                    break;
                }
                if (phase1Hr != HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS) &&
                    phase1Hr != HRESULT_FROM_WIN32(ERROR_FILE_EXISTS)) {
                    break;
                }
            }
            if (!item.staged) {
                failures.push_back({src, phase1Hr});
                continue;
            }
            items.push_back(std::move(item));
        }

        if (cancelRequested_.load()) {
            for (auto it = items.rbegin(); it != items.rend(); ++it) {
                if (it->staged && !it->committed) {
                    RenameWithoutReplacement(it->staging, it->source);
                }
            }
            FileOperationEvent cancelledEvent{FileOperationEventKind::Cancelled, request.kind, {}, 0, total, 0,
                                              std::move(failures)};
            cancelledEvent.undoToken = request.undoToken;
            PostEvent(std::move(cancelledEvent));
            return;
        }

        // Phase 2: move each staged item to its final target. If any Phase-2
        // move fails, roll back remaining Phase-1 staging temp names to their
        // original paths (reversing prior committed items if needed to free a
        // swap/chain path) and record ONLY actually committed pairs.
        bool abortedPhase2 = false;
        for (size_t i = 0; i < items.size(); ++i) {
            if (cancelRequested_.load()) {
                abortedPhase2 = true;
                break;
            }
            const HRESULT phase2Hr = RenameWithoutReplacement(items[i].staging, items[i].target);
            if (SUCCEEDED(phase2Hr)) {
                items[i].committed = true;
                PostEvent({FileOperationEventKind::Progress, request.kind, items[i].target,
                           static_cast<unsigned int>(i + 1), total,
                           static_cast<unsigned int>((100ull * (i + 1)) / total), {}});
            } else {
                failures.push_back({items[i].target, phase2Hr});
                if (IsLockSharingErrorCode(phase2Hr)) {
                    extraLockedPaths.push_back(items[i].staging);
                    extraLockedPaths.push_back(items[i].source);
                }
                abortedPhase2 = true;
                break;
            }
        }

        if (abortedPhase2) {
            std::vector<size_t> blocked;
            for (size_t i = 0; i < items.size(); ++i) {
                if (items[i].staged && !items[i].committed) {
                    const HRESULT rbHr = RenameWithoutReplacement(items[i].staging, items[i].source);
                    if (SUCCEEDED(rbHr)) {
                        items[i].staged = false;
                    } else {
                        blocked.push_back(i);
                    }
                }
            }
            if (!blocked.empty()) {
                for (size_t k = items.size(); k-- > 0;) {
                    if (items[k].committed) {
                        if (SUCCEEDED(RenameWithoutReplacement(items[k].target, items[k].staging))) {
                            items[k].committed = false;
                        }
                    }
                }
                for (size_t idx : blocked) {
                    const HRESULT retryHr = RenameWithoutReplacement(items[idx].staging, items[idx].source);
                    if (SUCCEEDED(retryHr)) {
                        items[idx].staged = false;
                    } else {
                        failures.push_back({items[idx].source, retryHr});
                    }
                }
                for (size_t k = items.size(); k-- > 0;) {
                    if (items[k].staged && !items[k].committed) {
                        const HRESULT restoreHr = RenameWithoutReplacement(items[k].staging, items[k].source);
                        if (SUCCEEDED(restoreHr)) {
                            items[k].staged = false;
                        } else {
                            failures.push_back({items[k].source, restoreHr});
                        }
                    }
                }
            }
        }

        std::vector<ReversiblePath> committedPaths;
        std::vector<std::wstring> affected;
        for (const auto& item : items) {
            if (item.committed) {
                committedPaths.push_back({item.source, item.target, {}});
                affected.push_back(item.source);
                affected.push_back(item.target);
            }
        }
        PopulateLockAttribution(failures, extraLockedPaths);
        const unsigned int completed = static_cast<unsigned int>(committedPaths.size());
        const bool cancelled = cancelRequested_.load();
        const unsigned int percent = (!cancelled && failures.empty() && completed == total)
            ? 100u
            : static_cast<unsigned int>((100ull * completed) / total);
        FileOperationEvent completion{cancelled ? FileOperationEventKind::Cancelled : FileOperationEventKind::Completed,
                                      request.kind, {}, completed, total, percent, std::move(failures), std::move(affected)};
        completion.undoToken = request.undoToken;
        if (request.recordHistory && !committedPaths.empty()) {
            completion.reversibleOperation = ReversibleOperation{ReversibleOperationKind::Rename, std::move(committedPaths)};
        }
        PostEvent(std::move(completion));
        return;
    }
    if (request.kind == FileOperationKind::Rename) {
        if (request.sources.size() != 1 || !IsValidFileName(request.newName)) {
            FileOperationEvent completion{FileOperationEventKind::Completed, request.kind, {}, 0, 1, 0,
                       {{request.newName, HRESULT_FROM_WIN32(ERROR_INVALID_NAME)}}};
            completion.undoToken = request.undoToken;
            PostEvent(std::move(completion));
            return;
        }
        const std::wstring sibling = ParentPath(request.sources.front()) + request.newName;
        if (cancelRequested_.load() || stopping_.load()) {
            FileOperationEvent cancelledEvent{FileOperationEventKind::Cancelled, request.kind, {}, 0, 1, 0, {}};
            cancelledEvent.undoToken = request.undoToken;
            PostEvent(std::move(cancelledEvent));
            return;
        }
        InvokePreMutationHook({request.sources.front(), sibling});
        if (cancelRequested_.load() || stopping_.load()) {
            FileOperationEvent cancelledEvent{FileOperationEventKind::Cancelled, request.kind, {}, 0, 1, 0, {}};
            cancelledEvent.undoToken = request.undoToken;
            PostEvent(std::move(cancelledEvent));
            return;
        }
        // preserve-rename-and-creation-destinations 1.2: Shell RenameItem with
        // NOCONFIRMATION can replace a target arriving after an existence
        // check. Refuse replacement at the native mutation boundary instead.
        const HRESULT result = RenameWithoutReplacement(request.sources.front(), sibling);
        FileOperationEvent completion{FileOperationEventKind::Completed, request.kind, {},
                                      SUCCEEDED(result) ? 1u : 0u, 1, SUCCEEDED(result) ? 100u : 0u, {}};
        completion.undoToken = request.undoToken;
        if (FAILED(result)) {
            completion.failures.push_back({sibling, result});
            PopulateLockAttribution(completion.failures, {request.sources.front()});
        } else {
            completion.affectedPaths = {request.sources.front(), sibling};
            if (request.recordHistory) {
                completion.reversibleOperation = ReversibleOperation{ReversibleOperationKind::Rename,
                    {{request.sources.front(), sibling, {}}}};
            }
        }
        PostEvent(std::move(completion));
        return;
    }
    if (request.kind == FileOperationKind::CreateFile || request.kind == FileOperationKind::CreateFolder) {
        if (request.destination.empty() || !IsValidFileName(request.newName)) {
            PostEvent({FileOperationEventKind::Completed, request.kind, {}, 0, 1, 0,
                       {{request.newName, HRESULT_FROM_WIN32(ERROR_INVALID_NAME)}}});
            return;
        }
        if (cancelRequested_.load()) {
            PostEvent({FileOperationEventKind::Cancelled, request.kind, {}, 0, 1, 0, {}});
            return;
        }
        const auto output = (std::filesystem::path(request.destination) / request.newName).wstring();
        NewFileWriteResult result;
        if (request.kind == FileOperationKind::CreateFolder) {
            if (!CreateDirectoryW(ExtendedLengthPath(output).c_str(), nullptr)) {
                result.error = HRESULT_FROM_WIN32(GetLastError());
            }
        } else {
            // Reuse handle-bound CREATE_NEW and cleanup; an empty stream
            // creates exactly an empty file, never a Shell keep-both sibling
            // or an existing item falsely returned for inline rename.
            Microsoft::WRL::ComPtr<IStream> empty;
            result.error = CreateStreamOnHGlobal(nullptr, TRUE, &empty);
            if (SUCCEEDED(result.error)) result = WriteNewFile(output, empty.Get());
        }
        FileOperationEvent completion{FileOperationEventKind::Completed, request.kind, {},
            SUCCEEDED(result.error) ? 1u : 0u, 1, SUCCEEDED(result.error) ? 100u : 0u, {}};
        if (FAILED(result.error)) completion.failures.push_back({output, result.error, result.cleanupError});
        else {
            completion.affectedPaths = {request.destination, output};
            completion.createdPaths = {output};
            completion.destinationDirectory = request.destination;
        }
        PostEvent(std::move(completion));
        return;
    }
    if (request.kind == FileOperationKind::Link) {
        std::vector<FileOperationFailure> failures;
        unsigned int completed = 0;
        std::vector<std::wstring> affected;
        for (size_t index = 0; index < request.sources.size(); ++index) {
            if (cancelRequested_.load()) break;
            // final-product-consolidation review lane A P2: Link destination
            // names come exclusively from the transfer plan; a missing/empty
            // plan entry means keep-both generation exhausted during planning
            // (BuildLinkPlan truncates). Fail the item explicitly instead of
            // silently bypassing the reservation scheme with a raw name.
            const auto total = static_cast<unsigned int>(request.sources.size());
            if (index >= request.transferPlan.size() || request.transferPlan[index].destinationName.empty()) {
                failures.push_back({request.sources[index], HRESULT_FROM_WIN32(ERROR_FILENAME_EXCED_RANGE), S_OK});
                PostEvent({FileOperationEventKind::Progress, request.kind, request.sources[index], completed, total,
                           total == 0 ? 0u : static_cast<unsigned int>((100ull * (index + 1)) / total), {}});
                continue;
            }
            Microsoft::WRL::ComPtr<IShellLinkW> link;
            HRESULT result = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&link));
            std::wstring name = request.transferPlan[index].destinationName;
            const auto output = std::filesystem::path(request.destination) / name;
            if (SUCCEEDED(result)) result = link->SetPath(request.sources[index].c_str());
            Microsoft::WRL::ComPtr<IPersistStream> persistence;
            Microsoft::WRL::ComPtr<IStream> stream;
            if (SUCCEEDED(result)) result = link.As(&persistence);
            if (SUCCEEDED(result)) result = CreateStreamOnHGlobal(nullptr, TRUE, &stream);
            if (SUCCEEDED(result)) result = persistence->Save(stream.Get(), TRUE);
            NewFileWriteResult writeResult{result};
            if (SUCCEEDED(result)) writeResult = WriteNewFile(output.wstring(), stream.Get());
            result = writeResult.error;
            if (FAILED(result)) failures.push_back({output.wstring(), result, writeResult.cleanupError});
            else {
                ++completed;
                affected.push_back(output.wstring());
            }
            PostEvent({FileOperationEventKind::Progress, request.kind, request.sources[index], completed, total,
                       total == 0 ? 0u : static_cast<unsigned int>((100ull * (index + 1)) / total), {}});
        }
        const unsigned int total = static_cast<unsigned int>(request.sources.size());
        PostEvent({cancelRequested_.load() ? FileOperationEventKind::Cancelled : FileOperationEventKind::Completed,
                   request.kind, {}, completed, total,
                   total == 0 ? 0u : static_cast<unsigned int>((100ull * completed) / total),
                   std::move(failures), std::move(affected)});
        return;
    }
    // preserve-execution-conflict-consent: Shell owns collision resolution at
    // the actual write boundary. An unapproved transfer must keep both if a
    // destination appears after preflight; an existence recheck is not atomic.
    const bool transfer = request.kind == FileOperationKind::Copy || request.kind == FileOperationKind::Move ||
                          request.kind == FileOperationKind::Restore;
    const bool hasReplacement = std::any_of(request.transferPlan.begin(), request.transferPlan.end(),
        [](const TransferPlanItem& item) { return item.replacesExisting; }) ||
        std::any_of(restorePlan.begin(), restorePlan.end(), [](const RestorePlanItem& item) { return item.replacesExisting; });
    constexpr DWORD baseFlags = FOF_SILENT | FOF_NOCONFIRMATION | FOF_NOERRORUI;
    Microsoft::WRL::ComPtr<IFileOperation> replacementOperation;
    Microsoft::WRL::ComPtr<IFileOperation> operation;
    HRESULT setupResult = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&operation));
    if (SUCCEEDED(setupResult)) {
        // original-vision-journey-recovery 4.7: the shell's separate progress
        // window can steal focus from our live cancellation palette. Progress
        // and cancellation remain on ProgressSink and the native shell UI.
        // FOF_SILENT suppresses only the duplicate Shell progress dialog.
        setupResult = operation->SetOperationFlags(baseFlags | (transfer ? FOF_RENAMEONCOLLISION : 0) |
            (request.kind == FileOperationKind::Delete && request.recycle
                ? (FOF_ALLOWUNDO | FOF_WANTNUKEWARNING | FOFX_RECYCLEONDELETE | FOFX_ADDUNDORECORD) : 0));
    }
    if (SUCCEEDED(setupResult) && transfer && hasReplacement) {
        setupResult = CoCreateInstance(CLSID_FileOperation, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&replacementOperation));
        if (SUCCEEDED(setupResult)) setupResult = replacementOperation->SetOperationFlags(baseFlags);
    }
    if (FAILED(setupResult)) {
        const unsigned int total = static_cast<unsigned int>((std::max)(size_t{1}, request.sources.size() + skipped));
        std::vector<FileOperationFailure> failures;
        if (request.sources.empty()) failures.push_back({request.destination, setupResult});
        else for (const auto& source : request.sources) failures.push_back({source, setupResult});
        FileOperationEvent completion{FileOperationEventKind::Completed, request.kind, {}, 0, total, 0,
                                      std::move(failures), request.sources};
        completion.skipped = skipped;
        completion.undoToken = request.undoToken;
        PostEvent(std::move(completion));
        return;
    }
    auto* sink = new ProgressSink(*this, request.kind, cancelRequested_, request.recycle);
    DWORD cookie = 0;
    const HRESULT adviseResult = operation->Advise(sink, &cookie);
    DWORD replacementCookie = 0;
    HRESULT submitResult = adviseResult;
    if (SUCCEEDED(submitResult) && replacementOperation) submitResult = replacementOperation->Advise(sink, &replacementCookie);
    bool ordinarySubmitted = false;
    size_t ordinarySubmittedCount = 0;
    bool replacementSubmitted = false;
    std::vector<ReplacementTarget> replacementTargets;
    std::vector<FileOperationFailure> submissionFailures;
    Microsoft::WRL::ComPtr<IShellItem> destination = isBatchedMoveUndo ? nullptr : MakeItem(request.destination);
    struct LongPathFallbackItem {
        std::wstring sourcePath;
        std::wstring destinationPath;
        bool replaceExisting = false;
    };
    std::vector<LongPathFallbackItem> longPathFallbacks;
    const bool longDestinationFallback =
        !isBatchedMoveUndo && !destination &&
        (request.kind == FileOperationKind::Copy || request.kind == FileOperationKind::Move) &&
        IsLongWin32Path(request.destination) && PathExistsWin32(request.destination);
    if (SUCCEEDED(submitResult) && !isBatchedMoveUndo && !destination && !longDestinationFallback &&
        (request.kind == FileOperationKind::Copy || request.kind == FileOperationKind::Move)) {
        // An unparsable destination (e.g. an unsupported long path) must not
        // reach the shell with a null target item.
        submitResult = HRESULT_FROM_WIN32(ERROR_INVALID_NAME);
        if (request.sources.empty()) submissionFailures.push_back({request.destination, submitResult});
        else for (const auto& source : request.sources) submissionFailures.push_back({source, submitResult});
    }
    if (SUCCEEDED(submitResult) && isBatchedMoveUndo) {
        for (const auto& planned : restorePlan) {
            const auto& restore = request.restorePaths[planned.restoreIndex];
            auto source = MakeItem(restore.resultingPath);
            const std::wstring originalName = std::filesystem::path(restore.originalPath).filename().wstring();
            auto restoreFolder = MakeItem(std::filesystem::path(restore.originalPath).parent_path().wstring());
            if (!source || !restoreFolder) {
                submissionFailures.push_back({restore.resultingPath, HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)});
                continue;
            }
            const std::wstring& name = planned.destinationName.empty() ? originalName : planned.destinationName;
            sink->RegisterRoot(source.Get());
            IFileOperation* targetOperation = planned.replacesExisting ? replacementOperation.Get() : operation.Get();
            const HRESULT itemResult = targetOperation->MoveItem(source.Get(), restoreFolder.Get(), name.c_str(), nullptr);
            if (FAILED(itemResult)) submissionFailures.push_back({restore.resultingPath, itemResult});
            else if (planned.replacesExisting) {
                replacementSubmitted = true;
                replacementTargets.push_back({restore.resultingPath,
                    (std::filesystem::path(restore.originalPath).parent_path() / name).wstring()});
            } else {
                ordinarySubmitted = true;
                ++ordinarySubmittedCount;
            }
        }
    } else if (SUCCEEDED(submitResult) && (request.kind == FileOperationKind::Copy || request.kind == FileOperationKind::Move || request.kind == FileOperationKind::Delete)) {
        for (size_t sourceIndex = 0; sourceIndex < request.sources.size(); ++sourceIndex) {
            const auto& sourcePath = request.sources[sourceIndex];
            const wchar_t* destinationName = nullptr;
            if (sourceIndex < request.transferPlan.size() && !request.transferPlan[sourceIndex].destinationName.empty()) {
                destinationName = request.transferPlan[sourceIndex].destinationName.c_str();
            }
            const bool replace = transfer && sourceIndex < request.transferPlan.size() && request.transferPlan[sourceIndex].replacesExisting;
            auto source = (request.kind != FileOperationKind::Delete && longDestinationFallback)
                ? nullptr
                : MakeItem(sourcePath);
            if (!source) {
                const bool eligibleLongFallback =
                    (request.kind == FileOperationKind::Copy || request.kind == FileOperationKind::Move ||
                     (request.kind == FileOperationKind::Delete && !request.recycle)) &&
                    (longDestinationFallback || IsLongWin32Path(sourcePath) || IsLongWin32Path(request.destination));
                if (eligibleLongFallback) {
                    const std::wstring leaf = destinationName != nullptr ? std::wstring(destinationName) : LeafNameOf(sourcePath);
                    const std::wstring targetPath = request.kind == FileOperationKind::Delete
                        ? std::wstring{}
                        : JoinWin32Path(StripExtendedLengthPrefix(request.destination), leaf);
                    longPathFallbacks.push_back({sourcePath, targetPath, replace});
                    continue;
                }
                submissionFailures.push_back({sourcePath, HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)});
                continue;
            }
            sink->RegisterRoot(source.Get());
            HRESULT itemResult = S_OK;
            IFileOperation* targetOperation = replace ? replacementOperation.Get() : operation.Get();
            if (request.kind == FileOperationKind::Copy) itemResult = targetOperation->CopyItem(source.Get(), destination.Get(), destinationName, nullptr);
            else if (request.kind == FileOperationKind::Move) itemResult = targetOperation->MoveItem(source.Get(), destination.Get(), destinationName, nullptr);
            else itemResult = operation->DeleteItem(source.Get(), nullptr);
            if (SUCCEEDED(itemResult)) {
                if (replace) {
                    replacementSubmitted = true;
                    const std::wstring name = destinationName ? destinationName : std::filesystem::path(sourcePath).filename().wstring();
                    replacementTargets.push_back({sourcePath, (std::filesystem::path(request.destination) / name).wstring()});
                } else {
                    ordinarySubmitted = true;
                    ++ordinarySubmittedCount;
                }
            }
            if (FAILED(itemResult)) submissionFailures.push_back({sourcePath, itemResult});
        }
    } else if (SUCCEEDED(submitResult) && request.kind == FileOperationKind::Restore) {
        for (const auto& planned : restorePlan) {
            const auto& restore = request.restorePaths[planned.restoreIndex];
            auto recycled = MakeItem(restore.shellItemId);
            const std::wstring originalName = std::filesystem::path(restore.originalPath).filename().wstring();
            auto restoreFolder = MakeItem(std::filesystem::path(restore.originalPath).parent_path().wstring());
            if (!recycled || !restoreFolder) {
                submissionFailures.push_back({restore.originalPath, HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND)});
                continue;
            }
            const std::wstring& name = planned.destinationName.empty() ? originalName : planned.destinationName;
            sink->RegisterRoot(recycled.Get());
            IFileOperation* targetOperation = planned.replacesExisting ? replacementOperation.Get() : operation.Get();
            const HRESULT itemResult = targetOperation->MoveItem(recycled.Get(), restoreFolder.Get(), name.c_str(), nullptr);
            if (FAILED(itemResult)) submissionFailures.push_back({restore.originalPath, itemResult});
            else if (planned.replacesExisting) {
                replacementSubmitted = true;
                replacementTargets.push_back({restore.originalPath,
                    (std::filesystem::path(restore.originalPath).parent_path() / name).wstring()});
            } else {
                ordinarySubmitted = true;
                ++ordinarySubmittedCount;
            }
        }
    }
    if (SUCCEEDED(submitResult) && !cancelRequested_.load() && !stopping_.load() &&
        (ordinarySubmitted || replacementSubmitted || !longPathFallbacks.empty()) &&
        (request.kind == FileOperationKind::Move || request.kind == FileOperationKind::Delete)) {
        std::vector<std::wstring> preReleasePaths = request.sources;
        if (request.kind == FileOperationKind::Move) {
            for (const auto& target : replacementTargets) {
                if (!target.destination.empty()) {
                    preReleasePaths.push_back(target.destination);
                }
            }
            for (const auto& item : longPathFallbacks) {
                if (item.replaceExisting && !item.destinationPath.empty()) {
                    preReleasePaths.push_back(item.destinationPath);
                }
            }
        }
        InvokePreMutationHook(preReleasePaths);
        if (cancelRequested_.load() || stopping_.load()) {
            submitResult = HRESULT_FROM_WIN32(ERROR_CANCELLED);
        }
    }
    BOOL operationsAborted = FALSE;
    if (SUCCEEDED(submitResult) && ordinarySubmitted) {
        submitResult = operation->PerformOperations();
        operation->GetAnyOperationsAborted(&operationsAborted);
    }
    unsigned int fallbackCompletedCount = 0;
    std::vector<ReversiblePath> fallbackCompletedPaths;
    if (SUCCEEDED(submitResult) && !operationsAborted && !cancelRequested_.load() && !longPathFallbacks.empty()) {
        const unsigned int totalItems = static_cast<unsigned int>((std::max)(size_t{1}, request.sources.size()));
        for (const auto& item : longPathFallbacks) {
            if (cancelRequested_.load() || stopping_.load()) {
                operationsAborted = TRUE;
                break;
            }
            PostEvent({FileOperationEventKind::Progress, request.kind, item.sourcePath,
                       sink->Completed() + fallbackCompletedCount, totalItems,
                       static_cast<unsigned int>((100ull * (sink->Completed() + fallbackCompletedCount)) / totalItems),
                       {}});
            HRESULT hr = E_FAIL;
            if (request.kind == FileOperationKind::Copy) {
                hr = CopyTreeExtended(item.sourcePath, item.destinationPath, item.replaceExisting, cancelRequested_);
            } else if (request.kind == FileOperationKind::Move) {
                hr = MoveExtended(item.sourcePath, item.destinationPath, item.replaceExisting, cancelRequested_);
            } else if (request.kind == FileOperationKind::Delete) {
                hr = DeleteTreeExtended(item.sourcePath, cancelRequested_);
            }
            if (SUCCEEDED(hr)) {
                ++fallbackCompletedCount;
                fallbackCompletedPaths.push_back({item.sourcePath, item.destinationPath, {}});
            } else if (!IsRequestedCancellationFailure(static_cast<std::int32_t>(hr), cancelRequested_.load())) {
                submissionFailures.push_back({item.sourcePath, hr});
            }
        }
    }
    bool replacementRefused = false;
    bool replacementPerformed = false;
    if (SUCCEEDED(submitResult) && !operationsAborted && !cancelRequested_ && replacementSubmitted) {
        // protect-generated-transfer-results 1.2: Shell may assign an ordinary
        // result a name reserved for an approved replacement. Consent to replace
        // the old target never permits destroying an incoming result. The queued
        // replacement group cannot be selectively removed; fail the whole group
        // before it mutates anything, retaining each incoming replacement source.
        const auto ordinaryResults = sink->CompletedPaths();
        // A failed or missing root callback can leave partial output whose
        // identity is unknown. Do not infer safety from an incomplete list.
        const auto safety = EvaluateReplacementSafety(ordinarySubmittedCount, sink->HasFailures(), ordinaryResults, replacementTargets);
        if (!cancelRequested_ && safety != ReplacementSafety::Safe) {
            replacementRefused = true;
            for (const auto& target : replacementTargets) {
                submissionFailures.push_back({target.source, HRESULT_FROM_WIN32(
                    safety == ReplacementSafety::Incomplete ? ERROR_OPERATION_ABORTED : ERROR_ALREADY_EXISTS)});
            }
        } else if (!cancelRequested_) {
            replacementPerformed = true;
            submitResult = replacementOperation->PerformOperations();
            replacementOperation->GetAnyOperationsAborted(&operationsAborted);
        }
    }
    // When Shell aborts the ordinary phase due to an error, its callbacks do
    // not describe the queued replacements that were never executed. Retain
    // those per-source outcomes unless the user requested cancellation.
    const bool reportUnexecuted = replacementSubmitted && !replacementPerformed && !replacementRefused && !cancelRequested_;
    if (cookie != 0) operation->Unadvise(cookie);
    if (replacementCookie != 0) replacementOperation->Unadvise(replacementCookie);
    const bool cancelled = cancelRequested_ || operationsAborted || submitResult == HRESULT_FROM_WIN32(ERROR_CANCELLED);
    auto failures = sink->Failures();
    failures.insert(failures.end(), submissionFailures.begin(), submissionFailures.end());
    auto allCompletedPaths = sink->CompletedPaths();
    allCompletedPaths.insert(allCompletedPaths.end(), fallbackCompletedPaths.begin(), fallbackCompletedPaths.end());
    const std::vector<ReplacementTarget> noUnexecutedReplacements;
    const std::wstring failureDestination = !request.destination.empty()
        ? request.destination
        : (!request.restorePaths.empty()
            ? std::filesystem::path(request.restorePaths.front().originalPath).parent_path().wstring()
            : std::wstring{});
    CompleteOperationFailures(failures, submitResult, cancelRequested_.load(), request.sources, failureDestination, allCompletedPaths,
                              reportUnexecuted ? replacementTargets : noUnexecutedReplacements);
    failures.insert(failures.end(), rejectedSources.begin(), rejectedSources.end());
    {
        std::vector<std::wstring> extraLockedPaths;
        if (request.kind == FileOperationKind::Move ||
            request.kind == FileOperationKind::Copy ||
            request.kind == FileOperationKind::Restore) {
            for (const auto& target : replacementTargets) {
                if (!target.destination.empty()) {
                    extraLockedPaths.push_back(target.destination);
                }
            }
        }
        PopulateLockAttribution(failures, extraLockedPaths);
    }
    const unsigned int total = static_cast<unsigned int>((std::max)(size_t{1}, request.sources.size() + rejectedSources.size() + skipped));
    const unsigned int completed = sink->Completed() + fallbackCompletedCount;
    // Live progress is byte-based; keep the terminal event consistent with
    // it (full success = 100%) instead of recomputing from item counts.
    const unsigned int percent =
        (!cancelled && failures.empty() && completed >= request.sources.size())
            ? 100u
            : static_cast<unsigned int>((100ull * completed) / total);
    std::vector<std::wstring> affected = request.sources;
    if (!request.destination.empty()) affected.push_back(request.destination);
    if (isBatchedMoveUndo || request.kind == FileOperationKind::Restore) {
        for (const auto& rp : request.restorePaths) {
            if (!rp.originalPath.empty()) {
                affected.push_back(rp.originalPath);
                affected.push_back(std::filesystem::path(rp.originalPath).parent_path().wstring());
            }
        }
    }
    FileOperationEvent completion{cancelled ? FileOperationEventKind::Cancelled : FileOperationEventKind::Completed,
                                  request.kind, {}, completed, total, percent, std::move(failures), std::move(affected)};
    completion.skipped = skipped;
    completion.clearsCutClipboard = request.clearsCutClipboard;
    completion.cutClipboardSequence = request.cutClipboardSequence;
    completion.undoToken = request.undoToken;
    completion.destinationDirectory = request.destination;
    if (request.recordHistory) {
        auto completedPaths = allCompletedPaths;
        if (request.kind == FileOperationKind::Move) {
            // file-operations 6.6: a Replace destroys the previous
            // destination contents, so the entire move batch is ineligible
            // for undo even if Shell returns a callback path with different
            // canonicalization from the preflight source path.
            const bool overwroteExisting = std::any_of(
                request.transferPlan.begin(), request.transferPlan.end(),
                [](const TransferPlanItem& item) { return item.replacesExisting; });
            if (overwroteExisting) {
                completedPaths.clear();
            }
            std::erase_if(completedPaths, [&](const ReversiblePath& path) {
                const auto found = std::find_if(request.transferPlan.begin(), request.transferPlan.end(), [&](const TransferPlanItem& item) {
                    return _wcsicmp(item.source.c_str(), path.originalPath.c_str()) == 0;
                });
                return found != request.transferPlan.end() && found->replacesExisting;
            });
            if (!completedPaths.empty()) completion.reversibleOperation = ReversibleOperation{ReversibleOperationKind::Move, std::move(completedPaths)};
        } else if (request.kind == FileOperationKind::Delete && request.recycle) {
            std::erase_if(completedPaths, [](const ReversiblePath& path) { return path.shellItemId.empty(); });
            if (!completedPaths.empty()) completion.reversibleOperation = ReversibleOperation{ReversibleOperationKind::RecycleDelete, std::move(completedPaths)};
        }
    }
    PostEvent(std::move(completion));
    sink->Release();
}

std::wstring DescribeFileOperationFailure(HRESULT error) {
    std::wstring description;
    switch (error) {
        case COPYENGINE_E_SHARING_VIOLATION_SRC:
            description = L"The source file is in use. Close the app using it, then try the operation again.";
            break;
        case COPYENGINE_E_SHARING_VIOLATION_DEST:
            description = L"The destination file is in use. Close the app using it, then try the operation again.";
            break;
        case HRESULT_FROM_WIN32(ERROR_SHARING_VIOLATION):
        case HRESULT_FROM_WIN32(ERROR_LOCK_VIOLATION):
            description = L"A file is in use. Close the app using it, then try the operation again.";
            break;
        case E_ACCESSDENIED:
            description = L"Access was denied. Check the file's permissions and read-only setting, or choose another destination.";
            break;
        case HRESULT_FROM_WIN32(ERROR_DISK_FULL):
        case HRESULT_FROM_WIN32(ERROR_HANDLE_DISK_FULL):
            description = L"There is not enough free space. Free space on the destination drive or choose another destination.";
            break;
        case HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND):
        case HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND):
            description = L"A file or folder is no longer available. Check its location and connected drives, then try again.";
            break;
        default: {
            wchar_t message[1024]{};
            const DWORD length = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                nullptr, static_cast<DWORD>(error), 0, message, static_cast<DWORD>(std::size(message)), nullptr);
            if (length > 0) {
                description.assign(message, length);
                while (!description.empty() && std::iswspace(description.back())) description.pop_back();
            }
            if (description.empty()) description = L"Windows could not complete this file operation.";
            break;
        }
    }
    wchar_t code[16]{};
    swprintf_s(code, L"0x%08X", static_cast<unsigned int>(error));
    return description + L" (" + code + L")";
}

void RetainLastOperationFailures(std::vector<FileOperationFailure>& retained, const FileOperationEvent& event) {
    RetainLastOperationFailures(retained, event, event.preservePriorFailures);
}

void RetainLastOperationFailures(std::vector<FileOperationFailure>& retained, const FileOperationEvent& event,
                                 bool aggregateWithExisting) {
    if (event.kind != FileOperationEventKind::Completed && event.kind != FileOperationEventKind::Cancelled) {
        return;
    }
    if (aggregateWithExisting) {
        retained.insert(retained.end(), event.failures.begin(), event.failures.end());
        return;
    }
    // Terminal events are authoritative (including an empty vector, which
    // clears a previous batch's list); Progress ticks never carry failures and
    // must not wipe what a terminal event recorded (design D2).
    retained = event.failures;
}

} // namespace ffui
