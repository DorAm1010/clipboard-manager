#include "ClipboardManager.h"
#include "CliTable.h"
#include "HistoryCommands.h"
#include "HistorySelection.h"
#include "platform/paths.h"
#include "ansi.h"
#include "platform/service.hpp"

// Global hotkey listener for the popup window (hotkey_mac.mm,
// hotkey_linux.cpp, hotkey_win.cpp).
#if defined(__APPLE__) || defined(__linux__) || defined(_WIN32)
#include "platform/hotkey.h"
#include "platform/hotkey_spec.h"
#endif

#include <CLI/CLI.hpp>
#include <iostream>
#include <iomanip>
#include <sstream>
#include <csignal>
#include <thread>
#include <atomic>
#include <algorithm>
#include <string>
#include <memory>

// For closing stdin from the signal handler (see handleSignal).
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h> // SetConsoleOutputCP
#include <io.h> // _close
#else
#include <unistd.h> // close, STDIN_FILENO
#endif

// ─── Signal handling ──────────────────────────────────────────────────────────

/**
 * @brief Global pointer used to reach the ClipboardManager from the signal handler.
 *
 * Signal handlers are C-style callbacks: they receive only an int (the signal
 * number) and have no access to local variables or `this`. A file-scope
 * pointer is the standard way to bridge this gap. It is set once in main()
 * before any signals can arrive, so no synchronisation is needed.
 */
static ClipboardManager *g_manager = nullptr;

/**
 * @brief Signal handler for SIGINT (Ctrl+C) and SIGTERM.
 *
 * Three things have to happen for a clean shutdown:
 *   1. Stop the polling loop  — g_manager->stop() flips the running flag so the
 *      background monitor thread exits.
 *   2. Unblock the main thread — in interactive mode the main thread is parked
 *      inside std::getline(std::cin, ...), which the signal alone does NOT
 *      interrupt (libc++/libstdc++ retry the read on EINTR). Closing stdin
 *      forces getline to hit end-of-file and return false, so the command loop
 *      breaks and the program shuts down just as if the user had typed `q`.
 *   3. (macOS/Linux daemon mode only) Unblock the hotkey run loop —
 *      Hotkey::runEventLoop() parks the main thread pumping platform events
 *      (CFRunLoopRun() on macOS, a select()-based X11 loop on Linux, a
 *      message loop on Windows); without this call that loop would never
 *      notice the shutdown and the daemon would hang.
 *
 * In daemon mode stdin is already redirected to /dev/null, so closing it is
 * harmless there.
 *
 * Note: close() is async-signal-safe; the std::cout below is not. This is an
 * accepted simplification for a single-user tool.
 *
 * @param signum  The signal number delivered by the OS (unused; we handle
 *                SIGINT and SIGTERM identically).
 */
void handleSignal(int /*signum*/)
{
    std::cout << "\n[Signal] Shutting down...\n";
    if (g_manager)
    {
        g_manager->stop();
    }

#if defined(__APPLE__) || defined(__linux__) || defined(_WIN32)
    Hotkey::requestStop();
#endif

    // Unblock a main thread that is waiting in std::getline by closing stdin.
#ifdef _WIN32
    _close(0);
#else
    close(STDIN_FILENO);
#endif
}

/**
 * @brief Print the full clipboard history as a table.
 *
 * Calls mgr.history() which returns a copy, so this safely iterates a stable
 * snapshot even if the background thread is concurrently adding entries.
 */
void printHistory(const ClipboardManager &mgr)
{
    auto entries = mgr.history();
    if (entries.empty())
    {
        std::cout << "(history is empty)\n";
        return;
    }
    // history() returns a deque; copy into a vector for the table renderer.
    std::vector<ClipboardEntry> rows(entries.begin(), entries.end());
    CliTable::print(std::cout, "Clipboard History (" + std::to_string(rows.size()) + " entries)", rows);
}

/**
 * @brief The real terminal, for the history commands.
 */
