#include "OwnedMessageDrain.h"
#include "SearchPanel.h"
#include "ffui/SearchRowLayout.h"


#include "ffsearch/Path.h"
#include "ffprotocol/Diagnostics.h"
#include "IconCache.h"
#include "OleDragDrop.h"
#include "UITheme.h"
#include "UiAnimation.h"
#include "UiComponents.h" // ui-v3 search: shared chip/pill/focus GDI grammar
#include "Util.h"
#include "ffui/SearchResultMetadata.h" // indexed-search-allocated-size D7: shared Size-on-Disk wording
#include "ffui/DisplayPath.h"
#include "ffui/NativeOverlayLayout.h"
#include "ffui/SearchTabOrder.h" // ui-v3 search a11y hardening: headless Tab-order seam
#include "ffui/SearchFiltersDisclosure.h"
#include "ffui/SearchSnapshotRefresh.h"
#include "SearchUiaProvider.h" // semantic-uia-core-surfaces 4.2
#include "SearchButtonUiaProvider.h"
#include "UiaHostQuery.h"
#include "UiaProviderBase.h" // ui-v3 search a11y hardening: shared COM provider foundation

#include <array>
#include <algorithm>
#include <commctrl.h>
#include <commoncontrols.h>
#include <cmath>
#include <cwctype>
#include <d2d1.h>
#include <dwrite.h>
#include <fstream>
#include <shellapi.h>
#include <shlobj.h>
#include <unordered_map>
#include <windowsx.h>
#include <wrl/client.h>
#include <wrl/implements.h> // Microsoft::WRL::Make

namespace ffui {
namespace {
constexpr int kQueryId = 7101;
constexpr int kScopeId = 7102;
constexpr int kSortId = 7103;
constexpr int kListId = 7104;
constexpr int kClearHistoryId = 7105;
constexpr int kSortDirectionId = 7107;
// ui-v3 search a11y: the Filters disclosure is a real button so it stays in
// the UIA tree (and keyboard order) even while the row it reveals is hidden.
constexpr int kFiltersToggleId = kSearchFiltersControlId;
constexpr UINT_PTR kDebounceTimer = 7106;
constexpr UINT kDebounceMilliseconds = 125;
constexpr UINT kSearchUiaQuery = WM_APP + 84;
constexpr UINT kSearchUiaAction = WM_APP + 85;
constexpr UINT kSearchUiaActivate = WM_APP + 86;
// Coalesces search-history disk flushes: recording only marks the store dirty
// and arms this timer, so a burst of recorded queries costs one write.
constexpr UINT_PTR kHistorySaveTimer = 7108;
constexpr UINT kHistorySaveCoalesceMilliseconds = 1500;
constexpr size_t kMaxUiSearchResults = 10000;

// ui-v3 search: indeterminate progress cue while a query runs. The timer is
// armed only for the duration of the search (UpdateStatus) and killed on
// completion/hide — no idle animation ever runs.
constexpr UINT_PTR kProgressTimer = 7109;
// Services a snapshot refresh that DecideSearchSnapshotRefresh coalesced away
// while the panel stayed visible. The rate-limit interval itself lives with
// that decision in ffui/SearchSnapshotRefresh.h.
constexpr UINT_PTR kSnapshotRefreshTimer = 7111;
constexpr UINT kProgressTimerMilliseconds = 33;
constexpr float kProgressSweepSeconds = 1.4f;
// ui-v3 search: query-first surface geometry (DIP). Collapsed rows reclaim
// the old permanent-filter band for results; expanding adds one combo row.
constexpr float kSurfaceInsetDip = 12.0f;
constexpr float kQueryRowHeightDip = UiMetrics::kControlHeight;
constexpr float kFilterBarHeightDip = UiMetrics::kControlHeight;
constexpr float kFilterRowHeightDip = UiMetrics::kControlHeight; // expanded scope/sort/direction row
constexpr float kRowGapDip = UiMetrics::kSpaceS;
constexpr float kListBottomMarginDip = 12.0f;
constexpr float kCompactBreakWidthDip = 698.0f; // same break as the previous layout
constexpr float kScopeWidthDip = 210.0f;
constexpr float kSortWidthDip = 126.0f;
constexpr float kDirectionWidthDip = 146.0f;
constexpr float kClearHistoryWidthDip = 126.0f;
// ui-v3 search a11y: shared geometry for the real Filters disclosure button.
// Reposition places the child control with these values (owner coordinates)
// and PaintFilterBar reserves the same span before the first chip (bar-client
// coordinates), so the painted row and the placed control never drift.
constexpr float kFiltersToggleInsetDip = UiMetrics::kSpaceXs; // inset from the bar's left edge
constexpr float kFiltersToggleWidthDip = 64.0f;               // chevron + label at a comfortable target width
constexpr float kFiltersToggleGapDip = UiMetrics::kSpaceS;    // gap between the toggle and the first chip
constexpr float kComboDropdownHeightPx = 300.0f; // closed height is font-driven
constexpr float kSpaceClearArrowMarginDip = 20.0f; // keeps the affordance clear of the combo arrow
// ui-v3 search: filter-bar hit regions.
constexpr int kChipNone = -1;
// ui-v3 search: the disclosure pill became a real child button; only the
// scope/sort chips remain filter-bar hit-test regions.
constexpr int kChipScope = 1;
constexpr int kChipSort = 2;
constexpr int kChipQuickBase = 10;

struct QuickFilterChipDef {
    const wchar_t* label;
    const wchar_t* token;
};

constexpr QuickFilterChipDef kQuickFilterChips[8] = {
    {L"Folders",  L"is:folder"},
    {L"Images",   L"kind:image"},
    {L"Docs",     L"kind:document"},
    {L"Code",     L"kind:code"},
    {L"Videos",   L"kind:video"},
    {L"Archives", L"kind:archive"},
    {L">10 MB",   L"size:>10mb"},
    {L"Today",    L"modified:today"},
};

bool QueryContainsTokenInsensitive(const std::wstring& query, const std::wstring& token) {
    if (token.empty() || query.size() < token.size()) return false;
    std::wstring lq = query, lt = token;
    std::transform(lq.begin(), lq.end(), lq.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    std::transform(lt.begin(), lt.end(), lt.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    size_t pos = 0;
    while ((pos = lq.find(lt, pos)) != std::wstring::npos) {
        const bool leftOk = (pos == 0 || iswspace(lq[pos - 1]) != 0);
        const bool rightOk = (pos + lt.size() == lq.size() || iswspace(lq[pos + lt.size()]) != 0);
        if (leftOk && rightOk) return true;
        pos += lt.size();
    }
    return false;
}

std::wstring ToggleQueryToken(const std::wstring& query, const std::wstring& token) {
    std::wstring lq = query, lt = token;
    std::transform(lq.begin(), lq.end(), lq.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    std::transform(lt.begin(), lt.end(), lt.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    size_t pos = 0;
    while ((pos = lq.find(lt, pos)) != std::wstring::npos) {
        const bool leftOk = (pos == 0 || iswspace(lq[pos - 1]) != 0);
        const bool rightOk = (pos + lt.size() == lq.size() || iswspace(lq[pos + lt.size()]) != 0);
        if (leftOk && rightOk) {
            std::wstring out = query.substr(0, pos) + query.substr(pos + lt.size());
            // Collapse double spaces and trim
            std::wstring clean;
            bool prevSpace = true;
            for (wchar_t c : out) {
                if (iswspace(c)) {
                    if (!prevSpace) { clean.push_back(L' '); prevSpace = true; }
                } else {
                    clean.push_back(c); prevSpace = false;
                }
            }
            while (!clean.empty() && clean.back() == L' ') clean.pop_back();
            return clean;
        }
        pos += lt.size();
    }
    std::wstring out = query;
    while (!out.empty() && iswspace(out.back())) out.pop_back();
    if (!out.empty()) out.push_back(L' ');
    out += token;
    return out;
}

// Scale a DIP metric to physical pixels for Win32 control layout. Exact
// int/float overloads so theme-token floats never narrow implicitly at /W4.
int Scaled(int dipValue) {
    return static_cast<int>(ffui::UiScale(static_cast<float>(dipValue)) + 0.5f);
}

int Scaled(float dipValue) {
    return static_cast<int>(ffui::UiScale(dipValue) + 0.5f);
}

// Alpha-composites a translucent theme token over an opaque base color so GDI
// (which has no alpha channel) renders the result Direct2D would.
COLORREF CompositeOver(D2D1_COLOR_F overlay, COLORREF base) {
    const float alpha = overlay.a;
    const auto blend = [alpha](float foreground, BYTE backgroundByte) -> BYTE {
        const float background = static_cast<float>(backgroundByte) / 255.0f;
        const float composited = foreground * alpha + background * (1.0f - alpha);
        return static_cast<BYTE>(static_cast<UINT>(composited * 255.0f + 0.5f));
    };
    return RGB(blend(overlay.r, GetRValue(base)), blend(overlay.g, GetGValue(base)),
               blend(overlay.b, GetBValue(base)));
}

// Quiet disclosure chevron drawn with lines so it never depends on glyph-font
// availability (same grammar as NavigationSidebar).
void DrawChevron(HDC dc, POINT center, int halfWidth, bool expanded, COLORREF color) {
    HPEN pen = CreatePen(PS_SOLID, 1, color);
    if (pen == nullptr) return;
    const int halfHeight = (std::max)(1, halfWidth / 2);
    HBRUSH oldBrush = static_cast<HBRUSH>(SelectObject(dc, GetStockObject(NULL_BRUSH)));
    HPEN oldPen = static_cast<HPEN>(SelectObject(dc, pen));
    if (expanded) {
        MoveToEx(dc, center.x - halfWidth, center.y - halfHeight, nullptr);
        LineTo(dc, center.x, center.y + halfHeight);
        LineTo(dc, center.x + halfWidth, center.y - halfHeight);
    } else {
        MoveToEx(dc, center.x - halfHeight, center.y - halfWidth, nullptr);
        LineTo(dc, center.x + halfHeight, center.y);
        LineTo(dc, center.x - halfHeight, center.y + halfWidth);
    }
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(pen);
}

// ui-v3 search: close/clear affordance drawn with two strokes so it never
// depends on a glyph font being installed.
void DrawCloseGlyph(HDC dc, POINT center, int halfExtent, COLORREF color, int penWidth) {
    HPEN pen = CreatePen(PS_SOLID, penWidth, color);
    if (pen == nullptr) return;
    HBRUSH oldBrush = static_cast<HBRUSH>(SelectObject(dc, GetStockObject(NULL_BRUSH)));
    HPEN oldPen = static_cast<HPEN>(SelectObject(dc, pen));
    MoveToEx(dc, center.x - halfExtent, center.y - halfExtent, nullptr);
    LineTo(dc, center.x + halfExtent, center.y + halfExtent);
    MoveToEx(dc, center.x + halfExtent, center.y - halfExtent, nullptr);
    LineTo(dc, center.x - halfExtent, center.y + halfExtent);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(pen);
}

// Inset keyboard-focus outline, independent of hover/selection (the GDI twin
// of ffui::DrawUiFocusIndicator, matching NavigationSidebar's ring grammar).
void DrawGdiFocusRing(HDC dc, const RECT& rect, int radius, COLORREF color) {
    const int inset = Scaled(UiMetrics::kSpaceXxs) + 1;
    const RECT ring{rect.left + inset, rect.top + inset, rect.right - inset, rect.bottom - inset};
    const int width = ring.right - ring.left;
    const int height = ring.bottom - ring.top;
    if (width <= 0 || height <= 0) return;
    radius = std::clamp(radius, 0, std::min(width, height) / 2);
    HPEN pen = CreatePen(PS_SOLID, (std::max)(1, Scaled(UiMetrics::kSpaceXxs)), color);
    if (pen == nullptr) return;
    HBRUSH oldBrush = static_cast<HBRUSH>(SelectObject(dc, GetStockObject(NULL_BRUSH)));
    HPEN oldPen = static_cast<HPEN>(SelectObject(dc, pen));
    RoundRect(dc, ring.left, ring.top, ring.right + 1, ring.bottom + 1, radius * 2, radius * 2);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(pen);
}

// ui-v3 search: GDI mirror of ffui::ResolveUiRowPalette so result rows share
// the browse-row state grammar (rest/hover/selected-focused/selected-unfocused
// identical in spirit). High Contrast falls back to system colors; translucent
// overlays composite over the list background.
struct SearchRowPaint {
    COLORREF fill = 0;
    bool hasFill = false;
    COLORREF text = 0;
    COLORREF secondary = 0;   // location/path
    COLORREF tertiary = 0;    // metadata block
};

SearchRowPaint ResolveSearchRowPaint(const UiTheme& theme, UiVisualState state, bool highContrast,
                                     COLORREF background) {
    // ui-overhaul phase 11: consume the shared semantic state resolver so the
    // result list cannot drift from the browse rows or the sidebar; this
    // adapter maps the palette onto the list's four paint roles and composites
    // translucent fills over the list background for GDI.
    const UiStatePalette shared = ResolveUiStatePalette(theme, state, highContrast);
    SearchRowPaint paint{};
    paint.text = ToColorRef(shared.text);
    paint.secondary = ToColorRef(shared.secondary);
    paint.tertiary = ToColorRef(shared.tertiary);
    if (shared.hasFill) {
        paint.fill = highContrast ? ToColorRef(shared.fill) : CompositeOver(shared.fill, background);
        paint.hasFill = true;
    }
    return paint;
}

// Short scope/sort names shared by the chips and the empty-state panel so the
// summary can never drift from what the combos offer.
const wchar_t* ScopeShortName(int index) {
    switch (index) {
        case 0: return L"Current Folder";
        case 1: return L"Current Folder + Subfolders";
        case 2: return L"Current Drive";
        case 3: return L"All Locations";
        default: return L"All Locations";
    }
}

const wchar_t* SortFieldName(int index) {
    switch (index) {
        case 0: return L"Relevance";
        case 1: return L"Filename";
        case 2: return L"Path";
        case 3: return L"Size";
        case 4: return L"Modified";
        case 5: return L"Created";
        case 6: return L"Size on Disk";
        default: return L"Relevance";
    }
}

using Microsoft::WRL::ComPtr;

// Returns the extension of a file name including the leading dot (L".txt"),
// or an empty string when there is no extension. Only used to key the system
// icon cache; directories use ffui::FolderKey() instead.
std::wstring FileExtension(const std::wstring& name) {
    const size_t dot = name.find_last_of(L'.');
    if (dot == std::wstring::npos || dot == 0 || dot + 1 >= name.size()) return {};
    return name.substr(dot);
}

// Represents a seen match span within a candidate name (case-insensitive),
// already expanded to never split a surrogate pair.
struct MatchSpan {
    size_t start = std::wstring::npos;
    size_t count = 0;
};

// Surrogate-pair tests (the SDK does not expose IsHighSurrogate/IsLowSurrogate
// as macros in this build, so they are provided here).
bool IsHighSurrogateChar(wchar_t ch) { return ch >= 0xD800 && ch <= 0xDBFF; }
bool IsLowSurrogateChar(wchar_t ch) { return ch >= 0xDC00 && ch <= 0xDFFF; }

// Finds the first case-insensitive occurrence of term in name and expands the
// boundaries so a surrogate pair is never split: if start lands on a low
// surrogate, back it up to include its leading high surrogate; if end lands on
// a high surrogate, advance it to include the trailing low surrogate.
MatchSpan FindMatchSpan(const std::wstring& name, const std::wstring& term) {
    MatchSpan span;
    if (term.empty() || term.size() > name.size()) return span;
    for (size_t i = 0; i + term.size() <= name.size(); ++i) {
        bool matches = true;
        for (size_t j = 0; matches && j < term.size(); ++j) {
            if (towlower(name[i + j]) != towlower(term[j])) matches = false;
        }
        if (!matches) continue;
        size_t start = i;
        size_t end = start + term.size();
        if (start > 0 && IsLowSurrogateChar(name[start])) --start;
        if (end < name.size() && IsHighSurrogateChar(name[end])) ++end;
        span.start = start;
        span.count = end - start;
        return span;
    }
    return span;
}

// Draws a single untruncated line of text at (x, row.top..row.bottom) with the
// given color, returning the consumed width so callers can append subsequent
// match-span segments immediately after the previous one.
int DrawRowText(HDC dc, HFONT font, int x, const RECT& row, const std::wstring& text, COLORREF color) {
    if (text.empty()) return 0;
    SetTextColor(dc, color);
    HGDIOBJ previous = SelectObject(dc, font);
    SIZE size{};
    GetTextExtentPoint32W(dc, text.c_str(), static_cast<int>(text.size()), &size);
    RECT textRect{x, row.top, row.right, row.bottom};
    DrawTextW(dc, text.c_str(), static_cast<int>(text.size()), &textRect, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    SelectObject(dc, previous);
    return size.cx;
}

LRESULT CALLBACK SearchEditProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
                                UINT_PTR subclassId, DWORD_PTR refData) {
    auto* self = reinterpret_cast<SearchPanel*>(refData);
    if (message == WM_ERASEBKGND) return 1;
    if (message == WM_PAINT) {
        if (self != nullptr) self->PaintSearchEdit(hwnd);
        return 0;
    }
    if (message == WM_SETFOCUS || message == WM_KILLFOCUS) {
        const LRESULT result = DefSubclassProc(hwnd, message, wParam, lParam);
        if (self != nullptr) self->searchEditFocused_ = (message == WM_SETFOCUS);
        InvalidateRect(hwnd, nullptr, FALSE);
        return result;
    }
    if (message == WM_SETTEXT || message == WM_CLEAR || message == WM_CUT || message == WM_PASTE ||
        message == EM_REPLACESEL) {
        const LRESULT result = DefSubclassProc(hwnd, message, wParam, lParam);
        InvalidateRect(hwnd, nullptr, FALSE);
        if (self != nullptr) self->ArmQueryDebounce();
        return result;
    }
    // ui-v3 hardening: keyboard-driven text changes repaint the native edit
    // directly and left stale system-light frames over the custom paint when
    // the queued WM_PAINT raced the input batch. Force our paint after every
    // content-affecting key so the field never shows a native flash.
    if ((message == WM_KEYDOWN || message == WM_CHAR) && self != nullptr) {
        const LRESULT result = DefSubclassProc(hwnd, message, wParam, lParam);
        InvalidateRect(hwnd, nullptr, FALSE);
        return result;
    }
    // ui-v3 search a11y hardening: no dialog manager owns this window, so Tab
    // would die in the edit control; walk the panel's explicit focus order
    // (query -> Filters -> ... -> list -> query) instead. Shift+Tab reverses.
    if (message == WM_KEYDOWN && wParam == VK_TAB && self != nullptr) {
        const bool shiftHeld = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        self->CycleSearchFocus(hwnd, !shiftHeld);
        return 0;
    }
    UNREFERENCED_PARAMETER(subclassId);
    return DefSubclassProc(hwnd, message, wParam, lParam);
}

// ui-v3 search: the filter/disclosure bar replaces the old status STATIC. It
// custom-paints the Filters disclosure pill, active-filter chips, and the live
// status line; hover/click stay inside the subclass so no owner WM_COMMAND
// routing changes.
LRESULT CALLBACK FilterBarProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
                               UINT_PTR subclassId, DWORD_PTR refData) {
    auto* self = reinterpret_cast<SearchPanel*>(refData);
    if (self == nullptr) return DefSubclassProc(hwnd, message, wParam, lParam);
    switch (message) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            self->PaintFilterBar(hwnd);
            return 0;
        case WM_MOUSEMOVE:
            self->HandleFilterBarMouseMove(lParam);
            {
                TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&track);
            }
            break;
        case WM_MOUSELEAVE:
            self->HandleFilterBarMouseLeave();
            break;
        case WM_LBUTTONUP:
            self->HandleFilterBarClick(lParam);
            break;
        default:
            break;
    }
    UNREFERENCED_PARAMETER(subclassId);
    return DefSubclassProc(hwnd, message, wParam, lParam);
}

// ui-v3 search: in-field clear-query affordance. A small STATIC floating over
// the right edge of the query combo; visible only while the edit has text.
LRESULT CALLBACK ClearQueryProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
                                UINT_PTR subclassId, DWORD_PTR refData) {
    auto* self = reinterpret_cast<SearchPanel*>(refData);
    if (self == nullptr) return DefSubclassProc(hwnd, message, wParam, lParam);
    switch (message) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            self->PaintClearQueryButton(hwnd);
            return 0;
        case WM_MOUSEMOVE: {
            if (!self->ClearQueryHot()) {
                self->SetClearQueryHot(true);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&track);
            return 0;
        }
        case WM_MOUSELEAVE:
            self->SetClearQueryHot(false);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_LBUTTONUP:
            self->ClearQueryText();
            return 0;
        case WM_SETCURSOR:
            SetCursor(LoadCursorW(nullptr, IDC_ARROW));
            return TRUE;
        default:
            break;
    }
    UNREFERENCED_PARAMETER(subclassId);
    return DefSubclassProc(hwnd, message, wParam, lParam);
}

// ui-v3 search: hover tracking for the owner-draw push buttons. Native buttons
// report pressed/focus via DRAWITEMSTRUCT but not hover, so the shared proc
// keeps a per-button hot flag keyed by HWND.
// ui-v3 search a11y hardening additions in this proc: WM_GETOBJECT answers
// with the button fixup provider (Button control type + Invoke pattern +
// honest keyboard focusability), Tab walks the panel focus order, and Enter
// activates like a native Space press (no dialog manager owns the window).
LRESULT CALLBACK ButtonHoverProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
                                 UINT_PTR subclassId, DWORD_PTR refData) {
    auto* self = reinterpret_cast<SearchPanel*>(refData);
    if (self != nullptr && message == WM_MOUSEMOVE) {
        self->SetButtonHot(hwnd, true);
        TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
        TrackMouseEvent(&track);
    }
    if (self != nullptr && message == WM_MOUSELEAVE) {
        self->SetButtonHot(hwnd, false);
    }
    if (self != nullptr && message == WM_APP_SEARCH_FILTERS_SET_EXPANDED) {
        self->SetFiltersExpanded(wParam != 0);
        return 0;
    }
    if (message == WM_GETOBJECT && static_cast<LONG>(lParam) == UiaRootObjectId && self != nullptr &&
        self->Visible() && !self->IsUiaClosing()) {
        static thread_local int serving = 0;
        if (serving > 0 || UiaHostQueryGuard::Active(hwnd)) {
            return DefSubclassProc(hwnd, message, wParam, lParam);
        }
        ++serving;
        Microsoft::WRL::ComPtr<IRawElementProviderSimple> fixup = self->UiaButtonFixupProvider(hwnd);
        LRESULT result = 0;
        if (fixup != nullptr) {
            self->MarkUiaHandedOut();
            result = UiaReturnRawElementProvider(hwnd, wParam, lParam, fixup.Get());
        } else {
            result = DefSubclassProc(hwnd, message, wParam, lParam);
        }
        --serving;
        return result;
    }
    if (self != nullptr && message == WM_KEYDOWN && wParam == VK_TAB) {
        const bool shiftHeld = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        self->CycleSearchFocus(hwnd, !shiftHeld);
        return 0;
    }
    if (self != nullptr && message == WM_KEYDOWN && wParam == VK_RETURN) {
        SendMessageW(hwnd, BM_CLICK, 0, 0); // same path a native Space press takes
        return 0;
    }
    UNREFERENCED_PARAMETER(subclassId);
    return DefSubclassProc(hwnd, message, wParam, lParam);
}

