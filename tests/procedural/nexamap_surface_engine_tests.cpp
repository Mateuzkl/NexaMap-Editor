// SPDX-License-Identifier: GPL-3.0-or-later
// Surface engine (rme-procedural-generator core) through the NexaMap plan model
// and style learning bridge. Editor-free: runs in CTest without a client.

#include "procedural_map_generator.h"
#include "procedural/nexamap_procedural_bridge.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <map>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <vector>

#define TEST_ASSERT(condition)                                                                                          \
	do {                                                                                                                \
		if (!(condition)) {                                                                                             \
			std::cerr << "Test assertion failed: " << #condition << " at " << __FILE__ << ":" << __LINE__ << std::endl; \
			std::abort();                                                                                               \
		}                                                                                                               \
	} while (false)

namespace {

	using namespace ProceduralMap;

	GenerationRequest SurfaceRequest(Preset preset, int side, uint64_t seed = 4242) {
		GenerationRequest request;
		request.minX = 1000;
		request.minY = 1200;
		request.minZ = 7;
		request.maxX = request.minX + side - 1;
		request.maxY = request.minY + side - 1;
		request.maxZ = 7;
		request.allowedCells.assign(request.cellCount(), 1);
		request.seed = seed;
		request.preset = preset;
		request.engine = Engine::Surface;
		request.surface = DefaultSurfaceStyle(preset);
		return request;
	}

	std::array<size_t, static_cast<size_t>(MaterialRole::Count)> RoleCounts(const GenerationPlan& plan) {
		std::array<size_t, static_cast<size_t>(MaterialRole::Count)> counts {};
		for (const auto& cell : plan.cells) {
			++counts[static_cast<size_t>(cell.material)];
		}
		return counts;
	}

	size_t Count(const GenerationPlan& plan, uint16_t feature) {
		return static_cast<size_t>(std::count_if(plan.cells.begin(), plan.cells.end(), [feature](const auto& cell) { return (cell.features & feature) != 0; }));
	}

	void TestSupportedPresetsAreDeterministicAndUseTheirTerrain() {
		for (int value = 0; value < static_cast<int>(Preset::Count); ++value) {
			const auto preset = static_cast<Preset>(value);
			if (!SurfaceSupportsPreset(preset)) {
				continue;
			}
			const auto request = SurfaceRequest(preset, 128);
			const auto first = Generate(request);
			const auto second = Generate(request);
			TEST_ASSERT(!first.hasErrors());
			TEST_ASSERT(first.stableHash == second.stableHash);
			TEST_ASSERT(first.cells.size() == request.cellCount());
			const auto roles = RoleCounts(first);
			TEST_ASSERT(roles[static_cast<size_t>(MaterialRole::None)] == 0);
			TEST_ASSERT(roles[static_cast<size_t>(MaterialRole::Base)] > 0);
			for (const auto& cell : first.cells) {
				const bool decorated = (cell.features & FeatureDecoration) != 0;
				const bool kinded = (cell.features & (FeatureTree | FeatureBush | FeatureStone)) != 0;
				TEST_ASSERT(decorated == kinded);
				TEST_ASSERT((cell.features & FeatureTransition) == 0);
			}
		}
		TEST_ASSERT(RoleCounts(Generate(SurfaceRequest(Preset::River, 128)))[static_cast<size_t>(MaterialRole::Water)] > 0);
		TEST_ASSERT(RoleCounts(Generate(SurfaceRequest(Preset::Island, 128)))[static_cast<size_t>(MaterialRole::Water)] > 128 * 128 / 4);
		const auto mountain = RoleCounts(Generate(SurfaceRequest(Preset::Mountain, 128)));
		const auto natural = RoleCounts(Generate(SurfaceRequest(Preset::NaturalLandscape, 128)));
		TEST_ASSERT(mountain[static_cast<size_t>(MaterialRole::Rock)] > natural[static_cast<size_t>(MaterialRole::Rock)]);
		const auto desert = RoleCounts(Generate(SurfaceRequest(Preset::Desert, 128)));
		TEST_ASSERT(desert[static_cast<size_t>(MaterialRole::Water)] == 0);
		const auto village = Generate(SurfaceRequest(Preset::Village, 256));
		TEST_ASSERT(Count(village, FeatureWall) > 0);
		TEST_ASSERT(Count(village, FeatureEntrance) > 0);
		TEST_ASSERT(RoleCounts(village)[static_cast<size_t>(MaterialRole::Path)] > 0);
		const auto forest = Generate(SurfaceRequest(Preset::Forest, 128));
		const auto plain = Generate(SurfaceRequest(Preset::NaturalLandscape, 128));
		TEST_ASSERT(Count(forest, FeatureTree) > Count(plain, FeatureTree));
	}

