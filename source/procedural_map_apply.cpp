// SPDX-License-Identifier: GPL-3.0-or-later
#include "main.h"

#include "procedural_map_apply.h"

#include "action.h"
#include "brush.h"
#include "common.h"
#include "complexitem.h"
#include "doodad_brush.h"
#include "editor.h"
#include "ground_brush.h"
#include "items.h"
#include "map.h"
#include "raw_brush.h"
#include "tile.h"
#include "wall_brush.h"

#include <algorithm>
#include <limits>
#include <map>
#include <string>
#include <utility>
#include <memory>
#include <set>
#include <tuple>
#include <unordered_set>

namespace ProceduralMap {

	uint64_t MixApplyHash(uint64_t value) noexcept {
		value += 0x9E3779B97F4A7C15ULL;
		value = (value ^ (value >> 30)) * 0xBF58476D1CE4E5B9ULL;
		value = (value ^ (value >> 27)) * 0x94D049BB133111EBULL;
		return value ^ (value >> 31);
	}

	uint64_t PositionKey(int x, int y, int z) noexcept {
		return (static_cast<uint64_t>(static_cast<uint16_t>(x)) << 24) | (static_cast<uint64_t>(static_cast<uint16_t>(y)) << 8) | static_cast<uint8_t>(z);
	}

	static void InspectProtectedItem(const Item* item, bool& protectedTile, ProtectionSummary* summary) {
		if (!item) {
			return;
		}
		if (dynamic_cast<const Teleport*>(item)) {
			protectedTile = true;
			if (summary) {
				++summary->teleports;
			}
		}
		if (dynamic_cast<const Depot*>(item)) {
			protectedTile = true;
			if (summary) {
				++summary->depots;
			}
		}
		if (item->isDoor()) {
			protectedTile = true;
			if (summary) {
				++summary->doors;
			}
		}
		if (item->getUniqueID() != 0 || item->getActionID() != 0) {
			protectedTile = true;
			if (summary) {
				++summary->uniqueOrActionItems;
			}
		}
		if (item->isComplex()) {
			protectedTile = true;
			if (summary) {
				++summary->customizedItems;
			}
		}
		if (const auto* container = dynamic_cast<const Container*>(item); container && container->getItemCount() != 0) {
			protectedTile = true;
			if (summary) {
				++summary->containers;
			}
		}
	}

	bool IsProtectedTile(const Tile* tile, ProtectionSummary* summary) {
		if (!tile) {
			return false;
		}
		bool protectedTile = false;
		if (tile->isHouseTile() || tile->isHouseExit()) {
			protectedTile = true;
			if (summary) {
				++summary->houses;
			}
		}
		if (tile->spawn || (tile->getLocation() && tile->getLocation()->getSpawnCount() != 0)) {
			protectedTile = true;
			if (summary) {
				++summary->spawns;
			}
		}
		if (tile->creature) {
			protectedTile = true;
			if (summary) {
				++summary->creatures;
			}
		}
		if (tile->getLocation() && (tile->getLocation()->getWaypointCount() != 0 || tile->getLocation()->getTownCount() != 0)) {
			protectedTile = true;
			if (summary) {
				++summary->waypointsOrTowns;
			}
		}
		if (tile->getMapFlags() != 0 || tile->hasZone()) {
			protectedTile = true;
			if (summary) {
				++summary->zonesOrFlags;
			}
		}
		InspectProtectedItem(tile->ground, protectedTile, summary);
		for (const auto* item : tile->items) {
			InspectProtectedItem(item, protectedTile, summary);
		}
		if (protectedTile && summary) {
			++summary->tiles;
		}
		return protectedTile;
	}

	static bool IsProtectedItem(const Item* item) {
		bool protectedItem = false;
		InspectProtectedItem(item, protectedItem, nullptr);
		return protectedItem;
	}

	static bool UsesSmartLayerReplacement(ReplacementMode mode) noexcept {
		return mode == ReplacementMode::ReplaceTerrainAndBorders || mode == ReplacementMode::BlendWithExisting;
	}

	static bool RequiresClearSurface(const GeneratedCell& cell) noexcept {
		constexpr uint16_t clearFeatures = FeatureWall | FeatureDecoration | FeatureTransition | FeaturePointOfInterest;
		return !cell.walkable || cell.material == MaterialRole::Path || cell.material == MaterialRole::Water || cell.material == MaterialRole::Rock || (cell.features & clearFeatures) != 0;
	}

