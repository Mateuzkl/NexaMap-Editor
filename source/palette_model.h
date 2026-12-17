//////////////////////////////////////////////////////////////////////
// This file is part of NexaMap Editor
//////////////////////////////////////////////////////////////////////
// NexaMap Editor is free software: you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation, either version 3 of the License, or
// (at your option) any later version.
//
// NexaMap Editor is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License
// along with this program. If not, see <http://www.gnu.org/licenses/>.
//////////////////////////////////////////////////////////////////////

#ifndef NEXAMAP_PALETTE_MODEL_H_
#define NEXAMAP_PALETTE_MODEL_H_

#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <string>
#include <map>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

class Brush;
class Tileset;
using TilesetContainer = std::map<std::string, Tileset*>;

enum class TilesetSortKey {
	ID = 0,
	Name = 1,
};

enum class TilesetSortDirection {
	Ascending = 0,
	Descending = 1,
};

struct PaletteSearchResult {
	Brush* brush = nullptr;
	int category = 0; // TilesetCategoryType
	std::string tilesetName;
	std::string normalizedName;
};

namespace PaletteModel {

	inline int SanitizeTileSize(int sizePx) {
		if (sizePx != 16 && sizePx != 32 && sizePx != 64 && sizePx != 128) {
			return 32;
		}
		return sizePx;
	}

	inline int DeriveInitialTileSize(int explicitOverride, bool isSmallIcons) {
		if (explicitOverride == 16 || explicitOverride == 32 || explicitOverride == 64 || explicitOverride == 128) {
			return explicitOverride;
		}
		return isSmallIcons ? 16 : 32;
	}

	struct ListItemLayout {
		int iconX = 0;
		int iconY = 0;
		int iconWidth = 32;
		int iconHeight = 32;
		int textX = 0;
		int textY = 0;
		int textWidth = 0;
	};

	inline ListItemLayout CalculateListItemLayout(int rowX, int rowY, int rowWidth, int rowHeight, int iconSize = 32, int charHeight = 14) {
		ListItemLayout layout;
		layout.iconWidth = iconSize;
		layout.iconHeight = iconSize;
		layout.iconX = rowX + 2;
		layout.iconY = rowY + (rowHeight > iconSize ? (rowHeight - iconSize) / 2 : 0);
		layout.textX = layout.iconX + layout.iconWidth + 6;
		layout.textY = rowY + (rowHeight > charHeight ? (rowHeight - charHeight) / 2 : 0);
		layout.textWidth = std::max(0, (rowX + rowWidth) - layout.textX - 4);
		return layout;
	}

	inline std::string NormalizeQuery(std::string_view query) {
		std::string result;
		result.reserve(query.size());
		for (size_t i = 0; i < query.size(); ++i) {
			unsigned char c = static_cast<unsigned char>(query[i]);
			if (c < 0x80) {
				result.push_back(static_cast<char>(std::tolower(c)));
			} else {
				// Preserve UTF-8 multibyte sequences without byte corruption
				result.push_back(static_cast<char>(c));
			}
		}
		return result;
	}

	struct SearchIDs {
		std::array<uint32_t, 4> ids {};
		size_t count = 0;

		void push_back(uint32_t id) {
			if (count < ids.size()) {
				ids[count++] = id;
			}
		}

		const uint32_t* begin() const {
			return ids.data();
		}
		const uint32_t* end() const {
			return ids.data() + count;
		}
		size_t size() const {
			return count;
		}
		bool empty() const {
			return count == 0;
		}
		uint32_t operator[](size_t idx) const {
			return ids[idx];
		}
	};

	template <typename IdContainer>
	inline bool MatchesSearch(std::string_view name, const IdContainer& ids, const std::string& queryLower) {
		if (queryLower.empty()) {
			return true;
		}

		std::string nameLower = NormalizeQuery(name);
		if (nameLower.find(queryLower) != std::string::npos) {
			return true;
		}

		for (uint32_t id : ids) {
			char decimal[10];
			const auto converted = std::to_chars(std::begin(decimal), std::end(decimal), id);
			if (std::string_view(decimal, converted.ptr - decimal).find(queryLower) != std::string::npos) {
				return true;
			}
		}

		return false;
	}

