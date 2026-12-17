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

#ifndef RME_MATERIALS_H_
#define RME_MATERIALS_H_

#include "extension.h"
#include "smart_palette.h"
#include <filesystem>
#include <functional>
#include <unordered_map>

class ItemType;

class Materials {
public:
	Materials();
	~Materials();

	void clear();
	void swap(Materials& other) noexcept;

	const MaterialsExtensionList& getExtensions();

	TilesetContainer tilesets;
	// Query already resolved categories without creating empty ones or loading data.
	static bool hasCollections(const TilesetContainer& tilesets);
	bool hasCollections() const {
		return hasCollections(tilesets);
	}

	bool loadMaterials(const FileName& identifier, wxString& error, wxArrayString& warnings, bool serverIdsToClientIds = false);
	bool loadExtensions(const FileName& identifier, wxString& error, wxArrayString& warnings);
	void createOtherTileset(const std::function<void(size_t, size_t)>& progress = {});
	void addToTileset(const std::string& tilesetName, uint32_t itemId, TilesetCategoryType categoryType);
	void invalidateOtherTileset() {
		other_tileset_valid = false;
		bumpPaletteRevision();
	}
	uint64_t getPaletteRevision() const {
		return paletteRevision;
	}
	void loadSmartPaletteOverrides(wxArrayString& warnings);
	void buildSmartPalettes();
	bool setSmartPaletteOverride(uint32_t itemId, SmartPalette::Category category, wxString& error);
	SmartPalette::Classification classifyAsset(const ItemType& item) const;
	bool hasSmartPalettes() const {
		return !smartPaletteNames.empty();
	}
	bool canEditSmartPalette() const {
		return !smartOverridesPath.empty();
	}
	bool hasSmartPaletteOverrides() const {
		return !smartOverrides.empty();
	}
	const auto& getSmartPaletteCounts() const {
		return smartPaletteCounts;
	}

	bool isInTileset(Item* item, const std::string& tileset) const;
	bool isInTileset(Brush* brush, const std::string& tileset) const;
	bool needSave() const {
		return modified;
	}

	void modify(bool newValue = true) {
		this->modified = newValue;
	}

protected:
	bool loadMaterialsInternal(const FileName& identifier, wxString& error, wxArrayString& warnings, bool serverIdsToClientIds, std::set<wxString>& visited);
	bool unserializeMaterials(const FileName& filename, pugi::xml_node node, wxString& error, wxArrayString& warnings, bool serverIdsToClientIds, std::set<wxString>& visited);
	bool unserializeTileset(pugi::xml_node node, wxArrayString& warnings);

	MaterialsExtensionList extensions;

private:
	bool modified = false;
	// Cache signature of the last createOtherTileset() build, so we can skip the
	// expensive full item-DB + creature rescan when nothing changed.
	size_t other_tileset_creature_count = static_cast<size_t>(-1);
	uint64_t other_tileset_item_revision = 0;
	uint64_t other_tileset_creature_revision = 0;
	bool other_tileset_valid = false;
	// Drawn from one process-wide counter, so a revision also identifies the
	// resource session: cached palette views never mistake another session's
	// state for their own.
	void bumpPaletteRevision();
	uint64_t paletteRevision = 0;
	std::vector<std::string> smartPaletteNames;
	std::array<size_t, SmartPalette::Count> smartPaletteCounts {};
	std::unordered_map<uint32_t, std::pair<uint32_t, SmartPalette::Category>> smartOverrides;
	std::filesystem::path smartOverridesPath;
	Materials(const Materials&);
	Materials& operator=(const Materials&);
};

extern Materials g_materials;

#endif
