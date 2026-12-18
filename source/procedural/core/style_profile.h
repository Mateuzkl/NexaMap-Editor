// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "procedural/core/candidate_band.h"
#include "procedural/core/decor_stats.h"
#include "procedural/core/decoration.h"
#include "procedural/core/generation.h"
#include "procedural/core/exemplar.h"
#include "procedural/core/semantic_map.h"

#include <array>
#include <cstdint>
#include <expected>
#include <optional>
#include <set>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace rme::procedural {

// Versioned style profile (plan 4.1 step 5, 4.3: profile per client, level and assets). It stores
// the client and asset fingerprints it was learned with, which floors it covers, a key map from
// the client's ground brush names to coarse kinds (no item ids), and integer statistics projected
// through that map. A profile is refused for another client or other assets.

// Coarse ground kinds of the style profile. Water is not split into lake and river: the key does
// not say which, so that split belongs to shape features (D9) and the generator mapping (G4-C).
enum class StyleKind : uint8_t {
	Grass, Dirt, Rock, Shore, Water,
	Other,     // valid ground with no generator kind: floors, roofs, stairs, hazards, biome grounds
	Unmapped,  // no rule matched; reported, never guessed
	NoGround   // the tile has no ground brush
};
inline constexpr size_t styleKindCount = 8;

[[nodiscard]] const char* styleKindName(StyleKind kind) noexcept;
[[nodiscard]] bool parseStyleKind(std::string_view name, StyleKind& out) noexcept;

// A rule fires when `token` is one of the lowercase alphanumeric words of the brush name. Rules are
// tried in order, so qualifiers (roof, floor, hole) come before base grounds (grass, dirt).
struct KeyRule {
	std::string_view token;
	StyleKind kind;
};
[[nodiscard]] std::span<const KeyRule> defaultKeyRules() noexcept;

struct KeyMapEntry {
	std::string key;              // ground brush name; empty = no ground; no tab or newline
	StyleKind kind = StyleKind::Unmapped;
	std::string rule;             // token that decided it, empty when none or set by hand
	bool operator==(const KeyMapEntry&) const = default;
};

// Order of the output follows `keys`. The empty key is always NoGround; a name no rule matches is Unmapped.
[[nodiscard]] std::vector<KeyMapEntry> proposeKeyMap(std::span<const std::string> keys, std::span<const KeyRule> rules);

enum class ProfileError : uint8_t {
    BadFormat,
    UnsupportedSchema,
    UnknownKind,
    DuplicateKey,
    InvalidRange,
    EmptyField,
    InvalidKey,
    ZeroItemId
};

inline constexpr std::string_view keyMapSchema = "g4-keymap/1";

// Text form of a key map alone, reviewed and edited by hand: `g4-keymap/1`, then one line per key:
// key, kind, rule (or -), key text; a key may be empty but contains no tab or newline.
[[nodiscard]] std::expected<std::string, ProfileError> serializeKeyMap(std::span<const KeyMapEntry> keymap);
[[nodiscard]] std::expected<std::vector<KeyMapEntry>, ProfileError> parseKeyMap(std::string_view text);

enum class StyleLevel : uint8_t { Surface, Underground };

struct StyleStats {
	std::array<uint64_t, styleKindCount> kindTiles {};
	// pairs[a][b]: tiles of kind a with an existing east or south neighbour of kind b, counted once per pair.
	std::array<std::array<uint64_t, styleKindCount>, styleKindCount> pairs {};
	bool operator==(const StyleStats&) const = default;
};

struct ProfileSource {
	std::string alias;
	uint32_t weightPermille = 0;
	bool operator==(const ProfileSource&) const = default;
};

// The five natural kinds (Grass..Water) are the ones the surface generator can produce and a
// target is defined on. Other, Unmapped and NoGround are left out of shares and adjacency.
inline constexpr size_t naturalKindCount = 5;

// Distribution a generator is fitted to, in parts per million of natural tiles / natural neighbour pairs.
struct StyleTarget {
	std::array<uint32_t, naturalKindCount> sharesPpm {};
	// Symmetric: adjacencyPpm[a][b] == adjacencyPpm[b][a]; all entries sum to about 1 000 000.
	std::array<std::array<uint32_t, naturalKindCount>, naturalKindCount> adjacencyPpm {};
	bool operator==(const StyleTarget&) const = default;
};