std::wstring FormatFileTime(uint64_t ticks) {
    if (ticks == 0) return L"—";
    ULARGE_INTEGER value{};
    value.QuadPart = ticks;
    FILETIME fileTime{value.LowPart, value.HighPart};
    SYSTEMTIME time{};
    if (!FileTimeToSystemTime(&fileTime, &time)) return L"—";
    wchar_t text[32]{};
    swprintf_s(text, L"%04u-%02u-%02u %02u:%02u", time.wYear, time.wMonth, time.wDay, time.wHour, time.wMinute);
    return text;
}

// semantic-uia-core-surfaces 4.2: the result list's subclassed window
// procedure. WM_GETOBJECT (UiaRootObjectId) returns the search fragment
// root; every other message -- including OBJID_CLIENT MSAA queries -- falls
// through to the native ListView, so input, painting, and virtualization
// are untouched.
// ui-v3 search additions (presentation only): a deliberate no-results /
// searching panel replaces the blank list while the result set is empty, and
// row hover is tracked for the shared row-state grammar.
// ui-v3 search a11y hardening: Tab traversal for the expanded-row combos.
// The native ComboBox proc consumes VK_TAB (stranding focus), so the shared
// subclass routes it through the panel's explicit focus-order seam; every
// other key (arrows, F4/Alt+Down, typing) stays native.
LRESULT CALLBACK ComboKeyProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
                              UINT_PTR subclassId, DWORD_PTR refData) {
    auto* self = reinterpret_cast<SearchPanel*>(refData);
    if (self != nullptr && message == WM_KEYDOWN && wParam == VK_TAB) {
        const bool shiftHeld = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
        self->CycleSearchFocus(hwnd, !shiftHeld);
        return 0;
    }
    UNREFERENCED_PARAMETER(subclassId);
    return DefSubclassProc(hwnd, message, wParam, lParam);
}

LRESULT CALLBACK SearchListProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
                                UINT_PTR subclassId, DWORD_PTR refData) {
    auto* self = reinterpret_cast<SearchPanel*>(refData);
    if (self != nullptr) {
        LRESULT result = 0;
        if (self->HandleUiaListMessage(message, lParam, result)) return result;
    }
    if (message == WM_GETOBJECT && static_cast<LONG>(lParam) == UiaRootObjectId && self != nullptr &&
        self->Visible() && !self->IsUiaClosing()) {
        static thread_local int serving = 0;
        if (serving > 0 || UiaHostQueryGuard::Active(hwnd)) {
            return DefSubclassProc(hwnd, message, wParam, lParam);
        }
        ++serving;
        LRESULT result = 0;
        Microsoft::WRL::ComPtr<IRawElementProviderFragmentRoot> root = self->UiaRootProvider(hwnd);
        if (root != nullptr) {
            Microsoft::WRL::ComPtr<IRawElementProviderSimple> simple;
            if (SUCCEEDED(root.As(&simple)) && simple != nullptr) {
                self->MarkUiaHandedOut();
                result = UiaReturnRawElementProvider(hwnd, wParam, lParam, simple.Get());
            }
        }
        if (result == 0) {
            result = DefSubclassProc(hwnd, message, wParam, lParam);
        }
        --serving;
        return result;
    }
    if (self != nullptr) {
        // ui-v3 search: deliberate state surface while there is nothing to
        // list; the provider reports the same (zero) count, so automation and
        // pixels stay consistent.
        if (message == WM_ERASEBKGND && self->ShouldPaintListEmptyState()) {
            return 1;
        }
        if (message == WM_PAINT && self->ShouldPaintListEmptyState()) {
            self->PaintListEmptyState(hwnd);
            return 0;
        }
        if (message == WM_MOUSEMOVE) {
            self->HandleListMouseMove(lParam);
            TRACKMOUSEEVENT track{sizeof(track), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&track);
        }
        if (message == WM_MOUSELEAVE) {
            self->HandleListMouseLeave();
        }
        // ui-v3 search a11y hardening: Tab leaves the list back to the query
        // field (Shift+Tab reaches the last filter control first). The list
        // keeps sole ownership of arrows/PageUp/PageDown/Home/End.
        if (message == WM_KEYDOWN && wParam == VK_TAB) {
            const bool shiftHeld = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            self->CycleSearchFocus(hwnd, !shiftHeld);
            return 0;
        }
        if (message == WM_NCDESTROY) {
            // The row-height image list is owned by the panel; release it while
            // the list can no longer reference it.
            self->ReleaseListImageList();
        }
    }
    UNREFERENCED_PARAMETER(subclassId);
    return DefSubclassProc(hwnd, message, wParam, lParam);
}
}  // namespace

SearchPanel::~SearchPanel() {
    KillTimer(owner_, kDebounceTimer);
    KillTimer(owner_, kHistorySaveTimer);
    KillTimer(owner_, kProgressTimer);
    KillTimer(owner_, kSnapshotRefreshTimer);
    // Flush a coalesced history save that never fired; teardown is the one
    // place a synchronous write is acceptable (the UI thread is going away).
    if (historyDirty_) {
        historyDirty_ = false;
        SaveHistory();
    }
    // semantic-uia-core-surfaces 4.x: drop the list subclass and flip the
    // owner-lifetime token before releasing the provider so client-held
    // elements become safe zombies.
    if (list_) RemoveWindowSubclass(list_, SearchListProc, 3);
    ReleaseUiaProvider();
    if (queryEdit_) RemoveWindowSubclass(queryEdit_, SearchEditProc, 1);
    // ui-v3 search: drop the presentation subclasses before the windows die.
    if (filterBar_) RemoveWindowSubclass(filterBar_, FilterBarProc, 4);
    if (clearQuery_) RemoveWindowSubclass(clearQuery_, ClearQueryProc, 5);
    if (sortDirection_) RemoveWindowSubclass(sortDirection_, ButtonHoverProc, 6);
    if (clearHistory_) RemoveWindowSubclass(clearHistory_, ButtonHoverProc, 7);
    if (filtersToggle_) RemoveWindowSubclass(filtersToggle_, ButtonHoverProc, 8);
    if (scope_) RemoveWindowSubclass(scope_, ComboKeyProc, 9);
    if (sort_) RemoveWindowSubclass(sort_, ComboKeyProc, 10);
    ReleaseListImageList();
    // ui-v3 search: DPI-aware row/bar fonts are panel-owned GDI objects.
    if (resultNameFont_) DeleteObject(resultNameFont_);
    if (resultMatchFont_) DeleteObject(resultMatchFont_);
    if (resultCaptionFont_) DeleteObject(resultCaptionFont_);
    stopping_.store(true, std::memory_order_release);
    {
        std::lock_guard callbackLock(indexedCallbackState_->mutex);
        indexedCallbackState_->alive = false;
    }
    const uint64_t indexedRequestId = indexedRequestId_;
    indexedRequestId_ = 0;
    if (engine_ != nullptr && indexedRequestId != 0) {
        engine_->CancelIndexedSearch(indexedRequestId);
    }
    currentGeneration_.fetch_add(1);
    workCv_.notify_all();
    if (worker_.joinable()) worker_.join();
}

bool SearchPanel::Initialize(HWND owner, EngineClient* engine,
                             std::function<void(const ffsearch::Candidate&, const ffsearch::PathReconstruction&)> navigate,
                             bool retainHistory) {
    owner_ = owner;
    engine_ = engine;
    navigate_ = std::move(navigate);
    retainHistory_ = retainHistory;
    historyStore_.SetRecordingEnabled(retainHistory);
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES};
    InitCommonControlsEx(&controls);
    query_ = CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | CBS_DROPDOWN | WS_VSCROLL,
                             0, 0, 0, 0, owner, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kQueryId)), nullptr, nullptr);
    scope_ = CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS,
                             0, 0, 0, 0, owner, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kScopeId)), nullptr, nullptr);
    sort_ = CreateWindowExW(0, L"COMBOBOX", L"", WS_CHILD | CBS_DROPDOWNLIST | CBS_OWNERDRAWFIXED | CBS_HASSTRINGS,
                            0, 0, 0, 0, owner, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kSortId)), nullptr, nullptr);
    list_ = CreateWindowExW(0, WC_LISTVIEWW, L"",
                            WS_CHILD | LVS_REPORT | LVS_OWNERDATA | LVS_OWNERDRAWFIXED |
                            // ui-v3 hardening V3-02: owner-drawn rows carry name +
                            // location themselves, so the column header strip is
                            // meaningless — and as a native child it rendered
                            // system-light in dark mode. NOCOLUMNHEADER keeps column
                            // width driving scroll extent without ever creating a
                            // visible header (a plain SW_HIDE raced with the list's
                            // own first layout and re-showed it).
                            LVS_NOCOLUMNHEADER | WS_TABSTOP,
                            0, 0, 0, 0, owner, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kListId)), nullptr, nullptr);
    // ui-v3 search: one custom-painted bar replaces the old status STATIC —
    // Filters disclosure, active-filter chips, and the live status line share
    // a single quiet row so permanent chrome stays minimal.
    filterBar_ = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_CLIPSIBLINGS, 0, 0, 0, 0, owner, nullptr, nullptr, nullptr);
    // ui-v3 search: in-field clear affordance; created after query_ so it sits
    // above the combo and receives the clicks inside its small rect.
    clearQuery_ = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_CLIPSIBLINGS, 0, 0, 0, 0, owner, nullptr, nullptr, nullptr);
    // BS_OWNERDRAW keeps the button inside the themed token set instead of
    // native light chrome breaking the dark panel.
    clearHistory_ = CreateWindowExW(0, L"BUTTON", L"Clear history", WS_CHILD | BS_OWNERDRAW,
                                    0, 0, 0, 0, owner, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kClearHistoryId)), nullptr, nullptr);
    // Accessible Name contract: the plain direction word ("Ascending") —
    // DrawTextButton renders the direction glyph so the visible label keeps
    // the arrow affordance without leaking it into the UIA Name.
    sortDirection_ = CreateWindowExW(0, L"BUTTON", L"Ascending", WS_CHILD | BS_OWNERDRAW,
                                     0, 0, 0, 0, owner, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kSortDirectionId)), nullptr, nullptr);
    // ui-v3 search a11y: the disclosure pill as a real owner-draw button.
    filtersToggle_ = CreateWindowExW(0, L"BUTTON", L"Filters", WS_CHILD | WS_CLIPSIBLINGS | BS_OWNERDRAW,
                                     0, 0, 0, 0, owner, reinterpret_cast<HMENU>(static_cast<INT_PTR>(kFiltersToggleId)), nullptr, nullptr);
    if (!query_ || !scope_ || !sort_ || !list_ || !filterBar_ || !clearQuery_ || !clearHistory_ || !sortDirection_ || !filtersToggle_) return false;
    COMBOBOXINFO comboInfo{sizeof(comboInfo)};
    if (GetComboBoxInfo(query_, &comboInfo) && comboInfo.hwndItem) {
        queryEdit_ = comboInfo.hwndItem;
        SendMessageW(queryEdit_, EM_LIMITTEXT,
                     static_cast<WPARAM>(ffprotocol::kMaxIndexedSearchQueryLengthChars), 0);
        SetWindowSubclass(queryEdit_, SearchEditProc, 1, reinterpret_cast<DWORD_PTR>(this));
    }
    SetWindowSubclass(filterBar_, FilterBarProc, 4, reinterpret_cast<DWORD_PTR>(this));
    SetWindowSubclass(clearQuery_, ClearQueryProc, 5, reinterpret_cast<DWORD_PTR>(this));
    SetWindowSubclass(sortDirection_, ButtonHoverProc, 6, reinterpret_cast<DWORD_PTR>(this));
    SetWindowSubclass(clearHistory_, ButtonHoverProc, 7, reinterpret_cast<DWORD_PTR>(this));
    SetWindowSubclass(filtersToggle_, ButtonHoverProc, 8, reinterpret_cast<DWORD_PTR>(this));
    // ui-v3 search a11y hardening: the expanded-row combos must participate
    // in the panel's explicit Tab order; without this their native proc
    // swallows VK_TAB and strands focus.
    SetWindowSubclass(scope_, ComboKeyProc, 9, reinterpret_cast<DWORD_PTR>(this));
    SetWindowSubclass(sort_, ComboKeyProc, 10, reinterpret_cast<DWORD_PTR>(this));
    // semantic-uia-core-surfaces 4.2: subclass the result list so WM_GETOBJECT
    // returns the search fragment root (native virtual lists have no UIA item
    // provider; see the change design D1/D15).
    SetWindowSubclass(list_, SearchListProc, 3, reinterpret_cast<DWORD_PTR>(this));
    RefreshScopeLabels();
    for (const wchar_t* text : {L"Relevance", L"Filename", L"Path", L"Size", L"Modified", L"Created", L"Size on Disk"})
        SendMessageW(sort_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text));
    SendMessageW(sort_, CB_SETCURSEL, 0, 0);
    // The owner-drawn two-line row and semantic provider carry all metadata.
    // Six legacy report columns made rcItem wider than the viewport, pushing
    // metadata offscreen and leaving an unnecessary horizontal scrollbar.
    LVCOLUMNW column{LVCF_TEXT | LVCF_WIDTH};
    column.pszText = const_cast<wchar_t*>(L"Name");
    column.cx = 1;
    ListView_InsertColumn(list_, 0, &column);
    ListView_SetExtendedListViewStyle(list_, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    // ui-v3 search: two-line result rows. A report-mode ListView derives its
    // row height from the small image list, so a one-entry list at the row
    // height sets the metrics; the panel owns and releases it.
    EnsureRowMetrics();
    SetDarkTheme(ffui::gUiDarkTheme);
    LoadHistory();
    UpdateFilterSummary();
    UpdateClearAffordance();
    worker_ = std::thread(&SearchPanel::WorkerMain, this);
    return true;
}

void SearchPanel::SetDefaultScope(const std::wstring& scopeName) {
    if (!scope_) return;
    int index = 3; // "Everywhere" maps to all locations present in the snapshot.
    if (scopeName == L"Current Folder") index = 0;
    else if (scopeName == L"Current Folder + Subfolders") index = 1;
    else if (scopeName == L"Current Drive") index = 2;
    else if (scopeName == L"All Indexed Locations" || scopeName == L"Everywhere") index = 3;
    SendMessageW(scope_, CB_SETCURSEL, index, 0);
    UpdateFilterSummary(); // ui-v3 search: chips must reflect the restored scope
}

void SearchPanel::ShowAndFocus(const std::wstring& currentPath, bool engineActive,
                               const ShellLayoutRect& surfaceRect) {
    currentPath_ = currentPath;
    engineActive_ = engineActive;
    visible_ = true;
    for (HWND control : {query_, filterBar_, list_}) ShowWindow(control, SW_SHOW);
    if (filtersToggle_ != nullptr) ShowWindow(filtersToggle_, SW_SHOW); // disclosure always reachable while open
    UpdateScopeAvailability(false);
    Reposition(surfaceRect);
    // Consume a coalesced snapshot refresh that was deferred while hidden.
    if (snapshotRefreshPending_ && query_ != nullptr && GetWindowTextLengthW(query_) > 0) {
        Dispatch(false);
    }
    if (query_ != nullptr) {
        SetFocus(GetWindow(query_, GW_CHILD));
    }
}

void SearchPanel::InvalidateInFlightWork() {
    const auto token = resultGate_.Invalidate(sourceEpoch_);
    generation_ = token.request;
    currentGeneration_ = generation_;
    currentSourceEpoch_ = sourceEpoch_;
    candidateCacheEpoch_.fetch_add(1, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lock(workMutex_);
        pendingWork_.reset();
    }
    const uint64_t indexedRequestId = indexedRequestId_;
    indexedRequestId_ = 0;
    if (engine_ != nullptr && indexedRequestId != 0) {
        engine_->CancelIndexedSearch(indexedRequestId);
    }
    workCv_.notify_all();
}

void SearchPanel::Hide() {
    // Commitment point for history: a query still present when the panel
    // closes counts as an executed search. Intermediate debounce ticks never
    // record, so prefixes like "docu"/"documen" stay out of Recent searches.
    if (visible_ && query_ != nullptr) {
        std::array<wchar_t, static_cast<size_t>(ffprotocol::kMaxIndexedSearchQueryLengthChars) + 1> text{};
        GetWindowTextW(query_, text.data(), static_cast<int>(text.size()));
        if (text[0] != L'\0') RecordHistory(text.data());
    }
    // active-path-runtime-resilience 4.2: closing the panel is a real
    // supersession boundary.  A queued or indexed result may still finish,
    // but its token must fail before it can be posted as visible state after
    // a later ShowAndFocus/Dispatch.
    InvalidateInFlightWork();
    visible_ = false;
    KillTimer(owner_, kDebounceTimer);
    // ui-v3 search: no progress animation while hidden.
    KillTimer(owner_, kProgressTimer);
    // The pending flag survives; ShowAndFocus consumes it on reopen.
    KillTimer(owner_, kSnapshotRefreshTimer);
    // The coalesced history-save timer keeps running so a recorded query is
    // flushed even after the panel hides.
    HWND currentFocus = GetFocus();
    const bool searchHadFocus = (currentFocus != nullptr &&
                                 (currentFocus == query_ || currentFocus == queryEdit_ ||
                                  currentFocus == list_ || currentFocus == scope_ ||
                                  currentFocus == sort_ || currentFocus == sortDirection_ ||
                                  currentFocus == clearHistory_ || currentFocus == filtersToggle_ ||
                                  IsChild(query_, currentFocus) || IsChild(list_, currentFocus) ||
                                  IsChild(scope_, currentFocus) || IsChild(sort_, currentFocus)));
    for (HWND control : {query_, filterBar_, clearQuery_, list_, clearHistory_}) ShowWindow(control, SW_HIDE);
    for (HWND control : {scope_, sort_, sortDirection_}) ShowWindow(control, SW_HIDE);
    if (filtersToggle_ != nullptr) ShowWindow(filtersToggle_, SW_HIDE);
    if (searchHadFocus && owner_ != nullptr && IsWindow(owner_)) {
        SetFocus(owner_);
    }
}

