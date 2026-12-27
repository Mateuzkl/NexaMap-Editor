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

#ifndef RME_MAP_REGION_H
#define RME_MAP_REGION_H

#include "position.h"
#include "map_chunk_revision.h"
#include <memory>

class Tile;
class Floor;
class BaseMap;

// A packed location owns up to three plain item IDs directly, in ground /
// bottom-to-top order. Any object with identity or attributes stays expanded.
struct PackedTileItems {
	static constexpr size_t Capacity = 3;
	uint16_t ids[Capacity];
	uint16_t mapFlags;
};

class TileLocation {
	TileLocation() = default;

	// The location is embedded in its floor. Derive coordinates from the slot
	// rather than storing another Position in each of the 16 cells.
	Floor* owningFloor = nullptr;
	union {
		Tile* tile = nullptr;
		PackedTileItems packed;
	};
	uint32_t spawnCount = 0;
	uint8_t slot = 0;
	uint8_t packedCount = 0;
	uint8_t packedState = 0;
	uint8_t packedColor = 0;
	static constexpr uint8_t HasGround = 0x80;

	struct Extras {
		size_t waypoints = 0;
		size_t towns = 0;
		std::unique_ptr<HouseExitList> houseExits;
	};
	Extras& ensureExtras();
	const Extras* extras() const;

	Tile* expand();
	bool packLoaded(const Tile& source);

public:
	~TileLocation();
	TileLocation(const TileLocation&) = delete;
	TileLocation& operator=(const TileLocation&) = delete;

	void markRenderChunkChanged(MapChunkChange change = MapChunkChange::Content);
	void markTileReplacement(const Tile* oldTile, const Tile* newTile, MapChunkChange change = MapChunkChange::Content);
	void markInstalledTileChanged(const Tile* candidate, MapChunkChange change);

	bool isPacked() const {
		return packedCount != 0;
	}
	// Lets searches rule out a packed tile without expanding it.
	bool packedContains(uint32_t itemId) const {
		for (size_t i = 0; i < packedCount; ++i) {
			if (packed.ids[i] == itemId) {
				return true;
			}
		}
		return false;
	}
	bool hasTile() const {
		return isPacked() || tile != nullptr;
	}
	// Use for metadata that never occurs on a packed tile (e.g. creatures).
	Tile* expandedTile() {
		return isPacked() ? nullptr : tile;
	}
	const Tile* expandedTile() const {
		return isPacked() ? nullptr : tile;
	}

	// Existing callers may retain a Tile* or Item* across edits. Once exposed
	// through get(), the tile stays expanded until replaced or destroyed.
	Tile* get() {
		return isPacked() ? expand() : tile;
	}
	const Tile* get() const {
		return const_cast<TileLocation*>(this)->get();
	}

	int size() const;
	bool empty() const;
	Position getPosition() const;
	int getX() const;
	int getY() const;
	int getZ() const;

	size_t getSpawnCount() const {
		return spawnCount;
	}
	void increaseSpawnCount() {
		++spawnCount;
		markRenderChunkChanged(MapChunkChange::Presentation);
	}
	void decreaseSpawnCount() {
		--spawnCount;
		markRenderChunkChanged(MapChunkChange::Presentation);
	}
	size_t getWaypointCount() const;
	void increaseWaypointCount();
	void decreaseWaypointCount();
	size_t getTownCount() const;
	void increaseTownCount();
	void decreaseTownCount();
	HouseExitList* createHouseExits();
	HouseExitList* getHouseExits() const;

	friend class Floor;
	friend class TileReadView;
	friend class QTreeNode;
	friend class BaseMap;
};

class Floor {
public:
	static void* operator new(size_t size);
	static void operator delete(void* ptr) noexcept;
	static void* operator new(size_t size, const char* file, int line);
	static void operator delete(void* ptr, const char* file, int line) noexcept;

	Floor(int x, int y, int z, MapChunkRevisionTracker& tracker);
	MapChunkRevision getRenderRevision() const {
		return tracker.read(renderRevision);
	}

private:
	MapChunkRevisionTracker& tracker;
	MapChunkRevision renderRevision;
	Position origin;
	std::unique_ptr<TileLocation::Extras[]> extras;
	friend class TileLocation;

public:
	TileLocation locs[MAP_LAYERS];
};

inline int TileLocation::getX() const {
	return owningFloor->origin.x + (slot >> 2);
}
inline int TileLocation::getY() const {
	return owningFloor->origin.y + (slot & 3);
}
inline int TileLocation::getZ() const {
	return owningFloor->origin.z;
}
inline Position TileLocation::getPosition() const {
	return { getX(), getY(), getZ() };
}

// This is not a QuadTree, but a HexTree (16 child nodes to every node), so the name is abit misleading
class QTreeNode {
public:
	QTreeNode(BaseMap& map);
	virtual ~QTreeNode();

	QTreeNode(const QTreeNode&) = delete;
	QTreeNode& operator=(const QTreeNode&) = delete;

	QTreeNode* getLeaf(int x, int y); // Might return nullptr
	QTreeNode* getLeafForce(int x, int y); // Will never return nullptr, it will create the node if it's not there

	// Coordinates are NOT relative
	TileLocation* createTile(int x, int y, int z);
	TileLocation* getTile(int x, int y, int z);
	Tile* setTile(int x, int y, int z, Tile* tile, MapChunkChange change = MapChunkChange::Content);

	Floor* createFloor(int x, int y, int z);
	Floor* getFloor(uint32_t z) {
		ASSERT(isLeaf);
		return z < MAP_LAYERS ? array[z] : nullptr;
	}
	Floor** getFloors() {
		return array;
	}

	void setVisible(bool underground, bool value);
	void setVisible(uint32_t client, bool underground, bool value);
	bool isVisible(uint32_t client, bool underground);
	void clearVisible(uint32_t client);

	bool isVisible(bool underground);

protected:
	BaseMap& map;
	uint32_t visible;

	bool isLeaf;
	union {
		QTreeNode* child[MAP_LAYERS];
		Floor* array[MAP_LAYERS];
		/*
		#if 16 != MAP_LAYERS
		#    error "You need to rewrite the QuadTree in order to handle more or less than 16 floors"
		#endif
		*/
	};

	friend class BaseMap;
	friend class MapIterator;
};

#endif