// Target of one set of counts, or nullopt when it has no natural tile or no natural neighbour pair.
[[nodiscard]] std::optional<StyleTarget> targetFromStats(const StyleStats& stats) noexcept;

struct MapStats {
	std::string alias;
	std::string family;
	StyleStats stats;
};

struct TargetBuild {
	StyleTarget target;
	std::vector<ProfileSource> used;     // weightPermille of each map that counted, in input order
	std::vector<std::string> excluded;   // aliases with too few natural tiles or no pairs
	uint32_t familyCount = 0;
};

enum class TargetError : uint8_t { NothingUsable, AllocationFailed };

// Every family counts the same, every map inside a family the same, so a large map or a family with
// many maps does not dominate. A map counts only with at least minNaturalTiles natural tiles.
[[nodiscard]] std::expected<TargetBuild, TargetError> buildTarget(std::span<const MapStats> maps, uint64_t minNaturalTiles);

inline constexpr std::string_view statsSchema = "g4-kindstats/1";
[[nodiscard]] std::string serializeStats(const StyleStats& stats);
[[nodiscard]] std::expected<StyleStats, ProfileError> parseStats(std::string_view text);

// Ground brush a style used most for each natural kind, so that choosing the profile can also choose the
// brushes (winter: snowy mountain). Entry i belongs to StyleKind i (Grass..Water); empty = the style has no
// brush that clearly carries that kind (most of its tiles are ground items no brush owns, or too few tiles).
using StylePalette = std::array<std::string, naturalKindCount>;

struct KeyTiles {
	std::string key;
	uint64_t tiles = 0;
};

// Per kind (through `keymap`): the brushed key with the most tiles, but only when it has at least minTiles
// tiles and at least minSharePercent percent of all tiles of that kind. Keys that start with "item " are
// ground items without a brush and are never chosen, though they count towards the kind's total.
// `usable`, when given, lists the brush names this client's generator can place at all (some brushes, e.g.
// ones with outer borders, always draw outside the generated area and are refused); only those are chosen,
// though every tile still counts towards the kind's total.
[[nodiscard]] StylePalette choosePalette(std::span<const KeyMapEntry> keymap, std::span<const KeyTiles> tiles,
	uint64_t minTiles = 200, uint32_t minSharePercent = 25, const std::set<std::string>* usable = nullptr);

// Doodad brush a style used most for trees, bushes and stones (entry 0, 1, 2), by the name classification of
// classifyDoodadBrush; empty = none clearly carries that kind. `items` are surface items per doodad brush name.
// Same thresholds and `usable` rule as choosePalette; a brush that is not classified as that kind never counts.
using StyleDecorPalette = std::array<std::string, 3>;
[[nodiscard]] StyleDecorPalette chooseDecorPalette(std::span<const KeyTiles> items,
	uint64_t minItems = 100, uint32_t minSharePercent = 25, const std::set<std::string>* usable = nullptr);

inline constexpr std::string_view profileSchema = "g4-profile/6";

struct StyleMix {
	std::string brush;
	uint32_t permille = 0; // 1..1000 when brush is set, else 0
	bool operator==(const StyleMix&) const = default;
};

struct WalkwayItem {
    uint16_t id = 0;
    uint16_t permille = 0;
    auto operator<=>(const WalkwayItem&) const = default;
};
using WalkwayItems = std::array<WalkwayItem, 32>;

[[nodiscard]] bool validWalkwayItems(const WalkwayItems& items) noexcept;

inline constexpr size_t maxGroundDecorPicks = 8;

struct StyleGroundDecor {
    uint32_t coveragePermille = 0;
    std::vector<StyleMix> picks;
    bool operator==(const StyleGroundDecor&) const = default;
};

using StyleGroundDecorPalettes = std::array<std::optional<StyleGroundDecor>, naturalKindCount>;
inline constexpr size_t maxTreeMix = 3, maxGrassMix = 3, maxOverlays = 32;

