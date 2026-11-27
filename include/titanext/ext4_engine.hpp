#pragma once

#include "titanext/ext4_types.hpp"
#include "titanext/crc32c.hpp"

#include <string>
#include <vector>
#include <memory>
#include <fstream>
#include <iostream>
#include <algorithm>
#include <cstring>
#include <ctime>
#include <sstream>
#include <filesystem>
#include <mutex>
#include <limits>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>
#endif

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
};

class Ext4Engine {
public:
    Ext4Engine() = default;
    ~Ext4Engine() { Close(); }

    Ext4Engine(const Ext4Engine&) = delete;
    Ext4Engine& operator=(const Ext4Engine&) = delete;

    bool Open(const std::string& path, bool readOnly = true) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        CloseLocked();
        filePath_ = path;
        readOnly_ = readOnly;
        sectorSize_ = 512;
        isRawDevice_ = false;
        totalBytes_ = 0;

#ifdef _WIN32
        DWORD access = GENERIC_READ;
        if (!readOnly) access |= GENERIC_WRITE;

        hFile_ = CreateFileA(
            path.c_str(),
            access,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            OPEN_EXISTING,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS,
            nullptr
        );
        if (hFile_ == INVALID_HANDLE_VALUE) {
            return false;
        }

        LARGE_INTEGER liSize{};
        bool gotSize = (GetFileSizeEx(hFile_, &liSize) != FALSE);
        if (gotSize && liSize.QuadPart >= 0) {
            totalBytes_ = static_cast<uint64_t>(liSize.QuadPart);
        } else {
            GET_LENGTH_INFORMATION lenInfo{};
            DWORD bytesReturned = 0;
            if (DeviceIoControl(hFile_, IOCTL_DISK_GET_LENGTH_INFO, nullptr, 0,
                                &lenInfo, sizeof(lenInfo), &bytesReturned, nullptr) &&
                lenInfo.Length.QuadPart >= 0) {
                totalBytes_ = static_cast<uint64_t>(lenInfo.Length.QuadPart);
            }
        }

        if (!gotSize || path.rfind("\\\\.\\", 0) == 0 || path.rfind("\\\\?\\", 0) == 0) {
            isRawDevice_ = true;
            DISK_GEOMETRY geom{};
            DWORD bytesReturned = 0;
            if (DeviceIoControl(hFile_, IOCTL_DISK_GET_DRIVE_GEOMETRY, nullptr, 0,
                                &geom, sizeof(geom), &bytesReturned, nullptr)) {
                uint32_t bps = geom.BytesPerSector;
                if (bps >= 512 && bps <= 65536 && (bps & (bps - 1)) == 0) {
                    sectorSize_ = bps;
                }
            }
        }
#else
        auto mode = std::ios::binary | std::ios::in;
        if (!readOnly) mode |= std::ios::out;
        fileStream_.open(path, mode);
        if (!fileStream_.is_open()) return false;

        fileStream_.seekg(0, std::ios::end);
        auto endPos = fileStream_.tellg();
        if (endPos > 0) totalBytes_ = static_cast<uint64_t>(endPos);
        fileStream_.seekg(0, std::ios::beg);
#endif

