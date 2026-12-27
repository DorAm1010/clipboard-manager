#pragma once

#include "ClipboardManager.h"

#include <cstddef>
#include <cstdint>
#include <istream>
#include <memory>
#include <ostream>
#include <string>
#include <vector>

/**
 * @brief The user-facing history commands: listing and deleting entries.
 *
 * Each command runs against a Store — wherever the authoritative history
 * lives right now — so the same code serves three situations:
 *
 *   - DaemonStore   the daemon is running and owns the history in memory;
 *                   changes must go through it, or it would overwrite them
 *                   when it next saves.
 *   - FileStore     no daemon is running; the saved file is the history.
 *   - ManagerStore  interactive mode, which owns its own in-process manager.
 *
 * Commands take their streams and terminal facts in an Io, so tests can drive
 * them end to end with string streams and a ManagerStore.
 */
namespace HistoryCommands
{
    /// The history limit used by every mode of the app.
    constexpr std::size_t kHistoryLimit = 50;

    enum class RemoveOutcome
    {
        Removed,
        HistoryChanged, ///< The history moved on since the snapshot; nothing deleted.
        OutOfRange,     ///< Nothing deleted.
        Failed,         ///< The store could not be reached or gave no clear answer.
    };

    class Store
    {
    public:
        virtual ~Store() = default;

        /// The history and its version. False if it could not be obtained.
        virtual bool snapshot(HistorySnapshot &out) = 0;

        /// Delete zero-based positions resolved against snapshot @p version,
        /// and persist the result.
        virtual RemoveOutcome remove(const std::vector<std::size_t> &indices, std::uint64_t version) = 0;
    };

    /// A manager in this process. Persists to @p historyPath after a removal.
    class ManagerStore : public Store
    {
    public:
        ManagerStore(ClipboardManager &manager, std::string historyPath);
        bool snapshot(HistorySnapshot &out) override;
        RemoveOutcome remove(const std::vector<std::size_t> &indices, std::uint64_t version) override;

    private:
        ClipboardManager &m_manager;
        std::string m_historyPath;
    };

    /// The saved history file, used when no daemon is running.
    class FileStore : public Store
    {
    public:
        explicit FileStore(const std::string &historyPath);
        bool snapshot(HistorySnapshot &out) override;
        RemoveOutcome remove(const std::vector<std::size_t> &indices, std::uint64_t version) override;

    private:
        ClipboardManager m_manager;
        ManagerStore m_store;
    };

    /// The running daemon, over IPC.
    class DaemonStore : public Store
    {
    public:
        bool snapshot(HistorySnapshot &out) override;
        RemoveOutcome remove(const std::vector<std::size_t> &indices, std::uint64_t version) override;
    };

    enum class StoreKind
    {
        Daemon,
        File,
        Unreachable, ///< A daemon is running but did not answer.
    };

    struct OpenedStore
    {
        StoreKind kind = StoreKind::Unreachable;
        std::unique_ptr<Store> store; ///< Null when Unreachable.
        long daemonPid = 0;           ///< Set when Unreachable.
    };

    /**
     * @brief Find where the history lives right now.
     *
     * Asks the daemon first rather than trusting the PID file, because a
     * `--foreground` daemon writes no PID file but still owns the history.
     * Only if nothing answers is the PID file consulted, to tell "not running"
     * (use the file) from "running but not answering" (touch nothing).
     */
    OpenedStore openStore();

    struct Io
    {
        std::istream &in;
        std::ostream &out;
        std::ostream &err;
        bool inputIsTerminal = false; ///< Whether a confirmation can be asked.
        bool errColor = false;        ///< Whether `err` is a terminal that takes colour.
        bool outColor = false;        ///< Whether `out` is a terminal that takes colour.

        /// What to suggest when a confirmation is needed but input is not a
        /// terminal. The CLI offers --yes; interactive mode has no such flag.
        std::string noTerminalHint = "Re-run with --yes to skip the prompt.";
    };

    /// `--history`: print the history as a numbered table. Returns an exit code.
    int list(Store &store, Io &io);

    /// What a deletion targets.
    enum class Target
    {
        All,      ///< Every entry.
        Numbers,  ///< A HistorySelection spec such as "1,3,5-7".
        Matching, ///< Entries matching a search, as the popup's search does.
    };

    struct ClearRequest
    {
        Target target = Target::All;
        std::string argument;   ///< The spec or the search text.
        bool assumeYes = false; ///< Skip the confirmation (`--yes`).
    };

    /**
     * @brief Delete entries: resolve, preview, confirm, then remove.
     *
     * All or nothing throughout. A selection with any problem deletes
     * nothing, and so does a history that changed between the preview and
     * the confirmation. Returns 0 only if something was deleted.
     */
    int clear(Store &store, const ClearRequest &request, Io &io);

    enum class InteractiveParse
    {
        NotAClearCommand, ///< Some other interactive command; leave it alone.
        Ok,               ///< `out` holds the request.
        Error,            ///< A clear command used wrongly; `error` says how.
    };

    /**
     * @brief Recognise interactive mode's deletion commands.
     *
     *     c | clear                  everything
     *     c SELECTION                numbers, as for --clear ("c 1,3,5-7")
     *     cm TEXT | clear-matching   entries containing TEXT
     *
     * Interactive deletions always ask first; there is no --yes here.
     */
    InteractiveParse parseInteractiveClear(const std::string &line, ClearRequest &out,
                                           std::string &error);

    /// The message for a daemon that is running but did not answer.
    void reportUnreachable(long pid, Io &io);
}
