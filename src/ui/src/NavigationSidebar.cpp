#include "NavigationSidebar.h"
#include "UiComponents.h"
#include "UiaHostQuery.h"
#include "UiaRuntimeIds.h"
#include "QuickActions.h"
#include "ffui/DisplayPath.h"
#include "ffui/SidebarDestinations.h"

#include <algorithm>
#include <commctrl.h>
#include <cwchar>
#include <cwctype>
#include <iomanip>
#include <sstream>
#include <windowsx.h>
#include <wrl/client.h>

namespace ffui {
namespace {
constexpr wchar_t kWindowClass[] = L"FastFilesNavigationSidebar";
constexpr int kExpandedWidth = 220;  // DIP
constexpr int kCollapsedWidth = 32;  // DIP
constexpr UINT kBookmarkRename = 1;
constexpr UINT kBookmarkRemove = 2;
constexpr UINT kBookmarkMoveUp = 3;
constexpr UINT kBookmarkMoveDown = 4;
// ui-v3 sidebar: recovery command for an unavailable known-folder row.
constexpr UINT kKnownFolderRetry = 5;
constexpr UINT kSidebarOpenNewTab = 6;
constexpr UINT kSidebarCopyPath = 7;
constexpr UINT kSidebarOpenTerminal = 8;
constexpr UINT kSidebarAnalyzeStorage = 9;
// ui-v3 sidebar: collapsed-rail tooltip ids live outside the row-id space.
constexpr UINT_PTR kToolRailHome = 0x10000;
constexpr UINT_PTR kToolRailSearch = 0x10002;
constexpr UINT_PTR kToolRailStorage = 0x10003;
constexpr UINT_PTR kToolRailExpand = 0x10001;
// ui-v3 sidebar: Segoe MDL2 Assets glyphs -- semantic per-destination icons.
constexpr wchar_t kGlyphHome = L'\uE80F';
constexpr wchar_t kGlyphFolder = L'\uE8B7';
constexpr wchar_t kGlyphSearch = L'\uE721';
constexpr wchar_t kGlyphStorage = L'\uE9D2';
constexpr wchar_t kGlyphDriveFixed = L'\uEDA2';
constexpr wchar_t kGlyphDriveRemovable = L'\uE88E';
constexpr wchar_t kGlyphDriveNetwork = L'\uE8CE';
constexpr wchar_t kGlyphDriveOptical = L'\uE958';
constexpr wchar_t kGlyphDesktop = L'\uE8FC';
constexpr wchar_t kGlyphDocuments = L'\uE8A5';
constexpr wchar_t kGlyphDownloads = L'\uE896';
constexpr wchar_t kGlyphPictures = L'\uEB9F';
constexpr wchar_t kGlyphVideos = L'\uE714';
constexpr wchar_t kGlyphMusic = L'\uE8D6';
constexpr wchar_t kGlyphBookmark = L'\uE728';

wchar_t SemanticSidebarGlyph(const std::wstring& label, int section, UINT driveType) {
    if (section == 0) {
        if (driveType == DRIVE_REMOVABLE) return kGlyphDriveRemovable;
        if (driveType == DRIVE_REMOTE) return kGlyphDriveNetwork;
        if (driveType == DRIVE_CDROM) return kGlyphDriveOptical;
        return kGlyphDriveFixed;
    }
    if (section == 2) return kGlyphBookmark;
    if (_wcsicmp(label.c_str(), L"Desktop") == 0) return kGlyphDesktop;
    if (_wcsicmp(label.c_str(), L"Documents") == 0) return kGlyphDocuments;
    if (_wcsicmp(label.c_str(), L"Downloads") == 0) return kGlyphDownloads;
    if (_wcsicmp(label.c_str(), L"Pictures") == 0) return kGlyphPictures;
    if (_wcsicmp(label.c_str(), L"Videos") == 0) return kGlyphVideos;
    if (_wcsicmp(label.c_str(), L"Music") == 0) return kGlyphMusic;
    return kGlyphFolder;
}

// Scale a DIP metric to physical pixels for Win32 control layout. Exact
// int/float overloads so theme-token floats and literal ints never convert
// implicitly at /W4.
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

// ui-v3 sidebar: GDI mirror of ffui::ResolveUiRowPalette so every nav entry
// shares one rest/hover/pressed/focused/selected/disabled grammar. High
// Contrast falls back to system colors; translucent overlays composite over
// the sidebar background.
struct NavPaint {
    COLORREF fill = 0;
    bool hasFill = false;
    COLORREF text = 0;
    COLORREF ring = 0;
    bool hasRing = false;
};

NavPaint ResolveNavPaint(const UiTheme& theme, UiVisualState state, bool highContrast, COLORREF background) {
    // ui-overhaul phase 11: the sidebar shares the one semantic state resolver
    // with browse/search; this adapter only composites translucent token fills
    // over the sidebar background for GDI and converts to COLORREF.
    const UiStatePalette shared = ResolveUiStatePalette(theme, state, highContrast);
    NavPaint paint{};
    paint.text = ToColorRef(shared.text);
    if (shared.hasFill) {
        paint.fill = highContrast ? ToColorRef(shared.fill) : CompositeOver(shared.fill, background);
        paint.hasFill = true;
    }
    if (shared.hasRing) {
        paint.ring = ToColorRef(shared.ring);
        paint.hasRing = true;
    }
    return paint;
}

void DrawNavText(HDC dc, const std::wstring& text, RECT rect, HFONT font, COLORREF color) {
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, color);
    HFONT previous = font != nullptr ? static_cast<HFONT>(SelectObject(dc, font)) : nullptr;
    DrawTextW(dc, text.c_str(), -1, &rect, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
    if (previous != nullptr) SelectObject(dc, previous);
}

// Quiet disclosure chevron drawn with lines so it never depends on glyph-font
// availability. expanded=false yields the right-pointing variant.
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

// ui-v3 sidebar: non-color "unavailable" cue -- a slashed circle in the icon
// slot, paired with disabled text so meaning never rides on color alone.
void DrawFolderFallback(HDC dc, const RECT& slot, COLORREF color) {
    const int pad = Scaled(UiMetrics::kSpaceXs);
    const RECT body{slot.left + pad, slot.top + pad + Scaled(3), slot.right - pad, slot.bottom - pad};
    if (body.right <= body.left || body.bottom <= body.top) return;
    UiGdiRoundedRect(dc, body, color, Scaled(2));
}

void DrawUnavailableBadge(HDC dc, const RECT& slot, COLORREF color) {
    const int cx = (slot.left + slot.right) / 2;
    const int cy = (slot.top + slot.bottom) / 2;
    const int radius = (std::max)(3, static_cast<int>((std::min)(slot.right - slot.left,
                                                                 slot.bottom - slot.top)) / 2 -
                                       Scaled(UiMetrics::kSpaceXxs));
    HPEN pen = CreatePen(PS_SOLID, 1, color);
    if (pen == nullptr) return;
    HBRUSH oldBrush = static_cast<HBRUSH>(SelectObject(dc, GetStockObject(NULL_BRUSH)));
    HPEN oldPen = static_cast<HPEN>(SelectObject(dc, pen));
    Ellipse(dc, cx - radius, cy - radius, cx + radius, cy + radius);
    const int diagonal = radius * 7 / 10;
    MoveToEx(dc, cx - diagonal, cy - diagonal, nullptr);
    LineTo(dc, cx + diagonal, cy + diagonal);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(pen);
}

// Inset keyboard-focus outline, independent of hover/selection (the GDI twin
// of ffui::DrawUiFocusIndicator).
void DrawFocusRing(HDC dc, const RECT& rect, int radius, COLORREF color) {
    const int inset = Scaled(UiMetrics::kSpaceXxs) + 1;
    const RECT ring{rect.left + inset, rect.top + inset, rect.right - inset, rect.bottom - inset};
    const int width = ring.right - ring.left;
    const int height = ring.bottom - ring.top;
    if (width <= 0 || height <= 0) return;
    radius = std::clamp(radius, 0, std::min(width, height) / 2);
    HPEN pen = CreatePen(PS_SOLID, (std::max)(1, Scaled(2)), color);
    if (pen == nullptr) return;
    HBRUSH oldBrush = static_cast<HBRUSH>(SelectObject(dc, GetStockObject(NULL_BRUSH)));
    HPEN oldPen = static_cast<HPEN>(SelectObject(dc, pen));
    RoundRect(dc, ring.left, ring.top, ring.right + 1, ring.bottom + 1, radius * 2, radius * 2);
    SelectObject(dc, oldBrush);
    SelectObject(dc, oldPen);
    DeleteObject(pen);
}

// ui-v3 sidebar: collapsed-rail hit/paint geometry. Buttons meet the
// kTargetMinSize pointer-target floor.
struct RailLayout {
    RECT home{};
    RECT search{};
    RECT storage{};
    RECT expand{};
};

RailLayout ComputeRailLayout(const RECT& client, float dpiScale) {
    const auto scalePx = [dpiScale](float dip) { return static_cast<int>(dip * dpiScale + 0.5f); };
    const int side = scalePx(UiMetrics::kTargetMinSize);
    const int gap = scalePx(UiMetrics::kSpaceXs);
    const int x = (std::max)(0, static_cast<int>(((client.right - client.left) - side) / 2));
    int y = scalePx(UiMetrics::kSpaceS);
    RailLayout rail;
    rail.home = RECT{x, y, x + side, y + side};
    y += side + gap;
    rail.search = RECT{x, y, x + side, y + side};
    y += side + gap;
    rail.storage = RECT{x, y, x + side, y + side};
    y += side + gap;
    rail.expand = RECT{x, y, x + side, y + side};
    return rail;
}

constexpr int kSidebarItemKindHome = 1;
constexpr int kSidebarItemKindSearch = 2;
constexpr int kSidebarItemKindStorage = 3;
constexpr int kSidebarItemKindDrive = 4;
constexpr int kSidebarItemKindKnownFolder = 5;
constexpr int kSidebarItemKindBookmark = 6;

SAFEARRAY* MakeSidebarRuntimeId(const std::vector<int>& values) {
    if (values.empty()) return nullptr;
    SAFEARRAYBOUND bound{static_cast<ULONG>(values.size() + 1), 0};
    SAFEARRAY* array = SafeArrayCreate(VT_I4, 1, &bound);
    if (array == nullptr) return nullptr;
    LONG idx = 0;
    int appendMarker = UiaAppendRuntimeId;
    (void)SafeArrayPutElement(array, &idx, &appendMarker);
    for (size_t i = 0; i < values.size(); ++i) {
        idx = static_cast<LONG>(i + 1);
        int val = values[i];
        (void)SafeArrayPutElement(array, &idx, &val);
    }
    return array;
}

SAFEARRAY* MakeSidebarUnknownArray(const std::vector<IRawElementProviderSimple*>& items) {
    SAFEARRAYBOUND bound{static_cast<ULONG>(items.size()), 0};
    SAFEARRAY* array = SafeArrayCreate(VT_UNKNOWN, 1, &bound);
    if (array == nullptr) return nullptr;
    // SafeArrayPutElement on a VT_UNKNOWN SAFEARRAY calls AddRef() internally;
    // do not AddRef manually or every GetSelection() call leaks a COM reference.
    for (LONG i = 0; i < static_cast<LONG>(items.size()); ++i) {
        if (items[static_cast<size_t>(i)] != nullptr) {
            (void)SafeArrayPutElement(array, &i, items[static_cast<size_t>(i)]);
        }
    }
    return array;
}

std::wstring NormalizeSidebarIdentityKey(const std::wstring& value) {
    std::wstring result = value;
    std::replace(result.begin(), result.end(), L'/', L'\\');
    while (result.size() > 1 && result.back() == L'\\') result.pop_back();
    for (wchar_t& ch : result) {
        ch = static_cast<wchar_t>(towlower(ch));
    }
    return result;
}

std::wstring FormatSidebarRowAutomationId(int itemKind, uint64_t identityHash) {
    if (itemKind == kSidebarItemKindHome) return L"NavigationSidebar.Item.Home";
    if (itemKind == kSidebarItemKindSearch) return L"NavigationSidebar.Item.Search";
    if (itemKind == kSidebarItemKindStorage) return L"NavigationSidebar.Item.Storage";
    std::wostringstream stream;
    stream << L"NavigationSidebar.Item." << itemKind << L"."
           << std::hex << std::setw(16) << std::setfill(L'0') << identityHash;
    return stream.str();
}

UiaRect ClientRectToScreenUiaRect(HWND hwnd, RECT clientRect) {
    if (hwnd != nullptr && IsWindow(hwnd)) {
        MapWindowPoints(hwnd, nullptr, reinterpret_cast<POINT*>(&clientRect), 2);
    }
    UiaRect out{};
    out.left = static_cast<double>(clientRect.left);
    out.top = static_cast<double>(clientRect.top);
    out.width = static_cast<double>((std::max)(0L, clientRect.right - clientRect.left));
    out.height = static_cast<double>((std::max)(0L, clientRect.bottom - clientRect.top));
    return out;
}

} // namespace

// ---------------------------------------------------------------------------
// NavigationSidebar UI Automation Fragment Root + Child Providers
// ---------------------------------------------------------------------------

class NavigationSidebarUiaProvider final : public UiaProviderBase,
                                           public IRawElementProviderFragment,
                                           public IRawElementProviderFragmentRoot,
                                           public ISelectionProvider {
public:
    using RailHit = NavigationSidebar::RailHit;
    using RowSnapshot = NavigationSidebar::UiaRowSnapshot;

    NavigationSidebarUiaProvider(UiaOwnerStatePtr state, NavigationSidebar* sidebar, HWND hwnd)
        : UiaProviderBase(std::move(state)), sidebar_(sidebar), hwnd_(hwnd) {}

    FFUIA_QI_BEGIN()
        FFUIA_QI_ENTRY(IID_IRawElementProviderFragment, IRawElementProviderFragment)
        FFUIA_QI_ENTRY(IID_IRawElementProviderFragmentRoot, IRawElementProviderFragmentRoot)
        FFUIA_QI_ENTRY(IID_ISelectionProvider, ISelectionProvider)
    FFUIA_QI_END()
    FFUIA_REFCOUNT()

    NavigationSidebar* Sidebar() const noexcept { return sidebar_; }
    HWND Hwnd() const noexcept { return hwnd_; }
    bool SidebarAlive() const noexcept {
        return Alive() && sidebar_ != nullptr && hwnd_ != nullptr && IsWindow(hwnd_) != FALSE;
    }

    RECT CollapseButtonRect() const noexcept { return sidebar_->collapseButtonRect_; }
    void ToggleCollapsed() { sidebar_->ToggleCollapsed(); }
    void ActivateRail(NavigationSidebar::RailHit hit) { sidebar_->ActivateRail(hit, false); }
    RECT RailButtonClientRect(NavigationSidebar::RailHit hit) const { return sidebar_->RailButtonClientRect(hit); }
    std::vector<NavigationSidebar::UiaRowSnapshot> ActionableRows() const { return sidebar_->BuildUiaActionableRows(); }
    bool FindRowByIdentity(int itemKind, uint64_t identityHash, NavigationSidebar::UiaRowSnapshot& out) const {
        return sidebar_->FindUiaRowByIdentity(itemKind, identityHash, out);
    }
    void FocusRowByIdentity(int itemKind, uint64_t identityHash) {
        sidebar_->FocusRowByIdentity(itemKind, identityHash);
    }
    void ActivateRowByIdentity(int itemKind, uint64_t identityHash) {
        sidebar_->ActivateRowByIdentity(itemKind, identityHash);
    }

    Microsoft::WRL::ComPtr<IRawElementProviderFragment> CreateToggleElement();
    Microsoft::WRL::ComPtr<IRawElementProviderFragment> CreateRailElement(NavigationSidebar::RailHit hit);
    Microsoft::WRL::ComPtr<IRawElementProviderFragment> CreateRowElement(int itemKind, uint64_t identityHash);

    // IRawElementProviderSimple
    STDMETHODIMP get_ProviderOptions(ProviderOptions* retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = static_cast<ProviderOptions>(ProviderOptions_ServerSideProvider | ProviderOptions_UseComThreading);
        return S_OK;
    }

    STDMETHODIMP GetPatternProvider(PATTERNID patternId, IUnknown** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        if (!SidebarAlive()) return UIA_E_ELEMENTNOTAVAILABLE;
        if (patternId == UIA_SelectionPatternId) {
            return QueryInterface(IID_ISelectionProvider, reinterpret_cast<void**>(retVal));
        }
        return S_OK;
    }

    STDMETHODIMP GetPropertyValue(PROPERTYID propertyId, VARIANT* retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        VariantInit(retVal);
        if (!SidebarAlive()) return UIA_E_ELEMENTNOTAVAILABLE;
        switch (propertyId) {
            case UIA_ControlTypePropertyId:
                SetVariantInt(retVal, UIA_ListControlTypeId);
                return S_OK;
            case UIA_NamePropertyId:
                SetVariantString(retVal, L"Navigation");
                return S_OK;
            case UIA_AutomationIdPropertyId:
                SetVariantString(retVal, L"NavigationSidebar");
                return S_OK;
            case UIA_IsEnabledPropertyId:
                SetVariantBool(retVal, true);
                return S_OK;
            case UIA_IsKeyboardFocusablePropertyId:
                SetVariantBool(retVal, true);
                return S_OK;
            case UIA_HasKeyboardFocusPropertyId: {
                NavigationSidebar::UiaRowSnapshot focused{};
                const bool hasFocusedRow = !sidebar_->IsCollapsed() && sidebar_->FindFocusedUiaRow(focused);
                SetVariantBool(retVal, HostHasKeyboardFocus(hwnd_) && !hasFocusedRow);
                return S_OK;
            }
            case UIA_IsControlElementPropertyId:
            case UIA_IsContentElementPropertyId:
                SetVariantBool(retVal, true);
                return S_OK;
            case UIA_ProviderDescriptionPropertyId:
                SetVariantString(retVal, L"FastFiles Navigation Sidebar provider");
                return S_OK;
            default:
                return S_OK;
        }
    }

    STDMETHODIMP get_HostRawElementProvider(IRawElementProviderSimple** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        if (!SidebarAlive()) return S_OK;
        UiaHostQueryGuard guard(hwnd_);
        return UiaHostProviderFromHwnd(hwnd_, retVal);
    }

    // IRawElementProviderFragment
    STDMETHODIMP Navigate(NavigateDirection direction, IRawElementProviderFragment** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        if (!SidebarAlive()) return UIA_E_ELEMENTNOTAVAILABLE;
        switch (direction) {
            case NavigateDirection_FirstChild: {
                if (sidebar_->IsCollapsed()) {
                    *retVal = CreateRailElement(NavigationSidebar::RailHit::Home).Detach();
                } else {
                    *retVal = CreateToggleElement().Detach();
                }
                return S_OK;
            }
            case NavigateDirection_LastChild: {
                if (sidebar_->IsCollapsed()) {
                    *retVal = CreateRailElement(NavigationSidebar::RailHit::Expand).Detach();
                } else {
                    const auto rows = sidebar_->BuildUiaActionableRows();
                    if (!rows.empty()) {
                        *retVal = CreateRowElement(rows.back().itemKind, rows.back().identityHash).Detach();
                    } else {
                        *retVal = CreateToggleElement().Detach();
                    }
                }
                return S_OK;
            }
            case NavigateDirection_Parent:
            case NavigateDirection_NextSibling:
            case NavigateDirection_PreviousSibling:
            default:
                return S_OK;
        }
    }

    STDMETHODIMP GetRuntimeId(SAFEARRAY** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        if (!SidebarAlive()) return UIA_E_ELEMENTNOTAVAILABLE;
        return S_OK; // HWND-backed fragment root uses the host window runtime ID
    }

    STDMETHODIMP get_BoundingRectangle(UiaRect* retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        if (!SidebarAlive()) return UIA_E_ELEMENTNOTAVAILABLE;
        RECT rc{};
        if (!GetWindowRect(hwnd_, &rc)) return UIA_E_ELEMENTNOTAVAILABLE;
        retVal->left = static_cast<double>(rc.left);
        retVal->top = static_cast<double>(rc.top);
        retVal->width = static_cast<double>((std::max)(0L, rc.right - rc.left));
        retVal->height = static_cast<double>((std::max)(0L, rc.bottom - rc.top));
        return S_OK;
    }

    STDMETHODIMP GetEmbeddedFragmentRoots(SAFEARRAY** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        return S_OK;
    }

    STDMETHODIMP SetFocus() noexcept override {
        if (!SidebarAlive()) return UIA_E_ELEMENTNOTAVAILABLE;
        ::SetFocus(hwnd_);
        return S_OK;
    }

    STDMETHODIMP get_FragmentRoot(IRawElementProviderFragmentRoot** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        if (!SidebarAlive()) return UIA_E_ELEMENTNOTAVAILABLE;
        return QueryInterface(IID_IRawElementProviderFragmentRoot, reinterpret_cast<void**>(retVal));
    }

    // IRawElementProviderFragmentRoot
    STDMETHODIMP ElementProviderFromPoint(double x, double y,
                                          IRawElementProviderFragment** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        if (!SidebarAlive()) return UIA_E_ELEMENTNOTAVAILABLE;
        sidebar_->UpdateLayout();
        RECT winRect{};
        if (!GetWindowRect(hwnd_, &winRect)) return S_OK;
        POINT screenPt{static_cast<LONG>(x), static_cast<LONG>(y)};
        if (!PtInRect(&winRect, screenPt)) return S_OK;
        POINT clientPt = screenPt;
        ScreenToClient(hwnd_, &clientPt);
        RECT client{};
        GetClientRect(hwnd_, &client);
        if (sidebar_->IsCollapsed()) {
            const NavigationSidebar::RailHit hit = sidebar_->HitTestRail(clientPt, client);
            if (hit != NavigationSidebar::RailHit::None) {
                *retVal = CreateRailElement(hit).Detach();
                return S_OK;
            }
            return QueryInterface(IID_IRawElementProviderFragment, reinterpret_cast<void**>(retVal));
        }
        if (PtInRect(&sidebar_->collapseButtonRect_, clientPt)) {
            *retVal = CreateToggleElement().Detach();
            return S_OK;
        }
        NavigationSidebar::UiaRowSnapshot row{};
        if (sidebar_->FindUiaRowAtClientPoint(clientPt, row)) {
            *retVal = CreateRowElement(row.itemKind, row.identityHash).Detach();
            return S_OK;
        }
        return QueryInterface(IID_IRawElementProviderFragment, reinterpret_cast<void**>(retVal));
    }

    STDMETHODIMP GetFocus(IRawElementProviderFragment** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        if (!SidebarAlive()) return UIA_E_ELEMENTNOTAVAILABLE;
        if (!sidebar_->IsCollapsed()) {
            NavigationSidebar::UiaRowSnapshot focused{};
            if (sidebar_->FindFocusedUiaRow(focused)) {
                *retVal = CreateRowElement(focused.itemKind, focused.identityHash).Detach();
                return S_OK;
            }
        }
        return S_OK;
    }

    // ISelectionProvider
    STDMETHODIMP GetSelection(SAFEARRAY** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        if (!SidebarAlive()) return UIA_E_ELEMENTNOTAVAILABLE;
        std::vector<IRawElementProviderSimple*> selected;
        Microsoft::WRL::ComPtr<IRawElementProviderFragment> item;
        if (!sidebar_->IsCollapsed()) {
            NavigationSidebar::UiaRowSnapshot current{};
            if (sidebar_->FindSelectedUiaRow(current)) {
                item = CreateRowElement(current.itemKind, current.identityHash);
            }
        }
        Microsoft::WRL::ComPtr<IRawElementProviderSimple> simple;
        if (item && SUCCEEDED(item.As(&simple)) && simple) {
            selected.push_back(simple.Get());
        }
        *retVal = MakeSidebarUnknownArray(selected);
        return S_OK;
    }

    STDMETHODIMP get_CanSelectMultiple(BOOL* retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = FALSE;
        return S_OK;
    }

    STDMETHODIMP get_IsSelectionRequired(BOOL* retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = FALSE;
        return S_OK;
    }

private:
    NavigationSidebar* sidebar_ = nullptr;
    HWND hwnd_ = nullptr;
};

namespace {

class NavigationSidebarToggleUiaProvider final : public UiaProviderBase,
                                                 public IRawElementProviderFragment,
                                                 public IInvokeProvider {
public:
    explicit NavigationSidebarToggleUiaProvider(NavigationSidebarUiaProvider* owner)
        : UiaProviderBase(owner != nullptr ? owner->State() : nullptr), owner_(owner) {}

    FFUIA_QI_BEGIN()
        FFUIA_QI_ENTRY(IID_IRawElementProviderFragment, IRawElementProviderFragment)
        FFUIA_QI_ENTRY(IID_IInvokeProvider, IInvokeProvider)
    FFUIA_QI_END()
    FFUIA_REFCOUNT()

    bool IsLive() const noexcept {
        return Alive() && owner_ != nullptr && owner_->SidebarAlive() && !owner_->Sidebar()->IsCollapsed();
    }

    STDMETHODIMP get_ProviderOptions(ProviderOptions* retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = static_cast<ProviderOptions>(ProviderOptions_ServerSideProvider | ProviderOptions_UseComThreading);
        return S_OK;
    }

    STDMETHODIMP GetPatternProvider(PATTERNID patternId, IUnknown** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        if (!IsLive()) return UIA_E_ELEMENTNOTAVAILABLE;
        if (patternId == UIA_InvokePatternId) {
            return QueryInterface(IID_IInvokeProvider, reinterpret_cast<void**>(retVal));
        }
        return S_OK;
    }

    STDMETHODIMP GetPropertyValue(PROPERTYID propertyId, VARIANT* retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        VariantInit(retVal);
        if (!IsLive()) return UIA_E_ELEMENTNOTAVAILABLE;
        switch (propertyId) {
            case UIA_ControlTypePropertyId:
                SetVariantInt(retVal, UIA_ButtonControlTypeId);
                return S_OK;
            case UIA_NamePropertyId:
                SetVariantString(retVal, L"Collapse navigation");
                return S_OK;
            case UIA_AutomationIdPropertyId:
                SetVariantString(retVal, L"NavigationSidebar.CollapseToggle");
                return S_OK;
            case UIA_IsEnabledPropertyId:
                SetVariantBool(retVal, true);
                return S_OK;
            case UIA_IsKeyboardFocusablePropertyId:
            case UIA_HasKeyboardFocusPropertyId:
                SetVariantBool(retVal, false);
                return S_OK;
            case UIA_IsControlElementPropertyId:
            case UIA_IsContentElementPropertyId:
                SetVariantBool(retVal, true);
                return S_OK;
            default:
                return S_OK;
        }
    }

    STDMETHODIMP Navigate(NavigateDirection direction, IRawElementProviderFragment** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        if (!IsLive()) return UIA_E_ELEMENTNOTAVAILABLE;
        switch (direction) {
            case NavigateDirection_Parent:
                return owner_->QueryInterface(IID_IRawElementProviderFragment, reinterpret_cast<void**>(retVal));
            case NavigateDirection_NextSibling: {
                const auto rows = owner_->ActionableRows();
                if (!rows.empty()) {
                    *retVal = owner_->CreateRowElement(rows.front().itemKind, rows.front().identityHash).Detach();
                }
                return S_OK;
            }
            default:
                return S_OK;
        }
    }

    STDMETHODIMP GetRuntimeId(SAFEARRAY** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        if (!IsLive()) return UIA_E_ELEMENTNOTAVAILABLE;
        *retVal = MakeSidebarRuntimeId(UiaSidebarToggleRuntimeId());
        return S_OK;
    }

    STDMETHODIMP get_BoundingRectangle(UiaRect* retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        if (!IsLive()) return UIA_E_ELEMENTNOTAVAILABLE;
        owner_->Sidebar()->UpdateLayout();
        *retVal = ClientRectToScreenUiaRect(owner_->Hwnd(), owner_->CollapseButtonRect());
        return S_OK;
    }

    STDMETHODIMP GetEmbeddedFragmentRoots(SAFEARRAY** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        return S_OK;
    }

    STDMETHODIMP SetFocus() noexcept override {
        if (!IsLive()) return UIA_E_ELEMENTNOTAVAILABLE;
        ::SetFocus(owner_->Hwnd());
        return S_OK;
    }

    STDMETHODIMP get_FragmentRoot(IRawElementProviderFragmentRoot** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        if (!IsLive()) return UIA_E_ELEMENTNOTAVAILABLE;
        return owner_->QueryInterface(IID_IRawElementProviderFragmentRoot, reinterpret_cast<void**>(retVal));
    }

    STDMETHODIMP Invoke() noexcept override {
        if (!IsLive()) return UIA_E_ELEMENTNOTAVAILABLE;
        owner_->ToggleCollapsed();
        return S_OK;
    }

private:
    Microsoft::WRL::ComPtr<NavigationSidebarUiaProvider> owner_;
};

class NavigationSidebarRailUiaProvider final : public UiaProviderBase,
                                               public IRawElementProviderFragment,
                                               public IInvokeProvider {
public:
    using RailHit = NavigationSidebarUiaProvider::RailHit;

    NavigationSidebarRailUiaProvider(NavigationSidebarUiaProvider* owner, RailHit hit)
        : UiaProviderBase(owner != nullptr ? owner->State() : nullptr), owner_(owner), hit_(hit) {}

    FFUIA_QI_BEGIN()
        FFUIA_QI_ENTRY(IID_IRawElementProviderFragment, IRawElementProviderFragment)
        FFUIA_QI_ENTRY(IID_IInvokeProvider, IInvokeProvider)
    FFUIA_QI_END()
    FFUIA_REFCOUNT()

    bool IsLive() const noexcept {
        return Alive() && owner_ != nullptr && owner_->SidebarAlive() && owner_->Sidebar()->IsCollapsed() &&
               hit_ != RailHit::None;
    }

    const wchar_t* Name() const noexcept {
        switch (hit_) {
            case RailHit::Home: return L"Home";
            case RailHit::Search: return L"Fast Search";
            case RailHit::Storage: return L"Storage Analysis";
            case RailHit::Expand: return L"Expand navigation";
            default: return L"";
        }
    }

    const wchar_t* AutomationId() const noexcept {
        switch (hit_) {
            case RailHit::Home: return L"NavigationSidebar.Rail.Home";
            case RailHit::Search: return L"NavigationSidebar.Rail.Search";
            case RailHit::Storage: return L"NavigationSidebar.Rail.Storage";
            case RailHit::Expand: return L"NavigationSidebar.Rail.Expand";
            default: return L"";
        }
    }

    STDMETHODIMP get_ProviderOptions(ProviderOptions* retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = static_cast<ProviderOptions>(ProviderOptions_ServerSideProvider | ProviderOptions_UseComThreading);
        return S_OK;
    }

    STDMETHODIMP GetPatternProvider(PATTERNID patternId, IUnknown** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        if (!IsLive()) return UIA_E_ELEMENTNOTAVAILABLE;
        if (patternId == UIA_InvokePatternId) {
            return QueryInterface(IID_IInvokeProvider, reinterpret_cast<void**>(retVal));
        }
        return S_OK;
    }

    STDMETHODIMP GetPropertyValue(PROPERTYID propertyId, VARIANT* retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        VariantInit(retVal);
        if (!IsLive()) return UIA_E_ELEMENTNOTAVAILABLE;
        switch (propertyId) {
            case UIA_ControlTypePropertyId:
                SetVariantInt(retVal, UIA_ButtonControlTypeId);
                return S_OK;
            case UIA_NamePropertyId:
                SetVariantString(retVal, Name());
                return S_OK;
            case UIA_AutomationIdPropertyId:
                SetVariantString(retVal, AutomationId());
                return S_OK;
            case UIA_IsEnabledPropertyId:
                SetVariantBool(retVal, true);
                return S_OK;
            case UIA_IsKeyboardFocusablePropertyId:
            case UIA_HasKeyboardFocusPropertyId:
                SetVariantBool(retVal, false);
                return S_OK;
            case UIA_IsControlElementPropertyId:
            case UIA_IsContentElementPropertyId:
                SetVariantBool(retVal, true);
                return S_OK;
            default:
                return S_OK;
        }
    }

    STDMETHODIMP Navigate(NavigateDirection direction, IRawElementProviderFragment** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        if (!IsLive()) return UIA_E_ELEMENTNOTAVAILABLE;
        static constexpr RailHit kOrder[4] = {
            RailHit::Home,
            RailHit::Search,
            RailHit::Storage,
            RailHit::Expand,
        };
        int pos = -1;
        for (int i = 0; i < 4; ++i) {
            if (kOrder[i] == hit_) {
                pos = i;
                break;
            }
        }
        if (pos < 0) return UIA_E_ELEMENTNOTAVAILABLE;
        switch (direction) {
            case NavigateDirection_Parent:
                return owner_->QueryInterface(IID_IRawElementProviderFragment, reinterpret_cast<void**>(retVal));
            case NavigateDirection_PreviousSibling:
                if (pos > 0) *retVal = owner_->CreateRailElement(kOrder[pos - 1]).Detach();
                return S_OK;
            case NavigateDirection_NextSibling:
                if (pos + 1 < 4) *retVal = owner_->CreateRailElement(kOrder[pos + 1]).Detach();
                return S_OK;
            default:
                return S_OK;
        }
    }

    STDMETHODIMP GetRuntimeId(SAFEARRAY** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        if (!IsLive()) return UIA_E_ELEMENTNOTAVAILABLE;
        *retVal = MakeSidebarRuntimeId(UiaSidebarRailRuntimeId(static_cast<int>(hit_)));
        return S_OK;
    }

    STDMETHODIMP get_BoundingRectangle(UiaRect* retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        if (!IsLive()) return UIA_E_ELEMENTNOTAVAILABLE;
        *retVal = ClientRectToScreenUiaRect(owner_->Hwnd(), owner_->RailButtonClientRect(hit_));
        return S_OK;
    }

    STDMETHODIMP GetEmbeddedFragmentRoots(SAFEARRAY** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        return S_OK;
    }

    STDMETHODIMP SetFocus() noexcept override {
        if (!IsLive()) return UIA_E_ELEMENTNOTAVAILABLE;
        ::SetFocus(owner_->Hwnd());
        return S_OK;
    }

    STDMETHODIMP get_FragmentRoot(IRawElementProviderFragmentRoot** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        if (!IsLive()) return UIA_E_ELEMENTNOTAVAILABLE;
        return owner_->QueryInterface(IID_IRawElementProviderFragmentRoot, reinterpret_cast<void**>(retVal));
    }

    STDMETHODIMP Invoke() noexcept override {
        if (!IsLive()) return UIA_E_ELEMENTNOTAVAILABLE;
        if (hit_ == RailHit::Expand) {
            owner_->ToggleCollapsed();
        } else {
            owner_->ActivateRail(hit_);
        }
        return S_OK;
    }

private:
    Microsoft::WRL::ComPtr<NavigationSidebarUiaProvider> owner_;
    RailHit hit_ = RailHit::None;
};

class NavigationSidebarRowUiaProvider final : public UiaProviderBase,
                                              public IRawElementProviderFragment,
                                              public IInvokeProvider,
                                              public ISelectionItemProvider {
public:
    using RowSnapshot = NavigationSidebarUiaProvider::RowSnapshot;

    NavigationSidebarRowUiaProvider(NavigationSidebarUiaProvider* owner, int itemKind, uint64_t identityHash)
        : UiaProviderBase(owner != nullptr ? owner->State() : nullptr),
          owner_(owner),
          itemKind_(itemKind),
          identityHash_(identityHash) {}

    FFUIA_QI_BEGIN()
        FFUIA_QI_ENTRY(IID_IRawElementProviderFragment, IRawElementProviderFragment)
        FFUIA_QI_ENTRY(IID_IInvokeProvider, IInvokeProvider)
        FFUIA_QI_ENTRY(IID_ISelectionItemProvider, ISelectionItemProvider)
    FFUIA_QI_END()
    FFUIA_REFCOUNT()

    bool Resolve(RowSnapshot& out) const noexcept {
        if (!Alive() || owner_ == nullptr || !owner_->SidebarAlive()) return false;
        return owner_->FindRowByIdentity(itemKind_, identityHash_, out);
    }

    STDMETHODIMP get_ProviderOptions(ProviderOptions* retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = static_cast<ProviderOptions>(ProviderOptions_ServerSideProvider | ProviderOptions_UseComThreading);
        return S_OK;
    }

    STDMETHODIMP GetPatternProvider(PATTERNID patternId, IUnknown** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        RowSnapshot row{};
        if (!Resolve(row)) return UIA_E_ELEMENTNOTAVAILABLE;
        if (patternId == UIA_InvokePatternId) {
            return QueryInterface(IID_IInvokeProvider, reinterpret_cast<void**>(retVal));
        }
        if (patternId == UIA_SelectionItemPatternId) {
            return QueryInterface(IID_ISelectionItemProvider, reinterpret_cast<void**>(retVal));
        }
        return S_OK;
    }

    STDMETHODIMP GetPropertyValue(PROPERTYID propertyId, VARIANT* retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        VariantInit(retVal);
        RowSnapshot row{};
        if (!Resolve(row)) return UIA_E_ELEMENTNOTAVAILABLE;
        switch (propertyId) {
            case UIA_ControlTypePropertyId:
                SetVariantInt(retVal, UIA_ListItemControlTypeId);
                return S_OK;
            case UIA_NamePropertyId:
                SetVariantString(retVal, row.name);
                return S_OK;
            case UIA_AutomationIdPropertyId:
                SetVariantString(retVal, row.automationId);
                return S_OK;
            case UIA_IsEnabledPropertyId:
                SetVariantBool(retVal, row.enabled);
                return S_OK;
            case UIA_IsKeyboardFocusablePropertyId:
                SetVariantBool(retVal, true);
                return S_OK;
            case UIA_HasKeyboardFocusPropertyId:
                SetVariantBool(retVal, HostHasKeyboardFocus(owner_->Hwnd()) && row.focused);
                return S_OK;
            case UIA_IsOffscreenPropertyId:
                SetVariantBool(retVal, row.offscreen);
                return S_OK;
            case UIA_IsControlElementPropertyId:
            case UIA_IsContentElementPropertyId:
                SetVariantBool(retVal, true);
                return S_OK;
            default:
                return S_OK;
        }
    }

    STDMETHODIMP Navigate(NavigateDirection direction, IRawElementProviderFragment** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        RowSnapshot current{};
        if (!Resolve(current)) return UIA_E_ELEMENTNOTAVAILABLE;
        switch (direction) {
            case NavigateDirection_Parent:
                return owner_->QueryInterface(IID_IRawElementProviderFragment, reinterpret_cast<void**>(retVal));
            case NavigateDirection_PreviousSibling:
            case NavigateDirection_NextSibling: {
                const auto rows = owner_->ActionableRows();
                size_t pos = rows.size();
                for (size_t i = 0; i < rows.size(); ++i) {
                    if (rows[i].itemKind == itemKind_ && rows[i].identityHash == identityHash_) {
                        pos = i;
                        break;
                    }
                }
                if (pos == rows.size()) return UIA_E_ELEMENTNOTAVAILABLE;
                if (direction == NavigateDirection_PreviousSibling) {
                    if (pos == 0) {
                        *retVal = owner_->CreateToggleElement().Detach();
                    } else {
                        *retVal = owner_->CreateRowElement(rows[pos - 1].itemKind, rows[pos - 1].identityHash).Detach();
                    }
                } else if (pos + 1 < rows.size()) {
                    *retVal = owner_->CreateRowElement(rows[pos + 1].itemKind, rows[pos + 1].identityHash).Detach();
                }
                return S_OK;
            }
            default:
                return S_OK;
        }
    }

    STDMETHODIMP GetRuntimeId(SAFEARRAY** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        RowSnapshot row{};
        if (!Resolve(row)) return UIA_E_ELEMENTNOTAVAILABLE;
        *retVal = MakeSidebarRuntimeId(UiaSidebarRowRuntimeId(itemKind_, identityHash_));
        return S_OK;
    }

    STDMETHODIMP get_BoundingRectangle(UiaRect* retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        RowSnapshot row{};
        if (!Resolve(row)) return UIA_E_ELEMENTNOTAVAILABLE;
        *retVal = ClientRectToScreenUiaRect(owner_->Hwnd(), row.clientRect);
        return S_OK;
    }

    STDMETHODIMP GetEmbeddedFragmentRoots(SAFEARRAY** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        return S_OK;
    }

    STDMETHODIMP SetFocus() noexcept override {
        RowSnapshot row{};
        if (!Resolve(row)) return UIA_E_ELEMENTNOTAVAILABLE;
        owner_->FocusRowByIdentity(itemKind_, identityHash_);
        return S_OK;
    }

    STDMETHODIMP get_FragmentRoot(IRawElementProviderFragmentRoot** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        RowSnapshot row{};
        if (!Resolve(row)) return UIA_E_ELEMENTNOTAVAILABLE;
        return owner_->QueryInterface(IID_IRawElementProviderFragmentRoot, reinterpret_cast<void**>(retVal));
    }

    STDMETHODIMP Invoke() noexcept override {
        RowSnapshot row{};
        if (!Resolve(row)) return UIA_E_ELEMENTNOTAVAILABLE;
        if (!row.enabled) return UIA_E_ELEMENTNOTENABLED;
        owner_->ActivateRowByIdentity(itemKind_, identityHash_);
        return S_OK;
    }

    STDMETHODIMP Select() noexcept override {
        RowSnapshot row{};
        if (!Resolve(row)) return UIA_E_ELEMENTNOTAVAILABLE;
        if (!row.enabled) return UIA_E_ELEMENTNOTENABLED;
        owner_->ActivateRowByIdentity(itemKind_, identityHash_);
        return S_OK;
    }

    STDMETHODIMP AddToSelection() noexcept override {
        RowSnapshot row{};
        if (!Resolve(row)) return UIA_E_ELEMENTNOTAVAILABLE;
        return UIA_E_INVALIDOPERATION;
    }

    STDMETHODIMP RemoveFromSelection() noexcept override {
        RowSnapshot row{};
        if (!Resolve(row)) return UIA_E_ELEMENTNOTAVAILABLE;
        return UIA_E_INVALIDOPERATION;
    }

    STDMETHODIMP get_IsSelected(BOOL* retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        RowSnapshot row{};
        if (!Resolve(row)) return UIA_E_ELEMENTNOTAVAILABLE;
        *retVal = row.selected ? TRUE : FALSE;
        return S_OK;
    }

    STDMETHODIMP get_SelectionContainer(IRawElementProviderSimple** retVal) noexcept override {
        if (retVal == nullptr) return E_POINTER;
        *retVal = nullptr;
        RowSnapshot row{};
        if (!Resolve(row)) return UIA_E_ELEMENTNOTAVAILABLE;
        return owner_->QueryInterface(IID_IRawElementProviderSimple, reinterpret_cast<void**>(retVal));
    }

private:
    Microsoft::WRL::ComPtr<NavigationSidebarUiaProvider> owner_;
    int itemKind_ = 0;
    uint64_t identityHash_ = 0;
};

} // namespace

Microsoft::WRL::ComPtr<IRawElementProviderFragment> NavigationSidebarUiaProvider::CreateToggleElement() {
    Microsoft::WRL::ComPtr<IRawElementProviderFragment> out;
    auto* raw = new NavigationSidebarToggleUiaProvider(this);
    out.Attach(static_cast<IRawElementProviderFragment*>(raw));
    return out;
}

Microsoft::WRL::ComPtr<IRawElementProviderFragment>
NavigationSidebarUiaProvider::CreateRailElement(NavigationSidebar::RailHit hit) {
    Microsoft::WRL::ComPtr<IRawElementProviderFragment> out;
    auto* raw = new NavigationSidebarRailUiaProvider(this, hit);
    out.Attach(static_cast<IRawElementProviderFragment*>(raw));
    return out;
}

Microsoft::WRL::ComPtr<IRawElementProviderFragment>
NavigationSidebarUiaProvider::CreateRowElement(int itemKind, uint64_t identityHash) {
    Microsoft::WRL::ComPtr<IRawElementProviderFragment> out;
    auto* raw = new NavigationSidebarRowUiaProvider(this, itemKind, identityHash);
    out.Attach(static_cast<IRawElementProviderFragment*>(raw));
    return out;
}

NavigationSidebar::~NavigationSidebar() {
    ReleaseUiaProvider();
    if (window_ != nullptr) {
        if (IsWindow(window_)) {
            SetWindowLongPtrW(window_, GWLP_USERDATA, 0);
            DestroyWindow(window_);
        }
        window_ = nullptr;
    }
    ReleaseFonts();
}

int NavigationSidebar::Scaled(int dipValue) const {
    return static_cast<int>(UiScaleForWindow(owner_ ? owner_ : window_, static_cast<float>(dipValue)) + 0.5f);
}

int NavigationSidebar::Scaled(float dipValue) const {
    return static_cast<int>(UiScaleForWindow(owner_ ? owner_ : window_, dipValue) + 0.5f);
}

void NavigationSidebar::OnDpiChanged() {
    fontScale_ = 0.0f;
    EnsureFonts();
    Reposition();
}

void NavigationSidebar::ToggleCollapsed() {
    if (!workspace_) return;
    workspace_->State().sidebarCollapsed = !workspace_->State().sidebarCollapsed;
    workspace_->MarkStateDirty();
    scrollY_ = 0;
    Refresh();
    if (layoutChanged_) layoutChanged_();
}

void NavigationSidebar::ClampScroll(int clientHeight) {
    const int maxScroll = (std::max)(0, contentHeight_ - clientHeight);
    scrollY_ = std::clamp(scrollY_, 0, maxScroll);
}

void NavigationSidebar::EnsureRowVisible(int index) {
    if (!window_ || index < 0 || index >= static_cast<int>(rows_.size())) return;
    RECT client{};
    GetClientRect(window_, &client);
    const int headerH = Scaled(UiMetrics::kControlHeight);
    const int previousScrollY = scrollY_;
    const RECT& r = rows_[static_cast<size_t>(index)].bounds;
    if (r.top < headerH) {
        scrollY_ -= (headerH - r.top);
    } else if (r.bottom > client.bottom) {
        scrollY_ += (r.bottom - client.bottom);
    }
    ClampScroll(client.bottom);
    if (scrollY_ != previousScrollY) {
        LayoutRows(client);
    }
}

bool NavigationSidebar::Initialize(HWND owner, NavigationWorkspace* workspace, NavigateHandler navigate) {
    owner_ = owner;
    workspace_ = workspace;
    navigate_ = std::move(navigate);
    WNDCLASSW windowClass{};
    windowClass.lpfnWndProc = &NavigationSidebar::WindowProcThunk;
    windowClass.hInstance = GetModuleHandleW(nullptr);
    windowClass.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    windowClass.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
    windowClass.lpszClassName = kWindowClass;
    RegisterClassW(&windowClass);
    window_ = CreateWindowExW(0, kWindowClass, L"Navigation", WS_CHILD | WS_VISIBLE | WS_CLIPCHILDREN | WS_TABSTOP,
                              0, Scaled(UiMetrics::kChromeHeight), Scaled(kExpandedWidth), 0, owner_, nullptr,
                              windowClass.hInstance, this);
    if (!window_) return false;
    // ui-v3 sidebar: name the surface so accessibility hierarchies can label it.
    SetWindowTextW(window_, L"Navigation");
    EnsureFonts();
    EnsureTooltip();
    RebuildRows();
    Reposition();
    return true;
}

int NavigationSidebar::Width() const {
    return workspace_ != nullptr && workspace_->State().sidebarCollapsed ? kCollapsedWidth : kExpandedWidth;
}

void NavigationSidebar::Reposition() {
    if (!window_) return;
    EnsureFonts();  // no-op unless the DPI scale changed
    toolsDirty_ = true;
    RECT client{};
    GetClientRect(owner_, &client);
    const int height = (std::max)(0L, client.bottom - Scaled(UiMetrics::kChromeHeight));
    SetWindowPos(window_, HWND_TOP, 0, Scaled(UiMetrics::kChromeHeight), Scaled(Width()), height, SWP_NOACTIVATE | SWP_SHOWWINDOW);
    UpdateLayout();
    InvalidateRect(window_, nullptr, FALSE);
}

void NavigationSidebar::Refresh() {
    if (!window_) return;
    RebuildRows();
    Reposition();
    InvalidateRect(window_, nullptr, FALSE);
}

bool NavigationSidebar::IsCollapsed() const {
    return workspace_ != nullptr && workspace_->State().sidebarCollapsed;
}

void NavigationSidebar::UpdateLayout() {
    if (!window_) return;
    RECT client{};
    GetClientRect(window_, &client);
    LayoutRows(client);
}

void NavigationSidebar::LayoutRows(const RECT& client) {
    if (!workspace_ || workspace_->State().sidebarCollapsed) {
        collapseButtonRect_ = {};
        contentHeight_ = 0;
        return;
    }
    const int headerH = Scaled(UiMetrics::kControlHeight);
    const int btnSide = Scaled(UiMetrics::kTargetMinSize);
    collapseButtonRect_ = {client.right - btnSide - Scaled(UiMetrics::kSpaceXs),
                           (headerH - btnSide) / 2,
                           client.right - Scaled(UiMetrics::kSpaceXs),
                           (headerH - btnSide) / 2 + btnSide};

    int y = headerH - scrollY_;
    for (size_t index = 0; index < rows_.size(); ++index) {
        Row& row = rows_[index];
        const bool isSection = row.kind == RowKind::Section;
        if (isSection && index != 0) y += Scaled(UiMetrics::kSpaceS);
        const int h = isSection ? SectionHeightPx() : ItemHeightPx();
        row.bounds = {0, y, client.right, y + h};
        y += h;
    }
    contentHeight_ = y + scrollY_ + Scaled(UiMetrics::kSpaceS);
}

IRawElementProviderFragmentRoot* NavigationSidebar::EnsureUiaProvider() {
    if (uiaClosing_ || !window_ || !IsWindow(window_)) return nullptr;
    if (!uiaState_) uiaState_ = std::make_shared<UiaOwnerState>();
    if (uiaProvider_ == nullptr) {
        uiaProvider_ = new NavigationSidebarUiaProvider(uiaState_, this, window_);
    }
    return static_cast<NavigationSidebarUiaProvider*>(uiaProvider_);
}

void NavigationSidebar::ReleaseUiaProvider() {
    uiaClosing_ = true;
    if (uiaState_) uiaState_->alive.store(false, std::memory_order_release);
    if (uiaProvider_ != nullptr) {
        UiaDisconnectProvider(uiaProvider_);
        uiaProvider_->Release();
        uiaProvider_ = nullptr;
    }
    uiaState_.reset();
}

void NavigationSidebar::SetDarkTheme(bool dark) {
    darkTheme_ = dark;
    if (window_) InvalidateRect(window_, nullptr, FALSE);
}

void NavigationSidebar::SetBookmarksChangedCallback(std::function<void()> cb) {
    bookmarksChanged_ = std::move(cb);
}

void NavigationSidebar::SetFocusedRow(int row) {
    if (row >= static_cast<int>(rows_.size())) row = -1;
    if (!window_ || focusedRow_ == row) return;
    focusedRow_ = row;
    InvalidateRect(window_, nullptr, FALSE);
}

void NavigationSidebar::SetActiveWorkspace(ActiveWorkspace workspace) {
    if (activeWorkspace_ == workspace) return;
    activeWorkspace_ = workspace;
    if (window_) InvalidateRect(window_, nullptr, FALSE);
}

int NavigationSidebar::ItemHeightPx() const {
    return Scaled(GetUiDensity(gUiDensityProfile).rowHeight);
}

int NavigationSidebar::SectionHeightPx() const {
    return Scaled(UiMetrics::kControlHeight);
}

int NavigationSidebar::HitTestRow(const POINT& point) const {
    for (size_t index = 0; index < rows_.size(); ++index) {
        if (PtInRect(&rows_[index].bounds, point)) return static_cast<int>(index);
    }
    return -1;
}

int NavigationSidebar::CurrentRowIndex() const {
    if (!workspace_) return -1;
    if (activeWorkspace_ == ActiveWorkspace::Search) {
        for (size_t i = 0; i < rows_.size(); ++i) if (rows_[i].kind == RowKind::Item && rows_[i].search) return static_cast<int>(i);
        return -1;
    }
    if (activeWorkspace_ == ActiveWorkspace::Storage) {
        for (size_t i = 0; i < rows_.size(); ++i) if (rows_[i].kind == RowKind::Item && rows_[i].storage) return static_cast<int>(i);
        return -1;
    }
    if (workspace_->ActiveContext().isHomeLocation) {
        for (size_t i = 0; i < rows_.size(); ++i) if (rows_[i].kind == RowKind::Item && rows_[i].home) return static_cast<int>(i);
        return -1;
    }
    const auto normalized = [](const std::wstring& value) -> std::wstring {
        std::wstring result = value;
        std::replace(result.begin(), result.end(), L'/', L'\\');
        while (result.size() > 1 && result.back() == L'\\') result.pop_back();
        return result;
    };
    const std::wstring current = normalized(workspace_->ActiveContext().currentPath);
    if (current.empty()) return -1;
    // Choose the single most-specific (longest) matching destination so a
    // Known Folder under C:\ does not highlight both C:\ and Desktop at once.
    int bestIndex = -1;
    size_t bestLen = 0;
    for (size_t i = 0; i < rows_.size(); ++i) {
        const Row& row = rows_[i];
        if (row.kind != RowKind::Item || row.home || row.search || row.storage || row.path.empty()) continue;
        const std::wstring item = normalized(row.path);
        if (item.empty()) continue;
        bool matches = false;
        if (_wcsicmp(current.c_str(), item.c_str()) == 0) {
            matches = true;
        } else if (current.size() > item.size() &&
                   _wcsnicmp(current.c_str(), item.c_str(), item.size()) == 0 &&
                   current[item.size()] == L'\\') {
            matches = true;
        }
        if (matches && item.size() > bestLen) {
            bestLen = item.size();
            bestIndex = static_cast<int>(i);
        }
    }
    return bestIndex;
}

bool NavigationSidebar::IsRowCurrent(const Row& row) const {
    const int best = CurrentRowIndex();
    return best >= 0 && best < static_cast<int>(rows_.size()) && &rows_[static_cast<size_t>(best)] == &row;
}

void NavigationSidebar::ActivateRow(int index, bool openInNewTab) {
    if (index < 0 || index >= static_cast<int>(rows_.size())) return;
    const Row& row = rows_[static_cast<size_t>(index)];
    if (row.kind != RowKind::Item || !navigate_) return;
    navigate_({row.path, row.label, openInNewTab, row.home, row.search, row.storage});
    InvalidateRect(window_, nullptr, FALSE);
}

void NavigationSidebar::ActivateRail(RailHit hit, bool openInNewTab) {
    if (hit == RailHit::Expand) {
        ToggleCollapsed();
        return;
    }
    if (hit != RailHit::Home && hit != RailHit::Search && hit != RailHit::Storage) return;
    if (navigate_) {
        NavigationTarget target;
        target.openInNewTab = openInNewTab;
        if (hit == RailHit::Home) {
            target.displayName = L"Home";
            target.isHome = true;
        } else if (hit == RailHit::Search) {
            target.displayName = L"Fast Search";
            target.isSearch = true;
        } else {
            target.displayName = L"Storage Analysis";
            target.isStorage = true;
        }
        navigate_(target);
    }
    if (window_) InvalidateRect(window_, nullptr, FALSE);
}

bool NavigationSidebar::IsRailSelected(RailHit hit) const {
    return (hit == RailHit::Search && activeWorkspace_ == ActiveWorkspace::Search) ||
           (hit == RailHit::Storage && activeWorkspace_ == ActiveWorkspace::Storage) ||
           (hit == RailHit::Home && activeWorkspace_ != ActiveWorkspace::Search &&
            activeWorkspace_ != ActiveWorkspace::Storage && workspace_ != nullptr &&
            workspace_->ActiveContext().isHomeLocation);
}

RECT NavigationSidebar::RailButtonClientRect(RailHit hit) const {
    if (!window_) return {};
    RECT client{};
    GetClientRect(window_, &client);
    const RailLayout rail = ComputeRailLayout(client, UiDpiScaleForWindow(owner_ ? owner_ : window_));
    switch (hit) {
        case RailHit::Home: return rail.home;
        case RailHit::Search: return rail.search;
        case RailHit::Storage: return rail.storage;
        case RailHit::Expand: return rail.expand;
        default: return {};
    }
}

std::vector<NavigationSidebar::UiaRowSnapshot> NavigationSidebar::BuildUiaActionableRows() const {
    std::vector<UiaRowSnapshot> out;
    if (!workspace_ || workspace_->State().sidebarCollapsed) return out;
    RECT client{};
    if (window_) GetClientRect(window_, &client);
    const int headerH = Scaled(UiMetrics::kControlHeight);
    const int activeRowIndex = CurrentRowIndex();
    out.reserve(rows_.size());
    for (size_t i = 0; i < rows_.size(); ++i) {
        const Row& row = rows_[i];
        if (row.kind != RowKind::Item) continue;
        UiaRowSnapshot snap{};
        snap.rowIndex = static_cast<int>(i);
        if (row.home) {
            snap.itemKind = kSidebarItemKindHome;
            snap.identityHash = UiaHashWide(L"home");
        } else if (row.search) {
            snap.itemKind = kSidebarItemKindSearch;
            snap.identityHash = UiaHashWide(L"search");
        } else if (row.storage) {
            snap.itemKind = kSidebarItemKindStorage;
            snap.identityHash = UiaHashWide(L"storage");
        } else {
            snap.itemKind = row.section == 0 ? kSidebarItemKindDrive
                          : row.section == 1 ? kSidebarItemKindKnownFolder
                                             : kSidebarItemKindBookmark;
            const std::wstring key = !row.path.empty()
                ? NormalizeSidebarIdentityKey(row.path)
                : NormalizeSidebarIdentityKey(row.label);
            snap.identityHash = UiaHashWide(key);
        }
        snap.name = row.path.empty() ? row.label
                                     : ffui::NormalizePathDerivedDisplayLabel(row.label, row.path);
        snap.automationId = FormatSidebarRowAutomationId(snap.itemKind, snap.identityHash);
        snap.clientRect = row.bounds;
        snap.enabled = !(row.path.empty() && !row.home && !row.search && !row.storage);
        snap.selected = static_cast<int>(i) == activeRowIndex;
        snap.focused = static_cast<int>(i) == focusedRow_;
        snap.offscreen = row.bounds.bottom <= headerH || row.bounds.top >= client.bottom;
        out.push_back(std::move(snap));
    }
    return out;
}

bool NavigationSidebar::FindUiaRowByIdentity(int itemKind, uint64_t identityHash,
                                             UiaRowSnapshot& out) const {
    if (!workspace_ || workspace_->State().sidebarCollapsed) return false;
    const auto rows = BuildUiaActionableRows();
    for (const auto& row : rows) {
        if (row.itemKind == itemKind && row.identityHash == identityHash) {
            out = row;
            return true;
        }
    }
    return false;
}

bool NavigationSidebar::FindUiaRowAtClientPoint(POINT clientPt, UiaRowSnapshot& out) const {
    if (!workspace_ || workspace_->State().sidebarCollapsed) return false;
    if (clientPt.y < Scaled(UiMetrics::kControlHeight)) return false;
    const auto rows = BuildUiaActionableRows();
    for (const auto& row : rows) {
        if (PtInRect(&row.clientRect, clientPt)) {
            out = row;
            return true;
        }
    }
    return false;
}

bool NavigationSidebar::FindFocusedUiaRow(UiaRowSnapshot& out) const {
    if (!workspace_ || workspace_->State().sidebarCollapsed || focusedRow_ < 0) return false;
    const auto rows = BuildUiaActionableRows();
    for (const auto& row : rows) {
        if (row.rowIndex == focusedRow_) {
            out = row;
            return true;
        }
    }
    return false;
}

bool NavigationSidebar::FindSelectedUiaRow(UiaRowSnapshot& out) const {
    if (!workspace_ || workspace_->State().sidebarCollapsed) return false;
    const int activeRowIndex = CurrentRowIndex();
    if (activeRowIndex < 0) return false;
    const auto rows = BuildUiaActionableRows();
    for (const auto& row : rows) {
        if (row.rowIndex == activeRowIndex) {
            out = row;
            return true;
        }
    }
    return false;
}

void NavigationSidebar::ActivateRowByIdentity(int itemKind, uint64_t identityHash) {
    UiaRowSnapshot row{};
    if (!FindUiaRowByIdentity(itemKind, identityHash, row)) return;
    ActivateRow(row.rowIndex, false);
}

void NavigationSidebar::FocusRowByIdentity(int itemKind, uint64_t identityHash) {
    UiaRowSnapshot row{};
    if (!FindUiaRowByIdentity(itemKind, identityHash, row)) return;
    SetFocusedRow(row.rowIndex);
    EnsureRowVisible(row.rowIndex);
    UpdateLayout();
    if (window_ != nullptr && IsWindow(window_)) {
        ::SetFocus(window_);
    }
}

int NavigationSidebar::NextItemRow(int current, int direction) const {
    const int count = static_cast<int>(rows_.size());
    if (count == 0) return -1;
    int index = current;
    for (int step = 0; step < count; ++step) {
        index += direction;
        if (index < 0) index = count - 1;
        if (index >= count) index = 0;
        if (rows_[static_cast<size_t>(index)].kind == RowKind::Item) return index;
    }
    return -1;
}

void NavigationSidebar::SetDriveMetadata(std::vector<DriveMetadata> drives) {
    driveMetadata_ = std::move(drives);
    if (window_) InvalidateRect(window_, nullptr, FALSE);
}

void NavigationSidebar::RebuildRows() {
    rows_.clear();
    hoveredRow_ = -1;
    pressedRow_ = -1;
    if (!workspace_ || workspace_->State().sidebarCollapsed) return;
    const auto& state = workspace_->State();
    SidebarDestinationInput input;
    input.drivesCollapsed = state.drivesCollapsed;
    input.knownFoldersCollapsed = state.knownFoldersCollapsed;
    input.bookmarksCollapsed = state.bookmarksCollapsed;
    for (const auto& path : NavigationWorkspace::EnumerateDrives()) input.drives.push_back({path, path});
    for (const auto& folder : workspace_->EnumerateKnownFolders()) {
        input.knownFolders.push_back({folder.path, folder.displayName});
    }
    for (const auto& bookmark : state.bookmarks) {
        input.bookmarks.push_back({bookmark.path, bookmark.displayName});
    }
    const auto destinations = BuildSidebarDestinations(input);
    size_t driveIndex = 0;
    size_t knownIndex = 0;
    size_t bookmarkIndex = 0;
    for (const auto& destination : destinations) {
        Row row{};
        row.label = destination.label;
        row.path = destination.path;
        row.home = destination.kind == SidebarDestinationKind::Home;
        row.search = destination.kind == SidebarDestinationKind::Search;
        row.storage = destination.kind == SidebarDestinationKind::Storage;
        if (destination.kind == SidebarDestinationKind::Section) {
            row.kind = RowKind::Section;
            if (destination.label == L"Drives") row.section = 0;
            else if (destination.label == L"Known Folders") row.section = 1;
            else row.section = 2;
        } else {
            row.kind = RowKind::Item;
            row.section = row.home || row.search || row.storage ? -1
                          : destination.kind == SidebarDestinationKind::Drive        ? 0
                          : destination.kind == SidebarDestinationKind::KnownFolder ? 1
                                                                                    : 2;
            if (destination.kind == SidebarDestinationKind::Drive) row.item = driveIndex++;
            else if (destination.kind == SidebarDestinationKind::KnownFolder) row.item = knownIndex++;
            else if (destination.kind == SidebarDestinationKind::Bookmark) row.item = bookmarkIndex++;
        }
        rows_.push_back(std::move(row));
    }
}

void NavigationSidebar::EnsureFonts() {
    const float scale = UiDpiScaleForWindow(owner_ ? owner_ : window_);
    if (bodyFont_ != nullptr && scale == fontScale_) return;
    ReleaseFonts();
    fontScale_ = scale;
    // ui-v3 sidebar: typography from the shared ramp -- Body labels, Caption
    // section headers (docs/ui-improvement/02 §3).
    bodyFont_ = CreateFontW(-Scaled(UiTypeSize(UiTypeRole::Body)), 0, 0, 0, FW_NORMAL,
                            FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                            CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    captionFont_ = CreateFontW(-Scaled(UiTypeSize(UiTypeRole::Caption)), 0, 0, 0, FW_NORMAL,
                               FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    glyphFont_ = CreateFontW(-Scaled(UiMetrics::kFontSizeCaption), 0, 0, 0, FW_NORMAL,
                             FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                             CLEARTYPE_QUALITY, DEFAULT_PITCH, ffui::ResolveUiIconFontFamily());
    // Verify the glyph font actually mapped (font fallback would render tofu).
    glyphsAvailable_ = false;
    if (glyphFont_ != nullptr && window_ != nullptr) {
        HDC dc = GetDC(window_);
        if (dc != nullptr) {
            HFONT previous = static_cast<HFONT>(SelectObject(dc, glyphFont_));
            wchar_t face[LF_FACESIZE] = {};
            GetTextFaceW(dc, LF_FACESIZE, face);
            SelectObject(dc, previous);
            ReleaseDC(window_, dc);
            glyphsAvailable_ = wcsncmp(face, L"Segoe MDL2", 10) == 0 || wcsncmp(face, L"Segoe Fluent", 12) == 0;
        }
    }
    // ui-v3 hardening: the face-name check alone is not sufficient — some
    // Windows builds resolve "Segoe MDL2 Assets" yet lack individual
    // codepoints (observed: E8B7 Folder tofu while E80F Home renders), which
    // painted raw boxes on every folder/drive row. Verify each glyph we draw
    // and degrade to icon-less rows instead of tofu.
    glyphsHome_ = glyphsAvailable_ && GlyphMapped(kGlyphHome);
    glyphsFolder_ = glyphsAvailable_ && GlyphMapped(kGlyphFolder);
    glyphsSearch_ = glyphsAvailable_ && GlyphMapped(kGlyphSearch);
    glyphsStorage_ = glyphsAvailable_ && GlyphMapped(kGlyphStorage);
    if (tooltip_ != nullptr) SendMessageW(tooltip_, WM_SETFONT, reinterpret_cast<WPARAM>(bodyFont_), FALSE);
}

bool NavigationSidebar::GlyphMapped(wchar_t glyph) {
    // Returns false both for unmapped codepoints and for codepoints the font
    // funnels into its shared .notdef/fallback box: some Windows builds report
    // legacy MDL2 codepoints as present yet rasterize them as a hollow
    // rectangle. Comparing against the index of a guaranteed-unassigned
    // private-use sentinel catches that case.
    auto indexOf = [this](wchar_t code) -> WORD {
        if (glyphFont_ == nullptr || window_ == nullptr) return 0xFFFF;
        HDC dc = GetDC(window_);
        if (dc == nullptr) return 0xFFFF;
        HFONT previous = static_cast<HFONT>(SelectObject(dc, glyphFont_));
        WORD index = 0xFFFF;
        GetGlyphIndicesW(dc, &code, 1, &index, GGI_MARK_NONEXISTING_GLYPHS);
        SelectObject(dc, previous);
        ReleaseDC(window_, dc);
        return index;
    };
    const WORD index = indexOf(glyph);
    if (index == 0xFFFF || index == 0) return false;
    return index != indexOf(L'');
}

void NavigationSidebar::ReleaseFonts() {
    if (bodyFont_ != nullptr) {
        DeleteObject(bodyFont_);
        bodyFont_ = nullptr;
    }
    if (captionFont_ != nullptr) {
        DeleteObject(captionFont_);
        captionFont_ = nullptr;
    }
    if (glyphFont_ != nullptr) {
        DeleteObject(glyphFont_);
        glyphFont_ = nullptr;
    }
    glyphsAvailable_ = false;
}

void NavigationSidebar::EnsureTooltip() {
    if (tooltip_ != nullptr || window_ == nullptr) return;
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_BAR_CLASSES};
    InitCommonControlsEx(&controls);
    tooltip_ = CreateWindowExW(0, TOOLTIPS_CLASSW, nullptr, WS_POPUP | TTS_NOPREFIX,
                               0, 0, 0, 0, window_, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (tooltip_ == nullptr) return;
    SendMessageW(tooltip_, WM_SETFONT, reinterpret_cast<WPARAM>(bodyFont_), FALSE);
    // Keep long paths inside a readable column; they wrap instead of running
    // off-screen. (TTM_SETMAXWIDTH predates some SDK guard sets; provide the
    // raw message value when the header does not define it.)
#ifndef TTM_SETMAXWIDTH
#define TTM_SETMAXWIDTH (WM_USER + 25)
#endif
    SendMessageW(tooltip_, TTM_SETMAXWIDTH, 0, Scaled(280));
}

void NavigationSidebar::RefreshTools(const RECT& client) {
    if (tooltip_ == nullptr) return;
    for (const UINT_PTR id : tooltipIds_) {
        TOOLINFOW tool{};
        tool.cbSize = sizeof(tool);
        tool.hwnd = window_;
        tool.uId = id;
        SendMessageW(tooltip_, TTM_DELTOOLW, 0, reinterpret_cast<LPARAM>(&tool));
    }
    tooltipIds_.clear();
    const auto addTool = [this](UINT_PTR id, const RECT& rect) {
        TOOLINFOW tool{};
        tool.cbSize = sizeof(tool);
        tool.uFlags = TTF_SUBCLASS;
        tool.hwnd = window_;
        tool.uId = id;
        tool.rect = rect;
        tool.lpszText = LPSTR_TEXTCALLBACKW;
        if (SendMessageW(tooltip_, TTM_ADDTOOLW, 0, reinterpret_cast<LPARAM>(&tool)) != 0) {
            tooltipIds_.push_back(id);
        }
    };
    const bool collapsed = workspace_ != nullptr && workspace_->State().sidebarCollapsed;
    if (collapsed) {
        const RailLayout rail = ComputeRailLayout(client, UiDpiScaleForWindow(owner_ ? owner_ : window_));
        addTool(kToolRailHome, rail.home);
        addTool(kToolRailSearch, rail.search);
        addTool(kToolRailStorage, rail.storage);
        addTool(kToolRailExpand, rail.expand);
    } else {
        for (size_t index = 0; index < rows_.size(); ++index) {
            if (rows_[index].kind == RowKind::Item) addTool(index, rows_[index].bounds);
        }
    }
}

void NavigationSidebar::ToggleSection(int section) {
    if (!workspace_) return;
    auto& state = workspace_->State();
    if (section == 0) state.drivesCollapsed = !state.drivesCollapsed;
    else if (section == 1) state.knownFoldersCollapsed = !state.knownFoldersCollapsed;
    else state.bookmarksCollapsed = !state.bookmarksCollapsed;
    workspace_->MarkStateDirty();
    Refresh();
}

void NavigationSidebar::DrawRail(HDC dc, const RECT& client, const UiTheme& theme, bool highContrast,
                                 COLORREF background) {
    const RailLayout rail = ComputeRailLayout(client, UiDpiScaleForWindow(owner_ ? owner_ : window_));
    const int radius = Scaled(UiMetrics::kRadiusSmall);
    const RECT* rects[4] = {&rail.home, &rail.search, &rail.storage, &rail.expand};
    const RailHit hits[4] = {RailHit::Home, RailHit::Search, RailHit::Storage, RailHit::Expand};
    const wchar_t glyphs[4] = {kGlyphHome, kGlyphSearch, kGlyphStorage, 0};
    const bool mapped[4] = {glyphsHome_, glyphsSearch_, glyphsStorage_, false};
    for (int button = 0; button < 4; ++button) {
        UiVisualState state = UiVisualState::Rest;
        if (pressedRail_ == hits[button]) state = UiVisualState::Pressed;
        else if (hoveredRail_ == hits[button]) state = UiVisualState::Hover;
        else if (IsRailSelected(hits[button])) {
            state = UiVisualState::SelectedUnfocused;
        }
        const NavPaint paint = ResolveNavPaint(theme, state, highContrast, background);
        if (paint.hasFill) UiGdiRoundedRect(dc, *rects[button], paint.fill, radius);
        if (hits[button] == RailHit::Expand) {
            const POINT center{(rects[button]->left + rects[button]->right) / 2,
                               (rects[button]->top + rects[button]->bottom) / 2};
            DrawChevron(dc, center, Scaled(4), /*expanded=*/false, paint.text);
        } else if (mapped[button]) {
            if (HFONT previous = static_cast<HFONT>(SelectObject(dc, glyphFont_))) {
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, paint.text);
                RECT glyphRect = *rects[button];
                DrawTextW(dc, &glyphs[button], 1, &glyphRect, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
                SelectObject(dc, previous);
            }
        }
    }
}

void NavigationSidebar::Draw(HDC dc, const RECT& client) {
    const UiTheme theme = GetUiTheme(darkTheme_);
    const bool highContrast = UiSystemHighContrast();
    // The sidebar is a structural navigation surface, not another content
    // panel. Its subtle tonal step keeps the file workspace dominant while
    // remaining quiet in both themes.
    const COLORREF background = highContrast ? GetSysColor(COLOR_WINDOW) : ToColorRef(theme.surfaceSubtle);
    HBRUSH bgBrush = CreateSolidBrush(background);
    if (bgBrush) {
        FillRect(dc, &client, bgBrush);
        DeleteObject(bgBrush);
    }
    if (!workspace_) return;
    if (workspace_->State().sidebarCollapsed) {
        DrawRail(dc, client, theme, highContrast, background);
        return;
    }

    const COLORREF textSecondary =
        highContrast ? GetSysColor(COLOR_GRAYTEXT) : ToColorRef(theme.textSecondary);
    const COLORREF accentColor = ToColorRef(theme.accent);
    const int pillRadius = Scaled(UiMetrics::kRadiusSmall);
    const int pillInsetX = Scaled(UiMetrics::kSpaceXs);
    const int pillInsetY = Scaled(UiMetrics::kSpaceXxs);
    const int iconSlot = Scaled(UiMetrics::kIconSizeLg);

    const int headerH = Scaled(UiMetrics::kControlHeight);
    LayoutRows(client);

    const int activeRowIndex = CurrentRowIndex();
    for (size_t index = 0; index < rows_.size(); ++index) {
        Row& row = rows_[index];
        const bool isSection = row.kind == RowKind::Section;
        if (row.bounds.bottom <= headerH || row.bounds.top >= client.bottom) {
            continue;
        }
        RECT pill = row.bounds;
        pill.left += pillInsetX;
        pill.right -= pillInsetX;
        pill.top += pillInsetY;
        pill.bottom -= pillInsetY;

        if (isSection) {
            if (static_cast<int>(index) == hoveredRow_) {
                const NavPaint hover = ResolveNavPaint(theme, UiVisualState::Hover, highContrast, background);
                if (hover.hasFill) UiGdiRoundedRect(dc, pill, hover.fill, pillRadius);
            }
            const auto& state = workspace_->State();
            const bool expanded = row.section == 0 ? !state.drivesCollapsed
                                  : row.section == 1 ? !state.knownFoldersCollapsed
                                                     : !state.bookmarksCollapsed;
            const int contentLeft = pill.left + Scaled(UiMetrics::kSpaceS);
            DrawChevron(dc, {contentLeft + Scaled(4), (row.bounds.top + row.bounds.bottom) / 2}, Scaled(4),
                        expanded, textSecondary);
            DrawNavText(dc, row.label,
                        {contentLeft + Scaled(16), row.bounds.top, row.bounds.right - Scaled(UiMetrics::kSpaceS),
                         row.bounds.bottom},
                        captionFont_, textSecondary);
        } else {
            // quick-access-home 5.1: the Home row has an empty path but is a
            // real, navigable destination -- never render it unavailable.
            const bool unavailable = row.path.empty() && !row.home && !row.search && !row.storage;
            const bool pressed = static_cast<int>(index) == pressedRow_;
            const bool hovered = static_cast<int>(index) == hoveredRow_;
            const bool selected = static_cast<int>(index) == activeRowIndex;
            // Pressed beats hover beats selection for the fill, matching
            // DrawUiNavItem's fill-state precedence; hover therefore never
            // looks identical to the selected treatment.
            UiVisualState fillState = UiVisualState::Rest;
            if (unavailable) fillState = UiVisualState::Disabled;
            else if (pressed) fillState = UiVisualState::Pressed;
            else if (hovered) fillState = UiVisualState::Hover;
            else if (selected) fillState = UiVisualState::SelectedUnfocused;
            const NavPaint paint = ResolveNavPaint(theme, fillState, highContrast, background);
            if (paint.hasFill) UiGdiRoundedRect(dc, pill, paint.fill, pillRadius);
            if (selected && !highContrast) {
                // Accent location marker: narrow rounded bar, matching
                // ffui::DrawUiNavItem's active treatment.
                const int barLeft = pill.left + Scaled(UiMetrics::kSpaceS);
                const RECT bar{barLeft, pill.top + Scaled(UiMetrics::kSpaceXs), barLeft + Scaled(3),
                               pill.bottom - Scaled(UiMetrics::kSpaceXs)};
                UiGdiRoundedRect(dc, bar, accentColor, Scaled(1));
            }
            // Fixed icon slot keeps labels aligned across items whether or not
            // a glyph is available.
            const int slotLeft = pill.left + Scaled(UiMetrics::kSpaceS + UiMetrics::kSpaceXs);
            const RECT slot{slotLeft, row.bounds.top, slotLeft + iconSlot, row.bounds.bottom};
            if (unavailable) {
                DrawUnavailableBadge(dc, slot, paint.text);
            } else {
                const DriveMetadata* driveMeta =
                    row.section == 0 ? FindDriveMetadataForPath(driveMetadata_, row.path) : nullptr;
                wchar_t glyph = row.home ? kGlyphHome
                                : row.search ? kGlyphSearch
                                : row.storage ? kGlyphStorage
                                : SemanticSidebarGlyph(row.label, row.section,
                                                       driveMeta ? driveMeta->driveType : DRIVE_FIXED);
                bool mapped = row.home ? glyphsHome_
                              : row.search ? glyphsSearch_
                              : row.storage ? glyphsStorage_
                              : (glyphsAvailable_ && GlyphMapped(glyph));
                if (!mapped && glyphsFolder_) {
                    glyph = kGlyphFolder;
                    mapped = true;
                }
                HFONT previous =
                    mapped ? static_cast<HFONT>(SelectObject(dc, glyphFont_)) : nullptr;
                if (previous != nullptr) {
                    const COLORREF glyphColor = highContrast ? paint.text
                        : (selected ? ToColorRef(theme.accent) : textSecondary);
                    SetBkMode(dc, TRANSPARENT);
                    SetTextColor(dc, glyphColor);
                    RECT glyphRect = slot;
                    DrawTextW(dc, &glyph, 1, &glyphRect, DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_NOPREFIX);
                    SelectObject(dc, previous);
                } else {
                    DrawFolderFallback(dc, slot, selected ? paint.text : textSecondary);
                }
            }
            const int labelLeft = slot.right + Scaled(UiMetrics::kSpaceXs);
            const DriveMetadata* driveInfo =
                row.section == 0 ? FindDriveMetadataForPath(driveMetadata_, row.path) : nullptr;
            std::wstring displayLabel =
                driveInfo != nullptr ? driveInfo->DisplayName()
                : (row.path.empty() ? row.label
                                    : ffui::NormalizePathDerivedDisplayLabel(row.label, row.path));
            const bool showDriveBar = driveInfo != nullptr && driveInfo->spaceKnown && !highContrast;
            RECT labelRect{labelLeft, row.bounds.top, row.bounds.right - Scaled(UiMetrics::kSpaceS),
                           showDriveBar ? row.bounds.bottom - Scaled(6) : row.bounds.bottom};
            DrawNavText(dc, displayLabel, labelRect, bodyFont_, paint.text);
            if (showDriveBar) {
                const int barLeft = labelLeft;
                const int barRight = row.bounds.right - Scaled(UiMetrics::kSpaceSm);
                const int barTop = row.bounds.bottom - Scaled(6);
                const int barHeight = (std::max)(2, Scaled(3));
                if (barRight > barLeft + 8) {
                    RECT track{barLeft, barTop, barRight, barTop + barHeight};
                    UiGdiRoundedRect(dc, track, ToColorRef(theme.border), 1);
                    const double ratio = driveInfo->UsedRatio();
                    const int fillW = (std::max)(2, static_cast<int>((barRight - barLeft) * ratio + 0.5));
                    RECT fill{barLeft, barTop, (std::min)(barRight, barLeft + fillW), barTop + barHeight};
                    const COLORREF barColor = ratio >= 0.90 ? ToColorRef(theme.error)
                        : ratio >= 0.80 ? ToColorRef(theme.warning)
                        : ToColorRef(theme.accent);
                    UiGdiRoundedRect(dc, fill, barColor, 1);
                }
            }
            // Keyboard-focus ring is independent of hover and selection.
            if (static_cast<int>(index) == focusedRow_) {
                const NavPaint focus = ResolveNavPaint(theme, UiVisualState::Focused, highContrast, background);
                if (focus.hasRing) DrawFocusRing(dc, pill, pillRadius, focus.ring);
            }
        }
    }

    // Header band with collapse toggle (painted last so scrolled rows clip cleanly beneath it).
    {
        const RECT headerRect{0, 0, client.right, headerH};
        HBRUSH headerBrush = CreateSolidBrush(background);
        if (headerBrush) {
            FillRect(dc, &headerRect, headerBrush);
            DeleteObject(headerBrush);
        }
        const UiVisualState btnState = collapsePressed_ ? UiVisualState::Pressed
                                     : collapseHovered_ ? UiVisualState::Hover
                                                        : UiVisualState::Rest;
        const NavPaint btnPaint = ResolveNavPaint(theme, btnState, highContrast, background);
        if (btnPaint.hasFill) UiGdiRoundedRect(dc, collapseButtonRect_, btnPaint.fill, pillRadius);
        const POINT center{(collapseButtonRect_.left + collapseButtonRect_.right) / 2,
                           (collapseButtonRect_.top + collapseButtonRect_.bottom) / 2};
        // Left-pointing collapse chevron
        HPEN pen = CreatePen(PS_SOLID, (std::max)(1, Scaled(1)), btnPaint.text);
        if (pen) {
            HPEN oldPen = static_cast<HPEN>(SelectObject(dc, pen));
            const int r = Scaled(4);
            MoveToEx(dc, center.x + r / 2, center.y - r, nullptr);
            LineTo(dc, center.x - r / 2, center.y);
            LineTo(dc, center.x + r / 2, center.y + r);
            SelectObject(dc, oldPen);
            DeleteObject(pen);
        }
    }

    // Subtle scrollbar thumb when sidebar overflows vertically.
    const int viewportH = (std::max)(1, static_cast<int>(client.bottom) - headerH);
    if (contentHeight_ > viewportH && !highContrast) {
        const float ratio = static_cast<float>(viewportH) / static_cast<float>(contentHeight_);
        const int thumbH = (std::max)(Scaled(24), static_cast<int>(viewportH * ratio));
        const int maxScroll = (std::max)(1, contentHeight_ - viewportH);
        const int thumbTop = headerH + static_cast<int>((viewportH - thumbH) * (static_cast<float>(scrollY_) / maxScroll));
        RECT thumb{client.right - Scaled(5), thumbTop, client.right - Scaled(2), thumbTop + thumbH};
        UiGdiRoundedRect(dc, thumb, ToColorRef(theme.border), Scaled(2));
    }

    // Crisp 1px structural divider on right edge separating sidebar from canvas.
    {
        RECT rightDivider{client.right - 1, 0, client.right, client.bottom};
        HBRUSH divBrush = CreateSolidBrush(highContrast ? GetSysColor(COLOR_WINDOWTEXT)
                                                        : ToColorRef(theme.border));
        if (divBrush) {
            FillRect(dc, &rightDivider, divBrush);
            DeleteObject(divBrush);
        }
    }
}

NavigationSidebar::RailHit NavigationSidebar::HitTestRail(const POINT& point, const RECT& client) const {
    const RailLayout rail = ComputeRailLayout(client, UiDpiScaleForWindow(owner_ ? owner_ : window_));
    if (PtInRect(&rail.home, point)) return RailHit::Home;
    if (PtInRect(&rail.search, point)) return RailHit::Search;
    if (PtInRect(&rail.storage, point)) return RailHit::Storage;
    if (PtInRect(&rail.expand, point)) return RailHit::Expand;
    return RailHit::None;
}

LRESULT CALLBACK NavigationSidebar::WindowProcThunk(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    NavigationSidebar* self = nullptr;
    if (message == WM_NCCREATE) {
        auto* create = reinterpret_cast<CREATESTRUCTW*>(lParam);
        self = static_cast<NavigationSidebar*>(create->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<NavigationSidebar*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    return self ? self->HandleMessage(hwnd, message, wParam, lParam) : DefWindowProcW(hwnd, message, wParam, lParam);
}

LRESULT NavigationSidebar::HandleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_ERASEBKGND:
            // The paint path fills the whole client; skipping the class-brush
            // erase removes hover flicker.
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT paint{};
            HDC dc = BeginPaint(hwnd, &paint);
            RECT client{};
            GetClientRect(hwnd, &client);
            const int w = client.right - client.left;
            const int h = client.bottom - client.top;
            if (w > 0 && h > 0) {
                HDC memDc = CreateCompatibleDC(dc);
                HBITMAP bmp = memDc ? CreateCompatibleBitmap(dc, w, h) : nullptr;
                if (memDc && bmp) {
                    HBITMAP oldBmp = static_cast<HBITMAP>(SelectObject(memDc, bmp));
                    Draw(memDc, client);
                    BitBlt(dc, 0, 0, w, h, memDc, 0, 0, SRCCOPY);
                    SelectObject(memDc, oldBmp);
                    DeleteObject(bmp);
                    DeleteDC(memDc);
                } else {
                    if (bmp) DeleteObject(bmp);
                    if (memDc) DeleteDC(memDc);
                    Draw(dc, client);
                }
            }
            EndPaint(hwnd, &paint);
            // Tool rects are only known after a layout pass; refresh lazily.
            if (toolsDirty_) {
                RefreshTools(client);
                toolsDirty_ = false;
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (!workspace_) return 0;
            const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (workspace_->State().sidebarCollapsed) {
                RECT client{};
                GetClientRect(hwnd, &client);
                const RailHit hit = HitTestRail(point, client);
                if (hit != hoveredRail_) {
                    hoveredRail_ = hit;
                    InvalidateRect(window_, nullptr, FALSE);
                }
            } else {
                const bool inHeader = point.y < Scaled(UiMetrics::kControlHeight);
                const bool collapseHover = PtInRect(&collapseButtonRect_, point) != FALSE;
                const int row = inHeader ? -1 : HitTestRow(point);
                if (row != hoveredRow_ || collapseHover != collapseHovered_) {
                    hoveredRow_ = row;
                    collapseHovered_ = collapseHover;
                    InvalidateRect(window_, nullptr, FALSE);
                }
            }
            TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&tme);
            return 0;
        }
        case WM_MOUSELEAVE: {
            if (hoveredRow_ != -1 || hoveredRail_ != RailHit::None || collapseHovered_) {
                hoveredRow_ = -1;
                hoveredRail_ = RailHit::None;
                collapseHovered_ = false;
                InvalidateRect(window_, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONDOWN:
        case WM_MBUTTONDOWN: {
            if (!workspace_) return 0;
            const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (workspace_->State().sidebarCollapsed) {
                RECT client{};
                GetClientRect(hwnd, &client);
                const RailHit hit = HitTestRail(point, client);
                if (hit == RailHit::Home || hit == RailHit::Search || hit == RailHit::Storage) {
                    ActivateRail(hit, message == WM_MBUTTONDOWN);
                    return 0;
                }
                if (message == WM_MBUTTONDOWN) {
                    // Middle click keeps the old immediate expand semantic and notifies shell layout.
                    ToggleCollapsed();
                    return 0;
                }
                pressedRail_ = hit;
                SetCapture(hwnd);
                InvalidateRect(window_, nullptr, FALSE);
                return 0;
            }
            if (message == WM_LBUTTONDOWN && PtInRect(&collapseButtonRect_, point)) {
                collapsePressed_ = true;
                SetCapture(hwnd);
                InvalidateRect(window_, nullptr, FALSE);
                return 0;
            }
            // Reject clicks in the top header band outside the collapse button
            // so rows scrolled underneath the header cannot be activated.
            if (point.y < Scaled(UiMetrics::kControlHeight)) {
                return 0;
            }
            for (size_t index = 0; index < rows_.size(); ++index) {
                const Row& row = rows_[index];
                if (!PtInRect(&row.bounds, point)) continue;
                if (row.kind == RowKind::Section) {
                    ToggleSection(row.section);
                } else {
                    // Pressed feedback lives between down and up; navigation
                    // stays on mouse-down as before.
                    pressedRow_ = static_cast<int>(index);
                    SetCapture(hwnd);
                    ActivateRow(static_cast<int>(index), message == WM_MBUTTONDOWN);
                }
                return 0;
            }
            return 0;
        }
        case WM_MBUTTONUP: {
            if (GetCapture() == hwnd) {
                ReleaseCapture();
            }
            if (pressedRow_ != -1 || pressedRail_ != RailHit::None) {
                pressedRow_ = -1;
                pressedRail_ = RailHit::None;
                InvalidateRect(window_, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONUP: {
            const bool railPressed = pressedRail_ != RailHit::None;
            const bool wasCollapsePressed = collapsePressed_;
            collapsePressed_ = false;
            if (GetCapture() == hwnd) {
                ReleaseCapture();
            }
            if (wasCollapsePressed) {
                const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                if (PtInRect(&collapseButtonRect_, point)) {
                    ToggleCollapsed();
                } else {
                    InvalidateRect(window_, nullptr, FALSE);
                }
                return 0;
            }
            if (pressedRow_ != -1 || railPressed) {
                const RailHit releasedRail = pressedRail_;
                pressedRow_ = -1;
                pressedRail_ = RailHit::None;
                if (workspace_ != nullptr && workspace_->State().sidebarCollapsed && releasedRail == RailHit::Expand) {
                    RECT client{};
                    GetClientRect(hwnd, &client);
                    const POINT point{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                    if (HitTestRail(point, client) == RailHit::Expand) {
                        ToggleCollapsed();
                        return 0;
                    }
                }
                InvalidateRect(window_, nullptr, FALSE);
            }
            return 0;
        }
        case WM_CAPTURECHANGED: {
            pressedRow_ = -1;
            pressedRail_ = RailHit::None;
            collapsePressed_ = false;
            InvalidateRect(window_, nullptr, FALSE);
            return 0;
        }
        case WM_SIZE: {
            UpdateLayout();
            return 0;
        }
        case WM_MOUSEWHEEL: {
            if (workspace_ && !workspace_->State().sidebarCollapsed) {
                const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
                RECT client{};
                GetClientRect(hwnd, &client);
                scrollY_ -= (delta / WHEEL_DELTA) * ItemHeightPx();
                ClampScroll(client.bottom);
                LayoutRows(client);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_SETFOCUS: {
            if (focusedRow_ < 0 && !rows_.empty()) {
                focusedRow_ = NextItemRow(-1, 1);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_KILLFOCUS: {
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_GETOBJECT: {
            if (static_cast<LONG>(lParam) == UiaRootObjectId && !uiaClosing_ && !UiaHostQueryGuard::Active(hwnd)) {
                if (EnsureUiaProvider() != nullptr) {
                    uiaHandedOut_ = true;
                    return UiaReturnRawElementProvider(hwnd, wParam, lParam, uiaProvider_);
                }
            }
            break;
        }
        case WM_GETDLGCODE:
            return DLGC_WANTARROWS;
        case WM_KEYDOWN: {
            // Keyboard model for when the shell hands the sidebar focus:
            // arrows walk nav items in visual order, Enter/Space activate.
            if (!workspace_ || workspace_->State().sidebarCollapsed || rows_.empty()) return 0;
            switch (wParam) {
                case VK_DOWN:
                case VK_UP: {
                    const int next = NextItemRow(focusedRow_, wParam == VK_DOWN ? 1 : -1);
                    if (next != focusedRow_) {
                        focusedRow_ = next;
                        EnsureRowVisible(focusedRow_);
                        InvalidateRect(window_, nullptr, FALSE);
                    }
                    return 0;
                }
                case VK_HOME:
                case VK_END: {
                    int target = -1;
                    if (wParam == VK_HOME) {
                        for (size_t index = 0; index < rows_.size() && target == -1; ++index) {
                            if (rows_[index].kind == RowKind::Item) target = static_cast<int>(index);
                        }
                    } else {
                        for (size_t index = rows_.size(); index > 0 && target == -1; --index) {
                            if (rows_[index - 1].kind == RowKind::Item) target = static_cast<int>(index - 1);
                        }
                    }
                    if (target != focusedRow_) {
                        focusedRow_ = target;
                        EnsureRowVisible(focusedRow_);
                        InvalidateRect(window_, nullptr, FALSE);
                    }
                    return 0;
                }
                case VK_RETURN:
                case VK_SPACE:
                    ActivateRow(focusedRow_, false);
                    return 0;
                default:
                    break;
            }
            // Unhandled keys (Tab, accelerators) fall through to DefWindowProc.
            break;
        }
        case WM_CONTEXTMENU: {
            if (!workspace_ || workspace_->State().sidebarCollapsed) return 0;
            POINT screenPoint{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            if (screenPoint.x == -1 && screenPoint.y == -1) {
                // Keyboard invocation anchors on the focused row, then hover.
                int anchor = focusedRow_;
                if (anchor < 0) anchor = hoveredRow_;
                if (anchor < 0 || anchor >= static_cast<int>(rows_.size())) return 0;
                const RECT& row = rows_[static_cast<size_t>(anchor)].bounds;
                screenPoint = {row.left + Scaled(UiMetrics::kSpaceS),
                               row.top + (row.bottom - row.top) / 2};
                ClientToScreen(hwnd, &screenPoint);
            }
            POINT clientPoint = screenPoint;
            ScreenToClient(hwnd, &clientPoint);
            const Row* itemRow = nullptr;
            for (const auto& row : rows_) {
                if (row.kind == RowKind::Item && PtInRect(&row.bounds, clientPoint)) {
                    itemRow = &row;
                    break;
                }
            }
            if (itemRow == nullptr) return 0;

            // ui-v3 sidebar: recovery affordance where the data model supports
            // one -- an unresolved known folder can re-resolve; bookmarks keep
            // their existing edit/reorder menu.
            const bool bookmarkRow = itemRow->section == 2 &&
                                     itemRow->item < workspace_->State().bookmarks.size();
            const bool unavailableFolder = itemRow->section == 1 && itemRow->path.empty() && !itemRow->home;
            const bool hasPath = !itemRow->path.empty();
            if (!bookmarkRow && !unavailableFolder && !hasPath) return 0;

            HMENU menu = CreatePopupMenu();
            if (menu == nullptr) return 0;
            const size_t index = itemRow->item;
            const std::wstring targetPath = itemRow->path;
            const std::wstring targetLabel = itemRow->label;
            if (unavailableFolder) {
                AppendMenuW(menu, MF_STRING, kKnownFolderRetry, L"Try Again");
            } else {
                if (hasPath) {
                    AppendMenuW(menu, MF_STRING, kSidebarOpenNewTab, L"Open in New Tab");
                    AppendMenuW(menu, MF_STRING, kSidebarAnalyzeStorage, L"Analyze Storage");
                    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                    AppendMenuW(menu, MF_STRING, kSidebarCopyPath, L"Copy Path");
                    AppendMenuW(menu, MF_STRING, kSidebarOpenTerminal, L"Open Terminal Here");
                }
                if (bookmarkRow) {
                    if (hasPath) AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                    AppendMenuW(menu, MF_STRING, kBookmarkRename, L"Rename");
                    AppendMenuW(menu, MF_STRING, kBookmarkRemove, L"Remove");
                    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
                    AppendMenuW(menu, index == 0 ? MF_GRAYED : MF_STRING, kBookmarkMoveUp, L"Move Up");
                    AppendMenuW(menu, index + 1 >= workspace_->State().bookmarks.size() ? MF_GRAYED : MF_STRING,
                                kBookmarkMoveDown, L"Move Down");
                }
            }
            const UINT command = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON,
                                                 screenPoint.x, screenPoint.y, 0, hwnd, nullptr);
            DestroyMenu(menu);
            if (command == kSidebarOpenNewTab && hasPath) {
                if (navigate_) navigate_({targetPath, targetLabel, true, false, false, false});
                return 0;
            }
            if (command == kSidebarAnalyzeStorage && hasPath) {
                if (actionCallback_) actionCallback_(L"storage", targetPath);
                return 0;
            }
            if (command == kSidebarCopyPath && hasPath) {
                CopyTextToClipboard(owner_, targetPath);
                return 0;
            }
            if (command == kSidebarOpenTerminal && hasPath) {
                LaunchTerminalHere(owner_, targetPath);
                return 0;
            }
            if (command == kKnownFolderRetry) {
                workspace_->ReResolveKnownFolders();
                Refresh();
                return 0;
            }
            if (command == kBookmarkRename) {
                const auto& bookmark = workspace_->State().bookmarks[index];
                const auto name = PromptForLeafName(owner_, L"Rename Bookmark", bookmark.displayName);
                if (name) workspace_->RenameBookmark(index, *name);
            } else if (command == kBookmarkRemove) {
                workspace_->RemoveBookmark(index);
            } else if (command == kBookmarkMoveUp && index > 0) {
                workspace_->ReorderBookmark(index, index - 1);
            } else if (command == kBookmarkMoveDown && index + 1 < workspace_->State().bookmarks.size()) {
                workspace_->ReorderBookmark(index, index + 1);
            } else {
                return 0;
            }
            workspace_->FlushState();
            Refresh();
            // quick-access-home 5.1: bookmark edits change what Home's Pinned
            // section shows; let the shell refresh the Home surface.
            if (bookmarksChanged_) bookmarksChanged_();
            return 0;
        }
        case WM_NOTIFY: {
            auto* header = reinterpret_cast<NMHDR*>(lParam);
            if (header != nullptr && header->code == TTN_GETDISPINFOW) {
                auto* info = reinterpret_cast<NMTTDISPINFOW*>(lParam);
                tooltipText_.clear();
                if (info->hdr.idFrom == kToolRailHome) {
                    tooltipText_ = L"Home";
                } else if (info->hdr.idFrom == kToolRailSearch) {
                    tooltipText_ = L"Fast Search";
                } else if (info->hdr.idFrom == kToolRailStorage) {
                    tooltipText_ = L"Storage Analysis";
                } else if (info->hdr.idFrom == kToolRailExpand) {
                    tooltipText_ = L"Expand sidebar";
                } else if (info->hdr.idFrom < rows_.size()) {
                    const Row& row = rows_[info->hdr.idFrom];
                    if (row.kind == RowKind::Item) {
                        // Full value via tooltip: trimmed labels and paths stay
                        // reachable (docs/ui-improvement/03 §2).
                        tooltipText_ = row.path.empty()
                            ? row.label
                            : ffui::NormalizePathDerivedDisplayLabel(row.label, row.path);
                        if (row.path.empty() && !row.home && !row.search && !row.storage) {
                            tooltipText_ += L" (unavailable)";
                        }
                        if (!row.path.empty() && row.path != row.label) {
                            tooltipText_ += L"\n";
                            tooltipText_ += ffui::NormalizeDisplayPath(row.path);
                        }
                    }
                }
                info->lpszText = tooltipText_.data();
                return 0;
            }
            break;
        }
        case WM_NCDESTROY: {
            ReleaseUiaProvider();
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            window_ = nullptr;
            ReleaseFonts();
            tooltip_ = nullptr;  // owned popup dies with its owner window
            break;
        }
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

} // namespace ffui
