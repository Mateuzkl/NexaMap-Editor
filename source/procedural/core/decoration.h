// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "procedural/core/surface.h"
#include <array>
#include <span>

namespace rme::procedural {
    // A position-stable roll that uses the same clump shape as legacy vegetation.
    [[nodiscard]] int32_t groundDecorScore(uint64_t seed, uint32_t x, uint32_t y, uint32_t coverage, uint32_t clump);
    [[nodiscard]] bool groundDecorCovered(uint64_t seed, uint32_t x, uint32_t y, uint32_t coverage, uint32_t clump);

    // Single-tile vegetation and detail kinds placed on top of the surface ground. Pure function of
    // (seed, absolute coordinates, the surface grid), integer math only. Only Grass and Dirt cells
    // ever receive a kind; water, shore, rock and Preserve cells stay None. Water and rock distances
    // look at the grid as given, so cells next to a Preserve cell treat it as plain land.
    enum class DecorKind : uint8_t { None = 0, Tree, Bush, Stone };
    inline constexpr size_t decorKindCount = 3;

    struct DecorGrid {
        GenerationRegion region;
        std::vector<DecorKind> cells;
        [[nodiscard]] bool valid() const noexcept;
    };


// Working memory estimate (flags and output), not a measurement.
inline constexpr uint64_t decorationBytesPerCell = 4;

std::expected<DecorGrid, SurfaceError> generateDecoration(
	const SurfaceGrid& grid, uint64_t seed, std::stop_token stop = {});

// A chance above 1000 (treeScalePermille above maxTreeScalePermille) is SurfaceError::InvalidParameters.
std::expected<DecorGrid, SurfaceError> generateDecoration(
	const SurfaceGrid& grid, uint64_t seed, const DecorTuning& tuning, std::stop_token stop = {});

// Exact row-major blocker placement on a semantic floor. Resolved mask values:
// 1 = removable decor, 2 = permanent blocker; empty uses conservative classes.
// Rejected blockers are removed from both decoration and the supplied mask.
std::expected<uint32_t, SurfaceError> preserveDecorationConnectivity(
    DecorGrid& decor, std::span<const uint8_t> open, std::array<bool, decorKindCount> blockingClasses,
    std::span<uint8_t> blockingMask = {}, std::stop_token stop = {});

} // namespace rme::procedural
