// SPDX-License-Identifier: GPL-3.0-or-later
// MCP access to procedural generation. The tools drive the same pure plan
// (ProceduralMap::Generate, Classic or Surface engine), the same style learning
// bridge and the same ApplyProceduralPlan as the Procedural Map Generator
// window: one engine, one set of protection and rollback rules.

#include "mcp_tools_procedural.h"

#include "mcp_context.h"
#include "mcp_gui_call.h"
#include "mcp_registry.h"
#include "mcp_tool_utils.h"

#include "../brush.h"
#include "../doodad_brush.h"
#include "../editor.h"
#include "../ground_brush.h"
#include "../gui.h"
#include "../map.h"
#include "../procedural/nexamap_procedural_bridge.h"
#include "../procedural_map_apply.h"
#include "../procedural_map_generator.h"
#include "../wall_brush.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>

namespace mcp {
	namespace {
		namespace PM = ProceduralMap;

		constexpr int kMaximumPreviewSide = 128;
		constexpr std::chrono::seconds kMaximumWait { 120 };

		struct Job {
			uint64_t id = 0;
			SessionId mapSessionId = 0;
			uint64_t workspaceGeneration = 0;
			std::atomic<int> progress { 0 };
			std::atomic<PM::GenerationStage> stage { PM::GenerationStage::ReadingSelection };
			std::atomic<bool> done { false };
			std::chrono::steady_clock::time_point started;
			std::mutex mutex;
			std::optional<PM::GenerationPlan> plan;
			std::string error;
			double elapsedMs = 0.0;
			// Brushes of the last successful procedural_validate; apply must use the same.
			std::optional<Json> validatedBrushes;
		};

		struct LearnedEntry {
			PM::LearnedStyle style;
			SessionId mapSessionId = 0;
			std::string source;
		};

		// One preview at a time: a new generate request cancels and frees the
		// previous one, so at most one plan (<= MaximumPlanCells) is held.
		struct State {
			std::mutex mutex;
			std::shared_ptr<Job> job;
			std::jthread worker;
			uint64_t nextId = 1;
			std::optional<LearnedEntry> learned;
		};

		// Like OnGui, with a longer timeout for big plans. Lambdas capture by value:
		// after a timeout the GUI may still run them while this call has returned.
		Json OnGuiFor(std::function<Json(const EditorContext&)> function, std::chrono::milliseconds timeout) {
			return CallJsonOnGui([function = std::move(function)] { return function(ResolveEditorContext()); }, timeout);
		}

		State& GetState() {
			static State state;
			return state;
		}

		Json RegionProperties() {
			return {
				{ "x", { { "type", "integer" }, { "minimum", 0 }, { "maximum", 65535 } } },
				{ "y", { { "type", "integer" }, { "minimum", 0 }, { "maximum", 65535 } } },
				{ "z", { { "type", "integer" }, { "minimum", 0 }, { "maximum", 15 } } },
				{ "width", { { "type", "integer" }, { "minimum", 1 }, { "maximum", 4096 } } },
				{ "height", { { "type", "integer" }, { "minimum", 1 }, { "maximum", 4096 } } },
			};
		}

		Json BrushesSchema() {
			Json properties = Json::object();
			for (size_t role = static_cast<size_t>(PM::MaterialRole::Base); role < static_cast<size_t>(PM::MaterialRole::Count); ++role) {
				properties[PM::MaterialRoleName(static_cast<PM::MaterialRole>(role))] = { { "type", "string" }, { "maxLength", 256 } };
			}
			for (const char* name : { "wall", "decoration", "tree", "bush", "stone", "transition" }) {
				properties[name] = { { "type", "string" }, { "maxLength", 256 } };
			}
			return { { "type", "object" }, { "properties", std::move(properties) }, { "additionalProperties", false }, { "description", "Workspace brush names per material role (Base, Secondary, Water, Path, Rock, Accent) and for wall/decoration/tree/bush/stone/transition. Roles left out use the learned style's brushes when one is stored." } };
		}

		int RequiredInt(const Json& arguments, const char* name) {
			if (!arguments.contains(name) || !arguments[name].is_number_integer()) {
				throw Error(std::string(name) + " must be an integer");
			}
			return arguments[name].get<int>();
		}

		uint64_t RequiredPreviewId(const Json& arguments) {
			if (!arguments.contains("previewId") || !arguments["previewId"].is_number_unsigned()) {
				throw Error("previewId must be the id returned by procedural_generate");
			}
			return arguments["previewId"].get<uint64_t>();
		}

		std::shared_ptr<Job> FindJob(uint64_t id) {
			auto& state = GetState();
			std::scoped_lock lock(state.mutex);
			if (!state.job || state.job->id != id) {
				throw Error("unknown or discarded previewId; generate a new preview");
			}
			return state.job;
		}

		PM::Preset ParsePreset(const Json& arguments) {
			if (!arguments.contains("preset")) {
				return PM::Preset::NaturalLandscape;
			}
			const auto& value = arguments["preset"];
			if (value.is_number_integer()) {
				const int index = value.get<int>();
				if (index < 0 || index >= static_cast<int>(PM::Preset::Count)) {
					throw Error("preset id is out of range");
				}
				return static_cast<PM::Preset>(index);
			}
			if (value.is_string()) {
				const std::string wanted = LowerText(value.get<std::string>());
				for (int index = 0; index < static_cast<int>(PM::Preset::Count); ++index) {
					if (LowerText(PM::PresetName(static_cast<PM::Preset>(index))) == wanted) {
						return static_cast<PM::Preset>(index);
					}
				}
			}
			throw Error("unknown preset; list them with procedural_presets");
		}

