#include "paths.h"
#include "hotkey_spec.h"

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <system_error>

namespace fs = std::filesystem;

std::string getDataDir()
{
    fs::path dir;

#if defined(__APPLE__)
    // macOS: ~/Library/Application Support/ClipboardManager/
    const char *home = std::getenv("HOME");
    if (home)
    {
        dir = fs::path(home) / "Library" / "Application Support" / "ClipboardManager";
    }

#elif defined(_WIN32)
    // Windows: %APPDATA%\ClipboardManager\   (e.g. C:\Users\you\AppData\Roaming\)
    const char *appdata = std::getenv("APPDATA");
    if (appdata)
    {
        dir = fs::path(appdata) / "ClipboardManager";
    }

#elif defined(__linux__)
    // Linux: $XDG_DATA_HOME/clipboard-manager/ or ~/.local/share/clipboard-manager/
    const char *xdg = std::getenv("XDG_DATA_HOME");
    if (xdg && xdg[0] != '\0')
    {
        dir = fs::path(xdg) / "clipboard-manager";
    }
    else
    {
        const char *home = std::getenv("HOME");
        if (home)
        {
            dir = fs::path(home) / ".local" / "share" / "clipboard-manager";
        }
    }
#endif

    // Fallback: current working directory (should not happen in practice).
    if (dir.empty())
    {
        dir = fs::current_path() / ".clipboard-manager";
    }

    // Create the directory tree if it doesn't exist yet.
    fs::create_directories(dir);

    // This directory holds the clipboard history (which routinely contains
    // secrets) and the IPC socket, so restrict it to the owner only (POSIX
    // 0700). Done with std::filesystem to stay cross-platform; on Windows
    // owner-only access is governed by ACLs and this is a best-effort no-op.
    // Errors are intentionally ignored — a failure here must not stop startup.
    std::error_code ec;
    fs::permissions(dir, fs::perms::owner_all, fs::perm_options::replace, ec);

    return dir.string() + std::string(1, fs::path::preferred_separator);
}

std::string getHistoryFilePath()
{
    return getDataDir() + "history.txt";
}

std::string getSocketPath()
{
    return getDataDir() + "clipboard-manager.sock";
}

std::string getConfigFilePath()
{
    return getDataDir() + "config.txt";
}

std::string getConfiguredHotkeySpec(const std::string &defaultSpec)
{
    std::ifstream configFile(getConfigFilePath());
    if (!configFile.is_open())
    {
        return defaultSpec;
    }

    // Minimal key=value-per-line format, matching the project's existing
    // preference for simple, hand-rollable formats over pulling in a JSON
    // library for one config value (same spirit as history.txt's own custom
    // pipe-delimited format).
    auto trim = [](std::string s)
    {
        size_t start = s.find_first_not_of(" \t\r\n");
        size_t end = s.find_last_not_of(" \t\r\n");
        return (start == std::string::npos) ? std::string() : s.substr(start, end - start + 1);
    };

    std::string line;
    while (std::getline(configFile, line))
    {
        size_t eq = line.find('=');
        if (eq == std::string::npos)
        {
            continue; // not a key=value line (blank, comment, malformed) — skip
        }
        std::string key = trim(line.substr(0, eq));
        std::string value = trim(line.substr(eq + 1));
        if (key == "hotkey" && !value.empty())
        {
            return value;
        }
    }

    return defaultSpec; // file exists but has no (valid) "hotkey" line
}

bool ensureDefaultConfigFile(const std::string &defaultHotkeySpec)
{
    const std::string path = getConfigFilePath();

    // Never touch an existing file: it may hold the user's own settings.
    {
        std::ifstream existing(path);
        if (existing.is_open())
        {
            return false;
        }
    }

    std::ofstream out(path);
    if (!out.is_open())
    {
        return false;
    }

    out << "# clipboard-manager configuration\n"
           "#\n"
           "# Lines starting with '#' are ignored, as is anything without an '='.\n"
           "#\n"
           "# hotkey — the global shortcut that opens the clipboard popup.\n"
           "#\n"
           "#   Modifiers: cmd, ctrl, alt, shift\n"
           "#              'cmd' is the Command key on macOS and the Super /\n"
           "#              Windows key elsewhere; 'super', 'meta' and 'win' are\n"
           "#              accepted as aliases for it on Linux and Windows.\n"
           "#              'option' is an alias for 'alt'.\n"
           "#   Keys:      "
        << HotkeySpec::supportedKeysSummary() << "\n"
           "#              Aliases: enter=return, esc=escape, del=delete,\n"
           "#              pgup=pageup, pgdn=pagedown, ins=insert.\n"
           "#              Punctuation keys are not supported, because their\n"
           "#              codes vary by keyboard layout.\n"
           "#   At least one modifier is required.\n"
           "#\n"
           "#   Examples:  hotkey=ctrl+alt+v\n"
           "#              hotkey=cmd+shift+space\n"
           "#              hotkey=ctrl+alt+f9\n"
           "#\n"
           "# After editing, restart the daemon for the change to take effect:\n"
           "#   clipboard-manager --kill && clipboard-manager -d\n"
           "#\n"
           "# To see which hotkey is actually in effect (and whether this file\n"
           "# parsed correctly):\n"
           "#   clipboard-manager --check-config\n"
           "\n"
           "hotkey="
        << defaultHotkeySpec << "\n";

    out.close();

    // The data directory is already owner-only, but the config file is set
    // explicitly too rather than relying on the inherited umask.
    std::error_code ec;
    fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write,
                    fs::perm_options::replace, ec);

    return true;
}
