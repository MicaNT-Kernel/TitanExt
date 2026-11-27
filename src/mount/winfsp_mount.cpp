#include "titanext/ext4_engine.hpp"

#ifdef _WIN32
#include "titanext/winfsp_bridge.hpp"
#include <csignal>
#include <atomic>
#include <iostream>
#include <thread>
#include <chrono>

using namespace titanext;

namespace {
std::atomic<bool> g_StopRequested{false};

void SigHandler(int) {
    // Async-signal-safe: only set atomic flag; main thread performs unmount()
    g_StopRequested.store(true, std::memory_order_relaxed);
}

BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) {
    switch (ctrlType) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            g_StopRequested.store(true, std::memory_order_release);
            return TRUE;
        default:
            return FALSE;
    }
}

void PrintUsage() {
    std::cout << "========================================================================\n";
    std::cout << "    TitanExt Filesystem Mount Driver (WinFsp Userland Bridge)           \n";
    std::cout << "========================================================================\n\n";
    std::cout << "Usage: titanext_mount <device_or_image_path> <drive_letter:> [options]\n\n";
    std::cout << "Options:\n";
    std::cout << "  --label <name>         Set volume label (default: Linux Volume or disk label)\n";
    std::cout << "  --readonly             Mount volume in read-only mode\n";
    std::cout << "  --help                 Display this help message\n\n";
    std::cout << "Examples:\n";
    std::cout << "  titanext_mount linux_disk.img E:\n";
    std::cout << "  titanext_mount \\\\.\\PhysicalDrive1 L: --label RaspberryPi\n\n";
}
} // namespace

int main(int argc, char* argv[]) {
    if (argc < 2) {
        PrintUsage();
        return 0;
    }

    std::string firstArg = argv[1];
    if (firstArg == "--help" || firstArg == "-h" || firstArg == "/?" || argc < 3) {
        PrintUsage();
        return 0;
    }

    std::string devicePath = argv[1];
    std::string driveLetter = argv[2];
    std::wstring volumeLabel;
    bool labelSpecified = false;
    bool readOnly = true; // WinFsp mount bridge is read-only safe by default

    for (int i = 3; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--readonly") {
            readOnly = true;
        } else if (arg == "--label" && i + 1 < argc) {
            volumeLabel = Utf8ToWide(argv[++i]);
            labelSpecified = true;
        }
    }

    if (driveLetter.size() == 1) {
        driveLetter += ":";
    } else if (driveLetter.size() > 2 && driveLetter[1] == ':') {
        driveLetter = driveLetter.substr(0, 2);
    }

    auto& fsp = WinFspApi::Get();
    if (!fsp.isAvailable()) {
        std::cerr << "[-] Error: WinFsp dynamic library (winfsp-x64.dll) was not found.\n";
        std::cerr << "Please install WinFsp on this system.\n";
        return 1;
    }

    auto engine = std::make_shared<Ext4Engine>();
    if (!engine->Open(devicePath, readOnly)) {
        std::cerr << "[-] Error: Failed to open Ext4 volume at " << devicePath << "\n";
        return 1;
    }

    if (!labelSpecified) {
        std::string diskLabel = engine->VolumeLabel();
        if (!diskLabel.empty()) {
            volumeLabel = Utf8ToWide(diskLabel);
        } else {
            volumeLabel = L"Linux Volume";
        }
    }

    SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);
    std::signal(SIGINT, SigHandler);
    std::signal(SIGTERM, SigHandler);

    WinFspMountSession session;
    if (!session.mount(engine, driveLetter, volumeLabel, readOnly)) {
        std::cerr << "[-] Error: Failed to mount Ext4 volume to " << driveLetter << "\n";
        return 1;
    }

    std::cout << "[+] Press Ctrl+C to unmount and exit.\n";
    while (!g_StopRequested.load(std::memory_order_acquire) && session.IsMounted()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }

    std::cout << "\n[TitanExt Mount] Stop signal received. Unmounting volume cleanly...\n";
    session.unmount();
    engine->Close();
    return 0;
}
#else
int main() {
    std::cout << "TitanExt WinFsp mount bridge is only supported on Windows NT.\n";
    return 0;
}
#endif
