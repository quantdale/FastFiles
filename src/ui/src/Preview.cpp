#include "ExtendedPath.h"
#include "Preview.h"
#include "ffprotocol/WindowsPath.h"

#include <algorithm>
#include <chrono>
#include <cstring>
#include <cwctype>
#include <initializer_list>
#include <thread>
#include <windows.h>
#include <winternl.h>
#include <cfapi.h>
#include <shobjidl.h>
#include <wincodec.h>
#include <wrl/client.h>

namespace ffui {
namespace {

std::wstring ExtensionOf(const std::wstring& path) {
    const size_t dot = path.find_last_of(L'.');
    const size_t slash = path.find_last_of(L"\\/");
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash)) {
        return L"";
    }
    std::wstring extension = path.substr(dot);
    std::transform(extension.begin(), extension.end(), extension.begin(), [](wchar_t character) {
        return static_cast<wchar_t>(towlower(character));
    });
    return extension;
}

bool HasExtension(const std::wstring& path, std::initializer_list<const wchar_t*> extensions) {
    const std::wstring extension = ExtensionOf(path);
    return std::any_of(extensions.begin(), extensions.end(), [&extension](const wchar_t* candidate) {
        return extension == candidate;
    });
}

struct UniqueHandle {
    HANDLE handle = INVALID_HANDLE_VALUE;

    UniqueHandle() noexcept = default;
    explicit UniqueHandle(HANDLE h) noexcept : handle(h) {}
    ~UniqueHandle() { reset(); }

    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;

    UniqueHandle(UniqueHandle&& other) noexcept : handle(other.handle) {
        other.handle = INVALID_HANDLE_VALUE;
    }

    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            reset();
            handle = other.handle;
            other.handle = INVALID_HANDLE_VALUE;
        }
        return *this;
    }

    void reset(HANDLE next = INVALID_HANDLE_VALUE) noexcept {
        if (handle != INVALID_HANDLE_VALUE && handle != nullptr) {
            CloseHandle(handle);
        }
        handle = next;
    }

    HANDLE get() const noexcept { return handle; }
    explicit operator bool() const noexcept {
        return handle != INVALID_HANDLE_VALUE && handle != nullptr;
    }
};

// ui-v3 preview: map a Win32 open/read error onto a deliberate preview state.
// Access denied is its own state so the pane can explain the difference
// between "not allowed" and "not there anymore".
PreviewState StateForFileError(DWORD error) {
    if (error == ERROR_ACCESS_DENIED) {
        return PreviewState::PermissionDenied;
    }
    return PreviewState::Unavailable;
}

bool IsCloudPlaceholderFile(const FileDescriptor& descriptor) {
    if (descriptor.isDirectory ||
        (descriptor.attributes != INVALID_FILE_ATTRIBUTES &&
         (descriptor.attributes & FILE_ATTRIBUTE_DIRECTORY) != 0)) {
        return false;
    }
    if (IsCloudPlaceholderAttributes(descriptor.attributes)) {
        return true;
    }
    if (!descriptor.path.empty()) {
        return IsDehydratedCloudPlaceholderPath(descriptor.path);
    }
    return false;
}

class ImagePreviewProvider final : public IPreviewProvider {
public:
    MatchResult GetPriority(const FileDescriptor& descriptor) const override {
        return HasExtension(descriptor.path, {L".jpg", L".jpeg", L".png", L".bmp", L".gif", L".tiff",
                                               L".tif", L".webp", L".ico", L".jfif", L".heic", L".heif", L".avif"})
            ? MatchResult::ExtensionMatch : MatchResult::NoMatch;
    }

