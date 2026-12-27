// SPDX-License-Identifier: GPL-3.0-or-later
#include "procedural/core/style_profile_set.h"
#include "procedural/core/doodad_class.h"

#include <algorithm>
#include <format>
#include <fstream>
#include <limits>

namespace rme::procedural {

    std::optional<std::string> profileAssetProblem(const StyleProfile& profile, const ProfileAssetLookup& assets)
    {
        const auto item = [&](uint32_t id) -> std::optional<std::string> {
            if (id && id < std::numeric_limits<uint16_t>::max()) {
                const auto clientId = assets.clientIdForItem(static_cast<uint16_t>(id));
                if (clientId && *clientId && *clientId <= assets.maxClientItemId) {
                    return {};
                }
            }
            return std::format("Item ID {} is unavailable in the loaded client.", id);
        };
        const auto brush = [&](std::string_view name, bool rawAllowed = false) -> std::optional<std::string> {
            if (rawAllowed && name.starts_with("raw:")) {
                if (const auto id = rawDecorId(name)) {
                    return item(*id);
                }
                return std::format("Invalid raw item reference '{}'.", name);
            }
            if (name.empty() || assets.hasBrush(name)) {
                return {};
            }
            return std::format("Brush '{}' is unavailable in the loaded client.", name);
        };
        if (profile.exemplar) {
            std::vector<uint8_t> checked(size_t(UINT16_MAX) + 1);
            for (const auto& ground : profile.exemplar->grounds) {
                if (auto problem = item(ground.item)) {
                    return problem;
                }
                if (ground.brush) {
                    if (auto problem = brush(ground.name)) {
                        return problem;
                    }
                }
            }
            for (const auto& label : profile.exemplar->labels) {
                for (const auto id : label.items) {
                    if (!id) {
                        break;
                    }
                    if (checked[id]) {
                        continue;
                    }
                    if (auto problem = item(id)) {
                        return problem;
                    }
                    checked[id] = 1;
                }
            }
            return {};
        }
        for (const auto& name : profile.palette) {
            if (auto problem = brush(name)) {
                return problem;
            }
        }
        if (profile.walkway) {
            if (auto problem = brush(profile.walkway->brush)) {
                return problem;
            }
        }
        for (const auto& entry : profile.walkwayItems) {
            if (!entry.id) {
                break;
            }
            if (auto problem = item(entry.id)) {
                return problem;
            }
        }
        for (const auto& name : profile.decorPalette) {
            if (auto problem = brush(name, true)) {
                return problem;
            }
        }
        for (const auto& palette : profile.groundDecor) {
            if (!palette) {
                continue;
            }
            for (const auto& pick : palette->picks) {
                if (auto problem = brush(pick.brush, true)) {
                    return problem;
                }
            }
        }
        for (const auto& mix : profile.grassMix) {
            if (auto problem = brush(mix.brush)) {
                return problem;
            }
        }
        for (const auto& mix : profile.grassMixDecor) {
            for (const auto& name : mix.brushes) {
                if (auto problem = brush(name, true)) {
                    return problem;
                }
            }
        }
        for (const auto* mixes : {&profile.treeMix, &profile.bushMix}) {
            for (const auto& mix : *mixes) {
                if (auto problem = brush(mix.brush, true)) {
                    return problem;
                }
            }
        }
        for (const auto* overlays : {&profile.overlays, &profile.interiors}) {
            for (const auto& overlay : *overlays) {
                if (auto problem = brush(overlay.name, true)) {
                    return problem;
                }
            }
        }
        for (const auto* name : {&profile.buildings.floor, &profile.buildings.wall, &profile.carpet.name}) {
            if (auto problem = brush(*name)) {
                return problem;
            }
        }
        if (auto problem = brush(profile.shoreTree, true)) {
            return problem;
        }
        for (const auto& stack : profile.wallStacks) {
            for (const auto id : stack.items) {
                if (auto problem = item(id)) {
                    return problem;
                }
            }
        }
        for (const auto& structure : profile.structures) {
            for (const auto& cell : structure.cells) {
                if (cell.ground) {
                    if (auto problem = item(cell.ground)) {
                        return problem;
                    }
                }
                for (const auto id : cell.items) {
                    if (auto problem = item(id)) {
                        return problem;
                    }
                }
            }
        }
        return {};
    }

