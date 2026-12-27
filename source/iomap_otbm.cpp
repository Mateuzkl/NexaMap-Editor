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
#include "profiling.h"
#include "profiling_perf.h"

#include <wx/file.h>

#include <zlib.h>

#include <cstring>
#include <atomic>
#include <chrono>
#include <future>
#include <filesystem>
#include <fstream>
#include <limits>
#include <new>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <stop_token>
#include <system_error>
#include <typeinfo>

#include <wx/choicdlg.h>

#include "settings.h"
#include "gui.h" // Loadbar
#include "file_transaction.h"
#include "path_encoding.h"
#include "spawn_format.h"

#include "creatures.h"
#include "creature.h"
#include "map.h"
#include "tile.h"
#include "item.h"
#include "complexitem.h"
#include "town.h"
#include "wall_brush.h"

#include "iomap_otbm.h"

typedef uint8_t attribute_t;
typedef uint32_t flags_t;

static const uint32_t LEGACY_TILESTATE_ZONE_BRUSH = 0x0040;

namespace {
	// Book and sign authorship has no editor field, so it travels in the item
	// attribute map under these keys and returns to its OTBM attributes on save.
	const char* const WRITTEN_BY_ATTRIBUTE = "writtenby";
	const char* const WRITTEN_DATE_ATTRIBUTE = "writtendate";

	std::string pathToUtf8(const std::filesystem::path& path) {
		const std::u8string utf8 = path.u8string();
		return std::string(utf8.begin(), utf8.end());
	}

	std::filesystem::path sidecarDirectory(const FileName& mapFile) {
		return PathEncoding::FromUtf8(nstr(mapFile.GetPath(wxPATH_GET_SEPARATOR | wxPATH_GET_VOLUME)));
	}

	// A node-level read can end at a clean boundary without any read error, so a
	// file cut between two nodes parses as a smaller map. Only the balance of the
	// node markers across the whole file shows that the tail is missing.
	class OtbmNodeBalance {
	public:
		void feed(const uint8_t* bytes, size_t size) {
			for (size_t index = 0; index < size && !invalid; ++index) {
				if (escaped) {
					escaped = false;
				} else if (bytes[index] == NODE_START) {
					++depth;
					started = true;
				} else if (bytes[index] == NODE_END) {
					invalid = depth == 0;
					--depth;
				} else if (bytes[index] == ESCAPE_CHAR) {
					escaped = true;
				}
			}
		}
		bool isComplete() const {
			return started && !invalid && !escaped && depth == 0;
		}

	private:
		uint64_t depth = 0;
		bool started = false;
		bool escaped = false;
		bool invalid = false;
	};

	bool otbmFileIsComplete(const FileName& filename, std::stop_token stop = {}) {
		if (stop.stop_requested()) {
			return false;
		}
		std::ifstream file(PathEncoding::FromUtf8(nstr(filename.GetFullPath())), std::ios::binary);
		if (!file) {
			return false;
		}
		constexpr size_t IDENTIFIER_SIZE = 4;
		file.seekg(IDENTIFIER_SIZE);
		OtbmNodeBalance balance;
		std::vector<char> buffer(1024 * 1024);
		while (file) {
			if (stop.stop_requested()) {
				return false;
			}
			file.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
			balance.feed(reinterpret_cast<const uint8_t*>(buffer.data()), static_cast<size_t>(file.gcount()));
		}
		return file.eof() && balance.isComplete();
	}

	// The non-attribute-map encoding only has fields for these keys.
	bool hasMapOnlyAttributes(const Item& item) {
		static const std::set<std::string> flatKeys { "aid", "uid", "text", "desc", "tier", WRITTEN_BY_ATTRIBUTE, WRITTEN_DATE_ATTRIBUTE };
		for (const auto& attribute : item.getAttributes()) {
			if (!flatKeys.contains(attribute.first)) {
				return true;
			}
		}
		return false;
	}

	uint64_t countItemsWithMapOnlyAttributes(Map& map) {
		uint64_t count = 0;
		std::vector<const Item*> pending;
		for (MapIterator iterator = map.begin(); iterator != map.end(); ++iterator) {
			const Tile* tile = (*iterator)->expandedTile();
			if (!tile) {
				continue;
			}
			pending.assign(tile->items.begin(), tile->items.end());
			pending.push_back(tile->ground);
			while (!pending.empty()) {
				const Item* item = pending.back();
				pending.pop_back();
				if (!item) {
					continue;
				}
				count += hasMapOnlyAttributes(*item) ? 1 : 0;
				if (const auto* container = dynamic_cast<const Container*>(item)) {
					pending.insert(pending.end(), container->getVector().begin(), container->getVector().end());
				}
			}
		}
		return count;
	}

	const wxString TRUNCATED_OTBM_MESSAGE = "The OTBM file is truncated or damaged, so it was not opened. Saving a partial map would make the loss permanent. Restore the file from a backup.";

	// Children under a non-Container only happen when the ID's type changed
	// between item databases. Their dynamic type cannot be recovered, so
	// everything but a plain Item keeps its own type and reports the loss.
	Item* keepUnexpectedChildren(const IOMap& maphandle, Item* item, BinaryNode* node) {
		BinaryNode* child = node->getChild();
		if (!child) {
			return item;
		}
		if (typeid(*item) != typeid(Item)) {
			++maphandle.discardedItemChildren;
			return item;
		}
		auto* container = newd Container(item->getID());
		item->copyBaseStateTo(*container);
		delete item;
		if (!container->readChildNodes_OTBM(maphandle, child)) {
			delete container;
			return nullptr;
		}
		return container;
	}

	bool useDragonSoulsItemCountEncoding() {
		return g_settings.getBoolean(Config::DRAGON_SOULS_OTBM_COUNT_UINT16);
	}

	size_t persistedItemCountSize() {
		return useDragonSoulsItemCountEncoding() ? sizeof(uint16_t) : sizeof(uint8_t);
	}

	bool readPersistedItemCount(BinaryNode* stream, uint16_t& value) {
		if (useDragonSoulsItemCountEncoding()) {
			return stream->getU16(value);
		}

		uint8_t legacyValue = 0;
		if (!stream->getU8(legacyValue)) {
			return false;
		}
		value = legacyValue;
		return true;
	}

	void writePersistedItemCount(NodeFileWriteHandle& stream, uint16_t value) {
		if (useDragonSoulsItemCountEncoding()) {
			stream.addU16(value);
		} else {
			stream.addU8(static_cast<uint8_t>(value));
		}
	}

	struct SpecialItemAttributeHints {
		bool hasTeleportDestination = false;
		bool hasHouseDoorId = false;
		bool hasDepotId = false;
		bool hasPodiumOutfit = false;
	};

	bool skipAttributeMapValue(BinaryNode* stream) {
		uint8_t type = ItemAttribute::NONE;
		if (!stream->getU8(type)) {
			return false;
		}
		switch (static_cast<ItemAttribute::Type>(type)) {
			case ItemAttribute::STRING: {
				uint32_t length = 0;
				return stream->getU32(length) && stream->skip(length);
			}
			case ItemAttribute::INTEGER:
			case ItemAttribute::FLOAT:
				return stream->skip(4);
			case ItemAttribute::DOUBLE:
				return stream->skip(8);
			case ItemAttribute::BOOLEAN:
				return stream->skip(1);
			case ItemAttribute::NONE:
				return true;
			default:
				return false;
		}
	}

	bool skipAttributeMap(BinaryNode* stream) {
		uint16_t count = 0;
		if (!stream->getU16(count)) {
			return false;
		}
		for (uint16_t index = 0; index < count; ++index) {
			std::string key;
			if (!stream->getString(key) || !skipAttributeMapValue(stream)) {
				return false;
			}
		}
		return true;
	}

	SpecialItemAttributeHints inspectSpecialItemAttributes(BinaryNode* stream, const MapVersion& version, const ItemType& itemType) {
		SpecialItemAttributeHints hints;
		const size_t originalOffset = stream->tell();

		// OTBM 1 stores the subtype immediately after the ID instead of as an
		// attribute. Newer formats, including 8.60, start attributes here.
		if (version.otbm == MAP_OTBM_1 && (itemType.stackable || itemType.isSplash() || itemType.isFluidContainer())) {
			stream->skip(persistedItemCountSize());
		}

		uint8_t rawAttribute = 0;
		while (stream->getU8(rawAttribute)) {
			const auto attribute = static_cast<OTBM_ItemAttribute>(rawAttribute);
			bool valid = true;
			switch (attribute) {
				case OTBM_ATTR_TELE_DEST:
					hints.hasTeleportDestination = true;
					valid = stream->skip(5);
					break;
				case OTBM_ATTR_HOUSEDOORID:
					hints.hasHouseDoorId = true;
					valid = stream->skip(1);
					break;
				case OTBM_ATTR_DEPOT_ID:
					hints.hasDepotId = true;
					valid = stream->skip(2);
					break;
				case OTBM_ATTR_COUNT:
					valid = stream->skip(persistedItemCountSize());
					break;
				case OTBM_ATTR_RUNE_CHARGES:
				case OTBM_ATTR_DECAYING_STATE:
				case OTBM_ATTR_TIER:
					valid = stream->skip(1);
					break;
				case OTBM_ATTR_ACTION_ID:
				case OTBM_ATTR_UNIQUE_ID:
				case OTBM_ATTR_CHARGES:
					valid = stream->skip(2);
					break;
				case OTBM_ATTR_DURATION:
				case OTBM_ATTR_WRITTENDATE:
				case OTBM_ATTR_SLEEPERGUID:
				case OTBM_ATTR_SLEEPSTART:
					valid = stream->skip(4);
					break;
				case OTBM_ATTR_TEXT:
				case OTBM_ATTR_DESC:
				case OTBM_ATTR_WRITTENBY: {
					// This pass only looks for the attributes that decide the item's
					// dynamic type, so the text is skipped rather than materialised.
					uint16_t length = 0;
					valid = stream->getU16(length) && stream->skip(length);
					break;
				}
				case OTBM_ATTR_PODIUMOUTFIT:
					hints.hasPodiumOutfit = true;
					valid = stream->skip(15);
					break;
				case OTBM_ATTR_ATTRIBUTE_MAP:
					valid = skipAttributeMap(stream);
					break;
				default:
					valid = false;
					break;
			}
			if (!valid) {
				break;
			}
		}

		stream->seek(originalOffset);
		return hints;
	}
}

// H4X
void reform(Map* map, Tile* tile, Item* item) {
	/*
	int aid = item->getActionID();
	int id = item->getID();
	int uid = item->getUniqueID();

	if(item->isDoor()) {
		item->eraseAttribute("aid");
		item->setAttribute("keyid", aid);
	}

	if((item->isDoor()) && tile && tile->getHouseID()) {
		Door* self = static_cast<Door*>(item);
		House* house = map->houses.getHouse(tile->getHouseID());
		self->setDoorID(house->getEmptyDoorID());
	}
	*/
}

// ============================================================================
// Item

Item* Item::Create_OTBM(const IOMap& maphandle, BinaryNode* stream, const ItemType** itemType, bool inspectSpecialAttributes) {
	if (itemType) {
		*itemType = nullptr;
	}

	uint16_t storedId;
	uint16_t _id;
	if (!stream->getU16(storedId) || !maphandle.decodeStoredItemId(storedId, _id)) {
		return nullptr;
	}

	const ItemType& iType = g_items[_id];
	if (itemType) {
		*itemType = &iType;
	}

	// When conversion is active (inspectSpecialAttributes == true), do not exclude
	// ordinary classifications (ground, border, bottom) from special attribute inspection.
	// Converted items carrying authoritative teleport destination, house door ID, or
	// depot ID must instantiate their corresponding dynamic derived types (Teleport, Door, Depot).
	// A podium ID always builds a Podium: its drawer reads the Podium fields, so
	// no attribute on the node may turn it into another class.
	const bool canHaveSpecialAttributes = inspectSpecialAttributes
		&& !iType.isTeleport()
		&& !iType.isDoor()
		&& !iType.isDepot()
		&& !iType.isPodium();

	const SpecialItemAttributeHints specialAttributes = canHaveSpecialAttributes
		? inspectSpecialItemAttributes(stream, maphandle.version, iType)
		: SpecialItemAttributeHints {};

	uint16_t _count = 0;

	if (maphandle.version.otbm == MAP_OTBM_1) {
		if (iType.stackable || iType.isSplash() || iType.isFluidContainer()) {
			if (!readPersistedItemCount(stream, _count)) {
				return nullptr;
			}
		}
	}
	// Converted IDs can point at a plain ItemType in the active items.otb. The
	// persisted OTBM attributes are authoritative: retain the dynamic type so a
	// reopen/save cycle cannot discard Destination, House Door ID, the Depot/Town
	// association, or a Podium outfit.
	if (specialAttributes.hasTeleportDestination) {
		return newd Teleport(_id);
	}
	if (specialAttributes.hasHouseDoorId) {
		return newd Door(_id);
	}
	if (specialAttributes.hasDepotId) {
		return newd Depot(_id);
	}
	if (specialAttributes.hasPodiumOutfit && !iType.isPodium()) {
		return newd Podium(_id);
	}
	return Item::Create(_id, _count);
}

