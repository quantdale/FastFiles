#include "ffsearch/History.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <exception>
#include <fstream>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "ffprotocol/UiProtocol.h"

namespace ffsearch {

namespace {

constexpr size_t kMaxHistoryLineBytes =
    static_cast<size_t>(ffprotocol::kMaxIndexedSearchQueryLengthChars) * 4 + 64;
constexpr size_t kMaxHistoryFileBytes = 4 * 1024 * 1024;
constexpr size_t kMaxHistoryEntries = 1000;
std::atomic<uint64_t> gTempSaveCounter{0};

// Ordinal case-insensitive equality, matching the case-insensitive matching
// semantics of the search itself and the lexical case-insensitive dedup used
// by the folder history (RecentFolderHistory).
bool EqualsCaseInsensitive(const std::wstring& left, const std::wstring& right) {
    if (left.size() != right.size()) return false;
    return CompareStringOrdinal(left.c_str(), static_cast<int>(left.size()),
                                right.c_str(), static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
}

template <typename Container>
auto FindCaseInsensitive(Container& queries, const std::wstring& query) {
    return std::find_if(queries.begin(), queries.end(),
                        [&query](const std::wstring& entry) { return EqualsCaseInsensitive(entry, query); });
}

// UTF-16 <-> UTF-8 conversion for history persistence. The default C locale
// under which std::wofstream/std::wifstream run truncates non-ASCII wchar_t
// to a single byte, so the history file is written as explicit UTF-8 bytes
// instead (workstream E).
std::optional<std::wstring> Utf8ToWide(const std::string& utf8) {
    if (utf8.empty()) {
        return std::wstring{};
    }
    if (utf8.size() > static_cast<size_t>((std::numeric_limits<int>::max)())) {
        return std::nullopt;
    }
    const int wideLength = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
        static_cast<int>(utf8.size()), nullptr, 0);
    if (wideLength <= 0) {
        return std::nullopt;
    }
    std::wstring result(static_cast<size_t>(wideLength), L'\0');
    if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, utf8.data(),
                            static_cast<int>(utf8.size()), result.data(), wideLength) <= 0) {
        return std::nullopt;
    }
    return result;
}

std::optional<std::string> WideToUtf8(const std::wstring& wide) {
    if (wide.empty()) {
        return std::string{};
    }
    if (wide.size() > static_cast<size_t>((std::numeric_limits<int>::max)())) {
        return std::nullopt;
    }
    const int utf8Length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(),
        static_cast<int>(wide.size()), nullptr, 0, nullptr, nullptr);
    if (utf8Length <= 0) {
        return std::nullopt;
    }
    std::string result(static_cast<size_t>(utf8Length), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(),
                            static_cast<int>(wide.size()), result.data(), utf8Length,
                            nullptr, nullptr) <= 0) {
        return std::nullopt;
    }
    return result;
}

} // namespace

bool SearchHistory::Load(const std::filesystem::path& path) {
    queries_.clear();
    timestamps_.clear();
    std::error_code sizeError;
    const uintmax_t fileSize = std::filesystem::file_size(path, sizeError);
    if (!sizeError && fileSize > kMaxHistoryFileBytes) {
        return false;
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) return true;
    size_t bytesRead = 0;
    for (std::string line; std::getline(input, line);) {
        bytesRead += line.size() + 1;
        if (bytesRead > kMaxHistoryFileBytes) break;
        if (!line.empty() && line.back() == '\r') line.pop_back(); // tolerate legacy text-mode files
        if (line.size() > kMaxHistoryLineBytes) continue;
        const auto wideLine = Utf8ToWide(line);
        if (!wideLine || wideLine->empty()) continue;
        uint64_t timestamp = 0;
        std::wstring query = *wideLine;
        const size_t tab = wideLine->find(L'\t');
        if (tab != std::wstring::npos) {
            try { timestamp = std::stoull(wideLine->substr(0, tab)); } catch (const std::exception&) { timestamp = 0; }
            query = wideLine->substr(tab + 1);
        }
        if (query.size() <= ffprotocol::kMaxIndexedSearchQueryLengthChars && !query.empty() &&
            FindCaseInsensitive(queries_, query) == queries_.end()) {
            queries_.push_back(std::move(query));
            timestamps_.push_back(timestamp);
            if (queries_.size() >= kMaxHistoryEntries) break;
        }
    }
    return !input.bad();
}

