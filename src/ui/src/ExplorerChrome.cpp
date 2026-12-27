#include "ExplorerChrome.h"

#include <algorithm>
#include <cmath>
#include <commctrl.h>
#include <cstdio>
#include <cwctype>
#include <wrl/client.h>

#include "Renderer.h"
#include "UiStyle.h"
#include "ffui/DisplayPath.h"

namespace ffui {

namespace {

constexpr int kAddressEditControlId = 4101;
constexpr int kSearchEditControlId = 4102;
constexpr UINT_PTR kAddressSubclassId = 1;
constexpr UINT_PTR kSearchSubclassId = 2;

constexpr float kCaptionButtonWidth = 46.0f;
constexpr float kTabStripLeftPad = 8.0f;
constexpr float kTabNewButtonWidth = 32.0f;
constexpr float kTabNewButtonHeight = 28.0f;
constexpr float kTabDragReserve = 44.0f;
constexpr float kTabDragThresholdDip = 5.0f;
constexpr float kNavButtonSize = 32.0f;
constexpr float kNavButtonGap = 2.0f;
constexpr float kFieldHeight = 32.0f;
constexpr float kCmdButtonHeight = 32.0f;
constexpr float kCmdIconButtonWidth = 34.0f;
constexpr float kChipHeight = 24.0f;
constexpr float kChipGap = 6.0f;

// Segoe Fluent Icons / Segoe MDL2 Assets glyphs
constexpr wchar_t kGlyphMin[] = L"\uE921";
constexpr wchar_t kGlyphMax[] = L"\uE922";
constexpr wchar_t kGlyphRestore[] = L"\uE923";
constexpr wchar_t kGlyphClose[] = L"\uE8BB";
constexpr wchar_t kGlyphPlus[] = L"\uE710";
constexpr wchar_t kGlyphBack[] = L"\uE72B";
constexpr wchar_t kGlyphForward[] = L"\uE72A";
constexpr wchar_t kGlyphUp[] = L"\uE74A";
constexpr wchar_t kGlyphRefresh[] = L"\uE72C";
constexpr wchar_t kGlyphChevronRight[] = L"\uE76C";
constexpr wchar_t kGlyphChevronDown[] = L"\uE70D";
constexpr wchar_t kGlyphSearch[] = L"\uE721";
constexpr wchar_t kGlyphCut[] = L"\uE8C6";
constexpr wchar_t kGlyphCopy[] = L"\uE8C8";
constexpr wchar_t kGlyphPaste[] = L"\uE77F";
constexpr wchar_t kGlyphRename[] = L"\uE8AC";
constexpr wchar_t kGlyphShare[] = L"\uE72D";
constexpr wchar_t kGlyphDelete[] = L"\uE74D";
constexpr wchar_t kGlyphSort[] = L"\uE8CB";
constexpr wchar_t kGlyphView[] = L"\uE8FD";
constexpr wchar_t kGlyphSplitPane[] = L"\uE89F";
constexpr wchar_t kGlyphMore[] = L"\uE712";
constexpr wchar_t kGlyphDetailsPane[] = L"\uE8A1";
constexpr wchar_t kGlyphViewDetails[] = L"\uEA37";
constexpr wchar_t kGlyphViewLargeIcons[] = L"\uF0E2";
constexpr wchar_t kGlyphHome[] = L"\uE80F";
constexpr wchar_t kGlyphGallery[] = L"\uEB9F";
constexpr wchar_t kGlyphThisPc[] = L"\uE7F4";
constexpr wchar_t kGlyphFolder[] = L"\uE8B7";
constexpr wchar_t kGlyphStorage[] = L"\uE9D9";

class ScopedTextAlignment {
public:
    ScopedTextAlignment(IDWriteTextFormat* format, DWRITE_TEXT_ALIGNMENT alignment)
        : format_(format), previous_(format != nullptr ? format->GetTextAlignment() : DWRITE_TEXT_ALIGNMENT_LEADING) {
        if (format_ != nullptr && previous_ != alignment) {
            format_->SetTextAlignment(alignment);
            changed_ = true;
        }
    }

    ~ScopedTextAlignment() {
        if (changed_ && format_ != nullptr) {
            format_->SetTextAlignment(previous_);
        }
    }

    ScopedTextAlignment(const ScopedTextAlignment&) = delete;
    ScopedTextAlignment& operator=(const ScopedTextAlignment&) = delete;

private:
    IDWriteTextFormat* format_ = nullptr;
    DWRITE_TEXT_ALIGNMENT previous_ = DWRITE_TEXT_ALIGNMENT_LEADING;
    bool changed_ = false;
};

D2D1_COLOR_F CompositeOver(D2D1_COLOR_F fg, D2D1_COLOR_F bg) noexcept {
    const float a = std::clamp(fg.a, 0.0f, 1.0f);
    const float inv = 1.0f - a;
    return D2D1::ColorF(
        fg.r * a + bg.r * inv,
        fg.g * a + bg.g * inv,
        fg.b * a + bg.b * inv,
        1.0f);
}

const wchar_t* ViewKindGlyph(ExplorerViewKind kind) noexcept {
    switch (kind) {
        case ExplorerViewKind::Home: return kGlyphHome;
        case ExplorerViewKind::Gallery: return kGlyphGallery;
        case ExplorerViewKind::ThisPc: return kGlyphThisPc;
        case ExplorerViewKind::Folder: return kGlyphFolder;
        case ExplorerViewKind::Search: return kGlyphSearch;
        case ExplorerViewKind::DiskMap:
        case ExplorerViewKind::StorageAnalysis: return kGlyphStorage;
    }
    return kGlyphFolder;
}

bool EqualsIgnoreCase(const std::wstring& a, const wchar_t* b) noexcept {
    if (b == nullptr) {
        return a.empty();
    }
    return _wcsicmp(a.c_str(), b) == 0;
}

std::wstring TrimWhitespace(std::wstring text) {
    auto isSpace = [](wchar_t ch) noexcept {
        return ch == L' ' || ch == L'\t' || ch == L'\r' || ch == L'\n';
    };
    size_t start = 0;
    while (start < text.size() && isSpace(text[start])) {
        ++start;
    }
    size_t end = text.size();
    while (end > start && isSpace(text[end - 1])) {
        --end;
    }
    return text.substr(start, end - start);
}

std::wstring ReadEditWindowText(HWND hwnd) {
    if (hwnd == nullptr || !IsWindow(hwnd)) {
        return {};
    }
    const int length = GetWindowTextLengthW(hwnd);
    if (length <= 0) {
        return {};
    }
    std::wstring text(static_cast<size_t>(length) + 1, L'\0');
    const int copied = GetWindowTextW(hwnd, text.data(), length + 1);
    text.resize(copied > 0 ? static_cast<size_t>(copied) : 0);
    return text;
}

std::wstring FormatWithCommas(uint64_t value) {
    std::wstring digits = std::to_wstring(value);
    if (digits.size() <= 3) {
        return digits;
    }
    std::wstring out;
    out.reserve(digits.size() + digits.size() / 3);
    const size_t firstGroup = digits.size() % 3;
    for (size_t i = 0; i < digits.size(); ++i) {
        if (i > 0 && (i >= firstGroup) && ((i - firstGroup) % 3 == 0)) {
            out.push_back(L',');
        }
        out.push_back(digits[i]);
    }
    return out;
}

std::wstring FormatCompactBytes(uint64_t bytes) {
    static constexpr const wchar_t* kUnits[] = {L"B", L"KB", L"MB", L"GB", L"TB"};
    double value = static_cast<double>(bytes);
    size_t unit = 0;
    while (value >= 1024.0 && unit < 4) {
        value /= 1024.0;
        ++unit;
    }
    wchar_t buf[64]{};
    if (unit == 0) {
        swprintf_s(buf, L"%llu B", static_cast<unsigned long long>(bytes));
    } else if (value >= 100.0) {
        swprintf_s(buf, L"%.0f %s", value, kUnits[unit]);
    } else if (value >= 10.0) {
        swprintf_s(buf, L"%.1f %s", value, kUnits[unit]);
    } else {
        swprintf_s(buf, L"%.2f %s", value, kUnits[unit]);
    }
    return std::wstring(buf);
}

std::wstring FormatDriveLabel(wchar_t driveLetter) {
    const wchar_t upper = static_cast<wchar_t>(std::towupper(driveLetter));
    if (upper == L'C') {
        return L"Local Disk (C:)";
    }
    std::wstring label;
    label.push_back(upper);
    label.push_back(L':');
    return label;
}

void DrawTopRoundedTab(ID2D1DeviceContext* ctx, const D2D1_RECT_F& rect, float radius, ID2D1Brush* brush) {
    if (ctx == nullptr || brush == nullptr || RectWidth(rect) <= 0.0f || RectHeight(rect) <= 0.0f) {
        return;
    }
    ctx->PushAxisAlignedClip(rect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    const D2D1_RECT_F extended = D2D1::RectF(rect.left, rect.top, rect.right, rect.bottom + radius);
    UiFillRoundedRect(ctx, extended, brush, radius);
    ctx->PopAxisAlignedClip();
}

void DrawBottomAccentBar(ID2D1DeviceContext* ctx, const D2D1_RECT_F& rect, float radius, ID2D1Brush* brush) {
    if (ctx == nullptr || brush == nullptr || RectWidth(rect) <= 0.0f || RectHeight(rect) <= 0.0f) {
        return;
    }
    const D2D1_RECT_F clip = D2D1::RectF(rect.left, rect.bottom - 2.0f, rect.right, rect.bottom);
    ctx->PushAxisAlignedClip(clip, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    UiFillRoundedRect(ctx, rect, brush, radius);
    ctx->PopAxisAlignedClip();
}

void DrawVerticalDivider(ID2D1DeviceContext* ctx, float x, float centerY, float height, ID2D1Brush* brush) {
    if (ctx == nullptr || brush == nullptr) {
        return;
    }
    const float half = height * 0.5f;
    const float snappedX = std::floor(x) + 0.5f;
    ctx->DrawLine(D2D1::Point2F(snappedX, centerY - half), D2D1::Point2F(snappedX, centerY + half), brush, 1.0f);
}

void DrawHorizontalHairline(ID2D1DeviceContext* ctx, float left, float right, float y, ID2D1Brush* brush) {
    if (ctx == nullptr || brush == nullptr || right <= left) {
        return;
    }
    const float snappedY = std::floor(y) + 0.5f;
    ctx->DrawLine(D2D1::Point2F(left, snappedY), D2D1::Point2F(right, snappedY), brush, 1.0f);
}

void ApplyControlWindowTheme(HWND hwnd, const wchar_t* subAppName) {
    if (hwnd == nullptr || !IsWindow(hwnd)) {
        return;
    }
    static HMODULE uxtheme = LoadLibraryExW(L"uxtheme.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (uxtheme == nullptr) {
        return;
    }
    using SetWindowThemeFn = HRESULT(WINAPI*)(HWND, LPCWSTR, LPCWSTR);
    auto setTheme = reinterpret_cast<SetWindowThemeFn>(GetProcAddress(uxtheme, "SetWindowTheme"));
    if (setTheme != nullptr) {
        setTheme(hwnd, subAppName, nullptr);
    }
}

void HandleCtrlBackspace(HWND hwnd) {
    DWORD start = 0;
    DWORD end = 0;
    SendMessageW(hwnd, EM_GETSEL, reinterpret_cast<WPARAM>(&start), reinterpret_cast<LPARAM>(&end));
    if (end > start) {
        SendMessageW(hwnd, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L""));
        return;
    }
    if (start == 0) {
        return;
    }
    const std::wstring text = ReadEditWindowText(hwnd);
    size_t pos = (std::min)(static_cast<size_t>(start), text.size());
    while (pos > 0 && std::iswspace(text[pos - 1])) {
        --pos;
    }
    while (pos > 0 && !std::iswspace(text[pos - 1]) && text[pos - 1] != L'\\' && text[pos - 1] != L'/') {
        --pos;
    }
    SendMessageW(hwnd, EM_SETSEL, static_cast<WPARAM>(pos), static_cast<LPARAM>(start));
    SendMessageW(hwnd, EM_REPLACESEL, TRUE, reinterpret_cast<LPARAM>(L""));
}

} // namespace

ExplorerChrome::ExplorerChrome() {
    filterChips_ = {
        {L"Folders", L"folders", SearchChipCategory::Type},
        {L"Images", L"images", SearchChipCategory::Type},
        {L"Videos", L"videos", SearchChipCategory::Type},
        {L"Docs", L"docs", SearchChipCategory::Type},
        {L"Code", L"code", SearchChipCategory::Type},
        {L"Archives", L"archives", SearchChipCategory::Type},
        {L">10 MB", L">10mb", SearchChipCategory::Size},
        {L">100 MB", L">100mb", SearchChipCategory::Size},
        {L"Today", L"today", SearchChipCategory::Date},
        {L"This Week", L"thisweek", SearchChipCategory::Date},
    };
    dark_ = gUiDarkTheme;
    const UiTheme theme = GetUiTheme(dark_);
    editActiveD2DColor_ = CompositeOver(theme.inputActiveBg, theme.micaPlateOpaque);
    editRestD2DColor_ = CompositeOver(theme.controlFill, theme.micaPlateOpaque);
    editActiveBgColor_ = ToColorRef(editActiveD2DColor_);
    editRestBgColor_ = ToColorRef(editRestD2DColor_);
    editTextColor_ = ToColorRef(theme.text);
    editPlaceholderColor_ = ToColorRef(theme.searchPlaceholder);
}

ExplorerChrome::~ExplorerChrome() {
    Shutdown();
}

void ExplorerChrome::SetCallbacks(Callbacks callbacks) {
    callbacks_ = std::move(callbacks);
}

void ExplorerChrome::Initialize(HWND owner) {
    if (owner_ == owner && addressEdit_ != nullptr && searchEdit_ != nullptr) {
        return;
    }
    Shutdown();
    owner_ = owner;
    if (owner_ == nullptr || !IsWindow(owner_)) {
        return;
    }

    dpiScale_ = UiDpiScaleForWindow(owner_);
    HINSTANCE instance = reinterpret_cast<HINSTANCE>(GetWindowLongPtrW(owner_, GWLP_HINSTANCE));

    addressEdit_ = CreateWindowExW(
        0,
        L"EDIT",
        L"",
        WS_CHILD | ES_LEFT | ES_AUTOHSCROLL,
        0, 0, 10, 10,
        owner_,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kAddressEditControlId)),
        instance,
        nullptr);

    searchEdit_ = CreateWindowExW(
        0,
        L"EDIT",
        L"",
        WS_CHILD | WS_VISIBLE | ES_LEFT | ES_AUTOHSCROLL,
        0, 0, 10, 10,
        owner_,
        reinterpret_cast<HMENU>(static_cast<INT_PTR>(kSearchEditControlId)),
        instance,
        nullptr);

