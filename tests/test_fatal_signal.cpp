// A crashing daemon leaves a one-line fatal record naming the signal and the
// last startup phase, and still dies by that signal (exit status/core unchanged).
#include "startup/fatal_signal.h"

#include <csignal>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <sys/wait.h>
#include <unistd.h>

static int failures = 0;
#define CHECK(c)                                                              \
    do {                                                                      \
        if(!(c)) {                                                            \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); \
            ++failures;                                                       \
        }                                                                     \
    } while(0)

static void crash_with(int sig, const char* name) {
    char tmpl[] = "/tmp/copper-fatal-XXXXXX";
    const int fd = mkstemp(tmpl);
    CHECK(fd >= 0);
    close(fd);
    unlink(tmpl);
    const std::string path = tmpl;
    const pid_t child = fork();
    if(child == 0) {
        if(!CopperStartup::install_fatal_signal_record(path, "node-x", 4242))
            _exit(90);
        CopperStartup::note_fatal_phase("mercury_init");
        if(sig == SIGSEGV) {
            volatile int* p = nullptr;
            *p = 1; // real fault, not raise()
        }
        raise(sig);
        _exit(91);
    }
    int status = 0;
    CHECK(waitpid(child, &status, 0) == child);
    CHECK(WIFSIGNALED(status));
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == sig);
    std::ifstream in(path);
    std::stringstream ss;
    ss << in.rdbuf();
    const std::string text = ss.str();
    CHECK(text.find("COPPER_FATAL_SIGNAL host=node-x pid=4242 signal=" + std::to_string(sig)) != std::string::npos);
    CHECK(text.find(std::string("(") + name + ") phase=mercury_init") != std::string::npos);
    if(failures)
        std::fprintf(stderr, "record: %s\n", text.c_str());
    unlink(path.c_str());
}

int main() {
    crash_with(SIGSEGV, "SIGSEGV");
    crash_with(SIGABRT, "SIGABRT");
    crash_with(SIGBUS, "SIGBUS");
    if(failures)
        return 1;
    std::puts("fatal_signal: ok");
    return 0;
}