	void TestUnsupportedPresetsAreRefused() {
		for (const auto preset : { Preset::Cave, Preset::Dungeon, Preset::City }) {
			TEST_ASSERT(!SurfaceSupportsPreset(preset));
			const auto plan = Generate(SurfaceRequest(preset, 64));
			TEST_ASSERT(plan.hasErrors());
		}
	}

	void TestSeedsAndSettingsChangeThePlan() {
		const auto a = Generate(SurfaceRequest(Preset::NaturalLandscape, 96, 1));
		const auto b = Generate(SurfaceRequest(Preset::NaturalLandscape, 96, 2));
		TEST_ASSERT(a.stableHash != b.stableHash);
		auto request = SurfaceRequest(Preset::NaturalLandscape, 96, 1);
		request.surface.lakePermille = 200;
		TEST_ASSERT(Generate(request).stableHash != a.stableHash);
		auto classic = request;
		classic.engine = Engine::Classic;
		TEST_ASSERT(Generate(classic).stableHash != Generate(request).stableHash);
	}

	void TestMasksAndProtectedCellsStayUntouched() {
		auto request = SurfaceRequest(Preset::River, 96);
		const int width = request.width();
		// A diagonal hole that is not selected, and a block of protected content.
		for (int y = 0; y < request.height(); ++y) {
			for (int x = 0; x < width; ++x) {
				const size_t index = static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x);
				if (x == y) {
					request.allowedCells[index] = 0;
				}
			}
		}
		request.protectedCells.assign(request.cellCount(), 0);
		for (int y = 40; y < 50; ++y) {
			for (int x = 10; x < 30; ++x) {
				request.protectedCells[static_cast<size_t>(y) * static_cast<size_t>(width) + static_cast<size_t>(x)] = 1;
			}
		}
		const auto plan = Generate(request);
		TEST_ASSERT(!plan.hasErrors());
		for (const auto& cell : plan.cells) {
			if (!request.isAllowed(cell.x, cell.y, cell.z)) {
				TEST_ASSERT(cell.material == MaterialRole::None);
				TEST_ASSERT(cell.features == FeatureNone);
			}
		}
	}

	void TestMultiFloorRequestGeneratesEveryFloor() {
		auto request = SurfaceRequest(Preset::NaturalLandscape, 64);
		request.minZ = 6;
		request.allowedCells.assign(request.cellCount(), 1);
		const auto plan = Generate(request);
		TEST_ASSERT(!plan.hasErrors());
		size_t upper = 0;
		size_t lower = 0;
		for (const auto& cell : plan.cells) {
			if (cell.material != MaterialRole::None) {
				++(cell.z == 6 ? upper : lower);
			}
		}
		TEST_ASSERT(upper == 64 * 64 && lower == 64 * 64);
	}

	void TestCancellationStopsGeneration() {
		std::stop_source source;
		source.request_stop();
		bool cancelled = false;
		try {
			(void)Generate(SurfaceRequest(Preset::NaturalLandscape, 256), source.get_token());
		} catch (const std::runtime_error& error) {
			cancelled = std::string(error.what()).find("cancelled") != std::string::npos;
		}
		TEST_ASSERT(cancelled);
	}

	// A learning sample from a plan, as the editor reader would build it from map
	// tiles painted with these brush names.
	LearningRegion RegionFromPlan(const GenerationPlan& plan) {
		LearningRegion region;
		region.x0 = plan.request.minX;
		region.y0 = plan.request.minY;
		region.z = plan.request.minZ;
		region.width = plan.request.width();
		region.height = plan.request.height();
		region.groundNames = { "", "grass", "dirt", "mountain", "sand", "sea", "cobblestone" };
		const auto groundOf = [](MaterialRole role) -> uint16_t {
			switch (role) {
				case MaterialRole::Base:
					return 1;
				case MaterialRole::Secondary:
					return 2;
				case MaterialRole::Rock:
					return 3;
				case MaterialRole::Accent:
					return 4;
				case MaterialRole::Water:
					return 5;
				case MaterialRole::Path:
					return 6;
				default:
					return 0;
			}
		};
		std::map<std::pair<uint16_t, std::string>, uint64_t> doodads;
		region.ground.assign(static_cast<size_t>(region.width) * static_cast<size_t>(region.height), 0);
		region.traits.assign(region.ground.size(), 0);
		for (const auto& cell : plan.cells) {
			if (cell.z != region.z) {
				continue;
			}
			const size_t index = static_cast<size_t>(cell.y - region.y0) * static_cast<size_t>(region.width) + static_cast<size_t>(cell.x - region.x0);
			const uint16_t ground = groundOf(cell.material);
			region.ground[index] = ground;
			uint32_t traits = LearnPresent | (ground ? LearnHasGround : 0u);
			if (cell.material == MaterialRole::Water || cell.material == MaterialRole::Rock) {
				traits |= LearnBlocking;
			}
			const char* doodad = (cell.features & FeatureTree) != 0 ? "oak tree" : (cell.features & FeatureBush) != 0 ? "green bush"
				: (cell.features & FeatureStone) != 0																  ? "small stones"
																													  : nullptr;
			if (doodad) {
				traits |= LearnDoodad | ((cell.features & FeatureTree) != 0 ? LearnTree : (cell.features & FeatureBush) != 0 ? LearnBush
																															 : LearnStone);
				++doodads[{ ground, doodad }];
			}
			region.traits[index] = traits;
		}
		for (const auto& [key, items] : doodads) {
			region.doodads.push_back({ key.first, key.second, items });
		}
		region.client = "test-client";
		return region;
	}

	std::array<double, static_cast<size_t>(MaterialRole::Count)> Shares(const GenerationPlan& plan) {
		const auto counts = RoleCounts(plan);
		std::array<double, static_cast<size_t>(MaterialRole::Count)> shares {};
		for (size_t index = 0; index < counts.size(); ++index) {
			shares[index] = static_cast<double>(counts[index]) / static_cast<double>(plan.cells.size());
		}
		return shares;
	}

	void TestLearningReproducesProportionsWithoutCopying() {
		const auto source = Generate(SurfaceRequest(Preset::River, 192, 777));
		TEST_ASSERT(!source.hasErrors());
		const auto region = RegionFromPlan(source);

		LearnedStyle learned;
		std::string error;
		TEST_ASSERT(!LearnSurfaceStyle(region, false, {}, learned, error));
		TEST_ASSERT(!error.empty());

		error.clear();
		const bool ok = LearnSurfaceStyle(region, true, {}, learned, error);
		if (!ok) {
			std::cerr << "learning failed: " << error << std::endl;
		}
		TEST_ASSERT(ok);
		TEST_ASSERT(learned.style.learned);
		TEST_ASSERT(learned.grassBrush == "grass");
		TEST_ASSERT(learned.waterBrush == "sea");
		TEST_ASSERT(learned.treeBrush == "oak tree");
		TEST_ASSERT(learned.recognizedTiles > 0);
		bool cobblestoneListed = false;
		for (const auto& ground : learned.grounds) {
			cobblestoneListed = cobblestoneListed || ground.name == "cobblestone";
		}
		TEST_ASSERT(cobblestoneListed);

		// Generate on another place with the learned style: similar proportions,
		// not the same tiles.
		auto request = SurfaceRequest(Preset::Custom, 192, 9001);
		request.minX += 4000;
		request.maxX += 4000;
		request.surface = learned.style;
		const auto generated = Generate(request);
		TEST_ASSERT(!generated.hasErrors());
		const auto want = Shares(source);
		const auto got = Shares(generated);
		const auto water = static_cast<size_t>(MaterialRole::Water);
		const auto base = static_cast<size_t>(MaterialRole::Base);
		std::cerr << "learned water share " << got[water] << " (source " << want[water] << "), grass " << got[base] << " (source " << want[base] << ")" << std::endl;
		TEST_ASSERT(got[water] > 0.0);
		TEST_ASSERT(got[base] > 0.2);
		size_t same = 0;
		for (size_t index = 0; index < source.cells.size(); ++index) {
			same += source.cells[index].material == generated.cells[index].material ? 1 : 0;
		}
		TEST_ASSERT(same * 10 < source.cells.size() * 9);
	}

	// A custom client without materials has no ground or doodad brushes: the
	// region names its grounds and vegetation "item <name>". Learning still
	// names the item used most for each kind, with the ID to map it back.
	void TestLearningMapsItemsWithoutBrushes() {
		const auto source = Generate(SurfaceRequest(Preset::River, 192, 777));
		auto region = RegionFromPlan(source);
		for (auto& name : region.groundNames) {
			if (!name.empty()) {
				name = "item " + name;
			}
		}
		for (auto& doodad : region.doodads) {
			doodad.brush = "item " + doodad.brush;
		}
		region.itemIds = { { "item grass", 4526 }, { "item sea", 4608 }, { "item sand", 231 }, { "item mountain", 919 }, { "item dirt", 103 }, { "item oak tree", 2700 }, { "item green bush", 2767 } };

		LearnedStyle learned;
		std::string error;
		const bool ok = LearnSurfaceStyle(region, true, {}, learned, error);
		if (!ok) {
			std::cerr << "item learning failed: " << error << std::endl;
		}
		TEST_ASSERT(ok);
		TEST_ASSERT(learned.grassBrush == "item grass");
		TEST_ASSERT(learned.waterBrush == "item sea");
		TEST_ASSERT(learned.treeBrush == "item oak tree");
		TEST_ASSERT(learned.itemIds.at("item grass") == 4526);
		TEST_ASSERT(learned.itemIds.at("item sea") == 4608);
		TEST_ASSERT(learned.itemIds.at("item oak tree") == 2700);
		// Only the materials it names: "item small stones" has no ID, so it is left out.
		TEST_ASSERT(learned.stoneBrush.empty() || learned.itemIds.contains(learned.stoneBrush));
		for (const auto& [name, id] : learned.itemIds) {
			TEST_ASSERT(name == learned.grassBrush || name == learned.dirtBrush || name == learned.rockBrush || name == learned.shoreBrush || name == learned.waterBrush || name == learned.treeBrush || name == learned.bushBrush || name == learned.stoneBrush);
			TEST_ASSERT(id != 0);
		}
	}

	void TestLearningRefusesBadSamples() {
		LearnedStyle learned;
		std::string error;
		LearningRegion region;
		region.width = 600;
		region.height = 10;
		TEST_ASSERT(!LearnSurfaceStyle(region, true, {}, learned, error));
		region = {};
		region.width = 64;
		region.height = 64;
		region.z = 7;
		region.ground.assign(64 * 64, 0);
		region.traits.assign(64 * 64, LearnPresent);
		error.clear();
		TEST_ASSERT(!LearnSurfaceStyle(region, true, {}, learned, error));
		TEST_ASSERT(!error.empty());
		region.ground.resize(10);
		TEST_ASSERT(!LearnSurfaceStyle(region, true, {}, learned, error));
	}

	void TestClassifiesDoodadNames() {
		TEST_ASSERT(ClassifyDoodadName("oak tree") == 1);
		TEST_ASSERT(ClassifyDoodadName("green bush") == 2);
		TEST_ASSERT(ClassifyDoodadName("small stones") == 3);
		TEST_ASSERT(ClassifyDoodadName("wooden table") == 0);
	}

	// Sizes requested by the integration; CTest runs up to 512, `--sizes` adds 1024
	// and 2048 (the 4M-cell plan limit) and prints timings.
	void TestRegionSizes(bool large) {
		std::vector<int> sides { 64, 128, 256, 512 };
		if (large) {
			sides.push_back(1024);
			sides.push_back(2000); // 4M cells, the plan limit
		}
		for (const int side : sides) {
			const auto request = SurfaceRequest(Preset::NaturalLandscape, side, 99);
			const auto start = std::chrono::steady_clock::now();
			const auto plan = Generate(request);
			const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
			TEST_ASSERT(!plan.hasErrors());
			TEST_ASSERT(plan.cells.size() == request.cellCount());
			std::cout << "surface " << side << "x" << side << ": " << elapsed << " ms, plan " << plan.statistics.approximateBytes / (1024.0 * 1024.0) << " MiB, hash " << std::hex << plan.stableHash << std::dec << std::endl;
		}
		if (!large) {
			return;
		}
		// Larger areas are generated as adjacent chunks with the same seed. The core
		// noise is a function of absolute coordinates, so the seams mostly agree.
		const int chunk = 1024;
		std::vector<GenerationPlan> chunks;
		const auto start = std::chrono::steady_clock::now();
		for (int index = 0; index < 4; ++index) {
			auto request = SurfaceRequest(Preset::NaturalLandscape, chunk, 99);
			request.minX += index * chunk;
			request.maxX += index * chunk;
			chunks.push_back(Generate(request));
			TEST_ASSERT(!chunks.back().hasErrors());
		}
		const auto elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
		size_t agree = 0;
		for (int index = 0; index + 1 < 4; ++index) {
			for (int y = 0; y < chunk; ++y) {
				const auto& left = chunks[index].cells[static_cast<size_t>(y) * chunk + chunk - 1];
				const auto& right = chunks[index + 1].cells[static_cast<size_t>(y) * chunk];
				agree += left.material == right.material ? 1 : 0;
			}
		}
		size_t inside = 0;
		for (int y = 0; y < chunk; ++y) {
			inside += chunks[0].cells[static_cast<size_t>(y) * chunk + chunk / 2 - 1].material == chunks[0].cells[static_cast<size_t>(y) * chunk + chunk / 2].material ? 1 : 0;
		}
		std::cout << "chunked 4096x1024 (4 x 1024): " << elapsed << " ms, seam agreement " << (100.0 * agree / (3.0 * chunk)) << "%"
				  << ", neighbouring columns inside one chunk " << (100.0 * inside / chunk) << "%" << std::endl;
	}

} // namespace

int main(int argc, char** argv) {
	const bool large = argc > 1 && std::strcmp(argv[1], "--sizes") == 0;
	if (large) {
		TestRegionSizes(true);
		return 0;
	}
	TestSupportedPresetsAreDeterministicAndUseTheirTerrain();
	TestUnsupportedPresetsAreRefused();
	TestSeedsAndSettingsChangeThePlan();
	TestMasksAndProtectedCellsStayUntouched();
	TestMultiFloorRequestGeneratesEveryFloor();
	TestCancellationStopsGeneration();
	TestLearningReproducesProportionsWithoutCopying();
	TestLearningMapsItemsWithoutBrushes();
	TestLearningRefusesBadSamples();
	TestClassifiesDoodadNames();
	TestRegionSizes(false);
	std::cout << "nexamap_surface_engine_tests passed" << std::endl;
	return 0;
}