bool SearchHistory::Save(const std::filesystem::path& path) const {
    if (path.empty()) return false;
    std::error_code error;
    if (!path.parent_path().empty()) std::filesystem::create_directories(path.parent_path(), error);
    if (error) return false;

    std::string serialized;
    for (size_t index = 0; index < queries_.size(); ++index) {
        if (index >= timestamps_.size() || queries_[index].empty() ||
            queries_[index].size() > ffprotocol::kMaxIndexedSearchQueryLengthChars) {
            return false;
        }
        const auto encoded = WideToUtf8(queries_[index]);
        if (!encoded) {
            return false;
        }
        serialized += std::to_string(timestamps_[index]);
        serialized.push_back('\t');
        serialized += *encoded;
        serialized.push_back('\n');
    }

    // Create a fresh exclusive temp file via CREATE_NEW (never following a
    // pre-existing symlink or racing another saver on a fixed ".tmp" name).
    const DWORD pid = GetCurrentProcessId();
    HANDLE fileHandle = INVALID_HANDLE_VALUE;
    std::filesystem::path temporary;
    for (int attempt = 0; attempt < 64; ++attempt) {
        const uint64_t seq = gTempSaveCounter.fetch_add(1, std::memory_order_relaxed) + 1;
        temporary = std::filesystem::path(
            path.wstring() + L"." + std::to_wstring(pid) + L"." + std::to_wstring(seq) + L".tmp");
        fileHandle = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
        if (fileHandle != INVALID_HANDLE_VALUE) break;
        if (GetLastError() != ERROR_FILE_EXISTS) return false;
    }
    if (fileHandle == INVALID_HANDLE_VALUE) return false;

    bool writeOk = true;
    size_t offset = 0;
    while (offset < serialized.size()) {
        const DWORD chunk = static_cast<DWORD>((std::min)(
            serialized.size() - offset, static_cast<size_t>(1024 * 1024)));
        DWORD written = 0;
        if (!WriteFile(fileHandle, serialized.data() + offset, chunk, &written, nullptr) || written != chunk) {
            writeOk = false;
            break;
        }
        offset += written;
    }
    if (writeOk && !FlushFileBuffers(fileHandle)) {
        writeOk = false;
    }
    CloseHandle(fileHandle);
    if (!writeOk) {
        DeleteFileW(temporary.c_str());
        return false;
    }
    if (!MoveFileExW(temporary.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(temporary.c_str());
        return false;
    }
    return true;
}

bool SearchHistory::Clear(const std::filesystem::path& path) {
    queries_.clear();
    timestamps_.clear();
    std::error_code error;
    std::filesystem::remove(path, error);
    return !error;
}

bool SearchHistory::Record(std::wstring query, const std::filesystem::path& path, size_t limit) {
    // A query above the protocol maximum is a hard rejection (false), unlike
    // the benign no-op cases handled inside RecordQuery (recording disabled,
    // empty query), which keep succeeding without touching the file.
    if (query.size() > ffprotocol::kMaxIndexedSearchQueryLengthChars) return false;
    if (!RecordQuery(std::move(query), limit)) return true;
    return Save(path);
}

bool SearchHistory::RecordQuery(std::wstring query, size_t limit) {
    if (!recordingEnabled_ || query.empty()) return false;
    if (query.size() > ffprotocol::kMaxIndexedSearchQueryLengthChars) return false;
    const auto existing = FindCaseInsensitive(queries_, query);
    if (existing != queries_.end()) {
        const size_t index = static_cast<size_t>(existing - queries_.begin());
        queries_.erase(existing);
        timestamps_.erase(timestamps_.begin() + static_cast<std::ptrdiff_t>(index));
    }
    queries_.insert(queries_.begin(), std::move(query));
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    timestamps_.insert(timestamps_.begin(), static_cast<uint64_t>(now));
    if (queries_.size() > limit) {
        queries_.resize(limit);
        timestamps_.resize(limit);
    }
    return true;
}

} // namespace ffsearch