void SearchPanel::SetDarkTheme(bool dark) {
    ApplyNativeExplorerTheme(query_, dark, NativeExplorerTheme::Combo);
    ApplyNativeExplorerTheme(scope_, dark, NativeExplorerTheme::Combo);
    ApplyNativeExplorerTheme(sort_, dark, NativeExplorerTheme::Combo);
    ApplyNativeExplorerTheme(list_, dark);
    if (query_) InvalidateRect(query_, nullptr, FALSE);
    if (list_) {
        const bool highContrast = ffui::UiSystemHighContrast();
        const ffui::UiTheme theme = ffui::GetUiTheme(dark);
        const COLORREF bg = highContrast ? GetSysColor(COLOR_WINDOW) : ffui::ToColorRef(theme.background);
        const COLORREF fg = highContrast ? GetSysColor(COLOR_WINDOWTEXT) : ffui::ToColorRef(theme.text);
        ListView_SetBkColor(list_, bg);
        ListView_SetTextColor(list_, fg);
        ListView_SetTextBkColor(list_, bg);
        InvalidateRect(list_, nullptr, FALSE);
    }
    if (scope_) InvalidateRect(scope_, nullptr, TRUE);
    if (sort_) InvalidateRect(sort_, nullptr, TRUE);
    if (sortDirection_) InvalidateRect(sortDirection_, nullptr, TRUE);
    if (clearHistory_) InvalidateRect(clearHistory_, nullptr, TRUE);
    if (filtersToggle_) InvalidateRect(filtersToggle_, nullptr, TRUE);
    // ui-v3 search: repaint the custom-painted bar and clear affordance.
    if (filterBar_) InvalidateRect(filterBar_, nullptr, TRUE);
    if (clearQuery_) InvalidateRect(clearQuery_, nullptr, TRUE);
    // Force the query-edit paint resources to rebuild on the next paint so a
    // theme change cannot leave stale colors cached in the DC render target.
    searchResourcesReady_ = false;
    lastSearchDpi_ = -1.0f;
    EnsureRowMetrics();
}

void SearchPanel::Reposition(const ShellLayoutRect& surfaceRect) {
    if (!visible_) return;
    lastSurfaceRect_ = surfaceRect;
    EnsureRowMetrics(); // ui-v3 search: follow DPI changes without a rebuild

    // ui-v3 search: query-first geometry. Row 1 is the prominent full-width
    // query field; row 2 is the compact filter/status bar; the scope/sort/
    // direction combos only occupy a row while the disclosure is expanded.
    // Collapsed, results start exactly where the old permanent-chrome layout
    // placed them, so collapsing never costs result space.
    const float left = surfaceRect.left + kSurfaceInsetDip;
    const float right = (std::max)(left, surfaceRect.right - kSurfaceInsetDip);
    const float width = surfaceRect.Width();
    const bool wide = width >= kCompactBreakWidthDip;

    const float queryTop = surfaceRect.top;
    const float queryBottom = queryTop + kQueryRowHeightDip;
    const float barTop = queryBottom + kRowGapDip;
    const float barBottom = barTop + kFilterBarHeightDip;
    const float filterTop = barBottom + kRowGapDip;
    const float filterBottom = filterTop + kFilterRowHeightDip;
    const float compactSecondTop = filterBottom + kRowGapDip;
    const float compactSecondBottom = compactSecondTop + kFilterRowHeightDip;

    const float listTop = filtersExpanded_ ? (wide ? filterBottom : compactSecondBottom) + kRowGapDip
                                           : barBottom + kRowGapDip + UiMetrics::kSpaceXxs;
    const ShellLayoutRect queryRect{left, queryTop, right, queryBottom};
    const ShellLayoutRect barRect{left, barTop, right, barBottom};
    const ShellLayoutRect listRect{left, listTop, right,
                                   (std::max)(listTop, surfaceRect.bottom - kListBottomMarginDip)};

    ffui::DeferredWindowPosBatch batch(9);
    const auto scaledDip = [this](float dip) {
        return static_cast<int>(std::lround(ffui::UiScaleForWindow(owner_, dip)));
    };
    // Moves a control into DIP-space rect; visibility is applied after the
    // move so a shown control never flashes at its stale position.
    const auto place = [this, &batch, scaledDip](HWND control, const ShellLayoutRect& rect, float heightDip,
                                                 bool show, HWND insertAfter = nullptr) {
        if (control == nullptr) return;
        const int pxLeft = scaledDip(rect.left);
        const int pxTop = scaledDip(rect.top);
        const int pxRight = scaledDip(rect.right);
        const int pxHeight = Scaled(heightDip);
        const UINT flags = (insertAfter != nullptr ? SWP_NOACTIVATE : kNativeWorkspaceLayoutFlags) |
                           (show ? SWP_SHOWWINDOW : SWP_HIDEWINDOW);
        batch.Add(control, insertAfter, pxLeft, pxTop, (std::max)(0, pxRight - pxLeft), pxHeight, flags);
    };

    // The clear affordance floats inside the query field's right edge, clear of
    // the combo's dropdown arrow; place clearQuery_ first so query_ can be
    // positioned immediately behind it in Z-order within the same batch.
    if (clearQuery_ != nullptr) {
        const int buttonPx = Scaled(UiMetrics::kTargetMinSize - UiMetrics::kSpaceXxs);
        const int fieldRight = scaledDip(queryRect.right);
        const int fieldTop = scaledDip(queryRect.top);
        const int fieldBottom = scaledDip(queryRect.bottom);
        batch.Add(
            clearQuery_, nullptr,
            (std::max)(scaledDip(queryRect.left), fieldRight - buttonPx - Scaled(kSpaceClearArrowMarginDip)),
            fieldTop + (std::max)(0, (fieldBottom - fieldTop) - buttonPx) / 2,
            buttonPx, buttonPx, kNativeWorkspaceLayoutFlags);
    }
    // Combo parents keep their historical 300-DIP dropdown height; the closed
    // control height is font-driven, so the row geometry above governs layout.
    place(query_, queryRect, kComboDropdownHeightPx, true, clearQuery_);
    // ui-v3 search a11y: the Filters disclosure is always visible while the
    // panel is open (it is the only way to reach the collapsed scope/sort
    // row), placed over the bar's left inset with the shared toggle geometry.
    place(filtersToggle_, {left + kFiltersToggleInsetDip, barTop,
                           left + kFiltersToggleInsetDip + kFiltersToggleWidthDip, barBottom},
          kFilterBarHeightDip, true);
    place(filterBar_, barRect, kFilterBarHeightDip, true, filtersToggle_);

    // Expanded filter row(s). Wide packs one row; the narrow fallback keeps a
    // two-row stack so no control gets a negative width.
    if (wide) {
        const float clearLeft = (std::max)(left, right - kClearHistoryWidthDip);
        const float directionLeft = (std::max)(left, clearLeft - kRowGapDip - kDirectionWidthDip);
        const float sortLeft = (std::max)(left, directionLeft - kRowGapDip - kSortWidthDip);
        const float scopeLeft = (std::max)(left, sortLeft - kRowGapDip - kScopeWidthDip);
        place(scope_, {scopeLeft, filterTop, (std::min)(scopeLeft + kScopeWidthDip, sortLeft - kRowGapDip), filterBottom},
              kComboDropdownHeightPx, filtersExpanded_);
        place(sort_, {sortLeft, filterTop, directionLeft - kRowGapDip, filterBottom},
              kComboDropdownHeightPx, filtersExpanded_);
        place(sortDirection_, {directionLeft, filterTop, clearLeft - kRowGapDip, filterBottom},
              kFilterRowHeightDip, filtersExpanded_);
        place(clearHistory_, {clearLeft, filterTop, right, filterBottom}, kFilterRowHeightDip, filtersExpanded_);
    } else {
        const float mid = left + (right - left) / 2.0f;
        place(scope_, {left, filterTop, mid - kRowGapDip / 2.0f, filterBottom}, kComboDropdownHeightPx, filtersExpanded_);
        place(sort_, {mid + kRowGapDip / 2.0f, filterTop, right, filterBottom}, kComboDropdownHeightPx, filtersExpanded_);
        place(sortDirection_, {left, compactSecondTop, mid - kRowGapDip / 2.0f, compactSecondBottom},
              kFilterRowHeightDip, filtersExpanded_);
        place(clearHistory_, {mid + kRowGapDip / 2.0f, compactSecondTop, right, compactSecondBottom},
              kFilterRowHeightDip, filtersExpanded_);
    }
    place(list_, listRect, listRect.Height(), true);
    batch.Commit();
    FitResultViewport();

    UpdateClearAffordance(); // visibility follows the freshly placed geometry
}

void SearchPanel::FitResultViewport() {
    if (list_ == nullptr) return;
    RECT client{};
    GetClientRect(list_, &client);
    ListView_SetColumnWidth(list_, 0, (std::max)(1L, client.right));
}

void SearchPanel::ArmQueryDebounce() {
    if (!visible_ || updatingHistory_) return;
    UpdateClearAffordance();
    const auto token = resultGate_.Begin(sourceEpoch_);
    generation_ = token.request;
    currentGeneration_ = generation_;
    currentSourceEpoch_ = sourceEpoch_;
    KillTimer(owner_, kDebounceTimer);
    SetTimer(owner_, kDebounceTimer, kDebounceMilliseconds, nullptr);
    UpdateStatus(L"Waiting for typing to pause…");
}

bool SearchPanel::HandleOwnerCommand(WPARAM wParam, LPARAM) {
    if (!visible_) return false;
    const int id = LOWORD(wParam), notification = HIWORD(wParam);
    if (id == kQueryId && notification == CBN_EDITCHANGE) {
        UpdateClearAffordance(); // ui-v3 search: clear affordance follows text
        ArmQueryDebounce();
        return true;
    }
    if (id == kScopeId && notification == CBN_SELCHANGE) {
        UpdateFilterSummary(); // ui-v3 search: scope chip tracks non-default state
        Dispatch(false);
        return true;
    }
    if (id == kSortId && notification == CBN_SELCHANGE) {
        UpdateFilterSummary();
        Dispatch(false);
        return true;
    }
    if (id == kSortDirectionId && notification == BN_CLICKED) {
        descending_ = !descending_;
        SetWindowTextW(sortDirection_, descending_ ? L"Descending" : L"Ascending");
        UpdateFilterSummary();
        Dispatch(false);
        return true;
    }
    if (id == kFiltersToggleId && notification == BN_CLICKED) {
        ToggleFiltersExpanded();
        return true;
    }
    if (id == kClearHistoryId && notification == BN_CLICKED) {
        ClearHistory();
        return true;
    }
    return false;
}

bool SearchPanel::HandleTimer(UINT_PTR timerId) {
    if (timerId == kHistorySaveTimer) {
        // The coalesced history flush runs even while the panel is hidden so a
        // recorded query is never stranded dirty until teardown.
        KillTimer(owner_, kHistorySaveTimer);
        if (historyDirty_) {
            historyDirty_ = false;
            SaveHistory();
        }
        return true;
    }
    // ui-v3 search: indeterminate progress band phase, advanced only while a
    // query is actually running and the panel is visible.
    if (timerId == kProgressTimer) {
        if (statusKind_ != StatusKind::Searching || !visible_) {
            KillTimer(owner_, kProgressTimer);
            return true;
        }
        progressPhase_ += static_cast<float>(kProgressTimerMilliseconds) / 1000.0f / kProgressSweepSeconds;
        if (progressPhase_ >= 1.0f) progressPhase_ -= 1.0f;
        if (filterBar_) InvalidateRect(filterBar_, nullptr, FALSE);
        return true;
    }
    if (timerId == kSnapshotRefreshTimer) {
        KillTimer(owner_, kSnapshotRefreshTimer);
        if (visible_ && snapshotRefreshPending_ && query_ != nullptr && GetWindowTextLengthW(query_) > 0) {
            Dispatch(false);
        }
        return true;
    }
    if (!visible_ || timerId != kDebounceTimer) return false;
    KillTimer(owner_, kDebounceTimer);
    // A debounced keystroke is not a committed search: history is recorded
    // when the panel closes or the query is explicitly invoked.
    Dispatch(false);
    return true;
}

void SearchPanel::Dispatch(bool recordHistory, bool forceSnapshot) {
    std::array<wchar_t, static_cast<size_t>(ffprotocol::kMaxIndexedSearchQueryLengthChars) + 1> queryText{};
    GetWindowTextW(query_, queryText.data(), static_cast<int>(queryText.size()));
    UpdateClearAffordance(); // ui-v3 search: covers programmatic text changes too
    const auto token = resultGate_.Begin(sourceEpoch_);
    generation_ = token.request;
    currentGeneration_ = generation_;
    currentSourceEpoch_ = sourceEpoch_;
    if (queryText[0] == L'\0') {
        results_.clear();
        currentPrimaryTerm_.clear();
        statusWarning_.clear();
        ListView_SetItemCountEx(list_, 0, LVSICF_NOSCROLL);
        UpdateStatus(history_.empty() ? L"Type to search" : L"Choose a previous query or type to search");
        return;
    }
    lastSnapshotRefresh_ = std::chrono::steady_clock::now();
    snapshotRefreshPending_ = false;
    Work work;
    work.generation = generation_;
    work.sourceEpoch = sourceEpoch_;
    work.request.query = ffsearch::ParseQuery(queryText.data(), ffsearch::FilterRegistry::WithDefaults());
    // Surface parse diagnostics instead of silently degrading the query: the
    // warning is prefixed to the next status update (searching/results).
    {
        std::vector<std::wstring> notices;
        for (const auto& key : work.request.query.invalidFilters) notices.push_back(L"Ignored invalid filter: " + key + L":");
        for (const auto& key : work.request.query.unrecognizedKeys) notices.push_back(L"Unknown filter: " + key + L":");
        std::wstring warning;
        for (const auto& notice : notices) {
            if (!warning.empty()) warning += L"  ";
            warning += notice;
        }
        statusWarning_ = std::move(warning);
    }
    work.request.scope = static_cast<ffsearch::SearchScope>((std::max)(0, static_cast<int>(SendMessageW(scope_, CB_GETCURSEL, 0, 0))));
    work.request.scopePath = currentPath_;
    work.request.sortField = static_cast<ffsearch::SortField>((std::max)(0, static_cast<int>(SendMessageW(sort_, CB_GETCURSEL, 0, 0))));
    work.request.descending = descending_;
    work.request.maxResults = kMaxUiSearchResults;
    // Once the snapshot contains durable index rows, every scope whose label
    // promises indexed descendants must exclude browsed-only records. The
    // current-folder scope deliberately remains an "available data" view so
    // degraded browsing is still useful when the folder has no indexed rows.
    work.request.persistentOnly = persistentCoverage_ &&
        static_cast<int>(work.request.scope) >= static_cast<int>(ffsearch::SearchScope::CurrentFolderAndSubfolders);
    currentPrimaryTerm_ = work.request.query.primaryTerm;
    if (recordHistory) RecordHistory(queryText.data());

    const bool broadIndexedScope = static_cast<int>(work.request.scope) >=
        static_cast<int>(ffsearch::SearchScope::CurrentFolderAndSubfolders);
    if (!forceSnapshot && persistentCoverage_ && broadIndexedScope && engine_ != nullptr) {
        snapshotFallback_ = false;
        UpdateStatus(L"Searching indexed locations…", StatusKind::Searching);
        ffprotocol::IndexedSearchRequest indexedRequest;
        indexedRequest.scope = static_cast<uint8_t>(work.request.scope);
        indexedRequest.sortField = static_cast<uint8_t>(work.request.sortField);
        indexedRequest.descending = work.request.descending;
        indexedRequest.maxResults = static_cast<uint32_t>(work.request.maxResults);
        indexedRequest.query = queryText.data();
        indexedRequest.scopePath = currentPath_;
        const uint64_t previousIndexedRequestId = indexedRequestId_;
        if (previousIndexedRequestId != 0) {
            engine_->CancelIndexedSearch(previousIndexedRequestId);
            indexedRequestId_ = 0;
        }
        indexedRequestId_ = engine_->RequestIndexedSearch(
            indexedRequest.query, indexedRequest.scope, indexedRequest.scopePath,
            indexedRequest.sortField, indexedRequest.descending, indexedRequest.maxResults,
            [this, generation = work.generation, sourceEpoch = work.sourceEpoch,
             alive = std::weak_ptr<IndexedCallbackState>(indexedCallbackState_)](
                ffprotocol::IndexedSearchResponse response) {
                const auto callbackState = alive.lock();
                if (!callbackState) return;
                std::lock_guard callbackLock(callbackState->mutex);
                if (!callbackState->alive || stopping_.load(std::memory_order_acquire)) return;
                auto completion = std::make_unique<IndexedCompletion>(
                    IndexedCompletion{generation, sourceEpoch, std::move(response)});
                if (PostMessageW(owner_, WM_APP_INDEXED_SEARCH_COMPLETE, 0,
                                 reinterpret_cast<LPARAM>(completion.get()))) {
                    completion.release();
                }
            });
        return;
    }

    snapshotFallback_ = forceSnapshot && persistentCoverage_ && broadIndexedScope;
    UpdateStatus(snapshotFallback_ ? L"Indexed search unavailable; searching browsed snapshot…"
                                   : L"Searching…", StatusKind::Searching);
    {
        std::lock_guard<std::mutex> lock(workMutex_);
        pendingWork_ = std::move(work);
    }
    workCv_.notify_one();
}

void SearchPanel::WorkerMain() {
    while (!stopping_) {
        Work work;
        {
            std::unique_lock<std::mutex> lock(workMutex_);
            workCv_.wait(lock, [this] { return stopping_ || pendingWork_.has_value(); });
            if (stopping_) break;
            work = std::move(*pendingWork_);
            pendingWork_.reset();
        }
        // Snapshot traversal can be large in degraded mode. Keep candidate
        // construction off the UI thread just like query execution so a
        // keystroke never stalls painting or navigation.
        PopulateCandidates(work.candidates);
        if (stopping_ || currentGeneration_.load() != work.generation ||
            currentSourceEpoch_.load() != work.sourceEpoch) continue;
        auto response = ffsearch::ExecuteSearch(work.candidates, work.request,
            [this, generation = work.generation, sourceEpoch = work.sourceEpoch] {
            return stopping_ || currentGeneration_.load() != generation ||
                currentSourceEpoch_.load() != sourceEpoch;
        });
        if (response.cancelled) continue;
        auto completion = std::make_unique<Completion>(
            Completion{work.generation, work.sourceEpoch, std::move(response), std::move(work.candidates)});
        if (PostMessageW(owner_, WM_APP_SEARCH_COMPLETE, 0, reinterpret_cast<LPARAM>(completion.get()))) completion.release();
    }
}

bool SearchPanel::HandleCompletion(LPARAM lParam) {
    std::unique_ptr<Completion> completion(reinterpret_cast<Completion*>(lParam));
    if (!completion) return true;
    if (!resultGate_.Accept({completion->generation, completion->sourceEpoch})) {
        ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                      ffprotocol::DiagnosticCode::FFDIAG_UI_RESULT_SUPERSEDED,
                                      {}, {}, L"search-result-superseded", 0,
                                      completion->generation, L"completion-discarded"});
        return true;
    }
    // A replacement row at the same ordinal is not the user's selection.
    // Clear before mutation so native notifications still see the old model.
    ListView_SetItemState(list_, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
    results_ = std::move(completion->response.results);
    candidates_ = std::move(completion->candidates);
    ListView_SetItemCountEx(list_, static_cast<int>(results_.size()), LVSICF_NOINVALIDATEALL);
    FitResultViewport();
    if (completion->response.truncated) {
        const std::wstring prefix = snapshotFallback_ ? L"Browsed snapshot: " : L"";
        UpdateStatus(statusWarning_ + prefix + L"showing the first " + std::to_wstring(results_.size()) + L" results", StatusKind::Info);
    } else {
        const std::wstring prefix = snapshotFallback_ ? L"Browsed snapshot: " : L"";
        UpdateStatus(statusWarning_ + (results_.empty() ? prefix + L"no results" : prefix + std::to_wstring(results_.size()) + L" results"),
                     results_.empty() ? StatusKind::NoResults : StatusKind::Info);
    }
    InvalidateRect(list_, nullptr, FALSE);
    // semantic-uia-core-surfaces 4.4: the result set was replaced.
    NotifyUia({UiaEventKind::StructureBulkRemoved, -1, -1, -1, -1, -1, false, false, /*search=*/true});
    NotifyUia({UiaEventKind::StructureBulkAdded, -1, -1, -1, -1, -1, false, false, /*search=*/true});
    return true;
}

