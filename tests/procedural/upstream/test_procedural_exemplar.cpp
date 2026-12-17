// SPDX-License-Identifier: GPL-3.0-or-later
#include "procedural/core/copy_guard.h"
#include "procedural/core/exemplar.h"
#include "procedural/core/exemplar_guide.h"
#include "procedural/core/level_repair.h"
#include "procedural/core/style_profile.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <format>
#include <iostream>
#include <set>
#include <span>
#include <stdexcept>
#include <tuple>
#include <vector>

using namespace rme::procedural;
namespace {
    void require(bool ok, const char* message)
    {
        if (!ok) {
            throw std::runtime_error(message);
        }
    }

    Exemplar fixture()
    {
        Exemplar sample {
            64,
            64,
            {{"grass", 100, true, 0}, {"water", 101, true, 4}, {"item planks", 102, false, 255}},
            {{1}, {1, {200, 201}}, {1, {202}}, {2}, {2, {203}}, {3, {204}}}
        };
        for (uint32_t y = 0; y < sample.height; ++y) {
            for (uint32_t x = 0; x < sample.width; ++x) {
                const auto v = (x * 53 + y * 31 + x * y * 19) % 97;
                if ((x == 26 || x == 27) && y % 16 >= 4 && y % 16 <= 9) {
                    sample.cells.push_back(6);
                } else if ((x + y / 3) % 23 < 9) {
                    sample.cells.push_back(v < 14 ? 5 : 4);
                } else {
                    sample.cells.push_back(v < 3 ? 3 : v < 33 ? 2 : 1);
                }
            }
        }
        return sample;
    }

    void format(const Exemplar& sample)
    {
        StyleProfile old;
        old.client = "10.98";
        old.otbSha256 = std::string(64, 'a');
        old.datSha256 = std::string(64, 'b');
        const auto legacy = serializeProfile(old).value();
        require(serializeProfile(parseProfile(legacy).value()).value() == legacy, "legacy bytes changed");
        old.exemplar = sample;
        const auto text = serializeProfile(old).value();
        require(parseProfile(text).value() == old && text.starts_with(legacy), "profile round trip");
        auto encoded = encodeExemplar(sample);
        require(decodeExemplar(encoded) == sample, "exemplar round trip");
        require(!decodeExemplar(encoded + "00") && !decodeExemplar(encoded.substr(0, encoded.size() - 2)), "payload length validation");
        encoded.replace(encoded.size() - 4, 4, "ffff");
        require(!decodeExemplar(encoded), "invalid label reference accepted");
        auto bad = sample;
        bad.labels.front().items[1] = 123;
        require(!validExemplar(bad), "stack gap accepted");
        bad = sample;
        bad.width = 513;
        require(!validExemplar(bad), "oversized sample accepted");
        const std::array parts {&sample, &sample};
        const auto atlas = mergeExemplars(parts).value();
        require(
            atlas.height == 2 * sample.height + 2 && atlas.labels == sample.labels && atlas.grounds == sample.grounds, "atlas dictionaries"
        );
        require(std::ranges::equal(sample.cells, std::span(atlas.cells).last(sample.cells.size())), "second rectangle missing");
    }

    uint64_t gridHash(const ExampleGrid& grid)
    {
        uint64_t hash = 1469598103934665603ULL;
        const auto add = [&](const auto& values) {
            for (auto v : values) {
                hash = (hash ^ v) * 1099511628211ULL;
            }
        };
        add(grid.grounds);
        add(grid.labels);
        add(grid.atomic);
        return hash;
    }

    void oversizedFootprints()
    {
        Exemplar sample;
        require(!hasOversizedFootprints(sample), "profile without footprint metadata should not warn");
        sample.groups.assign(2 * maxLearnedFootprintCells + 1, 0);
        require(!hasOversizedFootprints(sample), "ungrouped cells should not warn");
        std::fill_n(sample.groups.begin(), maxLearnedFootprintCells, 1);
        constexpr auto secondGroup = uint32_t(maxLearnedFootprintCells + 1);
        std::fill_n(sample.groups.begin() + maxLearnedFootprintCells, maxLearnedFootprintCells, secondGroup);
        require(!hasOversizedFootprints(sample), "separate footprints at the cap should not warn");
        sample.groups.back() = secondGroup;
        require(hasOversizedFootprints(sample), "footprint over the cap should warn");
    }

    void guideGating(const Exemplar& sample)
    {
        const GenerationRegion region {104, 312, 7, 128, 128};
        require(buildExemplarGuide(sample, region, 1729).classes.empty(), "narrow water channels enabled the guide");
        const auto expectedHash = gridHash(synthesizeExample(sample, region, 1729).value());
        require(
            gridHash(synthesizeExample(sample, region, 1729, {}, {}, {}, true).value()) == expectedHash,
            "archipelago affected a gated sample"
        );
    }

    void macroGuide()
    {
        constexpr int sampleSide = 128;
        Exemplar sample {
            sampleSide,
            sampleSide,
            {{"sand", 100, true, uint8_t(StyleKind::Shore)},
             {"water", 101, true, uint8_t(StyleKind::Water)},
             {"rock", 102, true, uint8_t(StyleKind::Rock)}},
            {{1}, {2}, {3}},
            std::vector<uint16_t>(sampleSide * sampleSide, 2)
        };
        for (int y = 0; y < sampleSide; ++y) {
            for (int x = 0; x < sampleSide; ++x) {
                const int dx = x - 64, dy = y - 64;
                const int distanceSquared = dx * dx + dy * dy;
                if (distanceSquared < 47 * 47) {
                    sample.cells[y * sampleSide + x] = distanceSquared < 24 * 24 ? 3 : 1;
                }
            }
        }
        constexpr uint64_t seed = 1729;
        constexpr uint32_t side = 320;
        const GenerationRegion region {1000, 1000, 7, side, side};
        const auto island = buildExemplarGuide(sample, region, seed);
        require(island.guidesWater && island.guidesRock, "large island and massif did not enable the guide");
        require(std::ranges::count(island.classes, GuideClass::Rock) > 0, "rock layer is empty");
        // Each default island has a sea frame relative to its own region, even where an adjacent region begins.
        const auto wide = buildExemplarGuide(sample, {region.x, region.y, region.z, side * 2, side}, seed);
        const auto middle = size_t(side / 2) * side;
        require(island.classes[middle + side - 1] == GuideClass::Water, "island reaches the region edge");
        require(wide.classes[2 * middle + side - 1] != GuideClass::Water, "wide region has a sea seam down its center");

        const auto tiled = buildExemplarGuide(sample, {region.x, region.y, region.z, side * 2, side}, seed, {}, true);
        require(tiled.seaChannels.size() == 2 * side * side, "archipelago did not provide a channel mask");
        for (uint32_t half = 0; half < 2; ++half) {
            const auto part = buildExemplarGuide(sample, {region.x + int32_t(half * side), region.y, region.z, side, side}, seed, {}, true);
            require(
                part.classes.size() == side * side && part.depth.size() == part.classes.size()
                    && part.seaChannels.size() == part.classes.size(),
                "guide dimensions changed"
            );
            for (size_t y = 0; y < side; ++y) {
                const auto left = (2 * y + half) * side;
                require(
                    std::ranges::equal(std::span(tiled.classes).subspan(left, side), std::span(part.classes).subspan(y * side, side))
                        && std::ranges::equal(std::span(tiled.depth).subspan(left, side), std::span(part.depth).subspan(y * side, side))
                        && std::ranges::equal(
                            std::span(tiled.seaChannels).subspan(left, side), std::span(part.seaChannels).subspan(y * side, side)
                        ),
                    "archipelago guide differs across adjacent regions"
                );
            }
        }
        const auto archipelago = synthesizeExample(sample, region, seed, {}, {}, {}, true).value();
        require(
            archipelago == synthesizeExample(sample, region, seed, {}, {}, {}, true).value(), "archipelago synthesis is nondeterministic"
        );
        size_t channelCells = 0;
        for (size_t y = 0; y < side; ++y) {
            for (size_t x = 0; x < side; ++x) {
                if (tiled.seaChannels[y * 2 * side + x]) {
                    ++channelCells;
                    require(archipelago.grounds[y * side + x] == 2, "quilt closed a channel between islands");
                }
            }
        }
        require(channelCells > 0, "archipelago did not reserve water between sites");
        const auto grid = synthesizeExample(sample, region, seed).value();
        require(grid == synthesizeExample(sample, region, seed).value(), "guided synthesis is nondeterministic");
        require(grid != synthesizeExample(sample, region, seed + 1).value(), "island synthesis ignores the seed");

        constexpr size_t ring = 4;
        for (size_t y = 0; y < side; ++y) {
            for (size_t x = 0; x < side; ++x) {
                if (std::min({x, y, side - 1 - x, side - 1 - y}) < ring) {
                    require(grid.grounds[y * side + x] == 2, "island sea ring contains land");
                }
            }
        }

        std::vector<uint8_t> seen(grid.grounds.size());
        std::vector<size_t> component;
        size_t land = 0, pools = 0, largestIsland = 0;
        for (size_t i = 0; i < seen.size(); ++i) {
            if (seen[i] || !grid.grounds[i]) {
                continue;
            }
            const bool wet = grid.grounds[i] == 2;
            seen[i] = 1;
            component.assign(1, i);
            bool touchesFrame = false;
            for (size_t head = 0; head < component.size(); ++head) {
                const auto cell = component[head], x = cell % side, y = cell / side;
                touchesFrame |= x == 0 || y == 0 || x + 1 == side || y + 1 == side;
                for (const auto next :
                     {x > 0 ? cell - 1 : cell, x + 1 < side ? cell + 1 : cell, y > 0 ? cell - side : cell,
                      y + 1 < side ? cell + side : cell}) {
                    if (!seen[next] && grid.grounds[next] && (grid.grounds[next] == 2) == wet) {
                        seen[next] = 1;
                        component.push_back(next);
                    }
                }
            }
            if (wet) {
                pools += !touchesFrame;
            } else {
                land += component.size();
                largestIsland = std::max(largestIsland, component.size());
            }
        }
        const double sampleLandShare = 1 - double(std::ranges::count(sample.cells, 2)) / sample.cells.size();
        require(std::abs(double(land) / grid.grounds.size() - sampleLandShare) < 0.04, "island land fraction drifted");
        require(largestIsland >= land * 0.98, "land is split into multiple islands");
        require(pools <= 10, "synthetic island accumulated enclosed pools");

        for (const uint64_t smallSeed : {1, 2, 1729}) {
            const GenerationRegion small {1000, 1000, 7, 24, 24};
            const auto guide = buildExemplarGuide(sample, small, smallSeed);
            const auto guideWater = std::ranges::count(guide.classes, GuideClass::Water);
            require(guideWater > 0 && size_t(guideWater) < guide.classes.size(), "small guide is single-class");
            const auto result = synthesizeExample(sample, small, smallSeed).value();
            require(
                std::ranges::any_of(result.grounds, [](uint16_t ground) { return ground == 1 || ground == 3; })
                    && std::ranges::find(result.grounds, 2) != result.grounds.end(),
                "small synthesis is single-class"
            );
        }
    }

    void islandZoning()
    {
        constexpr int sampleSide = 128;
        Exemplar sample {
            sampleSide,
            sampleSide,
            {{"sand", 100, true, uint8_t(StyleKind::Shore)},
             {"water", 101, true, uint8_t(StyleKind::Water)},
             {"grass", 102, true, uint8_t(StyleKind::Grass)}},
            {{1}, {2}, {3}},
            std::vector<uint16_t>(sampleSide * sampleSide, 2)
        };
        for (int y = 0; y < sampleSide; ++y) {
            for (int x = 0; x < sampleSide; ++x) {
                const int dx = x - sampleSide / 2, dy = y - sampleSide / 2;
                const int distanceSquared = dx * dx + dy * dy;
                if (distanceSquared < 47 * 47) {
                    sample.cells[y * sampleSide + x] = distanceSquared < 26 * 26 ? 3 : 1;
                }
            }
        }
        constexpr uint32_t side = 256;
        constexpr uint64_t seed = 1729;
        const GenerationRegion region {1000, 1000, 7, side, side};
        const auto guide = buildExemplarGuide(sample, region, seed);
        require(guide.zonesLand, "a sand ring and grass core did not enable zoning");
        require(!buildExemplarGuide(sample, region, seed, {}, true).zonesLand, "archipelago enabled single-island zoning");
        const auto grid = synthesizeExample(sample, region, seed).value();
        require(grid == synthesizeExample(sample, region, seed).value(), "zoned synthesis is nondeterministic");

        size_t core = 0, grass = 0, coast = 0, sand = 0;
        for (uint32_t y = 1; y + 1 < side; ++y) {
            for (uint32_t x = 1; x + 1 < side; ++x) {
                const auto i = size_t(y) * side + x;
                if (guide.classes[i] == GuideClass::Grass && guide.depth[i] >= 8) {
                    ++core;
                    grass += grid.grounds[i] == 3;
                }
                // The quilt may shift the coastline by a tile, so follow its own coast rather than the guide's.
                const auto touchesSea = std::ranges::any_of(std::array {i - 1, i + 1, i - side, i + side}, [&](size_t next) {
                    return grid.grounds[next] == 2;
                });
                if (grid.grounds[i] != 2 && touchesSea) {
                    ++coast;
                    sand += grid.grounds[i] == 1;
                }
            }
        }
        require(core > 1000 && grass * 10 >= core * 9, "quilt lost the grass core");
        require(coast > 300 && sand * 10 >= coast * 9, "quilt lost the sand ring");
    }