    PreviewResult CreatePreview(const FileDescriptor& descriptor, const CancellationToken& cancellation) const override {
        if (cancellation.IsCancelled()) {
            return {};
        }
        if (IsCloudPlaceholderFile(descriptor)) {
            PreviewResult cloud;
            cloud.state = PreviewState::CloudPlaceholder;
            return cloud;
        }
        Microsoft::WRL::ComPtr<IWICImagingFactory> factory;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory)))) {
            return {};
        }
        const std::wstring openPath = ExtendedLengthPath(descriptor.path);
        UniqueHandle file(CreateFileW(openPath.c_str(), GENERIC_READ,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_NO_RECALL, nullptr));
        if (!file) {
            PreviewResult failure;
            failure.state = StateForFileError(GetLastError());
            return failure;
        }
        Microsoft::WRL::ComPtr<IWICBitmapDecoder> decoder;
        const HRESULT openResult = factory->CreateDecoderFromFileHandle(
            reinterpret_cast<ULONG_PTR>(file.get()), nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
        if (FAILED(openResult)) {
            PreviewResult failure;
            failure.state =
                HRESULT_FACILITY(openResult) == FACILITY_WIN32 && HRESULT_CODE(openResult) == ERROR_ACCESS_DENIED
                    ? PreviewState::PermissionDenied : PreviewState::Unsupported;
            return failure;
        }
        Microsoft::WRL::ComPtr<IWICBitmapFrameDecode> frame;
        if (FAILED(decoder->GetFrame(0, &frame))) {
            return {};
        }
        UINT width = 0;
        UINT height = 0;
        if (FAILED(frame->GetSize(&width, &height))) {
            width = 0;
            height = 0;
        }
        if (width > 16384 || height > 16384) {
            PreviewResult tooLarge;
            tooLarge.state = PreviewState::TooLarge;
            return tooLarge;
        }
        if (width == 0 || height == 0) {
            return {};
        }

        // Apply EXIF orientation automatically when present so portrait photos
        // render right-side-up.
        Microsoft::WRL::ComPtr<IWICBitmapSource> orientedSource = frame;
        UINT orientedW = width;
        UINT orientedH = height;
        Microsoft::WRL::ComPtr<IWICMetadataQueryReader> metadata;
        if (SUCCEEDED(frame->GetMetadataQueryReader(&metadata)) && metadata) {
            PROPVARIANT orientProp;
            PropVariantInit(&orientProp);
            if (SUCCEEDED(metadata->GetMetadataByName(L"/app1/ifd/{ushort=274}", &orientProp)) &&
                orientProp.vt == VT_UI2) {
                WICBitmapTransformOptions xform = WICBitmapTransformRotate0;
                switch (orientProp.uiVal) {
                    case 2: xform = WICBitmapTransformFlipHorizontal; break;
                    case 3: xform = WICBitmapTransformRotate180; break;
                    case 4: xform = WICBitmapTransformFlipVertical; break;
                    case 5: xform = static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate90 | WICBitmapTransformFlipHorizontal); break;
                    case 6: xform = WICBitmapTransformRotate90; break;
                    case 7: xform = static_cast<WICBitmapTransformOptions>(WICBitmapTransformRotate270 | WICBitmapTransformFlipHorizontal); break;
                    case 8: xform = WICBitmapTransformRotate270; break;
                    default: break;
                }
                if (xform != WICBitmapTransformRotate0) {
                    Microsoft::WRL::ComPtr<IWICBitmapFlipRotator> rotator;
                    if (SUCCEEDED(factory->CreateBitmapFlipRotator(&rotator)) &&
                        SUCCEEDED(rotator->Initialize(frame.Get(), xform))) {
                        orientedSource = rotator;
                        rotator->GetSize(&orientedW, &orientedH);
                    }
                }
            }
            PropVariantClear(&orientProp);
        }

        constexpr UINT kMaxPreviewDimension = 1600;
        Microsoft::WRL::ComPtr<IWICBitmapSource> source = orientedSource;
        UINT targetWidth = orientedW;
        UINT targetHeight = orientedH;
        if (orientedW > kMaxPreviewDimension || orientedH > kMaxPreviewDimension) {
            const double scale = (std::min)(
                static_cast<double>(kMaxPreviewDimension) / static_cast<double>(orientedW),
                static_cast<double>(kMaxPreviewDimension) / static_cast<double>(orientedH));
            targetWidth = (std::max)(1u, static_cast<UINT>(static_cast<double>(orientedW) * scale + 0.5));
            targetHeight = (std::max)(1u, static_cast<UINT>(static_cast<double>(orientedH) * scale + 0.5));
            Microsoft::WRL::ComPtr<IWICBitmapScaler> scaler;
            if (SUCCEEDED(factory->CreateBitmapScaler(&scaler)) &&
                SUCCEEDED(scaler->Initialize(orientedSource.Get(), targetWidth, targetHeight, WICBitmapInterpolationModeFant))) {
                source = scaler;
            } else {
                targetWidth = orientedW;
                targetHeight = orientedH;
            }
        }
        Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
        if (FAILED(factory->CreateFormatConverter(&converter)) ||
            FAILED(converter->Initialize(source.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                          nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
            return {};
        }
        const uint64_t byteCount = static_cast<uint64_t>(targetWidth) * targetHeight * 4;
        if (cancellation.IsCancelled()) {
            return {};
        }
        if (byteCount > 64ull * 1024 * 1024) {
            PreviewResult tooLarge;
            tooLarge.state = PreviewState::TooLarge;
            return tooLarge;
        }
        PreviewResult result;
        result.kind = PreviewKind::Image;
        result.state = PreviewState::Ready;
        result.width = targetWidth;
        result.height = targetHeight;
        result.sourceWidth = orientedW;
        result.sourceHeight = orientedH;
        result.pixels.resize(static_cast<size_t>(byteCount));
        if (FAILED(converter->CopyPixels(nullptr, targetWidth * 4, static_cast<UINT>(byteCount), result.pixels.data())) ||
            cancellation.IsCancelled()) {
            return {};
        }
        return result;
    }
};

