#pragma once

#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <vector>
#include <windows.h>

#include "ffprotocol/Settings.h"
#include "ffprotocol/UiProtocol.h"
#include "CommandSystem.h"
#include "NavigationWorkspace.h"

namespace ffui {

class EngineClient;

struct VolumeToggle {
    std::wstring path;
    std::wstring displayName;
    bool indexed = false;     // checkbox state (as persisted via SaveCurrentPage)
    bool inSelection = false; // true when the persisted volume list has an entry for this drive
};

struct SettingsDialogLayout {
    int clientWidth = 0;
    int clientHeight = 0;

    RECT tabControl{};
    RECT okButton{};
    RECT cancelButton{};

    // General page
    RECT appearanceHeader{};
    RECT themeLabel{};
    RECT themeCombo{};
    RECT densityLabel{};
    RECT densityCombo{};
    RECT appearanceHint{};
    RECT previewHeader{};
    RECT previewCheck{};
    RECT previewSizeLabel{};
    RECT previewSizeEdit{};
    RECT previewSizeHint{};

    // Search page
    RECT searchScopeCombo{};
    RECT retainHistoryCheck{};

    // Navigation page
    RECT startupLabel{};
    RECT startupPathEdit{};
    RECT restoreSessionCheck{};

    // Indexing page
    RECT volumeList{};
    int volumeColWidth = 0;
    int statusColWidth = 0;
    RECT statusDetail{};
    RECT pauseAllCheck{};
    RECT ruleList{};
    int ruleColWidth = 0;
    int pathColWidth = 0;
    RECT addRuleButton{};
    RECT removeRuleButton{};
    RECT moveUpButton{};
    RECT moveDownButton{};
    RECT pauseResumeButton{};
    RECT addToIndexingButton{};
    RECT excludeRuleCheck{};

    // Storage page
    RECT categoryList{};
    int categoryColWidth = 0;
    int extensionsColWidth = 0;
    RECT addCategoryButton{};
    RECT removeCategoryButton{};

    // Shortcuts page
    RECT shortcutList{};
    int commandColWidth = 0;
    int shortcutColWidth = 0;
    RECT resetShortcutsButton{};
};

inline SettingsDialogLayout ComputeSettingsLayout(float dpiScale) {
    const float scale = dpiScale > 0.0f ? dpiScale : 1.0f;
    const auto s = [scale](int dip) -> int {
        return static_cast<int>(static_cast<float>(dip) * scale + 0.5f);
    };
    const auto rect = [&s](int x, int y, int w, int h) -> RECT {
        return RECT{s(x), s(y), s(x + w), s(y + h)};
    };

    constexpr int kDialogW = 620;
    constexpr int kDialogH = 520;
    constexpr int kPad = 12;
    constexpr int kTabH = 32;
    constexpr int kCtrlH = 32;

    SettingsDialogLayout out{};
    out.clientWidth = s(kDialogW);
    out.clientHeight = s(kDialogH);

    out.tabControl = rect(kPad, kPad, kDialogW - 2 * kPad, kTabH);
    out.okButton = rect(kDialogW - 180, kDialogH - (kCtrlH + kPad), 80, kCtrlH);
    out.cancelButton = rect(kDialogW - 90, kDialogH - (kCtrlH + kPad), 80, kCtrlH);

    // General page
    out.appearanceHeader = rect(kPad, 48, 200, 18);
    out.themeLabel = rect(kPad, 74, 90, 20);
    out.themeCombo = rect(kPad + 100, 70, 200, 200);
    out.densityLabel = rect(kPad, 108, 90, 20);
    out.densityCombo = rect(kPad + 100, 104, 200, 200);
    out.appearanceHint = rect(kPad, 142, 460, 18);
    out.previewHeader = rect(kPad, 170, 200, 18);
    out.previewCheck = rect(kPad + 100, 194, 220, 22);
    out.previewSizeLabel = rect(kPad, 224, 240, 20);
    out.previewSizeEdit = rect(kPad + 100, 248, 200, kCtrlH);
    out.previewSizeHint = rect(kPad, 286, 460, 18);

    // Search page
    out.searchScopeCombo = rect(kPad + 100, 50, 200, 200);
    out.retainHistoryCheck = rect(kPad + 100, 92, 220, 22);

    // Navigation page
    out.startupLabel = rect(kPad + 100, 50, 160, 20);
    out.startupPathEdit = rect(kPad + 100, 75, 300, kCtrlH);
    out.restoreSessionCheck = rect(kPad + 100, 116, 260, 22);

    // Indexing page
    constexpr int kIndexLeftW = 472;
    constexpr int kIndexRightX = 496;
    constexpr int kIndexRightW = 112;
    out.volumeList = rect(kPad, 50, kIndexLeftW, 174);
    out.volumeColWidth = s(340);
    out.statusColWidth = s(124);
    out.statusDetail = rect(kPad, 228, kIndexLeftW, 44);
    out.pauseAllCheck = rect(kPad, 276, 220, 22);
    out.ruleList = rect(kPad, 304, kIndexLeftW, 152);
    out.ruleColWidth = s(70);
    out.pathColWidth = s(394);
    out.addRuleButton = rect(kIndexRightX, 50, kIndexRightW, kCtrlH);
    out.removeRuleButton = rect(kIndexRightX, 86, kIndexRightW, kCtrlH);
    out.moveUpButton = rect(kIndexRightX, 122, kIndexRightW, kCtrlH);
    out.moveDownButton = rect(kIndexRightX, 158, kIndexRightW, kCtrlH);
    out.pauseResumeButton = rect(kIndexRightX, 194, kIndexRightW, kCtrlH);
    out.addToIndexingButton = rect(kIndexRightX, 230, kIndexRightW, kCtrlH);
    out.excludeRuleCheck = rect(kIndexRightX, 276, kIndexRightW, 22);

    // Storage page
    constexpr int kListW = 496;
    constexpr int kActionX = 520;
    constexpr int kActionW = 88;
    out.categoryList = rect(kPad, 50, kListW, 200);
    out.categoryColWidth = s(150);
    out.extensionsColWidth = s(336);
    out.addCategoryButton = rect(kActionX, 50, kActionW, kCtrlH);
    out.removeCategoryButton = rect(kActionX, 88, kActionW, kCtrlH);

    // Shortcuts page
    out.shortcutList = rect(kPad, 50, kListW, 200);
    out.commandColWidth = s(260);
    out.shortcutColWidth = s(220);
    out.resetShortcutsButton = rect(kActionX, 50, kActionW, kCtrlH);

    return out;
}

class SettingsDialog {
public:
    SettingsDialog() = default;
    ~SettingsDialog();