    void repeatedDirtSpecks()
    {
        constexpr uint32_t sampleSide = 96;
        Exemplar sample {
            sampleSide,
            sampleSide,
            {{"sand", 100, true, uint8_t(StyleKind::Grass)},
             {"water", 101, true, uint8_t(StyleKind::Water)},
             {"dirt", 102, true, uint8_t(StyleKind::Dirt)}},
            {{1}, {2}, {3}, {3, {300}, false, true}},
            std::vector<uint16_t>(sampleSide * sampleSide, 2)
        };
        for (uint32_t y = 10; y < sampleSide - 10; ++y) {
            for (uint32_t x = 10; x < sampleSide - 10; ++x) {
                sample.cells[y * sampleSide + x] = 1;
            }
        }
        for (uint32_t y = 14; y < sampleSide - 14; y += 7) {
            for (uint32_t x = 14; x < sampleSide - 14; x += 8) {
                sample.cells[y * sampleSide + x] = 4;
            }
        }
        for (const auto i : {23 * sampleSide + 17, 37 * sampleSide + 46, 69 * sampleSide + 67}) {
            for (const auto delta : {0u, 1u, 2u, sampleSide, 2 * sampleSide, 2 * sampleSide + 1, 2 * sampleSide + 2}) {
                sample.cells[i + delta] = 4;
            }
            sample.cells[i + sampleSide + 1] = 3;
        }
        const auto countDirt = [](std::span<const uint16_t> grounds, uint32_t side) {
            size_t dirt = 0, singles = 0;
            for (uint32_t y = 1; y + 1 < side; ++y) {
                for (uint32_t x = 1; x + 1 < side; ++x) {
                    const auto i = size_t(y) * side + x;
                    if (grounds[i] == 3) {
                        ++dirt;
                        singles += grounds[i - 1] != 3 && grounds[i + 1] != 3 && grounds[i - side] != 3 && grounds[i + side] != 3;
                    }
                }
            }
            return std::pair {dirt, singles};
        };
        auto source = sample.cells;
        std::ranges::replace(source, 4, 3);
        const auto [sampleDirt, sampleSingles] = countDirt(source, sampleSide);
        constexpr uint32_t side = 256;
        constexpr uint64_t seed = 1729;
        const GenerationRegion region {1000, 1000, 7, side, side};
        require(buildExemplarGuide(sample, region, seed).zonesLand, "dirt speck fixture did not enable zoning");
        const auto grid = synthesizeExample(sample, region, seed).value();
        const auto [dirt, singles] = countDirt(grid.grounds, side);
        require(dirt > 500, "quilt lost its dirt patches");
        // The sample's larger patches are broad. Growing isolated specks should
        // not turn them into straight, one-cell-wide lines.
        size_t strips = 0;
        for (const auto [step, normal] : {std::pair {1u, side}, std::pair {side, 1u}}) {
            const auto thin
                = [&](size_t i) { return grid.grounds[i] == 3 && grid.grounds[i - normal] != 3 && grid.grounds[i + normal] != 3; };
            for (size_t y = 1; y + 1 < side; ++y) {
                for (size_t x = 1; x + 1 < side; ++x) {
                    const auto i = y * side + x;
                    strips += thin(i) && thin(i - step) && thin(i + step);
                }
            }
        }
        require(strips == 0, "quilt grew straight dirt strips");
        require(singles * sampleDirt <= sampleSingles * dirt, "quilt overproduced isolated dirt cells");
        // A patch of four or more cells with an identical copy close by looks stamped.
        std::vector<std::tuple<std::vector<uint32_t>, uint32_t, uint32_t>> patches;
        std::vector<uint8_t> visited(grid.grounds.size());
        for (size_t start = 0; start < grid.grounds.size(); ++start) {
            if (grid.grounds[start] != 3 || visited[start]) {
                continue;
            }
            std::vector<size_t> part {start};
            visited[start] = 1;
            for (size_t k = 0; k < part.size(); ++k) {
                const auto x = part[k] % side, y = part[k] / side;
                for (const auto [dx, dy] : {std::pair {1, 0}, std::pair {0, 1}, std::pair {-1, 0}, std::pair {0, -1}}) {
                    const auto nx = x + dx, ny = y + dy;
                    if (nx < side && ny < side && grid.grounds[ny * side + nx] == 3 && !visited[ny * side + nx]) {
                        visited[ny * side + nx] = 1;
                        part.push_back(ny * side + nx);
                    }
                }
            }
            if (part.size() >= 3) {
                const auto hasSquare = [&](size_t i) {
                    return i % side + 1 < side && i + side + 1 < grid.grounds.size() && grid.grounds[i + 1] == 3
                        && grid.grounds[i + side] == 3 && grid.grounds[i + side + 1] == 3;
                };
                require(std::ranges::any_of(part, hasSquare), "quilt grew a dirt patch only one cell thick");
            }
            if (part.size() < 4) {
                continue;
            }
            const auto left = std::ranges::min(part, {}, [&](size_t i) { return i % side; }) % side;
            const auto top = std::ranges::min(part) / side;
            std::vector<uint32_t> shape;
            for (const auto i : part) {
                shape.push_back(uint32_t((i / side - top) << 16 | (i % side - left)));
            }
            std::ranges::sort(shape);
            patches.emplace_back(std::move(shape), uint32_t(left), uint32_t(top));
        }
        size_t copies = 0;
        for (size_t a = 0; a < patches.size(); ++a) {
            const auto& [shape, x, y] = patches[a];
            copies += std::ranges::any_of(std::span(patches).first(a), [&](const auto& other) {
                const auto& [otherShape, ox, oy] = other;
                return otherShape == shape && std::max(x, ox) - std::min(x, ox) < 32 && std::max(y, oy) - std::min(y, oy) < 32;
            });
        }
        require(patches.size() >= 10, "quilt lost the larger dirt patches");
        require(copies * 5 <= patches.size(), "quilt stamped identical dirt patches next to each other");
    }

    void repeatedDecoratedDirt()
    {
        constexpr uint32_t sampleSide = 96, side = 256;
        constexpr uint64_t seed = 1730;
        constexpr uint16_t skull = 300, bone = 301, groupedSkull = 302, border = 303;
        Exemplar sample {
            sampleSide,
            sampleSide,
            {{"sand", 100, true, uint8_t(StyleKind::Grass)},
             {"water", 101, true, uint8_t(StyleKind::Water)},
             {"dirt", 102, true, uint8_t(StyleKind::Dirt)}},
            {{1}, {2}, {3}, {3, {skull}}, {3, {bone}}, {3, {groupedSkull, border}, false, true}, {1, {border}, false, true}},
            std::vector<uint16_t>(sampleSide * sampleSide, 2),
            std::vector<uint32_t>(sampleSide * sampleSide)
        };
        for (uint32_t y = 10; y < sampleSide - 10; ++y) {
            for (uint32_t x = 10; x < sampleSide - 10; ++x) {
                sample.cells[y * sampleSide + x] = 1;
            }
        }
        for (uint32_t y = 15; y < sampleSide - 15; y += 10) {
            for (uint32_t x = 15; x < sampleSide - 15; x += 10) {
                const auto i = y * sampleSide + x;
                sample.cells[i] = 4;
                sample.cells[i - 1] = 7;
                sample.cells[i + sampleSide + 1] = 3;
                if (y == 45) {
                    sample.cells[i] = 6;
                    sample.cells[i + sampleSide + 1] = 5;
                    sample.groups[i] = sample.groups[i + sampleSide + 1] = i + 1;
                }
                // The two arms meet at diagonal links, with the skull in the left arm.
                for (const auto offset : {sampleSide, 2 * sampleSide + 2, sampleSide + 3, 3u}) {
                    sample.cells[i + offset] = 3;
                }
            }
        }
        const GenerationRegion region {1000, 1000, 7, side, side};
        require(buildExemplarGuide(sample, region, seed).zonesLand, "decorated dirt fixture did not enable zoning");
        const auto grid = synthesizeExample(sample, region, seed).value();
        const auto itemAt = [&](size_t i) {
            const auto label = grid.labels[i];
            return label ? sample.labels[label - 1].items.front() : 0;
        };
        std::vector<std::tuple<uint64_t, uint32_t, uint32_t>> motifs;
        size_t repeats = 0, footprints = 0;
        for (uint32_t y = 3; y + 4 < side; ++y) {
            for (uint32_t x = 3; x + 4 < side; ++x) {
                const auto i = y * side + x;
                if (itemAt(i) == groupedSkull) {
                    require(
                        itemAt(i + side + 1) == bone && grid.grounds[i] == 3 && grid.grounds[i + side + 1] == 3,
                        "decorated dirt pass split a sampled footprint"
                    );
                    ++footprints;
                }
                if (itemAt(i) != skull) {
                    continue;
                }
                uint64_t shape = 0;
                for (auto ny = y - 3; ny <= y + 3; ++ny) {
                    for (auto nx = x - 3; nx <= x + 3; ++nx) {
                        shape = (shape << 1) | (grid.grounds[ny * side + nx] == 3);
                    }
                }
                repeats += std::ranges::any_of(motifs, [&](const auto& other) {
                    const auto& [otherShape, ox, oy] = other;
                    return shape == otherShape && std::max(x, ox) - std::min(x, ox) < 48 && y - oy < 48;
                });
                motifs.emplace_back(shape, x, y);
            }
        }
        require(footprints >= 10, "quilt lost its decorated footprints");
        require(motifs.size() >= 30, "quilt lost its decorated dirt patches");
        require(repeats * 2 < motifs.size(), "quilt stamped identical decorated dirt patches next to each other");

        // The same blocking decoration occurs with and without a soil border.
        // On uninterrupted sand only the decoration should survive.
        constexpr uint16_t stone = 304;
        sample.labels.push_back({1, {stone}, true});
        sample.labels.push_back({1, {border, stone}, true, true});
        for (uint32_t y = 20; y < sampleSide - 10; y += 10) {
            sample.cells[y * sampleSide + 20] = 8;
            sample.cells[y * sampleSide + 40] = 9;
        }
        const auto decorated = synthesizeExample(sample, region, seed).value();
        size_t stones = 0;
        for (size_t i = side; i + side < decorated.labels.size(); ++i) {
            if (i % side == 0 || i % side + 1 == side || (decorated.labels[i] != 8 && decorated.labels[i] != 9)) {
                continue;
            }
            bool besideDirt = false;
            for (const auto row : {i - side, i, i + side}) {
                besideDirt |= decorated.grounds[row - 1] == 3 || decorated.grounds[row] == 3 || decorated.grounds[row + 1] == 3;
            }
            if (!besideDirt) {
                require(decorated.labels[i] == 8, "stranded soil border survived under a blocking decoration");
                ++stones;
            }
        }
        require(stones > 0, "soil cleanup removed all blocking decorations");
    }

