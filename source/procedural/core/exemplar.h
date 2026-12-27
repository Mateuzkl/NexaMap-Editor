// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "procedural/core/generation.h"

#include <algorithm>
#include <array>
#include <expected>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace rme::procedural {

    inline constexpr uint16_t exemplarSide = 512;
    inline constexpr uint16_t exemplarAtlasHeight = 8 * (exemplarSide + 2);
    inline constexpr size_t maxExemplarCells = 1u << 20;
    inline constexpr size_t exemplarStackSize = 16;
    inline constexpr size_t maxExemplarEntries = UINT16_MAX;
    inline constexpr size_t maxStyleProfileBytes = 8u << 20;

    struct ExemplarGround {
        std::string name;
        uint16_t item = 0;
        bool brush = false;
        uint8_t naturalClass = 255; // I53 projection, or absent
        bool walkway = false;
        bool blocking = false;
        bool operator==(const ExemplarGround&) const = default;
    };

    using ExemplarStack = std::array<uint16_t, exemplarStackSize>;

    struct ExemplarLabel {
        uint16_t ground = 0; // one-based
        ExemplarStack items {}; // bottom first, zero padded
        bool blocking = false;
        bool manualBorder = false;
        bool operator==(const ExemplarLabel&) const = default;
    };

    struct Exemplar {
        uint16_t width = 0, height = 0;
        std::vector<ExemplarGround> grounds;
        std::vector<ExemplarLabel> labels;
        std::vector<uint16_t> cells; // one-based label, zero for unsampled ground
        // One-based index of the first cell in an indivisible object; zero for ordinary cells.
        std::vector<uint32_t> groups;
        // Auto-border items the sample leaves out, ascending; the output drops them after auto-bordering.
        std::vector<uint16_t> bareBorders;
        bool operator==(const Exemplar&) const = default;
    };

    inline constexpr size_t maxLearnedFootprintCells = 128;
    [[nodiscard]] bool validExemplar(const Exemplar& sample);
    [[nodiscard]] bool hasOversizedFootprints(const Exemplar& sample);
    [[nodiscard]] std::string encodeExemplar(const Exemplar& sample);
    [[nodiscard]] std::optional<Exemplar> decodeExemplar(std::string_view text);
    [[nodiscard]] std::expected<Exemplar, std::string> mergeExemplars(std::span<const Exemplar* const> samples);

    // A brush can draw its border onto the ground itself (a shoreline piece standing for sand).
    // Profiles learned before that was recognised keep such a piece as the brush ground's item
    // and list the brush's pieces as bare borders. baseOf maps a piece to its base ground, or 0.
    template <typename BaseOf>
    void rebaseGroundBorders(Exemplar& sample, BaseOf&& baseOf)
    {
        std::vector<uint16_t> rebased;
        for (auto& ground : sample.grounds) {
            if (const uint16_t base = ground.brush ? baseOf(ground.item) : 0) {
                ground.item = base;
                rebased.push_back(base);
            }
        }
        std::erase_if(sample.bareBorders, [&](uint16_t id) {
            const uint16_t base = baseOf(id);
            return base && std::ranges::find(rebased, base) != rebased.end();
        });
    }

    struct ExampleGrid {
        std::vector<uint16_t> grounds, labels;
        std::vector<uint8_t> atomic;
        // Learned border pieces to add beneath the existing stack at a cell.
        std::vector<std::pair<uint32_t, ExemplarStack>> borderAdditions;
        // One-based exemplar ground indices of the host and its generated summit.
        std::optional<std::pair<uint16_t, uint16_t>> plateauGrounds;
        bool operator==(const ExampleGrid&) const = default;
    };

    enum class ExampleError { InvalidInput, Cancelled, AllocationFailed };
    // Cardinal coverage of passable border sprites. Corners and other borders never satisfy a straight edge.
    enum class ExemplarBorderShape : uint8_t {
        East,
        South,
        West,
        North,
        SouthEast,
        SouthWest,
        NorthWest,
        NorthEast,
        OtherBorder,
        Item,
        WalkwayTrim
    };
    using ExemplarBorderShapes = std::array<ExemplarBorderShape, 1u << 16>;

    // Keep the label indices so the original cell still identifies its sampled trim.
    [[nodiscard]] std::vector<ExemplarStack> extractWalkwayTrim(Exemplar& sample, const ExemplarBorderShapes& shapes);
    [[nodiscard]] std::expected<ExampleGrid, ExampleError> synthesizeExample(
        const Exemplar& sample, const GenerationRegion& region, uint64_t seed, std::span<const uint8_t> mask = {},
        std::span<const uint8_t> protection = {}, std::stop_token stop = {}, bool archipelago = false,
        const ExemplarBorderShapes* borderShapes = nullptr, std::span<const ExemplarStack> walkwayTrim = {}
    );
    [[nodiscard]] std::vector<uint8_t> exampleClasses(const Exemplar& sample, std::span<const uint16_t> grounds);
    [[nodiscard]] uint64_t exampleWorkingBytes(const Exemplar& sample, const GenerationRegion& region);

} // namespace rme::procedural
