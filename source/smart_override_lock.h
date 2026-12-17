// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NEXAMAP_SMART_OVERRIDE_LOCK_H
#define NEXAMAP_SMART_OVERRIDE_LOCK_H

#include "path_encoding.h"

#include <wx/file.h>
#include <wx/string.h>
#include <wx/utils.h>

#include <chrono>
#include <filesystem>
#include <system_error>

// Serialises writers of one Smart palette override file across editor tabs and
// processes. The lock file is created exclusively; a lock left by a crashed
// process is taken over once it is older than any save could last. Every path
// through the wait loop is bounded by the timeout, including a stale lock that
// cannot be removed, so the GUI thread never waits longer than that.
class SmartOverrideFileLock {
public:
	explicit SmartOverrideFileLock(const std::filesystem::path& target, std::chrono::milliseconds timeout = std::chrono::seconds(5), std::chrono::milliseconds staleAge = std::chrono::seconds(30)) :
		path(target.string() + ".lock") {
		const auto deadline = std::chrono::steady_clock::now() + timeout;
		while (true) {
			wxFile file;
			if (file.Create(wxString::FromUTF8(PathEncoding::ToUtf8(path)), false)) {
				locked = true;
				return;
			}
			std::error_code error;
			const auto written = std::filesystem::last_write_time(path, error);
			bool removedStale = false;
			if (!error && std::filesystem::file_time_type::clock::now() - written > staleAge) {
				removedStale = std::filesystem::remove(path, error) && !error;
			}
			if (std::chrono::steady_clock::now() >= deadline) {
				return;
			}
			if (!removedStale) {
				wxMilliSleep(20);
			}
		}
	}
	~SmartOverrideFileLock() {
		if (locked) {
			std::error_code error;
			std::filesystem::remove(path, error);
		}
	}
	SmartOverrideFileLock(const SmartOverrideFileLock&) = delete;
	SmartOverrideFileLock& operator=(const SmartOverrideFileLock&) = delete;

	bool isLocked() const {
		return locked;
	}

private:
	std::filesystem::path path;
	bool locked = false;
};

#endif