    void decoratedTipsAvoidRock()
    {
        constexpr uint32_t sampleSide = 96, side = 256;
        constexpr uint16_t sand = 1, dirt = 3, rock = 4, shell = 5, edge = 6;
        constexpr size_t sampledPatch = 10;
        Exemplar sample {
            sampleSide,
            sampleSide,
            {{"sand", 100, true, uint8_t(StyleKind::Grass)},
             {"water", 101, true, uint8_t(StyleKind::Water)},
             {"dirt", 102, true, uint8_t(StyleKind::Dirt)},
             {"rock", 103, true, uint8_t(StyleKind::Rock)}},
            {{sand}, {2}, {dirt}, {rock}, {sand, {300}}, {sand, {301}, false, true}},
            std::vector<uint16_t>(sampleSide * sampleSide, 2)
        };
        for (uint32_t y = 10; y < sampleSide - 10; ++y) {
            for (uint32_t x = 10; x < sampleSide - 10; ++x) {
                sample.cells[y * sampleSide + x] = sand;
            }
        }
        // A square patch with a one-wide tip beside a shell and a border piece on its
        // east side. The rock blob sits two columns past the tip, so no dirt cell in
        // the sample touches it.
        for (uint32_t y = 16; y + 16 < sampleSide; y += 12) {
            for (uint32_t x = 14; x + 16 < sampleSide; x += 12) {
                for (const auto dy : {0u, 1u, 2u}) {
                    for (const auto dx : {0u, 1u, 2u}) {
                        sample.cells[(y + dy) * sampleSide + x + dx] = dirt;
                    }
                }
                sample.cells[(y - 1) * sampleSide + x + 1] = dirt;
                sample.cells[(y - 1) * sampleSide + x] = shell;
                sample.cells[(y + 1) * sampleSide + x + 3] = edge;
                for (const auto [dx, dy] : {std::pair {3u, 2u}, std::pair {4u, 2u}, std::pair {3u, 3u}, std::pair {4u, 3u}}) {
                    sample.cells[(y - dy) * sampleSide + x + dx] = rock;
                }
            }
        }
        const GenerationRegion region {1000, 1000, 7, side, side};
        constexpr uint64_t seed = 2026;
        require(buildExemplarGuide(sample, region, seed).zonesLand, "rock tip fixture did not enable zoning");
        const auto grid = synthesizeExample(sample, region, seed).value();
        size_t touching = 0, patches = 0, oversized = 0, cells = 0;
        std::vector<uint8_t> visited(grid.grounds.size());
        for (uint32_t y = 1; y + 1 < side; ++y) {
            for (uint32_t x = 1; x + 1 < side; ++x) {
                const auto i = size_t(y) * side + x;
                if (grid.grounds[i] != dirt) {
                    continue;
                }
                bool besideRock = false;
                for (const auto row : {i - side, i, i + side}) {
                    besideRock |= grid.grounds[row - 1] == rock || grid.grounds[row] == rock || grid.grounds[row + 1] == rock;
                }
                touching += besideRock;
                if (visited[i]) {
                    continue;
                }
                std::vector<size_t> part {i};
                visited[i] = 1;
                for (size_t k = 0; k < part.size(); ++k) {
                    for (const auto next : {part[k] - 1, part[k] + 1, part[k] - side, part[k] + side}) {
                        if (next < grid.grounds.size() && grid.grounds[next] == dirt && !visited[next]) {
                            visited[next] = 1;
                            part.push_back(next);
                        }
                    }
                }
                ++patches;
                oversized += part.size() > sampledPatch;
                cells += part.size();
            }
        }
        require(patches >= 50, "quilt lost the tipped dirt patches");
        // Quilt seams can leave a rare contact. Widening each decorated tip into a
        // square would push dirt against the rock and grow most patches.
        require(touching * 100 <= cells, "dirt widened against rock the sample keeps apart");
        require(oversized * 10 <= patches, "decorated dirt tips grew their patches");
    }

    void nestedClumps()
    {
        constexpr int size = 128;
        Exemplar sample {
            size,
            size,
            {{"sand", 100, true, uint8_t(StyleKind::Shore)},
             {"water", 101, true, uint8_t(StyleKind::Water)},
             {"grass", 102, true, uint8_t(StyleKind::Grass)},
             {"dirt", 103, true, uint8_t(StyleKind::Dirt)}},
            {{1}, {2}, {3}, {4}},
            std::vector<uint16_t>(size * size, 2)
        };
        auto separated = sample;
        const auto inside = [](int x, int y, int cx, int cy, int r) { return (x - cx) * (x - cx) + (y - cy) * (y - cy) < r * r; };
        for (int y = 0; y < size; ++y) {
            for (int x = 0; x < size; ++x) {
                if (!inside(x, y, 64, 64, 48)) {
                    continue;
                }
                const auto i = size_t(y) * size + x;
                const auto grass = inside(x, y, 64, 31, 8) || inside(x, y, 34, 58, 11) || inside(x, y, 87, 71, 10)
                    || inside(x, y, 58, 83, 9) || inside(x, y, 63, 61, 6);
                sample.cells[i] = grass ? 3 : 1;
                separated.cells[i] = sample.cells[i];
                for (const int dy : {-2, 0, 2}) {
                    if (y == 31 + dy && x >= 61 && x <= 67) {
                        sample.cells[i] = 4;
                    }
                    if (y == 97 + dy && x >= 61 && x <= 67) {
                        separated.cells[i] = 4;
                    }
                }
            }
        }
        constexpr uint64_t seed = 1729;
        const auto adjacent = [](size_t i, uint32_t side) {
            return std::array {
                i % side ? i - 1 : i, i % side + 1 < side ? i + 1 : i, i >= side ? i - side : i,
                i + side < size_t(side) * side ? i + side : i
            };
        };
        const auto grassContact = [&](const ExemplarGuide& guide, uint32_t side) {
            size_t dirt = 0, besideGrass = 0;
            for (size_t i = 0; i < guide.classes.size(); ++i) {
                if (guide.classes[i] == GuideClass::Dirt) {
                    ++dirt;
                    besideGrass += std::ranges::any_of(adjacent(i, side), [&](size_t n) { return guide.classes[n] == GuideClass::Grass; });
                }
            }
            require(dirt > 0, "zoning lost the dirt class");
            return 100 * besideGrass / dirt;
        };
        const auto grassShares = [&](const ExemplarGuide& guide, uint32_t side) {
            std::vector<uint8_t> seen(guide.classes.size());
            std::vector<size_t> queue;
            size_t total = 0, largest = 0;
            uint64_t squares = 0;
            for (size_t i = 0; i < guide.classes.size(); ++i) {
                if (seen[i] || guide.classes[i] != GuideClass::Grass) {
                    continue;
                }
                seen[i] = 1;
                queue.assign(1, i);
                for (size_t head = 0; head < queue.size(); ++head) {
                    for (const auto next : adjacent(queue[head], side)) {
                        if (!seen[next] && guide.classes[next] == GuideClass::Grass) {
                            seen[next] = 1;
                            queue.push_back(next);
                        }
                    }
                }
                total += queue.size();
                largest = std::max(largest, queue.size());
                squares += uint64_t(queue.size()) * queue.size();
            }
            require(total > 0, "zoning lost the grass class");
            const auto land = guide.classes.size() - size_t(std::ranges::count(guide.classes, GuideClass::Water));
            return std::pair {100 * largest / total, 10000 * squares / (uint64_t(total) * land)};
        };
        size_t smallerShare = 0;
        for (const uint32_t side : {128u, 512u}) {
            const GenerationRegion region {1000, 1000, 7, side, side};
            const auto nested = buildExemplarGuide(sample, region, seed);
            require(nested.zonesLand, "sample did not enable clump zoning");
            const auto [largest, typical] = grassShares(nested, side);
            require(largest >= 20 && largest <= 65, "sample clumps split too far or merged into a single grass zone");
            require(typical >= 150 && typical <= 650, "cell-weighted grass clump share drifted");
            if (smallerShare) {
                require(std::max(largest, smallerShare) - std::min(largest, smallerShare) <= 25, "grass share drifted with canvas size");
            }
            smallerShare = largest;
            const auto nestedContact = grassContact(nested, side);
            const auto separatedContact = grassContact(buildExemplarGuide(separated, region, seed), side);
            require(nestedContact >= 60 && nestedContact >= separatedContact + 30, "dirt and grass contact did not respond to the sample");
        }
    }

    void synthesis(const Exemplar& sample)
    {
        const GenerationRegion region {104, 312, 7, 512, 512};
        const auto start = std::chrono::steady_clock::now();
        const auto grid = synthesizeExample(sample, region, 1729).value();
        const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
        std::cout << "512 x 512 synthesis: " << ms << " ms\n";
        require(grid == synthesizeExample(sample, region, 1729).value(), "seed is not deterministic");
        require(grid != synthesizeExample(sample, region, 1730).value(), "seed has no effect");
        auto shifted = region;
        shifted.x += 8;
        require(grid != synthesizeExample(sample, shifted, 1729).value(), "absolute origin has no effect");
        std::vector<uint8_t> mask(grid.grounds.size(), 1), protectedCells(mask.size());
        mask[0] = 0;
        protectedCells[1] = 1;
        const auto masked = synthesizeExample(sample, region, 1729, mask, protectedCells).value();
        require(!masked.grounds[0] && !masked.labels[0] && !masked.grounds[1] && !masked.labels[1], "mask or protection ignored");
        std::stop_source cancelled;
        cancelled.request_stop();
        require(synthesizeExample(sample, region, 1729, {}, {}, cancelled.get_token()).error() == ExampleError::Cancelled, "stop ignored");
        const auto copy = assessExampleCopy(sample, region, grid.grounds).value();
        require(copy.state == CopyState::Clear, "I53 did not clear synthesized output");

        std::vector<uint16_t> source;
        std::array<size_t, 4> sourceCounts {}, targetCounts {};
        std::array<size_t, 7> sourceLabels {}, targetLabels {};
        for (const auto label : sample.cells) {
            const auto ground = sample.labels[label - 1].ground;
            source.push_back(ground);
            ++sourceCounts[ground];
            ++sourceLabels[label];
        }
        for (size_t cell = 0; cell < grid.labels.size(); ++cell) {
            const auto label = grid.labels[cell], ground = grid.grounds[cell];
            require(sample.labels[label - 1].ground == ground, "stack selected for wrong ground");
            ++targetCounts[ground];
            ++targetLabels[label];
        }
        for (size_t i = 1; i < sourceLabels.size(); ++i) {
            const auto ground = sample.labels[i - 1].ground;
            const auto expected = double(sourceLabels[i]) * targetCounts[ground] / sourceCounts[ground];
            require(
                targetLabels[i] && std::abs(double(targetLabels[i]) - expected) < targetCounts[ground] * 0.02, "stack frequencies drifted"
            );
        }
        for (size_t i = 1; i < sourceCounts.size(); ++i) {
            const auto expected = double(sourceCounts[i]) * grid.grounds.size() / source.size();
            require(std::abs(double(targetCounts[i]) - expected) < grid.grounds.size() * 0.08, "ground frequencies drifted");
        }
    }

    void geometry()
    {
        Exemplar sample {
            18,
            18,
            {{"grass", 100, true, 0}, {"water", 101, true, 4, false, true}, {"item planks", 102, false, 255, true}},
            {{1}, {2}, {3}, {1, {300}}, {1, {301}}, {1, {302}}, {1, {303}}, {1, {304}, false, true}},
            std::vector<uint16_t>(18 * 18, 1),
            std::vector<uint32_t>(18 * 18)
        };
        const auto place = [&](unsigned x, unsigned y, uint16_t label, uint32_t group = 0) {
            auto i = y * sample.width + x;
            sample.cells[i] = label;
            sample.groups[i] = group;
        };
        place(0, 0, 0);
        for (unsigned y = 2; y < 16; ++y) {
            for (unsigned x = 6; x <= 8; ++x) {
                place(x, y, 2);
            }
        }
        for (unsigned x = 6; x <= 8; ++x) {
            place(x, 6, 3, 6 * 18 + 7);
        }
        place(6, 12, 3, 12 * 18 + 7); // sample's dangling walkway
        place(3, 4, 4, 4 * 18 + 4);
        place(4, 4, 5, 4 * 18 + 4);
        place(3, 5, 6, 4 * 18 + 4);
        place(4, 5, 7, 4 * 18 + 4);
        place(5, 9, 8);
        format(sample);

        using Pair = std::pair<uint16_t, uint16_t>;
        std::array<std::set<Pair>, 2> pairs;
        for (size_t i = 0; i < sample.cells.size(); ++i) {
            if (!sample.cells[i]) {
                continue;
            }
            const auto here = sample.labels[sample.cells[i] - 1].ground;
            if (i % 18 != 17 && sample.cells[i + 1]) {
                pairs[0].emplace(here, sample.labels[sample.cells[i + 1] - 1].ground);
            }
            if (i + 18 < sample.cells.size() && sample.cells[i + 18]) {
                pairs[1].emplace(here, sample.labels[sample.cells[i + 18] - 1].ground);
            }
        }
        const GenerationRegion region {11, 19, 7, 87, 67};
        for (const auto seed : {17, 100, 1729}) {
            const auto grid = synthesizeExample(sample, region, seed).value();
            const int width = region.width;
            size_t objects = 0, bridges = 0, borders = 0;
            constexpr std::array objectOffsets {0, 1, 87, 88};
            for (int i = 0; i < int(grid.grounds.size()); ++i) {
                const auto ground = grid.grounds[i], label = grid.labels[i];
                require(ground != 0, "writable cell has no ground");
                if (i % width + 1 < width) {
                    require(pairs[0].contains({ground, grid.grounds[i + 1]}), "unseen horizontal pair");
                }
                if (i + width < int(grid.grounds.size())) {
                    require(pairs[1].contains({ground, grid.grounds[i + width]}), "unseen vertical pair");
                }
                if (label >= 4 && label <= 7) {
                    ++objects;
                    const int origin = i - objectOffsets[label - 4];
                    for (int part = 0; part < int(objectOffsets.size()); ++part) {
                        const int cell = origin + objectOffsets[part];
                        require(cell >= 0 && cell < int(grid.labels.size()) && grid.labels[cell] == 4 + part, "partial footprint");
                    }
                }
                if (label == 8 && i % width + 1 < width) {
                    ++borders;
                    require(grid.grounds[i + 1] == 2, "sampled border lost its water-side neighbour");
                }
                if (ground == 3 && i % width && grid.grounds[i - 1] != 3) {
                    ++bridges;
                    require(
                        i % width + 3 < width && grid.grounds[i - 1] == 1 && grid.grounds[i + 1] == 3 && grid.grounds[i + 2] == 3
                            && grid.grounds[i + 3] == 1,
                        "walkway has no land-to-land route"
                    );
                }
            }
            require(objects && bridges && borders, "geometry test emitted no objects, walkways or borders");
            // The one valid sampled bridge can be reused at its source density, rounded up.
            const auto occupied = std::ranges::count_if(sample.cells, [](uint16_t cell) { return cell != 0; });
            const auto bridgeLimit = (grid.grounds.size() + occupied - 1) / occupied;
            require(bridges <= bridgeLimit, "repeated walkway dominated the quilt");
        }
    }

