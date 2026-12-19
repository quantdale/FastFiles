#pragma once

#include <cstdint>

namespace ffui {

// Headless membership of Settings dialog controls on each tab. SwitchPage
// consumes this so a hide-all/show-some edit cannot drop Indexing rules or
// other page chrome. final-product-completion-and-production-readiness:
// the Indexing page previously hid `ruleList_` / `excludeRuleCheck_` and
// never showed them again.

enum class SettingsPage : int {
    General = 0,
    Search = 1,
    Navigation = 2,
    Indexing = 3,
    Storage = 4,
    Shortcuts = 5,
};

enum SettingsPageControl : std::uint64_t {
    kSettingsThemeLabel = 1ull << 0,
    kSettingsThemeCombo = 1ull << 1,
    kSettingsDensityLabel = 1ull << 2,
    kSettingsDensityCombo = 1ull << 3,
    kSettingsPreviewCheck = 1ull << 4,
    kSettingsPreviewSizeLabel = 1ull << 5,
    kSettingsPreviewSizeEdit = 1ull << 6,
    kSettingsSearchScope = 1ull << 7,
    kSettingsRetainHistory = 1ull << 8,
    kSettingsStartupLabel = 1ull << 9,
    kSettingsStartupPath = 1ull << 10,
    kSettingsRestoreSession = 1ull << 11,
    kSettingsVolumeList = 1ull << 12,
    kSettingsRuleList = 1ull << 13,
    kSettingsStatusDetail = 1ull << 14,
    kSettingsAddRule = 1ull << 15,
    kSettingsExcludeRule = 1ull << 16,
    kSettingsRemoveRule = 1ull << 17,
    kSettingsMoveUp = 1ull << 18,
    kSettingsMoveDown = 1ull << 19,
    kSettingsPauseAll = 1ull << 20,
    kSettingsPauseResume = 1ull << 21,
    kSettingsAddToIndexing = 1ull << 22,
    kSettingsCategoryList = 1ull << 23,
    kSettingsAddCategory = 1ull << 24,
    kSettingsRemoveCategory = 1ull << 25,
    kSettingsShortcutList = 1ull << 26,
    kSettingsResetShortcuts = 1ull << 27,
    // ui-overhaul phase 10: the General page's setting-row grammar (section
    // headers + helper text) so rows carry a title/description structure
    // instead of a flat label/control list.
    kSettingsAppearanceHeader = 1ull << 28,
    kSettingsAppearanceHint = 1ull << 29,
    kSettingsPreviewHeader = 1ull << 30,
    kSettingsPreviewSizeHint = 1ull << 31,
    kSettingsViewModeLabel = 1ull << 32,
    kSettingsViewModeCombo = 1ull << 33,
    kSettingsSearchScopeLabel = 1ull << 34,
    kSettingsStartupBrowse = 1ull << 35,
    kSettingsShowHidden = 1ull << 36,
    kSettingsFoldersFirst = 1ull << 37,
    kSettingsNaturalSort = 1ull << 38,
    kSettingsTerminalLabel = 1ull << 39,
    kSettingsTerminalCombo = 1ull << 40,
    kSettingsVacuumIntervalLabel = 1ull << 41,
    kSettingsVacuumIntervalEdit = 1ull << 42,
    kSettingsVacuumGrowthLabel = 1ull << 43,
    kSettingsVacuumGrowthEdit = 1ull << 44,
};

inline std::uint64_t SettingsPageVisibleControls(int pageIndex) {
    switch (pageIndex) {
        case 0:
            return kSettingsThemeLabel | kSettingsThemeCombo | kSettingsDensityLabel | kSettingsDensityCombo |
                   kSettingsViewModeLabel | kSettingsViewModeCombo |
                   kSettingsPreviewCheck | kSettingsPreviewSizeLabel | kSettingsPreviewSizeEdit |
                   kSettingsAppearanceHeader | kSettingsAppearanceHint | kSettingsPreviewHeader |
                   kSettingsPreviewSizeHint;
        case 1:
            return kSettingsSearchScopeLabel | kSettingsSearchScope | kSettingsRetainHistory;
        case 2:
            return kSettingsStartupLabel | kSettingsStartupPath | kSettingsStartupBrowse |
                   kSettingsRestoreSession | kSettingsShowHidden | kSettingsFoldersFirst |
                   kSettingsNaturalSort | kSettingsTerminalLabel | kSettingsTerminalCombo;
        case 3:
            return kSettingsVolumeList | kSettingsRuleList | kSettingsStatusDetail | kSettingsAddRule |
                   kSettingsExcludeRule | kSettingsRemoveRule | kSettingsMoveUp | kSettingsMoveDown |
                   kSettingsPauseAll | kSettingsPauseResume | kSettingsAddToIndexing |
                   kSettingsVacuumIntervalLabel | kSettingsVacuumIntervalEdit |
                   kSettingsVacuumGrowthLabel | kSettingsVacuumGrowthEdit;
        case 4:
            return kSettingsCategoryList | kSettingsAddCategory | kSettingsRemoveCategory;
        case 5:
            return kSettingsShortcutList | kSettingsResetShortcuts;
        default:
            return 0;
    }
}

inline bool SettingsControlOnPage(std::uint64_t control, int pageIndex) {
    return (SettingsPageVisibleControls(pageIndex) & control) != 0;
}

}  // namespace ffui
