#pragma once
// Cross-platform OS, socket, and subprocess helpers (Linux/macOS POSIX + Windows Win32).

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <winsock2.h>
  #include <ws2tcpip.h>
  #include <windows.h>
  #include <shellapi.h>
  using sock_t = SOCKET;
  static constexpr sock_t INVALID_SOCK = INVALID_SOCKET;
#else
  #include <arpa/inet.h>
  #include <errno.h>
  #include <fcntl.h>
  #include <netdb.h>
  #include <netinet/in.h>
  #include <netinet/tcp.h>
  #include <poll.h>
  #include <signal.h>
  #include <sys/select.h>
  #include <sys/socket.h>
  #include <sys/types.h>
  #include <sys/wait.h>
  #include <unistd.h>
  using sock_t = int;
  static constexpr sock_t INVALID_SOCK = -1;
#endif

namespace plat {

inline void init_network() {
#ifdef _WIN32
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
#else
    signal(SIGPIPE, SIG_IGN);
#endif
}

inline void close_sock(sock_t s) {
    if (s == INVALID_SOCK) return;
#ifdef _WIN32
    closesocket(s);
#else
    close(s);
#endif
}

inline void set_nodelay(sock_t s) {
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));
}

inline void set_timeout_ms(sock_t s, int ms) {
#ifdef _WIN32
    DWORD tv = static_cast<DWORD>(ms);
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof(tv));
#else
    timeval tv{};
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

inline bool sock_readable(sock_t s, int timeout_ms) {
#ifdef _WIN32
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(s, &rfds);
    timeval tv{ timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
    return select(0, &rfds, nullptr, nullptr, &tv) > 0;
#else
    pollfd pfd{ s, POLLIN, 0 };
    return poll(&pfd, 1, timeout_ms) > 0;
#endif
}

inline bool send_all(sock_t s, const void* data, size_t len) {
    const char* p = static_cast<const char*>(data);
    while (len > 0) {
#ifdef _WIN32
        int n = send(s, p, static_cast<int>(len > 65536 ? 65536 : len), 0);
#elif defined(MSG_NOSIGNAL)
        ssize_t n = send(s, p, len, MSG_NOSIGNAL);
#else
        ssize_t n = send(s, p, len, 0);
#endif
        if (n <= 0) return false;
        p += n;
        len -= static_cast<size_t>(n);
    }
    return true;
}

inline sock_t tcp_connect(const std::string& host, int port, int timeout_ms) {
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* res = nullptr;
    std::string pstr = std::to_string(port);
    if (getaddrinfo(host.c_str(), pstr.c_str(), &hints, &res) != 0 || !res) return INVALID_SOCK;
    sock_t s = INVALID_SOCK;
    for (addrinfo* rp = res; rp; rp = rp->ai_next) {
        s = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (s == INVALID_SOCK) continue;
        set_timeout_ms(s, timeout_ms);
#ifndef _WIN32
        int fl = fcntl(s, F_GETFL, 0);
        fcntl(s, F_SETFL, fl | O_NONBLOCK);
        int rc = connect(s, rp->ai_addr, rp->ai_addrlen);
        if (rc < 0 && errno == EINPROGRESS) {
            pollfd pfd{ s, POLLOUT, 0 };
            if (poll(&pfd, 1, timeout_ms) <= 0) { close_sock(s); s = INVALID_SOCK; continue; }
            int err = 0; socklen_t el = sizeof(err);
            getsockopt(s, SOL_SOCKET, SO_ERROR, &err, &el);
            if (err != 0) { close_sock(s); s = INVALID_SOCK; continue; }
        } else if (rc < 0) {
            close_sock(s); s = INVALID_SOCK; continue;
        }
        fcntl(s, F_SETFL, fl);
#else
        u_long nb = 1;
        ioctlsocket(s, FIONBIO, &nb);
        int rc = connect(s, rp->ai_addr, static_cast<int>(rp->ai_addrlen));
        if (rc == SOCKET_ERROR && WSAGetLastError() == WSAEWOULDBLOCK) {
            fd_set wfds; FD_ZERO(&wfds); FD_SET(s, &wfds);
            timeval tv{ timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
            if (select(0, nullptr, &wfds, nullptr, &tv) <= 0) { close_sock(s); s = INVALID_SOCK; continue; }
            int err = 0; int el = sizeof(err);
            getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&err), &el);
            if (err != 0) { close_sock(s); s = INVALID_SOCK; continue; }
        } else if (rc == SOCKET_ERROR) {
            close_sock(s); s = INVALID_SOCK; continue;
        }
        nb = 0;
        ioctlsocket(s, FIONBIO, &nb);
#endif
        set_timeout_ms(s, timeout_ms);
        set_nodelay(s);
        break;
    }
    freeaddrinfo(res);
    return s;
}

