#include "linux_fd.hpp"
#include "protocol.hpp"

#include <array>
#include <iostream>
#include <netinet/in.h>
#include <poll.h>
#include <sstream>
#include <stdexcept>
#include <string>
#include <sys/socket.h>

namespace {

using namespace room;
constexpr auto commands = "join <room> | move <x> <y> | leave | quit";

Fd connect_to_server(std::uint16_t port) {
    auto socket = checked_fd(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), "socket");
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    address.sin_port = htons(port);
    if (::connect(socket.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0) {
        throw_errno("connect");
    }
    return socket;
}

void send_frame(int fd, const Bytes& frame) {
    std::size_t offset = 0;
    while (offset < frame.size()) {
        const auto count = ::send(fd, frame.data() + offset, frame.size() - offset, MSG_NOSIGNAL);
        if (count > 0) {
            offset += static_cast<std::size_t>(count);
        } else if (count < 0 && errno != EINTR) {
            throw_errno("send");
        } else if (count == 0) {
            throw std::runtime_error("Socket closed during send");
        }
    }
}

bool command(int fd, const std::string& line) {
    std::istringstream input(line);
    std::string name, first, second, extra;
    if (!(input >> name)) {
        return true;
    }
    input >> first >> second >> extra;

    std::uint32_t room_id;
    std::int32_t x, y;
    if (name == "join" && second.empty() && parse_decimal(first, room_id) && room_id != 0) {
        send_frame(fd, encode(Type::join, {room_id}));
    } else if (name == "move" && extra.empty() && parse_decimal(first, x) && parse_decimal(second, y)) {
        send_frame(fd, encode(Type::move, {static_cast<std::uint32_t>(x), static_cast<std::uint32_t>(y)}));
    } else if (name == "leave" && first.empty()) {
        send_frame(fd, encode(Type::leave));
    } else if (name == "quit" && first.empty()) {
        return false;
    } else {
        std::cout << "Commands: " << commands << '\n';
    }
    return true;
}

const char* error_message(std::uint32_t code) {
    switch (static_cast<Error>(code)) {
    case Error::bad_command: return "invalid command";
    case Error::already_in_room: return "leave the current room first";
    case Error::not_in_room: return "join a room first";
    }
    return "unknown error";
}

void show_frame(const FrameView& frame) {
    if (frame.type == Type::joined && frame.size == 8) {
        std::cout << "Joined room " << read_u32(frame.payload)
                  << " as client " << read_u32(frame.payload + 4) << '\n';
    } else if (frame.type == Type::position && frame.size == 12) {
        std::cout << "Client " << read_u32(frame.payload) << " moved to ("
                  << read_i32(frame.payload + 4) << ", " << read_i32(frame.payload + 8) << ")\n";
    } else if (frame.type == Type::left && frame.size == 0) {
        std::cout << "Left room\n";
    } else if (frame.type == Type::member_left && frame.size == 4) {
        std::cout << "Client " << read_u32(frame.payload) << " left the room\n";
    } else if (frame.type == Type::error && frame.size == 4) {
        std::cout << "Error: " << error_message(read_u32(frame.payload)) << '\n';
    } else {
        throw std::runtime_error("Unexpected server frame");
    }
}

bool read_socket(int fd, FrameDecoder& decoder) {
    std::array<std::uint8_t, 4096> bytes{};
    const auto count = ::recv(fd, bytes.data(), bytes.size(), 0);
    if (count == 0) {
        std::cout << "Server closed the connection\n";
        return false;
    }
    if (count < 0) {
        if (errno == EINTR) {
            return true;
        }
        throw_errno("recv");
    }
    decoder.append(bytes.data(), static_cast<std::size_t>(count));
    FrameView frame;
    auto result = decoder.next(frame);
    while (result == FrameDecoder::Result::frame) {
        show_frame(frame);
        result = decoder.next(frame);
    }
    if (result == FrameDecoder::Result::invalid_length) {
        throw std::runtime_error("Invalid server frame length");
    }
    return true;
}

class CommandInput {
public:
    bool read(int socket) {
        std::array<char, 256> bytes{};
        const auto count = ::read(STDIN_FILENO, bytes.data(), bytes.size());
        if (count < 0) {
            if (errno == EINTR) {
                return true;
            }
            throw_errno("read stdin");
        }
        if (count == 0) {
            return false;
        }
        for (std::ptrdiff_t index = 0; index < count; ++index) {
            const auto ch = bytes[index];
            if (ch == '\n') {
                if (too_long_) {
                    std::cout << "Command is too long\n";
                } else if (!command(socket, line_)) {
                    return false;
                }
                line_.clear();
                too_long_ = false;
            } else if (line_.size() < bytes.size()) {
                line_.push_back(ch);
            } else {
                too_long_ = true;
            }
        }
        return true;
    }

private:
    std::string line_;
    bool too_long_ = false;
};

void run(int fd) {
    std::cout << std::unitbuf << "Commands: " << commands << '\n';
    std::array<pollfd, 2> watched{{{fd, POLLIN, 0}, {STDIN_FILENO, POLLIN, 0}}};
    FrameDecoder decoder;
    CommandInput input;
    for (;;) {
        const auto ready = ::poll(watched.data(), watched.size(), -1);
        if (ready < 0 && errno == EINTR) {
            continue;
        }
        if (ready < 0) {
            throw_errno("poll");
        }
        if (watched[0].revents != 0 && !read_socket(fd, decoder)) {
            return;
        }
        if (watched[1].revents != 0 && !input.read(fd)) {
            return;
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    std::uint16_t port = 9000;
    if (argc > 2 || (argc == 2 && (!room::parse_decimal(argv[1], port) || port == 0))) {
        std::cerr << "Usage: room_client [port (1-65535)]\n";
        return 1;
    }
    try {
        const auto socket = connect_to_server(port);
        run(socket.get());
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