		PM::ReplacementMode ParseMode(const Json& arguments) {
			static const std::map<std::string, PM::ReplacementMode> modes {
				{ "empty_tiles_only", PM::ReplacementMode::EmptyTilesOnly },
				{ "replace_ground_only", PM::ReplacementMode::ReplaceGroundOnly },
				{ "replace_terrain_and_borders", PM::ReplacementMode::ReplaceTerrainAndBorders },
				{ "replace_everything", PM::ReplacementMode::ReplaceEverything },
				{ "blend_with_existing", PM::ReplacementMode::BlendWithExisting },
			};
			const std::string name = arguments.value("replacementMode", std::string("empty_tiles_only"));
			const auto found = modes.find(name);
			if (found == modes.end()) {
				throw Error("unknown replacementMode");
			}
			return found->second;
		}

		const char* ModeName(PM::ReplacementMode mode) {
			switch (mode) {
				case PM::ReplacementMode::EmptyTilesOnly:
					return "empty_tiles_only";
				case PM::ReplacementMode::ReplaceGroundOnly:
					return "replace_ground_only";
				case PM::ReplacementMode::ReplaceTerrainAndBorders:
					return "replace_terrain_and_borders";
				case PM::ReplacementMode::ReplaceEverything:
					return "replace_everything";
				case PM::ReplacementMode::BlendWithExisting:
					return "blend_with_existing";
			}
			return "unknown";
		}

		Json StyleJson(const PM::SurfaceStyle& style) {
			return {
				{ "featureSize", style.featureSize },
				{ "lakePermille", style.lakePermille },
				{ "riverCount", style.riverCount },
				{ "shoreWidth", style.shoreWidth },
				{ "rockPermille", style.rockPermille },
				{ "dirtPermille", style.dirtPermille },
				{ "meander", style.meander },
				{ "islandPermille", style.islandPermille },
				{ "cleanEdges", style.cleanEdges },
				{ "dirtSize", style.dirtSize },
				{ "pathLength", style.pathLength },
				{ "buildingDensity", style.buildingDensity },
				{ "ruinPercent", style.ruinPercent },
				{ "campCount", style.campCount },
				{ "fordLength", style.fordLength },
				{ "treeScalePermille", style.treeScalePermille },
				{ "waterTreePermille", style.waterTreePermille },
				{ "bushPermille", style.bushPermille },
				{ "waterBushPermille", style.waterBushPermille },
				{ "dirtStonePermille", style.dirtStonePermille },
				{ "rockStonePermille", style.rockStonePermille },
				{ "clumpPermille", style.clumpPermille },
				{ "vegetation", style.vegetation },
				{ "learned", style.learned },
			};
		}

		Json StyleSchema() {
			Json properties = Json::object();
			const Json defaults = StyleJson(PM::SurfaceStyle {});
			for (const auto& [key, value] : defaults.items()) {
				if (value.is_boolean()) {
					properties[key] = { { "type", "boolean" } };
				} else {
					properties[key] = { { "type", "integer" }, { "minimum", 0 }, { "maximum", 9000 } };
				}
			}
			return { { "type", "object" }, { "properties", std::move(properties) }, { "additionalProperties", false } };
		}

		void ApplyStyleOverrides(PM::SurfaceStyle& style, const Json& overrides) {
			const auto set = [&](const char* name, uint32_t& field) {
				if (overrides.contains(name)) {
					if (!overrides[name].is_number_unsigned()) {
						throw Error(std::string("style.") + name + " must be a non-negative integer");
					}
					field = overrides[name].get<uint32_t>();
				}
			};
			set("featureSize", style.featureSize);
			set("lakePermille", style.lakePermille);
			set("riverCount", style.riverCount);
			set("shoreWidth", style.shoreWidth);
			set("rockPermille", style.rockPermille);
			set("dirtPermille", style.dirtPermille);
			set("meander", style.meander);
			set("islandPermille", style.islandPermille);
			set("cleanEdges", style.cleanEdges);
			set("dirtSize", style.dirtSize);
			set("pathLength", style.pathLength);
			set("buildingDensity", style.buildingDensity);
			set("ruinPercent", style.ruinPercent);
			set("campCount", style.campCount);
			set("fordLength", style.fordLength);
			set("treeScalePermille", style.treeScalePermille);
			set("waterTreePermille", style.waterTreePermille);
			set("bushPermille", style.bushPermille);
			set("waterBushPermille", style.waterBushPermille);
			set("dirtStonePermille", style.dirtStonePermille);
			set("rockStonePermille", style.rockStonePermille);
			set("clumpPermille", style.clumpPermille);
			if (overrides.contains("vegetation")) {
				style.vegetation = overrides["vegetation"].get<bool>();
			}
		}