class TextPreviewProvider final : public IPreviewProvider {
public:
    MatchResult GetPriority(const FileDescriptor& descriptor) const override {
        return GetPriorityImpl(descriptor, nullptr);
    }

    MatchResult CheckPriority(const FileDescriptor& descriptor, const CancellationToken& cancellation) const override {
        return GetPriorityImpl(descriptor, &cancellation);
    }

    PreviewResult CreatePreview(const FileDescriptor& descriptor, const CancellationToken& cancellation) const override {
        if (cancellation.IsCancelled()) {
            return {};
        }
        if (IsCloudPlaceholderFile(descriptor)) {
            PreviewResult cloud;
            cloud.state = PreviewState::CloudPlaceholder;
            return cloud;
        }
        // Bound inline text preview reads to 512 KiB max (FF-P2-27); 0 keeps
        // the historical 256 KiB default.
        constexpr DWORD kDefaultByteCeiling = 256 * 1024;
        constexpr uint64_t kMaxTextReadBytes = 512ull * 1024;
        const DWORD kByteCeiling = descriptor.maxBytes > 0
            ? static_cast<DWORD>((std::min)(descriptor.maxBytes, kMaxTextReadBytes))
            : kDefaultByteCeiling;
        const std::wstring openPath = ExtendedLengthPath(descriptor.path);
        UniqueHandle file(CreateFileW(openPath.c_str(), GENERIC_READ,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_NO_RECALL,
                                      nullptr));
        if (!file) {
            // ui-v3 preview: denied/missing/locked opens resolve to distinct
            // deliberate states instead of an unexplained empty pane.
            PreviewResult failure;
            failure.state = StateForFileError(GetLastError());
            return failure;
        }
        LARGE_INTEGER size{};
        const bool gotSize = GetFileSizeEx(file.get(), &size) != FALSE;
        const DWORD bytesToRead = gotSize && size.QuadPart > kByteCeiling ? kByteCeiling :
            static_cast<DWORD>(gotSize ? size.QuadPart : kByteCeiling);
        std::vector<char> bytes(bytesToRead);
        DWORD read = 0;
        const BOOL ok = bytesToRead == 0 ? TRUE : ReadFile(file.get(), bytes.data(), bytesToRead, &read, nullptr);
        const DWORD readError = ok ? ERROR_SUCCESS : GetLastError();
        file.reset();
        if (!ok || cancellation.IsCancelled()) {
            if (!ok) {
                PreviewResult failure;
                failure.state = StateForFileError(readError);
                return failure;
            }
            return {};
        }
        size_t offset = 0;
        if (read >= 3 && static_cast<unsigned char>(bytes[0]) == 0xEF && static_cast<unsigned char>(bytes[1]) == 0xBB && static_cast<unsigned char>(bytes[2]) == 0xBF) {
            offset = 3;
        } else if (read >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFF && static_cast<unsigned char>(bytes[1]) == 0xFE) {
            PreviewResult result;
            result.kind = PreviewKind::Text;
            result.state = PreviewState::Ready;
            const size_t wcharCount = (read - 2) / sizeof(wchar_t);
            result.text.resize(wcharCount);
            if (wcharCount > 0) {
                // Avoid unaligned wchar_t* reinterpretation of the byte buffer.
                std::memcpy(result.text.data(), bytes.data() + 2, wcharCount * sizeof(wchar_t));
            }
            LimitLines(result, gotSize && size.QuadPart > kByteCeiling);
            return result;
        } else if (read >= 2 && static_cast<unsigned char>(bytes[0]) == 0xFE && static_cast<unsigned char>(bytes[1]) == 0xFF) {
            PreviewResult result;
            result.kind = PreviewKind::Text;
            result.state = PreviewState::Ready;
            for (DWORD index = 2; index + 1 < read; index += 2) {
                const wchar_t character = static_cast<wchar_t>((static_cast<unsigned char>(bytes[index]) << 8) |
                                                                static_cast<unsigned char>(bytes[index + 1]));
                result.text.push_back(character);
            }
            LimitLines(result, gotSize && size.QuadPart > kByteCeiling);
            return result;
        }
        // Empty (0-byte or BOM-only) text files are valid Ready text previews,
        // not Unsupported (MultiByteToWideChar returns 0 for 0 input bytes).
        if (read <= offset) {
            PreviewResult result;
            result.kind = PreviewKind::Text;
            result.state = PreviewState::Ready;
            return result;
        }
        // BOM-less text: prefer UTF-8 when the bytes form valid UTF-8
        // sequences (the overwhelming default for source/markdown files);
        // only fall back to the ANSI code page when they do not, so BOM-less
        // UTF-8 no longer renders as mojibake on Western-locale machines.
        UINT codePage = CP_UTF8;
        DWORD conversionFlags = MB_ERR_INVALID_CHARS;
        int characterCount = MultiByteToWideChar(codePage, conversionFlags, bytes.data() + offset,
                                                 static_cast<int>(read - offset), nullptr, 0);
        if (characterCount <= 0) {
            codePage = GetACP();
            conversionFlags = 0;
            characterCount = MultiByteToWideChar(codePage, conversionFlags, bytes.data() + offset,
                                                 static_cast<int>(read - offset), nullptr, 0);
        }
        if (characterCount <= 0) {
            return {};
        }
        PreviewResult result;
        result.kind = PreviewKind::Text;
        result.state = PreviewState::Ready;
        result.text.resize(characterCount);
        MultiByteToWideChar(codePage, conversionFlags, bytes.data() + offset,
                            static_cast<int>(read - offset), result.text.data(), characterCount);
        LimitLines(result, gotSize && size.QuadPart > kByteCeiling);
        return result;
    }

private:
    static MatchResult GetPriorityImpl(const FileDescriptor& descriptor, const CancellationToken* cancellation) {
        if (cancellation != nullptr && cancellation->IsCancelled()) {
            return MatchResult::NoMatch;
        }
        if (HasExtension(descriptor.path, {L".txt", L".log", L".md", L".markdown", L".json", L".jsonc",
                                           L".xml", L".yaml", L".yml", L".toml", L".ini", L".cfg", L".conf",
                                           L".csv", L".tsv", L".sql", L".cpp", L".cc", L".cxx", L".c",
                                           L".h", L".hpp", L".hh", L".cs", L".py", L".js", L".mjs", L".cjs",
                                           L".ts", L".tsx", L".jsx", L".vue", L".svelte", L".rs", L".go",
                                           L".java", L".kt", L".rb", L".php", L".html", L".htm", L".css",
                                           L".scss", L".less", L".cmake", L".ps1", L".psm1", L".psd1",
                                           L".bat", L".cmd", L".sh", L".bash", L".zsh", L".gitignore",
                                           L".gitattributes", L".editorconfig", L".env", L".sln",
                                           L".vcxproj", L".csproj", L".gradle", L".svg", L".rc", L".manifest"})) {
            return MatchResult::ExtensionMatch;
        }
        const size_t slash = descriptor.path.find_last_of(L"\\/");
        const std::wstring leaf = slash == std::wstring::npos ? descriptor.path : descriptor.path.substr(slash + 1);
        if (_wcsicmp(leaf.c_str(), L"Makefile") == 0 || _wcsicmp(leaf.c_str(), L"Dockerfile") == 0 ||
            _wcsicmp(leaf.c_str(), L"LICENSE") == 0 || _wcsicmp(leaf.c_str(), L"README") == 0 ||
            _wcsicmp(leaf.c_str(), L"CHANGELOG") == 0 || _wcsicmp(leaf.c_str(), L"AUTHORS") == 0) {
            return MatchResult::ExtensionMatch;
        }
        if (HasExtension(descriptor.path, {L".png", L".jpg", L".jpeg", L".gif", L".bmp", L".ico", L".webp",
                                           L".tiff", L".tif", L".heic", L".heif", L".avif", L".pdf",
                                           L".zip", L".7z", L".rar", L".tar", L".gz", L".exe", L".dll",
                                           L".msi", L".pdb", L".obj", L".lib", L".mp4", L".mkv", L".avi",
                                           L".mov", L".mp3", L".wav", L".flac", L".db", L".sqlite", L".bin"})) {
            return MatchResult::NoMatch;
        }
        if (IsCloudPlaceholderFile(descriptor) || descriptor.isDirectory || descriptor.path.empty()) {
            return MatchResult::NoMatch;
        }
        if (cancellation != nullptr && cancellation->IsCancelled()) {
            return MatchResult::NoMatch;
        }
        const std::wstring openPath = ExtendedLengthPath(descriptor.path);
        UniqueHandle probe(CreateFileW(openPath.c_str(), GENERIC_READ,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                       nullptr, OPEN_EXISTING,
                                       FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_NO_RECALL,
                                       nullptr));
        if (!probe) return MatchResult::NoMatch;
        char sample[2048]{};
        DWORD read = 0;
        const BOOL ok = ReadFile(probe.get(), sample, sizeof(sample), &read, nullptr);
        probe.reset();
        if (!ok || read == 0 || (cancellation != nullptr && cancellation->IsCancelled())) {
            return MatchResult::NoMatch;
        }
        size_t suspicious = 0;
        for (DWORD i = 0; i < read; ++i) {
            const unsigned char ch = static_cast<unsigned char>(sample[i]);
            if (ch == 0) return MatchResult::NoMatch;
            if (ch < 0x09 || (ch > 0x0D && ch < 0x20)) ++suspicious;
        }
        return (suspicious * 20 <= read) ? MatchResult::ContentSniffMatch : MatchResult::NoMatch;
    }

