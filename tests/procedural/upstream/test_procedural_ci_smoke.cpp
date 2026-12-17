// SPDX-License-Identifier: GPL-3.0-or-later
#include "procedural/core/level_repair.h"

#include <format>
#include <iostream>
#include <utility>

using namespace rme::procedural;

namespace {
    constexpr uint64_t seed = 1729;
    constexpr MapExtent extent {65536, 65536, 16};
    constexpr SurfaceBudget budget {1u << 20, 64u << 20, 512u << 20};
    constexpr ExitShape shapes[] = {
        {ExitDirection::North, 0, 1, true},
        {ExitDirection::South, 0, -1, true},
        {ExitDirection::West, 1, 0, true},
        {ExitDirection::East, -1, 0, true},
    };

    uint64_t fingerprint(const LevelWorld& world)
    {
        uint64_t hash = world.surface.fingerprint();
        const auto mix = [&hash](uint64_t value) { hash = (hash ^ value) * 1099511628211ULL; };
        mix(world.cave->fingerprint());
        mix(world.exits.exits.size());
        for (const auto& [entrance, cell, shape, distant] : world.exits.exits) {
            mix(entrance);
            mix(cell);
            mix(shape);
            mix(distant);
        }
        mix(world.storeys.size());
        for (const auto& [x0, y0, x1, y1, stairs, arrival, shape] : world.storeys) {
            mix(x0);
            mix(y0);
            mix(x1);
            mix(y1);
            mix(stairs);
            mix(arrival);
            mix(shape);
        }
        return hash;
    }

    bool expectFingerprint(const char* name, uint64_t actual, uint64_t expected)
    {
        std::cout << std::format("{} fingerprint={} expected={}\n", name, actual, expected);
        return actual == expected;
    }
} // namespace

int main()
{
    const SurfaceConfig singleFloor {{100, 100, 7, 100, 100}, seed};
    const auto surface = generateSurface(singleFloor, extent, budget);
    if (!surface || !surface->valid()) {
        std::cerr << "100x100 surface generation failed\n";
        return 1;
    }
    bool ok = expectFingerprint("100x100 surface", surface->fingerprint(), 17159159863505677800ULL);

    SurfaceConfig severalFloors {{100, 100, 7, 500, 500}, seed};
    auto& tuning = severalFloors.tuning;
    tuning.rockPermille = 160;
    tuning.caveEntrances = 12;
    tuning.buildingDensity = 60;
    tuning.buildingStoreys = true;
    tuning.upperFloorPercent = 100;
    auto base = generateSurface(severalFloors, extent, budget);
    if (!base) {
        std::cerr << "500x500 surface generation failed\n";
        return 1;
    }
    auto world = buildLevelWorld(std::move(*base), {}, seed, tuning, {}, shapes, {}, false, {}, shapes);
    if (!world || !world->cave || !world->cave->valid() || world->exits.exits.empty() || world->storeys.empty()) {
        std::cerr << "500x500 generation must produce a cave with exits and building upper storeys\n";
        return 1;
    }
    ok = expectFingerprint("500x500 surface, cave and upper storeys", fingerprint(*world), 7676368215474656558ULL) && ok;
    return ok ? 0 : 1;
}
