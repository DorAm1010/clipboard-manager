#include "HistoryCommands.h"

#include "CliTable.h"
#include "HistorySelection.h"
#include "IpcProtocol.h"
#include "platform/paths.h"
#include "platform/service.hpp"

#include <algorithm>
#include <cctype>

namespace HistoryCommands
{
    // ─── Stores ──────────────────────────────────────────────────────────

    ManagerStore::ManagerStore(ClipboardManager &manager, std::string historyPath)
        : m_manager(manager), m_historyPath(std::move(historyPath))
    {
    }

    bool ManagerStore::snapshot(HistorySnapshot &out)
    {
        out = m_manager.snapshot();
        return true;
    }

    RemoveOutcome ManagerStore::remove(const std::vector<std::size_t> &indices, std::uint64_t version)
    {
        switch (m_manager.removeEntries(indices, version))
        {
        case RemoveStatus::Removed:
            // Persist straight away: a deleted entry must not survive in the
            // file until whenever this process next happens to save.
            m_manager.saveHistory(m_historyPath);
            return RemoveOutcome::Removed;
        case RemoveStatus::HistoryChanged:
            return RemoveOutcome::HistoryChanged;
        case RemoveStatus::OutOfRange:
            return RemoveOutcome::OutOfRange;
        }
        return RemoveOutcome::Failed;
    }

    FileStore::FileStore(const std::string &historyPath)
        : m_manager(kHistoryLimit, 500), m_store(m_manager, historyPath)
    {
        // The poller is never started: this manager only holds the file's
        // contents for the length of one command.
        m_manager.loadHistory(historyPath);
    }

    bool FileStore::snapshot(HistorySnapshot &out)
    {
        return m_store.snapshot(out);
    }

    RemoveOutcome FileStore::remove(const std::vector<std::size_t> &indices, std::uint64_t version)
    {
        return m_store.remove(indices, version);
    }

    bool DaemonStore::snapshot(HistorySnapshot &out)
    {
        std::string reply;
        return Service::sendRequest(IpcProtocol::snapshotRequest(), reply) &&
               ClipboardManager::parseSnapshot(reply, out);
    }

    RemoveOutcome DaemonStore::remove(const std::vector<std::size_t> &indices, std::uint64_t version)
    {
        std::string reply;
        if (!Service::sendRequest(IpcProtocol::deleteRequest(version, indices), reply))
        {
            return RemoveOutcome::Failed;
        }
        switch (IpcProtocol::parseDeleteReply(reply).kind)
        {
        case IpcProtocol::DeleteReply::Kind::Removed:
            return RemoveOutcome::Removed;
        case IpcProtocol::DeleteReply::Kind::HistoryChanged:
            return RemoveOutcome::HistoryChanged;
        case IpcProtocol::DeleteReply::Kind::OutOfRange:
            return RemoveOutcome::OutOfRange;
        case IpcProtocol::DeleteReply::Kind::Invalid:
            break;
        }
        return RemoveOutcome::Failed;
    }

    OpenedStore openStore()
    {
        OpenedStore opened;

        DaemonStore probe;
        HistorySnapshot ignored;
        if (probe.snapshot(ignored))
        {
            opened.kind = StoreKind::Daemon;
            opened.store = std::make_unique<DaemonStore>();
            return opened;
        }

        const long pid = Service::isAlreadyRunning();
        if (pid > 0)
        {
            opened.kind = StoreKind::Unreachable;
            opened.daemonPid = pid;
            return opened;
        }

        opened.kind = StoreKind::File;
        opened.store = std::make_unique<FileStore>(getHistoryFilePath());
        return opened;
    }

    // ─── Messages ────────────────────────────────────────────────────────

    namespace
    {
        const char *kRed = "\033[31m";
        const char *kGreen = "\033[32m";
        const char *kReset = "\033[0m";

        void fail(Io &io, const std::string &headline)
        {
            io.err << (io.errColor ? kRed : "") << "✖ " << (io.errColor ? kReset : "") << headline << "\n";
        }

        void detail(Io &io, const std::string &line)
        {
            io.err << "  " << line << "\n";
        }

        std::string entries(std::size_t n)
        {
            return std::to_string(n) + (n == 1 ? " entry" : " entries");
        }

        std::string validRange(std::size_t size)
        {
            if (size == 0)
                return "The history is empty.";
            return "History has " + entries(size) + " (valid: " +
                   (size == 1 ? std::string("1") : "1-" + std::to_string(size)) + ").";
        }

        const char *kNothingDeleted = "Nothing was deleted.";
        const char *kGrammarHint = "Use a number (3), a range (2-5), or a comma list (1,3,5-7).";

