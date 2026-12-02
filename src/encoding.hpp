#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <type_traits>

namespace lsmkv::encoding {

template <typename T>
void Append(std::string& output, T value) {
    static_assert(std::is_unsigned_v<T>);
    for (std::size_t byte = 0; byte < sizeof(T); ++byte) {
        output.push_back(static_cast<char>(value & 0xffu));
        value = static_cast<T>(value >> 8);
    }
}

template <typename T>
T Decode(std::string_view input, std::size_t offset) {
    static_assert(std::is_unsigned_v<T>);
    std::uint64_t value = 0;
    for (std::size_t byte = 0; byte < sizeof(T); ++byte) {
        value |= std::uint64_t{static_cast<unsigned char>(input[offset + byte])} << (byte * 8);
    }
    return static_cast<T>(value);
}

inline std::uint32_t Crc32c(std::string_view input) {
    static constexpr auto table = [] {
        std::array<std::uint32_t, 256> values{};
        for (std::uint32_t index = 0; index < values.size(); ++index) {
            auto crc = index;
            for (int bit = 0; bit < 8; ++bit) {
                crc = (crc >> 1) ^ ((crc & 1u) != 0 ? 0x82f63b78u : 0u);
            }
            values[index] = crc;
        }
        return values;
    }();
    std::uint32_t crc = 0xffffffffu;
    for (const unsigned char byte : input) {
        crc = table[(crc ^ byte) & 0xffu] ^ (crc >> 8);
    }
    return crc ^ 0xffffffffu;
}

}  // namespace lsmkv::encoding