bool Item::readItemAttribute_OTBM(const IOMap& maphandle, OTBM_ItemAttribute attr, BinaryNode* stream) {
	switch (attr) {
		case OTBM_ATTR_COUNT: {
			uint16_t subtype;
			if (!readPersistedItemCount(stream, subtype)) {
				return false;
			}
			if (!hasSubtypeKind(SUBTYPE_STACK_COUNT) && !hasSubtypeKind(SUBTYPE_FLUID)) {
				addSubtypeKind(SUBTYPE_PERSISTED_COUNT_OR_FLUID);
			}
			addSubtypeAttribute(SUBTYPE_ATTR_COUNT);
			setSubtype(subtype);
			break;
		}
		case OTBM_ATTR_ACTION_ID: {
			uint16_t aid;
			if (!stream->getU16(aid)) {
				return false;
			}
			setActionID(aid);
			break;
		}
		case OTBM_ATTR_UNIQUE_ID: {
			uint16_t uid;
			if (!stream->getU16(uid)) {
				return false;
			}
			setUniqueID(uid);
			break;
		}
		case OTBM_ATTR_CHARGES: {
			uint16_t charges;
			if (!stream->getU16(charges)) {
				return false;
			}
			addSubtypeKind(SUBTYPE_CHARGES);
			addSubtypeAttribute(SUBTYPE_ATTR_CHARGES);
			setSubtype(charges);
			break;
		}
		case OTBM_ATTR_TEXT: {
			std::string text;
			if (!stream->getString(text)) {
				return false;
			}
			setText(text);
			break;
		}
		case OTBM_ATTR_DESC: {
			std::string text;
			if (!stream->getString(text)) {
				return false;
			}
			setDescription(text);
			break;
		}
		case OTBM_ATTR_RUNE_CHARGES: {
			uint8_t subtype;
			if (!stream->getU8(subtype)) {
				return false;
			}
			addSubtypeKind(SUBTYPE_CHARGES);
			addSubtypeAttribute(SUBTYPE_ATTR_RUNE_CHARGES);
			setSubtype(subtype);
			break;
		}
		case OTBM_ATTR_TIER: {
			uint8_t tier;
			if (!stream->getU8(tier)) {
				return false;
			}
			setTier(static_cast<uint16_t>(tier));
			break;
		}
		case OTBM_ATTR_WRITTENDATE: {
			uint32_t writtenDate = 0;
			if (!stream->getU32(writtenDate)) {
				return false;
			}
			setAttribute(WRITTEN_DATE_ATTRIBUTE, static_cast<int32_t>(writtenDate));
			break;
		}
		case OTBM_ATTR_WRITTENBY: {
			std::string writer;
			if (!stream->getString(writer)) {
				return false;
			}
			setAttribute(WRITTEN_BY_ATTRIBUTE, writer);
			break;
		}
		case OTBM_ATTR_DURATION:
		case OTBM_ATTR_SLEEPERGUID:
		case OTBM_ATTR_SLEEPSTART:
			// Runtime/deprecated server state. It is valid in older TFS maps but
			// has no editable representation in NexaMap.
			return stream->skip(4);
		case OTBM_ATTR_DECAYING_STATE:
			return stream->skip(1);

		// The following *should* be handled in the derived classes
		// However, we still need to handle them here since otherwise things
		// will break horribly
		case OTBM_ATTR_DEPOT_ID:
			return stream->skip(2);
		case OTBM_ATTR_HOUSEDOORID:
			return stream->skip(1);
		case OTBM_ATTR_TELE_DEST:
			return stream->skip(5);
		case OTBM_ATTR_PODIUMOUTFIT:
			return stream->skip(15);
		default:
			return false;
	}
	return true;
}

bool Item::unserializeAttributes_OTBM(const IOMap& maphandle, BinaryNode* stream) {
	uint8_t attribute;
	while (stream->getU8(attribute)) {
		if (attribute == OTBM_ATTR_ATTRIBUTE_MAP) {
			if (!ItemAttributes::unserializeAttributeMap(maphandle, stream)) {
				return false;
			}
		} else if (!readItemAttribute_OTBM(maphandle, static_cast<OTBM_ItemAttribute>(attribute), stream)) {
			return false;
		}
	}
	return true;
}

bool Item::unserializeItemNode_OTBM(const IOMap& maphandle, BinaryNode* node) {
	return unserializeAttributes_OTBM(maphandle, node);
}

void Item::serializeItemAttributes_OTBM(const IOMap& maphandle, NodeFileWriteHandle& stream) const {
	if (maphandle.version.otbm >= MAP_OTBM_2) {
		if (shouldSerializeCountSubtype()) {
			stream.addU8(OTBM_ATTR_COUNT);
			writePersistedItemCount(stream, getSubtype());
		}
	}
	if (hasSubtypeAttribute(SUBTYPE_ATTR_CHARGES)) {
		stream.addU8(OTBM_ATTR_CHARGES);
		stream.addU16(getSubtype());
	}
	if (hasSubtypeAttribute(SUBTYPE_ATTR_RUNE_CHARGES)) {
		stream.addU8(OTBM_ATTR_RUNE_CHARGES);
		stream.addU8(getSubtype());
	}

	const int32_t* writtenDate = getIntegerAttribute(WRITTEN_DATE_ATTRIBUTE);
	const std::string* writtenBy = getStringAttribute(WRITTEN_BY_ATTRIBUTE);
	if (writtenDate) {
		stream.addU8(OTBM_ATTR_WRITTENDATE);
		stream.addU32(static_cast<uint32_t>(*writtenDate));
	}
	if (writtenBy) {
		stream.addU8(OTBM_ATTR_WRITTENBY);
		stream.addString(*writtenBy);
	}

	if (maphandle.version.otbm == MAP_OTBM_4 || maphandle.version.otbm > MAP_OTBM_5) {
		if (writtenDate || writtenBy) {
			// Already written above: servers would read the map copies as custom keys.
			ItemAttributes others(*this);
			others.eraseAttribute(WRITTEN_DATE_ATTRIBUTE);
			others.eraseAttribute(WRITTEN_BY_ATTRIBUTE);
			if (!others.getAttributes().empty()) {
				stream.addU8(OTBM_ATTR_ATTRIBUTE_MAP);
				others.serializeAttributeMap(maphandle, stream);
			}
		} else if (attributes && !attributes->empty()) {
			stream.addU8(OTBM_ATTR_ATTRIBUTE_MAP);
			serializeAttributeMap(maphandle, stream);
		}
	} else {
		if (subtypeAttributes == SUBTYPE_ATTR_NONE && maphandle.version.client >= CLIENT_VERSION_820 && hasSubtypeKind(SUBTYPE_CHARGES)) {
			stream.addU8(OTBM_ATTR_CHARGES);
			stream.addU16(getSubtype());
		}

		uint16_t actionId = getActionID();
		if (actionId > 0) {
			stream.addU8(OTBM_ATTR_ACTION_ID);
			stream.addU16(actionId);
		}

		uint16_t uniqueId = getUniqueID();
		if (uniqueId > 0) {
			stream.addU8(OTBM_ATTR_UNIQUE_ID);
			stream.addU16(uniqueId);
		}

		const std::string& text = getText();
		if (!text.empty()) {
			stream.addU8(OTBM_ATTR_TEXT);
			stream.addString(text);
		}

		const std::string& description = getDescription();
		if (!description.empty()) {
			stream.addU8(OTBM_ATTR_DESC);
			stream.addString(description);
		}

		uint16_t tier = getTier();
		if (tier > 0) {
			stream.addU8(OTBM_ATTR_TIER);
			stream.addU8(static_cast<uint8_t>(tier));
		}
	}
}

bool Item::serializeItemCompact_OTBM(const IOMap& maphandle, NodeFileWriteHandle& stream) const {
	uint16_t storedId;
	if (!maphandle.encodeStoredItemId(id, storedId) || !stream.addU16(storedId)) {
		return false;
	}

	/* This is impossible
	const ItemType& iType = g_items[id];

	if(iType.stackable || iType.isSplash() || iType.isFluidContainer()){
		stream.addU8(getSubtype());
	}
	*/
	return true;
}

bool Item::serializeItemNode_OTBM(const IOMap& maphandle, NodeFileWriteHandle& file) const {
	uint16_t storedId;
	if (!maphandle.encodeStoredItemId(id, storedId)) {
		return false;
	}
	file.addNode(OTBM_ITEM);
	file.addU16(storedId);
	if (maphandle.version.otbm == MAP_OTBM_1) {
		if (shouldSerializeCountSubtype()) {
			writePersistedItemCount(file, getSubtype());
		}
	}
	serializeItemAttributes_OTBM(maphandle, file);
	file.endNode();
	return true;
}

// ============================================================================
// Teleport

bool Teleport::readItemAttribute_OTBM(const IOMap& maphandle, OTBM_ItemAttribute attribute, BinaryNode* stream) {
	if (OTBM_ATTR_TELE_DEST == attribute) {
		uint16_t x, y;
		uint8_t z;
		if (!stream->getU16(x) || !stream->getU16(y) || !stream->getU8(z)) {
			return false;
		}
		// The rest of the item is still good, so only the destination is dropped.
		if (z > MAP_MAX_LAYER) {
			++maphandle.invalidTeleportDestinations;
			return true;
		}
		destination = Position(x, y, z);
		return true;
	} else {
		return Item::readItemAttribute_OTBM(maphandle, attribute, stream);
	}
}

void Teleport::serializeItemAttributes_OTBM(const IOMap& maphandle, NodeFileWriteHandle& stream) const {
	Item::serializeItemAttributes_OTBM(maphandle, stream);

	stream.addByte(OTBM_ATTR_TELE_DEST);
	stream.addU16(destination.x);
	stream.addU16(destination.y);
	stream.addU8(destination.z);
}

// ============================================================================
// Door

bool Door::readItemAttribute_OTBM(const IOMap& maphandle, OTBM_ItemAttribute attribute, BinaryNode* stream) {
	if (OTBM_ATTR_HOUSEDOORID == attribute) {
		uint8_t id = 0;
		if (!stream->getU8(id)) {
			return false;
		}
		doorId = id;
		return true;
	} else {
		return Item::readItemAttribute_OTBM(maphandle, attribute, stream);
	}
}

void Door::serializeItemAttributes_OTBM(const IOMap& maphandle, NodeFileWriteHandle& stream) const {
	Item::serializeItemAttributes_OTBM(maphandle, stream);
	if (doorId) {
		stream.addByte(OTBM_ATTR_HOUSEDOORID);
		stream.addU8(doorId);
	}
}

DoorType Door::getDoorType() const {
	WallBrush* wb = getWallBrush();
	if (!wb) {
		return WALL_UNDEFINED;
	}

	return wb->getDoorTypeFromID(id);
}

bool Door::isRealDoor() const {
	const DoorType& dt = getDoorType();
	// doors with no wallbrush will appear as WALL_UNDEFINED
	// this is for compatibility
	return dt == WALL_UNDEFINED || dt == WALL_DOOR_NORMAL || dt == WALL_DOOR_LOCKED || dt == WALL_DOOR_QUEST || dt == WALL_DOOR_MAGIC || dt == WALL_DOOR_NORMAL_ALT;
}

uint8_t Door::getDoorID() const {
	return doorId;
}

void Door::setDoorID(uint8_t id) {
	doorId = id;
}

// ============================================================================
// Depots

bool Depot::readItemAttribute_OTBM(const IOMap& maphandle, OTBM_ItemAttribute attribute, BinaryNode* stream) {
	if (OTBM_ATTR_DEPOT_ID == attribute) {
		uint16_t id = 0;
		if (!stream->getU16(id)) {
			return false;
		}
		depotId = id;
		return true;
	} else {
		return Item::readItemAttribute_OTBM(maphandle, attribute, stream);
	}
}

void Depot::serializeItemAttributes_OTBM(const IOMap& maphandle, NodeFileWriteHandle& stream) const {
	Item::serializeItemAttributes_OTBM(maphandle, stream);
	if (depotId) {
		stream.addByte(OTBM_ATTR_DEPOT_ID);
		stream.addU16(depotId);
	}
}

// ============================================================================
// Container

bool Container::unserializeItemNode_OTBM(const IOMap& maphandle, BinaryNode* node) {
	if (!Item::unserializeAttributes_OTBM(maphandle, node)) {
		return false;
	}

	BinaryNode* child = node->getChild();
	return !child || readChildNodes_OTBM(maphandle, child);
}

bool Container::readChildNodes_OTBM(const IOMap& maphandle, BinaryNode* child) {
	do {
		uint8_t type;
		if (!child->getByte(type)) {
			return false;
		}

		if (type != OTBM_ITEM) {
			return false;
		}

		Item* item = Item::Create_OTBM(maphandle, child, nullptr, true);
		if (!item) {
			return false;
		}

		if (!item->unserializeItemNode_OTBM(maphandle, child)) {
			delete item;
			return false;
		}

		item = keepUnexpectedChildren(maphandle, item, child);
		if (!item) {
			return false;
		}
		contents.push_back(item);
	} while (child->advance());
	return true;
}

bool Container::serializeItemNode_OTBM(const IOMap& maphandle, NodeFileWriteHandle& file) const {
	uint16_t storedId;
	if (!maphandle.encodeStoredItemId(id, storedId)) {
		return false;
	}
	file.addNode(OTBM_ITEM);
	file.addU16(storedId);
	if (maphandle.version.otbm == MAP_OTBM_1) {
		// In the ludicrous event that an item is a container AND stackable, we have to do this. :p
		if (shouldSerializeCountSubtype()) {
			writePersistedItemCount(file, getSubtype());
		}
	}

	serializeItemAttributes_OTBM(maphandle, file);
	for (Item* item : contents) {
		if (!item->serializeItemNode_OTBM(maphandle, file)) {
			return false;
		}
	}

	file.endNode();
	return true;
}

// ============================================================================
// Podium

