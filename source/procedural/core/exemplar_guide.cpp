// SPDX-License-Identifier: GPL-3.0-or-later
#include "procedural/core/exemplar_guide.h"

#include "procedural/core/exemplar.h"
#include "procedural/core/style_profile.h"
#include "procedural/core/surface.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <optional>
#include <span>

namespace rme::procedural {
    namespace {
        constexpr uint16_t maxDepth = 32;
        constexpr uint8_t maxWeight = 12;
        constexpr uint32_t depthHalo = maxDepth + maxWeight;
        constexpr uint8_t depthBins = 6;
        constexpr int32_t one = 10'000;
        constexpr uint64_t landStream = 0x6c616e64ULL;
        constexpr uint64_t rockStream = 0x726f636bULL;
        constexpr uint32_t probeSide = 96;
        constexpr uint32_t probeCells = probeSide * probeSide;
        constexpr uint32_t maxCoastProbeSide = 160;
        constexpr uint32_t maxZoneFitSide = 128;
        using Histogram = std::array<int32_t, depthBins>;

        constexpr size_t depthBin(uint32_t depth)
        {
            return depth <= 1 ? 0 : depth <= 3 ? 1 : depth <= 7 ? 2 : depth <= 15 ? 3 : depth <= 31 ? 4 : 5;
        }

        constexpr GuideClass medium(GuideClass kind)
        {
            return kind == GuideClass::Water || kind == GuideClass::None ? kind : GuideClass::Land;
        }

        constexpr int32_t fraction(uint64_t part, uint64_t total)
        {
            return total ? int32_t(part * one / total) : 0;
        }

        constexpr int32_t areaError(uint32_t actual, uint32_t target)
        {
            return fraction(std::max(actual, target) - std::min(actual, target), std::max(actual, target));
        }

        std::array<uint32_t, 4> neighbours(uint32_t i, uint32_t w, uint32_t h)
        {
            const auto x = i % w, y = i / w;
            return {x + 1 < w ? i + 1 : i, x ? i - 1 : i, y + 1 < h ? i + w : i, y ? i - w : i};
        }

        struct DepthField {
            std::vector<uint16_t> depth;
            std::vector<uint32_t> queue;

            void compute(std::span<const GuideClass> classes, uint32_t w, uint32_t h, bool coastOnly, uint16_t limit = maxDepth)
            {
                const auto kind = [&](uint32_t i) { return coastOnly ? medium(classes[i]) : classes[i]; };
                depth.assign(classes.size(), limit);
                queue.clear();
                queue.reserve(classes.size());
                for (uint32_t i = 0; i < classes.size(); ++i) {
                    if (classes[i] == GuideClass::None) {
                        continue;
                    }
                    for (const auto next : neighbours(i, w, h)) {
                        if (classes[next] != GuideClass::None && kind(next) != kind(i)) {
                            depth[i] = 1;
                            queue.push_back(i);
                            break;
                        }
                    }
                }
                for (size_t head = 0; head < queue.size(); ++head) {
                    const auto i = queue[head];
                    if (depth[i] + 1 == limit) {
                        break;
                    }
                    for (const auto next : neighbours(i, w, h)) {
                        // Across-class neighbours already have depth 1.
                        if (classes[next] != GuideClass::None && depth[next] == limit) {
                            depth[next] = uint16_t(depth[i] + 1);
                            queue.push_back(next);
                        }
                    }
                }
            }
        };

        struct PatchAreas {
            uint32_t typical = 0, largest = 0, total = 0;
        };

        PatchAreas patchAreas(
            std::span<const GuideClass> classes, uint32_t w, uint32_t h, GuideClass target, bool combineLand, std::vector<uint32_t>& queue
        )
        {
            const auto matches = [&](uint32_t i) { return (combineLand ? medium(classes[i]) : classes[i]) == target; };
            std::vector<uint8_t> seen(classes.size());
            queue.reserve(classes.size());
            PatchAreas areas;
            uint64_t squares = 0;
            for (uint32_t i = 0; i < classes.size(); ++i) {
                if (seen[i] || !matches(i)) {
                    continue;
                }
                seen[i] = 1;
                queue.assign(1, i);
                for (size_t head = 0; head < queue.size(); ++head) {
                    for (const auto next : neighbours(queue[head], w, h)) {
                        if (!seen[next] && matches(next)) {
                            seen[next] = 1;
                            queue.push_back(next);
                        }
                    }
                }
                areas.total += uint32_t(queue.size());
                areas.largest = std::max(areas.largest, uint32_t(queue.size()));
                squares += uint64_t(queue.size()) * queue.size();
            }
            areas.typical = areas.total ? uint32_t(squares / areas.total) : 0;
            return areas;
        }

        struct SampleShape {
            Histogram landDepth, waterDepth, rockDepth, rockByDepth;
            uint32_t landArea = 0, rockArea = 0, occupiedArea = 0, seaMargin = 0, minLandWidth = 1;
            int32_t landShare = 0, rockShare = 0;
            bool islands = false, water = false, rock = false;
        };

        Histogram histogram(
            std::span<const GuideClass> classes, const DepthField& field, GuideClass target, uint32_t stride, bool combineLand,
            uint32_t scale = 1
        )
        {
            Histogram bins {};
            uint32_t total = 0;
            for (size_t i = 0; i < classes.size(); ++i) {
                if ((combineLand ? medium(classes[i]) : classes[i]) == target) {
                    ++bins[depthBin((field.depth[i] * stride + scale - 1) / scale)];
                    ++total;
                }
            }
            for (auto& bin : bins) {
                bin = fraction(bin, total);
            }
            return bins;
        }