inline std::string exe_dir() {
#ifdef _WIN32
    char buf[MAX_PATH]{};
    GetModuleFileNameA(nullptr, buf, MAX_PATH);
    return std::filesystem::path(buf).parent_path().string();
#else
    char buf[4096]{};
    ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        return std::filesystem::path(buf).parent_path().string();
    }
    return ".";
#endif
}

inline std::string config_path() {
#ifdef _WIN32
    const char* up = std::getenv("USERPROFILE");
    std::filesystem::path base = up ? std::filesystem::path(up) : std::filesystem::path(".");
#else
    const char* up = std::getenv("HOME");
    std::filesystem::path base = up ? std::filesystem::path(up) : std::filesystem::path(".");
#endif
    return (base / ".config" / "dvbt_cam.json").string();
}

inline std::string temp_dir() {
    std::error_code ec;
    auto p = std::filesystem::temp_directory_path(ec);
    return ec ? "/tmp" : p.string();
}

inline std::string which_exe(const std::string& name) {
    const char* path_env = std::getenv("PATH");
    if (!path_env) return "";
#ifdef _WIN32
    const char sep = ';';
    std::vector<std::string> exts = { "", ".exe", ".cmd", ".bat" };
#else
    const char sep = ':';
    std::vector<std::string> exts = { "" };
#endif
    std::string ps(path_env);
    size_t start = 0;
    while (start <= ps.size()) {
        size_t end = ps.find(sep, start);
        std::string dir = (end == std::string::npos) ? ps.substr(start) : ps.substr(start, end - start);
        if (!dir.empty()) {
            for (const auto& ext : exts) {
                std::filesystem::path cand = std::filesystem::path(dir) / (name + ext);
                std::error_code ec;
                if (std::filesystem::is_regular_file(cand, ec)) {
#ifndef _WIN32
                    if (access(cand.c_str(), X_OK) == 0) return cand.string();
#else
                    return cand.string();
#endif
                }
            }
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return "";
}

inline void open_browser(const std::string& url) {
#ifdef _WIN32
    ShellExecuteA(nullptr, "open", url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
#elif defined(__APPLE__)
    std::string cmd = "open '" + url + "' >/dev/null 2>&1 &";
    if (std::system(cmd.c_str()) != 0) {}
#else
    std::string cmd = "xdg-open '" + url + "' >/dev/null 2>&1 &";
    if (std::system(cmd.c_str()) != 0) {}
#endif
}

inline std::string win_quote_arg(const std::string& a) {
    if (!a.empty() && a.find_first_of(" \t\n\v\"") == std::string::npos) return a;
    std::string r = "\"";
    for (size_t i = 0; i < a.size(); ++i) {
        size_t bs = 0;
        while (i < a.size() && a[i] == '\\') { ++bs; ++i; }
        if (i == a.size()) { r.append(bs * 2, '\\'); break; }
        if (a[i] == '"') { r.append(bs * 2 + 1, '\\'); r.push_back('"'); }
        else { r.append(bs, '\\'); r.push_back(a[i]); }
    }
    r.push_back('"');
    return r;
}

struct ChildProc {
#ifdef _WIN32
    HANDLE hProc = nullptr;
    HANDLE hInW  = nullptr;
    HANDLE hOutR = nullptr;
    HANDLE hErrR = nullptr;
#else
    pid_t pid = -1;
    int fdInW  = -1;
    int fdOutR = -1;
    int fdErrR = -1;
#endif
    std::atomic<bool> exited{false};
    int exit_code = 0;

    bool valid() const {
#ifdef _WIN32
        return hProc != nullptr;
#else
        return pid > 0;
#endif
    }

    bool spawn(const std::vector<std::string>& argv) {
        if (argv.empty()) return false;
#ifdef _WIN32
        SECURITY_ATTRIBUTES sa{ sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE };
        HANDLE inR = nullptr, outW = nullptr, errW = nullptr;
        if (!CreatePipe(&inR, &hInW, &sa, 0)) return false;
        SetHandleInformation(hInW, HANDLE_FLAG_INHERIT, 0);
        if (!CreatePipe(&hOutR, &outW, &sa, 0)) { CloseHandle(inR); CloseHandle(hInW); hInW = nullptr; return false; }
        SetHandleInformation(hOutR, HANDLE_FLAG_INHERIT, 0);
        if (!CreatePipe(&hErrR, &errW, &sa, 0)) {
            CloseHandle(inR); CloseHandle(hInW); CloseHandle(hOutR); CloseHandle(outW);
            hInW = hOutR = nullptr; return false;
        }
        SetHandleInformation(hErrR, HANDLE_FLAG_INHERIT, 0);

        std::string cmdline;
        for (size_t i = 0; i < argv.size(); ++i) {
            if (i) cmdline.push_back(' ');
            cmdline += win_quote_arg(argv[i]);
        }
        STARTUPINFOA si{};
        si.cb = sizeof(si);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput  = inR;
        si.hStdOutput = outW;
        si.hStdError  = errW;
        PROCESS_INFORMATION pi{};
        BOOL ok = CreateProcessA(
            nullptr, cmdline.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
        CloseHandle(inR); CloseHandle(outW); CloseHandle(errW);
        if (!ok) {
            CloseHandle(hInW); CloseHandle(hOutR); CloseHandle(hErrR);
            hInW = hOutR = hErrR = nullptr;
            return false;
        }
        CloseHandle(pi.hThread);
        hProc = pi.hProcess;
        return true;
#else
        int pIn[2], pOut[2], pErr[2];
        if (pipe(pIn) != 0) return false;
        if (pipe(pOut) != 0) { close(pIn[0]); close(pIn[1]); return false; }
        if (pipe(pErr) != 0) { close(pIn[0]); close(pIn[1]); close(pOut[0]); close(pOut[1]); return false; }
        pid_t p = fork();
        if (p < 0) {
            close(pIn[0]); close(pIn[1]); close(pOut[0]); close(pOut[1]); close(pErr[0]); close(pErr[1]);
            return false;
        }
        if (p == 0) {
            dup2(pIn[0], STDIN_FILENO);
            dup2(pOut[1], STDOUT_FILENO);
            dup2(pErr[1], STDERR_FILENO);
            close(pIn[0]); close(pIn[1]); close(pOut[0]); close(pOut[1]); close(pErr[0]); close(pErr[1]);
            std::vector<char*> cargs;
            cargs.reserve(argv.size() + 1);
            for (const auto& s : argv) cargs.push_back(const_cast<char*>(s.c_str()));
            cargs.push_back(nullptr);
            execvp(cargs[0], cargs.data());
            _exit(127);
        }
        close(pIn[0]); close(pOut[1]); close(pErr[1]);
        pid = p; fdInW = pIn[1]; fdOutR = pOut[0]; fdErrR = pErr[0];
        return true;
#endif
    }

    int read_stdout(void* buf, size_t max_len) {
#ifdef _WIN32
        if (!hOutR) return -1;
        DWORD got = 0;
        if (!ReadFile(hOutR, buf, static_cast<DWORD>(max_len), &got, nullptr)) return 0;
        return static_cast<int>(got);
#else
        if (fdOutR < 0) return -1;
        return static_cast<int>(read(fdOutR, buf, max_len));
#endif
    }

    int read_stderr(void* buf, size_t max_len) {
#ifdef _WIN32
        if (!hErrR) return -1;
        DWORD got = 0;
        if (!ReadFile(hErrR, buf, static_cast<DWORD>(max_len), &got, nullptr)) return 0;
        return static_cast<int>(got);
#else
        if (fdErrR < 0) return -1;
        return static_cast<int>(read(fdErrR, buf, max_len));
#endif
    }

    void write_stdin(const char* s, size_t len) {
#ifdef _WIN32
        if (!hInW) return;
        DWORD w = 0;
        WriteFile(hInW, s, static_cast<DWORD>(len), &w, nullptr);
#else
        if (fdInW < 0) return;
        ssize_t n = write(fdInW, s, len);
        (void)n;
#endif
    }

    void close_stdin() {
#ifdef _WIN32
        if (hInW) { CloseHandle(hInW); hInW = nullptr; }
#else
        if (fdInW >= 0) { close(fdInW); fdInW = -1; }
#endif
    }

    void stop_graceful(int wait_ms = 1500) {
        if (!valid() || exited.load()) return;
        write_stdin("q\n", 2);
        close_stdin();
#ifdef _WIN32
        if (WaitForSingleObject(hProc, static_cast<DWORD>(wait_ms)) == WAIT_TIMEOUT) {
            TerminateProcess(hProc, 1);
            WaitForSingleObject(hProc, 500);
        }
        DWORD code = 0;
        GetExitCodeProcess(hProc, &code);
        exit_code = static_cast<int>(code);
        exited = true;
#else
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(wait_ms);
        int status = 0;
        while (std::chrono::steady_clock::now() < deadline) {
            if (exited.load()) return;
            pid_t r = waitpid(pid, &status, WNOHANG);
            if (r == pid) {
                exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
                exited = true;
                return;
            }
            if (r < 0 && errno == ECHILD) {
                exited = true;
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        if (exited.load()) return;
        kill(pid, SIGTERM);
        auto d2 = std::chrono::steady_clock::now() + std::chrono::milliseconds(700);
        while (std::chrono::steady_clock::now() < d2) {
            if (exited.load()) return;
            pid_t r = waitpid(pid, &status, WNOHANG);
            if (r == pid) {
                exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
                exited = true;
                return;
            }
            if (r < 0 && errno == ECHILD) {
                exited = true;
                return;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
        }
        if (!exited.load()) {
            kill(pid, SIGKILL);
            waitpid(pid, &status, 0);
            exit_code = 1;
            exited = true;
        }
#endif
    }

    int wait_exit() {
        if (!valid() || exited.load()) return exit_code;
#ifdef _WIN32
        WaitForSingleObject(hProc, INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(hProc, &code);
        exit_code = static_cast<int>(code);
#else
        int status = 0;
        if (waitpid(pid, &status, 0) == pid) {
            exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : 1;
        }
#endif
        exited = true;
        return exit_code;
    }

    void close_pipes_and_handle() {
#ifdef _WIN32
        if (hInW)  { CloseHandle(hInW);  hInW = nullptr; }
        if (hOutR) { CloseHandle(hOutR); hOutR = nullptr; }
        if (hErrR) { CloseHandle(hErrR); hErrR = nullptr; }
        if (hProc) { CloseHandle(hProc); hProc = nullptr; }
#else
        if (fdInW  >= 0) { close(fdInW);  fdInW = -1; }
        if (fdOutR >= 0) { close(fdOutR); fdOutR = -1; }
        if (fdErrR >= 0) { close(fdErrR); fdErrR = -1; }
        pid = -1;
#endif
    }

    ~ChildProc() { close_pipes_and_handle(); }
};

struct CmdOut {
    int rc = -1;
    std::string out;
    std::string err;
};

inline CmdOut run_cmd_capture(const std::vector<std::string>& argv, int timeout_ms = 5000) {
    CmdOut res;
    ChildProc p;
    if (!p.spawn(argv)) return res;
    p.close_stdin();

    std::atomic<bool> done{false};
    std::thread t_out([&] {
        char b[4096];
        for (;;) {
            int n = p.read_stdout(b, sizeof(b));
            if (n <= 0) break;
            res.out.append(b, n);
        }
    });
    std::thread t_err([&] {
        char b[4096];
        for (;;) {
            int n = p.read_stderr(b, sizeof(b));
            if (n <= 0) break;
            res.err.append(b, n);
        }
    });
    std::thread t_kill([&] {
        auto end = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (!done.load() && std::chrono::steady_clock::now() < end) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        if (!done.load()) p.stop_graceful(50);
    });

    res.rc = p.wait_exit();
    done = true;
    t_out.join();
    t_err.join();
    t_kill.join();
    return res;
}

} // namespace plat
