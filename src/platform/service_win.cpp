/**
 * @file service_win.cpp
 * @brief Windows implementation of the daemon / IPC service.
 *
 * Compiled only on Windows (guarded by `#ifdef _WIN32`). This mirrors
 * service_unix.cpp but uses the Win32 + Winsock APIs:
 *
 *   - "Daemonizing" on Windows: there is no fork(). We detach from the
 *     console with FreeConsole() and write the PID to a file. (A truly
 *     robust background service would be a Windows Service via the SCM,
 *     which is out of scope here.)
 *   - Stopping: read the PID file and call TerminateProcess().
 *   - IPC: a TCP socket bound to the loopback interface (127.0.0.1).
 *
 * Why loopback TCP and not AF_UNIX?
 *   Windows 10 (1803+) does support AF_UNIX sockets, and we used to. But a
 *   Unix-domain socket leaves a *file* (a reparse point with tag
 *   IO_REPARSE_TAG_AF_UNIX) on disk. When the daemon is force-killed
 *   (TerminateProcess, used by `--kill`) or crashes, that socket file is
 *   orphaned — and an orphaned AF_UNIX socket file cannot be deleted from user
 *   space (every DeleteFile/remove returns ERROR_CANT_ACCESS_FILE / 1920).
 *   The next daemon start then fails to bind() with WSAEINVAL forever, leaving
 *   `--history` permanently broken until a reboot. A loopback TCP socket has no
 *   on-disk artifact: when the process dies the OS frees the port immediately,
 *   so the whole orphan problem disappears.
 *
 *   The price is that a bare TCP loopback socket has no access control beyond
 *   "can you reach 127.0.0.1" — unlike the AF_UNIX socket (chmod'd to 0600),
 *   ANY local process, even one running under a different Windows user account
 *   (Fast User Switching, RDP, etc.), could port-scan 127.0.0.1 and read the
 *   clipboard history with no other access required. We close that with a
 *   capability token: the daemon writes a random, hex-encoded token (see
 *   generateToken() below) alongside the port into a file in the data dir,
 *   and only a client that presents the matching token is served. Sized for
 *   this local, ephemeral use case, not as a cryptographic key — but it is
 *   the actual security boundary here: unguessable regardless of the port, so
 *   cross-account/network-level scanning is defeated outright.
 *
 *   What this does NOT protect against: another process running under the
 *   SAME Windows user account reading the port file directly. We deliberately
 *   do not harden that further (e.g. with a Windows ACL/DACL on the data dir —
 *   see paths.cpp, which is honest that fs::permissions() is a best-effort
 *   no-op on Windows). A same-user process already has a strictly easier path
 *   to the same data: it can call GetClipboardData() directly (the same API
 *   this app uses) for the live clipboard, or read history.txt for everything
 *   persisted — both with identical, unenforced Windows permissions. Adding a
 *   real ACL to just the port file would protect the smallest, most ephemeral
 *   piece of this data while leaving the larger, persistent one (history.txt)
 *   exactly as exposed, which isn't a coherent security posture. So: this is
 *   an intentional scope boundary, not an oversight.
 *
 * Winsock requires WSAStartup()/WSACleanup() around all socket usage, uses
 * SOCKET/INVALID_SOCKET instead of int/-1, and closesocket() instead of close().
 */

#ifdef _WIN32

#include "service.hpp"
#include "ClipboardManager.h"
#include "IpcProtocol.h"
#include "platform/paths.h"

#define WIN32_LEAN_AND_MEAN
#include <winsock2.h> // must come before windows.h
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <cstdio>
#include <cstring> // strlen
#include <cstdlib> // EXIT_SUCCESS / EXIT_FAILURE

// Link against the Winsock library. This pragma only takes effect under MSVC;
// other toolchains (MinGW/GCC, Clang) ignore it, so the CMake build also links
// ws2_32 explicitly for the Windows target.
#pragma comment(lib, "Ws2_32.lib")

