#pragma once

#include "titanext/crc32c.hpp"
#include "titanext/device.hpp"
#include "titanext/ext4_types.hpp"

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <ctime>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace titanext {

// ============================================================================
// On-Disk JBD2 (Journaling Block Device v2, CRC32C v3) Engine
// ============================================================================

class Jbd2Journal {
public:
    Jbd2Journal(std::shared_ptr<IBlockDevice> device,
                uint32_t blockSize,
                std::vector<uint64_t> journalPhysBlocks)
        : device_(std::move(device)),
          blockSize_(blockSize),
          physBlocks_(std::move(journalPhysBlocks)) {}

    static uint32_t ComputeUuidSeed(const uint8_t uuid[16]) noexcept {
        return Crc32c::Raw(std::span<const uint8_t>(uuid, 16), 0xFFFFFFFFU);
    }

    static uint32_t ComputeSuperBlockChecksum(const std::vector<uint8_t>& jsbBlock) {
        // Per Linux JBD2 specification (jbd2_superblock_csum), CRC32C covers exactly
        // sizeof(Jbd2SuperBlock) == 1024 bytes with s_checksum zeroed.
        const size_t csumLen = std::min<size_t>(jsbBlock.size(), sizeof(Jbd2SuperBlock));
        std::vector<uint8_t> tmp(jsbBlock.begin(), jsbBlock.begin() + static_cast<ptrdiff_t>(csumLen));
        constexpr size_t csumOff = offsetof(Jbd2SuperBlock, s_checksum);
        if (tmp.size() >= csumOff + 4) {
            std::memset(tmp.data() + csumOff, 0, 4);
        }
        return Crc32c::Raw(tmp, 0xFFFFFFFFU);
    }

    static uint32_t ComputeDescriptorTailChecksum(uint32_t csumSeed, const std::vector<uint8_t>& descBlock) {
        if (descBlock.size() < sizeof(Jbd2BlockTail)) return 0;
        std::vector<uint8_t> tmp = descBlock;
        std::memset(tmp.data() + tmp.size() - sizeof(Jbd2BlockTail), 0, sizeof(Jbd2BlockTail));
        return Crc32c::UpdateRaw(csumSeed, tmp);
    }

    static uint32_t ComputeTagChecksum(uint32_t csumSeed, uint32_t seq, std::span<const uint8_t> unescapedBlock) noexcept {
        const uint32_t crc = Crc32c::UpdateRawU32BE(csumSeed, seq);
        return Crc32c::UpdateRaw(crc, unescapedBlock);
    }

    static uint32_t ComputeCommitChecksum(uint32_t csumSeed, const std::vector<uint8_t>& commitBlock) {
        std::vector<uint8_t> tmp = commitBlock;
        constexpr size_t chksumOff = offsetof(Jbd2CommitHeader, h_chksum);
        constexpr size_t chksumLen = sizeof(uint32_t) * 8;
        if (tmp.size() >= chksumOff + chksumLen) {
            std::memset(tmp.data() + chksumOff, 0, chksumLen);
        }
        return Crc32c::UpdateRaw(csumSeed, tmp);
    }

    static bool Format(IBlockDevice& dev,
                       uint32_t blockSize,
                       const std::vector<uint64_t>& physBlocks,
                       const uint8_t uuid[16]) {
        if (blockSize < 1024 || physBlocks.size() < 4) return false;

        std::vector<uint8_t> zeroBlk(blockSize, 0);
        for (size_t i = 1; i < physBlocks.size(); ++i) {
            if (!dev.writeBytes(physBlocks[i] * static_cast<uint64_t>(blockSize), blockSize, zeroBlk.data())) {
                return false;
            }
        }

        std::vector<uint8_t> jsbBlk(blockSize, 0);
        WriteBE32(jsbBlk.data() + 0, JBD2_MAGIC_NUMBER);
        WriteBE32(jsbBlk.data() + 4, JBD2_SUPERBLOCK_V2);
        WriteBE32(jsbBlk.data() + 8, 0);
        WriteBE32(jsbBlk.data() + offsetof(Jbd2SuperBlock, s_blocksize), blockSize);
        WriteBE32(jsbBlk.data() + offsetof(Jbd2SuperBlock, s_maxlen), static_cast<uint32_t>(physBlocks.size()));
        WriteBE32(jsbBlk.data() + offsetof(Jbd2SuperBlock, s_first), 1);
        WriteBE32(jsbBlk.data() + offsetof(Jbd2SuperBlock, s_sequence), 1);
        WriteBE32(jsbBlk.data() + offsetof(Jbd2SuperBlock, s_start), 0);
        WriteBE32(jsbBlk.data() + offsetof(Jbd2SuperBlock, s_errno), 0);
        WriteBE32(jsbBlk.data() + offsetof(Jbd2SuperBlock, s_feature_incompat),
                  JBD2_FEATURE_INCOMPAT_64BIT | JBD2_FEATURE_INCOMPAT_CSUM_V3);
        std::memcpy(jsbBlk.data() + offsetof(Jbd2SuperBlock, s_uuid), uuid, 16);
        WriteBE32(jsbBlk.data() + offsetof(Jbd2SuperBlock, s_nr_users), 1);
        jsbBlk[offsetof(Jbd2SuperBlock, s_checksum_type)] = JBD2_CRC32C_CHKSUM;

        const uint32_t csum = ComputeSuperBlockChecksum(jsbBlk);
        WriteBE32(jsbBlk.data() + offsetof(Jbd2SuperBlock, s_checksum), csum);

        return dev.writeBytes(physBlocks[0] * static_cast<uint64_t>(blockSize), blockSize, jsbBlk.data());
    }

    bool Load() {
        loaded_ = false;
        if (!device_ || blockSize_ < 1024 || physBlocks_.size() < 4) return false;

        std::vector<uint8_t> jsbBlk(blockSize_, 0);
        if (!readJournalSlot(0, jsbBlk)) return false;

        if (!validateSuperBlockBuffer(jsbBlk, nullptr)) return false;

        jsbRaw_.assign(jsbBlk.begin(), jsbBlk.begin() + sizeof(Jbd2SuperBlock));
        maxLen_ = ReadBE32(jsbRaw_.data() + offsetof(Jbd2SuperBlock, s_maxlen));
        firstSlot_ = ReadBE32(jsbRaw_.data() + offsetof(Jbd2SuperBlock, s_first));
        nextSeq_ = ReadBE32(jsbRaw_.data() + offsetof(Jbd2SuperBlock, s_sequence));
        activeStart_ = ReadBE32(jsbRaw_.data() + offsetof(Jbd2SuperBlock, s_start));
        activeStartSeq_ = nextSeq_;
        writeCursor_ = (activeStart_ >= firstSlot_ && activeStart_ < maxLen_) ? activeStart_ : firstSlot_;
        incompatFeatures_ = ReadBE32(jsbRaw_.data() + offsetof(Jbd2SuperBlock, s_feature_incompat));
        csumSeed_ = ComputeUuidSeed(jsbRaw_.data() + offsetof(Jbd2SuperBlock, s_uuid));
        loaded_ = true;
        return true;
    }

    [[nodiscard]] bool IsLoaded() const noexcept { return loaded_; }
    [[nodiscard]] bool IsDirty() const noexcept { return loaded_ && activeStart_ != 0; }
    [[nodiscard]] uint32_t NextSequence() const noexcept { return nextSeq_; }
    [[nodiscard]] uint32_t ActiveStartSlot() const noexcept { return activeStart_; }
    [[nodiscard]] uint32_t RingCapacity() const noexcept {
        return (maxLen_ > firstSlot_) ? (maxLen_ - firstSlot_) : 0;
    }
    [[nodiscard]] const std::vector<uint64_t>& PhysicalBlocks() const noexcept { return physBlocks_; }

    bool VerifyOnDisk(std::string* errOut = nullptr, bool* outDirty = nullptr) {
        if (!device_ || blockSize_ < 1024 || physBlocks_.size() < 4) {
            if (errOut) *errOut = "Journal device or physical block list invalid";
            return false;
        }
        std::vector<uint8_t> jsbBlk(blockSize_, 0);
        if (!readJournalSlot(0, jsbBlk)) {
            if (errOut) *errOut = "Failed to read JBD2 superblock";
            return false;
        }
        if (!validateSuperBlockBuffer(jsbBlk, errOut)) {
            return false;
        }
        if (outDirty) {
            *outDirty = (ReadBE32(jsbBlk.data() + offsetof(Jbd2SuperBlock, s_start)) != 0);
        }
        return true;
    }

    // Commits dirty metadata blocks through the JBD2 write-ahead journal.
    // When checkpointToHome == true: writes tx to journal, flushes, writes home blocks,
    // flushes, and marks journal clean (s_start = 0).
    // When checkpointToHome == false (crash simulation): writes tx to journal, updates
    // s_start != 0, flushes, and intentionally skips checkpointing home blocks!
    bool CommitBlocks(const std::map<uint64_t, std::vector<uint8_t>>& dirtyBlocks,
                      bool checkpointToHome = true) {
        if (!loaded_ || !device_ || device_->isReadOnly() || dirtyBlocks.empty()) {
            return false;
        }

        const uint32_t ringLen = RingCapacity();
        const size_t tagsPerDesc =
            (blockSize_ - sizeof(Jbd2Header) - sizeof(Jbd2BlockTail)) / sizeof(Jbd2BlockTag3);
        if (tagsPerDesc == 0 || ringLen < 3) return false;

        const size_t descCount = (dirtyBlocks.size() + tagsPerDesc - 1) / tagsPerDesc;
        const size_t totalSlotsNeeded = descCount + dirtyBlocks.size() + 1;

        if (totalSlotsNeeded > ringLen) {
            if (!checkpointToHome || activeStart_ != 0) return false;
            for (const auto& [physBlk, buf] : dirtyBlocks) {
                if (!writeDiskBlock(physBlk, buf)) return false;
            }
            return device_->flush();
        }

        if (activeStart_ != 0) {
            const uint32_t usedSlots = (writeCursor_ >= activeStart_)
                                           ? (writeCursor_ - activeStart_)
                                           : (ringLen - (activeStart_ - writeCursor_));
            if (usedSlots + totalSlotsNeeded >= ringLen) {
                return false;
            }
        }

        const uint32_t txSeq = nextSeq_;
        const uint32_t txStartSlot = writeCursor_;
        uint32_t cursor = writeCursor_;

        std::vector<std::pair<uint64_t, const std::vector<uint8_t>*>> items;
        items.reserve(dirtyBlocks.size());
        for (const auto& [physBlk, buf] : dirtyBlocks) {
            if (buf.size() != blockSize_) return false;
            items.emplace_back(physBlk, &buf);
        }

        // 1. Write Descriptor Block(s) + Logged Data Blocks into Journal Ring
        size_t idx = 0;
        while (idx < items.size()) {
            const size_t batch = std::min<size_t>(tagsPerDesc, items.size() - idx);
            const uint32_t descSlot = cursor;
            cursor = advanceSlot(cursor);

            std::vector<uint8_t> descBuf(blockSize_, 0);
            WriteBE32(descBuf.data() + 0, JBD2_MAGIC_NUMBER);
            WriteBE32(descBuf.data() + 4, JBD2_DESCRIPTOR_BLOCK);
            WriteBE32(descBuf.data() + 8, txSeq);

            size_t tagOff = sizeof(Jbd2Header);
            for (size_t i = 0; i < batch; ++i) {
                const uint64_t physBlk = items[idx + i].first;
                const auto& origBuf = *items[idx + i].second;

                const uint32_t dataSlot = cursor;
                cursor = advanceSlot(cursor);

                uint32_t flags = JBD2_FLAG_SAME_UUID;
                if (i + 1 == batch) {
                    flags |= JBD2_FLAG_LAST_TAG;
                }

                std::vector<uint8_t> journalCopy = origBuf;
                if (ReadBE32(journalCopy.data()) == JBD2_MAGIC_NUMBER) {
                    flags |= JBD2_FLAG_ESCAPE;
                    WriteBE32(journalCopy.data(), 0);
                }

                const uint32_t tagCsum = ComputeTagChecksum(csumSeed_, txSeq, origBuf);

                WriteBE32(descBuf.data() + tagOff + 0, static_cast<uint32_t>(physBlk & 0xFFFFFFFFULL));
                WriteBE32(descBuf.data() + tagOff + 4, flags);
                WriteBE32(descBuf.data() + tagOff + 8, static_cast<uint32_t>(physBlk >> 32));
                WriteBE32(descBuf.data() + tagOff + 12, tagCsum);
                tagOff += sizeof(Jbd2BlockTag3);

                if (!writeJournalSlot(dataSlot, journalCopy)) return false;
            }

            const uint32_t descCsum = ComputeDescriptorTailChecksum(csumSeed_, descBuf);
            WriteBE32(descBuf.data() + blockSize_ - sizeof(Jbd2BlockTail), descCsum);
            if (!writeJournalSlot(descSlot, descBuf)) return false;

            idx += batch;
        }

        // 2. Write JBD2 Commit Block
        const uint32_t commitSlot = cursor;
        cursor = advanceSlot(cursor);

        std::vector<uint8_t> commitBuf(blockSize_, 0);
        WriteBE32(commitBuf.data() + 0, JBD2_MAGIC_NUMBER);
        WriteBE32(commitBuf.data() + 4, JBD2_COMMIT_BLOCK);
        WriteBE32(commitBuf.data() + 8, txSeq);
        commitBuf[offsetof(Jbd2CommitHeader, h_chksum_type)] = JBD2_CRC32C_CHKSUM;
        commitBuf[offsetof(Jbd2CommitHeader, h_chksum_size)] = 4;
        const uint64_t nowSec = static_cast<uint64_t>(std::time(nullptr));
        WriteBE64(commitBuf.data() + offsetof(Jbd2CommitHeader, h_commit_sec), nowSec);
        WriteBE32(commitBuf.data() + offsetof(Jbd2CommitHeader, h_commit_nsec), 0);

        const uint32_t commitCsum = ComputeCommitChecksum(csumSeed_, commitBuf);
        WriteBE32(commitBuf.data() + offsetof(Jbd2CommitHeader, h_chksum), commitCsum);

        if (!writeJournalSlot(commitSlot, commitBuf)) return false;
        if (!device_->flush()) return false;

        // 3. Persist Dirty Journal Superblock pointing to oldest uncheckpointed tx
        if (activeStart_ == 0) {
            activeStart_ = txStartSlot;
            activeStartSeq_ = txSeq;
        }
        if (!writeSuperBlock(activeStart_, activeStartSeq_)) return false;
        if (!device_->flush()) return false;

        nextSeq_ = txSeq + 1;
        writeCursor_ = cursor;

        if (!checkpointToHome) {
            return true;
        }

        // 4. Checkpoint all blocks to their home physical locations
        for (const auto& [physBlk, bufPtr] : items) {
            if (!writeDiskBlock(physBlk, *bufPtr)) return false;
        }
        if (!device_->flush()) return false;

        // 5. Mark journal clean on disk (s_start = 0, s_sequence = nextSeq_)
        activeStart_ = 0;
        activeStartSeq_ = nextSeq_;
        if (!writeSuperBlock(0, nextSeq_)) return false;
        return device_->flush();
    }

    // Replays all valid committed transactions from the on-disk JBD2 journal
    // into their home physical blocks, then marks the journal clean.
    bool Replay(JournalReplayReport& report) {
        report = JournalReplayReport{};
        if (!device_ || device_->isReadOnly() || blockSize_ < 1024 || physBlocks_.size() < 4) {
            return false;
        }

        if (!Load()) return false;
        report.journalPresent = true;

        if (activeStart_ == 0) {
            report.wasDirty = false;
            report.lastSequence = static_cast<uint32_t>(nextSeq_ - 1U);
            return true;
        }

        report.wasDirty = true;
        const uint32_t ringLen = RingCapacity();
        const bool hasCsumV3 = (incompatFeatures_ & JBD2_FEATURE_INCOMPAT_CSUM_V3) != 0;
        const uint64_t devTotalBlocks = device_->getTotalBytes() / static_cast<uint64_t>(blockSize_);

        uint32_t cursor = activeStart_;
        uint32_t expectedSeq = activeStartSeq_;
        uint32_t slotsConsumed = 0;

        std::vector<uint8_t> blk(blockSize_, 0);
        while (slotsConsumed < ringLen) {
            if (!readJournalSlot(cursor, blk)) {
                report.stoppedOnTornTx = true;
                break;
            }
            const uint32_t magic = ReadBE32(blk.data() + 0);
            const uint32_t blockType = ReadBE32(blk.data() + 4);
            const uint32_t seq = ReadBE32(blk.data() + 8);

            if (magic != JBD2_MAGIC_NUMBER || seq != expectedSeq) {
                if (report.transactionsReplayed == 0 ||
                    (magic == JBD2_MAGIC_NUMBER &&
                     static_cast<int32_t>(seq - expectedSeq) > 0)) {
                    report.stoppedOnTornTx = true;
                }
                break;
            }

            if (blockType != JBD2_DESCRIPTOR_BLOCK) {
                report.stoppedOnTornTx = true;
                break;
            }

            std::vector<std::pair<uint64_t, std::vector<uint8_t>>> txBlocks;
            bool txCommitted = false;
            bool txCorrupt = false;

            while (slotsConsumed < ringLen) {
                const uint32_t curMagic = ReadBE32(blk.data() + 0);
                const uint32_t curType = ReadBE32(blk.data() + 4);
                const uint32_t curSeq = ReadBE32(blk.data() + 8);

                if (curMagic != JBD2_MAGIC_NUMBER || curSeq != expectedSeq) {
                    txCorrupt = true;
                    break;
                }

                if (curType == JBD2_COMMIT_BLOCK) {
                    if (hasCsumV3) {
                        const uint32_t storedCsum = ReadBE32(blk.data() + offsetof(Jbd2CommitHeader, h_chksum));
                        const uint32_t calcCsum = ComputeCommitChecksum(csumSeed_, blk);
                        if (storedCsum != calcCsum) {
                            txCorrupt = true;
                            break;
                        }
                    }
                    cursor = advanceSlot(cursor);
                    slotsConsumed++;
                    txCommitted = true;
                    break;
                }

                if (curType != JBD2_DESCRIPTOR_BLOCK) {
                    txCorrupt = true;
                    break;
                }

                if (hasCsumV3) {
                    const uint32_t storedTail = ReadBE32(blk.data() + blockSize_ - sizeof(Jbd2BlockTail));
                    const uint32_t calcTail = ComputeDescriptorTailChecksum(csumSeed_, blk);
                    if (storedTail != calcTail) {
                        txCorrupt = true;
                        break;
                    }
                }

                std::vector<uint8_t> descCopy = blk;
                cursor = advanceSlot(cursor);
                slotsConsumed++;

                size_t tagOff = sizeof(Jbd2Header);
                const size_t tagLimit = blockSize_ - sizeof(Jbd2BlockTail);
                bool sawLastTag = false;

                while (tagOff + sizeof(Jbd2BlockTag3) <= tagLimit) {
                    const uint32_t blkLo = ReadBE32(descCopy.data() + tagOff + 0);
                    const uint32_t flags = ReadBE32(descCopy.data() + tagOff + 4);
                    const uint32_t blkHi = ReadBE32(descCopy.data() + tagOff + 8);
                    const uint32_t tagCsum = ReadBE32(descCopy.data() + tagOff + 12);
                    tagOff += sizeof(Jbd2BlockTag3);

                    if ((flags & JBD2_FLAG_SAME_UUID) == 0) {
                        if (tagOff + 16 > tagLimit) {
                            txCorrupt = true;
                            break;
                        }
                        tagOff += 16;
                    }

                    if (slotsConsumed >= ringLen) {
                        txCorrupt = true;
                        break;
                    }

                    std::vector<uint8_t> dataBuf(blockSize_, 0);
                    if (!readJournalSlot(cursor, dataBuf)) {
                        txCorrupt = true;
                        break;
                    }
                    cursor = advanceSlot(cursor);
                    slotsConsumed++;

                    if (flags & JBD2_FLAG_ESCAPE) {
                        WriteBE32(dataBuf.data(), JBD2_MAGIC_NUMBER);
                    }

                    if (hasCsumV3) {
                        const uint32_t calcTagCsum = ComputeTagChecksum(csumSeed_, expectedSeq, dataBuf);
                        if (calcTagCsum != tagCsum) {
                            txCorrupt = true;
                            break;
                        }
                    }

                    const uint64_t targetPhys = (static_cast<uint64_t>(blkHi) << 32) | blkLo;
                    if (targetPhys >= devTotalBlocks || isJournalPhysBlock(targetPhys)) {
                        txCorrupt = true;
                        break;
                    }
                    txBlocks.emplace_back(targetPhys, std::move(dataBuf));

                    if (flags & JBD2_FLAG_LAST_TAG) {
                        sawLastTag = true;
                        break;
                    }
                }

                if (txCorrupt || !sawLastTag) {
                    txCorrupt = true;
                    break;
                }

                if (slotsConsumed >= ringLen || !readJournalSlot(cursor, blk)) {
                    txCorrupt = true;
                    break;
                }
            }

            if (txCorrupt || !txCommitted) {
                report.stoppedOnTornTx = true;
                break;
            }

            for (const auto& [targetPhys, dataBuf] : txBlocks) {
                if (!writeDiskBlock(targetPhys, dataBuf)) {
                    return false;
                }
            }

            report.transactionsReplayed++;
            report.blocksReplayed += txBlocks.size();
            report.lastSequence = expectedSeq;
            expectedSeq++;
        }

        if (!device_->flush()) return false;

        activeStart_ = 0;
        nextSeq_ = expectedSeq;
        activeStartSeq_ = expectedSeq;
        writeCursor_ = firstSlot_;
        if (!writeSuperBlock(0, nextSeq_)) return false;
        return device_->flush();
    }

private:
    bool validateSuperBlockBuffer(const std::vector<uint8_t>& jsbBlk,
                                  std::string* errOut) const {
        if (jsbBlk.size() < sizeof(Jbd2SuperBlock)) {
            if (errOut) *errOut = "JBD2 block smaller than superblock";
            return false;
        }

        const uint32_t magic = ReadBE32(jsbBlk.data() + 0);
        const uint32_t btype = ReadBE32(jsbBlk.data() + 4);
        const uint32_t bsz = ReadBE32(jsbBlk.data() + offsetof(Jbd2SuperBlock, s_blocksize));
        const uint32_t maxlen = ReadBE32(jsbBlk.data() + offsetof(Jbd2SuperBlock, s_maxlen));
        const uint32_t first = ReadBE32(jsbBlk.data() + offsetof(Jbd2SuperBlock, s_first));
        const uint32_t start = ReadBE32(jsbBlk.data() + offsetof(Jbd2SuperBlock, s_start));
        const uint32_t incompat = ReadBE32(jsbBlk.data() + offsetof(Jbd2SuperBlock, s_feature_incompat));

        if (magic != JBD2_MAGIC_NUMBER) {
            if (errOut) *errOut = "Invalid JBD2 superblock magic";
            return false;
        }
        if (btype != JBD2_SUPERBLOCK_V1 && btype != JBD2_SUPERBLOCK_V2) {
            if (errOut) *errOut = "Unsupported JBD2 superblock blocktype";
            return false;
        }
        if (bsz != blockSize_) {
            if (errOut) *errOut = "JBD2 block size mismatch";
            return false;
        }
        if (maxlen < 4 || maxlen > physBlocks_.size() || first == 0 || first >= maxlen || (maxlen - first) < 3) {
            if (errOut) *errOut = "Invalid JBD2 geometry";
            return false;
        }
        if (start != 0 && (start < first || start >= maxlen)) {
            if (errOut) *errOut = "Invalid JBD2 s_start ring slot";
            return false;
        }
        if (btype == JBD2_SUPERBLOCK_V2 && (incompat & JBD2_FEATURE_INCOMPAT_CSUM_V3)) {
            const uint8_t csumType = jsbBlk[offsetof(Jbd2SuperBlock, s_checksum_type)];
            if (csumType != JBD2_CRC32C_CHKSUM) {
                if (errOut) *errOut = "Unsupported JBD2 checksum algorithm";
                return false;
            }
            const uint32_t storedCsum = ReadBE32(jsbBlk.data() + offsetof(Jbd2SuperBlock, s_checksum));
            const uint32_t calcCsum = ComputeSuperBlockChecksum(jsbBlk);
            if (storedCsum != calcCsum) {
                if (errOut) *errOut = "JBD2 superblock CRC32C checksum mismatch";
                return false;
            }
        }
        return true;
    }

    bool isJournalPhysBlock(uint64_t physBlk) const noexcept {
        for (uint64_t jb : physBlocks_) {
            if (jb == physBlk) return true;
        }
        return false;
    }

    uint32_t advanceSlot(uint32_t slot) const noexcept {
        return (slot + 1 >= maxLen_) ? firstSlot_ : (slot + 1);
    }

    bool readJournalSlot(uint32_t slot, std::vector<uint8_t>& outBuf) {
        if (!device_ || blockSize_ == 0 || slot >= physBlocks_.size()) return false;
        const uint64_t phys = physBlocks_[slot];
        if (phys > (std::numeric_limits<uint64_t>::max)() / static_cast<uint64_t>(blockSize_)) return false;
        outBuf.resize(blockSize_);
        return device_->readBytes(phys * static_cast<uint64_t>(blockSize_), blockSize_, outBuf.data());
    }

    bool writeJournalSlot(uint32_t slot, const std::vector<uint8_t>& buf) {
        if (!device_ || blockSize_ == 0 || slot >= physBlocks_.size() || buf.size() != blockSize_) return false;
        const uint64_t phys = physBlocks_[slot];
        if (phys > (std::numeric_limits<uint64_t>::max)() / static_cast<uint64_t>(blockSize_)) return false;
        return device_->writeBytes(phys * static_cast<uint64_t>(blockSize_), blockSize_, buf.data());
    }

    bool writeDiskBlock(uint64_t physBlk, const std::vector<uint8_t>& buf) {
        if (!device_ || blockSize_ == 0 || buf.size() != blockSize_) return false;
        const uint64_t devTotalBlocks = device_->getTotalBytes() / static_cast<uint64_t>(blockSize_);
        if (physBlk >= devTotalBlocks) return false;
        return device_->writeBytes(physBlk * static_cast<uint64_t>(blockSize_), blockSize_, buf.data());
    }

    bool writeSuperBlock(uint32_t startSlot, uint32_t seq) {
        if (jsbRaw_.size() < sizeof(Jbd2SuperBlock)) return false;
        std::vector<uint8_t> jsbBlk(blockSize_, 0);
        WriteBE32(jsbRaw_.data() + offsetof(Jbd2SuperBlock, s_start), startSlot);
        WriteBE32(jsbRaw_.data() + offsetof(Jbd2SuperBlock, s_sequence), seq);
        std::memcpy(jsbBlk.data(), jsbRaw_.data(), sizeof(Jbd2SuperBlock));
        const uint32_t csum = ComputeSuperBlockChecksum(jsbBlk);
        WriteBE32(jsbBlk.data() + offsetof(Jbd2SuperBlock, s_checksum), csum);
        WriteBE32(jsbRaw_.data() + offsetof(Jbd2SuperBlock, s_checksum), csum);
        return writeJournalSlot(0, jsbBlk);
    }

    std::shared_ptr<IBlockDevice> device_;
    uint32_t blockSize_{4096};
    std::vector<uint64_t> physBlocks_;
    std::vector<uint8_t> jsbRaw_;
    uint32_t maxLen_{0};
    uint32_t firstSlot_{1};
    uint32_t nextSeq_{1};
    uint32_t activeStart_{0};
    uint32_t activeStartSeq_{1};
    uint32_t writeCursor_{1};
    uint32_t incompatFeatures_{0};
    uint32_t csumSeed_{0};
    bool loaded_{false};
};

} // namespace titanext