        SampleShape analyze(const Exemplar& sample)
        {
            SampleShape shape {};
            std::vector<GuideClass> classes(sample.cells.size());
            std::vector<GuideClass> labelClasses(sample.labels.size() + 1);
            for (size_t i = 0; i < sample.labels.size(); ++i) {
                labelClasses[i + 1] = exemplarGuideClass(sample.grounds[sample.labels[i].ground - 1].naturalClass);
            }
            uint32_t land = 0, water = 0, rock = 0;
            for (size_t i = 0; i < classes.size(); ++i) {
                classes[i] = labelClasses[sample.cells[i]];
                land += medium(classes[i]) == GuideClass::Land;
                water += classes[i] == GuideClass::Water;
                rock += classes[i] == GuideClass::Rock;
            }
            if (!land || (!water && (!rock || rock == land))) {
                return shape;
            }
            shape.landShare = fraction(land, land + water);
            shape.occupiedArea = land + water;
            shape.rockShare = fraction(rock, land);
            const uint32_t w = sample.width, h = sample.height;
            DepthField field;
            field.compute(classes, w, h, true);
            if (water) {
                shape.landDepth = histogram(classes, field, GuideClass::Land, 1, true);
                shape.waterDepth = histogram(classes, field, GuideClass::Water, 1, true);
                const auto deep = [](const Histogram& bins) { return bins[4] + bins[5]; };
                const auto beyondOverlap = [&](const Histogram& bins) { return bins[3] + deep(bins); };
                // Require a substantial interior, with some terrain at least 16 tiles from the coast.
                shape.water = deep(shape.landDepth) + deep(shape.waterDepth) > 200
                    && std::max(beyondOverlap(shape.landDepth), beyondOverlap(shape.waterDepth)) > 1000;
            }
            if (shape.water) {
                uint32_t frame = 0, wetFrame = 0;
                std::array<uint32_t, maxDepth + 1> frameDepths {};
                for (uint32_t i = 0; i < classes.size(); ++i) {
                    if (classes[i] == GuideClass::None) {
                        continue;
                    }
                    const auto adjacent = neighbours(i, w, h);
                    if (std::ranges::any_of(adjacent, [&](uint32_t next) { return next == i || classes[next] == GuideClass::None; })) {
                        ++frame;
                        if (classes[i] == GuideClass::Water) {
                            ++wetFrame;
                            ++frameDepths[field.depth[i]];
                        }
                    }
                }
                shape.islands = 5 * wetFrame >= 3 * frame;
                if (shape.islands) {
                    std::array<uint32_t, maxDepth + 1> ridgeDepths {};
                    uint32_t ridges = 0;
                    for (uint32_t i = 0; i < classes.size(); ++i) {
                        const auto depth = field.depth[i];
                        if (medium(classes[i]) == GuideClass::Land && depth > 1 && depth < maxDepth
                            && std::ranges::all_of(neighbours(i, w, h), [&](uint32_t next) { return field.depth[next] <= depth; })) {
                            ++ridges;
                            ++ridgeDepths[depth];
                        }
                    }
                    // Measure the narrow end of the inland ridges, ignoring pointed one-tile tips.
                    uint32_t ridge = 1;
                    for (uint32_t tally = 0; tally * 4 < ridges;) {
                        tally += ridgeDepths[++ridge];
                    }
                    shape.minLandWidth = 2 * ridge - 1;
                    shape.landArea = patchAreas(classes, w, h, GuideClass::Land, true, field.queue).typical;
                    // Use the shallow quartile of the sea frame so deep corners do not set the margin.
                    uint32_t tally = 0;
                    while (tally * 4 < wetFrame) {
                        tally += frameDepths[++shape.seaMargin];
                    }
                }
            }
            if (shape.rockShare >= 200 && rock < land) {
                std::array<uint32_t, depthBins> landBins {}, rockBins {};
                for (size_t i = 0; i < classes.size(); ++i) {
                    if (medium(classes[i]) == GuideClass::Land) {
                        const auto b = depthBin(field.depth[i]);
                        ++landBins[b];
                        rockBins[b] += classes[i] == GuideClass::Rock;
                    }
                }
                for (size_t b = 0; b < depthBins; ++b) {
                    shape.rockByDepth[b] = landBins[b] ? fraction(rockBins[b], landBins[b]) : shape.rockShare;
                }
                field.compute(classes, w, h, false);
                shape.rockDepth = histogram(classes, field, GuideClass::Rock, 1, false);
                shape.rock
                    = shape.rockDepth[4] + shape.rockDepth[5] > 200 && shape.rockDepth[3] + shape.rockDepth[4] + shape.rockDepth[5] > 500;
                if (shape.rock) {
                    shape.rockArea = patchAreas(classes, w, h, GuideClass::Rock, false, field.queue).typical;
                }
            }
            return shape;
        }

        uint16_t noise(uint64_t seed, uint64_t stream, uint32_t x, uint32_t y, uint32_t step)
        {
            uint32_t octaves = 1;
            while (octaves < 6 && (step >> octaves) >= 4) {
                ++octaves;
            }
            return fractalNoise(seed, stream, x, y, step, octaves);
        }

        constexpr uint32_t zoneBins = 8;
        constexpr std::array landZones {GuideClass::Land, GuideClass::Rock, GuideClass::Grass, GuideClass::Dirt, GuideClass::Shore};

        uint32_t integerRoot(uint64_t value)
        {
            uint64_t low = 0, high = uint64_t(1) << 32;
            while (high - low > 1) {
                const auto mid = (low + high) / 2;
                (mid * mid <= value ? low : high) = mid;
            }
            return uint32_t(low);
        }