	static bool ShouldRemoveExistingItem(const Item* item, const GeneratedCell& cell, ReplacementMode mode) {
		if (!item || IsProtectedItem(item)) {
			return false;
		}
		if (mode == ReplacementMode::ReplaceEverything) {
			return true;
		}
		if (!UsesSmartLayerReplacement(mode)) {
			return false;
		}
		// Borders and walls are generated layers and must never survive a new
		// terrain topology. Other unprotected objects are removed only where the
		// plan needs a clear path, liquid/rock, wall, transition, POI or doodad.
		return item->isBorder() || item->isWall() || item->isBlocking() || RequiresClearSurface(cell);
	}

	bool IsApplyEligible(const GenerationPlan& plan, const GeneratedCell& cell, const Tile* tile) {
		if (cell.material == MaterialRole::None || IsProtectedTile(tile)) {
			return false;
		}
		if (plan.request.replacementMode == ReplacementMode::EmptyTilesOnly && tile && !tile->empty()) {
			return false;
		}
		if (plan.request.replacementMode == ReplacementMode::BlendWithExisting) {
			const uint64_t roll = MixApplyHash(plan.request.seed ^ PositionKey(cell.x, cell.y, cell.z)) % 255U;
			if (roll >= cell.blendWeight) {
				return false;
			}
		}
		return true;
	}

	ApplyImpactSummary ComputeApplyImpact(Editor& editor, const GenerationPlan& plan) {
		ApplyImpactSummary impact;
		impact.skippedProtectedTiles = plan.statistics.protectedTiles;
		for (const auto& cell : plan.cells) {
			if (cell.material == MaterialRole::None) {
				continue;
			}
			const Tile* tile = editor.map.getTile(cell.x, cell.y, cell.z);
			if (!IsApplyEligible(plan, cell, tile)) {
				if (IsProtectedTile(tile)) {
					++impact.skippedProtectedTiles;
				} else {
					++impact.skippedByPolicyTiles;
				}
				continue;
			}
			++impact.eligibleTiles;
			if (!tile) {
				continue;
			}
			if (tile->ground) {
				++impact.groundsReplaced;
			}
			for (const Item* item : tile->items) {
				if (!ShouldRemoveExistingItem(item, cell, plan.request.replacementMode)) {
					++impact.objectsPreserved;
					continue;
				}
				if (item->isBorder()) {
					++impact.bordersRemoved;
				} else if (item->isWall()) {
					++impact.wallsRemoved;
				} else {
					++impact.objectsRemoved;
				}
				if (item->isBlocking()) {
					++impact.blockingObjectsRemoved;
				}
			}
		}
		return impact;
	}

	static void RemoveConflictingItems(Tile& tile, const GeneratedCell& cell, ReplacementMode mode) {
		for (auto iterator = tile.items.begin(); iterator != tile.items.end();) {
			Item* item = *iterator;
			if (ShouldRemoveExistingItem(item, cell, mode)) {
				delete item;
				iterator = tile.items.erase(iterator);
			} else {
				++iterator;
			}
		}
	}

