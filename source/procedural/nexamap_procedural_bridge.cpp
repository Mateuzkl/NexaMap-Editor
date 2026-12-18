// SPDX-License-Identifier: GPL-3.0-or-later
// NexaMap adapter of the procedural core adapted from rme-procedural-generator
// by Sorky96 (https://github.com/Sorky96/rme-procedural-generator). See
// docs/procedural/CREDITS.md.

#include "procedural/nexamap_procedural_bridge.h"

#include "procedural/core/decoration.h"
#include "procedural/core/doodad_class.h"
#include "procedural/core/semantic_map.h"
#include "procedural/core/style_learning.h"
#include "procedural/core/style_profile.h"
#include "procedural/core/surface.h"

#include <algorithm>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>

namespace ProceduralMap {

	namespace core = rme::procedural;

	static_assert(LearnHasGround == core::bit(core::Trait::HasGround));
	static_assert(LearnBlocking == core::bit(core::Trait::Blocking));
	static_assert(LearnWall == core::bit(core::Trait::Wall));
	static_assert(LearnDoor == core::bit(core::Trait::Door));
	static_assert(LearnTable == core::bit(core::Trait::Table));
	static_assert(LearnCarpet == core::bit(core::Trait::Carpet));
	static_assert(LearnBorder == core::bit(core::Trait::Border));
	static_assert(LearnFloorChange == core::bit(core::Trait::FloorChange));
	static_assert(LearnTeleport == core::bit(core::Trait::Teleport));
	static_assert(LearnDoodad == core::bit(core::Trait::Doodad));
	static_assert(LearnUnknown == core::bit(core::Trait::Unknown));
	static_assert(LearnPresent == core::bit(core::Trait::Present));
	static_assert(LearnTree == core::bit(core::Trait::TreeDoodad));
	static_assert(LearnBush == core::bit(core::Trait::BushDoodad));
	static_assert(LearnStone == core::bit(core::Trait::StoneDoodad));
	static_assert(LearnOptionalBorder == core::bit(core::Trait::OptionalBorder));
	static_assert(static_cast<size_t>(LearnedKind::NoGround) + 1 == core::styleKindCount);

	namespace {

		const char* SurfaceErrorText(core::SurfaceError error) noexcept {
			switch (error) {
				case core::SurfaceError::InvalidRegion:
					return "The area is outside the map or empty.";
				case core::SurfaceError::InvalidParameters:
					return "A Surface engine setting is out of range.";
				case core::SurfaceError::InvalidMask:
					return "The selection mask does not match the area.";
				case core::SurfaceError::NoWritableCells:
					return "No editable cell remains in the area.";
				case core::SurfaceError::CellLimit:
				case core::SurfaceError::OutputLimit:
				case core::SurfaceError::WorkingLimit:
				case core::SurfaceError::SizeOverflow:
					return "The area exceeds the Surface engine memory budget; select a smaller area.";
				case core::SurfaceError::Cancelled:
					return "Generation cancelled.";
				case core::SurfaceError::AllocationFailed:
					return "Not enough memory for the Surface engine.";
			}
			return "The Surface engine refused the request.";
		}

		uint64_t FloorSeed(uint64_t seed, int z) noexcept {
			uint64_t value = seed + 0x9E3779B97F4A7C15ULL * static_cast<uint64_t>(z + 1);
			value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ULL;
			value = (value ^ (value >> 27)) * 0x94D049BB133111EBULL;
			return value ^ (value >> 31);
		}

		core::SurfaceTuning TuningOf(const SurfaceStyle& style) noexcept {
			core::SurfaceTuning tuning;
			tuning.featureSize = style.featureSize;
			tuning.lakePermille = style.lakePermille;
			tuning.riverCount = style.riverCount;
			tuning.shoreWidth = style.shoreWidth;
			tuning.rockPermille = style.rockPermille;
			tuning.dirtPermille = style.dirtPermille;
			tuning.meander = style.meander;
			tuning.islandPermille = style.islandPermille;
			tuning.cleanEdges = style.cleanEdges;
			tuning.dirtSize = style.dirtSize;
			tuning.pathLength = style.pathLength;
			tuning.buildingDensity = style.buildingDensity;
			tuning.ruinPercent = style.ruinPercent;
			tuning.campCount = style.campCount;
			tuning.fordLength = style.fordLength;
			// Cave entrances need a second floor and a cave layout the NexaMap plan
			// does not carry; storeys and dungeons likewise. They stay off.
			tuning.caveEntrances = 0;
			tuning.buildingStoreys = false;
			tuning.buildingDungeons = false;
			return tuning;
		}

