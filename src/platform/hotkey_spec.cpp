#include "hotkey_spec.h"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <unordered_map>
#include <vector>

namespace
{
    /// Named keys. Single letters and digits are handled separately, since
    /// listing all 36 here would be noise.
    const std::unordered_map<std::string, HotkeySpec::Key> &namedKeys()
    {
        using K = HotkeySpec::Key;
        static const std::unordered_map<std::string, K> table = {
            {"space", K::Space},
            {"tab", K::Tab},
            {"return", K::Return},
            {"enter", K::Return},
            {"escape", K::Escape},
            {"esc", K::Escape},
            {"backspace", K::Backspace},
            {"delete", K::Delete},
            {"del", K::Delete},
            {"left", K::Left},
            {"right", K::Right},
            {"up", K::Up},
            {"down", K::Down},
            {"home", K::Home},
            {"end", K::End},
            {"pageup", K::PageUp},
            {"pgup", K::PageUp},
            {"pagedown", K::PageDown},
            {"pgdn", K::PageDown},
            {"insert", K::Insert},
            {"ins", K::Insert},
            {"f1", K::F1},
            {"f2", K::F2},
            {"f3", K::F3},
            {"f4", K::F4},
            {"f5", K::F5},
            {"f6", K::F6},
            {"f7", K::F7},
            {"f8", K::F8},
            {"f9", K::F9},
            {"f10", K::F10},
            {"f11", K::F11},
            {"f12", K::F12},
        };
        return table;
    }

    unsigned modifierFor(const std::string &token)
    {
        if (token == "cmd" || token == "command" ||
            token == "super" || token == "meta" || token == "win")
        {
            return HotkeySpec::ModCmd;
        }
        if (token == "ctrl" || token == "control")
        {
            return HotkeySpec::ModCtrl;
        }
        if (token == "alt" || token == "option")
        {
            return HotkeySpec::ModAlt;
        }
        if (token == "shift")
        {
            return HotkeySpec::ModShift;
        }
        return 0;
    }
}

HotkeySpec::Parsed HotkeySpec::parse(const std::string &spec)
{
    Parsed result;

    std::string lowered = spec;
    std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

    std::istringstream stream(lowered);
    std::string token;
    while (std::getline(stream, token, '+'))
    {
        // Tolerate spacing around the separators ("ctrl + alt + v").
        const size_t first = token.find_first_not_of(" \t");
        const size_t last = token.find_last_not_of(" \t");
        token = (first == std::string::npos) ? std::string() : token.substr(first, last - first + 1);
        if (token.empty())
        {
            continue;
        }

        if (const unsigned modifier = modifierFor(token))
        {
            result.modifiers |= modifier;
            continue;
        }

        if (token.size() == 1)
        {
            const char c = token[0];
            if (c >= 'a' && c <= 'z')
            {
                result.key = static_cast<Key>(static_cast<int>(Key::A) + (c - 'a'));
                continue;
            }
            if (c >= '0' && c <= '9')
            {
                result.key = static_cast<Key>(static_cast<int>(Key::Digit0) + (c - '0'));
                continue;
            }
        }

        const auto named = namedKeys().find(token);
        if (named != namedKeys().end())
        {
            result.key = named->second;
        }
        // Anything else is an unrecognised token and is ignored; the caller
        // detects the problem via isValid().
    }

    return result;
}

std::string HotkeySpec::keyName(Key key)
{
    if (key == Key::None)
    {
        return {};
    }

    const int value = static_cast<int>(key);
    if (value >= static_cast<int>(Key::A) && value <= static_cast<int>(Key::Z))
    {
        return std::string(1, static_cast<char>('a' + (value - static_cast<int>(Key::A))));
    }
    if (value >= static_cast<int>(Key::Digit0) && value <= static_cast<int>(Key::Digit9))
    {
        return std::string(1, static_cast<char>('0' + (value - static_cast<int>(Key::Digit0))));
    }

    // Named keys: report the canonical spelling, i.e. the first name listed
    // for this key rather than whichever alias the user typed.
    switch (key)
    {
    case Key::F1: return "f1";
    case Key::F2: return "f2";
    case Key::F3: return "f3";
    case Key::F4: return "f4";
    case Key::F5: return "f5";
    case Key::F6: return "f6";
    case Key::F7: return "f7";
    case Key::F8: return "f8";
    case Key::F9: return "f9";
    case Key::F10: return "f10";
    case Key::F11: return "f11";
    case Key::F12: return "f12";
    case Key::Left: return "left";
    case Key::Right: return "right";
    case Key::Up: return "up";
    case Key::Down: return "down";
    case Key::Space: return "space";
    case Key::Tab: return "tab";
    case Key::Return: return "return";
    case Key::Escape: return "escape";
    case Key::Backspace: return "backspace";
    case Key::Delete: return "delete";
    case Key::Home: return "home";
    case Key::End: return "end";
    case Key::PageUp: return "pageup";
    case Key::PageDown: return "pagedown";
    case Key::Insert: return "insert";
    default: return {};
    }
}

std::string HotkeySpec::supportedKeysSummary()
{
    return "a-z, 0-9, f1-f12, left/right/up/down, space, tab, return, escape, "
           "backspace, delete, home, end, pageup, pagedown, insert";
}