		// GUI thread. Explicit names first, then the stored learned style's brushes.
		PM::ProceduralBrushes ResolveBrushes(const Json& arguments, std::vector<std::string>& unresolved) {
			PM::ProceduralBrushes brushes;
			const Json names = arguments.contains("brushes") ? arguments["brushes"] : Json::object();
			std::optional<PM::LearnedStyle> learned;
			{
				auto& state = GetState();
				std::scoped_lock lock(state.mutex);
				if (state.learned) {
					learned = state.learned->style;
				}
			}
			const auto nameFor = [&](const char* key, const std::string& fallback) -> std::string {
				if (names.contains(key)) {
					if (!names[key].is_string()) {
						throw Error(std::string("brushes.") + key + " must be a string");
					}
					return names[key].get<std::string>();
				}
				return fallback;
			};
			const auto learnedName = [&](std::string PM::LearnedStyle::*member) { return learned ? (*learned).*member : std::string {}; };
			const auto lookup = [&](const char* key, const std::string& name) -> Brush* {
				if (name.empty()) {
					return nullptr;
				}
				// A brush name, "item:<id>" for an item mapped by hand, or a learned
				// "item <name>" material.
				Brush* brush = PM::FindProceduralBrush(name, learned ? &*learned : nullptr);
				if (!brush) {
					unresolved.push_back(std::string(key) + ": " + name);
				}
				return brush;
			};
			const std::map<PM::MaterialRole, std::string> learnedRoles {
				{ PM::MaterialRole::Base, learnedName(&PM::LearnedStyle::grassBrush) },
				{ PM::MaterialRole::Secondary, learnedName(&PM::LearnedStyle::dirtBrush) },
				{ PM::MaterialRole::Rock, learnedName(&PM::LearnedStyle::rockBrush) },
				{ PM::MaterialRole::Accent, learnedName(&PM::LearnedStyle::shoreBrush) },
				{ PM::MaterialRole::Water, learnedName(&PM::LearnedStyle::waterBrush) },
			};
			for (size_t role = static_cast<size_t>(PM::MaterialRole::Base); role < static_cast<size_t>(PM::MaterialRole::Count); ++role) {
				const auto materialRole = static_cast<PM::MaterialRole>(role);
				const auto fallback = learnedRoles.find(materialRole);
				const char* key = PM::MaterialRoleName(materialRole);
				Brush* brush = lookup(key, nameFor(key, fallback == learnedRoles.end() ? std::string {} : fallback->second));
				if (brush && !PM::IsProceduralGroundBrush(brush)) {
					throw Error(std::string("brushes.") + key + " is neither a ground brush nor a ground item");
				}
				brushes.grounds[role] = brush;
			}
			const auto decoration = [&](const char* key, const std::string& fallback) -> Brush* {
				Brush* brush = lookup(key, nameFor(key, fallback));
				if (brush && !PM::IsProceduralDecorationBrush(brush)) {
					throw Error(std::string("brushes.") + key + " is neither a doodad brush nor a non-ground item");
				}
				return brush;
			};
			if (Brush* wall = lookup("wall", nameFor("wall", {}))) {
				if (!wall->isWall()) {
					throw Error("brushes.wall is not a wall brush");
				}
				brushes.wall = wall->asWall();
			}
			brushes.decoration = decoration("decoration", {});
			brushes.tree = decoration("tree", learnedName(&PM::LearnedStyle::treeBrush));
			brushes.bush = decoration("bush", learnedName(&PM::LearnedStyle::bushBrush));
			brushes.stone = decoration("stone", learnedName(&PM::LearnedStyle::stoneBrush));
			if (Brush* transition = lookup("transition", nameFor("transition", {}))) {
				if (!transition->isDoodad()) {
					throw Error("brushes.transition is not a doodad brush");
				}
				brushes.transition = transition->asDoodad();
			}
			return brushes;
		}

		Json BrushNamesJson(const PM::ProceduralBrushes& brushes) {
			Json result = Json::object();
			for (size_t role = static_cast<size_t>(PM::MaterialRole::Base); role < static_cast<size_t>(PM::MaterialRole::Count); ++role) {
				result[PM::MaterialRoleName(static_cast<PM::MaterialRole>(role))] = brushes.grounds[role] ? Json(PM::ProceduralBrushKey(brushes.grounds[role])) : Json(nullptr);
			}
			const auto name = [](const Brush* brush) { return brush ? Json(PM::ProceduralBrushKey(brush)) : Json(nullptr); };
			result["wall"] = name(brushes.wall);
			result["decoration"] = name(brushes.decoration);
			result["tree"] = name(brushes.tree);
			result["bush"] = name(brushes.bush);
			result["stone"] = name(brushes.stone);
			result["transition"] = name(brushes.transition);
			return result;
		}

		Json IssuesJson(const std::vector<PM::ValidationIssue>& issues, size_t limit = 40) {
			Json result = Json::array();
			for (const auto& issue : issues) {
				if (result.size() >= limit) {
					break;
				}
				const char* severity = issue.severity == PM::IssueSeverity::Error ? "error" : issue.severity == PM::IssueSeverity::Warning ? "warning"
																																		   : "info";
				Json entry { { "severity", severity }, { "message", issue.message } };
				if (issue.x >= 0) {
					entry["position"] = { { "x", issue.x }, { "y", issue.y }, { "z", issue.z } };
				}
				result.push_back(std::move(entry));
			}
			return result;
		}

		Json ImpactJson(const PM::ApplyImpactSummary& impact) {
			return {
				{ "eligibleTiles", impact.eligibleTiles },
				{ "skippedProtectedTiles", impact.skippedProtectedTiles },
				{ "skippedByPolicyTiles", impact.skippedByPolicyTiles },
				{ "groundsReplaced", impact.groundsReplaced },
				{ "bordersRemoved", impact.bordersRemoved },
				{ "wallsRemoved", impact.wallsRemoved },
				{ "objectsRemoved", impact.objectsRemoved },
				{ "blockingObjectsRemoved", impact.blockingObjectsRemoved },
				{ "objectsPreserved", impact.objectsPreserved },
			};
		}

		Json PlanSummary(const PM::GenerationPlan& plan) {
			std::array<size_t, static_cast<size_t>(PM::MaterialRole::Count)> roles {};
			size_t trees = 0;
			size_t bushes = 0;
			size_t stones = 0;
			for (const auto& cell : plan.cells) {
				++roles[static_cast<size_t>(cell.material)];
				trees += (cell.features & PM::FeatureTree) != 0 ? 1 : 0;
				bushes += (cell.features & PM::FeatureBush) != 0 ? 1 : 0;
				stones += (cell.features & PM::FeatureStone) != 0 ? 1 : 0;
			}
			Json roleCounts = Json::object();
			for (size_t role = 0; role < roles.size(); ++role) {
				roleCounts[PM::MaterialRoleName(static_cast<PM::MaterialRole>(role))] = roles[role];
			}
			const auto& stats = plan.statistics;
			return {
				{ "engine", PM::EngineName(plan.request.engine) },
				{ "preset", PM::PresetName(plan.request.preset) },
				{ "seed", plan.request.seed },
				{ "planHash", plan.stableHash },
				{ "replacementMode", ModeName(plan.request.replacementMode) },
				{ "area", { { "x", plan.request.minX }, { "y", plan.request.minY }, { "z", plan.request.minZ }, { "width", plan.request.width() }, { "height", plan.request.height() }, { "floors", plan.request.floorCount() } } },
				{ "materials", std::move(roleCounts) },
				{ "statistics", { { "allowedTiles", stats.allowedTiles }, { "protectedTiles", stats.protectedTiles }, { "plannedTiles", stats.plannedTiles }, { "walkableTiles", stats.walkableTiles }, { "wallTiles", stats.wallTiles }, { "decorationTiles", stats.decorationTiles }, { "trees", trees }, { "bushes", bushes }, { "stones", stones }, { "pointsOfInterest", stats.pointOfInterestTiles }, { "connectedRegions", stats.connectedRegions }, { "approximateBytes", stats.approximateBytes } } },
				{ "issues", IssuesJson(plan.issues) },
				{ "hasErrors", plan.hasErrors() },
			};
		}

