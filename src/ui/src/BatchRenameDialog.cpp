#include "BatchRenameDialog.h"

#include <commctrl.h>

#include <algorithm>
#include <cwctype>
#include <filesystem>
#include <regex>
#include <unordered_map>

#include "NativeChrome.h"
#include "UITheme.h"

namespace ffui {
namespace {

bool IsInvalidWin32Name(const std::wstring& name) {
    if (name.empty() || name == L"." || name == L"..") return true;
    if (name.back() == L' ' || name.back() == L'.') return true;
    for (wchar_t ch : name) {
        if (ch < 32 || ch == L'<' || ch == L'>' || ch == L':' || ch == L'"' ||
            ch == L'/' || ch == L'\\' || ch == L'|' || ch == L'?' || ch == L'*') {
            return true;
        }
    }
    return false;
}

std::wstring LowerWide(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    return s;
}

std::wstring UpperWide(std::wstring s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towupper(c)); });
    return s;
}

std::wstring TitleCaseWide(std::wstring s) {
    bool startWord = true;
    for (wchar_t& ch : s) {
        if (std::iswalnum(ch)) {
            ch = static_cast<wchar_t>(startWord ? std::towupper(ch) : std::towlower(ch));
            startWord = false;
        } else {
            startWord = true;
        }
    }
    return s;
}

std::wstring ReplaceAllLiteral(const std::wstring& input, const std::wstring& find,
                               const std::wstring& replace, bool caseSensitive) {
    if (find.empty()) return input;
    const std::wstring haystack = caseSensitive ? input : LowerWide(input);
    const std::wstring needle = caseSensitive ? find : LowerWide(find);
    std::wstring out;
    size_t pos = 0;
    while (pos < input.size()) {
        const size_t hit = haystack.find(needle, pos);
        if (hit == std::wstring::npos) {
            out.append(input, pos, std::wstring::npos);
            break;
        }
        out.append(input, pos, hit - pos);
        out.append(replace);
        pos = hit + needle.size();
    }
    return out;
}

std::wstring PadNumber(int value, int width) {
    std::wstring s = std::to_wstring(value);
    if (width > 0 && static_cast<int>(s.size()) < width) {
        s.insert(0, static_cast<size_t>(width) - s.size(), L'0');
    }
    return s;
}

constexpr wchar_t kBatchRenameClassName[] = L"FastFilesBatchRenameDialog";
constexpr int kIdFind = 101;
constexpr int kIdReplace = 102;
constexpr int kIdRegex = 103;
constexpr int kIdCaseSens = 104;
constexpr int kIdPrefix = 105;
constexpr int kIdSuffix = 106;
constexpr int kIdCounter = 107;
constexpr int kIdStartNum = 108;
constexpr int kIdPadNum = 109;
constexpr int kIdCaseCombo = 110;
constexpr int kIdExtEdit = 111;
constexpr int kIdList = 112;
constexpr int kIdApply = 113;
constexpr int kIdCancel = 114;
constexpr int kIdStatus = 115;

struct DialogState {
    std::vector<std::wstring> sources;
    std::vector<BatchRenameEntry> plan;
    std::vector<std::pair<std::wstring, std::wstring>> result;
    bool darkTheme = true;
    bool confirmed = false;
    bool done = false;
    HFONT font = nullptr;
    HBRUSH bgBrush = nullptr;
    HBRUSH editBrush = nullptr;
    HWND findEdit = nullptr;
    HWND replaceEdit = nullptr;
    HWND regexCheck = nullptr;
    HWND caseSensCheck = nullptr;
    HWND prefixEdit = nullptr;
    HWND suffixEdit = nullptr;
    HWND counterCheck = nullptr;
    HWND startEdit = nullptr;
    HWND padEdit = nullptr;
    HWND caseCombo = nullptr;
    HWND extEdit = nullptr;
    HWND listView = nullptr;
    HWND statusLabel = nullptr;
    HWND applyBtn = nullptr;
    HWND cancelBtn = nullptr;

    std::wstring ReadEdit(HWND h) const {
        if (!h) return {};
        const int len = GetWindowTextLengthW(h);
        std::wstring s(static_cast<size_t>((std::max)(0, len)), L'\0');
        if (len > 0) GetWindowTextW(h, s.data(), len + 1);
        return s;
    }

