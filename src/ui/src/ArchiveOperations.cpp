#include "ArchiveOperations.h"

#include <algorithm>
#include <cwctype>
#include <filesystem>

namespace ffui {
namespace {

constexpr size_t kMaxArchiveListingBytes = 32 * 1024 * 1024;
constexpr ULONGLONG kProcessTimeoutMs = 120000;

std::wstring SystemTarPath() {
    wchar_t sysDir[MAX_PATH]{};
    const UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return L"C:\\Windows\\System32\\tar.exe";
    return std::wstring(sysDir) + L"\\tar.exe";
}

// Formats a single Windows command-line argument following CommandLineToArgvW
// escaping rules (including doubling trailing backslashes before the closing quote).
std::wstring QuoteArg(const std::wstring& arg) {
    std::wstring out = L"\"";
    size_t backslashes = 0;
    for (wchar_t ch : arg) {
        if (ch == L'\\') {
            ++backslashes;
        } else if (ch == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
            backslashes = 0;
        } else {
            if (backslashes > 0) {
                out.append(backslashes, L'\\');
                backslashes = 0;
            }
            out.push_back(ch);
        }
    }
    if (backslashes > 0) {
        out.append(backslashes * 2, L'\\');
    }
    out += L"\"";
    return out;
}

bool HasUnsafeArchiveEntry(const std::string& entry) {
    if (entry.empty()) return false;
    if (entry.find('\0') != std::string::npos) return true;
    if (entry[0] == '/' || entry[0] == '\\') return true;
    if (entry.size() >= 2 && entry[1] == ':') return true;

    size_t start = 0;
    while (start <= entry.size()) {
        const size_t sep = entry.find_first_of("/\\", start);
        const size_t len = (sep == std::string::npos) ? (entry.size() - start) : (sep - start);
        if (len == 2 && entry[start] == '.' && entry[start + 1] == '.') {
            return true;
        }
        if (sep == std::string::npos) break;
        start = sep + 1;
    }
    return false;
}

std::wstring UniquePath(const std::filesystem::path& dir, const std::wstring& stem, const std::wstring& ext) {
    std::error_code ec;
    std::filesystem::path candidate = dir / (stem + ext);
    if (!std::filesystem::exists(candidate, ec) && !ec) return candidate.wstring();
    for (int i = 2; i < 1000; ++i) {
        ec.clear();
        candidate = dir / (stem + L" (" + std::to_wstring(i) + L")" + ext);
        if (!std::filesystem::exists(candidate, ec) && !ec) return candidate.wstring();
    }
    return candidate.wstring();
}

ArchiveWorker& SharedArchiveWorker() {
    static ArchiveWorker instance;
    return instance;
}

} // namespace

ArchiveWorker::~ArchiveWorker() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        destroying_ = true;
    }
    CancelAndJoin();
}

void ArchiveWorker::CancelAndJoin() {
    cancelled_.store(true, std::memory_order_release);
    std::vector<TrackedWorker> toJoin;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        for (HANDLE hProc : activeProcesses_) {
            if (hProc != nullptr) {
                TerminateProcess(hProc, 1);
            }
        }
        toJoin = std::move(workers_);
        workers_.clear();
    }
    // Joining outside mutex_ avoids deadlocking with worker exit cleanup.
    toJoin.clear();
}

void ArchiveWorker::LaunchTask(std::function<void(const std::atomic<bool>&)> task) {
    std::vector<TrackedWorker> finished;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (destroying_) return;
        if (workers_.empty()) {
            cancelled_.store(false, std::memory_order_release);
        }
        for (auto it = workers_.begin(); it != workers_.end();) {
            if (it->done && it->done->load(std::memory_order_acquire)) {
                finished.push_back(std::move(*it));
                it = workers_.erase(it);
            } else {
                ++it;
            }
        }
        auto doneFlag = std::make_shared<std::atomic<bool>>(false);
        TrackedWorker tw;
        tw.done = doneFlag;
        tw.thread = std::jthread([this, doneFlag, t = std::move(task)]() {
            t(cancelled_);
            doneFlag->store(true, std::memory_order_release);
        });
        workers_.push_back(std::move(tw));
    }
    finished.clear();
}

