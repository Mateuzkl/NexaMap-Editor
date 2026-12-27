// SPDX-License-Identifier: GPL-3.0-or-later
//////////////////////////////////////////////////////////////////////
// Applies a ProceduralMap::GenerationPlan to an open map with workspace
// brushes, as one BatchAction (one Undo step). Shared by the Procedural Map
// Generator window and the MCP procedural tools, so both write through the
// same protection, revalidation and rollback rules.
//////////////////////////////////////////////////////////////////////

#ifndef NEXAMAP_PROCEDURAL_MAP_APPLY_H_
#define NEXAMAP_PROCEDURAL_MAP_APPLY_H_

#include "procedural_map_generator.h"
#include "procedural/nexamap_procedural_bridge.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include <wx/string.h>

class Editor;
class Map;
class Tile;
class Brush;
class GroundBrush;
class WallBrush;
class DoodadBrush;

namespace ProceduralMap {

	struct ProtectionSummary {
		size_t tiles = 0;
		size_t houses = 0;
		size_t doors = 0;
		size_t teleports = 0;
		size_t depots = 0;
		size_t spawns = 0;
		size_t creatures = 0;
		size_t waypointsOrTowns = 0;
		size_t uniqueOrActionItems = 0;
		size_t customizedItems = 0;
		size_t containers = 0;
		size_t zonesOrFlags = 0;
	};

	struct ApplyImpactSummary {
		size_t eligibleTiles = 0;
		size_t skippedProtectedTiles = 0;
		size_t skippedByPolicyTiles = 0;
		size_t groundsReplaced = 0;
		size_t bordersRemoved = 0;
		size_t wallsRemoved = 0;
		size_t objectsRemoved = 0;
		size_t blockingObjectsRemoved = 0;
		size_t objectsPreserved = 0;
	};

	// Brushes of the active workspace, so ServerID/ClientID mapping and borders stay
	// the workspace's own. A material role takes a GroundBrush or, when the
	// workspace defines none (custom clients without materials), a ground item
	// mapped by hand: its RAWBrush, placed without borders because none are defined
	// for it. A vegetation role takes a DoodadBrush or a non-ground item.
	struct ProceduralBrushes {
		std::array<Brush*, static_cast<size_t>(MaterialRole::Count)> grounds {};
		WallBrush* wall = nullptr;
		Brush* decoration = nullptr; // any decoration without a more specific brush
		Brush* tree = nullptr;
		Brush* bush = nullptr;
		Brush* stone = nullptr;
		DoodadBrush* transition = nullptr;

		[[nodiscard]] Brush* ground(MaterialRole role) const noexcept;
		// The brush for a planned decoration: the tree, bush or stone brush when the
		// cell carries that kind and the brush is set, else the general decoration.
		[[nodiscard]] Brush* decorationFor(uint16_t features) const noexcept;
	};

	// A GroundBrush, or the RAWBrush of a ground item.
	[[nodiscard]] bool IsProceduralGroundBrush(const Brush* brush);
	// A DoodadBrush with single objects, or the RAWBrush of a non-ground item.
	[[nodiscard]] bool IsProceduralDecorationBrush(const Brush* brush);
	// "item:<id>" for an item brush, else the brush name; FindProceduralBrush reads both.
	[[nodiscard]] std::string ProceduralBrushKey(const Brush* brush);
	// The loaded brush for "item:<id>", a learned "item <name>" material (through
	// `learned`'s item IDs) or a brush name; nullptr when the workspace has none.
	[[nodiscard]] Brush* FindProceduralBrush(const std::string& key, const LearnedStyle* learned = nullptr);

	struct ApplyReport {
		size_t changedTiles = 0;
	};

	[[nodiscard]] uint64_t MixApplyHash(uint64_t value) noexcept;
	[[nodiscard]] uint64_t PositionKey(int x, int y, int z) noexcept;

	// Houses, house exits, spawns, creatures/NPCs, waypoints, towns, zones, map
	// flags, teleports, depots, doors, items with an action or unique ID, items
	// with custom attributes and non-empty containers.
	bool IsProtectedTile(const Tile* tile, ProtectionSummary* summary = nullptr);
	[[nodiscard]] bool IsApplyEligible(const GenerationPlan& plan, const GeneratedCell& cell, const Tile* tile);
	[[nodiscard]] ApplyImpactSummary ComputeApplyImpact(Editor& editor, const GenerationPlan& plan);
	// Marks every allowed cell of the request whose map tile is protected.
	void BuildProtectedMask(const Map& map, GenerationRequest& request);

	bool ValidateProceduralBrushes(const GenerationPlan& plan, const ProceduralBrushes& brushes, std::vector<ValidationIssue>& issues);
	// The map and the workspace as they are now, against the ones the plan was made
	// for: bounds inside the map, no protected content added since the preview,
	// every brush still loaded by the active workspace. Refuses with an issue.
	bool RevalidateBeforeApply(Editor& editor, const GenerationPlan& plan, const ProceduralBrushes& brushes, std::vector<ValidationIssue>& issues);
	// All or nothing: on any failure every committed phase is rolled back and
	// `error` says why; on success the change is one entry in the Undo history.
	// `recordAsMcpAction` files the Undo entry as an MCP edit (ACTION_MCP).
	bool ApplyProceduralPlan(Editor& editor, const GenerationPlan& plan, const ProceduralBrushes& brushes, wxString& error, ApplyReport* report = nullptr, bool recordAsMcpAction = false);

	// Reads one rectangle of one floor (main thread) as a style-learning sample:
	// ground brush names and tile traits only. Fails above 512 x 512 or off floor 0-7.
	bool ReadLearningRegion(const Map& map, int x0, int y0, int z, int width, int height, LearningRegion& region, std::string& error);

} // namespace ProceduralMap

#endif