    static void LimitLines(PreviewResult& result, bool byteTruncated) {
        constexpr size_t kLineCeiling = 4000;
        size_t lines = 0;
        for (size_t index = 0; index < result.text.size(); ++index) {
            if (result.text[index] == L'\n' && ++lines >= kLineCeiling) {
                result.text.resize(index + 1);
                result.truncated = true;
                return;
            }
        }
        result.truncated = byteTruncated;
    }
};

class ArchivePreviewProvider final : public IPreviewProvider {
public:
    MatchResult GetPriority(const FileDescriptor& descriptor) const override {
        return HasExtension(descriptor.path, {L".zip", L".jar", L".nupkg", L".whl"})
            ? MatchResult::ExtensionMatch : MatchResult::NoMatch;
    }

    PreviewResult CreatePreview(const FileDescriptor& descriptor, const CancellationToken& cancellation) const override {
        if (cancellation.IsCancelled()) return {};
        if (IsCloudPlaceholderFile(descriptor)) {
            PreviewResult cloud;
            cloud.state = PreviewState::CloudPlaceholder;
            return cloud;
        }
        const std::wstring openPath = ExtendedLengthPath(descriptor.path);
        UniqueHandle file(CreateFileW(openPath.c_str(), GENERIC_READ,
                                      FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING,
                                      FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_NO_RECALL, nullptr));
        if (!file) {
            PreviewResult fail;
            fail.state = StateForFileError(GetLastError());
            return fail;
        }
        LARGE_INTEGER fileSize{};
        if (!GetFileSizeEx(file.get(), &fileSize) || fileSize.QuadPart < 22) {
            return {};
        }
        // Scan trailing 65 KiB for ZIP End-of-Central-Directory signature 0x06054b50.
        const uint64_t tailSize = static_cast<uint64_t>((std::min)(fileSize.QuadPart, static_cast<LONGLONG>(65557)));
        LARGE_INTEGER seekPos{};
        seekPos.QuadPart = fileSize.QuadPart - static_cast<LONGLONG>(tailSize);
        if (!SetFilePointerEx(file.get(), seekPos, nullptr, FILE_BEGIN)) {
            return {};
        }
        std::vector<uint8_t> tail(static_cast<size_t>(tailSize));
        DWORD tailRead = 0;
        if (!ReadFile(file.get(), tail.data(), static_cast<DWORD>(tailSize), &tailRead, nullptr) || tailRead < 22) {
            return {};
        }
        auto readU16 = [](const uint8_t* p) -> uint16_t {
            return static_cast<uint16_t>(p[0]) | (static_cast<uint16_t>(p[1]) << 8);
        };
        auto readU32 = [](const uint8_t* p) -> uint32_t {
            return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
                   (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
        };
        size_t eocdPos = std::string::npos;
        for (size_t i = tailRead - 22 + 1; i-- > 0;) {
            if (readU32(tail.data() + i) == 0x06054b50u) {
                eocdPos = i;
                break;
            }
        }
        if (eocdPos == std::string::npos) {
            return {};
        }
        const uint16_t entryCount = readU16(tail.data() + eocdPos + 10);
        const uint32_t cdSize = readU32(tail.data() + eocdPos + 12);
        const uint32_t cdOffset = readU32(tail.data() + eocdPos + 16);
        constexpr uint32_t kMaxCdRead = 2 * 1024 * 1024;
        const uint32_t readBytes = (std::min)(cdSize, kMaxCdRead);
        LARGE_INTEGER cdSeek{};
        cdSeek.QuadPart = cdOffset;
        if (readBytes == 0 || !SetFilePointerEx(file.get(), cdSeek, nullptr, FILE_BEGIN)) {
            return {};
        }
        std::vector<uint8_t> cd(readBytes);
        DWORD cdRead = 0;
        const BOOL cdOk = ReadFile(file.get(), cd.data(), readBytes, &cdRead, nullptr);
        file.reset();
        if (!cdOk || cdRead < 46) return {};

        std::wstring listing = L"ZIP Archive \u2022 " + std::to_wstring(entryCount) +
                               (entryCount == 1 ? L" entry\n" : L" entries\n") +
                               L"\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\n";
        size_t pos = 0;
        uint32_t shown = 0;
        constexpr uint32_t kMaxEntriesShown = 400;
        while (pos + 46 <= cdRead && shown < kMaxEntriesShown && !cancellation.IsCancelled()) {
            if (readU32(cd.data() + pos) != 0x02014b50u) break;
            const uint32_t uncompSize = readU32(cd.data() + pos + 24);
            const uint16_t nameLen = readU16(cd.data() + pos + 28);
            const uint16_t extraLen = readU16(cd.data() + pos + 30);
            const uint16_t commentLen = readU16(cd.data() + pos + 32);
            if (pos + 46 + nameLen > cdRead) break;
            std::string rawName(reinterpret_cast<const char*>(cd.data() + pos + 46), nameLen);
            int wlen = MultiByteToWideChar(CP_UTF8, 0, rawName.data(), static_cast<int>(rawName.size()), nullptr, 0);
            std::wstring wname(static_cast<size_t>((std::max)(0, wlen)), L'\0');
            if (wlen > 0) MultiByteToWideChar(CP_UTF8, 0, rawName.data(), static_cast<int>(rawName.size()), wname.data(), wlen);
            listing += wname;
            if (!wname.empty() && wname.back() != L'/') {
                listing += L"   (" + std::to_wstring(uncompSize) + L" B)";
            }
            listing += L"\n";
            ++shown;
            pos += 46 + static_cast<size_t>(nameLen) + extraLen + commentLen;
        }
        PreviewResult result;
        result.kind = PreviewKind::Text;
        result.state = PreviewState::Ready;
        result.text = std::move(listing);
        result.isArchiveListing = true;
        result.truncated = shown < entryCount;
        return result;
    }
};

class ShellThumbnailPreviewProvider final : public IPreviewProvider {
public:
    MatchResult GetPriority(const FileDescriptor& descriptor) const override {
        if (descriptor.isDirectory || descriptor.path.empty() || IsCloudPlaceholderFile(descriptor)) {
            return MatchResult::NoMatch;
        }
        return HasExtension(descriptor.path, {L".pdf", L".mp4", L".mkv", L".avi", L".mov", L".wmv", L".webm",
                                              L".docx", L".xlsx", L".pptx", L".psd", L".svg", L".eps", L".ai",
                                              L".ttf", L".otf", L".3mf", L".stl"})
            ? MatchResult::ContentSniffMatch : MatchResult::NoMatch;
    }

