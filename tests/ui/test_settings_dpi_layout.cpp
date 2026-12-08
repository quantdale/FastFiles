#include "SettingsDialog.h"
#include "../TestSupport.h"

#include <cmath>
#include <iostream>
#include <string>
#include <vector>

namespace {

using fftest::Check;

void CheckMsg(bool condition, const std::string& description) {
    fftest::Check(condition, description.c_str());
}

struct NamedRect {
    std::string name;
    RECT rect{};
};

bool RectInsideClient(const RECT& r, int width, int height) {
    return r.left >= 0 && r.top >= 0 && r.right > r.left && r.bottom > r.top &&
           r.right <= width && r.bottom <= height;
}

bool RectsOverlap(const RECT& a, const RECT& b) {
    return a.left < b.right && b.left < a.right && a.top < b.bottom && b.top < a.bottom;
}

// ComboBox SetWindowPos height includes the dropdown popup (200 DIP). For
// closed-state non-overlap checks, clamp combo height to the standard 28 DIP.
RECT ClosedComboRect(const RECT& comboRect, float scale) {
    const int closedH = static_cast<int>(28.0f * scale + 0.5f);
    return RECT{comboRect.left, comboRect.top, comboRect.right, comboRect.top + closedH};
}

void CheckPageBoundsAndNonOverlap(const std::string& pageName,
                                  const ffui::SettingsDialogLayout& layout,
                                  const std::vector<NamedRect>& pageControls) {
    std::vector<NamedRect> all = {
        {"tabControl", layout.tabControl},
        {"okButton", layout.okButton},
        {"cancelButton", layout.cancelButton},
    };
    all.insert(all.end(), pageControls.begin(), pageControls.end());

    for (const auto& item : all) {
        CheckMsg(RectInsideClient(item.rect, layout.clientWidth, layout.clientHeight),
                 pageName + " / " + item.name + " fits inside client bounds without clipping");
    }
    for (size_t i = 0; i < all.size(); ++i) {
        for (size_t j = i + 1; j < all.size(); ++j) {
            CheckMsg(!RectsOverlap(all[i].rect, all[j].rect),
                     pageName + ": " + all[i].name + " does not overlap " + all[j].name);
        }
    }
}

bool ScalesProportionally(int baseValue, int scaledValue, float scale) {
    const int expected = static_cast<int>(static_cast<float>(baseValue) * scale + 0.5f);
    return std::abs(scaledValue - expected) <= 1;
}

void CheckRectScalesProportionally(const std::string& label, const RECT& base, const RECT& scaled, float scale) {
    CheckMsg(ScalesProportionally(base.left, scaled.left, scale), label + " left scales proportionally");
    CheckMsg(ScalesProportionally(base.top, scaled.top, scale), label + " top scales proportionally");
    CheckMsg(ScalesProportionally(base.right - base.left, scaled.right - scaled.left, scale),
             label + " width scales proportionally");
    CheckMsg(ScalesProportionally(base.bottom - base.top, scaled.bottom - scaled.top, scale),
             label + " height scales proportionally");
}

} // namespace

