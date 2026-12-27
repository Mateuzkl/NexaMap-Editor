// SPDX-License-Identifier: GPL-3.0-or-later
#include "procedural/core/exemplar.h"
#include "procedural/core/exemplar_guide.h"
#include "procedural/core/style_profile.h"

#include <algorithm>
#include <bit>
#include <charconv>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <map>
#include <numbers>
#include <queue>
#include <tuple>
#include <type_traits>
#include <unordered_set>
#include <utility>

namespace rme::procedural {
    namespace {
        bool validDimensions(uint16_t width, uint16_t height)
        {
            return width && height && width <= exemplarSide && height <= exemplarAtlasHeight && size_t(width) * height <= maxExemplarCells;
        }

        uint64_t mix(uint64_t value)
        {
            value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
            value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
            return value ^ (value >> 31);
        }

        uint64_t at(uint64_t seed, uint32_t x, uint32_t y, uint32_t z)
        {
            return mix(seed ^ mix((uint64_t(y) << 32) | x) ^ mix(z + 0x9e3779b97f4a7c15ULL));
        }

        // The eight-neighbour context counts similar ground. Sorting by it lets us keep the sample's
        // frequencies while preferentially assigning interior stacks to interiors and edge stacks to edges.
        struct DecorCell {
            uint16_t ground;
            uint8_t neighbours;
            uint32_t index;
            uint64_t order;
        };

        std::vector<DecorCell> decorOrder(
            std::span<const uint16_t> grounds, uint32_t width, uint32_t height, const GenerationRegion& region, uint64_t seed,
            std::stop_token stop
        )
        {
            std::vector<DecorCell> cells;
            cells.reserve(grounds.size());
            for (uint32_t y = 0; y < height && !stop.stop_requested(); ++y) {
                for (uint32_t x = 0; x < width; ++x) {
                    const uint32_t index = y * width + x;
                    const uint16_t ground = grounds[index];
                    if (!ground) {
                        continue;
                    }
                    uint8_t similar = 0;
                    for (int dy = -1; dy <= 1; ++dy) {
                        for (int dx = -1; dx <= 1; ++dx) {
                            const int nx = int(x) + dx, ny = int(y) + dy;
                            if ((dx || dy) && nx >= 0 && ny >= 0 && nx < int(width) && ny < int(height)) {
                                similar += grounds[size_t(ny) * width + size_t(nx)] == ground;
                            }
                        }
                    }
                    cells.push_back({ground, similar, index, at(seed, uint32_t(region.x) + x, uint32_t(region.y) + y, uint32_t(region.z))});
                }
            }
            if (!stop.stop_requested()) {
                std::ranges::sort(cells, [](const DecorCell& a, const DecorCell& b) {
                    return std::tie(a.ground, a.neighbours, a.order, a.index) < std::tie(b.ground, b.neighbours, b.order, b.index);
                });
            }
            return cells;
        }
        // Shift strips along long edges before matching the sampled cliff pieces. The
        // coarse staircase is left in place, and the total change in summit area is bounded.
        void refineSummit(
            std::vector<uint32_t>& summits, size_t first, size_t area, size_t minimum, size_t maximum, int& areaDelta,
            std::span<uint8_t> membership, std::span<const uint8_t> clearance, uint8_t edgeClearance, int width, int height,
            uint16_t ground, uint16_t mountain, uint64_t seed, ExampleGrid& result
        )
        {
            constexpr int longRun = 6, maxShift = 5, maxAreaDelta = 8;
            constexpr uint8_t original = 2, added = 3;
            const std::array sides {1, width, -1, -width};
            const auto top = [&](int i) { return result.grounds[i] == ground; };
            for (size_t j = first; j < summits.size(); ++j) {
                membership[summits[j]] = original;
            }
            const auto supported = [&](int i) {
                for (int y = -2; y <= 0; ++y) {
                    for (int x = -2; x <= 0; ++x) {
                        const int corner = i + y * width + x;
                        bool full = true;
                        for (int dy = 0; dy < 3 && full; ++dy) {
                            for (int dx = 0; dx < 3; ++dx) {
                                full &= top(corner + dy * width + dx);
                            }
                        }
                        if (full) {
                            return true;
                        }
                    }
                }
                return false;
            };
            const auto along = [&](int i, int direction) {
                const int x = i % width, y = i / width;
                const int room = direction == 1 ? width - 1 - x : direction == -1 ? x : direction == width ? height - 1 - y : y;
                for (int n = 1; n <= std::min(room, longRun); ++n) {
                    if (top(i + direction * n)) {
                        return n;
                    }
                }
                return longRun + 1;
            };
            const std::array ring {1, width + 1, width, width - 1, -1, -width - 1, -width, 1 - width};
            const auto connectedSides = [&](int i, bool plateau) {
                // In the 3x3 neighbourhood, only arcs with a cardinal neighbour
                // can be connected through the cell being changed.
                const auto matches = [&](size_t n) { return top(i + ring[n % ring.size()]) == plateau; };
                size_t first = 0;
                while (first < ring.size() && matches(first)) {
                    ++first;
                }
                bool hasSide = false;
                int arcs = 0;
                for (size_t n = first + 1; n < first + ring.size(); ++n) {
                    if (!matches(n)) {
                        hasSide = false;
                    } else if (n % 2 == 0 && !std::exchange(hasSide, true)) {
                        ++arcs;
                    }
                }
                return arcs <= 1;
            };
            struct Shift {
                int start, length, offset, count, normal, tangent, gain;
                bool outward;
                uint64_t order;
            };
            std::vector<Shift> candidates;
            for (int pass = 0; pass < 2; ++pass) {
                candidates.clear();
                for (size_t j = first; j < summits.size(); ++j) {
                    const int i = int(summits[j]);
                    if (!top(i)) {
                        continue;
                    }
                    for (size_t side = 0; side < sides.size(); ++side) {
                        const int normal = sides[side];
                        const int clockwise = sides[(side + 1) % sides.size()];
                        const auto onEdge = [&](int k) { return top(k) && !top(k + normal); };
                        if (!onEdge(i)) {
                            continue;
                        }
                        for (const int tangent : {clockwise, -clockwise}) {
                            if (onEdge(i - tangent)) {
                                continue;
                            }
                            int length = 1;
                            while (onEdge(i + length * tangent)) {
                                ++length;
                            }
                            if (length < longRun) {
                                continue;
                            }
                            const auto add = [&](int offset, int count, bool outward) {
                                const int tail = length - offset - count;
                                const int gain = length - (offset >= longRun ? offset : 0) - (tail >= longRun ? tail : 0) - (offset != 0);
                                const auto order = at(
                                    seed, uint32_t(i), uint32_t(side * 2 + (tangent == clockwise)),
                                    uint32_t(offset * 16 + count * 2 + outward)
                                );
                                candidates.push_back({i, length, offset, count, normal, tangent, gain, outward, order});
                            };
                            // Start at either end of the run and bevel a convex or concave corner.
                            const bool outward = top(i - tangent + normal);
                            if (outward || !top(i - tangent)) {
                                for (int count = 2; count <= std::min(maxShift, length - 2); ++count) {
                                    add(0, count, outward);
                                }
                            }
                            // A short bulge can split the middle of a run without cutting a narrow bay.
                            if (tangent == clockwise) {
                                for (const int count : {3, 4}) {
                                    for (int offset = 1; offset + count < length; ++offset) {
                                        add(offset, count, true);
                                    }
                                }
                            }
                        }
                    }
                }
                std::ranges::sort(candidates, [](const Shift& a, const Shift& b) {
                    return std::tie(a.gain, a.order) > std::tie(b.gain, b.order);
                });
                for (const auto& shift : candidates) {
                    const auto [start, length, offset, count, normal, tangent, gain, outward, order] = shift;
                    const int change = outward ? count : -count;
                    if (std::abs(areaDelta + change) > maxAreaDelta || area + change < minimum || area + change > maximum) {
                        continue;
                    }
                    bool fits = offset || (outward ? top(start - tangent + normal) : !top(start - tangent));
                    for (int n = 0; n < length && fits; ++n) {
                        const int i = start + n * tangent;
                        fits = top(i) && !top(i + normal);
                    }
                    const int edit = start + offset * tangent + (outward ? normal : 0);
                    for (int n = 0; n < count && fits; ++n) {
                        const int i = edit + n * tangent;
                        fits = top(i - normal);
                        if (!fits || !outward) {
                            continue;
                        }
                        fits = clearance[i] >= edgeClearance && !top(i + normal) && membership[i - normal] == original;
                        // Growth used an eight-tile separation. Check that bulges on two summits
                        // cannot reduce the gap to six tiles.
                        const int x = i % width, y = i / width;
                        for (int dy = std::max(-6, -y); dy <= std::min(6, height - 1 - y) && fits; ++dy) {
                            for (int dx = std::max(-6, -x); dx <= std::min(6, width - 1 - x) && fits; ++dx) {
                                const int k = i + dy * width + dx;
                                fits = !top(k) || membership[k] >= original;
                            }
                        }
                    }
                    if (!fits) {
                        continue;
                    }
                    int changed = 0;
                    while (changed < count) {
                        const int i = edit + changed * tangent;
                        if (!connectedSides(i, !outward)) {
                            break;
                        }
                        result.grounds[i] = outward ? ground : mountain;
                        ++changed;
                    }
                    fits = changed == count;
                    for (int n = 0; n < count && fits; ++n) {
                        const int i = edit + n * tangent;
                        if (outward) {
                            fits = supported(i) && std::ranges::none_of(sides, [&](int d) {
                                       const int gap = along(i, d);
                                       return gap > 1 && gap <= longRun;
                                   });
                        } else {
                            fits = along(i, 1) + along(i, -1) > longRun && along(i, width) + along(i, -width) > longRun;
                            for (int dy = -2; dy <= 2 && fits; ++dy) {
                                for (int dx = -2; dx <= 2 && fits; ++dx) {
                                    const int k = i + dy * width + dx;
                                    fits = !top(k) || supported(k);
                                }
                            }
                        }
                    }
                    if (!fits) {
                        for (int n = 0; n < changed; ++n) {
                            result.grounds[edit + n * tangent] = outward ? mountain : ground;
                        }
                        continue;
                    }
                    // Removed cells are still listed so their labels can be reset with the rest of the summit.
                    if (outward) {
                        for (int n = 0; n < count; ++n) {
                            const int i = edit + n * tangent;
                            if (membership[i] < original) {
                                membership[i] = added;
                                summits.push_back(i);
                            }
                        }
                    }
                    area += change;
                    areaDelta += change;
                }
            }
            for (size_t j = first; j < summits.size(); ++j) {
                membership[summits[j]] = 1;
            }
        }

        // A secondary rock ground surrounded by one massif can be rare in the quilt even when its
        // sampled patch is accepted: the next overlapping window can erase the whole contact.
        void placeRockPlateau(
            const Exemplar& sample, std::span<const uint16_t> source, uint16_t mountain, const GenerationRegion& region, uint64_t seed,
            std::stop_token stop, ExampleGrid& result, std::span<uint32_t> provenance, std::span<const uint16_t> baseLabel,
            std::span<const uint32_t> nextMember
        )
        {
            if (!mountain) {
                return;
            }
            const auto sw = int(sample.width), sh = int(sample.height);
            const auto width = int(region.width), height = int(region.height);
            constexpr std::array sides {std::pair {1, 0}, std::pair {0, 1}, std::pair {-1, 0}, std::pair {0, -1}};
            const auto step = [](uint32_t i, int dx, int dy, int w, int h) -> std::optional<uint32_t> {
                const int x = int(i % w) + dx, y = int(i / w) + dy;
                return x >= 0 && x < w && y >= 0 && y < h ? std::optional {uint32_t(y * w + x)} : std::nullopt;
            };
            const auto isSecondaryRock = [&](uint16_t ground) {
                return ground && ground != mountain && sample.grounds[ground - 1].naturalClass == uint8_t(StyleKind::Rock)
                    && !sample.grounds[ground - 1].walkway;
            };
            if (std::ranges::none_of(source, isSecondaryRock)) {
                return;
            }
            std::vector<uint8_t> inspected(source.size());
            std::vector<uint32_t> cells, plateau;
            for (uint32_t i = 0; i < source.size() && !stop.stop_requested(); ++i) {
                const auto ground = source[i];
                if (!isSecondaryRock(ground) || inspected[i]) {
                    continue;
                }
                cells.assign(1, i);
                inspected[i] = 1;
                bool enclosed = true, rim = false;
                for (size_t cursor = 0; cursor < cells.size(); ++cursor) {
                    const auto cell = cells[cursor];
                    for (int dy = -1; dy <= 1; ++dy) {
                        for (int dx = -1; dx <= 1; ++dx) {
                            if (!dx && !dy) {
                                continue;
                            }
                            const auto next = step(cell, dx, dy, sw, sh);
                            if (next && source[*next] == ground) {
                                if (!inspected[*next]) {
                                    inspected[*next] = 1;
                                    cells.push_back(*next);
                                }
                            } else if (next && source[*next] == mountain) {
                                rim |= (dx == 0 || dy == 0) && sample.labels[sample.cells[*next] - 1].manualBorder;
                            } else {
                                enclosed = false;
                            }
                        }
                    }
                }
                if (enclosed && rim && cells.size() > plateau.size()) {
                    plateau.swap(cells);
                }
            }
            if (plateau.empty() || stop.stop_requested()) {
                return;
            }

            const auto ground = source[plateau.front()];
            const size_t occupied = std::ranges::count_if(source, std::identity {});
            const size_t outputArea = std::ranges::count_if(result.grounds, std::identity {});
            const size_t wanted = (outputArea * uint64_t(plateau.size()) + occupied / 2) / occupied;
            uint64_t topX = 0, topY = 0;
            for (const auto i : plateau) {
                topX += i % sw;
                topY += i / sw;
            }
            const auto learnHost = [&](std::span<const uint16_t> terrain, int w, int h, uint32_t first, auto&& mark) {
                uint64_t sumX = 0, sumY = 0;
                cells.assign(1, first);
                mark(first);
                for (size_t pos = 0; pos < cells.size() && !stop.stop_requested(); ++pos) {
                    const auto i = cells[pos];
                    sumX += i % w;
                    sumY += i / w;
                    for (const auto [dx, dy] : sides) {
                        if (const auto j = step(i, dx, dy, w, h); j && (terrain[*j] == mountain || terrain[*j] == ground) && mark(*j)) {
                            cells.push_back(*j);
                        }
                    }
                }
                return std::pair {int(sumX / cells.size()), int(sumY / cells.size())};
            };
            std::ranges::fill(inspected, 0);
            const auto [sampleX, sampleY]
                = learnHost(source, sw, sh, plateau.front(), [&](uint32_t i) { return !std::exchange(inspected[i], 1); });
            const int offsetX = int(topX / plateau.size()) - sampleX;
            const int offsetY = int(topY / plateau.size()) - sampleY;

            // Some cliff sprites occupy a single tile and others are grouped with a neighbouring rock.
            // Learn the single-tile pieces from the summit outline, where a bare edge is directional too.
            constexpr std::array diagonals {std::pair {1, 1}, std::pair {-1, 1}, std::pair {-1, -1}, std::pair {1, -1}};
            const auto summitMask = [&](std::span<const uint16_t> terrain, uint32_t i, int w, int h) {
                unsigned mask = 0;
                for (size_t side = 0; side < sides.size(); ++side) {
                    const auto [dx, dy] = sides[side];
                    const auto [cx, cy] = diagonals[side];
                    if (const auto j = step(i, dx, dy, w, h); j && terrain[*j] == ground) {
                        mask |= 1u << side;
                    }
                    if (const auto j = step(i, cx, cy, w, h); j && terrain[*j] == ground) {
                        mask |= 1u << (side + 4);
                    }
                }
                return mask;
            };
            std::vector<uint32_t> rimGroups;
            std::map<std::pair<unsigned, uint16_t>, uint32_t> rimVotes;
            for (const auto i : plateau) {
                for (const auto [dx, dy] : sides) {
                    const auto j = *step(i, dx, dy, sw, sh);
                    if (source[j] != mountain) {
                        continue;
                    }
                    const auto label = sample.cells[j];
                    const auto& stack = sample.labels[label - 1];
                    if (!sample.groups.empty() && sample.groups[j]) {
                        if (stack.manualBorder) {
                            rimGroups.push_back(sample.groups[j]);
                        }
                    } else {
                        const auto mask = summitMask(source, j, sw, sh);
                        const auto piece = stack.manualBorder && stack.items[0] && !stack.items[1] ? label : uint16_t(0);
                        ++rimVotes[{mask, piece}];
                    }
                }
            }
            std::array<std::pair<uint16_t, uint32_t>, 256> rimPatterns {};
            for (const auto& [key, count] : rimVotes) {
                const auto [mask, label] = key;
                if (count > rimPatterns[mask].second) {
                    rimPatterns[mask] = {label, count};
                }
            }
            // Reuse a group only where the whole footprint's sampled ground neighbourhood still matches.
            std::ranges::sort(rimGroups);
            rimGroups.erase(std::ranges::unique(rimGroups).begin(), rimGroups.end());
            std::erase_if(rimGroups, [&](uint32_t root) {
                for (auto member = root; member; member = nextMember[member - 1]) {
                    if (source[member - 1] != mountain) {
                        return true;
                    }
                }
                return false;
            });
            const auto rimFits = [&](uint32_t root, int tx, int ty, bool quilted) {
                const int dx = tx - int((root - 1) % sw), dy = ty - int((root - 1) / sw);
                for (auto member = root; member; member = nextMember[member - 1]) {
                    const auto from = member - 1;
                    const int x = int(from % sw) + dx, y = int(from / sw) + dy;
                    if (x < 1 || x + 1 >= width || y < 1 || y + 1 >= height) {
                        return false;
                    }
                    const auto i = size_t(y) * width + x;
                    if (quilted ? provenance[i] != member : result.atomic[i]) {
                        return false;
                    }
                    for (int by = -1; by <= 1; ++by) {
                        for (int bx = -1; bx <= 1; ++bx) {
                            const auto neighbour = step(from, bx, by, sw, sh);
                            if (!neighbour || source[*neighbour] != result.grounds[(y + by) * width + x + bx]) {
                                return false;
                            }
                        }
                    }
                }
                return true;
            };
            // Quilt windows can leave disconnected slices of the learned summit. Return
            // those cells to the massif before growing the new summit. Other uses of the
            // same ground and tiles owned by complete object footprints keep their stacks.
            std::ranges::fill(inspected, 0);
            for (const auto i : plateau) {
                inspected[i] = 1;
            }
            size_t placed = 0;
            for (size_t i = 0; i < result.grounds.size(); ++i) {
                if (result.grounds[i] != ground) {
                    continue;
                }
                if (result.atomic[i] || (provenance[i] && !inspected[provenance[i] - 1])) {
                    ++placed;
                    continue;
                }
                result.grounds[i] = mountain;
                result.labels[i] = baseLabel[mountain];
                provenance[i] = 0;
            }

            // The quilt can preserve an atomic rim after later patches remove its plateau.
            // Remove its parts together before looking for room for new plateaus.
            if (!rimGroups.empty()) {
                for (uint32_t i = 0; i < provenance.size() && !stop.stop_requested(); ++i) {
                    const auto root = provenance[i];
                    if (!result.atomic[i] || !std::ranges::binary_search(rimGroups, root)
                        || rimFits(root, int(i % width), int(i / width), true)) {
                        continue;
                    }
                    for (auto member = root; member; member = nextMember[member - 1]) {
                        const int dx = int((member - 1) % sw) - int((root - 1) % sw);
                        const int dy = int((member - 1) / sw) - int((root - 1) / sw);
                        const auto j = step(i, dx, dy, width, height);
                        if (j && provenance[*j] == member && result.atomic[*j]) {
                            result.atomic[*j] = 0;
                            result.labels[*j] = baseLabel[result.grounds[*j]];
                            provenance[*j] = 0;
                        }
                    }
                }
            }
            if (placed >= wanted || stop.stop_requested()) {
                return;
            }
            const auto stampRim = [&](uint32_t root, int tx, int ty) {
                if (!rimFits(root, tx, ty, false)) {
                    return false;
                }
                const int dx = tx - int((root - 1) % sw), dy = ty - int((root - 1) / sw);
                for (auto member = root; member; member = nextMember[member - 1]) {
                    const auto from = member - 1;
                    const int x = int(from % sw) + dx, y = int(from / sw) + dy;
                    const size_t i = size_t(y) * width + x;
                    result.labels[i] = sample.cells[from];
                    result.atomic[i] = 1;
                    provenance[i] = 0;
                }
                return true;
            };
            // Reserve enough plain rock for the cliff sprites and the massif outline.
            // Two raster passes give Chebyshev clearance from non-rock, the frame and footprints.
            constexpr int blockStep = 2, blockSide = 3, blockArea = blockSide * blockSide;
            constexpr uint8_t edgeClearance = 5, summitClearance = 7;
            std::vector<uint8_t> clearance(result.grounds.size());
            for (int y = 1; y + 1 < height && !stop.stop_requested(); ++y) {
                for (int x = 1; x + 1 < width; ++x) {
                    const auto i = size_t(y) * width + x;
                    if (result.grounds[i] == mountain && !result.atomic[i]) {
                        clearance[i] = 1
                            + std::min(
                                           {clearance[i - 1], clearance[i - width - 1], clearance[i - width], clearance[i - width + 1],
                                            uint8_t(edgeClearance - 1)}
                            );
                    }
                }
            }
            for (int y = height - 2; y > 0 && !stop.stop_requested(); --y) {
                for (int x = width - 2; x > 0; --x) {
                    const auto i = size_t(y) * width + x;
                    clearance[i] = std::min(
                        clearance[i],
                        uint8_t(1 + std::min({clearance[i + 1], clearance[i + width - 1], clearance[i + width], clearance[i + width + 1]}))
                    );
                }
            }

            // Use the sample's principal axis to bias growth along its diagonal or straight run.
            const double meanX = double(topX) / plateau.size(), meanY = double(topY) / plateau.size();
            double xx = 0, yy = 0, xy = 0;
            for (const auto i : plateau) {
                const auto dx = i % sw - meanX, dy = i / sw - meanY;
                xx += dx * dx;
                yy += dy * dy;
                xy += dx * dy;
            }
            const double axis = std::atan2(2 * xy, xx - yy) / 2;
            const double angle
                = std::abs(axis) > 0.26 && std::abs(axis) < 1.31 ? std::lerp(axis, std::copysign(std::numbers::pi / 4, axis), 0.5) : axis;
            const double spread = std::hypot(xx - yy, 2 * xy);
            const double stretch = std::clamp(std::sqrt((xx + yy + spread) / std::max(1.0, xx + yy - spread)), 1.0, 3.5);

            const int blocksWide = (width - 1) / blockStep, blocksHigh = (height - 1) / blockStep;
            std::vector<uint8_t> available(size_t(blocksWide) * blocksHigh);
            const auto blockFits = [&](uint32_t j) {
                const int x = int(j % blocksWide) * blockStep, y = int(j / blocksWide) * blockStep;
                for (int dy = 0; dy < blockSide; ++dy) {
                    for (int dx = 0; dx < blockSide; ++dx) {
                        if (clearance[size_t(y + dy) * width + x + dx] < edgeClearance) {
                            return false;
                        }
                    }
                }
                return true;
            };
            struct Host {
                std::vector<uint32_t> starts;
                size_t next = 0;
            };
            std::vector<Host> hosts;
            std::vector<uint8_t> visited(result.grounds.size());
            const size_t minimum = std::max<size_t>(blockArea, plateau.size() / 6);
            const size_t maximum = std::max(minimum, 2 * plateau.size());
            for (uint32_t i = 0; i < result.grounds.size() && !stop.stop_requested(); ++i) {
                if (result.grounds[i] != mountain || visited[i]) {
                    continue;
                }
                const auto [mx, my]
                    = learnHost(result.grounds, width, height, i, [&](uint32_t j) { return !std::exchange(visited[j], 1); });
                if (cells.size() < minimum || std::ranges::any_of(cells, [&](auto j) { return result.grounds[j] == ground; })) {
                    continue;
                }
                Host host;
                for (const auto i : cells) {
                    const int x = int(i % width), y = int(i / width);
                    if (x % blockStep == 0 && y % blockStep == 0 && x / blockStep < blocksWide && y / blockStep < blocksHigh) {
                        const auto j = uint32_t((y / blockStep) * blocksWide + x / blockStep);
                        if (blockFits(j)) {
                            available[j] = 1;
                            host.starts.push_back(j);
                        }
                    }
                }
                if (host.starts.size() * blockArea >= minimum) {
                    const auto distance = [&](uint32_t j) {
                        const auto dx = int64_t(j % blocksWide) * blockStep + blockSide / 2 - mx - offsetX;
                        const auto dy = int64_t(j / blocksWide) * blockStep + blockSide / 2 - my - offsetY;
                        return dx * dx + dy * dy;
                    };
                    std::ranges::sort(host.starts, {}, distance);
                    hosts.push_back(std::move(host));
                }
            }

            using Candidate = std::pair<double, uint32_t>;
            std::priority_queue<Candidate, std::vector<Candidate>, std::greater<>> frontier;
            std::vector<uint32_t> queued(available.size()), included(available.size()), grown, summits;
            uint32_t attempt = 0;
            constexpr std::array ring {std::pair {1, 0},  std::pair {1, 1},   std::pair {0, 1},  std::pair {-1, 1},
                                       std::pair {-1, 0}, std::pair {-1, -1}, std::pair {0, -1}, std::pair {1, -1}};
            constexpr int reserve = (summitClearance + blockSide - 2) / blockStep;
            const auto canAdd = [&](uint32_t j) {
                const auto occupied = [&](size_t i) {
                    const auto [dx, dy] = ring[i % ring.size()];
                    return included[j + dy * blocksWide + dx] == attempt;
                };
                // All empty cardinal neighbours must stay connected after adding this block.
                // A disconnected arc can trap plain rock behind a new cliff ring.
                size_t first = 0;
                while (first < ring.size() && !occupied(first)) {
                    ++first;
                }
                bool hasSide = false;
                size_t openArcs = 0;
                for (size_t i = first + 1; i < first + ring.size(); ++i) {
                    if (occupied(i)) {
                        hasSide = false;
                    } else if (i % 2 == 0 && !std::exchange(hasSide, true)) {
                        ++openArcs;
                    }
                }
                if (openArcs > 1) {
                    return false;
                }
                // A narrow inlet would put facing cliffs on the same summit.
                for (const auto [dx, dy] : sides) {
                    const int x = int(j % blocksWide), y = int(j / blocksWide);
                    for (int d = 1; d <= reserve; ++d) {
                        const int nx = x + d * dx, ny = y + d * dy;
                        if (nx < 0 || nx >= blocksWide || ny < 0 || ny >= blocksHigh) {
                            break;
                        }
                        if (included[size_t(ny) * blocksWide + nx] == attempt) {
                            if (d != 1) {
                                return false;
                            }
                            break;
                        }
                    }
                }
                return true;
            };
            const auto grow = [&](uint32_t centre, size_t remaining) {
                ++attempt;
                grown.clear();
                frontier = {};
                const int cx = int(centre % blocksWide), cy = int(centre / blocksWide);
                const auto shapeSeed
                    = at(seed, uint32_t(region.x) + cx * blockStep, uint32_t(region.y) + cy * blockStep, uint32_t(region.z));
                const auto target = std::clamp<size_t>(plateau.size() * (100 + (shapeSeed % 81)) / 100, minimum, maximum);
                const size_t limit = remaining <= maximum && remaining < target + minimum ? remaining : std::min(target, remaining);
                const double direction = angle + (int((shapeSeed >> 8) % 31) - 15) / 100.0;
                const double cosine = std::cos(direction), sine = std::sin(direction);
                // Stop where the host pinches the shape, before growth can follow a long detour around its edge.
                const double reach = 1.55 * std::sqrt(double(limit) / stretch) / (2 * blockStep) + 0.65;
                frontier.emplace(0, centre);
                queued[centre] = attempt;
                size_t area = 0;
                while (!frontier.empty() && area < limit && !stop.stop_requested()) {
                    const auto [score, j] = frontier.top();
                    if (score > reach) {
                        break;
                    }
                    frontier.pop();
                    if (j != centre && !canAdd(j)) {
                        queued[j] = 0;
                        continue;
                    }
                    // Adjacent stamps overlap by one tile. Charge only newly covered cells.
                    size_t added = 0;
                    for (int dy = -1; dy <= 1; ++dy) {
                        for (int dx = -1; dx <= 1; ++dx) {
                            const bool covered = (dx && included[j + dx] == attempt) || (dy && included[j + dy * blocksWide] == attempt)
                                || ((dx || dy) && included[j + dx + dy * blocksWide] == attempt);
                            added += !covered;
                        }
                    }
                    if (area + added > maximum) {
                        continue;
                    }
                    area += added;
                    included[j] = attempt;
                    grown.push_back(j);
                    for (const auto [dx, dy] : sides) {
                        const auto k = j + dy * blocksWide + dx;
                        if (!available[k] || queued[k] == attempt) {
                            continue;
                        }
                        queued[k] = attempt;
                        const int x = int(k % blocksWide), y = int(k / blocksWide);
                        const auto u = (x - cx) * cosine + (y - cy) * sine;
                        const auto v = (y - cy) * cosine - (x - cx) * sine;
                        const auto variation = (at(shapeSeed, x, y, 0) % 256) / 340.0;
                        frontier.emplace(std::max(std::abs(u) / stretch, std::abs(v)) + variation, k);
                    }
                }
                return area;
            };
            // Take turns between massifs. A large host can carry several independent summits,
            // each separated enough that even two-cell cliff footprints cannot meet.
            int areaDelta = 0;
            while (placed < wanted && !stop.stop_requested()) {
                const size_t before = placed;
                for (auto& host : hosts) {
                    const size_t remaining = placed < wanted ? wanted - placed : 0;
                    if (remaining < minimum) {
                        break;
                    }
                    while (host.next < host.starts.size() && !stop.stop_requested()) {
                        const auto centre = host.starts[host.next++];
                        if (!available[centre]) {
                            continue;
                        }
                        const auto area = grow(centre, remaining);
                        if (area < minimum) {
                            continue;
                        }
                        const auto first = summits.size();
                        for (const auto j : grown) {
                            const int bx = int(j % blocksWide), by = int(j / blocksWide);
                            for (int y = std::max(0, by - reserve); y <= std::min(blocksHigh - 1, by + reserve); ++y) {
                                for (int x = std::max(0, bx - reserve); x <= std::min(blocksWide - 1, bx + reserve); ++x) {
                                    available[size_t(y) * blocksWide + x] = 0;
                                }
                            }
                            for (int dy = 0; dy < blockSide; ++dy) {
                                for (int dx = 0; dx < blockSide; ++dx) {
                                    const auto k = uint32_t((by * blockStep + dy) * width + bx * blockStep + dx);
                                    if (result.grounds[k] == ground) {
                                        continue;
                                    }
                                    result.grounds[k] = ground;
                                    summits.push_back(k);
                                }
                            }
                        }
                        refineSummit(
                            summits, first, area, minimum, maximum, areaDelta, visited, clearance, edgeClearance, width, height, ground,
                            mountain, at(seed, centre, 0, 0), result
                        );
                        for (size_t j = first; j < summits.size(); ++j) {
                            const auto i = summits[j];
                            result.labels[i] = baseLabel[result.grounds[i]];
                            provenance[i] = 0;
                        }
                        placed += area;
                        break;
                    }
                }
                if (placed == before) {
                    break;
                }
            }
            if (!summits.empty()) {
                result.plateauGrounds.emplace(mountain, ground);
            }
            for (const auto j : summits) {
                if (result.grounds[j] != ground) {
                    continue;
                }
                for (const auto [dx, dy] : sides) {
                    const auto k = j + dy * width + dx;
                    if (result.grounds[k] != mountain || result.atomic[k]) {
                        continue;
                    }
                    const int x = int(k % width), y = int(k / width);
                    for (const auto root : rimGroups) {
                        if (stampRim(root, x, y)) {
                            break;
                        }
                    }
                }
            }
            for (const auto j : summits) {
                if (result.grounds[j] != ground) {
                    continue;
                }
                for (const auto [dx, dy] : sides) {
                    const auto k = j + dy * width + dx;
                    if (result.grounds[k] != mountain || result.atomic[k]) {
                        continue;
                    }
                    auto mask = summitMask(result.grounds, k, width, height);
                    const auto cardinal = mask & 0x0f;
                    if (!rimPatterns[mask].second && std::has_single_bit(cardinal)) {
                        // An unseen bend can take the straight piece for the same side.
                        const auto side = std::countr_zero(cardinal);
                        mask = cardinal | (1u << (side + 4)) | (1u << ((side + 3) % 4 + 4));
                    }
                    if (const auto label = rimPatterns[mask].first) {
                        result.labels[k] = label;
                        result.atomic[k] = 1;
                        provenance[k] = 0;
                    }
                }
            }
        }
    } // namespace

