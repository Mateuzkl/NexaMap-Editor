// SPDX-License-Identifier: GPL-3.0-or-later
// `--procedural-audit <map.otbm> <outDir>`: exercises the procedural generator on
// a real workspace and map, headless, through the same calls the window and the
// MCP tools use (learn, Generate, validate, ApplyProceduralPlan, undo/redo, save
// and reopen), and prints measurements. Run it on a copy: the map file given is
// opened, edited in memory and never saved over; the round trip goes to outDir.

#ifndef NEXAMAP_PROCEDURAL_AUDIT_H_
#define NEXAMAP_PROCEDURAL_AUDIT_H_

#include "action.h"
#include "brush.h"
#include "copybuffer.h"
#include "doodad_brush.h"
#include "editor.h"
#include "editor_resource_session.h"
#include "graphics.h"
#include "ground_brush.h"
#include "gui.h"
#include "items.h"
#include "map.h"
#include "materials_learning.h"
#include "path_encoding.h"
#include "procedural/nexamap_procedural_bridge.h"
#include "procedural_map_apply.h"
#include "tile.h"
#include "workspace_session.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <memory>
#include <stop_token>
#include <string>
#include <thread>

#include <wx/image.h>
#ifdef __WINDOWS__
	#include <psapi.h>
#endif

namespace ProceduralAudit {

	using Clock = std::chrono::steady_clock;

	inline double Ms(Clock::time_point since) {
		return std::chrono::duration<double, std::milli>(Clock::now() - since).count();
	}

	inline void Memory(const char* label) {
#ifdef __WINDOWS__
		PROCESS_MEMORY_COUNTERS_EX memory {};
		if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&memory), sizeof(memory))) {
			std::cout << "[procedural] memory " << label << " private_mib=" << memory.PrivateUsage / (1024.0 * 1024.0) << " working_set_mib=" << memory.WorkingSetSize / (1024.0 * 1024.0) << " peak_working_set_mib=" << memory.PeakWorkingSetSize / (1024.0 * 1024.0) << std::endl;
		}
