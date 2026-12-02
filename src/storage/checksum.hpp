#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace stratum::detail {

inline constexpr auto crc32_table = [] {
    std::array<std::uint32_t, 256> table{};
    for (std::uint32_t index = 0; index < table.size(); ++index) {
        auto value = index;
        for (int bit = 0; bit < 8; ++bit)
            value = (value >> 1) ^ ((value & 1) ? 0xedb88320U : 0U);
        table[index] = value;
    }
    return table;
}();

class Checksum {
  public:
    void add(std::span<const std::byte> bytes) noexcept {
        for (const auto byte : bytes)
            crc_ = (crc_ >> 8) ^ crc32_table[(crc_ ^ std::to_integer<unsigned>(byte)) & 0xffU];
    }
    [[nodiscard]] std::uint32_t value() const noexcept { return ~crc_; }

  private:
    std::uint32_t crc_ = 0xffffffffU;
};

} // namespace stratum::detail