    void RefreshPreview() {
        BatchRenameOptions opts;
        opts.findText = ReadEdit(findEdit);
        opts.replaceText = ReadEdit(replaceEdit);
        opts.useRegex = SendMessageW(regexCheck, BM_GETCHECK, 0, 0) == BST_CHECKED;
        opts.caseSensitive = SendMessageW(caseSensCheck, BM_GETCHECK, 0, 0) == BST_CHECKED;
        opts.prefix = ReadEdit(prefixEdit);
        opts.suffix = ReadEdit(suffixEdit);
        opts.addCounter = SendMessageW(counterCheck, BM_GETCHECK, 0, 0) == BST_CHECKED;
        opts.startNumber = _wtoi(ReadEdit(startEdit).c_str());
        opts.zeroPad = std::clamp(_wtoi(ReadEdit(padEdit).c_str()), 1, 6);
        const int caseSel = static_cast<int>(SendMessageW(caseCombo, CB_GETCURSEL, 0, 0));
        if (caseSel == 1) opts.caseTransform = BatchRenameCase::Lowercase;
        else if (caseSel == 2) opts.caseTransform = BatchRenameCase::Uppercase;
        else if (caseSel == 3) opts.caseTransform = BatchRenameCase::TitleCase;
        opts.newExtension = ReadEdit(extEdit);

        plan = ComputeBatchRenamePlan(sources, opts);

        ListView_DeleteAllItems(listView);
        int changedCount = 0;
        int errorCount = 0;
        for (size_t i = 0; i < plan.size(); ++i) {
            const auto& e = plan[i];
            if (e.changed) ++changedCount;
            if (e.hasError) ++errorCount;
            LVITEMW item{};
            item.mask = LVIF_TEXT;
            item.iItem = static_cast<int>(i);
            item.pszText = const_cast<wchar_t*>(e.originalName.c_str());
            ListView_InsertItem(listView, &item);
            ListView_SetItemText(listView, static_cast<int>(i), 1, const_cast<wchar_t*>(e.proposedName.c_str()));
            const std::wstring st = e.hasError ? e.errorReason : (e.changed ? L"Will rename" : L"Unchanged");
            ListView_SetItemText(listView, static_cast<int>(i), 2, const_cast<wchar_t*>(st.c_str()));
        }
        std::wstring summary = std::to_wstring(changedCount) + L" of " + std::to_wstring(plan.size()) + L" items will be renamed";
        if (errorCount > 0) summary += L" \u2022 " + std::to_wstring(errorCount) + L" conflict/error(s)";
        SetWindowTextW(statusLabel, summary.c_str());
        EnableWindow(applyBtn, changedCount > 0 && errorCount == 0);
    }
};

