#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

/**
 * @brief Platform-independent helpers for image clipboard entries.
 *
 * Every platform backend converts whatever image format its clipboard holds
 * (TIFF on macOS, DIB on Windows, image/png on X11) into PNG before handing it
 * to ClipboardManager, and converts back from PNG when writing. PNG is the
 * single format the rest of the program ever sees, so history, persistence,
 * dedup and labels are identical on all three platforms.
 *
 * Nothing in here touches the system clipboard or a UI toolkit, which keeps
 * it directly unit-testable (tests/image_entry_test.cpp).
 */
namespace ImageData
{
    /// Largest single image (as encoded PNG bytes) accepted into history.
    /// Larger images are skipped, not truncated. Bounds the memory one copy
    /// can cost, and how much a backend will read off the clipboard.
    constexpr size_t kMaxImageBytes = 16u * 1024u * 1024u;

    /// Largest image accepted, in pixels (width x height). PNG compresses
    /// well, so a 16 MB file can still decode to gigabytes; this bounds what
    /// a backend will ever decode when writing an image back. 64M pixels
    /// covers an 8K screenshot (33M) with room to spare.
    constexpr uint64_t kMaxImagePixels = 64ull * 1024 * 1024;

    /// Total PNG bytes all image entries together may occupy. When a new
    /// image pushes the total over this, the least-recently-used images are
    /// evicted first (text entries are never evicted for this reason). This
    /// is what keeps history.txt — which stores images inline as base64 —
    /// and the daemon's memory from growing with a pile of screenshots.
    constexpr size_t kMaxTotalImageBytes = 64u * 1024u * 1024u;

    /**
     * @brief Read the pixel dimensions from a PNG's IHDR chunk.
     *
     * Also serves as the "is this really a PNG" check: it validates the
     * 8-byte signature and that the first chunk is a well-formed IHDR with
     * non-zero dimensions. It does not decode pixel data.
     *
     * @return false if @p png is not a recognisable PNG.
     */
    bool pngDimensions(const std::string &png, uint32_t &width, uint32_t &height);

    /// 64-bit FNV-1a hash of @p data. Used to identify an image cheaply
    /// (dedup and popup activation); callers that need certainty also compare
    /// the bytes. Not a security primitive.
    uint64_t hash64(const std::string &data);

    /// Human-readable label shown in the popup, CLI and search, e.g.
    /// "[Image 1280x720, 340 KB]". ASCII-only so every backend can render it.
    std::string label(uint32_t width, uint32_t height, size_t byteCount);

    /// Standard base64 (RFC 4648, with padding), no line breaks.
    std::string base64Encode(const std::string &bytes);

    /**
     * @brief Decode standard base64.
     * @return false on any character outside the alphabet or bad padding;
     *         @p out is unspecified in that case.
     */
    bool base64Decode(const std::string &text, std::string &out);
}