    if (addressEdit_ != nullptr) {
        SetWindowSubclass(addressEdit_, &ExplorerChrome::AddressEditSubclassProc,
                          kAddressSubclassId, reinterpret_cast<DWORD_PTR>(this));
    }
    if (searchEdit_ != nullptr) {
        SetWindowSubclass(searchEdit_, &ExplorerChrome::SearchEditSubclassProc,
                          kSearchSubclassId, reinterpret_cast<DWORD_PTR>(this));
    }

    RecreateEditFont();
    ApplyTheme(dark_);
    PositionNativeEdits();
}

void ExplorerChrome::Shutdown() {
    if (addressEdit_ != nullptr && IsWindow(addressEdit_)) {
        RemoveWindowSubclass(addressEdit_, &ExplorerChrome::AddressEditSubclassProc, kAddressSubclassId);
        DestroyWindow(addressEdit_);
    }
    addressEdit_ = nullptr;

    if (searchEdit_ != nullptr && IsWindow(searchEdit_)) {
        RemoveWindowSubclass(searchEdit_, &ExplorerChrome::SearchEditSubclassProc, kSearchSubclassId);
        DestroyWindow(searchEdit_);
    }
    searchEdit_ = nullptr;

    DestroyGdiResources();
    owner_ = nullptr;
    addressEditing_ = false;
    searchFocused_ = false;
    tabDragCandidate_ = false;
    draggingTab_ = false;
    hovered_ = {};
    pressed_ = {};
}

void ExplorerChrome::DestroyGdiResources() {
    if (editFont_ != nullptr) {
        DeleteObject(editFont_);
        editFont_ = nullptr;
    }
    editFontDpiScale_ = 0.0f;

    if (editActiveBrush_ != nullptr) {
        DeleteObject(editActiveBrush_);
        editActiveBrush_ = nullptr;
    }
    if (editRestBrush_ != nullptr) {
        DeleteObject(editRestBrush_);
        editRestBrush_ = nullptr;
    }
}

void ExplorerChrome::RecreateEditFont() {
    if (editFont_ != nullptr && std::abs(editFontDpiScale_ - dpiScale_) <= 0.001f) {
        return;
    }
    if (editFont_ != nullptr) {
        DeleteObject(editFont_);
        editFont_ = nullptr;
    }

    const int fontHeightPx = -static_cast<int>(std::lround(UiMetrics::kFontSizeBody * dpiScale_));
    editFont_ = CreateFontW(
        fontHeightPx,
        0, 0, 0,
        FW_NORMAL,
        FALSE, FALSE, FALSE,
        DEFAULT_CHARSET,
        OUT_DEFAULT_PRECIS,
        CLIP_DEFAULT_PRECIS,
        CLEARTYPE_QUALITY,
        DEFAULT_PITCH | FF_DONTCARE,
        ResolveUiTextFontFamily());
    editFontDpiScale_ = dpiScale_;

    editFontHeightPx_ = static_cast<int>(std::lround(18.0f * dpiScale_));
    if (owner_ != nullptr && editFont_ != nullptr) {
        HDC hdc = GetDC(owner_);
        if (hdc != nullptr) {
            HGDIOBJ oldFont = SelectObject(hdc, editFont_);
            TEXTMETRICW tm{};
            if (GetTextMetricsW(hdc, &tm) && tm.tmHeight > 0) {
                editFontHeightPx_ = static_cast<int>(tm.tmHeight) + 2;
            }
            SelectObject(hdc, oldFont);
            ReleaseDC(owner_, hdc);
        }
    }

    if (addressEdit_ != nullptr && IsWindow(addressEdit_)) {
        SendMessageW(addressEdit_, WM_SETFONT, reinterpret_cast<WPARAM>(editFont_), TRUE);
        SendMessageW(addressEdit_, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(2, 2));
    }
    if (searchEdit_ != nullptr && IsWindow(searchEdit_)) {
        SendMessageW(searchEdit_, WM_SETFONT, reinterpret_cast<WPARAM>(editFont_), TRUE);
        SendMessageW(searchEdit_, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(2, 2));
    }
}

void ExplorerChrome::RecreateThemeBrushes() {
    if (editActiveBrush_ != nullptr) {
        DeleteObject(editActiveBrush_);
        editActiveBrush_ = nullptr;
    }
    if (editRestBrush_ != nullptr) {
        DeleteObject(editRestBrush_);
        editRestBrush_ = nullptr;
    }

    if (UiSystemHighContrast()) {
        editActiveBgColor_ = GetSysColor(COLOR_WINDOW);
        editRestBgColor_ = GetSysColor(COLOR_WINDOW);
        editTextColor_ = GetSysColor(COLOR_WINDOWTEXT);
        editPlaceholderColor_ = GetSysColor(COLOR_GRAYTEXT);
        editActiveD2DColor_ = ToD2DColor(editActiveBgColor_);
        editRestD2DColor_ = ToD2DColor(editRestBgColor_);
    } else {
        const UiTheme theme = GetUiTheme(dark_);
        editActiveD2DColor_ = CompositeOver(theme.inputActiveBg, theme.micaPlateOpaque);
        editRestD2DColor_ = CompositeOver(theme.controlFill, theme.micaPlateOpaque);
        editActiveBgColor_ = ToColorRef(editActiveD2DColor_);
        editRestBgColor_ = ToColorRef(editRestD2DColor_);
        editTextColor_ = ToColorRef(theme.text);
        editPlaceholderColor_ = ToColorRef(theme.searchPlaceholder);
    }

    editActiveBrush_ = CreateSolidBrush(editActiveBgColor_);
    editRestBrush_ = CreateSolidBrush(editRestBgColor_);
}

void ExplorerChrome::ApplyTheme(bool dark) {
    dark_ = dark;
    RecreateThemeBrushes();

    const wchar_t* editTheme = dark_ ? L"DarkMode_CFD" : L"";
    if (addressEdit_ != nullptr && IsWindow(addressEdit_)) {
        ApplyControlWindowTheme(addressEdit_, editTheme);
        InvalidateRect(addressEdit_, nullptr, TRUE);
    }
    if (searchEdit_ != nullptr && IsWindow(searchEdit_)) {
        ApplyControlWindowTheme(searchEdit_, editTheme);
        InvalidateRect(searchEdit_, nullptr, TRUE);
    }
}

HBRUSH ExplorerChrome::HandleCtlColorEdit(HDC hdc, HWND control) {
    if (hdc == nullptr) {
        return nullptr;
    }
    if (control == addressEdit_) {
        if (editActiveBrush_ == nullptr) {
            RecreateThemeBrushes();
        }
        SetTextColor(hdc, editTextColor_);
        SetBkColor(hdc, editActiveBgColor_);
        SetBkMode(hdc, OPAQUE);
        return editActiveBrush_;
    }
    if (control == searchEdit_) {
        if (editActiveBrush_ == nullptr || editRestBrush_ == nullptr) {
            RecreateThemeBrushes();
        }
        const bool active = searchFocused_;
        SetTextColor(hdc, editTextColor_);
        SetBkColor(hdc, active ? editActiveBgColor_ : editRestBgColor_);
        SetBkMode(hdc, OPAQUE);
        return active ? editActiveBrush_ : editRestBrush_;
    }
    return nullptr;
}

bool ExplorerChrome::HandleCommand(WPARAM wParam, LPARAM lParam) {
    const int controlId = LOWORD(wParam);
    const int notifyCode = HIWORD(wParam);
    const HWND control = reinterpret_cast<HWND>(lParam);

    if ((control != nullptr && control == searchEdit_) || controlId == kSearchEditControlId) {
        if (notifyCode == EN_CHANGE) {
            const std::wstring text = SearchText();
            const bool nowHasText = !text.empty();
            const bool clearVisibilityChanged = (nowHasText != hasSearchText_);
            hasSearchText_ = nowHasText;
            if (clearVisibilityChanged) {
                PositionNativeEdits();
            }
            RequestRepaint();
            if (!suppressSearchNotify_ && callbacks_.onSearchTextChanged) {
                callbacks_.onSearchTextChanged(text);
            }
            return true;
        }
        return false;
    }

    if ((control != nullptr && control == addressEdit_) || controlId == kAddressEditControlId) {
        if (notifyCode == EN_KILLFOCUS && addressEditing_) {
            CancelAddressEdit(false);
            return true;
        }
        return false;
    }

    return false;
}

void ExplorerChrome::FocusAddressBar(const std::wstring& currentPath) {
    if (addressEdit_ == nullptr || !IsWindow(addressEdit_)) {
        return;
    }
    addressEditing_ = true;
    const std::wstring displayPath = StripDisplayPathPrefix(currentPath);
    SetWindowTextW(addressEdit_, displayPath.c_str());
    PositionNativeEdits();
    ShowWindow(addressEdit_, SW_SHOW);
    SetFocus(addressEdit_);
    SendMessageW(addressEdit_, EM_SETSEL, 0, -1);
    InvalidateRect(addressEdit_, nullptr, TRUE);
    RequestRepaint();
}

void ExplorerChrome::CancelAddressEdit(bool restoreOwnerFocus) {
    if (!addressEditing_) {
        return;
    }
    addressEditing_ = false;
    if (addressEdit_ != nullptr && IsWindow(addressEdit_)) {
        ShowWindow(addressEdit_, SW_HIDE);
    }
    if (restoreOwnerFocus && owner_ != nullptr && IsWindow(owner_)) {
        SetFocus(owner_);
    }
    RequestRepaint();
}

void ExplorerChrome::FocusSearchBox(bool selectAll) {
    if (searchEdit_ == nullptr || !IsWindow(searchEdit_)) {
        return;
    }
    if (addressEditing_) {
        CancelAddressEdit(false);
    }
    if (!IsWindowVisible(searchEdit_)) {
        ShowWindow(searchEdit_, SW_SHOW);
    }
    SetFocus(searchEdit_);
    if (selectAll) {
        SendMessageW(searchEdit_, EM_SETSEL, 0, -1);
    } else {
        const int len = GetWindowTextLengthW(searchEdit_);
        SendMessageW(searchEdit_, EM_SETSEL, static_cast<WPARAM>(len), static_cast<LPARAM>(len));
    }
    RequestRepaint();
}

void ExplorerChrome::SetSearchText(const std::wstring& text, bool notify) {
    if (searchEdit_ == nullptr || !IsWindow(searchEdit_)) {
        return;
    }
    const std::wstring current = ReadEditWindowText(searchEdit_);
    hasSearchText_ = !text.empty();
    if (current != text) {
        const bool prevSuppress = suppressSearchNotify_;
        suppressSearchNotify_ = !notify;
        SetWindowTextW(searchEdit_, text.c_str());
        suppressSearchNotify_ = prevSuppress;
    } else if (notify && callbacks_.onSearchTextChanged) {
        callbacks_.onSearchTextChanged(text);
    }
    PositionNativeEdits();
    InvalidateRect(searchEdit_, nullptr, TRUE);
    RequestRepaint();
}

std::wstring ExplorerChrome::SearchText() const {
    return ReadEditWindowText(searchEdit_);
}

void ExplorerChrome::UpdateLayout(const ExplorerShellRects& rects, float dpiScale) {
    lastRects_ = rects;
    dpiScale_ = dpiScale > 0.0f ? dpiScale : 1.0f;
    RecreateEditFont();
    UpdateNavBarGeometry(rects.navBar);
    UpdateCommandBarGeometry(rects.commandBar);
    LayoutBreadcrumbs();
    PositionNativeEdits();
}

