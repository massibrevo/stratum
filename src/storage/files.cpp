#include "storage/files.hpp"

#include <system_error>

#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

#include "stratum/error.hpp"

namespace stratum::detail {
namespace {

[[noreturn]] void io_failure(const char* operation, const std::filesystem::path& path, int code) {
    throw Error(ErrorCode::database_io, std::string(operation) + " '" + path.string() +
                                            "': " + std::system_category().message(code));
}

#ifndef _WIN32
void sync_path(const std::filesystem::path& path, bool directory) {
    const auto fd =
        ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | (directory ? O_DIRECTORY : 0));
    if (fd < 0)
        io_failure("could not open for synchronization", path, errno);
    int status;
    do {
#if defined(__APPLE__)
        status = directory ? ::fsync(fd) : ::fcntl(fd, F_FULLFSYNC);
        if (!directory && status < 0 && (errno == EINVAL || errno == ENOTSUP))
            status = ::fsync(fd);
#else
        status = ::fsync(fd);
#endif
    } while (status < 0 && errno == EINTR);
    const auto error = errno;
    ::close(fd);
    if (status < 0)
        io_failure("could not synchronize", path, error);
}
#endif

} // namespace

FileLock::FileLock(const std::filesystem::path& path) {
    if (path.empty())
        return;
#ifdef _WIN32
    const auto file =
        CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                    nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        io_failure("could not open database lock", path, static_cast<int>(GetLastError()));
    OVERLAPPED range{};
    if (!LockFileEx(file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &range)) {
        const auto error = GetLastError();
        CloseHandle(file);
        if (error == ERROR_LOCK_VIOLATION)
            throw Error(ErrorCode::database_busy,
                        "database is busy. Another writer holds the lock");
        io_failure("could not acquire database lock", path, static_cast<int>(error));
    }
    file_ = file;
#else
    file_ = ::open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (file_ < 0)
        io_failure("could not open database lock", path, errno);
    int status;
    do {
        status = ::flock(file_, LOCK_EX | LOCK_NB);
    } while (status < 0 && errno == EINTR);
    if (status < 0) {
        const auto error = errno;
        ::close(file_);
        if (error == EWOULDBLOCK || error == EAGAIN)
            throw Error(ErrorCode::database_busy,
                        "database is busy. Another writer holds the lock");
        io_failure("could not acquire database lock", path, error);
    }
#endif
}

FileLock::~FileLock() {
#ifdef _WIN32
    if (file_)
        CloseHandle(file_);
#else
    if (file_ >= 0)
        ::close(file_);
#endif
}

void sync_file(const std::filesystem::path& path) {
#ifdef _WIN32
    const auto file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                  OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        io_failure("could not open for synchronization", path, static_cast<int>(GetLastError()));
    const auto success = FlushFileBuffers(file);
    const auto error = GetLastError();
    CloseHandle(file);
    if (!success)
        io_failure("could not synchronize", path, static_cast<int>(error));
#else
    sync_path(path, false);
#endif
}

void sync_directory(const std::filesystem::path& path) {
#ifndef _WIN32
    sync_path(path, true);
#else
    (void)path;
#endif
}

void publish_file(const std::filesystem::path& temporary, const std::filesystem::path& target) {
    sync_file(temporary);
#ifdef _WIN32
    if (!MoveFileExW(temporary.c_str(), target.c_str(),
                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        io_failure("could not publish file", target, static_cast<int>(GetLastError()));
#else
    std::filesystem::rename(temporary, target);
#endif
    sync_directory(target.parent_path());
}

} // namespace stratum::detail
