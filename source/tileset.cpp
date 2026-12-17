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

#include "tileset.h"
#include "creatures.h"
#include "creature_brush.h"
#include "items.h"
#include "raw_brush.h"

Tileset::Tileset(Brushes& brushes, const std::string& name) :
	name(name),
	brushes(brushes) {
	////
}

Tileset::~Tileset() {
	for (auto iter = categories.begin(); iter != categories.end(); ++iter) {
		delete *iter;
	}
}

void Tileset::clear() {
	for (auto iter = categories.begin(); iter != categories.end(); ++iter) {
		(*iter)->brushlist.clear();
	}
}

bool Tileset::containsBrush(const Brush* brush) const {
	return std::any_of(categories.begin(), categories.end(), [&](const auto* cat) {
		return cat->containsBrush(brush);
	});
}

TilesetCategory* Tileset::getCategory(TilesetCategoryType type) {
	ASSERT(type >= TILESET_UNKNOWN && type <= TILESET_HOUSE);
	auto iter = std::find_if(categories.begin(), categories.end(), [type](const auto* cat) {
		return cat->getType() == type;
	});
	if (iter != categories.end()) {
		return *iter;
	}
	auto* tsc = newd TilesetCategory(*this, type);
	categories.push_back(tsc);
	return tsc;
}

bool TilesetCategory::containsBrush(const Brush* brush) const {
	return std::any_of(brushlist.begin(), brushlist.end(), [&](const auto* b) {
		return b == brush;
	});
}

const TilesetCategory* Tileset::getCategory(TilesetCategoryType type) const {
	ASSERT(type >= TILESET_UNKNOWN && type <= TILESET_HOUSE);
	auto iter = std::find_if(categories.begin(), categories.end(), [type](const auto* cat) {
		return cat->getType() == type;
	});
	if (iter != categories.end()) {
		return *iter;
	}
	return nullptr;
}

void Tileset::loadCategory(pugi::xml_node node, wxArrayString& warnings) {
	TilesetCategory* category = nullptr;
	TilesetCategory* subCategory = nullptr;

	const std::string& nodeName = as_lower_str(node.name());
	if (nodeName == "terrain") {
		category = getCategory(TILESET_TERRAIN);
	} else if (nodeName == "collections") {
		category = getCategory(TILESET_COLLECTION);
	} else if (nodeName == "doodad") {
		category = getCategory(TILESET_DOODAD);
	} else if (nodeName == "items") {
		category = getCategory(TILESET_ITEM);
	} else if (nodeName == "raw") {
		category = getCategory(TILESET_RAW);
	} else if (nodeName == "terrain_and_raw") {
		category = getCategory(TILESET_TERRAIN);
		subCategory = getCategory(TILESET_RAW);
	} else if (nodeName == "collections_and_raw") {
		category = getCategory(TILESET_COLLECTION);
		subCategory = getCategory(TILESET_RAW);
	} else if (nodeName == "collections_and_terrain") {
		category = getCategory(TILESET_COLLECTION);
		subCategory = getCategory(TILESET_TERRAIN);
	} else if (nodeName == "doodad_and_raw") {
		category = getCategory(TILESET_DOODAD);
		subCategory = getCategory(TILESET_RAW);
	} else if (nodeName == "items_and_raw") {
		category = getCategory(TILESET_ITEM);
		subCategory = getCategory(TILESET_RAW);
	} else if (nodeName == "creatures") {
		category = getCategory(TILESET_CREATURE);
		for (pugi::xml_node brushNode = node.first_child(); brushNode; brushNode = brushNode.next_sibling()) {
			const std::string& brushName = as_lower_str(brushNode.name());
			if (brushName != "creature") {
				continue;
			}

			pugi::xml_attribute attribute;
			if (!(attribute = brushNode.attribute("name"))) {
				warnings.push_back("Couldn't read creature name tag of creature tileset");
				continue;
			}

			const std::string& creatureName = attribute.as_string();
			CreatureType* ctype = g_creatures[creatureName];
			if (ctype) {
				CreatureBrush* brush;
				if (ctype->brush) {
					brush = ctype->brush;
				} else {
					brush = ctype->brush = newd CreatureBrush(ctype);
					brushes.addBrush(brush);
				}
				brush->flagAsVisible();
				category->brushlist.push_back(brush);
			} else {
				warnings.push_back(wxString("Unknown creature type \"") << wxstr(creatureName) << "\"");
			}
		}
	}

	if (!category) {
		return;
	}

	for (pugi::xml_node brushNode = node.first_child(); brushNode; brushNode = brushNode.next_sibling()) {
		category->loadBrush(brushNode, warnings);
		if (subCategory) {
			subCategory->loadBrush(brushNode, warnings);
		}
	}
}

