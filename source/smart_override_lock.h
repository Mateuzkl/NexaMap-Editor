// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NEXAMAP_SMART_OVERRIDE_LOCK_H
#define NEXAMAP_SMART_OVERRIDE_LOCK_H

#include <wx/utils.h>

#include <chrono>
#include <filesystem>

#ifdef _WIN32
	#include <wx/msw/wrapwin.h>
#else
	#include <fcntl.h>
	#include <sys/file.h>
	#include <unistd.h>
#endif

// Serialises writers of one Smart palette override file across editor tabs and
// processes. Ownership is an operating-system lock on "<file>.lock": an open
// handle without sharing on Windows, flock() elsewhere. The system releases it
// when the owner closes it or exits, crashes included, so no writer ever
// deletes another writer's lock by age. Waiting is bounded by the timeout, so
// the GUI thread reports a busy file instead of blocking.
class SmartOverrideFileLock {
public:
	explicit SmartOverrideFileLock(const std::filesystem::path& target, std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
		// Built in the path's native type: no narrow (ANSI) conversion.
		std::filesystem::path lockPath = target;
		lockPath += ".lock";
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		while (!tryAcquire(lockPath)) {
			if (std::chrono::steady_clock::now() >= deadline) {
				return;
			}
			wxMilliSleep(20);
		}
	}
	~SmartOverrideFileLock() {
#ifdef _WIN32
		if (handle != INVALID_HANDLE_VALUE) {
			CloseHandle(handle);
		}
#else
		if (descriptor >= 0) {
			flock(descriptor, LOCK_UN);
			close(descriptor);
		}
#endif
	}
	SmartOverrideFileLock(const SmartOverrideFileLock&) = delete;
	SmartOverrideFileLock& operator=(const SmartOverrideFileLock&) = delete;

	bool isLocked() const {
#ifdef _WIN32
		return handle != INVALID_HANDLE_VALUE;
#else
		return descriptor >= 0;
#endif
	}

private:
	bool tryAcquire(const std::filesystem::path& lockPath) {
#ifdef _WIN32
		// No sharing: a second open fails with a sharing violation until this
		// handle closes. The file is deleted with the last handle.
		handle = CreateFileW(lockPath.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
		return handle != INVALID_HANDLE_VALUE;
#else
		// The lock file stays in place: unlinking it while another process waits
		// on the same name would let two writers lock different files.
		const int candidate = open(lockPath.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0644);
		if (candidate < 0) {
			return false;
		}
		if (flock(candidate, LOCK_EX | LOCK_NB) != 0) {
			close(candidate);
			return false;
		}
		descriptor = candidate;
		return true;
#endif
	}

#ifdef _WIN32
	HANDLE handle = INVALID_HANDLE_VALUE;
#else
	int descriptor = -1;
#endif
};

#endif