HistoryCommands::Io terminalIo()
{
    return HistoryCommands::Io{std::cin, std::cout, std::cerr,
                               ISATTY(0) != 0,  // can a confirmation be asked?
                               ISATTY(2) != 0,  // colour for stderr
                               ISATTY(1) != 0}; // colour for stdout
}

/**
 * @brief Print the entries matching a search, numbered by their position in
 *        the full history.
 *
 * The numbers are what `p` and `c` act on, so they must be history positions,
 * not 1..N within the results — otherwise `c 2` after a search would delete
 * whatever happens to be second in the full history.
 */
void printSearchResults(const ClipboardManager &mgr, const std::string &keyword)
{
    const HistorySnapshot snap = mgr.snapshot();
    const std::vector<std::size_t> matches = HistorySelection::matching(snap.entries, keyword);
    if (matches.empty())
    {
        std::cout << "No entries found containing \"" << keyword << "\".\n";
        return;
    }
    std::vector<ClipboardEntry> rows;
    std::vector<std::size_t> numbers;
    for (std::size_t i : matches)
    {
        rows.push_back(snap.entries[i]);
        numbers.push_back(i + 1);
    }
    CliTable::print(std::cout,
                    "Search Results for \"" + keyword + "\" (" + std::to_string(rows.size()) + " entries)",
                    rows, numbers);
}

void pasteEntry(ClipboardManager &mgr, const std::string &numberStr)
{
    size_t index = 0;
    try
    {
        index = std::stoi(numberStr);
    }
    catch (const std::invalid_argument &)
    {
        std::cout << "Invalid index. Please enter a valid number.\n";
        return;
    }
    catch (const std::out_of_range &)
    {
        std::cout << "Index out of range. Please enter a smaller number.\n";
        return;
    }
    std::string content;
    if (index == 0 || !mgr.pasteEntry(index - 1, content))
    {
        std::cout << "Invalid entry number.\n";
        return;
    }
    // "Paste" the entry into the terminal by printing its full content, and
    // (via pasteEntry) it has also been placed on the system clipboard.
    std::cout << content << "\n";
}

// make this banner into a --help flag in the future
void printPlatformInfo()
{
    std::cout << "╔══════════════════════════════════╗\n";
    std::cout << "║      Clipboard Manager v0.1      ║\n";
    std::cout << "╚══════════════════════════════════╝\n\n";
    std::cout << "Commands (type and press Enter):\n";
    std::cout << "  h          – show history\n";
    std::cout << "  s          – search history\n";
    std::cout << "  p N        – paste entry N\n";
    std::cout << "  c N        – delete entries: 3, 2-5, or 1,3,5-7\n";
    std::cout << "  c          – delete everything\n";
    std::cout << "  cm TEXT    – delete entries containing TEXT\n";
    std::cout << "  q          – quit\n";
    std::cout << "Deletions show what will go and ask first.\n\n";
}

// ─── Entry point ──────────────────────────────────────────────────────────────

