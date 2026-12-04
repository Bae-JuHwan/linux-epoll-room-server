#pragma once

#include <charconv>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <string_view>
#include <vector>

namespace room {

constexpr std::size_t header_size = 2;
constexpr std::size_t max_body_size = 64;
using Bytes = std::vector<std::uint8_t>;

enum class Type : std::uint8_t {
    join = 1, move = 2, leave = 3,
    joined = 0x81, position = 0x82, left = 0x83, member_left = 0x84, error = 0xff
};

enum class Error : std::uint32_t { bad_command = 1, already_in_room = 2, not_in_room = 3 };

inline Bytes encode(Type type, std::initializer_list<std::uint32_t> fields = {}) {
    const auto length = 1 + fields.size() * 4;
    Bytes bytes{static_cast<std::uint8_t>(length >> 8), static_cast<std::uint8_t>(length),
                static_cast<std::uint8_t>(type)};
    for (const auto value : fields) {
        for (const int shift : {24, 16, 8, 0}) {
            bytes.push_back(static_cast<std::uint8_t>(value >> shift));
        }
    }
    return bytes;
}

inline std::uint32_t read_u32(const std::uint8_t* bytes) {
    std::uint32_t value = 0;
    for (int index = 0; index < 4; ++index) {
        value = (value << 8) | bytes[index];
    }
    return value;
}

inline std::int32_t read_i32(const std::uint8_t* bytes) {
    const auto value = static_cast<std::int64_t>(read_u32(bytes));
    return static_cast<std::int32_t>(value <= INT32_MAX ? value : value - 0x100000000LL);
}

template <class Integer>
bool parse_decimal(std::string_view input, Integer& value) {
    if (input.empty()) {
        return false;
    }
    const auto end = input.data() + input.size();
    const auto result = std::from_chars(input.data(), end, value);
    return result.ec == std::errc{} && result.ptr == end;
}

struct FrameView {
    Type type{};
    const std::uint8_t* payload = nullptr;
    std::size_t size = 0;
};

class FrameDecoder {
public:
    enum class Result { frame, incomplete, invalid_length };

    void append(const std::uint8_t* data, std::size_t size) {
        if (consumed_ != 0) {
            bytes_.erase(bytes_.begin(), bytes_.begin() + consumed_);
            consumed_ = 0;
        }
        bytes_.insert(bytes_.end(), data, data + size);
    }

    // A view remains valid until the next append or destruction of the decoder.
    Result next(FrameView& frame) {
        const auto available = bytes_.size() - consumed_;
        if (available < header_size) {
            return Result::incomplete;
        }
        const auto* start = bytes_.data() + consumed_;
        const auto length = (std::size_t{start[0]} << 8) | start[1];
        if (length == 0 || length > max_body_size) {
            return Result::invalid_length;
        }
        if (available < header_size + length) {
            return Result::incomplete;
        }
        frame = {static_cast<Type>(start[2]), start + 3, length - 1};
        consumed_ += header_size + length;
        return Result::frame;
    }

private:
    Bytes bytes_;
    std::size_t consumed_ = 0;
};

} // namespace room
