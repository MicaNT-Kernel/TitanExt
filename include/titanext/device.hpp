#pragma once

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace titanext {

// ============================================================================
// Block Device Abstraction (IBlockDevice)
// ============================================================================

class IBlockDevice {
public:
    virtual ~IBlockDevice() = default;

    [[nodiscard]] virtual uint32_t getBlockSize() const noexcept = 0;
    [[nodiscard]] virtual uint64_t getTotalBlocks() const noexcept = 0;
    [[nodiscard]] virtual uint64_t getTotalBytes() const noexcept = 0;
    [[nodiscard]] virtual bool isOnline() const noexcept = 0;
    virtual void setOnline(bool online) noexcept = 0;
    [[nodiscard]] virtual bool isReadOnly() const noexcept = 0;
    [[nodiscard]] virtual const std::string& getDeviceName() const noexcept = 0;

    virtual bool readBytes(uint64_t offset, size_t size, void* outBuf) = 0;
    virtual bool writeBytes(uint64_t offset, size_t size, const void* inBuf) = 0;

    virtual bool readBlock(uint64_t lba, std::span<uint8_t> dst) {
        const uint32_t blkSz = getBlockSize();
        if (blkSz == 0 || dst.size() < blkSz || lba >= getTotalBlocks()) {
            return false;
        }
        return readBytes(lba * static_cast<uint64_t>(blkSz), blkSz, dst.data());
    }

    virtual bool writeBlock(uint64_t lba, std::span<const uint8_t> src) {
        const uint32_t blkSz = getBlockSize();
        if (blkSz == 0 || src.size() < blkSz || lba >= getTotalBlocks()) {
            return false;
        }
        return writeBytes(lba * static_cast<uint64_t>(blkSz), blkSz, src.data());
    }

    virtual bool flush() = 0;
};

// ============================================================================
// In-Memory Block Device (Thread-Safe RAM Disk for Unit Tests & Simulation)
// ============================================================================

class MemoryBlockDevice : public IBlockDevice {
public:
    MemoryBlockDevice(std::string name, uint64_t totalBlocks, uint32_t blockSize = 4096, bool readOnly = false)
        : name_(std::move(name)),
          blockSize_(blockSize ? blockSize : 4096U),
          readOnly_(readOnly) {
        if (totalBlocks <= (std::numeric_limits<size_t>::max)() / static_cast<size_t>(blockSize_)) {
            totalBlocks_ = totalBlocks;
            totalBytes_ = totalBlocks_ * static_cast<uint64_t>(blockSize_);
            storage_.resize(static_cast<size_t>(totalBytes_), 0);
            isOnline_ = (totalBytes_ > 0);
        }
    }

    static std::shared_ptr<MemoryBlockDevice> CreateWithSize(
        uint64_t sizeBytes,
        uint32_t blockSize = 4096,
        std::string name = "RamDisk") {
        const uint32_t blk = blockSize ? blockSize : 4096U;
        const uint64_t blocks = sizeBytes / blk;
        return std::make_shared<MemoryBlockDevice>(std::move(name), blocks, blk, false);
    }

    [[nodiscard]] uint32_t getBlockSize() const noexcept override { return blockSize_; }
    [[nodiscard]] uint64_t getTotalBlocks() const noexcept override { return totalBlocks_; }
    [[nodiscard]] uint64_t getTotalBytes() const noexcept override { return totalBytes_; }
    [[nodiscard]] bool isOnline() const noexcept override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return isOnline_;
    }
    void setOnline(bool online) noexcept override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        isOnline_ = online;
    }
    [[nodiscard]] bool isReadOnly() const noexcept override { return readOnly_; }
    void setReadOnly(bool ro) noexcept {
        std::lock_guard<std::mutex> lock(ioMutex_);
        readOnly_ = ro;
    }
    [[nodiscard]] const std::string& getDeviceName() const noexcept override { return name_; }

    bool readBytes(uint64_t offset, size_t size, void* outBuf) override {
        if (size == 0) return true;
        if (!outBuf) return false;
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOnline_) return false;
        if (offset > totalBytes_ || size > totalBytes_ - offset) return false;
        std::memcpy(outBuf, storage_.data() + static_cast<size_t>(offset), size);
        return true;
    }

    bool writeBytes(uint64_t offset, size_t size, const void* inBuf) override {
        if (size == 0) return true;
        if (!inBuf) return false;
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOnline_ || readOnly_) return false;
        if (offset > totalBytes_ || size > totalBytes_ - offset) return false;
        std::memcpy(storage_.data() + static_cast<size_t>(offset), inBuf, size);
        return true;
    }

    bool flush() override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return isOnline_;
    }

    bool flipBit(uint64_t byteOffset, uint8_t bitMask = 0x01U) noexcept {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (byteOffset >= storage_.size()) return false;
        storage_[static_cast<size_t>(byteOffset)] ^= bitMask;
        return true;
    }

    std::vector<uint8_t>& getRawStorage() noexcept { return storage_; }
    const std::vector<uint8_t>& getRawStorage() const noexcept { return storage_; }