    bool Initialize(HWND owner, ffprotocol::Settings* settings,
                    const CommandRegistry* commandRegistry, ShortcutMap* shortcuts,
                    NavigationWorkspace* navigationWorkspace,
                    std::function<void()> onChanged);
    void Show();
    void Hide();
    bool Visible() const { return visible_; }
    bool HandleMessage(MSG& msg);

    // settings-and-appearance §7.3: the engine client used to fetch the
    // per-volume index-health report for the Indexing page's status
    // column and explanation text.
    void SetEngineClient(EngineClient* client) { engineClient_ = client; }
    // Privileged-path connection state (from the engine's status badge
    // stream); folded into the per-volume derivation the same way the
    // headline badge does it, so status display and badge never diverge.
    void SetEngineActive(bool active);
    // settings-and-appearance §5.4: dark/light theme for the dialog. Called by
    // WindowShell::ApplyTheme (which also publishes gUiDarkTheme); stores the
    // flag, re-creates the themed background brush, re-applies the DWM dark
    // title bar, and repaints the dialog + its controls.
    void SetDarkTheme(bool dark);
    void OnDpiChanged();

private:
    static LRESULT CALLBACK WndProcThunk(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam);
    // §5.4: rebuilds themeBrush_ from the active theme's background token.
    void UpdateThemeBrush();
    // §5.4: applies (or removes) the Win11 immersive dark title bar on dialog_.
    void ApplyDwmDarkTitleBar();
    // final-product-completion-and-production-readiness: Explorer/CFD visual
    // styles so tab, lists, combos, and edits follow the shell theme.
    void ApplyNativeControlThemes();
    // §5.4: shared WM_CTLCOLOR* helper — sets DC text/bk colors from the active
    // theme and returns the themed background brush for the control/dialog.
    HBRUSH ThemeControlColor(HDC hdc);
    int Scaled(int dipValue) const;
    void RebuildFonts();
    void LayoutControls();

