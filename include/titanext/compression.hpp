#pragma once

#include <vector>
#include <span>
#include <cstdint>
#include <cstddef>
#include <cstring>
#include <array>
#include <algorithm>
#include <limits>

namespace titanext {

class CompressionEngine {
public:
    static constexpr size_t MAX_DECOMPRESS_SIZE = 64ULL * 1024ULL * 1024ULL; // 64 MiB

    static bool IsAllZero(std::span<const uint8_t> src) noexcept {
        const size_t u64Count = src.size() / sizeof(uint64_t);
        for (size_t i = 0; i < u64Count; ++i) {
            uint64_t v = 0;
            std::memcpy(&v, src.data() + i * sizeof(uint64_t), sizeof(v));
            if (v != 0) return false;
        }
        for (size_t i = u64Count * sizeof(uint64_t); i < src.size(); ++i) {
            if (src[i] != 0) return false;
        }
        return true;
    }

    static size_t CompressRLE(std::span<const uint8_t> src, std::vector<uint8_t>& dst) {
        dst.clear();
        if (src.empty()) return 0;

        if (IsAllZero(src)) {
            dst.push_back(0xFF);
            const uint64_t sz = src.size();
            for (size_t i = 0; i < 8; ++i) {
                dst.push_back(static_cast<uint8_t>((sz >> (i * 8)) & 0xFF));
            }
            return dst.size();
        }

        size_t i = 0;
        while (i < src.size()) {
            uint8_t val = src[i];
            size_t run = 1;
            while (i + run < src.size() && src[i + run] == val && run < 255) {
                ++run;
            }
            dst.push_back(static_cast<uint8_t>(run));
            dst.push_back(val);
            i += run;
        }
        return dst.size();
    }

    static bool DecompressRLE(std::span<const uint8_t> src, std::span<uint8_t> dst) noexcept {
        if (dst.size() > MAX_DECOMPRESS_SIZE) return false;
        if (src.empty()) return dst.empty();
        if (src[0] == 0xFF && src.size() == 9) {
            uint64_t encodedSize = 0;
            for (size_t i = 0; i < 8; ++i) {
                encodedSize |= (static_cast<uint64_t>(src[1 + i]) << (i * 8));
            }
            if (encodedSize != dst.size()) return false;
            if (!dst.empty()) {
                std::memset(dst.data(), 0, dst.size());
            }
            return true;
        }

        size_t srcIdx = 0;
        size_t dstIdx = 0;
        while (srcIdx + 1 < src.size() && dstIdx < dst.size()) {
            uint8_t run = src[srcIdx++];
            uint8_t val = src[srcIdx++];
            size_t toWrite = std::min(static_cast<size_t>(run), dst.size() - dstIdx);
            std::memset(dst.data() + dstIdx, val, toWrite);
            dstIdx += toWrite;
        }
        return dstIdx == dst.size();
    }

