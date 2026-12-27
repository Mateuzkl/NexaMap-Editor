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

#ifndef RME_TILE_H
#define RME_TILE_H

#include "position.h"
#include "item.h"
#include "map_region.h"
#include <algorithm>
#include <memory>
#include <set>
#include <unordered_set>

enum {
	TILESTATE_NONE = 0x0000,
	TILESTATE_PROTECTIONZONE = 0x0001,
	TILESTATE_DEPRECATED = 0x0002, // Reserved
	TILESTATE_NOPVP = 0x0004,
	TILESTATE_NOLOGOUT = 0x0008,
	TILESTATE_PVPZONE = 0x0010,
	TILESTATE_REFRESH = 0x0020,
	// Internal
	TILESTATE_SELECTED = 0x0001,
	TILESTATE_UNIQUE = 0x0002,
	TILESTATE_BLOCKING = 0x0004,
	TILESTATE_OP_BORDER = 0x0008, // If this is true, gravel will be placed on the tile!
	TILESTATE_HAS_TABLE = 0x0010,
	TILESTATE_HAS_CARPET = 0x0020,
	TILESTATE_MODIFIED = 0x0040,
};

enum : uint8_t {
	INVALID_MINIMAP_COLOR = 0xFF
};

// A std::set allocates its sentinel even when empty on MSVC. Keep the
// ordered set semantics for serialization, but allocate only on first use.
class TileZones {
	using Set = std::set<unsigned int>;
	std::unique_ptr<Set> values;

	const Set& view() const {
		static const Set emptySet;
		return values ? *values : emptySet;
	}

public:
	using value_type = Set::value_type;
	using const_iterator = Set::const_iterator;
	using iterator = const_iterator;

	TileZones() = default;
	TileZones(const TileZones& other) {
		*this = other;
	}
	TileZones& operator=(const TileZones& other) {
		values = other.empty() ? nullptr : std::make_unique<Set>(*other.values);
		return *this;
	}
	TileZones& operator=(Set&& incoming) {
		values = incoming.empty() ? nullptr : std::make_unique<Set>(std::move(incoming));
		return *this;
	}
	bool empty() const {
		return !values || values->empty();
	}
	size_t size() const {
		return values ? values->size() : 0;
	}
	const_iterator begin() const {
		return view().begin();
	}
	const_iterator end() const {
		return view().end();
	}
	const_iterator find(unsigned id) const {
		return view().find(id);
	}
	auto insert(unsigned id) {
		if (!values) {
			values = std::make_unique<Set>();
		}
		return values->insert(id);
	}
	size_t erase(unsigned id) {
		if (!values || !values->erase(id)) {
			return 0;
		}
		if (values->empty()) {
			clear();
		}
		return 1;
	}
	void clear() {
		values.reset();
	}
};

class Tile {
	friend class TileLocation;
	friend class TileReadView;
	friend class BaseMap;

public: // Members
	TileLocation* location;
	Item* ground;
	ItemVector items;
	Creature* creature;
	Spawn* spawn;
	uint32_t house_id; // House id for this tile (pointer not safe)
	TileZones zones;

public:
	static void* operator new(size_t size);
	static void operator delete(void* ptr) noexcept;
	static void* operator new(size_t size, const char* file, int line);
	static void operator delete(void* ptr, const char* file, int line) noexcept;

	// ALWAYS use this constructor if the Tile is EVER going to be placed on a map
	Tile(TileLocation& location);
	// Use this when the tile is only used internally by the editor (like in certain brushes)
	Tile(int x, int y, int z);

	~Tile();

	// Argument is a the map to allocate the tile from
	Tile* deepCopy(BaseMap& map);

	// The location of the tile
	// Stores state that remains between the tile being moved (like house exits)
	void setLocation(TileLocation* where) {
		location = where;
	}
	TileLocation* getLocation() {
		return location;
	}
	const TileLocation* getLocation() const {
		return location;
	}

	// Position of the tile
	Position getPosition() {
		return location->getPosition();
	}
	const Position getPosition() const {
		return location->getPosition();
	}
	int getX() const {
		return location->getPosition().x;
	}
	int getY() const {
		return location->getPosition().y;
	}
	int getZ() const {
		return location->getPosition().z;
	}

public: // Functions
	// Detached undo/preview copies share a TileLocation but must not invalidate
	// the installed tile. Public member edits must call this or update() afterward.
	void markRenderChunkChanged(MapChunkChange change = MapChunkChange::Content) const {
		if (location) {
			location->markInstalledTileChanged(this, change);
		}
	}