// An item laid over other vegetation or bare land (cobwebs, leaves, debris): any learned item that is not a tree,
// bush or stone. `name` is a doodad brush or "raw:item:<id>"; it goes on onTreePpm of the generated trees and
// on onGroundPpm of the other land cells without vegetation.
struct StyleOverlay {
	std::string name;
	uint32_t onTreePpm = 0, onGroundPpm = 0; // parts per million, 0..1000000, not both 0 when name is set
	bool operator==(const StyleOverlay&) const = default;
};

// Vegetation on the cells of one grass mix brush (swamp: no trees, swamp plants as bushes). keepPermille
// per DecorKind Tree, Bush, Stone: share of the generated decoration such a cell keeps (the patch rate
// over the rate on the main grass, at most 1000: a patch only thins, never adds). brushes: the doodad
// brush used there instead of the main one; empty = the main one.
struct StyleMixDecor {
	std::array<uint32_t, 3> keepPermille {1000, 1000, 1000};
	std::array<std::string, 3> brushes;
	bool operator==(const StyleMixDecor&) const = default;
};

// Buildings of the sample (floor tiles of a non-natural ground, walls and doors, in groups of pieces at most two tiles apart, at least 9
// tiles with a wall piece or door): how many per 65536 tiles (SurfaceTuning::buildingDensity, 1..100), the share that are ruins (outline less
// than 80% walled, SurfaceTuning::ruinPercent) and the floor ground and wall brush most used; density 0 = none.
// floorPercent: share of a ruin's area that has floor (1..100; the rest is open ground); compoundPercent: share of the
// buildings whose group is bigger than one room, i.e. rooms built wall to wall (0..100).
struct StyleBuildings {
	uint32_t density = 0, ruinPercent = 0, floorPercent = 100, compoundPercent = 0;
	std::string floor, wall; // wall empty = no walls
	bool operator==(const StyleBuildings&) const = default;
};

inline constexpr size_t maxWallStacks = 64, maxStackItems = 4;
// One wall tile of the sample: the items stacked on it (bottom first, 1..maxStackItems, at least one not a piece of a wall
// brush), the sides with a neighbouring wall tile (bit 0 north, 1 east, 2 south, 3 west) and the share of the wall
// tiles with those sides that held it, ppm. The stacks of one mask sum to at most 1000000; the rest keep the wall brush.
struct StyleWallStack {
	uint32_t sides = 0, ppm = 0;
	std::vector<uint16_t> items;
	bool operator==(const StyleWallStack&) const = default;
};

inline constexpr size_t maxStructures = 8, maxStructureSide = 24, maxStructureCells = 255, maxStructureCellItems = 8;
// One tile of a structure: its offset in the structure's box, its own ground item (0 = the generated ground stays) and the
// items stacked on it, bottom first (0..maxStructureCellItems); a tile has a ground or items.
struct StyleStructureCell {
	uint32_t dx = 0, dy = 0, ground = 0;
	std::vector<uint16_t> items;
	bool operator==(const StyleStructureCell&) const = default;
};
// A group of items standing apart from any building, with the grounds laid for it (a ship wreck by the shore): its box,
// its tiles (1..maxStructureCells, each once), which tiles of the box were water (row-major, empty = none) and how
// often it stood in the sample, ppm of the sample tiles.
struct StyleStructure {
	uint32_t ppm = 0, width = 0, height = 0;
	std::vector<StyleStructureCell> cells;
	std::vector<uint8_t> water;
	bool operator==(const StyleStructure&) const = default;
};