bool Podium::readItemAttribute_OTBM(const IOMap& maphandle, OTBM_ItemAttribute attribute, BinaryNode* stream) {
	if (OTBM_ATTR_PODIUMOUTFIT == attribute) {
		uint8_t flags;
		uint8_t direction;

		uint16_t lookType;
		uint8_t lookHead;
		uint8_t lookBody;
		uint8_t lookLegs;
		uint8_t lookFeet;
		uint8_t lookAddon;

		uint16_t lookMount;
		uint8_t lookMountHead;
		uint8_t lookMountBody;
		uint8_t lookMountLegs;
		uint8_t lookMountFeet;

		if (
			// podium settings
			stream->getU8(flags) && stream->getU8(direction) &&

			// outfit
			stream->getU16(lookType) && stream->getU8(lookHead) && stream->getU8(lookBody) && stream->getU8(lookLegs) && stream->getU8(lookFeet) && stream->getU8(lookAddon) &&

			// mount
			stream->getU16(lookMount) && stream->getU8(lookMountHead) && stream->getU8(lookMountBody) && stream->getU8(lookMountLegs) && stream->getU8(lookMountFeet)
		) { //"if" condition ends here

			setShowOutfit((flags & PODIUM_SHOW_OUTFIT) != 0);
			setShowMount((flags & PODIUM_SHOW_MOUNT) != 0);
			setShowPlatform((flags & PODIUM_SHOW_PLATFORM) != 0);

			setDirection(static_cast<Direction>(direction));

			struct Outfit newOutfit = Outfit();
			newOutfit.lookType = static_cast<int>(lookType);
			newOutfit.lookHead = static_cast<int>(lookHead);
			newOutfit.lookBody = static_cast<int>(lookBody);
			newOutfit.lookLegs = static_cast<int>(lookLegs);
			newOutfit.lookFeet = static_cast<int>(lookFeet);
			newOutfit.lookAddon = static_cast<int>(lookAddon);
			newOutfit.lookMount = static_cast<int>(lookMount);
			newOutfit.lookMountHead = static_cast<int>(lookMountHead);
			newOutfit.lookMountBody = static_cast<int>(lookMountBody);
			newOutfit.lookMountLegs = static_cast<int>(lookMountLegs);
			newOutfit.lookMountFeet = static_cast<int>(lookMountFeet);
			setOutfit(newOutfit);
			return true;
		}
		return false;
	} else {
		return Item::readItemAttribute_OTBM(maphandle, attribute, stream);
	}
}

void Podium::serializeItemAttributes_OTBM(const IOMap& maphandle, NodeFileWriteHandle& stream) const {
	Item::serializeItemAttributes_OTBM(maphandle, stream);

	uint8_t flags = PODIUM_SHOW_OUTFIT * static_cast<uint8_t>(showOutfit) + PODIUM_SHOW_MOUNT * static_cast<uint8_t>(showMount) + PODIUM_SHOW_PLATFORM * static_cast<uint8_t>(showPlatform);

	stream.addByte(OTBM_ATTR_PODIUMOUTFIT);
	stream.addU8(flags);
	stream.addU8(direction);

	stream.addU16(outfit.lookType);
	stream.addU8(outfit.lookHead);
	stream.addU8(outfit.lookBody);
	stream.addU8(outfit.lookLegs);
	stream.addU8(outfit.lookFeet);
	stream.addU8(outfit.lookAddon);

	stream.addU16(outfit.lookMount);
	stream.addU8(outfit.lookMountHead);
	stream.addU8(outfit.lookMountBody);
	stream.addU8(outfit.lookMountLegs);
	stream.addU8(outfit.lookMountFeet);
}

/*
	OTBM_ROOTV1
	|
	|--- OTBM_MAP_DATA
	|	|
	|	|--- OTBM_TILE_AREA
	|	|	|--- OTBM_TILE
	|	|	|--- OTBM_TILE_SQUARE (not implemented)
	|	|	|--- OTBM_TILE_REF (not implemented)
	|	|	|--- OTBM_HOUSETILE
	|	|
	|	|--- OTBM_SPAWNS (not implemented)
	|	|	|--- OTBM_SPAWN_AREA (not implemented)
	|	|	|--- OTBM_MONSTER (not implemented)
	|	|
	|	|--- OTBM_TOWNS
	|		|--- OTBM_TOWN
	|
	|--- OTBM_ITEM_DEF (not implemented)
*/

static bool isWildcardOtbmIdentifier(const uint8_t* data) {
	return data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 0;
}

static bool hasValidOtbmPrefix(const uint8_t* data, size_t size) {
	if (size < 5) {
		return false;
	}
	if (!isWildcardOtbmIdentifier(data) && memcmp(data, "OTBM", 4) != 0) {
		return false;
	}
	return data[4] == NODE_START;
}

static bool checkOtbmMemoryBudget(const OTBMMemoryBudgetCheck& memoryBudgetCheck, const char* phase, uint64_t pendingBytes, std::string& readError) {
	return !memoryBudgetCheck || memoryBudgetCheck(phase, pendingBytes, readError);
}

static bool isGzipOtbmInput(const FileName& filename, bool& isGzip, std::string& readError) {
	FileReadHandle file(nstr(filename.GetFullPath()));
	if (!file.isOk()) {
		readError = "Couldn't open file for reading: " + file.getErrorMessage();
		return false;
	}
	if (file.size() < 2) {
		readError = "Could not read OTBM file header.";
		return false;
	}

	uint8_t prefix[2] = { 0, 0 };
	if (!file.getRAW(prefix, sizeof(prefix))) {
		readError = "Couldn't read file: " + file.getErrorMessage();
		return false;
	}
	isGzip = prefix[0] == 0x1F && prefix[1] == 0x8B;
	return true;
}

static bool readOtbmBytes(const FileName& filename, std::vector<uint8_t>& output, std::string& readError, const OTBMMemoryBudgetCheck& memoryBudgetCheck = {}) {
	constexpr size_t MAX_OTBM_SIZE = 512ull * 1024 * 1024;

	FileReadHandle file(nstr(filename.GetFullPath()));
	if (!file.isOk()) {
		readError = "Couldn't open file for reading: " + file.getErrorMessage();
		return false;
	}

	const size_t fileSize = file.size();
	if (fileSize < 2) {
		readError = "Could not read OTBM file header.";
		return false;
	}
	if (fileSize > MAX_OTBM_SIZE) {
		readError = "OTBM input exceeds the 512 MiB safety limit.";
		return false;
	}
	if (!checkOtbmMemoryBudget(memoryBudgetCheck, "before reading the OTBM input", fileSize, readError)) {
		return false;
	}
	std::vector<uint8_t> bytes;
	try {
		bytes.resize(fileSize);
	} catch (const std::bad_alloc&) {
		readError = "Not enough memory to read the OTBM file.";
		return false;
	} catch (const std::length_error&) {
		readError = "The OTBM file is too large to fit in memory.";
		return false;
	}
	if (!file.getRAW(bytes.data(), bytes.size())) {
		readError = "Couldn't read file: " + file.getErrorMessage();
		return false;
	}
	if (bytes[0] != 0x1F || bytes[1] != 0x8B) {
		output = std::move(bytes);
		return true;
	}
	if (bytes.size() > std::numeric_limits<uInt>::max()) {
		readError = "Compressed OTBM input is too large for the native gzip decoder.";
		return false;
	}

	z_stream stream {};
	stream.next_in = bytes.data();
	stream.avail_in = static_cast<uInt>(bytes.size());
	const int initResult = inflateInit2(&stream, MAX_WBITS + 16);
	if (initResult != Z_OK) {
		readError = "Could not initialize the native gzip decoder.";
		return false;
	}

	constexpr size_t OUTPUT_CHUNK_SIZE = 1024 * 1024;
	std::vector<uint8_t> inflated;

	// The gzip trailer carries the uncompressed size in its last four bytes.
	// Untrusted and only modulo 2^32, so it is used purely as a reserve hint: the
	// growth loop below still handles the case where it is wrong. Getting it right
	// turns a few hundred-megabyte reallocations into one allocation.
	if (bytes.size() >= 4) {
		uint32_t isize = 0;
		std::memcpy(&isize, bytes.data() + bytes.size() - sizeof(isize), sizeof(isize));
		// The hint is one large allocation, so it has to clear the same budget the
		// loop below clears per chunk. A rejection drops only the hint: the growth
		// path still runs and reports the budget error itself if the decompressed
		// map really does not fit. The error goes to a scratch string so a refused
		// hint cannot leave a stale message behind on an otherwise fine load.
		std::string hintError;
		if (isize > 0 && isize <= MAX_OTBM_SIZE
			&& checkOtbmMemoryBudget(memoryBudgetCheck, "before reserving the decompressed OTBM", isize, hintError)) {
			try {
				inflated.reserve(isize);
			} catch (const std::bad_alloc&) {
				// A bad hint must not fail the load; fall back to growing in chunks.
			}
		}
	}

	int inflateResult = Z_OK;
	do {
		if (inflated.size() >= MAX_OTBM_SIZE) {
			inflateEnd(&stream);
			readError = "Decompressed OTBM exceeds the 512 MiB safety limit.";
			return false;
		}
		const size_t offset = inflated.size();
		const size_t chunkSize = std::min(OUTPUT_CHUNK_SIZE, MAX_OTBM_SIZE - offset);
		if (!checkOtbmMemoryBudget(memoryBudgetCheck, "while decompressing the OTBM input", chunkSize, readError)) {
			inflateEnd(&stream);
			return false;
		}
		try {
			inflated.resize(offset + chunkSize);
		} catch (const std::bad_alloc&) {
			inflateEnd(&stream);
			readError = "Not enough memory to decompress the OTBM file.";
			return false;
		} catch (const std::length_error&) {
			inflateEnd(&stream);
			readError = "Decompressed OTBM is too large to fit in memory.";
			return false;
		}
		stream.next_out = inflated.data() + offset;
		stream.avail_out = static_cast<uInt>(chunkSize);
		inflateResult = inflate(&stream, Z_NO_FLUSH);
		const size_t produced = chunkSize - stream.avail_out;
		inflated.resize(offset + produced);
		if (inflateResult != Z_OK && inflateResult != Z_STREAM_END) {
			const std::string decoderMessage = stream.msg ? stream.msg : "invalid or truncated gzip stream";
			inflateEnd(&stream);
			readError = "Could not decompress gzip OTBM: " + decoderMessage + ".";
			return false;
		}
	} while (inflateResult != Z_STREAM_END);
	inflateEnd(&stream);

	output = std::move(inflated);
	return true;
}

bool IOMapOTBM::getVersionInfo(const FileName& filename, MapVersion& out_ver, uint32_t* itemMajorVersion, const OTBMMemoryBudgetCheck& memoryBudgetCheck) {
	OTBMFileMetadata metadata;
	if (!getFileMetadata(filename, metadata, memoryBudgetCheck)) {
		return false;
	}
	out_ver = metadata.version;
	if (itemMajorVersion) {
		*itemMajorVersion = metadata.itemMajorVersion;
	}
	return true;
}

bool IOMapOTBM::getFileMetadata(const FileName& filename, OTBMFileMetadata& metadata, const OTBMMemoryBudgetCheck& memoryBudgetCheck) {
	bool isGzip = false;
	std::string readError;
	if (!isGzipOtbmInput(filename, isGzip, readError)) {
		return false;
	}
	if (!isGzip) {
		DiskNodeFileReadHandle f(nstr(filename.GetFullPath()), StringVector(1, "OTBM"));
		return f.isOk() && getFileMetadata(&f, metadata);
	}

	std::vector<uint8_t> otbmBuffer;
	if (!readOtbmBytes(filename, otbmBuffer, readError, memoryBudgetCheck) || !hasValidOtbmPrefix(otbmBuffer.data(), otbmBuffer.size())) {
		return false;
	}
	// The buffer is already resident and was budgeted before allocation. Passing
	// its size here would count the same memory twice.
	if (!checkOtbmMemoryBudget(memoryBudgetCheck, "before parsing the OTBM header", 0, readError)) {
		return false;
	}

	MemoryNodeFileReadHandle f(otbmBuffer.data() + 4, otbmBuffer.size() - 4);
	return getFileMetadata(&f, metadata);
}

bool IOMapOTBM::getVersionInfo(NodeFileReadHandle* f, MapVersion& out_ver, uint32_t* itemMajorVersion) {
	OTBMFileMetadata metadata;
	if (!getFileMetadata(f, metadata)) {
		return false;
	}
	out_ver = metadata.version;
	if (itemMajorVersion) {
		*itemMajorVersion = metadata.itemMajorVersion;
	}
	return true;
}

bool IOMapOTBM::getFileMetadata(NodeFileReadHandle* f, OTBMFileMetadata& metadata) {
	BinaryNode* root = f->getRootNode();
	if (!root) {
		return false;
	}

	root->skip(1); // Skip the type byte

	uint16_t u16;
	uint32_t u32;

	if (!root->getU32(u32)) { // Version
		return false;
	}
	metadata.version.otbm = (MapVersionID)u32;

	root->getU16(u16); // map size X
	root->getU16(u16); // map size Y
	if (!root->getU32(u32)) { // OTB major version
		return false;
	}
	metadata.itemMajorVersion = u32;

	if (!root->getU32(u32)) { // OTB minor version
		return false;
	}

	metadata.itemMinorVersion = u32;
	metadata.version.client = ClientVersionID(u32);

	BinaryNode* mapHeader = root->getChild();
	uint8_t nodeType = 0;
	if (!mapHeader || !mapHeader->getU8(nodeType) || nodeType != OTBM_MAP_DATA) {
		return true;
	}
	uint8_t attribute = 0;
	while (mapHeader->getU8(attribute)) {
		std::string value;
		switch (attribute) {
			case OTBM_ATTR_DESCRIPTION:
			case OTBM_ATTR_EXT_HOUSE_FILE:
				if (!mapHeader->getString(value)) {
					return false;
				}
				break;
			case OTBM_ATTR_EXT_SPAWN_FILE:
				if (!mapHeader->getString(value)) {
					return false;
				}
				metadata.spawnFile = PathEncoding::SidecarBaseName(value);
				break;
			case OTBM_ATTR_EXT_SPAWN_NPC_FILE:
				if (!mapHeader->getString(value)) {
					return false;
				}
				metadata.spawnNpcFile = PathEncoding::SidecarBaseName(value);
				break;
			case OTBM_ATTR_EXT_ZONE_FILE:
				if (!mapHeader->getString(value)) {
					return false;
				}
				metadata.zoneFile = PathEncoding::SidecarBaseName(value);
				break;
			default:
				// Header attributes are not length-prefixed as a group. Stop at
				// an unknown extension without guessing its representation.
				return true;
		}
	}
	return true;
}