	bool ApplyProceduralPlan(Editor& editor, const GenerationPlan& plan, const ProceduralBrushes& brushes, wxString& error, ApplyReport* report, bool recordAsMcpAction) {
		std::unique_ptr<BatchAction> batch;
		try {
			std::vector<ValidationIssue> materialIssues;
			if (!ValidateProceduralBrushes(plan, brushes, materialIssues) || !RevalidateBeforeApply(editor, plan, brushes, materialIssues)) {
				error = wxstr(materialIssues.front().message);
				return false;
			}

			batch.reset(editor.actionQueue->createBatch(recordAsMcpAction ? ACTION_MCP : ACTION_GENERATE_AREA));
			std::vector<const GeneratedCell*> affected;
			affected.reserve(plan.cells.size());
			for (const auto& cell : plan.cells) {
				Tile* oldTile = editor.map.getTile(cell.x, cell.y, cell.z);
				if (IsApplyEligible(plan, cell, oldTile)) {
					affected.push_back(&cell);
				}
			}
			if (affected.empty()) {
				error = "No eligible tile remains after replacement policy and protected-content checks.";
				return false;
			}

			ScopedRandomSeed deterministicBrushRandom(plan.request.seed);
			auto groundAction = std::unique_ptr<Action>(editor.actionQueue->createAction(batch.get()));
			for (const auto* cell : affected) {
				const Position position(cell->x, cell->y, cell->z);
				TileLocation* location = editor.map.createTileL(position);
				Tile* oldTile = location->get();
				const bool wasSelected = oldTile && oldTile->isSelected();
				std::unique_ptr<Tile> newTile;
				if (oldTile && plan.request.replacementMode != ReplacementMode::ReplaceEverything) {
					newTile.reset(oldTile->deepCopy(editor.map));
				} else {
					newTile.reset(editor.map.allocator(location));
				}
				delete newTile->ground;
				newTile->ground = nullptr;
				if (plan.request.replacementMode != ReplacementMode::ReplaceEverything) {
					RemoveConflictingItems(*newTile, *cell, plan.request.replacementMode);
				}
				Brush* ground = brushes.ground(cell->material);
				if (!ground) {
					throw std::runtime_error(std::string("Missing ground brush for ") + MaterialRoleName(cell->material) + ".");
				}
				ground->draw(&editor.map, newTile.get(), nullptr);
				if (!newTile->ground) {
					throw std::runtime_error(std::string("The selected ground '") + ground->getName() + "' did not create a valid ground item.");
				}
				if (wasSelected) {
					newTile->select();
				}
				newTile->update();
				groundAction->addChange(newd Change(newTile.release()));
			}
			batch->addAndCommitAction(groundAction.release());

			const bool updateBorders = plan.request.replacementMode != ReplacementMode::ReplaceGroundOnly;
			if (updateBorders) {
				auto borderAction = std::unique_ptr<Action>(editor.actionQueue->createAction(batch.get()));
				for (const auto* cell : affected) {
					Tile* current = editor.map.getTile(cell->x, cell->y, cell->z);
					if (!current) {
						continue;
					}
					auto newTile = std::unique_ptr<Tile>(current->deepCopy(editor.map));
					newTile->cleanBorders();
					newTile->borderize(&editor.map);
					newTile->update();
					borderAction->addChange(newd Change(newTile.release()));
				}
				batch->addAndCommitAction(borderAction.release());
			}

			const bool addObjects = plan.request.replacementMode != ReplacementMode::ReplaceGroundOnly;
			if (addObjects) {
				if (WallBrush* wall = brushes.wall) {
					auto wallAction = std::unique_ptr<Action>(editor.actionQueue->createAction(batch.get()));
					for (const auto* cell : affected) {
						if ((cell->features & FeatureWall) == 0) {
							continue;
						}
						Tile* current = editor.map.getTile(cell->x, cell->y, cell->z);
						if (!current) {
							continue;
						}
						auto newTile = std::unique_ptr<Tile>(current->deepCopy(editor.map));
						newTile->cleanWalls();
						wall->draw(&editor.map, newTile.get(), nullptr);
						if (!newTile->hasWall()) {
							throw std::runtime_error(std::string("The selected wall brush '") + wall->getName() + "' did not create a valid wall item.");
						}
						newTile->update();
						wallAction->addChange(newd Change(newTile.release()));
					}
					batch->addAndCommitAction(wallAction.release());
					auto wallizeAction = std::unique_ptr<Action>(editor.actionQueue->createAction(batch.get()));
					for (const auto* cell : affected) {
						if ((cell->features & FeatureWall) == 0) {
							continue;
						}
						Tile* current = editor.map.getTile(cell->x, cell->y, cell->z);
						if (!current || !current->hasWall()) {
							continue;
						}
						auto newTile = std::unique_ptr<Tile>(current->deepCopy(editor.map));
						newTile->wallize(&editor.map);
						newTile->update();
						wallizeAction->addChange(newd Change(newTile.release()));
					}
					batch->addAndCommitAction(wallizeAction.release());
				}

				auto objectAction = std::unique_ptr<Action>(editor.actionQueue->createAction(batch.get()));

				DoodadBrush* transition = brushes.transition;
				std::set<std::tuple<int, int, int>> objectBorderPositions;
				std::unordered_set<uint64_t> affectedPositions;
				affectedPositions.reserve(affected.size());
				for (const auto* cell : affected) {
					affectedPositions.insert(PositionKey(cell->x, cell->y, cell->z));
				}
				for (const auto* cell : affected) {
					Brush* brush = (cell->features & FeatureTransition) != 0 ? transition : brushes.decorationFor(cell->features);
					if (!brush) {
						continue;
					}
					DoodadBrush* doodad = brush->asDoodad();
					Tile* current = editor.map.getTile(cell->x, cell->y, cell->z);
					if (!current || (current->isBlocking() && !(doodad && doodad->placeOnBlocking()))) {
						continue;
					}
					auto newTile = std::unique_ptr<Tile>(current->deepCopy(editor.map));
					const int before = newTile->size();
					const uint32_t beforeGround = newTile->ground ? newTile->ground->getID() : 0;
					if (doodad) {
						int variation = static_cast<int>(MixApplyHash(plan.request.seed ^ PositionKey(cell->x, cell->y, cell->z) ^ 0xD00DULL) % static_cast<uint64_t>(std::max(1, doodad->getMaxVariation())));
						doodad->draw(&editor.map, newTile.get(), &variation);
					} else {
						// An item mapped by hand: RAWBrush reads its parameter as "keep the
						// items of the same stack order", which the tile's other items need.
						bool keepStack = true;
						brush->draw(&editor.map, newTile.get(), &keepStack);
					}
					const uint32_t afterGround = newTile->ground ? newTile->ground->getID() : 0;
					if (newTile->size() == before && beforeGround == afterGround) {
						throw std::runtime_error(std::string("The selected decoration '") + brush->getName() + "' did not create an item.");
					}
					newTile->update();
					objectAction->addChange(newd Change(newTile.release()));
					if (updateBorders && doodad && doodad->doNewBorders()) {
						for (int offsetY = -1; offsetY <= 1; ++offsetY) {
							for (int offsetX = -1; offsetX <= 1; ++offsetX) {
								const int x = cell->x + offsetX;
								const int y = cell->y + offsetY;
								if (plan.request.isAllowed(x, y, cell->z) && affectedPositions.contains(PositionKey(x, y, cell->z))) {
									objectBorderPositions.emplace(x, y, cell->z);
								}
							}
						}
					}
				}
				batch->addAndCommitAction(objectAction.release());
				if (!objectBorderPositions.empty()) {
					auto objectBorderAction = std::unique_ptr<Action>(editor.actionQueue->createAction(batch.get()));
					for (const auto& [x, y, z] : objectBorderPositions) {
						Tile* current = editor.map.getTile(x, y, z);
						if (!current) {
							continue;
						}
						auto newTile = std::unique_ptr<Tile>(current->deepCopy(editor.map));
						newTile->borderize(&editor.map);
						newTile->wallize(&editor.map);
						newTile->update();
						objectBorderAction->addChange(newd Change(newTile.release()));
					}
					batch->addAndCommitAction(objectBorderAction.release());
				}
			}

			if (batch->size() == 0) {
				error = "The plan did not produce any map change.";
				return false;
			}
			if (report) {
				report->changedTiles = affected.size();
			}
			editor.actionQueue->addBatch(batch.release());
			return true;
		} catch (const std::bad_alloc&) {
			if (batch) {
				batch->rollback();
			}
			error = "Not enough memory to apply the generated area. All committed phases were rolled back.";
		} catch (const std::exception& exception) {
			if (batch) {
				batch->rollback();
			}
			error = wxString::FromUTF8(exception.what()) + " All committed phases were rolled back.";
		} catch (...) {
			if (batch) {
				batch->rollback();
			}
			error = "Unexpected apply failure. All committed phases were rolled back.";
		}
		return false;
	}

