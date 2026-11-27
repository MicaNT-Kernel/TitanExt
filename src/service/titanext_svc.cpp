#include "titanext/ext4_engine.hpp"

#include <iostream>
#include <sstream>
#include <string>
#include <vector>
#include <map>
#include <memory>
#include <thread>
#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <mutex>
#include <condition_variable>
#include <filesystem>

#ifdef _WIN32
#include "titanext/winfsp_bridge.hpp"
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winsvc.h>
#include <sddl.h>
#endif

namespace titanext {

constexpr const wchar_t* TITANEXT_PIPE_NAME = L"\\\\.\\pipe\\titanext_ipc";
constexpr uint64_t TITANEXT_IPC_MAGIC       = 0x4558543449504331ULL; // "EXT4IPC1"
constexpr uint32_t MAX_IPC_PAYLOAD_LEN      = 1048576U; // 1 MiB cap

inline std::string JsonEscape(const std::string& input) {
    std::string out;
    out.reserve(input.size() + 8);
    for (unsigned char c : input) {
        switch (c) {
            case '\\': out += "\\\\"; break;
            case '"':  out += "\\\""; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    out += buf;
                } else {
                    out.push_back(static_cast<char>(c));
                }
                break;
        }
    }
    return out;
}

struct MountedVolumeEntry {
    std::string devicePath;
    std::string driveLetter;
    std::string volumeLabel;
    std::shared_ptr<Ext4Engine> engine;
#ifdef _WIN32
    std::shared_ptr<WinFspMountSession> session;
#endif
};

class TitanExtDaemon {
public:
    static TitanExtDaemon& Get() {
        static TitanExtDaemon instance;
        return instance;
    }

    bool Start() {
        if (running_.exchange(true)) return true;

        std::cout << "========================================================================\n";
        std::cout << "        TitanExt Windows NT Subsystem Service Daemon                    \n";
        std::cout << "========================================================================\n";
        std::cout << "[TitanExt Daemon] Initializing Ext4 filesystem subsystem...\n";

#ifdef _WIN32
        stopEvent_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!stopEvent_) {
            running_ = false;
            return false;
        }

        auto& fsp = WinFspApi::Get();
        if (fsp.isAvailable()) {
            std::cout << "[TitanExt Daemon] WinFsp dynamic engine loaded successfully.\n";
        } else {
            std::cerr << "[TitanExt Daemon] Warning: WinFsp dynamic library not found. Userland drive letter mounting will be disabled.\n";
        }
#endif

        ipcThread_ = std::thread(&TitanExtDaemon::IpcLoop, this);
        scrubThread_ = std::thread(&TitanExtDaemon::ScrubLoop, this);

