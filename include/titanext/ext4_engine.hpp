#pragma once

#include "titanext/crc32c.hpp"
#include "titanext/device.hpp"
#include "titanext/ext4_types.hpp"
#include "titanext/jbd2.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <queue>
#include <random>
#include <span>
#include <sstream>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace titanext {

struct ScrubReport {
    uint64_t totalBlocks{0};
    uint64_t scannedBlocks{0};
    uint64_t totalInodes{0};
    uint64_t scannedInodes{0};
    uint64_t errorsDetected{0};
    uint64_t errorsRepaired{0};
    bool     isClean{true};
    std::string volumeLabel;

    uint64_t superblockErrors{0};
    uint64_t gdtErrors{0};
    uint64_t bitmapErrors{0};
    uint64_t inodeErrors{0};
    uint64_t extentErrors{0};
    uint64_t directoryErrors{0};
    uint64_t dataChecksumErrors{0};
    uint64_t journalErrors{0};
    bool     usedBackupSuperblock{false};
    std::vector<std::string> findings;
};

class Ext4Engine {
public:
    Ext4Engine() = default;
    ~Ext4Engine() { Close(); }

    Ext4Engine(const Ext4Engine&) = delete;
    Ext4Engine& operator=(const Ext4Engine&) = delete;

    // ========================================================================
    // Spec-Compliant Ext4 Metadata CRC32C Checksum & Geometry Helpers
    // ========================================================================

    static bool GroupHasSuperBlockBackup(uint32_t group) noexcept {
        if (group == 0 || group == 1) return true;
        auto isPowerOf = [](uint32_t n, uint32_t base) noexcept {
            if (n < base) return false;
            while (n % base == 0) n /= base;
            return n == 1;
        };
        return isPowerOf(group, 3) || isPowerOf(group, 5) || isPowerOf(group, 7);
    }

    static bool GroupHasSuperBlockBackup(const Ext4SuperBlock& sb, uint32_t group) noexcept {
        if (group == 0) return true;
        if ((sb.s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER2) != 0) {
            return (sb.s_backup_bgs[0] == group) || (sb.s_backup_bgs[1] == group);
        }
        if ((sb.s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER) != 0) {
            return GroupHasSuperBlockBackup(group);
        }
        return true;
    }

    static uint32_t ComputeUuidSeed(const Ext4SuperBlock& sb) noexcept {
        if ((sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_CSUM_SEED) != 0) {
            return sb.s_checksum_seed;
        }
        return Crc32c::Raw(std::span<const uint8_t>(sb.s_uuid, sizeof(sb.s_uuid)), 0xFFFFFFFFU);
    }

    static uint32_t ComputeSuperBlockChecksum(const Ext4SuperBlock& sb) noexcept {
        const auto* raw = reinterpret_cast<const uint8_t*>(&sb);
        constexpr size_t csumOff = offsetof(Ext4SuperBlock, s_checksum);
        return Crc32c::Raw(std::span<const uint8_t>(raw, csumOff), 0xFFFFFFFFU);
    }

    static uint16_t ComputeGroupDescChecksum(uint32_t csumSeed,
                                             uint32_t groupNum,
                                             const Ext4GroupDesc& gd,
                                             size_t descSize) noexcept {
        uint32_t crc = Crc32c::UpdateRawU32LE(csumSeed, groupNum);
        const auto* raw = reinterpret_cast<const uint8_t*>(&gd);
        constexpr size_t csumOff = offsetof(Ext4GroupDesc, bg_checksum);
        const size_t clampedSize = std::min<size_t>(descSize, sizeof(Ext4GroupDesc));
        crc = Crc32c::UpdateRaw(crc, std::span<const uint8_t>(raw, csumOff));
        crc = Crc32c::UpdateRawZeros(crc, 2);
        if (clampedSize > csumOff + 2) {
            crc = Crc32c::UpdateRaw(crc, std::span<const uint8_t>(raw + csumOff + 2, clampedSize - (csumOff + 2)));
        }
        return static_cast<uint16_t>(crc & 0xFFFFU);
    }

    static uint32_t ComputeBitmapChecksum(uint32_t csumSeed, std::span<const uint8_t> bitmapBytes) noexcept {
        return Crc32c::UpdateRaw(csumSeed, bitmapBytes);
    }

    static uint32_t ComputeInodeSeed(uint32_t csumSeed, uint32_t ino, uint32_t generation) noexcept {
        uint32_t crc = Crc32c::UpdateRawU32LE(csumSeed, ino);
        return Crc32c::UpdateRawU32LE(crc, generation);
    }

    static uint32_t ComputeInodeChecksum(uint32_t csumSeed,
                                         uint32_t ino,
                                         const uint8_t* rawInode,
                                         uint16_t inodeSize) noexcept {
        if (!rawInode || inodeSize < EXT4_GOOD_OLD_INODE_SIZE) return 0;
        uint32_t generation = 0;
        std::memcpy(&generation, rawInode + offsetof(Ext4Inode, i_generation), sizeof(generation));

        uint32_t crc = ComputeInodeSeed(csumSeed, ino, generation);
        constexpr size_t loOff = offsetof(Ext4Inode, i_checksum_lo);
        crc = Crc32c::UpdateRaw(crc, std::span<const uint8_t>(rawInode, loOff));
        crc = Crc32c::UpdateRawZeros(crc, 2);
        crc = Crc32c::UpdateRaw(crc, std::span<const uint8_t>(rawInode + loOff + 2,
                                                              EXT4_GOOD_OLD_INODE_SIZE - (loOff + 2)));

        if (inodeSize > EXT4_GOOD_OLD_INODE_SIZE) {
            uint16_t extraIsize = 0;
            std::memcpy(&extraIsize, rawInode + offsetof(Ext4Inode, i_extra_isize), sizeof(extraIsize));
            constexpr size_t hiOff = offsetof(Ext4Inode, i_checksum_hi);
            if (static_cast<size_t>(EXT4_GOOD_OLD_INODE_SIZE) + extraIsize >= hiOff + 2) {
                crc = Crc32c::UpdateRaw(crc, std::span<const uint8_t>(rawInode + EXT4_GOOD_OLD_INODE_SIZE,
                                                                      hiOff - EXT4_GOOD_OLD_INODE_SIZE));
                crc = Crc32c::UpdateRawZeros(crc, 2);
                if (inodeSize > hiOff + 2) {
                    crc = Crc32c::UpdateRaw(crc, std::span<const uint8_t>(rawInode + hiOff + 2,
                                                                          inodeSize - (hiOff + 2)));
                }
            } else {
                crc = Crc32c::UpdateRaw(crc, std::span<const uint8_t>(rawInode + EXT4_GOOD_OLD_INODE_SIZE,
                                                                      inodeSize - EXT4_GOOD_OLD_INODE_SIZE));
            }
        }
        return crc;
    }

    static void ApplyInodeChecksum(uint32_t csumSeed,
                                   uint32_t ino,
                                   Ext4Inode& inode,
                                   uint16_t inodeSize) noexcept {
        if (inodeSize > EXT4_GOOD_OLD_INODE_SIZE && inode.i_extra_isize < 32) {
            inode.i_extra_isize = 32;
        }
        const uint16_t effSize = static_cast<uint16_t>(std::min<size_t>(inodeSize, sizeof(Ext4Inode)));
        const uint32_t crc = ComputeInodeChecksum(
            csumSeed, ino, reinterpret_cast<const uint8_t*>(&inode), effSize);
        inode.i_checksum_lo = static_cast<uint16_t>(crc & 0xFFFFU);
        if (effSize > EXT4_GOOD_OLD_INODE_SIZE &&
            static_cast<size_t>(EXT4_GOOD_OLD_INODE_SIZE) + inode.i_extra_isize >=
                offsetof(Ext4Inode, i_checksum_hi) + 2) {
            inode.i_checksum_hi = static_cast<uint16_t>((crc >> 16) & 0xFFFFU);
        }
    }

    static bool VerifyInodeChecksum(uint32_t csumSeed,
                                    uint32_t ino,
                                    const uint8_t* rawInode,
                                    uint16_t inodeSize) noexcept {
        if (!rawInode || inodeSize < EXT4_GOOD_OLD_INODE_SIZE) return false;
        const uint32_t calc = ComputeInodeChecksum(csumSeed, ino, rawInode, inodeSize);
        uint16_t storedLo = 0;
        std::memcpy(&storedLo, rawInode + offsetof(Ext4Inode, i_checksum_lo), sizeof(storedLo));
        if (storedLo != static_cast<uint16_t>(calc & 0xFFFFU)) {
            return false;
        }
        if (inodeSize > EXT4_GOOD_OLD_INODE_SIZE) {
            uint16_t extraIsize = 0;
            std::memcpy(&extraIsize, rawInode + offsetof(Ext4Inode, i_extra_isize), sizeof(extraIsize));
            constexpr size_t hiOff = offsetof(Ext4Inode, i_checksum_hi);
            if (static_cast<size_t>(EXT4_GOOD_OLD_INODE_SIZE) + extraIsize >= hiOff + 2) {
                uint16_t storedHi = 0;
                std::memcpy(&storedHi, rawInode + hiOff, sizeof(storedHi));
                if (storedHi != static_cast<uint16_t>((calc >> 16) & 0xFFFFU)) {
                    return false;
                }
            }
        }
        return true;
    }

    static uint32_t ComputeDirBlockChecksum(uint32_t csumSeed,
                                            uint32_t dirIno,
                                            uint32_t dirGen,
                                            std::span<const uint8_t> dirBlock) noexcept {
        if (dirBlock.size() <= sizeof(Ext4DirEntryTail)) return 0;
        const uint32_t seed = ComputeInodeSeed(csumSeed, dirIno, dirGen);
        return Crc32c::UpdateRaw(seed, dirBlock.subspan(0, dirBlock.size() - sizeof(Ext4DirEntryTail)));
    }

    static void ApplyDirBlockTailChecksum(uint32_t csumSeed,
                                          uint32_t dirIno,
                                          uint32_t dirGen,
                                          std::vector<uint8_t>& dirBlock) noexcept {
        if (dirBlock.size() <= sizeof(Ext4DirEntryTail)) return;
        Ext4DirEntryTail tail{};
        tail.det_reserved_zero1 = 0;
        tail.det_rec_len = static_cast<uint16_t>(sizeof(Ext4DirEntryTail));
        tail.det_reserved_zero2 = 0;
        tail.det_reserved_ft = EXT4_FT_DIR_CSUM;
        tail.det_checksum = ComputeDirBlockChecksum(csumSeed, dirIno, dirGen, dirBlock);
        std::memcpy(dirBlock.data() + dirBlock.size() - sizeof(Ext4DirEntryTail), &tail, sizeof(tail));
    }

    static bool VerifyDirBlockTailChecksum(uint32_t csumSeed,
                                           uint32_t dirIno,
                                           uint32_t dirGen,
                                           std::span<const uint8_t> dirBlock,
                                           bool* outHasTail = nullptr) noexcept {
        if (outHasTail) *outHasTail = false;
        if (dirBlock.size() <= sizeof(Ext4DirEntryTail)) return false;
        Ext4DirEntryTail tail{};
        std::memcpy(&tail, dirBlock.data() + dirBlock.size() - sizeof(Ext4DirEntryTail), sizeof(tail));
        const bool hasTail = (tail.det_reserved_zero1 == 0 &&
                              tail.det_rec_len == sizeof(Ext4DirEntryTail) &&
                              tail.det_reserved_zero2 == 0 &&
                              tail.det_reserved_ft == EXT4_FT_DIR_CSUM);
        if (outHasTail) *outHasTail = hasTail;
        if (!hasTail) return false;
        return tail.det_checksum == ComputeDirBlockChecksum(csumSeed, dirIno, dirGen, dirBlock);
    }

    static uint32_t ComputeExtentBlockChecksum(uint32_t csumSeed,
                                               uint32_t ino,
                                               uint32_t gen,
                                               std::span<const uint8_t> extBlock) noexcept {
        if (extBlock.size() <= sizeof(Ext4ExtentTail)) return 0;
        const uint32_t seed = ComputeInodeSeed(csumSeed, ino, gen);
        return Crc32c::UpdateRaw(seed, extBlock.subspan(0, extBlock.size() - sizeof(Ext4ExtentTail)));
    }

    static void ApplyExtentBlockTailChecksum(uint32_t csumSeed,
                                             uint32_t ino,
                                             uint32_t gen,
                                             std::vector<uint8_t>& extBlock) noexcept {
        if (extBlock.size() <= sizeof(Ext4ExtentTail)) return;
        Ext4ExtentTail tail{};
        tail.et_checksum = ComputeExtentBlockChecksum(csumSeed, ino, gen, extBlock);
        std::memcpy(extBlock.data() + extBlock.size() - sizeof(Ext4ExtentTail), &tail, sizeof(tail));
    }

    static bool VerifyExtentBlockTailChecksum(uint32_t csumSeed,
                                              uint32_t ino,
                                              uint32_t gen,
                                              std::span<const uint8_t> extBlock) noexcept {
        if (extBlock.size() <= sizeof(Ext4ExtentTail)) return false;
        Ext4ExtentTail tail{};
        std::memcpy(&tail, extBlock.data() + extBlock.size() - sizeof(Ext4ExtentTail), sizeof(tail));
        return tail.et_checksum == ComputeExtentBlockChecksum(csumSeed, ino, gen, extBlock);
    }

    // Spec-compliant inline ibody xattr "user.crc32c" for regular-file data bit-rot detection
    static void SetInodeDataCrc32c(Ext4Inode& inode, uint16_t onDiskInodeSize, uint32_t dataCrc) noexcept {
        if (onDiskInodeSize < sizeof(Ext4Inode) || !inode.IsRegularFile()) return;
        if (inode.i_extra_isize < 32) {
            inode.i_extra_isize = 32;
        }
        const size_t ibodyOff = static_cast<size_t>(EXT4_GOOD_OLD_INODE_SIZE) + inode.i_extra_isize;
        const size_t firstOff = ibodyOff + sizeof(Ext4XattrIbodyHeader);
        if (firstOff + 32 > sizeof(Ext4Inode)) return;

        auto* raw = reinterpret_cast<uint8_t*>(&inode);
        std::memset(raw + ibodyOff, 0, sizeof(Ext4Inode) - ibodyOff);

        Ext4XattrIbodyHeader hdr{};
        hdr.h_magic = EXT4_XATTR_MAGIC;
        std::memcpy(raw + ibodyOff, &hdr, sizeof(hdr));

        const size_t avail = sizeof(Ext4Inode) - firstOff;
        const uint16_t valOff = static_cast<uint16_t>(avail - sizeof(uint32_t));

        Ext4XattrEntry ent{};
        ent.e_name_len = 6;
        ent.e_name_index = EXT4_XATTR_INDEX_USER;
        ent.e_value_offs = valOff;
        ent.e_value_inum = 0;
        ent.e_value_size = sizeof(uint32_t);
        ent.e_hash = 0;
        std::memcpy(raw + firstOff, &ent, sizeof(ent));
        std::memcpy(raw + firstOff + sizeof(ent), "crc32c", 6);
        std::memcpy(raw + firstOff + valOff, &dataCrc, sizeof(dataCrc));
    }

    static bool GetInodeDataCrc32c(const Ext4Inode& inode, uint16_t onDiskInodeSize, uint32_t& outCrc) noexcept {
        if (onDiskInodeSize < sizeof(Ext4Inode) || !inode.IsRegularFile()) return false;
        if (inode.i_extra_isize < 32) return false;
        const size_t ibodyOff = static_cast<size_t>(EXT4_GOOD_OLD_INODE_SIZE) + inode.i_extra_isize;
        if (ibodyOff + sizeof(Ext4XattrIbodyHeader) >= sizeof(Ext4Inode)) return false;

        const auto* raw = reinterpret_cast<const uint8_t*>(&inode);
        Ext4XattrIbodyHeader hdr{};
        std::memcpy(&hdr, raw + ibodyOff, sizeof(hdr));
        if (hdr.h_magic != EXT4_XATTR_MAGIC) return false;

        const size_t firstOff = ibodyOff + sizeof(Ext4XattrIbodyHeader);
        size_t pos = firstOff;
        while (pos + 4 <= sizeof(Ext4Inode)) {
            uint32_t sentinel = 0;
            std::memcpy(&sentinel, raw + pos, sizeof(sentinel));
            if (sentinel == 0) break;
            if (pos + sizeof(Ext4XattrEntry) > sizeof(Ext4Inode)) break;

            Ext4XattrEntry ent{};
            std::memcpy(&ent, raw + pos, sizeof(ent));
            const size_t entSize = ((sizeof(Ext4XattrEntry) + ent.e_name_len + 3U) / 4U) * 4U;
            if (entSize == 0 || pos + entSize > sizeof(Ext4Inode)) break;

            if (ent.e_name_index == EXT4_XATTR_INDEX_USER &&
                ent.e_name_len == 6 &&
                ent.e_value_inum == 0 &&
                ent.e_value_size == sizeof(uint32_t) &&
                std::memcmp(raw + pos + sizeof(Ext4XattrEntry), "crc32c", 6) == 0) {
                const size_t absValOff = firstOff + ent.e_value_offs;
                if (absValOff + sizeof(uint32_t) <= sizeof(Ext4Inode)) {
                    std::memcpy(&outCrc, raw + absValOff, sizeof(outCrc));
                    return true;
                }
                return false;
            }
            pos += entSize;
        }
        return false;
    }

    // ========================================================================
    // Format, Mount, Open, Unmount, Close
    // ========================================================================