		// Waits for the job; true when it finished in time.
		bool WaitFor(const std::shared_ptr<Job>& job, std::chrono::milliseconds timeout) {
			const auto deadline = std::chrono::steady_clock::now() + timeout;
			while (!job->done.load(std::memory_order_acquire)) {
				if (std::chrono::steady_clock::now() >= deadline) {
					return false;
				}
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
			}
			return true;
		}

		// A finished, error-free plan of this job, or an Error.
		const PM::GenerationPlan& FinishedPlan(const std::shared_ptr<Job>& job) {
			if (!job->done.load(std::memory_order_acquire)) {
				throw Error("the preview is still generating; poll procedural_status");
			}
			std::scoped_lock lock(job->mutex);
			if (!job->plan) {
				throw Error(job->error.empty() ? "the preview has no plan" : job->error);
			}
			return *job->plan;
		}

		Json StatusJson(const std::shared_ptr<Job>& job) {
			Json result { { "previewId", job->id }, { "progress", job->progress.load() }, { "stage", PM::GenerationStageName(job->stage.load()) } };
			// procedural_apply needs both; the client has no other tool that names workspaceGeneration.
			result["mapSessionId"] = job->mapSessionId;
			result["workspaceGeneration"] = job->workspaceGeneration;
			if (!job->done.load(std::memory_order_acquire)) {
				result["state"] = "running";
				return result;
			}
			std::scoped_lock lock(job->mutex);
			result["elapsedMs"] = job->elapsedMs;
			if (!job->plan) {
				result["state"] = job->error == "Generation cancelled." ? "cancelled" : "failed";
				result["error"] = job->error;
				return result;
			}
			result["state"] = job->plan->hasErrors() ? "invalid" : "ready";
			result["plan"] = PlanSummary(*job->plan);
			return result;
		}

		char PreviewChar(const PM::GeneratedCell& cell) {
			if ((cell.features & PM::FeatureWall) != 0) {
				return '#';
			}
			if ((cell.features & (PM::FeatureEntrance | PM::FeatureExit)) != 0) {
				return 'D';
			}
			if ((cell.features & PM::FeaturePointOfInterest) != 0) {
				return '*';
			}
			if ((cell.features & PM::FeatureTree) != 0) {
				return 'T';
			}
			if ((cell.features & PM::FeatureBush) != 0) {
				return 'b';
			}
			if ((cell.features & PM::FeatureStone) != 0) {
				return 'o';
			}
			if ((cell.features & PM::FeatureDecoration) != 0) {
				return '%';
			}
			switch (cell.material) {
				case PM::MaterialRole::Base:
					return 'g';
				case PM::MaterialRole::Secondary:
					return 'd';
				case PM::MaterialRole::Water:
					return '~';
				case PM::MaterialRole::Path:
					return '=';
				case PM::MaterialRole::Rock:
					return '^';
				case PM::MaterialRole::Accent:
					return 's';
				default:
					return '.';
			}
		}

		PM::LearningRegion ReadRegionOnGui(const Json& arguments, std::string& source) {
			const int x = RequiredInt(arguments, "x");
			const int y = RequiredInt(arguments, "y");
			const int z = RequiredInt(arguments, "z");
			const int width = RequiredInt(arguments, "width");
			const int height = RequiredInt(arguments, "height");
			auto region = std::make_shared<PM::LearningRegion>();
			const Json read = OnGuiFor([region, arguments, x, y, z, width, height](const EditorContext& context) {
				VerifyMapSession(context, arguments);
				std::string error;
				if (!PM::ReadLearningRegion(context.map, x, y, z, width, height, *region, error)) {
					throw Error(error);
				}
				region->client = g_gui.GetCurrentVersion().getName();
				return Json(context.mapSessionId);
			},
									   std::chrono::seconds(30));
			source = std::to_string(width) + "x" + std::to_string(height) + " at " + std::to_string(x) + "," + std::to_string(y) + "," + std::to_string(z) + " (map session " + std::to_string(read.get<SessionId>()) + ")";
			return std::move(*region);
		}

		Json LearnedJson(const LearnedEntry& entry) {
			const auto& learned = entry.style;
			Json grounds = Json::array();
			for (const auto& ground : learned.grounds) {
				if (grounds.size() >= 40) {
					break;
				}
				grounds.push_back({ { "name", ground.name }, { "kind", PM::LearnedKindName(ground.kind) }, { "tiles", ground.tiles } });
			}
			return {
				{ "source", entry.source },
				{ "presentTiles", learned.presentTiles },
				{ "recognizedTiles", learned.recognizedTiles },
				{ "sharePermille", { { "grass", learned.sharePermille[0] }, { "dirt", learned.sharePermille[1] }, { "rock", learned.sharePermille[2] }, { "shore", learned.sharePermille[3] }, { "water", learned.sharePermille[4] } } },
				{ "style", StyleJson(learned.style) },
				{ "brushes", { { "Base", learned.grassBrush }, { "Secondary", learned.dirtBrush }, { "Rock", learned.rockBrush }, { "Accent", learned.shoreBrush }, { "Water", learned.waterBrush }, { "tree", learned.treeBrush }, { "bush", learned.bushBrush }, { "stone", learned.stoneBrush } } },
				{ "grounds", std::move(grounds) },
				// "item <name>" materials -> the item ID they map to (pass either in brushes).
				{ "itemIds", learned.itemIds },
			};
		}

	} // namespace

