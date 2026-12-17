// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <filesystem>

namespace rme::procedural {

    // The OS releases ownership on process exit. Keep the lock file at a stable path so
    // concurrent saves always contend on the same file, including after an interruption.
    class AtomicSaveLock {
    public:
        explicit AtomicSaveLock(const std::filesystem::path& directory);
        ~AtomicSaveLock();
        AtomicSaveLock(const AtomicSaveLock&) = delete;
        AtomicSaveLock& operator=(const AtomicSaveLock&) = delete;

        [[nodiscard]] explicit operator bool() const noexcept;
        [[nodiscard]] const std::filesystem::path& pending() const noexcept
        {
            return pending_;
        }

    private:
        void release() noexcept;
        std::filesystem::path pending_;
#ifdef _WIN32
        void* handle_ = nullptr;
#else
        int fd_ = -1;
#endif
    };

} // namespace rme::procedural