void ExplorerChrome::PositionNativeEdits() {
    if (owner_ == nullptr || !IsWindow(owner_)) {
        return;
    }

    auto toPx = [this](float dip) noexcept -> int {
        return static_cast<int>(std::lround(dip * dpiScale_));
    };

    DeferredWindowPosBatch batch(2);

    if (addressEdit_ != nullptr && IsWindow(addressEdit_)) {
        const float boxW = RectWidth(addressBarRect_);
        const float boxH = RectHeight(addressBarRect_);
        if (addressEditing_ && boxW > 24.0f && boxH > 8.0f) {
            const int x = toPx(addressBarRect_.left + 8.0f);
            const int rightPx = toPx(addressBarRect_.right - 8.0f);
            const int w = (std::max)(rightPx - x, 10);
            const int boxTopPx = toPx(addressBarRect_.top);
            const int boxHeightPx = (std::max)(toPx(addressBarRect_.bottom) - boxTopPx, 1);
            const int h = std::clamp(editFontHeightPx_, 12, (std::max)(boxHeightPx - 4, 12));
            const int y = boxTopPx + (std::max)((boxHeightPx - h) / 2, 1);
            batch.Add(addressEdit_, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        } else {
            batch.Add(addressEdit_, 0, 0, 0, 0, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_HIDEWINDOW);
        }
    }

    if (searchEdit_ != nullptr && IsWindow(searchEdit_)) {
        const float boxW = RectWidth(searchBoxRect_);
        const float boxH = RectHeight(searchBoxRect_);
        const float rightInset = hasSearchText_ ? 54.0f : 32.0f;
        const float availW = boxW - 10.0f - rightInset;
        if (availW > 24.0f && boxH > 8.0f) {
            const int x = toPx(searchBoxRect_.left + 10.0f);
            const int rightPx = toPx(searchBoxRect_.right - rightInset);
            const int w = (std::max)(rightPx - x, 16);
            const int boxTopPx = toPx(searchBoxRect_.top);
            const int boxHeightPx = (std::max)(toPx(searchBoxRect_.bottom) - boxTopPx, 1);
            const int h = std::clamp(editFontHeightPx_, 12, (std::max)(boxHeightPx - 4, 12));
            const int y = boxTopPx + (std::max)((boxHeightPx - h) / 2, 1);
            batch.Add(searchEdit_, x, y, w, h, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
        } else {
            batch.Add(searchEdit_, 0, 0, 0, 0, SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOMOVE | SWP_NOSIZE | SWP_HIDEWINDOW);
        }
    }

    batch.Commit();
}

void ExplorerChrome::RequestRepaint() {
    if (callbacks_.onRequestRepaint) {
        callbacks_.onRequestRepaint();
    } else if (owner_ != nullptr && IsWindow(owner_)) {
        InvalidateRect(owner_, nullptr, FALSE);
    }
}

LRESULT CALLBACK ExplorerChrome::AddressEditSubclassProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
    UINT_PTR uIdSubclass, DWORD_PTR dwRefData) {
    auto* self = reinterpret_cast<ExplorerChrome*>(dwRefData);
    switch (msg) {
        case WM_KEYDOWN: {
            if (wParam == VK_RETURN) {
                const std::wstring text = TrimWhitespace(ReadEditWindowText(hwnd));
                if (self != nullptr) {
                    self->CancelAddressEdit(true);
                    if (!text.empty() && self->callbacks_.onNavigatePath) {
                        self->callbacks_.onNavigatePath(text);
                    }
                }
                return 0;
            }
            if (wParam == VK_ESCAPE) {
                if (self != nullptr) {
                    self->CancelAddressEdit(true);
                }
                return 0;
            }
            if (wParam == 'A' && (GetKeyState(VK_CONTROL) & 0x8000) != 0) {
                SendMessageW(hwnd, EM_SETSEL, 0, -1);
                return 0;
            }
            break;
        }
        case WM_CHAR: {
            if (wParam == VK_RETURN || wParam == VK_ESCAPE || wParam == 0x01) {
                return 0;
            }
            if (wParam == 0x7F) {
                HandleCtrlBackspace(hwnd);
                return 0;
            }
            break;
        }
        case WM_KILLFOCUS: {
            const LRESULT result = DefSubclassProc(hwnd, msg, wParam, lParam);
            if (self != nullptr && self->addressEditing_) {
                self->CancelAddressEdit(false);
            }
            return result;
        }
        case WM_NCDESTROY: {
            RemoveWindowSubclass(hwnd, &ExplorerChrome::AddressEditSubclassProc, uIdSubclass);
            if (self != nullptr && self->addressEdit_ == hwnd) {
                self->addressEdit_ = nullptr;
                self->addressEditing_ = false;
            }
            break;
        }
        default:
            break;
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

LRESULT CALLBACK ExplorerChrome::SearchEditSubclassProc(
    HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam,
    UINT_PTR uIdSubclass, DWORD_PTR dwRefData) {
    auto* self = reinterpret_cast<ExplorerChrome*>(dwRefData);
    switch (msg) {
        case WM_KEYDOWN: {
            if (wParam == VK_RETURN) {
                if (self != nullptr && self->callbacks_.onSearchSubmit) {
                    self->callbacks_.onSearchSubmit();
                }
                return 0;
            }
            if (wParam == VK_DOWN) {
                if (self != nullptr && self->callbacks_.onSearchFocusResults) {
                    self->callbacks_.onSearchFocusResults();
                }
                return 0;
            }
            if (wParam == VK_ESCAPE) {
                if (self != nullptr) {
                    if (!self->SearchText().empty()) {
                        self->SetSearchText(L"", false);
                        if (self->callbacks_.onSearchClear) {
                            self->callbacks_.onSearchClear();
                        }
                    } else if (self->owner_ != nullptr && IsWindow(self->owner_)) {
                        SetFocus(self->owner_);
                    }
                    self->RequestRepaint();
                }
                return 0;
            }
            if (wParam == 'A' && (GetKeyState(VK_CONTROL) & 0x8000) != 0) {
                SendMessageW(hwnd, EM_SETSEL, 0, -1);
                return 0;
            }
            break;
        }
        case WM_CHAR: {
            if (wParam == VK_RETURN || wParam == VK_ESCAPE || wParam == 0x01) {
                return 0;
            }
            if (wParam == 0x7F) {
                HandleCtrlBackspace(hwnd);
                return 0;
            }
            break;
        }
        case WM_SETFOCUS: {
            const LRESULT result = DefSubclassProc(hwnd, msg, wParam, lParam);
            if (self != nullptr) {
                self->searchFocused_ = true;
                InvalidateRect(hwnd, nullptr, TRUE);
                self->RequestRepaint();
            }
            return result;
        }
        case WM_KILLFOCUS: {
            const LRESULT result = DefSubclassProc(hwnd, msg, wParam, lParam);
            if (self != nullptr) {
                self->searchFocused_ = false;
                InvalidateRect(hwnd, nullptr, TRUE);
                self->RequestRepaint();
            }
            return result;
        }
        case WM_PAINT: {
            const LRESULT result = DefSubclassProc(hwnd, msg, wParam, lParam);
            if (self != nullptr && !self->searchFocused_ &&
                GetWindowTextLengthW(hwnd) == 0 && !self->searchPlaceholder_.empty()) {
                HDC hdc = GetDC(hwnd);
                if (hdc != nullptr) {
                    RECT rc{};
                    GetClientRect(hwnd, &rc);
                    rc.left += 2;
                    HGDIOBJ oldFont = self->editFont_ != nullptr ? SelectObject(hdc, self->editFont_) : nullptr;
                    SetBkMode(hdc, TRANSPARENT);
                    SetTextColor(hdc, self->editPlaceholderColor_);
                    DrawTextW(hdc, self->searchPlaceholder_.c_str(),
                              static_cast<int>(self->searchPlaceholder_.size()),
                              &rc, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS | DT_NOPREFIX);
                    if (oldFont != nullptr) {
                        SelectObject(hdc, oldFont);
                    }
                    ReleaseDC(hwnd, hdc);
                }
            }
            return result;
        }
        case WM_NCDESTROY: {
            RemoveWindowSubclass(hwnd, &ExplorerChrome::SearchEditSubclassProc, uIdSubclass);
            if (self != nullptr && self->searchEdit_ == hwnd) {
                self->searchEdit_ = nullptr;
                self->searchFocused_ = false;
            }
            break;
        }
        default:
            break;
    }
    return DefSubclassProc(hwnd, msg, wParam, lParam);
}

LRESULT ExplorerChrome::HitTestNonClient(float clientXDip, float clientYDip,
                                         const ExplorerShellRects& rects, bool maximized) const {
    if (clientYDip < rects.tabBar.top || clientYDip >= rects.tabBar.bottom ||
        clientXDip < rects.tabBar.left || clientXDip >= rects.tabBar.right) {
        return HTCLIENT;
    }

    const D2D1_RECT_F closeRect = D2D1::RectF(
        rects.tabBar.right - kCaptionButtonWidth, rects.tabBar.top,
        rects.tabBar.right, rects.tabBar.bottom);
    const D2D1_RECT_F maxRect = D2D1::RectF(
        closeRect.left - kCaptionButtonWidth, rects.tabBar.top,
        closeRect.left, rects.tabBar.bottom);
    const D2D1_RECT_F minRect = D2D1::RectF(
        maxRect.left - kCaptionButtonWidth, rects.tabBar.top,
        maxRect.left, rects.tabBar.bottom);

    if (RectContainsPoint(maxRect, clientXDip, clientYDip)) {
        return HTMAXBUTTON;
    }
    if (RectContainsPoint(minRect, clientXDip, clientYDip) ||
        RectContainsPoint(closeRect, clientXDip, clientYDip)) {
        return HTCLIENT;
    }

    const float tabTop = rects.tabBar.top + (maximized ? 2.0f : 8.0f);
    if (clientYDip >= tabTop) {
        for (const auto& tab : tabLayouts_) {
            if (RectContainsPoint(tab.rect, clientXDip, clientYDip)) {
                return HTCLIENT;
            }
        }
        if (RectContainsPoint(newTabRect_, clientXDip, clientYDip)) {
            return HTCLIENT;
        }
    }

    return HTCAPTION;
}

void ExplorerChrome::SetMaximizeHovered(bool hovered) {
    if (maximizeHovered_ != hovered) {
        maximizeHovered_ = hovered;
        RequestRepaint();
    }
}

void ExplorerChrome::SetMaximizePressed(bool pressed) {
    if (maximizePressed_ != pressed) {
        maximizePressed_ = pressed;
        RequestRepaint();
    }
}

void ExplorerChrome::UpdateTabBarGeometry(const D2D1_RECT_F& tabBarRect,
                                          const std::vector<ExplorerTabInfo>& tabs,
                                          bool maximized) {
    const size_t tabCount = tabs.size();
    captionCloseRect_ = D2D1::RectF(
        tabBarRect.right - kCaptionButtonWidth, tabBarRect.top,
        tabBarRect.right, tabBarRect.bottom);
    captionMaxRect_ = D2D1::RectF(
        captionCloseRect_.left - kCaptionButtonWidth, tabBarRect.top,
        captionCloseRect_.left, tabBarRect.bottom);
    captionMinRect_ = D2D1::RectF(
        captionMaxRect_.left - kCaptionButtonWidth, tabBarRect.top,
        captionMaxRect_.left, tabBarRect.bottom);

    tabStripLeftDip_ = tabBarRect.left + kTabStripLeftPad;
    tabStripTopDip_ = tabBarRect.top + (maximized ? 2.0f : 8.0f);
    const float tabBottom = tabBarRect.bottom;
    const float tabCenterY = (tabStripTopDip_ + tabBottom) * 0.5f;

    const float maxStripRight = (std::max)(captionMinRect_.left - kTabDragReserve, tabStripLeftDip_ + kTabNewButtonWidth);
    const float availForTabs = (std::max)(maxStripRight - tabStripLeftDip_ - (4.0f + kTabNewButtonWidth), 0.0f);

    tabLayouts_.clear();
    tabLayouts_.reserve(tabCount);

    float x = tabStripLeftDip_;
    if (tabCount > 0 && availForTabs > 0.0f) {
        float tabWidth = availForTabs / static_cast<float>(tabCount);
        tabWidth = (std::min)(tabWidth, 240.0f);
        if (tabWidth < 48.0f && availForTabs >= 48.0f) {
            tabWidth = (std::max)(availForTabs / static_cast<float>(tabCount), 36.0f);
        }

        for (size_t i = 0; i < tabCount; ++i) {
            TabLayoutItem item{};
            item.rect = D2D1::RectF(x, tabStripTopDip_, x + tabWidth, tabBottom);
            item.showClose = (tabWidth >= 72.0f || tabs[i].active) && (tabWidth >= 54.0f);
            item.closeRect = D2D1::RectF(
                item.rect.right - 28.0f, tabCenterY - 12.0f,
                item.rect.right - 4.0f, tabCenterY + 12.0f);
            tabLayouts_.push_back(item);
            x += tabWidth;
        }
    }

    const float newLeft = x + (tabCount > 0 ? 4.0f : 0.0f);
    const float newTop = tabCenterY - kTabNewButtonHeight * 0.5f;
    newTabRect_ = D2D1::RectF(newLeft, newTop, newLeft + kTabNewButtonWidth, newTop + kTabNewButtonHeight);
    tabStripRightDip_ = newTabRect_.right;
}

void ExplorerChrome::UpdateNavBarGeometry(const D2D1_RECT_F& navRect) {
    const float centerY = (navRect.top + navRect.bottom) * 0.5f;
    const float btnTop = centerY - kNavButtonSize * 0.5f;
    const float btnBottom = btnTop + kNavButtonSize;

    float x = navRect.left + 8.0f;
    navBackRect_ = D2D1::RectF(x, btnTop, x + kNavButtonSize, btnBottom);
    x += kNavButtonSize + kNavButtonGap;
    navForwardRect_ = D2D1::RectF(x, btnTop, x + kNavButtonSize, btnBottom);
    x += kNavButtonSize + kNavButtonGap;
    navUpRect_ = D2D1::RectF(x, btnTop, x + kNavButtonSize, btnBottom);
    x += kNavButtonSize + kNavButtonGap;
    navRefreshRect_ = D2D1::RectF(x, btnTop, x + kNavButtonSize, btnBottom);
    x += kNavButtonSize + 8.0f;

    const float navW = RectWidth(navRect);
    float searchW = std::clamp(navW * 0.24f, 240.0f, 280.0f);
    if (navW < 700.0f) {
        searchW = std::clamp(navW * 0.30f, 160.0f, 240.0f);
    }

    const float fieldTop = centerY - kFieldHeight * 0.5f;
    const float fieldBottom = fieldTop + kFieldHeight;
    const float searchRight = navRect.right - 10.0f;
    const float searchLeft = (std::max)(x + 120.0f, searchRight - searchW);

    if (searchRight - searchLeft >= 120.0f) {
        searchBoxRect_ = D2D1::RectF(searchLeft, fieldTop, searchRight, fieldBottom);
        searchIconRect_ = D2D1::RectF(searchRight - 28.0f, fieldTop + 4.0f, searchRight - 4.0f, fieldBottom - 4.0f);
        searchClearRect_ = D2D1::RectF(searchRight - 52.0f, fieldTop + 5.0f, searchRight - 30.0f, fieldBottom - 5.0f);
        addressBarRect_ = D2D1::RectF(x, fieldTop, (std::max)(x, searchLeft - 10.0f), fieldBottom);
    } else {
        searchBoxRect_ = D2D1::RectF(searchRight, fieldTop, searchRight, fieldBottom);
        searchIconRect_ = {};
        searchClearRect_ = {};
        addressBarRect_ = D2D1::RectF(x, fieldTop, (std::max)(x, searchRight), fieldBottom);
    }
}

void ExplorerChrome::UpdateCommandBarGeometry(const D2D1_RECT_F& cmdRect) {
    const float centerY = (cmdRect.top + cmdRect.bottom) * 0.5f;
    const float top = centerY - kCmdButtonHeight * 0.5f;
    const float bottom = top + kCmdButtonHeight;
    const float totalW = RectWidth(cmdRect);

    cmdCompactLabels_ = (totalW < 740.0f);

    const float detailsW = cmdCompactLabels_ ? 36.0f : (10.0f + 16.0f + 6.0f + labelDetailsWidth_ + 10.0f);
    cmdDetailsRect_ = D2D1::RectF(cmdRect.right - 10.0f - detailsW, top, cmdRect.right - 10.0f, bottom);
    const float maxLeftRight = cmdDetailsRect_.left - 8.0f;

    auto place = [&](float& cursorX, float width) -> D2D1_RECT_F {
        if (cursorX + width > maxLeftRight) {
            return D2D1::RectF(0.0f, 0.0f, 0.0f, 0.0f);
        }
        const D2D1_RECT_F r = D2D1::RectF(cursorX, top, cursorX + width, bottom);
        cursorX += width + 2.0f;
        return r;
    };

    float x = cmdRect.left + 10.0f;
    const float newW = cmdCompactLabels_ ? 48.0f : (10.0f + 16.0f + 6.0f + labelNewWidth_ + 4.0f + 12.0f + 8.0f);
    cmdNewRect_ = place(x, newW);

    cmdDiv1X_ = (x + 4.0f < maxLeftRight) ? (x + 4.0f) : 0.0f;
    x += 10.0f;

    cmdCutRect_ = place(x, kCmdIconButtonWidth);
    cmdCopyRect_ = place(x, kCmdIconButtonWidth);
    cmdPasteRect_ = place(x, kCmdIconButtonWidth);
    cmdRenameRect_ = place(x, kCmdIconButtonWidth);
    cmdShareRect_ = place(x, kCmdIconButtonWidth);
    cmdDeleteRect_ = place(x, kCmdIconButtonWidth);

    cmdDiv2X_ = (x + 4.0f < maxLeftRight) ? (x + 4.0f) : 0.0f;
    x += 10.0f;

    const float sortW = cmdCompactLabels_ ? 46.0f : (10.0f + 16.0f + 6.0f + labelSortWidth_ + 4.0f + 12.0f + 8.0f);
    const float viewW = cmdCompactLabels_ ? 46.0f : (10.0f + 16.0f + 6.0f + labelViewWidth_ + 4.0f + 12.0f + 8.0f);
    cmdSortRect_ = place(x, sortW);
    cmdViewRect_ = place(x, viewW);
    cmdSplitRect_ = place(x, kCmdIconButtonWidth);
    cmdMoreRect_ = place(x, kCmdIconButtonWidth);
}

void ExplorerChrome::UpdateSearchStripGeometry(const D2D1_RECT_F& stripRect, bool active, float statsWidthDip) {
    searchStripVisible_ = active && RectHeight(stripRect) > 0.0f && RectWidth(stripRect) > 0.0f;
    if (!searchStripVisible_) {
        scopeContainerRect_ = {};
        scopeFolderRect_ = {};
        scopeEverywhereRect_ = {};
        searchStripClearRect_ = {};
        searchStripStatsRect_ = {};
        searchStripDivX_ = 0.0f;
        for (auto& chip : filterChips_) {
            chip.visible = false;
            chip.rect = {};
        }
        return;
    }

    const float centerY = (stripRect.top + stripRect.bottom) * 0.5f;
    const float scopeH = 26.0f;
    const float scopeTop = centerY - scopeH * 0.5f;
    const float scopeBottom = scopeTop + scopeH;

    // Right side: Clear button + stats summary
    const float clearW = 10.0f + 10.0f + 5.0f + labelClearWidth_ + 10.0f;
    searchStripClearRect_ = D2D1::RectF(
        stripRect.right - 10.0f - clearW, centerY - 12.0f,
        stripRect.right - 10.0f, centerY + 12.0f);
    const float statsW = (std::max)(statsWidthDip + 8.0f, 40.0f);
    searchStripStatsRect_ = D2D1::RectF(
        searchStripClearRect_.left - 8.0f - statsW, stripRect.top,
        searchStripClearRect_.left - 8.0f, stripRect.bottom);
    const float rightLimit = searchStripStatsRect_.left - 10.0f;

    // Left side: segmented scope toggle [ This Folder ] [ Everywhere ]
    float x = stripRect.left + 10.0f;
    const float folderSegW = labelScopeFolderWidth_ + 18.0f;
    const float everywhereSegW = labelScopeEverywhereWidth_ + 18.0f;
    scopeContainerRect_ = D2D1::RectF(x, scopeTop, x + folderSegW + everywhereSegW + 4.0f, scopeBottom);
    scopeFolderRect_ = D2D1::RectF(x + 2.0f, scopeTop + 2.0f, x + 2.0f + folderSegW, scopeBottom - 2.0f);
    scopeEverywhereRect_ = D2D1::RectF(scopeFolderRect_.right, scopeTop + 2.0f,
                                       scopeFolderRect_.right + everywhereSegW, scopeBottom - 2.0f);

    x = scopeContainerRect_.right + 8.0f;
    searchStripDivX_ = (x < rightLimit) ? x : 0.0f;
    x += 9.0f;

    const float chipTop = centerY - kChipHeight * 0.5f;
    const float chipBottom = chipTop + kChipHeight;
    for (auto& chip : filterChips_) {
        const float chipW = chip.textWidthDip + 20.0f;
        if (x + chipW <= rightLimit) {
            chip.rect = D2D1::RectF(x, chipTop, x + chipW, chipBottom);
            chip.visible = true;
            x += chipW + kChipGap;
        } else {
            chip.rect = {};
            chip.visible = false;
        }
    }
}

void ExplorerChrome::UpdateStatusBarGeometry(const D2D1_RECT_F& statusRect, float indexBadgeWidthDip) {
    const float centerY = (statusRect.top + statusRect.bottom) * 0.5f;
    const float toggleW = 26.0f;
    const float toggleH = 22.0f;
    const float toggleTop = centerY - toggleH * 0.5f;
    const float toggleBottom = toggleTop + toggleH;

    float right = statusRect.right - 8.0f;
    statusViewIconsRect_ = D2D1::RectF(right - toggleW, toggleTop, right, toggleBottom);
    right -= toggleW + 2.0f;
    statusViewDetailsRect_ = D2D1::RectF(right - toggleW, toggleTop, right, toggleBottom);
    right -= toggleW + 8.0f;

    statusDivX_ = right;
    right -= 9.0f;

    const float badgeH = 20.0f;
    const float badgeW = 10.0f + 6.0f + 6.0f + indexBadgeWidthDip + 10.0f;
    statusIndexBadgeRect_ = D2D1::RectF(
        right - badgeW, centerY - badgeH * 0.5f,
        right, centerY + badgeH * 0.5f);
}

float ExplorerChrome::MeasureTextWidth(IDWriteFactory* dwriteFactory, IDWriteTextFormat* format,
                                       const std::wstring& text) const {
    if (dwriteFactory == nullptr || format == nullptr || text.empty()) {
        return 0.0f;
    }
    Microsoft::WRL::ComPtr<IDWriteTextLayout> layout;
    if (FAILED(dwriteFactory->CreateTextLayout(
            text.c_str(), static_cast<UINT32>(text.size()), format, 4096.0f, 64.0f, &layout)) ||
        !layout) {
        return static_cast<float>(text.size()) * format->GetFontSize() * 0.55f;
    }
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics))) {
        return static_cast<float>(text.size()) * format->GetFontSize() * 0.55f;
    }
    return std::ceil(metrics.widthIncludingTrailingWhitespace);
}

