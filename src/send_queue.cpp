#include "send_queue.hpp"

#include <cerrno>
#include <sys/socket.h>

namespace room {

bool SendQueue::enqueue(const Bytes& bytes) {
    if (bytes.size() > limit_ - pending_bytes_) {
        return false;
    }
    if (!bytes.empty()) {
        frames_.push_back(bytes);
        pending_bytes_ += bytes.size();
    }
    return true;
}

SendQueue::Result SendQueue::flush(int fd) {
    while (!frames_.empty()) {
        const auto& frame = frames_.front();
        const auto written = ::send(fd, frame.data() + front_offset_, frame.size() - front_offset_,
                                    MSG_NOSIGNAL);
        if (written > 0) {
            front_offset_ += static_cast<std::size_t>(written);
            pending_bytes_ -= static_cast<std::size_t>(written);
            if (front_offset_ == frame.size()) {
                frames_.pop_front();
                front_offset_ = 0;
            }
            continue;
        }
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return Result::blocked;
        }
        return Result::failed;
    }
    return Result::drained;
}

} // namespace room
