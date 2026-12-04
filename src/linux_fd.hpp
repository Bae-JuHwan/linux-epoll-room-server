#pragma once

#include <cerrno>
#include <system_error>
#include <utility>
#include <unistd.h>

namespace room {

class Fd {
public:
    explicit Fd(int fd) : fd_(fd) {}
    ~Fd() {
        if (fd_ >= 0) {
            ::close(fd_);
        }
    }

    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    Fd(Fd&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}

    int get() const { return fd_; }

private:
    int fd_;
};

[[noreturn]] inline void throw_errno(const char* operation) {
    throw std::system_error(errno, std::generic_category(), operation);
}

inline Fd checked_fd(int fd, const char* operation) {
    if (fd < 0) {
        throw_errno(operation);
    }
    return Fd(fd);
}

} // namespace room