void ExplorerChrome::EnsureStaticTextMetrics(Renderer& renderer) {
    IDWriteFactory* factory = renderer.DWriteFactory();
    if (factory == nullptr) {
        return;
    }
    if (staticMetricsMeasured_ && measuredFactory_ == factory) {
        return;
    }
    IDWriteTextFormat* bodyFormat = renderer.GetTextFormat(TextStyle::Body);
    IDWriteTextFormat* captionFormat = renderer.GetTextFormat(TextStyle::Caption);
    if (bodyFormat == nullptr || captionFormat == nullptr) {
        return;
    }

    labelNewWidth_ = MeasureTextWidth(factory, bodyFormat, L"New");
    labelSortWidth_ = MeasureTextWidth(factory, bodyFormat, L"Sort");
    labelViewWidth_ = MeasureTextWidth(factory, bodyFormat, L"View");
    labelDetailsWidth_ = MeasureTextWidth(factory, bodyFormat, L"Details");
    labelScopeFolderWidth_ = MeasureTextWidth(factory, captionFormat, L"This Folder");
    labelScopeEverywhereWidth_ = MeasureTextWidth(factory, captionFormat, L"Everywhere");
    labelClearWidth_ = MeasureTextWidth(factory, captionFormat, L"Clear");

    for (auto& chip : filterChips_) {
        chip.textWidthDip = MeasureTextWidth(factory, captionFormat, chip.label);
    }

    measuredFactory_ = factory;
    staticMetricsMeasured_ = true;
}

void ExplorerChrome::RebuildBreadcrumbs(IDWriteFactory* dwriteFactory, IDWriteTextFormat* bodyFormat,
                                        ExplorerViewKind viewKind, const std::wstring& currentPath) {
    if (breadcrumbsBuilt_ &&
        cachedBreadcrumbViewKind_ == viewKind &&
        cachedBreadcrumbPath_ == currentPath &&
        measuredFactory_ == dwriteFactory) {
        return;
    }

    cachedBreadcrumbViewKind_ = viewKind;
    cachedBreadcrumbPath_ = currentPath;
    breadcrumbsBuilt_ = true;
    breadcrumbs_.clear();

    auto addSeg = [&](std::wstring label, std::wstring targetPath, bool hasChevron) {
        BreadcrumbSegment seg{};
        seg.label = std::move(label);
        seg.targetPath = std::move(targetPath);
        seg.hasChevron = hasChevron;
        seg.textWidthDip = MeasureTextWidth(dwriteFactory, bodyFormat, seg.label);
        breadcrumbs_.push_back(std::move(seg));
    };

    const std::wstring stripped = StripDisplayPathPrefix(currentPath);

    if (viewKind == ExplorerViewKind::Home) {
        addSeg(L"Home", L"", false);
    } else if (viewKind == ExplorerViewKind::Gallery) {
        addSeg(L"Gallery", L"", false);
    } else if (viewKind == ExplorerViewKind::ThisPc) {
        addSeg(L"This PC", L"", true);
    } else if ((viewKind == ExplorerViewKind::DiskMap || viewKind == ExplorerViewKind::StorageAnalysis) &&
               stripped.empty()) {
        addSeg(viewKind == ExplorerViewKind::DiskMap ? L"Disk Map" : L"Storage Analysis", L"", false);
    } else if (stripped.empty()) {
        addSeg(L"This PC", L"", true);
    } else {
        addSeg(L"This PC", L"", true);

        if (stripped.size() >= 2 && std::iswalpha(stripped[0]) && stripped[1] == L':') {
            const std::wstring driveRoot = std::wstring(1, static_cast<wchar_t>(std::towupper(stripped[0]))) + L":\\";
            addSeg(FormatDriveLabel(stripped[0]), driveRoot, true);

            size_t pos = 2;
            while (pos < stripped.size() && (stripped[pos] == L'\\' || stripped[pos] == L'/')) {
                ++pos;
            }
            std::wstring running = driveRoot;
            while (pos < stripped.size()) {
                size_t nextSep = stripped.find_first_of(L"\\/", pos);
                if (nextSep == std::wstring::npos) {
                    nextSep = stripped.size();
                }
                const std::wstring part = stripped.substr(pos, nextSep - pos);
                if (!part.empty()) {
                    if (!running.empty() && running.back() != L'\\') {
                        running.push_back(L'\\');
                    }
                    running += part;
                    addSeg(part, running, true);
                }
                pos = nextSep;
                while (pos < stripped.size() && (stripped[pos] == L'\\' || stripped[pos] == L'/')) {
                    ++pos;
                }
            }
        } else if (stripped.rfind(L"\\\\", 0) == 0) {
            // UNC path: \\server\share\sub\...
            size_t pos = 2;
            size_t serverEnd = stripped.find_first_of(L"\\/", pos);
            if (serverEnd == std::wstring::npos) {
                addSeg(stripped, stripped, true);
            } else {
                const std::wstring server = stripped.substr(pos, serverEnd - pos);
                pos = serverEnd + 1;
                size_t shareEnd = stripped.find_first_of(L"\\/", pos);
                if (shareEnd == std::wstring::npos) {
                    shareEnd = stripped.size();
                }
                const std::wstring share = stripped.substr(pos, shareEnd - pos);
                std::wstring running = L"\\\\" + server + L"\\" + share;
                addSeg(running, running, true);

                pos = shareEnd;
                while (pos < stripped.size() && (stripped[pos] == L'\\' || stripped[pos] == L'/')) {
                    ++pos;
                }
                while (pos < stripped.size()) {
                    size_t nextSep = stripped.find_first_of(L"\\/", pos);
                    if (nextSep == std::wstring::npos) {
                        nextSep = stripped.size();
                    }
                    const std::wstring part = stripped.substr(pos, nextSep - pos);
                    if (!part.empty()) {
                        running.push_back(L'\\');
                        running += part;
                        addSeg(part, running, true);
                    }
                    pos = nextSep;
                    while (pos < stripped.size() && (stripped[pos] == L'\\' || stripped[pos] == L'/')) {
                        ++pos;
                    }
                }
            }
        } else {
            addSeg(stripped, stripped, false);
        }
    }

    LayoutBreadcrumbs();
}

void ExplorerChrome::LayoutBreadcrumbs() {
    if (breadcrumbs_.empty()) {
        return;
    }
    const float leftStart = addressBarRect_.left + 32.0f;
    const float rightLimit = addressBarRect_.right - 8.0f;
    const float availW = (std::max)(rightLimit - leftStart, 0.0f);
    constexpr float kSegPadX = 12.0f;
    constexpr float kChevronW = 18.0f;

    for (auto& seg : breadcrumbs_) {
        seg.visible = false;
        seg.segmentRect = {};
        seg.chevronRect = {};
    }

    if (availW <= 16.0f) {
        return;
    }

    // Determine how many trailing segments fit inside availW.
    float usedW = 0.0f;
    size_t firstVisible = breadcrumbs_.size();
    for (size_t i = breadcrumbs_.size(); i > 0; --i) {
        const size_t idx = i - 1;
        const auto& seg = breadcrumbs_[idx];
        const float segW = seg.textWidthDip + kSegPadX + (seg.hasChevron ? kChevronW : 0.0f);
        if (firstVisible < breadcrumbs_.size() && usedW + segW > availW) {
            break;
        }
        usedW += segW;
        firstVisible = idx;
    }

    float x = leftStart;
    const float top = addressBarRect_.top + 2.0f;
    const float bottom = addressBarRect_.bottom - 2.0f;
    for (size_t i = firstVisible; i < breadcrumbs_.size(); ++i) {
        auto& seg = breadcrumbs_[i];
        const float maxTextSlot = (std::max)(rightLimit - x - (seg.hasChevron ? kChevronW : 0.0f), 24.0f);
        const float segW = (std::min)(seg.textWidthDip + kSegPadX, maxTextSlot);
        seg.segmentRect = D2D1::RectF(x, top, x + segW, bottom);
        x += segW;
        if (seg.hasChevron && x + kChevronW <= rightLimit + 1.0f) {
            seg.chevronRect = D2D1::RectF(x, top, x + kChevronW, bottom);
            x += kChevronW;
        }
        seg.visible = true;
    }
}

void ExplorerChrome::UpdateSearchPlaceholder(ExplorerViewKind viewKind, const std::wstring& currentPath) {
    std::wstring nextPlaceholder;
    switch (viewKind) {
        case ExplorerViewKind::Home:
            nextPlaceholder = L"Search Home";
            break;
        case ExplorerViewKind::Gallery:
            nextPlaceholder = L"Search Gallery";
            break;
        case ExplorerViewKind::ThisPc:
            nextPlaceholder = L"Search This PC";
            break;
        case ExplorerViewKind::DiskMap:
        case ExplorerViewKind::StorageAnalysis:
            nextPlaceholder = L"Search Storage";
            break;
        case ExplorerViewKind::Folder:
        case ExplorerViewKind::Search: {
            const std::wstring stripped = StripDisplayPathPrefix(currentPath);
            if (stripped.empty()) {
                nextPlaceholder = L"Search This PC";
            } else if (stripped.size() <= 3 && stripped.size() >= 2 &&
                       std::iswalpha(stripped[0]) && stripped[1] == L':') {
                nextPlaceholder = L"Search " + FormatDriveLabel(stripped[0]);
            } else {
                const std::wstring leaf = RawDisplayPathLeaf(stripped);
                nextPlaceholder = leaf.empty() ? L"Search" : (L"Search " + leaf);
            }
            break;
        }
    }

    if (nextPlaceholder != searchPlaceholder_) {
        searchPlaceholder_ = std::move(nextPlaceholder);
        if (searchEdit_ != nullptr && IsWindow(searchEdit_) && !searchFocused_ && !hasSearchText_) {
            InvalidateRect(searchEdit_, nullptr, TRUE);
        }
    }
}