    bool validExemplar(const Exemplar& sample)
    {
        if (!validDimensions(sample.width, sample.height) || sample.cells.size() != size_t(sample.width) * sample.height
            || sample.grounds.empty() || sample.grounds.size() > maxExemplarEntries || sample.labels.empty()
            || sample.labels.size() > maxExemplarEntries || (!sample.groups.empty() && sample.groups.size() != sample.cells.size())) {
            return false;
        }
        if (sample.bareBorders.size() > 4096 || std::ranges::find(sample.bareBorders, 0) != sample.bareBorders.end()
            || std::ranges::adjacent_find(sample.bareBorders, std::greater_equal {}) != sample.bareBorders.end()) {
            return false;
        }
        size_t bytes = 8 + 2 * sample.cells.size() + 3 * sample.groups.size();
        for (size_t i = 0; i < sample.groups.size(); ++i) {
            const auto group = sample.groups[i];
            if (group && (group > i + 1 || !sample.cells[i] || sample.groups[group - 1] != group)) {
                return false;
            }
        }
        for (const auto& ground : sample.grounds) {
            if (!ground.item || ground.name.empty() || ground.name.size() > 256 || ground.name.find('\0') != std::string::npos
                || (!ground.brush && !ground.name.starts_with("item ")) || (ground.naturalClass > 4 && ground.naturalClass != 255)) {
                return false;
            }
            bytes += 6 + ground.name.size();
        }
        for (const auto& label : sample.labels) {
            if (!label.ground || label.ground > sample.grounds.size()) {
                return false;
            }
            const auto end = std::ranges::find(label.items, 0);
            if (std::ranges::any_of(std::ranges::subrange(end, label.items.end()), [](uint16_t id) { return id != 0; })) {
                return false;
            }
            bytes += 3 + 2 * size_t(end - label.items.begin());
        }
        return bytes <= maxStyleProfileBytes / 2 && std::ranges::any_of(sample.cells, [](uint16_t id) { return id != 0; })
            && std::ranges::all_of(sample.cells, [&](uint16_t id) { return id <= sample.labels.size(); });
    }

    // Binary little-endian records, encoded as lowercase hex for the tab-delimited profile.
    bool hasOversizedFootprints(const Exemplar& sample)
    {
        std::map<uint32_t, size_t> sizes;
        return std::ranges::any_of(sample.groups, [&](uint32_t group) { return group && ++sizes[group] > maxLearnedFootprintCells; });
    }

    std::string encodeExemplar(const Exemplar& sample)
    {
        std::string out;
        const auto byte = [&](uint8_t v) {
            constexpr std::string_view hex = "0123456789abcdef";
            out += hex[v >> 4];
            out += hex[v & 15];
        };
        const auto word = [&](uint16_t v) {
            byte(uint8_t(v));
            byte(uint8_t(v >> 8));
        };
        word(sample.width);
        word(sample.height);
        word(uint16_t(sample.grounds.size()));
        word(uint16_t(sample.labels.size()));
        for (const auto& ground : sample.grounds) {
            word(ground.item);
            byte(uint8_t(ground.brush) | uint8_t(ground.walkway << 1) | uint8_t(ground.blocking << 2));
            byte(ground.naturalClass);
            word(uint16_t(ground.name.size()));
            for (const unsigned char ch : ground.name) {
                byte(ch);
            }
        }
        for (const auto& label : sample.labels) {
            word(label.ground);
            const auto count = size_t(std::ranges::find(label.items, 0) - label.items.begin());
            byte(uint8_t(count) | uint8_t(label.manualBorder << 6) | uint8_t(label.blocking << 7));
            for (const auto id : std::span(label.items).first(count)) {
                word(id);
            }
        }
        for (const auto cell : sample.cells) {
            word(cell);
        }
        for (const auto group : sample.groups) {
            word(uint16_t(group));
            byte(uint8_t(group >> 16));
        }
        return out;
    }

    std::optional<Exemplar> decodeExemplar(std::string_view text)
    {
        if (text.size() > maxStyleProfileBytes || text.size() % 2) {
            return std::nullopt;
        }
        bool good = true;
        const auto byte = [&]() -> uint8_t {
            if (text.size() < 2) {
                good = false;
                return 0;
            }
            unsigned value = 0;
            const auto [ptr, error] = std::from_chars(text.data(), text.data() + 2, value, 16);
            good &= error == std::errc {} && ptr == text.data() + 2;
            text.remove_prefix(2);
            return uint8_t(value);
        };
        const auto word = [&]() -> uint16_t {
            const auto low = byte();
            return uint16_t(low | (uint16_t(byte()) << 8));
        };
        Exemplar sample;
        sample.width = word();
        sample.height = word();
        const auto grounds = word();
        const auto labels = word();
        if (!good || !validDimensions(sample.width, sample.height)) {
            return std::nullopt;
        }
        const size_t cells = size_t(sample.width) * sample.height;
        if (text.size() < 14 * size_t(grounds) + 6 * size_t(labels) + 4 * cells) {
            return std::nullopt;
        }
        sample.grounds.resize(grounds);
        sample.labels.resize(labels);
        sample.cells.resize(cells);
        for (auto& ground : sample.grounds) {
            ground.item = word();
            const auto brush = byte();
            ground.brush = (brush & 1) != 0;
            ground.walkway = (brush & 2) != 0;
            ground.blocking = (brush & 4) != 0;
            ground.naturalClass = byte();
            const auto size = word();
            if (!good || brush > 7 || size > 256 || text.size() < 2 * size_t(size)) {
                return std::nullopt;
            }
            for (uint16_t i = 0; i < size; ++i) {
                ground.name += char(byte());
            }
        }
        for (auto& label : sample.labels) {
            label.ground = word();
            const auto flags = byte();
            label.blocking = (flags & 128) != 0;
            label.manualBorder = (flags & 64) != 0;
            const auto count = size_t(flags & 63);
            if (!good || count > label.items.size()) {
                return std::nullopt;
            }
            for (auto& id : std::span(label.items).first(count)) {
                id = word();
                if (!id) {
                    return std::nullopt;
                }
            }
        }
        const bool groups = text.size() == 10 * cells;
        if (!groups && text.size() != 4 * cells) {
            return std::nullopt;
        }
        for (auto& cell : sample.cells) {
            cell = word();
        }
        if (groups) {
            sample.groups.resize(cells);
            for (auto& group : sample.groups) {
                group = word();
                group |= uint32_t(byte()) << 16;
            }
        }
        if (!good || !validExemplar(sample)) {
            return std::nullopt;
        }
        return sample;
    }

    std::expected<Exemplar, std::string> mergeExemplars(std::span<const Exemplar* const> samples)
    {
        Exemplar atlas;
        size_t height = 0;
        for (const auto* sample : samples) {
            if (!sample || !validExemplar(*sample)) {
                return std::unexpected("A sample has no usable exemplar.");
            }
            atlas.width = std::max(atlas.width, sample->width);
            height += sample->height + 2;
            atlas.bareBorders.insert(atlas.bareBorders.end(), sample->bareBorders.begin(), sample->bareBorders.end());
        }
        std::ranges::sort(atlas.bareBorders);
        atlas.bareBorders.erase(std::ranges::unique(atlas.bareBorders).begin(), atlas.bareBorders.end());
        if (!height || height - 2 > exemplarAtlasHeight || !validDimensions(atlas.width, uint16_t(height - 2))) {
            return std::unexpected("The combined exemplar exceeds the cell limit. Use smaller sample rectangles.");
        }
        atlas.height = uint16_t(height - 2);
        atlas.cells.resize(size_t(atlas.width) * atlas.height);
        if (std::ranges::any_of(samples, [](const Exemplar* sample) { return !sample->groups.empty(); })) {
            atlas.groups.resize(atlas.cells.size());
        }
        std::map<std::tuple<std::string_view, bool, uint16_t>, uint16_t> grounds;
        std::map<std::tuple<uint16_t, ExemplarStack, bool, bool>, uint16_t> labels;
        size_t row = 0;
        for (const auto* sample : samples) {
            std::vector<uint16_t> groundIds;
            for (const auto& ground : sample->grounds) {
                const auto [entry, added] = grounds.try_emplace({ground.name, ground.brush, ground.brush ? uint16_t(0) : ground.item});
                if (added) {
                    if (atlas.grounds.size() == maxExemplarEntries) {
                        return std::unexpected("Too many exemplar grounds.");
                    }
                    atlas.grounds.push_back(ground);
                    entry->second = uint16_t(atlas.grounds.size());
                } else {
                    auto& existing = atlas.grounds[entry->second - 1];
                    existing.walkway |= ground.walkway;
                    existing.blocking |= ground.blocking;
                }
                groundIds.push_back(entry->second);
            }
            std::vector<uint16_t> labelIds {0};
            for (const auto& label : sample->labels) {
                const uint16_t ground = groundIds[label.ground - 1];
                const auto [entry, added] = labels.try_emplace({ground, label.items, label.blocking, label.manualBorder});
                if (added) {
                    if (atlas.labels.size() == maxExemplarEntries) {
                        return std::unexpected("Too many exemplar labels.");
                    }
                    atlas.labels.push_back({ground, label.items, label.blocking, label.manualBorder});
                    entry->second = uint16_t(atlas.labels.size());
                }
                labelIds.push_back(entry->second);
            }
            for (size_t y = 0; y < sample->height; ++y) {
                for (size_t x = 0; x < sample->width; ++x) {
                    atlas.cells[(row + y) * atlas.width + x] = labelIds[sample->cells[y * sample->width + x]];
                    if (!sample->groups.empty()) {
                        const auto group = sample->groups[y * sample->width + x];
                        if (group) {
                            const auto root = group - 1;
                            atlas.groups[(row + y) * atlas.width + x]
                                = uint32_t((row + root / sample->width) * atlas.width + root % sample->width + 1);
                        }
                    }
                }
            }
            row += sample->height + 2;
        }
        return atlas;
    }

    std::vector<ExemplarStack> extractWalkwayTrim(Exemplar& sample, const ExemplarBorderShapes& shapes)
    {
        std::vector<ExemplarStack> trim;
        for (size_t i = 0; i < sample.labels.size(); ++i) {
            auto& label = sample.labels[i];
            const auto isTrim = [&](uint16_t id) { return id && shapes[id] == ExemplarBorderShape::WalkwayTrim; };
            if (!std::ranges::any_of(label.items, isTrim)) {
                continue;
            }
            if (trim.empty()) {
                trim.resize(sample.labels.size());
            }
            auto end = std::ranges::find(label.items, 0);
            std::ranges::copy_if(label.items.begin(), end, trim[i].begin(), isTrim);
            const auto removed = std::ranges::remove_if(label.items.begin(), end, isTrim);
            std::fill(removed.begin(), end, 0);
            label.manualBorder
                &= std::ranges::any_of(label.items, [&](uint16_t id) { return id && shapes[id] != ExemplarBorderShape::Item; });
        }
        return trim;
    }

