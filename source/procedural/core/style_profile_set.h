// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "procedural/core/style_profile.h"

#include <filesystem>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace rme::procedural {

// Which of a set of profile files may be offered for the loaded client. Pure: the adapter reads the
// files and hashes the client's assets, this decides. A profile is offered only if it is a valid
// surface profile for exactly this client and these assets and carries fitted tuning.

struct NamedProfileText {
	std::string name;   // shown to the user, normally the file stem
	std::string text;
};

struct OfferedProfile {
	std::string name;
	StyleProfile profile;
	std::string versionId; // empty for read-only legacy profile files
	std::string baseId;
	std::optional<std::array<uint32_t, 8>> adjustment;
};

struct ProfileOffer {
	std::vector<OfferedProfile> offered;
	size_t otherClient = 0;      // learned for another client
	size_t otherAssets = 0;      // same client name, other items.otb or Tibia.dat
	size_t notUsable = 0;        // unreadable, wrong schema, underground, or without fitted tuning
    std::vector<std::string> problems; // named refusals for malformed profiles or unavailable assets
};

struct ProfileAssetLookup {
    uint32_t maxClientItemId;
    std::function<std::optional<uint32_t>(uint16_t)> clientIdForItem;
    std::function<bool(std::string_view)> hasBrush;
};

// Checks the assets a profile can place. Key-map keys are statistical labels.
[[nodiscard]] std::optional<std::string> profileAssetProblem(const StyleProfile& profile, const ProfileAssetLookup& assets);

// Order of `offered` follows `files`. A tuning whose values the generator would refuse counts as notUsable.
[[nodiscard]] ProfileOffer offerProfiles(
    std::span<const NamedProfileText> files, std::string_view client, std::string_view otbSha256, std::string_view datSha256,
    const ProfileAssetLookup* assets = nullptr
);

struct StyleProfileFolder {
    std::filesystem::path path;
    bool exists = false;
    size_t unreadable = 0; // files over the size limit or that could not be read
    ProfileOffer offer;
};

[[nodiscard]] StyleProfileFolder scanStyleProfiles(
    const std::filesystem::path& folder, std::string_view client, std::string_view otbSha256, std::string_view datSha256,
    const ProfileAssetLookup& assets, size_t maxFiles = 64, size_t maxFileBytes = maxStyleProfileBytes
);

} // namespace rme::procedural