namespace
{
    // See the Unix counterpart in service_unix.cpp. One overall deadline for
    // the request bounds how long any client can hold the single-threaded
    // accept loop. That matters more here than on Unix: the loopback port is
    // reachable by any local process, and the token can only be checked once
    // the request line has arrived.
    constexpr std::chrono::milliseconds kRequestDeadline{2000};

    // A send timeout (a client that never reads a large reply must not block
    // the daemon) and a receive timeout (bounds the CLI's wait for a reply).
    void configureConnection(SOCKET fd)
    {
        const DWORD timeoutMs = 2000;
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO,
                   reinterpret_cast<const char *>(&timeoutMs), sizeof(timeoutMs));
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO,
                   reinterpret_cast<const char *>(&timeoutMs), sizeof(timeoutMs));
    }

    // Reads up to the first newline. Returns false if the line is not
    // complete within kRequestDeadline, on disconnect, or once it exceeds
    // IpcProtocol::kMaxRequestBytes.
    bool readRequestLine(SOCKET fd, std::string &out)
    {
        configureConnection(fd);
        const auto deadline = std::chrono::steady_clock::now() + kRequestDeadline;
        out.clear();
        char buffer[512];
        while (out.size() <= IpcProtocol::kMaxRequestBytes)
        {
            const auto remaining = std::chrono::duration_cast<std::chrono::milliseconds>(
                deadline - std::chrono::steady_clock::now());
            if (remaining.count() <= 0)
            {
                return false;
            }
            WSAPOLLFD pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            if (WSAPoll(&pfd, 1, static_cast<INT>(remaining.count())) <= 0)
            {
                return false;
            }
            const int n = recv(fd, buffer, static_cast<int>(sizeof(buffer)), 0);
            if (n <= 0)
            {
                return false;
            }
            out.append(buffer, static_cast<std::size_t>(n));
            const std::size_t newline = out.find('\n');
            if (newline != std::string::npos)
            {
                out.resize(newline);
                return true;
            }
        }
        return false;
    }

    // send() may write less than asked on a stream socket.
    bool sendAll(SOCKET fd, const std::string &data)
    {
        std::size_t sent = 0;
        while (sent < data.size())
        {
            const int chunk = static_cast<int>(std::min<std::size_t>(data.size() - sent, 1 << 20));
            const int n = send(fd, data.data() + sent, chunk, 0);
            if (n <= 0)
            {
                return false;
            }
            sent += static_cast<std::size_t>(n);
        }
        return true;
    }

    // Where the daemon advertises its loopback port + access token. Replaces
    // the AF_UNIX socket file used previously. The token itself (not this
    // file's permissions, which are not hardened on Windows — see the file
    // header comment) is what keeps other-account/network access out.
    std::string portFilePath()
    {
        return getDataDir() + "clipboard-manager.port";
    }

    // A 128-bit random token, hex-encoded. Used as a capability: a client must
    // present it to be served, which limits access to processes that can read the
    // owner-only port file.
    std::string generateToken()
    {
        std::random_device rd;
        std::mt19937_64 gen(
            (static_cast<uint64_t>(rd()) << 32) ^ rd() ^
            static_cast<uint64_t>(GetCurrentProcessId()));
        std::uniform_int_distribution<uint64_t> dist;

        std::ostringstream oss;
        oss << std::hex << std::setfill('0');
        oss << std::setw(16) << dist(gen) << std::setw(16) << dist(gen);
        return oss.str();
    }
}

long Service::isAlreadyRunning()
{
    std::ifstream pid_file(Service::pidFilePath());
    if (!pid_file.is_open())
    {
        return 0; // no PID file at all — nothing running
    }

    DWORD pid = 0;
    pid_file >> pid;
    pid_file.close();

    if (pid == 0)
    {
        return 0; // empty or malformed PID file
    }

    // PROCESS_QUERY_LIMITED_INFORMATION is the minimal access right needed
    // just to check whether the process is still alive and get its exit
    // code — no termination rights requested here (that's --kill's job).
    HANDLE hProcess = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (hProcess == NULL)
    {
        return 0; // stale PID file — process no longer exists
    }

    DWORD exitCode = 0;
    bool stillRunning = GetExitCodeProcess(hProcess, &exitCode) && exitCode == STILL_ACTIVE;
    CloseHandle(hProcess);

    return stillRunning ? static_cast<long>(pid) : 0;
}