		core::DecorTuning DecorOf(const SurfaceStyle& style) noexcept {
			core::DecorTuning decor;
			decor.treeScalePermille = style.treeScalePermille;
			decor.waterTreePermille = style.waterTreePermille;
			decor.bushPermille = style.bushPermille;
			decor.waterBushPermille = style.waterBushPermille;
			decor.dirtStonePermille = style.dirtStonePermille;
			decor.rockStonePermille = style.rockStonePermille;
			decor.clumpPermille = style.clumpPermille;
			return decor;
		}

		GeneratedCell& CellOf(GenerationPlan& plan, int x, int y, int z) {
			const auto& request = plan.request;
			const size_t index = (static_cast<size_t>(z - request.minZ) * static_cast<size_t>(request.height()) + static_cast<size_t>(y - request.minY)) * static_cast<size_t>(request.width()) + static_cast<size_t>(x - request.minX);
			return plan.cells.at(index);
		}

		void ApplySurfaceFloor(GenerationPlan& plan, int z, const core::SurfaceGrid& grid, const core::DecorGrid* decor) {
			const auto& request = plan.request;
			const uint32_t width = grid.region.width;
			const uint32_t height = grid.region.height;
			const auto listed = [&](const std::vector<uint32_t>& cells) {
				std::vector<uint8_t> flags(grid.cells.size(), 0);
				for (uint32_t cell : cells) {
					if (cell < flags.size()) {
						flags[cell] = 1;
					}
				}
				return flags;
			};
			const auto doors = listed(grid.doors);
			const auto gaps = listed(grid.gaps);
			const auto sites = listed(grid.sites);
			const auto fires = listed(grid.fires);
			const auto bare = listed(grid.bare);
			const auto strewn = listed(grid.strewn);
			const auto kindAt = [&](int64_t cx, int64_t cy) {
				if (cx < 0 || cy < 0 || cx >= width || cy >= height) {
					return core::SurfaceKind::Preserve;
				}
				return grid.cells[static_cast<size_t>(cy) * width + static_cast<size_t>(cx)];
			};
			for (uint32_t cy = 0; cy < height; ++cy) {
				for (uint32_t cx = 0; cx < width; ++cx) {
					const size_t index = static_cast<size_t>(cy) * width + cx;
					const int x = request.minX + static_cast<int>(cx);
					const int y = request.minY + static_cast<int>(cy);
					GeneratedCell& cell = CellOf(plan, x, y, z);
					cell.features = FeatureNone;
					if (!request.isAllowed(x, y, z)) {
						cell.material = MaterialRole::None;
						cell.walkable = false;
						continue;
					}
					const core::SurfaceKind kind = grid.cells[index];
					switch (kind) {
						case core::SurfaceKind::Preserve:
							cell.material = MaterialRole::None;
							cell.walkable = false;
							break;
						case core::SurfaceKind::Grass:
							cell.material = strewn[index] ? MaterialRole::Path : MaterialRole::Base;
							cell.walkable = true;
							break;
						case core::SurfaceKind::Dirt:
							cell.material = strewn[index] ? MaterialRole::Path : MaterialRole::Secondary;
							cell.walkable = true;
							break;
						case core::SurfaceKind::Rock:
							cell.material = MaterialRole::Rock;
							cell.walkable = false;
							break;
						case core::SurfaceKind::Shore:
							cell.material = MaterialRole::Accent;
							cell.walkable = true;
							break;
						case core::SurfaceKind::Lake:
						case core::SurfaceKind::River:
							cell.material = MaterialRole::Water;
							cell.walkable = false;
							break;
						case core::SurfaceKind::Path:
						case core::SurfaceKind::Bridge:
							cell.material = MaterialRole::Path;
							cell.walkable = true;
							break;
						case core::SurfaceKind::Floor: {
							cell.material = bare[index] ? MaterialRole::Base : MaterialRole::Path;
							cell.walkable = true;
							// The foundation outline carries the walls (8-neighbourhood, so
							// corners close); doors and ruin gaps stay open.
							bool outline = false;
							for (int dy = -1; dy <= 1 && !outline; ++dy) {
								for (int dx = -1; dx <= 1 && !outline; ++dx) {
									outline = (dx != 0 || dy != 0) && kindAt(static_cast<int64_t>(cx) + dx, static_cast<int64_t>(cy) + dy) != core::SurfaceKind::Floor;
								}
							}
							if (doors[index]) {
								cell.features |= FeatureEntrance;
							} else if (outline && !gaps[index]) {
								cell.features |= FeatureWall;
								cell.walkable = false;
							}
							break;
						}
					}
					if (cell.material == MaterialRole::None) {
						continue;
					}
					if (sites[index] || fires[index]) {
						cell.features |= FeaturePointOfInterest;
					}
					if (decor && (cell.features & FeatureWall) == 0 && index < decor->cells.size()) {
						switch (decor->cells[index]) {
							case core::DecorKind::Tree:
								cell.features |= FeatureDecoration | FeatureTree;
								break;
							case core::DecorKind::Bush:
								cell.features |= FeatureDecoration | FeatureBush;
								break;
							case core::DecorKind::Stone:
								cell.features |= FeatureDecoration | FeatureStone;
								break;
							case core::DecorKind::None:
								break;
						}
					}
				}
			}
		}

	} // namespace

