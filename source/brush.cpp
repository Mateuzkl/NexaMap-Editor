//////////////////////////////////////////////////////////////////////
// This file is part of Remere's Map Editor
//////////////////////////////////////////////////////////////////////
// Remere's Map Editor is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// Remere's Map Editor is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program. If not, see <http://www.gnu.org/licenses/>.
//////////////////////////////////////////////////////////////////////

#include "main.h"

#include "brush.h"
#include "carpet_brush.h"
#include "doodad_brush.h"
#include "ground_brush.h"
#include "house_brush.h"
#include "house_exit_brush.h"
#include "spawn_brush.h"
#include "table_brush.h"
#include "wall_brush.h"
#include "waypoint_brush.h"
#include "zone_brush.h"

#include "settings.h"

#include "sprites.h"

#include "item.h"
#include "complexitem.h"
#include "map.h"

#include "gui.h"

Brushes g_brushes;

Brushes::Brushes() {
	////
}

Brushes::~Brushes() {
	////
}

void Brushes::clear() {
	for (const auto& brushEntry : brushes) {
		delete brushEntry.second;
	}
	brushes.clear();

	for (auto borderEntry : borders) {
		delete borderEntry.second;
	}
	borders.clear();
}

void Brushes::swap(Brushes& other) noexcept {
	brushes.swap(other.brushes);
	borders.swap(other.borders);
}

void Brushes::init() {
	addBrush(g_gui.optional_brush = newd OptionalBorderBrush());
	addBrush(g_gui.eraser = newd EraserBrush());
	addBrush(g_gui.spawn_brush = newd SpawnBrush());
	addBrush(g_gui.normal_door_brush = newd DoorBrush(WALL_DOOR_NORMAL));
	addBrush(g_gui.locked_door_brush = newd DoorBrush(WALL_DOOR_LOCKED));
	addBrush(g_gui.magic_door_brush = newd DoorBrush(WALL_DOOR_MAGIC));
	addBrush(g_gui.quest_door_brush = newd DoorBrush(WALL_DOOR_QUEST));
	addBrush(g_gui.hatch_door_brush = newd DoorBrush(WALL_HATCH_WINDOW));
	addBrush(g_gui.archway_door_brush = newd DoorBrush(WALL_ARCHWAY));
	addBrush(g_gui.normal_door_alt_brush = newd DoorBrush(WALL_DOOR_NORMAL_ALT));
	addBrush(g_gui.window_door_brush = newd DoorBrush(WALL_WINDOW));
	addBrush(g_gui.house_brush = newd HouseBrush());
	addBrush(g_gui.house_exit_brush = newd HouseExitBrush());
	addBrush(g_gui.waypoint_brush = newd WaypointBrush());

	addBrush(g_gui.pz_brush = newd FlagBrush(TILESTATE_PROTECTIONZONE));
	addBrush(g_gui.rook_brush = newd FlagBrush(TILESTATE_NOPVP));
	addBrush(g_gui.nolog_brush = newd FlagBrush(TILESTATE_NOLOGOUT));
	addBrush(g_gui.pvp_brush = newd FlagBrush(TILESTATE_PVPZONE));
	addBrush(g_gui.zone_brush = newd ZoneBrush());

	GroundBrush::init();
	WallBrush::init();
	TableBrush::init();
	CarpetBrush::init();
}

namespace {
	// Brush-owned ItemType state written by the brush loaders. A rejected load
	// restores it so no item keeps flags from a brush that was not accepted.
	struct ItemBrushState {
		ItemType* item;
		Brush* brush;
		Brush* doodadBrush;
		ItemGroup_t group;
		uint32_t groundEquivalent;
		uint32_t borderGroup;
		BorderType borderAlignment;
		bool hasEquivalent;
		bool wallHateMe;
		bool alwaysOnBottom;
		bool isBorder;
		bool isOptionalBorder;
		bool isWall;
		bool isBrushDoor;
		bool isOpen;
		bool isLocked;
		bool isTable;
		bool isCarpet;
	};

