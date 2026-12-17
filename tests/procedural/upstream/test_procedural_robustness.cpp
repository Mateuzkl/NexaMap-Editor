// SPDX-License-Identifier: GPL-3.0-or-later
#include "procedural/core/copy_guard.h"
#include "procedural/core/reference_header.h"
#include "procedural/core/style_learning.h"
#include "procedural/core/style_profile_set.h"
#include "procedural/core/terrain_preset.h"

#include <chrono>
#include <filesystem>
#include <format>
#include <fstream>
#include <iostream>
#include <iterator>
#include <random>
#include <stdexcept>
#include <tuple>
#include <utility>

using namespace rme::procedural;
namespace fs = std::filesystem;

namespace {

    constexpr std::string_view client = "10.98";
    const std::string otb(64, 'a'), dat(64, 'b');
    const ProfileAssetLookup assets {
        200,
        [](uint16_t id) -> std::optional<uint32_t> {
            if (id == 100) {
                return 100;
            }
            if (id == 201) {
                return 201;
            }
            return std::nullopt;
        },
        [](std::string_view name) { return name == "grass"; },
    };

    void require(bool condition, std::string_view message)
    {
        if (!condition) {
            throw std::runtime_error(std::string(message));
        }
    }

    struct TestFolder {
        const fs::path path = fs::temp_directory_path()
            / std::format("rme-i71-{}-{}", std::chrono::steady_clock::now().time_since_epoch().count(), std::random_device {}());

        TestFolder()
        {
            require(fs::create_directory(path), "create unique test directory");
        }
        ~TestFolder()
        {
            std::error_code ec;
            fs::remove_all(path, ec);
        }
    };

    void write(const fs::path& path, std::string_view bytes)
    {
        std::ofstream out(path, std::ios::binary);
        out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        out.close();
        require(bool(out), "write test fixture");
    }

    std::string read(const fs::path& path)
    {
        std::ifstream in(path, std::ios::binary);
        require(bool(in), "read test fixture");
        return {std::istreambuf_iterator<char>(in), {}};
    }

    StyleProfile profileFixture()
    {
        StyleProfile profile;
        profile.client = client;
        profile.otbSha256 = otb;
        profile.datSha256 = dat;
        profile.tuning = SurfaceTuning {};
        profile.palette[0] = "grass";
        profile.overlays[0] = {"raw:item:100", 0, 1000};
        return profile;
    }

    StyleProfileFolder scan(const fs::path& dir)
    {
        return scanStyleProfiles(dir, client, otb, dat, assets);
    }

    void requireProfileRefusal(const fs::path& file, std::string_view reason)
    {
        const auto offer = scan(file.parent_path()).offer;
        require(
            offer.offered.empty() && offer.notUsable == 1 && offer.problems.size() == 1 && offer.problems.front().contains(reason),
            std::format("profile refused with reason containing '{}'", reason)
        );
    }

    void oddProfileItemIds()
    {
        TestFolder dir;
        const auto file = dir.path / "items.profile";
        const auto valid = serializeProfile(profileFixture()).value();
        write(file, valid);
        require(scan(dir.path).offer.offered.size() == 1, "profile with a known item is offered");

        const auto check = [&](const std::string& bytes, std::string_view reason) {
            write(file, bytes);
            requireProfileRefusal(file, reason);
            require(
                read(file) == bytes && std::distance(fs::directory_iterator(dir.path), fs::directory_iterator {}) == 1,
                "refusal preserves profile bytes and creates no files"
            );
        };
        for (const int id : {0, 65535, 101, 201}) {
            auto profile = profileFixture();
            profile.overlays[0].name = std::format("raw:item:{}", id);
            const auto reason = id == 0 ? std::string("raw:item:0") : std::format("Item ID {} ", id);
            check(serializeProfile(profile).value(), reason);
        }
        check(valid + "structure\t1\t1\t1\t0,0,0,0\t-\n", "item ID 0");
        check(valid + "structure\t1\t1\t1\t0,0,0,65535\t-\n", "Item ID 65535 ");
        std::cout << "R6_PROFILE_ITEM_IDS_PASS\n";
    }

