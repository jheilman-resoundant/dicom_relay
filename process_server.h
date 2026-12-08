#pragma once

#include "dcmtk/dcmnet/dul.h"
#include <cerrno>
#include <chrono>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
#ifdef _WIN32
#include <winsock2.h>
#include <windows.h>
#else
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

// The parent only accepts TCP connections. All DICOM work runs in a child.
namespace process_server {
#ifdef _WIN32
using Socket = SOCKET;
constexpr Socket invalidSocket = INVALID_SOCKET;
inline void closeSocket(Socket s) { closesocket(s); }
using Child = HANDLE;
#else
using Socket = int;
constexpr Socket invalidSocket = -1;
inline void closeSocket(Socket s) { close(s); }
using Child = pid_t;
#endif

struct SocketOwner {
    Socket value = invalidSocket;
    ~SocketOwner() { if (value != invalidSocket) closeSocket(value); }
    SocketOwner() = default;
    SocketOwner(const SocketOwner&) = delete;
    SocketOwner& operator=(const SocketOwner&) = delete;
};

inline void reap(std::vector<Child>& children)
{
    for (auto it = children.begin(); it != children.end();) {
#ifdef _WIN32
        const DWORD state = WaitForSingleObject(*it, 0);
        if (state == WAIT_FAILED) throw std::runtime_error("Cannot query child process");
        const bool finished = state == WAIT_OBJECT_0;
        if (finished) CloseHandle(*it);
#else
        const pid_t state = waitpid(*it, nullptr, WNOHANG);
        if (state < 0 && errno != EINTR && errno != ECHILD)
            throw std::runtime_error("Cannot reap child process");
        const bool finished = state > 0 || (state < 0 && errno == ECHILD);
#endif
        if (finished) it = children.erase(it);
        else ++it;
    }
}

#ifdef _WIN32
// Quote according to the Windows C runtime argv parsing rules.
inline std::string quote(const std::string& arg)
{
    std::string result = "\"";
    size_t slashes = 0;
    for (char c : arg) {
        if (c == '\\') { ++slashes; continue; }
        result.append(c == '"' ? 2 * slashes + 1 : slashes, '\\');
        result += c;
        slashes = 0;
    }
    result.append(2 * slashes, '\\');
    return result + '"';
}

inline Child spawn(Socket socket, int argc, char** argv)
{
    char executable[32768];
    DWORD length = GetModuleFileNameA(nullptr, executable, sizeof(executable));
    if (!length || length >= sizeof(executable))
        throw std::runtime_error("Cannot locate relay executable");
    std::string command = quote(executable);
    for (int i = 1; i < argc; ++i) command += " " + quote(argv[i]);
    command += " --child-socket " + std::to_string(socket);
    if (!SetHandleInformation(reinterpret_cast<HANDLE>(socket), HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT))
        throw std::runtime_error("Cannot make connection inheritable");
    STARTUPINFOA startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESHOWWINDOW;
    startup.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION child{};
    if (!CreateProcessA(executable, command.data(), nullptr, nullptr, TRUE, 0,
                        nullptr, nullptr, &startup, &child))
        throw std::runtime_error("Cannot create child process: " + std::to_string(GetLastError()));
    CloseHandle(child.hThread);
    return child.hProcess;
}
#endif

// Returns only in a POSIX child, passing it the accepted socket.
inline Socket serve(int port, int maximum, int argc, char** argv)
{
    SocketOwner listener;
    listener.value = socket(AF_INET, SOCK_STREAM, 0);
    if (listener.value == invalidSocket) throw std::runtime_error("Cannot create listener");
    int enabled = 1;
#ifdef _WIN32
    if (!SetHandleInformation(reinterpret_cast<HANDLE>(listener.value), HANDLE_FLAG_INHERIT, 0))
        throw std::runtime_error("Cannot protect listener from inheritance");
    const int option = SO_EXCLUSIVEADDRUSE;
#else
    const int option = SO_REUSEADDR;
    (void)argc;
    (void)argv;
#endif
    if (setsockopt(listener.value, SOL_SOCKET, option,
                   reinterpret_cast<const char*>(&enabled), sizeof(enabled)) != 0)
        throw std::runtime_error("Cannot configure listener");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(static_cast<unsigned short>(port));
    if (bind(listener.value, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        listen(listener.value, SOMAXCONN) != 0)
        throw std::runtime_error("Cannot bind/listen on port " + std::to_string(port));

    std::vector<Child> children;
    children.reserve(maximum); // Allocate before launching any children.
    for (;;) {
        reap(children);
        if (children.size() >= static_cast<size_t>(maximum)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        fd_set ready;
        FD_ZERO(&ready);
        FD_SET(listener.value, &ready);
        timeval delay{0, 100000};
#ifdef _WIN32
        int selected = select(0, &ready, nullptr, nullptr, &delay);
#else
        int selected = select(listener.value + 1, &ready, nullptr, nullptr, &delay);
        if (selected < 0 && errno == EINTR) continue;
#endif
        if (selected < 0) throw std::runtime_error("Listener select failed");
        if (!selected) continue;
        SocketOwner connection;
        connection.value = accept(listener.value, nullptr, nullptr);
        if (connection.value == invalidSocket) continue;
        try {
#ifdef _WIN32
            children.push_back(spawn(connection.value, argc, argv));
#else
            const pid_t child = fork();
            if (child < 0) throw std::runtime_error("Cannot fork child process");
            if (child == 0) {
                Socket accepted = connection.value;
                connection.value = invalidSocket;
                return accepted; // listener closes here in the child only.
            }
            children.push_back(child);
#endif
        } catch (const std::exception& e) {
            std::cerr << "Association launch failed: " << e.what() << std::endl;
        }
        // Close only the parent's copy; do not shutdown the shared socket.
    }
}
} // namespace process_server