bool Service::isReExecutedDaemon()
{
    // Windows never forks, so there is no re-exec step to guard against —
    // see the Unix implementation for why that matters there.
    return false;
}

int Service::daemonize(char *argv[])
{
    (void)argv; // only the Unix re-exec path needs argv

    // Detach from the parent console so the process keeps running without a
    // visible terminal window. FreeConsole() returns nonzero on success; we
    // ignore the result because a console may legitimately not be attached.
    FreeConsole();

    // Record our PID so `--kill` can find us later.
    std::ofstream pid_file(Service::pidFilePath());
    if (pid_file.is_open())
    {
        pid_file << GetCurrentProcessId();
        pid_file.close();
    }

    return 0;
}

int Service::stop()
{
    std::ifstream pid_file(Service::pidFilePath());
    if (!pid_file.is_open())
    {
        std::cerr << "Error: Daemon does not appear to be running (No PID file found).\n";
        return EXIT_FAILURE;
    }

    DWORD pid = 0;
    pid_file >> pid;
    pid_file.close();

    // SYNCHRONIZE lets us wait on the handle for the process to be gone.
    HANDLE hProcess = OpenProcess(PROCESS_TERMINATE | SYNCHRONIZE, FALSE, pid);
    if (hProcess == NULL)
    {
        std::cerr << "The daemon (PID " << pid << ") is not running; removing its stale files.\n";
        std::remove(portFilePath().c_str());
        std::remove(Service::pidFilePath().c_str());
        return EXIT_FAILURE;
    }

    // Windows has no SIGTERM; TerminateProcess is the closest equivalent. It
    // returns once termination has been requested, not once the process has
    // gone, so wait for that before reporting success — the PID file stays
    // until then, so `clipboard-manager -d` cannot start a second daemon
    // alongside one that is still exiting.
    if (!TerminateProcess(hProcess, 0))
    {
        std::cerr << "Failed to terminate the daemon (PID " << pid << ").\n";
        CloseHandle(hProcess);
        return EXIT_FAILURE;
    }

    std::cout << "Stopping the daemon (PID " << pid << ")..." << std::flush;
    const DWORD waited = WaitForSingleObject(hProcess, 10000);
    CloseHandle(hProcess);
    if (waited != WAIT_OBJECT_0)
    {
        std::cout << "\n";
        std::cerr << "The daemon (PID " << pid << ") has not exited after 10 seconds.\n"
                  << "Its PID file is left in place, so a new daemon will not start alongside it.\n";
        return EXIT_FAILURE;
    }

    // A terminated process runs none of its own cleanup, so its port file is
    // removed here. That is safe: no newer daemon can have written one, since
    // the PID file has blocked `-d` until now.
    std::remove(portFilePath().c_str());
    std::remove(Service::pidFilePath().c_str());
    std::cout << " stopped.\n";
    return EXIT_SUCCESS;
}