bool IOMapOTBM::checkMemoryBudget(const char* phase, uint64_t pendingBytes) {
	if (!memoryBudgetCheck) {
		return true;
	}
	std::string budgetError;
	if (memoryBudgetCheck(phase, pendingBytes, budgetError)) {
		return true;
	}
	error("%s", wxstr(budgetError));
	return false;
}

struct IOMapOTBM::LoadContext {
	// Never shared between files or resource sessions. A detached template
	// amortizes the common ground-only record over millions of positions.
	std::vector<std::unique_ptr<Tile>> groundTemplates;
	std::atomic<int> progress { 0 };
	std::atomic<bool> cancelled { false };
	bool background = false;
};

bool IOMapOTBM::reportLoadProgress(LoadContext& context) {
	if (!progressSource) {
		return true;
	}
	const size_t total = progressSource->size();
	if (total == 0) {
		return true;
	}
	const auto done = static_cast<int32_t>(100.0 * progressSource->tell() / total);
	if (context.background) {
		context.progress.store(std::min<int32_t>(99, done), std::memory_order_relaxed);
		return !context.cancelled.load(std::memory_order_relaxed);
	}
	if (g_gui.SetLoadDone(std::min<int32_t>(99, done))) {
		return true;
	}
	error("Map loading was cancelled.");
	return false;
}

bool IOMapOTBM::loadMapData(Map& map, const FileName& filename) {
	if (!checkMemoryBudget("before loading the OTBM")) {
		return false;
	}

	bool isGzip = false;
	std::string readError;
	if (!isGzipOtbmInput(filename, isGzip, readError)) {
		error("%s", wxstr(readError));
		return false;
	}
	if (!isGzip) {
		// Regular OTBM files can be parsed through the existing 32 KiB disk cache.
		// Large maps therefore do not need a second, file-sized in-memory copy.
		DiskNodeFileReadHandle f(nstr(filename.GetFullPath()), StringVector(1, "OTBM"));
		if (!f.isOk()) {
			error("File magic number not recognized.");
			return false;
		}
		// Validate the complete node stream concurrently with decoding. This
		// uses an independent file cursor and a bounded 1 MiB buffer.
		std::stop_source validationStop;
		std::future<bool> validation;
		if (f.size() >= 8 * 1024 * 1024 && !memoryBudgetCheck && !hasItemIdCodec()) {
			try {
				validation = std::async(std::launch::async, [filename, stop = validationStop.get_token()] {
					return otbmFileIsComplete(filename, stop);
				});
			} catch (const std::system_error& exception) {
				error("Could not start map validation: %s", wxString::FromUTF8(exception.what()));
				return false;
			}
		}
		const bool decoded = loadMap(map, f);
		if (validation.valid()) {
			// An async future joins on destruction. Stop at the next block on
			// decode failure and keep the dialog alive during any pending I/O.
			if (!decoded) {
				validationStop.request_stop();
			}
			while (wxIsMainThread() && validation.wait_for(std::chrono::milliseconds(40)) == std::future_status::timeout) {
				if (!g_gui.SetLoadIndeterminate(validationStop.stop_requested() ? "Stopping map validation..." : "Validating map...")) {
					validationStop.request_stop();
				}
			}
		}
		if (!decoded) {
			return false; // Preserve the decoder's original error.
		}
		if (validationStop.stop_requested()) {
			error("Map loading was cancelled.");
			return false;
		}
		if (!(validation.valid() ? validation.get() : otbmFileIsComplete(filename))) {
			error("%s", TRUNCATED_OTBM_MESSAGE);
			return false;
		}
		if (!checkMemoryBudget("after parsing the OTBM")) {
			return false;
		}
		map.mapVersion = version;
		return true;
	}

	// Crystal may store gzip data under the regular .otbm extension. Compressed
	// input still needs an in-memory decompression buffer.
	std::vector<uint8_t> otbmBuffer;
	if (!readOtbmBytes(filename, otbmBuffer, readError, memoryBudgetCheck)) {
		error("%s", wxstr(readError));
		return false;
	}
	const size_t otbmSize = otbmBuffer.size();
	// readOtbmBytes already budgeted and allocated this buffer.
	if (!checkMemoryBudget("before parsing the OTBM")) {
		return false;
	}

	if (!hasValidOtbmPrefix(otbmBuffer.data(), otbmSize)) {
		error("File magic number not recognized.");
		return false;
	}

	MemoryNodeFileReadHandle f(otbmBuffer.data() + 4, otbmSize - 4);
	if (!loadMap(map, f)) {
		return false;
	}
	OtbmNodeBalance balance;
	balance.feed(otbmBuffer.data() + 4, otbmSize - 4);
	if (!balance.isComplete()) {
		error("%s", TRUNCATED_OTBM_MESSAGE);
		return false;
	}
	if (!checkMemoryBudget("after parsing the OTBM")) {
		return false;
	}
	map.mapVersion = version;
	return true;
}

bool IOMapOTBM::loadMap(Map& map, const FileName& filename) {
	if (!loadMapData(map, filename)) {
		return false;
	}

	map.housefile = resolveSidecarName(filename, map.housefile);
	map.zonefile = resolveSidecarName(filename, map.zonefile);
	map.spawnfile = resolveSidecarName(filename, map.spawnfile);
	map.spawnNpcFile = resolveSidecarName(filename, map.spawnNpcFile);

	const std::filesystem::path directory = sidecarDirectory(filename);
	// A file that did not load must survive the next save, or it is replaced
	// with empty metadata. Default names are recorded too: nothing was loaded
	// from a file already sitting there, and saving would overwrite it.
	auto recordUnloaded = [&](const std::string& name) {
		if (!name.empty()) {
			map.addUnloadedSidecar(directory / PathEncoding::FromUtf8(name));
		}
	};

	// Read auxilliary files
	if (!loadHouses(map, filename)) {
		warning("Failed to load houses.");
		recordUnloaded(map.housefile);
		map.housefile = nstr(filename.GetName()) + "-house.xml";
		recordUnloaded(map.housefile);
	}

	if (map.zonefile.empty()) {
		map.zonefile = nstr(filename.GetName()) + "-zones.xml";
	}
	if (!loadZones(map, filename)) {
		warning("Failed to load zones.");
		recordUnloaded(map.zonefile);
	}

	const SpawnLoadStatus spawnStatus = loadSpawns(map, filename);
	if (spawnStatus == SpawnLoadStatus::Cancelled) {
		error("Map loading was cancelled while choosing spawn files.");
		return false;
	}
	if (spawnStatus == SpawnLoadStatus::Unavailable) {
		warning("Failed to load spawns.");
		recordUnloaded(map.spawnfile);
		recordUnloaded(map.spawnNpcFile);
		if (map.getStorageFormat() == MapStorageFormat::CanaryCrystal || version.otbm >= MAP_OTBM_5) {
			map.spawnfile = nstr(filename.GetName()) + "-monster.xml";
			map.spawnNpcFile = nstr(filename.GetName()) + "-npc.xml";
			map.spawnFormat = SpawnFormat::CanaryCrystal;
		} else {
			map.spawnfile = nstr(filename.GetName()) + "-spawn.xml";
			map.spawnNpcFile.clear();
			map.spawnFormat = SpawnFormat::Tfs;
		}
		recordUnloaded(map.spawnfile);
		recordUnloaded(map.spawnNpcFile);
	}

	if (!loadWaypoints(map, filename)) {
		// just assume the map did not have this file before
		// warning("Failed to load waypoints.");
		map.waypointfile = nstr(filename.GetName()) + "-waypoint.xml";
	}
	if (!loadWaypointGroups(map, filename)) {
		warning("Failed to load waypoint groups.");
		recordUnloaded(nstr(filename.GetName()) + "-waypoint-groups.xml");
	}
	return true;
}

std::string IOMapOTBM::resolveSidecarName(const FileName& mapFile, const std::string& name) {
	if (name.empty()) {
		return name;
	}
	const std::filesystem::path directory = sidecarDirectory(mapFile);
	const std::filesystem::path reference = PathEncoding::FromUtf8(name);
	std::error_code ec;
	if (reference.has_parent_path() || std::filesystem::exists(directory / reference, ec)) {
		return name;
	}
	const std::string wanted = as_lower_str(name);
	std::string match;
	int matches = 0;
	for (std::filesystem::directory_iterator iterator(directory, ec), end; !ec && iterator != end; iterator.increment(ec)) {
		const std::string candidate = pathToUtf8(iterator->path().filename());
		if (as_lower_str(candidate) == wanted) {
			match = candidate;
			++matches;
		}
	}
	return matches == 1 ? match : name;
}

void IOMapOTBM::readMapHeaderAttributes(BinaryNode* mapHeaderNode, Map& map) {
	// These names are saved over on the next Save, so they must stay in the map's folder.
	auto confineToMapFolder = [&](std::string& name) {
		std::string reduced = PathEncoding::SidecarBaseName(name);
		if (reduced != name) {
			warning("The map header names the file \"%s\" outside the map folder, using \"%s\" there instead.", wxstr(name), wxstr(reduced));
			name = std::move(reduced);
		}
	};

	uint8_t attribute;
	while (mapHeaderNode->getU8(attribute)) {
		switch (attribute) {
			case OTBM_ATTR_DESCRIPTION: {
				if (!mapHeaderNode->getString(map.description)) {
					warning("Invalid map description tag");
				}
				// std::cout << "Map description: " << mapDescription << std::endl;
				break;
			}
			case OTBM_ATTR_EXT_SPAWN_FILE: {
				if (!mapHeaderNode->getString(map.spawnfile)) {
					warning("Invalid map spawnfile tag");
				}
				confineToMapFolder(map.spawnfile);
				break;
			}
			case OTBM_ATTR_EXT_HOUSE_FILE: {
				if (!mapHeaderNode->getString(map.housefile)) {
					warning("Invalid map housefile tag");
				}
				confineToMapFolder(map.housefile);
				break;
			}
			case OTBM_ATTR_EXT_ZONE_FILE: {
				if (!mapHeaderNode->getString(map.zonefile)) {
					warning("Invalid map zonefile tag");
				}
				confineToMapFolder(map.zonefile);
				break;
			}
			case OTBM_ATTR_EXT_SPAWN_NPC_FILE: {
				if (!mapHeaderNode->getString(map.spawnNpcFile)) {
					warning("Invalid map NPC spawnfile tag");
				}
				confineToMapFolder(map.spawnNpcFile);
				break;
			}
			default: {
				warning("Unknown header node.");
				break;
			}
		}
	}
}

void IOMapOTBM::readTowns(BinaryNode* mapNode, Map& map) {
	for (BinaryNode* townNode = mapNode->getChild(); townNode != nullptr; townNode = townNode->advance()) {
		Town* town = nullptr;
		uint8_t town_type;
		if (!townNode->getByte(town_type)) {
			warning("Invalid town type (1)");
			continue;
		}
		if (town_type != OTBM_TOWN) {
			warning("Invalid town type (2)");
			continue;
		}
		uint32_t town_id;
		if (!townNode->getU32(town_id)) {
			warning("Invalid town id");
			continue;
		}

		town = map.towns.getTown(town_id);
		if (town) {
			warning("Duplicate town id %d, discarding duplicate", town_id);
			continue;
		} else {
			town = newd Town(town_id);
			if (!map.towns.addTown(town)) {
				delete town;
				continue;
			}
		}
		std::string town_name;
		if (!townNode->getString(town_name)) {
			warning("Invalid town name");
			continue;
		}
		town->setName(town_name);
		Position pos;
		uint16_t x;
		uint16_t y;
		uint8_t z;
		if (!townNode->getU16(x) || !townNode->getU16(y) || !townNode->getU8(z)) {
			warning("Invalid town temple position");
			continue;
		}
		pos.x = x;
		pos.y = y;
		pos.z = z;
		if (!pos.isValid()) {
			warning("Town %d has an invalid temple position %d:%d:%d, the temple was not set", town_id, pos.x, pos.y, pos.z);
			continue;
		}
		town->setTemplePosition(pos);
		map.getOrCreateTile(pos)->getLocation()->increaseTownCount();
	}
}

void IOMapOTBM::readWaypoints(BinaryNode* mapNode, Map& map) {
	for (BinaryNode* waypointNode = mapNode->getChild(); waypointNode != nullptr; waypointNode = waypointNode->advance()) {
		uint8_t waypoint_type;
		if (!waypointNode->getByte(waypoint_type)) {
			warning("Invalid waypoint type (1)");
			continue;
		}
		if (waypoint_type != OTBM_WAYPOINT) {
			warning("Invalid waypoint type (2)");
			continue;
		}

		Waypoint wp;

		if (!waypointNode->getString(wp.name)) {
			warning("Invalid waypoint name");
			continue;
		}
		uint16_t x;
		uint16_t y;
		uint8_t z;
		if (!waypointNode->getU16(x) || !waypointNode->getU16(y) || !waypointNode->getU8(z)) {
			warning("Invalid waypoint position");
			continue;
		}
		wp.pos.x = x;
		wp.pos.y = y;
		wp.pos.z = z;

		map.waypoints.addWaypoint(std::make_unique<Waypoint>(wp));
	}
}

