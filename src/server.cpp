#include "linux_fd.hpp"
#include "protocol.hpp"
#include "send_queue.hpp"

#include <array>
#include <iostream>
#include <netinet/in.h>
#include <optional>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unordered_map>
#include <unordered_set>

namespace {

using namespace room;
using Id = std::uint32_t;

constexpr std::size_t client_limit = 128;
constexpr std::size_t send_limit = 64 * 1024;
constexpr std::uint32_t read_events = EPOLLIN | EPOLLRDHUP;
constexpr Id listener_id = 0;

struct Client {
    explicit Client(Fd socket) : fd(std::move(socket)) {}

    Fd fd;
    std::optional<Id> room;
    FrameDecoder input;
    SendQueue output{send_limit};
    bool closing = false;
};

class Server {
public:
    explicit Server(std::uint16_t port)
        : listener_(checked_fd(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0),
                               "socket")),
          epoll_(checked_fd(::epoll_create1(EPOLL_CLOEXEC), "epoll_create1")) {
        const int reuse = 1;
        if (::setsockopt(listener_.get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) < 0) {
            throw_errno("setsockopt(SO_REUSEADDR)");
        }
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(port);
        if (::bind(listener_.get(), reinterpret_cast<sockaddr*>(&address), sizeof(address)) < 0) {
            throw_errno("bind");
        }
        if (::listen(listener_.get(), SOMAXCONN) < 0) {
            throw_errno("listen");
        }
        if (!watch(EPOLL_CTL_ADD, listener_.get(), listener_id, EPOLLIN)) {
            throw_errno("epoll_ctl(ADD listener)");
        }
        socklen_t length = sizeof(address);
        if (::getsockname(listener_.get(), reinterpret_cast<sockaddr*>(&address), &length) < 0) {
            throw_errno("getsockname");
        }
        std::cout << "Listening on 127.0.0.1:" << ntohs(address.sin_port) << std::endl;
    }

    void run() {
        std::array<epoll_event, 64> events{};
        for (;;) {
            const int count = ::epoll_wait(epoll_.get(), events.data(), events.size(), -1);
            if (count < 0 && errno == EINTR) {
                continue;
            }
            if (count < 0) {
                throw_errno("epoll_wait");
            }
            for (int index = 0; index < count; ++index) {
                const Id id = events[index].data.u32;
                if (id == listener_id) {
                    accept_clients();
                } else {
                    dispatch(id, events[index].events);
                }
                disconnect_marked();
            }
        }
    }

private:
    bool watch(int operation, int fd, Id id, std::uint32_t mask) const {
        epoll_event event{};
        event.events = mask;
        event.data.u32 = id;
        return ::epoll_ctl(epoll_.get(), operation, fd, &event) == 0;
    }

    void accept_clients() {
        for (int attempt = 0; attempt < 32; ++attempt) {
            Fd socket(::accept4(listener_.get(), nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
            if (socket.get() < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK) {
                    return;
                }
                if (errno == EINTR || errno == ECONNABORTED) {
                    continue;
                }
                throw_errno("accept4");
            }
            if (clients_.size() >= client_limit || next_id_ > UINT32_MAX) {
                continue;
            }
            const auto id = static_cast<Id>(next_id_++);
            if (watch(EPOLL_CTL_ADD, socket.get(), id, read_events)) {
                clients_.try_emplace(id, std::move(socket));
            } else {
                std::cerr << "Could not register client " << id << " with epoll\n";
            }
        }
    }

    void dispatch(Id id, std::uint32_t events) {
        const auto it = clients_.find(id);
        if (it == clients_.end()) {
            return;
        }
        auto& client = it->second;
        if (events & EPOLLERR) {
            mark_closing(id, client);
            return;
        }
        if (events & (read_events | EPOLLHUP)) {
            receive(id, client);
        }
        if (client.closing || !(events & EPOLLOUT)) {
            return;
        }
        const auto result = client.output.flush(client.fd.get());
        if (result == SendQueue::Result::failed ||
            (result == SendQueue::Result::drained &&
             !watch(EPOLL_CTL_MOD, client.fd.get(), id, read_events))) {
            mark_closing(id, client);
        }
    }

    void receive(Id id, Client& client) {
        std::array<std::uint8_t, 4096> incoming{};
        // A socket that is still readable will be returned again by level-triggered epoll.
        for (int attempt = 0; attempt < 8 && !client.closing; ++attempt) {
            const auto count = ::recv(client.fd.get(), incoming.data(), incoming.size(), 0);
            if (count > 0) {
                client.input.append(incoming.data(), static_cast<std::size_t>(count));
                handle_frames(id, client);
                continue;
            }
            if (count < 0 && errno == EINTR) {
                continue;
            }
            if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                return;
            }
            mark_closing(id, client);
        }
    }