	// Absorb the other tile into this tile
	void merge(Tile* other);

	// Has tile been modified since the map was loaded/created?
	bool isModified() const {
		return testFlags(statflags, TILESTATE_MODIFIED);
	}
	void modify() {
		if (!(statflags & TILESTATE_MODIFIED)) {
			markRenderChunkChanged(MapChunkChange::Presentation);
		}
		statflags |= TILESTATE_MODIFIED;
	}
	void unmodify() {
		if (statflags & TILESTATE_MODIFIED) {
			markRenderChunkChanged(MapChunkChange::Presentation);
		}
		statflags &= ~TILESTATE_MODIFIED;
	}

	// Get memory footprint size
	uint64_t memsize() const;
	// Get number of items on the tile
	bool empty() const {
		return size() == 0;
	}
	int size() const;

	// Blocking?
	bool isBlocking() const {
		return testFlags(statflags, TILESTATE_BLOCKING);
	}

	// PZ
	bool isPZ() const {
		return testFlags(mapflags, TILESTATE_PROTECTIONZONE);
	}
	void setPZ(bool pz) {
		if (isPZ() != pz) {
			markRenderChunkChanged();
		}
		if (pz) {
			mapflags |= TILESTATE_PROTECTIONZONE;
		} else {
			mapflags &= ~TILESTATE_PROTECTIONZONE;
		}
	}

	bool hasProperty(enum ITEMPROPERTY prop) const;

	int getIndexOf(Item* item) const;
	Item* getTopItem() const; // Returns the topmost item, or nullptr if the tile is empty
	Item* getItemAt(int index) const;
	void addItem(Item* item);
	// Fast item append for the OTBM load path: items already come in correct
	// stacking order, so skip addItem's sorted-insertion scan.
	void addLoadedItem(Item* item);
	void addLoadedItem(Item* item, const ItemType& type);

	void select();
	void deselect();
	// This selects borders too
	void selectGround();
	void deselectGround();

	bool isSelected() const {
		return testFlags(statflags, TILESTATE_SELECTED);
	}
	bool hasUniqueItem() const {
		return testFlags(statflags, TILESTATE_UNIQUE);
	}

	ItemVector popSelectedItems(bool ignoreTileSelected = false);
	ItemVector getSelectedItems(bool unzoomed = false);
	Item* getTopSelectedItem();

	// Refresh internal flags (such as selected etc.)
	void update(MapChunkChange change = MapChunkChange::Content);
	void finalizeLoadedState();

	uint8_t getMiniMapColor() const;

	// Movement speed of the ground item (used for OTMM minimap export).
	uint16_t getGroundSpeed() const noexcept;

	// Does this tile have ground?
	bool hasGround() const {
		return ground != nullptr;
	}
	bool hasBorders() const {
		return items.size() && items[0]->isBorder();
	}

	// Get the border brush of this tile
	GroundBrush* getGroundBrush() const;

	// Remove all borders (for autoborder)
	void cleanBorders();

	// Add a border item (added at the bottom of all items)
	void addBorderItem(Item* item);

	// Borderize this tile
	void borderize(BaseMap* parent);

	bool hasTable() const {
		return testFlags(statflags, TILESTATE_HAS_TABLE);
	}
	Item* getTable() const;

	bool hasCarpet() const {
		return testFlags(statflags, TILESTATE_HAS_CARPET);
	}
	Item* getCarpet() const;

	bool hasOptionalBorder() const {
		return testFlags(statflags, TILESTATE_OP_BORDER);
	}
	void setOptionalBorder(bool b) {
		if (hasOptionalBorder() != b) {
			markRenderChunkChanged();
		}
		if (b) {
			statflags |= TILESTATE_OP_BORDER;
		} else {
			statflags &= ~TILESTATE_OP_BORDER;
		}
	}

	// Get the (first) wall of this tile
	Item* getWall() const;
	bool hasWall() const;
	// Remove all walls from the tile (for autowall) (only of those belonging to the specified brush
	void cleanWalls(WallBrush* wb);
	// Remove all walls from the tile
	void cleanWalls(bool dontdelete = false);
	// Add a wall item (same as just addItem, but an additional check to verify that it is a wall)
	void addWallItem(Item* item);
	// Wallize (name sucks, I know) this tile
	void wallize(BaseMap* parent);
	// Remove all tables from this tile
	// Tableize (name sucks even worse, I know) this tile
	void tableize(BaseMap* parent);
	// Carpetize (name sucks even worse than last one, I know) this tile
	void carpetize(BaseMap* parent);