namespace {

bool RunHiddenProcessTracked(const std::wstring& exePath, const std::wstring& cmdLine,
                             const std::wstring& workingDir, const std::atomic<bool>& cancelled,
                             std::mutex& procMutex, std::vector<HANDLE>& activeProcesses,
                             DWORD& outExitCode, std::string* outStdout = nullptr,
                             bool* outListingLimitExceeded = nullptr) {
    if (outListingLimitExceeded) *outListingLimitExceeded = false;
    if (cancelled.load(std::memory_order_acquire)) return false;

    SECURITY_ATTRIBUTES sa{};
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;

    HANDLE readPipe = nullptr;
    HANDLE writePipe = nullptr;
    if (outStdout) {
        if (!CreatePipe(&readPipe, &writePipe, &sa, 0)) return false;
        SetHandleInformation(readPipe, HANDLE_FLAG_INHERIT, 0);
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW | (outStdout ? STARTF_USESTDHANDLES : 0u);
    si.wShowWindow = SW_HIDE;
    if (outStdout) {
        si.hStdOutput = writePipe;
        si.hStdError = writePipe;
    }

    PROCESS_INFORMATION pi{};
    std::wstring mutableCmd = cmdLine;
    const BOOL ok = CreateProcessW(
        exePath.c_str(), mutableCmd.data(), nullptr, nullptr, outStdout ? TRUE : FALSE,
        CREATE_NO_WINDOW, nullptr, workingDir.empty() ? nullptr : workingDir.c_str(), &si, &pi);
    if (writePipe) CloseHandle(writePipe);
    if (!ok) {
        if (readPipe) CloseHandle(readPipe);
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(procMutex);
        activeProcesses.push_back(pi.hProcess);
    }
    auto unregisterProcess = [&]() {
        std::lock_guard<std::mutex> lock(procMutex);
        std::erase(activeProcesses, pi.hProcess);
    };

    bool completed = false;
    bool aborted = false;
    const ULONGLONG startMs = GetTickCount64();

    auto drainPipe = [&]() -> bool {
        if (!readPipe || !outStdout) return true;
        char buf[4096];
        for (;;) {
            DWORD avail = 0;
            if (!PeekNamedPipe(readPipe, nullptr, 0, nullptr, &avail, nullptr) || avail == 0) {
                break;
            }
            const DWORD toRead = (std::min)(avail, static_cast<DWORD>(sizeof(buf)));
            DWORD bytesRead = 0;
            if (!ReadFile(readPipe, buf, toRead, &bytesRead, nullptr) || bytesRead == 0) {
                break;
            }
            outStdout->append(buf, bytesRead);
            if (outStdout->size() > kMaxArchiveListingBytes) {
                if (outListingLimitExceeded) *outListingLimitExceeded = true;
                return false;
            }
        }
        return true;
    };

    for (;;) {
        if (cancelled.load(std::memory_order_acquire) || (GetTickCount64() - startMs) >= kProcessTimeoutMs) {
            aborted = true;
            break;
        }
        if (!drainPipe()) {
            aborted = true;
            break;
        }
        const DWORD waitRes = WaitForSingleObject(pi.hProcess, 50);
        if (waitRes == WAIT_OBJECT_0) {
            if (!drainPipe()) {
                aborted = true;
            } else {
                completed = true;
            }
            break;
        }
        if (waitRes != WAIT_TIMEOUT) {
            aborted = true;
            break;
        }
    }

    if (aborted) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 5000);
    }

    unregisterProcess();
    if (readPipe) CloseHandle(readPipe);
    outExitCode = 1;
    if (completed) {
        GetExitCodeProcess(pi.hProcess, &outExitCode);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return completed;
}

} // namespace

bool IsSupportedArchivePath(const std::wstring& path) {
    std::wstring ext = std::filesystem::path(path).extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return ext == L".zip" || ext == L".tar" || ext == L".tgz" || ext == L".gz" ||
           ext == L".jar" || ext == L".nupkg" || ext == L".whl";
}

void ArchiveWorker::CompressToZipAsync(const std::vector<std::wstring>& sourcePaths,
                                       const std::wstring& destinationDirectory,
                                       std::function<void(ArchiveOperationResult)> onComplete) {
    LaunchTask([this, sourcePaths, destinationDirectory, onComplete = std::move(onComplete)](
                   const std::atomic<bool>& cancelled) {
        ArchiveOperationResult res;
        if (sourcePaths.empty()) {
            res.summary = L"No items selected to compress.";
            if (onComplete) onComplete(std::move(res));
            return;
        }
        const std::filesystem::path parentDir = destinationDirectory.empty()
            ? std::filesystem::path(sourcePaths.front()).parent_path()
            : std::filesystem::path(destinationDirectory);
        const std::wstring baseStem = sourcePaths.size() == 1
            ? std::filesystem::path(sourcePaths.front()).stem().wstring()
            : L"Archive";
        const std::wstring zipPath = UniquePath(parentDir, baseStem.empty() ? L"Archive" : baseStem, L".zip");

        const std::wstring tarExe = SystemTarPath();
        std::wstring cmd = QuoteArg(tarExe) + L" -a -cf " + QuoteArg(zipPath);
        size_t entryCount = 0;
        for (const auto& sp : sourcePaths) {
            const std::filesystem::path p(sp);
            const std::wstring leaf = p.filename().wstring();
            if (leaf.empty()) continue;
            const std::wstring pDir = p.parent_path().empty() ? parentDir.wstring() : p.parent_path().wstring();
            // Guard against tar.exe option/archive-inclusion injection on leading '-' or '@'.
            const std::wstring safeLeaf = (leaf.front() == L'-' || leaf.front() == L'@')
                ? (L"./" + leaf)
                : leaf;
            // Always emit explicit -C <dir> per entry because bsdtar treats -C as sticky.
            if (!pDir.empty()) {
                cmd += L" -C " + QuoteArg(pDir) + L" " + QuoteArg(safeLeaf);
            } else {
                cmd += L" " + QuoteArg(safeLeaf);
            }
            ++entryCount;
        }

        if (entryCount == 0) {
            res.summary = L"No items selected to compress.";
            if (onComplete) onComplete(std::move(res));
            return;
        }

        DWORD exitCode = 1;
        if (RunHiddenProcessTracked(tarExe, cmd, parentDir.wstring(), cancelled, mutex_, activeProcesses_, exitCode) &&
            exitCode == 0) {
            res.succeeded = true;
            res.outputPath = zipPath;
            res.summary = L"Created " + std::filesystem::path(zipPath).filename().wstring();
        } else {
            res.summary = cancelled.load(std::memory_order_acquire)
                ? L"Archive creation cancelled."
                : L"Failed to create ZIP archive.";
        }
        if (onComplete) onComplete(std::move(res));
    });
}