    std::expected<ExampleGrid, ExampleError> synthesizeExample(
        const Exemplar& sample, const GenerationRegion& region, uint64_t seed, std::span<const uint8_t> mask,
        std::span<const uint8_t> protection, std::stop_token stop, bool archipelago, const ExemplarBorderShapes* borderShapes,
        std::span<const ExemplarStack> walkwayTrim
    )
    try {
        const uint64_t count = uint64_t(region.width) * region.height;
        if (stop.stop_requested()) {
            return std::unexpected(ExampleError::Cancelled);
        }
        if (!validExemplar(sample) || !region.width || !region.height || count > 4'000'000 || region.x < 0 || region.y < 0 || region.z < 0
            || (!mask.empty() && mask.size() != count) || (!protection.empty() && protection.size() != count)
            || (!walkwayTrim.empty() && walkwayTrim.size() != sample.labels.size())) {
            return std::unexpected(ExampleError::InvalidInput);
        }
        const uint32_t sw = sample.width, sh = sample.height;
        const uint32_t width = region.width, height = region.height;
        constexpr std::array offsets {std::pair {1, 0}, std::pair {0, 1}, std::pair {-1, 0}, std::pair {0, -1}};
        const auto writable = [&](size_t i) { return (mask.empty() || mask[i]) && (protection.empty() || !protection[i]); };
        const auto pairKey
            = [](uint16_t first, uint16_t second, unsigned axis) { return (uint64_t(axis) << 32) | (uint64_t(first) << 16) | second; };
        const auto manualBorder = [&](uint16_t label) { return label && sample.labels[label - 1].manualBorder; };
        const bool hasManualBorders = std::ranges::any_of(sample.labels, &ExemplarLabel::manualBorder);

        std::vector<uint16_t> source(sample.cells.size()), baseLabel(sample.grounds.size() + 1);
        std::vector<uint32_t> occupied, sourceCounts(baseLabel.size()), placedCounts(baseLabel.size());
        for (size_t i = 0; i < source.size(); ++i) {
            if (i % 4096 == 0 && stop.stop_requested()) {
                return std::unexpected(ExampleError::Cancelled);
            }
            if (const auto label = sample.cells[i]) {
                source[i] = sample.labels[label - 1].ground;
                occupied.push_back(uint32_t(i));
                ++sourceCounts[source[i]];
            }
        }
        const auto learnedGroup = [&](size_t i) { return sample.groups.empty() ? 0u : sample.groups[i]; };
        const auto walkway = [&](size_t i) { return sample.grounds[source[i] - 1].walkway; };
        const auto builtGround = [&](size_t i) {
            const auto& ground = sample.grounds[source[i] - 1];
            return ground.naturalClass == 255 && !ground.walkway && !ground.name.ends_with("mountain");
        };
        std::vector<uint32_t> groups;
        // Legacy profiles have no footprint table. Reconstruct built floors and
        // connected decks before quilting, keeping landings separate from the deck.
        const bool legacyFloors = sample.groups.empty() && std::ranges::any_of(occupied, builtGround)
            && std::ranges::any_of(occupied, [&](auto i) { return sample.grounds[source[i] - 1].naturalClass != 255; });
        if (sample.groups.empty() && (legacyFloors || std::ranges::any_of(occupied, walkway))) {
            groups.resize(source.size());
            const auto root = [&](uint32_t i) {
                while (groups[i - 1] != i) {
                    i = groups[i - 1] = groups[groups[i - 1] - 1];
                }
                return i;
            };
            for (const auto i : occupied) {
                if (walkway(i) || (legacyFloors && builtGround(i))) {
                    groups[i] = i + 1;
                }
            }
            for (const auto i : occupied) {
                if (!groups[i]) {
                    continue;
                }
                for (const auto [dx, dy] : {std::pair {1, 0}, std::pair {-1, 1}, std::pair {0, 1}, std::pair {1, 1}}) {
                    const int x = int(i % sw) + dx, y = int(i / sw) + dy;
                    if (x < 0 || x >= int(sw) || y >= int(sh)) {
                        continue;
                    }
                    const auto next = uint32_t(y) * sw + x;
                    if (groups[next] && walkway(i) == walkway(next) && (!walkway(i) || !dx || !dy)) {
                        const auto a = root(i + 1), b = root(next + 1);
                        groups[std::max(a, b) - 1] = std::min(a, b);
                    }
                }
            }
            for (const auto i : occupied) {
                if (groups[i]) {
                    groups[i] = root(i + 1);
                }
            }
        }
        const auto groupOf = [&](size_t i) { return groups.empty() ? learnedGroup(i) : groups[i]; };
        for (const auto i : occupied) {
            const auto label = sample.cells[i];
            if (!baseLabel[source[i]] && !groupOf(i) && !sample.labels[label - 1].items.front()) {
                baseLabel[source[i]] = label;
            }
        }
        // Dense lookup for ordinary profiles, sparse lookup for large untrusted dictionaries.
        const size_t stride = baseLabel.size();
        std::vector<uint8_t> pairs(stride <= 1024 ? 2 * stride * stride : 0);
        std::unordered_set<uint64_t> sparsePairs;
        std::vector<uint32_t> transitions(stride), retainedTransitions(stride);
        // A ground edge can meet provisional fill when the sample shows it there next to
        // a fillable ground and it does not depend on its sampled context.
        std::vector<uint8_t> openEdges(stride * offsets.size());
        const auto fillable = [&](size_t i) { return uint8_t(baseLabel[source[i]] && !sample.grounds[source[i] - 1].walkway); };
        for (const auto i : occupied) {
            for (const auto [next, axis] :
                 {std::pair {i % sw + 1 < sw ? i + 1 : i, 0u}, std::pair {i + sw < source.size() ? i + sw : i, 1u}}) {
                if (next != i && source[next]) {
                    if (source[i] != source[next]) {
                        for (const auto cell : {i, next}) {
                            ++transitions[source[cell]];
                            retainedTransitions[source[cell]] += manualBorder(sample.cells[cell]);
                        }
                        openEdges[source[i] * offsets.size() + axis] |= fillable(next);
                        openEdges[source[next] * offsets.size() + axis + 2] |= fillable(i);
                    }
                    if (pairs.empty()) {
                        sparsePairs.insert(pairKey(source[i], source[next], axis));
                    } else {
                        pairs[(axis * stride + source[i]) * stride + source[next]] = 1;
                    }
                }
            }
        }
        std::vector<uint8_t> preserveContext(stride);
        for (size_t ground = 1; ground < stride; ++ground) {
            // Raw ground graphics can encode their own edges. For brush grounds,
            // defer to auto-borders unless the sample usually carries a manual stack.
            preserveContext[ground]
                = !sample.grounds[ground - 1].brush || (transitions[ground] && 4 * retainedTransitions[ground] >= 3 * transitions[ground]);
            if (preserveContext[ground]) {
                std::ranges::fill(std::span(openEdges).subspan(ground * offsets.size(), offsets.size()), 0);
            }
        }
        const auto groundAt = [&](int px, int py) {
            return px >= 0 && px < int(sw) && py >= 0 && py < int(sh) ? source[size_t(py) * sw + px] : uint16_t(0);
        };
        const auto fitsTransition = [&](uint16_t ground, uint16_t expected, uint16_t actual) {
            if (expected == actual) {
                return true;
            }
            // A raw tile can keep its edge when the adjacent brush regenerates its own transition.
            const auto& terrain = sample.grounds[ground - 1];
            return !terrain.brush && !terrain.walkway && expected && expected != ground && !preserveContext[expected]
                && !preserveContext[actual];
        };
        const auto allowed = [&](uint16_t first, uint16_t second, unsigned direction) {
            if (!first || !second) {
                return true; // outside the write mask
            }
            if (direction >= 2) {
                std::swap(first, second);
            }
            const auto axis = direction % 2;
            return pairs.empty() ? sparsePairs.contains(pairKey(first, second, axis))
                                 : pairs[(axis * stride + first) * stride + second] != 0;
        };
        const auto passable = [&](size_t i) {
            return source[i] && !sample.grounds[source[i] - 1].blocking && !sample.labels[sample.cells[i] - 1].blocking;
        };
        // Build an allocation-free member list for each footprint.
        std::vector<uint32_t> nextMember(source.size()), groupSizes(source.size());
        for (size_t i = source.size(); i-- > 0;) {
            const auto root = groupOf(i);
            if (root) {
                ++groupSizes[root - 1];
                if (root != i + 1) {
                    nextMember[i] = std::exchange(nextMember[root - 1], uint32_t(i + 1));
                }
            }
        }
        struct WalkwayPlacement {
            std::vector<uint32_t> landings;
            uint32_t copies = 0;
            size_t cellsPerCopy = 0;
        };
        std::map<uint32_t, WalkwayPlacement> walkways;
        std::vector<uint8_t> visited(source.size());
        std::vector<uint32_t> deck;
        for (const auto i : occupied) {
            if (stop.stop_requested()) {
                return std::unexpected(ExampleError::Cancelled);
            }
            if (groupOf(i) != i + 1) {
                continue;
            }
            auto first = i + 1;
            while (first && !walkway(first - 1)) {
                first = nextMember[first - 1];
            }
            if (!first) {
                continue;
            }
            auto& placement = walkways[i + 1];
            auto& shore = placement.landings;
            placement.cellsPerCopy = occupied.size();
            uint32_t walkable = 0, start = i;
            for (auto member = i + 1; member; member = nextMember[member - 1]) {
                if (passable(member - 1)) {
                    ++walkable;
                    start = member - 1;
                }
                const auto cell = member - 1;
                if (cell % sw + 2 < sw && cell / sw + 2 < sh && walkway(cell)) {
                    constexpr std::array columns {0u, 1u, 2u};
                    const bool solid = std::ranges::all_of(columns, [&](auto y) {
                        return std::ranges::all_of(columns, [&](auto x) {
                            const auto next = cell + y * sw + x;
                            return groupOf(next) == i + 1 && walkway(next);
                        });
                    });
                    if (solid) {
                        // Compact decks fit many more windows than irregular walks.
                        // Count the space between sampled decks in their copy budget.
                        placement.cellsPerCopy = sample.cells.size();
                    }
                }
            }
            if (!walkable) {
                continue;
            }
            deck.assign(1, start);
            visited[start] = 1;
            bool dangling = false;
            for (size_t head = 0; head < deck.size(); ++head) {
                const auto cell = deck[head];
                unsigned degree = 0;
                const auto before = shore.size();
                for (const auto [dx, dy] : offsets) {
                    const int x = int(cell % sw) + dx, y = int(cell / sw) + dy;
                    if (x < 0 || y < 0 || x >= int(sw) || y >= int(sh)) {
                        continue;
                    }
                    const auto next = uint32_t(y) * sw + x;
                    if (!passable(next)) {
                        continue;
                    }
                    if (groupOf(next) == i + 1) {
                        ++degree;
                        if (!std::exchange(visited[next], 1)) {
                            deck.push_back(next);
                        }
                    } else if (!walkway(next) && !groupOf(next) && sample.grounds[source[next] - 1].naturalClass != 4) {
                        shore.push_back(next);
                    }
                }
                dangling |= degree <= 1 && shore.size() == before;
            }
            std::ranges::sort(shore);
            const auto duplicates = std::ranges::unique(shore);
            shore.erase(duplicates.begin(), duplicates.end());
            if (dangling || deck.size() != walkable || shore.size() < 2) {
                shore.clear();
            }
        }

        ExampleGrid result {
            std::vector<uint16_t>(size_t(count)), std::vector<uint16_t>(size_t(count)), std::vector<uint8_t>(size_t(count)), {}
        };
        const uint32_t x0 = uint32_t(region.x), y0 = uint32_t(region.y), z = uint32_t(region.z);
        uint16_t background = 0;
        for (const auto i : occupied) {
            const auto ground = source[i];
            if (!groupOf(i) && !walkway(i) && sourceCounts[ground] > sourceCounts[background] && (width == 1 || allowed(ground, ground, 0))
                && (height == 1 || allowed(ground, ground, 1))) {
                background = ground;
            }
        }

        // A sample with no uniform ground (for example a checkerboard) can start from a
        // repeating 2x2 pattern, provided its wrap edges were also observed.
        std::array<uint16_t, 4> fill {background, background, background, background};
        if (!background) {
            for (const auto i : occupied) {
                if (i % sw + 1 >= sw || i + sw + 1 >= source.size()) {
                    continue;
                }
                const std::array indices {i, i + 1, i + sw, i + sw + 1};
                if (std::ranges::any_of(indices, [&](auto j) { return !source[j] || groupOf(j) || walkway(j); })) {
                    continue;
                }
                fill = {source[i], source[i + 1], source[i + sw], source[i + sw + 1]};
                if (allowed(fill[1], fill[0], 0) && allowed(fill[3], fill[2], 0) && allowed(fill[2], fill[0], 1)
                    && allowed(fill[3], fill[1], 1)) {
                    background = fill[0];
                    break;
                }
            }
            if (!background) {
                return std::unexpected(ExampleError::InvalidInput);
            }
        }
        for (uint32_t y = 0; y < height; ++y) {
            if (stop.stop_requested()) {
                return std::unexpected(ExampleError::Cancelled);
            }
            for (uint32_t x = 0; x < width; ++x) {
                const auto i = size_t(y) * width + x;
                if (writable(i)) {
                    const auto ground = fill[((y0 + y) % 2) * 2 + (x0 + x) % 2];
                    result.grounds[i] = ground;
                    result.labels[i] = baseLabel[ground];
                }
            }
        }

        const auto water = [&](uint16_t ground) { return ground && sample.grounds[ground - 1].naturalClass == uint8_t(StyleKind::Water); };
        auto guide = buildExemplarGuide(sample, region, seed, stop, archipelago);
        if (stop.stop_requested()) {
            return std::unexpected(ExampleError::Cancelled);
        }
        const bool guided = !guide.classes.empty();
        // On downscaled islands, preserve the guide's already compressed inland bands.
        const bool staggerPerimeter = !guide.zonesLand || count >= sample.cells.size();
        const auto classIndex = [](GuideClass kind) { return size_t(kind); };
        const bool hasSeaFrame = guide.seaMarginX || guide.seaMarginY;
        const auto inSeaFrame = [&](uint32_t x, uint32_t y) {
            return x < guide.seaMarginX || width - 1 - x < guide.seaMarginX || y < guide.seaMarginY || height - 1 - y < guide.seaMarginY;
        };
        const auto inSeaChannel = [&](size_t i) { return !guide.seaChannels.empty() && guide.seaChannels[i]; };
        constexpr size_t landClass = size_t(GuideClass::Land), waterClass = size_t(GuideClass::Water);
        constexpr size_t zoneCount = size_t(GuideClass::Count);
        std::vector<GuideClass> groundClass;
        std::array<uint16_t, zoneCount> classFill {};
        std::array<uint32_t, zoneCount> sourceClassCounts {}, examinedClassCounts {};
        std::vector<std::vector<uint32_t>> classAreas;
        if (guided) {
            groundClass.resize(stride);
            for (size_t ground = 1; ground < stride; ++ground) {
                const auto naturalClass = sample.grounds[ground - 1].naturalClass;
                auto kind = guide.zonesLand ? exemplarZoneClass(naturalClass) : exemplarGuideClass(naturalClass);
                if (kind == GuideClass::Rock && !guide.guidesRock && !guide.zonesLand) {
                    kind = GuideClass::Land;
                }
                groundClass[ground] = kind;
                sourceClassCounts[classIndex(kind)] += sourceCounts[ground];
            }
            for (const auto i : occupied) {
                const auto ground = source[i];
                auto& chosen = classFill[classIndex(groundClass[ground])];
                if (!groupOf(i) && !walkway(i) && baseLabel[ground] && sourceCounts[ground] > sourceCounts[chosen]
                    && allowed(ground, ground, 0) && allowed(ground, ground, 1)) {
                    chosen = ground;
                }
            }
            const bool leaveWaterFree = !guide.guidesWater && classFill[waterClass];
            for (size_t i = 0; i < guide.classes.size(); ++i) {
                if (!writable(i)) {
                    guide.classes[i] = GuideClass::None;
                    continue;
                }
                const auto kind = guide.classes[i];
                const auto ground = classFill[classIndex(kind)];
                if (ground
                    && (guide.depth[i] >= 2 || inSeaChannel(i) || (hasSeaFrame && inSeaFrame(uint32_t(i % width), uint32_t(i / width))))
                    && !(leaveWaterFree && kind == GuideClass::Land)) {
                    result.grounds[i] = ground;
                    result.labels[i] = baseLabel[ground];
                }
            }
            // Summed-area tables give the exemplar window composition in constant time.
            const size_t pitch = sw + 1;
            classAreas.resize(guide.zonesLand ? zoneCount - 1 : 3);
            for (auto& table : classAreas) {
                table.resize(pitch * (sh + 1));
            }
            for (uint32_t y = 0; y < sh; ++y) {
                for (uint32_t x = 0; x < sw; ++x) {
                    auto kind = groundClass[source[size_t(y) * sw + x]];
                    if (!guide.guidesWater && kind == GuideClass::Water) {
                        kind = GuideClass::Land;
                    }
                    const size_t corner = (y + 1) * pitch + x + 1;
                    for (size_t k = 0; k < classAreas.size(); ++k) {
                        auto& table = classAreas[k];
                        table[corner] = (classIndex(kind) == k + 1) + table[corner - 1] + table[corner - pitch] - table[corner - pitch - 1];
                    }
                }
            }
        }
        const bool sealSeaFrame = classFill[waterClass] && hasSeaFrame;
        const bool sealSeaChannels = classFill[waterClass] && !guide.seaChannels.empty();
        // Zoned inland bands and reserved channels keep their tuned quilt. Other quilts are refined below.
        const bool refineQuilt = !guide.zonesLand && !sealSeaChannels;
        constexpr size_t fragmentLimit = 4;
        const auto neighbour = [](size_t i, int dx, int dy, uint32_t w, uint32_t h) -> std::optional<size_t> {
            const int x = int(i % w) + dx, y = int(i / w) + dy;
            if (x < 0 || y < 0 || x >= int(w) || y >= int(h)) {
                return std::nullopt;
            }
            return size_t(y) * w + x;
        };
        using Fragment = std::array<size_t, fragmentLimit>;
        const auto enclosedFragment
            = [&](const auto& groundAtIndex, size_t i, auto ground, uint32_t w, uint32_t h, auto& members) -> size_t {
            members[0] = i;
            size_t size = 1;
            for (size_t head = 0; head < size; ++head) {
                for (const auto [dx, dy] : offsets) {
                    const auto next = neighbour(members[head], dx, dy, w, h);
                    const auto adjacent = next ? groundAtIndex(*next) : 0;
                    if (!adjacent) {
                        return 0;
                    }
                    const auto found = std::span(members).first(size);
                    if (adjacent == ground && std::ranges::find(found, *next) == found.end()) {
                        if (size == members.size()) {
                            return 0;
                        }
                        members[size++] = *next;
                    }
                }
            }
            return size;
        };
        // A refined quilt copies longer sampled features before a seam truncates them into
        // flat-ended, box-like pieces. Zoned islands keep the stride their bands were tuned for.
        constexpr int largePatchSide = 20, largeOverlap = 6;
        const int patchSide = refineQuilt ? largePatchSide : 12;
        const int overlap = refineQuilt ? largeOverlap : 5;
        constexpr int windowSide = largePatchSide + 2 * largeOverlap;
        constexpr int trials = 24;
        constexpr int64_t overlapPenalty = 4;
        // Cut proposals back where they disagree with the existing quilt. The initial
        // fill is mostly provisional: the hole fill below replaces it where it no longer fits.
        using Selection = std::array<uint8_t, windowSide * windowSide>;
        // Image quilting's minimum-error boundary cut: a proposal meets the existing quilt along the
        // path through each overlap band where the two agree best, so the seam follows the terrain
        // instead of the window's straight edge. Quilted cells on the far side of the path are kept.
        // `mismatched` marks overlapping cells where the two disagree, `keep` the quilted cells the cut may keep.
        const auto cutOverlaps = [&](Selection& selected, int pw, int ph, uint64_t noise, const Selection& mismatched,
                                     const Selection& keep) {
            constexpr int band = 2 * largeOverlap;
            for (const bool vertical : {true, false}) {
                const int length = vertical ? ph : pw, depth = std::min(vertical ? pw : ph, 2 * overlap);
                const auto cell = [&](int along, int across) { return vertical ? std::pair {across, along} : std::pair {along, across}; };
                bool overlaps = false;
                for (int a = 0; a < length && !overlaps; ++a) {
                    for (int d = 0; d < depth && !overlaps; ++d) {
                        const auto [x, y] = cell(a, d);
                        overlaps = keep[y * windowSide + x];
                    }
                }
                if (!overlaps) {
                    continue;
                }
                // Noise lets equally good paths wander instead of running straight.
                constexpr int mismatch = 16;
                std::array<int, windowSide * band> cost;
                std::array<int8_t, windowSide * band> step;
                for (int a = 0; a < length; ++a) {
                    for (int d = 0; d < depth; ++d) {
                        const auto [x, y] = cell(a, d);
                        int previous = 0;
                        int8_t move = 0;
                        if (a) {
                            previous = std::numeric_limits<int>::max();
                            for (const int m : {0, -1, 1}) {
                                if (d + m >= 0 && d + m < depth && cost[(a - 1) * band + d + m] < previous) {
                                    previous = cost[(a - 1) * band + d + m];
                                    move = int8_t(m);
                                }
                            }
                        }
                        const auto index = y * windowSide + x;
                        const auto position = uint64_t(y * (patchSide + 2 * overlap) + x);
                        const auto jitter = int((noise ^ (position * 0x9e3779b97f4a7c15ULL)) >> 62);
                        cost[a * band + d] = previous + (mismatched[index] ? mismatch : 0) + jitter;
                        step[a * band + d] = move;
                    }
                }
                int seam = 0;
                for (int d = 1; d < depth; ++d) {
                    seam = cost[(length - 1) * band + d] < cost[(length - 1) * band + seam] ? d : seam;
                }
                for (int a = length - 1; a >= 0; --a) {
                    for (int d = 0; d < seam; ++d) {
                        if (const auto [x, y] = cell(a, d); keep[y * windowSide + x]) {
                            selected[y * windowSide + x] = 0;
                        }
                    }
                    seam += step[a * band + seam];
                }
            }
        };
        const auto windowOrigin
            = [](int anchor, int length, int extent) { return std::clamp(anchor - extent / 2, 0, std::max(0, length - extent)); };
        // One-based source coordinates distinguish a quilted cell from the initial canvas.
        std::vector<uint32_t> provenance(size_t(count), 0);
        std::vector<uint8_t> examined(size_t(count), 0);
        uint32_t examinedCells = 0;
        std::vector<int> delta(stride);
        std::vector<uint16_t> touched;
        touched.reserve(windowSide * windowSide * 2);
        for (int by = -int(y0 % patchSide); by < int(height); by += patchSide) {
            for (int bx = -int(x0 % patchSide); bx < int(width); bx += patchSide) {
                if (stop.stop_requested()) {
                    return std::unexpected(ExampleError::Cancelled);
                }
                const auto random = at(seed, x0 + bx, y0 + by, z);
                const int jitterX = int((random >> 8) % 5) - 2, jitterY = int((random >> 16) % 5) - 2;
                const int left = std::max(0, bx - overlap + jitterX), top = std::max(0, by - overlap + jitterY);
                const int pw = std::min(int(width), bx + patchSide + overlap + jitterX) - left;
                const int ph = std::min(int(height), by + patchSide + overlap + jitterY) - top;
                const auto dest = [&](int x, int y) { return size_t(top + y) * width + left + x; };
                const bool crossesFrame = sealSeaFrame && (inSeaFrame(left, top) || inSeaFrame(left + pw - 1, top + ph - 1));
                // Stagger the proposal perimeter as well as cutting the overlap. In
                // particular, the unquilted side has no overlap cost to bend its edge.
                const auto inset = [&](int along, unsigned side) {
                    if (!staggerPerimeter) {
                        return 0;
                    }
                    constexpr int segment = 3;
                    const auto depth = [&](int point) { return int(mix(random + 4 * point + side) % 3); };
                    const int point = along / segment, phase = along % segment;
                    return ((segment - phase) * depth(point) + phase * depth(point + 1) + segment / 2) / segment;
                };
                Selection perimeter {};
                for (int y = 0; y < ph; ++y) {
                    const int first = left ? inset(y, 0) : 0;
                    const int end = left + pw < int(width) ? pw - inset(y, 1) : pw;
                    for (int x = first; x < end; ++x) {
                        perimeter[y * windowSide + x] = (!top || y >= inset(x, 2)) && (top + ph == int(height) || y < ph - inset(x, 3));
                    }
                }
                // Only balance the part of the canvas reached so far. The untouched
                // background would otherwise make early patches overproduce rare grounds.
                for (int y = 0; y < ph; ++y) {
                    for (int x = 0; x < pw; ++x) {
                        const auto i = dest(x, y);
                        if (result.grounds[i] && !std::exchange(examined[i], 1)) {
                            ++placedCounts[result.grounds[i]];
                            ++examinedCells;
                            if (guide.zonesLand) {
                                ++examinedClassCounts[classIndex(guide.classes[i])];
                            }
                        }
                    }
                }
                Selection best {};
                int bestSx = 0, bestSy = 0;
                int64_t bestScore = 0;
                std::array<int, zoneCount> want {};
                if (guided) {
                    for (int y = 0; y < ph; ++y) {
                        for (int x = 0; x < pw; ++x) {
                            ++want[classIndex(guide.classes[dest(x, y)])];
                        }
                    }
                }
                for (int trial = 0; trial < trials; ++trial) {
                    const auto anchor = occupied[mix(random + trial) % occupied.size()];
                    int sx = windowOrigin(anchor % sw, sw, pw), sy = windowOrigin(anchor / sw, sh, ph);
                    if (guided) {
                        const auto compositionError = [&](int cx, int cy) {
                            const size_t pitch = sw + 1;
                            const auto ex = std::min<int>(cx + pw, sw), ey = std::min<int>(cy + ph, sh);
                            int error = 0;
                            for (size_t k = 0; k < classAreas.size(); ++k) {
                                const auto& table = classAreas[k];
                                const int have = int(
                                    table[ey * pitch + ex] - table[cy * pitch + ex] - table[ey * pitch + cx] + table[cy * pitch + cx]
                                );
                                const int area = pw * ph;
                                error += std::abs(have * (area - want[0]) - want[k + 1] * area);
                            }
                            return error;
                        };
                        int closest = compositionError(sx, sy);
                        for (uint64_t candidate = 1; candidate < 16 && closest; ++candidate) {
                            const auto next = occupied[mix(random + trial + candidate * 0x9e3779b97f4a7c15ULL) % occupied.size()];
                            const int cx = windowOrigin(next % sw, sw, pw), cy = windowOrigin(next / sw, sh, ph);
                            const int error = compositionError(cx, cy);
                            if (error < closest) {
                                closest = error;
                                sx = cx;
                                sy = cy;
                            }
                        }
                    }
                    const auto src = [&](int x, int y) { return size_t(sy + y) * sw + sx + x; };
                    const auto inside = [&](int x, int y) { return x >= 0 && x < pw && y >= 0 && y < ph; };
                    Selection selected {};
                    const auto includes = [&](uint32_t i) {
                        const int x = int(i % sw) - sx, y = int(i / sw) - sy;
                        return inside(x, y) && selected[y * windowSide + x];
                    };
                    for (int y = 0; y < ph && sy + y < int(sh); ++y) {
                        for (int x = 0; x < pw && sx + x < int(sw); ++x) {
                            const auto i = src(x, y), j = dest(x, y);
                            const auto group = groupOf(i);
                            selected[y * windowSide + x] = source[i] && result.grounds[j] && !result.atomic[j]
                                && (group ? groupSizes[group - 1] <= uint32_t(pw * ph) : perimeter[y * windowSide + x] && !walkway(i))
                                && (!crossesFrame || !inSeaFrame(left + x, top + y) || water(source[i]))
                                && (!sealSeaChannels || !inSeaChannel(j) || water(source[i]));
                        }
                    }
                    // Prefer the proposal that continues the quilt it overlaps. Learned stacks edge some
                    // grounds; the strict cut-back below keeps their sampled neighbours instead.
                    Selection mismatched {}, keep {};
                    int overlapError = 0;
                    for (int y = 0; y < ph; ++y) {
                        for (int x = 0; x < pw; ++x) {
                            const auto j = dest(x, y), k = size_t(y * windowSide + x);
                            if (!provenance[j]) {
                                continue;
                            }
                            mismatched[k] = selected[k] && source[src(x, y)] != result.grounds[j];
                            overlapError += mismatched[k];
                            keep[k] = !preserveContext[result.grounds[j]] && !(selected[k] && preserveContext[source[src(x, y)]]);
                        }
                    }
                    if (overlapError) {
                        cutOverlaps(selected, pw, ph, mix(random ^ uint64_t(trial)), mismatched, keep);
                    }

                    bool changed;
                    do {
                        changed = false;
                        for (int y = 0; y < ph; ++y) {
                            for (int x = 0; x < pw; ++x) {
                                auto& cell = selected[y * windowSide + x];
                                if (!cell) {
                                    continue;
                                }
                                const auto i = src(x, y);
                                for (unsigned direction = 0; direction < offsets.size(); ++direction) {
                                    const auto [dx, dy] = offsets[direction];
                                    const int nx = x + dx, ny = y + dy;
                                    if ((inside(nx, ny) && selected[ny * windowSide + nx]) || left + nx < 0 || top + ny < 0
                                        || left + nx >= int(width) || top + ny >= int(height)) {
                                        continue;
                                    }
                                    const auto outside = dest(nx, ny);
                                    const auto from = provenance[outside];
                                    // The hole fill can only adapt the initial fill to a loose cell
                                    // whose edge it can continue. Footprints and context-dependent edges stay strict.
                                    if (!from && !groupOf(i) && openEdges[source[i] * offsets.size() + direction]) {
                                        continue;
                                    }
                                    const auto previous = result.grounds[outside];
                                    // Equal ground IDs alone can join unrelated decks at a cut.
                                    // Only allow contact that continues the same sample translation.
                                    if (walkway(i) && previous && sample.grounds[previous - 1].walkway
                                        && (!from || neighbour(i, dx, dy, sw, sh) != from - 1)) {
                                        cell = 0;
                                        changed = true;
                                        break;
                                    }
                                    if (!allowed(source[i], previous, direction)) {
                                        cell = 0;
                                        changed = true;
                                        break;
                                    }
                                    if (previous && previous != source[i] && (preserveContext[source[i]] || preserveContext[previous])) {
                                        // A ground pair observed elsewhere does not make this stack a transition.
                                        if ((preserveContext[source[i]] && !fitsTransition(source[i], groundAt(sx + nx, sy + ny), previous))
                                            || (preserveContext[previous] && from
                                                && !fitsTransition(
                                                    previous, groundAt(int((from - 1) % sw) - dx, int((from - 1) / sw) - dy), source[i]
                                                ))) {
                                            cell = 0;
                                            changed = true;
                                            break;
                                        }
                                    }
                                }
                                if (cell && hasManualBorders) {
                                    for (int dy = -1; dy <= 1 && cell; ++dy) {
                                        for (int dx = -1; dx <= 1 && cell; ++dx) {
                                            const int nx = x + dx, ny = y + dy;
                                            if ((inside(nx, ny) && selected[ny * windowSide + nx]) || left + nx < 0 || top + ny < 0
                                                || left + nx >= int(width) || top + ny >= int(height)) {
                                                continue;
                                            }
                                            const auto outside = dest(nx, ny);
                                            if (!result.grounds[outside] || (!provenance[outside] && !groupOf(i))) {
                                                continue;
                                            }
                                            if (manualBorder(result.labels[outside]) && source[i] != result.grounds[dest(x, y)]) {
                                                cell = 0;
                                                changed = true;
                                            }
                                            if (manualBorder(sample.cells[i]) && sx + nx >= 0 && sy + ny >= 0 && sx + nx < int(sw)
                                                && sy + ny < int(sh)) {
                                                const auto neighbour = source[src(nx, ny)];
                                                if (neighbour && neighbour != result.grounds[outside]) {
                                                    cell = 0;
                                                    changed = true;
                                                }
                                            }
                                        }
                                    }
                                }
                                const auto group = groupOf(i);
                                if (!cell || !group) {
                                    continue;
                                }
                                bool whole = true;
                                for (auto member = group; member && whole; member = nextMember[member - 1]) {
                                    whole = includes(member - 1);
                                }
                                if (whole && !walkways.empty()) {
                                    if (const auto deck = walkways.find(group); deck != walkways.end()) {
                                        whole = !deck->second.landings.empty() && std::ranges::all_of(deck->second.landings, includes);
                                        if (whole && refineQuilt && group == i + 1) {
                                            // Keep an easy-to-fit deck from crowding out the other sampled shapes.
                                            whole = uint64_t(deck->second.copies) * deck->second.cellsPerCopy < examinedCells;
                                        }
                                    }
                                }
                                if (!whole) {
                                    // Reject the entire footprint when either cut removes a part or landing.
                                    for (auto member = group; member; member = nextMember[member - 1]) {
                                        const int mx = int((member - 1) % sw) - sx, my = int((member - 1) / sw) - sy;
                                        if (inside(mx, my)) {
                                            selected[my * windowSide + mx] = 0;
                                        }
                                    }
                                    changed = true;
                                }
                            }
                        }
                    } while (changed);

                    const auto proposedGround = [&](int x, int y) -> uint16_t {
                        if (left + x < 0 || left + x >= int(width) || top + y < 0 || top + y >= int(height)) {
                            return 0;
                        }
                        const auto i = dest(x, y);
                        return inside(x, y) && selected[y * windowSide + x] ? source[src(x, y)] : provenance[i] ? result.grounds[i] : 0;
                    };
                    const auto proposedAtIndex = [&](size_t i) { return proposedGround(int(i % width) - left, int(i / width) - top); };
                    Fragment clipped {};
                    int64_t score = -overlapPenalty * overlapError;
                    for (int y = 0; y < ph; ++y) {
                        for (int x = 0; x < pw; ++x) {
                            if (!selected[y * windowSide + x]) {
                                continue;
                            }
                            const auto old = result.grounds[dest(x, y)], ground = source[src(x, y)];
                            --delta[old];
                            ++delta[ground];
                            touched.push_back(old);
                            touched.push_back(ground);
                            score += provenance[dest(x, y)] ? 1 : 5;
                            if (guided) {
                                const auto j = dest(x, y);
                                const auto kind = groundClass[ground];
                                if (guide.depth[j] > 1 && guide.classes[j] != kind && (guide.guidesWater || kind != GuideClass::Water)) {
                                    const bool crossesCoast = (kind == GuideClass::Water) != (guide.classes[j] == GuideClass::Water);
                                    score -= (crossesCoast ? 4 : 2) * (guide.depth[j] - 1);
                                }
                            }
                            // Cutting through a uniform area invents a terrain edge.
                            // Score the entire cut, including the perimeter of the window.
                            for (unsigned direction = 0; direction < offsets.size(); ++direction) {
                                const auto [dx, dy] = offsets[direction];
                                const int nx = x + dx, ny = y + dy;
                                if ((inside(nx, ny) && selected[ny * windowSide + nx]) || left + nx < 0 || top + ny < 0
                                    || left + nx >= int(width) || top + ny >= int(height)) {
                                    continue;
                                }
                                const auto outside = dest(nx, ny);
                                const auto from = provenance[outside];
                                // Zone boundaries join grounds the sample may never place side by side.
                                if (guide.zonesLand && !allowed(ground, result.grounds[outside], direction)) {
                                    score -= 24;
                                }
                                if (!from) {
                                    const auto fill = result.grounds[outside];
                                    if (refineQuilt && fill != ground && water(ground) && water(fill)
                                        && groundAt(sx + nx, sy + ny) == ground) {
                                        // A patch ending in the middle of a bog also creates a
                                        // visible cut against the provisional water brush.
                                        score -= 18;
                                    }
                                    continue;
                                }
                                const auto previous = result.grounds[outside];
                                const auto expected = sx + nx >= 0 && sx + nx < int(sw) && sy + ny >= 0 && sy + ny < int(sh)
                                    ? source[size_t(sy + ny) * sw + sx + nx]
                                    : 0;
                                if (previous && previous != ground) {
                                    const auto priorNeighbour = groundAt(int((from - 1) % sw) - dx, int((from - 1) / sw) - dy);
                                    // An edge borrowed from either source can be straight or stepped.
                                    // If both sources were interior here, the cut itself drew the edge.
                                    if (old != ground && !groupOf(src(x, y))) {
                                        if (refineQuilt && water(ground) == water(previous)) {
                                            score -= 18 * (expected == ground) + 18 * (priorNeighbour == previous);
                                        } else {
                                            constexpr int straightRunLimit = 6;
                                            int run = 1;
                                            for (const int step : {-1, 1}) {
                                                for (int k = step; run < straightRunLimit; k += step) {
                                                    const int tx = dx == 0 ? k : 0, ty = dy == 0 ? k : 0;
                                                    if (proposedGround(x + tx, y + ty) != ground
                                                        || proposedGround(nx + tx, ny + ty) != previous) {
                                                        break;
                                                    }
                                                    ++run;
                                                }
                                            }
                                            if (run == straightRunLimit) {
                                                score -= 36;
                                            }
                                        }
                                    }
                                    // Check both the incoming patch and the existing quilt. Once a
                                    // cut strands a footprint on a scrap of water it cannot be cleaned up.
                                    if ((water(ground) && (!expected || expected == ground)
                                         && enclosedFragment(proposedAtIndex, dest(x, y), ground, width, height, clipped))
                                        || (water(previous) && priorNeighbour == previous
                                            && enclosedFragment(proposedAtIndex, outside, previous, width, height, clipped))) {
                                        score -= 48;
                                    }
                                }
                                if (previous && previous != expected) {
                                    score -= previous != ground && (!expected || expected == ground) ? 6 : 2;
                                }
                            }
                        }
                    }
                    // Balance reached ground frequencies against the guide, or the whole sample on the legacy path.
                    for (const auto ground : touched) {
                        if (const auto change = std::exchange(delta[ground], 0)) {
                            const auto kind = guided ? classIndex(groundClass[ground]) : 0;
                            const auto target = guide.zonesLand
                                ? int64_t(sourceCounts[ground]) * examinedClassCounts[kind] / std::max(1u, sourceClassCounts[kind])
                                : int64_t(sourceCounts[ground]) * examinedCells / int64_t(occupied.size());
                            const auto old = int64_t(placedCounts[ground]) - target;
                            score += 3 * (std::abs(old) - std::abs(old + change));
                        }
                    }
                    touched.clear();
                    if (score > bestScore) {
                        bestScore = score;
                        best = selected;
                        bestSx = sx;
                        bestSy = sy;
                    }
                }

                for (int y = 0; y < ph; ++y) {
                    for (int x = 0; x < pw; ++x) {
                        if (!best[y * windowSide + x]) {
                            continue;
                        }
                        const auto i = size_t(bestSy + y) * sw + bestSx + x, j = dest(x, y);
                        --placedCounts[result.grounds[j]];
                        result.grounds[j] = source[i];
                        ++placedCounts[source[i]];
                        result.labels[j] = sample.cells[i];
                        result.atomic[j] = groupOf(i) != 0;
                        provenance[j] = uint32_t(i + 1);
                    }
                }
                for (int y = 0; y < ph; ++y) {
                    for (int x = 0; x < pw; ++x) {
                        const auto i = size_t(bestSy + y) * sw + bestSx + x;
                        if (!best[y * windowSide + x] || groupOf(i) != i + 1) {
                            continue;
                        }
                        const auto found = walkways.find(uint32_t(i + 1));
                        if (found == walkways.end()) {
                            continue;
                        }
                        auto& deck = found->second;
                        ++deck.copies;
                        for (const auto shore : deck.landings) {
                            result.atomic[dest(int(shore % sw) - bestSx, int(shore / sw) - bestSy)] = 1;
                        }
                    }
                }
            }
        }

        // Reset small pieces in the opposite medium to provisional fill. The neighbourhood
        // fill below can adapt these cells to any adjacent quilted terrain.
        uint16_t landFill = classFill[landClass];
        if (guide.zonesLand) {
            for (size_t k = 1; k < classFill.size(); ++k) {
                if (k != waterClass && sourceCounts[classFill[k]] > sourceCounts[landFill]) {
                    landFill = classFill[k];
                }
            }
        }
        if (guide.guidesWater && landFill && classFill[waterClass]) {
            constexpr size_t speckSize = 64;
            std::vector<uint8_t> seen(size_t(count), 0);
            std::vector<uint32_t> members;
            members.reserve(size_t(count));
            for (size_t start = 0; start < seen.size(); ++start) {
                if (start % 4096 == 0 && stop.stop_requested()) {
                    return std::unexpected(ExampleError::Cancelled);
                }
                if (seen[start] || !result.grounds[start]) {
                    continue;
                }
                const bool wet = water(result.grounds[start]);
                members.assign(1, uint32_t(start));
                seen[start] = 1;
                bool atomic = false;
                size_t against = 0;
                for (size_t head = 0; head < members.size(); ++head) {
                    const auto cell = members[head];
                    atomic |= result.atomic[cell] != 0 || (sealSeaChannels && inSeaChannel(cell));
                    against += (guide.classes[cell] == GuideClass::Water) != wet;
                    for (const auto [dx, dy] : offsets) {
                        const auto next = neighbour(cell, dx, dy, width, height);
                        if (next && !seen[*next] && result.grounds[*next] && water(result.grounds[*next]) == wet) {
                            seen[*next] = 1;
                            members.push_back(uint32_t(*next));
                        }
                    }
                }
                if (atomic || members.size() >= speckSize || 2 * against <= members.size()) {
                    continue;
                }
                for (const auto cell : members) {
                    const auto target = guide.classes[cell] == GuideClass::Water ? 0 : classFill[classIndex(guide.classes[cell])];
                    const auto ground = wet ? (target ? target : landFill) : classFill[waterClass];
                    result.grounds[cell] = ground;
                    result.labels[cell] = baseLabel[ground];
                    provenance[cell] = 0;
                }
            }
        }
        // Count the edges a ground would break next to the current neighbours of a cell.
        const auto conflicts = [&](size_t i, uint16_t ground) {
            int count = 0;
            for (unsigned direction = 0; direction < offsets.size(); ++direction) {
                const auto [dx, dy] = offsets[direction];
                if (const auto next = neighbour(i, dx, dy, width, height)) {
                    count += !allowed(ground, result.grounds[*next], direction);
                }
            }
            return count;
        };
        // Switch a cell to the plain ground that breaks the fewest edges, if that is fewer than now.
        const auto settle = [&](size_t i, uint64_t random) {
            auto fewest = conflicts(i, result.grounds[i]);
            uint16_t best = 0;
            for (size_t n = 1; n < stride && fewest; ++n) {
                const auto ground = uint16_t((random + n) % (stride - 1) + 1);
                if (!baseLabel[ground] || sample.grounds[ground - 1].walkway || (sealSeaChannels && inSeaChannel(i) && !water(ground))) {
                    continue;
                }
                if (const auto count = conflicts(i, ground); count < fewest) {
                    fewest = count;
                    best = ground;
                }
            }
            if (best) {
                result.grounds[i] = best;
                result.labels[i] = baseLabel[best];
            }
            return best != 0;
        };

        // Continue the sampled neighbourhood into holes left by rejected cuts.
        // With learned borders, a zoned or channelled quilt only replaces initial fill that no longer
        // fits and resolves stacks below. Elsewhere the fill also continues ground across cut lines,
        // which would otherwise stay as straight notches of initial fill.
        std::vector<uint32_t> pending;
        constexpr uint32_t queued = std::numeric_limits<uint32_t>::max();
        const auto enqueue = [&](size_t i) {
            if (result.grounds[i] && !provenance[i]) {
                provenance[i] = queued;
                pending.push_back(uint32_t(i));
            }
        };
        for (size_t i = 0; i < provenance.size(); ++i) {
            if (i % 4096 == 0 && stop.stop_requested()) {
                return std::unexpected(ExampleError::Cancelled);
            }
            if (provenance[i] && provenance[i] != queued) {
                for (const auto [dx, dy] : offsets) {
                    if (const auto next = neighbour(i, dx, dy, width, height)) {
                        enqueue(*next);
                    }
                }
            }
        }
        for (size_t head = 0; head < pending.size(); ++head) {
            if (head % 4096 == 0 && stop.stop_requested()) {
                return std::unexpected(ExampleError::Cancelled);
            }
            const auto i = pending[head];
            const auto random = at(seed, x0 + i % width, y0 + i / width, z);
            std::array<uint16_t, 4> adjacent {};
            std::array<uint16_t, 9> context {};
            std::array<uint32_t, 9> continuations {};
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    const auto next = neighbour(i, dx, dy, width, height);
                    if ((!dx && !dy) || !next) {
                        continue;
                    }
                    const auto from = provenance[*next];
                    if (from && from != queued) {
                        const auto slot = (dy + 1) * 3 + dx + 1;
                        context[slot] = result.grounds[*next];
                        if (const auto continuation = neighbour(from - 1, -dx, -dy, sw, sh)) {
                            continuations[slot] = uint32_t(*continuation + 1);
                        }
                    }
                }
            }
            for (unsigned direction = 0; direction < offsets.size(); ++direction) {
                const auto [dx, dy] = offsets[direction];
                if (const auto next = neighbour(i, dx, dy, width, height)) {
                    adjacent[direction] = result.grounds[*next];
                    enqueue(*next);
                }
            }
            const bool misfit = conflicts(i, result.grounds[i]) != 0;
            if (hasManualBorders && !misfit && !refineQuilt) {
                continue;
            }