        std::string trim(const std::string &s)
        {
            std::size_t b = 0, e = s.size();
            while (b < e && std::isspace(static_cast<unsigned char>(s[b])))
                ++b;
            while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1])))
                --e;
            return s.substr(b, e - b);
        }

        std::string lower(std::string s)
        {
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        }

        void reportParseError(const HistorySelection::ParseResult &parsed, const std::string &spec, Io &io)
        {
            switch (parsed.error)
            {
            case HistorySelection::ParseError::EmptyItem:
                fail(io, "Invalid selection: '" + trim(spec) + "' has an empty item.");
                break;
            case HistorySelection::ParseError::NotANumber:
                fail(io, "Invalid index: '" + parsed.offendingItem + "'");
                break;
            case HistorySelection::ParseError::Reversed:
                fail(io, "Invalid range: '" + parsed.offendingItem + "' starts after it ends.");
                break;
            case HistorySelection::ParseError::None:
                return;
            }
            detail(io, kGrammarHint);
            detail(io, kNothingDeleted);
        }

        // Ask before deleting. Returns false (and says why) if it must not go ahead.
        bool confirm(std::size_t count, Io &io)
        {
            if (!io.inputIsTerminal)
            {
                fail(io, "Not deleting without confirmation: input is not a terminal.");
                detail(io, io.noTerminalHint);
                return false;
            }

            io.out << "Delete " << entries(count) << "? [y/N] " << std::flush;
            std::string answer;
            if (!std::getline(io.in, answer))
            {
                // End of input (Ctrl+D) is a "no", and says so like one.
                io.out << "\n" << kNothingDeleted << "\n";
                return false;
            }
            const std::string a = lower(trim(answer));
            if (a == "y" || a == "yes")
                return true;

            io.out << kNothingDeleted << "\n";
            return false;
        }
    }

    InteractiveParse parseInteractiveClear(const std::string &line, ClearRequest &out,
                                           std::string &error)
    {
        const std::string trimmed = trim(line);
        const std::size_t space = trimmed.find_first_of(" \t");
        const std::string word = trimmed.substr(0, space);
        const std::string rest = space == std::string::npos ? "" : trim(trimmed.substr(space));

        out = ClearRequest{};
        out.assumeYes = false;

        if (word == "c" || word == "clear")
        {
            out.target = rest.empty() ? Target::All : Target::Numbers;
            out.argument = rest;
            return InteractiveParse::Ok;
        }
        if (word == "cm" || word == "clear-matching")
        {
            if (rest.empty())
            {
                error = "cm needs the text to search for, e.g.  cm password";
                return InteractiveParse::Error;
            }
            out.target = Target::Matching;
            out.argument = rest;
            return InteractiveParse::Ok;
        }
        return InteractiveParse::NotAClearCommand;
    }

    void reportUnreachable(long pid, Io &io)
    {
        fail(io, "The daemon is running (PID " + std::to_string(pid) + ") but did not answer.");
        detail(io, "Try again in a moment. If it keeps happening, restart it:");
        detail(io, "  clipboard-manager --kill && clipboard-manager -d");
    }

    // ─── Commands ────────────────────────────────────────────────────────

    int list(Store &store, Io &io)
    {
        HistorySnapshot snap;
        if (!store.snapshot(snap))
        {
            fail(io, "Could not read the history.");
            return 1;
        }
        if (snap.entries.empty())
        {
            io.out << "(history is empty)\n";
            return 0;
        }
        const std::vector<ClipboardEntry> rows(snap.entries.begin(), snap.entries.end());
        CliTable::print(io.out, "Clipboard History (" + entries(rows.size()) + ")", rows);
        return 0;
    }

    int clear(Store &store, const ClearRequest &request, Io &io)
    {
        HistorySnapshot snap;
        if (!store.snapshot(snap))
        {
            fail(io, "Could not read the history.");
            detail(io, kNothingDeleted);
            return 1;
        }

        std::vector<std::size_t> indices;
        switch (request.target)
        {
        case Target::All:
            if (snap.entries.empty())
            {
                // Already in the requested state, so this is not a failure:
                // `--clear --yes` stays safe to run from a script.
                io.out << "The history is already empty.\n";
                return 0;
            }
            for (std::size_t i = 0; i < snap.entries.size(); ++i)
                indices.push_back(i);
            break;

        case Target::Numbers:
        {
            const HistorySelection::ParseResult parsed = HistorySelection::parse(request.argument);
            if (!parsed.ok())
            {
                reportParseError(parsed, request.argument, io);
                return 1;
            }
            const HistorySelection::Resolution resolved =
                HistorySelection::resolve(parsed.items, snap.entries.size());
            if (!resolved.ok())
            {
                fail(io, "Index out of range: " + HistorySelection::describe(resolved.outOfRange));
                detail(io, validRange(snap.entries.size()) + " " + kNothingDeleted);
                return 1;
            }
            indices = resolved.indices;
            break;
        }

        case Target::Matching:
        {
            const std::string text = trim(request.argument);
            if (text.empty())
            {
                fail(io, "The search text is empty, which would match every entry.");
                detail(io, "To delete everything, use --clear with no number.");
                return 1;
            }
            indices = HistorySelection::matching(snap.entries, text);
            if (indices.empty())
            {
                fail(io, "No entries match \"" + text + "\".");
                detail(io, kNothingDeleted);
                return 1;
            }
            break;
        }
        }

        // Preview, numbered by history position, so what is confirmed is
        // exactly what will go.
        std::vector<ClipboardEntry> rows;
        std::vector<std::size_t> numbers;
        for (std::size_t i : indices)
        {
            rows.push_back(snap.entries[i]);
            numbers.push_back(i + 1);
        }
        CliTable::print(io.out, "About to delete " + entries(rows.size()) + ":", rows, numbers);

        if (!request.assumeYes && !confirm(indices.size(), io))
        {
            return 1;
        }

        switch (store.remove(indices, snap.version))
        {
        case RemoveOutcome::Removed:
            io.out << (io.outColor ? kGreen : "") << "✔ " << (io.outColor ? kReset : "")
                   << "Deleted " << entries(indices.size()) << ".\n";
            return 0;
        case RemoveOutcome::HistoryChanged:
            fail(io, "The history changed before the deletion went through (something new was copied).");
            detail(io, std::string(kNothingDeleted) + " Run the command again to see the current numbers.");
            return 1;
        case RemoveOutcome::OutOfRange:
            fail(io, "Index out of range: the history has shrunk since it was read.");
            detail(io, kNothingDeleted);
            return 1;
        case RemoveOutcome::Failed:
            break;
        }
        fail(io, "Could not confirm the deletion.");
        detail(io, "Run --history to check what the history now contains.");
        return 1;
    }
}
