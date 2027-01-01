// One `valid run` at a time on Windows and Linux, no limit on a Mac (single_instance.hpp).
#include "valid/single_instance.hpp"

#include <cstdio>
#include <ctime>
#include <memory>
#include <string>

#ifdef __linux__
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#endif

static int failures = 0;
static void expect(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "ok  " : "FAIL", what);
    if (!ok) ++failures;
}

#ifdef __linux__
// The name is held by another process (as root: of another user), which is then
// killed while a program it started lives on.
static void other_process(const char* name) {
    int ready[2];
    if (pipe(ready) != 0) { expect(false, "pipe"); return; }
    const pid_t holder = fork();
    if (holder == 0) {
        if (getuid() == 0 && setuid(65534) != 0) _exit(1);
        const valid::SingleInstance held(name);
        const pid_t child = fork();
        if (child == 0) { execlp("sleep", "sleep", "30", static_cast<char*>(nullptr)); _exit(1); }
        usleep(300000);   // until the child is `sleep`
        if (held.taken() || write(ready[1], &child, sizeof child) != sizeof child) _exit(1);
        for (;;) pause();
    }
    close(ready[1]);
    pid_t child = 0;
    expect(read(ready[0], &child, sizeof child) == sizeof child, "another process holds the name");
    close(ready[0]);
    expect(valid::SingleInstance(name).taken(), "refused while another process holds it");
    kill(holder, SIGKILL);
    waitpid(holder, nullptr, 0);
    expect(child > 0 && kill(child, 0) == 0, "its child is still there");
    expect(!valid::SingleInstance(name).taken(), "free at once after it was killed");
    if (child > 0) kill(child, SIGKILL);
}
#endif

int main() {
#if defined(_WIN32) || defined(__linux__)
    constexpr bool kLimited = true;
#else
    constexpr bool kLimited = false;
#endif
    // Its own name, so the test also passes while the service is running.
    const std::string name = "Global\\VALID-test-" + std::to_string(std::time(nullptr));
    auto first = std::make_unique<valid::SingleInstance>(name.c_str());
    expect(!first->taken(), "the first one starts");
    {
        valid::SingleInstance second(name.c_str());
        expect(second.taken() == kLimited, "a second one is refused, except on a Mac");
    }
    expect(valid::SingleInstance(name.c_str()).taken() == kLimited, "a refused one does not free the name");
    first.reset();
    expect(!valid::SingleInstance(name.c_str()).taken(), "free again once the first has ended");
#ifdef __linux__
    other_process(name.c_str());
#endif
    return failures ? 1 : 0;
}