        uint32_t islandRadius(std::span<const GuideClass> classes, const DepthField& field)
        {
            uint32_t radius = 0;
            for (const auto i : field.queue) {
                if (medium(classes[i]) == GuideClass::Land) {
                    radius = std::max(radius, uint32_t(field.depth[i]));
                }
            }
            return radius;
        }

        bool zoneIsland(
            const Exemplar& sample, std::span<GuideClass> classes, uint32_t w, uint32_t h, uint64_t seed, DepthField& field,
            std::stop_token stop
        )
        {
            // Keep the full four-way distance to water for the radius, even on large maps.
            constexpr auto unlimited = std::numeric_limits<uint16_t>::max();
            const auto band = [](uint32_t depth, uint32_t radius) { return std::min(zoneBins - 1, (depth - 1) * zoneBins / radius); };
            const auto zoneIndex = [](GuideClass kind) { return size_t(std::ranges::find(landZones, kind) - landZones.begin()); };
            std::vector<GuideClass> source(sample.cells.size()), labels(sample.labels.size() + 1);
            for (size_t i = 0; i < sample.labels.size(); ++i) {
                labels[i + 1] = exemplarZoneClass(sample.grounds[sample.labels[i].ground - 1].naturalClass);
            }
            std::ranges::transform(sample.cells, source.begin(), [&](uint16_t cell) { return labels[cell]; });
            field.compute(source, sample.width, sample.height, true, unlimited);
            const auto sampleRadius = islandRadius(source, field);
            if (!sampleRadius || stop.stop_requested()) {
                return false;
            }
            struct Zone {
                GuideClass kind;
                std::array<uint32_t, zoneBins> counts {};
                PatchAreas areas;
                uint32_t total = 0, scale = 8;
                int32_t biasX = 0, biasY = 0;
            };
            std::array<Zone, landZones.size()> zones {};
            std::array<uint32_t, zoneBins> bandCounts {};
            std::array<int64_t, landZones.size()> xSum {}, ySum {};
            int64_t landX = 0, landY = 0;
            uint32_t sourceLand = 0;
            uint32_t dirtBesideGrass = 0, eligibleBesideGrass = 0, eligible = 0;
            uint32_t rockEdges = 0, rockBends = 0;
            for (size_t k = 0; k < zones.size(); ++k) {
                zones[k].kind = landZones[k];
            }
            for (const auto i : field.queue) {
                if (medium(source[i]) != GuideClass::Land) {
                    continue;
                }
                const auto k = zoneIndex(source[i]);
                const auto b = band(field.depth[i], sampleRadius);
                ++zones[k].counts[b];
                ++zones[k].total;
                ++bandCounts[b];
                ++sourceLand;
                landX += i % sample.width;
                landY += i / sample.width;
                xSum[k] += i % sample.width;
                ySum[k] += i / sample.width;
                const auto adjacent = neighbours(i, sample.width, sample.height);
                const auto beside = [&](GuideClass kind) {
                    return std::ranges::any_of(adjacent, [&](uint32_t next) { return next != i && source[next] == kind; });
                };
                if (source[i] == GuideClass::Dirt) {
                    dirtBesideGrass += beside(GuideClass::Grass);
                } else if (source[i] != GuideClass::Grass && source[i] != GuideClass::Rock) {
                    ++eligible;
                    eligibleBesideGrass += beside(GuideClass::Grass);
                } else if (source[i] == GuideClass::Rock) {
                    const auto inlandEdge
                        = [&](uint32_t next) { return medium(source[next]) == GuideClass::Land && source[next] != GuideClass::Rock; };
                    const bool horizontal = inlandEdge(adjacent[0]) || inlandEdge(adjacent[1]);
                    const bool vertical = inlandEdge(adjacent[2]) || inlandEdge(adjacent[3]);
                    rockEdges += horizontal || vertical;
                    rockBends += horizontal && vertical;
                }
            }
            if (std::ranges::count_if(zones, [](const Zone& zone) { return zone.total > 0; }) < 2) {
                return false;
            }
            const auto observed = fraction(dirtBesideGrass, zones[zoneIndex(GuideClass::Dirt)].total);
            const auto background = fraction(eligibleBesideGrass, eligible);
            const auto lift = observed - background;
            const auto affinity = lift * one / std::max(1, lift >= 0 ? one - background : background);
            const auto grassWeight = std::abs(affinity);
            const auto roughness = fraction(rockBends, rockEdges);
            for (size_t k = 0; k < zones.size(); ++k) {
                auto& zone = zones[k];
                if (!zone.total) {
                    continue;
                }
                zone.areas = patchAreas(source, sample.width, sample.height, zone.kind, false, field.queue);
                if (zone.kind == GuideClass::Rock) {
                    // Offset from the land centroid, in units of sample extent. A central
                    // massif or several evenly distributed massifs add little or no bias.
                    const auto bias = [&](int64_t sum, int64_t center, uint32_t extent) {
                        return int32_t(2 * 65536 * (sum * sourceLand - center * zone.total) / (int64_t(sourceLand) * zone.total * extent));
                    };
                    zone.biasX = bias(xSum[k], landX, sample.width);
                    zone.biasY = bias(ySum[k], landY, sample.height);
                }
            }
            // Allocate smaller zones before the dominant one so they can follow their own field.
            std::ranges::sort(zones, [](const Zone& a, const Zone& b) { return std::pair(a.total, a.kind) < std::pair(b.total, b.kind); });
            std::array<size_t, zoneBins> measuredBands {};
            for (size_t b = 0; b < zoneBins; ++b) {
                // Narrow samples can skip normalized bands entirely. Borrow the nearest measured band.
                size_t measured = b;
                for (size_t offset = 1; !bandCounts[measured]; ++offset) {
                    measured = b >= offset && bandCounts[b - offset] ? b - offset : std::min(b + offset, size_t(zoneBins - 1));
                }
                measuredBands[b] = measured;
            }
            const auto& grass = *std::ranges::find(zones, GuideClass::Grass, &Zone::kind);
            const auto& rock = *std::ranges::find(zones, GuideClass::Rock, &Zone::kind);
            constexpr uint64_t zoneStream = 0x7a6f6e65ULL;
            const auto assign = [&](std::span<GuideClass> output, uint32_t width, uint32_t height) {
                field.compute(output, width, height, true, unlimited);
                const auto radius = islandRadius(output, field);
                if (!radius || stop.stop_requested()) {
                    return 0u;
                }
                const auto land = uint32_t(std::ranges::count(output, GuideClass::Land));
                const auto stepFor = [&](const Zone& zone) {
                    // The fitted fields express component shares of the whole island. The
                    // remaining fields keep their tile-scale detail as the canvas grows.
                    const bool fitted = zone.kind == GuideClass::Grass || zone.kind == GuideClass::Rock;
                    const auto area = uint64_t(zone.areas.typical) * (fitted ? land : std::min(land, sourceLand)) / sourceLand;
                    return std::max(4u, integerRoot(area) * zone.scale / 4);
                };
                const auto grassStep = stepFor(grass);
                const auto warpStep = std::max(4u, integerRoot(uint64_t(rock.areas.typical) * land / sourceLand));
                const auto warpedBand = [&](uint32_t i) {
                    const auto depth = uint32_t(field.depth[i]);
                    // Scale deflection to a typical rock clump and taper it to zero at the shore.
                    const auto amplitude = int32_t(std::min(depth - 1, uint32_t(warpStep * roughness / one)));
                    const auto wave = int32_t(noise(seed, rockStream + 1, i % width, i / width, warpStep)) - 32768;
                    return band(uint32_t(int32_t(depth) + wave * amplitude / 32768), radius);
                };
                using RankedCell = std::pair<int32_t, uint32_t>;
                std::vector<RankedCell> ranked;
                ranked.reserve(land);
                std::array<size_t, zoneBins + 1> offsets {};
                for (const auto i : field.queue) {
                    if (output[i] == GuideClass::Land) {
                        const auto b = roughness ? warpedBand(i) : band(field.depth[i], radius);
                        ranked.emplace_back(int32_t(b), i);
                        ++offsets[b + 1];
                    }
                }
                for (size_t b = 1; b < offsets.size(); ++b) {
                    offsets[b] += offsets[b - 1];
                }
                auto write = offsets;
                for (size_t b = 0; b < zoneBins; ++b) {
                    while (write[b] < offsets[b + 1]) {
                        auto& entry = ranked[write[b]];
                        const auto bucket = size_t(entry.first);
                        if (bucket == b) {
                            ++write[b];
                        } else {
                            std::swap(entry, ranked[write[bucket]++]);
                        }
                    }
                }
                for (size_t b = 0; b < zoneBins; ++b) {
                    auto remaining = std::span(ranked).subspan(offsets[b], offsets[b + 1] - offsets[b]);
                    const auto measured = measuredBands[b];
                    const size_t total = remaining.size();
                    size_t cumulative = 0, assigned = 0;
                    for (const auto& zone : zones) {
                        if (stop.stop_requested()) {
                            return 0u;
                        }
                        cumulative += zone.counts[measured];
                        const auto target = (cumulative * total + bandCounts[measured] / 2) / bandCounts[measured];
                        const auto take = target - assigned;
                        if (!take) {
                            continue;
                        }
                        assigned = target;
                        if (take != remaining.size()) {
                            const auto step = stepFor(zone);
                            for (auto& [score, i] : remaining) {
                                const auto x = i % width, y = i / width;
                                const auto directional = int64_t(zone.biasX) * x / width + int64_t(zone.biasY) * y / height;
                                int32_t value = fractalNoise(seed, zoneStream + uint8_t(zone.kind), x, y, step, 3);
                                if (zone.kind == GuideClass::Dirt && affinity) {
                                    const auto shared = int32_t(fractalNoise(seed, zoneStream + uint8_t(grass.kind), x, y, grassStep, 3));
                                    // The shared field favours the learned habitat while the tile-scale field still breaks up dirt clumps.
                                    value = (value * one + (affinity > 0 ? shared : 65535 - shared) * grassWeight) / (one + grassWeight);
                                }
                                score = -int32_t(value + directional);
                            }
                            std::ranges::nth_element(remaining, remaining.begin() + take);
                        }
                        for (const auto& [score, i] : remaining.first(take)) {
                            output[i] = zone.kind;
                        }
                        remaining = remaining.subspan(take);
                    }
                }
                return land;
            };

            // Fit both clump statistics on a bounded raster. The selected spatial scale is then
            // expressed in output tiles using the ratio of output land area to sample land area.
            const auto divisor = std::max({maxZoneFitSide, w, h});
            const auto fitW = std::max(1u, w * maxZoneFitSide / divisor), fitH = std::max(1u, h * maxZoneFitSide / divisor);
            std::vector<GuideClass> fitCoast(size_t(fitW) * fitH), fit(fitCoast.size());
            for (uint32_t y = 0; y < fitH; ++y) {
                for (uint32_t x = 0; x < fitW; ++x) {
                    fitCoast[size_t(y) * fitW + x] = classes[size_t(y * h / fitH) * w + x * w / fitW];
                }
            }
            for (auto& zone : zones) {
                if (zone.areas.typical <= 1 || (zone.kind != GuideClass::Grass && zone.kind != GuideClass::Rock)) {
                    continue;
                }
                int32_t bestError = std::numeric_limits<int32_t>::max();
                uint32_t bestScale = zone.scale;
                for (const uint32_t scale : {8u, 3u, 4u, 6u, 10u, 14u, 20u, 28u}) {
                    if (stop.stop_requested()) {
                        return false;
                    }
                    zone.scale = scale;
                    fit = fitCoast;
                    const auto land = assign(fit, fitW, fitH);
                    if (!land) {
                        break;
                    }
                    const auto areas = patchAreas(fit, fitW, fitH, zone.kind, false, field.queue);
                    const auto error = areaError(fraction(areas.typical, land), fraction(zone.areas.typical, sourceLand))
                        + areaError(fraction(areas.largest, areas.total), fraction(zone.areas.largest, zone.areas.total));
                    if (error < bestError) {
                        bestError = error;
                        bestScale = scale;
                    }
                }
                zone.scale = bestScale;
            }
            return assign(classes, w, h) != 0;
        }