    void missingProfileBrush()
    {
        TestFolder dir;
        const auto file = dir.path / "brush.profile";
        auto profile = profileFixture();
        profile.palette[0] = "missing-test-ground";
        const auto bytes = serializeProfile(profile).value();
        write(file, bytes);
        requireProfileRefusal(file, "Brush 'missing-test-ground'");
        require(read(file) == bytes, "missing brush leaves profile input untouched");
        std::cout << "R7_PROFILE_MISSING_BRUSH_PASS\n";
    }

    CopyIndex indexFixture()
    {
        CopyIndex index;
        index.client = client;
        index.otbSha256 = otb;
        index.datSha256 = dat;
        for (const auto& [alias, source, first] : {std::tuple {"M06", 'c', 0}, std::tuple {"M19", 'd', 100}}) {
            Fingerprint fingerprint;
            fingerprint.windows = fingerprint.candidateWindows = 32;
            for (uint64_t id = first; id < first + fingerprint.windows; ++id) {
                fingerprint.hashes.push_back(id);
            }
            index.references.push_back({alias, std::string(64, source), otb, dat, std::move(fingerprint)});
        }
        return index;
    }

    std::string signIndex(std::string body)
    {
        Sha256 sum;
        sum.update(std::as_bytes(std::span(body.data(), body.size())));
        return body + "sha256 " + Sha256::hex(sum.finish()) + '\n';
    }

    template <typename Refusal>
    void corruptFile(const fs::path& path, const std::string& valid, const std::string& wrongSchema, Refusal refusal)
    {
        std::mt19937 rng(71);
        std::string randomBytes(128, '\0');
        for (auto& byte : randomBytes) {
            byte = static_cast<char>(rng() & 0xff);
        }
        const auto check = [&](std::string_view bytes, std::string_view label) {
            write(path, bytes);
            require(!refusal().empty(), std::format("{} refuses {} with a reason", path.filename().string(), label));
            require(read(path) == bytes, "refused file bytes unchanged");
        };
        for (const size_t cut : {size_t {1}, valid.size() / 2, valid.size() - 1}) {
            check(std::string_view(valid).substr(0, cut), std::format("truncation at byte {}", cut));
        }
        check({}, "empty file");
        check(randomBytes, "seeded random bytes");
        check(wrongSchema, "wrong schema");
    }

    void corruptFiles()
    {
        TestFolder dir;
        const auto profile = dir.path / "corrupt.profile";
        const auto profileText = serializeProfile(profileFixture()).value();
        corruptFile(profile, profileText, "g4-profile/999" + profileText.substr(profileText.find('\n')), [&] {
            const auto offer = scan(dir.path).offer;
            return offer.offered.empty() && offer.problems.size() == 1 ? offer.problems.front() : std::string {};
        });
        const auto preset = dir.path / "corrupt.preset";
        const auto presetText = serializePreset({{{"terrain-grass-brush", "grass"}, {"terrain-width", "120"}}}).value();
        write(preset, presetText);
        require(bool(readTerrainPreset(preset)), "valid preset reads before testing corruption");
        corruptFile(preset, presetText, "terrain-preset/999" + presetText.substr(presetText.find('\n')), [&] -> std::string_view {
            const auto result = readTerrainPreset(preset);
            return result ? "" : presetErrorText(result.error());
        });

        const auto v3 = serializeCopyIndex(indexFixture());
        auto v2 = v3.substr(0, v3.rfind("sha256 "));
        v2.replace(0, copyIndexSchema.size(), copyIndexSchemaV2);
        const auto count = v2.find("references 2\n");
        v2.erase(count, std::string_view("references 2\n").size());
        v2 = signIndex(std::move(v2));
        const auto index = dir.path / "corrupt.i53";
        for (const auto* text : {&v3, &std::as_const(v2)}) {
            write(index, *text);
            require(bool(readCopyIndex(index, client, otb, dat)), "valid copy index reads before testing corruption");
            const auto wrongSchema
                = signIndex("i53-index/999" + text->substr(copyIndexSchema.size(), text->rfind("sha256 ") - copyIndexSchema.size()));
            corruptFile(index, *text, wrongSchema, [&] {
                const auto listed = listCopyIndices(dir.path, client, otb, dat);
                return listed.size() == 1 && !readCopyIndex(index, client, otb, dat) ? listed.front().problem : std::string {};
            });
        }
        std::cout << "R8_CORRUPT_FILES_PASS\n";
    }