        std::cout << "[TitanExt Daemon] Service successfully started. Listening on Named Pipe: \\\\.\\pipe\\titanext_ipc\n";
        return true;
    }

    void Stop() {
        if (!running_.exchange(false)) return;

        std::cout << "[TitanExt Daemon] Stopping service daemon and unmounting volumes...\n";

#ifdef _WIN32
        if (stopEvent_) {
            SetEvent(stopEvent_);
        }
#endif
        stopCv_.notify_all();

        if (ipcThread_.joinable()) ipcThread_.join();
        if (scrubThread_.joinable()) scrubThread_.join();

        {
            std::lock_guard<std::mutex> lock(mountMutex_);
            for (auto& [drive, vol] : mountedVolumes_) {
#ifdef _WIN32
                if (vol.session) vol.session->unmount();
#endif
                if (vol.engine) vol.engine->Close();
            }
            mountedVolumes_.clear();
        }

#ifdef _WIN32
        if (stopEvent_) {
            CloseHandle(stopEvent_);
            stopEvent_ = nullptr;
        }
#endif

        std::cout << "[TitanExt Daemon] Service stopped cleanly.\n";
    }

    bool MountVolume(const std::string& devPath, const std::string& driveLetter, const std::string& label, std::string& err) {
        if (devPath.empty() || driveLetter.empty()) {
            err = "Invalid arguments: device path and drive letter are required.";
            return false;
        }

        std::lock_guard<std::mutex> lock(mountMutex_);
        if (mountedVolumes_.find(driveLetter) != mountedVolumes_.end()) {
            err = "Drive letter already mounted.";
            return false;
        }

        auto engine = std::make_shared<Ext4Engine>();
        if (!engine->Open(devPath, true)) {
            err = "Failed to open Ext4 volume at " + devPath;
            return false;
        }

        MountedVolumeEntry ent;
        ent.devicePath = devPath;
        ent.driveLetter = driveLetter;
        ent.volumeLabel = label.empty() ? engine->VolumeLabel() : label;
        ent.engine = engine;

#ifdef _WIN32
        ent.session = std::make_shared<WinFspMountSession>();
        std::wstring wLabel = Utf8ToWide(ent.volumeLabel);
        if (!ent.session->mount(engine, driveLetter, wLabel, true)) {
            engine->Close();
            err = "WinFsp mount failed for drive " + driveLetter;
            return false;
        }
#endif
        mountedVolumes_[driveLetter] = std::move(ent);
        return true;
    }

    bool UnmountVolume(const std::string& driveLetter, std::string& err) {
        std::lock_guard<std::mutex> lock(mountMutex_);
        auto it = mountedVolumes_.find(driveLetter);
        if (it == mountedVolumes_.end()) {
            err = "Drive not found in active mounts.";
            return false;
        }

#ifdef _WIN32
        if (it->second.session) {
            it->second.session->unmount();
        }
#endif
        if (it->second.engine) {
            it->second.engine->Close();
        }
        mountedVolumes_.erase(it);
        return true;
    }

    std::string ListMountsJson() {
        std::lock_guard<std::mutex> lock(mountMutex_);
        std::stringstream ss;
        ss << "{\"mounts\":[";
        bool first = true;
        for (const auto& [drive, vol] : mountedVolumes_) {
            if (!first) ss << ",";
            ss << "{\"drive\":\"" << JsonEscape(drive) << "\","
               << "\"device\":\"" << JsonEscape(vol.devicePath) << "\","
               << "\"label\":\"" << JsonEscape(vol.volumeLabel) << "\","
               << "\"totalBytes\":" << (vol.engine ? vol.engine->TotalBytes() : 0) << "}";
            first = false;
        }
        ss << "]}";
        return ss.str();
    }

    uint32_t MountCount() const {
        std::lock_guard<std::mutex> lock(mountMutex_);
        return static_cast<uint32_t>(mountedVolumes_.size());
    }

private:
    TitanExtDaemon() = default;
    ~TitanExtDaemon() { Stop(); }

#ifdef _WIN32
    static bool ReadPipeExact(HANDLE hPipe, HANDLE stopEvent, void* buf, size_t len) {
        auto* dst = static_cast<uint8_t*>(buf);
        size_t total = 0;
        HANDLE ioEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ioEvt) return false;

        bool ok = true;
        while (total < len) {
            ResetEvent(ioEvt);
            OVERLAPPED ov{};
            ov.hEvent = ioEvt;
            DWORD chunk = 0;
            DWORD toRead = static_cast<DWORD>(len - total);
            if (!ReadFile(hPipe, dst + total, toRead, &chunk, &ov)) {
                DWORD err = GetLastError();
                if (err == ERROR_IO_PENDING) {
                    HANDLE handles[2] = { stopEvent, ioEvt };
                    DWORD w = WaitForMultipleObjects(2, handles, FALSE, 5000);
                    if (w != WAIT_OBJECT_0 + 1 || !GetOverlappedResult(hPipe, &ov, &chunk, FALSE) || chunk == 0) {
                        CancelIoEx(hPipe, &ov);
                        DWORD dummy = 0;
                        GetOverlappedResult(hPipe, &ov, &dummy, TRUE);
                        ok = false;
                        break;
                    }
                } else {
                    ok = false;
                    break;
                }
            } else if (chunk == 0) {
                ok = false;
                break;
            }
            total += chunk;
        }
        CloseHandle(ioEvt);
        return ok;
    }

    static bool WritePipeExact(HANDLE hPipe, HANDLE stopEvent, const void* buf, size_t len) {
        const auto* src = static_cast<const uint8_t*>(buf);
        size_t total = 0;
        HANDLE ioEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!ioEvt) return false;

        bool ok = true;
        while (total < len) {
            ResetEvent(ioEvt);
            OVERLAPPED ov{};
            ov.hEvent = ioEvt;
            DWORD chunk = 0;
            DWORD toWrite = static_cast<DWORD>(len - total);
            if (!WriteFile(hPipe, src + total, toWrite, &chunk, &ov)) {
                DWORD err = GetLastError();
                if (err == ERROR_IO_PENDING) {
                    HANDLE handles[2] = { stopEvent, ioEvt };
                    DWORD w = WaitForMultipleObjects(2, handles, FALSE, 5000);
                    if (w != WAIT_OBJECT_0 + 1 || !GetOverlappedResult(hPipe, &ov, &chunk, FALSE) || chunk == 0) {
                        CancelIoEx(hPipe, &ov);
                        DWORD dummy = 0;
                        GetOverlappedResult(hPipe, &ov, &dummy, TRUE);
                        ok = false;
                        break;
                    }
                } else {
                    ok = false;
                    break;
                }
            } else if (chunk == 0) {
                ok = false;
                break;
            }
            total += chunk;
        }
        CloseHandle(ioEvt);
        return ok;
    }
