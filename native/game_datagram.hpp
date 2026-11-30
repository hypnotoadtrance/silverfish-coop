#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <new>
#include <span>
#include <utility>
#include <vector>

namespace silverfish::game_datagram
{
    constexpr std::size_t header_size = 8;
    constexpr std::size_t fragment_size = 1024;
    constexpr std::size_t max_packet_size = 65507;
    constexpr std::size_t max_assemblies = 32;
    constexpr std::uint16_t compression_flag = 0x8000;
    constexpr double assembly_lifetime = 1.0;
    static_assert((max_packet_size + fragment_size - 1) / fragment_size <= 64);

    inline void write_header(std::uint8_t* frame, std::uint32_t packet,
                             std::uint16_t size, std::uint16_t index) noexcept
    {
        frame[0] = static_cast<std::uint8_t>(packet >> 24);
        frame[1] = static_cast<std::uint8_t>(packet >> 16);
        frame[2] = static_cast<std::uint8_t>(packet >> 8);
        frame[3] = static_cast<std::uint8_t>(packet);
        frame[4] = static_cast<std::uint8_t>(size >> 8);
        frame[5] = static_cast<std::uint8_t>(size);
        frame[6] = static_cast<std::uint8_t>(index >> 8);
        frame[7] = static_cast<std::uint8_t>(index);
    }

    enum class Result : std::uint32_t { rejected, pending, complete, compressed };
    struct Receipt
    {
        Result result{};
        std::uint32_t size{};
        std::uint32_t wire_bytes{};
        std::uint32_t expired{};
        std::uint32_t pending{};
    };

    class Reassembler
    {
        struct Assembly
        {
            std::uint32_t id;
            std::size_t size;
            double created_at;
            bool compressed;
            std::unique_ptr<std::uint8_t[]> bytes;
            std::uint64_t seen{};
            std::size_t received{};
        };
        std::vector<Assembly> assemblies;

        static std::uint16_t read_word(std::span<const std::uint8_t> bytes, std::size_t offset) noexcept
        {
            return static_cast<std::uint16_t>(bytes[offset] << 8 | bytes[offset + 1]);
        }

    public:
        Reassembler() { assemblies.reserve(max_assemblies); }

        Receipt receive(std::span<const std::uint8_t> frame, double now, std::span<std::uint8_t> output) noexcept
        {
            Receipt receipt{};
            receipt.pending = static_cast<std::uint32_t>(assemblies.size());
            if (frame.size() <= header_size || output.size() < max_packet_size) return receipt;

            const auto id = (static_cast<std::uint32_t>(read_word(frame, 0)) << 16) | read_word(frame, 2);
            const std::size_t size = read_word(frame, 4);
            const auto index_word = read_word(frame, 6);
            const bool compressed = (index_word & compression_flag) != 0;
            const std::size_t index = index_word & ~compression_flag;
            const auto chunk = frame.subspan(header_size);
            const auto offset = index * fragment_size;
            if (!size || size > max_packet_size || offset >= size ||
                chunk.size() != std::min(fragment_size, size - offset)) return receipt;

            receipt.wire_bytes = static_cast<std::uint32_t>(chunk.size());
            const auto live = std::find_if(assemblies.begin(), assemblies.end(), [&](const Assembly& part) {
                return now - part.created_at <= assembly_lifetime;
            });
            receipt.expired = static_cast<std::uint32_t>(live - assemblies.begin());
            assemblies.erase(assemblies.begin(), live);
            receipt.pending -= receipt.expired;
            const auto complete = compressed ? Result::compressed : Result::complete;
            if (size <= fragment_size)
            {
                std::memcpy(output.data(), chunk.data(), size);
                receipt.result = complete;
                receipt.size = static_cast<std::uint32_t>(size);
                return receipt;
            }

            auto found = std::find_if(assemblies.begin(), assemblies.end(), [&](const Assembly& part) {
                return part.id == id;
            });
            if (found == assemblies.end())
            {
                if (assemblies.size() == max_assemblies) return receipt;
                std::unique_ptr<std::uint8_t[]> bytes{new (std::nothrow) std::uint8_t[size]};
                if (!bytes) return receipt;
                assemblies.push_back({id, size, now, compressed, std::move(bytes)});
                found = assemblies.end() - 1;
                ++receipt.pending;
            }
            if (found->size != size || found->compressed != compressed) return receipt;

            const auto bit = std::uint64_t{1} << index;
            if (!(found->seen & bit))
            {
                std::memcpy(found->bytes.get() + offset, chunk.data(), chunk.size());
                found->seen |= bit;
                found->received += chunk.size();
            }
            if (found->received != size)
            {
                receipt.result = Result::pending;
                return receipt;
            }

            std::memcpy(output.data(), found->bytes.get(), size);
            assemblies.erase(found);
            --receipt.pending;
            receipt.result = complete;
            receipt.size = static_cast<std::uint32_t>(size);
            return receipt;
        }
    };
}