    static bool Format(std::shared_ptr<IBlockDevice> device,
                       const std::string& label = "Linux Volume",
                       bool enableJournal = true,
                       bool createReadme = true) {
        if (!device || !device->isOnline() || device->isReadOnly()) return false;

        constexpr uint32_t BLK_SIZE = 4096;
        const uint64_t sizeBytes = device->getTotalBytes();
        const uint64_t totalBlocks = sizeBytes / BLK_SIZE;
        if (totalBlocks < 1024) return false; // Minimum 4 MiB

        constexpr uint32_t blocksPerGroup = 32768;
        uint32_t groupCount = static_cast<uint32_t>((totalBlocks + blocksPerGroup - 1) / blocksPerGroup);
        if (groupCount == 0) groupCount = 1;

        const uint32_t gdtBytes = groupCount * static_cast<uint32_t>(sizeof(Ext4GroupDesc));
        uint32_t gdtBlocks = (gdtBytes + BLK_SIZE - 1) / BLK_SIZE;
        if (gdtBlocks == 0) gdtBlocks = 1;

        // Ensure inode table fits cleanly inside every block group (including any smaller trailing group)
        uint32_t inodesPerGroup = 8192;
        const uint64_t remBlocks = totalBlocks % blocksPerGroup;
        const uint64_t minGroupOverhead = static_cast<uint64_t>(4) + gdtBlocks;
        if (groupCount > 1 && remBlocks > 0 && remBlocks < (minGroupOverhead + 516)) {
            const uint64_t maxItableBlks = (remBlocks > minGroupOverhead + 2) ? (remBlocks - minGroupOverhead - 2) : 1;
            inodesPerGroup = static_cast<uint32_t>(std::max<uint64_t>(16, (maxItableBlks * BLK_SIZE) / 256));
            inodesPerGroup = (inodesPerGroup / 16) * 16;
            if (inodesPerGroup < 16) inodesPerGroup = 16;
        }
        if (groupCount == 1 && totalBlocks < 1024) {
            inodesPerGroup = 1024;
        }

        const uint32_t itableBlocks = (inodesPerGroup * 256) / BLK_SIZE;

        // Preserve canonical Group 0 layout (block 2 bitmap, block 5 itable, block 517 root dir)
        const uint32_t bg0BlockBitmap = (gdtBlocks == 1) ? 2 : (1 + gdtBlocks);
        const uint32_t bg0InodeBitmap = bg0BlockBitmap + 1;
        const uint32_t bg0ItableStart = (gdtBlocks == 1) ? 5 : (bg0InodeBitmap + 1);
        const uint32_t rootDirBlockNum = bg0ItableStart + itableBlocks; // Block 517 when gdtBlocks == 1
        const uint32_t welcomeBlockNum = rootDirBlockNum + 1;           // Block 518 when gdtBlocks == 1
        const uint32_t journalStartBlock = createReadme ? (welcomeBlockNum + 1) : (rootDirBlockNum + 1);
        const uint32_t journalBlocks = enableJournal ? 64U : 0U;        // Blocks 519..582 (256 KiB, < 600!)
        const uint32_t bg0MetaEnd = journalStartBlock + journalBlocks;  // First free block in Group 0
        const bool singleGroupTailBackup = (groupCount == 1);

        if (static_cast<uint64_t>(bg0MetaEnd) + (singleGroupTailBackup ? 2ULL : 1ULL) >= totalBlocks) {
            return false;
        }

        // Generate RFC 4122 v4 UUIDs for filesystem and journal
        uint8_t fsUuid[16]{};
        uint8_t jnlUuid[16]{};
        {
            std::random_device rd;
            std::mt19937_64 rng((static_cast<uint64_t>(rd()) << 32) ^ static_cast<uint64_t>(std::time(nullptr)) ^ sizeBytes);
            for (int i = 0; i < 16; ++i) {
                fsUuid[i] = static_cast<uint8_t>(rng() & 0xFFU);
                jnlUuid[i] = static_cast<uint8_t>(rng() & 0xFFU);
            }
            fsUuid[6] = static_cast<uint8_t>((fsUuid[6] & 0x0FU) | 0x40U);
            fsUuid[8] = static_cast<uint8_t>((fsUuid[8] & 0x3FU) | 0x80U);
            jnlUuid[6] = static_cast<uint8_t>((jnlUuid[6] & 0x0FU) | 0x40U);
            jnlUuid[8] = static_cast<uint8_t>((jnlUuid[8] & 0x3FU) | 0x80U);
        }

        const uint32_t csumSeed = Crc32c::Raw(std::span<const uint8_t>(fsUuid, 16), 0xFFFFFFFFU);

        auto writeBlockAt = [&](uint64_t blkNum, const void* data) -> bool {
            return device->writeBytes(blkNum * static_cast<uint64_t>(BLK_SIZE), BLK_SIZE, data);
        };

        auto setBit = [](std::vector<uint8_t>& bmp, uint32_t bit) {
            const size_t byteIdx = bit / 8;
            if (byteIdx < bmp.size()) {
                bmp[byteIdx] |= static_cast<uint8_t>(1U << (bit % 8));
            }
        };

        // Zero critical metadata blocks (superblock, GDT, inode tables)
        const std::vector<uint8_t> zeroBlock(BLK_SIZE, 0);

        std::vector<Ext4GroupDesc> gds(groupCount);
        uint64_t totalFreeBlocks = 0;
        uint64_t totalFreeInodes = 0;

        for (uint32_t g = 0; g < groupCount; ++g) {
            const uint64_t groupStart = static_cast<uint64_t>(g) * blocksPerGroup;
            const uint32_t blocksInGroup = static_cast<uint32_t>(
                std::min<uint64_t>(blocksPerGroup, totalBlocks - groupStart));

            Ext4GroupDesc& gd = gds[g];
            std::memset(&gd, 0, sizeof(gd));

            uint64_t bBmpBlk = 0;
            uint64_t iBmpBlk = 0;
            uint64_t iTblBlk = 0;
            uint32_t usedInGroup = 0;
            uint32_t usedInodesInGroup = 0;

            if (g == 0) {
                bBmpBlk = bg0BlockBitmap;
                iBmpBlk = bg0InodeBitmap;
                iTblBlk = bg0ItableStart;
                usedInGroup = bg0MetaEnd + (singleGroupTailBackup ? 1U : 0U);
                usedInodesInGroup = createReadme ? 11U : 10U; // 1..10 reserved (+ 11 README.txt)
                gd.bg_used_dirs_count_lo = 1;
            } else if (GroupHasSuperBlockBackup(g)) {
                bBmpBlk = groupStart + 1 + gdtBlocks;
                iBmpBlk = bBmpBlk + 1;
                iTblBlk = iBmpBlk + 1;
                usedInGroup = 1 + gdtBlocks + 2 + itableBlocks;
                usedInodesInGroup = 0;
            } else {
                bBmpBlk = groupStart;
                iBmpBlk = groupStart + 1;
                iTblBlk = groupStart + 2;
                usedInGroup = 2 + itableBlocks;
                usedInodesInGroup = 0;
            }

            if (usedInGroup > blocksInGroup) return false;
            const uint32_t freeInGroup = blocksInGroup - usedInGroup;
            const uint32_t freeInodesInGroup = (inodesPerGroup > usedInodesInGroup)
                                                   ? (inodesPerGroup - usedInodesInGroup)
                                                   : 0U;

            gd.bg_block_bitmap_lo = static_cast<uint32_t>(bBmpBlk & 0xFFFFFFFFULL);
            gd.bg_block_bitmap_hi = static_cast<uint32_t>((bBmpBlk >> 32) & 0xFFFFFFFFULL);
            gd.bg_inode_bitmap_lo = static_cast<uint32_t>(iBmpBlk & 0xFFFFFFFFULL);
            gd.bg_inode_bitmap_hi = static_cast<uint32_t>((iBmpBlk >> 32) & 0xFFFFFFFFULL);
            gd.bg_inode_table_lo  = static_cast<uint32_t>(iTblBlk & 0xFFFFFFFFULL);
            gd.bg_inode_table_hi  = static_cast<uint32_t>((iTblBlk >> 32) & 0xFFFFFFFFULL);

            gd.bg_free_blocks_count_lo = static_cast<uint16_t>(freeInGroup & 0xFFFFU);
            gd.bg_free_blocks_count_hi = static_cast<uint16_t>((freeInGroup >> 16) & 0xFFFFU);
            gd.bg_free_inodes_count_lo = static_cast<uint16_t>(freeInodesInGroup & 0xFFFFU);
            gd.bg_free_inodes_count_hi = static_cast<uint16_t>((freeInodesInGroup >> 16) & 0xFFFFU);

            // Build & write block bitmap
            std::vector<uint8_t> blockBitmap(BLK_SIZE, 0);
            const uint32_t contigUsed = (g == 0) ? bg0MetaEnd : usedInGroup;
            for (uint32_t bit = 0; bit < contigUsed && bit < blocksInGroup; ++bit) {
                setBit(blockBitmap, bit);
            }
            if (g == 0 && singleGroupTailBackup) {
                setBit(blockBitmap, static_cast<uint32_t>(totalBlocks - 1));
            }
            for (uint32_t bit = blocksInGroup; bit < BLK_SIZE * 8; ++bit) {
                setBit(blockBitmap, bit);
            }
            if (!writeBlockAt(bBmpBlk, blockBitmap.data())) return false;

            const size_t bBmpCsumLen = std::min<size_t>(blocksPerGroup / 8, BLK_SIZE);
            const uint32_t bBmpCsum = ComputeBitmapChecksum(
                csumSeed, std::span<const uint8_t>(blockBitmap.data(), bBmpCsumLen));
            gd.bg_block_bitmap_csum_lo = static_cast<uint16_t>(bBmpCsum & 0xFFFFU);
            gd.bg_block_bitmap_csum_hi = static_cast<uint16_t>((bBmpCsum >> 16) & 0xFFFFU);

            // Build & write inode bitmap
            std::vector<uint8_t> inodeBitmap(BLK_SIZE, 0);
            if (g == 0) {
                for (uint32_t bit = 0; bit < usedInodesInGroup && bit < inodesPerGroup; ++bit) {
                    setBit(inodeBitmap, bit);
                }
            }
            for (uint32_t bit = inodesPerGroup; bit < BLK_SIZE * 8; ++bit) {
                setBit(inodeBitmap, bit);
            }
            if (!writeBlockAt(iBmpBlk, inodeBitmap.data())) return false;

            const size_t iBmpCsumLen = std::min<size_t>(inodesPerGroup / 8, BLK_SIZE);
            const uint32_t iBmpCsum = ComputeBitmapChecksum(
                csumSeed, std::span<const uint8_t>(inodeBitmap.data(), iBmpCsumLen));
            gd.bg_inode_bitmap_csum_lo = static_cast<uint16_t>(iBmpCsum & 0xFFFFU);
            gd.bg_inode_bitmap_csum_hi = static_cast<uint16_t>((iBmpCsum >> 16) & 0xFFFFU);

            gd.bg_checksum = ComputeGroupDescChecksum(csumSeed, g, gd, sizeof(Ext4GroupDesc));

            // Clear first inode table block in each group so stale data never masquerades as inodes
            if (!writeBlockAt(iTblBlk, zeroBlock.data())) return false;

            totalFreeBlocks += freeInGroup;
            totalFreeInodes += freeInodesInGroup;
        }

        const uint32_t nowSec = static_cast<uint32_t>(std::time(nullptr));

        Ext4SuperBlock sb{};
        sb.s_inodes_count = groupCount * inodesPerGroup;
        sb.s_blocks_count_lo = static_cast<uint32_t>(totalBlocks & 0xFFFFFFFFULL);
        sb.s_blocks_count_hi = static_cast<uint32_t>((totalBlocks >> 32) & 0xFFFFFFFFULL);
        sb.s_free_blocks_count_lo = static_cast<uint32_t>(totalFreeBlocks & 0xFFFFFFFFULL);
        sb.s_free_blocks_count_hi = static_cast<uint32_t>((totalFreeBlocks >> 32) & 0xFFFFFFFFULL);
        sb.s_free_inodes_count = static_cast<uint32_t>(totalFreeInodes);
        sb.s_first_data_block = 0; // For 4 KiB blocks
        sb.s_log_block_size = 2;   // 1024 << 2 = 4096
        sb.s_log_cluster_size = 2;
        sb.s_blocks_per_group = blocksPerGroup;
        sb.s_clusters_per_group = blocksPerGroup;
        sb.s_inodes_per_group = inodesPerGroup;
        sb.s_wtime = nowSec;
        sb.s_mkfs_time = nowSec;
        sb.s_lastcheck = nowSec;
        sb.s_magic = EXT4_SUPER_MAGIC;
        sb.s_state = EXT4_VALID_FS;
        sb.s_errors = 1;
        sb.s_minor_rev_level = 0;
        sb.s_creator_os = 0; // Linux
        sb.s_rev_level = 1;  // Dynamic
        sb.s_first_ino = 11; // Standard first user inode
        sb.s_inode_size = 256;
        sb.s_block_group_nr = 0;
        sb.s_desc_size = 64;
        sb.s_min_extra_isize = 32;
        sb.s_want_extra_isize = 32;
        sb.s_checksum_type = EXT4_CRC32C_CHKSUM;
        sb.s_feature_compat = EXT4_FEATURE_COMPAT_DIR_INDEX |
                              (enableJournal ? EXT4_FEATURE_COMPAT_HAS_JOURNAL : 0U);
        sb.s_feature_incompat = EXT4_FEATURE_INCOMPAT_FILETYPE |
                                EXT4_FEATURE_INCOMPAT_EXTENTS |
                                EXT4_FEATURE_INCOMPAT_64BIT;
        sb.s_feature_ro_compat = EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER |
                                 EXT4_FEATURE_RO_COMPAT_LARGE_FILE |
                                 EXT4_FEATURE_RO_COMPAT_METADATA_CSUM;
        sb.s_journal_inum = enableJournal ? EXT4_JOURNAL_INO : 0U;

        std::memcpy(sb.s_uuid, fsUuid, 16);
        // Note: s_journal_uuid is only populated for external journals (s_journal_inum == 0).
        // For internal journals (Inode 8), keep sb.s_journal_uuid zeroed per Linux ext4/e2fsck spec.

        const size_t copyLabelLen = std::min<size_t>(label.size(), sizeof(sb.s_volume_name) - 1);
        std::memset(sb.s_volume_name, 0, sizeof(sb.s_volume_name));
        if (copyLabelLen > 0) {
            std::memcpy(sb.s_volume_name, label.data(), copyLabelLen);
        }
        sb.s_checksum = ComputeSuperBlockChecksum(sb);

        // Write Primary Superblock (Block 0, offset 1024)
        std::vector<uint8_t> block0(BLK_SIZE, 0);
        std::memcpy(block0.data() + 1024, &sb, sizeof(sb));
        if (!writeBlockAt(0, block0.data())) return false;

        // Write Primary GDT (Blocks 1..gdtBlocks)
        std::vector<uint8_t> gdtBuf(static_cast<size_t>(gdtBlocks) * BLK_SIZE, 0);
        std::memcpy(gdtBuf.data(), gds.data(), gdtBytes);
        for (uint32_t b = 0; b < gdtBlocks; ++b) {
            if (!writeBlockAt(1ULL + b, gdtBuf.data() + static_cast<size_t>(b) * BLK_SIZE)) return false;
        }

        // Write Backup Superblocks (+ Backup GDTs for SPARSE_SUPER multi-group volumes)
        if (singleGroupTailBackup) {
            std::vector<uint8_t> bakBlock(BLK_SIZE, 0);
            Ext4SuperBlock bakSb = sb;
            bakSb.s_block_group_nr = 0;
            bakSb.s_checksum = ComputeSuperBlockChecksum(bakSb);
            std::memcpy(bakBlock.data(), &bakSb, sizeof(bakSb));
            if (!writeBlockAt(totalBlocks - 1, bakBlock.data())) return false;
        } else {
            for (uint32_t g = 1; g < groupCount; ++g) {
                if (!GroupHasSuperBlockBackup(g)) continue;
                const uint64_t groupStart = static_cast<uint64_t>(g) * blocksPerGroup;
                std::vector<uint8_t> bakBlock(BLK_SIZE, 0);
                Ext4SuperBlock bakSb = sb;
                bakSb.s_block_group_nr = static_cast<uint16_t>(g);
                bakSb.s_checksum = ComputeSuperBlockChecksum(bakSb);
                std::memcpy(bakBlock.data(), &bakSb, sizeof(bakSb));
                if (!writeBlockAt(groupStart, bakBlock.data())) return false;
                for (uint32_t b = 0; b < gdtBlocks; ++b) {
                    if (!writeBlockAt(groupStart + 1ULL + b,
                                      gdtBuf.data() + static_cast<size_t>(b) * BLK_SIZE)) {
                        return false;
                    }
                }
            }
        }

        // Group 0 Inode Table first block: Inode #2 (Root), Inode #8 (Journal), Inode #11 (README.txt)
        const std::string welcomeMsg =
            "Welcome to TitanExt on Windows NT!\r\nClean-room Ext4 storage engine and WinFsp user-mode filesystem driver.\r\n";

        std::vector<uint8_t> itableBlock(BLK_SIZE, 0);

        // Inode #2: Root Directory
        Ext4Inode rootInode{};
        rootInode.i_mode = EXT4_S_IFDIR | 0755;
        rootInode.i_links_count = 2; // ., ..
        rootInode.i_size_lo = BLK_SIZE;
        rootInode.i_atime = nowSec;
        rootInode.i_ctime = nowSec;
        rootInode.i_mtime = nowSec;
        rootInode.i_crtime = nowSec;
        rootInode.i_blocks_lo = BLK_SIZE / 512U;
        rootInode.i_flags = EXT4_EXTENTS_FL;
        rootInode.i_generation = 1;
        rootInode.i_extra_isize = 32;

        Ext4ExtentHeader rootHdr{};
        rootHdr.eh_magic = EXT4_EXT_MAGIC;
        rootHdr.eh_entries = 1;
        rootHdr.eh_max = 4;
        rootHdr.eh_depth = 0;
        rootHdr.eh_generation = 1;
        Ext4Extent rootExt{};
        rootExt.ee_block = 0;
        rootExt.ee_len = 1;
        rootExt.SetPhysicalBlock(rootDirBlockNum);
        std::memcpy(rootInode.i_block, &rootHdr, sizeof(rootHdr));
        std::memcpy(rootInode.i_block + sizeof(rootHdr), &rootExt, sizeof(rootExt));
        ApplyInodeChecksum(csumSeed, EXT4_ROOT_INO, rootInode, 256);
        std::memcpy(itableBlock.data() + (1ULL * 256), &rootInode, sizeof(rootInode));

        // Inode #8: JBD2 Journal Inode
        if (enableJournal) {
            Ext4Inode jnlInode{};
            jnlInode.i_mode = EXT4_S_IFREG | 0600;
            jnlInode.i_links_count = 1;
            jnlInode.i_size_lo = journalBlocks * BLK_SIZE;
            jnlInode.i_atime = nowSec;
            jnlInode.i_ctime = nowSec;
            jnlInode.i_mtime = nowSec;
            jnlInode.i_crtime = nowSec;
            jnlInode.i_blocks_lo = journalBlocks * (BLK_SIZE / 512U);
            jnlInode.i_flags = EXT4_EXTENTS_FL;
            jnlInode.i_generation = 1;
            jnlInode.i_extra_isize = 32;

            Ext4ExtentHeader jHdr{};
            jHdr.eh_magic = EXT4_EXT_MAGIC;
            jHdr.eh_entries = 1;
            jHdr.eh_max = 4;
            jHdr.eh_depth = 0;
            jHdr.eh_generation = 1;
            Ext4Extent jExt{};
            jExt.ee_block = 0;
            jExt.ee_len = static_cast<uint16_t>(journalBlocks);
            jExt.SetPhysicalBlock(journalStartBlock);
            std::memcpy(jnlInode.i_block, &jHdr, sizeof(jHdr));
            std::memcpy(jnlInode.i_block + sizeof(jHdr), &jExt, sizeof(jExt));
            ApplyInodeChecksum(csumSeed, EXT4_JOURNAL_INO, jnlInode, 256);
            std::memcpy(itableBlock.data() + ((EXT4_JOURNAL_INO - 1ULL) * 256), &jnlInode, sizeof(jnlInode));
        }

        // Inode #11: README.txt
        if (createReadme) {
            Ext4Inode readmeInode{};
            readmeInode.i_mode = EXT4_S_IFREG | 0644;
            readmeInode.i_links_count = 1;
            readmeInode.i_size_lo = static_cast<uint32_t>(welcomeMsg.size());
            readmeInode.i_atime = nowSec;
            readmeInode.i_ctime = nowSec;
            readmeInode.i_mtime = nowSec;
            readmeInode.i_crtime = nowSec;
            readmeInode.i_blocks_lo = BLK_SIZE / 512U;
            readmeInode.i_flags = EXT4_EXTENTS_FL;
            readmeInode.i_generation = 1;
            readmeInode.i_extra_isize = 32;

            Ext4ExtentHeader rHdr{};
            rHdr.eh_magic = EXT4_EXT_MAGIC;
            rHdr.eh_entries = 1;
            rHdr.eh_max = 4;
            rHdr.eh_depth = 0;
            rHdr.eh_generation = 1;
            Ext4Extent rExt{};
            rExt.ee_block = 0;
            rExt.ee_len = 1;
            rExt.SetPhysicalBlock(welcomeBlockNum);
            std::memcpy(readmeInode.i_block, &rHdr, sizeof(rHdr));
            std::memcpy(readmeInode.i_block + sizeof(rHdr), &rExt, sizeof(rExt));

            const uint32_t welcomeCrc = Crc32c::Calculate(
                std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(welcomeMsg.data()), welcomeMsg.size()));
            SetInodeDataCrc32c(readmeInode, 256, welcomeCrc);
            ApplyInodeChecksum(csumSeed, 11, readmeInode, 256);
            std::memcpy(itableBlock.data() + (10ULL * 256), &readmeInode, sizeof(readmeInode));
        }

        if (!writeBlockAt(bg0ItableStart, itableBlock.data())) return false;

        // Root Directory Data Block: '.', '..' [, 'README.txt'] + Ext4DirEntryTail CRC32C
        std::vector<uint8_t> rootDirBlock(BLK_SIZE, 0);
        const uint16_t usableDirBytes = static_cast<uint16_t>(BLK_SIZE - sizeof(Ext4DirEntryTail));

        auto writeDirEnt = [&](size_t off, uint32_t ino, uint16_t recLen, uint8_t ft, const char* name) {
            const uint8_t nameLen = static_cast<uint8_t>(std::strlen(name));
            std::memcpy(rootDirBlock.data() + off + 0, &ino, sizeof(ino));
            std::memcpy(rootDirBlock.data() + off + 4, &recLen, sizeof(recLen));
            rootDirBlock[off + 6] = nameLen;
            rootDirBlock[off + 7] = ft;
            std::memcpy(rootDirBlock.data() + off + 8, name, nameLen);
        };

        writeDirEnt(0, EXT4_ROOT_INO, 12, EXT4_FT_DIR, ".");
        if (createReadme) {
            writeDirEnt(12, EXT4_ROOT_INO, 12, EXT4_FT_DIR, "..");
            writeDirEnt(24, 11, static_cast<uint16_t>(usableDirBytes - 24), EXT4_FT_REG_FILE, "README.txt");
        } else {
            writeDirEnt(12, EXT4_ROOT_INO, static_cast<uint16_t>(usableDirBytes - 12), EXT4_FT_DIR, "..");
        }
        ApplyDirBlockTailChecksum(csumSeed, EXT4_ROOT_INO, rootInode.i_generation, rootDirBlock);
        if (!writeBlockAt(rootDirBlockNum, rootDirBlock.data())) return false;

        // README.txt Data Block
        if (createReadme) {
            std::vector<uint8_t> dataBlock(BLK_SIZE, 0);
            std::memcpy(dataBlock.data(), welcomeMsg.data(), welcomeMsg.size());
            if (!writeBlockAt(welcomeBlockNum, dataBlock.data())) return false;
        }

        // Format JBD2 Journal on-disk ring buffer
        if (enableJournal) {
            std::vector<uint64_t> jnlBlocks;
            jnlBlocks.reserve(journalBlocks);
            for (uint32_t i = 0; i < journalBlocks; ++i) {
                jnlBlocks.push_back(static_cast<uint64_t>(journalStartBlock) + i);
            }
            if (!Jbd2Journal::Format(*device, BLK_SIZE, jnlBlocks, jnlUuid)) {
                return false;
            }
        }

