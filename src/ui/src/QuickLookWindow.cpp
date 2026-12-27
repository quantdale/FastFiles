#include "ExtendedPath.h"
#include "OwnedMessageDrain.h"
#include "QuickLookWindow.h"
#include "ffprotocol/WindowsPath.h"

#include <windowsx.h>

#include <algorithm>
#include <cwctype>
#include <filesystem>

#include "UITheme.h"
#include "UiStyle.h"
#include "Util.h"

namespace ffui {
namespace {

constexpr wchar_t kQuickLookClassName[] = L"FastFilesQuickLookWindow";
constexpr float kHeaderHeightDip = 44.0f;
constexpr float kCodeLineHeightDip = 18.0f;
constexpr float kGutterWidthDip = 52.0f;

bool IsCommentLine(const std::wstring& trimmed) {
    return trimmed.rfind(L"//", 0) == 0 || trimmed.rfind(L"#", 0) == 0 ||
           trimmed.rfind(L"--", 0) == 0 || trimmed.rfind(L"/*", 0) == 0 ||
           trimmed.rfind(L"* ", 0) == 0 || trimmed.rfind(L";", 0) == 0;
}

bool IsHeadingOrSectionLine(const std::wstring& trimmed) {
    return trimmed.rfind(L"# ", 0) == 0 || trimmed.rfind(L"##", 0) == 0 ||
           trimmed.rfind(L"[", 0) == 0 || trimmed.rfind(L"---", 0) == 0;
}

bool StartsWithKeyword(const std::wstring& trimmed) {
    static const wchar_t* kKeywords[] = {
        L"class ", L"struct ", L"enum ", L"namespace ", L"template", L"void ",
        L"bool ", L"int ", L"uint", L"float ", L"double ", L"const ", L"constexpr ",
        L"auto ", L"return", L"if ", L"if(", L"else", L"for ", L"for(", L"while ",
        L"switch ", L"case ", L"def ", L"import ", L"from ", L"export ", L"function ",
        L"public:", L"private:", L"protected:", L"async ", L"await ", L"fn ", L"pub ",
        L"let ", L"var ", L"type ", L"interface ", L"#include", L"#pragma", L"#define",
        L"#if", L"#endif", L"set(", L"add_", L"target_"
    };
    for (const wchar_t* kw : kKeywords) {
        if (trimmed.rfind(kw, 0) == 0) return true;
    }
    return false;
}

std::wstring TrimLeft(const std::wstring& s) {
    size_t i = 0;
    while (i < s.size() && (s[i] == L' ' || s[i] == L'\t')) ++i;
    return s.substr(i);
}

std::wstring FileNameOf(const std::wstring& path) {
    const size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? path : path.substr(slash + 1);
}

} // namespace

QuickLookWindow::QuickLookWindow() {
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, d2dFactory_.GetAddressOf());
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                        reinterpret_cast<IUnknown**>(dwriteFactory_.GetAddressOf()));
}

QuickLookWindow::~QuickLookWindow() {
    Close();
}

