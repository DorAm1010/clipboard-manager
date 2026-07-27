// hotkey_spec_test.cpp
//
// Unit tests for the shared hotkey spec parser. This parser is what makes a
// config file mean the same thing on macOS, Linux and Windows, so the syntax
// and the accepted key names are pinned down here rather than discovered
// separately on each OS.
//
// Covers: modifier names and aliases, letters, digits, function keys, named
// keys and their aliases, case and whitespace tolerance, the "modifier
// required" rule, and rejection of unknown tokens.

#include "platform/hotkey_spec.h"

#include <iostream>
#include <string>

namespace
{
    int g_failures = 0;

    // Not assert(): Release defines NDEBUG, which strips it, and Release is
    // what CI builds.
    void check(bool condition, const std::string &description)
    {
        if (!condition)
        {
            std::cerr << "FAIL: " << description << "\n";
            ++g_failures;
        }
    }

    void checkValid(const std::string &spec, unsigned expectedModifiers,
                    HotkeySpec::Key expectedKey)
    {
        const HotkeySpec::Parsed parsed = HotkeySpec::parse(spec);
        if (!parsed.isValid())
        {
            std::cerr << "FAIL: \"" << spec << "\" should parse but did not\n";
            ++g_failures;
            return;
        }
        if (parsed.modifiers != expectedModifiers)
        {
            std::cerr << "FAIL: \"" << spec << "\" modifiers were " << parsed.modifiers
                      << ", expected " << expectedModifiers << "\n";
            ++g_failures;
        }
        if (parsed.key != expectedKey)
        {
            std::cerr << "FAIL: \"" << spec << "\" resolved to key '"
                      << HotkeySpec::keyName(parsed.key) << "', expected '"
                      << HotkeySpec::keyName(expectedKey) << "'\n";
            ++g_failures;
        }
    }

    void checkRejected(const std::string &spec, const std::string &why)
    {
        if (HotkeySpec::parse(spec).isValid())
        {
            std::cerr << "FAIL: \"" << spec << "\" should be rejected (" << why << ")\n";
            ++g_failures;
        }
    }
}

int main()
{
    using K = HotkeySpec::Key;
    constexpr unsigned kCmd = HotkeySpec::ModCmd;
    constexpr unsigned kCtrl = HotkeySpec::ModCtrl;
    constexpr unsigned kAlt = HotkeySpec::ModAlt;
    constexpr unsigned kShift = HotkeySpec::ModShift;

    // ── Modifiers and their aliases ──────────────────────────────────────
    checkValid("cmd+v", kCmd, K::V);
    checkValid("command+v", kCmd, K::V);
    checkValid("super+v", kCmd, K::V);
    checkValid("meta+v", kCmd, K::V);
    checkValid("win+v", kCmd, K::V);
    checkValid("ctrl+v", kCtrl, K::V);
    checkValid("control+v", kCtrl, K::V);
    checkValid("alt+v", kAlt, K::V);
    checkValid("option+v", kAlt, K::V);
    checkValid("shift+v", kShift, K::V);

    // Combined, and order-independent.
    checkValid("ctrl+alt+v", kCtrl | kAlt, K::V);
    checkValid("alt+ctrl+v", kCtrl | kAlt, K::V);
    checkValid("cmd+shift+v", kCmd | kShift, K::V);
    checkValid("cmd+ctrl+alt+shift+v", kCmd | kCtrl | kAlt | kShift, K::V);

    // ── Letters and digits ───────────────────────────────────────────────
    checkValid("ctrl+a", kCtrl, K::A);
    checkValid("ctrl+z", kCtrl, K::Z);
    checkValid("ctrl+0", kCtrl, K::Digit0);
    checkValid("ctrl+9", kCtrl, K::Digit9);

    // ── Function keys ────────────────────────────────────────────────────
    checkValid("ctrl+f1", kCtrl, K::F1);
    checkValid("ctrl+f12", kCtrl, K::F12);
    // "f12" must not be read as "f" followed by junk.
    check(HotkeySpec::parse("ctrl+f12").key != K::F, "f12 is not parsed as the letter f");

    // ── Named keys and aliases ───────────────────────────────────────────
    checkValid("ctrl+space", kCtrl, K::Space);
    checkValid("ctrl+tab", kCtrl, K::Tab);
    checkValid("ctrl+return", kCtrl, K::Return);
    checkValid("ctrl+enter", kCtrl, K::Return);
    checkValid("ctrl+escape", kCtrl, K::Escape);
    checkValid("ctrl+esc", kCtrl, K::Escape);
    checkValid("ctrl+backspace", kCtrl, K::Backspace);
    checkValid("ctrl+delete", kCtrl, K::Delete);
    checkValid("ctrl+del", kCtrl, K::Delete);
    checkValid("ctrl+left", kCtrl, K::Left);
    checkValid("ctrl+right", kCtrl, K::Right);
    checkValid("ctrl+up", kCtrl, K::Up);
    checkValid("ctrl+down", kCtrl, K::Down);
    checkValid("ctrl+home", kCtrl, K::Home);
    checkValid("ctrl+end", kCtrl, K::End);
    checkValid("ctrl+pageup", kCtrl, K::PageUp);
    checkValid("ctrl+pgup", kCtrl, K::PageUp);
    checkValid("ctrl+pagedown", kCtrl, K::PageDown);
    checkValid("ctrl+pgdn", kCtrl, K::PageDown);
    checkValid("ctrl+insert", kCtrl, K::Insert);
    checkValid("ctrl+ins", kCtrl, K::Insert);

    // ── Case and whitespace tolerance ────────────────────────────────────
    checkValid("CTRL+ALT+V", kCtrl | kAlt, K::V);
    checkValid("Ctrl+Alt+V", kCtrl | kAlt, K::V);
    checkValid("ctrl + alt + v", kCtrl | kAlt, K::V);
    checkValid("  ctrl+alt+v  ", kCtrl | kAlt, K::V);

    // ── Rejections ───────────────────────────────────────────────────────
    checkRejected("v", "a bare key would capture that key system-wide");
    checkRejected("space", "a bare named key is still missing a modifier");
    checkRejected("ctrl", "a modifier with no key is not a hotkey");
    checkRejected("ctrl+shift", "modifiers only, still no key");
    checkRejected("", "an empty spec");
    checkRejected("ctrl+nonsense", "an unknown key name");
    checkRejected("ctrl+f13", "f13 is outside the supported f1-f12 range");
    checkRejected("ctrl+-", "punctuation is not supported");

    // ── keyName round-trips ──────────────────────────────────────────────
    check(HotkeySpec::keyName(K::A) == "a", "keyName(A)");
    check(HotkeySpec::keyName(K::Digit7) == "7", "keyName(Digit7)");
    check(HotkeySpec::keyName(K::F11) == "f11", "keyName(F11)");
    check(HotkeySpec::keyName(K::PageDown) == "pagedown", "keyName(PageDown)");
    check(HotkeySpec::keyName(K::None).empty(), "keyName(None) is empty");

    // An alias parses to the same key, and keyName reports the canonical
    // spelling rather than whichever alias was typed.
    check(HotkeySpec::keyName(HotkeySpec::parse("ctrl+esc").key) == "escape",
          "aliases report their canonical name");

    check(!HotkeySpec::supportedKeysSummary().empty(),
          "supportedKeysSummary is non-empty for use in help text");

    if (g_failures == 0)
    {
        std::cout << "hotkey_spec_test: all checks passed\n";
        return 0;
    }
    std::cerr << "hotkey_spec_test: " << g_failures << " check(s) failed\n";
    return 1;
}
