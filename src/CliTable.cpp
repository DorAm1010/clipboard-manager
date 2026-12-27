#include "CliTable.h"

#include "ansi.h"

#include <algorithm>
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
        std::string oneLine;
        oneLine.reserve(s.size());
        for (char c : s)
        {
            if (c == '\n' || c == '\r')
                oneLine += "⏎";
            else
                oneLine += c;
        }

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
