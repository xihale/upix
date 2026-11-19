#include "protocol.hpp"
#include "coordinator.hpp"
#include "utils/network.hpp"
#include "utils/logger.hpp"

#include <bit>
#include <concepts>
#include <cstring>
#include <span>

namespace upix {
namespace {

template <typename T>
concept LittleEndianInt = std::integral<T> && !std::same_as<T, bool>;

class SpanReader {
public:
    explicit constexpr SpanReader(std::span<const uint8_t> buf) noexcept
        : buf_(buf) {}

    [[nodiscard]] constexpr auto read_bytes(size_t n) noexcept
        -> std::optional<std::span<const uint8_t>> {
        if (buf_.size() < n) {
            return std::nullopt;
        }
        auto chunk = buf_.first(n);
        buf_ = buf_.subspan(n);
        return chunk;
    }

    template <LittleEndianInt T>
    [[nodiscard]] auto read_le() noexcept -> std::optional<T> {
        auto bytes = read_bytes(sizeof(T));
        if (!bytes) {
            return std::nullopt;
        }
        T val{};
        std::memcpy(&val, bytes->data(), sizeof(T));
        if constexpr (sizeof(T) > 1 && std::endian::native == std::endian::big) {
            val = std::byteswap(val);
        }
        return val;
    }

private:
    std::span<const uint8_t> buf_;
};

class SpanWriter {
public:
    explicit constexpr SpanWriter(std::span<uint8_t> buf) noexcept
        : buf_(buf) {}

    [[nodiscard]] auto write_bytes(std::span<const uint8_t> src) noexcept -> bool {
        if (buf_.size() < src.size()) {
            return false;
        }
        if (!src.empty()) {
            std::memcpy(buf_.data(), src.data(), src.size());
            buf_ = buf_.subspan(src.size());
        }
        return true;
    }

    [[nodiscard]] auto write_zeros(size_t n) noexcept -> bool {
        if (buf_.size() < n) {
            return false;
        }
        if (n > 0) {
            std::memset(buf_.data(), 0, n);
            buf_ = buf_.subspan(n);
        }
        return true;
    }

    template <LittleEndianInt T>
    [[nodiscard]] auto write_le(T val) noexcept -> bool {
        if (buf_.size() < sizeof(T)) {
            return false;
        }
        if constexpr (sizeof(T) > 1 && std::endian::native == std::endian::big) {
            val = std::byteswap(val);
        }
        std::memcpy(buf_.data(), &val, sizeof(T));
        buf_ = buf_.subspan(sizeof(T));
        return true;
    }

private:
    std::span<uint8_t> buf_;
};

} // namespace

auto Protocol::serialize(const MessageHeader& header, const void* payload)
    -> std::vector<uint8_t> {

    const size_t total_size = HEADER_SIZE + header.payload_length;
    std::vector<uint8_t> buffer(total_size);

    SpanWriter writer{buffer};
    (void)writer.write_le<uint32_t>(header.magic);
    (void)writer.write_le<uint16_t>(static_cast<uint16_t>(header.type));
    (void)writer.write_le<uint32_t>(header.payload_length);
    const auto checksum_slot = std::span<uint8_t>(buffer).subspan(10, 4);
    (void)writer.write_zeros(4);

    if (header.payload_length > 0 && payload) {
        (void)writer.write_bytes(
            {static_cast<const uint8_t*>(payload), header.payload_length});
    }

    // crc32 over the ENTIRE frame [0, total_size). The checksum slot [10..13]
    // is still zero here, so the checksum covers every header field and
    // payload byte while excluding its own bytes.
    const uint32_t checksum = compute_checksum(buffer.data(), total_size);
    (void)SpanWriter{checksum_slot}.write_le<uint32_t>(checksum);

    return buffer;
}

auto Protocol::parse_header(std::span<const uint8_t> data)
    -> std::optional<MessageHeader> {

    if (data.size() < HEADER_SIZE) {
        return std::nullopt;
    }

    SpanReader reader{data.first(HEADER_SIZE)};
    const auto magic = reader.read_le<uint32_t>();
    if (!magic || *magic != MAGIC) {
        return std::nullopt;
    }

    const auto type = reader.read_le<uint16_t>();
    const auto payload_length = reader.read_le<uint32_t>();
    const auto checksum = reader.read_le<uint32_t>();
    if (!type || !payload_length || !checksum) {
        return std::nullopt;
    }

    return MessageHeader{
        .magic = *magic,
        .type = static_cast<MessageType>(*type),
        .payload_length = *payload_length,
        .checksum = *checksum,
    };
}

auto Protocol::verify_frame(const uint8_t* header, const void* payload,
                            size_t payload_size) -> bool {
    if (!header) {
        return false;
    }
    SpanReader hdr_reader{std::span<const uint8_t>(header, HEADER_SIZE)};
    const auto prefix = hdr_reader.read_bytes(10);
    const auto expected = hdr_reader.read_le<uint32_t>();
    if (!prefix || !expected) {
        return false;
    }

    // Mirror serialize() exactly: rebuild the frame with the slot zeroed and
    // compare. Serve payloads are bounded (~8 KB), so the copy is free.
    std::vector<uint8_t> buffer(HEADER_SIZE + payload_size, 0);
    SpanWriter writer{buffer};
    (void)writer.write_bytes(*prefix);
    (void)writer.write_zeros(4);
    if (payload_size > 0 && payload) {
        (void)writer.write_bytes(
            {static_cast<const uint8_t*>(payload), payload_size});
    }
    return compute_checksum(buffer.data(), buffer.size()) == *expected;
}

auto Protocol::compute_checksum(const void* data, size_t size) -> uint32_t {
    return network_utils::crc32(data, size);
}

} // namespace upix