	Brush* ProceduralBrushes::ground(MaterialRole role) const noexcept {
		const auto index = static_cast<size_t>(role);
		return index < grounds.size() ? grounds[index] : nullptr;
	}

	Brush* ProceduralBrushes::decorationFor(uint16_t features) const noexcept {
		if ((features & FeatureTree) != 0 && tree) {
			return tree;
		}
		if ((features & FeatureBush) != 0 && bush) {
			return bush;
		}
		if ((features & FeatureStone) != 0 && stone) {
			return stone;
		}
		return (features & (FeatureDecoration | FeatureTree | FeatureBush | FeatureStone)) != 0 ? decoration : nullptr;
	}

	bool IsProceduralGroundBrush(const Brush* brush) {
		if (!brush) {
			return false;
		}
		if (brush->isGround()) {
			return true;
		}
		if (!brush->isRaw()) {
			return false;
		}
		const uint32_t id = static_cast<const RAWBrush*>(brush)->getItemID();
		return g_items.typeExists(id) && g_items[id].isGroundTile();
	}

	bool IsProceduralDecorationBrush(const Brush* brush) {
		if (!brush) {
			return false;
		}
		if (brush->isDoodad()) {
			return const_cast<Brush*>(brush)->asDoodad()->hasSingleObjects(0);
		}
		if (!brush->isRaw()) {
			return false;
		}
		const uint32_t id = static_cast<const RAWBrush*>(brush)->getItemID();
		return g_items.typeExists(id) && !g_items[id].isGroundTile();
	}

