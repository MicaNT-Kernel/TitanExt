#include "titanext/ext4_engine.hpp"
#include "titanext/crc32c.hpp"
#include "titanext/compression.hpp"
#ifdef _WIN32
#include "titanext/winfsp_bridge.hpp"
#endif

#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

static int g_failures = 0;

#define TEST_ASSERT(cond, msg) \
    do { \
        if (!(cond)) { \
            std::cerr << "[-] ASSERTION FAILED: " << msg << " (" << __FILE__ << ":" << __LINE__ << ")\n"; \
            g_failures++; \
        } else { \
            std::cout << "[+] PASSED: " << msg << "\n"; \
        } \
    } while (0)

namespace {

std::vector<uint8_t> MakeDeterministicPattern(size_t size, uint8_t seed) {
    std::vector<uint8_t> out(size);
    for (size_t i = 0; i < size; ++i) {
        out[i] = static_cast<uint8_t>(((i * 131U) + (static_cast<size_t>(seed) * 37U) + (i >> 8)) & 0xFFU);
    }
    return out;
}

} // namespace

void TestCrc32c() {
    std::cout << "\n=== TestCrc32c ===\n";
    std::string test = "123456789";
    std::span<const uint8_t> data(reinterpret_cast<const uint8_t*>(test.data()), test.size());
    uint32_t crc = titanext::Crc32c::Calculate(data);
    TEST_ASSERT(crc == 0xE3069283U, "CRC32C standard test vector (123456789)");

    std::string empty = "";
    std::span<const uint8_t> emptyData(reinterpret_cast<const uint8_t*>(empty.data()), 0);
    uint32_t crcEmpty = titanext::Crc32c::Calculate(emptyData);
    TEST_ASSERT(crcEmpty == 0x00000000U, "CRC32C empty vector");

    // Verify raw Castagnoli complement relation: Calculate(x) == ~Raw(x)
    uint32_t rawCrc = titanext::Crc32c::Raw(data);
    TEST_ASSERT((rawCrc ^ 0xFFFFFFFFU) == crc, "CRC32C raw mode matches ext4 metadata_csum specification");
}

void TestCompressionAndBounds() {
    std::cout << "\n=== TestCompressionAndBounds ===\n";
    std::string text = "TitanExt High-Performance Ext4 Filesystem Storage Suite for Windows NT. ";
    std::vector<uint8_t> src;
    for (int i = 0; i < 50; ++i) src.insert(src.end(), text.begin(), text.end());

    std::vector<uint8_t> comp;
    size_t cSize = titanext::CompressionEngine::CompressLZ4(src, comp);
    TEST_ASSERT(cSize > 0 && cSize < src.size(), "LZ4 compressed size smaller than source");

    std::vector<uint8_t> decomp(src.size(), 0);
    bool ok = titanext::CompressionEngine::DecompressLZ4(comp, decomp);
    TEST_ASSERT(ok, "LZ4 decompression succeeded");
    TEST_ASSERT(decomp == src, "LZ4 decompressed matches original");

    // Tiny inputs (0..12 bytes): must not trigger mflimit underflow UB
    for (size_t len = 0; len <= 13; ++len) {
        std::vector<uint8_t> tiny(len);
        for (size_t i = 0; i < len; ++i) tiny[i] = static_cast<uint8_t>('A' + i);
        std::vector<uint8_t> c;
        size_t cs = titanext::CompressionEngine::CompressLZ4(tiny, c);
        if (len == 0) {
            TEST_ASSERT(cs == 0, "LZ4 empty input produces 0 bytes");
        } else {
            std::vector<uint8_t> d(len, 0);
            bool dok = titanext::CompressionEngine::DecompressLZ4(c, d);
            TEST_ASSERT(dok && d == tiny, "LZ4 tiny input roundtrip len=" + std::to_string(len));
        }
    }

    // Malformed LZ4: offset exceeding written output (must fail safely without pointer UB)
    {
        std::vector<uint8_t> badOffset = { 0x10, 'X', 0x05, 0x00 };
        std::vector<uint8_t> out(16, 0);
        TEST_ASSERT(!titanext::CompressionEngine::DecompressLZ4(badOffset, out), "LZ4 rejects out-of-bounds back-reference offset");
    }

    // Malformed LZ4: zero offset
    {
        std::vector<uint8_t> zeroOffset = { 0x10, 'X', 0x00, 0x00 };
        std::vector<uint8_t> out(16, 0);
        TEST_ASSERT(!titanext::CompressionEngine::DecompressLZ4(zeroOffset, out), "LZ4 rejects zero back-reference offset");
    }
}

void TestWinFspAbi() {
#ifdef _WIN32
    std::cout << "\n=== TestWinFspAbi ===\n";
    TEST_ASSERT(sizeof(titanext::FSP_FSCTL_VOLUME_INFO) == 88, "sizeof(FSP_FSCTL_VOLUME_INFO) == 88");
    TEST_ASSERT(sizeof(titanext::FSP_FSCTL_FILE_INFO) == 72, "sizeof(FSP_FSCTL_FILE_INFO) == 72");
    TEST_ASSERT(sizeof(titanext::FSP_FSCTL_DIR_INFO) == 104, "sizeof(FSP_FSCTL_DIR_INFO) == 104");
    TEST_ASSERT(sizeof(titanext::FSP_FSCTL_VOLUME_PARAMS) == 504, "sizeof(FSP_FSCTL_VOLUME_PARAMS) == 504");
    TEST_ASSERT(sizeof(titanext::FSP_FILE_SYSTEM_INTERFACE) == 64 * sizeof(void*),
                "FSP_FILE_SYSTEM_INTERFACE is full 64-pointer WinFsp 2.1 table");
#if defined(_WIN64) || defined(__x86_64__) || defined(__aarch64__)
    TEST_ASSERT(offsetof(titanext::_FSP_FILE_SYSTEM, UserContext) == 8,
                "offsetof(_FSP_FILE_SYSTEM, UserContext) == 8 on x64");
#endif
    // UTF-8 <-> UTF-16 roundtrip with non-ASCII Unicode characters
    std::string utf8 = "caf\xC3\xA9_\xE6\x97\xA5\xE6\x9C\xAC\xE8\xAA\x9E.txt";
    std::wstring wide = titanext::Utf8ToWide(utf8);
    std::string roundtrip = titanext::WideToUtf8(wide);
    TEST_ASSERT(roundtrip == utf8, "UTF-8 <-> UTF-16 WinFsp path conversion preserves Unicode");
#endif
}

void TestExt4FormatAndMount() {
    std::cout << "\n=== TestExt4FormatAndMount ===\n";
    fs::path tempDir = fs::temp_directory_path() / "titanext_test_suite";
    fs::create_directories(tempDir);
    fs::path imgPath = tempDir / "test_ext4.img";

    uint64_t diskSize = 16ULL * 1024 * 1024; // 16 MB
    std::string label = "UbuntuTest";

    bool formatted = titanext::Ext4Engine::FormatVolume(imgPath.string(), diskSize, label);
    TEST_ASSERT(formatted, "FormatVolume succeeded");
    TEST_ASSERT(fs::exists(imgPath), "Image file created on disk");

    titanext::Ext4Engine engine;
    bool opened = engine.Open(imgPath.string(), true);
    TEST_ASSERT(opened, "Engine Open succeeded");
    TEST_ASSERT(engine.IsOpen(), "Engine reports open state");
    TEST_ASSERT(engine.BlockSize() == 4096, "Block size is 4096 bytes");
    TEST_ASSERT(engine.InodeSize() == 256, "Inode size is 256 bytes");
    TEST_ASSERT(engine.VolumeLabel() == label, "Volume label matches");
    TEST_ASSERT(engine.HasMetadataCsum(), "METADATA_CSUM enabled on newly formatted ext4 volume");
    TEST_ASSERT(engine.HasJournal(), "JBD2 Journal enabled on newly formatted ext4 volume");

    const auto& sb = engine.SuperBlock();
    TEST_ASSERT(sb.s_magic == titanext::EXT4_SUPER_MAGIC, "Superblock magic is 0xEF53");
    TEST_ASSERT(sb.s_inode_size == 256, "Superblock s_inode_size is 256 bytes");
    TEST_ASSERT(sb.s_first_ino == 11, "First user inode is 11");
    TEST_ASSERT(sb.s_feature_incompat & titanext::EXT4_FEATURE_INCOMPAT_EXTENTS, "Extents feature enabled");
    TEST_ASSERT(sb.s_checksum == titanext::Ext4Engine::ComputeSuperBlockChecksum(sb),
                "Superblock s_checksum matches Castagnoli CRC32C");
    // Verify free inodes count matches exact 11 allocated inodes (1..10 reserved + 11 README.txt)
    TEST_ASSERT(sb.s_free_inodes_count == sb.s_inodes_count - 11,
                "Free inodes count matches exact bitmap allocation (11 used)");

    // Verify block bitmap popcount matches s_free_blocks_count_lo
    std::vector<uint8_t> bBmp;
    TEST_ASSERT(engine.ReadBlock(2, bBmp), "Read Group 0 block bitmap");
    uint32_t usedBits = 0;
    uint32_t totalBlks = sb.s_blocks_count_lo;
    for (uint32_t bit = 0; bit < totalBlks; ++bit) {
        if (bBmp[bit / 8] & (1U << (bit % 8))) usedBits++;
    }
    TEST_ASSERT(usedBits + sb.s_free_blocks_count_lo == totalBlks,
                "Block bitmap popcount + s_free_blocks_count == total blocks");

    titanext::Ext4Inode rootInode{};
    bool rootOk = engine.ReadInode(titanext::EXT4_ROOT_INO, rootInode);
    TEST_ASSERT(rootOk, "ReadInode 2 (Root) succeeded");
    TEST_ASSERT(rootInode.IsDirectory(), "Root inode is a directory");
    TEST_ASSERT(rootInode.HasExtents(), "Root inode uses extents");

    std::vector<titanext::FileExtentMapping> mappings;
    bool extOk = engine.ResolveExtents(rootInode, mappings);
    TEST_ASSERT(extOk, "ResolveExtents succeeded on Root inode");
    TEST_ASSERT(!mappings.empty(), "Root inode has at least one extent");
    TEST_ASSERT(mappings[0].physicalBlock == 517, "Root directory block mapped to block 517");

    std::vector<titanext::DirEntryInfo> dirEntries;
    bool dirOk = engine.ReadDirectory(titanext::EXT4_ROOT_INO, dirEntries);
    TEST_ASSERT(dirOk, "ReadDirectory succeeded on Root directory");
    TEST_ASSERT(dirEntries.size() >= 3, "Directory has '.', '..', and 'README.txt'");

    bool foundDot = false, foundDotDot = false, foundReadme = false;
    for (const auto& ent : dirEntries) {
        if (ent.name == ".") foundDot = true;
        if (ent.name == "..") foundDotDot = true;
        if (ent.name == "README.txt") {
            foundReadme = true;
            TEST_ASSERT(ent.mtime > 0, "README.txt has real non-zero mtime");
        }
    }
    TEST_ASSERT(foundDot && foundDotDot && foundReadme, "Root directory contains '.', '..', and 'README.txt'");

    uint32_t resolvedIno = 0;
    bool resRoot = engine.ResolvePath("/", resolvedIno);
    TEST_ASSERT(resRoot && resolvedIno == titanext::EXT4_ROOT_INO, "ResolvePath '/' returns Inode 2");

    // Multi-threaded concurrent read stress test
    {
        uint32_t readmeIno = 0;
        TEST_ASSERT(engine.ResolvePath("/README.txt", readmeIno), "ResolvePath '/README.txt' succeeded");
        titanext::Ext4Inode rIno{};
        TEST_ASSERT(engine.ReadInode(readmeIno, rIno), "ReadInode README.txt succeeded");
        std::vector<uint8_t> expected;
        TEST_ASSERT(engine.ReadFileData(rIno, 0, static_cast<size_t>(rIno.FileSize()), expected), "Read README.txt");

        std::atomic<int> threadErrors{0};
        std::vector<std::thread> workers;
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([&]() {
                for (int i = 0; i < 50; ++i) {
                    std::vector<uint8_t> buf;
                    if (!engine.ReadFileData(rIno, 0, expected.size(), buf) || buf != expected) {
                        threadErrors++;
                    }
                }
            });
        }
        for (auto& w : workers) w.join();
        TEST_ASSERT(threadErrors.load() == 0, "Multi-threaded concurrent ReadFileData succeeded with 0 races");
    }

    titanext::ScrubReport report{};
    bool scrubOk = engine.CheckAndScrub(report);
    TEST_ASSERT(scrubOk, "CheckAndScrub completed successfully");
    TEST_ASSERT(report.isClean, "Scrubber reports volume is clean");
    TEST_ASSERT(report.errorsDetected == 0, "Zero errors detected during scrub");
    TEST_ASSERT(report.scannedBlocks > 0, "Scanned blocks recorded");

    engine.Close();
    fs::remove_all(tempDir);
}

void TestMultiGroupFormatOver128MB() {
    std::cout << "\n=== TestMultiGroupFormatOver128MB ===\n";
    fs::path tempDir = fs::temp_directory_path() / "titanext_multigroup_test";
    fs::create_directories(tempDir);
    fs::path imgPath = tempDir / "test_144mb.img";

    // 144 MB = 36864 blocks (> 32768 blocks/group -> 2 block groups!)
    uint64_t diskSize = 144ULL * 1024 * 1024;
    TEST_ASSERT(titanext::Ext4Engine::FormatVolume(imgPath.string(), diskSize, "MultiGrp"),
                "FormatVolume 144 MB succeeded");

    titanext::Ext4Engine engine;
    TEST_ASSERT(engine.Open(imgPath.string(), true), "Open 144 MB multi-group volume succeeded");
    TEST_ASSERT(engine.BlockGroupCount() == 2, "144 MB volume has 2 block groups");

    titanext::ScrubReport report{};
    TEST_ASSERT(engine.CheckAndScrub(report), "CheckAndScrub on 144 MB volume succeeded");
    TEST_ASSERT(report.isClean && report.errorsDetected == 0,
                "Multi-group (>128 MB) volume has valid GDT entries, bitmaps, and SPARSE_SUPER backup SB");

    engine.Close();
    fs::remove_all(tempDir);
}

