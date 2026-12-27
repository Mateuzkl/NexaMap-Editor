// SPDX-License-Identifier: GPL-3.0-or-later
//////////////////////////////////////////////////////////////////////
// Learns ground brushes and their outer borders from a map, for custom
// workspaces that ship no materials. Everything comes from the map and the
// workspace's own item flags: grounds are grouped by item name, border items
// are the items the client marks as borders (clip order), and a border piece
// is only kept where most of the map agrees on it. Nothing is taken from
// another client's catalog, so no rule refers to an item the workspace uses
// differently.
//////////////////////////////////////////////////////////////////////

#ifndef NEXAMAP_MATERIALS_LEARNING_H_
#define NEXAMAP_MATERIALS_LEARNING_H_

#include <cstddef>
#include <string>
#include <vector>

class Map;

namespace MaterialsLearning {

	struct Options {
		// A ground family needs this many tiles on the map to become a brush.
		size_t minimumFamilyTiles = 50;
		// A border piece needs this many clean observations...
		size_t minimumPieceVotes = 3;
		// ...and this share of the observations of its edge.
		double minimumPieceShare = 0.6;
		// A border is only written with at least this many of its 12 pieces.
		size_t minimumBorderPieces = 4;
		// The owner side of a transition needs this many bordered observations,
		// and at least `ownerDominance` times the other side's.
		size_t minimumOwnerVotes = 12;
		double ownerDominance = 2.0;
	};

	struct LearnedBorderRule {
		std::string owner; // the brush whose outer border it is
		std::string target; // drawn on tiles of this brush
		size_t observations = 0;
		size_t pieces = 0;
		int borderId = 0;
	};

	struct Result {
		std::string xml;
		size_t tilesScanned = 0;
		size_t families = 0;
		size_t brushes = 0;
		size_t borders = 0;
		std::vector<LearnedBorderRule> rules;
		std::vector<std::string> notes; // rules refused and why
	};

	// Scans every tile of every floor. Runs on the thread that owns the map.
	bool Learn(Map& map, const Options& options, Result& result, std::string& error);

} // namespace MaterialsLearning

#endif
