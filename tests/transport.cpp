#include "linux_fd.hpp"
#include "protocol.hpp"
#include "send_queue.hpp"

#include <array>
#include <iostream>
#include <stdexcept>
#include <sys/epoll.h>
#include <sys/socket.h>

namespace {

using namespace room;

void require(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

void decoder_test() {
    const auto join = encode(Type::join, {0x12345678});
    const auto move = encode(Type::move, {0x80000000, 0x7fffffff});
    const auto leave = encode(Type::leave);
    const auto result = FrameDecoder::Result::frame;
    const auto incomplete = FrameDecoder::Result::incomplete;

    require(join == Bytes({0, 5, 1, 0x12, 0x34, 0x56, 0x78}), "incorrect wire encoding");
    FrameDecoder decoder;
    FrameView view;
    decoder.append(join.data(), 1);
    require(decoder.next(view) == incomplete, "partial header was accepted");
    decoder.append(join.data() + 1, 3);
    require(decoder.next(view) == incomplete, "partial body was accepted");

    Bytes coalesced(join.begin() + 4, join.end());
    coalesced.insert(coalesced.end(), move.begin(), move.end());
    coalesced.push_back(leave.front());
    decoder.append(coalesced.data(), coalesced.size());
    require(decoder.next(view) == result && view.type == Type::join && view.size == 4 &&
                read_u32(view.payload) == 0x12345678, "fragmented join did not reassemble");
    require(decoder.next(view) == result && view.type == Type::move && view.size == 8 &&
                read_i32(view.payload) == INT32_MIN && read_i32(view.payload + 4) == INT32_MAX,
            "coalesced move or signed coordinates were corrupted");
    require(decoder.next(view) == incomplete, "partial trailing header was accepted");
    decoder.append(leave.data() + 1, leave.size() - 1);
    require(decoder.next(view) == result && view.type == Type::leave && view.size == 0,
            "partial trailing header was lost during buffer compaction");
    require(decoder.next(view) == incomplete, "decoder repeated a consumed frame");

    for (const std::uint8_t length : {0, 65}) {
        FrameDecoder invalid;
        const Bytes bytes{0, length};
        invalid.append(bytes.data(), bytes.size());
        require(invalid.next(view) == FrameDecoder::Result::invalid_length, "invalid length was accepted");
    }
    std::cout << "PASS split header and body, coalesced frames, signed coordinates, and invalid lengths\n";
}

void partial_send_test() {
    int sockets[2];
    require(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sockets) == 0,
            "socketpair failed");
    const Fd writer(sockets[0]);
    const Fd reader(sockets[1]);
    const int buffer = 1024;
    require(::setsockopt(writer.get(), SOL_SOCKET, SO_SNDBUF, &buffer, sizeof(buffer)) == 0,
            "unable to shrink send buffer");

    Bytes first(128 * 1024);
    for (std::size_t index = 0; index < first.size(); ++index) {
        first[index] = static_cast<std::uint8_t>(index % 251);
    }
    const Bytes second{255, 17, 42};
    Bytes expected = first;
    expected.insert(expected.end(), second.begin(), second.end());

    SendQueue queue(expected.size());
    require(queue.enqueue(first) && queue.enqueue(second), "frames could not be queued");
    require(!queue.enqueue(second), "queue accepted data above its limit");
    require(queue.flush(writer.get()) == SendQueue::Result::blocked, "expected EAGAIN on first flush");
    require(queue.pending_bytes() > second.size() && queue.pending_bytes() < expected.size(),
            "flush did not stop in the middle of the first buffer");

    const auto epoll = checked_fd(::epoll_create1(EPOLL_CLOEXEC), "epoll_create1");
    epoll_event interest{};
    interest.events = EPOLLOUT;
    require(::epoll_ctl(epoll.get(), EPOLL_CTL_ADD, writer.get(), &interest) == 0, "epoll add failed");
    epoll_event ready{};
    require(::epoll_wait(epoll.get(), &ready, 1, 0) == 0, "full socket was reported writable");

    Bytes received;
    std::array<std::uint8_t, 4096> bytes{};
    for (;;) {
        for (;;) {
            const auto count = ::recv(reader.get(), bytes.data(), bytes.size(), 0);
            if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                break;
            }
            require(count > 0, "unexpected read failure");
            received.insert(received.end(), bytes.data(), bytes.data() + count);
        }
        if (queue.empty()) {
            break;
        }
        require(::epoll_wait(epoll.get(), &ready, 1, 1000) == 1 && (ready.events & EPOLLOUT),
                "socket did not become writable after peer drained it");
        const auto before = queue.pending_bytes();
        require(queue.flush(writer.get()) != SendQueue::Result::failed && queue.pending_bytes() < before,
                "send queue failed to resume partial write");
    }
    require(received == expected && queue.pending_bytes() == 0, "resumed send lost, repeated, or reordered bytes");
    std::cout << "PASS partial send, EAGAIN, EPOLLOUT resume, byte order, and queue limit\n";
}

} // namespace

int main() {
    try {
        decoder_test();
        partial_send_test();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