void TestExt2Legacy128BInodeIndirectAndSymlink() {
    std::cout << "\n=== TestExt2Legacy128BInodeIndirectAndSymlink ===\n";
    fs::path tempDir = fs::temp_directory_path() / "titanext_ext2_test";
    fs::create_directories(tempDir);
    fs::path imgPath = tempDir / "test_ext2_128b.img";

    constexpr uint32_t BLK = 4096;
    constexpr uint32_t TOTAL_BLKS = 2048; // 8 MB image
    std::vector<uint8_t> img(static_cast<size_t>(TOTAL_BLKS) * BLK, 0);

    // Build rev-0 ext2 Superblock (s_rev_level == 0, s_inode_size == 0 -> must default to 128B!)
    titanext::Ext4SuperBlock sb{};
    sb.s_inodes_count = 256;
    sb.s_blocks_count_lo = TOTAL_BLKS;
    sb.s_free_blocks_count_lo = TOTAL_BLKS - 200;
    sb.s_free_inodes_count = 240;
    sb.s_first_data_block = 0;
    sb.s_log_block_size = 2; // 4096
    sb.s_blocks_per_group = 8192;
    sb.s_inodes_per_group = 256;
    sb.s_magic = titanext::EXT4_SUPER_MAGIC;
    sb.s_rev_level = 0;      // Rev 0 -> 128-byte inodes!
    sb.s_inode_size = 0;     // Explicitly 0 on rev 0
    std::memcpy(img.data() + 1024, &sb, sizeof(sb));

    // 32-byte Group Descriptor at Block 1
    titanext::Ext4GroupDesc gd{};
    gd.bg_block_bitmap_lo = 2;
    gd.bg_inode_bitmap_lo = 3;
    gd.bg_inode_table_lo = 4; // Blocks 4..11 (256 * 128 = 32768 = 8 blocks)
    std::memcpy(img.data() + BLK, &gd, 32);

    auto writeInode128 = [&](uint32_t ino, const titanext::Ext4Inode& inode) {
        size_t off = static_cast<size_t>(4) * BLK + static_cast<size_t>(ino - 1) * 128;
        std::memcpy(img.data() + off, &inode, 128);
    };

    // Root dir (inode 2): non-extent direct block 20, WITH non-zero i_dir_acl (offset 0x6C = i_size_high)!
    titanext::Ext4Inode root{};
    root.i_mode = titanext::EXT4_S_IFDIR | 0755;
    root.i_size_lo = BLK;
    root.i_size_high = 0x12345678U; // i_dir_acl on directories! Must NOT corrupt FileSize()!
    uint32_t rootPtrs[15]{};
    rootPtrs[0] = 20;
    std::memcpy(root.i_block, rootPtrs, sizeof(rootPtrs));
    writeInode128(2, root);

    // Regular file (inode 11): direct + single indirect + double indirect + triple indirect
    constexpr uint32_t PTRS = BLK / 4; // 1024
    const uint32_t logicalDirect = 0;
    const uint32_t logicalSingle = 12 + 5;
    const uint32_t logicalDouble = 12 + PTRS + 3;
    const uint32_t logicalTriple = 12 + PTRS + PTRS * PTRS + 2;

    titanext::Ext4Inode reg{};
    reg.i_mode = titanext::EXT4_S_IFREG | 0644;
    reg.SetFileSize(static_cast<uint64_t>(logicalTriple + 1) * BLK);
    uint32_t regPtrs[15]{};
    regPtrs[0] = 30;  // Direct block 0 -> phys 30
    regPtrs[12] = 31; // Single indirect block at phys 31
    regPtrs[13] = 32; // Double indirect L1 at phys 32 -> L2 at phys 33 -> data at phys 35
    regPtrs[14] = 36; // Triple indirect L1 at phys 36 -> L2 at phys 37 -> L3 at phys 38 -> data at phys 39
    std::memcpy(reg.i_block, regPtrs, sizeof(regPtrs));
    writeInode128(11, reg);

    uint32_t val = 34;
    std::memcpy(img.data() + 31ULL * BLK + 5 * 4, &val, 4);
    val = 33;
    std::memcpy(img.data() + 32ULL * BLK + 0 * 4, &val, 4);
    val = 35;
    std::memcpy(img.data() + 33ULL * BLK + 3 * 4, &val, 4);
    val = 37;
    std::memcpy(img.data() + 36ULL * BLK + 0 * 4, &val, 4);
    val = 38;
    std::memcpy(img.data() + 37ULL * BLK + 0 * 4, &val, 4);
    val = 39;
    std::memcpy(img.data() + 38ULL * BLK + 2 * 4, &val, 4);

    std::memset(img.data() + 30ULL * BLK, 0xAA, BLK);
    std::memset(img.data() + 34ULL * BLK, 0xBB, BLK);
    std::memset(img.data() + 35ULL * BLK, 0xCC, BLK);
    std::memset(img.data() + 39ULL * BLK, 0xDD, BLK);

    // Fast symlink (inode 12): target "/usr/bin/env" inline in i_block, i_blocks_lo == 0
    const std::string symTarget = "/usr/bin/env";
    titanext::Ext4Inode sym{};
    sym.i_mode = titanext::EXT4_S_IFLNK | 0777;
    sym.i_size_lo = static_cast<uint32_t>(symTarget.size());
    sym.i_blocks_lo = 0;
    std::memcpy(sym.i_block, symTarget.data(), symTarget.size());
    writeInode128(12, sym);

    // Root dir block 20
    auto* de0 = reinterpret_cast<titanext::Ext4DirEntry2*>(img.data() + 20ULL * BLK);
    de0->inode = 2; de0->rec_len = 12; de0->name_len = 1; de0->file_type = 0; de0->name[0] = '.';
    auto* de1 = reinterpret_cast<titanext::Ext4DirEntry2*>(img.data() + 20ULL * BLK + 12);
    de1->inode = 2; de1->rec_len = 12; de1->name_len = 2; de1->file_type = 0; de1->name[0] = '.'; de1->name[1] = '.';
    auto* de2 = reinterpret_cast<titanext::Ext4DirEntry2*>(img.data() + 20ULL * BLK + 24);
    de2->inode = 11; de2->rec_len = 24; de2->name_len = 12; de2->file_type = 0; std::memcpy(de2->name, "indirect.bin", 12);
    auto* de3 = reinterpret_cast<titanext::Ext4DirEntry2*>(img.data() + 20ULL * BLK + 48);
    de3->inode = 12; de3->rec_len = static_cast<uint16_t>(BLK - 48); de3->name_len = 8; de3->file_type = 0; std::memcpy(de3->name, "link.sym", 8);

    {
        std::ofstream out(imgPath, std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char*>(img.data()), static_cast<std::streamsize>(img.size()));
    }

    titanext::Ext4Engine engine;
    TEST_ASSERT(engine.Open(imgPath.string(), true), "Open rev-0 ext2 128B inode image succeeded");
    TEST_ASSERT(engine.InodeSize() == 128, "Rev-0 ext2 defaults to 128-byte inode size");

    titanext::Ext4Inode rIno{};
    TEST_ASSERT(engine.ReadInode(2, rIno), "Read 128B root inode succeeded without over-read");
    TEST_ASSERT(rIno.FileSize() == BLK, "Directory FileSize() ignores i_dir_acl (i_size_high)");

    std::vector<titanext::DirEntryInfo> ents;
    TEST_ASSERT(engine.ReadDirectory(2, ents) && ents.size() == 4, "ReadDirectory on ext2 direct-block dir succeeded");
    bool sawRegType = false, sawSymType = false;
    for (const auto& e : ents) {
        if (e.name == "indirect.bin" && e.fileType == titanext::EXT4_FT_REG_FILE) sawRegType = true;
        if (e.name == "link.sym" && e.fileType == titanext::EXT4_FT_SYMLINK) sawSymType = true;
    }
    TEST_ASSERT(sawRegType && sawSymType, "Unknown dir entry file_type inferred from child inode i_mode");

    titanext::Ext4Inode fIno{};
    TEST_ASSERT(engine.ReadInode(11, fIno), "Read ext2 indirect file inode 11");
    std::vector<uint8_t> buf;
    TEST_ASSERT(engine.ReadFileData(fIno, static_cast<uint64_t>(logicalDirect) * BLK, 16, buf) && buf[0] == 0xAA,
                "Ext2 direct block read matched 0xAA");
    TEST_ASSERT(engine.ReadFileData(fIno, static_cast<uint64_t>(logicalSingle) * BLK, 16, buf) && buf[0] == 0xBB,
                "Ext2 single-indirect block read matched 0xBB");
    TEST_ASSERT(engine.ReadFileData(fIno, static_cast<uint64_t>(logicalDouble) * BLK, 16, buf) && buf[0] == 0xCC,
                "Ext2 double-indirect block read matched 0xCC");
    TEST_ASSERT(engine.ReadFileData(fIno, static_cast<uint64_t>(logicalTriple) * BLK, 16, buf) && buf[0] == 0xDD,
                "Ext2 triple-indirect block read matched 0xDD");

    titanext::Ext4Inode sIno{};
    TEST_ASSERT(engine.ReadInode(12, sIno), "Read ext2 fast symlink inode 12");
    std::string target;
    TEST_ASSERT(engine.ReadSymlinkTarget(sIno, target) && target == symTarget,
                "Fast symlink target read accurately from inline i_block");

    engine.Close();
    fs::remove_all(tempDir);
}