#endif

    void IpcLoop() {
#ifdef _WIN32
        PSECURITY_DESCRIPTOR pSD = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:P(A;;GA;;;SY)(A;;GA;;;BA)",
                SDDL_REVISION_1,
                &pSD,
                nullptr)) {
            std::cerr << "[TitanExt Daemon] Failed to build pipe DACL: " << GetLastError() << "\n";
            return;
        }
        struct SdGuard {
            PSECURITY_DESCRIPTOR sd;
            ~SdGuard() { if (sd) LocalFree(sd); }
        } sdGuard{pSD};

        SECURITY_ATTRIBUTES sa{};
        sa.nLength = sizeof(sa);
        sa.lpSecurityDescriptor = pSD;
        sa.bInheritHandle = FALSE;

        HANDLE connectEvt = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!connectEvt) return;

        while (running_.load()) {
            HANDLE hPipe = CreateNamedPipeW(
                TITANEXT_PIPE_NAME,
                PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                PIPE_UNLIMITED_INSTANCES,
                65536, 65536,
                1000,
                &sa
            );

            if (hPipe == INVALID_HANDLE_VALUE) {
                if (WaitForSingleObject(stopEvent_, 200) == WAIT_OBJECT_0) break;
                continue;
            }

            ResetEvent(connectEvt);
            OVERLAPPED ov{};
            ov.hEvent = connectEvt;
            BOOL connected = ConnectNamedPipe(hPipe, &ov);
            bool clientReady = false;

            if (connected) {
                clientReady = true;
            } else {
                DWORD err = GetLastError();
                if (err == ERROR_PIPE_CONNECTED) {
                    clientReady = true;
                } else if (err == ERROR_IO_PENDING) {
                    HANDLE waitHandles[2] = { stopEvent_, connectEvt };
                    DWORD w = WaitForMultipleObjects(2, waitHandles, FALSE, INFINITE);
                    if (w == WAIT_OBJECT_0 + 1) {
                        DWORD dummy = 0;
                        if (GetOverlappedResult(hPipe, &ov, &dummy, FALSE)) {
                            clientReady = true;
                        }
                    } else {
                        CancelIoEx(hPipe, &ov);
                        DWORD dummy = 0;
                        GetOverlappedResult(hPipe, &ov, &dummy, TRUE);
                    }
                }
            }

            if (clientReady && running_.load()) {
#pragma pack(push, 1)
                struct ReqHeader {
                    uint64_t magic;
                    uint32_t cmd;
                    uint32_t payloadLen;
                };
                struct RespHdr {
                    uint64_t magic;
                    uint32_t status;
                    uint32_t payloadLen;
                };
#pragma pack(pop)

                ReqHeader reqHdr{};
                if (ReadPipeExact(hPipe, stopEvent_, &reqHdr, sizeof(reqHdr)) &&
                    reqHdr.magic == TITANEXT_IPC_MAGIC) {
                    std::string respPayload;
                    uint32_t status = 0;

                    if (reqHdr.payloadLen > MAX_IPC_PAYLOAD_LEN) {
                        status = 413;
                        respPayload = "{\"error\":\"Payload exceeds 1 MiB limit\"}";
                    } else {
                        std::string reqPayload;
                        bool payloadOk = true;
                        if (reqHdr.payloadLen > 0) {
                            reqPayload.resize(reqHdr.payloadLen);
                            payloadOk = ReadPipeExact(hPipe, stopEvent_, reqPayload.data(), reqHdr.payloadLen);
                        }

                        if (!payloadOk) {
                            status = 400;
                            respPayload = "{\"error\":\"Truncated IPC payload\"}";
                        } else if (reqHdr.cmd == 6 /* IpcCmdServiceStatus */) {
                            respPayload = "{\"service\":\"TitanExt\",\"status\":\"running\",\"mountCount\":" +
                                          std::to_string(MountCount()) + "}";
                        } else if (reqHdr.cmd == 7 /* IpcCmdListMounts */) {
                            respPayload = ListMountsJson();
                        } else if (reqHdr.cmd == 2 /* IpcCmdVolumeMount */) {
                            std::stringstream ss(reqPayload);
                            std::string dev, drv, lbl;
                            ss >> dev >> drv >> lbl;
                            std::string err;
                            if (MountVolume(dev, drv, lbl, err)) {
                                respPayload = "{\"status\":\"mounted\",\"drive\":\"" + JsonEscape(drv) + "\"}";
                            } else {
                                status = 1;
                                respPayload = "{\"error\":\"" + JsonEscape(err) + "\"}";
                            }
                        } else if (reqHdr.cmd == 3 /* IpcCmdVolumeUnmount */) {
                            std::string drv = reqPayload;
                            while (!drv.empty() && (drv.back() == ' ' || drv.back() == '\r' || drv.back() == '\n')) drv.pop_back();
                            std::string err;
                            if (UnmountVolume(drv, err)) {
                                respPayload = "{\"status\":\"unmounted\"}";
                            } else {
                                status = 1;
                                respPayload = "{\"error\":\"" + JsonEscape(err) + "\"}";
                            }
                        } else {
                            respPayload = "{\"status\":\"ok\"}";
                        }
                    }

                    RespHdr respHdr{TITANEXT_IPC_MAGIC, status, static_cast<uint32_t>(respPayload.size())};
                    WritePipeExact(hPipe, stopEvent_, &respHdr, sizeof(respHdr));
                    if (!respPayload.empty()) {
                        WritePipeExact(hPipe, stopEvent_, respPayload.data(), respPayload.size());
                    }
                    FlushFileBuffers(hPipe);
                }
            }

            DisconnectNamedPipe(hPipe);
            CloseHandle(hPipe);
        }

        CloseHandle(connectEvt);