	std::vector<ItemBrushState> CaptureReferencedItems(pugi::xml_node node) {
		std::vector<ItemBrushState> states;
		std::unordered_set<uint32_t> seen;
		std::vector<pugi::xml_node> pending { node };
		while (!pending.empty()) {
			const pugi::xml_node current = pending.back();
			pending.pop_back();
			for (const pugi::xml_attribute attribute : current.attributes()) {
				const long long value = attribute.as_llong(0);
				if (value <= 0 || value > std::numeric_limits<uint32_t>::max()) {
					continue;
				}
				const uint32_t id = static_cast<uint32_t>(value);
				if (!g_items.typeExists(id) || !seen.insert(id).second) {
					continue;
				}
				ItemType& item = g_items[id];
				states.push_back({ &item, item.brush, item.doodad_brush, item.group, item.ground_equivalent, item.border_group, item.border_alignment, item.has_equivalent, item.wall_hate_me, item.alwaysOnBottom, item.isBorder, item.isOptionalBorder, item.isWall, item.isBrushDoor, item.isOpen, item.isLocked, item.isTable, item.isCarpet });
			}
			for (pugi::xml_node child = current.first_child(); child; child = child.next_sibling()) {
				pending.push_back(child);
			}
		}
		return states;
	}

	void RestoreReferencedItems(const std::vector<ItemBrushState>& states) {
		for (const ItemBrushState& state : states) {
			ItemType& item = *state.item;
			item.brush = state.brush;
			item.doodad_brush = state.doodadBrush;
			item.group = state.group;
			item.ground_equivalent = state.groundEquivalent;
			item.border_group = state.borderGroup;
			item.border_alignment = state.borderAlignment;
			item.has_equivalent = state.hasEquivalent;
			item.wall_hate_me = state.wallHateMe;
			item.alwaysOnBottom = state.alwaysOnBottom;
			item.isBorder = state.isBorder;
			item.isOptionalBorder = state.isOptionalBorder;
			item.isWall = state.isWall;
			item.isBrushDoor = state.isBrushDoor;
			item.isOpen = state.isOpen;
			item.isLocked = state.isLocked;
			item.isTable = state.isTable;
			item.isCarpet = state.isCarpet;
		}
	}
}

bool Brushes::unserializeBrush(pugi::xml_node node, wxArrayString& warnings) {
	pugi::xml_attribute attribute;
	if (!(attribute = node.attribute("name"))) {
		warnings.push_back("Brush node without name.");
		return false;
	}

	const std::string& brushName = attribute.as_string();
	if (brushName == "all" || brushName == "none") {
		warnings.push_back(wxString("Using reserved brushname \"") << wxstr(brushName) << "\".");
		return false;
	}

	Brush* brush = getBrush(brushName);
	std::unique_ptr<Brush> newBrush;
	if (!brush) {
		if (!(attribute = node.attribute("type"))) {
			warnings.push_back("Couldn't read brush type");
			return false;
		}

		const std::string brushType = attribute.as_string();
		if (brushType == "border" || brushType == "ground") {
			brush = newd GroundBrush();
		} else if (brushType == "wall") {
			brush = newd WallBrush();
		} else if (brushType == "wall decoration") {
			brush = newd WallDecorationBrush();
		} else if (brushType == "carpet") {
			brush = newd CarpetBrush();
		} else if (brushType == "table") {
			brush = newd TableBrush();
		} else if (brushType == "doodad") {
			brush = newd DoodadBrush();
		} else {
			warnings.push_back(wxString("Unknown brush type ") << wxstr(brushType));
			return false;
		}

		ASSERT(brush);
		newBrush.reset(brush);
		brush->setName(brushName);
	}

	if (!node.first_child()) {
		if (newBrush) {
			brushes.emplace(brushName, newBrush.get());
			newBrush.release();
		}
		return true;
	}

	wxArrayString subWarnings;
	const std::vector<ItemBrushState> referencedItems = CaptureReferencedItems(node);
	const bool loaded = brush->load(node, subWarnings);

	if (!subWarnings.empty()) {
		warnings.push_back(wxString("Errors while loading brush \"") << wxstr(brush->getName()) << "\"");
		warnings.insert(warnings.end(), subWarnings.begin(), subWarnings.end());
	}

	if (!loaded) {
		RestoreReferencedItems(referencedItems);
		if (newBrush) {
			g_items.forEachItemType([brush](ItemType& item) {
				if (item.brush == brush) {
					item.brush = nullptr;
				}
				if (item.doodad_brush == brush) {
					item.doodad_brush = nullptr;
				}
			});
		}
		return false;
	}

	if (newBrush) {
		brushes.emplace(brushName, newBrush.get());
		newBrush.release();
	}
	return true;
}

