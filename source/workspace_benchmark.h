// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NEXAMAP_WORKSPACE_BENCHMARK_H_
#define NEXAMAP_WORKSPACE_BENCHMARK_H_

#include "copybuffer.h"
#include "editor.h"
#include "editor_resource_session.h"
#include "gui.h"
#include "items.h"
#include "materials.h"
#include "palette_model.h"
#include "path_encoding.h"
#include "workspace_session.h"

#include <chrono>
#include <iostream>
#include <optional>
#ifdef __WINDOWS__
	#include <psapi.h>
#endif

inline int BenchmarkWorkspace(const FileName& mapFile, unsigned cycles, const wxString& saveDirectory) {
	using Clock = std::chrono::steady_clock;
	const auto elapsed = [](Clock::time_point since) {
		return std::chrono::duration<double, std::milli>(Clock::now() - since).count();
	};
	wxLogStderr stderrLog;
	wxLog* oldLog = wxLog::SetActiveTarget(&stderrLog);
	struct RestoreLogger {
		wxLog* previous;
		~RestoreLogger() {
			wxLog::SetActiveTarget(previous);
		}
	} restore { oldLog };

	try {
		std::optional<FileName> saveFile;
		if (!saveDirectory.empty()) {
			const auto directory = PathEncoding::FromUtf8(saveDirectory.ToStdString(wxConvUTF8));
			if (!directory.is_absolute() || !std::filesystem::create_directory(directory)) {
				std::cerr << "[audit] save directory must be an absolute new directory" << std::endl;
				return 1;
			}
			saveFile.emplace(wxString::FromUTF8(PathEncoding::ToUtf8(directory / "round-trip.otbm")));
		}
		const auto firstSession = GetActiveEditorResourceSession();
		wxString error;
		wxArrayString warnings;
		const auto loadStart = Clock::now();
		if (!g_gui.LoadWorkspace(error, warnings)) {
			std::cerr << "[audit] workspace_error=" << error.ToStdString(wxConvUTF8) << std::endl;
			return 1;
		}
		std::cout << "[audit] workspace_ms=" << elapsed(loadStart) << ",items=" << g_items.getLoadedItemCount()
				  << ",warnings=" << warnings.size() << std::endl;
		const auto searchStart = Clock::now();
		const auto search = PaletteModel::AggregateGlobalBrushes(g_materials.tilesets, TILESET_RAW);
		size_t totalMatches = 0;
		for (const std::string query : { "wall", "ground", "100", "65536", "water" }) {
			for (const auto& entry : search) {
				totalMatches += PaletteModel::BrushMatchesQuery(entry.brush, query);
			}
		}
		std::cout << "[audit] search_ms=" << elapsed(searchStart) << ",entries=" << search.size() << ",matches=" << totalMatches << std::endl;

		const auto idleSession = CreateEditorResourceSession();
		CopyBuffer clipboard;
		for (unsigned cycle = 1; cycle <= cycles; ++cycle) {
			const auto openStart = Clock::now();
			auto editor = std::make_unique<Editor>(clipboard, mapFile, EditorClientVersionPolicy::KeepLoadedWorkspace);
			const auto opened = elapsed(openStart);
			const auto tiles = editor->map.getTileCount();
			if (tiles == 0) {
				std::cerr << "[audit] map contained no tiles" << std::endl;
				return 1;
			}
			const auto reportStorage = [&](const char* stage) {
				uint64_t packed = 0;
				auto count = [&](const TileLocation* location) { packed += location->isPacked(); };
				editor->map.forEachTileLocation(count);
				std::cout << "[audit] stage=" << stage << ",packed_tiles=" << packed << ",tiles=" << tiles;
#ifdef __WINDOWS__
				PROCESS_MEMORY_COUNTERS_EX counters {};
				if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters), sizeof(counters))) {
					std::cout << ",private_bytes=" << counters.PrivateUsage << ",working_set_bytes=" << counters.WorkingSetSize
							  << ",process_peak_working_set_bytes=" << counters.PeakWorkingSetSize;
				}
#endif
				std::cout << std::endl;
			};
			if (cycle == 1) {
				reportStorage("opened");
			}
			if (cycle == 1 && saveFile) {
				const auto saveStart = Clock::now();
				if (!editor->saveMap(*saveFile, false)) {
					std::cerr << "[audit] saving the copy failed" << std::endl;
					return 1;
				}
				std::cout << "[audit] save_ms=" << elapsed(saveStart) << std::endl;
				reportStorage("saved");
			}
			const auto closeStart = Clock::now();
			editor.reset();
			g_gui.DrainEditorDisposals();
			if (!g_gui.ActivateResourceSession(idleSession) || !g_gui.ActivateResourceSession(firstSession)) {
				std::cerr << "[audit] resource session switch failed" << std::endl;
				return 1;
			}
			std::cout << "[audit] cycle=" << cycle << ",tiles=" << tiles << ",open_ms=" << opened
					  << ",close_switch_ms=" << elapsed(closeStart);
#ifdef __WINDOWS__
			PROCESS_MEMORY_COUNTERS_EX memory {};
			if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory))) {
				std::cout << ",private_bytes=" << memory.PrivateUsage << ",working_set_bytes=" << memory.WorkingSetSize;
			}
			std::cout << ",gdi_handles=" << GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
#endif
			std::cout << std::endl;
			if (cycle == 1 && saveFile) {
				const auto readStart = Clock::now();
				Editor reopened(clipboard, *saveFile, EditorClientVersionPolicy::KeepLoadedWorkspace);
				const auto savedTiles = reopened.map.getTileCount();
				std::cout << "[audit] roundtrip_tiles=" << savedTiles << ",read_ms=" << elapsed(readStart) << std::endl;
				if (savedTiles != tiles) {
					return 1;
				}
			}
		}
		return 0;
	} catch (const std::exception& failure) {
		std::cerr << "[audit] failure=" << failure.what() << std::endl;
		return 1;
	}
}

#endif