bool IOMapOTBM::readTileArea(BinaryNode* mapNode, Map& map, LoadContext& context) {
	RME_PROFILE_SCOPE("IOMapOTBM::readTileArea");
	uint16_t base_x, base_y;
	uint8_t base_z;
	if (!mapNode->getU16(base_x) || !mapNode->getU16(base_y) || !mapNode->getU8(base_z)) {
		warning("Invalid map node, no base coordinate");
		return true;
	}
	// Refused rather than skipped: dropping the area would lose its tiles on the
	// next save, and no valid map has one.
	if (base_z >= MAP_LAYERS) {
		error("The OTBM file is damaged: a tile area at %d:%d is on floor %d, the last floor is %d.", static_cast<int>(base_x), static_cast<int>(base_y), static_cast<int>(base_z), MAP_MAX_LAYER);
		return false;
	}

	Floor* cachedFloor = nullptr;
	int cachedFloorX = -1;
	int cachedFloorY = -1;
	int cachedFloorZ = -1;

	uint32_t tilesRead = 0;
	for (BinaryNode* tileNode = mapNode->getChild(); tileNode != nullptr; tileNode = tileNode->advance()) {
		if (++tilesRead % 2048 == 0) {
			if (!checkMemoryBudget("while parsing OTBM tiles")) {
				return false;
			}
			// A single tile area holds up to 65536 tiles, so reporting only once
			// per batch of areas leaves the window unattended long enough for
			// Windows to ghost it. SetLoadDone throttles itself.
			if (!reportLoadProgress(context)) {
				return false;
			}
		}
		Tile* tile = nullptr;
		uint8_t tile_type;
		if (!tileNode->getByte(tile_type)) {
			warning("Invalid tile type");
			continue;
		}
		if (tile_type == OTBM_TILE || tile_type == OTBM_HOUSETILE) {
			// printf("Start\n");
			uint8_t x_offset, y_offset;
			if (!tileNode->getU8(x_offset) || !tileNode->getU8(y_offset)) {
				warning("Could not read position of tile");
				continue;
			}
			const Position pos(base_x + x_offset, base_y + y_offset, base_z);

			const int floorX = pos.x & ~3;
			const int floorY = pos.y & ~3;
			if (!cachedFloor || cachedFloorX != floorX || cachedFloorY != floorY || cachedFloorZ != pos.z) {
				cachedFloor = map.createLeaf(pos.x, pos.y)->createFloor(pos.x, pos.y, pos.z);
				cachedFloorX = floorX;
				cachedFloorY = floorY;
				cachedFloorZ = pos.z;
			}
			TileLocation* tileLocation = &cachedFloor->locs[(pos.x & 3) * 4 + (pos.y & 3)];

			if (tileLocation->hasTile()) {
				warning("Duplicate tile at %d:%d:%d, discarding duplicate", pos.x, pos.y, pos.z);
				continue;
			}

			// Read the house id before allocating: the discard path below used to
			// `continue` with the tile already allocated and not yet stored in its
			// location, leaking it. Stream order is unchanged.
			uint32_t house_id = 0;
			if (tile_type == OTBM_HOUSETILE && !tileNode->getU32(house_id)) {
				warning("House tile without house data, discarding tile");
				continue;
			}

			// A tile can have an inline ground AND child item nodes. Peek once
			// and pass the first child on to the full decoder on a miss.
			BinaryNode* firstChild = tileNode->getChild();
			const auto& data = tileNode->getNodeData();
			if (!firstChild && tile_type == OTBM_TILE && data.size() == 6 && data[3] == OTBM_ATTR_ITEM && !context.groundTemplates.empty()) {
				uint16_t id;
				std::memcpy(&id, data.data() + 4, sizeof(id));
				const auto& type = g_items[id];
				if (id && type.isGroundTile()) {
					auto& prototype = context.groundTemplates[id];
					if (!prototype) {
						prototype = std::make_unique<Tile>(0, 0, 0);
						prototype->addLoadedItem(Item::Create(id, 0), type);
						prototype->finalizeLoadedState();
					}
					if (map.tryInstallPackedTile(*tileLocation, *prototype)) {
						continue;
					}
				}
			}

			std::unique_ptr<Tile> decoded(map.allocator(tileLocation));
			tile = decoded.get();
			House* house = nullptr;
			if (tile_type == OTBM_HOUSETILE) {
				if (house_id) {
					house = map.houses.getHouse(house_id);
					if (!house) {
						house = newd House(map);
						house->setID(house_id);
						if (!map.houses.addHouse(house)) {
							delete house;
							house = map.houses.getHouse(house_id);
						}
					}
				} else {
					warning("Invalid house id from tile %d:%d:%d", pos.x, pos.y, pos.z);
				}
			}

			// printf("So far so good\n");

			bool needsFullTileUpdate = false;
			uint8_t attribute;
			while (tileNode->getU8(attribute)) {
				switch (attribute) {
					case OTBM_ATTR_TILE_FLAGS: {
						uint32_t flags = 0;
						if (!tileNode->getU32(flags)) {
							warning("Invalid tile flags of tile on %d:%d:%d", pos.x, pos.y, pos.z);
						}
						tile->setMapFlags(flags & ~LEGACY_TILESTATE_ZONE_BRUSH);
						if (flags & LEGACY_TILESTATE_ZONE_BRUSH) {
							uint16_t zoneId = 0;
							do {
								if (!tileNode->getU16(zoneId)) {
									warning("Invalid zone id of tile on %d:%d:%d", pos.x, pos.y, pos.z);
								}

								if (zoneId != 0) {
									tile->addZone(zoneId);
									std::string zoneName = "Zone " + i2s(zoneId);
									if (!map.zones.hasZone(zoneName) && !map.zones.hasZone(zoneId)) {
										map.zones.addZone(zoneName, zoneId);
									}
								}
							} while (zoneId != 0);
						}
						break;
					}
					case OTBM_ATTR_ITEM: {
						const ItemType* itemType = nullptr;
						Item* item = Item::Create_OTBM(*this, tileNode, &itemType);
						if (item == nullptr) {
							warning("Invalid item at tile %d:%d:%d", pos.x, pos.y, pos.z);
						}
						if (item && itemType) {
							if (((itemType->isGroundTile() || itemType->ground_equivalent != 0) && tile->ground) || (itemType->alwaysOnBottom && !tile->items.empty())) {
								needsFullTileUpdate = true;
							}
							tile->addLoadedItem(item, *itemType);
						}
						break;
					}
					default: {
						warning("Unknown tile attribute at %d:%d:%d", pos.x, pos.y, pos.z);
						break;
					}
				}
			}

			// printf("Didn't die in loop\n");

			for (BinaryNode* itemNode = firstChild; itemNode != nullptr; itemNode = itemNode->advance()) {
				Item* item = nullptr;
				uint8_t node_type;
				if (!itemNode->getByte(node_type)) {
					warning("Unknown item type %d:%d:%d", pos.x, pos.y, pos.z);
					continue;
				}
				if (node_type == OTBM_ITEM) {
					const ItemType* itemType = nullptr;
					item = Item::Create_OTBM(*this, itemNode, &itemType, true);
					if (item) {
						if (!item->unserializeItemNode_OTBM(*this, itemNode)) {
							warning("Couldn't unserialize item attributes at %d:%d:%d", pos.x, pos.y, pos.z);
						}
						// reform(&map, tile, item);
						item = keepUnexpectedChildren(*this, item, itemNode);
						if (!item) {
							warning("Couldn't read the contents of the item at %d:%d:%d", pos.x, pos.y, pos.z);
							continue;
						}
						if (itemType) {
							if (((itemType->isGroundTile() || itemType->ground_equivalent != 0) && tile->ground) || (itemType->alwaysOnBottom && !tile->items.empty())) {
								needsFullTileUpdate = true;
							}
							tile->addLoadedItem(item, *itemType);
						}
					}
				} else if (node_type == OTBM_TILE_ZONE) {
					uint16_t zone_count;
					if (!itemNode->getU16(zone_count)) {
						warning("Invalid zone count at %d:%d:%d", pos.x, pos.y, pos.z);
						continue;
					}
					for (uint16_t i = 0; i < zone_count; ++i) {
						uint16_t zone_id;
						if (!itemNode->getU16(zone_id)) {
							warning("Invalid zone id at %d:%d:%d", pos.x, pos.y, pos.z);
							continue;
						}
						tile->addZone(zone_id);
					}
				} else {
					warning("Unknown type of tile child node");
				}
			}

			if (needsFullTileUpdate) {
				tile->update();
			} else {
				tile->finalizeLoadedState();
			}
			if (house) {
				house->addTile(tile);
			}

			// The coordinate overload would walk the quadtree down from the root
			// and re-create the floor to reach the location resolved above.
			map.installLoadedTile(std::move(decoded));
		} else {
			warning("Unknown type of tile node");
		}
	}
	return true;
}

bool IOMapOTBM::loadMap(Map& map, NodeFileReadHandle& f) {
	NexaPerfScope perfTotal("OTBM parsing total");
	// `f` outlives this call in none of the callers, and loadMap has many early
	// returns, so the borrow is scoped rather than cleared by hand at each one.
	struct ProgressSourceBorrow {
		NodeFileReadHandle*& slot;
		~ProgressSourceBorrow() {
			slot = nullptr;
		}
	} borrow { progressSource };
	progressSource = &f;

	BinaryNode* root = f.getRootNode();
	if (!root) {
		error("Could not read root node.");
		return false;
	}
	root->skip(1); // Skip the type byte

	uint8_t u8;
	uint16_t u16;
	uint32_t u32;

	if (!root->getU32(u32)) {
		return false;
	}

	version.otbm = (MapVersionID)u32;

	if (version.otbm > MAP_OTBM_6) {
		// Failed to read version
		if (g_gui.PopupDialog("Map error", "The loaded map appears to be a OTBM format that is not supported by the editor."
										   "Do you still want to attempt to load the map?",
							  wxYES | wxNO)
			== wxID_YES) {
			warning("Unsupported or damaged map version");
		} else {
			error("Unsupported OTBM version, could not load map");
			return false;
		}
	}

	if (!root->getU16(u16)) {
		return false;
	}

	map.width = u16;
	if (!root->getU16(u16)) {
		return false;
	}

	map.height = u16;

	uint32_t itemMajorVersion = 0;
	if (!root->getU32(itemMajorVersion) || itemMajorVersion > (unsigned long)g_items.MajorVersion) { // OTB major version
		if (g_gui.PopupDialog("Map error", "The loaded map appears to be a items.otb format that deviates from the "
										   "items.otb loaded by the editor. Do you still want to attempt to load the map?",
							  wxYES | wxNO)
			== wxID_YES) {
			warning("Unsupported or damaged map version");
		} else {
			error("Outdated items.otb, could not load map");
			return false;
		}
	}

	uint32_t itemMinorVersion = 0;
	if (!root->getU32(itemMinorVersion) || itemMinorVersion > (unsigned long)g_items.MinorVersion) { // OTB minor version
		warning("This editor needs an updated items.otb version");
	}
	version.client = (ClientVersionID)itemMinorVersion;
	map.setSourceItemVersion(itemMajorVersion, itemMinorVersion);

	BinaryNode* mapHeaderNode = root->getChild();
	if (mapHeaderNode == nullptr || !mapHeaderNode->getByte(u8) || u8 != OTBM_MAP_DATA) {
		error("Could not get root child node. Cannot recover from fatal error!");
		return false;
	}

	readMapHeaderAttributes(mapHeaderNode, map);

	LoadContext context;
	const bool large = f.size() >= 8 * 1024 * 1024 && !memoryBudgetCheck && !hasItemIdCodec();
	if (large && version.otbm != MAP_OTBM_1) {
		context.groundTemplates.resize(1u << 16);
	}
	if (!large || !wxIsMainThread()) {
		return readMapNodes(mapHeaderNode, map, context);
	}

	// Headers and version prompts stay on the GUI thread. Only the decoder
	// owns the unpublished map and the stream until the future is joined.
	// Custom conversion callbacks retain their original calling thread.
	context.background = true;
	std::future<bool> task;
	try {
		task = std::async(std::launch::async, [&] {
			return readMapNodes(mapHeaderNode, map, context);
		});
	} catch (const std::system_error& exception) {
		error("Could not start map decoding: %s", wxString::FromUTF8(exception.what()));
		return false;
	}
	while (task.wait_for(std::chrono::milliseconds(40)) == std::future_status::timeout) {
		if (!g_gui.SetLoadDone(context.progress.load(std::memory_order_relaxed))) {
			context.cancelled.store(true, std::memory_order_relaxed);
		}
	}
	const bool decoded = task.get();
	if (context.cancelled.load(std::memory_order_relaxed)) {
		error("Map loading was cancelled.");
		return false;
	}
	return decoded;
}

bool IOMapOTBM::readMapNodes(BinaryNode* mapHeaderNode, Map& map, LoadContext& context) {
	MapChunkRevisionTracker::Batch batch(map.getChunkRevisionTracker());
	int nodes_loaded = 0;

	for (BinaryNode* mapNode = mapHeaderNode->getChild(); mapNode != nullptr; mapNode = mapNode->advance()) {
		++nodes_loaded;
		if (nodes_loaded % 15 == 0) {
			if (!checkMemoryBudget("while parsing the OTBM map")) {
				return false;
			}
			if (!reportLoadProgress(context)) {
				return false;
			}
		}

		uint8_t node_type;
		if (!mapNode->getByte(node_type)) {
			warning("Invalid map node");
			continue;
		}
		if (node_type == OTBM_TILE_AREA) {
			if (!readTileArea(mapNode, map, context)) {
				return false;
			}
		} else if (node_type == OTBM_TOWNS) {
			readTowns(mapNode, map);
		} else if (node_type == OTBM_WAYPOINTS) {
			readWaypoints(mapNode, map);
		}
	}

	if (!progressSource->isOk()) {
		error("%s (%s)", TRUNCATED_OTBM_MESSAGE, wxstr(progressSource->getErrorMessage()));
		return false;
	}
	if (discardedItemChildren != 0) {
		warning("%llu item(s) that are not containers in the loaded items.otb held child items, and those children were discarded.", static_cast<unsigned long long>(discardedItemChildren));
	}
	if (invalidTeleportDestinations != 0) {
		warning("%llu teleport(s) pointed at a floor that does not exist and were loaded without a destination.", static_cast<unsigned long long>(invalidTeleportDestinations));
	}
	return true;
}

