#pragma once
// Fatal-signal record for unexplained daemon deaths.
//
// At 512 and 1024 nodes (jobs 9214016, 9225544) a cu_fuse daemon vanished during
// startup with nothing in its log: the output log ends at the begin of a
// startup phase. Logging is asynchronous, so a crash loses the tail. This
// handler writes one line, async-signal-safely, to <logs>/<host>-<pid>-fatal.log
// naming the signal and the last startup phase, then re-raises the signal with
// the default action so the exit status and any core dump are unchanged.
// copper-scale-check reads the record and reports it as the drop reason.
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <string>
#include <unistd.h>

namespace CopperStartup {

namespace fatal_detail {
inline char g_path[1024];
inline char g_prefix[256];
inline char g_phase[64] = "not_started";
inline volatile sig_atomic_t g_installed = 0;

inline const char* signame(int sig) {
    switch(sig) {
    case SIGSEGV: return "SIGSEGV";
    case SIGBUS: return "SIGBUS";
    case SIGABRT: return "SIGABRT";
    case SIGFPE: return "SIGFPE";
    case SIGILL: return "SIGILL";
    default: return "signal";
    }
}

inline std::size_t append(char* buf, std::size_t pos, std::size_t cap, const char* s) {
    while(*s && pos + 1 < cap)
        buf[pos++] = *s++;
    return pos;
}

inline std::size_t append_num(char* buf, std::size_t pos, std::size_t cap, long v) {
    char tmp[24];
    int n = 0;
    if(v < 0) {
        pos = append(buf, pos, cap, "-");
        v = -v;
    }
    do {
        tmp[n++] = static_cast<char>('0' + v % 10);
        v /= 10;
    } while(v && n < 23);
    while(n && pos + 1 < cap)
        buf[pos++] = tmp[--n];
    return pos;
}

inline void handler(int sig) {
    char line[512];
    std::size_t p = 0;
    p = append(line, p, sizeof line, g_prefix);
    p = append(line, p, sizeof line, " signal=");
    p = append_num(line, p, sizeof line, sig);
    p = append(line, p, sizeof line, " (");
    p = append(line, p, sizeof line, signame(sig));
    p = append(line, p, sizeof line, ") phase=");
    p = append(line, p, sizeof line, g_phase);
    p = append(line, p, sizeof line, "\n");
    const int fd = ::open(g_path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if(fd >= 0) {
        ssize_t r = ::write(fd, line, p);
        (void)r;
        ::fsync(fd);
        ::close(fd);
    }
    ssize_t r = ::write(STDERR_FILENO, line, p);
    (void)r;
    // SA_RESETHAND restored the default action: re-raise for the real exit/core.
    ::raise(sig);
}
} // namespace fatal_detail

// Not thread-safe against a concurrent crash; only diagnostic.
inline void note_fatal_phase(const std::string& phase) {
    std::strncpy(fatal_detail::g_phase, phase.c_str(), sizeof(fatal_detail::g_phase) - 1);
    fatal_detail::g_phase[sizeof(fatal_detail::g_phase) - 1] = '\0';
}

inline bool install_fatal_signal_record(const std::string& path, const std::string& host, long pid) {
    if(path.size() >= sizeof(fatal_detail::g_path))
        return false;
    std::memcpy(fatal_detail::g_path, path.c_str(), path.size() + 1);
    const std::string prefix = "COPPER_FATAL_SIGNAL host=" + host + " pid=" + std::to_string(pid);
    std::strncpy(fatal_detail::g_prefix, prefix.c_str(), sizeof(fatal_detail::g_prefix) - 1);
    struct sigaction sa;
    std::memset(&sa, 0, sizeof sa);
    sa.sa_handler = fatal_detail::handler;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_RESETHAND | SA_NODEFER;
    bool ok = true;
    for(int sig : {SIGSEGV, SIGBUS, SIGABRT, SIGFPE, SIGILL})
        ok = (::sigaction(sig, &sa, nullptr) == 0) && ok;
    fatal_detail::g_installed = ok;
    return ok;
}

} // namespace CopperStartup
