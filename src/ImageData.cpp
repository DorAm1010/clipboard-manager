#include "ImageData.h"

#include <array>

namespace
{
    constexpr std::array<unsigned char, 8> kPngSignature = {0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};

    uint32_t readBigEndian32(const std::string &s, size_t offset)
    {
        return (static_cast<uint32_t>(static_cast<unsigned char>(s[offset])) << 24) |
               (static_cast<uint32_t>(static_cast<unsigned char>(s[offset + 1])) << 16) |
               (static_cast<uint32_t>(static_cast<unsigned char>(s[offset + 2])) << 8) |
               static_cast<uint32_t>(static_cast<unsigned char>(s[offset + 3]));
    }

    constexpr char kAlphabet[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

    int decodeChar(char c)
    {
        if (c >= 'A' && c <= 'Z')
            return c - 'A';
        if (c >= 'a' && c <= 'z')
            return c - 'a' + 26;
        if (c >= '0' && c <= '9')
            return c - '0' + 52;
        if (c == '+')
            return 62;
        if (c == '/')
            return 63;
        return -1;
    }
}

namespace ImageData
{
    bool pngDimensions(const std::string &png, uint32_t &width, uint32_t &height)
    {
        // Layout: 8-byte signature, then the IHDR chunk, which the PNG spec
        // requires to come first: 4-byte length (always 13), "IHDR", then
        // width and height as big-endian uint32.
        if (png.size() < 8 + 4 + 4 + 8)
            return false;
        for (size_t i = 0; i < kPngSignature.size(); ++i)
        {
            if (static_cast<unsigned char>(png[i]) != kPngSignature[i])
                return false;
        }
        if (readBigEndian32(png, 8) != 13 || png.compare(12, 4, "IHDR") != 0)
            return false;

        const uint32_t w = readBigEndian32(png, 16);
        const uint32_t h = readBigEndian32(png, 20);
        if (w == 0 || h == 0)
            return false;
        width = w;
        height = h;
        return true;
    }

    uint64_t hash64(const std::string &data)
    {
        uint64_t h = 14695981039346656037ull; // FNV offset basis
        for (unsigned char c : data)
        {
            h ^= c;
            h *= 1099511628211ull; // FNV prime
        }
        return h;
    }

    std::string label(uint32_t width, uint32_t height, size_t byteCount)
    {
        std::string size;
        if (byteCount >= 1024u * 1024u)
        {
            // One decimal place for MB, computed in integers to avoid locale-
            // dependent float formatting.
            const size_t tenths = (byteCount * 10 + 512u * 1024u) / (1024u * 1024u);
            size = std::to_string(tenths / 10) + "." + std::to_string(tenths % 10) + " MB";
        }
        else
        {
            size = std::to_string((byteCount + 1023) / 1024) + " KB";
        }
        return "[Image " + std::to_string(width) + "x" + std::to_string(height) + ", " + size + "]";
    }

    std::string base64Encode(const std::string &bytes)
    {
        std::string out;
        out.reserve((bytes.size() + 2) / 3 * 4);
        size_t i = 0;
        for (; i + 2 < bytes.size(); i += 3)
        {
            const uint32_t n = (static_cast<unsigned char>(bytes[i]) << 16) |
                               (static_cast<unsigned char>(bytes[i + 1]) << 8) |
                               static_cast<unsigned char>(bytes[i + 2]);
            out += kAlphabet[(n >> 18) & 63];
            out += kAlphabet[(n >> 12) & 63];
            out += kAlphabet[(n >> 6) & 63];
            out += kAlphabet[n & 63];
        }
        const size_t rest = bytes.size() - i;
        if (rest == 1)
        {
            const uint32_t n = static_cast<unsigned char>(bytes[i]) << 16;
            out += kAlphabet[(n >> 18) & 63];
            out += kAlphabet[(n >> 12) & 63];
            out += "==";
        }
        else if (rest == 2)
        {
            const uint32_t n = (static_cast<unsigned char>(bytes[i]) << 16) |
                               (static_cast<unsigned char>(bytes[i + 1]) << 8);
            out += kAlphabet[(n >> 18) & 63];
            out += kAlphabet[(n >> 12) & 63];
            out += kAlphabet[(n >> 6) & 63];
            out += '=';
        }
        return out;
    }

    bool base64Decode(const std::string &text, std::string &out)
    {
        if (text.size() % 4 != 0)
            return false;
        out.clear();
        out.reserve(text.size() / 4 * 3);
        for (size_t i = 0; i < text.size(); i += 4)
        {
            const bool last = (i + 4 == text.size());
            int v[4];
            int padding = 0;
            for (int j = 0; j < 4; ++j)
            {
                const char c = text[i + j];
                // '=' is only legal as the final one or two characters.
                if (c == '=' && last && j >= 2)
                {
                    v[j] = 0;
                    ++padding;
                    continue;
                }
                if (padding > 0)
                    return false; // data after padding
                v[j] = decodeChar(c);
                if (v[j] < 0)
                    return false;
            }
            const uint32_t n = (v[0] << 18) | (v[1] << 12) | (v[2] << 6) | v[3];
            out += static_cast<char>((n >> 16) & 0xFF);
            if (padding < 2)
                out += static_cast<char>((n >> 8) & 0xFF);
            if (padding < 1)
                out += static_cast<char>(n & 0xFF);
        }
        return true;
    }
}