    PreviewResult CreatePreview(const FileDescriptor& descriptor, const CancellationToken& cancellation) const override {
        if (cancellation.IsCancelled()) return {};
        if (IsCloudPlaceholderFile(descriptor)) {
            PreviewResult cloud;
            cloud.state = PreviewState::CloudPlaceholder;
            return cloud;
        }
        Microsoft::WRL::ComPtr<IShellItem> item;
        if (FAILED(SHCreateItemFromParsingName(descriptor.path.c_str(), nullptr, IID_PPV_ARGS(&item))) || !item) {
            const std::wstring extPath = ExtendedLengthPath(descriptor.path);
            if (extPath == descriptor.path ||
                FAILED(SHCreateItemFromParsingName(extPath.c_str(), nullptr, IID_PPV_ARGS(&item))) || !item) {
                return {};
            }
        }
        Microsoft::WRL::ComPtr<IShellItemImageFactory> factory;
        if (FAILED(item.As(&factory)) || !factory) return {};
        SIZE size{512, 512};
        HBITMAP hbmp = nullptr;
        if (FAILED(factory->GetImage(size, SIIGBF_THUMBNAILONLY | SIIGBF_BIGGERSIZEOK | SIIGBF_INCACHEONLY, &hbmp)) ||
            hbmp == nullptr) {
            return {};
        }
        Microsoft::WRL::ComPtr<IWICImagingFactory> wic;
        if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic))) || !wic) {
            DeleteObject(hbmp);
            return {};
        }
        Microsoft::WRL::ComPtr<IWICBitmap> wicBmp;
        const HRESULT hrBmp = wic->CreateBitmapFromHBITMAP(hbmp, nullptr, WICBitmapUsePremultipliedAlpha, &wicBmp);
        DeleteObject(hbmp);
        if (FAILED(hrBmp) || !wicBmp) return {};
        UINT w = 0, h = 0;
        if (FAILED(wicBmp->GetSize(&w, &h)) || w == 0 || h == 0) return {};
        Microsoft::WRL::ComPtr<IWICFormatConverter> converter;
        if (FAILED(wic->CreateFormatConverter(&converter)) ||
            FAILED(converter->Initialize(wicBmp.Get(), GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone,
                                         nullptr, 0.0, WICBitmapPaletteTypeCustom))) {
            return {};
        }
        PreviewResult result;
        result.kind = PreviewKind::Image;
        result.state = PreviewState::Ready;
        result.width = w;
        result.height = h;
        result.sourceWidth = w;
        result.sourceHeight = h;
        result.pixels.resize(static_cast<size_t>(w) * h * 4);
        if (FAILED(converter->CopyPixels(nullptr, w * 4, static_cast<UINT>(result.pixels.size()), result.pixels.data())) ||
            cancellation.IsCancelled()) {
            return {};
        }
        return result;
    }
};

} // namespace

