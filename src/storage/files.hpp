#pragma once

#include <filesystem>

namespace stratum::detail {

void sync_file(const std::filesystem::path& path);
void sync_directory(const std::filesystem::path& path);
void publish_file(const std::filesystem::path& temporary, const std::filesystem::path& target);

class FileLock {
  public:
    explicit FileLock(const std::filesystem::path& path);
    ~FileLock();
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;

  private:
#ifdef _WIN32
    void* file_ = nullptr;
#else
    int file_ = -1;
#endif
};

} // namespace stratum::detail
