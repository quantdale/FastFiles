#pragma once

#include <windows.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace ffui {

enum class BatchRenameCase {
    Unchanged,
    Lowercase,
    Uppercase,
    TitleCase,
};

struct BatchRenameOptions {
    std::wstring findText;
    std::wstring replaceText;
    bool useRegex = false;
    bool caseSensitive = false;
    std::wstring prefix;
    std::wstring suffix;
    bool addCounter = false;
    int startNumber = 1;
    int stepNumber = 1;
    int zeroPad = 3;
    BatchRenameCase caseTransform = BatchRenameCase::Unchanged;
    std::wstring newExtension; // empty => keep original extension
};

struct BatchRenameEntry {
    std::wstring sourcePath;
    std::wstring originalName;
    std::wstring proposedName;
    bool changed = false;
    bool hasError = false;
    std::wstring errorReason;
};

// Pure headless planner for Batch Rename — computes proposed filenames,
// validates Win32 filename legality, and detects intra-batch collisions.
std::vector<BatchRenameEntry> ComputeBatchRenamePlan(const std::vector<std::wstring>& sourcePaths,
                                                     const BatchRenameOptions& options);

// Extended planner that also checks unselected sibling collisions on disk via `pathExists`.
std::vector<BatchRenameEntry> ComputeBatchRenamePlan(
    const std::vector<std::wstring>& sourcePaths,
    const BatchRenameOptions& options,
    const std::function<bool(const std::wstring&)>& pathExists);

// Shows the modal themed Batch Rename dialog. Returns the confirmed rename pairs
// (sourcePath -> newFileName) when the user clicks Rename, or an empty vector on cancel.
std::vector<std::pair<std::wstring, std::wstring>> ShowBatchRenameDialog(
    HWND owner, const std::vector<std::wstring>& sourcePaths, bool darkTheme);

} // namespace ffui