LRESULT CALLBACK BatchRenameProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<DialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    switch (msg) {
        case WM_NCCREATE: {
            auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }
        case WM_CREATE: {
            state = reinterpret_cast<DialogState*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
            if (!state) return -1;
            const UiTheme theme = GetUiTheme(state->darkTheme);
            const float dpi = ffui::UiDpiScaleForWindow(hwnd);
            auto sc = [dpi](int dip) -> int { return static_cast<int>(static_cast<float>(dip) * dpi + 0.5f); };
            state->bgBrush = CreateSolidBrush(ToColorRef(theme.background));
            state->editBrush = CreateSolidBrush(ToColorRef(theme.surfaceElevated));
            state->font = CreateFontW(-sc(14), 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                      DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                      CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
            ApplyImmersiveDarkTitleBar(hwnd, state->darkTheme);

            auto addLabel = [&](const wchar_t* text, int x, int y, int w, int h) -> HWND {
                HWND ctl = CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE | SS_NOPREFIX,
                                           sc(x), sc(y), sc(w), sc(h), hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
                SendMessageW(ctl, WM_SETFONT, reinterpret_cast<WPARAM>(state->font), TRUE);
                return ctl;
            };
            auto addEdit = [&](int id, const wchar_t* init, int x, int y, int w, int h) -> HWND {
                HWND ctl = CreateWindowExW(WS_EX_CLIENTEDGE, L"EDIT", init,
                                           WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_AUTOHSCROLL,
                                           sc(x), sc(y), sc(w), sc(h), hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                           GetModuleHandleW(nullptr), nullptr);
                SendMessageW(ctl, WM_SETFONT, reinterpret_cast<WPARAM>(state->font), TRUE);
                ApplyNativeExplorerTheme(ctl, state->darkTheme, NativeExplorerTheme::Combo);
                return ctl;
            };
            auto addCheck = [&](int id, const wchar_t* text, int x, int y, int w, int h) -> HWND {
                HWND ctl = CreateWindowExW(0, L"BUTTON", text,
                                           WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_AUTOCHECKBOX,
                                           sc(x), sc(y), sc(w), sc(h), hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
                                           GetModuleHandleW(nullptr), nullptr);
                SendMessageW(ctl, WM_SETFONT, reinterpret_cast<WPARAM>(state->font), TRUE);
                ApplyNativeExplorerTheme(ctl, state->darkTheme);
                return ctl;
            };

            addLabel(L"Find:", 16, 16, 66, 20);
            state->findEdit = addEdit(kIdFind, L"", 86, 14, 190, 24);
            addLabel(L"Replace:", 292, 16, 62, 20);
            state->replaceEdit = addEdit(kIdReplace, L"", 358, 14, 190, 24);
            state->regexCheck = addCheck(kIdRegex, L"Regex", 564, 16, 70, 20);
            state->caseSensCheck = addCheck(kIdCaseSens, L"Match case", 638, 16, 98, 20);

            addLabel(L"Prefix:", 16, 48, 66, 20);
            state->prefixEdit = addEdit(kIdPrefix, L"", 86, 46, 190, 24);
            addLabel(L"Suffix:", 292, 48, 62, 20);
            state->suffixEdit = addEdit(kIdSuffix, L"", 358, 46, 190, 24);
            state->counterCheck = addCheck(kIdCounter, L"Number", 564, 48, 76, 20);
            state->startEdit = addEdit(kIdStartNum, L"1", 644, 46, 40, 24);
            state->padEdit = addEdit(kIdPadNum, L"3", 690, 46, 36, 24);

            addLabel(L"Case:", 16, 80, 66, 20);
            state->caseCombo = CreateWindowExW(0, L"COMBOBOX", L"",
                                               WS_CHILD | WS_VISIBLE | WS_TABSTOP | CBS_DROPDOWNLIST,
                                               sc(86), sc(78), sc(190), sc(120), hwnd,
                                               reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdCaseCombo)),
                                               GetModuleHandleW(nullptr), nullptr);
            SendMessageW(state->caseCombo, WM_SETFONT, reinterpret_cast<WPARAM>(state->font), TRUE);
            ApplyNativeExplorerTheme(state->caseCombo, state->darkTheme, NativeExplorerTheme::Combo);
            SendMessageW(state->caseCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Unchanged"));
            SendMessageW(state->caseCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"lowercase"));
            SendMessageW(state->caseCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"UPPERCASE"));
            SendMessageW(state->caseCombo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(L"Title Case"));
            SendMessageW(state->caseCombo, CB_SETCURSEL, 0, 0);

            addLabel(L"Extension:", 292, 80, 66, 20);
            state->extEdit = addEdit(kIdExtEdit, L"", 358, 78, 120, 24);
            addLabel(L"(optional, e.g. txt)", 486, 80, 180, 20);

            state->listView = CreateWindowExW(
                WS_EX_CLIENTEDGE, WC_LISTVIEWW, L"",
                WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_SHOWSELALWAYS | LVS_NOSORTHEADER,
                sc(16), sc(114), sc(720), sc(310), hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdList)),
                GetModuleHandleW(nullptr), nullptr);
            ListView_SetExtendedListViewStyle(state->listView, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
            SendMessageW(state->listView, WM_SETFONT, reinterpret_cast<WPARAM>(state->font), TRUE);
            ApplyNativeExplorerTheme(state->listView, state->darkTheme);
            ListView_SetBkColor(state->listView, ToColorRef(theme.surfaceElevated));
            ListView_SetTextBkColor(state->listView, ToColorRef(theme.surfaceElevated));
            ListView_SetTextColor(state->listView, ToColorRef(theme.text));

            LVCOLUMNW col{};
            col.mask = LVCF_TEXT | LVCF_WIDTH;
            col.pszText = const_cast<wchar_t*>(L"Original Name");
            col.cx = sc(260);
            ListView_InsertColumn(state->listView, 0, &col);
            col.pszText = const_cast<wchar_t*>(L"New Name");
            col.cx = sc(280);
            ListView_InsertColumn(state->listView, 1, &col);
            col.pszText = const_cast<wchar_t*>(L"Status");
            col.cx = sc(160);
            ListView_InsertColumn(state->listView, 2, &col);
            AttachThemedListHeader(state->listView);

            state->statusLabel = addLabel(L"", 16, 438, 480, 22);
            state->applyBtn = CreateWindowExW(
                0, L"BUTTON", L"Rename", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_DEFPUSHBUTTON,
                sc(544), sc(434), sc(92), sc(30), hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdApply)),
                GetModuleHandleW(nullptr), nullptr);
            SendMessageW(state->applyBtn, WM_SETFONT, reinterpret_cast<WPARAM>(state->font), TRUE);
            ApplyNativeExplorerTheme(state->applyBtn, state->darkTheme);
            state->cancelBtn = CreateWindowExW(
                0, L"BUTTON", L"Cancel", WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
                sc(644), sc(434), sc(92), sc(30), hwnd, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kIdCancel)),
                GetModuleHandleW(nullptr), nullptr);
            SendMessageW(state->cancelBtn, WM_SETFONT, reinterpret_cast<WPARAM>(state->font), TRUE);
            ApplyNativeExplorerTheme(state->cancelBtn, state->darkTheme);

            state->RefreshPreview();
            SetFocus(state->findEdit);
            return 0;
        }
        case WM_ERASEBKGND:
            if (state && state->bgBrush) {
                RECT rc{};
                GetClientRect(hwnd, &rc);
                FillRect(reinterpret_cast<HDC>(wParam), &rc, state->bgBrush);
                return 1;
            }
            break;
        case WM_CTLCOLORSTATIC:
        case WM_CTLCOLORBTN:
            if (state) {
                const UiTheme theme = GetUiTheme(state->darkTheme);
                HDC dc = reinterpret_cast<HDC>(wParam);
                SetTextColor(dc, ToColorRef(theme.text));
                SetBkColor(dc, ToColorRef(theme.background));
                return reinterpret_cast<LRESULT>(state->bgBrush);
            }
            break;
        case WM_CTLCOLOREDIT:
        case WM_CTLCOLORLISTBOX:
            if (state) {
                const UiTheme theme = GetUiTheme(state->darkTheme);
                HDC dc = reinterpret_cast<HDC>(wParam);
                SetTextColor(dc, ToColorRef(theme.text));
                SetBkColor(dc, ToColorRef(theme.surfaceElevated));
                return reinterpret_cast<LRESULT>(state->editBrush);
            }
            break;
        case WM_COMMAND: {
            if (!state) break;
            const int id = LOWORD(wParam);
            const int code = HIWORD(wParam);
            if (id == kIdApply || (id == IDOK && state->applyBtn && IsWindowEnabled(state->applyBtn))) {
                state->result.clear();
                for (const auto& e : state->plan) {
                    if (e.changed && !e.hasError) {
                        state->result.emplace_back(e.sourcePath, e.proposedName);
                    }
                }
                state->confirmed = true;
                state->done = true;
                DestroyWindow(hwnd);
                return 0;
            }
            if (id == kIdCancel || id == IDCANCEL) {
                state->done = true;
                DestroyWindow(hwnd);
                return 0;
            }
            if (code == EN_CHANGE || code == BN_CLICKED || code == CBN_SELCHANGE) {
                state->RefreshPreview();
                return 0;
            }
            break;
        }
        case WM_CLOSE:
            if (state) state->done = true;
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            if (state) {
                if (state->font) DeleteObject(state->font);
                if (state->bgBrush) DeleteObject(state->bgBrush);
                if (state->editBrush) DeleteObject(state->editBrush);
                state->font = nullptr;
                state->bgBrush = nullptr;
                state->editBrush = nullptr;
                state->done = true;
            }
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

} // namespace