void ExplorerChrome::Render(Renderer& renderer,
                            ID2D1DeviceContext* ctx,
                            const UiTheme& theme,
                            const ExplorerShellRects& rects,
                            const std::vector<ExplorerTabInfo>& tabs,
                            const std::wstring& currentPath,
                            ExplorerViewKind viewKind,
                            const ExplorerSearchState& search,
                            const ExplorerStatusInfo& status,
                            bool canBack,
                            bool canForward,
                            bool canUp,
                            bool hasSelection,
                            bool canPaste,
                            bool splitPaneActive,
                            InspectorPaneMode inspectorMode,
                            FileDisplayMode displayMode,
                            bool windowMaximized,
                            bool windowActive) {
    if (ctx == nullptr || renderer.SolidBrush(theme.text) == nullptr) {
        return;
    }

    lastRects_ = rects;
    canBack_ = canBack;
    canForward_ = canForward;
    canUp_ = canUp;
    hasSelection_ = hasSelection;
    canPaste_ = canPaste;
    lastCurrentPath_ = currentPath;

    EnsureStaticTextMetrics(renderer);
    UpdateSearchPlaceholder(viewKind, currentPath);

    // Build / measure dynamic stats text for Zone C2
    std::wstring statsText;
    if (search.active) {
        if (search.searching) {
            statsText = L"Searching...";
        } else {
            statsText = FormatWithCommas(static_cast<uint64_t>(search.resultCount));
            if (search.truncated) {
                statsText += L"+";
            }
            statsText += (search.resultCount == 1) ? L" item" : L" items";
            if (search.elapsedMs > 0.0 && search.elapsedMs < 1.0) {
                statsText += L" (<1 ms)";
            } else {
                const auto ms = static_cast<uint64_t>(std::lround((std::max)(search.elapsedMs, 0.0)));
                statsText += L" (" + FormatWithCommas(ms) + L" ms)";
            }
        }
        if (statsText != cachedStatsText_) {
            cachedStatsText_ = statsText;
            cachedStatsWidth_ = MeasureTextWidth(
                renderer.DWriteFactory(), renderer.GetTextFormat(TextStyle::Caption), cachedStatsText_);
        }
    }

    // Build / measure dynamic index badge text for Zone G
    std::wstring badgeText = status.indexBadgeText;
    if (badgeText.empty()) {
        if (status.privilegedLiveIndex) {
            badgeText = L"Live MFT";
        } else if (status.backgroundIndexReady) {
            badgeText = L"Fast Index";
        } else {
            badgeText = L"Folder watch";
        }
    }
    if (badgeText != cachedIndexBadgeText_) {
        cachedIndexBadgeText_ = badgeText;
        cachedIndexBadgeWidth_ = MeasureTextWidth(
            renderer.DWriteFactory(), renderer.GetTextFormat(TextStyle::Caption), cachedIndexBadgeText_);
    }

    // Recompute per-zone geometry cleanly before painting
    UpdateTabBarGeometry(rects.tabBar, tabs, windowMaximized);
    UpdateNavBarGeometry(rects.navBar);
    RebuildBreadcrumbs(renderer.DWriteFactory(), renderer.GetTextFormat(TextStyle::Body), viewKind, currentPath);
    UpdateCommandBarGeometry(rects.commandBar);
    UpdateSearchStripGeometry(rects.searchStrip, search.active, cachedStatsWidth_);
    UpdateStatusBarGeometry(rects.statusBar, cachedIndexBadgeWidth_);

    // Render all 5 chrome zones
    RenderTabBar(renderer, ctx, theme, rects.tabBar, tabs, windowMaximized, windowActive);
    RenderNavBar(renderer, ctx, theme, rects.navBar, viewKind, canBack, canForward, canUp);
    RenderCommandBar(renderer, ctx, theme, rects.commandBar, hasSelection, canPaste, splitPaneActive, inspectorMode);
    if (searchStripVisible_) {
        RenderSearchStrip(renderer, ctx, theme, rects.searchStrip, search);
    }
    RenderStatusBar(renderer, ctx, theme, rects.statusBar, status, displayMode);
}

void ExplorerChrome::RenderTabBar(Renderer& renderer, ID2D1DeviceContext* ctx, const UiTheme& theme,
                                  const D2D1_RECT_F& tabBarRect, const std::vector<ExplorerTabInfo>& tabs,
                                  bool windowMaximized, bool windowActive) {
    // Zone A is bare Mica Alt: intentionally draw no opaque backdrop!
    IDWriteTextFormat* captionFmt = renderer.GetTextFormat(TextStyle::Caption);
    IDWriteTextFormat* icon10 = renderer.GetTextFormat(TextStyle::Icon10);
    IDWriteTextFormat* icon12 = renderer.GetTextFormat(TextStyle::Icon12);
    IDWriteTextFormat* icon14 = renderer.GetTextFormat(TextStyle::Icon14);

    const D2D1_COLOR_F activeTabFill = renderer.MicaActive() ? theme.tabActiveFill : theme.micaPlateOpaque;
    const float tabCenterY = (tabStripTopDip_ + tabBarRect.bottom) * 0.5f;

    for (size_t i = 0; i < tabs.size() && i < tabLayouts_.size(); ++i) {
        const auto& tab = tabs[i];
        const auto& layout = tabLayouts_[i];
        const bool isTabHovered = (hovered_.kind == HitKind::Tab && hovered_.index == i) ||
                                  (hovered_.kind == HitKind::TabClose && hovered_.index == i);
        const bool isCloseHovered = (hovered_.kind == HitKind::TabClose && hovered_.index == i);
        const bool isClosePressed = (pressed_.kind == HitKind::TabClose && pressed_.index == i);
        const bool isDragged = draggingTab_ && dragTabIndex_ == i;

        if (tab.active) {
            DrawTopRoundedTab(ctx, layout.rect, UiMetrics::kRadiusSurface, renderer.SolidBrush(activeTabFill));
        } else if (isTabHovered || isDragged) {
            const D2D1_RECT_F hoverRect = D2D1::RectF(
                layout.rect.left + 2.0f, layout.rect.top + 2.0f,
                layout.rect.right - 2.0f, layout.rect.bottom - 2.0f);
            UiFillRoundedRect(ctx, hoverRect, renderer.SolidBrush(theme.tabInactiveHover), 6.0f);
        }

        // Subtle 1px x 16px vertical divider between adjacent inactive unhovered tabs
        if (!tab.active && i + 1 < tabs.size()) {
            const bool nextActive = tabs[i + 1].active;
            const bool nextHovered = (hovered_.kind == HitKind::Tab && hovered_.index == i + 1) ||
                                     (hovered_.kind == HitKind::TabClose && hovered_.index == i + 1);
            if (!isTabHovered && !nextActive && !nextHovered) {
                DrawVerticalDivider(ctx, layout.rect.right, tabCenterY, 16.0f,
                                    renderer.SolidBrush(theme.dividerSubtle));
            }
        }

        // Tab icon glyph (16px slot)
        const float tabW = RectWidth(layout.rect);
        if (icon14 != nullptr && tabW >= 34.0f) {
            const D2D1_RECT_F iconRect = D2D1::RectF(
                layout.rect.left + 10.0f, layout.rect.top,
                layout.rect.left + 26.0f, layout.rect.bottom);
            const D2D1_COLOR_F iconColor = (tab.viewKind == ExplorerViewKind::Folder)
                ? theme.folderGlyph
                : (tab.active ? theme.accent : theme.textSecondary);
            const wchar_t* glyph = ViewKindGlyph(tab.viewKind);
            ctx->DrawTextW(glyph, static_cast<UINT32>(wcslen(glyph)), icon14, iconRect,
                           renderer.SolidBrush(iconColor));
        }

        // Close button (24x24)
        const bool drawClose = layout.showClose;
        if (drawClose && icon10 != nullptr) {
            if (isClosePressed) {
                UiFillRoundedRect(ctx, layout.closeRect, renderer.SolidBrush(theme.pressOverlay),
                                  UiMetrics::kRadiusControl);
            } else if (isCloseHovered) {
                UiFillRoundedRect(ctx, layout.closeRect, renderer.SolidBrush(theme.hoverOverlay),
                                  UiMetrics::kRadiusControl);
            }
            const D2D1_COLOR_F closeColor = isCloseHovered
                ? theme.text
                : (tab.active ? theme.textSecondary : theme.textTertiary);
            ctx->DrawTextW(kGlyphClose, 1, icon10, layout.closeRect, renderer.SolidBrush(closeColor));
        }

        // Tab title (ellipsis-trimmed)
        const float textLeft = layout.rect.left + 32.0f;
        const float textRight = drawClose ? (layout.closeRect.left - 4.0f) : (layout.rect.right - 8.0f);
        if (captionFmt != nullptr && textRight > textLeft + 8.0f) {
            const std::wstring& title = tab.title.empty() ? L"New Tab" : tab.title;
            const D2D1_RECT_F textRect = D2D1::RectF(textLeft, layout.rect.top, textRight, layout.rect.bottom);
            const D2D1_COLOR_F titleColor = tab.active
                ? (windowActive ? theme.text : theme.textSecondary)
                : theme.textSecondary;
            ctx->DrawTextW(title.c_str(), static_cast<UINT32>(title.size()), captionFmt, textRect,
                           renderer.SolidBrush(titleColor));
        }
    }

    // Tab drag-to-reorder insertion indicator
    if (draggingTab_ && !tabLayouts_.empty()) {
        const size_t clampedTarget = (std::min)(dragTargetIndex_, tabLayouts_.size() - 1);
        const float insertX = (clampedTarget > dragTabIndex_)
            ? tabLayouts_[clampedTarget].rect.right
            : tabLayouts_[clampedTarget].rect.left;
        const D2D1_RECT_F bar = D2D1::RectF(insertX - 1.0f, tabStripTopDip_ + 4.0f,
                                            insertX + 1.0f, tabBarRect.bottom - 4.0f);
        UiFillRoundedRect(ctx, bar, renderer.SolidBrush(theme.accent), 1.0f);
    }

    // '+' New Tab button (32x28)
    if (RectWidth(newTabRect_) > 0.0f && icon12 != nullptr) {
        const bool newHovered = (hovered_.kind == HitKind::NewTab);
        const bool newPressed = (pressed_.kind == HitKind::NewTab);
        if (newPressed) {
            UiFillRoundedRect(ctx, newTabRect_, renderer.SolidBrush(theme.pressOverlay), UiMetrics::kRadiusControl);
        } else if (newHovered) {
            UiFillRoundedRect(ctx, newTabRect_, renderer.SolidBrush(theme.tabInactiveHover), UiMetrics::kRadiusControl);
        }
        const D2D1_COLOR_F plusColor = windowActive ? theme.text : theme.textSecondary;
        ctx->DrawTextW(kGlyphPlus, 1, icon12, newTabRect_, renderer.SolidBrush(plusColor));
    }

    // Caption buttons (Min, Max/Restore, Close)
    if (icon10 != nullptr) {
        const D2D1_COLOR_F captionGlyphColor = windowActive ? theme.text : theme.textTertiary;

        // Minimize
        const bool minHovered = (hovered_.kind == HitKind::CaptionMinimize);
        const bool minPressed = (pressed_.kind == HitKind::CaptionMinimize);
        if (minPressed) {
            ctx->FillRectangle(captionMinRect_, renderer.SolidBrush(theme.pressOverlay));
        } else if (minHovered) {
            ctx->FillRectangle(captionMinRect_, renderer.SolidBrush(theme.hoverOverlay));
        }
        ctx->DrawTextW(kGlyphMin, 1, icon10, captionMinRect_, renderer.SolidBrush(captionGlyphColor));

        // Maximize / Restore (state driven by WM_NC* over HTMAXBUTTON or client hover)
        const bool maxHovered = maximizeHovered_ || (hovered_.kind == HitKind::CaptionMaximize);
        const bool maxPressed = maximizePressed_ || (pressed_.kind == HitKind::CaptionMaximize);
        if (maxPressed) {
            ctx->FillRectangle(captionMaxRect_, renderer.SolidBrush(theme.pressOverlay));
        } else if (maxHovered) {
            ctx->FillRectangle(captionMaxRect_, renderer.SolidBrush(theme.hoverOverlay));
        }
        const wchar_t* maxGlyph = windowMaximized ? kGlyphRestore : kGlyphMax;
        ctx->DrawTextW(maxGlyph, 1, icon10, captionMaxRect_, renderer.SolidBrush(captionGlyphColor));

        // Close (#C42B1C hover + white glyph)
        const bool closeHovered = (hovered_.kind == HitKind::CaptionClose);
        const bool closePressed = (pressed_.kind == HitKind::CaptionClose);
        if (closePressed) {
            const D2D1_COLOR_F pressRed = CompositeOver(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.16f), theme.closeHoverBg);
            ctx->FillRectangle(captionCloseRect_, renderer.SolidBrush(pressRed));
        } else if (closeHovered) {
            ctx->FillRectangle(captionCloseRect_, renderer.SolidBrush(theme.closeHoverBg));
        }
        const D2D1_COLOR_F closeGlyphColor = (closeHovered || closePressed)
            ? D2D1::ColorF(1.0f, 1.0f, 1.0f, 1.0f)
            : captionGlyphColor;
        ctx->DrawTextW(kGlyphClose, 1, icon10, captionCloseRect_, renderer.SolidBrush(closeGlyphColor));
    }
}