        if (!LoadSuperBlockLocked()) {
            CloseLocked();
            return false;
        }
        return true;
    }

    void Close() {
        std::lock_guard<std::mutex> lock(ioMutex_);
        CloseLocked();
    }

    [[nodiscard]] bool IsOpen() const noexcept { return isOpen_; }
    [[nodiscard]] bool IsReadOnly() const noexcept { return readOnly_; }
    [[nodiscard]] uint32_t BlockSize() const noexcept { return blockSize_; }
    [[nodiscard]] uint16_t InodeSize() const noexcept { return inodeSize_; }
    [[nodiscard]] uint64_t TotalBytes() const noexcept { return totalBytes_; }
    [[nodiscard]] const std::string& VolumeLabel() const noexcept { return label_; }
    [[nodiscard]] const Ext4SuperBlock& SuperBlock() const noexcept { return sb_; }
    [[nodiscard]] size_t BlockGroupCount() const noexcept { return groupDescriptors_.size(); }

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
        uint64_t sz = inode.FileSize();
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

    bool CheckAndScrub(ScrubReport& report) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return CheckAndScrubLocked(report);
    }

    static bool FormatVolume(const std::string& path, uint64_t sizeBytes, const std::string& label = "Linux Volume") {
        constexpr uint32_t BLK_SIZE = 4096;
        if (sizeBytes < 16ULL * 1024 * 1024) { // Minimum 16 MB
            sizeBytes = 16ULL * 1024 * 1024;
        }

        uint64_t totalBlocks = sizeBytes / BLK_SIZE;
        constexpr uint32_t blocksPerGroup = 32768;
        uint32_t groupCount = static_cast<uint32_t>((totalBlocks + blocksPerGroup - 1) / blocksPerGroup);
        if (groupCount == 0) groupCount = 1;

        // Ensure inode table fits cleanly inside every block group (including any smaller trailing group)
        uint32_t inodesPerGroup = 8192;
        uint64_t remBlocks = totalBlocks % blocksPerGroup;
        if (groupCount > 1 && remBlocks > 0 && remBlocks < 520) {
            uint64_t maxItableBlks = (remBlocks > 8) ? (remBlocks - 8) : 1;
            inodesPerGroup = static_cast<uint32_t>(std::max<uint64_t>(16, (maxItableBlks * BLK_SIZE) / 256));
            inodesPerGroup = (inodesPerGroup / 16) * 16;
            if (inodesPerGroup < 16) inodesPerGroup = 16;
        }

        uint32_t itableBlocks = (inodesPerGroup * 256) / BLK_SIZE; // 512 blocks when inodesPerGroup == 8192
        uint32_t gdtBytes = groupCount * static_cast<uint32_t>(sizeof(Ext4GroupDesc));
        uint32_t gdtBlocks = (gdtBytes + BLK_SIZE - 1) / BLK_SIZE;
        if (gdtBlocks == 0) gdtBlocks = 1;

        // Preserve canonical Group 0 layout (block 517 for root dir) when gdtBlocks == 1
        uint32_t bg0BlockBitmap = (gdtBlocks == 1) ? 2 : (1 + gdtBlocks);
        uint32_t bg0InodeBitmap = bg0BlockBitmap + 1;
        uint32_t bg0ItableStart = (gdtBlocks == 1) ? 5 : (bg0InodeBitmap + 1);
        uint32_t rootDirBlockNum = bg0ItableStart + itableBlocks; // Block 517 when gdtBlocks == 1
        uint32_t welcomeBlockNum = rootDirBlockNum + 1;           // Block 518 when gdtBlocks == 1

        if (welcomeBlockNum + 1 >= totalBlocks) return false;

        auto setBit = [](std::vector<uint8_t>& bmp, uint32_t bit) {
            size_t byteIdx = bit / 8;
            if (byteIdx < bmp.size()) {
                bmp[byteIdx] |= static_cast<uint8_t>(1U << (bit % 8));
            }
        };

        // Build Group Descriptors for ALL block groups
        std::vector<Ext4GroupDesc> gds(groupCount);
        uint64_t totalFreeBlocks = 0;
        uint64_t totalFreeInodes = 0;

        for (uint32_t g = 0; g < groupCount; ++g) {
            uint64_t groupStart = static_cast<uint64_t>(g) * blocksPerGroup;
            uint32_t blocksInGroup = static_cast<uint32_t>(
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
                // Blocks 0..welcomeBlockNum are all reserved/allocated in Group 0
                usedInGroup = welcomeBlockNum + 1;
                usedInodesInGroup = 11; // Inodes 1..10 reserved + Inode 11 (README.txt)
                gd.bg_used_dirs_count_lo = 1;
            } else {
                bBmpBlk = groupStart;
                iBmpBlk = groupStart + 1;
                iTblBlk = groupStart + 2;
                usedInGroup = 2 + itableBlocks;
                usedInodesInGroup = 0;
            }

            uint32_t freeInGroup = (blocksInGroup > usedInGroup) ? (blocksInGroup - usedInGroup) : 0;
            uint32_t freeInodesInGroup = (inodesPerGroup > usedInodesInGroup) ? (inodesPerGroup - usedInodesInGroup) : 0;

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

            totalFreeBlocks += freeInGroup;
            totalFreeInodes += freeInodesInGroup;
        }

        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out.is_open()) return false;

        // Pre-allocate full image size cleanly (sparse/zero-filled)
        std::vector<uint8_t> zeroBlock(BLK_SIZE, 0);
        if (totalBlocks > 0) {
            out.seekp(static_cast<std::streamoff>((totalBlocks - 1) * BLK_SIZE), std::ios::beg);
            out.write(reinterpret_cast<const char*>(zeroBlock.data()), BLK_SIZE);
            if (!out.good()) return false;
        }

        auto writeBlockAt = [&](uint64_t blkNum, const void* data) -> bool {
            out.seekp(static_cast<std::streamoff>(blkNum * BLK_SIZE), std::ios::beg);
            out.write(reinterpret_cast<const char*>(data), BLK_SIZE);
            return out.good();
        };

        const uint32_t nowSec = static_cast<uint32_t>(std::time(nullptr));

        // Block 0: Padding (1024 bytes) + Superblock (1024 bytes)
        std::vector<uint8_t> block0(BLK_SIZE, 0);
        Ext4SuperBlock sb{};
        sb.s_inodes_count = groupCount * inodesPerGroup;
        sb.s_blocks_count_lo = static_cast<uint32_t>(totalBlocks & 0xFFFFFFFFULL);
        sb.s_blocks_count_hi = static_cast<uint32_t>((totalBlocks >> 32) & 0xFFFFFFFFULL);
        sb.s_free_blocks_count_lo = static_cast<uint32_t>(totalFreeBlocks & 0xFFFFFFFFULL);
        sb.s_free_blocks_count_hi = static_cast<uint32_t>((totalFreeBlocks >> 32) & 0xFFFFFFFFULL);
        sb.s_free_inodes_count = static_cast<uint32_t>(totalFreeInodes);
        sb.s_first_data_block = 0; // For 4KB blocks
        sb.s_log_block_size = 2;   // 1024 << 2 = 4096
        sb.s_log_cluster_size = 2;
        sb.s_blocks_per_group = blocksPerGroup;
        sb.s_clusters_per_group = blocksPerGroup;
        sb.s_inodes_per_group = inodesPerGroup;
        sb.s_wtime = nowSec;
        sb.s_mkfs_time = nowSec;
        sb.s_magic = EXT4_SUPER_MAGIC;
        sb.s_state = 1; // Cleanly unmounted
        sb.s_errors = 1;
        sb.s_minor_rev_level = 0;
        sb.s_creator_os = 0; // Linux
        sb.s_rev_level = 1;  // Dynamic
        sb.s_first_ino = 11; // Standard first user inode
        sb.s_inode_size = 256;
        sb.s_desc_size = 64; // 64-byte group descriptors (EXT4_FEATURE_INCOMPAT_64BIT)
        sb.s_feature_compat = EXT4_FEATURE_COMPAT_DIR_INDEX;
        sb.s_feature_incompat = EXT4_FEATURE_INCOMPAT_FILETYPE | EXT4_FEATURE_INCOMPAT_EXTENTS | EXT4_FEATURE_INCOMPAT_64BIT;
        sb.s_feature_ro_compat = EXT4_FEATURE_RO_COMPAT_SPARSE_SUPER | EXT4_FEATURE_RO_COMPAT_LARGE_FILE;

        for (int i = 0; i < 16; ++i) {
            sb.s_uuid[i] = static_cast<uint8_t>((std::rand() ^ (sizeBytes >> (i * 2))) & 0xFF);
        }
        sb.s_uuid[6] = (sb.s_uuid[6] & 0x0F) | 0x40; // UUID v4
        sb.s_uuid[8] = (sb.s_uuid[8] & 0x3F) | 0x80; // Variant RFC 4122

        std::strncpy(sb.s_volume_name, label.c_str(), sizeof(sb.s_volume_name) - 1);
        std::memcpy(block0.data() + 1024, &sb, sizeof(sb));
        if (!writeBlockAt(0, block0.data())) return false;

        // Blocks 1..gdtBlocks: Group Descriptors Table (ALL groups)
        std::vector<uint8_t> gdtBuf(static_cast<size_t>(gdtBlocks) * BLK_SIZE, 0);
        std::memcpy(gdtBuf.data(), gds.data(), gdtBytes);
        for (uint32_t b = 0; b < gdtBlocks; ++b) {
            if (!writeBlockAt(1ULL + b, gdtBuf.data() + static_cast<size_t>(b) * BLK_SIZE)) return false;
        }

        // Write bitmaps for ALL block groups
        for (uint32_t g = 0; g < groupCount; ++g) {
            uint64_t groupStart = static_cast<uint64_t>(g) * blocksPerGroup;
            uint32_t blocksInGroup = static_cast<uint32_t>(
                std::min<uint64_t>(blocksPerGroup, totalBlocks - groupStart));

            const auto& gd = gds[g];
            uint64_t bBmpBlk = (static_cast<uint64_t>(gd.bg_block_bitmap_hi) << 32) | gd.bg_block_bitmap_lo;
            uint64_t iBmpBlk = (static_cast<uint64_t>(gd.bg_inode_bitmap_hi) << 32) | gd.bg_inode_bitmap_lo;

            // Block allocation bitmap
            std::vector<uint8_t> blockBitmap(BLK_SIZE, 0);
            uint32_t usedCount = (g == 0) ? (welcomeBlockNum + 1) : (2 + itableBlocks);
            for (uint32_t bit = 0; bit < usedCount && bit < blocksInGroup; ++bit) {
                setBit(blockBitmap, bit);
            }
            // Mark out-of-range tail bits as used per ext4 spec
            for (uint32_t bit = blocksInGroup; bit < BLK_SIZE * 8; ++bit) {
                setBit(blockBitmap, bit);
            }
            if (!writeBlockAt(bBmpBlk, blockBitmap.data())) return false;

            // Inode allocation bitmap
            std::vector<uint8_t> inodeBitmap(BLK_SIZE, 0);
            if (g == 0) {
                for (uint32_t bit = 0; bit < 11 && bit < inodesPerGroup; ++bit) {
                    setBit(inodeBitmap, bit); // Inodes 1..11 allocated
                }
            }
            for (uint32_t bit = inodesPerGroup; bit < BLK_SIZE * 8; ++bit) {
                setBit(inodeBitmap, bit);
            }
            if (!writeBlockAt(iBmpBlk, inodeBitmap.data())) return false;
        }

        // Group 0 Inode Table first block (Root Inode #2, README.txt Inode #11)
        const std::string welcomeMsg = "Welcome to TitanExt on Windows NT!\r\nClean-room Ext4 storage engine and WinFsp user-mode filesystem driver.\r\n";

        std::vector<uint8_t> itableBlock(BLK_SIZE, 0);
        Ext4Inode rootInode{};
        rootInode.i_mode = EXT4_S_IFDIR | 0755;
        rootInode.i_links_count = 2; // ., ..
        rootInode.i_size_lo = BLK_SIZE;
        rootInode.i_atime = nowSec;
        rootInode.i_ctime = nowSec;
        rootInode.i_mtime = nowSec;
        rootInode.i_blocks_lo = 8; // 8 * 512 bytes = 4096
        rootInode.i_flags = EXT4_EXTENTS_FL;

        auto* extHdr = reinterpret_cast<Ext4ExtentHeader*>(rootInode.i_block);
        extHdr->eh_magic = EXT4_EXT_MAGIC;
        extHdr->eh_entries = 1;
        extHdr->eh_max = 4;
        extHdr->eh_depth = 0; // Leaf

        auto* extLeaf = reinterpret_cast<Ext4Extent*>(rootInode.i_block + sizeof(Ext4ExtentHeader));
        extLeaf->ee_block = 0;
        extLeaf->ee_len = 1;
        extLeaf->SetPhysicalBlock(rootDirBlockNum);

        std::memcpy(itableBlock.data() + 256, &rootInode, sizeof(rootInode));

        // Inode #11: README.txt
        Ext4Inode readmeInode{};
        readmeInode.i_mode = EXT4_S_IFREG | 0644;
        readmeInode.i_links_count = 1;
        readmeInode.i_size_lo = static_cast<uint32_t>(welcomeMsg.size());
        readmeInode.i_atime = nowSec;
        readmeInode.i_ctime = nowSec;
        readmeInode.i_mtime = nowSec;
        readmeInode.i_blocks_lo = 8;
        readmeInode.i_flags = EXT4_EXTENTS_FL;

        auto* rExtHdr = reinterpret_cast<Ext4ExtentHeader*>(readmeInode.i_block);
        rExtHdr->eh_magic = EXT4_EXT_MAGIC;
        rExtHdr->eh_entries = 1;
        rExtHdr->eh_max = 4;
        rExtHdr->eh_depth = 0;

        auto* rExtLeaf = reinterpret_cast<Ext4Extent*>(readmeInode.i_block + sizeof(Ext4ExtentHeader));
        rExtLeaf->ee_block = 0;
        rExtLeaf->ee_len = 1;
        rExtLeaf->SetPhysicalBlock(welcomeBlockNum);

        std::memcpy(itableBlock.data() + (10 * 256), &readmeInode, sizeof(readmeInode));
        if (!writeBlockAt(bg0ItableStart, itableBlock.data())) return false;

        // Root Directory Data Block: '.', '..', and 'README.txt'
        std::vector<uint8_t> rootDirBlock(BLK_SIZE, 0);
        auto* dot = reinterpret_cast<Ext4DirEntry2*>(rootDirBlock.data());
        dot->inode = EXT4_ROOT_INO;
        dot->rec_len = 12;
        dot->name_len = 1;
        dot->file_type = EXT4_FT_DIR;
        dot->name[0] = '.';

        auto* dotdot = reinterpret_cast<Ext4DirEntry2*>(rootDirBlock.data() + 12);
        dotdot->inode = EXT4_ROOT_INO;
        dotdot->rec_len = 12;
        dotdot->name_len = 2;
        dotdot->file_type = EXT4_FT_DIR;
        dotdot->name[0] = '.';
        dotdot->name[1] = '.';

        auto* readmeEnt = reinterpret_cast<Ext4DirEntry2*>(rootDirBlock.data() + 24);
        readmeEnt->inode = 11;
        readmeEnt->rec_len = static_cast<uint16_t>(BLK_SIZE - 24);
        readmeEnt->name_len = 10;
        readmeEnt->file_type = EXT4_FT_REG_FILE;
        std::memcpy(readmeEnt->name, "README.txt", 10);

        if (!writeBlockAt(rootDirBlockNum, rootDirBlock.data())) return false;

        // README.txt Data Block
        std::vector<uint8_t> dataBlock(BLK_SIZE, 0);
        std::memcpy(dataBlock.data(), welcomeMsg.data(), welcomeMsg.size());
        if (!writeBlockAt(welcomeBlockNum, dataBlock.data())) return false;

        out.flush();
        return out.good();
    }

