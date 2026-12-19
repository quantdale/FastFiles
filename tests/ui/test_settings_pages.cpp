// Headless regression for Settings tab membership and native overlay
// z-order layout flags. The Indexing page previously hid the rule list and
// exclude checkbox and never showed them again.

#include "ffui/NativeOverlayLayout.h"
#include "ffui/SettingsPages.h"

#include <cstdlib>
#include "../TestSupport.h"

using namespace fftest;
using namespace ffui;

namespace {

void TestIndexingPageIncludesRuleChrome() {
    Check(SettingsControlOnPage(kSettingsRuleList, 3),
          "Indexing page includes the include/exclude rule list");
    Check(SettingsControlOnPage(kSettingsExcludeRule, 3),
          "Indexing page includes the Exclude rule checkbox");
    Check(SettingsControlOnPage(kSettingsVolumeList, 3),
          "Indexing page includes the volume list");
    Check(!SettingsControlOnPage(kSettingsRuleList, 0),
          "General page does not include the rule list");
    Check(!SettingsControlOnPage(kSettingsExcludeRule, 1),
          "Search page does not include the Exclude rule checkbox");
}

void TestGeneralPageKeepsDensityAndTheme() {
    Check(SettingsControlOnPage(kSettingsThemeCombo, 0), "General page includes Theme");
    Check(SettingsControlOnPage(kSettingsDensityCombo, 0), "General page includes Density");
    Check(SettingsControlOnPage(kSettingsPreviewCheck, 0), "General page includes preview");
    Check(!SettingsControlOnPage(kSettingsThemeCombo, 3),
          "Indexing page does not include Theme");
}

void TestGeneralPageCarriesRowGrammar() {
    // ui-overhaul phase 10: the General page owns its section headers and
    // helper text, and no other page shows that chrome.
    Check(SettingsControlOnPage(kSettingsAppearanceHeader, 0) &&
              SettingsControlOnPage(kSettingsAppearanceHint, 0),
          "General page includes the Appearance header and helper text");
    Check(SettingsControlOnPage(kSettingsPreviewHeader, 0) &&
              SettingsControlOnPage(kSettingsPreviewSizeHint, 0),
          "General page includes the Preview header and size helper text");
    Check(!SettingsControlOnPage(kSettingsAppearanceHeader, 1) &&
              !SettingsControlOnPage(kSettingsPreviewSizeHint, 3),
          "section headers and helper text stay off other pages");
}

void TestUnknownPageShowsNothing() {
    Check(SettingsPageVisibleControls(-1) == 0, "unknown negative page shows no controls");
    Check(SettingsPageVisibleControls(6) == 0, "page index past Shortcuts shows no controls");
}

void TestHighBit64ControlsAndVacuumControls() {
    struct PageExpectation {
        SettingsPageControl control;
        int expectedPage;
        const char* label;
    };
    const PageExpectation cases[] = {
        {kSettingsViewModeLabel, 0, "kSettingsViewModeLabel (bit 32)"},
        {kSettingsViewModeCombo, 0, "kSettingsViewModeCombo (bit 33)"},
        {kSettingsSearchScopeLabel, 1, "kSettingsSearchScopeLabel (bit 34)"},
        {kSettingsStartupBrowse, 2, "kSettingsStartupBrowse (bit 35)"},
        {kSettingsShowHidden, 2, "kSettingsShowHidden (bit 36)"},
        {kSettingsFoldersFirst, 2, "kSettingsFoldersFirst (bit 37)"},
        {kSettingsNaturalSort, 2, "kSettingsNaturalSort (bit 38)"},
        {kSettingsTerminalLabel, 2, "kSettingsTerminalLabel (bit 39)"},
        {kSettingsTerminalCombo, 2, "kSettingsTerminalCombo (bit 40)"},
        {kSettingsVacuumIntervalLabel, 3, "kSettingsVacuumIntervalLabel (bit 41)"},
        {kSettingsVacuumIntervalEdit, 3, "kSettingsVacuumIntervalEdit (bit 42)"},
        {kSettingsVacuumGrowthLabel, 3, "kSettingsVacuumGrowthLabel (bit 43)"},
        {kSettingsVacuumGrowthEdit, 3, "kSettingsVacuumGrowthEdit (bit 44)"},
    };
    for (const auto& entry : cases) {
        Check((static_cast<std::uint64_t>(entry.control) >> 32) != 0,
              "64-bit SettingsPageControl value sits above bit 31 without truncation");
        for (int page = 0; page < 6; ++page) {
            const bool onPage = SettingsControlOnPage(entry.control, page);
            Check(onPage == (page == entry.expectedPage), entry.label);
        }
    }
    const std::uint64_t generalMask = SettingsPageVisibleControls(0);
    const std::uint64_t indexingMask = SettingsPageVisibleControls(3);
    Check((generalMask & kSettingsThemeLabel) != 0 && (generalMask & kSettingsViewModeCombo) != 0,
          "General page preserves both low-32 and high-32 bits together");
    Check((indexingMask & kSettingsVacuumIntervalEdit) != 0 && (indexingMask & kSettingsRuleList) != 0,
          "Indexing page preserves both low-32 and high-32 bits together");
}

void TestNativeOverlayLayoutKeepsZOrder() {
    // Load through locals so /analyze C6326 does not treat the flag contract
    // as a constant-vs-constant comparison.
    UINT workspaceFlags = 0;
    UINT paletteFlags = 0;
    workspaceFlags |= kNativeWorkspaceLayoutFlags;
    paletteFlags |= kPaletteOverlayLayoutFlags;
    Check((workspaceFlags & SWP_NOZORDER) != 0,
          "Search/Storage layout must not raise z-order over the palette");
    Check((workspaceFlags & SWP_NOACTIVATE) != 0,
          "Search/Storage layout does not activate on reposition");
    Check((paletteFlags & SWP_SHOWWINDOW) != 0,
          "palette overlay layout shows the dimmer/edit/list");
    Check((paletteFlags & SWP_NOZORDER) == 0,
          "palette overlay is allowed to raise above workspace lists");
}

}  // namespace

int main() {
    TestIndexingPageIncludesRuleChrome();
    TestGeneralPageKeepsDensityAndTheme();
    TestGeneralPageCarriesRowGrammar();
    TestUnknownPageShowsNothing();
    TestHighBit64ControlsAndVacuumControls();
    TestNativeOverlayLayoutKeepsZOrder();
    return fftest::FailureCount() == 0 ? EXIT_SUCCESS : EXIT_FAILURE;
}