void ExplorerChrome::RenderNavBar(Renderer& renderer, ID2D1DeviceContext* ctx, const UiTheme& theme,
                                  const D2D1_RECT_F& navRect, ExplorerViewKind viewKind,
                                  bool canBack, bool canForward, bool canUp) {
    // Rung 1 plate
    const D2D1_COLOR_F plateFill = renderer.MicaActive() ? theme.micaPlate : theme.micaPlateOpaque;
    ctx->FillRectangle(navRect, renderer.SolidBrush(plateFill));

    IDWriteTextFormat* bodyFmt = renderer.GetTextFormat(TextStyle::Body);
    IDWriteTextFormat* icon10 = renderer.GetTextFormat(TextStyle::Icon10);
    IDWriteTextFormat* icon12 = renderer.GetTextFormat(TextStyle::Icon12);
    IDWriteTextFormat* icon14 = renderer.GetTextFormat(TextStyle::Icon14);

    auto drawNavButton = [&](const D2D1_RECT_F& rect, const wchar_t* glyph, HitKind kind, bool enabled) {
        if (icon14 == nullptr || RectWidth(rect) <= 0.0f) {
            return;
        }
        if (enabled) {
            if (pressed_.kind == kind) {
                UiFillRoundedRect(ctx, rect, renderer.SolidBrush(theme.controlPress), UiMetrics::kRadiusControl);
            } else if (hovered_.kind == kind) {
                UiFillRoundedRect(ctx, rect, renderer.SolidBrush(theme.controlHover), UiMetrics::kRadiusControl);
            }
        }
        const D2D1_COLOR_F glyphColor = enabled ? theme.text : theme.textDisabled;
        ctx->DrawTextW(glyph, static_cast<UINT32>(wcslen(glyph)), icon14, rect, renderer.SolidBrush(glyphColor));
    };

    drawNavButton(navBackRect_, kGlyphBack, HitKind::NavBack, canBack);
    drawNavButton(navForwardRect_, kGlyphForward, HitKind::NavForward, canForward);
    drawNavButton(navUpRect_, kGlyphUp, HitKind::NavUp, canUp);
    drawNavButton(navRefreshRect_, kGlyphRefresh, HitKind::NavRefresh, true);

    // Breadcrumb Address Bar
    if (RectWidth(addressBarRect_) > 16.0f) {
        const D2D1_COLOR_F addrFill = addressEditing_ ? editActiveD2DColor_ : theme.controlFill;
        UiFillRoundedRect(ctx, addressBarRect_, renderer.SolidBrush(addrFill), UiMetrics::kRadiusControl);
        UiDrawRoundedRect(ctx, addressBarRect_, renderer.SolidBrush(theme.controlStroke),
                          UiMetrics::kRadiusControl, 1.0f);

        if (addressEditing_) {
            DrawBottomAccentBar(ctx, addressBarRect_, UiMetrics::kRadiusControl, renderer.SolidBrush(theme.accent));
        } else {
            // Leading location glyph
            if (icon14 != nullptr) {
                const D2D1_RECT_F locIconRect = D2D1::RectF(
                    addressBarRect_.left + 8.0f, addressBarRect_.top,
                    addressBarRect_.left + 26.0f, addressBarRect_.bottom);
                const wchar_t* locGlyph = ViewKindGlyph(viewKind);
                const D2D1_COLOR_F locColor = (viewKind == ExplorerViewKind::Folder)
                    ? theme.folderGlyph
                    : theme.accent;
                ctx->DrawTextW(locGlyph, static_cast<UINT32>(wcslen(locGlyph)), icon14, locIconRect,
                               renderer.SolidBrush(locColor));
            }

            // Breadcrumb segments + dropdown chevrons
            const D2D1_RECT_F clipRect = D2D1::RectF(
                addressBarRect_.left + 28.0f, addressBarRect_.top + 1.0f,
                addressBarRect_.right - 4.0f, addressBarRect_.bottom - 1.0f);
            ctx->PushAxisAlignedClip(clipRect, D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);

            for (size_t i = 0; i < breadcrumbs_.size(); ++i) {
                const auto& seg = breadcrumbs_[i];
                if (!seg.visible) {
                    continue;
                }
                const bool segHovered = (hovered_.kind == HitKind::BreadcrumbSegment && hovered_.index == i);
                const bool segPressed = (pressed_.kind == HitKind::BreadcrumbSegment && pressed_.index == i);
                const bool isLast = (i + 1 == breadcrumbs_.size());

                if (segPressed) {
                    UiFillRoundedRect(ctx, seg.segmentRect, renderer.SolidBrush(theme.pressOverlay),
                                      UiMetrics::kRadiusControl);
                } else if (segHovered) {
                    UiFillRoundedRect(ctx, seg.segmentRect, renderer.SolidBrush(theme.hoverOverlay),
                                      UiMetrics::kRadiusControl);
                }

                if (bodyFmt != nullptr) {
                    const D2D1_RECT_F textRect = D2D1::RectF(
                        seg.segmentRect.left + 6.0f, seg.segmentRect.top,
                        seg.segmentRect.right - 4.0f, seg.segmentRect.bottom);
                    const D2D1_COLOR_F textColor = (isLast || segHovered) ? theme.text : theme.textSecondary;
                    ctx->DrawTextW(seg.label.c_str(), static_cast<UINT32>(seg.label.size()), bodyFmt, textRect,
                                   renderer.SolidBrush(textColor));
                }

                if (seg.hasChevron && RectWidth(seg.chevronRect) > 0.0f && icon10 != nullptr) {
                    const bool chevHovered = (hovered_.kind == HitKind::BreadcrumbChevron && hovered_.index == i);
                    const bool chevPressed = (pressed_.kind == HitKind::BreadcrumbChevron && pressed_.index == i);
                    if (chevPressed) {
                        UiFillRoundedRect(ctx, seg.chevronRect, renderer.SolidBrush(theme.pressOverlay),
                                          UiMetrics::kRadiusControl);
                    } else if (chevHovered) {
                        UiFillRoundedRect(ctx, seg.chevronRect, renderer.SolidBrush(theme.hoverOverlay),
                                          UiMetrics::kRadiusControl);
                    }
                    const D2D1_COLOR_F chevColor = chevHovered ? theme.text : theme.textTertiary;
                    ctx->DrawTextW(kGlyphChevronRight, 1, icon10, seg.chevronRect, renderer.SolidBrush(chevColor));
                }
            }

            ctx->PopAxisAlignedClip();
        }
    }

    // Live Search Box
    if (RectWidth(searchBoxRect_) > 16.0f) {
        const D2D1_COLOR_F boxFill = searchFocused_ ? editActiveD2DColor_ : editRestD2DColor_;
        UiFillRoundedRect(ctx, searchBoxRect_, renderer.SolidBrush(boxFill), UiMetrics::kRadiusControl);
        const bool boxHovered = (hovered_.kind == HitKind::SearchBoxArea ||
                                 hovered_.kind == HitKind::SearchClear ||
                                 hovered_.kind == HitKind::SearchIcon);
        const D2D1_COLOR_F strokeColor = (boxHovered && !searchFocused_) ? theme.border : theme.controlStroke;
        UiDrawRoundedRect(ctx, searchBoxRect_, renderer.SolidBrush(strokeColor), UiMetrics::kRadiusControl, 1.0f);

        if (searchFocused_) {
            DrawBottomAccentBar(ctx, searchBoxRect_, UiMetrics::kRadiusControl, renderer.SolidBrush(theme.accent));
        }

        // Clear 'X' button when non-empty
        if (hasSearchText_ && RectWidth(searchClearRect_) > 0.0f && icon10 != nullptr) {
            if (pressed_.kind == HitKind::SearchClear) {
                UiFillRoundedRect(ctx, searchClearRect_, renderer.SolidBrush(theme.pressOverlay),
                                  UiMetrics::kRadiusControl);
            } else if (hovered_.kind == HitKind::SearchClear) {
                UiFillRoundedRect(ctx, searchClearRect_, renderer.SolidBrush(theme.hoverOverlay),
                                  UiMetrics::kRadiusControl);
            }
            const D2D1_COLOR_F clearColor = (hovered_.kind == HitKind::SearchClear) ? theme.text : theme.textSecondary;
            ctx->DrawTextW(kGlyphClose, 1, icon10, searchClearRect_, renderer.SolidBrush(clearColor));
        }

        // Magnifying glass icon on right
        if (RectWidth(searchIconRect_) > 0.0f && icon12 != nullptr) {
            if (pressed_.kind == HitKind::SearchIcon) {
                UiFillRoundedRect(ctx, searchIconRect_, renderer.SolidBrush(theme.pressOverlay),
                                  UiMetrics::kRadiusControl);
            } else if (hovered_.kind == HitKind::SearchIcon) {
                UiFillRoundedRect(ctx, searchIconRect_, renderer.SolidBrush(theme.hoverOverlay),
                                  UiMetrics::kRadiusControl);
            }
            const D2D1_COLOR_F searchGlyphColor = searchFocused_ ? theme.accent : theme.textSecondary;
            ctx->DrawTextW(kGlyphSearch, 1, icon12, searchIconRect_, renderer.SolidBrush(searchGlyphColor));
        }
    }
}

void ExplorerChrome::RenderCommandBar(Renderer& renderer, ID2D1DeviceContext* ctx, const UiTheme& theme,
                                      const D2D1_RECT_F& cmdRect, bool hasSelection, bool canPaste,
                                      bool splitPaneActive, InspectorPaneMode inspectorMode) {
    const D2D1_COLOR_F plateFill = renderer.MicaActive() ? theme.micaPlate : theme.micaPlateOpaque;
    ctx->FillRectangle(cmdRect, renderer.SolidBrush(plateFill));
    DrawHorizontalHairline(ctx, cmdRect.left, cmdRect.right, cmdRect.bottom - 1.0f,
                         renderer.SolidBrush(theme.dividerSubtle));

    IDWriteTextFormat* bodyFmt = renderer.GetTextFormat(TextStyle::Body);
    IDWriteTextFormat* icon10 = renderer.GetTextFormat(TextStyle::Icon10);
    IDWriteTextFormat* icon14 = renderer.GetTextFormat(TextStyle::Icon14);
    IDWriteTextFormat* icon16 = renderer.GetTextFormat(TextStyle::Icon16);
    const float centerY = (cmdRect.top + cmdRect.bottom) * 0.5f;

    auto drawBg = [&](const D2D1_RECT_F& rect, HitKind kind, bool enabled, bool toggled) {
        if (toggled) {
            UiFillRoundedRect(ctx, rect, renderer.SolidBrush(theme.selectionFill), UiMetrics::kRadiusControl);
            UiDrawRoundedRect(ctx, rect, renderer.SolidBrush(theme.selectionStroke), UiMetrics::kRadiusControl, 1.0f);
            if (pressed_.kind == kind) {
                UiFillRoundedRect(ctx, rect, renderer.SolidBrush(theme.pressOverlay), UiMetrics::kRadiusControl);
            } else if (hovered_.kind == kind) {
                UiFillRoundedRect(ctx, rect, renderer.SolidBrush(theme.hoverOverlay), UiMetrics::kRadiusControl);
            }
            return;
        }
        if (!enabled) {
            return;
        }
        if (pressed_.kind == kind) {
            UiFillRoundedRect(ctx, rect, renderer.SolidBrush(theme.controlPress), UiMetrics::kRadiusControl);
        } else if (hovered_.kind == kind) {
            UiFillRoundedRect(ctx, rect, renderer.SolidBrush(theme.controlHover), UiMetrics::kRadiusControl);
        }
    };

    auto drawDropdownBtn = [&](const D2D1_RECT_F& rect, const wchar_t* glyph, D2D1_COLOR_F glyphColor,
                               const wchar_t* label, HitKind kind) {
        if (RectWidth(rect) <= 0.0f) {
            return;
        }
        drawBg(rect, kind, true, false);
        float x = rect.left + 10.0f;
        if (icon14 != nullptr) {
            const D2D1_RECT_F iconRect = D2D1::RectF(x, rect.top, x + 16.0f, rect.bottom);
            ctx->DrawTextW(glyph, static_cast<UINT32>(wcslen(glyph)), icon14, iconRect,
                           renderer.SolidBrush(glyphColor));
            x += 16.0f;
        }
        if (!cmdCompactLabels_ && bodyFmt != nullptr && label != nullptr) {
            x += 6.0f;
            const float labelRight = (std::max)(x, rect.right - 22.0f);
            const D2D1_RECT_F labelRect = D2D1::RectF(x, rect.top, labelRight, rect.bottom);
            ctx->DrawTextW(label, static_cast<UINT32>(wcslen(label)), bodyFmt, labelRect,
                           renderer.SolidBrush(theme.text));
        }
        if (icon10 != nullptr) {
            const D2D1_RECT_F chevRect = D2D1::RectF(rect.right - 20.0f, rect.top, rect.right - 6.0f, rect.bottom);
            ctx->DrawTextW(kGlyphChevronDown, 1, icon10, chevRect, renderer.SolidBrush(theme.textSecondary));
        }
    };

    auto drawIconBtn = [&](const D2D1_RECT_F& rect, const wchar_t* glyph, HitKind kind,
                           bool enabled, bool toggled) {
        if (RectWidth(rect) <= 0.0f || icon16 == nullptr) {
            return;
        }
        drawBg(rect, kind, enabled, toggled);
        const D2D1_COLOR_F color = !enabled
            ? theme.textDisabled
            : (toggled ? theme.accent : theme.text);
        ctx->DrawTextW(glyph, static_cast<UINT32>(wcslen(glyph)), icon16, rect, renderer.SolidBrush(color));
    };

    // + New
    drawDropdownBtn(cmdNewRect_, kGlyphPlus, theme.accent, L"New", HitKind::CmdNew);

    if (cmdDiv1X_ > 0.0f) {
        DrawVerticalDivider(ctx, cmdDiv1X_, centerY, 20.0f, renderer.SolidBrush(theme.dividerSubtle));
    }

    // Cut, Copy, Paste, Rename, Share, Delete
    drawIconBtn(cmdCutRect_, kGlyphCut, HitKind::CmdCut, hasSelection, false);
    drawIconBtn(cmdCopyRect_, kGlyphCopy, HitKind::CmdCopy, hasSelection, false);
    drawIconBtn(cmdPasteRect_, kGlyphPaste, HitKind::CmdPaste, canPaste, false);
    drawIconBtn(cmdRenameRect_, kGlyphRename, HitKind::CmdRename, hasSelection, false);
    drawIconBtn(cmdShareRect_, kGlyphShare, HitKind::CmdShare, hasSelection, false);
    drawIconBtn(cmdDeleteRect_, kGlyphDelete, HitKind::CmdDelete, hasSelection, false);

    if (cmdDiv2X_ > 0.0f) {
        DrawVerticalDivider(ctx, cmdDiv2X_, centerY, 20.0f, renderer.SolidBrush(theme.dividerSubtle));
    }

    // Sort, View, Split Pane, More
    drawDropdownBtn(cmdSortRect_, kGlyphSort, theme.text, L"Sort", HitKind::CmdSort);
    drawDropdownBtn(cmdViewRect_, kGlyphView, theme.text, L"View", HitKind::CmdView);
    drawIconBtn(cmdSplitRect_, kGlyphSplitPane, HitKind::CmdSplitPane, true, splitPaneActive);
    drawIconBtn(cmdMoreRect_, kGlyphMore, HitKind::CmdMore, true, false);

    // Far-right Details toggle button
    if (RectWidth(cmdDetailsRect_) > 0.0f) {
        const bool inspectorOpen = (inspectorMode != InspectorPaneMode::None);
        drawBg(cmdDetailsRect_, HitKind::CmdDetails, true, inspectorOpen);
        if (inspectorOpen) {
            DrawBottomAccentBar(ctx, cmdDetailsRect_, UiMetrics::kRadiusControl, renderer.SolidBrush(theme.accent));
        }

        const D2D1_COLOR_F iconColor = inspectorOpen ? theme.accent : theme.text;
        if (cmdCompactLabels_) {
            if (icon14 != nullptr) {
                ctx->DrawTextW(kGlyphDetailsPane, 1, icon14, cmdDetailsRect_, renderer.SolidBrush(iconColor));
            }
        } else {
            float x = cmdDetailsRect_.left + 10.0f;
            if (icon14 != nullptr) {
                const D2D1_RECT_F iconRect = D2D1::RectF(x, cmdDetailsRect_.top, x + 16.0f, cmdDetailsRect_.bottom);
                ctx->DrawTextW(kGlyphDetailsPane, 1, icon14, iconRect, renderer.SolidBrush(iconColor));
                x += 22.0f;
            }
            if (bodyFmt != nullptr) {
                const D2D1_RECT_F labelRect = D2D1::RectF(
                    x, cmdDetailsRect_.top, cmdDetailsRect_.right - 8.0f, cmdDetailsRect_.bottom);
                const D2D1_COLOR_F labelColor = inspectorOpen ? theme.accent : theme.text;
                ctx->DrawTextW(L"Details", 7, bodyFmt, labelRect, renderer.SolidBrush(labelColor));
            }
        }
    }
}