//

TilesetCategory::TilesetCategory(Tileset& parent, TilesetCategoryType type) :
	type(type), tileset(parent) {
	ASSERT(type >= TILESET_UNKNOWN && type <= TILESET_HOUSE);
}

TilesetCategory::~TilesetCategory() {
	ASSERT(type >= TILESET_UNKNOWN && type <= TILESET_HOUSE);
}

bool TilesetCategory::isTrivial() const {
	return (type == TILESET_ITEM) || (type == TILESET_RAW);
}

void TilesetCategory::loadBrush(pugi::xml_node node, wxArrayString& warnings) {
	pugi::xml_attribute attribute;

	std::string brushName = node.attribute("after").as_string();
	if ((attribute = node.attribute("afteritem"))) {
		const ItemType& it = g_items[xmlAttributeAsUint32(attribute)];
		if (it.id != 0) {
			brushName = it.raw_brush ? it.raw_brush->getName() : std::string();
		}
	}

	const std::string& nodeName = as_lower_str(node.name());
	if (nodeName == "brush") {
		if (!(attribute = node.attribute("name"))) {
			return;
		}

		Brush* brush = tileset.brushes.getBrush(attribute.as_string());
		if (brush) {
			auto insertPosition = brushlist.end();
			if (!brushName.empty()) {
				auto itt = std::find_if(brushlist.begin(), brushlist.end(), [&](const auto* b) {
					return b->getName() == brushName;
				});
				if (itt != brushlist.end()) {
					insertPosition = std::next(itt);
				}
			}
			brush->flagAsVisible();
			brushlist.insert(insertPosition, brush);

			if (type == TILESET_COLLECTION) {
				brush->setCollection();
			}
		} else {
			warnings.push_back("Brush \"" + wxString(attribute.as_string(), wxConvUTF8) + "\" doesn't exist.");
		}
	} else if (nodeName == "item") {
		const auto single = node.attribute("id");
		const uint32_t fromId = xmlAttributeAsUint32(single ? single : node.attribute("fromid"));
		const auto end = node.attribute("toid");
		const uint32_t toId = single || !end ? fromId : xmlAttributeAsUint32(end);
		if (fromId == 0 || toId < fromId) {
			warnings.push_back("Tileset '" + wxstr(tileset.name) + "': invalid item ID or range.");
			return;
		}

		std::vector<Brush*> tempBrushVector;
		g_items.forEachItemTypeInRange(fromId, toId, [&](ItemType& it) {
			RAWBrush* brush;
			if (it.raw_brush) {
				brush = it.raw_brush;
				if (type == TILESET_COLLECTION) {
					it.raw_brush->setCollection();
				}
			} else {
				brush = it.raw_brush = newd RAWBrush(it.id);
				it.has_raw = true;
				if (type == TILESET_COLLECTION) {
					it.raw_brush->setCollection();
				}
				tileset.brushes.addBrush(brush); // This will take care of cleaning up afterwards
			}

			if (type == TILESET_COLLECTION) {
				it.collection_brush = brush;
			}

			if (it.doodad_brush == nullptr && !isTrivial()) {
				it.doodad_brush = brush;
			}

			brush->flagAsVisible();
			tempBrushVector.push_back(brush);
		});
		const uint64_t expected = static_cast<uint64_t>(toId) - fromId + 1;
		if (tempBrushVector.size() < expected) {
			warnings.push_back(wxString::Format("Tileset '%s': item range %u-%u has %llu unknown ID(s).",
				wxstr(tileset.name), fromId, toId, static_cast<unsigned long long>(expected - tempBrushVector.size())));
		}

		auto insertPosition = brushlist.end();
		if (!brushName.empty()) {
			auto itt = std::find_if(brushlist.begin(), brushlist.end(), [&](const auto* b) {
				return b->getName() == brushName;
			});
			if (itt != brushlist.end()) {
				insertPosition = std::next(itt);
			}
		}
		brushlist.insert(insertPosition, tempBrushVector.begin(), tempBrushVector.end());
	}
}