	void RegisterProceduralTools() {
		auto& registry = ToolRegistry::Instance();

		registry.add({
			"procedural_presets",
			"List procedural presets, the engines that support each one (Classic = native NexaMap planners; Surface = terrain core of rme-procedural-generator by Sorky96), the Surface defaults, replacement modes and size limits.",
			{ { "type", "object" }, { "properties", Json::object() }, { "additionalProperties", false } },
			false,
			[](const Json&) {
				Json presets = Json::array();
				for (int index = 0; index < static_cast<int>(PM::Preset::Count); ++index) {
					const auto preset = static_cast<PM::Preset>(index);
					Json entry { { "id", index }, { "name", PM::PresetName(preset) }, { "classic", true }, { "surface", PM::SurfaceSupportsPreset(preset) } };
					if (PM::SurfaceSupportsPreset(preset)) {
						entry["surfaceDefaults"] = StyleJson(PM::DefaultSurfaceStyle(preset));
					}
					presets.push_back(std::move(entry));
				}
				return StructuredResult({
					{ "presets", std::move(presets) },
					{ "engines", Json::array({ "classic", "surface" }) },
					{ "replacementModes", Json::array({ "empty_tiles_only", "replace_ground_only", "replace_terrain_and_borders", "replace_everything", "blend_with_existing" }) },
					{ "defaultReplacementMode", "empty_tiles_only" },
					{ "maximumPlanCells", PM::MaximumPlanCells },
					{ "maximumLearningSide", PM::MaximumLearningSide },
					{ "undo", "Apply is one ACTION_MCP batch; editor_action with action=undo reverts it completely." },
				});
			},
		});

		registry.add({
			"procedural_analyze_region",
			"Read one rectangle of one floor (up to 512 x 512) as the style learner sees it: ground brushes with their terrain class, vegetation and doodad brushes, walls, doors, borders and protected content. Read-only.",
			{
				{ "type", "object" },
				{ "properties", [] {
					 Json properties = RegionProperties();
					 properties["mapSessionId"] = { { "type", "integer" }, { "minimum", 1 } };
					 return properties;
				 }() },
				{ "required", Json::array({ "x", "y", "z", "width", "height", "mapSessionId" }) },
				{ "additionalProperties", false },
			},
			false,
			[](const Json& arguments) {
				std::string source;
				const auto region = ReadRegionOnGui(arguments, source);
				std::vector<uint64_t> tiles(region.groundNames.size(), 0);
				std::map<std::string, uint64_t> traits;
				uint64_t present = 0;
				const std::pair<uint32_t, const char*> names[] {
					{ PM::LearnBlocking, "blocking" },
					{ PM::LearnWall, "wall" },
					{ PM::LearnDoor, "door" },
					{ PM::LearnTable, "table" },
					{ PM::LearnCarpet, "carpet" },
					{ PM::LearnBorder, "border" },
					{ PM::LearnFloorChange, "floorChange" },
					{ PM::LearnTeleport, "teleport" },
					{ PM::LearnTree, "tree" },
					{ PM::LearnBush, "bush" },
					{ PM::LearnStone, "stone" },
					{ PM::LearnUnknown, "unknownItem" },
				};
				for (size_t index = 0; index < region.traits.size(); ++index) {
					if (region.traits[index] == 0) {
						continue;
					}
					++present;
					if ((region.traits[index] & PM::LearnHasGround) != 0 && region.ground[index] < tiles.size()) {
						++tiles[region.ground[index]];
					}
					for (const auto& [bit, name] : names) {
						if ((region.traits[index] & bit) != 0) {
							++traits[name];
						}
					}
				}
				Json grounds = Json::array();
				std::vector<size_t> order(region.groundNames.size());
				for (size_t index = 0; index < order.size(); ++index) {
					order[index] = index;
				}
				std::sort(order.begin(), order.end(), [&](size_t lhs, size_t rhs) { return tiles[lhs] != tiles[rhs] ? tiles[lhs] > tiles[rhs] : lhs < rhs; });
				for (size_t index : order) {
					if (tiles[index] == 0 || grounds.size() >= 60) {
						continue;
					}
					const std::string& name = region.groundNames[index];
					grounds.push_back({ { "name", name.empty() ? Json(nullptr) : Json(name) }, { "kind", name.empty() ? "no ground" : PM::LearnedKindName(PM::ClassifyGroundName(name)) }, { "tiles", tiles[index] } });
				}
				Json doodads = Json::array();
				std::map<std::string, uint64_t> byBrush;
				for (const auto& entry : region.doodads) {
					byBrush[entry.brush] += entry.items;
				}
				for (const auto& [brush, items] : byBrush) {
					if (doodads.size() >= 60) {
						break;
					}
					const uint8_t kind = PM::ClassifyDoodadName(brush);
					doodads.push_back({ { "brush", brush }, { "kind", kind == 1 ? "tree" : kind == 2 ? "bush"
																  : kind == 3						 ? "stone"
																									 : "other" },
										{ "items", items } });
				}
				return UntrustedMapResult({
					{ "region", source },
					{ "tiles", region.traits.size() },
					{ "presentTiles", present },
					{ "emptyTiles", region.traits.size() - present },
					{ "grounds", std::move(grounds) },
					{ "doodads", std::move(doodads) },
					{ "traits", traits },
				});
			},
		});

		registry.add({
			"procedural_learn_style",
			"Learn a Surface-engine style from one rectangle of one floor 0-7 (up to 512 x 512): terrain shares, neighbour patterns, feature scales, vegetation rates and the workspace brushes used most. Only statistics are kept, no tiles. confirmRights must be true: the user may use this map as a style source. The learned style is stored for procedural_generate (style=\"learned\").",
			{
				{ "type", "object" },
				{ "properties", [] {
					 Json properties = RegionProperties();
					 properties["mapSessionId"] = { { "type", "integer" }, { "minimum", 1 } };
					 properties["confirmRights"] = { { "type", "boolean" } };
					 return properties;
				 }() },
				{ "required", Json::array({ "x", "y", "z", "width", "height", "mapSessionId", "confirmRights" }) },
				{ "additionalProperties", false },
			},
			false,
			[](const Json& arguments) {
				if (!arguments.value("confirmRights", false)) {
					throw Error("confirmRights must be true: confirm that the map may be used as a style source");
				}
				std::string source;
				const auto region = ReadRegionOnGui(arguments, source);
				PM::LearnedStyle learned;
				std::string error;
				const auto started = std::chrono::steady_clock::now();
				if (!PM::LearnSurfaceStyle(region, true, {}, learned, error)) {
					throw Error(error);
				}
				const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
				LearnedEntry entry { std::move(learned), arguments["mapSessionId"].get<SessionId>(), source };
				Json result = LearnedJson(entry);
				result["elapsedMs"] = elapsed;
				auto& state = GetState();
				std::scoped_lock lock(state.mutex);
				state.learned = std::move(entry);
				return UntrustedMapResult(std::move(result));
			},
		});

		registry.add({
			"procedural_generate",
			"Build a procedural preview plan off the GUI thread. The map is not modified. Fills empty tiles only unless replacementMode says otherwise, which also needs allowOverwrite=true. Protected content (houses, spawns, NPCs, teleports, doors, action/unique IDs, containers, zones) is planned around. Returns previewId; poll procedural_status or pass wait=true. A new call cancels and frees the previous preview.",
			{
				{ "type", "object" },
				{ "properties", [] {
					 Json properties = RegionProperties();
					 properties["floors"] = { { "type", "integer" }, { "minimum", 1 }, { "maximum", 16 }, { "default", 1 } };
					 properties["preset"] = { { "oneOf", Json::array({ Json { { "type", "string" } }, Json { { "type", "integer" }, { "minimum", 0 } } }) } };
					 properties["engine"] = { { "type", "string" }, { "enum", Json::array({ "classic", "surface" }) }, { "default", "surface" } };
					 properties["seed"] = { { "type", "integer" }, { "minimum", 0 } };
					 properties["style"] = { { "oneOf", Json::array({ Json { { "type", "string" }, { "enum", Json::array({ "preset", "learned" }) } }, StyleSchema() }) } };
					 properties["replacementMode"] = { { "type", "string" }, { "enum", Json::array({ "empty_tiles_only", "replace_ground_only", "replace_terrain_and_borders", "replace_everything", "blend_with_existing" }) }, { "default", "empty_tiles_only" } };
					 properties["allowOverwrite"] = { { "type", "boolean" }, { "default", false } };
					 properties["wait"] = { { "type", "boolean" }, { "default", false } };
					 properties["mapSessionId"] = { { "type", "integer" }, { "minimum", 1 } };
					 properties["workspaceGeneration"] = { { "type", "integer" }, { "minimum", 0 } };
					 return properties;
				 }() },
				{ "required", Json::array({ "x", "y", "z", "width", "height", "mapSessionId" }) },
				{ "additionalProperties", false },
			},
			false,
			[](const Json& arguments) {
				PM::GenerationRequest request;
				request.minX = RequiredInt(arguments, "x");
				request.minY = RequiredInt(arguments, "y");
				request.minZ = RequiredInt(arguments, "z");
				request.maxX = request.minX + RequiredInt(arguments, "width") - 1;
				request.maxY = request.minY + RequiredInt(arguments, "height") - 1;
				request.maxZ = request.minZ + arguments.value("floors", 1) - 1;
				if (request.maxZ > 15) {
					throw Error("floors run past floor 15");
				}
				if (request.cellCount() > PM::MaximumPlanCells) {
					throw Error("the area exceeds " + std::to_string(PM::MaximumPlanCells) + " cells; generate it as adjacent chunks with the same seed");
				}
				request.seed = arguments.contains("seed") ? arguments["seed"].get<uint64_t>() : 1;
				request.preset = ParsePreset(arguments);
				request.engine = arguments.value("engine", std::string("surface")) == "classic" ? PM::Engine::Classic : PM::Engine::Surface;
				request.replacementMode = ParseMode(arguments);
				if (request.replacementMode != PM::ReplacementMode::EmptyTilesOnly && !arguments.value("allowOverwrite", false)) {
					throw Error("replacementMode other than empty_tiles_only changes existing tiles; pass allowOverwrite=true to authorise it");
				}
				if (request.engine == PM::Engine::Surface) {
					if (!PM::SurfaceSupportsPreset(request.preset)) {
						throw Error("the surface engine has no recipe for this preset; use engine=classic");
					}
					request.surface = PM::DefaultSurfaceStyle(request.preset);
					if (arguments.contains("style")) {
						const auto& style = arguments["style"];
						if (style.is_string() && style.get<std::string>() == "learned") {
							auto& state = GetState();
							std::scoped_lock lock(state.mutex);
							if (!state.learned) {
								throw Error("no learned style; call procedural_learn_style first");
							}
							request.surface = state.learned->style.style;
						} else if (style.is_object()) {
							ApplyStyleOverrides(request.surface, style);
						}
					}
				}
				auto shared = std::make_shared<PM::GenerationRequest>(std::move(request));
				const Json context = OnGuiFor([shared, arguments](const EditorContext& context) {
					VerifyMapSession(context, arguments);
					if (shared->maxX >= context.map.getWidth() || shared->maxY >= context.map.getHeight()) {
						throw Error("the area is outside the open map");
					}
					shared->allowedCells.assign(shared->cellCount(), 1);
					PM::BuildProtectedMask(context.map, *shared);
					return Json { { "mapSessionId", context.mapSessionId }, { "workspaceGeneration", context.workspaceGeneration } };
				},
											  std::chrono::seconds(60));

				auto job = std::make_shared<Job>();
				job->mapSessionId = context["mapSessionId"].get<SessionId>();
				job->workspaceGeneration = context["workspaceGeneration"].get<uint64_t>();
				job->started = std::chrono::steady_clock::now();
				auto& state = GetState();
				{
					std::scoped_lock lock(state.mutex);
					if (state.worker.joinable()) {
						state.worker.request_stop();
						state.worker.join();
					}
					state.job.reset();
					job->id = state.nextId++;
					state.job = job;
					state.worker = std::jthread([job, request = std::move(*shared)](std::stop_token stop) {
						std::optional<PM::GenerationPlan> plan;
						std::string error;
						try {
							plan = PM::Generate(request, stop, [&job](int progress, PM::GenerationStage stage) {
								job->progress.store(progress, std::memory_order_relaxed);
								job->stage.store(stage, std::memory_order_relaxed);
							});
						} catch (const std::bad_alloc&) {
							error = "Not enough memory to build the generation plan.";
						} catch (const std::exception& exception) {
							error = exception.what();
						}
						{
							std::scoped_lock lock(job->mutex);
							job->plan = std::move(plan);
							job->error = std::move(error);
							job->elapsedMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - job->started).count();
						}
						job->done.store(true, std::memory_order_release);
					});
				}
				if (arguments.value("wait", false)) {
					WaitFor(job, kMaximumWait);
				}
				return StructuredResult(StatusJson(job));
			},
		});

