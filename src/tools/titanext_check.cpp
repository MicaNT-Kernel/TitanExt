#include "titanext/ext4_engine.hpp"
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

void PrintTreeRecursive(titanext::Ext4Engine& engine, uint32_t dirIno, const std::string& indent, int depth) {
    if (depth > 32) return;
    std::vector<titanext::DirEntryInfo> entries;
    if (!engine.ReadDirectory(dirIno, entries)) return;
    for (const auto& e : entries) {
        std::cout << indent << "[" << (e.fileType == titanext::EXT4_FT_DIR ? "DIR " : "FILE") << "] "
                  << std::setw(6) << e.inodeNumber << "  "
                  << std::setw(10) << e.size << " bytes  "
                  << e.name << "\n";
        if (e.fileType == titanext::EXT4_FT_DIR && e.name != "." && e.name != ".." && e.name != "lost+found") {
            PrintTreeRecursive(engine, e.inodeNumber, indent + "  ", depth + 1);
        }
    }
}

bool VerifyAgainstHostDir(titanext::Ext4Engine& engine, const fs::path& hostRoot,
                          uint64_t& outFilesVerified, uint64_t& outDirsVerified, uint64_t& outBytesVerified) {
    outFilesVerified = 0;
    outDirsVerified = 0;
    outBytesVerified = 0;

    if (!fs::exists(hostRoot) || !fs::is_directory(hostRoot)) {
        std::cerr << "[-] Verify error: host directory does not exist: " << hostRoot.string() << "\n";
        return false;
    }

    for (const auto& entry : fs::recursive_directory_iterator(hostRoot)) {
        const fs::path rel = fs::relative(entry.path(), hostRoot);
        const std::string volPath = "/" + rel.generic_string();

        if (entry.is_directory()) {
            titanext::Ext4Inode ino{};
            if (!engine.stat(volPath, ino) || !ino.IsDirectory()) {
                std::cerr << "[-] Verify mismatch: missing directory on volume: " << volPath << "\n";
                return false;
            }
            outDirsVerified++;
        } else if (entry.is_regular_file()) {
            std::ifstream f(entry.path(), std::ios::binary | std::ios::ate);
            if (!f) {
                std::cerr << "[-] Verify error: cannot open host file: " << entry.path().string() << "\n";
                return false;
            }
            const auto sz = static_cast<size_t>(f.tellg());
            f.seekg(0, std::ios::beg);
            std::vector<uint8_t> expected(sz);
            if (sz > 0 && !f.read(reinterpret_cast<char*>(expected.data()), static_cast<std::streamsize>(sz))) {
                std::cerr << "[-] Verify error: failed reading host file: " << entry.path().string() << "\n";
                return false;
            }

            std::vector<uint8_t> actual;
            if (!engine.readFile(volPath, actual)) {
                std::cerr << "[-] Verify mismatch: failed reading volume file: " << volPath << "\n";
                return false;
            }
            if (actual != expected) {
                std::cerr << "[-] Verify mismatch: byte-for-byte difference in " << volPath
                          << " (host=" << expected.size() << "B, vol=" << actual.size() << "B)\n";
                return false;
            }
            outFilesVerified++;
            outBytesVerified += expected.size();
        }
    }
    return true;
}

} // namespace