bool IsDehydratedCloudPlaceholder(DWORD attributes, DWORD reparseTag) noexcept {
    if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY) != 0) {
        return false;
    }
    if ((attributes & kCloudPlaceholderAttributes) != 0) {
        return true;
    }
    if ((attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 && reparseTag != 0) {
        const CF_PLACEHOLDER_STATE state = CfGetPlaceholderStateFromAttributeTag(attributes, reparseTag);
        if (state == CF_PLACEHOLDER_STATE_INVALID) {
            return false;
        }
        if ((state & CF_PLACEHOLDER_STATE_PLACEHOLDER) == 0) {
            return false;
        }
        return (state & (CF_PLACEHOLDER_STATE_PARTIAL | CF_PLACEHOLDER_STATE_PARTIALLY_ON_DISK)) != 0 ||
               ((state & CF_PLACEHOLDER_STATE_IN_SYNC) == 0 && (attributes & FILE_ATTRIBUTE_UNPINNED) != 0);
    }
    return false;
}

bool IsDehydratedCloudPlaceholderPath(const std::wstring& path) {
    if (path.empty()) {
        return false;
    }
    const std::wstring extPath = ExtendedLengthPath(path);
    UniqueHandle handle(CreateFileW(
        extPath.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_OPEN_NO_RECALL, nullptr));
    if (handle) {
        FILE_ATTRIBUTE_TAG_INFO tagInfo{};
        if (GetFileInformationByHandleEx(handle.get(), FileAttributeTagInfo, &tagInfo, sizeof(tagInfo)) != FALSE) {
            return IsDehydratedCloudPlaceholder(tagInfo.FileAttributes, tagInfo.ReparseTag);
        }
    }
    WIN32_FIND_DATAW findData{};
    HANDLE findHandle = FindFirstFileExW(extPath.c_str(), FindExInfoBasic, &findData,
                                         FindExSearchNameMatch, nullptr, 0);
    if (findHandle != INVALID_HANDLE_VALUE) {
        FindClose(findHandle);
        const DWORD reparseTag =
            (findData.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0 ? findData.dwReserved0 : 0;
        return IsDehydratedCloudPlaceholder(findData.dwFileAttributes, reparseTag);
    }
    WIN32_FILE_ATTRIBUTE_DATA attrData{};
    if (GetFileAttributesExW(extPath.c_str(), GetFileExInfoStandard, &attrData) != FALSE) {
        return IsDehydratedCloudPlaceholder(attrData.dwFileAttributes, 0);
    }
    return false;
}

void PreviewProviderRegistry::Register(std::unique_ptr<IPreviewProvider> provider) {
    providers_.push_back(std::move(provider));
}

PreviewResult PreviewProviderRegistry::CreatePreview(const FileDescriptor& descriptor, const CancellationToken& cancellation) const {
    if (IsCloudPlaceholderFile(descriptor)) {
        PreviewResult cloud;
        cloud.state = PreviewState::CloudPlaceholder;
        return cloud;
    }
    for (MatchResult pass : {MatchResult::ExtensionMatch, MatchResult::ContentSniffMatch}) {
        for (const auto& provider : providers_) {
            if (cancellation.IsCancelled()) {
                return {};
            }
            if (provider->CheckPriority(descriptor, cancellation) != pass) {
                continue;
            }
            try {
                PreviewResult result = provider->CreatePreview(descriptor, cancellation);
                if (result.kind != PreviewKind::None || cancellation.IsCancelled()) {
                    // A provider returning content has completed successfully.
                    // Keep the user-visible state consistent even when a new
                    // provider only fills in its payload kind and text/pixels;
                    // PreviewResult defaults to Unsupported for no-content
                    // fallthrough, so leaving it untouched would make a real
                    // preview render while the shell advertises failure.
                    if (result.kind != PreviewKind::None) result.state = PreviewState::Ready;
                    return result;
                }
                // ui-v3 preview: an identified failure (denied, too large,
                // unavailable) is terminal — no other provider can do better
                // with the same file. Only the generic unsupported fallthrough
                // keeps trying remaining candidates.
                if (result.state != PreviewState::Unsupported) {
                    return result;
                }
            } catch (...) {
                // A malformed file must not take down the preview pane.
            }
        }
    }
    // Nothing produced content and no provider identified a sharper cause:
    // the deliberate pane state is "unsupported type".
    return {};
}

std::unique_ptr<IPreviewProvider> CreateImagePreviewProvider() { return std::make_unique<ImagePreviewProvider>(); }
std::unique_ptr<IPreviewProvider> CreateTextPreviewProvider() { return std::make_unique<TextPreviewProvider>(); }
std::unique_ptr<IPreviewProvider> CreateArchivePreviewProvider() { return std::make_unique<ArchivePreviewProvider>(); }
std::unique_ptr<IPreviewProvider> CreateShellThumbnailPreviewProvider() { return std::make_unique<ShellThumbnailPreviewProvider>(); }

PreviewController::PreviewController(Completion completion) : completion_(std::move(completion)) {
    registry_.Register(CreateImagePreviewProvider());
    registry_.Register(CreateArchivePreviewProvider());
    registry_.Register(CreateTextPreviewProvider());
    registry_.Register(CreateShellThumbnailPreviewProvider());
    workers_.emplace_back(&PreviewController::WorkerLoop, this);
    workers_.emplace_back(&PreviewController::WorkerLoop, this);
}

PreviewController::~PreviewController() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopping_ = true;
        if (cancellation_) {
            cancellation_->store(true);
        }
        activePath_.clear();
        pendingWork_.clear();
    }
    workAvailable_.notify_all();
    idleCv_.notify_all();
    for (std::thread& worker : workers_) {
        worker.join();
    }
}