	std::string ProceduralBrushKey(const Brush* brush) {
		if (!brush) {
			return {};
		}
		if (brush->isRaw()) {
			return "item:" + std::to_string(static_cast<const RAWBrush*>(brush)->getItemID());
		}
		return brush->getName();
	}

	Brush* FindProceduralBrush(const std::string& key, const LearnedStyle* learned) {
		if (key.empty()) {
			return nullptr;
		}
		const auto rawOf = [](uint64_t id) -> Brush* {
			if (id == 0 || id > std::numeric_limits<uint32_t>::max() || !g_items.typeExists(static_cast<uint32_t>(id))) {
				return nullptr;
			}
			return g_items[static_cast<uint32_t>(id)].raw_brush;
		};
		if (key.starts_with("item:")) {
			const std::string digits = key.substr(5);
			if (digits.empty() || digits.size() > 10 || !std::all_of(digits.begin(), digits.end(), [](char c) { return c >= '0' && c <= '9'; })) {
				return nullptr;
			}
			return rawOf(std::stoull(digits));
		}
		if (learned && key.starts_with("item ")) {
			const auto it = learned->itemIds.find(key);
			return it == learned->itemIds.end() ? nullptr : rawOf(it->second);
		}
		return g_brushes.getBrush(key);
	}

	void BuildProtectedMask(const Map& map, GenerationRequest& request) {
		request.protectedCells.assign(request.cellCount(), uint8_t { 0 });
		const size_t width = static_cast<size_t>(request.width());
		const size_t height = static_cast<size_t>(request.height());
		for (int z = request.minZ; z <= request.maxZ; ++z) {
			for (int y = request.minY; y <= request.maxY; ++y) {
				for (int x = request.minX; x <= request.maxX; ++x) {
					const size_t index = (static_cast<size_t>(z - request.minZ) * height + static_cast<size_t>(y - request.minY)) * width + static_cast<size_t>(x - request.minX);
					if (request.isSelected(x, y, z) && IsProtectedTile(map.getTile(x, y, z))) {
						request.protectedCells[index] = 1;
					}
				}
			}
		}
	}

	bool ValidateProceduralBrushes(const GenerationPlan& plan, const ProceduralBrushes& brushes, std::vector<ValidationIssue>& issues) {
		std::array<bool, static_cast<size_t>(MaterialRole::Count)> usedRoles {};
		const bool appliesObjects = plan.request.replacementMode != ReplacementMode::ReplaceGroundOnly;
		bool needsWall = false;
		bool missingDecoration = false;
		bool needsTransition = false;
		for (const auto& cell : plan.cells) {
			if (cell.material != MaterialRole::None) {
				usedRoles[static_cast<size_t>(cell.material)] = true;
			}
			if (!appliesObjects) {
				continue;
			}
			needsWall = needsWall || (cell.features & FeatureWall) != 0;
			needsTransition = needsTransition || (cell.features & FeatureTransition) != 0;
			const bool decorated = (cell.features & (FeatureDecoration | FeatureTree | FeatureBush | FeatureStone)) != 0;
			missingDecoration = missingDecoration || (decorated && (cell.features & FeatureTransition) == 0 && !brushes.decorationFor(cell.features));
		}
		for (size_t role = static_cast<size_t>(MaterialRole::Base); role < usedRoles.size(); ++role) {
			if (usedRoles[role] && !brushes.ground(static_cast<MaterialRole>(role))) {
				issues.push_back({ IssueSeverity::Error, std::string("Select an active-client ground brush, or map a ground item, for the ") + MaterialRoleName(static_cast<MaterialRole>(role)) + " material role." });
			}
		}
		if (needsWall && !brushes.wall) {
			issues.push_back({ IssueSeverity::Error, "The plan contains walls, but no active-client WallBrush is selected." });
		}
		if (missingDecoration) {
			issues.push_back({ IssueSeverity::Error, "The plan contains decorations, but no active-client DoodadBrush or item is selected for them." });
		}
		if (needsTransition && !brushes.transition) {
			issues.push_back({ IssueSeverity::Error, "The multi-floor plan requires an explicitly selected stair/ramp/transition DoodadBrush." });
		}
		return std::none_of(issues.begin(), issues.end(), [](const auto& issue) { return issue.severity == IssueSeverity::Error; });
	}