		registry.add({
			"procedural_status",
			"Progress, stage and (when ready) the plan summary of a procedural preview: hash, material counts, vegetation, walls, protected tiles and issues.",
			{ { "type", "object" }, { "properties", { { "previewId", { { "type", "integer" }, { "minimum", 1 } } }, { "waitMs", { { "type", "integer" }, { "minimum", 0 }, { "maximum", 60000 } } } } }, { "required", Json::array({ "previewId" }) }, { "additionalProperties", false } },
			false,
			[](const Json& arguments) {
				const auto job = FindJob(RequiredPreviewId(arguments));
				WaitFor(job, std::chrono::milliseconds(arguments.value("waitMs", 0)));
				return StructuredResult(StatusJson(job));
			},
		});

		registry.add({
			"procedural_preview",
			"A character map of a finished preview, downsampled to at most 128 x 128: g base, d secondary, s accent/shore, ~ water, = path, ^ rock, # wall, D door, * point of interest, T tree, b bush, o stone, % decoration, . unchanged.",
			{ { "type", "object" }, { "properties", { { "previewId", { { "type", "integer" }, { "minimum", 1 } } }, { "floor", { { "type", "integer" }, { "minimum", 0 }, { "maximum", 15 } } }, { "maxSide", { { "type", "integer" }, { "minimum", 8 }, { "maximum", kMaximumPreviewSide } } } } }, { "required", Json::array({ "previewId" }) }, { "additionalProperties", false } },
			false,
			[](const Json& arguments) {
				const auto job = FindJob(RequiredPreviewId(arguments));
				const auto& plan = FinishedPlan(job);
				const auto& request = plan.request;
				const int floor = arguments.value("floor", request.minZ);
				if (floor < request.minZ || floor > request.maxZ) {
					throw Error("floor is outside the preview");
				}
				const int maxSide = arguments.value("maxSide", kMaximumPreviewSide);
				const int step = std::max(1, (std::max(request.width(), request.height()) + maxSide - 1) / maxSide);
				Json rows = Json::array();
				for (int y = request.minY; y <= request.maxY; y += step) {
					std::string row;
					for (int x = request.minX; x <= request.maxX; x += step) {
						const auto* cell = plan.find(std::min(request.maxX, x + step / 2), std::min(request.maxY, y + step / 2), floor);
						row.push_back(cell ? PreviewChar(*cell) : '.');
					}
					rows.push_back(std::move(row));
				}
				return StructuredResult({ { "previewId", job->id }, { "floor", floor }, { "tilesPerChar", step }, { "rows", std::move(rows) } });
			},
		});