void QuickLookWindow::ApplyWindowChrome() {
    if (!hwnd_ || !IsWindow(hwnd_)) return;
    const bool highContrast = UiSystemHighContrast();
    ApplyImmersiveDarkTitleBar(hwnd_, darkTheme_ && !highContrast);
    static HMODULE dwm = LoadLibraryExW(L"dwmapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!dwm) return;
    using DwmSetWindowAttributeFn = HRESULT(WINAPI*)(HWND, DWORD, LPCVOID, DWORD);
    auto setAttr = reinterpret_cast<DwmSetWindowAttributeFn>(GetProcAddress(dwm, "DwmSetWindowAttribute"));
    if (!setAttr) return;
    // Windows 11 compact floating utility corners: DWMWA_WINDOW_CORNER_PREFERENCE (33) = DWMWCP_ROUNDSMALL (3).
    constexpr DWORD kDwmwaWindowCornerPreference = 33;
    constexpr DWORD kDwmwcpRoundSmall = 3;
    setAttr(hwnd_, kDwmwaWindowCornerPreference, &kDwmwcpRoundSmall, sizeof(kDwmwcpRoundSmall));
}

bool QuickLookWindow::Show(HWND owner, const std::vector<std::wstring>& siblingFiles, size_t initialIndex,
                           bool darkTheme, uint64_t previewLimitBytes) {
    if (siblingFiles.empty()) return false;
    owner_ = owner;
    files_ = siblingFiles;
    currentIndex_ = (std::min)(initialIndex, files_.size() - 1);
    darkTheme_ = darkTheme;
    previewLimitBytes_ = (std::max<uint64_t>)(previewLimitBytes, 1024 * 1024);

    if (!hwnd_) {
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = &QuickLookWindow::WindowProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpszClassName = kQuickLookClassName;
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.style = CS_DBLCLKS;
        RegisterClassExW(&wc);

        RECT ownerRect{100, 100, 1180, 780};
        if (owner && IsWindow(owner)) {
            GetWindowRect(owner, &ownerRect);
        }
        const int ownerW = (std::max)(800, static_cast<int>(ownerRect.right - ownerRect.left));
        const int ownerH = (std::max)(560, static_cast<int>(ownerRect.bottom - ownerRect.top));
        const int w = std::clamp(static_cast<int>(ownerW * 0.74), 680, 1280);
        const int h = std::clamp(static_cast<int>(ownerH * 0.78), 480, 880);
        const int x = ownerRect.left + (ownerW - w) / 2;
        const int y = ownerRect.top + (ownerH - h) / 2;

        hwnd_ = CreateWindowExW(
            WS_EX_APPWINDOW, kQuickLookClassName, L"Quick Look \u2014 FastFiles",
            WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN,
            x, y, w, h, owner, nullptr, GetModuleHandleW(nullptr), this);
        if (!hwnd_) return false;
        ApplyWindowChrome();

        callbackAlive_ = std::make_shared<std::atomic<bool>>(true);
        const HWND targetHwnd = hwnd_;
        const auto alive = callbackAlive_;
        previewController_ = std::make_unique<PreviewController>(
            [targetHwnd, alive](uint64_t requestId, PreviewResult result) {
                if (!alive->load(std::memory_order_acquire) || !targetHwnd || !IsWindow(targetHwnd)) return;
                auto* payload = new std::pair<uint64_t, PreviewResult>(requestId, std::move(result));
                if (!PostMessageW(targetHwnd, kMsgPreviewReady, 0, reinterpret_cast<LPARAM>(payload))) {
                    delete payload;
                }
            });
    } else {
        ApplyWindowChrome();
    }

    ShowWindow(hwnd_, SW_SHOW);
    SetForegroundWindow(hwnd_);
    SetFocus(hwnd_);
    LoadCurrentFile();
    return true;
}

void QuickLookWindow::Close() {
    if (callbackAlive_) {
        callbackAlive_->store(false, std::memory_order_release);
    }
    if (previewController_) {
        previewController_->Clear();
    }
    if (hwnd_ && IsWindow(hwnd_)) {
        DrainOwnedMessages(hwnd_, kMsgPreviewReady, [](const MSG& pending) {
            delete reinterpret_cast<std::pair<uint64_t, PreviewResult>*>(pending.lParam);
        });
    }
    DiscardD2DResources();
    if (hwnd_ && IsWindow(hwnd_)) {
        DestroyWindow(hwnd_);
    }
    hwnd_ = nullptr;
    trackingMouseLeave_ = false;
    hoveredBtn_ = -1;
    previewController_.reset();
    callbackAlive_.reset();
    if (owner_ && IsWindow(owner_) && IsWindowVisible(owner_)) {
        SetForegroundWindow(owner_);
        SetFocus(owner_);
    }
}

bool QuickLookWindow::CloseIfMatchingPaths(const std::vector<std::wstring>& targetPaths) {
    if (!IsOpen() || targetPaths.empty()) {
        return false;
    }
    const std::wstring current = CurrentFilePath();
    if (current.empty()) {
        return false;
    }
    for (const auto& target : targetPaths) {
        if (ffprotocol::IsSameOrDescendantWindowsPath(current, target)) {
            Close();
            return true;
        }
    }
    return false;
}

void QuickLookWindow::ApplyTheme(bool darkTheme) {
    darkTheme_ = darkTheme;
    if (hwnd_ && IsWindow(hwnd_)) {
        ApplyWindowChrome();
        InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void QuickLookWindow::LoadCurrentFile() {
    if (files_.empty() || currentIndex_ >= files_.size()) return;
    const std::wstring& path = files_[currentIndex_];
    preview_ = {};
    previewBitmap_.Reset();
    textLines_.clear();
    zoom_ = 1.0f;
    fitMode_ = true;
    panX_ = 0.0f;
    panY_ = 0.0f;
    textScrollY_ = 0.0f;
    loading_ = true;
    currentFileSize_ = 0;
    currentIsDir_ = false;

    WIN32_FILE_ATTRIBUTE_DATA attrs{};
    DWORD fileAttrs = 0;
    if (GetFileAttributesExW(ExtendedLengthPath(path).c_str(), GetFileExInfoStandard, &attrs)) {
        fileAttrs = attrs.dwFileAttributes;
        currentIsDir_ = (fileAttrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
        ULARGE_INTEGER sz{};
        sz.LowPart = attrs.nFileSizeLow;
        sz.HighPart = attrs.nFileSizeHigh;
        currentFileSize_ = sz.QuadPart;
    }

    const std::wstring title = FileNameOf(path) + L" \u2014 Quick Look";
    if (hwnd_) SetWindowTextW(hwnd_, title.c_str());

    // Strict cloud-placeholder safety: never trigger OneDrive/cloud hydration.
    if (!currentIsDir_ && (IsCloudPlaceholderAttributes(fileAttrs) || IsDehydratedCloudPlaceholderPath(path))) {
        preview_.kind = PreviewKind::None;
        preview_.state = PreviewState::CloudPlaceholder;
        loading_ = false;
    } else if (!currentIsDir_ && previewLimitBytes_ > 0 && currentFileSize_ > previewLimitBytes_) {
        preview_.kind = PreviewKind::None;
        preview_.state = PreviewState::TooLarge;
        loading_ = false;
    } else if (previewController_ && !currentIsDir_) {
        FileDescriptor desc;
        desc.path = path;
        desc.sizeBytes = currentFileSize_;
        desc.attributes = fileAttrs;
        desc.isDirectory = false;
        desc.maxBytes = previewLimitBytes_;
        currentRequestId_ = previewController_->Request(desc);
    } else {
        loading_ = false;
    }
    if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
}

void QuickLookWindow::StepFile(int delta) {
    if (files_.size() <= 1) return;
    const ptrdiff_t next = (static_cast<ptrdiff_t>(currentIndex_) + delta + static_cast<ptrdiff_t>(files_.size())) %
                           static_cast<ptrdiff_t>(files_.size());
    currentIndex_ = static_cast<size_t>(next);
    LoadCurrentFile();
}

void QuickLookWindow::RebuildLines() {
    textLines_.clear();
    if (preview_.kind != PreviewKind::Text || preview_.text.empty()) return;
    std::wstring current;
    current.reserve(128);
    for (wchar_t ch : preview_.text) {
        if (ch == L'\r') continue;
        if (ch == L'\n') {
            textLines_.push_back(std::move(current));
            current.clear();
        } else if (ch == L'\t') {
            current += L"    ";
        } else {
            current.push_back(ch);
        }
    }
    if (!current.empty() || textLines_.empty()) {
        textLines_.push_back(std::move(current));
    }
}

void QuickLookWindow::EnsureD2DResources() {
    if (!hwnd_ || !d2dFactory_ || !dwriteFactory_) return;
    if (!renderTarget_) {
        RECT rc{};
        GetClientRect(hwnd_, &rc);
        D2D1_SIZE_U sz = D2D1::SizeU(
            static_cast<UINT32>((std::max<LONG>)(1, rc.right - rc.left)),
            static_cast<UINT32>((std::max<LONG>)(1, rc.bottom - rc.top)));
        D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties();
        const float dpi = 96.0f * UiDpiScaleForWindow(hwnd_);
        props.dpiX = dpi;
        props.dpiY = dpi;
        if (SUCCEEDED(d2dFactory_->CreateHwndRenderTarget(
                props, D2D1::HwndRenderTargetProperties(hwnd_, sz), &renderTarget_)) && renderTarget_) {
            renderTarget_->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        }
    }
    if (renderTarget_ && !solidBrush_) {
        renderTarget_->CreateSolidColorBrush(D2D1::ColorF(D2D1::ColorF::White), &solidBrush_);
    }
    const wchar_t* uiFont = ffui::ResolveUiTextFontFamily(dwriteFactory_.Get());
    if (!titleFormat_) {
        dwriteFactory_->CreateTextFormat(uiFont, nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                         DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                         UiMetrics::kFontSizeBody, L"", &titleFormat_);
        if (titleFormat_) titleFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
    if (!captionFormat_) {
        dwriteFactory_->CreateTextFormat(uiFont, nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                         DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                         UiMetrics::kFontSizeCaption, L"", &captionFormat_);
        if (captionFormat_) captionFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
    if (!codeFormat_) {
        if (FAILED(dwriteFactory_->CreateTextFormat(L"Cascadia Mono", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                                    DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                                    12.5f, L"", &codeFormat_)) || !codeFormat_) {
            dwriteFactory_->CreateTextFormat(L"Consolas", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                             DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                             12.5f, L"", &codeFormat_);
        }
        if (codeFormat_) codeFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
    if (!glyphFormat_) {
        dwriteFactory_->CreateTextFormat(ffui::ResolveUiIconFontFamily(dwriteFactory_.Get()), nullptr,
                                         DWRITE_FONT_WEIGHT_NORMAL, DWRITE_FONT_STYLE_NORMAL,
                                         DWRITE_FONT_STRETCH_NORMAL, 13.0f, L"", &glyphFormat_);
        if (glyphFormat_) {
            glyphFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            glyphFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
        }
    }
    if (renderTarget_ && !previewBitmap_ && preview_.kind == PreviewKind::Image &&
        preview_.width > 0 && preview_.height > 0 && !preview_.pixels.empty()) {
        D2D1_BITMAP_PROPERTIES bProps = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED));
        renderTarget_->CreateBitmap(D2D1::SizeU(preview_.width, preview_.height),
                                    preview_.pixels.data(), preview_.width * 4, &bProps, &previewBitmap_);
    }
}

void QuickLookWindow::DiscardD2DResources() {
    previewBitmap_.Reset();
    solidBrush_.Reset();
    renderTarget_.Reset();
}

ID2D1SolidColorBrush* QuickLookWindow::SolidBrush(D2D1_COLOR_F color) {
    if (!solidBrush_ && renderTarget_) {
        renderTarget_->CreateSolidColorBrush(color, &solidBrush_);
        return solidBrush_.Get();
    }
    if (solidBrush_) {
        solidBrush_->SetColor(color);
    }
    return solidBrush_.Get();
}

void QuickLookWindow::HitTestHeaderButton(float dipX, float dipY) {
    int hit = -1;
    for (int i = 0; i < 5; ++i) {
        const auto& r = headerBtnRects_[i];
        if (dipX >= r.left && dipX <= r.right && dipY >= r.top && dipY <= r.bottom) {
            hit = i;
            break;
        }
    }
    if (hit != hoveredBtn_) {
        hoveredBtn_ = hit;
        if (hwnd_) InvalidateRect(hwnd_, nullptr, FALSE);
    }
}

void QuickLookWindow::Paint() {
    EnsureD2DResources();
    if (!renderTarget_ || !solidBrush_) return;

    const bool highContrast = UiSystemHighContrast();
    const UiTheme theme = GetUiTheme(darkTheme_);
    const D2D1_SIZE_F size = renderTarget_->GetSize();

    // Resolved Fluent 2 palette colors (single cached solidBrush_ reused for all draws).
    const D2D1_COLOR_F colCanvas = highContrast ? ToD2DColor(GetSysColor(COLOR_WINDOW)) : theme.contentLayerOpaque;
    const D2D1_COLOR_F colHeader = highContrast ? ToD2DColor(GetSysColor(COLOR_BTNFACE)) : theme.micaPlateOpaque;
    const D2D1_COLOR_F colCardFill = highContrast ? ToD2DColor(GetSysColor(COLOR_BTNFACE)) : theme.cardFill;
    const D2D1_COLOR_F colCardStroke = highContrast ? ToD2DColor(GetSysColor(COLOR_WINDOWTEXT)) : theme.cardStroke;
    const D2D1_COLOR_F colHover = highContrast ? ToD2DColor(GetSysColor(COLOR_HIGHLIGHT)) : theme.controlHover;
    const D2D1_COLOR_F colText = highContrast ? ToD2DColor(GetSysColor(COLOR_WINDOWTEXT)) : theme.text;
    const D2D1_COLOR_F colTextSec = highContrast ? ToD2DColor(GetSysColor(COLOR_WINDOWTEXT)) : theme.textSecondary;
    const D2D1_COLOR_F colTextTert = highContrast ? ToD2DColor(GetSysColor(COLOR_WINDOWTEXT)) : theme.textTertiary;
    const D2D1_COLOR_F colTextDisabled = highContrast ? ToD2DColor(GetSysColor(COLOR_GRAYTEXT)) : theme.textDisabled;
    const D2D1_COLOR_F colAccent = highContrast ? ToD2DColor(GetSysColor(COLOR_HIGHLIGHT)) : theme.accent;
    const D2D1_COLOR_F colAccentHover = highContrast ? ToD2DColor(GetSysColor(COLOR_HIGHLIGHT)) : theme.accentHover;
    const D2D1_COLOR_F colOnAccent = highContrast ? ToD2DColor(GetSysColor(COLOR_HIGHLIGHTTEXT)) : theme.textOnAccent;
    const D2D1_COLOR_F colCloseHover = highContrast ? ToD2DColor(GetSysColor(COLOR_HIGHLIGHT)) : theme.closeHoverBg;
    const D2D1_COLOR_F colCloseHoverText = highContrast
        ? ToD2DColor(GetSysColor(COLOR_HIGHLIGHTTEXT))
        : (darkTheme_ ? theme.text : theme.textOnAccent);
    const D2D1_COLOR_F colComment = highContrast ? ToD2DColor(GetSysColor(COLOR_WINDOWTEXT)) : theme.success;
    const D2D1_COLOR_F colKeyword = highContrast ? ToD2DColor(GetSysColor(COLOR_HIGHLIGHT)) : theme.accent;
    const D2D1_COLOR_F colString = highContrast ? ToD2DColor(GetSysColor(COLOR_WINDOWTEXT)) : theme.warning;

    renderTarget_->BeginDraw();
    renderTarget_->Clear(colCanvas);

    // Header bar
    renderTarget_->FillRectangle(D2D1::RectF(0.0f, 0.0f, size.width, kHeaderHeightDip), SolidBrush(colHeader));
    renderTarget_->DrawLine(D2D1::Point2F(0.0f, kHeaderHeightDip - 0.5f),
                            D2D1::Point2F(size.width, kHeaderHeightDip - 0.5f),
                            SolidBrush(colCardStroke), 1.0f);

    // Header buttons on right
    const float btnH = 28.0f;
    const float btnY = (kHeaderHeightDip - btnH) * 0.5f;
    float bx = size.width - 12.0f;
    // 4: Close
    headerBtnRects_[4] = D2D1::RectF(bx - 30.0f, btnY, bx, btnY + btnH);
    bx -= 36.0f;
    // 3: Copy Path
    headerBtnRects_[3] = D2D1::RectF(bx - 76.0f, btnY, bx, btnY + btnH);
    bx -= 82.0f;
    // 2: Open
    headerBtnRects_[2] = D2D1::RectF(bx - 56.0f, btnY, bx, btnY + btnH);
    bx -= 66.0f;
    // 1: Next
    headerBtnRects_[1] = D2D1::RectF(bx - 28.0f, btnY, bx, btnY + btnH);
    bx -= 32.0f;
    // 0: Prev
    headerBtnRects_[0] = D2D1::RectF(bx - 28.0f, btnY, bx, btnY + btnH);

    static const wchar_t* kBtnLabels[5] = {L"\uE76B", L"\uE76C", L"Open", L"Copy Path", L"\uE711"};
    const bool hasSiblings = files_.size() > 1;
    for (int i = 0; i < 5; ++i) {
        const auto& r = headerBtnRects_[i];
        const bool isHovered = (i == hoveredBtn_);
        const bool isPrimary = (i == 2);
        const bool isClose = (i == 4);
        const bool isNavDisabled = (i == 0 || i == 1) && !hasSiblings;

        D2D1_ROUNDED_RECT rr{r, UiMetrics::kRadiusControl, UiMetrics::kRadiusControl};
        D2D1_COLOR_F fillCol = colCardFill;
        D2D1_COLOR_F strokeCol = colCardStroke;
        D2D1_COLOR_F labelCol = isNavDisabled ? colTextDisabled : colText;

        if (isPrimary) {
            fillCol = isHovered ? colAccentHover : colAccent;
            strokeCol = fillCol;
            labelCol = colOnAccent;
        } else if (isClose && isHovered) {
            fillCol = colCloseHover;
            strokeCol = colCloseHover;
            labelCol = colCloseHoverText;
        } else if (isHovered && !isNavDisabled) {
            fillCol = colHover;
            if (highContrast) {
                labelCol = colOnAccent;
            }
        }

        renderTarget_->FillRoundedRectangle(&rr, SolidBrush(fillCol));
        renderTarget_->DrawRoundedRectangle(&rr, SolidBrush(strokeCol), 1.0f);

        IDWriteTextFormat* fmt = (i == 0 || i == 1 || i == 4) ? glyphFormat_.Get() : captionFormat_.Get();
        if (fmt) {
            const DWRITE_TEXT_ALIGNMENT prevAlign = fmt->GetTextAlignment();
            const DWRITE_PARAGRAPH_ALIGNMENT prevPara = fmt->GetParagraphAlignment();
            fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            renderTarget_->DrawText(kBtnLabels[i], static_cast<UINT32>(wcslen(kBtnLabels[i])), fmt, r,
                                    SolidBrush(labelCol));
            fmt->SetTextAlignment(prevAlign);
            fmt->SetParagraphAlignment(prevPara);
        }
    }

    // Header title + meta info
    const float titleRight = (std::max)(80.0f, headerBtnRects_[0].left - 12.0f);
    if (currentIndex_ < files_.size()) {
        const std::wstring fname = FileNameOf(files_[currentIndex_]);
        std::wstring meta = FormatSize(currentFileSize_);
        if (preview_.kind == PreviewKind::Image && preview_.sourceWidth > 0 && preview_.sourceHeight > 0) {
            meta += L" \u2022 " + std::to_wstring(preview_.sourceWidth) + L"\u00D7" + std::to_wstring(preview_.sourceHeight);
            if (!fitMode_) {
                meta += L" \u2022 " + std::to_wstring(static_cast<int>(zoom_ * 100.0f + 0.5f)) + L"%";
            }
        } else if (preview_.kind == PreviewKind::Text && !textLines_.empty()) {
            meta += L" \u2022 " + std::to_wstring(textLines_.size()) + L" lines";
        }
        if (files_.size() > 1) {
            meta += L" \u2022 " + std::to_wstring(currentIndex_ + 1) + L" / " + std::to_wstring(files_.size());
        }
        if (titleFormat_) {
            renderTarget_->DrawText(fname.c_str(), static_cast<UINT32>(fname.size()), titleFormat_.Get(),
                                    D2D1::RectF(14.0f, 4.0f, titleRight, 24.0f), SolidBrush(colText),
                                    D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        }
        if (captionFormat_) {
            renderTarget_->DrawText(meta.c_str(), static_cast<UINT32>(meta.size()), captionFormat_.Get(),
                                    D2D1::RectF(14.0f, 23.0f, titleRight, 41.0f), SolidBrush(colTextSec),
                                    D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        }
    }

    // Content body clip
    const D2D1_RECT_F bodyRect = D2D1::RectF(0.0f, kHeaderHeightDip, size.width, size.height);
    renderTarget_->PushAxisAlignedClip(bodyRect, D2D1_ANTIALIAS_MODE_ALIASED);

    if (loading_) {
        const float bodyW = (std::max)(1.0f, size.width);
        const float bodyH = (std::max)(1.0f, size.height - kHeaderHeightDip);
        const float cardW = (std::min)(360.0f, (std::max)(160.0f, bodyW - 48.0f));
        const float cardH = 84.0f;
        const D2D1_RECT_F cardRect = D2D1::RectF(
            (bodyW - cardW) * 0.5f,
            kHeaderHeightDip + (bodyH - cardH) * 0.5f,
            (bodyW + cardW) * 0.5f,
            kHeaderHeightDip + (bodyH + cardH) * 0.5f);
        const D2D1_ROUNDED_RECT cardRR{cardRect, UiMetrics::kRadiusSurface, UiMetrics::kRadiusSurface};
        renderTarget_->FillRoundedRectangle(&cardRR, SolidBrush(colCardFill));
        renderTarget_->DrawRoundedRectangle(&cardRR, SolidBrush(colCardStroke), 1.0f);
        if (titleFormat_) {
            titleFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            titleFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            const wchar_t* msg = L"Loading preview\u2026";
            renderTarget_->DrawText(msg, static_cast<UINT32>(wcslen(msg)), titleFormat_.Get(),
                                    cardRect, SolidBrush(colTextSec));
            titleFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
            titleFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_NEAR);
        }
    } else if (preview_.kind == PreviewKind::Image && previewBitmap_) {
        const D2D1_SIZE_F bmpSize = previewBitmap_->GetSize();
        const float availW = (std::max)(1.0f, size.width - 32.0f);
        const float availH = (std::max)(1.0f, size.height - kHeaderHeightDip - 32.0f);
        const float fitScale = (std::min)(availW / bmpSize.width, availH / bmpSize.height);
        const float scale = fitMode_ ? (std::min)(1.0f, fitScale) : zoom_;
        const float drawW = bmpSize.width * scale;
        const float drawH = bmpSize.height * scale;
        const float cx = size.width * 0.5f + panX_;
        const float cy = kHeaderHeightDip + (size.height - kHeaderHeightDip) * 0.5f + panY_;
        const D2D1_RECT_F dest = D2D1::RectF(cx - drawW * 0.5f, cy - drawH * 0.5f,
                                             cx + drawW * 0.5f, cy + drawH * 0.5f);
        renderTarget_->DrawBitmap(previewBitmap_.Get(), dest, 1.0f, D2D1_BITMAP_INTERPOLATION_MODE_LINEAR);
        renderTarget_->DrawRectangle(dest, SolidBrush(colCardStroke), 1.0f);
    } else if (preview_.kind == PreviewKind::Text && !textLines_.empty() && codeFormat_) {
        const float contentH = size.height - kHeaderHeightDip;
        // Gutter background
        renderTarget_->FillRectangle(D2D1::RectF(0.0f, kHeaderHeightDip, kGutterWidthDip, size.height),
                                     SolidBrush(colHeader));
        renderTarget_->DrawLine(D2D1::Point2F(kGutterWidthDip, kHeaderHeightDip),
                                D2D1::Point2F(kGutterWidthDip, size.height),
                                SolidBrush(colCardStroke), 1.0f);
        const size_t firstLine = static_cast<size_t>((std::max)(0.0f, textScrollY_ / kCodeLineHeightDip));
        const size_t visibleLines = static_cast<size_t>(contentH / kCodeLineHeightDip) + 2;
        const size_t endLine = (std::min)(textLines_.size(), firstLine + visibleLines);
        for (size_t ln = firstLine; ln < endLine; ++ln) {
            const float y = kHeaderHeightDip + 8.0f + static_cast<float>(ln) * kCodeLineHeightDip - textScrollY_;
            const std::wstring lnNum = std::to_wstring(ln + 1);
            codeFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            renderTarget_->DrawText(lnNum.c_str(), static_cast<UINT32>(lnNum.size()), codeFormat_.Get(),
                                    D2D1::RectF(4.0f, y, kGutterWidthDip - 8.0f, y + kCodeLineHeightDip),
                                    SolidBrush(colTextTert));
            codeFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

            const std::wstring& line = textLines_[ln];
            const std::wstring trimmed = TrimLeft(line);
            D2D1_COLOR_F lineCol = colText;
            if (!preview_.isArchiveListing) {
                if (IsCommentLine(trimmed)) lineCol = colComment;
                else if (IsHeadingOrSectionLine(trimmed) || StartsWithKeyword(trimmed)) lineCol = colKeyword;
                else if (!trimmed.empty() && (trimmed.front() == L'"' || trimmed.front() == L'\'')) lineCol = colString;
            } else if (ln == 0) {
                lineCol = colAccent;
            }
            renderTarget_->DrawText(line.c_str(), static_cast<UINT32>(line.size()), codeFormat_.Get(),
                                    D2D1::RectF(kGutterWidthDip + 12.0f, y, size.width - 14.0f, y + kCodeLineHeightDip),
                                    SolidBrush(lineCol),
                                    D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        }
        // Thin scrollbar
        const float totalH = static_cast<float>(textLines_.size()) * kCodeLineHeightDip + 24.0f;
        if (totalH > contentH) {
            const float thumbH = (std::max)(28.0f, contentH * (contentH / totalH));
            const float maxScroll = (std::max)(1.0f, totalH - contentH);
            const float thumbY = kHeaderHeightDip + (contentH - thumbH) * std::clamp(textScrollY_ / maxScroll, 0.0f, 1.0f);
            D2D1_ROUNDED_RECT sb{D2D1::RectF(size.width - 7.0f, thumbY + 2.0f, size.width - 2.0f, thumbY + thumbH - 2.0f), 2.5f, 2.5f};
            renderTarget_->FillRoundedRectangle(&sb, SolidBrush(colTextTert));
        }
    } else {
        // Fluent 2 centered metadata/state fallback card
        const std::wstring path = currentIndex_ < files_.size() ? files_[currentIndex_] : L"";
        std::wstring cardTitle;
        std::wstring cardBody;
        if (preview_.state == PreviewState::CloudPlaceholder) {
            const auto pres = ResolvePreviewStatePresentation(PreviewState::CloudPlaceholder);
            cardTitle = pres.title ? pres.title : L"Cloud file (online-only)";
            cardBody = pres.message ? pres.message : L"Open to download this cloud file.";
        } else if (preview_.state == PreviewState::TooLarge) {
            cardTitle = L"Preview too large";
            cardBody = L"File exceeds Quick Look preview size limit. Click Open to view.";
        } else if (currentIsDir_) {
            cardTitle = L"Folder";
            cardBody = L"Press Enter in FastFiles to browse this folder.";
        } else {
            cardTitle = L"No inline preview available";
            cardBody = L"FastFiles cannot display an inline preview for this file type.";
        }

        const float bodyW = (std::max)(1.0f, size.width);
        const float bodyH = (std::max)(1.0f, size.height - kHeaderHeightDip);
        const float cardW = (std::min)(540.0f, (std::max)(220.0f, bodyW - 48.0f));
        const float cardH = 128.0f;
        const D2D1_RECT_F cardRect = D2D1::RectF(
            (bodyW - cardW) * 0.5f,
            kHeaderHeightDip + (bodyH - cardH) * 0.5f,
            (bodyW + cardW) * 0.5f,
            kHeaderHeightDip + (bodyH + cardH) * 0.5f);
        const D2D1_ROUNDED_RECT cardRR{cardRect, UiMetrics::kRadiusSurface, UiMetrics::kRadiusSurface};
        renderTarget_->FillRoundedRectangle(&cardRR, SolidBrush(colCardFill));
        renderTarget_->DrawRoundedRectangle(&cardRR, SolidBrush(colCardStroke), 1.0f);

        const float padX = 20.0f;
        if (titleFormat_) {
            titleFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            renderTarget_->DrawText(cardTitle.c_str(), static_cast<UINT32>(cardTitle.size()), titleFormat_.Get(),
                                    D2D1::RectF(cardRect.left + padX, cardRect.top + 22.0f,
                                                cardRect.right - padX, cardRect.top + 48.0f),
                                    SolidBrush(colText),
                                    D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            titleFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }
        if (captionFormat_) {
            captionFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            renderTarget_->DrawText(cardBody.c_str(), static_cast<UINT32>(cardBody.size()), captionFormat_.Get(),
                                    D2D1::RectF(cardRect.left + padX, cardRect.top + 54.0f,
                                                cardRect.right - padX, cardRect.top + 78.0f),
                                    SolidBrush(colTextSec),
                                    D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            if (!path.empty()) {
                renderTarget_->DrawText(path.c_str(), static_cast<UINT32>(path.size()), captionFormat_.Get(),
                                        D2D1::RectF(cardRect.left + padX, cardRect.top + 84.0f,
                                                    cardRect.right - padX, cardRect.bottom - 16.0f),
                                        SolidBrush(colTextTert),
                                        D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            }
            captionFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }
    }

    renderTarget_->PopAxisAlignedClip();

    if (renderTarget_->EndDraw() == D2DERR_RECREATE_TARGET) {
        DiscardD2DResources();
    }
}

LRESULT CALLBACK QuickLookWindow::WindowProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_NCCREATE) {
        auto* cs = reinterpret_cast<CREATESTRUCTW*>(lParam);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(cs->lpCreateParams));
        return DefWindowProcW(hwnd, message, wParam, lParam);
    }
    auto* self = reinterpret_cast<QuickLookWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    return self ? self->HandleMessage(hwnd, message, wParam, lParam) : DefWindowProcW(hwnd, message, wParam, lParam);
}

LRESULT QuickLookWindow::HandleMessage(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam) {
    switch (message) {
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            Paint();
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_SIZE:
            if (renderTarget_) {
                renderTarget_->Resize(D2D1::SizeU(LOWORD(lParam), HIWORD(lParam)));
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case WM_DPICHANGED: {
            const UINT dpi = HIWORD(wParam);
            if (renderTarget_ && dpi > 0) {
                const float fDpi = static_cast<float>(dpi);
                renderTarget_->SetDpi(fDpi, fDpi);
            }
            if (lParam != 0) {
                const auto* suggested = reinterpret_cast<const RECT*>(lParam);
                SetWindowPos(hwnd, nullptr, suggested->left, suggested->top,
                             suggested->right - suggested->left,
                             suggested->bottom - suggested->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        }
        case WM_THEMECHANGED:
        case WM_SETTINGCHANGE:
            ApplyWindowChrome();
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;
        case kMsgPreviewReady: {
            std::unique_ptr<std::pair<uint64_t, PreviewResult>> payload(
                reinterpret_cast<std::pair<uint64_t, PreviewResult>*>(lParam));
            if (payload && payload->first == currentRequestId_) {
                preview_ = std::move(payload->second);
                previewBitmap_.Reset();
                loading_ = false;
                RebuildLines();
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_KEYDOWN: {
            if (wParam == VK_ESCAPE || wParam == VK_SPACE) {
                Close();
                return 0;
            }
            if (wParam == VK_LEFT || (wParam == VK_UP && preview_.kind != PreviewKind::Text)) {
                StepFile(-1);
                return 0;
            }
            if (wParam == VK_RIGHT || (wParam == VK_DOWN && preview_.kind != PreviewKind::Text)) {
                StepFile(1);
                return 0;
            }
            if (preview_.kind == PreviewKind::Text) {
                RECT rc{};
                GetClientRect(hwnd, &rc);
                const float contentH = static_cast<float>(rc.bottom - rc.top) / UiDpiScaleForWindow(hwnd) - kHeaderHeightDip;
                const float maxScroll = (std::max)(0.0f, static_cast<float>(textLines_.size()) * kCodeLineHeightDip + 24.0f - contentH);
                if (wParam == VK_DOWN) textScrollY_ = std::clamp(textScrollY_ + kCodeLineHeightDip * 2.0f, 0.0f, maxScroll);
                else if (wParam == VK_UP) textScrollY_ = std::clamp(textScrollY_ - kCodeLineHeightDip * 2.0f, 0.0f, maxScroll);
                else if (wParam == VK_NEXT) textScrollY_ = std::clamp(textScrollY_ + contentH * 0.85f, 0.0f, maxScroll);
                else if (wParam == VK_PRIOR) textScrollY_ = std::clamp(textScrollY_ - contentH * 0.85f, 0.0f, maxScroll);
                else if (wParam == VK_HOME) textScrollY_ = 0.0f;
                else if (wParam == VK_END) textScrollY_ = maxScroll;
                InvalidateRect(hwnd, nullptr, FALSE);
                return 0;
            }
            if (wParam == VK_RETURN && currentIndex_ < files_.size() && openFileCb_) {
                const std::wstring p = files_[currentIndex_];
                Close();
                openFileCb_(p);
                return 0;
            }
            return 0;
        }
        case WM_MOUSEWHEEL: {
            const int delta = GET_WHEEL_DELTA_WPARAM(wParam);
            if (preview_.kind == PreviewKind::Image) {
                if (fitMode_ && previewBitmap_) {
                    RECT rc{};
                    GetClientRect(hwnd, &rc);
                    const float dpi = UiDpiScaleForWindow(hwnd);
                    const float availW = (std::max)(1.0f, static_cast<float>(rc.right - rc.left) / dpi - 32.0f);
                    const float availH = (std::max)(1.0f, static_cast<float>(rc.bottom - rc.top) / dpi - kHeaderHeightDip - 32.0f);
                    const D2D1_SIZE_F bs = previewBitmap_->GetSize();
                    zoom_ = (std::min)(1.0f, (std::min)(availW / bs.width, availH / bs.height));
                    fitMode_ = false;
                }
                const float factor = delta > 0 ? 1.18f : (1.0f / 1.18f);
                zoom_ = std::clamp(zoom_ * factor, 0.15f, 8.0f);
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (preview_.kind == PreviewKind::Text) {
                RECT rc{};
                GetClientRect(hwnd, &rc);
                const float contentH = static_cast<float>(rc.bottom - rc.top) / UiDpiScaleForWindow(hwnd) - kHeaderHeightDip;
                const float maxScroll = (std::max)(0.0f, static_cast<float>(textLines_.size()) * kCodeLineHeightDip + 24.0f - contentH);
                textScrollY_ = std::clamp(textScrollY_ - (static_cast<float>(delta) / 120.0f) * kCodeLineHeightDip * 4.0f, 0.0f, maxScroll);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            const float dpi = UiDpiScaleForWindow(hwnd);
            const float x = static_cast<float>(GET_X_LPARAM(lParam)) / dpi;
            const float y = static_cast<float>(GET_Y_LPARAM(lParam)) / dpi;
            if (y <= kHeaderHeightDip) {
                for (int i = 0; i < 5; ++i) {
                    const auto& r = headerBtnRects_[i];
                    if (x >= r.left && x <= r.right && y >= r.top && y <= r.bottom) {
                        if (i == 0) StepFile(-1);
                        else if (i == 1) StepFile(1);
                        else if (i == 2 && currentIndex_ < files_.size() && openFileCb_) {
                            const std::wstring p = files_[currentIndex_];
                            Close();
                            openFileCb_(p);
                        } else if (i == 3 && currentIndex_ < files_.size() && copyPathCb_) {
                            copyPathCb_(files_[currentIndex_]);
                        } else if (i == 4) {
                            Close();
                        }
                        return 0;
                    }
                }
            } else if (preview_.kind == PreviewKind::Image) {
                panning_ = true;
                lastMouse_ = {GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
                SetCapture(hwnd);
            }
            return 0;
        }
        case WM_LBUTTONDBLCLK: {
            const float dpi = UiDpiScaleForWindow(hwnd);
            const float y = static_cast<float>(GET_Y_LPARAM(lParam)) / dpi;
            if (y > kHeaderHeightDip && preview_.kind == PreviewKind::Image) {
                fitMode_ = !fitMode_;
                if (!fitMode_) zoom_ = 1.0f;
                panX_ = 0.0f;
                panY_ = 0.0f;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_MOUSEMOVE: {
            if (!trackingMouseLeave_) {
                TRACKMOUSEEVENT tme{};
                tme.cbSize = sizeof(tme);
                tme.dwFlags = TME_LEAVE;
                tme.hwndTrack = hwnd;
                if (TrackMouseEvent(&tme) != FALSE) {
                    trackingMouseLeave_ = true;
                }
            }
            const float dpi = UiDpiScaleForWindow(hwnd);
            if (panning_) {
                const int mx = GET_X_LPARAM(lParam);
                const int my = GET_Y_LPARAM(lParam);
                panX_ += static_cast<float>(mx - lastMouse_.x) / dpi;
                panY_ += static_cast<float>(my - lastMouse_.y) / dpi;
                lastMouse_ = {mx, my};
                InvalidateRect(hwnd, nullptr, FALSE);
            } else {
                HitTestHeaderButton(static_cast<float>(GET_X_LPARAM(lParam)) / dpi,
                                    static_cast<float>(GET_Y_LPARAM(lParam)) / dpi);
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            trackingMouseLeave_ = false;
            if (hoveredBtn_ != -1) {
                hoveredBtn_ = -1;
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        case WM_LBUTTONUP:
            if (panning_) {
                panning_ = false;
                ReleaseCapture();
            }
            return 0;
        case WM_CLOSE:
            Close();
            return 0;
        case WM_DESTROY:
            if (callbackAlive_) {
                callbackAlive_->store(false, std::memory_order_release);
            }
            if (previewController_) {
                previewController_->Clear();
            }
            DrainOwnedMessages(hwnd, kMsgPreviewReady, [](const MSG& pending) {
                delete reinterpret_cast<std::pair<uint64_t, PreviewResult>*>(pending.lParam);
            });
            DiscardD2DResources();
            hwnd_ = nullptr;
            trackingMouseLeave_ = false;
            hoveredBtn_ = -1;
            previewController_.reset();
            callbackAlive_.reset();
            return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

} // namespace ffui