int main() {
    const auto layout96 = ffui::ComputeSettingsLayout(1.0f);
    const auto layout144 = ffui::ComputeSettingsLayout(1.5f);
    const auto layout192 = ffui::ComputeSettingsLayout(2.0f);

    Check(layout96.clientWidth == 620 && layout96.clientHeight == 520, "96 DPI client dimensions are 620x520");
    Check(layout144.clientWidth == 930 && layout144.clientHeight == 780, "144 DPI client dimensions are 930x780");
    Check(layout192.clientWidth == 1240 && layout192.clientHeight == 1040, "192 DPI client dimensions are 1240x1040");

    const struct {
        const char* label;
        float scale;
        ffui::SettingsDialogLayout layout;
    } cases[] = {
        {"96dpi", 1.0f, layout96},
        {"144dpi", 1.5f, layout144},
        {"192dpi", 2.0f, layout192},
    };

    for (const auto& c : cases) {
        const std::string p = c.label;
        const auto& l = c.layout;

        // Page 0: General
        CheckPageBoundsAndNonOverlap(p + " General", l, {
            {"appearanceHeader", l.appearanceHeader},
            {"themeLabel", l.themeLabel},
            {"themeCombo", ClosedComboRect(l.themeCombo, c.scale)},
            {"densityLabel", l.densityLabel},
            {"densityCombo", ClosedComboRect(l.densityCombo, c.scale)},
            {"appearanceHint", l.appearanceHint},
            {"previewHeader", l.previewHeader},
            {"previewCheck", l.previewCheck},
            {"previewSizeLabel", l.previewSizeLabel},
            {"previewSizeEdit", l.previewSizeEdit},
            {"previewSizeHint", l.previewSizeHint},
        });

        // Page 1: Search
        CheckPageBoundsAndNonOverlap(p + " Search", l, {
            {"searchScopeCombo", ClosedComboRect(l.searchScopeCombo, c.scale)},
            {"retainHistoryCheck", l.retainHistoryCheck},
        });

        // Page 2: Navigation
        CheckPageBoundsAndNonOverlap(p + " Navigation", l, {
            {"startupLabel", l.startupLabel},
            {"startupPathEdit", l.startupPathEdit},
            {"restoreSessionCheck", l.restoreSessionCheck},
        });

        // Page 3: Indexing
        CheckPageBoundsAndNonOverlap(p + " Indexing", l, {
            {"volumeList", l.volumeList},
            {"statusDetail", l.statusDetail},
            {"pauseAllCheck", l.pauseAllCheck},
            {"ruleList", l.ruleList},
            {"addRuleButton", l.addRuleButton},
            {"removeRuleButton", l.removeRuleButton},
            {"moveUpButton", l.moveUpButton},
            {"moveDownButton", l.moveDownButton},
            {"pauseResumeButton", l.pauseResumeButton},
            {"addToIndexingButton", l.addToIndexingButton},
            {"excludeRuleCheck", l.excludeRuleCheck},
        });
        CheckMsg(l.volumeColWidth > 0 && l.statusColWidth > 0 &&
                     l.volumeColWidth + l.statusColWidth <= (l.volumeList.right - l.volumeList.left),
                 p + " Indexing volumeList columns fit within list width");
        CheckMsg(l.ruleColWidth > 0 && l.pathColWidth > 0 &&
                     l.ruleColWidth + l.pathColWidth <= (l.ruleList.right - l.ruleList.left),
                 p + " Indexing ruleList columns fit within list width");

        // Page 4: Storage
        CheckPageBoundsAndNonOverlap(p + " Storage", l, {
            {"categoryList", l.categoryList},
            {"addCategoryButton", l.addCategoryButton},
            {"removeCategoryButton", l.removeCategoryButton},
        });
        CheckMsg(l.categoryColWidth > 0 && l.extensionsColWidth > 0 &&
                     l.categoryColWidth + l.extensionsColWidth <= (l.categoryList.right - l.categoryList.left),
                 p + " Storage categoryList columns fit within list width");

        // Page 5: Shortcuts
        CheckPageBoundsAndNonOverlap(p + " Shortcuts", l, {
            {"shortcutList", l.shortcutList},
            {"resetShortcutsButton", l.resetShortcutsButton},
        });
        CheckMsg(l.commandColWidth > 0 && l.shortcutColWidth > 0 &&
                     l.commandColWidth + l.shortcutColWidth <= (l.shortcutList.right - l.shortcutList.left),
                 p + " Shortcuts shortcutList columns fit within list width");
    }

    // Proportional scaling verification from 96 -> 144 and 96 -> 192 DPI
    for (const auto& target : {std::pair{1.5f, layout144}, std::pair{2.0f, layout192}}) {
        const float scale = target.first;
        const auto& l = target.second;
        const std::string tag = scale == 1.5f ? "144dpi" : "192dpi";
        CheckRectScalesProportionally(tag + " tabControl", layout96.tabControl, l.tabControl, scale);
        CheckRectScalesProportionally(tag + " okButton", layout96.okButton, l.okButton, scale);
        CheckRectScalesProportionally(tag + " cancelButton", layout96.cancelButton, l.cancelButton, scale);
        CheckRectScalesProportionally(tag + " themeCombo", layout96.themeCombo, l.themeCombo, scale);
        CheckRectScalesProportionally(tag + " previewSizeEdit", layout96.previewSizeEdit, l.previewSizeEdit, scale);
        CheckRectScalesProportionally(tag + " startupPathEdit", layout96.startupPathEdit, l.startupPathEdit, scale);
        CheckRectScalesProportionally(tag + " volumeList", layout96.volumeList, l.volumeList, scale);
        CheckRectScalesProportionally(tag + " ruleList", layout96.ruleList, l.ruleList, scale);
        CheckRectScalesProportionally(tag + " categoryList", layout96.categoryList, l.categoryList, scale);
        CheckRectScalesProportionally(tag + " shortcutList", layout96.shortcutList, l.shortcutList, scale);

        CheckMsg(ScalesProportionally(layout96.volumeColWidth, l.volumeColWidth, scale), tag + " volumeColWidth scales");
        CheckMsg(ScalesProportionally(layout96.statusColWidth, l.statusColWidth, scale), tag + " statusColWidth scales");
        CheckMsg(ScalesProportionally(layout96.ruleColWidth, l.ruleColWidth, scale), tag + " ruleColWidth scales");
        CheckMsg(ScalesProportionally(layout96.pathColWidth, l.pathColWidth, scale), tag + " pathColWidth scales");
        CheckMsg(ScalesProportionally(layout96.categoryColWidth, l.categoryColWidth, scale), tag + " categoryColWidth scales");
        CheckMsg(ScalesProportionally(layout96.extensionsColWidth, l.extensionsColWidth, scale), tag + " extensionsColWidth scales");
        CheckMsg(ScalesProportionally(layout96.commandColWidth, l.commandColWidth, scale), tag + " commandColWidth scales");
        CheckMsg(ScalesProportionally(layout96.shortcutColWidth, l.shortcutColWidth, scale), tag + " shortcutColWidth scales");
    }

    if (fftest::FailureCount() > 0) {
        std::cerr << fftest::FailureCount() << " failure(s)\n";
        return 1;
    }
    return 0;
}
