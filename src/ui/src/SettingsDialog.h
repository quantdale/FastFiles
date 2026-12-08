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