        uint16_t islands(uint64_t seed, uint32_t x, uint32_t y, uint32_t step, uint32_t channelWidth)
        {
            const int32_t s = int32_t(step);
            const auto displacement = [&](uint64_t stream) {
                const auto broad = int32_t(fractalNoise(seed, stream, x, y, step, 3)) - 32768;
                const auto local = int32_t(fractalNoise(seed, stream + 1, x, y, step / 3, 2)) - 32768;
                return (3 * broad + local) * s / (2 * 65536);
            };
            const int64_t wx = int64_t(x) + displacement(landStream + 11);
            const int64_t wy = int64_t(y) + displacement(landStream + 13);
            const auto latticeCell = [s](int64_t v) { return v >= 0 ? v / s : (v + 1) / s - 1; };
            const auto cx = latticeCell(wx), cy = latticeCell(wy);
            constexpr int32_t far = std::numeric_limits<int32_t>::max();
            int32_t first = far, second = far, firstLength = 0, secondLength = 0, radiusScale = 0;
            // Jitter through most of each lattice cell. The second ring can still contain a competing site.
            for (int dy = -2; dy <= 2; ++dy) {
                for (int dx = -2; dx <= 2; ++dx) {
                    const auto lattice = surfaceLattice(seed, landStream, uint32_t(cx + dx), uint32_t(cy + dy));
                    const int32_t sx = std::abs(int32_t((cx + dx) * s - wx) + s / 16 + (lattice & 255) * 7 * s / 2048);
                    const int32_t sy = std::abs(int32_t((cy + dy) * s - wy) + s / 16 + (lattice >> 8) * 7 * s / 2048);
                    const int32_t distance = sx * sx + sy * sy;
                    if (distance < second) {
                        const int32_t length = std::max(sx, sy) + 3 * std::min(sx, sy) / 8;
                        if (distance < first) {
                            second = first;
                            secondLength = firstLength;
                            first = distance;
                            firstLength = length;
                            radiusScale = 7 + (lattice & 3);
                        } else {
                            second = distance;
                            secondLength = length;
                        }
                    }
                }
            }
            const auto difference = second - first;
            const auto lengths = firstLength + secondLength;
            if (difference <= int32_t(channelWidth) * lengths) {
                return 0; // Reserve water at a site boundary even when a local threshold is needed.
            }
            const auto edge = std::min<int64_t>(65535, int64_t(difference) * 91749 / (s * lengths));
            // Blend the distance from the cell edge with a round, variable-radius island.
            const auto radial = std::max<int64_t>(0, 65535 - int64_t(first) * radiusScale * 65535 / (8 * s * s));
            return uint16_t(std::max<int64_t>(1, (edge + 2 * radial) / 3));
        }