	bool RevalidateBeforeApply(Editor& editor, const GenerationPlan& plan, const ProceduralBrushes& brushes, std::vector<ValidationIssue>& issues) {
		const size_t before = issues.size();
		if (plan.hasErrors()) {
			issues.push_back({ IssueSeverity::Error, "The plan has validation errors; generate a new preview." });
		}
		const auto& request = plan.request;
		if (request.minX < 0 || request.minY < 0 || request.maxX >= editor.map.getWidth() || request.maxY >= editor.map.getHeight() || request.minZ < 0 || request.maxZ > MAP_MAX_LAYER) {
			issues.push_back({ IssueSeverity::Error, "The plan area is no longer inside the open map." });
		}
		if (plan.cells.size() != request.cellCount()) {
			issues.push_back({ IssueSeverity::Error, "The plan does not cover its own area; generate a new preview." });
		}
		if (issues.size() == before) {
			// Content that must be kept (houses, spawns, NPCs, teleports, AID/UID...)
			// may have been placed after the preview. The plan was made around the old
			// protected cells, so it is refused instead of planting terrain over it.
			GenerationRequest current = request;
			BuildProtectedMask(editor.map, current);
			if (current.protectedCells != request.protectedCells) {
				issues.push_back({ IssueSeverity::Error, "Protected map content changed inside the area after the preview; generate a new preview." });
			}
		}
		const auto loaded = [](const Brush* brush) {
			return !brush || FindProceduralBrush(ProceduralBrushKey(brush)) == brush;
		};
		bool brushesLoaded = loaded(brushes.wall) && loaded(brushes.decoration) && loaded(brushes.tree) && loaded(brushes.bush) && loaded(brushes.stone) && loaded(brushes.transition);
		for (const Brush* ground : brushes.grounds) {
			brushesLoaded = brushesLoaded && loaded(ground) && (!ground || IsProceduralGroundBrush(ground));
		}
		for (const Brush* decoration : { brushes.decoration, brushes.tree, brushes.bush, brushes.stone }) {
			brushesLoaded = brushesLoaded && (!decoration || IsProceduralDecorationBrush(decoration));
		}
		if (!brushesLoaded) {
			issues.push_back({ IssueSeverity::Error, "A selected brush is no longer loaded by the active workspace; reopen the generator." });
		}
		return issues.size() == before;
	}

