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

#ifndef RME_MAP_IO_H_
#define RME_MAP_IO_H_

#include "client_version.h"

#include <cstdint>
#include <limits>
#include <utility>

enum ImportType {
	IMPORT_DONT,
	IMPORT_MERGE,
	IMPORT_SMART_MERGE,
	IMPORT_INSERT,
};

class Map;

class ItemIdCodec {
public:
	virtual ~ItemIdCodec() = default;

	virtual bool Decode(uint16_t storedId, uint16_t& serverId) const = 0;
	virtual bool Encode(uint16_t serverId, uint16_t& storedId) const = 0;
};

class IOMap {
protected:
	wxArrayString warnings;
	wxString errorstr;

	// wxString is a class type, so it can never be the anchor argument of
	// va_start() -- the previous vararg form was undefined behaviour. These
	// forward to wxString::Format, which is type-safe and takes the existing
	// call sites unchanged.
	template <typename... Args>
	void warning(const wxString& format, Args&&... args) {
		warnings.push_back(wxString::Format(format, std::forward<Args>(args)...));
	}

	template <typename... Args>
	void error(const wxString& format, Args&&... args) {
		errorstr = wxString::Format(format, std::forward<Args>(args)...);
	}

public:
	IOMap() {
		version.otbm = MAP_OTBM_1;
		version.client = CLIENT_VERSION_NONE;
	}
	virtual ~IOMap() { }

	MapVersion version;
	// Counted during load, where item nodes only hold a const IOMap reference.
	mutable uint64_t discardedItemChildren = 0;
	// Teleports whose destination floor does not exist, loaded without one.
	mutable uint64_t invalidTeleportDestinations = 0;

	wxArrayString& getWarnings() {
		return warnings;
	}
	wxString& getError() {
		return errorstr;
	}

	void setItemIdCodec(const ItemIdCodec* codec) {
		itemIdCodec = codec;
	}
	bool hasItemIdCodec() const {
		return itemIdCodec != nullptr;
	}
	bool decodeStoredItemId(uint16_t storedId, uint16_t& serverId) const {
		if (!itemIdCodec) {
			serverId = storedId;
			return true;
		}
		return itemIdCodec->Decode(storedId, serverId);
	}
	bool encodeStoredItemId(uint32_t serverId, uint16_t& storedId) const {
		if (serverId > std::numeric_limits<uint16_t>::max()) {
			return false;
		}
		const uint16_t id16 = static_cast<uint16_t>(serverId);
		if (!itemIdCodec) {
			storedId = id16;
			return true;
		}
		return itemIdCodec->Encode(id16, storedId);
	}

	virtual bool loadMap(Map& map, const FileName& identifier) = 0;
	virtual bool saveMap(Map& map, const FileName& identifier) = 0;

private:
	const ItemIdCodec* itemIdCodec = nullptr;
};

#endif