int main(int argc, char* argv[]) {
    if (argc < 2) {
        std::cout << "TitanExt Inspection & Consistency Scrubber Tool v1.0.0\n";
        std::cout << "Usage: titanext_check <device_or_image_path> [--repair] [--tree] [--verify-dir <host_dir>] [--cat <vol_path>]\n";
        return 1;
    }

    std::string path = argv[1];
    bool doRepair = false;
    bool showTree = false;
    std::string verifyDir;
    std::string catPath;

    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--repair" || arg == "/f") {
            doRepair = true;
        } else if (arg == "--tree") {
            showTree = true;
        } else if (arg == "--verify-dir" && i + 1 < argc) {
            verifyDir = argv[++i];
        } else if (arg == "--cat" && i + 1 < argc) {
            catPath = argv[++i];
        }
    }

    titanext::Ext4Engine engine;
    if (!engine.Open(path, !doRepair)) {
        std::cerr << "[-] Error: Failed to open ext4 volume: " << path << "\n";
        return 1;
    }

    if (!catPath.empty()) {
        std::vector<uint8_t> data;
        if (!engine.readFile(catPath, data)) {
            std::cerr << "[-] Error: Failed to read file from ext4 volume: " << catPath << "\n";
            return 1;
        }
        if (!data.empty()) {
            std::cout.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
        }
        return 0;
    }

    const auto& sb = engine.SuperBlock();
    std::cout << "=================================================\n";
    std::cout << "           TitanExt Volume Inspection            \n";
    std::cout << "=================================================\n";
    std::cout << "Volume Path:        " << path << "\n";
    std::cout << "Volume Label:       " << engine.VolumeLabel() << "\n";
    std::cout << "Filesystem Magic:   0x" << std::hex << sb.s_magic << std::dec << "\n";
    std::cout << "Block Size:         " << engine.BlockSize() << " bytes\n";
    std::cout << "Total Blocks:       " << engine.TotalBlocks() << "\n";
    std::cout << "Free Blocks:        " << engine.FreeBlocks() << "\n";
    std::cout << "Total Inodes:       " << sb.s_inodes_count << "\n";
    std::cout << "Free Inodes:        " << engine.FreeInodes() << "\n";
    std::cout << "Block Groups:       " << engine.BlockGroupCount() << "\n";
    std::cout << "Inode Size:         " << engine.InodeSize() << " bytes\n";
    std::cout << "Metadata CRC32C:    " << (engine.HasMetadataCsum() ? "ENABLED" : "DISABLED") << "\n";
    std::cout << "JBD2 Journal:       " << (engine.HasJournal() ? "ENABLED (Inode 8)" : "DISABLED") << "\n";
    if (engine.UsedBackupSuperblock()) {
        std::cout << "[!] Notice:         Mounted via Backup Superblock at byte offset "
                  << engine.BackupSuperblockOffset() << "\n";
    }
    std::cout << "Feature Incompat:   0x" << std::hex << sb.s_feature_incompat << std::dec;
    if (sb.s_feature_incompat & titanext::EXT4_FEATURE_INCOMPAT_EXTENTS) std::cout << " (EXTENTS)";
    if (sb.s_feature_incompat & titanext::EXT4_FEATURE_INCOMPAT_64BIT) std::cout << " (64BIT)";
    std::cout << "\n";

    std::cout << "\n--- Performing Integrity & Bit-Rot Scrub ---\n";
    titanext::ScrubReport report{};
    if (engine.check(report, doRepair)) {
        std::cout << "Blocks Scanned:     " << report.scannedBlocks << "\n";
        std::cout << "Inodes Scanned:     " << report.scannedInodes << "\n";
        std::cout << "Errors Detected:    " << report.errorsDetected << "\n";
        if (doRepair) {
            std::cout << "Errors Repaired:    " << report.errorsRepaired << "\n";
        }
        for (const auto& f : report.findings) {
            std::cout << "  [!] " << f << "\n";
        }
        if (report.isClean) {
            std::cout << "[+] STATUS: VOLUME IS HEALTHY AND CONSISTENT\n";
        } else {
            std::cout << "[-] STATUS: INTEGRITY ANOMALIES DETECTED\n";
        }
    }

    if (showTree) {
        std::cout << "\n--- Directory Tree (Inode 2) ---\n";
        PrintTreeRecursive(engine, titanext::EXT4_ROOT_INO, "  ", 0);
    }

    bool verifyOk = true;
    if (!verifyDir.empty()) {
        std::cout << "\n--- Verifying Byte-for-Byte Against Staging Directory ---\n";
        uint64_t filesOk = 0, dirsOk = 0, bytesOk = 0;
        verifyOk = VerifyAgainstHostDir(engine, verifyDir, filesOk, dirsOk, bytesOk);
        if (verifyOk) {
            std::cout << "[+] VERIFY PASSED: " << dirsOk << " dirs, " << filesOk
                      << " files, " << bytesOk << " bytes matched bit-for-bit!\n";
        }
    }

    return (report.isClean && verifyOk) ? 0 : 1;
}