    void legacyStructures()
    {
        constexpr uint32_t side = 48;
        Exemplar sample {
            side,
            side,
            {{"grass", 100, true, 0}, {"wood floor", 101, true, 255}, {"stone floor", 102, true, 255}},
            {{1}, {2}, {3, {200}}},
            std::vector<uint16_t>(side * side, 1)
        };
        for (uint32_t y = 4; y < side - 4; y += 8) {
            for (uint32_t x = 4; x < side - 4; x += 8) {
                sample.cells[y * side + x] = 2;
                sample.cells[y * side + x + 1] = 2;
                sample.cells[(y + 1) * side + x] = 2;
                sample.cells[(y + 1) * side + x + 1] = 3;
            }
        }
        const GenerationRegion region {31, 53, 7, 73, 67};
        std::vector<uint8_t> protection(region.width * region.height);
        for (uint32_t y = 0; y < region.height; ++y) {
            protection[y * region.width + 21] = 1;
        }
        for (const uint64_t seed : {1729, 1730, 2026}) {
            const auto grid = synthesizeExample(sample, region, seed, {}, protection).value();
            size_t wood = 0, stone = 0;
            for (size_t i = 0; i < grid.grounds.size(); ++i) {
                const auto ground = grid.grounds[i];
                require(!protection[i] || !ground, "a structure crossed the protection mask");
                if (ground <= 1) {
                    continue;
                }
                require(grid.atomic[i], "an ungrouped floor leaked into the quilt");
                wood += ground == 2;
                if (ground == 3) {
                    ++stone;
                    require(i >= region.width && i % region.width && grid.labels[i] == 3, "structure corner was clipped or relabelled");
                    for (const auto offset : {1u, region.width, region.width + 1}) {
                        require(grid.grounds[i - offset] == 2 && grid.atomic[i - offset], "a connected floor was cut");
                    }
                }
            }
            require(stone && wood == 3 * stone, "expected complete legacy floor structures");
        }
    }

    void legacyWalkwayFootprints()
    {
        constexpr unsigned side = 18;
        Exemplar sample {
            side,
            side,
            {{"grass", 100, true, 0}, {"water", 101, true, 4, false, true}, {"item planks", 102, false, 255, true}},
            {{1}, {2}, {3}, {3, {300}}},
            std::vector<uint16_t>(side * side, 1)
        };
        for (unsigned y = 2; y < 16; ++y) {
            for (unsigned x = 6; x <= 8; ++x) {
                sample.cells[y * side + x] = 2;
            }
        }
        constexpr unsigned root = 6 * side + 6;
        for (const auto offset : {0u, 1u, 2u, side, side + 1}) {
            sample.cells[root + offset] = offset == 0 ? 4 : 3;
        }
        const GenerationRegion region {11, 19, 7, 87, 67};
        const auto grid = synthesizeExample(sample, region, 1729).value();
        const auto width = region.width;
        size_t decks = 0;
        size_t planks = 0;
        for (size_t i = 0; i < grid.grounds.size(); ++i) {
            planks += grid.grounds[i] == 3;
            if (grid.labels[i] != 4) {
                continue;
            }
            ++decks;
            require(i % width > 0 && i % width + 3 < width && i + width + 2 < grid.grounds.size(), "deck crossed the map edge");
            for (const auto offset : {0u, 1u, 2u, width, width + 1}) {
                require(grid.grounds[i + offset] == 3 && grid.atomic[i + offset], "a legacy deck was cut by the quilt");
            }
            require(grid.grounds[i - 1] == 1 && grid.grounds[i + 3] == 1, "deck lost its landings");
            require(grid.grounds[i + width + 2] == 2, "fill squared off the deck");
        }
        require(decks && planks == 5 * decks, "expected whole sampled decks in a legacy profile");
    }

    void walkwayTrimRequiresDeck()
    {
        constexpr unsigned side = 18;
        constexpr uint16_t trim = 300, mudBorder = 301;
        Exemplar sample {
            side,
            side,
            {{"mud", 100, true, 1}, {"water", 101, true, 4, false, true}, {"item planks", 102, false, 255, true}},
            {{1}, {2}, {3}, {1, {trim}, false, true}, {1, {trim, mudBorder}, false, true}, {1, {mudBorder}, false, true}},
            std::vector<uint16_t>(side * side, 1)
        };
        for (unsigned y = 2; y < 16; ++y) {
            for (unsigned x = 6; x <= 8; ++x) {
                sample.cells[y * side + x] = y == 6 ? 3 : 2;
            }
            sample.cells[y * side + 5] = y == 6 ? 4 : (y == 5 || y == 7 ? 6 : 5);
        }
        ExemplarBorderShapes shapes;
        shapes.fill(ExemplarBorderShape::Item);
        shapes[trim] = ExemplarBorderShape::WalkwayTrim;
        shapes[mudBorder] = ExemplarBorderShape::East;
        const auto parts = extractWalkwayTrim(sample, shapes);
        const GenerationRegion region {11, 19, 7, 87, 67};
        const auto grid = synthesizeExample(sample, region, 1729, {}, {}, {}, false, &shapes, parts).value();
        size_t attached = 0, naturalBorders = 0;
        const auto checkTrim = [&](size_t i, const ExemplarStack& items) {
            naturalBorders += std::ranges::contains(items, mudBorder);
            if (std::ranges::contains(items, trim)) {
                require(grid.grounds[i] == 1, "walkway trim replaced underlying mud");
                require(i % region.width + 3 < region.width, "walkway trim ran off the row");
                for (const auto offset : {1u, 2u, 3u}) {
                    require(grid.grounds[i + offset] == 3 && grid.atomic[i + offset], "loose walkway trim has no sampled deck");
                }
                ++attached;
            }
        };
        for (size_t i = 0; i < grid.labels.size(); ++i) {
            require(grid.grounds[i] != 0, "walkway trim left an empty tile");
            if (const auto label = grid.labels[i]) {
                checkTrim(i, sample.labels[label - 1].items);
            }
        }
        for (const auto& [cell, items] : grid.borderAdditions) {
            checkTrim(cell, items);
        }
        require(attached && naturalBorders, "expected sampled walkway trim and ordinary mud borders");
    }

    void recoverUnlearnedBuildings()
    {
        constexpr uint32_t side = 64, houseWidth = 6, houseHeight = 5, house = 18 * side + 16, oversizedWidth = 40;
        constexpr size_t minimumCopies = 4;
        Exemplar sample {
            side,
            side,
            {{"grass", 100, true, 0},
             {"small floor", 101, true, 255},
             {"large floor", 102, true, 255},
             {"oversized floor", 103, true, 255}},
            {{1}, {2}, {3}, {4}, {3, {200}}, {1, {201}, true}, {4, {202}}, {2, {203}}},
            std::vector<uint16_t>(side * side, 1),
            std::vector<uint32_t>(side * side)
        };
        for (const auto i : {4 * side + 4, 4 * side + 5, 5 * side + 4, 5 * side + 5}) {
            sample.cells[i] = 2;
            sample.groups[i] = 4 * side + 5;
        }
        sample.cells[4 * side + 4] = 8;
        for (uint32_t y = 0; y < houseHeight; ++y) {
            for (uint32_t x = 0; x < houseWidth; ++x) {
                sample.cells[house + y * side + x] = 3;
            }
        }
        sample.cells[house] = 5;
        for (uint32_t x = 0; x < houseWidth; ++x) {
            sample.cells[house - side + x] = 6;
        }
        // A learned fragment of the wall touches the ungrouped floor and wall cells.
        sample.groups[house - side] = sample.groups[house - side + 1] = house - side + 1;
        for (uint32_t x = 4; x < 4 + oversizedWidth; ++x) {
            sample.cells[45 * side + x] = 4;
        }
        sample.cells[45 * side + 4] = 7;

        const GenerationRegion region {31, 53, 7, 192, 160};
        std::vector<uint8_t> protection(region.width * region.height);
        for (uint32_t y = 0; y < region.height; ++y) {
            protection[y * region.width + 62] = 1;
        }
        for (const uint64_t seed : {1729, 1730, 2026}) {
            const auto grid = synthesizeExample(sample, region, seed, {}, protection).value();
            size_t small = 0, smallFloors = 0, floors = 0, houses = 0, walls = 0, oversized = 0, oversizedFloors = 0;
            for (size_t i = 0; i < grid.grounds.size(); ++i) {
                require(!protection[i] || !grid.grounds[i], "a building crossed protected land");
                smallFloors += grid.grounds[i] == 2;
                floors += grid.grounds[i] == 3;
                oversizedFloors += grid.grounds[i] == 4;
                walls += grid.labels[i] == 6;
                if (grid.grounds[i] > 1 || grid.labels[i] == 6) {
                    require(grid.atomic[i], "a floor or wall was quilted independently");
                }
                if (grid.labels[i] == 8) {
                    ++small;
                    require(
                        i % region.width + 1 < region.width && i / region.width + 1 < region.height, "a learned house crossed the edge"
                    );
                    for (const auto offset : {1u, region.width, region.width + 1}) {
                        require(grid.labels[i + offset] == 2, "a learned house lost part of its floor");
                    }
                }
                if (grid.labels[i] == 7) {
                    ++oversized;
                    require(i % region.width + oversizedWidth <= region.width, "an oversized building crossed the region edge");
                    for (uint32_t x = 1; x < oversizedWidth; ++x) {
                        require(grid.labels[i + x] == 4, "an oversized building lost part of its floor");
                    }
                }
                if (grid.labels[i] != 5) {
                    continue;
                }
                ++houses;
                require(
                    i >= region.width && i % region.width + houseWidth <= region.width && i / region.width + houseHeight <= region.height,
                    "a building crossed the region edge"
                );
                for (uint32_t x = 0; x < houseWidth; ++x) {
                    require(grid.labels[i - region.width + x] == 6, "a building lost part of its wall");
                    for (uint32_t y = 0; y < houseHeight; ++y) {
                        require(grid.grounds[i + y * region.width + x] == 3, "a building lost part of its floor");
                    }
                }
            }
            require(small >= minimumCopies && smallFloors == small * 4, "expected complete copies of the learned building");
            require(
                houses >= minimumCopies && floors == houses * houseWidth * houseHeight && walls == houses * houseWidth,
                "expected complete copies of the recovered building"
            );
            require(
                oversized >= minimumCopies && oversizedFloors == oversized * oversizedWidth,
                "expected complete copies of a building wider than the quilt window"
            );
        }
    }

    Exemplar buildingYards()
    {
        // Every sampled house stands on a dirt yard inside grass. The terrain restored under
        // a quilted house that is not stamped again must continue the yard, not paste grass.
        constexpr int sampleSide = 96, floorWidth = 6, floorHeight = 5, yard = 2;
        Exemplar sample {
            sampleSide,
            sampleSide,
            {{"sand", 100, true, uint8_t(StyleKind::Shore)},
             {"water", 101, true, uint8_t(StyleKind::Water)},
             {"grass", 102, true, uint8_t(StyleKind::Grass)},
             {"dirt", 103, true, uint8_t(StyleKind::Dirt)},
             {"floor", 104, true, 255}},
            {{1}, {2}, {3}, {4}, {5}, {4, {200}, true}},
            std::vector<uint16_t>(sampleSide * sampleSide, 2),
            std::vector<uint32_t>(sampleSide * sampleSide)
        };
        for (int y = 0; y < sampleSide; ++y) {
            for (int x = 0; x < sampleSide; ++x) {
                const auto distance = (x - 48) * (x - 48) + (y - 48) * (y - 48);
                if (distance <= 40 * 40) {
                    sample.cells[y * sampleSide + x] = distance > 32 * 32 ? 1 : 3;
                }
            }
        }
        for (const auto [left, top] : {std::pair {26, 30}, std::pair {44, 26}, std::pair {30, 50}, std::pair {52, 48}}) {
            for (int y = top - 1 - yard; y < top + floorHeight + yard; ++y) {
                for (int x = left - yard; x < left + floorWidth + yard; ++x) {
                    const bool floor = x >= left && x < left + floorWidth && y >= top && y < top + floorHeight;
                    const bool wall = y == top - 1 && x >= left && x < left + floorWidth;
                    sample.cells[y * sampleSide + x] = floor ? 5 : wall ? 6 : 4;
                }
            }
        }
        return sample;
    }

