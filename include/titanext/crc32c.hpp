#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace titanext {

namespace detail {
constexpr std::array<uint32_t, 256> GenerateCrc32cTable() noexcept {
    constexpr uint32_t polynomial = 0x82F63B78U; // Castagnoli reversed polynomial
    std::array<uint32_t, 256> tbl{};
    for (uint32_t i = 0; i < 256; ++i) {
        uint32_t c = i;
        for (size_t j = 0; j < 8; ++j) {
            c = (c & 1U) ? (polynomial ^ (c >> 1)) : (c >> 1);
        }
        tbl[i] = c;
    }
    return tbl;
}
inline constexpr auto Crc32cTable = GenerateCrc32cTable();
} // namespace detail

class Crc32c {
public:
    // Standard RFC 3720 / iSCSI Castagnoli CRC32C (final XOR ~0U; "123456789" -> 0xE3069283)
    static uint32_t Calculate(std::span<const uint8_t> data, uint32_t initial = 0xFFFFFFFFU) noexcept {
        return UpdateRaw(initial, data) ^ 0xFFFFFFFFU;
    }

    // Raw Castagnoli CRC32C update without final inversion (ext4 metadata_csum & JBD2 csum_v3)
    static uint32_t UpdateRaw(uint32_t crc, std::span<const uint8_t> data) noexcept {
        for (uint8_t byte : data) {
            crc = detail::Crc32cTable[(crc ^ byte) & 0xFFU] ^ (crc >> 8);
        }
        return crc;
    }

    static uint32_t Raw(std::span<const uint8_t> data, uint32_t initial = 0xFFFFFFFFU) noexcept {
        return UpdateRaw(initial, data);
    }

    static uint32_t UpdateRawU16LE(uint32_t crc, uint16_t val) noexcept {
        const uint8_t buf[2] = {
            static_cast<uint8_t>(val & 0xFFU),
            static_cast<uint8_t>((val >> 8) & 0xFFU)
        };
        return UpdateRaw(crc, buf);
    }

    static uint32_t UpdateRawU32LE(uint32_t crc, uint32_t val) noexcept {
        const uint8_t buf[4] = {
            static_cast<uint8_t>(val & 0xFFU),
            static_cast<uint8_t>((val >> 8) & 0xFFU),
            static_cast<uint8_t>((val >> 16) & 0xFFU),
            static_cast<uint8_t>((val >> 24) & 0xFFU)
        };
        return UpdateRaw(crc, buf);
    }

    static uint32_t UpdateRawU32BE(uint32_t crc, uint32_t val) noexcept {
        const uint8_t buf[4] = {
            static_cast<uint8_t>((val >> 24) & 0xFFU),
            static_cast<uint8_t>((val >> 16) & 0xFFU),
            static_cast<uint8_t>((val >> 8) & 0xFFU),
            static_cast<uint8_t>(val & 0xFFU)
        };
        return UpdateRaw(crc, buf);
    }

    static uint32_t UpdateRawZeros(uint32_t crc, size_t count) noexcept {
        static constexpr uint8_t kZeros[64]{};
        while (count > 0) {
            const size_t step = (count < sizeof(kZeros)) ? count : sizeof(kZeros);
            crc = UpdateRaw(crc, std::span<const uint8_t>(kZeros, step));
            count -= step;
        }
        return crc;
    }
};

} // namespace titanext