#endif
	}

	inline void HashAdd(uint64_t& hash, uint64_t value) {
		hash = (hash ^ value) * 1099511628211ULL;
	}

	// Every tile of the rectangle: ground, stacked items, house and flags.
	inline uint64_t RegionHash(const Map& map, int x0, int y0, int z, int width, int height, bool protectedOnly = false) {
		uint64_t hash = 1469598103934665603ULL;
		for (int y = y0; y < y0 + height; ++y) {
			for (int x = x0; x < x0 + width; ++x) {
				const Tile* tile = map.getTile(x, y, z);
				if (protectedOnly && !ProceduralMap::IsProtectedTile(tile)) {
					continue;
				}
				HashAdd(hash, (static_cast<uint64_t>(x) << 32) | static_cast<uint64_t>(y));
				// Undo of a tile created in an empty area leaves an empty Tile behind:
				// no ground, items, house or flags is the same map content as none.
				if (!tile || (!tile->ground && tile->items.empty() && !tile->isHouseTile() && tile->getMapFlags() == 0)) {
					HashAdd(hash, 0xFFFF'FFFFULL);
					continue;
				}
				HashAdd(hash, tile->ground ? tile->ground->getID() : 0);
				HashAdd(hash, tile->items.size());
				for (const Item* item : tile->items) {
					HashAdd(hash, item->getID());
					HashAdd(hash, (static_cast<uint64_t>(item->getActionID()) << 16) | item->getUniqueID());
				}
				HashAdd(hash, tile->isHouseTile() ? 1 : 0);
				HashAdd(hash, tile->getMapFlags());
			}
		}
		return hash;
	}

	struct BorderStats {
		uint64_t transitions = 0; // 4-neighbour pairs with two different ground brushes
		uint64_t bordered = 0; // of them, pairs where one tile carries a border item
	};

	inline BorderStats Borders(const Map& map, int x0, int y0, int z, int width, int height) {
		BorderStats stats;
		const auto bordered = [](const Tile* tile) {
			return std::any_of(tile->items.begin(), tile->items.end(), [](const Item* item) { return item->isBorder(); });
		};
		for (int y = y0; y < y0 + height; ++y) {
			for (int x = x0; x < x0 + width; ++x) {
				const Tile* tile = map.getTile(x, y, z);
				const GroundBrush* brush = tile && tile->ground ? tile->ground->getGroundBrush() : nullptr;
				if (!brush) {
					continue;
				}
				for (const auto& [dx, dy] : { std::pair { 1, 0 }, std::pair { 0, 1 } }) {
					if (x + dx >= x0 + width || y + dy >= y0 + height) {
						continue;
					}
					const Tile* other = map.getTile(x + dx, y + dy, z);
					const GroundBrush* otherBrush = other && other->ground ? other->ground->getGroundBrush() : nullptr;
					if (!otherBrush || otherBrush == brush) {
						continue;
					}
					++stats.transitions;
					stats.bordered += bordered(tile) || bordered(other) ? 1 : 0;
				}
			}
		}
		return stats;
	}

	inline void PrintBorders(const char* label, const BorderStats& stats) {
		std::cout << "[procedural] borders " << label << " transitions=" << stats.transitions << " bordered=" << stats.bordered << " ratio=" << (stats.transitions ? 100.0 * stats.bordered / stats.transitions : 100.0) << "%" << std::endl;
	}

	// The region as minimap colours, one pixel per tile.
	inline void SavePng(const Map& map, int x0, int y0, int z, int width, int height, const std::filesystem::path& path) {
		wxImage image(width, height);
		for (int y = 0; y < height; ++y) {
			for (int x = 0; x < width; ++x) {
				const Tile* tile = map.getTile(x0 + x, y0 + y, z);
				const auto& colour = minimap_color[tile ? tile->getMiniMapColor() : 0];
				image.SetRGB(x, y, colour.red, colour.green, colour.blue);
			}
		}
		image.SaveFile(wxString(path.wstring()), wxBITMAP_TYPE_PNG);
	}

	inline bool IsNaturalGround(const Tile* tile) {
		if (!tile || !tile->ground) {
			return false;
		}
		// Named as ReadLearningRegion names it: the brush, or "item <name>" without one.
		const GroundBrush* brush = tile->ground->getGroundBrush();
		const std::string name = brush ? brush->getName() : "item " + tile->ground->getName();
		return ProceduralMap::ClassifyGroundName(name) <= ProceduralMap::LearnedKind::Water;
	}

	// The side x side rectangle of floor 7 with the most natural grounds.
	inline bool FindNaturalRegion(const Map& map, int side, int& bestX, int& bestY) {
		uint64_t best = 0;
		// Bounding box of floor 7, sampled every 32 tiles.
		int minX = map.getWidth(), minY = map.getHeight(), maxX = 0, maxY = 0;
		for (int y = 0; y < map.getHeight(); y += 32) {
			for (int x = 0; x < map.getWidth(); x += 32) {
				if (map.getTile(x, y, 7)) {
					minX = std::min(minX, x);
					minY = std::min(minY, y);
					maxX = std::max(maxX, x);
					maxY = std::max(maxY, y);
				}
			}
		}
		for (int y = std::max(0, minY - side); y + side <= std::min(map.getHeight(), maxY + side); y += side / 4) {
			for (int x = std::max(0, minX - side); x + side <= std::min(map.getWidth(), maxX + side); x += side / 4) {
				uint64_t score = 0;
				for (int sy = y; sy < y + side; sy += 4) {
					for (int sx = x; sx < x + side; sx += 4) {
						score += IsNaturalGround(map.getTile(sx, sy, 7)) ? 1 : 0;
					}
				}
				if (score > best) {
					best = score;
					bestX = x;
					bestY = y;
				}
			}
		}
		return best * 16 >= static_cast<uint64_t>(ProceduralMap::MinimumLearningTiles) * 2;
	}

	inline bool RegionIsEmpty(const Map& map, int x0, int y0, int z, int width, int height) {
		for (int y = y0; y < y0 + height; ++y) {
			for (int x = x0; x < x0 + width; ++x) {
				const Tile* tile = map.getTile(x, y, z);
				if (tile && !tile->empty()) {
					return false;
				}
			}
		}
		return true;
	}

	inline bool FindEmptyRegion(const Map& map, int side, int z, int& foundX, int& foundY) {
		for (int y = map.getHeight() - side - 1; y >= 0; y -= 64) {
			for (int x = map.getWidth() - side - 1; x >= 0; x -= 64) {
				if (RegionIsEmpty(map, x, y, z, side, side)) {
					foundX = x;
					foundY = y;
					return true;
				}
			}
		}
		return false;
	}

	inline Brush* ByName(const std::string& name) {
		return name.empty() ? nullptr : g_brushes.getBrush(name);
	}

	inline Brush* ByKeyword(std::initializer_list<const char*> keywords, bool ground) {
		for (const char* keyword : keywords) {
			for (const auto& [name, brush] : g_brushes.getMap()) {
				if (!brush || (ground ? !brush->isGround() : !brush->isDoodad())) {
					continue;
				}
				std::string lower = brush->getName();
				std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
				if (lower.find(keyword) != std::string::npos) {
					return brush;
				}
			}
		}
		return nullptr;
	}

	// The first item whose name holds a keyword (keyword order, then ID order), as
	// the generator window suggests items when the workspace has no brushes.
	inline Brush* ItemByKeyword(std::initializer_list<const char*> keywords, bool ground) {
		for (const char* keyword : keywords) {
			Brush* found = nullptr;
			g_items.forEachItemType([&](const ItemType& type) {
				if (found || !type.raw_brush || type.isGroundTile() != ground || (!ground && ProceduralMap::ClassifyDoodadName(type.name) == 0)) {
					return;
				}
				std::string lower = type.name;
				std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
				if (lower.find(keyword) != std::string::npos) {
					found = type.raw_brush;
				}
			});
			if (found) {
				return found;
			}
		}
		return nullptr;
	}

	inline Brush* GroundOf(const std::string& learned, const ProceduralMap::LearnedStyle& style, std::initializer_list<const char*> keywords) {
		Brush* brush = ProceduralMap::FindProceduralBrush(learned, &style);
		if (!ProceduralMap::IsProceduralGroundBrush(brush)) {
			brush = ByKeyword(keywords, true);
		}
		if (!ProceduralMap::IsProceduralGroundBrush(brush)) {
			brush = ItemByKeyword(keywords, true);
		}
		return ProceduralMap::IsProceduralGroundBrush(brush) ? brush : nullptr;
	}

	inline Brush* DoodadOf(const std::string& learned, const ProceduralMap::LearnedStyle& style, std::initializer_list<const char*> keywords) {
		Brush* brush = ProceduralMap::FindProceduralBrush(learned, &style);
		if (!ProceduralMap::IsProceduralDecorationBrush(brush)) {
			brush = ByKeyword(keywords, false);
		}
		if (!ProceduralMap::IsProceduralDecorationBrush(brush)) {
			brush = ItemByKeyword(keywords, false);
		}
		return ProceduralMap::IsProceduralDecorationBrush(brush) ? brush : nullptr;
	}

	inline ProceduralMap::GenerationRequest SurfaceRequest(const Map& map, int x0, int y0, int z, int side, const ProceduralMap::SurfaceStyle& style, uint64_t seed, ProceduralMap::ReplacementMode mode) {
		ProceduralMap::GenerationRequest request;
		request.minX = x0;
		request.minY = y0;
		request.minZ = z;
		request.maxX = x0 + side - 1;
		request.maxY = y0 + side - 1;
		request.maxZ = z;
		request.seed = seed;
		request.preset = ProceduralMap::Preset::Custom;
		request.engine = ProceduralMap::Engine::Surface;
		request.surface = style;
		request.replacementMode = mode;
		request.allowedCells.assign(request.cellCount(), 1);
		ProceduralMap::BuildProtectedMask(map, request);
		return request;
	}

	inline int Run(const FileName& mapFile, const wxString& outDirectory) try {
		int failures = 0;
		const auto check = [&failures](bool condition, const char* what) {
			std::cout << "[procedural] check " << what << " " << (condition ? "PASS" : "FAIL") << std::endl;
			failures += condition ? 0 : 1;
		};
		const auto outDir = PathEncoding::FromUtf8(outDirectory.ToStdString(wxConvUTF8));
		if (!outDir.is_absolute()) {
			std::cerr << "[procedural] outDir must be absolute" << std::endl;
			return 2;
		}
		std::filesystem::create_directories(outDir);
		wxString error;
		wxArrayString warnings;
		const auto loadStart = Clock::now();
		if (!g_gui.LoadWorkspace(error, warnings)) {
			std::cerr << "[procedural] workspace_error=" << error.ToStdString(wxConvUTF8) << std::endl;
			return 1;
		}
		std::cout << "[procedural] workspace_ms=" << Ms(loadStart) << " items=" << g_items.getLoadedItemCount() << " client=" << g_gui.GetCurrentVersion().getName() << std::endl;
		CopyBuffer clipboard;
		const auto openStart = Clock::now();
		auto editor = std::make_unique<Editor>(clipboard, mapFile, EditorClientVersionPolicy::KeepLoadedWorkspace);
		Map& map = editor->map;
		std::cout << "[procedural] map " << map.getWidth() << "x" << map.getHeight() << " tiles=" << map.getTileCount() << " open_ms=" << Ms(openStart) << std::endl;
		Memory("after_open");
		{
			size_t grounds = 0;
			size_t doodads = 0;
			size_t walls = 0;
			std::string sample;
			for (const auto& [name, brush] : g_brushes.getMap()) {
				if (!brush) {
					continue;
				}
				grounds += brush->isGround() ? 1 : 0;
				doodads += brush->isDoodad() ? 1 : 0;
				walls += brush->isWall() ? 1 : 0;
				if (brush->isGround() && sample.size() < 400) {
					sample += "'" + brush->getName() + "' ";
				}
			}
			std::cout << "[procedural] brushes total=" << g_brushes.getMap().size() << " ground=" << grounds << " doodad=" << doodads << " wall=" << walls << " sample: " << sample << std::endl;
		}

		// 1. Learn the style of the most natural 256 x 256 area of floor 7.
		int learnX = 0;
		int learnY = 0;
		const int learnSide = 256;
		check(FindNaturalRegion(map, learnSide, learnX, learnY), "natural_learning_region_found");
		ProceduralMap::LearningRegion region;
		std::string failure;
		auto start = Clock::now();
		const bool read = ProceduralMap::ReadLearningRegion(map, learnX, learnY, 7, learnSide, learnSide, region, failure);
		std::cout << "[procedural] learn_read region=" << learnX << "," << learnY << ",7 " << learnSide << "x" << learnSide << " ms=" << Ms(start) << " grounds=" << region.groundNames.size() - 1 << " doodads=" << region.doodads.size() << std::endl;
		check(read, "learning_region_read");
		region.client = g_gui.GetCurrentVersion().getName();
		ProceduralMap::LearnedStyle learned;
		start = Clock::now();
		const bool fitted = ProceduralMap::LearnSurfaceStyle(region, true, {}, learned, failure);
		std::cout << "[procedural] learn_fit ms=" << Ms(start) << " ok=" << fitted << " error=" << failure << std::endl;
		check(fitted, "style_learned");
		Memory("after_learning");
		ProceduralMap::SurfaceStyle style = fitted ? learned.style : ProceduralMap::DefaultSurfaceStyle(ProceduralMap::Preset::NaturalLandscape);
		std::cout << "[procedural] learned shares_permille grass=" << learned.sharePermille[0] << " dirt=" << learned.sharePermille[1] << " rock=" << learned.sharePermille[2] << " shore=" << learned.sharePermille[3] << " water=" << learned.sharePermille[4]
				  << " present=" << learned.presentTiles << " recognised=" << learned.recognizedTiles << std::endl;
		std::cout << "[procedural] learned style feature=" << style.featureSize << " lake=" << style.lakePermille << " rivers=" << style.riverCount << " rock=" << style.rockPermille << " dirt=" << style.dirtPermille << " sea=" << style.islandPermille << " trees=" << style.treeScalePermille << " bush=" << style.bushPermille << " stone=" << style.dirtStonePermille << " clump=" << style.clumpPermille << std::endl;
		std::cout << "[procedural] learned brushes grass='" << learned.grassBrush << "' dirt='" << learned.dirtBrush << "' rock='" << learned.rockBrush << "' shore='" << learned.shoreBrush << "' water='" << learned.waterBrush << "' tree='" << learned.treeBrush << "' bush='" << learned.bushBrush << "' stone='" << learned.stoneBrush << "'" << std::endl;
		for (size_t index = 0; index < learned.grounds.size() && index < 12; ++index) {
			std::cout << "[procedural] learned ground '" << learned.grounds[index].name << "' kind=" << ProceduralMap::LearnedKindName(learned.grounds[index].kind) << " tiles=" << learned.grounds[index].tiles << std::endl;
		}
		SavePng(map, learnX, learnY, 7, learnSide, learnSide, outDir / "source-256.png");
		const auto sourceBorders = Borders(map, learnX, learnY, 7, learnSide, learnSide);
		PrintBorders("source", sourceBorders);

		ProceduralMap::ProceduralBrushes brushes;
		using ProceduralMap::MaterialRole;
		brushes.grounds[static_cast<size_t>(MaterialRole::Base)] = GroundOf(learned.grassBrush, learned, { "grass" });
		brushes.grounds[static_cast<size_t>(MaterialRole::Secondary)] = GroundOf(learned.dirtBrush, learned, { "dirt", "earth" });
		brushes.grounds[static_cast<size_t>(MaterialRole::Rock)] = GroundOf(learned.rockBrush, learned, { "mountain", "rock" });
		brushes.grounds[static_cast<size_t>(MaterialRole::Accent)] = GroundOf(learned.shoreBrush, learned, { "sand", "beach" });
		brushes.grounds[static_cast<size_t>(MaterialRole::Water)] = GroundOf(learned.waterBrush, learned, { "sea", "water" });
		brushes.grounds[static_cast<size_t>(MaterialRole::Path)] = GroundOf({}, learned, { "cobblestone", "road", "dirt", "earth" });
		brushes.tree = DoodadOf(learned.treeBrush, learned, { "tree" });
		brushes.bush = DoodadOf(learned.bushBrush, learned, { "bush" });
		brushes.stone = DoodadOf(learned.stoneBrush, learned, { "stone", "rock" });
		brushes.decoration = brushes.tree ? brushes.tree : brushes.bush;
		for (size_t role = static_cast<size_t>(MaterialRole::Base); role < static_cast<size_t>(MaterialRole::Count); ++role) {
			std::cout << "[procedural] brush " << ProceduralMap::MaterialRoleName(static_cast<MaterialRole>(role)) << "='" << (brushes.grounds[role] ? ProceduralMap::ProceduralBrushKey(brushes.grounds[role]) + " " + brushes.grounds[role]->getName() : std::string("MISSING")) << "'" << std::endl;
		}
		std::cout << "[procedural] brush tree='" << (brushes.tree ? brushes.tree->getName() : "MISSING") << "' bush='" << (brushes.bush ? brushes.bush->getName() : "MISSING") << "' stone='" << (brushes.stone ? brushes.stone->getName() : "MISSING") << "'" << std::endl;

		// 2. Sizes: generate twice (reproducible), validate, apply, undo, redo.
		std::optional<std::tuple<int, int, uint64_t>> kept;
		for (const int side : { 64, 128, 256, 512, 1024 }) {
			int x0 = 0;
			int y0 = 0;
			if (!FindEmptyRegion(map, side, 7, x0, y0)) {
				std::cout << "[procedural] size " << side << " no empty area" << std::endl;
				check(false, "empty_area_found");
				continue;
			}
			const uint64_t seed = 2026 + static_cast<uint64_t>(side);
			auto request = SurfaceRequest(map, x0, y0, 7, side, style, seed, ProceduralMap::ReplacementMode::EmptyTilesOnly);
			start = Clock::now();
			const auto plan = ProceduralMap::Generate(request);
			const double generateMs = Ms(start);
			const auto again = ProceduralMap::Generate(request);
			check(plan.stableHash == again.stableHash && !plan.hasErrors(), "seed_reproducible");
			Memory("after_generate");
			std::vector<ProceduralMap::ValidationIssue> issues;
			const bool valid = ProceduralMap::ValidateProceduralBrushes(plan, brushes, issues) && ProceduralMap::RevalidateBeforeApply(*editor, plan, brushes, issues);
			for (const auto& issue : issues) {
				std::cout << "[procedural] issue " << issue.message << std::endl;
			}
			check(valid, "plan_valid_for_workspace");
			if (!valid) {
				continue;
			}
			const uint64_t before = RegionHash(map, x0, y0, 7, side, side);
			wxString applyError;
			ProceduralMap::ApplyReport report;
			start = Clock::now();
			const bool applied = ProceduralMap::ApplyProceduralPlan(*editor, plan, brushes, applyError, &report);
			const double applyMs = Ms(start);
			check(applied, "applied");
			if (!applied) {
				std::cout << "[procedural] apply_error " << applyError.ToStdString(wxConvUTF8) << std::endl;
				continue;
			}
			const uint64_t after = RegionHash(map, x0, y0, 7, side, side);
			const auto generatedBorders = Borders(map, x0, y0, 7, side, side);
			Memory("after_apply");
			start = Clock::now();
			const bool undone = editor->actionQueue->undo();
			const double undoMs = Ms(start);
			const uint64_t afterUndo = RegionHash(map, x0, y0, 7, side, side);
			start = Clock::now();
			const bool redone = editor->actionQueue->redo();
			const double redoMs = Ms(start);
			const uint64_t afterRedo = RegionHash(map, x0, y0, 7, side, side);
			std::cout << "[procedural] size " << side << "x" << side << " at " << x0 << "," << y0 << ",7 generate_ms=" << generateMs << " apply_ms=" << applyMs << " undo_ms=" << undoMs << " redo_ms=" << redoMs
					  << " changed_tiles=" << report.changedTiles << " plan_hash=" << std::hex << plan.stableHash << std::dec << " trees=" << plan.statistics.decorationTiles << std::endl;
			PrintBorders(("generated-" + std::to_string(side)).c_str(), generatedBorders);
			check(after != before, "apply_changed_map");
			check(undone && afterUndo == before, "undo_restores_exactly");
			check(redone && afterRedo == after, "redo_restores_exactly");
			if (side == 256) {
				SavePng(map, x0, y0, 7, side, side, outDir / "generated-256.png");
				kept = std::tuple { x0, y0, after };
			} else {
				if (side == 512) {
					SavePng(map, x0, y0, 7, side, side, outDir / "generated-512.png");
				}
				editor->actionQueue->undo();
				check(RegionHash(map, x0, y0, 7, side, side) == before, "final_undo_restores");
			}
			Memory("after_undo_redo");
		}

		// 3. Cancellation: stop a 1024 x 1024 generation shortly after it starts.
		{
			int x0 = 0;
			int y0 = 0;
			if (FindEmptyRegion(map, 1024, 7, x0, y0)) {
				const auto request = SurfaceRequest(map, x0, y0, 7, 1024, style, 77, ProceduralMap::ReplacementMode::EmptyTilesOnly);
				const uint64_t before = RegionHash(map, x0, y0, 7, 1024, 1024);
				std::string outcome = "completed";
				std::jthread worker([&request, &outcome](std::stop_token stop) {
					try {
						(void)ProceduralMap::Generate(request, stop);
					} catch (const std::exception& exception) {
						outcome = exception.what();
					}
				});
				std::this_thread::sleep_for(std::chrono::milliseconds(30));
				start = Clock::now();
				worker.request_stop();
				worker.join();
				std::cout << "[procedural] cancel outcome='" << outcome << "' stop_latency_ms=" << Ms(start) << std::endl;
				check(outcome.find("cancelled") != std::string::npos, "cancel_stops_generation");
				check(RegionHash(map, x0, y0, 7, 1024, 1024) == before, "cancel_leaves_map_unchanged");
			}
		}

		// 4. Protected content: replace terrain over an area with houses/spawns/NPCs.
		{
			int px = -1;
			int py = -1;
			for (int y = 64; y + 64 < map.getHeight() && px < 0; y += 8) {
				for (int x = 64; x + 64 < map.getWidth(); x += 8) {
					const Tile* tile = map.getTile(x, y, 7);
					if (tile && (tile->isHouseTile() || tile->spawn || tile->creature)) {
						px = x - 64;
						py = y - 64;
						break;
					}
				}
			}
			if (px >= 0) {
				auto request = SurfaceRequest(map, px, py, 7, 128, style, 31337, ProceduralMap::ReplacementMode::ReplaceTerrainAndBorders);
				const auto plan = ProceduralMap::Generate(request);
				const uint64_t before = RegionHash(map, px, py, 7, 128, 128);
				const uint64_t protectedBefore = RegionHash(map, px, py, 7, 128, 128, true);
				wxString applyError;
				ProceduralMap::ApplyReport report;
				const bool applied = ProceduralMap::ApplyProceduralPlan(*editor, plan, brushes, applyError, &report);
				const uint64_t protectedAfter = RegionHash(map, px, py, 7, 128, 128, true);
				std::cout << "[procedural] protected area at " << px << "," << py << ",7 protected_tiles=" << plan.statistics.protectedTiles << " changed_tiles=" << report.changedTiles << " applied=" << applied << " " << applyError.ToStdString(wxConvUTF8) << std::endl;
				check(applied && protectedAfter == protectedBefore, "protected_content_untouched");
				if (applied) {
					// A refused apply commits nothing, so there is nothing of it to undo.
					editor->actionQueue->undo();
					check(RegionHash(map, px, py, 7, 128, 128) == before, "protected_area_undo_restores");
				}
			} else {
				std::cout << "[procedural] protected area: none found on floor 7" << std::endl;
			}
		}

		// 5. Save and reopen with the 256 x 256 result applied.
		if (kept) {
			const auto [x0, y0, expected] = *kept;
			const FileName saved(wxString((outDir / "procedural-roundtrip.otbm").wstring()));
			start = Clock::now();
			const bool savedOk = editor->saveMap(saved, false);
			std::cout << "[procedural] save_ms=" << Ms(start) << std::endl;
			check(savedOk, "saved_copy");
			const auto tiles = map.getTileCount();
			start = Clock::now();
			Editor reopened(clipboard, saved, EditorClientVersionPolicy::KeepLoadedWorkspace);
			std::cout << "[procedural] reopen_ms=" << Ms(start) << " tiles=" << reopened.map.getTileCount() << " expected=" << tiles << std::endl;
			check(reopened.map.getTileCount() == tiles, "reopen_tile_count");
			check(RegionHash(reopened.map, x0, y0, 7, 256, 256) == expected, "reopen_region_identical");
		}

		editor.reset();
		g_gui.DrainEditorDisposals();
		Memory("after_close");
		std::cout << "[procedural] failures=" << failures << std::endl;
		return failures == 0 ? 0 : 1;
	} catch (const std::exception& exception) {
		std::cerr << "[procedural] failure=" << exception.what() << std::endl;
		return 1;
	}

	// Learns ground brushes and borders from the map of the loaded workspace and
	// writes them as a materials file (see materials_learning.h).
	inline int LearnMaterials(const FileName& mapFile, const wxString& outFile) try {
		wxString error;
		wxArrayString warnings;
		if (!g_gui.LoadWorkspace(error, warnings)) {
			std::cerr << "[materials] workspace_error=" << error.ToStdString(wxConvUTF8) << std::endl;
			return 1;
		}
		size_t groundBrushes = 0;
		for (const auto& [name, brush] : g_brushes.getMap()) {
			groundBrushes += brush && brush->isGround() ? 1 : 0;
		}
		std::cout << "[materials] loaded_ground_brushes=" << groundBrushes << " workspace_warnings=" << warnings.size() << std::endl;
		for (const auto& warning : warnings) {
			std::cout << "[materials] warning " << warning.ToStdString(wxConvUTF8) << std::endl;
		}
		CopyBuffer clipboard;
		auto editor = std::make_unique<Editor>(clipboard, mapFile, EditorClientVersionPolicy::KeepLoadedWorkspace);
		const auto start = Clock::now();
		MaterialsLearning::Result result;
		std::string learnError;
		if (!MaterialsLearning::Learn(editor->map, {}, result, learnError)) {
			std::cerr << "[materials] error=" << learnError << std::endl;
			return 1;
		}
		std::cout << "[materials] tiles=" << result.tilesScanned << " families=" << result.families << " brushes=" << result.brushes << " borders=" << result.borders << " ms=" << Ms(start) << std::endl;
		for (const auto& rule : result.rules) {
			std::cout << "[materials] rule '" << rule.owner << "' over '" << rule.target << "' border=" << rule.borderId << " pieces=" << rule.pieces << " votes=" << rule.observations << std::endl;
		}
		for (const auto& note : result.notes) {
			std::cout << "[materials] note " << note << std::endl;
		}
		std::ofstream out(PathEncoding::FromUtf8(outFile.ToStdString(wxConvUTF8)), std::ios::binary | std::ios::trunc);
		out << result.xml;
		if (!out) {
			std::cerr << "[materials] could not write the output file" << std::endl;
			return 1;
		}
		return 0;
	} catch (const std::exception& exception) {
		std::cerr << "[materials] exception=" << exception.what() << std::endl;
		return 1;
	}

} // namespace ProceduralAudit

#endif