    void restoredTerrainUnderBuildings()
    {
        const auto sample = buildingYards();
        constexpr uint32_t side = 192;
        const GenerationRegion region {1000, 1000, 7, side, side};
        size_t enclosed = 0, floors = 0;
        for (const uint64_t seed : {1729, 1730, 2026}) {
            require(buildExemplarGuide(sample, region, seed).zonesLand, "yard fixture did not enable zoning");
            const auto grid = synthesizeExample(sample, region, seed).value();
            floors += std::ranges::count(grid.grounds, 5);
            std::vector<uint8_t> seen(grid.grounds.size());
            for (size_t start = 0; start < grid.grounds.size(); ++start) {
                if (seen[start] || grid.grounds[start] != 3) {
                    continue;
                }
                // A grass component that meets only dirt and buildings is a pasted block.
                std::vector<size_t> part {start};
                seen[start] = 1;
                bool open = false;
                for (size_t head = 0; head < part.size(); ++head) {
                    const auto i = part[head];
                    const auto x = i % side, y = i / side;
                    for (const auto [dx, dy] : {std::pair {1, 0}, std::pair {-1, 0}, std::pair {0, 1}, std::pair {0, -1}}) {
                        if ((dx < 0 && !x) || (dx > 0 && x + 1 == side) || (dy < 0 && !y) || (dy > 0 && y + 1 == side)) {
                            open = true;
                            continue;
                        }
                        const auto j = size_t(int(i) + dy * int(side) + dx);
                        if (grid.grounds[j] == 3 && !seen[j]) {
                            seen[j] = 1;
                            part.push_back(j);
                        }
                        open |= grid.grounds[j] != 3 && grid.grounds[j] != 4 && !grid.atomic[j];
                    }
                }
                enclosed += open ? 0 : part.size();
            }
        }
        // Pasting the guide's class fill enclosed 448 grass cells here; regrowing the yard leaves 37.
        require(floors > 0, "yard fixture placed no buildings");
        require(enclosed < 120, "restored terrain pasted grass blocks into building yards");
    }

    void buildingShoreTransitions()
    {
        auto sample = buildingYards();
        // Give the first house a sand wall in grass. All three other houses
        // have dirt walls. No wall touches the opposite terrain in the sample.
        constexpr uint16_t sand = 1, grass = 3, dirt = 4, dirtWall = 6, sandEdge = 7, sandWall = 8;
        sample.labels.push_back({sand, {300}, false, true});
        sample.labels.push_back({sand, {201}, true});
        for (size_t i = 0; i + 1 < sample.cells.size(); ++i) {
            if (sample.cells[i] == sand && sample.cells[i + 1] == grass) {
                sample.cells[i] = sandEdge;
            }
        }
        for (int y = 27; y < 37; ++y) {
            for (int x = 24; x < 34; ++x) {
                auto& cell = sample.cells[y * sample.width + x];
                if (cell == dirt) {
                    cell = grass;
                } else if (cell == dirtWall) {
                    cell = sandWall;
                }
            }
        }
        constexpr uint32_t side = 192;
        const GenerationRegion region {1000, 1000, 7, side, side};
        size_t tips = 0;
        size_t contacts = 0;
        for (const uint64_t seed : {1729, 1730, 2026}) {
            const auto grid = synthesizeExample(sample, region, seed).value();
            require(
                std::ranges::count(grid.labels, sandWall) == 24 && std::ranges::count(grid.labels, dirtWall) == 72,
                "shore repair lost stamped walls"
            );
            for (size_t i = side; i + side < grid.grounds.size(); ++i) {
                if (grid.grounds[i] == sand && !grid.atomic[i] && i / side >= 3 && i / side + 3 < side && i % side >= 3
                    && i % side + 3 < side) {
                    bool building = false, wet = false;
                    for (int dy = -3; dy <= 3; ++dy) {
                        for (int dx = -3; dx <= 3; ++dx) {
                            const auto j = size_t(int(i) + dy * int(side) + dx);
                            building |= grid.atomic[j] != 0;
                            wet |= grid.grounds[j] == 2;
                        }
                    }
                    const auto neighbours = int(grid.grounds[i - 1] == sand) + int(grid.grounds[i + 1] == sand)
                        + int(grid.grounds[i - side] == sand) + int(grid.grounds[i + side] == sand);
                    tips += building && !wet && neighbours <= 2;
                }
                if (grid.grounds[i] == dirt) {
                    for (const auto j : {i - 1, i + 1, i - side, i + side}) {
                        contacts += grid.grounds[j] == sand;
                    }
                }
            }
        }
        // Stamping and backfill left 29 contacts. Some dirt cannot be trimmed
        // without narrowing a path, but most edges can take the grass transition.
        // Before trimming, 26 inland sand tips remained beside the stamped houses.
        require(tips <= 12, "bare inland sand tips survived beside building footprints");
        require(contacts <= 14, "building yards left unlearned dirt-sand edges");
    }

    void seamStacks()
    {
        Exemplar sample {
            32,
            32,
            {{"plain", 100, true, 0}, {"item rock", 101, false, 2}},
            {{1}, {2}, {2, {300, 301}, false, true}},
            std::vector<uint16_t>(32 * 32, 1)
        };
        for (const auto [cx, cy] : {std::pair {5, 6}, std::pair {16, 20}, std::pair {28, 12}}) {
            for (int dy = -3; dy <= 3; ++dy) {
                for (int dx = std::abs(dy) - 3; dx <= 3 - std::abs(dy); ++dx) {
                    sample.cells[(cy + dy) * sample.width + cx + dx] = std::abs(dx) + std::abs(dy) == 3 ? 3 : 2;
                }
            }
        }

        const GenerationRegion region {11, 19, 7, 87, 67};
        for (const auto seed : {17, 100, 1729}) {
            const auto grid = synthesizeExample(sample, region, seed).value();
            size_t transitions = 0;
            for (unsigned y = 1; y + 1 < region.height; ++y) {
                for (unsigned x = 1; x + 1 < region.width; ++x) {
                    const auto i = y * region.width + x;
                    if (grid.grounds[i] != 2) {
                        continue;
                    }
                    const bool besidePlain = grid.grounds[i - 1] == 1 || grid.grounds[i + 1] == 1 || grid.grounds[i - region.width] == 1
                        || grid.grounds[i + region.width] == 1;
                    require(grid.labels[i] == (besidePlain ? 3 : 2), "terrain seam separated a ground from its learned stack");
                    transitions += besidePlain;
                }
            }
            require(transitions > 0, "no learned terrain transitions were placed");
        }
    }

    void rawGroundContext()
    {
        constexpr uint32_t side = 32;
        Exemplar sample {
            side,
            side,
            {{"plain", 100, true, 255}, {"item mountain", 102, false, 255}},
            {{1}, {2}, {2, {300}}},
            std::vector<uint16_t>(side * side, 1)
        };
        for (const auto [left, top] : {std::pair {2, 3}, {17, 5}, {10, 19}}) {
            for (int dy = 0; dy < 10; ++dy) {
                for (int dx = 0; dx < 10; ++dx) {
                    const bool rim = dx == 0 || dy == 0 || dx == 9 || dy == 9;
                    sample.cells[(top + dy) * side + left + dx] = rim ? 3 : 2;
                }
            }
        }

        const GenerationRegion region {1000, 1000, 7, 96, 96};
        const auto grid = synthesizeExample(sample, region, 2026).value();
        require(std::ranges::count(grid.labels, 2) > 0, "no bare mountain ground was placed");
        for (uint32_t y = 1; y + 1 < region.height; ++y) {
            for (uint32_t x = 1; x + 1 < region.width; ++x) {
                const auto i = y * region.width + x;
                if (grid.labels[i] == 2) {
                    require(
                        grid.grounds[i - 1] != 1 && grid.grounds[i + 1] != 1 && grid.grounds[i - region.width] != 1
                            && grid.grounds[i + region.width] != 1,
                        "bare mountain meets the provisional plain beyond its covered rim"
                    );
                }
            }
        }
    }

    // A massif larger than the quilting window, as learning now records it: loose mountain cells
    // and a rim of manual border stacks, with no footprint group tying them together.
    void massifs()
    {
        constexpr uint32_t side = 96, lo = 28, hi = 68;
        Exemplar sample {
            side,
            side,
            {{"grass", 100, true, uint8_t(StyleKind::Grass)}, {"mountain", 101, true, uint8_t(StyleKind::Rock), false, true}},
            {{1}, {2}, {1, {300}, false, true}},
            std::vector<uint16_t>(side * side, 1)
        };
        for (uint32_t y = lo - 1; y <= hi; ++y) {
            for (uint32_t x = lo - 1; x <= hi; ++x) {
                const bool inside = x >= lo && x < hi && y >= lo && y < hi;
                sample.cells[y * side + x] = inside ? 2 : 3;
            }
        }
        const GenerationRegion region {1000, 1000, 7, 128, 128};
        const auto sourceShare = double(std::ranges::count(sample.cells, 2)) / sample.cells.size();
        for (const auto seed : {17, 1729, 2026}) {
            const auto grid = synthesizeExample(sample, region, seed).value();
            const auto placed = double(std::ranges::count(grid.grounds, 2)) / grid.grounds.size();
            require(placed > sourceShare / 2, "a massif larger than the quilting window was not placed");
            const int width = int(region.width), height = int(region.height);
            for (int y = 0; y < height; ++y) {
                for (int x = 0; x < width; ++x) {
                    if (grid.labels[y * width + x] != 3) {
                        continue;
                    }
                    bool besideMountain = false;
                    for (int dy = -1; dy <= 1; ++dy) {
                        for (int dx = -1; dx <= 1; ++dx) {
                            const int nx = x + dx, ny = y + dy;
                            besideMountain |= nx >= 0 && ny >= 0 && nx < width && ny < height && grid.grounds[ny * width + nx] == 2;
                        }
                    }
                    require(
                        besideMountain || x == 0 || y == 0 || x + 1 == width || y + 1 == height, "mountain rim stack left its mountain"
                    );
                }
            }
        }
    }

    // A rim rock the sample stands only where a mountain meets a small plateau, as sand_jungle does.
    // Where the plateau does not survive the quilt, the rock must not stay inside solid mountain.
    void strandedRims()
    {
        constexpr uint32_t side = 96;
        Exemplar sample {
            side,
            side,
            {{"grass", 100, true, uint8_t(StyleKind::Grass)},
             {"mountain", 101, true, uint8_t(StyleKind::Rock), false, true},
             {"mountain top", 102, true, uint8_t(StyleKind::Rock)}},
            {{1}, {2}, {3}, {1, {300}, false, true}, {2, {301}, true, false}},
            std::vector<uint16_t>(side * side, 1)
        };
        for (uint32_t y = 20; y < 76; ++y) {
            for (uint32_t x = 20; x < 76; ++x) {
                const bool rim = x == 20 || y == 20 || x == 75 || y == 75;
                sample.cells[y * side + x] = rim ? 4 : 2;
            }
        }
        // Plateau pockets with the rim rock on the mountain cell east of each pocket row.
        for (const auto [px, py] : {std::pair {30, 30}, {50, 34}, {36, 56}, {60, 60}}) {
            for (uint32_t y = py; y < uint32_t(py) + 3; ++y) {
                for (uint32_t x = px; x < uint32_t(px) + 4; ++x) {
                    sample.cells[y * side + x] = 3;
                }
                sample.cells[y * side + px + 4] = 5;
            }
        }
        const GenerationRegion region {1000, 1000, 7, 160, 160};
        size_t stranded = 0, placed = 0;
        for (const auto seed : {17, 77, 1729, 1730, 2026}) {
            const auto grid = synthesizeExample(sample, region, seed).value();
            const auto width = region.width;
            for (uint32_t y = 1; y + 1 < region.height; ++y) {
                for (uint32_t x = 1; x + 1 < width; ++x) {
                    const auto i = size_t(y) * width + x;
                    if (grid.labels[i] != 5) {
                        continue;
                    }
                    ++placed;
                    bool enclosed = true;
                    for (int dy = -1; dy <= 1; ++dy) {
                        for (int dx = -1; dx <= 1; ++dx) {
                            enclosed = enclosed && grid.grounds[size_t(int(y) + dy) * width + x + dx] == 2;
                        }
                    }
                    stranded += enclosed;
                }
            }
        }
        require(placed > 0, "the rim rock was never placed");
        require(stranded == 0, "a rim rock was left inside solid mountain");
    }

