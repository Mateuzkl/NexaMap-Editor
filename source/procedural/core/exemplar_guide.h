// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "procedural/core/generation.h"

#include <stop_token>
#include <vector>

namespace rme::procedural {
    struct Exemplar;

    enum class GuideClass : uint8_t { None, Land, Water, Rock, Grass, Dirt, Shore, Count };

    struct ExemplarGuide {
        std::vector<GuideClass> classes;
        std::vector<uint8_t> depth;
        std::vector<uint8_t> seaChannels; // Fixed water between archipelago islands. Empty for other guides.
        bool zonesLand = false;
        bool guidesWater = false;
        bool guidesRock = false;
        uint32_t seaMarginX = 0, seaMarginY = 0;
    };

    // The sample and region must pass the same validation as synthesizeExample.
    // Empty classes mean the sample has no structure above quilt scale, or generation was cancelled.
    ExemplarGuide buildExemplarGuide(
        const Exemplar& sample, const GenerationRegion& region, uint64_t seed, std::stop_token stop = {}, bool archipelago = false
    );
    GuideClass exemplarGuideClass(uint8_t naturalClass);
    GuideClass exemplarZoneClass(uint8_t naturalClass);
    uint64_t exemplarGuideWorkingBytes(const Exemplar& sample, const GenerationRegion& region);
} // namespace rme::procedural
