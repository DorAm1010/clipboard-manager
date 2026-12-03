/**
 * @file clipboard_win.cpp
 * @brief Windows clipboard access (text and images) using the Win32 API.
 *
 * Compiled only on Windows (guarded by `#ifdef _WIN32`). The CMake build
 * system also only adds this file to the source list on Windows, but the
 * preprocessor guard provides a second layer of safety.
 *
 * Win32 clipboard access is a three-step lock protocol:
 *   1. OpenClipboard()    — acquire exclusive access to the clipboard.
 *   2. GetClipboardData() — get a handle to the requested data format.
 *   3. GlobalLock()       — get a raw pointer to the clipboard memory block.
 *   ... read the data ...
 *   4. GlobalUnlock()     — release the memory pin.
 *   5. CloseClipboard()   — release the clipboard so other apps can use it.
 *
 * We must call CloseClipboard() on every code path — including error returns —
 * otherwise other processes cannot access the clipboard until our process exits.
 */

#ifdef _WIN32

#include "ClipboardManager.h"

// WIN32_LEAN_AND_MEAN strips rarely-used headers from windows.h, reducing
// compile time and avoiding macro collisions with standard C++ names.
#define WIN32_LEAN_AND_MEAN
#define ISATTY _isatty
#define STDOUT_FILENO 1

#include <windows.h>
#include <io.h>
#include <objbase.h>
#include <wincodec.h>

#include "ImageData.h"

#include <cstring>
#include <mutex>
#include <vector>

/**
 * @brief Read the current plain-text content of the Windows clipboard.
 *
 * Windows stores clipboard text in UTF-16 (wide characters, `wchar_t`).
 * We convert to UTF-8 (`std::string`) using WideCharToMultiByte so the
 * rest of the program can work with a single string type everywhere.
 *
 * WideCharToMultiByte is called twice:
 *   - First call (with nullptr output buffer): measures how many UTF-8
 *     bytes the conversion will produce.
 *   - Second call (with a sized output buffer): performs the actual conversion.
 * This two-pass pattern is idiomatic Win32 for size-unknown conversions.
 *
 * @return The clipboard text as a UTF-8 std::string, or an empty string if
 *         the clipboard holds no text or cannot be opened.
 */
std::string ClipboardManager::readClipboard()
{
    // Acquire exclusive access to the clipboard.
    // We pass nullptr for the window handle because we are a console app
    // with no HWND. Only one process can have the clipboard open at a time;
    // if another app currently holds it, OpenClipboard() returns FALSE.
    if (!OpenClipboard(nullptr))
    {
        return {};
    }

    // Request the Unicode text format. CF_UNICODETEXT is the standard Win32
    // clipboard format for UTF-16 encoded text. Returns nullptr if no text
    // is currently on the clipboard (e.g., an image was copied).
    HANDLE hData = GetClipboardData(CF_UNICODETEXT);
    if (hData == nullptr)
    {
        CloseClipboard(); // always release before returning
        return {};
    }

    // GlobalLock() pins the global memory block in place and returns a typed
    // pointer to its contents. The block is owned by the clipboard — we must
    // not free it. GlobalUnlock() releases the pin when we are done reading.
    wchar_t *pText = static_cast<wchar_t *>(GlobalLock(hData));
    if (pText == nullptr)
    {
        CloseClipboard();
        return {};
    }

    // ── UTF-16 → UTF-8 conversion ─────────────────────────────────────────
    // Pass 1: compute the required buffer size (in bytes, including the null
    // terminator). Passing -1 as the source length tells the function to
    // measure up to (and including) the null terminator automatically.
    int sizeNeeded = WideCharToMultiByte(
        CP_UTF8,  // target code page: UTF-8
        0,        // no special flags
        pText,    // source wide string
        -1,       // source length: auto-detect via null terminator
        nullptr,  // output buffer: nullptr → just measure
        0,        // output buffer size: 0 → just measure
        nullptr,  // default char (not used for UTF-8)
        nullptr); // used default char flag (not used for UTF-8)

    // Guard against a failed/zero-length conversion. WideCharToMultiByte
    // returns 0 on failure; computing `sizeNeeded - 1` in that case would
    // underflow to SIZE_MAX and request a gigantic std::string allocation
    // (crash). sizeNeeded includes the null terminator, so a valid result is
    // always >= 1; treat anything <= 0 as "no readable text".
    if (sizeNeeded <= 0)
    {
        GlobalUnlock(hData);
        CloseClipboard();
        return {};
    }

    // Allocate the result string and fill it.
    // sizeNeeded includes the null terminator; std::string manages its own
    // null terminator internally, so we subtract 1 to avoid a trailing '\0'
    // inside the string's character sequence.
    std::string result(sizeNeeded - 1, '\0');

    // Pass 2: perform the actual conversion into our pre-sized buffer.
    WideCharToMultiByte(
        CP_UTF8, 0, pText, -1,
        result.data(), // write directly into std::string's buffer (C++17)
        sizeNeeded,
        nullptr, nullptr);

    // Release resources in reverse acquisition order.
    GlobalUnlock(hData); // unpin the global memory block
    CloseClipboard();    // release the clipboard for other processes

    return result;
}