private:
    mutable std::mutex ioMutex_;
    std::string name_;
    uint32_t blockSize_{4096};
    uint64_t totalBlocks_{0};
    uint64_t totalBytes_{0};
    bool readOnly_{false};
    bool isOnline_{false};
    std::vector<uint8_t> storage_;
};

// ============================================================================
// File & Raw Disk Block Device (Win32 OVERLAPPED + POSIX pread/pwrite)
// ============================================================================

class FileBlockDevice : public IBlockDevice {
public:
    FileBlockDevice(std::string filePath,
                    bool readOnly = false,
                    uint64_t createSizeBytes = 0,
                    bool truncateOnCreate = false,
                    uint32_t blockSize = 4096)
        : name_(filePath),
          filePath_(std::move(filePath)),
          blockSize_(blockSize ? blockSize : 4096U),
          readOnly_(readOnly) {
        openInternal(createSizeBytes, truncateOnCreate);
    }

    static std::shared_ptr<FileBlockDevice> OpenExisting(
        const std::string& path,
        bool readOnly = false,
        uint32_t blockSize = 4096) {
        auto dev = std::make_shared<FileBlockDevice>(path, readOnly, 0, false, blockSize);
        if (!dev->isOnline()) return nullptr;
        return dev;
    }

    static std::shared_ptr<FileBlockDevice> CreateFresh(
        const std::string& path,
        uint64_t sizeBytes,
        uint32_t blockSize = 4096) {
        auto dev = std::make_shared<FileBlockDevice>(path, false, sizeBytes, true, blockSize);
        if (!dev->isOnline()) return nullptr;
        return dev;
    }

    ~FileBlockDevice() override {
        close();
    }

    FileBlockDevice(const FileBlockDevice&) = delete;
    FileBlockDevice& operator=(const FileBlockDevice&) = delete;

    [[nodiscard]] uint32_t getBlockSize() const noexcept override { return blockSize_; }
    [[nodiscard]] uint64_t getTotalBlocks() const noexcept override { return totalBlocks_; }
    [[nodiscard]] uint64_t getTotalBytes() const noexcept override { return totalBytes_; }
    [[nodiscard]] bool isOnline() const noexcept override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        return isOnline_;
    }
    void setOnline(bool online) noexcept override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        isOnline_ = online;
    }
    [[nodiscard]] bool isReadOnly() const noexcept override { return readOnly_; }
    [[nodiscard]] const std::string& getDeviceName() const noexcept override { return name_; }
    [[nodiscard]] const std::string& getFilePath() const noexcept { return filePath_; }

    bool readBytes(uint64_t offset, size_t size, void* outBuf) override {
        if (size == 0) return true;
        if (!outBuf) return false;
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOnline_) return false;
        return readBytesLocked(offset, size, outBuf);
    }

    bool writeBytes(uint64_t offset, size_t size, const void* inBuf) override {
        if (size == 0) return true;
        if (!inBuf) return false;
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOnline_ || readOnly_) return false;
        return writeBytesLocked(offset, size, inBuf);
    }

    bool flush() override {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOnline_) return false;
#ifdef _WIN32
        if (hFile_ == INVALID_HANDLE_VALUE || hFile_ == nullptr) return false;
        if (readOnly_) return true;
        return FlushFileBuffers(hFile_) != FALSE;
#else
        if (fd_ < 0) return false;
        if (readOnly_) return true;
        return ::fdatasync(fd_) == 0;
#endif
    }

    bool flipBit(uint64_t byteOffset, uint8_t bitMask = 0x01U) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        if (!isOnline_ || readOnly_ || byteOffset >= totalBytes_) return false;
        uint8_t b = 0;
        if (!readBytesLocked(byteOffset, 1, &b)) return false;
        b ^= bitMask;
        if (!writeBytesLocked(byteOffset, 1, &b)) return false;
#ifdef _WIN32
        return FlushFileBuffers(hFile_) != FALSE;
#else
        return ::fdatasync(fd_) == 0;
#endif
    }

    void close() {
        std::lock_guard<std::mutex> lock(ioMutex_);
        closeLocked();
    }

