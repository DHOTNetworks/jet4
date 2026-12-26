#pragma once
#include <cstddef>
#include <cstdint>
#include <cstdint>
#include <string>
#include <vector>
#include "jet4/status.h"
#include "jet4/bytes.h"

namespace jet4 {

class File {
public:
    static Result<Bytes> read_all(const std::string& path);
    static Status write_all(const std::string& path, const Bytes& data);
    // Atomically replace `path`: write a uniquely-named O_EXCL temp file in
    // the same directory, fsync it, rename over the destination, then fsync
    // the directory so the rename itself is durable.
    static Status write_all_atomic(const std::string& path, const Bytes& data);

    // Advisory file lock (POSIX flock / Win32 LockFileEx, non-blocking).
    // Exclusive locks create the file if needed; shared locks never create
    // it on POSIX (and may on Windows).  Returns DatabaseBusy when held.
    // The handle is an OS fd/HANDLE packaged as intptr_t.
    static Result<std::intptr_t> lock(const std::string& path, bool exclusive);
    static Status unlock(std::intptr_t fd);
};

class FileLock {
public:
    FileLock() = default;
    explicit FileLock(std::intptr_t fd) : fd_(fd) {}
    ~FileLock() { if (fd_ >= 0) File::unlock(fd_); }
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;
    FileLock(FileLock&& o) noexcept : fd_(o.fd_) { o.fd_ = -1; }
    FileLock& operator=(FileLock&& o) noexcept {
        if (this != &o) { if (fd_ >= 0) File::unlock(fd_); fd_ = o.fd_; o.fd_ = -1; }
        return *this;
    }
    bool holds() const { return fd_ > 0; }
private:
    std::intptr_t fd_ = -1;
};

} // namespace jet4