void PreviewController::WorkerLoop() {
    for (;;) {
        PendingWorkItem item;
        {
            std::unique_lock<std::mutex> lock(mutex_);
            workAvailable_.wait(lock, [this] { return stopping_ || !pendingWork_.empty(); });
            if (stopping_) {
                return;
            }
            item = std::move(pendingWork_.front());
            pendingWork_.pop_front();
            inFlight_.push_back({item.requestId, item.path, item.cancellation});
        }
        struct InFlightGuard {
            PreviewController* self;
            uint64_t requestId;
            ~InFlightGuard() {
                {
                    std::lock_guard<std::mutex> lock(self->mutex_);
                    std::erase_if(self->inFlight_, [this](const InFlightWorkItem& entry) {
                        return entry.requestId == requestId;
                    });
                }
                self->idleCv_.notify_all();
            }
        } guard{this, item.requestId};
        item.run();
    }
}

uint64_t PreviewController::Request(const FileDescriptor& descriptor) {
    std::shared_ptr<std::atomic<bool>> cancellation = std::make_shared<std::atomic<bool>>(false);
    uint64_t requestId = 0;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (cancellation_) {
            cancellation_->store(true);
        }
        cancellation_ = cancellation;
        activePath_ = descriptor.path;
        requestId = ++requestId_;
        // A newer selection supersedes every queued preview. Keep only the
        // latest work item; already-running workers still observe their
        // cancellation token and perform the final request-identity check
        // before invoking the UI callback.
        pendingWork_.clear();
        pendingWork_.push_back({requestId, descriptor.path, cancellation,
                                [this, descriptor, cancellation, requestId] {
        const HRESULT comResult = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        PreviewResult result = registry_.CreatePreview(descriptor, CancellationToken(cancellation));
        if (SUCCEEDED(comResult)) {
            CoUninitialize();
        }
        // Brief 16ms coalesce window (one 60 Hz frame, early-exit on cancel)
        // to absorb rapid arrow-key bursts and OS scheduler quanta cleanly.
        for (int delay = 0; delay < 16 && !cancellation->load(); ++delay) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        bool stillCurrent = false;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            stillCurrent = !stopping_ && cancellation_ == cancellation && requestId_ == requestId;
        }
        if (stillCurrent && !cancellation->load()) {
            completion_(requestId, std::move(result));
        }
        }});
    }
    workAvailable_.notify_one();
    return requestId;
}

