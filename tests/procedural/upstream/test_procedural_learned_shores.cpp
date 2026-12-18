// SPDX-License-Identifier: GPL-3.0-or-later
#include "procedural/core/style_profile.h"

#include <algorithm>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <optional>
#include <span>
#include <stdexcept>
#include <vector>

namespace {
    using namespace rme::procedural;

    void require(bool condition, const std::string& message)
    {
        if (!condition) {
            throw std::runtime_error(message);
        }
    }

    struct ShoreLimits {
        double edgesPerSeaCell;
        size_t smallPools;
        size_t pools;
    };

    struct StraightShore {
        size_t runs = 0, longRuns = 0, edges = 0, longEdges = 0;
    };

    StraightShore measureStraightShore(std::span<const uint16_t> grounds, size_t width, size_t height, uint16_t sea)
    {
        StraightShore result;
        const auto scan = [&](size_t lines, size_t length, size_t pitch, size_t step) {
            for (size_t line = 0; line + 1 < lines; ++line) {
                int previous = 0;
                size_t run = 0;
                for (size_t i = 0; i <= length; ++i) {
                    int edge = 0;
                    if (i < length) {
                        const auto cell = line * pitch + i * step;
                        const auto a = grounds[cell], b = grounds[cell + pitch];
                        if (a && b) {
                            edge = int(a == sea) - int(b == sea);
                        }
                    }
                    if (edge != previous && run) {
                        ++result.runs;
                        result.edges += run;
                        if (run >= 6) {
                            ++result.longRuns;
                            result.longEdges += run;
                        }
                        run = 0;
                    }
                    run += edge != 0;
                    previous = edge;
                }
            }
        };
        scan(height, width, width, 1);
        scan(width, height, 1, width);
        return result;
    }

    void checkShore(
        const ExampleGrid& grid, size_t side, uint16_t sea, const ShoreLimits& limits, const StraightShore& sample,
        const std::string& context
    )
    {
        std::vector<uint8_t> visited(grid.grounds.size());
        std::vector<size_t> pool;
        size_t seaCells = 0, edges = 0, smallPools = 0, pools = 0;
        for (size_t i = 0; i < grid.grounds.size(); ++i) {
            if (grid.grounds[i] != sea || visited[i]) {
                continue;
            }
            pool.assign(1, i);
            visited[i] = true;
            bool touchesFrame = false;
            for (size_t head = 0; head < pool.size(); ++head) {
                const auto cell = pool[head];
                const auto visit = [&](bool exists, size_t next) {
                    if (!exists) {
                        touchesFrame = true;
                    } else if (grid.grounds[next] != sea) {
                        ++edges;
                    } else if (!visited[next]) {
                        visited[next] = true;
                        pool.push_back(next);
                    }
                };
                visit(cell % side != 0, cell - 1);
                visit(cell % side + 1 < side, cell + 1);
                visit(cell >= side, cell - side);
                visit(cell + side < grid.grounds.size(), cell + side);
            }
            seaCells += pool.size();
            smallPools += !touchesFrame && pool.size() <= 4;
            pools += !touchesFrame && pool.size() < 64;
        }
        const double edgeDensity = double(edges) / seaCells;
        require(
            edgeDensity <= limits.edgesPerSeaCell && smallPools <= limits.smallPools && pools <= limits.pools,
            std::format("{} has {:.4f} edges per sea tile, {} pools up to 4 tiles and {} under 64", context, edgeDensity, smallPools, pools)
        );
        const auto straight = measureStraightShore(grid.grounds, side, side, sea);
        require(
            uint64_t(straight.longRuns) * sample.runs <= uint64_t(sample.longRuns) * straight.runs
                && uint64_t(straight.longEdges) * sample.edges <= uint64_t(sample.longEdges) * straight.edges,
            std::format(
                "{} has {:.2f}% of sea shore runs and {:.2f}% of sea shore edges in runs of six or more tiles", context,
                100.0 * straight.longRuns / straight.runs, 100.0 * straight.longEdges / straight.edges
            )
        );
    }

    void checkProfile(
        const std::filesystem::path& path, uint32_t side, double minimumSeaShare, double maximumSeaShare,
        std::optional<ShoreLimits> shoreLimits = std::nullopt
    )
    {
        std::ifstream input(path, std::ios::binary);
        const std::string text {std::istreambuf_iterator<char>(input), {}};
        const auto profile = parseProfile(text);
        require(profile && profile->exemplar, std::format("Could not load learned exemplar from {}", path.string()));
        const auto& sample = *profile->exemplar;
        const auto& seaName = profile->palette[size_t(StyleKind::Water)];
        const auto sea = std::ranges::find(sample.grounds, seaName, &ExemplarGround::name);
        require(sea != sample.grounds.end(), std::format("Missing primary water ground in {}", path.string()));
        const auto seaGround = uint16_t(sea - sample.grounds.begin() + 1);
        StraightShore sampleShore;
        if (shoreLimits) {
            std::vector<uint16_t> source;
            source.reserve(sample.cells.size());
            for (const auto label : sample.cells) {
                source.push_back(label ? sample.labels[label - 1].ground : 0);
            }
            sampleShore = measureStraightShore(source, sample.width, sample.height, seaGround);
        }
        constexpr uint16_t rawMountainGround = 19146;
        size_t rawMountainCount = 0;
        for (const auto seed : {1729, 1730, 2026}) {
            const auto context = std::format("{} at seed {}", path.filename().string(), seed);
            const GenerationRegion region {1000, 1000, 7, side, side};
            const auto grid = synthesizeExample(sample, region, seed);
            require(grid.has_value(), context + " could not synthesize terrain");
            require(!std::ranges::contains(grid->grounds, 0), context + " left an empty tile");
            const double share = double(std::ranges::count(grid->grounds, seaGround)) / grid->grounds.size();
            require(share >= minimumSeaShare && share <= maximumSeaShare, std::format("{} has {:.2f}% sea", context, 100 * share));
            if (shoreLimits) {
                checkShore(*grid, side, seaGround, *shoreLimits, sampleShore, context);
            }

            size_t exposed = 0;
            for (size_t i = 0; i < grid->grounds.size(); ++i) {
                if (sample.grounds[grid->grounds[i] - 1].item == rawMountainGround) {
                    ++rawMountainCount;
                    const auto label = grid->labels[i];
                    const bool covered = (label && sample.labels[label - 1].items.front())
                        || std::ranges::contains(grid->borderAdditions, i, [](const auto& addition) { return addition.first; });
                    exposed += !covered;
                }
            }
            require(exposed == 0, std::format("{} left {} exposed raw mountain tiles", context, exposed));
        }
        if (std::ranges::contains(sample.grounds, rawMountainGround, &ExemplarGround::item)) {
            require(rawMountainCount > 0, "The learned profile did not exercise the raw mountain seam");
        }
    }
} // namespace

int main(int argc, char** argv)
try {
    require(argc == 2, "Expected the learned profile fixture directory");
    const std::filesystem::path fixtures = argv[1];
    checkProfile(fixtures / "swamp-simple-coast.profile", 48, 0.35, 0.48);
    checkProfile(fixtures / "swamp-island.profile", 256, 0.25, 0.32, ShoreLimits {0.50, 30, 53});
    return 0;
} catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
}