bool Brushes::unserializeBorder(pugi::xml_node node, wxArrayString& warnings) {
	pugi::xml_attribute attribute = node.attribute("id");
	if (!attribute) {
		warnings.push_back("Couldn't read border id node");
		return false;
	}

	uint32_t id = attribute.as_uint();
	if (id == 0 || borders.count(id) != 0) {
		warnings.push_back("Border ID " + std::to_string(id) + " already exists");
		return false;
	}

	std::unique_ptr<AutoBorder> border(newd AutoBorder(id));
	if (!border->load(node, warnings)) {
		return false;
	}
	borders.emplace(id, border.get());
	border.release();
	return true;
}

void Brushes::addBrush(Brush* brush) {
	brushes.insert(std::make_pair(brush->getName(), brush));
}

Brush* Brushes::getBrush(const std::string& name) const {
	auto it = brushes.find(name);
	if (it != brushes.end()) {
		return it->second;
	}
	return nullptr;
}

// Brush
uint32_t Brush::id_counter = 0;
Brush::Brush() :
	id(++id_counter), visible(false), usesCollection(false) {
	////
}

Brush::~Brush() {
	////
}

// TerrainBrush
TerrainBrush::TerrainBrush() :
	look_id(0), hate_friends(false) {
	////
}

TerrainBrush::~TerrainBrush() {
	////
}

bool TerrainBrush::friendOf(TerrainBrush* other) {
	uint32_t borderID = other->getID();
	for (uint32_t friendId : friends) {
		if (friendId == borderID) {
			// printf("%s is friend of %s\n", getName().c_str(), other->getName().c_str());
			return !hate_friends;
		} else if (friendId == 0xFFFFFFFF) {
			// printf("%s is generic friend of %s\n", getName().c_str(), other->getName().c_str());
			return !hate_friends;
		}
	}
	// printf("%s is enemy of %s\n", getName().c_str(), other->getName().c_str());
	return hate_friends;
}

//=============================================================================
// Flag brush
// draws pz etc.

FlagBrush::FlagBrush(uint32_t _flag) :
	flag(_flag) {
	////
}

FlagBrush::~FlagBrush() {
	////
}

std::string FlagBrush::getName() const {
	switch (flag) {
		case TILESTATE_PROTECTIONZONE:
			return "PZ brush (0x01)";
		case TILESTATE_NOPVP:
			return "No combat zone brush (0x04)";
		case TILESTATE_NOLOGOUT:
			return "No logout zone brush (0x08)";
		case TILESTATE_PVPZONE:
			return "PVP Zone brush (0x10)";
	}
	return "Unknown flag brush";
}

int64_t FlagBrush::getLookID() const {
	switch (flag) {
		case TILESTATE_PROTECTIONZONE:
			return EDITOR_SPRITE_PZ_TOOL;
		case TILESTATE_NOPVP:
			return EDITOR_SPRITE_NOPVP_TOOL;
		case TILESTATE_NOLOGOUT:
			return EDITOR_SPRITE_NOLOG_TOOL;
		case TILESTATE_PVPZONE:
			return EDITOR_SPRITE_PVPZ_TOOL;
	}
	return 0;
}

bool FlagBrush::canDraw(BaseMap* map, const Position& position) const {
	Tile* tile = map->getTile(position);
	return tile && tile->hasGround();
}

void FlagBrush::undraw(BaseMap* map, Tile* tile) {
	tile->unsetMapFlags(flag);
}

void FlagBrush::draw(BaseMap* map, Tile* tile, void* parameter) {
	if (tile->hasGround()) {
		tile->setMapFlags(flag);
	}
}