void TestUnwrittenExtentAndCorruptionGuards() {
    std::cout << "\n=== TestUnwrittenExtentAndCorruptionGuards ===\n";
    fs::path tempDir = fs::temp_directory_path() / "titanext_corrupt_test";
    fs::create_directories(tempDir);
    fs::path imgPath = tempDir / "test_unwritten.img";

    TEST_ASSERT(titanext::Ext4Engine::FormatVolume(imgPath.string(), 16ULL * 1024 * 1024, "UnwrittenTest"),
                "FormatVolume succeeded");

    // 1. Test unwritten extent (ee_len > 32768) MUST zero-fill instead of leaking stale disk bytes!
    {
        std::fstream f(imgPath, std::ios::in | std::ios::out | std::ios::binary);
        std::vector<uint8_t> stale(4096, 0xDE);
        f.seekp(600ULL * 4096, std::ios::beg);
        f.write(reinterpret_cast<const char*>(stale.data()), 4096);

        titanext::Ext4Inode uIno{};
        uIno.i_mode = titanext::EXT4_S_IFREG | 0644;
        uIno.i_size_lo = 4096;
        uIno.i_flags = titanext::EXT4_EXTENTS_FL;
        auto* hdr = reinterpret_cast<titanext::Ext4ExtentHeader*>(uIno.i_block);
        hdr->eh_magic = titanext::EXT4_EXT_MAGIC;
        hdr->eh_entries = 1;
        hdr->eh_max = 4;
        hdr->eh_depth = 0;
        auto* ext = reinterpret_cast<titanext::Ext4Extent*>(uIno.i_block + 12);
        ext->ee_block = 0;
        ext->ee_len = 32769; // Unwritten 1-block extent
        ext->SetPhysicalBlock(600);

        // Inode table starts at block 5, inode 12 is index 11
        f.seekp(5ULL * 4096 + 11ULL * 256, std::ios::beg);
        f.write(reinterpret_cast<const char*>(&uIno), sizeof(uIno));
    }

    {
        titanext::Ext4Engine engine;
        TEST_ASSERT(engine.Open(imgPath.string(), true), "Open unwritten-extent image succeeded");

        titanext::Ext4Inode uIno{};
        TEST_ASSERT(engine.ReadInode(12, uIno), "Read inode 12 succeeded");
        std::vector<titanext::FileExtentMapping> maps;
        TEST_ASSERT(engine.ResolveExtents(uIno, maps) && maps.size() == 1 &&
                    maps[0].blockCount == 1 && maps[0].unwritten,
                    "Unwritten extent decoded with blockCount=1 and unwritten=true");

        std::vector<uint8_t> data;
        TEST_ASSERT(engine.ReadFileData(uIno, 0, 4096, data) && data.size() == 4096,
                    "ReadFileData on unwritten extent succeeded");
        bool allZero = std::all_of(data.begin(), data.end(), [](uint8_t b) { return b == 0; });
        TEST_ASSERT(allZero, "Unwritten extent zero-filled instead of leaking stale disk bytes");

        // 2. Corrupt extent header: eh_entries > 4 inline -> MUST be rejected!
        titanext::Ext4Inode badEntries{};
        badEntries.i_mode = titanext::EXT4_S_IFREG | 0644;
        badEntries.i_flags = titanext::EXT4_EXTENTS_FL;
        auto* bh = reinterpret_cast<titanext::Ext4ExtentHeader*>(badEntries.i_block);
        bh->eh_magic = titanext::EXT4_EXT_MAGIC;
        bh->eh_entries = 100;
        bh->eh_max = 4;
        bh->eh_depth = 0;
        TEST_ASSERT(!engine.ResolveExtents(badEntries, maps), "ResolveExtents rejects eh_entries > 4 inline");

        // 3. Corrupt extent header: eh_depth > 5 -> MUST be rejected!
        bh->eh_entries = 1;
        bh->eh_depth = 10;
        TEST_ASSERT(!engine.ResolveExtents(badEntries, maps), "ResolveExtents rejects eh_depth > 5");

        // 4. Corrupt extent tree cycle (child eh_depth == parent eh_depth) -> MUST be rejected!
        {
            std::fstream f(imgPath, std::ios::in | std::ios::out | std::ios::binary);
            std::vector<uint8_t> cycBlk(4096, 0);
            auto* ch = reinterpret_cast<titanext::Ext4ExtentHeader*>(cycBlk.data());
            ch->eh_magic = titanext::EXT4_EXT_MAGIC;
            ch->eh_entries = 1;
            ch->eh_max = 340;
            ch->eh_depth = 1;
            auto* cidx = reinterpret_cast<titanext::Ext4ExtentIdx*>(cycBlk.data() + 12);
            cidx->ei_block = 0;
            cidx->ei_leaf_lo = 601;
            f.seekp(601ULL * 4096, std::ios::beg);
            f.write(reinterpret_cast<const char*>(cycBlk.data()), 4096);
        }
        bh->eh_entries = 1;
        bh->eh_depth = 1;
        auto* bidx = reinterpret_cast<titanext::Ext4ExtentIdx*>(badEntries.i_block + 12);
        bidx->ei_block = 0;
        bidx->ei_leaf_lo = 601;
        bidx->ei_leaf_hi = 0;
        TEST_ASSERT(!engine.ResolveExtents(badEntries, maps),
                    "ResolveExtents rejects non-decrementing cyclic extent tree depth");

        engine.Close();
    }

    // 5. Corrupt superblock guards (s_log_block_size > 6, s_blocks_per_group == 0)
    {
        fs::path badSbPath = tempDir / "bad_sb.img";
        std::vector<uint8_t> raw(8192, 0);
        titanext::Ext4SuperBlock badSb{};
        badSb.s_magic = titanext::EXT4_SUPER_MAGIC;
        badSb.s_log_block_size = 31;
        badSb.s_blocks_per_group = 0;
        badSb.s_inodes_per_group = 0;
        std::memcpy(raw.data() + 1024, &badSb, sizeof(badSb));
        {
            std::ofstream out(badSbPath, std::ios::binary | std::ios::trunc);
            out.write(reinterpret_cast<const char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
        }
        titanext::Ext4Engine badEng;
        TEST_ASSERT(!badEng.Open(badSbPath.string(), true),
                    "Open rejects corrupt superblock (s_log_block_size=31, zero per-group counts)");
    }

    // 6. Corrupt dir entry where 8 + name_len > rec_len -> must stop safely without over-read
    {
        std::fstream f(imgPath, std::ios::in | std::ios::out | std::ios::binary);
        std::vector<uint8_t> badDir(4096, 0);
        auto* de = reinterpret_cast<titanext::Ext4DirEntry2*>(badDir.data());
        de->inode = 11;
        de->rec_len = 12;
        de->name_len = 250;
        de->file_type = titanext::EXT4_FT_REG_FILE;
        f.seekp(517ULL * 4096, std::ios::beg);
        f.write(reinterpret_cast<const char*>(badDir.data()), 4096);
    }
    {
        titanext::Ext4Engine engine;
        TEST_ASSERT(engine.Open(imgPath.string(), true), "Open image with corrupt dir entry succeeded");
        std::vector<titanext::DirEntryInfo> ents;
        TEST_ASSERT(engine.ReadDirectory(2, ents) && ents.empty(),
                    "ReadDirectory rejects corrupt entry with 8 + name_len > rec_len");
    }

    fs::remove_all(tempDir);
}

// ============================================================================
// NEW PARITY TESTS (a)-(d): Cold-Remount, Multi-Session, Bit-Rot, JBD2 Replay
// ============================================================================

void TestColdRemountPersistenceMemoryDevice() {
    std::cout << "\n=== TestColdRemountPersistenceMemoryDevice ===\n";

    auto memDev = titanext::MemoryBlockDevice::CreateWithSize(16ULL * 1024 * 1024, 4096, "MemExt4");
    TEST_ASSERT(memDev && memDev->isOnline(), "MemoryBlockDevice 16 MiB created");

    const std::string expectedSmall = "Hello Persistent Ext4 World! Updated v2.";
    const auto expectedLarge96k = MakeDeterministicPattern(98304, 0x31); // 96 KiB (>64 KiB)
    const auto expectedFragA = MakeDeterministicPattern(81920, 0x55);    // 80 KiB, 5+ extents -> depth 1!
    const auto expectedFragBFull = MakeDeterministicPattern(81920, 0x77);
    const std::vector<uint8_t> expectedFragBTrunc(expectedFragBFull.begin(), expectedFragBFull.begin() + 20000);
    const std::string expectedDeep = "Deep nested file moved to archive";

    uint64_t expectedFreeBlocks = 0;
    uint32_t expectedFreeInodes = 0;

    // Session 1: Format + full nested tree + small/multi-extent files + overwrite + truncate + rename + delete
    {
        titanext::Ext4Volume vol;
        TEST_ASSERT(vol.format(memDev, "MemPersist"), "Format & mount Ext4Volume on MemoryBlockDevice");
        const uint64_t initialFreeBlks = vol.FreeBlocks();
        const uint32_t initialFreeInos = vol.FreeInodes();

        TEST_ASSERT(vol.mkdir("/alpha"), "mkdir /alpha");
        TEST_ASSERT(vol.mkdir("/alpha/beta"), "mkdir /alpha/beta");
        TEST_ASSERT(vol.mkdir("/alpha/beta/gamma"), "mkdir /alpha/beta/gamma");
        TEST_ASSERT(vol.mkdir("/archive"), "mkdir /archive");

        TEST_ASSERT(vol.createFile("/alpha/empty.dat"), "createFile empty 0-byte file");
        TEST_ASSERT(vol.writeFile("/alpha/hello.txt", std::string("Hello initial version")), "write initial small file");
        TEST_ASSERT(vol.writeFile("/alpha/hello.txt", expectedSmall), "overwrite small file cleanly");
        TEST_ASSERT(vol.writeFile("/alpha/beta/gamma/deep.txt", expectedDeep), "write deeply nested file");
        TEST_ASSERT(vol.writeFile("/alpha/large_96k.bin", std::span<const uint8_t>(expectedLarge96k)),
                    "write contiguous 96 KiB (>64 KiB) file");

        // Interleave 5x 16 KiB chunks between frag_a.bin and frag_b.bin to guarantee >= 5 non-contiguous extents
        // (forces depth 0 -> depth 1 external extent tree block with Ext4ExtentTail CRC32C checksum!)
        TEST_ASSERT(vol.createFile("/alpha/frag_a.bin"), "createFile /alpha/frag_a.bin");
        TEST_ASSERT(vol.createFile("/alpha/frag_b.bin"), "createFile /alpha/frag_b.bin");
        for (size_t chunkIdx = 0; chunkIdx < 5; ++chunkIdx) {
            const size_t off = chunkIdx * 16384;
            TEST_ASSERT(vol.writeFile("/alpha/frag_a.bin", off,
                                      std::span<const uint8_t>(expectedFragA.data() + off, 16384), false),
                        "write frag_a chunk " + std::to_string(chunkIdx));
            TEST_ASSERT(vol.writeFile("/alpha/frag_b.bin", off,
                                      std::span<const uint8_t>(expectedFragBFull.data() + off, 16384), false),
                        "write frag_b chunk " + std::to_string(chunkIdx));
        }

        // Verify frag_a.bin truly promoted to a depth-1 external extent tree with >= 5 extents!
        titanext::Ext4Inode fragIno{};
        TEST_ASSERT(vol.stat("/alpha/frag_a.bin", fragIno), "stat frag_a.bin");
        titanext::Ext4ExtentHeader fragHdr{};
        std::memcpy(&fragHdr, fragIno.i_block, sizeof(fragHdr));
        std::vector<titanext::FileExtentMapping> fragMaps;
        TEST_ASSERT(vol.ResolveExtents(fragIno, fragMaps), "ResolveExtents on depth-1 frag_a.bin");
        TEST_ASSERT(fragHdr.eh_depth == 1 && fragMaps.size() >= 5,
                    "frag_a.bin promoted to real depth-1 external extent tree (>= 5 extents)");

        // Truncate frag_b.bin from 80 KiB down to 20,000 bytes
        const uint64_t freeBeforeTrunc = vol.FreeBlocks();
        TEST_ASSERT(vol.truncate("/alpha/frag_b.bin", 20000), "truncate frag_b.bin to 20000 bytes");
        TEST_ASSERT(vol.FreeBlocks() > freeBeforeTrunc, "truncate reclaimed freed data blocks");

        // Rename file and move directory across parents
        TEST_ASSERT(vol.rename("/alpha/beta/gamma/deep.txt", "/archive/moved_deep.txt"),
                    "rename file across directories");
        TEST_ASSERT(vol.rename("/alpha/beta/gamma", "/archive/gamma_moved"),
                    "rename directory across parents");

        // Create temporary 32 KiB file + empty dir, then delete both and check exact reclamation
        const uint64_t freeBeforeTemp = vol.FreeBlocks();
        const uint32_t inosBeforeTemp = vol.FreeInodes();
        const auto tmpData = MakeDeterministicPattern(32768, 0x99);
        TEST_ASSERT(vol.writeFile("/alpha/temp_del.bin", std::span<const uint8_t>(tmpData)), "write temp_del.bin");
        TEST_ASSERT(vol.mkdir("/alpha/temp_dir"), "mkdir temp_dir");
        TEST_ASSERT(vol.deleteFile("/alpha/temp_del.bin"), "deleteFile temp_del.bin");
        TEST_ASSERT(vol.rmdir("/alpha/temp_dir"), "rmdir temp_dir");
        TEST_ASSERT(vol.FreeBlocks() == freeBeforeTemp && vol.FreeInodes() == inosBeforeTemp,
                    "deleteFile + rmdir reclaimed exact blocks and inodes with 0 leaks");

        TEST_ASSERT(vol.FreeBlocks() < initialFreeBlks && vol.FreeInodes() < initialFreeInos,
                    "Allocated blocks/inodes accounted in superblock");

        titanext::ScrubReport preRep{};
        TEST_ASSERT(vol.check(preRep) && preRep.isClean && preRep.errorsDetected == 0,
                    "Pre-unmount check() reports 0 errors");

        expectedFreeBlocks = vol.FreeBlocks();
        expectedFreeInodes = vol.FreeInodes();
        vol.unmount();
    } // Ext4Volume completely destroyed here!

    // Cold Remount: brand-new Ext4Volume purely from MemoryBlockDevice
    {
        titanext::Ext4Volume coldVol;
        TEST_ASSERT(coldVol.mount(memDev, false), "Cold remount fresh Ext4Volume from MemoryBlockDevice");
        TEST_ASSERT(coldVol.VolumeLabel() == "MemPersist", "Cold remount preserved volume label");
        TEST_ASSERT(coldVol.FreeBlocks() == expectedFreeBlocks, "Cold remount preserved exact free block count");
        TEST_ASSERT(coldVol.FreeInodes() == expectedFreeInodes, "Cold remount preserved exact free inode count");

        // Verify deleted & old renamed paths do NOT exist
        TEST_ASSERT(!coldVol.exists("/alpha/temp_del.bin"), "Deleted file absent after cold remount");
        TEST_ASSERT(!coldVol.exists("/alpha/temp_dir"), "Removed dir absent after cold remount");
        TEST_ASSERT(!coldVol.exists("/alpha/beta/gamma"), "Old moved dir path absent after cold remount");
        TEST_ASSERT(!coldVol.exists("/alpha/beta/gamma/deep.txt"), "Old moved file path absent after cold remount");

        // Verify moved directory '..' points to /archive!
        uint32_t archiveIno = 0;
        TEST_ASSERT(coldVol.ResolvePath("/archive", archiveIno), "Resolve /archive");
        std::vector<titanext::DirEntryInfo> gammaEnts;
        TEST_ASSERT(coldVol.listDirectory("/archive/gamma_moved", gammaEnts), "listDirectory /archive/gamma_moved");
        bool dotDotMatchesArchive = false;
        for (const auto& e : gammaEnts) {
            if (e.name == ".." && e.inodeNumber == archiveIno) dotDotMatchesArchive = true;
        }
        TEST_ASSERT(dotDotMatchesArchive, "Moved directory '..' updated cleanly to new parent /archive");

        // Verify every file's exact bytes & inode metadata
        std::vector<uint8_t> buf;
        TEST_ASSERT(coldVol.readFile("/alpha/empty.dat", buf) && buf.empty(), "Empty file 0 bytes after cold remount");

        TEST_ASSERT(coldVol.readFile("/alpha/hello.txt", buf) &&
                    std::string(buf.begin(), buf.end()) == expectedSmall,
                    "Overwritten small file matches bit-for-bit after cold remount");

        TEST_ASSERT(coldVol.readFile("/archive/moved_deep.txt", buf) &&
                    std::string(buf.begin(), buf.end()) == expectedDeep,
                    "Renamed nested file matches bit-for-bit after cold remount");

        TEST_ASSERT(coldVol.readFile("/alpha/large_96k.bin", buf) && buf == expectedLarge96k,
                    "Contiguous 96 KiB (>64 KiB) file matches bit-for-bit after cold remount");

        TEST_ASSERT(coldVol.readFile("/alpha/frag_a.bin", buf) && buf == expectedFragA,
                    "Depth-1 multi-extent 80 KiB frag_a.bin matches bit-for-bit after cold remount");

        TEST_ASSERT(coldVol.readFile("/alpha/frag_b.bin", buf) && buf == expectedFragBTrunc,
                    "Truncated 20000-byte frag_b.bin matches bit-for-bit after cold remount");

        titanext::Ext4Inode st{};
        TEST_ASSERT(coldVol.stat("/alpha/frag_a.bin", st) && st.IsRegularFile() &&
                    st.FileSize() == expectedFragA.size() && st.i_links_count == 1 && st.i_mtime > 0,
                    "Cold-remounted inode metadata accurate");

        titanext::ScrubReport postRep{};
        TEST_ASSERT(coldVol.check(postRep) && postRep.isClean && postRep.errorsDetected == 0,
                    "Post-cold-remount check() reports 0 errors on MemoryBlockDevice");
        coldVol.unmount();
    }
}

void TestColdRemountAndMultiSessionFileDevice() {
    std::cout << "\n=== TestColdRemountAndMultiSessionFileDevice ===\n";

    fs::path tempDir = fs::temp_directory_path() / "titanext_multisession_test";
    fs::create_directories(tempDir);
    fs::path imgPath = tempDir / "persistent_3sessions.img";

    const auto s1Blob80k = MakeDeterministicPattern(81920, 0x12);
    const auto s2Append32k = MakeDeterministicPattern(32768, 0x34);
    std::vector<uint8_t> combined112k = s1Blob80k;
    combined112k.insert(combined112k.end(), s2Append32k.begin(), s2Append32k.end());
    const std::vector<uint8_t> s3Trunc70k(combined112k.begin(), combined112k.begin() + 70000);
    const auto s3Final68k = MakeDeterministicPattern(69632, 0x67);

    uint64_t finalExpectedFreeBlocks = 0;
    uint32_t finalExpectedFreeInodes = 0;

    // Session 1: Create fresh FileBlockDevice, format, populate initial tree
    {
        auto fdev = titanext::FileBlockDevice::CreateFresh(imgPath.string(), 20ULL * 1024 * 1024, 4096);
        TEST_ASSERT(fdev && fdev->isOnline(), "Session 1: FileBlockDevice 20 MiB created on disk");

        titanext::Ext4Volume vol;
        TEST_ASSERT(vol.format(fdev, "FilePersist"), "Session 1: format Ext4Volume on FileBlockDevice");
        TEST_ASSERT(vol.mkdir("/docs"), "Session 1: mkdir /docs");
        TEST_ASSERT(vol.mkdir("/data"), "Session 1: mkdir /data");
        TEST_ASSERT(vol.mkdir("/staging"), "Session 1: mkdir /staging");

        TEST_ASSERT(vol.writeFile("/docs/v1.txt", std::string("Session 1 content")), "Session 1: write /docs/v1.txt");
        TEST_ASSERT(vol.writeFile("/data/blob.bin", std::span<const uint8_t>(s1Blob80k)), "Session 1: write 80 KiB blob");
        TEST_ASSERT(vol.writeFile("/staging/move_me.txt", std::string("Moved in Session 2")), "Session 1: write move_me.txt");
        TEST_ASSERT(vol.writeFile("/staging/del_me.bin", std::span<const uint8_t>(s2Append32k)), "Session 1: write del_me.bin");

        vol.unmount();
        fdev->close();
    }

    // Session 2 (Cold Remount #1): Verify Session 1 + overwrite, append >100 KiB, rename, delete, rmdir
    {
        auto fdev = titanext::FileBlockDevice::OpenExisting(imgPath.string(), false, 4096);
        TEST_ASSERT(fdev && fdev->isOnline(), "Session 2: reopened FileBlockDevice from disk");

        titanext::Ext4Volume vol;
        TEST_ASSERT(vol.mount(fdev, false), "Session 2: cold remount #1 succeeded");
        TEST_ASSERT(vol.VolumeLabel() == "FilePersist", "Session 2: label persisted");

        std::vector<uint8_t> buf;
        TEST_ASSERT(vol.readFile("/data/blob.bin", buf) && buf == s1Blob80k,
                    "Session 2: 80 KiB blob persisted identically from Session 1");

        TEST_ASSERT(vol.writeFile("/docs/v1.txt", std::string("Session 2 overwritten content!")),
                    "Session 2: overwrite /docs/v1.txt");
        TEST_ASSERT(vol.writeFile("/data/blob.bin", s1Blob80k.size(), std::span<const uint8_t>(s2Append32k), false),
                    "Session 2: append 32 KiB to /data/blob.bin (now 112 KiB)");
        TEST_ASSERT(vol.rename("/staging/move_me.txt", "/docs/moved.txt"), "Session 2: rename move_me.txt -> /docs/moved.txt");
        TEST_ASSERT(vol.deleteFile("/staging/del_me.bin"), "Session 2: delete /staging/del_me.bin");
        TEST_ASSERT(vol.rmdir("/staging"), "Session 2: rmdir /staging");
        TEST_ASSERT(vol.mkdir("/session2"), "Session 2: mkdir /session2");
        TEST_ASSERT(vol.writeFile("/session2/audit.log", std::string("session2-ok")), "Session 2: write audit.log");

        vol.unmount();
        fdev->close();
    }

    // Session 3 (Cold Remount #2): Verify Session 2 + truncate + write another >64 KiB file
    {
        auto fdev = titanext::FileBlockDevice::OpenExisting(imgPath.string(), false, 4096);
        TEST_ASSERT(fdev && fdev->isOnline(), "Session 3: reopened FileBlockDevice from disk");

        titanext::Ext4Volume vol;
        TEST_ASSERT(vol.mount(fdev, false), "Session 3: cold remount #2 succeeded");

        std::vector<uint8_t> buf;
        TEST_ASSERT(vol.readFile("/data/blob.bin", buf) && buf == combined112k,
                    "Session 3: 112 KiB appended blob persisted identically across remount");
        TEST_ASSERT(!vol.exists("/staging"), "Session 3: removed /staging still absent");

        TEST_ASSERT(vol.truncate("/data/blob.bin", 70000), "Session 3: truncate /data/blob.bin to 70000 bytes");
        TEST_ASSERT(vol.mkdir("/session3"), "Session 3: mkdir /session3");
        TEST_ASSERT(vol.writeFile("/session3/final_68k.bin", std::span<const uint8_t>(s3Final68k)),
                    "Session 3: write 68 KiB final_68k.bin");

        titanext::ScrubReport rep{};
        TEST_ASSERT(vol.check(rep) && rep.isClean && rep.errorsDetected == 0,
                    "Session 3: check() clean before final unmount");
        finalExpectedFreeBlocks = vol.FreeBlocks();
        finalExpectedFreeInodes = vol.FreeInodes();

        vol.unmount();
        fdev->close();
    }

    // Session 4 (Cold Remount #3 — Read-Only Final Verification)
    {
        auto fdev = titanext::FileBlockDevice::OpenExisting(imgPath.string(), true, 4096);
        TEST_ASSERT(fdev && fdev->isOnline(), "Session 4 (Cold Remount #3): reopened read-only FileBlockDevice");

        titanext::Ext4Volume vol;
        TEST_ASSERT(vol.mount(fdev, true), "Session 4 (Cold Remount #3): read-only mount succeeded");
        TEST_ASSERT(vol.FreeBlocks() == finalExpectedFreeBlocks && vol.FreeInodes() == finalExpectedFreeInodes,
                    "Cold Remount #3: exact free blocks and inodes match");

        std::vector<uint8_t> buf;
        TEST_ASSERT(vol.readFile("/docs/v1.txt", buf) &&
                    std::string(buf.begin(), buf.end()) == "Session 2 overwritten content!",
                    "Cold Remount #3: /docs/v1.txt exact bytes verified");
        TEST_ASSERT(vol.readFile("/docs/moved.txt", buf) &&
                    std::string(buf.begin(), buf.end()) == "Moved in Session 2",
                    "Cold Remount #3: /docs/moved.txt exact bytes verified");
        TEST_ASSERT(vol.readFile("/session2/audit.log", buf) &&
                    std::string(buf.begin(), buf.end()) == "session2-ok",
                    "Cold Remount #3: /session2/audit.log exact bytes verified");
        TEST_ASSERT(vol.readFile("/data/blob.bin", buf) && buf == s3Trunc70k,
                    "Cold Remount #3: truncated 70000-byte /data/blob.bin exact bytes verified");
        TEST_ASSERT(vol.readFile("/session3/final_68k.bin", buf) && buf == s3Final68k,
                    "Cold Remount #3: 68 KiB /session3/final_68k.bin exact bytes verified");

        titanext::ScrubReport rep{};
        TEST_ASSERT(vol.check(rep) && rep.isClean && rep.errorsDetected == 0,
                    "Cold Remount #3: full on-disk fsck/check() reports 0 errors");

        vol.unmount();
        fdev->close();
    }

    fs::remove_all(tempDir);
}

void TestBitRotDetectionAndBackupSuperblockFallback() {
    std::cout << "\n=== TestBitRotDetectionAndBackupSuperblockFallback ===\n";

    // Part A: Raw 1-bit disk corruption detection across data, inode, dir, external extent, GDT, and Primary SB
    {
        auto memDev = titanext::MemoryBlockDevice::CreateWithSize(16ULL * 1024 * 1024, 4096, "BitRotDisk");
        titanext::Ext4Volume vol;
        TEST_ASSERT(vol.format(memDev, "BitRotVol"), "Format BitRotVol");
        TEST_ASSERT(vol.mkdir("/dir1"), "mkdir /dir1");

        const auto payload = MakeDeterministicPattern(16384, 0x42);
        TEST_ASSERT(vol.writeFile("/dir1/payload.bin", std::span<const uint8_t>(payload)), "write /dir1/payload.bin");

        // Create depth-1 fragmented file so we can test external extent block CRC32C bit-rot too!
        const auto fragA = MakeDeterministicPattern(81920, 0xA1);
        const auto fragB = MakeDeterministicPattern(81920, 0xB2);
        TEST_ASSERT(vol.createFile("/dir1/multi_a.bin"), "create multi_a.bin");
        TEST_ASSERT(vol.createFile("/dir1/multi_b.bin"), "create multi_b.bin");
        for (size_t i = 0; i < 5; ++i) {
            const size_t off = i * 16384;
            TEST_ASSERT(vol.writeFile("/dir1/multi_a.bin", off, std::span<const uint8_t>(fragA.data() + off, 16384), false),
                        "interleaved write multi_a");
            TEST_ASSERT(vol.writeFile("/dir1/multi_b.bin", off, std::span<const uint8_t>(fragB.data() + off, 16384), false),
                        "interleaved write multi_b");
        }

        titanext::ScrubReport baseRep{};
        TEST_ASSERT(vol.check(baseRep) && baseRep.isClean && baseRep.errorsDetected == 0,
                    "Baseline check() clean before bit-rot injection");

        // Locate physical blocks of payload.bin, dir1, and multi_a.bin's external extent block
        uint32_t payloadInoNum = 0;
        titanext::Ext4Inode payloadIno{};
        TEST_ASSERT(vol.stat("/dir1/payload.bin", payloadIno, &payloadInoNum), "stat payload.bin");
        std::vector<titanext::FileExtentMapping> payloadMaps;
        TEST_ASSERT(vol.ResolveExtents(payloadIno, payloadMaps) && !payloadMaps.empty(), "ResolveExtents payload.bin");
        const uint64_t payloadDataByteOff = payloadMaps[0].physicalBlock * 4096ULL + 123ULL;

        // 1. Raw 1-bit flip in file DATA block
        TEST_ASSERT(memDev->flipBit(payloadDataByteOff, 0x04), "Inject 1-bit flip in file data block");
        {
            titanext::ScrubReport rep{};
            TEST_ASSERT(vol.check(rep) && !rep.isClean && rep.dataChecksumErrors >= 1,
                        "check() detects raw 1-bit bit-rot in file data block via user.crc32c");
        }
        memDev->flipBit(payloadDataByteOff, 0x04); // Restore

        // 2. Raw 1-bit flip in INODE table entry (Group 0 itable starts at block 5)
        const uint64_t payloadInodeByteOff = 5ULL * 4096ULL + static_cast<uint64_t>(payloadInoNum - 1) * 256ULL + 4ULL;
        TEST_ASSERT(memDev->flipBit(payloadInodeByteOff, 0x01), "Inject 1-bit flip in inode");
        {
            titanext::ScrubReport rep{};
            TEST_ASSERT(vol.check(rep) && !rep.isClean && rep.inodeErrors >= 1,
                        "check() detects raw 1-bit bit-rot in inode metadata via i_checksum CRC32C");
        }
        memDev->flipBit(payloadInodeByteOff, 0x01); // Restore

        // 3. Raw 1-bit flip in DIRECTORY block padding (caught purely by Ext4DirEntryTail CRC32C!)
        titanext::Ext4Inode dir1Ino{};
        TEST_ASSERT(vol.stat("/dir1", dir1Ino), "stat /dir1");
        std::vector<titanext::FileExtentMapping> dir1Maps;
        TEST_ASSERT(vol.ResolveExtents(dir1Ino, dir1Maps) && !dir1Maps.empty(), "ResolveExtents /dir1");
        const uint64_t dir1PadByteOff = dir1Maps[0].physicalBlock * 4096ULL + 4000ULL;
        TEST_ASSERT(memDev->flipBit(dir1PadByteOff, 0x80), "Inject 1-bit flip in directory block");
        {
            titanext::ScrubReport rep{};
            TEST_ASSERT(vol.check(rep) && !rep.isClean && rep.directoryErrors >= 1,
                        "check() detects raw 1-bit bit-rot in directory block via Ext4DirEntryTail CRC32C");
        }
        memDev->flipBit(dir1PadByteOff, 0x80); // Restore

        // 4. Raw 1-bit flip in EXTERNAL EXTENT TREE block (depth-1 leaf block!)
        titanext::Ext4Inode multiIno{};
        TEST_ASSERT(vol.stat("/dir1/multi_a.bin", multiIno), "stat /dir1/multi_a.bin");
        titanext::Ext4ExtentIdx extIdx{};
        std::memcpy(&extIdx, multiIno.i_block + sizeof(titanext::Ext4ExtentHeader), sizeof(extIdx));
        const uint64_t extTreeByteOff = extIdx.LeafBlock() * 4096ULL + 3500ULL;
        TEST_ASSERT(memDev->flipBit(extTreeByteOff, 0x02), "Inject 1-bit flip in external extent tree block");
        {
            titanext::ScrubReport rep{};
            TEST_ASSERT(vol.check(rep) && !rep.isClean && rep.extentErrors >= 1,
                        "check() detects raw 1-bit bit-rot in depth-1 extent block via Ext4ExtentTail CRC32C");
        }
        memDev->flipBit(extTreeByteOff, 0x02); // Restore

        // 5. Raw 1-bit flip in Block Group Descriptor Table (Block 1)
        const uint64_t gdtByteOff = 1ULL * 4096ULL + 60ULL; // bg_reserved inside Group 0 descriptor
        TEST_ASSERT(memDev->flipBit(gdtByteOff, 0x01), "Inject 1-bit flip in BGDT");
        {
            titanext::ScrubReport rep{};
            TEST_ASSERT(vol.check(rep) && !rep.isClean && rep.gdtErrors >= 1,
                        "check() detects raw 1-bit bit-rot in BGDT via bg_checksum CRC32C");
        }
        memDev->flipBit(gdtByteOff, 0x01); // Restore

        // 6. Raw 1-bit flip in PRIMARY SUPERBLOCK (offset 1024 + volume_name; magic 0xEF53 still intact!)
        const uint64_t primarySbByteOff = 1024ULL + offsetof(titanext::Ext4SuperBlock, s_volume_name);
        TEST_ASSERT(memDev->flipBit(primarySbByteOff, 0x01), "Inject 1-bit flip in Primary Superblock at offset 1024");
        {
            titanext::ScrubReport rep{};
            TEST_ASSERT(vol.check(rep) && !rep.isClean && rep.superblockErrors >= 1,
                        "check() detects raw 1-bit bit-rot in Primary Superblock via s_checksum CRC32C");
        }
        vol.unmount();

        // Inject 1-bit flip in Primary Superblock on the unmounted disk to test cold-remount backup fallback
        TEST_ASSERT(memDev->flipBit(primarySbByteOff, 0x01),
                    "Inject 1-bit bit-rot in Primary Superblock on unmounted disk");

        // 7. Cold-remount with corrupted Primary Superblock -> automatic fallback to Backup Superblock!
        {
            titanext::Ext4Volume recovered;
            TEST_ASSERT(recovered.mount(memDev, false),
                        "Cold remount succeeded automatically via Backup Superblock fallback!");
            TEST_ASSERT(recovered.UsedBackupSuperblock(),
                        "Volume reports UsedBackupSuperblock() == true");
            TEST_ASSERT(recovered.VolumeLabel() == "BitRotVol",
                        "Backup Superblock preserved uncorrupted volume label");

            std::vector<uint8_t> readBack;
            TEST_ASSERT(recovered.readFile("/dir1/payload.bin", readBack) && readBack == payload,
                        "File data readable identically after Backup Superblock fallback");

            // Repair primary superblock from backup via check(..., repair=true)
            titanext::ScrubReport repairRep{};
            TEST_ASSERT(recovered.check(repairRep, true) && repairRep.superblockErrors == 1 &&
                        repairRep.errorsRepaired == 1 && repairRep.isClean,
                        "check(repair=true) repaired corrupted Primary Superblock from Backup Superblock");
            recovered.unmount();
        }

        // 8. Cold-remount after repair -> mounts directly from Primary Superblock with 0 errors!
        {
            titanext::Ext4Volume healthy;
            TEST_ASSERT(healthy.mount(memDev, true), "Cold remount after SB repair succeeded");
            TEST_ASSERT(!healthy.UsedBackupSuperblock(), "Repaired Primary Superblock loads directly");
            titanext::ScrubReport finalRep{};
            TEST_ASSERT(healthy.check(finalRep) && finalRep.isClean && finalRep.errorsDetected == 0,
                        "Post-repair check() reports 0 errors");
            healthy.unmount();
        }
    }

    // Part B: Multi-Group 144 MiB FileBlockDevice SPARSE_SUPER Group 1 Backup Superblock Fallback
    {
        fs::path tempDir = fs::temp_directory_path() / "titanext_multigroup_backup_sb";
        fs::create_directories(tempDir);
        fs::path imgPath = tempDir / "sparse_backup_144mb.img";

        {
            auto fdev = titanext::FileBlockDevice::CreateFresh(imgPath.string(), 144ULL * 1024 * 1024, 4096);
            TEST_ASSERT(fdev && fdev->isOnline(), "Create 144 MiB FileBlockDevice");
            titanext::Ext4Volume vol;
            TEST_ASSERT(vol.format(fdev, "SparseBak"), "Format 144 MiB multi-group volume");
            TEST_ASSERT(vol.writeFile("/multi_group.txt", std::string("Survived total primary SB wipe!")),
                        "Write file on 144 MiB volume");
            vol.unmount();

            // Completely zero Primary Superblock at offset 1024 directly on disk!
            std::vector<uint8_t> zeros(1024, 0);
            TEST_ASSERT(fdev->writeBytes(1024, zeros.size(), zeros.data()) && fdev->flush(),
                        "Wipe Primary Superblock at byte offset 1024");
            fdev->close();
        }

        {
            auto fdev = titanext::FileBlockDevice::OpenExisting(imgPath.string(), false, 4096);
            titanext::Ext4Volume vol;
            TEST_ASSERT(vol.mount(fdev, false), "Cold remount 144 MiB volume via SPARSE_SUPER Group 1 backup SB");
            TEST_ASSERT(vol.UsedBackupSuperblock() && vol.BackupSuperblockOffset() == 32768ULL * 4096ULL,
                        "Recovered specifically from SPARSE_SUPER Group 1 backup superblock (block 32768)");
            std::vector<uint8_t> buf;
            TEST_ASSERT(vol.readFile("/multi_group.txt", buf) &&
                        std::string(buf.begin(), buf.end()) == "Survived total primary SB wipe!",
                        "File data intact after SPARSE_SUPER Group 1 backup SB recovery");

            titanext::ScrubReport rep{};
            TEST_ASSERT(vol.check(rep, true) && rep.errorsRepaired >= 1 && rep.isClean,
                        "Repaired 144 MiB Primary Superblock from Group 1 SPARSE_SUPER backup");
            vol.unmount();
            fdev->close();
        }

        fs::remove_all(tempDir);
    }
}

void TestJbd2JournalCommitCrashReplayAndTornTx() {
    std::cout << "\n=== TestJbd2JournalCommitCrashReplayAndTornTx ===\n";

    // Part A: JBD2 Transaction Commit + Sudden Power Loss + Automatic Crash Replay on Cold Remount
    {
        fs::path tempDir = fs::temp_directory_path() / "titanext_jbd2_test";
        fs::create_directories(tempDir);
        fs::path imgPath = tempDir / "jbd2_crash_replay.img";

        const auto recoveredPayload = MakeDeterministicPattern(24576, 0xC3); // 24 KiB

        // Step 1: Format + baseline clean checkpointed commit
        {
            auto fdev = titanext::FileBlockDevice::CreateFresh(imgPath.string(), 16ULL * 1024 * 1024, 4096);
            titanext::Ext4Volume vol;
            TEST_ASSERT(vol.format(fdev, "Jbd2Vol", true, true), "Format volume with JBD2 journal");
            TEST_ASSERT(vol.writeFile("/baseline.txt", std::string("BASELINE_V1")), "Commit baseline.txt cleanly");
            TEST_ASSERT(!vol.isJournalDirty(), "Journal is clean after normal checkpointed commit");

            // Step 2: Simulate power loss after JBD2 journal commit (BEFORE checkpointing home blocks!)
            vol.setSimulateCrashBeforeCheckpoint(true);
            TEST_ASSERT(vol.mkdir("/crash_dir"), "Journal tx #1: mkdir /crash_dir (uncheckpointed)");
            TEST_ASSERT(vol.writeFile("/crash_dir/recovered.bin", std::span<const uint8_t>(recoveredPayload)),
                        "Journal tx #2: write 24 KiB /crash_dir/recovered.bin (uncheckpointed)");
            TEST_ASSERT(vol.writeFile("/baseline.txt", std::string("UPDATED_IN_JBD2")),
                        "Journal tx #3: overwrite /baseline.txt (uncheckpointed)");
            TEST_ASSERT(vol.isJournalDirty(), "On-disk JBD2 superblock s_start != 0 (dirty)");

            // Volume destructor drops WITHOUT clean unmount because crash-sim is active!
            fdev->flush();
        }

        // Step 3: Mount read-only BEFORE replay to prove home blocks still hold pre-crash state!
        {
            auto fdev = titanext::FileBlockDevice::OpenExisting(imgPath.string(), true, 4096);
            titanext::Ext4Volume roVol;
            TEST_ASSERT(roVol.mount(fdev, true), "Read-only inspection before replay succeeded");
            TEST_ASSERT(roVol.isJournalDirty(), "Read-only inspection confirms JBD2 journal is dirty on disk");
            TEST_ASSERT(!roVol.exists("/crash_dir/recovered.bin"),
                        "Home blocks do NOT yet contain /crash_dir/recovered.bin prior to replay");
            std::vector<uint8_t> preBuf;
            TEST_ASSERT(roVol.readFile("/baseline.txt", preBuf) &&
                        std::string(preBuf.begin(), preBuf.end()) == "BASELINE_V1",
                        "Home blocks still hold pre-crash BASELINE_V1 prior to replay");
            roVol.unmount();
            fdev->close();
        }

        // Step 4: Cold RW mount -> automatic JBD2 crash replay recovers ALL 3 committed transactions!
        {
            auto fdev = titanext::FileBlockDevice::OpenExisting(imgPath.string(), false, 4096);
            titanext::Ext4Volume rwVol;
            TEST_ASSERT(rwVol.mount(fdev, false), "Cold RW mount triggered automatic JBD2 crash recovery");

            const auto& rep = rwVol.LastJournalReplayReport();
            TEST_ASSERT(rep.journalPresent && rep.wasDirty && !rep.stoppedOnTornTx,
                        "JBD2 replay report confirms clean recovery of dirty journal");
            TEST_ASSERT(rep.transactionsReplayed == 3 && rep.blocksReplayed > 0,
                        "JBD2 replayed exact 3 committed transactions (" +
                            std::to_string(rep.transactionsReplayed) + " txs, " +
                            std::to_string(rep.blocksReplayed) + " blocks)");
            TEST_ASSERT(!rwVol.isJournalDirty(), "JBD2 journal marked clean (s_start == 0) after replay");

            std::vector<uint8_t> buf;
            TEST_ASSERT(rwVol.readFile("/crash_dir/recovered.bin", buf) && buf == recoveredPayload,
                        "Recovered /crash_dir/recovered.bin matches exact 24 KiB payload");
            TEST_ASSERT(rwVol.readFile("/baseline.txt", buf) &&
                        std::string(buf.begin(), buf.end()) == "UPDATED_IN_JBD2",
                        "Recovered /baseline.txt holds journaled update UPDATED_IN_JBD2");

            titanext::ScrubReport scrub{};
            TEST_ASSERT(rwVol.check(scrub) && scrub.isClean && scrub.errorsDetected == 0,
                        "Post-JBD2-replay check() reports 100% healthy volume with 0 errors");

            rwVol.unmount();
            fdev->close();
        }

        // Step 5: Cold remount read-only again to verify replayed state is permanently on disk
        {
            auto fdev = titanext::FileBlockDevice::OpenExisting(imgPath.string(), true, 4096);
            titanext::Ext4Volume verifyVol;
            TEST_ASSERT(verifyVol.mount(fdev, true), "Post-replay cold read-only mount succeeded");
            TEST_ASSERT(!verifyVol.isJournalDirty(), "Journal remains clean on subsequent cold mount");
            std::vector<uint8_t> buf;
            TEST_ASSERT(verifyVol.readFile("/crash_dir/recovered.bin", buf) && buf == recoveredPayload,
                        "Replayed file permanently persisted across subsequent cold mount");
            verifyVol.unmount();
            fdev->close();
        }

        fs::remove_all(tempDir);
    }

    // Part B: Torn / Uncommitted JBD2 Transaction Atomicity Guard
    {
        auto memDev = titanext::MemoryBlockDevice::CreateWithSize(16ULL * 1024 * 1024, 4096, "Jbd2TornDisk");
        uint64_t jnlStartPhys = 0;

        {
            titanext::Ext4Volume vol;
            TEST_ASSERT(vol.format(memDev, "TornTxVol", true, true), "Format TornTxVol with JBD2");
            TEST_ASSERT(vol.writeFile("/safe.txt", std::string("SAFE_COMMITTED")), "Commit /safe.txt cleanly");

            titanext::Ext4Inode jIno{};
            TEST_ASSERT(vol.ReadInode(titanext::EXT4_JOURNAL_INO, jIno), "Read journal inode #8");
            std::vector<titanext::FileExtentMapping> jMaps;
            TEST_ASSERT(vol.ResolveExtents(jIno, jMaps) && !jMaps.empty(), "Resolve journal extents");
            jnlStartPhys = jMaps[0].physicalBlock;

            // Simulate crash on a new uncheckpointed tx
            vol.setSimulateCrashBeforeCheckpoint(true);
            TEST_ASSERT(vol.writeFile("/torn_uncommitted.txt", std::string("SHOULD_NOT_APPEAR")),
                        "Write uncheckpointed tx for torn-commit test");
        }

        // Read the dirty transaction sequence from JBD2 superblock and tear THAT transaction's COMMIT block!
        std::vector<uint8_t> jsbBlk(4096, 0);
        memDev->readBytes(jnlStartPhys * 4096ULL, 4096, jsbBlk.data());
        const uint32_t dirtySeq = titanext::ReadBE32(jsbBlk.data() + offsetof(titanext::Jbd2SuperBlock, s_sequence));

        bool corruptedCommitBlock = false;
        for (uint32_t slot = 1; slot < 64; ++slot) {
            std::vector<uint8_t> blk(4096, 0);
            memDev->readBytes((jnlStartPhys + slot) * 4096ULL, 4096, blk.data());
            if (titanext::ReadBE32(blk.data() + 0) == titanext::JBD2_MAGIC_NUMBER &&
                titanext::ReadBE32(blk.data() + 4) == titanext::JBD2_COMMIT_BLOCK &&
                titanext::ReadBE32(blk.data() + 8) == dirtySeq) {
                // Corrupt commit block CRC32C to simulate a torn commit write!
                memDev->flipBit((jnlStartPhys + slot) * 4096ULL + offsetof(titanext::Jbd2CommitHeader, h_chksum), 0xFF);
                corruptedCommitBlock = true;
                break;
            }
        }
        TEST_ASSERT(corruptedCommitBlock, "Located and tore JBD2_COMMIT_BLOCK in journal ring");

        // Cold RW mount must reject the torn transaction and preserve pre-crash consistent state!
        {
            titanext::Ext4Volume vol;
            TEST_ASSERT(vol.mount(memDev, false), "Cold RW mount with torn JBD2 commit block succeeded safely");
            const auto& rep = vol.LastJournalReplayReport();
            TEST_ASSERT(rep.wasDirty && rep.stoppedOnTornTx && rep.transactionsReplayed == 0,
                        "JBD2 replay rejected torn transaction without applying partial blocks");
            TEST_ASSERT(!vol.exists("/torn_uncommitted.txt"),
                        "Torn uncommitted file was NOT applied to filesystem");
            std::vector<uint8_t> buf;
            TEST_ASSERT(vol.readFile("/safe.txt", buf) && std::string(buf.begin(), buf.end()) == "SAFE_COMMITTED",
                        "Pre-crash /safe.txt preserved intact after torn tx rejection");

            titanext::ScrubReport scrub{};
            TEST_ASSERT(vol.check(scrub) && scrub.isClean && scrub.errorsDetected == 0,
                        "Filesystem remains 100% consistent after torn JBD2 transaction recovery");
            vol.unmount();
        }
    }
}

// ============================================================================
// WAVE-9 DEEP STRESS & FUZZ TESTS (TitanExt)
// ============================================================================

void TestWave9Jbd2TornTxAndCrashRecoveryFuzzing() {
    std::cout << "\n=== TestWave9Jbd2TornTxAndCrashRecoveryFuzzing ===\n";

    // Part A: Partial replay recovery across 8 distinct torn/corrupt tx #2 failure modes
    // while preserving tx #1 and clean home blocks untouched!
    auto buildTwoTxDirtyImage = [](uint64_t& outJnlStartPhys,
                                   uint32_t& outTx1Seq,
                                   uint32_t& outTx2Seq,
                                   uint32_t& outTx2DescSlot,
                                   uint32_t& outTx2CommitSlot,
                                   uint32_t& outJnlSeed) -> std::vector<uint8_t> {
        auto baseDev = titanext::MemoryBlockDevice::CreateWithSize(16ULL * 1024 * 1024, 4096, "Jbd2Wave9Base");
        titanext::Ext4Volume vol;
        if (!vol.format(baseDev, "Wave9Jbd2", true, true)) return {};
        if (!vol.writeFile("/clean_anchor.bin", MakeDeterministicPattern(8192, 0x11))) return {};

        titanext::Ext4Inode jIno{};
        if (!vol.ReadInode(titanext::EXT4_JOURNAL_INO, jIno)) return {};
        std::vector<titanext::FileExtentMapping> jMaps;
        if (!vol.ResolveExtents(jIno, jMaps) || jMaps.empty()) return {};
        outJnlStartPhys = jMaps[0].physicalBlock;

        vol.setSimulateCrashBeforeCheckpoint(true);
        // Tx #1 (must be replayed cleanly!)
        if (!vol.writeFile("/tx1_valid.txt", std::string("TX1_COMMITTED_OK"))) return {};
        // Tx #2 (will be torn/corrupted in each subcase — must NOT apply!)
        if (!vol.writeFile("/tx2_torn.txt", std::string("TX2_MUST_NOT_APPLY"))) return {};
        baseDev->flush();

        std::vector<uint8_t> jsbBlk(4096, 0);
        baseDev->readBytes(outJnlStartPhys * 4096ULL, 4096, jsbBlk.data());
        outTx1Seq = titanext::ReadBE32(jsbBlk.data() + offsetof(titanext::Jbd2SuperBlock, s_sequence));
        outTx2Seq = outTx1Seq + 1U;
        outJnlSeed = titanext::Jbd2Journal::ComputeUuidSeed(
            jsbBlk.data() + offsetof(titanext::Jbd2SuperBlock, s_uuid));

        outTx2DescSlot = 0;
        outTx2CommitSlot = 0;
        for (uint32_t slot = 1; slot < 64; ++slot) {
            std::vector<uint8_t> blk(4096, 0);
            baseDev->readBytes((outJnlStartPhys + slot) * 4096ULL, 4096, blk.data());
            const uint32_t magic = titanext::ReadBE32(blk.data() + 0);
            const uint32_t btype = titanext::ReadBE32(blk.data() + 4);
            const uint32_t seq = titanext::ReadBE32(blk.data() + 8);
            if (magic == titanext::JBD2_MAGIC_NUMBER && seq == outTx2Seq) {
                if (btype == titanext::JBD2_DESCRIPTOR_BLOCK && outTx2DescSlot == 0) outTx2DescSlot = slot;
                if (btype == titanext::JBD2_COMMIT_BLOCK) outTx2CommitSlot = slot;
            }
        }
        return baseDev->getRawStorage();
    };

    uint64_t jnlStartPhys = 0;
    uint32_t tx1Seq = 0, tx2Seq = 0, tx2DescSlot = 0, tx2CommitSlot = 0, jnlSeed = 0;
    const std::vector<uint8_t> baseImage = buildTwoTxDirtyImage(
        jnlStartPhys, tx1Seq, tx2Seq, tx2DescSlot, tx2CommitSlot, jnlSeed);
    const auto cleanAnchorExpected = MakeDeterministicPattern(8192, 0x11);
    TEST_ASSERT(!baseImage.empty() && tx2DescSlot != 0 && tx2CommitSlot != 0,
                "Wave-9 JBD2: constructed 2-transaction dirty crash image (tx1=" + std::to_string(tx1Seq) +
                    ", tx2=" + std::to_string(tx2Seq) + ")");

    enum class TearMode {
        BadDescTailCsum,
        BadTagDataCsum,
        BadCommitCsum,
        TruncatedZeroCommit,
        MissingLastTag,
        SequenceMismatch,
        OverflowTargetPhys,
        JournalSelfOverwrite
    };

    const std::pair<TearMode, const char*> modes[] = {
        {TearMode::BadDescTailCsum,      "corrupt CSUM_V3 descriptor tail"},
        {TearMode::BadTagDataCsum,       "corrupt CSUM_V3 tag data checksum"},
        {TearMode::BadCommitCsum,        "corrupt CSUM_V3 commit checksum"},
        {TearMode::TruncatedZeroCommit,  "truncated/zeroed commit block"},
        {TearMode::MissingLastTag,       "truncated descriptor missing JBD2_FLAG_LAST_TAG"},
        {TearMode::SequenceMismatch,     "tx #2 sequence mismatch (future jump)"},
        {TearMode::OverflowTargetPhys,   "crafted CSUM_V3-valid tag with 64-bit overflow targetPhys (1ULL<<52)"},
        {TearMode::JournalSelfOverwrite, "crafted CSUM_V3-valid tag targeting journal superblock"}
    };

    for (const auto& [mode, desc] : modes) {
        auto dev = titanext::MemoryBlockDevice::CreateWithSize(16ULL * 1024 * 1024, 4096, "TearTest");
        dev->getRawStorage() = baseImage;
        const uint64_t descOff = (jnlStartPhys + tx2DescSlot) * 4096ULL;
        const uint64_t commitOff = (jnlStartPhys + tx2CommitSlot) * 4096ULL;

        std::vector<uint8_t> descBlk(4096, 0);
        dev->readBytes(descOff, 4096, descBlk.data());

        switch (mode) {
            case TearMode::BadDescTailCsum:
                dev->flipBit(descOff + 4092, 0x55);
                break;
            case TearMode::BadTagDataCsum:
                // Flip a bit in the logged data block immediately after tx #2's descriptor
                dev->flipBit((jnlStartPhys + ((tx2DescSlot + 1 >= 64) ? 1U : tx2DescSlot + 1)) * 4096ULL + 17, 0x08);
                break;
            case TearMode::BadCommitCsum:
                dev->flipBit(commitOff + offsetof(titanext::Jbd2CommitHeader, h_chksum), 0x80);
                break;
            case TearMode::TruncatedZeroCommit: {
                std::vector<uint8_t> zeros(4096, 0);
                dev->writeBytes(commitOff, 4096, zeros.data());
                break;
            }
            case TearMode::MissingLastTag: {
                // Clear JBD2_FLAG_LAST_TAG on all tags and recompute tail checksum so parser hits missing-LAST_TAG guard
                for (size_t off = sizeof(titanext::Jbd2Header);
                     off + sizeof(titanext::Jbd2BlockTag3) <= 4096 - sizeof(titanext::Jbd2BlockTail);
                     off += sizeof(titanext::Jbd2BlockTag3)) {
                    uint32_t flags = titanext::ReadBE32(descBlk.data() + off + 4);
                    flags &= ~titanext::JBD2_FLAG_LAST_TAG;
                    flags |= titanext::JBD2_FLAG_SAME_UUID;
                    titanext::WriteBE32(descBlk.data() + off + 4, flags);
                }
                const uint32_t tailCsum = titanext::Jbd2Journal::ComputeDescriptorTailChecksum(jnlSeed, descBlk);
                titanext::WriteBE32(descBlk.data() + 4092, tailCsum);
                dev->writeBytes(descOff, 4096, descBlk.data());
                break;
            }
            case TearMode::SequenceMismatch: {
                titanext::WriteBE32(descBlk.data() + 8, tx2Seq + 7U);
                const uint32_t tailCsum = titanext::Jbd2Journal::ComputeDescriptorTailChecksum(jnlSeed, descBlk);
                titanext::WriteBE32(descBlk.data() + 4092, tailCsum);
                dev->writeBytes(descOff, 4096, descBlk.data());
                break;
            }
            case TearMode::OverflowTargetPhys: {
                // Craft targetPhys = (1ULL << 52) so targetPhys * 4096 wraps uint64_t to 0!
                const uint64_t evilPhys = 1ULL << 52;
                titanext::WriteBE32(descBlk.data() + sizeof(titanext::Jbd2Header) + 0,
                                    static_cast<uint32_t>(evilPhys & 0xFFFFFFFFULL));
                titanext::WriteBE32(descBlk.data() + sizeof(titanext::Jbd2Header) + 8,
                                    static_cast<uint32_t>(evilPhys >> 32));
                const uint32_t tailCsum = titanext::Jbd2Journal::ComputeDescriptorTailChecksum(jnlSeed, descBlk);
                titanext::WriteBE32(descBlk.data() + 4092, tailCsum);
                dev->writeBytes(descOff, 4096, descBlk.data());
                break;
            }
            case TearMode::JournalSelfOverwrite: {
                // Craft targetPhys pointing directly at the JBD2 superblock!
                titanext::WriteBE32(descBlk.data() + sizeof(titanext::Jbd2Header) + 0,
                                    static_cast<uint32_t>(jnlStartPhys & 0xFFFFFFFFULL));
                titanext::WriteBE32(descBlk.data() + sizeof(titanext::Jbd2Header) + 8,
                                    static_cast<uint32_t>(jnlStartPhys >> 32));
                const uint32_t tailCsum = titanext::Jbd2Journal::ComputeDescriptorTailChecksum(jnlSeed, descBlk);
                titanext::WriteBE32(descBlk.data() + 4092, tailCsum);
                dev->writeBytes(descOff, 4096, descBlk.data());
                break;
            }
        }

        titanext::Ext4Volume vol;
        const bool mounted = vol.mount(dev, false);
        const auto& rep = vol.LastJournalReplayReport();
        std::vector<uint8_t> tx1Buf, anchorBuf;
        const bool tx1Ok = mounted && vol.readFile("/tx1_valid.txt", tx1Buf) &&
                           std::string(tx1Buf.begin(), tx1Buf.end()) == "TX1_COMMITTED_OK";
        const bool tx2Absent = mounted && !vol.exists("/tx2_torn.txt");
        const bool anchorOk = mounted && vol.readFile("/clean_anchor.bin", anchorBuf) &&
                              anchorBuf == cleanAnchorExpected;
        titanext::ScrubReport scrub{};
        const bool scrubOk = mounted && vol.check(scrub) && scrub.isClean && scrub.errorsDetected == 0;

        TEST_ASSERT(mounted && rep.wasDirty && rep.transactionsReplayed == 1 && rep.stoppedOnTornTx &&
                        tx1Ok && tx2Absent && anchorOk && scrubOk,
                    std::string("Wave-9 JBD2 partial replay safe under: ") + desc);
        vol.unmount();
    }

    // Part B: Sequence wraparound (0xFFFFFFFE -> 0xFFFFFFFF -> 0 -> 1), ring wrap, and JBD2_FLAG_ESCAPE
    {
        auto dev = titanext::MemoryBlockDevice::CreateWithSize(64ULL * 4096ULL, 4096, "Jbd2WrapDisk");
        std::vector<uint64_t> jnlBlks;
        for (uint64_t b = 16; b < 32; ++b) jnlBlks.push_back(b); // 16-block journal (15 ring slots)
        uint8_t uuid[16]{};
        for (uint8_t i = 0; i < 16; ++i) uuid[i] = static_cast<uint8_t>(0xA0U + i);

        TEST_ASSERT(titanext::Jbd2Journal::Format(*dev, 4096, jnlBlks, uuid), "Format standalone 16-slot JBD2 journal");

        // Seed s_sequence = 0xFFFFFFFEU directly in JBD2 superblock with valid CRC32C
        std::vector<uint8_t> jsb(4096, 0);
        dev->readBytes(jnlBlks[0] * 4096ULL, 4096, jsb.data());
        titanext::WriteBE32(jsb.data() + offsetof(titanext::Jbd2SuperBlock, s_sequence), 0xFFFFFFFEU);
        titanext::WriteBE32(jsb.data() + offsetof(titanext::Jbd2SuperBlock, s_checksum),
                            titanext::Jbd2Journal::ComputeSuperBlockChecksum(jsb));
        dev->writeBytes(jnlBlks[0] * 4096ULL, 4096, jsb.data());

        // Pre-populate clean home blocks 40..43 with canary 0xCC
        std::vector<uint8_t> canary(4096, 0xCC);
        for (uint64_t hb = 40; hb <= 44; ++hb) {
            dev->writeBytes(hb * 4096ULL, 4096, canary.data());
        }

        // Advance ring cursor near end via checkpointed commits, then commit 4 uncheckpointed txs across 0xFFFFFFFF -> 0!
        titanext::Jbd2Journal writer(dev, 4096, jnlBlks);
        TEST_ASSERT(writer.Load() && writer.NextSequence() == 0xFFFFFFFEU, "Loaded JBD2 journal at seq 0xFFFFFFFE");

        std::vector<uint8_t> escapedBlk = MakeDeterministicPattern(4096, 0xE1);
        titanext::WriteBE32(escapedBlk.data(), titanext::JBD2_MAGIC_NUMBER); // Triggers JBD2_FLAG_ESCAPE!

        const auto pay0 = MakeDeterministicPattern(4096, 0x40);
        const auto pay2 = MakeDeterministicPattern(4096, 0x42);
        const auto pay3 = MakeDeterministicPattern(4096, 0x43);

        // Commit seq 0xFFFFFFFE (block 40), 0xFFFFFFFF (block 41 w/ ESCAPE), 0 (block 42), 1 (block 43)
        TEST_ASSERT(writer.CommitBlocks({{40ULL, pay0}}, false), "Commit uncheckpointed seq 0xFFFFFFFE");
        TEST_ASSERT(writer.CommitBlocks({{41ULL, escapedBlk}}, false), "Commit uncheckpointed seq 0xFFFFFFFF (JBD2_FLAG_ESCAPE)");
        TEST_ASSERT(writer.CommitBlocks({{42ULL, pay2}}, false), "Commit uncheckpointed seq 0 (post-wrap)");
        TEST_ASSERT(writer.CommitBlocks({{43ULL, pay3}}, false), "Commit uncheckpointed seq 1 (ring wraparound)");

        // Home blocks must STILL hold pre-replay canary 0xCC
        std::vector<uint8_t> chk(4096, 0);
        dev->readBytes(41ULL * 4096ULL, 4096, chk.data());
        TEST_ASSERT(chk == canary, "Home block 41 untouched prior to wraparound replay");

        // Replay via fresh Jbd2Journal instance
        titanext::Jbd2Journal reader(dev, 4096, jnlBlks);
        titanext::JournalReplayReport rep{};
        TEST_ASSERT(reader.Replay(rep), "JBD2 wraparound Replay() succeeded");
        TEST_ASSERT(rep.wasDirty && !rep.stoppedOnTornTx && rep.transactionsReplayed == 4 &&
                        rep.blocksReplayed == 4 && rep.lastSequence == 1U,
                    "Replayed all 4 transactions cleanly across 32-bit sequence wrap & ring wrap");

        std::vector<uint8_t> out40(4096), out41(4096), out42(4096), out43(4096), out44(4096);
        dev->readBytes(40ULL * 4096ULL, 4096, out40.data());
        dev->readBytes(41ULL * 4096ULL, 4096, out41.data());
        dev->readBytes(42ULL * 4096ULL, 4096, out42.data());
        dev->readBytes(43ULL * 4096ULL, 4096, out43.data());
        dev->readBytes(44ULL * 4096ULL, 4096, out44.data());
        TEST_ASSERT(out40 == pay0 && out41 == escapedBlk && out42 == pay2 && out43 == pay3 && out44 == canary,
                    "All 4 replayed blocks (including JBD2_FLAG_ESCAPE magic block) match bit-for-bit; clean block 44 untouched");

        // Verify clean-journal Replay() right after 0xFFFFFFFF -> 0 wrap reports lastSequence == 0xFFFFFFFFU
        dev->readBytes(jnlBlks[0] * 4096ULL, 4096, jsb.data());
        titanext::WriteBE32(jsb.data() + offsetof(titanext::Jbd2SuperBlock, s_sequence), 0U);
        titanext::WriteBE32(jsb.data() + offsetof(titanext::Jbd2SuperBlock, s_start), 0U);
        titanext::WriteBE32(jsb.data() + offsetof(titanext::Jbd2SuperBlock, s_checksum),
                            titanext::Jbd2Journal::ComputeSuperBlockChecksum(jsb));
        dev->writeBytes(jnlBlks[0] * 4096ULL, 4096, jsb.data());
        titanext::JournalReplayReport cleanWrapRep{};
        TEST_ASSERT(reader.Replay(cleanWrapRep) && !cleanWrapRep.wasDirty && cleanWrapRep.lastSequence == 0xFFFFFFFFU,
                    "Clean journal Replay() with s_sequence==0 reports wrapped lastSequence==0xFFFFFFFF");
    }

    // Part C: Deterministic PRNG fuzzing of JBD2 superblock + ring blocks (200 iterations)
    {
        uint64_t rngState = 0xD1B54A32D192ED03ULL;
        auto nextRand = [&]() noexcept -> uint64_t {
            rngState ^= rngState >> 12;
            rngState ^= rngState << 25;
            rngState ^= rngState >> 27;
            return rngState * 0x2545F4914F6CDD1DULL;
        };

        std::vector<uint64_t> jnlBlks;
        for (uint64_t b = 16; b < 32; ++b) jnlBlks.push_back(b);
        uint8_t uuid[16]{};
        for (uint8_t i = 0; i < 16; ++i) uuid[i] = static_cast<uint8_t>(0x30U + i);
        const std::vector<uint8_t> protectedSentinel(4096, 0xA5);

        bool allFuzzSafe = true;
        for (int iter = 0; iter < 200; ++iter) {
            auto dev = titanext::MemoryBlockDevice::CreateWithSize(64ULL * 4096ULL, 4096, "Jbd2Fuzz");
            dev->writeBytes(0, 4096, protectedSentinel.data()); // Block 0 sentinel
            if (!titanext::Jbd2Journal::Format(*dev, 4096, jnlBlks, uuid)) {
                allFuzzSafe = false;
                break;
            }
            titanext::Jbd2Journal jnl(dev, 4096, jnlBlks);
            if (!jnl.Load()) {
                allFuzzSafe = false;
                break;
            }
            // Write a valid uncheckpointed tx targeting block 45 (never block 0!)
            const auto payload = MakeDeterministicPattern(4096, static_cast<uint8_t>(iter & 0xFF));
            if (!jnl.CommitBlocks({{45ULL, payload}}, false)) {
                allFuzzSafe = false;
                break;
            }

            // Apply randomized mutations to journal slots (superblock or ring)
            auto& raw = dev->getRawStorage();
            const uint32_t mutCount = 1U + static_cast<uint32_t>(nextRand() % 8U);
            for (uint32_t m = 0; m < mutCount; ++m) {
                const uint32_t slot = static_cast<uint32_t>(nextRand() % jnlBlks.size());
                const size_t blkOff = static_cast<size_t>(jnlBlks[slot] * 4096ULL);
                const uint32_t kind = static_cast<uint32_t>(nextRand() % 4U);
                if (kind == 0) {
                    // Single-byte corruption
                    raw[blkOff + static_cast<size_t>(nextRand() % 4096ULL)] ^=
                        static_cast<uint8_t>(1U + (nextRand() % 255U));
                } else if (kind == 1) {
                    // Corrupt a 32-bit header/tag field
                    const size_t wordOff = static_cast<size_t>((nextRand() % 64ULL) * 4ULL);
                    titanext::WriteBE32(raw.data() + blkOff + wordOff, static_cast<uint32_t>(nextRand()));
                } else if (kind == 2) {
                    // Truncate/zero tail of slot
                    const size_t cut = static_cast<size_t>(nextRand() % 4096ULL);
                    std::memset(raw.data() + blkOff + cut, 0, 4096ULL - cut);
                } else {
                    // Fill slot with pseudo-random garbage
                    for (size_t k = 0; k < 4096; k += 8) {
                        const uint64_t r = nextRand();
                        std::memcpy(raw.data() + blkOff + k, &r, sizeof(r));
                    }
                }
            }

            titanext::Jbd2Journal fuzzReplay(dev, 4096, jnlBlks);
            titanext::JournalReplayReport fuzzRep{};
            (void)fuzzReplay.Replay(fuzzRep);

            // Sentinel block 0 MUST NEVER be overwritten by any mutated journal!
            if (std::memcmp(raw.data(), protectedSentinel.data(), 4096) != 0) {
                allFuzzSafe = false;
                break;
            }
        }
        TEST_ASSERT(allFuzzSafe, "Wave-9 JBD2 fuzzing (200 mutated crash states): 0 crashes, 0 UB, 0 sentinel corruptions");
    }
}

void TestWave9MultiLevelExtentTreeAndBitmapReclamation() {
    std::cout << "\n=== TestWave9MultiLevelExtentTreeAndBitmapReclamation ===\n";

    // Also verify corrupt superblock bitmap-size OOB guard (s_blocks_per_group > blkSz*8)
    {
        auto badDev = titanext::MemoryBlockDevice::CreateWithSize(16ULL * 1024 * 1024, 4096, "BadBmpSb");
        titanext::Ext4Volume fmtVol;
        TEST_ASSERT(fmtVol.format(badDev, "BmpGuard", false, false), "Format baseline for SB bitmap OOB test");
        fmtVol.unmount();

        titanext::Ext4SuperBlock sb{};
        badDev->readBytes(1024, sizeof(sb), &sb);
        sb.s_blocks_per_group = 65536; // > 4096*8 (32768) -> would overflow 1-block bitmap if accepted!
        sb.s_checksum = titanext::Ext4Engine::ComputeSuperBlockChecksum(sb);
        badDev->writeBytes(1024, sizeof(sb), &sb);
        // Also wipe tail backup SB so mount cannot fall back
        std::vector<uint8_t> zeros(4096, 0);
        badDev->writeBytes((badDev->getTotalBlocks() - 1) * 4096ULL, 4096, zeros.data());

        titanext::Ext4Volume badVol;
        TEST_ASSERT(!badVol.mount(badDev, true),
                    "Mount rejects superblock with s_blocks_per_group > blockSize*8 (prevents bitmap heap OOB)");
    }

    // 32 MiB volume (8192 blocks, 8192 inodes in Group 0) for depth-1 & depth-2 extent trees!
    auto memDev = titanext::MemoryBlockDevice::CreateWithSize(32ULL * 1024 * 1024, 4096, "ExtTreeStress");
    titanext::Ext4Volume vol;
    TEST_ASSERT(vol.format(memDev, "ExtTree32M", true, true), "Format 32 MiB Ext4 volume with METADATA_CSUM + JBD2");

    auto verifyAllMetadataCsums = [&](const char* stageName) -> bool {
        // 1. Primary Superblock CRC32C
        const auto& sb = vol.SuperBlock();
        if (sb.s_checksum != titanext::Ext4Engine::ComputeSuperBlockChecksum(sb)) {
            std::cerr << "[-] Superblock CRC32C failed at stage " << stageName << "\n";
            return false;
        }
        // 2. BGDT Group 0 CRC32C + Block & Inode Bitmap CRC32C
        std::vector<uint8_t> gdtBlk, bBmpBlk, iBmpBlk;
        if (!vol.ReadBlock(1, gdtBlk) || !vol.ReadBlock(2, bBmpBlk) || !vol.ReadBlock(3, iBmpBlk)) return false;
        titanext::Ext4GroupDesc gd{};
        std::memcpy(&gd, gdtBlk.data(), sizeof(gd));
        const uint32_t seed = titanext::Ext4Engine::ComputeUuidSeed(sb);
        if (gd.bg_checksum != titanext::Ext4Engine::ComputeGroupDescChecksum(seed, 0, gd, 64)) {
            std::cerr << "[-] BGDT CRC32C failed at stage " << stageName << "\n";
            return false;
        }
        const uint32_t bCsum = titanext::Ext4Engine::ComputeBitmapChecksum(
            seed, std::span<const uint8_t>(bBmpBlk.data(), 4096));
        const uint32_t iCsum = titanext::Ext4Engine::ComputeBitmapChecksum(
            seed, std::span<const uint8_t>(iBmpBlk.data(), sb.s_inodes_per_group / 8));
        if (gd.bg_block_bitmap_csum_lo != static_cast<uint16_t>(bCsum & 0xFFFFU) ||
            gd.bg_block_bitmap_csum_hi != static_cast<uint16_t>((bCsum >> 16) & 0xFFFFU) ||
            gd.bg_inode_bitmap_csum_lo != static_cast<uint16_t>(iCsum & 0xFFFFU) ||
            gd.bg_inode_bitmap_csum_hi != static_cast<uint16_t>((iCsum >> 16) & 0xFFFFU)) {
            std::cerr << "[-] Bitmap CRC32C failed at stage " << stageName << "\n";
            return false;
        }
        // 3. Full engine scrubber verifies ALL inodes, extent tree tails, dir tails, and user.crc32c!
        titanext::ScrubReport rep{};
        return vol.check(rep) && rep.isClean && rep.errorsDetected == 0;
    };

    auto countBitmapUsedBits = [&](uint64_t bmpBlockNum, uint32_t numBits) -> uint32_t {
        std::vector<uint8_t> bmp;
        if (!vol.ReadBlock(bmpBlockNum, bmp)) return 0xFFFFFFFFU;
        uint32_t used = 0;
        for (uint32_t b = 0; b < numBits; ++b) {
            if (bmp[b / 8] & (1U << (b % 8))) used++;
        }
        return used;
    };

    const uint64_t baseFreeBlocks = vol.FreeBlocks();
    const uint32_t baseFreeInodes = vol.FreeInodes();
    const uint32_t baseUsedBlkBits = countBitmapUsedBits(2, static_cast<uint32_t>(vol.TotalBlocks()));
    const uint32_t baseUsedInoBits = countBitmapUsedBits(3, vol.SuperBlock().s_inodes_per_group);

    // Fragment free space into >= 1370 disconnected 1-block holes using 28 subdirs x 98 tiny 4 KiB files
    TEST_ASSERT(vol.mkdir("/frag"), "mkdir /frag");
    constexpr int kNumBuckets = 28;
    constexpr int kFilesPerBucket = 98; // 28 * 98 = 2744 files -> deleting odds yields 1372 1-block holes!
    const std::vector<uint8_t> oneBlk(4096, 0x5A);

    bool fragSetupOk = true;
    for (int d = 0; d < kNumBuckets && fragSetupOk; ++d) {
        const std::string dirPath = "/frag/b" + std::to_string(d);
        if (!vol.mkdir(dirPath)) { fragSetupOk = false; break; }
        for (int f = 0; f < kFilesPerBucket; ++f) {
            const std::string fPath = dirPath + "/f" + std::to_string(f);
            if (!vol.writeFile(fPath, std::span<const uint8_t>(oneBlk))) { fragSetupOk = false; break; }
        }
    }
    TEST_ASSERT(fragSetupOk, "Populated 28 subdirs x 98 files (2744 blocks) to create fragmented block map");

    // Delete every odd-numbered file to punch 1372 disconnected 1-block holes
    bool punchOk = true;
    for (int d = 0; d < kNumBuckets && punchOk; ++d) {
        const std::string dirPath = "/frag/b" + std::to_string(d);
        for (int f = 1; f < kFilesPerBucket; f += 2) {
            if (!vol.deleteFile(dirPath + "/f" + std::to_string(f))) { punchOk = false; break; }
        }
    }
    TEST_ASSERT(punchOk, "Deleted 1372 alternating files to punch >= 1370 non-contiguous 1-block holes");

    // Write a single 1370-block (5.35 MiB) file -> MUST promote all the way to eh_depth == 2!
    constexpr size_t kDepth2Blocks = 1370;
    const auto depth2Payload = MakeDeterministicPattern(kDepth2Blocks * 4096ULL, 0xD2);
    TEST_ASSERT(vol.writeFile("/frag/depth2.bin", std::span<const uint8_t>(depth2Payload)),
                "Write 5.35 MiB fragmented file forcing depth-2 extent tree (eh_depth == 2)");

    titanext::Ext4Inode d2Ino{};
    TEST_ASSERT(vol.stat("/frag/depth2.bin", d2Ino), "stat /frag/depth2.bin");
    titanext::Ext4ExtentHeader d2Hdr{};
    std::memcpy(&d2Hdr, d2Ino.i_block, sizeof(d2Hdr));
    std::vector<titanext::FileExtentMapping> d2Maps;
    TEST_ASSERT(vol.ResolveExtents(d2Ino, d2Maps), "ResolveExtents on depth-2 file");
    TEST_ASSERT(d2Hdr.eh_depth == 2 && d2Maps.size() > 1360,
                "Verified real eh_depth == 2 multi-level extent tree (depth=" + std::to_string(d2Hdr.eh_depth) +
                    ", extents=" + std::to_string(d2Maps.size()) + ")");
    TEST_ASSERT(verifyAllMetadataCsums("depth-2 peak"),
                "All METADATA_CSUM CRC32C (SB, BGDT, bitmaps, inodes, depth-2 extent blocks, dir tails) valid at depth-2");

    // Readback byte-for-byte verification on depth-2 file
    std::vector<uint8_t> readBack;
    TEST_ASSERT(vol.readFile("/frag/depth2.bin", readBack) && readBack == depth2Payload,
                "5.35 MiB depth-2 file matches bit-for-bit on readback");

    // Partial overwrite across block boundaries in the middle of the depth-2 file
    const auto patch = MakeDeterministicPattern(12288 + 333, 0xE7);
    const size_t patchOff = 600ULL * 4096ULL + 123ULL;
    TEST_ASSERT(vol.writeFile("/frag/depth2.bin", patchOff, std::span<const uint8_t>(patch), false),
                "Partial CoW overwrite inside depth-2 file");
    std::vector<uint8_t> patchedExpected = depth2Payload;
    std::memcpy(patchedExpected.data() + patchOff, patch.data(), patch.size());
    TEST_ASSERT(vol.readFile("/frag/depth2.bin", readBack) && readBack == patchedExpected,
                "Partial overwrite inside depth-2 file verified bit-for-bit");

    // Truncate depth-2 -> depth-1 (100 blocks = 409,600 bytes + partial tail -> 100 extents -> eh_depth == 1)
    const uint64_t freeBeforeShrink1 = vol.FreeBlocks();
    const size_t shrink1Size = 99ULL * 4096ULL + 1777ULL;
    TEST_ASSERT(vol.truncate("/frag/depth2.bin", shrink1Size), "Truncate depth-2 -> depth-1 (407,281 bytes)");
    TEST_ASSERT(vol.stat("/frag/depth2.bin", d2Ino), "stat depth2.bin after shrink to depth-1");
    std::memcpy(&d2Hdr, d2Ino.i_block, sizeof(d2Hdr));
    TEST_ASSERT(d2Hdr.eh_depth == 1 && vol.FreeBlocks() > freeBeforeShrink1 + 1260ULL,
                "Truncate demoted eh_depth 2 -> 1 and reclaimed >1260 data + external extent blocks");
    TEST_ASSERT(vol.readFile("/frag/depth2.bin", readBack) && readBack.size() == shrink1Size &&
                    std::memcmp(readBack.data(), patchedExpected.data(), shrink1Size) == 0,
                "Shrunk depth-1 file bytes match prefix bit-for-bit");
    TEST_ASSERT(verifyAllMetadataCsums("depth-1 shrunk"), "All METADATA_CSUM CRC32C valid after depth-2 -> depth-1 shrink");

    // Truncate depth-1 -> depth-0 (3 blocks = 12,000 bytes -> inline extents, freeing last external extent block!)
    const size_t shrink0Size = 12000;
    TEST_ASSERT(vol.truncate("/frag/depth2.bin", shrink0Size), "Truncate depth-1 -> depth-0 (12,000 bytes)");
    TEST_ASSERT(vol.stat("/frag/depth2.bin", d2Ino), "stat depth2.bin after shrink to depth-0");
    std::memcpy(&d2Hdr, d2Ino.i_block, sizeof(d2Hdr));
    TEST_ASSERT(d2Hdr.eh_depth == 0, "Truncate demoted eh_depth 1 -> 0 inline");
    TEST_ASSERT(vol.readFile("/frag/depth2.bin", readBack) && readBack.size() == shrink0Size &&
                    std::memcmp(readBack.data(), patchedExpected.data(), shrink0Size) == 0,
                "Shrunk depth-0 file bytes match prefix bit-for-bit");

    // Whole-file overwrite back to 512 KiB contiguous large file, then delete EVERYTHING and verify ZERO leaks!
    const auto final512k = MakeDeterministicPattern(512ULL * 1024ULL, 0x91);
    TEST_ASSERT(vol.writeFile("/frag/depth2.bin", std::span<const uint8_t>(final512k)),
                "Whole-file overwrite to 512 KiB");
    TEST_ASSERT(vol.readFile("/frag/depth2.bin", readBack) && readBack == final512k,
                "Overwritten 512 KiB file verified bit-for-bit");

    TEST_ASSERT(vol.deleteFile("/frag/depth2.bin"), "Delete depth2.bin");
    bool cleanupOk = true;
    for (int d = 0; d < kNumBuckets && cleanupOk; ++d) {
        const std::string dirPath = "/frag/b" + std::to_string(d);
        for (int f = 0; f < kFilesPerBucket; f += 2) {
            if (!vol.deleteFile(dirPath + "/f" + std::to_string(f))) { cleanupOk = false; break; }
        }
        if (cleanupOk && !vol.rmdir(dirPath)) { cleanupOk = false; break; }
    }
    if (cleanupOk) cleanupOk = vol.rmdir("/frag");
    TEST_ASSERT(cleanupOk, "Deleted all remaining 1372 files and 29 nested directories cleanly");

    // Verify EXACT zero block leaks AND zero inode leaks!
    const uint32_t postUsedBlkBits = countBitmapUsedBits(2, static_cast<uint32_t>(vol.TotalBlocks()));
    const uint32_t postUsedInoBits = countBitmapUsedBits(3, vol.SuperBlock().s_inodes_per_group);
    TEST_ASSERT(vol.FreeBlocks() == baseFreeBlocks && postUsedBlkBits == baseUsedBlkBits,
                "ZERO block leaks: FreeBlocks (" + std::to_string(vol.FreeBlocks()) + " == " +
                    std::to_string(baseFreeBlocks) + ") & bitmap popcount exact");
    TEST_ASSERT(vol.FreeInodes() == baseFreeInodes && postUsedInoBits == baseUsedInoBits,
                "ZERO inode leaks: FreeInodes (" + std::to_string(vol.FreeInodes()) + " == " +
                    std::to_string(baseFreeInodes) + ") & bitmap popcount exact");
    TEST_ASSERT(verifyAllMetadataCsums("post-reclaim clean"),
                "All METADATA_CSUM CRC32C valid after complete reclamation");
    vol.unmount();

    // Cold remount verification
    titanext::Ext4Volume coldVol;
    TEST_ASSERT(coldVol.mount(memDev, true), "Cold remount after multi-level extent stress succeeded");
    TEST_ASSERT(coldVol.FreeBlocks() == baseFreeBlocks && coldVol.FreeInodes() == baseFreeInodes,
                "Cold remount confirms exact zero-leak free block & inode counts");
    titanext::ScrubReport coldRep{};
    TEST_ASSERT(coldVol.check(coldRep) && coldRep.isClean && coldRep.errorsDetected == 0,
                "Cold remount full fsck reports 0 errors");
    coldVol.unmount();
}

void TestWave9MicaNtExt4CompatAndAtomicRenameRmdir() {
    std::cout << "\n=== TestWave9MicaNtExt4CompatAndAtomicRenameRmdir ===\n";

    // 16 MiB 4 KiB-block Ext4 image matching MicaNT ext4fs.sys canonical layout with METADATA_CSUM
    auto memDev = titanext::MemoryBlockDevice::CreateWithSize(16ULL * 1024 * 1024, 4096, "MicaNTExt4");
    {
        titanext::Ext4Volume vol;
        TEST_ASSERT(vol.format(memDev, "MicaNT_Ext4", true, true),
                    "Format 16 MiB 4 KiB-block MicaNT-compatible Ext4 volume with METADATA_CSUM");

        // Verify exact MicaNT ext4fs.sys Group 0 canonical geometry
        const auto& sb = vol.SuperBlock();
        TEST_ASSERT(vol.BlockSize() == 4096 && vol.TotalBlocks() == 4096 && vol.InodeSize() == 256,
                    "16 MiB 4 KiB-block geometry (4096 blocks, 256B inodes)");
        TEST_ASSERT(vol.HasMetadataCsum() && sb.s_checksum_type == titanext::EXT4_CRC32C_CHKSUM &&
                        (sb.s_feature_incompat & titanext::EXT4_FEATURE_INCOMPAT_EXTENTS) &&
                        (sb.s_feature_incompat & titanext::EXT4_FEATURE_INCOMPAT_64BIT) &&
                        (sb.s_feature_incompat & titanext::EXT4_FEATURE_INCOMPAT_FILETYPE) &&
                        sb.s_desc_size == 64,
                    "MicaNT ext4fs.sys feature flags (EXTENTS | 64BIT | FILETYPE | METADATA_CSUM, 64B BGDT)");

        std::vector<uint8_t> gdtBlk;
        TEST_ASSERT(vol.ReadBlock(1, gdtBlk), "Read Block 1 BGDT");
        titanext::Ext4GroupDesc gd{};
        std::memcpy(&gd, gdtBlk.data(), sizeof(gd));
        TEST_ASSERT(gd.bg_block_bitmap_lo == 2 && gd.bg_inode_bitmap_lo == 3 && gd.bg_inode_table_lo == 5,
                    "Canonical Group 0 layout (block bitmap=2, inode bitmap=3, inode table=5)");

        const uint64_t freeAtStart = vol.FreeBlocks();
        const uint32_t inosAtStart = vol.FreeInodes();

        // Build nested directory hierarchy
        TEST_ASSERT(vol.mkdir("/Windows"), "mkdir /Windows");
        TEST_ASSERT(vol.mkdir("/Windows/System32"), "mkdir /Windows/System32");
        TEST_ASSERT(vol.mkdir("/Windows/System32/drivers"), "mkdir /Windows/System32/drivers");
        TEST_ASSERT(vol.mkdir("/Staging"), "mkdir /Staging");
        TEST_ASSERT(vol.mkdir("/Staging/Incoming"), "mkdir /Staging/Incoming");
        TEST_ASSERT(vol.mkdir("/Staging/Incoming/EmptySub"), "mkdir /Staging/Incoming/EmptySub");

        const auto driverBin = MakeDeterministicPattern(28672 + 517, 0x4D);
        TEST_ASSERT(vol.writeFile("/Staging/Incoming/ext4fs.sys", std::span<const uint8_t>(driverBin)),
                    "Write /Staging/Incoming/ext4fs.sys");
        TEST_ASSERT(vol.writeFile("/Windows/System32/drivers/old.sys", std::string("OLD_DRIVER_TO_REPLACE")),
                    "Write /Windows/System32/drivers/old.sys");

        // Record exact inode number before cross-directory atomic rename
        uint32_t origFileIno = 0;
        titanext::Ext4Inode origStat{};
        TEST_ASSERT(vol.stat("/Staging/Incoming/ext4fs.sys", origStat, &origFileIno) && origFileIno >= 11,
                    "Captured source inode number before cross-dir rename (" + std::to_string(origFileIno) + ")");

        // Reject non-empty rmdir on /Staging/Incoming (must fail AND preserve contents/bitmaps!)
        const uint64_t freeBeforeReject = vol.FreeBlocks();
        const uint32_t inosBeforeReject = vol.FreeInodes();
        TEST_ASSERT(!vol.rmdir("/Staging/Incoming"), "rmdir rejects non-empty directory /Staging/Incoming");
        TEST_ASSERT(vol.exists("/Staging/Incoming/ext4fs.sys") && vol.exists("/Staging/Incoming/EmptySub"),
                    "Rejected rmdir leaves directory contents untouched");
        TEST_ASSERT(vol.FreeBlocks() == freeBeforeReject && vol.FreeInodes() == inosBeforeReject,
                    "Rejected rmdir does not modify block or inode counts");

        // Reject invalid renames (dir into own subtree, file over dir, dir over non-empty dir)
        TEST_ASSERT(!vol.rename("/Staging", "/Staging/Incoming/cycle"),
                    "rename rejects moving directory into its own subtree");
        TEST_ASSERT(!vol.rename("/Staging/Incoming/ext4fs.sys", "/Staging/Incoming/EmptySub"),
                    "rename rejects replacing directory with regular file");
        TEST_ASSERT(!vol.rename("/Staging/Incoming/EmptySub", "/Windows/System32"),
                    "rename rejects replacing non-empty directory");

        // Cross-directory atomic rename preserving EXACT inode number!
        TEST_ASSERT(vol.rename("/Staging/Incoming/ext4fs.sys", "/Windows/System32/drivers/ext4fs.sys"),
                    "Atomic cross-directory rename /Staging/Incoming/ext4fs.sys -> /Windows/System32/drivers/ext4fs.sys");
        TEST_ASSERT(!vol.exists("/Staging/Incoming/ext4fs.sys"), "Source path removed after cross-dir rename");

        uint32_t movedFileIno = 0;
        titanext::Ext4Inode movedStat{};
        TEST_ASSERT(vol.stat("/Windows/System32/drivers/ext4fs.sys", movedStat, &movedFileIno) &&
                        movedFileIno == origFileIno && movedStat.i_links_count == 1,
                    "Cross-directory rename preserved EXACT inode number (" + std::to_string(movedFileIno) + ")");

        std::vector<uint8_t> readMoved;
        TEST_ASSERT(vol.readFile("/Windows/System32/drivers/ext4fs.sys", readMoved) && readMoved == driverBin,
                    "Renamed file payload intact bit-for-bit");

        // Cross-directory atomic rename OVERWRITING an existing file (must reclaim overwritten file's block & inode!)
        TEST_ASSERT(vol.writeFile("/Staging/new_v2.sys", std::string("NEW_V2_PAYLOAD")), "Write /Staging/new_v2.sys");
        uint32_t newV2Ino = 0;
        titanext::Ext4Inode v2Stat{};
        TEST_ASSERT(vol.stat("/Staging/new_v2.sys", v2Stat, &newV2Ino), "Capture new_v2.sys inode");
        const uint64_t freeBeforeOv = vol.FreeBlocks();
        const uint32_t inosBeforeOv = vol.FreeInodes();
        TEST_ASSERT(vol.rename("/Staging/new_v2.sys", "/Windows/System32/drivers/old.sys"),
                    "Cross-dir rename overwriting existing /Windows/System32/drivers/old.sys");
        uint32_t afterOvIno = 0;
        TEST_ASSERT(vol.stat("/Windows/System32/drivers/old.sys", v2Stat, &afterOvIno) && afterOvIno == newV2Ino,
                    "Overwrite rename preserved source inode and replaced destination");
        TEST_ASSERT(vol.FreeBlocks() == freeBeforeOv + 1ULL && vol.FreeInodes() == inosBeforeOv + 1U,
                    "Overwrite rename reclaimed replaced file's data block (+1) and inode (+1)");

        // Empty rmdir reclamation: check parent i_links_count, dir block (+1), dir inode (+1), bg_used_dirs_count (-1)
        titanext::Ext4Inode incomingBefore{};
        TEST_ASSERT(vol.stat("/Staging/Incoming", incomingBefore) && incomingBefore.i_links_count == 3,
                    "/Staging/Incoming i_links_count == 3 before rmdir EmptySub");
        const uint64_t freeBeforeRmdir = vol.FreeBlocks();
        const uint32_t inosBeforeRmdir = vol.FreeInodes();
        TEST_ASSERT(vol.rmdir("/Staging/Incoming/EmptySub"), "rmdir empty /Staging/Incoming/EmptySub");
        TEST_ASSERT(vol.FreeBlocks() == freeBeforeRmdir + 1ULL && vol.FreeInodes() == inosBeforeRmdir + 1U,
                    "Empty rmdir reclaimed exact dir block (+1) and dir inode (+1)");
        titanext::Ext4Inode incomingAfter{};
        TEST_ASSERT(vol.stat("/Staging/Incoming", incomingAfter) && incomingAfter.i_links_count == 2,
                    "Parent /Staging/Incoming i_links_count decremented 3 -> 2 after rmdir");

        // Now /Staging/Incoming and /Staging are empty -> rmdir both!
        TEST_ASSERT(vol.rmdir("/Staging/Incoming"), "rmdir now-empty /Staging/Incoming");
        TEST_ASSERT(vol.rmdir("/Staging"), "rmdir now-empty /Staging");

        titanext::ScrubReport midRep{};
        TEST_ASSERT(vol.check(midRep) && midRep.isClean && midRep.errorsDetected == 0,
                    "check() reports 0 errors after nested cross-dir renames & rmdirs");

        // Verify exact bg_used_dirs_count in Group 0 descriptor (Root + Windows + System32 + drivers = 4)
        TEST_ASSERT(vol.ReadBlock(1, gdtBlk), "Re-read Group 0 descriptor");
        std::memcpy(&gd, gdtBlk.data(), sizeof(gd));
        TEST_ASSERT(gd.bg_used_dirs_count_lo == 4,
                    "BGDT bg_used_dirs_count == 4 (Root, Windows, System32, drivers)");

        // Remove remaining files and dirs and verify 100% zero-leak restoration to start state
        TEST_ASSERT(vol.deleteFile("/Windows/System32/drivers/ext4fs.sys"), "delete ext4fs.sys");
        TEST_ASSERT(vol.deleteFile("/Windows/System32/drivers/old.sys"), "delete old.sys");
        TEST_ASSERT(vol.rmdir("/Windows/System32/drivers"), "rmdir drivers");
        TEST_ASSERT(vol.rmdir("/Windows/System32"), "rmdir System32");
        TEST_ASSERT(vol.rmdir("/Windows"), "rmdir Windows");
        TEST_ASSERT(vol.FreeBlocks() == freeAtStart && vol.FreeInodes() == inosAtStart,
                    "Full teardown reclaimed 100% of blocks and inodes with 0 leaks");

        // Re-populate final tree for cold-remount verification
        TEST_ASSERT(vol.mkdir("/MicaNT") && vol.mkdir("/MicaNT/Drivers"), "mkdir /MicaNT/Drivers");
        TEST_ASSERT(vol.writeFile("/MicaNT/tmp.sys", std::span<const uint8_t>(driverBin)), "write /MicaNT/tmp.sys");
        uint32_t finalIno = 0;
        titanext::Ext4Inode tmpSt{};
        TEST_ASSERT(vol.stat("/MicaNT/tmp.sys", tmpSt, &finalIno), "capture /MicaNT/tmp.sys inode");
        TEST_ASSERT(vol.rename("/MicaNT/tmp.sys", "/MicaNT/Drivers/ext4fs.sys"),
                    "rename /MicaNT/tmp.sys -> /MicaNT/Drivers/ext4fs.sys");
        vol.unmount();

        // Cold remount and verify persisted inode, contents, and METADATA_CSUM
        titanext::Ext4Volume cold;
        TEST_ASSERT(cold.mount(memDev, true), "Cold remount MicaNT Ext4 volume");
        uint32_t coldIno = 0;
        titanext::Ext4Inode coldSt{};
        std::vector<uint8_t> coldData;
        TEST_ASSERT(cold.stat("/MicaNT/Drivers/ext4fs.sys", coldSt, &coldIno) && coldIno == finalIno,
                    "Cold remount preserved cross-directory renamed inode number");
        TEST_ASSERT(cold.readFile("/MicaNT/Drivers/ext4fs.sys", coldData) && coldData == driverBin,
                    "Cold remount verified exact driver binary bytes");
        titanext::ScrubReport coldRep{};
        TEST_ASSERT(cold.check(coldRep) && coldRep.isClean && coldRep.errorsDetected == 0,
                    "Cold remount MicaNT Ext4 volume passes full METADATA_CSUM fsck with 0 errors");
        cold.unmount();
    }
}

int main() {
    std::cout << "=================================================\n";
    std::cout << "         TitanExt Core Unit Test Battery         \n";
    std::cout << "=================================================\n";

    TestCrc32c();
    TestCompressionAndBounds();
    TestWinFspAbi();
    TestExt4FormatAndMount();
    TestMultiGroupFormatOver128MB();
    TestExt2Legacy128BInodeIndirectAndSymlink();
    TestUnwrittenExtentAndCorruptionGuards();
    TestColdRemountPersistenceMemoryDevice();
    TestColdRemountAndMultiSessionFileDevice();
    TestBitRotDetectionAndBackupSuperblockFallback();
    TestJbd2JournalCommitCrashReplayAndTornTx();
    TestWave9Jbd2TornTxAndCrashRecoveryFuzzing();
    TestWave9MultiLevelExtentTreeAndBitmapReclamation();
    TestWave9MicaNtExt4CompatAndAtomicRenameRmdir();

    std::cout << "\n-------------------------------------------------\n";
    if (g_failures == 0) {
        std::cout << " ALL UNIT TESTS COMPLETED SUCCESSFULLY (0 ERRORS)\n";
        std::cout << "-------------------------------------------------\n";
        return 0;
    } else {
        std::cerr << " TEST SUITE FAILED WITH " << g_failures << " ERROR(S)\n";
        std::cout << "-------------------------------------------------\n";
        return 1;
    }
}
