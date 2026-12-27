#include "CliTable.h"

#include "ansi.h"

#include <algorithm>
#include <cstdint>
#include <ctime>
#include <iomanip>
#include <sstream>

// The table is built with the standard library only. Padding is measured in
// UTF-8 code points (see displayWidth), so accented characters and the ⏎
// marker align correctly; true double-width glyphs (CJK, emoji) still count as
// width 1 and can misalign — handling them needs a wcwidth-style table.

namespace
{
    // Number of UTF-8 code points, which approximates display width: every byte
    // that is not a continuation byte (0b10xxxxxx) starts a code point.
    int displayWidth(const std::string &s)
    {
        int w = 0;
        for (unsigned char c : s)
            if ((c & 0xC0) != 0x80)
                ++w;
        return w;
    }

    // Length in bytes of the UTF-8 code point starting with byte `c`.
    std::size_t utf8CharLen(unsigned char c)
    {
        if ((c & 0x80) == 0x00)
            return 1;
        if ((c & 0xE0) == 0xC0)
            return 2;
        if ((c & 0xF0) == 0xE0)
            return 3;
        if ((c & 0xF8) == 0xF0)
            return 4;
        return 1; // invalid lead byte: advance one so the walk always progresses
    }

    void appendCodePoint(std::string &out, std::uint32_t cp)
    {
        if (cp < 0x80)
        {
            out += static_cast<char>(cp);
        }
        else if (cp < 0x800)
        {
            out += static_cast<char>(0xC0 | (cp >> 6));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
        else if (cp < 0x10000)
        {
            out += static_cast<char>(0xE0 | (cp >> 12));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
        else
        {
            out += static_cast<char>(0xF0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
            out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
            out += static_cast<char>(0x80 | (cp & 0x3F));
        }
    }

    constexpr std::uint32_t kReplacement = 0xFFFD;

    // Decode one code point starting at s[i] under strict UTF-8 rules: the
    // right number of continuation bytes, no overlong encodings, no UTF-16
    // surrogates, nothing past U+10FFFF. On success sets `len` to the bytes
    // consumed; on any malformation returns U+FFFD with `len` = 1, so the
    // next byte is examined afresh.
    std::uint32_t decodeOne(const std::string &s, std::size_t i, std::size_t &len)
    {
        const unsigned char lead = static_cast<unsigned char>(s[i]);
        len = 1;
        if (lead < 0x80)
            return lead;

        std::size_t need;
        std::uint32_t cp;
        std::uint32_t min;
        if ((lead & 0xE0) == 0xC0)
        {
            need = 1, cp = lead & 0x1F, min = 0x80;
        }
        else if ((lead & 0xF0) == 0xE0)
        {
            need = 2, cp = lead & 0x0F, min = 0x800;
        }
        else if ((lead & 0xF8) == 0xF0)
        {
            need = 3, cp = lead & 0x07, min = 0x10000;
        }
        else
        {
            return kReplacement; // stray continuation byte or invalid lead (0xF8+)
        }

        if (i + need >= s.size())
            return kReplacement; // sequence cut off by the end of the string
        for (std::size_t k = 1; k <= need; ++k)
        {
            const unsigned char c = static_cast<unsigned char>(s[i + k]);
            if ((c & 0xC0) != 0x80)
                return kReplacement;
            cp = (cp << 6) | (c & 0x3F);
        }
        if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF))
            return kReplacement;

        len = need + 1;
        return cp;
    }

    // Clipboard text is untrusted: any application can put anything on the
    // clipboard. Printed raw, control characters are executed by the
    // terminal — ESC sequences move the cursor and overwrite lines (which
    // could redraw a deletion preview so it no longer shows what is being
    // confirmed), retitle the window, or on some terminals write the
    // clipboard (OSC 52). So the text is decoded as strict UTF-8 and judged
    // per code point, never per byte: a lone 0x9B is invalid UTF-8 but is a
    // one-byte CSI to a terminal reading 8-bit, and must not slip through.
    //
    //   line breaks             -> ⏎
    //   tab                     -> space
    //   C0 controls             -> their Control Picture (ESC -> ␛)
    //   DEL                     -> ␡
    //   C1 controls, malformed
    //   UTF-8, bidi overrides   -> U+FFFD
    //
    // Bidi embedding/override/isolate characters are replaced because a
    // terminal that implements bidi would let them reorder what is displayed.
    // Everything else passes through unchanged, re-encoded from the decoded
    // code point, so the output is always valid UTF-8.
    std::string sanitizeForTerminal(const std::string &s)
    {
        std::string out;
        out.reserve(s.size());
        std::size_t i = 0;
        while (i < s.size())
        {
            std::size_t len = 1;
            const std::uint32_t cp = decodeOne(s, i, len);
            i += len;

            if (cp == '\n' || cp == '\r')
                out += "⏎";
            else if (cp == '\t')
                out += ' ';
            else if (cp < 0x20)
                appendCodePoint(out, 0x2400 + cp);
            else if (cp == 0x7F)
                out += "␡";
            else if ((cp >= 0x80 && cp <= 0x9F) ||
                     (cp >= 0x202A && cp <= 0x202E) ||
                     (cp >= 0x2066 && cp <= 0x2069))
                appendCodePoint(out, kReplacement);
            else
                appendCodePoint(out, cp);
        }
        return out;
    }

    std::string padRight(const std::string &s, int width)
    {
        const int len = displayWidth(s);
        return len >= width ? s : s + std::string(static_cast<std::size_t>(width - len), ' ');
    }

    std::string padLeft(const std::string &s, int width)
    {
        const int len = displayWidth(s);
        return len >= width ? s : std::string(static_cast<std::size_t>(width - len), ' ') + s;
    }

    // A horizontal rule such as "├────┼──────┼────┤". Each column reserves
    // width + 2 dashes for the single space of padding on each side.
    std::string hrule(const char *left, const char *mid, const char *right, int w1, int w2, int w3)
    {
        auto seg = [](int w)
        {
            std::string s;
            for (int i = 0; i < w + 2; ++i)
                s += "─";
            return s;
        };
        return std::string(left) + seg(w1) + mid + seg(w2) + mid + seg(w3) + right;
    }
}

namespace CliTable
{
    std::string formatTime(const std::chrono::system_clock::time_point &tp)
    {
        const std::time_t t = std::chrono::system_clock::to_time_t(tp);
        std::tm tm{};
#ifdef _WIN32
        localtime_s(&tm, &t);
#else
        localtime_r(&t, &tm);
#endif
        std::ostringstream oss;
        oss << std::put_time(&tm, "%H:%M:%S");
        return oss.str();
    }