    ProfileOffer offerProfiles(
        std::span<const NamedProfileText> files, std::string_view client, std::string_view otbSha256, std::string_view datSha256,
        const ProfileAssetLookup* assets
    )
    {
        ProfileOffer offer;
        for (const NamedProfileText& file : files) {
            auto parsed = parseProfile(file.text);
            if (!parsed) {
                const auto reason = parsed.error() == ProfileError::UnsupportedSchema ? "unsupported profile schema"
                    : parsed.error() == ProfileError::ZeroItemId                      ? "invalid item ID 0"
                                                                                      : "invalid profile data";
                offer.problems.push_back(std::format("{}: {}", file.name, reason));
                ++offer.notUsable;
                continue;
            }
            if (parsed->level != StyleLevel::Surface || !parsed->tuning) {
                ++offer.notUsable;
                continue;
            }
            // Surface floors are z 0..7; the generator works on one floor of the region the user picks, so a profile
            // is offered if it covers at least floor 7 (the floor its statistics were learned on).
            switch (checkProfile(*parsed, client, otbSha256, datSha256, 7)) {
                case ProfileCompatibility::WrongClient:
                    ++offer.otherClient;
                    continue;
                case ProfileCompatibility::WrongAssets:
                    ++offer.otherAssets;
                    continue;
                case ProfileCompatibility::WrongLevel:
                    ++offer.notUsable;
                    continue;
                case ProfileCompatibility::Compatible:
                    break;
            }
            if (parsed->decorTuning && !valid(*parsed->decorTuning)) {
                ++offer.notUsable;
                continue;
            }
            // The generator's own range check, on a small dummy region.
            const SurfaceConfig probe {{0, 0, 7, 16, 16}, 1, *parsed->tuning};
            const auto checked = validateSurface(probe, MapExtent {65001, 65001, 16}, SurfaceBudget {1u << 20, 1u << 24, 1u << 28});
            if (!checked && checked.error() == SurfaceError::InvalidParameters) {
                ++offer.notUsable;
                continue;
            }
            if (assets) {
                if (auto problem = profileAssetProblem(*parsed, *assets)) {
                    offer.problems.push_back(std::format("{}: {}", file.name, *problem));
                    ++offer.notUsable;
                    continue;
                }
            }
            offer.offered.push_back({file.name, std::move(*parsed)});
        }
        return offer;
    }

    StyleProfileFolder scanStyleProfiles(
        const std::filesystem::path& folder, std::string_view client, std::string_view otbSha256, std::string_view datSha256,
        const ProfileAssetLookup& assets, size_t maxFiles, size_t maxFileBytes
    )
    {
        StyleProfileFolder result;
        result.path = folder;
        std::error_code ec;
        result.exists = std::filesystem::is_directory(folder, ec);
        if (!result.exists) {
            return result;
        }

        std::vector<std::filesystem::path> files;
        for (std::filesystem::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
            std::error_code fileEc;
            if (it->is_regular_file(fileEc) && !fileEc && it->path().extension() == ".profile") {
                files.push_back(it->path());
            }
        }
        std::sort(files.begin(), files.end());
        if (files.size() > maxFiles) {
            files.resize(maxFiles);
        }

        std::vector<NamedProfileText> texts;
        for (const auto& file : files) {
            std::error_code sizeEc;
            const auto size = std::filesystem::file_size(file, sizeEc);
            std::ifstream in(file, std::ios::binary);
            if (sizeEc || size > maxFileBytes || !in) {
                ++result.unreadable;
                continue;
            }
            std::string bytes(static_cast<size_t>(size), '\0');
            if (!in.read(bytes.data(), static_cast<std::streamsize>(size)) || in.peek() != std::char_traits<char>::eof()) {
                ++result.unreadable;
                continue;
            }
            texts.push_back({file.stem().string(), std::move(bytes)});
        }
        result.offer = offerProfiles(texts, client, otbSha256, datSha256, &assets);
        return result;
    }

} // namespace rme::procedural