#endif
    }

    void ScrubLoop() {
        std::unique_lock<std::mutex> cvLock(stopCvMutex_);
        while (running_.load()) {
            // Wake immediately on Stop(), otherwise scrub every 24 hours
            if (stopCv_.wait_for(cvLock, std::chrono::hours(24), [this]() { return !running_.load(); })) {
                break;
            }

            std::lock_guard<std::mutex> lock(mountMutex_);
            for (auto& [drv, vol] : mountedVolumes_) {
                if (vol.engine) {
                    ScrubReport report{};
                    vol.engine->CheckAndScrub(report);
                    std::cout << "[TitanExt Scrubber] Autonomous check for " << drv
                              << " completed. Errors detected: " << report.errorsDetected << "\n";
                }
            }
        }
    }

    std::atomic<bool> running_{false};
    mutable std::mutex mountMutex_;
    std::mutex stopCvMutex_;
    std::condition_variable stopCv_;
    std::map<std::string, MountedVolumeEntry> mountedVolumes_;
    std::thread ipcThread_;
    std::thread scrubThread_;
#ifdef _WIN32
    HANDLE stopEvent_{nullptr};
#endif
};

} // namespace titanext

namespace {
std::atomic<bool> g_ConsoleStop{false};

void ConsoleSigHandler(int) {
    g_ConsoleStop.store(true, std::memory_order_relaxed);
}

#ifdef _WIN32
BOOL WINAPI ConsoleCtrlHandler(DWORD ctrlType) {
    if (ctrlType == CTRL_C_EVENT || ctrlType == CTRL_BREAK_EVENT ||
        ctrlType == CTRL_CLOSE_EVENT || ctrlType == CTRL_SHUTDOWN_EVENT) {
        g_ConsoleStop.store(true, std::memory_order_release);
        return TRUE;
    }
    return FALSE;
}
#endif

void PrintUsage() {
    std::cout << "TitanExt Linux Filesystem Service Daemon v1.0.0\n";
    std::cout << "Usage: titanext_svc [install | uninstall | run | --help]\n";
}
} // namespace