		registry.add({
			"procedural_cancel",
			"Cancel a running procedural preview and free its plan.",
			{ { "type", "object" }, { "properties", { { "previewId", { { "type", "integer" }, { "minimum", 1 } } } } }, { "required", Json::array({ "previewId" }) }, { "additionalProperties", false } },
			false,
			[](const Json& arguments) {
				const uint64_t id = RequiredPreviewId(arguments);
				auto& state = GetState();
				std::scoped_lock lock(state.mutex);
				if (!state.job || state.job->id != id) {
					throw Error("unknown or discarded previewId");
				}
				const bool running = !state.job->done.load(std::memory_order_acquire);
				if (state.worker.joinable()) {
					state.worker.request_stop();
					state.worker.join();
				}
				state.job.reset();
				return StructuredResult({ { "previewId", id }, { "cancelled", running }, { "discarded", true } });
			},
		});

		registry.add({
			"procedural_validate",
			"Check a finished preview against the open map and workspace without writing: brushes for every planned material and object, map identity, protected content added since the preview, and the apply impact (grounds replaced, borders/walls/objects removed, protected tiles kept).",
			{ { "type", "object" }, { "properties", { { "previewId", { { "type", "integer" }, { "minimum", 1 } } }, { "brushes", BrushesSchema() }, { "mapSessionId", { { "type", "integer" }, { "minimum", 1 } } } } }, { "required", Json::array({ "previewId", "mapSessionId" }) }, { "additionalProperties", false } },
			false,
			[](const Json& arguments) {
				const auto job = FindJob(RequiredPreviewId(arguments));
				(void)FinishedPlan(job);
				return StructuredResult(OnGuiFor([job, arguments](const EditorContext& context) {
					const auto& plan = FinishedPlan(job);
					VerifyMapSession(context, arguments);
					std::vector<std::string> unresolved;
					const auto brushes = ResolveBrushes(arguments, unresolved);
					std::vector<PM::ValidationIssue> issues;
					if (job->mapSessionId != context.mapSessionId || job->workspaceGeneration != context.workspaceGeneration) {
						issues.push_back({ PM::IssueSeverity::Error, "The preview was made for another map or workspace; generate a new preview." });
					}
					for (const auto& name : unresolved) {
						issues.push_back({ PM::IssueSeverity::Error, "Brush is not loaded by the active workspace: " + name });
					}
					PM::ValidateProceduralBrushes(plan, brushes, issues);
					PM::RevalidateBeforeApply(context.editor, plan, brushes, issues);
					const bool ok = std::none_of(issues.begin(), issues.end(), [](const auto& issue) { return issue.severity == PM::IssueSeverity::Error; });
					{
						std::scoped_lock lock(job->mutex);
						job->validatedBrushes = ok ? std::optional<Json>(BrushNamesJson(brushes)) : std::nullopt;
					}
					return Json { { "previewId", job->id }, { "ok", ok }, { "planHash", plan.stableHash }, { "brushes", BrushNamesJson(brushes) }, { "issues", IssuesJson(issues) }, { "impact", ImpactJson(PM::ComputeApplyImpact(context.editor, plan)) } };
				},
												 std::chrono::seconds(60)));
			},
		});

