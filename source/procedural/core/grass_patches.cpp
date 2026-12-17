// SPDX-License-Identifier: GPL-3.0-or-later
#include "procedural/core/grass_patches.h"

#include <algorithm>

namespace rme::procedural {
namespace {
uint64_t mixHash(uint64_t value) noexcept {
	value += 0x9e3779b97f4a7c15ULL;
	value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
	value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
	return value ^ (value >> 31);
}
// Value noise in 0..65535 at a point given in 1/256 cells, on a lattice of `step` cells, with smoothstep weights so the
// field has no creases along the lattice lines.
uint32_t smoothNoise(uint64_t seed, int64_t x, int64_t y, int64_t step) noexcept
{
    const auto corner
        = [&](int64_t cx, int64_t cy) { return int64_t(mixHash(seed ^ mixHash(uint64_t(cx) * 0x100000001b3ULL ^ uint64_t(cy))) & 0xffff); };
    const int64_t s = std::max<int64_t>(1, step) * 256;
    const auto floorDiv = [](int64_t v, int64_t d) { return v >= 0 ? v / d : (v - d + 1) / d; };
    const int64_t cx = floorDiv(x, s), cy = floorDiv(y, s);
    const auto weight = [&](int64_t f) { // 0..65536
        const int64_t t = f * 65536 / s;
        return t * t / 65536 * (3 * 65536 - 2 * t) / 65536;
    };
    const int64_t wx = weight(x - cx * s), wy = weight(y - cy * s);
    const int64_t top = corner(cx, cy) * (65536 - wx) + corner(cx + 1, cy) * wx;
    const int64_t bottom = corner(cx, cy + 1) * (65536 - wx) + corner(cx + 1, cy + 1) * wx;
    return uint32_t((top / 65536 * (65536 - wy) + bottom / 65536 * wy) / 65536);
}

// The field the grass mix patches are cut from: two octaves, sampled at a point displaced by up to half a step, so the
// patch edges wander instead of following the lattice.
uint32_t patchField(uint64_t seed, int64_t x, int64_t y, int64_t step) noexcept
{
    const int64_t px = x * 256 + 128, py = y * 256 + 128;
    const int64_t dx = (int64_t(smoothNoise(seed ^ 0x7761727078ULL, px, py, step)) - 32768) * step * 128 / 32768;
    const int64_t dy = (int64_t(smoothNoise(seed ^ 0x7761727079ULL, px, py, step)) - 32768) * step * 128 / 32768;
    const int64_t fine = std::max<int64_t>(1, step / 2);
    return (2 * smoothNoise(seed, px + dx, py + dy, step) + smoothNoise(seed ^ 0x66696e65ULL, px + dx, py + dy, fine)) / 3;
}
} // namespace

uint32_t grassPatchValue(uint64_t seed, int64_t x, int64_t y, uint32_t step) noexcept {
	const auto corner = [&](int64_t cx, int64_t cy) {
		return uint32_t(mixHash(seed ^ mixHash(uint64_t(cx) * 0x100000001b3ULL ^ uint64_t(cy))) & 0xffff);
	};
	const int64_t s = std::max<int64_t>(1, step);
	const int64_t cx = x >= 0 ? x / s : (x - s + 1) / s, cy = y >= 0 ? y / s : (y - s + 1) / s;
	const uint64_t fx = uint64_t(x - cx * s), fy = uint64_t(y - cy * s);
	const uint64_t top = corner(cx, cy) * (s - fx) + corner(cx + 1, cy) * fx;
	const uint64_t bottom = corner(cx, cy + 1) * (s - fx) + corner(cx + 1, cy + 1) * fx;
	return uint32_t((top * (s - fy) + bottom * fy) / uint64_t(s * s));
}

std::vector<uint8_t> assignGrassPatches(const SurfaceGrid& grid, uint64_t seed,
	std::span<const uint16_t, grassPatchKinds> permille, uint32_t step, std::stop_token stop) {
	if (std::ranges::all_of(permille, [](uint16_t p) { return p == 0; })) return {};
	std::vector<uint8_t> slot(grid.cells.size(), 0);
	const size_t width = grid.region.width, height = grid.region.height;
	const size_t grassCells = size_t(std::ranges::count(grid.cells, SurfaceKind::Grass));
	std::vector<std::pair<uint32_t, uint32_t>> values; // patch value, cell
	for (size_t m = 0; m < grassPatchKinds; ++m) {
		if (!permille[m]) continue;
		if (stop.stop_requested()) return {};
		values.clear();
		for (size_t i = 0; i < grid.cells.size(); ++i) {
			if (grid.cells[i] != SurfaceKind::Grass || slot[i]) continue;
            values.emplace_back(
                patchField(seed ^ grassPatchStreams[m], grid.region.x + int64_t(i % width), grid.region.y + int64_t(i / width), step),
                uint32_t(i)
            );
        }
		const size_t wanted = std::min(values.size(), grassCells * permille[m] / 1000);
		std::ranges::nth_element(values, values.begin() + std::ptrdiff_t(wanted));
		for (size_t k = 0; k < wanted; ++k) slot[values[k].second] = uint8_t(m + 1);
	}
	std::vector<uint8_t> next;
	for (int pass = 0; pass < 2; ++pass) {
		next = slot;
		for (size_t i = 0; i < grid.cells.size(); ++i) {
			if (grid.cells[i] != SurfaceKind::Grass) continue;
			const size_t x = i % width, y = i / width;
			std::array<uint8_t, grassPatchKinds + 1> around {};
			for (const auto [ok, j] : {std::pair{x > 0, i - 1}, std::pair{x + 1 < width, i + 1},
					std::pair{y > 0, i - width}, std::pair{y + 1 < height, i + width}}) {
				if (ok && grid.cells[j] == SurfaceKind::Grass) ++around[slot[j]];
			}
			if (around[slot[i]] >= 2) continue;
			const auto best = std::ranges::max_element(around);
			if (*best >= 2) next[i] = uint8_t(best - around.begin());
		}
		slot.swap(next);
	}
	return slot;
}

} // namespace rme::procedural