            int bestScore = 0;
            uint32_t best = 0;
            const auto consider = [&](uint32_t candidate) {
                if (!candidate) {
                    return;
                }
                const auto from = candidate - 1;
                const auto ground = source[from];
                if (!ground || groupOf(from) || walkway(from) || (sealSeaChannels && inSeaChannel(i) && !water(ground))) {
                    return;
                }
                if (ground != result.grounds[i] && !misfit
                    && (preserveContext[ground] || preserveContext[result.grounds[i]]
                        || std::ranges::any_of(adjacent, [&](auto next) { return preserveContext[next]; }))) {
                    return;
                }
                for (unsigned direction = 0; direction < adjacent.size(); ++direction) {
                    if (!allowed(ground, adjacent[direction], direction)) {
                        return;
                    }
                }
                int score = 1;
                for (int slot = 0; slot < int(context.size()); ++slot) {
                    if (context[slot]) {
                        if (const auto next = neighbour(from, slot % 3 - 1, slot / 3 - 1, sw, sh)) {
                            score += source[*next] == context[slot] ? 3 : -1;
                        }
                    }
                }
                if (score > bestScore) {
                    bestScore = score;
                    best = candidate;
                }
            };
            for (size_t n = 0; n < continuations.size(); ++n) {
                consider(continuations[(random + n) % continuations.size()]);
            }
            for (unsigned n = 0; n < 16; ++n) {
                consider(occupied[mix(random + n) % occupied.size()] + 1);
            }
            if (best) {
                provenance[i] = best;
                result.grounds[i] = source[best - 1];
                result.labels[i] = baseLabel[result.grounds[i]];
            } else if (misfit) {
                settle(i, random);
            }
        }
        std::ranges::replace(provenance, queued, 0u);
        // A cell filled early can still clash with a later neighbour.
        constexpr int settlePasses = 4;
        for (int pass = 0; pass < settlePasses; ++pass) {
            bool changed = false;
            for (size_t i = 0; i < result.grounds.size(); ++i) {
                if (i % 4096 == 0 && stop.stop_requested()) {
                    return std::unexpected(ExampleError::Cancelled);
                }
                if (result.grounds[i] && !result.atomic[i] && settle(i, at(seed, x0 + uint32_t(i % width), y0 + uint32_t(i / width), z))) {
                    provenance[i] = 0;
                    changed = true;
                }
            }
            if (!changed) {
                break;
            }
        }
        // Compare each water brush separately: bog and open water can have very
        // different shapes even when both were mapped to the Water class.
        struct ShoreDensity {
            uint32_t area = 0, edges = 0;
        };
        const auto shoreDensity = [&](std::span<const uint16_t> grounds, uint32_t w, uint32_t h) {
            std::vector<ShoreDensity> density(stride);
            for (size_t i = 0; i < grounds.size() && !stop.stop_requested(); ++i) {
                const auto ground = grounds[i];
                if (!water(ground)) {
                    continue;
                }
                ++density[ground].area;
                for (const auto [dx, dy] : offsets) {
                    const auto next = neighbour(i, dx, dy, w, h);
                    density[ground].edges += next && grounds[*next] && grounds[*next] != ground;
                }
            }
            return density;
        };
        const auto canReplaceStack = [&](size_t i) {
            const auto label = result.labels[i];
            // A single-item manual stack is entirely border. Keep mixed stacks
            // and footprint parts, including protected walkway landings, intact.
            return !result.atomic[i]
                && (!label || !sample.labels[label - 1].items.front()
                    || (manualBorder(label) && !sample.labels[label - 1].blocking && !sample.labels[label - 1].items[1]));
        };
        const auto resetStack = [&](size_t i) {
            result.labels[i] = baseLabel[result.grounds[i]];
            provenance[i] = 0;
        };
        const bool hasWater
            = std::ranges::any_of(sample.grounds, [](const auto& ground) { return ground.naturalClass == uint8_t(StyleKind::Water); });
        const auto learnedShore = hasWater ? shoreDensity(source, sw, sh) : std::vector<ShoreDensity> {};
        size_t waterBrushes = 0;
        for (size_t ground = 1; ground < learnedShore.size(); ++ground) {
            waterBrushes += learnedShore[ground].area && sample.grounds[ground - 1].brush;
        }
        const bool mixedWater = waterBrushes > 1;
        const auto splitsShore = [&](size_t i, uint16_t ground, bool sameMedium = false) {
            // Even bits are cardinal neighbours. A continuous 8-cell ring path
            // keeps those neighbours connected when the centre changes ground.
            constexpr std::array ring {std::pair {1, 0},  std::pair {1, 1},   std::pair {0, 1},  std::pair {-1, 1},
                                       std::pair {-1, 0}, std::pair {-1, -1}, std::pair {0, -1}, std::pair {1, -1}};
            unsigned same = 0;
            for (size_t j = 0; j < ring.size(); ++j) {
                const auto [dx, dy] = ring[j];
                const auto next = neighbour(i, dx, dy, width, height);
                same |= unsigned(
                            next && result.grounds[*next]
                            && (sameMedium ? water(result.grounds[*next]) == water(ground) : result.grounds[*next] == ground)
                        )
                    << j;
            }
            constexpr unsigned cardinal = 0x55;
            const auto start = same & cardinal;
            unsigned connected = std::bit_floor(start);
            for (size_t step = 0; step < ring.size() && (connected & start) != start; ++step) {
                connected |= ((connected << 1) | (connected >> 1) | (connected << 7) | (connected >> 7)) & same;
            }
            return (connected & start) != start;
        };
        const auto shoreEdge
            = [&](std::span<const uint16_t> grounds, size_t i, int dx, int dy, uint32_t w, uint32_t h, uint16_t shore, bool wet) {
                  const auto next = neighbour(i, dx, dy, w, h);
                  return next && grounds[i] && grounds[*next] && (grounds[i] == shore) == wet && (grounds[*next] == shore) != wet;
              };
        const auto countRun = [&](std::span<const uint16_t> grounds, size_t i, int dx, int dy, uint32_t w, uint32_t h, uint16_t shore,
                                  bool wet, int step, int limit) {
            int run = 0;
            while (run < limit) {
                const int distance = (run + 1) * step;
                const auto next = neighbour(i, dy * distance, dx * distance, w, h);
                if (!next || !shoreEdge(grounds, *next, dx, dy, w, h, shore, wet)) {
                    break;
                }
                ++run;
            }
            return run;
        };
        if (hasWater) {
            constexpr int longestMeasuredRun = 24;
            std::vector<int> runLimit(stride, 4);
            for (const auto i : occupied) {
                if (stop.stop_requested()) {
                    return std::unexpected(ExampleError::Cancelled);
                }
                const auto shore = source[i];
                if (!learnedShore[shore].edges || runLimit[shore] == longestMeasuredRun) {
                    continue;
                }
                for (const auto [dx, dy] : offsets) {
                    if (shoreEdge(source, i, dx, dy, sw, sh, shore, true) && !countRun(source, i, dx, dy, sw, sh, shore, true, -1, 1)) {
                        const int run = countRun(source, i, dx, dy, sw, sh, shore, true, 1, longestMeasuredRun - 1);
                        runLimit[shore] = std::max(runLimit[shore], 1 + run);
                    }
                }
            }
            const auto grounded = std::ranges::count_if(result.grounds, [](auto ground) { return ground != 0; });
            // Round patch-sized corners first, then clean up narrow tips and notches.
            // Mixed water brushes get a second sweep: rounding one brush reshapes the other's shore.
            constexpr std::array radii {6, 4, 2, 1, 6, 4, 2, 1};
            std::vector<uint32_t> minimumArea(stride);
            std::vector<uint16_t> before;
            const auto passes = std::span(radii).first(mixedWater ? radii.size() : radii.size() / 2);
            for (size_t pass = 0; pass < passes.size(); ++pass) {
                const int radius = passes[pass];
                if (stop.stop_requested()) {
                    return std::unexpected(ExampleError::Cancelled);
                }
                auto output = shoreDensity(result.grounds, width, height);
                std::vector<uint8_t> rough(stride);
                std::vector<int> areaBias(stride);
                for (size_t ground = 1; ground < stride; ++ground) {
                    const auto expected = int64_t(learnedShore[ground].area) * grounded;
                    if (pass == 0) {
                        // Keep underrepresented water from losing any more area
                        // and give well-represented shores a small rounding margin.
                        const auto nearTarget = uint32_t(95 * expected / (100 * int64_t(occupied.size())));
                        minimumArea[ground] = std::min(output[ground].area, nearTarget);
                    }
                    rough[ground] = learnedShore[ground].edges && !preserveContext[ground]
                        && uint64_t(output[ground].edges) * learnedShore[ground].area
                            > uint64_t(learnedShore[ground].edges) * output[ground].area;
                    if (rough[ground]) {
                        const auto actual = int64_t(output[ground].area) * int64_t(occupied.size());
                        areaBias[ground]
                            = int(std::clamp((expected - actual) * (3 * radius * radius + 1) / actual, int64_t(-radius), int64_t(radius)));
                    }
                }
                if (std::ranges::none_of(rough, [](auto value) { return value != 0; })) {
                    break;
                }
                before = result.grounds;
                for (size_t i = 0; i < before.size() && !stop.stop_requested(); ++i) {
                    const auto current = before[i];
                    if (!current || preserveContext[current] || sample.grounds[current - 1].walkway || !canReplaceStack(i)
                        || (water(current) && output[current].area <= minimumArea[current]) || (sealSeaChannels && inSeaChannel(i))) {
                        continue;
                    }
                    std::array<uint16_t, offsets.size()> adjacent {};
                    for (size_t direction = 0; direction < offsets.size(); ++direction) {
                        const auto [dx, dy] = offsets[direction];
                        if (const auto next = neighbour(i, dx, dy, width, height)) {
                            adjacent[direction] = result.grounds[*next];
                        }
                    }
                    uint16_t best = 0;
                    int bestVotes = 0;
                    const auto currentVotes = std::ranges::count(adjacent, current);
                    for (size_t j = 0; j < adjacent.size(); ++j) {
                        const auto candidate = adjacent[j];
                        if (!candidate || candidate == current || preserveContext[candidate] || sample.grounds[candidate - 1].walkway
                            || (!rough[current] && !rough[candidate]) || (radius == 1 && currentVotes > 1)
                            || std::ranges::contains(std::span(adjacent).first(j), candidate)) {
                            continue;
                        }
                        bool fits = true;
                        for (unsigned direction = 0; direction < adjacent.size(); ++direction) {
                            fits &= adjacent[direction] && allowed(candidate, adjacent[direction], direction);
                        }
                        if (!fits) {
                            continue;
                        }
                        const auto shore = rough[current] ? current : candidate;
                        int same = 0, opposite = 0;
                        for (int dy = -radius; dy <= radius; ++dy) {
                            for (int dx = -radius; dx <= radius; ++dx) {
                                if (dx * dx + dy * dy > radius * radius) {
                                    continue;
                                }
                                if (const auto next = neighbour(i, dx, dy, width, height); next && before[*next]) {
                                    ((before[*next] == shore) == (current == shore) ? same : opposite)++;
                                }
                            }
                        }
                        const int votes = int(std::ranges::count(adjacent, candidate));
                        const auto bias = current == shore ? -areaBias[shore] : areaBias[shore];
                        if (opposite + bias > same && votes >= currentVotes && votes > bestVotes) {
                            best = candidate;
                            bestVotes = votes;
                        }
                    }
                    if (!best) {
                        continue;
                    }
                    if (water(current)) {
                        // Leave the last few tiles of a pond to the whole-component
                        // cleanup below. Trimming it one tile at a time can leave
                        // a speck pinned in place by a retained stack.
                        std::array<size_t, fragmentLimit + 1> pond {};
                        const auto liveGround = [&](size_t cell) { return result.grounds[cell]; };
                        if (enclosedFragment(liveGround, i, current, width, height, pond) == pond.size()) {
                            continue;
                        }
                    }
                    if (water(current) && currentVotes > 1 && splitsShore(i, current)) {
                        continue;
                    }
                    const auto shore = rough[current] ? current : best;
                    const bool wet = best == shore;
                    bool longEdge = false;
                    for (size_t direction = 0; direction < offsets.size(); ++direction) {
                        if ((adjacent[direction] == shore) == wet || runLimit[shore] == longestMeasuredRun) {
                            continue;
                        }
                        const auto [dx, dy] = offsets[direction];
                        // Keep some room below the sample's longest straight
                        // edge so the filter does not turn every corner into a flat seam.
                        const int limit = std::max(4, 2 * runLimit[shore] / 3);
                        const int backward = countRun(result.grounds, i, dx, dy, width, height, shore, wet, -1, limit);
                        const int forward = countRun(result.grounds, i, dx, dy, width, height, shore, wet, 1, limit - backward);
                        longEdge |= backward + forward == limit;
                    }
                    if (longEdge) {
                        continue;
                    }
                    std::array<size_t, 8> neighbouringBorders {};
                    size_t borderCount = 0;
                    bool protectedContext = false;
                    for (int dy = -1; dy <= 1; ++dy) {
                        for (int dx = -1; dx <= 1; ++dx) {
                            const auto next = neighbour(i, dx, dy, width, height);
                            if ((!dx && !dy) || !next || !result.grounds[*next]) {
                                continue;
                            }
                            const auto ground = result.grounds[*next];
                            if (preserveContext[ground] || sample.grounds[ground - 1].walkway) {
                                protectedContext = true;
                            }
                            if (manualBorder(result.labels[*next])) {
                                protectedContext |= !canReplaceStack(*next);
                                neighbouringBorders[borderCount++] = *next;
                            }
                        }
                    }
                    if (!protectedContext) {
                        output[current].area -= water(current);
                        output[best].area += water(best);
                        result.grounds[i] = best;
                        resetStack(i);
                        for (const auto cell : std::span(neighbouringBorders).first(borderCount)) {
                            resetStack(cell);
                        }
                    }
                }
            }
        }
        // Measure small features against the water brush they border. On land,
        // different grass and dirt brushes still form a single island or spur.
        constexpr uint32_t land = uint32_t(std::numeric_limits<uint16_t>::max()) + 1;
        const auto phase = [&](uint16_t ground) -> uint32_t { return water(ground) || !ground ? ground : land; };
        struct Feature {
            size_t size = 0;
            size_t kind = 0;
            uint16_t shore = 0;
        };
        const auto featureAt = [&](std::span<const uint16_t> grounds, size_t i, uint32_t w, uint32_t h, Fragment& members) {
            const auto center = phase(grounds[i]);
            if (!center) {
                return Feature {};
            }
            const auto readPhase = [&](size_t cell) { return phase(grounds[cell]); };
            const auto size = enclosedFragment(readPhase, i, center, w, h, members);
            Feature feature;
            if (size) {
                if (*std::ranges::min_element(std::span(members).first(size)) != i) {
                    return feature;
                }
                feature = {size, size - 1, 0};
            } else {
                std::array<uint32_t, offsets.size()> adjacent {};
                size_t same = 0, attachment = 0;
                for (size_t direction = 0; direction < offsets.size(); ++direction) {
                    const auto [dx, dy] = offsets[direction];
                    const auto next = neighbour(i, dx, dy, w, h);
                    if (!next || !(adjacent[direction] = readPhase(*next))) {
                        return feature;
                    }
                    if (adjacent[direction] == center) {
                        ++same;
                        attachment = *next;
                    }
                }
                members[0] = i;
                if (same == 1) {
                    feature = {1, fragmentLimit, 0};
                    size_t links = 0;
                    for (const auto [dx, dy] : offsets) {
                        const auto next = neighbour(attachment, dx, dy, w, h);
                        if (!next || !grounds[*next]) {
                            return Feature {};
                        }
                        links += readPhase(*next) == center;
                    }
                    if (links == 2) {
                        members[1] = attachment;
                        feature = {2, fragmentLimit + 1, 0};
                    }
                } else if (center == land && same == 2 && adjacent[0] == adjacent[2] && adjacent[1] == adjacent[3]) {
                    // Opposite waters across a one-tile land strip.
                    feature = {1, fragmentLimit + 2, 0};
                }
            }
            if (!feature.size) {
                return feature;
            }
            for (const auto cell : std::span(members).first(feature.size)) {
                for (const auto [dx, dy] : offsets) {
                    const auto next = neighbour(cell, dx, dy, w, h);
                    if (!next || !grounds[*next]) {
                        return Feature {};
                    }
                    const auto adjacent = readPhase(*next);
                    if (adjacent == center) {
                        continue;
                    }
                    const auto shore = center == land ? uint16_t(adjacent) : uint16_t(center);
                    if (feature.shore && feature.shore != shore) {
                        return Feature {};
                    }
                    feature.shore = shore;
                }
            }
            return feature;
        };
        constexpr size_t kindsPerPhase = fragmentLimit + 3;
        using FeatureCounts = std::array<uint32_t, 2 * kindsPerPhase>;
        const auto kindOf = [&](const Feature& feature, uint16_t ground) { return feature.kind + (water(ground) ? 0 : kindsPerPhase); };
        const auto countFeatures = [&](std::span<const uint16_t> grounds, uint32_t w, uint32_t h) {
            std::vector<FeatureCounts> counts(stride);
            Fragment members {};
            for (size_t i = 0; i < grounds.size() && !stop.stop_requested(); ++i) {
                const auto feature = featureAt(grounds, i, w, h, members);
                if (feature.shore) {
                    ++counts[feature.shore][kindOf(feature, grounds[i])];
                }
            }
            return counts;
        };
        if (hasWater) {
            const auto learned = countFeatures(source, sw, sh);
            std::vector<uint8_t> usesSmallPools(stride);
            for (size_t shore = 1; shore < stride; ++shore) {
                uint64_t poolArea = 0;
                for (size_t size = 1; size <= fragmentLimit; ++size) {
                    poolArea += size * learned[shore][size - 1];
                }
                // Preserve fine shoreline detail when small pools are common in this brush.
                usesSmallPools[shore] = 256 * poolArea >= learnedShore[shore].area;
            }
            const auto groupInsidePool = [&](size_t cell, std::span<const size_t> cells) {
                const auto copied = provenance[cell];
                const auto root = copied ? groupOf(copied - 1) : 0;
                if (!root || groupSizes[root - 1] > cells.size()) {
                    return false;
                }
                for (auto member = root; member; member = nextMember[member - 1]) {
                    const int dx = int((member - 1) % sw) - int((copied - 1) % sw);
                    const int dy = int((member - 1) / sw) - int((copied - 1) / sw);
                    const auto next = neighbour(cell, dx, dy, width, height);
                    if (!next || !std::ranges::contains(cells, *next) || provenance[*next] != member || !result.atomic[*next]) {
                        return false;
                    }
                }
                return true;
            };
            // Removing a tip can expose a shorter tip or an enclosed pool.
            const int cleanupPasses = mixedWater ? 6 : 3;
            for (int pass = 0; pass < cleanupPasses; ++pass) {
                const auto density = shoreDensity(result.grounds, width, height);
                auto excess = countFeatures(result.grounds, width, height);
                for (size_t shore = 1; shore < stride; ++shore) {
                    const auto& original = learnedShore[shore];
                    const auto& generated = density[shore];
                    for (size_t kind = 0; original.area && kind < excess[shore].size(); ++kind) {
                        if (usesSmallPools[shore]
                            || (kind % kindsPerPhase >= fragmentLimit
                                && uint64_t(generated.edges) * original.area <= uint64_t(original.edges) * generated.area)) {
                            excess[shore][kind] = 0;
                            continue;
                        }
                        const auto limit = (uint64_t(learned[shore][kind]) * generated.area + original.area / 2) / original.area;
                        excess[shore][kind] -= uint32_t(std::min<uint64_t>(excess[shore][kind], limit));
                    }
                }
                bool changed = false;
                Fragment members {};
                for (size_t i = 0; i < result.grounds.size() && !stop.stop_requested(); ++i) {
                    const auto feature = featureAt(result.grounds, i, width, height, members);
                    if (!feature.shore || preserveContext[feature.shore]) {
                        continue;
                    }
                    auto& remaining = excess[feature.shore][kindOf(feature, result.grounds[i])];
                    const auto cells = std::span(members).first(feature.size);
                    const bool enclosedWater = mixedWater && water(result.grounds[i]) && feature.kind < fragmentLimit;
                    if (!remaining || std::ranges::any_of(cells, [&](auto cell) {
                            const auto ground = result.grounds[cell];
                            // A sampled object that lies wholly inside the pool goes with it.
                            return (result.atomic[cell] && (!enclosedWater || !groupInsidePool(cell, cells))) || preserveContext[ground]
                                || sample.grounds[ground - 1].walkway || (sealSeaChannels && inSeaChannel(cell));
                        })) {
                        continue;
                    }
                    struct Edge {
                        uint16_t ground;
                        unsigned direction;
                    };
                    std::array<Edge, fragmentLimit * offsets.size()> edges;
                    size_t edgeCount = 0;
                    for (const auto cell : cells) {
                        for (unsigned direction = 0; direction < offsets.size(); ++direction) {
                            const auto [dx, dy] = offsets[direction];
                            const auto next = *neighbour(cell, dx, dy, width, height);
                            if (!std::ranges::contains(cells, next)) {
                                edges[edgeCount++] = {result.grounds[next], direction};
                            }
                        }
                    }
                    const auto boundary = std::span(edges).first(edgeCount);
                    uint16_t replacement = 0;
                    size_t bestVotes = 0;
                    for (const auto& edge : boundary) {
                        const auto candidate = edge.ground;
                        if (phase(candidate) == phase(result.grounds[i]) || preserveContext[candidate]
                            || sample.grounds[candidate - 1].walkway
                            || (cells.size() > 1 && (!allowed(candidate, candidate, 0) || !allowed(candidate, candidate, 1)))) {
                            continue;
                        }
                        const auto votes = size_t(std::ranges::count(boundary, candidate, &Edge::ground));
                        if (votes > bestVotes && std::ranges::all_of(boundary, [&](const Edge& other) {
                                return allowed(candidate, other.ground, other.direction);
                            })) {
                            replacement = candidate;
                            bestVotes = votes;
                        }
                    }
                    if (replacement) {
                        changed = true;
                        --remaining;
                        for (const auto cell : cells) {
                            result.grounds[cell] = replacement;
                            result.atomic[cell] = 0;
                            resetStack(cell);
                        }
                    }
                }
                if (!changed || stop.stop_requested()) {
                    break;
                }
            }
        }
        // The quilt can soften the coast. Leave the outer sea ring and inter-island channels open.
        if (sealSeaFrame || sealSeaChannels) {
            for (uint32_t y = 0; y < height; ++y) {
                for (uint32_t x = 0; x < width; ++x) {
                    const auto i = size_t(y) * width + x;
                    if (((sealSeaFrame && inSeaFrame(x, y)) || (sealSeaChannels && inSeaChannel(i))) && result.grounds[i]
                        && !water(result.grounds[i]) && !result.atomic[i]) {
                        result.grounds[i] = classFill[waterClass];
                        resetStack(i);
                    }
                }
            }
        }
        const auto refineSeaShore = [&] {
            if (!mixedWater) {
                return;
            }
            const auto openSea = std::ranges::find(sample.grounds, "sea", &ExemplarGround::name);
            if (openSea != sample.grounds.end()) {
                const auto sea = uint16_t(openSea - sample.grounds.begin() + 1);
                auto [area, edges] = shoreDensity(result.grounds, width, height)[sea];
                const auto before = result.grounds;
                const auto grounded = count - std::ranges::count(before, 0);
                const auto seaBudget = uint32_t(grounded * 3 / 1000);
                const auto minimumArea = area - std::min(area, seaBudget);
                const auto maximumArea = area + seaBudget;
                const int landBudget = int(grounded / 800);
                int landChange = 0;
                const auto bog = [&](uint16_t ground) { return ground != sea && water(ground) && sample.grounds[ground - 1].brush; };
                const auto editable = [&](size_t i) {
                    const auto ground = result.grounds[i];
                    return ground && !result.atomic[i] && (!preserveContext[ground] || bog(ground)) && !sample.grounds[ground - 1].walkway
                        && !(sealSeaFrame && inSeaFrame(uint32_t(i % width), uint32_t(i / width))) && !inSeaChannel(i);
                };
                const auto narrow = [&](std::span<const uint16_t> grounds, size_t i, unsigned axis, bool seaOnly) {
                    const auto [dx, dy] = offsets[axis];
                    const auto phase = [&](uint16_t ground) { return seaOnly ? ground == sea : water(ground); };
                    const auto same = [&](int distance) {
                        const auto j = neighbour(i, dx * distance, dy * distance, width, height);
                        return !j || !grounds[*j] || phase(grounds[*j]) == phase(grounds[i]);
                    };
                    const bool back = same(-1), forward = same(1);
                    return !(back && forward) && !(back && same(-2)) && !(forward && same(2));
                };
                constexpr int longRun = 6;
                struct Runs {
                    uint32_t total = 0, longRuns = 0, longEdges = 0;
                };
                const auto shoreRuns = [&](std::span<const uint16_t> grounds, uint32_t w, uint32_t h) {
                    Runs runs;
                    for (size_t i = 0; i < grounds.size() && !stop.stop_requested(); ++i) {
                        if (grounds[i] != sea) {
                            continue;
                        }
                        for (const auto [dx, dy] : offsets) {
                            if (shoreEdge(grounds, i, dx, dy, w, h, sea, true) && !countRun(grounds, i, dx, dy, w, h, sea, true, -1, 1)) {
                                const auto length = 1 + countRun(grounds, i, dx, dy, w, h, sea, true, 1, int(std::max(w, h)));
                                ++runs.total;
                                runs.longRuns += length >= longRun;
                                runs.longEdges += length >= longRun ? length : 0;
                            }
                        }
                    }
                    return runs;
                };
                const auto sampleRuns = shoreRuns(source, sw, sh);
                const auto sampleEdges = learnedShore[sea].edges;
                auto runs = shoreRuns(result.grounds, width, height);
                const auto tooStraight = [&] {
                    return uint64_t(runs.longRuns) * sampleRuns.total > uint64_t(sampleRuns.longRuns) * runs.total
                        || uint64_t(runs.longEdges) * sampleEdges > uint64_t(sampleRuns.longEdges) * edges;
                };
                constexpr size_t poolLimit = 12;
                constexpr size_t shelfLimit = longRun - 1;
                enum class Edit { Pool, JoinPool, ExtendSea, Round, ShortenRun, BreakRun };
                const auto shortensRun = [](Edit edit) { return edit == Edit::ShortenRun || edit == Edit::BreakRun; };
                const auto reshape = [&](std::span<const size_t> cells, Edit edit, std::optional<unsigned> crossAxis = {}) {
                    const auto first = cells.front();
                    const bool wet = result.grounds[first] == sea;
                    const auto tiles = int(cells.size());
                    const auto nextArea = wet ? area - tiles : area + tiles;
                    if (nextArea < minimumArea || nextArea > maximumArea || ((edit == Edit::ExtendSea || edit == Edit::JoinPool) && wet)) {
                        return false;
                    }
                    struct Edge {
                        size_t cell;
                        uint16_t ground;
                        unsigned direction;
                    };
                    std::array<Edge, poolLimit * std::tuple_size_v<std::remove_cvref_t<decltype(offsets)>>> boundary;
                    size_t size = 0;
                    int opposite = 0;
                    int waterTiles = 0;
                    for (const auto cell : cells) {
                        waterTiles += water(result.grounds[cell]);
                        for (unsigned direction = 0; direction < offsets.size(); ++direction) {
                            const auto [dx, dy] = offsets[direction];
                            const auto next = neighbour(cell, dx, dy, width, height);
                            if (!next || !result.grounds[*next]) {
                                return false;
                            }
                            const auto ground = result.grounds[*next];
                            if (std::ranges::contains(cells, *next)) {
                                continue;
                            }
                            boundary[size++] = {cell, ground, direction};
                            opposite += (ground == sea) != wet;
                        }
                    }
                    const auto outside = std::span(boundary).first(size);
                    const auto savedEdges = 2 * opposite - int(size);
                    if ((edit == Edit::Round && savedEdges <= 0)
                        || ((edit == Edit::ExtendSea || edit == Edit::ShortenRun) && savedEdges < 0)
                        || (edit == Edit::BreakRun && savedEdges < -2)) {
                        return false;
                    }
                    if (edit == Edit::JoinPool) {
                        // Across a thin divider, join pools without covering their water.
                        // Confirm the sea neighbours do not already connect around it.
                        if (opposite < 2 || !splitsShore(first, sea)) {
                            return false;
                        }
                        std::array<size_t, 4> neighbours;
                        size_t neighbourCount = 0;
                        for (const auto& edge : outside) {
                            if (edge.ground == sea) {
                                const auto [dx, dy] = offsets[edge.direction];
                                neighbours[neighbourCount++] = *neighbour(first, dx, dy, width, height);
                            }
                        }
                        const auto waterSides = std::span(neighbours).first(neighbourCount);
                        std::array<size_t, 63> members;
                        const auto liveGround = [&](size_t i) { return result.grounds[i]; };
                        if (!std::ranges::any_of(waterSides, [&](size_t i) {
                                const auto pool = std::span(members).first(enclosedFragment(liveGround, i, sea, width, height, members));
                                return !pool.empty()
                                    && std::ranges::any_of(waterSides, [&](size_t side) { return !std::ranges::contains(pool, side); });
                            })) {
                            return false;
                        }
                    }
                    // For a single-cell edit, the old runs through its four sides are distinct.
                    // Prefer cuts that retire a long segment instead of nibbling along its end.
                    int retiredEdges = 0, retiredRuns = 0, runChange = 0;
                    if (shortensRun(edit)) {
                        for (const auto& [cell, ground, direction] : outside) {
                            if ((ground == sea) == wet) {
                                continue;
                            }
                            const auto [dx, dy] = offsets[direction];
                            const auto back = countRun(result.grounds, cell, dx, dy, width, height, sea, wet, -1, longRun);
                            const auto forward = countRun(result.grounds, cell, dx, dy, width, height, sea, wet, 1, longRun);
                            runChange += int(back > 0) + int(forward > 0) - 1;
                            if (1 + back + forward >= longRun) {
                                retiredEdges += 1 + (back < longRun ? back : 0) + (forward < longRun ? forward : 0);
                                retiredRuns += 1 - int(back >= longRun) - int(forward >= longRun);
                            }
                        }
                        if (retiredEdges < (savedEdges < 0 ? longRun - 1 : 1)) {
                            return false;
                        }
                    }
                    std::array<uint16_t, poolLimit> prior;
                    for (size_t i = 0; i < cells.size(); ++i) {
                        prior[i] = result.grounds[cells[i]];
                    }
                    const auto tryGround = [&](uint16_t candidate) -> bool {
                        if ((candidate == sea) == wet || !baseLabel[candidate] || sample.grounds[candidate - 1].walkway
                            || (preserveContext[candidate] && !bog(candidate))
                            || (cells.size() > 1 && (!allowed(candidate, candidate, 0) || !allowed(candidate, candidate, 1)))) {
                            return false;
                        }
                        const int delta = waterTiles - (water(candidate) ? tiles : 0);
                        if (std::abs(landChange + delta) > landBudget || (edit == Edit::BreakRun && savedEdges < 0 && delta != 0)) {
                            return false;
                        }
                        for (const auto cell : cells) {
                            // Measure across the shelf. Check both snapshots so repeated
                            // edits cannot shave a broad feature down to an eligible tip.
                            const auto fitsWidth = [&](bool seaOnly) {
                                const auto phase = [&](uint16_t ground) { return seaOnly ? ground == sea : water(ground); };
                                const auto thin = [&](unsigned axis) {
                                    return phase(before[cell]) == phase(result.grounds[cell]) && narrow(before, cell, axis, seaOnly)
                                        && narrow(result.grounds, cell, axis, seaOnly);
                                };
                                return crossAxis ? thin(*crossAxis) : thin(0) || thin(1);
                            };
                            // Swamp keeps the water class but can still cover an open sea pool.
                            // A run break moves a single edge cell and keeps the sea connected.
                            if ((water(result.grounds[cell]) != water(candidate) && !fitsWidth(false))
                                || (wet && !shortensRun(edit) && !fitsWidth(true))) {
                                return false;
                            }
                        }
                        if (!std::ranges::all_of(outside, [&](const auto& edge) {
                                return allowed(candidate, edge.ground, edge.direction);
                            })) {
                            return false;
                        }
                        size_t changed = 0;
                        for (const auto cell : cells) {
                            const auto ground = result.grounds[cell];
                            if ((edit != Edit::Pool && water(ground) && splitsShore(cell, ground))
                                || (edit != Edit::JoinPool && water(ground) != water(candidate) && splitsShore(cell, ground, true))) {
                                break;
                            }
                            result.grounds[cell] = candidate;
                            ++changed;
                        }
                        int newRuns = 0;
                        bool growsStraight = false;
                        if (changed == cells.size()) {
                            for (const auto& [cell, ground, direction] : outside) {
                                if ((ground == sea) != wet) {
                                    continue;
                                }
                                const auto [dx, dy] = offsets[direction];
                                const auto back = countRun(result.grounds, cell, dx, dy, width, height, sea, !wet, -1, longRun - 1);
                                const auto forward
                                    = countRun(result.grounds, cell, dx, dy, width, height, sea, !wet, 1, longRun - 1 - back);
                                growsStraight |= back + forward == longRun - 1;
                                newRuns += 1 - int(back > 0) - int(forward > 0);
                            }
                        }
                        if (changed != cells.size() || growsStraight) {
                            for (size_t i = 0; i < changed; ++i) {
                                result.grounds[cells[i]] = prior[i];
                            }
                            return false;
                        }
                        for (const auto cell : cells) {
                            resetStack(cell);
                        }
                        area = nextArea;
                        edges -= savedEdges;
                        landChange += delta;
                        if (shortensRun(edit)) {
                            runs.longEdges -= retiredEdges;
                            runs.longRuns -= retiredRuns;
                            runs.total += runChange + newRuns;
                        }
                        return true;
                    };
                    if (!wet) {
                        return tryGround(sea);
                    }
                    // Changing one water brush into another can retire an enclosed sea
                    // pocket without filling any water or moving the inland depth bands.
                    for (uint32_t candidate = 1; candidate < stride; ++candidate) {
                        if (bog(uint16_t(candidate)) && tryGround(uint16_t(candidate))) {
                            return true;
                        }
                    }
                    return std::ranges::any_of(outside, [&](const auto& edge) { return tryGround(edge.ground); });
                };
                const auto liveGround = [&](size_t i) { return result.grounds[i]; };
                for (size_t i = 0; i < count && !stop.stop_requested(); ++i) {
                    if (result.grounds[i] != sea || i < width || result.grounds[i - width] == sea || !editable(i)) {
                        continue;
                    }
                    std::array<size_t, poolLimit> members;
                    const auto pool = std::span(members).first(enclosedFragment(liveGround, i, sea, width, height, members));
                    if (!pool.empty() && i == *std::ranges::min_element(pool) && std::ranges::all_of(pool, editable)) {
                        reshape(pool, Edit::Pool);
                    }
                }
                const auto sweep = [&](Edit edit) {
                    if (shortensRun(edit)) {
                        runs = shoreRuns(result.grounds, width, height);
                    }
                    for (size_t i = 0; i < count && !stop.stop_requested(); ++i) {
                        const auto ground = result.grounds[i];
                        if (shortensRun(edit) && !tooStraight()) {
                            break;
                        }
                        const bool wet = ground == sea;
                        if (!editable(i) || ((edit == Edit::ExtendSea || edit == Edit::JoinPool) && wet)) {
                            continue;
                        }
                        if (!std::ranges::any_of(offsets, [&](const auto& direction) {
                                const auto [dx, dy] = direction;
                                return shoreEdge(result.grounds, i, dx, dy, width, height, sea, wet);
                            })) {
                            continue;
                        }
                        if (reshape(std::span(&i, 1), edit) || shortensRun(edit) || edit == Edit::JoinPool) {
                            continue;
                        }
                        for (unsigned axis = 0; axis < 2; ++axis) {
                            const auto [dx, dy] = offsets[axis];
                            std::array<size_t, shelfLimit> shelf {i};
                            size_t length = 1;
                            for (; length < shelf.size(); ++length) {
                                const auto j = neighbour(shelf[length - 1], dx, dy, width, height);
                                if (!j || (result.grounds[*j] == sea) != (ground == sea) || !editable(*j)) {
                                    break;
                                }
                                shelf[length] = *j;
                            }
                            while (length > 1 && !reshape(std::span(shelf).first(length), edit, 1 - axis)) {
                                --length;
                            }
                            if (length > 1) {
                                break;
                            }
                        }
                    }
                };
                sweep(Edit::JoinPool);
                sweep(Edit::ExtendSea);
                sweep(Edit::ShortenRun);
                sweep(Edit::BreakRun);
                sweep(Edit::ExtendSea);
                sweep(Edit::Round);
                // Expansion makes room in the sea-area budget for breaking runs
                // that remain after rounding.
                for (int pass = 0; pass < 2 && !stop.stop_requested(); ++pass) {
                    sweep(Edit::ExtendSea);
                    sweep(Edit::BreakRun);
                }
            }
        };
        std::vector<uint8_t> buildingOnlyLabel;
        std::vector<uint8_t> buildingCells;
        const auto placeBuildings = [&] {
            // Keep the original quilt and its coast repair intact. Replace the loose
            // building material only after they have finished shaping the terrain.
            const auto canGroupWithFloor = [&](uint16_t id) {
                const auto& ground = sample.grounds[id - 1];
                return !ground.walkway && ground.naturalClass != uint8_t(StyleKind::Rock)
                    && ground.naturalClass != uint8_t(StyleKind::Water) && !ground.name.ends_with("drawbridge")
                    && !ground.name.ends_with("mountain") && !ground.name.starts_with("mountain ");
            };
            const auto builtFloor = [&](uint16_t id) { return id && sample.grounds[id - 1].naturalClass == 255 && canGroupWithFloor(id); };
            const auto ungroupedFloor = [&](size_t i) { return !learnedGroup(i) && builtFloor(source[i]); };
            if (sample.groups.empty() || !std::ranges::any_of(occupied, ungroupedFloor)) {
                return;
            }
            const auto underlayGround = [&](uint16_t ground) {
                return ground && canGroupWithFloor(ground) && !builtFloor(ground) && !sample.grounds[ground - 1].blocking;
            };
            uint16_t fallback = 0;
            for (size_t ground = 1; ground < stride; ++ground) {
                if (underlayGround(uint16_t(ground)) && sourceCounts[ground] > sourceCounts[fallback]) {
                    fallback = uint16_t(ground);
                }
            }
            if (!fallback) {
                return;
            }

            // Recover the missing floor and its wall stacks, joining any learned
            // fragments that meet the recovered footprint.
            auto buildingGroups = sample.groups;
            std::vector<uint8_t> excludedGroup(source.size() + 1);
            for (const auto i : occupied) {
                if (learnedGroup(i) && !canGroupWithFloor(source[i])) {
                    excludedGroup[learnedGroup(i)] = 1;
                }
            }
            {
                const auto root = [&](uint32_t i) {
                    while (buildingGroups[i - 1] != i) {
                        i = buildingGroups[i - 1] = buildingGroups[buildingGroups[i - 1] - 1];
                    }
                    return i;
                };
                const auto forAdjacent = [&](uint32_t i, const auto& visit) {
                    for (int dy = -1; dy <= 1; ++dy) {
                        for (int dx = -1; dx <= 1; ++dx) {
                            const int x = int(i % sw) + dx, y = int(i / sw) + dy;
                            if ((dx || dy) && x >= 0 && x < int(sw) && y >= 0 && y < int(sh)) {
                                const auto next = uint32_t(y) * sw + x;
                                if (source[next]) {
                                    visit(next);
                                }
                            }
                        }
                    }
                };
                for (const auto i : occupied) {
                    if (ungroupedFloor(i)) {
                        buildingGroups[i] = i + 1;
                        // Walls can sit on natural ground. Include one ring of blocking
                        // stacks so neighboring terrain never extends the footprint.
                        forAdjacent(i, [&](uint32_t next) {
                            if (!buildingGroups[next] && sample.labels[sample.cells[next] - 1].blocking
                                && canGroupWithFloor(source[next])) {
                                buildingGroups[next] = next + 1;
                            }
                        });
                    }
                }
                for (const auto i : occupied) {
                    if (buildingGroups[i] && !learnedGroup(i)) {
                        forAdjacent(i, [&](uint32_t next) {
                            if (!buildingGroups[next] || !canGroupWithFloor(source[next]) || excludedGroup[learnedGroup(next)]) {
                                return;
                            }
                            const auto a = root(i + 1), b = root(next + 1);
                            buildingGroups[std::max(a, b) - 1] = std::min(a, b);
                        });
                    }
                }
                for (const auto i : occupied) {
                    if (buildingGroups[i]) {
                        buildingGroups[i] = root(i + 1);
                    }
                }
            }
            struct Building {
                std::vector<std::pair<uint32_t, uint32_t>> cells;
                uint32_t left, top, right = 0, bottom = 0;
                size_t floor = 0;
                std::array<uint32_t, zoneCount> surroundings {};
            };
            std::vector<uint32_t> indices(source.size());
            std::vector<Building> buildings;
            for (const auto i : occupied) {
                if (builtFloor(source[i]) && !excludedGroup[learnedGroup(i)]) {
                    auto& index = indices[buildingGroups[i] - 1];
                    if (!index) {
                        buildings.push_back(Building {{}, sw, sh});
                        index = uint32_t(buildings.size());
                    }
                    ++buildings[index - 1].floor;
                }
            }
            // The repair pass can still use labels sampled elsewhere in the terrain.
            buildingOnlyLabel.resize(sample.labels.size() + 1, 1);
            for (const auto i : occupied) {
                if (!buildingGroups[i] || !indices[buildingGroups[i] - 1]) {
                    buildingGroups[i] = 0;
                    buildingOnlyLabel[sample.cells[i]] = 0;
                    continue;
                }
                auto& b = buildings[indices[buildingGroups[i] - 1] - 1];
                b.cells.emplace_back(i, 0);
                b.left = std::min(b.left, i % sw);
                b.right = std::max(b.right, i % sw);
                b.top = std::min(b.top, i / sw);
                b.bottom = std::max(b.bottom, i / sw);
                for (const auto [dx, dy] : offsets) {
                    const int x = int(i % sw) + dx, y = int(i / sw) + dy;
                    if (x >= 0 && x < int(sw) && y >= 0 && y < int(sh)) {
                        const auto j = uint32_t(y) * sw + x;
                        if (source[j] && !buildingGroups[j] && canGroupWithFloor(source[j]) && !builtFloor(source[j])) {
                            ++b.surroundings[classIndex(exemplarZoneClass(sample.grounds[source[j] - 1].naturalClass))];
                        }
                    }
                }
            }

            // Restore terrain under the quilted floors and wall pieces. Seed from
            // the guide and the adjoining dry terrain, then extend through the holes.
            std::vector<uint8_t> cleared(count);
            std::vector<uint32_t> holes, fill;
            for (size_t i = 0; i < count; ++i) {
                if (i % 4096 == 0 && stop.stop_requested()) {
                    return;
                }
                const bool buildingPiece = provenance[i] && buildingGroups[provenance[i] - 1];
                const bool looseFloor = !result.atomic[i] && builtFloor(result.grounds[i]);
                if (result.grounds[i] && !water(result.grounds[i]) && (buildingPiece || looseFloor)) {
                    cleared[i] = 1;
                    result.grounds[i] = 0;
                    result.atomic[i] = 0;
                    resetStack(i);
                    holes.push_back(uint32_t(i));
                }
            }
            for (const auto i : holes) {
                uint16_t ground = guide.zonesLand ? classFill[classIndex(guide.classes[i])] : 0;
                if (!underlayGround(ground)) {
                    ground = 0;
                }
                for (const auto [dx, dy] : offsets) {
                    const auto next = neighbour(i, dx, dy, width, height);
                    if (!ground && next && !cleared[*next] && underlayGround(result.grounds[*next])) {
                        const auto candidate = result.grounds[*next];
                        ground = candidate;
                    }
                }
                if (ground) {
                    result.grounds[i] = ground;
                    fill.push_back(i);
                }
            }
            for (size_t head = 0; head < fill.size(); ++head) {
                const auto i = fill[head];
                for (const auto [dx, dy] : offsets) {
                    const auto next = neighbour(i, dx, dy, width, height);
                    if (next && cleared[*next] && !result.grounds[*next]) {
                        result.grounds[*next] = result.grounds[i];
                        fill.push_back(uint32_t(*next));
                    }
                }
            }
            for (const auto i : holes) {
                if (!result.grounds[i]) {
                    result.grounds[i] = fallback;
                }
                resetStack(i);
            }

            std::vector<uint8_t> available(count);
            uint64_t writableCells = 0;
            std::array<int32_t, zoneCount> zoneSurplus {};
            for (size_t i = 0; i < count; ++i) {
                writableCells += writable(i);
                const auto ground = result.grounds[i];
                available[i] = ground && writable(i) && !result.atomic[i] && canGroupWithFloor(ground)
                    && !sample.grounds[ground - 1].blocking && (!guided || guide.classes[i] != GuideClass::Water);
                if (guide.zonesLand && ground) {
                    ++zoneSurplus[classIndex(groundClass[ground])];
                    --zoneSurplus[classIndex(guide.classes[i])];
                }
            }
            // Large footprints have fewer fitting positions. Give them first choice
            // and leave a tile of clearance between sampled buildings.
            const auto attemptsPerCopy = std::clamp<size_t>(sample.cells.size() / (4 * buildings.size()), 24, 512);
            std::ranges::stable_sort(buildings, std::greater {}, &Building::floor);
            for (auto& b : buildings) {
                const auto bw = b.right - b.left + 1, bh = b.bottom - b.top + 1;
                if (bw + 2 > width || bh + 2 > height) {
                    continue;
                }
                for (auto& [i, offset] : b.cells) {
                    offset = (i / sw - b.top) * width + i % sw - b.left;
                }
                const auto preferred = GuideClass(std::ranges::max_element(b.surroundings) - b.surroundings.begin());
                auto stream = at(seed ^ 0x34e1cb7260f5a8d9ULL, x0 + b.left, y0 + b.top, z);
                const auto copies = (writableCells + stream % sample.cells.size()) / sample.cells.size();
                for (uint64_t copy = 0; copy < copies && !stop.stop_requested(); ++copy) {
                    size_t best = 0;
                    int bestScore = -1;
                    for (size_t attempt = 0; attempt < attemptsPerCopy; ++attempt) {
                        stream = mix(stream + 0x9e3779b97f4a7c15ULL);
                        const auto x = 1 + uint32_t(stream) % (width - bw - 1);
                        const auto y = 1 + uint32_t(stream >> 32) % (height - bh - 1);
                        const auto origin = size_t(y) * width + x;
                        int score = 0;
                        for (const auto [i, offset] : b.cells) {
                            const auto j = origin + offset;
                            if (!available[j]) {
                                score = -1;
                                break;
                            }
                            score += 2 * cleared[j];
                            if (guide.zonesLand) {
                                const auto zone = guide.classes[j];
                                // The generic land class includes sampled floors.
                                score += zone == GuideClass::Land ? 4 : 2 * int(zone == preferred);
                                const auto actual = groundClass[result.grounds[j]];
                                // Prefer to cover overrepresented terrain before using a site
                                // whose ground already agrees with the guide.
                                score += 4 * int(zone != actual && zoneSurplus[classIndex(actual)] > 0);
                            }
                        }
                        if (score > bestScore) {
                            best = origin;
                            bestScore = score;
                        }
                    }
                    if (!best) {
                        break;
                    }
                    for (const auto [i, offset] : b.cells) {
                        const auto j = best + offset;
                        result.grounds[j] = source[i];
                        result.labels[j] = sample.cells[i];
                        result.atomic[j] = 1;
                        if (guide.zonesLand && classFill[classIndex(GuideClass::Shore)]) {
                            if (buildingCells.empty()) {
                                buildingCells.resize(count);
                            }
                            buildingCells[j] = 1;
                        }
                        // The matching pass must keep a stamped building's original stack.
                        provenance[j] = 0;
                        for (int dy = -1; dy <= 1; ++dy) {
                            for (int dx = -1; dx <= 1; ++dx) {
                                available[size_t(int(j) + dy * int(width) + dx)] = 0;
                            }
                        }
                    }
                }
            }

            // The provisional fill above only steers the placement. Under the cleared cells left
            // uncovered, grow the adjoining terrain inward along jittered distances, so a terrain
            // boundary carries on irregularly instead of tracing the old building's outline.
            using Front = std::tuple<uint32_t, uint32_t, uint16_t>;
            std::priority_queue<Front, std::vector<Front>, std::greater<>> front;
            const auto step = [&](size_t i) {
                return uint32_t(1 + at(seed ^ 0x51ed2707ULL, x0 + uint32_t(i % width), y0 + uint32_t(i / width), z) % 4);
            };
            for (const auto i : holes) {
                cleared[i] = !result.atomic[i];
            }
            for (const auto i : holes) {
                for (const auto [dx, dy] : offsets) {
                    const auto next = neighbour(i, dx, dy, width, height);
                    if (cleared[i] && next && !cleared[*next] && !result.atomic[*next] && underlayGround(result.grounds[*next])) {
                        front.emplace(step(i), i, result.grounds[*next]);
                    }
                }
            }
            while (!front.empty()) {
                const auto [distance, i, ground] = front.top();
                front.pop();
                if (!cleared[i]) {
                    continue;
                }
                cleared[i] = 0;
                result.grounds[i] = ground;
                resetStack(i);
                for (const auto [dx, dy] : offsets) {
                    if (const auto next = neighbour(i, dx, dy, width, height); next && cleared[*next]) {
                        front.emplace(distance + step(*next), uint32_t(*next), ground);
                    }
                }
            }
        };
        // A raw mountain base in a water-mapped swamp needs its sampled stack.
        // Restore the neighbouring water brush where the quilt left the base exposed.
        if (!walkwayTrim.empty()) {
            const auto waterBrush = [&](uint16_t ground) { return water(ground) && sample.grounds[ground - 1].brush; };
            uint16_t fallback = 0;
            std::vector<uint8_t> rawWaterBase(stride);
            for (size_t g = 1; g < stride; ++g) {
                const auto& ground = sample.grounds[g - 1];
                rawWaterBase[g] = water(uint16_t(g)) && !ground.brush && ground.blocking && ground.name.ends_with("mountain");
                if (waterBrush(uint16_t(g)) && sourceCounts[g] > sourceCounts[fallback]) {
                    fallback = uint16_t(g);
                }
            }
            for (size_t i = 0; fallback && i < count; ++i) {
                if (i % 4096 == 0 && stop.stop_requested()) {
                    return std::unexpected(ExampleError::Cancelled);
                }
                if (!rawWaterBase[result.grounds[i]]) {
                    continue;
                }
                const auto label = result.labels[i];
                if (result.atomic[i] && label && sample.labels[label - 1].items.front()) {
                    continue;
                }
                auto ground = fallback;
                for (const auto [dx, dy] : offsets) {
                    if (const auto next = neighbour(i, dx, dy, width, height); next && waterBrush(result.grounds[*next])) {
                        ground = result.grounds[*next];
                        break;
                    }
                }
                result.grounds[i] = ground;
                result.atomic[i] = 0;
                resetStack(i);
            }
        }
        std::map<uint32_t, ExemplarStack> additions;
        const bool repairManualBorders = hasManualBorders && sw >= 3 && sh >= 3 && width >= 3 && height >= 3;
        if (!repairManualBorders) {
            refineSeaShore();
        }
        if (repairManualBorders) {
            // Fill the canvas from matching neighbourhoods and repair bare edges
            // on quilted cells whose original neighbourhood changed.
            const auto neighbourhood = [](std::span<const uint16_t> grounds, size_t i, size_t row) {
                return std::array {grounds[i - row - 1], grounds[i - row],     grounds[i - row + 1], grounds[i - 1],      grounds[i],
                                   grounds[i + 1],       grounds[i + row - 1], grounds[i + row],     grounds[i + row + 1]};
            };
            using Stencil = std::array<uint16_t, 9>;
            using Stack = std::tuple<Stencil, bool, uint16_t>;
            // A configuration the sample never shows exactly can still be one it edges: the
            // centre ground, which neighbours differ from it and the one ground they all show,
            // as an auto-border sees it.
            using Pattern = std::tuple<uint16_t, uint8_t, uint16_t>;
            using Edge = std::tuple<Pattern, bool, uint16_t>;
            const auto patternOf = [](const Stencil& stencil) -> std::optional<Pattern> {
                uint8_t differs = 0;
                uint16_t other = 0;
                for (size_t k = 0, bit = 0; k < stencil.size(); ++k) {
                    if (k == stencil.size() / 2) {
                        continue;
                    }
                    if (stencil[k] != stencil[4]) {
                        if (other && stencil[k] != other) {
                            return std::nullopt;
                        }
                        other = stencil[k];
                        differs |= uint8_t(1u << bit);
                    }
                    ++bit;
                }
                // Like an auto-border, ignore a differing corner when a side next to it already differs.
                constexpr std::array<std::array<uint8_t, 3>, 4> corners {{{0, 1, 3}, {2, 1, 4}, {5, 3, 6}, {7, 4, 6}}};
                for (const auto [corner, first, second] : corners) {
                    if (differs & ((1u << first) | (1u << second))) {
                        differs &= uint8_t(~(1u << corner));
                    }
                }
                return differs ? std::optional {Pattern {stencil[4], differs, other}} : std::nullopt;
            };
            std::vector<Stack> stacks;
            std::vector<Edge> edges;
            stacks.reserve(occupied.size());
            for (const auto i : occupied) {
                if (!groupOf(i) && i % sw && i % sw + 1 < sw && i >= sw && i + sw < source.size()) {
                    const auto stencil = neighbourhood(source, i, sw);
                    if (std::ranges::find(stencil, 0) == stencil.end()) {
                        stacks.emplace_back(stencil, !manualBorder(sample.cells[i]), sample.cells[i]);
                        if (const auto pattern = patternOf(stencil)) {
                            edges.emplace_back(*pattern, !manualBorder(sample.cells[i]), sample.cells[i]);
                        }
                    }
                }
            }
            std::ranges::sort(stacks);
            std::ranges::sort(edges);
            // A stack the sample repeatedly shows at edges and never inside one ground (a mountain's rim
            // rock) is no decor to keep where the quilt left its cell surrounded by that ground.
            std::vector<uint8_t> edgeOnly(sample.labels.size() + 1);
            {
                std::vector<uint32_t> edgeCells(edgeOnly.size());
                std::vector<uint8_t> inside(edgeOnly.size());
                for (const auto i : occupied) {
                    if (i % sw && i % sw + 1 < sw && i >= sw && i + sw < source.size()) {
                        const auto stencil = neighbourhood(source, i, sw);
                        if (std::ranges::all_of(stencil, [&](auto next) { return next == stencil[4]; })) {
                            inside[sample.cells[i]] = 1;
                        } else if (std::ranges::find(stencil, 0) == stencil.end()) {
                            ++edgeCells[sample.cells[i]];
                        }
                    }
                }
                constexpr uint32_t repeated = 2;
                for (size_t label = 1; label < edgeOnly.size(); ++label) {
                    edgeOnly[label] = !inside[label] && edgeCells[label] >= repeated && sample.labels[label - 1].items.front();
                }
            }
            const auto stencilOf = [](const Stack& stack) -> const Stencil& { return std::get<0>(stack); };
            const auto patternKey = [](const Edge& edge) -> const Pattern& { return std::get<0>(edge); };
            // A tip the sample never shows and no stack can edge joins the ground around it.
            constexpr int erosionPasses = 3;
            for (int pass = 0; pass < erosionPasses && !stacks.empty(); ++pass) {
                bool changed = false;
                for (uint32_t y = 1; y + 1 < height; ++y) {
                    if (stop.stop_requested()) {
                        return std::unexpected(ExampleError::Cancelled);
                    }
                    for (uint32_t x = 1; x + 1 < width; ++x) {
                        const auto i = size_t(y) * width + x;
                        const auto ground = result.grounds[i];
                        if (!ground || result.atomic[i] || sample.grounds[ground - 1].walkway || (sealSeaFrame && inSeaFrame(x, y))
                            || (sealSeaChannels && inSeaChannel(i))) {
                            continue;
                        }
                        const auto stencil = neighbourhood(result.grounds, i, width);
                        uint16_t around = 0;
                        int most = 0;
                        for (size_t k = 0; k < stencil.size(); ++k) {
                            const auto count = int(std::ranges::count(stencil, stencil[k]));
                            if (stencil[k] != ground && count > most) {
                                most = count;
                                around = stencil[k];
                            }
                        }
                        constexpr int surrounded = 5;
                        if (most < surrounded || !around || !baseLabel[around] || sample.grounds[around - 1].walkway
                            || !std::ranges::equal_range(stacks, stencil, {}, stencilOf).empty()) {
                            continue;
                        }
                        if (const auto pattern = patternOf(stencil);
                            pattern && !std::ranges::equal_range(edges, *pattern, {}, patternKey).empty()) {
                            continue;
                        }
                        if (staggerPerimeter && !sealSeaChannels && !preserveContext[ground] && !preserveContext[around]) {
                            // An unsupported tip is only evidence for replacing its ground
                            // when the resulting natural edge occurs in the sample.
                            auto replacement = stencil;
                            replacement[4] = around;
                            const auto pattern = patternOf(replacement);
                            if (!std::ranges::binary_search(stacks, replacement, {}, stencilOf)
                                && (!pattern || std::ranges::equal_range(edges, *pattern, {}, patternKey).empty())) {
                                continue;
                            }
                        }
                        bool fits = true;
                        for (unsigned direction = 0; direction < offsets.size() && fits; ++direction) {
                            const auto [dx, dy] = offsets[direction];
                            fits = allowed(around, result.grounds[*neighbour(i, dx, dy, width, height)], direction);
                        }
                        // Mixed water brushes have distinct shores. A border repair
                        // can cut a sea channel and strand its wave stacks on either side.
                        if (fits && !(mixedWater && water(ground) && splitsShore(i, ground))) {
                            result.grounds[i] = around;
                            resetStack(i);
                            changed = true;
                        }
                    }
                }
                if (!changed) {
                    break;
                }
            }
            // Trim unsupported quilt tips before refining sea shores so that repairs
            // cannot rejoin a straight run. Rebuild the border stacks below.
            refineSeaShore();
            // In a mostly uniform dry sample, the overlapping quilt can copy the same
            // isolated dirt cells much more often than it copies the larger patches.
            const auto soil = classFill[classIndex(GuideClass::Dirt)];
            const auto canvas = classFill[classIndex(GuideClass::Grass)];
            const auto dryArea = occupied.size() - sourceClassCounts[waterClass];
            std::vector<std::pair<uint16_t, ExemplarStack>> strippedSoilBorder;
            if (guide.zonesLand && soil && canvas && 10 * sourceCounts[canvas] >= 9 * dryArea) {
                const auto isolated = [&](std::span<const uint16_t> grounds, size_t i, uint32_t pitch) {
                    return grounds[i - 1] != soil && grounds[i + 1] != soil && grounds[i - pitch] != soil && grounds[i + pitch] != soil;
                };
                const auto interior = [](size_t i, uint32_t pitch, size_t area) {
                    return i % pitch && i % pitch + 1 < pitch && i >= pitch && i + pitch < area;
                };
                size_t sampleSingles = 0, outputSingles = 0, outputSoil = 0;
                for (const auto i : occupied) {
                    sampleSingles += source[i] == soil && interior(i, sw, source.size()) && isolated(source, i, sw);
                }
                for (size_t i = 0; i < count; ++i) {
                    if (result.grounds[i] == soil) {
                        ++outputSoil;
                        outputSingles += interior(i, width, count) && isolated(result.grounds, i, width);
                    }
                }
                const auto target = size_t(uint64_t(outputSoil) * sampleSingles / sourceCounts[soil]);
                size_t excess = outputSingles - std::min(outputSingles, target);
                // A cell that only touches the canvas and soil can trade ground without changing other borders.
                // A sampled object part next to the cell keeps the border pieces of its sampled edge.
                const auto clearable = [&](size_t i) {
                    if (!interior(i, width, count) || !writable(i)) {
                        return false;
                    }
                    for (const auto row : {i - width, i, i + width}) {
                        if (result.atomic[row - 1] || result.atomic[row] || result.atomic[row + 1]) {
                            return false;
                        }
                    }
                    const auto stencil = neighbourhood(result.grounds, i, width);
                    return std::ranges::all_of(stencil, [&](auto g) { return g == canvas || g == soil; });
                };
                const auto open = [&](size_t i) { return clearable(i) && canReplaceStack(i); };
                const auto order = [&](size_t i) { return at(seed, x0 + uint32_t(i % width), y0 + uint32_t(i / width), z); };
                constexpr uint32_t neighbourhoodSide = 24;
                std::vector<size_t> traded;
                std::vector<size_t> donors, anchors;
                for (uint32_t top = 1; excess && top + 1 < height && !stop.stop_requested(); top += neighbourhoodSide) {
                    for (uint32_t left = 1; excess && left + 1 < width; left += neighbourhoodSide) {
                        donors.clear();
                        anchors.clear();
                        for (auto y = top; y < std::min(top + neighbourhoodSide, height - 1); ++y) {
                            for (auto x = left; x < std::min(left + neighbourhoodSide, width - 1); ++x) {
                                const auto i = size_t(y) * width + x;
                                if (result.grounds[i] == soil && open(i)) {
                                    anchors.push_back(i);
                                    if (isolated(result.grounds, i, width)) {
                                        donors.push_back(i);
                                    }
                                }
                            }
                        }
                        std::ranges::sort(anchors, {}, order);
                        std::ranges::sort(donors, {}, order);
                        for (const auto anchor : anchors) {
                            if (!excess || donors.empty()) {
                                break;
                            }
                            if (result.grounds[anchor] != soil) {
                                continue;
                            }
                            // Grow a few connected cells per anchor. Local transfers keep the
                            // depth-band proportions and the total amount of each ground.
                            auto tip = anchor;
                            const auto random = order(anchor);
                            for (unsigned step = 0; step < 1 + random % 4 && excess && !donors.empty(); ++step) {
                                const std::array adjacent {tip + 1, tip + width, tip - 1, tip - width};
                                const auto grow = [&](size_t i) {
                                    return result.grounds[i] == canvas && open(i)
                                        && unsigned(result.grounds[i - 1] == soil) + unsigned(result.grounds[i + 1] == soil)
                                            + unsigned(result.grounds[i - width] == soil) + unsigned(result.grounds[i + width] == soil)
                                        == 1;
                                };
                                size_t next = 0;
                                for (unsigned side = 0; side < offsets.size(); ++side) {
                                    const auto i = adjacent[(side + (random >> (8 + 2 * step))) % offsets.size()];
                                    if (grow(i)) {
                                        next = i;
                                        break;
                                    }
                                }
                                if (!next) {
                                    break;
                                }
                                const auto donor = donors.back();
                                donors.pop_back();
                                if (donor == tip || !isolated(result.grounds, donor, width)) {
                                    continue;
                                }
                                excess -= std::min(excess, size_t(1 + isolated(result.grounds, tip, width)));
                                result.grounds[donor] = canvas;
                                result.grounds[next] = soil;
                                resetStack(donor);
                                resetStack(next);
                                traded.insert(traded.end(), {donor, next});
                                tip = next;
                            }
                        }
                    }
                }
                // Nearby copies of one small sampled patch read as stamped. Move one cell of a
                // repeated shape so neighbouring patches differ and the amount of soil stays the same.
                constexpr size_t smallestShape = 4, largestShape = 16;
                constexpr uint32_t bucketSide = 32;
                constexpr unsigned attempts = 24;
                const uint32_t bucketsX = (width + bucketSide - 1) / bucketSide, bucketsY = (height + bucketSide - 1) / bucketSide;
                std::vector<std::vector<uint64_t>> seen(size_t(bucketsX) * bucketsY);
                const auto bucketOf = [&](size_t i) { return size_t(i / width / bucketSide) * bucketsX + i % width / bucketSide; };
                const auto nearby = [&](size_t bucket, uint64_t shape, uint32_t radius) {
                    const auto bx = uint32_t(bucket % bucketsX), by = uint32_t(bucket / bucketsX);
                    for (auto y = by - std::min(by, radius); y <= std::min(by + radius, bucketsY - 1); ++y) {
                        for (auto x = bx - std::min(bx, radius); x <= std::min(bx + radius, bucketsX - 1); ++x) {
                            if (std::ranges::contains(seen[size_t(y) * bucketsX + x], shape)) {
                                return true;
                            }
                        }
                    }
                    return false;
                };
                // Fall back to the sample's unbordered stacks when item metadata isn't supplied.
                std::vector<uint8_t> plainItems;
                if (!borderShapes) {
                    plainItems.resize(1u << 16);
                    for (const auto& entry : sample.labels) {
                        if (!entry.manualBorder) {
                            for (const auto id : entry.items) {
                                plainItems[id] = id != 0;
                            }
                        }
                    }
                }
                std::vector<ExemplarStack> objects(sample.labels.size() + 1), borders(objects.size());
                std::map<std::tuple<uint16_t, bool, ExemplarStack>, uint16_t> undecorated;
                for (size_t label = 1; label < objects.size(); ++label) {
                    const auto& entry = sample.labels[label - 1];
                    auto object = objects[label].begin(), border = borders[label].begin();
                    for (const auto id : entry.items) {
                        if (!id) {
                            break;
                        }
                        if (borderShapes ? (*borderShapes)[id] == ExemplarBorderShape::Item : plainItems[id] != 0) {
                            *object++ = id;
                        } else {
                            *border++ = id;
                        }
                    }
                    if (!objects[label].front() && !entry.blocking) {
                        undecorated.try_emplace({entry.ground, entry.manualBorder, entry.items}, uint16_t(label));
                    }
                }
                std::vector<uint16_t> plainLabel(objects.size());
                for (size_t label = 1; label < objects.size(); ++label) {
                    if (!objects[label].front()) {
                        continue;
                    }
                    const auto& entry = sample.labels[label - 1];
                    if (!borders[label].front()) {
                        plainLabel[label] = baseLabel[entry.ground];
                    } else if (const auto found = undecorated.find({entry.ground, entry.manualBorder, borders[label]});
                               found != undecorated.end()) {
                        plainLabel[label] = found->second;
                    }
                }
                const auto objectAt = [&](size_t i) { return objects[result.labels[i]].front() != 0; };
                constexpr std::array diagonalOffsets {std::pair {-1, -1}, std::pair {1, -1}, std::pair {-1, 1}, std::pair {1, 1}};
                const auto shapeOf = [&](std::span<const size_t> cells, size_t removed, size_t added) {
                    std::array<uint32_t, largestShape> codes {};
                    size_t n = 0;
                    auto left = width, top = height;
                    for (const auto i : cells) {
                        const auto cell = i == removed ? added : i;
                        left = std::min(left, uint32_t(cell % width));
                        top = std::min(top, uint32_t(cell / width));
                    }
                    for (const auto i : cells) {
                        const auto cell = i == removed ? added : i;
                        codes[n++] = (uint32_t(cell / width) - top) << 16 | (uint32_t(cell % width) - left);
                    }
                    std::ranges::sort(std::span {codes}.first(n));
                    uint64_t hash = 14695981039346656037ull;
                    for (size_t k = 0; k < n; ++k) {
                        hash = (hash ^ codes[k]) * 1099511628211ull;
                    }
                    return std::tuple {hash, left, top};
                };
                std::vector<size_t> attached;
                const auto shapeKeys = [&](auto shape, const auto& use) {
                    const auto [hash, left, top] = shape;
                    if (attached.empty()) {
                        return use(hash, count);
                    }
                    for (const auto i : attached) {
                        const auto x = uint32_t(i % width) - left, y = uint32_t(i / width) - top;
                        const auto offset = ((hash ^ x) * 1099511628211ull ^ y) * 1099511628211ull;
                        for (const auto id : objects[result.labels[i]]) {
                            if (!id) {
                                break;
                            }
                            if (use((offset ^ id) * 1099511628211ull, i)) {
                                return true;
                            }
                        }
                    }
                    return false;
                };
                const auto connectedWithout = [&](std::span<const size_t> cells, size_t removed, bool decorated) {
                    std::array<size_t, largestShape> reached {};
                    size_t found = 0;
                    reached[found++] = cells[0] == removed ? cells[1] : cells[0];
                    for (size_t k = 0; k < found; ++k) {
                        for (const auto i : cells) {
                            const auto gap = std::max(i, reached[k]) - std::min(i, reached[k]);
                            const bool diagonal = decorated && (gap == width - 1 || gap == width + 1)
                                && std::max(i % width, reached[k] % width) - std::min(i % width, reached[k] % width) == 1;
                            if (i != removed && (diagonal || gap == width || (gap == 1 && std::max(i, reached[k]) % width))
                                && std::ranges::find(reached.begin(), reached.begin() + found, i) == reached.begin() + found) {
                                reached[found++] = i;
                            }
                        }
                    }
                    return found + 1 == cells.size();
                };
                std::vector<uint8_t> visited(count);
                std::vector<size_t> part;
                const auto varyPatches = [&](bool decorated) {
                    for (size_t start = 0; start < count; ++start) {
                        if (start % 4096 == 0 && stop.stop_requested()) {
                            break;
                        }
                        if (result.grounds[start] != soil || visited[start]) {
                            continue;
                        }
                        part.assign(1, start);
                        visited[start] = 1;
                        for (size_t k = 0; k < part.size(); ++k) {
                            const auto visit = [&](int dx, int dy) {
                                if (const auto next = neighbour(part[k], dx, dy, width, height);
                                    next && result.grounds[*next] == soil && !visited[*next]) {
                                    visited[*next] = 1;
                                    part.push_back(*next);
                                }
                            };
                            for (const auto [dx, dy] : offsets) {
                                visit(dx, dy);
                            }
                            if (decorated) {
                                for (const auto [dx, dy] : diagonalOffsets) {
                                    visit(dx, dy);
                                }
                            }
                        }
                        if (part.size() < (decorated ? 3 : smallestShape) || part.size() > largestShape) {
                            continue;
                        }
                        attached.clear();
                        if (decorated) {
                            for (const auto i : part) {
                                if (!interior(i, width, count)) {
                                    continue;
                                }
                                for (const auto row : {i - width, i, i + width}) {
                                    for (const auto j : {row - 1, row, row + 1}) {
                                        if (objectAt(j) && !std::ranges::contains(attached, j)) {
                                            attached.push_back(j);
                                        }
                                    }
                                }
                            }
                            if (attached.empty()) {
                                continue;
                            }
                        }
                        const auto bucket = bucketOf(start);
                        const auto radius = decorated ? 2u : 1u;
                        auto shape = shapeOf(part, count, count);
                        const auto repeated
                            = [&](auto key) { return shapeKeys(key, [&](uint64_t hash, size_t) { return nearby(bucket, hash, radius); }); };
                        const auto canMove = [&](size_t i) {
                            if (!open(i)) {
                                return false;
                            }
                            if (decorated) {
                                for (const auto row : {i - width, i, i + width}) {
                                    if (objectAt(row - 1) || objectAt(row) || objectAt(row + 1)) {
                                        return false;
                                    }
                                }
                            }
                            return true;
                        };
                        const auto sides = [&](size_t i, size_t removed) {
                            return std::ranges::count_if(offsets, [&](const auto& step) {
                                const auto j = neighbour(i, step.first, step.second, width, height);
                                return j && *j != removed && result.grounds[*j] == soil;
                            });
                        };
                        const auto random = order(start);
                        bool duplicate = repeated(shape);
                        for (unsigned tried = 0, k = 0; duplicate && tried < attempts && k < part.size(); ++k) {
                            const auto removed = part[(k + random) % part.size()];
                            if (!canMove(removed) || !connectedWithout(part, removed, decorated)) {
                                continue;
                            }
                            for (size_t j = 0; j < part.size() * offsets.size() && tried < attempts; ++j) {
                                const auto from = part[(j / offsets.size() + (random >> 16)) % part.size()];
                                const auto [dx, dy] = offsets[(j + (random >> 32)) % offsets.size()];
                                const auto added = from == removed ? std::nullopt : neighbour(from, dx, dy, width, height);
                                if (!added || result.grounds[*added] != canvas || !canMove(*added)) {
                                    continue;
                                }
                                // Touching soil outside this patch would merge two patches.
                                const auto stencil = neighbourhood(result.grounds, *added, width);
                                const std::array around {*added - width - 1, *added - width, *added - width + 1,
                                                         *added - 1,         *added,         *added + 1,
                                                         *added + width - 1, *added + width, *added + width + 1};
                                bool merges = false;
                                for (size_t c = 0; c < around.size(); ++c) {
                                    merges |= stencil[c] == soil && std::ranges::find(part, around[c]) == part.end();
                                }
                                if (merges || (decorated && sides(*added, removed) > sides(removed, count))) {
                                    continue;
                                }
                                ++tried;
                                const auto reshaped = shapeOf(part, removed, *added);
                                if (repeated(reshaped)) {
                                    continue;
                                }
                                result.grounds[removed] = canvas;
                                result.grounds[*added] = soil;
                                resetStack(removed);
                                resetStack(*added);
                                traded.insert(traded.end(), {removed, *added});
                                visited[*added] = 1;
                                shape = reshaped;
                                duplicate = false;
                                break;
                            }
                        }
                        // A locked shape can use the sample's undecorated stack in place
                        // of a repeated object. Its ground and ordered border pieces stay intact.
                        if (decorated && duplicate) {
                            shapeKeys(shape, [&](uint64_t hash, size_t i) {
                                if (const auto plain = plainLabel[result.labels[i]];
                                    plain && !result.atomic[i] && writable(i) && nearby(bucket, hash, radius)) {
                                    result.labels[i] = plain;
                                }
                                return false;
                            });
                        }
                        shapeKeys(shape, [&](uint64_t hash, size_t) {
                            seen[bucket].push_back(hash);
                            return false;
                        });
                    }
                };
                varyPatches(false);
                // Decorated motifs can include diagonal dirt links. Count these as one patch,
                // using the object and its relative position as part of the shape.
                for (auto& bucket : seen) {
                    bucket.clear();
                }
                std::ranges::fill(visited, 0);
                varyPatches(true);
                // The sampled soil border reaches two cells into the canvas, and a quilted stack keeps
                // its outer pieces while its own neighbourhood is unchanged. Clear those pieces around
                // moved cells; the repair below borders the cells next to soil from their new stencil.
                // An item the sample also shows in a stack without border pieces is decor. A cleared
                // stack keeps its decor when the sample shows that decor on the canvas alone.
                // Otherwise the decor goes with the stranded border pieces.
                std::vector<uint16_t> decor;
                std::map<std::pair<ExemplarStack, bool>, uint16_t> plainStacks;
                for (size_t label = 1; label <= sample.labels.size(); ++label) {
                    if (const auto& entry = sample.labels[label - 1]; !entry.manualBorder) {
                        decor.insert(decor.end(), entry.items.begin(), std::ranges::find(entry.items, 0));
                        if (entry.ground == canvas) {
                            plainStacks.try_emplace({entry.items, entry.blocking}, uint16_t(label));
                        }
                    }
                }
                std::ranges::sort(decor);
                const auto withoutBorder = [&](size_t i) -> std::optional<uint16_t> {
                    const auto label = result.labels[i];
                    if (result.atomic[i] || !manualBorder(label) || sample.labels[label - 1].blocking) {
                        return std::nullopt;
                    }
                    ExemplarStack kept {};
                    std::ranges::copy_if(sample.labels[label - 1].items, kept.begin(), [&](auto id) {
                        return id && std::ranges::binary_search(decor, id);
                    });
                    const auto found = plainStacks.find({kept, false});
                    return found == plainStacks.end() ? baseLabel[canvas] : found->second;
                };
                // Some sample borders form decorative fragments on plain sand. Learn which
                // pieces normally outline soil, independently of rock and shoreline trim.
                std::map<uint16_t, std::pair<size_t, size_t>> contacts;
                for (const auto i : occupied) {
                    if (source[i] != canvas || !interior(i, sw, source.size())) {
                        continue;
                    }
                    const auto besideSoil = std::ranges::contains(neighbourhood(source, i, sw), soil);
                    for (const auto id : borders[sample.cells[i]]) {
                        if (!id) {
                            break;
                        }
                        auto& [near, total] = contacts[id];
                        near += besideSoil;
                        ++total;
                    }
                }
                strippedSoilBorder.resize(objects.size());
                for (size_t label = 1; label < objects.size(); ++label) {
                    const auto& entry = sample.labels[label - 1];
                    if (entry.ground != canvas || !entry.manualBorder || !borders[label].front()) {
                        continue;
                    }
                    // A blocking decoration can lose its trim only if its ordered
                    // items and collision match an unbordered sample on this ground.
                    const auto plain = plainStacks.find({objects[label], entry.blocking});
                    if (plain == plainStacks.end()) {
                        continue;
                    }
                    // Keep unrelated trim in mixed stacks, including sand details
                    // beneath a sampled object for which only a plain label exists.
                    auto& [replacement, trim] = strippedSoilBorder[label];
                    auto next = trim.begin();
                    for (const auto id : borders[label]) {
                        if (!id) {
                            break;
                        }
                        const auto [near, total] = contacts[id];
                        if (near >= 3 && near * 2 > total) {
                            replacement = plain->second;
                        } else {
                            *next++ = id;
                        }
                    }
                }
                // Pieces two cells from another ground, such as a mountain, edge that ground.
                constexpr int reach = 2;
                const auto soilOnly = [&](size_t i) {
                    const auto x = int(i % width), y = int(i / width);
                    for (auto ny = std::max(y - reach, 0); ny <= std::min(y + reach, int(height) - 1); ++ny) {
                        for (auto nx = std::max(x - reach, 0); nx <= std::min(x + reach, int(width) - 1); ++nx) {
                            if (const auto g = result.grounds[size_t(ny) * width + nx]; g != canvas && g != soil) {
                                return false;
                            }
                        }
                    }
                    return true;
                };
                for (const auto i : traded) {
                    const auto x = int(i % width), y = int(i / width);
                    for (auto ny = std::max(y - reach, 0); ny <= std::min(y + reach, int(height) - 1); ++ny) {
                        for (auto nx = std::max(x - reach, 0); nx <= std::min(x + reach, int(width) - 1); ++nx) {
                            const auto j = size_t(ny) * width + nx;
                            if (result.grounds[j] != canvas || !interior(j, width, count)
                                || !std::ranges::all_of(neighbourhood(result.grounds, j, width), [&](auto g) { return g == canvas; })
                                || !soilOnly(j)) {
                                continue;
                            }
                            if (const auto plain = withoutBorder(j)) {
                                result.labels[j] = *plain;
                            }
                        }
                    }
                }
            }
            placeBuildings();
            placeRockPlateau(
                sample, source, classFill[classIndex(GuideClass::Rock)], region, seed, stop, result, provenance, baseLabel, nextMember
            );
            // Growing specks into patches and stamping buildings can both leave straight,
            // one-cell-wide dirt runs. Widen them into adjacent plain terrain before
            // matching border stacks, keeping the dirt connected and footprints intact.
            if (guide.zonesLand && soil) {
                const auto rockContact = [&](std::span<const uint16_t> grounds, size_t i, uint32_t w, uint32_t h) {
                    for (const auto dy : {-1, 0, 1}) {
                        for (const auto dx : {-1, 0, 1}) {
                            if (const auto next = neighbour(i, dx, dy, w, h);
                                next && grounds[*next] && groundClass[grounds[*next]] == GuideClass::Rock) {
                                return true;
                            }
                        }
                    }
                    return false;
                };
                const bool sampleRockContact
                    = std::ranges::any_of(occupied, [&](auto i) { return source[i] == soil && rockContact(source, i, sw, sh); });
                // New soil keeps to contacts the sample shows, including diagonal rock.
                const auto canWiden = [&](size_t i) {
                    const auto ground = result.grounds[i];
                    const auto kind = groundClass[ground];
                    return (kind == GuideClass::Grass || kind == GuideClass::Shore) && writable(i) && canReplaceStack(i)
                        && !sample.grounds[ground - 1].blocking && !sample.grounds[ground - 1].walkway && !conflicts(i, soil)
                        && (sampleRockContact || !rockContact(result.grounds, i, width, height));
                };
                const auto thin = [&](size_t i, size_t normal) {
                    return result.grounds[i] == soil && result.grounds[i - normal] && result.grounds[i + normal]
                        && groundClass[result.grounds[i - normal]] != GuideClass::Dirt
                        && groundClass[result.grounds[i + normal]] != GuideClass::Dirt;
                };
                for (uint32_t y = 1; y + 1 < height && !stop.stop_requested(); ++y) {
                    for (uint32_t x = 1; x + 1 < width; ++x) {
                        const auto i = size_t(y) * width + x;
                        if (result.grounds[i] != soil) {
                            continue;
                        }
                        // A blocking rock rim is not replaceable. Move it to the canvas
                        // only if the sample shows the same stack there, keeping its collision.
                        if (groundClass[result.grounds[i - width]] == GuideClass::Rock && result.grounds[i + width] != soil && canvas
                            && writable(i) && !result.atomic[i] && !conflicts(i, canvas)) {
                            auto replacement = canReplaceStack(i) ? baseLabel[canvas] : uint16_t {};
                            if (!replacement && result.labels[i]) {
                                const auto& rim = sample.labels[result.labels[i] - 1];
                                const auto match = std::ranges::find_if(sample.labels, [&](const auto& entry) {
                                    return entry.ground == canvas && entry.items == rim.items && entry.blocking == rim.blocking
                                        && entry.manualBorder == rim.manualBorder;
                                });
                                if (match != sample.labels.end()) {
                                    replacement = uint16_t(match - sample.labels.begin() + 1);
                                }
                            }
                            if (replacement) {
                                result.grounds[i] = canvas;
                                result.labels[i] = replacement;
                                provenance[i] = 0;
                                continue;
                            }
                        }
                        for (const auto [step, normal] : {std::pair {1u, width}, std::pair {width, 1u}}) {
                            if (!thin(i, normal) || !thin(i - step, normal) || !thin(i + step, normal)) {
                                continue;
                            }
                            // Prefer the middle, but the only open ground beside a building
                            // may be at one end. Alternate sides by position to avoid a bias.
                            auto first = i - normal, second = i + normal;
                            if (at(seed, x0 + x, y0 + y, z) % 2) {
                                std::swap(first, second);
                            }
                            for (const auto j : {first, second, first + step, second + step, first - step, second - step}) {
                                if (canWiden(j)) {
                                    result.grounds[j] = soil;
                                    resetStack(j);
                                    break;
                                }
                            }
                        }
                    }
                }
                // A straight run may now have a bend. Complete squares only after
                // breaking the runs so new cells cannot themselves form a thin line.
                for (uint32_t y = 1; y + 1 < height && !stop.stop_requested(); ++y) {
                    for (uint32_t x = 1; x + 1 < width; ++x) {
                        const auto i = size_t(y) * width + x;
                        if (result.grounds[i] != soil) {
                            continue;
                        }
                        const auto dirt = [&](size_t j) { return result.grounds[j] == soil; };
                        const auto north = i - width, south = i + width;
                        const auto west = i - 1, east = i + 1;
                        const bool underRock = groundClass[result.grounds[north]] == GuideClass::Rock;
                        // A stamped doorway widens only where it joins a dirt path the
                        // quilt laid. Tips and isolated sample specks stay as they are.
                        const auto path = [&](size_t j) { return dirt(j) && !result.atomic[j]; };
                        const auto neighbours = dirt(north) + dirt(south) + dirt(west) + dirt(east);
                        const bool entrance = result.atomic[i] && !provenance[i] && neighbours == 1
                            && (path(north) || path(south) || path(west) || path(east));
                        if (!underRock && !entrance && neighbours < 2) {
                            continue;
                        }
                        const auto approach = [&](size_t j) { return dirt(j) || canWiden(j); };
                        // Complete the fullest square touching this cell. A bend needs
                        // only its inside corner, a straight segment needs two cells.
                        std::array<size_t, 3> best {};
                        size_t missing = best.size() + 1;
                        for (const auto row : {north, south}) {
                            for (const auto col : {west, east}) {
                                const auto corner = row == north ? col - width : col + width;
                                const auto n = size_t(!dirt(row)) + !dirt(col) + !dirt(corner);
                                if (n < missing && approach(row) && approach(col) && approach(corner)) {
                                    best = {row, col, corner};
                                    missing = n;
                                }
                            }
                        }
                        if (missing && missing <= best.size()) {
                            for (const auto j : best) {
                                if (!dirt(j)) {
                                    result.grounds[j] = soil;
                                    resetStack(j);
                                }
                            }
                        }
                    }
                }
            }
            const auto inSquare = [&](size_t i, std::optional<size_t> excluded = {}) {
                for (const auto dy : {-1, 1}) {
                    for (const auto dx : {-1, 1}) {
                        const auto row = neighbour(i, 0, dy, width, height), col = neighbour(i, dx, 0, width, height);
                        const auto corner = neighbour(i, dx, dy, width, height);
                        if (row && col && corner && row != excluded && col != excluded && corner != excluded && result.grounds[*row] == soil
                            && result.grounds[*col] == soil && result.grounds[*corner] == soil) {
                            return true;
                        }
                    }
                }
                return false;
            };
            // Stamped yards and the terrain grown back under discarded buildings can
            // meet the shore on a side the sample never shows. Keep paths intact
            // where possible and put grass on the open side before matching borders.
            if (guide.zonesLand && soil && canvas && !sample.grounds[canvas - 1].blocking) {
                const auto replaceWithGrass = [&](size_t i) {
                    if (!writable(i) || !canReplaceStack(i) || sample.grounds[result.grounds[i] - 1].blocking
                        || sample.grounds[result.grounds[i] - 1].walkway || conflicts(i, canvas)) {
                        return false;
                    }
                    // Never turn a full patch into a thin path along a stamped edge.
                    if (result.grounds[i] == soil && inSquare(i)) {
                        for (int dy = -1; dy <= 1; ++dy) {
                            for (int dx = -1; dx <= 1; ++dx) {
                                const auto j = neighbour(i, dx, dy, width, height);
                                if (j && *j != i && result.grounds[*j] == soil && inSquare(*j) && !inSquare(*j, i)) {
                                    return false;
                                }
                            }
                        }
                    }
                    result.grounds[i] = canvas;
                    resetStack(i);
                    return true;
                };
                for (size_t i = 0; i < count && !stop.stop_requested(); ++i) {
                    if (result.grounds[i] != soil) {
                        continue;
                    }
                    for (unsigned direction = 0; direction < offsets.size(); ++direction) {
                        const auto [dx, dy] = offsets[direction];
                        const auto next = neighbour(i, dx, dy, width, height);
                        if (next && groundClass[result.grounds[*next]] == GuideClass::Shore
                            && !allowed(soil, result.grounds[*next], direction) && !replaceWithGrass(*next) && replaceWithGrass(i)) {
                            break;
                        }
                    }
                }
            }
            std::vector<uint16_t> decorItems;
            for (const auto& label : sample.labels) {
                if (!label.manualBorder) {
                    decorItems.insert(decorItems.end(), label.items.begin(), std::ranges::find(label.items, 0));
                }
            }
            std::ranges::sort(decorItems);
            decorItems.erase(std::ranges::unique(decorItems).begin(), decorItems.end());
            // A part of a sampled object keeps its items. Where it lands at a new edge, it takes the sampled stack
            // that adds a matching stack's border pieces to those items. Items the sample shows in a stack without
            // border pieces count as the object's; the rest of a bordered stack counts as its border.
            const auto split = [&](uint16_t label) {
                std::pair<ExemplarStack, ExemplarStack> parts {};
                auto& [items, borders] = parts;
                size_t itemCount = 0, borderCount = 0;
                for (const auto id : sample.labels[label - 1].items) {
                    if (!id) {
                        break;
                    }
                    if (std::ranges::binary_search(decorItems, id)) {
                        items[itemCount++] = id;
                    } else {
                        borders[borderCount++] = id;
                    }
                }
                std::ranges::sort(items);
                std::ranges::sort(borders);
                return parts;
            };
            using ObjectStack = std::tuple<uint16_t, bool, ExemplarStack, ExemplarStack>;
            std::map<ObjectStack, uint16_t> objectStacks;
            for (size_t label = 1; label <= sample.labels.size(); ++label) {
                if (const auto& entry = sample.labels[label - 1]; entry.manualBorder) {
                    auto [items, borders] = split(uint16_t(label));
                    objectStacks.try_emplace({entry.ground, entry.blocking, items, borders}, uint16_t(label));
                }
            }
            // The stack a cell takes from a match: the match itself, or for an object part the one bordered alike.
            const auto fitted = [&](size_t i, uint16_t match) -> uint16_t {
                if (!result.atomic[i]) {
                    return match;
                }
                if (!manualBorder(match)) {
                    return 0;
                }
                const auto own = result.labels[i];
                const auto& entry = sample.labels[own - 1];
                const auto found = objectStacks.find({entry.ground, entry.blocking, split(own).first, split(match).second});
                return found == objectStacks.end() ? 0 : found->second;
            };
            // Quilted cells only take a stack from the matches to repair a bare edge; filled cells take any.
            // A stack borrowed from another neighbourhood must stay passable: a wall there belonged to a structure.
            const auto pick = [&](const auto& matches, size_t i, uint32_t x, uint32_t y, bool borrowed = false) {
                const auto end = provenance[i]
                    ? std::ranges::partition_point(matches, [](const auto& entry) { return !std::get<1>(entry); })
                    : matches.end();
                const auto candidates = std::ranges::subrange(matches.begin(), end);
                const auto usable = [&](const auto& entry) {
                    const auto label = std::get<2>(entry);
                    return (buildingOnlyLabel.empty() || !buildingOnlyLabel[label]) && (!borrowed || !sample.labels[label - 1].blocking)
                        && fitted(i, label);
                };
                const auto count = std::ranges::count_if(candidates, usable);
                if (!count) {
                    return false;
                }
                if (!manualBorder(result.labels[i]) || std::ranges::none_of(candidates, [&](const auto& entry) {
                        return usable(entry) && std::get<2>(entry) == result.labels[i];
                    })) {
                    auto chosen = at(seed, x0 + x, y0 + y, z) % uint64_t(count);
                    for (const auto& entry : candidates) {
                        if (usable(entry) && !chosen--) {
                            result.labels[i] = fitted(i, std::get<2>(entry));
                            break;
                        }
                    }
                }
                return true;
            };
            // Whether the sample usually edges a ground against one other ground with a manual stack.
            std::map<std::pair<uint16_t, uint16_t>, std::pair<uint32_t, uint32_t>> edgeStacks;
            for (const auto& edge : edges) {
                const auto& [ground, differs, other] = patternKey(edge);
                auto& [manual, all] = edgeStacks[{ground, other}];
                manual += !std::get<1>(edge);
                ++all;
            }
            const auto edged = [&](uint16_t ground, uint16_t other) {
                const auto found = edgeStacks.find({ground, other});
                return found != edgeStacks.end() && 2 * found->second.first > found->second.second;
            };
            const auto trySidePatterns = [](Pattern pattern, uint8_t requiredSide, const auto& tryPattern) {
                constexpr uint8_t sides = 0b0101'1010;
                auto& differs = std::get<1>(pattern);
                const uint8_t shown = differs & sides;
                for (int count = std::popcount(shown) - (differs == shown); count > 0; --count) {
                    for (uint8_t subset = shown; subset; subset = (subset - 1) & shown) {
                        if ((subset & requiredSide) == requiredSide && std::popcount(subset) == count) {
                            differs = subset;
                            if (tryPattern(pattern)) {
                                return true;
                            }
                        }
                    }
                }
                return false;
            };
            // The quilt joins grounds in neighbourhoods the sample never shows. An auto-border edges each neighbour
            // ground on its own, so reduce several neighbour grounds to the one the stacks edge, and take a side
            // stack when the sample never shows the corner that comes with it. Built floors only take the stacks
            // their own edge shows: theirs hold structure parts, not borders.
            const auto pickEdge = [&](Stencil stencil, size_t i, uint32_t x, uint32_t y) {
                const auto ground = stencil[4];
                const bool natural = sample.grounds[ground - 1].naturalClass != 255;
                auto pattern = patternOf(stencil);
                const bool borrowed = !pattern;
                if (borrowed && natural) {
                    uint16_t dominant = 0;
                    std::ranges::replace_if(stencil, [&](auto next) { return next != ground && !edged(ground, next); }, ground);
                    for (const auto next : stencil) {
                        if (next != ground && (!dominant || std::ranges::count(stencil, next) > std::ranges::count(stencil, dominant))) {
                            dominant = next;
                        }
                    }
                    if (!dominant) {
                        return false;
                    }
                    std::ranges::replace_if(stencil, [&](auto next) { return next != ground; }, dominant);
                    pattern = patternOf(stencil);
                }
                if (!pattern) {
                    return false;
                }
                if (pick(std::ranges::equal_range(edges, *pattern, {}, patternKey), i, x, y, borrowed)) {
                    return true;
                }
                // Then the sides without their corners, and for a one-wide strip or tip the sample never
                // shows, the sides it does show, most first.
                return natural && trySidePatterns(*pattern, 0, [&](const Pattern& key) {
                           return pick(std::ranges::equal_range(edges, key, {}, patternKey), i, x, y, true);
                       });
            };
            const auto matchStack = [&](size_t i, uint32_t x, uint32_t y) {
                const auto ground = result.grounds[i];
                const auto label = result.labels[i];
                const bool retainedBorder = manualBorder(label);
                if (!ground) {
                    return;
                }
                // A quilted stack, decor included, stays wherever its edge is unchanged.
                const auto stencil = neighbourhood(result.grounds, i, width);
                const bool enclosed = std::ranges::all_of(stencil, [&](auto next) { return next == ground; });
                // A quilted object part at an edge of natural ground can only gain border pieces; a placed building
                // keeps its stacks.
                if (result.atomic[i]
                    && (enclosed || !provenance[i] || !label || retainedBorder || sample.grounds[ground - 1].naturalClass == 255
                        || sample.grounds[ground - 1].walkway)) {
                    return;
                }
                const bool strandedEdge = enclosed && edgeOnly[label];
                const auto from = provenance[i] - 1;
                if (provenance[i]
                    && ((!retainedBorder && enclosed && !strandedEdge)
                        || (from % sw && from % sw + 1 < sw && from >= sw && from + sw < source.size()
                            && neighbourhood(source, from, sw) == stencil))) {
                    return;
                }
                if (pick(std::ranges::equal_range(stacks, stencil, {}, stencilOf), i, x, y)
                    || std::ranges::find(stencil, 0) != stencil.end()) {
                    return;
                }
                if (!pickEdge(stencil, i, x, y) && (retainedBorder || strandedEdge)) {
                    resetStack(i);
                }
            };
            for (uint32_t y = 1; y + 1 < height && !stacks.empty(); ++y) {
                if (stop.stop_requested()) {
                    return std::unexpected(ExampleError::Cancelled);
                }
                for (uint32_t x = 1; x + 1 < width; ++x) {
                    matchStack(size_t(y) * width + x, x, y);
                }
            }
            // A one-wide dirt stub beside an object or doorway reads as a notch. Once the
            // stacks are known, give a stub without decor back to the ground around it and
            // match its neighbourhood again. A run longer than the limit is a path.
            if (guide.zonesLand && soil && !stacks.empty()) {
                const auto decorated = [&](size_t i) {
                    const auto label = result.labels[i];
                    return result.atomic[i] || (label && std::ranges::any_of(sample.labels[label - 1].items, [&](auto id) {
                                                    return id
                                                        && (borderShapes ? (*borderShapes)[id] == ExemplarBorderShape::Item
                                                                         : std::ranges::binary_search(decorItems, id));
                                                }));
                };
                const auto cardinal = [&](size_t i, auto visit) {
                    for (const auto [dx, dy] : offsets) {
                        if (const auto next = neighbour(i, dx, dy, width, height)) {
                            visit(*next);
                        }
                    }
                };
                // The plain ground most open sides of a cell show, if it fits all of them.
                const auto surrounding = [&](size_t i) {
                    std::array<std::pair<uint16_t, int>, 4> votes {};
                    cardinal(i, [&](size_t j) {
                        const auto ground = result.grounds[j];
                        if (!ground || ground == soil || !baseLabel[ground] || sample.grounds[ground - 1].blocking
                            || sample.grounds[ground - 1].walkway
                            || (groundClass[ground] != GuideClass::Grass && groundClass[ground] != GuideClass::Shore)) {
                            return;
                        }
                        const auto vote = std::ranges::find_if(votes, [&](const auto& v) { return !v.second || v.first == ground; });
                        *vote = {ground, vote->second + 1};
                    });
                    std::ranges::stable_sort(votes, std::ranges::greater {}, [&](const auto& v) {
                        return 2 * v.second + (v.first == canvas);
                    });
                    const auto fit = std::ranges::find_if(votes, [&](const auto& v) { return v.second && !conflicts(i, v.first); });
                    return fit == votes.end() ? uint16_t {} : fit->first;
                };
                constexpr size_t stubLimit = 2;
                const auto bare = [&](size_t i) {
                    const auto label = result.labels[i];
                    return i % width && i % width + 1 < width && i >= width && i + width < count && !result.atomic[i]
                        && (!label || !sample.labels[label - 1].items.front());
                };
                for (uint32_t y = 1; y + 1 < height && !stop.stop_requested(); ++y) {
                    for (uint32_t x = 1; x + 1 < width; ++x) {
                        const auto tip = size_t(y) * width + x;
                        if (result.grounds[tip] != soil) {
                            continue;
                        }
                        bool nearObject = false;
                        for (const auto row : {tip - width, tip, tip + width}) {
                            nearObject |= decorated(row - 1) || decorated(row) || decorated(row + 1);
                        }
                        if (!nearObject) {
                            continue;
                        }
                        std::array<size_t, stubLimit> stub {};
                        size_t length = 0, previous = tip, cell = tip;
                        bool rooted = false;
                        while (!rooted && length < stubLimit && bare(cell) && writable(cell) && !inSquare(cell)) {
                            size_t next = cell, onward = 0;
                            cardinal(cell, [&](size_t j) {
                                if (result.grounds[j] == soil && j != previous) {
                                    next = j;
                                    ++onward;
                                }
                            });
                            if (onward != 1) {
                                break;
                            }
                            stub[length++] = cell;
                            previous = std::exchange(cell, next);
                            onward = 0;
                            cardinal(cell, [&](size_t j) { onward += result.grounds[j] == soil && j != previous; });
                            // The bare half of a domino is a stub of the speck it leaves.
                            rooted = onward > 1 || (!onward && length == 1) || result.atomic[cell] || inSquare(cell);
                        }
                        if (!rooted) {
                            continue;
                        }
                        for (const auto j : std::span(stub).first(length)) {
                            const auto ground = surrounding(j);
                            if (!ground) {
                                break;
                            }
                            result.grounds[j] = ground;
                            resetStack(j);
                            // Unbordered decor beside the stub keeps its stack. Other stacks follow the new
                            // edge, even where a quilted copy matches an unusual sampled neighbourhood.
                            for (const auto row : {j - width, j, j + width}) {
                                for (const auto k : {row - 1, row, row + 1}) {
                                    if (const auto kx = uint32_t(k % width), ky = uint32_t(k / width); kx && ky && kx + 1 < width
                                        && ky + 1 < height && (k == j || manualBorder(result.labels[k]) || !decorated(k))) {
                                        if (!result.atomic[k]) {
                                            provenance[k] = 0;
                                        }
                                        matchStack(k, kx, ky);
                                    }
                                }
                            }
                        }
                    }
                }

                // Measure the shore before trimming it. Otherwise each removed tip can
                // expose another and erode a broad beach all the way back to the sea.
                if (!buildingCells.empty() && canvas && !sample.grounds[canvas - 1].blocking) {
                    const auto shore = [&](size_t i) { return groundClass[result.grounds[i]] == GuideClass::Shore; };
                    const auto broad = [&](size_t i) {
                        for (const auto dy : {-1, 0, 1}) {
                            for (const auto dx : {-1, 0, 1}) {
                                const auto centre = neighbour(i, dx, dy, width, height);
                                if (centre && *centre >= width && *centre + width < count && *centre % width && *centre % width + 1 < width
                                    && std::ranges::all_of(
                                        neighbourhood(result.grounds, *centre, width),
                                        [&](auto g) { return groundClass[g] == GuideClass::Shore; }
                                    )) {
                                    return true;
                                }
                            }
                        }
                        return false;
                    };
                    // Include the end of a two-cell spur across a one-cell grass gap.
                    constexpr int reach = 3;
                    constexpr size_t pocketLimit = 512;
                    std::vector<uint8_t> visited(count);
                    std::vector<size_t> component;
                    std::vector<std::pair<size_t, uint16_t>> fills;
                    for (size_t start = 0; start < count && !stop.stop_requested(); ++start) {
                        if (visited[start] || !shore(start)) {
                            continue;
                        }
                        component.clear();
                        component.push_back(start);
                        visited[start] = 1;
                        bool coastal = false;
                        for (size_t n = 0; n < component.size(); ++n) {
                            cardinal(component[n], [&](size_t j) {
                                coastal |= water(result.grounds[j]);
                                if (shore(j) && !visited[j]) {
                                    visited[j] = 1;
                                    component.push_back(j);
                                }
                            });
                        }
                        for (const auto i : component) {
                            const auto& terrain = sample.grounds[result.grounds[i] - 1];
                            if (!writable(i) || decorated(i) || (result.labels[i] && sample.labels[result.labels[i] - 1].blocking)
                                || terrain.blocking || terrain.walkway || i < width || i + width >= count || !(i % width)
                                || i % width + 1 == width || ((coastal || component.size() > pocketLimit) && broad(i))) {
                                continue;
                            }
                            bool near = false, wet = false, rock = false;
                            int grass = 0, dirt = 0;
                            for (int dy = -reach; dy <= reach; ++dy) {
                                for (int dx = -reach; dx <= reach; ++dx) {
                                    if (const auto j = neighbour(i, dx, dy, width, height)) {
                                        near |= buildingCells[*j] != 0;
                                        const auto g = result.grounds[*j];
                                        wet |= water(g);
                                        rock |= groundClass[g] == GuideClass::Rock;
                                        grass += g == canvas;
                                        dirt += g == soil;
                                    }
                                }
                            }
                            if (!near || wet || (!grass && !dirt)) {
                                continue;
                            }
                            if (dirt > grass && !rock && inSquare(i) && !conflicts(i, soil)) {
                                fills.emplace_back(i, soil);
                            } else if (grass && !conflicts(i, canvas)) {
                                fills.emplace_back(i, canvas);
                            }
                        }
                    }
                    for (const auto& [i, ground] : fills) {
                        result.grounds[i] = ground;
                        resetStack(i);
                    }
                    // Rematch only bare terrain. A matching stencil can contain a
                    // decoration, which would add an object to a previously open path.
                    for (const auto& fill : fills) {
                        const auto i = fill.first;
                        for (const auto row : {i - width, i, i + width}) {
                            for (const auto j : {row - 1, row, row + 1}) {
                                const auto x = uint32_t(j % width), y = uint32_t(j / width);
                                const auto g = result.grounds[j];
                                if (x && y && x + 1 < width && y + 1 < height && (g == canvas || g == soil || shore(j)) && writable(j)
                                    && !decorated(j)) {
                                    provenance[j] = 0;
                                    matchStack(j, x, y);
                                    if (decorated(j)) {
                                        resetStack(j);
                                    }
                                }
                            }
                        }
                    }
                }
            }

            if (result.plateauGrounds) {
                const auto [mountain, summit] = *result.plateauGrounds;
                constexpr std::array rimOffsets {std::pair {-1, -1}, std::pair {0, -1}, std::pair {1, -1}, std::pair {-1, 0},
                                                 std::pair {1, 0},   std::pair {-1, 1}, std::pair {0, 1},  std::pair {1, 1}};
                const auto besideSummit = [&](std::span<const uint16_t> grounds, size_t i, uint32_t w, uint32_t h) {
                    return std::ranges::any_of(rimOffsets, [&](const auto& offset) {
                        const auto next = neighbour(i, offset.first, offset.second, w, h);
                        return next && grounds[*next] == summit;
                    });
                };
                // A legacy profile can classify a cliff sprite as blocking decor. Stack repair can
                // then leave its quilted copy on the massif's outer edge after the summit is moved.
                constexpr uint8_t summitContact = 1, otherContext = 2;
                std::vector<uint8_t> cliffContexts(sample.labels.size() + 1);
                for (const auto i : occupied) {
                    const auto label = sample.cells[i];
                    const auto& stack = sample.labels[label - 1];
                    if (source[i] == mountain && stack.blocking && !stack.manualBorder && stack.items.front()) {
                        cliffContexts[label] |= besideSummit(source, i, sw, sh) ? summitContact : otherContext;
                    }
                }
                for (size_t i = 0; i < result.labels.size(); ++i) {
                    if (cliffContexts[result.labels[i]] == summitContact && !result.atomic[i]
                        && !besideSummit(result.grounds, i, width, height)) {
                        resetStack(i);
                    }
                }
            }

            // Exact stencil matches can copy those fragments back onto featureless
            // sand. Drop only the soil trim when its ground is absent.
            if (!strippedSoilBorder.empty()) {
                for (size_t i = width; i + width < count; ++i) {
                    const auto& [plain, trim] = strippedSoilBorder[result.labels[i]];
                    if (plain && i % width && i % width + 1 < width && writable(i) && !result.atomic[i]
                        && !std::ranges::contains(neighbourhood(result.grounds, i, width), soil)) {
                        result.labels[i] = plain;
                        if (trim.front()) {
                            additions.emplace(uint32_t(i), trim);
                        }
                    }
                }
            }

            // A bare cardinal edge may survive stack replacement when the border belongs on a wall or
            // an object, or when another ground dominated the stencil. Learn which pairs need repair
            // from both sides of each sampled edge.
            const auto unorderedPair = [](uint16_t a, uint16_t b) { return std::pair {std::min(a, b), std::max(a, b)}; };
            const auto dryNatural = [&](uint16_t ground) {
                const auto& terrain = sample.grounds[ground - 1];
                return !terrain.walkway && !terrain.blocking && terrain.naturalClass < uint8_t(StyleKind::Water)
                    && terrain.naturalClass != uint8_t(StyleKind::Rock);
            };
            std::map<std::pair<uint16_t, uint16_t>, std::pair<uint32_t, uint32_t>> pairCoverage;
            for (const auto i : occupied) {
                for (const auto j : {i % sw + 1 < sw ? i + 1 : i, i + sw < source.size() ? i + sw : i}) {
                    if (source[j] && source[i] != source[j] && dryNatural(source[i]) && dryNatural(source[j])) {
                        auto& [bordered, total] = pairCoverage[unorderedPair(source[i], source[j])];
                        bordered += manualBorder(sample.cells[i]) || manualBorder(sample.cells[j]);
                        ++total;
                    }
                }
            }
            std::erase_if(pairCoverage, [](const auto& entry) { return 20 * entry.second.first < 19 * entry.second.second; });
            std::map<Pattern, uint16_t> borderStencils;
            for (const auto& [pattern, bare, label] : edges) {
                const auto& entry = sample.labels[label - 1];
                if (!bare && !entry.blocking && entry.items.front() && !split(label).first.front()
                    && pairCoverage.contains(unorderedPair(std::get<0>(pattern), std::get<2>(pattern)))) {
                    borderStencils.try_emplace(pattern, label);
                }
            }
            const auto addBorder = [&](uint32_t i, uint16_t other, uint8_t side) {
                const auto ground = result.grounds[i];
                auto stencil = neighbourhood(result.grounds, i, width);
                std::ranges::replace_if(stencil, [&](auto next) { return next != other; }, ground);
                const auto pattern = *patternOf(stencil);
                const auto append = [&](const Pattern& key) {
                    const auto found = borderStencils.find(key);
                    if (found == borderStencils.end()) {
                        return false;
                    }
                    auto extra = ExemplarStack {};
                    if (const auto existing = additions.find(i); existing != additions.end()) {
                        extra = existing->second;
                    }
                    auto end = std::ranges::find(extra, 0);
                    const auto label = result.labels[i];
                    const auto used
                        = label ? size_t(std::ranges::find(sample.labels[label - 1].items, 0) - sample.labels[label - 1].items.begin()) : 0;
                    for (const auto id : sample.labels[found->second - 1].items) {
                        if (!id) {
                            break;
                        }
                        if (std::ranges::find(extra.begin(), end, id) == end) {
                            if (used + size_t(end - extra.begin()) == exemplarStackSize) {
                                return false;
                            }
                            *end++ = id;
                        }
                    }
                    additions[i] = extra;
                    return true;
                };
                return append(pattern) || trySidePatterns(pattern, side, append);
            };
            for (uint32_t y = 1; y + 1 < height && !borderStencils.empty(); ++y) {
                if (stop.stop_requested()) {
                    return std::unexpected(ExampleError::Cancelled);
                }
                for (uint32_t x = 1; x + 1 < width; ++x) {
                    const auto i = y * width + x;
                    const auto ground = result.grounds[i];
                    if (!ground || manualBorder(result.labels[i])) {
                        continue;
                    }
                    constexpr uint8_t east = 1u << 4, west = 1u << 3, south = 1u << 6, north = 1u << 1;
                    for (const auto [j, side, opposite, interior] :
                         {std::tuple {i + 1, east, west, x + 2 < width}, std::tuple {i + width, south, north, y + 2 < height}}) {
                        const auto other = result.grounds[j];
                        if (other && ground != other && !manualBorder(result.labels[j])
                            && pairCoverage.contains(unorderedPair(ground, other)) && !addBorder(i, other, side) && interior) {
                            addBorder(j, ground, opposite);
                        }
                    }
                }
            }
            if (borderShapes) {
                constexpr std::array<uint8_t, 8> coverage {1, 2, 4, 8, 3, 6, 12, 9};
                struct Piece {
                    uint16_t id = 0;
                    uint32_t votes = 0;
                };
                struct Contact {
                    std::array<Piece, coverage.size()> pieces {};
                    std::array<uint32_t, offsets.size()> shown {}, total {};
                };
                // Raw ground variants keep their own IDs for placement but share learned borders.
                std::vector<uint16_t> borderGround(sample.grounds.size() + 1);
                {
                    std::map<std::tuple<std::string_view, uint8_t, bool, bool>, uint16_t> rawGrounds;
                    for (size_t g = 1; g < borderGround.size(); ++g) {
                        const auto& ground = sample.grounds[g - 1];
                        borderGround[g] = uint16_t(g);
                        if (!ground.brush && !ground.name.empty() && ground.name != "item ") {
                            borderGround[g]
                                = rawGrounds.try_emplace({ground.name, ground.naturalClass, ground.walkway, ground.blocking}, uint16_t(g))
                                      .first->second;
                        }
                    }
                }
                std::map<std::pair<uint16_t, uint16_t>, Contact> contacts;
                const auto eligible = [&](uint16_t ground) {
                    const auto kind = sample.grounds[ground - 1].naturalClass;
                    return kind != 255 && kind != uint8_t(StyleKind::Rock);
                };
                // Learn ownership from two-ground stencils so a sprite from a third ground cannot vote for this edge.
                for (const auto i : occupied) {
                    if (stop.stop_requested()) {
                        return std::unexpected(ExampleError::Cancelled);
                    }
                    const auto ground = borderGround[source[i]];
                    if (!eligible(ground) || i % sw == 0 || i % sw + 1 == sw || i < sw || i + sw >= source.size()) {
                        continue;
                    }
                    auto stencil = neighbourhood(source, i, sw);
                    std::ranges::transform(stencil, stencil.begin(), [&](auto id) { return borderGround[id]; });
                    const auto pattern = patternOf(stencil);
                    if (!pattern || std::ranges::find(stencil, 0) != stencil.end()) {
                        continue;
                    }
                    const auto other = std::get<2>(*pattern);
                    if (!eligible(other)) {
                        continue;
                    }
                    constexpr std::array positions {5, 7, 3, 1};
                    uint8_t sides = 0;
                    for (size_t side = 0; side < offsets.size(); ++side) {
                        sides |= (stencil[positions[side]] == other) << side;
                    }
                    if (!sides) {
                        continue;
                    }
                    auto& contact = contacts[{ground, other}];
                    uint8_t shown = 0;
                    for (const auto id : sample.labels[sample.cells[i] - 1].items) {
                        if (!id) {
                            break;
                        }
                        const auto shape = size_t((*borderShapes)[id]);
                        if (shape >= coverage.size() || (coverage[shape] & sides) != coverage[shape]) {
                            continue;
                        }
                        shown |= coverage[shape];
                        // Keep the dominant variant of each orientation without a histogram per ground pair.
                        auto& piece = contact.pieces[shape];
                        if (!piece.votes) {
                            piece.id = id;
                        }
                        if (piece.id == id) {
                            ++piece.votes;
                        } else {
                            --piece.votes;
                        }
                    }
                    for (size_t side = 0; side < offsets.size(); ++side) {
                        contact.total[side] += (sides >> side) & 1;
                        contact.shown[side] += (shown >> side) & 1;
                    }
                }
                for (uint32_t y = 0; y < height; ++y) {
                    if (stop.stop_requested()) {
                        return std::unexpected(ExampleError::Cancelled);
                    }
                    for (uint32_t x = 0; x < width; ++x) {
                        const auto i = y * width + x;
                        const auto ground = borderGround[result.grounds[i]];
                        const auto label = result.labels[i];
                        if (!ground || !label || !eligible(ground)) {
                            continue;
                        }
                        const auto& items = sample.labels[label - 1].items;
                        const auto itemsEnd = std::ranges::find(items, 0);
                        const bool decorated = std::ranges::any_of(items.begin(), itemsEnd, [&](auto id) {
                            return (*borderShapes)[id] == ExemplarBorderShape::Item;
                        });
                        // A mountain border can occupy a junction's stack even when the dirt edge is bare.
                        // Use the sand/dirt contact learned from two-ground stencils for that side too.
                        const bool dirtJunction = !decorated && dryNatural(ground) && std::ranges::any_of(offsets, [&](const auto& offset) {
                            const auto next = neighbour(i, offset.first, offset.second, width, height);
                            return next && result.grounds[*next]
                                && sample.grounds[result.grounds[*next] - 1].naturalClass == uint8_t(StyleKind::Rock);
                        });
                        if (!decorated && !dirtJunction) {
                            continue;
                        }
                        std::array<uint16_t, offsets.size()> neighbours {};
                        for (size_t side = 0; side < offsets.size(); ++side) {
                            const auto [dx, dy] = offsets[side];
                            if (const auto next = neighbour(i, dx, dy, width, height)) {
                                neighbours[side] = borderGround[result.grounds[*next]];
                            }
                        }
                        for (size_t side = 0; side < offsets.size(); ++side) {
                            const auto other = neighbours[side];
                            if (!other || other == ground) {
                                continue;
                            }
                            if (dirtJunction
                                && (!dryNatural(other)
                                    || (sample.grounds[ground - 1].naturalClass != uint8_t(StyleKind::Dirt)
                                        && sample.grounds[other - 1].naturalClass != uint8_t(StyleKind::Dirt)))) {
                                continue;
                            }
                            const auto found = contacts.find({ground, other});
                            if (found == contacts.end()) {
                                continue;
                            }
                            const auto& contact = found->second;
                            // An occasional hand-placed border is not evidence that every edge needs one.
                            if (contact.shown[side] < 3 || 5 * contact.shown[side] < 4 * contact.total[side]) {
                                continue;
                            }
                            uint8_t sides = 0;
                            for (size_t next = 0; next < offsets.size(); ++next) {
                                sides |= (neighbours[next] == other) << next;
                            }
                            const auto extra = additions.find(i);
                            uint16_t missing = 0;
                            for (size_t shape = 0; shape < coverage.size(); ++shape) {
                                const auto id = contact.pieces[shape].id;
                                if (!id || !(coverage[shape] & (1u << side)) || (coverage[shape] & sides) != coverage[shape]) {
                                    continue;
                                }
                                if (std::ranges::contains(items, id)
                                    || (extra != additions.end() && std::ranges::contains(extra->second, id))) {
                                    missing = 0;
                                    break;
                                }
                                // Prefer the side piece when the sample also shows a diagonal covering this side.
                                if (!missing) {
                                    missing = id;
                                }
                            }
                            if (missing) {
                                auto pieces = extra == additions.end() ? ExemplarStack {} : extra->second;
                                const auto end = std::ranges::find(pieces, 0);
                                if (size_t(itemsEnd - items.begin()) + size_t(end - pieces.begin()) < exemplarStackSize) {
                                    *end = missing;
                                    additions[i] = pieces;
                                }
                            }
                        }
                    }
                }
            }
        } else {
            placeBuildings();
        }
        if (groups.empty() && sample.groups.empty() && !hasManualBorders) {
            const auto from = decorOrder(source, sw, sh, {}, seed ^ 0x86bd128cULL, stop);
            const auto to = decorOrder(result.grounds, region.width, region.height, region, seed ^ 0xa608f155ULL, stop);
            size_t first = 0, target = 0;
            while (target < to.size() && !stop.stop_requested()) {
                const auto ground = to[target].ground;
                while (from[first].ground < ground) {
                    ++first;
                }
                size_t end = first + 1, targetEnd = target + 1;
                while (end < from.size() && from[end].ground == ground) {
                    ++end;
                }
                while (targetEnd < to.size() && to[targetEnd].ground == ground) {
                    ++targetEnd;
                }
                const uint64_t n = targetEnd - target, m = end - first;
                const auto phase = at(seed ^ ground, x0, y0, z) % m;
                for (uint64_t j = 0; j < n; ++j) {
                    result.labels[to[target + j].index] = sample.cells[from[first + (j * m + phase) / n].index];
                }
                first = end;
                target = targetEnd;
            }
        }
        if (stop.stop_requested()) {
            return std::unexpected(ExampleError::Cancelled);
        }
        if (!walkwayTrim.empty()) {
            for (uint32_t i = 0; i < count; ++i) {
                if (i % 4096 == 0 && stop.stop_requested()) {
                    return std::unexpected(ExampleError::Cancelled);
                }
                if (!provenance[i]) {
                    continue;
                }
                const auto from = provenance[i] - 1;
                const auto& trim = walkwayTrim[sample.cells[from] - 1];
                if (!trim.front() || result.grounds[i] != source[from]) {
                    continue;
                }
                // A trim sprite belongs to a deck in the same sample translation. A
                // deck from a different quilt patch cannot justify keeping it.
                bool supported = false;
                for (int dy = -1; dy <= 1 && !supported; ++dy) {
                    for (int dx = -1; dx <= 1 && !supported; ++dx) {
                        const auto src = neighbour(from, dx, dy, sw, sh);
                        const auto dst = neighbour(i, dx, dy, width, height);
                        supported = src && dst && source[*src] && walkway(*src) && result.atomic[*dst] && provenance[*dst] == *src + 1
                            && result.grounds[*dst] == source[*src];
                    }
                }
                if (!supported) {
                    continue;
                }
                const auto label = result.labels[i];
                const auto used
                    = label ? size_t(std::ranges::find(sample.labels[label - 1].items, 0) - sample.labels[label - 1].items.begin()) : 0;
                const auto existing = additions.find(i);
                auto extra = existing == additions.end() ? ExemplarStack {} : existing->second;
                auto end = std::ranges::find(extra, 0);
                const auto available = exemplarStackSize - used - size_t(end - extra.begin());
                if (available) {
                    const auto length = size_t(std::ranges::find(trim, 0) - trim.begin());
                    std::copy_n(trim.begin(), std::min(available, length), end);
                    additions[i] = extra;
                }
            }
        }
        result.borderAdditions.assign(additions.begin(), additions.end());
        return result;
    } catch (const std::bad_alloc&) {
        return std::unexpected(ExampleError::AllocationFailed);
    }

    std::vector<uint8_t> exampleClasses(const Exemplar& sample, std::span<const uint16_t> grounds)
    {
        std::vector<uint8_t> classes;
        classes.reserve(grounds.size());
        for (const auto ground : grounds) {
            classes.push_back(ground ? sample.grounds[ground - 1].naturalClass : 255);
        }
        return classes;
    }

    uint64_t exampleWorkingBytes(const Exemplar& sample, const GenerationRegion& region)
    {
        const uint64_t cells = uint64_t(region.width) * region.height;
        const uint64_t grounds = sample.grounds.size() + 1;
        const auto adjacency = grounds <= 1024 ? 2 * grounds * grounds : 128 * sample.cells.size();
        const bool borders = std::ranges::any_of(sample.labels, &ExemplarLabel::manualBorder);
        // Include the sparse border map while its entries are copied into the output grid.
        const auto contacts = std::min(4 * uint64_t(sample.cells.size()), grounds * (grounds - 1));
        const auto borderBytes = borders ? 40 * sample.cells.size() + 112 * cells + 144 * contacts + 96 * grounds : 0;
        const auto trimBytes = uint64_t(sample.labels.size()) * sizeof(ExemplarStack);
        return 72 * cells + 64 * sample.cells.size() + adjacency + borderBytes + trimBytes + 65536
            + exemplarGuideWorkingBytes(sample, region);
    }
} // namespace rme::procedural
