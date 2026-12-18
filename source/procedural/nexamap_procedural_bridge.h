// SPDX-License-Identifier: GPL-3.0-or-later
//////////////////////////////////////////////////////////////////////
// NexaMap side of the procedural core adapted from rme-procedural-generator
// (Sorky96, https://github.com/Sorky96/rme-procedural-generator). The core is
// C++23 and editor-free; this header stays C++20 and editor-free too, so the
// wxWidgets window, the MCP tools and the tests share one engine.
//
// Only brush names and tile traits cross into the core: never item IDs, so the
// workspace's ServerID/ClientID mapping and 32-bit IDs are not narrowed.
//////////////////////////////////////////////////////////////////////

#ifndef NEXAMAP_PROCEDURAL_BRIDGE_H_
#define NEXAMAP_PROCEDURAL_BRIDGE_H_

#include "procedural_map_generator.h"

#include <array>
#include <map>
#include <cstdint>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace ProceduralMap {

	// Same values as rme::procedural::Trait (checked by static_assert in the bridge).
	enum LearningTrait : uint32_t {
		LearnHasGround = 1u << 0,
		LearnBlocking = 1u << 1,
		LearnWall = 1u << 4,
		LearnDoor = 1u << 5,
		LearnTable = 1u << 6,
		LearnCarpet = 1u << 7,
		LearnBorder = 1u << 8,
		LearnFloorChange = 1u << 9,
		LearnTeleport = 1u << 10,
		LearnDoodad = 1u << 13,
		LearnUnknown = 1u << 15,
		LearnPresent = 1u << 16, // the tile exists
		LearnTree = 1u << 17,
		LearnBush = 1u << 18,
		LearnStone = 1u << 19,
		LearnOptionalBorder = 1u << 20,
	};

	inline constexpr int MaximumLearningSide = 512;
	inline constexpr int MinimumLearningTiles = 1024;

	// One rectangle of one surface floor (0..7), row-major.
	struct LearningRegion {
		int x0 = 0;
		int y0 = 0;
		int z = 7;
		int width = 0;
		int height = 0;
		// Ground of each cell: index into groundNames. Index 0 is "no ground".
		// A ground placed with a ground brush is named by the brush; one without a
		// brush by "item <name>", so it can still be classified.
		std::vector<std::string> groundNames { std::string {} };
		std::vector<uint16_t> ground;
		// LearningTrait bits per cell; 0 = no tile.
		std::vector<uint32_t> traits;

		struct DoodadItems {
			uint16_t ground = 0;
			std::string brush;
			uint64_t items = 0;
		};
		// Stacked doodad items by ground and doodad brush name.
		std::vector<DoodadItems> doodads;
		std::string client; // workspace client label, kept in the profile only
		// Ground or doodad named "item <name>" (no brush) -> the item ID it was
		// placed with most, so a learned material can be mapped back to an item.
		std::map<std::string, uint32_t, std::less<>> itemIds;
	};

	enum class LearnedKind : uint8_t {
		Grass,
		Dirt,
		Rock,
		Shore,
		Water,
		Other,
		Unmapped,
		NoGround,
	};

	struct LearnedGround {
		std::string name;
		LearnedKind kind = LearnedKind::Unmapped;
		uint64_t tiles = 0;
	};

	struct LearnedStyle {
		SurfaceStyle style;
		// Workspace brush names the region used most per kind; empty = none clearly.
		// Without a brush of that kind, the ground or doodad item used most for it,
		// named "item <name>" (see itemIds).
		std::string grassBrush, dirtBrush, rockBrush, shoreBrush, waterBrush;
		std::string treeBrush, bushBrush, stoneBrush;
		std::vector<LearnedGround> grounds;
		uint64_t presentTiles = 0;
		uint64_t recognizedTiles = 0;
		// Proportions of the region, permille of its natural tiles.
		std::array<uint32_t, 5> sharePermille {}; // grass, dirt, rock, shore, water
		// Item ID of each "item <name>" material above (from the learning region).
		std::map<std::string, uint32_t, std::less<>> itemIds;
	};

	const char* LearnedKindName(LearnedKind kind) noexcept;
	// How style learning reads a ground brush (or "item <name>") name.
	LearnedKind ClassifyGroundName(const std::string& name);
	// 0 none, 1 tree, 2 bush, 3 stone; by the words of a doodad brush name.
	uint8_t ClassifyDoodadName(std::string_view name) noexcept;

	// Fits the Surface engine to the region: statistics only (shares, neighbour
	// pairs, patch scales, vegetation rates), never tiles, so a generated area
	// does not copy the source map. Runs on a worker thread; `permission` is the
	// user's confirmation that they may use the map as a style source.
	bool LearnSurfaceStyle(const LearningRegion& region, bool permission, std::stop_token stop, LearnedStyle& learned, std::string& error);

} // namespace ProceduralMap

#endif
