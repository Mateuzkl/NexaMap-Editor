// SPDX-License-Identifier: GPL-3.0-or-later
#include "procedural/core/atomic_save_lock.h"

#ifdef _WIN32
    #include <windows.h>
#else
    #include <fcntl.h>
    #include <sys/file.h>
    #include <unistd.h>
#endif

namespace rme::procedural {

    AtomicSaveLock::AtomicSaveLock(const std::filesystem::path& directory) : pending_(directory / "pending")
    {
        std::error_code ec;
        std::filesystem::create_directory(directory, ec);
        if (ec) {
            return;
        }
        const auto lockFile = directory / "owner";
#ifdef _WIN32
        const HANDLE file = CreateFileW(lockFile.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (file != INVALID_HANDLE_VALUE) {
            handle_ = file;
        }
#else
        const int file = open(lockFile.c_str(), O_CREAT | O_CLOEXEC | O_WRONLY, 0666);
        if (file == -1) {
            return;
        }
        if (flock(file, LOCK_EX | LOCK_NB) == 0) {
            fd_ = file;
        } else {
            close(file);
        }
#endif
        if (*this) {
            std::filesystem::remove(pending_, ec);
            if (ec) {
                release();
            }
        }
    }

    AtomicSaveLock::~AtomicSaveLock()
    {
        if (!*this) {
            return;
        }
        std::error_code ec;
        std::filesystem::remove(pending_, ec);
        release();
    }

    void AtomicSaveLock::release() noexcept
    {
#ifdef _WIN32
        CloseHandle(handle_);
        handle_ = nullptr;
#else
        close(fd_);
        fd_ = -1;
#endif
    }

    AtomicSaveLock::operator bool() const noexcept
    {
#ifdef _WIN32
        return handle_ != nullptr;
#else
        return fd_ != -1;
#endif
    }

} // namespace rme::procedural