    void interruptedSaves()
    {
        TestFolder dir;
        const auto profilePath = dir.path / "sample.profile";
        auto profile = profileFixture();
        require(bool(saveLearnedProfile(dir.path, "sample", profile, false)), "initial profile save");
        const auto profileOriginal = read(profilePath);
        profile.tuning->lakePermille = 200;
        const auto profilePending = dir.path / ".learning-save.lock" / "pending";
        write(profilePending, serializeProfile(profile).value());
        const auto offered = scan(dir.path).offer;
        require(
            offered.offered.size() == 1 && offered.problems.empty() && serializeProfile(offered.offered.front().profile) == profileOriginal
                && read(profilePath) == profileOriginal,
            "profile listing and loading ignore the interrupted save"
        );
        require(bool(saveLearnedProfile(dir.path, "sample", profile, true)), "profile save after interruption");
        require(parseProfile(read(profilePath)) == profile && !fs::exists(profilePending), "profile replacement published");

        const auto presetPath = dir.path / "sample.preset";
        TerrainPreset preset {{{"terrain-width", "100"}}};
        require(bool(saveTerrainPreset(dir.path, "sample", preset, false)), "initial preset save");
        const auto presetOriginal = read(presetPath);
        auto changedPreset = preset;
        changedPreset.values["terrain-width"] = "300";
        const auto presetPending = dir.path / ".preset-save.lock" / "pending";
        write(presetPending, serializePreset(changedPreset).value());
        require(
            listTerrainPresets(dir.path) == std::vector<std::string> {"sample"} && readTerrainPreset(presetPath) == preset
                && read(presetPath) == presetOriginal,
            "preset listing and loading ignore the interrupted save"
        );
        require(bool(saveTerrainPreset(dir.path, "sample", changedPreset, true)), "preset save after interruption");
        require(readTerrainPreset(presetPath) == changedPreset && !fs::exists(presetPending), "preset replacement published");

        const auto indexPath = dir.path / "sample.i53";
        auto index = indexFixture();
        require(bool(saveCopyIndex(dir.path, "sample", index, {})), "initial copy-index save");
        const auto indexOriginal = read(indexPath);
        const auto token = fileSha256(indexPath);
        index.references.pop_back();
        const auto indexPending = dir.path / ".copy-index-save.lock" / "pending";
        const auto replacement = serializeCopyIndex(index);
        write(indexPending, replacement);
        const auto listed = listCopyIndices(dir.path, client, otb, dat);
        const auto loaded = readCopyIndex(indexPath, client, otb, dat);
        require(
            listed.size() == 1 && listed.front().name == "sample" && listed.front().problem.empty() && listed.front().references == 2
                && loaded && loaded->references.size() == 2 && read(indexPath) == indexOriginal,
            "copy-index listing and loading ignore the interrupted save"
        );
        require(bool(saveCopyIndex(dir.path, "sample", index, token)), "copy-index save after interruption");
        require(read(indexPath) == replacement && !fs::exists(indexPending), "copy-index replacement published");
        std::cout << "R10_INTERRUPTED_SAVES_PASS\n";
    }

} // namespace

int main()
try {
    oddProfileItemIds();
    missingProfileBrush();
    corruptFiles();
    interruptedSaves();
} catch (const std::exception& error) {
    std::cerr << "ROBUSTNESS_FAIL: " << error.what() << '\n';
    return 1;
}