private:
    void openInternal(uint64_t createSizeBytes, bool truncateOnCreate) {
        std::lock_guard<std::mutex> lock(ioMutex_);
        totalBytes_ = 0;
        totalBlocks_ = 0;
        isOnline_ = false;

#ifdef _WIN32
        sectorSize_ = 512;
        isRawDevice_ = (filePath_.rfind("\\\\.\\", 0) == 0 ||
                        filePath_.rfind("\\\\?\\", 0) == 0 ||
                        filePath_.rfind("\\??\\", 0) == 0);

        DWORD access = GENERIC_READ;
        if (!readOnly_) access |= GENERIC_WRITE;

        DWORD creation = OPEN_EXISTING;
        if (!readOnly_ && !isRawDevice_) {
            if (truncateOnCreate) {
                creation = CREATE_ALWAYS;
            } else if (createSizeBytes > 0) {
                creation = OPEN_ALWAYS;
            }
        }

        hFile_ = CreateFileA(
            filePath_.c_str(),
            access,
            FILE_SHARE_READ | FILE_SHARE_WRITE,
            nullptr,
            creation,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_RANDOM_ACCESS,
            nullptr
        );
        if (hFile_ == INVALID_HANDLE_VALUE) {
            return;
        }

        LARGE_INTEGER liSize{};
        bool gotSize = (GetFileSizeEx(hFile_, &liSize) != FALSE);
        if (gotSize && liSize.QuadPart > 0) {
            totalBytes_ = static_cast<uint64_t>(liSize.QuadPart);
        } else if (!gotSize || isRawDevice_) {
            isRawDevice_ = true;
            GET_LENGTH_INFORMATION lenInfo{};
            DWORD bytesReturned = 0;
            if (DeviceIoControl(hFile_, IOCTL_DISK_GET_LENGTH_INFO, nullptr, 0,
                                &lenInfo, sizeof(lenInfo), &bytesReturned, nullptr) &&
                lenInfo.Length.QuadPart > 0) {
                totalBytes_ = static_cast<uint64_t>(lenInfo.Length.QuadPart);
            }
        }

        if (!isRawDevice_ && !readOnly_ && createSizeBytes > 0 &&
            (truncateOnCreate || totalBytes_ == 0)) {
            if (createSizeBytes <= static_cast<uint64_t>((std::numeric_limits<LONGLONG>::max)())) {
                LARGE_INTEGER targetSize{};
                targetSize.QuadPart = static_cast<LONGLONG>(createSizeBytes);
                if (!SetFilePointerEx(hFile_, targetSize, nullptr, FILE_BEGIN) || !SetEndOfFile(hFile_)) {
                    closeLocked();
                    return;
                }
                totalBytes_ = createSizeBytes;
            }
        }

        if (isRawDevice_) {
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
        int flags = readOnly_ ? O_RDONLY : O_RDWR;
        if (!readOnly_) {
            if (truncateOnCreate) {
                flags |= O_CREAT | O_TRUNC;
            } else if (createSizeBytes > 0) {
                flags |= O_CREAT;
            }
        }

        fd_ = ::open(filePath_.c_str(), flags, 0644);
        if (fd_ < 0) {
            return;
        }

        struct stat st{};
        if (::fstat(fd_, &st) == 0 && st.st_size > 0) {
            totalBytes_ = static_cast<uint64_t>(st.st_size);
        } else {
            off_t endPos = ::lseek(fd_, 0, SEEK_END);
            if (endPos > 0) {
                totalBytes_ = static_cast<uint64_t>(endPos);
            }
        }

        if (!readOnly_ && createSizeBytes > 0 && (truncateOnCreate || totalBytes_ == 0)) {
            if (::ftruncate(fd_, static_cast<off_t>(createSizeBytes)) != 0) {
                closeLocked();
                return;
            }
            totalBytes_ = createSizeBytes;
        }
#endif

        totalBlocks_ = (blockSize_ > 0) ? (totalBytes_ / blockSize_) : 0;
        isOnline_ = (totalBytes_ > 0 || !truncateOnCreate);
    }

    void closeLocked() {
#ifdef _WIN32
        if (hFile_ != INVALID_HANDLE_VALUE && hFile_ != nullptr) {
            CloseHandle(hFile_);
            hFile_ = INVALID_HANDLE_VALUE;
        }
#else
        if (fd_ >= 0) {
            ::close(fd_);
            fd_ = -1;
        }
#endif
        isOnline_ = false;
    }

#ifdef _WIN32
    bool readFileOverlappedExactLocked(uint64_t offset, size_t size, void* outBuf) {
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

    bool writeFileOverlappedExactLocked(uint64_t offset, size_t size, const void* inBuf) {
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
    }

    bool readBytesSectorAlignedLocked(uint64_t offset, size_t size, void* outBuf) {
        const uint64_t sec = sectorSize_ ? sectorSize_ : 512U;
        if (offset > (std::numeric_limits<uint64_t>::max)() - size) return false;
        auto* dst = static_cast<uint8_t*>(outBuf);
        size_t done = 0;
        constexpr size_t MAX_BOUNCE = 1024 * 1024;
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
            if (!readFileOverlappedExactLocked(alignedStart, static_cast<size_t>(alignedLen), bounce.data())) {
                return false;
            }
            std::memcpy(dst + done, bounce.data() + headPad, step);
            done += step;
        }
        return true;
    }

    bool writeBytesSectorAlignedLocked(uint64_t offset, size_t size, const void* inBuf) {
        const uint64_t sec = sectorSize_ ? sectorSize_ : 512U;
        if (offset > (std::numeric_limits<uint64_t>::max)() - size) return false;
        const auto* src = static_cast<const uint8_t*>(inBuf);
        size_t done = 0;
        constexpr size_t MAX_BOUNCE = 1024 * 1024;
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
            if (headPad != 0 || (headPad + step) != alignedLen) {
                if (!readFileOverlappedExactLocked(alignedStart, static_cast<size_t>(alignedLen), bounce.data())) {
                    return false;
                }
            }
            std::memcpy(bounce.data() + headPad, src + done, step);
            if (!writeFileOverlappedExactLocked(alignedStart, static_cast<size_t>(alignedLen), bounce.data())) {
                return false;
            }
            done += step;
        }
        return true;
    }