        int32_t histogramError(const Histogram& a, const Histogram& b)
        {
            int32_t error = 0;
            for (size_t i = 0; i < a.size(); ++i) {
                error += std::abs(a[i] - b[i]);
            }
            return error;
        }

        template <typename T>
        T threshold(std::vector<T>& values, int32_t share)
        {
            const size_t k = std::min(values.size() - 1, size_t(uint64_t(values.size()) * (one - share) / one));
            std::ranges::nth_element(values, values.begin() + k);
            return values[k];
        }

        struct IslandCoast {
            static constexpr uint32_t noiseSpan = 1536;
            double marginShare;
            double rounding;
            double warp;
            uint32_t noiseStep;

            uint32_t marginFor(uint32_t side, int32_t landShare) const
            {
                if (side < 3) {
                    return 0;
                }
                const auto minimum = std::clamp(side / 32, 1u, 4u);
                const auto affordable = uint32_t((1 - std::sqrt(double(landShare) / one)) * side / 2);
                return std::clamp(std::max(minimum, uint32_t(marginShare * side)), 1u, std::clamp(affordable, 1u, (side - 1) / 2));
            }

            void fill(std::span<GuideClass> classes, uint32_t w, uint32_t h, uint64_t seed, int32_t landShare, std::stop_token stop) const
            {
                const uint32_t mx = marginFor(w, landShare), my = marginFor(h, landShare);
                const uint32_t innerW = w - 2 * mx, innerH = h - 2 * my;
                std::vector<uint16_t> values(size_t(innerW) * innerH);
                for (uint32_t y = 0; y < innerH && !stop.stop_requested(); ++y) {
                    const double v = (2.0 * y + 1) / innerH - 1;
                    const auto ny = (2 * uint64_t(y) + 1) * noiseSpan / (2 * innerH);
                    for (uint32_t x = 0; x < innerW; ++x) {
                        const double u = (2.0 * x + 1) / innerW - 1;
                        const auto nx = (2 * uint64_t(x) + 1) * noiseSpan / (2 * innerW);
                        const auto displacement = [&](uint64_t stream) {
                            return warp * (int32_t(noise(seed, stream, uint32_t(nx), uint32_t(ny), noiseStep)) - 32768) / 32768;
                        };
                        // Taper the domain warp at the sea margin so the coast bends smoothly there.
                        const double a = u + (1 - u * u) * displacement(landStream + 11);
                        const double b = v + (1 - v * v) * displacement(landStream + 13);
                        const double radius = a * a + b * b - rounding * a * a * b * b;
                        values[size_t(y) * innerW + x] = uint16_t(std::clamp(65535 * (1 - radius / 2), 0.0, 65535.0));
                    }
                }
                if (stop.stop_requested()) {
                    return;
                }

                // Fit the land share after domain warp and before giving the quilt a soft shoreline.
                const size_t target = std::clamp<size_t>(classes.size() * landShare / one, 1, values.size());
                auto sorted = values;
                auto pivot = sorted.end() - target;
                std::ranges::nth_element(sorted, pivot);
                const auto cut = *pivot;
                size_t ties = target - size_t(std::ranges::count_if(values, [cut](uint16_t value) { return value > cut; }));
                std::ranges::fill(classes, GuideClass::Water);
                for (uint32_t y = 0; y < innerH; ++y) {
                    for (uint32_t x = 0; x < innerW; ++x) {
                        const auto value = values[size_t(y) * innerW + x];
                        const bool takeTie = value == cut && ties;
                        ties -= takeTie;
                        if (value > cut || takeTie) {
                            classes[size_t(y + my) * w + x + mx] = GuideClass::Land;
                        }
                    }
                }
            }
        };

