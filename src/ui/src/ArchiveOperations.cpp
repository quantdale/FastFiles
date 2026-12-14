#include "ArchiveOperations.h"

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <thread>

namespace ffui {
namespace {

std::wstring SystemTarPath() {
    wchar_t sysDir[MAX_PATH]{};
    const UINT n = GetSystemDirectoryW(sysDir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return L"C:\\Windows\\System32\\tar.exe";
    return std::wstring(sysDir) + L"\\tar.exe";
}

std::wstring QuoteArg(const std::wstring& arg) {
    std::wstring out = L"\"";
    for (wchar_t ch : arg) {
        if (ch == L'"') out += L"\\\"";
        else out.push_back(ch);
    }
    out += L"\"";
    return out;
}

bool RunHiddenProcess(const std::wstring& exePath, const std::wstring& cmdLine,
                      const std::wstring& workingDir, DWORD& outExitCode, std::string* outStdout = nullptr) {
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

    if (readPipe && outStdout) {
        char buf[4096];
        DWORD bytesRead = 0;
        while (ReadFile(readPipe, buf, sizeof(buf), &bytesRead, nullptr) && bytesRead > 0) {
            outStdout->append(buf, bytesRead);
            if (outStdout->size() > 8 * 1024 * 1024) break;
        }
        CloseHandle(readPipe);
    }

    WaitForSingleObject(pi.hProcess, 120000);
    outExitCode = 1;
    GetExitCodeProcess(pi.hProcess, &outExitCode);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return true;
}

std::wstring UniquePath(const std::filesystem::path& dir, const std::wstring& stem, const std::wstring& ext) {
    std::filesystem::path candidate = dir / (stem + ext);
    if (!std::filesystem::exists(candidate)) return candidate.wstring();
    for (int i = 2; i < 1000; ++i) {
        candidate = dir / (stem + L" (" + std::to_wstring(i) + L")" + ext);
        if (!std::filesystem::exists(candidate)) return candidate.wstring();
    }
    return candidate.wstring();
}

} // namespace

bool IsSupportedArchivePath(const std::wstring& path) {
    std::wstring ext = std::filesystem::path(path).extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return ext == L".zip" || ext == L".tar" || ext == L".tgz" || ext == L".gz";
}

void CompressToZipAsync(const std::vector<std::wstring>& sourcePaths,
                        const std::wstring& destinationDirectory,
                        std::function<void(ArchiveOperationResult)> onComplete) {
    std::thread([sourcePaths, destinationDirectory, onComplete = std::move(onComplete)]() {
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
        for (const auto& sp : sourcePaths) {
            const std::filesystem::path p(sp);
            const std::wstring leaf = p.filename().wstring();
            const std::wstring pDir = p.parent_path().wstring();
            if (!pDir.empty() && _wcsicmp(pDir.c_str(), parentDir.c_str()) != 0) {
                cmd += L" -C " + QuoteArg(pDir) + L" " + QuoteArg(leaf);
            } else {
                cmd += L" " + QuoteArg(leaf);
            }
        }

        DWORD exitCode = 1;
        if (RunHiddenProcess(tarExe, cmd, parentDir.wstring(), exitCode) && exitCode == 0) {
            res.succeeded = true;
            res.outputPath = zipPath;
            res.summary = L"Created " + std::filesystem::path(zipPath).filename().wstring();
        } else {
            res.summary = L"Failed to create ZIP archive.";
        }
        if (onComplete) onComplete(std::move(res));
    }).detach();
}

void ExtractArchiveAsync(const std::wstring& archivePath,
                         const std::wstring& destinationDirectory,
                         std::function<void(ArchiveOperationResult)> onComplete) {
    std::thread([archivePath, destinationDirectory, onComplete = std::move(onComplete)]() {
        ArchiveOperationResult res;
        if (archivePath.empty() || !std::filesystem::exists(archivePath)) {
            res.summary = L"Archive file no longer exists.";
            if (onComplete) onComplete(std::move(res));
            return;
        }
        const std::wstring tarExe = SystemTarPath();
        // Safety check: list archive contents and reject Zip Slip / absolute path traversal.
        std::string listing;
        DWORD listExit = 1;
        const std::wstring listCmd = QuoteArg(tarExe) + L" -tf " + QuoteArg(archivePath);
        if (!RunHiddenProcess(tarExe, listCmd, L"", listExit, &listing) || listExit != 0) {
            res.summary = L"Could not inspect archive contents.";
            if (onComplete) onComplete(std::move(res));
            return;
        }
        size_t pos = 0;
        while (pos < listing.size()) {
            size_t eol = listing.find('\n', pos);
            if (eol == std::string::npos) eol = listing.size();
            std::string entry = listing.substr(pos, eol - pos);
            while (!entry.empty() && (entry.back() == '\r' || entry.back() == '\n')) entry.pop_back();
            if (!entry.empty()) {
                const bool absolute = entry[0] == '/' || entry[0] == '\\' ||
                    (entry.size() >= 2 && entry[1] == ':');
                const bool traversal = entry == ".." || entry.find("../") != std::string::npos ||
                    entry.find("..\\") != std::string::npos || entry.find("/..") != std::string::npos ||
                    entry.find("\\..") != std::string::npos;
                if (absolute || traversal) {
                    res.summary = L"Extraction blocked: archive contains unsafe path traversal entries.";
                    if (onComplete) onComplete(std::move(res));
                    return;
                }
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
        if (RunHiddenProcess(tarExe, extractCmd, outDir, extractExit) && extractExit == 0) {
            res.succeeded = true;
            res.outputPath = outDir;
            res.summary = L"Extracted to " + std::filesystem::path(outDir).filename().wstring();
        } else {
            res.summary = L"Archive extraction failed.";
        }
        if (onComplete) onComplete(std::move(res));
    }).detach();
}

} // namespace ffui