#endif

    bool readBytesLocked(uint64_t offset, size_t size, void* outBuf) {
#ifdef _WIN32
        if (hFile_ == INVALID_HANDLE_VALUE || hFile_ == nullptr) return false;
        const uint64_t sec = sectorSize_ ? sectorSize_ : 512U;
        const bool unaligned = ((offset % sec) != 0) || ((size % sec) != 0);
        if (isRawDevice_ && unaligned) {
            return readBytesSectorAlignedLocked(offset, size, outBuf);
        }
        if (readFileOverlappedExactLocked(offset, size, outBuf)) {
            return true;
        }
        if (unaligned && GetLastError() == ERROR_INVALID_PARAMETER) {
            isRawDevice_ = true;
            return readBytesSectorAlignedLocked(offset, size, outBuf);
        }
        return false;
#else
        if (fd_ < 0) return false;
        auto* dst = static_cast<uint8_t*>(outBuf);
        size_t done = 0;
        while (done < size) {
            ssize_t n = ::pread(fd_, dst + done, size - done, static_cast<off_t>(offset + done));
            if (n < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (n == 0) return false;
            done += static_cast<size_t>(n);
        }
        return true;
#endif
    }

    bool writeBytesLocked(uint64_t offset, size_t size, const void* inBuf) {
#ifdef _WIN32
        if (hFile_ == INVALID_HANDLE_VALUE || hFile_ == nullptr) return false;
        const uint64_t sec = sectorSize_ ? sectorSize_ : 512U;
        const bool unaligned = ((offset % sec) != 0) || ((size % sec) != 0);
        if (isRawDevice_ && unaligned) {
            return writeBytesSectorAlignedLocked(offset, size, inBuf);
        }
        if (writeFileOverlappedExactLocked(offset, size, inBuf)) {
            return true;
        }
        if (unaligned && GetLastError() == ERROR_INVALID_PARAMETER) {
            isRawDevice_ = true;
            return writeBytesSectorAlignedLocked(offset, size, inBuf);
        }
        return false;
#else
        if (fd_ < 0) return false;
        const auto* src = static_cast<const uint8_t*>(inBuf);
        size_t done = 0;
        while (done < size) {
            ssize_t n = ::pwrite(fd_, src + done, size - done, static_cast<off_t>(offset + done));
            if (n < 0) {
                if (errno == EINTR) continue;
                return false;
            }
            if (n == 0) return false;
            done += static_cast<size_t>(n);
        }
        return true;
#endif
    }

    mutable std::mutex ioMutex_;
    std::string name_;
    std::string filePath_;
    uint32_t blockSize_{4096};
    uint64_t totalBlocks_{0};
    uint64_t totalBytes_{0};
    bool readOnly_{false};
    bool isOnline_{false};

#ifdef _WIN32
    uint32_t sectorSize_{512};
    bool isRawDevice_{false};
    HANDLE hFile_{INVALID_HANDLE_VALUE};
#else
    int fd_{-1};
#endif
};

} // namespace titanext