void ExplorerChrome::RenderSearchStrip(Renderer& renderer, ID2D1DeviceContext* ctx, const UiTheme& theme,
                                       const D2D1_RECT_F& stripRect, const ExplorerSearchState& search) {
    const D2D1_COLOR_F plateFill = renderer.MicaActive() ? theme.micaPlate : theme.micaPlateOpaque;
    ctx->FillRectangle(stripRect, renderer.SolidBrush(plateFill));
    DrawHorizontalHairline(ctx, stripRect.left, stripRect.right, stripRect.bottom - 1.0f,
                         renderer.SolidBrush(theme.dividerSubtle));

    IDWriteTextFormat* captionFmt = renderer.GetTextFormat(TextStyle::Caption);
    IDWriteTextFormat* icon10 = renderer.GetTextFormat(TextStyle::Icon10);
    const float centerY = (stripRect.top + stripRect.bottom) * 0.5f;

    // Segmented scope toggle [ This Folder ] [ Everywhere ]
    if (RectWidth(scopeContainerRect_) > 0.0f) {
        UiFillRoundedRect(ctx, scopeContainerRect_, renderer.SolidBrush(theme.controlFill), UiMetrics::kRadiusControl);
        UiDrawRoundedRect(ctx, scopeContainerRect_, renderer.SolidBrush(theme.controlStroke),
                          UiMetrics::kRadiusControl, 1.0f);

        auto drawScopeSeg = [&](const D2D1_RECT_F& segRect, const wchar_t* label, bool active, HitKind kind) {
            if (active) {
                UiFillRoundedRect(ctx, segRect, renderer.SolidBrush(theme.selectionFill), 3.0f);
                UiDrawRoundedRect(ctx, segRect, renderer.SolidBrush(theme.selectionStroke), 3.0f, 1.0f);
            } else if (pressed_.kind == kind) {
                UiFillRoundedRect(ctx, segRect, renderer.SolidBrush(theme.pressOverlay), 3.0f);
            } else if (hovered_.kind == kind) {
                UiFillRoundedRect(ctx, segRect, renderer.SolidBrush(theme.hoverOverlay), 3.0f);
            }
            if (captionFmt != nullptr) {
                ScopedTextAlignment align(captionFmt, DWRITE_TEXT_ALIGNMENT_CENTER);
                const D2D1_COLOR_F textColor = active
                    ? theme.accent
                    : (hovered_.kind == kind ? theme.text : theme.textSecondary);
                ctx->DrawTextW(label, static_cast<UINT32>(wcslen(label)), captionFmt, segRect,
                               renderer.SolidBrush(textColor));
            }
        };

        drawScopeSeg(scopeFolderRect_, L"This Folder", !search.scopeEverywhere, HitKind::SearchScopeFolder);
        drawScopeSeg(scopeEverywhereRect_, L"Everywhere", search.scopeEverywhere, HitKind::SearchScopeEverywhere);
    }

    if (searchStripDivX_ > 0.0f) {
        DrawVerticalDivider(ctx, searchStripDivX_, centerY, 18.0f, renderer.SolidBrush(theme.dividerSubtle));
    }

    // Quick filter chips
    for (size_t i = 0; i < filterChips_.size(); ++i) {
        const auto& chip = filterChips_[i];
        if (!chip.visible) {
            continue;
        }
        bool isActive = false;
        switch (chip.category) {
            case SearchChipCategory::Type:
                isActive = EqualsIgnoreCase(search.typeChip, chip.value);
                break;
            case SearchChipCategory::Size:
                isActive = EqualsIgnoreCase(search.sizeChip, chip.value);
                break;
            case SearchChipCategory::Date:
                isActive = EqualsIgnoreCase(search.dateChip, chip.value);
                break;
        }
        const bool isHovered = (hovered_.kind == HitKind::SearchFilterChip && hovered_.index == i);
        const bool isPressed = (pressed_.kind == HitKind::SearchFilterChip && pressed_.index == i);

        constexpr float kPillRadius = 12.0f;
        if (isActive) {
            UiFillRoundedRect(ctx, chip.rect, renderer.SolidBrush(theme.selectionFill), kPillRadius);
            UiDrawRoundedRect(ctx, chip.rect, renderer.SolidBrush(theme.selectionStroke), kPillRadius, 1.0f);
            if (isHovered) {
                UiFillRoundedRect(ctx, chip.rect, renderer.SolidBrush(theme.hoverOverlay), kPillRadius);
            }
        } else {
            const D2D1_COLOR_F fill = isPressed
                ? theme.controlPress
                : (isHovered ? theme.controlHover : theme.controlFill);
            UiFillRoundedRect(ctx, chip.rect, renderer.SolidBrush(fill), kPillRadius);
            UiDrawRoundedRect(ctx, chip.rect, renderer.SolidBrush(theme.controlStroke), kPillRadius, 1.0f);
        }

        if (captionFmt != nullptr) {
            ScopedTextAlignment align(captionFmt, DWRITE_TEXT_ALIGNMENT_CENTER);
            const D2D1_COLOR_F textColor = isActive
                ? theme.accent
                : (isHovered ? theme.text : theme.textSecondary);
            ctx->DrawTextW(chip.label, static_cast<UINT32>(wcslen(chip.label)), captionFmt, chip.rect,
                           renderer.SolidBrush(textColor));
        }
    }

    // Right: stats summary ("1,248 items (3 ms)" / "Searching...")
    if (captionFmt != nullptr && !cachedStatsText_.empty() && RectWidth(searchStripStatsRect_) > 0.0f) {
        ScopedTextAlignment align(captionFmt, DWRITE_TEXT_ALIGNMENT_TRAILING);
        ctx->DrawTextW(cachedStatsText_.c_str(), static_cast<UINT32>(cachedStatsText_.size()),
                       captionFmt, searchStripStatsRect_, renderer.SolidBrush(theme.textSecondary));
    }

    // Right: Clear (X) button
    if (RectWidth(searchStripClearRect_) > 0.0f) {
        const bool clearHovered = (hovered_.kind == HitKind::SearchStripClear);
        const bool clearPressed = (pressed_.kind == HitKind::SearchStripClear);
        if (clearPressed) {
            UiFillRoundedRect(ctx, searchStripClearRect_, renderer.SolidBrush(theme.controlPress),
                              UiMetrics::kRadiusControl);
        } else if (clearHovered) {
            UiFillRoundedRect(ctx, searchStripClearRect_, renderer.SolidBrush(theme.controlHover),
                              UiMetrics::kRadiusControl);
        }
        const D2D1_COLOR_F clearColor = clearHovered ? theme.text : theme.textSecondary;
        if (icon10 != nullptr) {
            const D2D1_RECT_F iconRect = D2D1::RectF(
                searchStripClearRect_.left + 8.0f, searchStripClearRect_.top,
                searchStripClearRect_.left + 20.0f, searchStripClearRect_.bottom);
            ctx->DrawTextW(kGlyphClose, 1, icon10, iconRect, renderer.SolidBrush(clearColor));
        }
        if (captionFmt != nullptr) {
            const D2D1_RECT_F textRect = D2D1::RectF(
                searchStripClearRect_.left + 23.0f, searchStripClearRect_.top,
                searchStripClearRect_.right - 6.0f, searchStripClearRect_.bottom);
            ctx->DrawTextW(L"Clear", 5, captionFmt, textRect, renderer.SolidBrush(clearColor));
        }
    }
}

void ExplorerChrome::RenderStatusBar(Renderer& renderer, ID2D1DeviceContext* ctx, const UiTheme& theme,
                                     const D2D1_RECT_F& statusRect, const ExplorerStatusInfo& status,
                                     FileDisplayMode displayMode) {
    const D2D1_COLOR_F plateFill = renderer.MicaActive() ? theme.micaPlate : theme.micaPlateOpaque;
    ctx->FillRectangle(statusRect, renderer.SolidBrush(plateFill));
    DrawHorizontalHairline(ctx, statusRect.left, statusRect.right, statusRect.top,
                         renderer.SolidBrush(theme.dividerSubtle));

    IDWriteTextFormat* captionFmt = renderer.GetTextFormat(TextStyle::Caption);
    IDWriteTextFormat* icon12 = renderer.GetTextFormat(TextStyle::Icon12);
    const float centerY = (statusRect.top + statusRect.bottom) * 0.5f;

    // Left: item count + selection summary + optional transient notice
    const float leftTextRight = (std::max)(statusRect.left + 12.0f, statusIndexBadgeRect_.left - 12.0f);
    if (captionFmt != nullptr && leftTextRight > statusRect.left + 24.0f) {
        std::wstring summary = FormatWithCommas(static_cast<uint64_t>(status.itemCount));
        summary += (status.itemCount == 1) ? L" item" : L" items";
        if (status.selectedCount > 0) {
            summary += L"  |  " + FormatWithCommas(static_cast<uint64_t>(status.selectedCount));
            summary += (status.selectedCount == 1) ? L" item selected" : L" items selected";
            if (status.selectedBytesKnown) {
                summary += L" (" + FormatCompactBytes(status.selectedBytes) + L")";
            }
        }
        if (!status.transientNotice.empty()) {
            summary += L"  |  " + status.transientNotice;
        }
        const D2D1_RECT_F textRect = D2D1::RectF(
            statusRect.left + 12.0f, statusRect.top, leftTextRight, statusRect.bottom);
        ctx->DrawTextW(summary.c_str(), static_cast<UINT32>(summary.size()), captionFmt, textRect,
                       renderer.SolidBrush(theme.textSecondary));
    }

    // Right: Live Index status pill
    if (RectWidth(statusIndexBadgeRect_) > 0.0f) {
        const bool badgeHovered = (hovered_.kind == HitKind::StatusIndexBadge);
        const bool badgePressed = (pressed_.kind == HitKind::StatusIndexBadge);
        const D2D1_COLOR_F pillFill = badgePressed
            ? theme.controlPress
            : (badgeHovered ? theme.controlHover : theme.controlFill);
        UiFillRoundedRect(ctx, statusIndexBadgeRect_, renderer.SolidBrush(pillFill), 10.0f);
        UiDrawRoundedRect(ctx, statusIndexBadgeRect_, renderer.SolidBrush(theme.controlStroke), 10.0f, 1.0f);

        const bool fastIndexReady = status.privilegedLiveIndex || status.backgroundIndexReady;
        const D2D1_COLOR_F dotColor = fastIndexReady ? theme.success : theme.warning;
        const D2D1_ELLIPSE dot = D2D1::Ellipse(
            D2D1::Point2F(statusIndexBadgeRect_.left + 13.0f, centerY), 3.0f, 3.0f);
        ctx->FillEllipse(dot, renderer.SolidBrush(dotColor));

        if (captionFmt != nullptr && !cachedIndexBadgeText_.empty()) {
            const D2D1_RECT_F labelRect = D2D1::RectF(
                statusIndexBadgeRect_.left + 22.0f, statusIndexBadgeRect_.top,
                statusIndexBadgeRect_.right - 8.0f, statusIndexBadgeRect_.bottom);
            const D2D1_COLOR_F labelColor = badgeHovered ? theme.text : theme.textSecondary;
            ctx->DrawTextW(cachedIndexBadgeText_.c_str(), static_cast<UINT32>(cachedIndexBadgeText_.size()),
                           captionFmt, labelRect, renderer.SolidBrush(labelColor));
        }
    }

    if (statusDivX_ > 0.0f) {
        DrawVerticalDivider(ctx, statusDivX_, centerY, 14.0f, renderer.SolidBrush(theme.dividerSubtle));
    }

    // Right: quick layout toggles (Details & Large Icons)
    auto drawLayoutToggle = [&](const D2D1_RECT_F& rect, const wchar_t* glyph, bool active, HitKind kind) {
        if (icon12 == nullptr || RectWidth(rect) <= 0.0f) {
            return;
        }
        if (active) {
            UiFillRoundedRect(ctx, rect, renderer.SolidBrush(theme.selectionFill), UiMetrics::kRadiusControl);
            UiDrawRoundedRect(ctx, rect, renderer.SolidBrush(theme.selectionStroke), UiMetrics::kRadiusControl, 1.0f);
        } else if (pressed_.kind == kind) {
            UiFillRoundedRect(ctx, rect, renderer.SolidBrush(theme.controlPress), UiMetrics::kRadiusControl);
        } else if (hovered_.kind == kind) {
            UiFillRoundedRect(ctx, rect, renderer.SolidBrush(theme.controlHover), UiMetrics::kRadiusControl);
        }
        const D2D1_COLOR_F glyphColor = active
            ? theme.accent
            : (hovered_.kind == kind ? theme.text : theme.textSecondary);
        ctx->DrawTextW(glyph, static_cast<UINT32>(wcslen(glyph)), icon12, rect, renderer.SolidBrush(glyphColor));
    };

    const bool isDetails = (displayMode == FileDisplayMode::Details);
    drawLayoutToggle(statusViewDetailsRect_, kGlyphViewDetails, isDetails, HitKind::StatusViewDetails);
    drawLayoutToggle(statusViewIconsRect_, kGlyphViewLargeIcons, !isDetails, HitKind::StatusViewLargeIcons);
}

