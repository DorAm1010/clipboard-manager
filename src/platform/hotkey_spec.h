#pragma once

#include <string>

/**
 * @brief Parsing of hotkey spec strings such as "ctrl+alt+v".
 *
 * The spec syntax, the set of accepted key names and the validation rules are
 * defined here once, so all three platforms accept exactly the same
 * configuration. Each platform then only has to translate a Key into its own
 * native key code (Carbon kVK_*, X11 KeySym, Win32 VK_*), which is the only
 * part that genuinely differs.
 *
 * Previously each backend had its own parser, so the same config file could be
 * valid on one OS and silently rejected on another.
 *
 * Syntax: modifiers and the key joined by '+', in any order, case-insensitive.
 * At least one modifier and exactly one key are required — a bare key would
 * capture that key system-wide, which is never wanted.
 */
namespace HotkeySpec
{
    enum Modifier : unsigned
    {
        ModCmd = 1u << 0,   ///< Command on macOS; the Super/Windows key elsewhere.
        ModCtrl = 1u << 1,
        ModAlt = 1u << 2,   ///< Option on macOS.
        ModShift = 1u << 3,
    };

    /// Every key a hotkey may use. Deliberately platform-neutral; see
    /// nativeKeyCode() in each hotkey_*.{mm,cpp} for the translation.
    enum class Key
    {
        None,

        A, B, C, D, E, F, G, H, I, J, K, L, M,
        N, O, P, Q, R, S, T, U, V, W, X, Y, Z,

        Digit0, Digit1, Digit2, Digit3, Digit4,
        Digit5, Digit6, Digit7, Digit8, Digit9,

        F1, F2, F3, F4, F5, F6,
        F7, F8, F9, F10, F11, F12,

        Left, Right, Up, Down,

        Space, Tab, Return, Escape, Backspace, Delete,
        Home, End, PageUp, PageDown, Insert,
    };

    struct Parsed
    {
        unsigned modifiers = 0;
        Key key = Key::None;

        /// A hotkey needs one key and at least one modifier to be registrable.
        bool isValid() const { return key != Key::None && modifiers != 0; }
    };

    /**
     * @brief Parse a spec string. Unrecognised tokens are ignored, so an
     *        invalid spec surfaces as isValid() == false rather than an error.
     */
    Parsed parse(const std::string &spec);

    /// Canonical name of a key, as accepted by parse(). Empty for Key::None.
    std::string keyName(Key key);

    /// One-line summary of accepted key names, for help text and warnings.
    std::string supportedKeysSummary();
}