		registry.add({
			"procedural_apply",
			"Apply a validated preview to the open map as one undoable ACTION_MCP batch (editor_action undo reverts it whole). planHash, mapSessionId and workspaceGeneration must match the preview; protected content and the workspace are revalidated first and any failure rolls everything back. Changing existing tiles asks the user natively.",
			{ { "type", "object" }, { "properties", { { "previewId", { { "type", "integer" }, { "minimum", 1 } } }, { "planHash", { { "type", "integer" }, { "minimum", 0 } } }, { "brushes", BrushesSchema() }, { "mapSessionId", { { "type", "integer" }, { "minimum", 1 } } }, { "workspaceGeneration", { { "type", "integer" }, { "minimum", 0 } } } } }, { "required", Json::array({ "previewId", "planHash", "mapSessionId", "workspaceGeneration" }) }, { "additionalProperties", false } },
			true,
			[](const Json& arguments) {
				const auto job = FindJob(RequiredPreviewId(arguments));
				const auto& plan = FinishedPlan(job);
				if (!arguments["planHash"].is_number_unsigned() || arguments["planHash"].get<uint64_t>() != plan.stableHash) {
					throw Error("planHash does not match the preview");
				}
				const Json impact = OnGuiFor([job, arguments](const EditorContext& context) {
					const auto& plan = FinishedPlan(job);
					VerifyWritableContext(context, arguments);
					if (job->mapSessionId != context.mapSessionId || job->workspaceGeneration != context.workspaceGeneration) {
						throw Error("the preview was made for another map or workspace; generate a new preview");
					}
					return ImpactJson(PM::ComputeApplyImpact(context.editor, plan));
				},
											 std::chrono::seconds(60));
				if (plan.request.replacementMode != PM::ReplacementMode::EmptyTilesOnly && (impact["groundsReplaced"].get<size_t>() != 0 || impact["objectsRemoved"].get<size_t>() != 0 || impact["wallsRemoved"].get<size_t>() != 0)) {
					RequireMapConfirmation(arguments, "Apply a procedural preview that replaces " + std::to_string(impact["groundsReplaced"].get<size_t>()) + " existing grounds and removes " + std::to_string(impact["objectsRemoved"].get<size_t>() + impact["wallsRemoved"].get<size_t>()) + " objects or walls (" + std::to_string(impact["eligibleTiles"].get<size_t>()) + " tiles).");
				}
				return StructuredResult(OnGuiFor([job, arguments, impact](const EditorContext& context) {
					const auto& plan = FinishedPlan(job);
					VerifyWritableContext(context, arguments);
					if (job->mapSessionId != context.mapSessionId || job->workspaceGeneration != context.workspaceGeneration) {
						throw Error("the preview was made for another map or workspace; generate a new preview");
					}
					std::vector<std::string> unresolved;
					const auto brushes = ResolveBrushes(arguments, unresolved);
					if (!unresolved.empty()) {
						throw Error("brush is not loaded by the active workspace: " + unresolved.front());
					}
					{
						std::scoped_lock lock(job->mutex);
						if (!job->validatedBrushes) {
							throw Error("validate the preview with procedural_validate (ok: true) before applying it");
						}
						if (*job->validatedBrushes != BrushNamesJson(brushes)) {
							throw Error("the brushes differ from the ones procedural_validate checked; validate again with these brushes");
						}
					}
					// The map may have changed while the user read the confirmation: never
					// replace or remove more than was shown.
					const Json now = ImpactJson(PM::ComputeApplyImpact(context.editor, plan));
					for (const char* key : { "eligibleTiles", "groundsReplaced", "bordersRemoved", "wallsRemoved", "objectsRemoved" }) {
						if (now[key].get<size_t>() > impact[key].get<size_t>()) {
							throw Error(std::string("the map changed since the impact was computed (") + key + " grew); validate and apply again");
						}
					}
					wxString error;
					PM::ApplyReport report;
					if (!PM::ApplyProceduralPlan(context.editor, plan, brushes, error, &report, true)) {
						throw Error(error.ToStdString());
					}
					g_gui.RefreshView();
					return Json { { "previewId", job->id }, { "applied", true }, { "changedTiles", report.changedTiles }, { "planHash", plan.stableHash }, { "brushes", BrushNamesJson(brushes) }, { "canUndo", context.editor.actionQueue->canUndo() }, { "changeGeneration", context.map.getChangeGeneration() } };
				},
												 std::chrono::minutes(5)));
			},
		});
	}
} // namespace mcp