//=============================================================================
// Door brush

DoorBrush::DoorBrush(DoorType _doortype) :
	doortype(_doortype) {
	////
}

DoorBrush::~DoorBrush() {
	////
}

std::string DoorBrush::getName() const {
	switch (doortype) {
		case WALL_DOOR_NORMAL:
			return "Normal door brush";
		case WALL_DOOR_LOCKED:
			return "Locked door brush";
		case WALL_DOOR_MAGIC:
			return "Magic door brush";
		case WALL_DOOR_QUEST:
			return "Quest door brush";
		case WALL_DOOR_NORMAL_ALT:
			return "Normal door (alt) brush";
		case WALL_ARCHWAY:
			return "Archway brush";
		case WALL_WINDOW:
			return "Window brush";
		case WALL_HATCH_WINDOW:
			return "Hatch window brush";
		default:
			return "Unknown door brush";
	}
}

int64_t DoorBrush::getLookID() const {
	switch (doortype) {
		case WALL_DOOR_NORMAL:
			return EDITOR_SPRITE_DOOR_NORMAL;
		case WALL_DOOR_LOCKED:
			return EDITOR_SPRITE_DOOR_LOCKED;
		case WALL_DOOR_MAGIC:
			return EDITOR_SPRITE_DOOR_MAGIC;
		case WALL_DOOR_QUEST:
			return EDITOR_SPRITE_DOOR_QUEST;
		case WALL_DOOR_NORMAL_ALT:
			return EDITOR_SPRITE_DOOR_NORMAL_ALT;
		case WALL_ARCHWAY:
			return EDITOR_SPRITE_DOOR_ARCHWAY;
		case WALL_WINDOW:
			return EDITOR_SPRITE_WINDOW_NORMAL;
		case WALL_HATCH_WINDOW:
			return EDITOR_SPRITE_WINDOW_HATCH;
		default:
			return EDITOR_SPRITE_DOOR_NORMAL;
	}
}

void DoorBrush::switchDoor(Item* item) {
	ASSERT(item);
	ASSERT(item->isBrushDoor());

	WallBrush* wb = item->getWallBrush();
	if (!wb) {
		return;
	}

	bool new_open = !item->isOpen();
	BorderType wall_alignment = item->getWallAlignment();

	DoorType doortype = wb->getDoorTypeFromID(item->getID());
	if (doortype == WALL_UNDEFINED) {
		return;
	}

	uint32_t oppositeVariant = 0; // give locked/unlocked variant if preferred is unavailable
	bool prefLocked = g_gui.HasDoorLocked();

	for (auto iter = wb->door_items[wall_alignment].begin(); iter != wb->door_items[wall_alignment].end(); ++iter) {
		WallBrush::DoorType& dt = *iter;
		if (dt.type == doortype) {
			ASSERT(dt.id);
			ItemType& it = g_items[dt.id];
			ASSERT(it.id != 0);

			if (it.isOpen == new_open) {
				if (!new_open || dt.locked == prefLocked) {
					item->setID(dt.id);
					return;
				} else {
					oppositeVariant = dt.id;
				}
			}
		}
	}

	if (oppositeVariant != 0) {
		item->setID(oppositeVariant);
	}
}

bool DoorBrush::canDraw(BaseMap* map, const Position& position) const {
	Tile* tile = map->getTile(position);
	if (!tile) {
		return false;
	}

	Item* item = tile->getWall();
	if (!item) {
		return false;
	}

	WallBrush* wb = item->getWallBrush();
	if (!wb) {
		return false;
	}

	BorderType wall_alignment = item->getWallAlignment();

	uint32_t discarded_id = 0; // The id of a discarded match
	bool close_match = false;

	bool open = false;
	if (item->isBrushDoor()) {
		open = item->isOpen();
	}

	bool prefLocked = g_gui.HasDoorLocked();

	WallBrush* test_brush = wb;
	do {
		for (auto iter = test_brush->door_items[wall_alignment].begin();
			 iter != test_brush->door_items[wall_alignment].end();
			 ++iter) {
			WallBrush::DoorType& dt = *iter;
			if (dt.type == doortype) {
				ASSERT(dt.id);
				ItemType& it = g_items[dt.id];
				ASSERT(it.id != 0);

				if (it.isOpen == open) {
					if (open || dt.locked == prefLocked) {
						return true;
					} else {
						discarded_id = dt.id;
						close_match = true;
					}
				} else if (!close_match) {
					discarded_id = dt.id;
					close_match = true;
				}
				if (!close_match && discarded_id == 0) {
					discarded_id = dt.id;
				}
			}
		}
		test_brush = test_brush->redirect_to;
	} while (test_brush != wb && test_brush != nullptr);
	// If we've found no perfect match, use a close-to perfect
	if (discarded_id) {
		return true;
	}
	return false;
}