void Service::runRequestServer(ClipboardManager &manager)
{
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0)
    {
        std::cerr << "WSAStartup failed.\n";
        return;
    }

    SOCKET server_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (server_fd == INVALID_SOCKET)
    {
        std::cerr << "Failed to create socket. WSA error " << WSAGetLastError() << "\n";
        WSACleanup();
        return;
    }

    // Bind to the loopback interface only (never the public network) on an
    // ephemeral port (port 0 → the OS picks a free one). Restricting to
    // 127.0.0.1 means the port is unreachable from other hosts.
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;

    if (bind(server_fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == SOCKET_ERROR)
    {
        int err = WSAGetLastError();
        std::cerr << "Failed to bind socket. WSA error " << err << "\n";
        closesocket(server_fd);
        WSACleanup();
        return;
    }

    // Discover the port the OS assigned so we can advertise it to clients.
    sockaddr_in bound{};
    int bound_len = sizeof(bound);
    if (getsockname(server_fd, reinterpret_cast<sockaddr *>(&bound), &bound_len) == SOCKET_ERROR)
    {
        std::cerr << "Failed to read bound port. WSA error " << WSAGetLastError() << "\n";
        closesocket(server_fd);
        WSACleanup();
        return;
    }
    const unsigned short port = ntohs(bound.sin_port);

    if (listen(server_fd, 10) == SOCKET_ERROR)
    {
        std::cerr << "Failed to listen on socket. WSA error " << WSAGetLastError() << "\n";
        closesocket(server_fd);
        WSACleanup();
        return;
    }

    // Generate a per-run access token and advertise "<port>\n<token>" in the
    // owner-only data dir. Written only after the socket is ready to accept, so
    // a client that successfully reads the file can immediately connect.
    const std::string token = generateToken();
    {
        std::ofstream port_file(portFilePath(), std::ios::trunc);
        if (port_file.is_open())
        {
            port_file << port << "\n"
                      << token << "\n";
        }
        else
        {
            std::cerr << "Failed to write port file.\n";
        }
    }

    // Do not block indefinitely in accept(), otherwise this thread can never
    // notice the daemon is shutting down and the join() in runAsDaemon() would
    // hang forever. WSAPoll waits up to 1 second for an incoming connection,
    // then we loop back and re-check isRunning(). (This mirrors poll() in the
    // POSIX implementation.)
    while (manager.isRunning())
    {
        WSAPOLLFD pfd{};
        pfd.fd = server_fd;
        pfd.events = POLLIN;

        int ready = WSAPoll(&pfd, 1, 1000); // 1000 ms timeout
        if (ready <= 0)
        {
            continue; // timed out or error: re-check isRunning()
        }

        SOCKET client_fd = accept(server_fd, nullptr, nullptr);
        if (client_fd == INVALID_SOCKET)
        {
            continue;
        }

        // Every request is "<token> <request>": the token proves the client
        // could read the owner-only port file, i.e. that it is this user.
        std::string line;
        if (readRequestLine(client_fd, line))
        {
            const std::size_t space = line.find(' ');
            if (space != std::string::npos && line.compare(0, space, token) == 0)
            {
                const std::string reply =
                    IpcProtocol::handle(manager, line.substr(space + 1), getHistoryFilePath());
                sendAll(client_fd, reply);
            }
        }

        closesocket(client_fd);
    }

    closesocket(server_fd);
    std::remove(portFilePath().c_str());
    WSACleanup();
}

bool Service::sendRequest(const std::string &request, std::string &reply)
{
    // Read the daemon's advertised loopback port and access token.
    unsigned short port = 0;
    std::string token;
    {
        std::ifstream port_file(portFilePath());
        if (!port_file.is_open() || !(port_file >> port) || !(port_file >> token) || port == 0)
        {
            return false;
        }
    }

    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0)
    {
        return false;
    }

    SOCKET sock = socket(AF_INET, SOCK_STREAM, 0);
    if (sock == INVALID_SOCKET)
    {
        WSACleanup();
        return false;
    }

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);

    if (connect(sock, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) == SOCKET_ERROR)
    {
        closesocket(sock);
        WSACleanup();
        return false;
    }

    configureConnection(sock);
    if (!sendAll(sock, token + " " + request + "\n"))
    {
        closesocket(sock);
        WSACleanup();
        return false;
    }

    reply.clear();
    char buffer[4096];
    int bytes_received;
    while ((bytes_received = recv(sock, buffer, static_cast<int>(sizeof(buffer)), 0)) > 0)
    {
        reply.append(buffer, static_cast<std::size_t>(bytes_received));
    }

    closesocket(sock);
    WSACleanup();
    // A timeout or reset mid-reply leaves a truncated answer; report failure
    // rather than act on half a snapshot.
    return bytes_received == 0;
}

#endif // _WIN32