void ClipboardManager::writeClipboard(const std::string &text)
{
    if (!OpenClipboard(nullptr))
        return;
    EmptyClipboard();

    // Convert UTF-8 to UTF-16. MultiByteToWideChar returns 0 on failure; with
    // -1 as the source length the count includes the null terminator, so a
    // valid result is always >= 1. Bail on <= 0 rather than GlobalAlloc(0).
    int wideLen = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    if (wideLen <= 0)
    {
        CloseClipboard();
        return;
    }

    HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, static_cast<size_t>(wideLen) * sizeof(wchar_t));
    if (!hMem)
    {
        CloseClipboard();
        return;
    }

    wchar_t *pMem = static_cast<wchar_t *>(GlobalLock(hMem));
    if (!pMem)
    {
        // Lock failed: we still own hMem (it was never handed to the clipboard),
        // so we must free it to avoid leaking the global allocation.
        GlobalFree(hMem);
        CloseClipboard();
        return;
    }
    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, pMem, wideLen);
    GlobalUnlock(hMem);

    // On success, SetClipboardData transfers ownership of hMem to the system —
    // we must NOT free it. On failure ownership stays with us, so free it to
    // avoid a leak.
    if (!SetClipboardData(CF_UNICODETEXT, hMem))
    {
        GlobalFree(hMem);
    }
    CloseClipboard();
}

// ─── Images ──────────────────────────────────────────────────────────────────
//
// Windows apps put images on the clipboard in two ways:
//   - the registered "PNG" format (browsers, Office, Paint.NET): already PNG,
//     alpha preserved, used as-is;
//   - CF_DIB, a raw device-independent bitmap (Snipping Tool, Print Screen,
//     most native apps — Windows also synthesises CF_DIB from CF_BITMAP).
//     We convert it to PNG with WIC (Windows Imaging Component, built into
//     Windows, no extra dependency).
// When writing we offer both, so apps that only understand DIB can paste.

namespace
{
    /// Minimal COM smart pointer, so every early return releases what was
    /// acquired. (Avoids depending on WRL, which not every toolchain ships.)
    template <class T>
    struct ComPtr
    {
        T *p = nullptr;
        ComPtr() = default;
        ComPtr(const ComPtr &) = delete;
        ComPtr &operator=(const ComPtr &) = delete;
        ~ComPtr()
        {
            if (p)
                p->Release();
        }
        T **operator&() { return &p; }
        T *operator->() const { return p; }
        T *get() const { return p; }
    };

    /// Initialises COM for this call if the thread hasn't already. The poll
    /// thread and the popup's UI thread both reach these functions; if a
    /// thread already chose a different COM apartment, CoInitializeEx
    /// returns RPC_E_CHANGED_MODE, COM is still usable, and we must not
    /// uninitialise it.
    struct ComScope
    {
        HRESULT hr;
        ComScope() : hr(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {}
        ~ComScope()
        {
            if (SUCCEEDED(hr))
                CoUninitialize();
        }
    };

    UINT pngClipboardFormat()
    {
        static const UINT format = RegisterClipboardFormatW(L"PNG");
        return format;
    }