	void GenerateSurfaceTerrain(GenerationPlan& plan, std::stop_token stopToken) {
		const auto& request = plan.request;
		const uint32_t width = static_cast<uint32_t>(request.width());
		const uint32_t height = static_cast<uint32_t>(request.height());
		const size_t floorCells = static_cast<size_t>(width) * height;
		const core::MapExtent extent { static_cast<uint32_t>(request.maxX) + 1, static_cast<uint32_t>(request.maxY) + 1, 16 };
		// The plan itself is bounded by MaximumPlanCells; the core's own working
		// memory is bounded per floor.
		const core::SurfaceBudget budget { floorCells, uint64_t { 1 } << 30, sizeof(void*) >= 8 ? (uint64_t { 3 } << 30) : (uint64_t { 1 } << 29) };
		std::vector<uint8_t> mask(floorCells, 0);
		std::vector<uint8_t> protection(floorCells, 0);
		size_t generatedFloors = 0;
		for (int z = request.minZ; z <= request.maxZ; ++z) {
			bool any = false;
			for (uint32_t cy = 0; cy < height; ++cy) {
				for (uint32_t cx = 0; cx < width; ++cx) {
					const int x = request.minX + static_cast<int>(cx);
					const int y = request.minY + static_cast<int>(cy);
					const size_t index = static_cast<size_t>(cy) * width + cx;
					mask[index] = request.isSelected(x, y, z) ? 1 : 0;
					protection[index] = request.isProtected(x, y, z) ? 1 : 0;
					any = any || request.isAllowed(x, y, z);
				}
			}
			if (!any) {
				continue;
			}
			core::SurfaceConfig config;
			config.region = { request.minX, request.minY, z, width, height };
			config.seed = FloorSeed(request.seed, z);
			config.tuning = TuningOf(request.surface);
			if (auto checked = core::validateSurface(config, extent, budget, mask, protection, stopToken); !checked) {
				throw std::runtime_error(SurfaceErrorText(checked.error()));
			}
			auto grid = core::generateSurface(config, extent, budget, mask, protection, stopToken);
			if (!grid) {
				throw std::runtime_error(SurfaceErrorText(grid.error()));
			}
			std::optional<core::DecorGrid> decor;
			if (request.surface.vegetation) {
				auto generated = core::generateDecoration(*grid, config.seed, DecorOf(request.surface), stopToken);
				if (!generated) {
					throw std::runtime_error(SurfaceErrorText(generated.error()));
				}
				decor = std::move(*generated);
			}
			if (stopToken.stop_requested()) {
				throw std::runtime_error("Generation cancelled.");
			}
			ApplySurfaceFloor(plan, z, *grid, decor ? &*decor : nullptr);
			++generatedFloors;
		}
		plan.issues.push_back({ IssueSeverity::Information, "Surface engine (rme-procedural-generator core by Sorky96) generated " + std::to_string(generatedFloors) + " floor(s)." + (request.surface.learned ? " Settings were learned from a map region." : "") });
	}

	const char* LearnedKindName(LearnedKind kind) noexcept {
		return core::styleKindName(static_cast<core::StyleKind>(kind));
	}

	LearnedKind ClassifyGroundName(const std::string& name) {
		const std::string keys[] { name };
		const auto mapping = core::proposeKeyMap(keys, core::defaultKeyRules());
		return mapping.empty() ? LearnedKind::Unmapped : static_cast<LearnedKind>(mapping.front().kind);
	}

	uint8_t ClassifyDoodadName(std::string_view name) noexcept {
		return static_cast<uint8_t>(core::classifyDoodadBrush(name));
	}