void run()
{
    printPlatformInfo();
    // Keep last 50 entries; check the clipboard every 500 ms.
    ClipboardManager manager(50, 500);

    manager.loadHistory(getHistoryFilePath());
    // Expose the manager to the signal handler before registering signals,
    // so the handler is never called with a null pointer.
    g_manager = &manager;

    // Replace the default SIGINT / SIGTERM handlers with our clean-shutdown handler.
    std::signal(SIGINT, handleSignal);
    std::signal(SIGTERM, handleSignal);

    // Register an inline callback (lambda) that fires each time the clipboard
    // changes. The lambda captures nothing — it only uses its parameter.
    // std::flush forces the "> " prompt to appear immediately after the
    // notification line, even though std::cout is line-buffered by default.
    std::string newEntryMessage = "[new] ";
    if (ansi::supportsColor())
    {
        newEntryMessage = std::string(ansi::entryColor(0)) + newEntryMessage + ansi::reset();
    }
    manager.onNewEntry([newEntryMessage](const ClipboardEntry &entry)
                       { std::cout << newEntryMessage
                                   << CliTable::truncate(entry.content, 60)
                                   << "\n> " << std::flush; });

    // Spin up a background thread that runs the blocking poll loop.
    // The lambda captures manager by reference ([&manager]) — the reference
    // stays valid because manager lives in main()'s stack frame for the
    // entire duration of monitorThread.
    std::thread monitorThread([&manager]()
                              { manager.start(); });

    // ── Command loop ──────────────────────────────────────────────────────
    // std::getline blocks until the user presses Enter, then writes the
    // typed line (without the newline) into `line`. It returns false when
    // stdin is closed (e.g., the user presses Ctrl+D on Unix).
    // Deletions act on this process's own manager and save straight away,
    // exactly as --clear does against the daemon.
    HistoryCommands::ManagerStore store(manager, getHistoryFilePath());
    HistoryCommands::Io io = terminalIo();
    io.noTerminalHint = "Interactive deletions always ask; run interactive mode from a terminal.";
    std::string clearError;

    std::string line;
    std::cout << "> " << std::flush;

    while (std::getline(std::cin, line))
    {
        if (line == "q" || line == "quit")
        {
            manager.stop(); // signal the background thread to exit
            break;
        }
        else if (line == "h" || line == "history")
        {
            printHistory(manager);
        }
        else if (HistoryCommands::ClearRequest request;
                 HistoryCommands::parseInteractiveClear(line, request, clearError) !=
                 HistoryCommands::InteractiveParse::NotAClearCommand)
        {
            if (!clearError.empty())
            {
                std::cout << clearError << "\n";
                clearError.clear();
            }
            else
            {
                HistoryCommands::clear(store, request, io);
            }
        }
        else if (line == "s" || line == "search")
        {
            std::cout << "Enter search keyword: ";
            std::string keyword;
            std::getline(std::cin, keyword);
            printSearchResults(manager, keyword);
        }
        else if (line.substr(0, 2) == "p " || line.substr(0, 6) == "paste ")
        {
            std::string numberStr = (line[0] == 'p' && line[1] == ' ')
                                        ? line.substr(2)
                                        : line.substr(6);
            pasteEntry(manager, numberStr);
        }
        else if (line.empty())
        {
            printHistory(manager);
        }
        else if (!line.empty())
        {
            std::cout << "Unknown command. Use h, s, p N, c [N], cm TEXT, or q.\n";
        }
        std::cout << "> " << std::flush;
    }

    // join() blocks the main thread until monitorThread has returned from
    // manager.start(). This is mandatory: destroying a std::thread object
    // that is still joinable calls std::terminate(), crashing the program.
    if (monitorThread.joinable())
    {
        monitorThread.join();
    }
    manager.saveHistory(getHistoryFilePath());
    std::cout << "Goodbye!\n";
}

void runAsDaemon()
{
    // Keep last 50 entries; check the clipboard every 500 ms.
    ClipboardManager manager(50, 500);

    manager.loadHistory(getHistoryFilePath());
    // Expose the manager to the signal handler before registering signals,
    // so the handler is never called with a null pointer.
    g_manager = &manager;

    // Replace the default SIGINT / SIGTERM handlers with our clean-shutdown handler.
    std::signal(SIGINT, handleSignal);
    std::signal(SIGTERM, handleSignal);

    // Spin up a background thread that runs the blocking poll loop.
    // The lambda captures manager by reference ([&manager]) — the reference
    // stays valid because manager lives in main()'s stack frame for the
    // entire duration of monitorThread.
    std::thread monitorThread([&manager]()
                              { manager.start(); });
    std::thread socketThread([&manager]()
                             { Service::runRequestServer(manager); });

#if defined(__APPLE__) || defined(__linux__) || defined(_WIN32)
    // Register the global hotkey and block THIS (main) thread pumping its
    // event loop (Carbon/CoreFoundation on macOS, X11 on Linux, a Win32
    // message loop on Windows — see hotkey_mac.mm / hotkey_linux.cpp /
    // hotkey_win.cpp). monitorThread and socketThread keep running exactly
    // as before on their own threads. handleSignal() calls
    // Hotkey::requestStop() to unblock this on shutdown.
    Hotkey::runEventLoop(manager);
#endif

    // Wait for the background thread to finish (it will run until stop() is called).
    if (monitorThread.joinable())
    {
        monitorThread.join();
    }
    if (socketThread.joinable())
    {
        socketThread.join();
    }
    manager.saveHistory(getHistoryFilePath());
}