private:
    static constexpr uint32_t MAX_EXTENT_DEPTH = 5;
    static constexpr size_t   MAX_EXTENTS_COUNT = 1048576;
    static constexpr uint64_t MAX_DIR_READ_SIZE = 16ULL * 1024 * 1024;
    static constexpr uint64_t MAX_GROUP_COUNT   = 1048576ULL;
    static constexpr uint64_t MAX_GDT_BYTES     = 64ULL * 1024 * 1024;

    void CloseLocked() {
#ifdef _WIN32
        if (hFile_ != INVALID_HANDLE_VALUE && hFile_ != nullptr) {
            CloseHandle(hFile_);
            hFile_ = INVALID_HANDLE_VALUE;
        }
#else
        if (fileStream_.is_open()) {
            fileStream_.close();
        }
#endif
        isOpen_ = false;
        isRawDevice_ = false;
        groupDescriptors_.clear();
    }

#ifdef _WIN32
    bool ReadFileOverlappedExact(uint64_t offset, size_t size, void* outBuf) {
        auto* dst = static_cast<uint8_t*>(outBuf);
        size_t totalRead = 0;
        while (totalRead < size) {
            uint64_t curOff = offset + totalRead;
            DWORD toRead = static_cast<DWORD>(std::min<size_t>(size - totalRead, 16ULL * 1024 * 1024));
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(curOff & 0xFFFFFFFFULL);
            ov.OffsetHigh = static_cast<DWORD>(curOff >> 32);
            DWORD bytesRead = 0;
            if (!ReadFile(hFile_, dst + totalRead, toRead, &bytesRead, &ov) || bytesRead == 0) {
                return false;
            }
            totalRead += bytesRead;
        }
        return true;
    }

    bool ReadBytesSectorAlignedLocked(uint64_t offset, size_t size, void* outBuf) {
        const uint64_t sec = sectorSize_ ? sectorSize_ : 512U;
        if (offset > (std::numeric_limits<uint64_t>::max)() - size) return false;
        auto* dst = static_cast<uint8_t*>(outBuf);
        size_t done = 0;
        constexpr size_t MAX_BOUNCE = 1024 * 1024; // 1 MiB bounce chunk
        std::vector<uint8_t> bounce;

        while (done < size) {
            uint64_t curOff = offset + done;
            uint64_t alignedStart = (curOff / sec) * sec;
            size_t headPad = static_cast<size_t>(curOff - alignedStart);
            size_t maxPayload = (MAX_BOUNCE > headPad) ? (MAX_BOUNCE - headPad) : static_cast<size_t>(sec);
            size_t step = std::min<size_t>(size - done, maxPayload);
            uint64_t alignedLen = ((headPad + step + sec - 1) / sec) * sec;

            if (bounce.size() < alignedLen) {
                bounce.resize(static_cast<size_t>(alignedLen));
            }
            if (!ReadFileOverlappedExact(alignedStart, static_cast<size_t>(alignedLen), bounce.data())) {
                return false;
            }
            std::memcpy(dst + done, bounce.data() + headPad, step);
            done += step;
        }
        return true;
    }