    Exemplar rockPlateauSample()
    {
        constexpr int sampleSide = 128;
        Exemplar sample {
            sampleSide,
            sampleSide,
            {{"grass", 100, true, uint8_t(StyleKind::Grass)},
             {"mountain", 101, true, uint8_t(StyleKind::Rock), false, true},
             {"plateau", 102, true, uint8_t(StyleKind::Rock)},
             {"sand", 103, true, uint8_t(StyleKind::Shore)},
             {"water", 104, true, uint8_t(StyleKind::Water)}},
            {{1}, {2}, {3}, {4}, {5}, {2, {300}, true, true}, {2, {301}, true, false}},
            std::vector<uint16_t>(sampleSide * sampleSide, 5)
        };
        for (int y = 0; y < sampleSide; ++y) {
            for (int x = 0; x < sampleSide; ++x) {
                const int dx = x - 64, dy = y - 64;
                const auto i = size_t(y) * sampleSide + x;
                if (dx * dx + dy * dy < 53 * 53) {
                    sample.cells[i] = dx * dx + dy * dy < 37 * 37 ? 1 : 4;
                }
                const int rockY = y - 91;
                if (dx * dx + 4 * rockY * rockY < 34 * 34) {
                    sample.cells[i] = 2;
                }
            }
        }
        sample.groups.resize(sample.cells.size());
        for (int x = 56; x <= 83; ++x) {
            const int north = 88 + (x % 8) / 3;
            const int south = 95 + (x % 7) / 3;
            for (int y = north; y < south; ++y) {
                sample.cells[y * sampleSide + x] = 3;
            }
            const auto rim = uint32_t(south * sampleSide + x);
            sample.cells[rim] = 6;
            if (x % 7 == 0) {
                sample.cells[rim + sampleSide] = 7;
                sample.groups[rim] = sample.groups[rim + sampleSide] = rim + 1;
            }
        }
        return sample;
    }

    void enclosedRockPlateau()
    {
        auto sample = rockPlateauSample();
        const auto learned = size_t(std::ranges::count(sample.cells, 3));
        const auto sampleSide = sample.width;
        constexpr uint32_t side = 256;
        constexpr uint64_t seed = 1729;
        const GenerationRegion region {1000, 1000, 7, side, side};
        require(buildExemplarGuide(sample, region, seed).zonesLand, "plateau fixture did not enable zoning");
        const auto grid = synthesizeExample(sample, region, seed).value();
        const auto area = size_t(std::ranges::count(grid.grounds, 3));
        require(10 * area * sample.cells.size() >= 9 * learned * grid.grounds.size(), "zoned quilt lost the enclosed plateau");
        const auto neighbours = [](size_t i) {
            const auto x = i % side, y = i / side;
            return std::array {x ? i - 1 : i, x + 1 < side ? i + 1 : i, y ? i - side : i, y + 1 < side ? i + side : i};
        };
        std::vector<uint32_t> summits(grid.grounds.size());
        std::vector<size_t> component;
        uint32_t summitCount = 0;
        for (size_t i = 0; i < grid.grounds.size(); ++i) {
            if (grid.grounds[i] != 3 || summits[i]) {
                continue;
            }
            summits[i] = ++summitCount;
            component.assign(1, i);
            for (size_t head = 0; head < component.size(); ++head) {
                for (const auto next : neighbours(component[head])) {
                    if (grid.grounds[next] == 3 && !summits[next]) {
                        summits[next] = summitCount;
                        component.push_back(next);
                    }
                }
            }
            require(component.size() <= 2 * learned, "a plateau exceeded twice the sampled area");
        }
        require(summitCount > 1, "plateau budget was not spread over multiple summits");

        size_t outline = 0, longOutline = 0;
        for (const int normal : {1, int(side), -1, -int(side)}) {
            const int tangent = std::abs(normal) == 1 ? int(side) : 1;
            const auto boundary = [&](int i) { return grid.grounds[i] == 3 && grid.grounds[i + normal] == 2; };
            for (int y = 1; y + 1 < side; ++y) {
                for (int x = 1; x + 1 < side; ++x) {
                    const int i = y * side + x;
                    if (!boundary(i) || boundary(i - tangent)) {
                        continue;
                    }
                    const size_t remaining = side - (tangent == 1 ? x : y);
                    size_t length = 1;
                    while (length < remaining && boundary(i + int(length) * tangent)) {
                        ++length;
                    }
                    outline += length;
                    if (length >= 6) {
                        longOutline += length;
                    }
                }
            }
        }
        require(
            outline && 3 * longOutline <= outline,
            std::format("plateau edges in runs of six or more tiles: {}/{} (limit one third)", longOutline, outline).c_str()
        );

        std::vector<uint8_t> outside(grid.grounds.size());
        component.clear();
        for (size_t i = 0; i < grid.grounds.size(); ++i) {
            if (grid.grounds[i] != 3 && (i < side || i >= side * (side - 1) || i % side == 0 || i % side == side - 1)) {
                outside[i] = 1;
                component.push_back(i);
            }
        }
        for (size_t head = 0; head < component.size(); ++head) {
            for (const auto next : neighbours(component[head])) {
                if (grid.grounds[next] != 3 && !outside[next]) {
                    outside[next] = 1;
                    component.push_back(next);
                }
            }
        }
        require(component.size() + area == grid.grounds.size(), "plateau enclosed a plain mountain hole");

        const auto supported = [&](int x, int y) {
            for (int north = y - 2; north <= y; ++north) {
                for (int west = x - 2; west <= x; ++west) {
                    const auto row = [&](int dy) {
                        return std::ranges::all_of(std::span(grid.grounds).subspan((north + dy) * side + west, 3), [](auto g) {
                            return g == 3;
                        });
                    };
                    if (row(0) && row(1) && row(2)) {
                        return true;
                    }
                }
            }
            return false;
        };
        size_t cliffs = 0, paired = 0;
        for (size_t i = 0; i < grid.labels.size(); ++i) {
            if (grid.grounds[i] == 3) {
                const int x = int(i % side), y = int(i / side);
                require(x >= 5 && y >= 5 && x + 5 < side && y + 5 < side, "plateau reached the map frame");
                require(supported(x, y), "plateau narrowed to fewer than three tiles");
                for (int dy = std::max(-6, -y); dy <= std::min(6, int(side) - 1 - y); ++dy) {
                    for (int dx = std::max(-6, -x); dx <= std::min(6, int(side) - 1 - x); ++dx) {
                        const auto j = size_t(y + dy) * side + x + dx;
                        require(!summits[j] || summits[j] == summits[i], "plateaus left insufficient space between cliff bands");
                        if (std::max(std::abs(dx), std::abs(dy)) <= 4) {
                            require(grid.grounds[j] == 2 || grid.grounds[j] == 3, "plateau hugged the massif outline");
                        }
                    }
                }
            }
            if (grid.labels[i] == 6) {
                require(i >= side && grid.grounds[i - side] == 3, "cliff did not face north towards the plateau");
                ++cliffs;
            } else if (grid.labels[i] == 7) {
                require(
                    i >= side && grid.labels[i - side] == 6 && grid.atomic[i] && grid.atomic[i - side],
                    "cliff sprite was separated from its sampled footprint"
                );
                ++paired;
            }
        }
        require(cliffs >= 20 && paired, "plateau lost its sampled cliff walls");
        // The west side uses a standalone cliff piece, whereas the south side also has grouped pieces.
        sample.labels.push_back({2, {302}, true, true});
        for (int y = 88; y < 95; ++y) {
            sample.cells[y * sampleSide + 55] = 8;
        }
        const auto edged = synthesizeExample(sample, region, seed).value();
        size_t westCliffs = 0;
        for (size_t y = 1; y + 1 < side; ++y) {
            for (size_t x = 1; x + 1 < side; ++x) {
                const auto i = y * side + x;
                if (edged.labels[i] == 8 && edged.atomic[i]) {
                    require(edged.grounds[i + 1] == 3, "a west cliff lost its summit contact");
                    ++westCliffs;
                }
            }
        }
        require(westCliffs >= 20, "straight west cliff edges lost their sampled piece");
    }

    void legacyCliffsStayOnSummits()
    {
        auto sample = rockPlateauSample();
        constexpr uint16_t plateau = 3, legacyCliff = 8;
        sample.labels.push_back({2, {302}, true, false});
        for (int x = 56; x <= 83; ++x) {
            const int y = 87 + (x % 8) / 3;
            sample.cells[y * sample.width + x] = legacyCliff;
        }
        sample.cells[87 * sample.width + 55] = legacyCliff; // Meets the summit only diagonally.
        constexpr uint32_t side = 256;
        const GenerationRegion region {1000, 1000, 7, side, side};
        for (const auto seed : {1729, 1730, 2026}) {
            const auto grid = synthesizeExample(sample, region, seed).value();
            require(grid.plateauGrounds.has_value(), "fixture generated no plateau");
            for (size_t i = 0; i < grid.labels.size(); ++i) {
                if (grid.labels[i] != legacyCliff) {
                    continue;
                }
                const auto x = int(i % side), y = int(i / side);
                bool besideSummit = false;
                for (int dy = std::max(-1, -y); dy <= std::min(1, int(side) - 1 - y); ++dy) {
                    for (int dx = std::max(-1, -x); dx <= std::min(1, int(side) - 1 - x); ++dx) {
                        besideSummit |= grid.grounds[(y + dy) * side + x + dx] == plateau;
                    }
                }
                require(besideSummit, "quilted cliff was left outside a summit where the brush draws another wall");
            }
        }
    }

    // Count straight runs of at least six cells along which ground a meets ground b.
    size_t straightSeams(std::span<const uint16_t> grounds, uint32_t width, uint32_t height, uint16_t a, uint16_t b)
    {
        size_t seams = 0;
        for (const bool vertical : {false, true}) {
            const uint32_t lines = vertical ? width - 1 : height - 1, length = vertical ? height : width;
            for (uint32_t line = 0; line < lines; ++line) {
                uint32_t run = 0;
                std::pair<uint16_t, uint16_t> previous {};
                for (uint32_t along = 0; along <= length; ++along) {
                    std::pair<uint16_t, uint16_t> pair {};
                    if (along < length) {
                        const auto first = vertical ? size_t(along) * width + line : size_t(line) * width + along;
                        const auto second = vertical ? first + 1 : first + width;
                        if ((grounds[first] == a && grounds[second] == b) || (grounds[first] == b && grounds[second] == a)) {
                            pair = {grounds[first], grounds[second]};
                        }
                    }
                    if (pair.first && pair == previous) {
                        ++run;
                        continue;
                    }
                    seams += run >= 6;
                    run = pair.first ? 1 : 0;
                    previous = pair;
                }
            }
        }
        return seams;
    }

    // Area-weighted bounding-box fill of the four-connected components of one ground.
    double boxFill(std::span<const uint16_t> grounds, uint32_t width, uint32_t height, uint16_t ground)
    {
        std::vector<uint8_t> seen(grounds.size());
        std::vector<size_t> members;
        double area = 0, filled = 0;
        for (size_t start = 0; start < grounds.size(); ++start) {
            if (grounds[start] != ground || seen[start]) {
                continue;
            }
            seen[start] = 1;
            members.assign(1, start);
            uint32_t left = width, top = height, right = 0, bottom = 0;
            for (size_t head = 0; head < members.size(); ++head) {
                const auto i = members[head];
                const uint32_t x = uint32_t(i % width), y = uint32_t(i / width);
                left = std::min(left, x), right = std::max(right, x), top = std::min(top, y), bottom = std::max(bottom, y);
                for (const auto [next, inside] :
                     {std::pair {i - 1, x > 0}, {i + 1, x + 1 < width}, {i - width, y > 0}, {i + width, y + 1 < height}}) {
                    if (inside && !seen[next] && grounds[next] == ground) {
                        seen[next] = 1;
                        members.push_back(next);
                    }
                }
            }
            const double size = double(members.size());
            area += size;
            filled += size * size / (double(right - left + 1) * (bottom - top + 1));
        }
        return area ? filled / area : 0;
    }