        IslandCoast calibrateIsland(const SampleShape& shape, uint64_t seed, std::stop_token stop)
        {
            const auto sampleSide = uint32_t(std::sqrt(shape.occupiedArea));
            const auto side = std::min(sampleSide, maxCoastProbeSide);
            std::vector<GuideClass> probe(size_t(side) * side);
            DepthField field;
            const double share = double(shape.landShare) / one;
            // Leave room for a rounded island even when the sample has a narrow or incomplete sea ring.
            const double margin = std::min(double(shape.seaMargin) / sampleSide, (1 - std::sqrt(share)) / 5);
            const double interior = 1 - 2 * margin;
            const double rounding = std::clamp((share / (interior * interior) - 0.63) * 2.5, 0.0, 1.0);
            IslandCoast best {margin, rounding, 0.05, IslandCoast::noiseSpan / 4};
            int32_t bestError = std::numeric_limits<int32_t>::max();
            for (const uint32_t periods : {4u, 6u, 8u}) {
                for (const double warp : {0.05, 0.16, 0.27, 0.38}) {
                    if (stop.stop_requested()) {
                        return best;
                    }
                    const IslandCoast candidate {margin, rounding, warp, IslandCoast::noiseSpan / periods};
                    candidate.fill(probe, side, side, seed, shape.landShare, stop);
                    field.compute(probe, side, side, true);
                    // Compare at sample scale, treating all depth beyond the near-coast band alike.
                    const auto error = [&](GuideClass kind, const Histogram& target) {
                        auto depths = histogram(probe, field, kind, sampleSide, true, side);
                        depths[4] += depths[5];
                        depths[5] = 0;
                        return histogramError(depths, {target[0], target[1], target[2], target[3], target[4] + target[5], 0});
                    };
                    const auto total = error(GuideClass::Land, shape.landDepth) + error(GuideClass::Water, shape.waterDepth);
                    if (total < bestError) {
                        bestError = total;
                        best = candidate;
                    }
                }
            }
            return best;
        }

        struct CalibratedLayer {
            uint32_t step = 0;
            uint16_t cut = 0;
        };

        template <typename Field, typename Score>
        CalibratedLayer calibrate(
            int32_t share, Field field, Score score, std::stop_token stop,
            std::span<const uint32_t> steps = std::array {12u, 16u, 24u, 32u, 48u, 64u, 96u, 128u, 192u}
        )
        {
            CalibratedLayer best;
            int32_t bestError = std::numeric_limits<int32_t>::max();
            std::vector<uint16_t> values(probeCells), sorted(probeCells);
            for (const uint32_t step : steps) {
                if (stop.stop_requested()) {
                    break;
                }
                const auto stride = step / 12;
                for (uint32_t y = 0; y < probeSide; ++y) {
                    for (uint32_t x = 0; x < probeSide; ++x) {
                        values[y * probeSide + x] = field(x * stride, y * stride, step);
                    }
                }
                sorted = values;
                const auto cut = threshold(sorted, share);
                const auto error = score(values, cut, stride);
                if (error < bestError) {
                    bestError = error;
                    best = {step, cut};
                }
            }
            return best;
        }
    } // namespace

    GuideClass exemplarGuideClass(uint8_t naturalClass)
    {
        switch (StyleKind(naturalClass)) {
            case StyleKind::Water:
                return GuideClass::Water;
            case StyleKind::Rock:
                return GuideClass::Rock;
            default:
                return GuideClass::Land;
        }
    }

    GuideClass exemplarZoneClass(uint8_t naturalClass)
    {
        switch (StyleKind(naturalClass)) {
            case StyleKind::Grass:
                return GuideClass::Grass;
            case StyleKind::Dirt:
                return GuideClass::Dirt;
            case StyleKind::Shore:
                return GuideClass::Shore;
            default:
                return exemplarGuideClass(naturalClass);
        }
    }

