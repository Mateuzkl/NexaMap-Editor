// SPDX-License-Identifier: GPL-3.0-or-later
#ifndef NEXAMAP_SMART_PALETTE_H_
#define NEXAMAP_SMART_PALETTE_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace SmartPalette {
	enum Category : size_t {
		Grounds,
		Nature,
		Ornamented,
		Walls,
		Borders,
		Mountains,
		Water,
		Stairs,
		Doors,
		Windows,
		Roofs,
		Tables,
		Carpets,
		Furniture,
		Vegetation,
		Doodads,
		Containers,
		Teleports,
		Equipment,
		Raw,
		Uncategorized,
		Count
	};

	inline constexpr std::array<std::string_view, Count> names {
		"Grounds",
		"Grounds - Nature",
		"Grounds - Ornamented",
		"Walls",
		"Borders",
		"Mountains",
		"Water",
		"Stairs",
		"Doors",
		"Windows",
		"Roofs",
		"Tables",
		"Carpets",
		"Furniture",
		"Vegetation",
		"Doodads",
		"Containers",
		"Teleports",
		"Equipment",
		"RAW",
		"Uncategorized",
	};

	struct Classification {
		Category category = Uncategorized;
		const char* evidence = "insufficient evidence";
	};
}

#endif