    bool createFactory(ComPtr<IWICImagingFactory> &factory)
    {
        return SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                          IID_PPV_ARGS(&factory)));
    }

    /// Copy a clipboard memory handle's bytes, at most `limit` of them.
    std::string copyGlobal(HANDLE h, size_t limit)
    {
        const void *data = GlobalLock(h);
        if (!data)
            return {};
        const size_t size = GlobalSize(h);
        std::string out(static_cast<const char *>(data), size < limit ? size : limit);
        GlobalUnlock(h);
        return out;
    }

    /// Put a copy of `bytes` on the (already opened) clipboard as `format`.
    void setClipboardBytes(UINT format, const std::string &bytes)
    {
        HGLOBAL hMem = GlobalAlloc(GMEM_MOVEABLE, bytes.size());
        if (!hMem)
            return;
        void *p = GlobalLock(hMem);
        if (!p)
        {
            GlobalFree(hMem);
            return;
        }
        std::memcpy(p, bytes.data(), bytes.size());
        GlobalUnlock(hMem);
        // Ownership passes to the system on success only.
        if (!SetClipboardData(format, hMem))
            GlobalFree(hMem);
    }

    /// Convert a packed DIB (BITMAPINFOHEADER + optional masks/palette +
    /// pixels) to PNG. Supports the 24- and 32-bit layouts that screenshot
    /// tools and apps actually produce; anything else returns false.
    bool dibToPng(const std::string &dib, std::string &png)
    {
        if (dib.size() < sizeof(BITMAPINFOHEADER))
            return false;
        BITMAPINFOHEADER hdr;
        std::memcpy(&hdr, dib.data(), sizeof(hdr));

        const bool bitfields = hdr.biCompression == BI_BITFIELDS;
        if (hdr.biSize < sizeof(BITMAPINFOHEADER) || hdr.biWidth <= 0 || hdr.biHeight == 0 ||
            !(hdr.biBitCount == 24 || hdr.biBitCount == 32) ||
            !(hdr.biCompression == BI_RGB || (bitfields && hdr.biBitCount == 32)))
        {
            return false;
        }

        const uint64_t width = static_cast<uint64_t>(hdr.biWidth);
        const bool topDown = hdr.biHeight < 0;
        const uint64_t height = static_cast<uint64_t>(topDown ? -static_cast<int64_t>(hdr.biHeight)
                                                              : static_cast<int64_t>(hdr.biHeight));
        if (width * height > ImageData::kMaxImagePixels)
            return false;

        const uint64_t stride = ((width * hdr.biBitCount + 31) / 32) * 4;
        // A plain BITMAPINFOHEADER with BI_BITFIELDS is followed by three
        // DWORD colour masks; the V4/V5 headers include them in biSize.
        uint64_t offset = hdr.biSize + ((bitfields && hdr.biSize == sizeof(BITMAPINFOHEADER)) ? 12 : 0) +
                          static_cast<uint64_t>(hdr.biClrUsed) * 4;
        if (offset + stride * height > dib.size())
            return false;

        // WIC wants rows top-down; most DIBs are stored bottom-up.
        std::vector<BYTE> pixels(static_cast<size_t>(stride * height));
        for (uint64_t row = 0; row < height; ++row)
        {
            const uint64_t srcRow = topDown ? row : height - 1 - row;
            std::memcpy(&pixels[static_cast<size_t>(row * stride)],
                        dib.data() + offset + srcRow * stride, static_cast<size_t>(stride));
        }

        // 32-bit DIBs: the fourth byte is usually NOT meaningful alpha (often
        // all zero, which would make the whole image transparent), so treat
        // it as padding. Apps that care about alpha offer "PNG", read first.
        WICPixelFormatGUID format =
            hdr.biBitCount == 32 ? GUID_WICPixelFormat32bppBGR : GUID_WICPixelFormat24bppBGR;

        ComScope com;
        ComPtr<IWICImagingFactory> factory;
        ComPtr<IWICBitmap> bitmap;
        ComPtr<IStream> stream;
        ComPtr<IWICBitmapEncoder> encoder;
        ComPtr<IWICBitmapFrameEncode> frame;
        if (!createFactory(factory) ||
            FAILED(factory->CreateBitmapFromMemory(static_cast<UINT>(width), static_cast<UINT>(height), format,
                                                   static_cast<UINT>(stride), static_cast<UINT>(pixels.size()),
                                                   pixels.data(), &bitmap)) ||
            FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream)) ||
            FAILED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) ||
            FAILED(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache)) ||
            FAILED(encoder->CreateNewFrame(&frame, nullptr)) ||
            FAILED(frame->Initialize(nullptr)) ||
            FAILED(frame->SetSize(static_cast<UINT>(width), static_cast<UINT>(height))) ||
            FAILED(frame->SetPixelFormat(&format)) ||
            FAILED(frame->WriteSource(bitmap.get(), nullptr)) ||
            FAILED(frame->Commit()) ||
            FAILED(encoder->Commit()))
        {
            return false;
        }

        HGLOBAL hg = nullptr;
        STATSTG stat{};
        if (FAILED(GetHGlobalFromStream(stream.get(), &hg)) ||
            FAILED(stream->Stat(&stat, STATFLAG_NONAME)))
        {
            return false;
        }
        const void *data = GlobalLock(hg);
        if (!data)
            return false;
        png.assign(static_cast<const char *>(data), static_cast<size_t>(stat.cbSize.QuadPart));
        GlobalUnlock(hg);
        return true;
    }

    /// Decode PNG into a packed, bottom-up, 32-bit CF_DIB.
    bool pngToDib(const std::string &png, std::string &dib)
    {
        ComScope com;
        ComPtr<IWICImagingFactory> factory;
        ComPtr<IWICStream> stream;
        ComPtr<IWICBitmapDecoder> decoder;
        ComPtr<IWICBitmapFrameDecode> frame;
        ComPtr<IWICFormatConverter> converter;
        UINT width = 0, height = 0;
        if (!createFactory(factory) ||
            FAILED(factory->CreateStream(&stream)) ||
            FAILED(stream->InitializeFromMemory(reinterpret_cast<BYTE *>(const_cast<char *>(png.data())),
                                                static_cast<DWORD>(png.size()))) ||
            FAILED(factory->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnDemand,
                                                    &decoder)) ||
            FAILED(decoder->GetFrame(0, &frame)) ||
            FAILED(factory->CreateFormatConverter(&converter)) ||
            FAILED(converter->Initialize(frame.get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                                         nullptr, 0.0, WICBitmapPaletteTypeCustom)) ||
            FAILED(converter->GetSize(&width, &height)) ||
            static_cast<uint64_t>(width) * height > ImageData::kMaxImagePixels)
        {
            return false;
        }

        const UINT stride = width * 4;
        std::vector<BYTE> pixels(static_cast<size_t>(stride) * height);
        if (FAILED(converter->CopyPixels(nullptr, stride, static_cast<UINT>(pixels.size()), pixels.data())))
            return false;

        BITMAPINFOHEADER hdr{};
        hdr.biSize = sizeof(hdr);
        hdr.biWidth = static_cast<LONG>(width);
        hdr.biHeight = static_cast<LONG>(height); // positive = bottom-up, the most compatible form
        hdr.biPlanes = 1;
        hdr.biBitCount = 32;
        hdr.biCompression = BI_RGB;
        hdr.biSizeImage = static_cast<DWORD>(pixels.size());

        dib.assign(reinterpret_cast<const char *>(&hdr), sizeof(hdr));
        dib.reserve(sizeof(hdr) + pixels.size());
        for (UINT row = height; row-- > 0;)
            dib.append(reinterpret_cast<const char *>(&pixels[static_cast<size_t>(row) * stride]), stride);
        return true;
    }
}