struct StyleProfile {
	std::optional<Exemplar> exemplar;
    bool matchSurfaceCoverage = false;
    std::optional<StyleMix> walkway;
    std::optional<WalkwayShape> walkwayShape;
    WalkwayItems walkwayItems {};
	std::string client;
	std::string otbSha256, datSha256;   // lowercase hex of the client's items.otb and Tibia.dat
	StyleLevel level = StyleLevel::Surface;
	int zMin = 0, zMax = 7;             // Tibia floors: 0..7 surface, 8..15 underground
	std::vector<ProfileSource> sources;
	std::vector<KeyMapEntry> keymap;
	StyleStats stats;                          // raw sums over the sources
	std::optional<StyleTarget> target;         // weighted over the sources
	std::optional<SurfaceTuning> tuning;       // generator parameters fitted to the target
	std::optional<DecorContext> decorTarget;   // vegetation rates by context, weighted over the sources (virtual units)
	std::optional<DecorTuning> decorTuning;    // vegetation chances fitted to decorTarget
	StylePalette palette;                      // brushes the style used (see StylePalette)
	StyleDecorPalette decorPalette;            // doodad brushes the style used (see StyleDecorPalette)
    StyleGroundDecorPalettes groundDecor {};
    // Learned mixes (empty brush = none): further grass brushes in patches, each covering `permille` of the grass,
	// and further tree (bush) brushes, each standing in for the tree (bush) brush on `permille` of the trees (bushes).
	std::array<StyleMix, maxGrassMix> grassMix;
	uint32_t grassPatchStep = 0; // lattice step of the grassMix patch noise, 1..64; 0 = the built-in one
	std::array<StyleMixDecor, maxGrassMix> grassMixDecor; // per grassMix entry; the default for an unused one
	std::array<StyleMix, maxTreeMix> treeMix;
	std::array<StyleMix, maxTreeMix> bushMix;
	std::array<StyleOverlay, maxOverlays> overlays;
	StyleBuildings buildings;
	// Overlay items inside buildings (rubble, bones, drifted sand): onGroundPpm is the share of building floor tiles that
	// hold it; onTreePpm stays 0.
	std::array<StyleOverlay, maxOverlays> interiors;
	// Wall tiles as the sample built them: whole item stacks (bottom first) standing in the line of a wall, per side mask of
	// the neighbouring wall tiles, each on ppm of the wall tiles with that mask (see StyleWallStack).
	std::vector<StyleWallStack> wallStacks;
	// Structures placed whole on the open land (see StyleStructure), at most maxStructures.
	std::vector<StyleStructure> structures;
	// The carpet brush most laid on building floors (drifted sand, rugs); onGroundPpm is the share of the building floor
	// tiles it covers, onTreePpm stays 0; empty name = none.
	StyleOverlay carpet;
	// Share of the land tiles beside rock that carry the optional border of the rock ground (the mountain outline), permille.
	uint32_t rockOutlinePermille = 0;
	// How much of the sample one cannot walk to, permille, so a generated map may leave as much: the rock tiles of the
	// mountains with no floor change on or beside them (their tops cannot be climbed), and the walkable tiles outside the
	// largest walkable area of the sample's floor.
	uint32_t unreachedRockPermille = 0, unreachedWalkPermille = 0;
	std::string shoreTree; // doodad brush or "raw:tree:<id>" of the trees in the water beside land; set with DecorTuning::shoreTreePermille
	// Ranking bands measured on the learned samples, by ascending metric; each one is learnedCandidateBand of its
	// reference. Empty = no learned ranking (M06/M19 use their reviewed g6-bands-v1 bands instead).
	std::vector<CandidateBand> bands;
	bool operator==(const StyleProfile&) const = default;
};

// Refuses tab/newline in keys, duplicate keys, an unordered or out-of-range floor span and empty client/hashes.
// On failure, `reason` (when given) receives the first broken rule in words.
[[nodiscard]] std::expected<void, ProfileError> validateProfile(const StyleProfile& profile, std::string* reason = nullptr);
[[nodiscard]] std::expected<std::string, ProfileError> serializeProfile(const StyleProfile& profile);
[[nodiscard]] std::expected<StyleProfile, ProfileError> parseProfile(std::string_view text);

enum class ProfileCompatibility : uint8_t { Compatible, WrongClient, WrongAssets, WrongLevel };

// `floorZ` is the floor the profile would be applied to.
[[nodiscard]] ProfileCompatibility checkProfile(const StyleProfile& profile, std::string_view client,
	std::string_view otbSha256, std::string_view datSha256, int floorZ) noexcept;

enum class StatsError : uint8_t { KeyNotMapped, InvalidRange, Cancelled, AllocationFailed };

// Counts tiles and neighbour pairs of the floors zMin..zMax through `keymap`. A ground key of the
// map that the key map does not list is an error, not Unmapped. Checks stop once per row; no allocation per tile.
[[nodiscard]] std::expected<StyleStats, StatsError> accumulateKindStats(
	const SemanticMap& map, std::span<const KeyMapEntry> keymap, int zMin, int zMax, std::stop_token stop);

} // namespace rme::procedural