IOMapOTBM::SpawnLoadStatus IOMapOTBM::loadSpawns(Map& map, const FileName& dir) {
	const std::filesystem::path directory = sidecarDirectory(dir);
	SpawnDetectionResult detection = SpawnFormatIO::Detect(directory, map.spawnfile, map.spawnNpcFile, nstr(dir.GetName()));
	if (detection.conflict) {
		static std::optional<SpawnFormat> sessionConflictChoice;
		if (!sessionConflictChoice.has_value()) {
			wxArrayString choices;
			choices.Add("TFS combined: " + wxstr(detection.primaryFile.string()));
			wxString canaryFiles = "Canary/Crystal split:";
			if (!detection.alternatePrimaryFile.empty()) {
				canaryFiles += "\n  monsters: " + wxstr(detection.alternatePrimaryFile.string());
			}
			if (!detection.alternateNpcFile.empty()) {
				canaryFiles += "\n  NPCs: " + wxstr(detection.alternateNpcFile.string());
			}
			choices.Add(canaryFiles);
			wxSingleChoiceDialog choiceDialog(
				g_gui.root,
				wxstr(detection.error) + "\n\nChoose the spawn set to load. This choice is remembered for this session.",
				"Multiple spawn formats found",
				choices
			);
			if (choiceDialog.ShowModal() != wxID_OK) {
				warnings.push_back("IOMapOTBM::loadSpawns: Spawn loading was cancelled because multiple formats were found.");
				return SpawnLoadStatus::Cancelled;
			}
			sessionConflictChoice = choiceDialog.GetSelection() == 0 ? detection.format : detection.alternateFormat;
		}
		if (*sessionConflictChoice == detection.alternateFormat) {
			detection.format = detection.alternateFormat;
			detection.primaryFile = detection.alternatePrimaryFile;
			detection.npcFile = detection.alternateNpcFile;
		}
		detection.conflict = false;
	}
	if (detection.format == SpawnFormat::Unknown) {
		warnings.push_back(wxstr("IOMapOTBM::loadSpawns: " + detection.error));
		return SpawnLoadStatus::Unavailable;
	}
	auto recordDetectedFiles = [&] {
		map.addUnloadedSidecar(detection.primaryFile);
		map.addUnloadedSidecar(detection.npcFile);
	};

	SpawnDocument document;
	std::string loadError;
	const SpawnLoadDefaults defaults {
		g_settings.getInteger(Config::DEFAULT_SPAWNTIME),
		static_cast<uint32_t>(std::max(1, g_settings.getInteger(Config::MONSTER_DEFAULT_WEIGHT))),
	};
	const bool loaded = SpawnFormatIO::Load(detection, document, loadError, defaults);
	if (!loaded) {
		warnings.push_back(wxstr("IOMapOTBM::loadSpawns: " + loadError));
		recordDetectedFiles();
		return SpawnLoadStatus::Unavailable;
	}

	map.spawnFormat = detection.format;
	map.spawnfile = pathToUtf8(detection.primaryFile.filename());
	map.spawnNpcFile = detection.format == SpawnFormat::CanaryCrystal && !detection.npcFile.empty()
		? pathToUtf8(detection.npcFile.filename())
		: std::string();
	for (const std::string& message : document.warnings) {
		warnings.push_back(wxstr(message));
	}

	std::vector<std::string> adapterWarnings;
	if (!SpawnMapAdapter::Apply(map, document, adapterWarnings)) {
		warnings.push_back("IOMapOTBM::loadSpawns: Failed to apply spawn data to the map.");
		recordDetectedFiles();
		return SpawnLoadStatus::Unavailable;
	}
	for (const std::string& message : adapterWarnings) {
		warnings.push_back(wxstr(message));
	}
	return SpawnLoadStatus::Loaded;
}

bool IOMapOTBM::loadHouses(Map& map, const FileName& dir) {
	std::string fn = (const char*)(dir.GetPath(wxPATH_GET_SEPARATOR | wxPATH_GET_VOLUME).mb_str(wxConvUTF8));
	fn += map.housefile;

	FileName filename(wxstr(fn));
	if (!filename.FileExists()) {
		warnings.push_back("IOMapOTBM::loadHouses: File not found.");
		return false;
	}

	// has to be declared again as encoding-specific characters break loading there
	std::string encoded_path = (const char*)(dir.GetPath(wxPATH_GET_SEPARATOR | wxPATH_GET_VOLUME).mb_str(wxConvWhateverWorks));
	encoded_path += map.housefile;
	pugi::xml_document doc;
	pugi::xml_parse_result result = doc.load_file(encoded_path.c_str());
	if (!result) {
		warnings.push_back("IOMapOTBM::loadHouses: File loading error.");
		return false;
	}
	return loadHouses(map, doc);
}

bool IOMapOTBM::loadHouses(Map& map, pugi::xml_document& doc) {
	pugi::xml_node node = doc.child("houses");
	if (!node) {
		warnings.push_back("IOMapOTBM::loadHouses: Invalid rootheader.");
		return false;
	}

	pugi::xml_attribute attribute;
	for (pugi::xml_node houseNode = node.first_child(); houseNode; houseNode = houseNode.next_sibling()) {
		if (as_lower_str(houseNode.name()) != "house") {
			continue;
		}

		House* house = nullptr;
		if ((attribute = houseNode.attribute("houseid"))) {
			house = map.houses.getHouse(attribute.as_uint());
			if (!house) {
				warning("House metadata references unknown house id %u; entry was ignored.", attribute.as_uint());
				continue;
			}
		} else {
			warning("House metadata entry has no house id; entry was ignored.");
			continue;
		}

		if ((attribute = houseNode.attribute("name"))) {
			house->name = attribute.as_string();
		} else {
			house->name = "House #" + std::to_string(house->getID());
		}

		Position exitPosition(
			houseNode.attribute("entryx").as_int(),
			houseNode.attribute("entryy").as_int(),
			houseNode.attribute("entryz").as_int()
		);
		// Floor 0 is a valid exit floor; x = y = 0 is the "no exit" marker.
		if (exitPosition.x != 0 && exitPosition.y != 0) {
			if (exitPosition.isValid()) {
				house->setExit(exitPosition);
			} else {
				warning("House %d has an invalid exit position %d:%d:%d, the exit was not set.", house->getID(), exitPosition.x, exitPosition.y, exitPosition.z);
			}
		}

		if ((attribute = houseNode.attribute("rent"))) {
			house->rent = attribute.as_int();
		}

		if ((attribute = houseNode.attribute("reqreset"))) {
			house->requiredReset = attribute.as_uint();
		}

		if ((attribute = houseNode.attribute("guildhall"))) {
			house->guildhall = attribute.as_bool();
		}

		if ((attribute = houseNode.attribute("townid"))) {
			house->townid = attribute.as_uint();
		} else {
			warning("House %d has no town! House was removed.", house->getID());
			map.houses.removeHouse(house);
			continue;
		}

		if ((attribute = houseNode.attribute("clientid"))) {
			house->clientid = attribute.as_uint();
		}

		if ((attribute = houseNode.attribute("beds"))) {
			house->beds = attribute.as_int();
		}
	}
	return true;
}

bool IOMapOTBM::loadWaypoints(Map& map, const FileName& dir) {
	std::string fn = (const char*)(dir.GetPath(wxPATH_GET_SEPARATOR | wxPATH_GET_VOLUME).mb_str(wxConvUTF8));
	fn += map.waypointfile;
	FileName filename(wxstr(fn));
	if (!filename.FileExists()) {
		return false;
	}

	pugi::xml_document doc;
	pugi::xml_parse_result result = doc.load_file(fn.c_str());
	if (!result) {
		return false;
	}
	return loadWaypoints(map, doc);
};
bool IOMapOTBM::loadWaypoints(Map& map, pugi::xml_document& doc) {
	return true;
};

namespace {
	std::string waypointGroupsFilename(const FileName& dir) {
		return nstr(dir.GetName()) + "-waypoint-groups.xml";
	}
} // namespace

bool IOMapOTBM::loadWaypointGroups(Map& map, const FileName& dir) {
	const std::string fn = (const char*)(dir.GetPath(wxPATH_GET_SEPARATOR | wxPATH_GET_VOLUME).mb_str(wxConvUTF8)) + waypointGroupsFilename(dir);
	if (!wxFileExists(wxstr(fn))) {
		return true;
	}

	pugi::xml_document doc;
	const pugi::xml_parse_result result = doc.load_file(fn.c_str());
	if (!result) {
		return false;
	}

	pugi::xml_node root = doc.child("waypointgroups");
	if (!root) {
		warnings.push_back("Invalid waypoint group sidecar: expected root <waypointgroups>.");
		return false;
	}

	std::vector<std::string> categories;
	std::vector<std::string> uncategorizedOrder;
	std::map<std::string, std::vector<std::string>> categoryOrders;
	std::map<std::string, std::string> waypointCategories;
	for (pugi::xml_node node = root.first_child(); node; node = node.next_sibling()) {
		const std::string nodeName = as_lower_str(node.name());
		if (nodeName == "category") {
			const std::string name = node.attribute("name").as_string();
			categories.push_back(name);
			categoryOrders[name];
		} else if (nodeName == "waypoint") {
			const std::string name = node.attribute("name").as_string();
			const std::string category = node.attribute("category").as_string();
			const Waypoint* waypoint = map.waypoints.getWaypoint(name);
			if (!waypoint || !waypointCategories.emplace(waypoint->name, category).second) {
				warnings.push_back("Invalid waypoint group sidecar: duplicate or unknown waypoint '" + name + "'.");
				return false;
			}
			if (category.empty()) {
				uncategorizedOrder.push_back(waypoint->name);
			} else {
				categoryOrders[category].push_back(waypoint->name);
			}
		}
	}
	if (!map.waypoints.applyOrderingFromMetadata(categories, uncategorizedOrder, categoryOrders, waypointCategories)) {
		warnings.push_back("Invalid waypoint group sidecar: ordering/category invariants failed. Default grouping was kept.");
		return false;
	}
	return true;
}

bool IOMapOTBM::loadZones(Map& map, const FileName& dir) {
	if (map.zonefile.empty()) {
		return true;
	}

	std::string fn = (const char*)(dir.GetPath(wxPATH_GET_SEPARATOR | wxPATH_GET_VOLUME).mb_str(wxConvUTF8));
	fn += map.zonefile;
	FileName filename(wxstr(fn));
	if (!filename.FileExists()) {
		return true;
	}

	pugi::xml_document doc;
	pugi::xml_parse_result result = doc.load_file(fn.c_str());
	if (!result) {
		return false;
	}
	return loadZones(map, doc);
}

bool IOMapOTBM::loadZones(Map& map, pugi::xml_document& doc) {
	pugi::xml_node node = doc.child("zones");
	if (!node) {
		warnings.push_back("IOMapOTBM::loadZones: Invalid rootheader.");
		return false;
	}

	for (pugi::xml_node zoneNode = node.first_child(); zoneNode; zoneNode = zoneNode.next_sibling()) {
		if (as_lower_str(zoneNode.name()) != "zone") {
			continue;
		}

		const std::string name = zoneNode.attribute("name").as_string();
		const unsigned int id = zoneNode.attribute("zoneid").as_uint(zoneNode.attribute("id").as_uint());
		if (!Zones::isValidName(name) || !Zones::isValidID(id)) {
			warnings.push_back("IOMapOTBM::loadZones: Zone has an empty name or invalid id.");
			continue;
		}
		if (!map.zones.addZone(name, id)) {
			const bool exactExisting = map.zones.hasZone(name, id);
			if (!exactExisting) {
				warnings.push_back(
					"IOMapOTBM::loadZones: Conflicting zone name or id for '" + name + "' (" + i2s(id) + ")."
				);
				continue;
			}
		}

		for (pugi::xml_node positionNode = zoneNode.child("position"); positionNode; positionNode = positionNode.next_sibling("position")) {
			Position position(
				positionNode.attribute("x").as_int(),
				positionNode.attribute("y").as_int(),
				positionNode.attribute("z").as_int()
			);
			if (!position.isValid()) {
				warnings.push_back("IOMapOTBM::loadZones: Zone '" + name + "' has an invalid position, which was skipped.");
				continue;
			}

			Tile* tile = map.getTile(position);
			if (tile) {
				tile->addZone(id);
			}
		}
	}
	return true;
}

bool IOMapOTBM::saveMapData(Map& map, const FileName& identifier) {
	FileSaveTransaction transaction;
	if (!stageMapData(map, identifier, transaction)) {
		return false;
	}
	std::string commitError;
	if (!transaction.Commit(commitError)) {
		error("Could not commit OTBM file %s: %s", nstr(identifier.GetFullPath()).c_str(), commitError.c_str());
		return false;
	}
	return true;
}

bool IOMapOTBM::stageMapData(Map& map, const FileName& identifier, FileSaveTransaction& transaction) {
	if (!checkMemoryBudget("before serializing the OTBM")) {
		return false;
	}
	const std::string mapFile = nstr(identifier.GetFullPath());
	const std::filesystem::path stagedMapFile = transaction.Stage(PathEncoding::FromUtf8(mapFile));
	DiskNodeFileWriteHandle file(
		pathToUtf8(stagedMapFile),
		(g_settings.getInteger(Config::SAVE_WITH_OTB_MAGIC_NUMBER) ? "OTBM" : std::string(4, '\0'))
	);
	if (!file.isOk()) {
		error("Cannot open OTBM file %s for writing: %s", mapFile.c_str(), file.getErrorMessage().c_str());
		return false;
	}
	if (!saveMap(map, file) || !file.isOk()) {
		if (errorstr.empty()) {
			error("Could not serialize OTBM file %s: %s", mapFile.c_str(), file.getErrorMessage().c_str());
		}
		return false;
	}
	file.close();
	if (file.error_code != FILE_NO_ERROR) {
		error("Could not finalize OTBM file %s: %s", mapFile.c_str(), file.getErrorMessage().c_str());
		return false;
	}
	if (!checkMemoryBudget("after serializing the OTBM")) {
		return false;
	}
	return true;
}