void DoorBrush::undraw(BaseMap* map, Tile* tile) {
	for (auto it = tile->items.begin(); it != tile->items.end(); ++it) {
		Item* item = *it;
		if (item->isBrushDoor()) {
			item->getWallBrush()->draw(map, tile, nullptr);
			if (g_settings.getInteger(Config::USE_AUTOMAGIC)) {
				tile->wallize(map);
			}
			return;
		}
	}
}

void DoorBrush::draw(BaseMap* map, Tile* tile, void* parameter) {
	for (auto item_iter = tile->items.begin(); item_iter != tile->items.end();) {
		Item* item = *item_iter;
		if (!item->isWall()) {
			++item_iter;
			continue;
		}
		WallBrush* wb = item->getWallBrush();
		if (!wb) {
			++item_iter;
			continue;
		}

		BorderType wall_alignment = item->getWallAlignment();

		uint32_t discarded_id = 0; // The id of a discarded match
		bool close_match = false;
		bool perfect_match = false;

		bool open = false;
		if (parameter) {
			open = *reinterpret_cast<bool*>(parameter);
		}

		if (item->isBrushDoor()) {
			open = item->isOpen();
		}

		bool prefLocked = g_gui.HasDoorLocked();

		WallBrush* test_brush = wb;
		do {
			for (auto iter = test_brush->door_items[wall_alignment].begin();
				 iter != test_brush->door_items[wall_alignment].end();
				 ++iter) {
				WallBrush::DoorType& dt = *iter;
				if (dt.type == doortype) {
					ASSERT(dt.id);
					ItemType& it = g_items[dt.id];
					ASSERT(it.id != 0);

					if (it.isOpen == open) {
						if (open || dt.locked == prefLocked) {
							item = transformItem(item, dt.id, tile);
							perfect_match = true;
							break;
						} else {
							discarded_id = dt.id;
							close_match = true;
						}
					} else if (!close_match) {
						discarded_id = dt.id;
						close_match = true;
					}
					if (!close_match && discarded_id == 0) {
						discarded_id = dt.id;
					}
				}
			}
			test_brush = test_brush->redirect_to;
			if (perfect_match) {
				break;
			}
		} while (test_brush != wb && test_brush != nullptr);

		// If we've found no perfect match, use a close-to perfect
		if (!perfect_match && discarded_id) {
			item = transformItem(item, discarded_id, tile);
		}

		if (g_settings.getInteger(Config::AUTO_ASSIGN_DOORID) && tile->isHouseTile()) {
			Map* mmap = dynamic_cast<Map*>(map);
			Door* door = dynamic_cast<Door*>(item);
			if (mmap && door) {
				House* house = mmap->houses.getHouse(tile->getHouseID());
				if (house) {
					door->setDoorID(house->getEmptyDoorID());
				}
			}
		}

		// We need to consider decorations!
		while (true) {
			// Vector has been modified, before we can use the iterator again we need to find the wall item again
			item_iter = tile->items.begin();
			while (true) {
				if (item_iter == tile->items.end()) {
					return;
				}
				if (*item_iter == item) {
					++item_iter;
					if (item_iter == tile->items.end()) {
						return;
					}
					break;
				}
				++item_iter;
			}
			// Now it points to the correct item!

			item = *item_iter;
			if (item->isWall()) {
				WallBrush* brush = item->getWallBrush();
				if (brush && brush->isWallDecoration()) {
					// We got a decoration!
					for (auto it = brush->door_items[wall_alignment].begin(); it != brush->door_items[wall_alignment].end(); ++it) {
						WallBrush::DoorType& dt = (*it);
						if (dt.type == doortype) {
							ASSERT(dt.id);
							ItemType& it = g_items[dt.id];
							ASSERT(it.id != 0);

							if (it.isOpen == open) {
								if (open || dt.locked == prefLocked) {
									item = transformItem(item, dt.id, tile);
									perfect_match = true;
									break;
								} else {
									discarded_id = dt.id;
									close_match = true;
								}
							} else if (!close_match) {
								discarded_id = dt.id;
								close_match = true;
							}
							if (!close_match && discarded_id == 0) {
								discarded_id = dt.id;
							}
						}
					}
					// If we've found no perfect match, use a close-to perfect
					if (!perfect_match && discarded_id) {
						item = transformItem(item, discarded_id, tile);
					}
					continue;
				}
			}
			break;
		}
		// If we get this far in the loop we should return
		return;
	}
}