#if defined(__APPLE__) || defined(__linux__) || defined(_WIN32)
/**
 * @brief Print where the hotkey is configured and what is actually in effect.
 *
 * Backs --check-config. The daemon cannot report this itself: once detached
 * its stdout and stderr are /dev/null, so a bad hotkey would otherwise just
 * appear not to work with no explanation anywhere.
 *
 * @return 0 when the configuration is usable, 1 when it was rejected and the
 *         default is being substituted, so scripts can detect the problem.
 */
int reportHotkeyConfig()
{
    const Hotkey::ConfigStatus status = Hotkey::describeConfiguredHotkey();

    std::cout << "Config file: " << status.configFilePath << "\n";
    if (!status.configFileProvidedSpec)
    {
        std::cout << "  No 'hotkey' setting found; using the built-in default.\n";
    }

    std::cout << "Hotkey:      " << status.effectiveSpec << "\n";

    if (!status.platformWarning.empty())
    {
        std::cerr << "\nWarning: " << status.platformWarning << "\n";
        return 1;
    }

    if (!status.requestedSpecIsValid)
    {
        std::cerr << "\nWarning: \"" << status.requestedSpec
                  << "\" is not a hotkey this platform can use, so the default"
                     " is being used instead.\n"
                     "         A hotkey needs at least one modifier (cmd, ctrl,"
                     " alt, shift) plus one key.\n"
                     "         Supported keys: "
                  << HotkeySpec::supportedKeysSummary() << "\n"
                     "         For example: hotkey=ctrl+alt+v\n";
        return 1;
    }

    return 0;
}

/**
 * @brief Warn on the terminal if the configured hotkey will not be used.
 *
 * Called before Service::daemonize() detaches, which is the last moment the
 * process can still reach the user's terminal.
 */
void warnIfHotkeyConfigUnusable()
{
    const Hotkey::ConfigStatus status = Hotkey::describeConfiguredHotkey();

    if (!status.platformWarning.empty())
    {
        std::cerr << "Warning: " << status.platformWarning << "\n";
        return;
    }

    if (status.requestedSpecIsValid)
    {
        return;
    }

    std::cerr << "Warning: hotkey \"" << status.requestedSpec << "\" in "
              << status.configFilePath << "\n"
                 "         is not usable on this platform; falling back to "
              << status.effectiveSpec << ".\n"
                 "         Run 'clipboard-manager --check-config' for details.\n";
}
#endif

/**
 * @brief Find where the history lives right now, saying so when it is not
 *        the running daemon.
 *
 * @return The store, or null after explaining why, when a daemon is running
 *         but not answering — acting on the saved file then would be undone
 *         when that daemon next saves.
 */
std::unique_ptr<HistoryCommands::Store> openHistoryStore(HistoryCommands::Io &io)
{
    HistoryCommands::OpenedStore opened = HistoryCommands::openStore();
    switch (opened.kind)
    {
    case HistoryCommands::StoreKind::Unreachable:
        HistoryCommands::reportUnreachable(opened.daemonPid, io);
        return nullptr;
    case HistoryCommands::StoreKind::File:
        io.err << "(The daemon is not running; using the saved history file.)\n";
        break;
    case HistoryCommands::StoreKind::Daemon:
        break;
    }
    return std::move(opened.store);
}

/**
 * @brief Whether --clear / -C was followed by an explicitly empty argument
 *        ("-C \"\"" or "--clear="), as opposed to no argument at all.
 */
bool clearValueWasExplicitlyEmpty(int argc, char *argv[])
{
    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "--clear=")
            return true;
        if ((arg == "-C" || arg == "--clear") && i + 1 < argc && argv[i + 1][0] == '\0')
            return true;
    }
    return false;
}

