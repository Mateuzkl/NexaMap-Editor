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

#include "map_region.h"
#include "basemap.h"
#include "position.h"
#include "tile.h"
#include "graphics.h"
#include "object_pool.h"

#include <stdexcept>
#include <string>

//**************** Tile Location **********************

TileLocation::~TileLocation() {
	delete expandedTile();
}

TileLocation::Extras& TileLocation::ensureExtras() {
	if (!owningFloor->extras) {
		owningFloor->extras = std::make_unique<Extras[]>(MAP_LAYERS);
	}
	return owningFloor->extras[slot];
}

const TileLocation::Extras* TileLocation::extras() const {
	return owningFloor->extras ? &owningFloor->extras[slot] : nullptr;
}

size_t TileLocation::getWaypointCount() const {
	const auto* data = extras();
	return data ? data->waypoints : 0;
}

void TileLocation::increaseWaypointCount() {
	++ensureExtras().waypoints;
	markRenderChunkChanged(MapChunkChange::Presentation);
}

void TileLocation::decreaseWaypointCount() {
	--ensureExtras().waypoints;
	markRenderChunkChanged(MapChunkChange::Presentation);
}

size_t TileLocation::getTownCount() const {
	const auto* data = extras();
	return data ? data->towns : 0;
}

void TileLocation::increaseTownCount() {
	++ensureExtras().towns;
	markRenderChunkChanged(MapChunkChange::Presentation);
}

void TileLocation::decreaseTownCount() {
	--ensureExtras().towns;
	markRenderChunkChanged(MapChunkChange::Presentation);
}

HouseExitList* TileLocation::createHouseExits() {
	auto& exits = ensureExtras().houseExits;
	if (!exits) {
		exits = std::make_unique<HouseExitList>();
	}
	return exits.get();
}

HouseExitList* TileLocation::getHouseExits() const {
	const auto* data = extras();
	return data ? data->houseExits.get() : nullptr;
}

bool TileLocation::packLoaded(const Tile& source) {
	const size_t count = source.items.size() + (source.ground ? 1u : 0u);
	if (hasTile() || !count || count > PackedTileItems::Capacity || source.house_id || source.creature || source.spawn || source.hasZone() || source.statflags >= HasGround || source.isModified() || source.isSelected()) {
		return false;
	}
	PackedTileItems record {};
	record.mapFlags = source.mapflags;
	for (size_t i = 0; i < count; ++i) {
		const Item* item = source.ground ? (i ? source.items[i - 1] : source.ground) : source.items[i];
		if (!item || typeid(*item) != typeid(Item) || item->id == 0 || item->id > UINT16_MAX || item->attributes || item->subtypeKinds || item->subtypeAttributes || item->subtype != 1 || item->selected) {
			return false;
		}
		record.ids[i] = static_cast<uint16_t>(item->id);
	}
	packed = record;
	packedCount = static_cast<uint8_t>(count);
	packedState = static_cast<uint8_t>(source.statflags | (source.ground ? HasGround : 0));
	packedColor = source.minimapColor;
	markRenderChunkChanged();
	return true;
}

Tile* TileLocation::expand() {
	// Publish only after all allocations succeed. Expansion changes neither
	// content nor revision, and packed tiles cannot carry a unique ID.
	auto result = std::make_unique<Tile>(*this);
	const bool hasGround = (packedState & HasGround) != 0;
	result->items.reserve(packedCount - static_cast<size_t>(hasGround));
	for (size_t i = 0; i < packedCount; ++i) {
		auto* item = newd Item();
		item->id = packed.ids[i];
		if (i == 0 && hasGround) {
			result->ground = item;
		} else {
			result->items.push_back(item);
		}
	}
	result->statflags = packedState & ~HasGround;
	result->mapflags = packed.mapFlags;
	result->minimapColor = packedColor;
	tile = result.release();
	packedCount = 0;
	return tile;
}

TileReadView::TileReadView() :
	scratch(0, 0, 0) {
	scratch.items.reserve(PackedTileItems::Capacity);
}