    // Long, thin winding channels. Outside zoned islands the quilt must continue them across
    // patch seams rather than truncating them into short, box-like pieces with flat ends.
    void longChannels()
    {
        constexpr uint32_t side = 96;
        Exemplar sample {
            side,
            side,
            {{"grass", 100, true, uint8_t(StyleKind::Grass)}, {"mud", 101, true, uint8_t(StyleKind::Dirt)}},
            {{1}, {2}},
            std::vector<uint16_t>(side * side, 1)
        };
        // Nine channels drawn with a plus-shaped brush along seeded random walks.
        uint32_t state = 12345;
        const auto next = [&] { return state = state * 1103515245u + 12345u, (state >> 16) % 8; };
        for (int channel = 0; channel < 9; ++channel) {
            int x = 8 + int(next()) * 10, y = 4 + int(next()) * 4;
            for (int step = 0; step < 34; ++step) {
                for (int dy = -1; dy <= 1; ++dy) {
                    for (int dx = -1; dx <= 1; ++dx) {
                        if (x + dx >= 0 && y + dy >= 0 && x + dx < int(side) && y + dy < int(side) && std::abs(dx) + std::abs(dy) < 2) {
                            sample.cells[size_t(y + dy) * side + x + dx] = 2;
                        }
                    }
                }
                const auto turn = next();
                x += turn < 3 ? 1 : turn < 5 ? 0 : -1 + (channel & 1) * 2;
                y += turn < 6 ? 1 : 0;
            }
        }
        // The sample's channels fill 21% of their bounding boxes. Twelve-cell patches chopped
        // them into pieces filling 34% on average over these seeds; twenty-cell patches give 30%.
        const GenerationRegion region {1000, 1000, 7, 128, 128};
        const auto sourceShare = double(std::ranges::count(sample.cells, 2)) / sample.cells.size();
        constexpr std::array seeds {17, 77, 1729, 1730, 2026, 4242};
        double fill = 0;
        for (const auto seed : seeds) {
            const auto grid = synthesizeExample(sample, region, seed).value();
            const auto share = double(std::ranges::count(grid.grounds, 2)) / grid.grounds.size();
            require(share > sourceShare / 2, "the quilt dropped the channels");
            fill += boxFill(grid.grounds, region.width, region.height, 2) / seeds.size();
        }
        require(fill < 0.32, "patch seams truncated long channels into box-like pieces");
    }

    // Round patches whose every edge carries a learned stack, as hand-bordered sand does. Patch
    // boundaries must follow the terrain rather than the quilting window, and a generated edge
    // the sample never shows exactly still takes the stack an auto-border would pick for it.
    void edgedPatches()
    {
        constexpr uint32_t side = 96;
        Exemplar sample {
            side,
            side,
            {{"grass", 100, true, uint8_t(StyleKind::Grass)}, {"sand", 101, true, uint8_t(StyleKind::Shore)}},
            {{1}, {2}, {2, {300}, false, true}},
            std::vector<uint16_t>(side * side, 1)
        };
        for (const auto [cx, cy, r] :
             {std::tuple {14, 15, 7},
              {44, 12, 5},
              {75, 18, 9},
              {20, 48, 6},
              {52, 45, 10},
              {84, 52, 4},
              {15, 80, 9},
              {47, 79, 6},
              {78, 82, 8}}) {
            for (int y = cy - r; y <= cy + r; ++y) {
                for (int x = cx - r; x <= cx + r; ++x) {
                    if ((x - cx) * (x - cx) + (y - cy) * (y - cy) <= r * r + r) {
                        sample.cells[size_t(y) * side + x] = 2;
                    }
                }
            }
        }
        const auto sand = [&](size_t i) { return sample.cells[i] != 1; };
        for (size_t i = 0; i < sample.cells.size(); ++i) {
            if (sand(i) && (!sand(i - 1) || !sand(i + 1) || !sand(i - side) || !sand(i + side))) {
                sample.cells[i] = 3;
            }
        }
        std::vector<uint16_t> sourceGrounds(sample.cells.size());
        std::ranges::transform(sample.cells, sourceGrounds.begin(), [&](uint16_t label) { return sample.labels[label - 1].ground; });
        const double sourceSeams = double(straightSeams(sourceGrounds, side, side, 1, 2)) / sourceGrounds.size();

        const GenerationRegion region {300, 200, 7, 160, 160};
        size_t edges = 0, bare = 0, seams = 0;
        for (const auto seed : {5, 77, 2048}) {
            const auto grid = synthesizeExample(sample, region, seed).value();
            const auto w = region.width;
            for (uint32_t y = 1; y + 1 < region.height; ++y) {
                for (uint32_t x = 1; x + 1 < w; ++x) {
                    const auto i = size_t(y) * w + x;
                    if (grid.grounds[i] == 2
                        && (grid.grounds[i - 1] == 1 || grid.grounds[i + 1] == 1 || grid.grounds[i - w] == 1 || grid.grounds[i + w] == 1)) {
                        ++edges;
                        bare += grid.labels[i] != 3;
                    }
                }
            }
            seams += straightSeams(grid.grounds, w, region.height, 1, 2);
        }
        require(edges > 0, "no generated sand edges");
        require(50 * bare <= edges, "generated sand edges lost their learned stack");
        require(double(seams) / (3.0 * region.width * region.height) <= 2 * sourceSeams + 1e-3, "patch seams left straight terrain edges");
    }

    // A sea-framed island, as sand_jungle: a sand ring edged by a manual stack towards the grass core,
    // and dirt clumps in the core kept a grass strip away from the sand. The zoned quilt joins them in
    // neighbourhoods the sample never shows (dirt diagonal to sand, a sand corner beside a side, a
    // one-wide strip). Every sand edge against grass must keep a stack.
    void mixedEdges()
    {
        constexpr int side = 128;
        Exemplar sample {
            side,
            side,
            {{"grass", 100, true, uint8_t(StyleKind::Grass)},
             {"sand", 101, true, uint8_t(StyleKind::Shore)},
             {"dirt", 102, true, uint8_t(StyleKind::Dirt)},
             {"water", 103, true, uint8_t(StyleKind::Water)}},
            {{1}, {2}, {3}, {4}, {2, {300}, false, true}},
            std::vector<uint16_t>(side * side, 4)
        };
        for (int y = 0; y < side; ++y) {
            for (int x = 0; x < side; ++x) {
                const double dx = x - side / 2, dy = y - side / 2, angle = std::atan2(dy, dx), distance = std::hypot(dx, dy);
                if (distance < 48 + 4 * std::sin(3 * angle) + 3 * std::cos(5 * angle)) {
                    sample.cells[size_t(y) * side + x] = distance < 28 + 5 * std::sin(4 * angle + 1) ? 1 : 2;
                }
            }
        }
        const auto at = [&](int x, int y) -> uint16_t& { return sample.cells[size_t(y) * side + x]; };
        for (const auto [cx, cy] : {std::pair {48, 52}, {70, 44}, {80, 66}, {58, 80}, {44, 70}, {64, 62}}) {
            bool clear = true;
            for (int y = cy - 5; y <= cy + 5; ++y) {
                for (int x = cx - 5; x <= cx + 5; ++x) {
                    clear = clear && at(x, y) == 1;
                }
            }
            for (int y = cy - 3; clear && y <= cy + 3; ++y) {
                for (int x = cx - 3; x <= cx + 3; ++x) {
                    if ((x - cx) * (x - cx) + (y - cy) * (y - cy) <= 10) {
                        at(x, y) = 3;
                    }
                }
            }
        }
        for (int y = 1; y + 1 < side; ++y) {
            for (int x = 1; x + 1 < side; ++x) {
                if (at(x, y) == 2 && (at(x - 1, y) == 1 || at(x + 1, y) == 1 || at(x, y - 1) == 1 || at(x, y + 1) == 1)) {
                    at(x, y) = 5;
                }
            }
        }
        size_t edges = 0, bare = 0;
        for (const auto seed : {17, 1729, 1730, 2026}) {
            const GenerationRegion region {1000, 1000, 7, 256, 256};
            require(buildExemplarGuide(sample, region, seed).zonesLand, "the island fixture is not zoned");
            const auto grid = synthesizeExample(sample, region, seed).value();
            const auto w = region.width;
            for (uint32_t y = 1; y + 1 < region.height; ++y) {
                for (uint32_t x = 1; x + 1 < w; ++x) {
                    const auto i = size_t(y) * w + x;
                    if (grid.grounds[i] == 2
                        && (grid.grounds[i - 1] == 1 || grid.grounds[i + 1] == 1 || grid.grounds[i - w] == 1 || grid.grounds[i + w] == 1)) {
                        ++edges;
                        bare += grid.labels[i] != 5;
                    }
                }
            }
        }
        require(edges > 0, "no generated sand edges");
        require(bare == 0, "sand left bare beside grass in an unseen neighbourhood");
    }

    // The quilt can put a two-cell stone beside dirt even if the sample only shows it inside the sand.
    // Check both a sampled stone-and-border stack and separate samples for the stone and border.
    void objectEdges(bool hasSampledCombination)
    {
        constexpr int side = 128;
        constexpr uint16_t plain = 1, border = 4, stone = 5, borderedStone = 6;
        Exemplar sample {
            side,
            side,
            {{"sand", 101, true, uint8_t(StyleKind::Grass)},
             {"dirt", 102, true, uint8_t(StyleKind::Dirt)},
             {"water", 103, true, uint8_t(StyleKind::Water)}},
            {{1}, {2}, {3}, {1, {300}, false, true}, {1, {400}}, {1, {300, 400}, false, true}},
            std::vector<uint16_t>(side * side, 3),
            std::vector<uint32_t>(side * side)
        };
        const auto at = [&](int x, int y) -> uint16_t& { return sample.cells[size_t(y) * side + x]; };
        for (int y = 0; y < side; ++y) {
            for (int x = 0; x < side; ++x) {
                const double dx = x - side / 2, dy = y - side / 2, angle = std::atan2(dy, dx);
                if (std::hypot(dx, dy) < 50 + 4 * std::sin(3 * angle) + 3 * std::cos(5 * angle)) {
                    at(x, y) = plain;
                }
            }
        }
        for (const auto [cx, cy] : {std::pair {46, 50}, {70, 42}, {82, 66}, {58, 82}, {42, 72}, {64, 62}, {54, 34}, {88, 48}}) {
            for (int y = cy - 4; y <= cy + 4; ++y) {
                for (int x = cx - 4; x <= cx + 4; ++x) {
                    if ((x - cx) * (x - cx) + (y - cy) * (y - cy) <= 13 + (x + y) % 5) {
                        at(x, y) = 2;
                    }
                }
            }
        }
        for (int y = 1; y + 1 < side; ++y) {
            for (int x = 1; x + 1 < side; ++x) {
                if (at(x, y) == plain && (at(x - 1, y) == 2 || at(x + 1, y) == 2 || at(x, y - 1) == 2 || at(x, y + 1) == 2)) {
                    at(x, y) = border;
                }
            }
        }
        for (int y = 3; y < side; y += 6) {
            for (int x = 2 + y % 4; x + 1 < side; x += 7) {
                const auto eligible = [&](uint16_t label) { return label == plain || (hasSampledCombination && label == border); };
                if (!eligible(at(x, y)) || !eligible(at(x + 1, y))) {
                    continue;
                }
                for (const auto part : {x, x + 1}) {
                    at(part, y) = at(part, y) == border ? borderedStone : stone;
                    sample.groups[size_t(y) * side + part] = uint32_t(y * side + x + 1);
                }
            }
        }
        require((std::ranges::count(sample.cells, borderedStone) > 0) == hasSampledCombination, "wrong stone fixture");
        if (!hasSampledCombination) {
            sample.labels.pop_back();
        }
        size_t bare = 0, objectEdges = 0, composedObjects = 0;
        for (const auto seed : {17, 1729, 1730, 2026}) {
            const GenerationRegion region {1000, 1000, 7, 256, 256};
            const auto grid = synthesizeExample(sample, region, seed).value();
            const auto w = region.width;
            std::vector<uint8_t> composed(grid.labels.size());
            for (const auto& [cell, items] : grid.borderAdditions) {
                require(items == ExemplarStack {300}, "edge repair borrowed an item other than the learned border");
                composed[cell] = 1;
                composedObjects += grid.atomic[cell];
            }
            for (uint32_t y = 1; y + 1 < region.height; ++y) {
                for (uint32_t x = 1; x + 1 < w; ++x) {
                    const auto i = size_t(y) * w + x;
                    const auto label = grid.labels[i];
                    if (grid.atomic[i]) {
                        require(label == stone || label == borderedStone, "a stone object lost its item");
                    }
                    if (grid.grounds[i] == 1
                        && (grid.grounds[i - 1] == 2 || grid.grounds[i + 1] == 2 || grid.grounds[i - w] == 2 || grid.grounds[i + w] == 2)) {
                        objectEdges += grid.atomic[i];
                        bare += label != border && label != borderedStone && !composed[i];
                    }
                }
            }
        }
        require(objectEdges > 0, "no stone object placed beside dirt");
        require(bare == 0, "a stone object beside dirt left the edge bare");
        require(hasSampledCombination || composedObjects > 0, "no border composed with an unbordered stone");
    }