//=============================================================================
// Gravel brush

OptionalBorderBrush::OptionalBorderBrush() {
	////
}

OptionalBorderBrush::~OptionalBorderBrush() {
	////
}

std::string OptionalBorderBrush::getName() const {
	return "Optional Border Tool";
}

int64_t OptionalBorderBrush::getLookID() const {
	return EDITOR_SPRITE_OPTIONAL_BORDER_TOOL;
}

bool OptionalBorderBrush::canDraw(BaseMap* map, const Position& position) const {
	Tile* tile = map->getTile(position);

	// You can't do gravel on a mountain tile
	if (tile) {
		if (GroundBrush* bb = tile->getGroundBrush()) {
			if (bb->hasOptionalBorder()) {
				return false;
			}
		}
	}

	uint32_t x = position.x;
	uint32_t y = position.y;
	uint32_t z = position.z;

	tile = map->getTile(x - 1, y - 1, z);
	if (tile) {
		if (GroundBrush* bb = tile->getGroundBrush()) {
			if (bb->hasOptionalBorder()) {
				return true;
			}
		}
	}
	tile = map->getTile(x, y - 1, z);
	if (tile) {
		if (GroundBrush* bb = tile->getGroundBrush()) {
			if (bb->hasOptionalBorder()) {
				return true;
			}
		}
	}
	tile = map->getTile(x + 1, y - 1, z);
	if (tile) {
		if (GroundBrush* bb = tile->getGroundBrush()) {
			if (bb->hasOptionalBorder()) {
				return true;
			}
		}
	}
	tile = map->getTile(x - 1, y, z);
	if (tile) {
		if (GroundBrush* bb = tile->getGroundBrush()) {
			if (bb->hasOptionalBorder()) {
				return true;
			}
		}
	}
	tile = map->getTile(x + 1, y, z);
	if (tile) {
		if (GroundBrush* bb = tile->getGroundBrush()) {
			if (bb->hasOptionalBorder()) {
				return true;
			}
		}
	}
	tile = map->getTile(x - 1, y + 1, z);
	if (tile) {
		if (GroundBrush* bb = tile->getGroundBrush()) {
			if (bb->hasOptionalBorder()) {
				return true;
			}
		}
	}
	tile = map->getTile(x, y + 1, z);
	if (tile) {
		if (GroundBrush* bb = tile->getGroundBrush()) {
			if (bb->hasOptionalBorder()) {
				return true;
			}
		}
	}
	tile = map->getTile(x + 1, y + 1, z);
	if (tile) {
		if (GroundBrush* bb = tile->getGroundBrush()) {
			if (bb->hasOptionalBorder()) {
				return true;
			}
		}
	}

	return false;
}

void OptionalBorderBrush::undraw(BaseMap* map, Tile* tile) {
	tile->setOptionalBorder(false); // The bordering algorithm will handle this automagicaly
}

void OptionalBorderBrush::draw(BaseMap* map, Tile* tile, void* parameter) {
	tile->setOptionalBorder(true); // The bordering algorithm will handle this automagicaly
}