/**
 * @brief Program entry point.
 *
 * Orchestrates three cooperating components:
 *   1. A ClipboardManager that polls the OS clipboard on a background thread.
 *   2. An OS signal handler that cleanly stops the manager on Ctrl+C / SIGTERM.
 *   3. A command loop on the main thread that reads user input and dispatches
 *      commands (show history, clear history, quit).
 *
 * Threading model:
 *   - Main thread:       reads stdin, prints prompts, dispatches commands.
 *   - monitorThread:     runs ClipboardManager::start(), blocks on sleep(),
 *                        exits when m_running becomes false.
 *   - Signal handler:    not a thread — it interrupts whatever thread happens
 *                        to be executing when the signal arrives.
 *
 * @return 0 on normal exit.
 */
int main(int argc, char *argv[])
{
    CLI::App app{"Clipboard Manager App"};
    bool daemon_mode{false};
    bool stop_mode{false};
    bool history_mode{false};
    bool foreground_mode{false};
    bool check_config_mode{false};
    std::string clear_spec;
    std::string clear_matching_text;
    bool assume_yes{false};

    auto d_flag = app.add_flag("-d,--daemon", daemon_mode, "Run app as a background daemon");
    auto s_flag = app.add_flag("-k,--kill", stop_mode, "kill the running daemon process");
    auto history_flag = app.add_flag("-H,--history", history_mode, "Show the clipboard history and exit");
    auto check_config_flag = app.add_flag("-c,--check-config", check_config_mode,
                                          "Show the config file path and which hotkey is in effect, then exit");
    auto clear_opt = app.add_option(
                            "-C,--clear", clear_spec,
                            "Delete history entries: a number (3), a range (2-5) or a list "
                            "(1,3,5-7), numbered as in --history. With no value, deletes "
                            "everything. Shows what will go and asks first.")
                         ->expected(0, 1);
    auto clear_matching_opt = app.add_option(
        "--clear-matching", clear_matching_text,
        "Delete every entry containing TEXT (case-insensitive, as the popup's search). "
        "Shows what will go and asks first.");
    app.add_flag("-y,--yes", assume_yes, "With --clear or --clear-matching: delete without asking");

    // Debug aid: run the daemon's logic (polling + IPC + hotkey) WITHOUT
    // forking/detaching, so stdout/stderr stay attached to the terminal.
    // Real `--daemon` redirects them to /dev/null (see Service::daemonize()),
    // which makes it impossible to see log output like "[Hotkey] ... pressed!"
    // while developing/testing. Only meaningful together with --daemon.
    app.add_flag("--foreground", foreground_mode,
                 "With --daemon: don't detach, keep logs on this terminal (for debugging)");

    // Production constraint: these three modes are mutually exclusive — you
    // cannot daemonize, kill, and dump history in the same invocation. CLI11's
    // excludes() is symmetric, so one call per pair is enough; we wire every
    // pair so any two-flag combination is rejected with a clear error.
    d_flag->excludes(s_flag);
    d_flag->excludes(history_flag);
    s_flag->excludes(history_flag);
    check_config_flag->excludes(d_flag);
    check_config_flag->excludes(s_flag);
    check_config_flag->excludes(history_flag);
    for (CLI::Option *other : {d_flag, s_flag, history_flag, check_config_flag, clear_matching_opt})
    {
        clear_opt->excludes(other);
    }
    for (CLI::Option *other : {d_flag, s_flag, history_flag, check_config_flag})
    {
        clear_matching_opt->excludes(other);
    }

    // Enforce parsing constraints rules cleanly
    CLI11_PARSE(app, argc, argv);

#ifdef _WIN32
    // The CLI prints UTF-8 (table borders, ✔/✖, the ⏎ marker). Without this
    // the Windows console interprets it in the legacy code page and shows
    // mojibake.
    SetConsoleOutputCP(CP_UTF8);
#endif

    const bool clear_mode = clear_opt->count() > 0;
    const bool clear_matching_mode = clear_matching_opt->count() > 0;

    if (assume_yes && !clear_mode && !clear_matching_mode)
    {
        std::cerr << "--yes only applies to --clear and --clear-matching.\n";
        return 1;
    }

#if defined(__APPLE__)
    // A double-clicked .app bundle is launched with no arguments and no
    // controlling terminal (stdin is not a tty) — auto-enable daemon mode in
    // that case so the packaged app works without the user needing to know
    // about -d. A plain no-argument invocation from a real terminal still
    // gets the interactive CLI, since stdin is a tty there.
    if (!daemon_mode && !stop_mode && !history_mode && !check_config_mode &&
        !clear_mode && !clear_matching_mode && !isatty(fileno(stdin)))
    {
        daemon_mode = true;
    }
#endif

#if defined(__APPLE__) || defined(__linux__) || defined(_WIN32)
    if (check_config_mode)
    {
        return reportHotkeyConfig();
    }
#endif

    // If --kill was requested, call stop and exit early
    if (stop_mode)
    {
        return Service::stop();
    }
    // After CLI11_PARSE:
    if (clear_mode || clear_matching_mode)
    {
        HistoryCommands::ClearRequest request;
        request.assumeYes = assume_yes;
        if (clear_matching_mode)
        {
            request.target = HistoryCommands::Target::Matching;
            request.argument = clear_matching_text;
        }
        else if (clear_spec.empty())
        {
            // A bare --clear means everything, but an explicitly empty value
            // (typically an unset shell variable: --clear "$N") must not
            // silently become "everything". CLI11 reports both as an empty
            // string, so look at what was actually typed.
            if (clearValueWasExplicitlyEmpty(argc, argv))
            {
                std::cerr << "--clear was given an empty value. To delete everything, "
                             "use --clear with no value.\n";
                return 1;
            }
            request.target = HistoryCommands::Target::All;
        }
        else
        {
            request.target = HistoryCommands::Target::Numbers;
            request.argument = clear_spec;
        }

        HistoryCommands::Io io = terminalIo();
        auto store = openHistoryStore(io);
        return store ? HistoryCommands::clear(*store, request, io) : 1;
    }

    if (history_mode)
    {
        HistoryCommands::Io io = terminalIo();
        auto store = openHistoryStore(io);
        return store ? HistoryCommands::list(*store, io) : 1;
    }
    if (daemon_mode)
    {
        // Service::daemonize() re-executes this binary after forking (see its
        // header comment for why). That second process arrives here with
        // daemon_mode set all over again, but it is the SAME process the
        // parent already recorded in the PID file and it is already detached
        // — so it must skip both the duplicate-instance check (which would
        // otherwise match its own PID and refuse to start) and daemonizing a
        // second time, and go straight to running.
        if (Service::isReExecutedDaemon())
        {
            runAsDaemon();
            return 0;
        }

        // Refuse to start a second daemon: two would share, and corrupt, the
        // same history file, hotkey registration and PID file. Checked
        // unconditionally including --foreground, which is a debugging
        // convenience rather than an exemption.
        if (long existingPid = Service::isAlreadyRunning())
        {
            std::cerr << "clipboard-manager is already running (PID " << existingPid
                      << "). Use --kill to stop it first.\n";
            return 1;
        }

        // Both of these must happen while the terminal is still attached:
        // after daemonize() the process can no longer tell the user anything.
        ensureDefaultConfigFile(Hotkey::describeConfiguredHotkey().effectiveSpec);
        warnIfHotkeyConfigUnusable();

        if (foreground_mode)
        {
            std::cout << "[Foreground] Running daemon logic without detaching "
                          "(Ctrl+C to stop; --kill will not find this process "
                          "since no PID file is written in this mode).\n";
        }
        else if (Service::daemonize(argv) != 0)
        {
            std::cerr << "Failed to enter background mode.\n";
            return 1;
        }
        runAsDaemon();
    }
    else
    {
        run();
    }
    return 0;
}