	// Has to do with houses
	bool isHouseTile() const;
	uint32_t getHouseID() const;
	void setHouseID(uint32_t newHouseId);
	void addHouseExit(const House* h);
	void removeHouseExit(const House* h);
	bool isHouseExit() const;
	bool isTownExit(const BaseMap& map) const;
	const HouseExitList* getHouseExits() const;
	HouseExitList* getHouseExits();
	bool hasHouseExit(uint32_t exit) const;
	void setHouse(const House* house);

	// Mapflags (PZ, PVPZONE etc.)
	void setMapFlags(uint16_t _flags);
	void unsetMapFlags(uint16_t _flags);
	uint16_t getMapFlags() const;

	// Statflags (You really ought not to touch this)
	uint16_t getStatFlags() const;

	bool hasZone() const {
		return !zones.empty();
	}

	bool hasZone(unsigned int zone) const {
		return zones.find(zone) != zones.end();
	}

	void addZone(unsigned int zone) {
		if (zone == 0) {
			return;
		}
		if (zones.insert(zone).second) {
			markRenderChunkChanged();
		}
	}

	void removeZone(unsigned int zone) {
		if (zones.erase(zone) != 0) {
			markRenderChunkChanged();
		}
	}

	void removeZones() {
		if (!zones.empty()) {
			markRenderChunkChanged();
		}
		zones.clear();
	}

protected:
	union {
		struct {
			uint16_t mapflags;
			uint16_t statflags;
		};
		uint32_t flags;
	};

private:
	uint8_t minimapColor;
	void updateStateForItem(const Item* item, const ItemType& type);

	Tile(const Tile& tile); // No copy
	Tile& operator=(const Tile& i); // Can't copy
	Tile& operator==(const Tile& i); // Can't compare
};

// Scratch for non-owning reads of packed tiles. A returned tile is only
// valid until the next read on this view. Never hand it to an edit or undo.
class TileReadView {
public:
	TileReadView();
	~TileReadView();
	TileReadView(const TileReadView&) = delete;
	TileReadView& operator=(const TileReadView&) = delete;
	const Tile* read(const TileLocation& location);
	Tile* forDrawing(TileLocation& location, bool animate);

private:
	Tile scratch;
	Item items[PackedTileItems::Capacity];
};

bool tilePositionLessThan(const Tile* a, const Tile* b);
// This sorts them by draw order
bool tilePositionVisualLessThan(const Tile* a, const Tile* b);

typedef std::vector<Tile*> TileVector;
typedef std::unordered_set<Tile*> TileSet;
typedef std::list<Tile*> TileList;

inline bool Tile::hasWall() const {
	return getWall() != nullptr;
}

inline bool Tile::isHouseTile() const {
	return house_id != 0;
}

inline uint32_t Tile::getHouseID() const {
	return house_id;
}

inline HouseExitList* Tile::getHouseExits() {
	return location->getHouseExits();
}

inline const HouseExitList* Tile::getHouseExits() const {
	return location->getHouseExits();
}

inline bool Tile::isHouseExit() const {
	const HouseExitList* house_exits = getHouseExits();
	if (house_exits) {
		return !house_exits->empty();
	}
	return false;
}

inline bool Tile::hasHouseExit(uint32_t exit) const {
	const HouseExitList* house_exits = getHouseExits();
	if (house_exits) {
		return std::any_of(house_exits->begin(), house_exits->end(), [exit](uint32_t e) { return e == exit; });
	}
	return false;
}

inline void Tile::setMapFlags(uint16_t _flags) {
	if ((_flags | mapflags) != mapflags) {
		markRenderChunkChanged();
	}
	mapflags = _flags | mapflags;
}

inline void Tile::unsetMapFlags(uint16_t _flags) {
	if (mapflags & _flags) {
		markRenderChunkChanged();
	}
	mapflags &= ~_flags;
}

inline uint16_t Tile::getMapFlags() const {
	return mapflags;
}

inline uint16_t Tile::getStatFlags() const {
	return statflags;
}

#endif