bool IOMapOTBM::checkUnloadedSidecars(const Map& map, const FileName& dir) {
	const std::filesystem::path directory = sidecarDirectory(dir);
	std::vector<std::filesystem::path> targets;
	for (const std::string& name : { map.spawnfile, map.spawnNpcFile, map.housefile, map.zonefile }) {
		if (!name.empty()) {
			targets.push_back(directory / PathEncoding::FromUtf8(name));
		}
	}
	targets.push_back(directory / PathEncoding::FromUtf8(nstr(dir.GetName()) + "-waypoint-groups.xml"));

	for (const std::filesystem::path& unloaded : map.getUnloadedSidecars()) {
		std::error_code ec;
		if (!std::filesystem::exists(unloaded, ec)) {
			continue;
		}
		for (const std::filesystem::path& target : targets) {
			if (FileSaveTransaction::PathsReferToSameFile(unloaded, target)) {
				error(
					"\"%s\" could not be loaded when this map was opened, so saving would replace it with empty data.\n\n"
					"Repair the file and reopen the map, or use Save As with a new name.",
					wxstr(pathToUtf8(unloaded))
				);
				return false;
			}
		}
	}
	return true;
}

bool IOMapOTBM::saveMap(Map& map, const FileName& identifier) {
	NexaPerfScope perfTotal("save total");
	errorstr.clear();
	auto failStage = [&](const wxString& stage, const wxString& fallback) {
		const wxString reason = errorstr.empty() ? fallback : errorstr;
		errorstr = "Stage: " + stage + "\nReason: " + reason;
		return false;
	};

	if (map.zonefile.empty()) {
		map.zonefile = nstr(identifier.GetName()) + "-zones.xml";
	}

	if (!checkUnloadedSidecars(map, identifier)) {
		return failStage("sidecar check", "A sidecar that failed to load would be overwritten.");
	}

	// The map and its sidecars are all staged first and published as one unit, so
	// a failed stage leaves every existing file untouched.
	FileSaveTransaction transaction;

	// Write OTBM file using stageMapData
	{
		NexaPerfScope perf("saveMapData");
		if (!stageMapData(map, identifier, transaction)) {
			return failStage("saveMapData", "The OTBM file could not be written.");
		}
	}

	g_gui.SetLoadDone(99, "Saving spawns...");
	{
		NexaPerfScope perf("saveSpawns");
		if (!stageSpawns(map, identifier, transaction)) {
			return failStage("saveSpawns", "The spawn XML file could not be written.");
		}
	}

	g_gui.SetLoadDone(99, "Saving houses...");
	{
		NexaPerfScope perf("saveHouses");
		if (!stageHouses(map, identifier, transaction)) {
			return failStage("saveHouses", "The house XML file could not be written.");
		}
	}

	g_gui.SetLoadDone(99, "Saving zones...");
	{
		NexaPerfScope perf("saveZones");
		if (!stageZones(map, identifier, transaction)) {
			return failStage("saveZones", "The zone XML file could not be written.");
		}
	}

	g_gui.SetLoadDone(99, "Saving waypoint groups...");
	wxString staleWaypointGroups;
	if (!stageWaypointGroups(map, identifier, transaction, staleWaypointGroups)) {
		return failStage("saveWaypointGroups", "The waypoint group XML file could not be written.");
	}

	const std::filesystem::path directory = sidecarDirectory(identifier);
	FileSaveTransaction::RemoveStaleTemporaryFiles(PathEncoding::FromUtf8(nstr(identifier.GetFullPath())));
	for (const std::string& name : { map.spawnfile, map.spawnNpcFile, map.housefile, map.zonefile }) {
		if (!name.empty()) {
			FileSaveTransaction::RemoveStaleTemporaryFiles(directory / PathEncoding::FromUtf8(name));
		}
	}

	std::string commitError;
	if (!transaction.Commit(commitError)) {
		error("%s", wxstr(commitError));
		return failStage("publish", "The saved files could not be published.");
	}

	if (!staleWaypointGroups.empty() && wxFileExists(staleWaypointGroups) && !wxRemoveFile(staleWaypointGroups)) {
		warnings.push_back("Could not remove stale waypoint group sidecar: " + staleWaypointGroups);
	}
	return true;
}

bool IOMapOTBM::writeTiles(Map& map, NodeFileWriteHandle& f) {
	RME_PROFILE_SCOPE("IOMapOTBM::writeTiles");
	const IOMapOTBM& self = *this;
	uint32_t tiles_saved = 0;
	bool first = true;

	int local_x = -1, local_y = -1, local_z = -1;

	MapIterator map_iterator = map.begin();
	TileReadView view;
	while (map_iterator != map.end()) {
		// Update progressbar
		++tiles_saved;
		if (tiles_saved % 2048 == 0 && !checkMemoryBudget("while serializing OTBM tiles")) {
			return false;
		}
		if (tiles_saved % 8192 == 0) {
			if (!g_gui.SetLoadDone(std::min<int32_t>(99, int(tiles_saved / double(map.getTileCount()) * 100.0)))) {
				error("Map saving was cancelled.");
				return false;
			}
		}

		// Get tile
		const Tile* save_tile = view.read(**map_iterator);

		// Is it an empty tile that we can skip? (Leftovers...)
		if (!save_tile || (save_tile->size() == 0 && !save_tile->hasZone())) {
			++map_iterator;
			continue;
		}

		const Position& pos = save_tile->getPosition();

		// Decide if newd node should be created
		if (pos.x < local_x || pos.x >= local_x + 256 || pos.y < local_y || pos.y >= local_y + 256 || pos.z != local_z) {
			// End last node
			if (!first) {
				f.endNode();
			}
			first = false;

			// Start newd node
			f.addNode(OTBM_TILE_AREA);
			f.addU16(local_x = pos.x & 0xFF00);
			f.addU16(local_y = pos.y & 0xFF00);
			f.addU8(local_z = pos.z);
		}
		f.addNode(save_tile->isHouseTile() ? OTBM_HOUSETILE : OTBM_TILE);

		f.addU8(save_tile->getX() & 0xFF);
		f.addU8(save_tile->getY() & 0xFF);

		if (save_tile->isHouseTile()) {
			f.addU32(save_tile->getHouseID());
		}

		if (save_tile->getMapFlags()) {
			f.addByte(OTBM_ATTR_TILE_FLAGS);
			f.addU32(save_tile->getMapFlags());
		}

		std::function<bool(const Item*, uint32_t&)> findUnsupported16BitItemId = [&](const Item* item, uint32_t& outId) -> bool {
			if (!item) {
				return false;
			}
			if (item->getID() > std::numeric_limits<uint16_t>::max()) {
				outId = item->getID();
				return true;
			}
			if (const auto* container = dynamic_cast<const Container*>(item)) {
				for (const Item* child : container->getVector()) {
					if (findUnsupported16BitItemId(child, outId)) {
						return true;
					}
				}
			}
			return false;
		};

		auto reportItemSerializeFailure = [&](const Item* item) {
			uint32_t unsupportedId = 0;
			if (findUnsupported16BitItemId(item, unsupportedId)) {
				error(
					"Cannot save item ID %u at (%d, %d, %d): this OTBM format only supports 16-bit item IDs (0-65535). "
					"Save aborted to prevent ID truncation or file corruption.",
					unsupportedId,
					pos.x,
					pos.y,
					pos.z
				);
			}
		};

		if (save_tile->ground) {
			Item* ground = save_tile->ground;
			if (ground->isMetaItem()) {
				// Do nothing, we don't save metaitems...
			} else if (ground->hasBorderEquivalent()) {
				bool found = false;
				for (Item* item : save_tile->items) {
					if (item->getGroundEquivalent() == ground->getID()) {
						// Do nothing
						// Found equivalent
						found = true;
						break;
					}
				}

				if (!found) {
					if (!ground->serializeItemNode_OTBM(self, f)) {
						reportItemSerializeFailure(ground);
						return false;
					}
				}
			} else if (ground->isComplex() || ground->hasSubtype()) {
				if (!ground->serializeItemNode_OTBM(self, f)) {
					reportItemSerializeFailure(ground);
					return false;
				}
			} else {
				f.addByte(OTBM_ATTR_ITEM);
				if (!ground->serializeItemCompact_OTBM(self, f)) {
					reportItemSerializeFailure(ground);
					return false;
				}
			}
		}

		for (Item* item : save_tile->items) {
			if (!item->isMetaItem()) {
				if (!item->serializeItemNode_OTBM(self, f)) {
					reportItemSerializeFailure(item);
					return false;
				}
			}
		}

		if (save_tile->hasZone()) {
			f.addNode(OTBM_TILE_ZONE);
			f.addU16(save_tile->zones.size());
			for (const auto& zoneId : save_tile->zones) {
				f.addU16(zoneId);
			}
			f.endNode();
		}

		f.endNode();
		++map_iterator;
	}

	// Only close the last node if one has actually been created
	if (!first) {
		f.endNode();
	}
	return f.isOk();
}

void IOMapOTBM::writeTowns(Map& map, NodeFileWriteHandle& f) {
	f.addNode(OTBM_TOWNS);
	for (const auto& townEntry : map.towns) {
		Town* town = townEntry.second;
		const Position& townPosition = town->getTemplePosition();
		f.addNode(OTBM_TOWN);
		f.addU32(town->getID());
		f.addString(town->getName());
		f.addU16(townPosition.x);
		f.addU16(townPosition.y);
		f.addU8(townPosition.z);
		f.endNode();
	}
	f.endNode();
}

void IOMapOTBM::writeWaypoints(Map& map, NodeFileWriteHandle& f, bool& waypointsWarning) {
	bool supportWaypoints = version.otbm >= MAP_OTBM_3;
	if (supportWaypoints || !map.waypoints.empty()) {
		if (!supportWaypoints) {
			waypointsWarning = true;
		}

		f.addNode(OTBM_WAYPOINTS);
		for (const auto& waypointEntry : map.waypoints) {
			const Waypoint* waypoint = waypointEntry.second.get();
			f.addNode(OTBM_WAYPOINT);
			f.addString(waypoint->name);
			f.addU16(waypoint->pos.x);
			f.addU16(waypoint->pos.y);
			f.addU8(waypoint->pos.z);
			f.endNode();
		}
		f.endNode();
	}
}

bool IOMapOTBM::saveMap(Map& map, NodeFileWriteHandle& f) {
	/* STOP!
	 * Before you even think about modifying this, please reconsider.
	 * while adding stuff to the binary format may be "cool", you'll
	 * inevitably make it incompatible with any future releases of
	 * the map editor, meaning you cannot reuse your map. Before you
	 * try to modify this, PLEASE consider using an external file
	 * like spawns.xml or houses.xml, as that will be MUCH easier
	 * to port to newer versions of the editor than a custom binary
	 * format.
	 */

	bool waypointsWarning = false;

	FileName tmpName;
	MapVersion mapVersion = map.getVersion();
	if (map.getStorageFormat() == MapStorageFormat::CanaryCrystal && mapVersion.otbm < MAP_OTBM_5) {
		mapVersion.otbm = MAP_OTBM_5;
	}
	// Items are encoded by version.otbm, so it must always match the header.
	if (mapVersion.otbm != version.otbm) {
		if (version.otbm == MAP_OTBM_4) {
			if (const uint64_t lossy = countItemsWithMapOnlyAttributes(map)) {
				warning("%llu item(s) have custom attributes that OTBM %d cannot store; those attributes were not saved.", static_cast<unsigned long long>(lossy), static_cast<int>(mapVersion.otbm) + 1);
			}
		}
		version.otbm = mapVersion.otbm;
	}

	f.addNode(0);
	{
		f.addU32(mapVersion.otbm); // Version

		f.addU16(map.width);
		f.addU16(map.height);

		const uint32_t defaultMajorVersion = map.getStorageFormat() == MapStorageFormat::CanaryCrystal ? 4 : g_items.MajorVersion;
		const uint32_t defaultMinorVersion = map.getStorageFormat() == MapStorageFormat::CanaryCrystal ? 4 : g_items.MinorVersion;
		f.addU32(headerItemMajorVersion != 0 ? headerItemMajorVersion : defaultMajorVersion);
		f.addU32(headerItemMinorVersion != 0 ? headerItemMinorVersion : defaultMinorVersion);

		f.addNode(OTBM_MAP_DATA);
		{
			f.addByte(OTBM_ATTR_DESCRIPTION);
			// Neither SimOne's nor OpenTibia cares for additional description tags
			f.addString("Saved with " + __RME_APPLICATION_NAME__ + " " + __RME_VERSION__);

			f.addU8(OTBM_ATTR_DESCRIPTION);
			f.addString(map.description);

			tmpName.Assign(wxstr(map.spawnfile));
			f.addU8(OTBM_ATTR_EXT_SPAWN_FILE);
			f.addString(nstr(tmpName.GetFullName()));
			if (map.getStorageFormat() == MapStorageFormat::CanaryCrystal && !map.spawnNpcFile.empty()) {
				tmpName.Assign(wxstr(map.spawnNpcFile));
				f.addU8(OTBM_ATTR_EXT_SPAWN_NPC_FILE);
				f.addString(nstr(tmpName.GetFullName()));
			}

			tmpName.Assign(wxstr(map.housefile));
			f.addU8(OTBM_ATTR_EXT_HOUSE_FILE);
			f.addString(nstr(tmpName.GetFullName()));

			// Crystal/Canary resolves zone names and IDs through this sidecar
			// reference. TFS 1.8 rejects attribute 24 as an unknown header node,
			// but still reads the per-tile OTBM_TILE_ZONE nodes written below.
			if (map.getStorageFormat() == MapStorageFormat::CanaryCrystal && !map.zonefile.empty()) {
				tmpName.Assign(wxstr(map.zonefile));
				f.addU8(OTBM_ATTR_EXT_ZONE_FILE);
				f.addString(nstr(tmpName.GetFullName()));
			}

			// Start writing tiles
			if (!writeTiles(map, f)) {
				return false;
			}

			writeTowns(map, f);

			writeWaypoints(map, f, waypointsWarning);
		}
		f.endNode();
	}
	f.endNode();

	if (waypointsWarning) {
		g_gui.PopupDialog(g_gui.root, "Warning", "Waypoints were saved, but they are not supported in OTBM 2!\nIf your map fails to load, consider removing all waypoints and saving again.\n\nThis warning can be disabled in file->preferences.", wxOK);
	}
	return true;
}

