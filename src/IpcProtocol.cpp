#include "IpcProtocol.h"

#include "HistorySelection.h"

#include <sstream>

namespace IpcProtocol
{
    std::string trimLine(std::string line)
    {
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r' ||
                                 line.back() == ' ' || line.back() == '\t'))
        {
            line.pop_back();
        }
        return line;
    }

    std::string snapshotRequest()
    {
        return "snapshot";
    }

    std::string deleteRequest(std::uint64_t version, const std::vector<std::size_t> &zeroBasedIndices)
    {
        return "delete " + std::to_string(version) + " " + HistorySelection::format(zeroBasedIndices);
    }

    std::string handle(ClipboardManager &manager, const std::string &rawRequest,
                       const std::string &historyPath)
    {
        const std::string request = trimLine(rawRequest);

        if (request == "snapshot")
        {
            return manager.serializeSnapshot();
        }
        if (request == "history")
        {
            return manager.serializeHistory();
        }

        std::istringstream in(request);
        std::string command;
        std::string versionText;
        std::string selection;
        in >> command >> versionText;
        std::getline(in >> std::ws, selection);

        if (command != "delete")
        {
            return "ERR unknown request\n";
        }

        std::uint64_t version = 0;
        try
        {
            std::size_t consumed = 0;
            version = std::stoull(versionText, &consumed);
            if (consumed != versionText.size())
            {
                return "ERR bad version\n";
            }
        }
        catch (const std::exception &)
        {
            return "ERR bad version\n";
        }

        const HistorySelection::ParseResult parsed = HistorySelection::parse(selection);
        if (!parsed.ok())
        {
            return "ERR bad selection\n";
        }

        // The exact bound is checked by removeEntries() under the history's
        // lock. Resolving against the history's capacity first rejects
        // impossible positions before any are expanded, so a request such
        // as "1-99999999999" costs nothing.
        const HistorySelection::Resolution resolved =
            HistorySelection::resolve(parsed.items, manager.maxHistory());
        if (!resolved.ok())
        {
            return "RANGE\n";
        }

        switch (manager.removeEntries(resolved.indices, version))
        {
        case RemoveStatus::Removed:
            manager.saveHistory(historyPath);
            return "OK " + std::to_string(resolved.indices.size()) + "\n";
        case RemoveStatus::HistoryChanged:
            return "CHANGED\n";
        case RemoveStatus::OutOfRange:
            return "RANGE\n";
        }
        return "ERR internal\n";
    }

    DeleteReply parseDeleteReply(const std::string &rawReply)
    {
        const std::string reply = trimLine(rawReply);
        DeleteReply result;

        if (reply == "CHANGED")
        {
            result.kind = DeleteReply::Kind::HistoryChanged;
        }
        else if (reply == "RANGE")
        {
            result.kind = DeleteReply::Kind::OutOfRange;
        }
        else if (reply.compare(0, 3, "OK ") == 0)
        {
            try
            {
                std::size_t consumed = 0;
                result.removed = static_cast<std::size_t>(std::stoull(reply.substr(3), &consumed));
                if (consumed == reply.size() - 3)
                {
                    result.kind = DeleteReply::Kind::Removed;
                }
            }
            catch (const std::exception &)
            {
            }
        }
        return result;
    }
}