    static size_t CompressLZ4(std::span<const uint8_t> src, std::vector<uint8_t>& dst) {
        dst.clear();
        const size_t srcSize = src.size();
        if (srcSize == 0) return 0;

        dst.reserve(srcSize + (srcSize / 255) + 16);

        const uint8_t* const srcBase = src.data();
        const uint8_t* ip = srcBase;
        const uint8_t* const ipEnd = srcBase + srcSize;
        const uint8_t* anchor = ip;

        // Guard against pointer underflow UB when srcSize < 12 (LZ4 MFLIMIT = 12)
        if (srcSize >= 12) {
            constexpr size_t HASH_BITS = 12;
            constexpr size_t HASH_SIZE = 1 << HASH_BITS;
            std::array<ptrdiff_t, HASH_SIZE> hashTable{};
            hashTable.fill(-1);

            auto hash4 = [](const uint8_t* p) noexcept -> uint32_t {
                uint32_t v = 0;
                std::memcpy(&v, p, sizeof(v));
                return (v * 2654435761U) >> (32 - HASH_BITS);
            };

            const uint8_t* const mflimit = ipEnd - 12;
            const uint8_t* const matchLimit = ipEnd - 5;

            while (ip < mflimit) {
                uint32_t h = hash4(ip);
                ptrdiff_t matchPos = hashTable[h];
                hashTable[h] = ip - srcBase;

                if (matchPos >= 0 && (ip - (srcBase + matchPos)) < 65535 &&
                    std::memcmp(ip, srcBase + matchPos, 4) == 0) {

                    const uint8_t* match = srcBase + matchPos;
                    size_t litLen = static_cast<size_t>(ip - anchor);
                    size_t matchLen = 4;
                    while (ip + matchLen < matchLimit && ip[matchLen] == match[matchLen]) {
                        ++matchLen;
                    }

                    uint16_t offset = static_cast<uint16_t>(ip - match);

                    uint8_t token = static_cast<uint8_t>((std::min(litLen, size_t(15)) << 4) |
                                                         (std::min(matchLen - 4, size_t(15))));
                    dst.push_back(token);

                    if (litLen >= 15) {
                        size_t rem = litLen - 15;
                        while (rem >= 255) {
                            dst.push_back(255);
                            rem -= 255;
                        }
                        dst.push_back(static_cast<uint8_t>(rem));
                    }

                    dst.insert(dst.end(), anchor, anchor + litLen);

                    dst.push_back(static_cast<uint8_t>(offset & 0xFF));
                    dst.push_back(static_cast<uint8_t>((offset >> 8) & 0xFF));

                    if (matchLen - 4 >= 15) {
                        size_t rem = (matchLen - 4) - 15;
                        while (rem >= 255) {
                            dst.push_back(255);
                            rem -= 255;
                        }
                        dst.push_back(static_cast<uint8_t>(rem));
                    }

                    ip += matchLen;
                    anchor = ip;
                } else {
                    ip += 1;
                }
            }
        }

        size_t litLen = static_cast<size_t>(ipEnd - anchor);
        if (litLen > 0) {
            uint8_t token = static_cast<uint8_t>(std::min(litLen, size_t(15)) << 4);
            dst.push_back(token);
            if (litLen >= 15) {
                size_t rem = litLen - 15;
                while (rem >= 255) {
                    dst.push_back(255);
                    rem -= 255;
                }
                dst.push_back(static_cast<uint8_t>(rem));
            }
            dst.insert(dst.end(), anchor, anchor + litLen);
        }

        return dst.size();
    }

    static bool DecompressLZ4(std::span<const uint8_t> src, std::span<uint8_t> dst) noexcept {
        if (dst.size() > MAX_DECOMPRESS_SIZE) return false;
        if (src.empty()) return dst.empty();

        const uint8_t* ip = src.data();
        const uint8_t* const ipEnd = ip + src.size();
        uint8_t* op = dst.data();
        uint8_t* const opEnd = op + dst.size();

        while (ip < ipEnd) {
            uint8_t token = *ip++;
            size_t litLen = (token >> 4) & 0x0F;
            if (litLen == 15) {
                uint8_t s = 0;
                do {
                    if (ip >= ipEnd) return false;
                    s = *ip++;
                    const size_t opRem = static_cast<size_t>(opEnd - op);
                    if (s > opRem || litLen > opRem - s) return false;
                    litLen += s;
                } while (s == 255);
            }

            if (litLen > static_cast<size_t>(opEnd - op) || litLen > static_cast<size_t>(ipEnd - ip)) {
                return false;
            }
            if (litLen > 0) {
                std::memcpy(op, ip, litLen);
                op += litLen;
                ip += litLen;
            }

            if (ip >= ipEnd) break;

            if (static_cast<size_t>(ipEnd - ip) < 2) return false;
            uint16_t offset = static_cast<uint16_t>(ip[0] | (static_cast<uint16_t>(ip[1]) << 8));
            ip += 2;
            // Bounds-check offset BEFORE pointer subtraction to prevent UB
            if (offset == 0 || offset > static_cast<size_t>(op - dst.data())) return false;

            size_t matchLen = (token & 0x0F) + 4;
            if ((token & 0x0F) == 15) {
                uint8_t s = 0;
                do {
                    if (ip >= ipEnd) return false;
                    s = *ip++;
                    const size_t opRem = static_cast<size_t>(opEnd - op);
                    if (s > opRem || matchLen > opRem - s) return false;
                    matchLen += s;
                } while (s == 255);
            }

            if (matchLen > static_cast<size_t>(opEnd - op)) return false;
            const uint8_t* match = op - offset;

            for (size_t i = 0; i < matchLen; ++i) {
                op[i] = match[i];
            }
            op += matchLen;
        }

        return op == opEnd;
    }
};

} // namespace titanext
