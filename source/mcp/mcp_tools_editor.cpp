// SPDX-License-Identifier: GPL-3.0-or-later
#include "mcp_tools_editor.h"

#include "mcp_gui_call.h"
#include "mcp_registry.h"
#include "mcp_tool_utils.h"

#include "../action.h"
#include "../editor.h"
#include "../gui.h"
#include "../items.h"
#include "../materials.h"
#include "../map.h"
#include "../tile.h"

#include <mutex>
#include <optional>
#include <utility>

namespace mcp {
	void RegisterEditorTools() {
		static std::once_flag once;
		std::call_once(once, [] {
			ToolRegistry& registry = ToolRegistry::Instance();
			registry.add({
				"validate_workspace_assets",
				"Count missing appearances and invalid sprite references in the active catalog and return a bounded sample.",
				{ { "type", "object" }, { "additionalProperties", false } },
				false,
				[](const Json&) {
					return StructuredResult(OnGui([](const EditorContext&) {
						size_t items = 0;
						size_t missingAppearances = 0;
						size_t missingSprites = 0;
						size_t partialSprites = 0;
						size_t unresolvedReferences = 0;
						Json sample = Json::array();
						std::as_const(g_items).forEachItemType([&](const ItemType& item) {
							if (!item.id || item.isMetaItem()) {
								return;
							}
							++items;
							const char* issue = nullptr;
							if (!item.clientID || !item.sprite) {
								++missingAppearances;
								issue = "missing appearance";
							} else if (const size_t unresolved = item.sprite->countUnresolvedImages(g_gui.gfx); unresolved != 0) {
								unresolvedReferences += unresolved;
								if (!item.sprite->hasUsableImage(g_gui.gfx)) {
									++missingSprites;
									issue = "missing sprite reference";
								} else {
									++partialSprites;
									issue = "partial sprite references";
								}
							} else if (!item.sprite->hasUsableImage(g_gui.gfx)) {
								++missingSprites;
								issue = "missing sprite reference";
							}
							if (issue && sample.size() < 32) {
								sample.push_back({ { "itemId", item.id }, { "clientId", item.clientID }, { "issue", issue } });
							}
						});
						return Json {
							{ "items", items },
							{ "missingAppearances", missingAppearances },
							{ "missingSpriteReferences", missingSprites },
							{ "partialSpriteReferences", partialSprites },
							{ "unresolvedSpriteReferences", unresolvedReferences },
							{ "assetFilesChanged", g_gui.HasPendingWorkspaceAssetChanges() },
							{ "sample", std::move(sample) },
						};
					}));
				},
			});
			registry.add({
				"inspect_workspace_asset",
				"Inspect the active item's server/client IDs, sprite references, first-frame visibility and palette classification.",
				{
					{ "type", "object" },
					{ "properties", { { "itemId", { { "type", "integer" }, { "minimum", 1 }, { "maximum", UINT32_MAX } } } } },
					{ "required", Json::array({ "itemId" }) },
					{ "additionalProperties", false },
				},
				false,
				[](const Json& arguments) {
					const uint32_t id = arguments.at("itemId").get<uint32_t>();
					return StructuredResult(OnGui([id](const EditorContext&) {
						const ItemType& item = g_items[id];
						if (!item.id || item.isMetaItem()) {
							throw Error("item ID is absent from the active catalog");
						}
						const auto classification = g_materials.classifyAsset(item);
						Json result = {
							{ "itemId", item.id },
							{ "clientId", item.clientID },
							{ "name", item.name },
							{ "classification", SmartPalette::names[classification.category] },
							{ "evidence", classification.evidence },
							{ "flags", {
										   { "ground", item.isGroundTile() },
										   { "wall", item.isWall },
										   { "blocking", item.unpassable },
										   { "floorChange", item.isFloorChange() },
										   { "moveable", item.moveable },
									   } },
						};
						if (!item.sprite) {
							result["imageStatus"] = "missing appearance";
							return result;
						}
						const auto [width, height] = item.sprite->getTileDimensions();
						result["tileWidth"] = width;
						result["tileHeight"] = height;
						result["spriteIds"] = item.sprite->getUniqueSpriteIds();
						result["unresolvedSpriteReferences"] = item.sprite->countUnresolvedImages(g_gui.gfx);
						if (!item.sprite->hasUsableImage(g_gui.gfx)) {
							result["imageStatus"] = "missing sprite reference";
							return result;
						}
						std::vector<uint8_t> rgba;
						int pixelWidth = 0, pixelHeight = 0;
						bool pending = false;
						if (!item.sprite->getVisualPreviewRGBA(rgba, pixelWidth, pixelHeight, pending)) {
							result["imageStatus"] = pending ? "pending" : "image could not be decoded";
						} else {
							bool visible = false;
							for (size_t offset = 3; offset < rgba.size() && !visible; offset += 4) {
								visible = rgba[offset] != 0;
							}
							result["imageStatus"] = visible ? "visible" : "transparent first frame";
						}
						return result;
					}));
				},
			});
			registry.add({
				"workspace_palette",
				"Read smart palette totals, generate groups from the active assets, or persist a manual item classification.",
				{
					{ "type", "object" },
					{ "properties", {
										{ "operation", { { "type", "string" }, { "enum", Json::array({ "generate", "classify" }) } } },
										{ "itemId", { { "type", "integer" }, { "minimum", 1 }, { "maximum", UINT32_MAX } } },
										{ "category", { { "type", "string" }, { "enum", SmartPalette::names } } },
										{ "mapSessionId", { { "type", "integer" }, { "minimum", 1 } } },
										{ "workspaceGeneration", { { "type", "integer" }, { "minimum", 0 } } },
									} },
					{ "required", Json::array({ "operation" }) },
					{ "additionalProperties", false },
				},
				true,
				[](const Json& arguments) {
					return StructuredResult(OnGui([arguments](const EditorContext& context) {
						VerifyWritableContext(context, arguments);
						const auto operation = arguments.at("operation").get<std::string>();
						if (operation == "generate") {
							g_materials.buildSmartPalettes();
						} else if (operation == "classify") {
							const auto category = arguments.at("category").get<std::string>();
							const auto found = std::find(SmartPalette::names.begin(), SmartPalette::names.end(), category);
							if (found == SmartPalette::names.end()) {
								throw Error("unknown palette category");
							}
							wxString error;
							if (!g_materials.setSmartPaletteOverride(arguments.at("itemId").get<uint32_t>(), static_cast<SmartPalette::Category>(found - SmartPalette::names.begin()), error)) {
								throw Error(error.ToStdString(wxConvUTF8));
							}
						} else {
							throw Error("unknown palette operation");
						}
						g_gui.RefreshSmartPalettes();
						Json counts = Json::object();
						for (size_t i = 0; i < SmartPalette::Count; ++i) {
							counts[std::string(SmartPalette::names[i])] = g_materials.getSmartPaletteCounts()[i];
						}
						return counts;
					}));
				},
			});
			registry.add({
				"editor_resource_metrics",
				"Read tracked Undo/Redo and palette bitmap memory for the active map and resource session.",
				{ { "type", "object" }, { "additionalProperties", false } },
				false,
				[](const Json&) {
					return StructuredResult(OnGui([](const EditorContext& context) {
						return Json {
							{ "historyBytes", context.editor.actionQueue->getHistoryBytes() },
							{ "paletteBitmapBytes", g_gui.gfx.getThumbnailCacheBytes() },
							{ "loadedItemCount", g_items.getLoadedItemCount() },
							{ "smartPalettes", g_materials.hasSmartPalettes() },
							{ "assetFilesChanged", g_gui.HasPendingWorkspaceAssetChanges() },
						};
					}));
				},
			});
			registry.add({
				"editor_action",
				"Execute a bounded editor command. Undo and redo use NexaMap's native ActionQueue.",
				{
					{ "type", "object" },
					{ "properties", {
										{ "action", { { "type", "string" }, { "enum", Json::array({ "undo", "redo", "refresh" }) } } },
										{ "mapSessionId", { { "type", "integer" }, { "minimum", 1 } } },
										{ "workspaceGeneration", { { "type", "integer" }, { "minimum", 0 } } },
									} },
					{ "required", Json::array({ "action" }) },
					{ "additionalProperties", false },
				},
				true,
				[](const Json& arguments) {
					if (!arguments.contains("action") || !arguments["action"].is_string()) {
						throw Error("action must be a string");
					}
					const std::string action = arguments["action"].get<std::string>();
					bool approvedUserUndo = false;
					if (action == "undo") {
						const Json userAction = OnGui([arguments](const EditorContext& context) {
							VerifyWritableContext(context, arguments);
							return Json(context.editor.actionQueue->canUndo() && context.editor.actionQueue->getUndoType() != ACTION_MCP);
						});
						if (userAction.get<bool>()) {
							RequireMapConfirmation(arguments, "Undo the most recent edit, which was not made by an MCP map tool and may be your own work.");
							approvedUserUndo = true;
						}
					}
					return StructuredResult(OnGui([arguments, action, approvedUserUndo](const EditorContext& context) {
						bool success = true;
						if (action == "undo") {
							VerifyWritableContext(context, arguments);
							if (!approvedUserUndo && context.editor.actionQueue->canUndo() && context.editor.actionQueue->getUndoType() != ACTION_MCP) {
								throw Error("the undo history changed; retry to review the new edit");
							}
							success = context.editor.actionQueue->undo();
						} else if (action == "redo") {
							VerifyWritableContext(context, arguments);
							success = context.editor.actionQueue->redo();
						} else if (action == "refresh") {
							g_gui.RefreshView();
						} else {
							throw Error("unsupported editor action");
						}
						if (success) {
							g_gui.RefreshView();
						}
						return Json { { "action", action }, { "success", success }, { "canUndo", context.editor.actionQueue->canUndo() }, { "canRedo", context.editor.actionQueue->canRedo() }, { "changeGeneration", context.map.getChangeGeneration() } };
					}));
				},
			});

			registry.add({
				"selection_op",
				"Select an existing mapped region or run native borderize, randomize, delete and clear-selection operations.",
				{
					{ "type", "object" },
					{ "properties", {
										{ "operation", { { "type", "string" }, { "enum", Json::array({ "select-region", "clear", "borderize", "randomize", "delete" }) } } },
										{ "region", { { "type", "object" } } },
										{ "confirm", { { "type", "boolean" }, { "default", false } } },
										{ "mapSessionId", { { "type", "integer" }, { "minimum", 1 } } },
										{ "workspaceGeneration", { { "type", "integer" }, { "minimum", 0 } } },
									} },
					{ "required", Json::array({ "operation" }) },
					{ "additionalProperties", false },
				},
				true,
				[](const Json& arguments) {
					if (!arguments.contains("operation") || !arguments["operation"].is_string()) {
						throw Error("operation must be a string");
					}
					const std::string operation = arguments["operation"].get<std::string>();
					std::optional<Region> region;
					if (arguments.contains("region")) {
						region = ParseRegion(arguments["region"], 262144);
					}
					if (operation == "select-region" && !region) {
						throw Error("select-region requires region");
					}
					if (operation == "delete" && !arguments.value("confirm", false)) {
						throw Error("delete requires confirm=true");
					}
					if (operation == "delete") {
						RequireMapConfirmation(arguments, "Delete everything on the selected tiles.");
					}
					return StructuredResult(OnGui([arguments, operation, region](const EditorContext& context) {
						VerifyMapSession(context, arguments);
						if (operation == "select-region") {
							context.editor.selection.start();
							context.editor.selection.clear();
							for (int y = region->from.y; y <= region->to.y; ++y) {
								for (int x = region->from.x; x <= region->to.x; ++x) {
									Tile* tile = context.map.getTile(x, y, region->from.z);
									if (tile) {
										context.editor.selection.add(tile);
									}
								}
							}
							context.editor.selection.finish();
						} else if (operation == "clear") {
							context.editor.selection.start();
							context.editor.selection.clear();
							context.editor.selection.finish();
						} else if (operation == "borderize") {
							VerifyWritableContext(context, arguments);
							context.editor.borderizeSelection();
						} else if (operation == "randomize") {
							VerifyWritableContext(context, arguments);
							context.editor.randomizeSelection();
						} else if (operation == "delete") {
							VerifyWritableContext(context, arguments);
							context.editor.destroySelection();
						} else {
							throw Error("unsupported selection operation");
						}
						g_gui.RefreshView();
						return Json { { "operation", operation }, { "selectionTiles", context.editor.selection.size() }, { "changeGeneration", context.map.getChangeGeneration() } };
					}));
				},
			});
		});
	}
}