static bool readFileContent(const wxString& filepath, std::string& content) {
	if (!wxFileExists(filepath)) {
		return false;
	}

	wxFile file(filepath, wxFile::read);
	if (!file.IsOpened()) {
		return false;
	}

	const wxFileOffset fileSize = file.Length();
	if (fileSize < 0) {
		return false;
	}

	content.resize(static_cast<size_t>(fileSize));
	if (content.empty()) {
		return true;
	}

	const auto bytesRead = file.Read(content.data(), content.size());
	return static_cast<size_t>(bytesRead) == content.size();
}

static bool readNormalizedLineEndingChar(const std::string& content, size_t& offset, char& out) {
	if (offset >= content.size()) {
		return false;
	}

	out = content[offset++];
	if (out == '\r') {
		if (offset < content.size() && content[offset] == '\n') {
			++offset;
		}
		out = '\n';
	}
	return true;
}

static bool contentMatchesIgnoringLineEndings(const std::string& left, const std::string& right) {
	size_t leftOffset = 0;
	size_t rightOffset = 0;
	char leftChar = '\0';
	char rightChar = '\0';

	while (true) {
		const bool hasLeft = readNormalizedLineEndingChar(left, leftOffset, leftChar);
		const bool hasRight = readNormalizedLineEndingChar(right, rightOffset, rightChar);
		if (hasLeft != hasRight) {
			return false;
		}
		if (!hasLeft) {
			return true;
		}
		if (leftChar != rightChar) {
			return false;
		}
	}
}

static bool fileMatchesXmlContent(const wxString& filepath, const std::string& content) {
	std::string existingContent;
	if (!readFileContent(filepath, existingContent)) {
		return false;
	}

	if (existingContent == content) {
		return true;
	}

	return contentMatchesIgnoringLineEndings(existingContent, content);
}

static bool stageContentToFile(const wxString& filepath, const std::string& content, std::string& error, FileSaveTransaction& transaction) {
	error.clear();
	const std::filesystem::path destination(filepath.ToStdWstring());
	const std::filesystem::path staged = transaction.Stage(destination);

	wxFile file(wxString(staged.wstring()), wxFile::write);
	if (!file.IsOpened()) {
		error = "Could not open staged file for writing: " + staged.string();
		return false;
	}

	if (!content.empty()) {
		const auto bytesWritten = file.Write(content.data(), content.size());
		if (static_cast<size_t>(bytesWritten) != content.size()) {
			error = "Short write while saving staged file: " + staged.string();
			return false;
		}
	}
	if (!file.Close()) {
		error = "Could not flush and close staged file: " + staged.string();
		return false;
	}
	return true;
}

static bool stageXmlFileIfChanged(const pugi::xml_document& doc, const wxString& filepath, std::string& error, FileSaveTransaction& transaction) {
	error.clear();
	std::ostringstream stream;
	doc.save(stream, "\t", pugi::format_default, pugi::encoding_utf8);
	const std::string content = stream.str();

	if (fileMatchesXmlContent(filepath, content)) {
		return true;
	}

	return stageContentToFile(filepath, content, error, transaction);
}

template <typename FillFn>
static bool stageSidecarXml(const FileName& dir, const std::string& filename, std::string& error, FileSaveTransaction& transaction, FillFn fill) {
	wxString filepath = dir.GetPath(wxPATH_GET_SEPARATOR | wxPATH_GET_VOLUME);
	filepath += wxString(filename.c_str(), wxConvUTF8);

	pugi::xml_document doc;
	if (fill(doc)) {
		return stageXmlFileIfChanged(doc, filepath, error, transaction);
	}
	error = "Could not build XML document for " + nstr(filepath);
	return false;
}

bool IOMapOTBM::prependXmlDeclaration(pugi::xml_document& doc) {
	pugi::xml_node decl = doc.prepend_child(pugi::node_declaration);
	if (!decl) {
		return false;
	}
	decl.append_attribute("version") = "1.0";
	return true;
}

bool IOMapOTBM::stageSpawns(Map& map, const FileName& dir, FileSaveTransaction& transaction) {
	const std::filesystem::path directory = sidecarDirectory(dir);
	const std::string mapName = nstr(dir.GetName());

	// Keep full-map validation out of the save hot path. Capture already walks
	// every registered spawn needed to produce the sidecar and must run once.
	const SpawnDocument document = SpawnMapAdapter::Capture(map);
	for (const std::string& message : document.warnings) {
		warnings.push_back(wxstr(message));
	}
	SpawnWriteResult result;

	if (map.spawnFormat == SpawnFormat::CanaryCrystal) {
		if (map.spawnfile.empty()) {
			map.spawnfile = mapName + "-monster.xml";
		}
		if (map.spawnNpcFile.empty()) {
			map.spawnNpcFile = mapName + "-npc.xml";
		}
		result = SpawnFormatIO::SaveCanaryCrystal(document, directory / PathEncoding::FromUtf8(map.spawnfile), directory / PathEncoding::FromUtf8(map.spawnNpcFile), &transaction);
	} else {
		map.spawnFormat = SpawnFormat::Tfs;
		map.spawnNpcFile.clear();
		if (map.spawnfile.empty()) {
			map.spawnfile = mapName + "-spawn.xml";
		}
		result = SpawnFormatIO::SaveTfs(document, directory / PathEncoding::FromUtf8(map.spawnfile), &transaction);
	}

	for (const std::string& message : result.warnings) {
		warnings.push_back(wxstr(message));
	}
	if (!result.success) {
		warnings.push_back(wxstr("IOMapOTBM::saveSpawns: " + result.error));
		error("%s", wxstr(result.error));
		return false;
	}
	return true;
}

bool IOMapOTBM::stageHouses(Map& map, const FileName& dir, FileSaveTransaction& transaction) {
	std::string saveError;
	const bool saved = stageSidecarXml(dir, map.housefile, saveError, transaction, [&](pugi::xml_document& doc) {
		return saveHouses(map, doc);
	});
	if (!saved) {
		error("%s", wxstr(saveError));
	}
	return saved;
}

bool IOMapOTBM::saveHouses(Map& map, pugi::xml_document& doc) {
	if (!prependXmlDeclaration(doc)) {
		return false;
	}

	pugi::xml_node houseNodes = doc.append_child("houses");
	for (const auto& houseEntry : map.houses) {
		const House* house = houseEntry.second;
		pugi::xml_node houseNode = houseNodes.append_child("house");

		houseNode.append_attribute("name") = house->name.c_str();
		houseNode.append_attribute("houseid") = house->getID();

		const Position& exitPosition = house->getExit();
		houseNode.append_attribute("entryx") = exitPosition.x;
		houseNode.append_attribute("entryy") = exitPosition.y;
		houseNode.append_attribute("entryz") = exitPosition.z;

		houseNode.append_attribute("rent") = house->rent;
		if (house->guildhall) {
			houseNode.append_attribute("guildhall") = true;
		}

		houseNode.append_attribute("townid") = house->townid;
		houseNode.append_attribute("size") = static_cast<int32_t>(house->size());
		if (map.getStorageFormat() == MapStorageFormat::CanaryCrystal) {
			houseNode.append_attribute("clientid") = house->clientid;
			houseNode.append_attribute("beds") = house->beds;
		} else {
			houseNode.append_attribute("reqreset") = house->requiredReset;
		}
	}
	return true;
}

bool IOMapOTBM::saveWaypoints(Map& map, pugi::xml_document& doc) {
	if (!prependXmlDeclaration(doc)) {
		return false;
	}

	pugi::xml_node houseNodes = doc.append_child("waypoints");
	for (const auto& houseEntry : map.houses) {
		const House* house = houseEntry.second;
		pugi::xml_node houseNode = houseNodes.append_child("waypoint");

		houseNode.append_attribute("name") = house->name.c_str();
		houseNode.append_attribute("id") = house->getID();
		houseNode.append_attribute("icon") = house->getID();

		const Position& exitPosition = house->getExit();
		houseNode.append_attribute("x") = exitPosition.x;
		houseNode.append_attribute("y") = exitPosition.y;
		houseNode.append_attribute("z") = exitPosition.z;

		houseNode.append_attribute("townid") = house->townid;
	}
	return true;
}

bool IOMapOTBM::stageWaypointGroups(Map& map, const FileName& dir, FileSaveTransaction& transaction, wxString& staleFile) {
	if (!map.waypoints.hasGroups()) {
		// Removed only after the commit, so a failed save keeps the file.
		staleFile = wxstr((const char*)(dir.GetPath(wxPATH_GET_SEPARATOR | wxPATH_GET_VOLUME).mb_str(wxConvUTF8)) + waypointGroupsFilename(dir));
		return true;
	}
	std::string invariantError;
	if (!map.waypoints.validateInvariants(&invariantError)) {
		error("Waypoint groups are inconsistent: %s", wxstr(invariantError));
		return false;
	}

	std::string saveError;
	const bool saved = stageSidecarXml(dir, waypointGroupsFilename(dir), saveError, transaction, [&](pugi::xml_document& doc) {
		if (!prependXmlDeclaration(doc)) {
			return false;
		}

		pugi::xml_node root = doc.append_child("waypointgroups");
		for (const auto& category : map.waypoints.categories()) {
			pugi::xml_node categoryNode = root.append_child("category");
			categoryNode.append_attribute("name") = category.c_str();
			const auto& categoryOrders = map.waypoints.categoryWaypointOrders();
			const auto found = categoryOrders.find(category);
			if (found != categoryOrders.end()) {
				for (const auto& waypointName : found->second) {
					if (const Waypoint* waypoint = map.waypoints.getWaypoint(waypointName)) {
						pugi::xml_node waypointNode = root.append_child("waypoint");
						waypointNode.append_attribute("name") = waypoint->name.c_str();
						waypointNode.append_attribute("category") = category.c_str();
					}
				}
			}
		}
		for (const auto& waypointName : map.waypoints.uncategorizedOrder()) {
			if (const Waypoint* waypoint = map.waypoints.getWaypoint(waypointName)) {
				pugi::xml_node waypointNode = root.append_child("waypoint");
				waypointNode.append_attribute("name") = waypoint->name.c_str();
				waypointNode.append_attribute("category") = "";
			}
		}
		return true;
	});
	if (!saved) {
		error("%s", wxstr(saveError));
	}
	return saved;
}

bool IOMapOTBM::stageZones(Map& map, const FileName& dir, FileSaveTransaction& transaction) {
	if (map.zonefile.empty()) {
		map.zonefile = nstr(dir.GetName()) + "-zones.xml";
	}

	wxString filepath = dir.GetPath(wxPATH_GET_SEPARATOR | wxPATH_GET_VOLUME);
	filepath += wxString(map.zonefile.c_str(), wxConvUTF8);

	bool hasZones = !map.zones.empty();
	for (MapIterator miter = map.begin(); !hasZones && miter != map.end(); ++miter) {
		Tile* tile = (*miter)->expandedTile();
		hasZones = tile && tile->hasZone();
	}

	// Crystal/Canary always loads the zone sidecar referenced by the OTBM,
	// including maps with no named zones. TFS does not need an empty file.
	if (!hasZones && !wxFileExists(filepath) && map.getStorageFormat() != MapStorageFormat::CanaryCrystal) {
		return true;
	}

	std::string saveError;
	const bool saved = stageSidecarXml(dir, map.zonefile, saveError, transaction, [&](pugi::xml_document& doc) {
		return saveZones(map, doc);
	});
	if (!saved) {
		error("%s", wxstr(saveError));
	}
	return saved;
}

bool IOMapOTBM::saveZones(Map& map, pugi::xml_document& doc) {
	if (!prependXmlDeclaration(doc)) {
		return false;
	}

	pugi::xml_node zoneNodes = doc.append_child("zones");
	std::set<unsigned int> zoneIds;
	std::map<unsigned int, std::string> zoneNames;
	for (const auto& zone : map.zones) {
		if (zone.second != 0) {
			zoneIds.insert(zone.second);
			zoneNames.emplace(zone.second, zone.first);
		}
	}

	// Single map pass: collect, per zone id, the tile positions in iterator order.
	// (Previously this re-scanned the whole map once per zone -> O(tiles * zones).)
	std::map<unsigned int, std::vector<Position>> zonePositions;
	for (MapIterator miter = map.begin(); miter != map.end(); ++miter) {
		Tile* tile = (*miter)->expandedTile();
		if (!tile) {
			continue;
		}

		for (const auto& zoneId : tile->zones) {
			if (zoneId != 0) {
				zoneIds.insert(zoneId);
				zonePositions[zoneId].push_back(tile->getPosition());
			}
		}
	}

	for (const auto& zoneId : zoneIds) {
		const auto nameIt = zoneNames.find(zoneId);
		const std::string zoneName = nameIt == zoneNames.end() ? "Zone " + i2s(zoneId) : nameIt->second;

		pugi::xml_node zoneNode = zoneNodes.append_child("zone");
		zoneNode.append_attribute("name") = zoneName.c_str();
		zoneNode.append_attribute("id") = zoneId;
		zoneNode.append_attribute("zoneid") = zoneId;

		auto positionsIt = zonePositions.find(zoneId);
		if (positionsIt != zonePositions.end()) {
			for (const Position& position : positionsIt->second) {
				pugi::xml_node positionNode = zoneNode.append_child("position");
				positionNode.append_attribute("x") = position.x;
				positionNode.append_attribute("y") = position.y;
				positionNode.append_attribute("z") = position.z;
			}
		}
	}
	return true;
}