    void CreateControls(HWND hwnd);
    void PopulateGeneralPage();
    void PopulateSearchPage();
    void PopulateNavigationPage();
    void PopulateIndexingPage();
    void PopulateStoragePage();
    void PopulateShortcutsPage();
    void SaveCurrentPage();
    void SwitchPage(int pageIndex);
    void UpdateVolumeList();
    void UpdateRuleList();
    void AddVolumeRule();
    void RemoveVolumeRule();
    void MoveVolumeRuleUp();
    void MoveVolumeRuleDown();
    void ResetShortcuts();
    void BeginShortcutEdit(int row);
    void FinishShortcutEdit(bool accept);
    static LRESULT CALLBACK ShortcutEditProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
                                             UINT_PTR subclassId, DWORD_PTR referenceData);
    // Storage page inline editor (category name / extensions cells).
    void BeginCategoryEdit(int row, int column);
    void FinishCategoryEdit(bool accept);
    static LRESULT CALLBACK CategoryEditProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
                                             UINT_PTR subclassId, DWORD_PTR referenceData);
    void CenterWindow(HWND child, HWND parent);
    // §7.3: requests the engine's per-volume condition report and
    // re-renders the Indexing page's status column + explanation text.
    void RefreshVolumeStatuses();
    void ApplyVolumeStatuses(const std::vector<ffprotocol::VolumeStatusRecord>& records);
    std::wstring StatusTextForVolume(size_t volumeIndex) const;
    void UpdateStatusExplanation(size_t volumeIndex);
    // §9.1: sends the control-plane pause/resume request (global or
    // per-volume, for the currently selected volume) and re-reads status.
    void ToggleSelectedVolumePause();
    void ToggleGlobalPause(bool paused);
    // §9.3: persists the selected pending volume into the volume selection
    // and notifies the engine, without an application restart.
    void AddPendingVolumeToIndexing();

    HWND owner_ = nullptr;
    HWND dialog_ = nullptr;
    HWND tabControl_ = nullptr;
    HWND okButton_ = nullptr;
    HWND cancelButton_ = nullptr;
    ffprotocol::Settings* settings_ = nullptr;
    // Draft copy of the settings edited by the dialog. All edits (rules,
    // categories, page controls) land here and are committed to *settings_
    // only on OK, so Cancel / close discards them.
    ffprotocol::Settings settingsDraft_;
    const CommandRegistry* commandRegistry_ = nullptr;
    ShortcutMap* shortcuts_ = nullptr;
    ShortcutMap shortcutDraft_;
    NavigationWorkspace* navigationWorkspace_ = nullptr;
    EngineClient* engineClient_ = nullptr;
    std::function<void()> onChanged_;
    bool visible_ = false;
    bool engineActive_ = false;
    // §5.4: active theme flag (mirrors gUiDarkTheme, which WindowShell owns)
    // and the dialog background brush created from GetUiTheme(darkTheme_).back-
    // ground; returned from WM_CTLCOLORDLG/WM_CTLCOLOR* so statics/edits/list-
    // boxes are never blinding-white in dark mode. Freed in ~SettingsDialog.
    bool darkTheme_ = false;
    HBRUSH themeBrush_ = nullptr;
    // ui-v3 settings: product typography for every child control (created once
    // in Initialize, DPI-scaled, freed with the dialog).
    HFONT bodyFont_ = nullptr;

    // Search page controls
    HWND searchScopeCombo_ = nullptr;
    HWND retainHistoryCheck_ = nullptr;

    // Navigation page controls
    HWND startupLabel_ = nullptr;
    HWND startupPathEdit_ = nullptr;
    HWND restoreSessionCheck_ = nullptr;

    // Indexing page controls
    HWND volumeList_ = nullptr;
    HWND ruleList_ = nullptr;
    HWND statusDetail_ = nullptr; // §7.3: headline + conditions explanation text
    HWND addRuleButton_ = nullptr;
    HWND excludeRuleCheck_ = nullptr;
    HWND removeRuleButton_ = nullptr;
    HWND moveUpButton_ = nullptr;
    HWND moveDownButton_ = nullptr;
    HWND pauseAllCheck_ = nullptr;   // §9.1: global pause/resume
    HWND pauseResumeButton_ = nullptr; // §9.1: per-volume pause/resume
    HWND addToIndexingButton_ = nullptr; // §9.3: add pending volume to the selection
    std::vector<VolumeToggle> volumes_;
    // drive letter ('C', ...) -> engine-reported condition flags
    std::map<uint8_t, uint8_t> volumeStatusFlags_;
    // true once a status report has arrived since the last refresh request;
    // gates the "Checking…" placeholder so pre-report volumes never render
    // as stale/unhealthy.
    bool volumeStatusReceived_ = false;

    // General page controls
    HWND themeLabel_ = nullptr;
    HWND themeCombo_ = nullptr;
    HWND densityLabel_ = nullptr;
    HWND densityCombo_ = nullptr;
    HWND previewCheck_ = nullptr;
    HWND previewSizeLabel_ = nullptr;
    HWND previewSizeEdit_ = nullptr;
    // ui-overhaul phase 10: setting-row grammar chrome (section header + helper
    // text) so the General page reads as structured rows, not a flat list.
    HWND appearanceHeader_ = nullptr;
    HWND appearanceHint_ = nullptr;
    HWND previewHeader_ = nullptr;
    HWND previewSizeHint_ = nullptr;

    // Storage page controls
    HWND categoryList_ = nullptr;
    HWND addCategoryButton_ = nullptr;
    HWND removeCategoryButton_ = nullptr;
    HWND categoryEdit_ = nullptr;
    int categoryEditRow_ = -1;
    int categoryEditColumn_ = -1;

    // Shortcuts page controls
    HWND shortcutList_ = nullptr;
    HWND resetShortcutsButton_ = nullptr;
    HWND shortcutEdit_ = nullptr;
    int shortcutEditRow_ = -1;
    std::wstring shortcutEditCommand_;
    // Shared lifetime token guarding async RequestVolumeStatus callbacks
    // against use-after-free when the dialog is destroyed while in flight.
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
};

} // namespace ffui