std::vector<BatchRenameEntry> ComputeBatchRenamePlan(const std::vector<std::wstring>& sourcePaths,
                                                     const BatchRenameOptions& options) {
    std::vector<BatchRenameEntry> entries;
    entries.reserve(sourcePaths.size());

    bool regexValid = true;
    std::wregex compiledRegex;
    if (options.useRegex && !options.findText.empty()) {
        try {
            auto flags = std::regex_constants::ECMAScript;
            if (!options.caseSensitive) flags |= std::regex_constants::icase;
            compiledRegex = std::wregex(options.findText, flags);
        } catch (const std::regex_error&) {
            regexValid = false;
        }
    }

    int counter = options.startNumber;
    const int step = options.stepNumber == 0 ? 1 : options.stepNumber;
    std::unordered_map<std::wstring, std::vector<size_t>> targetCounts;

    for (size_t i = 0; i < sourcePaths.size(); ++i) {
        std::filesystem::path p(sourcePaths[i]);
        BatchRenameEntry entry;
        entry.sourcePath = sourcePaths[i];
        entry.originalName = p.filename().wstring();
        const bool isDir = std::filesystem::is_directory(p);
        std::wstring stem = isDir ? entry.originalName : p.stem().wstring();
        std::wstring ext = isDir ? L"" : p.extension().wstring();

        if (!regexValid) {
            entry.proposedName = entry.originalName;
            entry.hasError = true;
            entry.errorReason = L"Invalid regex pattern";
            entries.push_back(std::move(entry));
            continue;
        }

        if (!options.findText.empty()) {
            if (options.useRegex) {
                try {
                    stem = std::regex_replace(stem, compiledRegex, options.replaceText);
                } catch (const std::regex_error&) {
                    entry.hasError = true;
                    entry.errorReason = L"Regex replace error";
                }
            } else {
                stem = ReplaceAllLiteral(stem, options.findText, options.replaceText, options.caseSensitive);
            }
        }

        stem = options.prefix + stem + options.suffix;
        if (options.addCounter) {
            if (!stem.empty()) stem += L"_";
            stem += PadNumber(counter, options.zeroPad);
            counter += step;
        }

        switch (options.caseTransform) {
            case BatchRenameCase::Lowercase: stem = LowerWide(stem); break;
            case BatchRenameCase::Uppercase: stem = UpperWide(stem); break;
            case BatchRenameCase::TitleCase: stem = TitleCaseWide(stem); break;
            case BatchRenameCase::Unchanged: break;
        }

        if (!isDir && !options.newExtension.empty()) {
            std::wstring cleanExt = options.newExtension;
            if (cleanExt.front() != L'.') cleanExt.insert(cleanExt.begin(), L'.');
            ext = cleanExt;
        }

        entry.proposedName = stem + ext;
        entry.changed = entry.proposedName != entry.originalName;
        if (!entry.hasError && IsInvalidWin32Name(entry.proposedName)) {
            entry.hasError = true;
            entry.errorReason = L"Invalid filename";
        }

        const std::wstring parentLower = LowerWide(p.parent_path().wstring());
        const std::wstring key = parentLower + L"\\" + LowerWide(entry.proposedName);
        targetCounts[key].push_back(i);
        entries.push_back(std::move(entry));
    }

    for (const auto& [key, indices] : targetCounts) {
        if (indices.size() > 1) {
            for (size_t idx : indices) {
                entries[idx].hasError = true;
                entries[idx].errorReason = L"Duplicate target name";
            }
        }
    }
    return entries;
}

