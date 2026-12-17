// SPDX-License-Identifier: GPL-3.0-or-later
#include "main.h"

#include "materials_learning.h"

#include "basemap.h"
#include "ground_brush.h"
#include "items.h"
#include "map.h"
#include "tile.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <map>
#include <new>
#include <set>
#include <sstream>
#include <unordered_map>
#include <utility>

namespace MaterialsLearning {

	namespace {

		// Same order as GroundBrush::doBorders and the Border Learning scanner.
		constexpr std::array<std::pair<int, int>, 8> neighbourOffsets { {
			{ -1, -1 },
			{ 0, -1 },
			{ 1, -1 },
			{ -1, 0 },
			{ 1, 0 },
			{ -1, 1 },
			{ 0, 1 },
			{ 1, 1 },
		} };

		const char* EdgeName(BorderType edge) {
			switch (edge) {
				case NORTH_HORIZONTAL:
					return "n";
				case EAST_HORIZONTAL:
					return "e";
				case SOUTH_HORIZONTAL:
					return "s";
				case WEST_HORIZONTAL:
					return "w";
				case NORTHWEST_CORNER:
					return "cnw";
				case NORTHEAST_CORNER:
					return "cne";
				case SOUTHWEST_CORNER:
					return "csw";
				case SOUTHEAST_CORNER:
					return "cse";
				case NORTHWEST_DIAGONAL:
					return "dnw";
				case NORTHEAST_DIAGONAL:
					return "dne";
				case SOUTHWEST_DIAGONAL:
					return "dsw";
				case SOUTHEAST_DIAGONAL:
					return "dse";
				default:
					return nullptr;
			}
		}

		std::string XmlEscape(const std::string& text) {
			std::string out;
			out.reserve(text.size());
			for (const char c : text) {
				switch (c) {
					case '&':
						out += "&amp;";
						break;
					case '<':
						out += "&lt;";
						break;
					case '>':
						out += "&gt;";
						break;
					case '"':
						out += "&quot;";
						break;
					default:
						out += c;
				}
			}
			return out;
		}

		// "--" cannot appear inside an XML comment.
		std::string CommentSafe(std::string text) {
			for (size_t at = text.find("--"); at != std::string::npos; at = text.find("--", at)) {
				text.replace(at, 2, "- -");
			}
			return text;
		}

		bool IsBorderItem(const ItemType& type) {
			// The client's clip flag: drawn right above the ground, like every border.
			return type.alwaysOnBottom && type.alwaysOnTopOrder == 1 && !type.isGroundTile();
		}

		struct Family {
			std::string name;
			size_t tiles = 0;
			std::map<uint32_t, size_t> items; // ground item -> tiles
		};

		// Votes for the outer border of `owner` drawn on tiles of `target`.
		struct Direction {
			size_t observations = 0; // clean boundary tiles of target next to owner
			size_t bordered = 0; // of them, carrying exactly one border item
			std::array<std::map<uint32_t, size_t>, 13> pieces;
		};

	} // namespace