bool SearchPanel::HandleIndexedCompletion(LPARAM lParam) {
    std::unique_ptr<IndexedCompletion> completion(reinterpret_cast<IndexedCompletion*>(lParam));
    if (!completion) return true;
    if (completion->response.requestId != 0 && indexedRequestId_ == completion->response.requestId) {
        indexedRequestId_ = 0;
    }
    if (!resultGate_.Accept({completion->generation, completion->sourceEpoch})) {
        ffprotocol::AppendDiagnostic({ffprotocol::DiagnosticCategory::VolumeStateTransition,
                                      ffprotocol::DiagnosticCode::FFDIAG_UI_RESULT_SUPERSEDED,
                                      {}, {}, L"indexed-result-superseded", 0,
                                      completion->generation, L"completion-discarded"});
        return true;
    }
    if (completion->response.status == ffprotocol::IndexedSearchStatus::Cancelled) {
        return true;
    }
    if (completion->response.status == ffprotocol::IndexedSearchStatus::InvalidRequest) {
        snapshotFallback_ = false;
        ListView_SetItemState(list_, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
        results_.clear();
        candidates_.clear();
        ListView_SetItemCountEx(list_, 0, LVSICF_NOINVALIDATEALL);
        UpdateStatus(L"Invalid search query — check filter syntax.", StatusKind::NoResults);
        InvalidateRect(list_, nullptr, FALSE);
        return true;
    }
    if (completion->response.status != ffprotocol::IndexedSearchStatus::Completed) {
        // A disconnected/unavailable index must not strand the user's query.
        // Re-enter the existing worker path once, with an explicit source
        // notice; the broad scope remains labelled according to its data.
        Dispatch(false, true);
        return true;
    }

    snapshotFallback_ = false;
    ListView_SetItemState(list_, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
    candidates_.clear();
    candidates_.reserve(completion->response.candidates.size());
    results_.clear();
    results_.reserve(completion->response.candidates.size());
    for (auto& candidate : completion->response.candidates) {
        ffsearch::Candidate searchCandidate{};
        searchCandidate.name = candidate.name;
        searchCandidate.folder = candidate.folder;
        searchCandidate.sizeBytes = candidate.sizeBytes;
        searchCandidate.modifiedTime = candidate.modifiedTime;
        searchCandidate.isDirectory = candidate.isDirectory;
        searchCandidate.createdTime = candidate.createdTime;
        searchCandidate.volumeId = candidate.volumeId;
        searchCandidate.id = candidate.id;
        searchCandidate.parentId = candidate.parentId;
        searchCandidate.persistentIndexed = candidate.persistentIndexed;
        // indexed-search-allocated-size D1: carry on-disk size + knownness from
        // the V2 response into the Search row model verbatim.
        searchCandidate.allocatedSizeBytes = candidate.allocatedSizeBytes;
        searchCandidate.allocatedSizeKnown = candidate.allocatedSizeKnown;
        candidates_.push_back(searchCandidate);
        results_.push_back({searchCandidate, ffsearch::ClassifyMatch(searchCandidate, currentPrimaryTerm_)});
    }
    ListView_SetItemCountEx(list_, static_cast<int>(results_.size()), LVSICF_NOINVALIDATEALL);
    FitResultViewport();
    if (completion->response.truncated) {
        UpdateStatus(statusWarning_ + L"Showing the first " + std::to_wstring(results_.size()) + L" indexed results", StatusKind::Info);
    } else {
        UpdateStatus(statusWarning_ + (results_.empty() ? L"No indexed results" :
                     std::to_wstring(results_.size()) + L" indexed results"),
                     results_.empty() ? StatusKind::NoResults : StatusKind::Info);
    }
    InvalidateRect(list_, nullptr, FALSE);
    // semantic-uia-core-surfaces 4.4: the indexed result set was replaced.
    NotifyUia({UiaEventKind::StructureBulkRemoved, -1, -1, -1, -1, -1, false, false, /*search=*/true});
    NotifyUia({UiaEventKind::StructureBulkAdded, -1, -1, -1, -1, -1, false, false, /*search=*/true});
    return true;
}

bool SearchPanel::HandleNotify(LPARAM lParam) {
    if (!visible_) return false;
    auto* header = reinterpret_cast<NMHDR*>(lParam);
    if (header == nullptr || header->hwndFrom != list_) return false;
    if (header->code == LVN_GETDISPINFOW) {
        auto* info = reinterpret_cast<NMLVDISPINFOW*>(lParam);
        if (info->item.iItem < 0 || static_cast<size_t>(info->item.iItem) >= results_.size() ||
            (info->item.mask & LVIF_TEXT) == 0) return true;
        const auto& candidate = results_[static_cast<size_t>(info->item.iItem)].candidate;
        std::wstring text;
        switch (info->item.iSubItem) {
            case 0: text = candidate.name; break;
            case 1: text = candidate.isDirectory ? L"Folder" : L"File"; break;
            case 2: text = ffui::NormalizeDisplayPath(candidate.folder); break;
            case 3: text = candidate.isDirectory ? L"—" : ffui::FormatSize(candidate.sizeBytes); break;
            case 4: text = FormatFileTime(candidate.modifiedTime); break;
            // indexed-search-allocated-size D7: Size on Disk column mirrors the
            // shared wording (known bytes, known zero, or explicit unknown).
            case 5: text = ffui::SearchAllocatedSizeText(candidate.allocatedSizeBytes,
                                                         candidate.allocatedSizeKnown, ffui::FormatSize);
                    break;
        }
        wcsncpy_s(info->item.pszText, static_cast<size_t>(info->item.cchTextMax), text.c_str(), _TRUNCATE);
        return true;
    }
    if (header->code == NM_DBLCLK || header->code == LVN_ITEMACTIVATE) {
        const int selected = ListView_GetNextItem(list_, -1, LVNI_SELECTED);
        if (selected >= 0 && static_cast<size_t>(selected) < results_.size()) {
            const auto candidate = results_[static_cast<size_t>(selected)].candidate;
            const auto found = std::find_if(candidates_.begin(), candidates_.end(), [&](const ffsearch::Candidate& entry) {
                return entry.volumeId == candidate.volumeId && entry.id == candidate.id;
            });
            const auto reconstruction = found == candidates_.end()
                ? ffsearch::PathReconstruction{}
                : ffsearch::ReconstructPath(candidates_, static_cast<size_t>(found - candidates_.begin()));
            Hide();
            navigate_(candidate, reconstruction);
        }
        return true;
    }
    if (header->code == LVN_BEGINDRAG) {
        const auto paths = SelectionPaths(ActiveSelectionItems());
        if (!paths.empty()) {
            DWORD keyState = MK_LBUTTON;
            if ((GetKeyState(VK_CONTROL) & 0x8000) != 0) keyState |= MK_CONTROL;
            if ((GetKeyState(VK_SHIFT) & 0x8000) != 0) keyState |= MK_SHIFT;
            if (dragOut_) {
                dragOut_(paths, keyState);
            } else {
                BeginFileDrag(paths, keyState);
            }
        }
        return true;
    }
    if (header->code == LVN_ITEMCHANGED) {
        // semantic-uia-core-surfaces 4.3/4.4: native selection/focus changes
        // (mouse + keyboard) become UIA selection/focus events.
        const auto* change = reinterpret_cast<NMLISTVIEW*>(lParam);
        if ((change->uChanged & LVIF_STATE) != 0) {
            const int oldSelected = (change->uOldState & LVIS_SELECTED) != 0 ? change->iItem : -1;
            const int newSelected = (change->uNewState & LVIS_SELECTED) != 0 ? change->iItem : -1;
            if (oldSelected != newSelected) {
                NotifyUia({UiaEventKind::SelectionInvalidated, -1, -1, -1, -1, -1,
                           false, false, /*search=*/true, static_cast<size_t>(change->iItem)});
                if (newSelected >= 0) {
                    NotifyUia({UiaEventKind::ElementAddedToSelection, -1, -1, -1, -1, -1,
                               false, false, /*search=*/true, static_cast<size_t>(newSelected)});
                }
                if (oldSelected >= 0) {
                    NotifyUia({UiaEventKind::ElementRemovedFromSelection, -1, -1, -1, -1, -1,
                               false, false, /*search=*/true, static_cast<size_t>(oldSelected)});
                }
            }
            const bool oldFocused = (change->uOldState & LVIS_FOCUSED) != 0;
            const bool newFocused = (change->uNewState & LVIS_FOCUSED) != 0;
            if (oldFocused != newFocused && newFocused && change->iItem >= 0) {
                NotifyUia({UiaEventKind::FocusChanged, -1, -1, -1, -1, -1,
                           false, false, /*search=*/true, static_cast<size_t>(change->iItem)});
            }
        }
        return true;
    }
    return false;
}

bool SearchPanel::HandleDrawItem(LPARAM lParam) {
    const auto* item = reinterpret_cast<DRAWITEMSTRUCT*>(lParam);
    if (item == nullptr) return false;
    if (item->hwndItem == list_) {
        DrawSearchResultRow(item);
        return true;
    }
    if (item->hwndItem == scope_ || item->hwndItem == sort_) {
        if (item->itemID == static_cast<UINT>(-1)) return false;
        DrawComboItem(item);
        return true;
    }
    if (item->hwndItem == sortDirection_ || item->hwndItem == clearHistory_) {
        DrawTextButton(item->hwndItem, item);
        return true;
    }
    if (item->hwndItem == filtersToggle_) {
        DrawFiltersButton(item);
        return true;
    }
    return false;
}

void SearchPanel::DrawSearchResultRow(const DRAWITEMSTRUCT* item) {
    HDC dc = item->hDC;
    RECT row = item->rcItem;
    RECT viewport{};
    GetClientRect(list_, &viewport);
    row.right = (std::min)(row.right, viewport.right);
    const bool selected = (item->itemState & ODS_SELECTED) != 0;
    const bool focused = (item->itemState & ODS_FOCUS) != 0;
    const bool highContrast = ffui::UiSystemHighContrast();
    const ffui::UiTheme theme = ffui::GetUiTheme(ffui::gUiDarkTheme);
    EnsureResultFonts();

    // ui-v3 search: canonical row states through the shared grammar, mirroring
    // ResolveUiRowPalette/ResolveNavPaint. Selection/focus identity stays with
    // the native ListView; only the presentation is resolved here.
    const COLORREF baseBackground = highContrast ? GetSysColor(COLOR_WINDOW)
                                                 : ffui::ToColorRef(theme.background);
    UiVisualState state = UiVisualState::Rest;
    if (selected) {
        state = focused ? UiVisualState::SelectedFocused : UiVisualState::SelectedUnfocused;
    } else if (static_cast<int>(item->itemID) == hoveredResultRow_) {
        state = UiVisualState::Hover;
    }
    const SearchRowPaint paint = ResolveSearchRowPaint(theme, state, highContrast, baseBackground);

    HBRUSH backgroundBrush = CreateSolidBrush(baseBackground);
    FillRect(dc, &row, backgroundBrush);
    DeleteObject(backgroundBrush);
    if (paint.hasFill) {
        UiGdiRoundedRect(dc, row, paint.fill, Scaled(UiMetrics::kRadiusSmall));
    }

    if (static_cast<size_t>(item->itemID) >= results_.size()) {
        if (focused) DrawGdiFocusRing(dc, row, Scaled(UiMetrics::kRadiusSmall),
                                      highContrast ? GetSysColor(COLOR_WINDOWTEXT)
                                                   : ffui::ToColorRef(theme.focusStroke));
        return;
    }
    const auto& candidate = results_[static_cast<size_t>(item->itemID)].candidate;

    HFONT fallbackFont = reinterpret_cast<HFONT>(SendMessageW(list_, WM_GETFONT, 0, 0));
    if (fallbackFont == nullptr) fallbackFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
    HFONT nameFont = resultNameFont_ != nullptr ? resultNameFont_ : fallbackFont;
    HFONT matchFont = resultMatchFont_ != nullptr ? resultMatchFont_ : nameFont;
    HFONT captionFont = resultCaptionFont_ != nullptr ? resultCaptionFont_ : fallbackFont;

    // ui-v3 search: two-line hierarchy — the file name is primary (Body), the
    // location path and metadata secondary (Caption, muted tokens).
    const RECT line1{row.left, row.top + Scaled(3.0f), row.right, row.top + Scaled(21.0f)};
    const RECT line2{row.left, row.bottom - Scaled(17.0f), row.right, row.bottom - Scaled(2.0f)};

    // Icon (system SHIL_SMALL image list), vertically centered on the name line.
    // Cached per SearchPanel to avoid leaking an AddRef'd IImageList* on every
    // painted row (FF-P1-23).
    if (!systemSmallIcons_) {
        SHGetImageList(SHIL_SMALL, IID_PPV_ARGS(&systemSmallIcons_));
    }
    if (systemSmallIcons_) {
        int iconWidth = 0;
        int iconHeight = 0;
        if (ImageList_GetIconSize(IImageListToHIMAGELIST(systemSmallIcons_.Get()), &iconWidth, &iconHeight) &&
            iconWidth > 0 && iconHeight > 0) {
            const int iconLeft = row.left + Scaled(UiMetrics::kSpaceS);
            const int iconTop = line1.top + ((line1.bottom - line1.top) - iconHeight) / 2;
            const int iconIndex = SystemIconIndex(candidate.isDirectory ? ffui::FolderKey()
                                                                        : ffui::IconKeyForExtension(FileExtension(candidate.name)));
            if (iconIndex >= 0) {
                ImageList_Draw(IImageListToHIMAGELIST(systemSmallIcons_.Get()), iconIndex, dc, iconLeft, iconTop, ILD_TRANSPARENT);
            }
        }
    }

    const int textLeft = row.left + Scaled(UiMetrics::kSpaceS) +
                         Scaled(UiMetrics::kIconSize) + Scaled(UiMetrics::kSpaceXs);

    // indexed-search-allocated-size D7: a right-aligned metadata block renders
    // "logical • Size on Disk • modified" so the two sizes stay visibly distinct
    // without redesigning the result surface. Directories show a dash for logical
    // size (matching the Size column); the on-disk wording comes from the shared
    // helper so the row and the UIA projection cannot drift in meaning.
    const std::wstring metaLogical = candidate.isDirectory ? L"—" : ffui::FormatSize(candidate.sizeBytes);
    const std::wstring metaOnDisk = ffui::SearchAllocatedSizeText(candidate.allocatedSizeBytes,
                                                                  candidate.allocatedSizeKnown, ffui::FormatSize);
    const std::wstring metaModified = FormatFileTime(candidate.modifiedTime);
    const std::wstring metaText = metaLogical + L" • " + metaOnDisk + L" • " + metaModified;

    // Name line: matched span emphasized in an accent-derived color that keeps
    // contrast under every row state (accent on rest/hover/soft-selection,
    // textOnAccent over the filled SelectedFocused state; semibold carries a
    // non-color cue so emphasis never rides on hue alone).
    const COLORREF matchColor =
        (state == UiVisualState::SelectedFocused || highContrast) ? paint.text : ffui::ToColorRef(theme.accent);
    const MatchSpan span = FindMatchSpan(candidate.name, currentPrimaryTerm_);
    int x = textLeft;
    if (span.count == 0 || span.start >= candidate.name.size()) {
        x += DrawRowText(dc, nameFont, x, line1, candidate.name, paint.text);
    } else {
        x += DrawRowText(dc, nameFont, x, line1, candidate.name.substr(0, span.start), paint.text);
        x += DrawRowText(dc, matchFont, x, line1, candidate.name.substr(span.start, span.count), matchColor);
        DrawRowText(dc, nameFont, x, line1, candidate.name.substr(span.start + span.count), paint.text);
    }

    // Second line: location path on the left (capped so long names keep room),
    // metadata block right-aligned; both ellipsized independently.
    SIZE metaSize{};
    {
        HGDIOBJ previous = SelectObject(dc, captionFont);
        GetTextExtentPoint32W(dc, metaText.c_str(), static_cast<int>(metaText.size()), &metaSize);
        SelectObject(dc, previous);
    }
    const auto contextLayout = ComputeSearchContextLayout(textLeft, row.right,
        Scaled(UiMetrics::kSpaceS), Scaled(UiMetrics::kSpaceS), static_cast<int>(metaSize.cx));
    if (!candidate.folder.empty()) {
        SetTextColor(dc, paint.secondary);
        HGDIOBJ previous = SelectObject(dc, captionFont);
        RECT folderRect{contextLayout.locationLeft, line2.top, contextLayout.locationRight, line2.bottom};
        const std::wstring displayFolder = ffui::NormalizeDisplayPath(candidate.folder);
        DrawTextW(dc, displayFolder.c_str(), static_cast<int>(displayFolder.size()), &folderRect,
                  DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
        SelectObject(dc, previous);
    }
    {
        SetTextColor(dc, paint.tertiary);
        HGDIOBJ previous = SelectObject(dc, captionFont);
        RECT metaRect{contextLayout.metadataLeft, line2.top, contextLayout.metadataRight, line2.bottom};
        DrawTextW(dc, metaText.c_str(), static_cast<int>(metaText.size()), &metaRect,
                  DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
        SelectObject(dc, previous);
    }

    // Keyboard-focus indicator, independent of hover/selection.
    if (focused) {
        DrawGdiFocusRing(dc, row, Scaled(UiMetrics::kRadiusSmall),
                         highContrast ? GetSysColor(COLOR_WINDOWTEXT)
                                      : ffui::ToColorRef(theme.focusStroke));
    }
}

int SearchPanel::SystemIconIndex(const std::wstring& key) {
    const auto cached = iconIndexCache_.find(key);
    if (cached != iconIndexCache_.end()) return cached->second;

    int index = -1;
    if (key == ffui::FolderKey()) {
        SHSTOCKICONINFO stock{};
        stock.cbSize = static_cast<DWORD>(sizeof(stock));
        // SHGSI_SYSICONINDEX fills iSysImageIndex with the system image-list
        // index (this SDK ships no SHGSI_ICONINDEX flag).
        if (SUCCEEDED(SHGetStockIconInfo(SIID_FOLDER, SHGSI_SYSICONINDEX, &stock))) index = stock.iSysImageIndex;
    } else {
        std::wstring pseudoPath = L"file";
        if (!key.empty()) {
            if (key[0] == L'.') {
                pseudoPath += key;
            } else {
                pseudoPath += L".";
                pseudoPath += key;
            }
        }
        SHFILEINFOW info{};
        if (SHGetFileInfoW(pseudoPath.c_str(), FILE_ATTRIBUTE_NORMAL, &info, static_cast<UINT>(sizeof(info)),
                           SHGFI_SYSICONINDEX | SHGFI_USEFILEATTRIBUTES) != 0) {
            index = info.iIcon;
        }
    }
    iconIndexCache_[key] = index;
    return index;
}

void SearchPanel::DrawComboItem(const DRAWITEMSTRUCT* item) {
    HDC dc = item->hDC;
    const RECT rect = item->rcItem;
    const bool highContrast = ffui::UiSystemHighContrast();
    const ffui::UiTheme theme = ffui::GetUiTheme(ffui::gUiDarkTheme);
    const bool selected = (item->itemState & ODS_SELECTED) != 0;

    // ui-v3 search: dropdown rows share the row-state grammar — a rounded
    // selection pill instead of a full-square accent band.
    COLORREF background = ffui::ToColorRef(theme.background);
    if (selected) background = ffui::ToColorRef(theme.accent);
    COLORREF text = selected ? ffui::ToColorRef(theme.textOnAccent) : ffui::ToColorRef(theme.text);
    if (highContrast) {
        background = GetSysColor(selected ? COLOR_HIGHLIGHT : COLOR_WINDOW);
        text = GetSysColor(selected ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT);
    }

    HBRUSH backgroundBrush = CreateSolidBrush(background);
    FillRect(dc, &rect, backgroundBrush);
    DeleteObject(backgroundBrush);
    if (selected) {
        RECT pill = rect;
        pill.left += 1;
        pill.right -= 1;
        pill.top += 1;
        pill.bottom -= 1;
        UiGdiRoundedRect(dc, pill, background, Scaled(UiMetrics::kRadiusSmall));
    }

    // Size the buffer from CB_GETLBTEXTLEN so any future longer label cannot
    // overflow the fixed read (native UIA proxies read these same strings).
    const int textLength = static_cast<int>(
        SendMessageW(item->hwndItem, CB_GETLBTEXTLEN, item->itemID, 0));
    if (textLength < 0) return;
    std::wstring itemText(static_cast<size_t>(textLength) + 1, L'\0');
    SendMessageW(item->hwndItem, CB_GETLBTEXT, item->itemID,
                 reinterpret_cast<LPARAM>(itemText.data()));
    SetTextColor(dc, text);
    SetBkMode(dc, TRANSPARENT);
    RECT textRect = rect;
    textRect.left += Scaled(UiMetrics::kSpaceXs);
    DrawTextW(dc, itemText.c_str(), -1, &textRect, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX);
    if ((item->itemState & ODS_FOCUS) != 0) {
        DrawGdiFocusRing(dc, rect, Scaled(UiMetrics::kRadiusSmall),
                         highContrast ? GetSysColor(COLOR_WINDOWTEXT)
                                      : ffui::ToColorRef(theme.focusStroke));
    }
}

void SearchPanel::DrawTextButton(HWND source, const DRAWITEMSTRUCT* item) {
    HDC dc = item->hDC;
    RECT rect = item->rcItem;
    const bool highContrast = ffui::UiSystemHighContrast();
    const ffui::UiTheme theme = ffui::GetUiTheme(ffui::gUiDarkTheme);
    const bool pressed = (item->itemState & ODS_SELECTED) != 0;
    const bool hasFocus = (item->itemState & ODS_FOCUS) != 0;
    // ui-v3 search: quiet secondary buttons with tracked hover (native buttons
    // report pressed/focus but never hover).
    const bool hot = source == sortDirection_ ? directionHot_
                                              : clearHistoryHot_;
    const int radius = Scaled(UiMetrics::kRadiusSmall);

    COLORREF background = pressed ? CompositeOver(theme.pressOverlay, ToColorRef(theme.surfaceElevated))
                     : hot       ? CompositeOver(theme.hoverOverlay, ToColorRef(theme.surfaceElevated))
                                 : ToColorRef(theme.surfaceElevated);
    COLORREF text = ffui::ToColorRef(theme.text);
    COLORREF border = ffui::ToColorRef(theme.border);
    if (highContrast) {
        background = GetSysColor(pressed ? COLOR_BTNSHADOW : COLOR_BTNFACE);
        text = GetSysColor(COLOR_BTNTEXT);
        border = GetSysColor(COLOR_WINDOWTEXT);
    }

    const COLORREF bgErase = highContrast ? GetSysColor(COLOR_WINDOW) : ToColorRef(theme.background);
    HBRUSH eraseBrush = CreateSolidBrush(bgErase);
    if (eraseBrush != nullptr) {
        FillRect(dc, &rect, eraseBrush);
        DeleteObject(eraseBrush);
    }
    {
        HBRUSH fillBrush = CreateSolidBrush(background);
        HPEN borderPen = CreatePen(PS_SOLID, 1, border);
        if (fillBrush != nullptr && borderPen != nullptr) {
            HBRUSH oldBrush = static_cast<HBRUSH>(SelectObject(dc, fillBrush));
            HPEN oldPen = static_cast<HPEN>(SelectObject(dc, borderPen));
            RoundRect(dc, rect.left, rect.top, rect.right, rect.bottom, radius * 2, radius * 2);
            SelectObject(dc, oldBrush);
            SelectObject(dc, oldPen);
        }
        if (fillBrush != nullptr) DeleteObject(fillBrush);
        if (borderPen != nullptr) DeleteObject(borderPen);
    }

    EnsureResultFonts();
    HFONT fallbackFont = list_ != nullptr ? reinterpret_cast<HFONT>(SendMessageW(list_, WM_GETFONT, 0, 0)) : nullptr;
    if (fallbackFont == nullptr) fallbackFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
    HFONT labelFont = resultCaptionFont_ != nullptr ? resultCaptionFont_ : fallbackFont;

    wchar_t textBuffer[128]{};
    GetWindowTextW(source, textBuffer, static_cast<int>(std::size(textBuffer)));
    SetTextColor(dc, text);
    SetBkMode(dc, TRANSPARENT);
    HFONT oldFont = static_cast<HFONT>(SelectObject(dc, labelFont));
    if (source == sortDirection_) {
        // ui-v3 search: direction glyph beside the label. The window text stays
        // the plain direction word so the UIA Name contract remains stable;
        // the arrow affordance is paint-only.
        const int length = static_cast<int>(lstrlenW(textBuffer));
        SIZE textSize{};
        GetTextExtentPoint32W(dc, textBuffer, length, &textSize);
        const int arrowWidth = Scaled(9);
        const int gap = Scaled(4);
        const int contentWidth = arrowWidth + gap + static_cast<int>(textSize.cx);
        const int contentLeft = static_cast<int>(rect.left) +
                                (std::max)(0, (static_cast<int>(rect.right) - static_cast<int>(rect.left) - contentWidth) / 2);
        const POINT center{contentLeft + arrowWidth / 2, (rect.top + rect.bottom) / 2};
        const int halfWidth = Scaled(3);
        const int halfHeight = Scaled(2);
        HBRUSH fillBrush = CreateSolidBrush(text);
        HPEN outlinePen = CreatePen(PS_SOLID, 1, text);
        if (fillBrush != nullptr && outlinePen != nullptr) {
            HBRUSH oldBrush = static_cast<HBRUSH>(SelectObject(dc, fillBrush));
            HPEN oldPen = static_cast<HPEN>(SelectObject(dc, outlinePen));
            POINT triangle[3];
            if (!descending_) {
                triangle[0] = POINT{center.x, center.y - halfHeight};
                triangle[1] = POINT{center.x - halfWidth, center.y + halfHeight};
                triangle[2] = POINT{center.x + halfWidth, center.y + halfHeight};
            } else {
                triangle[0] = POINT{center.x, center.y + halfHeight};
                triangle[1] = POINT{center.x - halfWidth, center.y - halfHeight};
                triangle[2] = POINT{center.x + halfWidth, center.y - halfHeight};
            }
            Polygon(dc, triangle, 3);
            SelectObject(dc, oldBrush);
            SelectObject(dc, oldPen);
        }
        if (fillBrush != nullptr) DeleteObject(fillBrush);
        if (outlinePen != nullptr) DeleteObject(outlinePen);
        RECT labelRect{contentLeft + arrowWidth + gap, rect.top, rect.right, rect.bottom};
        DrawTextW(dc, textBuffer, length, &labelRect, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
    } else {
        DrawTextW(dc, textBuffer, -1, &rect, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
    }
    SelectObject(dc, oldFont);
    if (hasFocus) {
        DrawGdiFocusRing(dc, rect, radius,
                         highContrast ? GetSysColor(COLOR_WINDOWTEXT)
                                      : ffui::ToColorRef(theme.focusStroke));
    }
}

// ui-v3 search a11y: owner-draw for the Filters disclosure button. Renders as
// the same quiet pill the bar used to paint (chevron + caption label, muted
// text, hover/press overlays over the shared background token) while being a
// real BUTTON so UIA exposes an actionable element and keyboard focus rings
// work. High Contrast falls back to system colors like every sibling control.
void SearchPanel::DrawFiltersButton(const DRAWITEMSTRUCT* item) {
    HDC dc = item->hDC;
    const RECT rect = item->rcItem;
    const bool highContrast = ffui::UiSystemHighContrast();
    const ffui::UiTheme theme = ffui::GetUiTheme(ffui::gUiDarkTheme);
    const bool pressed = (item->itemState & ODS_SELECTED) != 0;
    const bool hasFocus = (item->itemState & ODS_FOCUS) != 0;

    COLORREF fill = pressed ? CompositeOver(theme.pressOverlay, ToColorRef(theme.background))
                    : filtersHot_
                        ? CompositeOver(theme.hoverOverlay, ToColorRef(theme.background))
                        : ToColorRef(theme.background);
    COLORREF fg = highContrast ? GetSysColor(COLOR_WINDOWTEXT)
                                 : ffui::ToColorRef(theme.textSecondary);
    if (highContrast) {
        fill = pressed ? GetSysColor(COLOR_BTNSHADOW)
                       : filtersHot_ ? GetSysColor(COLOR_BTNFACE) : GetSysColor(COLOR_WINDOW);
    }
    const int radius = Scaled(UiMetrics::kRadiusSmall);
    const COLORREF bgErase = highContrast ? GetSysColor(COLOR_WINDOW) : ToColorRef(theme.background);
    HBRUSH eraseBrush = CreateSolidBrush(bgErase);
    if (eraseBrush != nullptr) {
        FillRect(dc, &rect, eraseBrush);
        DeleteObject(eraseBrush);
    }
    UiGdiRoundedRect(dc, rect, fill, radius);

    EnsureResultFonts();
    HFONT captionFont = resultCaptionFont_ != nullptr
                            ? resultCaptionFont_
                            : static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
    wchar_t label[32]{};
    GetWindowTextW(item->hwndItem, label, static_cast<int>(std::size(label)));
    const int chevronWidth = Scaled(8);
    SIZE labelSize{};
    SelectObject(dc, captionFont);
    GetTextExtentPoint32W(dc, label, static_cast<int>(lstrlenW(label)), &labelSize);
    // Content block centered in the pill: chevron, small gap, then the label.
    const int contentWidth = chevronWidth + Scaled(UiMetrics::kSpaceXxs) + static_cast<int>(labelSize.cx);
    const int contentLeft = static_cast<int>(rect.left) +
                            (std::max)(0, (static_cast<int>(rect.right) - static_cast<int>(rect.left) - contentWidth) / 2);
    const POINT chevronCenter{contentLeft + chevronWidth / 2, (rect.top + rect.bottom) / 2};
    DrawChevron(dc, chevronCenter, chevronWidth / 2, /*expanded=*/filtersExpanded_, fg);
    SetTextColor(dc, fg);
    SetBkMode(dc, TRANSPARENT);
    RECT labelRect{contentLeft + chevronWidth + Scaled(UiMetrics::kSpaceXxs), rect.top,
                   rect.right, rect.bottom};
    DrawTextW(dc, label, -1, &labelRect, DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
    if (hasFocus) {
        DrawGdiFocusRing(dc, rect, radius,
                         highContrast ? GetSysColor(COLOR_WINDOWTEXT)
                                      : ffui::ToColorRef(theme.focusStroke));
    }
}

int SearchPanel::Scaled(int dipValue) const {
    return static_cast<int>(ffui::UiScaleForWindow(owner_, static_cast<float>(dipValue)) + 0.5f);
}

int SearchPanel::Scaled(float dipValue) const {
    return static_cast<int>(ffui::UiScaleForWindow(owner_, dipValue) + 0.5f);
}

void SearchPanel::OnDpiChanged() {
    resultFontScale_ = -1.0f;
    searchResourcesReady_ = false;
    searchTarget_.Reset();
    lastSearchEditMargins_ = 0;
    EnsureResultFonts();
    EnsureRowMetrics();
    if (queryEdit_ != nullptr) InvalidateRect(queryEdit_, nullptr, TRUE);
    if (filterBar_ != nullptr) InvalidateRect(filterBar_, nullptr, TRUE);
    if (list_ != nullptr) InvalidateRect(list_, nullptr, TRUE);
}

void SearchPanel::PaintSearchEdit(HWND hwnd) {
    PAINTSTRUCT paint{};
    HDC dc = BeginPaint(hwnd, &paint);
    if (!dc) return;

    const float dpi = ffui::UiDpiScaleForWindow(hwnd);
    if (!searchResourcesReady_ || dpi != lastSearchDpi_) {
        searchFactory_.Reset();
        searchTarget_.Reset();
        searchWriteFactory_.Reset();
        searchFormat_.Reset();
        searchGlyphFormat_.Reset();
        lastSearchDpi_ = dpi;
        searchResourcesReady_ = false;
        if (SUCCEEDED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, IID_PPV_ARGS(&searchFactory_)))) {
            D2D1_RENDER_TARGET_PROPERTIES properties = D2D1::RenderTargetProperties(
                D2D1_RENDER_TARGET_TYPE_DEFAULT,
                D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_IGNORE),
                96.0f * dpi, 96.0f * dpi, D2D1_RENDER_TARGET_USAGE_NONE, D2D1_FEATURE_LEVEL_DEFAULT);
            if (SUCCEEDED(searchFactory_->CreateDCRenderTarget(&properties, &searchTarget_)) &&
                SUCCEEDED(DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                                              reinterpret_cast<IUnknown**>(searchWriteFactory_.GetAddressOf()))) &&
                SUCCEEDED(UiCreateTextFormat(searchWriteFactory_.Get(), UiTypeSize(UiTypeRole::Body),
                                             DWRITE_FONT_WEIGHT_NORMAL, L"Segoe UI", &searchFormat_))) {
                searchTarget_->SetDpi(96.0f * dpi, 96.0f * dpi);
                searchFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                searchFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
                Microsoft::WRL::ComPtr<IDWriteTextFormat> glyphFormat;
                searchGlyphMapped_ = false;
                const wchar_t* iconFont = ffui::ResolveUiIconFontFamily(searchWriteFactory_.Get());
                if (SUCCEEDED(UiCreateTextFormat(searchWriteFactory_.Get(), UiTypeSize(UiTypeRole::Body),
                                                 DWRITE_FONT_WEIGHT_NORMAL, iconFont,
                                                 &glyphFormat))) {
                    glyphFormat->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
                    searchGlyphFormat_ = std::move(glyphFormat);
                    HFONT probeFont = CreateFontW(-Scaled(UiTypeSize(UiTypeRole::Body)), 0, 0, 0, FW_NORMAL,
                                                  FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                                  CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH,
                                                  iconFont);
                    if (probeFont != nullptr) {
                        HFONT oldProbe = static_cast<HFONT>(SelectObject(dc, probeFont));
                        wchar_t face[64]{};
                        GetTextFaceW(dc, static_cast<int>(std::size(face)), face);
                        if (_wcsicmp(face, iconFont) == 0) {
                            wchar_t codes[2] = {L'\uE721', L'\uF8FF'};
                            WORD indices[2]{0xFFFF, 0xFFFF};
                            if (GetGlyphIndicesW(dc, codes, 2, indices, GGI_MARK_NONEXISTING_GLYPHS) == 2 &&
                                indices[0] != 0xFFFF && indices[0] != 0 && indices[0] != indices[1]) {
                                searchGlyphMapped_ = true;
                            }
                        }
                        SelectObject(dc, oldProbe);
                        DeleteObject(probeFont);
                    }
                }
                searchResourcesReady_ = true;
            }
        }
    }

    if (!searchResourcesReady_) {
        EndPaint(hwnd, &paint);
        return;
    }

    RECT client{};
    GetClientRect(hwnd, &client);
    if (FAILED(searchTarget_->BindDC(dc, &client))) {
        searchResourcesReady_ = false;
        searchTarget_.Reset();
        EndPaint(hwnd, &paint);
        return;
    }

    const float safeDpi = dpi > 0.0f ? dpi : 1.0f;
    const float widthDip = static_cast<float>(client.right) / safeDpi;
    const float heightDip = static_cast<float>(client.bottom) / safeDpi;

    const bool highContrast = ffui::UiSystemHighContrast();
    const ffui::UiTheme theme = ffui::GetUiTheme(ffui::gUiDarkTheme);
    const D2D1_COLOR_F bgColor = highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_WINDOW)) : theme.background;
    const D2D1_COLOR_F borderColor = highContrast
        ? ffui::ToD2DColor(GetSysColor(searchEditFocused_ ? COLOR_HIGHLIGHT : COLOR_WINDOWTEXT))
        : (searchEditFocused_ ? theme.focusStroke : theme.searchBorder);
    const D2D1_COLOR_F normalTextColor = highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_WINDOWTEXT)) : theme.searchText;
    const D2D1_COLOR_F placeholderColor = highContrast ? ffui::ToD2DColor(GetSysColor(COLOR_GRAYTEXT)) : theme.searchPlaceholder;

    searchTarget_->BeginDraw();
    searchTarget_->Clear(bgColor);
    ComPtr<ID2D1SolidColorBrush> border;
    ComPtr<ID2D1SolidColorBrush> textBrush;
    searchTarget_->CreateSolidColorBrush(borderColor, &border);
    searchTarget_->CreateSolidColorBrush(normalTextColor, &textBrush);
    const auto bounds = D2D1::RectF(0.5f, 0.5f, (std::max)(1.0f, widthDip - 0.5f), (std::max)(1.0f, heightDip - 0.5f));
    if (border) {
        searchTarget_->DrawRoundedRectangle(D2D1::RoundedRect(bounds, UiMetrics::kRadiusField, UiMetrics::kRadiusField),
                                            border.Get(), searchEditFocused_ ? 1.5f : 1.0f);
    }

    // Fluent focus accent: a restrained accent baseline along the bottom edge
    // so the focused field reads as contained and active.
    if (searchEditFocused_ && border) {
        const auto accentLine = D2D1::RectF(0.5f, (std::max)(0.5f, heightDip - 2.0f),
                                            (std::max)(1.0f, widthDip - 0.5f),
                                            (std::max)(1.0f, heightDip - 0.5f));
        searchTarget_->FillRectangle(accentLine, border.Get());
    }

    int length = GetWindowTextLengthW(hwnd);
    std::wstring text(static_cast<size_t>(length) + 1, L'\0');
    GetWindowTextW(hwnd, text.data(), length + 1);
    text.resize(static_cast<size_t>(length));
    const bool isPlaceholder = text.empty();
    if (isPlaceholder) {
        text = persistentCoverage_
            ? L"Search indexed files\u2026 (try ext:cpp, kind:image, size:>10mb, OR, -exclude)"
            : L"Search browsed folders\u2026 (try ext:cpp, kind:image, size:>10mb, OR, -exclude)";
        textBrush.Reset();
        searchTarget_->CreateSolidColorBrush(placeholderColor, &textBrush);
    }
    // ui-v3 search: leading magnifier glyph anchors the field's purpose; the
    // text block yields on the right to the clear affordance when present.
    float textLeftDip = 10.0f;
    float rightPadDip = length > 0 ? kSpaceClearArrowMarginDip + 18.0f : 10.0f;
    {
        const auto glyphRect = D2D1::RectF(8.0f, 0.0f, 8.0f + UiMetrics::kIconSizeLg, heightDip);
        if (textBrush) {
            if (searchGlyphFormat_ && searchGlyphMapped_) {
                searchTarget_->DrawText(L"\uE721", 1, searchGlyphFormat_.Get(), glyphRect,
                                        textBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP);
            } else {
                const float cx = 8.0f + UiMetrics::kIconSizeLg * 0.42f;
                const float cy = heightDip * 0.46f;
                const float radius = 4.25f;
                searchTarget_->DrawEllipse(D2D1::Ellipse(D2D1::Point2F(cx, cy), radius, radius),
                                           textBrush.Get(), 1.35f);
                searchTarget_->DrawLine(D2D1::Point2F(cx + radius * 0.7f, cy + radius * 0.7f),
                                        D2D1::Point2F(cx + radius + 3.5f, cy + radius + 3.5f),
                                        textBrush.Get(), 1.35f);
            }
        }
        textLeftDip = 8.0f + UiMetrics::kIconSizeLg + UiMetrics::kSpaceS;
    }

    // Keep the native EDIT control's margins synced with our D2D text origin
    // in physical pixels so caret placement and click hit-testing align.
    const WORD leftMarginPx = static_cast<WORD>(textLeftDip * safeDpi + 0.5f);
    const WORD rightMarginPx = static_cast<WORD>(rightPadDip * safeDpi + 0.5f);
    const LPARAM desiredMargins = MAKELPARAM(leftMarginPx, rightMarginPx);
    if (desiredMargins != lastSearchEditMargins_) {
        lastSearchEditMargins_ = desiredMargins;
        SendMessageW(hwnd, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, desiredMargins);
    }

    const auto textRect = D2D1::RectF(textLeftDip, 0.0f,
                                      (std::max)(textLeftDip + 20.0f, widthDip - rightPadDip),
                                      (std::max)(6.0f, heightDip));
    if (textBrush) {
        DWORD selStart = 0;
        DWORD selEnd = 0;
        if (!isPlaceholder && searchWriteFactory_ && searchFormat_) {
            SendMessageW(hwnd, EM_GETSEL, reinterpret_cast<WPARAM>(&selStart), reinterpret_cast<LPARAM>(&selEnd));
        }
        std::vector<D2D1_RECT_F> hcSelectionRects;
        if (!isPlaceholder && selEnd > selStart && selStart < text.size() && searchWriteFactory_ && searchFormat_) {
            const UINT32 clampedEnd = static_cast<UINT32>((std::min)(static_cast<size_t>(selEnd), text.size()));
            ComPtr<IDWriteTextLayout> layout;
            if (SUCCEEDED(searchWriteFactory_->CreateTextLayout(
                    text.c_str(), static_cast<UINT32>(text.size()), searchFormat_.Get(),
                    textRect.right - textRect.left, textRect.bottom - textRect.top, &layout))) {
                UINT32 hitCount = 0;
                layout->HitTestTextRange(selStart, clampedEnd - selStart, textRect.left, textRect.top,
                                         nullptr, 0, &hitCount);
                if (hitCount > 0) {
                    std::vector<DWRITE_HIT_TEST_METRICS> metrics(hitCount);
                    if (SUCCEEDED(layout->HitTestTextRange(selStart, clampedEnd - selStart, textRect.left, textRect.top,
                                                           metrics.data(), hitCount, &hitCount))) {
                        const D2D1_COLOR_F selColor = highContrast
                            ? ffui::ToD2DColor(GetSysColor(COLOR_HIGHLIGHT))
                            : theme.selectionSoft;
                        ComPtr<ID2D1SolidColorBrush> selBrush;
                        if (SUCCEEDED(searchTarget_->CreateSolidColorBrush(selColor, &selBrush))) {
                            for (UINT32 i = 0; i < hitCount; ++i) {
                                const auto& m = metrics[i];
                                const D2D1_RECT_F selRect =
                                    D2D1::RectF(m.left, m.top, m.left + m.width, m.top + m.height);
                                searchTarget_->FillRectangle(selRect, selBrush.Get());
                                if (highContrast) hcSelectionRects.push_back(selRect);
                            }
                        }
                    }
                }
            }
        }
        searchTarget_->DrawText(text.c_str(), static_cast<UINT32>(text.size()), searchFormat_.Get(), textRect,
                                textBrush.Get(), D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        if (highContrast && !hcSelectionRects.empty()) {
            ComPtr<ID2D1SolidColorBrush> hcSelTextBrush;
            if (SUCCEEDED(searchTarget_->CreateSolidColorBrush(
                    ffui::ToD2DColor(GetSysColor(COLOR_HIGHLIGHTTEXT)), &hcSelTextBrush))) {
                for (const D2D1_RECT_F& selRect : hcSelectionRects) {
                    searchTarget_->PushAxisAlignedClip(selRect, D2D1_ANTIALIAS_MODE_ALIASED);
                    searchTarget_->DrawText(text.c_str(), static_cast<UINT32>(text.size()), searchFormat_.Get(),
                                            textRect, hcSelTextBrush.Get(),
                                            D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
                    searchTarget_->PopAxisAlignedClip();
                }
            }
        }
    }
    const HRESULT drawResult = searchTarget_->EndDraw();
    if (FAILED(drawResult) && drawResult == D2DERR_RECREATE_TARGET) {
        searchResourcesReady_ = false;
        searchTarget_.Reset();
        InvalidateRect(hwnd, nullptr, FALSE);
    }
    EndPaint(hwnd, &paint);
}

// ---------------------------------------------------------------------------
// ui-v3 search: custom-painted surfaces. The filter/disclosure bar carries the
// Filters disclosure pill, active-filter chips, the live status line, and the
// searching progress band; the query field hosts an in-field clear affordance;
// an empty result list renders a deliberate explanatory state instead of blank
// canvas. All colors come from GetUiTheme tokens (High Contrast falls back to
// system colors); no filesystem access happens on any of these paths.
// ---------------------------------------------------------------------------

void SearchPanel::PaintFilterBar(HWND hwnd) {
    PAINTSTRUCT paint{};
    HDC windowDc = BeginPaint(hwnd, &paint);
    if (!windowDc) return;

    const ffui::UiTheme theme = ffui::GetUiTheme(ffui::gUiDarkTheme);
    const bool highContrast = ffui::UiSystemHighContrast();
    RECT client{};
    GetClientRect(hwnd, &client);
    const int clientW = (std::max)(0L, client.right - client.left);
    const int clientH = (std::max)(0L, client.bottom - client.top);
    HDC dc = windowDc;
    HDC memDc = clientW > 0 && clientH > 0 ? CreateCompatibleDC(windowDc) : nullptr;
    HBITMAP backBuffer = memDc != nullptr ? CreateCompatibleBitmap(windowDc, clientW, clientH) : nullptr;
    HBITMAP oldBitmap = nullptr;
    if (memDc != nullptr && backBuffer != nullptr) {
        oldBitmap = static_cast<HBITMAP>(SelectObject(memDc, backBuffer));
        dc = memDc;
    }

    const COLORREF background = highContrast ? GetSysColor(COLOR_WINDOW) : ffui::ToColorRef(theme.background);
    HBRUSH backgroundBrush = CreateSolidBrush(background);
    if (backgroundBrush != nullptr) {
        FillRect(dc, &client, backgroundBrush);
        DeleteObject(backgroundBrush);
    }

    EnsureResultFonts();
    HFONT fallbackFont = reinterpret_cast<HFONT>(SendMessageW(list_, WM_GETFONT, 0, 0));
    if (fallbackFont == nullptr) fallbackFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
    HFONT captionFont = resultCaptionFont_ != nullptr ? resultCaptionFont_ : fallbackFont;
    const COLORREF textMuted = highContrast ? GetSysColor(COLOR_GRAYTEXT) : ffui::ToColorRef(theme.textSecondary);

    const int barHeight = client.bottom - client.top;
    const int chipHeight = (std::min)((std::max)(2, barHeight - 2), Scaled(18));
    const int chipTop = client.top + (std::max)(0, barHeight - chipHeight) / 2;
    const int chipBottom = chipTop + chipHeight;
    const int chipRadius = chipHeight / 2;
    int x = client.left + Scaled(UiMetrics::kSpaceXs);

    // --- Filters disclosure ----------------------------------------------
    // ui-v3 search a11y: the disclosure is a real owner-draw BUTTON placed by
    // Reposition over this spot; painting here only reserves its span so the
    // chips/status flow around the placed control.
    {
        const int toggleLeft = client.left + Scaled(kFiltersToggleInsetDip);
        const int toggleRight =
            (std::min)(static_cast<int>(client.right), toggleLeft + Scaled(kFiltersToggleWidthDip));
        x = toggleRight + Scaled(kFiltersToggleGapDip);
    }

    // --- Active-filter chips (Info pills; click clears the filter) -------
    const auto drawChip = [&](RECT rect, const std::wstring& label, bool dismissible, bool hovered,
                              COLORREF fill, COLORREF fg) {
        if (rect.right <= rect.left) return;
        UiGdiRoundedRect(dc, rect, hovered ? CompositeOver(theme.hoverOverlay, fill) : fill, chipRadius);
        SIZE labelSize{};
        SelectObject(dc, captionFont);
        GetTextExtentPoint32W(dc, label.c_str(), static_cast<int>(label.size()), &labelSize);
        SetTextColor(dc, fg);
        SetBkMode(dc, TRANSPARENT);
        const int closeSlot = dismissible ? Scaled(14) : 0;
        RECT labelRect{rect.left + Scaled(UiMetrics::kSpaceS), rect.top,
                       (std::max)(rect.left, rect.right - closeSlot - Scaled(UiMetrics::kSpaceXxs)),
                       rect.bottom};
        DrawTextW(dc, label.c_str(), static_cast<int>(label.size()), &labelRect,
                  DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | DT_END_ELLIPSIS);
        if (dismissible) {
            const POINT center{rect.right - Scaled(7), (rect.top + rect.bottom) / 2};
            DrawCloseGlyph(dc, center, Scaled(2.5f), fg, 1);
        }
    };
    const int statusReserve = Scaled(170);
    const int chipRightLimit = (std::max)(x, static_cast<int>(client.right) - statusReserve);
    const COLORREF chipFill = highContrast ? GetSysColor(COLOR_BTNFACE)
                                           : CompositeOver(theme.selectionSoft, background);
    const COLORREF chipFg = highContrast ? GetSysColor(COLOR_WINDOWTEXT) : ffui::ToColorRef(theme.info);
    if (scopeChipActive_ && !scopeChipText_.empty()) {
        SIZE labelSize{};
        SelectObject(dc, captionFont);
        GetTextExtentPoint32W(dc, scopeChipText_.c_str(), static_cast<int>(scopeChipText_.size()), &labelSize);
        const int width = Scaled(UiMetrics::kSpaceS) * 2 + Scaled(14) + static_cast<int>(labelSize.cx);
        if (x + width <= chipRightLimit) {
            scopeChipRect_ = RECT{x, chipTop, x + width, chipBottom};
            drawChip(scopeChipRect_, scopeChipText_, /*dismissible=*/true, hoveredChip_ == kChipScope,
                     chipFill, chipFg);
            x = scopeChipRect_.right + Scaled(UiMetrics::kSpaceXs);
        } else {
            scopeChipRect_ = RECT{};
        }
    } else {
        scopeChipRect_ = RECT{};
    }
    if (sortChipActive_ && !sortChipText_.empty()) {
        SIZE labelSize{};
        SelectObject(dc, captionFont);
        GetTextExtentPoint32W(dc, sortChipText_.c_str(), static_cast<int>(sortChipText_.size()), &labelSize);
        const int width = Scaled(UiMetrics::kSpaceS) * 2 + Scaled(14) + static_cast<int>(labelSize.cx);
        if (x + width <= chipRightLimit) {
            sortChipRect_ = RECT{x, chipTop, x + width, chipBottom};
            drawChip(sortChipRect_, sortChipText_, /*dismissible=*/true, hoveredChip_ == kChipSort,
                     chipFill, chipFg);
            x = sortChipRect_.right + Scaled(UiMetrics::kSpaceXs);
        } else {
            sortChipRect_ = RECT{};
        }
    } else {
        sortChipRect_ = RECT{};
    }
    if (!engineActive_) {
        // ui-v3 search: degraded engine gets its own distinct chip (paired with
        // the status wording so meaning never rides on color alone).
        const wchar_t* label = L"Browsed snapshot";
        SIZE labelSize{};
        SelectObject(dc, captionFont);
        GetTextExtentPoint32W(dc, label, static_cast<int>(wcslen(label)), &labelSize);
        const int width = Scaled(UiMetrics::kSpaceS) * 2 + static_cast<int>(labelSize.cx);
        if (x + width <= chipRightLimit) {
            RECT degradedRect{x, chipTop, x + width, chipBottom};
            drawChip(degradedRect, label, false, false,
                     highContrast ? GetSysColor(COLOR_BTNFACE) : ffui::ToColorRef(theme.badgeDegradedBg),
                     highContrast ? GetSysColor(COLOR_WINDOWTEXT) : ffui::ToColorRef(theme.badgeDegradedText));
            x = degradedRect.right + Scaled(UiMetrics::kSpaceXs);
        }
    }

    // --- Quick Filter Chips (click toggles query operator) ---------------
    std::wstring currentQueryText;
    if (queryEdit_ != nullptr) {
        const int qLen = GetWindowTextLengthW(queryEdit_);
        if (qLen > 0) {
            currentQueryText.resize(static_cast<size_t>(qLen) + 1);
            GetWindowTextW(queryEdit_, currentQueryText.data(), qLen + 1);
            currentQueryText.resize(static_cast<size_t>(qLen));
        }
    }
    for (size_t qi = 0; qi < kQuickFilterChipCount; ++qi) {
        quickChipVisible_[qi] = false;
        quickChipRects_[qi] = RECT{};
        const wchar_t* qLabel = kQuickFilterChips[qi].label;
        SIZE lsz{};
        SelectObject(dc, captionFont);
        GetTextExtentPoint32W(dc, qLabel, static_cast<int>(wcslen(qLabel)), &lsz);
        const int cw = Scaled(UiMetrics::kSpaceS) * 2 + static_cast<int>(lsz.cx);
        if (x + cw > chipRightLimit) break;
        const bool active = QueryContainsTokenInsensitive(currentQueryText, kQuickFilterChips[qi].token);
        const bool hot = hoveredChip_ == (kChipQuickBase + static_cast<int>(qi));
        const COLORREF qFill = highContrast
            ? GetSysColor(active ? COLOR_HIGHLIGHT : COLOR_BTNFACE)
            : (active ? ffui::ToColorRef(theme.accent) : ffui::ToColorRef(theme.surfaceElevated));
        const COLORREF qFg = highContrast
            ? GetSysColor(active ? COLOR_HIGHLIGHTTEXT : COLOR_WINDOWTEXT)
            : (active ? ffui::ToColorRef(theme.textOnAccent) : ffui::ToColorRef(theme.textSecondary));
        quickChipRects_[qi] = RECT{x, chipTop, x + cw, chipBottom};
        quickChipVisible_[qi] = true;
        drawChip(quickChipRects_[qi], qLabel, false, hot, qFill, qFg);
        x += cw + Scaled(UiMetrics::kSpaceXxs);
    }

    // --- Live status line (right-aligned in the remaining space) ---------
    if (x + Scaled(UiMetrics::kSpaceXs) < client.right - Scaled(UiMetrics::kSpaceXs)) {
        COLORREF statusColor = textMuted;
        if (!statusWarning_.empty()) {
            statusColor = highContrast ? GetSysColor(COLOR_WINDOWTEXT) : ffui::ToColorRef(theme.warning);
        } else if (statusKind_ == StatusKind::Searching) {
            statusColor = highContrast ? GetSysColor(COLOR_WINDOWTEXT) : ffui::ToColorRef(theme.accent);
        } else if (statusKind_ == StatusKind::NoResults) {
            statusColor = textMuted;
        }
        SelectObject(dc, captionFont);
        SetTextColor(dc, statusColor);
        SetBkMode(dc, TRANSPARENT);
        RECT statusRect{x + Scaled(UiMetrics::kSpaceXs), client.top,
                        client.right - Scaled(UiMetrics::kSpaceXs), client.bottom - Scaled(3)};
        DrawTextW(dc, statusText_.c_str(), static_cast<int>(statusText_.size()), &statusRect,
                  DT_SINGLELINE | DT_VCENTER | DT_RIGHT | DT_NOPREFIX | DT_END_ELLIPSIS);
    }

    // --- Searching progress cue ------------------------------------------
    if (statusKind_ == StatusKind::Searching && client.right > client.left) {
        const RECT bandRect{client.left, (std::max)(client.top, client.bottom - Scaled(3)),
                            client.right, client.bottom};
        UiGdiRoundedRect(dc, bandRect,
                         highContrast ? GetSysColor(COLOR_BTNFACE) : CompositeOver(theme.dividerSubtle, background),
                         Scaled(1.5f));
        const float travel = static_cast<float>(bandRect.right - bandRect.left) * 0.75f;
        const int bandLeft = bandRect.left + static_cast<int>(travel * progressPhase_);
        RECT indicator{bandLeft, bandRect.top,
                       (std::min)(static_cast<int>(bandRect.right), bandLeft + Scaled(36)), bandRect.bottom};
        if (indicator.right > indicator.left) {
            UiGdiRoundedRect(dc, indicator,
                             highContrast ? GetSysColor(COLOR_HIGHLIGHT) : ffui::ToColorRef(theme.accent),
                             Scaled(1.5f));
        }
    }
    if (dc == memDc) {
        BitBlt(windowDc, 0, 0, clientW, clientH, memDc, 0, 0, SRCCOPY);
        SelectObject(memDc, oldBitmap);
    }
    if (backBuffer != nullptr) DeleteObject(backBuffer);
    if (memDc != nullptr) DeleteDC(memDc);
    EndPaint(hwnd, &paint);
}

void SearchPanel::PaintClearQueryButton(HWND hwnd) {
    PAINTSTRUCT paint{};
    HDC windowDc = BeginPaint(hwnd, &paint);
    if (!windowDc) return;

    // ui-v3 search: circular clear affordance matching the field's token set;
    // hover lifts the ring to focusStroke so the target reads as interactive.
    const ffui::UiTheme theme = ffui::GetUiTheme(ffui::gUiDarkTheme);
    const bool highContrast = ffui::UiSystemHighContrast();
    RECT client{};
    GetClientRect(hwnd, &client);
    const int clientW = (std::max)(0L, client.right - client.left);
    const int clientH = (std::max)(0L, client.bottom - client.top);
    HDC dc = windowDc;
    HDC memDc = clientW > 0 && clientH > 0 ? CreateCompatibleDC(windowDc) : nullptr;
    HBITMAP backBuffer = memDc != nullptr ? CreateCompatibleBitmap(windowDc, clientW, clientH) : nullptr;
    HBITMAP oldBitmap = nullptr;
    if (memDc != nullptr && backBuffer != nullptr) {
        oldBitmap = static_cast<HBITMAP>(SelectObject(memDc, backBuffer));
        dc = memDc;
    }

    HBRUSH backgroundBrush = CreateSolidBrush(highContrast ? GetSysColor(COLOR_WINDOW)
                                                           : ffui::ToColorRef(theme.background));
    if (backgroundBrush != nullptr) {
        FillRect(dc, &client, backgroundBrush);
        DeleteObject(backgroundBrush);
    }

    const COLORREF ringColor = clearQueryHot_
        ? (highContrast ? GetSysColor(COLOR_WINDOWTEXT) : ffui::ToColorRef(theme.focusStroke))
        : (highContrast ? GetSysColor(COLOR_GRAYTEXT) : ffui::ToColorRef(theme.searchBorder));
    HPEN pen = CreatePen(PS_SOLID, 1, ringColor);
    if (pen != nullptr) {
        const RECT ellipse{client.left + 1, client.top + 1, client.right - 1, client.bottom - 1};
        HBRUSH oldBrush = static_cast<HBRUSH>(SelectObject(dc, GetStockObject(NULL_BRUSH)));
        HPEN oldPen = static_cast<HPEN>(SelectObject(dc, pen));
        Ellipse(dc, ellipse.left, ellipse.top, ellipse.right, ellipse.bottom);
        SelectObject(dc, oldBrush);
        SelectObject(dc, oldPen);
        DeleteObject(pen);
    }
    const POINT center{(client.left + client.right) / 2, (client.top + client.bottom) / 2};
    DrawCloseGlyph(dc, center, Scaled(4),
                   highContrast ? GetSysColor(COLOR_WINDOWTEXT) : ffui::ToColorRef(theme.searchText),
                   clearQueryHot_ ? 2 : 1);
    if (dc == memDc) {
        BitBlt(windowDc, 0, 0, clientW, clientH, memDc, 0, 0, SRCCOPY);
        SelectObject(memDc, oldBitmap);
    }
    if (backBuffer != nullptr) DeleteObject(backBuffer);
    if (memDc != nullptr) DeleteDC(memDc);
    EndPaint(hwnd, &paint);
}

bool SearchPanel::ShouldPaintListEmptyState() const {
    return visible_ && list_ != nullptr && results_.empty();
}

void SearchPanel::PaintListEmptyState(HWND hwnd) {
    PAINTSTRUCT paint{};
    HDC windowDc = BeginPaint(hwnd, &paint);
    if (!windowDc) return;

    const ffui::UiTheme theme = ffui::GetUiTheme(ffui::gUiDarkTheme);
    const bool highContrast = ffui::UiSystemHighContrast();
    RECT client{};
    GetClientRect(hwnd, &client);
    const int clientW = (std::max)(0L, client.right - client.left);
    const int clientH = (std::max)(0L, client.bottom - client.top);
    HDC dc = windowDc;
    HDC memDc = clientW > 0 && clientH > 0 ? CreateCompatibleDC(windowDc) : nullptr;
    HBITMAP backBuffer = memDc != nullptr ? CreateCompatibleBitmap(windowDc, clientW, clientH) : nullptr;
    HBITMAP oldBitmap = nullptr;
    if (memDc != nullptr && backBuffer != nullptr) {
        oldBitmap = static_cast<HBITMAP>(SelectObject(memDc, backBuffer));
        dc = memDc;
    }

    HBRUSH backgroundBrush = CreateSolidBrush(highContrast ? GetSysColor(COLOR_WINDOW)
                                                           : ffui::ToColorRef(theme.background));
    if (backgroundBrush != nullptr) {
        FillRect(dc, &client, backgroundBrush);
        DeleteObject(backgroundBrush);
    }
    EnsureResultFonts();

    // final-product-completion-and-production-readiness 6.1: idle / searching /
    // no-results are never a blank owner-data rectangle.
    const bool idle = query_ == nullptr || GetWindowTextLengthW(query_) == 0;
    const wchar_t* title = statusKind_ == StatusKind::Searching ? L"Searching\u2026"
                         : idle ? L"Fast Search" : L"No matches";
    std::wstring body;
    if (statusKind_ == StatusKind::Searching) {
        body = L"Looking in ";
        body += ScopeDisplayName();
        body += L"\u2026";
    } else if (idle) {
        body = L"Type a name, extension, or path.";
    } else {
        body = L"No files match";
        if (!currentPrimaryTerm_.empty()) {
            body += L" \u201C";
            body += currentPrimaryTerm_;
            body += L"\u201D";
        }
        body += L" in ";
        body += ScopeDisplayName();
        body += L".";
    }
    if (!engineActive_) {
        body += L" The index service is offline \u2014 results come from browsed folders.";
    } else if (!persistentCoverage_) {
        body += L" Only browsed folders are available.";
    }
    if (!statusWarning_.empty()) {
        body += L" ";
        body += statusWarning_;
    }
    if (!idle) {
        body += L" Try a shorter name or widen the scope under Filters.";
    }

    HFONT fallbackFont = reinterpret_cast<HFONT>(SendMessageW(list_, WM_GETFONT, 0, 0));
    if (fallbackFont == nullptr) fallbackFont = static_cast<HFONT>(GetStockObject(DEFAULT_GUI_FONT));
    HFONT titleFont = resultMatchFont_ != nullptr ? resultMatchFont_ : fallbackFont;
    HFONT bodyFont = resultCaptionFont_ != nullptr ? resultCaptionFont_ : fallbackFont;

    const COLORREF titleColor = highContrast ? GetSysColor(COLOR_WINDOWTEXT) : ffui::ToColorRef(theme.text);
    const COLORREF bodyColor = highContrast ? GetSysColor(COLOR_GRAYTEXT) : ffui::ToColorRef(theme.textSecondary);
    const int blockWidth = (std::max)(0, (std::min)(static_cast<int>(client.right - client.left) - Scaled(UiMetrics::kSpaceL),
                                                    Scaled(520)));

    if (blockWidth > 0) {
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, titleColor);
        RECT titleRect{0, 0, blockWidth, Scaled(56)};
        SelectObject(dc, titleFont);
        DrawTextW(dc, title, -1, &titleRect, DT_CALCRECT | DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
        SetTextColor(dc, bodyColor);
        RECT bodyRect{0, 0, blockWidth, 0};
        SelectObject(dc, bodyFont);
        DrawTextW(dc, body.c_str(), static_cast<int>(body.size()), &bodyRect,
                  DT_CALCRECT | DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);

        const int blockHeight = (titleRect.bottom - titleRect.top) + Scaled(UiMetrics::kSpaceS) +
                                (bodyRect.bottom - bodyRect.top);
        int y = client.top + (std::max)(0, static_cast<int>(client.bottom - client.top) - blockHeight) / 2;
        const int x = client.left + (std::max)(0, static_cast<int>(client.right - client.left) - blockWidth) / 2;

        RECT titleOut{x, y, x + blockWidth, y + (titleRect.bottom - titleRect.top)};
        SelectObject(dc, titleFont);
        SetTextColor(dc, titleColor);
        DrawTextW(dc, title, -1, &titleOut, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
        y += (titleRect.bottom - titleRect.top) + Scaled(UiMetrics::kSpaceS);
        RECT bodyOut{x, y, x + blockWidth, y + (bodyRect.bottom - bodyRect.top)};
        SelectObject(dc, bodyFont);
        SetTextColor(dc, bodyColor);
        DrawTextW(dc, body.c_str(), static_cast<int>(body.size()), &bodyOut,
                  DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
    }

    if (dc == memDc) {
        BitBlt(windowDc, 0, 0, clientW, clientH, memDc, 0, 0, SRCCOPY);
        SelectObject(memDc, oldBitmap);
    }
    if (backBuffer != nullptr) DeleteObject(backBuffer);
    if (memDc != nullptr) DeleteDC(memDc);
    EndPaint(hwnd, &paint);
}

// --- Filter-bar interaction (presentation-level hover/click routing) -------

void SearchPanel::HandleFilterBarMouseMove(LPARAM lParam) {
    const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
    int chip = kChipNone;
    if (scopeChipActive_ && PtInRect(&scopeChipRect_, point)) chip = kChipScope;
    else if (sortChipActive_ && PtInRect(&sortChipRect_, point)) chip = kChipSort;
    else {
        for (size_t qi = 0; qi < kQuickFilterChipCount; ++qi) {
            if (quickChipVisible_[qi] && PtInRect(&quickChipRects_[qi], point)) {
                chip = kChipQuickBase + static_cast<int>(qi);
                break;
            }
        }
    }
    if (chip != hoveredChip_) {
        hoveredChip_ = chip;
        if (filterBar_) InvalidateRect(filterBar_, nullptr, FALSE);
    }
}

void SearchPanel::HandleFilterBarMouseLeave() {
    if (hoveredChip_ != kChipNone) {
        hoveredChip_ = kChipNone;
        if (filterBar_) InvalidateRect(filterBar_, nullptr, FALSE);
    }
}

void SearchPanel::HandleFilterBarClick(LPARAM lParam) {
    const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
    // The Filters disclosure is a real child button; expansion is driven from
    // its BN_CLICKED path, not by hit-testing the bar.
    // ui-v3 search: clicking a chip clears that filter through the exact same
    // control/model path the combo itself uses, then re-runs the query.
    if (scopeChipActive_ && PtInRect(&scopeChipRect_, point)) {
        if (scope_ != nullptr) {
            SendMessageW(scope_, CB_SETCURSEL, 3, 0);
            UpdateFilterSummary();
            Dispatch(false);
        }
        return;
    }
    if (sortChipActive_ && PtInRect(&sortChipRect_, point)) {
        if (sort_ != nullptr) {
            SendMessageW(sort_, CB_SETCURSEL, 0, 0);
            descending_ = false;
            if (sortDirection_ != nullptr) SetWindowTextW(sortDirection_, L"Ascending");
            UpdateFilterSummary();
            Dispatch(false);
        }
        return;
    }
    for (size_t qi = 0; qi < kQuickFilterChipCount; ++qi) {
        if (quickChipVisible_[qi] && PtInRect(&quickChipRects_[qi], point)) {
            if (queryEdit_ != nullptr) {
                const int qLen = GetWindowTextLengthW(queryEdit_);
                std::wstring current(static_cast<size_t>((std::max)(0, qLen)) + 1, L'\0');
                if (qLen > 0) GetWindowTextW(queryEdit_, current.data(), qLen + 1);
                current.resize(static_cast<size_t>((std::max)(0, qLen)));
                const std::wstring updated = ToggleQueryToken(current, kQuickFilterChips[qi].token);
                SetQueryAndDispatch(updated);
                if (filterBar_) InvalidateRect(filterBar_, nullptr, FALSE);
            }
            return;
        }
    }
}

void SearchPanel::SetFiltersExpanded(bool expanded) {
    if (filtersExpanded_ == expanded) return;
    filtersExpanded_ = expanded;
    if (filterBar_) InvalidateRect(filterBar_, nullptr, FALSE);
    if (filtersToggle_) InvalidateRect(filtersToggle_, nullptr, FALSE);
    if (visible_) Reposition(lastSurfaceRect_);
    // ui-v3 search a11y/query-first: after a disclosure toggle (mouse or UIA
    // invoke), typing continues in the query field -- the panel's primary
    // surface -- instead of stranding focus on the toggle button.
    if (visible_ && queryEdit_ != nullptr) SetFocus(queryEdit_);
}

void SearchPanel::ToggleFiltersExpanded() {
    SetFiltersExpanded(!filtersExpanded_);
}

void SearchPanel::SetButtonHot(HWND source, bool hot) {
    bool* flag = source == filtersToggle_ ? &filtersHot_
               : source == sortDirection_ ? &directionHot_
               : source == clearHistory_ ? &clearHistoryHot_
                                         : nullptr;
    if (flag != nullptr && *flag != hot) {
        *flag = hot;
        InvalidateRect(source, nullptr, FALSE);
    }
}

// ui-v3 search: clears the query through the edit control (so selection,
// undo state, and the history combo stay consistent), cancels any pending
// debounce tick, and re-dispatches the now-empty query.
void SearchPanel::ClearQueryText() {
    if (queryEdit_ == nullptr) return;
    updatingHistory_ = true;
    SetWindowTextW(queryEdit_, L"");
    updatingHistory_ = false;
    KillTimer(owner_, kDebounceTimer);
    clearQueryHot_ = false;
    UpdateClearAffordance();
    InvalidateRect(query_, nullptr, FALSE);
    SetFocus(queryEdit_);
    Dispatch(false);
}

// ui-v3 search: row hover tracking on the native list. Presentation only —
// the ListView keeps sole ownership of selection and keyboard focus.
void SearchPanel::HandleListMouseMove(LPARAM lParam) {
    if (list_ == nullptr || results_.empty()) return;
    LVHITTESTINFO hit{};
    hit.pt = POINT{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
    const int item = ListView_HitTest(list_, &hit);
    if (item != hoveredResultRow_) {
        RECT previous{};
        if (hoveredResultRow_ >= 0 &&
            ListView_GetItemRect(list_, hoveredResultRow_, &previous, LVIR_BOUNDS)) {
            InvalidateRect(list_, &previous, FALSE);
        }
        hoveredResultRow_ = item >= 0 && static_cast<size_t>(item) < results_.size() ? item : -1;
        RECT current{};
        if (hoveredResultRow_ >= 0 &&
            ListView_GetItemRect(list_, hoveredResultRow_, &current, LVIR_BOUNDS)) {
            InvalidateRect(list_, &current, FALSE);
        }
    }
}

void SearchPanel::HandleListMouseLeave() {
    if (hoveredResultRow_ < 0) return;
    RECT previous{};
    if (list_ != nullptr && ListView_GetItemRect(list_, hoveredResultRow_, &previous, LVIR_BOUNDS)) {
        InvalidateRect(list_, &previous, FALSE);
    }
    hoveredResultRow_ = -1;
}

// ui-v3 search: DPI-aware fonts for result rows and the filter bar; recreated
// only when the system DPI scale changes.
void SearchPanel::EnsureResultFonts() {
    const float scale = ffui::UiDpiScaleForWindow(owner_);
    if (resultNameFont_ != nullptr && scale == resultFontScale_) return;
    if (resultNameFont_) DeleteObject(resultNameFont_);
    if (resultMatchFont_) DeleteObject(resultMatchFont_);
    if (resultCaptionFont_) DeleteObject(resultCaptionFont_);
    resultFontScale_ = scale;
    resultNameFont_ = CreateFontW(-Scaled(UiTypeSize(UiTypeRole::Body)), 0, 0, 0, FW_NORMAL,
                                  FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                  CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    resultMatchFont_ = CreateFontW(-Scaled(UiTypeSize(UiTypeRole::Body)), 0, 0, 0, FW_SEMIBOLD,
                                   FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                   CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    resultCaptionFont_ = CreateFontW(-Scaled(UiTypeSize(UiTypeRole::Caption)), 0, 0, 0, FW_NORMAL,
                                     FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                     CLIP_DEFAULT_PRECIS, CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
}

// ui-v3 search: two-line rows need explicit metrics; a report-mode ListView
// derives its row height from the small image list, so a one-entry image list
// at the row height sets it without touching virtualization.
void SearchPanel::EnsureRowMetrics() {
    // Two-line result rows: density row height plus a fixed second-line band
    // so Compact stays ~38 DIP and Comfortable scales with browse rows.
    const int desired = Scaled(static_cast<int>(GetUiDensity(gUiDensityProfile).rowHeight + 10.0f));
    if (resultListImages_ != nullptr && desired == resultListRowHeightPx_) return;
    ReleaseListImageList();
    if (desired <= 0) return;
    resultListImages_ = ImageList_Create((std::max)(1, Scaled(static_cast<int>(UiMetrics::kIconSize))),
                                         desired, ILC_COLOR32, 1, 1);
    if (resultListImages_ != nullptr && list_ != nullptr) {
        ListView_SetImageList(list_, resultListImages_, LVSIL_SMALL);
        resultListRowHeightPx_ = desired;
    } else {
        ReleaseListImageList();
    }
}

void SearchPanel::ReleaseListImageList() {
    if (resultListImages_ != nullptr) {
        HIMAGELIST images = resultListImages_;
        resultListImages_ = nullptr; // detach before destroy (list may still be alive)
        ImageList_Destroy(images);
    }
    resultListRowHeightPx_ = 0;
}

// ui-v3 search: cached chip model — rebuilt only when a scope/sort/direction/
// engine input changes, never per paint.
void SearchPanel::UpdateFilterSummary() {
    const int scopeSel = scope_ != nullptr ? static_cast<int>(SendMessageW(scope_, CB_GETCURSEL, 0, 0)) : -1;
    const int sortSel = sort_ != nullptr ? static_cast<int>(SendMessageW(sort_, CB_GETCURSEL, 0, 0)) : 0;
    scopeChipActive_ = scopeSel >= 0 && scopeSel != 3; // 3 = All Locations (default)
    scopeChipText_ = scopeChipActive_ ? std::wstring(L"Scope: ") + ScopeShortName(scopeSel) : std::wstring();
    sortChipActive_ = sortSel > 0 || descending_; // Relevance ascending is the default
    if (sortChipActive_) {
        sortChipText_ = std::wstring(L"Sort: ") + SortFieldName(sortSel);
        sortChipText_ += descending_ ? L" \u2193" : L" \u2191";
    } else {
        sortChipText_.clear();
    }
    if (filterBar_ != nullptr) InvalidateRect(filterBar_, nullptr, FALSE);
}

void SearchPanel::UpdateClearAffordance() {
    if (clearQuery_ == nullptr || query_ == nullptr) return;
    const bool show = visible_ && GetWindowTextLengthW(query_) > 0;
    ShowWindow(clearQuery_, show ? SW_SHOWNOACTIVATE : SW_HIDE);
}

std::wstring SearchPanel::ScopeDisplayName() const {
    if (scope_ == nullptr) return L"All Locations";
    const int selection = static_cast<int>(SendMessageW(scope_, CB_GETCURSEL, 0, 0));
    return ScopeShortName(selection);
}

void SearchPanel::OnSnapshotUpdated() {
    // Invalidate an in-flight query as well as its materialized candidates.
    // Otherwise a worker that started against the previous mapping can post a
    // result after the new generation is already visible in the browser.
    const auto token = resultGate_.Begin(sourceEpoch_);
    generation_ = token.request;
    currentGeneration_ = generation_;
    currentSourceEpoch_ = sourceEpoch_;
    candidateCacheEpoch_.fetch_add(1, std::memory_order_acq_rel);
    {
        std::lock_guard<std::mutex> lock(candidateCacheMutex_);
        candidateCache_.reset();
    }
    const bool hasPersistentCoverage = engine_ != nullptr && engine_->HasPersistentCoverage();
    if (persistentCoverage_ != hasPersistentCoverage) {
        persistentCoverage_ = hasPersistentCoverage;
        RefreshScopeLabels();
    }
    // A visible search should follow the new snapshot generation without
    // requiring the user to type another character — but generations can
    // publish every few seconds during active indexing, so re-dispatches are
    // coalesced: within the refresh interval only a pending flag is set and
    // the refresh happens on the next debounce/visibility change. Suppress
    // history writes: this is a data refresh, not a new query execution.
    {
        const auto now = std::chrono::steady_clock::now();
        const auto sinceLast = static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::milliseconds>(now - lastSnapshotRefresh_).count());
        const auto decision = ffui::DecideSearchSnapshotRefresh(
            visible_, query_ != nullptr && GetWindowTextLengthW(query_) > 0, sinceLast);
        if (decision.action == ffui::SearchSnapshotRefreshAction::DispatchNow) {
            Dispatch(false);
        } else if (decision.action == ffui::SearchSnapshotRefreshAction::Defer) {
            // Arm a timer to service the coalesced refresh. Without it the
            // pending flag is only consumed by ShowAndFocus, so a generation
            // published within the interval left a visible panel showing
            // stale results until the user retyped or reopened the panel.
            snapshotRefreshPending_ = true;
            SetTimer(owner_, kSnapshotRefreshTimer, decision.deferMs, nullptr);
        }
    }
}

void SearchPanel::RefreshScopeLabels() {
    if (scope_ == nullptr) return;
    const int selected = static_cast<int>(SendMessageW(scope_, CB_GETCURSEL, 0, 0));
    SendMessageW(scope_, CB_RESETCONTENT, 0, 0);
    if (persistentCoverage_) {
        for (const wchar_t* text : {L"Current Folder — Available Data",
                                    L"Current Folder + Indexed Subfolders",
                                    L"Current Drive — Indexed Coverage",
                                    L"All Indexed Locations"})
            SendMessageW(scope_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text));
    } else {
        for (const wchar_t* text : {L"Current Folder", L"Current Folder + Browsed Subfolders",
                                    L"Current Drive — Browsed Folders Only", L"All Browsed Locations"})
            SendMessageW(scope_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text));
    }
    const int count = static_cast<int>(SendMessageW(scope_, CB_GETCOUNT, 0, 0));
    const int next = selected >= 0 && selected < count ? selected : 3;
    SendMessageW(scope_, CB_SETCURSEL, next, 0);
    InvalidateRect(scope_, nullptr, TRUE);
    UpdateFilterSummary(); // ui-v3 search: chip labels follow the relabelled scope set
}

void SearchPanel::PopulateCandidates(std::vector<ffsearch::Candidate>& candidates) {
    {
        std::lock_guard<std::mutex> lock(candidateCacheMutex_);
        if (candidateCache_) {
            candidates = *candidateCache_;
            return;
        }
    }

    const uint64_t cacheEpoch = candidateCacheEpoch_.load(std::memory_order_acquire);
    std::vector<ffsearch::Candidate> built;
    const auto snapshot = engine_->ReadSnapshot();
    if (!snapshot) return;
    std::unordered_map<std::wstring, uint64_t> directoryIds;
    uint64_t nextId = 1;
    for (const auto& [path, directory] : *snapshot) {
        if (directory.status == ffprotocol::DirectoryEnumerationStatus::Success)
            directoryIds.emplace(path, directory.directoryIdLow != 0 ? directory.directoryIdLow : nextId++);
    }
    std::unordered_map<std::wstring, size_t> directoryIndexes;
    for (const auto& [path, id] : directoryIds) {
        const std::wstring parent = ffsearch::ParentPath(path);
        const auto parentId = directoryIds.find(parent);
        const auto& directory = snapshot->at(path);
            built.push_back({ffsearch::LeafName(path), parent, 0, 0, true, 0,
                              directory.volumeRowId != 0 ? directory.volumeRowId : ffsearch::VolumeId(path), id,
                              directory.parentIdLow != 0 ? directory.parentIdLow : (parentId == directoryIds.end() ? id : parentId->second),
                              directory.volumeRowId != 0});
        directoryIndexes.emplace(path, built.size() - 1);
    }
    for (const auto& [path, directory] : *snapshot) {
        if (directory.status != ffprotocol::DirectoryEnumerationStatus::Success) continue;
        const uint64_t parentId = directoryIds.contains(path) ? directoryIds.at(path) : 0;
        for (const auto& entry : directory.entries) {
            const std::wstring fullPath = JoinPath(path, entry.name);
            if (entry.isDirectory && directoryIndexes.contains(fullPath)) {
                auto& candidate = built[directoryIndexes.at(fullPath)];
                candidate.sizeBytes = entry.sizeBytes;
                candidate.createdTime = entry.creationTime;
                candidate.modifiedTime = entry.lastModifiedTime;
                // indexed-search-allocated-size D4: propagate the snapshot entry's
                // explicit allocated-state verbatim; degraded enumeration never sets
                // it, so this stays unknown rather than cloning logical size.
                candidate.allocatedSizeBytes = entry.allocatedSizeBytes;
                candidate.allocatedSizeKnown = entry.allocatedSizeKnown;
                continue;
            }
            const uint64_t id = entry.isDirectory && directoryIds.contains(fullPath) ? directoryIds.at(fullPath) : nextId++;
            built.push_back({entry.name, path, entry.sizeBytes, entry.lastModifiedTime, entry.isDirectory,
                                  entry.creationTime, entry.volumeRowId != 0 ? entry.volumeRowId : ffsearch::VolumeId(path),
                                  entry.fileIdLow != 0 ? entry.fileIdLow : id,
                                  entry.parentIdLow != 0 ? entry.parentIdLow : parentId,
                                  directory.volumeRowId != 0 || entry.volumeRowId != 0,
                                  // indexed-search-allocated-size D4: verbatim propagation of the
                                  // snapshot entry's allocated state (unknown in degraded mode).
                                  entry.allocatedSizeBytes, entry.allocatedSizeKnown});
        }
    }

    std::shared_ptr<const std::vector<ffsearch::Candidate>> cache;
    {
        std::lock_guard<std::mutex> lock(candidateCacheMutex_);
        if (candidateCacheEpoch_.load(std::memory_order_acquire) == cacheEpoch) {
            candidateCache_ = std::make_shared<const std::vector<ffsearch::Candidate>>(std::move(built));
            cache = candidateCache_;
        } else if (candidateCache_) {
            cache = candidateCache_;
        }
    }
    if (cache) {
        candidates = *cache;
    } else {
        // A generation changed while this search was being materialized. Keep
        // the current query useful, but do not retain that stale projection.
        candidates = std::move(built);
    }
}

void SearchPanel::SetEngineActive(bool active) {
    const bool lostBroadScope = engineActive_ && !active && SendMessageW(scope_, CB_GETCURSEL, 0, 0) >= 2;
    engineActive_ = active;
    UpdateFilterSummary(); // ui-v3 search: the degraded chip tracks engine state
    if (visible_) UpdateScopeAvailability(lostBroadScope);
}

void SearchPanel::OnEngineConnectionState(EngineConnectionState state) {
    // active-path-runtime-resilience 4.2: every connection lifecycle event
    // creates a new source identity.  Numeric query generations alone are not
    // enough to distinguish a late callback from an engine instance that has
    // since been replaced.
    ++sourceEpoch_;
    if (sourceEpoch_ == 0) sourceEpoch_ = 1;
    InvalidateInFlightWork();

    if (query_ == nullptr || GetWindowTextLengthW(query_) == 0) return;
    if (!visible_) {
        snapshotRefreshPending_ = true;
        return;
    }

    if (state == EngineConnectionState::Connected) {
        Dispatch(false);
    } else {
        // Keep the existing degraded snapshot path usable while a reconnect
        // is in progress or unavailable; the result remains tagged to this
        // new source epoch and cannot be replaced by the old engine.
        Dispatch(false, true);
    }
}

void SearchPanel::UpdateScopeAvailability(bool showFallbackNotice) {
    // Every advertised scope is backed by the in-process snapshot, including
    // degraded mode. Broad scopes mean "browsed locations" rather than a
    // privileged whole-volume index, so disconnecting the service must not
    // silently rewrite the user's selected scope.
    if (SendMessageW(scope_, CB_GETCURSEL, 0, 0) < 0) {
        SendMessageW(scope_, CB_SETCURSEL, 3, 0);
    }
    if (showFallbackNotice && !engineActive_) {
        UpdateStatus(L"Index service disconnected; searching the browsed snapshot.");
    }
    InvalidateRect(scope_, nullptr, TRUE);
}

void SearchPanel::UpdateStatus(const std::wstring& text, StatusKind kind) {
    statusKind_ = kind;
    // ui-v3 search: the live status line lives in the filter bar now; a
    // searching state also arms the bounded progress-cue timer, which is
    // killed on every terminal state so no idle animation ever runs.
    statusText_ = text;
    if (kind == StatusKind::Searching) {
        progressPhase_ = 0.0f;
        if (owner_ && ffui::SystemAnimationsEnabled()) {
            SetTimer(owner_, kProgressTimer, kProgressTimerMilliseconds, nullptr);
        }
    } else {
        KillTimer(owner_, kProgressTimer);
    }
    if (filterBar_) InvalidateRect(filterBar_, nullptr, TRUE);
}

std::filesystem::path SearchPanel::HistoryPath() {
    std::vector<wchar_t> localAppData(32768);
    const DWORD length = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData.data(), static_cast<DWORD>(localAppData.size()));
    if (length == 0 || length >= localAppData.size()) return {};
    return std::filesystem::path(localAppData.data()) / L"FastFiles" / L"search-history.txt";
}

void SearchPanel::LoadHistory() {
    historyStore_.Load(HistoryPath());
    history_ = historyStore_.Queries();
    for (const auto& query : history_) SendMessageW(query_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(query.c_str()));
}

void SearchPanel::SaveHistory() const {
    historyStore_.Save(HistoryPath());
}

void SearchPanel::RecordHistory(const std::wstring& query) {
    if (!retainHistory_ || query.empty()) return;
    // In-memory record only; the disk flush is coalesced onto a timer so the
    // UI thread never performs a WRITE_THROUGH file write per recorded query.
    historyStore_.RecordQuery(query);
    historyDirty_ = true;
    history_ = historyStore_.Queries();
    updatingHistory_ = true;
    SendMessageW(query_, CB_RESETCONTENT, 0, 0);
    for (const auto& item : history_) SendMessageW(query_, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(item.c_str()));
    SetWindowTextW(query_, query.c_str());
    updatingHistory_ = false;
    SetTimer(owner_, kHistorySaveTimer, kHistorySaveCoalesceMilliseconds, nullptr);
    // quick-access-home 5.6: the recorded query changed the Recent searches set.
    if (historyChanged_) historyChanged_();
}

void SearchPanel::ClearHistory() {
    history_.clear();
    SendMessageW(query_, CB_RESETCONTENT, 0, 0);
    historyStore_.Clear(HistoryPath());
    UpdateStatus(L"Search history cleared.");
    // quick-access-home 5.6: the Recent searches set is now empty.
    if (historyChanged_) historyChanged_();
}

std::vector<std::wstring> SearchPanel::RecentQueries(size_t maxCount) const {
    const auto& queries = historyStore_.Queries();
    if (queries.size() <= maxCount) return queries;
    return {queries.begin(), queries.begin() + static_cast<std::ptrdiff_t>(maxCount)};
}

void SearchPanel::SetQueryAndDispatch(const std::wstring& query) {
    // Same guard as RecordHistory: the programmatic set raises CBN_EDITCHANGE,
    // which would otherwise arm the debounce timer and run the query twice.
    updatingHistory_ = true;
    SetWindowTextW(query_, query.c_str());
    updatingHistory_ = false;
    Dispatch(true);
}

void SearchPanel::SetHistoryChangedCallback(std::function<void()> cb) {
    historyChanged_ = std::move(cb);
}

void SearchPanel::SetDragOutCallback(std::function<void(const std::vector<std::wstring>& paths, DWORD keyState)> cb) {
    dragOut_ = std::move(cb);
}

// ---------------------------------------------------------------------------
// semantic-uia-core-surfaces 4.x: UiaSurface implementation for the search
// result list. Queries project the real result model and native list state;
// actions route into the exact native list / navigation logic user input
// uses (design D15).
// ---------------------------------------------------------------------------

std::vector<SelectionItem> SearchPanel::ActiveSelectionItems() const {
    if (!visible_ || list_ == nullptr) return {};
    std::vector<SelectionItem> selection;
    int index = -1;
    while ((index = ListView_GetNextItem(list_, index, LVNI_SELECTED)) >= 0) {
        if (static_cast<size_t>(index) >= results_.size()) return {};
        const auto& candidate = results_[static_cast<size_t>(index)].candidate;
        if (candidate.folder.empty() || candidate.name.empty()) return {};
        selection.push_back({(std::filesystem::path(candidate.folder) / candidate.name).wstring(),
                             candidate.isDirectory});
    }
    return selection;
}

bool SearchPanel::ActiveSelectionRect(RECT& screenRect) const {
    if (!visible_ || list_ == nullptr) return false;
    const int index = ListView_GetNextItem(list_, -1, LVNI_SELECTED);
    if (index < 0) return false;
    return UiaSearchResultRect(static_cast<size_t>(index), screenRect);
}

void SearchPanel::ActivateSelection() {
    if (!visible_ || list_ == nullptr) return;
    const int index = ListView_GetNextItem(list_, -1, LVNI_SELECTED);
    if (index >= 0) ActivateResultItem(static_cast<size_t>(index));
}

// original-vision-journey-recovery: provider calls can arrive between two
// result generations. Queries and identity-bound actions resolve on the
// list-owning UI thread; an ordinal is never re-stamped as a new target.
SearchPanel::UiaListQuery SearchPanel::QueryUiaList(size_t index, uint64_t expectedIdentity) const {
    UiaListQuery query;
    query.index = index;
    query.expectedIdentity = expectedIdentity;
    if (uiaClosing_ || list_ == nullptr || !IsWindow(list_)) return query;
    if (SearchActivationNeedsUiThreadMarshal(GetCurrentThreadId(), GetWindowThreadProcessId(list_, nullptr))) {
        SendMessageW(list_, kSearchUiaQuery, 0, reinterpret_cast<LPARAM>(&query));
    } else {
        ReadUiaList(query);
    }
    return query;
}

void SearchPanel::ReadUiaList(UiaListQuery& query) const {
    if (uiaClosing_ || !visible_ || list_ == nullptr) return;
    query.count = results_.size();
    query.focused = GetFocus() == list_;
    if (query.index >= results_.size()) return;
    const auto& candidate = results_[query.index].candidate;
    auto& info = query.info;
    info.name = candidate.name;
    info.folder = candidate.folder;
    info.displayFolder = ffui::NormalizeDisplayPath(candidate.folder);
    info.sizeBytes = candidate.sizeBytes;
    info.modifiedTime = candidate.modifiedTime;
    info.isDirectory = candidate.isDirectory;
    info.volumeId = candidate.volumeId;
    info.id = candidate.id;
    info.allocatedSizeBytes = candidate.allocatedSizeBytes;
    info.allocatedSizeKnown = candidate.allocatedSizeKnown;
    info.fullPath = (std::filesystem::path(candidate.folder) / candidate.name).wstring();
    if (query.expectedIdentity != 0 && SemanticListItemIdentity(info) != query.expectedIdentity) return;
    query.valid = true;
    const int state = ListView_GetItemState(list_, static_cast<int>(query.index), LVIS_SELECTED | LVIS_FOCUSED);
    info.selected = (state & LVIS_SELECTED) != 0;
    info.focused = (state & LVIS_FOCUSED) != 0;
    if (!ListView_GetItemRect(list_, static_cast<int>(query.index), &query.rect, LVIR_BOUNDS)) return;
    MapWindowPoints(list_, nullptr, reinterpret_cast<POINT*>(&query.rect), 2);
    query.hasRect = true;
    RECT clip{};
    GetClientRect(list_, &clip);
    MapWindowPoints(list_, nullptr, reinterpret_cast<POINT*>(&clip), 2);
    const HWND header = ListView_GetHeader(list_);
    RECT headerRect{};
    if (header != nullptr && IsWindowVisible(header) && GetWindowRect(header, &headerRect)) {
        clip.top = (std::max)(clip.top, headerRect.bottom);
    }
    RECT intersection{};
    query.offscreen = IntersectRect(&intersection, &query.rect, &clip) == FALSE;
}

bool SearchPanel::HandleUiaListMessage(UINT message, LPARAM payload, LRESULT& result) {
    if (message == kSearchUiaQuery) {
        if (auto* query = reinterpret_cast<UiaListQuery*>(payload)) ReadUiaList(*query);
        result = 0;
        return true;
    }
    if (message == kSearchUiaAction) {
        const auto* action = reinterpret_cast<const UiaListAction*>(payload);
        result = action != nullptr && ApplyUiaListAction(*action) ? 1 : 0;
        return true;
    }
    if (message == kSearchUiaActivate) {
        std::unique_ptr<UiaListAction> action(reinterpret_cast<UiaListAction*>(payload));
        if (action) ApplyUiaListAction(*action);
        result = 0;
        return true;
    }
    if (message == WM_NCDESTROY) ReleaseUiaProvider();
    return false;
}

bool SearchPanel::ApplyUiaListAction(const UiaListAction& action) {
    if (uiaClosing_ || !visible_ || list_ == nullptr) return false;
    if (action.action == 5) {
        SetFocus(list_);
        return GetFocus() == list_;
    }
    UiaListQuery query;
    query.index = action.index;
    query.expectedIdentity = action.expectedIdentity;
    ReadUiaList(query);
    if (!query.valid || action.expectedIdentity == 0) return false;
    const int index = static_cast<int>(action.index);
    switch (action.action) {
    case 0: ListView_SetItemState(list_, index, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED); break;
    case 1: ListView_SetItemState(list_, index, 0, LVIS_SELECTED); break;
    case 2:
        ListView_SetItemState(list_, index, LVIS_SELECTED | LVIS_FOCUSED, LVIS_SELECTED | LVIS_FOCUSED);
        SetFocus(list_);
        break;
    case 3: ListView_EnsureVisible(list_, index, FALSE); break;
    case 4: ActivateResultItem(action.index); break;
    default: return false;
    }
    return true;
}

bool SearchPanel::UiaListDispatchAction(size_t index, uint64_t expectedIdentity, unsigned action) {
    if (uiaClosing_ || list_ == nullptr || !IsWindow(list_) || expectedIdentity == 0 || action > 4) return false;
    UiaListAction request{index, expectedIdentity, action};
    if (action == 4 && SearchActivationNeedsUiThreadMarshal(GetCurrentThreadId(), GetWindowThreadProcessId(list_, nullptr))) {
        auto payload = std::make_unique<UiaListAction>(request);
        std::lock_guard<std::mutex> lock(uiaPostMutex_);
        if (uiaClosing_) return false;
        if (!PostMessageW(list_, kSearchUiaActivate, 0, reinterpret_cast<LPARAM>(payload.get()))) return false;
        payload.release();
        return true;
    }
    return SendMessageW(list_, kSearchUiaAction, 0, reinterpret_cast<LPARAM>(&request)) != 0;
}

size_t SearchPanel::UiaSearchResultCount() const { return QueryUiaList().count; }
UiaSearchResultInfo SearchPanel::UiaSearchResultInfoOf(size_t index) const { return QueryUiaList(index).info; }
bool SearchPanel::UiaSearchResultRect(size_t index, RECT& rect) const {
    const auto query = QueryUiaList(index);
    rect = query.rect;
    return query.valid && query.hasRect;
}
bool SearchPanel::UiaSearchResultOffscreen(size_t index) const { return QueryUiaList(index).offscreen; }
bool SearchPanel::UiaListResultRect(size_t index, uint64_t identity, RECT& rect) const {
    const auto query = QueryUiaList(index, identity);
    rect = query.rect;
    return query.valid && query.hasRect;
}
bool SearchPanel::UiaListResultOffscreen(size_t index, uint64_t identity) const {
    const auto query = QueryUiaList(index, identity);
    return !query.valid || query.offscreen;
}
bool SearchPanel::UiaSearchVisible() const { return !uiaClosing_ && list_ != nullptr && IsWindowVisible(list_) != FALSE; }
bool SearchPanel::UiaSearchHasKeyboardFocus() const { return QueryUiaList().focused; }
HWND SearchPanel::UiaSearchHwnd() const { return list_; }
void SearchPanel::UiaListSetFocus() {
    const UiaListAction request{0, 0, 5};
    if (list_ != nullptr && IsWindow(list_)) SendMessageW(list_, kSearchUiaAction, 0, reinterpret_cast<LPARAM>(&request));
}
void SearchPanel::UiaSearchSelectItem(size_t index) {
    UiaListDispatchAction(index, SemanticListItemIdentity(QueryUiaList(index).info), 0);
}
void SearchPanel::UiaSearchAddToSelection(size_t index) { UiaSearchSelectItem(index); }
void SearchPanel::UiaSearchRemoveFromSelection(size_t index) {
    UiaListDispatchAction(index, SemanticListItemIdentity(QueryUiaList(index).info), 1);
}
void SearchPanel::UiaSearchSetFocusItem(size_t index) {
    UiaListDispatchAction(index, SemanticListItemIdentity(QueryUiaList(index).info), 2);
}
void SearchPanel::UiaSearchActivateItem(size_t index) {
    UiaListDispatchAction(index, SemanticListItemIdentity(QueryUiaList(index).info), 4);
}
void SearchPanel::ActivateResultItem(size_t index) {
    if (index >= results_.size()) return;
    // The exact search-to-navigation path used by NM_DBLCLK / LVN_ITEMACTIVATE.
    const auto candidate = results_[index].candidate;
    const auto found = std::find_if(candidates_.begin(), candidates_.end(), [&](const ffsearch::Candidate& entry) {
        return entry.volumeId == candidate.volumeId && entry.id == candidate.id;
    });
    const auto reconstruction = found == candidates_.end()
        ? ffsearch::PathReconstruction{}
        : ffsearch::ReconstructPath(candidates_, static_cast<size_t>(found - candidates_.begin()));
    Hide();
    navigate_(candidate, reconstruction);
}

void SearchPanel::UiaSearchScrollIntoView(size_t index) {
    UiaListDispatchAction(index, SemanticListItemIdentity(QueryUiaList(index).info), 3);
}

void SearchPanel::SetUiaEventSink(UiaEventSink sink, void* context) {
    uiaEvents_.Set(sink, context);
}

Microsoft::WRL::ComPtr<IRawElementProviderFragmentRoot> SearchPanel::UiaRootProvider(HWND listHwnd) {
    if (uiaClosing_) return nullptr;
    if (uiaProvider_ == nullptr) {
        if (!uiaState_) {
            uiaState_ = std::make_shared<UiaOwnerState>();
        }
        auto provider = Microsoft::WRL::ComPtr<SearchUiaProvider>(new SearchUiaProvider(uiaState_, this, listHwnd));
        uiaProvider_ = provider;
        uiaEvents_.Set(&SearchUiaProvider::SinkThunk, provider.Get());
    }
    return uiaProvider_;
}

void SearchPanel::ReleaseUiaProvider() {
    // PeekMessage may dispatch queued sent queries. Make those fail closed
    // before pumping, and serialize the closing transition against a
    // worker's final activation post so no owned token arrives after drain.
    {
        std::lock_guard<std::mutex> lock(uiaPostMutex_);
        uiaClosing_ = true;
        uiaEvents_.Clear();
        if (uiaState_) uiaState_->alive = false;
    }
    if (list_ != nullptr) {
        DrainOwnedMessages(list_, kSearchUiaActivate, [](const MSG& pending) {
            delete reinterpret_cast<UiaListAction*>(pending.lParam);
        });
    }
    if (uiaProvider_ != nullptr) {
        Microsoft::WRL::ComPtr<IRawElementProviderSimple> simple;
        if (SUCCEEDED(uiaProvider_.As(&simple)) && simple != nullptr) {
            UiaDisconnectProvider(simple.Get());
        }
    }
    for (auto& entry : buttonUiaProviders_) {
        if (entry.second != nullptr) {
            UiaDisconnectProvider(entry.second.Get());
        }
    }
    buttonUiaProviders_.clear();
    uiaState_.reset();
    uiaProvider_.Reset();
}

void SearchPanel::NotifyUia(const UiaEventNotification& notification) {
    uiaEvents_.Notify(notification);
}

// completion-integrity-hardening-and-release-certification 4.5.2: Filters
// uses SearchButtonUiaProvider so ExpandCollapse is idempotent (Expand never
// toggles a successful expansion back to collapsed) and AutomationId is
// Search.Filters rather than an empty overlay property.
Microsoft::WRL::ComPtr<IRawElementProviderSimple> SearchPanel::UiaButtonFixupProvider(HWND button) {
    if (uiaClosing_.load(std::memory_order_acquire)) return nullptr;
    for (const auto& entry : buttonUiaProviders_) {
        if (entry.first == button) {
            return entry.second;
        }
    }
    if (!uiaState_) uiaState_ = std::make_shared<UiaOwnerState>();
    const SearchButtonKind kind = button == filtersToggle_ ? SearchButtonKind::FiltersDisclosure
                                                           : SearchButtonKind::InvokeOnly;
    std::function<bool()> expandedReader;
    if (kind == SearchButtonKind::FiltersDisclosure) {
        expandedReader = [this]() { return filtersExpanded_; };
    }
    Microsoft::WRL::ComPtr<IRawElementProviderSimple> provider(
        new SearchButtonUiaProvider(uiaState_, button, kind, std::move(expandedReader)));
    buttonUiaProviders_.emplace_back(button, provider);
    return provider;
}

// ui-v3 search a11y hardening: explicit Tab traversal. Maps the focused HWND
// onto the headless ffui::SearchTabOrder seam and applies the neighbor. No-op
// when the panel is hidden; expanded-row targets can only be produced while
// the disclosure is open (the seam clamps stale targets after collapse).
void SearchPanel::CycleSearchFocus(HWND from, bool forward) {
    if (!visible_) return;
    const ffui::SearchFocusTarget current = [&]() {
        if (from == queryEdit_ || from == query_) return ffui::SearchFocusTarget::QueryEdit;
        if (from == filtersToggle_) return ffui::SearchFocusTarget::FiltersToggle;
        if (from == scope_) return ffui::SearchFocusTarget::ScopeCombo;
        if (from == sort_) return ffui::SearchFocusTarget::SortCombo;
        if (from == sortDirection_) return ffui::SearchFocusTarget::SortDirection;
        if (from == clearHistory_) return ffui::SearchFocusTarget::ClearHistory;
        if (from == list_) return ffui::SearchFocusTarget::ResultList;
        return ffui::SearchFocusTarget::None;
    }();
    const ffui::SearchFocusTarget next = forward ? ffui::NextSearchFocusTarget(current, filtersExpanded_)
                                                 : ffui::PreviousSearchFocusTarget(current, filtersExpanded_);
    switch (next) {
        case ffui::SearchFocusTarget::QueryEdit:
            if (queryEdit_ != nullptr) SetFocus(queryEdit_);
            break;
        case ffui::SearchFocusTarget::FiltersToggle:
            if (filtersToggle_ != nullptr) SetFocus(filtersToggle_);
            break;
        case ffui::SearchFocusTarget::ScopeCombo:
            if (scope_ != nullptr) SetFocus(scope_);
            break;
        case ffui::SearchFocusTarget::SortCombo:
            if (sort_ != nullptr) SetFocus(sort_);
            break;
        case ffui::SearchFocusTarget::SortDirection:
            if (sortDirection_ != nullptr) SetFocus(sortDirection_);
            break;
        case ffui::SearchFocusTarget::ClearHistory:
            if (clearHistory_ != nullptr) SetFocus(clearHistory_);
            break;
        case ffui::SearchFocusTarget::ResultList:
            if (list_ != nullptr) SetFocus(list_);
            break;
        case ffui::SearchFocusTarget::None:
            break;
    }
}

} // namespace ffui