ExplorerChrome::HitTarget ExplorerChrome::HitTest(float xDip, float yDip) const {
    // Zone A — Tab Bar
    if (RectContainsPoint(lastRects_.tabBar, xDip, yDip)) {
        if (RectContainsPoint(captionCloseRect_, xDip, yDip)) return {HitKind::CaptionClose, 0};
        if (RectContainsPoint(captionMaxRect_, xDip, yDip)) return {HitKind::CaptionMaximize, 0};
        if (RectContainsPoint(captionMinRect_, xDip, yDip)) return {HitKind::CaptionMinimize, 0};
        if (RectContainsPoint(newTabRect_, xDip, yDip)) return {HitKind::NewTab, 0};
        for (size_t i = 0; i < tabLayouts_.size(); ++i) {
            const auto& tab = tabLayouts_[i];
            if (RectContainsPoint(tab.rect, xDip, yDip)) {
                if (tab.showClose && RectContainsPoint(tab.closeRect, xDip, yDip)) {
                    return {HitKind::TabClose, i};
                }
                return {HitKind::Tab, i};
            }
        }
        return {};
    }

    // Zone B — Navigation Row
    if (RectContainsPoint(lastRects_.navBar, xDip, yDip)) {
        if (RectContainsPoint(navBackRect_, xDip, yDip)) return {HitKind::NavBack, 0};
        if (RectContainsPoint(navForwardRect_, xDip, yDip)) return {HitKind::NavForward, 0};
        if (RectContainsPoint(navUpRect_, xDip, yDip)) return {HitKind::NavUp, 0};
        if (RectContainsPoint(navRefreshRect_, xDip, yDip)) return {HitKind::NavRefresh, 0};

        if (RectContainsPoint(addressBarRect_, xDip, yDip)) {
            if (!addressEditing_) {
                for (size_t i = 0; i < breadcrumbs_.size(); ++i) {
                    const auto& seg = breadcrumbs_[i];
                    if (!seg.visible) {
                        continue;
                    }
                    if (seg.hasChevron && RectContainsPoint(seg.chevronRect, xDip, yDip)) {
                        return {HitKind::BreadcrumbChevron, i};
                    }
                    if (RectContainsPoint(seg.segmentRect, xDip, yDip)) {
                        return {HitKind::BreadcrumbSegment, i};
                    }
                }
                return {HitKind::AddressBarEmpty, 0};
            }
            return {};
        }

        if (RectContainsPoint(searchBoxRect_, xDip, yDip)) {
            if (hasSearchText_ && RectContainsPoint(searchClearRect_, xDip, yDip)) {
                return {HitKind::SearchClear, 0};
            }
            if (RectContainsPoint(searchIconRect_, xDip, yDip)) {
                return {HitKind::SearchIcon, 0};
            }
            return {HitKind::SearchBoxArea, 0};
        }
        return {};
    }

    // Zone C — Command Bar
    if (RectContainsPoint(lastRects_.commandBar, xDip, yDip)) {
        if (RectContainsPoint(cmdNewRect_, xDip, yDip)) return {HitKind::CmdNew, 0};
        if (RectContainsPoint(cmdCutRect_, xDip, yDip)) return {HitKind::CmdCut, 0};
        if (RectContainsPoint(cmdCopyRect_, xDip, yDip)) return {HitKind::CmdCopy, 0};
        if (RectContainsPoint(cmdPasteRect_, xDip, yDip)) return {HitKind::CmdPaste, 0};
        if (RectContainsPoint(cmdRenameRect_, xDip, yDip)) return {HitKind::CmdRename, 0};
        if (RectContainsPoint(cmdShareRect_, xDip, yDip)) return {HitKind::CmdShare, 0};
        if (RectContainsPoint(cmdDeleteRect_, xDip, yDip)) return {HitKind::CmdDelete, 0};
        if (RectContainsPoint(cmdSortRect_, xDip, yDip)) return {HitKind::CmdSort, 0};
        if (RectContainsPoint(cmdViewRect_, xDip, yDip)) return {HitKind::CmdView, 0};
        if (RectContainsPoint(cmdSplitRect_, xDip, yDip)) return {HitKind::CmdSplitPane, 0};
        if (RectContainsPoint(cmdMoreRect_, xDip, yDip)) return {HitKind::CmdMore, 0};
        if (RectContainsPoint(cmdDetailsRect_, xDip, yDip)) return {HitKind::CmdDetails, 0};
        return {};
    }

    // Zone C2 — Contextual Search Strip
    if (searchStripVisible_ && RectContainsPoint(lastRects_.searchStrip, xDip, yDip)) {
        if (RectContainsPoint(scopeFolderRect_, xDip, yDip)) return {HitKind::SearchScopeFolder, 0};
        if (RectContainsPoint(scopeEverywhereRect_, xDip, yDip)) return {HitKind::SearchScopeEverywhere, 0};
        if (RectContainsPoint(searchStripClearRect_, xDip, yDip)) return {HitKind::SearchStripClear, 0};
        for (size_t i = 0; i < filterChips_.size(); ++i) {
            if (filterChips_[i].visible && RectContainsPoint(filterChips_[i].rect, xDip, yDip)) {
                return {HitKind::SearchFilterChip, i};
            }
        }
        return {};
    }

    // Zone G — Status Bar
    if (RectContainsPoint(lastRects_.statusBar, xDip, yDip)) {
        if (RectContainsPoint(statusIndexBadgeRect_, xDip, yDip)) return {HitKind::StatusIndexBadge, 0};
        if (RectContainsPoint(statusViewDetailsRect_, xDip, yDip)) return {HitKind::StatusViewDetails, 0};
        if (RectContainsPoint(statusViewIconsRect_, xDip, yDip)) return {HitKind::StatusViewLargeIcons, 0};
        return {};
    }

    return {};
}

bool ExplorerChrome::IsTargetEnabled(const HitTarget& target) const noexcept {
    switch (target.kind) {
        case HitKind::NavBack: return canBack_;
        case HitKind::NavForward: return canForward_;
        case HitKind::NavUp: return canUp_;
        case HitKind::CmdCut:
        case HitKind::CmdCopy:
        case HitKind::CmdRename:
        case HitKind::CmdShare:
        case HitKind::CmdDelete: return hasSelection_;
        case HitKind::CmdPaste: return canPaste_;
        default: return true;
    }
}

POINT ExplorerChrome::DipToScreenPoint(float xDip, float yDip) const {
    POINT pt{
        static_cast<LONG>(std::lround(xDip * dpiScale_)),
        static_cast<LONG>(std::lround(yDip * dpiScale_))
    };
    if (owner_ != nullptr && IsWindow(owner_)) {
        ClientToScreen(owner_, &pt);
    }
    return pt;
}

size_t ExplorerChrome::ComputeTabDropIndex(float xDip) const noexcept {
    if (tabLayouts_.empty()) {
        return 0;
    }
    for (size_t i = 0; i < tabLayouts_.size(); ++i) {
        const float midX = (tabLayouts_[i].rect.left + tabLayouts_[i].rect.right) * 0.5f;
        if (xDip < midX) {
            return i;
        }
    }
    return tabLayouts_.size() - 1;
}

bool ExplorerChrome::OnMouseMove(float xDip, float yDip) {
    bool changed = false;
    if (maximizeHovered_) {
        maximizeHovered_ = false;
        changed = true;
    }

    if (tabDragCandidate_) {
        if ((GetKeyState(VK_LBUTTON) & 0x8000) == 0) {
            tabDragCandidate_ = false;
            if (draggingTab_) {
                draggingTab_ = false;
                changed = true;
            }
            pressed_ = {};
        } else {
            dragCurrentXDip_ = xDip;
            if (!draggingTab_ && std::abs(xDip - dragStartXDip_) >= kTabDragThresholdDip) {
                draggingTab_ = true;
                changed = true;
            }
            if (draggingTab_) {
                const size_t nextTarget = ComputeTabDropIndex(xDip);
                if (nextTarget != dragTargetIndex_) {
                    dragTargetIndex_ = nextTarget;
                    changed = true;
                }
                return changed;
            }
        }
    }

    const HitTarget nextHover = HitTest(xDip, yDip);
    if (nextHover != hovered_) {
        hovered_ = nextHover;
        changed = true;
    }
    return changed;
}

bool ExplorerChrome::OnMouseLeave() {
    bool changed = false;
    if (hovered_.kind != HitKind::None) {
        hovered_ = {};
        changed = true;
    }
    if (maximizeHovered_) {
        maximizeHovered_ = false;
        changed = true;
    }
    return changed;
}

bool ExplorerChrome::OnLButtonDown(float xDip, float yDip) {
    if (addressEditing_ && !RectContainsPoint(addressBarRect_, xDip, yDip)) {
        CancelAddressEdit(false);
    }

    const HitTarget hit = HitTest(xDip, yDip);
    if (hit.kind == HitKind::None) {
        pressed_ = {};
        return false;
    }

    if (!IsTargetEnabled(hit)) {
        pressed_ = {};
        return true;
    }

    if (hit.kind == HitKind::AddressBarEmpty) {
        pressed_ = {};
        FocusAddressBar(lastCurrentPath_);
        return true;
    }

    if (hit.kind == HitKind::SearchBoxArea) {
        pressed_ = {};
        FocusSearchBox(false);
        return true;
    }

    pressed_ = hit;

    if (hit.kind == HitKind::Tab && hit.index < tabLayouts_.size()) {
        tabDragCandidate_ = true;
        draggingTab_ = false;
        dragTabIndex_ = hit.index;
        dragTargetIndex_ = hit.index;
        dragStartXDip_ = xDip;
        dragCurrentXDip_ = xDip;
        if (callbacks_.onSelectTab) {
            callbacks_.onSelectTab(hit.index);
        }
        return true;
    }

    return true;
}

bool ExplorerChrome::OnLButtonUp(float xDip, float yDip) {
    if (tabDragCandidate_) {
        const bool wasDragging = draggingTab_;
        const size_t fromIdx = dragTabIndex_;
        const size_t toIdx = dragTargetIndex_;
        tabDragCandidate_ = false;
        draggingTab_ = false;
        pressed_ = {};
        if (wasDragging && fromIdx != toIdx && callbacks_.onReorderTab) {
            callbacks_.onReorderTab(fromIdx, toIdx);
        }
        return true;
    }

    if (pressed_.kind == HitKind::None) {
        return false;
    }

    const HitTarget released = pressed_;
    pressed_ = {};

    const HitTarget current = HitTest(xDip, yDip);
    if (current != released || !IsTargetEnabled(released)) {
        return true;
    }

    switch (released.kind) {
        case HitKind::TabClose:
            if (callbacks_.onCloseTab) callbacks_.onCloseTab(released.index);
            break;
        case HitKind::NewTab:
            if (callbacks_.onNewTab) callbacks_.onNewTab();
            break;
        case HitKind::CaptionMinimize:
            if (callbacks_.onMinimize) callbacks_.onMinimize();
            break;
        case HitKind::CaptionMaximize:
            if (callbacks_.onMaximizeRestore) callbacks_.onMaximizeRestore();
            break;
        case HitKind::CaptionClose:
            if (callbacks_.onClose) callbacks_.onClose();
            break;
        case HitKind::NavBack:
            if (callbacks_.onBack) callbacks_.onBack();
            break;
        case HitKind::NavForward:
            if (callbacks_.onForward) callbacks_.onForward();
            break;
        case HitKind::NavUp:
            if (callbacks_.onUp) callbacks_.onUp();
            break;
        case HitKind::NavRefresh:
            if (callbacks_.onRefresh) callbacks_.onRefresh();
            break;
        case HitKind::BreadcrumbSegment:
            if (released.index < breadcrumbs_.size() && callbacks_.onNavigatePath) {
                callbacks_.onNavigatePath(breadcrumbs_[released.index].targetPath);
            }
            break;
        case HitKind::BreadcrumbChevron:
            if (released.index < breadcrumbs_.size() && callbacks_.onShowBreadcrumbMenu) {
                const auto& seg = breadcrumbs_[released.index];
                callbacks_.onShowBreadcrumbMenu(
                    seg.targetPath, DipToScreenPoint(seg.chevronRect.left, addressBarRect_.bottom + 2.0f));
            }
            break;
        case HitKind::SearchClear:
            SetSearchText(L"", false);
            if (callbacks_.onSearchClear) callbacks_.onSearchClear();
            break;
        case HitKind::SearchIcon:
            if (hasSearchText_) {
                if (callbacks_.onSearchSubmit) callbacks_.onSearchSubmit();
            } else {
                FocusSearchBox(true);
            }
            break;
        case HitKind::CmdNew:
            if (callbacks_.onShowNewMenu) {
                callbacks_.onShowNewMenu(DipToScreenPoint(cmdNewRect_.left, cmdNewRect_.bottom + 2.0f));
            }
            break;
        case HitKind::CmdCut:
            if (callbacks_.onCommand) callbacks_.onCommand(CommandId::Cut);
            break;
        case HitKind::CmdCopy:
            if (callbacks_.onCommand) callbacks_.onCommand(CommandId::Copy);
            break;
        case HitKind::CmdPaste:
            if (callbacks_.onCommand) callbacks_.onCommand(CommandId::Paste);
            break;
        case HitKind::CmdRename:
            if (callbacks_.onCommand) callbacks_.onCommand(CommandId::Rename);
            break;
        case HitKind::CmdShare:
            if (callbacks_.onCommand) callbacks_.onCommand(CommandId::Share);
            break;
        case HitKind::CmdDelete:
            if (callbacks_.onCommand) callbacks_.onCommand(CommandId::Delete);
            break;
        case HitKind::CmdSort:
            if (callbacks_.onShowSortMenu) {
                callbacks_.onShowSortMenu(DipToScreenPoint(cmdSortRect_.left, cmdSortRect_.bottom + 2.0f));
            }
            break;
        case HitKind::CmdView:
            if (callbacks_.onShowViewMenu) {
                callbacks_.onShowViewMenu(DipToScreenPoint(cmdViewRect_.left, cmdViewRect_.bottom + 2.0f));
            }
            break;
        case HitKind::CmdSplitPane:
            if (callbacks_.onToggleSplitPane) callbacks_.onToggleSplitPane();
            break;
        case HitKind::CmdMore:
            if (callbacks_.onShowMoreMenu) {
                callbacks_.onShowMoreMenu(DipToScreenPoint(cmdMoreRect_.left, cmdMoreRect_.bottom + 2.0f));
            }
            break;
        case HitKind::CmdDetails:
            if (callbacks_.onToggleInspector) callbacks_.onToggleInspector();
            break;
        case HitKind::SearchScopeFolder:
            if (callbacks_.onToggleSearchScope) callbacks_.onToggleSearchScope(false);
            break;
        case HitKind::SearchScopeEverywhere:
            if (callbacks_.onToggleSearchScope) callbacks_.onToggleSearchScope(true);
            break;
        case HitKind::SearchFilterChip:
            if (released.index < filterChips_.size() && callbacks_.onToggleSearchChip) {
                const auto& chip = filterChips_[released.index];
                callbacks_.onToggleSearchChip(chip.category, chip.value);
            }
            break;
        case HitKind::SearchStripClear:
            SetSearchText(L"", false);
            if (callbacks_.onSearchClear) callbacks_.onSearchClear();
            break;
        case HitKind::StatusIndexBadge:
            if (callbacks_.onIndexBadgeClick) callbacks_.onIndexBadgeClick();
            break;
        case HitKind::StatusViewDetails:
            if (callbacks_.onSetDisplayMode) callbacks_.onSetDisplayMode(FileDisplayMode::Details);
            break;
        case HitKind::StatusViewLargeIcons:
            if (callbacks_.onSetDisplayMode) callbacks_.onSetDisplayMode(FileDisplayMode::LargeIcons);
            break;
        default:
            break;
    }

    return true;
}

bool ExplorerChrome::OnMButtonUp(float xDip, float yDip) {
    const HitTarget hit = HitTest(xDip, yDip);
    if ((hit.kind == HitKind::Tab || hit.kind == HitKind::TabClose) && hit.index < tabLayouts_.size()) {
        if (callbacks_.onCloseTab) {
            callbacks_.onCloseTab(hit.index);
        }
        return true;
    }
    return false;
}

bool ExplorerChrome::OnRButtonUp(float xDip, float yDip) {
    const HitTarget hit = HitTest(xDip, yDip);
    if ((hit.kind == HitKind::Tab || hit.kind == HitKind::TabClose) && hit.index < tabLayouts_.size()) {
        if (callbacks_.onTabContextMenu) {
            callbacks_.onTabContextMenu(hit.index, DipToScreenPoint(xDip, yDip));
        }
        return true;
    }
    return false;
}

} // namespace ffui