	template <typename ItemPtr, typename GetNameFn, typename GetIdFn>
	void SortItems(std::vector<ItemPtr>& items, TilesetSortKey key, TilesetSortDirection dir, GetNameFn&& getName, GetIdFn&& getId) {
		std::stable_sort(items.begin(), items.end(), [&](const ItemPtr& a, const ItemPtr& b) {
			if (!a && !b) {
				return false;
			}
			if (!a) {
				return false;
			}
			if (!b) {
				return true;
			}

			if (key == TilesetSortKey::ID) {
				uint32_t idA = getId(a);
				uint32_t idB = getId(b);
				if (idA != idB) {
					return dir == TilesetSortDirection::Ascending ? (idA < idB) : (idA > idB);
				}
				std::string na = NormalizeQuery(getName(a));
				std::string nb = NormalizeQuery(getName(b));
				if (na != nb) {
					return dir == TilesetSortDirection::Ascending ? (na < nb) : (na > nb);
				}
			} else {
				std::string na = NormalizeQuery(getName(a));
				std::string nb = NormalizeQuery(getName(b));
				if (na != nb) {
					return dir == TilesetSortDirection::Ascending ? (na < nb) : (na > nb);
				}
				uint32_t idA = getId(a);
				uint32_t idB = getId(b);
				if (idA != idB) {
					return dir == TilesetSortDirection::Ascending ? (idA < idB) : (idA > idB);
				}
			}
			return getId(a) < getId(b);
		});
	}

	template <typename ItemPtr, typename GetNameFn, typename GetIdsFn>
	std::vector<ItemPtr> FilterItems(const std::vector<ItemPtr>& items, const std::string& query, GetNameFn&& getName, GetIdsFn&& getIds) {
		std::string queryLower = NormalizeQuery(query);
		if (queryLower.empty()) {
			return items;
		}

		std::vector<ItemPtr> result;
		result.reserve(items.size());
		for (const auto& item : items) {
			if (!item) {
				continue;
			}
			std::string name = getName(item);
			const auto ids = getIds(item);
			if (MatchesSearch(name, ids, queryLower)) {
				result.push_back(item);
			}
		}
		return result;
	}

	template <typename ItemPtr>
	int RestoreSelection(const std::vector<ItemPtr>& items, const ItemPtr& selectedBefore) {
		if (!selectedBefore) {
			return -1;
		}
		for (size_t i = 0; i < items.size(); ++i) {
			if (items[i] == selectedBefore) {
				return static_cast<int>(i);
			}
		}
		return -1;
	}

	template <typename ItemPtr>
	std::vector<ItemPtr> DeduplicateItems(const std::vector<ItemPtr>& items) {
		std::vector<ItemPtr> result;
		result.reserve(items.size());
		std::unordered_set<ItemPtr> seen;
		for (const auto& it : items) {
			if (it && seen.insert(it).second) {
				result.push_back(it);
			}
		}
		return result;
	}

	// Concrete functions for Brush* instances, resolved in palette_model.cpp
	uint32_t GetBrushSortID(const Brush* brush);
	SearchIDs GetSearchableIDs(const Brush* brush);
	bool BrushMatchesQuery(const Brush* brush, const std::string& queryLower);
	bool IndexedBrushMatchesQuery(const PaletteSearchResult& entry, const std::string& queryLower);
	void SortBrushes(std::vector<Brush*>& brushes, TilesetSortKey key, TilesetSortDirection dir);
	std::vector<Brush*> FilterBrushes(const std::vector<Brush*>& brushes, const std::string& query);
	int RestoreSelectionIndex(const std::vector<Brush*>& brushes, const Brush* selectedBefore);
	std::vector<PaletteSearchResult> AggregateGlobalBrushes(const TilesetContainer& tilesets, int defaultCategory = 0);

} // namespace PaletteModel

#endif // NEXAMAP_PALETTE_MODEL_H_