        return device->flush();
    }

    static bool FormatVolume(const std::string& path,
                             uint64_t sizeBytes,
                             const std::string& label = "Linux Volume") {
        if (sizeBytes < 16ULL * 1024 * 1024) {
            sizeBytes = 16ULL * 1024 * 1024;
        }
        auto dev = FileBlockDevice::CreateFresh(path, sizeBytes, 4096);
        if (!dev) return false;
        const bool ok = Format(dev, label, true, true);
        dev->close();
        return ok;
    }

    bool format(std::shared_ptr<IBlockDevice> device,
                const std::string& label = "Linux Volume",
                bool enableJournal = true,
                bool createReadme = true) {
        if (!Format(device, label, enableJournal, createReadme)) return false;
        return Mount(std::move(device), false);
    }

    bool Mount(std::shared_ptr<IBlockDevice> device, bool readOnly = false) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        CloseLocked();
        if (!device || !device->isOnline()) return false;

        device_ = std::move(device);
        filePath_ = device_->getDeviceName();
        readOnly_ = readOnly || device_->isReadOnly();
        totalBytes_ = device_->getTotalBytes();
        usedBackupSuperblock_ = false;
        backupSuperblockOffset_ = 0;
        lastJournalReplayReport_ = JournalReplayReport{};
        simulateCrashBeforeCheckpoint_ = false;
        uncheckpointedOverlay_.clear();

        if (!LoadSuperBlockLocked()) {
            CloseLocked();
            return false;
        }

        InitJournalLocked();

        // Automatically replay dirty JBD2 journal on read-write mount!
        if (!readOnly_ && journal_ && journal_->IsLoaded() && journal_->IsDirty()) {
            JournalReplayReport rep{};
            if (journal_->Replay(rep)) {
                lastJournalReplayReport_ = rep;
                // Reload superblock & GDT from freshly replayed disk
                if (!LoadSuperBlockLocked()) {
                    CloseLocked();
                    return false;
                }
                InitJournalLocked();
            }
        }

        return true;
    }

    bool mount(std::shared_ptr<IBlockDevice> device, bool readOnly = false) {
        return Mount(std::move(device), readOnly);
    }

    bool Open(const std::string& path, bool readOnly = true) {
        auto dev = FileBlockDevice::OpenExisting(path, readOnly, 4096);
        if (!dev) return false;
        return Mount(std::move(dev), readOnly);
    }

    void Close() {
        std::lock_guard<std::mutex> lock(ioMutex_);
        CloseLocked();
    }

    void unmount() { Close(); }

    bool Flush() {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOpen_ || !device_) return false;
        return device_->flush();
    }

    bool sync() { return Flush(); }

    // ========================================================================
    // Volume Inspection Accessors
    // ========================================================================

    [[nodiscard]] bool IsOpen() const noexcept { return isOpen_; }
    [[nodiscard]] bool isMounted() const noexcept { return isOpen_; }
    [[nodiscard]] bool IsReadOnly() const noexcept { return readOnly_; }
    [[nodiscard]] uint32_t BlockSize() const noexcept { return blockSize_; }
    [[nodiscard]] uint16_t InodeSize() const noexcept { return inodeSize_; }
    [[nodiscard]] uint64_t TotalBytes() const noexcept { return totalBytes_; }
    [[nodiscard]] uint64_t TotalBlocks() const noexcept { return totalBlocks_; }
    [[nodiscard]] uint64_t FreeBlocks() const noexcept {
        uint64_t f = sb_.s_free_blocks_count_lo;
        if (sb_.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
            f |= (static_cast<uint64_t>(sb_.s_free_blocks_count_hi) << 32);
        }
        return f;
    }
    [[nodiscard]] uint32_t FreeInodes() const noexcept { return sb_.s_free_inodes_count; }
    [[nodiscard]] const std::string& VolumeLabel() const noexcept { return label_; }
    [[nodiscard]] const std::string& FilePath() const noexcept { return filePath_; }
    [[nodiscard]] const Ext4SuperBlock& SuperBlock() const noexcept { return sb_; }
    [[nodiscard]] size_t BlockGroupCount() const noexcept { return groupDescriptors_.size(); }
    [[nodiscard]] bool HasMetadataCsum() const noexcept {
        return (sb_.s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM) != 0;
    }
    [[nodiscard]] bool HasJournal() const noexcept {
        return (sb_.s_feature_compat & EXT4_FEATURE_COMPAT_HAS_JOURNAL) != 0 && sb_.s_journal_inum != 0;
    }
    [[nodiscard]] bool UsedBackupSuperblock() const noexcept { return usedBackupSuperblock_; }
    [[nodiscard]] uint64_t BackupSuperblockOffset() const noexcept { return backupSuperblockOffset_; }
    [[nodiscard]] const JournalReplayReport& LastJournalReplayReport() const noexcept {
        return lastJournalReplayReport_;
    }
    [[nodiscard]] std::shared_ptr<IBlockDevice> Device() const noexcept { return device_; }

    void setSimulateCrashBeforeCheckpoint(bool enable) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        simulateCrashBeforeCheckpoint_ = enable;
        if (!enable) {
            uncheckpointedOverlay_.clear();
        }
    }

    bool isJournalDirty() {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!journal_ || !journal_->IsLoaded()) return false;
        bool dirty = false;
        if (!journal_->VerifyOnDisk(nullptr, &dirty)) return false;
        return dirty;
    }

    bool replayJournal(JournalReplayReport* outReport = nullptr) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOpen_ || readOnly_ || !journal_) return false;
        JournalReplayReport rep{};
        if (!journal_->Replay(rep)) return false;
        lastJournalReplayReport_ = rep;
        uncheckpointedOverlay_.clear();
        if (!LoadSuperBlockLocked()) return false;
        InitJournalLocked();
        if (outReport) *outReport = rep;
        return true;
    }

    // ========================================================================
    // Low-Level & Read Operations (Backed Directly by IBlockDevice)
    // ========================================================================

    bool ReadBytes(uint64_t offset, size_t size, void* outBuf) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ReadBytesLocked(offset, size, outBuf);
    }

    bool WriteBytes(uint64_t offset, size_t size, const void* inBuf) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return WriteBytesLocked(offset, size, inBuf);
    }

    bool ReadBlock(uint64_t blockIndex, std::vector<uint8_t>& outBlock) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ReadBlockLocked(blockIndex, outBlock);
    }

    bool ReadInode(uint32_t ino, Ext4Inode& outInode) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ReadInodeLocked(ino, outInode);
    }

    bool ResolveExtents(const Ext4Inode& inode, std::vector<FileExtentMapping>& outMappings) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ResolveExtentsLocked(inode, outMappings);
    }

    bool ReadFileData(const Ext4Inode& inode, uint64_t fileOffset, size_t size, std::vector<uint8_t>& outData) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ReadFileDataLocked(inode, fileOffset, size, outData);
    }

    bool ReadSymlinkTarget(const Ext4Inode& inode, std::string& outTarget) {
        outTarget.clear();
        if (!inode.IsSymlink()) return false;
        const uint64_t sz = inode.FileSize();
        if (sz > 65536) return false;
        std::vector<uint8_t> buf;
        if (!ReadFileData(inode, 0, static_cast<size_t>(sz), buf)) return false;
        outTarget.assign(reinterpret_cast<const char*>(buf.data()), buf.size());
        return true;
    }

    bool ReadDirectory(uint32_t dirIno, std::vector<DirEntryInfo>& outEntries) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ReadDirectoryLocked(dirIno, outEntries);
    }

    bool ResolvePath(const std::string& path, uint32_t& outIno) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return ResolvePathLocked(path, outIno);
    }

    // ========================================================================
    // High-Level Persistent Filesystem Operations (Direct On-Disk + JBD2)
    // ========================================================================

    bool exists(const std::string& path) {
        uint32_t ino = 0;
        return ResolvePath(path, ino);
    }

    bool stat(const std::string& path, Ext4Inode& outInode, uint32_t* outIno = nullptr) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        uint32_t ino = 0;
        if (!ResolvePathLocked(path, ino)) return false;
        if (!ReadInodeLocked(ino, outInode)) return false;
        if (outIno) *outIno = ino;
        return true;
    }

    bool listDirectory(const std::string& path, std::vector<DirEntryInfo>& outEntries) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        uint32_t ino = 0;
        if (!ResolvePathLocked(path, ino)) return false;
        return ReadDirectoryLocked(ino, outEntries);
    }

    bool readFile(const std::string& path, uint64_t offset, size_t size, std::vector<uint8_t>& outData) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        uint32_t ino = 0;
        if (!ResolvePathLocked(path, ino)) return false;
        Ext4Inode inode{};
        if (!ReadInodeLocked(ino, inode) || !inode.IsRegularFile()) return false;
        return ReadFileDataLocked(inode, offset, size, outData);
    }

    bool readFile(const std::string& path, std::vector<uint8_t>& outData) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        uint32_t ino = 0;
        if (!ResolvePathLocked(path, ino)) return false;
        Ext4Inode inode{};
        if (!ReadInodeLocked(ino, inode) || !inode.IsRegularFile()) return false;
        const uint64_t sz = inode.FileSize();
        if (sz > static_cast<uint64_t>((std::numeric_limits<size_t>::max)())) return false;
        return ReadFileDataLocked(inode, 0, static_cast<size_t>(sz), outData);
    }

    bool createFile(const std::string& path, uint16_t mode = 0644) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOpen_ || readOnly_) return false;

        uint32_t parentIno = 0;
        std::string leafName;
        if (!ResolveParentPathLocked(path, parentIno, leafName)) return false;

        uint32_t existingIno = 0;
        if (LookupInDirLocked(parentIno, leafName, existingIno)) return false;

        const Ext4SuperBlock savedSb = sb_;
        const auto savedGds = groupDescriptors_;
        MetadataTx tx;

        uint32_t newIno = 0;
        if (!CreateRegularFileInTxLocked(tx, parentIno, leafName, mode, newIno) ||
            !CommitTxLocked(tx)) {
            sb_ = savedSb;
            groupDescriptors_ = savedGds;
            return false;
        }
        return true;
    }

    bool mkdir(const std::string& path, uint16_t mode = 0755) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOpen_ || readOnly_) return false;

        uint32_t parentIno = 0;
        std::string leafName;
        if (!ResolveParentPathLocked(path, parentIno, leafName)) return false;

        uint32_t existingIno = 0;
        if (LookupInDirLocked(parentIno, leafName, existingIno)) return false;

        const Ext4SuperBlock savedSb = sb_;
        const auto savedGds = groupDescriptors_;
        MetadataTx tx;

        auto rollback = [&]() {
            sb_ = savedSb;
            groupDescriptors_ = savedGds;
            return false;
        };

        Ext4Inode parentInode{};
        if (!TxReadInodeLocked(tx, parentIno, parentInode) || !parentInode.IsDirectory()) {
            return rollback();
        }

        uint32_t newIno = 0;
        if (!AllocateInodeLocked(tx, true, newIno)) return rollback();

        uint64_t dirBlk = 0;
        if (!AllocateBlockLocked(tx, dirBlk)) return rollback();

        const uint32_t nowSec = static_cast<uint32_t>(std::time(nullptr));
        const uint32_t gen = NextGenerationLocked();

        Ext4Inode dirInode{};
        dirInode.i_mode = static_cast<uint16_t>(EXT4_S_IFDIR | (mode & 0777U));
        dirInode.i_links_count = 2; // '.' and '..'
        dirInode.i_size_lo = blockSize_;
        dirInode.i_atime = nowSec;
        dirInode.i_ctime = nowSec;
        dirInode.i_mtime = nowSec;
        dirInode.i_crtime = nowSec;
        dirInode.i_blocks_lo = blockSize_ / 512U;
        dirInode.i_flags = EXT4_EXTENTS_FL;
        dirInode.i_generation = gen;
        if (inodeSize_ >= sizeof(Ext4Inode)) {
            dirInode.i_extra_isize = 32;
        }

        Ext4ExtentHeader hdr{};
        hdr.eh_magic = EXT4_EXT_MAGIC;
        hdr.eh_entries = 1;
        hdr.eh_max = 4;
        hdr.eh_depth = 0;
        hdr.eh_generation = gen;
        Ext4Extent ext{};
        ext.ee_block = 0;
        ext.ee_len = 1;
        ext.SetPhysicalBlock(dirBlk);
        std::memcpy(dirInode.i_block, &hdr, sizeof(hdr));
        std::memcpy(dirInode.i_block + sizeof(hdr), &ext, sizeof(ext));

        // Initialize new directory block with '.' and '..' (+ Ext4DirEntryTail CRC32C)
        std::vector<uint8_t> blkBuf(blockSize_, 0);
        const uint16_t usable = static_cast<uint16_t>(
            HasMetadataCsum() ? (blockSize_ - sizeof(Ext4DirEntryTail)) : blockSize_);

        auto putEnt = [&](size_t off, uint32_t inoVal, uint16_t recLen, uint8_t ft, const char* nm) {
            const uint8_t nlen = static_cast<uint8_t>(std::strlen(nm));
            std::memcpy(blkBuf.data() + off + 0, &inoVal, sizeof(inoVal));
            std::memcpy(blkBuf.data() + off + 4, &recLen, sizeof(recLen));
            blkBuf[off + 6] = nlen;
            blkBuf[off + 7] = ft;
            std::memcpy(blkBuf.data() + off + 8, nm, nlen);
        };
        putEnt(0, newIno, 12, EXT4_FT_DIR, ".");
        putEnt(12, parentIno, static_cast<uint16_t>(usable - 12), EXT4_FT_DIR, "..");
        if (HasMetadataCsum()) {
            ApplyDirBlockTailChecksum(csumSeed_, newIno, dirInode.i_generation, blkBuf);
        }
        tx.stagedBlocks[dirBlk] = std::move(blkBuf);

        if (!TxWriteInodeLocked(tx, newIno, dirInode)) return rollback();
        if (!AddDirEntryInTxLocked(tx, parentIno, parentInode, leafName, newIno, EXT4_FT_DIR)) {
            return rollback();
        }
        parentInode.i_links_count++;
        parentInode.i_mtime = nowSec;
        parentInode.i_ctime = nowSec;
        if (!TxWriteInodeLocked(tx, parentIno, parentInode)) return rollback();

        if (!CommitTxLocked(tx)) return rollback();
        return true;
    }

    bool createDirectory(const std::string& path, uint16_t mode = 0755) {
        return mkdir(path, mode);
    }

    bool writeFile(const std::string& path,
                   uint64_t offset,
                   std::span<const uint8_t> data,
                   bool createIfMissing = true) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOpen_ || readOnly_) return false;

        uint32_t parentIno = 0;
        std::string leafName;
        if (!ResolveParentPathLocked(path, parentIno, leafName)) return false;

        const Ext4SuperBlock savedSb = sb_;
        const auto savedGds = groupDescriptors_;
        MetadataTx tx;

        auto rollback = [&]() {
            sb_ = savedSb;
            groupDescriptors_ = savedGds;
            return false;
        };

        uint32_t fileIno = 0;
        if (!LookupInDirLocked(parentIno, leafName, fileIno)) {
            if (!createIfMissing) return rollback();
            if (!CreateRegularFileInTxLocked(tx, parentIno, leafName, 0644, fileIno)) {
                return rollback();
            }
        }

        Ext4Inode inode{};
        if (!TxReadInodeLocked(tx, fileIno, inode) || !inode.IsRegularFile() || !inode.HasExtents()) {
            return rollback();
        }

        if (!WriteFileInTxLocked(tx, fileIno, inode, offset, data, false)) {
            return rollback();
        }

        if (!CommitTxLocked(tx)) return rollback();
        return true;
    }

    bool writeFile(const std::string& path, std::span<const uint8_t> data) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOpen_ || readOnly_) return false;

        uint32_t parentIno = 0;
        std::string leafName;
        if (!ResolveParentPathLocked(path, parentIno, leafName)) return false;

        const Ext4SuperBlock savedSb = sb_;
        const auto savedGds = groupDescriptors_;
        MetadataTx tx;

        auto rollback = [&]() {
            sb_ = savedSb;
            groupDescriptors_ = savedGds;
            return false;
        };

        uint32_t fileIno = 0;
        if (!LookupInDirLocked(parentIno, leafName, fileIno)) {
            if (!CreateRegularFileInTxLocked(tx, parentIno, leafName, 0644, fileIno)) {
                return rollback();
            }
        }

        Ext4Inode inode{};
        if (!TxReadInodeLocked(tx, fileIno, inode) || !inode.IsRegularFile() || !inode.HasExtents()) {
            return rollback();
        }

        if (!WriteFileInTxLocked(tx, fileIno, inode, 0, data, true)) {
            return rollback();
        }

        if (!CommitTxLocked(tx)) return rollback();
        return true;
    }

    bool writeFile(const std::string& path, const std::string& text) {
        return writeFile(path, std::span<const uint8_t>(
                                   reinterpret_cast<const uint8_t*>(text.data()), text.size()));
    }

    bool truncate(const std::string& path, uint64_t newSize) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOpen_ || readOnly_) return false;

        uint32_t fileIno = 0;
        if (!ResolvePathLocked(path, fileIno)) return false;

        const Ext4SuperBlock savedSb = sb_;
        const auto savedGds = groupDescriptors_;
        MetadataTx tx;

        auto rollback = [&]() {
            sb_ = savedSb;
            groupDescriptors_ = savedGds;
            return false;
        };

        Ext4Inode inode{};
        if (!TxReadInodeLocked(tx, fileIno, inode) || !inode.IsRegularFile() || !inode.HasExtents()) {
            return rollback();
        }

        if (!TruncateInTxLocked(tx, fileIno, inode, newSize)) {
            return rollback();
        }

        if (!CommitTxLocked(tx)) return rollback();
        return true;
    }

    bool deleteFile(const std::string& path) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOpen_ || readOnly_) return false;

        uint32_t parentIno = 0;
        std::string leafName;
        if (!ResolveParentPathLocked(path, parentIno, leafName)) return false;

        uint32_t targetIno = 0;
        if (!LookupInDirLocked(parentIno, leafName, targetIno)) return false;
        if (targetIno == EXT4_ROOT_INO || targetIno == EXT4_JOURNAL_INO) return false;

        const Ext4SuperBlock savedSb = sb_;
        const auto savedGds = groupDescriptors_;
        MetadataTx tx;

        auto rollback = [&]() {
            sb_ = savedSb;
            groupDescriptors_ = savedGds;
            return false;
        };

        Ext4Inode parentInode{};
        Ext4Inode targetInode{};
        if (!TxReadInodeLocked(tx, parentIno, parentInode) || !parentInode.IsDirectory()) return rollback();
        if (!TxReadInodeLocked(tx, targetIno, targetInode) || targetInode.IsDirectory()) return rollback();

        if (!RemoveDirEntryInTxLocked(tx, parentIno, parentInode, leafName)) return rollback();

        const uint32_t nowSec = static_cast<uint32_t>(std::time(nullptr));
        parentInode.i_mtime = nowSec;
        parentInode.i_ctime = nowSec;
        if (!TxWriteInodeLocked(tx, parentIno, parentInode)) return rollback();

        if (targetInode.i_links_count > 1) {
            targetInode.i_links_count--;
            targetInode.i_ctime = nowSec;
            if (!TxWriteInodeLocked(tx, targetIno, targetInode)) return rollback();
        } else {
            if (!FreeAllInodeBlocksInTxLocked(tx, targetInode)) return rollback();
            if (!FreeInodeLocked(tx, targetIno, false)) return rollback();
        }

        if (!CommitTxLocked(tx)) return rollback();
        return true;
    }

    bool unlink(const std::string& path) { return deleteFile(path); }

    bool rmdir(const std::string& path) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOpen_ || readOnly_) return false;

        uint32_t parentIno = 0;
        std::string leafName;
        if (!ResolveParentPathLocked(path, parentIno, leafName)) return false;

        uint32_t targetIno = 0;
        if (!LookupInDirLocked(parentIno, leafName, targetIno)) return false;
        if (targetIno == EXT4_ROOT_INO) return false;

        Ext4Inode checkInode{};
        if (!ReadInodeLocked(targetIno, checkInode) || !checkInode.IsDirectory()) return false;

        // Verify directory is empty (only '.' and '..')
        std::vector<DirEntryInfo> children;
        if (!ReadDirectoryLocked(targetIno, children)) return false;
        for (const auto& c : children) {
            if (c.name != "." && c.name != "..") return false;
        }

        const Ext4SuperBlock savedSb = sb_;
        const auto savedGds = groupDescriptors_;
        MetadataTx tx;

        auto rollback = [&]() {
            sb_ = savedSb;
            groupDescriptors_ = savedGds;
            return false;
        };

        Ext4Inode parentInode{};
        Ext4Inode targetInode{};
        if (!TxReadInodeLocked(tx, parentIno, parentInode) || !parentInode.IsDirectory()) return rollback();
        if (!TxReadInodeLocked(tx, targetIno, targetInode) || !targetInode.IsDirectory()) return rollback();

        if (!RemoveDirEntryInTxLocked(tx, parentIno, parentInode, leafName)) return rollback();

        const uint32_t nowSec = static_cast<uint32_t>(std::time(nullptr));
        if (parentInode.i_links_count > 2) {
            parentInode.i_links_count--;
        }
        parentInode.i_mtime = nowSec;
        parentInode.i_ctime = nowSec;
        if (!TxWriteInodeLocked(tx, parentIno, parentInode)) return rollback();

        if (!FreeAllInodeBlocksInTxLocked(tx, targetInode)) return rollback();
        if (!FreeInodeLocked(tx, targetIno, true)) return rollback();

        if (!CommitTxLocked(tx)) return rollback();
        return true;
    }

    bool removeDirectory(const std::string& path) { return rmdir(path); }

    bool rename(const std::string& oldPath, const std::string& newPath) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOpen_ || readOnly_) return false;

        uint32_t oldParentIno = 0;
        std::string oldName;
        if (!ResolveParentPathLocked(oldPath, oldParentIno, oldName)) return false;

        uint32_t newParentIno = 0;
        std::string newName;
        if (!ResolveParentPathLocked(newPath, newParentIno, newName)) return false;

        uint32_t srcIno = 0;
        if (!LookupInDirLocked(oldParentIno, oldName, srcIno)) return false;
        if (srcIno == EXT4_ROOT_INO || srcIno == EXT4_JOURNAL_INO) return false;

        if (oldParentIno == newParentIno && oldName == newName) {
            return true;
        }

        Ext4Inode srcCheck{};
        if (!ReadInodeLocked(srcIno, srcCheck)) return false;

        // Prevent moving a directory inside its own subtree
        if (srcCheck.IsDirectory() && oldParentIno != newParentIno) {
            uint32_t walk = newParentIno;
            std::unordered_set<uint32_t> seen;
            while (walk != 0 && seen.insert(walk).second) {
                if (walk == srcIno) return false;
                if (walk == EXT4_ROOT_INO) break;
                uint32_t up = 0;
                if (!LookupInDirLocked(walk, "..", up)) break;
                walk = up;
            }
        }

        uint32_t dstIno = 0;
        const bool dstExists = LookupInDirLocked(newParentIno, newName, dstIno);
        if (dstExists) {
            if (dstIno == srcIno) return true;
            if (dstIno == EXT4_ROOT_INO || dstIno == EXT4_JOURNAL_INO) return false;
            Ext4Inode dstCheck{};
            if (!ReadInodeLocked(dstIno, dstCheck)) return false;
            if (srcCheck.IsDirectory() != dstCheck.IsDirectory()) return false;
            if (dstCheck.IsDirectory()) {
                std::vector<DirEntryInfo> dstChildren;
                if (!ReadDirectoryLocked(dstIno, dstChildren)) return false;
                for (const auto& c : dstChildren) {
                    if (c.name != "." && c.name != "..") return false;
                }
            }
        }

        const Ext4SuperBlock savedSb = sb_;
        const auto savedGds = groupDescriptors_;
        MetadataTx tx;

        auto rollback = [&]() {
            sb_ = savedSb;
            groupDescriptors_ = savedGds;
            return false;
        };

        const uint32_t nowSec = static_cast<uint32_t>(std::time(nullptr));

        Ext4Inode srcInode{};
        if (!TxReadInodeLocked(tx, srcIno, srcInode)) return rollback();

        // Remove overwritten destination if present
        if (dstExists) {
            Ext4Inode dstParentInode{};
            Ext4Inode dstInode{};
            if (!TxReadInodeLocked(tx, newParentIno, dstParentInode)) return rollback();
            if (!TxReadInodeLocked(tx, dstIno, dstInode)) return rollback();

            if (!RemoveDirEntryInTxLocked(tx, newParentIno, dstParentInode, newName)) return rollback();
            if (dstInode.IsDirectory() && dstParentInode.i_links_count > 2) {
                dstParentInode.i_links_count--;
            }
            dstParentInode.i_mtime = nowSec;
            dstParentInode.i_ctime = nowSec;
            if (!TxWriteInodeLocked(tx, newParentIno, dstParentInode)) return rollback();

            if (dstInode.IsDirectory() || dstInode.i_links_count <= 1) {
                if (!FreeAllInodeBlocksInTxLocked(tx, dstInode)) return rollback();
                if (!FreeInodeLocked(tx, dstIno, dstInode.IsDirectory())) return rollback();
            } else {
                dstInode.i_links_count--;
                dstInode.i_ctime = nowSec;
                if (!TxWriteInodeLocked(tx, dstIno, dstInode)) return rollback();
            }
        }

        // Remove old name from old parent
        Ext4Inode oldParentInode{};
        if (!TxReadInodeLocked(tx, oldParentIno, oldParentInode)) return rollback();
        if (!RemoveDirEntryInTxLocked(tx, oldParentIno, oldParentInode, oldName)) return rollback();
        if (srcInode.IsDirectory() && oldParentIno != newParentIno && oldParentInode.i_links_count > 2) {
            oldParentInode.i_links_count--;
        }
        oldParentInode.i_mtime = nowSec;
        oldParentInode.i_ctime = nowSec;
        if (!TxWriteInodeLocked(tx, oldParentIno, oldParentInode)) return rollback();

        // Add new name to new parent (reload in case oldParentIno == newParentIno)
        Ext4Inode newParentInode{};
        if (!TxReadInodeLocked(tx, newParentIno, newParentInode)) return rollback();
        const uint8_t ft = ModeToExt4FileType(srcInode.i_mode);
        if (!AddDirEntryInTxLocked(tx, newParentIno, newParentInode, newName, srcIno, ft)) {
            return rollback();
        }
        if (srcInode.IsDirectory() && oldParentIno != newParentIno) {
            newParentInode.i_links_count++;
        }
        newParentInode.i_mtime = nowSec;
        newParentInode.i_ctime = nowSec;
        if (!TxWriteInodeLocked(tx, newParentIno, newParentInode)) return rollback();

        // If moving a directory across parents, update its '..' entry to point to newParentIno
        if (srcInode.IsDirectory() && oldParentIno != newParentIno) {
            if (!UpdateDotDotInTxLocked(tx, srcIno, srcInode, newParentIno)) return rollback();
        }

        srcInode.i_ctime = nowSec;
        if (!TxWriteInodeLocked(tx, srcIno, srcInode)) return rollback();

        if (!CommitTxLocked(tx)) return rollback();
        return true;
    }

    // ========================================================================
    // On-Disk Scrubber & Bit-Rot Fsck
    // ========================================================================

    bool CheckAndScrub(ScrubReport& report) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return CheckAndScrubLocked(report, false);
    }

    bool check(ScrubReport& report, bool repair = false) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return CheckAndScrubLocked(report, repair);
    }

    bool fsck(ScrubReport& report, bool repair = false) {
        return check(report, repair);
    }

