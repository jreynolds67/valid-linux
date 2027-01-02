#include "valid/single_instance.hpp"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#elif defined(__linux__)
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstring>
#endif

namespace valid {

#ifdef _WIN32

// Only whether the mutex exists matters; nobody waits on it. "Global\" makes
// it one name for the whole PC: a copy started at boot by Task Scheduler is
// in another session than one started from the desktop. Access denied means
// it exists and belongs to another user.
SingleInstance::SingleInstance(const char* name) {
    handle_ = CreateMutexA(nullptr, FALSE, name);
    const DWORD err = GetLastError();
    taken_ = handle_ ? err == ERROR_ALREADY_EXISTS : err == ERROR_ACCESS_DENIED;
    if (taken_ && handle_) { CloseHandle(handle_); handle_ = nullptr; }
}

SingleInstance::~SingleInstance() {
    if (handle_) CloseHandle(handle_);
}

#elif defined(__linux__)

// A Unix socket bound to a name in the abstract namespace (first byte 0): the
// kernel keeps the name, not the disk, so no user's file rights come into it
// and it is gone with the process. Nobody connects to it. Only a name in use
// refuses; any other failure says nothing about another copy, and VALID starts.
SingleInstance::SingleInstance(const char* name) {
    // CLOEXEC: an ffmpeg left behind by a crash must not keep the name.
    fd_ = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd_ < 0) return;
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    const std::size_t n = std::min(std::strlen(name), sizeof a.sun_path - 1);
    std::memcpy(a.sun_path + 1, name, n);
    if (bind(fd_, reinterpret_cast<const sockaddr*>(&a), static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + n)) == 0) return;
    taken_ = errno == EADDRINUSE;
    close(fd_);
    fd_ = -1;
}

SingleInstance::~SingleInstance() {
    if (fd_ >= 0) close(fd_);
}

#else

SingleInstance::SingleInstance(const char*) {}
SingleInstance::~SingleInstance() = default;

#endif

}  // namespace valid