    void decoratedEdgeDirection()
    {
        constexpr int sampleSide = 128;
        constexpr uint16_t sand = 1, grass = 2, water = 3, edged = 4, decoratedEdge = 5, east = 300, corner = 301, plant = 400;
        Exemplar sample {
            sampleSide,
            sampleSide,
            {{"sand", 100, true, uint8_t(StyleKind::Shore)},
             {"grass", 101, true, uint8_t(StyleKind::Grass)},
             {"water", 102, true, uint8_t(StyleKind::Water)}},
            {{sand}, {grass}, {water}, {sand, {east}, false, true}, {sand, {corner, plant}, false, true}},
            std::vector<uint16_t>(sampleSide * sampleSide, water)
        };
        for (int y = 0; y < sampleSide; ++y) {
            for (int x = 0; x < sampleSide; ++x) {
                const double dx = x - sampleSide / 2, dy = y - sampleSide / 2, angle = std::atan2(dy, dx);
                const double distance = std::hypot(dx, dy);
                if (distance < 48 + 4 * std::sin(3 * angle)) {
                    sample.cells[y * sampleSide + x] = distance < 28 + 5 * std::sin(4 * angle + 1) ? grass : sand;
                }
            }
        }
        for (int y = 1; y + 1 < sampleSide; ++y) {
            for (int x = 1; x + 1 < sampleSide; ++x) {
                const auto cell = y * sampleSide + x;
                if (sample.cells[cell] == sand && sample.cells[cell + 1] == grass) {
                    sample.cells[cell] = y % 8 == 3 ? decoratedEdge : edged;
                }
            }
        }
        ExemplarBorderShapes shapes;
        shapes.fill(ExemplarBorderShape::Item);
        shapes[east] = ExemplarBorderShape::East;
        shapes[corner] = ExemplarBorderShape::OtherBorder;
        constexpr uint32_t side = 256;
        const auto grid = synthesizeExample(sample, {1000, 1000, 7, side, side}, 1729, {}, {}, {}, false, &shapes).value();
        size_t decorated = 0;
        for (const auto& [cell, items] : grid.borderAdditions) {
            if (grid.labels[cell] == decoratedEdge && cell % side + 1 < side && grid.grounds[cell + 1] == grass) {
                require(!grid.atomic[cell] && items == ExemplarStack {east}, "wrong border added under a plant");
                ++decorated;
            }
        }
        size_t expected = 0;
        for (uint32_t cell = 0; cell < grid.labels.size(); ++cell) {
            expected += grid.labels[cell] == decoratedEdge && cell % side + 1 < side && grid.grounds[cell + 1] == grass;
        }
        require(expected > 0, "fixture generated no decorated sand edge");
        require(decorated == expected, "a corner sprite hid the missing east border under a plant");
    }

    void dirtEdgesAtRockJunctions()
    {
        constexpr uint16_t sand = 1, dirt = 2, rock = 3, edged = 4, rockEdge = 5, east = 300, north = 301;
        constexpr int sampleSide = 96;
        Exemplar sample {
            sampleSide,
            sampleSide,
            {{"sand", 100, true, uint8_t(StyleKind::Shore)},
             {"dirt", 101, true, uint8_t(StyleKind::Dirt)},
             {"rock", 102, true, uint8_t(StyleKind::Rock)}},
            {{sand}, {dirt}, {rock}, {sand, {east}, false, true}, {sand, {north}, false, true}},
            std::vector<uint16_t>(sampleSide * sampleSide, sand)
        };
        for (int y = 0; y < sampleSide; ++y) {
            for (int x = 0; x < sampleSide; ++x) {
                const int edge = sampleSide / 2 + y % 15 / 5;
                auto& cell = sample.cells[y * sampleSide + x];
                if (y % 12 == 0 && x < edge) {
                    cell = rock;
                } else if (x >= edge) {
                    cell = dirt;
                } else if (y % 12 == 1) {
                    cell = rockEdge;
                } else if (x == edge - 1) {
                    cell = edged;
                }
            }
        }
        ExemplarBorderShapes shapes;
        shapes.fill(ExemplarBorderShape::Item);
        shapes[east] = ExemplarBorderShape::East;
        shapes[north] = ExemplarBorderShape::North;
        constexpr uint32_t side = 192;
        const auto grid = synthesizeExample(sample, {1000, 1000, 7, side, side}, 1729, {}, {}, {}, false, &shapes).value();
        size_t junctions = 0;
        for (uint32_t y = 1; y + 1 < side; ++y) {
            for (uint32_t x = 1; x + 1 < side; ++x) {
                const auto cell = y * side + x;
                if (grid.labels[cell] != rockEdge || grid.grounds[cell + 1] != dirt || grid.grounds[cell - side] != rock) {
                    continue;
                }
                ++junctions;
                const auto extra
                    = std::ranges::lower_bound(grid.borderAdditions, cell, {}, &decltype(grid.borderAdditions)::value_type::first);
                require(
                    extra != grid.borderAdditions.end() && extra->first == cell && extra->second == ExemplarStack {east},
                    "rock border hid a missing dirt edge at a three-ground junction"
                );
            }
        }
        require(junctions > 0, "fixture generated no sand, dirt and rock junction");
    }

    void buildingEdges()
    {
        constexpr int sampleSide = 64;
        constexpr uint16_t sand = 1, grass = 2, floor = 3, wall = 4, border = 5;
        Exemplar sample {
            sampleSide,
            sampleSide,
            {{"sand", 100, true, uint8_t(StyleKind::Shore)}, {"grass", 101, true, uint8_t(StyleKind::Grass)}, {"floor", 102, true, 255}},
            {{sand}, {grass}, {floor}, {sand, {200}, true}, {sand, {300}, false, true}},
            std::vector<uint16_t>(sampleSide * sampleSide, sand),
            std::vector<uint32_t>(sampleSide * sampleSide)
        };
        for (int y = 0; y < sampleSide; ++y) {
            for (int x = 0; x < sampleSide; ++x) {
                const int depth = std::min({x - 24, 55 - x, y - 8, 55 - y});
                if (depth >= -1) {
                    sample.cells[y * sampleSide + x] = depth >= 0 ? grass : border;
                }
            }
        }
        for (int y = 22; y < 28; ++y) {
            for (int x = 10; x < 16; ++x) {
                sample.cells[y * sampleSide + x] = (y == 22 || y == 27 || x == 10 || x == 15) ? wall : floor;
            }
        }
        constexpr uint32_t side = 192;
        const auto grid = synthesizeExample(sample, {1000, 1000, 7, side, side}, 1729).value();
        size_t borderedWalls = 0;
        std::vector<uint8_t> composed(grid.labels.size());
        for (const auto& [cell, items] : grid.borderAdditions) {
            require(items == ExemplarStack {300}, "wall border borrowed a blocking stack");
            composed[cell] = 1;
            borderedWalls += grid.labels[cell] == wall;
        }
        for (uint32_t cell = side + 1; cell + side + 1 < grid.labels.size(); ++cell) {
            if (grid.labels[cell] == wall) {
                require(grid.atomic[cell] && grid.grounds[cell] == sand, "stamped wall escaped its footprint");
                for (const auto next : {cell - 1, cell + 1, cell - side, cell + side}) {
                    require(grid.grounds[next] != grass || composed[cell], "stamped wall left a bare sand/grass edge");
                }
            }
        }
        require(borderedWalls > 0, "fixture generated no repaired building edges");
    }

    void lakeFragments()
    {
        const GenerationRegion region {1000, 1000, 7, 48, 40};
        Exemplar sample {
            uint16_t(region.width),
            uint16_t(region.height),
            {{"grass", 100, true, uint8_t(StyleKind::Grass)}, {"water", 101, true, uint8_t(StyleKind::Water), false, true}},
            {{1}, {2}},
            std::vector<uint16_t>(region.width * region.height, 1)
        };
        for (const auto [cx, cy, radius] : {std::array {8, 8, 4}, {24, 7, 5}, {40, 16, 5}, {13, 29, 6}, {34, 31, 4}}) {
            for (int dy = -radius; dy <= radius; ++dy) {
                for (int dx = std::abs(dy) - radius; dx <= radius - std::abs(dy); ++dx) {
                    sample.cells[(cy + dy) * region.width + cx + dx] = 2;
                }
            }
        }

        for (const auto seed : {1729, 1730, 2026}) {
            auto grounds = synthesizeExample(sample, region, seed).value().grounds;
            require(std::ranges::count(grounds, 2) > 100, "lake synthesis drained the sample");
            std::vector<size_t> pool;
            for (size_t i = 0; i < grounds.size(); ++i) {
                if (grounds[i] != 2) {
                    continue;
                }
                pool.assign(1, i);
                grounds[i] = 1;
                bool enclosed = true;
                for (size_t head = 0; head < pool.size(); ++head) {
                    const auto cell = pool[head];
                    const auto x = cell % region.width, y = cell / region.width;
                    if (!x || x + 1 == region.width || !y || y + 1 == region.height) {
                        enclosed = false;
                    }
                    for (const auto next :
                         {x ? cell - 1 : cell, x + 1 < region.width ? cell + 1 : cell, y ? cell - region.width : cell,
                          y + 1 < region.height ? cell + region.width : cell}) {
                        if (grounds[next] == 2) {
                            grounds[next] = 1;
                            pool.push_back(next);
                        }
                    }
                }
                require(!enclosed || pool.size() > 4, "a quilt seam stranded a fragment of a lake");
            }
        }

        const GenerationRegion expanded {region.x, region.y, region.z, 160, 192};
        for (const auto seed : {1729, 1730, 2026}) {
            const auto grid = synthesizeExample(sample, expanded, seed).value();
            const auto cells = std::span(grid.grounds);
            const auto north = std::ranges::count(cells.first(cells.size() / 2), 2);
            const auto south = std::ranges::count(cells.last(cells.size() / 2), 2);
            require(north > 100 && south > 100, "expanded synthesis drained the lakes");
            require(5 * std::abs(north - south) < north + south, "quilt order concentrated lakes in one half");
        }
    }

    void groundBorders()
    {
        // The sand brush draws its sea border as ground pieces 4632-4643 standing for sand 231. A profile
        // that kept piece 4637 as the sand ground paints every sand cell as that piece, and listing the
        // pieces as bare borders erases the ones the border pass derives from the generated shore.
        const auto baseOf = [](uint16_t id) { return uint16_t(id >= 4632 && id <= 4643 ? 231 : 0); };
        Exemplar sample {
            4,
            4,
            {{"sea", 4611, true, 4}, {"sand", 4637, true, 3}, {"item sand shore", 4640, false, 3}},
            {{1}, {2}, {3}},
            std::vector<uint16_t>(16, 1)
        };
        for (uint16_t id = 4632; id <= 4643; ++id) {
            sample.bareBorders.push_back(id);
        }
        sample.bareBorders.insert(sample.bareBorders.begin(), 873);
        sample.bareBorders.push_back(8335);
        rebaseGroundBorders(sample, baseOf);
        require(sample.grounds[1].item == 231, "a shoreline piece stayed the brush ground's item");
        require(sample.grounds[0].item == 4611 && sample.grounds[2].item == 4640, "a ground without a border piece changed");
        require(sample.bareBorders == std::vector<uint16_t> {873, 8335}, "the rebased brush's pieces stayed bare");
        require(validExemplar(sample), "rebasing invalidated the exemplar");

        // A profile learned from the base ground keeps its measured bare borders.
        sample.grounds[1].item = 231;
        sample.bareBorders = {873, 4632, 4637};
        rebaseGroundBorders(sample, baseOf);
        require(sample.bareBorders == std::vector<uint16_t> {873, 4632, 4637}, "bare borders of a correct profile were dropped");
    }

    void repair()
    {
        LevelPlan plan {{0, 0, 7, 9, 3}, {{7, std::vector<uint8_t>(27, 1)}}};
        std::vector<uint8_t> mask(27);
        for (size_t row = 0; row < 3; ++row) {
            mask[row * 9 + 3] = 1;
            mask[row * 9 + 7] = 2;
        }
        const auto reach = levelReachabilityOf(plan, {}, mask).value();
        const auto report = repairExampleReach(plan, reach, mask).value();
        require(report.repairs == 1 && report.removedDecor == 1 && !report.unrepaired, "decor did not reconnect land");
        require(mask[7] == 2 && mask[16] == 2 && mask[25] == 2, "permanent obstacles were removed");
    }
} // namespace

int main()
try {
    const auto sample = fixture();
    format(sample);
    oversizedFootprints();
    guideGating(sample);
    macroGuide();
    islandZoning();
    repeatedDirtSpecks();
    repeatedDecoratedDirt();
    decoratedTipsAvoidRock();
    nestedClumps();
    synthesis(sample);
    geometry();
    legacyStructures();
    legacyWalkwayFootprints();
    walkwayTrimRequiresDeck();
    recoverUnlearnedBuildings();
    restoredTerrainUnderBuildings();
    buildingShoreTransitions();
    seamStacks();
    rawGroundContext();
    massifs();
    strandedRims();
    enclosedRockPlateau();
    legacyCliffsStayOnSummits();
    longChannels();
    edgedPatches();
    mixedEdges();
    objectEdges(true);
    objectEdges(false);
    dirtEdgesAtRockJunctions();
    decoratedEdgeDirection();
    buildingEdges();
    lakeFragments();
    groundBorders();
    repair();
    return 0;
} catch (const std::exception& e) {
    std::cerr << e.what() << '\n';
    return 1;
}