private:
    static constexpr uint32_t MAX_EXTENT_DEPTH = 5;
    static constexpr size_t   MAX_EXTENTS_COUNT = 1048576;
    static constexpr uint64_t MAX_DIR_READ_SIZE = 16ULL * 1024 * 1024;
    static constexpr uint64_t MAX_GROUP_COUNT   = 1048576ULL;
    static constexpr uint64_t MAX_GDT_BYTES     = 64ULL * 1024 * 1024;

    struct MetadataTx {
        std::map<uint64_t, std::vector<uint8_t>> stagedBlocks;
    };

    void CloseLocked() {
        if (isOpen_ && !readOnly_ && !simulateCrashBeforeCheckpoint_ && !usedBackupSuperblock_ &&
            device_ && device_->isOnline()) {
            // Persist clean unmount state (EXT4_VALID_FS) to primary + backup superblocks
            sb_.s_state = EXT4_VALID_FS;
            sb_.s_wtime = static_cast<uint32_t>(std::time(nullptr));
            if (HasMetadataCsum()) {
                sb_.s_checksum = ComputeSuperBlockChecksum(sb_);
            }
            WriteSuperBlocksDirectLocked();
            device_->flush();
        }
        journal_.reset();
        device_.reset();
        isOpen_ = false;
        usedBackupSuperblock_ = false;
        backupSuperblockOffset_ = 0;
        simulateCrashBeforeCheckpoint_ = false;
        uncheckpointedOverlay_.clear();
        groupDescriptors_.clear();
    }

    uint32_t NextGenerationLocked() noexcept {
        if (genCounter_ == 0) {
            genCounter_ = static_cast<uint32_t>(std::time(nullptr)) ^ 0x5A3C91E7U;
        }
        return ++genCounter_;
    }

    bool ReadBytesLocked(uint64_t offset, size_t size, void* outBuf) {
        if (size == 0) return true;
        if (!outBuf || !device_) return false;

        // If crash simulation holds uncheckpointed metadata blocks, overlay them
        if (!uncheckpointedOverlay_.empty() && blockSize_ > 0) {
            auto* dst = static_cast<uint8_t*>(outBuf);
            size_t done = 0;
            while (done < size) {
                const uint64_t curOff = offset + done;
                const uint64_t blk = curOff / blockSize_;
                const size_t blkOff = static_cast<size_t>(curOff % blockSize_);
                const size_t chunk = std::min<size_t>(blockSize_ - blkOff, size - done);
                auto it = uncheckpointedOverlay_.find(blk);
                if (it != uncheckpointedOverlay_.end()) {
                    std::memcpy(dst + done, it->second.data() + blkOff, chunk);
                } else {
                    if (!device_->readBytes(curOff, chunk, dst + done)) return false;
                }
                done += chunk;
            }
            return true;
        }

        return device_->readBytes(offset, size, outBuf);
    }

    bool WriteBytesLocked(uint64_t offset, size_t size, const void* inBuf) {
        if (readOnly_ || !inBuf || size == 0 || !device_) return false;
        return device_->writeBytes(offset, size, inBuf);
    }

    bool ReadBlockLocked(uint64_t blockIndex, std::vector<uint8_t>& outBlock) {
        if (blockIndex >= totalBlocks_) return false;
        outBlock.resize(blockSize_);
        const uint64_t offset = blockIndex * static_cast<uint64_t>(blockSize_);
        return ReadBytesLocked(offset, blockSize_, outBlock.data());
    }

    bool ReadBlockRawDirectLocked(uint64_t blockIndex, std::vector<uint8_t>& outBlock) {
        if (!device_ || blockIndex >= totalBlocks_) return false;
        outBlock.resize(blockSize_);
        return device_->readBytes(blockIndex * static_cast<uint64_t>(blockSize_), blockSize_, outBlock.data());
    }

    bool TxPeekBlockLocked(const MetadataTx& tx, uint64_t blockIndex, std::vector<uint8_t>& outBlock) {
        auto it = tx.stagedBlocks.find(blockIndex);
        if (it != tx.stagedBlocks.end()) {
            outBlock = it->second;
            return true;
        }
        return ReadBlockLocked(blockIndex, outBlock);
    }

    std::vector<uint8_t>* TxEditBlockLocked(MetadataTx& tx, uint64_t blockIndex) {
        auto it = tx.stagedBlocks.find(blockIndex);
        if (it != tx.stagedBlocks.end()) {
            return &it->second;
        }
        std::vector<uint8_t> buf;
        if (!ReadBlockLocked(blockIndex, buf)) return nullptr;
        auto [insIt, inserted] = tx.stagedBlocks.emplace(blockIndex, std::move(buf));
        (void)inserted;
        return &insIt->second;
    }

    // ========================================================================
    // Superblock & Backup Superblock Loading / Validation
    // ========================================================================

    static bool ValidateSuperBlockStruct(const Ext4SuperBlock& sb,
                                         uint64_t deviceBytes,
                                         bool requireChecksumIfEnabled,
                                         uint32_t* outBlockSize = nullptr,
                                         uint16_t* outInodeSize = nullptr,
                                         uint64_t* outTotalBlocks = nullptr,
                                         uint32_t* outGroupCount = nullptr,
                                         size_t* outDescSize = nullptr) noexcept {
        if (sb.s_magic != EXT4_SUPER_MAGIC) return false;
        if (sb.s_log_block_size > 6) return false;

        const uint32_t blkSz = 1024U << sb.s_log_block_size;
        if (sb.s_blocks_per_group == 0 || sb.s_inodes_per_group == 0 || sb.s_inodes_count == 0) {
            return false;
        }
        // Each group's block and inode bitmaps are single-block bitmaps (max blkSz * 8 bits)
        if (sb.s_blocks_per_group > blkSz * 8U || sb.s_inodes_per_group > blkSz * 8U) {
            return false;
        }

        uint16_t inoSz = static_cast<uint16_t>(EXT4_GOOD_OLD_INODE_SIZE);
        if (sb.s_rev_level != 0) {
            const uint16_t sz = sb.s_inode_size;
            if (sz < EXT4_GOOD_OLD_INODE_SIZE || sz > blkSz || (sz & (sz - 1)) != 0) {
                return false;
            }
            inoSz = sz;
        }

        uint64_t totBlks = sb.s_blocks_count_lo;
        if (sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
            totBlks |= (static_cast<uint64_t>(sb.s_blocks_count_hi) << 32);
        }
        if (totBlks == 0 || sb.s_first_data_block >= totBlks) return false;

        if (deviceBytes > 0) {
            if (totBlks > deviceBytes / blkSz) return false;
        }

        const uint64_t effectiveBlocks = totBlks - sb.s_first_data_block;
        const uint64_t groupCount64 = ((effectiveBlocks - 1ULL) / sb.s_blocks_per_group) + 1ULL;
        if (groupCount64 == 0 || groupCount64 > MAX_GROUP_COUNT) return false;

        size_t descSz = 32;
        if (sb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
            descSz = (sb.s_desc_size == 0) ? 64 : sb.s_desc_size;
            if (descSz < 64 || descSz > 1024 || (descSz & (descSz - 1)) != 0) {
                return false;
            }
        }

        const uint64_t gdtSize64 = groupCount64 * descSz;
        if (gdtSize64 == 0 || gdtSize64 > MAX_GDT_BYTES) return false;

        if (requireChecksumIfEnabled &&
            (sb.s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM) != 0) {
            if (sb.s_checksum_type != EXT4_CRC32C_CHKSUM) return false;
            if (sb.s_checksum != ComputeSuperBlockChecksum(sb)) return false;
        }

        if (outBlockSize) *outBlockSize = blkSz;
        if (outInodeSize) *outInodeSize = inoSz;
        if (outTotalBlocks) *outTotalBlocks = totBlks;
        if (outGroupCount) *outGroupCount = static_cast<uint32_t>(groupCount64);
        if (outDescSize) *outDescSize = descSz;
        return true;
    }

    bool FindValidBackupSuperBlockLocked(Ext4SuperBlock& outBackupSb, uint64_t& outOffset) {
        if (!device_ || totalBytes_ < 2048) return false;

        std::vector<std::pair<uint64_t, bool>> candidates; // (byteOffset, requireMetadataCsum)

        // 1. Standard 4 KiB SPARSE_SUPER group backup locations (Groups 1, 3, 5, 7, 9, 25, 27, 49)
        static constexpr uint32_t kSparseGroups[] = {1, 3, 5, 7, 9, 25, 27, 49};
        for (uint32_t g : kSparseGroups) {
            const uint64_t off = static_cast<uint64_t>(g) * 32768ULL * 4096ULL;
            if (off + sizeof(Ext4SuperBlock) <= totalBytes_) {
                candidates.emplace_back(off, false);
            }
        }

        // 2. Single-group tail backup superblock (final 4 KiB block of device)
        if (totalBytes_ >= 4096ULL * 2ULL) {
            const uint64_t tailOff = ((totalBytes_ / 4096ULL) - 1ULL) * 4096ULL;
            candidates.emplace_back(tailOff, true);
        }

        // 3. Standard small-group / 1K / 2K backup offsets
        static constexpr uint64_t kOtherOffsets[] = {
            8192ULL * 4096ULL,
            8192ULL * 2048ULL,
            8192ULL * 1024ULL + 1024ULL,
            16384ULL * 2048ULL
        };
        for (uint64_t off : kOtherOffsets) {
            if (off + sizeof(Ext4SuperBlock) <= totalBytes_) {
                candidates.emplace_back(off, false);
            }
        }

        std::vector<uint8_t> rawBuf(sizeof(Ext4SuperBlock), 0);
        for (const auto& [off, requireCsumFlag] : candidates) {
            if (!device_->readBytes(off, sizeof(Ext4SuperBlock), rawBuf.data())) continue;
            Ext4SuperBlock cand{};
            std::memcpy(&cand, rawBuf.data(), sizeof(Ext4SuperBlock));
            if (requireCsumFlag && (cand.s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM) == 0) {
                continue;
            }
            if (ValidateSuperBlockStruct(cand, totalBytes_, true)) {
                outBackupSb = cand;
                outOffset = off;
                return true;
            }
        }
        return false;
    }

    bool LoadGdtFromOffsetLocked(uint64_t gdtOffset,
                                 uint32_t groupCount,
                                 size_t descSize,
                                 bool verifyChecksums,
                                 uint32_t seed,
                                 std::vector<Ext4GroupDesc>& outGds) {
        const size_t gdtSize = static_cast<size_t>(static_cast<uint64_t>(groupCount) * descSize);
        std::vector<uint8_t> gdtRaw(gdtSize, 0);
        if (!ReadBytesLocked(gdtOffset, gdtRaw.size(), gdtRaw.data())) {
            return false;
        }

        outGds.resize(groupCount);
        const size_t copyDescBytes = std::min<size_t>(descSize, sizeof(Ext4GroupDesc));
        for (uint32_t i = 0; i < groupCount; ++i) {
            std::memset(&outGds[i], 0, sizeof(Ext4GroupDesc));
            std::memcpy(&outGds[i], gdtRaw.data() + (static_cast<size_t>(i) * descSize), copyDescBytes);
            if (verifyChecksums) {
                const uint16_t expected = ComputeGroupDescChecksum(seed, i, outGds[i], descSize);
                if (outGds[i].bg_checksum != expected) {
                    return false;
                }
            }
        }
        return true;
    }

    bool LoadSuperBlockLocked() {
        std::vector<uint8_t> sbBuffer(sizeof(Ext4SuperBlock), 0);
        bool primaryValid = false;
        Ext4SuperBlock loadedSb{};
        uint32_t blkSz = 0;
        uint16_t inoSz = 0;
        uint64_t totBlks = 0;
        uint32_t groupCount = 0;
        size_t descSize = 32;

        if (ReadBytesLocked(1024, sizeof(Ext4SuperBlock), sbBuffer.data())) {
            std::memcpy(&loadedSb, sbBuffer.data(), sizeof(Ext4SuperBlock));
            primaryValid = ValidateSuperBlockStruct(
                loadedSb, totalBytes_, true, &blkSz, &inoSz, &totBlks, &groupCount, &descSize);
        }

        if (!primaryValid) {
            Ext4SuperBlock bakSb{};
            uint64_t bakOff = 0;
            if (!FindValidBackupSuperBlockLocked(bakSb, bakOff)) {
                return false;
            }
            if (!ValidateSuperBlockStruct(
                    bakSb, totalBytes_, true, &blkSz, &inoSz, &totBlks, &groupCount, &descSize)) {
                return false;
            }
            loadedSb = bakSb;
            usedBackupSuperblock_ = true;
            backupSuperblockOffset_ = bakOff;
        } else {
            usedBackupSuperblock_ = false;
            backupSuperblockOffset_ = 0;
        }

        sb_ = loadedSb;
        blockSize_ = blkSz;
        inodeSize_ = inoSz;
        totalBlocks_ = totBlks;
        descSize_ = descSize;
        if (totalBytes_ == 0) {
            totalBytes_ = totalBlocks_ * static_cast<uint64_t>(blockSize_);
        }

        csumSeed_ = ComputeUuidSeed(sb_);

        char labelBuf[17]{};
        std::memcpy(labelBuf, sb_.s_volume_name, 16);
        label_ = labelBuf;
        if (label_.empty()) label_ = "Linux Volume";

        const uint64_t gdtBlock = (blockSize_ == 1024) ? 2 : 1;
        const uint64_t primaryGdtOffset = gdtBlock * static_cast<uint64_t>(blockSize_);

        // Load primary GDT; if corrupted and we mounted from a multi-group backup, try backup GDT
        const bool verifyGdt = HasMetadataCsum();
        if (!LoadGdtFromOffsetLocked(primaryGdtOffset, groupCount, descSize_, verifyGdt, csumSeed_, groupDescriptors_)) {
            bool recoveredGdt = false;
            if (usedBackupSuperblock_ && sb_.s_block_group_nr > 0) {
                const uint64_t bakGdtOffset = backupSuperblockOffset_ + static_cast<uint64_t>(blockSize_);
                recoveredGdt = LoadGdtFromOffsetLocked(
                    bakGdtOffset, groupCount, descSize_, verifyGdt, csumSeed_, groupDescriptors_);
            }
            if (!recoveredGdt) {
                // Allow opening volumes whose GDT checksum is damaged so check()/fsck() can inspect them
                if (!LoadGdtFromOffsetLocked(primaryGdtOffset, groupCount, descSize_, false, csumSeed_, groupDescriptors_)) {
                    return false;
                }
            }
        }

        isOpen_ = true;
        return true;
    }

    void InitJournalLocked() {
        journal_.reset();
        if (!isOpen_ || !HasJournal()) return;

        Ext4Inode jnlInode{};
        if (!ReadInodeLocked(sb_.s_journal_inum, jnlInode)) return;

        std::vector<FileExtentMapping> maps;
        if (!jnlInode.HasExtents() || !ResolveExtentsLocked(jnlInode, maps) || maps.empty()) return;

        std::vector<uint64_t> physBlocks;
        const uint64_t totalJnlBlks = jnlInode.FileSize() / blockSize_;
        for (const auto& m : maps) {
            if (m.unwritten) continue;
            for (uint16_t i = 0; i < m.blockCount; ++i) {
                if (m.physicalBlock + i >= totalBlocks_) return;
                physBlocks.push_back(m.physicalBlock + i);
                if (totalJnlBlks > 0 && physBlocks.size() >= totalJnlBlks) break;
            }
            if (totalJnlBlks > 0 && physBlocks.size() >= totalJnlBlks) break;
        }

        if (physBlocks.size() < 4) return;
        auto jnl = std::make_unique<Jbd2Journal>(device_, blockSize_, std::move(physBlocks));
        if (jnl->Load()) {
            journal_ = std::move(jnl);
        }
    }

    // ========================================================================
    // Direct Superblock & Tx Staging Helpers
    // ========================================================================

    bool WriteSuperBlocksDirectLocked() {
        if (!device_ || readOnly_) return false;

        Ext4SuperBlock primarySb = sb_;
        primarySb.s_block_group_nr = 0;
        if (HasMetadataCsum()) {
            primarySb.s_checksum = ComputeSuperBlockChecksum(primarySb);
        }
        sb_ = primarySb;

        if (!device_->writeBytes(1024, sizeof(Ext4SuperBlock), &primarySb)) return false;

        const uint32_t groupCount = static_cast<uint32_t>(groupDescriptors_.size());
        if (groupCount == 1 && HasMetadataCsum()) {
            // Check if tail backup superblock block is allocated before updating it
            std::vector<uint8_t> tailBlk(blockSize_, 0);
            if (device_->readBytes((totalBlocks_ - 1) * static_cast<uint64_t>(blockSize_), blockSize_, tailBlk.data())) {
                Ext4SuperBlock existing{};
                std::memcpy(&existing, tailBlk.data(), sizeof(existing));
                if (existing.s_magic == EXT4_SUPER_MAGIC) {
                    std::memcpy(tailBlk.data(), &primarySb, sizeof(primarySb));
                    device_->writeBytes((totalBlocks_ - 1) * static_cast<uint64_t>(blockSize_), blockSize_, tailBlk.data());
                }
            }
        } else if (groupCount > 1) {
            for (uint32_t g = 1; g < groupCount; ++g) {
                if (!GroupHasSuperBlockBackup(sb_, g)) continue;
                const uint64_t blkNum = static_cast<uint64_t>(sb_.s_first_data_block) +
                                        static_cast<uint64_t>(g) * sb_.s_blocks_per_group;
                if (blkNum >= totalBlocks_) continue;
                Ext4SuperBlock bak = primarySb;
                bak.s_block_group_nr = static_cast<uint16_t>(g);
                if (HasMetadataCsum()) {
                    bak.s_checksum = ComputeSuperBlockChecksum(bak);
                }
                std::vector<uint8_t> blkBuf(blockSize_, 0);
                std::memcpy(blkBuf.data(), &bak, sizeof(bak));
                device_->writeBytes(blkNum * static_cast<uint64_t>(blockSize_), blockSize_, blkBuf.data());
            }
        }
        return true;
    }

    bool TxStageSuperBlocksLocked(MetadataTx& tx) {
        sb_.s_block_group_nr = 0;
        sb_.s_wtime = static_cast<uint32_t>(std::time(nullptr));
        if (HasMetadataCsum()) {
            sb_.s_checksum = ComputeSuperBlockChecksum(sb_);
        }

        const uint64_t primarySbBlk = (blockSize_ == 1024) ? 1ULL : 0ULL;
        const size_t primarySbOff = (blockSize_ == 1024) ? 0U : 1024U;
        auto* blk0 = TxEditBlockLocked(tx, primarySbBlk);
        if (!blk0) return false;
        std::memcpy(blk0->data() + primarySbOff, &sb_, sizeof(sb_));

        const uint32_t groupCount = static_cast<uint32_t>(groupDescriptors_.size());
        if (groupCount == 1 && HasMetadataCsum()) {
            std::vector<uint8_t> tailPeek;
            if (TxPeekBlockLocked(tx, totalBlocks_ - 1, tailPeek)) {
                Ext4SuperBlock existing{};
                std::memcpy(&existing, tailPeek.data(), sizeof(existing));
                if (existing.s_magic == EXT4_SUPER_MAGIC) {
                    auto* tailBlk = TxEditBlockLocked(tx, totalBlocks_ - 1);
                    if (tailBlk) {
                        std::memcpy(tailBlk->data(), &sb_, sizeof(sb_));
                    }
                }
            }
        } else if (groupCount > 1) {
            for (uint32_t g = 1; g < groupCount; ++g) {
                if (!GroupHasSuperBlockBackup(sb_, g)) continue;
                const uint64_t bakBlk = static_cast<uint64_t>(sb_.s_first_data_block) +
                                        static_cast<uint64_t>(g) * sb_.s_blocks_per_group;
                if (bakBlk >= totalBlocks_) continue;
                Ext4SuperBlock bak = sb_;
                bak.s_block_group_nr = static_cast<uint16_t>(g);
                if (HasMetadataCsum()) {
                    bak.s_checksum = ComputeSuperBlockChecksum(bak);
                }
                auto* dst = TxEditBlockLocked(tx, bakBlk);
                if (dst) {
                    std::memcpy(dst->data(), &bak, sizeof(bak));
                }
            }
        }
        return true;
    }

    bool CommitTxLocked(MetadataTx& tx) {
        if (!TxStageSuperBlocksLocked(tx)) return false;

        if (journal_ && journal_->IsLoaded()) {
            if (!journal_->CommitBlocks(tx.stagedBlocks, !simulateCrashBeforeCheckpoint_)) {
                return false;
            }
            if (simulateCrashBeforeCheckpoint_) {
                for (const auto& [blk, buf] : tx.stagedBlocks) {
                    uncheckpointedOverlay_[blk] = buf;
                }
            }
            return true;
        }

        // Non-journaled fallback (ext2): write directly to IBlockDevice and flush
        for (const auto& [blk, buf] : tx.stagedBlocks) {
            if (!device_->writeBytes(blk * static_cast<uint64_t>(blockSize_), blockSize_, buf.data())) {
                return false;
            }
        }
        return device_->flush();
    }

    // ========================================================================
    // Block Group, Bitmap, and Inode Table Mutation Helpers
    // ========================================================================

    uint64_t GroupBlockBitmapBlock(uint32_t group) const noexcept {
        const auto& gd = groupDescriptors_[group];
        uint64_t b = gd.bg_block_bitmap_lo;
        if (sb_.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
            b |= (static_cast<uint64_t>(gd.bg_block_bitmap_hi) << 32);
        }
        return b;
    }

    uint64_t GroupInodeBitmapBlock(uint32_t group) const noexcept {
        const auto& gd = groupDescriptors_[group];
        uint64_t b = gd.bg_inode_bitmap_lo;
        if (sb_.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
            b |= (static_cast<uint64_t>(gd.bg_inode_bitmap_hi) << 32);
        }
        return b;
    }

    uint64_t GroupInodeTableBlock(uint32_t group) const noexcept {
        const auto& gd = groupDescriptors_[group];
        uint64_t b = gd.bg_inode_table_lo;
        if (sb_.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
            b |= (static_cast<uint64_t>(gd.bg_inode_table_hi) << 32);
        }
        return b;
    }

    uint32_t GroupFreeBlocks(const Ext4GroupDesc& gd) const noexcept {
        uint32_t f = gd.bg_free_blocks_count_lo;
        if (sb_.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
            f |= (static_cast<uint32_t>(gd.bg_free_blocks_count_hi) << 16);
        }
        return f;
    }

    void SetGroupFreeBlocks(Ext4GroupDesc& gd, uint32_t count) const noexcept {
        gd.bg_free_blocks_count_lo = static_cast<uint16_t>(count & 0xFFFFU);
        if (sb_.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
            gd.bg_free_blocks_count_hi = static_cast<uint16_t>((count >> 16) & 0xFFFFU);
        }
    }

    uint32_t GroupFreeInodes(const Ext4GroupDesc& gd) const noexcept {
        uint32_t f = gd.bg_free_inodes_count_lo;
        if (sb_.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
            f |= (static_cast<uint32_t>(gd.bg_free_inodes_count_hi) << 16);
        }
        return f;
    }

    void SetGroupFreeInodes(Ext4GroupDesc& gd, uint32_t count) const noexcept {
        gd.bg_free_inodes_count_lo = static_cast<uint16_t>(count & 0xFFFFU);
        if (sb_.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
            gd.bg_free_inodes_count_hi = static_cast<uint16_t>((count >> 16) & 0xFFFFU);
        }
    }

    void AdjustSuperBlockFreeBlocks(int64_t delta) noexcept {
        uint64_t cur = sb_.s_free_blocks_count_lo;
        if (sb_.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
            cur |= (static_cast<uint64_t>(sb_.s_free_blocks_count_hi) << 32);
        }
        if (delta < 0) {
            const uint64_t sub = static_cast<uint64_t>(-delta);
            cur = (cur > sub) ? (cur - sub) : 0ULL;
        } else {
            cur += static_cast<uint64_t>(delta);
        }
        sb_.s_free_blocks_count_lo = static_cast<uint32_t>(cur & 0xFFFFFFFFULL);
        if (sb_.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
            sb_.s_free_blocks_count_hi = static_cast<uint32_t>((cur >> 32) & 0xFFFFFFFFULL);
        }
    }

    bool TxWriteGroupDescLocked(MetadataTx& tx, uint32_t group) {
        if (group >= groupDescriptors_.size()) return false;
        auto& gd = groupDescriptors_[group];
        if (HasMetadataCsum()) {
            gd.bg_checksum = ComputeGroupDescChecksum(csumSeed_, group, gd, descSize_);
        }

        const uint64_t gdtStartBlk = (blockSize_ == 1024) ? 2ULL : 1ULL;
        const uint64_t byteInGdt = static_cast<uint64_t>(group) * descSize_;
        const uint64_t blkOff = byteInGdt / blockSize_;
        const size_t inBlkOff = static_cast<size_t>(byteInGdt % blockSize_);
        const size_t copyBytes = std::min<size_t>(descSize_, sizeof(Ext4GroupDesc));

        auto* gdtBlk = TxEditBlockLocked(tx, gdtStartBlk + blkOff);
        if (!gdtBlk) return false;
        std::memcpy(gdtBlk->data() + inBlkOff, &gd, copyBytes);

        // Keep multi-group backup GDT copies synchronized (respecting SPARSE_SUPER & SPARSE_SUPER2)
        const uint32_t groupCount = static_cast<uint32_t>(groupDescriptors_.size());
        if (groupCount > 1) {
            for (uint32_t g = 1; g < groupCount; ++g) {
                if (!GroupHasSuperBlockBackup(sb_, g)) continue;
                const uint64_t bakGdtBlk = static_cast<uint64_t>(sb_.s_first_data_block) +
                                           static_cast<uint64_t>(g) * sb_.s_blocks_per_group +
                                           1ULL + blkOff;
                if (bakGdtBlk >= totalBlocks_) continue;
                auto* bakDst = TxEditBlockLocked(tx, bakGdtBlk);
                if (bakDst) {
                    std::memcpy(bakDst->data() + inBlkOff, &gd, copyBytes);
                }
            }
        }
        return true;
    }

    bool AllocateBlockLocked(MetadataTx& tx, uint64_t& outPhysBlock, uint32_t preferredGroup = 0) {
        const uint32_t groupCount = static_cast<uint32_t>(groupDescriptors_.size());
        if (groupCount == 0) return false;

        for (uint32_t step = 0; step < groupCount; ++step) {
            const uint32_t g = (preferredGroup + step) % groupCount;
            auto& gd = groupDescriptors_[g];
            const uint32_t freeInGrp = GroupFreeBlocks(gd);
            if (freeInGrp == 0) continue;

            const uint64_t groupStart = static_cast<uint64_t>(sb_.s_first_data_block) +
                                        static_cast<uint64_t>(g) * sb_.s_blocks_per_group;
            const uint32_t blocksInGroup = static_cast<uint32_t>(
                std::min<uint64_t>(sb_.s_blocks_per_group, totalBlocks_ - groupStart));
            const uint64_t bmpBlk = GroupBlockBitmapBlock(g);

            std::vector<uint8_t> bmpPeek;
            if ((gd.bg_flags & EXT4_BG_BLOCK_UNINIT) != 0) {
                bmpPeek.assign(blockSize_, 0);
                for (uint32_t bit = blocksInGroup; bit < blockSize_ * 8U; ++bit) {
                    bmpPeek[bit / 8U] |= static_cast<uint8_t>(1U << (bit % 8U));
                }
            } else if (!TxPeekBlockLocked(tx, bmpBlk, bmpPeek)) {
                continue;
            }

            for (uint32_t bit = 0; bit < blocksInGroup; ++bit) {
                const size_t byteIdx = bit / 8;
                if (byteIdx >= bmpPeek.size()) break;
                const uint8_t mask = static_cast<uint8_t>(1U << (bit % 8));
                if ((bmpPeek[byteIdx] & mask) == 0) {
                    auto* bmp = TxEditBlockLocked(tx, bmpBlk);
                    if (!bmp) return false;
                    if ((gd.bg_flags & EXT4_BG_BLOCK_UNINIT) != 0) {
                        *bmp = bmpPeek;
                        gd.bg_flags &= static_cast<uint16_t>(~EXT4_BG_BLOCK_UNINIT);
                    }
                    (*bmp)[byteIdx] |= mask;

                    if (HasMetadataCsum()) {
                        const size_t csumLen = std::min<size_t>(sb_.s_blocks_per_group / 8, blockSize_);
                        const uint32_t bmpCsum = ComputeBitmapChecksum(
                            csumSeed_, std::span<const uint8_t>(bmp->data(), csumLen));
                        gd.bg_block_bitmap_csum_lo = static_cast<uint16_t>(bmpCsum & 0xFFFFU);
                        if (sb_.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
                            gd.bg_block_bitmap_csum_hi = static_cast<uint16_t>((bmpCsum >> 16) & 0xFFFFU);
                        }
                    }

                    SetGroupFreeBlocks(gd, freeInGrp - 1);
                    AdjustSuperBlockFreeBlocks(-1);
                    if (!TxWriteGroupDescLocked(tx, g)) return false;

                    outPhysBlock = groupStart + bit;
                    return true;
                }
            }
        }
        return false;
    }

    bool FreeBlockLocked(MetadataTx& tx, uint64_t physBlock) {
        if (physBlock < sb_.s_first_data_block || physBlock >= totalBlocks_) return false;
        const uint64_t rel = physBlock - sb_.s_first_data_block;
        const uint32_t g = static_cast<uint32_t>(rel / sb_.s_blocks_per_group);
        const uint32_t bit = static_cast<uint32_t>(rel % sb_.s_blocks_per_group);
        if (g >= groupDescriptors_.size()) return false;

        const uint64_t bmpBlk = GroupBlockBitmapBlock(g);
        auto* bmp = TxEditBlockLocked(tx, bmpBlk);
        if (!bmp) return false;

        const size_t byteIdx = bit / 8;
        const uint8_t mask = static_cast<uint8_t>(1U << (bit % 8));
        if (byteIdx >= bmp->size()) return false;
        if (((*bmp)[byteIdx] & mask) == 0) {
            return true; // Already free
        }

        (*bmp)[byteIdx] &= static_cast<uint8_t>(~mask);
        auto& gd = groupDescriptors_[g];

        if (HasMetadataCsum()) {
            const size_t csumLen = std::min<size_t>(sb_.s_blocks_per_group / 8, blockSize_);
            const uint32_t bmpCsum = ComputeBitmapChecksum(
                csumSeed_, std::span<const uint8_t>(bmp->data(), csumLen));
            gd.bg_block_bitmap_csum_lo = static_cast<uint16_t>(bmpCsum & 0xFFFFU);
            if (sb_.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
                gd.bg_block_bitmap_csum_hi = static_cast<uint16_t>((bmpCsum >> 16) & 0xFFFFU);
            }
        }

        SetGroupFreeBlocks(gd, GroupFreeBlocks(gd) + 1);
        AdjustSuperBlockFreeBlocks(+1);
        return TxWriteGroupDescLocked(tx, g);
    }

    bool AllocateInodeLocked(MetadataTx& tx, bool isDir, uint32_t& outIno) {
        const uint32_t groupCount = static_cast<uint32_t>(groupDescriptors_.size());
        for (uint32_t g = 0; g < groupCount; ++g) {
            auto& gd = groupDescriptors_[g];
            const uint32_t freeInodes = GroupFreeInodes(gd);
            if (freeInodes == 0) continue;

            const uint64_t bmpBlk = GroupInodeBitmapBlock(g);
            std::vector<uint8_t> bmpPeek;
            if ((gd.bg_flags & EXT4_BG_INODE_UNINIT) != 0) {
                bmpPeek.assign(blockSize_, 0);
                for (uint32_t bit = sb_.s_inodes_per_group; bit < blockSize_ * 8U; ++bit) {
                    bmpPeek[bit / 8U] |= static_cast<uint8_t>(1U << (bit % 8U));
                }
            } else if (!TxPeekBlockLocked(tx, bmpBlk, bmpPeek)) {
                continue;
            }

            const uint32_t startBit = (g == 0 && sb_.s_first_ino > 1) ? (sb_.s_first_ino - 1) : 0U;
            for (uint32_t bit = startBit; bit < sb_.s_inodes_per_group; ++bit) {
                const size_t byteIdx = bit / 8;
                if (byteIdx >= bmpPeek.size()) break;
                const uint8_t mask = static_cast<uint8_t>(1U << (bit % 8));
                if ((bmpPeek[byteIdx] & mask) == 0) {
                    auto* bmp = TxEditBlockLocked(tx, bmpBlk);
                    if (!bmp) return false;
                    if ((gd.bg_flags & EXT4_BG_INODE_UNINIT) != 0) {
                        *bmp = bmpPeek;
                        gd.bg_flags &= static_cast<uint16_t>(~EXT4_BG_INODE_UNINIT);
                    }
                    (*bmp)[byteIdx] |= mask;

                    if (HasMetadataCsum()) {
                        const size_t csumLen = std::min<size_t>(sb_.s_inodes_per_group / 8, blockSize_);
                        const uint32_t bmpCsum = ComputeBitmapChecksum(
                            csumSeed_, std::span<const uint8_t>(bmp->data(), csumLen));
                        gd.bg_inode_bitmap_csum_lo = static_cast<uint16_t>(bmpCsum & 0xFFFFU);
                        if (sb_.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
                            gd.bg_inode_bitmap_csum_hi = static_cast<uint16_t>((bmpCsum >> 16) & 0xFFFFU);
                        }
                    }

                    SetGroupFreeInodes(gd, freeInodes - 1);
                    if (isDir) {
                        uint32_t dirs = gd.bg_used_dirs_count_lo |
                                        ((sb_.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT)
                                             ? (static_cast<uint32_t>(gd.bg_used_dirs_count_hi) << 16)
                                             : 0U);
                        dirs++;
                        gd.bg_used_dirs_count_lo = static_cast<uint16_t>(dirs & 0xFFFFU);
                        if (sb_.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
                            gd.bg_used_dirs_count_hi = static_cast<uint16_t>((dirs >> 16) & 0xFFFFU);
                        }
                    }
                    if (sb_.s_free_inodes_count > 0) sb_.s_free_inodes_count--;
                    if (!TxWriteGroupDescLocked(tx, g)) return false;

                    outIno = g * sb_.s_inodes_per_group + bit + 1;
                    return true;
                }
            }
        }
        return false;
    }

    bool FreeInodeLocked(MetadataTx& tx, uint32_t ino, bool wasDir) {
        if (ino == 0 || ino > sb_.s_inodes_count || sb_.s_inodes_per_group == 0) return false;
        const uint32_t g = (ino - 1) / sb_.s_inodes_per_group;
        const uint32_t bit = (ino - 1) % sb_.s_inodes_per_group;
        if (g >= groupDescriptors_.size()) return false;

        // Zero inode slot on disk
        Ext4Inode zeroInode{};
        zeroInode.i_dtime = static_cast<uint32_t>(std::time(nullptr));
        const uint64_t itblBlk = GroupInodeTableBlock(g);
        const uint64_t byteOffInTable = static_cast<uint64_t>(bit) * inodeSize_;
        const uint64_t targetBlk = itblBlk + (byteOffInTable / blockSize_);
        const size_t offInBlk = static_cast<size_t>(byteOffInTable % blockSize_);
        if (auto* blkBuf = TxEditBlockLocked(tx, targetBlk)) {
            std::memset(blkBuf->data() + offInBlk, 0, inodeSize_);
            std::memcpy(blkBuf->data() + offInBlk, &zeroInode, std::min<size_t>(inodeSize_, sizeof(Ext4Inode)));
        }

        const uint64_t bmpBlk = GroupInodeBitmapBlock(g);
        auto* bmp = TxEditBlockLocked(tx, bmpBlk);
        if (!bmp) return false;
        const size_t byteIdx = bit / 8;
        const uint8_t mask = static_cast<uint8_t>(1U << (bit % 8));
        if (byteIdx >= bmp->size() || ((*bmp)[byteIdx] & mask) == 0) return true;

        (*bmp)[byteIdx] &= static_cast<uint8_t>(~mask);
        auto& gd = groupDescriptors_[g];

        if (HasMetadataCsum()) {
            const size_t csumLen = std::min<size_t>(sb_.s_inodes_per_group / 8, blockSize_);
            const uint32_t bmpCsum = ComputeBitmapChecksum(
                csumSeed_, std::span<const uint8_t>(bmp->data(), csumLen));
            gd.bg_inode_bitmap_csum_lo = static_cast<uint16_t>(bmpCsum & 0xFFFFU);
            if (sb_.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
                gd.bg_inode_bitmap_csum_hi = static_cast<uint16_t>((bmpCsum >> 16) & 0xFFFFU);
            }
        }

        SetGroupFreeInodes(gd, GroupFreeInodes(gd) + 1);
        if (wasDir) {
            uint32_t dirs = gd.bg_used_dirs_count_lo |
                            ((sb_.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT)
                                 ? (static_cast<uint32_t>(gd.bg_used_dirs_count_hi) << 16)
                                 : 0U);
            if (dirs > 0) dirs--;
            gd.bg_used_dirs_count_lo = static_cast<uint16_t>(dirs & 0xFFFFU);
            if (sb_.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
                gd.bg_used_dirs_count_hi = static_cast<uint16_t>((dirs >> 16) & 0xFFFFU);
            }
        }
        sb_.s_free_inodes_count++;
        return TxWriteGroupDescLocked(tx, g);
    }

    bool ReadInodeLocked(uint32_t ino, Ext4Inode& outInode) {
        std::memset(&outInode, 0, sizeof(Ext4Inode));
        if (!isOpen_ || ino == 0 || ino > sb_.s_inodes_count || sb_.s_inodes_per_group == 0) {
            return false;
        }

        const uint32_t group = (ino - 1) / sb_.s_inodes_per_group;
        const uint32_t index = (ino - 1) % sb_.s_inodes_per_group;
        if (group >= groupDescriptors_.size()) return false;

        const uint64_t inodeTableBlock = GroupInodeTableBlock(group);
        if (inodeTableBlock == 0 || inodeTableBlock >= totalBlocks_) return false;

        const uint64_t byteOffset = (inodeTableBlock * static_cast<uint64_t>(blockSize_)) +
                                    (static_cast<uint64_t>(index) * static_cast<uint64_t>(inodeSize_));
        std::vector<uint8_t> inodeRaw(inodeSize_, 0);
        if (!ReadBytesLocked(byteOffset, inodeSize_, inodeRaw.data())) {
            return false;
        }

        std::memcpy(&outInode, inodeRaw.data(), std::min<size_t>(inodeSize_, sizeof(Ext4Inode)));
        return true;
    }

    bool TxReadInodeLocked(const MetadataTx& tx, uint32_t ino, Ext4Inode& outInode) {
        std::memset(&outInode, 0, sizeof(Ext4Inode));
        if (!isOpen_ || ino == 0 || ino > sb_.s_inodes_count || sb_.s_inodes_per_group == 0) {
            return false;
        }
        const uint32_t group = (ino - 1) / sb_.s_inodes_per_group;
        const uint32_t index = (ino - 1) % sb_.s_inodes_per_group;
        if (group >= groupDescriptors_.size()) return false;

        const uint64_t itblBlk = GroupInodeTableBlock(group);
        const uint64_t byteOffInTable = static_cast<uint64_t>(index) * inodeSize_;
        const uint64_t targetBlk = itblBlk + (byteOffInTable / blockSize_);
        const size_t offInBlk = static_cast<size_t>(byteOffInTable % blockSize_);

        std::vector<uint8_t> blkBuf;
        if (!TxPeekBlockLocked(tx, targetBlk, blkBuf)) return false;
        if (offInBlk + inodeSize_ > blkBuf.size()) return false;
        std::memcpy(&outInode, blkBuf.data() + offInBlk, std::min<size_t>(inodeSize_, sizeof(Ext4Inode)));
        return true;
    }

    bool TxWriteInodeLocked(MetadataTx& tx, uint32_t ino, Ext4Inode& inode) {
        if (!isOpen_ || ino == 0 || ino > sb_.s_inodes_count || sb_.s_inodes_per_group == 0) {
            return false;
        }
        const uint32_t group = (ino - 1) / sb_.s_inodes_per_group;
        const uint32_t index = (ino - 1) % sb_.s_inodes_per_group;
        if (group >= groupDescriptors_.size()) return false;

        const uint64_t itblBlk = GroupInodeTableBlock(group);
        const uint64_t byteOffInTable = static_cast<uint64_t>(index) * inodeSize_;
        const uint64_t targetBlk = itblBlk + (byteOffInTable / blockSize_);
        const size_t offInBlk = static_cast<size_t>(byteOffInTable % blockSize_);

        auto* blkBuf = TxEditBlockLocked(tx, targetBlk);
        if (!blkBuf || offInBlk + inodeSize_ > blkBuf->size()) return false;
        if (HasMetadataCsum() && inodeSize_ > EXT4_GOOD_OLD_INODE_SIZE && inode.i_extra_isize < 32) {
            inode.i_extra_isize = 32;
        }
        std::memset(blkBuf->data() + offInBlk, 0, inodeSize_);
        std::memcpy(blkBuf->data() + offInBlk, &inode, std::min<size_t>(inodeSize_, sizeof(Ext4Inode)));
        if (HasMetadataCsum()) {
            const uint32_t crc = ComputeInodeChecksum(csumSeed_, ino, blkBuf->data() + offInBlk, inodeSize_);
            inode.i_checksum_lo = static_cast<uint16_t>(crc & 0xFFFFU);
            std::memcpy(blkBuf->data() + offInBlk + offsetof(Ext4Inode, i_checksum_lo),
                        &inode.i_checksum_lo, sizeof(inode.i_checksum_lo));
            if (inodeSize_ > EXT4_GOOD_OLD_INODE_SIZE &&
                static_cast<size_t>(EXT4_GOOD_OLD_INODE_SIZE) + inode.i_extra_isize >=
                    offsetof(Ext4Inode, i_checksum_hi) + 2) {
                inode.i_checksum_hi = static_cast<uint16_t>((crc >> 16) & 0xFFFFU);
                std::memcpy(blkBuf->data() + offInBlk + offsetof(Ext4Inode, i_checksum_hi),
                            &inode.i_checksum_hi, sizeof(inode.i_checksum_hi));
            }
        }
        return true;
    }

    // ========================================================================
    // Extent Tree Traversal, Mutation (Depth 0 & Depth 1 External), & Freeing
    // ========================================================================

    bool ResolveExtentsLocked(const Ext4Inode& inode, std::vector<FileExtentMapping>& outMappings) {
        return ResolveExtentsExLocked(nullptr, inode, outMappings, nullptr, false, 0, nullptr);
    }

    bool ResolveExtentsExLocked(const MetadataTx* tx,
                                const Ext4Inode& inode,
                                std::vector<FileExtentMapping>& outMappings,
                                std::vector<uint64_t>* outExternalTreeBlocks,
                                bool verifyExternalCsums,
                                uint32_t inoForCsum,
                                uint64_t* outCsumErrors) {
        outMappings.clear();
        if (outExternalTreeBlocks) outExternalTreeBlocks->clear();
        if (!inode.HasExtents()) return false;

        Ext4ExtentHeader hdr{};
        std::memcpy(&hdr, inode.i_block, sizeof(hdr));
        if (hdr.eh_magic != EXT4_EXT_MAGIC || hdr.eh_depth > MAX_EXTENT_DEPTH) return false;

        constexpr size_t maxInlineEntries =
            (sizeof(inode.i_block) - sizeof(Ext4ExtentHeader)) / sizeof(Ext4Extent);
        std::unordered_set<uint64_t> visitedTreeBlocks;
        return TraverseExtentTreeExLocked(tx, inode.i_block, sizeof(inode.i_block), maxInlineEntries,
                                          hdr.eh_depth, outMappings, outExternalTreeBlocks,
                                          visitedTreeBlocks, verifyExternalCsums, inoForCsum,
                                          inode.i_generation, outCsumErrors);
    }

    bool TraverseExtentTreeExLocked(const MetadataTx* tx,
                                    const uint8_t* nodeBuf,
                                    size_t nodeLen,
                                    size_t maxEntries,
                                    uint16_t expectedDepth,
                                    std::vector<FileExtentMapping>& outMappings,
                                    std::vector<uint64_t>* outExternalTreeBlocks,
                                    std::unordered_set<uint64_t>& visitedTreeBlocks,
                                    bool verifyExternalCsums,
                                    uint32_t inoForCsum,
                                    uint32_t genForCsum,
                                    uint64_t* outCsumErrors) {
        if (!nodeBuf || nodeLen < sizeof(Ext4ExtentHeader)) return false;
        Ext4ExtentHeader hdr{};
        std::memcpy(&hdr, nodeBuf, sizeof(hdr));
        if (hdr.eh_magic != EXT4_EXT_MAGIC) return false;
        if (hdr.eh_depth != expectedDepth || hdr.eh_depth > MAX_EXTENT_DEPTH) return false;
        if (hdr.eh_entries > maxEntries) return false;

        if (hdr.eh_depth == 0) {
            for (uint16_t i = 0; i < hdr.eh_entries; ++i) {
                if (outMappings.size() >= MAX_EXTENTS_COUNT) return false;
                Ext4Extent ext{};
                std::memcpy(&ext, nodeBuf + sizeof(Ext4ExtentHeader) + static_cast<size_t>(i) * sizeof(Ext4Extent),
                            sizeof(ext));
                FileExtentMapping m;
                m.logicalBlock = ext.ee_block;
                if (ext.ee_len > 32768) {
                    m.blockCount = static_cast<uint16_t>(ext.ee_len - 32768);
                    m.unwritten = true;
                } else {
                    m.blockCount = ext.ee_len;
                    m.unwritten = false;
                }
                m.physicalBlock = ext.PhysicalBlock();
                if (m.blockCount > 0) {
                    if (totalBlocks_ > 0 &&
                        (m.physicalBlock >= totalBlocks_ || m.blockCount > totalBlocks_ - m.physicalBlock)) {
                        return false;
                    }
                    outMappings.push_back(m);
                }
            }
            return true;
        }

        const size_t tailBytes = HasMetadataCsum() ? sizeof(Ext4ExtentTail) : 0;
        const size_t maxExternalEntries =
            (blockSize_ > sizeof(Ext4ExtentHeader) + tailBytes)
                ? ((blockSize_ - sizeof(Ext4ExtentHeader) - tailBytes) / sizeof(Ext4Extent))
                : 0;

        for (uint16_t i = 0; i < hdr.eh_entries; ++i) {
            Ext4ExtentIdx idx{};
            std::memcpy(&idx, nodeBuf + sizeof(Ext4ExtentHeader) + static_cast<size_t>(i) * sizeof(Ext4ExtentIdx),
                        sizeof(idx));
            const uint64_t childBlkNum = idx.LeafBlock();
            if (childBlkNum == 0 || (totalBlocks_ > 0 && childBlkNum >= totalBlocks_)) {
                return false;
            }
            if (!visitedTreeBlocks.insert(childBlkNum).second) {
                return false; // Duplicate or cyclic extent tree block reference
            }
            if (outExternalTreeBlocks) {
                outExternalTreeBlocks->push_back(childBlkNum);
            }

            std::vector<uint8_t> childBlock;
            const bool okRead = tx ? TxPeekBlockLocked(*tx, childBlkNum, childBlock)
                                   : ReadBlockLocked(childBlkNum, childBlock);
            if (!okRead) return false;

            if (verifyExternalCsums && HasMetadataCsum()) {
                if (!VerifyExtentBlockTailChecksum(csumSeed_, inoForCsum, genForCsum, childBlock)) {
                    if (outCsumErrors) (*outCsumErrors)++;
                }
            }

            if (!TraverseExtentTreeExLocked(tx, childBlock.data(), childBlock.size(), maxExternalEntries,
                                            static_cast<uint16_t>(expectedDepth - 1), outMappings,
                                            outExternalTreeBlocks, visitedTreeBlocks, verifyExternalCsums,
                                            inoForCsum, genForCsum, outCsumErrors)) {
                return false;
            }
        }
        return true;
    }

    static bool LookupExtentLogicalBlock(const std::vector<FileExtentMapping>& extents,
                                         uint32_t logicalBlock,
                                         uint64_t& outPhys,
                                         bool& outUnwritten) noexcept {
        if (extents.empty()) return false;
        auto it = std::upper_bound(
            extents.begin(), extents.end(), logicalBlock,
            [](uint32_t target, const FileExtentMapping& m) noexcept {
                return target < m.logicalBlock;
            });
        if (it == extents.begin()) return false;
        --it;
        const uint64_t mEnd = static_cast<uint64_t>(it->logicalBlock) + it->blockCount;
        if (logicalBlock >= it->logicalBlock && logicalBlock < mEnd) {
            outPhys = it->physicalBlock + (logicalBlock - it->logicalBlock);
            outUnwritten = it->unwritten;
            return true;
        }
        return false;
    }

    static void InsertExtentBlockMapping(std::vector<FileExtentMapping>& extents,
                                         uint32_t logicalBlock,
                                         uint64_t physBlock) {
        // Fast path: coalesce directly onto the last extent
        if (!extents.empty()) {
            auto& back = extents.back();
            if (!back.unwritten &&
                static_cast<uint64_t>(back.logicalBlock) + back.blockCount == logicalBlock &&
                back.physicalBlock + back.blockCount == physBlock &&
                back.blockCount < 32768) {
                back.blockCount++;
                return;
            }
            if (static_cast<uint64_t>(back.logicalBlock) + back.blockCount <= logicalBlock) {
                FileExtentMapping m;
                m.logicalBlock = logicalBlock;
                m.physicalBlock = physBlock;
                m.blockCount = 1;
                m.unwritten = false;
                extents.push_back(m);
                return;
            }
        }

        // General path: split any overlapping extent (e.g. unwritten extent conversion) and insert sorted
        std::vector<FileExtentMapping> rebuilt;
        rebuilt.reserve(extents.size() + 2);
        bool inserted = false;

        auto pushCoalesced = [&](const FileExtentMapping& item) {
            if (item.blockCount == 0) return;
            if (!rebuilt.empty()) {
                auto& b = rebuilt.back();
                if (b.unwritten == item.unwritten &&
                    static_cast<uint64_t>(b.logicalBlock) + b.blockCount == item.logicalBlock &&
                    b.physicalBlock + b.blockCount == item.physicalBlock &&
                    static_cast<uint32_t>(b.blockCount) + item.blockCount <= 32768U) {
                    b.blockCount = static_cast<uint16_t>(b.blockCount + item.blockCount);
                    return;
                }
            }
            rebuilt.push_back(item);
        };

        FileExtentMapping newItem{logicalBlock, physBlock, 1, false};
        for (const auto& m : extents) {
            const uint64_t mEnd = static_cast<uint64_t>(m.logicalBlock) + m.blockCount;
            if (mEnd <= logicalBlock) {
                pushCoalesced(m);
            } else if (m.logicalBlock > logicalBlock) {
                if (!inserted) {
                    pushCoalesced(newItem);
                    inserted = true;
                }
                pushCoalesced(m);
            } else {
                // m overlaps logicalBlock
                if (m.logicalBlock < logicalBlock) {
                    FileExtentMapping left = m;
                    left.blockCount = static_cast<uint16_t>(logicalBlock - m.logicalBlock);
                    pushCoalesced(left);
                }
                if (!inserted) {
                    pushCoalesced(newItem);
                    inserted = true;
                }
                if (logicalBlock + 1ULL < mEnd) {
                    FileExtentMapping right = m;
                    const uint32_t shift = (logicalBlock + 1U) - m.logicalBlock;
                    right.logicalBlock = logicalBlock + 1U;
                    right.physicalBlock = m.physicalBlock + shift;
                    right.blockCount = static_cast<uint16_t>(mEnd - (logicalBlock + 1ULL));
                    pushCoalesced(right);
                }
            }
        }
        if (!inserted) {
            pushCoalesced(newItem);
        }
        extents = std::move(rebuilt);
    }

    bool WriteExtentTreeInTxLocked(MetadataTx& tx,
                                   uint32_t ino,
                                   Ext4Inode& inode,
                                   const std::vector<FileExtentMapping>& extents,
                                   const std::vector<uint64_t>& oldExternalBlocks) {
        std::memset(inode.i_block, 0, sizeof(inode.i_block));
        inode.i_flags |= EXT4_EXTENTS_FL;

        uint64_t totalDataBlocks = 0;
        for (const auto& m : extents) {
            totalDataBlocks += m.blockCount;
        }

        // Depth 0 (inline inside 60-byte i_block, <= 4 extents)
        if (extents.size() <= 4) {
            for (uint64_t oldBlk : oldExternalBlocks) {
                if (!FreeBlockLocked(tx, oldBlk)) return false;
            }
            Ext4ExtentHeader hdr{};
            hdr.eh_magic = EXT4_EXT_MAGIC;
            hdr.eh_entries = static_cast<uint16_t>(extents.size());
            hdr.eh_max = 4;
            hdr.eh_depth = 0;
            hdr.eh_generation = inode.i_generation;
            std::memcpy(inode.i_block, &hdr, sizeof(hdr));

            for (size_t i = 0; i < extents.size(); ++i) {
                Ext4Extent e{};
                e.ee_block = extents[i].logicalBlock;
                e.ee_len = extents[i].unwritten
                               ? static_cast<uint16_t>(extents[i].blockCount + 32768U)
                               : extents[i].blockCount;
                e.SetPhysicalBlock(extents[i].physicalBlock);
                std::memcpy(inode.i_block + sizeof(Ext4ExtentHeader) + i * sizeof(Ext4Extent), &e, sizeof(e));
            }

            const uint64_t sectors = totalDataBlocks * (blockSize_ / 512U);
            inode.i_blocks_lo = static_cast<uint32_t>(sectors & 0xFFFFFFFFULL);
            inode.i_osd2_blocks_high = static_cast<uint16_t>((sectors >> 32) & 0xFFFFU);
            return true;
        }

        // Multi-level external extent tree (eh_depth >= 1, bottom-up up to MAX_EXTENT_DEPTH)
        const size_t tailBytes = HasMetadataCsum() ? sizeof(Ext4ExtentTail) : 0;
        const size_t maxPerNode = (blockSize_ - sizeof(Ext4ExtentHeader) - tailBytes) / sizeof(Ext4Extent);
        if (maxPerNode == 0) return false;

        size_t reuseIdx = 0;
        std::vector<uint64_t> usedExternalBlocks;
        auto acquireExternalBlock = [&](uint64_t& outBlk) -> bool {
            if (reuseIdx < oldExternalBlocks.size()) {
                outBlk = oldExternalBlocks[reuseIdx++];
            } else {
                if (!AllocateBlockLocked(tx, outBlk)) return false;
            }
            usedExternalBlocks.push_back(outBlk);
            return true;
        };

        struct LevelRef {
            uint32_t firstLogical{0};
            uint64_t physBlock{0};
        };

        // Level 0: pack all extents into leaf extent blocks (eh_depth = 0)
        std::vector<LevelRef> currentLevel;
        const size_t numLeaves = (extents.size() + maxPerNode - 1) / maxPerNode;
        currentLevel.reserve(numLeaves);

        size_t cursor = 0;
        for (size_t l = 0; l < numLeaves; ++l) {
            uint64_t leafBlk = 0;
            if (!acquireExternalBlock(leafBlk)) return false;

            const size_t count = std::min<size_t>(maxPerNode, extents.size() - cursor);
            std::vector<uint8_t> leafBuf(blockSize_, 0);

            Ext4ExtentHeader lHdr{};
            lHdr.eh_magic = EXT4_EXT_MAGIC;
            lHdr.eh_entries = static_cast<uint16_t>(count);
            lHdr.eh_max = static_cast<uint16_t>(maxPerNode);
            lHdr.eh_depth = 0;
            lHdr.eh_generation = inode.i_generation;
            std::memcpy(leafBuf.data(), &lHdr, sizeof(lHdr));

            for (size_t i = 0; i < count; ++i) {
                const auto& m = extents[cursor + i];
                Ext4Extent e{};
                e.ee_block = m.logicalBlock;
                e.ee_len = m.unwritten ? static_cast<uint16_t>(m.blockCount + 32768U) : m.blockCount;
                e.SetPhysicalBlock(m.physicalBlock);
                std::memcpy(leafBuf.data() + sizeof(Ext4ExtentHeader) + i * sizeof(Ext4Extent), &e, sizeof(e));
            }

            if (HasMetadataCsum()) {
                ApplyExtentBlockTailChecksum(csumSeed_, ino, inode.i_generation, leafBuf);
            }
            tx.stagedBlocks[leafBlk] = std::move(leafBuf);

            currentLevel.push_back({extents[cursor].logicalBlock, leafBlk});
            cursor += count;
        }

        // Build internal index levels (eh_depth = 1, 2, ...) until <= 4 root entries remain
        uint16_t nodeDepth = 0;
        while (currentLevel.size() > 4) {
            nodeDepth++;
            if (static_cast<uint32_t>(nodeDepth) + 1U > MAX_EXTENT_DEPTH) {
                return false;
            }
            const size_t numParents = (currentLevel.size() + maxPerNode - 1) / maxPerNode;
            std::vector<LevelRef> nextLevel;
            nextLevel.reserve(numParents);

            size_t lvlCursor = 0;
            for (size_t p = 0; p < numParents; ++p) {
                uint64_t idxBlk = 0;
                if (!acquireExternalBlock(idxBlk)) return false;

                const size_t count = std::min<size_t>(maxPerNode, currentLevel.size() - lvlCursor);
                std::vector<uint8_t> idxBuf(blockSize_, 0);

                Ext4ExtentHeader iHdr{};
                iHdr.eh_magic = EXT4_EXT_MAGIC;
                iHdr.eh_entries = static_cast<uint16_t>(count);
                iHdr.eh_max = static_cast<uint16_t>(maxPerNode);
                iHdr.eh_depth = nodeDepth;
                iHdr.eh_generation = inode.i_generation;
                std::memcpy(idxBuf.data(), &iHdr, sizeof(iHdr));

                for (size_t i = 0; i < count; ++i) {
                    Ext4ExtentIdx idx{};
                    idx.ei_block = currentLevel[lvlCursor + i].firstLogical;
                    idx.SetLeafBlock(currentLevel[lvlCursor + i].physBlock);
                    std::memcpy(idxBuf.data() + sizeof(Ext4ExtentHeader) + i * sizeof(Ext4ExtentIdx),
                                &idx, sizeof(idx));
                }

                if (HasMetadataCsum()) {
                    ApplyExtentBlockTailChecksum(csumSeed_, ino, inode.i_generation, idxBuf);
                }
                tx.stagedBlocks[idxBlk] = std::move(idxBuf);

                nextLevel.push_back({currentLevel[lvlCursor].firstLogical, idxBlk});
                lvlCursor += count;
            }
            currentLevel = std::move(nextLevel);
        }

        // Reclaim any leftover external extent blocks when tree shrank
        for (size_t l = reuseIdx; l < oldExternalBlocks.size(); ++l) {
            if (!FreeBlockLocked(tx, oldExternalBlocks[l])) return false;
        }

        Ext4ExtentHeader rootHdr{};
        rootHdr.eh_magic = EXT4_EXT_MAGIC;
        rootHdr.eh_entries = static_cast<uint16_t>(currentLevel.size());
        rootHdr.eh_max = 4;
        rootHdr.eh_depth = static_cast<uint16_t>(nodeDepth + 1U);
        rootHdr.eh_generation = inode.i_generation;
        std::memcpy(inode.i_block, &rootHdr, sizeof(rootHdr));

        for (size_t i = 0; i < currentLevel.size(); ++i) {
            Ext4ExtentIdx idx{};
            idx.ei_block = currentLevel[i].firstLogical;
            idx.SetLeafBlock(currentLevel[i].physBlock);
            std::memcpy(inode.i_block + sizeof(Ext4ExtentHeader) + i * sizeof(Ext4ExtentIdx), &idx, sizeof(idx));
        }

        const uint64_t sectors = (totalDataBlocks + usedExternalBlocks.size()) * (blockSize_ / 512U);
        inode.i_blocks_lo = static_cast<uint32_t>(sectors & 0xFFFFFFFFULL);
        inode.i_osd2_blocks_high = static_cast<uint16_t>((sectors >> 32) & 0xFFFFU);
        return true;
    }

    bool FreeAllInodeBlocksInTxLocked(MetadataTx& tx, const Ext4Inode& inode) {
        if (!inode.HasExtents()) return true;
        std::vector<FileExtentMapping> extents;
        std::vector<uint64_t> extBlocks;
        if (!ResolveExtentsExLocked(&tx, inode, extents, &extBlocks, false, 0, nullptr)) {
            return false;
        }
        for (const auto& m : extents) {
            for (uint16_t i = 0; i < m.blockCount; ++i) {
                if (!FreeBlockLocked(tx, m.physicalBlock + i)) return false;
            }
        }
        for (uint64_t extBlk : extBlocks) {
            if (!FreeBlockLocked(tx, extBlk)) return false;
        }
        return true;
    }

    // ========================================================================
    // File Creation, Data Writing, Data CRC32C, and Truncation Helpers
    // ========================================================================

    uint32_t ComputeFileDataCrc32cLocked(const std::vector<FileExtentMapping>& extents, uint64_t fileSize) {
        if (fileSize == 0) {
            return Crc32c::Calculate(std::span<const uint8_t>{});
        }
        uint32_t crc = 0xFFFFFFFFU;
        uint64_t remaining = fileSize;
        uint32_t logicalBlk = 0;
        std::vector<uint8_t> blkBuf(blockSize_, 0);
        const std::vector<uint8_t> zeroBuf(blockSize_, 0);

        while (remaining > 0) {
            const size_t chunk = static_cast<size_t>(std::min<uint64_t>(blockSize_, remaining));
            uint64_t phys = 0;
            bool unwritten = false;
            if (LookupExtentLogicalBlock(extents, logicalBlk, phys, unwritten) && !unwritten && phys != 0) {
                if (device_->readBytes(phys * static_cast<uint64_t>(blockSize_), blockSize_, blkBuf.data())) {
                    crc = Crc32c::UpdateRaw(crc, std::span<const uint8_t>(blkBuf.data(), chunk));
                } else {
                    crc = Crc32c::UpdateRaw(crc, std::span<const uint8_t>(zeroBuf.data(), chunk));
                }
            } else {
                crc = Crc32c::UpdateRaw(crc, std::span<const uint8_t>(zeroBuf.data(), chunk));
            }
            remaining -= chunk;
            logicalBlk++;
        }
        return crc ^ 0xFFFFFFFFU;
    }

    bool CreateRegularFileInTxLocked(MetadataTx& tx,
                                     uint32_t parentIno,
                                     const std::string& leafName,
                                     uint16_t mode,
                                     uint32_t& outNewIno) {
        Ext4Inode parentInode{};
        if (!TxReadInodeLocked(tx, parentIno, parentInode) || !parentInode.IsDirectory()) {
            return false;
        }

        uint32_t newIno = 0;
        if (!AllocateInodeLocked(tx, false, newIno)) return false;

        const uint32_t nowSec = static_cast<uint32_t>(std::time(nullptr));
        const uint32_t gen = NextGenerationLocked();

        Ext4Inode inode{};
        inode.i_mode = static_cast<uint16_t>(EXT4_S_IFREG | (mode & 0777U));
        inode.i_links_count = 1;
        inode.i_size_lo = 0;
        inode.i_atime = nowSec;
        inode.i_ctime = nowSec;
        inode.i_mtime = nowSec;
        inode.i_crtime = nowSec;
        inode.i_blocks_lo = 0;
        inode.i_flags = EXT4_EXTENTS_FL;
        inode.i_generation = gen;
        if (inodeSize_ >= sizeof(Ext4Inode)) {
            inode.i_extra_isize = 32;
        }

        Ext4ExtentHeader hdr{};
        hdr.eh_magic = EXT4_EXT_MAGIC;
        hdr.eh_entries = 0;
        hdr.eh_max = 4;
        hdr.eh_depth = 0;
        hdr.eh_generation = gen;
        std::memcpy(inode.i_block, &hdr, sizeof(hdr));

        SetInodeDataCrc32c(inode, inodeSize_, Crc32c::Calculate(std::span<const uint8_t>{}));

        if (!TxWriteInodeLocked(tx, newIno, inode)) return false;
        if (!AddDirEntryInTxLocked(tx, parentIno, parentInode, leafName, newIno, EXT4_FT_REG_FILE)) {
            return false;
        }
        parentInode.i_mtime = nowSec;
        parentInode.i_ctime = nowSec;
        if (!TxWriteInodeLocked(tx, parentIno, parentInode)) return false;

        outNewIno = newIno;
        return true;
    }

    bool WriteFileInTxLocked(MetadataTx& tx,
                             uint32_t fileIno,
                             Ext4Inode& inode,
                             uint64_t offset,
                             std::span<const uint8_t> data,
                             bool truncateToEnd) {
        std::vector<FileExtentMapping> extents;
        std::vector<uint64_t> oldExternalBlocks;
        if (!ResolveExtentsExLocked(&tx, inode, extents, &oldExternalBlocks, false, 0, nullptr)) {
            return false;
        }

        const uint64_t oldSize = inode.FileSize();
        size_t done = 0;
        uint64_t curOff = offset;
        std::vector<uint64_t> cowRetiredBlocks;

        // Data=ordered + CoW block replacement: write new data blocks directly to device FIRST
        // without touching any pre-transaction block, then free retired blocks & commit metadata in JBD2!
        while (done < data.size()) {
            const uint64_t logicalBlk64 = curOff / blockSize_;
            if (logicalBlk64 > (std::numeric_limits<uint32_t>::max)()) return false;
            const uint32_t logicalBlk = static_cast<uint32_t>(logicalBlk64);
            const size_t inBlkOff = static_cast<size_t>(curOff % blockSize_);
            const size_t chunk = std::min<size_t>(blockSize_ - inBlkOff, data.size() - done);

            uint64_t physBlk = 0;
            bool unwritten = false;
            const bool mapped = LookupExtentLogicalBlock(extents, logicalBlk, physBlk, unwritten);

            std::vector<uint8_t> blkBuf(blockSize_, 0);
            if (!mapped || physBlk == 0) {
                if (!AllocateBlockLocked(tx, physBlk)) return false;
                InsertExtentBlockMapping(extents, logicalBlk, physBlk);
            } else if (unwritten) {
                // Convert unwritten extent block to written (zero-filled except written slice)
                InsertExtentBlockMapping(extents, logicalBlk, physBlk);
            } else {
                const uint64_t oldPhys = physBlk;
                if (inBlkOff != 0 || chunk != blockSize_) {
                    if (!device_->readBytes(oldPhys * static_cast<uint64_t>(blockSize_), blockSize_, blkBuf.data())) {
                        return false;
                    }
                }
                // Crash-atomic Copy-on-Write replacement when journaled so pre-commit home data stays intact
                uint64_t cowPhys = 0;
                if (journal_ && journal_->IsLoaded() && AllocateBlockLocked(tx, cowPhys)) {
                    physBlk = cowPhys;
                    InsertExtentBlockMapping(extents, logicalBlk, physBlk);
                    cowRetiredBlocks.push_back(oldPhys);
                }
            }

            std::memcpy(blkBuf.data() + inBlkOff, data.data() + done, chunk);
            if (!device_->writeBytes(physBlk * static_cast<uint64_t>(blockSize_), blockSize_, blkBuf.data())) {
                return false;
            }

            done += chunk;
            curOff += chunk;
        }

        for (uint64_t retired : cowRetiredBlocks) {
            if (!FreeBlockLocked(tx, retired)) return false;
        }

        const uint64_t newEnd = offset + data.size();
        const uint64_t finalSize = truncateToEnd ? newEnd : std::max<uint64_t>(oldSize, newEnd);

        // If shrinking via whole-file overwrite, trim trailing blocks beyond finalSize
        if (truncateToEnd && finalSize < oldSize) {
            const uint64_t keepBlocks = (finalSize / blockSize_) + ((finalSize % blockSize_) != 0 ? 1ULL : 0ULL);
            const size_t tailOff = static_cast<size_t>(finalSize % blockSize_);

            if (tailOff != 0 && keepBlocks > 0) {
                const uint32_t lastLogical = static_cast<uint32_t>(keepBlocks - 1);
                uint64_t phys = 0;
                bool unwritten = false;
                if (LookupExtentLogicalBlock(extents, lastLogical, phys, unwritten) && !unwritten && phys != 0) {
                    std::vector<uint8_t> blkBuf(blockSize_, 0);
                    if (device_->readBytes(phys * static_cast<uint64_t>(blockSize_), blockSize_, blkBuf.data())) {
                        std::memset(blkBuf.data() + tailOff, 0, blockSize_ - tailOff);
                        uint64_t writePhys = phys;
                        uint64_t cowPhys = 0;
                        if (journal_ && journal_->IsLoaded() && AllocateBlockLocked(tx, cowPhys)) {
                            writePhys = cowPhys;
                            InsertExtentBlockMapping(extents, lastLogical, writePhys);
                            if (!FreeBlockLocked(tx, phys)) return false;
                        }
                        if (!device_->writeBytes(writePhys * static_cast<uint64_t>(blockSize_), blockSize_, blkBuf.data())) {
                            return false;
                        }
                    }
                }
            }

            std::vector<FileExtentMapping> kept;
            for (const auto& m : extents) {
                const uint64_t mStart = m.logicalBlock;
                const uint64_t mEnd = mStart + m.blockCount;
                if (mEnd <= keepBlocks) {
                    kept.push_back(m);
                } else if (mStart >= keepBlocks) {
                    for (uint16_t i = 0; i < m.blockCount; ++i) {
                        if (!FreeBlockLocked(tx, m.physicalBlock + i)) return false;
                    }
                } else {
                    const uint16_t keepCnt = static_cast<uint16_t>(keepBlocks - mStart);
                    FileExtentMapping partial = m;
                    partial.blockCount = keepCnt;
                    kept.push_back(partial);
                    for (uint16_t i = keepCnt; i < m.blockCount; ++i) {
                        if (!FreeBlockLocked(tx, m.physicalBlock + i)) return false;
                    }
                }
            }
            extents = std::move(kept);
        }

        if (!device_->flush()) return false;

        if (!WriteExtentTreeInTxLocked(tx, fileIno, inode, extents, oldExternalBlocks)) {
            return false;
        }

        const uint32_t nowSec = static_cast<uint32_t>(std::time(nullptr));
        inode.SetFileSize(finalSize);
        inode.i_mtime = nowSec;
        inode.i_ctime = nowSec;

        const uint32_t dataCrc = ComputeFileDataCrc32cLocked(extents, finalSize);
        SetInodeDataCrc32c(inode, inodeSize_, dataCrc);

        return TxWriteInodeLocked(tx, fileIno, inode);
    }

    bool TruncateInTxLocked(MetadataTx& tx, uint32_t fileIno, Ext4Inode& inode, uint64_t newSize) {
        std::vector<FileExtentMapping> extents;
        std::vector<uint64_t> oldExternalBlocks;
        if (!ResolveExtentsExLocked(&tx, inode, extents, &oldExternalBlocks, false, 0, nullptr)) {
            return false;
        }

        const uint64_t oldSize = inode.FileSize();
        if (newSize < oldSize) {
            const uint64_t keepBlocks = (newSize / blockSize_) + ((newSize % blockSize_) != 0 ? 1ULL : 0ULL);
            const size_t tailOff = static_cast<size_t>(newSize % blockSize_);

            if (tailOff != 0 && keepBlocks > 0) {
                const uint32_t lastLogical = static_cast<uint32_t>(keepBlocks - 1);
                uint64_t phys = 0;
                bool unwritten = false;
                if (LookupExtentLogicalBlock(extents, lastLogical, phys, unwritten) && !unwritten && phys != 0) {
                    std::vector<uint8_t> blkBuf(blockSize_, 0);
                    if (!device_->readBytes(phys * static_cast<uint64_t>(blockSize_), blockSize_, blkBuf.data())) {
                        return false;
                    }
                    std::memset(blkBuf.data() + tailOff, 0, blockSize_ - tailOff);
                    uint64_t writePhys = phys;
                    uint64_t cowPhys = 0;
                    if (journal_ && journal_->IsLoaded() && AllocateBlockLocked(tx, cowPhys)) {
                        writePhys = cowPhys;
                        InsertExtentBlockMapping(extents, lastLogical, writePhys);
                        if (!FreeBlockLocked(tx, phys)) return false;
                    }
                    if (!device_->writeBytes(writePhys * static_cast<uint64_t>(blockSize_), blockSize_, blkBuf.data())) {
                        return false;
                    }
                }
            }

            std::vector<FileExtentMapping> kept;
            for (const auto& m : extents) {
                const uint64_t mStart = m.logicalBlock;
                const uint64_t mEnd = mStart + m.blockCount;
                if (mEnd <= keepBlocks) {
                    kept.push_back(m);
                } else if (mStart >= keepBlocks) {
                    for (uint16_t i = 0; i < m.blockCount; ++i) {
                        if (!FreeBlockLocked(tx, m.physicalBlock + i)) return false;
                    }
                } else {
                    const uint16_t keepCnt = static_cast<uint16_t>(keepBlocks - mStart);
                    FileExtentMapping partial = m;
                    partial.blockCount = keepCnt;
                    kept.push_back(partial);
                    for (uint16_t i = keepCnt; i < m.blockCount; ++i) {
                        if (!FreeBlockLocked(tx, m.physicalBlock + i)) return false;
                    }
                }
            }
            extents = std::move(kept);
            if (!device_->flush()) return false;
        }

        if (!WriteExtentTreeInTxLocked(tx, fileIno, inode, extents, oldExternalBlocks)) {
            return false;
        }

        const uint32_t nowSec = static_cast<uint32_t>(std::time(nullptr));
        inode.SetFileSize(newSize);
        inode.i_mtime = nowSec;
        inode.i_ctime = nowSec;

        const uint32_t dataCrc = ComputeFileDataCrc32cLocked(extents, newSize);
        SetInodeDataCrc32c(inode, inodeSize_, dataCrc);

        return TxWriteInodeLocked(tx, fileIno, inode);
    }

    // ========================================================================
    // Directory Entry Mutation Helpers (Add, Remove, Update '..', Grow)
    // ========================================================================

    bool AddDirEntryInTxLocked(MetadataTx& tx,
                               uint32_t dirIno,
                               Ext4Inode& dirInode,
                               const std::string& name,
                               uint32_t childIno,
                               uint8_t fileType) {
        if (name.empty() || name.size() > 255 || name == "." || name == "..") return false;
        if (name.find('/') != std::string::npos || name.find('\\') != std::string::npos) return false;
        if (!dirInode.HasExtents()) return false;

        std::vector<FileExtentMapping> extents;
        std::vector<uint64_t> oldExtBlocks;
        if (!ResolveExtentsExLocked(&tx, dirInode, extents, &oldExtBlocks, false, 0, nullptr)) {
            return false;
        }

        const uint16_t neededLen = static_cast<uint16_t>(((8U + name.size() + 3U) / 4U) * 4U);
        const size_t usableLimit = HasMetadataCsum() ? (blockSize_ - sizeof(Ext4DirEntryTail)) : blockSize_;
        const uint32_t numDirBlocks = static_cast<uint32_t>((dirInode.FileSize() + blockSize_ - 1) / blockSize_);

        for (uint32_t lb = 0; lb < numDirBlocks; ++lb) {
            uint64_t phys = 0;
            bool unwritten = false;
            if (!LookupExtentLogicalBlock(extents, lb, phys, unwritten) || unwritten || phys == 0) {
                continue;
            }

            std::vector<uint8_t> blkPeek;
            if (!TxPeekBlockLocked(tx, phys, blkPeek)) return false;

            size_t off = 0;
            while (off + 8 <= usableLimit) {
                uint32_t entIno = 0;
                uint16_t recLen = 0;
                std::memcpy(&entIno, blkPeek.data() + off + 0, sizeof(entIno));
                std::memcpy(&recLen, blkPeek.data() + off + 4, sizeof(recLen));
                const uint8_t nameLen = blkPeek[off + 6];
                if (recLen < 8 || off + recLen > usableLimit) break;

                if (entIno == 0 && recLen >= neededLen) {
                    auto* blk = TxEditBlockLocked(tx, phys);
                    if (!blk) return false;
                    const uint16_t leftover = static_cast<uint16_t>(recLen - neededLen);
                    const uint16_t newRecLen = (leftover >= 12) ? neededLen : recLen;
                    std::memset(blk->data() + off, 0, newRecLen);
                    std::memcpy(blk->data() + off + 0, &childIno, sizeof(childIno));
                    std::memcpy(blk->data() + off + 4, &newRecLen, sizeof(newRecLen));
                    (*blk)[off + 6] = static_cast<uint8_t>(name.size());
                    (*blk)[off + 7] = fileType;
                    std::memcpy(blk->data() + off + 8, name.data(), name.size());
                    if (leftover >= 12) {
                        std::memset(blk->data() + off + neededLen, 0, leftover);
                        const uint32_t zeroIno = 0;
                        std::memcpy(blk->data() + off + neededLen + 0, &zeroIno, sizeof(zeroIno));
                        std::memcpy(blk->data() + off + neededLen + 4, &leftover, sizeof(leftover));
                        (*blk)[off + neededLen + 6] = 0;
                        (*blk)[off + neededLen + 7] = 0;
                    }
                    if (HasMetadataCsum()) {
                        ApplyDirBlockTailChecksum(csumSeed_, dirIno, dirInode.i_generation, *blk);
                    }
                    return true;
                }

                const uint16_t actualLen = static_cast<uint16_t>(((8U + nameLen + 3U) / 4U) * 4U);
                if (entIno != 0 && recLen >= actualLen + neededLen) {
                    auto* blk = TxEditBlockLocked(tx, phys);
                    if (!blk) return false;
                    const uint16_t slack = static_cast<uint16_t>(recLen - actualLen);
                    std::memcpy(blk->data() + off + 4, &actualLen, sizeof(actualLen));

                    const size_t insOff = off + actualLen;
                    std::memcpy(blk->data() + insOff + 0, &childIno, sizeof(childIno));
                    std::memcpy(blk->data() + insOff + 4, &slack, sizeof(slack));
                    (*blk)[insOff + 6] = static_cast<uint8_t>(name.size());
                    (*blk)[insOff + 7] = fileType;
                    std::memcpy(blk->data() + insOff + 8, name.data(), name.size());

                    if (HasMetadataCsum()) {
                        ApplyDirBlockTailChecksum(csumSeed_, dirIno, dirInode.i_generation, *blk);
                    }
                    return true;
                }

                off += recLen;
            }
        }

        // No room in existing directory blocks: allocate and append a new directory block
        uint64_t newDirBlk = 0;
        if (!AllocateBlockLocked(tx, newDirBlk)) return false;

        std::vector<uint8_t> newBuf(blockSize_, 0);
        const uint16_t fullRecLen = static_cast<uint16_t>(usableLimit);
        std::memcpy(newBuf.data() + 0, &childIno, sizeof(childIno));
        std::memcpy(newBuf.data() + 4, &fullRecLen, sizeof(fullRecLen));
        newBuf[6] = static_cast<uint8_t>(name.size());
        newBuf[7] = fileType;
        std::memcpy(newBuf.data() + 8, name.data(), name.size());
        if (HasMetadataCsum()) {
            ApplyDirBlockTailChecksum(csumSeed_, dirIno, dirInode.i_generation, newBuf);
        }
        tx.stagedBlocks[newDirBlk] = std::move(newBuf);

        InsertExtentBlockMapping(extents, numDirBlocks, newDirBlk);
        if (!WriteExtentTreeInTxLocked(tx, dirIno, dirInode, extents, oldExtBlocks)) return false;
        dirInode.i_size_lo = (numDirBlocks + 1U) * blockSize_;
        return true;
    }

    bool RemoveDirEntryInTxLocked(MetadataTx& tx,
                                  uint32_t dirIno,
                                  Ext4Inode& dirInode,
                                  const std::string& name) {
        if (!dirInode.HasExtents()) return false;
        std::vector<FileExtentMapping> extents;
        if (!ResolveExtentsExLocked(&tx, dirInode, extents, nullptr, false, 0, nullptr)) return false;

        const size_t usableLimit = HasMetadataCsum() ? (blockSize_ - sizeof(Ext4DirEntryTail)) : blockSize_;
        const uint32_t numDirBlocks = static_cast<uint32_t>((dirInode.FileSize() + blockSize_ - 1) / blockSize_);

        for (uint32_t lb = 0; lb < numDirBlocks; ++lb) {
            uint64_t phys = 0;
            bool unwritten = false;
            if (!LookupExtentLogicalBlock(extents, lb, phys, unwritten) || unwritten || phys == 0) {
                continue;
            }

            std::vector<uint8_t> blkPeek;
            if (!TxPeekBlockLocked(tx, phys, blkPeek)) return false;

            size_t off = 0;
            size_t prevOff = 0;
            bool hasPrev = false;
            while (off + 8 <= usableLimit) {
                uint32_t entIno = 0;
                uint16_t recLen = 0;
                std::memcpy(&entIno, blkPeek.data() + off + 0, sizeof(entIno));
                std::memcpy(&recLen, blkPeek.data() + off + 4, sizeof(recLen));
                const uint8_t nameLen = blkPeek[off + 6];
                if (recLen < 8 || off + recLen > usableLimit) break;

                if (entIno != 0 && nameLen == name.size() &&
                    static_cast<size_t>(8) + nameLen <= recLen &&
                    std::memcmp(blkPeek.data() + off + 8, name.data(), nameLen) == 0) {
                    auto* blk = TxEditBlockLocked(tx, phys);
                    if (!blk) return false;
                    if (hasPrev) {
                        uint16_t prevRecLen = 0;
                        std::memcpy(&prevRecLen, blk->data() + prevOff + 4, sizeof(prevRecLen));
                        const uint16_t merged = static_cast<uint16_t>(prevRecLen + recLen);
                        std::memcpy(blk->data() + prevOff + 4, &merged, sizeof(merged));
                        std::memset(blk->data() + off, 0, recLen);
                    } else {
                        const uint32_t zeroIno = 0;
                        std::memcpy(blk->data() + off + 0, &zeroIno, sizeof(zeroIno));
                        (*blk)[off + 6] = 0;
                        (*blk)[off + 7] = 0;
                        if (recLen > 8) {
                            std::memset(blk->data() + off + 8, 0, recLen - 8);
                        }
                    }
                    if (HasMetadataCsum()) {
                        ApplyDirBlockTailChecksum(csumSeed_, dirIno, dirInode.i_generation, *blk);
                    }
                    return true;
                }

                prevOff = off;
                hasPrev = true;
                off += recLen;
            }
        }
        return false;
    }

    bool UpdateDotDotInTxLocked(MetadataTx& tx,
                                uint32_t dirIno,
                                const Ext4Inode& dirInode,
                                uint32_t newParentIno) {
        std::vector<FileExtentMapping> extents;
        if (!ResolveExtentsExLocked(&tx, dirInode, extents, nullptr, false, 0, nullptr)) return false;

        uint64_t phys = 0;
        bool unwritten = false;
        if (!LookupExtentLogicalBlock(extents, 0, phys, unwritten) || unwritten || phys == 0) return false;

        auto* blk = TxEditBlockLocked(tx, phys);
        if (!blk) return false;

        const size_t usableLimit = HasMetadataCsum() ? (blockSize_ - sizeof(Ext4DirEntryTail)) : blockSize_;
        size_t off = 0;
        while (off + 8 <= usableLimit) {
            uint16_t recLen = 0;
            std::memcpy(&recLen, blk->data() + off + 4, sizeof(recLen));
            const uint8_t nameLen = (*blk)[off + 6];
            if (recLen < 8 || off + recLen > usableLimit) break;
            if (nameLen == 2 && std::memcmp(blk->data() + off + 8, "..", 2) == 0) {
                std::memcpy(blk->data() + off + 0, &newParentIno, sizeof(newParentIno));
                if (HasMetadataCsum()) {
                    ApplyDirBlockTailChecksum(csumSeed_, dirIno, dirInode.i_generation, *blk);
                }
                return true;
            }
            off += recLen;
        }
        return false;
    }

    // ========================================================================
    // Ext2/3 Indirect Block & File/Directory Reading
    // ========================================================================

    bool ResolveIndirectBlockLocked(const Ext4Inode& inode, uint32_t logicalBlock, uint64_t& outPhysicalBlock) {
        outPhysicalBlock = 0;
        uint32_t ptrs[15]{};
        std::memcpy(ptrs, inode.i_block, sizeof(ptrs));

        if (logicalBlock < 12) {
            outPhysicalBlock = ptrs[logicalBlock];
            return true;
        }

        const uint64_t ptrsPerBlock = blockSize_ / sizeof(uint32_t);
        if (ptrsPerBlock == 0) return false;
        uint64_t idx = logicalBlock - 12;

        auto readPtrFromBlock = [&](uint32_t blkNum, uint64_t entryIdx, uint32_t& outPtr) -> bool {
            outPtr = 0;
            if (blkNum == 0) return true;
            if (blkNum >= totalBlocks_ || entryIdx >= ptrsPerBlock) return false;
            const uint64_t off = static_cast<uint64_t>(blkNum) * static_cast<uint64_t>(blockSize_) +
                                 entryIdx * sizeof(uint32_t);
            return ReadBytesLocked(off, sizeof(uint32_t), &outPtr);
        };

        if (idx < ptrsPerBlock) {
            uint32_t phys = 0;
            if (!readPtrFromBlock(ptrs[12], idx, phys)) return false;
            outPhysicalBlock = phys;
            return true;
        }
        idx -= ptrsPerBlock;

        const uint64_t dblSpan = ptrsPerBlock * ptrsPerBlock;
        if (idx < dblSpan) {
            uint32_t l1 = 0;
            if (!readPtrFromBlock(ptrs[13], idx / ptrsPerBlock, l1)) return false;
            uint32_t phys = 0;
            if (!readPtrFromBlock(l1, idx % ptrsPerBlock, phys)) return false;
            outPhysicalBlock = phys;
            return true;
        }
        idx -= dblSpan;

        const uint64_t triSpan = dblSpan * ptrsPerBlock;
        if (idx < triSpan) {
            uint32_t l1 = 0;
            if (!readPtrFromBlock(ptrs[14], idx / dblSpan, l1)) return false;
            const uint64_t rem = idx % dblSpan;
            uint32_t l2 = 0;
            if (!readPtrFromBlock(l1, rem / ptrsPerBlock, l2)) return false;
            uint32_t phys = 0;
            if (!readPtrFromBlock(l2, rem % ptrsPerBlock, phys)) return false;
            outPhysicalBlock = phys;
            return true;
        }
        return false;
    }

    bool ReadFileDataLocked(const Ext4Inode& inode, uint64_t fileOffset, size_t size, std::vector<uint8_t>& outData) {
        outData.clear();
        if (!isOpen_) return false;

        const uint64_t fileSize = inode.FileSize();
        if (fileOffset >= fileSize) return true;

        const size_t bytesToRead =
            static_cast<size_t>(std::min<uint64_t>(static_cast<uint64_t>(size), fileSize - fileOffset));
        outData.resize(bytesToRead);
        if (bytesToRead == 0) return true;

        // Fast symlink: target stored directly inside 60-byte i_block[]
        const uint32_t eaBlocks = (inode.i_file_acl_lo != 0) ? (blockSize_ / 512U) : 0U;
        if (inode.IsSymlink() && !inode.HasExtents() && fileSize <= sizeof(inode.i_block) &&
            (inode.i_blocks_lo == 0 || inode.i_blocks_lo == eaBlocks)) {
            std::memcpy(outData.data(), inode.i_block + fileOffset, bytesToRead);
            return true;
        }

        const bool useExtents = inode.HasExtents();
        std::vector<FileExtentMapping> mappings;
        if (useExtents) {
            if (!ResolveExtentsLocked(inode, mappings)) {
                return false;
            }
        }

        size_t bytesDone = 0;
        uint64_t curOffset = fileOffset;

        while (bytesDone < bytesToRead) {
            const uint64_t logicalBlock64 = curOffset / blockSize_;
            if (logicalBlock64 > (std::numeric_limits<uint32_t>::max)()) return false;
            const uint32_t logicalBlock = static_cast<uint32_t>(logicalBlock64);
            const uint32_t blockOffset = static_cast<uint32_t>(curOffset % blockSize_);
            const uint32_t chunk = static_cast<uint32_t>(
                std::min<uint64_t>(blockSize_ - blockOffset, bytesToRead - bytesDone));

            uint64_t physicalBlock = 0;
            bool found = false;
            bool unwritten = false;

            if (useExtents) {
                found = LookupExtentLogicalBlock(mappings, logicalBlock, physicalBlock, unwritten);
            } else {
                if (!ResolveIndirectBlockLocked(inode, logicalBlock, physicalBlock)) return false;
                found = (physicalBlock != 0);
            }

            if (found && !unwritten && physicalBlock != 0) {
                if (physicalBlock >= totalBlocks_) return false;
                const uint64_t diskOffset = (physicalBlock * static_cast<uint64_t>(blockSize_)) + blockOffset;
                if (!ReadBytesLocked(diskOffset, chunk, outData.data() + bytesDone)) {
                    return false;
                }
            } else {
                std::memset(outData.data() + bytesDone, 0, chunk);
            }

            bytesDone += chunk;
            curOffset += chunk;
        }

        return true;
    }

    static uint8_t ModeToExt4FileType(uint16_t mode) noexcept {
        switch (mode & EXT4_S_IFMT) {
            case EXT4_S_IFREG:  return EXT4_FT_REG_FILE;
            case EXT4_S_IFDIR:  return EXT4_FT_DIR;
            case EXT4_S_IFCHR:  return EXT4_FT_CHRDEV;
            case EXT4_S_IFBLK:  return EXT4_FT_BLKDEV;
            case EXT4_S_IFIFO:  return EXT4_FT_FIFO;
            case EXT4_S_IFSOCK: return EXT4_FT_SOCK;
            case EXT4_S_IFLNK:  return EXT4_FT_SYMLINK;
            default:            return EXT4_FT_UNKNOWN;
        }
    }

    bool ReadDirectoryLocked(uint32_t dirIno, std::vector<DirEntryInfo>& outEntries) {
        outEntries.clear();
        Ext4Inode dirInode{};
        if (!ReadInodeLocked(dirIno, dirInode) || !dirInode.IsDirectory()) {
            return false;
        }

        const size_t dirSize = static_cast<size_t>(std::min<uint64_t>(dirInode.FileSize(), MAX_DIR_READ_SIZE));
        std::vector<uint8_t> dirData;
        if (!ReadFileDataLocked(dirInode, 0, dirSize, dirData)) {
            return false;
        }

        // Parse directory block by block so a malformed rec_len never crosses a block boundary
        for (size_t blkStart = 0; blkStart < dirData.size(); blkStart += blockSize_) {
            const size_t blkEnd = std::min<size_t>(blkStart + blockSize_, dirData.size());
            size_t offset = blkStart;
            while (offset + 8 <= blkEnd) {
                uint32_t entIno = 0;
                uint16_t recLen = 0;
                std::memcpy(&entIno, dirData.data() + offset + 0, sizeof(entIno));
                std::memcpy(&recLen, dirData.data() + offset + 4, sizeof(recLen));
                const uint8_t nameLen = dirData[offset + 6];
                const uint8_t fileType = dirData[offset + 7];

                if (recLen < 8 || offset + recLen > blkEnd) break;
                if (static_cast<size_t>(8) + nameLen > recLen) break;

                if (entIno != 0 && nameLen > 0) {
                    DirEntryInfo info;
                    info.inodeNumber = entIno;
                    info.fileType = fileType;
                    info.name = std::string(reinterpret_cast<const char*>(dirData.data() + offset + 8), nameLen);

                    Ext4Inode childInode{};
                    if (ReadInodeLocked(entIno, childInode)) {
                        info.size = childInode.FileSize();
                        info.mode = childInode.i_mode;
                        info.mtime = childInode.i_mtime;
                        if (info.fileType == EXT4_FT_UNKNOWN) {
                            info.fileType = ModeToExt4FileType(childInode.i_mode);
                        }
                    }
                    outEntries.push_back(std::move(info));
                }

                offset += recLen;
            }
        }
        return true;
    }

    static std::vector<std::string> SplitPath(const std::string& path) {
        std::vector<std::string> parts;
        std::string cur;
        for (char c : path) {
            if (c == '/' || c == '\\') {
                if (!cur.empty()) {
                    parts.push_back(cur);
                    cur.clear();
                }
            } else {
                cur += c;
            }
        }
        if (!cur.empty()) parts.push_back(cur);
        return parts;
    }

    bool LookupInDirLocked(uint32_t dirIno, const std::string& name, uint32_t& outIno) {
        std::vector<DirEntryInfo> entries;
        if (!ReadDirectoryLocked(dirIno, entries)) return false;
        for (const auto& e : entries) {
            if (e.name == name) {
                outIno = e.inodeNumber;
                return true;
            }
        }
        return false;
    }

    bool ResolvePathLocked(const std::string& path, uint32_t& outIno) {
        if (!isOpen_) return false;
        const auto parts = SplitPath(path);
        if (parts.empty()) {
            outIno = EXT4_ROOT_INO;
            return true;
        }

        uint32_t currentIno = EXT4_ROOT_INO;
        for (const auto& part : parts) {
            if (!LookupInDirLocked(currentIno, part, currentIno)) {
                return false;
            }
        }
        outIno = currentIno;
        return true;
    }

    bool ResolveParentPathLocked(const std::string& path, uint32_t& outParentIno, std::string& outLeafName) {
        if (!isOpen_) return false;
        const auto parts = SplitPath(path);
        if (parts.empty()) return false;
        outLeafName = parts.back();
        if (outLeafName.empty() || outLeafName == "." || outLeafName == ".." || outLeafName.size() > 255) {
            return false;
        }

        uint32_t cur = EXT4_ROOT_INO;
        for (size_t i = 0; i + 1 < parts.size(); ++i) {
            if (!LookupInDirLocked(cur, parts[i], cur)) return false;
        }
        Ext4Inode parentInode{};
        if (!ReadInodeLocked(cur, parentInode) || !parentInode.IsDirectory()) return false;
        outParentIno = cur;
        return true;
    }

    // ========================================================================
    // Full On-Disk Integrity Scrubber / fsck (Reads Directly From IBlockDevice)
    // ========================================================================

    bool CheckAndScrubLocked(ScrubReport& report, bool repair) {
        report = ScrubReport{};
        if (!isOpen_ || !device_) return false;

        report.totalBlocks = totalBlocks_;
        report.totalInodes = sb_.s_inodes_count;
        report.volumeLabel = label_;
        report.usedBackupSuperblock = usedBackupSuperblock_;

        auto recordError = [&](uint64_t& bucket, const std::string& msg) {
            bucket++;
            report.errorsDetected++;
            report.findings.push_back(msg);
        };

        // 1. Re-read Primary Superblock DIRECTLY from IBlockDevice offset 1024
        Ext4SuperBlock rawPrimarySb{};
        bool primarySbOk = false;
        {
            std::vector<uint8_t> rawBuf(sizeof(Ext4SuperBlock), 0);
            if (device_->readBytes(1024, sizeof(Ext4SuperBlock), rawBuf.data())) {
                std::memcpy(&rawPrimarySb, rawBuf.data(), sizeof(Ext4SuperBlock));
                primarySbOk = ValidateSuperBlockStruct(rawPrimarySb, totalBytes_, true);
                report.scannedBlocks++;
            }
        }

        if (!primarySbOk) {
            recordError(report.superblockErrors, "Primary superblock at byte offset 1024 failed validation or CRC32C checksum");
            if (repair && !readOnly_) {
                Ext4SuperBlock bakSb{};
                uint64_t bakOff = 0;
                if (FindValidBackupSuperBlockLocked(bakSb, bakOff)) {
                    bakSb.s_block_group_nr = 0;
                    if (bakSb.s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM) {
                        bakSb.s_checksum = ComputeSuperBlockChecksum(bakSb);
                    }
                    if (device_->writeBytes(1024, sizeof(Ext4SuperBlock), &bakSb) && device_->flush()) {
                        rawPrimarySb = bakSb;
                        sb_ = bakSb;
                        usedBackupSuperblock_ = false;
                        report.errorsRepaired++;
                        primarySbOk = true;
                    }
                }
            }
        }

        const Ext4SuperBlock& activeSb = primarySbOk ? rawPrimarySb : sb_;
        const bool hasCsum = (activeSb.s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_METADATA_CSUM) != 0;
        const bool is64Bit = (activeSb.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) != 0;
        const uint32_t seed = ComputeUuidSeed(activeSb);
        const uint32_t groupCount = static_cast<uint32_t>(groupDescriptors_.size());

        // 2. Verify Backup Superblock(s) directly from IBlockDevice
        if (groupCount == 1 && hasCsum) {
            std::vector<uint8_t> tailBlk;
            if (ReadBlockRawDirectLocked(totalBlocks_ - 1, tailBlk)) {
                Ext4SuperBlock tailSb{};
                std::memcpy(&tailSb, tailBlk.data(), sizeof(tailSb));
                if (tailSb.s_magic == EXT4_SUPER_MAGIC) {
                    report.scannedBlocks++;
                    if (!ValidateSuperBlockStruct(tailSb, totalBytes_, true)) {
                        recordError(report.superblockErrors, "Single-group backup superblock failed CRC32C verification");
                        if (repair && !readOnly_ && primarySbOk) {
                            std::memcpy(tailBlk.data(), &rawPrimarySb, sizeof(rawPrimarySb));
                            if (device_->writeBytes((totalBlocks_ - 1) * static_cast<uint64_t>(blockSize_),
                                                    blockSize_, tailBlk.data()) &&
                                device_->flush()) {
                                report.errorsRepaired++;
                            }
                        }
                    }
                }
            }
        } else if (groupCount > 1) {
            const bool sparseSuper2 = (activeSb.s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER2) != 0;
            const bool sparseSuper = (activeSb.s_feature_ro_compat & EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER) != 0;
            auto groupHasBackupSb = [&](uint32_t g) noexcept -> bool {
                if (sparseSuper2) {
                    return (activeSb.s_backup_bgs[0] == g) || (activeSb.s_backup_bgs[1] == g);
                }
                if (sparseSuper) {
                    return GroupHasSuperBlockBackup(g);
                }
                return true;
            };
            for (uint32_t g = 1; g < groupCount; ++g) {
                if (!groupHasBackupSb(g)) continue;
                const uint64_t bakBlk = static_cast<uint64_t>(activeSb.s_first_data_block) +
                                        static_cast<uint64_t>(g) * activeSb.s_blocks_per_group;
                if (bakBlk >= totalBlocks_) continue;
                std::vector<uint8_t> blkBuf;
                if (!ReadBlockRawDirectLocked(bakBlk, blkBuf)) {
                    recordError(report.superblockErrors, "Failed to read backup superblock for group " + std::to_string(g));
                    continue;
                }
                report.scannedBlocks++;
                Ext4SuperBlock bakSb{};
                std::memcpy(&bakSb, blkBuf.data(), sizeof(bakSb));
                if (!ValidateSuperBlockStruct(bakSb, totalBytes_, true)) {
                    recordError(report.superblockErrors, "Backup superblock corrupt in group " + std::to_string(g));
                    if (repair && !readOnly_ && primarySbOk) {
                        Ext4SuperBlock fixed = rawPrimarySb;
                        fixed.s_block_group_nr = static_cast<uint16_t>(g);
                        if (hasCsum) fixed.s_checksum = ComputeSuperBlockChecksum(fixed);
                        std::memcpy(blkBuf.data(), &fixed, sizeof(fixed));
                        if (device_->writeBytes(bakBlk * static_cast<uint64_t>(blockSize_), blockSize_, blkBuf.data()) &&
                            device_->flush()) {
                            report.errorsRepaired++;
                        }
                    }
                }
            }
        }

        // 3. Re-read Block Group Descriptors & Bitmaps DIRECTLY from IBlockDevice
        const uint64_t gdtBlock = (blockSize_ == 1024) ? 2ULL : 1ULL;
        const size_t gdtSize = static_cast<size_t>(static_cast<uint64_t>(groupCount) * descSize_);
        std::vector<uint8_t> gdtRaw(gdtSize, 0);
        std::vector<Ext4GroupDesc> diskGds(groupCount);
        if (!device_->readBytes(gdtBlock * static_cast<uint64_t>(blockSize_), gdtRaw.size(), gdtRaw.data())) {
            recordError(report.gdtErrors, "Failed to read Block Group Descriptor Table from disk");
        } else {
            report.scannedBlocks += (gdtSize + blockSize_ - 1) / blockSize_;
            const size_t copyBytes = std::min<size_t>(descSize_, sizeof(Ext4GroupDesc));
            for (uint32_t g = 0; g < groupCount; ++g) {
                std::memset(&diskGds[g], 0, sizeof(Ext4GroupDesc));
                std::memcpy(&diskGds[g], gdtRaw.data() + static_cast<size_t>(g) * descSize_, copyBytes);
            }
        }

        std::vector<std::vector<uint8_t>> groupBlockBitmaps(groupCount);
        std::vector<std::vector<uint8_t>> groupInodeBitmaps(groupCount);
        uint64_t sumFreeBlocks = 0;
        uint64_t sumFreeInodes = 0;

        for (uint32_t g = 0; g < groupCount; ++g) {
            const auto& gd = diskGds[g];
            const uint64_t bBmp = gd.bg_block_bitmap_lo |
                                  (is64Bit ? (static_cast<uint64_t>(gd.bg_block_bitmap_hi) << 32) : 0ULL);
            const uint64_t iBmp = gd.bg_inode_bitmap_lo |
                                  (is64Bit ? (static_cast<uint64_t>(gd.bg_inode_bitmap_hi) << 32) : 0ULL);
            const uint64_t iTbl = gd.bg_inode_table_lo |
                                  (is64Bit ? (static_cast<uint64_t>(gd.bg_inode_table_hi) << 32) : 0ULL);

            if (bBmp == 0 || iBmp == 0 || iTbl == 0 ||
                bBmp >= totalBlocks_ || iBmp >= totalBlocks_ || iTbl >= totalBlocks_) {
                recordError(report.gdtErrors, "Group " + std::to_string(g) + " descriptor has out-of-range metadata block");
                continue;
            }

            if (hasCsum) {
                const uint16_t expectedGdCsum = ComputeGroupDescChecksum(seed, g, gd, descSize_);
                if (gd.bg_checksum != expectedGdCsum) {
                    recordError(report.gdtErrors, "Group " + std::to_string(g) + " descriptor CRC32C checksum mismatch");
                }
            }

            const uint64_t groupStart = static_cast<uint64_t>(activeSb.s_first_data_block) +
                                        static_cast<uint64_t>(g) * activeSb.s_blocks_per_group;
            const uint32_t blocksInGroup = static_cast<uint32_t>(
                std::min<uint64_t>(activeSb.s_blocks_per_group, totalBlocks_ - groupStart));

            // Block bitmap check (honor EXT4_BG_BLOCK_UNINIT on real mkfs.ext4 multi-group volumes)
            const bool blockBmpUninit = (gd.bg_flags & EXT4_BG_BLOCK_UNINIT) != 0;
            if (blockBmpUninit) {
                groupBlockBitmaps[g].assign(blockSize_, 0);
                sumFreeBlocks += GroupFreeBlocks(gd);
            } else if (!ReadBlockRawDirectLocked(bBmp, groupBlockBitmaps[g])) {
                recordError(report.bitmapErrors, "Failed to read block bitmap for group " + std::to_string(g));
            } else {
                report.scannedBlocks++;
                if (hasCsum) {
                    const size_t csumLen = std::min<size_t>(activeSb.s_blocks_per_group / 8, blockSize_);
                    const uint32_t calcCsum = ComputeBitmapChecksum(
                        seed, std::span<const uint8_t>(groupBlockBitmaps[g].data(), csumLen));
                    const uint16_t calcLo = static_cast<uint16_t>(calcCsum & 0xFFFFU);
                    const uint16_t calcHi = static_cast<uint16_t>((calcCsum >> 16) & 0xFFFFU);
                    if (gd.bg_block_bitmap_csum_lo != calcLo ||
                        (is64Bit && gd.bg_block_bitmap_csum_hi != calcHi)) {
                        recordError(report.bitmapErrors, "Group " + std::to_string(g) + " block bitmap CRC32C mismatch");
                    }
                }
                uint32_t usedBlks = 0;
                for (uint32_t bit = 0; bit < blocksInGroup && (bit / 8) < groupBlockBitmaps[g].size(); ++bit) {
                    if (groupBlockBitmaps[g][bit / 8] & (1U << (bit % 8))) usedBlks++;
                }
                const uint32_t gdFreeBlks = GroupFreeBlocks(gd);
                if (usedBlks + gdFreeBlks != blocksInGroup) {
                    recordError(report.bitmapErrors, "Group " + std::to_string(g) + " free block count mismatches bitmap");
                }
                sumFreeBlocks += gdFreeBlks;
            }

            // Inode bitmap check (honor EXT4_BG_INODE_UNINIT on real mkfs.ext4 multi-group volumes)
            const bool inodeBmpUninit = (gd.bg_flags & EXT4_BG_INODE_UNINIT) != 0;
            if (inodeBmpUninit) {
                groupInodeBitmaps[g].assign(blockSize_, 0);
                const uint32_t gdFreeInos = GroupFreeInodes(gd);
                if (gdFreeInos != activeSb.s_inodes_per_group) {
                    recordError(report.bitmapErrors, "Group " + std::to_string(g) + " uninit inode group free count mismatch");
                }
                sumFreeInodes += gdFreeInos;
            } else if (!ReadBlockRawDirectLocked(iBmp, groupInodeBitmaps[g])) {
                recordError(report.bitmapErrors, "Failed to read inode bitmap for group " + std::to_string(g));
            } else {
                report.scannedBlocks++;
                if (hasCsum) {
                    const size_t csumLen = std::min<size_t>(activeSb.s_inodes_per_group / 8, blockSize_);
                    const uint32_t calcCsum = ComputeBitmapChecksum(
                        seed, std::span<const uint8_t>(groupInodeBitmaps[g].data(), csumLen));
                    const uint16_t calcLo = static_cast<uint16_t>(calcCsum & 0xFFFFU);
                    const uint16_t calcHi = static_cast<uint16_t>((calcCsum >> 16) & 0xFFFFU);
                    if (gd.bg_inode_bitmap_csum_lo != calcLo ||
                        (is64Bit && gd.bg_inode_bitmap_csum_hi != calcHi)) {
                        recordError(report.bitmapErrors, "Group " + std::to_string(g) + " inode bitmap CRC32C mismatch");
                    }
                }
                uint32_t usedInos = 0;
                for (uint32_t bit = 0; bit < activeSb.s_inodes_per_group && (bit / 8) < groupInodeBitmaps[g].size(); ++bit) {
                    if (groupInodeBitmaps[g][bit / 8] & (1U << (bit % 8))) usedInos++;
                }
                const uint32_t gdFreeInos = GroupFreeInodes(gd);
                if (usedInos + gdFreeInos != activeSb.s_inodes_per_group) {
                    recordError(report.bitmapErrors, "Group " + std::to_string(g) + " free inode count mismatches bitmap");
                }
                sumFreeInodes += gdFreeInos;
            }
        }

        const uint64_t sbFreeBlks = activeSb.s_free_blocks_count_lo |
                                    (is64Bit ? (static_cast<uint64_t>(activeSb.s_free_blocks_count_hi) << 32) : 0ULL);
        if (primarySbOk && sumFreeBlocks != sbFreeBlks) {
            recordError(report.superblockErrors, "Superblock free block count mismatches sum of block groups");
        }
        if (primarySbOk && sumFreeInodes != activeSb.s_free_inodes_count) {
            recordError(report.superblockErrors, "Superblock free inode count mismatches sum of block groups");
        }

        // Helper to read raw inode bytes directly from IBlockDevice (bypassing any overlay)
        auto readRawInodeDirect = [&](uint32_t ino, std::vector<uint8_t>& outRaw, Ext4Inode& outParsed) -> bool {
            std::memset(&outParsed, 0, sizeof(Ext4Inode));
            if (ino == 0 || ino > activeSb.s_inodes_count || activeSb.s_inodes_per_group == 0) return false;
            const uint32_t g = (ino - 1) / activeSb.s_inodes_per_group;
            const uint32_t idx = (ino - 1) % activeSb.s_inodes_per_group;
            if (g >= diskGds.size()) return false;
            const uint64_t itbl = diskGds[g].bg_inode_table_lo |
                                  (is64Bit ? (static_cast<uint64_t>(diskGds[g].bg_inode_table_hi) << 32) : 0ULL);
            if (itbl == 0 || itbl >= totalBlocks_) return false;
            outRaw.resize(inodeSize_);
            const uint64_t off = (itbl * static_cast<uint64_t>(blockSize_)) +
                                 (static_cast<uint64_t>(idx) * static_cast<uint64_t>(inodeSize_));
            if (!device_->readBytes(off, inodeSize_, outRaw.data())) return false;
            std::memcpy(&outParsed, outRaw.data(), std::min<size_t>(inodeSize_, sizeof(Ext4Inode)));
            return true;
        };

        auto isBlockBitSet = [&](uint64_t physBlk) -> bool {
            if (physBlk < activeSb.s_first_data_block || physBlk >= totalBlocks_) return false;
            const uint64_t rel = physBlk - activeSb.s_first_data_block;
            const uint32_t g = static_cast<uint32_t>(rel / activeSb.s_blocks_per_group);
            const uint32_t bit = static_cast<uint32_t>(rel % activeSb.s_blocks_per_group);
            if (g >= groupBlockBitmaps.size() || (bit / 8) >= groupBlockBitmaps[g].size()) return false;
            return (groupBlockBitmaps[g][bit / 8] & (1U << (bit % 8))) != 0;
        };

        auto isInodeBitSet = [&](uint32_t ino) -> bool {
            if (ino == 0 || ino > activeSb.s_inodes_count) return false;
            const uint32_t g = (ino - 1) / activeSb.s_inodes_per_group;
            const uint32_t bit = (ino - 1) % activeSb.s_inodes_per_group;
            if (g >= groupInodeBitmaps.size() || (bit / 8) >= groupInodeBitmaps[g].size()) return false;
            return (groupInodeBitmaps[g][bit / 8] & (1U << (bit % 8))) != 0;
        };

        // 4. Inspect JBD2 Journal (Inode #8)
        if ((activeSb.s_feature_compat & EXT4_FEATURE_COMPAT_HAS_JOURNAL) != 0 &&
            activeSb.s_journal_inum != 0) {
            std::vector<uint8_t> jRaw;
            Ext4Inode jIno{};
            if (!readRawInodeDirect(activeSb.s_journal_inum, jRaw, jIno)) {
                recordError(report.journalErrors, "Failed to read JBD2 journal inode");
            } else {
                report.scannedInodes++;
                if (hasCsum && !VerifyInodeChecksum(seed, activeSb.s_journal_inum, jRaw.data(), inodeSize_)) {
                    recordError(report.journalErrors, "JBD2 journal inode CRC32C checksum mismatch");
                }
                std::vector<FileExtentMapping> jMaps;
                uint64_t extErrs = 0;
                if (!ResolveExtentsExLocked(nullptr, jIno, jMaps, nullptr, hasCsum, activeSb.s_journal_inum, &extErrs) ||
                    extErrs > 0 || jMaps.empty()) {
                    recordError(report.journalErrors, "JBD2 journal extent tree corrupted");
                } else {
                    std::vector<uint64_t> jPhys;
                    for (const auto& m : jMaps) {
                        for (uint16_t i = 0; i < m.blockCount; ++i) {
                            jPhys.push_back(m.physicalBlock + i);
                        }
                    }
                    Jbd2Journal jCheck(device_, blockSize_, jPhys);
                    std::string jErr;
                    bool jDirty = false;
                    if (!jCheck.VerifyOnDisk(&jErr, &jDirty)) {
                        recordError(report.journalErrors, "JBD2 journal check failed: " + jErr);
                    } else {
                        report.scannedBlocks++;
                        if (jDirty) {
                            recordError(report.journalErrors, "JBD2 journal is dirty (unreplayed transactions pending)");
                            if (repair && !readOnly_) {
                                JournalReplayReport rep{};
                                if (jCheck.Replay(rep)) {
                                    lastJournalReplayReport_ = rep;
                                    uncheckpointedOverlay_.clear();
                                    LoadSuperBlockLocked();
                                    InitJournalLocked();
                                    ScrubReport postReplay{};
                                    if (CheckAndScrubLocked(postReplay, false)) {
                                        const uint64_t repairedJnl = report.errorsRepaired + 1;
                                        const uint64_t detectedJnl = report.errorsDetected;
                                        const uint64_t jnlErrs = report.journalErrors;
                                        auto findings = std::move(report.findings);
                                        report = std::move(postReplay);
                                        report.journalErrors += jnlErrs;
                                        report.errorsDetected += detectedJnl;
                                        report.errorsRepaired += repairedJnl;
                                        report.findings.insert(report.findings.begin(), findings.begin(), findings.end());
                                        report.isClean = (report.errorsDetected == report.errorsRepaired);
                                        return true;
                                    }
                                    report.errorsRepaired++;
                                }
                            }
                        }
                    }
                }
            }
        }

        // 5. Full Recursive Directory Tree, Inode, Extent Tree, and Data CRC32C Scrub
        std::unordered_set<uint32_t> visitedInos;
        std::queue<uint32_t> inspectQueue;
        inspectQueue.push(EXT4_ROOT_INO);
        visitedInos.insert(EXT4_ROOT_INO);

        while (!inspectQueue.empty()) {
            const uint32_t ino = inspectQueue.front();
            inspectQueue.pop();

            std::vector<uint8_t> rawIno;
            Ext4Inode inode{};
            if (!readRawInodeDirect(ino, rawIno, inode)) {
                recordError(report.inodeErrors, "Failed to read inode " + std::to_string(ino));
                continue;
            }
            report.scannedInodes++;

            if (!isInodeBitSet(ino)) {
                recordError(report.inodeErrors, "Reachable inode " + std::to_string(ino) + " not marked allocated in bitmap");
            }

            if (hasCsum && !VerifyInodeChecksum(seed, ino, rawIno.data(), inodeSize_)) {
                recordError(report.inodeErrors, "Inode " + std::to_string(ino) + " CRC32C checksum mismatch");
            }

            if (ino == EXT4_ROOT_INO && !inode.IsDirectory()) {
                recordError(report.inodeErrors, "Root inode 2 is not a directory");
                continue;
            }

            std::vector<FileExtentMapping> maps;
            std::vector<uint64_t> extBlocks;
            if (inode.HasExtents()) {
                uint64_t extCsumErrs = 0;
                if (!ResolveExtentsExLocked(nullptr, inode, maps, &extBlocks, hasCsum, ino, &extCsumErrs)) {
                    recordError(report.extentErrors, "Inode " + std::to_string(ino) + " extent tree invalid");
                    continue;
                }
                if (extCsumErrs > 0) {
                    recordError(report.extentErrors, "Inode " + std::to_string(ino) + " external extent block CRC32C mismatch");
                }
                for (uint64_t eb : extBlocks) {
                    report.scannedBlocks++;
                    if (!isBlockBitSet(eb)) {
                        recordError(report.extentErrors, "External extent block " + std::to_string(eb) + " not allocated in bitmap");
                    }
                }
                for (const auto& m : maps) {
                    for (uint16_t b = 0; b < m.blockCount; ++b) {
                        const uint64_t pb = m.physicalBlock + b;
                        if (pb >= totalBlocks_ || !isBlockBitSet(pb)) {
                            recordError(report.extentErrors, "Data block " + std::to_string(pb) +
                                                                 " of inode " + std::to_string(ino) + " invalid or unallocated");
                            break;
                        }
                    }
                    report.scannedBlocks += m.blockCount;
                }
            }

            // Directory block checksum & entry integrity check
            if (inode.IsDirectory()) {
                const uint64_t dirSize = std::min<uint64_t>(inode.FileSize(), MAX_DIR_READ_SIZE);
                const uint32_t numBlks = static_cast<uint32_t>((dirSize + blockSize_ - 1) / blockSize_);
                for (uint32_t lb = 0; lb < numBlks; ++lb) {
                    uint64_t phys = 0;
                    bool unwritten = false;
                    if (inode.HasExtents()) {
                        if (!LookupExtentLogicalBlock(maps, lb, phys, unwritten) || unwritten || phys == 0) {
                            continue;
                        }
                    } else {
                        if (!ResolveIndirectBlockLocked(inode, lb, phys) || phys == 0) continue;
                    }

                    std::vector<uint8_t> dirBlk;
                    if (!ReadBlockRawDirectLocked(phys, dirBlk)) {
                        recordError(report.directoryErrors, "Failed to read dir block " + std::to_string(phys));
                        continue;
                    }

                    // Detect HTree (dir_index) internal/root index blocks when EXT4_INDEX_FL is set:
                    // Block 0 (dx_root) has "." (rec_len=12) + ".." (rec_len=blockSize-12);
                    // internal dx_node blocks have fake entry inode=0, rec_len=blockSize.
                    bool isHtreeIndexBlock = false;
                    if ((inode.i_flags & EXT4_INDEX_FL) != 0 && dirBlk.size() >= 32) {
                        uint32_t firstIno = 0;
                        uint16_t firstRecLen = 0;
                        std::memcpy(&firstIno, dirBlk.data() + 0, sizeof(firstIno));
                        std::memcpy(&firstRecLen, dirBlk.data() + 4, sizeof(firstRecLen));
                        if (lb == 0 && firstRecLen == 12) {
                            uint16_t secondRecLen = 0;
                            std::memcpy(&secondRecLen, dirBlk.data() + 12 + 4, sizeof(secondRecLen));
                            if (secondRecLen == static_cast<uint16_t>(blockSize_ - 12)) {
                                isHtreeIndexBlock = true;
                            }
                        } else if (lb > 0 && firstIno == 0 && firstRecLen == static_cast<uint16_t>(blockSize_)) {
                            isHtreeIndexBlock = true;
                        }
                    }

                    if (hasCsum) {
                        if (isHtreeIndexBlock) {
                            // Verify dx_tail checksum per Linux ext4_dx_csum_verify
                            const size_t entriesOff = (lb == 0) ? 32U : 8U;
                            if (entriesOff + 8 <= dirBlk.size()) {
                                uint16_t limit = 0;
                                uint16_t count = 0;
                                std::memcpy(&limit, dirBlk.data() + entriesOff, sizeof(limit));
                                std::memcpy(&count, dirBlk.data() + entriesOff + 2, sizeof(count));
                                const size_t tailOff = entriesOff + static_cast<size_t>(limit) * 8U;
                                if (count <= limit && tailOff + 8 <= dirBlk.size()) {
                                    uint32_t storedDxCsum = 0;
                                    std::memcpy(&storedDxCsum, dirBlk.data() + tailOff + 4, sizeof(storedDxCsum));
                                    uint32_t crc = ComputeInodeSeed(seed, ino, inode.i_generation);
                                    crc = Crc32c::UpdateRaw(crc, std::span<const uint8_t>(dirBlk.data(), entriesOff + static_cast<size_t>(count) * 8U));
                                    // Hash dx_tail with dt_checksum zeroed (8 bytes: dt_reserved=0, dt_checksum=0)
                                    uint8_t tailZero[8]{};
                                    std::memcpy(tailZero, dirBlk.data() + tailOff, 4);
                                    crc = Crc32c::UpdateRaw(crc, std::span<const uint8_t>(tailZero, 8));
                                    if (crc != storedDxCsum) {
                                        recordError(report.directoryErrors,
                                                    "HTree directory inode " + std::to_string(ino) + " block " +
                                                        std::to_string(phys) + " dx_tail CRC32C mismatch");
                                    }
                                }
                            }
                        } else {
                            bool hasTail = false;
                            if (!VerifyDirBlockTailChecksum(seed, ino, inode.i_generation, dirBlk, &hasTail)) {
                                recordError(report.directoryErrors,
                                            "Directory inode " + std::to_string(ino) + " block " +
                                                std::to_string(phys) + " CRC32C checksum mismatch");
                            }
                        }
                    }

                    if (isHtreeIndexBlock) {
                        continue;
                    }

                    const size_t usableLimit = hasCsum ? (blockSize_ - sizeof(Ext4DirEntryTail)) : blockSize_;
                    size_t off = 0;
                    while (off + 8 <= usableLimit) {
                        uint32_t entIno = 0;
                        uint16_t recLen = 0;
                        std::memcpy(&entIno, dirBlk.data() + off + 0, sizeof(entIno));
                        std::memcpy(&recLen, dirBlk.data() + off + 4, sizeof(recLen));
                        const uint8_t nameLen = dirBlk[off + 6];
                        if (recLen < 8 || (recLen & 3U) != 0 || off + recLen > usableLimit || static_cast<size_t>(8) + nameLen > recLen) {
                            recordError(report.directoryErrors,
                                        "Corrupt directory entry in inode " + std::to_string(ino));
                            break;
                        }
                        if (entIno != 0 && nameLen > 0) {
                            if (entIno > activeSb.s_inodes_count) {
                                recordError(report.directoryErrors,
                                            "Out-of-range child inode " + std::to_string(entIno));
                            } else if (visitedInos.insert(entIno).second) {
                                inspectQueue.push(entIno);
                            }
                        }
                        off += recLen;
                    }
                }
            }

            // Regular file data bit-rot verification via inline xattr user.crc32c
            if (inode.IsRegularFile()) {
                uint32_t storedDataCrc = 0;
                if (GetInodeDataCrc32c(inode, inodeSize_, storedDataCrc)) {
                    const uint32_t actualDataCrc = ComputeFileDataCrc32cLocked(maps, inode.FileSize());
                    if (actualDataCrc != storedDataCrc) {
                        recordError(report.dataChecksumErrors,
                                    "File inode " + std::to_string(ino) + " data CRC32C bit-rot detected");
                    }
                }
            }
        }

        report.isClean = (report.errorsDetected == report.errorsRepaired);
        return true;
    }

    std::shared_ptr<IBlockDevice> device_;
    std::string filePath_;
    bool readOnly_{true};
    bool isOpen_{false};
    uint64_t totalBytes_{0};
    uint64_t totalBlocks_{0};
    uint32_t blockSize_{4096};
    uint16_t inodeSize_{256};
    size_t descSize_{64};
    uint32_t csumSeed_{0};
    uint32_t genCounter_{0};
    std::string label_;
    Ext4SuperBlock sb_{};
    std::vector<Ext4GroupDesc> groupDescriptors_;
    std::unique_ptr<Jbd2Journal> journal_;
    bool usedBackupSuperblock_{false};
    uint64_t backupSuperblockOffset_{0};
    JournalReplayReport lastJournalReplayReport_{};
    bool simulateCrashBeforeCheckpoint_{false};
    std::map<uint64_t, std::vector<uint8_t>> uncheckpointedOverlay_;
    mutable std::mutex ioMutex_;
};

using Ext4Volume = Ext4Engine;

} // namespace titanext