    std::string truncate(const std::string &s, std::size_t maxLen)
    {
        const std::string oneLine = sanitizeForTerminal(s);

        if (static_cast<std::size_t>(displayWidth(oneLine)) <= maxLen)
            return oneLine;

        const std::size_t targetCols = maxLen - 3;
        std::size_t cols = 0;
        std::size_t i = 0;
        while (i < oneLine.size() && cols < targetCols)
        {
            i += utf8CharLen(static_cast<unsigned char>(oneLine[i]));
            ++cols;
        }
        return oneLine.substr(0, i) + "...";
    }

    void print(std::ostream &out, const std::string &heading,
               const std::vector<ClipboardEntry> &entries,
               const std::vector<std::size_t> &numbers)
    {
        auto numberOf = [&](std::size_t row)
        {
            return numbers.empty() ? row + 1 : numbers[row];
        };

        std::size_t widest = 1;
        for (std::size_t i = 0; i < entries.size(); ++i)
            widest = std::max(widest, std::to_string(numberOf(i)).size());

        const int idxW = static_cast<int>(widest);
        const int timeW = 8; // "HH:MM:SS"
        const int contentW = 50;

        out << "\n"
            << heading << "\n";
        out << hrule("┌", "┬", "┐", idxW, timeW, contentW) << "\n";
        out << "│ " << padRight("#", idxW)
            << " │ " << padRight("Time", timeW)
            << " │ " << padRight("Content", contentW) << " │\n";
        out << hrule("├", "┼", "┤", idxW, timeW, contentW) << "\n";

        for (std::size_t i = 0; i < entries.size(); ++i)
        {
            const std::string idx = std::to_string(numberOf(i));
            const std::string tm = formatTime(entries[i].timestamp);
            const std::string content = truncate(entries[i].content, contentW);

            // Colour wraps the already-padded content so the invisible escape
            // codes do not disturb column alignment.
            out << "│ " << padLeft(idx, idxW)
                << " │ " << padRight(tm, timeW)
                << " │ " << ansi::entryColor(i) << padRight(content, contentW) << ansi::reset()
                << " │\n";
        }

        out << hrule("└", "┴", "┘", idxW, timeW, contentW) << "\n\n";
    }
}