    ExemplarGuide
    buildExemplarGuide(const Exemplar& sample, const GenerationRegion& region, uint64_t seed, std::stop_token stop, bool archipelago)
    {
        const auto shape = analyze(sample);
        if ((!shape.water && !shape.rock) || stop.stop_requested()) {
            return {};
        }

        std::vector<GuideClass> probe(probeCells);
        DepthField field;
        // A single island is framed by its own region. Only the tiled fields can agree across adjacent crops.
        const bool singleIsland = shape.islands && !archipelago;
        const bool multipleIslands = shape.islands && archipelago;
        std::optional<IslandCoast> coast;
        const auto land = [&](uint32_t x, uint32_t y, uint32_t step) {
            return multipleIslands ? islands(seed, x, y, step, std::max(2u, shape.minLandWidth)) : noise(seed, landStream, x, y, step);
        };
        const auto rock = [&](uint32_t x, uint32_t y, uint32_t step) { return noise(seed, rockStream, x, y, step); };
        CalibratedLayer landLayer, rockLayer;
        if (singleIsland) {
            coast = calibrateIsland(shape, seed, stop);
        } else if (shape.water) {
            constexpr std::array defaultSteps {12u, 16u, 24u, 32u, 48u, 64u, 96u, 128u, 192u};
            // Infer the area per site from the sample's typical island area and land fraction.
            const auto spacing = std::max(16u, integerRoot(uint64_t(shape.landArea) * one / std::max(1, shape.landShare)));
            const std::array islandSteps {3 * spacing / 4, spacing, 5 * spacing / 4, 3 * spacing / 2};
            landLayer = calibrate(
                shape.landShare, land,
                [&](std::span<const uint16_t> values, uint16_t cut, uint32_t stride) {
                    if (multipleIslands) {
                        cut = std::max<uint16_t>(1, cut);
                    }
                    std::ranges::transform(values, probe.begin(), [cut](uint16_t v) {
                        return v >= cut ? GuideClass::Land : GuideClass::Water;
                    });
                    field.compute(probe, probeSide, probeSide, true);
                    const auto landError = histogramError(histogram(probe, field, GuideClass::Land, stride, true), shape.landDepth);
                    if (multipleIslands) {
                        const auto areas = patchAreas(probe, probeSide, probeSide, GuideClass::Land, true, field.queue);
                        return landError + 3 * areaError(areas.typical * stride * stride, shape.landArea)
                            + 3 * std::abs(fraction(areas.total, probe.size()) - shape.landShare);
                    }
                    const auto waterError = histogramError(histogram(probe, field, GuideClass::Water, stride, true), shape.waterDepth);
                    return landError + 3 * waterError;
                },
                stop, multipleIslands ? std::span<const uint32_t>(islandSteps) : std::span<const uint32_t>(defaultSteps)
            );
            if (multipleIslands) {
                landLayer.cut = std::max<uint16_t>(1, landLayer.cut);
            }
        }
        std::array<int32_t, depthBins> rockBias {};
        int32_t rockCut = 0;
        if (shape.rock && !stop.stop_requested()) {
            rockLayer = calibrate(
                shape.rockShare, rock,
                [&](std::span<const uint16_t> values, uint16_t cut, uint32_t stride) {
                    std::ranges::transform(values, probe.begin(), [cut](uint16_t v) {
                        return v >= cut ? GuideClass::Rock : GuideClass::Land;
                    });
                    field.compute(probe, probeSide, probeSide, false);
                    const auto area = patchAreas(probe, probeSide, probeSide, GuideClass::Rock, false, field.queue).typical;
                    return histogramError(histogram(probe, field, GuideClass::Rock, stride, false), shape.rockDepth)
                        + 2 * areaError(area * stride * stride, shape.rockArea);
                },
                stop
            );
            if (stop.stop_requested()) {
                return {};
            }
            const auto stride = std::max(landLayer.step, rockLayer.step) / 12;
            if (coast) {
                // Scale the massifs with this island so a large landmass can still hold coherent rock regions.
                const auto scale = std::sqrt(double(region.width) * region.height / shape.occupiedArea);
                rockLayer.step = std::max(12u, uint32_t(rockLayer.step * scale));
                coast->fill(probe, probeSide, probeSide, seed, shape.landShare, stop);
            } else {
                for (uint32_t y = 0; y < probeSide; ++y) {
                    for (uint32_t x = 0; x < probeSide; ++x) {
                        probe[y * probeSide + x] = !shape.water || land(x * stride, y * stride, landLayer.step) >= landLayer.cut
                            ? GuideClass::Land
                            : GuideClass::Water;
                    }
                }
            }
            field.compute(probe, probeSide, probeSide, true);
            for (size_t b = 0; b < rockBias.size(); ++b) {
                const auto share = shape.rockByDepth[b];
                // Bounded relative difference, with zero bias at the overall rock share.
                rockBias[b] = 16000 * (share - shape.rockShare) / (share + shape.rockShare);
            }
            std::vector<int32_t> scores;
            scores.reserve(probeCells);
            for (uint32_t i = 0; i < probe.size(); ++i) {
                if (probe[i] == GuideClass::Land) {
                    const auto x = coast ? uint32_t(region.x) + i % probeSide * region.width / probeSide : i % probeSide * stride;
                    const auto y = coast ? uint32_t(region.y) + i / probeSide * region.height / probeSide : i / probeSide * stride;
                    const auto depth = coast ? field.depth[i] * std::min(region.width, region.height) / probeSide : field.depth[i] * stride;
                    scores.push_back(rock(x, y, rockLayer.step) + rockBias[depthBin(depth)]);
                }
            }
            rockCut = scores.empty() ? rockLayer.cut : threshold(scores, shape.rockShare);
        }
        if (stop.stop_requested()) {
            return {};
        }

        // Small canvases may sit wholly on one side of the global threshold. Give them a local
        // threshold when they would otherwise be nearly uniform. Larger canvases use a halo so
        // depth bands, including the rock bias, agree across independently generated crops.
        const bool small = 2 * std::min(region.width, region.height) < 3 * std::max(landLayer.step, rockLayer.step);
        const uint32_t halo = singleIsland || small ? 0 : depthHalo;
        const uint32_t xPad = std::min(uint32_t(region.x), halo), yPad = std::min(uint32_t(region.y), halo);
        const uint32_t x0 = uint32_t(region.x) - xPad, y0 = uint32_t(region.y) - yPad;
        const uint32_t w = region.width + xPad + halo, h = region.height + yPad + halo;
        const size_t size = size_t(w) * h;
        std::vector<GuideClass> classes(size, GuideClass::Land);
        ExemplarGuide guide;
        if (multipleIslands) {
            guide.seaChannels.resize(size_t(region.width) * region.height);
        }
        if (coast) {
            coast->fill(classes, w, h, seed, shape.landShare, stop);
            if (stop.stop_requested()) {
                return {};
            }
        } else if (shape.water) {
            std::vector<uint16_t> local;
            if (small) {
                local.resize(size);
            }
            uint32_t dry = 0;
            for (uint32_t y = 0; y < h; ++y) {
                if (stop.stop_requested()) {
                    return {};
                }
                for (uint32_t x = 0; x < w; ++x) {
                    const auto i = size_t(y) * w + x;
                    const auto value = land(x0 + x, y0 + y, landLayer.step);
                    if (small) {
                        local[i] = value;
                    }
                    if (multipleIslands && value == 0 && x >= xPad && x - xPad < region.width && y >= yPad && y - yPad < region.height) {
                        guide.seaChannels[size_t(y - yPad) * region.width + x - xPad] = 1;
                    }
                    classes[i] = value >= landLayer.cut ? GuideClass::Land : GuideClass::Water;
                    dry += classes[i] == GuideClass::Land;
                }
            }
            if (small && size > 1 && std::min<size_t>(dry, size - dry) * 20 < size) {
                auto sorted = local;
                const size_t target = std::clamp<size_t>(size * std::clamp(shape.landShare, 500, 9500) / one, 1, size - 1);
                const auto count
                    = multipleIslands ? std::min(target, size_t(std::ranges::count_if(local, [](uint16_t v) { return v > 0; }))) : target;
                const auto pivot = sorted.begin() + (size - std::max<size_t>(1, count));
                std::ranges::nth_element(sorted, pivot);
                const auto cut = multipleIslands ? std::max<uint16_t>(1, *pivot) : *pivot;
                const auto strictlyAbove = std::ranges::count_if(local, [cut](uint16_t value) { return value > cut; });
                size_t ties = count - size_t(strictlyAbove);
                for (size_t i = 0; i < size; ++i) {
                    const bool takeTie = local[i] == cut && ties;
                    ties -= takeTie;
                    classes[i] = local[i] > cut || takeTie ? GuideClass::Land : GuideClass::Water;
                }
            }
        }
        const bool zoned = coast && zoneIsland(sample, classes, w, h, seed, field, stop);
        if (stop.stop_requested()) {
            return {};
        }
        if (shape.rock && !zoned) {
            field.compute(classes, w, h, true);
            for (uint32_t y = 0; y < h; ++y) {
                if (stop.stop_requested()) {
                    return {};
                }
                for (uint32_t x = 0; x < w; ++x) {
                    const auto i = size_t(y) * w + x;
                    if (classes[i] == GuideClass::Land
                        && rock(x0 + x, y0 + y, rockLayer.step) + rockBias[depthBin(field.depth[i])] >= rockCut) {
                        classes[i] = GuideClass::Rock;
                    }
                }
            }
        }
        field.compute(classes, w, h, false);
        guide.zonesLand = zoned;
        guide.guidesWater = shape.water;
        guide.guidesRock = shape.rock;
        if (coast) {
            guide.seaMarginX = coast->marginFor(w, shape.landShare);
            guide.seaMarginY = coast->marginFor(h, shape.landShare);
        }
        guide.classes.resize(size_t(region.width) * region.height);
        guide.depth.resize(guide.classes.size());
        for (uint32_t y = 0; y < region.height; ++y) {
            for (uint32_t x = 0; x < region.width; ++x) {
                const size_t src = size_t(y + yPad) * w + x + xPad, dst = size_t(y) * region.width + x;
                guide.classes[dst] = classes[src];
                guide.depth[dst] = uint8_t(std::min<uint16_t>(field.depth[src], maxWeight));
            }
        }
        return guide;
    }

