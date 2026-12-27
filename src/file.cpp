#include "jet4/file.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/file.h>
#include <cerrno>
#endif
#include <atomic>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>

namespace jet4 {
namespace {

// Jet4 databases are capped at 2 GiB by Access; refusing anything larger
// protects read_all/size computations from OOM on crafted sparse files.
constexpr std::int64_t kMaxDatabaseBytes = 2LL * 1024 * 1024 * 1024;

#ifdef _WIN32
Status write_all_handle(HANDLE h, const Bytes& data) {
    std::size_t written = 0;
    while (written < data.size()) {
        const std::size_t remaining = data.size() - written;
        const DWORD chunk = static_cast<DWORD>(remaining > 0x40000000ULL ? 0x40000000ULL : remaining);
        DWORD didWrite = 0;
        if (!WriteFile(h, data.data() + written, chunk, &didWrite, nullptr) || didWrite == 0) {
            return Status(ErrorCode::IoError, "write failed");
        }
        written += static_cast<std::size_t>(didWrite);
    }
    if (!FlushFileBuffers(h)) return Status(ErrorCode::IoError, "FlushFileBuffers failed");
    return Status::Ok();
}
#else
Status write_all_fd(int fd, const Bytes& data) {
    std::size_t written = 0;
    while (written < data.size()) {
        ssize_t r = write(fd, data.data() + written, data.size() - written);
        if (r < 0 && errno == EINTR) continue;
        if (r <= 0) return Status(ErrorCode::IoError, "write failed");
        written += static_cast<std::size_t>(r);
    }
    if (fsync(fd) != 0) return Status(ErrorCode::IoError, "fsync failed");
    return Status::Ok();
}
#endif

bool rename_replace(const std::string& from, const std::string& to) {
#ifdef _WIN32
    return MoveFileExA(from.c_str(), to.c_str(),
                       MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    return std::rename(from.c_str(), to.c_str()) == 0;
#endif
}

// Best-effort directory fsync so a rename survives a crash.  Some
// filesystems/platforms reject fsync on a directory; that is not fatal to
// the rename having happened, merely a durability caveat.
void fsync_parent_dir(const std::string& path) {
#ifndef _WIN32
    std::string dir;
    const std::size_t slash = path.find_last_of('/');
    if (slash == std::string::npos) dir = ".";
    else if (slash == 0) dir = "/";
    else dir = path.substr(0, slash);
    const int fd = open(dir.c_str(), O_RDONLY);
    if (fd >= 0) {
        (void)fsync(fd);
        close(fd);
    }
#else
    (void)path;
#endif
}

} // namespace

Result<Bytes> File::read_all(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return Status(ErrorCode::IoError, "cannot open file: " + path);
    f.seekg(0, std::ios::end);
    auto sz = f.tellg();
    if (sz < 0) return Status(ErrorCode::IoError, "seek failed");
    if (static_cast<std::int64_t>(sz) > kMaxDatabaseBytes)
        return Status(ErrorCode::InvalidArgument, "file exceeds maximum database size");
    f.seekg(0, std::ios::beg);
    Bytes data(static_cast<std::size_t>(sz));
    if (sz > 0) f.read(reinterpret_cast<char*>(data.data()), sz);
    if (!f && !f.eof()) return Status(ErrorCode::IoError, "read failed");
    return data;
}

Status File::write_all(const std::string& path, const Bytes& data) {
#ifdef _WIN32
    HANDLE h = CreateFileA(path.c_str(), GENERIC_WRITE, 0, nullptr,
                           CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return Status(ErrorCode::IoError, "cannot open file for write: " + path);
    Status st = write_all_handle(h, data);
    if (!CloseHandle(h) && st.ok()) st = Status(ErrorCode::IoError, "close failed");
    return st;
#else
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return Status(ErrorCode::IoError, "cannot open file for write: " + path);
    Status st = write_all_fd(fd, data);
    close(fd);
    return st;
#endif
}

Status File::write_all_atomic(const std::string& path, const Bytes& data) {
    static std::atomic<unsigned long> counter{0};
    const unsigned long seq = counter.fetch_add(1);
#ifdef _WIN32
    const long pid = static_cast<long>(GetCurrentProcessId());
    std::string tmp;
    HANDLE h = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 16 && h == INVALID_HANDLE_VALUE; ++attempt) {
        char suffix[64];
        std::snprintf(suffix, sizeof(suffix), ".tmp.%ld.%lu.%d", pid,
                      seq + static_cast<unsigned long>(attempt), attempt);
        tmp = path + suffix;
        h = CreateFileA(tmp.c_str(), GENERIC_WRITE, 0, nullptr,
                        CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
    if (h == INVALID_HANDLE_VALUE)
        return Status(ErrorCode::IoError, "cannot create temp file for: " + path);
    Status st = write_all_handle(h, data);
    if (!CloseHandle(h) && st.ok()) st = Status(ErrorCode::IoError, "close failed");
#else
    const long pid = static_cast<long>(getpid());
    std::string tmp;
    int fd = -1;
    for (int attempt = 0; attempt < 16 && fd < 0; ++attempt) {
        char suffix[64];
        std::snprintf(suffix, sizeof(suffix), ".tmp.%ld.%lu.%d", pid,
                      seq + static_cast<unsigned long>(attempt), attempt);
        tmp = path + suffix;
        // 0666 subject to umask (not 0600): the renamed result must be
        // writable by the database's owning application context - e.g.
        // Bahi-Khata opening the export via a VM/shared-folder user
        // mapping.  An owner-only file opens read-only there and its
        // update routine fails with "connection cannot be used".
        fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0666);
    }
    if (fd < 0) return Status(ErrorCode::IoError, "cannot create temp file for: " + path);
    Status st = write_all_fd(fd, data);
    if (close(fd) != 0 && st.ok()) st = Status(ErrorCode::IoError, "close failed");
#endif
    if (!st.ok()) {
        (void)std::remove(tmp.c_str());
        return st;
    }
    if (!rename_replace(tmp, path)) {
        (void)std::remove(tmp.c_str());
        return Status(ErrorCode::IoError, "rename failed for: " + path);
    }
    fsync_parent_dir(path);
    return Status::Ok();
}

Result<std::intptr_t> File::lock(const std::string& path, bool exclusive) {
#ifndef _WIN32
    int fd;
    if (exclusive) {
        fd = open(path.c_str(), O_RDWR | O_CREAT, 0644);
        if (fd < 0) return Status(ErrorCode::IoError, "cannot open for lock: " + path);
    } else {
        fd = open(path.c_str(), O_RDONLY);
        if (fd < 0) return Status(ErrorCode::IoError, "cannot open for lock: " + path);
    }
    const int op = (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB;
    if (flock(fd, op) != 0) {
        const bool busy = (errno == EWOULDBLOCK || errno == EACCES);
        close(fd);
        return Status(busy ? ErrorCode::DatabaseBusy : ErrorCode::IoError,
                      busy ? "database is locked by another process" : "lock failed");
    }
    return static_cast<std::intptr_t>(fd);
#else
    HANDLE h = CreateFileA(path.c_str(),
                           exclusive ? (GENERIC_READ | GENERIC_WRITE) : GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        return Status(ErrorCode::IoError, "cannot open for lock: " + path);
    OVERLAPPED ov {};
    DWORD flags = LOCKFILE_FAIL_IMMEDIATELY;
    if (exclusive) flags |= LOCKFILE_EXCLUSIVE_LOCK;
    if (!LockFileEx(h, flags, 0, MAXDWORD, MAXDWORD, &ov)) {
        const bool busy = (GetLastError() == ERROR_LOCK_VIOLATION);
        CloseHandle(h);
        return Status(busy ? ErrorCode::DatabaseBusy : ErrorCode::IoError,
                      busy ? "database is locked by another process" : "lock failed");
    }
    return reinterpret_cast<std::intptr_t>(h);
#endif
}

Status File::unlock(std::intptr_t fd) {
    if (fd <= 0) return Status::Ok();
#ifndef _WIN32
    flock(static_cast<int>(fd), LOCK_UN);
    close(static_cast<int>(fd));
#else
    OVERLAPPED ov {};
    UnlockFileEx(reinterpret_cast<HANDLE>(fd), 0, MAXDWORD, MAXDWORD, &ov);
    CloseHandle(reinterpret_cast<HANDLE>(fd));
#endif
    return Status::Ok();
}

} // namespace jet4