void ArchiveWorker::ExtractArchiveAsync(const std::wstring& archivePath,
                                        const std::wstring& destinationDirectory,
                                        std::function<void(ArchiveOperationResult)> onComplete) {
    LaunchTask([this, archivePath, destinationDirectory, onComplete = std::move(onComplete)](
                   const std::atomic<bool>& cancelled) {
        ArchiveOperationResult res;
        std::error_code existsEc;
        if (archivePath.empty() || !std::filesystem::exists(archivePath, existsEc) || existsEc) {
            res.summary = L"Archive file no longer exists.";
            if (onComplete) onComplete(std::move(res));
            return;
        }
        const std::wstring tarExe = SystemTarPath();
        // Safety check: list entire archive contents and reject Zip Slip / absolute path traversal.
        std::string listing;
        DWORD listExit = 1;
        bool listingLimitExceeded = false;
        const std::wstring listCmd = QuoteArg(tarExe) + L" -tf " + QuoteArg(archivePath);
        if (!RunHiddenProcessTracked(tarExe, listCmd, L"", cancelled, mutex_, activeProcesses_, listExit,
                                     &listing, &listingLimitExceeded) || listExit != 0) {
            if (listingLimitExceeded) {
                res.summary = L"Extraction blocked: archive listing exceeds safety limit.";
            } else if (cancelled.load(std::memory_order_acquire)) {
                res.summary = L"Archive extraction cancelled.";
            } else {
                res.summary = L"Could not inspect archive contents.";
            }
            if (onComplete) onComplete(std::move(res));
            return;
        }
        size_t pos = 0;
        while (pos < listing.size()) {
            size_t eol = listing.find('\n', pos);
            if (eol == std::string::npos) eol = listing.size();
            std::string entry = listing.substr(pos, eol - pos);
            while (!entry.empty() && (entry.back() == '\r' || entry.back() == '\n')) entry.pop_back();
            if (HasUnsafeArchiveEntry(entry)) {
                res.summary = L"Extraction blocked: archive contains unsafe path traversal entries.";
                if (onComplete) onComplete(std::move(res));
                return;
            }
            pos = eol + 1;
        }

        const std::filesystem::path archP(archivePath);
        const std::filesystem::path baseDir = destinationDirectory.empty()
            ? archP.parent_path()
            : std::filesystem::path(destinationDirectory);
        const std::wstring outDir = UniquePath(baseDir, archP.stem().wstring().empty() ? L"Extracted" : archP.stem().wstring(), L"");
        std::error_code ec;
        std::filesystem::create_directories(outDir, ec);
        if (ec) {
            res.summary = L"Could not create extraction folder.";
            if (onComplete) onComplete(std::move(res));
            return;
        }

        DWORD extractExit = 1;
        const std::wstring extractCmd = QuoteArg(tarExe) + L" -xf " + QuoteArg(archivePath) + L" -C " + QuoteArg(outDir);
        if (RunHiddenProcessTracked(tarExe, extractCmd, outDir, cancelled, mutex_, activeProcesses_, extractExit) &&
            extractExit == 0) {
            res.succeeded = true;
            res.outputPath = outDir;
            res.summary = L"Extracted to " + std::filesystem::path(outDir).filename().wstring();
        } else {
            res.summary = cancelled.load(std::memory_order_acquire)
                ? L"Archive extraction cancelled."
                : L"Archive extraction failed.";
        }
        if (onComplete) onComplete(std::move(res));
    });
}

void CompressToZipAsync(const std::vector<std::wstring>& sourcePaths,
                        const std::wstring& destinationDirectory,
                        std::function<void(ArchiveOperationResult)> onComplete) {
    SharedArchiveWorker().CompressToZipAsync(sourcePaths, destinationDirectory, std::move(onComplete));
}

void ExtractArchiveAsync(const std::wstring& archivePath,
                         const std::wstring& destinationDirectory,
                         std::function<void(ArchiveOperationResult)> onComplete) {
    SharedArchiveWorker().ExtractArchiveAsync(archivePath, destinationDirectory, std::move(onComplete));
}

void CancelAndJoinArchiveOperations() {
    SharedArchiveWorker().CancelAndJoin();
}

} // namespace ffui