	bool Learn(Map& map, const Options& options, Result& result, std::string& error) try {
		result = {};
		std::vector<Family> families;
		std::unordered_map<std::string, size_t> familyByName;
		std::unordered_map<uint32_t, size_t> familyByItem;
		const auto familyOf = [&](const Item* ground) -> size_t {
			if (!ground) {
				return SIZE_MAX;
			}
			const uint32_t id = ground->getID();
			if (const auto known = familyByItem.find(id); known != familyByItem.end()) {
				return known->second;
			}
			const ItemType& type = g_items[id];
			if (!type.id || !type.isGroundTile()) {
				familyByItem.emplace(id, SIZE_MAX);
				return SIZE_MAX;
			}
			std::string name = type.name;
			std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back()))) {
				name.pop_back();
			}
			if (name.empty()) {
				name = "ground " + std::to_string(id);
			}
			auto [entry, added] = familyByName.try_emplace(name, families.size());
			if (added) {
				families.push_back({ name, 0, {} });
			}
			familyByItem.emplace(id, entry->second);
			return entry->second;
		};

		std::map<std::pair<size_t, size_t>, Direction> directions; // (owner, target)
		for (MapIterator it = map.begin(), end = map.end(); it != end; ++it) {
			Tile* tile = (*it)->get();
			if (!tile || !tile->ground) {
				continue;
			}
			++result.tilesScanned;
			const size_t target = familyOf(tile->ground);
			if (target == SIZE_MAX) {
				continue;
			}
			Family& family = families[target];
			++family.tiles;
			++family.items[tile->ground->getID()];

			const Position position = tile->getPosition();
			std::array<size_t, 8> neighbours;
			for (size_t index = 0; index < neighbourOffsets.size(); ++index) {
				const auto [dx, dy] = neighbourOffsets[index];
				const Tile* neighbour = map.getTile(position.x + dx, position.y + dy, position.z);
				neighbours[index] = neighbour ? familyOf(neighbour->ground) : SIZE_MAX;
			}
			// Clean evidence only: exactly one other family around the tile.
			size_t owner = SIZE_MAX;
			bool mixed = false;
			uint8_t mask = 0;
			for (size_t index = 0; index < neighbours.size(); ++index) {
				const size_t other = neighbours[index];
				if (other == SIZE_MAX || other == target) {
					continue;
				}
				if (owner != SIZE_MAX && other != owner) {
					mixed = true;
					break;
				}
				owner = other;
				mask |= static_cast<uint8_t>(1u << index);
			}
			if (mixed || owner == SIZE_MAX) {
				continue;
			}
			const auto edges = GroundBrush::classifyBorderMask(mask);
			// One piece per tile: a single edge and a single border item.
			if (edges[0] == BORDER_NONE || edges[1] != BORDER_NONE || !EdgeName(edges[0])) {
				continue;
			}
			uint32_t borderItem = 0;
			size_t borderItems = 0;
			for (const Item* item : tile->items) {
				if (item && IsBorderItem(g_items[item->getID()])) {
					borderItem = item->getID();
					++borderItems;
				}
			}
			Direction& direction = directions[{ owner, target }];
			++direction.observations;
			if (borderItems == 1) {
				++direction.bordered;
				++direction.pieces[edges[0]][borderItem];
			}
		}

		result.families = families.size();
		std::vector<size_t> kept;
		for (size_t index = 0; index < families.size(); ++index) {
			if (families[index].tiles >= options.minimumFamilyTiles) {
				kept.push_back(index);
			}
		}
		std::vector<bool> isKept(families.size(), false);
		for (const size_t index : kept) {
			isKept[index] = true;
		}

		// Decide each transition's owner and its pieces.
		struct Rule {
			size_t owner;
			size_t target;
			size_t votes;
			std::array<uint32_t, 13> pieces {};
			size_t pieceCount = 0;
		};
		std::vector<Rule> rules;
		std::set<std::pair<size_t, size_t>> decided;
		for (const auto& [key, direction] : directions) {
			const auto [owner, target] = key;
			if (!isKept[owner] || !isKept[target] || decided.contains(std::minmax(owner, target))) {
				continue;
			}
			decided.insert(std::minmax(owner, target));
			const auto reverse = directions.find({ target, owner });
			const size_t forward = direction.bordered;
			const size_t backward = reverse == directions.end() ? 0 : reverse->second.bordered;
			const bool forwardWins = forward >= backward;
			const size_t winnerVotes = forwardWins ? forward : backward;
			const size_t loserVotes = forwardWins ? backward : forward;
			const std::string pair = families[owner].name + " / " + families[target].name;
			if (winnerVotes < options.minimumOwnerVotes) {
				continue; // too few bordered tiles: the map does not border this pair
			}
			if (static_cast<double>(winnerVotes) < options.ownerDominance * static_cast<double>(loserVotes)) {
				result.notes.push_back(pair + ": borders on both sides (" + std::to_string(forward) + " / " + std::to_string(backward) + "), no owner");
				continue;
			}
			const Direction& winner = forwardWins ? direction : reverse->second;
			Rule rule { forwardWins ? owner : target, forwardWins ? target : owner, winnerVotes };
			for (size_t edge = NORTH_HORIZONTAL; edge <= SOUTHWEST_DIAGONAL; ++edge) {
				size_t total = 0;
				size_t best = 0;
				uint32_t bestItem = 0;
				for (const auto& [item, count] : winner.pieces[edge]) {
					total += count;
					if (count > best) {
						best = count;
						bestItem = item;
					}
				}
				if (best >= options.minimumPieceVotes && static_cast<double>(best) >= options.minimumPieceShare * static_cast<double>(total)) {
					rule.pieces[edge] = bestItem;
					++rule.pieceCount;
				}
			}
			if (rule.pieceCount < options.minimumBorderPieces) {
				result.notes.push_back(pair + ": only " + std::to_string(rule.pieceCount) + " pieces agree, border not written");
				continue;
			}
			rules.push_back(rule);
		}

		// Z-order: the owner of a border draws above its target. Families are
		// ranked by how many borders they own minus how many they receive, then
		// rules that still point downwards are dropped rather than broken.
		std::vector<int> score(families.size(), 0);
		for (const auto& rule : rules) {
			++score[rule.owner];
			--score[rule.target];
		}
		std::vector<size_t> order = kept;
		std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
			if (score[a] != score[b]) {
				return score[a] < score[b];
			}
			return families[a].tiles > families[b].tiles; // large grounds below small ones
		});
		std::vector<int> zOrder(families.size(), 0);
		for (size_t rank = 0; rank < order.size(); ++rank) {
			zOrder[order[rank]] = 1000 + static_cast<int>(rank) * 10;
		}
		// Relax: repeatedly raise owners above their targets (bounded passes).
		for (size_t pass = 0; pass < order.size(); ++pass) {
			bool moved = false;
			for (const auto& rule : rules) {
				if (zOrder[rule.owner] <= zOrder[rule.target]) {
					zOrder[rule.owner] = zOrder[rule.target] + 5;
					moved = true;
				}
			}
			if (!moved) {
				break;
			}
		}
		std::erase_if(rules, [&](const Rule& rule) {
			if (zOrder[rule.owner] > zOrder[rule.target]) {
				return false;
			}
			result.notes.push_back(families[rule.owner].name + " / " + families[rule.target].name + ": conflicts with the drawing order of other borders, not written");
			return true;
		});

		// Identical piece sets share one border id.
		std::map<std::array<uint32_t, 13>, int> borderIds;
		std::ostringstream borders;
		for (const auto& rule : rules) {
			auto [entry, added] = borderIds.try_emplace(rule.pieces, static_cast<int>(borderIds.size()) + 1);
			if (!added) {
				continue;
			}
			borders << "\t<border id=\"" << entry->second << "\"> <!-- " << CommentSafe(XmlEscape(families[rule.owner].name)) << " over " << CommentSafe(XmlEscape(families[rule.target].name)) << " -->\r\n";
			for (size_t edge = NORTH_HORIZONTAL; edge <= SOUTHWEST_DIAGONAL; ++edge) {
				if (rule.pieces[edge] != 0) {
					borders << "\t\t<borderitem edge=\"" << EdgeName(static_cast<BorderType>(edge)) << "\" item=\"" << rule.pieces[edge] << "\"/>\r\n";
				}
			}
			borders << "\t</border>\r\n";
		}

		std::ostringstream xml;
		xml << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\r\n";
		xml << "<!--\r\n  Learned by NexaMap from the map of this workspace: ground brushes grouped by item name,\r\n"
			   "  and outer borders where the map agrees on each piece. Review them in Border Workspace.\r\n"
			   "  Delete this file to return the workspace to RAW items only.\r\n-->\r\n";
		xml << "<materials>\r\n";
		xml << borders.str();
		// Declare every brush first, so a border may point at a brush defined later.
		for (const size_t index : kept) {
			xml << "\t<brush name=\"" << XmlEscape(families[index].name) << "\" type=\"ground\"/>\r\n";
		}
		for (const size_t index : kept) {
			const Family& family = families[index];
			uint32_t lookId = 0;
			size_t lookCount = 0;
			for (const auto& [item, count] : family.items) {
				if (count > lookCount) {
					lookCount = count;
					lookId = item;
				}
			}
			xml << "\t<brush name=\"" << XmlEscape(family.name) << "\" type=\"ground\" server_lookid=\"" << lookId << "\" z-order=\"" << zOrder[index] << "\">\r\n";
			for (const auto& [item, count] : family.items) {
				// Variants under 2% of the family keep chance 0: recognised as this
				// ground for borders, but not painted.
				const size_t chance = count * 50 >= family.tiles ? std::max<size_t>(1, count * 1000 / family.tiles) : 0;
				xml << "\t\t<item id=\"" << item << "\" chance=\"" << chance << "\"/>\r\n";
			}
			for (const auto& rule : rules) {
				if (rule.owner == index) {
					xml << "\t\t<border align=\"outer\" to=\"" << XmlEscape(families[rule.target].name) << "\" id=\"" << borderIds.at(rule.pieces) << "\"/>\r\n";
				}
			}
			xml << "\t</brush>\r\n";
		}
		xml << "</materials>\r\n";

		for (const auto& rule : rules) {
			result.rules.push_back({ families[rule.owner].name, families[rule.target].name, rule.votes, rule.pieceCount, borderIds.at(rule.pieces) });
		}
		result.xml = xml.str();
		result.brushes = kept.size();
		result.borders = borderIds.size();
		return true;
	} catch (const std::bad_alloc&) {
		error = "Not enough memory to learn materials from the map.";
		return false;
	}

} // namespace MaterialsLearning
