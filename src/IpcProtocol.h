#pragma once

#include "ClipboardManager.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

/**
 * @brief The request/reply protocol between the CLI and the running daemon.
 *
 * The transport differs per platform (a Unix domain socket, or a token-checked
 * loopback socket on Windows) but the conversation is the same, so it lives
 * here, in one place that tests can drive without any socket at all. Each
 * connection carries one request line and one reply.
 *
 *     snapshot                       -> "V <version>" + one line per entry
 *     delete <version> <selection>   -> "OK <count>" | "CHANGED" | "RANGE" | "ERR <reason>"
 *     history                        -> one line per entry (no version)
 *
 * <selection> uses the HistorySelection grammar ("1-3,5"). The daemon applies
 * a delete only if <version> still matches its history (see
 * ClipboardManager::removeEntries), and writes the history to disk straight
 * after, so a deleted entry does not linger in the file until shutdown.
 */
namespace IpcProtocol
{
    /// Requests longer than this are refused unread. A real request is a
    /// command word, a version and at most a 50-entry selection.
    constexpr std::size_t kMaxRequestBytes = 4096;

    /**
     * @brief Answer one request.
     *
     * @param request      The request line, without its trailing newline.
     * @param historyPath  Where to persist the history after a deletion.
     */
    std::string handle(ClipboardManager &manager, const std::string &request,
                       const std::string &historyPath);

    std::string snapshotRequest();
    std::string deleteRequest(std::uint64_t version, const std::vector<std::size_t> &zeroBasedIndices);

    struct DeleteReply
    {
        enum class Kind
        {
            Removed,
            HistoryChanged,
            OutOfRange,
            Invalid, ///< "ERR ...", or a reply that is not part of the protocol.
        };
        Kind kind = Kind::Invalid;
        std::size_t removed = 0;
    };

    DeleteReply parseDeleteReply(const std::string &reply);

    /// Strip trailing newline and spaces, so "snapshot", "snapshot\n" and
    /// "snapshot\r\n" are the same request.
    std::string trimLine(std::string line);
}