    void handle_frames(Id id, Client& client) {
        while (!client.closing) {
            FrameView frame;
            switch (client.input.next(frame)) {
            case FrameDecoder::Result::incomplete:
                return;
            case FrameDecoder::Result::invalid_length:
                mark_closing(id, client);
                return;
            case FrameDecoder::Result::frame:
                handle_command(id, client, frame);
                break;
            }
        }
    }

    void handle_command(Id id, Client& client, const FrameView& frame) {
        if (frame.type == Type::join && frame.size == 4) {
            const Id room_id = read_u32(frame.payload);
            if (room_id == 0) {
                send_error(id, client, Error::bad_command);
            } else if (client.room) {
                send_error(id, client, Error::already_in_room);
            } else {
                rooms_[room_id].insert(id);
                client.room = room_id;
                enqueue(id, client, encode(Type::joined, {room_id, id}));
            }
        } else if (frame.type == Type::move && frame.size == 8) {
            if (!client.room) {
                send_error(id, client, Error::not_in_room);
                return;
            }
            const auto x = read_u32(frame.payload);
            const auto y = read_u32(frame.payload + 4);
            broadcast(*client.room, id, encode(Type::position, {id, x, y}));
        } else if (frame.type == Type::leave && frame.size == 0) {
            if (!client.room) {
                send_error(id, client, Error::not_in_room);
                return;
            }
            leave_room(id, client);
            enqueue(id, client, encode(Type::left));
        } else {
            send_error(id, client, Error::bad_command);
        }
    }

    void send_error(Id id, Client& client, Error error) {
        enqueue(id, client, encode(Type::error, {static_cast<std::uint32_t>(error)}));
    }

    void enqueue(Id id, Client& client, const Bytes& bytes) {
        if (client.closing) {
            return;
        }
        const bool was_empty = client.output.empty();
        if (!client.output.enqueue(bytes) ||
            (was_empty && !watch(EPOLL_CTL_MOD, client.fd.get(), id, read_events | EPOLLOUT))) {
            mark_closing(id, client);
        }
    }

    void broadcast(Id room_id, Id sender, const Bytes& bytes) {
        for (const Id id : rooms_.at(room_id)) {
            if (id != sender) {
                enqueue(id, clients_.at(id), bytes);
            }
        }
    }

    void leave_room(Id id, Client& client) {
        if (!client.room) {
            return;
        }
        const Id room_id = *client.room;
        auto members = rooms_.find(room_id);
        members->second.erase(id);
        client.room.reset();
        if (members->second.empty()) {
            rooms_.erase(members);
        } else {
            broadcast(room_id, id, encode(Type::member_left, {id}));
        }
    }

    // Defer removal until broadcasts finish iterating over their room membership.
    void mark_closing(Id id, Client& client) {
        if (!client.closing) {
            client.closing = true;
            closing_.push_back(id);
        }
    }

    void disconnect_marked() {
        for (std::size_t index = 0; index < closing_.size(); ++index) {
            const Id id = closing_[index];
            auto client = clients_.find(id);
            leave_room(id, client->second);
            ::epoll_ctl(epoll_.get(), EPOLL_CTL_DEL, client->second.fd.get(), nullptr);
            clients_.erase(client);
        }
        closing_.clear();
    }

    Fd listener_;
    Fd epoll_;
    std::uint64_t next_id_ = 1;
    std::unordered_map<Id, Client> clients_;
    std::unordered_map<Id, std::unordered_set<Id>> rooms_;
    std::vector<Id> closing_;
};

} // namespace

int main(int argc, char** argv) {
    std::uint16_t port = 9000;
    if (argc > 2 || (argc == 2 && !room::parse_decimal(argv[1], port))) {
        std::cerr << "Usage: room_server [port (0-65535)]\n";
        return 1;
    }
    try {
        Server server(port);
        server.run();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