	bool LearnSurfaceStyle(const LearningRegion& region, bool permission, std::stop_token stop, LearnedStyle& learned, std::string& error) try {
		learned = {};
		if (!permission) {
			error = "Confirm that you may use this map as a style source before learning from it.";
			return false;
		}
		if (region.z < 0 || region.z > 7 || region.width <= 0 || region.height <= 0 || region.width > MaximumLearningSide || region.height > MaximumLearningSide) {
			error = "Choose a surface floor 0-7 and a rectangle up to 512 x 512.";
			return false;
		}
		const size_t cells = static_cast<size_t>(region.width) * static_cast<size_t>(region.height);
		if (region.ground.size() != cells || region.traits.size() != cells || region.groundNames.empty() || !region.groundNames.front().empty() || region.groundNames.size() > std::numeric_limits<uint16_t>::max()) {
			error = "The learning sample is malformed.";
			return false;
		}
		const core::FloorBounds bounds { region.z, region.x0, region.y0, region.width, region.height };
		auto created = core::SemanticMap::create(std::span(&bounds, 1), core::SemanticBudget { cells });
		if (!created) {
			error = "The learning area is too large.";
			return false;
		}
		core::SemanticMap map = std::move(*created);
		std::vector<uint16_t> keyOf(region.groundNames.size(), core::noGroundKey);
		for (size_t index = 1; index < region.groundNames.size(); ++index) {
			auto key = map.internGroundKey(region.groundNames[index]);
			if (!key) {
				error = "The learning area uses too many different grounds.";
				return false;
			}
			keyOf[index] = *key;
		}
		std::vector<uint64_t> tilesPerKey(map.groundKeys().size(), 0);
		for (int cy = 0; cy < region.height; ++cy) {
			for (int cx = 0; cx < region.width; ++cx) {
				const size_t index = static_cast<size_t>(cy) * static_cast<size_t>(region.width) + static_cast<size_t>(cx);
				const uint32_t traits = region.traits[index];
				if (traits == 0) {
					continue;
				}
				const uint16_t local = region.ground[index];
				if (local >= keyOf.size()) {
					error = "The learning sample is malformed.";
					return false;
				}
				const uint16_t key = keyOf[local];
				++tilesPerKey[key];
				if (!map.set(region.x0 + cx, region.y0 + cy, region.z, key, traits)) {
					error = "The learning sample is malformed.";
					return false;
				}
			}
			if (stop.stop_requested()) {
				error = "Analysis cancelled.";
				return false;
			}
		}

		auto mapping = core::proposeKeyMap(map.groundKeys(), core::defaultKeyRules());
		core::promoteMainLand(mapping, map);
		std::vector<core::GroundDoodadItems> doodads;
		doodads.reserve(region.doodads.size());
		for (const auto& entry : region.doodads) {
			if (entry.ground >= keyOf.size() || entry.brush.empty()) {
				continue;
			}
			doodads.push_back({ keyOf[entry.ground], entry.brush, entry.items });
		}
		auto sample = core::inspectLearningSample(map, mapping, doodads, true, stop);
		if (!sample) {
			error = sample.error();
			return false;
		}
		learned.presentTiles = sample->present;
		learned.recognizedTiles = sample->recognized;
		for (size_t key = 0; key < mapping.size() && key < tilesPerKey.size(); ++key) {
			if (mapping[key].key.empty()) {
				continue;
			}
			learned.grounds.push_back({ mapping[key].key, static_cast<LearnedKind>(mapping[key].kind), tilesPerKey[key] });
		}
		std::sort(learned.grounds.begin(), learned.grounds.end(), [](const auto& lhs, const auto& rhs) { return lhs.tiles != rhs.tiles ? lhs.tiles > rhs.tiles : lhs.name < rhs.name; });
		uint64_t natural = 0;
		for (size_t kind = 0; kind < core::naturalKindCount; ++kind) {
			natural += sample->stats.kindTiles[kind];
		}
		for (size_t kind = 0; kind < core::naturalKindCount; ++kind) {
			learned.sharePermille[kind] = natural ? static_cast<uint32_t>((sample->stats.kindTiles[kind] * 1000 + natural / 2) / natural) : 0;
		}
		if (sample->recognized < static_cast<uint64_t>(MinimumLearningTiles) || sample->recognized * 2 < sample->present) {
			error = "Too few tiles of the region have a recognised natural ground (grass, dirt, rock, sand, water): " + std::to_string(sample->recognized) + " of " + std::to_string(sample->present) + ". Select a larger natural area, or map the unrecognised grounds by hand in Materials.";
			return false;
		}
		auto profile = core::fitLearningSample(*sample, mapping, region.client.empty() ? std::string("nexamap-workspace") : region.client, "workspace", "workspace", stop);
		if (!profile) {
			error = profile.error();
			return false;
		}
		if (!profile->tuning) {
			error = "The region has no natural neighbour pairs to learn from.";
			return false;
		}
		const auto& tuning = *profile->tuning;
		SurfaceStyle& style = learned.style;
		style.featureSize = tuning.featureSize;
		style.lakePermille = tuning.lakePermille;
		style.riverCount = tuning.riverCount;
		style.shoreWidth = tuning.shoreWidth;
		style.rockPermille = tuning.rockPermille;
		style.dirtPermille = tuning.dirtPermille;
		style.meander = tuning.meander;
		style.islandPermille = tuning.islandPermille;
		style.cleanEdges = tuning.cleanEdges;
		style.dirtSize = tuning.dirtSize;
		if (profile->decorTuning) {
			const auto& decor = *profile->decorTuning;
			style.treeScalePermille = decor.treeScalePermille;
			style.waterTreePermille = decor.waterTreePermille;
			style.bushPermille = decor.bushPermille;
			style.waterBushPermille = decor.waterBushPermille;
			style.dirtStonePermille = decor.dirtStonePermille;
			style.rockStonePermille = decor.rockStonePermille;
			style.clumpPermille = decor.clumpPermille;
		}
		style.vegetation = true;
		style.learned = true;
		learned.grassBrush = profile->palette[static_cast<size_t>(core::StyleKind::Grass)];
		learned.dirtBrush = profile->palette[static_cast<size_t>(core::StyleKind::Dirt)];
		learned.rockBrush = profile->palette[static_cast<size_t>(core::StyleKind::Rock)];
		learned.shoreBrush = profile->palette[static_cast<size_t>(core::StyleKind::Shore)];
		learned.waterBrush = profile->palette[static_cast<size_t>(core::StyleKind::Water)];
		learned.treeBrush = profile->decorPalette[0];
		learned.bushBrush = profile->decorPalette[1];
		learned.stoneBrush = profile->decorPalette[2];
		// The core only names brushes. A client without materials has none, so the
		// item used most for each kind is named instead and mapped back to its ID.
		std::array<std::string*, 5> kindBrush { &learned.grassBrush, &learned.dirtBrush, &learned.rockBrush, &learned.shoreBrush, &learned.waterBrush };
		std::array<uint64_t, 5> bestTiles {};
		for (const auto& ground : learned.grounds) {
			const auto kind = static_cast<size_t>(ground.kind);
			if (kind < kindBrush.size() && ground.name.starts_with("item ") && region.itemIds.contains(ground.name) && (kindBrush[kind]->empty() || bestTiles[kind] > 0) && ground.tiles > bestTiles[kind]) {
				*kindBrush[kind] = ground.name;
				bestTiles[kind] = ground.tiles;
			}
		}
		std::array<std::string*, 3> decorBrush { &learned.treeBrush, &learned.bushBrush, &learned.stoneBrush };
		std::array<std::map<std::string, uint64_t, std::less<>>, 3> decorItems;
		for (const auto& doodad : region.doodads) {
			const uint8_t kind = ClassifyDoodadName(doodad.brush);
			if (kind != 0 && doodad.brush.starts_with("item ") && region.itemIds.contains(doodad.brush)) {
				decorItems[kind - 1][doodad.brush] += doodad.items;
			}
		}
		for (size_t kind = 0; kind < decorBrush.size(); ++kind) {
			uint64_t best = 0;
			for (const auto& [name, items] : decorItems[kind]) {
				if (decorBrush[kind]->empty() || best > 0) {
					if (items > best) {
						*decorBrush[kind] = name;
						best = items;
					}
				}
			}
		}
		for (std::string* name : { &learned.grassBrush, &learned.dirtBrush, &learned.rockBrush, &learned.shoreBrush, &learned.waterBrush, &learned.treeBrush, &learned.bushBrush, &learned.stoneBrush }) {
			if (const auto it = region.itemIds.find(*name); it != region.itemIds.end()) {
				learned.itemIds.insert(*it);
			} else if (name->starts_with("item ")) {
				name->clear(); // an item without a known ID cannot be placed
			}
		}
		return true;
	} catch (const std::bad_alloc&) {
		error = "Not enough memory to learn from the region.";
		return false;
	}

} // namespace ProceduralMap