TileReadView::~TileReadView() {
	// The pointers in the temporary tile refer to this view's inline items.
	scratch.ground = nullptr;
	scratch.items.clear();
}

const Tile* TileReadView::read(const TileLocation& location) {
	if (!location.isPacked()) {
		return location.tile;
	}
	scratch.location = const_cast<TileLocation*>(&location);
	scratch.mapflags = location.packed.mapFlags;
	scratch.statflags = location.packedState & ~TileLocation::HasGround;
	scratch.minimapColor = location.packedColor;
	scratch.ground = nullptr;
	scratch.items.clear();
	for (size_t i = 0; i < location.packedCount; ++i) {
		items[i].id = location.packed.ids[i];
		items[i].last_ready_frame = -1;
		items[i].frame = 0;
		if (i == 0 && (location.packedState & TileLocation::HasGround)) {
			scratch.ground = &items[i];
		} else {
			scratch.items.push_back(&items[i]);
		}
	}
	return &scratch;
}

Tile* TileReadView::forDrawing(TileLocation& location, bool animate) {
	// Animations need stable frame state across draws.
	for (size_t i = 0; animate && i < location.packedCount; ++i) {
		const GameSprite* sprite = g_items[location.packed.ids[i]].sprite;
		if (sprite && (sprite->frames > 1 || sprite->animator)) {
			return location.get();
		}
	}
	return const_cast<Tile*>(read(location));
}

int TileLocation::size() const {
	if (isPacked()) {
		return packedCount + (getHouseExits() != nullptr) + (spawnCount != 0) + (getWaypointCount() != 0);
	}
	if (tile) {
		return tile->size();
	}
	return static_cast<int>(spawnCount + getWaypointCount() + (getHouseExits() ? 1 : 0));
}

bool TileLocation::empty() const {
	return size() == 0;
}

void TileLocation::markRenderChunkChanged(MapChunkChange change) {
	if (owningFloor) {
		owningFloor->tracker.mark(owningFloor->renderRevision, change);
	}
}

void TileLocation::markInstalledTileChanged(const Tile* candidate, MapChunkChange change) {
	if (owningFloor) {
		owningFloor->tracker.markIfInstalled(owningFloor->renderRevision, static_cast<const Tile*>(expandedTile()), candidate, change);
	}
}

void TileLocation::markTileReplacement(const Tile* oldTile, const Tile* newTile, MapChunkChange change) {
	if (owningFloor) {
		owningFloor->tracker.markReplacement(owningFloor->renderRevision, oldTile, newTile, change);
	}
}

//**************** Floor **********************

void* Floor::operator new(size_t size) {
	return rme::allocatePooledObject(size);
}

void Floor::operator delete(void* ptr) noexcept {
	rme::deallocatePooledObject(ptr);
}

void* Floor::operator new(size_t size, const char*, int) {
	return rme::allocatePooledObject(size);
}

void Floor::operator delete(void* ptr, const char*, int) noexcept {
	rme::deallocatePooledObject(ptr);
}

Floor::Floor(int sx, int sy, int z, MapChunkRevisionTracker& tracker) :
	tracker(tracker), origin(sx & ~3, sy & ~3, z) {
	for (int i = 0; i < MAP_LAYERS; ++i) {
		locs[i].owningFloor = this;
		locs[i].slot = static_cast<uint8_t>(i);
	}
}

//**************** QTreeNode **********************

QTreeNode::QTreeNode(BaseMap& map) :
	map(map),
	visible(0),
	isLeaf(false) {
	// Doesn't matter if we're leaf or node
	for (int i = 0; i < MAP_LAYERS; ++i) {
		child[i] = nullptr;
	}
}

QTreeNode::~QTreeNode() {
	if (isLeaf) {
		for (int i = 0; i < MAP_LAYERS; ++i) {
			delete array[i];
		}
	} else {
		for (int i = 0; i < MAP_LAYERS; ++i) {
			delete child[i];
		}
	}
}