	bool ReadLearningRegion(const Map& map, int x0, int y0, int z, int width, int height, LearningRegion& region, std::string& error) try {
		region = {};
		if (z < 0 || z > 7 || width <= 0 || height <= 0 || width > MaximumLearningSide || height > MaximumLearningSide) {
			error = "Choose a surface floor 0-7 and a rectangle up to 512 x 512 to learn from.";
			return false;
		}
		if (x0 < 0 || y0 < 0 || x0 + width > map.getWidth() || y0 + height > map.getHeight()) {
			error = "The learning rectangle is outside the open map.";
			return false;
		}
		region.x0 = x0;
		region.y0 = y0;
		region.z = z;
		region.width = width;
		region.height = height;
		const size_t cells = static_cast<size_t>(width) * static_cast<size_t>(height);
		region.ground.assign(cells, 0);
		region.traits.assign(cells, 0);
		std::map<std::string, uint16_t, std::less<>> groundIndex;
		std::map<std::pair<uint16_t, std::string>, uint64_t> doodads;
		// Uses of each item ID behind an "item <name>" ground or doodad.
		std::map<std::pair<std::string, uint32_t>, uint64_t> itemUses;
		for (int dy = 0; dy < height; ++dy) {
			for (int dx = 0; dx < width; ++dx) {
				const Tile* tile = map.getTile(x0 + dx, y0 + dy, z);
				if (!tile) {
					continue;
				}
				const size_t cell = static_cast<size_t>(dy) * static_cast<size_t>(width) + static_cast<size_t>(dx);
				uint32_t traits = LearnPresent;
				uint16_t ground = 0;
				if (tile->hasOptionalBorder()) {
					traits |= LearnOptionalBorder;
				}
				const auto itemTraits = [](const Item& item) {
					uint32_t bits = item.isBlocking() ? LearnBlocking : 0u;
					const ItemType& type = g_items[item.getID()];
					if (type.isFloorChange()) {
						bits |= LearnFloorChange;
					}
					if (type.isTeleport()) {
						bits |= LearnTeleport;
					}
					return bits;
				};
				if (tile->ground) {
					traits |= LearnHasGround | itemTraits(*tile->ground);
					// Named by the ground brush; a ground placed without one by its item
					// name, so it can still be classified (and mapped by hand).
					const GroundBrush* brush = tile->ground->getGroundBrush();
					std::string name = brush ? brush->getName() : "item " + tile->ground->getName() + (tile->ground->isBlocking() ? " (unpassable)" : "");
					if (name == "item ") {
						traits |= LearnUnknown;
					} else {
						auto [entry, added] = groundIndex.try_emplace(name, static_cast<uint16_t>(region.groundNames.size()));
						if (added) {
							if (region.groundNames.size() >= std::numeric_limits<uint16_t>::max()) {
								error = "The learning area uses too many different grounds.";
								return false;
							}
							region.groundNames.push_back(std::move(name));
						}
						ground = entry->second;
						if (!brush) {
							++itemUses[{ region.groundNames[ground], tile->ground->getID() }];
						}
					}
				}
				for (const Item* item : tile->items) {
					if (!item) {
						continue;
					}
					traits |= itemTraits(*item);
					if (item->isDoor()) {
						traits |= LearnDoor;
						continue;
					}
					if (item->isWall() && item->isBlocking()) {
						traits |= LearnWall;
						continue;
					}
					if (item->isCarpet()) {
						traits |= LearnCarpet;
						continue;
					}
					if (item->isTable()) {
						traits |= LearnTable;
						continue;
					}
					if (item->isBorder()) {
						traits |= LearnBorder;
						continue;
					}
					const Brush* doodad = item->getDoodadBrush();
					uint8_t kind = 0;
					std::string doodadName;
					if (doodad) {
						kind = ClassifyDoodadName(doodad->getName()) != 0 ? ClassifyDoodadName(doodad->getName()) : ClassifyDoodadName(item->getName());
						doodadName = doodad->getName();
					} else {
						// Without doodad brushes (custom clients without materials) only items
						// named as a tree, bush or stone count, as "item <name>".
						kind = ClassifyDoodadName(item->getName());
						if (kind == 0) {
							continue;
						}
						doodadName = "item " + item->getName();
						++itemUses[{ doodadName, item->getID() }];
					}
					traits |= LearnDoodad;
					traits |= kind == 1 ? LearnTree : kind == 2 ? LearnBush
						: kind == 3								? LearnStone
																: 0u;
					++doodads[{ ground, std::move(doodadName) }];
				}
				region.ground[cell] = ground;
				region.traits[cell] = traits;
			}
		}
		// The item ID used most per name; the smaller ID on a tie.
		std::map<std::string, uint64_t, std::less<>> bestUses;
		for (const auto& [key, uses] : itemUses) {
			auto [best, added] = bestUses.try_emplace(key.first, uses);
			if (added || uses > best->second) {
				best->second = uses;
				region.itemIds[key.first] = key.second;
			}
		}
		region.doodads.reserve(doodads.size());
		for (const auto& [key, items] : doodads) {
			region.doodads.push_back({ key.first, key.second, items });
		}
		return true;
	} catch (const std::bad_alloc&) {
		error = "Not enough memory to read the learning area.";
		return false;
	}

} // namespace ProceduralMap