std::vector<std::pair<std::wstring, std::wstring>> ShowBatchRenameDialog(
    HWND owner, const std::vector<std::wstring>& sourcePaths, bool darkTheme) {
    if (sourcePaths.empty()) return {};

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &BatchRenameProc;
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpszClassName = kBatchRenameClassName;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    RegisterClassExW(&wc);

    DialogState state;
    state.sources = sourcePaths;
    state.darkTheme = darkTheme;

    RECT ownerRc{100, 100, 1100, 760};
    if (owner && IsWindow(owner)) GetWindowRect(owner, &ownerRc);
    const float dpi = owner ? ffui::UiDpiScaleForWindow(owner) : 1.0f;
    const int dlgW = static_cast<int>(768.0f * dpi + 0.5f);
    const int dlgH = static_cast<int>(516.0f * dpi + 0.5f);
    const int x = ownerRc.left + ((ownerRc.right - ownerRc.left) - dlgW) / 2;
    const int y = ownerRc.top + ((ownerRc.bottom - ownerRc.top) - dlgH) / 2;

    if (owner) EnableWindow(owner, FALSE);
    HWND dlg = CreateWindowExW(
        WS_EX_DLGMODALFRAME, kBatchRenameClassName, L"Batch Rename \u2014 FastFiles",
        WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU,
        x, y, dlgW, dlgH, owner, nullptr, GetModuleHandleW(nullptr), &state);
    if (!dlg) {
        if (owner) EnableWindow(owner, TRUE);
        return {};
    }

    ShowWindow(dlg, SW_SHOW);
    UpdateWindow(dlg);

    MSG msg{};
    while (!state.done && GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (msg.message == WM_KEYDOWN && msg.wParam == VK_ESCAPE) {
            SendMessageW(dlg, WM_CLOSE, 0, 0);
            continue;
        }
        if (!IsDialogMessageW(dlg, &msg)) {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }

    if (owner) {
        EnableWindow(owner, TRUE);
        SetForegroundWindow(owner);
    }
    return state.confirmed ? state.result : std::vector<std::pair<std::wstring, std::wstring>>{};
}

} // namespace ffui
