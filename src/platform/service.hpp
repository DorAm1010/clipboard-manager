#pragma once

#include "platform/paths.h"
#include "ClipboardManager.h"

#include <string>

namespace Service
{
    /**
     * @brief Absolute path to the daemon's PID file.
     *
     * Computed once, on first use. These are inline functions wrapping a
     * function-local static rather than namespace-scope constants: a
     * `const std::string` at namespace scope in a header has internal
     * linkage, so every translation unit including this header would get its
     * own copy and run getDataDir() — which creates directories and sets
     * permissions — during static initialisation, before main().
     */
    inline const std::string &pidFilePath()
    {
        static const std::string path = getDataDir() + "clipboard-manager.pid";
        return path;
    }

    /**
     * @brief Absolute path to the IPC socket file (Unix only).
     *
     * Windows advertises a loopback port in its own file instead and never
     * calls this; the lazy initialisation means it does no work there.
     */
    inline const std::string &socketPath()
    {
        static const std::string path = getSocketPath();
        return path;
    }

    /**
     * @brief Detach into the background as a daemon.
     *
     * On Unix this forks, starts a new session, and then RE-EXECUTES this same
     * binary — hence the argv passthrough. The re-exec is required, not
     * bookkeeping: libdispatch and XPC (which AppKit is built on) are
     * unsupported in a forked child that never calls exec(). See the
     * implementation in service_unix.cpp.
     *
     * @param argv  The original argv, re-used verbatim for the exec. The
     *              re-executed process is told not to daemonize again via an
     *              environment marker, so it proceeds straight to running.
     */
    int daemonize(char *argv[]);

    /// True when this process is the post-exec daemon (see daemonize()), i.e.
    /// it must NOT try to daemonize a second time.
    bool isReExecutedDaemon();
    int stop();
    /**
     * @brief Serve IPC requests from the CLI until the manager stops.
     *
     * One request per connection; see IpcProtocol for what is understood.
     * Runs on its own thread inside the daemon.
     */
    void runRequestServer(ClipboardManager &manager);
    /**
     * @brief Send one request line to the running daemon and collect its reply.
     *
     * See IpcProtocol for the requests. Returns false, printing nothing, if the
     * daemon cannot be reached or the reply is cut short — the caller decides
     * what that means and what to tell the user.
     */
    bool sendRequest(const std::string &request, std::string &reply);

    /**
     * @brief Check whether a clipboard-manager daemon is already running.
     *
     * Reads the PID file and verifies the process it names is still alive
     * (kill(pid, 0) on Unix / OpenProcess+GetExitCodeProcess on Windows — the
     * same liveness check --kill already relies on). A stale PID file (the
     * process crashed or the machine rebooted without a clean --kill) is
     * treated as "not running" and does not block a fresh start.
     *
     * This can't fully distinguish "our own daemon" from an unrelated process
     * that happens to have been assigned the same PID since ours exited (PID
     * reuse) — a rare enough collision in practice that this project accepts
     * the same level of rigor --kill already uses, rather than adding
     * per-platform executable-path verification for a single-user tool.
     *
     * @return The PID of the running daemon if one is found, or 0 if none is.
     */
    long isAlreadyRunning();
}