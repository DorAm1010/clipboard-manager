#include "HistorySelection.h"

#include <algorithm>
#include <cctype>
#include <limits>

namespace
{
    std::string trim(const std::string &s)
    {
        std::size_t begin = 0;
        std::size_t end = s.size();
        while (begin < end && std::isspace(static_cast<unsigned char>(s[begin])))
            ++begin;
        while (end > begin && std::isspace(static_cast<unsigned char>(s[end - 1])))
            --end;
        return s.substr(begin, end - begin);
    }

    // Digits only: no sign, no decimal point, no inner spaces. A value too
    // large for size_t saturates to the maximum, which resolve() then reports
    // as out of range like any other number past the end.
    bool parseNumber(const std::string &s, std::size_t &out)
    {
        if (s.empty())
            return false;

        constexpr std::size_t kMax = std::numeric_limits<std::size_t>::max();
        std::size_t value = 0;
        for (char c : s)
        {
            if (!std::isdigit(static_cast<unsigned char>(c)))
                return false;
            const std::size_t digit = static_cast<std::size_t>(c - '0');
            value = (value > (kMax - digit) / 10) ? kMax : value * 10 + digit;
        }
        out = value;
        return true;
    }
}

namespace HistorySelection
{
    ParseResult parse(const std::string &spec)
    {
        ParseResult result;

        if (trim(spec).empty())
        {
            result.error = ParseError::EmptyItem;
            return result;
        }

        std::size_t start = 0;
        while (true)
        {
            const std::size_t comma = spec.find(',', start);
            const std::string raw = spec.substr(start, comma == std::string::npos
                                                           ? std::string::npos
                                                           : comma - start);
            const std::string item = trim(raw);

            if (item.empty())
            {
                result.error = ParseError::EmptyItem;
                result.offendingItem = trim(spec);
                result.items.clear();
                return result;
            }

            Item parsed;
            parsed.text = item;

            // A range has exactly one '-' between two numbers. "-5", "5-",
            // "1-2-3" and "5--7" all fail as NotANumber.
            const std::size_t dash = item.find('-');
            bool valid = false;
            if (dash == std::string::npos)
            {
                valid = parseNumber(item, parsed.first);
                parsed.last = parsed.first;
            }
            else
            {
                valid = parseNumber(trim(item.substr(0, dash)), parsed.first) &&
                        parseNumber(trim(item.substr(dash + 1)), parsed.last);
            }

            if (!valid)
            {
                result.error = ParseError::NotANumber;
                result.offendingItem = item;
                result.items.clear();
                return result;
            }
            if (parsed.first > parsed.last)
            {
                result.error = ParseError::Reversed;
                result.offendingItem = item;
                result.items.clear();
                return result;
            }

            result.items.push_back(std::move(parsed));

            if (comma == std::string::npos)
                break;
            start = comma + 1;
        }

        return result;
    }

    Resolution resolve(const std::vector<Item> &items, std::size_t historySize)
    {
        Resolution resolution;

        for (const Item &item : items)
        {
            if (item.first < 1 || item.last > historySize)
            {
                resolution.outOfRange.push_back(item);
            }
        }
        if (!resolution.outOfRange.empty())
        {
            return resolution;
        }

        // Every item is now bounded by historySize, so expanding ranges into
        // positions is bounded too, however the input was written.
        std::vector<bool> selected(historySize, false);
        for (const Item &item : items)
        {
            for (std::size_t n = item.first; n <= item.last; ++n)
            {
                selected[n - 1] = true;
            }
        }
        for (std::size_t i = 0; i < historySize; ++i)
        {
            if (selected[i])
                resolution.indices.push_back(i);
        }
        return resolution;
    }

    std::vector<std::size_t> matching(const std::deque<ClipboardEntry> &entries,
                                      const std::string &keyword)
    {
        std::vector<std::size_t> indices;
        for (std::size_t i = 0; i < entries.size(); ++i)
        {
            if (ClipboardManager::matchesSearch(entries[i], keyword))
                indices.push_back(i);
        }
        return indices;
    }

    std::string format(const std::vector<std::size_t> &zeroBasedIndices)
    {
        std::vector<std::size_t> sorted(zeroBasedIndices);
        std::sort(sorted.begin(), sorted.end());
        sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());

        std::string out;
        std::size_t i = 0;
        while (i < sorted.size())
        {
            std::size_t j = i;
            while (j + 1 < sorted.size() && sorted[j + 1] == sorted[j] + 1)
                ++j;

            if (!out.empty())
                out += ",";
            out += std::to_string(sorted[i] + 1);
            if (j > i)
                out += "-" + std::to_string(sorted[j] + 1);
            i = j + 1;
        }
        return out;
    }

    std::string describe(const std::vector<Item> &items)
    {
        std::string out;
        for (const Item &item : items)
        {
            if (!out.empty())
                out += ", ";
            out += item.text;
        }
        return out;
    }
}