    uint64_t exemplarGuideWorkingBytes(const Exemplar& sample, const GenerationRegion& region)
    {
        const uint64_t cells = uint64_t(region.width) * region.height;
        // The smallest candidate step is 12. Thinner regions always use the local path.
        const uint64_t padded = std::min(region.width, region.height) < 18
            ? cells
            : (uint64_t(region.width) + 2 * depthHalo) * (uint64_t(region.height) + 2 * depthHalo);
        const uint64_t summedAreas
            = (uint8_t(GuideClass::Count) - 1) * sizeof(uint32_t) * (uint64_t(sample.width) + 1) * (uint64_t(sample.height) + 1);
        const uint64_t analysis = 8 * sample.cells.size() + sample.labels.size() + 1;
        const uint64_t calibration = 16 * probeCells;
        // The coast probe keeps its field between trials, alongside the two threshold buffers and rock probe classes.
        const uint64_t coastCalibration = 11 * std::min<size_t>(sample.cells.size(), maxCoastProbeSide * maxCoastProbeSide) + probeCells;
        return std::max(
            {analysis, coastCalibration, calibration + 7 * padded + 3 * cells,
             15 * cells + 8 * sample.cells.size() + sample.labels.size() + 16 * maxZoneFitSide * maxZoneFitSide,
             summedAreas + 7 * cells + sample.grounds.size() + 1}
        );
    }
} // namespace rme::procedural