std::string ClipboardManager::readClipboardImage()
{
    // The poller asks every 500 ms while an image sits on the clipboard.
    // GetClipboardSequenceNumber() changes on every clipboard write by any
    // app, so cache the converted PNG against it instead of re-encoding.
    static std::mutex s_cacheMutex;
    static DWORD s_cachedSequence = 0;
    static std::string s_cachedPng;
    std::lock_guard<std::mutex> lock(s_cacheMutex);

    const DWORD sequence = GetClipboardSequenceNumber();
    if (sequence != 0 && sequence == s_cachedSequence)
        return s_cachedPng;

    if (!OpenClipboard(nullptr))
        return {}; // another app holds it; try again next poll (not cached)

    std::string png;
    std::string dib;
    if (HANDLE h = GetClipboardData(pngClipboardFormat()))
    {
        // One byte past the cap so the manager sees "too large" rather than
        // a truncated image it might accept.
        png = copyGlobal(h, ImageData::kMaxImageBytes + 1);
    }
    else if (HANDLE hDib = GetClipboardData(CF_DIB))
    {
        // Bounded by the pixel cap (4 bytes/pixel) plus headers; dibToPng
        // rejects anything larger anyway.
        dib = copyGlobal(hDib, static_cast<size_t>(ImageData::kMaxImagePixels * 4 + 4096));
    }
    // Release the clipboard before the (comparatively slow) WIC encode so
    // other apps aren't blocked on us.
    CloseClipboard();

    if (png.empty() && !dib.empty() && !dibToPng(dib, png))
        png.clear();

    s_cachedSequence = sequence;
    s_cachedPng = png;
    return png;
}

void ClipboardManager::writeClipboardImage(const std::string &png)
{
    // Convert before opening the clipboard, for the same reason as above.
    std::string dib;
    const bool haveDib = pngToDib(png, dib);

    if (!OpenClipboard(nullptr))
        return;
    EmptyClipboard();
    setClipboardBytes(pngClipboardFormat(), png);
    if (haveDib)
        setClipboardBytes(CF_DIB, dib);
    CloseClipboard();
}

#endif // _WIN32