QTreeNode* QTreeNode::getLeaf(int x, int y) {
	QTreeNode* node = this;
	uint32_t cx = x, cy = y;
	while (node) {
		if (node->isLeaf) {
			return node;
		} else {
			const uint32_t index = ((cx & 0xC000) >> 14) | ((cy & 0xC000) >> 12);
			if (node->child[index]) {
				node = node->child[index];
				cx <<= 2;
				cy <<= 2;
			} else {
				return nullptr;
			}
		}
	}
	return nullptr;
}

QTreeNode* QTreeNode::getLeafForce(int x, int y) {
	QTreeNode* node = this;
	uint32_t cx = x, cy = y;
	int level = 6;
	while (node) {
		const uint32_t index = ((cx & 0xC000) >> 14) | ((cy & 0xC000) >> 12);

		QTreeNode*& qt = node->child[index];
		if (qt) {
			if (qt->isLeaf) {
				return qt;
			}

		} else {
			if (level == 0) {
				qt = newd QTreeNode(map);
				qt->isLeaf = true;
				return qt;
			} else {
				qt = newd QTreeNode(map);
			}
		}
		node = node->child[index];
		cx <<= 2;
		cy <<= 2;
		level -= 1;
	}

	return nullptr;
}

Floor* QTreeNode::createFloor(int x, int y, int z) {
	ASSERT(isLeaf);
	// The callers dereference the result, so a bad floor cannot be reported
	// through it. File, network and MCP input is validated before it gets here,
	// so this only stops programming errors from writing past array[].
	if (z < 0 || z >= MAP_LAYERS) {
		throw std::out_of_range("Map floor out of range: " + std::to_string(z));
	}
	if (!array[z]) {
		array[z] = newd Floor(x, y, z, map.getChunkRevisionTracker());
	}
	return array[z];
}

bool QTreeNode::isVisible(bool underground) {
	return testFlags(visible, underground + 1);
}

void QTreeNode::clearVisible(uint32_t u) {
	if (isLeaf) {
		visible &= u;
	} else {
		for (int i = 0; i < MAP_LAYERS; ++i) {
			if (child[i]) {
				child[i]->clearVisible(u);
			}
		}
	}
}

bool QTreeNode::isVisible(uint32_t client, bool underground) {
	if (underground) {
		return testFlags(visible >> MAP_LAYERS, static_cast<uint64_t>(1) << client);
	} else {
		return testFlags(visible, static_cast<uint64_t>(1) << client);
	}
}

void QTreeNode::setVisible(bool underground, bool value) {
	if (underground) {
		if (value) {
			visible |= 2;
		} else {
			visible &= ~2;
		}
	} else { // overground
		if (value) {
			visible |= 1;
		} else {
			visible &= ~1;
		}
	}
}

void QTreeNode::setVisible(uint32_t client, bool underground, bool value) {
	if (value) {
		visible |= (1 << client << (underground ? MAP_LAYERS : 0));
	} else {
		visible &= ~(1 << client << (underground ? MAP_LAYERS : 0));
	}
}

TileLocation* QTreeNode::getTile(int x, int y, int z) {
	ASSERT(isLeaf);
	Floor* f = getFloor(static_cast<uint32_t>(z));
	if (!f) {
		return nullptr;
	}
	return &f->locs[(x & 3) * 4 + (y & 3)];
}

TileLocation* QTreeNode::createTile(int x, int y, int z) {
	ASSERT(isLeaf);
	Floor* f = createFloor(x, y, z);
	return &f->locs[(x & 3) * 4 + (y & 3)];
}

Tile* QTreeNode::setTile(int x, int y, int z, Tile* newtile, MapChunkChange change) {
	ASSERT(isLeaf);
	Floor* f = createFloor(x, y, z);

	const int offset_x = x & 3;
	const int offset_y = y & 3;

	TileLocation* tmp = &f->locs[offset_x * 4 + offset_y];
	Tile* oldtile = tmp->get();
	tmp->tile = newtile;
	tmp->markTileReplacement(oldtile, newtile, change);

	if (newtile && !oldtile) {
		++map.tilecount;
	} else if (oldtile && !newtile) {
		--map.tilecount;
	}

	return oldtile;
}
