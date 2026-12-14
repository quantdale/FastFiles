#pragma once

#include <optional>
#include <string>
#include <vector>

namespace ffprotocol {

enum class ThemePreference { Light, Dark, FollowSystem };
enum class DensityPreference { Compact, Comfortable };
enum class BrowseViewMode { Columns, Details, Grid };

struct DirectoryRule {
    std::wstring path;
    bool include = false;
};

struct VolumeSetting {
    std::wstring key;
    bool enabled = true;
    std::vector<DirectoryRule> rules;
};

struct Settings {
    unsigned schemaVersion = 1;
    std::vector<VolumeSetting> indexing;
    std::wstring defaultSearchScope = L"Everywhere";
    bool retainSearchHistory = true;
    ThemePreference theme = ThemePreference::FollowSystem;
    DensityPreference density = DensityPreference::Compact;
    BrowseViewMode defaultViewMode = BrowseViewMode::Columns;
    std::wstring startupLocation = L"This PC";
    bool restorePreviousSession = true;
    bool showHiddenFiles = false;
    bool foldersFirst = true;
    bool naturalSort = true;
    std::wstring preferredTerminal = L"Auto";
    bool previewEnabled = true;
    unsigned long long maxAutoPreviewBytes = 16ULL * 1024ULL * 1024ULL;
    unsigned long long vacuumIntervalHours = 24;
    unsigned long long vacuumSizeGrowthPercent = 10;
    std::vector<std::pair<std::wstring, std::wstring>> storageCategories;
};

// The general settings file used to carry a separate, display-oriented
// shortcut list. It is retained only as a one-time migration input; runtime
// shortcut state belongs to the UI command system's dedicated configuration.
struct LegacyShortcutSettings {
    bool sectionPresent = false;
    bool valid = true;
    std::vector<std::pair<std::wstring, std::wstring>> bindings;
};

// All file mutation is performed by FastFiles. Engine calls Load only.
std::wstring SettingsPath();
std::wstring ShortcutSettingsPath();
Settings DefaultSettings();
// JSON object input is limited to 1 MiB and 64 nested containers. Invalid
// sections fall back independently; duplicate keys and non-object roots are
// rejected. Fallback never rewrites the original. When requested, a complete
// bounded input snapshot is preserved as .bak (backup failures are logged).
Settings LoadSettings(bool preserveCorruptFile = true);
LegacyShortcutSettings LoadLegacyShortcutSettings();
// Uses exclusive temporary creation plus atomic replacement, never truncating
// stale temporary links. Returns false above the reader's byte limit.
bool SaveSettings(const Settings& settings);
bool ResetSettings();
bool IsPathIncluded(const VolumeSetting& volume, const std::wstring& canonicalPath) noexcept;

} // namespace ffprotocol