#ifdef _WIN32
SERVICE_STATUS        g_ServiceStatus{};
SERVICE_STATUS_HANDLE g_StatusHandle{nullptr};

VOID WINAPI ServiceCtrlHandler(DWORD request) {
    switch (request) {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            g_ServiceStatus.dwCurrentState = SERVICE_STOP_PENDING;
            SetServiceStatus(g_StatusHandle, &g_ServiceStatus);
            titanext::TitanExtDaemon::Get().Stop();
            g_ServiceStatus.dwCurrentState = SERVICE_STOPPED;
            SetServiceStatus(g_StatusHandle, &g_ServiceStatus);
            break;
        default:
            break;
    }
}

VOID WINAPI ServiceMain(DWORD, LPWSTR*) {
    g_StatusHandle = RegisterServiceCtrlHandlerW(L"TitanExt", ServiceCtrlHandler);
    if (!g_StatusHandle) return;

    g_ServiceStatus.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_ServiceStatus.dwCurrentState = SERVICE_START_PENDING;
    SetServiceStatus(g_StatusHandle, &g_ServiceStatus);

    titanext::TitanExtDaemon::Get().Start();

    g_ServiceStatus.dwCurrentState = SERVICE_RUNNING;
    g_ServiceStatus.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN;
    SetServiceStatus(g_StatusHandle, &g_ServiceStatus);

    while (g_ServiceStatus.dwCurrentState == SERVICE_RUNNING) {
        Sleep(500);
    }
}
#endif

int main(int argc, char* argv[]) {
    if (argc > 1) {
        std::string cmd = argv[1];
        if (cmd == "--help" || cmd == "-h" || cmd == "/?" || cmd == "help") {
            PrintUsage();
            return 0;
        }
#ifdef _WIN32
        if (cmd == "install" || cmd == "--install") {
            wchar_t szPath[MAX_PATH];
            GetModuleFileNameW(nullptr, szPath, MAX_PATH);
            SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
            if (!scm) {
                std::cerr << "[-] Failed to open SCM. Run as Administrator.\n";
                return 1;
            }
            SC_HANDLE svc = CreateServiceW(
                scm, L"TitanExt", L"TitanExt Linux Filesystem Service",
                SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
                SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
                szPath, nullptr, nullptr, nullptr, nullptr, nullptr
            );
            if (svc) {
                std::cout << "[+] TitanExt Service registered successfully.\n";
                CloseServiceHandle(svc);
            } else {
                std::cerr << "[-] Failed to create service: " << GetLastError() << "\n";
            }
            CloseServiceHandle(scm);
            return 0;
        } else if (cmd == "uninstall" || cmd == "--uninstall") {
            SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
            if (!scm) return 1;
            SC_HANDLE svc = OpenServiceW(scm, L"TitanExt", DELETE);
            if (svc) {
                DeleteService(svc);
                CloseServiceHandle(svc);
                std::cout << "[+] TitanExt Service uninstalled.\n";
            }
            CloseServiceHandle(scm);
            return 0;
        }
#endif
        if (cmd == "run" || cmd == "--run") {
#ifdef _WIN32
            SetConsoleCtrlHandler(ConsoleCtrlHandler, TRUE);
#endif
            std::signal(SIGINT, ConsoleSigHandler);
            std::signal(SIGTERM, ConsoleSigHandler);
            titanext::TitanExtDaemon::Get().Start();
            std::cout << "[+] Press Ctrl+C to terminate debug daemon...\n";
            while (!g_ConsoleStop.load(std::memory_order_acquire)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(200));
            }
            titanext::TitanExtDaemon::Get().Stop();
            return 0;
        }
    }

#ifdef _WIN32
    SERVICE_TABLE_ENTRYW ServiceTable[] = {
        {const_cast<LPWSTR>(L"TitanExt"), ServiceMain},
        {nullptr, nullptr}
    };
    if (!StartServiceCtrlDispatcherW(ServiceTable)) {
        PrintUsage();
    }
#else
    std::signal(SIGINT, ConsoleSigHandler);
    std::signal(SIGTERM, ConsoleSigHandler);
    std::cout << "Starting TitanExt daemon in console mode...\n";
    titanext::TitanExtDaemon::Get().Start();
    while (!g_ConsoleStop.load(std::memory_order_acquire)) {
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }
    titanext::TitanExtDaemon::Get().Stop();
#endif
    return 0;
}