#endif

    bool ReadBytesLocked(uint64_t offset, size_t size, void* outBuf) {
        if (!outBuf || size == 0) return true;

#ifdef _WIN32
        if (hFile_ == INVALID_HANDLE_VALUE || hFile_ == nullptr) return false;
        const uint64_t sec = sectorSize_ ? sectorSize_ : 512U;
        const bool unaligned = ((offset % sec) != 0) || ((size % sec) != 0);
        if (isRawDevice_ && unaligned) {
            return ReadBytesSectorAlignedLocked(offset, size, outBuf);
        }
        if (ReadFileOverlappedExact(offset, size, outBuf)) {
            return true;
        }
        if (unaligned && GetLastError() == ERROR_INVALID_PARAMETER) {
            isRawDevice_ = true;
            return ReadBytesSectorAlignedLocked(offset, size, outBuf);
        }
        return false;
#else
        if (!fileStream_.is_open()) return false;
        fileStream_.clear();
        fileStream_.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
        if (!fileStream_.good()) return false;
        fileStream_.read(reinterpret_cast<char*>(outBuf), static_cast<std::streamsize>(size));
        return fileStream_.gcount() == static_cast<std::streamsize>(size);
#endif
    }

    bool WriteBytesLocked(uint64_t offset, size_t size, const void* inBuf) {
        if (readOnly_ || !inBuf || size == 0) return false;

#ifdef _WIN32
        if (hFile_ == INVALID_HANDLE_VALUE || hFile_ == nullptr) return false;
        const auto* src = static_cast<const uint8_t*>(inBuf);
        size_t totalWritten = 0;
        while (totalWritten < size) {
            uint64_t curOff = offset + totalWritten;
            DWORD toWrite = static_cast<DWORD>(std::min<size_t>(size - totalWritten, 16ULL * 1024 * 1024));
            OVERLAPPED ov{};
            ov.Offset = static_cast<DWORD>(curOff & 0xFFFFFFFFULL);
            ov.OffsetHigh = static_cast<DWORD>(curOff >> 32);
            DWORD written = 0;
            if (!WriteFile(hFile_, src + totalWritten, toWrite, &written, &ov) || written == 0) {
                return false;
            }
            totalWritten += written;
        }
        return true;
#else
        if (!fileStream_.is_open()) return false;
        fileStream_.clear();
        fileStream_.seekp(static_cast<std::streamoff>(offset), std::ios::beg);
        fileStream_.write(reinterpret_cast<const char*>(inBuf), static_cast<std::streamsize>(size));
        return fileStream_.good();
#endif
    }

    bool ReadBlockLocked(uint64_t blockIndex, std::vector<uint8_t>& outBlock) {
        if (blockIndex >= totalBlocks_) return false;
        outBlock.resize(blockSize_);
        uint64_t offset = blockIndex * static_cast<uint64_t>(blockSize_);
        return ReadBytesLocked(offset, blockSize_, outBlock.data());
    }

    bool LoadSuperBlockLocked() {
        std::vector<uint8_t> sbBuffer(1024, 0);
        if (!ReadBytesLocked(1024, 1024, sbBuffer.data())) {
            return false;
        }

        std::memcpy(&sb_, sbBuffer.data(), sizeof(Ext4SuperBlock));
        if (sb_.s_magic != EXT4_SUPER_MAGIC) {
            return false;
        }

        // Validate block size log (1024 .. 65536 bytes)
        if (sb_.s_log_block_size > 6) {
            return false;
        }
        blockSize_ = 1024U << sb_.s_log_block_size;

        if (sb_.s_blocks_per_group == 0 || sb_.s_inodes_per_group == 0 || sb_.s_inodes_count == 0) {
            return false;
        }

        // Validate inode size (rev 0 ext2 defaults to 128 bytes)
        if (sb_.s_rev_level == 0) {
            inodeSize_ = static_cast<uint16_t>(EXT4_GOOD_OLD_INODE_SIZE);
        } else {
            uint16_t sz = sb_.s_inode_size;
            if (sz < EXT4_GOOD_OLD_INODE_SIZE || sz > blockSize_ || (sz & (sz - 1)) != 0) {
                return false;
            }
            inodeSize_ = sz;
        }

        uint64_t totalBlocks = sb_.s_blocks_count_lo;
        if (sb_.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
            totalBlocks |= (static_cast<uint64_t>(sb_.s_blocks_count_hi) << 32);
        }
        if (totalBlocks == 0 || sb_.s_first_data_block >= totalBlocks) {
            return false;
        }
        totalBlocks_ = totalBlocks;

        if (totalBytes_ == 0) {
            totalBytes_ = totalBlocks_ * static_cast<uint64_t>(blockSize_);
        }

        char labelBuf[17]{0};
        std::memcpy(labelBuf, sb_.s_volume_name, 16);
        label_ = labelBuf;
        if (label_.empty()) label_ = "Linux Volume";

        // Compute and bound block group count
        uint64_t effectiveBlocks = totalBlocks_ - sb_.s_first_data_block;
        uint64_t groupCount64 = (effectiveBlocks + sb_.s_blocks_per_group - 1) / sb_.s_blocks_per_group;
        if (groupCount64 == 0 || groupCount64 > MAX_GROUP_COUNT) {
            return false;
        }
        uint32_t groupCount = static_cast<uint32_t>(groupCount64);

        size_t descSize = 32;
        if (sb_.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
            descSize = (sb_.s_desc_size == 0) ? 64 : sb_.s_desc_size;
            if (descSize < 64 || descSize > 1024 || (descSize & (descSize - 1)) != 0) {
                return false;
            }
        }

        uint64_t gdtSize64 = static_cast<uint64_t>(groupCount) * descSize;
        if (gdtSize64 == 0 || gdtSize64 > MAX_GDT_BYTES) {
            return false;
        }

        uint64_t gdtBlock = (blockSize_ == 1024) ? 2 : 1;
        uint64_t gdtOffset = gdtBlock * static_cast<uint64_t>(blockSize_);

        std::vector<uint8_t> gdtRaw(static_cast<size_t>(gdtSize64), 0);
        if (!ReadBytesLocked(gdtOffset, gdtRaw.size(), gdtRaw.data())) {
            return false;
        }

        groupDescriptors_.resize(groupCount);
        const size_t copyDescBytes = std::min<size_t>(descSize, sizeof(Ext4GroupDesc));
        for (uint32_t i = 0; i < groupCount; ++i) {
            std::memset(&groupDescriptors_[i], 0, sizeof(Ext4GroupDesc));
            std::memcpy(&groupDescriptors_[i], gdtRaw.data() + (static_cast<size_t>(i) * descSize), copyDescBytes);
        }

        isOpen_ = true;
        return true;
    }

    bool ReadInodeLocked(uint32_t ino, Ext4Inode& outInode) {
        std::memset(&outInode, 0, sizeof(Ext4Inode));
        if (!isOpen_ || ino == 0 || ino > sb_.s_inodes_count || sb_.s_inodes_per_group == 0) {
            return false;
        }

        uint32_t group = (ino - 1) / sb_.s_inodes_per_group;
        uint32_t index = (ino - 1) % sb_.s_inodes_per_group;

        if (group >= groupDescriptors_.size()) return false;
        const auto& gd = groupDescriptors_[group];

        uint64_t inodeTableBlock = gd.bg_inode_table_lo;
        if (sb_.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) {
            inodeTableBlock |= (static_cast<uint64_t>(gd.bg_inode_table_hi) << 32);
        }
        if (inodeTableBlock == 0 || inodeTableBlock >= totalBlocks_) return false;

        uint64_t byteOffset = (inodeTableBlock * static_cast<uint64_t>(blockSize_)) +
                              (static_cast<uint64_t>(index) * static_cast<uint64_t>(inodeSize_));
        std::vector<uint8_t> inodeRaw(inodeSize_, 0);
        if (!ReadBytesLocked(byteOffset, inodeSize_, inodeRaw.data())) {
            return false;
        }

        std::memcpy(&outInode, inodeRaw.data(), std::min<size_t>(inodeSize_, sizeof(Ext4Inode)));
        return true;
    }

    bool ResolveExtentsLocked(const Ext4Inode& inode, std::vector<FileExtentMapping>& outMappings) {
        outMappings.clear();
        if (!inode.HasExtents()) return false;

        const auto* hdr = reinterpret_cast<const Ext4ExtentHeader*>(inode.i_block);
        if (hdr->eh_magic != EXT4_EXT_MAGIC) return false;
        if (hdr->eh_depth > MAX_EXTENT_DEPTH) return false;

        constexpr size_t maxInlineEntries = (sizeof(inode.i_block) - sizeof(Ext4ExtentHeader)) / sizeof(Ext4Extent);
        return TraverseExtentTreeLocked(hdr, maxInlineEntries, hdr->eh_depth, outMappings);
    }

    bool TraverseExtentTreeLocked(const Ext4ExtentHeader* hdr, size_t maxEntries, uint16_t expectedDepth,
                                  std::vector<FileExtentMapping>& outMappings) {
        if (!hdr || hdr->eh_magic != EXT4_EXT_MAGIC) return false;
        if (hdr->eh_depth != expectedDepth || hdr->eh_depth > MAX_EXTENT_DEPTH) return false;
        if (hdr->eh_entries > maxEntries) return false;

        if (hdr->eh_depth == 0) {
            const auto* extent = reinterpret_cast<const Ext4Extent*>(
                reinterpret_cast<const uint8_t*>(hdr) + sizeof(Ext4ExtentHeader));
            for (uint16_t i = 0; i < hdr->eh_entries; ++i) {
                if (outMappings.size() >= MAX_EXTENTS_COUNT) return false;
                FileExtentMapping m;
                m.logicalBlock = extent[i].ee_block;
                if (extent[i].ee_len > 32768) {
                    m.blockCount = static_cast<uint16_t>(extent[i].ee_len - 32768);
                    m.unwritten = true;
                } else {
                    m.blockCount = extent[i].ee_len;
                    m.unwritten = false;
                }
                m.physicalBlock = extent[i].PhysicalBlock();
                if (m.blockCount > 0) {
                    outMappings.push_back(m);
                }
            }
            return true;
        } else {
            const auto* idx = reinterpret_cast<const Ext4ExtentIdx*>(
                reinterpret_cast<const uint8_t*>(hdr) + sizeof(Ext4ExtentHeader));
            const size_t maxExternalEntries = (blockSize_ - sizeof(Ext4ExtentHeader)) / sizeof(Ext4Extent);
            for (uint16_t i = 0; i < hdr->eh_entries; ++i) {
                std::vector<uint8_t> childBlock;
                if (!ReadBlockLocked(idx[i].LeafBlock(), childBlock)) {
                    return false;
                }
                const auto* childHdr = reinterpret_cast<const Ext4ExtentHeader*>(childBlock.data());
                if (!TraverseExtentTreeLocked(childHdr, maxExternalEntries, static_cast<uint16_t>(expectedDepth - 1), outMappings)) {
                    return false;
                }
            }
            return true;
        }
    }

    bool ResolveIndirectBlockLocked(const Ext4Inode& inode, uint32_t logicalBlock, uint64_t& outPhysicalBlock) {
        outPhysicalBlock = 0;
        uint32_t ptrs[15]{};
        std::memcpy(ptrs, inode.i_block, sizeof(ptrs));

        // Direct blocks: 0..11
        if (logicalBlock < 12) {
            outPhysicalBlock = ptrs[logicalBlock];
            return true;
        }

        const uint64_t ptrsPerBlock = blockSize_ / sizeof(uint32_t);
        if (ptrsPerBlock == 0) return false;
        uint64_t idx = logicalBlock - 12;

        auto readPtrFromBlock = [&](uint32_t blkNum, uint64_t entryIdx, uint32_t& outPtr) -> bool {
            outPtr = 0;
            if (blkNum == 0) return true; // sparse hole
            if (blkNum >= totalBlocks_ || entryIdx >= ptrsPerBlock) return false;
            uint64_t off = static_cast<uint64_t>(blkNum) * static_cast<uint64_t>(blockSize_) +
                           entryIdx * sizeof(uint32_t);
            return ReadBytesLocked(off, sizeof(uint32_t), &outPtr);
        };

        // Single indirect: ptrs[12]
        if (idx < ptrsPerBlock) {
            uint32_t phys = 0;
            if (!readPtrFromBlock(ptrs[12], idx, phys)) return false;
            outPhysicalBlock = phys;
            return true;
        }
        idx -= ptrsPerBlock;

        // Double indirect: ptrs[13]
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

        // Triple indirect: ptrs[14]
        const uint64_t triSpan = dblSpan * ptrsPerBlock;
        if (idx < triSpan) {
            uint32_t l1 = 0;
            if (!readPtrFromBlock(ptrs[14], idx / dblSpan, l1)) return false;
            uint64_t rem = idx % dblSpan;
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

        uint64_t fileSize = inode.FileSize();
        if (fileOffset >= fileSize) return true;

        size_t bytesToRead = static_cast<size_t>(std::min<uint64_t>(static_cast<uint64_t>(size), fileSize - fileOffset));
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
            uint64_t logicalBlock64 = curOffset / blockSize_;
            if (logicalBlock64 > (std::numeric_limits<uint32_t>::max)()) {
                return false;
            }
            uint32_t logicalBlock = static_cast<uint32_t>(logicalBlock64);
            uint32_t blockOffset = static_cast<uint32_t>(curOffset % blockSize_);
            uint32_t chunk = static_cast<uint32_t>(
                std::min<uint64_t>(blockSize_ - blockOffset, bytesToRead - bytesDone));

            uint64_t physicalBlock = 0;
            bool found = false;
            bool unwritten = false;

            if (useExtents) {
                for (const auto& m : mappings) {
                    uint64_t mEnd = static_cast<uint64_t>(m.logicalBlock) + m.blockCount;
                    if (logicalBlock >= m.logicalBlock && logicalBlock < mEnd) {
                        physicalBlock = m.physicalBlock + (logicalBlock - m.logicalBlock);
                        unwritten = m.unwritten;
                        found = true;
                        break;
                    }
                }
            } else {
                if (!ResolveIndirectBlockLocked(inode, logicalBlock, physicalBlock)) {
                    return false;
                }
                found = (physicalBlock != 0);
            }

            if (found && !unwritten && physicalBlock != 0) {
                if (physicalBlock >= totalBlocks_) return false;
                uint64_t diskOffset = (physicalBlock * static_cast<uint64_t>(blockSize_)) + blockOffset;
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

        size_t offset = 0;
        while (offset + 8 <= dirData.size()) {
            const auto* entry = reinterpret_cast<const Ext4DirEntry2*>(dirData.data() + offset);
            if (entry->rec_len < 8 || offset + entry->rec_len > dirData.size()) {
                break;
            }
            if (static_cast<size_t>(8) + entry->name_len > entry->rec_len) {
                break;
            }

            if (entry->inode != 0 && entry->name_len > 0) {
                DirEntryInfo info;
                info.inodeNumber = entry->inode;
                info.fileType = entry->file_type;
                info.name = std::string(entry->name, entry->name_len);

                Ext4Inode childInode{};
                if (ReadInodeLocked(entry->inode, childInode)) {
                    info.size = childInode.FileSize();
                    info.mode = childInode.i_mode;
                    info.mtime = childInode.i_mtime;
                    if (info.fileType == EXT4_FT_UNKNOWN) {
                        info.fileType = ModeToExt4FileType(childInode.i_mode);
                    }
                }
                outEntries.push_back(std::move(info));
            }

            offset += entry->rec_len;
        }
        return true;
    }

    bool ResolvePathLocked(const std::string& path, uint32_t& outIno) {
        if (!isOpen_) return false;
        if (path.empty() || path == "/" || path == "\\") {
            outIno = EXT4_ROOT_INO;
            return true;
        }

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

        uint32_t currentIno = EXT4_ROOT_INO;
        for (const auto& part : parts) {
            std::vector<DirEntryInfo> entries;
            if (!ReadDirectoryLocked(currentIno, entries)) {
                return false;
            }

            bool found = false;
            for (const auto& e : entries) {
                if (e.name == part) {
                    currentIno = e.inodeNumber;
                    found = true;
                    break;
                }
            }
            if (!found) return false;
        }

        outIno = currentIno;
        return true;
    }

    bool CheckAndScrubLocked(ScrubReport& report) {
        report = ScrubReport{};
        if (!isOpen_) return false;

        report.totalBlocks = totalBlocks_;
        report.totalInodes = sb_.s_inodes_count;
        report.volumeLabel = label_;

        // 1. Verify Superblock Magic
        if (sb_.s_magic != EXT4_SUPER_MAGIC) {
            report.errorsDetected++;
            report.isClean = false;
            return false;
        }

        // 2. Validate all Block Group Descriptors
        const bool is64Bit = (sb_.s_feature_incompat & EXT4_FEATURE_INCOMPAT_64BIT) != 0;
        for (size_t i = 0; i < groupDescriptors_.size(); ++i) {
            const auto& gd = groupDescriptors_[i];
            uint64_t bBmp = gd.bg_block_bitmap_lo | (is64Bit ? (static_cast<uint64_t>(gd.bg_block_bitmap_hi) << 32) : 0ULL);
            uint64_t iBmp = gd.bg_inode_bitmap_lo | (is64Bit ? (static_cast<uint64_t>(gd.bg_inode_bitmap_hi) << 32) : 0ULL);
            uint64_t iTbl = gd.bg_inode_table_lo  | (is64Bit ? (static_cast<uint64_t>(gd.bg_inode_table_hi)  << 32) : 0ULL);
            if (bBmp == 0 || iBmp == 0 || iTbl == 0 || bBmp >= totalBlocks_ || iBmp >= totalBlocks_ || iTbl >= totalBlocks_) {
                report.errorsDetected++;
            }
        }

        // 3. Inspect Root Inode
        Ext4Inode rootInode{};
        if (!ReadInodeLocked(EXT4_ROOT_INO, rootInode) || !rootInode.IsDirectory()) {
            report.errorsDetected++;
            report.isClean = false;
        }

        // 4. Inspect Inodes & Directory Tree
        std::vector<DirEntryInfo> rootEntries;
        if (ReadDirectoryLocked(EXT4_ROOT_INO, rootEntries)) {
            report.scannedInodes += rootEntries.size() + 1;
            for (const auto& e : rootEntries) {
                Ext4Inode child{};
                if (!ReadInodeLocked(e.inodeNumber, child)) {
                    report.errorsDetected++;
                } else if (child.HasExtents()) {
                    std::vector<FileExtentMapping> maps;
                    if (!ResolveExtentsLocked(child, maps)) {
                        report.errorsDetected++;
                    } else {
                        for (const auto& m : maps) {
                            report.scannedBlocks += m.blockCount;
                        }
                    }
                }
            }
        }

        report.isClean = (report.errorsDetected == 0);
        return true;
    }

    std::string filePath_;
    bool readOnly_{true};
    bool isOpen_{false};
    bool isRawDevice_{false};
    uint32_t sectorSize_{512};
    uint64_t totalBytes_{0};
    uint64_t totalBlocks_{0};
    uint32_t blockSize_{4096};
    uint16_t inodeSize_{256};
    std::string label_;
    Ext4SuperBlock sb_{};
    std::vector<Ext4GroupDesc> groupDescriptors_;
    mutable std::mutex ioMutex_;

#ifdef _WIN32
    HANDLE hFile_{INVALID_HANDLE_VALUE};
#else
    std::fstream fileStream_;
#endif
};

} // namespace titanext
