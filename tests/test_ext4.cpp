#include "titanext/ext4_engine.hpp"
#include "titanext/crc32c.hpp"
#include "titanext/compression.hpp"
#ifdef _WIN32
#include "titanext/winfsp_bridge.hpp"
#endif

#include <iostream>
#include <vector>
#include <string>
#include <filesystem>
#include <fstream>
#include <thread>
#include <atomic>
#include <cassert>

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
        // token: 1 literal (0x10), literal 'X', offset = 0x0005 (> 1 written byte!)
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

    const auto& sb = engine.SuperBlock();
    TEST_ASSERT(sb.s_magic == titanext::EXT4_SUPER_MAGIC, "Superblock magic is 0xEF53");
    TEST_ASSERT(sb.s_inode_size == 256, "Superblock s_inode_size is 256 bytes");
    TEST_ASSERT(sb.s_first_ino == 11, "First user inode is 11");
    TEST_ASSERT(sb.s_feature_incompat & titanext::EXT4_FEATURE_INCOMPAT_EXTENTS, "Extents feature enabled");
    // Verify free inodes count matches exact 11 allocated inodes (1..10 reserved + 11 README.txt)
    TEST_ASSERT(sb.s_free_inodes_count == sb.s_inodes_count - 11, "Free inodes count matches exact bitmap allocation (11 used)");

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
                "Multi-group (>128 MB) volume has valid GDT entries for ALL block groups");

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
    // 1024 ptrs/block at 4KB block size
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

    // Populate indirect pointer blocks
    uint32_t val = 34;
    std::memcpy(img.data() + 31ULL * BLK + 5 * 4, &val, 4); // single[5] = 34
    val = 33;
    std::memcpy(img.data() + 32ULL * BLK + 0 * 4, &val, 4); // double L1[0] = 33
    val = 35;
    std::memcpy(img.data() + 33ULL * BLK + 3 * 4, &val, 4); // double L2[3] = 35
    val = 37;
    std::memcpy(img.data() + 36ULL * BLK + 0 * 4, &val, 4); // triple L1[0] = 37
    val = 38;
    std::memcpy(img.data() + 37ULL * BLK + 0 * 4, &val, 4); // triple L2[0] = 38
    val = 39;
    std::memcpy(img.data() + 38ULL * BLK + 2 * 4, &val, 4); // triple L3[2] = 39

    // Fill data blocks with distinct patterns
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

    // Root dir block 20: '.', '..', 'indirect.bin' (file_type=0!), 'link.sym' (file_type=0!)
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
        // Write stale secret bytes into physical block 600
        std::vector<uint8_t> stale(4096, 0xDE);
        f.seekp(600ULL * 4096, std::ios::beg);
        f.write(reinterpret_cast<const char*>(stale.data()), 4096);

        // Write inode 12 with an unwritten extent (ee_len = 32768 + 1 = 32769) pointing to block 600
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
        bh->eh_entries = 100; // > 4 inline max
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
            ch->eh_depth = 1; // Same depth as parent -> infinite cycle if unchecked!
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
        badSb.s_log_block_size = 31; // shift UB if unguarded!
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
        de->name_len = 250; // 8 + 250 > 12!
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
