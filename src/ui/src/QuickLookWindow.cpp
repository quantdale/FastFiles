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

float WindowDpiScale(HWND hwnd) {
    const UINT dpi = hwnd ? GetDpiForWindow(hwnd) : 96;
    return dpi > 0 ? static_cast<float>(dpi) / 96.0f : 1.0f;
}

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
        ApplyImmersiveDarkTitleBar(hwnd_, darkTheme_ && !UiSystemHighContrast());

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
        ApplyImmersiveDarkTitleBar(hwnd_, darkTheme_ && !UiSystemHighContrast());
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
        ApplyImmersiveDarkTitleBar(hwnd_, darkTheme_ && !UiSystemHighContrast());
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
        const float dpi = 96.0f * WindowDpiScale(hwnd_);
        props.dpiX = dpi;
        props.dpiY = dpi;
        d2dFactory_->CreateHwndRenderTarget(props, D2D1::HwndRenderTargetProperties(hwnd_, sz), &renderTarget_);
    }
    if (!titleFormat_) {
        dwriteFactory_->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_SEMI_BOLD,
                                         DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                         14.0f, L"", &titleFormat_);
        if (titleFormat_) titleFormat_->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    }
    if (!captionFormat_) {
        dwriteFactory_->CreateTextFormat(L"Segoe UI", nullptr, DWRITE_FONT_WEIGHT_NORMAL,
                                         DWRITE_FONT_STYLE_NORMAL, DWRITE_FONT_STRETCH_NORMAL,
                                         12.0f, L"", &captionFormat_);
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
    renderTarget_.Reset();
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
    if (!renderTarget_) return;

    const bool highContrast = UiSystemHighContrast();
    const UiTheme theme = GetUiTheme(darkTheme_);
    const D2D1_SIZE_F size = renderTarget_->GetSize();

    renderTarget_->BeginDraw();
    renderTarget_->Clear(highContrast ? ToD2DColor(GetSysColor(COLOR_WINDOW)) : theme.background);

    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> surfaceBrush;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> borderBrush;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> textBrush;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> secBrush;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> accentBrush;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> hoverBrush;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> hoverTextBrush;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> commentBrush;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> keywordBrush;
    Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> stringBrush;

    renderTarget_->CreateSolidColorBrush(highContrast ? ToD2DColor(GetSysColor(COLOR_BTNFACE)) : theme.surfaceElevated, &surfaceBrush);
    renderTarget_->CreateSolidColorBrush(highContrast ? ToD2DColor(GetSysColor(COLOR_WINDOWTEXT)) : theme.dividerSubtle, &borderBrush);
    renderTarget_->CreateSolidColorBrush(highContrast ? ToD2DColor(GetSysColor(COLOR_WINDOWTEXT)) : theme.text, &textBrush);
    renderTarget_->CreateSolidColorBrush(highContrast ? ToD2DColor(GetSysColor(COLOR_WINDOWTEXT)) : theme.textSecondary, &secBrush);
    renderTarget_->CreateSolidColorBrush(highContrast ? ToD2DColor(GetSysColor(COLOR_HIGHLIGHT)) : theme.accent, &accentBrush);
    renderTarget_->CreateSolidColorBrush(highContrast ? ToD2DColor(GetSysColor(COLOR_HIGHLIGHT)) : theme.hoverOverlay, &hoverBrush);
    renderTarget_->CreateSolidColorBrush(highContrast ? ToD2DColor(GetSysColor(COLOR_HIGHLIGHTTEXT)) : theme.text, &hoverTextBrush);
    renderTarget_->CreateSolidColorBrush(
        highContrast ? ToD2DColor(GetSysColor(COLOR_WINDOWTEXT))
                     : (darkTheme_ ? D2D1::ColorF(0.45f, 0.72f, 0.45f, 1.0f) : D2D1::ColorF(0.10f, 0.48f, 0.16f, 1.0f)),
        &commentBrush);
    renderTarget_->CreateSolidColorBrush(
        highContrast ? ToD2DColor(GetSysColor(COLOR_HIGHLIGHT))
                     : (darkTheme_ ? D2D1::ColorF(0.42f, 0.68f, 0.98f, 1.0f) : D2D1::ColorF(0.05f, 0.30f, 0.72f, 1.0f)),
        &keywordBrush);
    renderTarget_->CreateSolidColorBrush(
        highContrast ? ToD2DColor(GetSysColor(COLOR_WINDOWTEXT))
                     : (darkTheme_ ? D2D1::ColorF(0.86f, 0.64f, 0.44f, 1.0f) : D2D1::ColorF(0.62f, 0.24f, 0.08f, 1.0f)),
        &stringBrush);

    // Header bar
    renderTarget_->FillRectangle(D2D1::RectF(0.0f, 0.0f, size.width, kHeaderHeightDip), surfaceBrush.Get());
    renderTarget_->DrawLine(D2D1::Point2F(0.0f, kHeaderHeightDip - 0.5f),
                            D2D1::Point2F(size.width, kHeaderHeightDip - 0.5f), borderBrush.Get(), 1.0f);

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
    for (int i = 0; i < 5; ++i) {
        const auto& r = headerBtnRects_[i];
        D2D1_ROUNDED_RECT rr{r, 5.0f, 5.0f};
        if (i == hoveredBtn_) {
            renderTarget_->FillRoundedRectangle(&rr, hoverBrush.Get());
        } else if (i == 2 && !highContrast) {
            D2D1_COLOR_F accentSoft = theme.accent;
            accentSoft.a = 0.20f;
            Microsoft::WRL::ComPtr<ID2D1SolidColorBrush> ab;
            if (SUCCEEDED(renderTarget_->CreateSolidColorBrush(accentSoft, &ab)) && ab) {
                renderTarget_->FillRoundedRectangle(&rr, ab.Get());
            }
        }
        renderTarget_->DrawRoundedRectangle(&rr, borderBrush.Get(), 1.0f);
        IDWriteTextFormat* fmt = (i == 0 || i == 1 || i == 4) ? glyphFormat_.Get() : captionFormat_.Get();
        if (fmt) {
            DWRITE_TEXT_ALIGNMENT prev = fmt->GetTextAlignment();
            fmt->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            fmt->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            ID2D1SolidColorBrush* btnText = (i == hoveredBtn_ && highContrast)
                ? hoverTextBrush.Get()
                : ((i == 2) ? accentBrush.Get() : textBrush.Get());
            renderTarget_->DrawText(kBtnLabels[i], static_cast<UINT32>(wcslen(kBtnLabels[i])), fmt, r, btnText);
            fmt->SetTextAlignment(prev);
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
                                    D2D1::RectF(14.0f, 4.0f, titleRight, 24.0f), textBrush.Get(),
                                    D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        }
        if (captionFormat_) {
            renderTarget_->DrawText(meta.c_str(), static_cast<UINT32>(meta.size()), captionFormat_.Get(),
                                    D2D1::RectF(14.0f, 23.0f, titleRight, 41.0f), secBrush.Get(),
                                    D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        }
    }

    // Content body clip
    const D2D1_RECT_F bodyRect = D2D1::RectF(0.0f, kHeaderHeightDip, size.width, size.height);
    renderTarget_->PushAxisAlignedClip(bodyRect, D2D1_ANTIALIAS_MODE_ALIASED);

    if (loading_) {
        if (titleFormat_) {
            titleFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            titleFormat_->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
            const wchar_t* msg = L"Loading preview\u2026";
            renderTarget_->DrawText(msg, static_cast<UINT32>(wcslen(msg)), titleFormat_.Get(), bodyRect, secBrush.Get());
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
    } else if (preview_.kind == PreviewKind::Text && !textLines_.empty() && codeFormat_) {
        const float contentH = size.height - kHeaderHeightDip;
        // Gutter background
        renderTarget_->FillRectangle(D2D1::RectF(0.0f, kHeaderHeightDip, kGutterWidthDip, size.height), surfaceBrush.Get());
        renderTarget_->DrawLine(D2D1::Point2F(kGutterWidthDip, kHeaderHeightDip),
                                D2D1::Point2F(kGutterWidthDip, size.height), borderBrush.Get(), 1.0f);
        const size_t firstLine = static_cast<size_t>((std::max)(0.0f, textScrollY_ / kCodeLineHeightDip));
        const size_t visibleLines = static_cast<size_t>(contentH / kCodeLineHeightDip) + 2;
        const size_t endLine = (std::min)(textLines_.size(), firstLine + visibleLines);
        for (size_t ln = firstLine; ln < endLine; ++ln) {
            const float y = kHeaderHeightDip + 8.0f + static_cast<float>(ln) * kCodeLineHeightDip - textScrollY_;
            const std::wstring lnNum = std::to_wstring(ln + 1);
            codeFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_TRAILING);
            renderTarget_->DrawText(lnNum.c_str(), static_cast<UINT32>(lnNum.size()), codeFormat_.Get(),
                                    D2D1::RectF(4.0f, y, kGutterWidthDip - 8.0f, y + kCodeLineHeightDip), secBrush.Get());
            codeFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);

            const std::wstring& line = textLines_[ln];
            const std::wstring trimmed = TrimLeft(line);
            ID2D1SolidColorBrush* lineBrush = textBrush.Get();
            if (!preview_.isArchiveListing) {
                if (IsCommentLine(trimmed)) lineBrush = commentBrush.Get();
                else if (IsHeadingOrSectionLine(trimmed) || StartsWithKeyword(trimmed)) lineBrush = keywordBrush.Get();
                else if (!trimmed.empty() && (trimmed.front() == L'"' || trimmed.front() == L'\'')) lineBrush = stringBrush.Get();
            } else if (ln == 0) {
                lineBrush = accentBrush.Get();
            }
            renderTarget_->DrawText(line.c_str(), static_cast<UINT32>(line.size()), codeFormat_.Get(),
                                    D2D1::RectF(kGutterWidthDip + 12.0f, y, size.width - 14.0f, y + kCodeLineHeightDip),
                                    lineBrush, D2D1_DRAW_TEXT_OPTIONS_CLIP | D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
        }
        // Thin scrollbar
        const float totalH = static_cast<float>(textLines_.size()) * kCodeLineHeightDip + 24.0f;
        if (totalH > contentH) {
            const float thumbH = (std::max)(28.0f, contentH * (contentH / totalH));
            const float maxScroll = (std::max)(1.0f, totalH - contentH);
            const float thumbY = kHeaderHeightDip + (contentH - thumbH) * std::clamp(textScrollY_ / maxScroll, 0.0f, 1.0f);
            D2D1_ROUNDED_RECT sb{D2D1::RectF(size.width - 7.0f, thumbY + 2.0f, size.width - 2.0f, thumbY + thumbH - 2.0f), 2.5f, 2.5f};
            renderTarget_->FillRoundedRectangle(&sb, secBrush.Get());
        }
    } else {
        // Metadata fallback card
        const std::wstring path = currentIndex_ < files_.size() ? files_[currentIndex_] : L"";
        const std::wstring msg = preview_.state == PreviewState::CloudPlaceholder
            ? std::wstring(ResolvePreviewStatePresentation(PreviewState::CloudPlaceholder).message)
            : (preview_.state == PreviewState::TooLarge
                ? L"File exceeds Quick Look preview size limit. Click Open to view."
                : (currentIsDir_ ? L"Folder \u2014 press Enter in FastFiles to browse." : L"No inline preview available for this file type."));
        if (titleFormat_) {
            titleFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            renderTarget_->DrawText(msg.c_str(), static_cast<UINT32>(msg.size()), titleFormat_.Get(),
                                    D2D1::RectF(24.0f, kHeaderHeightDip + (size.height - kHeaderHeightDip) * 0.42f,
                                                size.width - 24.0f, size.height - 40.0f), secBrush.Get(),
                                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
            titleFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_LEADING);
        }
        if (captionFormat_ && !path.empty()) {
            captionFormat_->SetTextAlignment(DWRITE_TEXT_ALIGNMENT_CENTER);
            renderTarget_->DrawText(path.c_str(), static_cast<UINT32>(path.size()), captionFormat_.Get(),
                                    D2D1::RectF(24.0f, kHeaderHeightDip + (size.height - kHeaderHeightDip) * 0.52f,
                                                size.width - 24.0f, size.height - 20.0f), secBrush.Get(),
                                    D2D1_DRAW_TEXT_OPTIONS_ENABLE_COLOR_FONT);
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
            ApplyImmersiveDarkTitleBar(hwnd, darkTheme_ && !UiSystemHighContrast());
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
                const float contentH = (rc.bottom - rc.top) / WindowDpiScale(hwnd) - kHeaderHeightDip;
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
                    const float dpi = WindowDpiScale(hwnd);
                    const float availW = (std::max)(1.0f, (rc.right - rc.left) / dpi - 32.0f);
                    const float availH = (std::max)(1.0f, (rc.bottom - rc.top) / dpi - kHeaderHeightDip - 32.0f);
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
                const float contentH = (rc.bottom - rc.top) / WindowDpiScale(hwnd) - kHeaderHeightDip;
                const float maxScroll = (std::max)(0.0f, static_cast<float>(textLines_.size()) * kCodeLineHeightDip + 24.0f - contentH);
                textScrollY_ = std::clamp(textScrollY_ - (static_cast<float>(delta) / 120.0f) * kCodeLineHeightDip * 4.0f, 0.0f, maxScroll);
                InvalidateRect(hwnd, nullptr, FALSE);
            }
            return 0;
        }
        case WM_LBUTTONDOWN: {
            const float dpi = WindowDpiScale(hwnd);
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
            const float dpi = WindowDpiScale(hwnd);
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
            const float dpi = WindowDpiScale(hwnd);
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
            previewController_.reset();
            callbackAlive_.reset();
            return 0;
    }
    return DefWindowProcW(hwnd, message, wParam, lParam);
}

} // namespace ffui
