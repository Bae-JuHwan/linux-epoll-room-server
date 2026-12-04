#pragma once

#include "protocol.hpp"

#include <deque>

namespace room {

class SendQueue {
public:
    enum class Result { drained, blocked, failed };

    explicit SendQueue(std::size_t limit) : limit_(limit) {}

    bool enqueue(const Bytes& bytes);
    Result flush(int fd);
    bool empty() const { return frames_.empty(); }
    std::size_t pending_bytes() const { return pending_bytes_; }

private:
    std::deque<Bytes> frames_;
    std::size_t front_offset_ = 0;
    std::size_t pending_bytes_ = 0;
    std::size_t limit_;
};

} // namespace room