void PreviewController::Clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    if (cancellation_) {
        cancellation_->store(true);
    }
    activePath_.clear();
    ++requestId_;
    pendingWork_.clear();
}

void PreviewController::CancelAndWaitForPaths(const std::vector<std::wstring>& targetPaths, uint32_t timeoutMs) {
    if (targetPaths.empty()) {
        return;
    }
    const auto matchesAny = [&targetPaths](const std::wstring& candidate) {
        if (candidate.empty()) {
            return false;
        }
        return std::any_of(targetPaths.begin(), targetPaths.end(), [&candidate](const std::wstring& target) {
            return ffprotocol::IsSameOrDescendantWindowsPath(candidate, target);
        });
    };

    std::unique_lock<std::mutex> lock(mutex_);
    if (matchesAny(activePath_)) {
        if (cancellation_) {
            cancellation_->store(true);
        }
        activePath_.clear();
        ++requestId_;
    }
    for (auto it = pendingWork_.begin(); it != pendingWork_.end();) {
        if (matchesAny(it->path)) {
            if (it->cancellation) {
                it->cancellation->store(true);
            }
            it = pendingWork_.erase(it);
        } else {
            ++it;
        }
    }
    for (const auto& active : inFlight_) {
        if (matchesAny(active.path) && active.cancellation) {
            active.cancellation->store(true);
        }
    }
    idleCv_.wait_for(lock, std::chrono::milliseconds(timeoutMs), [&] {
        if (stopping_) {
            return true;
        }
        return std::none_of(inFlight_.begin(), inFlight_.end(),
                            [&matchesAny](const InFlightWorkItem& entry) { return matchesAny(entry.path); });
    });
}

} // namespace ffui
